/* SPDX-License-Identifier: MIT */
/*
 * Mainline nouveau backend, using the legacy GEM_PUSHBUF ioctl.
 *
 * Differences from nv11drm:
 *  - Buffers may move between submits. The kernel reports where they were last
 *    (the "presumed" offset) and patches our relocations if that is stale.
 *  - The kernel jumps to our pushbuffer from its own ring and overwrites the
 *    last two dwords with the jump back.
 *  - Method 0x0050 belongs to the kernel's fences, so ours are tied to the
 *    pushbuffer BO of each submit instead.
 *
 * DMA objects and engine objects get the same handles as on nv11drm, which
 * keeps the method streams identical.
 */
#define _GNU_SOURCE
#include <drm/nouveau_drm.h>
#include <stdlib.h>
#include <time.h>

#include "internal.h"

/* Used by every libdrm client, but missing from the exported header. */
struct grobj_alloc {
	int channel;
	uint32_t handle;
	int class;
};
struct notifierobj_alloc {
	uint32_t channel;
	uint32_t handle;
	uint32_t size;
	uint32_t offset;	/* out */
};
#ifndef DRM_NOUVEAU_GROBJ_ALLOC
#define DRM_NOUVEAU_GROBJ_ALLOC 0x04
#endif
#define IOCTL_GROBJ_ALLOC DRM_IOW(DRM_COMMAND_BASE + DRM_NOUVEAU_GROBJ_ALLOC, struct grobj_alloc)

#ifndef DRM_NOUVEAU_NOTIFIEROBJ_ALLOC
#define DRM_NOUVEAU_NOTIFIEROBJ_ALLOC 0x05
#endif
#define IOCTL_NOTIFIEROBJ_ALLOC \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_NOUVEAU_NOTIFIEROBJ_ALLOC, struct notifierobj_alloc)

#define NOTIFY_SIZE	64	/* M2MF writes bytes 16 to 31 */
#define NUM_PUSH	8
#define SUFFIX_DWORDS	2	/* the kernel's jump back */

struct push_bo {
	cel_buffer buf;		/* domain is unused */
	bool busy;		/* may still be read by the GPU */
	uint32_t fence;		/* of its submit, 0 = none */
};

struct nouveau_device {
	int channel;
	bool have_channel;
	uint32_t push_domain, push_size;
	struct push_bo push[NUM_PUSH];
	uint32_t next;		/* push to use next, in submission order */
	uint32_t serial;	/* tells which buffers are already listed */

	struct drm_nouveau_gem_pushbuf_bo bo[NOUVEAU_GEM_MAX_BUFFERS];
	cel_buffer *bo_buf[NOUVEAU_GEM_MAX_BUFFERS];
	struct drm_nouveau_gem_pushbuf_reloc reloc[NOUVEAU_GEM_MAX_RELOCS];
	uint32_t num_bo, num_reloc;
};

/* -------------------------------------------------------------- buffers */

static int bo_new(cel_device *dev, cel_buffer *buf, uint32_t domain, uint32_t tile_mode,
		  uint32_t tile_flags)
{
	struct drm_nouveau_gem_new req = {
		.info = {
			.domain = domain | NOUVEAU_GEM_DOMAIN_MAPPABLE,
			.size = buf->size,
			.tile_mode = tile_mode,
			.tile_flags = tile_flags,
		},
		.align = 4096,
	};
	int err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NOUVEAU_GEM_NEW, &req);

	if (err)
		return err;
	buf->handle = req.info.handle;
	buf->offset = (uint32_t)req.info.offset;
	buf->map_size = (size_t)req.info.size;
	buf->map = cel_drm.mmap(dev->drm_fd, buf->map_size, req.info.map_handle);
	if (buf->map == CEL_MAP_FAILED) {
		struct drm_gem_close c = { .handle = buf->handle };

		err = -errno;
		cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_GEM_CLOSE, &c);
		buf->handle = 0;
	}
	return err;
}

static void bo_free(cel_device *dev, cel_buffer *buf)
{
	struct drm_gem_close c = { .handle = buf->handle };

	if (!buf->handle)
		return;
	cel_drm.munmap(buf->map, buf->map_size);
	cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_GEM_CLOSE, &c);
	buf->handle = 0;
}

static uint32_t gem_domain(const cel_buffer *buf)
{
	return buf->domain == CEL_BUF_AGP ? NOUVEAU_GEM_DOMAIN_GART : NOUVEAU_GEM_DOMAIN_VRAM;
}

static int nouveau_buffer_init(cel_device *dev, cel_buffer *buf,
			       const struct cel_buffer_hint *hint)
{
	uint32_t flags = 0;

	/* With a tile mode, nouveau itself keeps colour and depth in opposite
	 * halves of VRAM. */
	if (hint->tile_pitch) {
		flags = hint->cpp == 2 ? NOUVEAU_GEM_TILE_16BPP : NOUVEAU_GEM_TILE_32BPP;
		if (hint->zeta)
			flags |= NOUVEAU_GEM_TILE_ZETA;
	}
	return bo_new(dev, buf, gem_domain(buf), hint->tile_pitch, flags);
}

static void nouveau_buffer_fini(cel_device *dev, cel_buffer *buf)
{
	bo_free(dev, buf);	/* the kernel defers the release until it is idle */
}

/* --------------------------------------------------------------- fences */

/* timeout_ns < 0 waits forever. */
static int wait_push(cel_device *dev, struct push_bo *p, int64_t timeout_ns)
{
	/* WRITE waits for readers too, and all the GPU does is read it. */
	struct drm_nouveau_gem_cpu_prep req = {
		.handle = p->buf.handle, .flags = NOUVEAU_GEM_CPU_PREP_WRITE,
	};
	const struct timespec nap = { .tv_nsec = 100000 };
	struct timespec now;
	int64_t deadline = 0;
	int err;

	if (!p->busy)
		return 0;
	if (timeout_ns < 0) {
		do {	/* the kernel gives up every 30 s */
			err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NOUVEAU_GEM_CPU_PREP, &req);
		} while (err == -EBUSY);
	} else {
		req.flags |= NOUVEAU_GEM_CPU_PREP_NOWAIT;
		for (;;) {
			int64_t t;

			err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NOUVEAU_GEM_CPU_PREP, &req);
			if (err != -EBUSY)
				break;
			clock_gettime(CLOCK_MONOTONIC, &now);
			t = now.tv_sec * (int64_t)1000000000 + now.tv_nsec;
			if (!deadline)
				deadline = timeout_ns > INT64_MAX - t ? INT64_MAX : t + timeout_ns;
			if (t >= deadline)
				return -ETIME;
			nanosleep(&nap, NULL);
		}
	}
	if (!err)
		p->busy = false;
	return err;
}

static int nouveau_wait(cel_device *dev, uint32_t fence, int64_t timeout_ns)
{
	struct nouveau_device *nv = dev->priv;

	/* The last pushbuffer of that submit; if it was reused, it is done. */
	for (uint32_t i = 1; i <= NUM_PUSH; i++) {
		struct push_bo *p = &nv->push[(nv->next - i) % NUM_PUSH];

		if (p->fence == fence)
			return wait_push(dev, p, timeout_ns);
	}
	return 0;
}

/* --------------------------------------------------------------- submit */

/* Slot of buf in the kernel's buffer list, or -1 if the list is full. */
static int list_buffer(struct nouveau_device *nv, cel_buffer *buf, uint32_t domain, bool write)
{
	struct drm_nouveau_gem_pushbuf_bo *b;

	if (buf->index_serial != nv->serial) {
		if (nv->num_bo == NOUVEAU_GEM_MAX_BUFFERS)
			return -1;
		buf->index_serial = nv->serial;
		buf->index = nv->num_bo++;
		nv->bo_buf[buf->index] = buf;
		nv->bo[buf->index] = (struct drm_nouveau_gem_pushbuf_bo){
			.handle = buf->handle,
			.read_domains = domain,
			.valid_domains = domain,
			.presumed = { .valid = 1, .domain = domain, .offset = buf->offset },
		};
	}
	b = &nv->bo[buf->index];
	if (write)
		b->write_domains = domain;
	return (int)buf->index;
}

/* The next push BO, idle and with room for `dwords`. */
static int acquire_push(cel_device *dev, size_t dwords, struct push_bo **out)
{
	struct nouveau_device *nv = dev->priv;
	struct push_bo *p = &nv->push[nv->next % NUM_PUSH];
	size_t bytes = dwords * 4;
	int err = wait_push(dev, p, -1);

	if (err)
		return err;
	if (!p->buf.handle || p->buf.map_size < bytes) {
		bo_free(dev, &p->buf);
		p->buf = (cel_buffer){
			.dev = dev,
			.size = CEL_ALIGN(CEL_MAX(bytes, (size_t)nv->push_size), (size_t)4096),
		};
		err = bo_new(dev, &p->buf, nv->push_domain, 0, 0);
		if (err)
			return err;
	}
	nv->next++;
	*out = p;
	return 0;
}

/*
 * The registers that keep an address after the packet that set it. Each chunk is
 * a submit of its own: the kernel may move every buffer in between, and it only
 * holds on to those that are listed. So a chunk begins by naming again whatever
 * the ones before it left in here.
 */
enum live {
	LIVE_COLOR,
	LIVE_ZETA,
	LIVE_TEX0,
	LIVE_TEX1,
	LIVE_ARRAY0,
	LIVE_2D_SOURCE = LIVE_ARRAY0 + CEL_NUM_ATTRS,
	LIVE_2D_DESTIN,
	NUM_LIVE,
};

struct live_regs {
	const struct cel_reloc *reloc[NUM_LIVE];	/* NULL: no address */
};

/* 6 NOPs, every register in a packet of its own, VERTEX_ARRAY_VALIDATE */
#define PROLOGUE_DWORDS	(6 * 2 + NUM_LIVE * 2 + 2)

/* What a method belongs to, or NUM_LIVE. */
static uint32_t live_slot(uint32_t subc, uint32_t mthd)
{
	if (subc == SUBCH_3D) {
		if (mthd >= NV10TCL_VERTEX_ARRAY_OFFSET(0) &&
		    mthd < NV10TCL_VERTEX_ARRAY_OFFSET(CEL_NUM_ATTRS) && !(mthd & 4))
			return LIVE_ARRAY0 + (mthd - NV10TCL_VERTEX_ARRAY_OFFSET(0)) / 8;
		if (mthd == NV10TCL_COLOR_OFFSET)
			return LIVE_COLOR;
		if (mthd == NV10TCL_ZETA_OFFSET)
			return LIVE_ZETA;
		if (mthd == NV10TCL_TX_OFFSET(0))
			return LIVE_TEX0;
		if (mthd == NV10TCL_TX_OFFSET(1))
			return LIVE_TEX1;
	} else if (subc == SUBCH_SURF2D) {
		if (mthd == NV10_SURF2D_OFFSET_SOURCE)
			return LIVE_2D_SOURCE;
		if (mthd == NV10_SURF2D_OFFSET_DESTIN)
			return LIVE_2D_DESTIN;
	}
	/* M2MF gets its addresses and the go-ahead in one packet. */
	return NUM_LIVE;
}

static uint32_t live_method(uint32_t slot)
{
	switch (slot) {
	case LIVE_COLOR:
		return NV06C_METHOD_INC(SUBCH_3D, NV10TCL_COLOR_OFFSET, 1);
	case LIVE_ZETA:
		return NV06C_METHOD_INC(SUBCH_3D, NV10TCL_ZETA_OFFSET, 1);
	case LIVE_TEX0:
	case LIVE_TEX1:
		return NV06C_METHOD_INC(SUBCH_3D, NV10TCL_TX_OFFSET(slot - LIVE_TEX0), 1);
	case LIVE_2D_SOURCE:
		return NV06C_METHOD_INC(SUBCH_SURF2D, NV10_SURF2D_OFFSET_SOURCE, 1);
	case LIVE_2D_DESTIN:
		return NV06C_METHOD_INC(SUBCH_SURF2D, NV10_SURF2D_OFFSET_DESTIN, 1);
	default:
		return NV06C_METHOD_INC(SUBCH_3D,
					NV10TCL_VERTEX_ARRAY_OFFSET(slot - LIVE_ARRAY0), 1);
	}
}

/* A position in a stream, between two packets. */
struct cursor {
	size_t dword, reloc;
	struct live_regs live;
};

/* Step over one packet. False if the stream ends inside it. */
static bool next_packet(const struct cel_stream *s, struct cursor *c)
{
	const uint32_t h = s->dw[c->dword];
	const size_t next = c->dword + 1 + NV06C_METHOD_COUNT(h);
	const uint32_t step = NV06C_METHOD_IS_NONINC(h) ? 0 : 4;

	if (next > s->n)
		return false;
	for (size_t i = c->dword + 1; i < next; i++) {
		const struct cel_reloc *r = NULL;
		uint32_t slot = live_slot(NV06C_METHOD_SUBC(h), NV06C_METHOD_ADDR(h) +
					  (uint32_t)(i - c->dword - 1) * step);

		if (c->reloc < s->num_reloc && s->reloc[c->reloc].dword == i)
			r = &s->reloc[c->reloc++];
		if (slot < NUM_LIVE)
			c->live.reloc[slot] = r;
	}
	c->dword = next;
	return true;
}

/*
 * Move *c to where the chunk that starts there has to end. Packets with addresses
 * never occur inside BEGIN/END, so neither do the splits.
 */
static int plan_chunk(const struct cel_stream *s, struct cursor *c)
{
	/* One buffer slot per relocation at worst, and one for the pushbuffer. */
	const size_t max = CEL_MIN(NOUVEAU_GEM_MAX_RELOCS, NOUVEAU_GEM_MAX_BUFFERS - 1) - NUM_LIVE;
	const size_t first = c->reloc;

	if (s->num_reloc - first <= max) {	/* all of it */
		c->dword = s->n;
		c->reloc = s->num_reloc;
		return 0;
	}
	while (c->dword < s->n) {
		struct cursor next = *c;

		if (!next_packet(s, &next))
			return -EINVAL;
		if (next.reloc - first > max)
			return next.dword == c->dword ? -E2BIG : 0;
		*c = next;
	}
	return 0;
}

static int add_reloc(struct nouveau_device *nv, uint32_t *map, uint32_t push_index,
		     uint32_t dword, const struct cel_reloc *r)
{
	int index = list_buffer(nv, r->buf, gem_domain(r->buf), r->write);

	if (index < 0 || nv->num_reloc == NOUVEAU_GEM_MAX_RELOCS)
		return -E2BIG;
	/* Baked state may hold an address from before the buffer moved. */
	map[dword] = r->buf->offset + r->delta;
	nv->reloc[nv->num_reloc++] = (struct drm_nouveau_gem_pushbuf_reloc){
		.reloc_bo_index = push_index,
		.reloc_bo_offset = dword * 4,
		.bo_index = (uint32_t)index,
		.flags = NOUVEAU_GEM_RELOC_LOW,
		.data = r->delta,
	};
	return 0;
}

/* Copy the packets from one cursor to the other, behind the live addresses. */
static int build_chunk(cel_device *dev, const struct cel_stream *s, const struct cursor *from,
		       const struct cursor *to, struct push_bo **out, size_t *dwords)
{
	struct nouveau_device *nv = dev->priv;
	const size_t len = to->dword - from->dword;
	struct push_bo *p;
	uint32_t push_index, at = 0;
	bool target = false, arrays = false;
	uint32_t *map;
	int err;

	if (!++nv->serial)
		nv->serial = 1;
	nv->num_bo = 0;
	nv->num_reloc = 0;

	err = acquire_push(dev, PROLOGUE_DWORDS + len + SUFFIX_DWORDS, &p);
	if (err)
		return err;
	push_index = (uint32_t)list_buffer(nv, &p->buf, nv->push_domain, false);
	map = p->buf.map;

	for (uint32_t i = 0; !err && i < NUM_LIVE; i++) {
		if (!from->live.reloc[i])
			continue;
		if (i <= LIVE_ZETA && !target) {	/* see begin_rt() in cmdbuf.c */
			target = true;
			for (int j = 0; j < 6; j++) {
				map[at++] = NV06C_METHOD_INC(SUBCH_3D, NV10TCL_NOP, 1);
				map[at++] = 0;
			}
		}
		arrays |= i >= LIVE_ARRAY0 && i < LIVE_2D_SOURCE;
		map[at++] = live_method(i);
		err = add_reloc(nv, map, push_index, at++, from->live.reloc[i]);
	}
	if (arrays) {
		map[at++] = NV06C_METHOD_INC(SUBCH_3D, NV10TCL_VERTEX_ARRAY_VALIDATE, 1);
		map[at++] = 0;
	}

	memcpy(&map[at], s->dw + from->dword, len * 4);
	for (size_t i = from->reloc; !err && i < to->reloc; i++)
		err = add_reloc(nv, map, push_index,
				at + (uint32_t)(s->reloc[i].dword - from->dword), &s->reloc[i]);
	at += (uint32_t)len;
	memset(&map[at], 0, SUFFIX_DWORDS * 4);
	*dwords = at + SUFFIX_DWORDS;
	*out = p;
	return err;
}

static int submit_chunk(cel_device *dev, struct push_bo *p, size_t dwords, uint32_t fence)
{
	struct nouveau_device *nv = dev->priv;
	struct drm_nouveau_gem_pushbuf_push push = { .length = dwords * 4 };
	/* suffix0 = 0 never matches, so the kernel writes the jump back. */
	struct drm_nouveau_gem_pushbuf req = {
		.channel = (uint32_t)nv->channel,
		.nr_buffers = nv->num_bo,
		.buffers = (uintptr_t)nv->bo,
		.nr_relocs = nv->num_reloc,
		.nr_push = 1,
		.relocs = (uintptr_t)nv->reloc,
		.push = (uintptr_t)&push,
	};
	int err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NOUVEAU_GEM_PUSHBUF, &req);

	if (err)
		return err;
	p->busy = true;
	p->fence = fence;
	for (uint32_t i = 0; i < nv->num_bo; i++)
		nv->bo_buf[i]->offset = (uint32_t)nv->bo[i].presumed.offset;
	return 0;
}

static int nouveau_submit(cel_device *dev, const struct cel_stream *s, uint32_t fence)
{
	struct cursor from = { 0 }, to = { 0 };

	/* A stream that cannot be split must not get half way. */
	do {
		int err = plan_chunk(s, &to);

		if (err)
			return err;
	} while (to.dword < s->n);

	to = from;
	do {
		struct push_bo *p = NULL;
		size_t dwords;
		int err = plan_chunk(s, &to);

		if (!err)
			err = build_chunk(dev, s, &from, &to, &p, &dwords);
		if (!err)
			err = submit_chunk(dev, p, dwords, to.dword == s->n ? fence : 0);
		if (err) {
			dev->unfenced |= from.dword > 0;
			return err;
		}
		from = to;
	} while (to.dword < s->n);
	return 0;
}

/* --------------------------------------------------------------- device */

static int get_param(cel_device *dev, uint64_t param, uint32_t *value)
{
	struct drm_nouveau_getparam req = { .param = param };
	int err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NOUVEAU_GETPARAM, &req);

	*value = (uint32_t)req.value;
	return err;
}

static void nouveau_close(cel_device *dev)
{
	struct nouveau_device *nv = dev->priv;

	for (int i = 0; i < NUM_PUSH; i++)
		bo_free(dev, &nv->push[i].buf);
	if (nv->have_channel) {
		struct drm_nouveau_channel_free req = { .channel = nv->channel };

		cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NOUVEAU_CHANNEL_FREE, &req);
	}
	cel_drm.close(dev->drm_fd);
	free(nv);
}

static int create_channel(cel_device *dev)
{
	static const struct {
		uint32_t handle;
		int class;
	} objects[] = {
		{ NV11_HANDLE_M2MF, 0x0039 },	 { NV11_HANDLE_ROP, 0x0043 },
		{ NV11_HANDLE_PATTERN, 0x0044 }, { NV11_HANDLE_GDI, 0x004a },
		{ NV11_HANDLE_SURF2D, 0x0062 },	 { NV11_HANDLE_BLIT, 0x009f },
		{ NV11_HANDLE_3D, 0x0096 },
	};
	struct nouveau_device *nv = dev->priv;
	struct drm_nouveau_channel_alloc req = {
		.fb_ctxdma_handle = NV11_HANDLE_DMA_VRAM,
		.tt_ctxdma_handle = NV11_HANDLE_DMA_AGP,
	};
	int err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NOUVEAU_CHANNEL_ALLOC, &req);

	if (err)
		return err;
	nv->channel = req.channel;
	nv->have_channel = true;
	nv->push_domain = req.pushbuf_domains & NOUVEAU_GEM_DOMAIN_GART ? NOUVEAU_GEM_DOMAIN_GART :
									 NOUVEAU_GEM_DOMAIN_VRAM;
	for (size_t i = 0; !err && i < CEL_ARRAY_SIZE(objects); i++) {
		struct grobj_alloc obj = {
			.channel = nv->channel,
			.handle = objects[i].handle,
			.class = objects[i].class,
		};

		err = cel_drm_ioctl(dev->drm_fd, IOCTL_GROBJ_ALLOC, &obj);
	}
	if (!err) {
		struct notifierobj_alloc ntfy = {
			.channel = (uint32_t)nv->channel,
			.handle = NV11_HANDLE_DMA_NOTIFY,
			.size = NOTIFY_SIZE,
		};

		err = cel_drm_ioctl(dev->drm_fd, IOCTL_NOTIFIEROBJ_ALLOC, &ntfy);
	}
	return err;
}

static int nouveau_open(cel_device *dev, const cel_device_desc *desc)
{
	struct nouveau_device *nv;
	int fd = cel_drm_open(desc, "nouveau");
	int err;

	if (fd < 0)
		return fd;
	nv = calloc(1, sizeof(*nv));
	if (!nv) {
		cel_drm.close(fd);
		return -ENOMEM;
	}
	dev->priv = nv;
	dev->drm_fd = fd;
	nv->push_size = CEL_MAX(desc->push_size ? desc->push_size / NUM_PUSH : 0, 128u << 10);

	err = get_param(dev, NOUVEAU_GETPARAM_CHIPSET_ID, &dev->info.chipset);
	/* Of the chips nouveau drives, only these two have class 0x0096. */
	if (!err && dev->info.chipset != 0x11 && dev->info.chipset != 0x15)
		err = -ENODEV;
	if (!err)
		err = get_param(dev, NOUVEAU_GETPARAM_FB_SIZE, &dev->info.vram_size);
	if (!err)
		err = get_param(dev, NOUVEAU_GETPARAM_AGP_SIZE, &dev->info.agp_size);
	if (!err)
		err = create_channel(dev);
	if (err) {
		nouveau_close(dev);
		return err;
	}
	dev->info.vram_split = dev->info.vram_size / 2;
	dev->needs_relocs = true;
	return 0;
}

const struct cel_backend_ops cel_backend_nouveau = {
	.id = CEL_BACKEND_NOUVEAU,
	.name = "nouveau",
	.open = nouveau_open,
	.close = nouveau_close,
	.buffer_init = nouveau_buffer_init,
	.buffer_fini = nouveau_buffer_fini,
	.submit = nouveau_submit,
	.wait = nouveau_wait,
};
