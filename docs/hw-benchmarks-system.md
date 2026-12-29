# System Hardware Benchmarks — Pentium III-S 1470 MHz / ASUS TUSL2-C

Bare-metal microbenchmarks measured directly on the physical machine (`tools/p3sysbench/p3sysbench-p3`, compiled with `i686-buildroot-linux-musl-gcc -O3 -march=pentium3 -mtune=pentium3 -mno-sse2 -mfpmath=sse`, verified `0` SSE2 instructions via `objdump`). Companion to [hw-benchmarks-nv11.md](hw-benchmarks-nv11.md) (GPU/NV11 silicon benchmarks).

## 1. Platform & Chipset Configuration (Verified via `lspci -xxx`, `CPUID`, `/proc`)

| Subsystem | Measured Hardware & Active Bus Configuration |
|---|---|
| **CPU** | Intel Pentium III-S 1400 MHz Tualatin (`family 6, model 11, stepping 4`, sig `0x06b4`), **calibrated TSC = 1470.191 MHz** (`10.5 × 140.0 MHz` FSB, +5% over nominal 133 MHz). Flags: `fpu tsc cmov mtrr mmx fxsr sse`, **NO SSE2**, **NO PAT** (`MTRR` only). |
| **Caches** | 16 KB 4-way L1i + 16 KB 4-way L1d (32-byte lines), **512 KB full-speed 8-way L2** with Tualatin Hardware Data Prefetcher (`DPL`), 64-entry 4 KB dTLB (`256 KB` reach). |
| **Motherboard / MCH** | ASUS TUSL2-C — Intel 82815EP B-step (`8086:1130` rev 04) + ICH2 (`8086:2440` rev 02). |
| **RAM & Timings** | **512 MiB PC140 SDRAM** (`2× 256 MiB`, `DRP 0x52 = 0xcc`), **`DRAMT 0x53 = 0x2f` -> tight `CL2-2-2` timings** (`CL=2`, `tRCD=2`, `tRP=2`), theoretical peak `140 MHz × 8 B = 1,120 MB/s`. MTRR `reg00`: 512 MiB WB. |
| **AGP 4× Bus** | **70 MHz AGP 4×** (`64 MiB` aperture @ `0xf8000000`, MTRR `reg01` WC). LeadTek NV11 GeForce2 MX 400 (`10de:0110` rev `b2`, `64 MiB` 128-bit SDR @ `2.27 GB/s`, MTRR `reg02` 128 MiB WC, `Command: AGP+ Rate=x4 RQ=32 SBA- FW-`, IRQ 11). |
| **Storage Bus** | Samsung SSD 860 EVO 250 GB on ICH2 IDE-to-SATA (`8086:244b`, `ata_piix`, **`UDMA/100` (`*udma5`)**, write cache ON, TRIM/discard enabled, 4 KB ext4 `noatime`). |
| **PCI Bus (35 MHz, 32-bit)** | Theoretical ~`140 MB/s`. Devices: **Realtek RTL8169** PCI Gigabit (`10ec:8169`, `1000Mb/s Full Duplex`, IRQ 3, `rx/tx-csum ON`, `GRO ON`, `SG/TSO OFF`, latency timer `64`) and **Sound Blaster Audigy 1 ES `[SB0160]`** (`1102:0004` rev `03`, IRQ 11 shared with `nv11drm`, latency timer `32`, 32 HW PCM substreams, 1024-inst FX8010 DSP, 8192 words internal TRAM + external PCI TRAM). |
| **OS & Clock** | Linux `6.12.119-p3-tusl2c` UP (`mitigations=off nokaslr`, `current_clocksource = tsc`, `MemAvailable ≈ 477 MiB` of `506 MiB`). |

---

## 2. CPU Core, Syscall & Clock Overhead

| Operation | Cycles | Time (ns) | Dev Takeaway |
|---|---:|---:|---|
| `rdtsc` back-to-back | **33.1** | 22.5 | Cheap profiling; serialize with `cpuid` only outside hot loops. |
| `clock_gettime(CLOCK_MONOTONIC)` | **134.4** | 91.4 | Sub-100 ns via `tsc` vDSO — safe to call per-frame or per-pass. |
| `getpid()` syscall | **396.1** | 269.4 | Fast UP `int 0x80`/`sysenter`, still avoid inside inner loops. |
| `nv11drm` `GET_PARAM` ioctl | **957.5** | 651.3 | ~0.65 µs per ioctl — confirms why zero-syscall doorbell submission matters! |

---

## 3. Cache & dTLB Latency Ladder (32B-Line Random Pointer Chase)

| Working Set | Pure Cache (intra-page) | Global Random (+ dTLB) | dTLB Penalty | Tier |
|---:|---:|---:|---:|---|
| 4 – 16 KB | **3.01 cyc** (`2.05 ns`) | **3.01 cyc** (`2.05 ns`) | `0.00 cyc` | **L1d (16 KB)** |
| 24 – 256 KB | **8.03 cyc** (`5.46 ns`) | **8.05 cyc** (`5.48 ns`) | `0.00 cyc` | **L2 + dTLB hit (≤ 256 KB)** |
| 384 – 512 KB | `28.7 – 82.4 cyc` | `62.3 – 71.8 cyc` | transition | **L2 edge / dTLB spill (> 64 pages)** |
| 1 – 4 MB | **127.3 cyc** (`86.6 ns`) | **159.3 cyc** (`108.4 ns`) | **+32.0 cyc** (`+21.8 ns`) | **PC140 CL2-2-2 SDRAM** |
| 16 – 32 MB | **128.5 cyc** (`87.4 ns`) | **171.9 cyc** (`116.9 ns`) | **+43.3 cyc** (`+29.5 ns`) | **PC140 SDRAM + page table walks** |

> **Golden Rule #1 — The 256 KB Cliff:** Keep hot per-frame working sets (audio delay lines, active entity/component arrays, vertex staging scratch, pushbuffer chunks) **≤ 256 KB** so they fit inside BOTH the 512 KB L2 **and** the 64-entry 4 KB dTLB (`8 cyc` vs `159 cyc` — **20× lower latency**).

---

## 4. Memory Bandwidth Matrix & Non-Temporal Stores (`movntq` / `movntps`)

> *Units note:* `p3sysbench` computes bandwidth in binary **MiB/s** (`1024^2` B/s); `1,053.6 MiB/s` = `1,104.8 MB/s` decimal, which is **98.6% of theoretical PC140 FSB peak (`1,120 MB/s` / `1,068 MiB/s`)**!

| Operation | L1d (8 KiB) | L2 (128 KiB) | PC140 SDRAM (16 MiB) | Notes |
|---|---:|---:|---:|---|
| Read SSE1 `movaps` | 7,917 MB/s | 5,528 MB/s | **995.3 MB/s** | 89% of PC140 FSB peak |
| Read SSE1 + `prefetchnta` | **8,453 MB/s** | **5,601 MB/s** | **1,053.6 MB/s** | **94% of theoretical 1,120 MB/s FSB peak!** |
| Write SSE1 `movaps` (WB) | **8,843 MB/s** | **4,072 MB/s** | 284.4 MB/s | WB causes Read-For-Ownership (RFO) on SDRAM |
| Write SSE1 `movntps` (NT) | 6,081 MB/s | 674 MB/s | **616.1 MB/s** | **2.17× faster than WB on SDRAM; 6× slower inside L2!** |
| Copy `musl memcpy` (payload / R+W) | **6,527** / 13,055 | **2,377** / 4,755 | 208.7 / 417.4 MB/s | Best inside L1/L2 |
| Copy `MMX movq` | 5,539 / 11,078 | 2,291 / 4,582 | 194.7 / 389.4 MB/s | |
| Copy `MMX prefetchnta+movntq` | 830 / 1,660 | 600 / 1,199 | **357.0 / 714.0 MB/s** | **1.71× faster than `memcpy` on large RAM copies!** |
| Copy `SSE1 prefetchnta+movntps` | 896 / 1,792 | 623 / 1,245 | **350.6 / 701.1 MB/s** | **1.68× faster than `memcpy` on large RAM copies!** |
| STREAM Triad SSE1 (WB, 3× traffic) | **7,151 MB/s** | **2,335 MB/s** | 430.7 MB/s | |
| STREAM Triad SSE1 (NT, 3× traffic) | 1,950 MB/s | 1,892 MB/s | **622.2 MB/s** | **1.44× faster than WB on SDRAM!** |

### Tualatin Hardware Data Prefetcher (`DPL`) Stride Study (16 MB SDRAM)

| Stride | Forward Effective BW | Forward cyc/load | Backward Effective BW | Backward cyc/load |
|---:|---:|---:|---:|---:|
| 4 B | **735.8 MB/s** | 7.62 | 273.2 MB/s | 20.53 (**2.7× slower!**) |
| 8 B | **1,011.2 MB/s** | 11.09 | 523.4 MB/s | 21.43 |
| 16 B | **1,038.4 MB/s** | 21.60 | 834.3 MB/s | 26.89 |
| 32 B (1 line) | **1,042.2 MB/s** | 43.05 | **1,042.1 MB/s** | 43.06 |
| 64 B | **1,036.4 MB/s** | 43.29 | **1,035.1 MB/s** | 43.34 |
| 256 B | 995.7 MB/s | 45.06 | 994.7 MB/s | 45.11 |
| 4096 B (page) | 674.5 MB/s | 66.52 | 674.0 MB/s | 66.57 |

> **Golden Rule #2 — Streaming Stores & Direction:**
> - For buffers **> 256 KB** (bulk RAM copies, software framebuffers, large texture prep), **`prefetchnta + movntq/movntps + sfence` beats `memcpy` by `1.71×`–`2.17×`** by eliminating RFO cache-line fetches.
> - For buffers **≤ 256 KB**, NEVER use `movnt*` — it bypasses L2 and runs **3.6×–6× slower**.
> - Always traverse dense `4B`/`8B` arrays **forward** (`2.7×` faster than backward on Tualatin's DPL!).

---

## 5. Execution Units, SIMD, Alignment & Denormal Traps

| Operation / Trap | Measured Cycles | Notes / Takeaway |
|---|---:|---|
| SSE1 `addss` / `mulss` latency | **3.05 / 4.06 cyc** | 4-way independent `mulss` throughput = **1.26 cyc/op** |
| SSE1 `addps` + `mulps` (8 floats) | **4.10 cyc/pair** | **1.95 FLOP/cyc** sustained (Tualatin SSE1 is 64-bit double-pumped) |
| SSE1 `divss` / `sqrtss` latency | **18.0 / 10.1 cyc** | Packed `divps` = 34.1 cyc (8.5/f), `sqrtps` = 16.0 cyc (4.0/f) |
| SSE1 `rsqrtss` / `rsqrtps` | **2.00 / 2.52 cyc** | **`0.63 cyc/float`!** With 1 Newton-Raphson step gives ~23-bit precision |
| x87 `fmul` (reg-reg / mem roundtrip) | `5.02 / 10.02 cyc` | Prefer `-mfpmath=sse` for single-precision float math |
| MMX `pmaddwd` + `paddw` / `emms` | **4.35 cyc/pair** / **6.00 cyc** | Batch MMX work before `emms` |
| `libm sinf()` / `powf()` / `tanf()` / `expf()` | **167.5 / 122.7 / 85.8 / 59.9 cyc** | NEVER call `libm` transcendentals per-sample or per-vertex! |
| Polynomial `sin_cycles()` | **43.7 cyc** | **3.8× faster** than `sinf()` (and 4-wide SSE1 poly is ~4× faster again) |
| Integer `u32` division (`div`) | **40.1 cyc** | Replace `% len` in ring buffers with power-of-2 bitmasks (`& (len-1)`) |
| Branch mispredict penalty | **~12.1 cyc** | Matches P6 12-stage pipeline — use `cmov`/branchless in hot loops |
| SSE1 load alignment (`+0` / `+4` / `+28` 32B-split) | **5.88 / 6.86 / 16.05 cyc** | **Crossing a 32-byte cache line costs `+10.2 cycles` (2.7× slower)!** Align structs to 16B/32B! |
| **DENORMAL IIR tail (`v *= 0.99` from `1e-30`)** | **141.7 cyc (`FTZ=0`) → 4.0 cyc (`FTZ=1`)** | **`35.4× SPEEDUP` by setting `MXCSR |= 0x8000` (FTZ)!** Note: P3 has FTZ (output) but **NO DAZ** (input subnormals still cost `86.2 cyc` vs `2.6 cyc`!). |

### Real Game & Audio Micro-Kernels (1470 MHz Pentium III-S)

| Kernel | Scalar (`-O3 -mfpmath=sse`) | SSE1 Intrinsics | MMX Intrinsics | Winner |
|---|---:|---:|---:|---|
| 4×4 `Mat4 × Vec4` (16K verts, L2) | 34.81 Mverts/s | **35.51 Mverts/s** | — | GCC `-mfpmath=sse` matches AoS SSE1; use SoA 4-wide for ~2.5× |
| 3D `Vec3 normalize` (SoA) | 31.54 Mverts/s | **84.50 Mverts/s** (`rsqrtps`+NR) | — | **2.68× faster** |
| Audio 16-tap FIR (48 kHz) | 48.41 Msamples/s | 47.13 Msamples/s | **63.33 Msamples/s** (`pmaddwd`) | **1.31× faster** (>1,300× real-time!) |

---

## 6. AGP 4× & VRAM Bus Deep-Dive (`nv11drm`, MTRR WC)

| Transfer Size | `memcpy` | `scalar u32` | `MMX movq` | `MMX movntq` | `SSE movaps` | `SSE movntps` |
|---|---:|---:|---:|---:|---:|---:|
| **CPU → AGP WC (4 KB)** | 807.2 MB/s | **809.0 MB/s** | 738.6 MB/s | 567.2 MB/s | 566.8 MB/s | 567.1 MB/s |
| **CPU → AGP WC (64 KB)** | 569.2 MB/s | 555.1 MB/s | 570.1 MB/s | 570.7 MB/s | 569.6 MB/s | **571.0 MB/s** |
| **CPU → AGP WC (1 MB)** | 395.0 MB/s | 382.3 MB/s | 394.4 MB/s | 449.1 MB/s | 395.0 MB/s | **453.9 MB/s (+15%!)** |
| **CPU → AGP WC (8 MB)** | 379.5 MB/s | 375.8 MB/s | 379.5 MB/s | **382.5 MB/s** | 375.8 MB/s | 375.4 MB/s |
| **CPU → VRAM WC (4 KB)** | 200.7 MB/s | 201.0 MB/s | **201.1 MB/s** | 200.1 MB/s | **201.1 MB/s** | **201.1 MB/s** |
| **CPU → VRAM WC (1 MB)** | 174.5 MB/s | 167.7 MB/s | 175.7 MB/s | **180.4 MB/s** | 174.9 MB/s | 177.8 MB/s |
| **CPU → VRAM WC (8 MB)** | 174.9 MB/s | 167.7 MB/s | 176.2 MB/s | **183.0 MB/s** | 169.1 MB/s | 178.3 MB/s |

- **WC Readback (NEVER do this!):** `CPU ← AGP WC = 43.6 MB/s`, **`CPU ← VRAM WC = 10.4 MB/s`**.
- **GPU DMA Upload (from `hw-benchmarks-nv11.md`):** `nv11drm` M2MF `AGP → VRAM = 683 MB/s` (**3.8× faster** than direct CPU→VRAM writes!).
- **Actionable AGP Rule:** For small pushbuffer bursts (`4–64 KB`), plain sequential writes / `memcpy` hit **`570–809 MB/s`** straight into the WC combine buffers; for bulk `1 MB` AGP staging uploads, **`prefetchnta + movntps/movntq` gains +15%** (`454` vs `395 MB/s`) by not polluting L2!

---

## 7. Storage — Samsung 860 EVO on ICH2 IDE-to-SATA (`UDMA/100`)

| Test (`O_DIRECT` on `/dev/sda2` ext4) | Throughput | CPU Usage | Latency (p50 / p95 / p99) |
|---|---:|---:|---|
| Sequential Read — 4 KB blocks | 25.56 MB/s | **44.9%** | — |
| Sequential Read — 64 KB blocks | 76.68 MB/s | 9.2% | — |
| Sequential Read — 256 KB blocks | 83.40 MB/s | 3.3% | — |
| **Sequential Read — 1 MB blocks** | **84.79 MB/s** | **1.4%** | — |
| **Sequential Write — 1 MB blocks** | **81.45 MB/s** | **1.4%** | — |
| **Random 4 KB Read (`O_DIRECT`)** | **5,499 IOPS** (`21.5 MB/s`) | — | **`180.6 / 187.3 / 189.3 µs`** |
| **Random 4 KB Write (`O_DIRECT`)** | **7,222 IOPS** (`28.2 MB/s`) | — | **`137.2 / 142.9 / 147.0 µs`** |
| Random 4 KB Write + `fdatasync` | 1,123 IOPS (`4.4 MB/s`) | — | `861.0 / 991.9 / 1205.2 µs` |
| Page-cache sequential read (64 MB) | **222.7 MB/s** | — | — |

> **Golden Rule #3 — Asset Streaming:** Stream game textures/audio packs in **256 KB – 1 MB chunks** (`84 MB/s` at only **1.4% CPU**). Avoid unbuffered 4 KB reads (burns **45% CPU** on ICH2 IRQ/syscall overhead!).

---

## 8. PCI Bus (35 MHz) & RTL8169 Gigabit Networking + Contention

| Test (256 MiB raw TCP) | Throughput | P3 Process CPU | Notes |
|---|---:|---:|---|
| **Host → P3 TCP RX** | **67.50 MB/s** (`566.2 Mbps`) | 94.3% | `rx-csum` + `GRO` active |
| **P3 → Host TCP TX** | **70.79 MB/s** (`593.8 Mbps`) | 93.7% | `tx-csum` active (`SG`/`TSO` unsupported on RTL8169 rev 10) |
| **Contended: Host → P3 TCP RX + simultaneous 256 MB `O_DIRECT` IDE Read** | **55.64 MB/s** (`466.7 Mbps`) + ~`80 MB/s` IDE | 66.1% | **~135 MB/s combined PCI/ICH2 traffic** (96% of 35 MHz 32-bit PCI bus!) with zero starvation! |

---

## 9. Real-Time Scheduler & Audio/Frame Pacing Jitter

| Mode | `nanosleep(100 µs)` (p50 / p95 / p99 / max) | `timerfd(1 ms)` error (p50 / p95 / p99 / max) |
|---|---|---|
| Default (`timerslack = 50 µs`) | `164.9 / 165.3 / 172.2 / 177.1 µs` | `4.3 / 11.5 / 11.7 / 14.9 µs` |
| `PR_SET_TIMERSLACK = 1` | **`114.6 / 114.8 / 121.9 / 133.6 µs`** | `4.2 / 11.0 / 11.6 / 14.6 µs` |
| **`SCHED_FIFO` (prio 80) + `timerslack = 1`** | **`113.8 / 114.3 / 124.4 / 132.2 µs`** | **`3.4 / 7.8 / 10.1 / 14.0 µs`** |

> **Golden Rule #4 — Audio & Frame Pacing:** Setting `SCHED_FIFO` + `PR_SET_TIMERSLACK=1` delivers **10.1 µs p99 / 14.0 µs max** timer jitter on this UP Pentium III-S — studio-grade audio timing and rock-solid 60 Hz frame pacing.
