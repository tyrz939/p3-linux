/* SPDX-License-Identifier: MIT */
/* Row-major 4x4 matrices acting on column vectors. */
#include <math.h>
#ifdef __SSE__
#include <xmmintrin.h>	/* SSE1 only: the Pentium III has nothing newer */
#endif

#include "internal.h"

void cel_mat4_identity(cel_mat4 *out)
{
	*out = (cel_mat4){ { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 } };
}

#ifdef __SSE__
/* Same operations in the same order as the scalar versions: same results. */
void cel_mat4_mul(cel_mat4 *out, const cel_mat4 *a, const cel_mat4 *b)
{
	const __m128 b0 = _mm_loadu_ps(&b->m[0]), b1 = _mm_loadu_ps(&b->m[4]);
	const __m128 b2 = _mm_loadu_ps(&b->m[8]), b3 = _mm_loadu_ps(&b->m[12]);

	/* out may be a: every row is read before it is written. */
	for (int i = 0; i < 16; i += 4) {
		__m128 r = _mm_mul_ps(_mm_set1_ps(a->m[i]), b0);

		r = _mm_add_ps(r, _mm_mul_ps(_mm_set1_ps(a->m[i + 1]), b1));
		r = _mm_add_ps(r, _mm_mul_ps(_mm_set1_ps(a->m[i + 2]), b2));
		r = _mm_add_ps(r, _mm_mul_ps(_mm_set1_ps(a->m[i + 3]), b3));
		_mm_storeu_ps(&out->m[i], r);
	}
}

void cel_mat4_transform(float out[4], const cel_mat4 *m, const float v[4])
{
	__m128 c0 = _mm_loadu_ps(&m->m[0]), c1 = _mm_loadu_ps(&m->m[4]);
	__m128 c2 = _mm_loadu_ps(&m->m[8]), c3 = _mm_loadu_ps(&m->m[12]);
	__m128 r;

	_MM_TRANSPOSE4_PS(c0, c1, c2, c3);
	r = _mm_mul_ps(c0, _mm_set1_ps(v[0]));
	r = _mm_add_ps(r, _mm_mul_ps(c1, _mm_set1_ps(v[1])));
	r = _mm_add_ps(r, _mm_mul_ps(c2, _mm_set1_ps(v[2])));
	r = _mm_add_ps(r, _mm_mul_ps(c3, _mm_set1_ps(v[3])));
	_mm_storeu_ps(out, r);
}
#else
void cel_mat4_mul(cel_mat4 *out, const cel_mat4 *a, const cel_mat4 *b)
{
	cel_mat4 r;

	for (int i = 0; i < 4; i++) {
		const float *ra = &a->m[i * 4];

		for (int j = 0; j < 4; j++)
			r.m[i * 4 + j] = ra[0] * b->m[j] + ra[1] * b->m[4 + j] +
					 ra[2] * b->m[8 + j] + ra[3] * b->m[12 + j];
	}
	*out = r;
}

void cel_mat4_transform(float out[4], const cel_mat4 *m, const float v[4])
{
	float r[4];

	for (int i = 0; i < 4; i++)
		r[i] = m->m[i * 4] * v[0] + m->m[i * 4 + 1] * v[1] +
		       m->m[i * 4 + 2] * v[2] + m->m[i * 4 + 3] * v[3];
	memcpy(out, r, sizeof(r));
}
#endif

void cel_mat4_translate(cel_mat4 *out, float x, float y, float z)
{
	*out = (cel_mat4){ { 1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, z, 0, 0, 0, 1 } };
}

void cel_mat4_scale(cel_mat4 *out, float x, float y, float z)
{
	*out = (cel_mat4){ { x, 0, 0, 0, 0, y, 0, 0, 0, 0, z, 0, 0, 0, 0, 1 } };
}

static void normalize3(float v[3])
{
	float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);

	if (len > 0) {
		v[0] /= len;
		v[1] /= len;
		v[2] /= len;
	}
}

static void cross3(float out[3], const float a[3], const float b[3])
{
	out[0] = a[1] * b[2] - a[2] * b[1];
	out[1] = a[2] * b[0] - a[0] * b[2];
	out[2] = a[0] * b[1] - a[1] * b[0];
}

static float dot3(const float a[3], const float b[3])
{
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

void cel_mat4_rotate(cel_mat4 *out, float radians, float x, float y, float z)
{
	float v[3] = { x, y, z };
	float s = sinf(radians), c = cosf(radians), t = 1 - c;

	normalize3(v);
	*out = (cel_mat4){ {
		t * v[0] * v[0] + c, t * v[0] * v[1] - s * v[2], t * v[0] * v[2] + s * v[1], 0,
		t * v[0] * v[1] + s * v[2], t * v[1] * v[1] + c, t * v[1] * v[2] - s * v[0], 0,
		t * v[0] * v[2] - s * v[1], t * v[1] * v[2] + s * v[0], t * v[2] * v[2] + c, 0,
		0, 0, 0, 1,
	} };
}

void cel_mat4_look_at(cel_mat4 *out, const float eye[3], const float at[3], const float up[3])
{
	float f[3] = { at[0] - eye[0], at[1] - eye[1], at[2] - eye[2] };
	float s[3], u[3];

	normalize3(f);
	cross3(s, f, up);
	normalize3(s);
	cross3(u, s, f);
	*out = (cel_mat4){ {
		s[0], s[1], s[2], -dot3(s, eye),
		u[0], u[1], u[2], -dot3(u, eye),
		-f[0], -f[1], -f[2], dot3(f, eye),
		0, 0, 0, 1,
	} };
}

void cel_mat4_ortho(cel_mat4 *out, float l, float r, float b, float t, float n, float f)
{
	*out = (cel_mat4){ {
		2 / (r - l), 0, 0, -(r + l) / (r - l),
		0, 2 / (t - b), 0, -(t + b) / (t - b),
		0, 0, -2 / (f - n), -(f + n) / (f - n),
		0, 0, 0, 1,
	} };
}

void cel_mat4_perspective(cel_mat4 *out, float fovy, float aspect, float near, float far)
{
	float y = 1 / tanf(fovy * 0.5f);
	float zz = -1, zw = -2 * near;	/* limit for far -> infinity */

	if (far > 0) {
		zz = -(far + near) / (far - near);
		zw = -2 * far * near / (far - near);
	}
	*out = (cel_mat4){ {
		y / aspect, 0, 0, 0,
		0, y, 0, 0,
		0, 0, zz, zw,
		0, 0, -1, 0,
	} };
}

bool cel_mat4_invert_affine(cel_mat4 *out, const cel_mat4 *in)
{
	const float *m = in->m;
	float r0[3] = { m[0], m[1], m[2] };
	float r1[3] = { m[4], m[5], m[6] };
	float r2[3] = { m[8], m[9], m[10] };
	float t[3] = { m[3], m[7], m[11] };
	float c0[3], c1[3], c2[3];	/* columns of the adjugate */
	float det;

	cross3(c0, r1, r2);
	cross3(c1, r2, r0);
	cross3(c2, r0, r1);
	det = dot3(r0, c0);
	if (det == 0 || !isfinite(det)) {
		cel_mat4_identity(out);
		return false;
	}
	det = 1 / det;
	for (int i = 0; i < 3; i++) {
		float *row = &out->m[i * 4];

		row[0] = c0[i] * det;
		row[1] = c1[i] * det;
		row[2] = c2[i] * det;
		row[3] = -(row[0] * t[0] + row[1] * t[1] + row[2] * t[2]);
	}
	out->m[12] = out->m[13] = out->m[14] = 0;
	out->m[15] = 1;
	return true;
}

void cel_mat4_shadow_extrude(cel_mat4 *out, const float l[3], float k)
{
	*out = (cel_mat4){ {
		1 + k, 0, 0, -k * l[0],
		0, 1 + k, 0, -k * l[1],
		0, 0, 1 + k, -k * l[2],
		0, 0, 0, 1,
	} };
}

void cel_mat4_shadow_extrude_infinite(cel_mat4 *out, const float l[3])
{
	*out = (cel_mat4){ {
		1, 0, 0, -l[0],
		0, 1, 0, -l[1],
		0, 0, 1, -l[2],
		0, 0, 0, 0,
	} };
}

void cel_mat4_light_vector(cel_mat4 *out, const float l[3])
{
	*out = (cel_mat4){ {
		-1, 0, 0, l[0],
		0, -1, 0, l[1],
		0, 0, -1, l[2],
		0, 0, 0, 1,
	} };
}

/* Map [L - radius, L + radius] to [0, 1]. */
void cel_mat4_attenuation_xy(cel_mat4 *out, const float l[3], float radius)
{
	float s = 0.5f / radius;

	*out = (cel_mat4){ {
		s, 0, 0, 0.5f - s * l[0],
		0, s, 0, 0.5f - s * l[1],
		0, 0, 0, 0,
		0, 0, 0, 1,
	} };
}

void cel_mat4_attenuation_z(cel_mat4 *out, const float l[3], float radius)
{
	float s = 0.5f / radius;

	*out = (cel_mat4){ {
		0, 0, s, 0.5f - s * l[2],
		0, 0, 0, 0.5f,
		0, 0, 0, 0,
		0, 0, 0, 1,
	} };
}
