/*
 * LVGL 9.6.0 Monochrome Demo on 0.96" 128x64 SSD1306 OLED (4-wire SPI)
 * Board: ALIENTEK Elite STM32F103ZET6 V1.4
 *   - KEY0 (PE4): Switch between Dashboard page and Interactive Counter page
 *   - KEY1 (PE3): Increment counter & toggle green LED DS1 (PE5)
 *   - DS0  (PB5): 1 Hz heartbeat LED
 */

#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/atomic.h>

#include <lvgl.h>

#define KEY_DEBOUNCE_MS 35U

static const struct gpio_dt_spec led0 = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);
static const struct gpio_dt_spec led1 = GPIO_DT_SPEC_GET(DT_ALIAS(led1), gpios);
static const struct gpio_dt_spec key0 = GPIO_DT_SPEC_GET(DT_ALIAS(sw0), gpios);
static const struct gpio_dt_spec key1 = GPIO_DT_SPEC_GET(DT_ALIAS(sw1), gpios);

static struct gpio_callback key0_cb;
static struct gpio_callback key1_cb;
static atomic_t key0_pressed = ATOMIC_INIT(0);
static atomic_t key1_pressed = ATOMIC_INIT(0);
static uint32_t key0_last_ms;
static uint32_t key1_last_ms;

static void key0_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	uint32_t now = k_uptime_get_32();

	if ((now - key0_last_ms) >= KEY_DEBOUNCE_MS) {
		key0_last_ms = now;
		atomic_set(&key0_pressed, 1);
	}
}

static void key1_isr(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cb);
	ARG_UNUSED(pins);

	uint32_t now = k_uptime_get_32();

	if ((now - key1_last_ms) >= KEY_DEBOUNCE_MS) {
		key1_last_ms = now;
		atomic_set(&key1_pressed, 1);
	}
}

static int setup_button(const struct gpio_dt_spec *spec, struct gpio_callback *cb,
			gpio_callback_handler_t handler)
{
	int ret;

	if (!gpio_is_ready_dt(spec)) {
		return -ENODEV;
	}
	ret = gpio_pin_configure_dt(spec, GPIO_INPUT);
	if (ret < 0) {
		return ret;
	}
	ret = gpio_pin_interrupt_configure_dt(spec, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret < 0) {
		return ret;
	}
	gpio_init_callback(cb, handler, BIT(spec->pin));
	return gpio_add_callback(spec->port, cb);
}

/* ---------------- LVGL UI Screens ---------------- */
static lv_obj_t *scr_dashboard;
static lv_obj_t *scr_counter;

static lv_obj_t *bar_progress;
static lv_obj_t *lbl_status;
static lv_obj_t *lbl_counter;
static lv_obj_t *lbl_led_state;

static const lv_point_precise_t divider_pts[] = {
	{ 0, 12 },
	{ 127, 12 },
};

static void style_mono_screen(lv_obj_t *scr)
{
	lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
	lv_obj_set_style_text_color(scr, lv_color_white(), 0);
}

static void create_header(lv_obj_t *parent, const char *title)
{
	lv_obj_t *lbl = lv_label_create(parent);

	lv_obj_set_style_text_font(lbl, &lv_font_unscii_8, 0);
	lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
	lv_label_set_text(lbl, title);
	lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 2);

	lv_obj_t *line = lv_line_create(parent);

	lv_line_set_points(line, divider_pts, 2);
	lv_obj_set_style_line_width(line, 1, 0);
	lv_obj_set_style_line_color(line, lv_color_white(), 0);
}

static void build_ui(void)
{
	lv_display_t *disp = lv_display_get_default();
	lv_theme_t *th = lv_theme_mono_init(disp, true, &lv_font_montserrat_12);

	lv_display_set_theme(disp, th);

	/* ---- Screen 1: System Dashboard ---- */
	scr_dashboard = lv_screen_active();
	style_mono_screen(scr_dashboard);
	create_header(scr_dashboard, "ZEPHYR + LVGL9");

	lv_obj_t *lbl_board = lv_label_create(scr_dashboard);

	lv_obj_set_style_text_font(lbl_board, &lv_font_montserrat_12, 0);
	lv_label_set_text(lbl_board, "STM32F103ZET6");
	lv_obj_align(lbl_board, LV_ALIGN_TOP_MID, 0, 17);

	bar_progress = lv_bar_create(scr_dashboard);
	lv_obj_set_size(bar_progress, 112, 10);
	lv_obj_align(bar_progress, LV_ALIGN_CENTER, 0, 10);
	lv_bar_set_range(bar_progress, 0, 100);
	lv_bar_set_value(bar_progress, 0, LV_ANIM_OFF);
	lv_obj_set_style_bg_color(bar_progress, lv_color_black(), LV_PART_MAIN);
	lv_obj_set_style_border_color(bar_progress, lv_color_white(), LV_PART_MAIN);
	lv_obj_set_style_border_width(bar_progress, 1, LV_PART_MAIN);
	lv_obj_set_style_pad_all(bar_progress, 2, LV_PART_MAIN);
	lv_obj_set_style_radius(bar_progress, 2, LV_PART_MAIN);
	lv_obj_set_style_bg_color(bar_progress, lv_color_white(), LV_PART_INDICATOR);
	lv_obj_set_style_bg_opa(bar_progress, LV_OPA_COVER, LV_PART_INDICATOR);
	lv_obj_set_style_radius(bar_progress, 0, LV_PART_INDICATOR);

	lbl_status = lv_label_create(scr_dashboard);
	lv_obj_set_style_text_font(lbl_status, &lv_font_unscii_8, 0);
	lv_label_set_text(lbl_status, "UP:0s   KEY0:NEXT");
	lv_obj_align(lbl_status, LV_ALIGN_BOTTOM_MID, 0, -2);

	/* ---- Screen 2: Interactive Counter & LED ---- */
	scr_counter = lv_obj_create(NULL);
	style_mono_screen(scr_counter);
	create_header(scr_counter, "KEY0:PG  KEY1:+1");

	lv_obj_t *box = lv_obj_create(scr_counter);

	lv_obj_set_size(box, 114, 30);
	lv_obj_align(box, LV_ALIGN_CENTER, 0, 2);
	lv_obj_set_style_bg_color(box, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(box, lv_color_white(), 0);
	lv_obj_set_style_border_width(box, 1, 0);
	lv_obj_set_style_radius(box, 3, 0);
	lv_obj_set_style_pad_all(box, 2, 0);
	lv_obj_remove_flag(box, LV_OBJ_FLAG_SCROLLABLE);

	lbl_counter = lv_label_create(box);
	lv_obj_set_style_text_font(lbl_counter, &lv_font_montserrat_12, 0);
	lv_label_set_text(lbl_counter, "Count: 0");
	lv_obj_center(lbl_counter);

	lbl_led_state = lv_label_create(scr_counter);
	lv_obj_set_style_text_font(lbl_led_state, &lv_font_unscii_8, 0);
	lv_label_set_text(lbl_led_state, "DS1(PE5): OFF");
	lv_obj_align(lbl_led_state, LV_ALIGN_BOTTOM_MID, 0, -2);
}

int main(void)
{
	const struct device *display_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	char buf[32];
	uint32_t page = 0;
	uint32_t click_cnt = 0;
	bool ds1_on = false;
	int32_t bar_val = 0;
	uint32_t last_tick_ms = 0;
	uint32_t last_led_ms = 0;

	if (gpio_is_ready_dt(&led0)) {
		gpio_pin_configure_dt(&led0, GPIO_OUTPUT_INACTIVE);
	}
	if (gpio_is_ready_dt(&led1)) {
		gpio_pin_configure_dt(&led1, GPIO_OUTPUT_INACTIVE);
	}

	setup_button(&key0, &key0_cb, key0_isr);
	setup_button(&key1, &key1_cb, key1_isr);

	if (!device_is_ready(display_dev)) {
		printf("Error: display device %s is not ready\n", display_dev->name);
		return 0;
	}

	build_ui();
	lv_timer_handler();
	display_blanking_off(display_dev);

	printf("LVGL %d.%d.%d running on SSD1306 128x64 (4-wire SPI)\n",
	       LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH);

	while (1) {
		uint32_t now = k_uptime_get_32();

		/* KEY0: switch between Dashboard and Counter screens */
		if (atomic_cas(&key0_pressed, 1, 0)) {
			page ^= 1U;
			lv_screen_load(page == 0U ? scr_dashboard : scr_counter);
			printf("Switched to LVGL page %u\n", page + 1U);
		}

		/* KEY1: increment counter and toggle green LED DS1 */
		if (atomic_cas(&key1_pressed, 1, 0)) {
			click_cnt++;
			ds1_on = !ds1_on;
			if (gpio_is_ready_dt(&led1)) {
				gpio_pin_set_dt(&led1, ds1_on ? 1 : 0);
			}
			snprintf(buf, sizeof(buf), "Count: %u", click_cnt);
			lv_label_set_text(lbl_counter, buf);
			snprintf(buf, sizeof(buf), "DS1(PE5): %s", ds1_on ? "ON" : "OFF");
			lv_label_set_text(lbl_led_state, buf);
		}

		/* Periodic progress bar & uptime update every 150 ms */
		if ((now - last_tick_ms) >= 150U) {
			last_tick_ms = now;
			bar_val = (bar_val + 4) % 104;
			lv_bar_set_value(bar_progress, bar_val > 100 ? 100 : bar_val, LV_ANIM_OFF);
			snprintf(buf, sizeof(buf), "UP:%us  KEY0:PG", now / 1000U);
			lv_label_set_text(lbl_status, buf);
		}

		/* Heartbeat red LED DS0 every 1000 ms */
		if ((now - last_led_ms) >= 1000U) {
			last_led_ms = now;
			if (gpio_is_ready_dt(&led0)) {
				gpio_pin_toggle_dt(&led0);
			}
		}

		uint32_t sleep_ms = lv_timer_handler();

		if (sleep_ms > 50U) {
			sleep_ms = 50U;
		} else if (sleep_ms < 10U) {
			sleep_ms = 10U;
		}
		k_msleep(sleep_ms);
	}

	return 0;
}
