/* SPDX-License-Identifier: MIT */
/*
 * P3Mark 2001 - a 3DMark2000/2001 style showcase for libcelsius.
 *
 * Every pixel comes out of class 0x0096 methods. The CPU never touches the
 * framebuffer; it reads it back only to write image files.
 *
 * Frame layout: a scene is a sequence of passes. pm_pass() flushes what was
 * recorded so far and opens the next pass, so the GPU starts early and the
 * reference rasteriser can attribute pixels to passes for the report. State
 * carries over from pass to pass; the only fence comes from pm_submit() at the
 * end of the frame.
 *
 * Draws, lights, states and arrays go through the pm_ wrappers below because
 * they feed the cost model.
 */
#ifndef P3MARK_H
#define P3MARK_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <xmmintrin.h>

#include <celsius/celsius.h>

#define PM_PI		3.14159265f
#define PM_TAU		6.28318531f
#define PM_COUNT(a)	(sizeof(a) / sizeof((a)[0]))

/* ================================================================= maths */

typedef struct vec3 {
	float x, y, z;
} vec3;

static inline vec3 v3(float x, float y, float z) { return (vec3){ x, y, z }; }
static inline vec3 vadd(vec3 a, vec3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline vec3 vsub(vec3 a, vec3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline vec3 vmul(vec3 a, float s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline vec3 vscale(vec3 a, vec3 b) { return v3(a.x * b.x, a.y * b.y, a.z * b.z); }
static inline vec3 vmad(vec3 a, vec3 b, float s) { return vadd(a, vmul(b, s)); }
static inline float vdot(vec3 a, vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
/* 1 / sqrt(v), good to about 22 bits: the SSE estimate and one Newton-Raphson step. */
static inline __m128 pm_rsqrt4(__m128 v)
{
	const __m128 e = _mm_rsqrt_ps(v);

	return _mm_mul_ps(_mm_mul_ps(_mm_set1_ps(0.5f), e),
			  _mm_sub_ps(_mm_set1_ps(3), _mm_mul_ps(_mm_mul_ps(v, e), e)));
}

static inline float vlen(vec3 a) { return sqrtf(vdot(a, a)); }
static inline vec3 vlerp(vec3 a, vec3 b, float t) { return vmad(a, vsub(b, a), t); }

static inline vec3 vcross(vec3 a, vec3 b)
{
	return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}

static inline vec3 vnorm(vec3 a)
{
	float l = vlen(a);

	return l > 0 ? vmul(a, 1 / l) : a;
}

static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
static inline float satf(float v) { return clampf(v, 0, 1); }
static inline float lerpf(float a, float b, float t) { return a + (b - a) * t; }
static inline float fractf(float v) { return v - floorf(v); }

static inline float smooth(float a, float b, float v)
{
	v = satf((v - a) / (b - a));
	return v * v * (3 - 2 * v);
}

/* 0xAARRGGBB from linear 0..1 components. */
static inline uint32_t argb(vec3 c, float a)
{
	return (uint32_t)(satf(a) * 255 + 0.5f) << 24 | (uint32_t)(satf(c.x) * 255 + 0.5f) << 16 |
	       (uint32_t)(satf(c.y) * 255 + 0.5f) << 8 | (uint32_t)(satf(c.z) * 255 + 0.5f);
}

/* Direction packed for an EXPAND_NORMAL combiner input. */
static inline uint32_t pack_dir(vec3 d, float a)
{
	return argb(v3(d.x * 0.5f + 0.5f, d.y * 0.5f + 0.5f, d.z * 0.5f + 0.5f), a);
}

static inline vec3 rgb(uint32_t c)
{
	return v3((float)(c >> 16 & 0xff) / 255, (float)(c >> 8 & 0xff) / 255,
		  (float)(c & 0xff) / 255);
}

vec3 pm_point(const cel_mat4 *m, vec3 p);	/* affine */
vec3 pm_dir(const cel_mat4 *m, vec3 d);		/* rotation part only */
cel_mat4 pm_mul(cel_mat4 a, cel_mat4 b);
cel_mat4 pm_trans(float x, float y, float z);
cel_mat4 pm_scale(float x, float y, float z);
cel_mat4 pm_rot(float radians, float x, float y, float z);
/* World directions from eye-space ones, for cube map reflections. */
cel_mat4 pm_eye_to_world_rot(const cel_mat4 *view);

/* ================================================================= noise */

/* All of these tile with an integer period in both directions. */
float pm_hash(int x, int y, uint32_t seed);			/* 0..1 */
float pm_noise(float x, float y, int per, uint32_t seed);	/* about -1..1 */
float pm_fbm(float x, float y, int per, int octaves, uint32_t seed);
/* Distance to the nearest feature point; f2 gets the second nearest. */
float pm_worley(float x, float y, int per, uint32_t seed, float *f2);

/* ================================================================ images */

struct pm_img {
	uint32_t w, h;
	uint32_t *px;		/* A8R8G8B8 */
};

struct pm_app;

enum {
	PM_TEX_DXT1 = 1,	/* compress; alpha is dropped */
	PM_TEX_OPAQUE = 2,	/* X8R8G8B8 */
	PM_TEX_NORMAL = 4,	/* renormalise mip levels */
	PM_TEX_NOMIP = 8,
	PM_TEX_DXT5 = 16,	/* compress, with alpha */
	PM_TEX_GREY = 32,	/* I8: alpha serves as rgb, too */
};

/*
 * Blending two mipmaps halves the texture rate of NV11. Surfaces that would not
 * show the step between levels take the nearest one.
 */
#define PM_BILINEAR	CEL_FILTER_LINEAR_MIP_NEAREST

struct pm_img pm_img_new(uint32_t w, uint32_t h);
/* A8R8G8B8 to DXT1 blocks, or with alpha to DXT5 ones: 8 or 16 bytes per 4x4 texels. */
void pm_dxt_encode(const uint32_t *px, uint32_t w, uint32_t h, bool alpha, uint8_t *out);
/* Upload with mipmaps; frees the image. */
cel_texture *pm_texture(struct pm_app *a, struct pm_img img, uint32_t flags);
/* Tangent-space normal map from a wrapping height field; alpha = gloss (or 1). */
struct pm_img pm_normal_map(const float *height, const float *gloss, uint32_t w, uint32_t h,
			    float strength);
/* Cube map from a function of the (unit) direction; flags: 0 or PM_TEX_DXT1. */
cel_texture *pm_cube(struct pm_app *a, uint32_t size, vec3 (*fn)(vec3 dir, const void *arg),
		     const void *arg, uint32_t flags);
/* Soft round sprite: rgb = a = falloff. */
cel_texture *pm_glow(struct pm_app *a, uint32_t size, float power);
cel_texture *pm_star(struct pm_app *a, uint32_t size);
/* Shared lookup map for per-pixel unit vectors. */

/* ================================================================ meshes */

struct pm_vtx {			/* 32 bytes: one Pentium III cache line */
	float p[3];
	uint32_t c;
	int16_t n[4];		/* times 32767, n[3] unused */
	float t[2];
};

struct pm_build_vtx {
	float p[3], n[3];
	uint32_t c;
	float t[2];
};

/*
 * Grids become triangle strips of this many cells per row. A row then needs its
 * 8 new vertices only: the other 8 are still in the 16-entry vertex cache. This is
 * the measured optimum, 0.59 transforms per triangle; see docs/hw-benchmarks-nv11.md.
 */
#define PM_STRIP_WIDTH	7u
#define PM_VTX_CACHE	16u

/* A part of a mesh that can be culled and drawn on its own. */
struct pm_chunk {
	uint32_t first, count;	/* indices */
	uint32_t v0, nv;	/* vertices; v0 is a multiple of 4 */
	uint32_t tris, xf;	/* real triangles; vertices that miss the cache */
	vec3 mid, half;		/* bounding box */
};

/* Growable, CPU side; only used while a scene loads. */
struct pm_mesh {
	struct pm_build_vtx *v;
	uint16_t *i;		/* one strip per chunk, or triangles if list is set */
	struct pm_chunk *chunk;
	uint32_t nv, ni, nc, capv, capi, capc;
	uint32_t c_i0, c_v0;	/* start of the open chunk */
	bool list;		/* set before adding anything */
	int tile;		/* split patches into chunks of this many cells, 0 = off */
	cel_mat4 m;		/* applied to everything added */
	uint32_t color;
	float cell;		/* tessellate flat surfaces to about this size, 0 = off */
	float uv;		/* texture repeats per unit on flat surfaces */
};

struct pm_gmesh {
	cel_buffer *vb;
	uint16_t *idx;
	struct pm_chunk *chunk;
	uint32_t nv, ni, nc;
	uint32_t tris, xf;
	cel_prim prim;		/* CEL_TRI_STRIP or CEL_TRIS */
};

enum {	/* what a pass reads of a mesh, on top of the position */
	PM_POS = 0,
	PM_NORMAL = 1,
	PM_COLOR = 2,
	PM_UV0 = 4,		/* texture coordinates on unit 0 */
	PM_UV1 = 8,		/* ... on unit 1 */
	PM_POS0 = 16,		/* positions as coordinates of unit 0, for a texture matrix */
	PM_POS1 = 32,
	PM_LIT = PM_NORMAL | PM_UV0,
};

void pm_mesh_init(struct pm_mesh *m, float cell, float uv);
uint32_t pm_vert(struct pm_mesh *m, vec3 p, vec3 n, float s, float t);
void pm_tri(struct pm_mesh *m, uint32_t a, uint32_t b, uint32_t c);
/* Append a strip; flip swaps the winding of all its triangles. */
void pm_strip(struct pm_mesh *m, const uint32_t *idx, uint32_t n, bool flip);
/*
 * nu x nv cells of vertices base + i * du + j * dv, each cut into (a, a + du,
 * a + du + dv) and (a, a + du + dv, a + dv). Swap u and v to turn the faces around.
 */
void pm_grid(struct pm_mesh *m, uint32_t base, uint32_t du, uint32_t nu, uint32_t dv, uint32_t nv);
/* The same for v first when that is what the vertex normals ask for. */
void pm_grid_facing(struct pm_mesh *m, uint32_t base, uint32_t du, uint32_t nu, uint32_t dv, uint32_t nv);
/* Everything since the last call becomes a chunk. */
void pm_end_chunk(struct pm_mesh *m);
/* Calls fn for every triangle with area, wound as drawn. */
void pm_each_tri(const struct pm_mesh *m, void (*fn)(void *arg, const uint32_t v[3]), void *arg);
/* Parallelogram seen from the side its normal du x dv points to. */
void pm_patch(struct pm_mesh *m, vec3 o, vec3 du, vec3 dv);
void pm_patch_uv(struct pm_mesh *m, vec3 o, vec3 du, vec3 dv, int nu, int nv, float s0, float t0,
		 float s1, float t1);
void pm_box(struct pm_mesh *m, vec3 centre, vec3 half);
/* Surface of revolution around +y from (radius, y) pairs, bottom to top. */
void pm_lathe(struct pm_mesh *m, const float (*prof)[2], int n, int seg, float srep, float trep);
/* A straight shaft with concave flutes, slightly tapered. */
void pm_fluted(struct pm_mesh *m, float r0, float r1, float y0, float y1, int flutes, int per_flute,
	       int rings, float depth);
void pm_sphere(struct pm_mesh *m, float r, int slices, int stacks);
/* Tube around a closed path. lobes > 0 sculpts ridges that wind `turns` times. */
void pm_tube(struct pm_mesh *m, const vec3 *path, int n, float r, int sides, int lobes, float ridge,
	     float turns);
void pm_torus(struct pm_mesh *m, float major, float minor, int n, int sides);
/* Ring segment in the xy plane from angle a0 to a1, extruded by +-half_depth in z. */
void pm_arch(struct pm_mesh *m, float r_in, float r_out, float half_depth, float a0, float a1,
	     int seg);
/* Pointed gem with flat facets around the y axis. */
void pm_gem(struct pm_mesh *m, float r, float up, float down, float waist, int sides);
/* Copy to a buffer and free the CPU side vertices; indices are kept. */
struct pm_gmesh pm_upload(struct pm_app *a, struct pm_mesh *m, cel_domain domain);
void pm_mesh_free(struct pm_mesh *m);
/* Arrays only, those in mask (PM_NORMAL, ...); attributes left out use pm_color() and such. */
void pm_bind_mesh(struct pm_app *a, const struct pm_gmesh *g, uint32_t mask);
void pm_draw_bound(struct pm_app *a, const struct pm_gmesh *g);
void pm_draw(struct pm_app *a, const struct pm_gmesh *g, uint32_t mask);	/* both */
/* Of the bound mesh: one chunk, or those with a non-zero entry. */
void pm_draw_chunk(struct pm_app *a, const struct pm_gmesh *g, uint32_t k);
void pm_draw_visible(struct pm_app *a, const struct pm_gmesh *g, const uint8_t *visible);

/* =========================================================== application */

enum {	/* framebuffer traffic of a pass, bytes per pixel that passes */
	PM_CW = 1,		/* colour write */
	PM_CR = 2,		/* colour read (blending) */
	PM_ZR = 4,
	PM_ZW = 8,
};

#define PM_MAX_PASSES	48
#define PM_MAX_RES	96

struct pm_pass_stat {
	const char *name;
	uint32_t flags;
	float tex_bytes;
	double fragments, pixels;	/* rasterised; written */
	double pixel_bytes;	/* what those pixels move */
	double blit_bytes;	/* clears, blits and copies */
	double vram_vtx, agp_vtx;	/* vertex fetches, bytes */
	double push_bytes;	/* state and indices */
	double tnl_ms;		/* transform, lighting, triangle setup */
	double gpu_ms;		/* measured, with --profile */
	uint32_t draws, tris, verts, idx_bytes, lights;
};

struct pm_state {
	cel_state *s;
	bool lit;
};

struct pm_app {
	cel_device *dev;
	cel_device_info info;
	cel_cmdbuf *cb;
	cel_target *rt;		/* with --present, the current back buffer */
	cel_display *display;	/* NULL: offscreen */
	uint32_t w, h;
	uint32_t bpp;		/* 32: A8R8G8B8 + Z24S8, 16: R5G6B5 + Z16, no stencil */
	float aspect;
	bool validate, lowres;
	bool profile;		/* wait for the GPU after every pass and time it */

	/* frame state every pass starts from */
	float t;
	cel_mat4 proj, view;
	vec3 eye;
	cel_fog fog;
	bool weighting;

	/* what the command buffer already has */
	cel_mat4 sent_proj;
	cel_fog sent_fog;
	bool scissored;
	int sx, sy, sw, sh;
	const struct pm_state *in_effect;	/* bound, and nothing of it overridden since */
	const struct pm_gmesh *bound;
	uint32_t bound_mask;
	uint32_t attr_bytes[CEL_NUM_ATTRS];
	const cel_buffer *pos_buf;
	uint32_t pos_off;
	bool attr_agp, lit;
	uint32_t num_lights, num_points;	/* on; how many of them are not directional */

	/* write-only vertex stream: one half per frame in flight */
	cel_buffer *stream;
	uint8_t *stream_map;
	uint32_t stream_half, stream_off, stream_end, stream_peak;
	uint32_t half_fence[2];
	uint32_t frame;

	/* passes of the current frame */
	struct pm_pass_stat pass[PM_MAX_PASSES];
	uint32_t num_passes;
	bool in_pass;
	uint64_t last_pixels, last_fragments;
	uint32_t active_lights;		/* set by the scene, for the HUD */
	double gpu_ms;			/* spent submitting and, on sw, rasterising */

	uint64_t streams_checked;
	uint32_t issues;		/* validator errors + warnings */

	/* everything a scene creates, released when it ends */
	cel_texture *tex[PM_MAX_RES];
	cel_buffer *buf[PM_MAX_RES];
	struct pm_state state[PM_MAX_RES];
	cel_target *target[8];
	void *mem[PM_MAX_RES];
	uint32_t num_tex, num_buf, num_state, num_target, num_mem;

	/* shared by all scenes */
	cel_texture *glow, *star, *font;
	const struct pm_state *hud_flat, *hud_text;
};

double pm_now_ms(void);
#if defined(__GNUC__)
__attribute__((noreturn, format(printf, 2, 3)))
#endif
void pm_die(struct pm_app *a, const char *fmt, ...);

/* Registering wrappers: abort with a message on failure. States dither at 16 bpp. */
const struct pm_state *pm_state(struct pm_app *a, const cel_state_desc *d);
cel_buffer *pm_buffer(struct pm_app *a, size_t size, cel_domain domain);
cel_texture *pm_keep_tex(struct pm_app *a, cel_texture *t, int err);
cel_target *pm_target(struct pm_app *a, const cel_target_desc *d);
void *pm_alloc(struct pm_app *a, size_t size);	/* scene lifetime, zeroed */

void pm_camera(struct pm_app *a, vec3 eye, vec3 at, float roll, float fovy_deg, float near,
	       float far);
void pm_pass(struct pm_app *a, const char *name, uint32_t flags, float tex_bytes);
void pm_flush(struct pm_app *a);		/* start the open pass, no fence */
void pm_submit(struct pm_app *a);		/* end of the frame, with its fence */

/* The cel_ calls of the same name, seen by the cost model. */
/* Every frame starts on a->rt. Scissor before clearing a target of another size. */
void pm_set_target(struct pm_app *a, cel_target *rt);
void pm_scissor(struct pm_app *a, int x, int y, int w, int h);
void pm_scissor_off(struct pm_app *a);
/* Depth 1, stencil 0. Without a stencil buffer that part is skipped. */
void pm_clear(struct pm_app *a, uint32_t what, uint32_t color);
void pm_blit(struct pm_app *a, cel_target *dst, int dx, int dy, cel_target *src, int sx, int sy,
	     int w, int h);
void pm_copy(struct pm_app *a, cel_buffer *dst, uint32_t dst_offset, uint32_t src_offset,
	     uint32_t bytes);	/* from the vertex stream */
/* Does nothing if s is still in effect. What overrides a part of it has to go through these. */
void pm_bind(struct pm_app *a, const struct pm_state *s);
void pm_stencil(struct pm_app *a, const cel_stencil *st);
void pm_combiner_colors(struct pm_app *a, uint32_t color0, uint32_t color1);
void pm_lights(struct pm_app *a, uint32_t n, const cel_light *l);
void pm_attrs_off(struct pm_app *a);
void pm_attr(struct pm_app *a, cel_attr attr, cel_buffer *buf, uint32_t offset, uint32_t stride,
	     cel_vtx_format format);
/* Vertex colour while no array supplies one. Alpha is the brightest channel, for pm_glow_test. */
void pm_color(struct pm_app *a, vec3 c);
void pm_count_draw(struct pm_app *a, uint32_t tris, uint32_t verts, uint32_t indices);

void *pm_stream(struct pm_app *a, uint32_t bytes, uint32_t *offset);

/* Screen rectangle, a little widened, of a box; false if it is off screen. */
bool pm_box_rect(const struct pm_app *a, const cel_mat4 *view_proj, vec3 mid, vec3 half, int rect[4]);
/* Is any of the box inside the frustum? Conservative. */
bool pm_box_visible(const cel_mat4 *view_proj, vec3 mid, vec3 half);

/* Point light in world space, transformed by `view`. */
cel_light pm_point_light(const cel_mat4 *view, vec3 pos, vec3 color, float reach);
cel_light pm_dir_light(const cel_mat4 *view, vec3 shines, vec3 color);
struct pm_lamp {
	vec3 pos, color;
	float reach;
};
/*
 * Turn on the first `fixed` lights of l and those of the n lamps that matter most to
 * what is in the box, at most `max`. Lamps fade before they are left out, so none pops.
 * l needs room for 8.
 */
void pm_lights_near(struct pm_app *a, const cel_mat4 *view, cel_light *l, uint32_t fixed,
		    const struct pm_lamp *lamp, uint32_t n, uint32_t max, vec3 mid, vec3 half);
/*
 * What the same lights add to a diffuse white vertex, for lights and surfaces that
 * never move: those go into the vertex colours when the scene loads.
 */
vec3 pm_shade_point(vec3 p, vec3 n, vec3 pos, vec3 color, float reach);
vec3 pm_shade_dir(vec3 n, vec3 shines, vec3 color);

/* Camera-facing additive sprites, streamed. */
struct pm_sprite {
	vec3 pos;
	float size, angle;
	uint32_t color;
	vec3 axis;		/* non-zero: stretch along this world direction */
	float stretch;
};
struct pm_batch {
	uint32_t off, n;
};
/*
 * Building and drawing are separate so that a mirrored pass can reuse the quads:
 * the camera looks almost level, which leaves their images facing it as well.
 */
struct pm_batch pm_sprite_batch(struct pm_app *a, const cel_mat4 *view, const struct pm_sprite *s,
				uint32_t n);
void pm_draw_batch(struct pm_app *a, struct pm_batch b);

/* 0xAARRGGBB with the brightest channel as alpha. */
static inline uint32_t glow_argb(vec3 c)
{
	return argb(c, fmaxf(c.x, fmaxf(c.y, c.z)));
}

/*
 * Additive layers end up with their brightness in alpha. What would add less
 * than this is not worth a read-modify-write of the frame buffer.
 */
#define PM_GLOW_REF	5
#define PM_GLOW_TEST	.alpha_func = NV_CMP_GREATER, .alpha_ref = PM_GLOW_REF

/*
 * White with alpha = base - depth * (1 - cos)^3 for n points (x, z) of the plane
 * y = 0 seen from eye: polished stone turns into a mirror at grazing angles.
 */
void pm_floor_alpha(uint32_t *out, const float *xz, uint32_t n, vec3 eye, float base, float depth);
/* The same, staged in the stream and copied to dst, which holds two frames. Returns the offset. */
uint32_t pm_copy_floor_alpha(struct pm_app *a, cel_buffer *dst, const float *xz, uint32_t n, vec3 eye,
			     float base, float depth);
#define PM_FLOOR_ALPHA_SIZE(n)	(2 * (((n) * 4 + 31) & ~31u))

/* Combiners shared by the scenes. */
extern const cel_rc_desc pm_rc_lit2x_fog;	/* tex0 * primary * 2 + secondary, fog */
extern const cel_rc_desc pm_rc_lit2x;		/* the same without fog */
extern const cel_rc_desc pm_rc_metal;		/* tex0 * (const0 + primary) + secondary, fog */
extern const cel_rc_desc pm_rc_add_fog;		/* tex0 * primary, fades to black */

/* Cost model of the GeForce2 MX400 in docs/hw-benchmarks-nv11.md, see app.c. */
enum pm_limit { PM_MEMORY, PM_FILL, PM_TNL, PM_AGP, PM_NUM_LIMITS };
extern const char *const pm_limit_name[PM_NUM_LIMITS];

struct pm_estimate {
	double pixels, bytes, fps, bus_share;	/* share of the bus at 60 fps */
	enum pm_limit limit;			/* where most of the time goes */
	uint32_t tris, verts, draws;
	double push, agp;			/* bytes */
};
/* Milliseconds of one pass. */
double pm_pass_ms(const struct pm_app *a, const struct pm_pass_stat *p, enum pm_limit *limit);
struct pm_estimate pm_estimate(const struct pm_app *a);

/* =============================================================== scenes */

struct pm_scene {
	const char *title, *file, *tech;
	const char *tech16;		/* at 16 bpp, NULL: the same */
	float hero_time;
	void *(*init)(struct pm_app *a);
	void (*frame)(struct pm_app *a, void *priv);
};

extern const struct pm_scene pm_scene_water, pm_scene_dot3, pm_scene_chrome, pm_scene_portal;

/* "640x480x32 Z24S8" */
void pm_mode_name(const struct pm_app *a, char *out, size_t size);
void pm_hud_init(struct pm_app *a);
void pm_hud(struct pm_app *a, const struct pm_scene *s, uint32_t index, uint32_t frame,
	    uint32_t frames, double measured_fps);

#endif
