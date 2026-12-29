/* SPDX-License-Identifier: MIT */
/*
 * Fullscreen output: two colour buffers around one depth buffer, shown with
 * plain DRM modesetting ioctls. Whatever happens to the process, the kernel
 * drops its framebuffers when the descriptor closes and puts the previous
 * picture, normally the text console, back.
 */
#include <stdlib.h>

#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#include "internal.h"

#define MAX_OBJECTS	8	/* CRTCs, connectors, encoders: a GF2 MX has 2 */
#define EVENT_TIMEOUT_MS 2000

struct cel_display {
	cel_device *dev;
	cel_display_info info;
	cel_target *buf[2];
	uint32_t fb[2];
	uint32_t back;			/* index of the one not on screen */
	uint32_t crtc, connector;
	struct drm_mode_modeinfo mode;
	struct drm_mode_crtc before;	/* what cel_display_close() returns to */
	bool set;
};

static uint64_t to_user(void *p)
{
	return (uintptr_t)p;
}

static uint32_t refresh_mhz(const struct drm_mode_modeinfo *m)
{
	uint32_t pixels = (uint32_t)m->htotal * m->vtotal;

	return pixels ? (uint32_t)((m->clock * 1000000ull + pixels / 2) / pixels) : 0;
}

/* The mode of the wanted size that is closest to 60 Hz. */
static bool pick_mode(const struct drm_mode_modeinfo *m, uint32_t n, uint32_t w, uint32_t h,
		      struct drm_mode_modeinfo *out)
{
	uint32_t best = UINT32_MAX;

	for (uint32_t i = 0; i < n; i++) {
		uint32_t hz = refresh_mhz(&m[i]);
		uint32_t off = hz > 60000 ? hz - 60000 : 60000 - hz;

		if (m[i].hdisplay != w || m[i].vdisplay != h ||
		    m[i].flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN) || off >= best)
			continue;
		best = off;
		*out = m[i];
	}
	return best != UINT32_MAX;
}

/* Look for the mode on one connector; 0, -ENOENT (not there) or an error. */
static int try_connector(cel_display *d, uint32_t id, const struct drm_mode_card_res *res,
			 const uint32_t *crtcs, uint32_t connection)
{
	struct drm_mode_get_connector c = { .connector_id = id };
	uint32_t encoder[MAX_OBJECTS];
	struct drm_mode_modeinfo *modes;
	uint32_t n;
	int err;

	/* Asking for no modes makes the kernel probe the monitor. */
	err = cel_drm_ioctl(d->dev->drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &c);
	if (err)
		return err;
	if (c.connection != connection || !c.count_modes)
		return -ENOENT;

	n = c.count_modes;
	modes = calloc(n, sizeof(*modes));
	if (!modes)
		return -ENOMEM;
	c = (struct drm_mode_get_connector){
		.connector_id = id,
		.count_modes = n,
		.modes_ptr = to_user(modes),
		.count_encoders = MAX_OBJECTS,
		.encoders_ptr = to_user(encoder),
	};
	err = cel_drm_ioctl(d->dev->drm_fd, DRM_IOCTL_MODE_GETCONNECTOR, &c);
	if (!err && !pick_mode(modes, CEL_MIN(n, c.count_modes), d->info.width, d->info.height,
			       &d->mode))
		err = -ENOENT;
	free(modes);
	if (err)
		return err;

	for (uint32_t i = 0; i < CEL_MIN(c.count_encoders, (uint32_t)MAX_OBJECTS); i++) {
		struct drm_mode_get_encoder e = { .encoder_id = encoder[i] };

		if (cel_drm_ioctl(d->dev->drm_fd, DRM_IOCTL_MODE_GETENCODER, &e))
			continue;
		for (uint32_t j = 0; j < res->count_crtcs; j++)
			if (e.possible_crtcs & 1u << j) {
				d->crtc = crtcs[j];
				d->connector = id;
				d->info.monitor = connection == 1;
				return 0;
			}
	}
	return -ENOENT;
}

static int find_output(cel_display *d)
{
	/* 1: connected; 3: the kernel cannot tell, as with any VGA monitor without DDC. */
	static const uint32_t pass[] = { 1, 3 };
	uint32_t crtcs[MAX_OBJECTS], connectors[MAX_OBJECTS];
	struct drm_mode_card_res res = { 0 };
	int err;

	res.count_crtcs = res.count_connectors = MAX_OBJECTS;
	res.crtc_id_ptr = to_user(crtcs);
	res.connector_id_ptr = to_user(connectors);
	err = cel_drm_ioctl(d->dev->drm_fd, DRM_IOCTL_MODE_GETRESOURCES, &res);
	if (err)
		return cel_set_error(d->dev, err, "the kernel driver has no modesetting: %s",
				     strerror(-err));
	res.count_crtcs = CEL_MIN(res.count_crtcs, (uint32_t)MAX_OBJECTS);
	res.count_connectors = CEL_MIN(res.count_connectors, (uint32_t)MAX_OBJECTS);

	for (size_t p = 0; p < CEL_ARRAY_SIZE(pass); p++)
		for (uint32_t i = 0; i < res.count_connectors; i++) {
			err = try_connector(d, connectors[i], &res, crtcs, pass[p]);
			if (!err)
				return 0;
			if (err != -ENOENT)
				return cel_set_error(d->dev, err, "cannot query a connector: %s",
						     strerror(-err));
		}
	return cel_set_error(d->dev, -ENOENT, "no monitor with a %ux%u mode", d->info.width,
			     d->info.height);
}

static int add_fb(cel_display *d, uint32_t i)
{
	cel_buffer *color = d->buf[i]->color;
	struct drm_mode_fb_cmd2 fb = {
		.width = d->info.width,
		.height = d->info.height,
		/* The CRTC has no use for alpha. */
		.pixel_format = d->info.color == CEL_FMT_R5G6B5 ? DRM_FORMAT_RGB565 :
								  DRM_FORMAT_XRGB8888,
		.handles = { color->handle },
		.pitches = { d->buf[i]->color_pitch },
	};
	int err = cel_drm_ioctl(d->dev->drm_fd, DRM_IOCTL_MODE_ADDFB2, &fb);

	if (err)
		return cel_set_error(d->dev, err, "cannot scan out a render target: %s",
				     strerror(-err));
	d->fb[i] = fb.fb_id;
	return 0;
}

int cel_display_open(cel_device *dev, uint32_t width, uint32_t height, cel_format color,
		     cel_display **out)
{
	const cel_target_desc desc = {
		.width = width,
		.height = height,
		.color = color,
		.depth = color == CEL_FMT_R5G6B5 ? CEL_FMT_Z16 : CEL_FMT_Z24S8,
	};
	struct drm_mode_crtc set;
	cel_display *d;
	int err;

	*out = NULL;
	if (dev->drm_fd < 0)
		return cel_set_error(dev, -ENODEV, "the %s backend has no display", dev->ops->name);
	d = calloc(1, sizeof(*d));
	if (!d)
		return -ENOMEM;
	d->dev = dev;
	d->info.width = width;
	d->info.height = height;
	d->info.color = color;

	err = cel_target_create(dev, &desc, &d->buf[0]);
	if (!err)
		err = cel_target_create_sharing(dev, &desc, d->buf[0]->zeta, &d->buf[1]);
	if (!err)
		err = find_output(d);
	for (uint32_t i = 0; !err && i < 2; i++)
		err = add_fb(d, i);
	if (err)
		goto fail;
	d->info.refresh_mhz = refresh_mhz(&d->mode);

	d->before.crtc_id = d->crtc;
	if (cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_MODE_GETCRTC, &d->before))
		d->before = (struct drm_mode_crtc){ .crtc_id = d->crtc };

	/* Fresh buffers are black. */
	set = (struct drm_mode_crtc){
		.set_connectors_ptr = to_user(&d->connector),
		.count_connectors = 1,
		.crtc_id = d->crtc,
		.fb_id = d->fb[0],
		.mode_valid = 1,
		.mode = d->mode,
	};
	err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_MODE_SETCRTC, &set);
	if (err == -EACCES) {	/* not DRM master; maybe nobody else is */
		cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_SET_MASTER, NULL);
		err = cel_drm_ioctl(dev->drm_fd, DRM_IOCTL_MODE_SETCRTC, &set);
	}
	if (err) {
		cel_set_error(dev, err, err == -EACCES ?
			      "another program controls the display (%s)" :
			      "cannot set the display mode: %s", strerror(-err));
		goto fail;
	}
	d->set = true;
	d->back = 1;
	*out = d;
	return 0;
fail:
	cel_display_close(d);
	return err;
}

cel_target *cel_display_backbuffer(cel_display *d)
{
	return d->buf[d->back];
}

void cel_display_get_info(const cel_display *d, cel_display_info *info)
{
	*info = d->info;
}

/* Block until the kernel reports the flip. */
static int wait_flip(cel_display *d)
{
	/* Whole events only; ours is the only kind this descriptor asks for. */
	union {
		struct drm_event base;
		struct drm_event_vblank vblank;
		uint8_t bytes[256];
	} ev;

	for (;;) {
		int n = cel_drm.read(d->dev->drm_fd, &ev, sizeof(ev), EVENT_TIMEOUT_MS);

		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n < 0)
			return cel_set_error(d->dev, -errno, "page flip did not complete: %s",
					     strerror(errno));
		for (int pos = 0; pos + (int)sizeof(ev.base) <= n;) {
			struct drm_event e;

			memcpy(&e, &ev.bytes[pos], sizeof(e));
			if (e.type == DRM_EVENT_FLIP_COMPLETE)
				return 0;
			if (e.length < sizeof(e))
				break;
			pos += (int)e.length;
		}
	}
}

int cel_display_present(cel_display *d, bool vsync)
{
	struct drm_mode_crtc_page_flip flip = {
		.crtc_id = d->crtc,
		.fb_id = d->fb[d->back],
		.flags = DRM_MODE_PAGE_FLIP_EVENT | (vsync ? 0 : DRM_MODE_PAGE_FLIP_ASYNC),
	};
	int err = cel_wait_idle(d->dev);

	if (err)
		return err;
	err = cel_drm_ioctl(d->dev->drm_fd, DRM_IOCTL_MODE_PAGE_FLIP, &flip);
	if (err)
		return cel_set_error(d->dev, err, "page flip failed: %s", strerror(-err));
	/* Only then is the old front buffer off the screen and free to draw to. */
	err = wait_flip(d);
	if (err)
		return err;
	d->back ^= 1;
	d->info.presents++;
	return 0;
}

int cel_display_close(cel_display *d)
{
	int err = 0;

	if (!d)
		return 0;
	cel_wait_idle(d->dev);
	if (d->set) {
		struct drm_mode_crtc off = { .crtc_id = d->crtc };

		/* Another client's picture, if there was one. */
		if (d->before.mode_valid && d->before.fb_id) {
			d->before.set_connectors_ptr = to_user(&d->connector);
			d->before.count_connectors = 1;
			err = cel_drm_ioctl(d->dev->drm_fd, DRM_IOCTL_MODE_SETCRTC, &d->before);
		}
		/* Otherwise nothing; nv11drm then goes back to the VGA console. */
		if (err || !d->before.mode_valid || !d->before.fb_id)
			err = cel_drm_ioctl(d->dev->drm_fd, DRM_IOCTL_MODE_SETCRTC, &off);
		if (err)
			cel_set_error(d->dev, err, "cannot restore the display: %s", strerror(-err));
	}
	for (uint32_t i = 0; i < 2; i++)
		if (d->fb[i])
			cel_drm_ioctl(d->dev->drm_fd, DRM_IOCTL_MODE_RMFB, &d->fb[i]);
	/* The second one only borrows the depth buffer. */
	cel_target_destroy(d->buf[1]);
	cel_target_destroy(d->buf[0]);
	free(d);
	return err;
}
