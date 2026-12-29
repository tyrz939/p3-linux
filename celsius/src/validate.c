/* SPDX-License-Identifier: MIT */
/*
 * Pushbuffer validator and disassembler.
 *
 * Both walk the stream packet by packet and look every data dword up in one
 * table of methods. The value rules are the ones envytools' hwtest found to
 * raise DATA_ERROR on real Celsius chips, plus the known NV11 errata.
 */
#include <math.h>
#include <stdarg.h>

#include "internal.h"

/* -------------------------------------------------------- method tables */

enum kind {
	HEX,		/* anything goes */
	DEC,
	F32,		/* any finite float */
	BOOL,
	CMP,
	BLENDF,
	STENCILOP,
	POINT_XY,	/* two 16-bit halves */
	SPECIAL,	/* check_3d() / check_2d() know more */
};

struct method {
	uint16_t base, count;	/* count consecutive dwords */
	uint8_t kind;
	const char *name;
};

#define M(offset, count, kind, name) { offset, count, kind, name }

static const struct method methods_3d[] = {
	M(NV10TCL_NOP, 1, HEX, "NOP"),
	M(NV15TCL_FLIP_SET_READ, 1, DEC, "FLIP_SET_READ"),
	M(NV15TCL_FLIP_SET_WRITE, 1, DEC, "FLIP_SET_WRITE"),
	M(NV15TCL_FLIP_MAX, 1, DEC, "FLIP_MAX"),
	M(NV10TCL_DMA_NOTIFY, 1, HEX, "DMA_NOTIFY"),
	M(NV10TCL_DMA_TEXTURE0, 1, HEX, "DMA_TEXTURE0"),
	M(NV10TCL_DMA_TEXTURE1, 1, HEX, "DMA_TEXTURE1"),
	M(NV10TCL_DMA_VTXBUF, 1, HEX, "DMA_VTXBUF"),
	M(NV10TCL_DMA_STATE, 1, HEX, "DMA_STATE"),
	M(NV10TCL_DMA_COLOR, 1, HEX, "DMA_COLOR"),
	M(NV10TCL_DMA_ZETA, 1, HEX, "DMA_ZETA"),
	M(NV10TCL_RT_HORIZ, 1, POINT_XY, "RT_HORIZ"),
	M(NV10TCL_RT_VERT, 1, POINT_XY, "RT_VERT"),
	M(NV10TCL_RT_FORMAT, 1, SPECIAL, "RT_FORMAT"),
	M(NV10TCL_RT_PITCH, 1, SPECIAL, "RT_PITCH"),
	M(NV10TCL_COLOR_OFFSET, 1, SPECIAL, "COLOR_OFFSET"),
	M(NV10TCL_ZETA_OFFSET, 1, SPECIAL, "ZETA_OFFSET"),
	M(NV10TCL_TX_OFFSET(0), 2, SPECIAL, "TX_OFFSET"),
	M(NV10TCL_TX_FORMAT(0), 2, SPECIAL, "TX_FORMAT"),
	M(NV10TCL_TX_ENABLE(0), 2, SPECIAL, "TX_ENABLE"),
	M(NV10TCL_TX_NPOT_PITCH(0), 2, SPECIAL, "TX_NPOT_PITCH"),
	M(NV10TCL_TX_NPOT_SIZE(0), 2, SPECIAL, "TX_NPOT_SIZE"),
	M(NV10TCL_TX_FILTER(0), 2, SPECIAL, "TX_FILTER"),
	M(NV10TCL_TX_PALETTE_OFFSET(0), 2, HEX, "TX_PALETTE_OFFSET"),
	M(NV10TCL_RC_IN_ALPHA(0), 2, SPECIAL, "RC_IN_ALPHA"),
	M(NV10TCL_RC_IN_RGB(0), 2, SPECIAL, "RC_IN_RGB"),
	M(NV10TCL_RC_COLOR0, 2, HEX, "RC_COLOR"),
	M(NV10TCL_RC_OUT_ALPHA(0), 2, SPECIAL, "RC_OUT_ALPHA"),
	M(NV10TCL_RC_OUT_RGB(0), 2, SPECIAL, "RC_OUT_RGB"),
	M(NV10TCL_RC_FINAL0, 1, SPECIAL, "RC_FINAL0"),
	M(NV10TCL_RC_FINAL1, 1, SPECIAL, "RC_FINAL1"),
	M(NV10TCL_CONFIG, 1, HEX, "CONFIG"),
	M(NV10TCL_LIGHT_MODEL, 1, HEX, "LIGHT_MODEL"),
	M(NV10TCL_COLOR_MATERIAL, 1, HEX, "COLOR_MATERIAL"),
	M(NV10TCL_FOG_MODE, 1, SPECIAL, "FOG_MODE"),
	M(NV10TCL_FOG_COORD, 1, SPECIAL, "FOG_COORD"),
	M(NV10TCL_FOG_ENABLE, 1, BOOL, "FOG_ENABLE"),
	M(NV10TCL_FOG_COLOR, 1, HEX, "FOG_COLOR"),
	M(NV10TCL_VIEWPORT_CLIP_MODE, 1, BOOL, "VIEWPORT_CLIP_MODE"),
	M(NV10TCL_VIEWPORT_CLIP_HORIZ(0), 8, HEX, "VIEWPORT_CLIP_HORIZ"),
	M(NV10TCL_VIEWPORT_CLIP_VERT(0), 8, HEX, "VIEWPORT_CLIP_VERT"),
	M(NV10TCL_ALPHA_FUNC_ENABLE, 1, BOOL, "ALPHA_FUNC_ENABLE"),
	M(NV10TCL_BLEND_FUNC_ENABLE, 1, BOOL, "BLEND_FUNC_ENABLE"),
	M(NV10TCL_CULL_FACE_ENABLE, 1, BOOL, "CULL_FACE_ENABLE"),
	M(NV10TCL_DEPTH_TEST_ENABLE, 1, BOOL, "DEPTH_TEST_ENABLE"),
	M(NV10TCL_DITHER_ENABLE, 1, BOOL, "DITHER_ENABLE"),
	M(NV10TCL_LIGHTING_ENABLE, 1, BOOL, "LIGHTING_ENABLE"),
	M(NV10TCL_POINT_PARAMETERS_ENABLE, 1, BOOL, "POINT_PARAMETERS_ENABLE"),
	M(NV10TCL_POINT_SMOOTH_ENABLE, 1, BOOL, "POINT_SMOOTH_ENABLE"),
	M(NV10TCL_LINE_SMOOTH_ENABLE, 1, BOOL, "LINE_SMOOTH_ENABLE"),
	M(NV10TCL_POLYGON_SMOOTH_ENABLE, 1, BOOL, "POLYGON_SMOOTH_ENABLE"),
	M(NV10TCL_VERTEX_WEIGHT_ENABLE, 1, BOOL, "VERTEX_WEIGHT_ENABLE"),
	M(NV10TCL_STENCIL_ENABLE, 1, BOOL, "STENCIL_ENABLE"),
	M(NV10TCL_POLYGON_OFFSET_POINT_ENABLE, 1, BOOL, "POLYGON_OFFSET_POINT_ENABLE"),
	M(NV10TCL_POLYGON_OFFSET_LINE_ENABLE, 1, BOOL, "POLYGON_OFFSET_LINE_ENABLE"),
	M(NV10TCL_POLYGON_OFFSET_FILL_ENABLE, 1, BOOL, "POLYGON_OFFSET_FILL_ENABLE"),
	M(NV10TCL_ALPHA_FUNC_FUNC, 1, CMP, "ALPHA_FUNC_FUNC"),
	M(NV10TCL_ALPHA_FUNC_REF, 1, SPECIAL, "ALPHA_FUNC_REF"),
	M(NV10TCL_BLEND_FUNC_SRC, 1, BLENDF, "BLEND_FUNC_SRC"),
	M(NV10TCL_BLEND_FUNC_DST, 1, BLENDF, "BLEND_FUNC_DST"),
	M(NV10TCL_BLEND_COLOR, 1, HEX, "BLEND_COLOR"),
	M(NV10TCL_BLEND_EQUATION, 1, SPECIAL, "BLEND_EQUATION"),
	M(NV10TCL_DEPTH_FUNC, 1, CMP, "DEPTH_FUNC"),
	M(NV10TCL_COLOR_MASK, 1, SPECIAL, "COLOR_MASK"),
	M(NV10TCL_DEPTH_WRITE_ENABLE, 1, BOOL, "DEPTH_WRITE_ENABLE"),
	M(NV10TCL_STENCIL_MASK, 1, HEX, "STENCIL_MASK"),
	M(NV10TCL_STENCIL_FUNC_FUNC, 1, CMP, "STENCIL_FUNC_FUNC"),
	M(NV10TCL_STENCIL_FUNC_REF, 1, HEX, "STENCIL_FUNC_REF"),
	M(NV10TCL_STENCIL_FUNC_MASK, 1, HEX, "STENCIL_FUNC_MASK"),
	M(NV10TCL_STENCIL_OP_FAIL, 1, STENCILOP, "STENCIL_OP_FAIL"),
	M(NV10TCL_STENCIL_OP_ZFAIL, 1, STENCILOP, "STENCIL_OP_ZFAIL"),
	M(NV10TCL_STENCIL_OP_ZPASS, 1, STENCILOP, "STENCIL_OP_ZPASS"),
	M(NV10TCL_SHADE_MODEL, 1, SPECIAL, "SHADE_MODEL"),
	M(NV10TCL_LINE_WIDTH, 1, DEC, "LINE_WIDTH"),
	M(NV10TCL_POLYGON_OFFSET_FACTOR, 1, F32, "POLYGON_OFFSET_FACTOR"),
	M(NV10TCL_POLYGON_OFFSET_UNITS, 1, F32, "POLYGON_OFFSET_UNITS"),
	M(NV10TCL_POLYGON_MODE_FRONT, 1, HEX, "POLYGON_MODE_FRONT"),
	M(NV10TCL_POLYGON_MODE_BACK, 1, HEX, "POLYGON_MODE_BACK"),
	M(NV10TCL_DEPTH_RANGE_NEAR, 1, F32, "DEPTH_RANGE_NEAR"),
	M(NV10TCL_DEPTH_RANGE_FAR, 1, F32, "DEPTH_RANGE_FAR"),
	M(NV10TCL_CULL_FACE, 1, SPECIAL, "CULL_FACE"),
	M(NV10TCL_FRONT_FACE, 1, SPECIAL, "FRONT_FACE"),
	M(NV10TCL_NORMALIZE_ENABLE, 1, BOOL, "NORMALIZE_ENABLE"),
	M(NV10TCL_MATERIAL_FACTOR_R, 4, F32, "MATERIAL_FACTOR"),
	M(NV10TCL_SEPARATE_SPECULAR_ENABLE, 1, BOOL, "SEPARATE_SPECULAR_ENABLE"),
	M(NV10TCL_ENABLED_LIGHTS, 1, SPECIAL, "ENABLED_LIGHTS"),
	M(NV10TCL_TX_GEN_MODE(0, 0), 4, SPECIAL, "TX_GEN_MODE0"),
	M(NV10TCL_TX_GEN_MODE(1, 0), 4, SPECIAL, "TX_GEN_MODE1"),
	M(NV10TCL_TX_MATRIX_ENABLE(0), 2, BOOL, "TX_MATRIX_ENABLE"),
	M(NV10TCL_VIEW_MATRIX_ENABLE, 1, HEX, "VIEW_MATRIX_ENABLE"),
	M(NV10TCL_POINT_SIZE, 1, SPECIAL, "POINT_SIZE"),
	M(NV10TCL_FLATSHADE_FIRST, 1, BOOL, "FLATSHADE_FIRST"),
	M(NV10TCL_MODELVIEW_MATRIX(0), 16, F32, "MODELVIEW_MATRIX0"),
	M(NV10TCL_MODELVIEW_MATRIX(1), 16, F32, "MODELVIEW_MATRIX1"),
	M(NV10TCL_INVERSE_MODELVIEW_MATRIX(0), 12, F32, "INVERSE_MODELVIEW_MATRIX0"),
	M(NV10TCL_INVERSE_MODELVIEW_MATRIX(1), 12, F32, "INVERSE_MODELVIEW_MATRIX1"),
	M(NV10TCL_PROJECTION_MATRIX, 16, F32, "PROJECTION_MATRIX"),
	M(NV10TCL_TX_MATRIX(0), 16, F32, "TX_MATRIX0"),
	M(NV10TCL_TX_MATRIX(1), 16, F32, "TX_MATRIX1"),
	M(NV10TCL_TX_GEN_COEFF(0, 0), 16, F32, "TX_GEN_COEFF0"),
	M(NV10TCL_TX_GEN_COEFF(1, 0), 16, F32, "TX_GEN_COEFF1"),
	M(NV10TCL_FOG_COEFF(0), 3, F32, "FOG_COEFF"),
	M(NV10TCL_FOG_PLANE(0), 4, F32, "FOG_PLANE"),
	M(NV10TCL_MATERIAL_SHININESS(0), 6, F32, "MATERIAL_SHININESS"),
	M(NV10TCL_LIGHT_MODEL_AMBIENT, 3, F32, "LIGHT_MODEL_AMBIENT"),
	M(NV10TCL_VIEWPORT_TRANSLATE_X, 4, F32, "VIEWPORT_TRANSLATE"),
	M(NV10TCL_POINT_PARAMETER(0), 8, F32, "POINT_PARAMETER"),
	M(NV10TCL_EYE_POSITION, 4, F32, "EYE_POSITION"),
	M(NV10TCL_VERTEX_POS_3F_X, 3, F32, "VERTEX_POS_3F"),
	M(NV10TCL_VERTEX_POS_4F_X, 4, F32, "VERTEX_POS_4F"),
	M(NV10TCL_VERTEX_NOR_3F_X, 3, F32, "VERTEX_NOR_3F"),
	M(NV10TCL_VERTEX_NOR_3I_XY, 2, HEX, "VERTEX_NOR_3I"),
	M(NV10TCL_VERTEX_COL_4F_R, 4, F32, "VERTEX_COL_4F"),
	M(NV10TCL_VERTEX_COL_3F_R, 3, F32, "VERTEX_COL_3F"),
	M(NV10TCL_VERTEX_COL_4UB, 1, HEX, "VERTEX_COL_4UB"),
	M(NV10TCL_VERTEX_COL2_3F_R, 3, F32, "VERTEX_COL2_3F"),
	M(NV10TCL_VERTEX_COL2_3UB, 1, HEX, "VERTEX_COL2_3UB"),
	M(NV10TCL_VERTEX_TX0_2F_S, 2, F32, "VERTEX_TX0_2F"),
	M(NV10TCL_VERTEX_TX0_2S, 1, POINT_XY, "VERTEX_TX0_2S"),
	M(NV10TCL_VERTEX_TX0_4F_S, 4, F32, "VERTEX_TX0_4F"),
	M(NV10TCL_VERTEX_TX0_4S, 2, POINT_XY, "VERTEX_TX0_4S"),
	M(NV10TCL_VERTEX_TX1_2F_S, 2, F32, "VERTEX_TX1_2F"),
	M(NV10TCL_VERTEX_TX1_2S, 1, POINT_XY, "VERTEX_TX1_2S"),
	M(NV10TCL_VERTEX_TX1_4F_S, 4, F32, "VERTEX_TX1_4F"),
	M(NV10TCL_VERTEX_TX1_4S, 2, POINT_XY, "VERTEX_TX1_4S"),
	M(NV10TCL_VERTEX_FOG_1F, 1, F32, "VERTEX_FOG_1F"),
	M(NV10TCL_VERTEX_WGH_1F, 1, F32, "VERTEX_WGH_1F"),
	M(NV10TCL_EDGEFLAG_ENABLE, 1, BOOL, "EDGEFLAG_ENABLE"),
	M(NV10TCL_VERTEX_ARRAY_VALIDATE, 1, HEX, "VERTEX_ARRAY_VALIDATE"),
	/* 0x0d00..0x0d3c alternates OFFSET and FORMAT; see find_method(). */
	M(NV10TCL_LOGIC_OP_ENABLE, 1, BOOL, "LOGIC_OP_ENABLE"),
	M(NV10TCL_VERTEX_BEGIN_END, 1, SPECIAL, "VERTEX_BEGIN_END"),
	M(NV10TCL_VB_ELEMENT_U16, 1, SPECIAL, "VB_ELEMENT_U16"),
	M(NV10TCL_VB_ELEMENT_U32, 1, SPECIAL, "VB_ELEMENT_U32"),
	M(NV10TCL_VERTEX_BUFFER_BEGIN_END, 1, SPECIAL, "VERTEX_BUFFER_BEGIN_END"),
	M(NV10TCL_VERTEX_BUFFER_DRAW_ARRAYS, 1, SPECIAL, "VERTEX_BUFFER_DRAW_ARRAYS"),
};

static const struct method methods_light[] = {
	M(NV10TCL_LIGHT_AMBIENT, 3, F32, "AMBIENT"),
	M(NV10TCL_LIGHT_DIFFUSE, 3, F32, "DIFFUSE"),
	M(NV10TCL_LIGHT_SPECULAR, 3, F32, "SPECULAR"),
	M(NV10TCL_LIGHT_LOCAL_RANGE, 1, F32, "LOCAL_RANGE"),
	M(NV10TCL_LIGHT_HALF_VECTOR, 3, F32, "HALF_VECTOR"),
	M(NV10TCL_LIGHT_DIRECTION, 3, F32, "DIRECTION"),
	M(NV10TCL_LIGHT_SPOT_CUTOFF, 3, F32, "SPOT_CUTOFF"),
	M(NV10TCL_LIGHT_SPOT_DIRECTION, 4, F32, "SPOT_DIRECTION"),
	M(NV10TCL_LIGHT_POSITION, 3, F32, "POSITION"),
	M(NV10TCL_LIGHT_ATTENUATION, 3, F32, "ATTENUATION"),
};

static const struct method methods_array[] = {
	M(0, 1, SPECIAL, "VERTEX_ARRAY_OFFSET"),
	M(4, 1, SPECIAL, "VERTEX_ARRAY_FORMAT"),
};

static const struct method methods_m2mf[] = {
	M(NV03_M2MF_DMA_NOTIFY, 1, HEX, "M2MF_DMA_NOTIFY"),
	M(NV03_M2MF_DMA_IN, 1, HEX, "M2MF_DMA_IN"),
	M(NV03_M2MF_DMA_OUT, 1, HEX, "M2MF_DMA_OUT"),
	M(NV03_M2MF_OFFSET_IN, 1, HEX, "M2MF_OFFSET_IN"),
	M(NV03_M2MF_OFFSET_OUT, 1, HEX, "M2MF_OFFSET_OUT"),
	M(NV03_M2MF_PITCH_IN, 1, DEC, "M2MF_PITCH_IN"),
	M(NV03_M2MF_PITCH_OUT, 1, DEC, "M2MF_PITCH_OUT"),
	M(NV03_M2MF_LINE_LENGTH_IN, 1, DEC, "M2MF_LINE_LENGTH_IN"),
	M(NV03_M2MF_LINE_COUNT, 1, SPECIAL, "M2MF_LINE_COUNT"),
	M(NV03_M2MF_FORMAT, 1, HEX, "M2MF_FORMAT"),
	M(NV03_M2MF_BUF_NOTIFY, 1, HEX, "M2MF_BUF_NOTIFY"),
};

static const struct method methods_gdi[] = {
	M(NV04_GDI_SET_PATTERN, 1, HEX, "GDI_PATTERN"),
	M(NV04_GDI_SET_ROP, 1, HEX, "GDI_ROP"),
	M(NV04_GDI_SET_SURFACE, 1, HEX, "GDI_SURFACE"),
	M(NV04_GDI_OPERATION, 1, SPECIAL, "GDI_OPERATION"),
	M(NV04_GDI_COLOR_FORMAT, 1, SPECIAL, "GDI_COLOR_FORMAT"),
	M(NV04_GDI_MONO_FORMAT, 1, SPECIAL, "GDI_MONO_FORMAT"),
	M(NV04_GDI_COLOR1_A, 1, HEX, "GDI_COLOR1_A"),
	M(NV04_GDI_RECT_POINT(0), 1, POINT_XY, "GDI_RECT_POINT"),
	M(NV04_GDI_RECT_SIZE(0), 1, POINT_XY, "GDI_RECT_SIZE"),
};

static const struct method methods_blit[] = {
	M(NV15_BLIT_SET_SURFACE, 1, HEX, "BLIT_SURFACES"),
	M(NV15_BLIT_OPERATION, 1, SPECIAL, "BLIT_OPERATION"),
	M(NV15_BLIT_POINT_IN, 1, POINT_XY, "BLIT_POINT_IN"),
	M(NV15_BLIT_POINT_OUT, 1, POINT_XY, "BLIT_POINT_OUT"),
	M(NV15_BLIT_SIZE, 1, POINT_XY, "BLIT_SIZE"),
};

static const struct method methods_surf2d[] = {
	M(NV10_SURF2D_DMA_SOURCE, 1, HEX, "SURF2D_DMA_SOURCE"),
	M(NV10_SURF2D_DMA_DESTIN, 1, HEX, "SURF2D_DMA_DESTIN"),
	M(NV10_SURF2D_FORMAT, 1, SPECIAL, "SURF2D_FORMAT"),
	M(NV10_SURF2D_PITCH, 1, SPECIAL, "SURF2D_PITCH"),
	M(NV10_SURF2D_OFFSET_SOURCE, 1, SPECIAL, "SURF2D_OFFSET_SOURCE"),
	M(NV10_SURF2D_OFFSET_DESTIN, 1, SPECIAL, "SURF2D_OFFSET_DESTIN"),
};

static const struct method methods_pattern[] = {
	M(NV04_PATTERN_COLOR_FORMAT, 1, HEX, "PATTERN_COLOR_FORMAT"),	/* also ROP */
	M(NV04_PATTERN_MONO_FORMAT, 1, HEX, "PATTERN_MONO_FORMAT"),
	M(NV04_PATTERN_MONO_SHAPE, 1, HEX, "PATTERN_MONO_SHAPE"),
	M(NV04_PATTERN_SELECT, 1, HEX, "PATTERN_SELECT"),
	M(NV04_PATTERN_MONO_COLOR0, 2, HEX, "PATTERN_MONO_COLOR"),
	M(NV04_PATTERN_MONO_PATTERN0, 2, HEX, "PATTERN_MONO_PATTERN"),
};

static const struct method host_object = M(NV06C_SET_OBJECT, 1, HEX, "SET_OBJECT");
static const struct method host_reference = M(NV06E_SET_REFERENCE, 1, SPECIAL, "SET_REFERENCE");

static const struct {
	const struct method *m;
	size_t n;
} methods[8] = {
#define SUBCHANNEL(subc, table) [subc] = { table, CEL_ARRAY_SIZE(table) }
	SUBCHANNEL(SUBCH_3D, methods_3d),
	SUBCHANNEL(SUBCH_M2MF, methods_m2mf),
	SUBCHANNEL(SUBCH_GDI, methods_gdi),
	SUBCHANNEL(SUBCH_BLIT, methods_blit),
	SUBCHANNEL(SUBCH_SURF2D, methods_surf2d),
	SUBCHANNEL(SUBCH_PATTERN, methods_pattern),
};

static const struct method *search(const struct method *m, size_t n, uint32_t mthd,
				   uint32_t *index)
{
	for (; n--; m++) {
		if (mthd >= m->base && mthd < m->base + m->count * 4u) {
			*index = (mthd - m->base) / 4;
			return m;
		}
	}
	return NULL;
}

/* *group is the light or vertex array number, or -1. */
static const struct method *find_method(uint32_t subc, uint32_t mthd, uint32_t *index, int *group)
{
	*group = -1;
	*index = 0;
	if (mthd == NV06C_SET_OBJECT)
		return &host_object;
	if (mthd == NV06E_SET_REFERENCE)
		return &host_reference;
	if (subc == SUBCH_3D && mthd >= NV10TCL_LIGHT(0, 0) && mthd < NV10TCL_LIGHT(8, 0)) {
		*group = (int)(mthd - NV10TCL_LIGHT(0, 0)) / 0x80;
		return search(methods_light, CEL_ARRAY_SIZE(methods_light), mthd & 0x7f, index);
	}
	if (subc == SUBCH_3D && mthd >= NV10TCL_VERTEX_ARRAY_OFFSET(0) &&
	    mthd < NV10TCL_VERTEX_ARRAY_OFFSET(CEL_NUM_ATTRS)) {
		*group = (int)(mthd - NV10TCL_VERTEX_ARRAY_OFFSET(0)) / 8;
		return search(methods_array, CEL_ARRAY_SIZE(methods_array), mthd & 7, index);
	}
	return search(methods[subc & 7].m, methods[subc & 7].n, mthd, index);
}

static void format_name(const struct method *m, uint32_t index, int group, char *buf, size_t size)
{
	static const char *const attr[CEL_NUM_ATTRS] = {
		"POS", "COL", "COL2", "TX0", "TX1", "NOR", "WGH", "FOG",
	};

	if (m >= methods_array && m < methods_array + CEL_ARRAY_SIZE(methods_array))
		snprintf(buf, size, "%s_%s", m->name, attr[group]);
	else if (group >= 0 && m->count > 1)
		snprintf(buf, size, "LIGHT%d_%s[%u]", group, m->name, index);
	else if (group >= 0)
		snprintf(buf, size, "LIGHT%d_%s", group, m->name);
	else if (m->count > 1)
		snprintf(buf, size, "%s[%u]", m->name, index);
	else
		snprintf(buf, size, "%s", m->name);
}

bool cel_method_name(uint32_t subc, uint32_t mthd, char *buf, size_t size)
{
	uint32_t index;
	int group;
	const struct method *m = find_method(subc, mthd, &index, &group);

	if (!m)
		return false;
	format_name(m, index, group, buf, size);
	return true;
}

/* -------------------------------------------------------- disassembler */

static void dump_value(FILE *out, const struct method *m, uint32_t v)
{
	fprintf(out, "%08x", v);
	if (!m)
		return;
	if (m->kind == F32)
		fprintf(out, "  %g", (double)cel_u2f(v));
	else if (m->kind == DEC || m->kind == BOOL)
		fprintf(out, "  %u", v);
	else if (m->kind == POINT_XY)
		fprintf(out, "  %u, %u", v & 0xffff, v >> 16);
}

void cel_dump_pushbuf(FILE *out, const uint32_t *dw, size_t n)
{
	size_t i = 0;

	while (i < n) {
		uint32_t h = dw[i], count, subc, mthd;

		if (NV06C_IS_JUMP(h)) {
			fprintf(out, "%6zu  %08x  JUMP 0x%x\n", i++, h, NV06C_JUMP_OFFSET(h));
			continue;
		}
		if (!NV06C_IS_METHOD(h)) {
			fprintf(out, "%6zu  %08x  ??? not a packet header\n", i++, h);
			continue;
		}
		count = NV06C_METHOD_COUNT(h);
		subc = NV06C_METHOD_SUBC(h);
		mthd = NV06C_METHOD_ADDR(h);
		fprintf(out, "%6zu  %08x  subc %u mthd %04x count %u%s\n", i++, h, subc, mthd,
			count, NV06C_METHOD_IS_NONINC(h) ? " noninc" : "");
		for (; count && i < n; count--, i++) {
			uint32_t index;
			int group;
			const struct method *m = find_method(subc, mthd, &index, &group);
			char name[48] = "???";

			if (m)
				format_name(m, index, group, name, sizeof(name));
			fprintf(out, "%6zu            %-30s ", i, name);
			dump_value(out, m, dw[i]);
			fputc('\n', out);
			if (!NV06C_METHOD_IS_NONINC(h))
				mthd += 4;
		}
		if (count)
			fprintf(out, "        ??? %u dwords missing\n", count);
	}
}

/* ------------------------------------------------------------ validator */

struct vctx {
	const cel_device *dev;
	cel_validation *out;
	uint32_t pos;		/* dword being checked */

	uint32_t nops;		/* 3D NOPs since the last draw */
	uint32_t begin;		/* open BEGIN_END method, 0 = none */
	struct cel_regs *regs;	/* last value of every 3D method, if it was set */
};

static void issue(struct vctx *v, bool warning, cel_issue_code code, const char *fmt, ...)
	CEL_PRINTF(4, 5);

static void issue(struct vctx *v, bool warning, cel_issue_code code, const char *fmt, ...)
{
	cel_validation *o = v->out;
	cel_issue *is;
	va_list ap;

	if (warning)
		o->warnings++;
	else
		o->errors++;
	if (o->num_issues == CEL_MAX_ISSUES)
		return;
	is = &o->issue[o->num_issues++];
	is->code = code;
	is->warning = warning;
	is->dword = v->pos;
	va_start(ap, fmt);
	vsnprintf(is->text, sizeof(is->text), fmt, ap);
	va_end(ap);
}

#define ERR(v, code, ...)	issue(v, false, CEL_ISSUE_##code, __VA_ARGS__)
#define WARN(v, code, ...)	issue(v, true, CEL_ISSUE_##code, __VA_ARGS__)

static bool known(const struct vctx *v, uint32_t mthd)
{
	return v->regs->set[mthd / 4];
}

static uint32_t reg(const struct vctx *v, uint32_t mthd)
{
	return v->regs->val[mthd / 4];
}

static bool reg_on(const struct vctx *v, uint32_t mthd)
{
	return known(v, mthd) && reg(v, mthd);
}

static bool valid_blend_factor(uint32_t f)
{
	return f <= 1 || (f >= NV_BLEND_SRC_COLOR && f <= NV_BLEND_SRC_ALPHA_SATURATE) ||
	       (f >= NV_BLEND_CONSTANT_COLOR && f <= NV_BLEND_ONE_MINUS_CONSTANT_ALPHA);
}

static bool valid_stencil_op(uint32_t op)
{
	return op == NV_STENCIL_ZERO || op == NV_STENCIL_INVERT ||
	       (op >= NV_STENCIL_KEEP && op <= NV_STENCIL_DECR) ||
	       op == NV_STENCIL_INCR_WRAP || op == NV_STENCIL_DECR_WRAP;
}

static void check_combiner_inputs(struct vctx *v, uint32_t val, const char *name)
{
	for (int i = 0; i < 4; i++) {
		uint32_t in = val >> 8 * i & 0xff, src = in & 0xf;

		if (src == 6 || src == 7 || src == 0xa || src == 0xb || src >= 0xe)
			ERR(v, COMBINER, "%s: input %c reads register %#x", name, 'D' - i, src);
	}
}

static void check_combiner_output(struct vctx *v, uint32_t val, bool rgb, uint32_t stage)
{
	uint32_t cd = val & 0xf, ab = val >> 4 & 0xf, sum = val >> 8 & 0xf;
	uint32_t op = val >> 15 & 7;
	uint32_t top = val >> 27;

	for (int i = 0; i < 3; i++) {
		uint32_t r = val >> 4 * i & 0xf;

		if (r && r != 4 && r != 5 && r != 8 && r != 9 && r != 0xc && r != 0xd)
			ERR(v, COMBINER, "combiner output writes register %#x", r);
	}
	if ((ab && (ab == cd || ab == sum)) || (cd && cd == sum))
		ERR(v, COMBINER, "two combiner outputs write the same register");
	if (op == 5 || op == 7)
		ERR(v, COMBINER, "bias combined with scale by 4 or 1/2");
	if (val & (NV10TCL_RC_OUT_AB_DOT_PRODUCT | NV10TCL_RC_OUT_CD_DOT_PRODUCT)) {
		if (!rgb)
			ERR(v, COMBINER, "dot product in the alpha portion");
		else if (sum)
			ERR(v, COMBINER, "sum output used together with a dot product");
	}
	if (val & 0x07fc0000)
		ERR(v, COMBINER, "reserved combiner output bits set");
	if (rgb && stage == 1) {
		uint32_t stages = val >> 28 & 3;

		if (stages < 1 || stages > 2 || val >> 30)
			ERR(v, COMBINER, "RC_OUT_RGB[1] selects %u stages", stages);
	} else if (top) {
		ERR(v, COMBINER, "stage count set outside RC_OUT_RGB[1]");
	}
}

static void check_combiner_final(struct vctx *v, uint32_t val, bool abcd)
{
	for (int i = abcd ? 0 : 1; i < 4; i++) {
		uint32_t in = val >> 8 * i & 0xff, src = in & 0xf;
		char var = (char)((abcd ? 'D' : 'H') - i);

		if (in >> 5 > 1)
			ERR(v, COMBINER, "final input %c uses a signed mapping", var);
		if (src == 6 || src == 7 || src == 0xa || src == 0xb || (!abcd && src >= 0xe))
			ERR(v, COMBINER, "final input %c reads register %#x", var, src);
	}
	if (abcd && (val >> 24 & 0xf) == CEL_RC_SPARE0_PLUS_SECONDARY)
		ERR(v, COMBINER, "final input A reads SPARE0_PLUS_SECONDARY");
	if (!abcd && val & 0x7f)
		ERR(v, COMBINER, "reserved RC_FINAL1 bits set");
}

static void check_tex_format(struct vctx *v, uint32_t f)
{
	uint32_t dma = f & 3, fmt = f >> 7 & 0x1f, levels = f >> 12 & 0xf;
	uint32_t su = f >> 16 & 0xf, sv = f >> 20 & 0xf;
	uint32_t ws = f >> 24 & 0xf, wt = f >> 28;
	bool cube = f & NV10TCL_TX_FORMAT_CUBE_MAP, rect = fmt >= NV10TCL_TX_FMT_A1R5G5B5_RECT;
	bool wide = fmt == NV10TCL_TX_FMT_A8R8G8B8 || fmt == NV10TCL_TX_FMT_X8R8G8B8 ||
		    fmt == NV10TCL_TX_FMT_INDEX8 || fmt == NV10TCL_TX_FMT_DXT3 ||
		    fmt == NV10TCL_TX_FMT_DXT5;

	if (dma != 1 && dma != 2)
		ERR(v, BAD_VALUE, "TX_FORMAT must select exactly one DMA object");
	if ((f >> 3 & 3) % 3 == 0 || (f >> 5 & 3) % 3 == 0)
		ERR(v, BAD_VALUE, "TX_FORMAT texel origin is invalid");
	if (fmt == 0xd || fmt >= 0x19)
		ERR(v, BAD_VALUE, "TX_FORMAT has unknown texel format %#x", fmt);
	if (levels < 1 || levels > 12)
		ERR(v, BAD_VALUE, "TX_FORMAT has %u mipmap levels", levels);
	if (su > 11 || sv > 11)
		ERR(v, BAD_VALUE, "TX_FORMAT is larger than 2048 texels");
	if (ws < 1 || ws > 5 || wt < 1 || wt > 5)
		ERR(v, BAD_VALUE, "TX_FORMAT has an invalid wrap mode");
	if (cube && (su != sv || su > (wide ? 9u : 10u)))
		ERR(v, BAD_VALUE, "cube map faces are not square or too large");
	if (rect && (cube || levels != 1 || ws != 3 || wt != 3))
		ERR(v, BAD_VALUE, "RECT textures need clamp to edge, one level and no cube");
}

static void check_vertex_format(struct vctx *v, uint32_t attr, uint32_t f)
{
	uint32_t type = f & 0xf, n = f >> 4 & 0xf;
	uint32_t stride = (attr == CEL_ATTR_POS ? f & ~(uint32_t)NV10TCL_VTXFMT_HOMOGENEOUS : f) >> 8;
	bool color = attr == CEL_ATTR_COLOR || attr == CEL_ATTR_COLOR2;
	bool ok_type, ok_n;

	if (stride > 255)
		ERR(v, STRIDE, "vertex stride %u exceeds 255 bytes", stride);
	if (stride & 3)
		ERR(v, STRIDE, "vertex stride %u is not a multiple of 4", stride);

	ok_type = color ? type == NV10TCL_VTXFMT_TYPE_B8G8R8A8_UNORM ||
			  type == NV10TCL_VTXFMT_TYPE_F32 || type == NV10TCL_VTXFMT_TYPE_U8_UNORM :
			  type == NV10TCL_VTXFMT_TYPE_S16 || type == NV10TCL_VTXFMT_TYPE_F32;
	switch (attr) {
	case CEL_ATTR_POS:
		ok_n = n == 0 || (n >= 2 && n <= 4);
		if ((n == 4) != !!(f & NV10TCL_VTXFMT_HOMOGENEOUS))
			ERR(v, BAD_VALUE, "HOMOGENEOUS must be set exactly for 4-component positions");
		break;
	case CEL_ATTR_COLOR:
	case CEL_ATTR_COLOR2:
		ok_n = n == 0 || n == 3 || n == 4;
		break;
	case CEL_ATTR_NORMAL:
		ok_n = n == 0 || n == 3;
		break;
	case CEL_ATTR_WEIGHT:
	case CEL_ATTR_FOG:
		ok_n = n <= 1;
		break;
	default:
		ok_n = n <= 4;
	}
	if (!ok_type || !ok_n)
		ERR(v, BAD_VALUE, "vertex array %u: bad type %u or component count %u", attr, type, n);
}

/* Highest byte (exclusive) reachable through a DMA object, 0 = unknown. */
static uint64_t dma_limit(const struct vctx *v, uint32_t handle)
{
	if (!v->dev)
		return 0;
	if (handle == NV11_HANDLE_DMA_VRAM)
		return v->dev->info.vram_size;
	if (handle == NV11_HANDLE_DMA_AGP)
		return v->dev->info.agp_size;
	return 0;
}

static void check_surface(struct vctx *v, bool zeta)
{
	uint32_t mthd = zeta ? NV10TCL_ZETA_OFFSET : NV10TCL_COLOR_OFFSET;
	uint64_t end, limit;

	if (!v->dev || !known(v, mthd) || !known(v, NV10TCL_RT_PITCH) || !known(v, NV10TCL_RT_VERT))
		return;
	end = reg(v, mthd) +
	      (uint64_t)(reg(v, NV10TCL_RT_PITCH) >> (zeta ? 16 : 0) & 0xffff) *
	      ((reg(v, NV10TCL_RT_VERT) >> 16) + (reg(v, NV10TCL_RT_VERT) & 0xffff));
	limit = zeta ? v->dev->info.vram_size : v->dev->info.vram_split;
	if (end > limit)
		ERR(v, OUT_OF_RANGE, "%s buffer ends at %#llx, past %#llx", zeta ? "depth" : "colour",
		    (unsigned long long)end, (unsigned long long)limit);
}

/* Cube maps take their third axis from q, so q must not be stuck at 1. */
static void check_cube(struct vctx *v, uint32_t u, bool arrays)
{
	const uint32_t *q_row = &v->regs->val[(NV10TCL_TX_MATRIX(u) + 48) / 4];
	const uint32_t array = NV10TCL_VERTEX_ARRAY_FORMAT(CEL_ATTR_TEX0 + u);
	uint32_t fields;

	if (!reg_on(v, NV10TCL_TX_ENABLE(u)) || !known(v, NV10TCL_TX_FORMAT(u)) ||
	    !(reg(v, NV10TCL_TX_FORMAT(u)) & NV10TCL_TX_FORMAT_CUBE_MAP) ||
	    !known(v, NV10TCL_TX_MATRIX_ENABLE(u)))
		return;
	if (reg(v, NV10TCL_TX_MATRIX_ENABLE(u))) {
		if (known(v, NV10TCL_TX_MATRIX(u) + 60) && cel_u2f(q_row[0]) == 0 &&
		    cel_u2f(q_row[1]) == 0 && cel_u2f(q_row[2]) == 0)
			ERR(v, CUBE_Q, "unit %u: cube map, but the matrix makes q constant", u);
		return;
	}
	if (!arrays || !known(v, array))
		return;
	fields = reg(v, array) >> 4 & 0xf;
	if (fields ? fields < 4 : known(v, u ? NV10TCL_VERTEX_TX1_2F_S : NV10TCL_VERTEX_TX0_2F_S))
		ERR(v, CUBE_Q, "unit %u: cube map, but its coordinate %s has no q", u,
		    fields ? "array" : "constant");
}

/*
 * One set of registers holds a unit's current coordinates, whichever method they
 * came through. "2F_S is known" stands for: the last one had no q.
 */
static void note_texcoord(struct vctx *v, uint32_t mthd)
{
	for (uint32_t u = 0; u < 2; u++) {
		const uint32_t base = u ? NV10TCL_VERTEX_TX1_2F_S : NV10TCL_VERTEX_TX0_2F_S;

		if (mthd >= base && mthd < base + 0x28)	/* 2F, 2S, 4F, 4S */
			v->regs->set[base / 4] = mthd < base + 0x10;
	}
}

/* Everything that only matters once a primitive is started. */
static void check_draw_state(struct vctx *v, bool arrays)
{
	bool zeta = reg_on(v, NV10TCL_DEPTH_TEST_ENABLE) || reg_on(v, NV10TCL_STENCIL_ENABLE);

	check_surface(v, false);
	if (zeta)
		check_surface(v, true);

	if (reg_on(v, NV10TCL_LIGHTING_ENABLE)) {
		uint32_t lights = reg(v, NV10TCL_ENABLED_LIGHTS);
		bool off = false;

		for (int i = 0; i < 8; i++) {
			bool on = lights >> 2 * i & 3;

			if (on && off) {
				ERR(v, LIGHT_GAP, "light %d is on behind a disabled one", i);
				break;
			}
			off |= !on;
		}
	}
	for (uint32_t u = 0; u < 2; u++) {
		bool gen = false;

		for (uint32_t c = 0; c < 4; c++)
			gen |= reg_on(v, NV10TCL_TX_GEN_MODE(u, c));
		if (gen && reg_on(v, NV10TCL_TX_ENABLE(u)) &&
		    known(v, NV10TCL_TX_MATRIX_ENABLE(u)) && !reg(v, NV10TCL_TX_MATRIX_ENABLE(u)))
			ERR(v, TEXGEN_NO_MATRIX, "unit %u generates coordinates without a matrix", u);
		check_cube(v, u, arrays);
	}
	if (reg_on(v, NV10TCL_VERTEX_WEIGHT_ENABLE) && known(v, NV10TCL_MODELVIEW_MATRIX(1) + 60)) {
		const uint32_t *row = &v->regs->val[(NV10TCL_MODELVIEW_MATRIX(1) + 48) / 4];

		if (cel_u2f(row[0]) != 0 || cel_u2f(row[1]) != 0 || cel_u2f(row[2]) != 0 ||
		    cel_u2f(row[3]) != 1)
			WARN(v, WEIGHTED_W,
			     "modelview 1 changes w; NV11 may take the weighted w from modelview 0");
	}
}

/* Vertices up to `last` are about to be fetched. */
static void check_fetch(struct vctx *v, uint32_t last)
{
	uint64_t limit = known(v, NV10TCL_DMA_VTXBUF) ? dma_limit(v, reg(v, NV10TCL_DMA_VTXBUF)) : 0;

	if (last > 65535) {
		ERR(v, INDEX_RANGE, "vertex number %u exceeds 65535", last);
		return;
	}
	for (uint32_t a = 0; limit && a < CEL_NUM_ATTRS; a++) {
		uint32_t f = reg(v, NV10TCL_VERTEX_ARRAY_FORMAT(a));
		uint64_t at;

		if (!known(v, NV10TCL_VERTEX_ARRAY_FORMAT(a)) || !(f >> 4 & 0xf))
			continue;
		at = reg(v, NV10TCL_VERTEX_ARRAY_OFFSET(a)) + (uint64_t)(f >> 8 & 0xff) * last;
		if (at >= limit) {
			ERR(v, OUT_OF_RANGE, "vertex %u of array %u lies outside memory", last, a);
			return;
		}
	}
}

static void check_rt_switch(struct vctx *v, const char *what)
{
	if (v->nops < 6)
		ERR(v, RT_NO_NOPS, "%s changes after %u of the 6 NOPs NV11 needs", what, v->nops);
}

static void check_3d(struct vctx *v, uint32_t mthd, uint32_t val, int group)
{
	uint32_t split = v->dev ? v->dev->info.vram_split : 0;
	uint32_t unit = mthd >> 2 & 1;

	switch (mthd) {
	case NV10TCL_RT_FORMAT: {
		uint32_t color = val & 0xf, type = val & 0xf00;

		if ((type != NV10TCL_RT_FORMAT_TYPE_LINEAR &&
		     type != NV10TCL_RT_FORMAT_TYPE_SWIZZLED) || !color || color > 0xa ||
		    val & ~0xf0fu)
			ERR(v, BAD_VALUE, "RT_FORMAT %#x is invalid", val);
		return;
	}
	case NV10TCL_RT_PITCH:
		if (val & 0x003f003f || !(val & 0xffff) || !(val >> 16))
			ERR(v, ALIGNMENT, "RT_PITCH %#x is not a multiple of 64", val);
		return;
	case NV10TCL_COLOR_OFFSET:
		check_rt_switch(v, "COLOR_OFFSET");
		if (val & 63)
			ERR(v, ALIGNMENT, "COLOR_OFFSET %#x is not 64-byte aligned", val);
		if (v->dev && val >= split)
			ERR(v, BANK_SPLIT, "colour buffer at %#x is in the depth bank (>= %#x)", val,
			    split);
		return;
	case NV10TCL_ZETA_OFFSET:
		check_rt_switch(v, "ZETA_OFFSET");
		if (val & 63)
			ERR(v, ALIGNMENT, "ZETA_OFFSET %#x is not 64-byte aligned", val);
		if (v->dev && val < split)
			ERR(v, BANK_SPLIT, "depth buffer at %#x is in the colour bank (< %#x)", val,
			    split);
		return;
	case NV10TCL_TX_OFFSET(0):
	case NV10TCL_TX_OFFSET(1):
		if (val & 127)
			ERR(v, ALIGNMENT, "TX_OFFSET[%u] %#x is not 128-byte aligned", unit, val);
		return;
	case NV10TCL_TX_FORMAT(0):
	case NV10TCL_TX_FORMAT(1):
		check_tex_format(v, val);
		return;
	case NV10TCL_TX_ENABLE(0):
	case NV10TCL_TX_ENABLE(1):
		if (val & 0x80000020)
			ERR(v, BAD_VALUE, "reserved TX_ENABLE bits set");
		return;
	case NV10TCL_TX_NPOT_PITCH(0):
	case NV10TCL_TX_NPOT_PITCH(1):
		if (val & 0xffff || !val || val >> 16 & 63)
			ERR(v, ALIGNMENT, "TX_NPOT_PITCH %#x is not a multiple of 64", val >> 16);
		return;
	case NV10TCL_TX_NPOT_SIZE(0):
	case NV10TCL_TX_NPOT_SIZE(1):
		if (val & 0xf801f800 || !(val & 0xffff) || !(val >> 16))
			ERR(v, BAD_VALUE, "RECT texture size %ux%u is odd or too large", val >> 16,
			    val & 0xffff);
		return;
	case NV10TCL_TX_FILTER(0):
	case NV10TCL_TX_FILTER(1):
		if ((val >> 24 & 0xf) - 1 > 5 || (val >> 28) - 1 > 1)
			ERR(v, BAD_VALUE, "TX_FILTER %#x has an invalid mode", val);
		return;
	case NV10TCL_RC_IN_ALPHA(0):
	case NV10TCL_RC_IN_ALPHA(1):
		check_combiner_inputs(v, val, "RC_IN_ALPHA");
		return;
	case NV10TCL_RC_IN_RGB(0):
	case NV10TCL_RC_IN_RGB(1):
		check_combiner_inputs(v, val, "RC_IN_RGB");
		return;
	case NV10TCL_RC_OUT_ALPHA(0):
	case NV10TCL_RC_OUT_ALPHA(1):
		check_combiner_output(v, val, false, (mthd - NV10TCL_RC_OUT_ALPHA(0)) / 4);
		return;
	case NV10TCL_RC_OUT_RGB(0):
	case NV10TCL_RC_OUT_RGB(1):
		check_combiner_output(v, val, true, (mthd - NV10TCL_RC_OUT_RGB(0)) / 4);
		return;
	case NV10TCL_RC_FINAL0:
		check_combiner_final(v, val, true);
		return;
	case NV10TCL_RC_FINAL1:
		check_combiner_final(v, val, false);
		return;
	case NV10TCL_FOG_MODE:
		if (val != NV10TCL_FOG_MODE_LINEAR && val >> 2 != NV10TCL_FOG_MODE_EXP >> 2)
			ERR(v, BAD_VALUE, "FOG_MODE %#x is invalid", val);
		return;
	case NV10TCL_FOG_COORD:
		if (val > 3)
			ERR(v, BAD_VALUE, "FOG_COORD %#x is invalid", val);
		return;
	case NV10TCL_ALPHA_FUNC_REF:
		if (val > 255)
			ERR(v, BAD_VALUE, "ALPHA_FUNC_REF %u exceeds 255", val);
		return;
	case NV10TCL_BLEND_EQUATION:
		if (val < NV_BLEND_EQ_ADD || val > NV_BLEND_EQ_REVERSE_SUBTRACT || val == 0x8009)
			ERR(v, BAD_VALUE, "BLEND_EQUATION %#x is invalid", val);
		return;
	case NV10TCL_COLOR_MASK:
		if (val & ~0x01010101u)
			ERR(v, BAD_VALUE, "COLOR_MASK %#x is invalid", val);
		return;
	case NV10TCL_SHADE_MODEL:
		if (val != NV10TCL_SHADE_MODEL_FLAT && val != NV10TCL_SHADE_MODEL_SMOOTH)
			ERR(v, BAD_VALUE, "SHADE_MODEL %#x is invalid", val);
		return;
	case NV10TCL_CULL_FACE:
		if (val != NV10TCL_CULL_FACE_FRONT && val != NV10TCL_CULL_FACE_BACK &&
		    val != NV10TCL_CULL_FACE_FRONT_AND_BACK)
			ERR(v, BAD_VALUE, "CULL_FACE %#x is invalid", val);
		return;
	case NV10TCL_FRONT_FACE:
		if (val != NV10TCL_FRONT_FACE_CW && val != NV10TCL_FRONT_FACE_CCW)
			ERR(v, BAD_VALUE, "FRONT_FACE %#x is invalid", val);
		return;
	case NV10TCL_ENABLED_LIGHTS:
		if (val > 0xffff)
			ERR(v, BAD_VALUE, "ENABLED_LIGHTS %#x is invalid", val);
		return;
	case NV10TCL_POINT_SIZE:
		if (val >= 0x200)
			ERR(v, BAD_VALUE, "POINT_SIZE %u is too large", val);
		return;
	case NV10TCL_VERTEX_BEGIN_END:
	case NV10TCL_VERTEX_BUFFER_BEGIN_END:
		if (val > NV10TCL_PRIM_POLYGON) {
			ERR(v, BAD_VALUE, "unknown primitive %u", val);
		} else if (val) {
			if (v->begin)
				ERR(v, BEGIN_END, "BEGIN inside BEGIN");
			v->begin = mthd;
			check_draw_state(v, mthd == NV10TCL_VERTEX_BUFFER_BEGIN_END);
		} else {
			if (v->begin != mthd)
				ERR(v, BEGIN_END, "END without a matching BEGIN");
			v->begin = 0;
		}
		v->nops = 0;
		return;
	case NV10TCL_VB_ELEMENT_U16:
	case NV10TCL_VB_ELEMENT_U32:
	case NV10TCL_VERTEX_BUFFER_DRAW_ARRAYS:
		if (!v->begin)
			ERR(v, BEGIN_END, "vertices outside BEGIN/END");
		if (mthd == NV10TCL_VB_ELEMENT_U16)
			check_fetch(v, CEL_MAX(val & 0xffff, val >> 16));
		else if (mthd == NV10TCL_VB_ELEMENT_U32)
			check_fetch(v, val);
		else
			check_fetch(v, (val & 0xffffff) + (val >> 24));
		return;
	default:
		break;
	}
	if (mthd >= NV10TCL_TX_GEN_MODE(0, 0) && mthd < NV10TCL_TX_GEN_MODE(2, 0)) {
		uint32_t coord = mthd >> 2 & 3;

		if (val != 0 && val != NV10TCL_TX_GEN_MODE_EYE_LINEAR &&
		    val != NV10TCL_TX_GEN_MODE_OBJECT_LINEAR &&
		    !(coord < 2 && val == NV10TCL_TX_GEN_MODE_SPHERE_MAP) &&
		    !(coord < 3 && (val == NV10TCL_TX_GEN_MODE_NORMAL_MAP ||
				    val == NV10TCL_TX_GEN_MODE_REFLECTION_MAP ||
				    val == NV10TCL_TX_GEN_MODE_EMBOSS_MAP)))
			ERR(v, BAD_VALUE, "texgen mode %#x is invalid for coordinate %u", val, coord);
	} else if (group >= 0 && mthd >= NV10TCL_VERTEX_ARRAY_OFFSET(0)) {
		if (mthd & 4) {
			check_vertex_format(v, (uint32_t)group, val);
		} else {
			if (val & 3)
				ERR(v, ALIGNMENT, "vertex array %d is not 4-byte aligned", group);
			if (val >= 0x10000000)
				ERR(v, OUT_OF_RANGE, "vertex array %d starts above 256 MiB", group);
		}
	}
}

static void check_2d(struct vctx *v, uint32_t subc, uint32_t mthd, uint32_t val)
{
	switch (subc << 16 | mthd) {
	case SUBCH_M2MF << 16 | NV03_M2MF_PITCH_IN:
	case SUBCH_M2MF << 16 | NV03_M2MF_PITCH_OUT:
		if (val > NV03_M2MF_PITCH_MAX)
			ERR(v, BAD_VALUE, "M2MF pitch %u is over 32767", val);
		return;
	case SUBCH_M2MF << 16 | NV03_M2MF_LINE_LENGTH_IN:
		if (val > NV03_M2MF_LINE_LENGTH_MAX)
			ERR(v, BAD_VALUE, "M2MF_LINE_LENGTH_IN %#x is over 0x3fffff", val);
		return;
	case SUBCH_M2MF << 16 | NV03_M2MF_LINE_COUNT:
		if (!val || val > NV03_M2MF_LINE_COUNT_MAX)
			ERR(v, BAD_VALUE, "M2MF_LINE_COUNT %u is not in 1..2047", val);
		return;
	case SUBCH_GDI << 16 | NV04_GDI_OPERATION:
	case SUBCH_BLIT << 16 | NV15_BLIT_OPERATION:
		if (val > 5)
			ERR(v, BAD_VALUE, "2D operation %u is invalid", val);
		return;
	case SUBCH_GDI << 16 | NV04_GDI_COLOR_FORMAT:
		if (val < 1 || val > 3)
			ERR(v, BAD_VALUE, "GDI_COLOR_FORMAT %u is invalid", val);
		return;
	case SUBCH_GDI << 16 | NV04_GDI_MONO_FORMAT:
		if (val < 1 || val > 2)
			ERR(v, BAD_VALUE, "GDI_MONO_FORMAT %u is invalid", val);
		return;
	case SUBCH_SURF2D << 16 | NV10_SURF2D_FORMAT:
		if (val < 1 || val > 0xb)
			ERR(v, BAD_VALUE, "SURF2D_FORMAT %#x is invalid", val);
		return;
	case SUBCH_SURF2D << 16 | NV10_SURF2D_PITCH:
		if (val & 0x001f001f || !(val & 0xffff) || !(val >> 16))
			ERR(v, ALIGNMENT, "SURF2D_PITCH %#x is not a multiple of 32", val);
		return;
	case SUBCH_SURF2D << 16 | NV10_SURF2D_OFFSET_SOURCE:
	case SUBCH_SURF2D << 16 | NV10_SURF2D_OFFSET_DESTIN:
		if (val & 31)
			ERR(v, ALIGNMENT, "2D surface offset %#x is not 32-byte aligned", val);
		return;
	default:
		return;
	}
}

static bool allowed_in_begin(uint32_t mthd)
{
	return (mthd >= NV10TCL_VERTEX_POS_3F_X && mthd < NV10TCL_VERTEX_ARRAY_VALIDATE) ||
	       mthd >= NV10TCL_VERTEX_BEGIN_END;
}

static void check_method(struct vctx *v, uint32_t subc, uint32_t mthd, uint32_t val)
{
	uint32_t index;
	int group;
	const struct method *m = find_method(subc, mthd, &index, &group);

	if (!m) {
		ERR(v, UNKNOWN_METHOD, "subchannel %u has no method %#06x", subc, mthd);
		return;
	}
	if (m == &host_reference) {
		/* nouveau's own fences use it, and our ring adds it after us. */
		ERR(v, BAD_VALUE, "SET_REFERENCE is reserved for the backend");
		return;
	}
	if (v->begin && (subc != SUBCH_3D || !allowed_in_begin(mthd)))
		ERR(v, BEGIN_END, "%s inside BEGIN/END", m->name);

	switch (m->kind) {
	case F32:
		if (!isfinite(cel_u2f(val)))
			ERR(v, BAD_VALUE, "%s[%u] is not a finite number", m->name, index);
		break;
	case BOOL:
		if (val > 1)
			ERR(v, BAD_VALUE, "%s %#x is not a boolean", m->name, val);
		break;
	case CMP:
		if (val >> 3 != NV_CMP_NEVER >> 3)
			ERR(v, BAD_VALUE, "%s %#x is not a comparison", m->name, val);
		break;
	case BLENDF:
		if (!valid_blend_factor(val))
			ERR(v, BAD_VALUE, "%s %#x is not a blend factor", m->name, val);
		break;
	case STENCILOP:
		if (!valid_stencil_op(val))
			ERR(v, BAD_VALUE, "%s %#x is not a stencil operation", m->name, val);
		break;
	default:
		break;
	}

	if (subc != SUBCH_3D) {
		check_2d(v, subc, mthd, val);
		return;
	}
	if (mthd < 0x1000) {
		v->regs->val[mthd / 4] = val;
		v->regs->set[mthd / 4] = 1;
		note_texcoord(v, mthd);
	}
	if (mthd == NV10TCL_NOP)
		v->nops++;
	else
		check_3d(v, mthd, val, group);
}

bool cel_validate_pushbuf(const cel_device *dev, const uint32_t *dw, size_t n, cel_validation *out)
{
	return cel_validate_stream(dev, dw, n, NULL, out);
}

bool cel_validate_stream(const cel_device *dev, const uint32_t *dw, size_t n,
			 struct cel_regs *regs, cel_validation *out)
{
	struct cel_regs none = { 0 };
	cel_validation scratch;
	struct vctx v = { .dev = dev, .out = out ? out : &scratch, .regs = regs ? regs : &none };
	size_t i = 0;

	*v.out = (cel_validation){ 0 };
	while (i < n) {
		uint32_t h = dw[i], count, subc, mthd;

		v.pos = (uint32_t)i;
		if (NV06C_IS_JUMP(h)) {
			ERR(&v, MALFORMED, "jumps are reserved for the pushbuffer ring");
			i++;
			continue;
		}
		if (!NV06C_IS_METHOD(h)) {
			ERR(&v, MALFORMED, "%#010x is not a packet header", h);
			break;	/* no way to resynchronise */
		}
		count = NV06C_METHOD_COUNT(h);
		subc = NV06C_METHOD_SUBC(h);
		mthd = NV06C_METHOD_ADDR(h);
		if (count > n - i - 1) {
			ERR(&v, MALFORMED, "packet of %u dwords is cut off", count);
			break;
		}
		for (i++; count; count--, i++) {
			v.pos = (uint32_t)i;
			if (mthd > 0x1ffc) {
				ERR(&v, MALFORMED, "packet runs past the last method");
				i += count;
				break;
			}
			check_method(&v, subc, mthd, dw[i]);
			if (!NV06C_METHOD_IS_NONINC(h))
				mthd += 4;
		}
	}
	if (v.begin) {
		v.pos = (uint32_t)n;
		ERR(&v, BEGIN_END, "stream ends inside BEGIN/END");
	}
	return !v.out->errors;
}
