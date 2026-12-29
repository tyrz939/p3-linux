/* SPDX-License-Identifier: MIT */
/* Register combiner encoder and ready-made setups. */
#include "internal.h"

/* -------------------------------------------------------------- presets */

#define NORMAL(src)	((src) | CEL_RC_EXPAND_NORMAL)
#define A(src)		((src) | CEL_RC_ALPHA)

/* Final combiner that shows SPARE0 (times nothing) and its alpha. */
#define FINAL_SPARE0 \
	.a = CEL_RC_ONE, .b = CEL_RC_SPARE0, .g = A(CEL_RC_SPARE0)

const cel_rc_desc cel_rc_preset_color = {
	.num_stages = 1,
	.stage[0] = {
		.rgb = { .a = CEL_RC_PRIMARY, .b = CEL_RC_ONE, .out_ab = CEL_RC_SPARE0 },
		.alpha = { .a = A(CEL_RC_PRIMARY), .b = CEL_RC_ONE, .out_ab = CEL_RC_SPARE0 },
	},
	FINAL_SPARE0,
	.d = CEL_RC_SECONDARY,
};

const cel_rc_desc cel_rc_preset_modulate = {
	.num_stages = 1,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_PRIMARY, .out_ab = CEL_RC_SPARE0 },
		.alpha = { .a = A(CEL_RC_TEX0), .b = A(CEL_RC_PRIMARY),
			   .out_ab = CEL_RC_SPARE0 },
	},
	FINAL_SPARE0,
	.d = CEL_RC_SECONDARY,
};

const cel_rc_desc cel_rc_preset_replace = {
	.num_stages = 1,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_ONE, .out_ab = CEL_RC_SPARE0 },
		.alpha = { .a = A(CEL_RC_TEX0), .b = CEL_RC_ONE, .out_ab = CEL_RC_SPARE0 },
	},
	FINAL_SPARE0,
};

const cel_rc_desc cel_rc_preset_lightmap_2x = {
	.num_stages = 2,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_PRIMARY, .out_ab = CEL_RC_SPARE0 },
		.alpha = { .a = A(CEL_RC_TEX0), .b = A(CEL_RC_PRIMARY),
			   .out_ab = CEL_RC_SPARE0 },
	},
	.stage[1] = {
		.rgb = { .a = CEL_RC_SPARE0, .b = CEL_RC_TEX1, .out_ab = CEL_RC_SPARE0,
			 .scale = CEL_RC_SCALE_2 },
		.alpha = { .a = A(CEL_RC_SPARE0), .b = CEL_RC_ONE, .out_ab = CEL_RC_SPARE0 },
	},
	FINAL_SPARE0,
	.d = CEL_RC_SECONDARY,
};

/* The final combiner's unsigned inputs clamp a negative N.L to zero. */
const cel_rc_desc cel_rc_preset_dot3_diffuse = {
	.num_stages = 1,
	.stage[0] = {
		.rgb = { .a = NORMAL(CEL_RC_TEX0), .b = NORMAL(CEL_RC_TEX1),
			 .out_ab = CEL_RC_SPARE0, .dot_ab = true },
	},
	.a = CEL_RC_SPARE0,
	.b = CEL_RC_PRIMARY,
	.g = CEL_RC_SPARE0,	/* blue: the dot product */
};

const cel_rc_desc cel_rc_preset_dot3_diffuse_albedo = {
	.num_stages = 1,
	.stage[0] = {
		.rgb = { .a = NORMAL(CEL_RC_TEX0), .b = NORMAL(CEL_RC_PRIMARY),
			 .out_ab = CEL_RC_SPARE0, .dot_ab = true },
	},
	.a = CEL_RC_SPARE0,
	.b = CEL_RC_TEX1,
	.d = CEL_RC_E_TIMES_F,	/* ambient */
	.e = CEL_RC_TEX1,
	.f = CEL_RC_CONST1,
	.g = A(CEL_RC_TEX1),
};

/* (N.H)^4: squared once in stage 1 and once more by E*F. */
const cel_rc_desc cel_rc_preset_dot3_specular = {
	.num_stages = 2,
	.stage[0] = {
		.rgb = { .a = NORMAL(CEL_RC_TEX0), .b = NORMAL(CEL_RC_TEX1),
			 .out_ab = CEL_RC_SPARE0, .dot_ab = true },
	},
	.stage[1] = {
		.rgb = { .a = CEL_RC_SPARE0, .b = CEL_RC_SPARE0, .out_ab = CEL_RC_SPARE0 },
	},
	.a = CEL_RC_E_TIMES_F,
	.b = CEL_RC_PRIMARY,
	.e = CEL_RC_SPARE0,
	.f = CEL_RC_SPARE0,
	.g = CEL_RC_SPARE0,
};

const cel_rc_desc cel_rc_preset_atten_2d1d = {
	.num_stages = 1,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_ONE, .c = CEL_RC_TEX1, .d = CEL_RC_ONE,
			 .out_sum = CEL_RC_SPARE0 },
		.alpha = { .a = A(CEL_RC_TEX0), .b = CEL_RC_ONE, .c = A(CEL_RC_TEX1),
			   .d = CEL_RC_ONE, .out_sum = CEL_RC_SPARE0 },
	},
	.a = CEL_RC_SPARE0 | CEL_RC_INVERT,
	.b = CEL_RC_PRIMARY,
	.g = A(CEL_RC_SPARE0) | CEL_RC_INVERT,
};

const cel_rc_desc cel_rc_preset_water_fresnel = {
	.num_stages = 1,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX0, .b = A(CEL_RC_PRIMARY),
			 .c = CEL_RC_TEX1, .d = A(CEL_RC_PRIMARY) | CEL_RC_INVERT,
			 .out_sum = CEL_RC_SPARE0 },
		.alpha = { .a = A(CEL_RC_PRIMARY), .b = CEL_RC_ONE, .out_ab = CEL_RC_SPARE0 },
	},
	FINAL_SPARE0,
	.d = CEL_RC_SECONDARY,
};

const cel_rc_desc cel_rc_preset_cel_ramp = {
	.num_stages = 2,
	.stage[0] = {
		.rgb = { .a = CEL_RC_TEX0, .b = CEL_RC_TEX1, .out_ab = CEL_RC_SPARE0 },
		.alpha = { .a = A(CEL_RC_TEX1), .b = A(CEL_RC_PRIMARY),
			   .out_ab = CEL_RC_SPARE0 },
	},
	.stage[1] = {
		.rgb = { .a = CEL_RC_SPARE0, .b = CEL_RC_PRIMARY, .out_ab = CEL_RC_SPARE0 },
		.alpha = { .a = A(CEL_RC_SPARE0), .b = CEL_RC_ONE, .out_ab = CEL_RC_SPARE0 },
	},
	FINAL_SPARE0,
};

int cel_rc_add_fog(cel_rc_desc *rc)
{
	if (rc->a != CEL_RC_ONE || rc->c != CEL_RC_ZERO)
		return -EBUSY;
	if (rc->d != CEL_RC_ZERO &&
	    ((rc->d & 0xf) >= CEL_RC_SPARE0_PLUS_SECONDARY || rc->e || rc->f))
		return -EBUSY;
	rc->a = CEL_RC_FOG | CEL_RC_ALPHA;
	rc->c = CEL_RC_FOG;
	/* Colour that skips A*B must fade as well: D becomes E*F. */
	if (rc->d != CEL_RC_ZERO) {
		rc->e = CEL_RC_FOG | CEL_RC_ALPHA;
		rc->f = rc->d;
		rc->d = CEL_RC_E_TIMES_F;
	}
	return 0;
}

/* -------------------------------------------------------------- encoder */

static bool source_exists(uint32_t src)
{
	return src <= CEL_RC_SECONDARY || src == CEL_RC_TEX0 || src == CEL_RC_TEX1 ||
	       src == CEL_RC_SPARE0 || src == CEL_RC_SPARE1;
}

static bool writable(uint32_t reg)
{
	return reg == CEL_RC_DISCARD || (source_exists(reg) && reg >= CEL_RC_PRIMARY);
}

static const char *encode_portion(const cel_rc_portion *p, bool rgb, uint32_t *in, uint32_t *out)
{
	const uint8_t var[4] = { p->a, p->b, p->c, p->d };

	for (int i = 0; i < 4; i++) {
		if (!source_exists(var[i] & 0xf))
			return "register is not readable in a general combiner";
		if ((var[i] & 0x1f) == (CEL_RC_FOG | CEL_RC_ALPHA))
			return "fog alpha is only available in the final combiner";
	}
	if (!writable(p->out_ab) || !writable(p->out_cd) || !writable(p->out_sum))
		return "register is not writable";
	if ((p->out_ab && (p->out_ab == p->out_cd || p->out_ab == p->out_sum)) ||
	    (p->out_cd && p->out_cd == p->out_sum))
		return "two outputs write the same register";
	if (p->dot_ab || p->dot_cd) {
		if (!rgb)
			return "dot products exist only in the RGB portion";
		if (p->out_sum)
			return "the sum output cannot be used with a dot product";
	}
	if (p->scale > CEL_RC_SCALE_HALF)
		return "unknown scale";
	if (p->bias && p->scale > CEL_RC_SCALE_2)
		return "bias only combines with scale 1 or 2";

	*in = NV10TCL_RC_IN(p->a, p->b, p->c, p->d);
	*out = (uint32_t)p->out_cd << NV10TCL_RC_OUT_CD_SHIFT |
	       (uint32_t)p->out_ab << NV10TCL_RC_OUT_AB_SHIFT |
	       (uint32_t)p->out_sum << NV10TCL_RC_OUT_SUM_SHIFT |
	       (uint32_t)p->scale << NV10TCL_RC_OUT_SCALE_SHIFT |
	       (p->dot_cd ? NV10TCL_RC_OUT_CD_DOT_PRODUCT : 0) |
	       (p->dot_ab ? NV10TCL_RC_OUT_AB_DOT_PRODUCT : 0) |
	       (p->mux ? NV10TCL_RC_OUT_MUX_SUM : 0) |
	       (p->bias ? NV10TCL_RC_OUT_BIAS_NEGATIVE_ONE_HALF : 0);
	return NULL;
}

static const char *check_final(const cel_rc_desc *rc)
{
	const uint8_t var[7] = { rc->a, rc->b, rc->c, rc->d, rc->e, rc->f, rc->g };

	for (int i = 0; i < 7; i++) {
		uint32_t src = var[i] & 0xf;

		if (var[i] >> 5 > 1)
			return "final combiner inputs only take UNSIGNED or INVERT mappings";
		if (src >= CEL_RC_SPARE0_PLUS_SECONDARY) {
			if (i > 3)
				return "E, F and G cannot read a computed register";
			if (!i && src == CEL_RC_SPARE0_PLUS_SECONDARY)
				return "A cannot read SPARE0_PLUS_SECONDARY";
			if (var[i] & CEL_RC_ALPHA)
				return "computed registers have no alpha";
		} else if (!source_exists(src)) {
			return "unknown register in the final combiner";
		}
	}
	return NULL;
}

int cel_rc_encode(const cel_rc_desc *rc, cel_rc_words *out, const char **why)
{
	const char *msg = NULL;

	*out = (cel_rc_words){ 0 };
	if (rc->num_stages < 1 || rc->num_stages > 2)
		msg = "combiners have one or two stages";
	for (uint32_t i = 0; !msg && i < rc->num_stages; i++) {
		msg = encode_portion(&rc->stage[i].rgb, true, &out->in_rgb[i], &out->out_rgb[i]);
		if (!msg)
			msg = encode_portion(&rc->stage[i].alpha, false, &out->in_alpha[i],
					     &out->out_alpha[i]);
	}
	if (!msg)
		msg = check_final(rc);
	if (why)
		*why = msg;
	if (msg)
		return -EINVAL;

	out->out_rgb[1] |= NV10TCL_RC_OUT_RGB1_STAGES(rc->num_stages);
	out->color[0] = rc->color0;
	out->color[1] = rc->color1;
	out->final[0] = NV10TCL_RC_IN(rc->a, rc->b, rc->c, rc->d);
	out->final[1] = NV10TCL_RC_IN(rc->e, rc->f, rc->g, 0) |
			(rc->clamp_color_sum ? NV10TCL_RC_FINAL1_COLOR_SUM_CLAMP : 0);
	return 0;
}
