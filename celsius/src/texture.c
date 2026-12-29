/* SPDX-License-Identifier: MIT */
/* Texture layout, Morton swizzling, uploads and procedural lookup maps. */
#include <math.h>
#include <stdlib.h>

#include "internal.h"

uint32_t cel_format_cpp(cel_format f)
{
	switch (f) {
	case CEL_FMT_A8R8G8B8:
	case CEL_FMT_X8R8G8B8:
	case CEL_FMT_Z24S8:
		return 4;
	case CEL_FMT_R5G6B5:
	case CEL_FMT_A1R5G5B5:
	case CEL_FMT_A4R4G4B4:
	case CEL_FMT_Z16:
		return 2;
	case CEL_FMT_L8:
	case CEL_FMT_I8:
		return 1;
	default:
		return 0;
	}
}

/* Bytes per 4x4 block, or 0 for uncompressed formats. */
static uint32_t block_size(cel_format f)
{
	switch (f) {
	case CEL_FMT_DXT1:
		return 8;
	case CEL_FMT_DXT3:
	case CEL_FMT_DXT5:
		return 16;
	default:
		return 0;
	}
}

/* ---------------------------------------------------------------- Morton */

/* Spread the low 16 bits of x over the even bit positions. */
static uint32_t spread_bits(uint32_t x)
{
	x &= 0xffff;
	x = (x | x << 8) & 0x00ff00ff;
	x = (x | x << 4) & 0x0f0f0f0f;
	x = (x | x << 2) & 0x33333333;
	x = (x | x << 1) & 0x55555555;
	return x;
}

/*
 * x and y bits interleave, x first, up to the smaller dimension; the remaining
 * high bits of the larger one follow linearly.
 */
uint32_t cel_swizzle_offset(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	uint32_t k = cel_log2(CEL_MIN(w, h));
	uint32_t mask = (1u << k) - 1;

	return spread_bits(x & mask) | spread_bits(y & mask) << 1 |
	       ((x & ~mask) | (y & ~mask)) << k;
}

/* --------------------------------------------------------------- layout */

static uint32_t level_dim(uint32_t base, uint32_t level)
{
	return CEL_MAX(base >> level, 1u);
}

static uint32_t level_bytes(const cel_texture_desc *d, uint32_t level)
{
	uint32_t w = level_dim(d->width, level), h = level_dim(d->height, level);
	uint32_t bs = block_size(d->format);

	return bs ? (w + 3) / 4 * ((h + 3) / 4) * bs : w * h * cel_format_cpp(d->format);
}

/* NULL if the hardware can sample such a texture, else the reason it cannot. */
static const char *check_desc(const cel_texture_desc *d)
{
	if (d->format >= CEL_FMT_Z24S8)
		return "not a texture format";
	if (!d->width || !d->height || d->width > 2048 || d->height > 2048)
		return "texture size out of range";
	if (d->kind == CEL_TEX_RECT) {
		if (d->width & 1 || d->width > 2046 || d->height > 2047)
			return "RECT textures need an even width up to 2046 and height up to 2047";
		if (d->levels != 1)
			return "RECT textures have no mipmaps";
		if (d->format != CEL_FMT_A8R8G8B8 && d->format != CEL_FMT_X8R8G8B8 &&
		    d->format != CEL_FMT_R5G6B5 && d->format != CEL_FMT_A1R5G5B5 &&
		    d->format != CEL_FMT_I8)
			return "format has no RECT variant";
		return NULL;
	}
	if (!cel_is_pot(d->width) || !cel_is_pot(d->height))
		return "2D and cube textures must be powers of two";
	if (d->levels > cel_log2(CEL_MAX(d->width, d->height)) + 1)
		return "too many mipmap levels";
	if (d->kind == CEL_TEX_CUBE) {
		bool wide = d->format == CEL_FMT_A8R8G8B8 || d->format == CEL_FMT_X8R8G8B8 ||
			    d->format == CEL_FMT_DXT3 || d->format == CEL_FMT_DXT5;

		if (d->width != d->height)
			return "cube faces must be square";
		if (d->width > (wide ? 512u : 1024u))
			return "cube faces are too large for this format";
	} else if (d->kind != CEL_TEX_2D) {
		return "unknown texture kind";
	}
	return NULL;
}

int cel_texture_create(cel_device *dev, const cel_texture_desc *desc, cel_texture **out)
{
	uint32_t faces = desc->kind == CEL_TEX_CUBE ? 6 : 1;
	uint32_t size = 0;
	const char *why;
	cel_texture *tex;
	int err;

	*out = NULL;
	tex = calloc(1, sizeof(*tex));
	if (!tex)
		return -ENOMEM;
	tex->dev = dev;
	tex->desc = *desc;
	tex->desc.height = CEL_MAX(desc->height, 1u);
	tex->desc.levels = CEL_MAX(desc->levels, 1u);
	tex->owns_buf = true;
	why = check_desc(&tex->desc);
	if (why) {
		err = cel_set_error(dev, -EINVAL, "%s", why);
		goto fail;
	}

	if (desc->kind == CEL_TEX_RECT) {
		tex->pitch = CEL_ALIGN(desc->width * cel_format_cpp(desc->format), 64u);
		size = tex->pitch * tex->desc.height;
	} else {
		for (uint32_t l = 0; l < tex->desc.levels; l++) {
			uint32_t bytes = level_bytes(&tex->desc, l);

			if (bytes > 16)	/* smaller levels are packed */
				size = CEL_ALIGN(size, 64u);
			tex->level_offset[l] = size;
			size += bytes;
		}
	}
	tex->face_size = CEL_ALIGN(size, 128u);
	err = cel_buffer_create(dev, (size_t)tex->face_size * faces,
				desc->agp ? CEL_BUF_AGP : CEL_BUF_VRAM_LOW, &tex->buf);
	if (err)
		goto fail;
	*out = tex;
	return 0;
fail:
	free(tex);
	return err;
}

void cel_texture_destroy(cel_texture *tex)
{
	if (!tex)
		return;
	for (int f = 0; f < 6; f++)
		free(tex->shadow[f]);
	if (tex->owns_buf)
		cel_buffer_destroy(tex->buf);
	free(tex);
}

void cel_texture_get_desc(const cel_texture *tex, cel_texture_desc *desc)
{
	*desc = tex->desc;
}

int cel_texture_from_target(cel_target *target, cel_texture **out)
{
	cel_texture *tex;

	*out = NULL;
	if (target->desc.width & 1 || target->desc.width > 2046 || target->desc.height > 2047)
		return cel_set_error(target->dev, -EINVAL, "target cannot be a RECT texture");
	tex = calloc(1, sizeof(*tex));
	if (!tex)
		return -ENOMEM;
	tex->dev = target->dev;
	tex->desc = (cel_texture_desc){
		.kind = CEL_TEX_RECT,
		.format = target->desc.color,
		.width = target->desc.width,
		.height = target->desc.height,
		.levels = 1,
	};
	tex->buf = target->color;
	tex->pitch = target->color_pitch;
	tex->face_size = tex->pitch * tex->desc.height;
	*out = tex;
	return 0;
}

/* -------------------------------------------------------------- uploads */

/*
 * Buffers are mapped write-combined: a write that does not continue the last
 * one flushes a partial line over the bus, and reads are not cached at all. So
 * swizzling and filtering happen in ordinary memory, and finished levels go out
 * in one sequential copy each.
 */

static void swizzle(uint8_t *dst, uint32_t *col, const uint8_t *src, size_t pitch,
		    uint32_t w, uint32_t h, uint32_t cpp)
{
	for (uint32_t x = 0; x < w; x++)
		col[x] = cel_swizzle_offset(x, 0, w, h);
	for (uint32_t y = 0; y < h; y++, src += pitch) {
		uint32_t row = cel_swizzle_offset(0, y, w, h);

		for (uint32_t x = 0; x < w; x++) {
			uint32_t o = row | col[x];

			if (cpp == 4)
				memcpy(dst + o * 4, src + x * 4, 4);
			else if (cpp == 2)
				memcpy(dst + o * 2, src + x * 2, 2);
			else
				dst[o] = src[x];
		}
	}
}

static bool can_filter(const cel_texture_desc *d)
{
	uint32_t cpp = cel_format_cpp(d->format);

	return d->kind != CEL_TEX_RECT && (cpp == 4 || cpp == 1);
}

int cel_texture_upload(cel_texture *tex, uint32_t face, uint32_t level,
		       const void *src, size_t src_pitch)
{
	const cel_texture_desc *d = &tex->desc;
	uint32_t bs = block_size(d->format), cpp = cel_format_cpp(d->format);
	uint32_t w, h, row;
	uint8_t *dst;

	if (face >= (d->kind == CEL_TEX_CUBE ? 6u : 1u) || level >= d->levels)
		return cel_set_error(tex->dev, -EINVAL, "no such texture face or level");
	w = level_dim(d->width, level);
	h = level_dim(d->height, level);
	if (bs) {
		w = (w + 3) / 4;
		h = (h + 3) / 4;
	}
	row = w * (bs ? bs : cpp);
	if (!src_pitch)
		src_pitch = row;
	dst = (uint8_t *)tex->buf->map + face * tex->face_size + tex->level_offset[level];

	if (d->kind != CEL_TEX_RECT && !bs) {
		size_t bytes = (size_t)row * h;
		uint8_t *tmp = malloc(CEL_ALIGN(bytes, (size_t)4) + w * sizeof(uint32_t));

		if (!tmp)
			return cel_set_error(tex->dev, -ENOMEM, "no memory to swizzle a texture");
		swizzle(tmp, (uint32_t *)(tmp + CEL_ALIGN(bytes, (size_t)4)), src, src_pitch, w, h,
			cpp);
		memcpy(dst, tmp, bytes);
		free(tex->shadow[face]);
		tex->shadow[face] = NULL;
		if (!level && d->levels > 1 && can_filter(d))
			tex->shadow[face] = tmp;
		else
			free(tmp);
		return 0;
	}
	for (uint32_t y = 0; y < h; y++)
		memcpy(dst + (size_t)y * (bs ? row : tex->pitch),
		       (const uint8_t *)src + y * src_pitch, row);
	return 0;
}

/*
 * Halve a swizzled image of n texels in place. Morton order keeps the 2x2 block
 * behind each new texel together, so this is a linear pass; if one dimension is
 * already 1 (flat), the blocks are pairs.
 */
static void halve(uint8_t *p, uint32_t n, bool flat, uint32_t cpp)
{
	const uint32_t block = flat ? 2 : 4;
	const uint8_t *src = p;

	for (uint32_t i = 0; i < n / block; i++, p += cpp, src += block * cpp) {
		for (uint32_t c = 0; c < cpp; c++) {
			uint32_t sum = (uint32_t)src[c] + src[cpp + c];

			sum += flat ? sum : (uint32_t)src[2 * cpp + c] + src[3 * cpp + c];
			p[c] = (uint8_t)((sum + 2) / 4);
		}
	}
}

int cel_texture_generate_mipmaps(cel_texture *tex)
{
	const cel_texture_desc *d = &tex->desc;
	uint32_t cpp = cel_format_cpp(d->format);
	uint32_t faces = d->kind == CEL_TEX_CUBE ? 6 : 1;

	if (!can_filter(d))
		return cel_set_error(tex->dev, -EINVAL, "cannot filter this texture format");

	for (uint32_t f = 0; f < faces && d->levels > 1; f++) {
		uint8_t *base = (uint8_t *)tex->buf->map + f * tex->face_size;
		uint8_t *image = tex->shadow[f];

		tex->shadow[f] = NULL;
		if (!image) {	/* filtered before: a slow read, but only one */
			image = malloc(level_bytes(d, 0));
			if (!image)
				return cel_set_error(tex->dev, -ENOMEM, "no memory for mipmaps");
			memcpy(image, base + tex->level_offset[0], level_bytes(d, 0));
		}
		for (uint32_t l = 1; l < d->levels; l++) {
			uint32_t w = level_dim(d->width, l - 1), h = level_dim(d->height, l - 1);

			halve(image, w * h, w == 1 || h == 1, cpp);
			memcpy(base + tex->level_offset[l], image, level_bytes(d, l));
		}
		free(image);
	}
	return 0;
}

/* ----------------------------------------------------------- lookup maps */

/* Create a texture and fill its single level per face from a linear image. */
static int create_filled(cel_device *dev, const cel_texture_desc *desc,
			 void (*fill)(void *image, uint32_t face, uint32_t w, uint32_t h,
				      const float *arg),
			 const float *arg, cel_texture **out)
{
	uint32_t faces = desc->kind == CEL_TEX_CUBE ? 6 : 1;
	cel_texture *tex;
	void *image;
	int err;

	*out = NULL;
	err = cel_texture_create(dev, desc, &tex);
	if (err)
		return err;
	image = malloc((size_t)tex->desc.width * tex->desc.height * cel_format_cpp(desc->format));
	if (!image) {
		cel_texture_destroy(tex);
		return -ENOMEM;
	}
	for (uint32_t f = 0; f < faces && !err; f++) {
		fill(image, f, tex->desc.width, tex->desc.height, arg);
		err = cel_texture_upload(tex, f, 0, image, 0);
	}
	free(image);
	if (err)
		cel_texture_destroy(tex);
	else
		*out = tex;
	return err;
}

static uint32_t pack_signed(float v)
{
	return (uint32_t)lrintf(CEL_MIN(CEL_MAX(v * 0.5f + 0.5f, 0.0f), 1.0f) * 255.0f);
}

static void fill_normalization(void *image, uint32_t face, uint32_t w, uint32_t h,
			       const float *arg)
{
	uint32_t *p = image;

	(void)arg;
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			float s = ((float)x + 0.5f) * 2 / (float)w - 1;
			float t = ((float)y + 0.5f) * 2 / (float)h - 1;
			float len = sqrtf(s * s + t * t + 1);
			/* Inverse of the GL/D3D face selection table. */
			const float dir[6][3] = {
				{ 1, -t, -s }, { -1, -t, s },
				{ s, 1, t }, { s, -1, -t },
				{ s, -t, 1 }, { -s, -t, -1 },
			};
			const float *d = dir[face];

			*p++ = 0xff000000u | pack_signed(d[0] / len) << 16 |
			       pack_signed(d[1] / len) << 8 | pack_signed(d[2] / len);
		}
	}
}

int cel_texture_create_normalization_cube(cel_device *dev, uint32_t size, cel_texture **out)
{
	const cel_texture_desc desc = {
		.kind = CEL_TEX_CUBE, .format = CEL_FMT_X8R8G8B8, .width = size, .height = size,
	};

	return create_filled(dev, &desc, fill_normalization, NULL, out);
}

/* Squared distance from the centre, 1 on the border so clamping stays dark. */
static void fill_attenuation(void *image, uint32_t face, uint32_t w, uint32_t h,
			     const float *arg)
{
	uint8_t *p = image;

	(void)face;
	(void)arg;
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			float s = ((float)x + 0.5f) * 2 / (float)w - 1;
			float t = h > 1 ? ((float)y + 0.5f) * 2 / (float)h - 1 : 0;
			bool border = !x || x == w - 1 || (h > 1 && (!y || y == h - 1));
			float d2 = border ? 1 : CEL_MIN(s * s + t * t, 1.0f);

			*p++ = (uint8_t)lrintf(d2 * 255.0f);
		}
	}
}

int cel_texture_create_attenuation_2d(cel_device *dev, uint32_t size, cel_texture **out)
{
	const cel_texture_desc desc = { .format = CEL_FMT_I8, .width = size, .height = size };

	return create_filled(dev, &desc, fill_attenuation, NULL, out);
}

int cel_texture_create_attenuation_1d(cel_device *dev, uint32_t size, cel_texture **out)
{
	const cel_texture_desc desc = { .format = CEL_FMT_I8, .width = size, .height = 1 };

	return create_filled(dev, &desc, fill_attenuation, NULL, out);
}

static void fill_ramp(void *image, uint32_t face, uint32_t w, uint32_t h, const float *arg)
{
	uint32_t bands = (uint32_t)arg[0];
	uint8_t *p = image;

	(void)face;
	(void)h;
	for (uint32_t x = 0; x < w; x++) {
		float step = bands > 1 ? (float)(x * bands / w) / (float)(bands - 1) : 1;

		p[x] = (uint8_t)lrintf((arg[1] + (1 - arg[1]) * step) * 255.0f);
	}
}

int cel_texture_create_ramp(cel_device *dev, uint32_t size, uint32_t bands, float floor,
			    cel_texture **out)
{
	const cel_texture_desc desc = { .format = CEL_FMT_L8, .width = size, .height = 1 };
	const float arg[2] = { (float)bands, CEL_MIN(CEL_MAX(floor, 0.0f), 1.0f) };

	if (!bands || bands > size) {
		*out = NULL;
		return cel_set_error(dev, -EINVAL, "ramp needs 1..size bands");
	}
	return create_filled(dev, &desc, fill_ramp, arg, out);
}
