#!/usr/bin/env bash
set -euo pipefail

# Hardened interactive helper to flash output/images/p3-linux.img to an SSD connected to this PC.
# Usage: scripts/flash-ssd.sh /dev/sdX [--allow-internal]

DEV=""
ALLOW_INTERNAL=0
for arg in "$@"; do
  case "$arg" in
    --allow-internal) ALLOW_INTERNAL=1 ;;
    -*) echo "Unknown option: $arg" >&2; exit 1 ;;
    *) DEV="$arg" ;;
  esac
done

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
IMG="$REPO_DIR/output/images/p3-linux.img"

if [ ! -f "$IMG" ]; then
  echo "Image not found: $IMG (run 'make build' first)" >&2
  exit 1
fi

if [ -z "$DEV" ]; then
  echo "Usage: $0 /dev/sdX [--allow-internal]" >&2
  echo ""
  echo "Available disks:"
  lsblk -d -o NAME,TYPE,SIZE,TRAN,RM,MODEL,SERIAL
  exit 1
fi

if [ ! -b "$DEV" ]; then
  echo "Not a block device: $DEV" >&2
  exit 1
fi

# 1. Must be a whole disk, never a partition, zram, loop, or NVMe
DEV_TYPE=$(lsblk -dn -o TYPE "$DEV")
if [ "$DEV_TYPE" != "disk" ]; then
  echo "REFUSING: $DEV has TYPE='$DEV_TYPE' (must be a whole disk, not a partition)." >&2
  exit 1
fi

BASE_NAME=$(basename "$DEV")
case "$BASE_NAME" in
  nvme*|zram*|loop*|dm-*|md*)
    echo "REFUSING: $DEV ($BASE_NAME) is not a valid target disk for the P3 SSD." >&2
    exit 1
    ;;
esac

TRAN=$(lsblk -dn -o TRAN "$DEV" | tr -d ' ')
if [ "$ALLOW_INTERNAL" -ne 1 ] && [ "$TRAN" != "usb" ]; then
  echo "REFUSING: $DEV has transport '${TRAN:-unknown}' (expected 'usb')." >&2
  echo "If the P3 SSD is wired to an internal SATA port, re-run with --allow-internal." >&2
  exit 1
fi

# 2. Refuse any disk with mounted filesystems, swap, ZFS, LUKS, LVM, or RAID anywhere on it
MOUNTED=$(lsblk -nr -o MOUNTPOINTS "$DEV" 2>/dev/null | grep -v '^$' || true)
if [ -n "$MOUNTED" ]; then
  echo "REFUSING: $DEV has active mounts:" >&2
  echo "$MOUNTED" >&2
  echo "Unmount all partitions on $DEV first." >&2
  exit 1
fi

PROTECTED_FS=$(lsblk -nr -o FSTYPE "$DEV" | grep -iE '^(zfs_member|crypto_LUKS|LVM2_member|linux_raid_member|swap)$' || true)
if [ -n "$PROTECTED_FS" ]; then
  echo "REFUSING: $DEV contains protected volume signature(s): $PROTECTED_FS" >&2
  exit 1
fi

MODEL=$(lsblk -dn -o MODEL "$DEV" | xargs)
SERIAL=$(lsblk -dn -o SERIAL "$DEV" | xargs)
SIZE=$(lsblk -dn -o SIZE "$DEV" | xargs)
IMG_BYTES=$(stat -c '%s' "$IMG")
CONFIRM_TOKEN="${SERIAL:-FLASH-${BASE_NAME}}"

echo "============================================================"
echo "  TARGET DEVICE : $DEV"
echo "  MODEL         : ${MODEL:-unknown}"
echo "  SERIAL        : ${SERIAL:-<none>}"
echo "  SIZE / TRAN   : ${SIZE} / ${TRAN:-unknown}"
echo "  IMAGE FILE    : $IMG (${IMG_BYTES} bytes)"
echo "============================================================"
lsblk -o NAME,SIZE,FSTYPE,LABEL,MOUNTPOINTS "$DEV"
echo "============================================================"
echo "WARNING: ALL DATA ON $DEV WILL BE DESTROYED!"
read -r -p "Type '${CONFIRM_TOKEN}' exactly to proceed: " CONFIRM
if [ "$CONFIRM" != "$CONFIRM_TOKEN" ]; then
  echo "Aborted."
  exit 1
fi

echo "==> Writing $IMG to $DEV..."
sudo dd if="$IMG" of="$DEV" bs=4M status=progress conv=fsync
sync

echo "==> Verifying written bytes against $IMG..."
if sudo head -c "$IMG_BYTES" "$DEV" | cmp -s - "$IMG"; then
  echo "==> VERIFIED: byte-for-byte match!"
else
  echo "ERROR: Readback verification FAILED!" >&2
  exit 1
fi

echo "==> Done! Move the SSD to the ASUS TUSL2-C IDE-to-SATA adapter and boot."
echo "    After first boot, optionally run 'ssh root@<ip> p3-expand-root' to grow p2 (/) to the full SSD."
