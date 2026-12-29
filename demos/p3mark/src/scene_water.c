/* SPDX-License-Identifier: MIT */
/*
 * Scene 1: Celsius Water Temple.
 *
 *   1  sky, temple, crystal and fire are drawn mirrored at y = 0 into a RECT
 *      texture, only the part the water will show; lights are mirrored with them
 *   2  the real scene, with two scrolling caustic maps multiplied in the
 *      combiners over the submerged floor
 *   3  a displaced water mesh samples the reflection with projective
 *      coordinates bent by the wave slopes; combiners add ripples to the
 *      Fresnel term and a sharpened DOT3 glint, alpha lets the floor through
 *   4  fire, glows and light beams, additive
 *
 * What never changes about the light is in the vertex colours. The hardware adds
 * the nearest of the flickering fires, and lights metal and crystal as they turn.
 */
#include <string.h>

#include "p3mark.h"

#define GRID_X	56
#define GRID_Z	100
#define NUM_FIRES 4
#define REFL_X	2
#define REFL_Y	2
#define FLAMES	18
#define MOTES	60
#define NUM_WAVES 4
#define TILE_X	14	/* cells of the water grid that are culled together */
#define TILE_Z	20
#define TILES_X	(GRID_X / TILE_X)
#define TILES_Z	(GRID_Z / TILE_Z)
#define COLS	((GRID_X + 4) & ~3)	/* columns, rounded up to whole SSE registers */

struct water_vtx {	/* 32 bytes, the ripple coordinates follow from the position */
	float p[3];
	uint32_t c;	/* packed half vector, alpha = Fresnel */
	float refl[4];	/* RECT texels, projective */
};

enum world_state {	/* baked twice: as is, and for the mirrored pass */
	S_SKY, S_RIDGE, S_STARS, S_MOON, S_MARBLE, S_STONE, S_BRONZE, S_GEM_IN, S_GEM, S_GLOW,
	S_FLARE, NUM_WORLD_STATES,
};

/* A mesh whose light is in its vertex colours, except for one fire per chunk. */
struct prelit {
	struct pm_gmesh g;
	uint8_t *fire;		/* of every chunk, NUM_FIRES = none is close */
};

struct water {
	struct pm_gmesh sky, ridges, stars, floor, crystal, ring, bronze, mask;
	struct prelit marble[2], stone[2];	/* [1]: coarser, for the mirror */
	struct pm_gmesh grid;	/* indices and tiles only */
	cel_target *refl_rt;
	uint32_t refl_w, refl_h;
	const struct pm_state *st[NUM_WORLD_STATES][2];
	const struct pm_state *s_floor, *s_caustic, *s_water;
	_Alignas(16) float gx[COLS];
	float gz[GRID_Z + 1], calm[GRID_Z + 1];
	/* sine and cosine of the x and z part of every wave's phase */
	_Alignas(16) float col[NUM_WAVES][2][COLS];
	float row[GRID_Z + 1][NUM_WAVES][2];
	float flick[NUM_FIRES];
	struct pm_batch moon, glow, flare;	/* of this frame, for both passes */
	struct pm_sprite sprite[NUM_FIRES * (FLAMES + 1) + MOTES + 8];
};

static const vec3 fire_pos[NUM_FIRES] = {
	{ -4.75f, 2.02f, 4.2f }, { 4.75f, 2.02f, 4.2f }, { -4.75f, 2.02f, -4 }, { 4.75f, 2.02f, -4 },
};
static const vec3 crystal_pos = { 0, 4.0f, -9 };
/* What shines without moving or flickering. */
static const struct {
	vec3 shines, color;
} far_light[3] = {
	{ { 0.45f, -0.75f, -0.75f }, { 0.20f, 0.25f, 0.46f } },	/* moonlit sky */
	{ { -0.12f, -0.22f, 1 }, { 1.05f, 0.46f, 0.20f } },	/* afterglow */
	{ { 0.1f, 1, 0.45f }, { 0.22f, 0.11f, 0.15f } },	/* off the lake */
};
static const vec3 ambient_light = { 0.17f, 0.13f, 0.25f }, crystal_light = { 0.25f, 1.05f, 1.25f };
static const vec3 fire_light = { 1.35f, 0.62f, 0.20f };
#define CRYSTAL_REACH	6.5f
#define FIRE_REACH	6
#define FIRE_MEAN	0.93f	/* of flicker() */
static const float col_z[5] = { 6, 2, -2, -6, -10 };

#define COL_X		5.9f
#define BANK_IN		4.2f
#define BANK_OUT	9.4f
#define BANK_TOP	0.55f
#define SUN_AZ		0.05f
#define SUN_EL		0.045f

/* =================================================================== sky */

static vec3 sky_gradient(float deg)
{
	static const struct {
		float deg;
		vec3 c;
	} stop[] = {
		{ -5, { 0.98f, 0.60f, 0.32f } }, { 0, { 0.98f, 0.52f, 0.26f } },
		{ 5, { 0.90f, 0.36f, 0.28f } }, { 11, { 0.72f, 0.24f, 0.38f } },
		{ 20, { 0.36f, 0.15f, 0.40f } }, { 32, { 0.15f, 0.10f, 0.32f } },
		{ 55, { 0.055f, 0.055f, 0.19f } }, { 91, { 0.025f, 0.03f, 0.11f } },
	};
	uint32_t i = 0;

	while (i + 2 < PM_COUNT(stop) && deg > stop[i + 1].deg)
		i++;
	return vlerp(stop[i].c, stop[i + 1].c,
		     smooth(stop[i].deg, stop[i + 1].deg, deg));
}

static float cloud_density(vec3 d)
{
	/* Project onto a cloud deck so the streaks converge at the horizon. */
	float k = 1 / (d.y + 0.10f), x = d.x * k * 0.55f, z = d.z * k * 1.25f;
	float warp = pm_noise(x * 0.7f + 3, z * 0.7f, 64, 5) * 0.5f;

	return pm_fbm(x + warp + 20, z + warp * 0.5f + 20, 64, 5, 9);
}

static vec3 dusk(float az, float el)
{
	const vec3 sun = v3(sinf(SUN_AZ) * cosf(SUN_EL), sinf(SUN_EL), -cosf(SUN_AZ) * cosf(SUN_EL));
	const vec3 dir = v3(sinf(az) * cosf(el), sinf(el), -cosf(az) * cosf(el));
	const float deg = el * 180 / PM_PI, ang = acosf(clampf(vdot(dir, sun), -1, 1));
	const float away = smooth(0.25f, 1.3f, fabsf(az - SUN_AZ));
	vec3 c = sky_gradient(deg);

	c = vlerp(c, v3(0.27f, 0.14f, 0.36f), away * expf(-fmaxf(deg, 0) / 14) * 0.85f);
	if (deg > -1) {
		vec3 up = v3(dir.x, fmaxf(dir.y, 0), dir.z);
		vec3 toward = vnorm(vmad(up, vsub(sun, up), 0.10f));
		float d0 = cloud_density(up), d1 = cloud_density(toward);
		float cover = smooth(0.02f, 0.42f, d0 + 0.05f) * smooth(-1, 5, deg) *
			      (1 - smooth(24, 52, deg));
		float lit = satf(0.42f + (d0 - d1) * 3.2f) * expf(-ang * 1.7f);
		vec3 body = vlerp(v3(0.30f, 0.12f, 0.28f), v3(0.09f, 0.07f, 0.20f),
				  smooth(6, 30, deg));

		c = vlerp(c, vadd(body, vmul(v3(1.25f, 0.55f, 0.32f), lit * 1.5f)), cover * 0.88f);
	}
	c = vadd(c, vmul(v3(1, 0.72f, 0.38f), 0.62f * expf(-ang * 13)));
	c = vadd(c, vmul(v3(0.95f, 0.35f, 0.16f), 0.22f * expf(-ang * 3.0f)));
	return c;
}

static cel_texture *sky_texture(struct pm_app *a)
{
	const uint32_t w = a->lowres ? 256 : 1024, h = w / 2;
	struct pm_img img = pm_img_new(w, h);

	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			float az = ((float)x + 0.5f) / (float)w * PM_PI - PM_PI / 2;
			/* more texels near the horizon */
			float t = 1 - ((float)y + 0.5f) / (float)h;
			float el = (t * t * 0.6f + t * 0.4f) * 1.45f - 0.02f;
			/* fine noise hides 8-bit steps in the dark part */
			float n = (pm_hash((int)x, (int)y, 1) - 0.5f) / 170;

			img.px[y * w + x] = argb(vadd(dusk(az, el), v3(n, n, n)), 1);
		}
	}
	return pm_texture(a, img, PM_TEX_OPAQUE | PM_TEX_NOMIP);
}

static struct pm_gmesh sky_mesh(struct pm_app *a)
{
	const int nu = 24, nv = 16;
	struct pm_mesh m;

	pm_mesh_init(&m, 0, 1);
	for (int j = 0; j <= nv; j++) {
		for (int i = 0; i <= nu; i++) {
			float s = (float)i / (float)nu, t = (float)j / (float)nv;
			float az = s * PM_PI - PM_PI / 2;
			float el = (t * t * 0.6f + t * 0.4f) * 1.45f - 0.02f;

			pm_vert(&m, v3(sinf(az) * cosf(el) * 420, sinf(el) * 420,
				       -cosf(az) * cosf(el) * 420), v3(0, 0, 1), s, 1 - t);
		}
	}
	pm_grid(&m, 0, 1, (uint32_t)nu, (uint32_t)nu + 1, (uint32_t)nv);
	return pm_upload(a, &m, CEL_BUF_VRAM_LOW);
}

/* Three mountain ranges, each a strip from the lake to its crest. */
static struct pm_gmesh ridge_mesh(struct pm_app *a)
{
	static const struct {
		float dist, height, freq;
		vec3 crest, foot;
	} layer[3] = {
		{ 330, 46, 9, { 0.42f, 0.19f, 0.37f }, { 0.86f, 0.42f, 0.35f } },
		{ 250, 32, 13, { 0.25f, 0.12f, 0.29f }, { 0.60f, 0.27f, 0.34f } },
		{ 180, 19, 19, { 0.13f, 0.07f, 0.20f }, { 0.38f, 0.17f, 0.29f } },
	};
	struct pm_mesh m;

	pm_mesh_init(&m, 0, 1);
	for (int l = 0; l < 3; l++) {
		const int n = 180;
		uint32_t base = m.nv;

		for (int i = 0; i <= n; i++) {
			float s = (float)i / (float)n, az = (s - 0.5f) * 2.4f;
			float r = pm_fbm(s * layer[l].freq, 0.5f + (float)l, 64, 6, 31 + (uint32_t)l);
			/* a valley where the sun goes down */
			float valley = 0.22f + 0.78f * smooth(0.03f, 0.42f, fabsf(az - SUN_AZ));
			float h = layer[l].height * valley * fmaxf(0.12f, 0.62f + r * 1.15f);
			vec3 d = v3(sinf(az) * layer[l].dist, 0, -cosf(az) * layer[l].dist);

			m.color = argb(layer[l].foot, 1);
			pm_vert(&m, d, v3(0, 0, 1), 0, 0);
			m.color = argb(layer[l].crest, 1);
			pm_vert(&m, vadd(d, v3(0, h, 0)), v3(0, 0, 1), 0, 0);
		}
		pm_grid(&m, base, 2, (uint32_t)n, 1, 1);
	}
	return pm_upload(a, &m, CEL_BUF_VRAM_LOW);
}

static struct pm_gmesh star_mesh(struct pm_app *a)
{
	struct pm_mesh m;

	pm_mesh_init(&m, 0, 1);
	for (int i = 0; i < 620; i++) {
		float az = (pm_hash(i, 1, 77) - 0.5f) * 2.6f;
		float el = 0.17f + 0.85f * pm_hash(i, 2, 77);
		float mag = powf(pm_hash(i, 3, 77), 5), warm = pm_hash(i, 4, 77);
		float size = 0.9f + 1.5f * mag;
		float glow = (0.28f + 0.9f * mag) * smooth(0.17f, 0.42f, el);
		vec3 d = v3(sinf(az) * cosf(el), sinf(el), -cosf(az) * cosf(el));
		vec3 x = vnorm(vcross(d, v3(0, 1, 0))), y = vcross(x, d);
		vec3 c = vlerp(v3(0.72f, 0.82f, 1), v3(1, 0.86f, 0.72f), warm);

		m.color = glow_argb(vmul(c, glow));
		pm_patch_uv(&m, vmad(vmad(vmul(d, 410), x, -size), y, -size), vmul(x, 2 * size),
			    vmul(y, 2 * size), 1, 1, 0, 1, 1, 0);
	}
	return pm_upload(a, &m, CEL_BUF_VRAM_LOW);
}

static cel_texture *moon_texture(struct pm_app *a)
{
	const uint32_t n = 128;
	struct pm_img img = pm_img_new(n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = ((float)(i % n) + 0.5f) * 2 / (float)n - 1;
		float y = ((float)(i / n) + 0.5f) * 2 / (float)n - 1;
		float r = sqrtf(x * x + y * y), disc = 1 - smooth(0.38f, 0.41f, r);
		float maria = 0.84f + 0.32f * pm_fbm(x * 4 + 8, y * 4 + 8, 32, 4, 3);
		float shade = 0.35f + 0.65f * smooth(-0.35f, 0.25f, x * 0.9f + y * 0.45f + 0.14f);
		float halo = 0.30f * powf(satf(1 - r), 2.4f);
		vec3 c = vmul(v3(0.98f, 0.95f, 0.92f), disc * maria * shade);

		img.px[i] = glow_argb(vadd(c, vmul(v3(0.55f, 0.55f, 0.85f), halo * (1 - disc))));
	}
	return pm_texture(a, img, 0);
}

/* ============================================================= materials */

static cel_texture *marble_texture(struct pm_app *a)
{
	const uint32_t n = 256;
	struct pm_img img = pm_img_new(n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = (float)(i % n) / (float)n * 4, y = (float)(i / n) / (float)n * 4;
		float w = pm_fbm(x, y, 4, 4, 3);
		float vein = 1 - fabsf(pm_noise(x + w * 1.4f, y + w * 1.4f, 4, 12)) * 3.2f;
		float fine = 1 - fabsf(pm_noise(x * 2 + w * 2, y * 2 + w, 8, 21)) * 5;
		float dirt = 0.5f + pm_fbm(x * 2, y * 2, 8, 4, 41);
		vec3 c = vlerp(v3(0.70f, 0.66f, 0.63f), v3(0.86f, 0.83f, 0.79f), satf(dirt));

		c = vlerp(c, v3(0.42f, 0.41f, 0.48f), powf(satf(vein), 5) * 0.42f);
		c = vlerp(c, v3(0.60f, 0.47f, 0.38f), powf(satf(fine), 6) * 0.35f);
		img.px[i] = argb(c, 1);
	}
	return pm_texture(a, img, PM_TEX_DXT1);
}

/* Ashlar blocks, four rows per repeat, joints staggered. */
static cel_texture *stone_texture(struct pm_app *a)
{
	const uint32_t n = 256;
	struct pm_img img = pm_img_new(n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = (float)(i % n) / (float)n * 2, y = (float)(i / n) / (float)n * 4;
		int row = (int)y;
		float bx = x + (row & 1 ? 0.5f : 0), fx = fractf(bx), fy = fractf(y);
		int cell = (int)floorf(bx) & 1;
		float edge = fminf(fminf(fx, 1 - fx) * 2, fminf(fy, 1 - fy));
		float tone = pm_hash(cell, row, 7), grain = pm_fbm(x * 8, y * 4, 16, 5, 13);
		vec3 c = vlerp(v3(0.52f, 0.47f, 0.45f), v3(0.70f, 0.63f, 0.56f), tone);

		c = vmul(c, 1 + grain * 0.55f);
		c = vmul(c, 0.35f + 0.65f * smooth(0.01f, 0.07f, edge));
		c = vmul(c, 1 + 0.18f * smooth(0.14f, 0.07f, edge) * smooth(0.03f, 0.07f, edge));
		img.px[i] = argb(c, 1);
	}
	return pm_texture(a, img, PM_TEX_DXT1);
}

static cel_texture *mosaic_texture(struct pm_app *a)
{
	const uint32_t n = 256;
	struct pm_img img = pm_img_new(n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = (float)(i % n) / (float)n * 4, y = (float)(i / n) / (float)n * 4;
		float fx = fractf(x), fy = fractf(y);
		float edge = fminf(fminf(fx, 1 - fx), fminf(fy, 1 - fy));
		float dx = fx - 0.5f, dy = fy - 0.5f, r = sqrtf(dx * dx + dy * dy);
		float tone = pm_hash((int)x, (int)y, 3), dirt = pm_fbm(x * 2, y * 2, 8, 5, 8);
		bool alt = ((int)x + (int)y) & 1;
		vec3 c = alt ? v3(0.60f, 0.56f, 0.46f) : v3(0.22f, 0.46f, 0.52f);

		if (r > 0.20f && r < 0.28f)
			c = alt ? v3(0.28f, 0.48f, 0.54f) : v3(0.80f, 0.70f, 0.44f);
		c = vmul(c, 0.78f + 0.3f * tone + dirt * 0.6f);
		c = vmul(c, 0.4f + 0.6f * smooth(0.01f, 0.05f, edge));
		img.px[i] = argb(c, 1);
	}
	return pm_texture(a, img, PM_TEX_DXT1);
}

/* Bright network between warped cells, the shape focused sunlight takes. */
static cel_texture *caustic_texture(struct pm_app *a)
{
	const uint32_t n = 256;
	struct pm_img img = pm_img_new(n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = (float)(i % n) / (float)n * 5, y = (float)(i / n) / (float)n * 5;
		float wx = x + 0.32f * pm_noise(x, y, 5, 51), wy = y + 0.32f * pm_noise(x, y, 5, 52);
		float f2, f1 = pm_worley(wx, wy, 5, 60, &f2);
		float v = expf(-(f2 - f1) * 7.5f) * 0.95f + 0.16f;

		img.px[i] = argb(v3(v, v, v), v);
	}
	return pm_texture(a, img, PM_TEX_GREY);
}

static cel_texture *ripple_texture(struct pm_app *a)
{
	const uint32_t n = 256;
	float *h = pm_alloc(a, n * n * sizeof(*h));

	for (uint32_t i = 0; i < n * n; i++) {
		float x = (float)(i % n) / (float)n * 6, y = (float)(i / n) / (float)n * 6;
		float w = pm_noise(x, y, 6, 71) * 0.5f;

		/* ridged noise gives small crests instead of round bumps */
		h[i] = 0.62f * (1 - 2 * fabsf(pm_noise(x + w, y * 2 + w, 12, 72))) +
		       0.30f * pm_noise(x * 2, y * 4 + w, 24, 73) +
		       0.14f * pm_noise(x * 5, y * 8, 60, 74);
	}
	for (int pass = 0; pass < 2; pass++) {	/* soften the creases */
		for (uint32_t i = 0; i < n * n; i++) {
			uint32_t x = i % n, y = i / n;

			h[i] = 0.4f * h[i] + 0.3f * h[y * n + (x + 1) % n] +
			       0.3f * h[(y + 1) % n * n + x];
		}
	}
	float *g = pm_alloc(a, n * n * sizeof(*g));

	for (uint32_t i = 0; i < n * n; i++)
		g[i] = satf(0.5f + 0.5f * h[i]);
	return pm_texture(a, pm_normal_map(h, g, n, n, 1.9f), PM_TEX_NORMAL | PM_TEX_DXT5);
}

static vec3 gem_env(vec3 d, const void *arg)
{
	float band = 0.5f + 0.5f * sinf(d.x * 6 + d.y * 7 + d.z * 3), up = d.y * 0.5f + 0.5f;
	vec3 c = vlerp(v3(0.01f, 0.10f, 0.32f), v3(0.20f, 0.90f, 1), up * up);

	(void)arg;
	c = vadd(c, vmul(v3(0.8f, 0.9f, 0.9f), powf(band, 5) * 0.9f));
	return vadd(c, vmul(v3(1, 0.62f, 0.2f), powf(satf(-d.z), 6) * 0.5f));
}

static vec3 gold_env(vec3 d, const void *arg)
{
	vec3 c = vlerp(v3(0.10f, 0.05f, 0.05f), v3(0.75f, 0.45f, 0.35f), smooth(-0.4f, 0.1f, d.y));

	(void)arg;
	c = vlerp(c, v3(0.24f, 0.2f, 0.42f), smooth(0.05f, 0.7f, d.y));
	return vadd(c, vmul(v3(1, 0.8f, 0.5f), powf(satf(1 - fabsf(d.y - 0.1f) * 3), 3)));
}

/* ============================================================== geometry */

enum detail { NEAR, FAR, MIRROR };

static void column(struct pm_mesh *m, float x, float z, float height, bool broken, enum detail lod)
{
	static const float base[][2] = {
		{ 0.74f, 0.14f }, { 0.74f, 0.20f }, { 0.79f, 0.25f }, { 0.79f, 0.33f },
		{ 0.70f, 0.38f }, { 0.64f, 0.42f }, { 0.68f, 0.47f }, { 0.68f, 0.52f },
		{ 0.58f, 0.58f },
	};
	static const float capital[][2] = {
		{ 0.47f, 0 }, { 0.53f, 0.04f }, { 0.53f, 0.09f }, { 0.47f, 0.13f }, { 0.48f, 0.2f },
		{ 0.56f, 0.32f }, { 0.68f, 0.42f }, { 0.74f, 0.48f }, { 0.74f, 0.52f },
	};
	/* the same with only what still shows from afar */
	static const float plain_base[][2] = {
		{ 0.74f, 0.14f }, { 0.79f, 0.25f }, { 0.79f, 0.33f }, { 0.64f, 0.42f }, { 0.68f, 0.52f },
		{ 0.58f, 0.58f },
	};
	static const float plain_capital[][2] = {
		{ 0.47f, 0 }, { 0.53f, 0.04f }, { 0.53f, 0.09f }, { 0.47f, 0.13f }, { 0.56f, 0.32f },
		{ 0.74f, 0.48f }, { 0.74f, 0.52f },
	};
	static const int seg[] = { 24, 16, 10 };
	const cel_mat4 at = pm_trans(x, BANK_TOP, z);

	m->m = at;
	pm_box(m, v3(0, 0.07f, 0), v3(0.86f, 0.07f, 0.86f));
	if (lod == NEAR)
		pm_lathe(m, base, PM_COUNT(base), seg[lod], 4, 0.5f);
	else
		pm_lathe(m, plain_base, PM_COUNT(plain_base), seg[lod], 4, 0.5f);
	if (lod == MIRROR) {	/* the ripples swallow the flutes */
		pm_fluted(m, 0.54f, 0.44f, 0.56f, height, 12, 1, 5, 0);
	} else if (lod == NEAR) {
		pm_fluted(m, 0.56f, 0.46f, 0.56f, height, 16, 4, 6, 0.11f);
	} else {	/* one vertex per groove has no shape to shade, but a tone */
		const uint32_t first = m->nv;

		pm_fluted(m, 0.56f, 0.46f, 0.56f, height, 16, 2, 6, 0.11f);
		for (uint32_t v = first; v < m->nv; v++)
			if ((v - first) % (16 * 2 + 1) & 1)
				m->v[v].c = 0xffb0b0b0;
	}
	if (broken) {	/* a jagged cone closes the shaft */
		const float top[][2] = { { 0.52f, height - 0.02f }, { 0.36f, height + 0.14f },
					 { 0.10f, height + 0.05f }, { 0.01f, height + 0.22f } };

		pm_lathe(m, top, 4, 9, 1, 1);
	} else {
		m->m = pm_mul(at, pm_trans(0, height, 0));
		if (lod == NEAR)
			pm_lathe(m, capital, PM_COUNT(capital), seg[lod], 4, 0.5f);
		else
			pm_lathe(m, plain_capital, PM_COUNT(plain_capital), seg[lod], 4, 0.5f);
		pm_box(m, v3(0, 0.60f, 0), v3(0.84f, 0.08f, 0.84f));
	}
	cel_mat4_identity(&m->m);
	pm_end_chunk(m);
}

/* In two halves, one for the fire in front and one for the fire behind. */
static void entablature(struct pm_mesh *m, float x, float z0, float z1, enum detail lod)
{
	const float y = BANK_TOP + 5.18f, zc = (z0 + z1) / 2, hz = (z1 - z0) / 2, cell = m->cell;

	pm_box(m, v3(x, y + 0.22f, zc), v3(0.60f, 0.22f, hz));
	pm_box(m, v3(x, y + 0.60f, zc), v3(0.54f, 0.16f, hz));
	pm_box(m, v3(x, y + 0.98f, zc), v3(0.84f, 0.12f, hz + 0.12f));
	if (lod == MIRROR)
		return;
	pm_box(m, v3(x, y + 1.15f, zc), v3(0.74f, 0.05f, hz + 0.02f));
	m->cell = 0;
	for (float z = z0 + 0.3f; z < z1; z += 0.5f) {	/* dentils, their backs are in the beam */
		for (int side = -1; side <= 1; side += 2) {
			const float s = (float)side, face = x + s * 0.70f, d = s * 0.14f;

			pm_patch(m, v3(face, y + 0.73f, z + d), v3(0, 0, -2 * d), v3(0, 0.14f, 0));
			pm_patch(m, v3(face - s * 0.16f, y + 0.73f, z - d), v3(s * 0.16f, 0, 0), v3(0, 0, 2 * d));
			pm_patch(m, v3(x + 0.62f * s - 0.08f, y + 0.73f, z + 0.14f), v3(0.16f, 0, 0), v3(0, 0.14f, 0));
			pm_patch(m, v3(x + 0.62f * s + 0.08f, y + 0.73f, z - 0.14f), v3(-0.16f, 0, 0), v3(0, 0.14f, 0));
		}
	}
	m->cell = cell;
}

static vec3 fire_on(const struct pm_build_vtx *v, uint32_t fire)
{
	return pm_shade_point(v3(v->p[0], v->p[1], v->p[2]), v3(v->n[0], v->n[1], v->n[2]),
			      vadd(fire_pos[fire], v3(0, 0.45f, 0)), vmul(fire_light, FIRE_MEAN), FIRE_REACH);
}

static float occlusion(const struct pm_build_vtx *v)
{
	const float x = fabsf(v->p[0]), y = v->p[1], z = v->p[2];
	float k = 1;

	if (v->n[1] > 0.7f && y > 0.5f && y < 0.6f) {	/* bank tops */
		for (uint32_t c = 0; c < PM_COUNT(col_z); c++) {
			float dx = x - COL_X, dz = z - col_z[c];

			k *= 1 - 0.62f * expf(-fmaxf(sqrtf(dx * dx + dz * dz) - 0.8f, 0) * 2.2f);
		}
	}
	if (y > 5.2f && v->n[1] < -0.5f)	/* undersides of the beams */
		k *= 0.62f;
	if (y < 0.35f)
		k *= 0.45f + 0.55f * smooth(-0.05f, 0.35f, y);
	return k;
}

static void bake_vertex(struct pm_build_vtx *v, uint32_t live)
{
	const vec3 p = v3(v->p[0], v->p[1], v->p[2]), n = v3(v->n[0], v->n[1], v->n[2]);
	const float k = occlusion(v) * (float)(v->c & 255) / 255;
	vec3 c = vadd(ambient_light, pm_shade_point(p, n, crystal_pos, crystal_light, CRYSTAL_REACH));

	for (uint32_t i = 0; i < PM_COUNT(far_light); i++)
		c = vadd(c, pm_shade_dir(n, far_light[i].shines, far_light[i].color));
	for (uint32_t f = 0; f < NUM_FIRES; f++)
		if (f != live)
			c = vadd(c, fire_on(v, f));
	c = vmul(c, k);
	if (live < NUM_FIRES)	/* the hardware does not know about the shadows */
		c = vmad(c, fire_on(v, live), k - 1);
	v->c = argb(v3(fmaxf(c.x, 0), fmaxf(c.y, 0), fmaxf(c.z, 0)), 1);
}

/*
 * Contact shadows and a dark waterline, times all light that does not change: the sky,
 * the crystal, and the fires at their mean brightness. Only the fire that a chunk gets
 * most of is left to the hardware; its flicker is what one would see.
 */
static struct prelit bake_light(struct pm_app *a, struct pm_mesh *m)
{
	struct prelit out;

	pm_end_chunk(m);
	out.fire = pm_alloc(a, m->nc);
	for (uint32_t c = 0; c < m->nc; c++) {
		float most[NUM_FIRES] = { 0 };

		for (uint32_t i = 0; i < m->chunk[c].nv; i++) {
			const struct pm_build_vtx *v = &m->v[m->chunk[c].v0 + i];

			for (uint32_t f = 0; f < NUM_FIRES; f++)
				most[f] = fmaxf(most[f], fire_on(v, f).x);
		}
		out.fire[c] = NUM_FIRES;
		for (uint32_t f = 0, best = 0; f < NUM_FIRES; f++) {
			if (most[f] < most[best] || most[f] < 0.2f)
				continue;
			best = f;
			out.fire[c] = (uint8_t)f;
		}
		for (uint32_t i = 0; i < m->chunk[c].nv; i++)
			bake_vertex(&m->v[m->chunk[c].v0 + i], out.fire[c]);
	}
	out.g = pm_upload(a, m, CEL_BUF_VRAM_LOW);
	return out;
}

static void build_marble(struct pm_app *a, struct water *w, enum detail lod)
{
	struct pm_mesh m;

	/* columns, beams, the moon gate */
	pm_mesh_init(&m, lod == MIRROR ? 2.4f : 1.2f, 0.4f);
	for (int side = -1; side <= 1; side += 2) {
		for (uint32_t c = 0; c < PM_COUNT(col_z); c++) {
			bool broken = side > 0 && c == 0;

			column(&m, (float)side * COL_X, col_z[c], broken ? 2.5f : 4.5f, broken,
			       lod == NEAR && c > 1 ? FAR : lod);
		}
	}
	for (int side = -1; side <= 1; side += 2) {
		entablature(&m, (float)side * COL_X, -11, -1, lod);
		pm_end_chunk(&m);
		entablature(&m, (float)side * COL_X, -1, side < 0 ? 7 : 3.1f, lod);
		pm_end_chunk(&m);
	}
	if (lod != MIRROR) {	/* a fallen drum next to the broken column */
		m.m = pm_mul(pm_trans(7.3f, BANK_TOP + 0.46f, 7.3f),
			     pm_mul(pm_rot(0.5f, 0, 1, 0), pm_rot(PM_PI / 2, 0, 0, 1)));
		pm_fluted(&m, 0.5f, 0.48f, -0.6f, 0.6f, 16, 4, 2, 0.11f);
		pm_end_chunk(&m);
	}
	/* the gate: a ring standing on two piers behind the altar */
	m.cell = 0.7f;
	m.uv = 0.5f;
	m.m = pm_trans(0, 3.7f, -13);
	pm_arch(&m, 3.35f, 3.6f, 0.42f, -0.75f, PM_PI + 0.75f, lod == MIRROR ? 24 : 48);
	pm_arch(&m, 3.6f, 4.25f, 0.55f, -0.75f, PM_PI + 0.75f, lod == MIRROR ? 24 : 48);
	pm_arch(&m, 4.25f, 4.45f, 0.66f, -0.55f, PM_PI + 0.55f, lod == MIRROR ? 24 : 48);
	cel_mat4_identity(&m.m);
	pm_box(&m, v3(0, 8.35f, -13), v3(0.42f, 0.55f, 0.72f));	/* keystone */
	for (int side = -1; side <= 1; side += 2) {
		pm_box(&m, v3((float)side * 3.7f, 0.65f, -13), v3(1.05f, 0.65f, 1.0f));
		pm_box(&m, v3((float)side * 3.7f, 1.42f, -13), v3(1.2f, 0.12f, 1.15f));
	}
	w->marble[lod == MIRROR] = bake_light(a, &m);
}

/* Dressed stone: banks, altar steps, pedestals, a far aqueduct. */
static void build_stone(struct pm_app *a, struct water *w, enum detail lod)
{
	const float cell = lod == MIRROR ? 1.4f : 0.62f;
	struct pm_mesh m;

	pm_mesh_init(&m, cell, 0.42f);
	for (int k = 0; k < 4; k++) {	/* a fire on each quarter */
		const float x = (k & 1 ? 1 : -1) * (BANK_IN + BANK_OUT) / 2, hx = (BANK_OUT - BANK_IN) / 2;
		const float z = k & 2 ? 7 : -6, hz = k & 2 ? 7 : 6;

		/* only the sides towards the water and the camera ever show */
		m.cell = lod == MIRROR ? cell : 1.2f;
		pm_box(&m, v3(x, 0.215f, z), v3(hx, 0.275f, hz));
		m.cell = cell;
		pm_box(&m, v3(x, BANK_TOP - 0.06f, z), v3(hx + 0.1f, 0.06f, hz + (k & 2 ? 0.1f : 0)));
		pm_end_chunk(&m);
	}
	for (int i = 0; i < 4; i++) {
		float h = 3.1f - 0.55f * (float)i, y = 0.17f + 0.34f * (float)i;

		pm_box(&m, v3(0, y, crystal_pos.z), v3(h, 0.17f, h * 0.82f));
	}
	{
		static const float altar[][2] = {
			{ 0.95f, 1.36f }, { 0.95f, 1.46f }, { 0.72f, 1.56f }, { 0.52f, 1.72f },
			{ 0.48f, 1.95f }, { 0.60f, 2.1f }, { 0.86f, 2.2f }, { 0.92f, 2.26f },
			{ 0.92f, 2.34f }, { 0.55f, 2.36f }, { 0.01f, 2.30f },
		};

		m.m = pm_trans(crystal_pos.x, 0, crystal_pos.z);
		pm_lathe(&m, altar, PM_COUNT(altar), lod == MIRROR ? 14 : 24, 4, 0.5f);
		pm_end_chunk(&m);
	}
	for (uint32_t i = 0; i < NUM_FIRES; i++) {
		static const float ped[][2] = {
			{ 0.36f, 0 }, { 0.36f, 0.12f }, { 0.26f, 0.2f }, { 0.2f, 0.3f },
			{ 0.17f, 0.75f }, { 0.22f, 0.86f }, { 0.3f, 0.9f }, { 0.3f, 0.96f },
		};

		m.m = pm_trans(fire_pos[i].x, BANK_TOP, fire_pos[i].z);
		pm_lathe(&m, ped, PM_COUNT(ped), lod == MIRROR ? 8 : 16, 2, 1);
		pm_end_chunk(&m);
	}
	m.cell = 0;
	for (int side = -1; side <= 1; side += 2) {	/* ruined aqueducts out in the lake */
		for (int i = 0; i < 6; i++) {
			float x = (float)side * (17 + 7.0f * (float)i), z = -52 - 4.0f * (float)i;
			float h = side < 0 && i == 3 ? 5.5f : 9;

			cel_mat4_identity(&m.m);
			pm_box(&m, v3(x, h / 2, z), v3(0.95f, h / 2, 0.9f));
			if (i == 5 || (side < 0 && (i == 2 || i == 3)))
				continue;
			m.m = pm_mul(pm_trans(x + (float)side * 3.5f, 6.9f, z - 2),
				     pm_rot((float)side * 0.52f, 0, 1, 0));
			pm_arch(&m, 2.9f, 3.9f, 0.8f, 0, PM_PI, 14);
			pm_box(&m, v3(0, 4.1f, 0), v3(4.3f, 0.42f, 0.95f));
		}
	}
	w->stone[lod == MIRROR] = bake_light(a, &m);
}

static void build_temple(struct pm_app *a, struct water *w)
{
	struct pm_mesh m;

	build_marble(a, w, NEAR);
	build_marble(a, w, MIRROR);
	build_stone(a, w, NEAR);
	build_stone(a, w, MIRROR);

	/* below the surface: floor and bank walls, never mirrored */
	pm_mesh_init(&m, 0.8f, 0.42f);
	pm_patch(&m, v3(-BANK_IN, -1.45f, 14), v3(2 * BANK_IN, 0, 0), v3(0, 0, -28));
	pm_patch(&m, v3(-BANK_IN - 0.02f, -1.45f, 14), v3(0, 0, -26), v3(0, 1.42f, 0));
	pm_patch(&m, v3(BANK_IN + 0.02f, -1.45f, -12), v3(0, 0, 26), v3(0, 1.42f, 0));
	for (uint32_t i = 0; i < m.nv; i++) {	/* light fades with depth and distance */
		float d = satf(1 + m.v[i].p[1] / 2.6f), f = smooth(-13, 6, m.v[i].p[2]);

		m.v[i].c = argb(vmul(v3(0.42f, 0.74f, 0.80f), d * (0.35f + 0.65f * f)), 1);
	}
	w->floor = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	/* bronze bowls */
	pm_mesh_init(&m, 0, 1);
	for (uint32_t i = 0; i < NUM_FIRES; i++) {
		static const float bowl[][2] = {
			{ 0.10f, 0.94f }, { 0.34f, 1.02f }, { 0.52f, 1.17f }, { 0.60f, 1.34f },
			{ 0.64f, 1.36f }, { 0.64f, 1.40f }, { 0.54f, 1.40f }, { 0.40f, 1.24f },
			{ 0.01f, 1.18f },
		};

		m.m = pm_trans(fire_pos[i].x, BANK_TOP, fire_pos[i].z);
		pm_lathe(&m, bowl, PM_COUNT(bowl), 20, 1, 1);
		pm_end_chunk(&m);
	}
	w->bronze = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	pm_mesh_init(&m, 0, 1);
	m.list = true;	/* facets share no vertices */
	pm_gem(&m, 0.66f, 1.55f, 1.20f, 0.45f, 6);
	w->crystal = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	pm_mesh_init(&m, 0, 1);
	pm_torus(&m, 1, 0.035f, 56, 6);
	w->ring = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	/* For the size on the screen: basin, lake on both sides, lake behind. */
	pm_mesh_init(&m, 0, 1);
	pm_patch(&m, v3(-BANK_IN - 1, 0, 14.2f), v3(2 * BANK_IN + 2, 0, 0), v3(0, 0, -25.2f));
	pm_patch(&m, v3(-400, 0, 14.2f), v3(400 - BANK_OUT + 0.2f, 0, 0), v3(0, 0, -25.2f));
	pm_patch(&m, v3(BANK_OUT - 0.2f, 0, 14.2f), v3(400 - BANK_OUT + 0.2f, 0, 0), v3(0, 0, -25.2f));
	pm_patch(&m, v3(-400, 0, -10.5f), v3(800, 0, 0), v3(0, 0, -395));
	w->mask = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
}

static const float wave[NUM_WAVES][4] = {	/* kx, kz, speed, amplitude */
	{ 0.55f, 1.35f, 1.5f, 0.016f }, { -1.25f, 1.9f, 2.1f, 0.010f },
	{ 2.6f, 2.9f, 2.7f, 0.0055f }, { -3.4f, 4.4f, 3.4f, 0.0036f },
};

static void build_grid(struct pm_app *a, struct water *w)
{
	float z = 13.6f, step = 0.15f;
	struct pm_mesh m;

	for (int i = 0; i < COLS; i++) {
		float s = (float)(i < GRID_X ? i : GRID_X) / GRID_X * 2 - 1;

		w->gx[i] = s * 9 + s * s * s * 130;
		for (int k = 0; k < NUM_WAVES; k++) {
			w->col[k][0][i] = sinf(wave[k][0] * w->gx[i]);
			w->col[k][1][i] = cosf(wave[k][0] * w->gx[i]);
		}
	}
	for (int j = 0; j <= GRID_Z; j++) {
		w->gz[j] = z;
		/* waves shorter than the grid can carry must not be there */
		w->calm[j] = 1 / (1 + powf(step * 1.4f, 2)) * smooth(-120, -10, z);
		for (int k = 0; k < NUM_WAVES; k++) {
			w->row[j][k][0] = sinf(wave[k][1] * z);
			w->row[j][k][1] = cosf(wave[k][1] * z);
		}
		z -= step;
		step *= 1.052f;
	}
	pm_mesh_init(&m, 0, 1);
	for (int j = 0; j < TILES_Z; j++) {
		for (int i = 0; i < TILES_X; i++) {
			pm_grid(&m, (uint32_t)(j * TILE_Z * COLS + i * TILE_X), 1, TILE_X, COLS, TILE_Z);
			pm_end_chunk(&m);
		}
	}
	w->grid = (struct pm_gmesh){ .ni = m.ni, .nc = m.nc, .prim = CEL_TRI_STRIP,
				     .idx = pm_alloc(a, m.ni * sizeof(*m.i)),
				     .chunk = pm_alloc(a, m.nc * sizeof(*m.chunk)) };
	memcpy(w->grid.idx, m.i, m.ni * sizeof(*m.i));
	for (uint32_t k = 0; k < m.nc; k++) {
		uint32_t i = k % TILES_X * TILE_X, j = k / TILES_X * TILE_Z;
		float x0 = w->gx[i], x1 = w->gx[i + TILE_X], z0 = w->gz[j], z1 = w->gz[j + TILE_Z];

		w->grid.chunk[k] = m.chunk[k];
		w->grid.chunk[k].mid = v3((x0 + x1) / 2, 0, (z0 + z1) / 2);
		w->grid.chunk[k].half = v3((x1 - x0) / 2, 0.05f, (z0 - z1) / 2);
	}
	pm_mesh_free(&m);
}

/* ================================================================ states */

/*
 * TEX0 = reflection image, TEX1 = ripple normals with height in alpha,
 * primary = half vector, primary alpha = Fresnel.
 *   F    = primary.a + 0.7 * (height - 1/2)
 *   d    = 2 (N.H) - 1,  glint = 2 (2 d - 1)^2 - 1
 *   rgb  = F * reflection + (1 - F) * scatter + glint * sun,  a = F
 */
static const cel_rc_desc rc_water = {
	.num_stages = 2,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX1 | CEL_RC_EXPAND_NORMAL,
			 .b = CEL_RC_PRIMARY | CEL_RC_EXPAND_NORMAL,
			 .out_ab = CEL_RC_SPARE0, .dot_ab = true, .bias = true,
			 .scale = CEL_RC_SCALE_2 },
		.alpha = { .a = CEL_RC_PRIMARY | CEL_RC_ALPHA, .b = CEL_RC_ONE,
			   .c = CEL_RC_TEX1 | CEL_RC_ALPHA | CEL_RC_HALF_BIAS_NORMAL,
			   .d = CEL_RC_CONST0 | CEL_RC_ALPHA, .out_sum = CEL_RC_SPARE1 },
	},
	.stage[1] = {
		.rgb = { .a = CEL_RC_SPARE0 | CEL_RC_EXPAND_NORMAL,
			 .b = CEL_RC_SPARE0 | CEL_RC_EXPAND_NORMAL, .out_ab = CEL_RC_SPARE0,
			 .bias = true, .scale = CEL_RC_SCALE_2 },
	},
	.a = CEL_RC_SPARE1 | CEL_RC_ALPHA, .b = CEL_RC_TEX0, .c = CEL_RC_CONST0,
	.d = CEL_RC_E_TIMES_F, .e = CEL_RC_SPARE0, .f = CEL_RC_CONST1,
	.g = CEL_RC_SPARE1 | CEL_RC_ALPHA,
	.color0 = 0x90042838, .color1 = 0xffa06838,
};

/* rgb = 4 * causticA * causticB * tint */
static const cel_rc_desc rc_caustic = {
	.num_stages = 2,
	.stage[0].rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_TEX1, .out_ab = CEL_RC_SPARE0,
			  .scale = CEL_RC_SCALE_4 },
	.stage[1].rgb = { .a = CEL_RC_SPARE0, .b = CEL_RC_CONST0, .out_ab = CEL_RC_SPARE0,
			  .scale = CEL_RC_SCALE_2 },
	.a = CEL_RC_ONE, .b = CEL_RC_SPARE0,
	.color0 = 0xff789c90,
};

static void bake_world(struct pm_app *a, struct water *w, enum world_state id, cel_state_desc d)
{
	w->st[id][0] = pm_state(a, &d);
	if (d.cull)
		d.cull = d.cull == CEL_CULL_BACK ? CEL_CULL_FRONT : CEL_CULL_BACK;
	w->st[id][1] = pm_state(a, &d);
}

static void bake_all(struct pm_app *a, struct water *w)
{
	static cel_rc_desc rc_gem, rc_gold;
	const cel_sampler clamp = { .wrap_s = CEL_WRAP_CLAMP, .wrap_t = CEL_WRAP_CLAMP };
	const cel_sampler mirror = { .texgen = CEL_TEXGEN_REFLECTION_MAP };
	cel_texture *caustic = caustic_texture(a), *ripple = ripple_texture(a), *refl = NULL;
	cel_state_desc d;
	int err;

	w->refl_w = (a->w / REFL_X + 1) & ~1u;	/* NV11 takes no RECT texture of odd width */
	w->refl_h = a->h / REFL_Y;
	w->refl_rt = pm_target(a, &(cel_target_desc){ w->refl_w, w->refl_h,
		a->bpp == 16 ? CEL_FMT_R5G6B5 : CEL_FMT_X8R8G8B8, a->bpp == 16 ? CEL_FMT_Z16 : CEL_FMT_Z24S8 });
	err = cel_texture_from_target(w->refl_rt, &refl);
	pm_keep_tex(a, refl, err);

	bake_world(a, w, S_SKY, (cel_state_desc){
		.combiner = &cel_rc_preset_replace, .tex = { sky_texture(a) }, .sampler[0] = clamp,
	});
	bake_world(a, w, S_RIDGE, (cel_state_desc){ .depth = CEL_DEPTH_LEQUAL });
	d = (cel_state_desc){
		.tex = { a->glow }, .blend = CEL_BLEND_ADD, .depth = CEL_DEPTH_LEQUAL_NOWRITE,
		.sampler[0] = clamp, PM_GLOW_TEST,
	};
	bake_world(a, w, S_STARS, d);
	d.combiner = &pm_rc_add_fog;
	bake_world(a, w, S_GLOW, d);
	d.tex[0] = a->star;
	bake_world(a, w, S_FLARE, d);
	d.combiner = NULL;
	d.tex[0] = moon_texture(a);
	bake_world(a, w, S_MOON, d);

	d = (cel_state_desc){
		.combiner = &pm_rc_lit2x_fog, .depth = CEL_DEPTH_LEQUAL, .cull = CEL_CULL_BACK,
		.tex = { marble_texture(a) }, .lighting = true,
		.color_material = CEL_CM_EMISSION,	/* the baked light */
	};
	bake_world(a, w, S_MARBLE, d);
	d.tex[0] = stone_texture(a);
	bake_world(a, w, S_STONE, d);

	rc_gold = pm_rc_metal;
	rc_gold.color0 = 0xffb08048;
	rc_gem = pm_rc_metal;
	rc_gem.color0 = 0xa0b8c8d0;
	d = (cel_state_desc){
		.combiner = &rc_gold, .depth = CEL_DEPTH_LEQUAL, .cull = CEL_CULL_BACK,
		.tex = { pm_cube(a, 64, gold_env, NULL, 0) }, .sampler[0] = mirror,
		.lighting = true, .normalize = true, .secondary_color = true,
	};
	bake_world(a, w, S_BRONZE, d);
	d.tex[0] = pm_cube(a, 64, gem_env, NULL, 0);
	d.combiner = &rc_gem;
	d.cull = CEL_CULL_FRONT;	/* the far facets, seen through the near ones */
	bake_world(a, w, S_GEM_IN, d);
	d.cull = CEL_CULL_BACK;
	d.blend = CEL_BLEND_ALPHA;
	bake_world(a, w, S_GEM, d);

	w->s_floor = pm_state(a, &(cel_state_desc){
		.combiner = &pm_rc_lit2x, .tex = { mosaic_texture(a) }, .depth = CEL_DEPTH_LEQUAL,
		.sampler[0].min = PM_BILINEAR,
		.cull = CEL_CULL_BACK,
	});
	w->s_caustic = pm_state(a, &(cel_state_desc){
		.combiner = &rc_caustic, .tex = { caustic, caustic },
		.depth = CEL_DEPTH_LEQUAL_NOWRITE, .cull = CEL_CULL_BACK,
		.blend = CEL_BLEND(NV_BLEND_DST_COLOR, NV_BLEND_ONE),
		.sampler = { { .matrix = true, .min = PM_BILINEAR }, { .matrix = true, .min = PM_BILINEAR } },
	});
	w->s_water = pm_state(a, &(cel_state_desc){
		.combiner = &rc_water, .tex = { refl, ripple }, .depth = CEL_DEPTH_LEQUAL,
		.sampler[1] = { .matrix = true },
		.blend = CEL_BLEND(NV_BLEND_ONE, NV_BLEND_ONE_MINUS_SRC_ALPHA),
	});
}

static void *water_init(struct pm_app *a)
{
	struct water *w = pm_alloc(a, sizeof(*w));

	w->sky = sky_mesh(a);
	w->ridges = ridge_mesh(a);
	w->stars = star_mesh(a);
	build_temple(a, w);
	build_grid(a, w);
	bake_all(a, w);
	return w;
}

/* ================================================================= frame */

static float flicker(float t, uint32_t i)
{
	return 0.88f + 0.12f * sinf(t * 11 + (float)i * 2.1f) * sinf(t * 7.3f + (float)i) +
	       0.10f * pm_noise(t * 5, (float)i * 3.7f, 256, 91);
}

static cel_light fire(const struct water *w, const cel_mat4 *view, uint32_t i)
{
	return pm_point_light(view, vadd(fire_pos[i], v3(0, 0.45f, 0)), vmul(fire_light, w->flick[i]), FIRE_REACH);
}

static void draw_prelit(struct pm_app *a, const struct water *w, const struct prelit *p, const cel_mat4 *view)
{
	const cel_mat4 vp = pm_mul(a->proj, *view);
	uint8_t visible[64];

	if (p->g.nc > sizeof(visible))
		pm_die(a, "too many chunks");
	pm_bind_mesh(a, &p->g, PM_LIT | PM_COLOR);
	for (uint32_t f = 0; f <= NUM_FIRES; f++) {
		uint32_t any = 0;

		for (uint32_t k = 0; k < p->g.nc; k++) {
			visible[k] = p->fire[k] == f && pm_box_visible(&vp, p->g.chunk[k].mid, p->g.chunk[k].half);
			any |= visible[k];
		}
		if (!any)
			continue;
		if (f < NUM_FIRES) {
			const cel_light l = fire(w, view, f);

			pm_lights(a, 1, &l);
		} else {
			pm_lights(a, 0, NULL);
		}
		pm_draw_visible(a, &p->g, visible);
	}
}

static cel_mat4 crystal_matrix(float t)
{
	return pm_mul(pm_trans(crystal_pos.x, crystal_pos.y + 0.10f * sinf(t * 1.3f), crystal_pos.z),
		      pm_rot(t * 0.7f, 0, 1, 0));
}

static void draw_world(struct pm_app *a, struct water *w, const cel_mat4 *view, int mirror)
{
	static const cel_material bronze = {
		.ambient = { 0.6f, 0.4f, 0.25f }, .diffuse = { 0.9f, 0.55f, 0.28f, 1 },
		.specular = { 0.9f, 0.6f, 0.35f }, .shininess = 18,
	};
	static const cel_material gold = {
		.ambient = { 0.9f, 0.7f, 0.35f }, .diffuse = { 1, 0.75f, 0.35f, 1 },
		.specular = { 1, 0.85f, 0.55f }, .shininess = 24,
	};
	static const cel_material gem = {
		.ambient = { 0.5f, 1, 1 }, .diffuse = { 0.35f, 0.7f, 0.8f, 0.62f },
		.specular = { 1, 1, 1 }, .shininess = 30,
	};
	const cel_mat4 to_world = pm_eye_to_world_rot(view);
	cel_light l[4];
	cel_mat4 m;

	cel_matrix(a->cb, CEL_MAT_MV0, view);
	pm_bind(a, w->st[S_SKY][mirror]);
	pm_draw(a, &w->sky, PM_UV0);
	pm_bind(a, w->st[S_STARS][mirror]);
	pm_draw(a, &w->stars, PM_UV0 | PM_COLOR);
	pm_bind(a, w->st[S_MOON][mirror]);
	pm_draw_batch(a, w->moon);
	pm_bind(a, w->st[S_RIDGE][mirror]);
	pm_draw(a, &w->ridges, PM_COLOR);

	/* emission comes from the vertices and has the ambient light in it */
	cel_scene_ambient(a->cb, 0, 0, 0);
	cel_set_material(a->cb, &(cel_material){ .diffuse = { 1, 1, 1, 1 }, .shininess = 1 });
	pm_bind(a, w->st[S_STONE][mirror]);
	draw_prelit(a, w, &w->stone[mirror], view);
	pm_bind(a, w->st[S_MARBLE][mirror]);
	draw_prelit(a, w, &w->marble[mirror], view);

	cel_matrix(a->cb, CEL_MAT_TEX0, &to_world);
	cel_set_material(a->cb, &bronze);
	cel_scene_ambient(a->cb, ambient_light.x, ambient_light.y, ambient_light.z);
	pm_bind(a, w->st[S_BRONZE][mirror]);
	for (uint32_t i = 0; i < 3; i++)
		l[i] = pm_dir_light(view, far_light[i].shines, far_light[i].color);
	for (uint32_t i = 0; i < NUM_FIRES; i++) {	/* every bowl in the light of its own fire */
		uint8_t one[NUM_FIRES] = { 0 };

		one[i] = 1;
		l[3] = fire(w, view, i);
		pm_lights(a, 4, l);
		pm_bind_mesh(a, &w->bronze, PM_NORMAL);
		pm_draw_visible(a, &w->bronze, one);
	}
	l[3] = pm_point_light(view, crystal_pos, crystal_light, CRYSTAL_REACH);
	pm_lights(a, 4, l);
	cel_set_material(a->cb, &gold);
	for (int i = 0; i < 2; i++) {	/* gyroscope rings */
		float s = 1.75f + 0.30f * (float)i;

		m = pm_mul(pm_trans(crystal_pos.x, crystal_pos.y + 0.15f, crystal_pos.z),
			   pm_mul(pm_rot(a->t * (i ? -0.6f : 0.45f), 0.2f, 1, 0),
				  pm_mul(pm_rot(1.15f + 0.6f * (float)i, 1, 0, i ? 0.7f : -0.4f),
					 pm_scale(s, s, s))));
		m = pm_mul(*view, m);
		cel_matrix(a->cb, CEL_MAT_MV0, &m);
		pm_draw(a, &w->ring, PM_NORMAL);
	}
	m = pm_mul(*view, crystal_matrix(a->t));
	cel_matrix(a->cb, CEL_MAT_MV0, &m);
	cel_set_material(a->cb, &gem);
	pm_bind(a, w->st[S_GEM_IN][mirror]);
	pm_draw(a, &w->crystal, PM_NORMAL);
	pm_bind(a, w->st[S_GEM][mirror]);
	pm_draw(a, &w->crystal, PM_NORMAL);
}

/* All sprites of the frame. */
static void build_glows(struct pm_app *a, struct water *w)
{
	struct pm_sprite *s = w->sprite;
	const float t = a->t;
	uint32_t n = 0;

	for (uint32_t i = 0; i < NUM_FIRES; i++) {
		float f = w->flick[i];

		for (uint32_t k = 0; k < FLAMES; k++) {
			float seed = pm_hash((int)i, (int)k, 5);
			float life = fractf(t * (0.9f + 0.5f * seed) + (float)k / FLAMES);
			float spread = 0.26f * (1 - life * 0.75f);
			float ang = seed * 40 + (float)k * 2.4f;
			float sway = 0.09f * life * sinf(t * 6 + (float)k + (float)i * 3);
			vec3 hot = vlerp(v3(1, 0.62f, 0.24f), v3(0.85f, 0.16f, 0.03f), life);

			s[n++] = (struct pm_sprite){
				.pos = vadd(fire_pos[i], v3(cosf(ang) * spread * seed + sway,
							    life * 1.05f * f,
							    sinf(ang) * spread * seed)),
				.size = lerpf(0.30f, 0.07f, life),
				.stretch = lerpf(0.40f, 0.20f, life), .axis = { sway, 1, 0 },
				.color = glow_argb(vmul(hot, 0.62f * smooth(0, 0.12f, life) *
							     (1 - life * life))),
			};
		}
		s[n++] = (struct pm_sprite){
			.pos = vadd(fire_pos[i], v3(0, 0.35f, 0)), .size = 2.3f,
			.color = glow_argb(vmul(v3(0.55f, 0.21f, 0.06f), f)),
		};
	}
	/* crystal: halo, shaft of light into the sky */
	s[n++] = (struct pm_sprite){ .pos = crystal_pos, .size = 4.6f, .color = 0x84126c84 };
	s[n++] = (struct pm_sprite){ .pos = crystal_pos, .size = 2.0f, .color = 0xb82298b8 };
	s[n++] = (struct pm_sprite){
		.pos = vadd(crystal_pos, v3(0, 5.5f, 0)), .size = 0.55f, .stretch = 9,
		.axis = { 0, 1, 0 }, .color = 0x5c0e4a5c,
	};
	for (uint32_t k = 0; k < MOTES; k++) {	/* fireflies */
		float h0 = pm_hash((int)k, 1, 8), h1 = pm_hash((int)k, 2, 8), h2 = pm_hash((int)k, 3, 8);
		float ph = t * (0.3f + 0.4f * h0) + h1 * PM_TAU;
		float tw = 0.35f + 0.65f * powf(0.5f + 0.5f * sinf(t * 2 + h2 * 20), 2);
		vec3 c = k & 1 ? v3(1, 0.72f, 0.3f) : v3(0.35f, 0.95f, 1);

		s[n++] = (struct pm_sprite){
			.pos = v3((h0 - 0.5f) * 13 + 0.4f * sinf(ph), 0.5f + h1 * 3.8f +
				  0.25f * cosf(ph * 1.3f), 7 - h2 * 18),
			.size = 0.055f + 0.03f * h1, .color = glow_argb(vmul(c, tw)),
		};
	}
	w->glow = pm_sprite_batch(a, &a->view, s, n);
	w->flare = pm_sprite_batch(a, &a->view, &(struct pm_sprite){
		.pos = vadd(crystal_pos, v3(0, 0.1f, 0)), .size = 3.0f + 0.15f * sinf(t * 3),
		.angle = 0.1f * sinf(t * 0.4f), .color = 0xec9adcec }, 1);
}

static void draw_glows(struct pm_app *a, struct water *w, const cel_mat4 *view, int mirror)
{
	cel_matrix(a->cb, CEL_MAT_MV0, view);
	pm_bind(a, w->st[S_GLOW][mirror]);
	pm_draw_batch(a, w->glow);
	pm_bind(a, w->st[S_FLARE][mirror]);
	pm_draw_batch(a, w->flare);
}

/* One row of the water mesh, four columns at a time. */
struct water_row {
	_Alignas(16) float h[COLS], s[COLS], t[COLS], q[COLS], col[4][COLS];
};

struct water_frame {
	cel_mat4 vp;
	vec3 sun;
	float half_w, half_h, bend_x, bend_y;
	float ph[NUM_WAVES][2];		/* sine and cosine of the time part of the phases */
};

static void normalize4(__m128 *x, __m128 *y, __m128 *z)
{
	const __m128 k = pm_rsqrt4(_mm_add_ps(_mm_add_ps(_mm_mul_ps(*x, *x), _mm_mul_ps(*y, *y)),
					      _mm_mul_ps(*z, *z)));

	*x = _mm_mul_ps(*x, k);
	*y = _mm_mul_ps(*y, k);
	*z = _mm_mul_ps(*z, k);
}

/* a * x + b */
static __m128 line4(float a, __m128 x, float b)
{
	return _mm_add_ps(_mm_mul_ps(_mm_set1_ps(a), x), _mm_set1_ps(b));
}

static void water_row(const struct pm_app *a, const struct water *w, const struct water_frame *f, int j,
		      int first, int last, struct water_row *out)
{
	const __m128 half = _mm_set1_ps(0.5f), one = _mm_set1_ps(1), zero = _mm_setzero_ps();
	const __m128 scale = _mm_set1_ps(127.5f), bias = _mm_set1_ps(128);
	const float z = w->gz[j], *vp = f->vp.m;
	float rs[NUM_WAVES], rc[NUM_WAVES];

	/* sin(a + b) and cos(a + b), first for z and time, below for x */
	for (int k = 0; k < NUM_WAVES; k++) {
		const float amp = wave[k][3] * w->calm[j], *r = w->row[j][k];

		rs[k] = (r[0] * f->ph[k][1] + r[1] * f->ph[k][0]) * amp;
		rc[k] = (r[1] * f->ph[k][1] - r[0] * f->ph[k][0]) * amp;
	}
	for (int i = first; i <= last; i += 4) {
		const __m128 x = _mm_load_ps(&w->gx[i]);
		__m128 h = zero, gx = zero, gz = zero, ex, ey, ez, hx, hy, hz, q, k;

		for (int n = 0; n < NUM_WAVES; n++) {
			const __m128 s = _mm_load_ps(&w->col[n][0][i]), c = _mm_load_ps(&w->col[n][1][i]);
			const __m128 bs = _mm_set1_ps(rs[n]), bc = _mm_set1_ps(rc[n]);
			const __m128 slope = _mm_sub_ps(_mm_mul_ps(c, bc), _mm_mul_ps(s, bs));

			h = _mm_add_ps(h, _mm_add_ps(_mm_mul_ps(s, bc), _mm_mul_ps(c, bs)));
			gx = _mm_add_ps(gx, _mm_mul_ps(slope, _mm_set1_ps(wave[n][0])));
			gz = _mm_add_ps(gz, _mm_mul_ps(slope, _mm_set1_ps(wave[n][1])));
		}
		_mm_store_ps(&out->h[i], h);

		q = line4(vp[12], x, vp[14] * z + vp[15]);
		k = _mm_mul_ps(_mm_add_ps(line4(vp[0], x, vp[2] * z + vp[3]), q), _mm_set1_ps(f->half_w));
		_mm_store_ps(&out->s[i], _mm_sub_ps(k, _mm_mul_ps(_mm_mul_ps(gx, q), _mm_set1_ps(f->bend_x))));
		k = _mm_mul_ps(_mm_sub_ps(q, line4(vp[4], x, vp[6] * z + vp[7])), _mm_set1_ps(f->half_h));
		_mm_store_ps(&out->t[i], _mm_sub_ps(k, _mm_mul_ps(_mm_mul_ps(gz, q), _mm_set1_ps(f->bend_y))));
		_mm_store_ps(&out->q[i], q);

		/* half vector between eye and sun, tilted with the wave */
		ex = _mm_sub_ps(_mm_set1_ps(a->eye.x), x);
		ey = _mm_set1_ps(a->eye.y);
		ez = _mm_set1_ps(a->eye.z - z);
		normalize4(&ex, &ey, &ez);
		hx = _mm_add_ps(ex, _mm_set1_ps(f->sun.x));
		hy = _mm_add_ps(ey, _mm_set1_ps(f->sun.y));
		hz = _mm_add_ps(ez, _mm_set1_ps(f->sun.z));
		normalize4(&hx, &hy, &hz);
		hx = _mm_sub_ps(hx, gx);
		hz = _mm_sub_ps(hz, gz);
		normalize4(&hx, &hy, &hz);
		_mm_store_ps(&out->col[0][i], _mm_add_ps(_mm_mul_ps(hx, scale), bias));
		_mm_store_ps(&out->col[1][i], _mm_add_ps(_mm_mul_ps(hz, scale), bias));
		_mm_store_ps(&out->col[2][i], _mm_add_ps(_mm_mul_ps(hy, scale), bias));

		/* Fresnel: 0.2 + 0.8 (1 - cos)^3 */
		k = _mm_add_ps(ey, _mm_mul_ps(gz, _mm_set1_ps(0.8f)));
		k = _mm_sub_ps(one, _mm_min_ps(_mm_max_ps(k, zero), one));
		k = _mm_mul_ps(_mm_mul_ps(k, k), _mm_mul_ps(k, _mm_set1_ps(0.8f * 255)));
		_mm_store_ps(&out->col[3][i], _mm_add_ps(k, _mm_add_ps(_mm_set1_ps(0.2f * 255), half)));
	}
}

static void draw_water(struct pm_app *a, struct water *w)
{
	struct water_frame f = {
		.vp = pm_mul(a->proj, a->view), .sun = vnorm(v3(0.055f, 0.13f, -1)),
		.half_w = (float)w->refl_w * 0.5f, .half_h = (float)w->refl_h * 0.5f,
		.bend_x = (float)a->h * 0.55f * (float)w->refl_w / (float)a->w, .bend_y = (float)w->refl_h,
	};
	const uint32_t stride = sizeof(struct water_vtx);
	/* plan view, scrolling */
	const cel_mat4 ripple = { { 0.19f, 0, 0, a->t * 0.012f, 0, 0, 0.19f, a->t * 0.045f,
				    0, 0, 0, 0, 0, 0, 0, 1 } };
	uint8_t visible[TILES_X * TILES_Z];
	struct water_row r;
	struct water_vtx *v;
	uint32_t off;

	for (int k = 0; k < NUM_WAVES; k++) {
		f.ph[k][0] = sinf(wave[k][2] * a->t);
		f.ph[k][1] = cosf(wave[k][2] * a->t);
	}
	for (uint32_t k = 0; k < w->grid.nc; k++)
		visible[k] = pm_box_visible(&f.vp, w->grid.chunk[k].mid, w->grid.chunk[k].half);

	v = pm_stream(a, COLS * (GRID_Z + 1) * stride, &off);
	for (int j = 0; j <= GRID_Z; j++, v += COLS) {
		const int below = j < GRID_Z ? j / TILE_Z : TILES_Z - 1, above = j ? (j - 1) / TILE_Z : 0;
		int first = COLS, last = -1;

		/* Only what the visible tiles on either side of this row use. */
		for (int i = 0; i < TILES_X; i++) {
			if (!visible[below * TILES_X + i] && !visible[above * TILES_X + i])
				continue;
			first = first < i * TILE_X ? first : i * TILE_X;
			last = (i + 1) * TILE_X;
		}
		first &= ~3;
		if (last < 0)
			continue;
		water_row(a, w, &f, j, first, last, &r);
		for (int i = first; i <= last; i++) {
			v[i] = (struct water_vtx){
				.p = { w->gx[i], r.h[i], w->gz[j] },
				.c = (uint32_t)(int)r.col[3][i] << 24 | (uint32_t)(int)r.col[0][i] << 16 |
				     (uint32_t)(int)r.col[1][i] << 8 | (uint32_t)(int)r.col[2][i],
				.refl = { r.s[i], r.t[i], 0, r.q[i] },
			};
		}
	}
	cel_matrix(a->cb, CEL_MAT_MV0, &a->view);
	cel_matrix(a->cb, CEL_MAT_TEX1, &ripple);
	pm_bind(a, w->s_water);
	pm_attrs_off(a);
	pm_attr(a, CEL_ATTR_POS, a->stream, off, stride, CEL_F32x3);
	pm_attr(a, CEL_ATTR_COLOR, a->stream, off + offsetof(struct water_vtx, c), stride, CEL_ARGB8);
	pm_attr(a, CEL_ATTR_TEX0, a->stream, off + offsetof(struct water_vtx, refl), stride, CEL_F32x4);
	pm_attr(a, CEL_ATTR_TEX1, a->stream, off, stride, CEL_F32x3);
	pm_draw_visible(a, &w->grid, visible);
}

/* Texture coordinates from the position: plan view, scaled, sheared, scrolling. */
static cel_mat4 caustic_matrix(float scale, float angle, float du, float dv)
{
	const float c = cosf(angle) * scale, s = sinf(angle) * scale;

	return (cel_mat4){ { c, 0.3f * scale, -s, du, s, 0.45f * scale, c, dv, 0, 0, 0, 0, 0, 0, 0, 1 } };
}

/* v * to / from; round = from - 1 rounds up. */
static int scaled(int v, uint32_t to, uint32_t from, uint32_t round)
{
	return (int)(((uint32_t)v * to + round) / from);
}

static void water_frame(struct pm_app *a, void *priv)
{
	struct water *w = priv;
	const float t = a->t;
	const cel_mat4 flip = pm_scale(1, -1, 1);
	int x0 = (int)a->w, y0 = (int)a->h, x1 = 0, y1 = 0, mx, my, water[4];
	cel_mat4 mirror, ta, tb, vp;

	pm_camera(a, v3(-0.75f + 0.5f * sinf(t * 0.21f), 2.35f + 0.12f * sinf(t * 0.4f), 15.2f),
		  v3(0.12f, 3.05f, -6), 0, 56, 0.3f, 900);
	mirror = pm_mul(a->view, flip);
	a->fog = (cel_fog){ .enable = true, .start = 16, .end = 125, .color = 0xff8c4658 };

	/* the part of the screen that has water in it */
	vp = pm_mul(a->proj, a->view);
	for (uint32_t k = 0; k < w->mask.nc; k++) {
		int c[4];

		if (!pm_box_rect(a, &vp, w->mask.chunk[k].mid, w->mask.chunk[k].half, c))
			continue;
		x0 = c[0] < x0 ? c[0] : x0;
		y0 = c[1] < y0 ? c[1] : y0;
		x1 = c[0] + c[2] > x1 ? c[0] + c[2] : x1;
		y1 = c[1] + c[3] > y1 ? c[1] + c[3] : y1;
	}
	memcpy(water, (int[4]){ x0, y0, x1 - x0, y1 - y0 }, sizeof(water));
	/* the steepest waves reach this far beyond it */
	mx = (int)a->h * 3 / 100 + 2;
	my = (int)a->h * 8 / 100 + 2;
	x0 = scaled(x0 > mx ? x0 - mx : 0, w->refl_w, a->w, 0);
	y0 = scaled(y0 > my ? y0 - my : 0, w->refl_h, a->h, 0);
	x1 = scaled(x1 + mx < (int)a->w ? x1 + mx : (int)a->w, w->refl_w, a->w, a->w - 1);
	y1 = scaled(y1 + my < (int)a->h ? y1 + my : (int)a->h, w->refl_h, a->h, a->h - 1);

	for (uint32_t i = 0; i < NUM_FIRES; i++)
		w->flick[i] = flicker(t, i);
	w->moon = pm_sprite_batch(a, &a->view, &(struct pm_sprite){
		.pos = { -78, 123, -380 }, .size = 26, .color = 0xffffffff }, 1);
	a->active_lights = PM_COUNT(far_light) + 1 + NUM_FIRES;

	pm_pass(a, "mirrored temple", PM_CW | PM_ZR | PM_ZW, 1.5f);
	pm_set_target(a, w->refl_rt);
	pm_scissor(a, x0, y0, x1 - x0, y1 - y0);
	pm_clear(a, CEL_CLEAR_DEPTH | CEL_CLEAR_STENCIL, 0);	/* the sky covers it all */
	draw_world(a, w, &mirror, 1);
	pm_flush(a);	/* that keeps the GPU busy while the sprites are made */
	build_glows(a, w);
	pm_pass(a, "mirrored fire", PM_CW | PM_CR | PM_ZR, 4);
	pm_scissor(a, x0, y0, x1 - x0, y1 - y0);
	draw_glows(a, w, &mirror, 1);

	pm_pass(a, "temple", PM_CW | PM_ZR | PM_ZW, 1.5f);
	pm_set_target(a, a->rt);
	pm_clear(a, CEL_CLEAR_DEPTH | CEL_CLEAR_STENCIL, 0);
	/* above the water every pixel gets drawn, but one can look past the basin */
	pm_scissor(a, water[0], water[1], water[2], water[3]);
	pm_clear(a, CEL_CLEAR_COLOR, 0xff8c4658);
	pm_scissor_off(a);
	draw_world(a, w, &a->view, 0);

	pm_pass(a, "submerged floor", PM_CW | PM_ZR | PM_ZW, 0.7f);
	cel_matrix(a->cb, CEL_MAT_MV0, &a->view);
	pm_bind(a, w->s_floor);
	pm_draw(a, &w->floor, PM_UV0 | PM_COLOR);

	pm_pass(a, "caustics", PM_CW | PM_CR | PM_ZR, 8);
	cel_matrix(a->cb, CEL_MAT_MV0, &a->view);
	ta = caustic_matrix(0.135f, 0.25f, t * 0.021f, t * 0.013f);
	tb = caustic_matrix(0.118f, -0.55f, -t * 0.017f, t * 0.019f);
	cel_matrix(a->cb, CEL_MAT_TEX0, &ta);
	cel_matrix(a->cb, CEL_MAT_TEX1, &tb);
	pm_bind(a, w->s_caustic);
	pm_draw(a, &w->floor, PM_POS0 | PM_POS1);

	pm_pass(a, "water surface", PM_CW | PM_CR | PM_ZR | PM_ZW, 9);
	draw_water(a, w);

	pm_pass(a, "fire and glow", PM_CW | PM_CR | PM_ZR, 4);
	draw_glows(a, w, &a->view, 0);
}

const struct pm_scene pm_scene_water = {
	.title = "CELSIUS WATER TEMPLE",
	.file = "scene1_water_temple",
	.tech = "RENDER-TO-TEXTURE MIRROR + DOT3 GLINT + FRESNEL COMBINERS + CAUSTICS",
	.hero_time = 4,
	.init = water_init,
	.frame = water_frame,
};
