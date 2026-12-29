/* SPDX-License-Identifier: MIT */
/* System calls used by the DRM backends. */
#define _FILE_OFFSET_BITS 64
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "internal.h"

static int sys_open(const char *path)
{
	return open(path, O_RDWR | O_CLOEXEC);
}

static int sys_ioctl(int fd, unsigned long request, void *arg)
{
	/* glibc and musl disagree on the type of request; the bits are the same. */
	return ioctl(fd, (unsigned int)request, arg);
}

static void *sys_mmap(int fd, size_t size, uint64_t offset)
{
	return mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)offset);
}

static int sys_read(int fd, void *buf, size_t size, int timeout_ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	int ret = poll(&p, 1, timeout_ms);

	if (ret > 0 && p.revents & POLLIN)
		return (int)read(fd, buf, size);
	if (ret >= 0)	/* otherwise POLLERR, POLLHUP or POLLNVAL: the device is gone */
		errno = ret ? EIO : ETIME;
	return -1;
}

struct cel_drm_sys cel_drm = {
	.open = sys_open,
	.close = close,
	.ioctl = sys_ioctl,
	.mmap = sys_mmap,
	.munmap = munmap,
	.read = sys_read,
};

int cel_drm_ioctl(int fd, unsigned long request, void *arg)
{
	int ret;

	do {
		ret = cel_drm.ioctl(fd, request, arg);
	} while (ret == -1 && (errno == EINTR || errno == EAGAIN));
	return ret == -1 ? -errno : 0;
}

static int try_open(const char *path, const char *driver)
{
	char name[32] = "";
	struct drm_version v = { .name_len = sizeof(name) - 1, .name = name };
	int fd = cel_drm.open(path);
	int err;

	if (fd < 0)
		return -errno;
	err = cel_drm_ioctl(fd, DRM_IOCTL_VERSION, &v);
	if (!err && strcmp(name, driver))
		err = -ENODEV;
	if (err) {
		cel_drm.close(fd);
		return err;
	}
	return fd;
}

int cel_drm_open(const cel_device_desc *desc, const char *driver)
{
	int err = -ENODEV;

	if (desc->drm_path)
		return try_open(desc->drm_path, driver);
	for (int i = 0; i < 8; i++) {
		char path[32];
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = try_open(path, driver);
		if (fd >= 0)
			return fd;
		if (fd == -EACCES)
			err = fd;
	}
	return err;
}
