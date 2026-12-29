/* SPDX-License-Identifier: MIT */
/*
 * Scene 3: Tualatin Chrome & Geometry.
 *
 * A trefoil knot reflects a painted sunset studio through hardware
 * REFLECTION_MAP texgen. Vertex weighting blends two modelviews that turn in
 * opposite directions, so the T&L unit twists the sculpture without the CPU
 * touching a vertex. All eight lights shine on the knot, and on everything else
 * those that matter to it. The plaza is a mirror: everything is drawn once flipped,
 * with fewer triangles, then the floor is blended over it with a Fresnel opacity.
 * That needs no stencil. Seen from above the plaza, whatever is mirrored in it
 * lies behind it.
 */
#include <string.h>

#include "p3mark.h"

#define FLOOR_N		42
#define FLOOR_TILE	7	/* cells of a chunk, which picks its own lights */
#define NUM_BULBS	6
#define NUM_BALLS	7
#define NUM_RINGS	5
#define TILE		1.6f

enum chrome_state { C_SKY, C_WEIGHTED, C_METAL, C_BULB, C_GLOW, C_STAR, NUM_CHROME_STATES };

struct chrome {
	struct pm_gmesh knot[2], ball[2], ring[2], halo_ring[2], bulb;	/* [1]: coarser */
	struct pm_gmesh floor, box;
	cel_buffer *weights[2], *alpha;	/* per vertex: of the knot, of the floor */
	const struct pm_state *st[NUM_CHROME_STATES][2], *s_floor, *s_shadow;
	float *floor_xz;
	uint32_t alpha_off;
	struct pm_lamp bulb_at[NUM_BULBS];	/* of this frame */
	struct pm_batch glow, star;	/* of this frame, for both passes */
};

static const vec3 haze = { 0.98f, 0.56f, 0.34f };
static const vec3 centre = { 0, 2.75f, 0 };

/* ================================================================== studio */

/* A soft-edged rectangular lamp around direction c; returns coverage. */
static float softbox(vec3 d, vec3 c, float hw, float hh, float roll)
{
	vec3 z = vnorm(c), x = vnorm(vcross(v3(0, 1, 0), z)), y = vcross(z, x);
	float w = vdot(d, z), u, v, cs = cosf(roll), sn = sinf(roll);

	if (w <= 0.05f)
		return 0;
	u = vdot(d, x) / w;
	v = vdot(d, y) / w;
	w = fabsf(u * cs + v * sn) / hw;
	v = fabsf(v * cs - u * sn) / hh;
	return (1 - smooth(0.90f, 1.04f, w)) * (1 - smooth(0.90f, 1.04f, v));
}

static vec3 studio(vec3 d, const void *arg)
{
	static const struct {
		float deg;
		vec3 c;
	} stop[] = {
		{ 0, { 0.98f, 0.56f, 0.34f } }, { 5, { 0.97f, 0.40f, 0.25f } },
		{ 13, { 0.66f, 0.20f, 0.36f } }, { 27, { 0.25f, 0.14f, 0.44f } },
		{ 50, { 0.07f, 0.09f, 0.32f } }, { 91, { 0.02f, 0.03f, 0.14f } },
	};
	const vec3 sun = vnorm(v3(0.42f, 0.105f, -1));
	const float deg = asinf(clampf(d.y, -1, 1)) * 180 / PM_PI;
	uint32_t i = 0;
	vec3 c;

	(void)arg;
	if (d.y < 0) {	/* the plaza, seen from the middle of the sculpture */
		float k = centre.y / fmaxf(-d.y, 1e-3f), x = d.x * k, z = d.z * k;
		float dist = sqrtf(x * x + z * z);
		bool odd = ((int)floorf(x / TILE) + (int)floorf(z / TILE)) & 1;
		float under = 1 - 0.75f * expf(-dist * 0.55f);

		c = odd ? v3(0.98f, 0.66f, 0.26f) : v3(0.05f, 0.04f, 0.09f);
		c = vadd(vmul(c, under), vmul(v3(0.14f, 0.07f, 0.10f), under));
		return vlerp(haze, c, expf(-dist * 0.085f));
	}
	while (i + 2 < PM_COUNT(stop) && deg > stop[i + 1].deg)
		i++;
	c = vlerp(stop[i].c, stop[i + 1].c, smooth(stop[i].deg, stop[i + 1].deg, deg));
	{	/* streaks of cloud, lit from below */
		float k = 1 / (d.y + 0.13f), x = d.x * k * 0.7f + 30, z = d.z * k * 1.1f + 30;
		float n = pm_fbm(x + 0.6f * pm_noise(z, x, 64, 4), z, 64, 5, 44);
		float cover = smooth(0.0f, 0.42f, n) * smooth(1.5f, 7, deg) * (1 - smooth(25, 55, deg));
		vec3 lit = vlerp(v3(1, 0.52f, 0.32f), v3(0.46f, 0.24f, 0.50f), smooth(6, 30, deg));

		c = vlerp(c, lit, cover * 0.75f);
	}
	{
		float ang = acosf(clampf(vdot(d, sun), -1, 1));

		c = vadd(c, vmul(v3(1, 0.9f, 0.66f), 1 - smooth(0.044f, 0.064f, ang)));
		c = vadd(c, vmul(v3(1, 0.66f, 0.34f), 0.60f * expf(-ang * 7) * smooth(0, 5, deg)));
	}
	/* lamps are all above and behind the camera, only the chrome sees them */
	c = vadd(c, vmul(v3(1, 0.98f, 0.94f), softbox(d, v3(-0.75f, 0.80f, 0.85f), 0.34f, 0.24f, 0.2f)));
	c = vadd(c, vmul(v3(0.80f, 0.92f, 1), softbox(d, v3(0.95f, 0.72f, 0.65f), 0.22f, 0.34f, -0.15f)));
	c = vadd(c, vmul(v3(1, 1, 1), softbox(d, v3(0.10f, 1, 0.12f), 0.42f, 0.12f, 0.5f)));
	c = vadd(c, vmul(v3(1, 0.86f, 0.70f), softbox(d, v3(0.2f, 0.42f, 1), 0.07f, 0.26f, 0)));
	c = vadd(c, vmul(v3(1, 0.86f, 0.70f), softbox(d, v3(-0.05f, 0.42f, 1), 0.07f, 0.26f, 0)));
	return c;
}

/* 2x2 checkers: black marble with gold veins, honey marble, brass inlay. */
static cel_texture *plaza_texture(struct pm_app *a)
{
	const uint32_t n = 512;
	struct pm_img img = pm_img_new(n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = (float)(i % n) / (float)n * 2, y = (float)(i / n) / (float)n * 2;
		float fx = fractf(x), fy = fractf(y);
		float edge = fminf(fminf(fx, 1 - fx), fminf(fy, 1 - fy));
		bool odd = ((int)x + (int)y) & 1;
		float w = pm_fbm(x * 2, y * 2, 4, 5, odd ? 3 : 5);
		float vein = powf(satf(1 - fabsf(pm_noise(x * 2 + w * 2.2f, y * 2 + w * 1.6f, 4, 12)) *
						   4), 4);
		float fine = powf(satf(1 - fabsf(pm_noise(x * 5 + w * 3, y * 5 - w * 2, 10, 23)) * 6), 4);
		vec3 c;

		if (odd) {
			c = vlerp(v3(0.70f, 0.42f, 0.09f), v3(0.95f, 0.68f, 0.22f), satf(0.5f + w));
			c = vlerp(c, v3(0.42f, 0.22f, 0.08f), vein * 0.6f + fine * 0.2f);
		} else {
			c = vlerp(v3(0.035f, 0.03f, 0.06f), v3(0.11f, 0.09f, 0.15f), satf(0.5f + w));
			c = vlerp(c, v3(0.80f, 0.56f, 0.26f), vein * 0.75f + fine * 0.22f);
		}
		if (edge < 0.016f)
			c = v3(0.95f, 0.74f, 0.38f);
		else if (edge < 0.026f)
			c = vmul(c, 0.3f);
		img.px[i] = argb(c, 1);
	}
	return pm_texture(a, img, PM_TEX_DXT1);
}

/* ================================================================ geometry */

static void build_knot(struct pm_app *a, struct chrome *c, int coarse)
{
	const int n = a->lowres || coarse ? 126 : 260, sides = a->lowres || coarse ? 14 : 24;
	vec3 path[260];
	struct pm_mesh m;
	float *w;

	for (int i = 0; i < n; i++) {
		float t = PM_TAU * (float)i / (float)n;

		path[i] = vmul(v3(sinf(t) + 2 * sinf(2 * t), cosf(t) - 2 * cosf(2 * t), -sinf(3 * t) * 1.25f),
			       0.62f);
	}
	pm_mesh_init(&m, 0, 1);
	/* the cross-section has three soft ridges that wind five times around */
	pm_tube(&m, path, n, 0.43f, sides, 3, 0.115f, 5);
	c->weights[coarse] = pm_buffer(a, m.nv * sizeof(*w), CEL_BUF_VRAM_LOW);
	w = cel_buffer_map(c->weights[coarse]);
	for (uint32_t i = 0; i < m.nv; i++)
		w[i] = smooth(-2.0f, 2.0f, m.v[i].p[1]);
	c->knot[coarse] = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
}

/* Horseshoe that ends exactly on the plaza: nothing may reach below a mirror. */
#define RING_DROP	0.66f		/* centre height / radius */

static void ring_arch(struct pm_mesh *m, float tube, int seg, int sides)
{
	const float a0 = -asinf(RING_DROP), a1 = PM_PI - a0;
	const uint32_t row = (uint32_t)sides + 1, base = m->nv;

	for (int i = 0; i <= seg; i++) {
		float a = lerpf(a0, a1, (float)i / (float)seg);

		for (int j = 0; j <= sides; j++) {
			float b = PM_TAU * (float)j / (float)sides;
			vec3 n = v3(cosf(a) * cosf(b), sinf(a) * cosf(b), sinf(b));
			vec3 p = vadd(v3(cosf(a), sinf(a), 0), vmul(n, tube));

			p.y = fmaxf(p.y, -RING_DROP);
			pm_vert(m, p, n, 0, 0);
		}
	}
	pm_grid(m, base, row, (uint32_t)seg, 1, (uint32_t)sides);
}

static void bake_pair(struct pm_app *a, struct chrome *c, enum chrome_state id, cel_state_desc d)
{
	c->st[id][0] = pm_state(a, &d);
	if (d.cull)
		d.cull = d.cull == CEL_CULL_BACK ? CEL_CULL_FRONT : CEL_CULL_BACK;
	c->st[id][1] = pm_state(a, &d);
}

/* The floor grid from -1..1 to metres: fine under the sculpture, coarse towards the horizon. */
static float widen(float s)
{
	return s * 9 + s * s * s * 130;
}

static void *chrome_init(struct pm_app *a)
{
	struct chrome *c = pm_alloc(a, sizeof(*c));
	cel_texture *env = pm_cube(a, a->lowres ? 128 : 256, studio, NULL, 0);
	cel_state_desc d;
	struct pm_mesh m;

	for (int k = 0; k < 2; k++) {
		build_knot(a, c, k);
		pm_mesh_init(&m, 0, 1);
		pm_sphere(&m, 1, k ? 21 : 35, k ? 12 : 20);
		c->ball[k] = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
		pm_mesh_init(&m, 0, 1);
		ring_arch(&m, 0.045f, k ? 32 : 56, k ? 7 : 12);
		c->ring[k] = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
		pm_mesh_init(&m, 0, 1);
		pm_torus(&m, 1, 0.016f, k ? 48 : 84, k ? 5 : 7);
		c->halo_ring[k] = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	}
	pm_mesh_init(&m, 0, 1);
	pm_sphere(&m, 0.09f, 12, 7);
	c->bulb = pm_upload(a, &m, CEL_BUF_VRAM_LOW);
	pm_mesh_init(&m, 0, 1);
	pm_box(&m, v3(0, 0, 0), v3(10, 10, 10));
	c->box = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	pm_mesh_init(&m, 0, 1);
	m.tile = FLOOR_TILE;
	pm_patch_uv(&m, v3(-1, 0, 1), v3(2, 0, 0), v3(0, 0, -2), FLOOR_N, FLOOR_N, 0, 0, 1, 1);
	c->floor_xz = pm_alloc(a, (m.nv + 3) * 2 * sizeof(float));	/* the upload rounds up */
	for (uint32_t i = 0; i < m.nv; i++) {
		struct pm_build_vtx *v = &m.v[i];

		v->p[0] = widen(v->p[0]);
		v->p[2] = widen(v->p[2]);
		v->t[0] = v->p[0] / (TILE * 2);
		v->t[1] = v->p[2] / (TILE * 2);
		c->floor_xz[i * 2] = v->p[0];
		c->floor_xz[i * 2 + 1] = v->p[2];
	}
	for (uint32_t k = 0; k < m.nc; k++) {
		struct pm_chunk *t = &m.chunk[k];
		const vec3 lo = vsub(t->mid, t->half), hi = vadd(t->mid, t->half);

		t->mid = v3((widen(lo.x) + widen(hi.x)) / 2, 0, (widen(lo.z) + widen(hi.z)) / 2);
		t->half = v3((widen(hi.x) - widen(lo.x)) / 2, 0.01f, (widen(hi.z) - widen(lo.z)) / 2);
	}
	c->alpha = pm_buffer(a, PM_FLOOR_ALPHA_SIZE(m.nv), CEL_BUF_VRAM_LOW);
	c->floor = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	bake_pair(a, c, C_SKY, (cel_state_desc){ .combiner = &cel_rc_preset_modulate, .tex = { env } });
	d = (cel_state_desc){
		.combiner = &pm_rc_metal, .tex = { env }, .depth = CEL_DEPTH_LEQUAL,
		.sampler[0] = { .texgen = CEL_TEXGEN_REFLECTION_MAP }, .cull = CEL_CULL_BACK,
		.lighting = true, .normalize = true, .secondary_color = true, .local_viewer = true,
	};
	bake_pair(a, c, C_WEIGHTED, d);
	bake_pair(a, c, C_METAL, d);
	bake_pair(a, c, C_BULB, (cel_state_desc){ .depth = CEL_DEPTH_LEQUAL, .cull = CEL_CULL_BACK });
	d = (cel_state_desc){
		.tex = { a->glow }, .blend = CEL_BLEND_ADD, .depth = CEL_DEPTH_LEQUAL_NOWRITE,
		PM_GLOW_TEST,
	};
	bake_pair(a, c, C_GLOW, d);
	d.tex[0] = a->star;
	bake_pair(a, c, C_STAR, d);

	c->s_floor = pm_state(a, &(cel_state_desc){
		.combiner = &pm_rc_lit2x_fog, .tex = { plaza_texture(a) }, .depth = CEL_DEPTH_LEQUAL,
		.cull = CEL_CULL_BACK, .blend = CEL_BLEND_ALPHA, .lighting = true,
		.color_material = CEL_CM_AMBIENT | CEL_CM_DIFFUSE, .secondary_color = true,
	});
	c->s_shadow = pm_state(a, &(cel_state_desc){
		.tex = { a->glow }, .depth = CEL_DEPTH_LEQUAL_NOWRITE,
		.blend = CEL_BLEND(NV_BLEND_ZERO, NV_BLEND_ONE_MINUS_SRC_COLOR), PM_GLOW_TEST,
	});
	return c;
}

/* =================================================================== frame */

static const vec3 bulb_color[NUM_BULBS] = {
	{ 1.0f, 0.55f, 0.15f }, { 0.15f, 0.65f, 1.0f }, { 1.0f, 0.15f, 0.55f },
	{ 0.15f, 0.95f, 0.75f }, { 0.65f, 0.30f, 1.0f }, { 1.0f, 0.30f, 0.12f },
};

static vec3 bulb_pos(int i, float t)
{
	float a = PM_TAU * (float)i / NUM_BULBS + t * (0.42f + 0.05f * (float)(i % 3)) + 0.4f;
	float r = 3.55f + 0.55f * sinf((float)i * 2.3f);

	return v3(cosf(a) * r, 0.95f + 0.75f * (float)(i % 3) + 0.35f * sinf(t * 0.9f + (float)i * 1.7f),
		  sinf(a) * r);
}

static void metal(struct pm_app *a, vec3 tint, float shine)
{
	const vec3 d = vmul(tint, 0.62f), s = vlerp(tint, v3(1, 1, 1), 0.5f);

	cel_set_material(a->cb, &(cel_material){
		.ambient = { tint.x, tint.y, tint.z }, .diffuse = { d.x, d.y, d.z, 1 },
		.specular = { s.x, s.y, s.z }, .shininess = shine });
	cel_set_combiner_colors(a->cb, argb(vmul(tint, 0.80f), 1), 0);
}

/* The studio itself, centred on the eye. */
static void draw_sky(struct pm_app *a, struct chrome *c, const cel_mat4 *view, int mirror)
{
	cel_mat4 m = *view;

	m.m[3] = m.m[7] = m.m[11] = 0;
	cel_matrix(a->cb, CEL_MAT_MV0, &m);
	pm_bind(a, c->st[C_SKY][mirror]);
	/* polished gold marble tints what it reflects */
	pm_color(a, mirror ? v3(1, 0.80f, 0.52f) : v3(1, 1, 1));
	pm_draw(a, &c->box, PM_POS0);
}

static void draw_things(struct pm_app *a, struct chrome *c, const cel_mat4 *view, int mirror)
{
	static const vec3 ball_tint[NUM_BALLS] = {
		{ 1, 0.76f, 0.34f }, { 1, 1, 1 }, { 1, 0.36f, 0.30f }, { 0.42f, 0.70f, 1 },
		{ 1, 0.60f, 0.40f }, { 1, 1, 1 }, { 0.45f, 0.95f, 0.65f },
	};
	const cel_mat4 to_world = pm_eye_to_world_rot(view);
	const float t = a->t;
	cel_mat4 m, base, mv;
	cel_light l[8];

	l[0] = pm_dir_light(view, v3(0.55f, -0.75f, -0.8f), v3(0.62f, 0.60f, 0.60f));	/* key */
	l[1] = pm_dir_light(view, v3(-0.42f, -0.12f, 1), v3(0.95f, 0.48f, 0.24f));	/* sun rim */
	pm_lights_near(a, view, l, 2, c->bulb_at, NUM_BULBS, mirror ? 2 : NUM_BULBS, centre, v3(2, 2, 2));
	cel_scene_ambient(a->cb, 0.10f, 0.09f, 0.14f);
	cel_matrix(a->cb, CEL_MAT_TEX0, &to_world);

	/* the knot: two bones that turn against each other */
	base = pm_mul(pm_trans(centre.x, centre.y + 0.08f * sinf(t * 1.2f), centre.z),
		      pm_mul(pm_rot(t * 0.35f - 0.12f, 0, 1, 0), pm_rot(0.16f, 1, 0, 0)));
	{
		float twist = 0.42f * sinf(t * 0.8f + 0.9f), pulse = 1 + 0.07f * sinf(t * 1.6f);

		m = pm_mul(pm_mul(*view, base), pm_rot(twist, 0, 1, 0));
		cel_matrix(a->cb, CEL_MAT_MV0, &m);
		m = pm_mul(pm_mul(*view, base),
			   pm_mul(pm_rot(-twist, 0, 1, 0), pm_scale(pulse, pulse, pulse)));
		cel_matrix(a->cb, CEL_MAT_MV1, &m);
	}
	cel_weighting(a->cb, true);
	pm_bind(a, c->st[C_WEIGHTED][mirror]);
	metal(a, v3(1, 1, 1), 42);
	pm_bind_mesh(a, &c->knot[mirror], PM_NORMAL);
	pm_attr(a, CEL_ATTR_WEIGHT, c->weights[mirror], 0, 4, CEL_F32x1);
	pm_draw_bound(a, &c->knot[mirror]);
	cel_weighting(a->cb, false);

	pm_bind(a, c->st[C_METAL][mirror]);
	for (int i = 0; i < NUM_BALLS; i++) {
		float ang = PM_TAU * (float)i / NUM_BALLS - t * 0.28f + 0.62f, r = i & 1 ? 4.1f : 3.3f;
		float s = 0.30f + 0.10f * (float)(i % 3);
		float y = 1.0f + 0.55f * (float)((i * 3) % 5) + 0.18f * sinf(t + (float)i * 1.3f);

		const vec3 at = v3(cosf(ang) * r, y, sinf(ang) * r);
		const bool far = mirror || vlen(vsub(at, a->eye)) > 8.5f;

		pm_lights_near(a, view, l, 2, c->bulb_at, NUM_BULBS, mirror ? 1 : 3, at, v3(s, s, s));
		mv = pm_mul(*view, pm_mul(pm_trans(at.x, at.y, at.z), pm_scale(s, s, s)));
		cel_matrix(a->cb, CEL_MAT_MV0, &mv);
		metal(a, ball_tint[i], 50);
		pm_draw(a, &c->ball[far], PM_NORMAL);
	}
	metal(a, v3(1, 0.72f, 0.32f), 30);
	for (int i = 0; i < NUM_RINGS; i++) {	/* a tunnel of ring arches towards the sun */
		float k = (float)i, r = 3.9f + 0.35f * k;

		const vec3 at = v3(0.5f * k, r * RING_DROP, -2.2f - 3.1f * k);

		pm_lights_near(a, view, l, 2, c->bulb_at, NUM_BULBS, mirror ? 1 : 3, at, v3(r, r, 0.8f));
		mv = pm_mul(*view, pm_mul(pm_trans(at.x, at.y, at.z),
					  pm_mul(pm_rot(-0.16f + 0.05f * sinf(t * 0.5f + k), 0, 1, 0),
						 pm_scale(r, r, r))));
		cel_matrix(a->cb, CEL_MAT_MV0, &mv);
		pm_draw(a, &c->ring[mirror], PM_NORMAL);
	}
	metal(a, v3(0.75f, 0.88f, 1), 30);
	pm_lights_near(a, view, l, 2, c->bulb_at, NUM_BULBS, mirror ? 1 : 3, centre, v3(2.5f, 2.5f, 2.5f));
	for (int i = 0; i < 2; i++) {	/* gyroscope around the knot */
		float s = 2.75f + 0.22f * (float)i;

		mv = pm_mul(*view, pm_mul(pm_trans(centre.x, centre.y, centre.z),
					  pm_mul(pm_rot(t * (i ? 0.33f : -0.27f) + 0.5f, 0, 1, 0),
						 pm_mul(pm_rot(i ? 1.25f : 1.85f, 1, 0, 0.35f),
							pm_scale(s, s, s)))));
		cel_matrix(a->cb, CEL_MAT_MV0, &mv);
		pm_draw(a, &c->halo_ring[mirror], PM_NORMAL);
	}
	pm_bind(a, c->st[C_BULB][mirror]);
	for (int i = 0; i < NUM_BULBS; i++) {
		vec3 p = c->bulb_at[i].pos;

		mv = pm_mul(*view, pm_trans(p.x, p.y, p.z));
		cel_matrix(a->cb, CEL_MAT_MV0, &mv);
		pm_color(a, vlerp(bulb_color[i], v3(1, 1, 1), 0.8f));
		pm_draw(a, &c->bulb, PM_POS);
	}
}

static void build_halos(struct pm_app *a, struct chrome *c)
{
	struct pm_sprite glow[NUM_BULBS * 2], star[NUM_BULBS];

	for (int i = 0; i < NUM_BULBS; i++) {
		vec3 p = c->bulb_at[i].pos;

		glow[i * 2] = (struct pm_sprite){ .pos = p, .size = 1.15f,
						  .color = glow_argb(vmul(bulb_color[i], 0.55f)) };
		glow[i * 2 + 1] = (struct pm_sprite){ .pos = p, .size = 0.38f,
						      .color = glow_argb(bulb_color[i]) };
		star[i] = (struct pm_sprite){ .pos = p, .size = 0.85f, .angle = 0.25f,
					      .color = glow_argb(vlerp(bulb_color[i], v3(1, 1, 1), 0.25f)) };
	}
	c->glow = pm_sprite_batch(a, &a->view, glow, NUM_BULBS * 2);
	c->star = pm_sprite_batch(a, &a->view, star, NUM_BULBS);
}

static void draw_halos(struct pm_app *a, struct chrome *c, const cel_mat4 *view, int mirror)
{
	cel_matrix(a->cb, CEL_MAT_MV0, view);
	pm_bind(a, c->st[C_GLOW][mirror]);
	pm_draw_batch(a, c->glow);
	pm_bind(a, c->st[C_STAR][mirror]);
	pm_draw_batch(a, c->star);
}

static void draw_floor(struct pm_app *a, struct chrome *c)
{
	const cel_mat4 vp = pm_mul(a->proj, a->view);
	struct pm_lamp pool[NUM_BULBS];
	cel_light l[8];

	l[0] = pm_dir_light(&a->view, v3(0.55f, -0.75f, -0.8f), v3(0.24f, 0.23f, 0.25f));
	l[1] = pm_dir_light(&a->view, v3(-0.42f, -0.3f, 1), v3(0.62f, 0.32f, 0.17f));
	cel_scene_ambient(a->cb, 0.14f, 0.10f, 0.13f);
	cel_set_material(a->cb, &(cel_material){ .diffuse = { 1, 1, 1, 1 }, .shininess = 1 });
	cel_matrix(a->cb, CEL_MAT_MV0, &a->view);
	pm_bind(a, c->s_floor);
	pm_bind_mesh(a, &c->floor, PM_LIT);
	pm_attr(a, CEL_ATTR_COLOR, c->alpha, c->alpha_off, 4, CEL_ARGB8);
	for (int i = 0; i < NUM_BULBS; i++)
		pool[i] = (struct pm_lamp){ c->bulb_at[i].pos, vmul(bulb_color[i], 1.3f), 3.4f };
	for (uint32_t k = 0; k < c->floor.nc; k++) {
		const struct pm_chunk *t = &c->floor.chunk[k];

		if (!pm_box_visible(&vp, t->mid, t->half))
			continue;
		pm_lights_near(a, &a->view, l, 2, pool, NUM_BULBS, 4, t->mid, t->half);
		pm_draw_chunk(a, &c->floor, k);
	}
}

/* A dark pool where the sculpture blocks the sky. */
static void draw_contact_shadow(struct pm_app *a, struct chrome *c)
{
	cel_matrix(a->cb, CEL_MAT_MV0, &a->view);
	pm_bind(a, c->s_shadow);
	pm_attrs_off(a);
	cel_imm_begin(a->cb, CEL_QUADS);
	cel_imm_color(a->cb, 0xffd8d8d8);
	for (int i = 0; i < 4; i++) {
		float s = i == 1 || i == 2 ? 1 : 0, t = i >= 2 ? 1 : 0;

		cel_imm_texcoord(a->cb, 0, s, t, 0, 1);
		cel_imm_vertex(a->cb, (s * 2 - 1) * 4.2f, 0.004f, (1 - t * 2) * 4.2f);
	}
	cel_imm_end(a->cb);
	pm_count_draw(a, 2, 4, 0);
}

static void chrome_frame(struct pm_app *a, void *priv)
{
	struct chrome *c = priv;
	const float t = a->t, orbit = 0.10f + 0.16f * sinf(t * 0.23f);
	const cel_mat4 flip = pm_scale(1, -1, 1);
	cel_mat4 mirror, vp;
	int floor[4];

	pm_camera(a, v3(sinf(orbit) * 8.4f, 2.05f, cosf(orbit) * 8.4f), v3(0.12f, 2.42f, 0), 0, 54, 0.2f, 200);
	mirror = pm_mul(a->view, flip);
	a->fog = (cel_fog){ .enable = true, .start = 9, .end = 44, .color = argb(haze, 1) };
	a->active_lights = 8;

	for (int i = 0; i < NUM_BULBS; i++)
		c->bulb_at[i] = (struct pm_lamp){ bulb_pos(i, t), vmul(bulb_color[i], 1.25f), 3.0f };
	vp = pm_mul(a->proj, a->view);
	pm_box_rect(a, &vp, v3(0, 0, 0), v3(widen(1), 0, widen(1)), floor);

	/* sky above, its mirror image below, together they cover every pixel */
	pm_pass(a, "studio", PM_CW, 1);
	pm_clear(a, CEL_CLEAR_DEPTH | CEL_CLEAR_STENCIL, 0);
	pm_scissor(a, 0, 0, (int)a->w, floor[1] + 2);
	draw_sky(a, c, &a->view, 0);
	/* early, so that the copy is long done when the floor needs it */
	c->alpha_off = pm_copy_floor_alpha(a, c->alpha, c->floor_xz, c->floor.nv, a->eye, 0.80f, 0.62f);
	build_halos(a, c);

	pm_pass(a, "mirrored scene", PM_CW | PM_ZR | PM_ZW, 5);
	pm_scissor(a, floor[0], floor[1], floor[2], floor[3]);
	draw_sky(a, c, &mirror, 1);
	draw_things(a, c, &mirror, 1);
	pm_pass(a, "mirrored halos", PM_CW | PM_CR | PM_ZR, 4);
	pm_scissor(a, floor[0], floor[1], floor[2], floor[3]);
	draw_halos(a, c, &mirror, 1);

	pm_pass(a, "polished floor", PM_CW | PM_CR | PM_ZR | PM_ZW, 0.7f);
	draw_floor(a, c);
	pm_pass(a, "contact shadow", PM_CW | PM_CR | PM_ZR, 4);
	draw_contact_shadow(a, c);

	pm_pass(a, "chrome", PM_CW | PM_ZR | PM_ZW, 5);
	draw_things(a, c, &a->view, 0);
	pm_pass(a, "halos", PM_CW | PM_CR | PM_ZR, 4);
	draw_halos(a, c, &a->view, 0);
}

const struct pm_scene pm_scene_chrome = {
	.title = "TUALATIN CHROME & GEOMETRY",
	.file = "scene3_chrome_geometry",
	.tech = "CUBE REFLECTIONS + 2-MATRIX WEIGHTING + 8 T&L LIGHTS + MIRROR",
	.hero_time = 1.2f,
	.init = chrome_init,
	.frame = chrome_frame,
};
