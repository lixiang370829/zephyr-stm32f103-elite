/*
 * Chrome T-Rex Dino Runner Game for ALIENTEK Elite STM32F103ZET6 V1.4
 *   - Display: 0.96" 128x64 SSD1306 OLED (4-wire SPI on P4)
 *   - Input:   KEY0 (GPIO PE4, interrupt-driven with debounce & jump buffer)
 *   - LEDs:    LED0 (DS0 PB5) = Game Over indicator, LED1 (DS1 PE5) = Jump/Milestone pulse
 */

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/atomic.h>

/* ---------------- Display & Timing Constants ---------------- */
#define SCREEN_W            128
#define SCREEN_H            64
#define FB_SIZE             (SCREEN_W * SCREEN_H / 8)
#define FRAME_TIME_MS       33U     /* ~30 FPS */
#define KEY_DEBOUNCE_MS     25U
#define JUMP_BUFFER_MS      130U
#define GAMEOVER_LOCK_MS    400U

/* ---------------- Physics Constants (Q8 Fixed-Point) ---------------- */
#define FP_SHIFT            8
#define FP_ONE              (1 << FP_SHIFT)
#define GROUND_Y            56
#define DINO_X              14
#define DINO_W              16
#define DINO_H              18
#define DINO_GROUND_Y       (GROUND_Y - DINO_H)
#define JUMP_VELOCITY_FP    (-1740) /* ~ -6.8 px/frame -> ~32 px peak height */
#define GRAVITY_FP          184     /* ~ +0.72 px/frame^2 */

#define SPEED_INIT_FP       768     /* 3.0 px/frame */
#define SPEED_MAX_FP        1480    /* 5.78 px/frame */
#define MAX_OBSTACLES       3
#define NUM_CLOUDS          3

/* ---------------- Hardware Devicetree Specs ---------------- */
static const struct gpio_dt_spec key0 = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static const struct gpio_dt_spec led0 = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static const struct gpio_dt_spec led1 = GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios);
static const struct gpio_dt_spec beep0 = GPIO_DT_SPEC_GET(DT_ALIAS(beep0), gpios);

/* ---------------- Non-blocking Active Buzzer Sequencer (PB8) ---------------- */
struct beep_step {
	uint8_t level;       /* 1 = ON, 0 = OFF */
	uint16_t duration_ms;
};

static const struct beep_step sfx_jump[] = {
	{ 1, 30 },
};

static const struct beep_step sfx_milestone[] = {
	{ 1, 45 }, { 0, 45 }, { 1, 85 },
};

static const struct beep_step sfx_gameover[] = {
	{ 1, 60 }, { 0, 50 }, { 1, 60 }, { 0, 50 }, { 1, 180 },
};

static const struct beep_step *beep_seq;
static size_t beep_seq_len;
static size_t beep_seq_idx;
static struct k_work_delayable beep_work;

static void beep_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!gpio_is_ready_dt(&beep0)) {
		return;
	}

	if (beep_seq == NULL || beep_seq_idx >= beep_seq_len) {
		gpio_pin_set_dt(&beep0, 0);
		beep_seq = NULL;
		return;
	}

	const struct beep_step *step = &beep_seq[beep_seq_idx++];

	gpio_pin_set_dt(&beep0, step->level);
	k_work_reschedule(&beep_work, K_MSEC(step->duration_ms));
}

static void play_sfx(const struct beep_step *seq, size_t len)
{
	if (!gpio_is_ready_dt(&beep0)) {
		return;
	}

	k_work_cancel_delayable(&beep_work);
	beep_seq = seq;
	beep_seq_len = len;
	beep_seq_idx = 0;
	k_work_reschedule(&beep_work, K_NO_WAIT);
}

static struct gpio_callback key0_cb_data;
static atomic_t key_event = ATOMIC_INIT(0);
static volatile uint32_t key_event_time_ms;
static uint32_t last_isr_ms;

/* Static monochrome framebuffer (vertical 8-pixel pages, 1 = lit pixel) */
static uint8_t fb[FB_SIZE];

/* Simple xorshift32 PRNG */
static uint32_t rng_state = 0x13579BDFU;

static uint32_t rng_next(void)
{
	uint32_t x = rng_state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	rng_state = x;
	return x;
}

/* ---------------- KEY0 (PE4) Interrupt Handler ---------------- */
static void key0_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	uint32_t now = k_uptime_get_32();

	if ((now - last_isr_ms) < KEY_DEBOUNCE_MS) {
		return;
	}
	last_isr_ms = now;
	key_event_time_ms = now;
	atomic_set(&key_event, 1);
}

/* ---------------- Framebuffer Drawing Primitives ---------------- */
static inline void fb_clear(void)
{
	memset(fb, 0, sizeof(fb));
}

static inline void fb_set_pixel(int x, int y)
{
	if ((unsigned int)x >= SCREEN_W || (unsigned int)y >= SCREEN_H) {
		return;
	}
	fb[(y >> 3) * SCREEN_W + x] |= (uint8_t)(1U << (y & 7));
}

static inline void fb_clear_pixel(int x, int y)
{
	if ((unsigned int)x >= SCREEN_W || (unsigned int)y >= SCREEN_H) {
		return;
	}
	fb[(y >> 3) * SCREEN_W + x] &= (uint8_t)~(1U << (y & 7));
}

static void fb_hline(int x, int y, int w)
{
	for (int i = 0; i < w; i++) {
		fb_set_pixel(x + i, y);
	}
}

static void fb_fill_rect(int x, int y, int w, int h, bool lit)
{
	for (int row = 0; row < h; row++) {
		for (int col = 0; col < w; col++) {
			if (lit) {
				fb_set_pixel(x + col, y + row);
			} else {
				fb_clear_pixel(x + col, y + row);
			}
		}
	}
}

static void fb_rect(int x, int y, int w, int h)
{
	fb_hline(x, y, w);
	fb_hline(x, y + h - 1, w);
	for (int row = 0; row < h; row++) {
		fb_set_pixel(x, y + row);
		fb_set_pixel(x + w - 1, y + row);
	}
}

/* Blit 16-bit wide sprite (MSB = left pixel col 0) */
static void fb_blit16(int x, int y, const uint16_t *rows, int w, int h)
{
	for (int r = 0; r < h; r++) {
		uint16_t bits = rows[r];

		for (int c = 0; c < w; c++) {
			if (bits & (0x8000U >> c)) {
				fb_set_pixel(x + c, y + r);
			}
		}
	}
}

/* Blit 8-bit wide sprite (MSB = left pixel col 0) */
static void fb_blit8(int x, int y, const uint8_t *rows, int w, int h)
{
	for (int r = 0; r < h; r++) {
		uint8_t bits = rows[r];

		for (int c = 0; c < w; c++) {
			if (bits & (0x80U >> c)) {
				fb_set_pixel(x + c, y + r);
			}
		}
	}
}

/* ---------------- Compact 5x7 Bitmap Font ---------------- */
/* 5 columns per glyph, bit0 = top row .. bit6 = bottom row */
static const uint8_t font5x7_digits[10][5] = {
	{0x3E, 0x51, 0x49, 0x45, 0x3E}, /* 0 */
	{0x00, 0x42, 0x7F, 0x40, 0x00}, /* 1 */
	{0x42, 0x61, 0x51, 0x49, 0x46}, /* 2 */
	{0x21, 0x41, 0x45, 0x4B, 0x31}, /* 3 */
	{0x18, 0x14, 0x12, 0x7F, 0x10}, /* 4 */
	{0x27, 0x45, 0x45, 0x45, 0x39}, /* 5 */
	{0x3C, 0x4A, 0x49, 0x49, 0x30}, /* 6 */
	{0x01, 0x71, 0x09, 0x05, 0x03}, /* 7 */
	{0x36, 0x49, 0x49, 0x49, 0x36}, /* 8 */
	{0x06, 0x49, 0x49, 0x29, 0x1E}, /* 9 */
};

static const uint8_t font5x7_upper[26][5] = {
	{0x7E, 0x11, 0x11, 0x11, 0x7E}, /* A */
	{0x7F, 0x49, 0x49, 0x49, 0x36}, /* B */
	{0x3E, 0x41, 0x41, 0x41, 0x22}, /* C */
	{0x7F, 0x41, 0x41, 0x22, 0x1C}, /* D */
	{0x7F, 0x49, 0x49, 0x49, 0x41}, /* E */
	{0x7F, 0x09, 0x09, 0x09, 0x01}, /* F */
	{0x3E, 0x41, 0x49, 0x49, 0x7A}, /* G */
	{0x7F, 0x08, 0x08, 0x08, 0x7F}, /* H */
	{0x00, 0x41, 0x7F, 0x41, 0x00}, /* I */
	{0x20, 0x40, 0x41, 0x3F, 0x01}, /* J */
	{0x7F, 0x08, 0x14, 0x22, 0x41}, /* K */
	{0x7F, 0x40, 0x40, 0x40, 0x40}, /* L */
	{0x7F, 0x02, 0x0C, 0x02, 0x7F}, /* M */
	{0x7F, 0x04, 0x08, 0x10, 0x7F}, /* N */
	{0x3E, 0x41, 0x41, 0x41, 0x3E}, /* O */
	{0x7F, 0x09, 0x09, 0x09, 0x06}, /* P */
	{0x3E, 0x41, 0x51, 0x21, 0x5E}, /* Q */
	{0x7F, 0x09, 0x19, 0x29, 0x46}, /* R */
	{0x46, 0x49, 0x49, 0x49, 0x31}, /* S */
	{0x01, 0x01, 0x7F, 0x01, 0x01}, /* T */
	{0x3F, 0x40, 0x40, 0x40, 0x3F}, /* U */
	{0x1F, 0x20, 0x40, 0x20, 0x1F}, /* V */
	{0x3F, 0x40, 0x38, 0x40, 0x3F}, /* W */
	{0x63, 0x14, 0x08, 0x14, 0x63}, /* X */
	{0x07, 0x08, 0x70, 0x08, 0x07}, /* Y */
	{0x61, 0x51, 0x49, 0x45, 0x43}, /* Z */
};

static const uint8_t *font_lookup(char ch)
{
	static const uint8_t colon[5] = {0x00, 0x36, 0x36, 0x00, 0x00};
	static const uint8_t dash[5]  = {0x08, 0x08, 0x08, 0x08, 0x08};
	static const uint8_t excl[5]  = {0x00, 0x00, 0x5F, 0x00, 0x00};
	static const uint8_t space[5] = {0x00, 0x00, 0x00, 0x00, 0x00};

	if (ch >= '0' && ch <= '9') {
		return font5x7_digits[ch - '0'];
	}
	if (ch >= 'A' && ch <= 'Z') {
		return font5x7_upper[ch - 'A'];
	}
	if (ch >= 'a' && ch <= 'z') {
		return font5x7_upper[ch - 'a'];
	}
	if (ch == ':') {
		return colon;
	}
	if (ch == '-') {
		return dash;
	}
	if (ch == '!') {
		return excl;
	}
	return space;
}

static void fb_draw_str(int x, int y, const char *s)
{
	while (*s) {
		const uint8_t *glyph = font_lookup(*s++);

		for (int c = 0; c < 5; c++) {
			uint8_t col = glyph[c];

			for (int r = 0; r < 7; r++) {
				if (col & (1U << r)) {
					fb_set_pixel(x + c, y + r);
				}
			}
		}
		x += 6;
	}
}

static void fb_draw_str_centered(int y, const char *s)
{
	int len = (int)strlen(s);
	int total_w = (len > 0) ? (len * 6 - 1) : 0;

	fb_draw_str((SCREEN_W - total_w) / 2, y, s);
}

/* ---------------- Pixel Art Sprites ---------------- */
/* T-Rex 16x18: Idle / Jump pose */
static const uint16_t sprite_dino_idle[DINO_H] = {
	0x00FC, 0x01FE, 0x01DE, 0x01FE, 0x01FE, 0x01E0,
	0x01FC, 0x83E0, 0x87F0, 0xCFFC, 0xEFF4, 0xFFF0,
	0x7FE0, 0x3FC0, 0x1CC0, 0x18C0, 0x18C0, 0x1CE0,
};

/* T-Rex 16x18: Running frame A (left foot down) */
static const uint16_t sprite_dino_run1[DINO_H] = {
	0x00FC, 0x01FE, 0x01DE, 0x01FE, 0x01FE, 0x01E0,
	0x01FC, 0x83E0, 0x87F0, 0xCFFC, 0xEFF4, 0xFFF0,
	0x7FE0, 0x3FC0, 0x1CC0, 0x1860, 0x1800, 0x1C00,
};

/* T-Rex 16x18: Running frame B (right foot down) */
static const uint16_t sprite_dino_run2[DINO_H] = {
	0x00FC, 0x01FE, 0x01DE, 0x01FE, 0x01FE, 0x01E0,
	0x01FC, 0x83E0, 0x87F0, 0xCFFC, 0xEFF4, 0xFFF0,
	0x7FE0, 0x3FC0, 0x1CC0, 0x18C0, 0x00C0, 0x00E0,
};

/* T-Rex 16x18: Dead pose (shocked wide eye) */
static const uint16_t sprite_dino_dead[DINO_H] = {
	0x00FC, 0x01FE, 0x011E, 0x015E, 0x011E, 0x01E0,
	0x01FC, 0x83E0, 0x87F0, 0xCFFC, 0xEFF4, 0xFFF0,
	0x7FE0, 0x3FC0, 0x1CC0, 0x18C0, 0x18C0, 0x1CE0,
};

/* Small Cactus 8x12 */
static const uint8_t sprite_cactus_small[12] = {
	0x18, 0x18, 0x98, 0x99, 0x99, 0xF9,
	0x79, 0x1F, 0x1E, 0x18, 0x18, 0x18,
};

/* Tall Cactus 10x17 (top 10 bits of uint16_t) */
static const uint16_t sprite_cactus_tall[17] = {
	0x0C00, 0x1E00, 0x1E00, 0x9E00, 0x9E40, 0x9E40,
	0x9E40, 0xFE40, 0x7E40, 0x1FC0, 0x1F80, 0x1E00,
	0x1E00, 0x1E00, 0x1E00, 0x1E00, 0x1E00,
};

/* Double Cactus 16x13 */
static const uint16_t sprite_cactus_double[13] = {
	0x1800, 0x1818, 0x9818, 0x9998, 0x9999, 0xF999,
	0x79F9, 0x1F79, 0x1E1F, 0x181E, 0x1818, 0x1818,
	0x1818,
};

/* Pterodactyl 16x10: wings up / wings down */
static const uint16_t sprite_bird_up[10] = {
	0x0180, 0x0380, 0x07C0, 0x0FE0, 0x3FF8,
	0xFFFF, 0x1FFC, 0x00F0, 0x0000, 0x0000,
};

static const uint16_t sprite_bird_down[10] = {
	0x0000, 0x0000, 0x0000, 0x3C00, 0xFFF8,
	0x1FFF, 0x07F8, 0x03E0, 0x01C0, 0x0080,
};

/* Cloud 16x6 */
static const uint16_t sprite_cloud[6] = {
	0x03C0, 0x0FF0, 0x3FF8, 0x7FFC, 0xFFFF, 0x7FFE,
};

/* ---------------- Game Entities & State ---------------- */
enum game_state {
	STATE_TITLE = 0,
	STATE_RUNNING,
	STATE_GAMEOVER,
};

enum obstacle_kind {
	OBS_CACTUS_SMALL = 0,
	OBS_CACTUS_TALL,
	OBS_CACTUS_DOUBLE,
	OBS_BIRD,
};

struct obstacle {
	bool active;
	enum obstacle_kind kind;
	int32_t x_fp;
	int y;
	int w;
	int h;
};

struct cloud {
	int x;
	int y;
};

struct game_ctx {
	enum game_state state;
	int32_t dino_y_fp;
	int32_t dino_vy_fp;
	bool on_ground;

	int32_t speed_fp;
	uint32_t score;
	uint32_t hi_score;
	uint32_t frame_count;
	uint32_t ground_scroll;
	uint32_t gameover_ms;
	int spawn_cooldown;
	int milestone_blink;
	int led1_pulse_frames;

	struct obstacle obs[MAX_OBSTACLES];
	struct cloud clouds[NUM_CLOUDS];
};

static struct game_ctx g;

static void init_clouds(void)
{
	g.clouds[0] = (struct cloud){ .x = 24,  .y = 14 };
	g.clouds[1] = (struct cloud){ .x = 76,  .y = 10 };
	g.clouds[2] = (struct cloud){ .x = 114, .y = 19 };
}

static void start_new_run(bool initial_jump)
{
	g.state = STATE_RUNNING;
	g.dino_y_fp = DINO_GROUND_Y * FP_ONE;
	g.dino_vy_fp = initial_jump ? JUMP_VELOCITY_FP : 0;
	g.on_ground = !initial_jump;
	g.speed_fp = SPEED_INIT_FP;
	g.score = 0;
	g.frame_count = 0;
	g.spawn_cooldown = 28;
	g.milestone_blink = 0;
	g.led1_pulse_frames = initial_jump ? 4 : 0;
	memset(g.obs, 0, sizeof(g.obs));

	if (gpio_is_ready_dt(&led0)) {
		gpio_pin_set_dt(&led0, 0);
	}
	if (initial_jump) {
		play_sfx(sfx_jump, ARRAY_SIZE(sfx_jump));
	}
}

static void spawn_obstacle(void)
{
	int slot = -1;

	for (int i = 0; i < MAX_OBSTACLES; i++) {
		if (!g.obs[i].active) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		return;
	}

	uint32_t r = rng_next();
	enum obstacle_kind kind;

	if (g.score >= 150 && (r % 5U) == 0U) {
		kind = OBS_BIRD;
	} else {
		uint32_t k = r % 3U;

		kind = (k == 0U) ? OBS_CACTUS_SMALL :
		       (k == 1U) ? OBS_CACTUS_TALL : OBS_CACTUS_DOUBLE;
	}

	struct obstacle *o = &g.obs[slot];

	o->active = true;
	o->kind = kind;
	o->x_fp = (SCREEN_W + 4) * FP_ONE;

	switch (kind) {
	case OBS_CACTUS_SMALL:
		o->w = 8;
		o->h = 12;
		o->y = GROUND_Y - o->h;
		break;
	case OBS_CACTUS_TALL:
		o->w = 10;
		o->h = 17;
		o->y = GROUND_Y - o->h;
		break;
	case OBS_CACTUS_DOUBLE:
		o->w = 16;
		o->h = 13;
		o->y = GROUND_Y - o->h;
		break;
	case OBS_BIRD:
		o->w = 16;
		o->h = 10;
		/* Low/mid bird height that is cleanly jumpable */
		o->y = ((r >> 4) & 1U) ? (GROUND_Y - 14) : (GROUND_Y - 21);
		break;
	}

	/* Compute next spawn cooldown based on current speed */
	int base_gap = 26 + (int)(rng_next() % 24U);
	int speed_bonus = (int)((g.speed_fp - SPEED_INIT_FP) >> 7);

	g.spawn_cooldown = (base_gap > speed_bonus + 18) ? (base_gap - speed_bonus) : 18;
}

static bool check_collision(void)
{
	/* Inset dino hitbox slightly for fair arcade feel */
	int dx1 = DINO_X + 3;
	int dy1 = (g.dino_y_fp >> FP_SHIFT) + 2;
	int dx2 = DINO_X + DINO_W - 4;
	int dy2 = (g.dino_y_fp >> FP_SHIFT) + DINO_H - 2;

	for (int i = 0; i < MAX_OBSTACLES; i++) {
		if (!g.obs[i].active) {
			continue;
		}
		int ox = g.obs[i].x_fp >> FP_SHIFT;
		int ox1 = ox + 2;
		int oy1 = g.obs[i].y + 2;
		int ox2 = ox + g.obs[i].w - 2;
		int oy2 = g.obs[i].y + g.obs[i].h - 1;

		if (dx1 < ox2 && dx2 > ox1 && dy1 < oy2 && dy2 > oy1) {
			return true;
		}
	}
	return false;
}

static void update_game(uint32_t now_ms)
{
	bool has_press = (atomic_get(&key_event) != 0);

	if (g.state == STATE_TITLE) {
		g.frame_count++;
		/* Slowly drift clouds on title screen */
		if ((g.frame_count % 4U) == 0U) {
			for (int i = 0; i < NUM_CLOUDS; i++) {
				g.clouds[i].x--;
				if (g.clouds[i].x < -16) {
					g.clouds[i].x = SCREEN_W + 4;
				}
			}
		}
		if (has_press) {
			atomic_set(&key_event, 0);
			rng_state ^= now_ms ^ 0xA5A55A5AU;
			start_new_run(true);
		}
		return;
	}

	if (g.state == STATE_GAMEOVER) {
		g.frame_count++;
		if (gpio_is_ready_dt(&led0)) {
			gpio_pin_set_dt(&led0, ((g.frame_count / 10U) & 1U) ? 1 : 0);
		}
		if (has_press) {
			atomic_set(&key_event, 0);
			if ((now_ms - g.gameover_ms) >= GAMEOVER_LOCK_MS) {
				rng_state ^= now_ms;
				start_new_run(false);
			}
		}
		return;
	}

	/* STATE_RUNNING */
	g.frame_count++;

	/* Consume queued KEY0 press with jump buffering */
	if (has_press) {
		if (g.on_ground) {
			atomic_set(&key_event, 0);
			g.dino_vy_fp = JUMP_VELOCITY_FP;
			g.on_ground = false;
			g.led1_pulse_frames = 4;
			play_sfx(sfx_jump, ARRAY_SIZE(sfx_jump));
		} else if ((now_ms - key_event_time_ms) > JUMP_BUFFER_MS) {
			/* Expire stale mid-air press */
			atomic_set(&key_event, 0);
		}
	}

	/* Dino vertical physics */
	if (!g.on_ground) {
		g.dino_y_fp += g.dino_vy_fp;
		g.dino_vy_fp += GRAVITY_FP;
		if (g.dino_y_fp >= DINO_GROUND_Y * FP_ONE) {
			g.dino_y_fp = DINO_GROUND_Y * FP_ONE;
			g.dino_vy_fp = 0;
			g.on_ground = true;
		}
	}

	/* Ground scroll & cloud parallax */
	g.ground_scroll += (uint32_t)(g.speed_fp >> FP_SHIFT);
	if ((g.frame_count % 3U) == 0U) {
		for (int i = 0; i < NUM_CLOUDS; i++) {
			g.clouds[i].x--;
			if (g.clouds[i].x < -16) {
				g.clouds[i].x = SCREEN_W + (int)(rng_next() % 20U);
				g.clouds[i].y = 9 + (int)(rng_next() % 14U);
			}
		}
	}

	/* Move existing obstacles */
	for (int i = 0; i < MAX_OBSTACLES; i++) {
		if (!g.obs[i].active) {
			continue;
		}
		int32_t step = g.speed_fp;

		if (g.obs[i].kind == OBS_BIRD) {
			step += 96; /* Pterodactyls fly slightly faster */
		}
		g.obs[i].x_fp -= step;
		if ((g.obs[i].x_fp >> FP_SHIFT) < -(g.obs[i].w + 2)) {
			g.obs[i].active = false;
		}
	}

	/* Spawn new obstacles */
	if (g.spawn_cooldown > 0) {
		g.spawn_cooldown--;
	} else {
		spawn_obstacle();
	}

	/* Score & gradual speed ramp */
	if ((g.frame_count % 3U) == 0U) {
		g.score++;
		if (g.score > g.hi_score) {
			g.hi_score = g.score;
		}
		if ((g.score % 100U) == 0U) {
			g.milestone_blink = 18;
			g.led1_pulse_frames = 12;
			play_sfx(sfx_milestone, ARRAY_SIZE(sfx_milestone));
		}
		if (g.speed_fp < SPEED_MAX_FP) {
			g.speed_fp += 2;
		}
	}

	if (g.milestone_blink > 0) {
		g.milestone_blink--;
	}

	/* LED1 pulse feedback on jump / milestone */
	if (gpio_is_ready_dt(&led1)) {
		if (g.led1_pulse_frames > 0) {
			g.led1_pulse_frames--;
			gpio_pin_set_dt(&led1, 1);
		} else {
			gpio_pin_set_dt(&led1, 0);
		}
	}

	/* Collision check */
	if (check_collision()) {
		g.state = STATE_GAMEOVER;
		g.gameover_ms = now_ms;
		atomic_set(&key_event, 0);
		if (gpio_is_ready_dt(&led1)) {
			gpio_pin_set_dt(&led1, 0);
		}
		if (gpio_is_ready_dt(&led0)) {
			gpio_pin_set_dt(&led0, 1);
		}
		play_sfx(sfx_gameover, ARRAY_SIZE(sfx_gameover));
		printf("GAME OVER! Score: %u, HI: %u\n", g.score, g.hi_score);
	}
}

static void render_scene(void)
{
	char hud[24];

	fb_clear();

	/* Clouds */
	for (int i = 0; i < NUM_CLOUDS; i++) {
		fb_blit16(g.clouds[i].x, g.clouds[i].y, sprite_cloud, 16, 6);
	}

	/* Ground horizon line + scrolling desert pebbles */
	fb_hline(0, GROUND_Y, SCREEN_W);
	for (int x = 0; x < SCREEN_W; x++) {
		uint32_t world_x = (uint32_t)x + g.ground_scroll;

		if ((world_x % 17U) == 0U) {
			fb_set_pixel(x, GROUND_Y + 2);
			fb_set_pixel(x + 1, GROUND_Y + 2);
		} else if ((world_x % 29U) == 5U) {
			fb_set_pixel(x, GROUND_Y + 4);
		} else if ((world_x % 43U) == 11U) {
			fb_set_pixel(x, GROUND_Y + 3);
			fb_set_pixel(x + 1, GROUND_Y + 3);
			fb_set_pixel(x + 2, GROUND_Y + 3);
		}
	}

	/* Obstacles */
	for (int i = 0; i < MAX_OBSTACLES; i++) {
		if (!g.obs[i].active) {
			continue;
		}
		int ox = g.obs[i].x_fp >> FP_SHIFT;

		switch (g.obs[i].kind) {
		case OBS_CACTUS_SMALL:
			fb_blit8(ox, g.obs[i].y, sprite_cactus_small, 8, 12);
			break;
		case OBS_CACTUS_TALL:
			fb_blit16(ox, g.obs[i].y, sprite_cactus_tall, 10, 17);
			break;
		case OBS_CACTUS_DOUBLE:
			fb_blit16(ox, g.obs[i].y, sprite_cactus_double, 16, 13);
			break;
		case OBS_BIRD:
			if (((g.frame_count / 6U) & 1U) == 0U) {
				fb_blit16(ox, g.obs[i].y, sprite_bird_up, 16, 10);
			} else {
				fb_blit16(ox, g.obs[i].y, sprite_bird_down, 16, 10);
			}
			break;
		}
	}

	/* Dino sprite */
	int dy = g.dino_y_fp >> FP_SHIFT;
	const uint16_t *dino_spr = sprite_dino_idle;

	if (g.state == STATE_GAMEOVER) {
		dino_spr = sprite_dino_dead;
	} else if (g.state == STATE_RUNNING && g.on_ground) {
		dino_spr = (((g.frame_count / 4U) & 1U) == 0U) ? sprite_dino_run1 : sprite_dino_run2;
	}
	fb_blit16(DINO_X, dy, dino_spr, DINO_W, DINO_H);

	/* Score HUD (top right) */
	if (g.state != STATE_TITLE) {
		bool show_score = (g.milestone_blink == 0) || (((g.milestone_blink / 3) & 1) == 0);

		if (g.hi_score > 0U) {
			snprintf(hud, sizeof(hud), "HI %05u", g.hi_score);
			fb_draw_str(38, 1, hud);
		}
		if (show_score) {
			snprintf(hud, sizeof(hud), "%05u", g.score);
			fb_draw_str(96, 1, hud);
		}
	}

	/* Title & Game Over Overlays */
	if (g.state == STATE_TITLE) {
		fb_draw_str_centered(6, "DINO RUN");
		if (((g.frame_count / 12U) & 1U) == 0U) {
			fb_draw_str_centered(22, "PRESS KEY0");
		}
	} else if (g.state == STATE_GAMEOVER) {
		fb_fill_rect(22, 14, 84, 24, false);
		fb_rect(22, 14, 84, 24);
		fb_draw_str_centered(18, "GAME OVER");
		fb_draw_str_centered(28, "KEY0:RETRY");
	}
}

int main(void)
{
	const struct device *display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	struct display_buffer_descriptor desc = {
		.buf_size = FB_SIZE,
		.width = SCREEN_W,
		.height = SCREEN_H,
		.pitch = SCREEN_W,
	};

	if (gpio_is_ready_dt(&led0)) {
		gpio_pin_configure_dt(&led0, GPIO_OUTPUT_INACTIVE);
	}
	if (gpio_is_ready_dt(&led1)) {
		gpio_pin_configure_dt(&led1, GPIO_OUTPUT_INACTIVE);
	}
	if (gpio_is_ready_dt(&beep0)) {
		gpio_pin_configure_dt(&beep0, GPIO_OUTPUT_INACTIVE);
		k_work_init_delayable(&beep_work, beep_work_handler);
	}

	/* Configure KEY0 (PE4) interrupt */
	if (!gpio_is_ready_dt(&key0)) {
		printf("Error: KEY0 GPIO device not ready\n");
		return 0;
	}
	if (gpio_pin_configure_dt(&key0, GPIO_INPUT) < 0) {
		printf("Error: failed to configure KEY0\n");
		return 0;
	}
	if (gpio_pin_interrupt_configure_dt(&key0, GPIO_INT_EDGE_TO_ACTIVE) < 0) {
		printf("Error: failed to configure KEY0 interrupt\n");
		return 0;
	}
	gpio_init_callback(&key0_cb_data, key0_isr, BIT(key0.pin));
	gpio_add_callback(key0.port, &key0_cb_data);

	/* Initialize SSD1306 OLED */
	if (!device_is_ready(display)) {
		printf("Error: display %s not ready\n", display->name);
		return 0;
	}
	display_set_pixel_format(display, PIXEL_FORMAT_MONO01);
	display_blanking_off(display);

	/* Initial game state */
	g.state = STATE_TITLE;
	g.dino_y_fp = DINO_GROUND_Y * FP_ONE;
	g.on_ground = true;
	init_clouds();

	printf("Dino Runner ready! Press KEY0 (PE4) to jump.\n");

	while (1) {
		uint32_t frame_start = k_uptime_get_32();

		update_game(frame_start);
		render_scene();
		display_write(display, 0, 0, &desc, fb);

		uint32_t elapsed = k_uptime_get_32() - frame_start;

		if (elapsed < FRAME_TIME_MS) {
			k_msleep(FRAME_TIME_MS - elapsed);
		} else {
			k_yield();
		}
	}

	return 0;
}
