# Out-of-tree kernel module Makefile for p3-linux (Pentium III / Linux 6.12 LTS)
obj-m += p3_nv11_probe.o

KDIR ?= $(shell ls -dt /work/output/build/linux-[0-9]* 2>/dev/null | grep -v linux-headers | head -n 1)
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
