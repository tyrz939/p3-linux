#!/usr/bin/env bash
set -euo pipefail

# Safely deploy freshly compiled bzImage + /lib/modules to target over SSH.
#
# Modes:
#   --kexec (default with make deploy-kexec):
#     1. Remount /boot rw, upload to /boot/bzImage.test (leaves known-good /boot/bzImage untouched!)
#     2. Sync /lib/modules (preserving previous kernel's modules dir if LOCALVERSION differs)
#     3. Remount /boot ro and trigger p3-kexec /boot/bzImage.test
#     4. Wait for SSH to come back with a NEW boot_id; if it does, promote bzImage.test -> bzImage
#        (backing up prior good bzImage -> bzImage.prev) and remount /boot ro.
#        If the new kernel panics, panic=10 oops=panic reboots through BIOS into the untouched bzImage!
#   --install (make deploy-kernel):
#     Upload directly to /boot/bzImage (backing up current -> bzImage.prev) and remount /boot ro.

HOST="${1:?Usage: $0 <host> [ssh-port=22] [--kexec|--install]}"
PORT="${2:-22}"
MODE="${3:---install}"

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
BZIMAGE="$REPO_DIR/output/images/bzImage"
MODULES_DIR="$REPO_DIR/output/target/lib/modules"

if [ ! -f "$BZIMAGE" ]; then
  echo "Kernel not built yet: $BZIMAGE" >&2
  exit 1
fi

SSH_OPTS=(-p "$PORT" -o StrictHostKeyChecking=accept-new -o ConnectTimeout=5 -o BatchMode=yes)
RSYNC_RSH="ssh -p ${PORT} -o StrictHostKeyChecking=accept-new -o BatchMode=yes"

if [ "$MODE" = "--kexec" ]; then
  OLD_BOOT_ID=$(ssh "${SSH_OPTS[@]}" "root@${HOST}" 'cat /proc/sys/kernel/random/boot_id')
  echo "==> Current target boot_id: $OLD_BOOT_ID"

  echo "==> Remounting /boot rw and uploading candidate kernel to /boot/bzImage.test..."
  ssh "${SSH_OPTS[@]}" "root@${HOST}" 'mount -o remount,rw /boot'
  rsync -av -e "$RSYNC_RSH" "$BZIMAGE" "root@${HOST}:/boot/bzImage.test"

  if [ -d "$MODULES_DIR" ]; then
    echo "==> Syncing /lib/modules (without deleting older kernel dirs)..."
    rsync -av -e "$RSYNC_RSH" "${MODULES_DIR}/" "root@${HOST}:/lib/modules/"
  fi

  ssh "${SSH_OPTS[@]}" "root@${HOST}" 'sync && mount -o remount,ro /boot'

  echo "==> Triggering fast kexec into /boot/bzImage.test (known-good /boot/bzImage untouched)..."
  ssh "${SSH_OPTS[@]}" "root@${HOST}" 'nohup sh -c "sleep 1; /usr/sbin/p3-kexec /boot/bzImage.test" >/dev/null 2>&1 &'

  echo "==> Waiting for target to return on SSH with a new boot_id..."
  sleep 3
  PROMOTED=0
  for i in $(seq 1 45); do
    NEW_BOOT_ID=$(ssh "${SSH_OPTS[@]}" "root@${HOST}" 'cat /proc/sys/kernel/random/boot_id' 2>/dev/null || true)
    if [ -n "$NEW_BOOT_ID" ] && [ "$NEW_BOOT_ID" != "$OLD_BOOT_ID" ]; then
      echo "==> Target came back online! New boot_id: $NEW_BOOT_ID"
      echo "==> Promoting /boot/bzImage.test -> /boot/bzImage (backup -> /boot/bzImage.prev)..."
      ssh "${SSH_OPTS[@]}" "root@${HOST}" 'sh -eu' <<'PROMOTE_EOF'
mount -o remount,rw /boot
if [ -f /boot/bzImage ]; then
  cp -f /boot/bzImage /boot/bzImage.prev
fi
mv -f /boot/bzImage.test /boot/bzImage
sync
mount -o remount,ro /boot
echo "Running: $(uname -a)"
PROMOTE_EOF
      PROMOTED=1
      break
    fi
    sleep 1
  done

  if [ "$PROMOTED" -ne 1 ]; then
    echo "ERROR: Target did not return with a new boot_id within 45s!" >&2
    echo "       /boot/bzImage was NOT overwritten; reboot/panic timeout restores known-good kernel." >&2
    exit 1
  fi
else
  echo "==> Deploying kernel directly to /boot/bzImage on root@${HOST}..."
  ssh "${SSH_OPTS[@]}" "root@${HOST}" 'mount -o remount,rw /boot && if [ -f /boot/bzImage ]; then cp -f /boot/bzImage /boot/bzImage.prev; fi'
  rsync -av -e "$RSYNC_RSH" "$BZIMAGE" "root@${HOST}:/boot/bzImage"
  if [ -d "$MODULES_DIR" ]; then
    echo "==> Syncing /lib/modules..."
    rsync -av -e "$RSYNC_RSH" "${MODULES_DIR}/" "root@${HOST}:/lib/modules/"
  fi
  ssh "${SSH_OPTS[@]}" "root@${HOST}" 'sync && mount -o remount,ro /boot'
  echo "==> Kernel installed to /boot/bzImage (remounted ro). Reboot or run p3-kexec to activate."
fi
