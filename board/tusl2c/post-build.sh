#!/bin/sh
set -eu

TARGET_DIR="$1"
BOARD_DIR="$(dirname "$0")"
REPO_DIR="$(cd "$BOARD_DIR/../.." && pwd)"

# 1. Copy GRUB2 stage1 boot.img for genimage; /boot contents are packed into boot.ext2 in post-image.sh
cp -f "$TARGET_DIR/lib/grub/i386-pc/boot.img" "$BINARIES_DIR/boot.img"
mkdir -p "$TARGET_DIR/boot"
rm -f "$TARGET_DIR/boot/bzImage" "$TARGET_DIR/boot/bzImage.prev"

# 2. Add serial console getty (COM1 / QEMU -nographic) alongside tty1
if [ -f "$TARGET_DIR/etc/inittab" ] && ! grep -q '^ttyS0::' "$TARGET_DIR/etc/inittab"; then
  echo 'ttyS0::respawn:/sbin/getty -L ttyS0 115200 vt100' >> "$TARGET_DIR/etc/inittab"
fi

# 3. Persist dev SSH host key across flashes/ISO/VM runs (gitignored in repo root)
HOST_KEY="$REPO_DIR/.ssh_host_ed25519_key"
if [ ! -f "$HOST_KEY" ]; then
  ssh-keygen -q -t ed25519 -N "" -f "$HOST_KEY"
fi
mkdir -p "$TARGET_DIR/etc/ssh"
cp -f "$HOST_KEY" "$TARGET_DIR/etc/ssh/ssh_host_ed25519_key"
cp -f "${HOST_KEY}.pub" "$TARGET_DIR/etc/ssh/ssh_host_ed25519_key.pub"
chmod 600 "$TARGET_DIR/etc/ssh/ssh_host_ed25519_key"
chmod 644 "$TARGET_DIR/etc/ssh/ssh_host_ed25519_key.pub"

# 4. Bake host SSH public key into /root/.ssh/authorized_keys if provided
if [ -s "$REPO_DIR/.ssh_authorized_keys" ]; then
  mkdir -p "$TARGET_DIR/root/.ssh"
  cp -f "$REPO_DIR/.ssh_authorized_keys" "$TARGET_DIR/root/.ssh/authorized_keys"
  chmod 700 "$TARGET_DIR/root/.ssh"
  chmod 600 "$TARGET_DIR/root/.ssh/authorized_keys"
fi

# 5. Install out-of-tree nv11drm.ko and P3Mark 2001 binary when built
KVER=$(ls -1 "$TARGET_DIR/lib/modules" 2>/dev/null | head -n 1 || true)
if [ -n "$KVER" ] && [ -f "$REPO_DIR/drivers/nv11drm/nv11drm.ko" ]; then
  mkdir -p "$TARGET_DIR/lib/modules/$KVER/extra"
  cp -f "$REPO_DIR/drivers/nv11drm/nv11drm.ko" "$TARGET_DIR/lib/modules/$KVER/extra/nv11drm.ko"
  if [ -x "${HOST_DIR}/sbin/depmod" ]; then
    "${HOST_DIR}/sbin/depmod" -a -b "$TARGET_DIR" "$KVER"
  fi
fi

if [ -f "$REPO_DIR/demos/p3mark/p3mark-p3" ]; then
  mkdir -p "$TARGET_DIR/usr/bin"
  cp -f "$REPO_DIR/demos/p3mark/p3mark-p3" "$TARGET_DIR/usr/bin/p3mark"
  chmod 755 "$TARGET_DIR/usr/bin/p3mark"
fi

# 6. Ensure executable bits on overlay init scripts & /usr/sbin helpers
chmod +x "$TARGET_DIR/etc/init.d/S01remount-noatime"
chmod +x "$TARGET_DIR/etc/init.d/S99p3-ready"
chmod +x "$TARGET_DIR/usr/sbin/p3-"*
