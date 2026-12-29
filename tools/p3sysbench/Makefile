CC      ?= gcc
CFLAGS  := -O3 -Wall -Wextra -std=gnu11
LDFLAGS := -lm -lrt

# Cross-compile for Pentium III-S (Tualatin, MMX + SSE1, strictly NO SSE2)
CROSS   ?= 0
ifeq ($(CROSS),1)
  REPO_DIR := $(abspath ../..)
  DOCKER_RUN = docker run --rm -v "$(REPO_DIR):/work" -w /work/tools/p3sysbench p3-linux-builder:latest
  OUT := p3sysbench-p3
else
  OUT := p3sysbench
endif

.PHONY: all clean audit

all: $(OUT)

p3sysbench: p3sysbench.c
	$(CC) $(CFLAGS) -I../../drivers/nv11drm -o $@ $< $(LDFLAGS)

p3sysbench-p3: p3sysbench.c
	$(DOCKER_RUN) /work/output/host/bin/i686-buildroot-linux-musl-gcc \
		-O3 -march=pentium3 -mtune=pentium3 -mno-sse2 -mfpmath=sse -fno-pie -no-pie \
		-Wall -Wextra -std=gnu11 \
		-I/work/drivers/nv11drm -o /work/tools/p3sysbench/$@ /work/tools/p3sysbench/$< -lm -lrt
	@echo "==> Auditing $@ for SSE2..."
	$(DOCKER_RUN) env OBJDUMP=/work/output/host/bin/i686-buildroot-linux-musl-objdump \
		/work/celsius/tests/audit-sse2.sh /work/tools/p3sysbench/$@

clean:
	rm -f p3sysbench p3sysbench-p3
