# p3-linux

Ultra-lean, Buildroot-based Linux engineered specifically for:
- **CPU:** Intel Pentium III / Celeron Tualatin 1.4 GHz (`-march=pentium3`, MMX + SSE1, strictly **no SSE2**)
- **Motherboard:** ASUS TUSL2-C (Intel 815EP B-step + ICH2, 512 MB SDRAM max, Legacy BIOS)
- **Storage:** SSD on IDE-to-SATA adapter (`ata_piix`)
- **Network:** Realtek RTL8169 PCI Gigabit Ethernet (`r8169` + `rtl_nic` firmware, `8139too`/`8139cp` fallback)
- **GPU:** NVIDIA GeForce2 MX (NV11) — clean VGA/VESA console by default with `nouveau` and `rivafb` modular and blacklisted via real `kmod` for safe headless bring-up and custom GF2 driver development

## Disk Layout & Boot Safety

The ASUS TUSL2-C BIOS (2001) does **not** natively support USB-HDD/USB-ZIP boot (only Floppy, IDE HDD, ATAPI CD-ROM, and LAN). `make build` produces both:
1. `output/images/p3-linux.img` — Bootable MBR raw disk image ready to flash directly onto the SSD from this PC:
   - **Partition 1 (`PARTUUID=50335455-01`, `P3BOOT`):** 128 MB `ext2` `/boot`, mounted **read-only** by default. Sits at 1 MiB–129 MiB so BIOS never hits 128 GiB LBA28 limits even after expanding root, and avoids ext4 journal corruption across hard resets during GPU driver crashes.
   - **Partition 2 (`PARTUUID=50335455-02`, `P3ROOT`):** `ext4` (4 KB blocks, `noatime`) root filesystem. Expandable online with `p3-expand-root`.
2. `output/images/p3-linux.iso` — Bootable BIOS live CD-R ISO (boots directly into RAM for non-destructive hardware probing before touching the SSD).

## Quickstart

```bash
# 1. Build the reproducible Buildroot + QEMU Docker container (once)
make docker-build

# 2. Build toolchain, P3 Linux 6.12 LTS kernel, musl rootfs, SSD image & ISO
make build

# 3. Run full automated verification (static objdump SSE2 scan, SSD image, kexec, netconsole, blacklist, module, live ISO)
make test

# 4. Flash to the SSD connected to this machine (USB adapter; add --allow-internal for internal SATA)
make flash-ssd DEV=/dev/sdX
```

## First Boot on Real ASUS TUSL2-C Hardware

1. In BIOS, set **Halt On** to ignore keyboard errors if running headless.
2. Check `dmesg` for IDE UDMA mode: an IDE-to-SATA adapter plugged straight into the header can sometimes be detected as a 40-wire cable (UDMA/33); if cabling is solid, test `libata.force=1:80c`.
3. On boot, VGA (`tty1`) and COM1 (`ttyS0`, 115200 8N1) print the DHCP IP (or `169.254.3.3/16` link-local fallback if no DHCP server responds).
4. SSH uses your pre-baked `~/.ssh/id_ed25519.pub` key (`PermitRootLogin prohibit-password`; console-only password is `p3`). Persistent dev SSH host keys are baked across rebuilds.
5. Expand partition 2 to fill the SSD: `ssh root@<ip> p3-expand-root`.

## Remote Kernel & GeForce2 MX (NV11) Driver Dev Loop

```bash
# Fast incremental kernel rebuild + safe kexec-then-promote deploy
# Uploads to /boot/bzImage.test, kexecs, and promotes to /boot/bzImage ONLY once SSH returns
# with a new boot_id. If a new kernel panics, panic=10 oops=panic reboots back into the good kernel.
make kernel
make deploy-kexec HOST=<p3-ip>

# Cross-compile, install, depmod & modprobe an out-of-tree module
make deploy-mod HOST=<p3-ip> MODULE=drivers/p3_nv11_probe

# Capture live kernel dmesg / oopses over UDP if a GPU driver hangs the display
make netconsole-listen
# (and on the P3): p3-netconsole <dev-host-ip> 6666
```

### Hardware Notes for Future NV11 Driver Work
- **PAT is disabled on Pentium III:** Linux disables Page Attribute Table (PAT) on this CPU family due to a Pentium III erratum (`arch/x86/kernel/cpu/intel.c`). Use MTRR write-combining via `arch_phys_wc_add()` rather than relying on `ioremap_wc()` alone for framebuffer performance.
- **MMIO tracing included:** `CONFIG_FTRACE=y`, `CONFIG_MMIOTRACE=y`, `CONFIG_DYNAMIC_DEBUG=y`, `CONFIG_X86_MSR=y`, `CONFIG_DRM_NOUVEAU=m`, and `CONFIG_FB_RIVA=m` are enabled so you can trace reference NV11 register sequences directly from `nouveau` or `rivafb` before loading your own driver.
