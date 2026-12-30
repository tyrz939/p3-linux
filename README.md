# p3-linux

Ultra-lean, console-grade Buildroot Linux 6.12 LTS distribution, **from-scratch NVIDIA GeForce2 MX (NV11) Linux DRM/KMS driver (`nv11drm.ko`)**, **zero-syscall custom 3D API (`libcelsius`)**, **3DMark2001-inspired demoscene benchmark (`p3mark`)**, and bare-metal hardware characterization suite built specifically for a real 2001 Pentium III-S retro rig.

![P3Mark 2001 real GeForce2 MX 400 hardware renders](demos/p3mark/renders-hw/p3mark_showcase_2x2.png)

## Verified Target Hardware

| Subsystem | Verified Silicon & Measured Configuration |
|---|---|
| **CPU** | Intel Pentium III-S 1400 MHz Tualatin (`family 6 model 11 stepping 4`, **512 KB full-speed 8-way L2** with DPL hardware prefetcher), running at **1470.2 MHz** (`10.5 × 140 MHz` FSB, `-march=pentium3`, MMX + SSE1, strictly **0 SSE2**) |
| **Motherboard** | ASUS TUSL2-C (Intel 82815EP B-step + ICH2, Legacy BIOS, `iTCO_wdt` watchdog) |
| **RAM** | **512 MiB PC140 SDRAM** at tight **`CL2-2-2`** timings (`DRAMT 0x53 = 0x2f`; **1,053.6 MiB/s** / 98.6% FSB peak sustained reads) |
| **GPU** | LeadTek NVIDIA GeForce2 MX 400 (`10de:0110` rev `b2`, NV11 Celsius `0x0096`, **64 MiB 128-bit SDR @ 2.27 GB/s**, **70 MHz AGP 4×** 64 MiB aperture, MTRR write-combining) |
| **Audio** | Creative Sound Blaster Audigy 1 ES `[SB0160]` (`1102:0004` rev `03`, `snd-emu10k1` with 32 hardware-mixed PCM substreams & 1,024-instruction FX8010 DSP) |
| **Storage** | Samsung SSD 860 EVO 250 GB on ICH2 IDE-to-SATA (`ata_piix`, **`UDMA/100`**, **84.8 MiB/s** at 1.4% CPU, 5,499 random 4K read IOPS) |
| **Network** | Realtek RTL8169 PCI Gigabit (`r8169`, **594 Mbps TX / 566 Mbps RX** on 35 MHz PCI) |
| **Footprint** | ~14 MiB RAM used at idle (~477 MiB available), `tsc` clocksource (**91 ns** `clock_gettime`), **10.1 µs p99** `SCHED_FIFO` timer jitter |

---

## Real-Hardware GeForce2 MX 400 Benchmark (`p3mark --present`)

Measured live on the physical NV11 GeForce2 MX 400 over `nv11drm.ko` KMS scanout (`pgraph 0 pfifo 0 resets 0`, **0.38–1.51 ms/frame** P3-S CPU time, **0** per-frame heap allocations):

| Mode | S1 Water Temple | S2 DOT3 + Shadows | S3 Chrome | S4 Portal | **P3Mark Score** |
|---|---:|---:|---:|---:|---:|
| **640×480×32** (vsync off) | **67.7 FPS** | **40.3 FPS** | **79.0 FPS** | **53.6 FPS** | **5830** |
| **640×480×32 `--vsync`** (pipelined) | **60.0 FPS** | **40.2 FPS** | **60.0 FPS** | **53.6 FPS** | **5278** |
| **800×600×32** (vsync off) | **51.4 FPS** | **27.0 FPS** | **63.8 FPS** | **37.6 FPS** | **4271** |
| **1024×768×32** (vsync off) | **35.8 FPS** | **16.8 FPS** | **46.3 FPS** | **24.4 FPS** | **2869** |
| **640×480×16** *(no stencil)* | **81.3 FPS** | **67.3 FPS** | **91.2 FPS** | **69.9 FPS** | **7683** |

## Repository Structure & Documentation

- [`drivers/nv11drm/`](drivers/nv11drm/) — From-scratch Linux 6.12 DRM/KMS driver (`nv11drm.ko`, Dual MIT/GPL-2.0): dual-pool `VRAM_LOW`/`VRAM_HIGH` allocator, 8 hardware tile regions, AGP 4× + 128 MiB PCI GART fallback, zero-syscall USERD doorbell submission, GPU progress watchdog, and native VGA CRT KMS scanout with I2C DDC EDID and VGA text-console restoration.
- [`celsius/`](celsius/) — Zero-syscall `libcelsius` NV11 `0x0096` graphics library (MIT): exact Celsius method encoder, Register Combiners, baked state objects, pipelined triple-buffered KMS presentation, `nv11drm`/`nouveau`/software reference backends, and 15,600+ unit tests.
- [`demos/p3mark/`](demos/p3mark/) — 4-scene 3DMark2001-style benchmark & showcase (procedural DXT1/DXT5 encoder, `w=7` vertex-cache strips, Register Combiner DOT3 diffuse+gloss, stencil shadow volumes, cube-map chrome, projective light cookies).
- [`demos/rt93-player/`](demos/rt93-player/) — Locked **60.0 FPS** `libcelsius` + `evdev` console music player UI for [RT // 93](https://github.com/tyrz939/tracker) (`p3-port` branch): drives all 48 procedural synth tracker songs with **Sound Blaster Audigy FX8010 hardware DSP offload** (266-instruction Reverb/Space/Echo/Chorus/Limiter at 5.6% mean P3 CPU, 0 xruns), glowing stereo oscilloscope, per-track VU meters, and USB/PS2 + SSH controls.
- [`tools/p3sysbench/`](tools/p3sysbench/) — Bare-metal CPU, cache/dTLB, Tualatin DPL prefetcher, SSE1/MMX/denormal FTZ, AGP/VRAM WC, ICH2 IDE-SATA, Gigabit PCI, and `SCHED_FIFO` timer microbenchmark suite.

![RT // 93 running live at 60 FPS on GeForce2 MX 400 with Audigy FX8010 DSP](demos/rt93-player/preview-hw.png)
- **Measured Hardware References:**
  - [docs/hw-benchmarks-nv11.md](docs/hw-benchmarks-nv11.md) — Real GeForce2 MX 400 silicon measurements (6.9× VRAM bank-split cliff, DXT1 fillrate, cube-map `(s,t,q)` quirk, 16-entry vertex FIFO, M2MF DMA).
  - [docs/hw-benchmarks-system.md](docs/hw-benchmarks-system.md) — Real Pentium III-S / Intel 815EP / PC140 CL2-2-2 / ICH2 / RTL8169 system characterization (35.4× SSE1 FTZ denormal win, 256 KB dTLB cliff, `movntq`/`movntps` vs L2, 32B cache-line splits).
  - [docs/kms-nv11.md](docs/kms-nv11.md) — NV11 KMS scanout bring-up, VBLANK flips, and VGA text-console save/restore notes.

---

## Disk Layout & Boot Safety

The ASUS TUSL2-C BIOS (2001) does **not** natively boot USB-HDD. `make build` produces both:
1. `output/images/p3-linux.img` — Bootable MBR raw disk image ready to flash directly onto the SSD:
   - **Partition 1 (`PARTUUID=50335455-01`, `P3BOOT`):** 128 MiB `ext2` `/boot`, mounted **read-only** by default (stays below 128 GiB LBA28 limits and avoids journal corruption across hard resets).
   - **Partition 2 (`PARTUUID=50335455-02`, `P3ROOT`):** `ext4` (4 KiB blocks, `noatime`) root filesystem, expandable online with `p3-expand-root`.
2. `output/images/p3-linux.iso` — Bootable BIOS live CD-R ISO booting into RAM for non-destructive hardware probing.

## Build, Verify & Flash

```bash
# 1. Build the pinned Debian Bookworm Buildroot + QEMU Docker builder (once)
make docker-build

# 2. Build P3 cross-toolchain, Linux 6.12 LTS kernel, and musl rootfs
make build

# 3. Cross-compile nv11drm.ko, libcelsius (P3), and p3mark-p3, then repack images with them
make stack
make build

# 4. Run full automated suite (strict SSE2 objdump audit, SSD image, kexec, blacklist, live ISO)
make test
make -C celsius test && make -C celsius CROSS=1 test
make -C demos/p3mark test

# 5. Safely flash & read-back verify to SSD (USB adapter; pass FLASH_ARGS=--allow-internal for internal SATA)
make flash-ssd DEV=/dev/sdX
```

> **SSH credentials & dev vs. distributable images:** By default, `post-build.sh` leaves `/etc/ssh/ssh_host_*` absent so each installation generates unique SSH host keys on first boot (set `P3_DEV_HOST_KEY=1` only for local dev/QEMU convenience). `make build` bakes `SSH_PUBKEY` (default `~/.ssh/id_ed25519.pub`) into `/root/.ssh/authorized_keys` if present and removes any stale key file when absent. Root SSH requires key auth (`PermitRootLogin prohibit-password`); local console login uses the dev password `p3` (intended for an isolated LAN / retro workbench — change or lock before exposing on untrusted networks).

## Remote Hardware Dev Loop

```bash
# Fast incremental kernel rebuild + safe kexec-then-promote deploy:
# Uploads /boot/bzImage.test, stamps a unique p3_deploy=<token> on the kexec cmdline,
# and promotes to /boot/bzImage ONLY if SSH returns with BOTH a new boot_id AND the
# matching token in /proc/cmdline (preventing false promotion after a panic reboot).
make kernel
make deploy-kexec HOST=<p3-ip>

# Cross-compile, install, depmod & modprobe nv11drm.ko
make deploy-mod HOST=<p3-ip> MODULE=drivers/nv11drm

# Run P3Mark 2001 live on the attached VGA monitor
ssh root@<p3-ip> 'p3mark --present --loop'
ssh root@<p3-ip> 'p3mark --present --bpp 16 --loop'

# Capture live kernel dmesg / oopses over UDP
make netconsole-listen
# (on the P3): p3-netconsole <dev-host-ip> 6666
```

## License

Userland libraries, benchmarks, tools, and scripts are MIT-licensed; `drivers/nv11drm/` is dual-licensed (`GPL-2.0 OR MIT`) and `drivers/p3_nv11_probe/` is `GPL-2.0`. See [LICENSE](LICENSE).
