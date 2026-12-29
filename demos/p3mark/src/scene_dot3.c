/* SPDX-License-Identifier: MIT */
/*
 * Scene 2: DOT3 Relic Chamber.
 *
 * One ambient pass primes depth. Its light never moves, so relief and T&L accents
 * are in the texture and in the vertex colours. Then:
 *
 *   shadows  stencil volumes of all three lights at once. Every light owns a few
 *            stencil bits; volumes that may overlap get different ones, so faces can
 *            be counted modulo two: INVERT, front and back faces in one draw, no
 *            clear between lights. Counting is z-pass, which gets by without caps,
 *            and z-fail for volumes that the eye is in. Every silhouette vertex
 *            exists twice in video memory with weights 1 and 0, and modelview 1
 *            pushes the second copy away from the light. The CPU only writes indices.
 *   light    one pass each, with both general combiners and the final one full:
 *            rgb += (N.L + (N.H)^n) * albedo * light * falloff
 *            L and falloff travel in the primary colour, H in the secondary one.
 *
 * Only the volumes are drawn with vertex weighting. That rounds their depth
 * differently, which is harmless: casters sit well inside what they stand for.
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
 * Tangent-space unit vectors, packed for EXPAND_NORMAL. The mesh is fine enough
 * for the combiners to do without a normalisation cube map.
 */
struct light_vtx {
	uint32_t l;	/* to the light; alpha = falloff */
	uint32_t h;	/* half vector */
};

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
	struct caster stone, pillar;
	const struct pm_state *ambient[NUM_MAT], *light[NUM_MAT];
	const struct pm_state *vol_zpass, *vol_zfail, *runes, *s_orb, *s_glow, *s_star;
	cel_buffer *light_vb;		/* light_vtx in video memory, two frames */
	uint32_t light_half;
	float shine[NUM_MAT];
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
#define NUM_PILLARS	4
#define BURIED		0.5f		/* the dais covers the foot of the obelisk up to here */

static const float pillar_at[NUM_PILLARS][2] = { { -3.9f, 3.0f }, { 3.9f, 3.0f }, { -3.9f, -4.6f }, { 3.9f, -4.6f } };

/* ============================================================ relief maps */

struct relief {
	uint32_t w, h;
	float *height;
	struct pm_img albedo;	/* also how much it shines, times .shine */
	float bumps, shine;
};

static struct relief relief_new(struct pm_app *a, uint32_t w, uint32_t h, float bumps, float shine)
{
	return (struct relief){ .w = w, .h = h, .height = pm_alloc(a, w * h * sizeof(float)),
				.albedo = pm_img_new(w, h), .bumps = bumps, .shine = shine };
}

/* Bevelled ashlar with chipped edges and tooling marks. */
static struct relief masonry(struct pm_app *a)
{
	const uint32_t n = 512;
	struct relief r = relief_new(a, n, n, 5.5f, 0.20f);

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
	}
	return r;
}

/* Square bronze plates, hammered, with a rim and four rivets. */
static struct relief bronze(struct pm_app *a)
{
	const uint32_t n = 512;
	struct relief r = relief_new(a, n, n, 4.2f, 0.55f);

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
	struct relief r = relief_new(a, w, h, 3.6f, 0.60f);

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
		glow->px[i] = argb(vlerp(v3(0, 0, 0), v3(1, 0.66f, 0.20f), light), 1);
	}
	return r;
}

static struct relief granite(struct pm_app *a)
{
	const uint32_t n = 256;
	struct relief r = relief_new(a, n, n, 1.6f, 0.32f);

	for (uint32_t i = 0; i < n * n; i++) {
		float x = (float)(i % n) / (float)n * 4, y = (float)(i / n) / (float)n * 4;
		float grain = pm_fbm(x * 8, y * 8, 32, 4, 81), big = pm_fbm(x, y, 4, 4, 83);
		float fy = fractf(y * 0.5f), joint = smooth(0.008f, 0.03f, fminf(fy, 1 - fy));
		vec3 c = vlerp(v3(0.48f, 0.42f, 0.38f), v3(0.68f, 0.60f, 0.52f), satf(0.5f + big));

		r.height[i] = joint * 0.7f + grain * 0.13f + big * 0.25f;
		r.albedo.px[i] = argb(vmul(c, (1 + grain * 0.8f) * (0.4f + 0.6f * joint)), 1);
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
			for (int p = 0; p < NUM_PILLARS; p++) {
				float dx = x - pillar_at[p][0], dz = z - pillar_at[p][1];

				k *= 0.4f + 0.6f * smooth(0.8f, 1.7f, sqrtf(dx * dx + dz * dz));
			}
		}
		v->c = argb(v3(k, k, k), 1);
	}
}

struct accent { bool sun; vec3 at, color; float reach; };	/* at: position, or where it shines */

static const struct accent accent[4] = {
	{ true, { 0.2f, -1, -0.5f }, { 0.10f, 0.13f, 0.24f }, 0 },
	{ false, { -6.6f, 1.2f, 2 }, { 0.8f, 0.36f, 0.10f }, 4 },
	{ false, { 6.6f, 1.2f, -4 }, { 0.75f, 0.36f, 0.12f }, 4 },
	{ false, { -6.6f, 1.2f, -4 }, { 0.45f, 0.2f, 0.75f }, 4 },
};
static const vec3 ambient = { 0.15f, 0.12f, 0.17f };

/* Turn the occlusion in the vertex colours of an immobile mesh into light. */
static void accents(struct pm_mesh *m)
{
	for (uint32_t i = 0; i < m->nv; i++) {
		struct pm_build_vtx *v = &m->v[i];
		const vec3 p = v3(v->p[0], v->p[1], v->p[2]), n = v3(v->n[0], v->n[1], v->n[2]);
		vec3 sum = ambient;

		for (uint32_t k = 0; k < PM_COUNT(accent); k++) {
			const struct accent *l = &accent[k];

			sum = vadd(sum, l->sun ? pm_shade_dir(n, l->at, l->color) :
						 pm_shade_point(p, n, l->at, l->color, l->reach));
		}
		v->c = argb(vscale(sum, rgb(v->c)), 1);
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

/*
 * light is in the caster's object space. Returns the number of indices. The caps are
 * the lit faces and their extruded copies. Without the near one, edges buried in the
 * floor or above the vault are left out, too: nobody sees the faces they make.
 */
static uint32_t caster_volume(struct caster *c, vec3 light, bool near_cap, bool far_cap, uint32_t *verts)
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
		for (int k = 0; near_cap && k < 3; k++)
			*o++ = NEAR(i[k]);
		for (int k = 2; far_cap && k >= 0; k--)
			*o++ = FAR(i[k]);
		*verts += near_cap * 3 + far_cap * 3;
	}
	for (uint32_t e = 0; e < c->ne; e++) {
		bool l0 = c->lit[c->edge[e].t0], l1 = c->lit[c->edge[e].t1];
		uint16_t x = l0 ? c->edge[e].a : c->edge[e].b, y = l0 ? c->edge[e].b : c->edge[e].a;

		if (l0 == l1 || (!near_cap && (fmaxf(c->p[x].y, c->p[y].y) < BURIED ||
					       fminf(c->p[x].y, c->p[y].y) > SPRING + RISE)))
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

/*
 * TEX0 = normals, TEX1 = albedo and gloss in one, primary = L and falloff,
 * secondary = H, CONST0 = light, CONST1 = its highlight. With s = N.H the highlight
 * is 2 s (2 s - 1) - 1, which reaches zero 36 degrees off and half its height at 24.
 * Blending multiplies everything by the falloff.
 */
static const cel_rc_desc rc_light = {
	.num_stages = 2,
	.stage[0].rgb = { .a = NORMAL(CEL_RC_TEX0), .b = NORMAL(CEL_RC_PRIMARY), .out_ab = CEL_RC_SPARE0,
			  .c = NORMAL(CEL_RC_TEX0), .d = NORMAL(CEL_RC_SECONDARY), .out_cd = CEL_RC_SPARE1,
			  .dot_ab = true, .dot_cd = true },
	.stage[1] = {
		.rgb = { .a = CEL_RC_SPARE0, .b = CEL_RC_TEX1, .out_ab = CEL_RC_SPARE0,
			 .c = CEL_RC_TEX1, .d = CEL_RC_CONST1, .out_cd = CEL_RC_SPARE1,
			 .scale = CEL_RC_SCALE_2 },
		.alpha = { .a = NORMAL(CEL_RC_SPARE1), .b = CEL_RC_SPARE1, .out_ab = CEL_RC_SPARE1,
			   .bias = true, .scale = CEL_RC_SCALE_2 },
	},
	.a = CEL_RC_CONST0, .b = CEL_RC_SPARE0,
	.d = CEL_RC_E_TIMES_F, .e = CEL_RC_SPARE1 | CEL_RC_ALPHA, .f = CEL_RC_SPARE1,
	.g = CEL_RC_PRIMARY | CEL_RC_ALPHA,
};

static cel_stencil volume_stencil(uint32_t zfail, uint32_t zpass, uint8_t bit)
{
	return (cel_stencil){ .enable = true, .func = NV_CMP_ALWAYS, .read_mask = 0xff, .write_mask = bit,
			      .fail = NV_STENCIL_KEEP, .zfail = zfail, .zpass = zpass };
}

/* read_mask: the bits of the light. */
static const cel_stencil unshadowed = {
	.enable = true, .func = NV_CMP_EQUAL, .ref = 0, .read_mask = 0xff,
	.fail = NV_STENCIL_KEEP, .zfail = NV_STENCIL_KEEP, .zpass = NV_STENCIL_KEEP,
};

static const struct pm_state *volume_state(struct pm_app *a, uint32_t zfail, uint32_t zpass)
{
	return pm_state(a, &(cel_state_desc){
		.depth = CEL_DEPTH_LESS_NOWRITE, .color_write_disable = CEL_NO_COLOR,
		.stencil = volume_stencil(zfail, zpass, 0xff),
	});
}

/* The albedo as the ambient pass sees it: relief lit from a fixed tangent-space side. */
static struct pm_img ambient_map(struct pm_img albedo, struct pm_img normal)
{
	const vec3 side = v3(0.21f, -0.545f, 0.757f);
	struct pm_img img = pm_img_new(albedo.w, albedo.h);

	for (uint32_t i = 0; i < img.w * img.h; i++) {
		const vec3 n = vsub(vmul(rgb(normal.px[i]), 2), v3(1, 1, 1));

		img.px[i] = argb(vmul(rgb(albedo.px[i]), satf(vdot(n, side))), 1);
	}
	return img;
}

static void bake_material(struct pm_app *a, struct chamber *c, enum material id, struct relief r)
{
	const struct pm_img relief = pm_normal_map(r.height, NULL, r.w, r.h, r.bumps);
	cel_texture *prelit = pm_texture(a, ambient_map(r.albedo, relief), PM_TEX_DXT1);
	/* rough stone and hammered metal hide what the compression does to normals */
	cel_texture *normal = pm_texture(a, relief, PM_TEX_NORMAL | PM_TEX_DXT1);
	cel_texture *albedo = pm_texture(a, r.albedo, PM_TEX_DXT1);
	const bool turns = id == MONOLITH;	/* the accents have to be live there */

	c->shine[id] = r.shine;
	c->ambient[id] = pm_state(a, &(cel_state_desc){
		.combiner = &pm_rc_lit2x, .tex = { prelit }, .sampler[0].min = PM_BILINEAR,
		.depth = CEL_DEPTH_LEQUAL, .cull = CEL_CULL_BACK, .lighting = turns, .normalize = turns,
		.color_material = turns ? CEL_CM_AMBIENT | CEL_CM_DIFFUSE : 0,
	});
	c->light[id] = pm_state(a, &(cel_state_desc){
		.combiner = &rc_light, .tex = { normal, albedo },
		.sampler = { { .min = PM_BILINEAR }, { .min = PM_BILINEAR } },
		.depth = CEL_DEPTH_LEQUAL_NOWRITE, .cull = CEL_CULL_BACK, .stencil = unshadowed,
		.blend = CEL_BLEND_ALPHA_ADD, .secondary_color = true,
		.alpha_func = NV_CMP_GREATER, .alpha_ref = 1,
	});
}

static void *dot3_init(struct pm_app *a)
{
	struct chamber *c = pm_alloc(a, sizeof(*c));
	cel_texture *glow;
	struct pm_img runes;
	struct pm_mesh m;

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
	accents(&m);
	c->basis[MASONRY] = tangent_basis(a, &m);
	c->mesh[MASONRY] = pm_upload(a, &m, CEL_BUF_VRAM_LOW);

	pm_mesh_init(&m, 0.75f, 0.32f);
	m.tile = 6;
	pm_patch(&m, v3(-HALF_W - 1.3f, 0, 11), v3(2 * HALF_W + 2.6f, 0, 0), v3(0, 0, -25.6f));
	occlusion(&m);
	accents(&m);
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
		for (int p = 0; p < NUM_PILLARS; p++) {
			m.m = pm_trans(pillar_at[p][0], 0, pillar_at[p][1]);
			pm_lathe(&m, pillar, PM_COUNT(pillar), 24, 2, 0.5f);
			pm_end_chunk(&m);
		}
		cel_mat4_identity(&m.m);
	}
	occlusion(&m);
	accents(&m);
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
	hull(&m, (const float[][2]){ { PILLAR_R * 0.97f, -0.1f }, { PILLAR_R * 0.97f, SPRING + RISE + 0.1f } },
	     2, 16, 0, SPRING + RISE + 0.15f);
	caster_init(a, &c->pillar, &m);
	pm_mesh_free(&m);

	bake_material(a, c, MASONRY, masonry(a));
	bake_material(a, c, BRONZE, bronze(a));
	bake_material(a, c, MONOLITH, monolith(a, &runes));
	bake_material(a, c, GRANITE, granite(a));
	glow = pm_texture(a, runes, PM_TEX_DXT1);

	c->vol_zpass = volume_state(a, NV_STENCIL_KEEP, NV_STENCIL_INVERT);
	c->vol_zfail = volume_state(a, NV_STENCIL_INVERT, NV_STENCIL_KEEP);

	c->runes = pm_state(a, &(cel_state_desc){
		.tex = { glow }, .sampler[0].min = PM_BILINEAR, .blend = CEL_BLEND_ADD,
		.depth = CEL_DEPTH_LEQUAL_NOWRITE, PM_GLOW_TEST,
		.cull = CEL_CULL_BACK,
	});
	c->s_orb = pm_state(a, &(cel_state_desc){ .depth = CEL_DEPTH_LEQUAL, .cull = CEL_CULL_BACK });
	c->s_glow = pm_state(a, &(cel_state_desc){
		.tex = { a->glow }, .sampler[0].min = PM_BILINEAR, .blend = CEL_BLEND_ADD, .depth = CEL_DEPTH_LEQUAL_NOWRITE,
		PM_GLOW_TEST,
	});
	c->s_star = pm_state(a, &(cel_state_desc){
		.tex = { a->star }, .sampler[0].min = PM_BILINEAR, .blend = CEL_BLEND_ADD, .depth = CEL_DEPTH_LEQUAL_NOWRITE,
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

/* Four bytes b, g, r, a from floats 0..255, for each of four vertices. */
static inline void pack4(__m128 r, __m128 g, __m128 b, __m128 a, __m64 *lo, __m64 *hi)
{
	const __m64 br = _mm_packs_pu16(_mm_cvtps_pi16(b), _mm_cvtps_pi16(r));	/* bbbb rrrr */
	const __m64 ga = _mm_packs_pu16(_mm_cvtps_pi16(g), _mm_cvtps_pi16(a));
	const __m64 bg = _mm_unpacklo_pi8(br, ga), ra = _mm_unpackhi_pi8(br, ga);

	*lo = _mm_unpacklo_pi16(bg, ra);
	*hi = _mm_unpackhi_pi16(bg, ra);
}

typedef __m64 m64_store __attribute__((aligned(4), may_alias));

/* Vertices whose vectors are computed at a time: 4 KB with their frames, a quarter of L1. */
#define EYE_TILE	64u

/* Unit vectors to the eye in tangent space, x[4] y[4] z[4]: the same for every light. */
struct eye4 {
	_Alignas(16) float v[3][4];
};

/* Of n vertices, four at a time; end is where the frames of the chunk stop. */
static void eye_vectors(struct eye4 *o, const struct basis4 *b, uint32_t n, const struct basis4 *end, vec3 eye)
{
	const __m128 ep[3] = { _mm_set1_ps(eye.x), _mm_set1_ps(eye.y), _mm_set1_ps(eye.z) };
	const __m128 tiny = _mm_set1_ps(1e-6f);

	for (; n; n -= 4, b++, o++) {
		__m128 e[3], k;

		if (end - b > 2)
			for (size_t line = 0; line < sizeof(*b); line += 32)
				_mm_prefetch((const char *)(b + 2) + line, _MM_HINT_NTA);
		for (int i = 0; i < 3; i++)
			e[i] = _mm_sub_ps(ep[i], _mm_load_ps(b->p[i]));
		k = _mm_add_ps(_mm_add_ps(_mm_mul_ps(e[0], e[0]), _mm_mul_ps(e[1], e[1])), _mm_mul_ps(e[2], e[2]));
		k = pm_rsqrt4(_mm_add_ps(k, tiny));
		_mm_store_ps(o->v[0], _mm_mul_ps(dot4(e, b->t), k));
		_mm_store_ps(o->v[1], _mm_mul_ps(dot4(e, b->b), k));
		_mm_store_ps(o->v[2], _mm_mul_ps(dot4(e, b->n), k));
	}
}

/*
 * Tangent-space light and half vectors of n vertices, four at a time. Returns
 * whether any of them gets light. MMX packs the results, so nothing in here may
 * touch the x87 stack: keep it separate.
 */
static __attribute__((noinline)) bool light_vectors(struct light_vtx *v, const struct basis4 *b, const struct eye4 *eye,
						    uint32_t n, vec3 light, float radius)
{
	const __m128 zero = _mm_setzero_ps(), one = _mm_set1_ps(1), tiny = _mm_set1_ps(1e-6f);
	const __m128 half = _mm_set1_ps(127.5f), full = _mm_set1_ps(255), inv_r2 = _mm_set1_ps(1 / (radius * radius));
	const __m128 lp[3] = { _mm_set1_ps(light.x), _mm_set1_ps(light.y), _mm_set1_ps(light.z) };
	const __m128 terminator = _mm_set1_ps(8);
	__m128 any = zero;

	for (; n; n -= 4, b++, eye++, v += 4) {
		__m128 d[3], d2, h2, f, lt, lb, ln, ht, hb, hn;
		__m64 l0, l1, h0, h1;

		for (int i = 0; i < 3; i++)
			d[i] = _mm_sub_ps(lp[i], _mm_load_ps(b->p[i]));
		d2 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(d[0], d[0]), _mm_mul_ps(d[1], d[1])), _mm_mul_ps(d[2], d[2]));
		f = _mm_max_ps(_mm_sub_ps(one, _mm_mul_ps(d2, inv_r2)), zero);
		d2 = pm_rsqrt4(_mm_add_ps(d2, tiny));
		lt = _mm_mul_ps(dot4(d, b->t), d2);
		lb = _mm_mul_ps(dot4(d, b->b), d2);
		ln = _mm_mul_ps(dot4(d, b->n), d2);
		/* surfaces that face away are dark, whatever their relief says */
		f = _mm_mul_ps(f, _mm_min_ps(_mm_max_ps(_mm_mul_ps(ln, terminator), zero), one));
		any = _mm_or_ps(any, _mm_cmpgt_ps(f, zero));

		ht = _mm_add_ps(lt, _mm_load_ps(eye->v[0]));
		hb = _mm_add_ps(lb, _mm_load_ps(eye->v[1]));
		hn = _mm_add_ps(ln, _mm_load_ps(eye->v[2]));
		h2 = pm_rsqrt4(_mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(ht, ht), _mm_mul_ps(hb, hb)),
						     _mm_mul_ps(hn, hn)), tiny));
		h2 = _mm_mul_ps(h2, half);
		pack4(_mm_add_ps(_mm_mul_ps(lt, half), half), _mm_add_ps(_mm_mul_ps(lb, half), half),
		      _mm_add_ps(_mm_mul_ps(ln, half), half), _mm_mul_ps(f, full), &l0, &l1);
		pack4(_mm_add_ps(_mm_mul_ps(ht, h2), half), _mm_add_ps(_mm_mul_ps(hb, h2), half),
		      _mm_add_ps(_mm_mul_ps(hn, h2), half), full, &h0, &h1);
		*(m64_store *)&v[0] = _mm_unpacklo_pi32(l0, h0);
		*(m64_store *)&v[1] = _mm_unpackhi_pi32(l0, h0);
		*(m64_store *)&v[2] = _mm_unpacklo_pi32(l1, h1);
		*(m64_store *)&v[3] = _mm_unpackhi_pi32(l1, h1);
	}
	_mm_empty();
	return _mm_movemask_ps(any) != 0;
}

/* Does the light's sphere touch the box? */
static bool in_reach(const struct pm_chunk *c, vec3 light, float radius)
{
	const vec3 d = v3(fmaxf(fabsf(light.x - c->mid.x) - c->half.x, 0),
			  fmaxf(fabsf(light.y - c->mid.y) - c->half.y, 0),
			  fmaxf(fabsf(light.z - c->mid.z) - c->half.z, 0));

	return vdot(d, d) < radius * radius;
}

/*
 * Vectors of mesh k for all lights, a tile at a time so that its frames are fetched
 * once and what depends on the eye alone is computed once. Chunks that a light does not reach drop out on the way. light and eye are
 * in object space.
 */
static void stream_lights(struct pm_app *a, struct chamber *c, int k, const vec3 light[NUM_LIGHTS], vec3 eye,
			  const struct point *l)
{
	const struct pm_gmesh *g = &c->mesh[k];
	const uint32_t size = sizeof(struct light_vtx);
	struct light_vtx *v[NUM_LIGHTS];
	uint32_t from[NUM_LIGHTS];

	for (int i = 0; i < NUM_LIGHTS; i++)
		v[i] = pm_stream(a, g->nv * size, &from[i]);
	for (uint32_t n = 0; n < g->nc; n++) {
		const struct pm_chunk *u = &g->chunk[n];
		const uint32_t end = u->v0 + u->nv;
		const struct basis4 *b = c->basis[k];
		bool near[NUM_LIGHTS], any = false;
		struct eye4 to_eye[EYE_TILE / 4];

		for (int i = 0; i < NUM_LIGHTS; i++) {
			near[i] = c->seen[k][n] && in_reach(u, light[i], l[i].radius);
			any |= near[i];
			c->lit[i][k][n] = false;
		}
		for (uint32_t at = u->v0; any && at < end; at += EYE_TILE) {
			const uint32_t count = end - at < EYE_TILE ? end - at : EYE_TILE;

			eye_vectors(to_eye, &b[at / 4], count, &b[end / 4], eye);
			for (int i = 0; i < NUM_LIGHTS; i++)
				if (near[i])
					c->lit[i][k][n] |= light_vectors(&v[i][at], &b[at / 4], to_eye, count,
									 light[i], l[i].radius);
		}
	}
	for (int i = 0; i < NUM_LIGHTS; i++) {
		const uint32_t to = c->off[i][k] + (a->frame & 1) * c->light_half;
		const uint8_t *lit = c->lit[i][k];

		for (uint32_t n = 0; n < g->nc; n++) {
			const uint32_t first = g->chunk[n].v0 * size;
			uint32_t bytes = 0;

			for (; n < g->nc && lit[n]; n++)	/* neighbours are contiguous */
				bytes += g->chunk[n].nv * size;
			if (bytes)
				pm_copy(a, c->light_vb, to + first, from[i] + first, bytes);
		}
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

/* What a caster looks like from above, relative to a light. */
struct plan {
	vec3 at;
	float radius;
	float dist, dir, width;		/* to its axis; angles, width to either side */
	uint32_t bit;
};

static struct plan plan_of(vec3 l, vec3 at, float radius)
{
	const float dx = at.x - l.x, dz = at.z - l.z, dist = sqrtf(dx * dx + dz * dz);

	return (struct plan){ .at = at, .radius = radius, .dist = dist, .dir = atan2f(dz, dx),
			      .width = asinf(fminf(radius / fmaxf(dist, 1e-3f), 1)) };
}

static float angle_between(float a, float b)
{
	const float d = fmodf(fabsf(a - b), PM_TAU);

	return d > PM_PI ? PM_TAU - d : d;
}

/* Is p, or anything within `margin` of it, in the shadow or the caster? */
static bool plan_covers(const struct plan *k, vec3 l, vec3 p, float margin)
{
	const float dx = p.x - l.x, dz = p.z - l.z, dist = sqrtf(dx * dx + dz * dz);

	return dist + margin > k->dist - k->radius &&
	       (dist <= margin || angle_between(atan2f(dz, dx), k->dir) < k->width + asinf(fminf(margin / dist, 1)));
}

/* Horizontal distance from the light to where the shadow has left the chamber for good. */
static float plan_exit(const struct plan *k, vec3 l)
{
	float far = 0;

	for (int i = -2; i <= 2; i++) {
		const float a = k->dir + k->width * (float)i / 2, cs = cosf(a), sn = sinf(a);
		const float kx = ((cs < 0 ? -HALF_W - 1.4f : HALF_W + 1.4f) - l.x) / (fabsf(cs) < 1e-3f ? 1e-3f : cs);
		const float kz = ((sn < 0 ? Z_BACK - 1.7f : Z_BACK + BAY * NUM_BAYS + 0.1f) - l.z) /
				 (fabsf(sn) < 1e-3f ? 1e-3f : sn);

		far = fmaxf(far, fminf(fabsf(kx), fabsf(kz)));
	}
	return far * 1.1f;	/* room corners between the five directions */
}

/*
 * One volume into one stencil bit. An upright caster reaches from the floor to the
 * vault, and so does its shadow, wherever the light: extruded sideways only, it is
 * two walls in the chamber and nothing outside.
 */
static void draw_volume(struct pm_app *a, struct chamber *c, struct caster *k, const struct plan *p,
			const cel_mat4 *mv, vec3 world_light, vec3 light, float reach, bool upright, uint8_t bit)
{
	const bool inside = plan_covers(p, world_light, a->eye, 0.35f);
	const float exit = plan_exit(p, world_light), far = fminf(exit, reach);
	const float l[3] = { light.x, light.y, light.z };
	const uint32_t invert = NV_STENCIL_INVERT, keep = NV_STENCIL_KEEP;
	const cel_stencil st = volume_stencil(inside ? invert : keep, inside ? keep : invert, bit);
	uint32_t verts, n = caster_volume(k, light, inside, inside || far < exit, &verts);
	cel_mat4 extrude;

	/* Finite: w stays 1, which real NV11 silicon needs. */
	cel_mat4_shadow_extrude(&extrude, l, far / fmaxf(p->dist - p->radius, 0.05f));
	if (upright) {
		extrude.m[5] = 1;
		extrude.m[7] = 0;
	}
	extrude = pm_mul(*mv, extrude);
	cel_matrix(a->cb, CEL_MAT_MV0, mv);
	cel_matrix(a->cb, CEL_MAT_MV1, &extrude);
	pm_attrs_off(a);
	pm_attr(a, CEL_ATTR_POS, k->vb, 0, 16, CEL_F32x3);
	pm_attr(a, CEL_ATTR_WEIGHT, k->vb, 12, 16, CEL_F32x1);
	pm_bind(a, inside ? c->vol_zfail : c->vol_zpass);
	pm_stencil(a, &st);
	cel_draw_idx16(a->cb, CEL_TRIS, k->idx, n);
	pm_count_draw(a, n / 3, verts, n);
}

/*
 * The volumes of all lights. Two of the same light can only meet if their casters
 * overlap in its eyes, so each takes the lowest bit that none it overlaps has.
 * mask[i] receives the bits of light i.
 */
static void draw_shadows(struct pm_app *a, struct chamber *c, const struct point *l, const cel_mat4 *spin,
			 const cel_mat4 *unspin, const cel_mat4 *stone_mv, uint8_t mask[NUM_LIGHTS])
{
	uint32_t shift = 0;

	for (int i = 0; i < NUM_LIGHTS; i++) {
		struct plan p[NUM_PILLARS + 1];
		uint32_t used = 0;

		light_scissor(a, &l[i]);
		for (uint32_t k = 0; k <= NUM_PILLARS; k++) {
			p[k] = k ? plan_of(l[i].pos, v3(pillar_at[k - 1][0], 0, pillar_at[k - 1][1]), PILLAR_R) :
				   plan_of(l[i].pos, v3(0, 0, 0), OB_R0 * 1.4143f);
			for (uint32_t taken = 0, n = 0; n <= k; n++) {
				if (n < k && angle_between(p[n].dir, p[k].dir) < p[n].width + p[k].width + 0.01f)
					taken |= 1u << p[n].bit;
				while (taken >> p[k].bit & 1)
					p[k].bit++;
			}
			if (p[k].dist - p[k].radius > l[i].radius)
				continue;	/* in the dark anyway */
			if (shift + p[k].bit > 7)
				continue;	/* the lights never ask for more than five */
			used |= 1u << p[k].bit;
			if (k) {
				const cel_mat4 mv = pm_mul(a->view, pm_trans(p[k].at.x, 0, p[k].at.z));
				const vec3 from = v3(l[i].pos.x - p[k].at.x, 4, l[i].pos.z - p[k].at.z);

				draw_volume(a, c, &c->pillar, &p[k], &mv, l[i].pos, from, l[i].radius, true,
					    (uint8_t)(1u << (shift + p[k].bit)));
			} else {
				const float h = relic_height(spin, l[i].pos);
				const cel_mat4 squash = pm_mul(pm_trans(0, OB_Y0 * (1 - h), 0), pm_scale(1, h, 1));
				const cel_mat4 mv = pm_mul(*stone_mv, squash);
				vec3 from = pm_point(unspin, l[i].pos);

				from.y = (from.y - OB_Y0 * (1 - h)) / h;
				draw_volume(a, c, &c->stone, &p[k], &mv, l[i].pos, from, l[i].radius, false,
					    (uint8_t)(1u << (shift + p[k].bit)));
			}
		}
		mask[i] = (uint8_t)(used << shift);
		while (used) {
			used >>= 1;
			shift++;
		}
	}
}

static void dot3_frame(struct pm_app *a, void *priv)
{
	static const char *const pass_name[NUM_LIGHTS] = { "amber light", "cyan light", "crimson light" };
	/* near things first: what they hide is not written */
	static const enum material order[NUM_MAT] = { GRANITE, MONOLITH, BRONZE, MASONRY };
	struct chamber *c = priv;
	const float t = a->t;
	const cel_mat4 spin = pm_rot(0.62f + t * 0.16f, 0, 1, 0);
	const cel_mat4 unspin = pm_rot(-0.62f - t * 0.16f, 0, 1, 0);
	cel_mat4 model[NUM_MAT], mv[NUM_MAT];
	struct point l[NUM_LIGHTS];
	uint8_t mask[NUM_LIGHTS] = { 0 };
	const bool shadows = a->bpp == 32;	/* they take a stencil buffer */
	cel_mat4 vp;
	cel_light live[4];

	pm_camera(a, v3(1.7f + 0.4f * sinf(t * 0.3f), 2.15f, 9.9f), v3(-0.45f, 3.05f, -1), 0, 60, 0.15f, 0);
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

	pm_pass(a, "ambient, 4 accents", PM_CW | PM_ZR | PM_ZW, 0.7f);
	pm_clear(a, CEL_CLEAR_ALL, 0xff000000);
	for (uint32_t i = 0; i < PM_COUNT(accent); i++)
		live[i] = accent[i].sun ? pm_dir_light(&a->view, accent[i].at, accent[i].color) :
					  pm_point_light(&a->view, accent[i].at, accent[i].color, accent[i].reach);
	pm_lights(a, PM_COUNT(accent), live);
	cel_scene_ambient(a->cb, ambient.x, ambient.y, ambient.z);
	for (int n = 0; n < NUM_MAT; n++) {
		const enum material k = order[n];

		cel_matrix(a->cb, CEL_MAT_MV0, &mv[k]);
		pm_bind(a, c->ambient[k]);
		pm_bind_mesh(a, &c->mesh[k], k == MONOLITH ? PM_LIT | PM_COLOR : PM_UV0 | PM_COLOR);
		pm_draw_visible(a, &c->mesh[k], c->seen[k]);
	}
	a->active_lights = PM_COUNT(accent) + NUM_LIGHTS;

	if (shadows) {
		a->weighting = true;
		pm_pass(a, "shadow volumes, 3 lights", PM_ZR | PM_ZW, 0);	/* the GPU starts on the ambient light */
		draw_shadows(a, c, l, &spin, &unspin, &mv[MONOLITH], mask);
		a->weighting = false;
	}

	for (int i = 0; i < NUM_LIGHTS; i++) {
		cel_stencil st = unshadowed;

		pm_pass(a, pass_name[i], PM_CW | PM_CR | PM_ZR, 4.7f);
		for (int k = 0; !i && k < NUM_MAT; k++) {
			vec3 at[NUM_LIGHTS];

			for (int n = 0; n < NUM_LIGHTS; n++)
				at[n] = k == MONOLITH ? pm_point(&unspin, l[n].pos) : l[n].pos;
			stream_lights(a, c, k, at, k == MONOLITH ? pm_point(&unspin, a->eye) : a->eye, l);
		}
		light_scissor(a, &l[i]);
		st.read_mask = mask[i];
		for (int n = 0; n < NUM_MAT; n++) {
			const enum material k = order[n];
			const uint32_t off = c->off[i][k] + (a->frame & 1) * c->light_half;
			const uint32_t stride = sizeof(struct light_vtx);

			cel_matrix(a->cb, CEL_MAT_MV0, &mv[k]);
			pm_bind(a, c->light[k]);
			if (shadows)
				pm_stencil(a, &st);
			pm_combiner_colors(a, argb(l[i].color, 1), argb(vmul(l[i].color, c->shine[k]), 1));
			pm_bind_mesh(a, &c->mesh[k], PM_UV0 | PM_UV1);
			pm_attr(a, CEL_ATTR_COLOR, c->light_vb, off + offsetof(struct light_vtx, l), stride, CEL_ARGB8);
			pm_attr(a, CEL_ATTR_COLOR2, c->light_vb, off + offsetof(struct light_vtx, h), stride, CEL_ARGB8);
			pm_draw_visible(a, &c->mesh[k], c->lit[i][k]);
		}
	}

	pm_pass(a, "runes, orbs, glows", PM_CW | PM_CR | PM_ZR, 1);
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
	.tech = "SINGLE-PASS DOT3 DIFFUSE + GLOSS, STENCIL SHADOW VOLUMES",
	.tech16 = "SINGLE-PASS DOT3 DIFFUSE + GLOSS, NO STENCIL, NO SHADOWS",
	.hero_time = 0.4f,
	.init = dot3_init,
	.frame = dot3_frame,
};
