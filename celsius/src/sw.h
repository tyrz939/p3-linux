/* SPDX-License-Identifier: MIT */
/*
 * Software NV11: a pushbuffer interpreter over simulated VRAM and AGP memory.
 *
 *   sw_gpu.c     PFIFO, method dispatch, 2D engines, vertex fetch and assembly
 *   sw_tnl.c     vertex transform, lighting, texgen, fog
 *   sw_raster.c  clipping, rasterisation, texturing, combiners, ROP
 *   backend_sw.c wraps it all as a libcelsius backend
 *
 * The interpreter knows nothing about the encoder. All it sees are dwords,
 * registers and memory, as the real chip does.
 */
#ifndef CELSIUS_SW_H
#define CELSIUS_SW_H

#include "internal.h"

struct sw_mem {
	uint8_t *p;
	uint32_t size;
};

/* Interpolated vertex outputs, all divided by w before setup. */
enum sw_attr {
	SW_COL = 0,		/* r, g, b, a in 0..255 */
	SW_SEC = 4,		/* r, g, b */
	SW_FOG = 7,
	SW_TEX0 = 8,		/* s, t, r, q */
	SW_TEX1 = 12,
	SW_ONE = 16,		/* becomes 1/w */
	SW_NUM_ATTRS = 17,
};

struct sw_vertex {
	/* x, y, z scaled to pixels and depth units but not yet divided by w. */
	float clip[4];
	float attr[SW_NUM_ATTRS];
};

/* ------------------------------------------------------------------ T&L */

struct sw_light {
	uint32_t type;
	float ambient[3], diffuse[3], specular[3], range;
	float half[3], dir[3];
	float spot_k[3], spot_dir[4];
	float pos[3], att[3];
};

struct sw_tnl {
	float mv[2][16], normal[2][12], proj[16];
	float tex_matrix[2][16], tex_plane[2][4][4];
	uint32_t texgen[2][4];
	bool tex_on[2], tex_matrix_on[2], any_texgen;
	bool weighting, eye_w_from_mv0;
	bool lighting, normalize, local_viewer, need_eye_normal;
	bool secondary_on, vertex_specular, separate_specular;
	uint32_t color_material;
	float eye[3];
	float ambient[3], material[4], shininess[6];
	uint32_t num_lights;
	struct sw_light light[8];
	bool fog;
	uint32_t fog_coord;
	float fog_k[3], fog_plane[4];
};

/* Vertex attributes as fetched: index = cel_attr. */
struct sw_input {
	float v[CEL_NUM_ATTRS][4];
};

void sw_tnl_begin(struct sw_tnl *t, const uint32_t *reg, bool eye_w_from_mv0);
void sw_tnl_run(const struct sw_tnl *t, const struct sw_input *in, struct sw_vertex *out);

/* --------------------------------------------------------------- raster */

#define SW_SPAN 64	/* pixels processed at a time */

struct sw_texture {
	bool on, cube, rect;
	bool direct;			/* swizzled 32-bit texels */
	bool simple;			/* fit for sample_bilinear() */
	uint32_t opaque;		/* alpha bits to force on */
	uint32_t format;		/* NV10TCL_TX_FMT_* */
	uint32_t levels, w, h;
	uint32_t wrap_s, wrap_t, min, mag;
	uint32_t pitch;
	const uint8_t *base;
	uint32_t face_size;
	uint32_t level_offset[12];
	/* Morton offsets by x and by y for each level. */
	const uint32_t *swz_x[12], *swz_y[12];
	struct {
		const uint8_t *block;
		uint32_t argb[16];
	} dxt[64];
};

struct sw_raster {
	/* Surfaces and the visible rectangle, x1/y1 exclusive. */
	uint8_t *color, *zeta;
	uint32_t color_pitch, zeta_pitch;
	bool is_565, is_x8;
	int x0, y0, x1, y1;

	float translate[3], z_near, z_far;
	bool cull_cw, cull_ccw;
	bool flat, offset_on;
	float offset_factor, offset_units;

	struct sw_texture tex[2];
	uint32_t rc_in[2][2], rc_out[2][2];	/* [stage][0 rgb, 1 alpha] */
	uint32_t rc_final[2], rc_stages;
	uint32_t rc_used, rc_written;		/* bit per register */
	uint32_t attrs;				/* bit per sw_attr that is read */
	bool fog_on;
	uint32_t fog_mode;

	bool alpha_test, depth_test, depth_write, stencil_on, blend;
	uint32_t alpha_func, alpha_ref, depth_func;
	uint32_t stencil_func, stencil_ref, stencil_rmask, stencil_wmask;
	uint32_t stencil_fail, stencil_zfail, stencil_zpass;
	uint32_t blend_src, blend_dst, blend_eq, blend_color;
	uint32_t color_mask;

	uint64_t fragments, pixels;
	const uint32_t *(*swizzle)(void *priv, uint32_t lw, uint32_t lh, bool y);
	void *swizzle_priv;

	/* Combiner register file: [register][r, g, b, a][pixel], 255 = 1.0. */
	int16_t reg[16][4][SW_SPAN] __attribute__((aligned(32)));
};

/* Returns NULL, or what is wrong with the state. */
const char *sw_raster_begin(struct sw_raster *r, const uint32_t *reg,
			    const struct sw_mem *vram, const struct sw_mem *agp);
/* flat supplies the colours when flat shading. */
void sw_raster_triangle(struct sw_raster *r, const struct sw_vertex *a, const struct sw_vertex *b,
			const struct sw_vertex *c, const struct sw_vertex *flat);
void sw_raster_line(struct sw_raster *r, const struct sw_vertex *a, const struct sw_vertex *b,
		    float width);
void sw_raster_point(struct sw_raster *r, const struct sw_vertex *a, float size);

/* ------------------------------------------------------------------ GPU */

struct sw_array {
	const uint8_t *base;
	uint32_t type, fields, stride;
	uint32_t max_index;	/* last vertex inside memory */
};

struct sw_gpu {
	struct sw_mem vram, agp;
	bool eye_w_from_mv0;
	uint32_t object[8];		/* handle bound to each subchannel */
	uint32_t reg[0x2000 / 4];	/* 3D methods */
	uint32_t surf2d[0x400 / 4], gdi[0x600 / 4], blit[0x400 / 4];
	uint32_t m2mf[0x400 / 4], pattern[0x400 / 4], rop;
	uint32_t reference;		/* REF_CNT */
	char fault[128];		/* first error; the GPU is dead once set */

	struct sw_tnl tnl;
	struct sw_raster raster;
	struct sw_array array[CEL_NUM_ATTRS];
	struct sw_input current;	/* latched attribute values */
	uint32_t prim;			/* 0 outside BEGIN/END */
	uint32_t num_verts;		/* since BEGIN */
	struct sw_vertex vert[4];	/* pending vertices of the primitive */
	struct {
		uint32_t index;		/* + 1; 0 = empty */
		struct sw_vertex v;
	} cache[32];
	uint32_t *swizzle[12][12][2];
};

void sw_gpu_init(struct sw_gpu *g, struct sw_mem vram, struct sw_mem agp);
void sw_gpu_fini(struct sw_gpu *g);
/*
 * Execute the pushbuffer at `push` from byte offset get to put, following
 * jumps. Returns the final GET, short of put after a fault.
 */
uint32_t sw_gpu_run(struct sw_gpu *g, const struct sw_mem *push, uint32_t get, uint32_t put);

#endif /* CELSIUS_SW_H */
