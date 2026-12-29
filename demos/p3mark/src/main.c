/* SPDX-License-Identifier: MIT */
/* Command line, frame loop, image sheet and report. */
#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "p3mark.h"

#define STREAM_HALF	(3u << 20)
#define NUM_SCENES	4u
#define SHOW_MS		15000.0		/* per scene, on the monitor without --frames */
#define METER_MS	250.0		/* between updates of the FPS on the overlay */

static const struct pm_scene *const scenes[NUM_SCENES] = {
	&pm_scene_water, &pm_scene_dot3, &pm_scene_chrome, &pm_scene_portal,
};

struct options {
	uint32_t scene;		/* 0 = all */
	cel_backend backend;
	uint32_t w, h, bpp;
	uint32_t frames;	/* 0 = SHOW_MS, by the clock */
	bool hud, validate, strict, sequence;
	bool present, vsync, loop, profile;
	const char *dump;
};

struct result {
	bool ran;
	uint32_t frames;
	uint32_t passes, lights;
	double load_ms, frame_ms, cpu_ms, fps;
	struct pm_estimate est;
	uint64_t allocs;
	uint32_t *image;	/* first frame, for the sheet */
	struct pm_pass_stat pass[PM_MAX_PASSES];
	double pass_ms[PM_MAX_PASSES];	/* --profile: sum over the frames */
};

/* -------------------------------------------------- allocation counting */

/*
 * The linker routes every malloc-family call of this program and of
 * libcelsius through here, which turns "no per-frame allocations" from a
 * promise into a number in the report.
 */
static uint64_t alloc_calls;

void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t s);
void *__real_realloc(void *p, size_t n);
void *__wrap_malloc(size_t n);
void *__wrap_calloc(size_t n, size_t s);
void *__wrap_realloc(void *p, size_t n);

void *__wrap_malloc(size_t n)
{
	alloc_calls++;
	return __real_malloc(n);
}

void *__wrap_calloc(size_t n, size_t s)
{
	alloc_calls++;
	return __real_calloc(n, s);
}

void *__wrap_realloc(void *p, size_t n)
{
	alloc_calls++;
	return __real_realloc(p, n);
}

/* ------------------------------------------------------------ utilities */

static volatile sig_atomic_t quit;

static void on_signal(int sig)
{
	(void)sig;
	quit = 1;
}

static const char *backend_name(cel_backend b)
{
	return b == CEL_BACKEND_NV11DRM ? "nv11drm" : b == CEL_BACKEND_NOUVEAU ? "nouveau" : "sw";
}

static void usage(FILE *f)
{
	fputs("usage: p3mark [options]\n"
	      "  --scene 1|2|3|4|all             (all)\n"
	      "  --backend sw|nv11drm|nouveau|auto  (auto, falls back to sw)\n"
	      "  --width W --height H            (640x480)\n"
	      "  --bpp 16|32                     R5G6B5 + Z16, without stencil, or A8R8G8B8 + Z24S8 (32)\n"
	      "  --frames N                      frames per scene, 1/30 s apart\n"
	      "                                  (1; with --present 15 s in real time)\n"
	      "  --present                       show it on the monitor, as fast as it goes\n"
	      "  --vsync                         --present, but only flip in the vertical blank\n"
	      "  --loop                          --present, over and over until Ctrl-C\n"
	      "  --hud / --no-hud                overlay (on)\n"
	      "  --dump DIR                      write PNGs, a 2x2 sheet and report.txt\n"
	      "  --sequence                      with --dump: also write every frame\n"
	      "  --profile                       GPU time of every pass; drains the GPU between them\n"
	      "  --validate                      check every pushbuffer, fail on any issue\n"
	      "  --strict-hw                     sw backend: eye w from modelview 0, as on NV11\n",
	      f);
}

static uint32_t number(const char *s, const char *what, uint32_t lo, uint32_t hi)
{
	char *end;
	unsigned long v = strtoul(s, &end, 10);

	if (!*s || *end || v < lo || v > hi) {
		fprintf(stderr, "p3mark: %s must be %u..%u, not \"%s\"\n", what, lo, hi, s);
		exit(2);
	}
	return (uint32_t)v;
}

static struct options parse(int argc, char **argv)
{
	enum { SCENE = 256, BACKEND, WIDTH, HEIGHT, BPP, FRAMES, PRESENT, VSYNC, LOOP, HUD, NO_HUD, DUMP, SEQUENCE, VALIDATE,
	       STRICT, PROFILE, HELP };
	static const struct option longopts[] = {
		{ "scene", required_argument, NULL, SCENE },
		{ "backend", required_argument, NULL, BACKEND },
		{ "width", required_argument, NULL, WIDTH },
		{ "height", required_argument, NULL, HEIGHT },
		{ "bpp", required_argument, NULL, BPP },
		{ "frames", required_argument, NULL, FRAMES },
		{ "present", no_argument, NULL, PRESENT },
		{ "vsync", no_argument, NULL, VSYNC },
		{ "loop", no_argument, NULL, LOOP },
		{ "hud", no_argument, NULL, HUD },
		{ "no-hud", no_argument, NULL, NO_HUD },
		{ "dump", required_argument, NULL, DUMP },
		{ "sequence", no_argument, NULL, SEQUENCE },
		{ "validate", no_argument, NULL, VALIDATE },
		{ "strict-hw", no_argument, NULL, STRICT },
		{ "profile", no_argument, NULL, PROFILE },
		{ "help", no_argument, NULL, HELP },
		{ NULL, 0, NULL, 0 },
	};
	struct options o = { .w = 640, .h = 480, .bpp = 32, .hud = true };
	int c;

	while ((c = getopt_long(argc, argv, "h", longopts, NULL)) != -1) {
		switch (c) {
		case SCENE:
			o.scene = strcmp(optarg, "all") ? number(optarg, "--scene", 1, NUM_SCENES) :
							  0;
			break;
		case BACKEND:
			if (!strcmp(optarg, "sw"))
				o.backend = CEL_BACKEND_SW;
			else if (!strcmp(optarg, "nv11drm"))
				o.backend = CEL_BACKEND_NV11DRM;
			else if (!strcmp(optarg, "nouveau"))
				o.backend = CEL_BACKEND_NOUVEAU;
			else if (!strcmp(optarg, "auto"))
				o.backend = CEL_BACKEND_AUTO;
			else
				goto bad;
			break;
		case WIDTH:
			o.w = number(optarg, "--width", 64, 2046) & ~1u;
			break;
		case HEIGHT:
			o.h = number(optarg, "--height", 48, 2046) & ~1u;
			break;
		case BPP:
			o.bpp = number(optarg, "--bpp", 16, 32);
			if (o.bpp != 16 && o.bpp != 32)
				goto bad;
			break;
		case FRAMES:
			o.frames = number(optarg, "--frames", 1, 100000);
			break;
		case LOOP:
			o.loop = o.present = true;
			break;
		case VSYNC:
			o.vsync = o.present = true;
			break;
		case PRESENT:
			o.present = true;
			break;
		case HUD:
			o.hud = true;
			break;
		case NO_HUD:
			o.hud = false;
			break;
		case DUMP:
			o.dump = optarg;
			break;
		case SEQUENCE:
			o.sequence = true;
			break;
		case VALIDATE:
			o.validate = true;
			break;
		case STRICT:
			o.strict = true;
			break;
		case PROFILE:
			o.profile = true;
			break;
		case HELP:
		case 'h':
			usage(stdout);
			exit(0);
		default:
			goto bad;
		}
	}
	if (optind == argc) {
		if (!o.frames && !o.present)
			o.frames = 1;
		return o;
	}
bad:
	usage(stderr);
	exit(2);
}

/* mkdir -p */
static void make_dirs(const char *path)
{
	char tmp[512];

	snprintf(tmp, sizeof(tmp), "%s", path);
	for (char *p = tmp + 1;; p++) {
		char c = *p;

		if (c && c != '/')
			continue;
		*p = '\0';
		if (mkdir(tmp, 0777) && errno != EEXIST) {
			fprintf(stderr, "p3mark: %s: %s\n", tmp, strerror(errno));
			exit(1);
		}
		if (!c)
			return;
		*p = c;
	}
}

static void write_png(const char *dir, const char *file, uint32_t w, uint32_t h, const uint32_t *px)
{
	char path[600];
	int err;

	snprintf(path, sizeof(path), "%s/%s.png", dir, file);
	err = cel_write_png(path, w, h, px);
	if (err) {
		fprintf(stderr, "p3mark: %s: %s\n", path, strerror(-err));
		exit(1);
	}
	printf("  wrote %s\n", path);
}

/* ------------------------------------------------------------ scene loop */

struct mark {
	uint32_t tex, buf, state, target, mem;
};

static struct mark scene_mark(const struct pm_app *a)
{
	return (struct mark){ a->num_tex, a->num_buf, a->num_state, a->num_target, a->num_mem };
}

static void drain(struct pm_app *a)
{
	if (cel_wait_idle(a->dev))
		pm_die(a, "waiting for the GPU");
}

/* Show what has been presented so far, all of it, and let the GPU finish. */
static void settle(struct pm_app *a)
{
	if (a->display && cel_display_finish(a->display))
		pm_die(a, "showing the last frame");
	drain(a);
}

static void scene_release(struct pm_app *a, struct mark m)
{
	drain(a);
	while (a->num_state > m.state)
		cel_state_free(a->state[--a->num_state].s);
	while (a->num_tex > m.tex)
		cel_texture_destroy(a->tex[--a->num_tex]);
	while (a->num_target > m.target)
		cel_target_destroy(a->target[--a->num_target]);
	while (a->num_buf > m.buf)
		cel_buffer_destroy(a->buf[--a->num_buf]);
	while (a->num_mem > m.mem)
		free(a->mem[--a->num_mem]);
}

static void frame_begin(struct pm_app *a, float t)
{
	cel_frame_stats st;
	uint32_t half = ++a->frame & 1;

	/* The other half may still be in flight, this one must not be. */
	if (a->half_fence[half] && cel_wait_fence(a->dev, a->half_fence[half], -1))
		pm_die(a, "waiting for the previous frame");
	a->stream_off = half * STREAM_HALF;
	a->stream_end = a->stream_off + STREAM_HALF;
	a->t = t;
	a->num_passes = 0;
	a->fog = (cel_fog){ 0 };
	a->weighting = false;
	cel_get_stats(a->dev, &st);
	a->last_pixels = st.pixels;
	a->last_fragments = st.fragments;
}

/* Show a->rt and move on to the other buffer. */
static void present(struct pm_app *a, const struct options *o)
{
	if (cel_display_present(a->display, o->vsync))
		pm_die(a, "present");
	a->rt = cel_display_backbuffer(a->display);
}

static void run_scene(struct pm_app *a, const struct options *o, uint32_t index, struct result *r)
{
	const struct pm_scene *s = scenes[index];
	const struct mark mark = scene_mark(a);
	const float step = 1 / 30.0f;
	double start = pm_now_ms(), fps = 0, meter = 0;
	uint32_t metered = 0;
	uint64_t allocs = 0;
	uint32_t *scratch = NULL;
	void *priv;

	*r = (struct result){ 0 };
	if (o->dump) {
		r->image = malloc((size_t)o->w * o->h * 4);
		scratch = malloc((size_t)o->w * o->h * 4);
		if (!r->image || !scratch)
			pm_die(a, "out of memory");
	}
	printf("Scene %u: %s\n", index + 1, s->title);
	fflush(stdout);
	priv = s->init(a);
	r->load_ms = pm_now_ms() - start;

	/* Frame -1 warms up caches and grows the command buffer; it is not counted. */
	for (int64_t f = -1; !quit || f < 1; f++) {
		double cpu, now;
		float at = 0;

		if (f > 0)
			at = o->frames ? (float)f * step : (float)(pm_now_ms() - start) / 1000;
		if (o->frames ? f == (int64_t)o->frames : at * 1000 >= (float)SHOW_MS)
			break;
		if (f == 0) {
			settle(a);
			now = pm_now_ms();
			fps = 1e3 / (now - start);	/* until there is something better */
			start = meter = now;
		}
		if (f < 0)
			start = pm_now_ms();
		frame_begin(a, s->hero_time + at);
		allocs = alloc_calls;
		a->gpu_ms = 0;
		cpu = pm_now_ms();
		s->frame(a, priv);
		/* The last flush doubles as the frame's only fence. */
		if (o->hud || o->profile)
			pm_flush(a);
		else
			pm_submit(a);
		for (uint32_t k = 0; o->profile && f >= 0 && k < a->num_passes; k++)
			r->pass_ms[k] += a->pass[k].gpu_ms;
		if (f >= 0)
			r->cpu_ms += pm_now_ms() - cpu - a->gpu_ms;
		if (f == 0) {
			r->passes = a->num_passes;
			r->lights = a->active_lights;
			r->est = pm_estimate(a);
			memcpy(r->pass, a->pass, sizeof(r->pass));
		}
		if (o->hud) {
			pm_hud(a, s, index, f > 0 ? (uint32_t)f : 0, o->frames, fps);
			pm_submit(a);
		} else if (o->profile) {
			pm_submit(a);
		}
		if (f >= 0)
			r->allocs += alloc_calls - allocs;
		if (o->dump && f >= 0 && (f == 0 || o->sequence)) {
			uint32_t *px = f == 0 ? r->image : scratch;
			double t;

			drain(a);	/* the GPU's time does count */
			t = pm_now_ms();
			if (cel_target_read_color(a->rt, px))
				pm_die(a, "readback");
			if (f == 0)
				write_png(o->dump, s->file, o->w, o->h, px);
			if (o->sequence) {
				char name[96];

				snprintf(name, sizeof(name), "%s_%04u", s->file, (uint32_t)f);
				write_png(o->dump, name, o->w, o->h, px);
			}
			t = pm_now_ms() - t;	/* file output is not rendering time */
			start += t;
			meter += t;
		}
		if (a->display) {
			allocs = alloc_calls;
			present(a, o);
			r->allocs += alloc_calls - allocs;
		}
		if (f < 0)
			continue;
		r->frames++;
		now = pm_now_ms();
		metered++;
		if (!a->display) {
			fps = 1e3 * r->frames / (now - start);
		} else if (now - meter >= METER_MS) {
			fps = 1e3 * metered / (now - meter);
			meter = now;
			metered = 0;
		}
	}
	settle(a);
	r->frame_ms = (pm_now_ms() - start) / r->frames;
	r->cpu_ms /= r->frames;
	r->fps = 1e3 / r->frame_ms;
	r->ran = true;
	printf("  %u tris, %u draws, %u passes, %.0f KB pushbuffer, %.1f ms/frame (%s)\n", r->est.tris,
	       r->est.draws, r->passes, r->est.push / 1024, r->frame_ms,
	       backend_name(a->info.backend));
	if (a->display)
		printf("  %u frames shown, %.1f FPS\n", r->frames, r->fps);
	free(scratch);
	scene_release(a, mark);
}

/* --------------------------------------------------------------- report */

/* Geometric mean, so that no single scene dominates; 60 fps everywhere = 6000. */
static uint32_t score(const struct result *r, bool hw)
{
	double sum = 0;
	uint32_t n = 0;

	for (uint32_t i = 0; i < NUM_SCENES; i++) {
		if (!r[i].ran)
			continue;
		sum += log(hw ? r[i].fps : r[i].est.fps);
		n++;
	}
	return n ? (uint32_t)(100 * exp(sum / n) + 0.5) : 0;
}

static void report(FILE *f, const struct pm_app *a, const struct options *o, const struct result *r)
{
	const bool hw = a->info.backend != CEL_BACKEND_SW;
	char mode[40];

	fprintf(f, "P3MARK 2001 // NV11 CELSIUS\n\n");
	fprintf(f, "backend      %s%s\n", backend_name(a->info.backend),
		hw ? "" : o->strict ? " (reference, strict NV11 vertex weighting)" : " (reference)");
	pm_mode_name(a, mode, sizeof(mode));
	fprintf(f, "mode         %s, ", mode);
	if (o->frames)
		fprintf(f, "%u frame%s", o->frames, o->frames > 1 ? "s" : "");
	else
		fprintf(f, "%.0f s", SHOW_MS / 1000);
	fprintf(f, " per scene, overlay %s\n", o->hud ? "on" : "off");
	if (a->display) {
		cel_display_info d;

		cel_display_get_info(a->display, &d);
		fprintf(f, "monitor      %ux%u at %.2f Hz, vsync %s, %llu frames shown\n", d.width,
			d.height, d.refresh_mhz / 1e3, o->vsync ? "on" : "off",
			(unsigned long long)d.presents);
	}
	if (o->validate)
		fprintf(f, "validation   %llu pushbuffers checked, %u errors or warnings\n",
			(unsigned long long)a->streams_checked, a->issues);
	fprintf(f, "\nscene                           tris   verts  draws passes lights  push KB  AGP KB  "
		   "heap  cpu ms  %s\n",
		hw ? "measured fps" : "est. fps  est. bus@60  limit   ref ms");
	for (uint32_t i = 0; i < NUM_SCENES; i++) {
		const struct pm_estimate *e = &r[i].est;

		if (!r[i].ran)
			continue;
		fprintf(f, "%u %-26s %7u %7u %6u %6u %6u %8.1f %7.1f %5llu %7.2f  ", i + 1,
			scenes[i]->title, e->tris, e->verts, e->draws, r[i].passes, r[i].lights,
			e->push / 1024, e->agp / 1024, (unsigned long long)r[i].allocs, r[i].cpu_ms);
		if (hw)
			fprintf(f, "%12.1f\n", r[i].fps);
		else
			fprintf(f, "%8.1f %10.0f%%  %-6s %7.1f\n", e->fps, e->bus_share * 100,
				pm_limit_name[e->limit], r[i].frame_ms);
	}
	fprintf(f, "\nP3Mark score: %u%s\n", score(r, hw), hw ? "" : " (estimated)");
	fprintf(f, "\nCounts are for the first frame without the overlay. verts: misses of a simulated\n"
		   "16-entry vertex cache. AGP: streamed vertices, without the pushbuffer. heap: malloc,\n"
		   "calloc and realloc calls during all counted frames. cpu: building the frame on this\n"
		   "machine, submitting and rasterising excluded.\n");
	if (!hw)
		fprintf(f,
"\nEstimated numbers come from a cost model fitted to a GeForce2 MX400: 1.6 GB/s of memory\n"
"traffic or 364 Mfragment/s (187 blended at 32 bpp), whichever is slower, plus 36 ns per\n"
"vertex and what its lights cost or 45 ns of setup per triangle, and at least 683 MB/s\n"
"worth of AGP transfers. It meets the measured time of a pass to about 14 %% (rms). CPU\n"
"time is not included.\n");

	for (uint32_t i = 0; i < NUM_SCENES && hw && o->profile; i++) {
		double sum = 0;

		if (!r[i].ran)
			continue;
		fprintf(f, "\n%-28s %7s %7s %6s %6s %7s %7s\n", scenes[i]->title, "tris", "verts", "draws",
			"lights", "push KB", "GPU ms");
		for (uint32_t k = 0; k < r[i].passes; k++) {
			const struct pm_pass_stat *p = &r[i].pass[k];
			const double ms = r[i].pass_ms[k] / r[i].frames;

			sum += ms;
			fprintf(f, "  %-26s %7u %7u %6u %6u %7.1f %7.2f\n", p->name, p->tris, p->verts,
				p->draws, p->lights, p->push_bytes / 1024, ms);
		}
		fprintf(f, "  %-26s %44.2f\n", "sum", sum);
	}
	for (uint32_t i = 0; i < NUM_SCENES; i++) {
		if (!r[i].ran || hw)
			continue;
		fprintf(f, "\n%-28s %8s %8s %7s %6s %7s %7s %7s %7s %7s %6s\n", scenes[i]->title, "fragm.", "pixels",
			"verts", "lights", "push KB", "AGP KB", "vtx MB", "blit MB", "bus MB", "ms");
		for (uint32_t k = 0; k < r[i].passes; k++) {
			const struct pm_pass_stat *p = &r[i].pass[k];
			enum pm_limit limit;
			double ms = pm_pass_ms(a, p, &limit);

			fprintf(f, "  %-26s %8.0f %8.0f %7u %6u %7.1f %7.1f %7.2f %7.2f %7.2f %6.2f %s\n",
				p->name, p->fragments, p->pixels, p->verts, p->lights, p->push_bytes / 1024,
				p->agp_vtx / 1024, p->vram_vtx / 1e6, p->blit_bytes / 1e6,
				(p->pixel_bytes + p->blit_bytes + p->vram_vtx) / 1e6, ms,
				pm_limit_name[limit]);
		}
	}
}

/* 2x2 sheet of the scenes at full size. */
static void write_sheet(const struct options *o, const struct result *r)
{
	const uint32_t gap = 4, sw = o->w * 2 + gap * 3, sh = o->h * 2 + gap * 3;
	uint32_t *sheet = malloc((size_t)sw * sh * 4);

	if (!sheet)
		return;
	for (size_t i = 0; i < (size_t)sw * sh; i++)
		sheet[i] = 0xff0a0c14;
	for (uint32_t i = 0; i < NUM_SCENES; i++) {
		uint32_t x = gap + i % 2 * (o->w + gap), y = gap + i / 2 * (o->h + gap);

		for (uint32_t row = 0; row < o->h; row++)
			memcpy(&sheet[(size_t)(y + row) * sw + x], &r[i].image[(size_t)row * o->w],
			       (size_t)o->w * 4);
	}
	write_png(o->dump, "p3mark_showcase_2x2", sw, sh, sheet);
	free(sheet);
}

int main(int argc, char **argv)
{
	const struct options o = parse(argc, argv);
	const cel_device_desc desc = {
		.backend = o.backend,
		.push_size = 2u << 20,
		.validate = o.validate,
		.sw_eye_w_from_mv0 = o.strict,
	};
	static struct pm_app app;
	static struct result result[NUM_SCENES];
	struct pm_app *a = &app;
	uint64_t allocs = 0;
	char mode[40];
	int err;

	/* Flush denormals to zero: on a Pentium III an operation that makes one takes 142 cycles. */
	_mm_setcsr(_mm_getcsr() | 0x8000);
	err = cel_device_open(&desc, &a->dev);
	if (err) {
		fprintf(stderr, "p3mark: cannot open the %s backend: %s\n",
			o.backend == CEL_BACKEND_AUTO ? "auto" : backend_name(o.backend),
			strerror(-err));
		return 1;
	}
	cel_device_get_info(a->dev, &a->info);
	a->w = o.w;
	a->h = o.h;
	a->aspect = (float)o.w / (float)o.h;
	a->lowres = o.w < 320;
	a->validate = o.validate;
	a->profile = o.profile;
	a->bpp = o.bpp;
	pm_mode_name(a, mode, sizeof(mode));
	printf("P3MARK 2001 // NV11 CELSIUS  [%s, %s]\n", backend_name(a->info.backend), mode);
	if (cel_cmdbuf_create(a->dev, &a->cb))
		pm_die(a, "command buffer");
	if (o.present) {
		/* Let the frame finish and put the console back. */
		const struct sigaction sa = { .sa_handler = on_signal, .sa_flags = SA_RESTART };

		sigaction(SIGINT, &sa, NULL);
		sigaction(SIGTERM, &sa, NULL);
		if (cel_display_open(a->dev, o.w, o.h, o.bpp == 16 ? CEL_FMT_R5G6B5 : CEL_FMT_A8R8G8B8,
				     &a->display))
			pm_die(a, "display");
		a->rt = cel_display_backbuffer(a->display);
	} else {
		a->rt = pm_target(a, &(cel_target_desc){
			o.w, o.h, o.bpp == 16 ? CEL_FMT_R5G6B5 : CEL_FMT_A8R8G8B8,
			o.bpp == 16 ? CEL_FMT_Z16 : CEL_FMT_Z24S8 });
	}
	a->stream = pm_buffer(a, 2 * STREAM_HALF, CEL_BUF_AGP);
	a->stream_map = cel_buffer_map(a->stream);
	a->glow = pm_glow(a, 64, 2.2f);
	a->star = pm_star(a, 128);
	pm_hud_init(a);
	if (o.dump)
		make_dirs(o.dump);

	do {
		for (uint32_t i = 0; i < NUM_SCENES && !quit; i++) {
			if (o.scene && o.scene != i + 1)
				continue;
			free(result[i].image);
			allocs += result[i].allocs;
			run_scene(a, &o, i, &result[i]);
		}
	} while (o.loop && !quit);

	putchar('\n');
	report(stdout, a, &o, result);
	if (o.dump) {
		char path[600];
		FILE *f;

		if (!o.scene && result[NUM_SCENES - 1].ran)
			write_sheet(&o, result);
		snprintf(path, sizeof(path), "%s/report.txt", o.dump);
		f = fopen(path, "w");
		if (f)
			report(f, a, &o, result);
		if (!f || fclose(f)) {
			fprintf(stderr, "p3mark: %s: %s\n", path, strerror(errno));
			return 1;
		}
		printf("  wrote %s\n", path);
	}
	for (uint32_t i = 0; i < NUM_SCENES; i++) {
		allocs += result[i].allocs;
		free(result[i].image);
	}
	scene_release(a, (struct mark){ 0 });
	err = cel_display_close(a->display);
	if (err)
		fprintf(stderr, "p3mark: FAILED to give the monitor back: %s\n", cel_last_error(a->dev));
	cel_cmdbuf_destroy(a->cb);
	cel_device_close(a->dev);
	if (a->issues || allocs) {
		fprintf(stderr, "p3mark: FAILED: %u validator issues, %llu heap calls in frames\n",
			a->issues, (unsigned long long)allocs);
		return 1;
	}
	return err ? 1 : 0;
}
