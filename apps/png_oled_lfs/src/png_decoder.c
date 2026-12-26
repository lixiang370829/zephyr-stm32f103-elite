/*
 * Lightweight Streaming PNG + RFC 1950/1951 DEFLATE Decoder for 128x64 Monochrome OLED
 */

#include "png_decoder.h"

#include <string.h>

#define PNG_SIG_LEN 8U

static const uint8_t png_signature[PNG_SIG_LEN] = {
	0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A
};

/* 4x4 Bayer ordered dithering threshold matrix (scaled to 0..255) */
static const uint8_t bayer4x4[4][4] = {
	{   8, 136,  40, 168 },
	{ 200,  72, 232, 104 },
	{  56, 184,  24, 152 },
	{ 248, 120, 216,  88 },
};

/* RFC 1951 length base & extra bits for symbols 257..285 */
static const uint16_t len_base[29] = {
	3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
	35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
};
static const uint8_t len_extra[29] = {
	0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
	3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
};

/* RFC 1951 distance base & extra bits for symbols 0..29 */
static const uint16_t dist_base[30] = {
	1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
	257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
	8193, 12289, 16385, 24577
};
static const uint8_t dist_extra[30] = {
	0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
	7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
};

/* Code-length alphabet order for dynamic Huffman header */
static const uint8_t clen_order[19] = {
	16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
};

static uint32_t read_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) |
	       ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) |
	       ((uint32_t)p[3]);
}

/* ---------------- Buffered Raw PNG File Input ---------------- */

static int raw_read_exact(struct png_decoder_ctx *ctx, uint8_t *dst, size_t len)
{
	while (len > 0U) {
		if (ctx->in_pos == ctx->in_len) {
			int n = ctx->read_cb(ctx->read_ctx, ctx->in_buf, sizeof(ctx->in_buf));

			if (n < 0) {
				return PNG_ERR_IO;
			}
			if (n == 0) {
				return PNG_ERR_TRUNCATED;
			}
			ctx->in_pos = 0U;
			ctx->in_len = (size_t)n;
		}

		size_t avail = ctx->in_len - ctx->in_pos;
		size_t take = (avail < len) ? avail : len;

		if (dst != NULL) {
			memcpy(dst, &ctx->in_buf[ctx->in_pos], take);
			dst += take;
		}
		ctx->in_pos += take;
		len -= take;
	}
	return PNG_OK;
}

static int raw_skip(struct png_decoder_ctx *ctx, size_t len)
{
	return raw_read_exact(ctx, NULL, len);
}

/*
 * Advance across non-IDAT chunks until the next IDAT chunk with length > 0.
 */
static int advance_to_next_idat(struct png_decoder_ctx *ctx)
{
	uint8_t hdr[8];

	for (;;) {
		int rc = raw_read_exact(ctx, hdr, sizeof(hdr));

		if (rc != PNG_OK) {
			return rc;
		}

		uint32_t chunk_len = read_be32(&hdr[0]);

		if (memcmp(&hdr[4], "IDAT", 4) == 0) {
			if (chunk_len == 0U) {
				/* Empty IDAT chunk: skip 4-byte CRC and continue */
				rc = raw_skip(ctx, 4U);
				if (rc != PNG_OK) {
					return rc;
				}
				continue;
			}
			ctx->idat_rem = chunk_len;
			ctx->info.idat_bytes += chunk_len;
			return PNG_OK;
		}

		if (memcmp(&hdr[4], "IEND", 4) == 0) {
			ctx->saw_iend = true;
			ctx->idat_eof = true;
			(void)raw_skip(ctx, chunk_len + 4U);
			return PNG_ERR_TRUNCATED;
		}

		/* Skip ancillary or trailing chunks + 4-byte CRC */
		rc = raw_skip(ctx, (size_t)chunk_len + 4U);
		if (rc != PNG_OK) {
			return rc;
		}
	}
}

/* Read one byte from the concatenated IDAT stream */
static int idat_read_byte(struct png_decoder_ctx *ctx, uint8_t *out)
{
	if (ctx->idat_rem == 0U) {
		/* Skip CRC of the finished IDAT chunk */
		int rc = raw_skip(ctx, 4U);

		if (rc != PNG_OK) {
			return rc;
		}
		rc = advance_to_next_idat(ctx);
		if (rc != PNG_OK) {
			return rc;
		}
	}

	int rc = raw_read_exact(ctx, out, 1U);

	if (rc == PNG_OK) {
		ctx->idat_rem--;
	}
	return rc;
}

/* ---------------- DEFLATE Bitstream Reader (LSB-first) ---------------- */

static int deflate_read_bits(struct png_decoder_ctx *ctx, uint8_t nbits, uint32_t *out)
{
	while (ctx->bit_cnt < nbits) {
		uint8_t b = 0U;
		int rc = idat_read_byte(ctx, &b);

		if (rc != PNG_OK) {
			return rc;
		}
		ctx->bit_buf |= ((uint32_t)b << ctx->bit_cnt);
		ctx->bit_cnt += 8U;
	}

	*out = ctx->bit_buf & ((1UL << nbits) - 1UL);
	ctx->bit_buf >>= nbits;
	ctx->bit_cnt -= nbits;
	return PNG_OK;
}

static void deflate_align_byte(struct png_decoder_ctx *ctx)
{
	uint8_t drop = ctx->bit_cnt & 7U;

	ctx->bit_buf >>= drop;
	ctx->bit_cnt -= drop;
}

static int deflate_read_aligned_byte(struct png_decoder_ctx *ctx, uint8_t *out)
{
	if (ctx->bit_cnt >= 8U) {
		*out = (uint8_t)(ctx->bit_buf & 0xFFU);
		ctx->bit_buf >>= 8U;
		ctx->bit_cnt -= 8U;
		return PNG_OK;
	}
	return idat_read_byte(ctx, out);
}

/* ---------------- Canonical Huffman Build & Decode ---------------- */

static int huff_build(uint16_t count[16], uint16_t *sym, const uint8_t *lengths, int num_syms)
{
	uint16_t offs[16];
	int left = 1;

	memset(count, 0, sizeof(uint16_t) * 16U);
	for (int i = 0; i < num_syms; i++) {
		if (lengths[i] > 15U) {
			return PNG_ERR_CORRUPT_DEFLATE;
		}
		count[lengths[i]]++;
	}

	if (count[0] == num_syms) {
		/* Empty tree (valid for unused distance tree in some encoders) */
		return PNG_OK;
	}

	for (int len = 1; len <= 15; len++) {
		left <<= 1;
		left -= count[len];
		if (left < 0) {
			return PNG_ERR_CORRUPT_DEFLATE;
		}
	}

	offs[1] = 0U;
	for (int len = 1; len < 15; len++) {
		offs[len + 1] = offs[len] + count[len];
	}

	for (int i = 0; i < num_syms; i++) {
		if (lengths[i] != 0U) {
			sym[offs[lengths[i]]++] = (uint16_t)i;
		}
	}
	return PNG_OK;
}

static int huff_decode(struct png_decoder_ctx *ctx, const uint16_t count[16], const uint16_t *sym)
{
	int code = 0;
	int first = 0;
	int index = 0;

	for (int len = 1; len <= 15; len++) {
		uint32_t bit = 0U;
		int rc = deflate_read_bits(ctx, 1U, &bit);

		if (rc != PNG_OK) {
			return rc;
		}
		code |= (int)bit;
		int cnt = (int)count[len];

		if (code - cnt < first) {
			return (int)sym[index + (code - first)];
		}
		index += cnt;
		first = (first + cnt) << 1;
		code <<= 1;
	}
	return PNG_ERR_CORRUPT_DEFLATE;
}

/* ---------------- PNG Scanline Unfilter & OLED Render ---------------- */

static inline uint8_t paeth_predictor(uint8_t a, uint8_t b, uint8_t c)
{
	int ia = (int)a;
	int ib = (int)b;
	int ic = (int)c;
	int p = ia + ib - ic;
	int pa = (p >= ia) ? (p - ia) : (ia - p);
	int pb = (p >= ib) ? (p - ib) : (ib - p);
	int pc = (p >= ic) ? (p - ic) : (ic - p);

	if (pa <= pb && pa <= pc) {
		return a;
	}
	return (pb <= pc) ? b : c;
}

static int unfilter_row(struct png_decoder_ctx *ctx)
{
	uint8_t *cur = ctx->curr_row;
	const uint8_t *prev = ctx->prev_row;
	const uint16_t len = ctx->row_bytes;
	const uint8_t bpp = ctx->filter_bpp;

	switch (ctx->cur_filter) {
	case 0U: /* None */
		break;
	case 1U: /* Sub */
		for (uint16_t i = bpp; i < len; i++) {
			cur[i] = (uint8_t)(cur[i] + cur[i - bpp]);
		}
		break;
	case 2U: /* Up */
		for (uint16_t i = 0U; i < len; i++) {
			cur[i] = (uint8_t)(cur[i] + prev[i]);
		}
		break;
	case 3U: /* Average */
		for (uint16_t i = 0U; i < len; i++) {
			uint16_t a = (i >= bpp) ? cur[i - bpp] : 0U;
			uint16_t b = prev[i];

			cur[i] = (uint8_t)(cur[i] + ((a + b) >> 1));
		}
		break;
	case 4U: /* Paeth */
		for (uint16_t i = 0U; i < len; i++) {
			uint8_t a = (i >= bpp) ? cur[i - bpp] : 0U;
			uint8_t b = prev[i];
			uint8_t c = (i >= bpp) ? prev[i - bpp] : 0U;

			cur[i] = (uint8_t)(cur[i] + paeth_predictor(a, b, c));
		}
		break;
	default:
		return PNG_ERR_BAD_FILTER;
	}
	return PNG_OK;
}

static uint8_t extract_subbyte(const uint8_t *row, uint32_t x, uint8_t bit_depth)
{
	uint32_t pixels_per_byte = 8U / bit_depth;
	uint8_t byte_val = row[x / pixels_per_byte];
	uint32_t shift = (pixels_per_byte - 1U - (x % pixels_per_byte)) * bit_depth;
	uint8_t mask = (uint8_t)((1U << bit_depth) - 1U);

	return (byte_val >> shift) & mask;
}

static uint8_t pixel_to_luma(const struct png_decoder_ctx *ctx, uint32_t x)
{
	const uint8_t *row = ctx->curr_row;
	const uint8_t bd = ctx->info.bit_depth;

	switch (ctx->info.color_type) {
	case 0U: { /* Grayscale */
		if (bd == 8U) {
			return row[x];
		}
		uint8_t v = extract_subbyte(row, x, bd);
		uint8_t max_v = (uint8_t)((1U << bd) - 1U);

		return (uint8_t)(((uint32_t)v * 255U) / max_v);
	}
	case 2U: { /* RGB8 */
		const uint8_t *p = &row[x * 3U];

		return (uint8_t)((77U * p[0] + 150U * p[1] + 29U * p[2]) >> 8);
	}
	case 3U: { /* Indexed Palette */
		uint8_t idx = (bd == 8U) ? row[x] : extract_subbyte(row, x, bd);

		if (idx >= ctx->palette_entries) {
			return 0U;
		}
		const uint8_t *p = &ctx->palette[(uint32_t)idx * 3U];

		return (uint8_t)((77U * p[0] + 150U * p[1] + 29U * p[2]) >> 8);
	}
	case 4U: { /* Gray8 + Alpha8 (premultiplied onto black OLED background) */
		const uint8_t *p = &row[x * 2U];

		return (uint8_t)(((uint32_t)p[0] * p[1]) / 255U);
	}
	case 6U: { /* RGBA8 (premultiplied onto black OLED background) */
		const uint8_t *p = &row[x * 4U];
		uint32_t luma = (77U * p[0] + 150U * p[1] + 29U * p[2]) >> 8;

		return (uint8_t)((luma * p[3]) / 255U);
	}
	default:
		return 0U;
	}
}

static void render_row_to_oled(struct png_decoder_ctx *ctx, uint16_t y)
{
	uint8_t *page_row = &ctx->oled_fb[(y >> 3) * PNG_TARGET_WIDTH];
	uint8_t bit_mask = (uint8_t)(1U << (y & 7U));
	const uint8_t *bayer_row = bayer4x4[y & 3U];

	for (uint32_t x = 0U; x < PNG_TARGET_WIDTH; x++) {
		uint8_t luma = pixel_to_luma(ctx, x);
		bool lit = false;

		switch (ctx->mode) {
		case PNG_RENDER_THRESHOLD:
			lit = (luma >= ctx->threshold);
			break;
		case PNG_RENDER_BAYER4X4:
			lit = (luma > bayer_row[x & 3U]);
			break;
		case PNG_RENDER_INVERT:
			lit = (luma < ctx->threshold);
			break;
		default:
			lit = (luma >= ctx->threshold);
			break;
		}

		if (lit) {
			page_row[x] |= bit_mask;
		}
	}
}

/* Consume one uncompressed byte from DEFLATE output */
static int emit_byte(struct png_decoder_ctx *ctx, uint8_t b)
{
	ctx->window[ctx->win_pos] = b;
	ctx->win_pos = (uint16_t)((ctx->win_pos + 1U) & (PNG_WIN_SIZE - 1U));

	/* Update running Adler-32 */
	ctx->adler_s1 += b;
	if (ctx->adler_s1 >= 65521U) {
		ctx->adler_s1 -= 65521U;
	}
	ctx->adler_s2 += ctx->adler_s1;
	if (ctx->adler_s2 >= 65521U) {
		ctx->adler_s2 -= 65521U;
	}

	ctx->info.decoded_bytes++;

	if (ctx->cur_y >= PNG_TARGET_HEIGHT) {
		/* Ignore any extra trailing bytes beyond expected image rows */
		return PNG_OK;
	}

	if (ctx->row_pos == 0U) {
		ctx->cur_filter = b;
		ctx->row_pos = 1U;
		return PNG_OK;
	}

	ctx->curr_row[ctx->row_pos - 1U] = b;
	ctx->row_pos++;

	if (ctx->row_pos == (uint16_t)(1U + ctx->row_bytes)) {
		int rc = unfilter_row(ctx);

		if (rc != PNG_OK) {
			return rc;
		}
		render_row_to_oled(ctx, ctx->cur_y);
		memcpy(ctx->prev_row, ctx->curr_row, ctx->row_bytes);
		ctx->row_pos = 0U;
		ctx->cur_y++;
	}
	return PNG_OK;
}

/* ---------------- DEFLATE Block Decoders ---------------- */

static int decode_stored_block(struct png_decoder_ctx *ctx)
{
	uint8_t hdr[4];

	deflate_align_byte(ctx);
	for (int i = 0; i < 4; i++) {
		int rc = deflate_read_aligned_byte(ctx, &hdr[i]);

		if (rc != PNG_OK) {
			return rc;
		}
	}

	uint16_t len = (uint16_t)hdr[0] | ((uint16_t)hdr[1] << 8);
	uint16_t nlen = (uint16_t)hdr[2] | ((uint16_t)hdr[3] << 8);

	if ((uint16_t)(len ^ 0xFFFFU) != nlen) {
		return PNG_ERR_CORRUPT_DEFLATE;
	}

	for (uint16_t i = 0U; i < len; i++) {
		uint8_t b = 0U;
		int rc = deflate_read_aligned_byte(ctx, &b);

		if (rc != PNG_OK) {
			return rc;
		}
		rc = emit_byte(ctx, b);
		if (rc != PNG_OK) {
			return rc;
		}
	}
	return PNG_OK;
}

static int build_fixed_trees(struct png_decoder_ctx *ctx)
{
	uint8_t lens[288];
	int i = 0;

	for (; i < 144; i++) {
		lens[i] = 8U;
	}
	for (; i < 256; i++) {
		lens[i] = 9U;
	}
	for (; i < 280; i++) {
		lens[i] = 7U;
	}
	for (; i < 288; i++) {
		lens[i] = 8U;
	}

	int rc = huff_build(ctx->litlen.count, ctx->litlen.sym, lens, 288);

	if (rc != PNG_OK) {
		return rc;
	}

	for (i = 0; i < 32; i++) {
		lens[i] = 5U;
	}
	return huff_build(ctx->dist.count, ctx->dist.sym, lens, 32);
}

static int build_dynamic_trees(struct png_decoder_ctx *ctx)
{
	uint32_t v = 0U;
	int rc;

	rc = deflate_read_bits(ctx, 5U, &v);
	if (rc != PNG_OK) {
		return rc;
	}
	int hlit = (int)v + 257;

	rc = deflate_read_bits(ctx, 5U, &v);
	if (rc != PNG_OK) {
		return rc;
	}
	int hdist = (int)v + 1;

	rc = deflate_read_bits(ctx, 4U, &v);
	if (rc != PNG_OK) {
		return rc;
	}
	int hclen = (int)v + 4;

	if (hlit > 286 || hdist > 30) {
		return PNG_ERR_CORRUPT_DEFLATE;
	}

	uint8_t clen_lens[19];

	memset(clen_lens, 0, sizeof(clen_lens));
	for (int i = 0; i < hclen; i++) {
		rc = deflate_read_bits(ctx, 3U, &v);
		if (rc != PNG_OK) {
			return rc;
		}
		clen_lens[clen_order[i]] = (uint8_t)v;
	}

	uint16_t clen_count[16];
	uint16_t clen_sym[19];

	rc = huff_build(clen_count, clen_sym, clen_lens, 19);
	if (rc != PNG_OK) {
		return rc;
	}

	uint8_t all_lens[286 + 30];
	int total = hlit + hdist;
	int idx = 0;

	while (idx < total) {
		int sym = huff_decode(ctx, clen_count, clen_sym);

		if (sym < 0) {
			return sym;
		}

		if (sym < 16) {
			all_lens[idx++] = (uint8_t)sym;
		} else {
			uint8_t repeat_val = 0U;
			int repeat_cnt = 0;

			if (sym == 16) {
				if (idx == 0) {
					return PNG_ERR_CORRUPT_DEFLATE;
				}
				rc = deflate_read_bits(ctx, 2U, &v);
				if (rc != PNG_OK) {
					return rc;
				}
				repeat_val = all_lens[idx - 1];
				repeat_cnt = (int)v + 3;
			} else if (sym == 17) {
				rc = deflate_read_bits(ctx, 3U, &v);
				if (rc != PNG_OK) {
					return rc;
				}
				repeat_val = 0U;
				repeat_cnt = (int)v + 3;
			} else if (sym == 18) {
				rc = deflate_read_bits(ctx, 7U, &v);
				if (rc != PNG_OK) {
					return rc;
				}
				repeat_val = 0U;
				repeat_cnt = (int)v + 11;
			} else {
				return PNG_ERR_CORRUPT_DEFLATE;
			}

			if (idx + repeat_cnt > total) {
				return PNG_ERR_CORRUPT_DEFLATE;
			}
			while (repeat_cnt-- > 0) {
				all_lens[idx++] = repeat_val;
			}
		}
	}

	rc = huff_build(ctx->litlen.count, ctx->litlen.sym, &all_lens[0], hlit);
	if (rc != PNG_OK) {
		return rc;
	}
	return huff_build(ctx->dist.count, ctx->dist.sym, &all_lens[hlit], hdist);
}

static int decode_huffman_block(struct png_decoder_ctx *ctx)
{
	for (;;) {
		int sym = huff_decode(ctx, ctx->litlen.count, ctx->litlen.sym);

		if (sym < 0) {
			return sym;
		}

		if (sym < 256) {
			int rc = emit_byte(ctx, (uint8_t)sym);

			if (rc != PNG_OK) {
				return rc;
			}
		} else if (sym == 256) {
			return PNG_OK;
		} else if (sym <= 285) {
			uint32_t extra = 0U;
			int lidx = sym - 257;
			int rc;

			if (len_extra[lidx] > 0U) {
				rc = deflate_read_bits(ctx, len_extra[lidx], &extra);
				if (rc != PNG_OK) {
					return rc;
				}
			}
			uint32_t copy_len = len_base[lidx] + extra;

			int dsym = huff_decode(ctx, ctx->dist.count, ctx->dist.sym);

			if (dsym < 0) {
				return dsym;
			}
			if (dsym >= 30) {
				return PNG_ERR_CORRUPT_DEFLATE;
			}

			extra = 0U;
			if (dist_extra[dsym] > 0U) {
				rc = deflate_read_bits(ctx, dist_extra[dsym], &extra);
				if (rc != PNG_OK) {
					return rc;
				}
			}
			uint32_t copy_dist = dist_base[dsym] + extra;

			if (copy_dist == 0U || copy_dist > PNG_WIN_SIZE) {
				return PNG_ERR_CORRUPT_DEFLATE;
			}

			for (uint32_t i = 0U; i < copy_len; i++) {
				uint16_t src_pos = (uint16_t)((ctx->win_pos - copy_dist) & (PNG_WIN_SIZE - 1U));
				uint8_t b = ctx->window[src_pos];

				rc = emit_byte(ctx, b);
				if (rc != PNG_OK) {
					return rc;
				}
			}
		} else {
			return PNG_ERR_CORRUPT_DEFLATE;
		}
	}
}

static int inflate_zlib_stream(struct png_decoder_ctx *ctx)
{
	uint8_t cmf = 0U;
	uint8_t flg = 0U;
	int rc;

	rc = idat_read_byte(ctx, &cmf);
	if (rc != PNG_OK) {
		return rc;
	}
	rc = idat_read_byte(ctx, &flg);
	if (rc != PNG_OK) {
		return rc;
	}

	/* Validate RFC 1950 header */
	if ((cmf & 0x0FU) != 8U || ((cmf >> 4) > 7U)) {
		return PNG_ERR_BAD_ZLIB_HEADER;
	}
	if (((((uint16_t)cmf << 8) | flg) % 31U) != 0U) {
		return PNG_ERR_BAD_ZLIB_HEADER;
	}
	if ((flg & 0x20U) != 0U) {
		/* Preset dictionary forbidden in PNG */
		return PNG_ERR_BAD_ZLIB_HEADER;
	}

	uint32_t bfinal = 0U;

	do {
		uint32_t btype = 0U;

		rc = deflate_read_bits(ctx, 1U, &bfinal);
		if (rc != PNG_OK) {
			return rc;
		}
		rc = deflate_read_bits(ctx, 2U, &btype);
		if (rc != PNG_OK) {
			return rc;
		}

		if (btype == 0U) {
			rc = decode_stored_block(ctx);
		} else if (btype == 1U) {
			rc = build_fixed_trees(ctx);
			if (rc == PNG_OK) {
				rc = decode_huffman_block(ctx);
			}
		} else if (btype == 2U) {
			rc = build_dynamic_trees(ctx);
			if (rc == PNG_OK) {
				rc = decode_huffman_block(ctx);
			}
		} else {
			return PNG_ERR_CORRUPT_DEFLATE;
		}

		if (rc != PNG_OK) {
			return rc;
		}
	} while (bfinal == 0U);

	/* Verify 4-byte Adler-32 trailer */
	deflate_align_byte(ctx);
	uint8_t trailer[4];

	for (int i = 0; i < 4; i++) {
		rc = deflate_read_aligned_byte(ctx, &trailer[i]);
		if (rc != PNG_OK) {
			return rc;
		}
	}

	uint32_t expected_adler = read_be32(trailer);
	uint32_t actual_adler = (ctx->adler_s2 << 16) | ctx->adler_s1;

	if (expected_adler != actual_adler) {
		return PNG_ERR_BAD_ADLER32;
	}

	return PNG_OK;
}

/* ---------------- Top-Level PNG Parser ---------------- */

static int parse_ihdr(struct png_decoder_ctx *ctx, uint32_t len)
{
	uint8_t buf[13];

	if (len != 13U) {
		return PNG_ERR_BAD_CHUNK;
	}
	int rc = raw_read_exact(ctx, buf, sizeof(buf));

	if (rc != PNG_OK) {
		return rc;
	}
	/* Skip CRC */
	rc = raw_skip(ctx, 4U);
	if (rc != PNG_OK) {
		return rc;
	}

	uint32_t w = read_be32(&buf[0]);
	uint32_t h = read_be32(&buf[4]);
	uint8_t bd = buf[8];
	uint8_t ct = buf[9];
	uint8_t comp = buf[10];
	uint8_t filt = buf[11];
	uint8_t interlace = buf[12];

	ctx->info.width = w;
	ctx->info.height = h;
	ctx->info.bit_depth = bd;
	ctx->info.color_type = ct;
	ctx->info.interlace = interlace;

	if (w != PNG_TARGET_WIDTH || h != PNG_TARGET_HEIGHT) {
		return PNG_ERR_UNSUPPORTED_SIZE;
	}
	if (comp != 0U || filt != 0U || interlace != 0U) {
		return PNG_ERR_UNSUPPORTED_FORMAT;
	}

	uint8_t channels = 0U;

	switch (ct) {
	case 0U: /* Grayscale */
		if (bd != 1U && bd != 2U && bd != 4U && bd != 8U) {
			return PNG_ERR_UNSUPPORTED_FORMAT;
		}
		channels = 1U;
		break;
	case 2U: /* RGB */
		if (bd != 8U) {
			return PNG_ERR_UNSUPPORTED_FORMAT;
		}
		channels = 3U;
		break;
	case 3U: /* Indexed Palette */
		if (bd != 1U && bd != 2U && bd != 4U && bd != 8U) {
			return PNG_ERR_UNSUPPORTED_FORMAT;
		}
		channels = 1U;
		break;
	case 4U: /* Grayscale + Alpha */
		if (bd != 8U) {
			return PNG_ERR_UNSUPPORTED_FORMAT;
		}
		channels = 2U;
		break;
	case 6U: /* RGBA */
		if (bd != 8U) {
			return PNG_ERR_UNSUPPORTED_FORMAT;
		}
		channels = 4U;
		break;
	default:
		return PNG_ERR_UNSUPPORTED_FORMAT;
	}

	uint32_t bits_per_pixel = (uint32_t)channels * bd;
	uint32_t row_bytes = (w * bits_per_pixel + 7U) / 8U;

	if (row_bytes == 0U || row_bytes > PNG_MAX_ROW_BYTES) {
		return PNG_ERR_UNSUPPORTED_FORMAT;
	}

	ctx->row_bytes = (uint16_t)row_bytes;
	ctx->filter_bpp = (uint8_t)((bits_per_pixel + 7U) / 8U);
	ctx->saw_ihdr = true;
	return PNG_OK;
}

static int parse_plte(struct png_decoder_ctx *ctx, uint32_t len)
{
	if (len == 0U || (len % 3U) != 0U || len > sizeof(ctx->palette)) {
		return PNG_ERR_BAD_CHUNK;
	}
	int rc = raw_read_exact(ctx, ctx->palette, len);

	if (rc != PNG_OK) {
		return rc;
	}
	rc = raw_skip(ctx, 4U);
	if (rc != PNG_OK) {
		return rc;
	}
	ctx->palette_entries = (uint16_t)(len / 3U);
	ctx->saw_plte = true;
	return PNG_OK;
}

int png_decode_to_oled128x64(struct png_decoder_ctx *ctx,
			     png_read_fn read_cb,
			     void *read_ctx,
			     uint8_t oled_fb[PNG_OLED_FB_SIZE],
			     enum png_render_mode mode,
			     uint8_t threshold,
			     struct png_image_info *info_out)
{
	uint8_t sig[PNG_SIG_LEN];
	uint8_t hdr[8];
	int rc;

	if (ctx == NULL || read_cb == NULL || oled_fb == NULL) {
		return PNG_ERR_INVALID_ARG;
	}

	memset(ctx, 0, sizeof(*ctx));
	memset(oled_fb, 0, PNG_OLED_FB_SIZE);

	ctx->read_cb = read_cb;
	ctx->read_ctx = read_ctx;
	ctx->oled_fb = oled_fb;
	ctx->mode = mode;
	ctx->threshold = threshold;
	ctx->adler_s1 = 1U;
	ctx->adler_s2 = 0U;

	/* 1. Verify 8-byte PNG signature */
	rc = raw_read_exact(ctx, sig, sizeof(sig));
	if (rc != PNG_OK) {
		return rc;
	}
	if (memcmp(sig, png_signature, sizeof(png_signature)) != 0) {
		return PNG_ERR_BAD_SIGNATURE;
	}

	/* 2. Parse chunks until first non-empty IDAT */
	for (;;) {
		rc = raw_read_exact(ctx, hdr, sizeof(hdr));
		if (rc != PNG_OK) {
			return rc;
		}
		uint32_t chunk_len = read_be32(&hdr[0]);

		if (!ctx->saw_ihdr) {
			if (memcmp(&hdr[4], "IHDR", 4) != 0) {
				return PNG_ERR_BAD_CHUNK;
			}
			rc = parse_ihdr(ctx, chunk_len);
			if (rc != PNG_OK) {
				return rc;
			}
			continue;
		}

		if (memcmp(&hdr[4], "PLTE", 4) == 0) {
			rc = parse_plte(ctx, chunk_len);
			if (rc != PNG_OK) {
				return rc;
			}
		} else if (memcmp(&hdr[4], "IDAT", 4) == 0) {
			if (ctx->info.color_type == 3U && !ctx->saw_plte) {
				return PNG_ERR_MISSING_PLTE;
			}
			if (chunk_len == 0U) {
				rc = raw_skip(ctx, 4U);
				if (rc != PNG_OK) {
					return rc;
				}
				continue;
			}
			ctx->idat_rem = chunk_len;
			ctx->info.idat_bytes += chunk_len;
			break;
		} else if (memcmp(&hdr[4], "IEND", 4) == 0) {
			return PNG_ERR_TRUNCATED;
		} else {
			/* Skip ancillary chunks (tEXt, gAMA, pHYs, tRNS, sRGB, etc.) + CRC */
			rc = raw_skip(ctx, (size_t)chunk_len + 4U);
			if (rc != PNG_OK) {
				return rc;
			}
		}
	}

	/* 3. Inflate zlib/DEFLATE stream and render scanlines on the fly */
	rc = inflate_zlib_stream(ctx);
	if (rc != PNG_OK) {
		return rc;
	}

	if (ctx->cur_y < PNG_TARGET_HEIGHT) {
		return PNG_ERR_TRUNCATED;
	}

	if (info_out != NULL) {
		*info_out = ctx->info;
	}
	return PNG_OK;
}

const char *png_err_str(int err)
{
	switch (err) {
	case PNG_OK:                     return "OK";
	case PNG_ERR_INVALID_ARG:        return "INVALID_ARG";
	case PNG_ERR_IO:                 return "IO_ERR";
	case PNG_ERR_BAD_SIGNATURE:      return "BAD_SIGNATURE";
	case PNG_ERR_BAD_CHUNK:          return "BAD_CHUNK";
	case PNG_ERR_UNSUPPORTED_SIZE:   return "SIZE_MUST_BE_128x64";
	case PNG_ERR_UNSUPPORTED_FORMAT: return "UNSUPPORTED_FORMAT";
	case PNG_ERR_MISSING_PLTE:       return "MISSING_PLTE";
	case PNG_ERR_BAD_ZLIB_HEADER:    return "BAD_ZLIB_HEADER";
	case PNG_ERR_CORRUPT_DEFLATE:    return "CORRUPT_DEFLATE";
	case PNG_ERR_BAD_FILTER:         return "BAD_FILTER";
	case PNG_ERR_BAD_ADLER32:        return "BAD_ADLER32";
	case PNG_ERR_TRUNCATED:          return "TRUNCATED";
	default:                         return "UNKNOWN";
	}
}

const char *png_render_mode_str(enum png_render_mode mode)
{
	switch (mode) {
	case PNG_RENDER_THRESHOLD: return "THRESHOLD";
	case PNG_RENDER_BAYER4X4:  return "BAYER4x4";
	case PNG_RENDER_INVERT:    return "INVERT";
	default:                   return "UNKNOWN";
	}
}
