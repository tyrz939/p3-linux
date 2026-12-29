#!/bin/sh
set -eu

BOARD_DIR="$(dirname "$0")"
GENIMAGE_CFG="$BOARD_DIR/genimage-bios.cfg"
GENIMAGE_TMP="${BUILD_DIR}/genimage.tmp"
EMPTY_ROOT="${BUILD_DIR}/genimage-empty-root"
BOOT_STAGE="${BUILD_DIR}/boot-part.tmp"

# 1. Build standalone 128 MB ext2 /boot partition (journal-free, sits at 1M..129M for BIOS LBA28 safety)
rm -rf "$BOOT_STAGE" "$BINARIES_DIR/boot.ext2"
mkdir -p "$BOOT_STAGE/grub"
cp -f "$BINARIES_DIR/bzImage" "$BOOT_STAGE/bzImage"
cp -f "$BINARIES_DIR/bzImage" "$BOOT_STAGE/bzImage.prev"
cp -f "$BOARD_DIR/grub-bios.cfg" "$BOOT_STAGE/grub/grub.cfg"
# Buildroot's i386-pc grub.img looks for (hd0,msdos1)/boot/grub/grub.cfg;
# symlink /boot -> . so both GRUB and Linux (mounted at /boot) see consistent paths.
ln -s . "$BOOT_STAGE/boot"

"${HOST_DIR}/sbin/mkfs.ext2" \
  -d "$BOOT_STAGE" \
  -L "P3BOOT" \
  -b 4096 \
  -m 0 \
  "$BINARIES_DIR/boot.ext2" 128M

rm -rf "$BOOT_STAGE"

# 2. Build raw bootable MBR + p1(/boot ext2) + p2(/ ext4) SSD disk image: output/images/p3-linux.img
rm -rf "$GENIMAGE_TMP" "$EMPTY_ROOT"
mkdir -p "$EMPTY_ROOT"
genimage \
  --rootpath "$EMPTY_ROOT" \
  --tmppath "$GENIMAGE_TMP" \
  --inputpath "$BINARIES_DIR" \
  --outputpath "$BINARIES_DIR" \
  --config "$GENIMAGE_CFG"
rm -rf "$GENIMAGE_TMP" "$EMPTY_ROOT"

# 3. Build bootable BIOS CD-R ISO (live RAM boot): output/images/p3-linux.iso
if command -v xorriso >/dev/null 2>&1 && [ -f "$BINARIES_DIR/rootfs.cpio.gz" ]; then
  ISO_TMP="${BUILD_DIR}/iso.tmp"
  rm -rf "$ISO_TMP"
  mkdir -p "$ISO_TMP/boot/grub"

  cp -f "$BINARIES_DIR/bzImage" "$ISO_TMP/boot/bzImage"
  cp -f "$BINARIES_DIR/rootfs.cpio.gz" "$ISO_TMP/boot/rootfs.cpio.gz"
  cp -f "$BOARD_DIR/grub-iso.cfg" "$ISO_TMP/boot/grub/grub.cfg"

  "${HOST_DIR}/bin/grub-mkimage" \
    -d "$TARGET_DIR/lib/grub/i386-pc" \
    -O i386-pc \
    -o "$ISO_TMP/core.img" \
    -p "(cd)/boot/grub" \
    biosdisk iso9660 normal configfile linux serial terminal

  cat "$TARGET_DIR/lib/grub/i386-pc/cdboot.img" "$ISO_TMP/core.img" > "$ISO_TMP/boot/grub/eltorito.img"
  rm -f "$ISO_TMP/core.img"

  xorriso -as mkisofs \
    -R -J \
    -V "P3_LINUX" \
    -b boot/grub/eltorito.img \
    -no-emul-boot \
    -boot-load-size 4 \
    -boot-info-table \
    -o "$BINARIES_DIR/p3-linux.iso" \
    "$ISO_TMP"

  rm -rf "$ISO_TMP"
fi

echo "=== Build outputs ==="
ls -lh "$BINARIES_DIR/p3-linux.img" "$BINARIES_DIR/p3-linux.iso" "$BINARIES_DIR/boot.ext2" "$BINARIES_DIR/bzImage" 2>/dev/null || true
