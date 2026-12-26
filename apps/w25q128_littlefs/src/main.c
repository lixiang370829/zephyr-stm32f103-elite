/*
 * ALIENTEK Elite STM32F103ZET6 V1.4 - W25Q128 SPI NOR Flash + LittleFS Demo
 *
 * Hardware:
 *   W25Q128 (SPI2): CS=PB12, SCK=PB13, MISO=PB14, MOSI=PB15 (16 MiB, 4096 x 4 KiB sectors)
 *   DS0 (Red LED) : PB5 (heartbeat: 500ms OK, 100ms ERROR)
 *   DS1 (Green LED): PE5 (pulses on filesystem write/verify)
 *   KEY0          : PE4 (append event record to /lfs/key_events.log)
 *   KEY1          : PE3 (run read/write verify & print /lfs status)
 *   USART1        : PA9/PA10 @ 115200 8N1 (logs + interactive Zephyr Shell)
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/fs/fs.h>
#include <zephyr/fs/littlefs.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/storage/flash_map.h>

LOG_MODULE_REGISTER(w25q128_lfs, LOG_LEVEL_INF);

#define FLASH_NODE     DT_NODELABEL(w25q128)
#define PARTITION_NODE DT_NODELABEL(lfs1)

#define BOOT_COUNT_PATH "/lfs/boot_count.bin"
#define BOOT_LOG_PATH   "/lfs/boot.log"
#define TEST_BIN_PATH   "/lfs/selftest.bin"
#define KEY_LOG_PATH    "/lfs/key_events.log"
#define SELFTEST_SIZE   512U

#define DEBOUNCE_MS     40

FS_FSTAB_DECLARE_ENTRY(PARTITION_NODE);

static struct fs_mount_t *const lfs_mp = &FS_FSTAB_ENTRY(PARTITION_NODE);
static const struct device *const flash_dev = DEVICE_DT_GET(FLASH_NODE);

static const struct gpio_dt_spec led0 = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static const struct gpio_dt_spec led1 = GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios);
static const struct gpio_dt_spec key0 = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static const struct gpio_dt_spec key1 = GPIO_DT_SPEC_GET(DT_ALIAS(sw1), gpios);

static K_MUTEX_DEFINE(app_fs_lock);

/* Exposed status struct for easy inspection via logs, shell, or GDB */
struct lfs_runtime_status {
	uint8_t jedec_id[3];
	uint32_t page_size;
	uint32_t page_count;
	uint32_t flash_size_bytes;
	uint32_t boot_count;
	uint32_t key0_writes;
	uint32_t total_blocks;
	uint32_t free_blocks;
	int last_error;
	bool flash_ready;
	bool mounted;
	bool selftest_passed;
};

volatile struct lfs_runtime_status g_lfs_status;

static uint8_t tx_buf[SELFTEST_SIZE];
static uint8_t rx_buf[SELFTEST_SIZE];

static struct gpio_callback key0_cb_data;
static struct gpio_callback key1_cb_data;
static int64_t key0_last_ms;
static int64_t key1_last_ms;
static atomic_t key0_pending;
static atomic_t key1_pending;

static void pulse_activity_led(void)
{
	if (!gpio_is_ready_dt(&led1)) {
		return;
	}
	gpio_pin_set_dt(&led1, 1);
	k_msleep(40);
	gpio_pin_set_dt(&led1, 0);
}

static void key0_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	int64_t now = k_uptime_get();

	if (now - key0_last_ms >= DEBOUNCE_MS) {
		key0_last_ms = now;
		atomic_set(&key0_pending, 1);
	}
}

static void key1_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	int64_t now = k_uptime_get();

	if (now - key1_last_ms >= DEBOUNCE_MS) {
		key1_last_ms = now;
		atomic_set(&key1_pending, 1);
	}
}

static const char *jedec_vendor_name(uint8_t mfr_id)
{
	switch (mfr_id) {
	case 0xEF:
		return "Winbond";
	case 0xC8:
		return "GigaDevice";
	case 0x68:
		return "BoyaMicro";
	case 0x52:
		return "Normem";
	case 0xC2:
		return "Macronix";
	case 0x20:
		return "Micron/XMC";
	default:
		return "Unknown";
	}
}

static int probe_w25q128(void)
{
	uint8_t id[3] = {0};
	struct flash_pages_info info;
	size_t page_cnt;
	int rc;

	if (!device_is_ready(flash_dev)) {
		LOG_ERR("SPI Flash device %s is NOT ready!", flash_dev->name);
		g_lfs_status.flash_ready = false;
		g_lfs_status.last_error = -ENODEV;
		return -ENODEV;
	}

	g_lfs_status.flash_ready = true;

	rc = flash_read_jedec_id(flash_dev, id);
	if (rc < 0) {
		LOG_ERR("flash_read_jedec_id failed: %d", rc);
		g_lfs_status.last_error = rc;
		return rc;
	}

	g_lfs_status.jedec_id[0] = id[0];
	g_lfs_status.jedec_id[1] = id[1];
	g_lfs_status.jedec_id[2] = id[2];

	page_cnt = flash_get_page_count(flash_dev);
	rc = flash_get_page_info_by_idx(flash_dev, 0, &info);
	if (rc < 0) {
		LOG_ERR("flash_get_page_info_by_idx failed: %d", rc);
		g_lfs_status.last_error = rc;
		return rc;
	}

	g_lfs_status.page_size = (uint32_t)info.size;
	g_lfs_status.page_count = (uint32_t)page_cnt;
	g_lfs_status.flash_size_bytes = (uint32_t)(info.size * page_cnt);

	LOG_INF("SPI NOR Flash ready: %s", flash_dev->name);
	LOG_INF("  JEDEC ID : %02X %02X %02X (%s)",
		id[0], id[1], id[2], jedec_vendor_name(id[0]));
	LOG_INF("  Layout   : %u pages x %u B = %u KiB (%u MiB)",
		g_lfs_status.page_count,
		g_lfs_status.page_size,
		g_lfs_status.flash_size_bytes / 1024U,
		g_lfs_status.flash_size_bytes / (1024U * 1024U));

	return 0;
}

static int update_statvfs(void)
{
	struct fs_statvfs sbuf;
	int rc = fs_statvfs(lfs_mp->mnt_point, &sbuf);

	if (rc < 0) {
		LOG_ERR("fs_statvfs(%s) failed: %d", lfs_mp->mnt_point, rc);
		g_lfs_status.last_error = rc;
		return rc;
	}

	g_lfs_status.total_blocks = (uint32_t)sbuf.f_blocks;
	g_lfs_status.free_blocks = (uint32_t)sbuf.f_bfree;

	LOG_INF("LittleFS %s: block=%lu B, total=%lu blocks (%lu KiB), free=%lu blocks (%lu KiB)",
		lfs_mp->mnt_point,
		sbuf.f_frsize,
		sbuf.f_blocks,
		(sbuf.f_blocks * sbuf.f_frsize) / 1024UL,
		sbuf.f_bfree,
		(sbuf.f_bfree * sbuf.f_frsize) / 1024UL);
	return 0;
}

static int list_dir(const char *path)
{
	struct fs_dir_t dirp;
	static struct fs_dirent entry;
	int rc;

	fs_dir_t_init(&dirp);
	rc = fs_opendir(&dirp, path);
	if (rc < 0) {
		LOG_ERR("fs_opendir(%s) failed: %d", path, rc);
		return rc;
	}

	LOG_INF("Directory listing of %s:", path);
	for (;;) {
		rc = fs_readdir(&dirp, &entry);
		if (rc < 0) {
			LOG_ERR("fs_readdir failed: %d", rc);
			break;
		}
		if (entry.name[0] == '\0') {
			break;
		}

		if (entry.type == FS_DIR_ENTRY_DIR) {
			LOG_INF("  [DIR ] %s", entry.name);
		} else {
			LOG_INF("  [FILE] %s (%zu bytes)", entry.name, entry.size);
		}
	}

	fs_closedir(&dirp);
	return rc;
}

static int increment_boot_count(void)
{
	struct fs_file_t file;
	uint32_t count = 0;
	ssize_t n;
	int rc;

	fs_file_t_init(&file);
	rc = fs_open(&file, BOOT_COUNT_PATH, FS_O_CREATE | FS_O_RDWR);
	if (rc < 0) {
		LOG_ERR("open %s failed: %d", BOOT_COUNT_PATH, rc);
		return rc;
	}

	n = fs_read(&file, &count, sizeof(count));
	if (n < 0) {
		LOG_ERR("read %s failed: %d", BOOT_COUNT_PATH, (int)n);
		fs_close(&file);
		return (int)n;
	}

	count++;
	rc = fs_seek(&file, 0, FS_SEEK_SET);
	if (rc == 0) {
		n = fs_write(&file, &count, sizeof(count));
		if (n != (ssize_t)sizeof(count)) {
			LOG_ERR("write %s failed: %d", BOOT_COUNT_PATH, (int)n);
			rc = (n < 0) ? (int)n : -EIO;
		}
	}

	int close_rc = fs_close(&file);

	if (rc == 0 && close_rc < 0) {
		rc = close_rc;
	}

	if (rc == 0) {
		g_lfs_status.boot_count = count;
		LOG_INF("Persistent boot count: %u", count);
	}
	return rc;
}

static int append_text_line(const char *path, const char *line)
{
	struct fs_file_t file;
	ssize_t n;
	int rc;

	fs_file_t_init(&file);
	rc = fs_open(&file, path, FS_O_CREATE | FS_O_APPEND | FS_O_WRITE);
	if (rc < 0) {
		LOG_ERR("open %s for append failed: %d", path, rc);
		return rc;
	}

	size_t len = strlen(line);

	n = fs_write(&file, line, len);
	if (n != (ssize_t)len) {
		LOG_ERR("append %s failed: %d", path, (int)n);
		rc = (n < 0) ? (int)n : -EIO;
	}

	int close_rc = fs_close(&file);

	return (rc != 0) ? rc : close_rc;
}

static int run_rw_selftest(uint32_t seed)
{
	struct fs_file_t file;
	ssize_t n;
	int rc;

	for (size_t i = 0; i < SELFTEST_SIZE; i++) {
		tx_buf[i] = (uint8_t)((i * 37U + seed * 13U + 0x5AU) & 0xFFU);
	}
	memset(rx_buf, 0, sizeof(rx_buf));

	fs_file_t_init(&file);
	rc = fs_open(&file, TEST_BIN_PATH, FS_O_CREATE | FS_O_TRUNC | FS_O_RDWR);
	if (rc < 0) {
		LOG_ERR("open %s failed: %d", TEST_BIN_PATH, rc);
		return rc;
	}

	n = fs_write(&file, tx_buf, SELFTEST_SIZE);
	if (n != (ssize_t)SELFTEST_SIZE) {
		LOG_ERR("write %s failed: %d", TEST_BIN_PATH, (int)n);
		fs_close(&file);
		return (n < 0) ? (int)n : -EIO;
	}

	rc = fs_sync(&file);
	if (rc < 0) {
		LOG_ERR("sync %s failed: %d", TEST_BIN_PATH, rc);
		fs_close(&file);
		return rc;
	}

	rc = fs_seek(&file, 0, FS_SEEK_SET);
	if (rc < 0) {
		LOG_ERR("seek %s failed: %d", TEST_BIN_PATH, rc);
		fs_close(&file);
		return rc;
	}

	n = fs_read(&file, rx_buf, SELFTEST_SIZE);
	int close_rc = fs_close(&file);

	if (n != (ssize_t)SELFTEST_SIZE) {
		LOG_ERR("read %s failed: %d", TEST_BIN_PATH, (int)n);
		return (n < 0) ? (int)n : -EIO;
	}
	if (close_rc < 0) {
		LOG_ERR("close %s failed: %d", TEST_BIN_PATH, close_rc);
		return close_rc;
	}

	if (memcmp(tx_buf, rx_buf, SELFTEST_SIZE) != 0) {
		LOG_ERR("R/W self-test data mismatch!");
		g_lfs_status.selftest_passed = false;
		g_lfs_status.last_error = -EIO;
		return -EIO;
	}

	g_lfs_status.selftest_passed = true;
	LOG_INF("R/W self-test PASSED (%u bytes written, synced, verified, seed=%u)",
		SELFTEST_SIZE, seed);
	return 0;
}

static int mount_and_init_lfs(void)
{
	char line[96];
	int rc;

	rc = fs_mount(lfs_mp);
	if (rc < 0) {
		LOG_ERR("fs_mount(%s) failed: %d", lfs_mp->mnt_point, rc);
		g_lfs_status.mounted = false;
		g_lfs_status.last_error = rc;
		return rc;
	}

	g_lfs_status.mounted = true;
	LOG_INF("Mounted LittleFS at %s", lfs_mp->mnt_point);

	rc = increment_boot_count();
	if (rc < 0) {
		g_lfs_status.last_error = rc;
		return rc;
	}

	snprintf(line, sizeof(line), "boot=%u uptime=%lldms jedec=%02X%02X%02X\n",
		 g_lfs_status.boot_count,
		 k_uptime_get(),
		 g_lfs_status.jedec_id[0],
		 g_lfs_status.jedec_id[1],
		 g_lfs_status.jedec_id[2]);
	rc = append_text_line(BOOT_LOG_PATH, line);
	if (rc < 0) {
		g_lfs_status.last_error = rc;
		return rc;
	}

	rc = run_rw_selftest(g_lfs_status.boot_count);
	if (rc < 0) {
		g_lfs_status.last_error = rc;
		return rc;
	}

	(void)update_statvfs();
	(void)list_dir(lfs_mp->mnt_point);
	return 0;
}

/* ---------------- Interactive Shell Commands (`lfs_demo`) ---------------- */

static int cmd_lfs_info(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	k_mutex_lock(&app_fs_lock, K_FOREVER);
	if (g_lfs_status.mounted) {
		(void)update_statvfs();
	}
	shell_print(sh, "Flash device : %s (%s)",
		    flash_dev->name, g_lfs_status.flash_ready ? "READY" : "NOT READY");
	shell_print(sh, "JEDEC ID     : %02X %02X %02X (%s)",
		    g_lfs_status.jedec_id[0],
		    g_lfs_status.jedec_id[1],
		    g_lfs_status.jedec_id[2],
		    jedec_vendor_name(g_lfs_status.jedec_id[0]));
	shell_print(sh, "Flash layout : %u x %u B (%u MiB)",
		    g_lfs_status.page_count,
		    g_lfs_status.page_size,
		    g_lfs_status.flash_size_bytes / (1024U * 1024U));
	shell_print(sh, "Mount point  : %s (%s)",
		    lfs_mp->mnt_point, g_lfs_status.mounted ? "MOUNTED" : "UNMOUNTED");
	shell_print(sh, "Blocks       : %u free / %u total",
		    g_lfs_status.free_blocks, g_lfs_status.total_blocks);
	shell_print(sh, "Boot count   : %u", g_lfs_status.boot_count);
	shell_print(sh, "KEY0 writes  : %u", g_lfs_status.key0_writes);
	shell_print(sh, "Self-test    : %s (last_err=%d)",
		    g_lfs_status.selftest_passed ? "PASS" : "FAIL",
		    g_lfs_status.last_error);
	k_mutex_unlock(&app_fs_lock);
	return 0;
}

static int cmd_lfs_test(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	k_mutex_lock(&app_fs_lock, K_FOREVER);
	if (!g_lfs_status.mounted) {
		shell_error(sh, "LittleFS is not mounted");
		k_mutex_unlock(&app_fs_lock);
		return -ENODEV;
	}

	int rc = run_rw_selftest((uint32_t)k_uptime_get_32());

	if (rc == 0) {
		(void)update_statvfs();
		shell_print(sh, "LittleFS R/W self-test PASSED");
	} else {
		shell_error(sh, "LittleFS R/W self-test FAILED: %d", rc);
	}
	k_mutex_unlock(&app_fs_lock);
	pulse_activity_led();
	return rc;
}

static int cmd_lfs_format(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	int rc;

	k_mutex_lock(&app_fs_lock, K_FOREVER);
	if (g_lfs_status.mounted) {
		rc = fs_unmount(lfs_mp);
		if (rc < 0) {
			shell_error(sh, "fs_unmount failed: %d", rc);
			k_mutex_unlock(&app_fs_lock);
			return rc;
		}
		g_lfs_status.mounted = false;
	}

	shell_print(sh, "Formatting %s (LittleFS superblock)...", lfs_mp->mnt_point);
	rc = fs_mkfs(FS_LITTLEFS, (uintptr_t)lfs_mp->storage_dev, lfs_mp->fs_data, 0);
	if (rc < 0) {
		shell_error(sh, "fs_mkfs failed: %d", rc);
		k_mutex_unlock(&app_fs_lock);
		return rc;
	}

	g_lfs_status.boot_count = 0;
	g_lfs_status.key0_writes = 0;
	rc = mount_and_init_lfs();
	k_mutex_unlock(&app_fs_lock);

	if (rc == 0) {
		shell_print(sh, "Format & remount complete!");
	} else {
		shell_error(sh, "Remount after format failed: %d", rc);
	}
	pulse_activity_led();
	return rc;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_lfs_demo,
	SHELL_CMD(info, NULL, "Show W25Q128 & LittleFS status", cmd_lfs_info),
	SHELL_CMD(test, NULL, "Run 512-byte LittleFS R/W verify test", cmd_lfs_test),
	SHELL_CMD(format, NULL, "Unmount, format LittleFS, and remount /lfs", cmd_lfs_format),
	SHELL_SUBCMD_SET_END
);

SHELL_CMD_REGISTER(lfs_demo, &sub_lfs_demo, "W25Q128 LittleFS demo commands", NULL);

/* ---------------- Hardware Init & Main Loop ---------------- */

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
		gpio_pin_interrupt_configure_dt(&key0, GPIO_INT_EDGE_TO_ACTIVE);
		gpio_init_callback(&key0_cb_data, key0_isr, BIT(key0.pin));
		gpio_add_callback(key0.port, &key0_cb_data);
	}

	if (gpio_is_ready_dt(&key1)) {
		gpio_pin_configure_dt(&key1, GPIO_INPUT);
		gpio_pin_interrupt_configure_dt(&key1, GPIO_INT_EDGE_TO_ACTIVE);
		gpio_init_callback(&key1_cb_data, key1_isr, BIT(key1.pin));
		gpio_add_callback(key1.port, &key1_cb_data);
	}
}

int main(void)
{
	int rc;

	init_gpio();

	LOG_INF("=== ALIENTEK Elite STM32F103ZET6: W25Q128 + LittleFS ===");

	k_mutex_lock(&app_fs_lock, K_FOREVER);
	rc = probe_w25q128();
	if (rc == 0) {
		rc = mount_and_init_lfs();
	}
	k_mutex_unlock(&app_fs_lock);

	if (rc == 0) {
		pulse_activity_led();
		LOG_INF("Ready! Press KEY0 to append log, KEY1 to verify, or use Shell (fs / flash / lfs_demo).");
	} else {
		LOG_ERR("Initialization failed (rc=%d). Check W25Q128 / SPI2!", rc);
	}

	int64_t last_blink = k_uptime_get();
	bool led0_state = false;

	while (1) {
		if (atomic_cas(&key0_pending, 1, 0)) {
			k_mutex_lock(&app_fs_lock, K_FOREVER);
			if (g_lfs_status.mounted) {
				char line[80];
				uint32_t seq = g_lfs_status.key0_writes + 1U;

				snprintf(line, sizeof(line),
					 "boot=%u key0_seq=%u uptime=%lldms\n",
					 g_lfs_status.boot_count, seq, k_uptime_get());
				if (append_text_line(KEY_LOG_PATH, line) == 0) {
					g_lfs_status.key0_writes = seq;
					LOG_INF("KEY0: appended entry #%u to %s", seq, KEY_LOG_PATH);
				}
			}
			k_mutex_unlock(&app_fs_lock);
			pulse_activity_led();
		}

		if (atomic_cas(&key1_pending, 1, 0)) {
			k_mutex_lock(&app_fs_lock, K_FOREVER);
			if (g_lfs_status.mounted) {
				LOG_INF("KEY1: running LittleFS verification...");
				(void)run_rw_selftest((uint32_t)k_uptime_get_32());
				(void)update_statvfs();
				(void)list_dir(lfs_mp->mnt_point);
			}
			k_mutex_unlock(&app_fs_lock);
			pulse_activity_led();
		}

		int64_t now = k_uptime_get();
		int64_t period_ms = (g_lfs_status.mounted && g_lfs_status.selftest_passed) ? 500 : 100;

		if (now - last_blink >= period_ms) {
			last_blink = now;
			led0_state = !led0_state;
			if (gpio_is_ready_dt(&led0)) {
				gpio_pin_set_dt(&led0, led0_state ? 1 : 0);
			}
		}

		k_msleep(20);
	}

	return 0;
}
