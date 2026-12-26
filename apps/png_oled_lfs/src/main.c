/*
 * ALIENTEK Elite STM32F103ZET6 V1.4
 * W25Q128 (SPI2) + LittleFS 2.11 + Streaming 128x64 PNG Decoder + SSD1306 OLED
 *
 * Controls:
 *   - KEY0 (PE4): Switch to next 128x64 PNG file stored in /lfs
 *   - KEY1 (PE3): Switch render mode (BAYER4x4 / THRESHOLD / INVERT) & redraw
 *   - DS0  (PB5): Heartbeat LED (500ms OK, 100ms ERROR)
 *   - DS1  (PE5): Pulses during LittleFS read / PNG decode / OLED flush
 *   - USART1 (PA9/PA10 @ 115200 8N1): Zephyr Shell (`png` and `fs` commands)
 */

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/fs/fs.h>
#include <zephyr/fs/littlefs.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/storage/flash_map.h>
#include <zephyr/sys/base64.h>
#include <zephyr/sys/crc.h>

#include "png_decoder.h"

LOG_MODULE_REGISTER(png_oled_lfs, LOG_LEVEL_INF);

#define FLASH_NODE      DT_NODELABEL(w25q128)
#define PARTITION_NODE  DT_NODELABEL(lfs1)
#define MAX_PNG_FILES      16U
#define MAX_NAME_LEN       32U
#define MAX_PATH_LEN       48U
#define KEY_POLL_MS        20
#define KEY_PRESS_STABLE   2U   /* ~20-40ms steady press confirm */
#define KEY_RELEASE_STABLE 3U   /* ~60ms steady release before next press */
#define LUMA_THRESHOLD     128U

FS_FSTAB_DECLARE_ENTRY(PARTITION_NODE);

static struct fs_mount_t *const lfs_mp = &FS_FSTAB_ENTRY(PARTITION_NODE);
static const struct device *const flash_dev = DEVICE_DT_GET(FLASH_NODE);
static const struct device *const display_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

static const struct gpio_dt_spec led0 = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static const struct gpio_dt_spec led1 = GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios);
static const struct gpio_dt_spec key0 = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static const struct gpio_dt_spec key1 = GPIO_DT_SPEC_GET(DT_ALIAS(sw1), gpios);

static K_MUTEX_DEFINE(app_lock);

/* Built-in 128x64 demo PNG assets (stored in internal Flash, seeded to W25Q128 /lfs on first boot) */
static const uint8_t demo_01_zephyr_png[] = {
#include <demo_01_zephyr_png.inc>
};

static const uint8_t demo_02_gradient_png[] = {
#include <demo_02_gradient_png.inc>
};

static const uint8_t demo_03_palette_png[] = {
#include <demo_03_palette_png.inc>
};

struct demo_asset {
	const char *name;
	const uint8_t *data;
	size_t size;
};

static const struct demo_asset demo_assets[] = {
	{ "01_zephyr.png",   demo_01_zephyr_png,   sizeof(demo_01_zephyr_png) },
	{ "02_gradient.png", demo_02_gradient_png, sizeof(demo_02_gradient_png) },
	{ "03_palette.png",  demo_03_palette_png,  sizeof(demo_03_palette_png) },
};

/* Static PNG decoder workspace (~35.0 KiB) & OLED 1-bit framebuffer (1 KiB) */
static struct png_decoder_ctx g_png_ctx;
static uint8_t g_oled_fb[PNG_OLED_FB_SIZE];

/* Discovered .png filenames inside /lfs */
static char g_png_files[MAX_PNG_FILES][MAX_NAME_LEN];
static size_t g_png_count;
static size_t g_current_idx;
static enum png_render_mode g_render_mode = PNG_RENDER_BAYER4X4;

/* UART Base64 upload session state */
struct upload_state {
	bool active;
	struct fs_file_t file;
	char name[MAX_NAME_LEN];
	char path[MAX_PATH_LEN];
	uint32_t bytes_written;
	uint32_t crc32;
};

static struct upload_state g_upload;

/* Runtime diagnostics struct (inspectable via Shell or GDB `p g_png_status`) */
struct png_app_status {
	uint8_t jedec_id[3];
	uint32_t png_count;
	uint32_t current_idx;
	char current_name[MAX_NAME_LEN];
	uint8_t render_mode;
	uint32_t decode_ms;
	uint32_t lit_pixels;
	struct png_image_info last_info;
	int last_rc;
	bool flash_ready;
	bool display_ready;
	bool mounted;
};

volatile struct png_app_status g_png_status;

/* State-machine key debouncer (immune to both press bounce and release bounce) */
struct key_debouncer {
	const struct gpio_dt_spec *spec;
	uint8_t press_cnt;
	uint8_t release_cnt;
	bool waiting_release;
};

static struct key_debouncer key0_db = { .spec = &key0 };
static struct key_debouncer key1_db = { .spec = &key1 };

static bool key_poll_pressed(struct key_debouncer *kb)
{
	if (!gpio_is_ready_dt(kb->spec)) {
		return false;
	}

	int active = gpio_pin_get_dt(kb->spec);

	if (active < 0) {
		return false;
	}

	if (kb->waiting_release) {
		if (active == 0) {
			if (++kb->release_cnt >= KEY_RELEASE_STABLE) {
				kb->waiting_release = false;
				kb->release_cnt = 0U;
				kb->press_cnt = 0U;
			}
		} else {
			kb->release_cnt = 0U;
		}
		return false;
	}

	if (active > 0) {
		if (++kb->press_cnt >= KEY_PRESS_STABLE) {
			kb->waiting_release = true;
			kb->release_cnt = 0U;
			kb->press_cnt = 0U;
			return true;
		}
	} else {
		kb->press_cnt = 0U;
	}
	return false;
}

static void set_activity_led(bool on)
{
	if (gpio_is_ready_dt(&led1)) {
		gpio_pin_set_dt(&led1, on ? 1 : 0);
	}
}

static bool has_png_ext(const char *name)
{
	size_t len = strlen(name);

	if (len < 5U) {
		return false;
	}
	const char *ext = &name[len - 4U];

	return (ext[0] == '.') &&
	       (tolower((unsigned char)ext[1]) == 'p') &&
	       (tolower((unsigned char)ext[2]) == 'n') &&
	       (tolower((unsigned char)ext[3]) == 'g');
}

static int lfs_png_read_cb(void *user_ctx, uint8_t *buf, size_t len)
{
	struct fs_file_t *fp = (struct fs_file_t *)user_ctx;
	ssize_t n = fs_read(fp, buf, len);

	return (int)n;
}

static uint32_t count_lit_pixels(const uint8_t *fb)
{
	uint32_t total = 0U;

	for (size_t i = 0U; i < PNG_OLED_FB_SIZE; i++) {
		uint8_t b = fb[i];

		while (b != 0U) {
			b &= (uint8_t)(b - 1U);
			total++;
		}
	}
	return total;
}

static int flush_oled(void)
{
	struct display_buffer_descriptor desc = {
		.buf_size = PNG_OLED_FB_SIZE,
		.width = PNG_TARGET_WIDTH,
		.height = PNG_TARGET_HEIGHT,
		.pitch = PNG_TARGET_WIDTH,
	};

	if (!g_png_status.display_ready) {
		return -ENODEV;
	}
	return display_write(display_dev, 0, 0, &desc, g_oled_fb);
}

static int scan_png_files(void)
{
	struct fs_dir_t dirp;
	static struct fs_dirent entry;
	int rc;

	g_png_count = 0U;
	fs_dir_t_init(&dirp);
	rc = fs_opendir(&dirp, lfs_mp->mnt_point);
	if (rc < 0) {
		LOG_ERR("fs_opendir(%s) failed: %d", lfs_mp->mnt_point, rc);
		return rc;
	}

	for (;;) {
		rc = fs_readdir(&dirp, &entry);
		if (rc < 0 || entry.name[0] == '\0') {
			break;
		}
		if (entry.type == FS_DIR_ENTRY_FILE && has_png_ext(entry.name)) {
			if (g_png_count < MAX_PNG_FILES && strlen(entry.name) < MAX_NAME_LEN) {
				strncpy(g_png_files[g_png_count], entry.name, MAX_NAME_LEN - 1U);
				g_png_files[g_png_count][MAX_NAME_LEN - 1U] = '\0';
				g_png_count++;
			}
		}
	}
	fs_closedir(&dirp);

	/* Simple insertion sort for deterministic alphabetical order */
	for (size_t i = 1U; i < g_png_count; i++) {
		char tmp[MAX_NAME_LEN];
		size_t j = i;

		memcpy(tmp, g_png_files[i], MAX_NAME_LEN);
		while (j > 0U && strcmp(g_png_files[j - 1U], tmp) > 0) {
			memcpy(g_png_files[j], g_png_files[j - 1U], MAX_NAME_LEN);
			j--;
		}
		memcpy(g_png_files[j], tmp, MAX_NAME_LEN);
	}

	g_png_status.png_count = (uint32_t)g_png_count;
	if (g_current_idx >= g_png_count) {
		g_current_idx = 0U;
	}
	return rc;
}

static int seed_demo_pngs(bool overwrite)
{
	char path[MAX_PATH_LEN];
	int seeded = 0;

	for (size_t i = 0U; i < ARRAY_SIZE(demo_assets); i++) {
		struct fs_dirent st;
		struct fs_file_t file;
		int rc;

		snprintf(path, sizeof(path), "%s/%s", lfs_mp->mnt_point, demo_assets[i].name);
		if (!overwrite && fs_stat(path, &st) == 0 && st.size == demo_assets[i].size) {
			continue;
		}

		fs_file_t_init(&file);
		rc = fs_open(&file, path, FS_O_CREATE | FS_O_TRUNC | FS_O_WRITE);
		if (rc < 0) {
			LOG_ERR("Seed open %s failed: %d", path, rc);
			return rc;
		}

		ssize_t wr = fs_write(&file, demo_assets[i].data, demo_assets[i].size);
		int cl = fs_close(&file);

		if (wr != (ssize_t)demo_assets[i].size || cl < 0) {
			LOG_ERR("Seed write %s failed (wr=%d cl=%d)", path, (int)wr, cl);
			return -EIO;
		}
		LOG_INF("Seeded %s (%zu bytes) to W25Q128 LittleFS", path, demo_assets[i].size);
		seeded++;
	}
	return seeded;
}

static int display_png_file(const char *name)
{
	char path[MAX_PATH_LEN];
	struct fs_file_t file;
	struct png_image_info info;
	int rc;

	if (strncmp(name, "/lfs/", 5) == 0) {
		snprintf(path, sizeof(path), "%s", name);
	} else {
		snprintf(path, sizeof(path), "%s/%s", lfs_mp->mnt_point, name);
	}

	set_activity_led(true);
	fs_file_t_init(&file);
	rc = fs_open(&file, path, FS_O_READ);
	if (rc < 0) {
		LOG_ERR("Cannot open %s: %d", path, rc);
		g_png_status.last_rc = rc;
		set_activity_led(false);
		return rc;
	}

	int64_t t0 = k_uptime_get();

	rc = png_decode_to_oled128x64(&g_png_ctx,
				      lfs_png_read_cb,
				      &file,
				      g_oled_fb,
				      g_render_mode,
				      LUMA_THRESHOLD,
				      &info);
	(void)fs_close(&file);
	int64_t dt = k_uptime_get() - t0;

	if (rc != PNG_OK) {
		LOG_ERR("PNG decode %s failed: %d (%s)", path, rc, png_err_str(rc));
		g_png_status.last_rc = rc;
		set_activity_led(false);
		return rc;
	}

	int frc = flush_oled();

	set_activity_led(false);
	if (frc < 0) {
		LOG_ERR("OLED display_write failed: %d", frc);
		g_png_status.last_rc = frc;
		return frc;
	}

	g_png_status.last_rc = 0;
	g_png_status.decode_ms = (uint32_t)dt;
	g_png_status.lit_pixels = count_lit_pixels(g_oled_fb);
	g_png_status.render_mode = (uint8_t)g_render_mode;
	g_png_status.last_info = info;
	strncpy((char *)g_png_status.current_name, name, MAX_NAME_LEN - 1U);
	g_png_status.current_name[MAX_NAME_LEN - 1U] = '\0';

	LOG_INF("Displayed %s (%ux%u ct=%u bd=%u, idat=%uB, %u ms, mode=%s, lit=%u)",
		path, info.width, info.height, info.color_type, info.bit_depth,
		info.idat_bytes, g_png_status.decode_ms,
		png_render_mode_str(g_render_mode), g_png_status.lit_pixels);
	return 0;
}

static int show_index(size_t idx)
{
	if (g_png_count == 0U) {
		LOG_WRN("No .png files found in %s", lfs_mp->mnt_point);
		return -ENOENT;
	}
	g_current_idx = idx % g_png_count;
	g_png_status.current_idx = (uint32_t)g_current_idx;
	return display_png_file(g_png_files[g_current_idx]);
}

/* ---------------- Zephyr Shell Commands (`png`) ---------------- */

static int cmd_png_list(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	k_mutex_lock(&app_lock, K_FOREVER);
	if (!g_png_status.mounted) {
		shell_error(sh, "LittleFS not mounted");
		k_mutex_unlock(&app_lock);
		return -ENODEV;
	}

	(void)scan_png_files();
	shell_print(sh, "PNG files in %s (%zu found):", lfs_mp->mnt_point, g_png_count);
	for (size_t i = 0U; i < g_png_count; i++) {
		char path[MAX_PATH_LEN];
		struct fs_dirent st;

		snprintf(path, sizeof(path), "%.12s/%.31s", lfs_mp->mnt_point, g_png_files[i]);
		size_t sz = (fs_stat(path, &st) == 0) ? st.size : 0U;

		shell_print(sh, "  [%zu] %-24s (%zu B)%s",
			    i, g_png_files[i], sz,
			    (i == g_current_idx) ? "  <-- active" : "");
	}
	k_mutex_unlock(&app_lock);
	return 0;
}

static int cmd_png_show(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "Usage: png show <filename>");
		return -EINVAL;
	}

	k_mutex_lock(&app_lock, K_FOREVER);
	int rc = display_png_file(argv[1]);

	if (rc == 0) {
		for (size_t i = 0U; i < g_png_count; i++) {
			if (strcmp(g_png_files[i], argv[1]) == 0) {
				g_current_idx = i;
				g_png_status.current_idx = (uint32_t)i;
				break;
			}
		}
		shell_print(sh, "OK: shown %s (%u ms, lit=%u)",
			    argv[1], g_png_status.decode_ms, g_png_status.lit_pixels);
	} else {
		shell_error(sh, "Failed to show %s: %d (%s)", argv[1], rc, png_err_str(rc));
	}
	k_mutex_unlock(&app_lock);
	return rc;
}

static int cmd_png_mode(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "Current mode: %s (options: threshold | bayer | invert)",
			    png_render_mode_str(g_render_mode));
		return 0;
	}

	enum png_render_mode next_mode;

	if (strcmp(argv[1], "threshold") == 0) {
		next_mode = PNG_RENDER_THRESHOLD;
	} else if (strcmp(argv[1], "bayer") == 0) {
		next_mode = PNG_RENDER_BAYER4X4;
	} else if (strcmp(argv[1], "invert") == 0) {
		next_mode = PNG_RENDER_INVERT;
	} else {
		shell_error(sh, "Unknown mode '%s' (use: threshold | bayer | invert)", argv[1]);
		return -EINVAL;
	}

	k_mutex_lock(&app_lock, K_FOREVER);
	g_render_mode = next_mode;
	int rc = (g_png_count > 0U) ? show_index(g_current_idx) : 0;

	shell_print(sh, "Render mode set to %s", png_render_mode_str(g_render_mode));
	k_mutex_unlock(&app_lock);
	return rc;
}

static int cmd_png_seed(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	k_mutex_lock(&app_lock, K_FOREVER);
	int rc = seed_demo_pngs(true);

	if (rc >= 0) {
		(void)scan_png_files();
		(void)show_index(0U);
		shell_print(sh, "Seeded %d demo 128x64 PNG files into /lfs", rc);
		rc = 0;
	} else {
		shell_error(sh, "Seed failed: %d", rc);
	}
	k_mutex_unlock(&app_lock);
	return rc;
}

static int cmd_png_info(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	struct fs_statvfs sbuf;

	k_mutex_lock(&app_lock, K_FOREVER);
	shell_print(sh, "W25Q128 JEDEC : %02X %02X %02X (%s)",
		    g_png_status.jedec_id[0], g_png_status.jedec_id[1], g_png_status.jedec_id[2],
		    g_png_status.flash_ready ? "READY" : "ERR");
	shell_print(sh, "OLED Display  : %s (%ux%u)",
		    g_png_status.display_ready ? "READY" : "ERR",
		    PNG_TARGET_WIDTH, PNG_TARGET_HEIGHT);
	if (g_png_status.mounted && fs_statvfs(lfs_mp->mnt_point, &sbuf) == 0) {
		shell_print(sh, "LittleFS /lfs : %lu free / %lu total blocks (%lu B/blk)",
			    sbuf.f_bfree, sbuf.f_blocks, sbuf.f_frsize);
	}
	shell_print(sh, "PNG count     : %u", g_png_status.png_count);
	shell_print(sh, "Active PNG    : %s (ct=%u bd=%u, idat=%u B, %u ms, lit=%u)",
		    (const char *)g_png_status.current_name,
		    g_png_status.last_info.color_type,
		    g_png_status.last_info.bit_depth,
		    g_png_status.last_info.idat_bytes,
		    g_png_status.decode_ms,
		    g_png_status.lit_pixels);
	shell_print(sh, "Render mode   : %s (last_rc=%d)",
		    png_render_mode_str((enum png_render_mode)g_png_status.render_mode),
		    g_png_status.last_rc);
	k_mutex_unlock(&app_lock);
	return 0;
}

/* UART Base64 upload protocol for tools/upload_png.py */
static int cmd_png_up_start(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "ERR usage: png up_start <filename.png>");
		return -EINVAL;
	}
	if (strchr(argv[1], '/') != NULL || strlen(argv[1]) >= MAX_NAME_LEN || !has_png_ext(argv[1])) {
		shell_error(sh, "ERR invalid filename (must be <name>.png, no '/')");
		return -EINVAL;
	}

	k_mutex_lock(&app_lock, K_FOREVER);
	if (g_upload.active) {
		(void)fs_close(&g_upload.file);
		g_upload.active = false;
	}

	snprintf(g_upload.name, sizeof(g_upload.name), "%.31s", argv[1]);
	snprintf(g_upload.path, sizeof(g_upload.path), "%s/%.31s", lfs_mp->mnt_point, g_upload.name);
	fs_file_t_init(&g_upload.file);

	int rc = fs_open(&g_upload.file, g_upload.path, FS_O_CREATE | FS_O_TRUNC | FS_O_WRITE);

	if (rc < 0) {
		shell_error(sh, "ERR open %s: %d", g_upload.path, rc);
		k_mutex_unlock(&app_lock);
		return rc;
	}

	g_upload.active = true;
	g_upload.bytes_written = 0U;
	g_upload.crc32 = 0U;
	set_activity_led(true);
	shell_print(sh, "UP_OK START %s", g_upload.path);
	k_mutex_unlock(&app_lock);
	return 0;
}

static int cmd_png_up_chunk(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t raw[128];
	size_t olen = 0U;

	if (argc < 2) {
		shell_error(sh, "ERR usage: png up_chunk <base64>");
		return -EINVAL;
	}

	k_mutex_lock(&app_lock, K_FOREVER);
	if (!g_upload.active) {
		shell_error(sh, "ERR no active upload");
		k_mutex_unlock(&app_lock);
		return -EINVAL;
	}

	int rc = base64_decode(raw, sizeof(raw), &olen,
			       (const uint8_t *)argv[1], strlen(argv[1]));
	if (rc != 0 || olen == 0U) {
		shell_error(sh, "ERR base64 decode: %d", rc);
		k_mutex_unlock(&app_lock);
		return -EINVAL;
	}

	ssize_t wr = fs_write(&g_upload.file, raw, olen);

	if (wr != (ssize_t)olen) {
		shell_error(sh, "ERR fs_write: %d", (int)wr);
		k_mutex_unlock(&app_lock);
		return -EIO;
	}

	g_upload.bytes_written += (uint32_t)olen;
	g_upload.crc32 = crc32_ieee_update(g_upload.crc32, raw, olen);
	shell_print(sh, "UP_OK CHUNK %u", g_upload.bytes_written);
	k_mutex_unlock(&app_lock);
	return 0;
}

static int cmd_png_up_end(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "ERR usage: png up_end <crc32_hex>");
		return -EINVAL;
	}

	uint32_t expected_crc = (uint32_t)strtoul(argv[1], NULL, 16);

	k_mutex_lock(&app_lock, K_FOREVER);
	if (!g_upload.active) {
		shell_error(sh, "ERR no active upload");
		k_mutex_unlock(&app_lock);
		return -EINVAL;
	}

	int cl = fs_close(&g_upload.file);

	g_upload.active = false;
	set_activity_led(false);

	if (cl < 0) {
		shell_error(sh, "ERR close: %d", cl);
		k_mutex_unlock(&app_lock);
		return cl;
	}

	if (g_upload.crc32 != expected_crc) {
		shell_error(sh, "ERR crc mismatch: got %08X expected %08X (deleting file)",
			    g_upload.crc32, expected_crc);
		(void)fs_unlink(g_upload.path);
		k_mutex_unlock(&app_lock);
		return -EIO;
	}

	(void)scan_png_files();
	int rc = display_png_file(g_upload.name);

	for (size_t i = 0U; i < g_png_count; i++) {
		if (strcmp(g_png_files[i], g_upload.name) == 0) {
			g_current_idx = i;
			g_png_status.current_idx = (uint32_t)i;
			break;
		}
	}

	if (rc == 0) {
		shell_print(sh, "UP_OK DONE %s %uB CRC=%08X",
			    g_upload.name, g_upload.bytes_written, g_upload.crc32);
	} else {
		shell_error(sh, "UP_OK SAVED %s (%uB) but decode failed: %s",
			    g_upload.name, g_upload.bytes_written, png_err_str(rc));
	}
	k_mutex_unlock(&app_lock);
	return rc;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_png,
	SHELL_CMD(list, NULL, "List .png files in /lfs", cmd_png_list),
	SHELL_CMD(show, NULL, "Decode and show /lfs/<name.png> on OLED", cmd_png_show),
	SHELL_CMD(mode, NULL, "Set render mode: threshold | bayer | invert", cmd_png_mode),
	SHELL_CMD(seed, NULL, "Write built-in 128x64 demo PNGs to /lfs", cmd_png_seed),
	SHELL_CMD(info, NULL, "Show W25Q128, LittleFS, and PNG decoder status", cmd_png_info),
	SHELL_CMD(up_start, NULL, "Start UART Base64 upload: png up_start <name.png>", cmd_png_up_start),
	SHELL_CMD(up_chunk, NULL, "Append Base64 chunk: png up_chunk <b64>", cmd_png_up_chunk),
	SHELL_CMD(up_end, NULL, "Finish upload & verify CRC32: png up_end <hex>", cmd_png_up_end),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(png, &sub_png, "W25Q128 LittleFS 128x64 PNG OLED viewer", NULL);

/* ---------------- Hardware Initialization & Main Loop ---------------- */

static void init_gpio(void)
{
	if (gpio_is_ready_dt(&led0)) {
		gpio_pin_configure_dt(&led0, GPIO_OUTPUT_INACTIVE);
	}
	if (gpio_is_ready_dt(&led1)) {
		gpio_pin_configure_dt(&led1, GPIO_OUTPUT_INACTIVE);
	}

	if (gpio_is_ready_dt(&key0)) {
		gpio_pin_configure_dt(&key0, GPIO_INPUT);
	}

	if (gpio_is_ready_dt(&key1)) {
		gpio_pin_configure_dt(&key1, GPIO_INPUT);
	}
}

int main(void)
{
	int rc;

	init_gpio();
	LOG_INF("=== W25Q128 LittleFS + Streaming 128x64 PNG -> SSD1306 OLED ===");

	/* 1. Initialize OLED Display */
	if (device_is_ready(display_dev)) {
		g_png_status.display_ready = true;
		(void)display_blanking_off(display_dev);
		memset(g_oled_fb, 0, sizeof(g_oled_fb));
		(void)flush_oled();
		LOG_INF("SSD1306 OLED ready (128x64)");
	} else {
		LOG_ERR("SSD1306 OLED device NOT ready!");
	}

	/* 2. Probe W25Q128 SPI NOR Flash */
	k_mutex_lock(&app_lock, K_FOREVER);
	if (device_is_ready(flash_dev)) {
		uint8_t id[3] = {0};

		g_png_status.flash_ready = true;
		if (flash_read_jedec_id(flash_dev, id) == 0) {
			g_png_status.jedec_id[0] = id[0];
			g_png_status.jedec_id[1] = id[1];
			g_png_status.jedec_id[2] = id[2];
			LOG_INF("W25Q128 ready, JEDEC ID: %02X %02X %02X", id[0], id[1], id[2]);
		}
	} else {
		LOG_ERR("W25Q128 Flash device NOT ready!");
	}

	/* 3. Mount LittleFS at /lfs */
	rc = fs_mount(lfs_mp);
	if (rc == 0) {
		g_png_status.mounted = true;
		LOG_INF("LittleFS mounted at %s", lfs_mp->mnt_point);

		/* Scan existing .png files; if none exist, seed built-in 128x64 demos */
		(void)scan_png_files();
		if (g_png_count == 0U) {
			LOG_INF("No .png files in /lfs, seeding built-in 128x64 demo PNGs...");
			(void)seed_demo_pngs(false);
			(void)scan_png_files();
		}

		if (g_png_count > 0U) {
			(void)show_index(0U);
		}
	} else {
		g_png_status.last_rc = rc;
		LOG_ERR("LittleFS mount failed: %d", rc);
	}
	k_mutex_unlock(&app_lock);

	LOG_INF("Ready! KEY0=Next PNG, KEY1=Switch Mode, Shell: `png` / `fs`");

	int64_t last_blink = k_uptime_get();
	bool led0_state = false;

	while (1) {
		if (key_poll_pressed(&key0_db)) {
			k_mutex_lock(&app_lock, K_FOREVER);
			if (g_png_status.mounted && g_png_count > 0U) {
				(void)show_index(g_current_idx + 1U);
			}
			k_mutex_unlock(&app_lock);
		}

		if (key_poll_pressed(&key1_db)) {
			k_mutex_lock(&app_lock, K_FOREVER);
			g_render_mode = (enum png_render_mode)((g_render_mode + 1) % PNG_RENDER_MODE_COUNT);
			if (g_png_status.mounted && g_png_count > 0U) {
				(void)show_index(g_current_idx);
			}
			k_mutex_unlock(&app_lock);
		}

		int64_t now = k_uptime_get();
		int64_t period_ms = (g_png_status.mounted && g_png_status.last_rc == 0) ? 500 : 100;

		if (now - last_blink >= period_ms) {
			last_blink = now;
			led0_state = !led0_state;
			if (gpio_is_ready_dt(&led0)) {
				gpio_pin_set_dt(&led0, led0_state ? 1 : 0);
			}
		}

		k_msleep(KEY_POLL_MS);
	}

	return 0;
}
