/* SPDX-License-Identifier: MIT */
/*
 * NV11 (GeForce2 MX) command-stream constants.
 *
 *   PFIFO  channel DMA           class 0x006c / 0x006e
 *   3D     Celsius               class 0x0096 (NV15TCL, used by NV11 and NV15)
 *   2D     M2MF, GDI, BLIT       classes 0x0039, 0x004a, 0x009f
 *          SURF2D, ROP, PATTERN  classes 0x0062, 0x0043, 0x0044
 *
 * Method offsets and bitfields follow envytools' rnndb (graph/nv10_3d.xml,
 * graph/nv01_2d.xml) and the value constraints its hwtest suite verified on
 * real silicon.
 */
#ifndef CELSIUS_NV11_REGS_H
#define CELSIUS_NV11_REGS_H

/* ======================================================================
 * PFIFO pushbuffer packets
 * ====================================================================== */

#define NV06C_PUT				0x00000040
#define NV06C_GET				0x00000044
#define NV06E_REFERENCE				0x00000048

/* Host methods, valid on every subchannel. */
#define NV06C_SET_OBJECT			0x0000
#define NV06E_SET_REFERENCE			0x0050

#define NV06C_COUNT_MAX				2047u

/* "count" data dwords follow; the method advances by 4 for each of them. */
#define NV06C_METHOD_INC(subc, mthd, count) \
	(((unsigned)(count) << 18) | ((unsigned)(subc) << 13) | (unsigned)(mthd))
/* As above, but every data dword goes to the same method. */
#define NV06C_METHOD_NONINC(subc, mthd, count) \
	(0x40000000u | NV06C_METHOD_INC(subc, mthd, count))
/* Continue fetching at a byte offset inside the pushbuffer DMA object. */
#define NV06C_JUMP(offset)			(0x20000000u | (unsigned)(offset))

#define NV06C_IS_JUMP(dw)			(((dw) & 0xe0000003u) == 0x20000000u)
#define NV06C_IS_METHOD(dw)			(((dw) & 0xa0030003u) == 0u)
#define NV06C_JUMP_OFFSET(dw)			((dw) & 0x1ffffffcu)
#define NV06C_METHOD_IS_NONINC(dw)		(((dw) >> 30) & 1u)
#define NV06C_METHOD_COUNT(dw)			(((dw) >> 18) & 0x7ffu)
#define NV06C_METHOD_SUBC(dw)			(((dw) >> 13) & 7u)
#define NV06C_METHOD_ADDR(dw)			((dw) & 0x1ffcu)

/* Subchannel assignment used by libcelsius. */
#define SUBCH_3D				0
#define SUBCH_M2MF				1
#define SUBCH_GDI				2
#define SUBCH_BLIT				3
#define SUBCH_SURF2D				4
#define SUBCH_PATTERN				5	/* write mask for masked clears */

/* Object classes. */
#define NV03_ROP_CLASS				0x0043
#define NV04_PATTERN_CLASS			0x0044
#define NV04_GDI_CLASS				0x004a
#define NV03_M2MF_CLASS				0x0039
#define NV10_SURF2D_CLASS			0x0062
#define NV15_BLIT_CLASS				0x009f
#define NV15_CELSIUS_CLASS			0x0096

/* ======================================================================
 * Celsius 0x0096
 * ====================================================================== */

#define NV10TCL_NOP				0x0100
#define NV15TCL_FLIP_SET_READ			0x0120
#define NV15TCL_FLIP_SET_WRITE			0x0124
#define NV15TCL_FLIP_MAX			0x0128
#define NV10TCL_DMA_NOTIFY			0x0180
#define NV10TCL_DMA_TEXTURE0			0x0184
#define NV10TCL_DMA_TEXTURE1			0x0188
#define NV10TCL_DMA_VTXBUF			0x018c
#define NV10TCL_DMA_STATE			0x0190
#define NV10TCL_DMA_COLOR			0x0194
#define NV10TCL_DMA_ZETA			0x0198

/* ------------------------------------------------------ render target */

/* RT_HORIZ/VERT is the scissor: pixels outside of it are discarded. */
#define NV10TCL_RT_HORIZ			0x0200	/* w << 16 | x */
#define NV10TCL_RT_VERT				0x0204	/* h << 16 | y */
#define NV10TCL_SCISSOR_HORIZ			NV10TCL_RT_HORIZ
#define NV10TCL_SCISSOR_VERT			NV10TCL_RT_VERT
#define NV10TCL_RT_FORMAT			0x0208
#define   NV10TCL_RT_FORMAT_TYPE_LINEAR		0x00000100
#define   NV10TCL_RT_FORMAT_TYPE_SWIZZLED	0x00000200
/* No depth format: R5G6B5 comes with Z16, the 32-bit formats with Z24S8. NV11
 * answers the 0x10 that nouveau sets for Z16 with DATA_ERROR. */
#define   NV10TCL_RT_FORMAT_COLOR_R5G6B5	0x00000003
#define   NV10TCL_RT_FORMAT_COLOR_X8R8G8B8	0x00000005
#define   NV10TCL_RT_FORMAT_COLOR_A8R8G8B8	0x00000008
#define   NV10TCL_RT_FORMAT_COLOR_B8		0x00000009
#define NV10TCL_RT_PITCH			0x020c	/* zeta << 16 | color */
#define NV10TCL_COLOR_OFFSET			0x0210
#define NV10TCL_ZETA_OFFSET			0x0214

/*
 * Window clip rectangles, biased by -2048 and inclusive on both ends. There
 * is no other viewport rectangle on Celsius; the viewport's scale lives in the
 * projection matrix and its offset in VIEWPORT_TRANSLATE.
 */
#define NV10TCL_VIEWPORT_CLIP_MODE		0x02b4
#define NV10TCL_VIEWPORT_CLIP_HORIZ(i)		(0x02c0 + 4 * (i))
#define NV10TCL_VIEWPORT_CLIP_VERT(i)		(0x02e0 + 4 * (i))
#define NV10TCL_VIEWPORT_CLIP(lo, hi) \
	((((unsigned)(hi) & 0xfffu) << 16 | ((unsigned)(lo) & 0xfffu)) ^ 0x08000800u)
#define NV10TCL_VIEWPORT_HORIZ			NV10TCL_VIEWPORT_CLIP_HORIZ(0)
#define NV10TCL_VIEWPORT_VERT			NV10TCL_VIEWPORT_CLIP_VERT(0)
#define NV10TCL_WINDOW_CLIP_HORIZ(i)		NV10TCL_VIEWPORT_CLIP_HORIZ(i)
#define NV10TCL_WINDOW_CLIP_VERT(i)		NV10TCL_VIEWPORT_CLIP_VERT(i)

/* ----------------------------------------------------------- textures */

#define NV10TCL_TX_OFFSET(i)			(0x0218 + 4 * (i))	/* 128-byte aligned */
#define NV10TCL_TX_FORMAT(i)			(0x0220 + 4 * (i))
#define   NV10TCL_TX_FORMAT_DMA0		0x00000001
#define   NV10TCL_TX_FORMAT_DMA1		0x00000002
#define   NV10TCL_TX_FORMAT_CUBE_MAP		0x00000004	/* direction is (s, t, q); r is ignored */
#define   NV10TCL_TX_FORMAT_ORIGIN_CORNER	0x00000050	/* D3D/GL texel origin */
#define   NV10TCL_TX_FORMAT_FORMAT_SHIFT	7
#define   NV10TCL_TX_FORMAT_FORMAT_MASK		0x00000f80
#define     NV10TCL_TX_FMT_L8			0x00
#define     NV10TCL_TX_FMT_I8			0x01
#define     NV10TCL_TX_FMT_A1R5G5B5		0x02
#define     NV10TCL_TX_FMT_A4R4G4B4		0x04
#define     NV10TCL_TX_FMT_R5G6B5		0x05
#define     NV10TCL_TX_FMT_A8R8G8B8		0x06
#define     NV10TCL_TX_FMT_X8R8G8B8		0x07
#define     NV10TCL_TX_FMT_INDEX8		0x0b
#define     NV10TCL_TX_FMT_DXT1			0x0c
#define     NV10TCL_TX_FMT_DXT3			0x0e
#define     NV10TCL_TX_FMT_DXT5			0x0f
#define     NV10TCL_TX_FMT_A1R5G5B5_RECT	0x10
#define     NV10TCL_TX_FMT_R5G6B5_RECT		0x11
#define     NV10TCL_TX_FMT_A8R8G8B8_RECT	0x12
#define     NV10TCL_TX_FMT_I8_RECT		0x13
#define   NV10TCL_TX_FORMAT_LEVELS_SHIFT	12	/* mip level count, 1..12 */
#define   NV10TCL_TX_FORMAT_LOG2_U_SHIFT	16
#define   NV10TCL_TX_FORMAT_LOG2_V_SHIFT	20
/* TX_ADDRESS: Celsius has no separate method, wrap modes are in TX_FORMAT. */
#define   NV10TCL_TX_ADDRESS_S_SHIFT		24
#define   NV10TCL_TX_ADDRESS_T_SHIFT		28
#define     NV10TCL_TX_ADDRESS_REPEAT		1
#define     NV10TCL_TX_ADDRESS_MIRRORED_REPEAT	2
#define     NV10TCL_TX_ADDRESS_CLAMP_TO_EDGE	3
#define     NV10TCL_TX_ADDRESS_CLAMP_TO_BORDER	4
#define     NV10TCL_TX_ADDRESS_CLAMP		5
#define NV10TCL_TX_ENABLE(i)			(0x0228 + 4 * (i))
#define   NV10TCL_TX_ENABLE_ENABLE		0x40000000
#define   NV10TCL_TX_ENABLE_ANISOTROPY_SHIFT	4
#define   NV10TCL_TX_ENABLE_LOD_MAX_SHIFT	14
#define   NV10TCL_TX_ENABLE_LOD_MIN_SHIFT	26
#define NV10TCL_TX_NPOT_PITCH(i)		(0x0230 + 4 * (i))	/* pitch << 16 */
#define NV10TCL_TX_NPOT_SIZE(i)			(0x0240 + 4 * (i))	/* w << 16 | h */
#define NV10TCL_TX_FILTER(i)			(0x0248 + 4 * (i))
#define   NV10TCL_TX_FILTER_LOD_BIAS_SHIFT	8
#define   NV10TCL_TX_FILTER_MIN_SHIFT		24
#define     NV10TCL_TX_FILTER_NEAREST		1
#define     NV10TCL_TX_FILTER_LINEAR		2
#define     NV10TCL_TX_FILTER_NEAREST_MIPMAP_NEAREST	3
#define     NV10TCL_TX_FILTER_LINEAR_MIPMAP_NEAREST	4
#define     NV10TCL_TX_FILTER_NEAREST_MIPMAP_LINEAR	5
#define     NV10TCL_TX_FILTER_LINEAR_MIPMAP_LINEAR	6
#define   NV10TCL_TX_FILTER_MAG_SHIFT		28
#define NV10TCL_TX_PALETTE_OFFSET(i)		(0x0250 + 4 * (i))

/* Texture coordinate generation; component c: 0 = S, 1 = T, 2 = R, 3 = Q. */
#define NV10TCL_TX_GEN_MODE(i, c)		(0x03c0 + 0x10 * (i) + 4 * (c))
#define   NV10TCL_TX_GEN_MODE_FALSE		0x0000
#define   NV10TCL_TX_GEN_MODE_EYE_LINEAR	0x2400
#define   NV10TCL_TX_GEN_MODE_OBJECT_LINEAR	0x2401
#define   NV10TCL_TX_GEN_MODE_SPHERE_MAP	0x2402
#define   NV10TCL_TX_GEN_MODE_NORMAL_MAP	0x8511
#define   NV10TCL_TX_GEN_MODE_REFLECTION_MAP	0x8512
#define   NV10TCL_TX_GEN_MODE_EMBOSS_MAP	0x855f
#define NV10TCL_TX_MATRIX_ENABLE(i)		(0x03e0 + 4 * (i))
#define NV10TCL_TX_MATRIX(i)			(0x0540 + 0x40 * (i))	/* 16 floats */
#define NV10TCL_TX_GEN_COEFF(i, c)		(0x0600 + 0x40 * (i) + 0x10 * (c))

/* ------------------------------------------------- register combiners */

#define NV10TCL_RC_IN_ALPHA(i)			(0x0260 + 4 * (i))
#define NV10TCL_RC_IN_RGB(i)			(0x0268 + 4 * (i))
#define NV10TCL_RC_COLOR0			0x0270	/* ARGB */
#define NV10TCL_RC_COLOR1			0x0274
#define NV10TCL_RC_OUT_ALPHA(i)			(0x0278 + 4 * (i))
#define NV10TCL_RC_OUT_RGB(i)			(0x0280 + 4 * (i))
#define NV10TCL_RC_FINAL0			0x0288
#define NV10TCL_RC_FINAL1			0x028c

/* One input byte: source | usage | mapping. */
#define   NV10TCL_RC_SRC_ZERO			0x00
#define   NV10TCL_RC_SRC_CONSTANT_COLOR0	0x01
#define   NV10TCL_RC_SRC_CONSTANT_COLOR1	0x02
#define   NV10TCL_RC_SRC_FOG			0x03
#define   NV10TCL_RC_SRC_PRIMARY_COLOR		0x04
#define   NV10TCL_RC_SRC_SECONDARY_COLOR	0x05
#define   NV10TCL_RC_SRC_TEXTURE0		0x08
#define   NV10TCL_RC_SRC_TEXTURE1		0x09
#define   NV10TCL_RC_SRC_SPARE0			0x0c
#define   NV10TCL_RC_SRC_SPARE1			0x0d
#define   NV10TCL_RC_SRC_SPARE0_PLUS_SECONDARY_COLOR 0x0e	/* final A..D */
#define   NV10TCL_RC_SRC_E_TIMES_F		0x0f		/* final A..D */
#define   NV10TCL_RC_USAGE_RGB			0x00	/* RGB portion, final A..F */
#define   NV10TCL_RC_USAGE_BLUE			0x00	/* alpha portion, final G */
#define   NV10TCL_RC_USAGE_ALPHA		0x10
#define   NV10TCL_RC_MAP_UNSIGNED_IDENTITY	0x00	/* max(0, x) */
#define   NV10TCL_RC_MAP_UNSIGNED_INVERT	0x20	/* 1 - clamp(x, 0, 1) */
#define   NV10TCL_RC_MAP_EXPAND_NORMAL		0x40	/* 2 * max(0, x) - 1 */
#define   NV10TCL_RC_MAP_EXPAND_NEGATE		0x60	/* 1 - 2 * max(0, x) */
#define   NV10TCL_RC_MAP_HALF_BIAS_NORMAL	0x80	/* max(0, x) - 1/2 */
#define   NV10TCL_RC_MAP_HALF_BIAS_NEGATE	0xa0	/* 1/2 - max(0, x) */
#define   NV10TCL_RC_MAP_SIGNED_IDENTITY	0xc0	/* x */
#define   NV10TCL_RC_MAP_SIGNED_NEGATE		0xe0	/* -x */
#define   NV10TCL_RC_IN(a, b, c, d) \
	((unsigned)(a) << 24 | (unsigned)(b) << 16 | (unsigned)(c) << 8 | (unsigned)(d))

#define   NV10TCL_RC_OUT_CD_SHIFT		0
#define   NV10TCL_RC_OUT_AB_SHIFT		4
#define   NV10TCL_RC_OUT_SUM_SHIFT		8
#define   NV10TCL_RC_OUT_CD_DOT_PRODUCT		0x00001000	/* RGB only */
#define   NV10TCL_RC_OUT_AB_DOT_PRODUCT		0x00002000	/* RGB only */
#define   NV10TCL_RC_OUT_MUX_SUM		0x00004000	/* spare0.a >= .5 ? CD : AB */
#define   NV10TCL_RC_OUT_BIAS_NEGATIVE_ONE_HALF	0x00008000
#define   NV10TCL_RC_OUT_SCALE_SHIFT		16
#define     NV10TCL_RC_SCALE_NONE		0
#define     NV10TCL_RC_SCALE_BY_TWO		1
#define     NV10TCL_RC_SCALE_BY_FOUR		2
#define     NV10TCL_RC_SCALE_BY_ONE_HALF	3
/* RC_OUT_RGB(1) only: number of active general combiner stages. */
#define   NV10TCL_RC_OUT_RGB1_STAGES_SHIFT	28
#define   NV10TCL_RC_OUT_RGB1_STAGES(n)		(0x08000000u | (unsigned)(n) << 28)

/* FINAL0 packs A, B, C, D with RC_IN(); FINAL1 packs E, F, G. */
#define   NV10TCL_RC_FINAL1_COLOR_SUM_CLAMP	0x00000080

/* ----------------------------------------------- raster and ROP state */

#define NV10TCL_CONFIG				0x0290
#define   NV10TCL_CONFIG_DEFAULT		0x00100001
#define NV10TCL_ALPHA_FUNC_ENABLE		0x0300
#define NV10TCL_BLEND_FUNC_ENABLE		0x0304
#define NV10TCL_CULL_FACE_ENABLE		0x0308
#define NV10TCL_DEPTH_TEST_ENABLE		0x030c
#define NV10TCL_DITHER_ENABLE			0x0310
#define NV10TCL_LIGHTING_ENABLE			0x0314
#define NV10TCL_POINT_PARAMETERS_ENABLE		0x0318
#define NV10TCL_POINT_SMOOTH_ENABLE		0x031c
#define NV10TCL_LINE_SMOOTH_ENABLE		0x0320
#define NV10TCL_POLYGON_SMOOTH_ENABLE		0x0324
#define NV10TCL_VERTEX_WEIGHT_ENABLE		0x0328
#define NV10TCL_STENCIL_ENABLE			0x032c
#define NV10TCL_POLYGON_OFFSET_POINT_ENABLE	0x0330
#define NV10TCL_POLYGON_OFFSET_LINE_ENABLE	0x0334
#define NV10TCL_POLYGON_OFFSET_FILL_ENABLE	0x0338
#define NV10TCL_ALPHA_FUNC_FUNC			0x033c
#define NV10TCL_ALPHA_FUNC_REF			0x0340
#define NV10TCL_BLEND_FUNC_SRC			0x0344
#define NV10TCL_BLEND_FUNC_DST			0x0348
#define NV10TCL_BLEND_COLOR			0x034c
#define NV10TCL_BLEND_EQUATION			0x0350
#define NV10TCL_DEPTH_FUNC			0x0354
#define NV10TCL_COLOR_MASK			0x0358
#define   NV10TCL_COLOR_MASK_B			0x00000001
#define   NV10TCL_COLOR_MASK_G			0x00000100
#define   NV10TCL_COLOR_MASK_R			0x00010000
#define   NV10TCL_COLOR_MASK_A			0x01000000
#define NV10TCL_DEPTH_WRITE_ENABLE		0x035c
#define NV10TCL_STENCIL_MASK			0x0360
#define NV10TCL_STENCIL_FUNC_FUNC		0x0364
#define NV10TCL_STENCIL_FUNC_REF		0x0368
#define NV10TCL_STENCIL_FUNC_MASK		0x036c
#define NV10TCL_STENCIL_OP_FAIL			0x0370
#define NV10TCL_STENCIL_OP_ZFAIL		0x0374
#define NV10TCL_STENCIL_OP_ZPASS		0x0378
#define NV10TCL_SHADE_MODEL			0x037c
#define   NV10TCL_SHADE_MODEL_FLAT		0x1d00
#define   NV10TCL_SHADE_MODEL_SMOOTH		0x1d01
#define NV10TCL_LINE_WIDTH			0x0380	/* 1/8 pixel */
#define NV10TCL_POLYGON_OFFSET_FACTOR		0x0384
#define NV10TCL_POLYGON_OFFSET_UNITS		0x0388
#define NV10TCL_POLYGON_MODE_FRONT		0x038c
#define NV10TCL_POLYGON_MODE_BACK		0x0390
#define   NV10TCL_POLYGON_MODE_FILL		0x1b02
#define NV10TCL_DEPTH_RANGE_NEAR		0x0394
#define NV10TCL_DEPTH_RANGE_FAR			0x0398
#define NV10TCL_CULL_FACE			0x039c
#define   NV10TCL_CULL_FACE_FRONT		0x0404
#define   NV10TCL_CULL_FACE_BACK		0x0405
#define   NV10TCL_CULL_FACE_FRONT_AND_BACK	0x0408
#define NV10TCL_FRONT_FACE			0x03a0
#define   NV10TCL_FRONT_FACE_CW			0x0900
#define   NV10TCL_FRONT_FACE_CCW		0x0901
#define NV10TCL_POINT_SIZE			0x03ec	/* 1/8 pixel, < 0x200 */
#define NV10TCL_FLATSHADE_FIRST			0x03f4
#define NV10TCL_LOGIC_OP_ENABLE			0x0d40

/* Comparison functions: alpha, depth and stencil tests. */
#define NV_CMP_NEVER				0x0200
#define NV_CMP_LESS				0x0201
#define NV_CMP_EQUAL				0x0202
#define NV_CMP_LEQUAL				0x0203
#define NV_CMP_GREATER				0x0204
#define NV_CMP_NOTEQUAL				0x0205
#define NV_CMP_GEQUAL				0x0206
#define NV_CMP_ALWAYS				0x0207

#define NV_BLEND_ZERO				0x0000
#define NV_BLEND_ONE				0x0001
#define NV_BLEND_SRC_COLOR			0x0300
#define NV_BLEND_ONE_MINUS_SRC_COLOR		0x0301
#define NV_BLEND_SRC_ALPHA			0x0302
#define NV_BLEND_ONE_MINUS_SRC_ALPHA		0x0303
#define NV_BLEND_DST_ALPHA			0x0304
#define NV_BLEND_ONE_MINUS_DST_ALPHA		0x0305
#define NV_BLEND_DST_COLOR			0x0306
#define NV_BLEND_ONE_MINUS_DST_COLOR		0x0307
#define NV_BLEND_SRC_ALPHA_SATURATE		0x0308
#define NV_BLEND_CONSTANT_COLOR			0x8001
#define NV_BLEND_ONE_MINUS_CONSTANT_COLOR	0x8002
#define NV_BLEND_CONSTANT_ALPHA			0x8003
#define NV_BLEND_ONE_MINUS_CONSTANT_ALPHA	0x8004

#define NV_BLEND_EQ_ADD				0x8006
#define NV_BLEND_EQ_MIN				0x8007
#define NV_BLEND_EQ_MAX				0x8008
#define NV_BLEND_EQ_SUBTRACT			0x800a
#define NV_BLEND_EQ_REVERSE_SUBTRACT		0x800b

#define NV_STENCIL_ZERO				0x0000
#define NV_STENCIL_INVERT			0x150a
#define NV_STENCIL_KEEP				0x1e00
#define NV_STENCIL_REPLACE			0x1e01
#define NV_STENCIL_INCR				0x1e02
#define NV_STENCIL_DECR				0x1e03
#define NV_STENCIL_INCR_WRAP			0x8507
#define NV_STENCIL_DECR_WRAP			0x8508

/* --------------------------------------------- transform and lighting */

#define NV10TCL_LIGHT_MODEL			0x0294
#define   NV10TCL_LIGHT_MODEL_VERTEX_SPECULAR	0x00000001
#define   NV10TCL_LIGHT_MODEL_SEPARATE_SPECULAR	0x00000002
#define   NV10TCL_LIGHT_MODEL_LOCAL_VIEWER	0x00010000
#define NV10TCL_COLOR_MATERIAL			0x0298
#define   NV10TCL_COLOR_MATERIAL_EMISSION	0x00000001
#define   NV10TCL_COLOR_MATERIAL_AMBIENT	0x00000002
#define   NV10TCL_COLOR_MATERIAL_DIFFUSE	0x00000004
#define   NV10TCL_COLOR_MATERIAL_SPECULAR	0x00000008
#define NV10TCL_FOG_MODE			0x029c
#define   NV10TCL_FOG_MODE_LINEAR		0x2601
#define   NV10TCL_FOG_MODE_EXP			0x0800
#define   NV10TCL_FOG_MODE_EXP2			0x0801
#define   NV10TCL_FOG_MODE_EXP_ABS		0x0802
#define   NV10TCL_FOG_MODE_EXP2_ABS		0x0803
#define NV10TCL_FOG_COORD			0x02a0
#define   NV10TCL_FOG_COORD_FOG			0
#define   NV10TCL_FOG_COORD_DIST_RADIAL		1
#define   NV10TCL_FOG_COORD_DIST_ORTHOGONAL	2
#define   NV10TCL_FOG_COORD_DIST_ORTHOGONAL_ABS	3
#define NV10TCL_FOG_ENABLE			0x02a4
#define NV10TCL_FOG_COLOR			0x02a8	/* A << 24 | B << 16 | G << 8 | R */
#define NV10TCL_FOG_COEFF(i)			(0x0680 + 4 * (i))	/* k0 + k1 d + k2 d^2 */
#define NV10TCL_FOG_EQUATION(i)			NV10TCL_FOG_COEFF(i)
#define NV10TCL_FOG_PLANE(i)			(0x068c + 4 * (i))
#define NV10TCL_NORMALIZE_ENABLE		0x03a4
#define NV10TCL_MATERIAL_FACTOR_R		0x03a8
#define NV10TCL_MATERIAL_FACTOR_A		0x03b4
#define NV10TCL_SEPARATE_SPECULAR_ENABLE	0x03b8
#define NV10TCL_ENABLED_LIGHTS			0x03bc	/* 2 bits per light */
#define NV10TCL_LIGHT_ENABLE_MASK		NV10TCL_ENABLED_LIGHTS
#define   NV10TCL_LIGHT_TYPE_OFF		0
#define   NV10TCL_LIGHT_TYPE_DIRECTIONAL	1
#define   NV10TCL_LIGHT_TYPE_POINT		2
#define   NV10TCL_LIGHT_TYPE_SPOT		3
#define NV10TCL_VIEW_MATRIX_ENABLE		0x03e8
#define   NV10TCL_VIEW_MATRIX_ENABLE_TNL	6
#define NV10TCL_MODELVIEW_MATRIX(m)		(0x0400 + 0x40 * (m))	/* 16 floats, row major */
#define NV10TCL_INVERSE_MODELVIEW_MATRIX(m)	(0x0480 + 0x40 * (m))	/* 12 floats */
/*
 * Transforms object space when vertex weighting is off and *eye* space when
 * it is on, so it must hold S*P*MV0 in the first case and S*P in the second,
 * with S the viewport scale (there is no VIEWPORT_SCALE method).
 */
#define NV10TCL_PROJECTION_MATRIX		0x0500
#define NV10TCL_MATERIAL_SHININESS(i)		(0x06a0 + 4 * (i))	/* 6 floats */
#define NV10TCL_LIGHT_MODEL_AMBIENT		0x06c4
#define NV10TCL_VIEWPORT_TRANSLATE_X		0x06e8	/* x, y biased by -2048; z; w */
#define NV10TCL_POINT_PARAMETER(i)		(0x06f8 + 4 * (i))
#define NV10TCL_EYE_POSITION			0x0718

#define NV10TCL_LIGHT(i, field)			(0x0800 + 0x80 * (i) + (field))
#define   NV10TCL_LIGHT_AMBIENT			0x00
#define   NV10TCL_LIGHT_DIFFUSE			0x0c
#define   NV10TCL_LIGHT_SPECULAR		0x18
#define   NV10TCL_LIGHT_LOCAL_RANGE		0x24
#define   NV10TCL_LIGHT_HALF_VECTOR		0x28	/* directional */
#define   NV10TCL_LIGHT_DIRECTION		0x34	/* directional: towards the light */
#define   NV10TCL_LIGHT_SPOT_CUTOFF		0x40
#define   NV10TCL_LIGHT_SPOT_DIRECTION		0x4c	/* xyz, offset */
#define   NV10TCL_LIGHT_POSITION		0x5c
#define   NV10TCL_LIGHT_ATTENUATION		0x68	/* constant, linear, quadratic */

/* ------------------------------------------------------------ vertices */

#define NV10TCL_VERTEX_POS_3F_X			0x0c00	/* last component emits a vertex */
#define NV10TCL_VERTEX_POS_4F_X			0x0c18
#define NV10TCL_VERTEX_NOR_3F_X			0x0c30
#define NV10TCL_VERTEX_NOR_3I_XY		0x0c40
#define NV10TCL_VERTEX_COL_4F_R			0x0c50
#define NV10TCL_VERTEX_COL_3F_R			0x0c60
#define NV10TCL_VERTEX_COL_4UB			0x0c6c	/* A << 24 | B << 16 | G << 8 | R */
#define NV10TCL_VERTEX_COL2_3F_R		0x0c80
#define NV10TCL_VERTEX_COL2_3UB			0x0c8c
#define NV10TCL_VERTEX_TX0_2F_S			0x0c90
#define NV10TCL_VERTEX_TX0_2S			0x0c98
#define NV10TCL_VERTEX_TX0_4F_S			0x0ca0
#define NV10TCL_VERTEX_TX0_4S			0x0cb0
#define NV10TCL_VERTEX_TX1_2F_S			0x0cb8
#define NV10TCL_VERTEX_TX1_2S			0x0cc0
#define NV10TCL_VERTEX_TX1_4F_S			0x0cc8
#define NV10TCL_VERTEX_TX1_4S			0x0cd8
#define NV10TCL_VERTEX_FOG_1F			0x0ce0
#define NV10TCL_VERTEX_WGH_1F			0x0ce4
#define NV10TCL_EDGEFLAG_ENABLE			0x0cec

#define NV10TCL_VERTEX_ARRAY_VALIDATE		0x0cf0	/* write 0 after changing arrays */
#define NV10TCL_VERTEX_ARRAY_OFFSET(a)		(0x0d00 + 8 * (a))
#define NV10TCL_VERTEX_ARRAY_FORMAT(a)		(0x0d04 + 8 * (a))
#define NV10TCL_VERTEX_ARRAY_OFFSET_POS		NV10TCL_VERTEX_ARRAY_OFFSET(0)
#define NV10TCL_VERTEX_ARRAY_FORMAT_POS		NV10TCL_VERTEX_ARRAY_FORMAT(0)
#define NV10TCL_VERTEX_ARRAY_OFFSET_COL		NV10TCL_VERTEX_ARRAY_OFFSET(1)
#define NV10TCL_VERTEX_ARRAY_FORMAT_COL		NV10TCL_VERTEX_ARRAY_FORMAT(1)
#define NV10TCL_VERTEX_ARRAY_OFFSET_COL2	NV10TCL_VERTEX_ARRAY_OFFSET(2)
#define NV10TCL_VERTEX_ARRAY_FORMAT_COL2	NV10TCL_VERTEX_ARRAY_FORMAT(2)
#define NV10TCL_VERTEX_ARRAY_OFFSET_TX0		NV10TCL_VERTEX_ARRAY_OFFSET(3)
#define NV10TCL_VERTEX_ARRAY_FORMAT_TX0		NV10TCL_VERTEX_ARRAY_FORMAT(3)
#define NV10TCL_VERTEX_ARRAY_OFFSET_TX1		NV10TCL_VERTEX_ARRAY_OFFSET(4)
#define NV10TCL_VERTEX_ARRAY_FORMAT_TX1		NV10TCL_VERTEX_ARRAY_FORMAT(4)
#define NV10TCL_VERTEX_ARRAY_OFFSET_NOR		NV10TCL_VERTEX_ARRAY_OFFSET(5)
#define NV10TCL_VERTEX_ARRAY_FORMAT_NOR		NV10TCL_VERTEX_ARRAY_FORMAT(5)
#define NV10TCL_VERTEX_ARRAY_OFFSET_WGH		NV10TCL_VERTEX_ARRAY_OFFSET(6)
#define NV10TCL_VERTEX_ARRAY_FORMAT_WGH		NV10TCL_VERTEX_ARRAY_FORMAT(6)
#define NV10TCL_VERTEX_ARRAY_OFFSET_FOG		NV10TCL_VERTEX_ARRAY_OFFSET(7)
#define NV10TCL_VERTEX_ARRAY_FORMAT_FOG		NV10TCL_VERTEX_ARRAY_FORMAT(7)
#define   NV10TCL_VTXFMT_TYPE_B8G8R8A8_UNORM	0
#define   NV10TCL_VTXFMT_TYPE_S16		1
#define   NV10TCL_VTXFMT_TYPE_F32		2
#define   NV10TCL_VTXFMT_TYPE_U8_UNORM		4
#define   NV10TCL_VTXFMT_FIELDS_SHIFT		4
#define   NV10TCL_VTXFMT_STRIDE_SHIFT		8
#define   NV10TCL_VTXFMT_HOMOGENEOUS		0x01000000	/* 4-component position */
#define   NV10TCL_VTXFMT_DISABLED		NV10TCL_VTXFMT_TYPE_F32

/* Inline vertices. */
#define NV10TCL_VERTEX_BEGIN_END		0x0dfc
/* Two 16-bit indices per dword, first index in the low half. */
#define NV10TCL_VB_ELEMENT_U16			0x0e00
#define NV10TCL_VB_ELEMENT_U32			0x1100
#define NV10TCL_DRAW_ELEMENTS			NV10TCL_VB_ELEMENT_U16
/* Array draws: BEGIN_END brackets DRAW_ARRAYS and VB_ELEMENT_* writes. */
#define NV10TCL_VERTEX_BUFFER_BEGIN_END		0x13fc
#define NV10TCL_VERTEX_BUFFER_DRAW_ARRAYS	0x1400
#define   NV10TCL_DRAW_ARRAYS_BATCH(first, n)	((unsigned)((n) - 1) << 24 | (unsigned)(first))
#define   NV10TCL_DRAW_ARRAYS_BATCH_MAX		256u

#define NV10TCL_PRIM_STOP			0
#define NV10TCL_PRIM_POINTS			1
#define NV10TCL_PRIM_LINES			2
#define NV10TCL_PRIM_LINE_LOOP			3
#define NV10TCL_PRIM_LINE_STRIP			4
#define NV10TCL_PRIM_TRIANGLES			5
#define NV10TCL_PRIM_TRIANGLE_STRIP		6
#define NV10TCL_PRIM_TRIANGLE_FAN		7
#define NV10TCL_PRIM_QUADS			8
#define NV10TCL_PRIM_QUAD_STRIP			9
#define NV10TCL_PRIM_POLYGON			10

/* ======================================================================
 * 2D engines
 * ====================================================================== */

#define NV10_SURF2D_DMA_SOURCE			0x0184
#define NV10_SURF2D_DMA_DESTIN			0x0188
#define NV10_SURF2D_FORMAT			0x0300
#define   NV10_SURF2D_FORMAT_Y8			0x01
#define   NV10_SURF2D_FORMAT_R5G6B5		0x04
#define   NV10_SURF2D_FORMAT_A8R8G8B8		0x0a
#define   NV10_SURF2D_FORMAT_Y32		0x0b
#define NV10_SURF2D_PITCH			0x0304	/* dst << 16 | src */
#define NV10_SURF2D_OFFSET_SOURCE		0x0308
#define NV10_SURF2D_OFFSET_DESTIN		0x030c

#define NV03_ROP_ROP				0x0300
#define   NV03_ROP_PATTERN_SELECTS_SOURCE	0xca	/* P ? S : D, per bit */

#define NV04_PATTERN_COLOR_FORMAT		0x0300
#define NV04_PATTERN_MONO_FORMAT		0x0304
#define NV04_PATTERN_MONO_SHAPE			0x0308
#define NV04_PATTERN_SELECT			0x030c
#define   NV04_PATTERN_SELECT_MONO		1
#define NV04_PATTERN_MONO_COLOR0		0x0310
#define NV04_PATTERN_MONO_COLOR1		0x0314
#define NV04_PATTERN_MONO_PATTERN0		0x0318
#define NV04_PATTERN_MONO_PATTERN1		0x031c

/* COLOR_FORMAT / MONO_FORMAT values shared by GDI and PATTERN. */
#define NV04_2D_COLOR_FORMAT_A16R5G6B5		1
#define NV04_2D_COLOR_FORMAT_A8R8G8B8		3
#define NV04_2D_MONO_FORMAT_LE			2
/* OPERATION values shared by GDI and BLIT. */
#define NV04_2D_OPERATION_ROP_AND		1
#define NV04_2D_OPERATION_SRCCOPY		3

#define NV04_GDI_SET_PATTERN			0x0188
#define NV04_GDI_SET_ROP			0x018c
#define NV04_GDI_SET_SURFACE			0x0198
#define NV04_GDI_OPERATION			0x02fc
#define NV04_GDI_COLOR_FORMAT			0x0300
#define NV04_GDI_MONO_FORMAT			0x0304
#define NV04_GDI_COLOR1_A			0x03fc
#define NV04_GDI_RECT_POINT(i)			(0x0400 + 8 * (i))	/* x << 16 | y */
#define NV04_GDI_RECT_SIZE(i)			(0x0404 + 8 * (i))	/* w << 16 | h */

#define NV15_BLIT_SET_SURFACE			0x019c
#define NV15_BLIT_OPERATION			0x02fc
#define NV15_BLIT_POINT_IN			0x0300	/* y << 16 | x */
#define NV15_BLIT_POINT_OUT			0x0304
#define NV15_BLIT_SIZE				0x0308	/* h << 16 | w */

/* The limits are measured on NV11: one more raises DATA_ERROR. Without a valid
 * DMA_NOTIFY object the engine copies, then hangs with STATE_INVALID. */
#define NV03_M2MF_DMA_NOTIFY			0x0180
#define NV03_M2MF_DMA_IN			0x0184
#define NV03_M2MF_DMA_OUT			0x0188
#define NV03_M2MF_OFFSET_IN			0x030c
#define NV03_M2MF_OFFSET_OUT			0x0310
#define NV03_M2MF_PITCH_IN			0x0314
#define NV03_M2MF_PITCH_OUT			0x0318
#define   NV03_M2MF_PITCH_MAX			32767u
#define NV03_M2MF_LINE_LENGTH_IN		0x031c
#define   NV03_M2MF_LINE_LENGTH_MAX		0x3fffffu
#define NV03_M2MF_LINE_COUNT			0x0320
#define   NV03_M2MF_LINE_COUNT_MAX		2047u
#define NV03_M2MF_FORMAT			0x0324
#define   NV03_M2MF_FORMAT_BYTES		0x0101
#define NV03_M2MF_BUF_NOTIFY			0x0328	/* starts the copy */

#endif /* CELSIUS_NV11_REGS_H */
