/* SPDX-License-Identifier: MIT */
/*
 * libcelsius test suite.
 *
 * Expected values come from outside the library: stream dwords are written out
 * by hand from the class 0x0096 method layout, and rendered pixels are compared
 * with closed-form geometry and lighting computed here in double precision.
 * The checksums at the end only pin down images that passed those tests.
 *
 *   test_celsius [--dump DIR] [--bench]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <drm/drm_fourcc.h>

#include "celsius/celsius.h"
#include "celsius/nv11_uapi.h"
#include "fake_drm.h"
#include "internal.h"	/* ring, backend hooks and texture memory */

#define PI 3.14159265358979323846
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static int checks, failures;
static const char *dump_dir;
static bool validate = true;	/* every submit, except in benchmarks */

#define CHECK(cond, ...)                                                          \
	do {                                                                      \
		checks++;                                                         \
		if (!(cond)) {                                                    \
			failures++;                                               \
			printf("  FAIL %s:%d: %s: ", __func__, __LINE__, #cond);  \
			printf(__VA_ARGS__);                                      \
			putchar('\n');                                            \
		}                                                                 \
	} while (0)

#define REQUIRE(cond, dev)                                                        \
	do {                                                                      \
		checks++;                                                         \
		if (!(cond)) {                                                    \
			printf("  FATAL %s:%d: %s: %s\n", __func__, __LINE__,     \
			       #cond, cel_last_error(dev));                       \
			exit(1);                                                  \
		}                                                                 \
	} while (0)

/* -------------------------------------------------------------- helpers */

struct ctx {
	cel_device *dev;
	cel_cmdbuf *cb;
	cel_target *rt;
	uint32_t w, h;
	uint32_t *px;
};

static struct ctx open_ctx_desc(uint32_t w, uint32_t h, cel_device_desc desc, cel_target_desc td)
{
	struct ctx c = { .w = w, .h = h };
	int err;

	desc.validate = validate;
	err = cel_device_open(&desc, &c.dev);
	if (err) {
		printf("  FATAL: cannot open device: %s\n", strerror(-err));
		exit(1);
	}
	td.width = w;
	td.height = h;
	REQUIRE(!cel_target_create(c.dev, &td, &c.rt), c.dev);
	REQUIRE(!cel_cmdbuf_create(c.dev, &c.cb), c.dev);
	c.px = calloc(w * h, 4);
	return c;
}

static struct ctx open_ctx(uint32_t w, uint32_t h)
{
	return open_ctx_desc(w, h, (cel_device_desc){ .backend = CEL_BACKEND_SW },
			     (cel_target_desc){ .color = CEL_FMT_A8R8G8B8, .depth = CEL_FMT_Z24S8 });
}

static void close_ctx(struct ctx *c)
{
	free(c->px);
	cel_cmdbuf_destroy(c->cb);
	cel_target_destroy(c->rt);
	cel_device_close(c->dev);
}

static void begin(struct ctx *c, uint32_t clear)
{
	cel_set_target(c->cb, c->rt);
	cel_clear(c->cb, CEL_CLEAR_ALL, clear, 1, 0);
}

static double submit_ms;	/* time spent in the last cel_submit() */

static double now_ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e3 + (double)t.tv_nsec * 1e-6;
}

/* Submit, wait, read back, and dump if asked to. */
static void finish(struct ctx *c, const char *name)
{
	double start = now_ms();
	uint32_t fence = cel_submit(c->cb);
	char path[256];

	submit_ms = now_ms() - start;
	REQUIRE(fence, c->dev);
	REQUIRE(!cel_wait_fence(c->dev, fence, 10000000000), c->dev);
	REQUIRE(!cel_target_read_color(c->rt, c->px), c->dev);
	if (dump_dir && name) {
		snprintf(path, sizeof(path), "%s/%s.png", dump_dir, name);
		CHECK(!cel_write_png(path, c->w, c->h, c->px), "%s", path);
	}
}

static uint32_t pixel(const struct ctx *c, uint32_t x, uint32_t y)
{
	return c->px[y * c->w + x];
}

/* Largest channel difference between an ARGB pixel and r, g, b in 0..255. */
static double rgb_error(uint32_t p, double r, double g, double b)
{
	return fmax(fabs((p >> 16 & 0xff) - r), fmax(fabs((p >> 8 & 0xff) - g), fabs((p & 0xff) - b)));
}

static double clamp01(double v)
{
	return v < 0 ? 0 : v > 1 ? 1 : v;
}

static uint32_t checksum(const struct ctx *c)
{
	uint32_t hash = 2166136261u;	/* FNV-1a */

	for (uint32_t i = 0; i < c->w * c->h; i++)
		for (int b = 0; b < 32; b += 8)
			hash = (hash ^ (c->px[i] >> b & 0xff)) * 16777619u;
	return hash;
}

/* Object space = pixels, y down, z in -1..1 with larger z nearer. */
static void pixel_space(struct ctx *c)
{
	cel_mat4 m;

	cel_mat4_ortho(&m, 0, (float)c->w, (float)c->h, 0, -1, 1);
	cel_matrix(c->cb, CEL_MAT_PROJ, &m);
}

/* Immediate-mode rectangle in pixel space, texture coordinates 0..s, 0..t. */
static void quad(struct ctx *c, float x, float y, float w, float h, float z, float s, float t)
{
	cel_imm_begin(c->cb, CEL_QUADS);
	cel_imm_texcoord(c->cb, 0, 0, 0, 0, 1);
	cel_imm_vertex(c->cb, x, y, z);
	cel_imm_texcoord(c->cb, 0, 0, t, 0, 1);
	cel_imm_vertex(c->cb, x, y + h, z);
	cel_imm_texcoord(c->cb, 0, s, t, 0, 1);
	cel_imm_vertex(c->cb, x + w, y + h, z);
	cel_imm_texcoord(c->cb, 0, s, 0, 0, 1);
	cel_imm_vertex(c->cb, x + w, y, z);
	cel_imm_end(c->cb);
}

static void color(struct ctx *c, uint32_t argb)
{
	cel_vertex_constant(c->cb, CEL_ATTR_COLOR, (float)(argb >> 16 & 0xff) / 255,
			    (float)(argb >> 8 & 0xff) / 255, (float)(argb & 0xff) / 255,
			    (float)(argb >> 24) / 255);
}

static cel_state *bake(struct ctx *c, const cel_state_desc *d)
{
	cel_state *s = cel_state_bake(c->dev, d);

	REQUIRE(s, c->dev);
	return s;
}

static cel_buffer *upload(struct ctx *c, const void *data, size_t size, cel_domain domain)
{
	cel_buffer *b;

	REQUIRE(!cel_buffer_create(c->dev, size, domain, &b), c->dev);
	memcpy(cel_buffer_map(b), data, size);
	return b;
}

/* ------------------------------------------------------------- encoding */

static void test_encoding(void)
{
	/* header = count << 18 | subchannel << 13 | method, bit 30 = no increment */
	static const uint32_t switch_rt[] = {
		0x00040100, 0, 0x00040100, 0, 0x00040100, 0,
		0x00040100, 0, 0x00040100, 0, 0x00040100, 0,
		0x00100208, 0x00000108,	/* linear, A8R8G8B8, Z24S8 */
	};
	static const uint32_t draw_arrays[] = {
		0x000413fc, 5,				/* BEGIN triangles */
		0x40081400, 0xff000003, 0x2b000103,	/* 256 from 3, 44 from 259 */
		0x000413fc, 0,
	};
	static const uint32_t draw_idx[] = {
		0x000413fc, 6,				/* BEGIN strip */
		0x00041100, 7,				/* the odd index, 32-bit */
		0x40080e00, 0x00020001, 0x00040003,	/* two pairs, low half first */
		0x000413fc, 0,
	};
	static const float verts[303][3];
	static const uint16_t idx[] = { 7, 1, 2, 3, 4 };
	struct ctx c = open_ctx(64, 64);
	cel_state *st = bake(&c, &(cel_state_desc){ 0 });
	cel_buffer *vb = upload(&c, verts, sizeof(verts), CEL_BUF_VRAM_LOW);
	const uint32_t *w;
	cel_rc_words rc;
	size_t n;

	cel_set_target(c.cb, c.rt);
	cel_bind(c.cb, st);
	cel_vbuf(c.cb, CEL_ATTR_POS, vb, 0, 12, CEL_F32x3);
	cel_draw_arrays(c.cb, CEL_TRIS, 3, 300);
	w = cel_cmdbuf_words(c.cb, &n);
	CHECK(memmem(w, n * 4, switch_rt, sizeof(switch_rt)), "target switch sequence missing");
	CHECK(!memcmp(w + n - COUNT(draw_arrays), draw_arrays, sizeof(draw_arrays)),
	      "DRAW_ARRAYS encoding");

	cel_draw_idx16(c.cb, CEL_TRI_STRIP, idx, 5);
	w = cel_cmdbuf_words(c.cb, &n);
	CHECK(!memcmp(w + n - COUNT(draw_idx), draw_idx, sizeof(draw_idx)), "index encoding");
	cel_cmdbuf_reset(c.cb);

	/* tex0 = 8, primary = 4, secondary = 5, spare0 = 0xc; alpha 0x10, invert 0x20 */
	CHECK(!cel_rc_encode(&cel_rc_preset_modulate, &rc, NULL), "modulate preset");
	CHECK(rc.in_rgb[0] == 0x08040000, "%#x", rc.in_rgb[0]);
	CHECK(rc.in_alpha[0] == 0x18140000, "%#x", rc.in_alpha[0]);
	CHECK(rc.out_rgb[0] == 0x000000c0, "%#x", rc.out_rgb[0]);
	CHECK(rc.out_alpha[0] == 0x000000c0, "%#x", rc.out_alpha[0]);
	CHECK(rc.out_rgb[1] >> 28 == 1, "one stage: %#x", rc.out_rgb[1]);
	CHECK(rc.final[0] == 0x200c0005, "%#x", rc.final[0]);
	CHECK((rc.final[1] & 0xffffff00) == 0x00001c00, "%#x", rc.final[1]);
	/* expand normal = 0x40, dot AB = bit 13 */
	CHECK(!cel_rc_encode(&cel_rc_preset_dot3_diffuse, &rc, NULL), "dot3 preset");
	CHECK(rc.in_rgb[0] == 0x48490000, "%#x", rc.in_rgb[0]);
	CHECK(rc.out_rgb[0] == 0x000020c0, "%#x", rc.out_rgb[0]);

	CHECK(cel_swizzle_offset(5, 3, 8, 8) == 27, "x=101 y=011 interleave to 011011");
	CHECK(cel_swizzle_offset(5, 1, 8, 2) == 11, "the long axis takes the upper bits");

	cel_buffer_destroy(vb);
	cel_state_free(st);
	close_ctx(&c);
}

/* ------------------------------------------------------------ validator */

static bool has_issue(const cel_validation *v, cel_issue_code code, bool warning)
{
	for (uint32_t i = 0; i < v->num_issues; i++)
		if (v->issue[i].code == code && v->issue[i].warning == warning)
			return true;
	return false;
}

static void test_validator(void)
{
	struct ctx c = open_ctx(64, 64);
	cel_device_info info;
	cel_validation v;
	uint32_t split;

	cel_device_get_info(c.dev, &info);
	split = info.vram_split;

#define NOP 0x00040100, 0
#define NOPS5 NOP, NOP, NOP, NOP, NOP
#define EXPECT(code, ...)                                                                    \
	do {                                                                                 \
		const uint32_t s_[] = { __VA_ARGS__ };                                       \
		bool ok_ = cel_validate_pushbuf(c.dev, s_, COUNT(s_), &v);                   \
		if ((code) == CEL_ISSUE_NONE)                                                \
			CHECK(ok_ && !v.num_issues, "unexpected: %s", v.issue[0].text);      \
		else                                                                         \
			CHECK(!ok_ && has_issue(&v, code, false), "not caught (%u errors)", v.errors); \
	} while (0)

	/* Z16 is implied by R5G6B5; asking for it raises DATA_ERROR. */
	EXPECT(CEL_ISSUE_NONE, 0x00040208, 0x103);
	EXPECT(CEL_ISSUE_BAD_VALUE, 0x00040208, 0x113);

	/* M2MF limits, as measured on NV11. */
	EXPECT(CEL_ISSUE_NONE, 0x00102314, 32767, 32767, 0x3fffff, 2047);
	EXPECT(CEL_ISSUE_BAD_VALUE, 0x00042314, 32768);
	EXPECT(CEL_ISSUE_BAD_VALUE, 0x0004231c, 0x400000);
	EXPECT(CEL_ISSUE_BAD_VALUE, 0x00042320, 2048);

	/* Render target switches need six NOPs. */
	EXPECT(CEL_ISSUE_NONE, NOPS5, NOP, 0x00080210, 0x10000, split);
	EXPECT(CEL_ISSUE_RT_NO_NOPS, NOPS5, 0x00080210, 0x10000, split);
	EXPECT(CEL_ISSUE_RT_NO_NOPS, 0x00040210, 0x10000);
	/* NOPs before a draw do not count for a switch after it. */
	EXPECT(CEL_ISSUE_RT_NO_NOPS, NOPS5, NOP, 0x000413fc, 5, 0x000413fc, 0, 0x00040210, 0x10000);
	/* Colour in the lower, depth in the upper half of VRAM. */
	EXPECT(CEL_ISSUE_BANK_SPLIT, NOPS5, NOP, 0x00040210, split);
	EXPECT(CEL_ISSUE_BANK_SPLIT, NOPS5, NOP, 0x00040214, split - 64);
	EXPECT(CEL_ISSUE_ALIGNMENT, NOPS5, NOP, 0x00040210, 0x10020);

	/* Vertex format: stride << 8 | components << 4 | type. */
	EXPECT(CEL_ISSUE_NONE, 0x00080000 | NV10TCL_VERTEX_ARRAY_OFFSET(0), 0x1000, 0x0c32);
	EXPECT(CEL_ISSUE_NONE, 0x00080000 | NV10TCL_VERTEX_ARRAY_OFFSET(0), 0x1000, 0xfc32);
	EXPECT(CEL_ISSUE_STRIDE, 0x00080000 | NV10TCL_VERTEX_ARRAY_OFFSET(0), 0x1000, 256 << 8 | 0x32);
	EXPECT(CEL_ISSUE_STRIDE, 0x00080000 | NV10TCL_VERTEX_ARRAY_OFFSET(3), 0x1000, 300 << 8 | 0x22);
	EXPECT(CEL_ISSUE_STRIDE, 0x00080000 | NV10TCL_VERTEX_ARRAY_OFFSET(0), 0x1000, 0x0e32);
	EXPECT(CEL_ISSUE_ALIGNMENT, 0x00080000 | NV10TCL_VERTEX_ARRAY_OFFSET(0), 0x1002, 0x0c32);

	/* Index range. */
	EXPECT(CEL_ISSUE_NONE, 0x000413fc, 5, 0x40041400, 0x0000ffff, 0x000413fc, 0);
	EXPECT(CEL_ISSUE_INDEX_RANGE, 0x000413fc, 5, 0x40041400, 0x0100ffff, 0x000413fc, 0);
	EXPECT(CEL_ISSUE_INDEX_RANGE, 0x000413fc, 5, 0x40040000 | NV10TCL_VB_ELEMENT_U32, 65536,
	       0x000413fc, 0);

	/* Structure. */
	EXPECT(CEL_ISSUE_MALFORMED, 0x00080100, 0);
	EXPECT(CEL_ISSUE_MALFORMED, 0xdeadbeef);
	EXPECT(CEL_ISSUE_MALFORMED, 0x20001000);
	EXPECT(CEL_ISSUE_UNKNOWN_METHOD, 0x00040104, 0);
	EXPECT(CEL_ISSUE_BEGIN_END, 0x000413fc, 5);
	EXPECT(CEL_ISSUE_BEGIN_END, 0x000413fc, 5, 0x000413fc, 5, 0x000413fc, 0);
	EXPECT(CEL_ISSUE_BEGIN_END, 0x000413fc, 5, 0x00040000 | NV10TCL_CULL_FACE, 0x405, 0x000413fc, 0);
	EXPECT(CEL_ISSUE_BAD_VALUE, 0x00040000 | NV10TCL_CULL_FACE, 0x1234);
	EXPECT(CEL_ISSUE_BAD_VALUE, 0x00040050, 1);
	EXPECT(CEL_ISSUE_LIGHT_GAP, 0x00040000 | NV10TCL_LIGHTING_ENABLE, 1,
	       0x00040000 | NV10TCL_ENABLED_LIGHTS, 0x11 & ~1, 0x000413fc, 5, 0x000413fc, 0);
#undef EXPECT

	/* The front end refuses the same mistakes while recording. */
	{
		cel_state *st = bake(&c, &(cel_state_desc){ 0 });
		cel_buffer *vb;

		REQUIRE(!cel_buffer_create(c.dev, 4096, CEL_BUF_VRAM_LOW, &vb), c.dev);
		cel_vbuf(c.cb, CEL_ATTR_POS, vb, 0, 256, CEL_F32x3);
		CHECK(cel_cmdbuf_error(c.cb) == -EINVAL, "stride 256 accepted");
		CHECK(!cel_submit(c.cb), "bad stream submitted");
		CHECK(strstr(cel_last_error(c.dev), "stride"), "%s", cel_last_error(c.dev));

		cel_set_target(c.cb, c.rt);
		cel_bind(c.cb, st);
		cel_vbuf(c.cb, CEL_ATTR_POS, vb, 0, 0, CEL_F32x3);
		cel_draw_arrays(c.cb, CEL_TRIS, 65535, 3);
		CHECK(cel_cmdbuf_error(c.cb) == -EINVAL, "vertex 65537 accepted");
		cel_cmdbuf_reset(c.cb);

		cel_set_target(c.cb, c.rt);
		cel_bind(c.cb, st);
		cel_vbuf(c.cb, CEL_ATTR_POS, vb, 0, 12, CEL_F32x3);
		cel_draw_arrays(c.cb, CEL_TRIS, 0, 342);
		CHECK(cel_cmdbuf_error(c.cb) == -EINVAL, "draw past the buffer accepted");
		cel_cmdbuf_reset(c.cb);
		cel_buffer_destroy(vb);
		cel_state_free(st);
	}
	CHECK(cel_wait_fence(c.dev, 12345, 0) == -EINVAL, "wait for a fence from the future");

	/* Disassembler. */
	{
		static const uint32_t s[] = { NOP, 0x000413fc, 5, 0x000413fc, 0 };
		char *text = NULL;
		size_t size = 0;
		FILE *f = open_memstream(&text, &size);

		cel_dump_pushbuf(f, s, COUNT(s));
		fclose(f);
		CHECK(strstr(text, "NOP") && strstr(text, "BEGIN_END"), "%s", text);
		free(text);
	}
	close_ctx(&c);
}

/* ------------------------------------------------------------ rendering */

static uint32_t render_triangle(struct ctx *c)
{
	static const struct {
		float x, y, z;
		uint32_t argb;
	} v[3] = {
		{ 20, 10, 0, 0xffff0000 }, { 40, 110, 0, 0xff00ff00 }, { 115, 60, 0, 0xff0000ff },
	};
	cel_state *st = bake(c, &(cel_state_desc){ .cull = CEL_CULL_BACK });
	cel_buffer *vb = upload(c, v, sizeof(v), CEL_BUF_AGP);

	begin(c, 0xff102030);
	pixel_space(c);
	cel_bind(c->cb, st);
	cel_vbuf(c->cb, CEL_ATTR_POS, vb, 0, 16, CEL_F32x3);
	cel_vbuf(c->cb, CEL_ATTR_COLOR, vb, 12, 16, CEL_ARGB8);
	cel_draw_arrays(c->cb, CEL_TRIS, 0, 3);
	finish(c, "triangle");
	cel_buffer_destroy(vb);
	cel_state_free(st);
	return checksum(c);
}

static void test_triangle(void)
{
	static const double p[3][2] = { { 20, 10 }, { 40, 110 }, { 115, 60 } };
	const double area = (p[1][0] - p[0][0]) * (p[2][1] - p[0][1]) -
			    (p[2][0] - p[0][0]) * (p[1][1] - p[0][1]);
	struct ctx c = open_ctx(128, 128);
	cel_frame_stats stats;
	double worst = 0;
	int bad = 0, inside = 0;

	render_triangle(&c);
	for (uint32_t y = 0; y < c.h; y++) {
		for (uint32_t x = 0; x < c.w; x++) {
			double l[3], lo;

			for (int i = 0; i < 3; i++) {
				const double *a = p[(i + 1) % 3], *b = p[(i + 2) % 3];

				l[i] = ((a[0] - x - 0.5) * (b[1] - y - 0.5) -
					(b[0] - x - 0.5) * (a[1] - y - 0.5)) / area;
			}
			lo = fmin(l[0], fmin(l[1], l[2]));
			if (lo > 0.002) {
				worst = fmax(worst, rgb_error(pixel(&c, x, y), l[0] * 255, l[1] * 255,
							      l[2] * 255));
				inside++;
			} else if (lo < -0.002) {
				bad += pixel(&c, x, y) != 0xff102030;
			}
		}
	}
	CHECK(inside > 4000 && worst <= 1.0, "colour off by %.2f", worst);
	CHECK(!bad, "%d pixels drawn outside", bad);

	cel_get_stats(c.dev, &stats);
	CHECK(stats.triangles == 1 && stats.draw_calls == 1 && stats.submits == 1, "stats");
	CHECK(fabs((double)stats.pixels - fabs(area) / 2) < 120, "%llu pixels, area %.0f",
	      (unsigned long long)stats.pixels, fabs(area) / 2);
	CHECK(stats.fragments == stats.pixels, "%llu fragments, though nothing rejects any",
	      (unsigned long long)stats.fragments);
	close_ctx(&c);
}

/* Pitches the tile regions take, without those that are slow at 16 bpp. */
static void test_tile_pitch(void)
{
	static const struct { uint32_t bytes, pitch; } want[] = {
		{ 1, 512 }, { 640 * 2, 1536 }, { 800 * 2, 2048 }, { 1024 * 2, 2048 },
		{ 640 * 4, 2560 }, { 800 * 4, 3584 }, { 1024 * 4, 4096 }, { 2048 * 4, 8192 },
	};

	for (size_t i = 0; i < sizeof(want) / sizeof(want[0]); i++)
		CHECK(cel_tile_pitch(want[i].bytes) == want[i].pitch, "%u bytes: pitch %u, not %u",
		      want[i].bytes, cel_tile_pitch(want[i].bytes), want[i].pitch);
}

/* Eight directional lights on a finely tessellated unit sphere. */
#define SPHERE_U 128
#define SPHERE_V 96

static void eight_lights(cel_light light[8])
{
	for (int i = 0; i < 8; i++) {
		double a = i * PI / 4, tilt = 0.3 + 0.15 * i;

		light[i] = (cel_light){
			.type = CEL_LIGHT_DIRECTIONAL,
			.direction = { (float)(-cos(a) * sin(tilt)), (float)(-sin(a) * sin(tilt)),
				       (float)-cos(tilt) },
			.diffuse = { i & 1 ? 0.35f : 0.05f, i & 2 ? 0.3f : 0.02f,
				     i & 4 ? 0.3f : 0.04f },
			.ambient = { 0.005f, 0.005f, 0.005f },
		};
	}
}

static uint32_t render_sphere(struct ctx *c)
{
	static float v[(SPHERE_V + 1) * (SPHERE_U + 1)][3];
	static uint16_t idx[SPHERE_V * SPHERE_U * 6];
	const cel_material mat = {
		.ambient = { 1, 1, 1 }, .diffuse = { 0.9f, 0.8f, 0.7f, 1 }, .emission = { 0.02f },
	};
	cel_state *st = bake(c, &(cel_state_desc){
		.lighting = true, .depth = CEL_DEPTH_LESS, .cull = CEL_CULL_BACK });
	cel_light light[8];
	cel_mat4 proj;
	cel_buffer *vb;
	size_t n = 0;

	for (int i = 0; i <= SPHERE_V; i++)
		for (int j = 0; j <= SPHERE_U; j++) {
			double t = i * PI / SPHERE_V, p = j * 2 * PI / SPHERE_U;
			float *o = v[i * (SPHERE_U + 1) + j];

			o[0] = (float)(sin(t) * cos(p));
			o[1] = (float)cos(t);
			o[2] = (float)(-sin(t) * sin(p));
		}
	for (int i = 0; i < SPHERE_V; i++)
		for (int j = 0; j < SPHERE_U; j++) {
			uint16_t a = (uint16_t)(i * (SPHERE_U + 1) + j), b = (uint16_t)(a + SPHERE_U + 1);
			const uint16_t q[6] = { a, b, (uint16_t)(b + 1), a, (uint16_t)(b + 1),
						(uint16_t)(a + 1) };

			memcpy(&idx[n], q, sizeof(q));
			n += 6;
		}
	vb = upload(c, v, sizeof(v), CEL_BUF_VRAM_LOW);
	eight_lights(light);
	begin(c, 0xff000000);
	cel_mat4_ortho(&proj, -1.1f, 1.1f, -1.1f, 1.1f, -2, 2);
	cel_matrix(c->cb, CEL_MAT_PROJ, &proj);
	cel_bind(c->cb, st);
	cel_lights(c->cb, 0xff, light);
	cel_set_material(c->cb, &mat);
	cel_scene_ambient(c->cb, 0.03f, 0.03f, 0.03f);
	cel_vbuf(c->cb, CEL_ATTR_POS, vb, 0, 12, CEL_F32x3);
	cel_vbuf(c->cb, CEL_ATTR_NORMAL, vb, 0, 12, CEL_F32x3);
	cel_draw_idx16(c->cb, CEL_TRIS, idx, (uint32_t)n);
	finish(c, "sphere_8_lights");
	cel_buffer_destroy(vb);
	cel_state_free(st);
	return checksum(c);
}

static void test_lit_sphere(void)
{
	static const double diffuse[3] = { 0.9, 0.8, 0.7 };
	struct ctx c = open_ctx(200, 200);
	cel_light light[8];
	double worst = 0;
	int n = 0;

	render_sphere(&c);
	eight_lights(light);
	for (uint32_t y = 0; y < c.h; y++) {
		for (uint32_t x = 0; x < c.w; x++) {
			double nx = ((x + 0.5) / c.w * 2 - 1) * 1.1, ny = (1 - (y + 0.5) / c.h * 2) * 1.1;
			double r2 = nx * nx + ny * ny, nz, rgb[3] = { 0.02, 0, 0 };

			if (r2 > 1.02)
				CHECK(pixel(&c, x, y) == 0xff000000, "stray pixel %u,%u", x, y);
			if (r2 > 0.92)
				continue;
			nz = sqrt(1 - r2);
			for (int k = 0; k < 3; k++) {
				rgb[k] += 0.03;
				for (int i = 0; i < 8; i++) {
					const float *d = light[i].direction;
					double nl = -(nx * d[0] + ny * d[1] + nz * d[2]);

					rgb[k] += light[i].ambient[k] +
						  fmax(nl, 0) * light[i].diffuse[k] * diffuse[k];
				}
			}
			worst = fmax(worst, rgb_error(pixel(&c, x, y), clamp01(rgb[0]) * 255,
						      clamp01(rgb[1]) * 255, clamp01(rgb[2]) * 255));
			n++;
		}
	}
	CHECK(n > 20000 && worst < 2.5, "lighting off by %.2f", worst);
	close_ctx(&c);
}

/* One lit pixel per case: a point has a single normal and no interpolation. */
static void test_light_models(void)
{
	struct ctx c = open_ctx(16, 16);
	cel_state *st = bake(&c, &(cel_state_desc){ .lighting = true, .local_viewer = true });
	cel_material mat = { .diffuse = { 1, 1, 1, 1 }, .specular = { 1, 1, 1 }, .shininess = 16 };
	const cel_light base = { .diffuse = { 0.8f, 0.4f, 0.2f } };
	cel_light l[5];
	cel_mat4 proj;
	double att = 1 / (1 + 0.5 * 2 + 0.25 * 4);

	for (size_t i = 0; i < COUNT(l); i++)
		l[i] = base;
	/* The point sits at (0, 0, -3) and faces the viewer. */
	l[0].type = CEL_LIGHT_POINT;	/* 2 above it */
	l[0].position[2] = -1;
	l[0].attenuation[0] = 1;
	l[0].attenuation[1] = 0.5f;
	l[0].attenuation[2] = 0.25f;
	l[1] = l[0];			/* same, but out of range */
	l[1].range = 1.5f;
	l[2].type = CEL_LIGHT_SPOT;	/* on the axis */
	l[2].position[2] = -1;
	l[2].direction[2] = -1;
	l[2].spot_cutoff = 0.5f;
	l[2].spot_exponent = 2;
	l[3] = l[2];			/* pointing away */
	l[3].direction[0] = 1;
	l[3].direction[2] = 0;
	l[4].type = CEL_LIGHT_DIRECTIONAL;	/* 60 degrees off, no highlight */
	l[4].direction[0] = -0.8660254f;
	l[4].direction[2] = -0.5f;

	begin(&c, 0);
	/* Tiny pixels keep the point next to the axis, yet on a pixel centre. */
	cel_mat4_ortho(&proj, -0.008f, 0.008f, -0.008f, 0.008f, 1, 10);
	cel_matrix(c.cb, CEL_MAT_PROJ, &proj);
	cel_bind(c.cb, st);
	cel_set_material(c.cb, &mat);
	for (int i = 0; i < 6; i++) {
		/* Move the viewport instead of the point, whose eye position matters. */
		cel_viewport(c.cb, -8 + i * 2, -8, 16, 16, 0, 1);
		if (i == 5) {	/* full highlight: L = N = V */
			l[4].direction[0] = 0;
			l[4].direction[2] = -1;
			memset(l[4].diffuse, 0, sizeof(l[4].diffuse));
			l[4].specular[0] = 0.5f;
			l[4].specular[1] = 1;
		}
		cel_lights(c.cb, 1, &l[i < 5 ? i : 4]);
		cel_imm_begin(c.cb, CEL_POINTS);
		cel_imm_normal(c.cb, 0, 0, 1);
		cel_imm_vertex(c.cb, 0.0005f, -0.0005f, -3);
		cel_imm_end(c.cb);
	}
	finish(&c, NULL);
#define AT(i) pixel(&c, (uint32_t)(i) * 2, 0)
	CHECK(rgb_error(AT(0), 204 * att, 102 * att, 51 * att) <= 1.5, "point light: %08x", AT(0));
	CHECK(rgb_error(AT(1), 0, 0, 0) <= 0, "light range: %08x", AT(1));
	CHECK(rgb_error(AT(2), 204, 102, 51) <= 2, "spot axis: %08x", AT(2));
	CHECK(rgb_error(AT(3), 0, 0, 0) <= 0, "outside the cone: %08x", AT(3));
	CHECK(rgb_error(AT(4), 102, 51, 25.5) <= 1, "directional: %08x", AT(4));
	CHECK(rgb_error(AT(5), 127.5, 255, 0) <= 1, "specular: %08x", AT(5));
#undef AT
	cel_state_free(st);
	close_ctx(&c);
}

/* Normal of the synthetic bump map at texel (x, y) of n. */
static void bump(int x, int y, int n, double out[3])
{
	double a = 0.5 * sin((x + 0.5) / n * 4 * PI), b = 0.5 * cos((y + 0.5) / n * 6 * PI);
	double len = sqrt(a * a + b * b + 1);

	out[0] = a / len;
	out[1] = b / len;
	out[2] = 1 / len;
}

static uint32_t pack_normal(const double n[3])
{
	uint32_t v = 0xff;

	for (int i = 0; i < 3; i++)
		v = v << 8 | (uint32_t)lrint((n[i] * 0.5 + 0.5) * 255);
	return v;
}

/* Quad over the z = 0 plane, (-1, -1) to (1, 1), filling the target. */
static const float plane[4][5] = {
	{ -1, 1, 0, 0, 0 }, { -1, -1, 0, 0, 1 }, { 1, -1, 0, 1, 1 }, { 1, 1, 0, 1, 0 },
};

static uint32_t render_dot3(struct ctx *c, const float light[3])
{
	enum { N = 64 };
	static uint32_t texels[N * N];
	cel_state_desc d = {
		.combiner = &cel_rc_preset_dot3_diffuse,
		.sampler = { { .min = CEL_FILTER_NEAREST, .mag = CEL_FILTER_NEAREST },
			     { .matrix = true } },
	};
	cel_texture *normal, *cube;
	cel_buffer *vb = upload(c, plane, sizeof(plane), CEL_BUF_AGP);
	cel_state *st;
	cel_mat4 m;

	for (int y = 0; y < N; y++)
		for (int x = 0; x < N; x++) {
			double n[3];

			bump(x, y, N, n);
			texels[y * N + x] = pack_normal(n);
		}
	REQUIRE(!cel_texture_create(c->dev, &(cel_texture_desc){ .width = N, .height = N }, &normal),
		c->dev);
	REQUIRE(!cel_texture_upload(normal, 0, 0, texels, 0), c->dev);
	REQUIRE(!cel_texture_create_normalization_cube(c->dev, 128, &cube), c->dev);
	d.tex[0] = normal;
	d.tex[1] = cube;
	st = bake(c, &d);

	begin(c, 0);
	cel_bind(c->cb, st);
	color(c, 0xffff8040);
	cel_mat4_light_vector(&m, light);
	cel_matrix(c->cb, CEL_MAT_TEX1, &m);
	cel_vbuf(c->cb, CEL_ATTR_POS, vb, 0, 20, CEL_F32x3);
	cel_vbuf(c->cb, CEL_ATTR_TEX0, vb, 12, 20, CEL_F32x2);
	cel_vbuf(c->cb, CEL_ATTR_TEX1, vb, 0, 20, CEL_F32x3);
	cel_draw_arrays(c->cb, CEL_QUADS, 0, 4);
	finish(c, "dot3");
	cel_state_free(st);
	cel_texture_destroy(normal);
	cel_texture_destroy(cube);
	cel_buffer_destroy(vb);
	return checksum(c);
}

static const float dot3_light[3] = { 0.3f, -0.2f, 0.6f };

static void test_dot3(void)
{
	struct ctx c = open_ctx(128, 128);
	double worst = 0;
	int lit = 0;

	render_dot3(&c, dot3_light);
	for (uint32_t y = 0; y < c.h; y++) {
		for (uint32_t x = 0; x < c.w; x++) {
			double l[3] = { dot3_light[0] - ((x + 0.5) / 64 - 1),
					dot3_light[1] - (1 - (y + 0.5) / 64), dot3_light[2] };
			double len = sqrt(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]), n[3], nl;

			bump((int)x / 2, (int)y / 2, 64, n);
			nl = clamp01((n[0] * l[0] + n[1] * l[1] + n[2] * l[2]) / len);
			lit += nl > 0.5;
			worst = fmax(worst, rgb_error(pixel(&c, x, y), nl * 255, nl * 128, nl * 64));
		}
	}
	/* Both vectors are quantised to 8 bits: up to 2 * sqrt(3) steps. */
	CHECK(lit > 3000 && worst <= 4.5, "N.L off by %.2f", worst);
	close_ctx(&c);
}

/*
 * Cube maps on NV11 are looked up with (s, t, q). Six faces in six colours show
 * which direction arrives, for every way to supply r and across state changes
 * that need a different texture matrix.
 */
static void test_cube_maps(void)
{
	static const uint32_t face_color[6] = {
		0xffff0000, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xff0000ff, 0xffffff00,
	};
	/* +X, -X, +Y, -Y, +Z, -Z, each clearly inside its face. */
	static const float dir[6][3] = {
		{ 1, 0.3f, -0.2f }, { -1, 0.3f, 0.2f }, { 0.2f, 1, -0.3f },
		{ 0.3f, -1, 0.2f }, { 0.3f, 0.2f, 1 }, { -0.2f, 0.3f, -1 },
	};
	enum { AUTO, USER_MATRIX, CUBE_Q, MODES };
	struct ctx c = open_ctx(60, 40);
	cel_state_desc d = { .combiner = &cel_rc_preset_replace };
	cel_texture *cube, *flat;
	cel_state *st[MODES], *st2d;
	uint32_t texels[16];
	cel_validation v;
	cel_mat4 half;

	REQUIRE(!cel_texture_create(c.dev, &(cel_texture_desc){ .kind = CEL_TEX_CUBE, .width = 4,
								.height = 4 }, &cube), c.dev);
	for (uint32_t f = 0; f < 6; f++) {
		for (int i = 0; i < 16; i++)
			texels[i] = face_color[f];
		REQUIRE(!cel_texture_upload(cube, f, 0, texels, 0), c.dev);
	}
	REQUIRE(!cel_texture_create(c.dev, &(cel_texture_desc){ .width = 4, .height = 4 }, &flat),
		c.dev);
	for (int i = 0; i < 16; i++)
		texels[i] = i % 4 < 2 ? 0xff808080 : 0xffffffff;
	REQUIRE(!cel_texture_upload(flat, 0, 0, texels, 0), c.dev);

	d.sampler[0] = (cel_sampler){ .min = CEL_FILTER_NEAREST, .mag = CEL_FILTER_NEAREST };
	d.tex[0] = cube;
	st[AUTO] = bake(&c, &d);
	d.sampler[0].cube_q = true;
	st[CUBE_Q] = bake(&c, &d);
	d.sampler[0].cube_q = false;
	d.sampler[0].matrix = true;
	st[USER_MATRIX] = bake(&c, &d);
	d.tex[0] = flat;
	st2d = bake(&c, &d);

	/* The user matrix belongs to 2D texturing and to USER_MATRIX alike. For
	 * directions, uniform scaling changes nothing. */
	cel_mat4_identity(&half);
	half.m[0] = half.m[5] = half.m[10] = 0.5f;

	begin(&c, 0);
	pixel_space(&c);
	cel_matrix(c.cb, CEL_MAT_TEX0, &half);
	for (int f = 0; f < 6; f++) {
		for (int mode = 0; mode < MODES; mode++) {
			const float *r = dir[f];

			cel_bind(c.cb, st[mode]);
			cel_imm_begin(c.cb, CEL_QUADS);
			if (mode == CUBE_Q)
				cel_imm_texcoord(c.cb, 0, r[0], r[1], 77, r[2]);
			else
				cel_imm_texcoord(c.cb, 0, r[0], r[1], r[2], 1);
			for (int i = 0; i < 4; i++)
				cel_imm_vertex(c.cb, (float)(f * 10 + (i / 2) * 10),
					       (float)(mode * 10 + (i == 1 || i == 2) * 10), 0);
			cel_imm_end(c.cb);
		}
		/* s = 0.75 is halved to 0.375: the grey half. */
		cel_bind(c.cb, st2d);
		cel_imm_begin(c.cb, CEL_QUADS);
		cel_imm_texcoord(c.cb, 0, 0.75f, 0.5f, 0, 1);
		for (int i = 0; i < 4; i++)
			cel_imm_vertex(c.cb, (float)(f * 10 + (i / 2) * 10),
				       (float)(30 + (i == 1 || i == 2) * 10), 0);
		cel_imm_end(c.cb);
	}
	finish(&c, "cube_maps");
	for (uint32_t f = 0; f < 6; f++) {
		for (uint32_t mode = 0; mode < MODES; mode++)
			CHECK(pixel(&c, f * 10 + 5, mode * 10 + 5) == face_color[f],
			      "face %u, mode %u: %08x", f, mode, pixel(&c, f * 10 + 5, mode * 10 + 5));
		CHECK(pixel(&c, f * 10 + 5, 35) == 0xff808080, "2D after a cube map: %08x",
		      pixel(&c, f * 10 + 5, 35));
	}

	/* What the hardware would get wrong is an error: no q in the array. */
	for (int comps = 3; comps <= 4; comps++) {
		cel_buffer *vb = upload(&c, dir, sizeof(dir), CEL_BUF_AGP);
		const uint32_t *w;
		size_t n;

		cel_set_target(c.cb, c.rt);
		cel_bind(c.cb, st[CUBE_Q]);
		cel_vbuf(c.cb, CEL_ATTR_POS, vb, 0, 12, CEL_F32x3);
		cel_vbuf(c.cb, CEL_ATTR_TEX0, vb, 0, 16, comps == 3 ? CEL_F32x3 : CEL_F32x4);
		cel_draw_arrays(c.cb, CEL_TRIS, 0, 3);
		w = cel_cmdbuf_words(c.cb, &n);
		CHECK(cel_validate_pushbuf(c.dev, w, n, &v) == (comps == 4) &&
		      has_issue(&v, CEL_ISSUE_CUBE_Q, false) == (comps == 3),
		      "cube_q with %d components", comps);
		cel_cmdbuf_reset(c.cb);

		/* The same once a flush has cut the draw off from its state. */
		cel_set_target(c.cb, c.rt);
		cel_bind(c.cb, st[CUBE_Q]);
		cel_vbuf(c.cb, CEL_ATTR_POS, vb, 0, 12, CEL_F32x3);
		cel_vbuf(c.cb, CEL_ATTR_TEX0, vb, 0, 16, CEL_F32x4);
		cel_draw_arrays(c.cb, CEL_TRIS, 0, 3);
		CHECK(!cel_flush(c.cb), "%s", cel_last_error(c.dev));
		cel_vbuf(c.cb, CEL_ATTR_TEX0, vb, 0, 16, comps == 3 ? CEL_F32x3 : CEL_F32x4);
		cel_draw_arrays(c.cb, CEL_TRIS, 0, 3);
		CHECK(cel_flush(c.cb) == (comps == 3 ? -EINVAL : 0), "cube_q with %d components after a flush",
		      comps);
		CHECK(cel_cmdbuf_validation(c.cb)->errors == (comps == 3), "the report of that flush");
		cel_cmdbuf_reset(c.cb);
		REQUIRE(!cel_wait_idle(c.dev), c.dev);
		cel_buffer_destroy(vb);
	}

	/* Without an array the constant counts, and that has all four. */
	{
		static const uint32_t two[] = { 0x00080c90, 0, 0 };	/* TX0_2F: no q */
		cel_buffer *vb = upload(&c, dir, sizeof(dir), CEL_BUF_AGP);
		struct cel_regs regs;
		uint32_t *copy;
		const uint32_t *w;
		size_t n;

		for (int f = 0; f < 6; f++) {
			const float quad4[4][3] = {
				{ 0, 0, 0 }, { 0, 40, 0 }, { 60, 40, 0 }, { 60, 0, 0 },
			};
			cel_buffer *pos = upload(&c, quad4, sizeof(quad4), CEL_BUF_AGP);

			begin(&c, 0);
			pixel_space(&c);
			cel_bind(c.cb, st[CUBE_Q]);
			cel_vbuf(c.cb, CEL_ATTR_POS, pos, 0, 12, CEL_F32x3);
			if (f & 1)
				CHECK(!cel_flush(c.cb), "%s", cel_last_error(c.dev));
			cel_vertex_constant(c.cb, CEL_ATTR_TEX0, dir[f][0], dir[f][1], 77, dir[f][2]);
			cel_draw_arrays(c.cb, CEL_QUADS, 0, 4);
			finish(&c, NULL);
			CHECK(pixel(&c, 30, 20) == face_color[f], "constant direction %d: %08x", f,
			      pixel(&c, 30, 20));
			cel_buffer_destroy(pos);
		}
		cel_set_target(c.cb, c.rt);
		cel_bind(c.cb, st[CUBE_Q]);
		cel_vbuf(c.cb, CEL_ATTR_POS, vb, 0, 12, CEL_F32x3);
		cel_draw_arrays(c.cb, CEL_TRIS, 0, 3);
		w = cel_cmdbuf_words(c.cb, &n);
		copy = malloc((n + COUNT(two) + 6) * 4);
		memcpy(copy, w, n * 4);
		memcpy(copy + n, two, sizeof(two));
		memcpy(copy + n + COUNT(two), copy + n - 6, 6 * 4);	/* that draw again */
		memset(&regs, 0, sizeof(regs));
		CHECK(cel_validate_stream(c.dev, copy, n, &regs, &v), "%s", v.issue[0].text);
		CHECK(!cel_validate_stream(c.dev, copy + n, COUNT(two) + 6, &regs, &v) &&
		      has_issue(&v, CEL_ISSUE_CUBE_Q, false), "a constant without q");
		CHECK(cel_validate_pushbuf(c.dev, copy + n, COUNT(two) + 6, &v),
		      "nothing is known about that state");
		free(copy);
		cel_cmdbuf_reset(c.cb);
		cel_buffer_destroy(vb);
	}

	/* Two answers to where q comes from. */
	d.tex[0] = cube;
	d.sampler[0].cube_q = true;
	CHECK(!cel_state_bake(c.dev, &d), "cube_q with a texture matrix");
	d.sampler[0].matrix = false;
	d.sampler[0].texgen = CEL_TEXGEN_REFLECTION_MAP;
	CHECK(!cel_state_bake(c.dev, &d), "cube_q with texgen");

	for (int mode = 0; mode < MODES; mode++)
		cel_state_free(st[mode]);
	cel_state_free(st2d);
	cel_texture_destroy(cube);
	cel_texture_destroy(flat);
	close_ctx(&c);
}

static const float atten_light[3] = { 0.25f, 0.125f, 0.4f };
#define ATTEN_RADIUS 0.9f

static uint32_t render_attenuation(struct ctx *c)
{
	cel_state_desc d = {
		.combiner = &cel_rc_preset_atten_2d1d,
		.sampler = { { .matrix = true, .wrap_s = CEL_WRAP_CLAMP, .wrap_t = CEL_WRAP_CLAMP },
			     { .matrix = true, .wrap_s = CEL_WRAP_CLAMP, .wrap_t = CEL_WRAP_CLAMP } },
	};
	cel_buffer *vb = upload(c, plane, sizeof(plane), CEL_BUF_AGP);
	cel_texture *xy, *z;
	cel_state *st;
	cel_mat4 m;

	REQUIRE(!cel_texture_create_attenuation_2d(c->dev, 128, &xy), c->dev);
	REQUIRE(!cel_texture_create_attenuation_1d(c->dev, 128, &z), c->dev);
	d.tex[0] = xy;
	d.tex[1] = z;
	st = bake(c, &d);
	begin(c, 0);
	cel_bind(c->cb, st);
	cel_mat4_attenuation_xy(&m, atten_light, ATTEN_RADIUS);
	cel_matrix(c->cb, CEL_MAT_TEX0, &m);
	cel_mat4_attenuation_z(&m, atten_light, ATTEN_RADIUS);
	cel_matrix(c->cb, CEL_MAT_TEX1, &m);
	for (int a = 0; a < 3; a++) {
		static const cel_attr attr[] = { CEL_ATTR_POS, CEL_ATTR_TEX0, CEL_ATTR_TEX1 };

		cel_vbuf(c->cb, attr[a], vb, 0, 20, CEL_F32x3);
	}
	cel_draw_arrays(c->cb, CEL_QUADS, 0, 4);
	finish(c, "attenuation");
	cel_state_free(st);
	cel_texture_destroy(xy);
	cel_texture_destroy(z);
	cel_buffer_destroy(vb);
	return checksum(c);
}

static void test_attenuation(void)
{
	struct ctx c = open_ctx(128, 128);
	double worst = 0;
	int dark = 0;

	render_attenuation(&c);
	for (uint32_t y = 0; y < c.h; y++) {
		for (uint32_t x = 0; x < c.w; x++) {
			double dx = (x + 0.5) / 64 - 1 - atten_light[0];
			double dy = 1 - (y + 0.5) / 64 - atten_light[1], dz = atten_light[2];
			double f = clamp01(1 - (dx * dx + dy * dy + dz * dz) /
					       (ATTEN_RADIUS * ATTEN_RADIUS)) * 255;

			worst = fmax(worst, rgb_error(pixel(&c, x, y), f, f, f));
			dark += f == 0;
		}
	}
	CHECK(worst <= 3, "attenuation off by %.2f", worst);
	CHECK(dark > 1000, "nothing lies outside the light radius");
	close_ctx(&c);
}

/* ------------------------------------------------------- stencil shadows */

/*
 * A square occluder hovers over the floor z = 0. Its shadow volume is one
 * static vertex buffer in which every corner appears with weight 1 and 0; the
 * T&L unit extrudes the latter through modelview 1.
 */
struct shadow_scene {
	float eye[3], light[3];
	bool infinite;		/* w = 0 row in MV1 instead of a finite extrusion */
};

#define OCC_Z 1.5f
#define OCC_R 0.6f	/* half size */

static const struct shadow_scene shadow_from_above = {
	{ 0.5f, -5, 4 }, { 0.8f, 0.4f, 4 }, true,
};

static uint32_t render_shadow(struct ctx *c, const struct shadow_scene *s, const char *name)
{
	static const float corner[4][2] = {	/* counter-clockwise from above */
		{ -OCC_R, -OCC_R }, { OCC_R, -OCC_R }, { OCC_R, OCC_R }, { -OCC_R, OCC_R },
	};
	static const float floor[4][3] = { { -4, -4, 0 }, { 4, -4, 0 }, { 4, 4, 0 }, { -4, 4, 0 } };
	static const uint16_t volume_idx[] = {
		0, 1, 2, 3,  7, 6, 5, 4,				/* caps */
		0, 4, 5, 1,  1, 5, 6, 2,  2, 6, 7, 3,  3, 7, 4, 0,	/* sides */
	};
	const cel_stencil on = { .enable = true, .read_mask = 0xff, .write_mask = 0xff };
	cel_stencil inc = on, dec = on, test = on;
	cel_state *ambient = bake(c, &(cel_state_desc){ .depth = CEL_DEPTH_LESS });
	cel_state *volume, *lit;
	float v[8][4];
	cel_buffer *vb, *fb;
	cel_mat4 proj, view, extrude, mv1;

	for (int i = 0; i < 8; i++) {
		v[i][0] = corner[i & 3][0];
		v[i][1] = corner[i & 3][1];
		v[i][2] = OCC_Z;
		v[i][3] = i < 4 ? 1 : 0;
	}
	vb = upload(c, v, sizeof(v), CEL_BUF_VRAM_LOW);
	fb = upload(c, floor, sizeof(floor), CEL_BUF_VRAM_LOW);

	/* z-fail: count volume faces behind the floor. */
	inc.fail = dec.fail = inc.zpass = dec.zpass = NV_STENCIL_KEEP;
	inc.zfail = NV_STENCIL_INCR_WRAP;
	dec.zfail = NV_STENCIL_DECR_WRAP;
	test.func = NV_CMP_EQUAL;
	test.fail = test.zfail = test.zpass = NV_STENCIL_KEEP;
	volume = bake(c, &(cel_state_desc){ .depth = CEL_DEPTH_LESS_NOWRITE, .stencil = inc,
					    .cull = CEL_CULL_FRONT,
					    .color_write_disable = CEL_NO_COLOR });
	lit = bake(c, &(cel_state_desc){ .depth = CEL_DEPTH_EQUAL_NOWRITE, .stencil = test,
					 .blend = CEL_BLEND_ADD });

	cel_mat4_perspective(&proj, 1.0f, (float)c->w / (float)c->h, 0.1f, 0);
	cel_mat4_look_at(&view, s->eye, (const float[3]){ 0, 0, 0 }, (const float[3]){ 0, 0, 1 });
	if (s->infinite)
		cel_mat4_shadow_extrude_infinite(&extrude, s->light);
	else
		cel_mat4_shadow_extrude(&extrude, s->light, 100);
	cel_mat4_mul(&mv1, &view, &extrude);

	begin(c, 0xff000000);
	cel_matrix(c->cb, CEL_MAT_PROJ, &proj);
	cel_matrix(c->cb, CEL_MAT_MV0, &view);
	cel_matrix(c->cb, CEL_MAT_MV1, &mv1);

	cel_bind(c->cb, ambient);
	color(c, 0xff202040);
	cel_vbuf(c->cb, CEL_ATTR_POS, fb, 0, 12, CEL_F32x3);
	cel_draw_arrays(c->cb, CEL_QUADS, 0, 4);

	cel_bind(c->cb, volume);
	cel_weighting(c->cb, true);
	cel_vbuf(c->cb, CEL_ATTR_POS, vb, 0, 16, CEL_F32x3);
	cel_vbuf(c->cb, CEL_ATTR_WEIGHT, vb, 12, 16, CEL_F32x1);
	cel_draw_idx16(c->cb, CEL_QUADS, volume_idx, COUNT(volume_idx));
	cel_set_cull(c->cb, CEL_CULL_BACK);
	cel_set_stencil(c->cb, &dec);
	cel_draw_idx16(c->cb, CEL_QUADS, volume_idx, COUNT(volume_idx));
	cel_weighting(c->cb, false);

	cel_bind(c->cb, lit);
	color(c, 0xffc0a060);
	cel_vbuf_none(c->cb);
	cel_vbuf(c->cb, CEL_ATTR_POS, fb, 0, 12, CEL_F32x3);
	cel_draw_arrays(c->cb, CEL_QUADS, 0, 4);
	finish(c, name);

	cel_state_free(ambient);
	cel_state_free(volume);
	cel_state_free(lit);
	cel_buffer_destroy(vb);
	cel_buffer_destroy(fb);
	return checksum(c);
}

/* Trace pixel centre (x, y): 0 = no floor, 1 = shadowed, 2 = lit. */
static int trace_floor(const struct ctx *c, const struct shadow_scene *s, double x, double y)
{
	double f[3], r[3], u[3], d[3], len = 0, t, p[2], k;
	double tan_y = tan(0.5), tan_x = tan_y * c->w / c->h;

	for (int i = 0; i < 3; i++)
		len += (double)s->eye[i] * s->eye[i];
	for (int i = 0; i < 3; i++)
		f[i] = -s->eye[i] / sqrt(len);
	len = sqrt(f[0] * f[0] + f[1] * f[1]);
	r[0] = f[1] / len;	/* f x (0, 0, 1) */
	r[1] = -f[0] / len;
	r[2] = 0;
	u[0] = r[1] * f[2] - r[2] * f[1];
	u[1] = r[2] * f[0] - r[0] * f[2];
	u[2] = r[0] * f[1] - r[1] * f[0];
	for (int i = 0; i < 3; i++)
		d[i] = f[i] + r[i] * (x / c->w * 2 - 1) * tan_x + u[i] * (1 - y / c->h * 2) * tan_y;
	if (d[2] >= 0)
		return 0;
	t = -s->eye[2] / d[2];
	for (int i = 0; i < 2; i++) {
		p[i] = s->eye[i] + t * d[i];
		if (fabs(p[i]) > 4)
			return 0;
	}
	/* Where does the ray from the floor to the light cross the occluder? */
	k = OCC_Z / s->light[2];
	for (int i = 0; i < 2; i++)
		if (fabs(p[i] + k * (s->light[i] - p[i])) > OCC_R)
			return 2;
	return 1;
}

/* Number of pixels that differ from the ray tracer, silhouettes excluded. */
static int shadow_errors(const struct ctx *c, const struct shadow_scene *s, int count[3])
{
	static const uint32_t expect[3] = { 0xff000000, 0xff202040, 0xffe0c0a0 };
	int bad = 0;

	for (uint32_t y = 0; y < c->h; y++) {
		for (uint32_t x = 0; x < c->w; x++) {
			int k = trace_floor(c, s, x + 0.5, y + 0.5);
			bool edge = false;

			for (int i = 0; i < 4; i++)
				edge |= trace_floor(c, s, x + (i & 1), y + (i >> 1)) != k;
			if (edge)
				continue;
			count[k]++;
			bad += (pixel(c, x, y) & 0xffffff) != (expect[k] & 0xffffff);
		}
	}
	return bad;
}

static void test_shadow_volumes(void)
{
	/* The second eye is inside the volume, where z-pass counting fails. */
	struct shadow_scene scenes[2] = {
		shadow_from_above, { { -0.1f, -0.6f, 0.9f }, { 0.8f, 0.4f, 4 }, true },
	};

	for (int hw = 0; hw < 2; hw++) {
		struct ctx c = open_ctx_desc(160, 120, (cel_device_desc){
			.backend = CEL_BACKEND_SW, .sw_eye_w_from_mv0 = hw,
		}, (cel_target_desc){ .color = CEL_FMT_X8R8G8B8, .depth = CEL_FMT_Z24S8 });

		for (int i = 0; i < 4; i++) {
			struct shadow_scene s = scenes[i & 1];
			int count[3] = { 0 }, bad;
			char name[32];

			s.infinite = i < 2;
			snprintf(name, sizeof(name), "shadow_%s_%s%d", hw ? "mv0w" : "blend",
				 s.infinite ? "inf" : "fin", i & 1);
			render_shadow(&c, &s, name);
			bad = shadow_errors(&c, &s, count);
			CHECK(count[1] > 300 && count[2] > 300, "%s: dull scene %d/%d", name, count[1],
			      count[2]);
			/* The w = 0 row cannot work if w comes from modelview 0 alone. */
			if (hw && s.infinite)
				CHECK(bad, "%s unexpectedly works", name);
			else
				CHECK(!bad, "%s: %d wrong pixels", name, bad);
		}
		close_ctx(&c);
	}
	/* The validator points out the risky variant. */
	{
		struct ctx c = open_ctx(64, 64);
		cel_state *st = bake(&c, &(cel_state_desc){ 0 });
		const uint32_t *w;
		cel_validation v;
		cel_mat4 m;
		size_t n;

		cel_set_target(c.cb, c.rt);
		cel_bind(c.cb, st);
		cel_weighting(c.cb, true);
		cel_mat4_shadow_extrude_infinite(&m, dot3_light);
		cel_matrix(c.cb, CEL_MAT_MV1, &m);
		quad(&c, 0, 0, 1, 1, 0, 1, 1);
		w = cel_cmdbuf_words(c.cb, &n);
		CHECK(cel_validate_pushbuf(c.dev, w, n, &v) && has_issue(&v, CEL_ISSUE_WEIGHTED_W, true),
		      "no warning about MV1's w");
		cel_cmdbuf_reset(c.cb);
		cel_state_free(st);
		close_ctx(&c);
	}
}

/* ------------------------------------------------------------- textures */

static cel_texture *make_texture(struct ctx *c, cel_texture_desc d, const void *data)
{
	cel_texture *t;

	REQUIRE(!cel_texture_create(c->dev, &d, &t), c->dev);
	if (data)
		REQUIRE(!cel_texture_upload(t, 0, 0, data, 0), c->dev);
	return t;
}

/* Draw tex over w x h pixels at (x, y) and coordinates 0..s, 0..t. */
static void draw_texture(struct ctx *c, cel_texture *tex, cel_sampler sampler, int x, int y, int w,
			 int h, float s, float t)
{
	cel_state *st = bake(c, &(cel_state_desc){ .combiner = &cel_rc_preset_replace, .tex = { tex },
						   .sampler = { sampler } });

	cel_bind(c->cb, st);	/* copies, so the state can go right away */
	quad(c, (float)x, (float)y, (float)w, (float)h, 0, s, t);
	cel_state_free(st);
}

static void test_textures(void)
{
	const cel_sampler nearest = { .min = CEL_FILTER_NEAREST, .mag = CEL_FILTER_NEAREST };
	struct ctx c = open_ctx(128, 64);
	uint32_t rgba[8 * 4], rect[6 * 3];
	uint16_t rgb565[4] = { 0xf800, 0x07e0, 0x001f, 0xffff };
	/* DXT1: red and blue endpoints; the four rows use index 0, 1, 2 and 3. */
	static const uint8_t dxt[8] = { 0x00, 0xf8, 0x1f, 0x00, 0x00, 0x55, 0xaa, 0xff };
	static const uint32_t two[2] = { 0xff000000, 0xffffffff };
	cel_texture *t[6];
	cel_mat4 m;
	int bad = 0;

	for (uint32_t i = 0; i < COUNT(rgba); i++)
		rgba[i] = 0xff000000 | i * 0x070503;
	for (uint32_t i = 0; i < COUNT(rect); i++)
		rect[i] = 0xff000000 | i * 0x0d0b07;
	t[0] = make_texture(&c, (cel_texture_desc){ .width = 8, .height = 4 }, rgba);
	t[1] = make_texture(&c, (cel_texture_desc){ .kind = CEL_TEX_RECT, .width = 6, .height = 3 }, rect);
	t[2] = make_texture(&c, (cel_texture_desc){ .format = CEL_FMT_DXT1, .width = 4, .height = 4 }, dxt);
	t[3] = make_texture(&c, (cel_texture_desc){ .format = CEL_FMT_R5G6B5, .width = 4, .height = 1 },
			    rgb565);
	t[4] = make_texture(&c, (cel_texture_desc){ .width = 2, .height = 1, .agp = true }, two);
	t[5] = make_texture(&c, (cel_texture_desc){ .width = 8, .height = 8, .levels = 4 }, NULL);
	for (uint32_t l = 0; l < 4; l++) {	/* a different grey in each level */
		uint32_t texels[64];

		for (int i = 0; i < 64; i++)
			texels[i] = 0xff000000 | (l + 1) * 0x202020;
		REQUIRE(!cel_texture_upload(t[5], 0, l, texels, (8u >> l) * 4), c.dev);
	}

	begin(&c, 0xff000000);
	pixel_space(&c);
	draw_texture(&c, t[0], nearest, 0, 0, 16, 8, 2, 2);		/* repeats twice */
	draw_texture(&c, t[1], nearest, 16, 0, 6, 3, 6, 3);
	draw_texture(&c, t[2], nearest, 24, 0, 4, 4, 1, 1);
	draw_texture(&c, t[3], nearest, 32, 0, 4, 1, 1, 1);
	draw_texture(&c, t[4], (cel_sampler){ .wrap_s = CEL_WRAP_CLAMP }, 0, 16, 64, 4, 1, 1);
	/* 8 texels over 8, 4, 2 and 1 pixels pick levels 0 to 3. */
	for (int l = 0; l < 4; l++)
		draw_texture(&c, t[5], (cel_sampler){ .min = CEL_FILTER_NEAREST_MIP_NEAREST }, l * 8, 24,
			     8 >> l, 8 >> l, 1, 1);
	/* Projective: q = 2 halves the coordinates. */
	cel_mat4_identity(&m);
	m.m[15] = 2;
	cel_matrix(c.cb, CEL_MAT_TEX0, &m);
	draw_texture(&c, t[0], (cel_sampler){ .min = CEL_FILTER_NEAREST, .mag = CEL_FILTER_NEAREST,
					      .matrix = true }, 64, 0, 4, 2, 1, 1);
	finish(&c, "textures");

	for (uint32_t y = 0; y < 8; y++)
		for (uint32_t x = 0; x < 16; x++)
			bad += pixel(&c, x, y) != rgba[y % 4 * 8 + x % 8];
	CHECK(!bad, "%d swizzled texels wrong", bad);
	for (uint32_t i = 0; i < 18; i++)
		bad += pixel(&c, 16 + i % 6, i / 6) != rect[i];
	CHECK(!bad, "%d RECT texels wrong", bad);
	CHECK(pixel(&c, 24, 0) == 0xffff0000 && pixel(&c, 27, 1) == 0xff0000ff &&
	      rgb_error(pixel(&c, 25, 2), 170, 0, 85) <= 1 && rgb_error(pixel(&c, 26, 3), 85, 0, 170) <= 1,
	      "DXT1 %08x %08x %08x %08x", pixel(&c, 24, 0), pixel(&c, 27, 1), pixel(&c, 25, 2),
	      pixel(&c, 26, 3));
	CHECK(pixel(&c, 32, 0) == 0xffff0000 && pixel(&c, 33, 0) == 0xff00ff00 &&
	      pixel(&c, 34, 0) == 0xff0000ff && pixel(&c, 35, 0) == 0xffffffff, "R5G6B5");
	for (uint32_t x = 0; x < 64; x++) {	/* linear ramp between the texel centres */
		double v = clamp01((x + 0.5) / 32 - 0.5) * 255;

		CHECK(rgb_error(pixel(&c, x, 17), v, v, v) <= 1.5, "bilinear at %u: %08x", x,
		      pixel(&c, x, 17));
	}
	for (uint32_t l = 0; l < 4; l++)
		CHECK(pixel(&c, l * 8, 24) == (0xff000000 | (l + 1) * 0x202020), "mip level %u: %08x", l,
		      pixel(&c, l * 8, 24));
	for (uint32_t i = 0; i < 8; i++)
		bad += pixel(&c, 64 + i % 4, i / 4) != rgba[i / 4 * 8 + i % 4];
	CHECK(!bad, "projective texturing");

	for (size_t i = 0; i < COUNT(t); i++)
		cel_texture_destroy(t[i]);
	close_ctx(&c);
}

/* -------------------------------------------------------- pixel pipeline */

static void rect_with(struct ctx *c, const cel_state_desc *d, uint32_t argb, float x, float y, float z)
{
	cel_state *st = bake(c, d);

	cel_bind(c->cb, st);
	color(c, argb);
	quad(c, x, y, 8, 8, z, 1, 1);
	cel_state_free(st);
}

static void test_pixel_pipeline(void)
{
	struct ctx c = open_ctx(64, 32);
	cel_state_desc d;
	uint32_t *depth = malloc(64 * 32 * 4);
	uint8_t *stencil = malloc(64 * 32);

	begin(&c, 0xff404040);
	pixel_space(&c);

	d = (cel_state_desc){ .blend = CEL_BLEND_ALPHA };
	rect_with(&c, &d, 0x80ff0000, 0, 0, 0);
	d = (cel_state_desc){ .blend = CEL_BLEND_MODULATE };
	rect_with(&c, &d, 0xffff8000, 8, 0, 0);
	d = (cel_state_desc){ .color_write_disable = CEL_NO_RED | CEL_NO_ALPHA };
	rect_with(&c, &d, 0x00ffffff, 16, 0, 0);
	d = (cel_state_desc){ .alpha_func = NV_CMP_GREATER, .alpha_ref = 100 };
	rect_with(&c, &d, 0x64ffffff, 24, 0, 0);
	rect_with(&c, &d, 0x65ffffff, 32, 0, 0);
	/* Depth: window z = (1 - z) / 2, and an equal value fails LESS. */
	d = (cel_state_desc){ .depth = CEL_DEPTH_LESS };
	rect_with(&c, &d, 0xff00ff00, 40, 0, 0.5f);
	rect_with(&c, &d, 0xffff0000, 40, 0, 0.5f);
	rect_with(&c, &d, 0xffff0000, 40, 0, 0.0f);
	rect_with(&c, &d, 0xff0000ff, 48, 0, 0.0f);
	rect_with(&c, &d, 0xff00ffff, 48, 0, 0.75f);

	/* Scissor. */
	cel_scissor(c.cb, 2, 10, 3, 4);
	d = (cel_state_desc){ 0 };
	rect_with(&c, &d, 0xffffffff, 0, 8, 0);
	cel_scissor_off(c.cb);

	/* Stencil: count to 2, then draw where it equals 2 after a masked clear. */
	d = (cel_state_desc){ .stencil = { .enable = true, .read_mask = 0xff, .write_mask = 0xff,
					   .fail = NV_STENCIL_KEEP, .zfail = NV_STENCIL_KEEP,
					   .zpass = NV_STENCIL_INCR } };
	rect_with(&c, &d, 0xff000000, 8, 8, 0);
	rect_with(&c, &d, 0xff000000, 12, 8, 0);
	d.stencil.func = NV_CMP_EQUAL;
	d.stencil.ref = 2;
	d.stencil.zpass = NV_STENCIL_INVERT;
	rect_with(&c, &d, 0xffffff00, 10, 8, 0);
	finish(&c, "pixel_pipeline");
	REQUIRE(!cel_target_read_depth(c.rt, depth, stencil), c.dev);

	/* 0x40 * (1 - 128/255) = 31.9 */
	CHECK(rgb_error(pixel(&c, 1, 1), 128 + 31.9, 31.9, 31.9) <= 1, "alpha blend %08x", pixel(&c, 1, 1));
	CHECK(rgb_error(pixel(&c, 9, 1), 64, 32, 0) <= 1, "modulate %08x", pixel(&c, 9, 1));
	CHECK(pixel(&c, 17, 1) == 0xff40ffff, "colour mask %08x", pixel(&c, 17, 1));
	CHECK(pixel(&c, 25, 1) == 0xff404040, "alpha test let %08x through", pixel(&c, 25, 1));
	CHECK(pixel(&c, 33, 1) == 0x65ffffff, "alpha test stopped %08x", pixel(&c, 33, 1));
	CHECK(pixel(&c, 41, 1) == 0xff00ff00, "depth test %08x", pixel(&c, 41, 1));
	CHECK(pixel(&c, 49, 1) == 0xff00ffff, "depth test %08x", pixel(&c, 49, 1));
	CHECK(labs((long)depth[1 * 64 + 41] - 0x3fffff) <= 1, "depth %#x", depth[64 + 41]);
	CHECK(labs((long)depth[1 * 64 + 49] - 0x1fffff) <= 1, "depth %#x", depth[64 + 49]);
	CHECK(depth[0] == 0xffffff, "cleared depth %#x", depth[0]);
	for (uint32_t y = 8; y < 16; y++)
		for (uint32_t x = 0; x < 8; x++) {
			bool in = x >= 2 && x < 5 && y >= 10 && y < 14;

			CHECK(pixel(&c, x, y) == (in ? 0xffffffff : 0xff404040), "scissor %u,%u", x, y);
		}
	CHECK(stencil[9 * 64 + 9] == 1 && stencil[9 * 64 + 13] == 0xfd && stencil[9 * 64 + 18] == 1,
	      "stencil %u %u %u", stencil[9 * 64 + 9], stencil[9 * 64 + 13], stencil[9 * 64 + 18]);
	CHECK(pixel(&c, 13, 9) == 0xffffff00 && pixel(&c, 11, 9) == 0xff000000, "stencil test");

	/* Clearing one of depth and stencil leaves the other alone. */
	cel_set_target(c.cb, c.rt);
	cel_clear(c.cb, CEL_CLEAR_STENCIL, 0, 0, 0x5a);
	finish(&c, NULL);
	REQUIRE(!cel_target_read_depth(c.rt, depth, stencil), c.dev);
	CHECK(stencil[9 * 64 + 13] == 0x5a && labs((long)depth[64 + 41] - 0x3fffff) <= 1, "stencil clear");
	cel_set_target(c.cb, c.rt);
	cel_clear(c.cb, CEL_CLEAR_DEPTH, 0, 0.5f, 0);
	finish(&c, NULL);
	REQUIRE(!cel_target_read_depth(c.rt, depth, stencil), c.dev);
	CHECK(stencil[9 * 64 + 13] == 0x5a && labs((long)depth[64 + 41] - 0x7fffff) <= 1, "depth clear");

	free(depth);
	free(stencil);
	close_ctx(&c);
}

/* Z16 has no stencil, and drawing with it must not turn off that of Z24S8. */
static void test_stencil_formats(void)
{
	struct ctx c = open_ctx(16, 16);
	const cel_target_desc td = { .width = 16, .height = 16, .color = CEL_FMT_R5G6B5,
				     .depth = CEL_FMT_Z16 };
	cel_state *plain = bake(&c, &(cel_state_desc){ 0 });
	cel_state *masked = bake(&c, &(cel_state_desc){
		.stencil = { .enable = true, .func = NV_CMP_EQUAL, .ref = 1, .read_mask = 0xff,
			     .write_mask = 0xff, .fail = NV_STENCIL_KEEP, .zfail = NV_STENCIL_KEEP,
			     .zpass = NV_STENCIL_KEEP } });
	uint32_t px[16 * 16];
	cel_target *rt16;

	REQUIRE(!cel_target_create(c.dev, &td, &rt16), c.dev);
	for (int i = 0; i < 4; i++) {
		const bool pass = i & 1;

		cel_set_target(c.cb, rt16);
		cel_clear(c.cb, CEL_CLEAR_ALL, 0, 1, 0);
		pixel_space(&c);
		cel_bind(c.cb, plain);
		color(&c, 0xff00ff00);
		quad(&c, 0, 0, 16, 16, 0, 0, 0);

		cel_set_target(c.cb, c.rt);
		cel_clear(c.cb, CEL_CLEAR_ALL, 0xff000000, 1, pass);
		cel_bind(c.cb, masked);
		color(&c, 0xffff0000);
		quad(&c, 0, 0, 16, 16, 0, 0, 0);
		finish(&c, NULL);
		CHECK(pixel(&c, 8, 8) == (pass ? 0xffff0000 : 0xff000000), "round %d: %08x", i,
		      pixel(&c, 8, 8));
		REQUIRE(!cel_target_read_color(rt16, px), c.dev);
		CHECK(px[8 * 16 + 8] == 0xff00ff00, "round %d: %08x in 16 bits", i, px[8 * 16 + 8]);
	}
	cel_target_destroy(rt16);
	cel_state_free(plain);
	cel_state_free(masked);
	close_ctx(&c);
}

static void test_fog(void)
{
	static const cel_fog_mode mode[] = { CEL_FOG_LINEAR, CEL_FOG_EXP, CEL_FOG_EXP2 };
	struct ctx c = open_ctx(32, 8);
	cel_rc_desc rc = cel_rc_preset_color;
	cel_state *st;
	cel_mat4 m;

	rc.d = CEL_RC_ZERO;
	CHECK(!cel_rc_add_fog(&rc), "cannot fog the colour preset");
	st = bake(&c, &(cel_state_desc){ .combiner = &rc });
	begin(&c, 0);
	cel_mat4_ortho(&m, 0, 32, 8, 0, 0, 20);
	cel_matrix(c.cb, CEL_MAT_PROJ, &m);
	cel_bind(c.cb, st);
	color(&c, 0xffff0000);
	for (int i = 0; i < 3; i++) {
		cel_set_fog(c.cb, &(cel_fog){ .enable = true, .mode = mode[i],
					      .source = CEL_FOG_PLANAR, .start = 2, .end = 12,
					      .density = 0.1f, .color = 0xff0000ff });
		quad(&c, (float)i * 8, 0, 8, 8, -5, 1, 1);
	}
	finish(&c, "fog");
	for (uint32_t i = 0; i < 3; i++) {	/* at distance 5 */
		const double f[3] = { 0.7, exp(-0.5), exp(-0.25) };

		/* The curves are the pixel pipe's 9-bit approximations. */
		CHECK(rgb_error(pixel(&c, i * 8 + 4, 4), f[i] * 255, 0, 255 - f[i] * 255) <= 3,
		      "fog mode %u: %08x, expected %.1f", i, pixel(&c, i * 8 + 4, 4), f[i] * 255);
	}
	cel_state_free(st);
	close_ctx(&c);
}

/* Every primitive type tiles the same 32 x 32 square exactly once. */
static void test_primitives(void)
{
	static const struct {
		cel_prim prim;
		uint8_t n, v[12][2];
	} p[] = {
		{ CEL_TRIS, 6, { { 0, 0 }, { 0, 32 }, { 32, 32 }, { 0, 0 }, { 32, 32 }, { 32, 0 } } },
		{ CEL_QUADS, 4, { { 0, 0 }, { 0, 32 }, { 32, 32 }, { 32, 0 } } },
		{ CEL_TRI_STRIP, 6, { { 0, 0 }, { 0, 32 }, { 16, 0 }, { 16, 32 }, { 32, 0 }, { 32, 32 } } },
		{ CEL_QUAD_STRIP, 6, { { 0, 0 }, { 0, 32 }, { 16, 0 }, { 16, 32 }, { 32, 0 }, { 32, 32 } } },
		{ CEL_TRI_FAN, 6, { { 16, 16 }, { 0, 0 }, { 0, 32 }, { 32, 32 }, { 32, 0 }, { 0, 0 } } },
		{ CEL_LINES, 2, { { 0, 5 }, { 32, 5 } } },
		{ CEL_POINTS, 2, { { 3, 3 }, { 9, 9 } } },
	};
	struct ctx c = open_ctx(48, 48);
	cel_state *st = bake(&c, &(cel_state_desc){ .cull = CEL_CULL_BACK, .blend = CEL_BLEND_ADD });

	for (size_t i = 0; i < COUNT(p); i++) {
		int wrong = 0, set = 0;

		begin(&c, 0);
		pixel_space(&c);
		cel_bind(c.cb, st);
		color(&c, 0x40404040);
		cel_imm_begin(c.cb, p[i].prim);
		for (int v = 0; v < p[i].n; v++)
			cel_imm_vertex(c.cb, (float)p[i].v[v][0] + (i > 4 ? 0.5f : 0),
				       (float)p[i].v[v][1] + (i > 4 ? 0.5f : 0), 0);
		cel_imm_end(c.cb);
		finish(&c, NULL);
		for (uint32_t y = 0; y < c.h; y++)
			for (uint32_t x = 0; x < c.w; x++) {
				wrong += pixel(&c, x, y) != (x < 32 && y < 32 ? 0x40404040 : 0);
				set += pixel(&c, x, y) == 0x40404040;
			}
		if (p[i].prim == CEL_LINES)
			CHECK(set == 32, "line covers %d pixels", set);
		else if (p[i].prim == CEL_POINTS)
			CHECK(set == 2 && pixel(&c, 9, 9), "points cover %d pixels", set);
		else
			CHECK(!wrong, "primitive %u: %d gaps, overlaps or strays", p[i].prim, wrong);
	}
	cel_state_free(st);
	close_ctx(&c);
}

static void test_2d_and_rtt(void)
{
	struct ctx c = open_ctx(32, 32);
	cel_target_desc td = { .width = 32, .height = 32, .color = CEL_FMT_A8R8G8B8,
			       .depth = CEL_FMT_NONE };
	cel_target *off, *small;
	cel_texture *view;
	cel_buffer *buf;
	uint32_t *map;

	REQUIRE(!cel_target_create(c.dev, &td, &off), c.dev);
	begin(&c, 0xff000000);
	cel_fill_rect(c.cb, off, 0, 0, 32, 32, 0xff112233);
	cel_fill_rect(c.cb, off, 4, 4, 8, 8, 0xffaabbcc);
	cel_blit(c.cb, c.rt, 0, 0, off, 2, 2, 12, 12);
	/* Overlapping copy, towards higher addresses. */
	cel_blit(c.cb, c.rt, 1, 1, c.rt, 0, 0, 12, 12);

	/* Render into `off`, then use it as a texture. */
	cel_set_target(c.cb, off);
	pixel_space(&c);
	rect_with(&c, &(cel_state_desc){ 0 }, 0xff00ff80, 16, 16, 0);
	cel_set_target(c.cb, c.rt);
	REQUIRE(!cel_texture_from_target(off, &view), c.dev);
	draw_texture(&c, view, (cel_sampler){ .min = CEL_FILTER_NEAREST, .mag = CEL_FILTER_NEAREST },
		     16, 16, 16, 16, 32, 32);
	finish(&c, "blit_and_rtt");
	CHECK(pixel(&c, 1, 1) == 0xff112233 && pixel(&c, 3, 3) == 0xffaabbcc &&
	      pixel(&c, 10, 10) == 0xffaabbcc && pixel(&c, 11, 11) == 0xff112233, "blit");
	CHECK(pixel(&c, 13, 13) == 0xff000000, "blit wrote too far");
	CHECK(pixel(&c, 25, 25) == 0xff00ff80 && pixel(&c, 19, 19) == 0xffaabbcc &&
	      pixel(&c, 30, 30) == 0xff112233, "render to texture");

	/* 16-bit target and M2MF. */
	td.color = CEL_FMT_R5G6B5;
	td.depth = CEL_FMT_Z16;
	td.width = 16;
	td.height = 16;
	REQUIRE(!cel_target_create(c.dev, &td, &small), c.dev);
	cel_set_target(c.cb, small);
	cel_clear(c.cb, CEL_CLEAR_ALL, 0xffff00ff, 1, 0);
	REQUIRE(cel_submit(c.cb), c.dev);
	REQUIRE(!cel_target_read_color(small, c.px), c.dev);
	CHECK(c.px[5] == 0xffff00ff, "R5G6B5 clear %08x", c.px[5]);

	REQUIRE(!cel_buffer_create(c.dev, 8192, CEL_BUF_AGP, &buf), c.dev);
	map = cel_buffer_map(buf);
	for (uint32_t i = 0; i < 1024; i++)
		map[i] = i;
	cel_copy(c.cb, buf, 4096, 64, buf, 256, 128, 64, 8);
	REQUIRE(cel_submit(c.cb), c.dev);
	REQUIRE(!cel_wait_idle(c.dev), c.dev);
	CHECK(map[1024] == 64 && map[1024 + 16] == 96 && map[1024 + 127] == 64 + 7 * 32 + 15, "M2MF copy");

	cel_buffer_destroy(buf);

	/* Past every limit of M2MF: a line over 4 MiB, a pitch over 32767. */
	{
		const uint32_t size = 5u << 20, pitch = 40000;
		cel_buffer *big, *vram;
		uint32_t *in, *out, bad = 0;

		REQUIRE(!cel_buffer_create(c.dev, size, CEL_BUF_AGP, &big), c.dev);
		REQUIRE(!cel_buffer_create(c.dev, size, CEL_BUF_VRAM_LOW, &vram), c.dev);
		in = cel_buffer_map(big);
		out = cel_buffer_map(vram);
		for (uint32_t i = 0; i < size / 4; i++) {
			in[i] = i * 2654435761u;
			out[i] = 0;
		}
		cel_copy(c.cb, vram, 0, 0, big, 0, 0, size, 1);
		REQUIRE(cel_submit(c.cb) && !cel_wait_idle(c.dev), c.dev);
		CHECK(!memcmp(in, out, size), "5 MiB line");
		memset(out, 0, size);
		cel_copy(c.cb, vram, 0, pitch, big, 0, pitch, 100, 50);
		REQUIRE(cel_submit(c.cb) && !cel_wait_idle(c.dev), c.dev);
		for (uint32_t i = 0; i < pitch / 4 * 50; i++)
			bad += out[i] != (i % (pitch / 4) < 25 ? in[i] : 0);
		CHECK(!bad, "wide pitch: %u dwords differ", bad);
		cel_buffer_destroy(big);
		cel_buffer_destroy(vram);
	}

	cel_target_destroy(small);
	cel_texture_destroy(view);
	cel_target_destroy(off);
	close_ctx(&c);
}

/* ------------------------------------------------- flushes and lazy state */

/* A backend that keeps a copy of the last stream and passes it on. */
static struct {
	const struct cel_backend_ops *real;
	struct cel_backend_ops ops;
	uint32_t *dw;
	size_t n;
	uint32_t fence, calls;
} spy;

static int spy_submit(cel_device *dev, const struct cel_stream *s, uint32_t fence)
{
	spy.dw = realloc(spy.dw, (s->n + 1) * 4);
	memcpy(spy.dw, s->dw, s->n * 4);
	spy.n = s->n;
	spy.fence = fence;
	spy.calls++;
	return spy.real->submit(dev, s, fence);
}

static void spy_install(cel_device *dev)
{
	spy.real = dev->ops;
	spy.ops = *dev->ops;
	spy.ops.submit = spy_submit;
	dev->ops = &spy.ops;
}

/* How often a stream writes a 3D method, and the values from the last time. */
static int count_method(const uint32_t *dw, size_t n, uint32_t mthd, const uint32_t **last)
{
	int found = 0;

	for (size_t i = 0; i < n;) {
		uint32_t count = dw[i] >> 18 & 0x7ff, subc = dw[i] >> 13 & 7, first = dw[i] & 0x1ffc;

		if (subc == 0 && !(dw[i] >> 30) && mthd >= first && mthd < first + count * 4) {
			found++;
			if (last)
				*last = &dw[i + 1 + (mthd - first) / 4];
		}
		i += 1 + count;
	}
	return found;
}

static int recorded(const struct ctx *c, uint32_t mthd, const uint32_t **last)
{
	size_t n;
	const uint32_t *w = cel_cmdbuf_words(c->cb, &n);

	return count_method(w, n, mthd, last);
}

/* Four passes over one target that never repeat any state, split by `end`. */
static void render_passes(struct ctx *c, void (*end)(struct ctx *c))
{
	static const uint32_t texels[4] = { 0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff };
	static const float v[2][4][2] = {
		{ { 0, 0 }, { 0, 32 }, { 32, 32 }, { 32, 0 } }, { { 8, 8 }, { 8, 40 }, { 40, 40 }, { 40, 8 } },
	};
	const cel_sampler nearest = { .min = CEL_FILTER_NEAREST, .mag = CEL_FILTER_NEAREST, .matrix = true };
	const cel_light light = { .type = CEL_LIGHT_DIRECTIONAL, .direction = { 0, 0, -1 },
				  .diffuse = { 0.5f, 0.75f, 1 } };
	cel_texture *tex;
	cel_buffer *vb = upload(c, v, sizeof(v), CEL_BUF_VRAM_LOW);
	cel_state *st, *lit;
	cel_mat4 m;

	REQUIRE(!cel_texture_create(c->dev, &(cel_texture_desc){ .width = 2, .height = 2 }, &tex), c->dev);
	REQUIRE(!cel_texture_upload(tex, 0, 0, texels, 0), c->dev);
	st = bake(c, &(cel_state_desc){ .combiner = &cel_rc_preset_replace, .tex = { tex },
					.sampler = { nearest }, .depth = CEL_DEPTH_LEQUAL });
	lit = bake(c, &(cel_state_desc){ .lighting = true });

	begin(c, 0xff101010);
	pixel_space(c);
	cel_mat4_scale(&m, 1.0f / 64, 1.0f / 64, 1);
	cel_matrix(c->cb, CEL_MAT_TEX0, &m);
	cel_bind(c->cb, st);
	cel_vbuf(c->cb, CEL_ATTR_POS, vb, 0, 8, CEL_F32x2);
	cel_vbuf(c->cb, CEL_ATTR_TEX0, vb, 0, 8, CEL_F32x2);
	cel_draw_arrays(c->cb, CEL_QUADS, 0, 4);
	end(c);
	cel_draw_arrays(c->cb, CEL_QUADS, 4, 4);
	end(c);
	quad(c, 40, 0, 24, 64, 0, 64, 64);	/* texture still bound, no arrays */
	end(c);
	cel_bind(c->cb, lit);
	cel_vertex_constant(c->cb, CEL_ATTR_NORMAL, 0, 0, 1, 0);
	cel_lights(c->cb, 1, &light);
	quad(c, 0, 48, 16, 16, 0, 0, 0);
	end(c);
	cel_wait_idle(c->dev);
	cel_target_read_color(c->rt, c->px);
	cel_cmdbuf_reset(c->cb);
	cel_state_free(st);
	cel_state_free(lit);
	cel_texture_destroy(tex);
	cel_buffer_destroy(vb);
}

static void end_flush(struct ctx *c)
{
	REQUIRE(!cel_flush(c->cb), c->dev);
}

static void check_passes(const struct ctx *c, const char *what)
{
	/* One texel covers 32 pixels, so each quad shows the quadrants of 64 x 64. */
	CHECK(pixel(c, 4, 4) == 0xffff0000, "%s, pass 1: %08x", what, pixel(c, 4, 4));
	CHECK(pixel(c, 36, 36) == 0xffffffff && pixel(c, 12, 36) == 0xff0000ff, "%s, pass 2: %08x %08x",
	      what, pixel(c, 36, 36), pixel(c, 12, 36));
	CHECK(pixel(c, 44, 4) == 0xffff0000 && pixel(c, 60, 60) == 0xffffffff, "%s, pass 3: %08x %08x",
	      what, pixel(c, 44, 4), pixel(c, 60, 60));
	CHECK(rgb_error(pixel(c, 4, 60), 127.5, 191.25, 255) <= 1, "%s, pass 4: %08x", what,
	      pixel(c, 4, 60));
	CHECK(pixel(c, 24, 60) == 0xff101010, "%s, background: %08x", what, pixel(c, 24, 60));
}

static void test_flush(void)
{
	static const uint32_t draw_only[] = { 0x000413fc, 8, 0x40041400, 0x03000004, 0x000413fc, 0 };
	static const float v[8][2] = { { 0, 0 }, { 0, 8 }, { 8, 8 }, { 8, 0 },
				       { 8, 0 }, { 8, 8 }, { 16, 8 }, { 16, 0 } };
	const cel_target_desc td = { .width = 64, .height = 64, .color = CEL_FMT_A8R8G8B8,
				     .depth = CEL_FMT_Z24S8 };
	struct ctx c = open_ctx(64, 64);
	cel_state *st = bake(&c, &(cel_state_desc){ 0 });
	cel_buffer *vb = upload(&c, v, sizeof(v), CEL_BUF_VRAM_LOW);
	cel_frame_stats before, after;
	cel_target *other;
	cel_cmdbuf *cb2;
	uint32_t first, fence, *px;

	REQUIRE(!cel_target_create(c.dev, &td, &other), c.dev);
	REQUIRE(!cel_cmdbuf_create(c.dev, &cb2), c.dev);
	spy_install(c.dev);

	begin(&c, 0);
	first = cel_submit(c.cb);
	REQUIRE(first, c.dev);
	CHECK(spy.fence == first, "submit without a fence");
	cel_get_stats(c.dev, &before);

	/* A flush is not a fence, and the next draw is nothing but a draw. */
	cel_cmdbuf_reset(c.cb);
	cel_set_target(c.cb, c.rt);
	pixel_space(&c);
	cel_bind(c.cb, st);
	cel_vbuf(c.cb, CEL_ATTR_POS, vb, 0, 8, CEL_F32x2);
	cel_draw_arrays(c.cb, CEL_QUADS, 0, 4);
	CHECK(recorded(&c, NV10TCL_NOP, NULL) == 6 && recorded(&c, NV10TCL_RT_FORMAT, NULL) == 1,
	      "a reset command buffer must set its target");
	CHECK(!cel_flush(c.cb), "%s", cel_last_error(c.dev));
	CHECK(!spy.fence && !count_method(spy.dw, spy.n, NV06E_SET_REFERENCE, NULL), "flush has a fence");
	cel_get_stats(c.dev, &after);
	CHECK(after.pixels - before.pixels == 64, "flush drew %llu pixels",
	      (unsigned long long)(after.pixels - before.pixels));
	CHECK(cel_wait_fence(c.dev, first + 1, 0) == -EINVAL, "flush issued a fence");
	CHECK(!recorded(&c, NV10TCL_NOP, NULL), "stream not empty after a flush");
	cel_draw_arrays(c.cb, CEL_QUADS, 4, 4);
	{
		size_t n;
		const uint32_t *w = cel_cmdbuf_words(c.cb, &n);

		CHECK(n == COUNT(draw_only) && !memcmp(w, draw_only, sizeof(draw_only)),
		      "%zu dwords for a draw without changes", n);
	}
	CHECK(!cel_flush(c.cb), "%s", cel_last_error(c.dev));
	first = spy.calls;
	CHECK(!cel_flush(c.cb) && spy.calls == first, "empty flush reached the backend");

	/* Naming the same target again costs no drain; another one does. */
	cel_set_target(c.cb, c.rt);
	cel_draw_arrays(c.cb, CEL_QUADS, 0, 4);
	CHECK(!recorded(&c, NV10TCL_NOP, NULL) && !recorded(&c, NV10TCL_RT_FORMAT, NULL), "same target");
	cel_set_target(c.cb, other);
	cel_draw_arrays(c.cb, CEL_QUADS, 0, 4);
	CHECK(recorded(&c, NV10TCL_NOP, NULL) == 6 && recorded(&c, NV10TCL_RT_FORMAT, NULL) == 1, "switch");
	fence = cel_submit(c.cb);
	REQUIRE(fence, c.dev);
	CHECK(spy.fence == fence && !cel_wait_fence(c.dev, fence, 0), "submit after flushes");

	/* The target also survives cel_submit(), all other state does not. */
#define PASS(cb, target)                                                                     \
	do {                                                                                 \
		cel_set_target(cb, target);                                                  \
		cel_matrix(cb, CEL_MAT_PROJ, &proj);                                         \
		cel_bind(cb, st);                                                            \
		cel_vertex_constant(cb, CEL_ATTR_COLOR, 0, 1, 0, 1);                         \
		cel_vbuf(cb, CEL_ATTR_POS, vb, 0, 8, CEL_F32x2);                             \
		cel_draw_arrays(cb, CEL_QUADS, 0, 4);                                        \
	} while (0)
	{
		cel_mat4 proj;

		cel_mat4_ortho(&proj, 0, 64, 64, 0, -1, 1);
		PASS(c.cb, other);
		CHECK(!recorded(&c, NV10TCL_NOP, NULL) && recorded(&c, NV10TCL_PROJECTION_MATRIX, NULL) == 1,
		      "same target after a submit");
		REQUIRE(cel_submit(c.cb), c.dev);
		PASS(c.cb, c.rt);
		CHECK(recorded(&c, NV10TCL_NOP, NULL) == 6, "other target after a submit");
		REQUIRE(cel_submit(c.cb), c.dev);
		cel_cmdbuf_reset(c.cb);
		PASS(c.cb, c.rt);
		CHECK(recorded(&c, NV10TCL_NOP, NULL) == 6, "same target after a reset");
		REQUIRE(cel_submit(c.cb), c.dev);

		/*
		 * Another command buffer moves the target away behind our back:
		 * before we record, while we do, and behind a clear, which does not
		 * touch the 3D engine's target.
		 */
		for (int i = 0; i < 3; i++) {
			px = c.px;
			cel_set_target(c.cb, c.rt);
			cel_clear(c.cb, CEL_CLEAR_ALL, 0, 1, 0);
			PASS(c.cb, c.rt);
			REQUIRE(cel_submit(c.cb), c.dev);
			cel_fill_rect(cb2, c.rt, 0, 0, 64, 64, 0xff000000);
			cel_fill_rect(cb2, other, 0, 0, 64, 64, 0xff000000);
			if (i != 1) {
				PASS(cb2, other);
				REQUIRE(cel_submit(cb2), c.dev);
			}
			if (i == 2) {
				cel_fill_rect(c.cb, other, 0, 0, 64, 64, 0xff000000);
				REQUIRE(cel_submit(c.cb), c.dev);
			}
			PASS(c.cb, c.rt);
			if (i == 1) {
				PASS(cb2, other);
				REQUIRE(cel_submit(cb2), c.dev);
			}
			if (i != 2) {
				cel_fill_rect(cb2, other, 0, 0, 64, 64, 0xff000000);
				REQUIRE(cel_submit(cb2), c.dev);
			}
			REQUIRE(cel_submit(c.cb), c.dev);
			REQUIRE(!cel_target_read_color(c.rt, px), c.dev);
			CHECK(px[0] == 0xff00ff00, "interleaved %d: drew elsewhere, %08x", i, px[0]);
			REQUIRE(!cel_target_read_color(other, px), c.dev);
			CHECK(px[0] == 0xff000000, "interleaved %d: hit the wrong target", i);
		}

		/* After a flush nothing can repair the state, so that is an error. */
		PASS(c.cb, c.rt);
		CHECK(!cel_flush(c.cb), "%s", cel_last_error(c.dev));
		PASS(cb2, other);
		REQUIRE(cel_submit(cb2), c.dev);
		cel_draw_arrays(c.cb, CEL_QUADS, 0, 4);
		CHECK(cel_flush(c.cb) == -EBUSY && cel_cmdbuf_error(c.cb) == -EBUSY, "stale state accepted");
		CHECK(!cel_submit(c.cb), "error did not stick");
		PASS(c.cb, c.rt);
		CHECK(cel_submit(c.cb), "submit does not recover: %s", cel_last_error(c.dev));
	}
#undef PASS
	CHECK(!cel_flush(c.cb), "flush of a fresh command buffer");
	cel_set_target(c.cb, c.rt);
	cel_bind(c.cb, st);
	cel_imm_begin(c.cb, CEL_QUADS);
	CHECK(cel_flush(c.cb) == -EINVAL, "flush inside begin/end");
	cel_cmdbuf_reset(c.cb);

	/* A readback after a flush waits for it: that takes exactly one fence. */
	begin(&c, 0xff123456);
	CHECK(!cel_flush(c.cb), "%s", cel_last_error(c.dev));
	first = spy.calls;
	REQUIRE(!cel_target_read_color(c.rt, c.px), c.dev);
	CHECK(spy.calls == first + 1 && spy.fence && !spy.n && c.px[0] == 0xff123456, "wait for a flush");
	REQUIRE(!cel_wait_idle(c.dev), c.dev);
	CHECK(spy.calls == first + 1, "idle device fenced again");
	cel_cmdbuf_reset(c.cb);

	/* Splitting a frame must not show. */
	render_passes(&c, end_flush);
	check_passes(&c, "flushed");
	c.dev->ops = spy.real;
	free(spy.dw);
	memset(&spy, 0, sizeof(spy));
	cel_target_destroy(other);
	cel_cmdbuf_destroy(cb2);
	cel_buffer_destroy(vb);
	cel_state_free(st);
	close_ctx(&c);
}

static void check_floats(const uint32_t *got, const float *want, int n, const char *what)
{
	for (int i = 0; i < n; i++) {
		float f;

		memcpy(&f, &got[i], 4);
		CHECK(f == want[i], "%s[%d] = %g, expected %g", what, i, (double)f, (double)want[i]);
	}
}

static void test_lazy_state(void)
{
	/* MV = translate(3, 5, 7) * scale(2, 4, 1/2): normals scale by the inverse. */
	static const float normal0[12] = { 0.5f, 0, 0, 0, 0, 0.25f, 0, 0, 0, 0, 2, 0 };
	/* A shear, x += y: its inverse transpose is y -= x. */
	static const float normal1[12] = { 1, 0, 0, 0, -1, 1, 0, 0, 0, 0, 1, 0 };
	const cel_mat4 mv0 = { { 2, 0, 0, 3, 0, 4, 0, 5, 0, 0, 0.5f, 7, 0, 0, 0, 1 } };
	const cel_mat4 mv1 = { { 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 } };
	static const cel_texgen gens[] = { CEL_TEXGEN_NORMAL_MAP, CEL_TEXGEN_REFLECTION_MAP,
					   CEL_TEXGEN_SPHERE_MAP };
	const uint32_t inv0 = NV10TCL_INVERSE_MODELVIEW_MATRIX(0), inv1 = NV10TCL_INVERSE_MODELVIEW_MATRIX(1);
	struct ctx c = open_ctx(16, 16);
	cel_state *unlit = bake(&c, &(cel_state_desc){ .sampler = { { .texgen = CEL_TEXGEN_EYE_LINEAR } } });
	cel_state *lit = bake(&c, &(cel_state_desc){ .lighting = true });
	cel_light light = { .type = CEL_LIGHT_DIRECTIONAL, .direction = { 0, 0, -1 }, .diffuse = { 1, 0.5f, 1 } };
	cel_material mat = { .diffuse = { 0.5f, 0.5f, 0.25f, 1 }, .specular = { 1, 1, 1 }, .shininess = 16 };
	const uint32_t *w = NULL, *w2 = NULL;
	uint32_t shine[6];

#define DRAW() quad(&c, 0, 0, 1, 1, 0, 1, 1)
	cel_set_target(c.cb, c.rt);
	cel_matrix(c.cb, CEL_MAT_MV0, &mv0);
	cel_matrix(c.cb, CEL_MAT_MV1, &mv1);
	cel_bind(c.cb, unlit);
	DRAW();
	CHECK(recorded(&c, NV10TCL_MODELVIEW_MATRIX(0), NULL) == 1 && !recorded(&c, inv0, NULL),
	      "unlit draw sent a normal matrix");
	CHECK(!cel_flush(c.cb), "%s", cel_last_error(c.dev));

	/* It was postponed, not forgotten, even across a flush. */
	cel_bind(c.cb, lit);
	cel_lights(c.cb, 1, &light);
	cel_set_material(c.cb, &mat);
	DRAW();
	CHECK(!recorded(&c, NV10TCL_MODELVIEW_MATRIX(0), NULL), "modelview sent twice");
	CHECK(recorded(&c, inv0, &w) == 1 && !recorded(&c, inv1, NULL), "lit draw without normal matrix");
	if (w)
		check_floats(w, normal0, 12, "normal matrix 0");
	DRAW();
	CHECK(recorded(&c, inv0, NULL) == 1, "normal matrix sent twice");
	cel_weighting(c.cb, true);
	w = NULL;
	DRAW();
	CHECK(recorded(&c, inv0, NULL) == 1 && recorded(&c, inv1, &w) == 1, "weighted normal matrix");
	if (w)
		check_floats(w, normal1, 12, "normal matrix 1");
	cel_weighting(c.cb, false);

	/* A changed matrix is picked up; a lit draw after an unlit one is, too. */
	CHECK(!cel_flush(c.cb), "%s", cel_last_error(c.dev));
	cel_matrix(c.cb, CEL_MAT_MV0, &mv1);
	cel_bind(c.cb, unlit);
	DRAW();
	CHECK(!recorded(&c, inv0, NULL), "unlit draw sent a normal matrix");
	w = NULL;
	cel_bind(c.cb, lit);
	DRAW();
	CHECK(recorded(&c, inv0, &w) == 1, "stale normal matrix");
	if (w)
		check_floats(w, normal1, 12, "new normal matrix");
	cel_cmdbuf_reset(c.cb);
	for (int i = 0; i < 6; i++) {	/* either unit */
		cel_state_desc d = { 0 };
		cel_state *st;

		d.sampler[i & 1].texgen = gens[i / 2];
		st = bake(&c, &d);
		cel_set_target(c.cb, c.rt);
		cel_bind(c.cb, st);
		DRAW();
		CHECK(recorded(&c, inv0, NULL) == 1, "texgen %#x without normal matrix", gens[i / 2]);
		cel_cmdbuf_reset(c.cb);
		cel_state_free(st);
	}

	/* Material changes recolour the lights without setting them up again. */
	cel_set_target(c.cb, c.rt);
	cel_bind(c.cb, lit);
	cel_lights(c.cb, 1, &light);
	cel_set_material(c.cb, &mat);
	DRAW();
	CHECK(recorded(&c, NV10TCL_MATERIAL_SHININESS(0), &w) == 1, "shininess");
	memcpy(shine, w, sizeof(shine));
	CHECK(!cel_flush(c.cb), "%s", cel_last_error(c.dev));
	cel_set_material(c.cb, &mat);
	DRAW();
	CHECK(!recorded(&c, NV10TCL_MATERIAL_SHININESS(0), NULL) &&
	      !recorded(&c, NV10TCL_LIGHT(0, NV10TCL_LIGHT_AMBIENT), NULL), "same material sent again");
	mat.diffuse[0] = 0.25f;
	cel_set_material(c.cb, &mat);
	DRAW();
	CHECK(recorded(&c, NV10TCL_LIGHT(0, NV10TCL_LIGHT_DIFFUSE), &w) == 1 &&
	      !recorded(&c, NV10TCL_LIGHT(0, NV10TCL_LIGHT_HALF_VECTOR), NULL) &&
	      !recorded(&c, NV10TCL_ENABLED_LIGHTS, NULL), "material change");
	check_floats(w, (const float[3]){ 0.25f, 0.25f, 0.25f }, 3, "light diffuse");
	CHECK(recorded(&c, NV10TCL_MATERIAL_SHININESS(0), &w2) == 1 && !memcmp(w2, shine, sizeof(shine)),
	      "cached power curve differs");
	mat.shininess = 40;
	cel_set_material(c.cb, &mat);
	DRAW();
	CHECK(recorded(&c, NV10TCL_MATERIAL_SHININESS(0), &w2) == 2 && memcmp(w2, shine, sizeof(shine)),
	      "stale power curve");
	mat.shininess = 16;
	cel_set_material(c.cb, &mat);
	DRAW();
	CHECK(recorded(&c, NV10TCL_MATERIAL_SHININESS(0), &w2) == 3 && !memcmp(w2, shine, sizeof(shine)),
	      "power curve is not reproducible");
	cel_scene_ambient(c.cb, 0.5f, 0.5f, 0.5f);
	light.direction[0] = 1;
	cel_lights(c.cb, 1, &light);
	DRAW();
	CHECK(recorded(&c, NV10TCL_MATERIAL_SHININESS(0), NULL) == 3 &&
	      recorded(&c, NV10TCL_LIGHT_MODEL_AMBIENT, NULL) == 4 &&
	      recorded(&c, NV10TCL_LIGHT(0, NV10TCL_LIGHT_HALF_VECTOR), NULL) == 1, "light change");
#undef DRAW
	REQUIRE(cel_submit(c.cb), c.dev);
	cel_state_free(unlit);
	cel_state_free(lit);
	close_ctx(&c);
}

/* ----------------------------------------------------------------- ring */

#define RING_SIZE 256

/* A GPU that runs only when the producer is stuck, and then only a little. */
static struct {
	uint32_t map[RING_SIZE];
	uint32_t get, put;
	uint32_t gets, kicks, stalls, jumps;
	uint32_t out[1 << 16];
	size_t n;
} gpu;

static void gpu_run(uint32_t packets)
{
	while (gpu.get != gpu.put && packets--) {
		uint32_t h = gpu.map[gpu.get], count = h >> 18 & 0x7ff;

		if (h >> 28 == 2) {	/* jump */
			gpu.get = (h & 0x1ffffffc) / 4;
			gpu.jumps++;
			continue;
		}
		for (uint32_t i = 0; i <= count; i++) {
			gpu.out[gpu.n++ % COUNT(gpu.out)] = gpu.map[gpu.get];
			gpu.map[gpu.get++] = 0xdeadbeef;	/* never fetched again */
		}
	}
}

static uint32_t gpu_get(struct cel_ring *r)
{
	(void)r;
	gpu.gets++;
	return gpu.get;
}

static void gpu_kick(struct cel_ring *r, uint32_t put)
{
	(void)r;
	gpu.kicks++;
	gpu.put = put;
}

static int gpu_stall(struct cel_ring *r)
{
	(void)r;
	gpu.stalls++;
	if (gpu.get == gpu.put)
		return -EDEADLK;	/* waiting for an idle GPU */
	gpu_run(3);
	return 0;
}

static void test_ring(void)
{
	static uint32_t want[COUNT(gpu.out)];
	struct cel_ring r = { .map = gpu.map, .size = RING_SIZE, .get = gpu_get, .kick = gpu_kick,
			      .stall = gpu_stall };
	uint32_t seed = 1, submits = 0, fences = 0;
	size_t n = 0;
	int err = 0;

	/* Space is known at first, so nobody needs to ask the GPU. */
	{
		static const uint32_t nop[] = { 0x00040100, 0x11 };

		CHECK(!cel_ring_submit(&r, nop, 2, 0) && gpu.put == 2 && gpu.kicks == 1, "unfenced submit");
		CHECK(!cel_ring_submit(&r, nop, 2, 7) && gpu.put == 6 && gpu.kicks == 2, "fenced submit");
		CHECK(gpu.map[4] == 0x00040050 && gpu.map[5] == 7, "SET_REFERENCE encoding");
		CHECK(!cel_ring_submit(&r, NULL, 0, 0) && gpu.kicks == 2, "empty flush kicked");
		CHECK(!cel_ring_submit(&r, NULL, 0, 8) && gpu.put == 8 && gpu.kicks == 3, "bare fence");
		CHECK(!gpu.gets, "read GET %u times with an empty ring", gpu.gets);
		memcpy(want, gpu.map, 8 * 4);
		n = 8;
	}

	while (n < COUNT(want) - 2 * RING_SIZE && !err) {
		uint32_t s[RING_SIZE], len = 0, target, fence;

		seed = seed * 1103515245 + 12345;
		/* Mostly small streams, and now and then the largest single chunk. */
		target = seed >> 16 & 15 ? seed >> 20 & 31 : RING_SIZE / 2 - 4;
		fence = seed >> 8 & 1 ? 100 + submits : 0;
		while (len < target) {
			uint32_t count = CEL_MIN((seed >> 12 & 7) + 1, target - len - 1);

			if (!count)
				break;
			s[len++] = count << 18 | 0x100;
			for (uint32_t i = 0; i < count; i++)
				s[len + i] = (uint32_t)n + i;
			len += count;
		}
		if (!len && !fence)
			continue;
		memcpy(&want[n], s, len * 4);
		n += len;
		if (fence) {
			want[n++] = 0x00040050;
			want[n++] = fence;
			fences++;
		}
		err = cel_ring_submit(&r, s, len, fence);
		submits++;
		if (!(seed >> 24 & 7))
			gpu_run(~0u);	/* sometimes it is quick */
	}
	CHECK(!err, "ring: %s", strerror(-err));
	gpu_run(~0u);
	CHECK(gpu.n == n && !memcmp(gpu.out, want, n * 4), "ring corrupted the stream");
	CHECK(gpu.jumps > 50 && gpu.stalls > 50 && fences > 100, "dull test: %u jumps, %u stalls", gpu.jumps,
	      gpu.stalls);
	CHECK(gpu.kicks == submits + 3, "%u kicks for %u submits", gpu.kicks, submits + 3);

	/* With a GPU that keeps up, one look at GET lasts for a whole lap. */
	gpu.gets = gpu.jumps = submits = 0;
	while (gpu.jumps < 20 && !err) {
		static const uint32_t nop[] = { 0x00040100, 0 };

		err = cel_ring_submit(&r, nop, 2, 1);
		gpu_run(~0u);
		submits++;
	}
	CHECK(!err && submits > 1000 && gpu.gets <= 41, "%u reads of GET in %u submits", gpu.gets, submits);

	/* Streams larger than the ring go out in chunks, the fence with the last. */
	{
		static uint32_t big[RING_SIZE * 5];
		size_t start = gpu.n;

		for (size_t i = 0; i < COUNT(big); i += 5) {
			big[i] = 0x00100100;
			for (uint32_t j = 1; j < 5; j++)
				big[i + j] = (uint32_t)i + j;
		}
		gpu.kicks = 0;
		CHECK(!cel_ring_submit(&r, big, COUNT(big), 9), "big stream");
		gpu_run(~0u);
		CHECK(gpu.n - start == COUNT(big) + 2, "%zu dwords", gpu.n - start);
		for (size_t i = 0; i < COUNT(big); i++)
			err |= gpu.out[(start + i) % COUNT(gpu.out)] != big[i];
		CHECK(!err && gpu.out[(gpu.n - 1) % COUNT(gpu.out)] == 9, "big stream corrupted");
		CHECK(gpu.kicks == 11, "%u kicks for 11 chunks of 120", gpu.kicks);
	}
}

static struct {
	uint32_t kicks, stalls, get;
	uint32_t live;	/* stalls that make progress */
} dying;

static uint32_t dying_get(struct cel_ring *r)
{
	(void)r;
	return dying.get;
}

static void dying_kick(struct cel_ring *r, uint32_t put)
{
	(void)r;
	(void)put;
	dying.kicks++;
}

static int dying_stall(struct cel_ring *r)
{
	if (dying.stalls++ >= dying.live)
		return -EIO;
	dying.get = r->cur;	/* caught up */
	return 0;
}

/* What cannot be sent as a whole must not be sent in part. */
static void test_ring_errors(void)
{
	static uint32_t map[1024 + 1], s[4096];
	const uint32_t indices = 1200, packet = indices / 2;
	struct cel_ring r = { .map = map, .size = 1024, .get = dying_get, .kick = dying_kick,
			      .stall = dying_stall };
	size_t n = 0;

	/* 4 KiB and a draw with 1200 indices: too much for half a ring. */
	map[1024] = 0xcafe;
	s[n++] = 0x000413fc;		/* BEGIN */
	s[n++] = 5;
	s[n++] = 0x40001800 | packet << 18;
	n += packet;
	s[n++] = 0x000413fc;		/* END */
	s[n++] = 0;
	CHECK(cel_ring_submit(&r, s, n, 1) == -E2BIG, "a packet of %u dwords", packet);
	CHECK(!dying.kicks && !r.cur && !r.broken, "%u kicks for a draw that does not fit", dying.kicks);

	/* The same behind a chunk that would fit, and with its end missing. */
	memmove(&s[400], s, n * 4);
	for (int i = 0; i < 400; i += 2) {
		s[i] = 0x00040100;
		s[i + 1] = 0;
	}
	CHECK(cel_ring_submit(&r, s, n + 400, 1) == -E2BIG && !dying.kicks, "%u kicks", dying.kicks);
	for (int i = 0; i < 1000; i += 2) {
		s[i] = 0x00040100;
		s[i + 1] = 0;
	}
	s[1000] = 0x00100100;
	CHECK(cel_ring_submit(&r, s, 1004, 1) == -EINVAL && !dying.kicks, "%u kicks", dying.kicks);
	CHECK(!cel_ring_submit(&r, s, 4, 1) && dying.kicks == 1 && r.cur == 6, "the ring still works");

	/* A GPU that dies half way: the next stream must not follow the torso. */
	for (int i = 0; i < 4096; i += 2) {
		s[i] = 0x00040100;
		s[i + 1] = 0;
	}
	r.cur = dying.get = r.cached_get = 0;
	dying.kicks = 0;
	dying.live = 1;
	CHECK(cel_ring_submit(&r, s, 4096, 1) == -EIO && dying.kicks > 1 && r.broken, "%u kicks",
	      dying.kicks);
	dying.kicks = 0;
	dying.live = ~0u;
	CHECK(cel_ring_submit(&r, s, 2, 2) == -EIO && !dying.kicks, "went on after half a stream");

	/* It dies before the first one: nothing is lost. */
	r = (struct cel_ring){ .map = map, .size = 1024, .cur = 700, .cached_get = 701,
			       .get = dying_get, .kick = dying_kick, .stall = dying_stall };
	dying.get = 701;
	dying.stalls = dying.live = 0;
	CHECK(cel_ring_submit(&r, s, 4, 1) == -EIO && !dying.kicks && !r.broken && r.cur == 700, "stall");

	/* Nor does a GET outside the ring mean that there is space. */
	dying.get = UINT32_MAX;
	dying.stalls = 0;
	CHECK(cel_ring_submit(&r, s, 4, 1) == -EIO && !dying.kicks && r.cached_get == 701, "wild GET");
	dying.get = 1024;
	CHECK(cel_ring_submit(&r, s, 4, 1) == -EIO && !dying.kicks, "GET just past the end");
	CHECK(map[1024] == 0xcafe, "wrote past the ring");
}

/* ---------------------------------------------------- mipmaps and maths */

static void test_mipmaps(void)
{
	static const struct {
		uint32_t w, h, levels;
		cel_format f;
		cel_tex_kind kind;
	} cases[] = {
		{ 16, 16, 5, CEL_FMT_A8R8G8B8, CEL_TEX_2D }, { 32, 4, 6, CEL_FMT_X8R8G8B8, CEL_TEX_2D },
		{ 2, 16, 5, CEL_FMT_L8, CEL_TEX_2D },	     { 16, 1, 5, CEL_FMT_I8, CEL_TEX_2D },
		{ 1, 8, 3, CEL_FMT_A8R8G8B8, CEL_TEX_2D },   { 8, 8, 4, CEL_FMT_A8R8G8B8, CEL_TEX_CUBE },
	};
	struct ctx c = open_ctx(16, 16);

	for (size_t k = 0; k < COUNT(cases); k++) {
		const uint32_t cpp = cases[k].f == CEL_FMT_L8 || cases[k].f == CEL_FMT_I8 ? 1 : 4;
		const uint32_t faces = cases[k].kind == CEL_TEX_CUBE ? 6 : 1;
		uint8_t img[6][16 * 16 * 4], cur[16 * 16 * 4], next[16 * 16 * 4];
		cel_texture *t;

		REQUIRE(!cel_texture_create(c.dev, &(cel_texture_desc){ .kind = cases[k].kind,
				.format = cases[k].f, .width = cases[k].w, .height = cases[k].h,
				.levels = cases[k].levels }, &t), c.dev);
		for (uint32_t f = 0; f < faces; f++) {
			for (uint32_t i = 0; i < sizeof(img[f]); i++)
				img[f][i] = (uint8_t)((i + 1) * (f * 2 + 37) * 73 >> 3);
			REQUIRE(!cel_texture_upload(t, f, 0, img[f], 0), c.dev);
			CHECK(t->shadow[f], "level 0 would be read back");
		}
		/* The second round has nothing in system memory to start from. */
		for (int round = 0; round < 2; round++) {
			int bad = 0;

			REQUIRE(!cel_texture_generate_mipmaps(t), c.dev);
			for (uint32_t f = 0; f < faces; f++) {
				uint32_t w = cases[k].w, h = cases[k].h;

				CHECK(!t->shadow[f], "scratch copy leaked");
				memcpy(cur, img[f], sizeof(cur));
				for (uint32_t l = 0; l < cases[k].levels; l++) {
					uint8_t *base = (uint8_t *)t->buf->map + f * t->face_size +
							t->level_offset[l];
					uint32_t nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;

					for (uint32_t i = 0; i < w * h * cpp; i++)
						bad += base[cel_swizzle_offset(i / cpp % w, i / cpp / w, w, h) *
							    cpp + i % cpp] != cur[i];
					/* Rounded mean of a 2x2 block in linear layout. */
					for (uint32_t i = 0; i < nw * nh * cpp; i++) {
						uint32_t x = i / cpp % nw * 2, y = i / cpp / nw * 2, sum = 2;

						for (int j = 0; j < 4; j++)
							sum += cur[((y + (j >> 1)) % h * w + (x + (j & 1)) % w) *
								   cpp + i % cpp];
						next[i] = (uint8_t)(sum / 4);
					}
					memcpy(cur, next, sizeof(cur));
					w = nw;
					h = nh;
				}
			}
			CHECK(!bad, "case %zu, round %d: %d bytes wrong", k, round, bad);
			memset((uint8_t *)t->buf->map + t->level_offset[1], 0xcc, 1);
		}
		REQUIRE(!cel_texture_upload(t, 0, 0, img[0], 0), c.dev);
		REQUIRE(!cel_texture_upload(t, 0, 1, img[0], 0), c.dev);
		CHECK(!t->shadow[0], "copy kept although the caller supplies the mipmaps");
		cel_texture_destroy(t);
	}
	close_ctx(&c);
}

/* The vector code must give the very bits of the textbook expression. */
static void test_matrices(void)
{
	uint32_t seed = 99;
	int bad = 0;

	for (int n = 0; n < 2000; n++) {
		cel_mat4 a, b, want, got;
		float v[4], tv[4];

		for (int i = 0; i < 36; i++) {
			float *p = i < 16 ? &a.m[i] : i < 32 ? &b.m[i - 16] : &v[i - 32];

			seed = seed * 1103515245 + 12345;
			*p = ldexpf((float)(int32_t)(seed ^ seed << 13), (int)(seed >> 27) - 40);
		}
		for (int i = 0; i < 16; i++) {
			const float *r = &a.m[i / 4 * 4], *c = &b.m[i % 4];

			want.m[i] = ((r[0] * c[0] + r[1] * c[4]) + r[2] * c[8]) + r[3] * c[12];
		}
		for (int i = 0; i < 4; i++) {
			const float *r = &a.m[i * 4];

			tv[i] = ((r[0] * v[0] + r[1] * v[1]) + r[2] * v[2]) + r[3] * v[3];
		}
		cel_mat4_mul(&got, &a, &b);
		bad += !!memcmp(&got, &want, sizeof(got));
		got = a;
		cel_mat4_mul(&got, &got, &b);
		bad += !!memcmp(&got, &want, sizeof(got));
		got = b;
		cel_mat4_mul(&got, &a, &got);
		bad += !!memcmp(&got, &want, sizeof(got));
		cel_mat4_transform(v, &a, v);
		bad += !!memcmp(v, tv, sizeof(v));
	}
	CHECK(!bad, "%d results differ", bad);
}

/* Mistakes that have to end in an error instead of a hang or a stray write. */
static void test_misuse(void)
{
	const int big = INT32_MAX;
	struct ctx c = open_ctx(16, 16), o = open_ctx(16, 16);
	cel_state *st = bake(&c, &(cel_state_desc){ 0 }), *ost = bake(&o, &(cel_state_desc){ 0 });
	cel_buffer *b, *ob;

	REQUIRE(!cel_buffer_create(c.dev, 4096, CEL_BUF_VRAM_LOW, &b), c.dev);
	REQUIRE(!cel_buffer_create(o.dev, 4096, CEL_BUF_VRAM_LOW, &ob), o.dev);
#define REJECTED(...)                                                                        \
	do {                                                                                 \
		cel_set_target(c.cb, c.rt);                                                  \
		cel_bind(c.cb, st);                                                          \
		__VA_ARGS__;                                                                 \
		CHECK(cel_cmdbuf_error(c.cb) == -EINVAL, #__VA_ARGS__);                      \
		CHECK(!cel_submit(c.cb), #__VA_ARGS__);                                      \
	} while (0)
	/* Things of another device. */
	REJECTED(cel_set_target(c.cb, o.rt));
	REJECTED(cel_bind(c.cb, ost));
	REJECTED(cel_vbuf(c.cb, CEL_ATTR_POS, ob, 0, 8, CEL_F32x2));
	REJECTED(cel_fill_rect(c.cb, o.rt, 0, 0, 1, 1, 0));
	REJECTED(cel_blit(c.cb, c.rt, 0, 0, o.rt, 0, 0, 1, 1));
	REJECTED(cel_blit(c.cb, o.rt, 0, 0, c.rt, 0, 0, 1, 1));
	REJECTED(cel_copy(c.cb, b, 0, 64, ob, 0, 64, 64, 1));
	REJECTED(cel_copy(c.cb, ob, 0, 64, b, 0, 64, 64, 1));
	/* State between vertices. */
	REJECTED(cel_imm_begin(c.cb, CEL_TRIS); cel_bind(c.cb, st));
	REJECTED(cel_imm_begin(c.cb, CEL_TRIS); cel_set_cull(c.cb, CEL_CULL_BACK));
	REJECTED(cel_imm_begin(c.cb, CEL_TRIS); cel_set_combiner_colors(c.cb, 0, 0));
	REJECTED(cel_imm_begin(c.cb, CEL_TRIS); cel_set_stencil(c.cb, &(cel_stencil){ 0 }));
	/* Rectangles whose far edge wraps around. */
	REJECTED(cel_fill_rect(c.cb, c.rt, big, 0, big, 1, 0));
	REJECTED(cel_fill_rect(c.cb, c.rt, 1, 1, 1, big, 0));
	REJECTED(cel_blit(c.cb, c.rt, 0, 0, c.rt, 8, 8, big - 4, 1));
#undef REJECTED

	/* Those are legal, and clipped. */
	begin(&c, 0);
	cel_scissor(c.cb, 8, 8, big, big);
	cel_clear(c.cb, CEL_CLEAR_COLOR, 0xff112233, 1, 0);
	cel_scissor(c.cb, big, big, big, big);
	cel_clear(c.cb, CEL_CLEAR_COLOR, 0xffffffff, 1, 0);
	cel_scissor(c.cb, -big, -big, 8, 8);
	cel_clear(c.cb, CEL_CLEAR_COLOR, 0xffffffff, 1, 0);
	pixel_space(&c);
	cel_bind(c.cb, st);
	cel_viewport(c.cb, 0, 0, 16, 16, 0, 1);
	quad(&c, 0, 0, 16, 16, 0, 0, 0);	/* the scissor lets nothing through */
	finish(&c, NULL);
	CHECK(!pixel(&c, 7, 7) && pixel(&c, 8, 8) == 0xff112233 && pixel(&c, 15, 15) == 0xff112233,
	      "%08x %08x %08x", pixel(&c, 7, 7), pixel(&c, 8, 8), pixel(&c, 15, 15));

	/* A spotlight without an opening is dark, but no reason for infinities. */
	{
		const cel_light spot = { .type = CEL_LIGHT_SPOT, .direction = { 0, 0, -1 },
					 .diffuse = { 1, 1, 1 }, .spot_exponent = 1 };
		cel_state *lit = bake(&c, &(cel_state_desc){ .lighting = true });

		begin(&c, 0);
		cel_bind(c.cb, lit);
		cel_lights(c.cb, 1, &spot);
		quad(&c, 0, 0, 1, 1, 0, 0, 0);
		CHECK(cel_submit(c.cb), "%s", cel_last_error(c.dev));
		cel_state_free(lit);
	}

	/* Image sizes whose product or row does not fit into 32 bits. */
	{
		static const uint32_t size[][2] = {
			{ 0x10000, 0x10000 }, { 0x55555556, 1 }, { 1, 0x20000000 }, { 0x8000, 0x8001 },
			{ 0, 1 }, { 1, 0 },
		};
		const uint32_t px = 0;

		for (size_t i = 0; i < COUNT(size); i++) {
			const uint32_t w = size[i][0], h = size[i][1];

			CHECK(cel_write_ppm("/dev/null", w, h, &px) == -EINVAL, "ppm %ux%u", w, h);
			CHECK(cel_write_bmp("/dev/null", w, h, &px) == -EINVAL, "bmp %ux%u", w, h);
			CHECK(cel_write_png("/dev/null", w, h, &px) == -EINVAL, "png %ux%u", w, h);
		}
		CHECK(!cel_write_png("/dev/null", 1, 1, &px), "1x1");
	}
	{
		struct cel_stream s = { .n = 4, .cap = 4 };

		CHECK(!cel_stream_reserve(&s, SIZE_MAX / 2) && s.err == -ENOMEM && !s.dw,
		      "a stream larger than the address space");
	}
	cel_buffer_destroy(b);
	cel_buffer_destroy(ob);
	cel_state_free(st);
	cel_state_free(ost);
	close_ctx(&o);
	close_ctx(&c);
}

/* ------------------------------------------------------------- backends */

/* A frame with several submits, target switches, textures and big draws. */
static void render_mixed(struct ctx *c)
{
	render_sphere(c);
	render_dot3(c, dot3_light);
	render_attenuation(c);
	render_triangle(c);
	render_shadow(c, &shadow_from_above, NULL);
}

static void test_kernel_backends(void)
{
	static const struct {
		enum fake_driver driver;
		cel_backend backend, want;
	} cases[] = {
		{ FAKE_NV11DRM, CEL_BACKEND_NV11DRM, CEL_BACKEND_NV11DRM },
		{ FAKE_NOUVEAU, CEL_BACKEND_NOUVEAU, CEL_BACKEND_NOUVEAU },
		{ FAKE_NV11DRM, CEL_BACKEND_AUTO, CEL_BACKEND_NV11DRM },
		{ FAKE_NOUVEAU, CEL_BACKEND_AUTO, CEL_BACKEND_NOUVEAU },
	};
	const cel_target_desc td = { .color = CEL_FMT_A8R8G8B8, .depth = CEL_FMT_Z24S8 };
	struct ctx ref = open_ctx(128, 128);

	unsetenv("CEL_BACKEND");
	render_mixed(&ref);
	for (size_t i = 0; i < COUNT(cases); i++) {
		struct fake_drm_stats stats;
		cel_device_info info;
		const char *err;
		struct ctx c;

		fake_drm_install(cases[i].driver);
		/* The small ring makes the sphere's indices wrap around it. */
		c = open_ctx_desc(128, 128, (cel_device_desc){ .backend = cases[i].backend,
							       .push_size = 32768 }, td);
		cel_device_get_info(c.dev, &info);
		CHECK(info.backend == cases[i].want && info.chipset == 0x11, "case %zu", i);
		render_mixed(&c);
		CHECK(!memcmp(c.px, ref.px, 128 * 128 * 4), "case %zu differs from the SW backend", i);
		/* nouveau's buffers move at every flush, addresses in the state too. */
		render_passes(&c, end_flush);
		check_passes(&c, cases[i].driver == FAKE_NOUVEAU ? "nouveau" : "nv11drm");
		stats = fake_drm_get_stats();
		if (cases[i].driver == FAKE_NV11DRM)
			CHECK(stats.jumps_back > 1, "the ring never wrapped");
		else
			CHECK(stats.relocs > 40 && stats.submits >= 5, "%u relocs in %u submits",
			      stats.relocs, stats.submits);
		close_ctx(&c);
		err = fake_drm_remove();
		CHECK(!err, "case %zu: %s", i, err);
	}

	/* A dead GPU must turn into errors, not hangs. */
	{
		struct ctx c;
		uint32_t fence;

		fake_drm_install(FAKE_NV11DRM);
		c = open_ctx_desc(16, 16, (cel_device_desc){ .backend = CEL_BACKEND_NV11DRM }, td);
		begin(&c, 0);
		fake_drm_hang();
		fence = cel_submit(c.cb);
		CHECK(fence && cel_wait_fence(c.dev, fence, -1) == -EIO, "dead channel not reported");
		close_ctx(&c);
		CHECK(!fake_drm_remove(), "error after a hang");
	}
	close_ctx(&ref);
}

/*
 * A 4 KiB pushbuffer and a draw with 1200 indices, whose packet would not fit into
 * half of that. The devices make it larger, and the picture is that of a large one.
 */
static void test_tiny_pushbuffer(void)
{
	static const struct {
		enum fake_driver driver;
		cel_backend backend;
	} cases[] = {
		{ FAKE_NONE, CEL_BACKEND_SW },
		{ FAKE_NV11DRM, CEL_BACKEND_NV11DRM },
		{ FAKE_NOUVEAU, CEL_BACKEND_NOUVEAU },
	};
	const cel_target_desc td = { .color = CEL_FMT_A8R8G8B8, .depth = CEL_FMT_Z24S8 };
	static float v[21 * 11][2];
	static uint16_t idx[1200];
	uint32_t *want = NULL;
	size_t n = 0;

	for (int i = 0; i < 21 * 11; i++) {
		v[i][0] = (float)(i % 21 * 3);
		v[i][1] = (float)(i / 21 * 6);
	}
	for (int y = 0; y < 10; y++)
		for (int x = 0; x < 20; x++) {
			const uint16_t a = (uint16_t)(y * 21 + x), b = (uint16_t)(a + 21);
			const uint16_t q[6] = { a, b, (uint16_t)(a + 1), (uint16_t)(a + 1), b,
						(uint16_t)(b + 1) };

			memcpy(&idx[n], q, sizeof(q));
			n += 6;
		}
	CHECK(n == COUNT(idx), "%zu indices", n);
	for (size_t i = 0; i < 2 * COUNT(cases); i++) {
		const bool tiny = i & 1;
		const char *err;
		cel_buffer *vb;
		cel_state *st;
		struct ctx c;

		if (cases[i / 2].driver)
			fake_drm_install(cases[i / 2].driver);
		c = open_ctx_desc(64, 64, (cel_device_desc){ .backend = cases[i / 2].backend,
							     .push_size = tiny ? 4096 : 0 }, td);
		st = bake(&c, &(cel_state_desc){ 0 });
		vb = upload(&c, v, sizeof(v), CEL_BUF_AGP);
		for (int frame = 0; frame < 20; frame++) {	/* and around the ring */
			begin(&c, 0);
			pixel_space(&c);
			cel_bind(c.cb, st);
			cel_vbuf(c.cb, CEL_ATTR_POS, vb, 0, 8, CEL_F32x2);
			color(&c, 0xff804020);
			for (int j = 0; j < 7; j++)	/* 4,200 dwords: more than a chunk */
				cel_draw_idx16(c.cb, CEL_TRIS, idx, COUNT(idx));
			finish(&c, NULL);
		}
		CHECK(pixel(&c, 1, 1) == 0xff804020 && pixel(&c, 59, 59) == 0xff804020 &&
		      !pixel(&c, 61, 61), "case %zu: %08x %08x", i, pixel(&c, 1, 1), pixel(&c, 59, 59));
		if (!want) {
			want = malloc(64 * 64 * 4);
			memcpy(want, c.px, 64 * 64 * 4);
		}
		CHECK(!memcmp(want, c.px, 64 * 64 * 4), "case %zu looks different", i);
		cel_buffer_destroy(vb);
		cel_state_free(st);
		close_ctx(&c);
		err = cases[i / 2].driver ? fake_drm_remove() : NULL;
		CHECK(!err, "case %zu: %s", i, err);
	}
	free(want);
}

/*
 * More relocations than one nouveau submit takes. The fake kernel moves every
 * buffer in between and only loads those that a submit lists, so whatever the
 * second part uses without having been told again is not there.
 */
static void test_nouveau_split(void)
{
	/* Fills (2 relocations each) up front, and between two equal draws. */
	static const struct {
		int before, between;
		uint32_t submits;
	} cases[] = {
		{ 0, 0, 1 }, { 511, 0, 2 }, { 0, 511, 2 }, { 500, 5, 2 }, { 503, 0, 2 },
		{ 100, 2000, 5 }, { 502, 504, 3 },
	};
	const cel_target_desc td = { .color = CEL_FMT_A8R8G8B8, .depth = CEL_FMT_Z24S8 };
	static const struct {
		float x, y, s, t;
	} v[] = { { 0, 0, 0, 0 }, { 0, 64, 0, 1 }, { 64, 0, 1, 0 }, { 32, 32, .5f, .5f },
		  { 32, 64, .5f, 1 }, { 64, 32, 1, .5f } };
	const uint32_t texel[4] = { 0xff3060c0, 0xff3060c0, 0xff3060c0, 0xff3060c0 };

	for (size_t i = 0; i < COUNT(cases); i++) {
		struct fake_drm_stats before, after;
		cel_texture *tex;
		cel_buffer *vb;
		const char *err;
		cel_state *st;
		struct ctx c;

		fake_drm_install(FAKE_NOUVEAU);
		c = open_ctx_desc(64, 64, (cel_device_desc){ .backend = CEL_BACKEND_NOUVEAU }, td);
		tex = make_texture(&c, (cel_texture_desc){ .width = 2, .height = 2 }, texel);
		st = bake(&c, &(cel_state_desc){ .combiner = &cel_rc_preset_replace, .tex = { tex },
						 .depth = CEL_DEPTH_LESS });
		vb = upload(&c, v, sizeof(v), CEL_BUF_VRAM_LOW);
		before = fake_drm_get_stats();

		begin(&c, 0xff000000);
		pixel_space(&c);
		for (int j = 0; j < cases[i].before; j++)
			cel_fill_rect(c.cb, c.rt, j % 64, 62, 1, 1, 0xff00ff00);
		cel_bind(c.cb, st);
		cel_vbuf(c.cb, CEL_ATTR_POS, vb, 0, 16, CEL_F32x2);
		cel_vbuf(c.cb, CEL_ATTR_TEX0, vb, 8, 16, CEL_F32x2);
		cel_draw_arrays(c.cb, CEL_TRIS, 0, 3);
		for (int j = 0; j < cases[i].between; j++)
			cel_fill_rect(c.cb, c.rt, 63, j % 64, 1, 1, 0xffff0000);
		cel_draw_arrays(c.cb, CEL_TRIS, 3, 3);	/* nothing is dirty here */
		finish(&c, NULL);
		after = fake_drm_get_stats();
		CHECK(after.submits - before.submits == cases[i].submits, "case %zu: %u submits", i,
		      after.submits - before.submits);
		CHECK(pixel(&c, 4, 4) == texel[0] && pixel(&c, 40, 40) == texel[0],
		      "case %zu: triangles %08x, %08x", i, pixel(&c, 4, 4), pixel(&c, 40, 40));
		CHECK(pixel(&c, 60, 60) == 0xff000000, "case %zu: background %08x", i, pixel(&c, 60, 60));
		if (cases[i].between >= 64)
			CHECK(pixel(&c, 63, 20) == 0xffff0000 && pixel(&c, 63, 63) == 0xffff0000,
			      "case %zu: fills are missing", i);
		if (cases[i].before >= 64)
			CHECK(pixel(&c, 40, 62) == 0xff00ff00, "case %zu: early fills are missing", i);
		cel_texture_destroy(tex);
		cel_state_free(st);
		cel_buffer_destroy(vb);
		close_ctx(&c);
		err = fake_drm_remove();
		CHECK(!err, "case %zu: %s", i, err);
	}
}

/* A DMA_GET that keeps changing, but outside the ring, is no progress. */
static void test_wild_get(void)
{
	const cel_device_desc desc = { .backend = CEL_BACKEND_NV11DRM, .push_size = 32u << 10 };
	cel_device *dev;
	cel_cmdbuf *cb;
	cel_target *rt;
	const char *err;
	bool sent = true;

	fake_drm_install(FAKE_NV11DRM);
	REQUIRE(!cel_device_open(&desc, &dev), dev);
	REQUIRE(!cel_cmdbuf_create(dev, &cb), dev);
	REQUIRE(!cel_target_create(dev, &(cel_target_desc){ .width = 64, .height = 64,
			.color = CEL_FMT_X8R8G8B8, .depth = CEL_FMT_Z24S8 }, &rt), dev);
	fake_drm_run_wild();
	for (int i = 0; sent && i < 10000; i++) {
		cel_set_target(cb, rt);
		cel_clear(cb, CEL_CLEAR_COLOR, 0, 1, 0);
		sent = cel_submit(cb);
	}
	CHECK(!sent && strstr(cel_last_error(dev), "outside the pushbuffer"), "%s", cel_last_error(dev));
	cel_target_destroy(rt);
	cel_cmdbuf_destroy(cb);
	cel_device_close(dev);
	err = fake_drm_remove();
	CHECK(!err, "%s", err);
}

/* -------------------------------------------------------------- display */

/* Is the whole screen this colour? */
static void check_screen(uint32_t x8, uint32_t r5, const char *what)
{
	const struct fake_drm_screen s = fake_drm_get_screen();
	uint32_t bad = 0;

	for (uint32_t y = 0; y < s.height; y++)
		for (uint32_t x = 0; x < s.width; x++)
			bad += s.format == DRM_FORMAT_RGB565 ?
			       ((const uint16_t *)(s.pixels + y * s.pitch))[x] != r5 :
			       ((const uint32_t *)(s.pixels + y * s.pitch))[x] != x8;
	CHECK(!bad, "%s: %u wrong pixels on screen", what, bad);
}

static int present_color(cel_device *dev, cel_cmdbuf *cb, cel_display *disp, uint32_t argb)
{
	cel_set_target(cb, cel_display_backbuffer(disp));
	cel_clear(cb, CEL_CLEAR_COLOR, argb, 1, 0);
	REQUIRE(cel_submit(cb), dev);
	return cel_display_present(disp, true);
}

/* Trouble with the display, one kind per device. */
static void test_display_errors(void)
{
	static const struct {
		enum fake_flip flip;
		int err;
	} flips[] = {
		{ FLIP_OK, 0 }, { FLIP_STRAY, 0 }, { FLIP_LOST, -ETIME }, { FLIP_EOF, -EIO },
		{ FLIP_GARBAGE, -EIO },
	};

	for (size_t i = 0; i < COUNT(flips) * 2; i++) {
		const int want = flips[i / 2].err;
		const bool two = i & 1;		/* no memory for a third buffer */
		cel_target *back;
		cel_display_info info;
		cel_buffer *hog = NULL;
		cel_display *disp;
		cel_device *dev;
		cel_cmdbuf *cb;
		const char *err;

		fake_drm_install(FAKE_NV11DRM);
		REQUIRE(!cel_device_open(&(cel_device_desc){ .backend = CEL_BACKEND_NV11DRM }, &dev), dev);
		REQUIRE(!cel_cmdbuf_create(dev, &cb), dev);
		if (two)
			REQUIRE(!cel_buffer_create(dev, 13u << 20, CEL_BUF_VRAM_LOW, &hog), dev);
		REQUIRE(!cel_display_open(dev, 640, 480, CEL_FMT_X8R8G8B8, &disp), dev);
		cel_display_get_info(disp, &info);
		CHECK(info.buffers == (two ? 2 : 3) && !cel_last_error(dev)[0], "%u buffers", info.buffers);

		REQUIRE(!present_color(dev, cb, disp, 0xffff0000), dev);
		REQUIRE(!present_color(dev, cb, disp, 0xff00ff00), dev);
		check_screen(two ? 0xff00ff00 : 0xffff0000, 0, "before");
		CHECK(!two || !fake_drm_get_screen().busy_flips, "two buffers cannot be pipelined");
		fake_drm_break_flips(flips[i / 2].flip);
		back = cel_display_backbuffer(disp);
		CHECK(present_color(dev, cb, disp, 0xff0000ff) == want, "case %zu: %s", i,
		      cel_last_error(dev));
		if (want)
			CHECK(!cel_display_backbuffer(disp) && strstr(cel_last_error(dev), "earlier"),
			      "case %zu: got a buffer that may be on screen: %s", i, cel_last_error(dev));
		else
			CHECK(cel_display_backbuffer(disp) && cel_display_backbuffer(disp) != back,
			      "case %zu: back buffer", i);
		fake_drm_break_flips(FLIP_OK);
		/* Nobody knows what is on the screen, so that cannot be made good. */
		if (want) {
			CHECK(cel_display_present(disp, true) == want && cel_display_finish(disp) == want &&
			      !cel_display_backbuffer(disp), "case %zu: went on", i);
			/* A client that does not look gets an error, too. */
			cel_set_target(cb, cel_display_backbuffer(disp));
			cel_clear(cb, CEL_CLEAR_COLOR, 0xffffffff, 1, 0);
			CHECK(!cel_submit(cb) && strstr(cel_last_error(dev), "no render target"),
			      "case %zu: drew to no target: %s", i, cel_last_error(dev));
		} else {
			CHECK(!present_color(dev, cb, disp, 0xffffffff) && !cel_display_finish(disp),
			      "case %zu: %s", i, cel_last_error(dev));
			check_screen(0xffffffff, 0, "after");
		}
		CHECK(!cel_display_close(disp), "case %zu: %s", i, cel_last_error(dev));
		cel_buffer_destroy(hog);
		cel_cmdbuf_destroy(cb);
		cel_device_close(dev);
		err = fake_drm_remove();
		CHECK(!err, "case %zu: %s", i, err);
	}

	/* A refused flip changes nothing: try again. */
	for (int i = 0; i < 3; i++) {
		cel_display *disp;
		cel_device *dev;
		cel_cmdbuf *cb;
		const char *err;

		fake_drm_install(FAKE_NV11DRM);
		REQUIRE(!cel_device_open(&(cel_device_desc){ .backend = CEL_BACKEND_NV11DRM }, &dev), dev);
		REQUIRE(!cel_cmdbuf_create(dev, &cb), dev);
		if (i == 0) {
			fake_drm_fail_ioctl(DRM_IOCTL_MODE_GETCRTC);
			CHECK(cel_display_open(dev, 640, 480, CEL_FMT_X8R8G8B8, &disp) == -EIO && !disp &&
			      strstr(cel_last_error(dev), "query") && !fake_drm_get_screen().mode_sets,
			      "took a screen it cannot give back: %s", cel_last_error(dev));
		}
		REQUIRE(!cel_display_open(dev, 640, 480, CEL_FMT_X8R8G8B8, &disp), dev);
		REQUIRE(!present_color(dev, cb, disp, 0xffff0000), dev);
		if (i == 1) {
			fake_drm_fail_ioctl(DRM_IOCTL_MODE_PAGE_FLIP);
			CHECK(present_color(dev, cb, disp, 0xff00ff00) == -EIO, "refused flip");
		}
		CHECK(!present_color(dev, cb, disp, 0xff0000ff), "%s", cel_last_error(dev));
		check_screen(0xffff0000, 0, "the queued frame");
		REQUIRE(!cel_display_finish(disp), dev);
		check_screen(0xff0000ff, 0, "the last frame");
		if (i == 2)	/* cleanup goes on after an error, and reports it */
			fake_drm_fail_ioctl(DRM_IOCTL_MODE_RMFB);
		CHECK(cel_display_close(disp) == (i == 2 ? -EIO : 0), "close: %s", cel_last_error(dev));
		cel_cmdbuf_destroy(cb);
		cel_device_close(dev);
		err = fake_drm_remove();
		CHECK(!err == (i != 2), "%s", err);	/* that framebuffer is still there */
	}
}

static void test_display_format(cel_format color, uint32_t w, uint32_t h, uint32_t pitch,
				uint32_t fourcc)
{
	/* One clear colour per frame and what it is in memory. */
	static const struct {
		uint32_t argb, x8, r5;
	} frame[] = {
		{ 0xffff0000, 0xffff0000, 0xf800 }, { 0xff00ff00, 0xff00ff00, 0x07e0 },
		{ 0xff0000ff, 0xff0000ff, 0x001f }, { 0xffffffff, 0xffffffff, 0xffff },
	};
	struct fake_drm_screen s;
	cel_display_info info;
	cel_display *disp;
	cel_target *seen[4];
	cel_target_desc td;
	const char *err;
	cel_device *dev;
	cel_cmdbuf *cb;

	fake_drm_install(FAKE_NV11DRM);
	REQUIRE(!cel_device_open(&(cel_device_desc){ .backend = CEL_BACKEND_NV11DRM,
						     .validate = true }, &dev), dev);
	REQUIRE(!cel_cmdbuf_create(dev, &cb), dev);

	CHECK(cel_display_open(dev, 720, 400, color, &disp) == -ENOENT && !disp,
	      "a mode the monitor does not have");
	CHECK(!fake_drm_get_screen().mode_sets, "that must not touch the screen");

	REQUIRE(!cel_display_open(dev, w, h, color, &disp), dev);
	cel_display_get_info(disp, &info);
	CHECK(info.width == w && info.height == h && info.color == color && !info.monitor,
	      "%ux%u", info.width, info.height);
	/* DMT: 25.175 MHz / (800 * 525), 65 MHz / (1344 * 806) */
	CHECK(info.refresh_mhz == (w == 640 ? 59940 : 60004), "%u mHz", info.refresh_mhz);
	s = fake_drm_get_screen();
	CHECK(s.pixels && s.width == w && s.height == h && s.pitch == pitch && s.format == fourcc,
	      "%ux%u pitch %u format %x", s.width, s.height, s.pitch, s.format);
	CHECK(s.refresh_hz == (w == 640 ? 59 : 60), "the 60 Hz progressive mode, not %u Hz",
	      s.refresh_hz);

	for (size_t i = 0; i < COUNT(frame); i++) {
		cel_target *rt = cel_display_backbuffer(disp);

		seen[i] = rt;
		cel_target_get_desc(rt, &td);
		CHECK(td.width == w && td.depth == (pitch / w == 2 ? CEL_FMT_Z16 : CEL_FMT_Z24S8),
		      "back buffer format");
		s = fake_drm_get_screen();
		CHECK(s.pixels != cel_buffer_map(cel_target_color_buffer(rt)),
		      "drawing to the buffer on screen");
		cel_set_target(cb, rt);
		cel_clear(cb, CEL_CLEAR_ALL, frame[i].argb, 1, 0);
		REQUIRE(cel_submit(cb), dev);
		REQUIRE(!cel_display_present(disp, i & 1), dev);
		/* This frame is queued, the one before on the screen. */
		if (i)
			check_screen(frame[i - 1].x8, frame[i - 1].r5, "one behind");
		CHECK(fake_drm_get_screen().busy_flips == i, "the GPU ran dry before flip %zu", i);
		CHECK(fake_drm_get_stats().busy, "frame %zu: presenting waited for its own frame", i);
	}
	REQUIRE(!cel_display_finish(disp), dev);
	check_screen(frame[3].x8, frame[3].r5, "finished");
	REQUIRE(!cel_display_finish(disp), dev);
	s = fake_drm_get_screen();
	CHECK(seen[0] != seen[1] && seen[0] != seen[2] && seen[1] != seen[2] && seen[0] == seen[3],
	      "three buffers in turn");
	CHECK(cel_target_depth_buffer(seen[0]) == cel_target_depth_buffer(seen[1]) &&
	      cel_target_depth_buffer(seen[0]) == cel_target_depth_buffer(seen[2]),
	      "one depth buffer for all");
	cel_display_get_info(disp, &info);
	CHECK(s.mode_sets == 1 && s.sync_flips == 2 && s.async_flips == 2 && info.presents == 4 &&
	      info.buffers == 3, "%u mode sets, %u + %u flips", s.mode_sets, s.sync_flips,
	      s.async_flips);

	CHECK(!cel_display_close(disp), "%s", cel_last_error(dev));
	s = fake_drm_get_screen();
	CHECK(!s.pixels && s.mode_sets == 2, "the CRTC is still on");
	cel_cmdbuf_destroy(cb);
	cel_device_close(dev);
	err = fake_drm_remove();
	CHECK(!err, "%s", err);
}

static void test_display(void)
{
	struct ctx c = open_ctx(16, 16);
	cel_display *disp;

	CHECK(cel_display_open(c.dev, 640, 480, CEL_FMT_X8R8G8B8, &disp) == -ENODEV && !disp,
	      "the software backend has no monitor");
	close_ctx(&c);

	test_display_format(CEL_FMT_X8R8G8B8, 640, 480, 2560, DRM_FORMAT_XRGB8888);
	test_display_format(CEL_FMT_A8R8G8B8, 1024, 768, 4096, DRM_FORMAT_XRGB8888);
	test_display_format(CEL_FMT_R5G6B5, 1024, 768, 2048, DRM_FORMAT_RGB565);

	/* A hang must surface as an error and still let go of the screen. */
	{
		cel_device *dev;
		cel_cmdbuf *cb;
		const char *err;

		fake_drm_install(FAKE_NV11DRM);
		REQUIRE(!cel_device_open(&(cel_device_desc){ .backend = CEL_BACKEND_NV11DRM },
					 &dev), dev);
		REQUIRE(!cel_cmdbuf_create(dev, &cb), dev);
		REQUIRE(!cel_display_open(dev, 640, 480, CEL_FMT_X8R8G8B8, &disp), dev);
		cel_set_target(cb, cel_display_backbuffer(disp));
		cel_clear(cb, CEL_CLEAR_COLOR, 0, 1, 0);
		fake_drm_hang();
		REQUIRE(cel_submit(cb), dev);
		/* The next frame meets it, or whoever asks for this one. */
		CHECK(!cel_display_present(disp, false), "%s", cel_last_error(dev));
		CHECK(cel_display_finish(disp) == -EIO, "hang not reported");
		cel_set_target(cb, cel_display_backbuffer(disp));
		cel_clear(cb, CEL_CLEAR_COLOR, 0, 1, 0);
		REQUIRE(cel_submit(cb), dev);
		CHECK(cel_display_present(disp, false) == -EIO, "hang not reported");
		CHECK(!fake_drm_get_screen().async_flips, "flip to an unfinished frame");
		CHECK(cel_display_close(disp) == -EIO, "hang not reported by close");
		CHECK(!fake_drm_get_screen().pixels, "the CRTC is still on");
		cel_cmdbuf_destroy(cb);
		cel_device_close(dev);
		err = fake_drm_remove();
		CHECK(!err, "%s", err);
	}
}

/* ------------------------------------------------- checksums, benchmark */

static void test_checksums(void)
{
	/*
	 * Regression values, recorded from the images the tests above verify.
	 * A change is fine if those tests still pass; update the value then.
	 */
	static const uint32_t golden[] = {
		0xa0c7bb8c, 0x23a501a4, 0xec1b1961, 0x549cc705, 0xed1832c5,
	};
	static const char *const name[] = { "triangle", "sphere", "dot3", "attenuation", "shadow" };
	struct ctx c = open_ctx(128, 128);
	const uint32_t sum[] = {
		render_triangle(&c), render_sphere(&c), render_dot3(&c, dot3_light),
		render_attenuation(&c), render_shadow(&c, &shadow_from_above, NULL),
	};

	for (size_t i = 0; i < COUNT(sum); i++)
		CHECK(sum[i] == golden[i], "%s: checksum 0x%08x, expected 0x%08x", name[i], sum[i],
		      golden[i]);
	close_ctx(&c);
}

static void bench(const char *name, uint32_t (*fn)(struct ctx *c))
{
	struct ctx c = open_ctx(640, 480);
	double best = 1e9;
	cel_frame_stats s;

	for (int i = 0; i < 10; i++) {
		cel_reset_stats(c.dev);
		fn(&c);
		best = fmin(best, submit_ms);
	}
	cel_get_stats(c.dev, &s);
	printf("  %-12s 640x480: %6.2f ms, %llu triangles, %.2f Mpixel\n", name, best,
	       (unsigned long long)s.triangles, (double)s.pixels * 1e-6);
	close_ctx(&c);
}

static uint32_t bench_dot3(struct ctx *c)
{
	return render_dot3(c, dot3_light);
}

static uint32_t bench_shadow(struct ctx *c)
{
	return render_shadow(c, &shadow_from_above, NULL);
}

int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*fn)(void);
	} tests[] = {
		{ "encoding", test_encoding },
		{ "validator", test_validator },
		{ "triangle", test_triangle },
		{ "sphere, 8 lights", test_lit_sphere },
		{ "light models", test_light_models },
		{ "DOT3 bump mapping", test_dot3 },
		{ "cube maps", test_cube_maps },
		{ "2D+1D attenuation", test_attenuation },
		{ "shadow volumes", test_shadow_volumes },
		{ "textures", test_textures },
		{ "pixel pipeline", test_pixel_pipeline },
		{ "16/32-bit stencil", test_stencil_formats },
		{ "fog", test_fog },
		{ "tile pitch", test_tile_pitch },
		{ "primitives", test_primitives },
		{ "2D engine, RTT", test_2d_and_rtt },
		{ "flush", test_flush },
		{ "lazy state", test_lazy_state },
		{ "pushbuffer ring", test_ring },
		{ "ring errors", test_ring_errors },
		{ "misuse", test_misuse },
		{ "mipmaps", test_mipmaps },
		{ "matrices", test_matrices },
		{ "kernel backends", test_kernel_backends },
		{ "tiny pushbuffer", test_tiny_pushbuffer },
		{ "nouveau splits", test_nouveau_split },
		{ "GET outside the ring", test_wild_get },
		{ "display", test_display },
		{ "display errors", test_display_errors },
		{ "checksums", test_checksums },
	};
	bool run_bench = false;

	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--bench"))
			run_bench = true;
		else if (!strcmp(argv[i], "--dump") && i + 1 < argc)
			dump_dir = argv[++i];
		else
			return fprintf(stderr, "usage: %s [--dump DIR] [--bench]\n", argv[0]), 2;
	}
	for (size_t i = 0; i < COUNT(tests); i++) {
		int before = failures;

		tests[i].fn();
		printf("%s  %s\n", failures == before ? "ok  " : "FAIL", tests[i].name);
	}
	printf("%d checks, %d failures\n", checks, failures);
	if (run_bench) {
		dump_dir = NULL;
		validate = false;
		bench("triangle", render_triangle);
		bench("sphere", render_sphere);
		bench("dot3", bench_dot3);
		bench("attenuation", render_attenuation);
		bench("shadow", bench_shadow);
	}
	return failures != 0;
}
