/* SPDX-License-Identifier: MIT */
/* libcelsius internals shared by the front end and the backends. */
#ifndef CELSIUS_INTERNAL_H
#define CELSIUS_INTERNAL_H

#include <errno.h>
#include <string.h>

#include "celsius/celsius.h"
#include "celsius/nv11_uapi.h"

#define CEL_ARRAY_SIZE(a)	(sizeof(a) / sizeof((a)[0]))
#define CEL_ALIGN(x, a)		(((x) + (a) - 1) & ~((__typeof__(x))(a) - 1))
#define CEL_MIN(a, b)		((a) < (b) ? (a) : (b))
#define CEL_MAX(a, b)		((a) > (b) ? (a) : (b))
#define CEL_PRINTF(f, a)	__attribute__((format(printf, f, a)))

static inline uint32_t cel_f2u(float f)
{
	uint32_t u;

	memcpy(&u, &f, sizeof(u));
	return u;
}

static inline float cel_u2f(uint32_t u)
{
	float f;

	memcpy(&f, &u, sizeof(f));
	return f;
}

static inline bool cel_is_pot(uint32_t x)
{
	return x && !(x & (x - 1));
}

static inline uint32_t cel_log2(uint32_t x)	/* floor, x > 0 */
{
	return 31u - (uint32_t)__builtin_clz(x);
}

/* ------------------------------------------------------- method streams */

/* A dword that holds a buffer address, for backends whose buffers can move. */
struct cel_reloc {
	uint32_t dword;
	uint32_t delta;
	cel_buffer *buf;
	bool write;
};

struct cel_stream {
	uint32_t *dw;
	size_t n, cap;
	struct cel_reloc *reloc;
	size_t num_reloc, cap_reloc;
	int err;		/* sticky */
};

/*
 * Make room for n dwords. On failure the stream is marked bad and false comes
 * back; the caller must then write nothing.
 */
bool cel_stream_reserve(struct cel_stream *s, size_t n);
void cel_stream_add_reloc(struct cel_stream *s, uint32_t dword, cel_buffer *buf,
			  uint32_t delta, bool write);
void cel_stream_free(struct cel_stream *s);

static inline void cs_out(struct cel_stream *s, uint32_t v)
{
	s->dw[s->n++] = v;
}

static inline void cs_outf(struct cel_stream *s, float v)
{
	s->dw[s->n++] = cel_f2u(v);
}

static inline void cs_outfv(struct cel_stream *s, const float *v, size_t n)
{
	memcpy(&s->dw[s->n], v, n * sizeof(*v));
	s->n += n;
}

static inline void cs_mthd(struct cel_stream *s, uint32_t subc, uint32_t mthd, uint32_t count)
{
	cs_out(s, NV06C_METHOD_INC(subc, mthd, count));
}

/* One method, one value. */
static inline void cs_set(struct cel_stream *s, uint32_t subc, uint32_t mthd, uint32_t v)
{
	cs_mthd(s, subc, mthd, 1);
	cs_out(s, v);
}

void cs_addr(struct cel_stream *s, cel_buffer *buf, uint32_t delta, bool write);

/* -------------------------------------------------------------- objects */

struct cel_buffer {
	cel_device *dev;
	cel_domain domain;
	size_t size;
	uint32_t offset;	/* inside the VRAM or AGP DMA object */
	uint32_t handle;	/* GEM, or 0 */
	void *map;
	size_t map_size;	/* DRM backends: size after rounding up */
	uint32_t index;		/* scratch: slot in the submit being built */
	uint32_t index_serial;
};

struct cel_texture {
	cel_device *dev;
	cel_texture_desc desc;
	cel_buffer *buf;
	bool owns_buf;
	uint32_t pitch;			/* RECT only */
	uint32_t face_size;		/* bytes from one cube face to the next */
	uint32_t level_offset[12];
	/*
	 * Swizzled copy of level 0 in cached memory, so that filtering mipmaps
	 * need not read write-combined memory. Lives from the upload of level 0
	 * until the other levels are generated or uploaded.
	 */
	uint8_t *shadow[6];
};

struct cel_target {
	cel_device *dev;
	cel_target_desc desc;
	cel_buffer *color, *zeta;
	bool borrowed_zeta;	/* belongs to another target */
	uint32_t color_pitch, zeta_pitch;
};

/* What the texture matrix registers hold for a unit. */
enum cel_tx_form {
	CEL_TX_USER,		/* CEL_MAT_TEXn */
	CEL_TX_USER_CUBE,	/* the same with its r row in place of q */
	CEL_TX_CUBE,		/* s, t, r, r */
};

/* What a command buffer has to remember about the state it bound. */
struct cel_state_info {
	uint32_t color_material;
	bool lighting;
	bool needs_normal_matrix;	/* lighting, or texgen from the eye normal */
	bool uses_depth, uses_stencil;
	bool tx_matrix[2];
	enum cel_tx_form tx_form[2];	/* if tx_matrix */
	cel_buffer *tex[2];		/* what TX_OFFSET points at; NULL = unit off */
};

struct cel_state {
	cel_device *dev;
	struct cel_stream s;
	struct cel_state_info info;
};

/* ------------------------------------------------------------- backends */

/* How a buffer will be used, so a backend can program a tile region. */
struct cel_buffer_hint {
	uint32_t tile_pitch;	/* 0 = linear */
	uint32_t cpp;
	bool zeta;
};

struct cel_backend_ops {
	cel_backend id;
	const char *name;
	int (*open)(cel_device *dev, const cel_device_desc *desc);
	void (*close)(cel_device *dev);
	/* Fill offset, handle and map for buf->domain / buf->size. */
	int (*buffer_init)(cel_device *dev, cel_buffer *buf, const struct cel_buffer_hint *hint);
	void (*buffer_fini)(cel_device *dev, cel_buffer *buf);
	/*
	 * Execute s, then signal fence. Fence 0: execute s and signal nothing.
	 * After an error that may have left some of s with the GPU, dev->unfenced
	 * is set.
	 */
	int (*submit)(cel_device *dev, const struct cel_stream *s, uint32_t fence);
	int (*wait)(cel_device *dev, uint32_t fence, int64_t timeout_ns);
};

struct cel_device {
	const struct cel_backend_ops *ops;
	void *priv;
	cel_device_desc desc;
	cel_device_info info;
	cel_frame_stats stats;
	int drm_fd;
	bool needs_relocs;
	uint32_t fence;		/* last one issued */
	bool unfenced;		/* work was flushed after it */
	uint32_t hw_serial;	/* counts command buffer streams, see cmdbuf.c */
	uint64_t flip_cookie;	/* of the last page flip, see present.c */
	char err[256];
};

extern const struct cel_backend_ops cel_backend_sw;
extern const struct cel_backend_ops cel_backend_nv11drm;
extern const struct cel_backend_ops cel_backend_nouveau;

/* Record a message for cel_last_error() and return err. */
int cel_set_error(cel_device *dev, int err, const char *fmt, ...) CEL_PRINTF(3, 4);

int cel_buffer_create_hinted(cel_device *dev, size_t size, cel_domain domain,
			     const struct cel_buffer_hint *hint, cel_buffer **out);
/*
 * cel_target_create() around the depth buffer of a target with the same
 * description, which has to outlive the new one. NULL: allocate one.
 */
int cel_target_create_sharing(cel_device *dev, const cel_target_desc *desc, cel_buffer *zeta,
			      cel_target **out);
/*
 * Submit without validation or a command buffer. With fence == NULL the work
 * stays unfenced until the next submit or cel_wait_idle().
 */
int cel_device_submit(cel_device *dev, const struct cel_stream *s, uint32_t *fence);
/* A fence that covers everything submitted so far; 0 if there never was anything. */
int cel_device_last_fence(cel_device *dev, uint32_t *fence);

static inline uint32_t cel_dma_handle(cel_domain domain)
{
	return domain == CEL_BUF_AGP ? NV11_HANDLE_DMA_AGP : NV11_HANDLE_DMA_VRAM;
}

/* Smallest pitch >= bytes that a hardware tile region accepts. */
uint32_t cel_tile_pitch(uint32_t bytes);
uint32_t cel_format_cpp(cel_format f);	/* bytes per texel; 0 for DXT and NONE */

/* What the validator knows about the 3D object's registers. All zero: nothing. */
struct cel_regs {
	uint32_t val[0x1000 / 4];
	uint8_t set[0x1000 / 4];
};
/*
 * cel_validate_pushbuf() for a stream that continues from *regs, which is then
 * brought up to date. regs may be NULL.
 */
bool cel_validate_stream(const cel_device *dev, const uint32_t *dw, size_t n,
			 struct cel_regs *regs, cel_validation *out);

/* Bind objects and set all state no other call touches. */
void cel_emit_init(struct cel_stream *s);

/* ----------------------------------------------------- pushbuffer ring */

/*
 * Single-producer ring in GPU-visible memory, shared by the SW and nv11drm
 * backends. Positions are dword indices into map.
 */
struct cel_ring {
	uint32_t *map;
	uint32_t base;		/* offset of map[0] in the pushbuffer DMA object */
	uint32_t size;		/* dwords */
	uint32_t cur;
	/*
	 * GET when last looked at. The GPU only ever moves away from it, so the
	 * space it promises is there; get(), an uncached read, can wait until
	 * that runs out.
	 */
	uint32_t cached_get;
	/* The GPU has the start of a stream whose rest could not be sent. */
	bool broken;
	void *priv;
	/* Anything >= size: the GPU is not in the ring. */
	uint32_t (*get)(struct cel_ring *r);
	void (*kick)(struct cel_ring *r, uint32_t put);
	/* Called while waiting for space. Non-zero gives up. */
	int (*stall)(struct cel_ring *r);
};

/*
 * Rings are at least this large, so that any packet (up to 2048 dwords) fits into
 * a chunk, which is a little less than half a ring.
 */
#define CEL_MIN_PUSH_SIZE	(32u << 10)

/*
 * Copy a stream of whole packets plus, unless fence is 0, SET_REFERENCE(fence).
 * Kicks once, or once per chunk if the stream has to be split (at packet borders).
 *
 * -E2BIG (a packet is too large) and -EINVAL (the last one of a stream that needs
 * splitting is cut off) come back before the GPU has seen anything. If it dies
 * between two chunks, that error and -EIO from then on.
 */
int cel_ring_submit(struct cel_ring *r, const uint32_t *dw, size_t n, uint32_t fence);

/* ------------------------------------------------------- DRM syscalls */

/* Indirection so that tests can stand in for the kernel. */
#define CEL_MAP_FAILED ((void *)-1)	/* MAP_FAILED */
struct cel_drm_sys {
	int (*open)(const char *path);
	int (*close)(int fd);
	int (*ioctl)(int fd, unsigned long request, void *arg);
	void *(*mmap)(int fd, size_t size, uint64_t offset);
	int (*munmap)(void *p, size_t size);
	/* read(), but gives up with ETIME if there is nothing for that long. */
	int (*read)(int fd, void *buf, size_t size, int timeout_ms);
};
extern struct cel_drm_sys cel_drm;

/* Open desc->drm_path, or the first card, whose driver is called `driver`. */
int cel_drm_open(const cel_device_desc *desc, const char *driver);
/* ioctl() that restarts on EINTR/EAGAIN; 0 or -errno. */
int cel_drm_ioctl(int fd, unsigned long request, void *arg);

#endif /* CELSIUS_INTERNAL_H */
