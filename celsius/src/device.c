/* SPDX-License-Identifier: MIT */
/* Devices, buffers, method streams and the pushbuffer ring. */
#include <stdarg.h>
#include <stdlib.h>

#include "internal.h"

/* -------------------------------------------------------------- streams */

bool cel_stream_reserve(struct cel_stream *s, size_t n)
{
	size_t cap;
	uint32_t *dw;

	if (s->err)
		return false;
	if (n <= s->cap - s->n)
		return true;
	if (n > SIZE_MAX / (2 * sizeof(*dw)) - s->n) {	/* 32-bit hosts */
		s->err = -ENOMEM;
		return false;
	}
	cap = CEL_MAX(s->cap * 2, CEL_MAX(s->n + n, (size_t)1024));
	dw = realloc(s->dw, cap * sizeof(*dw));
	if (!dw) {
		s->err = -ENOMEM;
		return false;
	}
	s->dw = dw;
	s->cap = cap;
	return true;
}

void cel_stream_add_reloc(struct cel_stream *s, uint32_t dword, cel_buffer *buf,
			  uint32_t delta, bool write)
{
	if (s->num_reloc == s->cap_reloc) {
		size_t cap = s->cap_reloc ? s->cap_reloc * 2 : 32;
		struct cel_reloc *r = realloc(s->reloc, cap * sizeof(*r));

		if (!r) {
			s->err = -ENOMEM;
			return;
		}
		s->reloc = r;
		s->cap_reloc = cap;
	}
	s->reloc[s->num_reloc++] = (struct cel_reloc){
		.dword = dword, .delta = delta, .buf = buf, .write = write,
	};
}

void cs_addr(struct cel_stream *s, cel_buffer *buf, uint32_t delta, bool write)
{
	if (buf->dev->needs_relocs)
		cel_stream_add_reloc(s, (uint32_t)s->n, buf, delta, write);
	cs_out(s, buf->offset + delta);
}

void cel_stream_free(struct cel_stream *s)
{
	free(s->dw);
	free(s->reloc);
	*s = (struct cel_stream){ 0 };
}

/* ----------------------------------------------------------------- ring */

/* Is there room for need dwords at r->cur, or else at the start of the ring? */
static bool ring_fits(struct cel_ring *r, uint32_t need)
{
	const uint32_t get = r->cached_get;

	if (get > r->cur)	/* One dword stays unused: PUT == GET means empty. */
		return get - r->cur > need;
	if (r->size - r->cur > need)	/* Keep the last dword for the jump. */
		return true;
	if (get <= need)
		return false;
	/* The kick after the caller's copy publishes the jump as well. */
	r->map[r->cur] = NV06C_JUMP(r->base);
	r->cur = 0;
	return true;
}

/* Return with need contiguous dwords free at r->cur. */
static int ring_make_room(struct cel_ring *r, uint32_t need)
{
	if (ring_fits(r, need))
		return 0;
	for (;;) {
		int err;
		uint32_t get = r->get(r);

		/* A GPU that fetches from elsewhere promises no space at all. */
		if (get < r->size) {
			r->cached_get = get;
			if (ring_fits(r, need))
				return 0;
		}
		err = r->stall(r);
		if (err)
			return err;
	}
}

/* Copy one chunk, and the fence if there is one, and show it to the GPU. */
static int ring_push(struct cel_ring *r, const uint32_t *dw, uint32_t len, uint32_t fence)
{
	int err = ring_make_room(r, len + (fence ? 2 : 0));

	if (err)
		return err;
	if (len)
		memcpy(&r->map[r->cur], dw, len * sizeof(*dw));
	r->cur += len;
	if (fence) {
		r->map[r->cur++] = NV06C_METHOD_INC(SUBCH_3D, NV06E_SET_REFERENCE, 1);
		r->map[r->cur++] = fence;
	}
	r->kick(r, r->cur);
	return 0;
}

/* Where the chunk that starts at pos ends: before the first packet that is too much. */
static size_t chunk_end(const uint32_t *dw, size_t n, size_t pos, uint32_t max)
{
	size_t end = pos;

	while (end < n) {
		size_t next = end + 1 + NV06C_METHOD_COUNT(dw[end]);

		if (next - pos > max)
			break;
		end = next;
	}
	return end;
}

int cel_ring_submit(struct cel_ring *r, const uint32_t *dw, size_t n, uint32_t fence)
{
	/*
	 * An idle ring has either [cur, size) or [0, cur) free, and one of them
	 * is at least half of it. That has to do for a chunk and the fence.
	 */
	const uint32_t max_chunk = r->size / 2 - 4;

	if (r->broken)
		return -EIO;
	if (n <= max_chunk)
		return n || fence ? ring_push(r, dw, (uint32_t)n, fence) : 0;

	/*
	 * A chunk may end between BEGIN and END, so once the first one is out,
	 * the others have to follow. Find out now if any of them cannot.
	 */
	for (size_t at = 0, next; at < n; at = next) {
		next = at + 1 + NV06C_METHOD_COUNT(dw[at]);
		if (next > n)
			return -EINVAL;
		if (next - at > max_chunk)
			return -E2BIG;
	}
	for (size_t pos = 0, end; pos < n; pos = end) {
		int err;

		end = chunk_end(dw, n, pos, max_chunk);
		err = ring_push(r, &dw[pos], (uint32_t)(end - pos), end == n ? fence : 0);
		if (err) {
			/* Only a dead GPU stops here. What it got makes no sense alone. */
			r->broken = pos > 0;
			return err;
		}
	}
	return 0;
}

/* -------------------------------------------------------------- devices */

int cel_set_error(cel_device *dev, int err, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(dev->err, sizeof(dev->err), fmt, ap);
	va_end(ap);
	return err;
}

const char *cel_last_error(const cel_device *dev)
{
	return dev->err;
}

static int device_try(cel_device *dev, const struct cel_backend_ops *ops)
{
	int err;

	dev->ops = ops;
	dev->info.backend = ops->id;
	dev->drm_fd = -1;
	err = ops->open(dev, &dev->desc);
	if (err) {
		dev->ops = NULL;
		dev->priv = NULL;
	}
	return err;
}

static cel_backend backend_from_env(void)
{
	const char *env = getenv("CEL_BACKEND");

	if (env) {
		if (!strcmp(env, "sw"))
			return CEL_BACKEND_SW;
		if (!strcmp(env, "nv11drm"))
			return CEL_BACKEND_NV11DRM;
		if (!strcmp(env, "nouveau"))
			return CEL_BACKEND_NOUVEAU;
	}
	return CEL_BACKEND_AUTO;
}

int cel_device_open(const cel_device_desc *desc, cel_device **out)
{
	cel_device *dev = calloc(1, sizeof(*dev));
	struct cel_stream s = { 0 };
	uint32_t fence;
	cel_backend want;
	int err;

	*out = NULL;
	if (!dev)
		return -ENOMEM;
	if (desc)
		dev->desc = *desc;
	want = dev->desc.backend;
	if (want == CEL_BACKEND_AUTO)
		want = backend_from_env();

	switch (want) {
	case CEL_BACKEND_AUTO:
		err = device_try(dev, &cel_backend_nv11drm);
		if (err)
			err = device_try(dev, &cel_backend_nouveau);
		if (err)
			err = device_try(dev, &cel_backend_sw);
		break;
	case CEL_BACKEND_SW:
		err = device_try(dev, &cel_backend_sw);
		break;
	case CEL_BACKEND_NV11DRM:
		err = device_try(dev, &cel_backend_nv11drm);
		break;
	case CEL_BACKEND_NOUVEAU:
		err = device_try(dev, &cel_backend_nouveau);
		break;
	default:
		err = -EINVAL;
	}
	if (err)
		goto fail;

	cel_emit_init(&s);
	err = s.err ? s.err : cel_device_submit(dev, &s, &fence);
	cel_stream_free(&s);
	if (err)
		goto fail;
	cel_reset_stats(dev);
	dev->err[0] = '\0';
	*out = dev;
	return 0;
fail:
	if (dev->ops)
		dev->ops->close(dev);
	free(dev);
	return err;
}

void cel_device_close(cel_device *dev)
{
	if (!dev)
		return;
	cel_wait_idle(dev);
	dev->ops->close(dev);
	free(dev);
}

void cel_device_get_info(const cel_device *dev, cel_device_info *info)
{
	*info = dev->info;
}

int cel_device_drm_fd(const cel_device *dev)
{
	return dev->drm_fd;
}

static int submit_stream(cel_device *dev, const struct cel_stream *s, uint32_t *fence)
{
	uint32_t next = 0;
	int err;

	if (fence) {
		next = dev->fence + 1;
		if (!next)
			next = 1;
	}
	err = dev->ops->submit(dev, s, next);
	if (err) {
		if (!dev->err[0])
			cel_set_error(dev, err, "%s: submit failed: %s", dev->ops->name,
				      strerror(-err));
		return err;
	}
	dev->unfenced = !fence;
	if (fence)
		*fence = dev->fence = next;
	return 0;
}

int cel_device_submit(cel_device *dev, const struct cel_stream *s, uint32_t *fence)
{
	int err = submit_stream(dev, s, fence);

	if (!err) {
		dev->stats.pushbuf_bytes += s->n * sizeof(*s->dw);
		dev->stats.submits++;
	}
	return err;
}

int cel_wait_fence(cel_device *dev, uint32_t fence, int64_t timeout_ns)
{
	if (!fence || (int32_t)(dev->fence - fence) < 0)
		return cel_set_error(dev, -EINVAL, "fence %u was never issued", fence);
	return dev->ops->wait(dev, fence, timeout_ns);
}

int cel_device_last_fence(cel_device *dev, uint32_t *fence)
{
	if (dev->unfenced) {	/* put a fence behind what cel_flush() sent */
		uint32_t none = 0;
		const struct cel_stream empty = { .dw = &none };

		return submit_stream(dev, &empty, fence);
	}
	*fence = dev->fence;
	return 0;
}

int cel_wait_idle(cel_device *dev)
{
	uint32_t fence;
	int err = cel_device_last_fence(dev, &fence);

	if (err)
		return err;
	return fence ? cel_wait_fence(dev, fence, -1) : 0;
}

void cel_get_stats(const cel_device *dev, cel_frame_stats *stats)
{
	*stats = dev->stats;
}

void cel_reset_stats(cel_device *dev)
{
	dev->stats = (cel_frame_stats){ 0 };
}

/* -------------------------------------------------------------- buffers */

int cel_buffer_create_hinted(cel_device *dev, size_t size, cel_domain domain,
			     const struct cel_buffer_hint *hint, cel_buffer **out)
{
	static const struct cel_buffer_hint linear;
	cel_buffer *buf;
	int err;

	*out = NULL;
	if (!size || size > 0x10000000u || (unsigned)domain > CEL_BUF_AGP)
		return cel_set_error(dev, -EINVAL, "bad buffer size or domain");
	buf = calloc(1, sizeof(*buf));
	if (!buf)
		return -ENOMEM;
	buf->dev = dev;
	buf->domain = domain;
	buf->size = size;
	err = dev->ops->buffer_init(dev, buf, hint ? hint : &linear);
	if (err) {
		cel_set_error(dev, err, "%s: cannot allocate %zu bytes: %s", dev->ops->name,
			      size, strerror(-err));
		free(buf);
		return err;
	}
	*out = buf;
	return 0;
}

int cel_buffer_create(cel_device *dev, size_t size, cel_domain domain, cel_buffer **out)
{
	return cel_buffer_create_hinted(dev, size, domain, NULL, out);
}

void cel_buffer_destroy(cel_buffer *buf)
{
	if (!buf)
		return;
	buf->dev->ops->buffer_fini(buf->dev, buf);
	free(buf);
}

void *cel_buffer_map(cel_buffer *buf)
{
	return buf->map;
}

size_t cel_buffer_size(const cel_buffer *buf)
{
	return buf->size;
}

cel_domain cel_buffer_domain(const cel_buffer *buf)
{
	return buf->domain;
}

uint32_t cel_buffer_gem_handle(const cel_buffer *buf)
{
	return buf->handle;
}
