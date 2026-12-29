/* SPDX-License-Identifier: MIT */
/*
 * Celsius fixed-function vertex pipeline.
 *
 * The data flow follows envytools' pgraph_celsius_xfrm.c, which its hwtest
 * suite checks against real chips; arithmetic is plain single precision
 * instead of the chip's table-driven approximations. Its spotlight stage is
 * marked unknown there, so the one here follows the register layout and
 * Mesa's coefficients. [hw-test]
 */
#include <math.h>

#include "sw.h"

static void load(float *dst, const uint32_t *reg, uint32_t mthd, size_t n)
{
	memcpy(dst, &reg[mthd / 4], n * sizeof(*dst));
}

static void load_light(struct sw_light *l, const uint32_t *reg, uint32_t i, uint32_t type)
{
	l->type = type;
	load(l->ambient, reg, NV10TCL_LIGHT(i, NV10TCL_LIGHT_AMBIENT), 3);
	load(l->diffuse, reg, NV10TCL_LIGHT(i, NV10TCL_LIGHT_DIFFUSE), 3);
	load(l->specular, reg, NV10TCL_LIGHT(i, NV10TCL_LIGHT_SPECULAR), 3);
	load(&l->range, reg, NV10TCL_LIGHT(i, NV10TCL_LIGHT_LOCAL_RANGE), 1);
	load(l->half, reg, NV10TCL_LIGHT(i, NV10TCL_LIGHT_HALF_VECTOR), 3);
	load(l->dir, reg, NV10TCL_LIGHT(i, NV10TCL_LIGHT_DIRECTION), 3);
	load(l->spot_k, reg, NV10TCL_LIGHT(i, NV10TCL_LIGHT_SPOT_CUTOFF), 3);
	load(l->spot_dir, reg, NV10TCL_LIGHT(i, NV10TCL_LIGHT_SPOT_DIRECTION), 4);
	load(l->pos, reg, NV10TCL_LIGHT(i, NV10TCL_LIGHT_POSITION), 3);
	load(l->att, reg, NV10TCL_LIGHT(i, NV10TCL_LIGHT_ATTENUATION), 3);
}

void sw_tnl_begin(struct sw_tnl *t, const uint32_t *reg, bool eye_w_from_mv0)
{
	uint32_t model = reg[NV10TCL_LIGHT_MODEL / 4];

	for (uint32_t i = 0; i < 2; i++) {
		load(t->mv[i], reg, NV10TCL_MODELVIEW_MATRIX(i), 16);
		load(t->normal[i], reg, NV10TCL_INVERSE_MODELVIEW_MATRIX(i), 12);
		load(t->tex_matrix[i], reg, NV10TCL_TX_MATRIX(i), 16);
		load(t->tex_plane[i][0], reg, NV10TCL_TX_GEN_COEFF(i, 0), 16);
		t->tex_on[i] = reg[NV10TCL_TX_ENABLE(i) / 4] & NV10TCL_TX_ENABLE_ENABLE;
		t->tex_matrix_on[i] = reg[NV10TCL_TX_MATRIX_ENABLE(i) / 4];
	}
	load(t->proj, reg, NV10TCL_PROJECTION_MATRIX, 16);
	load(t->eye, reg, NV10TCL_EYE_POSITION, 3);
	t->any_texgen = false;
	for (uint32_t i = 0; i < 2; i++) {
		for (uint32_t c = 0; c < 4; c++) {
			t->texgen[i][c] = t->tex_on[i] ? reg[NV10TCL_TX_GEN_MODE(i, c) / 4] : 0;
			t->any_texgen |= t->texgen[i][c] != 0;
		}
	}
	t->weighting = reg[NV10TCL_VERTEX_WEIGHT_ENABLE / 4];
	t->eye_w_from_mv0 = eye_w_from_mv0;
	t->lighting = reg[NV10TCL_LIGHTING_ENABLE / 4];
	t->normalize = reg[NV10TCL_NORMALIZE_ENABLE / 4];
	t->local_viewer = model & NV10TCL_LIGHT_MODEL_LOCAL_VIEWER;
	t->vertex_specular = model & NV10TCL_LIGHT_MODEL_VERTEX_SPECULAR;
	t->separate_specular = model & NV10TCL_LIGHT_MODEL_SEPARATE_SPECULAR;
	t->secondary_on = reg[NV10TCL_SEPARATE_SPECULAR_ENABLE / 4];
	t->color_material = reg[NV10TCL_COLOR_MATERIAL / 4];
	t->need_eye_normal = t->lighting || t->any_texgen;
	load(t->ambient, reg, NV10TCL_LIGHT_MODEL_AMBIENT, 3);
	load(t->material, reg, NV10TCL_MATERIAL_FACTOR_R, 4);
	load(t->shininess, reg, NV10TCL_MATERIAL_SHININESS(0), 6);

	t->num_lights = 0;
	for (uint32_t i = 0; t->lighting && i < 8; i++) {
		uint32_t type = reg[NV10TCL_ENABLED_LIGHTS / 4] >> 2 * i & 3;

		if (!type)
			break;	/* lights behind a gap do not work */
		load_light(&t->light[t->num_lights++], reg, i, type);
	}

	t->fog = reg[NV10TCL_FOG_ENABLE / 4];
	t->fog_coord = reg[NV10TCL_FOG_COORD / 4];
	load(t->fog_k, reg, NV10TCL_FOG_COEFF(0), 3);
	load(t->fog_plane, reg, NV10TCL_FOG_PLANE(0), 4);
}

/* ---------------------------------------------------------------- maths */

static float dot3(const float *a, const float *b)
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static float dot4(const float *a, const float *b)
{
	return dot3(a, b) + a[3] * b[3];
}

static void transform(float out[4], const float m[16], const float v[4])
{
	for (int i = 0; i < 4; i++)
		out[i] = dot4(&m[i * 4], v);
}

/* Normalise v and return its former length. */
static float normalize(float v[3])
{
	float len2 = dot3(v, v), len = sqrtf(len2);

	if (len2 > 0) {
		v[0] /= len;
		v[1] /= len;
		v[2] /= len;
	}
	return len;
}

static float quantize(float v)	/* 0..1 to a whole number of 1/255 */
{
	v = v > 0 ? (v < 1 ? v : 1) : 0;	/* NaN becomes 0 */
	return (float)(int)(v * 255.0f + 0.5f);
}

/* ------------------------------------------------------------- lighting */

static float specular_term(const struct sw_tnl *t, const struct sw_light *l, const float n[3],
			   const float eye_dir[3], const float light_dir[3])
{
	const float *k = t->shininess;
	float num, den;

	if (l->type == NV10TCL_LIGHT_TYPE_DIRECTIONAL && !t->local_viewer) {
		float s = dot3(n, l->half);

		num = s + k[0];
		den = k[1] * s + k[2];
	} else {
		/* H is not normalised; its squared length moves into the curve. */
		float h[3] = { eye_dir[0] + light_dir[0], eye_dir[1] + light_dir[1],
			       eye_dir[2] + light_dir[2] };
		float s = dot3(n, h), hh = dot3(h, h);

		if (s < 0)
			return 0;
		num = s * s + k[3] * hh;
		den = k[4] * s * s + k[5] * hh;
	}
	return num > 0 && den > 0 ? num / den : 0;
}

static float spot_term(const struct sw_light *l, const float light_dir[3])
{
	float s = dot3(l->spot_dir, light_dir) + l->spot_dir[3];
	float den = l->spot_k[1] * s + l->spot_k[2];

	return s > 0 && den > 0 ? CEL_MAX((s + l->spot_k[0]) / den, 0.0f) : 0;
}

static void add_light(const struct sw_tnl *t, const struct sw_light *l, const float eye_pos[3],
		      const float n[3], const float eye_dir[3], const struct sw_input *in,
		      float col[3], float sec[3])
{
	const uint32_t cm = t->color_material;
	const float *col0 = in->v[CEL_ATTR_COLOR], *col1 = in->v[CEL_ATTR_COLOR2];
	float dir[3], att = 1, diff, spec;

	if (l->type == NV10TCL_LIGHT_TYPE_DIRECTIONAL) {
		memcpy(dir, l->dir, sizeof(dir));
	} else {
		float d;

		for (int i = 0; i < 3; i++)
			dir[i] = l->pos[i] - eye_pos[i];
		d = normalize(dir);
		if (d > l->range)
			return;
		att = 1 / (l->att[0] + l->att[1] * d + l->att[2] * d * d);
		if (l->type == NV10TCL_LIGHT_TYPE_SPOT)
			att *= spot_term(l, dir);
	}

	diff = dot3(n, dir);
	spec = diff > 0 ? specular_term(t, l, n, eye_dir, dir) : 0;
	diff = CEL_MAX(diff, 0.0f);
	for (int i = 0; i < 3; i++) {
		float a = l->ambient[i], d = l->diffuse[i], s = l->specular[i];

		if (cm & NV10TCL_COLOR_MATERIAL_AMBIENT)
			a *= col0[i];
		if (cm & NV10TCL_COLOR_MATERIAL_DIFFUSE)
			d *= col0[i];
		if (cm & NV10TCL_COLOR_MATERIAL_SPECULAR)
			s *= t->vertex_specular ? col1[i] : col0[i];
		col[i] += att * (a + diff * d);
		*(t->separate_specular ? &sec[i] : &col[i]) += att * spec * s;
	}
}

static void light_vertex(const struct sw_tnl *t, const float eye_pos[3], const float n[3],
			 const float eye_dir[3], const struct sw_input *in, float col[4], float sec[3])
{
	static const float infinite_viewer[3] = { 0, 0, 1 };
	const float *col0 = in->v[CEL_ATTR_COLOR];

	for (int i = 0; i < 3; i++) {
		col[i] = t->ambient[i];
		if (t->color_material & NV10TCL_COLOR_MATERIAL_AMBIENT)
			col[i] = col[i] * col0[i] + t->material[i];
		else if (t->color_material & NV10TCL_COLOR_MATERIAL_EMISSION)
			col[i] += col0[i];
	}
	col[3] = t->color_material & NV10TCL_COLOR_MATERIAL_DIFFUSE ? col0[3] : t->material[3];
	for (uint32_t i = 0; i < t->num_lights; i++)
		add_light(t, &t->light[i], eye_pos, n, t->local_viewer ? eye_dir : infinite_viewer,
			  in, col, sec);
}

/* --------------------------------------------------- texture coordinates */

static void make_texcoord(const struct sw_tnl *t, uint32_t u, const struct sw_input *in,
			  const float eye[4], const float n[3], const float eye_dir[3],
			  float out[4])
{
	float tc[4], refl[3] = { 0 };

	memcpy(tc, in->v[CEL_ATTR_TEX0 + u], sizeof(tc));
	if (t->any_texgen) {
		float d = 2 * dot3(n, eye_dir);

		for (int i = 0; i < 3; i++)
			refl[i] = d * n[i] - eye_dir[i];
	}
	for (int c = 0; c < 4; c++) {
		switch (t->texgen[u][c]) {
		case NV10TCL_TX_GEN_MODE_EYE_LINEAR:
			tc[c] = dot4(eye, t->tex_plane[u][c]);
			break;
		case NV10TCL_TX_GEN_MODE_OBJECT_LINEAR:
			tc[c] = dot4(in->v[CEL_ATTR_POS], t->tex_plane[u][c]);
			break;
		case NV10TCL_TX_GEN_MODE_SPHERE_MAP: {
			float m = refl[0] * refl[0] + refl[1] * refl[1] +
				  (refl[2] + 1) * (refl[2] + 1);

			if (c < 2)
				tc[c] = m > 0 ? 0.5f * refl[c] / sqrtf(m) + 0.5f : 0.5f;
			break;
		}
		case NV10TCL_TX_GEN_MODE_NORMAL_MAP:
			if (c < 3)
				tc[c] = n[c];
			break;
		case NV10TCL_TX_GEN_MODE_REFLECTION_MAP:
			if (c < 3)
				tc[c] = refl[c];
			break;
		default:
			break;
		}
	}
	if (t->tex_matrix_on[u])
		transform(out, t->tex_matrix[u], tc);
	else
		memcpy(out, tc, sizeof(tc));
}

/* --------------------------------------------------------------- vertex */

void sw_tnl_run(const struct sw_tnl *t, const struct sw_input *in, struct sw_vertex *out)
{
	const float w = t->weighting ? in->v[CEL_ATTR_WEIGHT][0] : 1;
	const float *pos = in->v[CEL_ATTR_POS];
	float eye[4], eye_pos[3], n[3] = { 0, 0, 1 }, eye_dir[3], distance;
	float col[4], sec[3] = { 0 };

	transform(eye, t->mv[0], pos);
	if (t->weighting) {
		float eye1[4], w0 = eye[3];

		transform(eye1, t->mv[1], pos);
		for (int i = 0; i < 4; i++)
			eye[i] = w * eye[i] + (1 - w) * eye1[i];
		if (t->eye_w_from_mv0)
			eye[3] = w0;
		transform(out->clip, t->proj, eye);
	} else {
		/* The projection register includes the modelview here. */
		transform(out->clip, t->proj, pos);
	}

	if (t->need_eye_normal) {
		const float *in_n = in->v[CEL_ATTR_NORMAL];

		for (int i = 0; i < 3; i++) {
			n[i] = dot3(&t->normal[0][i * 4], in_n);
			if (t->weighting)
				n[i] = w * n[i] + (1 - w) * dot3(&t->normal[1][i * 4], in_n);
		}
		if (t->normalize)
			normalize(n);
	}

	for (int i = 0; i < 3; i++) {
		eye_pos[i] = eye[3] != 0 ? eye[i] / eye[3] : eye[i];
		eye_dir[i] = t->eye[i] - eye_pos[i];
	}
	distance = normalize(eye_dir);

	if (t->lighting) {
		light_vertex(t, eye_pos, n, eye_dir, in, col, sec);
	} else {
		memcpy(col, in->v[CEL_ATTR_COLOR], sizeof(col));
		if (t->vertex_specular && t->separate_specular)
			memcpy(sec, in->v[CEL_ATTR_COLOR2], sizeof(sec));
	}
	for (int i = 0; i < 4; i++)
		out->attr[SW_COL + i] = quantize(col[i]);
	for (int i = 0; i < 3; i++)
		out->attr[SW_SEC + i] = t->secondary_on ? quantize(sec[i]) : 0;

	for (uint32_t u = 0; u < 2; u++) {
		if (t->tex_on[u])
			make_texcoord(t, u, in, eye, n, eye_dir, &out->attr[SW_TEX0 + 4 * u]);
		else
			memset(&out->attr[SW_TEX0 + 4 * u], 0, 4 * sizeof(float));
	}

	out->attr[SW_FOG] = 0;
	if (t->fog) {
		float d;

		switch (t->fog_coord) {
		case NV10TCL_FOG_COORD_FOG:
			d = in->v[CEL_ATTR_FOG][0];
			break;
		case NV10TCL_FOG_COORD_DIST_RADIAL:
			d = distance;
			break;
		default:
			d = dot3(eye_pos, t->fog_plane) + t->fog_plane[3];
			if (t->fog_coord == NV10TCL_FOG_COORD_DIST_ORTHOGONAL_ABS)
				d = fabsf(d);
		}
		out->attr[SW_FOG] = t->fog_k[0] + d * (t->fog_k[1] + d * t->fog_k[2]);
	}
	out->attr[SW_ONE] = 1;
}
