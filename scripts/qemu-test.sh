#!/usr/bin/env bash
set -euo pipefail

IMG="/work/output/images/p3-linux.img"
ISO="/work/output/images/p3-linux.iso"
SSH_PORT="${QEMU_SSH_PORT:-2222}"
LOG_IMG="/tmp/p3-qemu-img.log"
LOG_ISO="/tmp/p3-qemu-iso.log"

if [ ! -f "$IMG" ]; then
  echo "Disk image not found: $IMG" >&2
  exit 1
fi

# 1. Static objdump ISA audit for SSE2 leakage
/work/scripts/check-no-sse2.sh

SSH_COMMON_OPTS=(
  -o StrictHostKeyChecking=no
  -o UserKnownHostsFile=/dev/null
  -o ConnectTimeout=5
  -o BatchMode=yes
)

if [ -f "/root/.test_id_ed25519" ]; then
  SSH_COMMON_OPTS+=(-i /root/.test_id_ed25519)
fi

SSH_OPTS=("${SSH_COMMON_OPTS[@]}" -p "$SSH_PORT")
SCP_OPTS=("${SSH_COMMON_OPTS[@]}" -P "$SSH_PORT")

QEMU_PID=""
TEST_IMG="/tmp/p3-linux-test.img"

cleanup() {
  if [ -n "${QEMU_PID:-}" ] && kill -0 "$QEMU_PID" 2>/dev/null; then
    kill "$QEMU_PID" 2>/dev/null || true
    wait "$QEMU_PID" 2>/dev/null || true
  fi
  rm -f "$TEST_IMG"
}
trap cleanup EXIT

wait_for_ssh() {
  local log_file="$1"
  local prev_boot_id="${2:-}"
  for _ in $(seq 1 60); do
    if ! kill -0 "$QEMU_PID" 2>/dev/null; then
      echo "ERROR: QEMU exited prematurely! Serial log:" >&2
      cat "$log_file" >&2 || true
      return 1
    fi
    if [ -f "$log_file" ] && grep -qiE 'Kernel panic|Oops:' "$log_file"; then
      echo "ERROR: Kernel panic/Oops detected during boot! Serial log:" >&2
      tail -n 60 "$log_file" >&2 || true
      return 1
    fi
    local bid
    bid=$(timeout 5 ssh "${SSH_OPTS[@]}" root@127.0.0.1 "cat /proc/sys/kernel/random/boot_id" 2>/dev/null || true)
    if [ -n "$bid" ] && [ "$bid" != "$prev_boot_id" ]; then
      echo "$bid"
      return 0
    fi
    sleep 1
  done
  echo "ERROR: Timed out waiting for SSH! Serial log:" >&2
  cat "$log_file" >&2 || true
  return 1
}

# ==============================================================================
# PART A: Boot SSD Disk Image (p3-linux.img)
# ==============================================================================
cp -f "$IMG" "$TEST_IMG"
rm -f "$LOG_IMG"

echo "==> [IMG] Starting QEMU (-cpu pentium3 -m 512 -machine pc)..."
qemu-system-i386 \
  -machine pc \
  -cpu pentium3 \
  -m 512 \
  -nographic \
  -monitor none \
  -serial "file:${LOG_IMG}" \
  -drive "file=${TEST_IMG},format=raw,if=ide" \
  -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:${SSH_PORT}-:22" \
  -device e1000,netdev=net0 &
QEMU_PID=$!

echo "==> [IMG] Waiting for SSH on 127.0.0.1:${SSH_PORT}..."
BOOT_ID_1=$(wait_for_ssh "$LOG_IMG")
echo "==> [IMG] SSH connected! boot_id=${BOOT_ID_1}"

ssh "${SSH_OPTS[@]}" root@127.0.0.1 'sh -eu' <<'REMOTE_EOF'
echo "--- uname ---"
uname -a
uname -m | grep -q '^i686$'
if uname -v | grep -q 'SMP'; then
  echo "FAIL: Kernel unexpectedly has SMP enabled!" >&2
  exit 1
fi

echo "--- memory footprint ---"
free -m

echo "--- mounts & block size ---"
mount | grep -E ' on / | on /boot |configfs|debugfs'
# Verify / is noatime and /boot is ext2 ro
mount | grep -q ' on / type ext4 (rw,noatime'
mount | grep -q ' on /boot type ext2 (ro,'
# Verify 4096-byte ext4 blocks on /
BS=$(dumpe2fs -h /dev/sda2 2>/dev/null | awk '/^Block size:/ {print $3}')
echo "Root filesystem block size: ${BS} bytes"
[ "$BS" = "4096" ] || { echo "FAIL: Expected 4096-byte ext4 blocks, got $BS" >&2; exit 1; }

echo "--- cmdline ---"
cat /proc/cmdline
grep -q 'panic=10' /proc/cmdline
grep -q 'nokaslr' /proc/cmdline

echo "--- tool checks (default non-login SSH PATH) ---"
for tool in rsync kexec lspci ethtool hdparm strace gdbserver tmux modprobe depmod sfdisk resize2fs i2cdetect chronyd p3-kexec p3-netconsole p3-expand-root; do
  command -v "$tool" >/dev/null || { echo "FAIL: missing tool $tool on PATH=$PATH" >&2; exit 1; }
done
# Ensure real kmod modprobe (not BusyBox)
modprobe --version | grep -qi 'kmod' || { echo "FAIL: modprobe is not real kmod!" >&2; exit 1; }
echo "All required tools present (real kmod verified)."

echo "--- NV11 modalias blacklist check (simulates S10mdev on real GF2 MX) ---"
modprobe -abq 'pci:v000010DEd00000110sv00000000sd00000000bc03sc00i00' || true
if lsmod | grep -qE '^(nouveau|rivafb|nv11drm) '; then
  echo "FAIL: nouveau, rivafb, or nv11drm loaded despite blacklist!" >&2
  lsmod >&2
  exit 1
fi
modinfo nv11drm >/dev/null || { echo "FAIL: nv11drm.ko not installed in /lib/modules!" >&2; exit 1; }
echo "PASS: nouveau, rivafb & nv11drm cleanly blocked by real kmod blacklist; nv11drm.ko installed."

echo "--- p3mark live P3 VM smoke test ---"
command -v p3mark >/dev/null || { echo "FAIL: /usr/bin/p3mark missing!" >&2; exit 1; }
p3mark --backend sw --scene 1 --width 160 --height 120 --frames 1 --strict-hw --validate --no-hud
echo "PASS: p3mark executed cleanly inside P3 VM with 0 validator issues."

echo "--- p3-netconsole check ---"
p3-netconsole 10.0.2.2 6666
[ "$(cat /sys/kernel/config/netconsole/p3dev/enabled)" = "1" ] || { echo "FAIL: netconsole not enabled!" >&2; exit 1; }
echo 0 > /sys/kernel/config/netconsole/p3dev/enabled
rmdir /sys/kernel/config/netconsole/p3dev
echo "PASS: p3-netconsole configured & cleaned up."
REMOTE_EOF

# Test out-of-tree kernel module deployment
MOD_KO="/work/drivers/p3_nv11_probe/p3_nv11_probe.ko"
if [ -f "$MOD_KO" ]; then
  echo "==> [IMG] Testing out-of-tree module deploy + insmod + rmmod..."
  scp -q -O "${SCP_OPTS[@]}" "$MOD_KO" root@127.0.0.1:/tmp/p3_nv11_probe.ko
  ssh "${SSH_OPTS[@]}" root@127.0.0.1 'sh -eu' <<'MOD_EOF'
insmod /tmp/p3_nv11_probe.ko
dmesg | grep p3_nv11_probe | tail -n 5
rmmod p3_nv11_probe
dmesg | grep p3_nv11_probe | tail -n 2
MOD_EOF
fi

# Test real live p3-kexec reboot & clean filesystem remount
echo "==> [IMG] Testing real live p3-kexec /boot/bzImage..."
ssh "${SSH_OPTS[@]}" root@127.0.0.1 'nohup sh -c "sleep 1; p3-kexec /boot/bzImage" >/dev/null 2>&1 &'
sleep 3
BOOT_ID_2=$(wait_for_ssh "$LOG_IMG" "$BOOT_ID_1")
echo "==> [IMG] kexec reboot succeeded! New boot_id=${BOOT_ID_2}"

ssh "${SSH_OPTS[@]}" root@127.0.0.1 'sh -eu' <<'KEXEC_CHECK_EOF'
if dmesg | grep -qi 'recovery complete'; then
  echo "FAIL: ext4 required journal recovery after p3-kexec!" >&2
  dmesg | grep -i ext4 >&2
  exit 1
fi
echo "PASS: Clean ext4 mount after kexec (zero journal recovery)."
KEXEC_CHECK_EOF

echo "==> [IMG] Powering off VM cleanly..."
ssh "${SSH_OPTS[@]}" root@127.0.0.1 "poweroff" || true
wait "$QEMU_PID" || true
QEMU_PID=""

if grep -iE 'invalid opcode|SIGILL|Kernel panic|Oops:' "$LOG_IMG"; then
  echo "FAIL: Detected kernel error or SIGILL in disk image boot log!" >&2
  exit 1
fi

# ==============================================================================
# PART B: Boot Live BIOS CD-R ISO (p3-linux.iso)
# ==============================================================================
if [ -f "$ISO" ]; then
  rm -f "$LOG_ISO"
  echo "==> [ISO] Starting QEMU live BIOS CD-R boot..."
  qemu-system-i386 \
    -machine pc \
    -cpu pentium3 \
    -m 512 \
    -nographic \
    -monitor none \
    -serial "file:${LOG_ISO}" \
    -cdrom "$ISO" \
    -boot d \
    -netdev "user,id=net0,hostfwd=tcp:127.0.0.1:${SSH_PORT}-:22" \
    -device e1000,netdev=net0 &
  QEMU_PID=$!

  echo "==> [ISO] Waiting for SSH on 127.0.0.1:${SSH_PORT}..."
  ISO_BOOT_ID=$(wait_for_ssh "$LOG_ISO")
  echo "==> [ISO] SSH connected! boot_id=${ISO_BOOT_ID}"

  ssh "${SSH_OPTS[@]}" root@127.0.0.1 'sh -eu' <<'ISO_EOF'
modprobe -abq 'pci:v000010DEd00000110sv00000000sd00000000bc03sc00i00' || true
if lsmod | grep -qE '^(nouveau|rivafb) '; then
  echo "FAIL: nouveau/rivafb loaded on live ISO!" >&2
  exit 1
fi
if p3-kexec /boot/bzImage 2>/dev/null; then
  echo "FAIL: p3-kexec should refuse on live RAM rootfs!" >&2
  exit 1
fi
echo "PASS: Live ISO blacklist & p3-kexec safeguard verified."
ISO_EOF

  ssh "${SSH_OPTS[@]}" root@127.0.0.1 "poweroff" || true
  wait "$QEMU_PID" || true
  QEMU_PID=""

  if grep -iE 'invalid opcode|SIGILL|Kernel panic|Oops:' "$LOG_ISO"; then
    echo "FAIL: Detected kernel error or SIGILL in ISO boot log!" >&2
    exit 1
  fi
fi

echo "==> ALL TESTS PASSED (static SSE2 audit, SSD image, kexec, netconsole, blacklist, module, live ISO)!"
