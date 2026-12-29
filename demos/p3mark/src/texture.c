/* SPDX-License-Identifier: MIT */
/* Procedural images: noise, DXT compression, normal and cube maps. */
#include <stdlib.h>
#include <string.h>

#include "p3mark.h"

/* ================================================================= noise */

static uint32_t hash(int x, int y, uint32_t seed)
{
	uint32_t h = (uint32_t)x * 0x8da6b343u ^ (uint32_t)y * 0xd8163841u ^ seed * 0xcb1ab31fu;

	h ^= h >> 13;
	h *= 0x5bd1e995u;
	h ^= h >> 15;
	h *= 0x27d4eb2du;
	return h ^ h >> 14;
}

static int wrapi(int v, int per)
{
	v %= per;
	return v < 0 ? v + per : v;
}

float pm_hash(int x, int y, uint32_t seed)
{
	return (float)(hash(x, y, seed) >> 8) / 16777216.0f;
}

static float grad(int x, int y, int per, uint32_t seed, float dx, float dy)
{
	static const float g[8][2] = {
		{ 1, 0 }, { 0.7071f, 0.7071f }, { 0, 1 }, { -0.7071f, 0.7071f },
		{ -1, 0 }, { -0.7071f, -0.7071f }, { 0, -1 }, { 0.7071f, -0.7071f },
	};
	const float *v = g[hash(wrapi(x, per), wrapi(y, per), seed) & 7];

	return v[0] * dx + v[1] * dy;
}

float pm_noise(float x, float y, int per, uint32_t seed)
{
	float fx = floorf(x), fy = floorf(y);
	int ix = (int)fx, iy = (int)fy;
	float u, v;

	x -= fx;
	y -= fy;
	u = x * x * x * (x * (x * 6 - 15) + 10);
	v = y * y * y * (y * (y * 6 - 15) + 10);
	return 1.5f * lerpf(lerpf(grad(ix, iy, per, seed, x, y),
				  grad(ix + 1, iy, per, seed, x - 1, y), u),
			    lerpf(grad(ix, iy + 1, per, seed, x, y - 1),
				  grad(ix + 1, iy + 1, per, seed, x - 1, y - 1), u), v);
}

float pm_fbm(float x, float y, int per, int octaves, uint32_t seed)
{
	float sum = 0, amp = 0.5f;

	for (int o = 0; o < octaves; o++) {
		sum += amp * pm_noise(x, y, per, seed + (uint32_t)o * 17);
		x *= 2;
		y *= 2;
		per *= 2;
		amp *= 0.5f;
	}
	return sum;
}

float pm_worley(float x, float y, int per, uint32_t seed, float *f2)
{
	int ix = (int)floorf(x), iy = (int)floorf(y);
	float a = 1e9f, b = 1e9f;

	for (int j = -1; j <= 1; j++) {
		for (int i = -1; i <= 1; i++) {
			int cx = wrapi(ix + i, per), cy = wrapi(iy + j, per);
			float dx = (float)(ix + i) + pm_hash(cx, cy, seed) - x;
			float dy = (float)(iy + j) + pm_hash(cx, cy, seed + 1) - y;
			float d = dx * dx + dy * dy;

			if (d < a) {
				b = a;
				a = d;
			} else if (d < b) {
				b = d;
			}
		}
	}
	if (f2)
		*f2 = sqrtf(b);
	return sqrtf(a);
}

/* ================================================================ images */

struct pm_img pm_img_new(uint32_t w, uint32_t h)
{
	struct pm_img img = { w, h, calloc((size_t)w * h, 4) };

	if (!img.px)
		abort();
	return img;
}

static uint32_t to565(vec3 c)
{
	return (uint32_t)(satf(c.x) * 31 + 0.5f) << 11 | (uint32_t)(satf(c.y) * 63 + 0.5f) << 5 |
	       (uint32_t)(satf(c.z) * 31 + 0.5f);
}

static vec3 from565(uint32_t v)
{
	return v3((float)(v >> 11) / 31, (float)(v >> 5 & 63) / 63, (float)(v & 31) / 31);
}

/* Nearest of the four colours between the end points, two bits per texel. */
static uint32_t dxt_indices(const vec3 px[16], uint32_t e0, uint32_t e1, float *error)
{
	const vec3 a = from565(e0), b = from565(e1);
	const vec3 pal[4] = { a, b, vlerp(a, b, 1 / 3.0f), vlerp(a, b, 2 / 3.0f) };
	uint32_t bits = 0;

	*error = 0;
	for (int i = 0; i < 16; i++) {
		uint32_t best = 0;
		float bd = 1e9f;

		for (uint32_t k = 0; k < 4; k++) {
			vec3 d = vsub(px[i], pal[k]);
			float e = vdot(d, d);

			if (e < bd) {
				bd = e;
				best = k;
			}
		}
		bits |= best << 2 * i;
		*error += bd;
	}
	return bits;
}

/* Least squares: the end points that suit the given indices best. */
static bool dxt_refit(const vec3 px[16], uint32_t bits, vec3 *e0, vec3 *e1)
{
	static const float share[4] = { 1, 0, 2 / 3.0f, 1 / 3.0f };	/* of e0 */
	float aa = 0, ab = 0, bb = 0, det;
	vec3 ax = v3(0, 0, 0), bx = v3(0, 0, 0);

	for (int i = 0; i < 16; i++) {
		const float a = share[bits >> 2 * i & 3], b = 1 - a;

		aa += a * a;
		ab += a * b;
		bb += b * b;
		ax = vmad(ax, px[i], a);
		bx = vmad(bx, px[i], b);
	}
	det = aa * bb - ab * ab;
	if (det < 1e-4f)
		return false;
	*e0 = vmul(vsub(vmul(ax, bb), vmul(bx, ab)), 1 / det);
	*e1 = vmul(vsub(vmul(bx, aa), vmul(ax, ab)), 1 / det);
	return true;
}

/* The two colours of a block that are farthest apart. */
static void farthest_pair(const vec3 px[16], vec3 *a, vec3 *b)
{
	float most = 0;

	*a = *b = px[0];
	for (int i = 1; i < 16; i++) {
		for (int k = 0; k < i; k++) {
			const vec3 d = vsub(px[i], px[k]);

			if (vdot(d, d) <= most)
				continue;
			most = vdot(d, d);
			*a = px[i];
			*b = px[k];
		}
	}
}

/* End points along the block's principal axis, then refined for their indices. */
static void dxt_color_block(const vec3 px[16], uint8_t out[8])
{
	vec3 mean = v3(0, 0, 0), axis = v3(0, 0, 0), a, b, column[3];
	float c[6] = { 0 }, lo = 1e9f, hi = -1e9f, error = 0;
	int widest;
	uint32_t e0, e1, bits = 0;

	for (int i = 0; i < 16; i++)
		mean = vmad(mean, px[i], 1 / 16.0f);
	for (int i = 0; i < 16; i++) {
		vec3 d = vsub(px[i], mean);

		c[0] += d.x * d.x;
		c[1] += d.x * d.y;
		c[2] += d.x * d.z;
		c[3] += d.y * d.y;
		c[4] += d.y * d.z;
		c[5] += d.z * d.z;
	}
	/*
	 * Start from the covariances of the channel that varies most, plus those of the
	 * others, signed so that nothing cancels. A fixed direction can be orthogonal to the
	 * block's own: grey is, for red against green.
	 */
	column[0] = v3(c[0], c[1], c[2]);
	column[1] = v3(c[1], c[3], c[4]);
	column[2] = v3(c[2], c[4], c[5]);
	widest = c[0] >= c[3] && c[0] >= c[5] ? 0 : c[3] >= c[5] ? 1 : 2;
	for (int k = 0; k < 3; k++) {
		const vec3 v = column[(widest + k) % 3];

		axis = vmad(axis, v, vdot(axis, v) < 0 ? -1 : 1);
	}
	axis = vnorm(axis);
	for (int k = 0; k < 4; k++) {	/* power iteration */
		vec3 n = v3(c[0] * axis.x + c[1] * axis.y + c[2] * axis.z,
			    c[1] * axis.x + c[3] * axis.y + c[4] * axis.z,
			    c[2] * axis.x + c[4] * axis.y + c[5] * axis.z);

		if (vdot(n, n) < 1e-12f)
			break;
		axis = vnorm(n);
	}
	for (int i = 0; i < 16; i++) {
		float d = vdot(vsub(px[i], mean), axis);

		lo = fminf(lo, d);
		hi = fmaxf(hi, d);
	}
	e0 = to565(vmad(mean, axis, hi));
	e1 = to565(vmad(mean, axis, lo));
	if (e0 == e1 && c[0] + c[3] + c[5] > 0.01f) {	/* the axis is no good after all */
		farthest_pair(px, &a, &b);
		e0 = to565(a);
		e1 = to565(b);
	}
	if (e0 != e1)
		bits = dxt_indices(px, e0, e1, &error);
	for (int k = 0; k < 3 && e0 != e1 && dxt_refit(px, bits, &a, &b); k++) {
		const uint32_t n0 = to565(a), n1 = to565(b);
		float e;
		uint32_t better;

		if (n0 == n1)
			break;
		better = dxt_indices(px, n0, n1, &e);
		if (e >= error)
			break;
		e0 = n0;
		e1 = n1;
		bits = better;
		error = e;
	}
	if (e0 < e1) {	/* e0 > e1 selects the four-colour mode of DXT1 */
		uint32_t t = e0;

		e0 = e1;
		e1 = t;
		bits ^= 0x55555555;	/* 0 <-> 1, 2 <-> 3 */
	}
	out[0] = (uint8_t)e0;
	out[1] = (uint8_t)(e0 >> 8);
	out[2] = (uint8_t)e1;
	out[3] = (uint8_t)(e1 >> 8);
	for (int i = 0; i < 4; i++)
		out[4 + i] = (uint8_t)(bits >> 8 * i);
}

/* Eight steps between the extremes, or six and the exact 0 and 255. */
static void dxt5_alpha_block(const uint8_t v[16], uint8_t out[8])
{
	uint32_t best_error = ~0u;

	for (int mode = 0; mode < 2; mode++) {
		int lo = 255, hi = 0, pal[8];
		uint32_t error = 0;
		uint64_t bits = 0;

		for (int i = 0; i < 16; i++) {
			if (mode && (v[i] == 0 || v[i] == 255))
				continue;
			lo = v[i] < lo ? v[i] : lo;
			hi = v[i] > hi ? v[i] : hi;
		}
		if (lo > hi)
			lo = hi = 0;
		pal[0] = mode ? lo : hi;	/* the order selects the mode */
		pal[1] = mode ? hi : lo;
		if (!mode && lo == hi)
			continue;
		for (int k = 1; k < 7; k++)
			pal[k + 1] = ((7 - k) * pal[0] + k * pal[1]) / 7;
		if (mode) {
			for (int k = 1; k < 5; k++)
				pal[k + 1] = ((5 - k) * pal[0] + k * pal[1]) / 5;
			pal[6] = 0;
			pal[7] = 255;
		}
		for (int i = 0; i < 16; i++) {
			uint32_t pick = 0, bd = ~0u;

			for (uint32_t k = 0; k < 8; k++) {
				const int d = v[i] - pal[k];

				if ((uint32_t)(d * d) < bd) {
					bd = (uint32_t)(d * d);
					pick = k;
				}
			}
			error += bd;
			bits |= (uint64_t)pick << 3 * i;
		}
		if (error >= best_error)
			continue;
		best_error = error;
		out[0] = (uint8_t)pal[0];
		out[1] = (uint8_t)pal[1];
		for (int i = 0; i < 6; i++)
			out[2 + i] = (uint8_t)(bits >> 8 * i);
	}
}

/* DXT1, or DXT5 with an alpha block in front of every colour block. */
void pm_dxt_encode(const uint32_t *px, uint32_t w, uint32_t h, bool alpha, uint8_t *out)
{
	for (uint32_t y = 0; y < h; y += 4) {
		for (uint32_t x = 0; x < w; x += 4) {
			vec3 b[16];
			uint8_t v[16];

			for (uint32_t i = 0; i < 16; i++) {
				uint32_t sx = x + (i & 3), sy = y + i / 4;
				uint32_t c = px[(sy < h ? sy : h - 1) * w + (sx < w ? sx : w - 1)];

				b[i] = rgb(c);
				v[i] = (uint8_t)(c >> 24);
			}
			if (alpha) {
				dxt5_alpha_block(v, out);
				out += 8;
			}
			dxt_color_block(b, out);
			out += 8;
		}
	}
}

/* To I8. */
static void convert(const uint32_t *px, uint32_t w, uint32_t h, uint8_t *out)
{
	for (uint32_t i = 0; i < w * h; i++)
		out[i] = (uint8_t)(px[i] >> 24);
}

static uint32_t average(const uint32_t c[4], bool normal)
{
	uint32_t out = 0;

	if (normal) {
		vec3 n = v3(0, 0, 0);
		uint32_t a = 2;

		for (int i = 0; i < 4; i++) {
			n = vadd(n, vsub(vmul(rgb(c[i]), 2), v3(1, 1, 1)));
			a += c[i] >> 24;
		}
		return (pack_dir(vnorm(n), 0) & 0xffffff) | a / 4 << 24;
	}
	for (int s = 0; s < 32; s += 8)
		out |= ((c[0] >> s & 0xff) + (c[1] >> s & 0xff) + (c[2] >> s & 0xff) +
			(c[3] >> s & 0xff) + 2) / 4 << s;
	return out;
}

/* Halve px in place. */
static void halve(uint32_t *px, uint32_t *w, uint32_t *h, bool normal)
{
	uint32_t nw = *w > 1 ? *w / 2 : 1, nh = *h > 1 ? *h / 2 : 1;

	for (uint32_t y = 0; y < nh; y++) {
		for (uint32_t x = 0; x < nw; x++) {
			uint32_t x0 = *w > 1 ? x * 2 : 0, x1 = *w > 1 ? x0 + 1 : 0;
			uint32_t y0 = (*h > 1 ? y * 2 : 0) * *w, y1 = *h > 1 ? y0 + *w : y0;
			const uint32_t c[4] = { px[y0 + x0], px[y0 + x1], px[y1 + x0],
						px[y1 + x1] };

			px[y * nw + x] = average(c, normal);
		}
	}
	*w = nw;
	*h = nh;
}

static void upload_levels(struct pm_app *a, cel_texture *tex, uint32_t face, struct pm_img img,
			  uint32_t levels, uint32_t flags)
{
	const uint32_t dxt = flags & (PM_TEX_DXT1 | PM_TEX_DXT5);
	uint8_t *packed = dxt || flags & PM_TEX_GREY ?
			  malloc((size_t)(img.w + 3) / 4 * ((img.h + 3) / 4) * 32) : NULL;

	if (!packed && (dxt || flags & PM_TEX_GREY))
		pm_die(a, "no memory to pack a texture");
	for (uint32_t l = 0; l < levels; l++) {
		if (dxt)
			pm_dxt_encode(img.px, img.w, img.h, flags & PM_TEX_DXT5, packed);
		else if (packed)
			convert(img.px, img.w, img.h, packed);
		if (cel_texture_upload(tex, face, l, packed ? (void *)packed : (void *)img.px, 0))
			pm_die(a, "texture upload");
		halve(img.px, &img.w, &img.h, flags & PM_TEX_NORMAL);
	}
	free(packed);
}

static uint32_t count_levels(uint32_t w, uint32_t h, uint32_t flags)
{
	uint32_t n = 1;

	while (!(flags & PM_TEX_NOMIP) && (w > 1 || h > 1)) {
		w /= 2;
		h /= 2;
		n++;
	}
	return n;
}

cel_texture *pm_texture(struct pm_app *a, struct pm_img img, uint32_t flags)
{
	const cel_texture_desc d = {
		.format = flags & PM_TEX_DXT1 ? CEL_FMT_DXT1 : flags & PM_TEX_DXT5 ? CEL_FMT_DXT5 :
			  flags & PM_TEX_GREY ? CEL_FMT_I8 :
			  flags & PM_TEX_OPAQUE ? CEL_FMT_X8R8G8B8 : CEL_FMT_A8R8G8B8,
		.width = img.w, .height = img.h,
		.levels = count_levels(img.w, img.h, flags),
	};
	cel_texture *tex = NULL;
	int err = cel_texture_create(a->dev, &d, &tex);

	pm_keep_tex(a, tex, err);
	upload_levels(a, tex, 0, img, d.levels, flags);
	free(img.px);
	return tex;
}

struct pm_img pm_normal_map(const float *height, const float *gloss, uint32_t w, uint32_t h,
			    float strength)
{
	struct pm_img img = pm_img_new(w, h);

	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			float l = height[y * w + (x + w - 1) % w], r = height[y * w + (x + 1) % w];
			float u = height[(y + h - 1) % h * w + x], d = height[(y + 1) % h * w + x];
			vec3 n = vnorm(v3((l - r) * strength, (u - d) * strength, 1));

			img.px[y * w + x] = pack_dir(n, gloss ? gloss[y * w + x] : 1);
		}
	}
	return img;
}

cel_texture *pm_cube(struct pm_app *a, uint32_t size, vec3 (*fn)(vec3 dir, const void *arg),
		     const void *arg, uint32_t flags)
{
	const cel_texture_desc d = {
		.kind = CEL_TEX_CUBE, .format = flags & PM_TEX_DXT1 ? CEL_FMT_DXT1 : CEL_FMT_X8R8G8B8, .width = size, .height = size,
		.levels = count_levels(size, size, 0),
	};
	struct pm_img img = pm_img_new(size, size);
	cel_texture *tex = NULL;
	int err = cel_texture_create(a->dev, &d, &tex);

	pm_keep_tex(a, tex, err);
	for (uint32_t f = 0; f < 6; f++) {
		for (uint32_t y = 0; y < size; y++) {
			for (uint32_t x = 0; x < size; x++) {
				float s = ((float)x + 0.5f) * 2 / (float)size - 1;
				float t = ((float)y + 0.5f) * 2 / (float)size - 1;
				const vec3 dir[6] = {
					{ 1, -t, -s }, { -1, -t, s }, { s, 1, t },
					{ s, -1, -t }, { s, -t, 1 }, { -s, -t, -1 },
				};

				img.px[y * size + x] = argb(fn(vnorm(dir[f]), arg), 1);
			}
		}
		upload_levels(a, tex, f, img, d.levels, flags);
	}
	free(img.px);
	return tex;
}

cel_texture *pm_glow(struct pm_app *a, uint32_t size, float power)
{
	struct pm_img img = pm_img_new(size, size);

	for (uint32_t i = 0; i < size * size; i++) {
		float x = ((float)(i % size) + 0.5f) * 2 / (float)size - 1;
		float y = ((float)(i / size) + 0.5f) * 2 / (float)size - 1;
		float v = powf(satf(1 - sqrtf(x * x + y * y)), power);

		img.px[i] = argb(v3(v, v, v), v);
	}
	return pm_texture(a, img, PM_TEX_GREY);
}

/* Hot core with thin streaks: a lens star. */
cel_texture *pm_star(struct pm_app *a, uint32_t size)
{
	struct pm_img img = pm_img_new(size, size);

	for (uint32_t i = 0; i < size * size; i++) {
		float x = ((float)(i % size) + 0.5f) * 2 / (float)size - 1;
		float y = ((float)(i / size) + 0.5f) * 2 / (float)size - 1;
		float r = sqrtf(x * x + y * y), edge = satf(1 - r);
		float dx = (x + y) * 0.7071f, dy = (x - y) * 0.7071f;
		float v = 0.012f / (r * r + 0.012f) * edge;

		v += 0.75f * expf(-fabsf(y) * 42) * edge * edge;
		v += 0.75f * expf(-fabsf(x) * 42) * edge * edge;
		v += 0.30f * expf(-fabsf(dx) * 60) * powf(edge, 5);
		v += 0.30f * expf(-fabsf(dy) * 60) * powf(edge, 5);
		v = satf(v);
		img.px[i] = argb(v3(v, v, v), v);
	}
	return pm_texture(a, img, PM_TEX_GREY);
}
