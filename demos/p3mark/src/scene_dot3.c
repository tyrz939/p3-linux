/* SPDX-License-Identifier: MIT */
/*
 * Scene 2: DOT3 Relic Chamber.
 *
 * One ambient pass primes depth. Then, for each of three point lights and
 * inside the light's scissor rectangle:
 *
 *   shadow   stencil volumes, z-fail; every silhouette vertex exists twice in
 *            video memory with weights 1 and 0, and modelview 1 pushes the
 *            second copy away from the light. The CPU only writes indices.
 *   falloff  alpha = 1 - (x^2 + y^2) - z^2 from a 2D and a 1D map
 *   diffuse  alpha *= N.L, normal map against a normalisation cube map
 *   colour   rgb += alpha * albedo * light
 *   gloss    rgb += (N.H)^n * gloss * light
 *
 * Everything runs with vertex weighting on, so all passes round depth alike.
 *
 * All vertices come from video memory. The per-light vectors are computed at the
 * start of a frame, staged in AGP memory and copied over; meshes are cut into
 * chunks, and those out of sight or out of a light's reach are left out.
 */
#include <stdlib.h>
#include <string.h>

#include "p3mark.h"

#define NUM_LIGHTS	3

enum material { MASONRY, BRONZE, MONOLITH, GRANITE, NUM_MAT };

/* Position and tangent frame of four vertices, x[4] y[4] z[4] each. */
struct basis4 {
	_Alignas(16) float p[3][4], t[3][4], b[3][4], n[3][4];
};

/*
 * Tangent-space vectors, unnormalised. Only their direction matters to the cube
 * map, so integers do, as long as one scale serves the whole mesh.
 */
struct light_vtx {	/* 20 bytes */
	int16_t l[4], h[4];
	uint32_t c;
};
#define L_SCALE		1000.0f		/* up to 32 m */
#define H_SCALE		16000.0f	/* sum of two unit vectors */

/* Closed triangle mesh with edge adjacency. */
struct caster {
	vec3 *p;
	uint16_t (*tri)[3];
	struct { uint16_t a, b, t0, t1; } *edge;	/* a -> b as wound in t0 */
	uint32_t np, nt, ne;
	bool *lit;
	uint16_t *idx;
	cel_buffer *vb;		/* position, weight */
};

#define MAX_CHUNKS	32

struct chamber {
	struct pm_gmesh mesh[NUM_MAT], orb;
	struct basis4 *basis[NUM_MAT];
	struct caster stone, pillars;
	const struct pm_state *ambient[NUM_MAT], *diffuse[NUM_MAT], *color[NUM_MAT], *gloss[NUM_MAT];
	const struct pm_state *falloff, *vol_back, *vol_front, *runes, *s_orb, *s_glow, *s_star;
	cel_buffer *light_vb;		/* light_vtx in video memory, two frames */
	uint32_t light_half;
	uint32_t off[NUM_LIGHTS][NUM_MAT];
	uint8_t seen[NUM_MAT][MAX_CHUNKS], lit[NUM_LIGHTS][NUM_MAT][MAX_CHUNKS];
};

struct point {
	vec3 pos, color;
	float radius;
};

#define HALF_W		6.2f
#define SPRING		4.6f
#define RISE		3.3f
#define Z_BACK		-13.0f
#define BAY		6.0f
#define NUM_BAYS	4
#define PILLAR_R	0.62f

static const float pillar_at[4][2] = { { -3.9f, 3.0f }, { 3.9f, 3.0f }, { -3.9f, -4.6f }, { 3.9f, -4.6f } };

/* ============================================================ relief maps */

struct relief {
	uint32_t w, h;
	float *height, *gloss;
	struct pm_img albedo;
};

static struct relief relief_new(struct pm_app *a, uint32_t w, uint32_t h)
{
	return (struct relief){ w, h, pm_alloc(a, w * h * sizeof(float)),
				pm_alloc(a, w * h * sizeof(float)), pm_img_new(w, h) };
}

/* Bevelled ashlar with chipped edges and tooling marks. */
static struct relief masonry(struct pm_app *a)
{
	const uint32_t n = 512;
	struct relief r = relief_new(a, n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = (float)(i % n) / (float)n * 2, y = (float)(i / n) / (float)n * 4;
		int row = (int)y;
		float bx = x + (row & 1 ? 0.5f : 0), fx = fractf(bx), fy = fractf(y);
		int cell = (int)floorf(bx) & 1;
		float chip = pm_fbm(x * 8, y * 4, 16, 4, 31) * 0.055f;
		float edge = fminf(fminf(fx, 1 - fx) * 2, fminf(fy, 1 - fy)) + chip;
		float bevel = smooth(0.015f, 0.105f, edge);
		float grain = pm_fbm(x * 16, y * 8, 32, 5, 7), pit = pm_fbm(x * 4, y * 2, 8, 4, 9);
		float tone = pm_hash(cell, row, 3);
		vec3 c = vlerp(v3(0.60f, 0.47f, 0.34f), v3(0.80f, 0.66f, 0.47f), tone);

		r.height[i] = bevel * (0.92f + 0.16f * pm_hash(cell, row, 5)) + grain * 0.09f -
			      0.30f * smooth(0.22f, 0.55f, pit);
		c = vmul(c, (1 + grain * 0.7f + pit * 0.35f) * (0.30f + 0.70f * bevel));
		r.albedo.px[i] = argb(c, 1);
		r.gloss[i] = (0.18f + 0.22f * tone) * bevel;
	}
	return r;
}

/* Square bronze plates, hammered, with a rim and four rivets. */
static struct relief bronze(struct pm_app *a)
{
	const uint32_t n = 512;
	struct relief r = relief_new(a, n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = (float)(i % n) / (float)n * 2, y = (float)(i / n) / (float)n * 2;
		float fx = fractf(x), fy = fractf(y), f2;
		float edge = fminf(fminf(fx, 1 - fx), fminf(fy, 1 - fy));
		float inner = smooth(0.105f, 0.135f, edge), plate = smooth(0.006f, 0.030f, edge);
		float dent = pm_worley(x * 9, y * 9, 18, 17, &f2);
		float rx = fminf(fx, 1 - fx) - 0.065f, ry = fminf(fy, 1 - fy) - 0.065f;
		float rivet = satf(1 - (rx * rx + ry * ry) / (0.030f * 0.030f));
		float patina = smooth(0.0f, 0.5f, pm_fbm(x * 3, y * 3, 6, 5, 27) + 0.12f);
		float tone = pm_hash((int)x, (int)y, 13);
		vec3 c = vlerp(v3(0.66f, 0.43f, 0.20f), v3(0.82f, 0.56f, 0.27f), tone);

		r.height[i] = plate * 1.0f - inner * (0.40f - dent * dent * 1.15f) +
			      sqrtf(rivet) * 0.55f;
		c = vlerp(c, v3(0.28f, 0.42f, 0.34f), patina * inner * 0.55f);
		r.albedo.px[i] = argb(vmul(c, 0.25f + 0.75f * plate), 1);
		r.gloss[i] = plate * (0.95f - 0.5f * patina * inner);
	}
	return r;
}

static float segment(float x, float y, float x0, float y0, float x1, float y1)
{
	float dx = x1 - x0, dy = y1 - y0;
	float t = satf(((x - x0) * dx + (y - y0) * dy) / (dx * dx + dy * dy));

	dx = x - x0 - dx * t;
	dy = y - y0 - dy * t;
	return sqrtf(dx * dx + dy * dy);
}

/* Distance to a mirror-symmetric glyph; x and y run over -1..1. */
static float glyph(float x, float y, uint32_t id)
{
	static const float seg[14][4] = {
		{ 0, -0.8f, 0, 0.8f }, { 0, -0.8f, 0.6f, -0.3f }, { 0, 0.8f, 0.6f, 0.3f },
		{ 0, 0, 0.6f, -0.4f }, { 0, 0, 0.6f, 0.4f }, { 0.6f, -0.8f, 0.6f, 0.8f },
		{ 0, -0.8f, 0.6f, -0.8f }, { 0, 0.8f, 0.6f, 0.8f }, { 0.6f, -0.3f, 0.6f, 0.3f },
		{ 0, 0, 0.6f, 0 }, { 0, -0.4f, 0.35f, -0.8f }, { 0, 0.4f, 0.35f, 0.8f },
		{ 0.3f, -0.45f, 0.3f, 0.45f }, { 0, -0.45f, 0.6f, 0.05f },
	};
	float d = 1e9f;

	x = fabsf(x);
	for (int s = 0; s < 14; s++)
		if (pm_hash((int)id, s, 99) < 0.30f || (int)(id * 5 % 14) == s)
			d = fminf(d, segment(x, y, seg[s][0], seg[s][1], seg[s][2], seg[s][3]));
	if (id % 3 == 0)
		d = fminf(d, fabsf(sqrtf(x * x + y * y) - 0.42f));
	if (id % 4 == 1)
		d = fminf(d, fabsf(fabsf(x) + fabsf(y) - 0.62f) * 0.7071f);
	return d;
}

/* One face of the monolith: framed panel, two columns of runes, a sun seal. */
static struct relief monolith(struct pm_app *a, struct pm_img *glow)
{
	const uint32_t w = 256, h = 1024;
	struct relief r = relief_new(a, w, h);

	*glow = pm_img_new(w, h);
	for (uint32_t i = 0; i < w * h; i++) {
		float x = ((float)(i % w) + 0.5f) / (float)w, y = ((float)(i / w) + 0.5f) / (float)h * 4;
		float edge = fminf(fminf(x, 1 - x), fminf(y, 4 - y));
		float frame = smooth(0.050f, 0.070f, edge) - smooth(0.105f, 0.125f, edge);
		float grain = pm_fbm(x * 8, y * 8, 32, 5, 61), carve = 0, light = 0, d;
		vec3 c;

		if (y > 0.95f && y < 3.8f) {	/* runes, 2 x 7 */
			float gx = (x - 0.16f) / 0.68f * 2, gy = (y - 0.95f) / 2.85f * 7;
			int cx = (int)floorf(gx), cy = (int)gy;

			if (cx >= 0 && cx < 2 && cy < 7) {
				d = glyph(fractf(gx) * 2.5f - 1.25f, fractf(gy) * 2.35f - 1.175f,
					  (uint32_t)(cy * 2 + cx + 1));
				carve = 1 - smooth(0.05f, 0.15f, d);
				light = 1 - smooth(0.02f, 0.115f, d);
			}
		} else {			/* the seal */
			float sx = (x - 0.5f) * 2.7f, sy = (y - 0.54f) * 2.7f;
			float q = sqrtf(sx * sx + sy * sy), an = atan2f(sy, sx);
			float ray = fabsf(sinf(an * 6)) * q * 0.45f;

			d = fminf(fabsf(q - 0.92f), fabsf(q - 0.40f));
			if (q > 0.52f && q < 0.82f)
				d = fminf(d, ray);
			d = fminf(d, fmaxf(q - 0.14f, 0));
			carve = 1 - smooth(0.035f, 0.10f, d);
			light = 1 - smooth(0.015f, 0.08f, d);
		}
		r.height[i] = 0.7f * smooth(0, 0.035f, edge) + frame * 0.45f - carve * 0.95f +
			      grain * 0.10f;
		c = vmul(v3(0.40f, 0.38f, 0.44f), 1 + grain * 0.8f);
		c = vlerp(c, v3(0.75f, 0.56f, 0.28f), frame * 0.8f);	/* gilded frame */
		r.albedo.px[i] = argb(vmul(c, 1 - 0.55f * carve), 1);
		r.gloss[i] = (0.75f + 0.25f * frame) * (1 - 0.7f * carve);
		glow->px[i] = argb(vlerp(v3(0, 0, 0), v3(1, 0.66f, 0.20f), light), 1);
	}
	return r;
}

static struct relief granite(struct pm_app *a)
{
	const uint32_t n = 256;
	struct relief r = relief_new(a, n, n);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = (float)(i % n) / (float)n * 4, y = (float)(i / n) / (float)n * 4;
		float grain = pm_fbm(x * 8, y * 8, 32, 4, 81), big = pm_fbm(x, y, 4, 4, 83);
		float fy = fractf(y * 0.5f), joint = smooth(0.008f, 0.03f, fminf(fy, 1 - fy));
		vec3 c = vlerp(v3(0.48f, 0.42f, 0.38f), v3(0.68f, 0.60f, 0.52f), satf(0.5f + big));

		r.height[i] = joint * 0.7f + grain * 0.13f + big * 0.25f;
		r.albedo.px[i] = argb(vmul(c, (1 + grain * 0.8f) * (0.4f + 0.6f * joint)), 1);
		r.gloss[i] = 0.45f * joint;
	}
	return r;
}

/* =============================================================== geometry */

/* Height of the alcove opening at distance x from its axis. */
static float opening(float x, float half, float spring)
{
	return fabsf(x) < half ? spring + sqrtf(half * half - x * x) : 0;
}

/*
 * One wall bay with an arched alcove. The wall lies in the plane z = 0 facing
 * +z, spans x = -hw..hw and y = 0..top; the alcove goes back by `deep`.
 */
static void wall_bay(struct pm_mesh *m, float hw, float top, float half, float spring, float deep)
{
	enum { ARC = 14, SIDE = 4 };
	float xs[2 * SIDE + ARC + 1];
	uint32_t base;
	int n = 0;

	for (int i = 0; i < SIDE; i++)
		xs[n++] = lerpf(-hw, -half, (float)i / SIDE);
	for (int i = 0; i <= ARC; i++)	/* denser towards the springing */
		xs[n++] = -half * cosf(PM_PI * (float)i / ARC);
	for (int i = 1; i <= SIDE; i++)
		xs[n++] = lerpf(half, hw, (float)i / SIDE);

	for (int part = 0; part < 3; part++) {	/* left pier, over the arch, right pier */
		int i0 = part == 0 ? 0 : part == 1 ? SIDE : SIDE + ARC;
		int i1 = part == 0 ? SIDE : part == 1 ? SIDE + ARC : 2 * SIDE + ARC;
		const int rows = part == 1 ? 4 : 9;

		base = m->nv;
		for (int j = 0; j <= rows; j++) {
			for (int i = i0; i <= i1; i++) {
				float lo = part == 1 ? spring + sqrtf(fmaxf(half * half -
								      xs[i] * xs[i], 0)) : 0;
				float y = lerpf(lo, top, (float)j / (float)rows);

				pm_vert(m, v3(xs[i], y, 0), v3(0, 0, 1), xs[i] * m->uv, -y * m->uv);
			}
		}
		pm_grid(m, base, 1, (uint32_t)(i1 - i0), (uint32_t)(i1 - i0) + 1, (uint32_t)rows);
	}
	/* jambs and soffit */
	pm_patch(m, v3(-half, 0, 0), v3(0, 0, -deep), v3(0, spring, 0));
	pm_patch(m, v3(half, 0, -deep), v3(0, 0, deep), v3(0, spring, 0));
	base = m->nv;
	for (int j = 0; j < 3; j++) {
		for (int i = 0; i <= 16; i++) {
			float ang = PM_PI * (float)i / 16, z = -deep * (float)j / 2;
			vec3 e = v3(cosf(ang), sinf(ang), 0);

			pm_vert(m, v3(e.x * half, spring + e.y * half, z), vmul(e, -1),
				ang * half * m->uv, z * m->uv);
		}
	}
	pm_grid(m, base, 1, 16, 17, 2);
	pm_patch(m, v3(-half, 0, -deep), v3(2 * half, 0, 0), v3(0, opening(0, half, spring), 0));
	pm_end_chunk(m);
}

/* In tiles that repeat the vertices on their borders. */
static void vault(struct pm_mesh *m)
{
	enum { NU = 22, NV = 26, TILE_U = 11, TILE_V = 5 };
	float along[NU + 1] = { 0 };

	for (int i = 0; i <= NU; i++) {
		float a = PM_PI * (float)i / NU, b = PM_PI * (float)(i - 1) / NU;

		if (i)
			along[i] = along[i - 1] + vlen(v3((cosf(a) - cosf(b)) * HALF_W,
							  (sinf(a) - sinf(b)) * RISE, 0));
	}
	for (int j0 = 0; j0 < NV; j0 += TILE_V) {
		for (int i0 = 0; i0 < NU; i0 += TILE_U) {
			const int j1 = j0 + TILE_V < NV ? j0 + TILE_V : NV;
			const uint32_t base = m->nv;

			for (int j = j0; j <= j1; j++) {
				float z = Z_BACK + BAY * NUM_BAYS * (float)j / NV;

				for (int i = i0; i <= i0 + TILE_U; i++) {
					float ang = PM_PI * (float)i / NU;

					pm_vert(m, v3(cosf(ang) * HALF_W, SPRING + sinf(ang) * RISE, z),
						v3(-cosf(ang) / HALF_W, -sinf(ang) / RISE, 0),
						z * m->uv, along[i] * m->uv);
				}
			}
			/* seen from below */
			pm_grid(m, base, TILE_U + 1, (uint32_t)(j1 - j0), 1, TILE_U);
			pm_end_chunk(m);
		}
	}
}

/* Ribs carry the vault between the bays. */
static void rib(struct pm_mesh *m, float z)
{
	const int seg = 26;
	const float d = 0.32f, t = 0.38f;

	for (int side = 0; side < 3; side++) {
		uint32_t base = m->nv;

		for (int j = 0; j < 2; j++) {
			for (int i = 0; i <= seg; i++) {
				float ang = PM_PI * (float)i / (float)seg;
				vec3 e = v3(cosf(ang), sinf(ang), 0);
				bool in = side == 0 || (side == 1) == (j == 0);
				float k = in ? t : 0;
				float zz = side == 0 ? (j ? -d : d) : side == 1 ? d : -d;
				vec3 p = v3(e.x * (HALF_W - k), SPRING + e.y * (RISE - k), z + zz);
				vec3 n = side == 0 ? vmul(v3(e.x / HALF_W, e.y / RISE, 0), -1) :
						     v3(0, 0, side == 1 ? 1 : -1);

				pm_vert(m, p, n, ang * 5 * m->uv, (side ? k : zz) * m->uv);
			}
		}
		pm_grid_facing(m, base, 1, (uint32_t)seg, (uint32_t)seg + 1, 1);
	}
	pm_end_chunk(m);
	for (int s = -1; s <= 1; s += 2) {	/* pilasters below */
		pm_box(m, v3((float)s * (HALF_W - t / 2), SPRING / 2, z), v3(t / 2, SPRING / 2, d));
		pm_box(m, v3((float)s * (HALF_W - 0.26f), SPRING - 0.08f, z), v3(0.32f, 0.13f, 0.46f));
		pm_box(m, v3((float)s * (HALF_W - 0.26f), 0.16f, z), v3(0.32f, 0.16f, 0.46f));
		pm_end_chunk(m);
	}
}

#define OB_Y0	0.75f
#define OB_Y1	5.35f
#define OB_Y2	6.25f
#define OB_R0	0.98f
#define OB_R1	0.66f

static void obelisk(struct pm_mesh *m)
{
	for (int f = 0; f < 4; f++) {
		const int nu = 6, nv = 18;
		uint32_t base = m->nv;
		vec3 n = vnorm(v3(0, (OB_R0 - OB_R1) / (OB_Y1 - OB_Y0), 1));
		vec3 c = vnorm(v3(0, OB_R1 / (OB_Y2 - OB_Y1), 1));

		m->m = pm_rot(PM_PI / 2 * (float)f, 0, 1, 0);
		for (int j = 0; j <= nv; j++) {
			float t = (float)j / (float)nv, r = lerpf(OB_R0, OB_R1, t);

			for (int i = 0; i <= nu; i++) {
				float s = (float)i / (float)nu;

				pm_vert(m, v3((s * 2 - 1) * r, lerpf(OB_Y0, OB_Y1, t), r), n, s, 1 - t);
			}
		}
		pm_grid(m, base, 1, (uint32_t)nu, (uint32_t)nu + 1, (uint32_t)nv);
		base = pm_vert(m, v3(-OB_R1, OB_Y1, OB_R1), c, 0.1f, 0.24f);
		pm_vert(m, v3(OB_R1, OB_Y1, OB_R1), c, 0.9f, 0.24f);
		pm_vert(m, v3(0, OB_Y2, 0), c, 0.5f, 0.03f);
		pm_tri(m, base, base + 1, base + 2);
		pm_end_chunk(m);
	}
	cel_mat4_identity(&m->m);
}

static void occlusion(struct pm_mesh *m)
{
	for (uint32_t i = 0; i < m->nv; i++) {
		struct pm_build_vtx *v = &m->v[i];
		float x = v->p[0], y = v->p[1], z = v->p[2], k = 1;
		float side = HALF_W - fabsf(x), r = sqrtf(x * x + z * z);

		if (fabsf(v->n[1]) < 0.5f)
			k *= 0.45f + 0.55f * smooth(0, 1.5f, y);
		if (side < 0)	/* inside an alcove */
			k *= 0.40f + 0.35f * satf(1 + side);
		if (v->n[1] > 0.7f && y < 0.05f) {
			k *= 0.35f + 0.65f * smooth(0, 1.6f, side);
			k *= 0.40f + 0.60f * smooth(2.9f, 4.0f, r);
			for (int p = 0; p < 4; p++) {
				float dx = x - pillar_at[p][0], dz = z - pillar_at[p][1];

				k *= 0.4f + 0.6f * smooth(0.8f, 1.7f, sqrtf(dx * dx + dz * dz));
			}
		}
		v->c = argb(v3(k, k, k), 1);
	}
}

struct tangents {
	const struct pm_build_vtx *v;
	struct { vec3 t, b; } *at;
};

/* Accumulate dP/ds and dP/dt per vertex. */
static void add_tangents(void *arg, const uint32_t idx[3])
{
	struct tangents *k = arg;
	const struct pm_build_vtx *v[3] = { &k->v[idx[0]], &k->v[idx[1]], &k->v[idx[2]] };
	vec3 e1 = v3(v[1]->p[0] - v[0]->p[0], v[1]->p[1] - v[0]->p[1], v[1]->p[2] - v[0]->p[2]);
	vec3 e2 = v3(v[2]->p[0] - v[0]->p[0], v[2]->p[1] - v[0]->p[1], v[2]->p[2] - v[0]->p[2]);
	float s1 = v[1]->t[0] - v[0]->t[0], t1 = v[1]->t[1] - v[0]->t[1];
	float s2 = v[2]->t[0] - v[0]->t[0], t2 = v[2]->t[1] - v[0]->t[1];
	float det = s1 * t2 - s2 * t1, inv = fabsf(det) > 1e-9f ? 1 / det : 0;
	vec3 t = vmul(vsub(vmul(e1, t2), vmul(e2, t1)), inv);
	vec3 u = vmul(vsub(vmul(e2, s1), vmul(e1, s2)), inv);

	for (int i = 0; i < 3; i++) {
		k->at[idx[i]].t = vadd(k->at[idx[i]].t, t);
		k->at[idx[i]].b = vadd(k->at[idx[i]].b, u);
	}
}

static void put4(float to[3][4], uint32_t lane, vec3 v)
{
	to[0][lane] = v.x;
	to[1][lane] = v.y;
	to[2][lane] = v.z;
}

/* Tangents orthogonalised against the normals. Chunks are complete, so nv is a multiple of 4. */
static struct basis4 *tangent_basis(struct pm_app *a, const struct pm_mesh *m)
{
	struct basis4 *b = pm_alloc(a, m->nv / 4 * sizeof(*b));
	struct tangents k = { .v = m->v, .at = calloc(m->nv, sizeof(*k.at)) };

	if (!k.at)
		pm_die(a, "out of memory");
	pm_each_tri(m, add_tangents, &k);
	for (uint32_t i = 0; i < m->nv; i++) {
		const struct pm_build_vtx *v = &m->v[i];
		vec3 n = v3(v->n[0], v->n[1], v->n[2]), t = k.at[i].t, u = k.at[i].b;

		put4(b[i / 4].p, i % 4, v3(v->p[0], v->p[1], v->p[2]));
		put4(b[i / 4].n, i % 4, n);
		put4(b[i / 4].t, i % 4, vnorm(vmad(t, n, -vdot(t, n))));
		put4(b[i / 4].b, i % 4, vnorm(vmad(u, n, -vdot(u, n))));
	}
	free(k.at);
	return b;
}

/* ================================================================ shadows */

static void caster_init(struct pm_app *a, struct caster *c, const struct pm_mesh *m)
{
	struct { float p[3], w; } *vb;

	c->np = m->nv;
	c->nt = m->ni / 3;
	c->p = pm_alloc(a, c->np * sizeof(*c->p));
	c->tri = pm_alloc(a, c->nt * sizeof(*c->tri));
	c->edge = pm_alloc(a, c->nt * 3 / 2 * sizeof(*c->edge));
	c->lit = pm_alloc(a, c->nt);
	c->idx = pm_alloc(a, (c->nt * 6 + c->nt * 3 / 2 * 6) * sizeof(*c->idx));
	c->vb = pm_buffer(a, c->np * 2 * sizeof(*vb), CEL_BUF_VRAM_LOW);
	vb = cel_buffer_map(c->vb);
	for (uint32_t i = 0; i < c->np; i++) {
		const float *p = m->v[i].p;

		c->p[i] = v3(p[0], p[1], p[2]);
		for (uint32_t w = 0; w < 2; w++, vb++) {
			memcpy(vb->p, p, sizeof(vb->p));
			vb->w = w ? 0 : 1;
		}
	}
	memcpy(c->tri, m->i, m->ni * sizeof(*m->i));
	for (uint32_t t = 0; t < c->nt; t++) {
		for (int k = 0; k < 3; k++) {
			uint16_t x = c->tri[t][k], y = c->tri[t][(k + 1) % 3];
			bool found = false;

			for (uint32_t e = 0; e < c->ne && !found; e++) {
				if (c->edge[e].a == y && c->edge[e].b == x) {
					c->edge[e].t1 = (uint16_t)t;
					found = true;
				}
			}
			if (found)
				continue;
			if (c->ne == c->nt * 3 / 2)
				pm_die(a, "shadow caster is not closed");
			c->edge[c->ne].a = x;
			c->edge[c->ne].b = y;
			c->edge[c->ne++].t0 = (uint16_t)t;
		}
	}
}

/* light is in the caster's object space. Returns the number of indices. */
static uint32_t caster_volume(struct caster *c, vec3 light, uint32_t *verts)
{
	uint16_t *o = c->idx;

	*verts = 0;

#define NEAR(v)	((uint16_t)((v) * 2))
#define FAR(v)	((uint16_t)((v) * 2 + 1))
	for (uint32_t t = 0; t < c->nt; t++) {
		const uint16_t *i = c->tri[t];
		vec3 n = vcross(vsub(c->p[i[1]], c->p[i[0]]), vsub(c->p[i[2]], c->p[i[0]]));

		c->lit[t] = vdot(n, vsub(light, c->p[i[0]])) > 0;
		if (!c->lit[t])
			continue;
		*o++ = NEAR(i[0]);
		*o++ = NEAR(i[1]);
		*o++ = NEAR(i[2]);
		*o++ = FAR(i[2]);
		*o++ = FAR(i[1]);
		*o++ = FAR(i[0]);
		*verts += 6;
	}
	for (uint32_t e = 0; e < c->ne; e++) {
		bool l0 = c->lit[c->edge[e].t0], l1 = c->lit[c->edge[e].t1];
		uint16_t x = l0 ? c->edge[e].a : c->edge[e].b, y = l0 ? c->edge[e].b : c->edge[e].a;

		if (l0 == l1)
			continue;
		*o++ = NEAR(x);
		*o++ = FAR(x);
		*o++ = FAR(y);
		*o++ = NEAR(x);
		*o++ = FAR(y);
		*o++ = NEAR(y);
		*verts += 4;
	}
#undef NEAR
#undef FAR
	return (uint32_t)(o - c->idx);
}

/* A prism or cone frustum with shared vertices, closed at both ends. */
static void hull(struct pm_mesh *m, const float (*ring)[2], int rings, int sides, float phase, float tip)
{
	uint32_t base = m->nv, top;

	for (int r = 0; r < rings; r++) {
		for (int i = 0; i < sides; i++) {
			float ang = PM_TAU * (float)i / (float)sides + phase;

			pm_vert(m, v3(cosf(ang) * ring[r][0], ring[r][1], -sinf(ang) * ring[r][0]),
				v3(0, 1, 0), 0, 0);
		}
	}
	for (uint32_t r = 0; r + 1 < (uint32_t)rings; r++) {
		for (uint32_t i = 0; i < (uint32_t)sides; i++) {
			uint32_t j = (i + 1) % (uint32_t)sides, s = (uint32_t)sides;
			uint32_t v = base + r * s;

			pm_tri(m, v + i, v + j, v + s + j);
			pm_tri(m, v + i, v + s + j, v + s + i);
		}
	}
	for (uint32_t i = 1; i + 1 < (uint32_t)sides; i++)
		pm_tri(m, base, base + i + 1, base + i);
	top = base + (uint32_t)((rings - 1) * sides);
	uint32_t apex = pm_vert(m, v3(0, tip, 0), v3(0, 1, 0), 0, 0);

	for (uint32_t i = 0; i < (uint32_t)sides; i++)
		pm_tri(m, top + i, top + (i + 1) % (uint32_t)sides, apex);
}

/* ================================================================= states */

#define NORMAL(s)	((s) | CEL_RC_EXPAND_NORMAL)

/* albedo * primary * relief * 2, where relief is lit from a fixed tangent-space side */
static const cel_rc_desc rc_ambient = {
	.num_stages = 2,
	.stage[0].rgb = { .a = NORMAL(CEL_RC_TEX0), .b = NORMAL(CEL_RC_CONST0),
			  .out_ab = CEL_RC_SPARE0, .dot_ab = true },
	.stage[1].rgb = { .a = CEL_RC_SPARE0, .b = CEL_RC_PRIMARY, .out_ab = CEL_RC_SPARE0,
			  .scale = CEL_RC_SCALE_2 },
	.a = CEL_RC_SPARE0, .b = CEL_RC_TEX1,
	.color0 = 0xff9a3ae0,
};

/* rgb += albedo * light * 2, scaled by destination alpha */
static const cel_rc_desc rc_color = {
	.num_stages = 1,
	.stage[0].rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_CONST0, .out_ab = CEL_RC_SPARE0,
			  .scale = CEL_RC_SCALE_2 },
	.a = CEL_RC_ONE, .b = CEL_RC_SPARE0,
};

/* s = N.H, then (2 s^2 - 1)^2 * gloss * primary: about the 14th power */
static const cel_rc_desc rc_gloss = {
	.num_stages = 2,
	.stage[0].rgb = { .a = NORMAL(CEL_RC_TEX0), .b = NORMAL(CEL_RC_TEX1),
			  .out_ab = CEL_RC_SPARE0, .dot_ab = true,
			  .c = CEL_RC_TEX0 | CEL_RC_ALPHA, .d = CEL_RC_PRIMARY, .out_cd = CEL_RC_SPARE1 },
	.stage[1].rgb = { .a = CEL_RC_SPARE0, .b = CEL_RC_SPARE0, .out_ab = CEL_RC_SPARE0,
			  .bias = true, .scale = CEL_RC_SCALE_2 },
	.a = CEL_RC_E_TIMES_F, .b = CEL_RC_SPARE1, .e = CEL_RC_SPARE0, .f = CEL_RC_SPARE0,
};

static const cel_stencil unshadowed = {
	.enable = true, .func = NV_CMP_EQUAL, .ref = 0, .read_mask = 0xff,
	.fail = NV_STENCIL_KEEP, .zfail = NV_STENCIL_KEEP, .zpass = NV_STENCIL_KEEP,
};

static const struct pm_state *volume_state(struct pm_app *a, cel_cull_mode cull, uint32_t zfail)
{
	return pm_state(a, &(cel_state_desc){
		.depth = CEL_DEPTH_LESS_NOWRITE, .cull = cull, .color_write_disable = CEL_NO_COLOR,
		.stencil = { .enable = true, .func = NV_CMP_ALWAYS, .read_mask = 0xff,
			     .write_mask = 0xff, .fail = NV_STENCIL_KEEP, .zfail = zfail,
			     .zpass = NV_STENCIL_KEEP },
	});
}

static void bake_material(struct pm_app *a, struct chamber *c, enum material id, struct relief r,
			  float strength)
{
	cel_texture *normal = pm_texture(a, pm_normal_map(r.height, r.gloss, r.w, r.h, strength),
					 PM_TEX_NORMAL);
	cel_texture *albedo = pm_texture(a, r.albedo, PM_TEX_DXT1);
	cel_state_desc d = {
		.combiner = &rc_ambient, .tex = { normal, albedo }, .depth = CEL_DEPTH_LEQUAL,
		.cull = CEL_CULL_BACK, .lighting = true, .normalize = true,
		.color_material = CEL_CM_AMBIENT | CEL_CM_DIFFUSE,
	};

	c->ambient[id] = pm_state(a, &d);
	d = (cel_state_desc){
		.combiner = &cel_rc_dot3_diffuse, .tex = { normal, a->norm_cube },
		.depth = CEL_DEPTH_LEQUAL_NOWRITE, .cull = CEL_CULL_BACK, .stencil = unshadowed,
		.blend = CEL_BLEND(NV_BLEND_DST_ALPHA, NV_BLEND_ZERO),
		.color_write_disable = CEL_NO_RGB,
	};
	c->diffuse[id] = pm_state(a, &d);
	d.combiner = &rc_gloss;
	d.blend = CEL_BLEND_ADD;
	d.color_write_disable = CEL_NO_ALPHA;
	c->gloss[id] = pm_state(a, &d);
	d.combiner = &rc_color;
	d.blend = CEL_BLEND_DST_ALPHA_ADD;
	d.tex[0] = albedo;
	d.tex[1] = NULL;
	c->color[id] = pm_state(a, &d);
}

static void *dot3_init(struct pm_app *a)
{
	struct chamber *c = pm_alloc(a, sizeof(*c));
	cel_texture *att2, *att1, *glow;
	struct pm_img runes;
	struct pm_mesh m;
	int err;

	/* walls with alcoves, vault, end walls */
	pm_mesh_init(&m, 0.75f, 0.30f);
	for (int b = 0; b < NUM_BAYS; b++) {
		float z = Z_BACK + BAY * ((float)b + 0.5f);

		m.m = pm_mul(pm_trans(-HALF_W, 0, z), pm_rot(PM_PI / 2, 0, 1, 0));
		wall_bay(&m, BAY / 2, SPRING, 1.65f, 2.1f, 1.3f);
		m.m = pm_mul(pm_trans(HALF_W, 0, z), pm_rot(-PM_PI / 2, 0, 1, 0));
		wall_bay(&m, BAY / 2, SPRING, 1.65f, 2.1f, 1.3f);
	}
	m.m = pm_trans(0, 0, Z_BACK);
	wall_bay(&m, HALF_W, SPRING + RISE, 2.6f, 2.9f, 1.6f);
	cel_mat4_identity(&m.m);
	pm_patch(&m, v3(HALF_W, 0, -Z_BACK - 2), v3(-2 * HALF_W, 0, 0), v3(0, SPRING + RISE, 0));
	pm_end_chunk(&m);
	vault(&m);
	occlusion(&m);
	c->basis[MASONRY] = tangent_basis(a, &m);
	c->mesh[MASONRY] = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	pm_mesh_init(&m, 0.75f, 0.32f);
	m.tile = 6;
	pm_patch(&m, v3(-HALF_W - 1.3f, 0, 11), v3(2 * HALF_W + 2.6f, 0, 0), v3(0, 0, -25.6f));
	occlusion(&m);
	c->basis[BRONZE] = tangent_basis(a, &m);
	c->mesh[BRONZE] = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	pm_mesh_init(&m, 0, 1);
	obelisk(&m);
	c->basis[MONOLITH] = tangent_basis(a, &m);
	c->mesh[MONOLITH] = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	/* ribs, pillars, dais */
	pm_mesh_init(&m, 0.7f, 0.5f);
	for (int b = 0; b <= NUM_BAYS; b++)
		rib(&m, Z_BACK + BAY * (float)b + (b == 0 ? 0.33f : 0));
	{
		static const float dais[][2] = {
			{ 3.0f, 0 }, { 3.0f, 0.2f }, { 2.95f, 0.25f }, { 2.45f, 0.25f },
			{ 2.45f, 0.45f }, { 2.40f, 0.5f }, { 1.9f, 0.5f }, { 1.9f, 0.70f },
			{ 1.85f, 0.75f }, { 1.2f, 0.75f }, { 0.4f, 0.75f },
		};
		static const float pillar[][2] = {
			{ 0.92f, 0 }, { 0.92f, 0.18f }, { 0.84f, 0.26f }, { 0.84f, 0.36f },
			{ PILLAR_R + 0.04f, 0.5f }, { PILLAR_R, 0.6f }, { PILLAR_R, 1.4f },
			{ PILLAR_R, 2.2f }, { PILLAR_R, 3.0f }, { PILLAR_R, 3.8f }, { PILLAR_R, 4.5f },
			{ PILLAR_R + 0.1f, 4.6f }, { PILLAR_R + 0.1f, 4.75f }, { PILLAR_R, 4.85f },
			{ PILLAR_R + 0.08f, 5.1f }, { 0.95f, 5.5f }, { 0.95f, 8.0f },
		};

		pm_lathe(&m, dais, PM_COUNT(dais), 40, 6, 0.5f);
		pm_end_chunk(&m);
		for (int p = 0; p < 4; p++) {
			m.m = pm_trans(pillar_at[p][0], 0, pillar_at[p][1]);
			pm_lathe(&m, pillar, PM_COUNT(pillar), 24, 2, 0.5f);
			pm_end_chunk(&m);
		}
		cel_mat4_identity(&m.m);
	}
	occlusion(&m);
	c->basis[GRANITE] = tangent_basis(a, &m);
	c->mesh[GRANITE] = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	for (int k = 0; k < NUM_MAT; k++) {
		if (c->mesh[k].nc > MAX_CHUNKS)
			pm_die(a, "too many chunks");
		for (int i = 0; i < NUM_LIGHTS; i++) {
			c->off[i][k] = c->light_half;
			c->light_half += (c->mesh[k].nv * (uint32_t)sizeof(struct light_vtx) + 31) & ~31u;
		}
	}
	c->light_vb = pm_buffer(a, c->light_half * 2, CEL_BUF_VRAM_LOW);

	pm_mesh_init(&m, 0, 1);
	pm_sphere(&m, 0.13f, 14, 10);
	c->orb = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	/*
	 * Shadow casters sit a little inside what they stand for. That keeps the
	 * lit cap behind the visible surface without polygon offset, whose slope
	 * term would push edge-on volume faces past the far plane.
	 */
	pm_mesh_init(&m, 0, 1);
	m.list = true;
	hull(&m, (const float[][2]){ { OB_R0 * 1.41421f - 0.03f, OB_Y0 - 0.3f },
				     { OB_R0 * 1.41421f - 0.03f, OB_Y0 },
				     { OB_R1 * 1.41421f - 0.03f, OB_Y1 } },
	     3, 4, PM_PI / 4, OB_Y2 - 0.04f);
	caster_init(a, &c->stone, &m);
	pm_mesh_free(&m);
	pm_mesh_init(&m, 0, 1);
	m.list = true;
	for (int p = 0; p < 4; p++) {
		const float r = PILLAR_R * 0.97f;

		m.m = pm_trans(pillar_at[p][0], 0, pillar_at[p][1]);
		hull(&m, (const float[][2]){ { r, -0.2f }, { r, 8.6f } }, 2, 16, 0, 8.7f);
	}
	caster_init(a, &c->pillars, &m);
	pm_mesh_free(&m);

	bake_material(a, c, MASONRY, masonry(a), 5.5f);
	bake_material(a, c, BRONZE, bronze(a), 4.2f);
	bake_material(a, c, MONOLITH, monolith(a, &runes), 3.6f);
	bake_material(a, c, GRANITE, granite(a), 1.6f);
	glow = pm_texture(a, runes, PM_TEX_DXT1);

	err = cel_texture_create_attenuation_2d(a->dev, 128, &att2);
	pm_keep_tex(a, att2, err);
	err = cel_texture_create_attenuation_1d(a->dev, 128, &att1);
	pm_keep_tex(a, att1, err);
	c->falloff = pm_state(a, &(cel_state_desc){
		.combiner = &cel_rc_atten_2d1d, .tex = { att2, att1 },
		.sampler = { { .wrap_s = CEL_WRAP_CLAMP, .wrap_t = CEL_WRAP_CLAMP, .matrix = true },
			     { .wrap_s = CEL_WRAP_CLAMP, .wrap_t = CEL_WRAP_CLAMP, .matrix = true } },
		.depth = CEL_DEPTH_LEQUAL_NOWRITE, .cull = CEL_CULL_BACK, .stencil = unshadowed,
		.color_write_disable = CEL_NO_RGB,
	});
	c->vol_back = volume_state(a, CEL_CULL_FRONT, NV_STENCIL_INCR_WRAP);
	c->vol_front = volume_state(a, CEL_CULL_BACK, NV_STENCIL_DECR_WRAP);

	c->runes = pm_state(a, &(cel_state_desc){
		.tex = { glow }, .blend = CEL_BLEND_ADD, .depth = CEL_DEPTH_LEQUAL_NOWRITE,
		.cull = CEL_CULL_BACK,
	});
	c->s_orb = pm_state(a, &(cel_state_desc){ .depth = CEL_DEPTH_LEQUAL, .cull = CEL_CULL_BACK });
	c->s_glow = pm_state(a, &(cel_state_desc){
		.tex = { a->glow }, .blend = CEL_BLEND_ADD, .depth = CEL_DEPTH_LEQUAL_NOWRITE,
		PM_GLOW_TEST,
	});
	c->s_star = pm_state(a, &(cel_state_desc){
		.tex = { a->star }, .blend = CEL_BLEND_ADD, .depth = CEL_DEPTH_LEQUAL_NOWRITE,
		PM_GLOW_TEST,
	});
	return c;
}

/* ================================================================== frame */

static void lights_at(float t, struct point l[NUM_LIGHTS])
{
	float a0 = 2.55f + t * 0.55f, a1 = 0.62f - t * 0.42f, a2 = t * 0.5f;

	l[0] = (struct point){
		.pos = { 3.1f * cosf(a0), 2.0f + 0.5f * sinf(t * 0.9f), 1.2f + 3.1f * sinf(a0) },
		.color = { 0.86f, 0.46f, 0.15f }, .radius = 10.5f,
	};
	l[1] = (struct point){
		.pos = { 3.0f * cosf(a1), 3.4f + 0.5f * sinf(t * 0.7f + 1), 1.4f + 2.8f * sinf(a1) },
		.color = { 0.09f, 0.50f, 0.86f }, .radius = 10,
	};
	l[2] = (struct point){
		.pos = { 1.3f * sinf(a2) - 0.8f, 2.7f + 0.3f * sinf(t * 1.1f), -9.2f },
		.color = { 0.85f, 0.07f, 0.07f }, .radius = 10.5f,
	};
}

static __m128 dot4(const __m128 v[3], const float m[3][4])
{
	return _mm_add_ps(_mm_add_ps(_mm_mul_ps(v[0], _mm_load_ps(m[0])), _mm_mul_ps(v[1], _mm_load_ps(m[1]))),
			  _mm_mul_ps(v[2], _mm_load_ps(m[2])));
}

/* Four of a, b, c, d side by side to four abcd. */
static inline void transpose_pi16(__m64 a, __m64 b, __m64 c, __m64 d, __m64 out[4])
{
	const __m64 ab0 = _mm_unpacklo_pi16(a, b), ab2 = _mm_unpackhi_pi16(a, b);
	const __m64 cd0 = _mm_unpacklo_pi16(c, d), cd2 = _mm_unpackhi_pi16(c, d);

	out[0] = _mm_unpacklo_pi32(ab0, cd0);
	out[1] = _mm_unpackhi_pi32(ab0, cd0);
	out[2] = _mm_unpacklo_pi32(ab2, cd2);
	out[3] = _mm_unpackhi_pi32(ab2, cd2);
}

typedef __m64 m64_store __attribute__((aligned(4), may_alias));

/*
 * Tangent-space light and half vectors of n vertices, four at a time. MMX packs
 * the results, so nothing in here may touch the x87 stack: keep it separate.
 */
static __attribute__((noinline)) void light_vectors(struct light_vtx *v, const struct basis4 *b, uint32_t n,
						    vec3 light, vec3 eye, const struct point *l)
{
	const __m128 zero = _mm_setzero_ps(), one = _mm_set1_ps(1), tiny = _mm_set1_ps(1e-6f);
	const __m128 ls = _mm_set1_ps(L_SCALE), hs = _mm_set1_ps(H_SCALE);
	const __m128 inv_r2 = _mm_set1_ps(1 / (l->radius * l->radius));
	const __m128 lp[3] = { _mm_set1_ps(light.x), _mm_set1_ps(light.y), _mm_set1_ps(light.z) };
	const __m128 ep[3] = { _mm_set1_ps(eye.x), _mm_set1_ps(eye.y), _mm_set1_ps(eye.z) };
	const __m128 rgb[3] = { _mm_set1_ps(l->color.x * 0.9f * 255), _mm_set1_ps(l->color.y * 0.9f * 255),
				_mm_set1_ps(l->color.z * 0.9f * 255) };
	const __m64 none = _mm_setzero_si64(), opaque = _mm_set1_pi16(255);

	for (; n; n -= 4, b++, v += 4) {
		__m128 d[3], e[3], d2, e2, f, lt, lb, ln, ht, hb, hn;
		__m64 lo[4], ho[4], co[4];

		for (int i = 0; i < 3; i++) {
			const __m128 p = _mm_load_ps(b->p[i]);

			d[i] = _mm_sub_ps(lp[i], p);
			e[i] = _mm_sub_ps(ep[i], p);
		}
		d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(d[0], d[0]), _mm_mul_ps(d[1], d[1])), _mm_mul_ps(d[2], d[2]));
		e2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(e[0], e[0]), _mm_mul_ps(e[1], e[1])), _mm_mul_ps(e[2], e[2]));
		lt = dot4(d, b->t);
		lb = dot4(d, b->b);
		ln = dot4(d, b->n);
		/* gloss fades with distance and is off on surfaces facing away */
		f = _mm_max_ps(_mm_sub_ps(one, _mm_mul_ps(d2, inv_r2)), zero);
		f = _mm_and_ps(f, _mm_cmpgt_ps(ln, zero));
		d2 = pm_rsqrt4(_mm_add_ps(d2, tiny));
		e2 = pm_rsqrt4(_mm_add_ps(e2, tiny));
		ht = _mm_add_ps(_mm_mul_ps(lt, d2), _mm_mul_ps(dot4(e, b->t), e2));
		hb = _mm_add_ps(_mm_mul_ps(lb, d2), _mm_mul_ps(dot4(e, b->b), e2));
		hn = _mm_add_ps(_mm_mul_ps(ln, d2), _mm_mul_ps(dot4(e, b->n), e2));

		transpose_pi16(_mm_cvtps_pi16(_mm_mul_ps(lt, ls)), _mm_cvtps_pi16(_mm_mul_ps(lb, ls)),
			       _mm_cvtps_pi16(_mm_mul_ps(ln, ls)), none, lo);
		transpose_pi16(_mm_cvtps_pi16(_mm_mul_ps(ht, hs)), _mm_cvtps_pi16(_mm_mul_ps(hb, hs)),
			       _mm_cvtps_pi16(_mm_mul_ps(hn, hs)), none, ho);
		transpose_pi16(_mm_cvtps_pi16(_mm_mul_ps(f, rgb[2])), _mm_cvtps_pi16(_mm_mul_ps(f, rgb[1])),
			       _mm_cvtps_pi16(_mm_mul_ps(f, rgb[0])), opaque, co);
		for (int i = 0; i < 4; i++) {
			*(m64_store *)v[i].l = lo[i];
			*(m64_store *)v[i].h = ho[i];
			v[i].c = (uint32_t)_mm_cvtsi64_si32(_mm_packs_pu16(co[i], none));
		}
	}
	_mm_empty();
}

/* Does the light's sphere touch the box? */
static bool in_reach(const struct pm_chunk *c, vec3 light, float radius)
{
	const vec3 d = v3(fmaxf(fabsf(light.x - c->mid.x) - c->half.x, 0),
			  fmaxf(fabsf(light.y - c->mid.y) - c->half.y, 0),
			  fmaxf(fabsf(light.z - c->mid.z) - c->half.z, 0));

	return vdot(d, d) < radius * radius;
}

/* Cull the chunks of mesh k against light i and get its vectors for the rest on the way. */
static void stream_light(struct pm_app *a, struct chamber *c, int i, int k, vec3 light, vec3 eye,
			 const struct point *l)
{
	const struct pm_gmesh *g = &c->mesh[k];
	const uint32_t to = c->off[i][k] + (a->frame & 1) * c->light_half;
	uint8_t *lit = c->lit[i][k];

	for (uint32_t n = 0; n < g->nc; n++)
		lit[n] = c->seen[k][n] && in_reach(&g->chunk[n], light, l->radius);
	for (uint32_t n = 0; n < g->nc; n++) {
		const uint32_t first = g->chunk[n].v0;
		uint32_t count = 0, off;

		if (!lit[n])
			continue;
		for (; n < g->nc && lit[n]; n++)	/* neighbours are contiguous */
			count += g->chunk[n].nv;
		light_vectors(pm_stream(a, count * sizeof(struct light_vtx), &off), &c->basis[k][first / 4],
			      count, light, eye, l);
		pm_copy(a, c->light_vb, to + first * sizeof(struct light_vtx), off,
			count * sizeof(struct light_vtx));
	}
}

/* Screen rectangle of what a light can reach: its bounding box, cut at the chamber's walls. */
static void light_scissor(struct pm_app *a, const struct point *l)
{
	const vec3 lo = v3(fmaxf(l->pos.x - l->radius, -HALF_W - 1.3f), fmaxf(l->pos.y - l->radius, 0),
			   fmaxf(l->pos.z - l->radius, Z_BACK - 1.6f));
	const vec3 hi = v3(fminf(l->pos.x + l->radius, HALF_W + 1.3f), fminf(l->pos.y + l->radius, SPRING + RISE),
			   fminf(l->pos.z + l->radius, -Z_BACK - 2));
	const cel_mat4 vp = pm_mul(a->proj, a->view);
	int rect[4];

	if (pm_box_rect(a, &vp, vmul(vadd(lo, hi), 0.5f), vmul(vsub(hi, lo), 0.5f), rect))
		pm_scissor(a, rect[0], rect[1], rect[2], rect[3]);
	else
		pm_scissor(a, 0, 0, 0, 0);
}

/*
 * Every light hangs below the tip of the obelisk, so its true shadow ends in a
 * loose triangle up on the vault, cut off from the rest and easily taken for a
 * rendering fault. Returns the vertical scale of the caster, about the foot of
 * the obelisk, whose shadow ends where the vault springs. l is in world space.
 */
static float relic_height(const cel_mat4 *spin, vec3 l)
{
	static const vec3 top[] = {
		{ 0, OB_Y2, 0 }, { OB_R1, OB_Y1, OB_R1 }, { OB_R1, OB_Y1, -OB_R1 },
		{ -OB_R1, OB_Y1, OB_R1 }, { -OB_R1, OB_Y1, -OB_R1 },
	};
	float s = 1;

	for (uint32_t i = 0; i < PM_COUNT(top); i++) {
		const vec3 p = pm_point(spin, top[i]);
		const float dx = p.x - l.x, dz = p.z - l.z;
		/* how many times farther than p the ray meets a wall */
		const float kx = ((dx < 0 ? -HALF_W : HALF_W) - l.x) / (fabsf(dx) < 1e-3f ? 1e-3f : dx);
		const float kz = ((dz < 0 ? Z_BACK : Z_BACK + BAY * NUM_BAYS) - l.z) /
				 (fabsf(dz) < 1e-3f ? 1e-3f : dz);
		const float k = fmaxf(1, fminf(fabsf(kx), fabsf(kz)));

		s = fminf(s, (l.y + (SPRING - l.y) / k - OB_Y0) / (p.y - OB_Y0));
	}
	return fmaxf(s, 0.1f);
}

static void draw_volume(struct pm_app *a, struct chamber *c, struct caster *k, const cel_mat4 *mv,
			vec3 light)
{
	const float l[3] = { light.x, light.y, light.z };
	uint32_t verts, n = caster_volume(k, light, &verts);
	cel_mat4 far;

	/* Finite: w stays 1, which real NV11 silicon needs. */
	cel_mat4_shadow_extrude(&far, l, 40);
	far = pm_mul(*mv, far);
	cel_matrix(a->cb, CEL_MAT_MV0, mv);
	cel_matrix(a->cb, CEL_MAT_MV1, &far);
	pm_attrs_off(a);
	pm_attr(a, CEL_ATTR_POS, k->vb, 0, 16, CEL_F32x3);
	pm_attr(a, CEL_ATTR_WEIGHT, k->vb, 12, 16, CEL_F32x1);
	for (int i = 0; i < 2; i++) {
		pm_bind(a, i ? c->vol_front : c->vol_back);
		cel_draw_idx16(a->cb, CEL_TRIS, k->idx, n);
		pm_count_draw(a, n / 3, verts, n);
	}
}

static void dot3_frame(struct pm_app *a, void *priv)
{
	static const char *const pass_name[NUM_LIGHTS][5] = {
		{ "amber: shadow volumes", "amber: falloff", "amber: N.L", "amber: albedo", "amber: gloss" },
		{ "cyan: shadow volumes", "cyan: falloff", "cyan: N.L", "cyan: albedo", "cyan: gloss" },
		{ "crimson: shadow volumes", "crimson: falloff", "crimson: N.L", "crimson: albedo",
		  "crimson: gloss" },
	};
	struct chamber *c = priv;
	const float t = a->t;
	const cel_mat4 spin = pm_rot(0.62f + t * 0.16f, 0, 1, 0);
	const cel_mat4 unspin = pm_rot(-0.62f - t * 0.16f, 0, 1, 0);
	cel_mat4 model[NUM_MAT], mv[NUM_MAT];
	struct point l[NUM_LIGHTS];
	cel_mat4 vp;
	cel_light accent[4];

	pm_camera(a, v3(1.7f + 0.4f * sinf(t * 0.3f), 2.15f, 9.9f), v3(-0.45f, 3.05f, -1), 0, 60, 0.15f, 0);
	a->weighting = true;
	lights_at(t, l);
	for (int i = 0; i < NUM_MAT; i++) {
		if (i == MONOLITH)
			model[i] = spin;
		else
			cel_mat4_identity(&model[i]);
		mv[i] = pm_mul(a->view, model[i]);
		vp = pm_mul(a->proj, mv[i]);
		for (uint32_t k = 0; k < c->mesh[i].nc; k++)
			c->seen[i][k] = pm_box_visible(&vp, c->mesh[i].chunk[k].mid, c->mesh[i].chunk[k].half);
	}

	pm_pass(a, "ambient + 4 T&L accents", PM_CW | PM_ZR | PM_ZW, 4.5f);
	/* The copies go first: they are long done when the first light needs them. */
	for (int i = 0; i < NUM_LIGHTS; i++)
		for (int k = 0; k < NUM_MAT; k++)
			stream_light(a, c, i, k, k == MONOLITH ? pm_point(&unspin, l[i].pos) : l[i].pos,
				     k == MONOLITH ? pm_point(&unspin, a->eye) : a->eye, &l[i]);
	pm_clear(a, CEL_CLEAR_ALL, 0xff000000);
	accent[0] = pm_dir_light(&a->view, v3(0.2f, -1, -0.5f), v3(0.10f, 0.13f, 0.24f));
	accent[1] = pm_point_light(&a->view, v3(-6.6f, 1.2f, 2), v3(0.8f, 0.36f, 0.10f), 4);
	accent[2] = pm_point_light(&a->view, v3(6.6f, 1.2f, -4), v3(0.75f, 0.36f, 0.12f), 4);
	accent[3] = pm_point_light(&a->view, v3(-6.6f, 1.2f, -4), v3(0.45f, 0.2f, 0.75f), 4);
	pm_lights(a, 4, accent);
	cel_scene_ambient(a->cb, 0.15f, 0.12f, 0.17f);
	for (int k = 0; k < NUM_MAT; k++) {
		cel_matrix(a->cb, CEL_MAT_MV0, &mv[k]);
		pm_bind(a, c->ambient[k]);
		pm_bind_mesh(a, &c->mesh[k], PM_LIT | PM_COLOR | PM_UV1);
		pm_draw_visible(a, &c->mesh[k], c->seen[k]);
	}
	a->active_lights = 4 + NUM_LIGHTS;

	for (int i = 0; i < NUM_LIGHTS; i++) {
		pm_pass(a, pass_name[i][0], PM_ZR | PM_ZW, 0);
		light_scissor(a, &l[i]);
		if (i)	/* the first light finds it clear */
			pm_clear(a, CEL_CLEAR_STENCIL, 0);
		draw_volume(a, c, &c->pillars, &a->view, l[i].pos);
		{
			const float h = relic_height(&spin, l[i].pos);
			const cel_mat4 squash = pm_mul(pm_trans(0, OB_Y0 * (1 - h), 0), pm_scale(1, h, 1));
			const cel_mat4 m = pm_mul(mv[MONOLITH], squash);
			vec3 at = pm_point(&unspin, l[i].pos);

			at.y = (at.y - OB_Y0 * (1 - h)) / h;
			draw_volume(a, c, &c->stone, &m, at);
		}

		pm_pass(a, pass_name[i][1], PM_CW | PM_ZR, 2);
		light_scissor(a, &l[i]);
		pm_bind(a, c->falloff);
		for (int k = 0; k < NUM_MAT; k++) {
			const float p[3] = { l[i].pos.x, l[i].pos.y, l[i].pos.z };
			cel_mat4 xy, z;

			cel_mat4_attenuation_xy(&xy, p, l[i].radius);
			cel_mat4_attenuation_z(&z, p, l[i].radius);
			xy = pm_mul(xy, model[k]);
			z = pm_mul(z, model[k]);
			cel_matrix(a->cb, CEL_MAT_TEX0, &xy);
			cel_matrix(a->cb, CEL_MAT_TEX1, &z);
			cel_matrix(a->cb, CEL_MAT_MV0, &mv[k]);
			pm_bind_mesh(a, &c->mesh[k], PM_POS0 | PM_POS1);
			pm_draw_visible(a, &c->mesh[k], c->lit[i][k]);
		}

		for (int stage = 2; stage < 5; stage++) {
			const struct pm_state **st = stage == 2 ? c->diffuse : stage == 3 ? c->color : c->gloss;
			const uint32_t stride = sizeof(struct light_vtx);

			pm_pass(a, pass_name[i][stage], PM_CW | PM_CR | PM_ZR, stage == 3 ? 0.7f : 8);
			light_scissor(a, &l[i]);
			for (int k = 0; k < NUM_MAT; k++) {
				cel_matrix(a->cb, CEL_MAT_MV0, &mv[k]);
				pm_bind(a, st[k]);
				cel_set_combiner_colors(a->cb, argb(l[i].color, 1), 0);
				pm_bind_mesh(a, &c->mesh[k], PM_UV0);
				if (stage != 3) {
					uint32_t off = c->off[i][k] + (a->frame & 1) * c->light_half;

					pm_attr(a, CEL_ATTR_TEX1, c->light_vb,
						off + (stage == 2 ? offsetof(struct light_vtx, l) :
								    offsetof(struct light_vtx, h)),
						stride, CEL_S16x3);
					if (stage == 4)
						pm_attr(a, CEL_ATTR_COLOR, c->light_vb,
							off + offsetof(struct light_vtx, c), stride, CEL_ARGB8);
				}
				pm_draw_visible(a, &c->mesh[k], c->lit[i][k]);
			}
		}
	}

	pm_pass(a, "runes, orbs, glows", PM_CW | PM_CR | PM_ZR, 3);
	{
		float p = 0.82f + 0.18f * sinf(t * 1.8f);

		cel_matrix(a->cb, CEL_MAT_MV0, &mv[MONOLITH]);
		pm_bind(a, c->runes);
		pm_color(a, v3(p, p, p));
		pm_draw(a, &c->mesh[MONOLITH], PM_UV0);
	}
	for (int i = 0; i < NUM_LIGHTS; i++) {
		cel_mat4 m = pm_mul(a->view, pm_trans(l[i].pos.x, l[i].pos.y, l[i].pos.z));

		cel_matrix(a->cb, CEL_MAT_MV0, &m);
		pm_bind(a, c->s_orb);
		pm_color(a, vlerp(l[i].color, v3(1, 1, 1), 0.75f));
		pm_draw(a, &c->orb, PM_POS);
	}
	cel_matrix(a->cb, CEL_MAT_MV0, &a->view);
	{
		struct pm_sprite halo[NUM_LIGHTS * 14], star[NUM_LIGHTS];
		uint32_t n = 0;

		for (int i = 0; i < NUM_LIGHTS; i++) {
			halo[n++] = (struct pm_sprite){ .pos = l[i].pos, .size = 1.5f,
							.color = glow_argb(vmul(l[i].color, 0.55f)) };
			halo[n++] = (struct pm_sprite){ .pos = l[i].pos, .size = 0.5f,
							.color = glow_argb(l[i].color) };
			star[i] = (struct pm_sprite){
				.pos = l[i].pos, .size = 1.1f, .angle = 0.2f,
				.color = glow_argb(vlerp(l[i].color, v3(1, 1, 1), 0.3f)) };
		}
		for (int k = 1; k <= 12; k++) {	/* the trails they leave */
			struct point past[NUM_LIGHTS];

			lights_at(t - 0.045f * (float)k, past);
			for (int i = 0; i < NUM_LIGHTS; i++)
				halo[n++] = (struct pm_sprite){
					.pos = past[i].pos, .size = 0.20f - 0.012f * (float)k,
					.color = glow_argb(vmul(l[i].color, 0.55f - 0.04f * (float)k)),
				};
		}
		pm_bind(a, c->s_glow);
		pm_draw_batch(a, pm_sprite_batch(a, &a->view, halo, n));
		pm_bind(a, c->s_star);
		pm_draw_batch(a, pm_sprite_batch(a, &a->view, star, NUM_LIGHTS));
	}
}

const struct pm_scene pm_scene_dot3 = {
	.title = "DOT3 RELIC CHAMBER",
	.file = "scene2_dot3_chamber",
	.tech = "PER-PIXEL DOT3 + 2D/1D FALLOFF + STENCIL SHADOW VOLUMES",
	.hero_time = 0.4f,
	.init = dot3_init,
	.frame = dot3_frame,
};
