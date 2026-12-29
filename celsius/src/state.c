/* SPDX-License-Identifier: MIT */
/* Pipeline state objects: descriptors compiled to method words. */
#include <stdlib.h>

#include "internal.h"

static uint32_t tex_hw_format(cel_format f, bool rect)
{
	switch (f) {
	case CEL_FMT_A8R8G8B8:
		return rect ? NV10TCL_TX_FMT_A8R8G8B8_RECT : NV10TCL_TX_FMT_A8R8G8B8;
	case CEL_FMT_X8R8G8B8:	/* RECT has no X8 variant: alpha is whatever is stored */
		return rect ? NV10TCL_TX_FMT_A8R8G8B8_RECT : NV10TCL_TX_FMT_X8R8G8B8;
	case CEL_FMT_R5G6B5:
		return rect ? NV10TCL_TX_FMT_R5G6B5_RECT : NV10TCL_TX_FMT_R5G6B5;
	case CEL_FMT_A1R5G5B5:
		return rect ? NV10TCL_TX_FMT_A1R5G5B5_RECT : NV10TCL_TX_FMT_A1R5G5B5;
	case CEL_FMT_I8:
		return rect ? NV10TCL_TX_FMT_I8_RECT : NV10TCL_TX_FMT_I8;
	case CEL_FMT_A4R4G4B4:
		return NV10TCL_TX_FMT_A4R4G4B4;
	case CEL_FMT_DXT1:
		return NV10TCL_TX_FMT_DXT1;
	case CEL_FMT_DXT3:
		return NV10TCL_TX_FMT_DXT3;
	case CEL_FMT_DXT5:
		return NV10TCL_TX_FMT_DXT5;
	default:
		return NV10TCL_TX_FMT_L8;
	}
}

static void emit_texture(struct cel_stream *s, uint32_t unit, const cel_texture *tex,
			 const cel_sampler *samp)
{
	const cel_texture_desc *d;
	uint32_t format, wrap_s, wrap_t, min, mag, enable;
	bool rect;

	if (!tex) {
		cs_set(s, SUBCH_3D, NV10TCL_TX_ENABLE(unit), 0);
		return;
	}
	d = &tex->desc;
	rect = d->kind == CEL_TEX_RECT;

	wrap_s = samp->wrap_s;
	wrap_t = samp->wrap_t;
	if (d->kind != CEL_TEX_2D) {
		wrap_s = wrap_t = CEL_WRAP_CLAMP;
	} else {
		wrap_s = wrap_s ? wrap_s : (uint32_t)CEL_WRAP_REPEAT;
		wrap_t = wrap_t ? wrap_t : (uint32_t)CEL_WRAP_REPEAT;
	}
	min = samp->min;
	if (min == CEL_FILTER_DEFAULT)
		min = CEL_FILTER_TRILINEAR;
	if (d->levels == 1 && min > CEL_FILTER_LINEAR)
		min = min == CEL_FILTER_NEAREST_MIP_NEAREST ||
		      min == CEL_FILTER_NEAREST_MIP_LINEAR ? CEL_FILTER_NEAREST :
							     CEL_FILTER_LINEAR;
	mag = samp->mag == CEL_FILTER_NEAREST ? CEL_FILTER_NEAREST : CEL_FILTER_LINEAR;

	format = (tex->buf->domain == CEL_BUF_AGP ? NV10TCL_TX_FORMAT_DMA1 :
						    NV10TCL_TX_FORMAT_DMA0) |
		 (d->kind == CEL_TEX_CUBE ? NV10TCL_TX_FORMAT_CUBE_MAP : 0) |
		 NV10TCL_TX_FORMAT_ORIGIN_CORNER |
		 tex_hw_format(d->format, rect) << NV10TCL_TX_FORMAT_FORMAT_SHIFT |
		 d->levels << NV10TCL_TX_FORMAT_LEVELS_SHIFT |
		 cel_log2(d->width) << NV10TCL_TX_FORMAT_LOG2_U_SHIFT |
		 cel_log2(d->height) << NV10TCL_TX_FORMAT_LOG2_V_SHIFT |
		 wrap_s << NV10TCL_TX_ADDRESS_S_SHIFT |
		 wrap_t << NV10TCL_TX_ADDRESS_T_SHIFT;
	enable = NV10TCL_TX_ENABLE_ENABLE | (d->levels - 1) << NV10TCL_TX_ENABLE_LOD_MAX_SHIFT;

	if (rect) {
		cs_set(s, SUBCH_3D, NV10TCL_TX_NPOT_PITCH(unit), tex->pitch << 16);
		cs_set(s, SUBCH_3D, NV10TCL_TX_NPOT_SIZE(unit), d->width << 16 | d->height);
	}
	cs_mthd(s, SUBCH_3D, NV10TCL_TX_OFFSET(unit), 1);
	cs_addr(s, tex->buf, 0, false);
	cs_set(s, SUBCH_3D, NV10TCL_TX_FORMAT(unit), format);
	cs_set(s, SUBCH_3D, NV10TCL_TX_FILTER(unit),
	       min << NV10TCL_TX_FILTER_MIN_SHIFT | mag << NV10TCL_TX_FILTER_MAG_SHIFT);
	cs_set(s, SUBCH_3D, NV10TCL_TX_ENABLE(unit), enable);
}

static uint32_t texgen_mode(cel_texgen mode, uint32_t coord)
{
	switch (mode) {
	case CEL_TEXGEN_OBJECT_LINEAR:
	case CEL_TEXGEN_EYE_LINEAR:
		return mode;
	case CEL_TEXGEN_SPHERE_MAP:
		return coord < 2 ? mode : 0;
	case CEL_TEXGEN_REFLECTION_MAP:
	case CEL_TEXGEN_NORMAL_MAP:
		return coord < 3 ? mode : 0;
	default:
		return 0;
	}
}

static bool texgen_uses_normal(cel_texgen mode)
{
	return mode == CEL_TEXGEN_NORMAL_MAP || mode == CEL_TEXGEN_REFLECTION_MAP ||
	       mode == CEL_TEXGEN_SPHERE_MAP;
}

static const char *check_desc(const cel_device *dev, const cel_state_desc *d)
{
	for (uint32_t i = 0; i < 2; i++)
		if (d->tex[i] && d->tex[i]->dev != dev)
			return "texture belongs to another device";
	for (uint32_t i = 0; i < 2; i++)
		if (d->tex[i] && d->tex[i]->desc.kind == CEL_TEX_CUBE && d->sampler[i].cube_q &&
		    (d->sampler[i].matrix || d->sampler[i].texgen))
			return "cube_q together with a texture matrix or texgen, which set q themselves";
	if (d->depth && (d->depth & 0xffff) >> 3 != NV_CMP_NEVER >> 3)
		return "unknown depth function";
	if (d->alpha_func && d->alpha_func >> 3 != NV_CMP_NEVER >> 3)
		return "unknown alpha function";
	if (d->stencil.func && d->stencil.func >> 3 != NV_CMP_NEVER >> 3)
		return "unknown stencil function";
	return NULL;
}

cel_state *cel_state_bake(cel_device *dev, const cel_state_desc *desc)
{
	const cel_rc_desc *rc = desc->combiner;
	const cel_stencil *st = &desc->stencil;
	uint32_t light_model = 0, color_mask = 0;
	const char *why;
	cel_rc_words w;
	cel_state *state;
	struct cel_stream *s;

	why = check_desc(dev, desc);
	if (!rc)
		rc = desc->tex[0] ? &cel_rc_preset_modulate : &cel_rc_preset_color;
	if (why || cel_rc_encode(rc, &w, &why)) {
		cel_set_error(dev, -EINVAL, "cel_state_bake: %s", why);
		return NULL;
	}
	state = calloc(1, sizeof(*state));
	if (!state)
		return NULL;
	s = &state->s;
	state->dev = dev;
	state->info.color_material = desc->lighting ? desc->color_material & 0xf : 0;
	state->info.lighting = desc->lighting;
	state->info.needs_normal_matrix = desc->lighting ||
					  texgen_uses_normal(desc->sampler[0].texgen) ||
					  texgen_uses_normal(desc->sampler[1].texgen);
	for (int i = 0; i < 2; i++) {
		const cel_sampler *samp = &desc->sampler[i];
		bool cube = desc->tex[i] && desc->tex[i]->desc.kind == CEL_TEX_CUBE;
		bool user = samp->matrix || samp->texgen;

		state->info.tex[i] = desc->tex[i] ? desc->tex[i]->buf : NULL;
		state->info.tx_matrix[i] = user || (cube && !samp->cube_q);
		state->info.tx_form[i] = !cube ? CEL_TX_USER : user ? CEL_TX_USER_CUBE : CEL_TX_CUBE;
	}
	state->info.uses_depth = desc->depth != CEL_DEPTH_OFF;
	state->info.uses_stencil = st->enable;
	if (!cel_stream_reserve(s, 128))
		goto fail;

	emit_texture(s, 0, desc->tex[0], &desc->sampler[0]);
	emit_texture(s, 1, desc->tex[1], &desc->sampler[1]);

	cs_mthd(s, SUBCH_3D, NV10TCL_RC_IN_ALPHA(0), sizeof(w) / 4);
	memcpy(&s->dw[s->n], &w, sizeof(w));
	s->n += sizeof(w) / 4;

	if (desc->secondary_color)
		light_model |= NV10TCL_LIGHT_MODEL_SEPARATE_SPECULAR |
			       (desc->lighting ? 0 : NV10TCL_LIGHT_MODEL_VERTEX_SPECULAR);
	if (desc->local_viewer)
		light_model |= NV10TCL_LIGHT_MODEL_LOCAL_VIEWER;
	cs_mthd(s, SUBCH_3D, NV10TCL_LIGHT_MODEL, 2);
	cs_out(s, light_model);
	cs_out(s, state->info.color_material);
	cs_set(s, SUBCH_3D, NV10TCL_SEPARATE_SPECULAR_ENABLE, desc->secondary_color);

	cs_mthd(s, SUBCH_3D, NV10TCL_ALPHA_FUNC_ENABLE, 6);
	cs_out(s, desc->alpha_func != 0);
	cs_out(s, desc->blend != CEL_BLEND_OFF);
	cs_out(s, desc->cull != CEL_CULL_NONE);
	cs_out(s, state->info.uses_depth);
	cs_out(s, desc->dither);
	cs_out(s, desc->lighting);

	/* STENCIL_ENABLE .. SHADE_MODEL are consecutive methods. */
	if (!(desc->color_write_disable & CEL_NO_RED))
		color_mask |= NV10TCL_COLOR_MASK_R;
	if (!(desc->color_write_disable & CEL_NO_GREEN))
		color_mask |= NV10TCL_COLOR_MASK_G;
	if (!(desc->color_write_disable & CEL_NO_BLUE))
		color_mask |= NV10TCL_COLOR_MASK_B;
	if (!(desc->color_write_disable & CEL_NO_ALPHA))
		color_mask |= NV10TCL_COLOR_MASK_A;
	cs_mthd(s, SUBCH_3D, NV10TCL_STENCIL_ENABLE,
		(NV10TCL_SHADE_MODEL - NV10TCL_STENCIL_ENABLE) / 4 + 1);
	cs_out(s, st->enable);
	cs_out(s, 0);				/* polygon offset for points, */
	cs_out(s, 0);				/* lines, */
	cs_out(s, desc->polygon_offset);	/* and triangles */
	cs_out(s, desc->alpha_func ? desc->alpha_func : NV_CMP_ALWAYS);
	cs_out(s, desc->alpha_ref);
	cs_out(s, desc->blend >> 16);
	cs_out(s, desc->blend & 0xffff);
	cs_out(s, desc->blend_color);
	cs_out(s, desc->blend_equation ? desc->blend_equation : NV_BLEND_EQ_ADD);
	cs_out(s, state->info.uses_depth ? desc->depth & 0xffff : NV_CMP_ALWAYS);
	cs_out(s, color_mask);
	cs_out(s, desc->depth >> 16 & 1);
	cs_out(s, st->enable ? st->write_mask : 0xff);
	cs_out(s, st->func ? st->func : NV_CMP_ALWAYS);
	cs_out(s, st->ref);
	cs_out(s, st->enable ? st->read_mask : 0xff);
	cs_out(s, st->enable ? st->fail : NV_STENCIL_KEEP);
	cs_out(s, st->enable ? st->zfail : NV_STENCIL_KEEP);
	cs_out(s, st->enable ? st->zpass : NV_STENCIL_KEEP);
	cs_out(s, desc->flat_shade ? NV10TCL_SHADE_MODEL_FLAT : NV10TCL_SHADE_MODEL_SMOOTH);

	cs_mthd(s, SUBCH_3D, NV10TCL_POLYGON_OFFSET_FACTOR, 2);
	cs_outf(s, desc->polygon_offset_factor);
	cs_outf(s, desc->polygon_offset_units);

	cs_mthd(s, SUBCH_3D, NV10TCL_CULL_FACE, 3);
	cs_out(s, desc->cull == CEL_CULL_FRONT ? NV10TCL_CULL_FACE_FRONT :
						 NV10TCL_CULL_FACE_BACK);
	cs_out(s, NV10TCL_FRONT_FACE_CCW);
	cs_out(s, desc->normalize);

	cs_mthd(s, SUBCH_3D, NV10TCL_TX_GEN_MODE(0, 0), 10);
	for (uint32_t u = 0; u < 2; u++)
		for (uint32_t c = 0; c < 4; c++)
			cs_out(s, texgen_mode(desc->sampler[u].texgen, c));
	for (uint32_t u = 0; u < 2; u++)
		cs_out(s, state->info.tx_matrix[u]);

	if (s->err)
		goto fail;
	return state;
fail:
	cel_set_error(dev, -ENOMEM, "cel_state_bake: out of memory");
	cel_state_free(state);
	return NULL;
}

void cel_state_free(cel_state *state)
{
	if (!state)
		return;
	cel_stream_free(&state->s);
	free(state);
}

const uint32_t *cel_state_words(const cel_state *state, size_t *num_dwords)
{
	*num_dwords = state->s.n;
	return state->s.dw;
}
