/* SPDX-License-Identifier: MIT */
/*
 * In-process stand-ins for the nv11drm and nouveau kernel drivers. They plug
 * into libcelsius below its system calls and run the streams they are given on
 * the software GPU, so the backends' whole submission path gets exercised.
 */
#ifndef FAKE_DRM_H
#define FAKE_DRM_H

#include <stdbool.h>
#include <stdint.h>

enum fake_driver { FAKE_NONE, FAKE_NV11DRM, FAKE_NOUVEAU };

/* Redirect libcelsius' system calls to a fresh fake driver. */
void fake_drm_install(enum fake_driver driver);
/* Undo that. Returns NULL, or the first rule the backend broke. */
const char *fake_drm_remove(void);

/* From now on, the nv11drm GPU executes nothing and reports a dead channel. */
void fake_drm_hang(void);
/* It fetches from somewhere else, a new address outside the ring on every look. */
void fake_drm_run_wild(void);

/* What reading the event of a page flip runs into. */
enum fake_flip {
	FLIP_OK,
	FLIP_STRAY,	/* other events before it: too short, wrong cookie, wrong CRTC */
	FLIP_LOST,	/* it never arrives; the kernel may still flip */
	FLIP_EOF,	/* read() returns 0 */
	FLIP_GARBAGE,	/* an event with an impossible length */
};
void fake_drm_break_flips(enum fake_flip how);
/* The next RMFB, GETCRTC, ... fails with EIO. 0: none does. */
void fake_drm_fail_ioctl(unsigned long request);

/* What the monitor shows; pixels == NULL means the CRTC is off. */
struct fake_drm_screen {
	uint32_t width, height, pitch, format;	/* DRM_FORMAT_* */
	uint32_t refresh_hz;
	const uint8_t *pixels;
	uint32_t mode_sets, sync_flips, async_flips;
	uint32_t busy_flips;	/* while the GPU had commands left, for other buffers */
};
struct fake_drm_screen fake_drm_get_screen(void);

struct fake_drm_stats {
	uint32_t submits;	/* pushbuf ioctls; 0 on nv11drm */
	uint32_t relocs;	/* patched by the "kernel" */
	uint32_t jumps_back;	/* times the ring's DMA_GET went backwards */
	bool busy;		/* nv11drm: the GPU has commands left */
};
struct fake_drm_stats fake_drm_get_stats(void);

#endif
