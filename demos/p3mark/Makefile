# SPDX-License-Identifier: MIT
#
# P3Mark 2001
#
#   make            native build, ./p3mark
#   make test       unit tests and a scene in a mode with an odd half width
#   make run        render all scenes into renders/ with every check enabled
#   make CROSS=1    static Pentium III build, ./p3mark-p3, audited for SSE2
#   make CROSS=1 check   ... and the tests and a quick run under qemu-i386 -cpu pentium3
#
# libcelsius is compiled from ../../celsius into this directory's build/, so
# nothing outside of demos/p3mark is written. The cross compiler expects to run
# in the builder container with the project at /work; CROSS=1 starts it itself.

ROOT	:= $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
TOP	:= $(abspath $(ROOT)/../..)
CEL	:= $(TOP)/celsius
WARN	:= -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes -Wmissing-prototypes

ifeq ($(CROSS),1)
OUT	:= build/p3
BIN	:= p3mark-p3
PREFIX	:= $(TOP)/output/host/bin/i686-buildroot-linux-musl-
ARCH	:= -march=pentium3 -msse -mno-sse2 -mfpmath=sse -fno-pie -O2
CC	:= $(PREFIX)gcc
OBJDUMP	:= $(PREFIX)objdump
LDFLAGS	+= -static -no-pie
QEMU	:= $(shell command -v qemu-i386-static || command -v qemu-i386)
else
OUT	:= build/native
BIN	:= p3mark
ARCH	?= -O3
OBJDUMP	:= objdump
endif

CFLAGS	?= -g
# As in libcelsius: no errno from libm, no fused multiply-adds.
FLAGS	:= -std=gnu11 $(ARCH) -fno-math-errno -fno-trapping-math -ffp-contract=off $(WARN) \
	   -I$(CEL)/include -MMD -MP $(CFLAGS)
WRAP	:= -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc

SRC	:= $(wildcard src/*.c)
CELSRC	:= $(wildcard $(CEL)/src/*.c)
OBJ	:= $(SRC:src/%.c=$(OUT)/%.o)
CELOBJ	:= $(CELSRC:$(CEL)/src/%.c=$(OUT)/celsius/%.o)
TEST	:= $(OUT)/test_dxt
ODD	:= --backend sw --strict-hw --validate --scene 1 --width 642

.PHONY: all audit check run test clean
.DEFAULT_GOAL := all

ifeq ($(CROSS)$(wildcard /work/output/host),1)
# ------------------------------------------------ outside the container
IMAGE	?= p3-linux-builder:latest
USERID	= $(if $(findstring rootless,$(shell docker info -f '{{.SecurityOptions}}')),,-u \
	  $(shell id -u):$(shell id -g))

# What the container builds it from. After "all", which writes the same objects.
$(TEST): tests/test_dxt.c Makefile $(SRC) $(wildcard src/*.h) $(CELSRC) \
	 $(wildcard $(CEL)/src/*.h $(CEL)/include/celsius/*.h) | all

all audit $(TEST):
	docker run --rm $(USERID) -v "$(ROOT):/work/demos/p3mark" -v "$(CEL):/work/celsius:ro" \
		-v "$(TOP)/output:/work/output:ro" -w /work/demos/p3mark $(IMAGE) \
		$(MAKE) CROSS=1 $@
test: all $(TEST)
	$(QEMU) -cpu pentium3 ./$(TEST)
	$(QEMU) -cpu pentium3 ./$(BIN) $(ODD) --height 480
check: test
	$(QEMU) -cpu pentium3 ./$(BIN) --backend sw --strict-hw --validate --width 160 --height 120
else
# ---------------------------------------------------------- real build
all: $(BIN) $(if $(CROSS),audit)

$(TEST): $(OUT)/test_dxt.o $(filter-out %/main.o,$(OBJ)) $(CELOBJ)
	$(CC) $(LDFLAGS) -o $@ $^ -lm

$(OUT)/test_dxt.o: tests/test_dxt.c Makefile
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -c -o $@ $<

$(BIN): $(OBJ) $(CELOBJ)
	$(CC) $(LDFLAGS) $(WRAP) -o $@ $^ -lm

$(OUT)/%.o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -c -o $@ $<

$(OUT)/celsius/%.o: $(CEL)/src/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -I$(CEL)/src -c -o $@ $<

audit: $(BIN)
	OBJDUMP=$(OBJDUMP) $(CEL)/tests/audit-sse2.sh $<

test: $(BIN) $(TEST)
	./$(TEST)
	./$(BIN) $(ODD) --height 480

check run: $(BIN)
	./$(BIN) --backend sw --strict-hw --validate --hud --dump renders
endif

clean:
	rm -rf build p3mark p3mark-p3

-include $(OUT)/test_dxt.d $(OBJ:.o=.d) $(CELOBJ:.o=.d)
