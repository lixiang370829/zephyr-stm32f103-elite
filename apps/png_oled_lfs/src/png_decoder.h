/*
 * Lightweight Streaming PNG + RFC 1950/1951 DEFLATE Decoder for 128x64 Monochrome OLED
 *
 * Features:
 *   - Fixed target resolution: 128x64 (SSD1306 vertical 8-pixel page framebuffer, 1024 B)
 *   - Zero dynamic allocation (caller supplies static struct png_decoder_ctx)
 *   - Streaming input via callback (e.g. LittleFS fs_read) + multi-IDAT support
 *   - Full zlib/DEFLATE: uncompressed (BTYPE=0), fixed Huffman (1), dynamic Huffman (2)
 *   - Full PNG scanline filters: None (0), Sub (1), Up (2), Average (3), Paeth (4)
 *   - Supported PNG color types: Grayscale (0), RGB (2), Indexed PLTE (3),
 *     Gray+Alpha (4), RGBA (6); bit depths 1/2/4/8 (non-interlaced)
 *   - Built-in luminance conversion with Threshold, Bayer 4x4 dithering, and Invert modes
 */

#ifndef PNG_DECODER_H_
#define PNG_DECODER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PNG_TARGET_WIDTH   128U
#define PNG_TARGET_HEIGHT  64U
#define PNG_OLED_FB_SIZE   (PNG_TARGET_WIDTH * PNG_TARGET_HEIGHT / 8U)

#define PNG_IN_BUF_SIZE    512U
#define PNG_WIN_SIZE       32768U
#define PNG_MAX_ROW_BYTES  (PNG_TARGET_WIDTH * 4U) /* 128 * RGBA8 = 512 B */

enum png_err {
	PNG_OK = 0,
	PNG_ERR_INVALID_ARG = -1,
	PNG_ERR_IO = -2,
	PNG_ERR_BAD_SIGNATURE = -3,
	PNG_ERR_BAD_CHUNK = -4,
	PNG_ERR_UNSUPPORTED_SIZE = -5,
	PNG_ERR_UNSUPPORTED_FORMAT = -6,
	PNG_ERR_MISSING_PLTE = -7,
	PNG_ERR_BAD_ZLIB_HEADER = -8,
	PNG_ERR_CORRUPT_DEFLATE = -9,
	PNG_ERR_BAD_FILTER = -10,
	PNG_ERR_BAD_ADLER32 = -11,
	PNG_ERR_TRUNCATED = -12,
};

enum png_render_mode {
	PNG_RENDER_THRESHOLD = 0, /* Crisp 1-bit threshold (luma >= threshold) */
	PNG_RENDER_BAYER4X4  = 1, /* 4x4 Bayer ordered dithering for gradients */
	PNG_RENDER_INVERT    = 2, /* Inverted 1-bit threshold (luma < threshold) */
	PNG_RENDER_MODE_COUNT
};

struct png_image_info {
	uint32_t width;
	uint32_t height;
	uint8_t bit_depth;
	uint8_t color_type;
	uint8_t interlace;
	uint32_t idat_bytes;
	uint32_t decoded_bytes;
};

/*
 * Streaming input callback.
 * Return > 0 for bytes read, 0 on EOF, < 0 on I/O error.
 */
typedef int (*png_read_fn)(void *user_ctx, uint8_t *buf, size_t len);

struct png_huff_litlen {
	uint16_t count[16];
	uint16_t sym[288];
};

struct png_huff_dist {
	uint16_t count[16];
	uint16_t sym[32];
};

/*
 * Static decoder workspace (~35.6 KiB). Allocate in static BSS, NEVER on stack.
 */
struct png_decoder_ctx {
	png_read_fn read_cb;
	void *read_ctx;

	/* Buffered raw PNG file reader */
	uint8_t in_buf[PNG_IN_BUF_SIZE];
	size_t in_pos;
	size_t in_len;

	/* Chunk & IDAT state */
	uint32_t idat_rem;
	bool idat_eof;
	bool saw_ihdr;
	bool saw_plte;
	bool saw_iend;

	/* Image metadata */
	struct png_image_info info;
	uint16_t row_bytes;
	uint8_t filter_bpp;
	uint16_t palette_entries;
	uint8_t palette[256 * 3];

	/* DEFLATE bitstream + 32 KiB sliding window */
	uint32_t bit_buf;
	uint8_t bit_cnt;
	uint16_t win_pos;
	uint8_t window[PNG_WIN_SIZE];

	/* Canonical Huffman tables */
	struct png_huff_litlen litlen;
	struct png_huff_dist dist;

	/* Running Adler-32 */
	uint32_t adler_s1;
	uint32_t adler_s2;

	/* Scanline unfiltering */
	uint8_t prev_row[PNG_MAX_ROW_BYTES];
	uint8_t curr_row[PNG_MAX_ROW_BYTES];
	uint8_t cur_filter;
	uint16_t row_pos;
	uint16_t cur_y;

	/* Target OLED framebuffer & render config */
	uint8_t *oled_fb;
	enum png_render_mode mode;
	uint8_t threshold;
};

/*
 * Decode a fixed 128x64 PNG stream directly into a 1024-byte SSD1306 framebuffer.
 *
 * @param ctx        Caller-supplied static decoder workspace
 * @param read_cb    Streaming input callback
 * @param read_ctx   Opaque pointer passed to read_cb
 * @param oled_fb    Output 1024-byte framebuffer (vertical 8-pixel pages, 1 = lit)
 * @param mode       Binarization / dithering mode
 * @param threshold  Threshold (0..255) used for THRESHOLD / INVERT modes (typically 128)
 * @param info_out   Optional output metadata struct (may be NULL)
 * @return PNG_OK (0) on success, negative enum png_err on failure
 */
int png_decode_to_oled128x64(struct png_decoder_ctx *ctx,
			     png_read_fn read_cb,
			     void *read_ctx,
			     uint8_t oled_fb[PNG_OLED_FB_SIZE],
			     enum png_render_mode mode,
			     uint8_t threshold,
			     struct png_image_info *info_out);

const char *png_err_str(int err);
const char *png_render_mode_str(enum png_render_mode mode);

#endif /* PNG_DECODER_H_ */
