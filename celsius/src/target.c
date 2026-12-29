/* SPDX-License-Identifier: MIT */
/* Render targets, CPU readback and image files. */
#include <stdlib.h>

#include "internal.h"

/*
 * Tile regions take {1,3,5,7} * 2^n * 256 bytes, at most 0xe000. Odd multiples of 256
 * are left out: with 1280 or 1792 bytes a 16-bit frame took 1.05 to 1.35 times as long
 * as with any of 1536, 2048, 2560 and 4096 (P3Mark on an NV11 rev b2).
 */
uint32_t cel_tile_pitch(uint32_t bytes)
{
	uint32_t best = 0;

	for (uint32_t odd = 1; odd <= 7; odd += 2) {
		uint32_t p = odd * 512;

		while (p < bytes)
			p *= 2;
		if (!best || p < best)
			best = p;
	}
	return best;
}

int cel_target_create_sharing(cel_device *dev, const cel_target_desc *desc, cel_buffer *zeta,
			      cel_target **out)
{
	struct cel_buffer_hint hint = { 0 };
	cel_target *t;
	uint32_t cpp;
	int err;

	*out = NULL;
	if (!desc->width || !desc->height || desc->width > 2048 || desc->height > 2048)
		return cel_set_error(dev, -EINVAL, "render target size out of range");
	if (desc->color != CEL_FMT_A8R8G8B8 && desc->color != CEL_FMT_X8R8G8B8 &&
	    desc->color != CEL_FMT_R5G6B5)
		return cel_set_error(dev, -EINVAL, "not a renderable colour format");
	cpp = cel_format_cpp(desc->color);
	if (desc->depth != CEL_FMT_NONE &&
	    desc->depth != (cpp == 4 ? CEL_FMT_Z24S8 : CEL_FMT_Z16))
		return cel_set_error(dev, -EINVAL, "colour and depth must have the same size");

	t = calloc(1, sizeof(*t));
	if (!t)
		return -ENOMEM;
	t->dev = dev;
	t->desc = *desc;
	t->color_pitch = cel_tile_pitch(desc->width * cpp);
	t->zeta_pitch = t->color_pitch;

	hint.tile_pitch = t->color_pitch;
	hint.cpp = cpp;
	err = cel_buffer_create_hinted(dev, (size_t)t->color_pitch * desc->height,
				       CEL_BUF_VRAM_LOW, &hint, &t->color);
	if (zeta) {
		t->zeta = zeta;
		t->borrowed_zeta = true;
	} else if (!err && desc->depth != CEL_FMT_NONE) {
		hint.zeta = true;
		err = cel_buffer_create_hinted(dev, (size_t)t->zeta_pitch * desc->height,
					       CEL_BUF_VRAM_HIGH, &hint, &t->zeta);
	}
	if (err) {
		cel_target_destroy(t);
		return err;
	}
	*out = t;
	return 0;
}

int cel_target_create(cel_device *dev, const cel_target_desc *desc, cel_target **out)
{
	return cel_target_create_sharing(dev, desc, NULL, out);
}

void cel_target_destroy(cel_target *t)
{
	if (!t)
		return;
	cel_buffer_destroy(t->color);
	if (!t->borrowed_zeta)
		cel_buffer_destroy(t->zeta);
	free(t);
}

void cel_target_get_desc(const cel_target *t, cel_target_desc *desc)
{
	*desc = t->desc;
}

cel_buffer *cel_target_color_buffer(cel_target *t)
{
	return t->color;
}

cel_buffer *cel_target_depth_buffer(cel_target *t)
{
	return t->zeta;
}

uint32_t cel_target_color_pitch(const cel_target *t)
{
	return t->color_pitch;
}

uint32_t cel_target_depth_pitch(const cel_target *t)
{
	return t->zeta ? t->zeta_pitch : 0;
}

/* ------------------------------------------------------------- readback */

int cel_target_read_color(cel_target *t, uint32_t *argb)
{
	const uint8_t *row = t->color->map;
	int err = cel_wait_idle(t->dev);

	if (err)
		return err;
	for (uint32_t y = 0; y < t->desc.height; y++, row += t->color_pitch) {
		const uint32_t *p32 = (const uint32_t *)row;
		const uint16_t *p16 = (const uint16_t *)row;

		for (uint32_t x = 0; x < t->desc.width; x++) {
			uint32_t r, g, b;

			switch (t->desc.color) {
			case CEL_FMT_A8R8G8B8:
				*argb++ = p32[x];
				break;
			case CEL_FMT_X8R8G8B8:
				*argb++ = p32[x] | 0xff000000u;
				break;
			default:
				r = p16[x] >> 11;
				g = p16[x] >> 5 & 0x3f;
				b = p16[x] & 0x1f;
				*argb++ = 0xff000000u | (r << 3 | r >> 2) << 16 |
					  (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
			}
		}
	}
	return 0;
}

int cel_target_read_depth(cel_target *t, uint32_t *depth, uint8_t *stencil)
{
	const uint8_t *row;
	int err;

	if (!t->zeta)
		return cel_set_error(t->dev, -EINVAL, "target has no depth buffer");
	err = cel_wait_idle(t->dev);
	if (err)
		return err;
	row = t->zeta->map;
	for (uint32_t y = 0; y < t->desc.height; y++, row += t->zeta_pitch) {
		for (uint32_t x = 0; x < t->desc.width; x++) {
			uint32_t v = t->desc.depth == CEL_FMT_Z24S8 ?
				     ((const uint32_t *)row)[x] :
				     (uint32_t)((const uint16_t *)row)[x] << 8;

			if (depth)
				*depth++ = v >> 8;
			if (stencil)
				*stencil++ = (uint8_t)v;
		}
	}
	return 0;
}

/* ---------------------------------------------------------- image files */

/* Pixels at bpp bytes each. False: more than an image or this host can have. */
static bool image_size(uint32_t w, uint32_t h, uint32_t bpp, uint32_t *bytes)
{
	const uint32_t max = INT32_MAX - 1024;	/* leave room for headers */

	if (!w || !h || w > max / bpp || h > max / (w * bpp))
		return false;
	*bytes = w * h * bpp;
	return true;
}

struct writer {
	FILE *f;
	uint32_t crc, adler_a, adler_b;
	uint32_t crc_table[256];
};

static void put_bytes(struct writer *w, const void *data, size_t n)
{
	const uint8_t *p = data;

	fwrite(data, 1, n, w->f);
	for (size_t i = 0; i < n; i++)
		w->crc = w->crc_table[(w->crc ^ p[i]) & 0xff] ^ w->crc >> 8;
}

static void put_be32(struct writer *w, uint32_t v)
{
	const uint8_t b[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8),
			       (uint8_t)v };

	put_bytes(w, b, 4);
}

static int finish(FILE *f)
{
	int bad = ferror(f);

	return fclose(f) || bad ? -EIO : 0;
}

int cel_write_ppm(const char *path, uint32_t w, uint32_t h, const uint32_t *argb)
{
	uint32_t bytes;
	FILE *f;

	if (!image_size(w, h, sizeof(*argb), &bytes))
		return -EINVAL;
	f = fopen(path, "wb");
	if (!f)
		return -errno;
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	for (size_t i = 0; i < (size_t)w * h; i++) {
		const uint8_t rgb[3] = { (uint8_t)(argb[i] >> 16), (uint8_t)(argb[i] >> 8),
					 (uint8_t)argb[i] };

		fwrite(rgb, 1, 3, f);
	}
	return finish(f);
}

int cel_write_bmp(const char *path, uint32_t w, uint32_t h, const uint32_t *argb)
{
	uint32_t bytes = 0;
	const bool ok = image_size(w, h, 4, &bytes);
	uint8_t hdr[54] = { 'B', 'M' };
	const uint32_t field[][2] = {	/* offset, value */
		{ 2, 54 + bytes }, { 10, 54 }, { 14, 40 }, { 18, w }, { 22, 0u - h },
		{ 26, 32u << 16 | 1 }, { 34, bytes }, { 38, 2835 }, { 42, 2835 },
	};
	FILE *f;

	if (!ok)
		return -EINVAL;
	f = fopen(path, "wb");
	if (!f)
		return -errno;
	for (size_t i = 0; i < CEL_ARRAY_SIZE(field); i++)
		for (uint32_t b = 0; b < 4; b++)
			hdr[field[i][0] + b] = (uint8_t)(field[i][1] >> 8 * b);
	fwrite(hdr, 1, sizeof(hdr), f);
	fwrite(argb, 4, (size_t)w * h, f);	/* little endian: B, G, R, A */
	return finish(f);
}

/* 24-bit PNG with stored deflate blocks, one per row. */
int cel_write_png(const char *path, uint32_t w, uint32_t h, const uint32_t *argb)
{
	static const uint8_t magic[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
	static const uint8_t ihdr_tail[5] = { 8, 2, 0, 0, 0 };	/* 8-bit RGB */
	static const uint8_t zlib_hdr[2] = { 0x78, 0x01 };
	const uint32_t max_width = (65535 - 1) / 3;	/* a row per stored block */
	struct writer wr = { .adler_a = 1 };
	uint32_t row, bytes;
	uint8_t *line;

	/* The second limit is that of a PNG chunk's length. */
	if (w > max_width || !image_size(w, h, 4, &bytes) || h > (INT32_MAX - 6) / (6 + w * 3))
		return -EINVAL;
	row = 1 + w * 3;
	line = malloc(row);
	if (!line)
		return -ENOMEM;
	wr.f = fopen(path, "wb");
	if (!wr.f) {
		free(line);
		return -errno;
	}
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;

		for (int k = 0; k < 8; k++)
			c = c & 1 ? 0xedb88320u ^ c >> 1 : c >> 1;
		wr.crc_table[i] = c;
	}

	fwrite(magic, 1, sizeof(magic), wr.f);
	put_be32(&wr, 13);
	wr.crc = ~0u;
	put_bytes(&wr, "IHDR", 4);
	put_be32(&wr, w);
	put_be32(&wr, h);
	put_bytes(&wr, ihdr_tail, sizeof(ihdr_tail));
	put_be32(&wr, ~wr.crc);

	put_be32(&wr, 2 + h * (5 + row) + 4);
	wr.crc = ~0u;
	put_bytes(&wr, "IDAT", 4);
	put_bytes(&wr, zlib_hdr, 2);
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t block[5] = { y == h - 1, (uint8_t)row, (uint8_t)(row >> 8),
					   (uint8_t)~row, (uint8_t)(~row >> 8) };

		line[0] = 0;	/* no filter */
		for (uint32_t x = 0; x < w; x++, argb++) {
			line[1 + x * 3] = (uint8_t)(*argb >> 16);
			line[2 + x * 3] = (uint8_t)(*argb >> 8);
			line[3 + x * 3] = (uint8_t)*argb;
		}
		for (uint32_t i = 0; i < row; i++) {
			wr.adler_a = (wr.adler_a + line[i]) % 65521;
			wr.adler_b = (wr.adler_b + wr.adler_a) % 65521;
		}
		put_bytes(&wr, block, sizeof(block));
		put_bytes(&wr, line, row);
	}
	put_be32(&wr, wr.adler_b << 16 | wr.adler_a);
	put_be32(&wr, ~wr.crc);

	put_be32(&wr, 0);
	wr.crc = ~0u;
	put_bytes(&wr, "IEND", 4);
	put_be32(&wr, ~wr.crc);
	free(line);
	return finish(wr.f);
}

int cel_target_screenshot(cel_target *t, const char *path)
{
	const char *ext = strrchr(path, '.');
	int (*write)(const char *, uint32_t, uint32_t, const uint32_t *);
	uint32_t *argb;
	int err;

	if (ext && !strcmp(ext, ".ppm"))
		write = cel_write_ppm;
	else if (ext && !strcmp(ext, ".bmp"))
		write = cel_write_bmp;
	else if (ext && !strcmp(ext, ".png"))
		write = cel_write_png;
	else
		return cel_set_error(t->dev, -EINVAL, "%s: use .ppm, .bmp or .png", path);

	argb = malloc((size_t)t->desc.width * t->desc.height * sizeof(*argb));
	if (!argb)
		return -ENOMEM;
	err = cel_target_read_color(t, argb);
	if (!err) {
		err = write(path, t->desc.width, t->desc.height, argb);
		if (err)
			cel_set_error(t->dev, err, "%s: %s", path, strerror(-err));
	}
	free(argb);
	return err;
}
