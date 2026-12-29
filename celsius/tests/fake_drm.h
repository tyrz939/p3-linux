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

struct fake_drm_stats {
	uint32_t submits;	/* pushbuf ioctls; 0 on nv11drm */
	uint32_t relocs;	/* patched by the "kernel" */
	uint32_t jumps_back;	/* times the ring's DMA_GET went backwards */
};
struct fake_drm_stats fake_drm_get_stats(void);

#endif
