/* SPDX-License-Identifier: MIT */
/*
 * The screen, 640x480:
 *
 *	 6..44	header: title, what plays the sound, load, volume
 *	50..454	left: the songs by bank; right: the song, oscilloscope, tracks
 *	460..476 footer: keys
 *
 * over copper bars and a starfield that move with the drums. Everything is made anew each
 * frame, from the snapshot, on the stack.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "player.h"

/* RT // 93's colours (theme.rs). */
#define INK		0xffdae6ffu
#define STEEL		0xff8aa0d0u
#define DIM		0xff5e729eu
#define FAINT		0xff364466u
#define CYAN		0xff42f4ffu
#define AMBER		0xffffca4au
#define AMBER_HOT	0xfffff2a8u
#define PHOSPHOR	0xff44ff8au
#define MAGENTA		0xffff50bcu
#define COPPER		0xffff8840u
#define RED		0xffff3a5cu
#define PANEL		0xae0c1224u
#define WELL		0xd8050812u
#define BEVEL_HI	0xff5872acu
#define BEVEL_LO	0xff04060eu

#define LIST_X		8.0f
#define LIST_W		248.0f
#define SIDE_X		262.0f
#define SIDE_W		370.0f
#define IN_X		(SIDE_X + 9)	/* inside the panels on the right */
#define IN_W		352.0f
#define ROW_H		14.0f
#define HORIZON		306.0f

static float clampf(float x, float lo, float hi)
{
	return x < lo ? lo : x > hi ? hi : x;
}

static uint32_t alpha(uint32_t c, float a)
{
	return (c & 0xffffffu) | (uint32_t)(clampf(a, 0, 1) * (float)(c >> 24)) << 24;
}

/* c at k of its brightness */
static uint32_t shade(uint32_t c, float k)
{
	const uint32_t f = (uint32_t)(clampf(k, 0, 1) * 256);

	return (c & 0xff000000u) | ((c & 0xff00ffu) * f >> 8 & 0xff00ffu) |
	       ((c & 0xff00u) * f >> 8 & 0xff00u);
}

static uint32_t mix(uint32_t a, uint32_t b, float k)
{
	return shade(a, 1 - k) + (shade(b, k) & 0xffffffu);
}

/* ================================================================= parts */

static void box(struct gfx *g, float x, float y, float w, float h, uint32_t fill)
{
	rect(g, x, y, w, h, fill);
	rect(g, x, y, w, 1, BEVEL_HI);
	rect(g, x, y + 1, 1, h - 1, shade(BEVEL_HI, 0.7f));
	rect(g, x + 1, y + h - 1, w - 1, 1, BEVEL_LO);
	rect(g, x + w - 1, y + 1, 1, h - 2, BEVEL_LO);
}

/* With a title strip 13 high; what it holds starts at y + 14. */
static void panel(struct gfx *g, float x, float y, float w, float h, const char *title)
{
	box(g, x, y, w, h, PANEL);
	quad(g, x + 1, y + 1, w - 2, 12, 0xff2a3c70u, 0xff141c38u);
	rect(g, x + 1, y + 13, w - 2, 1, 0xff34508cu);
	rect(g, x + 5, y + 4, 3, 6, AMBER);
	text(g, SMALL, x + 12, y + 3, INK, title);
}

static void text_right(struct gfx *g, enum font f, float right, float y, uint32_t c, const char *s)
{
	text(g, f, right - text_width(f, s), y, c, s);
}

/* "LABEL value", and returns where the next one goes. */
static float field(struct gfx *g, float x, float y, const char *label, uint32_t c, const char *value)
{
	text(g, SMALL, x, y, DIM, label);
	x += text_width(SMALL, label) + 6;
	text(g, SMALL, x, y, c, value);
	return x + text_width(SMALL, value);
}

/* n cells of which `lit` (a fraction of n) are on; the last one fades in. */
static void cells(struct gfx *g, float x, float y, float step, float h, int n, float lit,
		  uint32_t (*color)(float at))
{
	for (int i = 0; i < n; i++) {
		const uint32_t c = color((float)i / (float)n);

		rect(g, x + (float)i * step, y, step - 1, h,
		     shade(c, 0.17f + 0.83f * clampf(lit - (float)i, 0, 1)));
	}
}

static uint32_t meter_color(float at)
{
	return at < 0.62f ? PHOSPHOR : at < 0.85f ? AMBER : RED;
}

static uint32_t volume_color(float at)
{
	(void)at;
	return CYAN;
}

const char *ui_bank_tag(const char *bank)
{
	static char tag[8];
	size_t n;

	if (!bank)
		return "";
	if (!strncmp(bank, "PROJECT", 7))
		return "BOOT";
	if (!strncmp(bank, "BOOTSTRAP v2", 12))
		return "BOOT2";
	if (!strncmp(bank, "SKETCH", 6))
		return "SKETCH";
	n = strcspn(bank, " ");
	n = n < sizeof(tag) - 1 ? n : sizeof(tag) - 1;
	memcpy(tag, bank, n);
	tag[n] = '\0';
	return tag;
}

static uint32_t bank_color(int bank)
{
	static const uint32_t c[] = { MAGENTA, PHOSPHOR, COPPER, CYAN, AMBER };

	return c[(uint32_t)bank % 5];
}

/* ============================================================== backdrop */

static float hash(uint32_t *seed)	/* 0 to 1 */
{
	*seed = *seed * 1664525u + 1013904223u;
	return (float)(*seed >> 8) / 16777216.0f;
}

static bool is_drum(const char *name)
{
	static const char *const drums[] = {
		"kick", "drum", "taiko", "beat", "stomp", "boom", "frame", "foot", "snare", "motor",
	};

	for (size_t i = 0; i < sizeof(drums) / sizeof(drums[0]); i++)
		if (strstr(name, drums[i]))
			return true;
	return false;
}

static void feel_beat(struct ui *u, const rt93_snapshot *s, float dt)
{
	float hit = 0;

	if (s->song != u->beat_song) {
		u->beat_song = s->song;
		u->beat_tracks = 0;
		for (uint32_t t = 0; s->song >= 0 && t < s->tracks && t < RT93_TRACKS; t++) {
			const char *name = rt93_track_name(u->player, s->song, (int)t);

			if (name && is_drum(name))
				u->beat_tracks |= 1u << t;
		}
		if (!u->beat_tracks)	/* then every note counts, but less */
			u->beat_tracks = UINT32_MAX;
	}
	for (uint32_t t = 0; !s->paused && t < s->tracks && t < RT93_TRACKS; t++)
		if (u->beat_tracks >> t & 1)
			hit = fmaxf(hit, s->flash[t]);
	hit *= u->beat_tracks == UINT32_MAX ? 0.8f : 1.5f;
	u->pulse = fmaxf(clampf(hit, 0, 1), u->pulse - dt * 3);
	/* The phases are kept here, so that a change of speed is no jump. */
	u->turn = fmodf(u->turn + dt * (0.7f + 0.5f * u->pulse), 20 * (float)M_PI);
	u->drift = fmodf(u->drift + dt * (0.5f + 1.2f * u->pulse), 1);
}

static void backdrop(struct ui *u, struct gfx *g, float dt)
{
	static const uint32_t copper[] = {
		0xff7a2cc8u, 0xffd0389au, 0xffff6a3cu, 0xffffc04au, 0xff38d8a0u, 0xff3080f0u,
	};
	const float x = g->x0, w = g->x1 - g->x0;
	const float glow = 0.6f + 0.4f * u->pulse;
	const uint32_t dusk = mix(0xff1a1648u, 0xff5a2468u, u->pulse * 0.6f);

	/* Opaque from here to gfx_blend(): half the price of blending. */
	quad(g, x, g->y0, w, HORIZON - g->y0, 0xff02030au, dusk);
	quad(g, x, HORIZON, w, g->y1 - HORIZON, 0xff241038u, 0xff04040eu);
	for (int i = 1; i < 10; i++) {	/* the floor comes closer */
		float z = (float)i - u->drift, y = HORIZON + 260 / (1 + z * 1.1f);

		if (y < g->y1)
			rect(g, x, floorf(y), w, 1, shade(0xffb850d8u, (0.2f + 0.3f * u->pulse) *
							 clampf(1.4f - z * 0.12f, 0, 1)));
	}
	for (int i = 0; i < 6; i++) {
		float y = floorf(HORIZON - 8 + 62 * sinf(u->turn + (float)i * 0.42f));
		uint32_t c = shade(copper[i], glow);

		quad(g, x, y, w, 7, shade(c, 0.12f), c);
		quad(g, x, y + 7, w, 7, c, shade(c, 0.12f));
	}
	gfx_blend(g);

	for (int i = 0; i < UI_STARS; i++) {
		float z = u->star[i].z - dt * (0.10f + 0.45f * u->pulse), sx, sy, size;

		if (z < 0.06f)
			z += 0.94f;
		u->star[i].z = z;
		sx = 320 + u->star[i].x / z;
		sy = 215 + u->star[i].y / z;
		size = z < 0.3f ? 2 : 1;
		if (sx < g->x0 || sx >= g->x1 - 2 || sy < g->y0 || sy >= g->y1 - 2)
			continue;
		rect(g, floorf(sx), floorf(sy), size, size, alpha(0xffd8e4ffu, 1.15f - z));
	}
}

/* ================================================================ header */

static void header(struct ui *u, struct gfx *g, const rt93_snapshot *s)
{
	static const char logo[] = "RT // 93";
	const char *audio = rt93_audio_name(u->player);
	const uint32_t badge = s->audio == RT93_MODE_AUDIGY_FX8010 ? PHOSPHOR :
			       s->audio == RT93_MODE_CPU_SW ? AMBER : STEEL;
	const float wide = text_width(LARGE, audio) + 14;
	char line[32];
	float x;

	box(g, 8, 6, 624, 38, PANEL);
	quad(g, 9, 7, 622, 36, 0x60304890u, 0x00304890u);
	text_n(g, HUGE_, 16, 10, 0xff000000u, 0xff000000u, logo, 8);
	text_n(g, HUGE_, 14, 8, AMBER_HOT, COPPER, logo, 8);
	text(g, LARGE, 156, 10, CYAN, "[P3-LINUX / NV11 CELSIUS]");

	rect(g, 626 - wide, 10, wide, 16, shade(badge, 0.22f));
	rect(g, 626 - wide, 10, 2, 16, badge);
	text(g, LARGE, 626 - wide + 8, 10, badge, audio);

	x = 156;
	snprintf(line, sizeof(line), "%4.1f%%", (double)s->cpu_load);
	x = field(g, x, 31, "CPU", s->cpu_load > 75 ? RED : INK, line);
	snprintf(line, sizeof(line), "%.1f%%", (double)s->cpu_peak);
	x = field(g, x + 12, 31, "PEAK", s->cpu_peak > 95 ? RED : INK, line);
	snprintf(line, sizeof(line), "%u", s->xruns);
	field(g, x + 12, 31, "XRUNS", s->xruns ? RED : INK, line);
	snprintf(line, sizeof(line), "%.1f FPS", (double)u->fps);
	field(g, 374, 31, g->info.backend == CEL_BACKEND_SW ? "SW" : "GPU",
	      u->fps >= 59 ? PHOSPHOR : AMBER, line);

	text(g, SMALL, 478, 31, DIM, "VOL");
	cells(g, 500, 31, 5, 7, 20, u->volume * 20, volume_color);
	snprintf(line, sizeof(line), "%d%%", (int)(u->volume * 100 + 0.5f));
	text_right(g, SMALL, 627, 31, INK, line);
}

/* ================================================================= songs */

void ui_move(struct ui *u, int song)
{
	int at = 0;

	if (!u->songs)
		return;
	u->cursor = song < 0 ? 0 : song >= u->songs ? u->songs - 1 : song;
	while (at < u->rows && u->row[at] != u->cursor)
		at++;
	/* Three rows ahead stay in sight, the heading of the first song among them. */
	if (at - 3 < u->top)
		u->top = at - 3;
	if (at + 3 >= u->top + UI_LIST_ROWS)
		u->top = at + 4 - UI_LIST_ROWS;
	if (u->top > u->rows - UI_LIST_ROWS)
		u->top = u->rows - UI_LIST_ROWS;
	if (u->top < 0)
		u->top = 0;
}

static void browser(struct ui *u, struct gfx *g, const rt93_snapshot *s)
{
	const float y0 = 50 + 18, inner = LIST_W - 16;
	const float track = UI_LIST_ROWS * ROW_H;
	char line[32];

	panel(g, LIST_X, 50, LIST_W, 404, "SONGS");
	snprintf(line, sizeof(line), "%d/%d", u->songs ? u->cursor + 1 : 0, u->songs);
	text_right(g, SMALL, LIST_X + LIST_W - 6, 53, STEEL, line);

	for (int i = 0; i < UI_LIST_ROWS && u->top + i < u->rows; i++) {
		const int song = u->row[u->top + i];
		const float y = y0 + (float)i * ROW_H;
		const char *name;
		uint32_t c;

		if (song < 0) {
			const int bank = -1 - song;
			const char *title = rt93_bank_name(u->player, bank);
			const char *tag = ui_bank_tag(title);
			const float w = text_width(LARGE, tag);

			c = bank_color(bank);
			text(g, LARGE, LIST_X + 6, y - 1, c, tag);
			rect(g, LIST_X + 12 + w, y + 7, inner - w - 8, 1, shade(c, 0.35f));
			continue;
		}
		name = rt93_song_name(u->player, song);
		c = bank_color(rt93_song_bank(u->player, song));
		if (!strncmp(name, "boot2-", 6))	/* the heading says so */
			name += 6;
		if (song == s->song)
			rect(g, LIST_X + 4, y, inner, ROW_H, 0x6018644cu);
		if (song == u->cursor) {
			quad(g, LIST_X + 4, y, inner, ROW_H, 0xb0285a90u, 0xb0183660u);
			rect(g, LIST_X + 4, y, inner, 1, alpha(CYAN, 0.55f));
			rect(g, LIST_X + 4, y + ROW_H - 1, inner, 1, alpha(CYAN, 0.3f));
		}
		rect(g, LIST_X + 4, y + 1, 2, ROW_H - 2, shade(c, 0.6f));
		if (song == s->song)	/* a triangle, blinking while paused */
			text(g, LARGE, LIST_X + 8, y - 1,
			     alpha(PHOSPHOR, s->paused && fmod(u->time, 1) > 0.5 ? 0.25f : 1),
			     "\x10");
		text_n(g, LARGE, LIST_X + 18, y - 1,
		       song == s->song ? PHOSPHOR : song == u->cursor ? AMBER_HOT : INK,
		       song == s->song ? PHOSPHOR : song == u->cursor ? AMBER : STEEL, name, 27);
	}
	rect(g, LIST_X + LIST_W - 9, y0, 4, track, WELL);
	if (u->rows > UI_LIST_ROWS)
		rect(g, LIST_X + LIST_W - 9,
		     y0 + floorf(track * (float)u->top / (float)u->rows), 4,
		     ceilf(track * UI_LIST_ROWS / (float)u->rows), STEEL);
}

/* =========================================================== now playing */

static void wrapped(struct gfx *g, float x, float y, float pitch, size_t columns, int lines,
		    uint32_t c, const char *s)
{
	while (*s && lines--) {
		size_t n = strlen(s);

		if (n > columns) {
			n = columns;
			while (n && s[n] != ' ')
				n--;
			if (!n)
				n = columns;
		}
		text_n(g, SMALL, x, y, c, c, s, n);
		s += n;
		while (*s == ' ')
			s++;
		y += pitch;
	}
}

/* How far of n things: cells if they fit, otherwise a bar. */
static void progress(struct gfx *g, float y, float h, uint32_t n, uint32_t at, uint32_t c)
{
	const float step = n ? floorf(IN_W / (float)n) : 0;

	rect(g, IN_X, y, IN_W, h, WELL);
	if (!n)
		return;
	if (step < 4) {
		rect(g, IN_X, y, floorf(IN_W * (float)(at + 1) / (float)n), h, c);
		return;
	}
	for (uint32_t i = 0; i < n; i++)
		rect(g, IN_X + (float)i * step, y, step - 1, h,
		     i == at ? c : shade(c, i < at ? 0.55f : i % 4 ? 0.13f : 0.24f));
}

static void now_playing(struct ui *u, struct gfx *g, const rt93_snapshot *s)
{
	static const char *const loops[] = { "AUTO", "SONG", "PATTERN", "ONCE" };
	const bool on = s->song >= 0;
	const uint32_t led = !on ? DIM : s->paused ? AMBER : PHOSPHOR;
	char line[64];
	uint32_t sec;
	float x;

	panel(g, SIDE_X, 50, SIDE_W, 130, "NOW PLAYING");
	snprintf(line, sizeof(line), "%s", !on ? "STOPPED" : s->paused ? "PAUSED" : "PLAYING");
	text_right(g, SMALL, SIDE_X + SIDE_W - 7, 53, led, line);
	rect(g, SIDE_X + SIDE_W - 16 - text_width(SMALL, line), 54, 5, 6, led);
	snprintf(line, sizeof(line), "LOOP %s", loops[u->loop]);
	text(g, SMALL, SIDE_X + 210, 53, STEEL, line);

	sec = on ? (uint32_t)s->elapsed_s % 6000 : 0;
	snprintf(line, sizeof(line), "%02u:%02u", sec / 60, sec % 60);
	text_n(g, HUGE_, IN_X + IN_W - 80, 66, on ? CYAN : FAINT, on ? 0xff2890d0u : FAINT, line, 5);
	if (on) {
		const int bank = rt93_song_bank(u->player, s->song);
		const char *title = rt93_bank_name(u->player, bank);
		const char *tag = ui_bank_tag(title);
		const uint32_t c = bank_color(bank);
		const float w = text_width(SMALL, tag) + 8;

		text_n(g, LARGE, IN_X, 67, AMBER_HOT, AMBER, rt93_song_name(u->player, s->song), 33);
		rect(g, IN_X, 85, w, 10, shade(c, 0.28f));
		text(g, SMALL, IN_X + 4, 86, c, tag);
		text(g, SMALL, IN_X + w + 6, 86, STEEL, title ? title : "");
		wrapped(g, IN_X, 102, 9, 58, 5, INK, rt93_song_mood(u->player, s->song));
	} else {
		text(g, LARGE, IN_X, 67, STEEL, "NO SONG");
		text(g, SMALL, IN_X, 86, DIM, "PICK ONE ON THE LEFT AND PRESS ENTER");
	}

	snprintf(line, sizeof(line), "%02u/%02u", on ? s->form_pos + 1 : 0, s->form_len);
	x = field(g, IN_X, 151, "PATTERN", AMBER, line);
	snprintf(line, sizeof(line), "%02u/%02u", on ? s->step + 1 : 0, s->steps);
	x = field(g, x + 12, 151, "ROW", CYAN, line);
	snprintf(line, sizeof(line), "%2u", s->voices);
	x = field(g, x + 12, 151, "VOICES", INK, line);
	snprintf(line, sizeof(line), "%u", s->loops);
	field(g, x + 12, 151, "LOOPED", INK, line);
	snprintf(line, sizeof(line), "%u MS", (s->latency + 24) / 48);
	x = IN_X + IN_W - text_width(SMALL, line);
	text(g, SMALL, x, 151, INK, line);
	text(g, SMALL, x - 24, 151, DIM, "LAG");
	progress(g, 163, 5, on ? s->form_len : 0, s->form_pos, AMBER);
	progress(g, 170, 5, on ? s->steps : 0, s->step, CYAN);
}

/* ========================================================== oscilloscope */

#define SCOPE_SPAN	(2 * SCOPE_POINTS)	/* frames shown: 14.7 ms */

/*
 * Where to start, so that the picture stands still: of the places where the sum goes up
 * through zero, the one after which it looks most like last time.
 */
static int trigger(struct ui *u, const float *sum, float scale)
{
	const int last = RT93_SCOPE - SCOPE_SPAN - 1;
	float best = INFINITY;
	int at = last;

	for (int i = 1; i <= last; i++) {
		float off = 0;

		if (sum[i - 1] >= 0 || sum[i] < 0)
			continue;
		for (int k = 0; k < 64 && off < best; k++)
			off += fabsf(sum[i + k * 11] * scale - u->shape[k]);
		if (off < best) {
			best = off;
			at = i;
		}
	}
	for (int k = 0; k < 64; k++)
		u->shape[k] += (sum[at + k * 11] * scale - u->shape[k]) * 0.5f;
	return at;
}

static void trace(struct gfx *g, const float *v, float x, float mid, float half, float scale,
		  uint32_t c)
{
	const uint32_t halo = alpha(c, 0.30f), none = alpha(c, 0);
	float y[SCOPE_POINTS + 1];

	for (int i = 0; i <= SCOPE_POINTS; i++)
		y[i] = mid - half * clampf(v[2 * i] * scale, -1, 1);
	for (int i = 0; i < SCOPE_POINTS; i += 4) {
		const float a = y[i], b = y[i + 4], at = x + (float)i;

		slab(g, at, 4, a - 5, a, b - 5, b, none, halo);
		slab(g, at, 4, a, a + 5, b, b + 5, halo, none);
	}
	/* A column a pixel, long enough to touch the next. */
	for (int i = 0; i < SCOPE_POINTS; i++) {
		const float a = y[i], b = y[i + 1];
		const float lo = (float)(int)(a < b ? a : b);
		const float hi = (float)(int)(a > b ? a : b);

		rect(g, x + (float)i, lo, 1, hi - lo + 1, c);
	}
}

static void scope(struct ui *u, struct gfx *g, const rt93_snapshot *s, float dt)
{
	const float y = 186, top = y + 17, h = 84;
	float left[RT93_SCOPE], right[RT93_SCOPE], sum[RT93_SCOPE];
	float loud = 0, want;
	char line[16];
	int at;

	for (uint32_t i = 0; i < RT93_SCOPE; i++) {
		const int16_t *f = s->scope[(s->scope_at + i) % RT93_SCOPE];
		const float lv = f[0], rv = f[1];
		const float al = lv < 0 ? -lv : lv, ar = rv < 0 ? -rv : rv;
		const float peak = al > ar ? al : ar;

		left[i] = lv;
		right[i] = rv;
		sum[i] = lv + rv;
		if (peak > loud)
			loud = peak;
	}
	/* Quiet songs are to be seen as well: down at once, up slowly. */
	want = loud > 40 ? clampf(29000 / loud, 1, 16) : u->gain;
	u->gain = want < u->gain ? want : u->gain + (want - u->gain) * clampf(dt * 1.5f, 0, 1);

	panel(g, SIDE_X, y, SIDE_W, 106, "OSCILLOSCOPE");
	snprintf(line, sizeof(line), "GAIN x%.1f", (double)u->gain);
	text_right(g, SMALL, SIDE_X + SIDE_W - 7, y + 3, STEEL, line);
	rect(g, IN_X, top, IN_W, h, WELL);
	for (int i = 1; i < 8; i++)
		rect(g, IN_X + (float)i * 44, top, 1, h, 0x3044689cu);
	for (float line_y = top + 1; line_y < top + h; line_y += 2)
		rect(g, IN_X, line_y, IN_W, 1, 0x30000000u);
	rect(g, IN_X, top + h / 2, IN_W, 1, 0xff1c2a4cu);
	at = trigger(u, sum, u->gain / 65536);
	for (int c = 0; c < 2; c++) {
		const float mid = top + h * (c ? 0.75f : 0.25f);
		const uint32_t color = c ? CYAN : PHOSPHOR;

		rect(g, IN_X, mid, IN_W, 1, shade(color, 0.2f));
		trace(g, (c ? right : left) + at, IN_X, mid, h / 4 - 2, u->gain / 32768, color);
		rect(g, IN_X, mid - h / 4 + 1, 11, 11, 0xd0050812u);
		text(g, SMALL, IN_X + 3, mid - h / 4 + 3, color, c ? "R" : "L");
	}
}

/* ================================================================ tracks */

static void letter(struct gfx *g, float x, float y, char c, bool on, uint32_t color)
{
	rect(g, x, y, 9, 10, on ? color : 0xff121a30u);
	text_n(g, SMALL, x + 2, y + 1, on ? BEVEL_LO : FAINT, on ? BEVEL_LO : FAINT, &c, 1);
}

static void tracks(struct ui *u, struct gfx *g, const rt93_snapshot *s, float dt)
{
	const float y0 = 298 + 17;
	const uint32_t n = s->song < 0 ? 0 : s->tracks < RT93_TRACKS ? s->tracks : RT93_TRACKS;
	const uint32_t columns = n > 9 ? 2 : 1, rows = n ? (n + columns - 1) / columns : 1;
	const float pitch = clampf(floorf(136 / (float)rows), 8, 18);
	const float w = columns == 2 ? 172 : IN_W;
	const int bars = (int)((w - 86) / 5);
	char line[16];

	panel(g, SIDE_X, 298, SIDE_W, 156, "TRACKS");
	if (n) {
		snprintf(line, sizeof(line), "%u", n);
		text_right(g, SMALL, SIDE_X + SIDE_W - 7, 301, STEEL, line);
	} else {
		text(g, SMALL, IN_X, y0 + 2, DIM, "SILENCE");
	}
	for (uint32_t t = 0; t < n; t++) {
		const float x = IN_X + (float)(t / rows) * (IN_W - w);
		const float y = y0 + (float)(t % rows) * pitch, mid = y + floorf((pitch - 8) / 2);
		const char *name = rt93_track_name(u->player, s->song, (int)t);
		const bool muted = s->muted >> t & 1, solo = s->soloed >> t & 1;
		const bool heard = !muted && (!s->soloed || solo);
		const float hit = s->paused ? 0 : clampf(s->flash[t] * 1.6f, 0, 1);
		/* -50 dB to -6 dB */
		const float level = s->vu[t] < 0.003f || s->paused ? 0 :
			clampf((20 * log10f(s->vu[t]) + 50) / 44, 0, 1);
		float *peak = &u->peak[t];

		*peak = fmaxf(level, *peak - dt * 0.6f);
		rect(g, x, y, w, pitch - 1, WELL);
		if (hit > 0.02f)
			rect(g, x, y, 60, pitch - 1, alpha(0xb0c87820u, hit));
		if ((int)t == u->track) {
			rect(g, x, y, w, 1, alpha(CYAN, 0.6f));
			rect(g, x, y + pitch - 2, w, 1, alpha(CYAN, 0.6f));
			rect(g, x - 1, y, 2, pitch - 1, CYAN);
		}
		snprintf(line, sizeof(line), "%2u", t + 1);
		text(g, SMALL, x + 3, mid, t < 9 ? AMBER : DIM, line);
		text_n(g, SMALL, x + 18, mid, heard ? mix(INK, AMBER_HOT, hit) : FAINT,
		       heard ? mix(STEEL, AMBER_HOT, hit) : FAINT, name ? name : "", 7);
		letter(g, x + 62, mid - 1, 'M', muted, RED);
		letter(g, x + 72, mid - 1, 'S', solo, AMBER);
		cells(g, x + 84, y + 2, 5, pitch - 5, bars, heard ? level * (float)bars : 0,
		      meter_color);
		if (*peak > 0.03f && heard)
			rect(g, x + 84 + 5 * floorf(*peak * (float)(bars - 1)), y + 2, 4, pitch - 5,
			     AMBER_HOT);
	}
}

/* ================================================================ footer */

static void footer(struct gfx *g)
{
	static const char *const keys[][2] = {
		{ "UP/DN", "Browse" }, { "ENTER", "Play" }, { "SPACE", "Pause" },
		{ "[/]", "Prev/Next" }, { "+/-", "Vol" }, { "1-9", "Mute" },
		{ "S", "Solo" }, { "L", "Loop" }, { "Q", "Quit" },
	};
	const int n = sizeof(keys) / sizeof(keys[0]);
	float x = 15, used = 0, gap;

	for (int i = 0; i < n; i++)
		used += text_width(SMALL, keys[i][0]) + 4 + text_width(SMALL, keys[i][1]);
	gap = floorf((610 - used) / (float)(n - 1));
	box(g, 8, 460, 624, 15, PANEL);
	for (int i = 0; i < n; i++) {
		text(g, SMALL, x, 464, AMBER, keys[i][0]);
		x += text_width(SMALL, keys[i][0]) + 4;
		text(g, SMALL, x, 464, STEEL, keys[i][1]);
		x += text_width(SMALL, keys[i][1]) + gap;
	}
}

/* ================================================================= whole */

void ui_init(struct ui *u, rt93_player *p)
{
	uint32_t seed = 93;
	int bank = -1;

	*u = (struct ui){ .player = p, .songs = rt93_songs(p), .beat_song = -2, .gain = 1 };
	for (int i = 0; i < u->songs && u->rows < UI_MAX_ROWS - 1; i++) {
		if (rt93_song_bank(p, i) != bank) {
			bank = rt93_song_bank(p, i);
			u->row[u->rows++] = (int16_t)(-1 - bank);
		}
		u->row[u->rows++] = (int16_t)i;
	}
	for (int i = 0; i < UI_STARS; i++) {
		u->star[i].x = (hash(&seed) - 0.5f) * 400;
		u->star[i].y = (hash(&seed) - 0.5f) * 300;
		u->star[i].z = 0.06f + 0.94f * hash(&seed);
	}
}

void ui_draw(struct ui *u, struct gfx *g, const rt93_snapshot *s, float dt)
{
	u->time += (double)dt;
	feel_beat(u, s, dt);
	backdrop(u, g, dt);
	header(u, g, s);
	browser(u, g, s);
	now_playing(u, g, s);
	scope(u, g, s, dt);
	tracks(u, g, s, dt);
	footer(g);
}

void ui_splash(struct gfx *g, const char *line)
{
	quad(g, g->x0, g->y0, g->x1 - g->x0, g->y1 - g->y0, 0xff02030au, 0xff1a1648u);
	gfx_blend(g);
	text_n(g, HUGE_, 256, 200, AMBER_HOT, COPPER, "RT // 93", 8);
	text(g, SMALL, 320 - text_width(SMALL, line) / 2, 244, STEEL, line);
}
