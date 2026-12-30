/* SPDX-License-Identifier: MIT */
/*
 * include/rt93.h without a librt93: made-up songs that nobody hears, by the clock, to work on
 * the screen natively. Its names and tracks are as long and as many as the real ones get.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <rt93.h>

#define SONGS 48

struct rt93_player {
	rt93_snapshot s;
	char name[SONGS][40];
	double last, at;
	int loop;
};

static const char *const banks[] = {
	"JANE SET", "DEMO SET", "PROJECT BOOTSTRAP", "SKETCHBOOK (DX / VA)", "BOOTSTRAP v2 (TUNED)",
};
static const int first[] = { 0, 7, 11, 22, 32, SONGS };
static const char *const names[] = { "jane", "demo", "mock", "synth", "boot2" };
static const char *const tracks[] = {
	"kick", "bass", "lead", "counter", "pad", "hat", "snare", "sparkle", "cittern",
	"choir", "arp", "arp2", "bell", "crystal", "whistle", "tom", "halo", "dust",
};

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

rt93_player *rt93_start(int audio, const char *device, char *error, size_t error_size)
{
	rt93_player *p = calloc(1, sizeof(*p));

	(void)device;
	if (!p) {
		snprintf(error, error_size, "out of memory");
		return NULL;
	}
	for (int i = 0; i < SONGS; i++) {
		int b = rt93_song_bank(p, i);

		snprintf(p->name[i], sizeof(p->name[i]), i % 5 == 4 ? "%s-%02d-the-small-blue-window" :
			 "%s-%02d-mock-up", names[b], i - first[b] + 1);
	}
	p->last = now();
	p->s.song = p->s.bank = -1;
	p->s.master = 0.9f;
	p->s.audio = audio == RT93_ALSA_SW ? RT93_MODE_CPU_SW :
		     audio == RT93_NULL ? RT93_MODE_SILENT : RT93_MODE_AUDIGY_FX8010;
	return p;
}

void rt93_close(rt93_player *p)
{
	free(p);
}

int rt93_close_checked(rt93_player *p, char *error, size_t error_size)
{
	(void)error;
	(void)error_size;
	free(p);
	return 0;
}

int rt93_alive(const rt93_player *p) { return p != NULL; }
int rt93_songs(const rt93_player *p) { return p ? SONGS : 0; }
int rt93_banks(const rt93_player *p) { return p ? 5 : 0; }

const char *rt93_song_name(const rt93_player *p, int song)
{
	return song >= 0 && song < SONGS ? p->name[song] : NULL;
}

const char *rt93_song_mood(const rt93_player *p, int song)
{
	(void)p;
	return song < 0 || song >= SONGS ? NULL : song % 2 ? "Mock: a short one, no sound" :
	       "Mock: forty-one names marked present, a children's counting tune in D minor and "
	       "three-four on a music box whose spring is going, the tower bell under it every "
	       "other bar, a choir holding a chord that nobody is singing, no sound";
}

int rt93_song_bank(const rt93_player *p, int song)
{
	int b = 0;

	(void)p;
	if (song < 0 || song >= SONGS)
		return -1;
	while (song >= first[b + 1])
		b++;
	return b;
}

static int count(int song)
{
	return 5 + song % 14;	/* to 18 */
}

const char *rt93_track_name(const rt93_player *p, int song, int track)
{
	(void)p;
	return song >= 0 && song < SONGS && track >= 0 && track < count(song) ? tracks[track] : NULL;
}

const char *rt93_bank_name(const rt93_player *p, int bank)
{
	(void)p;
	return bank >= 0 && bank < 5 ? banks[bank] : NULL;
}

const char *rt93_audio_name(const rt93_player *p)
{
	return p->s.audio == RT93_MODE_CPU_SW ? "MOCK CPU SW" :
	       p->s.audio == RT93_MODE_SILENT ? "MOCK SILENT" : "MOCK AUDIGY";
}

const rt93_snapshot *rt93_look(rt93_player *p)
{
	rt93_snapshot *s = &p->s;
	const double t = now();
	double row;

	if (s->song >= 0 && !s->paused)
		p->at += t - p->last;
	p->last = t;
	s->serial++;
	s->cpu_load = 12.3f;
	s->cpu_peak = 18.1f;
	if (s->song < 0)
		return s;
	row = p->at * 8;
	if (p->loop == 3 && row >= 5 * 64) {	/* the end */
		s->song = s->bank = -1;
		s->tracks = s->playing = s->form_len = s->steps = 0;
		return s;
	}
	s->elapsed_s = (float)p->at;
	s->step = (uint32_t)row % 64;
	s->form_pos = (uint32_t)row / 64 % s->form_len;
	s->loops = (uint32_t)row / 64 / s->form_len;
	s->voices = 23;
	for (uint32_t i = 0; i < s->tracks; i++) {
		const double every = 2 << i % 4, since = fmod(row + i, every);

		s->flash[i] = 0.6f * (float)exp(-since);
		s->vu[i] = 0.3f * (float)exp(-since * 0.4);
	}
	for (int i = 0; i < RT93_SCOPE; i++) {
		const double x = (p->at + i / 48000.0) * 2 * M_PI;

		s->scope[i][0] = (int16_t)(5000 * sin(x * 220) + 2500 * sin(x * 660));
		s->scope[i][1] = (int16_t)(5000 * sin(x * 220 + 1) + 2000 * sin(x * 1100));
	}
	return s;
}

int rt93_play(rt93_player *p, int song)
{
	if (song < 0 || song >= SONGS)
		return 0;
	p->at = 0;
	p->s.song = song;
	p->s.bank = rt93_song_bank(p, song);
	p->s.tracks = (uint32_t)count(song);
	p->s.form_len = 5;
	p->s.steps = 64;
	p->s.playing = 1;
	p->s.paused = p->s.muted = p->s.soloed = 0;
	return 1;
}

int rt93_stop(rt93_player *p) { p->s.song = -1; return 1; }
int rt93_pause(rt93_player *p, int paused) { p->s.paused = !!paused; return 1; }
int rt93_seek(rt93_player *p, int pos, int step) { p->at = (pos * 64 + step) / 8.0; return 1; }
int rt93_volume(rt93_player *p, float master) { p->s.master = master; return 1; }
int rt93_mute(rt93_player *p, int track) { p->s.muted ^= 1u << track; return 1; }
int rt93_solo(rt93_player *p, int track) { p->s.soloed ^= 1u << track; return 1; }
int rt93_loop(rt93_player *p, int mode) { p->loop = mode; return 1; }
