/* SPDX-License-Identifier: (GPL-2.0 WITH Linux-syscall-note) OR MIT */
/*
 * nv11drm / libcelsius shared userspace ABI.
 *
 * This file exists twice and both copies MUST stay byte-for-byte identical:
 *   drivers/nv11drm/nv11drm_uapi.h
 *   celsius/include/celsius/nv11_uapi.h
 *
 * Every struct is naturally aligned, has no implicit padding, and has the same
 * layout for 32-bit and 64-bit userspace. All "pad" fields must be zero.
 */
#ifndef NV11_UAPI_H
#define NV11_UAPI_H

#include <drm/drm.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define NV11_DRM_NAME			"nv11drm"

/* ------------------------------------------------------------------ ioctls */

#define DRM_NV11_GET_PARAM		0x00
#define DRM_NV11_GEM_NEW		0x01
#define DRM_NV11_CHANNEL_NEW		0x02
#define DRM_NV11_WAIT_FENCE		0x03
#define DRM_NV11_CHANNEL_FREE		0x04

/* -------------------------------------------------------------- GET_PARAM */

#define NV11_PARAM_CHIPSET		0	/* 0x11 (NV11) or 0x15 (NV15) */
#define NV11_PARAM_VRAM_SIZE		1	/* bytes, including PRAMIN */
#define NV11_PARAM_VRAM_DDR		2	/* 1 = DDR, 0 = SDR */
#define NV11_PARAM_VRAM_BUS_WIDTH	3	/* bits: 32, 64 or 128 */
#define NV11_PARAM_AGP_SIZE		4	/* bytes behind NV11_DOMAIN_AGP */
#define NV11_PARAM_CLASS_3D		5	/* 0x0096 */
#define NV11_PARAM_VRAM_SPLIT		6	/* first byte of VRAM_HIGH */

struct drm_nv11_get_param {
	__u32 param;		/* in:  NV11_PARAM_* */
	__u32 pad;
	__u64 value;		/* out */
};

/* ---------------------------------------------------------------- GEM_NEW */

/*
 * Buffers never move. gpu_offset is final for the lifetime of the handle and
 * may be baked into pre-encoded command streams:
 *   VRAM_LOW / VRAM_HIGH: offset inside NV11_HANDLE_DMA_VRAM
 *   AGP:                  offset inside NV11_HANDLE_DMA_AGP
 */
#define NV11_DOMAIN_VRAM_LOW		0	/* colour buffers, textures, VBs */
#define NV11_DOMAIN_VRAM_HIGH		1	/* depth / stencil */
#define NV11_DOMAIN_AGP			2	/* AGP aperture or PCI GART */

/*
 * Cover the buffer with one of the 8 hardware tile regions. VRAM only.
 * tile_pitch must be {1,3,5,7} * 2^n * 256 bytes and at most 0xe000. If all
 * regions are in use the buffer is still created and the flag is cleared on
 * return. Tiling is transparent to both CPU and GPU addressing.
 */
#define NV11_FLAG_TILED			0x00000001

struct drm_nv11_gem_new {
	__u64 size;		/* in: bytes; out: rounded-up size */
	__u32 domain;		/* in:  NV11_DOMAIN_* */
	__u32 flags;		/* in/out: NV11_FLAG_* */
	__u32 tile_pitch;	/* in:  bytes, 0 unless NV11_FLAG_TILED */
	__u32 handle;		/* out: GEM handle, free with DRM_IOCTL_GEM_CLOSE */
	__u64 gpu_offset;	/* out */
	__u64 map_offset;	/* out: mmap() offset on the DRM fd (MAP_SHARED) */
};

/* ------------------------------------------------------------ CHANNEL_NEW */

/*
 * Object handles that exist in every channel. Bind an engine object with
 * method 0x0000 on a subchannel, then pass the DMA handles to the object's
 * SET_CONTEXT_DMA_* methods (0x0180..0x01fc).
 */
#define NV11_HANDLE_DMA_VRAM		0xbeef0201u	/* all VRAM below PRAMIN, RW */
#define NV11_HANDLE_DMA_AGP		0xbeef0202u	/* AGP / PCI GART, RW */
#define NV11_HANDLE_DMA_NOTIFY		0xbeef0203u	/* scratch notifier in PRAMIN */
#define NV11_HANDLE_NULL		0xbeef0030u	/* class 0x0030 null object */
#define NV11_HANDLE_M2MF		0xbeef0039u	/* class 0x0039 */
#define NV11_HANDLE_ROP			0xbeef0043u	/* class 0x0043 */
#define NV11_HANDLE_PATTERN		0xbeef0044u	/* class 0x0044 */
#define NV11_HANDLE_GDI			0xbeef004au	/* class 0x004a */
#define NV11_HANDLE_SWZSURF		0xbeef0052u	/* class 0x0052 */
#define NV11_HANDLE_SURF2D		0xbeef0062u	/* class 0x0062 */
#define NV11_HANDLE_SIFM		0xbeef0089u	/* class 0x0089 */
#define NV11_HANDLE_3D			0xbeef0096u	/* class 0x0096 Celsius */
#define NV11_HANDLE_BLIT		0xbeef009fu	/* class 0x009f */

/* Dword registers inside the USERD doorbell mapping. */
#define NV11_USERD_DMA_PUT		0x40	/* W: submit up to this offset */
#define NV11_USERD_DMA_GET		0x44	/* R */
#define NV11_USERD_REFERENCE		0x48	/* R: last executed method 0x0050 */
#define NV11_USERD_SIZE			0x10000

/*
 * Create the hardware channel. Only one exists at a time: -EBUSY if another
 * client owns it.
 *
 * DMA_GET and DMA_PUT start at push_offset, which equals the gpu_offset of
 * the pushbuffer BO. All DMA_PUT values and pushbuffer JUMP targets are in
 * that same address space (they are NOT relative to the start of the BO).
 */
struct drm_nv11_channel_new {
	__u32 push_handle;	/* in:  GEM handle of the pushbuffer BO */
	__u32 flags;		/* in:  must be 0 */
	__u32 chid;		/* out: channel id */
	__u32 userd_size;	/* out: NV11_USERD_SIZE */
	__u64 userd_offset;	/* out: mmap() offset of the USERD doorbell */
	__u64 push_offset;	/* out: initial DMA_GET == DMA_PUT */
};

/* ------------------------------------------------------------- WAIT_FENCE */

/*
 * Wait until (__s32)(reference - fence) >= 0, where reference is the operand
 * of the last executed SET_REFERENCE (method 0x0050). The hardware executes
 * that method only once all earlier commands have completed.
 *
 * Errors: ETIME (not reached in time), EIO (channel died on a GPU error;
 * free it and create a new one), EINTR (timeout_ns holds the time left).
 * reference is valid on success and on every one of those errors.
 */
struct drm_nv11_wait_fence {
	__u32 chid;		/* in */
	__u32 fence;		/* in */
	__s64 timeout_ns;	/* in: relative; 0 = poll, < 0 = forever; out: left */
	__u32 reference;	/* out: current reference value */
	__u32 pad;
};

/* ----------------------------------------------------------- CHANNEL_FREE */

/* Drains the channel, then revokes every existing USERD mapping of it. */
struct drm_nv11_channel_free {
	__u32 chid;		/* in */
	__u32 pad;
};

#define DRM_IOCTL_NV11_GET_PARAM \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NV11_GET_PARAM, struct drm_nv11_get_param)
#define DRM_IOCTL_NV11_GEM_NEW \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NV11_GEM_NEW, struct drm_nv11_gem_new)
#define DRM_IOCTL_NV11_CHANNEL_NEW \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NV11_CHANNEL_NEW, struct drm_nv11_channel_new)
#define DRM_IOCTL_NV11_WAIT_FENCE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NV11_WAIT_FENCE, struct drm_nv11_wait_fence)
#define DRM_IOCTL_NV11_CHANNEL_FREE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NV11_CHANNEL_FREE, struct drm_nv11_channel_free)

#if defined(__cplusplus)
}
#endif

#endif /* NV11_UAPI_H */
