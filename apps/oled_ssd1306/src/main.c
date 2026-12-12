/*
 * SSD1306 0.96" 128x64 OLED (4-wire SPI) demo for ALIENTEK Elite STM32F103ZET6 V1.4
 */

#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/display/cfb.h>

static const struct gpio_dt_spec led0 = GPIO_DT_SPEC_GET(DT_ALIAS(led0), gpios);

int main(void)
{
	const struct device *display = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	uint8_t font_width = 0;
	uint8_t font_height = 0;
	int selected_font = 0;
	uint8_t min_height = 255;
	uint32_t count = 0;
	char line_buf[32];

	if (gpio_is_ready_dt(&led0)) {
		gpio_pin_configure_dt(&led0, GPIO_OUTPUT_ACTIVE);
	}

	if (!device_is_ready(display)) {
		printf("Error: display device %s is not ready\n", display->name);
		return 0;
	}

	if (display_set_pixel_format(display, PIXEL_FORMAT_MONO10) != 0) {
		if (display_set_pixel_format(display, PIXEL_FORMAT_MONO01) != 0) {
			printf("Error: failed to set monochrome pixel format\n");
			return 0;
		}
	}

	if (cfb_framebuffer_init(display) != 0) {
		printf("Error: cfb_framebuffer_init failed\n");
		return 0;
	}

	/* Select the smallest available font so 4 lines fit neatly in 128x64 */
	for (int idx = 0; idx < 16; idx++) {
		if (cfb_get_font_size(display, idx, &font_width, &font_height) != 0) {
			break;
		}
		printf("Font %d: %ux%u\n", idx, font_width, font_height);
		if (font_height < min_height) {
			min_height = font_height;
			selected_font = idx;
		}
	}

	cfb_framebuffer_set_font(display, selected_font);
	cfb_framebuffer_clear(display, true);
	display_blanking_off(display);

	printf("SSD1306 OLED initialized (128x64, 4-wire SPI), font #%d\n", selected_font);

	while (1) {
		cfb_framebuffer_clear(display, false);
		cfb_print(display, "Zephyr v4.5.0", 0, 0);
		cfb_print(display, "STM32F103ZET6", 0, 16);
		cfb_print(display, "SSD1306 4W-SPI", 0, 32);
		snprintf(line_buf, sizeof(line_buf), "Count: %u", count++);
		cfb_print(display, line_buf, 0, 48);
		cfb_framebuffer_finalize(display);

		if (gpio_is_ready_dt(&led0)) {
			gpio_pin_toggle_dt(&led0);
		}
		k_msleep(1000);
	}

	return 0;
}
