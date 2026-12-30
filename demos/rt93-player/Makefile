# SPDX-License-Identifier: MIT
#
# RT // 93 console player
#
#   make            native build with made-up songs (src/mock_rt93.c), ./rt93-player
#   make CROSS=1    static Pentium III build with librt93, ./rt93-player-p3, audited for SSE2
#   make [CROSS=1] check     ... and run it, --validate, in both depths, with keys from a pipe;
#                   the Pentium III's under qemu-i386 -cpu pentium3
#
#   RT93     a checkout of RT // 93, for include/rt93.h
#   RT93_LIB its library, made by scripts/build-p3.sh --lib. Natively: none, unless given
#
# libcelsius is compiled from ../../celsius into build/; nothing outside of this directory is
# written.

ROOT	:= $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
TOP	:= $(abspath $(ROOT)/../..)
CEL	:= $(TOP)/celsius
RT93	?= $(abspath $(TOP)/../GitHub/tracker)
WARN	:= -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes -Wmissing-prototypes

ifeq ($(CROSS),1)
OUT	:= build/p3
BIN	:= rt93-player-p3
RT93_LIB ?= $(RT93)/target/librt93.a
PREFIX	?= $(TOP)/output/host/bin/i686-buildroot-linux-musl-
ARCH	:= -march=pentium3 -msse -mno-sse2 -mfpmath=sse -fno-pie -O2
CC	:= $(PREFIX)gcc
AR	:= $(PREFIX)ar
OBJDUMP	:= $(PREFIX)objdump
LDFLAGS	+= -static -no-pie
RUN	:= $(shell command -v qemu-i386-static || command -v qemu-i386) -cpu pentium3
else
OUT	:= build/native
BIN	:= rt93-player
RT93_LIB ?=
ARCH	?= -O2
RUN	:=
endif

CFLAGS	?= -g
FLAGS	:= -std=gnu11 $(ARCH) -fno-math-errno -fno-trapping-math -ffp-contract=off $(WARN) \
	   -I$(CEL)/include -I$(RT93)/include -MMD -MP $(CFLAGS)
WRAP	:= -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc

SRC	:= $(filter-out src/mock_rt93.c,$(wildcard src/*.c)) $(if $(RT93_LIB),,src/mock_rt93.c)
OBJ	:= $(SRC:src/%.c=$(OUT)/%.o)
CELOBJ	:= $(patsubst $(CEL)/src/%.c,$(OUT)/celsius/%.o,$(wildcard $(CEL)/src/*.c))
LIBCEL	:= $(OUT)/libcelsius.a
TRY	= $(RUN) ./$(BIN) --backend sw --audio null --validate

.PHONY: all audit check clean FORCE
.DEFAULT_GOAL := all

all: $(BIN) $(if $(filter 1,$(CROSS)),audit)

$(BIN): $(OBJ) $(LIBCEL) $(RT93_LIB) $(OUT)/linked-with
	$(CC) $(LDFLAGS) $(WRAP) -Wl,--gc-sections -o $@ $(OBJ) $(LIBCEL) $(RT93_LIB) -lpthread -lm

# Another library is another program, though no file is newer.
$(OUT)/linked-with: FORCE
	@mkdir -p $(@D)
	@echo '$(RT93_LIB)' | cmp -s - $@ || echo '$(RT93_LIB)' > $@

$(LIBCEL): $(CELOBJ)
	rm -f $@
	$(AR) rcs $@ $^

$(OUT)/%.o: src/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -c -o $@ $<

$(OUT)/celsius/%.o: $(CEL)/src/%.c Makefile
	@mkdir -p $(@D)
	$(CC) $(FLAGS) -I$(CEL)/src -c -o $@ $<

audit: $(BIN)
	OBJDUMP=$(OBJDUMP) $(CEL)/tests/audit-sse2.sh $<

check: all
	$(TRY) --frames 20 </dev/null
	$(TRY) --frames 20 --song 46 --bpp 16 --dump $(OUT)/check16.png </dev/null
	$(TRY) --frames 20 --song 7 --width 1024 --height 768 --dump $(OUT)/check1024.png </dev/null
	printf 'jj\r 1s+-]ln.\033[A\033[6~m' | $(TRY) --frames 20 --dump $(OUT)/keys.png

clean:
	rm -rf build rt93-player rt93-player-p3

-include $(OBJ:.o=.d) $(CELOBJ:.o=.d)
