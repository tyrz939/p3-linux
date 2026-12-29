/* SPDX-License-Identifier: MIT */
#include "fake_drm.h"

#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <drm/nouveau_drm.h>
#include <stdarg.h>
#include <stdlib.h>

#include "sw.h"

#define FAKE_FD		1000
#define VRAM_SIZE	(32u << 20)
#define AGP_SIZE	(16u << 20)
#define USERD_COOKIE	0x40000000ull
#define KERNEL_RING	0x1000u		/* where nouveau's own ring would be */
#define MAX_BO		256
#define CRTC_ID		31u		/* the second of two */
#define ENCODER_ID	33u
#define CONNECTOR_ID	35u		/* the second one, too */

struct bo {
	bool used;
	uint32_t domain;	/* of the driver in question */
	uint32_t size, offset;
	bool high;
	uint8_t *mem;		/* nouveau: contents between submits */
	uint32_t busy;		/* polls until idle */
	uint32_t tile_pitch;
};

struct fb {
	uint32_t bo;		/* handle, 0 = unused */
	uint32_t width, height, pitch, format;
};

static struct {
	enum fake_driver driver;
	struct sw_gpu gpu;
	struct bo bo[MAX_BO];	/* handle = index + 1 */
	uint32_t top[3];
	uint32_t maps;
	bool open, channel, dead, notifier;
	uint32_t wild;		/* looks at a GPU that left the ring, plus one */
	uint32_t userd[NV11_USERD_SIZE / 4];
	uint32_t objects;
	struct fake_drm_stats stats;
	struct fb fb[4];	/* id = index + 50 */
	uint32_t shown;		/* fb id */
	uint32_t events;	/* flips to report */
	bool event_late;	/* the next read is interrupted */
	uint64_t cookie;	/* of the last flip */
	enum fake_flip flip;
	unsigned long fail;	/* ioctl */
	struct fake_drm_screen screen;
	char error[160];
} k;

static struct cel_drm_sys saved;

static int refuse(int err)
{
	errno = err;
	return -1;
}

/* The backend did something the real driver would reject or crash on. */
static int CEL_PRINTF(1, 2) violation(const char *fmt, ...)
{
	va_list ap;

	if (!k.error[0]) {
		va_start(ap, fmt);
		vsnprintf(k.error, sizeof(k.error), fmt, ap);
		va_end(ap);
	}
	return refuse(EINVAL);
}

static struct bo *find_bo(uint32_t handle)
{
	return handle && handle <= MAX_BO && k.bo[handle - 1].used ? &k.bo[handle - 1] : NULL;
}

static uint32_t new_handle(void)
{
	for (uint32_t i = 0; i < MAX_BO; i++)
		if (!k.bo[i].used) {
			k.bo[i] = (struct bo){ .used = true };
			return i + 1;
		}
	return 0;
}

/* ------------------------------------------------------------- nv11drm */

static bool valid_tile_pitch(uint32_t pitch)
{
	uint32_t odd = pitch / 256;

	if (!pitch || pitch % 256 || pitch > 0xe000)
		return false;
	while (!(odd & 1))
		odd >>= 1;
	return odd <= 7;
}

static int nv11_gem_new(struct drm_nv11_gem_new *r)
{
	static const uint32_t start[3] = { 0, VRAM_SIZE / 2, 0 };
	static const uint32_t end[3] = { VRAM_SIZE / 2, VRAM_SIZE - (1u << 20), AGP_SIZE };
	uint32_t handle;
	struct bo *b;

	if (!r->size || r->domain > 2 || r->flags & ~NV11_FLAG_TILED ||
	    (r->flags ? r->domain == NV11_DOMAIN_AGP || !valid_tile_pitch(r->tile_pitch) :
			r->tile_pitch != 0))
		return violation("bad GEM_NEW: domain %u flags %#x pitch %u", r->domain, r->flags,
				 r->tile_pitch);
	r->size = CEL_ALIGN(r->size, (uint64_t)4096);
	if (k.top[r->domain] < start[r->domain] + 0x3000)
		k.top[r->domain] = start[r->domain] + 0x3000;	/* never at offset 0 */
	if (r->size > end[r->domain] - k.top[r->domain])
		return refuse(ENOSPC);
	handle = new_handle();
	if (!handle)
		return refuse(ENOMEM);
	b = &k.bo[handle - 1];
	b->domain = r->domain;
	b->size = (uint32_t)r->size;
	b->offset = k.top[r->domain];
	b->tile_pitch = r->tile_pitch;
	k.top[r->domain] += b->size;
	r->handle = handle;
	r->gpu_offset = b->offset;
	r->map_offset = (uint64_t)handle << 12;
	return 0;
}

/* What follows the packet or jump at pos. */
static uint32_t next_position(uint32_t pos)
{
	uint32_t h;

	if (pos & 3 || pos > AGP_SIZE - 4)
		return pos + 4;		/* sw_gpu_run() will complain */
	memcpy(&h, k.gpu.agp.p + pos, 4);
	return NV06C_IS_JUMP(h) ? NV06C_JUMP_OFFSET(h) : pos + 4 + NV06C_METHOD_COUNT(h) * 4;
}

/* Do commands the GPU has not got to yet draw to the surface at this offset? */
static bool will_draw_to(uint32_t offset)
{
	const uint32_t put = k.userd[NV11_USERD_DMA_PUT / 4];
	uint32_t color = k.gpu.reg[NV10TCL_COLOR_OFFSET / 4];
	uint32_t dst = k.gpu.surf2d[NV10_SURF2D_OFFSET_DESTIN / 4];

	for (uint32_t pos = k.userd[NV11_USERD_DMA_GET / 4]; pos != put; pos = next_position(pos)) {
		uint32_t h, mthd, subc;

		memcpy(&h, k.gpu.agp.p + pos, 4);
		if (NV06C_IS_JUMP(h))
			continue;
		mthd = NV06C_METHOD_ADDR(h);
		subc = NV06C_METHOD_SUBC(h);
		for (uint32_t i = 1; i <= NV06C_METHOD_COUNT(h); i++) {
			uint32_t v;

			memcpy(&v, k.gpu.agp.p + pos + i * 4, 4);
			if (subc == SUBCH_3D && mthd == NV10TCL_COLOR_OFFSET)
				color = v;
			else if (subc == SUBCH_SURF2D && mthd == NV10_SURF2D_OFFSET_DESTIN)
				dst = v;
			else if ((subc == SUBCH_3D && v && color == offset &&
				  (mthd == NV10TCL_VERTEX_BEGIN_END ||
				   mthd == NV10TCL_VERTEX_BUFFER_BEGIN_END)) ||
				 (dst == offset && ((subc == SUBCH_GDI && mthd == NV04_GDI_RECT_SIZE(0)) ||
						    (subc == SUBCH_BLIT && mthd == NV15_BLIT_SIZE))))
				return true;
			if (!NV06C_METHOD_IS_NONINC(h))
				mthd += 4;
		}
	}
	return false;
}

/* The GPU only makes progress here, and never more than asked for. */
static int nv11_wait_fence(struct drm_nv11_wait_fence *r)
{
	uint32_t get = k.userd[NV11_USERD_DMA_GET / 4], put = k.userd[NV11_USERD_DMA_PUT / 4];

	if (!k.channel || r->chid != 7 || r->pad)
		return violation("WAIT_FENCE on channel %u", r->chid);
	if (k.wild) {
		k.userd[NV11_USERD_DMA_GET / 4] = AGP_SIZE + 4 * k.wild++;
		if (k.wild == 100000)
			violation("still waiting for a GPU that left the ring");
		return refuse(r->timeout_ns < 0 || k.wild >= 100000 ? EIO : ETIME);
	}
	while (!k.dead && get != put && (int32_t)(k.gpu.reference - r->fence) < 0) {
		uint32_t end = sw_gpu_run(&k.gpu, &k.gpu.agp, get, next_position(get));

		k.stats.jumps_back += end < get;
		k.userd[NV11_USERD_DMA_GET / 4] = get = end;
		k.userd[NV11_USERD_REFERENCE / 4] = k.gpu.reference;
		if (k.gpu.fault[0]) {
			violation("GPU fault: %s", k.gpu.fault);
			k.dead = true;
		}
	}
	r->reference = k.gpu.reference;
	if ((int32_t)(r->reference - r->fence) >= 0)
		return 0;
	if (k.dead)
		return refuse(EIO);
	return r->timeout_ns < 0 ? violation("waiting forever for fence %u", r->fence) :
				   refuse(ETIME);
}

static struct fb *find_fb(uint32_t id)
{
	return id >= 50 && id < 50 + CEL_ARRAY_SIZE(k.fb) && k.fb[id - 50].bo ? &k.fb[id - 50] : NULL;
}

/* Fill a caller's array the way the kernel does: all of it or nothing. */
static void put_ids(uint64_t ptr, uint32_t *count, const void *src, uint32_t n, size_t size)
{
	if (*count >= n)
		memcpy((void *)(uintptr_t)ptr, src, n * size);
	*count = n;
}

static const struct drm_mode_modeinfo modes[] = {
	{ .clock = 31500, .hdisplay = 640, .htotal = 840, .vdisplay = 480, .vtotal = 500,
	  .vrefresh = 75, .name = "640x480" },
	{ .clock = 25175, .hdisplay = 640, .htotal = 800, .vdisplay = 480, .vtotal = 525,
	  .vrefresh = 60, .name = "640x480" },
	{ .clock = 65000, .hdisplay = 1024, .htotal = 1344, .vdisplay = 768, .vtotal = 806,
	  .vrefresh = 60, .name = "1024x768" },
	{ .clock = 44900, .hdisplay = 1024, .htotal = 1264, .vdisplay = 768, .vtotal = 817,
	  .vrefresh = 87, .flags = DRM_MODE_FLAG_INTERLACE, .name = "1024x768i" },
};

static int nv11_addfb2(struct drm_mode_fb_cmd2 *r)
{
	uint32_t cpp = r->pixel_format == DRM_FORMAT_RGB565 ? 2 : 4;
	struct bo *b = find_bo(r->handles[0]);

	if (!b || b->domain != NV11_DOMAIN_VRAM_LOW ||
	    (r->pixel_format != DRM_FORMAT_RGB565 && r->pixel_format != DRM_FORMAT_XRGB8888 &&
	     r->pixel_format != DRM_FORMAT_ARGB8888) || r->pitches[0] < r->width * cpp ||
	    (b->tile_pitch && r->pitches[0] != b->tile_pitch) ||
	    (uint64_t)r->pitches[0] * r->height > b->size || r->flags || r->offsets[0])
		return violation("bad ADDFB2 %ux%u pitch %u", r->width, r->height, r->pitches[0]);
	for (uint32_t i = 0; i < CEL_ARRAY_SIZE(k.fb); i++)
		if (!k.fb[i].bo) {
			k.fb[i] = (struct fb){ r->handles[0], r->width, r->height, r->pitches[0],
					       r->pixel_format };
			r->fb_id = 50 + i;
			return 0;
		}
	return refuse(ENOMEM);
}

static int nv11_show(uint32_t id, const struct drm_mode_modeinfo *m)
{
	const struct fb *f = find_fb(id);

	if (!f)
		return violation("scanout of unknown framebuffer %u", id);
	if (m)
		k.screen.refresh_hz = m->clock * 1000 / m->htotal / m->vtotal;
	k.screen.width = f->width;
	k.screen.height = f->height;
	k.screen.pitch = f->pitch;
	k.screen.format = f->format;
	k.screen.pixels = k.gpu.vram.p + find_bo(f->bo)->offset;
	if (will_draw_to(find_bo(f->bo)->offset) && !k.dead)
		return violation("showing a buffer the GPU still draws to");
	k.shown = id;
	return 0;
}

/* Modesetting; 1 if the request is something else. */
static int nv11_kms_ioctl(unsigned long request, void *arg)
{
	static const uint32_t crtcs[] = { CRTC_ID - 1, CRTC_ID };
	static const uint32_t connectors[] = { CONNECTOR_ID - 1, CONNECTOR_ID };
	static const uint32_t encoder = ENCODER_ID;

	switch (request) {
	case DRM_IOCTL_MODE_GETRESOURCES: {
		struct drm_mode_card_res *r = arg;

		put_ids(r->crtc_id_ptr, &r->count_crtcs, crtcs, 2, 4);
		put_ids(r->connector_id_ptr, &r->count_connectors, connectors, 2, 4);
		put_ids(r->encoder_id_ptr, &r->count_encoders, &encoder, 1, 4);
		return 0;
	}
	case DRM_IOCTL_MODE_GETCONNECTOR: {
		struct drm_mode_get_connector *r = arg;

		if (r->connector_id == CONNECTOR_ID - 1) {	/* nothing plugged in */
			r->connection = 2;
			r->count_modes = r->count_encoders = r->count_props = 0;
			return 0;
		}
		if (r->connector_id != CONNECTOR_ID)
			return violation("GETCONNECTOR %u", r->connector_id);
		r->connection = 3;
		r->count_props = 0;
		put_ids(r->modes_ptr, &r->count_modes, modes, CEL_ARRAY_SIZE(modes), sizeof(modes[0]));
		put_ids(r->encoders_ptr, &r->count_encoders, &encoder, 1, 4);
		return 0;
	}
	case DRM_IOCTL_MODE_GETENCODER: {
		struct drm_mode_get_encoder *r = arg;

		if (r->encoder_id != ENCODER_ID)
			return violation("GETENCODER %u", r->encoder_id);
		r->possible_crtcs = 2;
		return 0;
	}
	case DRM_IOCTL_MODE_GETCRTC: {
		struct drm_mode_crtc *r = arg;

		if (r->crtc_id != CRTC_ID)
			return violation("GETCRTC %u", r->crtc_id);
		r->fb_id = k.shown;
		r->mode_valid = !!k.shown;
		return 0;
	}
	case DRM_IOCTL_MODE_ADDFB2:
		return nv11_addfb2(arg);
	case DRM_IOCTL_MODE_RMFB: {
		uint32_t id = *(uint32_t *)arg;
		struct fb *f = find_fb(id);

		if (!f || id == k.shown)
			return violation("RMFB %u, which is %s", id, f ? "on screen" : "unknown");
		*f = (struct fb){ 0 };
		return 0;
	}
	case DRM_IOCTL_MODE_SETCRTC: {
		struct drm_mode_crtc *r = arg;

		if (r->crtc_id != CRTC_ID)
			return violation("SETCRTC on %u", r->crtc_id);
		k.screen.mode_sets++;
		if (!r->mode_valid) {
			if (r->count_connectors || r->fb_id)
				return violation("SETCRTC: off, but with a framebuffer");
			k.shown = 0;
			k.screen.pixels = NULL;
			return 0;
		}
		if (r->count_connectors != 1 ||
		    *(uint32_t *)(uintptr_t)r->set_connectors_ptr != CONNECTOR_ID)
			return violation("SETCRTC with other connectors");
		return nv11_show(r->fb_id, &r->mode);
	}
	case DRM_IOCTL_MODE_PAGE_FLIP: {
		struct drm_mode_crtc_page_flip *r = arg;

		if (r->crtc_id != CRTC_ID || !k.shown || r->reserved ||
		    !(r->flags & DRM_MODE_PAGE_FLIP_EVENT))
			return violation("bad PAGE_FLIP");
		if (k.events)
			return refuse(EBUSY);
		if (r->fb_id == k.shown)
			return violation("flip to the buffer on screen");
		if (!r->user_data || r->user_data == k.cookie)
			return violation("flip cookie %llu used twice", (unsigned long long)r->user_data);
		k.screen.busy_flips +=
			k.userd[NV11_USERD_DMA_GET / 4] != k.userd[NV11_USERD_DMA_PUT / 4];
		k.cookie = r->user_data;
		k.events = 1;
		k.event_late = true;
		if (r->flags & DRM_MODE_PAGE_FLIP_ASYNC)
			k.screen.async_flips++;
		else
			k.screen.sync_flips++;
		return nv11_show(r->fb_id, NULL);
	}
	default:
		return 1;
	}
}

static int nv11_ioctl(unsigned long request, void *arg)
{
	int ret = nv11_kms_ioctl(request, arg);

	if (ret <= 0)
		return ret;
	switch (request) {
	case DRM_IOCTL_NV11_GET_PARAM: {
		static const uint32_t value[] = { 0x11, VRAM_SIZE, 0, 128, AGP_SIZE, 0x96,
						  VRAM_SIZE / 2 };
		struct drm_nv11_get_param *r = arg;

		if (r->param >= CEL_ARRAY_SIZE(value) || r->pad)
			return refuse(EINVAL);
		r->value = value[r->param];
		return 0;
	}
	case DRM_IOCTL_NV11_GEM_NEW:
		return nv11_gem_new(arg);
	case DRM_IOCTL_NV11_CHANNEL_NEW: {
		struct drm_nv11_channel_new *r = arg;
		struct bo *b = find_bo(r->push_handle);

		if (k.channel)
			return refuse(EBUSY);
		if (!b || b->domain != NV11_DOMAIN_AGP || r->flags)
			return violation("bad CHANNEL_NEW");
		k.channel = true;
		k.userd[NV11_USERD_DMA_GET / 4] = k.userd[NV11_USERD_DMA_PUT / 4] = b->offset;
		r->chid = 7;
		r->userd_size = NV11_USERD_SIZE;
		r->userd_offset = USERD_COOKIE;
		r->push_offset = b->offset;
		return 0;
	}
	case DRM_IOCTL_NV11_WAIT_FENCE:
		return nv11_wait_fence(arg);
	case DRM_IOCTL_NV11_CHANNEL_FREE:
		if (!k.channel)
			return violation("CHANNEL_FREE without a channel");
		k.channel = false;
		return 0;
	default:
		return violation("unknown nv11drm ioctl %#lx", request);
	}
}

/* ------------------------------------------------------------- nouveau */

static int nouveau_gem_new(struct drm_nouveau_gem_new *r)
{
	uint32_t domain = r->info.domain & (NOUVEAU_GEM_DOMAIN_VRAM | NOUVEAU_GEM_DOMAIN_GART);
	uint32_t handle = new_handle();
	struct bo *b;

	if (!handle)
		return refuse(ENOMEM);
	if (!r->info.size || (domain != NOUVEAU_GEM_DOMAIN_VRAM && domain != NOUVEAU_GEM_DOMAIN_GART))
		return violation("bad GEM_NEW: domain %#x", r->info.domain);
	b = &k.bo[handle - 1];
	b->domain = domain;
	b->size = (uint32_t)CEL_ALIGN(r->info.size, (uint64_t)4096);
	b->high = r->info.tile_flags & NOUVEAU_GEM_TILE_ZETA;
	b->mem = calloc(1, b->size);
	/* Where it is now, which will not be where it is used. */
	b->offset = domain == NOUVEAU_GEM_DOMAIN_VRAM && b->high ? VRAM_SIZE / 2 : 0x1000;
	r->info.handle = handle;
	r->info.size = b->size;
	r->info.offset = b->offset;
	r->info.map_handle = (uint64_t)handle << 12;
	return 0;
}

/*
 * Buffers live outside GPU memory between submits and come back at a different
 * address every time: the worst eviction behaviour a client could ever meet.
 */
static int nouveau_pushbuf(struct drm_nouveau_gem_pushbuf *r)
{
	struct drm_nouveau_gem_pushbuf_bo *bo = (void *)(uintptr_t)r->buffers;
	struct drm_nouveau_gem_pushbuf_reloc *reloc = (void *)(uintptr_t)r->relocs;
	struct drm_nouveau_gem_pushbuf_push *push = (void *)(uintptr_t)r->push;
	uint32_t shift = 0x2000 + k.stats.submits % 5 * 0x3000;
	uint32_t low = shift, high = VRAM_SIZE / 2 + shift, gart = 0x4000 + shift, get;
	struct bo *p;

	if (!k.channel || r->channel != 3 || r->nr_push != 1)
		return violation("bad PUSHBUF channel or push count");
	if (r->nr_buffers > NOUVEAU_GEM_MAX_BUFFERS || r->nr_relocs > NOUVEAU_GEM_MAX_RELOCS)
		return violation("PUSHBUF lists are too long");
	k.stats.submits++;
	memset(k.gpu.vram.p, 0xee, k.gpu.vram.size);
	memset(k.gpu.agp.p, 0xee, k.gpu.agp.size);

	for (uint32_t i = 0; i < r->nr_buffers; i++) {
		struct bo *b = find_bo(bo[i].handle);
		uint32_t *top;

		if (!b)
			return violation("PUSHBUF lists an unknown buffer");
		if (bo[i].valid_domains != b->domain ||
		    (bo[i].read_domains | bo[i].write_domains) != b->domain)
			return violation("PUSHBUF asks for the wrong domain");
		for (uint32_t j = 0; j < i; j++)
			if (bo[j].handle == bo[i].handle)
				return violation("PUSHBUF lists a buffer twice");
		top = b->domain == NOUVEAU_GEM_DOMAIN_GART ? &gart : b->high ? &high : &low;
		b->offset = *top;
		*top += b->size + 0x1000;
		if (low > VRAM_SIZE / 2 || high > VRAM_SIZE || gart > AGP_SIZE)
			return refuse(ENOMEM);
		if (bo[i].presumed.offset != b->offset || bo[i].presumed.domain != b->domain) {
			bo[i].presumed.valid = 0;
			bo[i].presumed.offset = b->offset;
			bo[i].presumed.domain = b->domain;
		}
	}
	for (uint32_t i = 0; i < r->nr_relocs; i++) {
		struct bo *b;
		uint32_t v;

		if (reloc[i].bo_index >= r->nr_buffers || reloc[i].reloc_bo_index >= r->nr_buffers ||
		    reloc[i].flags != NOUVEAU_GEM_RELOC_LOW)
			return violation("bad relocation");
		if (bo[reloc[i].bo_index].presumed.valid)
			continue;
		b = find_bo(bo[reloc[i].reloc_bo_index].handle);
		if (reloc[i].reloc_bo_offset + 4 > b->size)
			return violation("relocation outside its buffer");
		v = (uint32_t)bo[reloc[i].bo_index].presumed.offset + reloc[i].data;
		memcpy(b->mem + reloc[i].reloc_bo_offset, &v, 4);
		k.stats.relocs++;
	}

	if (push->bo_index >= r->nr_buffers || push->offset + push->length > k.bo[bo[push->bo_index].handle - 1].size)
		return violation("push outside its buffer");
	p = find_bo(bo[push->bo_index].handle);
	/* The jump back to the ring replaces the second to last dword. */
	memcpy(p->mem + push->offset + push->length - 8, &(uint32_t){ NV06C_JUMP(KERNEL_RING) }, 4);
	for (uint32_t i = 0; i < r->nr_buffers; i++) {
		struct bo *b = find_bo(bo[i].handle);

		memcpy((b->domain == NOUVEAU_GEM_DOMAIN_GART ? k.gpu.agp.p : k.gpu.vram.p) + b->offset,
		       b->mem, b->size);
		b->busy = 2;
	}
	get = sw_gpu_run(&k.gpu, &k.gpu.agp, p->offset + (uint32_t)push->offset, KERNEL_RING);
	if (k.gpu.fault[0] || get != KERNEL_RING)
		return violation("GPU fault: %s", k.gpu.fault);
	if (k.gpu.reference)
		return violation("stream touched the kernel's fence register");
	for (uint32_t i = 0; i < r->nr_buffers; i++) {
		struct bo *b = find_bo(bo[i].handle);

		if (bo[i].write_domains)
			memcpy(b->mem, k.gpu.vram.p + b->offset, b->size);
	}
	r->suffix0 = NV06C_JUMP(KERNEL_RING);
	r->suffix1 = 0;
	return 0;
}

struct notifierobj_alloc {
	uint32_t channel, handle, size, offset;
};

struct grobj_alloc {
	int channel;
	uint32_t handle;
	int class;
};

static int nouveau_ioctl(unsigned long request, void *arg)
{
	switch (request) {
	case DRM_IOCTL_NOUVEAU_GETPARAM: {
		struct drm_nouveau_getparam *r = arg;

		r->value = r->param == NOUVEAU_GETPARAM_CHIPSET_ID ? 0x11 :
			   r->param == NOUVEAU_GETPARAM_FB_SIZE	   ? VRAM_SIZE :
			   r->param == NOUVEAU_GETPARAM_AGP_SIZE   ? AGP_SIZE :
								     0;
		return r->value ? 0 : refuse(EINVAL);
	}
	case DRM_IOCTL_NOUVEAU_CHANNEL_ALLOC: {
		struct drm_nouveau_channel_alloc *r = arg;

		if (r->fb_ctxdma_handle != NV11_HANDLE_DMA_VRAM ||
		    r->tt_ctxdma_handle != NV11_HANDLE_DMA_AGP)
			return violation("CHANNEL_ALLOC with other DMA handles than the streams");
		k.channel = true;
		r->channel = 3;
		r->pushbuf_domains = NOUVEAU_GEM_DOMAIN_GART;
		return 0;
	}
	case DRM_IOW(DRM_COMMAND_BASE + 0x04, struct grobj_alloc): {
		struct grobj_alloc *r = arg;

		if (r->channel != 3 || (r->handle & 0xffff) != (uint32_t)r->class)
			return violation("GROBJ_ALLOC class %#x as %#x", r->class, r->handle);
		k.objects++;
		return 0;
	}
	case DRM_IOWR(DRM_COMMAND_BASE + 0x05, struct notifierobj_alloc): {
		struct notifierobj_alloc *r = arg;

		if (r->channel != 3 || r->handle != NV11_HANDLE_DMA_NOTIFY || r->size < 32)
			return violation("NOTIFIEROBJ_ALLOC %#x, %u bytes", r->handle, r->size);
		k.notifier = true;
		return 0;
	}
	case DRM_IOCTL_NOUVEAU_GEM_NEW:
		return nouveau_gem_new(arg);
	case DRM_IOCTL_NOUVEAU_GEM_PUSHBUF:
		return nouveau_pushbuf(arg);
	case DRM_IOCTL_NOUVEAU_GEM_CPU_PREP: {
		struct drm_nouveau_gem_cpu_prep *r = arg;
		struct bo *b = find_bo(r->handle);

		if (!b)
			return violation("CPU_PREP on an unknown buffer");
		if (r->flags & NOUVEAU_GEM_CPU_PREP_NOWAIT && b->busy) {
			b->busy--;
			return refuse(EBUSY);
		}
		b->busy = 0;
		return 0;
	}
	case DRM_IOCTL_NOUVEAU_CHANNEL_FREE:
		k.channel = false;
		return 0;
	default:
		return violation("unknown nouveau ioctl %#lx", request);
	}
}

/* -------------------------------------------------------- system calls */

static int fake_open(const char *path)
{
	if (strcmp(path, "/dev/dri/card1"))	/* card0 is some other device */
		return refuse(ENOENT);
	k.open = true;
	return FAKE_FD;
}

static int fake_close(int fd)
{
	if (fd != FAKE_FD || !k.open)
		return violation("close of a foreign descriptor");
	k.open = false;
	return 0;
}

static int fake_ioctl(int fd, unsigned long request, void *arg)
{
	if (fd != FAKE_FD || !k.open)
		return violation("ioctl on a foreign descriptor");
	if (request == k.fail) {
		k.fail = 0;
		return refuse(EIO);
	}
	if (request == DRM_IOCTL_VERSION) {
		struct drm_version *v = arg;
		const char *name = k.driver == FAKE_NV11DRM ? NV11_DRM_NAME : "nouveau";

		memcpy(v->name, name, CEL_MIN(v->name_len, strlen(name)));
		v->name_len = strlen(name);
		return 0;
	}
	if (request == DRM_IOCTL_GEM_CLOSE) {
		struct bo *b = find_bo(((struct drm_gem_close *)arg)->handle);

		if (!b)
			return violation("GEM_CLOSE on an unknown handle");
		for (uint32_t i = 0; i < CEL_ARRAY_SIZE(k.fb); i++)
			if (k.fb[i].bo == ((struct drm_gem_close *)arg)->handle)
				return violation("GEM_CLOSE before RMFB");
		free(b->mem);
		*b = (struct bo){ 0 };
		return 0;
	}
	return k.driver == FAKE_NV11DRM ? nv11_ioctl(request, arg) : nouveau_ioctl(request, arg);
}

static void *fake_mmap(int fd, size_t size, uint64_t offset)
{
	struct bo *b = find_bo((uint32_t)(offset >> 12));

	(void)fd;
	if (offset == USERD_COOKIE && k.channel && size == NV11_USERD_SIZE) {
		k.maps++;
		return k.userd;
	}
	if (!b || size > b->size) {
		violation("bad mmap offset or size");
		return CEL_MAP_FAILED;
	}
	k.maps++;
	if (k.driver == FAKE_NOUVEAU)
		return b->mem;
	return (b->domain == NV11_DOMAIN_AGP ? k.gpu.agp.p : k.gpu.vram.p) + b->offset;
}

static int fake_munmap(void *p, size_t size)
{
	(void)p;
	(void)size;
	k.maps--;
	return 0;
}

static int fake_read(int fd, void *buf, size_t size, int timeout_ms)
{
	struct drm_event_vblank ev[4];
	size_t n = 0;

	if (fd != FAKE_FD || !k.open || timeout_ms <= 0)
		return violation("bad read");
	if (!k.events)
		return refuse(ETIME);
	if (k.event_late) {
		k.event_late = false;
		return refuse(EINTR);
	}
	for (size_t i = 0; i < CEL_ARRAY_SIZE(ev); i++)
		ev[i] = (struct drm_event_vblank){
			.base = { DRM_EVENT_FLIP_COMPLETE, sizeof(ev[0]) },
			.crtc_id = CRTC_ID,
			.user_data = k.cookie,
		};
	switch (k.flip) {
	case FLIP_LOST:
		k.events = 0;
		return refuse(ETIME);
	case FLIP_EOF:
		k.events = 0;
		return 0;
	case FLIP_GARBAGE:
		ev[0].base.type = 0x1234;
		ev[0].base.length = 4;
		break;
	case FLIP_STRAY:
		ev[0].base.type = DRM_EVENT_VBLANK;
		ev[1].user_data--;
		ev[2].crtc_id--;
		n = 3;
		if (k.events == 1) {	/* first only those, then ours */
			k.events = 2;
			memcpy(buf, ev, n * sizeof(ev[0]));
			return (int)(n * sizeof(ev[0]));
		}
		break;
	default:
		break;
	}
	n = (n + 1) * sizeof(ev[0]);
	if (size < n)
		return violation("events do not fit");
	k.events = 0;
	memcpy(buf, ev, n);
	return (int)n;
}

void fake_drm_install(enum fake_driver driver)
{
	saved = cel_drm;
	memset(&k, 0, sizeof(k));
	k.driver = driver;
	sw_gpu_init(&k.gpu, (struct sw_mem){ calloc(1, VRAM_SIZE), VRAM_SIZE },
		    (struct sw_mem){ calloc(1, AGP_SIZE), AGP_SIZE });
	cel_drm = (struct cel_drm_sys){
		.open = fake_open,
		.close = fake_close,
		.ioctl = fake_ioctl,
		.mmap = fake_mmap,
		.munmap = fake_munmap,
		.read = fake_read,
	};
}

const char *fake_drm_remove(void)
{
	uint32_t leaked = 0;

	cel_drm = saved;
	for (int i = 0; i < MAX_BO; i++)
		leaked += k.bo[i].used;
	if (k.shown || k.events)
		violation("the display was left %s", k.shown ? "on" : "with an unread event");
	if (leaked || k.maps || k.open || k.channel)
		violation("leaked %u buffers, %u mappings%s%s", leaked, k.maps,
			  k.open ? ", the descriptor" : "", k.channel ? ", the channel" : "");
	if (k.driver == FAKE_NOUVEAU && !k.notifier)
		violation("M2MF never got its notifier");
	if (k.driver == FAKE_NOUVEAU && k.objects != 7)
		violation("%u engine objects created instead of 7", k.objects);
	sw_gpu_fini(&k.gpu);
	free(k.gpu.vram.p);
	free(k.gpu.agp.p);
	return k.error[0] ? k.error : NULL;
}

void fake_drm_hang(void)
{
	k.dead = true;
}

void fake_drm_run_wild(void)
{
	k.wild = 1;
	k.userd[NV11_USERD_DMA_GET / 4] = AGP_SIZE;
}

void fake_drm_break_flips(enum fake_flip how)
{
	k.flip = how;
}

void fake_drm_fail_ioctl(unsigned long request)
{
	k.fail = request;
}

struct fake_drm_stats fake_drm_get_stats(void)
{
	k.stats.busy = k.userd[NV11_USERD_DMA_GET / 4] != k.userd[NV11_USERD_DMA_PUT / 4];
	return k.stats;
}

struct fake_drm_screen fake_drm_get_screen(void)
{
	return k.screen;
}
