/* SPDX-License-Identifier: MIT */
/* Quads and text through libcelsius: one texture, two states, one vertex stream. */
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "fonts.h"
#include "player.h"

#define ATLAS_W		256u
#define ATLAS_H		128u
#define SMALL_Y		64u	/* 6x8 in cells of 8x8, below four rows of 8x16 */
#define HUGE_Y		88u	/* one row of 16x32 */
#define SLOT_BYTES	(GFX_QUADS * 4u * (uint32_t)sizeof(struct vtx))

static const char huge_set[] = " RT/0123456789:";	/* 16 fit */

__attribute__((format(printf, 2, 3)))
static int fail(struct gfx *g, const char *fmt, ...)
{
	const char *why = g->dev ? cel_last_error(g->dev) : "";
	size_t n;
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(g->error, sizeof(g->error), fmt, ap);
	va_end(ap);
	n = strlen(g->error);
	if (*why)
		snprintf(g->error + n, sizeof(g->error) - n, ": %s", why);
	return -1;
}

/* ================================================================= atlas */

static bool bit(uint32_t glyph, int x, int y)
{
	return x >= 0 && y >= 0 && x < 8 && y < 16 && vga8x16[glyph][y] << x & 0x80;
}

/* Scale2x: twice the size, with diagonals instead of stairs. */
static bool bit2(uint32_t glyph, int x, int y)
{
	int cx = x / 2, cy = y / 2, sx = x & 1 ? 1 : -1, sy = y & 1 ? 1 : -1;
	bool p = bit(glyph, cx, cy), h = bit(glyph, cx + sx, cy), v = bit(glyph, cx, cy + sy);
	bool ho = bit(glyph, cx - sx, cy), vo = bit(glyph, cx, cy - sy);

	return h == v && h != vo && v != ho ? h : p;
}

static int make_font(struct gfx *g)
{
	static uint8_t px[ATLAS_H][ATLAS_W];
	const cel_texture_desc desc = {
		.format = CEL_FMT_I8, .width = ATLAS_W, .height = ATLAS_H,
	};

	for (uint32_t c = 0; c < 128; c++)
		for (int y = 0; y < 16; y++)
			for (int x = 0; x < 8; x++)
				if (bit(c, x, y))
					px[c / 32 * 16 + (uint32_t)y][c % 32 * 8 + (uint32_t)x] = 255;
	for (uint32_t c = 0; c < 95; c++)
		for (uint32_t y = 0; y < 8; y++)
			for (uint32_t x = 0; x < 6; x++)
				if (tracker6x8[c][y] << x & 0x80)
					px[SMALL_Y + c / 32 * 8 + y][c % 32 * 8 + x] = 255;
	/* The 96th cell is the white spot. */
	for (uint32_t y = 0; y < 8; y++)
		memset(&px[SMALL_Y + 16 + y][ATLAS_W - 8], 255, 8);
	for (uint32_t i = 0; huge_set[i]; i++)
		for (int y = 0; y < 32; y++)
			for (int x = 0; x < 16; x++)
				if (bit2((uint8_t)huge_set[i], x, y))
					px[HUGE_Y + (uint32_t)y][i * 16 + (uint32_t)x] = 255;

	if (cel_texture_create(g->dev, &desc, &g->font) ||
	    cel_texture_upload(g->font, 0, 0, px, 0))
		return fail(g, "font");
	return 0;
}

/* ================================================================= setup */

int gfx_open(struct gfx *g, const struct gfx_desc *d)
{
	const cel_format color = d->bpp == 16 ? CEL_FMT_R5G6B5 : CEL_FMT_X8R8G8B8;
	uint32_t scale;
	int err;

	*g = (struct gfx){ .w = d->w, .h = d->h, .bpp = d->bpp, .vsync = d->vsync,
			   .validate = d->validate };
	err = cel_device_open(&(cel_device_desc){ .backend = d->backend, .validate = d->validate },
			      &g->dev);
	if (err) {
		g->dev = NULL;
		return fail(g, "cannot open the GPU: %s", strerror(-err));
	}
	cel_device_get_info(g->dev, &g->info);
	if (cel_cmdbuf_create(g->dev, &g->cb) ||
	    cel_buffer_create(g->dev, GFX_SLOTS * SLOT_BYTES, CEL_BUF_AGP, &g->vb))
		return fail(g, "GPU memory");
	g->map = cel_buffer_map(g->vb);
	if (make_font(g))
		return -1;
	g->opaque = cel_state_bake(g->dev, &(cel_state_desc){ .dither = d->bpp == 16 });
	g->blended = cel_state_bake(g->dev, &(cel_state_desc){
		.blend = CEL_BLEND_ALPHA,
		.alpha_func = NV_CMP_GREATER,
		.alpha_ref = 0,
		.tex = { g->font },
		.sampler[0] = { .min = CEL_FILTER_NEAREST, .mag = CEL_FILTER_NEAREST },
		.dither = d->bpp == 16,
	});
	if (!g->opaque || !g->blended)
		return fail(g, "GPU state");

	scale = d->w / 640 < d->h / 480 ? d->w / 640 : d->h / 480;
	scale = scale ? scale : 1;
	g->x0 = -(float)((d->w / scale - 640) / 2);
	g->y0 = -(float)((d->h / scale - 480) / 2);
	g->x1 = g->x0 + (float)d->w / (float)scale;
	g->y1 = g->y0 + (float)d->h / (float)scale;
	cel_mat4_ortho(&g->proj, g->x0, g->x1, g->y1, g->y0, -1, 1);

	/* The monitor last: from here on there is something to put back. */
	if (g->info.backend != CEL_BACKEND_SW && !d->offscreen) {
		if (cel_display_open(g->dev, d->w, d->h, color, &g->display)) {
			g->display = NULL;
			return fail(g, "display");
		}
	} else if (cel_target_create(g->dev, &(cel_target_desc){ d->w, d->h, color, CEL_FMT_NONE },
				     &g->off)) {
		return fail(g, "render target");
	}
	return 0;
}

int gfx_close(struct gfx *g)
{
	int err = 0;

	if (!g->dev)
		return 0;
	/* First, and whatever else is wrong. */
	if (g->display && cel_display_close(g->display))
		err = fail(g, "the monitor was not given back");
	if (cel_wait_idle(g->dev) && !err)
		err = fail(g, "waiting for the GPU on close");
	cel_state_free(g->opaque);
	cel_state_free(g->blended);
	if (g->font)
		cel_texture_destroy(g->font);
	if (g->off)
		cel_target_destroy(g->off);
	if (g->vb)
		cel_buffer_destroy(g->vb);
	if (g->cb)
		cel_cmdbuf_destroy(g->cb);
	cel_device_close(g->dev);
	g->dev = NULL;
	return err;
}

/* ================================================================ frames */

int gfx_begin(struct gfx *g)
{
	cel_target *to = g->display ? cel_display_backbuffer(g->display) : g->off;

	if (!to)
		return fail(g, "no back buffer");
	g->slot = (g->slot + 1) % GFX_SLOTS;
	if (g->fence[g->slot] && cel_wait_fence(g->dev, g->fence[g->slot], -1))
		return fail(g, "waiting for the GPU");
	g->v = (struct vtx *)(void *)(g->map + g->slot * SLOT_BYTES);
	g->quads = g->split = 0;

	cel_set_target(g->cb, to);
	cel_matrix(g->cb, CEL_MAT_PROJ, &g->proj);
	return 0;
}

void gfx_blend(struct gfx *g)
{
	g->split = g->quads;
}

int gfx_end(struct gfx *g)
{
	const uint32_t base = g->slot * SLOT_BYTES, stride = sizeof(struct vtx);
	const cel_validation *v;

	cel_vbuf(g->cb, CEL_ATTR_POS, g->vb, base, stride, CEL_F32x2);
	cel_vbuf(g->cb, CEL_ATTR_COLOR, g->vb, base + 8, stride, CEL_ARGB8);
	if (g->split) {
		cel_bind(g->cb, g->opaque);
		cel_draw_arrays(g->cb, CEL_QUADS, 0, g->split * 4);
	}
	if (g->quads > g->split) {
		cel_vbuf(g->cb, CEL_ATTR_TEX0, g->vb, base + 12, stride, CEL_F32x2);
		cel_bind(g->cb, g->blended);
		cel_draw_arrays(g->cb, CEL_QUADS, g->split * 4, (g->quads - g->split) * 4);
	}
	g->fence[g->slot] = cel_submit(g->cb);
	v = g->validate ? cel_cmdbuf_validation(g->cb) : NULL;
	if (v) {
		g->streams++;
		g->issues += v->errors + v->warnings;
		for (uint32_t i = 0; i < v->num_issues; i++)
			fprintf(stderr, "rt93-player: %s, dword %u: %s\n",
				v->issue[i].warning ? "warning" : "error", v->issue[i].dword,
				v->issue[i].text);
	}
	return g->fence[g->slot] ? 0 : fail(g, "the GPU did not take the frame");
}

int gfx_show(struct gfx *g)
{
	if (g->display && cel_display_present(g->display, g->vsync))
		return fail(g, "showing the frame");
	return 0;
}

int gfx_dump(struct gfx *g, const char *path)
{
	int err = cel_target_screenshot(g->display ? cel_display_backbuffer(g->display) : g->off,
					path);

	return err ? fail(g, "%s: %s", path, strerror(-err)) : 0;
}

/* ================================================================= quads */

#define WHITE_S		((ATLAS_W - 4.0f) / ATLAS_W)
#define WHITE_T		((SMALL_Y + 20.0f) / ATLAS_H)

/* The buffer is write-combined: in order, every byte, never read. */
static struct vtx *more(struct gfx *g)
{
	struct vtx *v = g->v;

	if (g->quads == GFX_QUADS) {
		g->dropped++;
		return NULL;
	}
	g->quads++;
	g->v += 4;
	return v;
}

void quad(struct gfx *g, float x, float y, float w, float h, uint32_t top, uint32_t bottom)
{
	struct vtx *v = more(g);

	if (!v)
		return;
	v[0] = (struct vtx){ x, y, top, WHITE_S, WHITE_T };
	v[1] = (struct vtx){ x + w, y, top, WHITE_S, WHITE_T };
	v[2] = (struct vtx){ x + w, y + h, bottom, WHITE_S, WHITE_T };
	v[3] = (struct vtx){ x, y + h, bottom, WHITE_S, WHITE_T };
}

void slab(struct gfx *g, float x, float w, float atop, float abot, float btop, float bbot,
	  uint32_t top, uint32_t bottom)
{
	struct vtx *v = more(g);

	if (!v)
		return;
	v[0] = (struct vtx){ x, atop, top, WHITE_S, WHITE_T };
	v[1] = (struct vtx){ x + w, btop, top, WHITE_S, WHITE_T };
	v[2] = (struct vtx){ x + w, bbot, bottom, WHITE_S, WHITE_T };
	v[3] = (struct vtx){ x, abot, bottom, WHITE_S, WHITE_T };
}

static const struct { float w, h; } cell[] = {
	[SMALL] = { 6, 8 }, [LARGE] = { 8, 16 }, [HUGE_] = { 16, 32 },
};

float text_width(enum font f, const char *s)
{
	return (float)strlen(s) * cell[f].w;
}

void text_n(struct gfx *g, enum font f, float x, float y, uint32_t top, uint32_t bottom,
	    const char *s, size_t n)
{
	const float w = cell[f].w, h = cell[f].h;
	const float ds = w / ATLAS_W, dt = h / ATLAS_H;

	for (; n && *s; s++, n--, x += w) {
		uint32_t c = (uint8_t)*s, px, py;
		struct vtx *v;
		float s0, t0;

		if (c == ' ')
			continue;
		if (c > 126)
			c = '?';
		if (f == SMALL) {
			if (c < ' ')
				continue;
			px = (c - ' ') % 32 * 8;
			py = SMALL_Y + (c - ' ') / 32 * 8;
		} else if (f == LARGE) {
			px = c % 32 * 8;
			py = c / 32 * 16;
		} else {
			const char *at = strchr(huge_set, (int)c);

			if (!at)
				continue;
			px = (uint32_t)(at - huge_set) * 16;
			py = HUGE_Y;
		}
		v = more(g);
		if (!v)
			return;
		s0 = (float)px / ATLAS_W;
		t0 = (float)py / ATLAS_H;
		v[0] = (struct vtx){ x, y, top, s0, t0 };
		v[1] = (struct vtx){ x + w, y, top, s0 + ds, t0 };
		v[2] = (struct vtx){ x + w, y + h, bottom, s0 + ds, t0 + dt };
		v[3] = (struct vtx){ x, y + h, bottom, s0, t0 + dt };
	}
}

void text(struct gfx *g, enum font f, float x, float y, uint32_t c, const char *s)
{
	text_n(g, f, x, y, c, c, s, SIZE_MAX);
}
