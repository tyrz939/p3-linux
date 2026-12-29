/* SPDX-License-Identifier: MIT */
/*
 * Scene 4: Hyperion Portal Flythrough.
 *
 * A cyber-cathedral nave scrolls past the camera towards a portal. Rose-window
 * light cookies are projected with a 4x4 texture matrix on unit 1. Two get a pass
 * of their own, with the T&L spot of the same projector for N.L and falloff; the
 * one behind the gate shares the pass that lights the stone.
 * The nave is closed, so the polished floor needs no stencil: whatever is below
 * y = 0 can only be seen through it. Everything that glows is layered additive.
 */
#include <string.h>

#include "p3mark.h"

#define BAY		3.5f	/* rib spacing */
#define PERIOD		(2 * BAY)	/* the nave repeats after this distance */
#define NUM_RIBS	10
#define NUM_BAYS	(NUM_RIBS + 2)
#define HALF_W		4.4f
#define WALL_H		4.6f
#define PORTAL_Z	(-20.5f)
#define PORTAL_Y	4.75f
#define PROF_ARC	11
#define PROF_N		(2 * (4 + PROF_ARC))
#define NUM_SHARDS	15
#define RIBBONS		6
#define PER_RIBBON	136
#define NUM_COOKIES	2
#define GATE_FOV	74
#define NUM_POINTS	5

enum portal_state {
	H_STONE, H_WINDOW, H_STRIP, H_GLASS, H_METAL, H_GLOW, H_STAR, H_SWIRL, H_SHAFT, NUM_PORTAL_STATES
};

struct portal {
	struct pm_gmesh vault[2];	/* a chunk per bay; [1]: coarser, for the mirror */
	struct pm_gmesh rib, strip, halo, frame, window, shaft, floor, ring, thin, shard, disc, night;
	const struct pm_state *st[NUM_PORTAL_STATES][2], *stone_gate, *s_floor, *cookie_wall, *cookie_floor;
	cel_buffer *alpha;	/* of the floor, per vertex */
	uint32_t alpha_off;
	float *floor_xz;
	struct mote {
		float bright, dx, dy, flicker[2];	/* cosine and sine of the phase */
	} mote[RIBBONS][PER_RIBBON];
	struct pm_lamp lamp[NUM_POINTS];	/* of this frame */
	cel_mat4 shard_at[NUM_SHARDS];
	struct pm_batch glow, sparks, star;	/* of this frame, for both passes */
};

static const vec3 portal_pos = { 0, PORTAL_Y, PORTAL_Z };
static const vec3 depth_fog = { 0.045f, 0.075f, 0.20f };
static const vec3 cyan = { 0.20f, 0.85f, 1.0f }, magenta = { 1.0f, 0.18f, 0.72f };
static const vec3 gold = { 1.0f, 0.66f, 0.20f }, violet = { 0.48f, 0.25f, 1.0f };

/* ================================================================ textures */

/* Signed distance to a rounded rectangle in texels-of-one units, > 0 inside. */
static float inside_rect(float x, float y, float x0, float y0, float x1, float y1)
{
	return fminf(fminf(x - x0, x1 - x), fminf(y - y0, y1 - y));
}

static cel_texture *panel_texture(struct pm_app *a)
{
	static const float r[][5] = {	/* x0 y0 x1 y1 tone */
		{ 0.02f, 0.02f, 0.62f, 0.30f, 0.95f }, { 0.66f, 0.02f, 0.98f, 0.46f, 0.72f },
		{ 0.02f, 0.34f, 0.28f, 0.80f, 0.70f }, { 0.32f, 0.34f, 0.62f, 0.56f, 1.10f },
		{ 0.32f, 0.60f, 0.62f, 0.80f, 0.82f }, { 0.66f, 0.50f, 0.98f, 0.98f, 1.00f },
		{ 0.02f, 0.84f, 0.62f, 0.98f, 0.88f },
	};
	const uint32_t n = 512;
	struct pm_img img = pm_img_new(n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = ((float)(i % n) + 0.5f) / (float)n, y = ((float)(i / n) + 0.5f) / (float)n;
		float grain = pm_fbm(x * 8, y * 8, 8, 5, 91), streak = pm_noise(x * 24, y * 3, 24, 7);
		vec3 c = v3(0.035f, 0.045f, 0.09f);

		for (uint32_t k = 0; k < PM_COUNT(r); k++) {
			float d = inside_rect(x, y, r[k][0], r[k][1], r[k][2], r[k][3]), light = 1;
			float in = d - 0.030f;

			if (d <= 0)
				continue;
			c = vmul(v3(0.34f, 0.37f, 0.52f), r[k][4] * (0.86f + 0.22f * grain + 0.07f * streak));
			if (d < 0.010f) {	/* bevel: lit from the top left */
				bool lit = x - r[k][0] < 0.010f || y - r[k][1] < 0.010f;

				light = lit ? 1.75f : 0.45f;
			} else if (in > 0 && in < 0.006f) {
				light = 0.42f;	/* inner groove */
			} else if (in > 0.006f && in < 0.010f) {
				light = 1.35f;
			}
			c = vmul(c, light);
			{	/* rivets in the corners */
				float rx = fminf(x - r[k][0], r[k][2] - x) - 0.020f;
				float ry = fminf(y - r[k][1], r[k][3] - y) - 0.020f;
				float q = sqrtf(rx * rx + ry * ry);

				if (q < 0.0065f)
					c = vmul(v3(0.55f, 0.50f, 0.48f), 1.1f - (rx + ry) * 60);
			}
			if (k == 3 && in > 0.02f) {	/* vent slots */
				float s = fractf(y * 40);

				c = vmul(c, s < 0.45f ? 0.30f : 1.12f);
			}
			if (k == 2 && in > 0.024f) {	/* data plate */
				int gx = (int)(x * 64), gy = (int)(y * 64);
				float h = pm_hash(gx, gy, 3);

				if (h > 0.66f && fractf(x * 64) > 0.25f && fractf(y * 64) > 0.35f)
					c = vmul(h > 0.93f ? v3(1, 0.72f, 0.3f) : v3(0.25f, 0.85f, 1),
						 0.35f + 0.9f * (h - 0.66f) * 3);
			}
		}
		/* a gilded conduit across every panel joint */
		if (fabsf(y - 0.32f) < 0.007f && x < 0.62f)
			c = vmul(v3(0.95f, 0.68f, 0.30f), 1.2f - fabsf(y - 0.32f) * 90);
		if (fabsf(x - 0.64f) < 0.007f)
			c = vmul(v3(0.95f, 0.68f, 0.30f), 1.2f - fabsf(x - 0.64f) * 90);
		img.px[i] = argb(c, 1);
	}
	return pm_texture(a, img, PM_TEX_DXT1);
}

/* Obsidian slabs with an inlaid circuit; u = 0 is the middle of the nave. */
static cel_texture *floor_texture(struct pm_app *a)
{
	const uint32_t n = 512;
	struct pm_img img = pm_img_new(n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = ((float)(i % n) + 0.5f) / (float)n, y = ((float)(i / n) + 0.5f) / (float)n;
		float gx = fractf(x * 4), gy = fractf(y * 3), mx = fminf(x, 1 - x);
		float edge = fminf(fminf(gx, 1 - gx) / 4, fminf(gy, 1 - gy) / 3);
		float w = pm_fbm(x * 4, y * 4, 4, 5, 17);
		float vein = powf(satf(1 - fabsf(pm_noise(x * 4 + w * 2, y * 4 - w * 2, 4, 31)) * 6), 3);
		float dx = fabsf(x - 0.5f), dy = fabsf(y - 0.5f), dia = dx + dy;
		bool odd = ((int)(x * 4) + (int)(y * 3)) & 1;
		vec3 c = vmul(odd ? v3(0.13f, 0.12f, 0.24f) : v3(0.07f, 0.07f, 0.15f), 1 + 0.5f * w);

		c = vadd(c, vmul(v3(0.20f, 0.22f, 0.44f), vein * 0.7f));
		if (edge < 0.005f)
			c = v3(0.02f, 0.02f, 0.05f);
		/* gold lozenge, cyan runway */
		if (fabsf(dia - 0.30f) < 0.009f || fabsf(dia - 0.25f) < 0.004f)
			c = v3(0.95f, 0.66f, 0.26f);
		if (dia < 0.075f)
			c = vlerp(v3(0.4f, 0.95f, 1), v3(0.10f, 0.35f, 0.75f), dia / 0.075f);
		c = vadd(c, vmul(v3(0.10f, 0.55f, 0.75f), expf(-mx * 60)));
		if (mx < 0.012f)
			c = v3(0.75f, 1, 1);
		if (fabsf(mx - 0.05f) < 0.004f)
			c = v3(0.90f, 0.62f, 0.25f);
		img.px[i] = argb(c, 1);
	}
	return pm_texture(a, img, PM_TEX_DXT1);
}

/* Lancet window; premultiplied, transparent outside the pointed arch. */
static cel_texture *lancet_texture(struct pm_app *a)
{
	const uint32_t w = 256, h = 512;
	struct pm_img img = pm_img_new(w, h);

	for (uint32_t i = 0; i < w * h; i++) {
		float x = ((float)(i % w) + 0.5f) / (float)w * 2 - 1, ax = fabsf(x);
		float y = 2 - ((float)(i / w) + 0.5f) / (float)h * 4;	/* -2..2, up */
		float d = y < 0.35f ? 0.94f - ax : 1.88f - sqrtf((ax + 0.94f) * (ax + 0.94f) +
								  (y - 0.35f) * (y - 0.35f));
		float f1, f2, lead, rose = sqrtf(x * x + (y - 0.62f) * (y - 0.62f)), ang, cover;
		vec3 c;

		d = fminf(d, y + 1.96f);
		cover = smooth(0, 0.02f, d);
		f1 = pm_worley((x + 1) * 3.5f, (y + 2) * 3.5f, 14, 5, &f2);
		lead = smooth(0.03f, 0.10f, f2 - f1);
		{
			float hue = pm_noise((x + 1) * 1.5f, (y + 2) * 1.3f, 16, 77) * 0.5f + 0.5f;
			float band = satf((y + 2) / 4 + (hue - 0.5f) * 0.5f);

			c = band < 0.5f ? vlerp(v3(1, 0.42f, 0.08f), v3(1, 0.10f, 0.45f), band * 2) :
			    vlerp(v3(0.75f, 0.12f, 0.95f), v3(0.10f, 0.45f, 1), band * 2 - 1);
			c = vmul(c, 0.75f + 0.45f * pm_hash((int)(f1 * 40), (int)(f2 * 23), 9));
		}
		if (rose < 0.62f) {	/* rosette */
			ang = atan2f(y - 0.62f, x);
			if (rose < 0.17f) {
				c = v3(1, 0.95f, 0.70f);
				lead = 1;
			} else {
				float petal = fabsf(sinf(ang * 4)), r = (rose - 0.17f) / 0.45f;

				c = r < 0.5f ? v3(0.15f, 0.85f, 1) : v3(1, 0.72f, 0.12f);
				lead = smooth(0.10f, 0.26f, petal) * smooth(0.03f, 0.10f, fabsf(r - 0.5f));
			}
			lead *= smooth(0.015f, 0.05f, fabsf(rose - 0.17f)) *
				smooth(0.01f, 0.05f, fabsf(rose - 0.62f));
		} else {
			lead *= smooth(0.02f, 0.05f, ax);	/* mullion */
		}
		lead *= smooth(0.05f, 0.09f, d);
		c = vmul(c, (0.10f + 0.95f * lead) * cover);
		img.px[i] = argb(c, cover);
	}
	return pm_texture(a, img, PM_TEX_DXT5);
}

/*
 * What the projectors throw: a rose window, black towards the border. The one behind
 * the gate shines along the nave: how far from the middle of the picture a point of
 * wall or floor sees it says how far away that is, so its light is in the picture, too.
 */
static cel_texture *rose_texture(struct pm_app *a, bool gate)
{
	const float slope = tanf(GATE_FOV * PM_PI / 360);
	const uint32_t n = 256;
	struct pm_img img = pm_img_new(n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = ((float)(i % n) + 0.5f) / (float)n * 2 - 1;
		float y = ((float)(i / n) + 0.5f) / (float)n * 2 - 1;
		float r = sqrtf(x * x + y * y), ang = atan2f(y, x), k;
		vec3 c = v3(0, 0, 0);

		if (r < 0.20f) {
			c = vlerp(v3(1, 1, 0.9f), v3(1, 0.75f, 0.25f), r / 0.20f);
			c = vmul(c, smooth(0.20f, 0.18f, r));
		} else if (r < 0.58f) {	/* twelve petals */
			float half = fractf(ang * 12 / PM_TAU) - 0.5f;
			float reach = 0.42f * sinf(PM_PI * satf((r - 0.20f) / 0.38f));

			k = smooth(reach, reach - 0.07f, fabsf(half));
			c = vmul(((int)floorf(ang * 12 / PM_TAU) & 1) ? cyan : magenta, k);
			c = vlerp(c, vmul(v3(1, 1, 1), k), 0.25f);
		} else if (r < 0.94f) {	/* outer ring of roundels */
			float half = (fractf(ang * 16 / PM_TAU) - 0.5f) * PM_TAU / 16 * 0.76f;
			float q = sqrtf(half * half + (r - 0.76f) * (r - 0.76f));

			k = smooth(0.135f, 0.115f, q);
			c = vmul(((int)floorf(ang * 16 / PM_TAU) & 1) ? gold : violet, k);
			k = smooth(0.020f, 0.008f, fabsf(r - 0.915f));
			c = vadd(c, vmul(v3(0.9f, 0.95f, 1), k));
		}
		if (gate) {
			const float d = HALF_W / (slope * fmaxf(r, 0.05f)), side = slope * r;

			c = vmul(vscale(c, v3(1.7f, 1.9f, 2.1f)),
				 side / sqrtf(1 + side * side) / (1 + d * d / (14 * 14)));
		}
		img.px[i] = glow_argb(vmul(c, smooth(0.975f, 0.93f, r)));
	}
	return pm_texture(a, img, PM_TEX_DXT5);
}

/* Logarithmic spiral arms around a burning core. */
static cel_texture *swirl_texture(struct pm_app *a)
{
	const uint32_t n = 512;
	struct pm_img img = pm_img_new(n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = ((float)(i % n) + 0.5f) / (float)n * 2 - 1;
		float y = ((float)(i / n) + 0.5f) / (float)n * 2 - 1;
		float r = sqrtf(x * x + y * y) + 1e-4f, ang = atan2f(y, x);
		float phase = ang + 2.6f * logf(r);
		float px = cosf(phase) * 2 + 8, py = sinf(phase) * 2 + 8;
		float wisp = pm_fbm(px + r * 3, py - r * 3, 16, 5, 61);
		float arm = powf(0.5f + 0.5f * cosf(3 * phase + wisp * 2.4f), 2.2f);
		float fine = powf(0.5f + 0.5f * cosf(11 * phase - wisp * 5), 4);
		float fall = smooth(1, 0.55f, r);
		vec3 c = r < 0.45f ? vlerp(v3(0.75f, 1, 1), v3(0.10f, 0.65f, 1), r / 0.45f) :
			 vlerp(v3(0.10f, 0.65f, 1), v3(0.80f, 0.10f, 0.85f), smooth(0.45f, 0.9f, r));

		c = vmul(c, fall * (arm * (0.75f + 0.6f * wisp) + fine * 0.35f));
		c = vadd(c, vmul(v3(0.85f, 1, 1), expf(-r * 9)));
		img.px[i] = glow_argb(c);
	}
	return pm_texture(a, img, PM_TEX_DXT5);
}

/* The surroundings as the crystals and the gilding see them. */
static vec3 nave_env(vec3 d, const void *arg)
{
	const float to_portal = acosf(clampf(-d.z, -1, 1));
	vec3 c = vlerp(v3(0.07f, 0.09f, 0.26f), v3(0.24f, 0.24f, 0.62f), satf(d.y * 0.5f + 0.5f));
	float side = satf(fabsf(d.x) * 1.6f - 0.6f), z = d.z / fmaxf(fabsf(d.x), 0.05f);

	(void)arg;
	if (fabsf(d.y) < 0.75f * fabsf(d.x)) {	/* rows of windows */
		float win = smooth(0.22f, 0.30f, fabsf(fractf(z * 1.2f) - 0.5f));

		c = vadd(c, vmul(vlerp(gold, magenta, satf(d.y * 1.2f + 0.5f)), side * win));
	}
	if (d.y > 0.2f)		/* glowing ribs overhead */
		c = vadd(c, vmul(cyan, smooth(0.10f, 0.02f, fabsf(fractf(d.z / d.y * 1.3f) - 0.5f))));
	c = vadd(c, vmul(v3(0.75f, 1, 1), smooth(0.36f, 0.26f, to_portal)));
	/* behind the camera: a warm rose window with cold stars around it */
	c = vadd(c, vmul(v3(1, 0.72f, 0.40f), smooth(0.80f, 0.45f, PM_PI - to_portal)));
	c = vadd(c, vmul(v3(0.55f, 0.35f, 0.85f), smooth(1.35f, 0.7f, PM_PI - to_portal) * 0.6f));
	c = vadd(c, vmul(v3(0.15f, 0.55f, 0.95f), expf(-to_portal * 2.4f)));
	return c;
}

/* ================================================================ geometry */

struct outline { vec3 p[PROF_N], in[PROF_N]; };	/* `in` points into the nave */

/* Pointed arch: two walls, two arcs struck from the opposite springing line. */
static struct outline gothic(float w, float h)
{
	struct outline o;

	for (int i = 0; i < 4 + PROF_ARC; i++) {
		vec3 p, in;

		if (i < 4) {
			p = v3(w, h * (float)i / 4, 0);
			in = v3(-1, 0, 0);
		} else {
			float a = PM_PI / 3 * (float)(i - 4) / (PROF_ARC - 1);

			p = v3(-w + 2 * w * cosf(a), h + 2 * w * sinf(a), 0);
			in = v3(-cosf(a), -sinf(a), 0);
		}
		o.p[i] = p;
		o.in[i] = in;
		o.p[PROF_N - 1 - i] = v3(-p.x, p.y, 0);
		o.in[PROF_N - 1 - i] = v3(-in.x, in.y, 0);
	}
	return o;
}

/* Sweep the segment (d0, z0)-(d1, z1), d = distance into the nave, along the arch. */
static void sweep(struct pm_mesh *m, const struct outline *o, float d0, float z0, float d1, float z1,
		  float t0, float t1, float urep)
{
	const float len = sqrtf((d1 - d0) * (d1 - d0) + (z1 - z0) * (z1 - z0));
	const float nd = (z1 - z0) / len, nz = -(d1 - d0) / len;
	const uint32_t base = m->nv;
	float u = 0;

	for (int i = 0; i < PROF_N; i++) {
		vec3 n = v3(o->in[i].x * nd, o->in[i].y * nd, nz);

		if (i)
			u += vlen(vsub(o->p[i], o->p[i - 1]));
		for (int k = 0; k < 2; k++) {
			vec3 p = vmad(o->p[i], o->in[i], k ? d1 : d0);

			/* the two arcs meet in a mitre at the apex */
			if (i == PROF_N / 2 - 1 || i == PROF_N / 2)
				p = v3(0, o->p[i].y - (k ? d1 : d0) * 1.1547f, 0);
			else
				p.x = i < PROF_N / 2 ? fmaxf(p.x, 0) : fminf(p.x, 0);
			p.z = k ? z1 : z0;
			pm_vert(m, p, n, u * urep, k ? t1 : t0);
		}
	}
	pm_grid_facing(m, base, 1, 1, 2, PROF_N - 1);
}

static void build_nave(struct pm_app *a, struct portal *c)
{
	const struct outline o = gothic(HALF_W, WALL_H), lancet = gothic(1.12f, 1.75f);
	struct pm_mesh m;

	for (int coarse = 0; coarse < 2; coarse++) {
		pm_mesh_init(&m, 0, 1);
		for (int b = 0; b < NUM_BAYS; b++) {	/* the light is per vertex: finer up close */
			const float z0 = PERIOD - BAY * (float)b;
			const int rows = coarse || a->lowres || b > 8 ? 2 : b > 5 ? 4 : 6;

			for (int k = 0; k < rows; k++) {
				const float za = z0 - BAY * (float)k / (float)rows;
				const float zb = z0 - BAY * (float)(k + 1) / (float)rows;

				sweep(&m, &o, 0, zb, 0, za, -zb / BAY, -za / BAY, 1 / 3.45f);
			}
			pm_end_chunk(&m);
		}
		c->vault[coarse] = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	}

	pm_mesh_init(&m, 0, 1);
	/* without the two faces that look away from the camera wherever a rib is in view */
	sweep(&m, &o, 0.56f, -0.22f, 0.56f, 0.22f, 0.34f, 0.66f, 0.5f);
	sweep(&m, &o, 0.56f, 0.22f, 0.32f, 0.46f, 0.66f, 0.82f, 0.5f);
	sweep(&m, &o, 0.32f, 0.46f, 0, 0.46f, 0.82f, 1, 0.5f);
	c->rib = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	/* the light tube, bevelled so that it shows towards the camera */
	pm_mesh_init(&m, 0, 1);
	sweep(&m, &o, 0.50f, 0.32f, 0.38f, 0.45f, 0, 1, 0);
	c->strip = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	pm_mesh_init(&m, 0, 1);
	sweep(&m, &o, 0.82f, 0.47f, 0.06f, 0.47f, 0, 1, 0);
	for (uint32_t i = 0; i < m.nv; i++)
		m.v[i].t[0] = 0.5f;
	c->halo = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	/* windows in both walls of one bay, with a moulded surround */
	for (int part = 0; part < 2; part++) {
		pm_mesh_init(&m, 0, 1);
		for (int s = -1; s <= 1; s += 2) {
			m.m = pm_mul(pm_trans((float)s * (HALF_W - 0.03f), 1.15f, -BAY / 2),
				     pm_rot((float)-s * PM_PI / 2, 0, 1, 0));
			if (part) {
				pm_patch_uv(&m, v3(-1.12f, 0, 0), v3(2.24f, 0, 0), v3(0, 3.72f, 0),
					    1, 1, 0, 0.98f, 1, 0.03f);
			} else {
				sweep(&m, &lancet, -0.14f, 0, -0.14f, 0.12f, 0, 0.2f, 0.5f);
				sweep(&m, &lancet, 0.05f, 0.12f, -0.14f, 0.12f, 0.2f, 0.5f, 0.5f);
				sweep(&m, &lancet, 0.05f, 0, 0.05f, 0.12f, 0.5f, 0.7f, 0.5f);
			}
		}
		if (part)
			c->window = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
		else
			c->frame = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	}

	/* slices of stained light that fall from the windows */
	pm_mesh_init(&m, 0, 1);
	for (int s = -1; s <= 1; s += 2) {
		for (int k = 0; k < 2; k++) {
			float x = (float)s * (HALF_W - 0.05f), z = -BAY / 2 + ((float)k - 0.5f) * 0.84f;
			static const vec3 tint[2] = { { 1, 0.34f, 0.34f }, { 0.42f, 0.40f, 1 } };
			uint32_t b = m.nv;

			for (int j = 0; j < 4; j++) {
				bool far = j == 1 || j == 2, top = j >= 2;

				m.color = glow_argb(vmul(tint[k], far ? 0 : 0.50f));
				pm_vert(&m, v3(x - (far ? (float)s * 4.6f : 0),
					       (top ? 4.5f : 1.5f) - (far ? 3.6f : 0), z),
					v3(0, 0, 1), 0.5f, top ? 0.10f : 0.90f);
			}
			pm_strip(&m, (const uint32_t[]){ b + 1, b + 2, b, b + 3 }, 4, false);
		}
	}
	c->shaft = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
}

static void bake_pair(struct pm_app *a, struct portal *c, enum portal_state id, cel_state_desc d)
{
	c->st[id][0] = pm_state(a, &d);
	if (d.cull)
		d.cull = d.cull == CEL_CULL_BACK ? CEL_CULL_FRONT : CEL_CULL_BACK;
	c->st[id][1] = pm_state(a, &d);
}

/* (tex0 + const0) * light * cookie * 2, fades to black in the fog; alpha = cookie */
static const cel_rc_desc rc_cookie = {
	.num_stages = 2,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_PRIMARY, .c = CEL_RC_CONST0, .d = CEL_RC_PRIMARY,
			 .out_sum = CEL_RC_SPARE0, .scale = CEL_RC_SCALE_2 },
	},
	.stage[1] = {
		.rgb = { .a = CEL_RC_SPARE0, .b = CEL_RC_TEX1, .out_ab = CEL_RC_SPARE0 },
	},
	.a = CEL_RC_FOG | CEL_RC_ALPHA, .b = CEL_RC_SPARE0, .g = CEL_RC_TEX1 | CEL_RC_ALPHA,
	.color0 = 0xff303038,
};

/* tex0 * primary * const0, fades to black in the fog */
static const cel_rc_desc rc_shaft = {
	.num_stages = 1,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_PRIMARY, .out_ab = CEL_RC_SPARE0 },
		.alpha = { .a = CEL_RC_TEX0 | CEL_RC_ALPHA, .b = CEL_RC_PRIMARY | CEL_RC_ALPHA, .out_ab = CEL_RC_SPARE0 },
	},
	.a = CEL_RC_FOG | CEL_RC_ALPHA, .b = CEL_RC_E_TIMES_F, .e = CEL_RC_SPARE0, .f = CEL_RC_CONST0,
	.g = CEL_RC_SPARE0 | CEL_RC_ALPHA,
};

/* pm_rc_lit2x_fog + 2 * (tex0 + const0) * tex1: lit stone in the light of the gate */
static const cel_rc_desc rc_stone_gate = {
	.num_stages = 2,
	.stage[0].rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_PRIMARY, .c = CEL_RC_TEX0, .d = CEL_RC_TEX1,
			  .out_sum = CEL_RC_SPARE0, .scale = CEL_RC_SCALE_2 },
	.stage[1].rgb = { .a = CEL_RC_SPARE0, .b = CEL_RC_ONE, .c = CEL_RC_TEX1, .d = CEL_RC_CONST0,
			  .out_sum = CEL_RC_SPARE0 },
	.a = CEL_RC_FOG | CEL_RC_ALPHA, .b = CEL_RC_SPARE0, .c = CEL_RC_FOG,
	.d = CEL_RC_E_TIMES_F, .e = CEL_RC_FOG | CEL_RC_ALPHA, .f = CEL_RC_SECONDARY,
	.g = CEL_RC_ONE,
	.color0 = 0xff606070,
};

/* The same for the floor, premultiplied: its opacity must not dim the projection. */
static const cel_rc_desc rc_floor_gate = {
	.num_stages = 2,
	.stage[0].rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_PRIMARY, .c = CEL_RC_TEX0, .d = CEL_RC_TEX1,
			  .out_ab = CEL_RC_SPARE0, .out_cd = CEL_RC_SPARE1, .scale = CEL_RC_SCALE_2 },
	.stage[1].rgb = { .a = CEL_RC_SPARE0, .b = CEL_RC_PRIMARY | CEL_RC_ALPHA,
			  .c = CEL_RC_TEX1, .d = CEL_RC_CONST0, .out_sum = CEL_RC_SPARE0 },
	.a = CEL_RC_FOG | CEL_RC_ALPHA, .b = CEL_RC_SPARE0, .c = CEL_RC_E_TIMES_F, .d = CEL_RC_SPARE1,
	.e = CEL_RC_FOG, .f = CEL_RC_PRIMARY | CEL_RC_ALPHA, .g = CEL_RC_PRIMARY | CEL_RC_ALPHA,
	.color0 = 0xff606070,
};

static void *portal_init(struct pm_app *a)
{
	struct portal *c = pm_alloc(a, sizeof(*c));
	cel_texture *env = pm_cube(a, a->lowres ? 64 : 256, nave_env, NULL, PM_TEX_DXT1);
	cel_texture *panels = panel_texture(a), *tiles = floor_texture(a), *rose = rose_texture(a, false);
	cel_texture *gate = rose_texture(a, true);
	const cel_sampler beam = { .wrap_s = CEL_WRAP_CLAMP, .wrap_t = CEL_WRAP_CLAMP, .min = PM_BILINEAR,
				   .matrix = true };
	cel_state_desc d;
	struct pm_mesh m;

	build_nave(a, c);
	pm_mesh_init(&m, 0, 1);
	for (int b = 0; b < NUM_BAYS; b++) {
		pm_patch_uv(&m, v3(-HALF_W, 0, PERIOD - BAY * (float)b), v3(2 * HALF_W, 0, 0), v3(0, 0, -BAY),
			    16, b > 6 ? 3 : 6, -1, (float)b, 1, (float)(b + 1));
		pm_end_chunk(&m);
	}
	c->floor_xz = pm_alloc(a, (m.nv + 3) * 2 * sizeof(float));	/* the upload rounds up */
	for (uint32_t i = 0; i < m.nv; i++) {
		c->floor_xz[i * 2] = m.v[i].p[0];
		c->floor_xz[i * 2 + 1] = m.v[i].p[2];
	}
	c->alpha = pm_buffer(a, PM_FLOOR_ALPHA_SIZE(m.nv), CEL_BUF_VRAM_LOW);
	c->floor = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	pm_mesh_init(&m, 0, 1);
	pm_torus(&m, 3.92f, 0.30f, 64, 10);
	for (int i = 0; i < 12; i++) {	/* clamps around the gate */
		m.m = pm_mul(pm_rot(PM_TAU * (float)i / 12, 0, 0, 1), pm_trans(3.92f, 0, 0));
		pm_box(&m, v3(0, 0, 0), v3(0.40f, 0.16f, 0.42f));
	}
	c->ring = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	pm_mesh_init(&m, 0, 1);
	pm_torus(&m, 3.52f, 0.075f, 64, 6);
	c->thin = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	pm_mesh_init(&m, 0, 1);
	m.list = true;	/* facets share no vertices */
	pm_gem(&m, 0.34f, 0.85f, 0.70f, 0.22f, 6);
	c->shard = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	pm_mesh_init(&m, 0, 1);
	pm_patch_uv(&m, v3(-1, -1, 0), v3(2, 0, 0), v3(0, 2, 0), 1, 1, 0, 1, 1, 0);
	c->disc = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	pm_mesh_init(&m, 0, 1);
	for (int i = 0; i < 48; i++) {
		float ang = PM_TAU * (float)i / 48;

		pm_vert(&m, v3(cosf(ang), sinf(ang), 0), v3(0, 0, 1), 0, 0);
	}
	{	/* a strip that zigzags across the disc */
		uint32_t zigzag[48];

		for (uint32_t i = 0; i < 48; i++)
			zigzag[i] = i & 1 ? (i + 1) / 2 : (48 - i / 2) % 48;
		pm_strip(&m, zigzag, 48, false);
	}
	c->night = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	d = (cel_state_desc){
		.combiner = &pm_rc_lit2x_fog, .tex = { panels }, .depth = CEL_DEPTH_LEQUAL,
		.cull = CEL_CULL_BACK, .lighting = true, .secondary_color = true, .local_viewer = true,
	};
	bake_pair(a, c, H_STONE, d);
	d.combiner = &rc_stone_gate;
	d.tex[1] = gate;
	d.sampler[1] = beam;
	c->stone_gate = pm_state(a, &d);
	bake_pair(a, c, H_WINDOW, (cel_state_desc){
		.combiner = &cel_rc_preset_modulate, .tex = { lancet_texture(a) },
		.depth = CEL_DEPTH_LEQUAL,
		.sampler[0] = { .wrap_s = CEL_WRAP_CLAMP, .wrap_t = CEL_WRAP_CLAMP },
		.blend = CEL_BLEND(NV_BLEND_ONE, NV_BLEND_ONE_MINUS_SRC_ALPHA) });
	bake_pair(a, c, H_STRIP, (cel_state_desc){ .depth = CEL_DEPTH_LEQUAL });
	d = (cel_state_desc){
		.combiner = &pm_rc_metal, .tex = { env }, .depth = CEL_DEPTH_LEQUAL,
		.sampler[0] = { .texgen = CEL_TEXGEN_REFLECTION_MAP, .min = PM_BILINEAR }, .cull = CEL_CULL_BACK,
		.lighting = true, .normalize = true, .secondary_color = true, .local_viewer = true,
	};
	bake_pair(a, c, H_METAL, d);
	d.blend = CEL_BLEND(NV_BLEND_ONE, NV_BLEND_SRC_ALPHA);
	bake_pair(a, c, H_GLASS, d);
	d = (cel_state_desc){
		.combiner = &pm_rc_add_fog, .tex = { a->glow }, .blend = CEL_BLEND_ADD,
		.depth = CEL_DEPTH_LEQUAL_NOWRITE, PM_GLOW_TEST,
	};
	bake_pair(a, c, H_GLOW, d);
	d.combiner = &rc_shaft;
	bake_pair(a, c, H_SHAFT, d);
	d.combiner = &cel_rc_preset_modulate;
	d.tex[0] = a->star;
	bake_pair(a, c, H_STAR, d);
	d.tex[0] = swirl_texture(a);
	bake_pair(a, c, H_SWIRL, d);

	c->s_floor = pm_state(a, &(cel_state_desc){
		.combiner = &rc_floor_gate, .tex = { tiles, gate }, .sampler[1] = beam, .depth = CEL_DEPTH_LEQUAL,
		.cull = CEL_CULL_BACK, .blend = CEL_BLEND(NV_BLEND_ONE, NV_BLEND_ONE_MINUS_SRC_ALPHA), .lighting = true,
		.color_material = CEL_CM_AMBIENT | CEL_CM_DIFFUSE });
	d = (cel_state_desc){
		.combiner = &rc_cookie, .tex = { panels, rose }, .depth = CEL_DEPTH_EQUAL_NOWRITE,
		.sampler = { { .min = PM_BILINEAR }, beam },
		.cull = CEL_CULL_BACK, .blend = CEL_BLEND_ADD, .lighting = true, PM_GLOW_TEST,
	};
	c->cookie_wall = pm_state(a, &d);
	d.tex[0] = tiles;
	c->cookie_floor = pm_state(a, &d);

	for (int k = 0; k < RIBBONS; k++) {
		for (int i = 0; i < PER_RIBBON; i++) {
			const float bright = pm_hash(i, k, 12);

			c->mote[k][i].bright = bright;
			c->mote[k][i].flicker[0] = cosf(bright * 40);
			c->mote[k][i].flicker[1] = sinf(bright * 40);
			c->mote[k][i].dx = pm_hash(i, k, 13) - 0.5f;
			c->mote[k][i].dy = pm_hash(i, k, 14) - 0.5f;
		}
	}
	return c;
}

/* =================================================================== frame */

static struct pm_lamp lamp(int i, float t)
{
	static const struct { float x, y, z, reach; } at[NUM_POINTS] = {
		{ 0, PORTAL_Y, PORTAL_Z + 3.2f, 11 }, { -2.9f, 2.0f, -2.2f, 4.2f },
		{ 2.9f, 2.6f, -6.0f, 4.2f }, { -2.7f, 3.4f, -10.5f, 4.2f }, { 2.4f, 5.6f, -13.5f, 4.6f },
	};
	const vec3 color[NUM_POINTS] = {
		{ 0.55f, 1.25f, 1.6f }, vmul(gold, 1.25f), vmul(magenta, 1.25f), vmul(cyan, 1.0f), vmul(violet, 1.5f),
	};
	float w = i ? 0.35f : 0, k = (float)i;

	return (struct pm_lamp){
		.pos = v3(at[i].x + w * sinf(t * 0.8f + k * 2), at[i].y + w * sinf(t * 1.1f + k),
			  at[i].z + 2 * w * cosf(t * 0.6f + k)),
		.color = color[i], .reach = at[i].reach,
	};
}

static vec3 rib_color(int i, float t, float scroll)
{
	/* pulses run towards the gate; tied to the place, not the index, so the wrap is invisible */
	float wave = 0.5f + 0.5f * sinf((float)i * 1.05f - scroll * 1.05f / BAY - t * 3.0f);
	vec3 c = i & 1 ? vlerp(magenta, gold, 0.15f) : cyan;

	return vmul(vlerp(c, v3(1, 1, 1), 0.25f * wave), 0.72f + 0.28f * wave);
}

static void metal(struct pm_app *a, vec3 tint, float base, float alpha)
{
	const vec3 d = vmul(tint, 0.6f), s = vlerp(tint, v3(1, 1, 1), 0.6f);

	cel_set_material(a->cb, &(cel_material){
		.ambient = { tint.x, tint.y, tint.z }, .diffuse = { d.x, d.y, d.z, 1 },
		.specular = { s.x, s.y, s.z }, .shininess = 26 });
	pm_combiner_colors(a, argb(vmul(tint, base), alpha), 0);
}

static cel_mat4 shard_matrix(int i, float t)
{
	float k = (float)i, side = i & 1 ? 1 : -1;
	/* drift slowly towards the gate, against the scrolling nave */
	float z = 0.8f - fractf(k / NUM_SHARDS + t * 0.012f) * 17.5f;
	float r = 1.75f + 1.35f * pm_hash(i, 1, 40), s = 0.65f + 0.75f * pm_hash(i, 2, 40);
	float y = 1.7f + 3.6f * pm_hash(i, 3, 40) + 0.16f * sinf(t * 1.1f + k);

	return pm_mul(pm_trans(side * r, y, z),
		      pm_mul(pm_rot(0.5f * sinf(k * 1.7f), 0, 0, 1),
			     pm_mul(pm_rot(t * (0.5f + 0.1f * (float)(i % 4)) + k, 0, 1, 0), pm_scale(s, s, s))));
}

static vec3 shard_tint(int i)
{
	static const vec3 tint[4] = {
		{ 0.45f, 0.95f, 1 }, { 1, 0.45f, 0.85f }, { 1, 0.80f, 0.42f }, { 0.68f, 0.55f, 1 },
	};

	return tint[i & 3];
}

/* The lamps that reach a slice of the nave, after the first `fixed` lights of l. */
static void light_slice(struct pm_app *a, const struct portal *c, const cel_mat4 *view, cel_light *l,
			uint32_t fixed, uint32_t max, float z, float half)
{
	pm_lights_near(a, view, l, fixed, c->lamp, NUM_POINTS, max, v3(0, 4, z), v3(HALF_W, 4, half));
}

/* A rose-window projector. */
struct cookie { vec3 from, to, color; float fov, spin, reach; };

/* From the coordinates of the nave to the clip space of the projector and, in tex, to its picture. */
static cel_mat4 project(const struct cookie *k, const cel_mat4 *nave, cel_mat4 *tex)
{
	const float from[3] = { k->from.x, k->from.y, k->from.z }, to[3] = { k->to.x, k->to.y, k->to.z };
	const vec3 axis = vnorm(vsub(k->to, k->from));
	const float up[3] = { 0, fabsf(axis.y) > 0.9f ? 0 : 1, fabsf(axis.y) > 0.9f ? -1 : 0 };
	cel_mat4 look, proj, clip;

	cel_mat4_look_at(&look, from, to, up);
	cel_mat4_perspective(&proj, k->fov * PM_PI / 180, 1, 0.5f, 60);
	clip = pm_mul(proj, pm_mul(look, *nave));
	/* pm_trans works on q because it sits left of the projection */
	*tex = pm_mul(pm_mul(pm_trans(0.5f, 0.5f, 0), pm_scale(0.5f, -0.5f, 1)), pm_mul(pm_rot(k->spin, 0, 0, 1), clip));
	return clip;
}

static void draw_solid(struct pm_app *a, struct portal *c, const cel_mat4 *view, const cel_mat4 *nave, int mirror)
{
	const uint32_t lamps = mirror ? 2 : 3;
	const cel_mat4 vp = pm_mul(a->proj, *view);
	const struct pm_gmesh *vault = &c->vault[mirror];
	const float scroll = nave->m[11];
	const cel_mat4 to_world = pm_eye_to_world_rot(view), vn = pm_mul(*view, *nave);
	const float t = a->t;
	cel_light l[8];
	cel_mat4 m;

	l[0] = pm_dir_light(view, v3(0.25f, -0.55f, -0.8f), v3(0.15f, 0.16f, 0.27f));
	cel_scene_ambient(a->cb, 0.17f, 0.17f, 0.32f);

	pm_bind(a, c->st[H_STONE][mirror]);
	cel_set_material(a->cb, &(cel_material){ .ambient = { 1, 1, 1 }, .diffuse = { 0.9f, 0.9f, 0.9f, 1 },
						 .specular = { 0.35f, 0.35f, 0.4f }, .shininess = 14 });
	cel_matrix(a->cb, CEL_MAT_MV0, &vn);
	for (uint32_t k = 0; k < vault->nc; k++) {
		const vec3 mid = vadd(vault->chunk[k].mid, v3(0, 0, scroll));

		if (!pm_box_visible(&vp, mid, vault->chunk[k].half))
			continue;
		/* what is behind the gate would get the picture upside down */
		if (!mirror && mid.z > PORTAL_Z) {
			pm_bind(a, c->stone_gate);
			pm_bind_mesh(a, vault, PM_LIT | PM_POS1);
		} else {
			pm_bind(a, c->st[H_STONE][mirror]);
			pm_bind_mesh(a, vault, PM_LIT);
		}
		light_slice(a, c, view, l, 1, lamps, mid.z, BAY / 2);
		pm_draw_chunk(a, vault, k);
	}
	pm_bind(a, c->st[H_STONE][mirror]);
	for (int i = -1; i < NUM_RIBS && !mirror; i++) {
		const float z = scroll - BAY * (float)i;

		if (z > a->eye.z + BAY)
			continue;	/* behind the camera */
		light_slice(a, c, view, l, 1, lamps, z - BAY / 2, 1.2f);
		m = pm_mul(vn, pm_trans(0, 0, -BAY * (float)i));
		cel_matrix(a->cb, CEL_MAT_MV0, &m);
		pm_draw(a, &c->frame, PM_LIT);
	}
	cel_matrix(a->cb, CEL_MAT_TEX0, &to_world);
	pm_bind(a, c->st[H_METAL][mirror]);
	metal(a, v3(0.62f, 0.52f, 0.62f), 0.42f, 1);
	for (int i = 0; i < NUM_RIBS + 1; i++) {
		const float z = scroll + BAY - BAY * (float)i;

		if (z > a->eye.z + 0.5f)
			continue;
		light_slice(a, c, view, l, 1, lamps, z, 0.46f);
		m = pm_mul(vn, pm_trans(0, 0, BAY - BAY * (float)i));
		cel_matrix(a->cb, CEL_MAT_MV0, &m);
		pm_draw(a, &c->rib, PM_NORMAL);
	}
	light_slice(a, c, view, l, 1, lamps, PORTAL_Z, 0.4f);
	metal(a, v3(1, 0.74f, 0.36f), 0.8f, 1);
	m = pm_mul(*view, pm_mul(pm_trans(0, PORTAL_Y, PORTAL_Z), pm_rot(t * 0.25f, 0, 0, 1)));
	cel_matrix(a->cb, CEL_MAT_MV0, &m);
	pm_draw(a, &c->ring, PM_NORMAL);

	/* light tubes */
	pm_bind(a, c->st[H_STRIP][mirror]);
	for (int i = 0; i < NUM_RIBS + 1; i++) {
		m = pm_mul(vn, pm_trans(0, 0, BAY - BAY * (float)i));
		cel_matrix(a->cb, CEL_MAT_MV0, &m);
		pm_color(a, vlerp(rib_color(i, t, nave->m[11]), v3(1, 1, 1), 0.45f));
		pm_draw(a, &c->strip, PM_POS);
	}
	/* the far end, lost in the haze: with it the nave needs no colour clear */
	m = pm_mul(vn, pm_mul(pm_trans(0, 6, -BAY * NUM_RIBS), pm_scale(HALF_W + 0.1f, 6.5f, 1)));
	cel_matrix(a->cb, CEL_MAT_MV0, &m);
	pm_color(a, depth_fog);
	pm_draw(a, &c->disc, PM_POS);
	/* nothing of the nave shows through the gate */
	m = pm_mul(*view, pm_mul(pm_trans(0, PORTAL_Y, PORTAL_Z - 0.7f), pm_scale(3.95f, 3.95f, 1)));
	cel_matrix(a->cb, CEL_MAT_MV0, &m);
	pm_color(a, v3(0.035f, 0.03f, 0.13f));
	pm_draw(a, &c->night, PM_POS);
	m = pm_mul(*view, pm_trans(0, PORTAL_Y, PORTAL_Z + 0.1f));
	cel_matrix(a->cb, CEL_MAT_MV0, &m);
	pm_color(a, v3(0.8f, 1, 1));
	pm_draw(a, &c->thin, PM_POS);

	pm_bind(a, c->st[H_WINDOW][mirror]);
	for (int i = -1; i < NUM_RIBS; i++) {
		float breathe = 0.93f + 0.07f * sinf(t * 1.3f + (float)(i & 1) * 2);

		if (scroll - BAY * (float)i > a->eye.z + BAY)
			continue;	/* behind the camera */
		m = pm_mul(vn, pm_trans(0, 0, -BAY * (float)i));
		cel_matrix(a->cb, CEL_MAT_MV0, &m);
		pm_color(a, v3(breathe, breathe, breathe));
		pm_draw(a, &c->window, PM_UV0);
	}
}

static void draw_shards(struct pm_app *a, struct portal *c, const cel_mat4 *view, int mirror)
{
	const cel_mat4 to_world = pm_eye_to_world_rot(view);

	cel_matrix(a->cb, CEL_MAT_TEX0, &to_world);
	pm_bind(a, c->st[H_GLASS][mirror]);
	for (int i = 0; i < NUM_SHARDS; i++) {
		const cel_mat4 at = c->shard_at[i], m = pm_mul(*view, at);
		cel_light l[8];

		pm_lights_near(a, view, l, 0, c->lamp, NUM_POINTS, 2, v3(at.m[3], at.m[7], at.m[11]), v3(0, 0, 0));
		cel_matrix(a->cb, CEL_MAT_MV0, &m);
		metal(a, shard_tint(i), 1, 0.30f);	/* 30 % of the background shines through */
		pm_draw(a, &c->shard, PM_NORMAL);
	}
}

static void draw_swirl(struct pm_app *a, struct portal *c, const cel_mat4 *view, float z, float size,
		       float angle, vec3 color)
{
	cel_mat4 m = pm_mul(*view, pm_mul(pm_trans(0, PORTAL_Y, PORTAL_Z + z),
					  pm_mul(pm_rot(angle, 0, 0, 1), pm_scale(size, size, 1))));

	cel_matrix(a->cb, CEL_MAT_MV0, &m);
	pm_color(a, color);
	pm_draw(a, &c->disc, PM_UV0);
}

/* Where the particles are along a ribbon, and what does not depend on which ribbon it is. */
struct ribbon_step {
	float u, radius, y, z;
	float turn[2], ripple[2];	/* cosine and sine of the phases, without the ribbon's own */
	float life, cool;
};

/* Particles spiral down the nave and tighten into the eye of the gate. */
static void ribbon_steps(struct ribbon_step *p, float t)
{
	for (int i = 0; i < PER_RIBBON; i++, p++) {
		const float u = fractf((float)i / PER_RIBBON + t * 0.045f);
		const float turn = u * 8.5f + t * 0.35f, ripple = u * 21 + t;

		*p = (struct ribbon_step){
			.u = u, .radius = lerpf(2.75f, 0.25f, powf(u, 1.35f)),
			.y = lerpf(3.35f, PORTAL_Y, u), .z = lerpf(2.6f, PORTAL_Z + 0.4f, u),
			.turn = { cosf(turn), sinf(turn) }, .ripple = { cosf(ripple), sinf(ripple) },
			.life = smooth(0, 0.10f, u), .cool = smooth(0.45f, 0.95f, u),
		};
	}
}

/* The points of ribbon r, whose phases follow from cos(a + b) and sin(a + b). */
static void ribbon_path(vec3 *out, const struct ribbon_step *p, int r)
{
	const float a = PM_TAU * (float)r / RIBBONS, ca = cosf(a), sa = sinf(a);
	const float b = (float)r * 2, cb = cosf(b), sb = sinf(b);

	for (int i = 0; i < PER_RIBBON; i++, p++) {
		const float rad = p->radius * (1 + 0.10f * (p->ripple[1] * cb + p->ripple[0] * sb));

		out[i] = v3((p->turn[0] * ca - p->turn[1] * sa) * rad * 1.12f,
			    p->y + (p->turn[1] * ca + p->turn[0] * sa) * rad, p->z);
	}
}

/* All sprites of the frame. */
static void build_glow(struct pm_app *a, struct portal *c)
{
	static struct pm_sprite spark[RIBBONS * PER_RIBBON], s[RIBBONS * PER_RIBBON + NUM_POINTS * 2 + NUM_SHARDS];
	const float t = a->t, st = sinf(t * 9), ct = cosf(t * 9);
	struct ribbon_step step[PER_RIBBON];
	uint32_t n = 0, k = 0;

	ribbon_steps(step, t);
	for (int r = 0; r < RIBBONS; r++) {
		const vec3 near = r & 1 ? gold : r % 3 == 1 ? magenta : v3(1, 0.42f, 0.25f);
		vec3 path[PER_RIBBON];

		ribbon_path(path, step, r);
		for (int i = 0; i < PER_RIBBON; i++) {
			const int next = (i + 1) % PER_RIBBON, prev = (i + PER_RIBBON - 1) % PER_RIBBON;
			const struct mote *m = &c->mote[r][i];
			const float u = step[i].u, h = m->bright, life = step[i].life;
			const float off = 0.75f * (1 - 0.6f * u);
			const vec3 p = path[i], col = vlerp(near, v3(0.45f, 0.95f, 1), step[i].cool);

			/* the ribbon itself: stretched dashes that overlap into a streamer */
			if (!(i & 1))
				s[n++] = (struct pm_sprite){
					.pos = p, .size = 0.10f + 0.07f * h, .stretch = 0.55f,
					/* the last one before the wrap has no successor */
					.axis = vnorm(step[next].u > u ? vsub(path[next], p) : vsub(p, path[prev])),
					.color = glow_argb(vmul(col, life * (0.50f + 0.38f * h))),
				};
			/* and sparks that scatter around it */
			spark[k++] = (struct pm_sprite){
				.pos = v3(p.x + m->dx * off, p.y + m->dy * off, p.z),
				.size = 0.038f + 0.07f * h * h,
				.color = glow_argb(vmul(vlerp(col, v3(1, 1, 1), 0.45f),
							life * (0.70f + 0.30f * (st * m->flicker[0] + ct * m->flicker[1])))),
			};
		}
	}
	for (int i = 1; i < NUM_POINTS; i++) {
		const struct pm_lamp p = c->lamp[i];

		s[n++] = (struct pm_sprite){ .pos = p.pos, .size = 1.0f, .color = glow_argb(vmul(p.color, 0.28f)) };
		s[n++] = (struct pm_sprite){ .pos = p.pos, .size = 0.26f,
					     .color = glow_argb(vlerp(p.color, v3(1, 1, 1), 0.6f)) };
	}
	for (int i = 0; i < NUM_SHARDS; i++) {
		const float *at = c->shard_at[i].m;

		s[n++] = (struct pm_sprite){ .pos = v3(at[3], at[7], at[11]), .size = 0.95f,
					     .color = glow_argb(vmul(shard_tint(i), 0.20f)) };
	}
	c->glow = pm_sprite_batch(a, &a->view, s, n);
	c->sparks = pm_sprite_batch(a, &a->view, spark, k);

	n = 0;
	s[n++] = (struct pm_sprite){ .pos = vadd(portal_pos, v3(0, 0, 1)), .size = 5.2f, .angle = t * 0.12f,
				     .color = 0xff9adcff };
	s[n++] = (struct pm_sprite){ .pos = vadd(portal_pos, v3(0, 0, 1)), .size = 3.0f,
				     .angle = PM_PI / 4 - t * 0.2f, .color = 0xffb08cff };
	for (int i = 1; i < NUM_POINTS; i++) {
		const struct pm_lamp p = c->lamp[i];

		s[n++] = (struct pm_sprite){ .pos = p.pos, .size = 0.62f, .angle = 0.3f,
					     .color = glow_argb(vmul(p.color, 0.8f)) };
	}
	c->star = pm_sprite_batch(a, &a->view, s, n);
}

static void draw_glow(struct pm_app *a, struct portal *c, const cel_mat4 *view, const cel_mat4 *nave, int mirror)
{
	const cel_mat4 vn = pm_mul(*view, *nave);
	const float t = a->t;
	cel_mat4 m;

	/* the gate: three counter-rotating layers in front of each other */
	pm_bind(a, c->st[H_SWIRL][mirror]);
	draw_swirl(a, c, view, -0.5f, 4.6f, -t * 0.5f, v3(0.70f, 0.55f, 1));
	draw_swirl(a, c, view, 0, 3.7f, -t * 0.9f + 1, v3(0.8f, 0.9f, 1));
	draw_swirl(a, c, view, 0.5f, 2.3f, -t * 1.6f + 2, v3(1, 0.85f, 0.7f));

	pm_bind(a, c->st[H_GLOW][mirror]);
	for (int i = 0; i < NUM_RIBS + 1; i++) {	/* bloom around the light tubes */
		m = pm_mul(vn, pm_trans(0, 0, BAY - BAY * (float)i));
		cel_matrix(a->cb, CEL_MAT_MV0, &m);
		pm_color(a, vmul(rib_color(i, t, nave->m[11]), 0.50f));
		pm_draw(a, &c->halo, PM_UV0);
	}
	if (!mirror) {
		pm_bind(a, c->st[H_SHAFT][0]);
		for (int i = -1; i < 8; i++) {	/* the haze hides those further away */
			const float z = nave->m[11] - BAY * ((float)i + 0.5f);
			/* from the inside they are nothing but haze, all over the screen */
			const float k = smooth(a->eye.z - 4.5f, a->eye.z - 8.5f, z);

			if (k < 0.02f)
				continue;
			pm_combiner_colors(a, argb(v3(k, k, k), 1), 0);
			m = pm_mul(vn, pm_trans(0, 0, -BAY * (float)i));
			cel_matrix(a->cb, CEL_MAT_MV0, &m);
			pm_draw(a, &c->shaft, PM_UV0 | PM_COLOR);
		}
	}
	cel_matrix(a->cb, CEL_MAT_MV0, view);
	pm_bind(a, c->st[H_GLOW][mirror]);
	pm_draw_batch(a, c->glow);
	if (!mirror)
		pm_draw_batch(a, c->sparks);
	/* the eye of the gate shines through the haze */
	pm_bind(a, c->st[H_STAR][mirror]);
	pm_draw_batch(a, c->star);
}

static void draw_floor(struct pm_app *a, struct portal *c, const cel_mat4 *nave)
{
	const cel_mat4 vp = pm_mul(a->proj, a->view);
	const cel_mat4 vn = pm_mul(a->view, *nave);

	cel_set_material(a->cb, &(cel_material){ .diffuse = { 1, 1, 1, 1 }, .shininess = 1 });
	cel_scene_ambient(a->cb, 0.34f, 0.34f, 0.44f);
	cel_matrix(a->cb, CEL_MAT_MV0, &vn);
	pm_bind(a, c->s_floor);
	pm_bind_mesh(a, &c->floor, PM_LIT | PM_POS1);
	pm_attr(a, CEL_ATTR_COLOR, c->alpha, c->alpha_off, 4, CEL_ARGB8);
	for (uint32_t k = 0; k < c->floor.nc; k++) {
		const vec3 mid = vadd(c->floor.chunk[k].mid, v3(0, 0, nave->m[11]));
		cel_light l[8];

		if (!pm_box_visible(&vp, mid, c->floor.chunk[k].half))
			continue;
		pm_lights_near(a, &a->view, l, 0, c->lamp, NUM_POINTS, 3, mid, c->floor.chunk[k].half);
		pm_draw_chunk(a, &c->floor, k);
	}
}

static void draw_cookie(struct pm_app *a, struct portal *c, const cel_mat4 *nave, const struct cookie *k)
{
	const cel_mat4 vn = pm_mul(a->view, *nave);
	const vec3 axis = vnorm(vsub(k->to, k->from));
	const vec3 p = pm_point(&a->view, k->from), d = pm_dir(&a->view, axis);
	const cel_mat4 vp = pm_mul(a->proj, vn);
	cel_mat4 m;
	const cel_mat4 lit = project(k, nave, &m);
	uint8_t visible[NUM_BAYS];
	cel_light l;

	cel_matrix(a->cb, CEL_MAT_TEX1, &m);
	cel_matrix(a->cb, CEL_MAT_MV0, &vn);

	l = (cel_light){
		.type = CEL_LIGHT_SPOT, .position = { p.x, p.y, p.z }, .direction = { d.x, d.y, d.z },
		.diffuse = { k->color.x, k->color.y, k->color.z },
		.attenuation = { 1, 0, 1 / (k->reach * k->reach) }, .range = 80,
		.spot_cutoff = 1.40f, .spot_exponent = 1,
	};
	pm_lights(a, 1, &l);
	cel_scene_ambient(a->cb, 0, 0, 0);
	cel_set_material(a->cb, &(cel_material){ .diffuse = { 1, 1, 1, 1 }, .shininess = 1 });
	{	/* no wider than at its target, and on the walls no higher than the beam gets */
		const float slope = tanf(k->fov * PM_PI / 360), w = slope * vlen(vsub(k->to, k->from));
		const float top = k->from.y - (HALF_W - fabsf(k->to.x)) / slope;
		const cel_mat4 eye = pm_mul(a->proj, a->view);
		int rect[4];

		if (k->from.y > WALL_H * 2 && pm_box_rect(a, &eye, v3(0, top / 2, k->to.z), v3(HALF_W, top / 2, w), rect))
			pm_scissor(a, rect[0], rect[1], rect[2], rect[3]);
	}
	for (int i = 0; i < 2; i++) {	/* what the beam and the camera both see */
		const struct pm_gmesh *g = i ? &c->floor : &c->vault[0];

		for (uint32_t b = 0; b < g->nc; b++)
			visible[b] = pm_box_visible(&lit, g->chunk[b].mid, g->chunk[b].half) &&
				     pm_box_visible(&vp, g->chunk[b].mid, g->chunk[b].half);
		pm_bind(a, i ? c->cookie_floor : c->cookie_wall);
		pm_bind_mesh(a, g, PM_LIT | PM_POS1);
		pm_draw_visible(a, g, visible);
	}
}

static void portal_frame(struct pm_app *a, void *priv)
{
	struct portal *c = priv;
	const float t = a->t, scroll = fractf(t * 1.6f / PERIOD) * PERIOD;
	const cel_mat4 nave = pm_trans(0, 0, scroll), flip = pm_scale(1, -1, 1);
	const struct cookie cookies[NUM_COOKIES] = {
		{ v3(0.6f * sinf(t * 0.4f), 11.4f, -3.6f), v3(-0.9f + 0.5f * sinf(t * 0.5f), 0, -4.2f),
		  v3(1.5f, 1.4f, 1.3f), 46, t * 0.45f, 14 },
		{ v3(-0.5f, 11.4f, -11.0f), v3(0.7f, 0, -10.6f), v3(1.5f, 1.4f, 1.5f), 50, -t * 0.38f, 14 },
	};
	const struct cookie gate = {
		.from = v3(0, PORTAL_Y + 0.6f, PORTAL_Z - 0.5f), .to = v3(0, 2.2f, 4), .fov = GATE_FOV, .spin = t * 0.30f,
	};
	cel_mat4 mirror, vp, beam;
	int floor[4];

	pm_camera(a, v3(1.15f + 0.35f * sinf(t * 0.37f), 1.95f + 0.25f * sinf(t * 0.5f), 4.6f),
		  v3(-0.30f, 3.75f, -16), 0.085f + 0.05f * sinf(t * 0.31f), 66, 0.15f, 90);
	mirror = pm_mul(a->view, flip);
	a->fog = (cel_fog){ .enable = true, .start = 6, .end = 38, .color = argb(depth_fog, 1) };
	a->active_lights = NUM_POINTS + 1 + NUM_COOKIES + 1;

	for (int i = 0; i < NUM_POINTS; i++)
		c->lamp[i] = lamp(i, t);
	for (int i = 0; i < NUM_SHARDS; i++)
		c->shard_at[i] = shard_matrix(i, t);
	/* the mirror image only shows through the floor */
	vp = pm_mul(a->proj, a->view);
	pm_box_rect(a, &vp, v3(0, 0, scroll - BAY * (NUM_RIBS - 2) / 2),
		    v3(HALF_W, 0.01f, BAY * NUM_BAYS / 2), floor);

	pm_pass(a, "mirrored nave", PM_CW | PM_ZR | PM_ZW, 1);
	pm_clear(a, CEL_CLEAR_DEPTH | CEL_CLEAR_STENCIL, 0);	/* the nave covers every pixel */
	pm_scissor(a, floor[0], floor[1], floor[2], floor[3]);
	draw_solid(a, c, &mirror, &nave, 1);
	draw_shards(a, c, &mirror, 1);
	pm_flush(a);	/* the GPU is busy, now the CPU can be, too */
	build_glow(a, c);
	pm_pass(a, "mirrored glow", PM_CW | PM_CR | PM_ZR, 4);
	pm_scissor(a, floor[0], floor[1], floor[2], floor[3]);
	draw_glow(a, c, &mirror, &nave, 1);

	pm_pass(a, "nave", PM_CW | PM_ZR | PM_ZW, 1);
	c->alpha_off = pm_copy_floor_alpha(a, c->alpha, c->floor_xz, c->floor.nv,
					   vsub(a->eye, v3(0, 0, scroll)), 0.74f, 0.46f);
	project(&gate, &nave, &beam);
	cel_matrix(a->cb, CEL_MAT_TEX1, &beam);
	draw_solid(a, c, &a->view, &nave, 0);
	pm_pass(a, "polished floor", PM_CW | PM_CR | PM_ZR | PM_ZW, 0.7f);
	draw_floor(a, c, &nave);
	for (int i = 0; i < NUM_COOKIES; i++) {
		static const char *const name[NUM_COOKIES] = {
			"rose window 1", "rose window 2",
		};

		pm_pass(a, name[i], PM_CW | PM_CR | PM_ZR, 5);
		draw_cookie(a, c, &nave, &cookies[i]);
	}
	pm_pass(a, "crystal shards", PM_CW | PM_CR | PM_ZR | PM_ZW, 4);
	cel_scene_ambient(a->cb, 0.17f, 0.17f, 0.32f);
	draw_shards(a, c, &a->view, 0);
	pm_pass(a, "vortex, ribbons, halos", PM_CW | PM_CR | PM_ZR, 4);
	draw_glow(a, c, &a->view, &nave, 0);
}

const struct pm_scene pm_scene_portal = {
	.title = "HYPERION PORTAL FLYTHROUGH",
	.file = "scene4_hyperion_portal",
	.tech = "PROJECTIVE LIGHT COOKIES + ADDITIVE PARTICLES + MIRROR FLOOR",
	.hero_time = 1.4f,
	.init = portal_init,
	.frame = portal_frame,
};
