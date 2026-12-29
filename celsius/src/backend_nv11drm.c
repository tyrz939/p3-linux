/* SPDX-License-Identifier: MIT */
/*
 * nv11drm.ko backend: the ring lives in AGP memory and is submitted by writing
 * DMA_PUT through the mapped USERD page, with no system call on the way.
 *
 * Buffers never move and the DMA object handles are fixed, so streams, baked
 * state included, go to the GPU exactly as recorded.
 */
#include <stdlib.h>

#include "internal.h"

/* The ABI is the same for 32 and 64 bits, and for good. */
#define ABI_SIZE(type, bytes)	_Static_assert(sizeof(struct type) == (bytes), #type)
#define ABI_FIELD(type, field, at) \
	_Static_assert(offsetof(struct type, field) == (at), #type "." #field)

ABI_SIZE(drm_nv11_get_param, 16);
ABI_FIELD(drm_nv11_get_param, param, 0);
ABI_FIELD(drm_nv11_get_param, value, 8);
ABI_SIZE(drm_nv11_gem_new, 40);
ABI_FIELD(drm_nv11_gem_new, size, 0);
ABI_FIELD(drm_nv11_gem_new, domain, 8);
ABI_FIELD(drm_nv11_gem_new, flags, 12);
ABI_FIELD(drm_nv11_gem_new, tile_pitch, 16);
ABI_FIELD(drm_nv11_gem_new, handle, 20);
ABI_FIELD(drm_nv11_gem_new, gpu_offset, 24);
ABI_FIELD(drm_nv11_gem_new, map_offset, 32);
ABI_SIZE(drm_nv11_channel_new, 32);
ABI_FIELD(drm_nv11_channel_new, push_handle, 0);
ABI_FIELD(drm_nv11_channel_new, flags, 4);
ABI_FIELD(drm_nv11_channel_new, chid, 8);
ABI_FIELD(drm_nv11_channel_new, userd_size, 12);
ABI_FIELD(drm_nv11_channel_new, userd_offset, 16);
ABI_FIELD(drm_nv11_channel_new, push_offset, 24);
ABI_SIZE(drm_nv11_wait_fence, 24);
ABI_FIELD(drm_nv11_wait_fence, chid, 0);
ABI_FIELD(drm_nv11_wait_fence, fence, 4);
ABI_FIELD(drm_nv11_wait_fence, timeout_ns, 8);
ABI_FIELD(drm_nv11_wait_fence, reference, 16);
ABI_SIZE(drm_nv11_channel_free, 8);
ABI_FIELD(drm_nv11_channel_free, chid, 0);

#define STALL_POLLS	256			/* busy polls before sleeping */
#define STALL_SLEEP_NS	1000000			/* sleep between later polls */
#define STALL_LIMIT	5000			/* sleeps without progress: GPU hung */

struct nv11_device {
	struct cel_ring ring;
	uint32_t push_handle;
	size_t push_bytes;
	volatile uint32_t *userd;
	size_t userd_size;
	bool have_channel;
	uint32_t chid;
	uint32_t last_get, stalls;	/* progress check; last_get is inside the ring */
};

static inline void write_barrier(void)
{
#if defined(__i386__) || defined(__x86_64__)
	__builtin_ia32_sfence();	/* drain write-combining buffers */
#else
	__sync_synchronize();
#endif
}

static inline void cpu_relax(void)
{
#if defined(__i386__) || defined(__x86_64__)
	__builtin_ia32_pause();		/* "rep nop", harmless on a Pentium III */
#endif
}

static int wait_fence(cel_device *dev, uint32_t fence, int64_t timeout_ns)
{
	struct nv11_device *nv = dev->priv;
	struct drm_nv11_wait_fence req = {
		.chid = nv->chid, .fence = fence, .timeout_ns = timeout_ns,
	};

	return cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NV11_WAIT_FENCE, &req);
}

/* ----------------------------------------------------------------- ring */

static uint32_t nv11_ring_get(struct cel_ring *r)
{
	cel_device *dev = r->priv;
	struct nv11_device *nv = dev->priv;

	uint32_t offset = nv->userd[NV11_USERD_DMA_GET / 4] - r->base;

	return offset & 3 ? UINT32_MAX : offset / 4;
}

static void nv11_ring_kick(struct cel_ring *r, uint32_t put)
{
	cel_device *dev = r->priv;
	struct nv11_device *nv = dev->priv;

	write_barrier();
	nv->userd[NV11_USERD_DMA_PUT / 4] = r->base + put * 4;
}

static int nv11_ring_stall(struct cel_ring *r)
{
	cel_device *dev = r->priv;
	struct nv11_device *nv = dev->priv;
	uint32_t get = r->get(r);
	int err;

	/* A GPU that runs wild outside the ring moves, too, but gets nowhere. */
	if (get < r->size && get != nv->last_get) {
		nv->last_get = get;
		nv->stalls = 0;
	}
	if (nv->stalls++ < STALL_POLLS) {
		cpu_relax();
		return 0;
	}
	if (nv->stalls > STALL_POLLS + STALL_LIMIT)
		return cel_set_error(dev, -EIO, get < r->size ? "the GPU is stuck" :
				     "the GPU fetches from outside the pushbuffer");
	/*
	 * The fence after the last issued one cannot signal before we are done
	 * here, so this is a sleep that also notices a dead channel.
	 */
	err = wait_fence(dev, dev->fence + 1, STALL_SLEEP_NS);
	return err == -ETIME ? 0 : err;
}

/* -------------------------------------------------------------- buffers */

static int gem_new(cel_device *dev, struct drm_nv11_gem_new *req, void **map)
{
	int err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NV11_GEM_NEW, req);
	void *p;

	if (err)
		return err;
	p = cel_drm.mmap(dev->drm_fd, (size_t)req->size, req->map_offset);
	if (p == CEL_MAP_FAILED) {
		struct drm_gem_close c = { .handle = req->handle };

		err = -errno;
		cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_GEM_CLOSE, &c);
		return err;
	}
	*map = p;
	return 0;
}

static void gem_free(cel_device *dev, uint32_t handle, void *map, size_t size)
{
	struct drm_gem_close c = { .handle = handle };

	cel_drm.munmap(map, size);
	cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_GEM_CLOSE, &c);
}

static int nv11_buffer_init(cel_device *dev, cel_buffer *buf, const struct cel_buffer_hint *hint)
{
	static const uint32_t domain[] = {
		[CEL_BUF_VRAM_LOW] = NV11_DOMAIN_VRAM_LOW,
		[CEL_BUF_VRAM_HIGH] = NV11_DOMAIN_VRAM_HIGH,
		[CEL_BUF_AGP] = NV11_DOMAIN_AGP,
	};
	struct drm_nv11_gem_new req = { .size = buf->size, .domain = domain[buf->domain] };
	int err;

	if (hint->tile_pitch && buf->domain != CEL_BUF_AGP) {
		req.flags = NV11_FLAG_TILED;
		req.tile_pitch = hint->tile_pitch;
	}
	err = gem_new(dev, &req, &buf->map);
	if (err)
		return err;
	buf->map_size = (size_t)req.size;
	buf->handle = req.handle;
	buf->offset = (uint32_t)req.gpu_offset;
	return 0;
}

static void nv11_buffer_fini(cel_device *dev, cel_buffer *buf)
{
	/* The kernel does not know which buffers queued commands still use. */
	cel_wait_idle(dev);
	gem_free(dev, buf->handle, buf->map, buf->map_size);
}

/* --------------------------------------------------------------- device */

static int get_param(cel_device *dev, uint32_t param, uint32_t *value)
{
	struct drm_nv11_get_param req = { .param = param };
	int err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NV11_GET_PARAM, &req);

	*value = (uint32_t)req.value;
	return err;
}

static void nv11_close(cel_device *dev)
{
	struct nv11_device *nv = dev->priv;

	if (nv->have_channel) {
		struct drm_nv11_channel_free req = { .chid = nv->chid };

		cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NV11_CHANNEL_FREE, &req);
	}
	if (nv->userd)
		cel_drm.munmap((void *)nv->userd, nv->userd_size);
	if (nv->ring.map)
		gem_free(dev, nv->push_handle, nv->ring.map, nv->push_bytes);
	cel_drm.close(dev->drm_fd);
	free(nv);
}

static int create_channel(cel_device *dev, uint32_t push_size)
{
	struct nv11_device *nv = dev->priv;
	struct drm_nv11_gem_new bo = { .size = push_size, .domain = NV11_DOMAIN_AGP };
	struct drm_nv11_channel_new ch = { 0 };
	void *map = NULL;
	int err = gem_new(dev, &bo, &map);

	if (err)
		return err;
	nv->push_handle = bo.handle;
	nv->push_bytes = (size_t)bo.size;
	nv->ring = (struct cel_ring){
		.map = map,
		.size = (uint32_t)(bo.size / 4),
		.priv = dev,
		.get = nv11_ring_get,
		.kick = nv11_ring_kick,
		.stall = nv11_ring_stall,
	};

	ch.push_handle = bo.handle;
	err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_NV11_CHANNEL_NEW, &ch);
	if (err)
		return err;
	nv->have_channel = true;
	nv->chid = ch.chid;
	nv->ring.base = (uint32_t)ch.push_offset;

	map = cel_drm.mmap(dev->drm_fd, ch.userd_size, ch.userd_offset);
	if (map == CEL_MAP_FAILED)
		return -errno;
	nv->userd = map;
	nv->userd_size = ch.userd_size;
	return 0;
}

static int nv11_open(cel_device *dev, const cel_device_desc *desc)
{
	struct nv11_device *nv;
	int fd = cel_drm_open(desc, NV11_DRM_NAME);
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

	err = get_param(dev, NV11_PARAM_CHIPSET, &dev->info.chipset);
	if (!err)
		err = get_param(dev, NV11_PARAM_VRAM_SIZE, &dev->info.vram_size);
	if (!err)
		err = get_param(dev, NV11_PARAM_VRAM_SPLIT, &dev->info.vram_split);
	if (!err)
		err = get_param(dev, NV11_PARAM_AGP_SIZE, &dev->info.agp_size);
	if (!err)
		err = create_channel(dev, desc->push_size ?
				     CEL_MAX(desc->push_size, CEL_MIN_PUSH_SIZE) : 1u << 20);
	if (err)
		nv11_close(dev);
	return err;
}

static int nv11_submit(cel_device *dev, const struct cel_stream *s, uint32_t fence)
{
	struct nv11_device *nv = dev->priv;
	int err;

	nv->stalls = 0;
	err = cel_ring_submit(&nv->ring, s->dw, s->n, fence);
	dev->unfenced |= nv->ring.broken;
	return err;
}

static int nv11_wait(cel_device *dev, uint32_t fence, int64_t timeout_ns)
{
	struct nv11_device *nv = dev->priv;

	if ((int32_t)(nv->userd[NV11_USERD_REFERENCE / 4] - fence) >= 0)
		return 0;
	return wait_fence(dev, fence, timeout_ns);
}

const struct cel_backend_ops cel_backend_nv11drm = {
	.id = CEL_BACKEND_NV11DRM,
	.name = "nv11drm",
	.open = nv11_open,
	.close = nv11_close,
	.buffer_init = nv11_buffer_init,
	.buffer_fini = nv11_buffer_fini,
	.submit = nv11_submit,
	.wait = nv11_wait,
};
