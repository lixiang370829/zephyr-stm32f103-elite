# SPDX-License-Identifier: Apache-2.0

cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(png_oled_lfs)

target_sources(app PRIVATE
	src/main.c
	src/png_decoder.c
)

set(gen_dir ${ZEPHYR_BINARY_DIR}/include/generated)
generate_inc_file_for_target(app assets/01_zephyr.png   ${gen_dir}/demo_01_zephyr_png.inc)
generate_inc_file_for_target(app assets/02_gradient.png ${gen_dir}/demo_02_gradient_png.inc)
generate_inc_file_for_target(app assets/03_palette.png  ${gen_dir}/demo_03_palette_png.inc)
