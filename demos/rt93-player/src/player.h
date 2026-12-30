/* SPDX-License-Identifier: MIT */
/* RT // 93 console player: what its parts share. */
#ifndef RT93_PLAYER_H
#define RT93_PLAYER_H

#include <celsius/celsius.h>
#include <rt93.h>
#include <stdbool.h>
#include <stdint.h>

/* =============================================================== drawing */

#define GFX_SLOTS	3u	/* one more than the frames that can be in flight */
#define GFX_QUADS	6000u	/* of one frame; a full screen of the UI takes about 3000 */

struct vtx {
	float x, y;
	uint32_t c;
	float s, t;
};

/*
 * A frame is one stream of quads and two draws: the backdrop first, opaque, and everything
 * else blended over it. Text and flat quads share the font's texture, which has a white spot.
 */
struct gfx {
	cel_device *dev;
	cel_device_info info;
	cel_cmdbuf *cb;
	cel_display *display;	/* NULL: drawn to `off` and not shown */
	cel_target *off;
	cel_texture *font;
	cel_state *opaque, *blended;
	cel_buffer *vb;
	uint8_t *map;
	uint32_t fence[GFX_SLOTS], slot;
	uint32_t w, h, bpp;
	bool vsync, validate;

	/* The 640x480 the UI is laid out on, scaled by a whole number and centred. */
	cel_mat4 proj;
	float x0, y0, x1, y1;	/* how far the screen goes, in the UI's pixels */

	/* The frame being made. */
	struct vtx *v;
	uint32_t quads, split;
	uint32_t dropped;	/* quads that did not fit, ever */

	uint64_t streams;	/* checked with `validate` */
	uint32_t issues;
	char error[200];
};

struct gfx_desc {
	cel_backend backend;
	uint32_t w, h, bpp;
	bool vsync, validate;
	bool offscreen;		/* do not take the monitor */
};

/* 0 or -1, and then `error` says why. gfx_close() cleans up in either case. */
int gfx_open(struct gfx *g, const struct gfx_desc *d);
int gfx_close(struct gfx *g);
int gfx_begin(struct gfx *g);
void gfx_blend(struct gfx *g);	/* what follows is blended */
int gfx_end(struct gfx *g);	/* submits */
int gfx_show(struct gfx *g);	/* the next frame goes to the back buffer after this */
int gfx_dump(struct gfx *g, const char *path);

/* x and y are whole pixels, so that texels and pixels are the same. */
void quad(struct gfx *g, float x, float y, float w, float h, uint32_t top, uint32_t bottom);
static inline void rect(struct gfx *g, float x, float y, float w, float h, uint32_t c)
{
	quad(g, x, y, w, h, c, c);
}
/* A strip between two vertical edges: a at x, b at x + w. */
void slab(struct gfx *g, float x, float w, float atop, float abot, float btop, float bbot,
	  uint32_t top, uint32_t bottom);

enum font { SMALL, LARGE, HUGE_ };	/* 6x8, 8x16, 16x32 */
/* HUGE_ has only the characters of "RT/0123456789:" */
void text(struct gfx *g, enum font f, float x, float y, uint32_t c, const char *s);
/* At most n characters, from one colour at the top to another. */
void text_n(struct gfx *g, enum font f, float x, float y, uint32_t top, uint32_t bottom,
	    const char *s, size_t n);
float text_width(enum font f, const char *s);

/* ================================================================= input */

enum act {
	ACT_NONE,
	ACT_UP, ACT_DOWN, ACT_PAGE_UP, ACT_PAGE_DOWN, ACT_HOME, ACT_END,
	ACT_PLAY, ACT_PAUSE, ACT_PREV, ACT_NEXT, ACT_LOOP,
	ACT_VOL_DOWN, ACT_VOL_UP,
	ACT_BACK, ACT_FORWARD,		/* to another pattern */
	ACT_TRACK_LEFT, ACT_TRACK_RIGHT,	/* the track cursor */
	ACT_MUTE, ACT_SOLO,		/* the track there */
	ACT_MUTE_1, ACT_MUTE_9 = ACT_MUTE_1 + 8,
	ACT_QUIT,
};

#define INPUT_DEVICES 16
struct input {
	struct {
		int fd;		/* -1: closed */
		bool ignored;	/* there, but no keyboard */
		bool grabbed;
		bool ctrl;	/* held */
		int patience;	/* polls until it is grabbed with keys held */
	} dev[INPUT_DEVICES];
	bool evdev;
	uint32_t scan;		/* the next device to look for */

	int tty;		/* -1: closed */
	char esc[8];		/* an escape sequence so far */
	uint32_t esc_len;
	int esc_age;		/* polls since it grew */
};

/* Never fails: no keyboard and no terminal are fine. */
void input_open(struct input *in, bool evdev);
/* Call once per frame. Calls `act` for every key; allocates nothing and does not block. */
void input_poll(struct input *in, void (*act)(void *ctx, enum act a), void *ctx);
void input_close(struct input *in);
/* Puts the terminal back; safe in a signal handler. */
void input_restore_tty(void);

/* ==================================================================== ui */

#define UI_MAX_ROWS	256	/* of the song list: songs and the headings of banks */
#define UI_LIST_ROWS	27
#define UI_STARS	150
#define SCOPE_POINTS	352	/* columns of the oscilloscope, two samples each */

struct ui {
	rt93_player *player;
	int songs;

	int cursor;		/* the song under it */
	int track;		/* and the track */
	int loop;		/* rt93_loop's mode; no snapshot tells it */
	float volume;

	int16_t row[UI_MAX_ROWS];	/* a song, or -1 - its bank */
	int rows, top;

	/* What moves by itself. */
	double time;
	float pulse, turn, drift;
	int beat_song;
	uint32_t beat_tracks;		/* those that sound like a drum, a bit each */
	float peak[RT93_TRACKS];
	float gain;
	float shape[64];		/* what the oscilloscope showed last */
	struct { float x, y, z; } star[UI_STARS];

	/* For the header; main.c keeps them. */
	float fps;
};

void ui_init(struct ui *u, rt93_player *p);
void ui_move(struct ui *u, int song);	/* the cursor, and scrolls to it */
/* dt in seconds */
void ui_draw(struct ui *u, struct gfx *g, const rt93_snapshot *s, float dt);
void ui_splash(struct gfx *g, const char *line);
/* "BOOT2" for "BOOTSTRAP v2 (TUNED)". Good until the next call. */
const char *ui_bank_tag(const char *bank);

#endif
