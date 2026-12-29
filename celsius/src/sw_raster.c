/* SPDX-License-Identifier: MIT */
/*
 * Clipping, triangle setup and the pixel pipeline.
 *
 * Pixels are shaded in horizontal runs of up to SW_SPAN. Every stage works on
 * arrays of one component each, which lets the compiler vectorise nearly all of
 * it; only texel fetches are scalar.
 */
#include <math.h>
#include <stdlib.h>

#include "sw.h"

#define UNITY 255	/* 1.0 in the combiners' signed 9-bit format */

/* =============================================================== textures */

static uint32_t expand5(uint32_t v)
{
	return v << 3 | v >> 2;
}

static uint32_t expand6(uint32_t v)
{
	return v << 2 | v >> 4;
}

static uint32_t from_565(uint32_t v)
{
	return 0xff000000u | expand5(v >> 11) << 16 | expand6(v >> 5 & 0x3f) << 8 |
	       expand5(v & 0x1f);
}

static uint32_t from_1555(uint32_t v)
{
	return (v & 0x8000 ? 0xff000000u : 0) | expand5(v >> 10 & 0x1f) << 16 |
	       expand5(v >> 5 & 0x1f) << 8 | expand5(v & 0x1f);
}

static uint32_t mix_rgb(uint32_t a, uint32_t b, uint32_t wa, uint32_t wb, uint32_t div)
{
	uint32_t out = 0xff000000u;

	for (int s = 0; s < 24; s += 8)
		out |= ((a >> s & 0xff) * wa + (b >> s & 0xff) * wb) / div << s;
	return out;
}

static void decode_dxt(const uint8_t *p, uint32_t format, uint32_t out[16])
{
	const uint8_t *cp = format == NV10TCL_TX_FMT_DXT1 ? p : p + 8;
	uint32_t c0 = cp[0] | (uint32_t)cp[1] << 8, c1 = cp[2] | (uint32_t)cp[3] << 8;
	uint32_t bits, pal[4];

	pal[0] = from_565(c0);
	pal[1] = from_565(c1);
	if (c0 > c1 || format != NV10TCL_TX_FMT_DXT1) {
		pal[2] = mix_rgb(pal[0], pal[1], 2, 1, 3);
		pal[3] = mix_rgb(pal[0], pal[1], 1, 2, 3);
	} else {
		pal[2] = mix_rgb(pal[0], pal[1], 1, 1, 2);
		pal[3] = 0;
	}
	memcpy(&bits, cp + 4, 4);
	for (int i = 0; i < 16; i++)
		out[i] = pal[bits >> 2 * i & 3];

	if (format == NV10TCL_TX_FMT_DXT3) {
		for (int i = 0; i < 16; i++) {
			uint32_t a = p[i / 2] >> 4 * (i & 1) & 0xf;

			out[i] = (out[i] & 0xffffff) | a * 17 << 24;
		}
	} else if (format == NV10TCL_TX_FMT_DXT5) {
		uint32_t a[8] = { p[0], p[1] };
		uint64_t idx = 0;

		for (uint32_t i = 2; i < 8; i++) {
			if (a[0] > a[1])
				a[i] = ((8 - i) * a[0] + (i - 1) * a[1]) / 7;
			else
				a[i] = i < 6 ? ((6 - i) * a[0] + (i - 1) * a[1]) / 5 :
					       (i == 7 ? 255 : 0);
		}
		memcpy(&idx, p + 2, 6);
		for (int i = 0; i < 16; i++)
			out[i] = (out[i] & 0xffffff) | a[idx >> 3 * i & 7] << 24;
	}
}

static uint32_t fetch_dxt(struct sw_texture *t, const uint8_t *level, uint32_t w, uint32_t x,
			  uint32_t y)
{
	uint32_t bs = t->format == NV10TCL_TX_FMT_DXT1 ? 8 : 16;
	const uint8_t *block = level + ((y / 4) * ((w + 3) / 4) + x / 4) * bs;
	uint32_t slot = (uint32_t)((uintptr_t)block / bs) % CEL_ARRAY_SIZE(t->dxt);

	if (t->dxt[slot].block != block) {
		decode_dxt(block, t->format, t->dxt[slot].argb);
		t->dxt[slot].block = block;
	}
	return t->dxt[slot].argb[(y & 3) * 4 + (x & 3)];
}

static inline uint32_t fetch(struct sw_texture *t, const uint8_t *face, uint32_t lvl, uint32_t x,
			     uint32_t y)
{
	const uint8_t *p = face + t->level_offset[lvl];
	uint32_t o;

	if (t->rect)
		o = y * t->pitch;	/* bytes */
	else if (t->format >= NV10TCL_TX_FMT_DXT1)
		return fetch_dxt(t, p, CEL_MAX(t->w >> lvl, 1u), x, y);
	else
		o = t->swz_x[lvl][x] | t->swz_y[lvl][y];	/* texels */

	switch (t->format) {
	case NV10TCL_TX_FMT_A8R8G8B8:
		return ((const uint32_t *)p)[o];
	case NV10TCL_TX_FMT_X8R8G8B8:
		return ((const uint32_t *)p)[o] | 0xff000000u;
	case NV10TCL_TX_FMT_R5G6B5:
		return from_565(((const uint16_t *)p)[o]);
	case NV10TCL_TX_FMT_A1R5G5B5:
		return from_1555(((const uint16_t *)p)[o]);
	case NV10TCL_TX_FMT_A4R4G4B4: {
		uint32_t v = ((const uint16_t *)p)[o];

		return ((v & 0xf000) << 12 | (v & 0xf00) << 8 | (v & 0xf0) << 4 | (v & 0xf)) * 17;
	}
	case NV10TCL_TX_FMT_L8:
		return 0xff000000u | p[o] * 0x010101u;
	case NV10TCL_TX_FMT_I8:
		return p[o] * 0x01010101u;
	case NV10TCL_TX_FMT_A8R8G8B8_RECT:
		return ((const uint32_t *)(p + o))[x];
	case NV10TCL_TX_FMT_R5G6B5_RECT:
		return from_565(((const uint16_t *)(p + o))[x]);
	case NV10TCL_TX_FMT_A1R5G5B5_RECT:
		return from_1555(((const uint16_t *)(p + o))[x]);
	default:	/* I8_RECT */
		return p[o + x] * 0x01010101u;
	}
}

static inline uint32_t wrap(int x, uint32_t size, uint32_t mode)
{
	int max = (int)size - 1;

	if (mode == NV10TCL_TX_ADDRESS_REPEAT)
		return (uint32_t)x & (uint32_t)max;
	if (mode == NV10TCL_TX_ADDRESS_MIRRORED_REPEAT)
		return ((uint32_t)x & size ? ~(uint32_t)x : (uint32_t)x) & (uint32_t)max;
	return (uint32_t)(x < 0 ? 0 : (x > max ? max : x));
}

/* a + (b - a) * f / 256 on all four bytes. */
static inline uint32_t lerp8888(uint32_t a, uint32_t b, uint32_t f)
{
	const uint32_t m = 0x00ff00ff, half = 0x00800080;
	uint32_t rb = ((a & m) * (256 - f) + (b & m) * f + half) >> 8 & m;
	uint32_t ag = ((a >> 8 & m) * (256 - f) + (b >> 8 & m) * f + half) & ~m;

	return rb | ag;
}

static inline int to_int(float f)	/* floor, saturating, NaN-safe */
{
	int i;

	if (!(f > -1e9f))
		return -1000000000;
	if (f > 1e9f)
		return 1000000000;
	i = (int)f;
	return i - ((float)i > f);
}

/* Texel position with 8 fraction bits, relative to the texel centres. */
static inline int32_t to_fixed(float f)
{
	int32_t i;

	f = f > -8e6f && f < 8e6f ? f : 0;
	f = f * 256.0f + 0.5f;
	i = (int32_t)f;
	return i - ((float)i > f) - 128;
}

/* s and t in texels of level 0 for RECT, else 0..1. */
static uint32_t sample_level(struct sw_texture *t, const uint8_t *face, uint32_t lvl, float s,
			     float v, bool linear)
{
	uint32_t w = CEL_MAX(t->w >> lvl, 1u), h = CEL_MAX(t->h >> lvl, 1u);
	int x, y, x0, y0;
	uint32_t xa, xb, ya, yb, fx, fy;

	if (!t->rect) {
		s *= (float)w;
		v *= (float)h;
	}
	if (!linear)
		return fetch(t, face, lvl, wrap(to_int(s), w, t->wrap_s),
			     wrap(to_int(v), h, t->wrap_t));

	/* 8 fraction bits, as the hardware's filter has. */
	x = to_fixed(s);
	y = to_fixed(v);
	x0 = x >> 8;
	y0 = y >> 8;
	fx = (uint32_t)x & 0xff;
	fy = (uint32_t)y & 0xff;
	xa = wrap(x0, w, t->wrap_s);
	xb = wrap(x0 + 1, w, t->wrap_s);
	ya = wrap(y0, h, t->wrap_t);
	yb = wrap(y0 + 1, h, t->wrap_t);
	if (t->direct) {	/* by far the most common formats */
		const uint32_t *p = (const uint32_t *)(face + t->level_offset[lvl]);
		const uint32_t *pa = p + t->swz_y[lvl][ya], *pb = p + t->swz_y[lvl][yb];
		const uint32_t oa = t->swz_x[lvl][xa], ob = t->swz_x[lvl][xb];

		return lerp8888(lerp8888(pa[oa], pa[ob], fx), lerp8888(pb[oa], pb[ob], fx), fy) |
		       t->opaque;
	}
	return lerp8888(lerp8888(fetch(t, face, lvl, xa, ya), fetch(t, face, lvl, xb, ya), fx),
			lerp8888(fetch(t, face, lvl, xa, yb), fetch(t, face, lvl, xb, yb), fx), fy);
}

/* lod is log2 of texels per pixel. */
static uint32_t sample(struct sw_texture *t, const uint8_t *face, float s, float v, float lod)
{
	float max = (float)(t->levels - 1);
	uint32_t lvl;

	if (!(lod > 0))
		return sample_level(t, face, 0, s, v, t->mag == NV10TCL_TX_FILTER_LINEAR);
	lod = CEL_MIN(lod, max);
	switch (t->min) {
	case NV10TCL_TX_FILTER_NEAREST:
	case NV10TCL_TX_FILTER_LINEAR:
		return sample_level(t, face, 0, s, v, t->min == NV10TCL_TX_FILTER_LINEAR);
	case NV10TCL_TX_FILTER_NEAREST_MIPMAP_NEAREST:
	case NV10TCL_TX_FILTER_LINEAR_MIPMAP_NEAREST:
		return sample_level(t, face, (uint32_t)(lod + 0.5f), s, v,
				    t->min == NV10TCL_TX_FILTER_LINEAR_MIPMAP_NEAREST);
	default: {
		bool linear = t->min == NV10TCL_TX_FILTER_LINEAR_MIPMAP_LINEAR;
		uint32_t f, a;

		lvl = (uint32_t)lod;
		f = (uint32_t)((lod - (float)lvl) * 256.0f);
		a = sample_level(t, face, lvl, s, v, linear);
		if (!f)
			return a;
		return lerp8888(a, sample_level(t, face, lvl + 1, s, v, linear), f);
	}
	}
}

/* Choose the face and return its texture coordinates. */
static const uint8_t *cube_face(const struct sw_texture *t, const float d[3], float *s, float *v,
				float *major)
{
	float ax = fabsf(d[0]), ay = fabsf(d[1]), az = fabsf(d[2]);
	float sc, tc, ma;
	uint32_t f;

	if (ax >= ay && ax >= az) {
		f = d[0] < 0;
		ma = ax;
		sc = f ? d[2] : -d[2];
		tc = -d[1];
	} else if (ay >= az) {
		f = 2 + (d[1] < 0);
		ma = ay;
		sc = d[0];
		tc = f == 3 ? -d[2] : d[2];
	} else {
		f = 4 + (d[2] < 0);
		ma = az;
		sc = f == 5 ? -d[0] : d[0];
		tc = -d[1];
	}
	ma = ma > 0 ? ma : 1;
	*s = (sc / ma + 1) * 0.5f;
	*v = (tc / ma + 1) * 0.5f;
	*major = ma;
	return t->base + f * t->face_size;
}

/* ================================================================== setup */

struct plane {
	float v, dx, dy;	/* at the triangle's reference point; per pixel */
};

struct triangle {
	double ref_x, ref_y;
	double z, z_dx, z_dy;
	struct plane attr[SW_NUM_ATTRS];
};

/* A projected vertex: 28.4 position, depth in Z buffer units, attributes / w. */
struct point {
	int64_t x, y;
	double z;
	float attr[SW_NUM_ATTRS];
};

static float at(const struct plane *p, float dx, float dy)
{
	return p->v + p->dx * dx + p->dy * dy;
}

/* ============================================================ pixel stages */

/* Round to a multiple of 8 so that vector loops need no tail. */
static inline int pad(int n)
{
	return (n + 7) & ~7;
}

/*
 * Bilinear samples of level 0 at 24.8 texel positions x and y: the plain case
 * nearly every pass uses, split into stages the compiler can vectorise.
 */
static void sample_bilinear(const struct sw_texture *t, int16_t (*restrict reg)[SW_SPAN],
			    const int32_t *restrict x, const int32_t *restrict y,
			    const int32_t *restrict mask, int n)
{
	const uint32_t *restrict sx = t->swz_x[0], *restrict sy = t->swz_y[0];
	uint32_t texel[4][SW_SPAN] __attribute__((aligned(32))) = { { 0 } };

	for (int i = 0; i < n; i++) {
		uint32_t xa, xb, ya, yb;

		if (!mask[i])
			continue;
		xa = sx[wrap(x[i] >> 8, t->w, t->wrap_s)];
		xb = sx[wrap((x[i] >> 8) + 1, t->w, t->wrap_s)];
		ya = sy[wrap(y[i] >> 8, t->h, t->wrap_t)];
		yb = sy[wrap((y[i] >> 8) + 1, t->h, t->wrap_t)];
		if (t->direct) {
			const uint32_t *p = (const uint32_t *)t->base;

			texel[0][i] = p[xa | ya];
			texel[1][i] = p[xb | ya];
			texel[2][i] = p[xa | yb];
			texel[3][i] = p[xb | yb];
		} else {
			texel[0][i] = t->base[xa | ya] * 0x01010101u;
			texel[1][i] = t->base[xb | ya] * 0x01010101u;
			texel[2][i] = t->base[xa | yb] * 0x01010101u;
			texel[3][i] = t->base[xb | yb] * 0x01010101u;
		}
	}
	for (int c = 0; c < 4; c++) {
		const int shift = c == 3 ? 24 : 16 - 8 * c;
		const int16_t force = c == 3 && t->opaque ? 0xff : 0;
		int16_t *restrict out = reg[c];

		for (int i = 0; i < pad(n); i++) {
			/* Unsigned 16-bit products: 255 * 256 + 128 just fits. */
			uint16_t fx = (uint16_t)(x[i] & 0xff), fy = (uint16_t)(y[i] & 0xff);
			uint16_t gx = (uint16_t)(256 - fx), gy = (uint16_t)(256 - fy);
			uint16_t a = (uint16_t)(texel[0][i] >> shift & 0xff);
			uint16_t b = (uint16_t)(texel[1][i] >> shift & 0xff);
			uint16_t d = (uint16_t)(texel[2][i] >> shift & 0xff);
			uint16_t e = (uint16_t)(texel[3][i] >> shift & 0xff);
			uint16_t top = (uint16_t)((uint16_t)(a * gx + b * fx + 128) >> 8);
			uint16_t bottom = (uint16_t)((uint16_t)(d * gx + e * fx + 128) >> 8);

			out[i] = (int16_t)((uint16_t)(top * gy + bottom * fy + 128) >> 8 | force);
		}
	}
}

static void sample_unit(struct sw_raster *r, uint32_t u, const struct triangle *tri, float dx,
			float dy, int n, const int32_t *restrict mask)
{
	struct sw_texture *t = &r->tex[u];
	const struct plane *p = &tri->attr[SW_TEX0 + 4 * u];
	int16_t (*reg)[SW_SPAN] = r->reg[NV10TCL_RC_SRC_TEXTURE0 + u];
	const float s0 = at(&p[0], dx, dy), t0 = at(&p[1], dx, dy);
	const float r0 = at(&p[2], dx, dy), q0 = at(&p[3], dx, dy);
	const bool need_lod = t->min != t->mag;
	const float tw = t->rect ? 1 : (float)t->w, th = t->rect ? 1 : (float)t->h;

	if (t->simple && !need_lod) {
		int32_t x[SW_SPAN] __attribute__((aligned(32)));
		int32_t y[SW_SPAN] __attribute__((aligned(32)));

		for (int i = 0; i < pad(n); i++) {
			float fi = (float)i, q = q0 + p[3].dx * fi;
			float inv = q != 0 ? 1 / q : 0;

			x[i] = to_fixed((s0 + p[0].dx * fi) * inv * tw);
			y[i] = to_fixed((t0 + p[1].dx * fi) * inv * th);
		}
		sample_bilinear(t, reg, x, y, mask, n);
		return;
	}

	for (int i = 0; i < n; i++) {
		float fi = (float)i, q = q0 + p[3].dx * fi;
		float inv = q != 0 ? 1 / q : 0;
		float s = (s0 + p[0].dx * fi) * inv, v = (t0 + p[1].dx * fi) * inv;
		float lod = 0;
		uint32_t c;

		if (!mask[i])
			continue;
		if (t->cube) {
			/* Only the direction matters, so q drops out. */
			float d[3] = { s0 + p[0].dx * fi, t0 + p[1].dx * fi, r0 + p[2].dx * fi };
			const uint8_t *face;
			float ma;

			face = cube_face(t, d, &s, &v, &ma);
			if (need_lod) {
				float gx = CEL_MAX(fabsf(p[0].dx),
						   CEL_MAX(fabsf(p[1].dx), fabsf(p[2].dx)));
				float gy = CEL_MAX(fabsf(p[0].dy),
						   CEL_MAX(fabsf(p[1].dy), fabsf(p[2].dy)));

				lod = log2f(CEL_MAX(gx, gy) * tw * 0.5f / ma + 1e-20f);
			}
			c = sample(t, face, s, v, lod);
		} else {
			if (need_lod) {
				float ux = (p[0].dx - s * p[3].dx) * inv * tw;
				float vx = (p[1].dx - v * p[3].dx) * inv * th;
				float uy = (p[0].dy - s * p[3].dy) * inv * tw;
				float vy = (p[1].dy - v * p[3].dy) * inv * th;
				float rho2 = CEL_MAX(ux * ux + vx * vx, uy * uy + vy * vy);

				lod = 0.5f * log2f(rho2 + 1e-20f);
			}
			c = sample(t, t->base, s, v, lod);
		}
		reg[0][i] = (int16_t)(c >> 16 & 0xff);
		reg[1][i] = (int16_t)(c >> 8 & 0xff);
		reg[2][i] = (int16_t)(c & 0xff);
		reg[3][i] = (int16_t)(c >> 24);
	}
}

static void interpolate_color(int16_t *restrict out, const struct plane *p, float dx, float dy,
			      const float *restrict w, int n)
{
	const float v0 = at(p, dx, dy), step = p->dx;

	for (int i = 0; i < pad(n); i++) {
		float v = (v0 + step * (float)i) * w[i] + 0.5f;

		v = v > 0 ? v : 0;
		v = v < 255.5f ? v : 255.0f;
		out[i] = (int16_t)(int)v;
	}
}

static void eval_fog(struct sw_raster *r, const struct plane *p, float dx, float dy,
		     const float *restrict w, int n)
{
	int16_t *restrict out = r->reg[NV10TCL_RC_SRC_FOG][3];
	const float v0 = at(p, dx, dy), step = p->dx;
	const bool absolute = r->fog_mode & 2;

	for (int i = 0; i < n; i++) {
		float f = (v0 + step * (float)i) * w[i];

		if (r->fog_mode == NV10TCL_FOG_MODE_LINEAR) {
			f = f - 1;
		} else {
			if (absolute)
				f = fabsf(f);
			f -= 1.5f;
			f = r->fog_mode & 1 ? expf(-(4.709f * f) * (4.709f * f)) :
					      exp2f(16 * f);
		}
		f = f > 0 ? (f < 1 ? f : 1) : 0;
		out[i] = (int16_t)(int)(f * 255.0f + 0.5f);
	}
}

/* --------------------------------------------------- general combiners */

typedef int16_t span16[SW_SPAN] __attribute__((aligned(32)));
typedef int32_t span32[SW_SPAN] __attribute__((aligned(32)));

static void map_input(int16_t *restrict out, const int16_t *restrict in, uint32_t mapping, int n)
{
#define EACH(expr)						\
	do {							\
		for (int i = 0; i < n; i++) {			\
			int16_t e = in[i], p = (int16_t)(e > 0 ? e : 0); \
								\
			(void)p;				\
			out[i] = (int16_t)(expr);		\
		}						\
	} while (0)
	switch (mapping) {
	case NV10TCL_RC_MAP_UNSIGNED_IDENTITY:
		EACH(p);
		break;
	case NV10TCL_RC_MAP_UNSIGNED_INVERT:
		EACH(p < UNITY ? UNITY - p : 0);
		break;
	case NV10TCL_RC_MAP_EXPAND_NORMAL:
		EACH(2 * p - UNITY);
		break;
	case NV10TCL_RC_MAP_EXPAND_NEGATE:
		EACH(UNITY - 2 * p);
		break;
	case NV10TCL_RC_MAP_HALF_BIAS_NORMAL:
		EACH(p - 128);
		break;
	case NV10TCL_RC_MAP_HALF_BIAS_NEGATE:
		EACH(128 - p);
		break;
	case NV10TCL_RC_MAP_SIGNED_IDENTITY:
		EACH(e);
		break;
	default:
		EACH(-e);
	}
#undef EACH
}

/* Fetch component c of the input byte for the RGB (c < 3) or alpha portion. */
static void read_input(const struct sw_raster *r, int16_t *restrict out, uint32_t in, int c, int n)
{
	if (in & NV10TCL_RC_USAGE_ALPHA)
		c = 3;
	else if (c == 3)
		c = 2;	/* the alpha portion reads blue */
	map_input(out, r->reg[in & 0xf][c], in & 0xe0, n);
}

/* v holds products scaled by UNITY^2; bias, scale, round and saturate. */
static void finish_output(int16_t *restrict out, const int32_t *restrict v, uint32_t ctl, int n)
{
	const int32_t bias = ctl & NV10TCL_RC_OUT_BIAS_NEGATIVE_ONE_HALF ? -(UNITY * UNITY / 2) : 0;
	const uint32_t scale = ctl >> NV10TCL_RC_OUT_SCALE_SHIFT & 3;
	const int up = scale == NV10TCL_RC_SCALE_BY_ONE_HALF ? 0 : (int)scale;
	const int down = scale == NV10TCL_RC_SCALE_BY_ONE_HALF;

	for (int i = 0; i < n; i++) {
		int32_t x = ((v[i] + bias) * (1 << up) >> down) + 128;

		x = (x + (x >> 8)) >> 8;	/* / 255, rounded */
		x = x < -UNITY ? -UNITY : (x > UNITY ? UNITY : x);
		out[i] = (int16_t)x;
	}
}

/*
 * One portion of one stage. Channels first..last are evaluated into out[]
 * ([0] = AB, [1] = CD, [2] = SUM); the caller writes them back once both
 * portions have read their inputs.
 */
static void eval_portion(const struct sw_raster *r, uint32_t in, uint32_t ctl, int first, int last,
			 span16 out[3][4], int n)
{
	const bool want_ab = ctl & 0xff0, want_cd = ctl & 0xf0f, want_sum = ctl & 0xf00;
	const int16_t *restrict select = r->reg[NV10TCL_RC_SRC_SPARE0][3];
	span32 ab[4], cd[4], sum;
	span16 x, y;

	for (int c = first; c <= last; c++) {
		if (want_ab) {
			read_input(r, x, in >> 24, c, n);
			read_input(r, y, in >> 16 & 0xff, c, n);
			for (int i = 0; i < n; i++)
				ab[c][i] = x[i] * y[i];
		}
		if (want_cd) {
			read_input(r, x, in >> 8 & 0xff, c, n);
			read_input(r, y, in & 0xff, c, n);
			for (int i = 0; i < n; i++)
				cd[c][i] = x[i] * y[i];
		}
	}
	if (first == 0) {
		if (want_ab && ctl & NV10TCL_RC_OUT_AB_DOT_PRODUCT)
			for (int i = 0; i < n; i++)
				ab[0][i] = ab[1][i] = ab[2][i] = ab[0][i] + ab[1][i] + ab[2][i];
		if (want_cd && ctl & NV10TCL_RC_OUT_CD_DOT_PRODUCT)
			for (int i = 0; i < n; i++)
				cd[0][i] = cd[1][i] = cd[2][i] = cd[0][i] + cd[1][i] + cd[2][i];
	}
	for (int c = first; c <= last; c++) {
		if (ctl & 0x0f0)
			finish_output(out[0][c], ab[c], ctl, n);
		if (ctl & 0x00f)
			finish_output(out[1][c], cd[c], ctl, n);
		if (!want_sum)
			continue;
		if (ctl & NV10TCL_RC_OUT_MUX_SUM) {
			for (int i = 0; i < n; i++)
				sum[i] = select[i] >= 128 ? cd[c][i] : ab[c][i];
		} else {
			for (int i = 0; i < n; i++)
				sum[i] = ab[c][i] + cd[c][i];
		}
		finish_output(out[2][c], sum, ctl, n);
	}
}

static void write_outputs(struct sw_raster *r, uint32_t ctl, int first, int last,
			  span16 out[3][4], int n)
{
	const uint32_t dst[3] = { ctl >> 4 & 0xf, ctl & 0xf, ctl >> 8 & 0xf };

	for (int o = 0; o < 3; o++)
		for (int c = first; dst[o] && c <= last; c++)
			memcpy(r->reg[dst[o]][c], out[o][c], (size_t)n * sizeof(int16_t));
}

static void run_combiners(struct sw_raster *r, int n)
{
	span16 out[3][4];

	/* SPARE0 starts out with texture 0's alpha. */
	memcpy(r->reg[NV10TCL_RC_SRC_SPARE0][3], r->reg[NV10TCL_RC_SRC_TEXTURE0][3],
	       sizeof(span16));
	for (uint32_t s = 0; s < r->rc_stages; s++) {
		eval_portion(r, r->rc_in[s][0], r->rc_out[s][0], 0, 2, out, n);
		eval_portion(r, r->rc_in[s][1], r->rc_out[s][1], 3, 3, out, n);
		write_outputs(r, r->rc_out[s][0], 0, 2, out, n);
		write_outputs(r, r->rc_out[s][1], 3, 3, out, n);
	}
}

/* ------------------------------------------------------ final combiner */

static void read_final(const struct sw_raster *r, int16_t *restrict out, uint32_t in, int c, int n)
{
	const uint32_t src = in & 0xf;

	if (src == NV10TCL_RC_SRC_SPARE0_PLUS_SECONDARY_COLOR) {
		const int max = r->rc_final[1] & NV10TCL_RC_FINAL1_COLOR_SUM_CLAMP ? UNITY :
										     2 * UNITY;
		const int16_t *restrict a = r->reg[NV10TCL_RC_SRC_SPARE0][c];
		const int16_t *restrict b = r->reg[NV10TCL_RC_SRC_SECONDARY_COLOR][c];
		span16 sum;

		for (int i = 0; i < n; i++) {
			int v = (a[i] > 0 ? a[i] : 0) + (b[i] > 0 ? b[i] : 0);

			sum[i] = (int16_t)(v < max ? v : max);
		}
		map_input(out, sum, in & 0xe0, n);
	} else if (src == NV10TCL_RC_SRC_E_TIMES_F) {
		span16 e, f;

		read_input(r, e, r->rc_final[1] >> 24, c, n);
		read_input(r, f, r->rc_final[1] >> 16 & 0xff, c, n);
		for (int i = 0; i < n; i++) {
			int32_t v = e[i] * f[i] + 128;

			e[i] = (int16_t)((v + (v >> 8)) >> 8);
		}
		map_input(out, e, in & 0xe0, n);
	} else {
		read_input(r, out, in, c, n);
	}
}

static void run_final(const struct sw_raster *r, int32_t rgba[4][SW_SPAN], int n)
{
	span16 a, b, c, d;

	for (int ch = 0; ch < 3; ch++) {
		int32_t *restrict out = rgba[ch];

		read_final(r, a, r->rc_final[0] >> 24, ch, n);
		read_final(r, b, r->rc_final[0] >> 16 & 0xff, ch, n);
		read_final(r, c, r->rc_final[0] >> 8 & 0xff, ch, n);
		read_final(r, d, r->rc_final[0] & 0xff, ch, n);
		for (int i = 0; i < n; i++) {
			int32_t v = a[i] * b[i] + (UNITY - a[i]) * c[i] + 128;

			v = ((v + (v >> 8)) >> 8) + d[i];
			out[i] = v < UNITY ? v : UNITY;
		}
	}
	read_input(r, a, r->rc_final[1] >> 8 & 0xff, 3, n);
	for (int i = 0; i < n; i++)
		rgba[3][i] = a[i];
}

/* --------------------------------------------- alpha, stencil and depth */

/* pass[i] &= a[i] <func> b[i] */
static void compare(uint32_t func, const int32_t *restrict a, const int32_t *restrict b,
		    int32_t *restrict pass, int n)
{
#define TEST(op)					\
	do {						\
		for (int i = 0; i < n; i++)		\
			pass[i] &= -(a[i] op b[i]);	\
	} while (0)
	switch (func) {
	case NV_CMP_NEVER:
		memset(pass, 0, (size_t)n * sizeof(*pass));
		break;
	case NV_CMP_LESS:
		TEST(<);
		break;
	case NV_CMP_EQUAL:
		TEST(==);
		break;
	case NV_CMP_LEQUAL:
		TEST(<=);
		break;
	case NV_CMP_GREATER:
		TEST(>);
		break;
	case NV_CMP_NOTEQUAL:
		TEST(!=);
		break;
	case NV_CMP_GEQUAL:
		TEST(>=);
		break;
	default:
		break;
	}
#undef TEST
}

/* Where when[i] is set, apply op to s[i]. */
static void stencil_op(uint32_t op, uint32_t ref, const int32_t *restrict old,
		       const int32_t *restrict when, int32_t *restrict s, int n)
{
#define APPLY(expr)						\
	do {							\
		for (int i = 0; i < n; i++) {			\
			int32_t v = old[i];			\
								\
			(void)v;				\
			s[i] = when[i] ? (int32_t)(expr) : s[i]; \
		}						\
	} while (0)
	switch (op) {
	case NV_STENCIL_ZERO:
		APPLY(0);
		break;
	case NV_STENCIL_REPLACE:
		APPLY(ref);
		break;
	case NV_STENCIL_INCR:
		APPLY(v < 255 ? v + 1 : 255);
		break;
	case NV_STENCIL_DECR:
		APPLY(v > 0 ? v - 1 : 0);
		break;
	case NV_STENCIL_INVERT:
		APPLY(~v & 0xff);
		break;
	case NV_STENCIL_INCR_WRAP:
		APPLY((v + 1) & 0xff);
		break;
	case NV_STENCIL_DECR_WRAP:
		APPLY((v - 1) & 0xff);
		break;
	default:
		break;
	}
#undef APPLY
}

/* Test z against the buffer at (x, y), update it, and reduce mask. */
static void depth_stencil(struct sw_raster *r, int x, int y, const int32_t *restrict z,
			  int32_t *restrict mask, int n)
{
	uint8_t *row = r->zeta + (size_t)y * r->zeta_pitch;
	const int np = pad(n);
	span32 zd = { 0 }, sd = { 0 }, zpass, snew;

	if (r->is_565) {
		const uint16_t *restrict p = (const uint16_t *)row + x;

		for (int i = 0; i < n; i++)
			zd[i] = p[i];
	} else {
		const uint32_t *restrict p = (const uint32_t *)row + x;

		for (int i = 0; i < n; i++) {
			zd[i] = (int32_t)(p[i] >> 8);
			sd[i] = (int32_t)(p[i] & 0xff);
		}
	}

	if (r->stencil_on) {
		span32 ref, masked, spass, when;

		for (int i = 0; i < np; i++) {
			ref[i] = (int32_t)(r->stencil_ref & r->stencil_rmask);
			masked[i] = sd[i] & (int32_t)r->stencil_rmask;
			spass[i] = mask[i];
			snew[i] = sd[i];
		}
		compare(r->stencil_func, ref, masked, spass, np);
		memcpy(zpass, spass, sizeof(zpass));
		if (r->depth_test)
			compare(r->depth_func, z, zd, zpass, np);

		for (int i = 0; i < np; i++)
			when[i] = mask[i] & ~spass[i];
		stencil_op(r->stencil_fail, r->stencil_ref, sd, when, snew, np);
		for (int i = 0; i < np; i++)
			when[i] = spass[i] & ~zpass[i];
		stencil_op(r->stencil_zfail, r->stencil_ref, sd, when, snew, np);
		stencil_op(r->stencil_zpass, r->stencil_ref, sd, zpass, snew, np);
		for (int i = 0; i < np; i++)
			sd[i] = (sd[i] & ~(int32_t)r->stencil_wmask) |
				(snew[i] & (int32_t)r->stencil_wmask);
	} else {
		memcpy(zpass, mask, sizeof(zpass));
		if (r->depth_test)
			compare(r->depth_func, z, zd, zpass, np);
	}

	if (r->depth_test && r->depth_write)
		for (int i = 0; i < np; i++)
			zd[i] = zpass[i] ? z[i] : zd[i];
	else if (!r->stencil_on)
		goto done;

	if (r->is_565) {
		uint16_t *restrict p = (uint16_t *)row + x;

		for (int i = 0; i < n; i++)
			p[i] = (uint16_t)zd[i];
	} else {
		uint32_t *restrict p = (uint32_t *)row + x;

		for (int i = 0; i < n; i++)
			p[i] = (uint32_t)zd[i] << 8 | (uint32_t)sd[i];
	}
done:
	memcpy(mask, zpass, (size_t)np * sizeof(*mask));
}

/* ------------------------------------------------------- blend and write */

static void blend_factor(uint32_t f, uint32_t constant, int ch, int32_t src[4][SW_SPAN],
			 int32_t dst[4][SW_SPAN], int32_t *restrict out, int n)
{
	const int32_t c = (int32_t)(constant >> (ch == 3 ? 24 : 16 - 8 * ch) & 0xff);
	const int32_t ca = (int32_t)(constant >> 24);

#define EACH(expr)				\
	do {					\
		for (int i = 0; i < n; i++)	\
			out[i] = (expr);	\
	} while (0)
	switch (f) {
	case NV_BLEND_ZERO:
		EACH(0);
		break;
	case NV_BLEND_SRC_COLOR:
		EACH(src[ch][i]);
		break;
	case NV_BLEND_ONE_MINUS_SRC_COLOR:
		EACH(UNITY - src[ch][i]);
		break;
	case NV_BLEND_SRC_ALPHA:
		EACH(src[3][i]);
		break;
	case NV_BLEND_ONE_MINUS_SRC_ALPHA:
		EACH(UNITY - src[3][i]);
		break;
	case NV_BLEND_DST_ALPHA:
		EACH(dst[3][i]);
		break;
	case NV_BLEND_ONE_MINUS_DST_ALPHA:
		EACH(UNITY - dst[3][i]);
		break;
	case NV_BLEND_DST_COLOR:
		EACH(dst[ch][i]);
		break;
	case NV_BLEND_ONE_MINUS_DST_COLOR:
		EACH(UNITY - dst[ch][i]);
		break;
	case NV_BLEND_SRC_ALPHA_SATURATE:
		EACH(ch == 3 ? UNITY : CEL_MIN(src[3][i], UNITY - dst[3][i]));
		break;
	case NV_BLEND_CONSTANT_COLOR:
		EACH(c);
		break;
	case NV_BLEND_ONE_MINUS_CONSTANT_COLOR:
		EACH(UNITY - c);
		break;
	case NV_BLEND_CONSTANT_ALPHA:
		EACH(ca);
		break;
	case NV_BLEND_ONE_MINUS_CONSTANT_ALPHA:
		EACH(UNITY - ca);
		break;
	default:
		EACH(UNITY);
	}
#undef EACH
}

static void blend(const struct sw_raster *r, int32_t src[4][SW_SPAN], int32_t dst[4][SW_SPAN], int n)
{
	int32_t out[4][SW_SPAN];

	for (int ch = 0; ch < 4; ch++) {
		const int32_t *restrict s = src[ch], *restrict d = dst[ch];
		int32_t *restrict o = out[ch];
		span32 fs, fd;

		blend_factor(r->blend_src, r->blend_color, ch, src, dst, fs, n);
		blend_factor(r->blend_dst, r->blend_color, ch, src, dst, fd, n);
		for (int i = 0; i < n; i++) {
			int32_t a = (int16_t)s[i] * (int16_t)fs[i];
			int32_t b = (int16_t)d[i] * (int16_t)fd[i];
			int32_t v;

			switch (r->blend_eq) {
			case NV_BLEND_EQ_SUBTRACT:
				v = a - b;
				break;
			case NV_BLEND_EQ_REVERSE_SUBTRACT:
				v = b - a;
				break;
			case NV_BLEND_EQ_MIN:
				v = CEL_MIN(s[i], d[i]) * UNITY;
				break;
			case NV_BLEND_EQ_MAX:
				v = CEL_MAX(s[i], d[i]) * UNITY;
				break;
			default:
				v = a + b;
			}
			v += 128;
			v = (v + (v >> 8)) >> 8;
			o[i] = v < 0 ? 0 : (v > UNITY ? UNITY : v);
		}
	}
	memcpy(src, out, sizeof(out));
}

static void write_color(struct sw_raster *r, int x, int y, int32_t src[4][SW_SPAN],
			const int32_t *restrict mask, int n)
{
	uint8_t *row = r->color + (size_t)y * r->color_pitch;
	uint32_t *restrict p32 = (uint32_t *)row + x;
	uint16_t *restrict p16 = (uint16_t *)row + x;
	int32_t dst[4][SW_SPAN] = { { 0 } };
	uint32_t keep;

	if (r->blend) {
		for (int i = 0; i < n; i++) {
			uint32_t c = r->is_565 ? from_565(p16[i]) :
				     r->is_x8 ? p32[i] | 0xff000000u : p32[i];

			dst[0][i] = (int32_t)(c >> 16 & 0xff);
			dst[1][i] = (int32_t)(c >> 8 & 0xff);
			dst[2][i] = (int32_t)(c & 0xff);
			dst[3][i] = (int32_t)(c >> 24);
		}
		blend(r, src, dst, pad(n));
	}
	if (r->is_565) {
		uint32_t m = r->color_mask;

		keep = (m & 0xff0000 ? 0 : 0xf800) | (m & 0xff00 ? 0 : 0x07e0) |
		       (m & 0xff ? 0 : 0x001f);
		for (int i = 0; i < n; i++) {
			uint32_t c = (uint32_t)(src[0][i] >> 3 << 11 | src[1][i] >> 2 << 5 |
						src[2][i] >> 3);

			if (mask[i])
				p16[i] = (uint16_t)((p16[i] & keep) | (c & ~keep));
		}
		return;
	}
	keep = ~r->color_mask;
	for (int i = 0; i < n; i++) {
		uint32_t c = (uint32_t)src[3][i] << 24 | (uint32_t)src[0][i] << 16 |
			     (uint32_t)src[1][i] << 8 | (uint32_t)src[2][i];

		p32[i] = mask[i] ? (p32[i] & keep) | (c & ~keep) : p32[i];
	}
}

/* ================================================================= spans */

#define OPAQUE_BLACK 0xff000000u	/* what a disabled texture unit reads as */

static void fill_constant(struct sw_raster *r, uint32_t src, uint32_t argb)
{
	for (int i = 0; i < SW_SPAN; i++) {
		r->reg[src][0][i] = (int16_t)(argb >> 16 & 0xff);
		r->reg[src][1][i] = (int16_t)(argb >> 8 & 0xff);
		r->reg[src][2][i] = (int16_t)(argb & 0xff);
		r->reg[src][3][i] = (int16_t)(argb >> 24);
	}
}

static bool any(const int32_t *mask, int n)
{
	int32_t m = 0;

	for (int i = 0; i < n; i++)
		m |= mask[i];
	return m;
}

static void shade(struct sw_raster *r, const struct triangle *tri, float dx, float dy, int n,
		  const int32_t *mask, int32_t rgba[4][SW_SPAN])
{
	float w[SW_SPAN] __attribute__((aligned(32)));
	const float iw0 = at(&tri->attr[SW_ONE], dx, dy), iw_dx = tri->attr[SW_ONE].dx;
	const int np = pad(n);

	for (int i = 0; i < np; i++) {
		float iw = iw0 + iw_dx * (float)i;

		w[i] = 1 / (iw > 1e-20f ? iw : 1e-20f);
	}
	if (r->rc_used >> NV10TCL_RC_SRC_PRIMARY_COLOR & 1)
		for (int c = 0; c < 4; c++)
			interpolate_color(r->reg[NV10TCL_RC_SRC_PRIMARY_COLOR][c],
					  &tri->attr[SW_COL + c], dx, dy, w, n);
	if (r->rc_used >> NV10TCL_RC_SRC_SECONDARY_COLOR & 1)
		for (int c = 0; c < 3; c++)
			interpolate_color(r->reg[NV10TCL_RC_SRC_SECONDARY_COLOR][c],
					  &tri->attr[SW_SEC + c], dx, dy, w, n);
	if (r->fog_on)
		eval_fog(r, &tri->attr[SW_FOG], dx, dy, w, n);
	for (uint32_t u = 0; u < 2; u++) {
		if (r->tex[u].on)
			sample_unit(r, u, tri, dx, dy, n, mask);
		else if (r->rc_written >> (NV10TCL_RC_SRC_TEXTURE0 + u) & 1)
			fill_constant(r, NV10TCL_RC_SRC_TEXTURE0 + u, OPAQUE_BLACK);
	}
	run_combiners(r, np);
	run_final(r, rgba, np);
}

static void draw_span(struct sw_raster *r, const struct triangle *tri, int x, int y, int n)
{
	const double dx = x + 0.5 - tri->ref_x, dy = y + 0.5 - tri->ref_y;
	const double z0 = tri->z + tri->z_dx * dx + tri->z_dy * dy;
	const double z_max = r->z_far;
	const bool needs_color = r->color_mask || r->alpha_test;
	const bool needs_zs = r->depth_test || r->stencil_on;
	int32_t rgba[4][SW_SPAN];
	span32 z, mask = { 0 };

	/*
	 * Depth past the far plane is cut per pixel. The slack absorbs rounding
	 * at the end of an infinite projection, where z / w is exactly z_far.
	 */
	for (int i = 0; i < n; i++) {
		double v = z0 + tri->z_dx * i;

		mask[i] = v <= z_max + 4 ? -1 : 0;
		v = v < z_max ? v : z_max;
		v = v > 0 ? v : 0;
		z[i] = (int32_t)(v + 0.5);
	}
	for (int i = n; i < pad(n); i++)
		z[i] = 0;

	if (r->alpha_test) {
		span32 ref;

		shade(r, tri, (float)dx, (float)dy, n, mask, rgba);
		for (int i = 0; i < pad(n); i++)
			ref[i] = (int32_t)r->alpha_ref;
		compare(r->alpha_func, rgba[3], ref, mask, pad(n));
	}
	if (needs_zs)
		depth_stencil(r, x, y, z, mask, n);
	if (!any(mask, n))
		return;
	for (int i = 0; i < n; i++)
		r->pixels += (uint64_t)-mask[i];
	if (!needs_color)
		return;
	if (!r->alpha_test)
		shade(r, tri, (float)dx, (float)dy, n, mask, rgba);
	write_color(r, x, y, rgba, mask, n);
}

/* ============================================================== triangles */

static int64_t div_floor(int64_t a, int64_t b)	/* b > 0 */
{
	return a >= 0 ? a / b : -((-a + b - 1) / b);
}

static void setup_plane(struct plane *p, float v0, float v1, float v2, const double e[4],
			double inv_area)
{
	double d1 = (double)v1 - v0, d2 = (double)v2 - v0;

	p->v = v0;
	p->dx = (float)((d1 * e[3] - d2 * e[1]) * inv_area);
	p->dy = (float)((d2 * e[0] - d1 * e[2]) * inv_area);
}

/* a, b, c in either winding; flat overrides the colours. */
static void fill(struct sw_raster *r, const struct point *a, const struct point *b,
		 const struct point *c, const float *flat)
{
	int64_t area = (b->x - a->x) * (c->y - a->y) - (c->x - a->x) * (b->y - a->y);
	const struct point *v[3] = { a, b, c };
	int64_t top, bottom;
	struct triangle tri;
	double e[4], inv;

	if (!area)
		return;
	if (area < 0) {		/* make it positive, i.e. clockwise with y down */
		v[1] = c;
		v[2] = b;
		area = -area;
	}

	top = CEL_MIN(v[0]->y, CEL_MIN(v[1]->y, v[2]->y));
	bottom = CEL_MAX(v[0]->y, CEL_MAX(v[1]->y, v[2]->y));
	/* First and last row whose centre (y * 16 + 8) can be inside. */
	top = CEL_MAX(div_floor(top + 7, 16), (int64_t)r->y0);
	bottom = CEL_MIN(div_floor(bottom - 8, 16), (int64_t)r->y1 - 1);
	if (top > bottom)
		return;

	e[0] = (double)(v[1]->x - v[0]->x) / 16;
	e[1] = (double)(v[1]->y - v[0]->y) / 16;
	e[2] = (double)(v[2]->x - v[0]->x) / 16;
	e[3] = (double)(v[2]->y - v[0]->y) / 16;
	inv = 256.0 / (double)area;
	tri.ref_x = (double)v[0]->x / 16;
	tri.ref_y = (double)v[0]->y / 16;
	tri.z = v[0]->z;
	tri.z_dx = ((v[1]->z - v[0]->z) * e[3] - (v[2]->z - v[0]->z) * e[1]) * inv;
	tri.z_dy = ((v[2]->z - v[0]->z) * e[0] - (v[1]->z - v[0]->z) * e[2]) * inv;
	if (r->offset_on)
		tri.z += CEL_MAX(fabs(tri.z_dx), fabs(tri.z_dy)) * (double)r->offset_factor +
			 (double)r->offset_units;
	for (int i = 0; i < SW_NUM_ATTRS; i++)
		if (r->attrs >> i & 1)
			setup_plane(&tri.attr[i], v[0]->attr[i], v[1]->attr[i], v[2]->attr[i], e, inv);
	if (flat) {
		/* Colours are multiplied by w later; undo that with 1/w's plane. */
		for (int i = SW_COL; i < SW_FOG; i++) {
			tri.attr[i] = tri.attr[SW_ONE];
			tri.attr[i].v *= flat[i];
			tri.attr[i].dx *= flat[i];
			tri.attr[i].dy *= flat[i];
		}
	}

	for (int y = (int)top; y <= (int)bottom; y++) {
		const int64_t py = (int64_t)y * 16 + 8;
		int64_t x0 = r->x0, x1 = (int64_t)r->x1 - 1;

		/*
		 * Each edge function is A * x + B on this row, with pixel x at
		 * 16 x + 8. Top and left edges own the pixels exactly on them.
		 */
		for (int i = 0; i < 3 && x0 <= x1; i++) {
			const struct point *p = v[i], *q = v[(i + 1) % 3];
			int64_t dx = q->x - p->x, dy = q->y - p->y;
			bool owns = dy < 0 || (dy == 0 && dx > 0);
			int64_t A = -dy * 16;
			int64_t B = dx * (py - p->y) - dy * (8 - p->x) - !owns;

			if (A > 0)
				x0 = CEL_MAX(x0, -div_floor(B, A));
			else if (A < 0)
				x1 = CEL_MIN(x1, div_floor(B, -A));
			else if (B < 0)
				x1 = x0 - 1;
		}
		for (int64_t x = x0; x <= x1; x += SW_SPAN)
			draw_span(r, &tri, (int)x, y, (int)CEL_MIN(x1 - x + 1, (int64_t)SW_SPAN));
	}
}

/* ================================================================ clipping */

/*
 * Keep 28.4 coordinates and their products far from overflowing. The value
 * is well outside any render target, so it never shows.
 */
#define GUARD_BAND 8192.0f
#define NUM_PLANES 6

static float plane_distance(const struct sw_raster *r, const struct sw_vertex *v, int plane)
{
	const float *c = v->clip;

	switch (plane) {
	case 0:
		return c[3] - 1e-6f;
	case 1:	/* near: z / w + translate >= z_near */
		return c[2] + c[3] * (r->translate[2] - r->z_near);
	case 2:
		return c[0] + c[3] * (r->translate[0] + GUARD_BAND);
	case 3:
		return -c[0] + c[3] * (GUARD_BAND - r->translate[0]);
	case 4:
		return c[1] + c[3] * (r->translate[1] + GUARD_BAND);
	default:
		return -c[1] + c[3] * (GUARD_BAND - r->translate[1]);
	}
}

static uint32_t outcode(const struct sw_raster *r, const struct sw_vertex *v)
{
	uint32_t code = 0;

	for (int i = 0; i < NUM_PLANES; i++)
		code |= (uint32_t)!(plane_distance(r, v, i) >= 0) << i;
	return code;
}

/* Always computed from the inside out, so neighbours agree on shared edges. */
static void clip_edge(const struct sw_vertex *in, const struct sw_vertex *out, float d_in,
		      float d_out, struct sw_vertex *v)
{
	float t = d_in / (d_in - d_out);

	for (int i = 0; i < 4; i++)
		v->clip[i] = in->clip[i] + (out->clip[i] - in->clip[i]) * t;
	for (int i = 0; i < SW_NUM_ATTRS; i++)
		v->attr[i] = in->attr[i] + (out->attr[i] - in->attr[i]) * t;
}

static void project(const struct sw_raster *r, const struct sw_vertex *v, struct point *p)
{
	double iw = 1.0 / (double)v->clip[3];

	p->x = llrint(((double)v->clip[0] * iw + (double)r->translate[0]) * 16);
	p->y = llrint(((double)v->clip[1] * iw + (double)r->translate[1]) * 16);
	p->z = (double)v->clip[2] * iw + (double)r->translate[2];
	for (int i = 0; i < SW_NUM_ATTRS; i++)
		if (r->attrs >> i & 1)
			p->attr[i] = (float)((double)v->attr[i] * iw);
}

void sw_raster_triangle(struct sw_raster *r, const struct sw_vertex *a, const struct sw_vertex *b,
			const struct sw_vertex *c, const struct sw_vertex *flat)
{
	struct sw_vertex buf[2][3 + NUM_PLANES];
	struct point p[3 + NUM_PLANES];
	uint32_t ca = outcode(r, a), cb = outcode(r, b), cc = outcode(r, c);
	const uint32_t clip = ca | cb | cc;
	const float *flat_attr = r->flat ? flat->attr : NULL;
	int n = 3, cur = 0;
	double area = 0;

	if (ca & cb & cc)
		return;
	if (!clip) {
		project(r, a, &p[0]);
		project(r, b, &p[1]);
		project(r, c, &p[2]);
	} else {
		buf[0][0] = *a;
		buf[0][1] = *b;
		buf[0][2] = *c;
		for (int plane = 0; plane < NUM_PLANES; plane++) {
			struct sw_vertex *in = buf[cur], *out = buf[!cur];
			int m = 0;

			if (!(clip >> plane & 1))
				continue;
			for (int i = 0; i < n; i++) {
				const struct sw_vertex *v = &in[i], *w = &in[(i + 1) % n];
				float dv = plane_distance(r, v, plane);
				float dw = plane_distance(r, w, plane);

				if (dv >= 0)
					out[m++] = *v;
				if (dv >= 0 && !(dw >= 0))
					clip_edge(v, w, dv, dw, &out[m++]);
				else if (!(dv >= 0) && dw >= 0)
					clip_edge(w, v, dw, dv, &out[m++]);
			}
			n = m;
			cur = !cur;
			if (n < 3)
				return;
		}
		for (int i = 0; i < n; i++)
			project(r, &buf[cur][i], &p[i]);
	}

	/* Negative with y down means counter-clockwise on screen. */
	for (int i = 1; i + 1 < n; i++)
		area += (double)(p[i].x - p[0].x) * (double)(p[i + 1].y - p[0].y) -
			(double)(p[i + 1].x - p[0].x) * (double)(p[i].y - p[0].y);
	if (area < 0 ? r->cull_ccw : r->cull_cw)
		return;
	for (int i = 1; i + 1 < n; i++)
		fill(r, &p[0], &p[i], &p[i + 1], flat_attr);
}

/* Draw the parallelogram around a-b, offset by +-(ox, oy) in 1/16 pixels. */
static void fill_quad(struct sw_raster *r, const struct point *a, const struct point *b,
		      int64_t ox, int64_t oy, const float *flat)
{
	struct point q[4] = { *a, *b, *b, *a };

	q[0].x -= ox;
	q[0].y -= oy;
	q[1].x -= ox;
	q[1].y -= oy;
	q[2].x += ox;
	q[2].y += oy;
	q[3].x += ox;
	q[3].y += oy;
	fill(r, &q[0], &q[1], &q[2], flat);
	fill(r, &q[0], &q[2], &q[3], flat);
}

void sw_raster_line(struct sw_raster *r, const struct sw_vertex *a, const struct sw_vertex *b,
		    float width)
{
	struct sw_vertex v[2] = { *a, *b };
	const float *flat = r->flat ? b->attr : NULL;
	int64_t half = llrintf(width * 8);
	struct point p[2];

	for (int plane = 0; plane < NUM_PLANES; plane++) {
		float d0 = plane_distance(r, &v[0], plane), d1 = plane_distance(r, &v[1], plane);

		if (!(d0 >= 0) && !(d1 >= 0))
			return;
		if (!(d1 >= 0)) {
			struct sw_vertex out = v[1];

			clip_edge(&v[0], &out, d0, d1, &v[1]);
		} else if (!(d0 >= 0)) {
			struct sw_vertex out = v[0];

			clip_edge(&v[1], &out, d1, d0, &v[0]);
		}
	}
	project(r, &v[0], &p[0]);
	project(r, &v[1], &p[1]);
	/* Widen along the minor axis. */
	if (llabs(p[1].x - p[0].x) >= llabs(p[1].y - p[0].y))
		fill_quad(r, &p[0], &p[1], 0, half, flat);
	else
		fill_quad(r, &p[0], &p[1], half, 0, flat);
}

void sw_raster_point(struct sw_raster *r, const struct sw_vertex *a, float size)
{
	int64_t half = llrintf(size * 8);
	struct point p[2];

	if (outcode(r, a))
		return;
	project(r, a, &p[0]);
	p[1] = p[0];
	p[0].x -= half;
	p[1].x += half;
	fill_quad(r, &p[0], &p[1], 0, half, NULL);
}

/* ============================================================ state decode */

static uint32_t texel_bytes(uint32_t format)
{
	switch (format) {
	case NV10TCL_TX_FMT_L8:
	case NV10TCL_TX_FMT_I8:
	case NV10TCL_TX_FMT_I8_RECT:
		return 1;
	case NV10TCL_TX_FMT_A8R8G8B8:
	case NV10TCL_TX_FMT_X8R8G8B8:
	case NV10TCL_TX_FMT_A8R8G8B8_RECT:
		return 4;
	case NV10TCL_TX_FMT_A1R5G5B5:
	case NV10TCL_TX_FMT_A4R4G4B4:
	case NV10TCL_TX_FMT_R5G6B5:
	case NV10TCL_TX_FMT_A1R5G5B5_RECT:
	case NV10TCL_TX_FMT_R5G6B5_RECT:
		return 2;
	default:
		return 0;
	}
}

static const char *decode_texture(struct sw_raster *r, uint32_t u, const uint32_t *reg,
				  const struct sw_mem *vram, const struct sw_mem *agp)
{
	struct sw_texture *t = &r->tex[u];
	uint32_t f = reg[NV10TCL_TX_FORMAT(u) / 4], filter = reg[NV10TCL_TX_FILTER(u) / 4];
	uint32_t offset = reg[NV10TCL_TX_OFFSET(u) / 4], size = 0;
	uint32_t handle = reg[(f & NV10TCL_TX_FORMAT_DMA0 ? NV10TCL_DMA_TEXTURE0 :
							    NV10TCL_DMA_TEXTURE1) / 4];
	const struct sw_mem *mem = handle == NV11_HANDLE_DMA_VRAM ? vram :
				   handle == NV11_HANDLE_DMA_AGP ? agp : NULL;
	uint32_t cpp, lw = f >> NV10TCL_TX_FORMAT_LOG2_U_SHIFT & 0xf;
	uint32_t lh = f >> NV10TCL_TX_FORMAT_LOG2_V_SHIFT & 0xf;

	t->on = reg[NV10TCL_TX_ENABLE(u) / 4] & NV10TCL_TX_ENABLE_ENABLE;
	if (!t->on)
		return NULL;
	if (!mem)
		return "texture DMA object is not bound";
	t->format = (f & NV10TCL_TX_FORMAT_FORMAT_MASK) >> NV10TCL_TX_FORMAT_FORMAT_SHIFT;
	t->cube = f & NV10TCL_TX_FORMAT_CUBE_MAP;
	t->rect = t->format >= NV10TCL_TX_FMT_A1R5G5B5_RECT;
	t->levels = f >> NV10TCL_TX_FORMAT_LEVELS_SHIFT & 0xf;
	t->wrap_s = f >> NV10TCL_TX_ADDRESS_S_SHIFT & 0xf;
	t->wrap_t = f >> NV10TCL_TX_ADDRESS_T_SHIFT & 0xf;
	t->min = filter >> NV10TCL_TX_FILTER_MIN_SHIFT & 0xf;
	t->mag = filter >> NV10TCL_TX_FILTER_MAG_SHIFT & 0xf;
	t->direct = t->format == NV10TCL_TX_FMT_A8R8G8B8 || t->format == NV10TCL_TX_FMT_X8R8G8B8;
	t->opaque = t->format == NV10TCL_TX_FMT_X8R8G8B8 || t->format == NV10TCL_TX_FMT_L8 ?
			    0xff000000u : 0;
	t->simple = !t->cube && t->mag == NV10TCL_TX_FILTER_LINEAR &&
		    (t->direct || t->format == NV10TCL_TX_FMT_I8 || t->format == NV10TCL_TX_FMT_L8);
	cpp = texel_bytes(t->format);

	if (t->rect) {
		t->w = reg[NV10TCL_TX_NPOT_SIZE(u) / 4] >> 16;
		t->h = reg[NV10TCL_TX_NPOT_SIZE(u) / 4] & 0xffff;
		t->pitch = reg[NV10TCL_TX_NPOT_PITCH(u) / 4] >> 16;
		t->levels = 1;
		t->level_offset[0] = 0;
		size = t->h * t->pitch;
	} else {
		if (lw > 11 || lh > 11 || !t->levels || t->levels > 12)
			return "texture dimensions are invalid";
		t->w = 1u << lw;
		t->h = 1u << lh;
		t->levels = CEL_MIN(t->levels, CEL_MAX(lw, lh) + 1);
		for (uint32_t l = 0; l < t->levels; l++) {
			uint32_t lwl = lw > l ? lw - l : 0, lhl = lh > l ? lh - l : 0;
			uint32_t bytes;

			if (cpp)
				bytes = cpp << (lwl + lhl);
			else
				bytes = ((1u << lwl) + 3) / 4 * (((1u << lhl) + 3) / 4) *
					(t->format == NV10TCL_TX_FMT_DXT1 ? 8 : 16);
			if (bytes > 16)
				size = CEL_ALIGN(size, 64u);
			t->level_offset[l] = size;
			size += bytes;
			t->swz_x[l] = r->swizzle(r->swizzle_priv, lwl, lhl, false);
			t->swz_y[l] = r->swizzle(r->swizzle_priv, lwl, lhl, true);
			if (!t->swz_x[l] || !t->swz_y[l])
				return "out of memory";
		}
		if (t->cube) {
			size = CEL_ALIGN(size, 128u);
			t->face_size = size;
			size *= 6;
		}
	}
	if (offset > mem->size || size > mem->size - offset)
		return "texture lies outside memory";
	t->base = mem->p + offset;
	memset(t->dxt, 0, sizeof(t->dxt));
	return NULL;
}

static const char *decode_surfaces(struct sw_raster *r, const uint32_t *reg,
				   const struct sw_mem *vram)
{
	uint32_t horiz = reg[NV10TCL_RT_HORIZ / 4], vert = reg[NV10TCL_RT_VERT / 4];
	uint32_t ch = reg[NV10TCL_VIEWPORT_CLIP_HORIZ(0) / 4] ^ 0x08000800;
	uint32_t cv = reg[NV10TCL_VIEWPORT_CLIP_VERT(0) / 4] ^ 0x08000800;
	uint32_t pitch = reg[NV10TCL_RT_PITCH / 4], format = reg[NV10TCL_RT_FORMAT / 4] & 0xf;
	uint32_t color = reg[NV10TCL_COLOR_OFFSET / 4], zeta = reg[NV10TCL_ZETA_OFFSET / 4];
	uint32_t cpp;

	r->x0 = CEL_MAX((int)(horiz & 0xffff), (int)(ch & 0xfff));
	r->y0 = CEL_MAX((int)(vert & 0xffff), (int)(cv & 0xfff));
	r->x1 = CEL_MIN((int)((horiz & 0xffff) + (horiz >> 16)), (int)(ch >> 16 & 0xfff) + 1);
	r->y1 = CEL_MIN((int)((vert & 0xffff) + (vert >> 16)), (int)(cv >> 16 & 0xfff) + 1);
	r->is_565 = format == NV10TCL_RT_FORMAT_COLOR_R5G6B5;
	r->is_x8 = format == NV10TCL_RT_FORMAT_COLOR_X8R8G8B8;
	if (!r->is_565 && !r->is_x8 && format != NV10TCL_RT_FORMAT_COLOR_A8R8G8B8)
		return "render target format is not supported";
	cpp = r->is_565 ? 2 : 4;
	r->color_pitch = pitch & 0xffff;
	r->zeta_pitch = pitch >> 16;
	r->color = vram->p + color;
	r->zeta = vram->p + zeta;
	if (r->x0 >= r->x1 || r->y0 >= r->y1)
		return NULL;	/* nothing is visible, nothing gets touched */
	if ((uint32_t)r->x1 * cpp > r->color_pitch ||
	    color + (uint64_t)r->color_pitch * (uint32_t)r->y1 > vram->size)
		return "colour buffer lies outside memory";
	if ((r->depth_test || r->stencil_on) &&
	    ((uint32_t)r->x1 * cpp > r->zeta_pitch ||
	     zeta + (uint64_t)r->zeta_pitch * (uint32_t)r->y1 > vram->size))
		return "depth buffer lies outside memory";
	return NULL;
}

static void decode_combiners(struct sw_raster *r, const uint32_t *reg)
{
	uint32_t fog = reg[NV10TCL_FOG_COLOR / 4];

	for (uint32_t s = 0; s < 2; s++) {
		r->rc_in[s][0] = reg[NV10TCL_RC_IN_RGB(s) / 4];
		r->rc_in[s][1] = reg[NV10TCL_RC_IN_ALPHA(s) / 4];
		r->rc_out[s][0] = reg[NV10TCL_RC_OUT_RGB(s) / 4];
		r->rc_out[s][1] = reg[NV10TCL_RC_OUT_ALPHA(s) / 4];
	}
	r->rc_final[0] = reg[NV10TCL_RC_FINAL0 / 4];
	r->rc_final[1] = reg[NV10TCL_RC_FINAL1 / 4];
	r->rc_stages = r->rc_out[1][0] >> NV10TCL_RC_OUT_RGB1_STAGES_SHIFT & 3;
	r->rc_stages = CEL_MIN(r->rc_stages, 2u);

	r->rc_used = 0;
	r->rc_written = 0;
	for (int i = 0; i < 12; i += 4)
		for (uint32_t s = 0; s < r->rc_stages; s++)
			r->rc_written |= 1u << (r->rc_out[s][0] >> i & 0xf) |
					 1u << (r->rc_out[s][1] >> i & 0xf);
	for (int i = 0; i < 32; i += 8) {
		for (uint32_t s = 0; s < r->rc_stages; s++)
			r->rc_used |= 1u << (r->rc_in[s][0] >> i & 0xf) |
				      1u << (r->rc_in[s][1] >> i & 0xf);
		r->rc_used |= 1u << (r->rc_final[0] >> i & 0xf);
		if (i)
			r->rc_used |= 1u << (r->rc_final[1] >> i & 0xf);
	}
	if (r->rc_used >> NV10TCL_RC_SRC_SPARE0_PLUS_SECONDARY_COLOR & 1)
		r->rc_used |= 1u << NV10TCL_RC_SRC_SECONDARY_COLOR;

	memset(r->reg, 0, sizeof(r->reg));
	fill_constant(r, NV10TCL_RC_SRC_CONSTANT_COLOR0, reg[NV10TCL_RC_COLOR0 / 4]);
	fill_constant(r, NV10TCL_RC_SRC_CONSTANT_COLOR1, reg[NV10TCL_RC_COLOR1 / 4]);
	fill_constant(r, NV10TCL_RC_SRC_TEXTURE0, OPAQUE_BLACK);
	fill_constant(r, NV10TCL_RC_SRC_TEXTURE1, OPAQUE_BLACK);
	/* Without fog, its alpha reads as 1. */
	fill_constant(r, NV10TCL_RC_SRC_FOG,
		      0xff000000u | (fog & 0xff) << 16 | (fog & 0xff00) | (fog >> 16 & 0xff));
	r->fog_mode = reg[NV10TCL_FOG_MODE / 4];
	r->fog_on = reg[NV10TCL_FOG_ENABLE / 4] && r->rc_used >> NV10TCL_RC_SRC_FOG & 1;

	r->attrs = 1u << SW_ONE;
	if (r->rc_used >> NV10TCL_RC_SRC_PRIMARY_COLOR & 1)
		r->attrs |= 0xfu << SW_COL;
	if (r->rc_used >> NV10TCL_RC_SRC_SECONDARY_COLOR & 1)
		r->attrs |= 0x7u << SW_SEC;
	if (r->fog_on)
		r->attrs |= 1u << SW_FOG;
	for (uint32_t u = 0; u < 2; u++)
		if (r->tex[u].on)
			r->attrs |= 0xfu << (SW_TEX0 + 4 * u);
}

const char *sw_raster_begin(struct sw_raster *r, const uint32_t *reg, const struct sw_mem *vram,
			    const struct sw_mem *agp)
{
	uint32_t cull = reg[NV10TCL_CULL_FACE_ENABLE / 4] ? reg[NV10TCL_CULL_FACE / 4] : 0;
	bool front_ccw = reg[NV10TCL_FRONT_FACE / 4] == NV10TCL_FRONT_FACE_CCW;
	bool cull_front = cull == NV10TCL_CULL_FACE_FRONT ||
			  cull == NV10TCL_CULL_FACE_FRONT_AND_BACK;
	bool cull_back = cull == NV10TCL_CULL_FACE_BACK ||
			 cull == NV10TCL_CULL_FACE_FRONT_AND_BACK;
	uint32_t mask = reg[NV10TCL_COLOR_MASK / 4];
	const char *err;

	r->cull_ccw = front_ccw ? cull_front : cull_back;
	r->cull_cw = front_ccw ? cull_back : cull_front;
	r->flat = reg[NV10TCL_SHADE_MODEL / 4] == NV10TCL_SHADE_MODEL_FLAT;
	r->offset_on = reg[NV10TCL_POLYGON_OFFSET_FILL_ENABLE / 4];
	r->offset_factor = cel_u2f(reg[NV10TCL_POLYGON_OFFSET_FACTOR / 4]);
	r->offset_units = cel_u2f(reg[NV10TCL_POLYGON_OFFSET_UNITS / 4]);
	for (int i = 0; i < 3; i++)
		r->translate[i] = cel_u2f(reg[NV10TCL_VIEWPORT_TRANSLATE_X / 4 + i]) +
				  (i < 2 ? 2048.0f : 0.0f);
	r->z_near = cel_u2f(reg[NV10TCL_DEPTH_RANGE_NEAR / 4]);
	r->z_far = cel_u2f(reg[NV10TCL_DEPTH_RANGE_FAR / 4]);

	r->alpha_test = reg[NV10TCL_ALPHA_FUNC_ENABLE / 4];
	r->alpha_func = reg[NV10TCL_ALPHA_FUNC_FUNC / 4];
	r->alpha_ref = reg[NV10TCL_ALPHA_FUNC_REF / 4];
	r->depth_test = reg[NV10TCL_DEPTH_TEST_ENABLE / 4];
	r->depth_write = reg[NV10TCL_DEPTH_WRITE_ENABLE / 4];
	r->depth_func = reg[NV10TCL_DEPTH_FUNC / 4];
	r->stencil_on = reg[NV10TCL_STENCIL_ENABLE / 4] &&
			(reg[NV10TCL_RT_FORMAT / 4] & 0xf0) == NV10TCL_RT_FORMAT_DEPTH_Z24S8;
	r->stencil_wmask = reg[NV10TCL_STENCIL_MASK / 4] & 0xff;
	r->stencil_func = reg[NV10TCL_STENCIL_FUNC_FUNC / 4];
	r->stencil_ref = reg[NV10TCL_STENCIL_FUNC_REF / 4] & 0xff;
	r->stencil_rmask = reg[NV10TCL_STENCIL_FUNC_MASK / 4] & 0xff;
	r->stencil_fail = reg[NV10TCL_STENCIL_OP_FAIL / 4];
	r->stencil_zfail = reg[NV10TCL_STENCIL_OP_ZFAIL / 4];
	r->stencil_zpass = reg[NV10TCL_STENCIL_OP_ZPASS / 4];
	r->blend_src = reg[NV10TCL_BLEND_FUNC_SRC / 4];
	r->blend_dst = reg[NV10TCL_BLEND_FUNC_DST / 4];
	r->blend_eq = reg[NV10TCL_BLEND_EQUATION / 4];
	r->blend_color = reg[NV10TCL_BLEND_COLOR / 4];
	r->blend = reg[NV10TCL_BLEND_FUNC_ENABLE / 4] &&
		   !(r->blend_eq == NV_BLEND_EQ_ADD && r->blend_src == NV_BLEND_ONE &&
		     r->blend_dst == NV_BLEND_ZERO);
	r->color_mask = mask * 0xff;	/* one bit per byte to whole bytes */

	err = decode_surfaces(r, reg, vram);
	for (uint32_t u = 0; !err && u < 2; u++)
		err = decode_texture(r, u, reg, vram, agp);
	if (!err)
		decode_combiners(r, reg);
	return err;
}
