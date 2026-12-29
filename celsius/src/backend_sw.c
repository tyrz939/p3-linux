/* SPDX-License-Identifier: MIT */
/*
 * Software reference backend.
 *
 * Submits go through the same ring as on hardware: the encoded stream is
 * copied into simulated AGP memory, "PUT" is written, and the interpreter in
 * sw_gpu.c fetches and executes it from there.
 */
#include <stdlib.h>
#include <sys/mman.h>

#include "sw.h"

#define PAGE 4096u

/* An allocated range of a memory pool, sorted by address. */
struct range {
	struct range *next;
	uint32_t start, end;
};

struct heap {
	struct range *ranges;
	uint32_t start, end;
};

struct sw_device {
	struct sw_gpu gpu;
	struct cel_ring ring;
	uint32_t get;		/* byte offset in AGP memory */
	struct heap heap[3];	/* by cel_domain */
};

/* First fit. Returns ~0 if full. */
static uint32_t heap_alloc(struct heap *h, uint32_t size)
{
	struct range **link = &h->ranges, *r;
	uint32_t at = h->start;

	size = CEL_ALIGN(size, PAGE);
	for (; *link; link = &(*link)->next) {
		if ((*link)->start - at >= size)
			break;
		at = (*link)->end;
	}
	if (h->end - at < size)
		return ~0u;
	r = malloc(sizeof(*r));
	if (!r)
		return ~0u;
	*r = (struct range){ *link, at, at + size };
	*link = r;
	return at;
}

static void heap_free(struct heap *h, uint32_t start)
{
	for (struct range **link = &h->ranges; *link; link = &(*link)->next) {
		struct range *r = *link;

		if (r->start == start) {
			*link = r->next;
			free(r);
			return;
		}
	}
}

static uint32_t sw_ring_get(struct cel_ring *r)
{
	struct sw_device *sw = r->priv;

	return (sw->get - r->base) / 4;
}

static void sw_ring_kick(struct cel_ring *r, uint32_t put)
{
	struct sw_device *sw = r->priv;

	sw->get = sw_gpu_run(&sw->gpu, &sw->gpu.agp, sw->get, r->base + put * 4);
}

static int sw_ring_stall(struct cel_ring *r)
{
	(void)r;	/* execution is synchronous: only a dead GPU never catches up */
	return -EIO;
}

/* Lazily zeroed memory. */
static struct sw_mem map_memory(uint32_t size)
{
	void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	return (struct sw_mem){ p == MAP_FAILED ? NULL : p, size };
}

static void sw_close(cel_device *dev)
{
	struct sw_device *sw = dev->priv;

	for (int i = 0; i < 3; i++)
		while (sw->heap[i].ranges)
			heap_free(&sw->heap[i], sw->heap[i].ranges->start);
	if (sw->gpu.vram.p)
		munmap(sw->gpu.vram.p, sw->gpu.vram.size);
	if (sw->gpu.agp.p)
		munmap(sw->gpu.agp.p, sw->gpu.agp.size);
	sw_gpu_fini(&sw->gpu);
	free(sw);
}

static int sw_open(cel_device *dev, const cel_device_desc *desc)
{
	uint32_t vram = CEL_ALIGN(desc->sw_vram_size ? desc->sw_vram_size : 32u << 20, 2 * PAGE);
	uint32_t agp = CEL_ALIGN(desc->sw_agp_size ? desc->sw_agp_size : 32u << 20, PAGE);
	uint32_t push = CEL_ALIGN(desc->push_size ? CEL_MAX(desc->push_size, CEL_MIN_PUSH_SIZE) :
						    1u << 20, PAGE);
	struct sw_device *sw;

	if (vram > 0x10000000u || agp > 0x10000000u || push > agp)
		return -EINVAL;
	sw = aligned_alloc(32, CEL_ALIGN(sizeof(*sw), (size_t)32));
	if (!sw)
		return -ENOMEM;
	memset(sw, 0, sizeof(*sw));
	dev->priv = sw;
	sw_gpu_init(&sw->gpu, map_memory(vram), map_memory(agp));
	if (!sw->gpu.vram.p || !sw->gpu.agp.p) {
		sw_close(dev);
		return -ENOMEM;
	}
	sw->gpu.eye_w_from_mv0 = desc->sw_eye_w_from_mv0;

	dev->info.vram_size = vram;
	dev->info.vram_split = vram / 2;
	dev->info.agp_size = agp;
	/* Offset 0 stays free: a zero address in a stream is then a bug. */
	sw->heap[CEL_BUF_VRAM_LOW] = (struct heap){ .start = PAGE, .end = vram / 2 };
	sw->heap[CEL_BUF_VRAM_HIGH] = (struct heap){ .start = vram / 2, .end = vram };
	sw->heap[CEL_BUF_AGP] = (struct heap){ .start = PAGE, .end = agp };

	sw->get = heap_alloc(&sw->heap[CEL_BUF_AGP], push);
	if (sw->get == ~0u) {
		sw_close(dev);
		return -ENOMEM;
	}
	sw->ring = (struct cel_ring){
		.map = (uint32_t *)(sw->gpu.agp.p + sw->get),
		.base = sw->get,
		.size = push / 4,
		.priv = sw,
		.get = sw_ring_get,
		.kick = sw_ring_kick,
		.stall = sw_ring_stall,
	};
	return 0;
}

static int sw_buffer_init(cel_device *dev, cel_buffer *buf, const struct cel_buffer_hint *hint)
{
	struct sw_device *sw = dev->priv;
	const struct sw_mem *mem = buf->domain == CEL_BUF_AGP ? &sw->gpu.agp : &sw->gpu.vram;

	(void)hint;	/* tiling is invisible to addressing */
	buf->offset = heap_alloc(&sw->heap[buf->domain], (uint32_t)buf->size);
	if (buf->offset == ~0u)
		return -ENOSPC;
	buf->map = mem->p + buf->offset;
	return 0;
}

static void sw_buffer_fini(cel_device *dev, cel_buffer *buf)
{
	struct sw_device *sw = dev->priv;

	heap_free(&sw->heap[buf->domain], buf->offset);
}

static int sw_check(cel_device *dev)
{
	struct sw_device *sw = dev->priv;

	if (!sw->gpu.fault[0])
		return 0;
	return cel_set_error(dev, -EIO, "sw: %s", sw->gpu.fault);
}

static int sw_submit(cel_device *dev, const struct cel_stream *s, uint32_t fence)
{
	struct sw_device *sw = dev->priv;
	uint64_t pixels = sw->gpu.raster.pixels, fragments = sw->gpu.raster.fragments;
	int err = cel_ring_submit(&sw->ring, s->dw, s->n, fence);

	dev->unfenced |= sw->ring.broken;
	dev->stats.pixels += sw->gpu.raster.pixels - pixels;
	dev->stats.fragments += sw->gpu.raster.fragments - fragments;
	return sw->gpu.fault[0] ? sw_check(dev) : err;
}

static int sw_wait(cel_device *dev, uint32_t fence, int64_t timeout_ns)
{
	struct sw_device *sw = dev->priv;

	(void)timeout_ns;
	if ((int32_t)(sw->gpu.reference - fence) >= 0)
		return 0;
	return sw_check(dev) ? -EIO : -ETIME;
}

const struct cel_backend_ops cel_backend_sw = {
	.id = CEL_BACKEND_SW,
	.name = "sw",
	.open = sw_open,
	.close = sw_close,
	.buffer_init = sw_buffer_init,
	.buffer_fini = sw_buffer_fini,
	.submit = sw_submit,
	.wait = sw_wait,
};
