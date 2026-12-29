# SPDX-License-Identifier: MIT
#
# libcelsius
#
#   make              native library and test program in build/native
#   make test         ... and run the tests
#   make CROSS=1      the same for the Pentium III, in build/p3
#   make CROSS=1 test ... run under qemu-i386 (CPU without SSE2)
#   make uapi         check that the kernel driver has the same ABI header; part
#                     of all of the above
#   make bench-hw    build the hardware microbenchmarks, check their streams
#   make CROSS=1 audit    check that no SSE2 instruction got in; part of "all"
#
# The cross compiler lives in Buildroot's host directory and expects to run in
# the builder container with the project at /work. Outside of it, CROSS=1 starts
# that container by itself.

ROOT	:= $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
WARN	:= -Wall -Wextra -Werror -Wstrict-prototypes -Wmissing-prototypes -Wshadow

ifeq ($(CROSS),1)
OUT	:= build/p3
PREFIX	:= /work/output/host/bin/i686-buildroot-linux-musl-
# Buildroot's compiler defaults to PIE, which costs %ebx in most functions.
ARCH	:= -march=pentium3 -mno-sse2 -mfpmath=sse -O2 -fno-pie
RUN	:= $(shell command -v qemu-i386-static || command -v qemu-i386)
RUN	:= $(if $(RUN),$(RUN) -cpu pentium3)
CC	:= $(PREFIX)gcc
AR	:= $(PREFIX)ar
LDFLAGS	+= -static
else
OUT	:= build/native
ARCH	?= -O3
RUN	:=
endif

# No code reads errno from libm or traps on floating-point exceptions. Without
# fused multiply-adds every build renders the same pixels.
CFLAGS	?= -g
FLAGS	:= -std=gnu11 $(ARCH) -fno-math-errno -fno-trapping-math -ffp-contract=off $(WARN) \
	   -I$(ROOT)/include -I$(ROOT)/src -MMD -MP $(CFLAGS)

SRC	:= $(wildcard src/*.c)
TEST	:= $(filter-out tests/bench_hw.c,$(wildcard tests/*.c))
OBJ	:= $(SRC:%.c=$(OUT)/%.o)
TESTOBJ	:= $(TEST:%.c=$(OUT)/%.o)
BENCHOBJ := $(OUT)/tests/bench_hw.o
LIB	:= $(OUT)/libcelsius.a
BIN	:= $(OUT)/test_celsius
BENCH	:= $(OUT)/bench_hw

# The driver's copy of the ABI header. Not there in the container, so the outer
# make has compared them already.
UAPI	:= include/celsius/nv11_uapi.h
UAPI_KO	:= $(wildcard ../drivers/nv11drm/nv11drm_uapi.h)

GOALS	:= all lib test bench bench-hw audit uapi
.PHONY: $(GOALS) clean
.DEFAULT_GOAL := all

uapi:
	$(if $(UAPI_KO),cmp $(UAPI) $(UAPI_KO))

ifeq ($(CROSS)$(wildcard $(PREFIX)gcc),1)
# ------------------------------------------------ outside the container
IMAGE	?= p3-linux-builder:latest
# Rootless Docker maps the container's root to us; otherwise pass our ids.
USERID	= $(if $(findstring rootless,$(shell docker info -f '{{.SecurityOptions}}')),,-u \
	  $(shell id -u):$(shell id -g))
DOCKER	= docker run --rm $(USERID) -v "$(ROOT):/work/celsius" \
	  -v "$(ROOT)/../output:/work/output:ro" -w /work/celsius $(IMAGE)

all lib audit: uapi
	$(DOCKER) make CROSS=1 $@
test bench: all
	$(RUN) $(BIN) $(if $(filter bench,$@),--bench)
bench-hw: all
	$(RUN) $(BENCH) --check
else
# ---------------------------------------------------------- real build
all: lib $(BIN) $(BENCH) $(if $(CROSS),audit)
lib: uapi $(LIB)

$(LIB): $(OBJ)
	rm -f $@
	$(AR) rcs $@ $^

$(BIN): $(TESTOBJ) $(LIB)
	$(CC) $(LDFLAGS) -o $@ $^ -lm

$(BENCH): $(BENCHOBJ) $(LIB)
	$(CC) $(LDFLAGS) -o $@ $^ -lm

$(OUT)/%.o: %.c Makefile
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -c -o $@ $<

test bench: $(BIN)
	$(RUN) $(BIN) $(if $(filter bench,$@),--bench)

bench-hw: $(BENCH)
	$(RUN) $(BENCH) --check

audit: $(LIB) $(BIN) $(BENCH)
	OBJDUMP=$(PREFIX)objdump tests/audit-sse2.sh $^
endif

clean:
	rm -rf build

-include $(OBJ:.o=.d) $(TESTOBJ:.o=.d) $(BENCHOBJ:.o=.d)
