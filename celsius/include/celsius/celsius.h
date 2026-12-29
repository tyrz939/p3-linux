/* SPDX-License-Identifier: MIT */
/*
 * libcelsius - a small, explicit graphics API for the GeForce2 MX (NV11).
 *
 * The library encodes class 0x0096 "Celsius" pushbuffers and nothing else: no
 * hidden passes, no shader compiler, no state tracker between you and the
 * method stream. The same dwords run on three backends:
 *
 *   CEL_BACKEND_SW       reference interpreter + rasterizer (any host)
 *   CEL_BACKEND_NV11DRM  our nv11drm.ko: user-mapped ring + doorbell
 *   CEL_BACKEND_NOUVEAU  mainline nouveau's legacy pushbuf ioctl
 *
 * Conventions
 *   - Functions returning int give 0 on success or a negative errno.
 *   - Colours are 0xAARRGGBB. Zero-initialised descriptors are always valid.
 *   - Matrices are row major and act on column vectors: v' = M * v.
 *   - Clip space is OpenGL's (-w <= x, y, z <= w), y up, origin of render
 *     targets and textures at the top left.
 *   - Objects referenced by a command buffer must outlive its fence.
 *   - A device and everything created from it belong to one thread.
 */
#ifndef CELSIUS_CELSIUS_H
#define CELSIUS_CELSIUS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "nv11_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cel_device cel_device;
typedef struct cel_buffer cel_buffer;
typedef struct cel_texture cel_texture;
typedef struct cel_target cel_target;
typedef struct cel_state cel_state;
typedef struct cel_cmdbuf cel_cmdbuf;
typedef struct cel_display cel_display;

/* ================================================================ device */

typedef enum cel_backend {
	CEL_BACKEND_AUTO = 0,	/* nv11drm, then nouveau on NV11/NV15, then SW */
	CEL_BACKEND_SW,
	CEL_BACKEND_NV11DRM,
	CEL_BACKEND_NOUVEAU,
} cel_backend;

typedef struct cel_device_desc {
	cel_backend backend;
	const char *drm_path;	/* NULL: probe /dev/dri/card0..7 */
	uint32_t push_size;	/* pushbuffer ring in bytes, at least 32 KiB; 0 = 1 MiB */
	uint32_t sw_vram_size;	/* SW only, 0 = 32 MiB */
	uint32_t sw_agp_size;	/* SW only, 0 = 32 MiB */
	/* Run cel_validate_pushbuf() on every submit and reject bad streams. */
	bool validate;
	/*
	 * SW only. NV11 takes the w of a weighted eye-space position from
	 * modelview 0 alone (measured, see docs/hw-benchmarks-nv11.md). On, the
	 * SW backend does the same. Off (default), it blends all four components,
	 * which only extruding shadow volumes with a w = 0 row in modelview 1
	 * needs. cel_mat4_shadow_extrude() makes a matrix that works either way.
	 */
	bool sw_eye_w_from_mv0;
} cel_device_desc;

typedef struct cel_device_info {
	cel_backend backend;
	uint32_t chipset;	/* 0x11, 0x15; 0 for SW */
	uint32_t vram_size;
	uint32_t vram_split;	/* first byte of the depth/stencil bank */
	uint32_t agp_size;
} cel_device_info;

typedef struct cel_frame_stats {
	uint64_t triangles;	/* submitted, before clipping and culling */
	uint64_t fragments;	/* rasterised; SW backend only */
	uint64_t pixels;	/* those that passed depth/stencil/alpha */
	uint64_t pushbuf_bytes;
	uint32_t draw_calls;
	uint32_t submits;	/* cel_submit() and cel_flush() */
} cel_frame_stats;

/* desc may be NULL. $CEL_BACKEND (sw|nv11drm|nouveau) overrides AUTO. */
int cel_device_open(const cel_device_desc *desc, cel_device **out);
void cel_device_close(cel_device *dev);
void cel_device_get_info(const cel_device *dev, cel_device_info *info);
/* DRM file descriptor for mode setting, or -1 on SW. */
int cel_device_drm_fd(const cel_device *dev);
/* Text for the most recent failure on this device, "" if none. */
const char *cel_last_error(const cel_device *dev);

/*
 * Fences are never 0. Pass timeout_ns < 0 to wait forever. Returns -ETIME on
 * timeout and -EIO if the GPU (or the SW interpreter) rejected the stream.
 */
int cel_wait_fence(cel_device *dev, uint32_t fence, int64_t timeout_ns);
int cel_wait_idle(cel_device *dev);

void cel_get_stats(const cel_device *dev, cel_frame_stats *stats);
void cel_reset_stats(cel_device *dev);

/* =============================================================== buffers */

/*
 * NV11 keeps two pages open per memory bank pair, so colour and depth must
 * live in opposite halves of VRAM or every pixel pays a page miss. Render
 * targets and textures choose their half automatically; the validator rejects
 * streams that get it wrong.
 */
typedef enum cel_domain {
	CEL_BUF_VRAM_LOW = 0,	/* colour, textures, static vertices */
	CEL_BUF_VRAM_HIGH = 1,	/* depth/stencil */
	CEL_BUF_AGP = 2,	/* write-combined system memory: streaming data */
} cel_domain;

int cel_buffer_create(cel_device *dev, size_t size, cel_domain domain, cel_buffer **out);
void cel_buffer_destroy(cel_buffer *buf);
/*
 * CPU pointer, valid until the buffer is destroyed. Write-combined on real
 * hardware: write sequentially, never read back in a hot path.
 */
void *cel_buffer_map(cel_buffer *buf);
size_t cel_buffer_size(const cel_buffer *buf);
cel_domain cel_buffer_domain(const cel_buffer *buf);
/* DRM GEM handle for framebuffer creation, 0 on SW. */
uint32_t cel_buffer_gem_handle(const cel_buffer *buf);

/* ============================================================== textures */

typedef enum cel_tex_kind {
	CEL_TEX_2D = 0,		/* power of two, Morton order, mipmaps, 1D as Nx1 */
	CEL_TEX_RECT,		/* any even width, linear, texel coordinates, clamped */
	CEL_TEX_CUBE,		/* square power of two, faces +X -X +Y -Y +Z -Z */
} cel_tex_kind;

typedef enum cel_format {
	CEL_FMT_A8R8G8B8 = 0,
	CEL_FMT_X8R8G8B8,
	CEL_FMT_R5G6B5,
	CEL_FMT_A1R5G5B5,
	CEL_FMT_A4R4G4B4,
	CEL_FMT_L8,		/* rgb = value, a = 1 */
	CEL_FMT_I8,		/* rgb = a = value */
	CEL_FMT_DXT1,
	CEL_FMT_DXT3,
	CEL_FMT_DXT5,
	CEL_FMT_Z24S8,		/* depth << 8 | stencil */
	CEL_FMT_Z16,
	CEL_FMT_NONE,
} cel_format;

typedef struct cel_texture_desc {
	cel_tex_kind kind;
	cel_format format;
	uint32_t width, height;	/* height 0 = 1 */
	uint32_t levels;	/* 0 = 1 */
	bool agp;		/* place in AGP memory instead of VRAM */
} cel_texture_desc;

int cel_texture_create(cel_device *dev, const cel_texture_desc *desc, cel_texture **out);
void cel_texture_destroy(cel_texture *tex);
/*
 * Copy one linear image into a face and level. src holds texels in the
 * texture's own format (4x4 blocks for DXT); src_pitch is in bytes per row (of
 * blocks), 0 = tightly packed. The CPU does the Morton swizzle.
 *
 * If the texture has mipmaps that cel_texture_generate_mipmaps() could make, a
 * copy of level 0 stays in system memory until that is called or another level
 * of the same face is uploaded.
 */
int cel_texture_upload(cel_texture *tex, uint32_t face, uint32_t level,
		       const void *src, size_t src_pitch);
/* Box-filter level 0 of an A8R8G8B8, X8R8G8B8, L8 or I8 texture into the rest. */
int cel_texture_generate_mipmaps(cel_texture *tex);
void cel_texture_get_desc(const cel_texture *tex, cel_texture_desc *desc);
/* Render-to-texture without a copy: a RECT view of a colour buffer. */
int cel_texture_from_target(cel_target *target, cel_texture **out);

/* Morton offset, in texels, of (x, y) inside a power-of-two level. */
uint32_t cel_swizzle_offset(uint32_t x, uint32_t y, uint32_t width, uint32_t height);

/*
 * Cube map that returns its normalised texture coordinate packed as
 * rgb = v * 0.5 + 0.5, ready for an EXPAND_NORMAL combiner input.
 */
int cel_texture_create_normalization_cube(cel_device *dev, uint32_t size, cel_texture **out);
/*
 * Squared-distance maps for "1 - (x^2 + y^2) - z^2" point-light attenuation.
 * Coordinates come from cel_mat4_attenuation_xy()/_z(); the I8 texel holds the
 * squared distance and is saturated at the border.
 */
int cel_texture_create_attenuation_2d(cel_device *dev, uint32_t size, cel_texture **out);
int cel_texture_create_attenuation_1d(cel_device *dev, uint32_t size, cel_texture **out);
/* 1D ramp of `bands` flat steps from `floor` (0..1) to white, for cel shading. */
int cel_texture_create_ramp(cel_device *dev, uint32_t size, uint32_t bands, float floor,
			    cel_texture **out);

/* ======================================================== render targets */

typedef struct cel_target_desc {
	uint32_t width, height;
	cel_format color;	/* A8R8G8B8, X8R8G8B8 or R5G6B5 */
	/* Z24S8 (32-bit colour), Z16 (R5G6B5 colour) or CEL_FMT_NONE */
	cel_format depth;
} cel_target_desc;

int cel_target_create(cel_device *dev, const cel_target_desc *desc, cel_target **out);
void cel_target_destroy(cel_target *target);
void cel_target_get_desc(const cel_target *target, cel_target_desc *desc);
cel_buffer *cel_target_color_buffer(cel_target *target);
cel_buffer *cel_target_depth_buffer(cel_target *target);
uint32_t cel_target_color_pitch(const cel_target *target);
uint32_t cel_target_depth_pitch(const cel_target *target);

/* Slow, CPU-side reads. They wait for the device to go idle first. */
int cel_target_read_color(cel_target *target, uint32_t *argb);	/* width * height */
int cel_target_read_depth(cel_target *target, uint32_t *depth, uint8_t *stencil);

int cel_write_ppm(const char *path, uint32_t w, uint32_t h, const uint32_t *argb);
int cel_write_bmp(const char *path, uint32_t w, uint32_t h, const uint32_t *argb);
int cel_write_png(const char *path, uint32_t w, uint32_t h, const uint32_t *argb);
/* Format from the extension: .ppm, .bmp or .png. Alpha is dropped. */
int cel_target_screenshot(cel_target *target, const char *path);

/* =============================================================== display */

/*
 * Fullscreen output on the monitor for the kernel backends:
 *
 *	cel_display_open(dev, 640, 480, CEL_FMT_X8R8G8B8, &disp);
 *	while (running) {
 *		cel_set_target(cb, cel_display_backbuffer(disp));
 *		... draw, cel_submit(cb) ...
 *		cel_display_present(disp, true);
 *	}
 *	cel_display_close(disp);
 *
 * Frames are pipelined: the CPU records one while the GPU draws the one before and
 * the screen shows the one before that. What the CPU writes and the GPU reads, such
 * as streamed vertices, therefore needs a copy per frame in flight; before writing
 * to one again, wait for the fence of the cel_submit() that last used it.
 *
 * On nv11drm 640x480, 800x600 and 1024x768 at 60 Hz always exist; the monitor's
 * EDID may add more.
 */
typedef struct cel_display_info {
	uint32_t width, height;
	cel_format color;
	uint32_t refresh_mhz;	/* nominal, in 1/1000 Hz */
	bool monitor;		/* it answered over DDC; false: assumed to be there */
	uint64_t presents;
	uint32_t buffers;	/* 3, or 2 if memory was short: then without pipelining */
} cel_display_info;

/*
 * Set the mode. color is X8R8G8B8 or A8R8G8B8 (comes with a Z24S8 buffer) or
 * R5G6B5 (Z16). -ENOENT: no such mode; -EACCES: another program has the display.
 */
int cel_display_open(cel_device *dev, uint32_t width, uint32_t height, cel_format color,
		     cel_display **out);
/*
 * The target to draw the next frame to. It changes with every present; its
 * contents are those of some older frame, the depth buffer is the last frame's.
 * NULL once a flip did not complete: any buffer may be on the screen then.
 */
cel_target *cel_display_backbuffer(cel_display *display);
/*
 * End a frame: everything submitted so far belongs to it. First waits until the
 * frame before is finished and shows it: at the next vertical blank, or with vsync
 * off right away, in the middle of the picture. The new one stays queued until the
 * next call or cel_display_finish().
 *
 * After an error the back buffer is the same as before. The exception is -ETIME, or
 * any other error because a flip did not complete. That is final: there is no back
 * buffer any more, and all that is left is to close the display.
 */
int cel_display_present(cel_display *display, bool vsync);
/* Show the queued frame, for when the next one will take a while or never come. */
int cel_display_finish(cel_display *display);
void cel_display_get_info(const cel_display *display, cel_display_info *info);
/*
 * Bring back what was on the screen before. Does all of it and frees the display in
 * any case, then returns the first error.
 */
int cel_display_close(cel_display *display);

/* ==================================================== register combiners */

/*
 * An input is SOURCE | USAGE | MAPPING, for example
 *   CEL_RC_TEX0 | CEL_RC_EXPAND_NORMAL
 * Usage defaults to RGB in the RGB portion and to BLUE in the alpha portion.
 */
enum {
	CEL_RC_ZERO = NV10TCL_RC_SRC_ZERO,
	CEL_RC_CONST0 = NV10TCL_RC_SRC_CONSTANT_COLOR0,
	CEL_RC_CONST1 = NV10TCL_RC_SRC_CONSTANT_COLOR1,
	CEL_RC_FOG = NV10TCL_RC_SRC_FOG,
	CEL_RC_PRIMARY = NV10TCL_RC_SRC_PRIMARY_COLOR,
	CEL_RC_SECONDARY = NV10TCL_RC_SRC_SECONDARY_COLOR,
	CEL_RC_TEX0 = NV10TCL_RC_SRC_TEXTURE0,
	CEL_RC_TEX1 = NV10TCL_RC_SRC_TEXTURE1,
	CEL_RC_SPARE0 = NV10TCL_RC_SRC_SPARE0,
	CEL_RC_SPARE1 = NV10TCL_RC_SRC_SPARE1,
	/* Final combiner variables A..D only. */
	CEL_RC_SPARE0_PLUS_SECONDARY = NV10TCL_RC_SRC_SPARE0_PLUS_SECONDARY_COLOR,
	CEL_RC_E_TIMES_F = NV10TCL_RC_SRC_E_TIMES_F,

	CEL_RC_ALPHA = NV10TCL_RC_USAGE_ALPHA,

	CEL_RC_UNSIGNED = NV10TCL_RC_MAP_UNSIGNED_IDENTITY,
	CEL_RC_INVERT = NV10TCL_RC_MAP_UNSIGNED_INVERT,
	CEL_RC_EXPAND_NORMAL = NV10TCL_RC_MAP_EXPAND_NORMAL,
	CEL_RC_EXPAND_NEGATE = NV10TCL_RC_MAP_EXPAND_NEGATE,
	CEL_RC_HALF_BIAS_NORMAL = NV10TCL_RC_MAP_HALF_BIAS_NORMAL,
	CEL_RC_HALF_BIAS_NEGATE = NV10TCL_RC_MAP_HALF_BIAS_NEGATE,
	CEL_RC_SIGNED = NV10TCL_RC_MAP_SIGNED_IDENTITY,
	CEL_RC_SIGNED_NEGATE = NV10TCL_RC_MAP_SIGNED_NEGATE,

	CEL_RC_ONE = CEL_RC_ZERO | CEL_RC_INVERT,
	CEL_RC_MINUS_ONE = CEL_RC_ZERO | CEL_RC_EXPAND_NORMAL,
	CEL_RC_DISCARD = CEL_RC_ZERO,	/* as an output */
};

typedef enum cel_rc_scale {
	CEL_RC_SCALE_1 = 0,
	CEL_RC_SCALE_2,
	CEL_RC_SCALE_4,		/* cannot be combined with bias */
	CEL_RC_SCALE_HALF,	/* cannot be combined with bias */
} cel_rc_scale;

/*
 * Half of a general combiner:
 *   out_ab  = scale * (A op B + bias)
 *   out_cd  = scale * (C op D + bias)
 *   out_sum = scale * (AB + CD + bias), or AB / CD picked by SPARE0.a with mux
 * where op is a component-wise product or, in the RGB portion, a dot product.
 * Results saturate to [-1, 1]. out_sum is unavailable next to a dot product.
 */
typedef struct cel_rc_portion {
	uint8_t a, b, c, d;
	uint8_t out_ab, out_cd, out_sum;	/* writable register or CEL_RC_DISCARD */
	bool dot_ab, dot_cd;
	bool mux;			/* spare0.a >= 0.5 ? CD : AB */
	bool bias;			/* -0.5 before scaling */
	uint8_t scale;			/* cel_rc_scale */
} cel_rc_portion;

typedef struct cel_rc_stage {
	cel_rc_portion rgb, alpha;
} cel_rc_stage;

/*
 * Final combiner: rgb = A*B + (1-A)*C + D, alpha = G. A..G accept only the
 * UNSIGNED and INVERT mappings, and G only ALPHA or BLUE usage.
 */
typedef struct cel_rc_desc {
	uint32_t num_stages;		/* 1 or 2 */
	cel_rc_stage stage[2];
	uint8_t a, b, c, d, e, f, g;
	bool clamp_color_sum;
	uint32_t color0, color1;	/* default constant colours */
} cel_rc_desc;

/* rgb = primary + secondary, alpha = primary. */
extern const cel_rc_desc cel_rc_preset_color;
/* rgb = tex0 * primary + secondary. */
extern const cel_rc_desc cel_rc_preset_modulate;
extern const cel_rc_desc cel_rc_preset_replace;
/* rgb = tex0 * tex1 * primary * 2 + secondary: base map and lightmap. */
extern const cel_rc_desc cel_rc_preset_lightmap_2x;
/* TEX0 = normal map, TEX1 = normalisation cube of L. rgb = N.L * primary, a = N.L */
extern const cel_rc_desc cel_rc_preset_dot3_diffuse;
/* TEX0 = normal map, primary = packed L, TEX1 = albedo; CONST1 = ambient. */
extern const cel_rc_desc cel_rc_preset_dot3_diffuse_albedo;
/* TEX0 = normal map, TEX1 = normalisation cube of H. rgb = (N.H)^4 * primary */
extern const cel_rc_desc cel_rc_preset_dot3_specular;
/* TEX0/TEX1 = attenuation maps. f = 1 - tex0 - tex1; rgb = f * primary, a = f */
extern const cel_rc_desc cel_rc_preset_atten_2d1d;
/* TEX0 = reflection, TEX1 = refraction, primary.a = Fresnel; + secondary glint. */
extern const cel_rc_desc cel_rc_preset_water_fresnel;
/* TEX0 = ramp indexed by N.L, TEX1 = albedo; rgb = ramp * albedo * primary */
extern const cel_rc_desc cel_rc_preset_cel_ramp;

#define cel_rc_modulate			cel_rc_preset_modulate
#define cel_rc_dot3_diffuse		cel_rc_preset_dot3_diffuse
#define cel_rc_dot3_diffuse_albedo	cel_rc_preset_dot3_diffuse_albedo
#define cel_rc_dot3_specular		cel_rc_preset_dot3_specular
#define cel_rc_atten_2d1d		cel_rc_preset_atten_2d1d
#define cel_rc_water_fresnel		cel_rc_preset_water_fresnel
#define cel_rc_cel_ramp			cel_rc_preset_cel_ramp

/*
 * Route a combiner's result through the fog unit. Needs the final A and C
 * inputs, so it returns -EBUSY unless A is ONE and C is ZERO.
 */
int cel_rc_add_fog(cel_rc_desc *rc);

/* The twelve method words of a combiner setup, in register order from 0x0260. */
typedef struct cel_rc_words {
	uint32_t in_alpha[2], in_rgb[2], color[2], out_alpha[2], out_rgb[2], final[2];
} cel_rc_words;

/* Returns -EINVAL and points *why (optional) at a reason if unencodable. */
int cel_rc_encode(const cel_rc_desc *rc, cel_rc_words *out, const char **why);

/* ================================================== baked pipeline state */

#define CEL_DEPTH(func, write)	((uint32_t)(func) | ((write) ? 0x10000u : 0u))
typedef enum cel_depth_mode {
	CEL_DEPTH_OFF = 0,		/* no test, no write */
	CEL_DEPTH_LESS = 0x10201,
	CEL_DEPTH_LEQUAL = 0x10203,
	CEL_DEPTH_ALWAYS = 0x10207,
	CEL_DEPTH_LESS_NOWRITE = 0x00201,
	CEL_DEPTH_EQUAL_NOWRITE = 0x00202,
	CEL_DEPTH_LEQUAL_NOWRITE = 0x00203,
	CEL_DEPTH_GEQUAL_NOWRITE = 0x00206,
} cel_depth_mode;

/* Source factor << 16 | destination factor (NV_BLEND_*). */
#define CEL_BLEND(src, dst)	((uint32_t)(src) << 16 | (uint32_t)(dst))
#define CEL_BLEND_OFF		0u
#define CEL_BLEND_ADD		CEL_BLEND(NV_BLEND_ONE, NV_BLEND_ONE)
#define CEL_BLEND_ALPHA		CEL_BLEND(NV_BLEND_SRC_ALPHA, NV_BLEND_ONE_MINUS_SRC_ALPHA)
#define CEL_BLEND_ALPHA_ADD	CEL_BLEND(NV_BLEND_SRC_ALPHA, NV_BLEND_ONE)
#define CEL_BLEND_MODULATE	CEL_BLEND(NV_BLEND_DST_COLOR, NV_BLEND_ZERO)
#define CEL_BLEND_DST_ALPHA_ADD	CEL_BLEND(NV_BLEND_DST_ALPHA, NV_BLEND_ONE)

/* Front faces are counter-clockwise as seen on screen. */
typedef enum cel_cull_mode {
	CEL_CULL_NONE = 0,
	CEL_CULL_BACK,
	CEL_CULL_FRONT,
} cel_cull_mode;

typedef enum cel_filter {
	CEL_FILTER_DEFAULT = 0,		/* linear, trilinear if there are mipmaps */
	CEL_FILTER_NEAREST = NV10TCL_TX_FILTER_NEAREST,
	CEL_FILTER_LINEAR = NV10TCL_TX_FILTER_LINEAR,
	CEL_FILTER_NEAREST_MIP_NEAREST = NV10TCL_TX_FILTER_NEAREST_MIPMAP_NEAREST,
	CEL_FILTER_LINEAR_MIP_NEAREST = NV10TCL_TX_FILTER_LINEAR_MIPMAP_NEAREST,
	CEL_FILTER_NEAREST_MIP_LINEAR = NV10TCL_TX_FILTER_NEAREST_MIPMAP_LINEAR,
	CEL_FILTER_TRILINEAR = NV10TCL_TX_FILTER_LINEAR_MIPMAP_LINEAR,
} cel_filter;

typedef enum cel_wrap {
	CEL_WRAP_DEFAULT = 0,		/* repeat for 2D, clamp for RECT and cube */
	CEL_WRAP_REPEAT = NV10TCL_TX_ADDRESS_REPEAT,
	CEL_WRAP_MIRROR = NV10TCL_TX_ADDRESS_MIRRORED_REPEAT,
	CEL_WRAP_CLAMP = NV10TCL_TX_ADDRESS_CLAMP_TO_EDGE,
} cel_wrap;

typedef enum cel_texgen {
	CEL_TEXGEN_OFF = 0,
	CEL_TEXGEN_OBJECT_LINEAR = NV10TCL_TX_GEN_MODE_OBJECT_LINEAR,	/* s t r q */
	CEL_TEXGEN_EYE_LINEAR = NV10TCL_TX_GEN_MODE_EYE_LINEAR,		/* s t r q */
	CEL_TEXGEN_SPHERE_MAP = NV10TCL_TX_GEN_MODE_SPHERE_MAP,		/* s t */
	CEL_TEXGEN_REFLECTION_MAP = NV10TCL_TX_GEN_MODE_REFLECTION_MAP,	/* s t r */
	CEL_TEXGEN_NORMAL_MAP = NV10TCL_TX_GEN_MODE_NORMAL_MAP,		/* s t r */
} cel_texgen;

typedef struct cel_sampler {
	cel_filter min, mag;	/* mag: DEFAULT, NEAREST or LINEAR */
	cel_wrap wrap_s, wrap_t;
	cel_texgen texgen;
	/* Apply CEL_MAT_TEXn. Forced on by texgen, which needs it on Celsius. */
	bool matrix;
	/*
	 * NV11 looks cube maps up with (s, t, q) and never reads r. The library
	 * hides that: it copies r to q in the texture matrix, and loads a matrix
	 * that does only this if neither `matrix` nor `texgen` asks for one. Set
	 * cube_q if the vertices supply (s, t, any, r) themselves, which saves the
	 * transform; a cube map cannot have it together with `matrix` or `texgen`.
	 */
	bool cube_q;
} cel_sampler;

typedef struct cel_stencil {
	bool enable;
	uint32_t func;			/* NV_CMP_*, 0 = ALWAYS */
	uint8_t ref;
	uint8_t read_mask, write_mask;
	uint32_t fail, zfail, zpass;	/* NV_STENCIL_*; 0 is ZERO, not KEEP */
} cel_stencil;

enum {	/* cel_state_desc.color_material */
	CEL_CM_EMISSION = NV10TCL_COLOR_MATERIAL_EMISSION,
	CEL_CM_AMBIENT = NV10TCL_COLOR_MATERIAL_AMBIENT,
	CEL_CM_DIFFUSE = NV10TCL_COLOR_MATERIAL_DIFFUSE,
	CEL_CM_SPECULAR = NV10TCL_COLOR_MATERIAL_SPECULAR,
};

enum {	/* cel_state_desc.color_write_disable */
	CEL_NO_RED = 1,
	CEL_NO_GREEN = 2,
	CEL_NO_BLUE = 4,
	CEL_NO_ALPHA = 8,
	CEL_NO_RGB = 7,
	CEL_NO_COLOR = 15,
};

typedef struct cel_state_desc {
	/* NULL = cel_rc_preset_color, or _modulate when tex[0] is set */
	const cel_rc_desc *combiner;
	uint32_t depth;			/* cel_depth_mode or CEL_DEPTH() */
	uint32_t blend;			/* CEL_BLEND_* or CEL_BLEND() */
	uint32_t blend_equation;	/* NV_BLEND_EQ_*, 0 = ADD */
	uint32_t blend_color;
	cel_cull_mode cull;
	uint32_t color_write_disable;	/* CEL_NO_* */

	cel_texture *tex[2];		/* NULL disables the unit */
	cel_sampler sampler[2];

	uint32_t alpha_func;		/* NV_CMP_*, 0 = test off */
	uint8_t alpha_ref;
	cel_stencil stencil;

	bool polygon_offset;
	float polygon_offset_factor, polygon_offset_units;

	bool lighting;
	bool normalize;			/* renormalise eye-space normals */
	bool local_viewer;
	/*
	 * Keep specular out of the primary colour: with lighting on it goes to
	 * the secondary colour, with lighting off vertices supply that directly.
	 */
	bool secondary_color;
	uint32_t color_material;	/* CEL_CM_*: vertex colour replaces material */
	bool flat_shade;
	bool dither;
} cel_state_desc;

/*
 * Compile everything above into method words. The result is immutable, may be
 * bound any number of times, and keeps no pointer to desc. NULL on failure,
 * see cel_last_error().
 */
cel_state *cel_state_bake(cel_device *dev, const cel_state_desc *desc);
void cel_state_free(cel_state *state);
const uint32_t *cel_state_words(const cel_state *state, size_t *num_dwords);

/* ================================================================= maths */

typedef struct cel_mat4 {
	float m[16];	/* m[row * 4 + column] */
} cel_mat4;

void cel_mat4_identity(cel_mat4 *out);
void cel_mat4_mul(cel_mat4 *out, const cel_mat4 *a, const cel_mat4 *b);	/* may alias */
void cel_mat4_translate(cel_mat4 *out, float x, float y, float z);
void cel_mat4_scale(cel_mat4 *out, float x, float y, float z);
void cel_mat4_rotate(cel_mat4 *out, float radians, float x, float y, float z);
void cel_mat4_look_at(cel_mat4 *out, const float eye[3], const float at[3], const float up[3]);
void cel_mat4_ortho(cel_mat4 *out, float l, float r, float b, float t, float n, float f);
/* far <= 0 selects an infinite far plane, as z-fail stencil shadows need. */
void cel_mat4_perspective(cel_mat4 *out, float fovy_radians, float aspect, float near, float far);
/* Inverse of an affine matrix. Returns false (and identity) if singular. */
bool cel_mat4_invert_affine(cel_mat4 *out, const cel_mat4 *in);
void cel_mat4_transform(float out[4], const cel_mat4 *m, const float v[4]);

/*
 * Stencil shadow volumes with zero CPU vertex work: draw every silhouette
 * vertex twice with weights 1 and 0, MV0 = V * M and MV1 = V * M * extrude.
 *
 * cel_mat4_shadow_extrude() moves a vertex away from the light by `distance`
 * times its light distance: P + distance * (P - L). Its last row is affine, so
 * the eye-space w stays 1. Use this one, with an infinite projection.
 *
 * cel_mat4_shadow_extrude_infinite() gives the point at infinity (P - L, 0).
 * It relies on the T&L unit blending w between the two modelviews, which NV11
 * does not do: the far end keeps w = 1 and ends up in front of what it should
 * reach behind. For the SW backend only.
 */
void cel_mat4_shadow_extrude(cel_mat4 *out, const float light_pos[3], float distance);
void cel_mat4_shadow_extrude_infinite(cel_mat4 *out, const float light_pos[3]);

/* Texture matrix P -> P - L: feed positions into a normalisation cube unit.
 * The result points from the surface to the light. */
void cel_mat4_light_vector(cel_mat4 *out, const float light_pos[3]);
/* Texture matrices for the attenuation maps, taking positions as input. */
void cel_mat4_attenuation_xy(cel_mat4 *out, const float light_pos[3], float radius);
void cel_mat4_attenuation_z(cel_mat4 *out, const float light_pos[3], float radius);

/* ======================================================= command buffers */

typedef enum cel_matrix_slot {
	CEL_MAT_MV0 = 0,	/* object to eye */
	CEL_MAT_MV1,		/* second bone, used when weighting is on */
	CEL_MAT_PROJ,		/* eye to clip */
	CEL_MAT_TEX0,
	CEL_MAT_TEX1,
} cel_matrix_slot;

typedef enum cel_light_type {
	CEL_LIGHT_DIRECTIONAL = NV10TCL_LIGHT_TYPE_DIRECTIONAL,
	CEL_LIGHT_POINT = NV10TCL_LIGHT_TYPE_POINT,
	CEL_LIGHT_SPOT = NV10TCL_LIGHT_TYPE_SPOT,
} cel_light_type;

typedef struct cel_light {
	cel_light_type type;
	float position[3];	/* eye space; point and spot */
	float direction[3];	/* eye space, the way the light shines; directional and spot */
	float ambient[3], diffuse[3], specular[3];
	/* intensity = 1 / (k0 + k1 d + k2 d^2); all zero means no attenuation */
	float attenuation[3];
	float range;		/* no effect beyond this distance; 0 = unlimited */
	float spot_cutoff;	/* half angle in radians, below pi/2 */
	/* Falloff curve from the axis (1) to the edge (0) of the cone; 0 = flat. */
	float spot_exponent;
} cel_light;

typedef struct cel_material {
	float ambient[3], diffuse[4], specular[3], emission[3];
	float shininess;
} cel_material;

typedef enum cel_fog_mode {
	CEL_FOG_LINEAR = 0,	/* start, end */
	CEL_FOG_EXP,		/* density */
	CEL_FOG_EXP2,		/* density */
} cel_fog_mode;

typedef enum cel_fog_source {
	CEL_FOG_RADIAL = 0,	/* true eye distance */
	CEL_FOG_PLANAR,		/* |eye z| */
	CEL_FOG_VERTEX,		/* CEL_ATTR_FOG */
} cel_fog_source;

typedef struct cel_fog {
	bool enable;
	cel_fog_mode mode;
	cel_fog_source source;
	float start, end, density;
	uint32_t color;
} cel_fog;

typedef enum cel_attr {	/* hardware array index */
	CEL_ATTR_POS = 0,
	CEL_ATTR_COLOR,
	CEL_ATTR_COLOR2,
	CEL_ATTR_TEX0,
	CEL_ATTR_TEX1,
	CEL_ATTR_NORMAL,
	CEL_ATTR_WEIGHT,
	CEL_ATTR_FOG,
	CEL_NUM_ATTRS,
} cel_attr;

#define CEL_VTX(type, n)	(NV10TCL_VTXFMT_TYPE_##type | (n) << NV10TCL_VTXFMT_FIELDS_SHIFT)
typedef enum cel_vtx_format {
	CEL_F32x1 = CEL_VTX(F32, 1),
	CEL_F32x2 = CEL_VTX(F32, 2),
	CEL_F32x3 = CEL_VTX(F32, 3),
	CEL_F32x4 = CEL_VTX(F32, 4),
	CEL_S16x2 = CEL_VTX(S16, 2),	/* integers; normals are divided by 32767 */
	CEL_S16x3 = CEL_VTX(S16, 3),
	CEL_S16x4 = CEL_VTX(S16, 4),
	CEL_ARGB8 = CEL_VTX(B8G8R8A8_UNORM, 4),	/* 0xAARRGGBB dword */
	CEL_RGBA8 = CEL_VTX(U8_UNORM, 4),	/* bytes R, G, B, A */
} cel_vtx_format;

typedef enum cel_prim {
	CEL_POINTS = NV10TCL_PRIM_POINTS,
	CEL_LINES = NV10TCL_PRIM_LINES,
	CEL_LINE_LOOP = NV10TCL_PRIM_LINE_LOOP,
	CEL_LINE_STRIP = NV10TCL_PRIM_LINE_STRIP,
	CEL_TRIS = NV10TCL_PRIM_TRIANGLES,
	CEL_TRI_STRIP = NV10TCL_PRIM_TRIANGLE_STRIP,
	CEL_TRI_FAN = NV10TCL_PRIM_TRIANGLE_FAN,
	CEL_QUADS = NV10TCL_PRIM_QUADS,
	CEL_QUAD_STRIP = NV10TCL_PRIM_QUAD_STRIP,
} cel_prim;

enum {	/* cel_clear */
	CEL_CLEAR_COLOR = 1,
	CEL_CLEAR_DEPTH = 2,
	CEL_CLEAR_STENCIL = 4,
	CEL_CLEAR_ALL = 7,
};

/*
 * Recording never fails half way: errors stick to the command buffer, later
 * calls become no-ops and cel_submit() reports the first one.
 */
int cel_cmdbuf_create(cel_device *dev, cel_cmdbuf **out);
void cel_cmdbuf_destroy(cel_cmdbuf *cb);
/* Drop everything recorded and return to default state. */
void cel_cmdbuf_reset(cel_cmdbuf *cb);
int cel_cmdbuf_error(const cel_cmdbuf *cb);
/* Raw encoded stream recorded so far. */
const uint32_t *cel_cmdbuf_words(const cel_cmdbuf *cb, size_t *num_dwords);
/*
 * Queue the stream and reset the command buffer. Returns its fence, or 0 on
 * error (see cel_last_error()). The fence costs a full GPU drain, so submit once
 * per frame and separate passes with cel_flush().
 */
uint32_t cel_submit(cel_cmdbuf *cb);
/*
 * Queue what was recorded so far without a fence and carry on: all state stays
 * as it is and is not sent again. The next cel_submit() or cel_wait_idle() covers
 * the flushed work; until then, everything it refers to has to stay alive.
 *
 * No other command buffer may be submitted before this one has been submitted or
 * reset; recording more after that ends in -EBUSY. Returns 0 or a negative errno,
 * which sticks to the command buffer like any other error.
 */
int cel_flush(cel_cmdbuf *cb);

/*
 * A new command buffer starts from: no target, no state bound, identity
 * matrices, white vertex colour, weighting, lights and fog off. Setting a
 * target also resets the viewport and scissor to cover it.
 */
void cel_set_target(cel_cmdbuf *cb, cel_target *target);
void cel_viewport(cel_cmdbuf *cb, int x, int y, int w, int h, float near, float far);
void cel_scissor(cel_cmdbuf *cb, int x, int y, int w, int h);
void cel_scissor_off(cel_cmdbuf *cb);
/*
 * Clears obey the scissor. Depth is 0..1. Clearing depth without stencil (or
 * the reverse) on Z24S8 reads the buffer back and is slower; clear both.
 */
void cel_clear(cel_cmdbuf *cb, uint32_t what, uint32_t argb, float depth, uint8_t stencil);

/* One memcpy of the baked words; state may be freed as soon as this returns. */
void cel_bind(cel_cmdbuf *cb, const cel_state *state);
/* Tweaks on top of the bound state, lasting until the next cel_bind(). */
void cel_set_stencil(cel_cmdbuf *cb, const cel_stencil *stencil);
void cel_set_cull(cel_cmdbuf *cb, cel_cull_mode cull);
void cel_set_combiner_colors(cel_cmdbuf *cb, uint32_t color0, uint32_t color1);

void cel_matrix(cel_cmdbuf *cb, cel_matrix_slot slot, const cel_mat4 *m);
/* Planes for OBJECT_LINEAR (object space) and EYE_LINEAR (eye space) texgen. */
void cel_texgen_planes(cel_cmdbuf *cb, uint32_t unit, const cel_mat4 *planes);
/*
 * eye = w * MV0 * P + (1 - w) * MV1 * P, w from CEL_ATTR_WEIGHT.
 *
 * Weighted and unweighted passes round differently. Keep every pass that
 * depth-tests against another one on the same setting.
 */
void cel_weighting(cel_cmdbuf *cb, bool enable);
/*
 * Light n is lights[n], on if bit n of mask is set. Celsius only accepts
 * contiguous lights, so they are packed into the lowest hardware slots.
 */
void cel_lights(cel_cmdbuf *cb, uint32_t mask, const cel_light *lights);
void cel_scene_ambient(cel_cmdbuf *cb, float r, float g, float b);
void cel_set_material(cel_cmdbuf *cb, const cel_material *material);
void cel_set_fog(cel_cmdbuf *cb, const cel_fog *fog);

/*
 * Point an attribute at a buffer. stride is a multiple of 4 below 256; all
 * arrays of one draw must share a memory type (VRAM or AGP). buf == NULL turns
 * the array off and the constant from cel_vertex_constant() applies.
 */
void cel_vbuf(cel_cmdbuf *cb, cel_attr attr, cel_buffer *buf, uint32_t offset,
	      uint32_t stride, cel_vtx_format format);
void cel_vbuf_none(cel_cmdbuf *cb);	/* all arrays off */
void cel_vertex_constant(cel_cmdbuf *cb, cel_attr attr, float x, float y, float z, float w);

/* Vertex numbers must stay below 65536. */
void cel_draw_arrays(cel_cmdbuf *cb, cel_prim prim, uint32_t first, uint32_t count);
void cel_draw_idx16(cel_cmdbuf *cb, cel_prim prim, const uint16_t *indices, uint32_t count);

/* Inline vertices, for debugging and one-off quads. */
void cel_imm_begin(cel_cmdbuf *cb, cel_prim prim);
void cel_imm_color(cel_cmdbuf *cb, uint32_t argb);
void cel_imm_normal(cel_cmdbuf *cb, float x, float y, float z);
void cel_imm_texcoord(cel_cmdbuf *cb, uint32_t unit, float s, float t, float r, float q);
void cel_imm_vertex(cel_cmdbuf *cb, float x, float y, float z);	/* emits */
void cel_imm_end(cel_cmdbuf *cb);

/* 2D engine. Rectangles must lie inside their surfaces. */
void cel_fill_rect(cel_cmdbuf *cb, cel_target *target, int x, int y, int w, int h,
		   uint32_t argb);
void cel_blit(cel_cmdbuf *cb, cel_target *dst, int dx, int dy,
	      cel_target *src, int sx, int sy, int w, int h);
/* Copy `lines` rows of `line_bytes` between any two buffers with M2MF. */
void cel_copy(cel_cmdbuf *cb, cel_buffer *dst, uint32_t dst_offset, uint32_t dst_pitch,
	      cel_buffer *src, uint32_t src_offset, uint32_t src_pitch,
	      uint32_t line_bytes, uint32_t lines);

/* ============================================= validator and disassembler */

typedef enum cel_issue_code {
	CEL_ISSUE_NONE = 0,
	CEL_ISSUE_MALFORMED,		/* bad header, truncated packet, alignment */
	CEL_ISSUE_UNKNOWN_METHOD,
	CEL_ISSUE_BAD_VALUE,		/* the GPU would raise DATA_ERROR */
	CEL_ISSUE_RT_NO_NOPS,		/* render target switch without 6 NOPs */
	CEL_ISSUE_BANK_SPLIT,		/* colour high or depth low */
	CEL_ISSUE_OUT_OF_RANGE,		/* address outside VRAM */
	CEL_ISSUE_ALIGNMENT,
	CEL_ISSUE_STRIDE,
	CEL_ISSUE_INDEX_RANGE,		/* vertex number above 65535 */
	CEL_ISSUE_BEGIN_END,
	CEL_ISSUE_LIGHT_GAP,		/* enabled lights are not contiguous */
	CEL_ISSUE_TEXGEN_NO_MATRIX,	/* texgen without texture matrix */
	CEL_ISSUE_COMBINER,
	CEL_ISSUE_CUBE_Q,		/* cube map unit whose q is constant */
	CEL_ISSUE_WEIGHTED_W,		/* warning: MV1 changes w, see above */
} cel_issue_code;

typedef struct cel_issue {
	cel_issue_code code;
	bool warning;
	uint32_t dword;			/* index of the offending dword */
	char text[116];
} cel_issue;

#define CEL_MAX_ISSUES 16
typedef struct cel_validation {
	uint32_t errors, warnings;
	cel_issue issue[CEL_MAX_ISSUES];	/* the first ones found */
	uint32_t num_issues;
} cel_validation;

/*
 * Check a stream against the hardware's rules. State the stream has not set
 * yet is assumed good. dev supplies the memory layout; NULL skips range and
 * bank checks. Returns true if there are no errors. out may be NULL.
 */
bool cel_validate_pushbuf(const cel_device *dev, const uint32_t *words, size_t num_dwords,
			  cel_validation *out);
/*
 * What the last cel_submit() or cel_flush() of cb found, warnings included; it knows
 * what the flushes before it set. NULL without cel_device_desc.validate.
 */
const cel_validation *cel_cmdbuf_validation(const cel_cmdbuf *cb);
/* Name of a method ("RC_IN_RGB[1]"), written to buf. False if unknown. */
bool cel_method_name(uint32_t subchannel, uint32_t method, char *buf, size_t size);
void cel_dump_pushbuf(FILE *out, const uint32_t *words, size_t num_dwords);

#ifdef __cplusplus
}
#endif

#endif /* CELSIUS_CELSIUS_H */
