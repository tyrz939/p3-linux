#!/usr/bin/env bash
set -euo pipefail

MODE="${1:-img}"
IMG="/work/output/images/p3-linux.img"
ISO="/work/output/images/p3-linux.iso"
SSH_PORT="${QEMU_SSH_PORT:-2222}"

COMMON_ARGS=(
  -machine pc
  -cpu pentium3
  -m 512
  -nographic
  -netdev "user,id=net0,hostfwd=tcp::${SSH_PORT}-:22"
  -device e1000,netdev=net0
)

if [ "$MODE" = "iso" ]; then
  if [ ! -f "$ISO" ]; then
    echo "ISO not found: $ISO (run 'make build' first)" >&2
    exit 1
  fi
  echo "Booting p3-linux.iso in QEMU (Pentium III, 512MB RAM, SSH on localhost:${SSH_PORT})"
  echo "Exit QEMU with: Ctrl-A then X"
  exec qemu-system-i386 "${COMMON_ARGS[@]}" -cdrom "$ISO" -boot d
else
  if [ ! -f "$IMG" ]; then
    echo "Disk image not found: $IMG (run 'make build' first)" >&2
    exit 1
  fi
  # Copy to a temporary overlay so interactive runs don't dirty the release image
  RUN_IMG="/tmp/p3-linux-run.img"
  cp -f "$IMG" "$RUN_IMG"
  echo "Booting p3-linux.img in QEMU (Pentium III, 512MB RAM, SSH on localhost:${SSH_PORT})"
  echo "Exit QEMU with: Ctrl-A then X"
  exec qemu-system-i386 "${COMMON_ARGS[@]}" -drive "file=${RUN_IMG},format=raw,if=ide"
fi
