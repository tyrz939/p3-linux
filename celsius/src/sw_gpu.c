/* SPDX-License-Identifier: MIT */
/* Simulated PFIFO and PGRAPH front end: packets, 2D engines, vertex input. */
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>

#include "sw.h"

static void fault(struct sw_gpu *g, const char *fmt, ...) CEL_PRINTF(2, 3);

static void fault(struct sw_gpu *g, const char *fmt, ...)
{
	va_list ap;

	if (g->fault[0])
		return;
	va_start(ap, fmt);
	vsnprintf(g->fault, sizeof(g->fault), fmt, ap);
	va_end(ap);
}

static const uint32_t *get_swizzle(void *priv, uint32_t lw, uint32_t lh, bool y)
{
	struct sw_gpu *g = priv;
	uint32_t **slot = &g->swizzle[lw][lh][y];
	uint32_t n = 1u << (y ? lh : lw);

	if (!*slot) {
		*slot = malloc(n * sizeof(**slot));
		for (uint32_t i = 0; *slot && i < n; i++)
			(*slot)[i] = cel_swizzle_offset(y ? 0 : i, y ? i : 0, 1u << lw, 1u << lh);
	}
	return *slot;
}

void sw_gpu_init(struct sw_gpu *g, struct sw_mem vram, struct sw_mem agp)
{
	memset(g, 0, sizeof(*g));
	g->vram = vram;
	g->agp = agp;
	g->raster.swizzle = get_swizzle;
	g->raster.swizzle_priv = g;
}

void sw_gpu_fini(struct sw_gpu *g)
{
	for (int i = 0; i < 12; i++)
		for (int j = 0; j < 12; j++)
			for (int k = 0; k < 2; k++)
				free(g->swizzle[i][j][k]);
}

static const struct sw_mem *dma_object(struct sw_gpu *g, uint32_t handle)
{
	if (handle == NV11_HANDLE_DMA_VRAM)
		return &g->vram;
	if (handle == NV11_HANDLE_DMA_AGP)
		return &g->agp;
	fault(g, "handle %#x is not a DMA object", handle);
	return NULL;
}

/* =============================================================== 2D engines */

/* Pointer to rows y .. y+h-1 of a pitch-linear surface if they are in memory. */
static uint8_t *surface(struct sw_gpu *g, uint32_t dma, uint32_t offset, uint32_t pitch,
			uint32_t cpp, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	const struct sw_mem *mem = dma_object(g, dma);
	uint64_t start, end;

	if (!mem)
		return NULL;
	start = offset + (uint64_t)y * pitch + (uint64_t)x * cpp;
	end = start + (uint64_t)(h - 1) * pitch + (uint64_t)w * cpp;
	if (end > mem->size) {
		fault(g, "2D access at %#llx leaves memory", (unsigned long long)end);
		return NULL;
	}
	return mem->p + start;
}

static uint32_t surf2d_cpp(struct sw_gpu *g)
{
	switch (g->surf2d[NV10_SURF2D_FORMAT / 4]) {
	case NV10_SURF2D_FORMAT_Y8:
		return 1;
	case NV10_SURF2D_FORMAT_R5G6B5:
		return 2;
	case NV10_SURF2D_FORMAT_A8R8G8B8:
	case NV10_SURF2D_FORMAT_Y32:
		return 4;
	default:
		fault(g, "2D surface format %#x is not supported",
		      g->surf2d[NV10_SURF2D_FORMAT / 4]);
		return 0;
	}
}

/* Any of the 256 three-operand raster operations; bit P<<2|S<<1|D of rop. */
static uint32_t rop3(uint32_t rop, uint32_t p, uint32_t s, uint32_t d)
{
	uint32_t out = 0;

	for (int i = 0; i < 8; i++)
		if (rop >> i & 1)
			out |= (i & 4 ? p : ~p) & (i & 2 ? s : ~s) & (i & 1 ? d : ~d);
	return out;
}

static void gdi_rect(struct sw_gpu *g, uint32_t point, uint32_t size)
{
	uint32_t x = point >> 16, y = point & 0xffff, w = size >> 16, h = size & 0xffff;
	uint32_t pitch = g->surf2d[NV10_SURF2D_PITCH / 4] >> 16, cpp = surf2d_cpp(g);
	uint32_t op = g->gdi[NV04_GDI_OPERATION / 4], color = g->gdi[NV04_GDI_COLOR1_A / 4];
	const uint32_t *pat = g->pattern;
	uint8_t *row;

	if (!w || !h || !cpp)
		return;
	if (g->gdi[NV04_GDI_SET_SURFACE / 4] != NV11_HANDLE_SURF2D) {
		fault(g, "GDI rectangle without a surface object");
		return;
	}
	row = surface(g, g->surf2d[NV10_SURF2D_DMA_DESTIN / 4],
		      g->surf2d[NV10_SURF2D_OFFSET_DESTIN / 4], pitch, cpp, x, y, w, h);
	if (!row)
		return;
	for (uint32_t j = 0; j < h; j++, row += pitch) {
		uint32_t bits = pat[((y + j) & 4 ? NV04_PATTERN_MONO_PATTERN1 :
						 NV04_PATTERN_MONO_PATTERN0) / 4] >>
				8 * ((y + j) & 3) & 0xff;

		for (uint32_t i = 0; i < w; i++) {
			uint32_t v = color, d = 0;

			if (op != NV04_2D_OPERATION_SRCCOPY) {
				bool one = bits >> ((x + i) & 7) & 1;

				memcpy(&d, row + i * cpp, cpp);
				v = rop3(g->rop, pat[(one ? NV04_PATTERN_MONO_COLOR1 :
							    NV04_PATTERN_MONO_COLOR0) / 4], v, d);
			}
			if (cpp == 4)
				((uint32_t *)row)[i] = v;
			else if (cpp == 2)
				((uint16_t *)row)[i] = (uint16_t)v;
			else
				row[i] = (uint8_t)v;
		}
	}
}

/* Row copy that tolerates overlap in either direction. */
static void copy_rows(uint8_t *dst, uint32_t dst_pitch, const uint8_t *src, uint32_t src_pitch,
		      uint32_t bytes, uint32_t rows)
{
	if ((uintptr_t)dst <= (uintptr_t)src) {
		for (uint32_t i = 0; i < rows; i++)
			memmove(dst + (size_t)i * dst_pitch, src + (size_t)i * src_pitch, bytes);
	} else {
		for (uint32_t i = rows; i--;)
			memmove(dst + (size_t)i * dst_pitch, src + (size_t)i * src_pitch, bytes);
	}
}

static void blit(struct sw_gpu *g, uint32_t size)
{
	uint32_t in = g->blit[NV15_BLIT_POINT_IN / 4], out = g->blit[NV15_BLIT_POINT_OUT / 4];
	uint32_t w = size & 0xffff, h = size >> 16, cpp = surf2d_cpp(g);
	uint32_t pitch = g->surf2d[NV10_SURF2D_PITCH / 4];
	uint8_t *src, *dst;

	if (!w || !h || !cpp)
		return;
	if (g->blit[NV15_BLIT_SET_SURFACE / 4] != NV11_HANDLE_SURF2D ||
	    g->blit[NV15_BLIT_OPERATION / 4] != NV04_2D_OPERATION_SRCCOPY) {
		fault(g, "blit without a surface object or with an unsupported operation");
		return;
	}
	src = surface(g, g->surf2d[NV10_SURF2D_DMA_SOURCE / 4],
		      g->surf2d[NV10_SURF2D_OFFSET_SOURCE / 4], pitch & 0xffff, cpp, in & 0xffff,
		      in >> 16, w, h);
	dst = surface(g, g->surf2d[NV10_SURF2D_DMA_DESTIN / 4],
		      g->surf2d[NV10_SURF2D_OFFSET_DESTIN / 4], pitch >> 16, cpp, out & 0xffff,
		      out >> 16, w, h);
	if (src && dst)
		copy_rows(dst, pitch >> 16, src, pitch & 0xffff, w * cpp, h);
}

static void m2mf_copy(struct sw_gpu *g)
{
	const uint32_t *m = g->m2mf;
	uint32_t bytes = m[NV03_M2MF_LINE_LENGTH_IN / 4], lines = m[NV03_M2MF_LINE_COUNT / 4];
	uint32_t src_pitch = m[NV03_M2MF_PITCH_IN / 4], dst_pitch = m[NV03_M2MF_PITCH_OUT / 4];
	uint8_t *src, *dst;

	if (m[NV03_M2MF_DMA_NOTIFY / 4] != NV11_HANDLE_DMA_NOTIFY) {
		fault(g, "M2MF without a notifier");
		return;
	}
	if (src_pitch > NV03_M2MF_PITCH_MAX || dst_pitch > NV03_M2MF_PITCH_MAX ||
	    bytes > NV03_M2MF_LINE_LENGTH_MAX || lines > NV03_M2MF_LINE_COUNT_MAX) {
		fault(g, "M2MF transfer of %u x %u, pitch %u -> %u, is too large", bytes, lines,
		      src_pitch, dst_pitch);
		return;
	}
	if (!bytes || !lines)
		return;
	src = surface(g, m[NV03_M2MF_DMA_IN / 4], m[NV03_M2MF_OFFSET_IN / 4], src_pitch, 1, 0, 0,
		      bytes, lines);
	dst = surface(g, m[NV03_M2MF_DMA_OUT / 4], m[NV03_M2MF_OFFSET_OUT / 4], dst_pitch, 1, 0, 0,
		      bytes, lines);
	if (src && dst)
		copy_rows(dst, dst_pitch, src, src_pitch, bytes, lines);
}

/* ======================================================== vertex assembly */

static void begin(struct sw_gpu *g, uint32_t prim)
{
	const struct sw_mem *mem = NULL;
	const char *err;

	if (g->prim) {
		fault(g, "BEGIN inside BEGIN");
		return;
	}
	if (prim > NV10TCL_PRIM_POLYGON) {
		fault(g, "unknown primitive %u", prim);
		return;
	}
	g->prim = prim;
	g->num_verts = 0;
	for (size_t i = 0; i < CEL_ARRAY_SIZE(g->cache); i++)
		g->cache[i].index = 0;

	for (uint32_t i = 0; i < CEL_NUM_ATTRS; i++) {
		uint32_t offset = g->reg[NV10TCL_VERTEX_ARRAY_OFFSET(i) / 4];
		uint32_t f = g->reg[NV10TCL_VERTEX_ARRAY_FORMAT(i) / 4], size;
		struct sw_array *a = &g->array[i];

		a->type = f & 0xf;
		a->fields = CEL_MIN(f >> 4 & 0xf, 4u);
		a->stride = f >> 8 & 0xff;
		if (!a->fields)
			continue;
		if (!mem)
			mem = dma_object(g, g->reg[NV10TCL_DMA_VTXBUF / 4]);
		if (!mem)
			return;
		size = a->type == NV10TCL_VTXFMT_TYPE_F32 ? a->fields * 4 :
		       a->type == NV10TCL_VTXFMT_TYPE_S16 ? a->fields * 2 : 4;
		if (offset > mem->size || size > mem->size - offset) {
			fault(g, "vertex array %u lies outside memory", i);
			return;
		}
		a->base = mem->p + offset;
		a->max_index = a->stride ? (mem->size - offset - size) / a->stride : ~0u;
	}
	sw_tnl_begin(&g->tnl, g->reg, g->eye_w_from_mv0);
	err = sw_raster_begin(&g->raster, g->reg, &g->vram, &g->agp);
	if (err)
		fault(g, "%s", err);
}

static void triangle(struct sw_gpu *g, int a, int b, int c, int flat)
{
	sw_raster_triangle(&g->raster, &g->vert[a], &g->vert[b], &g->vert[c], &g->vert[flat]);
}

static void line(struct sw_gpu *g, int a, int b)
{
	sw_raster_line(&g->raster, &g->vert[a], &g->vert[b],
		       (float)g->reg[NV10TCL_LINE_WIDTH / 4] / 8);
}

/* vert[0..3] hold what the primitive still needs; n is the vertex number. */
static void assemble(struct sw_gpu *g, const struct sw_vertex *v)
{
	struct sw_vertex *q = g->vert;
	uint32_t n = g->num_verts++;

	switch (g->prim) {
	case NV10TCL_PRIM_POINTS:
		sw_raster_point(&g->raster, v, (float)g->reg[NV10TCL_POINT_SIZE / 4] / 8);
		break;
	case NV10TCL_PRIM_LINES:
		q[n & 1] = *v;
		if (n & 1)
			line(g, 0, 1);
		break;
	case NV10TCL_PRIM_LINE_LOOP:
	case NV10TCL_PRIM_LINE_STRIP:
		if (!n)
			q[2] = *v;	/* end() closes a loop with it */
		q[1] = *v;
		if (n)
			line(g, 0, 1);
		q[0] = *v;
		break;
	case NV10TCL_PRIM_TRIANGLES:
		q[n % 3] = *v;
		if (n % 3 == 2)
			triangle(g, 0, 1, 2, 2);
		break;
	case NV10TCL_PRIM_TRIANGLE_STRIP: {
		/* The slot order keeps every other triangle's winding right. */
		int cur = (int)(n % 3), p1 = (cur + 2) % 3, p2 = (cur + 1) % 3;

		q[cur] = *v;
		if (n >= 2 && !(n & 1))
			triangle(g, p2, p1, cur, cur);
		else if (n >= 2)
			triangle(g, p1, p2, cur, cur);
		break;
	}
	case NV10TCL_PRIM_TRIANGLE_FAN:
	case NV10TCL_PRIM_POLYGON:
		q[n ? 2 : 0] = *v;
		if (n >= 2)
			triangle(g, 0, 1, 2, g->prim == NV10TCL_PRIM_POLYGON ? 0 : 2);
		if (n)
			q[1] = *v;
		break;
	case NV10TCL_PRIM_QUADS:
		q[n & 3] = *v;
		if ((n & 3) == 3) {
			triangle(g, 0, 1, 2, 3);
			triangle(g, 0, 2, 3, 3);
		}
		break;
	default:	/* quad strip: 0 1 3 2 */
		q[n < 2 ? n : 2 + (n & 1)] = *v;
		if (n >= 3 && n & 1) {
			triangle(g, 0, 1, 3, 3);
			triangle(g, 0, 3, 2, 3);
			q[0] = q[2];
			q[1] = q[3];
		}
		break;
	}
}

static void end(struct sw_gpu *g)
{
	if (g->prim == NV10TCL_PRIM_LINE_LOOP && g->num_verts > 2)
		line(g, 0, 2);
	g->prim = 0;
}

static float snorm16(int16_t v)
{
	return CEL_MAX((float)v / 32767.0f, -1.0f);
}

static void fetch_attr(const struct sw_array *a, uint32_t attr, uint32_t index, float out[4])
{
	const uint8_t *p = a->base + (size_t)index * a->stride;

	out[0] = out[1] = out[2] = 0;
	out[3] = 1;
	switch (a->type) {
	case NV10TCL_VTXFMT_TYPE_F32:
		memcpy(out, p, a->fields * sizeof(float));
		break;
	case NV10TCL_VTXFMT_TYPE_S16: {
		int16_t v[4];

		memcpy(v, p, a->fields * sizeof(v[0]));
		for (uint32_t i = 0; i < a->fields; i++)
			out[i] = attr == CEL_ATTR_NORMAL ? snorm16(v[i]) : (float)v[i];
		break;
	}
	default: {
		bool bgra = a->type == NV10TCL_VTXFMT_TYPE_B8G8R8A8_UNORM;

		for (uint32_t i = 0; i < a->fields; i++)
			out[bgra && i < 3 ? 2 - i : i] = (float)p[i] / 255.0f;
	}
	}
}

static void array_vertex(struct sw_gpu *g, uint32_t index)
{
	size_t slot = index % CEL_ARRAY_SIZE(g->cache);

	if (!g->prim) {
		fault(g, "vertex index outside BEGIN/END");
		return;
	}
	if (g->fault[0])
		return;
	if (!g->array[CEL_ATTR_POS].fields) {
		fault(g, "array draw without positions");
		return;
	}
	if (g->cache[slot].index != index + 1) {
		for (uint32_t i = 0; i < CEL_NUM_ATTRS; i++) {
			if (!g->array[i].fields)
				continue;
			if (index > g->array[i].max_index) {
				fault(g, "vertex %u of array %u lies outside memory", index, i);
				return;
			}
			fetch_attr(&g->array[i], i, index, g->current.v[i]);
		}
		sw_tnl_run(&g->tnl, &g->current, &g->cache[slot].v);
		g->cache[slot].index = index + 1;
	}
	assemble(g, &g->cache[slot].v);
}

static void inline_vertex(struct sw_gpu *g)
{
	struct sw_vertex v;

	if (!g->prim) {
		fault(g, "inline vertex outside BEGIN/END");
		return;
	}
	if (g->fault[0])
		return;
	sw_tnl_run(&g->tnl, &g->current, &v);
	assemble(g, &v);
}

/* Immediate-mode attribute methods, 0x0c00..0x0ce4. */
static void inline_attribute(struct sw_gpu *g, uint32_t mthd, uint32_t v)
{
	static const struct {
		uint16_t base;
		uint8_t count, attr;
	} f32[] = {
		{ NV10TCL_VERTEX_POS_3F_X, 3, CEL_ATTR_POS },
		{ NV10TCL_VERTEX_POS_4F_X, 4, CEL_ATTR_POS },
		{ NV10TCL_VERTEX_NOR_3F_X, 3, CEL_ATTR_NORMAL },
		{ NV10TCL_VERTEX_COL_4F_R, 4, CEL_ATTR_COLOR },
		{ NV10TCL_VERTEX_COL_3F_R, 3, CEL_ATTR_COLOR },
		{ NV10TCL_VERTEX_COL2_3F_R, 3, CEL_ATTR_COLOR2 },
		{ NV10TCL_VERTEX_TX0_2F_S, 2, CEL_ATTR_TEX0 },
		{ NV10TCL_VERTEX_TX0_4F_S, 4, CEL_ATTR_TEX0 },
		{ NV10TCL_VERTEX_TX1_2F_S, 2, CEL_ATTR_TEX1 },
		{ NV10TCL_VERTEX_TX1_4F_S, 4, CEL_ATTR_TEX1 },
		{ NV10TCL_VERTEX_FOG_1F, 1, CEL_ATTR_FOG },
		{ NV10TCL_VERTEX_WGH_1F, 1, CEL_ATTR_WEIGHT },
	};
	const int16_t lo = (int16_t)(v & 0xffff), hi = (int16_t)(v >> 16);

	for (size_t i = 0; i < CEL_ARRAY_SIZE(f32); i++) {
		uint32_t c = (mthd - f32[i].base) / 4;
		float *a = g->current.v[f32[i].attr];

		if (mthd < f32[i].base || c >= f32[i].count)
			continue;
		a[c] = cel_u2f(v);
		if (c == (uint32_t)f32[i].count - 1) {
			if (c < 2 && f32[i].attr != CEL_ATTR_FOG && f32[i].attr != CEL_ATTR_WEIGHT)
				a[2] = 0;
			if (c < 3)
				a[3] = 1;
			if (f32[i].attr == CEL_ATTR_POS)
				inline_vertex(g);
		}
		return;
	}

	switch (mthd) {
	case NV10TCL_VERTEX_COL_4UB:
	case NV10TCL_VERTEX_COL2_3UB: {
		float *a = g->current.v[mthd == NV10TCL_VERTEX_COL_4UB ? CEL_ATTR_COLOR :
								       CEL_ATTR_COLOR2];

		for (int i = 0; i < 4; i++)
			a[i] = (float)(v >> 8 * i & 0xff) / 255.0f;
		break;
	}
	case NV10TCL_VERTEX_NOR_3I_XY:
		g->current.v[CEL_ATTR_NORMAL][0] = snorm16(lo);
		g->current.v[CEL_ATTR_NORMAL][1] = snorm16(hi);
		break;
	case NV10TCL_VERTEX_NOR_3I_XY + 4:
		g->current.v[CEL_ATTR_NORMAL][2] = snorm16(lo);
		break;
	case NV10TCL_VERTEX_TX0_2S:
	case NV10TCL_VERTEX_TX0_4S:
	case NV10TCL_VERTEX_TX1_2S:
	case NV10TCL_VERTEX_TX1_4S: {
		float *a = g->current.v[mthd < NV10TCL_VERTEX_TX1_2F_S ? CEL_ATTR_TEX0 :
								       CEL_ATTR_TEX1];

		a[0] = lo;
		a[1] = hi;
		a[2] = 0;
		a[3] = 1;
		break;
	}
	case NV10TCL_VERTEX_TX0_4S + 4:
	case NV10TCL_VERTEX_TX1_4S + 4: {
		float *a = g->current.v[mthd < NV10TCL_VERTEX_TX1_2F_S ? CEL_ATTR_TEX0 :
								       CEL_ATTR_TEX1];

		a[2] = lo;
		a[3] = hi;
		break;
	}
	default:
		break;
	}
}

/* ======================================================== method dispatch */

static void method_3d(struct sw_gpu *g, uint32_t mthd, uint32_t v)
{
	g->reg[mthd / 4] = v;
	switch (mthd) {
	case NV10TCL_VERTEX_BEGIN_END:
	case NV10TCL_VERTEX_BUFFER_BEGIN_END:
		if (v)
			begin(g, v);
		else
			end(g);
		return;
	case NV10TCL_VERTEX_BUFFER_DRAW_ARRAYS:
		for (uint32_t i = 0; i <= v >> 24; i++)
			array_vertex(g, (v & 0xffffff) + i);
		return;
	case NV10TCL_VB_ELEMENT_U16:
		array_vertex(g, v & 0xffff);
		array_vertex(g, v >> 16);
		return;
	case NV10TCL_VB_ELEMENT_U32:
		array_vertex(g, v);
		return;
	default:
		if (mthd >= NV10TCL_VERTEX_POS_3F_X && mthd <= NV10TCL_VERTEX_WGH_1F)
			inline_attribute(g, mthd, v);
		else if (g->prim)
			fault(g, "method %#06x inside BEGIN/END", mthd);
	}
}

static void store(uint32_t *regs, size_t n, uint32_t mthd, uint32_t v)
{
	if (mthd / 4 < n)
		regs[mthd / 4] = v;
}

static void method(struct sw_gpu *g, uint32_t subc, uint32_t mthd, uint32_t v)
{
	if (mthd == NV06C_SET_OBJECT) {
		g->object[subc] = v;
		return;
	}
	if (mthd == NV06E_SET_REFERENCE) {
		g->reference = v;
		return;
	}
	switch (g->object[subc]) {
	case NV11_HANDLE_3D:
		method_3d(g, mthd, v);
		break;
	case NV11_HANDLE_SURF2D:
		store(g->surf2d, CEL_ARRAY_SIZE(g->surf2d), mthd, v);
		break;
	case NV11_HANDLE_GDI:
		store(g->gdi, CEL_ARRAY_SIZE(g->gdi), mthd, v);
		if (mthd >= NV04_GDI_RECT_POINT(0) && mthd < NV04_GDI_RECT_POINT(32) && mthd & 4)
			gdi_rect(g, g->gdi[mthd / 4 - 1], v);
		break;
	case NV11_HANDLE_BLIT:
		store(g->blit, CEL_ARRAY_SIZE(g->blit), mthd, v);
		if (mthd == NV15_BLIT_SIZE)
			blit(g, v);
		break;
	case NV11_HANDLE_M2MF:
		store(g->m2mf, CEL_ARRAY_SIZE(g->m2mf), mthd, v);
		if (mthd == NV03_M2MF_BUF_NOTIFY)
			m2mf_copy(g);
		break;
	case NV11_HANDLE_PATTERN:
		store(g->pattern, CEL_ARRAY_SIZE(g->pattern), mthd, v);
		break;
	case NV11_HANDLE_ROP:
		if (mthd == NV03_ROP_ROP)
			g->rop = v;
		break;
	default:
		fault(g, "method %#06x on subchannel %u, which has no object", mthd, subc);
	}
}

uint32_t sw_gpu_run(struct sw_gpu *g, const struct sw_mem *push, uint32_t get, uint32_t put)
{
	while (get != put && !g->fault[0]) {
		uint32_t h, count, subc, mthd;

		if (get & 3 || get >= push->size) {
			fault(g, "pushbuffer fetch at %#x is outside its DMA object", get);
			break;
		}
		memcpy(&h, push->p + get, 4);
		get += 4;
		if (NV06C_IS_JUMP(h)) {
			get = NV06C_JUMP_OFFSET(h);
			continue;
		}
		if (!NV06C_IS_METHOD(h)) {
			fault(g, "%#010x at %#x is not a packet header", h, get - 4);
			break;
		}
		count = NV06C_METHOD_COUNT(h);
		subc = NV06C_METHOD_SUBC(h);
		mthd = NV06C_METHOD_ADDR(h);
		if (count * 4 > push->size - get) {
			fault(g, "packet at %#x runs out of its DMA object", get - 4);
			break;
		}
		for (; count; count--, get += 4) {
			uint32_t v;

			memcpy(&v, push->p + get, 4);
			method(g, subc, mthd & 0x1ffc, v);
			if (!NV06C_METHOD_IS_NONINC(h))
				mthd += 4;
		}
	}
	return get;
}
