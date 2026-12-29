# SPDX-License-Identifier: GPL-2.0 OR MIT
#
# nv11drm - single-card DRM driver for GeForce2 MX (NV11) and Bochs NV15.
# Build from the repo root:  make build-module MODULE=drivers/nv11drm
obj-m := nv11drm.o

nv11drm-y := nv11drm_drv.o \
	     nv11drm_pramin.o \
	     nv11drm_gart.o \
	     nv11drm_gem.o \
	     nv11drm_fifo.o \
	     nv11drm_gr.o \
	     nv11drm_disp.o

ccflags-y := -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wno-sign-compare

KDIR ?= $(shell ls -dt /work/output/build/linux-[0-9]* 2>/dev/null | grep -v linux-headers | head -n 1)
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
