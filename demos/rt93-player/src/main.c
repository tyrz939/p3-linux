/* SPDX-License-Identifier: MIT */
/* Command line, the loop, and putting everything back at the end. */
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xmmintrin.h>

#include "player.h"

#define FRAME_NS	16666667
#define VOLUME		0.9f	/* librt93's own */

struct options {
	struct gfx_desc gfx;
	int audio;
	const char *device, *song, *dump;
	uint32_t pattern;	/* 0: from the start */
	uint32_t frames;	/* 0: until told to quit */
	int evdev;		/* -1: with a monitor */
	bool list;
};

struct app {
	rt93_player *player;
	struct ui ui;
	const rt93_snapshot *snap;
	int wanted;		/* the song asked for last, or -1 */
	bool started;		/* and whether it has been seen playing */
	bool paused;		/* as last asked for */
	bool quit;
};

/* ==================================================== counting the heap */

/* The linker sends malloc and its family through here (Makefile), those of the libraries too.
 * Only the thread that draws is counted. */
static __thread uint64_t allocs;

void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t s);
void *__real_realloc(void *p, size_t n);
void *__wrap_malloc(size_t n);
void *__wrap_calloc(size_t n, size_t s);
void *__wrap_realloc(void *p, size_t n);

void *__wrap_malloc(size_t n)
{
	allocs++;
	return __real_malloc(n);
}

void *__wrap_calloc(size_t n, size_t s)
{
	allocs++;
	return __real_calloc(n, s);
}

void *__wrap_realloc(void *p, size_t n)
{
	allocs++;
	return __real_realloc(p, n);
}

/* =============================================================== signals */

static volatile sig_atomic_t told_to_quit;

static void on_quit(int sig)
{
	(void)sig;
	told_to_quit = 1;
}

/* A crash: the kernel puts the monitor back, but nobody the terminal. */
static void on_crash(int sig)
{
	input_restore_tty();
	raise(sig);	/* the default action, SA_RESETHAND */
}

static void catch_signals(void)
{
	static const int quit[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT };
	static const int crash[] = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT };
	const struct sigaction q = { .sa_handler = on_quit, .sa_flags = SA_RESTART };
	const struct sigaction c = { .sa_handler = on_crash, .sa_flags = (int)SA_RESETHAND };
	const struct sigaction ignore = { .sa_handler = SIG_IGN };

	for (size_t i = 0; i < sizeof(quit) / sizeof(quit[0]); i++)
		sigaction(quit[i], &q, NULL);
	for (size_t i = 0; i < sizeof(crash) / sizeof(crash[0]); i++)
		sigaction(crash[i], &c, NULL);
	sigaction(SIGPIPE, &ignore, NULL);	/* the SSH connection went away */
	sigaction(SIGXFSZ, &ignore, NULL);	/* large --dump must not skip cleanup */
}

/* ========================================================== command line */

static void usage(FILE *f)
{
	fputs("usage: rt93-player [options]\n"
	      "  --song NAME|N       play it at once (a part of the name will do; --list)\n"
	      "  --pattern N         ... from this pattern on\n"
	      "  --audio auto|audigy-fx|alsa-sw|null\n"
	      "  --device PCM        for alsa-sw, /dev/snd/pcmC0D0p\n"
	      "  --backend auto|nv11drm|nouveau|sw\n"
	      "  --present           show it on the monitor (the default unless the backend is sw)\n"
	      "  --no-present        draw, but leave the monitor alone\n"
	      "  --width W --height H --bpp 32|16    640x480, 32\n"
	      "  --vsync / --no-vsync                on\n"
	      "  --evdev auto|on|off read /dev/input; auto: if there is a monitor\n"
	      "  --frames N          quit after so many\n"
	      "  --dump FILE.png     write the last frame (of 60 without --frames)\n"
	      "  --validate          check every pushbuffer, fail on any issue\n"
	      "  --list              list the songs\n"
	      "keys, here or on the keyboard of the machine:\n"
	      "  up down pgup pgdn home end   browse          enter  play       space  pause\n"
	      "  [ ]  previous, next song     , .  pattern    + -    volume     l  loop mode\n"
	      "  1-9  mute    left right  pick a track    m s  mute, solo it    q esc ctrl-c  quit\n",
	      f);
}

static void bad(const char *what, const char *value)
{
	fprintf(stderr, "rt93-player: %s cannot be \"%s\"\n", what, value);
	exit(2);
}

static uint32_t number(const char *what, const char *s, uint32_t lo, uint32_t hi)
{
	char *end;
	unsigned long v = strtoul(s, &end, 10);

	if (*s < '0' || *s > '9' || *end || v < lo || v > hi)
		bad(what, s);
	return (uint32_t)v;
}

/* The place of s in names, which end with NULL. */
static int one_of(const char *what, const char *s, const char *const *names)
{
	for (int i = 0; names[i]; i++)
		if (!strcmp(s, names[i]))
			return i;
	bad(what, s);
	return 0;
}

static struct options parse(int argc, char **argv)
{
	/* In the order of cel_backend, RT93_AUTO.. and off, on. */
	static const char *const backends[] = { "auto", "sw", "nv11drm", "nouveau", NULL };
	static const char *const audios[] = { "auto", "audigy-fx", "alsa-sw", "null", NULL };
	static const char *const switches[] = { "off", "on", "auto", NULL };
	enum { SONG = 256, PATTERN, AUDIO, DEVICE, BACKEND, PRESENT, NO_PRESENT, WIDTH, HEIGHT,
	       BPP, VSYNC, NO_VSYNC, EVDEV, FRAMES, DUMP, VALIDATE, LIST };
	static const struct option longopts[] = {
		{ "song", required_argument, NULL, SONG },
		{ "pattern", required_argument, NULL, PATTERN },
		{ "audio", required_argument, NULL, AUDIO },
		{ "device", required_argument, NULL, DEVICE },
		{ "backend", required_argument, NULL, BACKEND },
		{ "present", no_argument, NULL, PRESENT },
		{ "no-present", no_argument, NULL, NO_PRESENT },
		{ "width", required_argument, NULL, WIDTH },
		{ "height", required_argument, NULL, HEIGHT },
		{ "bpp", required_argument, NULL, BPP },
		{ "vsync", no_argument, NULL, VSYNC },
		{ "no-vsync", no_argument, NULL, NO_VSYNC },
		{ "evdev", required_argument, NULL, EVDEV },
		{ "frames", required_argument, NULL, FRAMES },
		{ "dump", required_argument, NULL, DUMP },
		{ "validate", no_argument, NULL, VALIDATE },
		{ "list", no_argument, NULL, LIST },
		{ "help", no_argument, NULL, 'h' },
		{ NULL, 0, NULL, 0 },
	};
	struct options o = { .gfx = { .w = 640, .h = 480, .bpp = 32, .vsync = true }, .evdev = -1 };
	int c;

	while ((c = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
		switch (c) {
		case SONG:	o.song = optarg; break;
		case PATTERN:	o.pattern = number("--pattern", optarg, 1, 9999); break;
		case AUDIO:	o.audio = one_of("--audio", optarg, audios); break;
		case DEVICE:	o.device = optarg; break;
		case BACKEND:
			o.gfx.backend = (cel_backend)one_of("--backend", optarg, backends);
			break;
		case PRESENT:	o.gfx.offscreen = false; break;
		case NO_PRESENT: o.gfx.offscreen = true; break;
		case WIDTH:	o.gfx.w = number("--width", optarg, 640, 2046) & ~1u; break;
		case HEIGHT:	o.gfx.h = number("--height", optarg, 480, 2046) & ~1u; break;
		case BPP:
			o.gfx.bpp = number("--bpp", optarg, 16, 32);
			if (o.gfx.bpp != 16 && o.gfx.bpp != 32)
				bad("--bpp", optarg);
			break;
		case VSYNC:	o.gfx.vsync = true; break;
		case NO_VSYNC:	o.gfx.vsync = false; break;
		case EVDEV:
			o.evdev = one_of("--evdev", optarg, switches);
			if (o.evdev == 2)
				o.evdev = -1;
			break;
		case FRAMES:	o.frames = number("--frames", optarg, 1, 100000000); break;
		case DUMP:	o.dump = optarg; break;
		case VALIDATE:	o.gfx.validate = true; break;
		case LIST:	o.list = true; break;
		case 'h':	usage(stdout); exit(0);
		default:	usage(stderr); exit(2);
		}
	}
	if (optind != argc) {
		usage(stderr);
		exit(2);
	}
	if (o.dump && !o.frames)
		o.frames = 60;
	return o;
}

/* By its number, counted from 1 as the screen does, its name or a part of that. -1: none. */
static int find_song(const rt93_player *p, const char *what)
{
	const int n = rt93_songs(p);
	char *end;
	const long i = strtol(what, &end, 10);

	if (*what && !*end)
		return i >= 1 && i <= n ? (int)i - 1 : -1;
	for (int s = 0; s < n; s++)
		if (!strcmp(what, rt93_song_name(p, s)))
			return s;
	for (int s = 0; s < n; s++)
		if (*what && strstr(rt93_song_name(p, s), what))
			return s;
	return -1;
}

static int list_songs(void)
{
	char error[256];
	rt93_player *p = rt93_start(RT93_NULL, NULL, error, sizeof(error));

	if (!p) {
		fprintf(stderr, "rt93-player: %s\n", error);
		return 1;
	}
	for (int i = 0; i < rt93_songs(p); i++)
		printf("%3d  %-6s  %s\n", i + 1, ui_bank_tag(rt93_bank_name(p, rt93_song_bank(p, i))),
		       rt93_song_name(p, i));
	rt93_close(p);
	return 0;
}

/* ================================================================== keys */

static void play(struct app *a, int song)
{
	const int n = a->ui.songs;

	if (!n)
		return;
	song = (song % n + n) % n;
	if (!rt93_play(a->player, song))
		return;
	a->wanted = song;
	a->started = a->paused = false;
}

static void set_volume(struct app *a, float v)
{
	v = v < 0 ? 0 : v > 1 ? 1 : roundf(v * 20) / 20;
	if (rt93_volume(a->player, v))
		a->ui.volume = v;
}

static void seek(struct app *a, int by)
{
	const int n = (int)a->snap->form_len;

	if (a->snap->song >= 0 && n > 0 &&
	    rt93_seek(a->player, (((int)a->snap->form_pos + by) % n + n) % n, 0))
		a->paused = false;
}

static void on_key(void *ctx, enum act k)
{
	struct app *a = ctx;
	struct ui *u = &a->ui;
	const rt93_snapshot *s = a->snap;
	const int tracks = s->song >= 0 ? (int)s->tracks : 0;
	/* What [ and ] count from. */
	const int here = a->wanted >= 0 ? a->wanted : u->cursor;

	switch (k) {
	case ACT_UP:		ui_move(u, u->cursor - 1); break;
	case ACT_DOWN:		ui_move(u, u->cursor + 1); break;
	case ACT_PAGE_UP:	ui_move(u, u->cursor - 12); break;
	case ACT_PAGE_DOWN:	ui_move(u, u->cursor + 12); break;
	case ACT_HOME:		ui_move(u, 0); break;
	case ACT_END:		ui_move(u, u->songs - 1); break;
	case ACT_PLAY:		play(a, u->cursor); break;
	case ACT_PAUSE:
		if (a->wanted < 0)
			play(a, u->cursor);
		else if (rt93_pause(a->player, !a->paused))
			a->paused = !a->paused;
		break;
	case ACT_PREV:
		play(a, here - 1);
		ui_move(u, a->wanted);
		break;
	case ACT_NEXT:
		play(a, here + 1);
		ui_move(u, a->wanted);
		break;
	case ACT_LOOP:
		if (rt93_loop(a->player, (u->loop + 1) % 4))
			u->loop = (u->loop + 1) % 4;
		break;
	case ACT_VOL_DOWN:	set_volume(a, u->volume - 0.05f); break;
	case ACT_VOL_UP:	set_volume(a, u->volume + 0.05f); break;
	case ACT_BACK:		seek(a, -1); break;
	case ACT_FORWARD:	seek(a, 1); break;
	case ACT_TRACK_LEFT:
		if (tracks)
			u->track = (u->track + tracks - 1) % tracks;
		break;
	case ACT_TRACK_RIGHT:
		if (tracks)
			u->track = (u->track + 1) % tracks;
		break;
	case ACT_MUTE:
		if (tracks)
			rt93_mute(a->player, u->track);
		break;
	case ACT_SOLO:
		if (tracks)
			rt93_solo(a->player, u->track);
		break;
	case ACT_QUIT:		a->quit = true; break;
	case ACT_NONE:		break;
	default:
		if (k >= ACT_MUTE_1 && k <= ACT_MUTE_9 && (int)(k - ACT_MUTE_1) < tracks) {
			u->track = (int)(k - ACT_MUTE_1);
			rt93_mute(a->player, u->track);
		}
	}
}

/* A song that came to its end is followed by the next one. */
static void follow(struct app *a)
{
	const rt93_snapshot *s = a->snap;

	if (s->song >= 0 && a->ui.track >= (int)s->tracks)
		a->ui.track = 0;
	if (a->wanted < 0)
		return;
	if (s->song == a->wanted) {
		a->started = true;
	} else if (a->started && s->song < 0) {
		const bool along = a->ui.cursor == a->wanted;

		play(a, a->wanted + 1);
		if (along)
			ui_move(&a->ui, a->wanted);
	}
}

/* ================================================================== main */

static int64_t now_ns(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * (int64_t)1000000000 + t.tv_nsec;
}

static void sleep_until(int64_t ns)
{
	const struct timespec t = { .tv_sec = (time_t)(ns / 1000000000),
				    .tv_nsec = (long)(ns % 1000000000) };

	clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
}

struct tally {
	uint64_t frames, allocs;
	int64_t cpu_ns, cpu_worst_ns, ns;
	float fps_worst;
};

/* Until it is over: 0, or -1 if the picture failed. */
static int run(struct app *a, struct gfx *g, struct input *in, const struct options *o,
	       struct tally *t)
{
	const int64_t start = now_ns();
	int64_t last = start, metered = start, due = start;
	uint32_t shown = 0;

	while (!told_to_quit && !a->quit && rt93_alive(a->player)) {
		const uint64_t before = allocs;
		const int64_t now = now_ns();
		/* On to where it was if the machine was away for a while. */
		const float dt = fminf((float)(now - last) * 1e-9f, 0.1f);
		int64_t cpu;
		bool ends;

		last = now;
		if (now - metered >= 500000000) {
			a->ui.fps = (float)shown * 1e9f / (float)(now - metered);
			metered = now;
			shown = 0;
		}
		a->snap = rt93_look(a->player);
		input_poll(in, on_key, a);
		follow(a);
		if (a->quit)
			break;

		if (gfx_begin(g))
			return -1;
		cpu = now_ns();
		ui_draw(&a->ui, g, a->snap, dt);
		cpu = now_ns() - cpu;
		if (gfx_end(g))
			return -1;
		t->cpu_ns += cpu;
		t->cpu_worst_ns = cpu > t->cpu_worst_ns ? cpu : t->cpu_worst_ns;
		t->frames++;
		/* Not the first, in which the command buffer grows to its size, nor the PNG's. */
		if (t->frames > 1)
			t->allocs += allocs - before;
		ends = o->frames && t->frames >= o->frames;
		if (ends && o->dump && gfx_dump(g, o->dump)) {
			t->ns = now_ns() - start;
			return -1;
		}
		if (gfx_show(g)) {
			t->ns = now_ns() - start;
			return -1;
		}
		shown++;
		if (ends) {
			if (g->display && cel_display_finish(g->display)) {
				t->ns = now_ns() - start;
				return -1;
			}
			break;
		}
		if (!g->display) {	/* nothing else keeps time */
			due += FRAME_NS;
			if (due > now_ns())
				sleep_until(due);
			else
				due = now_ns();
		}
	}
	t->ns = now_ns() - start;
	return 0;
}

int main(int argc, char **argv)
{
	static struct app a = { .wanted = -1 };
	static struct gfx g;
	const struct options o = parse(argc, argv);
	struct input in;
	struct tally t = { 0 };
	cel_frame_stats st = { 0 };
	char error[256] = "";
	char run_err[256] = "", close_snd_err[256] = "", close_gfx_err[256] = "";
	bool failed = false, listening = false;
	int song = -1;

	/* Denormals are zero: on a Pentium III one costs some 140 cycles. */
	_mm_setcsr(_mm_getcsr() | 0x8000);
	if (o.list)
		return list_songs();
	catch_signals();

	/* The picture first. Without it nothing has touched the sound card. */
	if (gfx_open(&g, &o.gfx)) {
		snprintf(run_err, sizeof(run_err), "%s", g.error);
		gfx_close(&g);
		fprintf(stderr, "rt93-player: %s\n", run_err);
		return 1;
	}
	if (!g.display && !o.frames) {
		gfx_close(&g);
		fprintf(stderr, "rt93-player: no monitor to show it on (backend %s); "
				"--dump FILE or --frames N do without\n",
			g.info.backend == CEL_BACKEND_SW ? "sw" : "without --present");
		return 1;
	}
	if (g.display) {
		if (gfx_begin(&g))
			goto no_picture;
		ui_splash(&g, "TUNING UP");
		if (gfx_end(&g) || gfx_show(&g) || cel_display_finish(g.display))
			goto no_picture;
	}

	a.player = rt93_start(o.audio, o.device, error, sizeof(error));
	if (!a.player) {
		gfx_close(&g);
		fprintf(stderr, "rt93-player: no sound: %s\n", error);
		return 1;
	}
	ui_init(&a.ui, a.player);
	a.snap = rt93_look(a.player);
	set_volume(&a, VOLUME);
	if (o.song) {
		song = find_song(a.player, o.song);
		if (song < 0) {
			snprintf(run_err, sizeof(run_err), "there is no song \"%s\", see --list", o.song);
			failed = true;
			goto end;
		}
		ui_move(&a.ui, song);
		play(&a, song);
		if (o.pattern)
			rt93_seek(a.player, (int)o.pattern - 1, 0);
	}
	listening = true;
	input_open(&in, o.evdev < 0 ? g.display != NULL : o.evdev);
	cel_reset_stats(g.dev);
	if (run(&a, &g, &in, &o, &t)) {
		snprintf(run_err, sizeof(run_err), "%s", g.error);
		failed = true;
	}
	cel_get_stats(g.dev, &st);
end:
	/* Restore sound card, monitor, and terminal BEFORE writing diagnostics to stderr/stdout. */
	if (rt93_close_checked(a.player, close_snd_err, sizeof(close_snd_err)))
		failed = true;
	if (gfx_close(&g)) {
		snprintf(close_gfx_err, sizeof(close_gfx_err), "%s", g.error);
		failed = true;
	}
	if (listening)
		input_close(&in);

	if (run_err[0])
		fprintf(stderr, "rt93-player: %s\n", run_err);
	if (close_snd_err[0])
		fprintf(stderr, "rt93-player: sound: %s\n", close_snd_err);
	if (close_gfx_err[0])
		fprintf(stderr, "rt93-player: %s\n", close_gfx_err);

	if (t.frames && t.ns) {
		const double n = (double)t.frames;

		printf("%llu frames, %.1f FPS; a frame: UI %.2f ms (worst %.2f), %.0f triangles, "
		       "%.1f KB pushbuffer, %llu heap calls\n",
		       (unsigned long long)t.frames, n * 1e9 / (double)t.ns, (double)t.cpu_ns / n / 1e6,
		       (double)t.cpu_worst_ns / 1e6, (double)st.triangles / n,
		       (double)st.pushbuf_bytes / n / 1024, (unsigned long long)t.allocs);
		if (st.pixels)
			printf("%.0f pixels a frame\n", (double)st.pixels / n);
	}
	if (o.gfx.validate)
		printf("validation: %llu pushbuffers checked, %u errors or warnings\n",
		       (unsigned long long)g.streams, g.issues);
	if (g.dropped)
		fprintf(stderr, "rt93-player: %u quads did not fit\n", g.dropped);
	return failed || g.issues || g.dropped || t.allocs;

no_picture:
	fprintf(stderr, "rt93-player: %s\n", g.error);
	gfx_close(&g);
	return 1;
}
