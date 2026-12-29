/* SPDX-License-Identifier: MIT */
/* Mesh builder. Runs while a scene loads; frames only draw. */
#include <stdlib.h>
#include <string.h>

#include "p3mark.h"

void pm_mesh_init(struct pm_mesh *m, float cell, float uv)
{
	*m = (struct pm_mesh){ .color = 0xffffffff, .cell = cell, .uv = uv };
	cel_mat4_identity(&m->m);
}

void pm_mesh_free(struct pm_mesh *m)
{
	free(m->v);
	free(m->i);
	free(m->chunk);
	*m = (struct pm_mesh){ 0 };
}

/* Make room for one more element. */
static void *grow(void *p, uint32_t n, uint32_t *cap, size_t size)
{
	if (n < *cap)
		return p;
	*cap = *cap ? *cap * 2 : 1024;
	p = realloc(p, *cap * size);
	if (!p)
		abort();
	return p;
}

uint32_t pm_vert(struct pm_mesh *m, vec3 p, vec3 n, float s, float t)
{
	m->v = grow(m->v, m->nv, &m->capv, sizeof(*m->v));
	if (m->nv > 65535)
		abort();	/* an index would not fit the hardware */
	p = pm_point(&m->m, p);
	n = vnorm(pm_dir(&m->m, n));	/* rotations and uniform scales only */
	m->v[m->nv] = (struct pm_build_vtx){ { p.x, p.y, p.z }, { n.x, n.y, n.z }, m->color, { s, t } };
	return m->nv++;
}

static void push(struct pm_mesh *m, uint32_t v)
{
	m->i = grow(m->i, m->ni, &m->capi, sizeof(*m->i));
	m->i[m->ni++] = (uint16_t)v;
}

/*
 * Strips are joined by repeating the last and the first index, chunks as well:
 * neighbours can then be drawn as one range. A third repetition fixes the
 * parity, which decides the winding.
 */
void pm_strip(struct pm_mesh *m, const uint32_t *idx, uint32_t n, bool flip)
{
	if (m->ni) {
		push(m, m->i[m->ni - 1]);
		push(m, idx[0]);
	}
	if (m->ni == m->c_i0 + (m->nc ? 2 : 0))	/* the join belongs to neither chunk */
		m->c_i0 = m->ni;
	if ((m->ni & 1) != flip)
		push(m, idx[0]);
	for (uint32_t i = 0; i < n; i++)
		push(m, idx[i]);
}

void pm_tri(struct pm_mesh *m, uint32_t a, uint32_t b, uint32_t c)
{
	const uint32_t t[3] = { a, b, c };

	if (!m->list) {
		pm_strip(m, t, 3, false);
		return;
	}
	for (int k = 0; k < 3; k++)
		push(m, t[k]);
}

/* One column of blocks at a time, so that the row before is still cached. */
static void grid_strips(struct pm_mesh *m, uint32_t base, uint32_t du, uint32_t nu, uint32_t dv,
			uint32_t nv, uint32_t width, bool flip)
{
	uint32_t idx[2 * 1024];

	if (width >= PM_COUNT(idx) / 2)
		abort();
	for (uint32_t i0 = 0; i0 < nu; i0 += width) {
		uint32_t w = nu - i0 < width ? nu - i0 : width;

		/*
		 * Downwards: a strip then names the row it shares with the one before
		 * first in every pair, just before new vertices push it out of the cache.
		 */
		for (uint32_t j = nv; j-- > 0; ) {
			for (uint32_t i = 0; i <= w; i++) {
				idx[i * 2 + 1] = base + (i0 + i) * du + j * dv;
				idx[i * 2] = idx[i * 2 + 1] + dv;
			}
			pm_strip(m, idx, (w + 1) * 2, flip);
		}
	}
}

/* Four bytes of index for every one of vertex would be a bad trade, and so on. */
static uint32_t grid_cost(uint32_t nu, uint32_t nv, uint32_t width)
{
	uint32_t blocks = (nu + width - 1) / width, row = nu + blocks;	/* vertices */
	bool reuse = width <= PM_STRIP_WIDTH;

	return 6 * row * (reuse ? nv + 1 : 2 * nv) + nv * (2 * row + 2 * blocks);
}

void pm_grid(struct pm_mesh *m, uint32_t base, uint32_t du, uint32_t nu, uint32_t dv, uint32_t nv)
{
	uint32_t cost, best = ~0u, pick = 0;

	if (m->list) {
		for (uint32_t j = 0; j < nv; j++) {
			for (uint32_t i = 0; i < nu; i++) {
				uint32_t a = base + j * dv + i * du;

				pm_tri(m, a, a + du, a + du + dv);
				pm_tri(m, a, a + du + dv, a + dv);
			}
		}
		return;
	}
	/* Narrow blocks or, for a few long rows, whole ones; along u or along v. */
	for (uint32_t k = 0; k < 4; k++) {
		uint32_t along = k & 1 ? nv : nu, across = k & 1 ? nu : nv;

		cost = grid_cost(along, across, k & 2 ? along : PM_STRIP_WIDTH);
		if (cost < best) {
			best = cost;
			pick = k;
		}
	}
	if (pick & 1)
		grid_strips(m, base, dv, nv, du, nu, pick & 2 ? nv : PM_STRIP_WIDTH, true);
	else
		grid_strips(m, base, du, nu, dv, nv, pick & 2 ? nu : PM_STRIP_WIDTH, false);
}

void pm_grid_facing(struct pm_mesh *m, uint32_t base, uint32_t du, uint32_t nu, uint32_t dv, uint32_t nv)
{
	const struct pm_build_vtx *p = &m->v[base], *q = p + du, *r = q + dv;
	const vec3 e = v3(q->p[0] - p->p[0], q->p[1] - p->p[1], q->p[2] - p->p[2]);
	const vec3 f = v3(r->p[0] - p->p[0], r->p[1] - p->p[1], r->p[2] - p->p[2]);

	/* The first cell stands for all. */
	if (vdot(vcross(e, f), v3(p->n[0], p->n[1], p->n[2])) >= 0)
		pm_grid(m, base, du, nu, dv, nv);
	else
		pm_grid(m, base, dv, nv, du, nu);
}

/* Misses of a first-in first-out vertex cache. */
static uint32_t count_transforms(const uint16_t *idx, uint32_t n)
{
	uint32_t fifo[PM_VTX_CACHE], next = 0, misses = 0;

	memset(fifo, 0xff, sizeof(fifo));
	for (uint32_t i = 0; i < n; i++) {
		bool hit = false;

		for (uint32_t k = 0; k < PM_VTX_CACHE && !hit; k++)
			hit = fifo[k] == idx[i];
		if (hit)
			continue;
		fifo[next++ % PM_VTX_CACHE] = idx[i];
		misses++;
	}
	return misses;
}

static void count_tri(void *arg, const uint32_t v[3])
{
	(void)v;
	++*(uint32_t *)arg;
}

static void chunk_tris(const struct pm_mesh *m, const struct pm_chunk *c,
		       void (*fn)(void *arg, const uint32_t v[3]), void *arg)
{
	for (uint32_t k = 0; k + 2 < c->count; k += m->list ? 3 : 1) {
		const uint16_t *i = &m->i[c->first + k];
		const bool odd = !m->list && k & 1;
		const uint32_t v[3] = { i[0], i[odd ? 2 : 1], i[odd ? 1 : 2] };

		if (v[0] != v[1] && v[1] != v[2] && v[2] != v[0])
			fn(arg, v);
	}
}

void pm_end_chunk(struct pm_mesh *m)
{
	struct pm_chunk c;
	vec3 lo = v3(1e9f, 1e9f, 1e9f), hi = v3(-1e9f, -1e9f, -1e9f);

	if (m->ni == m->c_i0)
		return;
	if (!m->list && m->ni & 1)	/* indices travel in pairs */
		push(m, m->i[m->ni - 1]);
	while (m->nv & 3) {		/* and light vectors in fours */
		m->v = grow(m->v, m->nv, &m->capv, sizeof(*m->v));
		m->v[m->nv] = m->v[m->nv - 1];
		m->nv++;
	}
	c = (struct pm_chunk){
		.first = m->c_i0, .count = m->ni - m->c_i0, .v0 = m->c_v0, .nv = m->nv - m->c_v0,
		.xf = count_transforms(&m->i[m->c_i0], m->ni - m->c_i0),
	};
	chunk_tris(m, &c, count_tri, &c.tris);
	for (uint32_t i = c.v0; i < m->nv; i++) {
		const float *p = m->v[i].p;

		lo = v3(fminf(lo.x, p[0]), fminf(lo.y, p[1]), fminf(lo.z, p[2]));
		hi = v3(fmaxf(hi.x, p[0]), fmaxf(hi.y, p[1]), fmaxf(hi.z, p[2]));
	}
	c.mid = vmul(vadd(lo, hi), 0.5f);
	c.half = vmul(vsub(hi, lo), 0.5f);
	m->chunk = grow(m->chunk, m->nc, &m->capc, sizeof(*m->chunk));
	m->chunk[m->nc++] = c;
	m->c_i0 = m->ni;
	m->c_v0 = m->nv;
}

void pm_each_tri(const struct pm_mesh *m, void (*fn)(void *arg, const uint32_t v[3]), void *arg)
{
	for (uint32_t k = 0; k < m->nc; k++)
		chunk_tris(m, &m->chunk[k], fn, arg);
}

void pm_patch_uv(struct pm_mesh *m, vec3 o, vec3 du, vec3 dv, int nu, int nv, float s0, float t0,
		 float s1, float t1)
{
	const vec3 n = vnorm(vcross(du, dv));
	const int tu = m->tile ? m->tile : nu, tv = m->tile ? m->tile : nv;

	/* Tiles have their own borders, computed the same way on both sides. */
	for (int j0 = 0; j0 < nv; j0 += tv) {
		for (int i0 = 0; i0 < nu; i0 += tu) {
			int j1 = j0 + tv < nv ? j0 + tv : nv, i1 = i0 + tu < nu ? i0 + tu : nu;
			uint32_t base = m->nv;

			for (int j = j0; j <= j1; j++) {
				float t = (float)j / (float)nv;

				for (int i = i0; i <= i1; i++) {
					float s = (float)i / (float)nu;

					pm_vert(m, vmad(vmad(o, du, s), dv, t), n, lerpf(s0, s1, s),
						lerpf(t0, t1, t));
				}
			}
			pm_grid(m, base, 1, (uint32_t)(i1 - i0), (uint32_t)(i1 - i0) + 1,
				(uint32_t)(j1 - j0));
			if (m->tile)
				pm_end_chunk(m);
		}
	}
}

void pm_patch(struct pm_mesh *m, vec3 o, vec3 du, vec3 dv)
{
	float lu = vlen(du), lv = vlen(dv);
	int nu = m->cell > 0 ? (int)ceilf(lu / m->cell) : 1;
	int nv = m->cell > 0 ? (int)ceilf(lv / m->cell) : 1;

	pm_patch_uv(m, o, du, dv, nu < 1 ? 1 : nu, nv < 1 ? 1 : nv, 0, lv * m->uv, lu * m->uv, 0);
}

void pm_box(struct pm_mesh *m, vec3 c, vec3 h)
{
	const vec3 x = v3(2 * h.x, 0, 0), y = v3(0, 2 * h.y, 0), z = v3(0, 0, 2 * h.z);
	const vec3 nx = vmul(x, -1), nz = vmul(z, -1);
	const vec3 o = vsub(c, h), e = vadd(c, h);

	pm_patch(m, v3(o.x, o.y, e.z), x, y);		/* +z */
	pm_patch(m, v3(e.x, o.y, o.z), nx, y);		/* -z */
	pm_patch(m, v3(e.x, o.y, e.z), nz, y);		/* +x */
	pm_patch(m, v3(o.x, o.y, o.z), z, y);		/* -x */
	pm_patch(m, v3(o.x, e.y, e.z), x, nz);		/* +y */
	pm_patch(m, v3(o.x, o.y, o.z), x, z);		/* -y */
}

void pm_lathe(struct pm_mesh *m, const float (*prof)[2], int n, int seg, float srep, float trep)
{
	float along = 0;

	for (int k = 0; k + 1 < n; k++) {
		float dr = prof[k + 1][0] - prof[k][0], dy = prof[k + 1][1] - prof[k][1];
		float len = sqrtf(dr * dr + dy * dy);
		uint32_t base = m->nv;

		if (len < 1e-6f)
			continue;
		for (int j = 0; j < 2; j++) {
			/* Smooth across gentle bends, keep hard edges hard. */
			float nr = dy / len, ny = -dr / len;
			int o = j ? k + 1 : k - 1;	/* the neighbouring segment */

			if (o >= 0 && o + 1 < n) {
				float er = prof[o + 1][0] - prof[o][0];
				float ey = prof[o + 1][1] - prof[o][1];
				float el = sqrtf(er * er + ey * ey);

				if (el > 1e-6f && (dr * er + dy * ey) / (len * el) > 0.7f) {
					nr += ey / el;
					ny -= er / el;
				}
			}
			for (int i = 0; i <= seg; i++) {
				float s = (float)i / (float)seg, phi = s * PM_TAU;
				float cs = cosf(phi), sn = -sinf(phi);
				float r = prof[k + j][0];

				pm_vert(m, v3(r * cs, prof[k + j][1], r * sn),
					v3(nr * cs, ny, nr * sn), s * srep,
					-(along + (j ? len : 0)) * trep);
			}
		}
		pm_grid(m, base, 1, (uint32_t)seg, (uint32_t)seg + 1, 1);
		along += len;
	}
}

void pm_fluted(struct pm_mesh *m, float r0, float r1, float y0, float y1, int flutes, int per_flute,
	       int rings, float depth)
{
	const int seg = flutes * per_flute;
	uint32_t base = m->nv;

	for (int j = 0; j <= rings; j++) {
		float t = (float)j / (float)rings;
		/* Entasis: the shaft swells a little below the middle. */
		float r = lerpf(r0, r1, t) + (r0 - r1) * 0.35f * sinf(t * PM_PI);

		for (int i = 0; i <= seg; i++) {
			float s = (float)i / (float)seg, phi = s * PM_TAU;
			float f = PM_PI * (float)(i % per_flute) / (float)per_flute;
			float rr = r * (1 - depth * sinf(f));
			/* d(radius)/d(phi), zero on the arrises so both sides share it */
			float dr = i % per_flute ? -r * depth * cosf(f) * (float)flutes * 0.5f : 0;
			float cs = cosf(phi), sn = -sinf(phi);
			vec3 er = v3(cs, 0, sn), et = v3(sn, 0, -cs);	/* et: d(er)/d(phi) */
			vec3 n = vsub(vmul(er, rr), vmul(et, dr));

			pm_vert(m, v3(rr * cs, lerpf(y0, y1, t), rr * sn), n, s * 3,
				-t * (y1 - y0) * 0.5f);
		}
	}
	pm_grid(m, base, 1, (uint32_t)seg, (uint32_t)seg + 1, (uint32_t)rings);
}

void pm_sphere(struct pm_mesh *m, float r, int slices, int stacks)
{
	uint32_t base = m->nv;

	for (int j = 0; j <= stacks; j++) {
		float th = PM_PI * (float)j / (float)stacks;

		for (int i = 0; i <= slices; i++) {
			float s = (float)i / (float)slices, phi = s * PM_TAU;
			vec3 n = v3(sinf(th) * cosf(phi), -cosf(th), -sinf(th) * sinf(phi));

			pm_vert(m, vmul(n, r), n, s * 2, 1 - (float)j / (float)stacks);
		}
	}
	pm_grid(m, base, 1, (uint32_t)slices, (uint32_t)slices + 1, (uint32_t)stacks);
}

void pm_tube(struct pm_mesh *m, const vec3 *path, int n, float r, int sides, int lobes, float ridge,
	     float turns)
{
	vec3 t0 = vnorm(vsub(path[1], path[n - 1]));
	vec3 u0 = vnorm(vcross(t0, fabsf(t0.y) < 0.9f ? v3(0, 1, 0) : v3(1, 0, 0)));
	vec3 *frame = malloc((size_t)(n + 1) * sizeof(*frame));
	float twist, along = 0;
	uint32_t base = m->nv;
	vec3 u = u0;

	if (!frame)
		abort();
	/* Parallel transport keeps the frame from spinning ... */
	for (int k = 0; k <= n; k++) {
		vec3 t = vnorm(vsub(path[(k + 1) % n], path[(k + n - 1) % n]));

		u = vnorm(vmad(u, t, -vdot(u, t)));
		frame[k] = u;
	}
	/* ... and what is left at the seam is spread over the whole loop. */
	twist = atan2f(vdot(vcross(frame[n], u0), t0), vdot(frame[n], u0));

	for (int k = 0; k <= n; k++) {
		float f = (float)k / (float)n;
		vec3 t = vnorm(vsub(path[(k + 1) % n], path[(k + n - 1) % n]));
		vec3 a = frame[k], b = vcross(t, a);

		if (k)
			along += vlen(vsub(path[k % n], path[k - 1]));
		for (int i = 0; i <= sides; i++) {
			float phi = PM_TAU * (float)i / (float)sides, th = phi + twist * f;
			float ph = (float)lobes * phi + turns * PM_TAU * f;
			float rr = r * (1 + ridge * cosf(ph));
			float dr = -r * ridge * (float)lobes * sinf(ph);
			vec3 er = vadd(vmul(a, cosf(th)), vmul(b, sinf(th)));
			vec3 et = vsub(vmul(b, cosf(th)), vmul(a, sinf(th)));

			pm_vert(m, vmad(path[k % n], er, rr), vsub(vmul(er, rr), vmul(et, dr)),
				(float)i / (float)sides * 2, along);
		}
	}
	pm_grid(m, base, 1, (uint32_t)sides, (uint32_t)sides + 1, (uint32_t)n);
	free(frame);
}

void pm_torus(struct pm_mesh *m, float major, float minor, int n, int sides)
{
	vec3 *path = malloc((size_t)n * sizeof(*path));

	if (!path)
		abort();
	for (int i = 0; i < n; i++) {
		float a = PM_TAU * (float)i / (float)n;

		path[i] = v3(cosf(a) * major, sinf(a) * major, 0);
	}
	pm_tube(m, path, n, minor, sides, 0, 0, 0);
	free(path);
}

void pm_arch(struct pm_mesh *m, float r_in, float r_out, float d, float a0, float a1, int seg)
{
	const float mid = (r_in + r_out) * 0.5f;

	/* front, back, inside, outside */
	for (int side = 0; side < 4; side++) {
		uint32_t base = m->nv;

		for (int j = 0; j < 2; j++) {
			for (int i = 0; i <= seg; i++) {
				float a = lerpf(a0, a1, (float)i / (float)seg);
				vec3 e = v3(cosf(a), sinf(a), 0), n;
				float s = (a - a0) * mid * m->uv, r, z;

				switch (side) {
				case 0:
					n = v3(0, 0, 1);
					r = j ? r_in : r_out;
					z = d;
					break;
				case 1:
					n = v3(0, 0, -1);
					r = j ? r_out : r_in;
					z = -d;
					break;
				case 2:
					n = vmul(e, -1);
					r = r_in;
					z = j ? -d : d;
					break;
				default:
					n = e;
					r = r_out;
					z = j ? d : -d;
				}
				pm_vert(m, v3(e.x * r, e.y * r, z), n, s,
					(side < 2 ? r - r_in : z) * m->uv);
			}
		}
		pm_grid(m, base, 1, (uint32_t)seg, (uint32_t)seg + 1, 1);
	}
}

void pm_gem(struct pm_mesh *m, float r, float up, float down, float waist, int sides)
{
	for (int i = 0; i < sides; i++) {
		float a0 = PM_TAU * (float)i / (float)sides;
		float a1 = PM_TAU * (float)(i + 1) / (float)sides;
		vec3 e0 = v3(cosf(a0) * r, 0, -sinf(a0) * r), e1 = v3(cosf(a1) * r, 0, -sinf(a1) * r);
		vec3 ring[4] = { e0, e1, e1, e0 };
		vec3 top = v3(0, up, 0), bot = v3(0, -down, 0), n;
		uint32_t b;

		ring[2].y = ring[3].y = waist;
		n = vcross(vsub(ring[1], ring[0]), vsub(ring[3], ring[0]));
		if (waist > 0) {
			b = pm_vert(m, ring[0], n, 0, 1);
			pm_vert(m, ring[1], n, 1, 1);
			pm_vert(m, ring[2], n, 1, 0);
			pm_vert(m, ring[3], n, 0, 0);
			pm_tri(m, b, b + 1, b + 2);
			pm_tri(m, b, b + 2, b + 3);
		}
		n = vcross(vsub(ring[2], ring[3]), vsub(top, ring[3]));
		b = pm_vert(m, ring[3], n, 0, 1);
		pm_vert(m, ring[2], n, 1, 1);
		pm_vert(m, top, n, 0.5f, 0);
		pm_tri(m, b, b + 1, b + 2);
		n = vcross(vsub(e0, e1), vsub(bot, e1));
		b = pm_vert(m, e1, n, 0, 1);
		pm_vert(m, e0, n, 1, 1);
		pm_vert(m, bot, n, 0.5f, 0);
		pm_tri(m, b, b + 1, b + 2);
	}
}

struct pm_gmesh pm_upload(struct pm_app *a, struct pm_mesh *m, cel_domain domain)
{
	struct pm_gmesh g;
	struct pm_vtx *v;

	pm_end_chunk(m);
	g = (struct pm_gmesh){ .nv = m->nv, .ni = m->ni, .nc = m->nc,
			       .prim = m->list ? CEL_TRIS : CEL_TRI_STRIP };
	g.vb = pm_buffer(a, m->nv * sizeof(*v), domain);
	v = cel_buffer_map(g.vb);
	for (uint32_t i = 0; i < m->nv; i++) {
		const struct pm_build_vtx *b = &m->v[i];
		struct pm_vtx o = { .p = { b->p[0], b->p[1], b->p[2] }, .c = b->c,
				    .t = { b->t[0], b->t[1] } };

		for (int k = 0; k < 3; k++)
			o.n[k] = (int16_t)lrintf(clampf(b->n[k], -1, 1) * 32767);
		v[i] = o;
	}
	g.idx = pm_alloc(a, m->ni * sizeof(*m->i));
	memcpy(g.idx, m->i, m->ni * sizeof(*m->i));
	g.chunk = pm_alloc(a, m->nc * sizeof(*m->chunk));
	memcpy(g.chunk, m->chunk, m->nc * sizeof(*m->chunk));
	for (uint32_t k = 0; k < m->nc; k++) {
		g.tris += m->chunk[k].tris;
		g.xf += m->chunk[k].xf;
	}
	pm_mesh_free(m);
	return g;
}

void pm_bind_mesh(struct pm_app *a, const struct pm_gmesh *g, uint32_t mask)
{
	const uint32_t stride = sizeof(struct pm_vtx), p = offsetof(struct pm_vtx, p);

	if (a->bound == g && a->bound_mask == mask)
		return;		/* the arrays are still there from the last draw */
	pm_attrs_off(a);
	pm_attr(a, CEL_ATTR_POS, g->vb, p, stride, CEL_F32x3);
	if (mask & PM_NORMAL)
		pm_attr(a, CEL_ATTR_NORMAL, g->vb, offsetof(struct pm_vtx, n), stride, CEL_S16x3);
	if (mask & PM_COLOR)
		pm_attr(a, CEL_ATTR_COLOR, g->vb, offsetof(struct pm_vtx, c), stride, CEL_ARGB8);
	if (mask & (PM_UV0 | PM_POS0))
		pm_attr(a, CEL_ATTR_TEX0, g->vb, mask & PM_UV0 ? offsetof(struct pm_vtx, t) : p,
			stride, mask & PM_UV0 ? CEL_F32x2 : CEL_F32x3);
	if (mask & (PM_UV1 | PM_POS1))
		pm_attr(a, CEL_ATTR_TEX1, g->vb, mask & PM_UV1 ? offsetof(struct pm_vtx, t) : p,
			stride, mask & PM_UV1 ? CEL_F32x2 : CEL_F32x3);
	a->bound = g;
	a->bound_mask = mask;
}

void pm_draw_bound(struct pm_app *a, const struct pm_gmesh *g)
{
	cel_draw_idx16(a->cb, g->prim, g->idx, g->ni);
	pm_count_draw(a, g->tris, g->xf, g->ni);
}

void pm_draw(struct pm_app *a, const struct pm_gmesh *g, uint32_t mask)
{
	pm_bind_mesh(a, g, mask);
	pm_draw_bound(a, g);
}

void pm_draw_chunk(struct pm_app *a, const struct pm_gmesh *g, uint32_t k)
{
	const struct pm_chunk *c = &g->chunk[k];

	cel_draw_idx16(a->cb, g->prim, &g->idx[c->first], c->count);
	pm_count_draw(a, c->tris, c->xf, c->count);
}

void pm_draw_visible(struct pm_app *a, const struct pm_gmesh *g, const uint8_t *visible)
{
	for (uint32_t k = 0; k < g->nc; k++) {
		const struct pm_chunk *c = &g->chunk[k];
		uint32_t first = c->first, tris = 0, xf = 0;

		if (!visible[k])
			continue;
		for (; k < g->nc && visible[k]; k++) {	/* neighbours go out together */
			c = &g->chunk[k];
			tris += c->tris;
			xf += c->xf;
		}
		cel_draw_idx16(a->cb, g->prim, &g->idx[first], c->first + c->count - first);
		pm_count_draw(a, tris, xf, c->first + c->count - first);
	}
}
