#!/usr/bin/env bash
set -euo pipefail

# Cross-compile an out-of-tree kernel module inside the Buildroot environment.
# Usage: build-module.sh <module-dir-relative-to-repo>

MOD_DIR="${1:?Usage: $0 <module-dir>}"
KDIR="$(ls -dt /work/output/build/linux-[0-9]* 2>/dev/null | grep -v 'linux-headers' | head -n 1 || true)"
CROSS="/work/output/host/bin/i686-buildroot-linux-musl-"

if [ -z "$KDIR" ] || [ ! -d "$KDIR" ]; then
  echo "Kernel build directory not found in /work/output/build/. Run 'make build' first." >&2
  exit 1
fi

echo "==> Cross-compiling module in /work/${MOD_DIR}"
echo "    ARCH=i386 CROSS_COMPILE=${CROSS} KDIR=${KDIR}"

make -C "$KDIR" \
  ARCH=i386 \
  CROSS_COMPILE="$CROSS" \
  M="/work/${MOD_DIR}" \
  modules

ls -lh "/work/${MOD_DIR}"/*.ko
