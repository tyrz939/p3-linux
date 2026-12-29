/* SPDX-License-Identifier: MIT */
/* Command buffers: dynamic state, draws and 2D operations. */
#include <math.h>
#include <stdlib.h>

#include "internal.h"

enum dirty {
	DIRTY_TARGET = 1 << 0,
	DIRTY_VIEWPORT = 1 << 1,
	DIRTY_SCISSOR = 1 << 2,
	DIRTY_MV0 = 1 << 3,
	DIRTY_MV1 = 1 << 4,
	DIRTY_PROJ = 1 << 5,
	DIRTY_TEX0 = 1 << 6,
	DIRTY_TEX1 = 1 << 7,
	DIRTY_PLANES0 = 1 << 8,
	DIRTY_PLANES1 = 1 << 9,
	DIRTY_WEIGHTING = 1 << 10,
	DIRTY_LIGHTS = 1 << 11,
	DIRTY_FOG = 1 << 12,
	DIRTY_ARRAYS = 1 << 13,
	DIRTY_INV_MV0 = 1 << 14,	/* wait for a draw that needs normals */
	DIRTY_INV_MV1 = 1 << 15,
	DIRTY_MATERIAL = 1 << 16,
	DIRTY_AMBIENT = 1 << 17,
	DIRTY_TEX_ADDR = 1 << 18,	/* textures may have moved since cel_bind() */
	DIRTY_ALL = (1 << 19) - 1,
	/* Only cleared where they are emitted, since not every draw does that. */
	DIRTY_LAZY = DIRTY_LIGHTS | DIRTY_ARRAYS | DIRTY_INV_MV0 | DIRTY_INV_MV1 |
		     DIRTY_MATERIAL | DIRTY_AMBIENT,
};

struct rect {
	int x, y, w, h;
};

struct array {
	cel_buffer *buf;	/* NULL = constant */
	uint32_t offset, stride, format;
};

/* Contents of the render target registers. */
struct rt_regs {
	uint32_t format;	/* 0 = unknown */
	uint32_t pitch, color, zeta;
	bool has_zeta;
};

struct check {
	struct cel_regs regs;		/* set by the streams since the last submit */
	cel_validation last;
};

struct cel_cmdbuf {
	cel_device *dev;
	struct cel_stream s;
	uint32_t dirty;
	uint32_t dirty_const;	/* bit per attribute: hardware's current value is stale */

	/*
	 * Streams build on the registers that the one before left behind: after
	 * cel_flush() on all of them, after cel_submit() on the render target.
	 * That holds while dev->hw_serial still has the value of our last stream.
	 */
	uint32_t hw_serial;
	bool continued;			/* follows a cel_flush() */
	struct rt_regs rt;		/* at this point of the stream */
	struct rt_regs rt_inherited;	/* what a draw took over, format 0 = nothing */
	bool rt_emitted;		/* by this stream */

	cel_target *target;
	bool bound;
	struct cel_state_info state;	/* copied: the state may be freed */
	struct rect viewport, scissor;
	float near, far;

	cel_mat4 mat[5];
	enum cel_tx_form tx_form[2];	/* as last emitted */
	cel_mat4 planes[2];
	bool weighting;

	cel_light light[8];
	uint32_t num_lights;
	float scene_ambient[3];
	cel_material material;
	uint32_t light_cm;		/* color_material of the last lit state */
	struct {
		bool valid;
		float shininess, k[6];
	} power;			/* a cache; survives resets */
	cel_fog fog;

	struct array array[CEL_NUM_ATTRS];
	float constant[CEL_NUM_ATTRS][4];
	bool imm_active;
	cel_prim imm_prim;
	struct check *check;		/* with desc.validate, else NULL */
	uint32_t imm_count;
};

/* ------------------------------------------------------------ lifecycle */

/* Worst case for everything flush_draw() can emit. */
#define FLUSH_DWORDS 768

static bool fail(cel_cmdbuf *cb, int err, const char *msg)
{
	if (!cb->s.err) {
		cb->s.err = err;
		cel_set_error(cb->dev, err, "%s", msg);
	}
	return false;
}

static void reset_state(cel_cmdbuf *cb)
{
	static const float constant[CEL_NUM_ATTRS][4] = {
		[CEL_ATTR_COLOR] = { 1, 1, 1, 1 },
		[CEL_ATTR_TEX0] = { 0, 0, 0, 1 },
		[CEL_ATTR_TEX1] = { 0, 0, 0, 1 },
		[CEL_ATTR_NORMAL] = { 0, 0, 1, 0 },
		[CEL_ATTR_WEIGHT] = { 1, 0, 0, 0 },
	};
	struct cel_stream s = cb->s;
	cel_device *dev = cb->dev;

	*cb = (cel_cmdbuf){ .dev = dev, .s = s, .power = cb->power, .check = cb->check };
	if (cb->check)
		cb->check->regs = (struct cel_regs){ 0 };
	cb->s.n = 0;
	cb->s.num_reloc = 0;
	cb->s.err = 0;
	cb->dirty = DIRTY_ALL;
	cb->dirty_const = (1u << CEL_NUM_ATTRS) - 1;
	for (size_t i = 0; i < CEL_ARRAY_SIZE(cb->mat); i++)
		cel_mat4_identity(&cb->mat[i]);
	cel_mat4_identity(&cb->planes[0]);
	cel_mat4_identity(&cb->planes[1]);
	memcpy(cb->constant, constant, sizeof(constant));
	cb->far = 1;
	cb->material = (cel_material){
		.ambient = { 1, 1, 1 }, .diffuse = { 1, 1, 1, 1 }, .shininess = 1,
	};
}

int cel_cmdbuf_create(cel_device *dev, cel_cmdbuf **out)
{
	cel_cmdbuf *cb = calloc(1, sizeof(*cb));

	*out = NULL;
	if (!cb)
		return -ENOMEM;
	cb->dev = dev;
	if (dev->desc.validate)
		cb->check = calloc(1, sizeof(*cb->check));
	reset_state(cb);
	if ((dev->desc.validate && !cb->check) || !cel_stream_reserve(&cb->s, 16384)) {
		cel_cmdbuf_destroy(cb);
		return -ENOMEM;
	}
	*out = cb;
	return 0;
}

void cel_cmdbuf_destroy(cel_cmdbuf *cb)
{
	if (!cb)
		return;
	cel_stream_free(&cb->s);
	free(cb->check);
	free(cb);
}

void cel_cmdbuf_reset(cel_cmdbuf *cb)
{
	reset_state(cb);
}

int cel_cmdbuf_error(const cel_cmdbuf *cb)
{
	return cb->s.err;
}

const cel_validation *cel_cmdbuf_validation(const cel_cmdbuf *cb)
{
	return cb->check ? &cb->check->last : NULL;
}

const uint32_t *cel_cmdbuf_words(const cel_cmdbuf *cb, size_t *num_dwords)
{
	*num_dwords = cb->s.n;
	return cb->s.dw;
}

/* Has another command buffer been submitted since our last stream? */
static bool hw_changed(const cel_cmdbuf *cb)
{
	return cb->hw_serial != cb->dev->hw_serial;
}

static void begin_rt(struct cel_stream *s, const struct rt_regs *rt)
{
	/*
	 * NV11 misbehaves if the surface offsets change while primitives are
	 * still in the pipe. Six separate NOPs drain it.
	 */
	for (int i = 0; i < 6; i++)
		cs_set(s, SUBCH_3D, NV10TCL_NOP, 0);
	cs_mthd(s, SUBCH_3D, NV10TCL_RT_FORMAT, rt->has_zeta ? 4 : 3);
	cs_out(s, rt->format);
	cs_out(s, rt->pitch);
}

/* Put back the render target this stream counts on. */
static int restore_rt(cel_cmdbuf *cb)
{
	const struct rt_regs *rt = &cb->rt_inherited;
	uint32_t dw[17];
	struct cel_stream s = { .dw = dw, .cap = CEL_ARRAY_SIZE(dw) };

	begin_rt(&s, rt);
	cs_out(&s, rt->color);
	if (rt->has_zeta)
		cs_out(&s, rt->zeta);
	return cel_device_submit(cb->dev, &s, NULL);
}

/* Send the stream off, unfenced if fence is NULL. */
static int send(cel_cmdbuf *cb, uint32_t *fence)
{
	cel_device *dev = cb->dev;
	int err;

	if (cb->imm_active)
		fail(cb, -EINVAL, "submit or flush inside cel_imm_begin/end");
	if (!cb->s.err && dev->desc.validate) {
		const cel_validation *v = &cb->check->last;

		if (!cel_validate_stream(dev, cb->s.dw, cb->s.n, &cb->check->regs, &cb->check->last)) {
			for (uint32_t i = 0; i < v->num_issues; i++) {
				if (v->issue[i].warning)
					continue;
				cel_set_error(dev, -EINVAL, "dword %u: %s", v->issue[i].dword,
					      v->issue[i].text);
				break;
			}
			cb->s.err = -EINVAL;
		}
	}
	if (cb->s.n && cb->continued && hw_changed(cb))
		fail(cb, -EBUSY, "another command buffer was submitted after cel_flush()");
	if (cb->s.err) {
		if (!dev->err[0])
			cel_set_error(dev, cb->s.err, "%s", strerror(-cb->s.err));
		return cb->s.err;
	}

	dev->err[0] = '\0';
	if (cb->s.n) {
		bool changed = hw_changed(cb);

		cb->hw_serial = ++dev->hw_serial;
		if (changed && cb->rt_inherited.format) {
			err = restore_rt(cb);
			if (err)
				return err;
		} else if (changed && !cb->rt_emitted) {
			cb->rt.format = 0;
		}
	}
	return cel_device_submit(dev, &cb->s, fence);
}

uint32_t cel_submit(cel_cmdbuf *cb)
{
	struct rt_regs rt = { 0 };
	uint32_t fence = 0, serial;

	if (!send(cb, &fence))
		rt = cb->rt;
	serial = cb->hw_serial;
	reset_state(cb);
	cb->rt = rt;
	cb->hw_serial = serial;
	return fence;
}

int cel_flush(cel_cmdbuf *cb)
{
	int err;

	if (!cb->s.n && !cb->s.err && !cb->imm_active)
		return 0;
	err = send(cb, NULL);
	cb->s.n = 0;
	cb->s.num_reloc = 0;
	if (err) {
		cb->s.err = err;	/* what was lost cannot be continued */
		return err;
	}
	cb->continued = true;
	cb->rt_inherited.format = 0;
	cb->rt_emitted = false;
	/* Such a backend only updates the addresses inside each stream. */
	if (cb->dev->needs_relocs)
		cb->dirty |= DIRTY_TARGET | DIRTY_ARRAYS | DIRTY_TEX_ADDR;
	return 0;
}

/* ------------------------------------------------- one-time channel setup */

void cel_emit_init(struct cel_stream *s)
{
	static const struct {
		uint32_t subc, handle;
	} bind[] = {
		{ SUBCH_3D, NV11_HANDLE_3D },
		{ SUBCH_M2MF, NV11_HANDLE_M2MF },
		{ SUBCH_GDI, NV11_HANDLE_GDI },
		{ SUBCH_BLIT, NV11_HANDLE_BLIT },
		{ SUBCH_SURF2D, NV11_HANDLE_SURF2D },
	};
	/* 3D state that libcelsius never changes: method, value. */
	static const uint32_t fixed[][2] = {
		{ NV10TCL_VIEWPORT_CLIP_MODE, 0 },
		{ NV10TCL_CONFIG, NV10TCL_CONFIG_DEFAULT },
		{ NV10TCL_FLATSHADE_FIRST, 0 },
		{ NV15TCL_FLIP_SET_READ, 0 },
		{ NV15TCL_FLIP_SET_WRITE, 1 },
		{ NV15TCL_FLIP_MAX, 2 },
		{ NV10TCL_POINT_PARAMETERS_ENABLE, 0 },
		{ NV10TCL_POINT_SMOOTH_ENABLE, 0 },
		{ NV10TCL_LINE_SMOOTH_ENABLE, 0 },
		{ NV10TCL_POLYGON_SMOOTH_ENABLE, 0 },
		{ NV10TCL_LINE_WIDTH, 8 },
		{ NV10TCL_POINT_SIZE, 8 },
		{ NV10TCL_POLYGON_MODE_FRONT, NV10TCL_POLYGON_MODE_FILL },
		{ NV10TCL_POLYGON_MODE_BACK, NV10TCL_POLYGON_MODE_FILL },
		{ NV10TCL_VIEW_MATRIX_ENABLE, NV10TCL_VIEW_MATRIX_ENABLE_TNL },
		{ NV10TCL_LOGIC_OP_ENABLE, 0 },
		{ NV10TCL_EDGEFLAG_ENABLE, 1 },
	};

	if (!cel_stream_reserve(s, 256))
		return;
	for (size_t i = 0; i < CEL_ARRAY_SIZE(bind); i++)
		cs_set(s, bind[i].subc, NV06C_SET_OBJECT, bind[i].handle);

	/* The ROP is constant, so it only borrows the pattern's subchannel. */
	cs_set(s, SUBCH_PATTERN, NV06C_SET_OBJECT, NV11_HANDLE_ROP);
	cs_set(s, SUBCH_PATTERN, NV03_ROP_ROP, NV03_ROP_PATTERN_SELECTS_SOURCE);
	cs_set(s, SUBCH_PATTERN, NV06C_SET_OBJECT, NV11_HANDLE_PATTERN);
	cs_mthd(s, SUBCH_PATTERN, NV04_PATTERN_COLOR_FORMAT, 8);
	cs_out(s, NV04_2D_COLOR_FORMAT_A8R8G8B8);
	cs_out(s, NV04_2D_MONO_FORMAT_LE);
	cs_out(s, 0);			/* 8x8 */
	cs_out(s, NV04_PATTERN_SELECT_MONO);
	cs_out(s, 0);			/* colour 0, unused */
	cs_out(s, ~0u);			/* colour 1 = write mask */
	cs_out(s, ~0u);			/* every pixel uses colour 1 */
	cs_out(s, ~0u);

	cs_mthd(s, SUBCH_GDI, NV04_GDI_SET_PATTERN, 2);
	cs_out(s, NV11_HANDLE_PATTERN);
	cs_out(s, NV11_HANDLE_ROP);
	cs_set(s, SUBCH_GDI, NV04_GDI_SET_SURFACE, NV11_HANDLE_SURF2D);
	cs_set(s, SUBCH_GDI, NV04_GDI_MONO_FORMAT, NV04_2D_MONO_FORMAT_LE);
	cs_set(s, SUBCH_BLIT, NV15_BLIT_SET_SURFACE, NV11_HANDLE_SURF2D);
	cs_set(s, SUBCH_M2MF, NV03_M2MF_DMA_NOTIFY, NV11_HANDLE_DMA_NOTIFY);

	cs_mthd(s, SUBCH_3D, NV10TCL_DMA_TEXTURE0, 3);
	cs_out(s, NV11_HANDLE_DMA_VRAM);
	cs_out(s, NV11_HANDLE_DMA_AGP);
	cs_out(s, NV11_HANDLE_DMA_VRAM);	/* vertices */
	cs_mthd(s, SUBCH_3D, NV10TCL_DMA_COLOR, 2);
	cs_out(s, NV11_HANDLE_DMA_VRAM);
	cs_out(s, NV11_HANDLE_DMA_VRAM);
	cs_set(s, SUBCH_3D, NV10TCL_NOP, 0);

	/* Only clip rectangle 0 is ever used. */
	cs_mthd(s, SUBCH_3D, NV10TCL_VIEWPORT_CLIP_HORIZ(1), 7);
	for (int i = 0; i < 7; i++)
		cs_out(s, 0);
	cs_mthd(s, SUBCH_3D, NV10TCL_VIEWPORT_CLIP_VERT(1), 7);
	for (int i = 0; i < 7; i++)
		cs_out(s, 0);
	for (size_t i = 0; i < CEL_ARRAY_SIZE(fixed); i++)
		cs_set(s, SUBCH_3D, fixed[i][0], fixed[i][1]);
	cs_mthd(s, SUBCH_3D, NV10TCL_EYE_POSITION, 4);	/* the eye-space origin */
	for (int i = 0; i < 4; i++)
		cs_outf(s, 0);
	cs_set(s, SUBCH_3D, NV10TCL_NOP, 0);
}

/* ----------------------------------------------------------- set state */

/* Handles and offsets of one device mean something else on another. */
static bool owned(cel_cmdbuf *cb, const cel_device *dev)
{
	return dev == cb->dev || fail(cb, -EINVAL, "object belongs to another device");
}

/* For what goes into the stream right away and is illegal between vertices. */
static bool outside_imm(cel_cmdbuf *cb)
{
	return !cb->imm_active || fail(cb, -EINVAL, "state change inside cel_imm_begin/end");
}

void cel_set_target(cel_cmdbuf *cb, cel_target *target)
{
	if (!target) {	/* from cel_display_backbuffer() */
		fail(cb, -EINVAL, "no render target");
		return;
	}
	if (!owned(cb, target->dev))
		return;
	cb->target = target;
	cb->dirty |= DIRTY_TARGET;
	cel_viewport(cb, 0, 0, (int)target->desc.width, (int)target->desc.height, 0, 1);
	cel_scissor_off(cb);
}

void cel_viewport(cel_cmdbuf *cb, int x, int y, int w, int h, float near, float far)
{
	cb->viewport = (struct rect){ x, y, w, h };
	cb->near = near;
	cb->far = far;
	cb->dirty |= DIRTY_VIEWPORT;
}

void cel_scissor(cel_cmdbuf *cb, int x, int y, int w, int h)
{
	cb->scissor = (struct rect){ x, y, w, h };
	cb->dirty |= DIRTY_SCISSOR;
}

void cel_scissor_off(cel_cmdbuf *cb)
{
	cel_scissor(cb, 0, 0, 4096, 4096);
}

void cel_bind(cel_cmdbuf *cb, const cel_state *state)
{
	struct cel_stream *s = &cb->s;
	uint32_t base = (uint32_t)s->n;

	if (!owned(cb, state->dev) || !outside_imm(cb) || !cel_stream_reserve(s, state->s.n))
		return;
	memcpy(&s->dw[base], state->s.dw, state->s.n * sizeof(*s->dw));
	s->n += state->s.n;
	for (size_t i = 0; i < state->s.num_reloc; i++) {
		const struct cel_reloc *r = &state->s.reloc[i];

		cel_stream_add_reloc(s, base + r->dword, r->buf, r->delta, r->write);
	}
	cb->dirty &= ~(uint32_t)DIRTY_TEX_ADDR;
	/* Light registers hold products with the material, so they depend on this. */
	if (state->info.lighting && cb->light_cm != state->info.color_material) {
		cb->light_cm = state->info.color_material;
		cb->dirty |= DIRTY_MATERIAL;
	}
	cb->state = state->info;
	cb->bound = true;
}

void cel_set_stencil(cel_cmdbuf *cb, const cel_stencil *st)
{
	struct cel_stream *s = &cb->s;

	if (!outside_imm(cb) || !cel_stream_reserve(s, 10))
		return;
	cs_set(s, SUBCH_3D, NV10TCL_STENCIL_ENABLE, st->enable);
	cb->state.uses_stencil = st->enable;
	if (!st->enable)
		return;
	cs_mthd(s, SUBCH_3D, NV10TCL_STENCIL_MASK, 7);
	cs_out(s, st->write_mask);
	cs_out(s, st->func ? st->func : NV_CMP_ALWAYS);
	cs_out(s, st->ref);
	cs_out(s, st->read_mask);
	cs_out(s, st->fail);
	cs_out(s, st->zfail);
	cs_out(s, st->zpass);
}

void cel_set_cull(cel_cmdbuf *cb, cel_cull_mode cull)
{
	struct cel_stream *s = &cb->s;

	if (!outside_imm(cb) || !cel_stream_reserve(s, 4))
		return;
	cs_set(s, SUBCH_3D, NV10TCL_CULL_FACE_ENABLE, cull != CEL_CULL_NONE);
	cs_set(s, SUBCH_3D, NV10TCL_CULL_FACE,
	       cull == CEL_CULL_FRONT ? NV10TCL_CULL_FACE_FRONT : NV10TCL_CULL_FACE_BACK);
}

void cel_set_combiner_colors(cel_cmdbuf *cb, uint32_t color0, uint32_t color1)
{
	struct cel_stream *s = &cb->s;

	if (!outside_imm(cb) || !cel_stream_reserve(s, 3))
		return;
	cs_mthd(s, SUBCH_3D, NV10TCL_RC_COLOR0, 2);
	cs_out(s, color0);
	cs_out(s, color1);
}

void cel_matrix(cel_cmdbuf *cb, cel_matrix_slot slot, const cel_mat4 *m)
{
	if ((unsigned)slot >= CEL_ARRAY_SIZE(cb->mat)) {
		fail(cb, -EINVAL, "no such matrix");
		return;
	}
	cb->mat[slot] = *m;
	cb->dirty |= (uint32_t)DIRTY_MV0 << slot;
	if (slot <= CEL_MAT_MV1)
		cb->dirty |= (uint32_t)DIRTY_INV_MV0 << slot;
}

void cel_texgen_planes(cel_cmdbuf *cb, uint32_t unit, const cel_mat4 *planes)
{
	cb->planes[unit & 1] = *planes;
	cb->dirty |= (uint32_t)DIRTY_PLANES0 << (unit & 1);
}

void cel_weighting(cel_cmdbuf *cb, bool enable)
{
	if (cb->weighting == enable)
		return;
	cb->weighting = enable;
	cb->dirty |= DIRTY_WEIGHTING | DIRTY_PROJ | DIRTY_MV1;
}

void cel_lights(cel_cmdbuf *cb, uint32_t mask, const cel_light *lights)
{
	cb->num_lights = 0;
	for (uint32_t i = 0; i < 8; i++)
		if (mask >> i & 1)
			cb->light[cb->num_lights++] = lights[i];
	cb->dirty |= DIRTY_LIGHTS;
}

void cel_scene_ambient(cel_cmdbuf *cb, float r, float g, float b)
{
	cb->scene_ambient[0] = r;
	cb->scene_ambient[1] = g;
	cb->scene_ambient[2] = b;
	cb->dirty |= DIRTY_AMBIENT;
}

void cel_set_material(cel_cmdbuf *cb, const cel_material *material)
{
	if (!memcmp(&cb->material, material, sizeof(*material)))
		return;
	cb->material = *material;
	cb->dirty |= DIRTY_MATERIAL;
}

void cel_set_fog(cel_cmdbuf *cb, const cel_fog *fog)
{
	cb->fog = *fog;
	cb->dirty |= DIRTY_FOG;
}

void cel_vbuf(cel_cmdbuf *cb, cel_attr attr, cel_buffer *buf, uint32_t offset,
	      uint32_t stride, cel_vtx_format format)
{
	if ((unsigned)attr >= CEL_NUM_ATTRS) {
		fail(cb, -EINVAL, "no such vertex attribute");
		return;
	}
	if (buf && (stride > 255 || stride & 3 || offset & 3)) {
		fail(cb, -EINVAL, "vertex stride must be below 256 and everything 4-byte aligned");
		return;
	}
	if (buf && !owned(cb, buf->dev))
		return;
	cb->array[attr] = (struct array){ buf, offset, stride, format };
	cb->dirty |= DIRTY_ARRAYS;
}

void cel_vbuf_none(cel_cmdbuf *cb)
{
	memset(cb->array, 0, sizeof(cb->array));
	cb->dirty |= DIRTY_ARRAYS;
}

void cel_vertex_constant(cel_cmdbuf *cb, cel_attr attr, float x, float y, float z, float w)
{
	const float v[4] = { x, y, z, w };

	if (attr == CEL_ATTR_POS || (unsigned)attr >= CEL_NUM_ATTRS) {
		fail(cb, -EINVAL, "attribute has no constant value");
		return;
	}
	memcpy(cb->constant[attr], v, sizeof(v));
	cb->dirty_const |= 1u << attr;
}

/* ---------------------------------------------------------- flush state */

/* Any int will do for the arguments. Nothing in common: all zero. */
static struct rect intersect(struct rect a, struct rect b)
{
	int64_t x0 = CEL_MAX(a.x, b.x), y0 = CEL_MAX(a.y, b.y);
	int64_t x1 = CEL_MIN((int64_t)a.x + a.w, (int64_t)b.x + b.w);
	int64_t y1 = CEL_MIN((int64_t)a.y + a.h, (int64_t)b.y + b.h);

	if (x1 <= x0 || y1 <= y0)
		return (struct rect){ 0 };
	return (struct rect){ (int)x0, (int)y0, (int)CEL_MIN(x1 - x0, INT32_MAX),
			      (int)CEL_MIN(y1 - y0, INT32_MAX) };
}

static struct rect target_rect(const cel_target *t)
{
	return (struct rect){ 0, 0, (int)t->desc.width, (int)t->desc.height };
}

static bool same_rt(const struct rt_regs *a, const struct rt_regs *b)
{
	return a->format == b->format && a->pitch == b->pitch && a->color == b->color &&
	       a->has_zeta == b->has_zeta && (!a->has_zeta || a->zeta == b->zeta);
}

static void emit_target(cel_cmdbuf *cb)
{
	const cel_target *t = cb->target;
	struct cel_stream *s = &cb->s;
	uint32_t format = NV10TCL_RT_FORMAT_TYPE_LINEAR;
	struct rt_regs rt;

	switch (t->desc.color) {
	case CEL_FMT_A8R8G8B8:
		format |= NV10TCL_RT_FORMAT_COLOR_A8R8G8B8;
		break;
	case CEL_FMT_X8R8G8B8:
		format |= NV10TCL_RT_FORMAT_COLOR_X8R8G8B8;
		break;
	default:
		format |= NV10TCL_RT_FORMAT_COLOR_R5G6B5;
	}
	rt = (struct rt_regs){
		.format = format,
		.pitch = t->zeta_pitch << 16 | t->color_pitch,
		.color = t->color->offset,
		.zeta = t->zeta ? t->zeta->offset : 0,
		.has_zeta = t->zeta,
	};
	/* Values, not pointers: a new target may reuse an old one's memory. */
	if (same_rt(&rt, &cb->rt) && !cb->dev->needs_relocs) {
		if (!cb->rt_emitted)
			cb->rt_inherited = rt;
		return;
	}
	cb->rt = rt;
	cb->rt_emitted = true;
	begin_rt(s, &rt);
	cs_addr(s, t->color, 0, true);
	if (t->zeta)
		cs_addr(s, t->zeta, 0, true);
}

static float depth_max(const cel_cmdbuf *cb)
{
	return cb->target->desc.color == CEL_FMT_R5G6B5 ? 65535.0f : 16777215.0f;
}

static void emit_viewport(cel_cmdbuf *cb)
{
	struct cel_stream *s = &cb->s;
	const struct rect *v = &cb->viewport;
	struct rect clip = intersect(*v, target_rect(cb->target));
	float zmax = depth_max(cb);

	cs_mthd(s, SUBCH_3D, NV10TCL_VIEWPORT_TRANSLATE_X, 4);
	cs_outf(s, (float)v->x + (float)v->w * 0.5f - 2048);
	cs_outf(s, (float)v->y + (float)v->h * 0.5f - 2048);
	cs_outf(s, zmax * (cb->far + cb->near) * 0.5f);
	cs_outf(s, 0);
	cs_mthd(s, SUBCH_3D, NV10TCL_DEPTH_RANGE_NEAR, 2);
	cs_outf(s, zmax * CEL_MIN(cb->near, cb->far));
	cs_outf(s, zmax * CEL_MAX(cb->near, cb->far));
	/* Rectangles are inclusive; the scissor handles an empty one. */
	cs_set(s, SUBCH_3D, NV10TCL_VIEWPORT_CLIP_HORIZ(0),
	       NV10TCL_VIEWPORT_CLIP(clip.x, clip.x + CEL_MAX(clip.w, 1) - 1));
	cs_set(s, SUBCH_3D, NV10TCL_VIEWPORT_CLIP_VERT(0),
	       NV10TCL_VIEWPORT_CLIP(clip.y, clip.y + CEL_MAX(clip.h, 1) - 1));
}

static void emit_scissor(cel_cmdbuf *cb)
{
	struct cel_stream *s = &cb->s;
	struct rect r = intersect(intersect(cb->scissor, cb->viewport), target_rect(cb->target));

	cs_mthd(s, SUBCH_3D, NV10TCL_RT_HORIZ, 2);
	cs_out(s, (uint32_t)r.w << 16 | (uint32_t)r.x);
	cs_out(s, (uint32_t)r.h << 16 | (uint32_t)r.y);
}

/* See NV10TCL_PROJECTION_MATRIX for why weighting changes its contents. */
static void emit_projection(cel_cmdbuf *cb)
{
	const cel_mat4 viewport = { {
		(float)cb->viewport.w * 0.5f, 0, 0, 0,
		0, (float)cb->viewport.h * -0.5f, 0, 0,	/* y grows downwards */
		0, 0, depth_max(cb) * (cb->far - cb->near) * 0.5f, 0,
		0, 0, 0, 1,
	} };
	cel_mat4 m;

	cel_mat4_mul(&m, &viewport, &cb->mat[CEL_MAT_PROJ]);
	if (!cb->weighting)
		cel_mat4_mul(&m, &m, &cb->mat[CEL_MAT_MV0]);
	cs_mthd(&cb->s, SUBCH_3D, NV10TCL_PROJECTION_MATRIX, 16);
	cs_outfv(&cb->s, m.m, 16);
}

static void emit_inverse_modelview(cel_cmdbuf *cb, uint32_t i)
{
	cel_mat4 inv, normal;

	/* Normals transform with the inverse transpose. */
	cel_mat4_invert_affine(&inv, &cb->mat[CEL_MAT_MV0 + i]);
	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 4; c++)
			normal.m[r * 4 + c] = c < 3 ? inv.m[c * 4 + r] : 0;

	cs_mthd(&cb->s, SUBCH_3D, NV10TCL_INVERSE_MODELVIEW_MATRIX(i), 12);
	cs_outfv(&cb->s, normal.m, 12);
}

static void emit_matrix(cel_cmdbuf *cb, uint32_t mthd, const cel_mat4 *m)
{
	cs_mthd(&cb->s, SUBCH_3D, mthd, 16);
	cs_outfv(&cb->s, m->m, 16);
}

static void emit_tex_matrix(cel_cmdbuf *cb, uint32_t u, enum cel_tx_form form)
{
	cel_mat4 m = cb->mat[CEL_MAT_TEX0 + u];

	if (form == CEL_TX_CUBE)
		cel_mat4_identity(&m);
	if (form != CEL_TX_USER)
		memcpy(&m.m[12], &m.m[8], 4 * sizeof(*m.m));
	emit_matrix(cb, NV10TCL_TX_MATRIX(u), &m);
	cb->tx_form[u] = form;
}

static void normalize3(float v[3])
{
	float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);

	for (int i = 0; len > 0 && i < 3; i++)
		v[i] /= len;
}

/*
 * The hardware approximates s^e by (s + k0) / (k1 s + k2). This choice is
 * exact at s = 1, matches the slope there, and crosses 1/2 where s^e does.
 */
static void power_curve(float e, float k[3])
{
	float m, d;

	if (e <= 0) {	/* constant 1 */
		k[0] = 0;
		k[1] = 1;
		k[2] = 0;
		return;
	}
	m = powf(0.5f, 1 / e);
	d = (1 - m) * 0.5f / (1 - 0.5f * (1 + e * (1 - m)));
	k[0] = d - 1;
	k[1] = 1 - e * d;
	k[2] = d - 1 + e * d;
}

static void out_product3(struct cel_stream *s, const float *a, const float *b)
{
	for (int i = 0; i < 3; i++)
		cs_outf(s, a[i] * b[i]);
}

static void emit_light_colors(cel_cmdbuf *cb, uint32_t i)
{
	static const float one[3] = { 1, 1, 1 };
	const cel_light *l = &cb->light[i];
	const cel_material *mat = &cb->material;
	const uint32_t cm = cb->state.color_material;
	struct cel_stream *s = &cb->s;

	cs_mthd(s, SUBCH_3D, NV10TCL_LIGHT(i, NV10TCL_LIGHT_AMBIENT), 10);
	out_product3(s, l->ambient, cm & CEL_CM_AMBIENT ? one : mat->ambient);
	out_product3(s, l->diffuse, cm & CEL_CM_DIFFUSE ? one : mat->diffuse);
	out_product3(s, l->specular, cm & CEL_CM_SPECULAR ? one : mat->specular);
	cs_outf(s, l->range > 0 ? l->range : 1e30f);
}

static void emit_light_geometry(cel_cmdbuf *cb, uint32_t i)
{
	const cel_light *l = &cb->light[i];
	struct cel_stream *s = &cb->s;
	float dir[3];

	for (int c = 0; c < 3; c++)	/* towards the light */
		dir[c] = -l->direction[c];
	normalize3(dir);

	if (l->type == CEL_LIGHT_DIRECTIONAL) {
		float half[3] = { dir[0], dir[1], dir[2] + 1 };

		normalize3(half);
		cs_mthd(s, SUBCH_3D, NV10TCL_LIGHT(i, NV10TCL_LIGHT_HALF_VECTOR), 6);
		cs_outfv(s, half, 3);
		cs_outfv(s, dir, 3);
		return;
	}

	if (l->type == CEL_LIGHT_SPOT) {
		/* c * cos(angle) + (1 - c) runs from 1 on the axis to 0 at the edge. */
		/* Below 1.4 mrad cosf() cannot tell the angle from 0. */
		float c = 1 / CEL_MAX(1 - cosf(l->spot_cutoff), 1e-6f);
		float k[3];

		power_curve(l->spot_exponent, k);
		cs_mthd(s, SUBCH_3D, NV10TCL_LIGHT(i, NV10TCL_LIGHT_SPOT_CUTOFF), 7);
		cs_outfv(s, k, 3);
		cs_outf(s, c * dir[0]);
		cs_outf(s, c * dir[1]);
		cs_outf(s, c * dir[2]);
		cs_outf(s, 1 - c);
	}
	cs_mthd(s, SUBCH_3D, NV10TCL_LIGHT(i, NV10TCL_LIGHT_POSITION), 6);
	cs_outfv(s, l->position, 3);
	if (l->attenuation[0] == 0 && l->attenuation[1] == 0 && l->attenuation[2] == 0) {
		cs_outf(s, 1);
		cs_outf(s, 0);
		cs_outf(s, 0);
	} else {
		cs_outfv(s, l->attenuation, 3);
	}
}

static void emit_material(cel_cmdbuf *cb)
{
	const cel_material *mat = &cb->material;
	struct cel_stream *s = &cb->s;

	cs_mthd(s, SUBCH_3D, NV10TCL_MATERIAL_FACTOR_R, 4);
	cs_outfv(s, mat->emission, 3);
	cs_outf(s, mat->diffuse[3]);

	if (!cb->power.valid || cb->power.shininess != mat->shininess) {
		cb->power.valid = true;
		cb->power.shininess = mat->shininess;
		power_curve(mat->shininess, &cb->power.k[0]);
		/* The second curve works on (N.H)^2, hence half the exponent. */
		power_curve(mat->shininess * 0.5f, &cb->power.k[3]);
	}
	cs_mthd(s, SUBCH_3D, NV10TCL_MATERIAL_SHININESS(0), 6);
	cs_outfv(s, cb->power.k, 6);
}

/*
 * base = LIGHT_MODEL_AMBIENT (+ vertex colour for emission), or, with ambient
 * tracking, vertex colour * LIGHT_MODEL_AMBIENT + MATERIAL_FACTOR.
 */
static void emit_ambient(cel_cmdbuf *cb)
{
	const cel_material *mat = &cb->material;
	const uint32_t cm = cb->state.color_material;

	cs_mthd(&cb->s, SUBCH_3D, NV10TCL_LIGHT_MODEL_AMBIENT, 3);
	for (int c = 0; c < 3; c++) {
		float v = cb->scene_ambient[c];

		if (!(cm & CEL_CM_AMBIENT))
			v = v * mat->ambient[c] + (cm & CEL_CM_EMISSION ? 0 : mat->emission[c]);
		cs_outf(&cb->s, v);
	}
}

static void emit_lighting(cel_cmdbuf *cb, uint32_t dirty)
{
	for (uint32_t i = 0; i < cb->num_lights; i++) {
		if (dirty & (DIRTY_LIGHTS | DIRTY_MATERIAL))
			emit_light_colors(cb, i);
		if (dirty & DIRTY_LIGHTS)
			emit_light_geometry(cb, i);
	}
	if (dirty & DIRTY_LIGHTS) {
		uint32_t enabled = 0;

		for (uint32_t i = 0; i < cb->num_lights; i++)
			enabled |= (uint32_t)cb->light[i].type << 2 * i;
		cs_set(&cb->s, SUBCH_3D, NV10TCL_ENABLED_LIGHTS, enabled);
	}
	if (dirty & DIRTY_MATERIAL)
		emit_material(cb);
	if (dirty & (DIRTY_MATERIAL | DIRTY_AMBIENT))
		emit_ambient(cb);
}

/*
 * The pixel pipe evaluates, for f = k0 + k1 * distance:
 *   linear  f - 1
 *   exp     2^(16 (f - 1.5))
 *   exp2    e^-(4.709 (f - 1.5))^2
 */
static void emit_fog(cel_cmdbuf *cb)
{
	static const uint32_t mode[] = {
		NV10TCL_FOG_MODE_LINEAR, NV10TCL_FOG_MODE_EXP, NV10TCL_FOG_MODE_EXP2,
	};
	static const uint32_t source[] = {
		NV10TCL_FOG_COORD_DIST_RADIAL, NV10TCL_FOG_COORD_DIST_ORTHOGONAL_ABS,
		NV10TCL_FOG_COORD_FOG,
	};
	const cel_fog *f = &cb->fog;
	struct cel_stream *s = &cb->s;
	float k0 = 1.5f, k1 = 0;

	if ((unsigned)f->mode > CEL_FOG_EXP2 || (unsigned)f->source > CEL_FOG_VERTEX) {
		fail(cb, -EINVAL, "unknown fog mode or source");
		return;
	}
	if (f->mode == CEL_FOG_LINEAR) {
		float range = f->end != f->start ? f->end - f->start : 1;

		k0 = 2 + f->start / range;
		k1 = -1 / range;
	} else if (f->mode == CEL_FOG_EXP) {
		k1 = -f->density * 1.442695f / 16;	/* log2(e) / 16 */
	} else {
		k1 = -f->density / 4.709f;
	}
	cs_mthd(s, SUBCH_3D, NV10TCL_FOG_MODE, 4);
	cs_out(s, mode[f->mode]);
	cs_out(s, source[f->source]);
	cs_out(s, f->enable);
	cs_out(s, (f->color & 0xff00ff00u) | (f->color >> 16 & 0xff) | (f->color & 0xff) << 16);
	cs_mthd(s, SUBCH_3D, NV10TCL_FOG_COEFF(0), 7);
	cs_outf(s, k0);
	cs_outf(s, k1);
	cs_outf(s, 0);
	cs_outf(s, 0);		/* plane: eye z */
	cs_outf(s, 0);
	cs_outf(s, 1);
	cs_outf(s, 0);
}

static bool emit_arrays(cel_cmdbuf *cb)
{
	const cel_buffer *first = cb->array[CEL_ATTR_POS].buf;
	struct cel_stream *s = &cb->s;

	if (!first)
		return fail(cb, -EINVAL, "draw without a position array");
	for (int i = 0; i < CEL_NUM_ATTRS; i++) {
		const cel_buffer *b = cb->array[i].buf;

		if (b && (b->domain == CEL_BUF_AGP) != (first->domain == CEL_BUF_AGP))
			return fail(cb, -EINVAL, "vertex arrays mix VRAM and AGP memory");
	}
	/* One DMA object serves every array. */
	cs_set(s, SUBCH_3D, NV10TCL_DMA_VTXBUF, cel_dma_handle(first->domain));
	cs_mthd(s, SUBCH_3D, NV10TCL_VERTEX_ARRAY_OFFSET(0), 16);
	for (uint32_t i = 0; i < CEL_NUM_ATTRS; i++) {
		const struct array *a = &cb->array[i];

		if (!a->buf) {
			cs_out(s, 0);
			cs_out(s, NV10TCL_VTXFMT_DISABLED);
			continue;
		}
		cs_addr(s, a->buf, a->offset, false);
		cs_out(s, a->format | a->stride << NV10TCL_VTXFMT_STRIDE_SHIFT |
			  (i == CEL_ATTR_POS && a->format >> NV10TCL_VTXFMT_FIELDS_SHIFT == 4 ?
				   NV10TCL_VTXFMT_HOMOGENEOUS : 0));
	}
	cs_set(s, SUBCH_3D, NV10TCL_VERTEX_ARRAY_VALIDATE, 0);
	return true;
}

static void emit_constant(cel_cmdbuf *cb, uint32_t attr)
{
	static const struct {
		uint16_t mthd, count;
	} m[CEL_NUM_ATTRS] = {
		[CEL_ATTR_COLOR] = { NV10TCL_VERTEX_COL_4F_R, 4 },
		[CEL_ATTR_COLOR2] = { NV10TCL_VERTEX_COL2_3F_R, 3 },
		[CEL_ATTR_TEX0] = { NV10TCL_VERTEX_TX0_4F_S, 4 },
		[CEL_ATTR_TEX1] = { NV10TCL_VERTEX_TX1_4F_S, 4 },
		[CEL_ATTR_NORMAL] = { NV10TCL_VERTEX_NOR_3F_X, 3 },
		[CEL_ATTR_WEIGHT] = { NV10TCL_VERTEX_WGH_1F, 1 },
		[CEL_ATTR_FOG] = { NV10TCL_VERTEX_FOG_1F, 1 },
	};

	cs_mthd(&cb->s, SUBCH_3D, m[attr].mthd, m[attr].count);
	cs_outfv(&cb->s, cb->constant[attr], m[attr].count);
}

/* Bring the hardware in line with the recorded state. False = do not draw. */
static bool flush_draw(cel_cmdbuf *cb, bool arrays)
{
	uint32_t dirty = cb->dirty;

	if (cb->s.err || !cel_stream_reserve(&cb->s, FLUSH_DWORDS))
		return false;
	if (cb->imm_active)
		return fail(cb, -EINVAL, "draw inside cel_imm_begin/end");
	if (!cb->target)
		return fail(cb, -EINVAL, "draw without a render target");
	if (!cb->bound)
		return fail(cb, -EINVAL, "draw without a bound state");
	if (cb->state.uses_depth && !cb->target->zeta)
		return fail(cb, -EINVAL, "state uses depth but the target has none");
	if (cb->state.uses_stencil && cb->target->desc.depth != CEL_FMT_Z24S8)
		return fail(cb, -EINVAL, "state uses stencil but the target has none");

	if (dirty & DIRTY_TARGET)
		emit_target(cb);
	if (dirty & DIRTY_VIEWPORT)
		emit_viewport(cb);
	if (dirty & (DIRTY_SCISSOR | DIRTY_VIEWPORT))
		emit_scissor(cb);
	if (dirty & DIRTY_WEIGHTING)
		cs_set(&cb->s, SUBCH_3D, NV10TCL_VERTEX_WEIGHT_ENABLE, cb->weighting);
	if (dirty & DIRTY_MV0)
		emit_matrix(cb, NV10TCL_MODELVIEW_MATRIX(0), &cb->mat[CEL_MAT_MV0]);
	if (cb->weighting) {
		if (dirty & DIRTY_MV1)
			emit_matrix(cb, NV10TCL_MODELVIEW_MATRIX(1), &cb->mat[CEL_MAT_MV1]);
		if (dirty & (DIRTY_PROJ | DIRTY_VIEWPORT))
			emit_projection(cb);
	} else if (dirty & (DIRTY_PROJ | DIRTY_VIEWPORT | DIRTY_MV0)) {
		emit_projection(cb);
	}
	for (uint32_t u = 0; u < 2; u++) {
		enum cel_tx_form form = cb->state.tx_matrix[u] ? cb->state.tx_form[u] :
								 cb->tx_form[u];

		if (dirty & (uint32_t)DIRTY_TEX0 << u || form != cb->tx_form[u])
			emit_tex_matrix(cb, u, form);
		if (dirty & (uint32_t)DIRTY_PLANES0 << u)
			emit_matrix(cb, NV10TCL_TX_GEN_COEFF(u, 0), &cb->planes[u]);
		if (dirty & DIRTY_TEX_ADDR && cb->state.tex[u]) {
			cs_mthd(&cb->s, SUBCH_3D, NV10TCL_TX_OFFSET(u), 1);
			cs_addr(&cb->s, cb->state.tex[u], 0, false);
		}
	}
	cb->dirty &= DIRTY_LAZY;
	for (uint32_t i = 0; cb->state.needs_normal_matrix && i <= cb->weighting; i++) {
		if (dirty & (uint32_t)DIRTY_INV_MV0 << i) {
			emit_inverse_modelview(cb, i);
			cb->dirty &= ~((uint32_t)DIRTY_INV_MV0 << i);
		}
	}
	if (cb->state.lighting) {
		emit_lighting(cb, dirty);
		cb->dirty &= ~(uint32_t)(DIRTY_LIGHTS | DIRTY_MATERIAL | DIRTY_AMBIENT);
	}
	if (dirty & DIRTY_FOG)
		emit_fog(cb);
	if (arrays && dirty & DIRTY_ARRAYS) {
		if (!emit_arrays(cb))
			return false;
		cb->dirty &= ~(uint32_t)DIRTY_ARRAYS;
	}
	for (uint32_t i = CEL_ATTR_COLOR; i < CEL_NUM_ATTRS; i++) {
		if (arrays && cb->array[i].buf) {
			/* The last vertex fetched will replace the current value. */
			cb->dirty_const |= 1u << i;
		} else if (cb->dirty_const >> i & 1) {
			emit_constant(cb, i);
			cb->dirty_const &= ~(1u << i);
		}
	}
	return !cb->s.err;
}

/* --------------------------------------------------------------- draws */

static uint32_t count_triangles(cel_prim prim, uint32_t n)
{
	switch (prim) {
	case CEL_TRIS:
		return n / 3;
	case CEL_TRI_STRIP:
	case CEL_TRI_FAN:
		return n > 2 ? n - 2 : 0;
	case CEL_QUADS:
		return n / 4 * 2;
	case CEL_QUAD_STRIP:
		return n > 3 ? (n / 2 - 1) * 2 : 0;
	default:
		return 0;
	}
}

static void account_draw(cel_cmdbuf *cb, cel_prim prim, uint32_t count)
{
	cb->dev->stats.draw_calls++;
	cb->dev->stats.triangles += count_triangles(prim, count);
}

/* Would fetching vertices up to `last` leave a buffer? */
static bool arrays_cover(cel_cmdbuf *cb, uint32_t last)
{
	for (int i = 0; i < CEL_NUM_ATTRS; i++) {
		const struct array *a = &cb->array[i];
		uint32_t type = a->format & 0xf, n = a->format >> NV10TCL_VTXFMT_FIELDS_SHIFT;
		uint32_t bytes = type == NV10TCL_VTXFMT_TYPE_F32 ? n * 4 :
				 type == NV10TCL_VTXFMT_TYPE_S16 ? n * 2 : 4;

		if (a->buf && a->offset + (uint64_t)a->stride * last + bytes > a->buf->size)
			return fail(cb, -EINVAL, "draw reads past the end of a vertex buffer");
	}
	return true;
}

void cel_draw_arrays(cel_cmdbuf *cb, cel_prim prim, uint32_t first, uint32_t count)
{
	struct cel_stream *s = &cb->s;
	uint32_t batches = (count + NV10TCL_DRAW_ARRAYS_BATCH_MAX - 1) /
			   NV10TCL_DRAW_ARRAYS_BATCH_MAX;

	if (!count)
		return;
	if (first > 65535 || count > 65536 - first) {
		fail(cb, -EINVAL, "vertex numbers are limited to 65535");
		return;
	}
	if (!arrays_cover(cb, first + count - 1) || !flush_draw(cb, true) ||
	    !cel_stream_reserve(s, batches + 5))
		return;
	cs_set(s, SUBCH_3D, NV10TCL_VERTEX_BUFFER_BEGIN_END, prim);
	cs_out(s, NV06C_METHOD_NONINC(SUBCH_3D, NV10TCL_VERTEX_BUFFER_DRAW_ARRAYS, batches));
	account_draw(cb, prim, count);
	while (count) {
		uint32_t n = CEL_MIN(count, NV10TCL_DRAW_ARRAYS_BATCH_MAX);

		cs_out(s, NV10TCL_DRAW_ARRAYS_BATCH(first, n));
		first += n;
		count -= n;
	}
	cs_set(s, SUBCH_3D, NV10TCL_VERTEX_BUFFER_BEGIN_END, NV10TCL_PRIM_STOP);
}

void cel_draw_idx16(cel_cmdbuf *cb, cel_prim prim, const uint16_t *idx, uint32_t count)
{
	struct cel_stream *s = &cb->s;

	if (!count)
		return;
	if (cb->dev->desc.validate) {
		uint32_t last = 0;

		for (uint32_t i = 0; i < count; i++)
			last = CEL_MAX(last, (uint32_t)idx[i]);
		if (!arrays_cover(cb, last))
			return;
	}
	if (!flush_draw(cb, true) ||
	    !cel_stream_reserve(s, count / 2 + count / (2 * NV06C_COUNT_MAX) + 8))
		return;
	cs_set(s, SUBCH_3D, NV10TCL_VERTEX_BUFFER_BEGIN_END, prim);
	account_draw(cb, prim, count);
	/* Indices go out in pairs; an odd one leads through the 32-bit port. */
	if (count & 1) {
		cs_set(s, SUBCH_3D, NV10TCL_VB_ELEMENT_U32, *idx++);
		count--;
	}
	while (count) {
		uint32_t n = CEL_MIN(count / 2, NV06C_COUNT_MAX);

		cs_out(s, NV06C_METHOD_NONINC(SUBCH_3D, NV10TCL_VB_ELEMENT_U16, n));
		memcpy(&s->dw[s->n], idx, n * 4);	/* little endian */
		s->n += n;
		idx += n * 2;
		count -= n * 2;
	}
	cs_set(s, SUBCH_3D, NV10TCL_VERTEX_BUFFER_BEGIN_END, NV10TCL_PRIM_STOP);
}

void cel_imm_begin(cel_cmdbuf *cb, cel_prim prim)
{
	if (!flush_draw(cb, false))
		return;
	cs_set(&cb->s, SUBCH_3D, NV10TCL_VERTEX_BEGIN_END, prim);
	cb->imm_active = true;
	cb->imm_prim = prim;
	cb->imm_count = 0;
}

static bool imm_reserve(cel_cmdbuf *cb)
{
	if (!cb->imm_active)
		return fail(cb, -EINVAL, "cel_imm_*() outside cel_imm_begin/end");
	return cel_stream_reserve(&cb->s, 8);
}

void cel_imm_color(cel_cmdbuf *cb, uint32_t c)
{
	if (!imm_reserve(cb))
		return;
	cs_set(&cb->s, SUBCH_3D, NV10TCL_VERTEX_COL_4UB,
	       (c & 0xff00ff00u) | (c >> 16 & 0xff) | (c & 0xff) << 16);
	cb->dirty_const |= 1u << CEL_ATTR_COLOR;
}

void cel_imm_normal(cel_cmdbuf *cb, float x, float y, float z)
{
	if (!imm_reserve(cb))
		return;
	cs_mthd(&cb->s, SUBCH_3D, NV10TCL_VERTEX_NOR_3F_X, 3);
	cs_outf(&cb->s, x);
	cs_outf(&cb->s, y);
	cs_outf(&cb->s, z);
	cb->dirty_const |= 1u << CEL_ATTR_NORMAL;
}

void cel_imm_texcoord(cel_cmdbuf *cb, uint32_t unit, float s, float t, float r, float q)
{
	if (!imm_reserve(cb))
		return;
	cs_mthd(&cb->s, SUBCH_3D, unit ? NV10TCL_VERTEX_TX1_4F_S : NV10TCL_VERTEX_TX0_4F_S, 4);
	cs_outf(&cb->s, s);
	cs_outf(&cb->s, t);
	cs_outf(&cb->s, r);
	cs_outf(&cb->s, q);
	cb->dirty_const |= 1u << (unit ? CEL_ATTR_TEX1 : CEL_ATTR_TEX0);
}

void cel_imm_vertex(cel_cmdbuf *cb, float x, float y, float z)
{
	if (!imm_reserve(cb))
		return;
	cs_mthd(&cb->s, SUBCH_3D, NV10TCL_VERTEX_POS_3F_X, 3);
	cs_outf(&cb->s, x);
	cs_outf(&cb->s, y);
	cs_outf(&cb->s, z);
	cb->imm_count++;
}

void cel_imm_end(cel_cmdbuf *cb)
{
	if (!imm_reserve(cb))
		return;
	cs_set(&cb->s, SUBCH_3D, NV10TCL_VERTEX_BEGIN_END, NV10TCL_PRIM_STOP);
	cb->imm_active = false;
	account_draw(cb, cb->imm_prim, cb->imm_count);
}

/* ------------------------------------------------------------ 2D engine */

static bool begin_2d(cel_cmdbuf *cb)
{
	if (cb->imm_active)
		return fail(cb, -EINVAL, "2D operation inside cel_imm_begin/end");
	return cel_stream_reserve(&cb->s, 48);
}

static bool inside(const cel_target *t, int x, int y, int w, int h)
{
	const int tw = (int)t->desc.width, th = (int)t->desc.height;

	return x >= 0 && y >= 0 && w >= 0 && h >= 0 && w <= tw && h <= th && x <= tw - w &&
	       y <= th - h;
}

static void emit_surf2d(struct cel_stream *s, cel_buffer *dst, uint32_t dst_pitch,
			cel_buffer *src, uint32_t src_pitch, uint32_t cpp)
{
	cs_mthd(s, SUBCH_SURF2D, NV10_SURF2D_DMA_SOURCE, 2);
	cs_out(s, cel_dma_handle(src->domain));
	cs_out(s, cel_dma_handle(dst->domain));
	cs_mthd(s, SUBCH_SURF2D, NV10_SURF2D_FORMAT, 4);
	cs_out(s, cpp == 4 ? NV10_SURF2D_FORMAT_Y32 : NV10_SURF2D_FORMAT_R5G6B5);
	cs_out(s, dst_pitch << 16 | src_pitch);
	cs_addr(s, src, 0, false);
	cs_addr(s, dst, 0, true);
}

/* Solid fill of the bits selected by mask. */
static void emit_fill(cel_cmdbuf *cb, cel_buffer *buf, uint32_t pitch, uint32_t cpp,
		      struct rect r, uint32_t value, uint32_t mask)
{
	const uint32_t all = cpp == 4 ? ~0u : 0xffffu;
	const uint32_t format = cpp == 4 ? NV04_2D_COLOR_FORMAT_A8R8G8B8 :
					   NV04_2D_COLOR_FORMAT_A16R5G6B5;
	struct cel_stream *s = &cb->s;

	emit_surf2d(s, buf, pitch, buf, pitch, cpp);
	if (mask != all) {
		cs_set(s, SUBCH_PATTERN, NV04_PATTERN_COLOR_FORMAT, format);
		cs_set(s, SUBCH_PATTERN, NV04_PATTERN_MONO_COLOR1, mask | ~all);
	}
	cs_mthd(s, SUBCH_GDI, NV04_GDI_OPERATION, 2);
	cs_out(s, mask == all ? NV04_2D_OPERATION_SRCCOPY : NV04_2D_OPERATION_ROP_AND);
	cs_out(s, format);
	cs_mthd(s, SUBCH_GDI, NV04_GDI_COLOR1_A, 3);	/* colour, point, size */
	cs_out(s, value);
	cs_out(s, (uint32_t)r.x << 16 | (uint32_t)r.y);
	cs_out(s, (uint32_t)r.w << 16 | (uint32_t)r.h);
}

static uint32_t pack_color(cel_format f, uint32_t c)
{
	if (f != CEL_FMT_R5G6B5)
		return c;
	return (c >> 8 & 0xf800) | (c >> 5 & 0x07e0) | (c >> 3 & 0x001f);
}

void cel_clear(cel_cmdbuf *cb, uint32_t what, uint32_t argb, float depth, uint8_t stencil)
{
	cel_target *t = cb->target;
	uint32_t cpp;
	struct rect r;

	if (!begin_2d(cb))
		return;
	if (!t) {
		fail(cb, -EINVAL, "clear without a render target");
		return;
	}
	r = intersect(cb->scissor, target_rect(t));
	if (!r.w || !r.h)
		return;
	cpp = cel_format_cpp(t->desc.color);
	if (what & CEL_CLEAR_COLOR)
		emit_fill(cb, t->color, t->color_pitch, cpp, r, pack_color(t->desc.color, argb),
			  cpp == 4 ? ~0u : 0xffffu);
	if (!t->zeta || !(what & (CEL_CLEAR_DEPTH | CEL_CLEAR_STENCIL)))
		return;
	depth = CEL_MIN(CEL_MAX(depth, 0.0f), 1.0f);
	if (t->desc.depth == CEL_FMT_Z24S8) {
		uint32_t z = (uint32_t)((double)depth * 16777215.0 + 0.5);
		uint32_t mask = (what & CEL_CLEAR_DEPTH ? 0xffffff00u : 0) |
				(what & CEL_CLEAR_STENCIL ? 0xffu : 0);

		emit_fill(cb, t->zeta, t->zeta_pitch, 4, r, z << 8 | stencil, mask);
	} else if (what & CEL_CLEAR_DEPTH) {
		emit_fill(cb, t->zeta, t->zeta_pitch, 2, r,
			  (uint32_t)(depth * 65535.0f + 0.5f), 0xffff);
	}
}

void cel_fill_rect(cel_cmdbuf *cb, cel_target *t, int x, int y, int w, int h, uint32_t argb)
{
	uint32_t cpp = cel_format_cpp(t->desc.color);

	if (!owned(cb, t->dev) || !begin_2d(cb))
		return;
	if (!inside(t, x, y, w, h)) {
		fail(cb, -EINVAL, "fill rectangle leaves the target");
		return;
	}
	if (w && h)
		emit_fill(cb, t->color, t->color_pitch, cpp, (struct rect){ x, y, w, h },
			  pack_color(t->desc.color, argb), cpp == 4 ? ~0u : 0xffffu);
}

void cel_blit(cel_cmdbuf *cb, cel_target *dst, int dx, int dy, cel_target *src, int sx, int sy,
	      int w, int h)
{
	uint32_t cpp = cel_format_cpp(dst->desc.color);
	struct cel_stream *s = &cb->s;

	if (!owned(cb, dst->dev) || !owned(cb, src->dev) || !begin_2d(cb))
		return;
	if (cpp != cel_format_cpp(src->desc.color)) {
		fail(cb, -EINVAL, "blit between different pixel sizes");
		return;
	}
	if (!inside(dst, dx, dy, w, h) || !inside(src, sx, sy, w, h)) {
		fail(cb, -EINVAL, "blit rectangle leaves its surface");
		return;
	}
	if (!w || !h)
		return;
	emit_surf2d(s, dst->color, dst->color_pitch, src->color, src->color_pitch, cpp);
	cs_mthd(s, SUBCH_BLIT, NV15_BLIT_OPERATION, 4);
	cs_out(s, NV04_2D_OPERATION_SRCCOPY);
	cs_out(s, (uint32_t)sy << 16 | (uint32_t)sx);
	cs_out(s, (uint32_t)dy << 16 | (uint32_t)dx);
	cs_out(s, (uint32_t)h << 16 | (uint32_t)w);
}

/* One transfer within the limits of the class. */
static bool emit_m2mf(cel_cmdbuf *cb, cel_buffer *dst, uint32_t dst_offset, uint32_t dst_pitch,
		      cel_buffer *src, uint32_t src_offset, uint32_t src_pitch,
		      uint32_t line_bytes, uint32_t lines)
{
	struct cel_stream *s = &cb->s;

	if (!begin_2d(cb))
		return false;
	cs_mthd(s, SUBCH_M2MF, NV03_M2MF_DMA_IN, 2);
	cs_out(s, cel_dma_handle(src->domain));
	cs_out(s, cel_dma_handle(dst->domain));
	cs_mthd(s, SUBCH_M2MF, NV03_M2MF_OFFSET_IN, 8);
	cs_addr(s, src, src_offset, false);
	cs_addr(s, dst, dst_offset, true);
	cs_out(s, src_pitch);
	cs_out(s, dst_pitch);
	cs_out(s, line_bytes);
	cs_out(s, lines);
	cs_out(s, NV03_M2MF_FORMAT_BYTES);
	cs_out(s, 0);
	return true;
}

void cel_copy(cel_cmdbuf *cb, cel_buffer *dst, uint32_t dst_offset, uint32_t dst_pitch,
	      cel_buffer *src, uint32_t src_offset, uint32_t src_pitch, uint32_t line_bytes,
	      uint32_t lines)
{
	if (!owned(cb, dst->dev) || !owned(cb, src->dev) || !line_bytes || !lines)
		return;
	if (dst_offset + (uint64_t)dst_pitch * (lines - 1) + line_bytes > dst->size ||
	    src_offset + (uint64_t)src_pitch * (lines - 1) + line_bytes > src->size) {
		fail(cb, -EINVAL, "copy leaves its buffer");
		return;
	}
	if (line_bytes <= NV03_M2MF_LINE_LENGTH_MAX && src_pitch <= NV03_M2MF_PITCH_MAX &&
	    dst_pitch <= NV03_M2MF_PITCH_MAX) {
		while (lines) {
			uint32_t n = CEL_MIN(lines, NV03_M2MF_LINE_COUNT_MAX);

			if (!emit_m2mf(cb, dst, dst_offset, dst_pitch, src, src_offset, src_pitch,
				       line_bytes, n))
				return;
			src_offset += n * src_pitch;
			dst_offset += n * dst_pitch;
			lines -= n;
		}
		return;
	}
	/* Too wide for the pitch registers: single lines, which need no pitch. */
	for (; lines; lines--) {
		for (uint32_t at = 0, n; at < line_bytes; at += n) {
			n = CEL_MIN(line_bytes - at, NV03_M2MF_LINE_LENGTH_MAX & ~63u);
			if (!emit_m2mf(cb, dst, dst_offset + at, 0, src, src_offset + at, 0, n, 1))
				return;
		}
		src_offset += src_pitch;
		dst_offset += dst_pitch;
	}
}
