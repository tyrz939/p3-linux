/* SPDX-License-Identifier: MIT */
/*
 * Microbenchmarks for a real NV11. Prints Markdown tables.
 *
 *   bench_hw [GROUP...]		measure (nv11drm or nouveau); default: every group
 *   bench_hw --check [GROUP...]	run every stream once through the validator and
 *					the software GPU; the numbers mean nothing then
 *
 * Every figure is the best of RUNS runs of at least MIN_MS each, from the
 * doorbell to the fence. Recording the stream is not included.
 */
#define _GNU_SOURCE
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef __SSE__
#include <xmmintrin.h>
#endif

#include "internal.h"

#define COUNT(a)	(sizeof(a) / sizeof((a)[0]))
#define RUNS		3
#define MIN_MS		150.0
#define MAX_WORDS	(8u << 20)
#define W		1024
#define H		768
#define MPIX		(W * H * 1e-6)

static cel_device *dev;
static cel_cmdbuf *cb;
static bool check;

#define REQUIRE(cond)                                                                     \
	do {                                                                              \
		if (!(cond)) {                                                            \
			fflush(stdout);                                                   \
			fprintf(stderr, "%s:%d: %s: %s\n", __func__, __LINE__, #cond,     \
				cel_last_error(dev));                                     \
			exit(1);                                                          \
		}                                                                         \
	} while (0)

/* -------------------------------------------------------------- harness */

typedef void (*record_fn)(const void *arg, int reps);

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static double run_once(record_fn record, const void *arg, int reps, size_t *words)
{
	double start;
	uint32_t fence;

	record(arg, reps);
	cel_cmdbuf_words(cb, words);
	start = now();
	fence = cel_submit(cb);
	REQUIRE(fence);
	REQUIRE(!cel_wait_fence(dev, fence, 20000000000));
	return now() - start;
}

/* Seconds per repetition. */
static double measure(record_fn record, const void *arg)
{
	double best = 1e9, t;
	size_t words;
	int reps = 1;

	REQUIRE(!cel_wait_idle(dev));
	if (check)
		return run_once(record, arg, 1, &words);
	for (;;) {
		double grow;

		t = run_once(record, arg, reps, &words);
		if (t * 1e3 >= MIN_MS || words * 2 > MAX_WORDS)
			break;
		grow = MIN_MS * 1.15e-3 / fmax(t, 1e-5);
		reps = (int)ceil(reps * fmin(grow, 16));
	}
	for (int i = 0; i < RUNS; i++)
		best = fmin(best, run_once(record, arg, reps, &words));
	return best / reps;
}

static cel_state *bake(const cel_state_desc *d)
{
	cel_state *s = cel_state_bake(dev, d);

	REQUIRE(s);
	return s;
}

/* A target whose memory placement the benchmark decides. */
static cel_target *make_target(uint32_t w, uint32_t h, bool wide, bool depth, cel_domain zeta,
			       bool tile_color, bool tile_zeta, uint32_t gap)
{
	const uint32_t cpp = wide ? 4 : 2, pitch = cel_tile_pitch(w * cpp);
	struct cel_buffer_hint hint = { .cpp = cpp };
	cel_target *t = calloc(1, sizeof(*t));
	cel_buffer *pad = NULL;

	t->dev = dev;
	t->desc = (cel_target_desc){ w, h, wide ? CEL_FMT_A8R8G8B8 : CEL_FMT_R5G6B5,
				     !depth ? CEL_FMT_NONE : wide ? CEL_FMT_Z24S8 : CEL_FMT_Z16 };
	t->color_pitch = t->zeta_pitch = pitch;
	hint.tile_pitch = tile_color ? pitch : 0;
	REQUIRE(!cel_buffer_create_hinted(dev, (size_t)pitch * h, CEL_BUF_VRAM_LOW, &hint, &t->color));
	if (gap)
		REQUIRE(!cel_buffer_create(dev, gap, CEL_BUF_VRAM_LOW, &pad));
	hint.tile_pitch = tile_zeta ? pitch : 0;
	hint.zeta = true;
	if (depth)
		REQUIRE(!cel_buffer_create_hinted(dev, (size_t)pitch * h, zeta, &hint, &t->zeta));
	cel_buffer_destroy(pad);
	return t;
}

static cel_target *std_target(bool wide, bool depth)
{
	return make_target(W, H, wide, depth, CEL_BUF_VRAM_HIGH, true, true, 0);
}

static void pixel_space(void)
{
	cel_mat4 m;

	cel_mat4_ortho(&m, 0, W, H, 0, -1, 1);
	cel_matrix(cb, CEL_MAT_PROJ, &m);
}

static uint32_t read_pixel(cel_target *t, uint32_t x, uint32_t y)
{
	const uint8_t *p = t->color->map;

	REQUIRE(!cel_wait_idle(dev));
	p += y * t->color_pitch;
	return t->desc.color == CEL_FMT_R5G6B5 ? ((const uint16_t *)p)[x] : ((const uint32_t *)p)[x];
}

/* ------------------------------------------------- full-screen layers */

struct layer {
	cel_target *t;
	cel_state *st;
	uint32_t color;
	float s, t0;		/* texture coordinates at the far corner */
	float clear_z;		/* below 0: do not clear */
};

static void rec_layers(const void *arg, int reps)
{
	const struct layer *l = arg;

	cel_set_target(cb, l->t);
	if (l->clear_z >= 0)
		cel_clear(cb, CEL_CLEAR_DEPTH | CEL_CLEAR_STENCIL, 0, l->clear_z, 0);
	pixel_space();
	cel_bind(cb, l->st);
	cel_vertex_constant(cb, CEL_ATTR_COLOR, (float)(l->color >> 16 & 0xff) / 255,
			    (float)(l->color >> 8 & 0xff) / 255, (float)(l->color & 0xff) / 255,
			    (float)(l->color >> 24) / 255);
	while (reps--) {
		static const float corner[4][2] = { { 0, 0 }, { 0, 1 }, { 1, 1 }, { 1, 0 } };

		cel_imm_begin(cb, CEL_QUADS);
		for (int i = 0; i < 4; i++) {
			for (uint32_t u = 0; u < 2; u++)
				cel_imm_texcoord(cb, u, corner[i][0] * l->s, corner[i][1] * l->t0, 0, 1);
			cel_imm_vertex(cb, corner[i][0] * W, corner[i][1] * H, 0);
		}
		cel_imm_end(cb);
	}
}

/* Mpixel/s of full-screen layers; the one depth clear is lost in the noise. */
static double layers(cel_target *t, const cel_state_desc *d, float s, float t0, float clear_z)
{
	struct layer l = { t, bake(d), 0x40302010, s, t0, clear_z };
	double rate = MPIX / measure(rec_layers, &l);

	cel_state_free(l.st);
	return rate;
}

static cel_texture *noise(cel_format f, uint32_t size, bool mips)
{
	cel_texture_desc d = { .format = f, .width = size, .height = size };
	uint32_t seed = 12345;
	uint32_t *buf = malloc(size * size * 4);
	cel_texture *t;

	for (uint32_t i = 0; i < size * size; i++) {
		seed = seed * 1664525 + 1013904223;
		buf[i] = seed ^ seed >> 16;
	}
	if (mips)
		for (uint32_t s = size; s; s >>= 1)
			d.levels++;
	REQUIRE(!cel_texture_create(dev, &d, &t));
	for (uint32_t l = 0; l < (d.levels ? d.levels : 1); l++)
		REQUIRE(!cel_texture_upload(t, 0, l, buf, 0));
	free(buf);
	return t;
}

/* ---------------------------------------------------- a: memory bandwidth */

static void rec_clear(const void *arg, int reps)
{
	const struct layer *l = arg;

	cel_set_target(cb, l->t);
	while (reps--)
		cel_clear(cb, l->color, 0xff123456, 1, 0);
}

static void rec_blit(const void *arg, int reps)
{
	const struct layer *l = arg;

	while (reps--)
		cel_blit(cb, l->t, 0, 0, l[1].t, 0, 0, W, H);
}

static void bandwidth_row(const char *what, double mpix, double bytes)
{
	printf("| %s | %.0f | %.0f | %.2f |\n", what, mpix, bytes, mpix * bytes * 1e-3);
}

static void bench_bandwidth(void)
{
	cel_target *t32 = std_target(true, true), *t16 = std_target(false, true);
	cel_target *other = std_target(true, false);
	cel_texture *tex = noise(CEL_FMT_A8R8G8B8, 1024, false);
	const cel_sampler nearest = { .min = CEL_FILTER_NEAREST, .mag = CEL_FILTER_NEAREST };
	struct layer c = { .t = t32, .color = CEL_CLEAR_COLOR };
	struct layer b[2] = { { .t = t32 }, { .t = other } };

	printf("\n### a) VRAM bandwidth, %dx%d\n\n"
	       "| operation | Mpixel/s | bytes/pixel | GB/s |\n|---|---:|---:|---:|\n", W, H);
	bandwidth_row("2D fill, 32 bpp (`cel_clear` colour)", MPIX / measure(rec_clear, &c), 4);
	c.color = CEL_CLEAR_DEPTH | CEL_CLEAR_STENCIL;
	bandwidth_row("2D fill, Z24S8 (`cel_clear` depth + stencil)", MPIX / measure(rec_clear, &c), 4);
	c.t = t16;
	c.color = CEL_CLEAR_COLOR;
	bandwidth_row("2D fill, 16 bpp", MPIX / measure(rec_clear, &c), 2);
	bandwidth_row("2D blit, 32 bpp, between two surfaces", MPIX / measure(rec_blit, b), 8);
	bandwidth_row("3D flat fill, 32 bpp", layers(t32, &(cel_state_desc){ 0 }, 0, 0, -1), 4);
	bandwidth_row("3D additive blend, 32 bpp",
		      layers(t32, &(cel_state_desc){ .blend = CEL_BLEND_ADD }, 0, 0, -1), 8);
	bandwidth_row("3D flat fill, Z test + write",
		      layers(t32, &(cel_state_desc){ .depth = CEL_DEPTH_LEQUAL }, 0, 0, 1), 12);
	bandwidth_row("3D additive blend, Z test + write",
		      layers(t32, &(cel_state_desc){ .depth = CEL_DEPTH_LEQUAL,
						     .blend = CEL_BLEND_ADD }, 0, 0, 1), 16);
	bandwidth_row("textured quad, A8R8G8B8 1:1, nearest",
		      layers(t32, &(cel_state_desc){ .tex = { tex }, .sampler = { nearest },
						     .combiner = &cel_rc_preset_replace },
			     1, 0.75f, -1), 8);
	bandwidth_row("textured quad, A8R8G8B8 1:1, nearest, blended",
		      layers(t32, &(cel_state_desc){ .tex = { tex }, .sampler = { nearest },
						     .combiner = &cel_rc_preset_replace,
						     .blend = CEL_BLEND_ADD }, 1, 0.75f, -1), 12);
	cel_texture_destroy(tex);
	cel_target_destroy(other);
	cel_target_destroy(t16);
	cel_target_destroy(t32);
}

/* --------------------------------------------------- b: 16 versus 32 bit */

static void bench_depth_16_32(void)
{
	static const struct {
		const char *name;
		uint32_t depth, blend;
		bool tex;
	} row[] = {
		{ "opaque, no Z", 0, 0, false },
		{ "opaque, Z test + write", CEL_DEPTH_LEQUAL, 0, false },
		{ "opaque, Z test only", CEL_DEPTH_LEQUAL_NOWRITE, 0, false },
		{ "alpha blend, no Z", 0, CEL_BLEND_ALPHA, false },
		{ "alpha blend, Z test only", CEL_DEPTH_LEQUAL_NOWRITE, CEL_BLEND_ALPHA, false },
		{ "additive blend, Z test only", CEL_DEPTH_LEQUAL_NOWRITE, CEL_BLEND_ADD, false },
		{ "DXT1 bilinear, Z test + write", CEL_DEPTH_LEQUAL, 0, true },
		{ "DXT1 bilinear, alpha blend, Z test only", CEL_DEPTH_LEQUAL_NOWRITE,
		  CEL_BLEND_ALPHA, true },
	};
	cel_target *t16 = std_target(false, true), *t32 = std_target(true, true);
	cel_texture *tex = noise(CEL_FMT_DXT1, 1024, false);

	printf("\n### b) 16-bit versus 32-bit fill rate, Mpixel/s\n\n"
	       "| layer | R5G6B5 + Z16 | A8R8G8B8 + Z24S8 | ratio |\n|---|---:|---:|---:|\n");
	for (size_t i = 0; i < COUNT(row); i++) {
		cel_state_desc d = { .depth = row[i].depth, .blend = row[i].blend };
		double r16, r32;

		if (row[i].tex)
			d.tex[0] = tex;
		r16 = layers(t16, &d, 1, 0.75f, 1);
		r32 = layers(t32, &d, 1, 0.75f, 1);
		printf("| %s | %.0f | %.0f | %.2fx |\n", row[i].name, r16, r32, r16 / r32);
	}
	cel_texture_destroy(tex);
	cel_target_destroy(t16);
	cel_target_destroy(t32);
}

/* --------------------------------------------------------- c: bank split */

static void bench_bank_split(void)
{
	static const struct {
		const char *name;
		cel_domain zeta;
		bool tiled;
	} row[] = {
		{ "Z in VRAM_HIGH, tiled (library default)", CEL_BUF_VRAM_HIGH, true },
		{ "Z in VRAM_LOW, tiled", CEL_BUF_VRAM_LOW, true },
		{ "Z in VRAM_HIGH, linear", CEL_BUF_VRAM_HIGH, false },
		{ "Z in VRAM_LOW, linear", CEL_BUF_VRAM_LOW, false },
	};
	const cel_state_desc opaque = { .depth = CEL_DEPTH_LEQUAL };
	const cel_state_desc blend = { .depth = CEL_DEPTH_LEQUAL_NOWRITE, .blend = CEL_BLEND_ALPHA };

	if (check)
		return;		/* breaks the validator's rules on purpose */
	printf("\n### c) Colour/Z placement, 32 bit, Mpixel/s (worst .. best of 8 distances "
	       "between the buffers, 16 KiB steps if tiled, else 4 KiB)\n\n"
	       "| placement | opaque, Z test + write | alpha blend, Z test |\n|---|---:|---:|\n");
	for (size_t i = 0; i < COUNT(row); i++) {
		double lo[2] = { 1e9, 1e9 }, hi[2] = { 0, 0 };

		for (uint32_t k = 0; k < 8; k++) {
			/* Tile regions start on 16 KiB, anything else on 4 KiB. */
			uint32_t gap = row[i].zeta == CEL_BUF_VRAM_HIGH ? 0 :
				       k * (row[i].tiled ? 0x4000 : 0x1000);
			cel_target *t = make_target(W, H, true, true, row[i].zeta, row[i].tiled,
						    row[i].tiled, gap);

			for (int j = 0; j < 2; j++) {
				double r = layers(t, j ? &blend : &opaque, 0, 0, 1);

				lo[j] = fmin(lo[j], r);
				hi[j] = fmax(hi[j], r);
			}
			cel_target_destroy(t);
			if (!gap && row[i].zeta == CEL_BUF_VRAM_HIGH)
				break;
		}
		if (hi[0] - lo[0] < 0.5 && hi[1] - lo[1] < 0.5)
			printf("| %s | %.0f | %.0f |\n", row[i].name, hi[0], hi[1]);
		else
			printf("| %s | %.0f .. %.0f | %.0f .. %.0f |\n", row[i].name, lo[0], hi[0],
			       lo[1], hi[1]);
	}
}

/* ------------------------------------------- d, e: where pixels are culled */

static void bench_z_reject(void)
{
	cel_target *t = std_target(true, true);
	cel_texture *a = noise(CEL_FMT_A8R8G8B8, 1024, false), *b = noise(CEL_FMT_A8R8G8B8, 1024, false);
	const cel_sampler nearest = { .min = CEL_FILTER_NEAREST, .mag = CEL_FILTER_NEAREST };
	const struct {
		const char *name;
		cel_texture *t0, *t1;
	} row[] = {
		{ "no texture", NULL, NULL },
		{ "1 texture (A8R8G8B8, nearest)", a, NULL },
		{ "2 textures, same", a, b },
	};

	printf("\n### d) Depth rejection against texturing, 32 bit, Mpixel/s\n\n"
	       "\"behind\": the Z buffer holds 0, every pixel fails. \"in front\": it holds 1.\n\n"
	       "| quad | texels per pixel step | in front | behind | behind, no colour writes |\n"
	       "|---|---:|---:|---:|---:|\n");
	for (size_t i = 0; i < COUNT(row); i++) {
		for (int step = 1; step <= 8; step *= 8) {
			cel_state_desc d = {
				.depth = CEL_DEPTH_LEQUAL_NOWRITE, .tex = { row[i].t0, row[i].t1 },
				.sampler = { nearest, nearest },
				.combiner = row[i].t1 ? &cel_rc_preset_lightmap_2x : NULL,
			};
			double front, behind, masked;

			front = layers(t, &d, (float)step, 0.75f * (float)step, 1);
			d.depth = CEL_DEPTH_LESS_NOWRITE;
			behind = layers(t, &d, (float)step, 0.75f * (float)step, 0);
			d.color_write_disable = CEL_NO_COLOR;
			masked = layers(t, &d, (float)step, 0.75f * (float)step, 0);
			printf("| %s | %d | %.0f | %.0f | %.0f |\n", row[i].name,
			       row[i].t0 ? step : 0, front, behind, masked);
			if (!row[i].t0)
				break;
		}
	}
	cel_texture_destroy(a);
	cel_texture_destroy(b);
	cel_target_destroy(t);
}

static void bench_alpha_test(void)
{
	static const struct {
		const char *name;
		uint32_t depth, blend;
	} row[] = {
		{ "opaque, no Z", 0, 0 },
		{ "additive blend, no Z", 0, CEL_BLEND_ADD },
		{ "additive blend, Z test only", CEL_DEPTH_LEQUAL_NOWRITE, CEL_BLEND_ADD },
		{ "opaque, Z test + write", CEL_DEPTH_LEQUAL, 0 },
	};
	cel_target *t = std_target(true, true);

	printf("\n### e) Alpha test, 32 bit, Mpixel/s\n\n"
	       "| layer | test off | on, all pass | on, all rejected | gain |\n|---|---:|---:|---:|---:|\n");
	for (size_t i = 0; i < COUNT(row); i++) {
		cel_state_desc d = { .depth = row[i].depth, .blend = row[i].blend };
		double off, pass, reject;

		off = layers(t, &d, 0, 0, 1);
		d.alpha_func = NV_CMP_GREATER;	/* the layer's alpha is 0x40 */
		d.alpha_ref = 0;
		pass = layers(t, &d, 0, 0, 1);
		d.alpha_ref = 0x80;
		reject = layers(t, &d, 0, 0, 1);
		printf("| %s | %.0f | %.0f | %.0f | %.2fx |\n", row[i].name, off, pass, reject, reject / off);
	}
	cel_target_destroy(t);
}

/* ------------------------------------------------------------- f: vertices */

#define GRID_W		241
#define GRID_H		241
#define VERTS		(GRID_W * GRID_H)	/* 58081 */

struct draw {
	cel_target *t;
	cel_state *st;
	cel_buffer *vb;
	uint32_t stride;
	bool normals, weights;
	uint32_t lights;
	cel_light_type light_type;
	cel_prim prim;
	const uint16_t *idx;	/* NULL: draw_arrays */
	uint32_t count;
};

static void rec_draw(const void *arg, int reps)
{
	const struct draw *d = arg;
	cel_light l[8];
	cel_mat4 m;

	cel_set_target(cb, d->t);
	cel_mat4_ortho(&m, 0, GRID_W, 0, GRID_H, -1, 1);
	cel_matrix(cb, CEL_MAT_PROJ, &m);
	for (int i = 0; i < 8; i++)
		l[i] = (cel_light){
			.type = d->light_type,
			.position = { (float)(i * 30), (float)(200 - i * 20), 40 },
			.direction = { 0.1f * (float)i, 0.2f, -1 },
			.diffuse = { 0.1f, 0.1f, 0.1f }, .specular = { 0.1f, 0.1f, 0.1f },
			.attenuation = { 1, 0.01f, 0.001f }, .range = 1000,
			.spot_cutoff = 0.7f, .spot_exponent = 2,
		};
	cel_lights(cb, (1u << d->lights) - 1, l);
	if (d->weights) {
		cel_mat4_translate(&m, 0.25f, 0, 0);
		cel_matrix(cb, CEL_MAT_MV1, &m);
	}
	cel_weighting(cb, d->weights);
	cel_bind(cb, d->st);
	cel_vbuf_none(cb);
	cel_vbuf(cb, CEL_ATTR_POS, d->vb, 0, d->stride, CEL_F32x3);
	if (d->normals)
		cel_vbuf(cb, CEL_ATTR_NORMAL, d->vb, 12, d->stride, CEL_F32x3);
	if (d->weights)
		cel_vbuf(cb, CEL_ATTR_WEIGHT, d->vb, 24, d->stride, CEL_F32x1);
	while (reps--) {
		if (d->idx)
			cel_draw_idx16(cb, d->prim, d->idx, d->count);
		else
			cel_draw_arrays(cb, d->prim, 0, d->count);
	}
	cel_weighting(cb, false);
}

/* Position, normal, weight, padded to stride. One pixel per grid cell. */
static cel_buffer *grid_vb(cel_domain domain, uint32_t stride)
{
	cel_buffer *b;
	uint8_t *p;

	REQUIRE(!cel_buffer_create(dev, VERTS * stride, domain, &b));
	p = cel_buffer_map(b);
	for (uint32_t i = 0; i < VERTS; i++, p += stride) {
		float v[16] = { (float)(i % GRID_W), (float)(i / GRID_W), 0, 0, 0, 1, (float)(i & 1) };

		memcpy(p, v, stride);
	}
	return b;
}

/*
 * The grid cut into columns of `block` quads, each walked row by row, so that a
 * row finds the previous one in the vertex cache if the cache is large enough.
 */
static uint32_t grid_indices(uint16_t *idx, uint32_t block, bool strip)
{
	uint32_t n = 0;

	for (uint32_t x0 = 0; x0 + 1 < GRID_W; x0 += block) {
		const uint32_t width = CEL_MIN(block, GRID_W - 1 - x0);

		for (uint32_t y = 0; y + 1 < GRID_H; y++) {
			const uint32_t base = y * GRID_W + x0;

			if (strip) {
				for (uint32_t x = 0; x <= width; x++) {
					if (!x && n)	/* two repeats join the strips */
						idx[n++] = (uint16_t)base;
					idx[n++] = (uint16_t)(base + x);
					idx[n++] = (uint16_t)(base + x + GRID_W);
				}
				idx[n] = idx[n - 1];
				n++;
				continue;
			}
			for (uint32_t x = 0; x < width; x++) {
				const uint32_t v = base + x;
				const uint32_t q[6] = { v, v + GRID_W, v + 1, v + 1, v + GRID_W,
							v + GRID_W + 1 };

				for (int i = 0; i < 6; i++)
					idx[n++] = (uint16_t)q[i];
			}
		}
	}
	return n;
}

static double verts_per_s(struct draw *d)
{
	return (double)d->count / measure(rec_draw, d) * 1e-6;
}

static void bench_vertices(void)
{
	static const uint32_t num_lights[] = { 0, 1, 2, 4, 8 };
	static const uint32_t widths[] = { 2, 3, 4, 5, 6, 7, 8, 10, 12, 240 };
	cel_target *t = std_target(true, false);
	/* All triangles face away: the setup unit drops them, no pixel is drawn. */
	cel_state_desc unlit = { .cull = CEL_CULL_BACK };
	cel_state_desc lit = { .cull = CEL_CULL_BACK, .lighting = true };
	cel_state *st = bake(&unlit), *st_lit = bake(&lit), *st_local;
	cel_buffer *vram12 = grid_vb(CEL_BUF_VRAM_LOW, 12), *agp12 = grid_vb(CEL_BUF_AGP, 12);
	cel_buffer *vram = grid_vb(CEL_BUF_VRAM_LOW, 32), *agp = grid_vb(CEL_BUF_AGP, 32);
	uint16_t *idx = malloc((GRID_W - 1) * (GRID_H - 1) * 6 * sizeof(*idx) + 64);
	struct draw d = { .t = t, .st = st, .prim = CEL_TRI_STRIP, .count = VERTS,
			  .light_type = CEL_LIGHT_DIRECTIONAL };
	double per_vertex;

	cel_set_target(cb, t);
	cel_clear(cb, CEL_CLEAR_COLOR, 0x11223344, 1, 0);
	REQUIRE(cel_submit(cb));

	lit.local_viewer = true;
	lit.normalize = true;
	st_local = bake(&lit);

	printf("\n### f1) Vertex fetch and transform, no lighting, culled triangles, Mvertex/s\n\n"
	       "| vertex | primitive | VRAM | AGP |\n|---|---|---:|---:|\n");
	for (int big = 0; big < 2; big++)
		for (int list = 0; list < 2; list++) {
			double v, a;

			d.prim = list ? CEL_TRIS : CEL_TRI_STRIP;
			d.count = VERTS / 3 * 3;
			d.stride = big ? 32 : 12;
			d.normals = big;
			d.vb = big ? vram : vram12;
			v = verts_per_s(&d);
			d.vb = big ? agp : agp12;
			a = verts_per_s(&d);
			printf("| %s | %s | %.1f | %.1f |\n",
			       big ? "position + normal, 32-byte stride" : "position, 12-byte stride",
			       list ? "triangle list (3 vertices each)" : "one long strip (1 vertex each)",
			       v, a);
		}

	printf("\n### f2) Hardware lights, strip from VRAM, Mvertex/s\n\n"
	       "| lights | directional | point | spot | point, local viewer + normalize |\n"
	       "|---:|---:|---:|---:|---:|\n");
	d.prim = CEL_TRI_STRIP;
	d.vb = vram;
	d.stride = 32;
	d.normals = true;
	for (size_t i = 0; i < COUNT(num_lights); i++) {
		static const cel_light_type type[] = { CEL_LIGHT_DIRECTIONAL, CEL_LIGHT_POINT,
						       CEL_LIGHT_SPOT };

		d.lights = num_lights[i];
		printf("| %u |", d.lights);
		d.st = st_lit;
		for (size_t k = 0; k < COUNT(type); k++) {
			d.light_type = type[k];
			printf(" %.2f |", verts_per_s(&d));
		}
		d.st = st_local;
		d.light_type = CEL_LIGHT_POINT;
		printf(" %.2f |\n", verts_per_s(&d));
	}

	/*
	 * Post-transform cache. With 8 point lights the T&L unit is the only
	 * limit, so time counts transformed vertices. The first table repeats
	 * the vertices 0 .. K-1 over and over: a FIFO or LRU cache of S entries
	 * hits always for K <= S and never for K > S.
	 */
	d.st = st_lit;
	d.lights = 8;
	d.light_type = CEL_LIGHT_POINT;
	d.prim = CEL_TRIS;
	d.count = VERTS / 3 * 3;
	per_vertex = measure(rec_draw, &d) / d.count;
	printf("\n### f3) Post-transform vertex cache: indices cycling through K vertices\n\n"
	       "Transforms per index, from the time and the cost of one vertex with 8 point lights "
	       "(%.0f ns).\n\n| K | triangle list | triangle strip |\n|---:|---:|---:|\n",
	       per_vertex * 1e9);
	d.idx = idx;
	d.count = 36000;
	for (uint32_t k = 6; k <= 24; k++) {
		for (uint32_t i = 0; i < d.count; i++)
			idx[i] = (uint16_t)(i % k);
		d.prim = CEL_TRIS;
		printf("| %u | %.2f |", k, measure(rec_draw, &d) / d.count / per_vertex);
		d.prim = CEL_TRI_STRIP;
		printf(" %.2f |\n", measure(rec_draw, &d) / d.count / per_vertex);
	}

	printf("\n### f4) Indexed %dx%d-quad grid in blocks of w columns\n\n"
	       "\"T&L\": 8 point lights, transforms per triangle. \"unlit\": Mtriangle/s with no "
	       "lights, from VRAM.\n\n"
	       "| w | list T&L | strip T&L | list unlit | strip unlit | strip indices per triangle |\n"
	       "|---:|---:|---:|---:|---:|---:|\n", GRID_W - 1, GRID_H - 1);
	for (size_t i = 0; i < COUNT(widths); i++) {
		const double tris = (GRID_W - 1) * (GRID_H - 1) * 2;
		double acmr[2], rate[2], per_tri = 0;

		for (int strip = 0; strip < 2; strip++) {
			d.count = grid_indices(idx, widths[i], strip);
			d.prim = strip ? CEL_TRI_STRIP : CEL_TRIS;
			d.st = st_lit;
			d.lights = 8;
			acmr[strip] = measure(rec_draw, &d) / tris / per_vertex;
			d.st = st;
			d.lights = 0;
			rate[strip] = tris / measure(rec_draw, &d) * 1e-6;
			per_tri = d.count / tris;
		}
		printf("| %u | %.2f | %.2f | %.1f | %.1f | %.2f |\n", widths[i], acmr[0], acmr[1],
		       rate[0], rate[1], per_tri);
	}

	REQUIRE(read_pixel(t, 500, 300) == 0x11223344);	/* nothing was drawn, as planned */

	free(idx);
	cel_state_free(st);
	cel_state_free(st_lit);
	cel_state_free(st_local);
	cel_buffer_destroy(vram12);
	cel_buffer_destroy(agp12);
	cel_buffer_destroy(vram);
	cel_buffer_destroy(agp);
	cel_target_destroy(t);
}

/* ------------------------------------------------------- g: texture formats */

static void bench_textures(void)
{
	static const struct {
		const char *name;
		cel_format f;
	} fmt[] = {
		{ "DXT1 (4 bit)", CEL_FMT_DXT1 }, { "DXT5 (8 bit)", CEL_FMT_DXT5 },
		{ "R5G6B5 (16 bit)", CEL_FMT_R5G6B5 }, { "A8R8G8B8 (32 bit)", CEL_FMT_A8R8G8B8 },
	};
	cel_target *t = std_target(true, false);

	printf("\n### g) Texture formats, 1024x1024, opaque 32-bit target, no Z, Mpixel/s\n\n"
	       "| format | 1:1 bilinear | 2 textures 1:1 | 4x magnified | trilinear, between levels | "
	       "2x minified, no mipmaps |\n|---|---:|---:|---:|---:|---:|\n");
	for (size_t i = 0; i < COUNT(fmt); i++) {
		cel_texture *a = noise(fmt[i].f, 1024, false), *b = noise(fmt[i].f, 1024, false);
		cel_texture *m = noise(fmt[i].f, 1024, true);
		const cel_state_desc one = { .tex = { a }, .combiner = &cel_rc_preset_replace };
		const cel_state_desc two = { .tex = { a, b }, .combiner = &cel_rc_preset_lightmap_2x };
		const cel_state_desc tri = { .tex = { m }, .combiner = &cel_rc_preset_replace,
					     .sampler = { { .min = CEL_FILTER_TRILINEAR } } };

		printf("| %s |", fmt[i].name);
		printf(" %.0f |", layers(t, &one, 1, 0.75f, -1));
		printf(" %.0f |", layers(t, &two, 1, 0.75f, -1));
		printf(" %.0f |", layers(t, &one, 0.25f, 0.1875f, -1));
		printf(" %.0f |", layers(t, &tri, 1.41f, 0.75f * 1.41f, -1));
		printf(" %.0f |\n", layers(t, &one, 2, 1.5f, -1));
		cel_texture_destroy(a);
		cel_texture_destroy(b);
		cel_texture_destroy(m);
	}
	cel_target_destroy(t);
}

/* ------------------------------------------------ h1: two-matrix weighting */

/* Which modelview supplies the eye-space w of a vertex with this weight? */
static uint32_t weighted_quad(cel_target *t, float weight, float mv1_w, uint32_t x)
{
	cel_state *st = bake(&(cel_state_desc){ 0 });
	cel_mat4 m;

	cel_set_target(cb, t);
	cel_clear(cb, CEL_CLEAR_ALL, 0xff000000, 1, 0);
	cel_mat4_identity(&m);
	cel_matrix(cb, CEL_MAT_PROJ, &m);
	cel_matrix(cb, CEL_MAT_MV0, &m);
	m.m[15] = mv1_w;
	cel_matrix(cb, CEL_MAT_MV1, &m);
	cel_weighting(cb, true);
	cel_vertex_constant(cb, CEL_ATTR_WEIGHT, weight, 0, 0, 0);
	cel_bind(cb, st);
	cel_imm_begin(cb, CEL_QUADS);	/* x = 0.2 .. 0.3 of the half screen if w is 1 */
	cel_imm_vertex(cb, 0.2f, -0.5f, 0);
	cel_imm_vertex(cb, 0.3f, -0.5f, 0);
	cel_imm_vertex(cb, 0.3f, 0.5f, 0);
	cel_imm_vertex(cb, 0.2f, 0.5f, 0);
	cel_imm_end(cb);
	cel_weighting(cb, false);
	REQUIRE(cel_submit(cb));
	cel_state_free(st);
	return read_pixel(t, x, H / 2) & 0xffffff;
}

/*
 * One side of a shadow volume, from an edge 4 m away to where the matrix sends
 * it, in front of a wall 60 m away. Returns the pixels that lie before the wall:
 * a shadow volume that reaches infinity has to go behind it.
 */
static uint32_t extruded_side(bool infinite)
{
	/* x, y, z, weight */
	static const float edge[4][4] = {
		{ 0, -1, -4, 1 }, { 0, -1, -4, 0 }, { 0, 1, -4, 0 }, { 0, 1, -4, 1 },
	};
	static const float light[3] = { -0.5f, 0, -2 };
	const cel_target_desc td = { 256, 256, CEL_FMT_A8R8G8B8, CEL_FMT_Z24S8 };
	cel_state *st = bake(&(cel_state_desc){ .depth = CEL_DEPTH_LESS_NOWRITE });
	cel_buffer *vb;
	cel_target *t;
	cel_mat4 m;
	uint32_t *px = malloc(256 * 256 * 4), n = 0;
	const float near = 0.25f;

	REQUIRE(!cel_target_create(dev, &td, &t));
	REQUIRE(!cel_buffer_create(dev, sizeof(edge), CEL_BUF_AGP, &vb));
	memcpy(cel_buffer_map(vb), edge, sizeof(edge));
	cel_set_target(cb, t);
	cel_clear(cb, CEL_CLEAR_ALL, 0xff000000, 1 - near / 60, 0);
	cel_mat4_perspective(&m, 1.5707963f, 1, near, 0);
	cel_matrix(cb, CEL_MAT_PROJ, &m);
	cel_mat4_identity(&m);
	cel_matrix(cb, CEL_MAT_MV0, &m);
	if (infinite)
		cel_mat4_shadow_extrude_infinite(&m, light);
	else
		cel_mat4_shadow_extrude(&m, light, 1000);
	cel_matrix(cb, CEL_MAT_MV1, &m);
	cel_weighting(cb, true);
	cel_bind(cb, st);
	cel_vbuf_none(cb);
	cel_vbuf(cb, CEL_ATTR_POS, vb, 0, 16, CEL_F32x3);
	cel_vbuf(cb, CEL_ATTR_WEIGHT, vb, 12, 16, CEL_F32x1);
	cel_draw_arrays(cb, CEL_QUADS, 0, 4);
	cel_weighting(cb, false);
	REQUIRE(cel_submit(cb));
	REQUIRE(!cel_target_read_color(t, px));
	for (int i = 0; i < 256 * 256; i++)
		n += (px[i] & 0xffffff) != 0;
	free(px);
	cel_buffer_destroy(vb);
	cel_target_destroy(t);
	cel_state_free(st);
	return n;
}

/* The same on a software device of its own. */
static uint32_t extruded_side_sw(bool infinite, bool w_from_mv0)
{
	const cel_device_desc desc = { .backend = CEL_BACKEND_SW, .sw_eye_w_from_mv0 = w_from_mv0 };
	cel_device *hw_dev = dev;
	cel_cmdbuf *hw_cb = cb;
	uint32_t n;

	REQUIRE(!cel_device_open(&desc, &dev));
	REQUIRE(!cel_cmdbuf_create(dev, &cb));
	n = extruded_side(infinite);
	cel_cmdbuf_destroy(cb);
	cel_device_close(dev);
	dev = hw_dev;
	cb = hw_cb;
	return n;
}

static void bench_weighting(void)
{
	cel_target *t = std_target(true, true);
	cel_state *st = bake(&(cel_state_desc){ .cull = CEL_CULL_BACK });
	cel_buffer *vb = grid_vb(CEL_BUF_VRAM_LOW, 32);
	struct draw d = { .t = t, .st = st, .prim = CEL_TRI_STRIP, .count = VERTS, .vb = vb,
			  .stride = 32 };
	/* Centre of the quad if w = 1, and if w = 0.5 pushes it twice as far out. */
	const uint32_t near = W / 2 + W / 8, far = W / 2 + W / 4;
	bool at_near, at_far;
	double plain, weighted;

	printf("\n### h1) Two-matrix weighting\n\n"
	       "A quad with weight w, MV0 = identity, MV1 = identity but for its last element 0.5. "
	       "If all four components are blended, w = 0 draws it at twice the distance.\n\n"
	       "| weight | MV1[3][3] | drawn at eye w = 1 | drawn at eye w = 0.5 |\n|---:|---:|---|---|\n");
	for (int i = 0; i < 3; i++) {
		static const float cases[3][2] = { { 1, 0.5f }, { 0, 1 }, { 0, 0.5f } };

		at_near = weighted_quad(t, cases[i][0], cases[i][1], near);
		at_far = weighted_quad(t, cases[i][0], cases[i][1], far);
		printf("| %g | %g | %s | %s |\n", cases[i][0], cases[i][1], at_near ? "yes" : "no",
		       at_far ? "yes" : "no");
	}
	printf("\nShadow volume side extruded by MV1, 256x256: pixels in front of a wall 60 m away. "
	       "The finite one uses distance 1000.\n\n"
	       "| matrix | hardware | software, w blended | software, w from MV0 |\n|---|---:|---:|---:|\n");
	for (int inf = 0; inf < 2; inf++)
		printf("| `cel_mat4_shadow_extrude%s` | %u | %u | %u |\n",
		       inf ? "_infinite()" : "()", extruded_side(inf),
		       extruded_side_sw(inf, false), extruded_side_sw(inf, true));
	plain = verts_per_s(&d);
	d.weights = true;
	weighted = verts_per_s(&d);
	printf("\nThroughput, unlit strip from VRAM, 32-byte stride: %.1f Mvertex/s with one matrix, "
	       "%.1f Mvertex/s weighted.\n", plain, weighted);
	cel_buffer_destroy(vb);
	cel_state_free(st);
	cel_target_destroy(t);
}

/* ------------------------------------------------------------- h2: copies */

struct copy {
	cel_buffer *dst, *src;
	uint32_t bytes;
};

static void rec_copy(const void *arg, int reps)
{
	const struct copy *c = arg;
	const uint32_t slots = (uint32_t)(c->dst->size / c->bytes);

	for (int i = 0; i < reps; i++) {
		uint32_t at = (uint32_t)i % slots * c->bytes;

		cel_copy(cb, c->dst, at, 0, c->src, at, 0, c->bytes, 1);
	}
}

static double copy_rate(cel_buffer *dst, cel_buffer *src, uint32_t bytes)
{
	struct copy c = { dst, src, bytes };

	return bytes / measure(rec_copy, &c) * 1e-6;
}

static void copy_words(void *restrict dst, const void *restrict src, size_t n)
{
	uint32_t *d = dst;
	const uint32_t *s = src;

	for (size_t i = 0; i < n / 4; i++)
		__asm__ volatile("" : : "r"(d[i] = s[i]) : "memory");
}

static void copy_sse(void *restrict dst, const void *restrict src, size_t n)
{
#ifdef __SSE__
	float *d = dst;
	const float *s = src;

	for (size_t i = 0; i < n / 4; i += 16) {
		_mm_prefetch((const char *)(s + i + 80), _MM_HINT_NTA);
		_mm_stream_ps(d + i, _mm_loadu_ps(s + i));
		_mm_stream_ps(d + i + 4, _mm_loadu_ps(s + i + 4));
		_mm_stream_ps(d + i + 8, _mm_loadu_ps(s + i + 8));
		_mm_stream_ps(d + i + 12, _mm_loadu_ps(s + i + 12));
	}
	_mm_sfence();
#else
	memcpy(dst, src, n);
#endif
}

static void copy_libc(void *restrict dst, const void *restrict src, size_t n)
{
	memcpy(dst, src, n);
}

typedef void (*copy_fn)(void *restrict, const void *restrict, size_t);

/* MB/s; `block` is what one call moves, walking through the whole buffer. */
static double cpu_rate(copy_fn fn, void *dst, const void *src, size_t size, size_t block, bool walk_src)
{
	double best = 1e9;

	for (int run = 0; run < RUNS; run++) {
		size_t total = 0;
		double start = now(), t;

		do {
			for (size_t at = 0; at + block <= size; at += block) {
				fn((char *)dst + at, (const char *)src + (walk_src ? at : 0), block);
				total += block;
			}
			t = now() - start;
		} while (!check && t < MIN_MS * 1e-3);
		best = fmin(best, t / (double)total);
	}
	return 1e-6 / best;
}

static void bench_copies(void)
{
	static const uint32_t sizes[] = { 64, 256, 1024, 4096, 16384, 65536, 1 << 20, 4 << 20 };
	static const struct {
		const char *name;
		copy_fn fn;
	} cpu[] = {
		{ "libc `memcpy`", copy_libc }, { "dword loop", copy_words },
		{ "SSE `movntps` + prefetch", copy_sse },
	};
	const size_t size = 4 << 20;
	cel_buffer *agp, *agp2, *vram, *vram2;
	char *ram = aligned_alloc(4096, size), *ram2 = aligned_alloc(4096, size);

	REQUIRE(!cel_buffer_create(dev, size, CEL_BUF_AGP, &agp));
	REQUIRE(!cel_buffer_create(dev, size, CEL_BUF_AGP, &agp2));
	REQUIRE(!cel_buffer_create(dev, size, CEL_BUF_VRAM_LOW, &vram));
	REQUIRE(!cel_buffer_create(dev, size, CEL_BUF_VRAM_HIGH, &vram2));
	memset(ram, 0x5a, size);
	memset(ram2, 0xa5, size);

	printf("\n### h2) GPU copies (`cel_copy`, M2MF), MB/s\n\n"
	       "| bytes per copy | AGP to VRAM | VRAM to AGP | VRAM to VRAM |\n|---:|---:|---:|---:|\n");
	for (size_t i = 0; i < COUNT(sizes); i++)
		printf("| %u | %.0f | %.0f | %.0f |\n", sizes[i], copy_rate(vram, agp, sizes[i]),
		       copy_rate(agp, vram, sizes[i]), copy_rate(vram2, vram, sizes[i]));

	printf("\n### h3) CPU copies, MB/s\n\n"
	       "| method | RAM to VRAM (WC) | RAM to AGP (WC) | 4 KiB in L1 to VRAM | "
	       "4 KiB in L1 to AGP | RAM to RAM |\n|---|---:|---:|---:|---:|---:|\n");
	for (size_t i = 0; i < COUNT(cpu); i++)
		printf("| %s | %.0f | %.0f | %.0f | %.0f | %.0f |\n", cpu[i].name,
		       cpu_rate(cpu[i].fn, cel_buffer_map(vram), ram, size, 4096, true),
		       cpu_rate(cpu[i].fn, cel_buffer_map(agp), ram, size, 4096, true),
		       cpu_rate(cpu[i].fn, cel_buffer_map(vram), ram, size, 4096, false),
		       cpu_rate(cpu[i].fn, cel_buffer_map(agp), ram, size, 4096, false),
		       cpu_rate(cpu[i].fn, ram2, ram, size, 4096, true));
	printf("\nCPU reads (libc `memcpy` to RAM): %.1f MB/s from VRAM, %.1f MB/s from AGP memory.\n",
	       cpu_rate(copy_libc, ram, cel_buffer_map(vram), 256 << 10, 4096, true),
	       cpu_rate(copy_libc, ram, cel_buffer_map(agp), 256 << 10, 4096, true));

	free(ram);
	free(ram2);
	cel_buffer_destroy(agp);
	cel_buffer_destroy(agp2);
	cel_buffer_destroy(vram);
	cel_buffer_destroy(vram2);
}

/* ------------------------------------------------------------------ main */

int main(int argc, char **argv)
{
	static const struct {
		const char *name;
		void (*fn)(void);
	} group[] = {
		{ "a", bench_bandwidth }, { "b", bench_depth_16_32 }, { "c", bench_bank_split },
		{ "d", bench_z_reject }, { "e", bench_alpha_test }, { "f", bench_vertices },
		{ "g", bench_textures }, { "w", bench_weighting }, { "h", bench_copies },
	};
	cel_device_desc desc = { .push_size = 4 << 20 };
	cel_device_info info;
	int err;

	if (argc > 1 && !strcmp(argv[1], "--check")) {
		check = true;
		desc.backend = CEL_BACKEND_SW;
		desc.sw_vram_size = 64 << 20;	/* as on the card */
		desc.validate = true;
		argc--;
		argv++;
	}
	err = cel_device_open(&desc, &dev);
	if (err) {
		fprintf(stderr, "cannot open the device: %s\n", strerror(-err));
		return 1;
	}
	cel_device_get_info(dev, &info);
	if (info.backend == CEL_BACKEND_SW && !check) {
		fprintf(stderr, "no NV11 found; --check runs on the software GPU\n");
		return 1;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	REQUIRE(!cel_cmdbuf_create(dev, &cb));
	for (size_t i = 0; i < COUNT(group); i++) {
		bool wanted = argc < 2;

		for (int a = 1; a < argc; a++)
			wanted |= !strcmp(argv[a], group[i].name);
		if (wanted)
			group[i].fn();
	}
	cel_cmdbuf_destroy(cb);
	cel_device_close(dev);
	return 0;
}
