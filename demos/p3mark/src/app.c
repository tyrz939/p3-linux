/* SPDX-License-Identifier: MIT */
/* Passes, vertex streaming, resources and the cost model. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "p3mark.h"

/* ================================================================= maths */

vec3 pm_point(const cel_mat4 *m, vec3 p)
{
	const float *k = m->m;

	return v3(k[0] * p.x + k[1] * p.y + k[2] * p.z + k[3],
		  k[4] * p.x + k[5] * p.y + k[6] * p.z + k[7],
		  k[8] * p.x + k[9] * p.y + k[10] * p.z + k[11]);
}

vec3 pm_dir(const cel_mat4 *m, vec3 d)
{
	const float *k = m->m;

	return v3(k[0] * d.x + k[1] * d.y + k[2] * d.z, k[4] * d.x + k[5] * d.y + k[6] * d.z,
		  k[8] * d.x + k[9] * d.y + k[10] * d.z);
}

cel_mat4 pm_mul(cel_mat4 a, cel_mat4 b)
{
	cel_mat4_mul(&a, &a, &b);
	return a;
}

cel_mat4 pm_trans(float x, float y, float z)
{
	cel_mat4 m;

	cel_mat4_translate(&m, x, y, z);
	return m;
}

cel_mat4 pm_scale(float x, float y, float z)
{
	cel_mat4 m;

	cel_mat4_scale(&m, x, y, z);
	return m;
}

cel_mat4 pm_rot(float radians, float x, float y, float z)
{
	cel_mat4 m;

	cel_mat4_rotate(&m, radians, x, y, z);
	return m;
}

cel_mat4 pm_eye_to_world_rot(const cel_mat4 *view)
{
	const float *k = view->m;

	return (cel_mat4){ {
		k[0], k[4], k[8], 0, k[1], k[5], k[9], 0, k[2], k[6], k[10], 0, 0, 0, 0, 1,
	} };
}

/* ============================================================= combiners */

#define FOG_A	(CEL_RC_FOG | CEL_RC_ALPHA)

#define LIT2X_STAGE {									\
	.rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_PRIMARY, .out_ab = CEL_RC_SPARE0,	\
		 .scale = CEL_RC_SCALE_2 },						\
	.alpha = { .a = CEL_RC_PRIMARY | CEL_RC_ALPHA, .b = CEL_RC_ONE,			\
		   .out_ab = CEL_RC_SPARE0 },						\
}

const cel_rc_desc pm_rc_lit2x_fog = {
	.num_stages = 1,
	.stage[0] = LIT2X_STAGE,
	.a = FOG_A, .b = CEL_RC_SPARE0, .c = CEL_RC_FOG,
	.d = CEL_RC_E_TIMES_F, .e = FOG_A, .f = CEL_RC_SECONDARY,
	.g = CEL_RC_SPARE0 | CEL_RC_ALPHA,
};

const cel_rc_desc pm_rc_lit2x = {
	.num_stages = 1,
	.stage[0] = LIT2X_STAGE,
	.a = CEL_RC_ONE, .b = CEL_RC_SPARE0, .d = CEL_RC_SECONDARY,
	.g = CEL_RC_SPARE0 | CEL_RC_ALPHA,
};

const cel_rc_desc pm_rc_add_fog = {
	.num_stages = 1,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_PRIMARY, .out_ab = CEL_RC_SPARE0 },
		.alpha = { .a = CEL_RC_TEX0 | CEL_RC_ALPHA, .b = CEL_RC_PRIMARY | CEL_RC_ALPHA,
			   .out_ab = CEL_RC_SPARE0 },
	},
	.a = FOG_A, .b = CEL_RC_SPARE0,
	.g = CEL_RC_SPARE0 | CEL_RC_ALPHA,
};

const cel_rc_desc pm_rc_metal = {
	.num_stages = 1,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_CONST0, .c = CEL_RC_TEX0,
			 .d = CEL_RC_PRIMARY, .out_sum = CEL_RC_SPARE0 },
		.alpha = { .a = CEL_RC_CONST0 | CEL_RC_ALPHA, .b = CEL_RC_ONE,
			   .out_ab = CEL_RC_SPARE0 },
	},
	.a = FOG_A, .b = CEL_RC_SPARE0, .c = CEL_RC_FOG,
	.d = CEL_RC_E_TIMES_F, .e = FOG_A, .f = CEL_RC_SECONDARY,
	.g = CEL_RC_SPARE0 | CEL_RC_ALPHA,
	.color0 = 0xffffffff,
};

/* ============================================================= resources */

void pm_die(struct pm_app *a, const char *fmt, ...)
{
	va_list ap;

	fprintf(stderr, "p3mark: ");
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fprintf(stderr, ": %s\n", a->dev ? cel_last_error(a->dev) : "no device");
	exit(1);
}

#define KEEP(a, list, count, item)						\
	do {									\
		if ((a)->count == PM_COUNT((a)->list))				\
			pm_die(a, "too many resources in one scene");		\
		(a)->list[(a)->count++] = (item);				\
	} while (0)

const struct pm_state *pm_state(struct pm_app *a, const cel_state_desc *d)
{
	cel_state_desc desc = *d;
	cel_state *s;

	if (a->bpp == 16) {
		desc.stencil = (cel_stencil){ 0 };
		desc.dither = true;
	}
	s = cel_state_bake(a->dev, &desc);

	if (!s)
		pm_die(a, "cel_state_bake");
	KEEP(a, state, num_state, ((struct pm_state){ s, d->lighting }));
	return &a->state[a->num_state - 1];
}

cel_buffer *pm_buffer(struct pm_app *a, size_t size, cel_domain domain)
{
	cel_buffer *b;

	if (cel_buffer_create(a->dev, size, domain, &b))
		pm_die(a, "buffer of %zu bytes", size);
	KEEP(a, buf, num_buf, b);
	return b;
}

cel_texture *pm_keep_tex(struct pm_app *a, cel_texture *t, int err)
{
	if (err || !t)
		pm_die(a, "texture");
	KEEP(a, tex, num_tex, t);
	return t;
}

cel_target *pm_target(struct pm_app *a, const cel_target_desc *d)
{
	cel_target *t;

	if (cel_target_create(a->dev, d, &t))
		pm_die(a, "render target");
	KEEP(a, target, num_target, t);
	return t;
}

void *pm_alloc(struct pm_app *a, size_t size)
{
	void *p = calloc(1, size);

	if (!p)
		pm_die(a, "out of memory");
	KEEP(a, mem, num_mem, p);
	return p;
}

/* ================================================================ passes */

double pm_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static struct pm_pass_stat *this_pass(struct pm_app *a)
{
	return &a->pass[a->num_passes - 1];
}

/* The library checks every stream it is given; pass on what it found. */
static void note_issues(struct pm_app *a)
{
	const cel_validation *v = cel_cmdbuf_validation(a->cb);

	a->streams_checked++;
	a->issues += v->errors + v->warnings;
	for (uint32_t i = 0; i < v->num_issues; i++)
		fprintf(stderr, "p3mark: %s in pass \"%s\", dword %u: %s\n",
			v->issue[i].warning ? "warning" : "error",
			this_pass(a)->name, v->issue[i].dword, v->issue[i].text);
}

/* Hand over what the pass recorded; fenced only at the end of the frame. */
static void close_pass(struct pm_app *a, bool last)
{
	struct pm_pass_stat *p = this_pass(a);
	cel_frame_stats st;
	double start;
	size_t n;
	bool ok;

	a->in_pass = false;
	if (cel_cmdbuf_error(a->cb))
		pm_die(a, "pass \"%s\"", p->name);
	cel_cmdbuf_words(a->cb, &n);
	p->push_bytes = (double)n * 4;
	start = pm_now_ms();
	if (last)
		a->half_fence[a->frame & 1] = cel_submit(a->cb);
	ok = last ? a->half_fence[a->frame & 1] != 0 : !cel_flush(a->cb);
	if (a->validate)
		note_issues(a);
	if (!ok)
		pm_die(a, "submit of pass \"%s\"", p->name);
	if (a->profile && !last && cel_wait_idle(a->dev))
		pm_die(a, "waiting for pass \"%s\"", p->name);
	p->gpu_ms = pm_now_ms() - start;
	a->gpu_ms += p->gpu_ms;

	/* The reference executes at once, so the difference belongs to this pass. */
	cel_get_stats(a->dev, &st);
	p->pixels = (double)(st.pixels - a->last_pixels);
	p->fragments = (double)(st.fragments - a->last_fragments);
	a->last_pixels = st.pixels;
	a->last_fragments = st.fragments;
	/* Texture and depth are read before the tests can reject anything. */
	p->pixel_bytes = p->pixels * a->bpp / 8 * (!!(p->flags & PM_CW) + !!(p->flags & PM_CR) +
						   !!(p->flags & PM_ZW)) +
			 p->fragments * (a->bpp / 8 * !!(p->flags & PM_ZR) + (double)p->tex_bytes);
}

void pm_flush(struct pm_app *a)
{
	if (a->in_pass)
		close_pass(a, false);
}

void pm_submit(struct pm_app *a)
{
	if (a->in_pass) {
		close_pass(a, true);
		return;
	}
	a->half_fence[a->frame & 1] = cel_submit(a->cb);
	if (!a->half_fence[a->frame & 1])
		pm_die(a, "submit");
}

void pm_pass(struct pm_app *a, const char *name, uint32_t flags, float tex_bytes)
{
	const bool first = a->num_passes == 0;	/* the fence reset the command buffer */

	pm_flush(a);
	if (a->num_passes == PM_MAX_PASSES)
		pm_die(a, "too many passes");
	a->pass[a->num_passes++] = (struct pm_pass_stat){
		.name = name, .flags = flags, .tex_bytes = tex_bytes,
	};
	a->in_pass = true;
	if (first) {
		cel_set_target(a->cb, a->rt);
		a->scissored = false;
		a->bound = NULL;
		a->in_effect = NULL;
		a->lit = false;
		a->num_lights = a->num_points = 0;
		a->attr_agp = false;
		memset(a->attr_bytes, 0, sizeof(a->attr_bytes));
	}
	pm_scissor_off(a);
	/* Everything else is still set from the pass before. */
	if (first || memcmp(&a->sent_proj, &a->proj, sizeof(a->proj))) {
		a->sent_proj = a->proj;
		cel_matrix(a->cb, CEL_MAT_PROJ, &a->proj);
	}
	if (first || memcmp(&a->sent_fog, &a->fog, sizeof(a->fog))) {
		a->sent_fog = a->fog;
		cel_set_fog(a->cb, &a->fog);
	}
	cel_weighting(a->cb, a->weighting);
}

void pm_set_target(struct pm_app *a, cel_target *rt)
{
	cel_set_target(a->cb, rt);
	a->scissored = false;
}

void pm_scissor(struct pm_app *a, int x, int y, int w, int h)
{
	a->scissored = true;
	a->sx = x;
	a->sy = y;
	a->sw = w;
	a->sh = h;
	cel_scissor(a->cb, x, y, w, h);
}

void pm_scissor_off(struct pm_app *a)
{
	if (a->scissored)
		cel_scissor_off(a->cb);
	a->scissored = false;
}

void pm_clear(struct pm_app *a, uint32_t what, uint32_t color)
{
	const double px = a->scissored ? (double)a->sw * a->sh : (double)a->w * a->h;
	const uint32_t both = CEL_CLEAR_DEPTH | CEL_CLEAR_STENCIL, bytes = a->bpp / 8;

	if (a->bpp == 16)
		what &= ~(uint32_t)CEL_CLEAR_STENCIL;
	cel_clear(a->cb, what, color, 1, 0);
	if (what & CEL_CLEAR_COLOR)
		this_pass(a)->blit_bytes += px * bytes;
	if (what & both)	/* a partial one reads first */
		this_pass(a)->blit_bytes += px * bytes * (a->bpp == 16 || (what & both) == both ? 1 : 2);
}

void pm_blit(struct pm_app *a, cel_target *dst, int dx, int dy, cel_target *src, int sx, int sy,
	     int w, int h)
{
	cel_blit(a->cb, dst, dx, dy, src, sx, sy, w, h);
	this_pass(a)->blit_bytes += (double)w * h * a->bpp / 4;
}

void pm_copy(struct pm_app *a, cel_buffer *dst, uint32_t dst_offset, uint32_t src_offset,
	     uint32_t bytes)
{
	cel_copy(a->cb, dst, dst_offset, 0, a->stream, src_offset, 0, bytes, 1);
	this_pass(a)->blit_bytes += bytes;
	this_pass(a)->agp_vtx += bytes;
}

void pm_bind(struct pm_app *a, const struct pm_state *s)
{
	if (a->in_effect == s)
		return;
	cel_bind(a->cb, s->s);
	a->in_effect = s;
	a->lit = s->lit;
}

void pm_stencil(struct pm_app *a, const cel_stencil *st)
{
	cel_set_stencil(a->cb, st);
	a->in_effect = NULL;
}

void pm_combiner_colors(struct pm_app *a, uint32_t color0, uint32_t color1)
{
	cel_set_combiner_colors(a->cb, color0, color1);
	a->in_effect = NULL;
}

void pm_lights(struct pm_app *a, uint32_t n, const cel_light *l)
{
	cel_lights(a->cb, (1u << n) - 1, l);
	a->num_lights = n;
	a->num_points = 0;
	for (uint32_t i = 0; i < n; i++)
		a->num_points += l[i].type != CEL_LIGHT_DIRECTIONAL;
}

void pm_attrs_off(struct pm_app *a)
{
	cel_vbuf_none(a->cb);
	memset(a->attr_bytes, 0, sizeof(a->attr_bytes));
	a->bound = NULL;
}

void pm_attr(struct pm_app *a, cel_attr attr, cel_buffer *buf, uint32_t offset, uint32_t stride,
	     cel_vtx_format format)
{
	const uint32_t n = format >> NV10TCL_VTXFMT_FIELDS_SHIFT;

	cel_vbuf(a->cb, attr, buf, offset, stride, format);
	a->attr_bytes[attr] = format == CEL_VTX(F32, n) ? n * 4 :
			      format == CEL_VTX(S16, n) ? (n * 2 + 3) & ~3u : 4;
	if (attr == CEL_ATTR_POS) {
		a->pos_buf = buf;
		a->pos_off = offset;
	} else if (buf == a->pos_buf && offset == a->pos_off) {
		a->attr_bytes[attr] = 0;	/* positions once more: the same memory burst */
	}
	a->attr_agp = cel_buffer_domain(buf) == CEL_BUF_AGP;
	a->bound = NULL;
}

void pm_color(struct pm_app *a, vec3 c)
{
	cel_vertex_constant(a->cb, CEL_ATTR_COLOR, c.x, c.y, c.z, fmaxf(c.x, fmaxf(c.y, c.z)));
}

/* What a vertex costs the T&L unit, in ns, as measured: table f2 of the benchmarks. */
static double vertex_ns(uint32_t directional, uint32_t points, bool weighted)
{
	static const double dir[9] = { 0, 9, 28, 57, 86, 116, 146, 175, 205 };
	static const double point[9] = { 0, 66, 81, 108, 135, 174, 213, 252, 291 };

	return 36 + dir[directional] + point[points] + (weighted ? 100 : 0);
}
#define SETUP_NS	45		/* per triangle of a strip, with or without area */

void pm_count_draw(struct pm_app *a, uint32_t tris, uint32_t verts, uint32_t indices)
{
	struct pm_pass_stat *p = this_pass(a);
	const uint32_t lights = a->lit ? a->num_lights : 0, points = a->lit ? a->num_points : 0;
	const uint32_t setups = indices == tris * 3 || indices < tris ? tris : indices;
	uint32_t bytes = 0;

	for (int i = 0; i < CEL_NUM_ATTRS; i++)
		bytes += a->attr_bytes[i];
	*(a->attr_agp ? &p->agp_vtx : &p->vram_vtx) += (double)bytes * verts;
	p->tnl_ms += fmax(verts * vertex_ns(lights - points, points, a->attr_bytes[CEL_ATTR_WEIGHT]),
			  setups * (double)SETUP_NS) * 1e-6;
	p->lights = lights > p->lights ? lights : p->lights;
	p->tris += tris;
	p->verts += verts;
	p->idx_bytes += indices * 2;
	p->draws++;
}

/* =============================================================== culling */

bool pm_box_visible(const cel_mat4 *vp, vec3 mid, vec3 half)
{
	const float *k = vp->m;

	for (int plane = 0; plane < 6; plane++) {
		const float *r = &k[plane / 2 * 4], s = plane & 1 ? -1 : 1;
		const float n[4] = { k[12] + s * r[0], k[13] + s * r[1], k[14] + s * r[2],
				     k[15] + s * r[3] };

		if (n[0] * mid.x + n[1] * mid.y + n[2] * mid.z + n[3] + fabsf(n[0]) * half.x +
		    fabsf(n[1]) * half.y + fabsf(n[2]) * half.z < 0)
			return false;
	}
	return true;
}

bool pm_box_rect(const struct pm_app *a, const cel_mat4 *vp, vec3 mid, vec3 half, int rect[4])
{
	float c[8][4], x0 = 1, y0 = 1, x1 = -1, y1 = -1;
	int px, py;

	for (int i = 0; i < 8; i++) {
		const float p[4] = { mid.x + (i & 1 ? half.x : -half.x), mid.y + (i & 2 ? half.y : -half.y),
				     mid.z + (i & 4 ? half.z : -half.z), 1 };

		cel_mat4_transform(c[i], vp, p);
	}
	/* The corners in front of the near plane, and where the edges cross it. */
	for (int i = 0; i < 8; i++) {
		for (int axis = 0; axis < 4; axis++) {
			int j = axis < 3 ? i ^ 1 << axis : i;
			float di = c[i][2] + c[i][3], dj = c[j][2] + c[j][3], t, x, y, w;

			if (di < 0 || (j != i && dj >= 0))
				continue;
			t = j == i ? 0 : di / (di - dj);
			w = lerpf(c[i][3], c[j][3], t);
			x = lerpf(c[i][0], c[j][0], t) / w;
			y = -lerpf(c[i][1], c[j][1], t) / w;
			x0 = fminf(x0, x);
			x1 = fmaxf(x1, x);
			y0 = fminf(y0, y);
			y1 = fmaxf(y1, y);
		}
	}
	px = (int)((clampf(x0, -1, 1) * 0.5f + 0.5f) * (float)a->w);
	py = (int)((clampf(y0, -1, 1) * 0.5f + 0.5f) * (float)a->h);
	rect[0] = px;
	rect[1] = py;
	rect[2] = (int)ceilf((clampf(x1, -1, 1) * 0.5f + 0.5f) * (float)a->w) - px;
	rect[3] = (int)ceilf((clampf(y1, -1, 1) * 0.5f + 0.5f) * (float)a->h) - py;
	return rect[2] > 0 && rect[3] > 0;
}

void pm_camera(struct pm_app *a, vec3 eye, vec3 at, float roll, float fovy, float near, float far)
{
	const float e[3] = { eye.x, eye.y, eye.z }, t[3] = { at.x, at.y, at.z };
	const float up[3] = { 0, 1, 0 };

	a->eye = eye;
	cel_mat4_look_at(&a->view, e, t, up);
	if (roll != 0)
		a->view = pm_mul(pm_rot(roll, 0, 0, 1), a->view);
	cel_mat4_perspective(&a->proj, fovy * PM_PI / 180, a->aspect, near, far);
}

/* ============================================================= streaming */

void *pm_stream(struct pm_app *a, uint32_t bytes, uint32_t *offset)
{
	bytes = (bytes + 31) & ~31u;
	if (a->stream_off + bytes > a->stream_end)
		pm_die(a, "vertex stream overflow");
	*offset = a->stream_off;
	a->stream_off += bytes;
	return a->stream_map + *offset;
}

struct sprite_vtx {	/* 24 bytes */
	float p[3];
	uint32_t c;
	float t[2];
};

struct pm_batch pm_sprite_batch(struct pm_app *a, const cel_mat4 *view, const struct pm_sprite *s,
				uint32_t n)
{
	static const float corner[4][4] = {	/* x, y, s, t */
		{ -1, -1, 0, 1 }, { 1, -1, 1, 1 }, { 1, 1, 1, 0 }, { -1, 1, 0, 0 },
	};
	const float *k = view->m;
	const vec3 right = v3(k[0], k[1], k[2]), up = v3(k[4], k[5], k[6]);
	const vec3 back = v3(k[8], k[9], k[10]);
	struct pm_batch b = { .n = n };
	struct sprite_vtx *v;

	if (!n)
		return b;
	v = pm_stream(a, n * 4 * sizeof(*v), &b.off);
	for (uint32_t i = 0; i < n; i++, s++) {
		vec3 x, y;

		if (s->stretch > 0) {
			vec3 side = vcross(s->axis, back);
			float l = vlen(side);

			y = vmul(s->axis, s->stretch);
			x = l > 1e-4f ? vmul(side, s->size / l) : vmul(right, s->size);
		} else if (s->angle != 0) {
			float cs = cosf(s->angle) * s->size, sn = sinf(s->angle) * s->size;

			x = vadd(vmul(right, cs), vmul(up, sn));
			y = vadd(vmul(right, -sn), vmul(up, cs));
		} else {
			x = vmul(right, s->size);
			y = vmul(up, s->size);
		}
		for (int c = 0; c < 4; c++, v++) {
			vec3 p = vmad(vmad(s->pos, x, corner[c][0]), y, corner[c][1]);

			*v = (struct sprite_vtx){ { p.x, p.y, p.z }, s->color,
						  { corner[c][2], corner[c][3] } };
		}
	}
	return b;
}

void pm_draw_batch(struct pm_app *a, struct pm_batch b)
{
	const uint32_t stride = sizeof(struct sprite_vtx);

	if (!b.n)
		return;
	pm_attrs_off(a);
	pm_attr(a, CEL_ATTR_POS, a->stream, b.off, stride, CEL_F32x3);
	pm_attr(a, CEL_ATTR_COLOR, a->stream, b.off + 12, stride, CEL_ARGB8);
	pm_attr(a, CEL_ATTR_TEX0, a->stream, b.off + 16, stride, CEL_F32x2);
	cel_draw_arrays(a->cb, CEL_QUADS, 0, b.n * 4);
	pm_count_draw(a, b.n * 2, b.n * 4, 0);
}

void pm_floor_alpha(uint32_t *out, const float *xz, uint32_t n, vec3 eye, float base, float depth)
{
	const __m128 ex = _mm_set1_ps(eye.x), ey = _mm_set1_ps(eye.y), ez = _mm_set1_ps(eye.z);
	const __m128 one = _mm_set1_ps(1), zero = _mm_setzero_ps(), y2 = _mm_mul_ps(ey, ey);
	/* the first n / 4 fours, then what is left through a padded copy */
	for (uint32_t i = 0; i < n; i += 4) {
		uint32_t left = n - i < 4 ? n - i : 4;
		float tail[8] = { 0 }, alpha[4];
		const float *in = &xz[i * 2];
		__m128 p, q, dx, dz, k;

		if (left < 4) {
			memcpy(tail, in, left * 2 * sizeof(float));
			in = tail;
		}
		p = _mm_loadu_ps(in);
		q = _mm_loadu_ps(in + 4);
		dx = _mm_sub_ps(ex, _mm_shuffle_ps(p, q, _MM_SHUFFLE(2, 0, 2, 0)));
		dz = _mm_sub_ps(ez, _mm_shuffle_ps(p, q, _MM_SHUFFLE(3, 1, 3, 1)));
		k = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dz, dz)), y2);
		k = _mm_sub_ps(one, _mm_mul_ps(ey, pm_rsqrt4(k)));
		k = _mm_mul_ps(_mm_mul_ps(k, k), _mm_mul_ps(k, _mm_set1_ps(depth)));
		k = _mm_min_ps(_mm_max_ps(_mm_sub_ps(_mm_set1_ps(base), k), zero), one);
		_mm_storeu_ps(alpha, _mm_add_ps(_mm_mul_ps(k, _mm_set1_ps(255)), _mm_set1_ps(0.5f)));
		for (uint32_t j = 0; j < left; j++)
			*out++ = (uint32_t)(int)alpha[j] << 24 | 0xffffff;
	}
}

uint32_t pm_copy_floor_alpha(struct pm_app *a, cel_buffer *dst, const float *xz, uint32_t n, vec3 eye,
			     float base, float depth)
{
	/* The GPU may still read the other half for the frame before. */
	const uint32_t to = (a->frame & 1) * (PM_FLOOR_ALPHA_SIZE(n) / 2);
	uint32_t from;

	pm_floor_alpha(pm_stream(a, n * 4, &from), xz, n, eye, base, depth);
	pm_copy(a, dst, to, from, n * 4);
	return to;
}

/* ================================================================ lights */

cel_light pm_point_light(const cel_mat4 *view, vec3 pos, vec3 c, float reach)
{
	vec3 p = pm_point(view, pos);

	/* Full strength up close, about 1/10 at `reach`, cut off at twice that. */
	return (cel_light){
		.type = CEL_LIGHT_POINT,
		.position = { p.x, p.y, p.z },
		.diffuse = { c.x, c.y, c.z },
		.specular = { c.x, c.y, c.z },
		.attenuation = { 1, 0, 9 / (reach * reach) },
		.range = reach * 3,
	};
}

cel_light pm_dir_light(const cel_mat4 *view, vec3 shines, vec3 c)
{
	vec3 d = vnorm(pm_dir(view, shines));

	return (cel_light){
		.type = CEL_LIGHT_DIRECTIONAL,
		.direction = { d.x, d.y, d.z },
		.diffuse = { c.x, c.y, c.z },
		.specular = { c.x, c.y, c.z },
	};
}

void pm_lights_near(struct pm_app *a, const cel_mat4 *view, cel_light *l, uint32_t fixed,
		    const struct pm_lamp *lamp, uint32_t n, uint32_t max, vec3 mid, vec3 half)
{
	float k[8], cut = 0.06f;
	uint32_t order[8], on = fixed;

	/* Brightness at the nearest point of the box, brightest first. */
	for (uint32_t i = 0; i < n; i++) {
		const vec3 p = vsub(lamp[i].pos, mid), c = lamp[i].color;
		const vec3 d = v3(fmaxf(fabsf(p.x) - half.x, 0), fmaxf(fabsf(p.y) - half.y, 0),
				  fmaxf(fabsf(p.z) - half.z, 0));
		uint32_t at = i;

		k[i] = fmaxf(c.x, fmaxf(c.y, c.z)) / (1 + 9 * vdot(d, d) / (lamp[i].reach * lamp[i].reach));
		for (; at && k[order[at - 1]] < k[i]; at--)
			order[at] = order[at - 1];
		order[at] = i;
	}
	if (n > max)
		cut = fmaxf(cut, k[order[max]]);
	for (uint32_t i = 0; i < n && i < max && k[order[i]] > cut; i++) {
		const struct pm_lamp *p = &lamp[order[i]];

		l[on++] = pm_point_light(view, p->pos, vmul(p->color, smooth(cut, cut * 1.8f, k[order[i]])), p->reach);
	}
	pm_lights(a, on, l);
}

vec3 pm_shade_point(vec3 p, vec3 n, vec3 pos, vec3 c, float reach)
{
	const vec3 d = vsub(pos, p);
	const float d2 = vdot(d, d), cosine = vdot(n, d) / sqrtf(fmaxf(d2, 1e-6f));

	if (cosine <= 0 || d2 > 9 * reach * reach)
		return v3(0, 0, 0);
	return vmul(c, cosine / (1 + 9 * d2 / (reach * reach)));
}

vec3 pm_shade_dir(vec3 n, vec3 shines, vec3 c)
{
	return vmul(c, fmaxf(-vdot(n, vnorm(shines)), 0));
}

/* ============================================================ cost model */

const char *const pm_limit_name[PM_NUM_LIMITS] = { "memory", "fill", "T&L", "AGP" };

/*
 * An estimate, but from what a GeForce2 MX400 (NV11, 128-bit SDR) was measured to do:
 *
 *   memory  1.6 GB/s: depth and textures of every fragment, the colours of those that
 *           pass, clears, blits, vertices
 *   fill    364 Mfragments/s, 187 of the blended ones at 32 bpp, 350 at 16
 *   T&L     36 ns per vertex and what table f2 of docs/hw-benchmarks-nv11.md says for
 *           its lights, or 45 ns of setup per triangle, and a quarter more for the
 *           state changes in between. Vertices are misses of a simulated 16-entry cache
 *   AGP     683 MB/s: pushbuffer, streamed vertices
 *
 * A pass has big triangles and small ones, so what the pixels take (the slower of
 * memory and fill) and what the vertices take add up. The 1.6 GB/s and the quarter are
 * a fit to the 28 passes of the four scenes under --profile at 640x480x32, which the
 * model meets to 14 % (rms). CPU time is not included.
 */
#define BUS		1.6e9
#define FILL		364e6
#define AGP_RATE	683e6

static double pass_bus_bytes(const struct pm_pass_stat *p)
{
	return p->pixel_bytes + p->blit_bytes + p->vram_vtx;
}

double pm_pass_ms(const struct pm_app *a, const struct pm_pass_stat *p, enum pm_limit *limit)
{
	const double blended = p->flags & PM_CR ? p->pixels : 0;
	const double t[PM_NUM_LIMITS] = {
		[PM_MEMORY] = pass_bus_bytes(p) / BUS * 1e3,
		[PM_FILL] = ((p->fragments - blended) / FILL + blended / (a->bpp == 16 ? 350e6 : 187e6)) * 1e3,
		[PM_TNL] = p->tnl_ms * 1.25,
		[PM_AGP] = (p->push_bytes + p->agp_vtx) / AGP_RATE * 1e3,
	};
	int worst = 0;

	for (int i = 1; i < PM_NUM_LIMITS; i++)
		if (t[i] > t[worst])
			worst = i;
	*limit = (enum pm_limit)worst;
	return fmax(fmax(t[PM_MEMORY], t[PM_FILL]) + t[PM_TNL], t[PM_AGP]);
}

void pm_mode_name(const struct pm_app *a, char *out, size_t size)
{
	snprintf(out, size, "%ux%ux%u %s", a->w, a->h, a->bpp, a->bpp == 16 ? "Z16" : "Z24S8");
}

struct pm_estimate pm_estimate(const struct pm_app *a)
{
	struct pm_estimate e = { 0 };
	double ms = 0, by_limit[PM_NUM_LIMITS] = { 0 };

	for (uint32_t i = 0; i < a->num_passes; i++) {
		const struct pm_pass_stat *p = &a->pass[i];
		enum pm_limit limit;
		double t = pm_pass_ms(a, p, &limit);

		ms += t;
		by_limit[limit] += t;
		e.pixels += p->pixels;
		e.bytes += pass_bus_bytes(p);
		e.push += p->push_bytes;
		e.agp += p->agp_vtx;
		e.tris += p->tris;
		e.verts += p->verts;
		e.draws += p->draws;
	}
	for (int i = 1; i < PM_NUM_LIMITS; i++)
		if (by_limit[i] > by_limit[e.limit])
			e.limit = (enum pm_limit)i;
	e.fps = ms > 0 ? 1e3 / ms : 0;
	e.bus_share = e.bytes * 60 / BUS;
	return e;
}
