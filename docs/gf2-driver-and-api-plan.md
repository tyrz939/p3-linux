# GeForce2 MX (NV11 / Celsius) From-Scratch Driver, Custom API (`libcelsius`), OpenGL & Wine/DX7 Master Plan

> Synthesized from independent design & hardware-research passes by **Claude Opus 5.6** and **Gemini Neon**, cross-checked against our Linux 6.12.119 `nouveau` / `rivafb` kernel tree, `envytools` (`rnndb/graph/nv10_3d.xml`), Mesa Amber (`nouveau_vieux`), Wine 9.0–12.0, Bochs (`geforce.cc`), and NVIDIA's NV1x OpenGL extension specifications.
>
> Items requiring empirical measurement on the real TUSL2-C + GF2 MX hardware are tagged **`[hw-test]`**.

---

## 1. Executive Strategy

1. **Build the custom native API (`libcelsius`) first, with two pluggable kernel backends:**
   - **Backend A (`nouveau`):** Runs immediately on Linux 6.12's in-tree `nouveau` DRM driver so 3D command encoding, Register Combiners, and lighting/shadow algorithms can be validated independently of kernel bring-up bugs.
   - **Backend B (`nv11drm`, our from-scratch driver):** Single-card, zero-bloat DRM/GEM driver with a fixed VRAM allocator (enforcing the Celsius 9× color/Z bank split), direct userspace pushbuffers (`sfence` + doorbell `PUT`), and modesetting implemented last.
2. **Pre-hardware emulation via Bochs NV15 (NOT a fake QEMU stub):**
   - Bochs (`bochs/iodev/display/geforce.cc`) emulates a GeForce2 Pro (NV15) exposing **3D object class `0x0096` — the exact same Celsius 3D class as NV11**. Combined with `envytools` `rnndb` and a software reference backend, we can build and verify the kernel driver, pushbuffer encoder, and demo scenes *before* touching real silicon.
3. **Custom `libcelsius` API as the primary, zero-overhead core:**
   - Exposes NV11's actual strengths cleanly (baked method-word state objects, 2-stage Register Combiners + Final Combiner, DOT3 normal mapping, normalization cube maps, 8 HW T&L lights + multi-light strategies, GPU-extruded stencil shadow volumes, S3TC/DXT textures, and hardware 2D blits).
4. **Lean custom `libGL` on top of `libcelsius`:**
   - Use Mesa Amber (`nouveau_vieux`) on `nouveau` as a golden reference & `mmiotrace` oracle, then ship a lean custom `libGL` (OpenGL 1.1/1.2 + `NV_register_combiners`, `NV_vertex_array_range`, `NV_fence`, `ARB_multitexture`, `ARB_texture_cube_map`, `EXT_texture_env_dot3`, `EXT_texture_compression_s3tc`) sharing `libcelsius`.
5. **DirectX 7 & Windows `.exe` Support via Wine 9.0 + Forked Builtin `ddraw` → `libcelsius`:**
   - Modern Wine (10.0+) `wined3d` refuses to start on NV11 (requires GLSL 1.20, NPOT, FBO), and Wine 12.0-rc3 forces `-msse2` in 32-bit PE builds.
   - Pin **Wine 9.0** compiled `-march=pentium3 -mno-sse2` on a **`glibc`** userland profile (keep `musl` for lean bring-up), fork Wine's builtin `ddraw` (~25k lines, preserving 25 years of COM/game-quirk compatibility), and replace the **128 `wined3d` exports** it calls with `libcelsius` (direct mapped pushbuffer on hot draw paths!).

```mermaid
flowchart TD
    APP["Custom Native Apps / Demos"] --> CEL["libcelsius (Zero-Overhead NV11 API)"]
    GLAPP["OpenGL 1.1/1.2 + NV_* Apps (Quake-era, etc.)"] --> LIBGL["Custom Lean libGL"] --> CEL
    WIN["Win98/2000/DX7 .exe (Native P3 CPU speed)"] --> WINE["Wine 9.0 (i686 -mno-sse2, glibc)"]
    WINE --> DDRAW["Forked Builtin ddraw.dll (DirectDraw + D3D1-7)"] --> CEL
    CEL --> B1["Backend A: In-tree nouveau (Bring-up & Oracle)"]
    CEL --> B2["Backend B: From-scratch nv11drm.ko (Production)"]
    CEL --> B3["Backend C: Software / Stream Validator (Pre-HW)"]
    B1 --> HW["GeForce2 MX (NV11, Class 0x0096) / Bochs NV15"]
    B2 --> HW
```

---

## 2. NV11 (Celsius) Hardware Reality & Verified Linux 6.12 Facts

All kernel references below are verified against `/home/john/Projects/p3-linux/output/build/linux-6.12.119/drivers/gpu/drm/nouveau/` and `drivers/video/fbdev/riva/`.

### 2.1 Silicon Identity, Engine Classes & Limits
| Feature | NV11 Reality | Source / Note |
|---|---|---|
| **PCI IDs** | `10de:0110` (MX/MX400), `0111` (MX100/200), `0112` (Go), `0113` (Quadro2 MXR) | `nvkm/engine/device/pci.c:851` |
| **Chipset & Arch** | `PMC_BOOT_0` (`0x000000`) → `0x011`; `NV_11` dual-head TwinView (`nv11_mc` DISP IRQ `0x03010000`) | `nvkm/engine/device/base.c:119,3158` |
| **VRAM Size & Type** | Size: `rd32(0x10020c) & 0xff000000`; Type: `rd32(0x100200) & 1` (`1`=DDR1, `0`=SDR) | `nvkm/subdev/fb/ramnv10.c:27` |
| **3D Engine Class** | **`0x0096`** (`nv15_gr` Celsius) — NOT `0x0056` (NV10) and NOT `0x0099` (NV17/GF4 MX) | `nvkm/engine/gr/nv15.c:34-52` |
| **2D / DMA Classes** | `0x0039` M2MF, `0x004a` GDI, `0x0052` swzsurf, `0x0062` surf2d, `0x0089` sifm, `0x009f` blit | `nvkm/engine/gr/nv15.c:34-51` |
| **Pipelines** | **2 pixel pipes × 2 TMUs/pipe** (2 pixels/clk, 4 texels/clk; 175–200 MHz) | Half of NV15 GTS (4×2) |
| **HW T&L** | **8 HW lights**, 2 ModelView matrices + 1 per-vertex blend weight (`w`), linear/exp/radial fog | No vertex shaders, **no matrix palette** |
| **HW Clip Planes** | **None** in `0x0096` method set (Mesa Amber's `nv10_emit_clip_plane` is empty) | Emulate via texgen + texture cull (costs 1 TMU) |
| **Texturing** | 2 TMUs, max **2048×2048** 2D, cube maps (**1024²**, or **512²** for 32-bit/DXT3/DXT5), **S3TC DXT1/3/5**, linear RECT (`CLAMP_TO_EDGE`, 1 mip), 2× aniso, projective `s/q, t/q` | **NO 3D/volume textures**, **NO dependent reads / EMBM** (`NV_texture_shader` is NV20+) |
| **Pixel Math** | **`NV_register_combiners`**: **2 General Combiners** (9-bit signed `[-1, +1]`, `DOT3`, `MUX`, bias/scale) + **1 Final Combiner** (`A*B + (1-A)*C + D`, `E*F`, `SPARE0+SECONDARY`) | Shadow regs `0x400e40..0x400e6c` |
| **Depth / Stencil** | 16-bit Z (with 16bpp color) or **24-bit Z + 8-bit Stencil** (with 32bpp color); wrapping stencil inc/dec | **NO Z-cull/LMA, NO fast clear, NO depth clamp, NO two-sided stencil, NO HW shadow-map compare (`ARB_shadow`)** |
| **Vertex Limits** | 8 fixed attribute slots, stride < 256 B, 4-byte aligned, max index `65535` (short `-32768` misread as `0`) | Swizzled RTT cannot pair with Z16 |

### 2.2 Bandwidth Budget (The #1 Bottleneck on GF2 MX)
Bus width (`0x100200`) matters far more than clock speed. Estimated full-screen opaque layers per frame at **60 fps** (65% memory efficiency, excluding texture reads, after scanout):

| Display Mode | 64-bit SDR (MX200, ~1.33 GB/s) | 128-bit SDR / 64-bit DDR (MX/MX400, ~2.66 GB/s) |
|---|---|---|
| **640×480 × 32bpp** (Z24S8) | ~3.6 layers/frame | ~7.5 layers/frame |
| **1024×768 × 16bpp** (Z16, no stencil) | ~2.7 layers/frame | ~5.8 layers/frame |
| **1024×768 × 32bpp** (Z24S8) | ~1.2 layers/frame | ~2.7 layers/frame |

**Mandatory Bandwidth Optimizations Built Into the Stack:**
- **9× Celsius Color/Z Memory-Controller Bank Split (`nouveau_bo.c:411-430`):** Allocate **color buffers in the lower half of VRAM `[0, vram/2)`** and **depth/stencil buffers in the upper half `[vram/2, vram)`** so independent memory controller units service color and Z simultaneously (documented up to **9× speedup** when alpha-blending + depth-test run together!).
- **8 Hardware Tile Regions (`0x100240` PFB + `0x400b00` PGRAPH):** Tile color and Z/stencil surfaces for DRAM page-hit locality.
- **DXT1/3/5 Everywhere:** Cuts texture bandwidth 4×–8× natively in hardware.
- **Default Targets:** `640×480×32` when using stencil shadows / multipass per-pixel lighting; `1024×768×16` for classic fast-fill scenes.
- **Z-Prepass (`[hw-test]`):** Do *not* assume a separate Z-prepass helps—NV11 lacks `0x0099` Z-cull methods. In multipass lighting the ambient pass already primes Z; benchmark whether Z rejection precedes texture fetch on real NV11 silicon before adding a dedicated prepass.

---

## 3. From-Scratch Kernel Driver (`nv11drm.ko`)

### 3.1 Architecture: Lean, Single-Card, Direct Userspace Pushbuffers
Instead of porting TTM, relocations, or multi-generation abstractions, build a tight single-card DRM driver (~2–3k LoC core + optional ~2–3k LoC modesetting later):

- **Memory Management (GEM + `drm_mm`, NO TTM):**
  - Fixed-address VRAM allocator split into two pools: **Lower Half** (color/scanout/textures) and **Upper Half** (Z/stencil + reserved top 512 KiB PRAMIN). Buffers never relocate, so state objects can pre-encode raw VRAM offsets directly!
  - Fixed **AGP aperture pool** via `intel-agp` (32–64 MiB on Intel 815EP, mapped with write-combining MTRR via `arch_phys_wc_add()` — remember Linux disables PAT on Pentium III due to CPU erratum!). Include PCI GART fallback (128 MiB single-level page table inside PRAMIN) if AGP is ever disabled.
- **PRAMIN & PFIFO Submission:**
  - PRAMIN lives at BAR0+`0x700000` (backed by the last 512 KiB of VRAM): VBIOS (`0x00000`), RAMHT (`0x10000`, 32 KiB), RAMFC (`0x18000`, 32 channels × 32 B), RAMRO (`0x18800`), DMA & PGRAPH object instances.
  - Kernel creates and owns all RAMHT entries and 16-byte DMA objects (`VRAM` limit capped below PRAMIN; `AGP` limit capped to aperture), preventing userspace from touching arbitrary host RAM while allowing **zero-syscall userspace command submission**:
    1. Userspace writes `0x0096` method packets into its AGP pushbuffer ring.
    2. Issues `sfence` (SSE1 — native on Pentium III!).
    3. Writes byte offset to `NV06C_PUT` at `BAR0 + 0x800000 + chid*0x10000 + 0x40`.
  - **Fences:** Emit host method `0x0050` (`REF_CNT`), poll `USERD+0x48` (`NV06E_REFERENCE`) for spin-waits, or sleep on PGRAPH `NOTIFY` IRQ.
  - **Single 3D client initially** (later add software PGRAPH `CONTEXT_SWITCH` IRQ save/restore, remembering the hidden `DMA_VTXBUF` method `0x18c` FIFO injection quirk in `nv10.c:805-875`).
- **Minimal IOCTL UAPI:**
  - `NV11_IOCTL_GET_PARAM` (VRAM size, bus width, AGP aperture, chipset rev)
  - `NV11_IOCTL_GEM_NEW` (domain: `VRAM_LOW`, `VRAM_HIGH`, `AGP`; optional HW tile flag)
  - `NV11_IOCTL_GEM_MMAP`
  - `NV11_IOCTL_CHANNEL_NEW` (allocates PFIFO channel + maps pushbuffer & 64 KiB USERD doorbell)
  - `NV11_IOCTL_WAIT_FENCE`
  - Standard DRM KMS (added in Phase H4, after offscreen 3D matches `nouveau` bit-for-bit).

### 3.2 Mandatory Hardware Quirks & Bring-Up Traps (Do Not Skip!)
| Trap | Root Cause | Required Handling |
|---|---|---|
| **`kexec` does NOT re-POST the GPU** | GPU can continue DMAing into the newly `kexec`'d kernel's RAM | `.shutdown()` **must** idle/stop PFIFO, mask all PMC/PGRAPH/PCRTC IRQs, clear PCI BusMaster (`0x04`), and restore VGA mode |
| **Mandatory T&L `pipe_state` init** | Indirect `0x400f50`/`0x400f54` internal T&L banks power up with invalid floats | Port `nv10_gr_create_pipe()` (`nv10.c:630-776`) defaults (`1.0f`, `2.0f`, `-1.0f`, `1e30f`) or T&L outputs NaNs |
| **`vesafb` owns BAR1** | Conflicts with MTRR WC & VRAM ownership | Call `aperture_remove_conflicting_pci_devices()` first during probe |
| **NV11 render-target switch bug** | Hardware quirk noted in Mesa Amber (*"nv11 seems to get sad"*) | Emit 6 NOPs before changing `SET_SURFACE_COLOR_OFFSET` / `ZETA` |
| **NV11 `NVSetOwner()` lockup** | `dispnv04/hw.c:86-107`: switching VGA owner via `CR44` hangs NV11 | Read `NV_CIO_SR_LOCK_INDEX` on **both** CRTC0 & CRTC1 first, write `CR44`, then write `CR2E` **twice** |
| **Unused head's PLL hang** | `dispnv04/hw.c:257`: unused head PLL powers up garbage | Never read unused head's palette before programming a valid PLL |
| **32bpp HW cursor endian bug** | `dispnv04/crtc.c:513`: NV11-specific quirk | Byte-swap every 32-bit ARGB cursor pixel on NV11 |
| **CRTC FIFO arbitration snow** | Wrong display watermarks starve scanout | Port `dispnv04/arb.c` calculation verbatim (NV11 FIFO = 1536 bytes) |
| **VBIOS init** | BIOS already POSTed the card on cold boot | Skip VBIOS init-script interpreter; only parse PLL limits & connector table |
| **Pushbuffer `CALL`/`RETURN`** | `envytools` lists for NV1A+; Nouveau doesn't save it in NV11 RAMFC | Benchmark/verify on real NV11 before relying on subroutines **`[hw-test]`** |
| **Unrecoverable AGP wedge** | Wedged AGP bus read can freeze the P3 CPU outright | Verify `CONFIG_ITCO_WDT` actually resets TUSL2-C + add a remotely switched smart plug before heavy kernel experiments |

---

## 4. Custom Native Graphics API (`libcelsius`)

### 4.1 Design Philosophy: Pushbuffer-Direct, Zero Hidden Passes
To keep a 1.4 GHz Pentium III CPU lightly loaded while pushing the NV11 to 100% silicon utilization:
- **Baked State Objects:** `cel_state_bake()` compiles combiner config, blend/depth/stencil, and texture bindings into a flat array of pre-encoded `0x0096` method words. `cel_bind()` is a single `memcpy()` into the pushbuffer.
- **Explicit Passes:** The API never silently inserts extra passes, never allocates behind your back, and never stalls reading VRAM/AGP.
- **Vertex Streaming:** Static meshes live in VRAM; dynamic/UI/particle vertices stream into a lock-free AGP ring buffer (`sfence` + `PUT`).
- **Debug vs Release Builds:** Debug validates every method/alignment/combiner constraint and dumps human-readable pushbuffer traces; Release compiles straight to raw method writes.

```c
/* Sketch of libcelsius hot path */
cel_state *s = cel_state_bake(dev, &(cel_state_desc){
    .combiner = &cel_rc_dot3_diffuse_albedo,
    .depth    = CEL_DEPTH_LEQUAL_NOWRITE,
    .blend    = CEL_BLEND_ADD,
    .tex      = { normal_map, base_albedo },
});

cel_bind(cb, s);                           /* memcpy of baked 0x0096 words */
cel_matrix(cb, CEL_MAT_MV0, modelview);
cel_lights(cb, 0xFF, lights);              /* up to 8 native HW T&L lights */
cel_vbuf(cb, CEL_ATTR_POS, vb, 0, 32, CEL_F32x3);
cel_draw_idx16(cb, CEL_TRIS, ib, count);
uint32_t fence = cel_submit(cb);           /* sfence + doorbell PUT write */
```

### 4.2 Per-Pixel Effects Within NV11 Register Combiners
NV11 provides **2 General Combiner stages** (9-bit signed `[-1, +1]`, `DOT3`, `MUX` conditional select, bias/scale) + **1 Final Combiner** (`A*B + (1-A)*C + D`, `E*F`, `SPARE0+SECONDARY`, free fog):

| Visual Effect | Passes | Exact NV11 Recipe |
|---|---|---|
| **Diffuse DOT3 Bump × Albedo** | **1** | TMU0 = tangent-space normal map, TMU1 = albedo; vertex color carries tangent-space light vector `L`. Stage 0: `SPARE0 = DOT3(EXPAND(TEX0), EXPAND(COL0))`. Final: `SPARE0 * TEX1` (+ ambient/fog). *(No renormalization; best for dense meshes.)* |
| **Renormalized Diffuse DOT3 Bump** | **2** | Pass 1: TMU0 = normal map, TMU1 = **normalization cube map** (`L` in texcoord1) → `DOT3` into framebuffer/alpha. Pass 2: multiply by albedo (or accumulate light buffer first, modulate albedo last). |
| **Per-Pixel Specular Bump (Blinn-Phong)** | **+1** | TMU0 = normal map, TMU1 = normalization cube map (`H` half-angle). Stage 0: `SPARE0 = DOT3(N, H)`. Stage 1: `SPARE0 = SPARE0²`. Final: `E*F` → `SPARE0⁴` (or self-shadowed `SPARE0⁸` via extra squaring / 1D exponent LUT). Expect mild 8-bit banding above exp ~8–16. |
| **3D Point-Light Attenuation** | **+1** | No 3D textures on NV11 → TMU0 = 2D radial `(x²+y²)` map, TMU1 = 1D `(z²)` map. Stage 0 computes `1 - (TEX0 + TEX1)` into destination alpha or multiplicative color! |
| **CPU-Free Object-Space Light Vectors** | **0 CPU** | Point a texcoord slot directly at the **vertex position array** and load a 4×4 texture matrix that subtracts light position `L` → GPU computes `P - L` and attenuation coords with **zero P3 CPU work**! (Tangent-space bump mapping still uses a tight SSE1 vertex loop on the P3.) |
| **Cel Shading + Ink Outlines** | **1–2** | `N·L` (or `DOT3`) indexed into a 1D quantized ramp texture; crisp silhouette outline via back-face extruded hull. |
| **Reflections & Mirrors** | **1** | Hardware cube map with `REFLECTION_MAP` texgen; planar mirrors via 8-bit stencil mask + mirrored camera pass. |
| **Linear/Exp/Radial Fog** | **0** | Free in the Final Combiner (`A = FOG.alpha`, `C = FOG.rgb`). |
| **Snappy 2D UI / Blits** | **1** | `0x004a` GDI rects, `0x009f` blits, `0x0039` M2MF uploads, `0x0089`→`0x0052` GPU swizzle; use 3D quads for alpha-blended UI. |

### 4.3 Dynamic Lighting: 6–8 Lights & Scaling Beyond 8
1. **Default High-Speed Path (Dozens of Scene Lights, 1 Pass):** Static baked lightmap (TMU1) + **spatial per-mesh top-8 dynamic lights** evaluated in NV11's native 8-light HW T&L unit. Zero extra fillrate cost! (Benchmark vertex-rate scaling vs active light count at Phase H2 **`[hw-test]`**.)
2. **9–16 Dynamic Vertex Lights:** Second additive (`ONE, ONE`) HW-lit pass with lights 9–16 (`DEPTH_EQUAL`, no Z-write).
3. **Hero Per-Pixel Dynamic Lights (DOT3 Bump + Attenuation):** Additive passes strictly **scissor-clipped** (`SET_SCISSOR`) to each light's projected screen-space bounding sphere!
   - *Realistic budget:* Dozens of small/culled dynamic lights per frame; 2–3 overlapping full-screen per-pixel bump lights (depending on 64-bit vs 128-bit memory bus).

### 4.4 Efficient Shadows on NV11
| Shadow Method | Best Use | NV11 Implementation & Tradeoffs |
|---|---|---|
| **Projected Shadow Texture / Blob** | Characters, props | Render caster silhouette into small 128²/256² offscreen surface (direct linear RTT via `SET_SURFACE_COLOR_OFFSET` — zero copy!), project onto receivers via 4×4 tex matrix (`s/q, t/q`). Fastest & cleanest on NV11; no self-shadowing. |
| **Planar Stencil Shadows** | Flat floors/arenas | 1 extra flattened geometry pass masked by stencil to prevent double-darkening. Very cheap. |
| **Hardware Stencil Shadow Volumes (GPU-Extruded!)** | Hero dynamic lights, Doom 3-style crisp shadows | Uses 24-bit Z + 8-bit stencil + infinite projection matrix (for robust Z-fail without `NV_depth_clamp`), two-pass front/back increment/decrement (wrapping stencil ops supported), **scissor-clipped** to light bounds.<br>**Killer NV11 Optimization (`[hw-test]`):** Abuse NV11's 2-matrix vertex weighting (`eye = w·MV0·P + (1-w)·MV1·P`) by duplicating vertices with weights `1` and `0`, and setting `MV1` to project `P → (P - L, 0)` to infinity! CPU only finds silhouette edges & emits index buffers — zero vertex re-uploads! *(Note: keep scene & shadow passes on the same weighting path so Z rounding matches exactly.)* |
| **Color-Encoded Shadow Maps** | Narrow special cases | NV11 lacks `ARB_shadow`; render light depth into 8-bit/16-bit color RTT, subtract receiver `Z` in Combiner 0, mask via Alpha Test / `MUX`. 8-bit suffers acne unless frustum is tiny. |

---

## 5. OpenGL Support Strategy

| Approach | Pros | Cons | Role in Plan |
|---|---|---|---|
| **Mesa Amber (`nouveau_vieux`)** | Working NV11 GL 1.2/1.3 today | Heavy CPU state overhead on P3; coupled to `nouveau` DRM; doesn't expose `NV_register_combiners` | **Correctness oracle & `mmiotrace` reference** (Phase H1) |
| **Custom Lean `libGL` over `libcelsius`** | Tiny RAM & P3 CPU overhead; shares `libcelsius`; exposes `NV_register_combiners`, `NV_vertex_array_range`, `NV_fence` | We own compatibility quirks | **Shipped runtime `libGL`** (Phase H6) |

**Honest GL Scope:** NV11 lacks hardware 3D textures, border clamp, and MSAA (even NVIDIA's own driver fell back to software for 3D textures). Report **OpenGL 1.1 / 1.2 + targeted extensions** in stages:
1. **Stage 1:** GL 1.1 core + vertex arrays + `ARB_multitexture` (runs Quake 1 / 2 / 3-era engines).
2. **Stage 2:** `EXT_texture_env_combine`, `EXT_texture_env_dot3`, `ARB_texture_cube_map`, `EXT_texture_compression_s3tc`, `NV_texture_rectangle`, `NV_register_combiners`, `NV_vertex_array_range`, `NV_fence`.
3. **Stage 3:** Remaining fixed-function GL 1.2/1.3 niceties as needed.

---

## 6. DirectX 7 & Wine Integration (Native-Speed Windows `.exe` Execution)

Windows 98/2000/DX7-era games (1998–2002) are pure 32-bit `i586`/`i686` + MMX/SSE1 binaries — their CPU code executes **natively at 100% speed on the 1.4 GHz Tualatin** with zero CPU emulation! The bottlenecks are **libc**, **SSE2 in Wine**, and **`wined3d`**.

### 6.1 Crucial Compatibility Findings
1. **Pin Wine 9.0:**
   - **Wine 9.0** still contains the legacy `nvrc_fragment_pipeline` (Register Combiners) and does NOT force SSE2.
   - **Wine 10.0 / 11.0** dropped the ARB/fixed-function backends and refuse to initialize `wined3d` without **GLSL 1.20 + NPOT** (Buildroot 2025.02's packaged Wine 10.0 is on the wrong side of this line!).
   - **Wine 12.0-rc3** additionally forces `-msse2` in 32-bit PE builds (`configure.ac:632`) and requires FBOs.
   - Build Wine 9.0 + its PE DLLs from source with `-march=pentium3 -mno-sse2` and extend `scripts/check-no-sse2.sh` to scan the compiled Windows `.dll`/`.exe` binaries as well!
2. **Userland `glibc` Profile for Wine:**
   - While Alpine ships Wine on musl, Wine has recurring musl issues (resolver internals, TLS/futex contention, `gconv` codepages) and loads Unix shared libraries (`libcelsius.so`) directly into the Windows process — meaning Wine and `libcelsius` must share the same libc.
   - **Plan:** Keep `configs/tusl2c_defconfig` (`musl`, 10 MB RAM) for lean OS/kernel/driver bring-up, and add a sibling `configs/tusl2c_wine_defconfig` (`glibc`, Wine 9.0, ALSA, evdev, minimal Xorg) when Phase P4/H7 begins.
3. **DX7 Graphics Backend: Fork Wine 9.0's Builtin `ddraw` → Replace `wined3d` with `libcelsius`:**
   - *Why not stock `ddraw → wined3d → OpenGL`?* Huge P3 CPU overhead translating DX7 → wined3d → OpenGL → NV11 (keep it only as a Wine 9.0 comparison baseline).
   - *Why not write `ddraw.dll` from scratch?* Rewriting 25 years of DirectDraw/D3D1–7 COM quirks, cooperative levels, surface loss, and execute buffers is a bottomless pit.
   - *Why fork Wine 9.0's builtin `ddraw`?* It's ~25,000 lines of battle-tested COM/DDraw/D3D1–7 frontend that calls only **128 of `wined3d`'s 348 exports** (Wine implements D3D7 inside `ddraw`; `d3dim700.dll` isn't even needed separately!).
   - **Architecture:**
     - Build as a **Wine builtin DLL** (with unixlib access to `/dev/dri/card0` — note `WINEDLLOVERRIDES="ddraw=n,b"` cannot host Unix-side driver calls).
     - Implement the 128 `wined3d` surface/state/device entry points over `libcelsius`, then bypass the shim on hot paths (`DrawPrimitive`, `DrawIndexedPrimitive`, `SetRenderState`, `SetTextureStageState`, vertex buffer locks) by mapping the NV11 pushbuffer & doorbell directly into the process (**zero Windows→Unix transition per draw call**!).
     - Hash-cache `D3DTSS_*` 2-stage setups → baked NV11 Register Combiner words; report 2 simultaneous textures and fail `ValidateDevice` cleanly for unsupported combos.
     - Direct 1:1 NV11 matches: 8 HW lights, 1-weight skinning (`D3DVBLEND_1WEIGHT`), DXT1/3/5, palettized textures, texture color-key.
     - Known hard corners to plan for: backbuffer CPU locks (slow VRAM reads — shadow-copy where needed), 8-bit palettized modes, D3D3–6 execute buffers, x87 FPU precision control (`D3DCREATE_FPU_PRESERVE`).
4. **Everything Else a Windows Game Needs:**
   - Enable `CONFIG_SOUND` + ALSA + board/PCI audio driver (e.g., ICH2 AC97 / CMI8738 / Sound Blaster Live) and `CONFIG_INPUT_EVDEV` in `board/tusl2c/linux.config`.
   - Start with lightweight **Xorg** for Wine's `winex11.drv` windowing; later optionally write a tiny **fullscreen KMS + `evdev` Wine display driver** for zero-compositor latency, lower RAM, and tear-free `NV_PCRTC_START` VBLANK page flips.

---

## 7. Phased Roadmap

### Pre-Hardware Phases (100% Doable Right Now Before Seeing Real Hardware!)
| Phase | Deliverable | Exit Gate |
|---|---|---|
| **P0** | Add Bochs (with NV15 GeForce2 Pro + VGA BIOS image) to our Docker builder; boot `p3-linux` inside Bochs | `p3_nv11_probe` / `nouveau` detects NV15 `0x0096` chip ID |
| **P1** | Generate `libcelsius` `0x0096` method headers, pushbuffer encoder, disassembler & validator from `envytools` `rnndb/graph/nv10_3d.xml` | Golden command streams match Mesa Amber's output for identical scenes |
| **P2** | Build `libcelsius` software reference backend (reusing MIT-licensed `envytools` Celsius T&L model) | Lighting, DOT3 bump, and shadow demos render; reference PNG checksums saved |
| **P3** | Write initial `nv11drm.ko`: PRAMIN, PFIFO, fences, `drm_mm` GEM (dual-pool VRAM), single-channel submission | Renders first triangle in Bochs NV15; survives repeated `modprobe`/`rmmod` and `kexec` |
| **P4** | Create `tusl2c_wine_defconfig` (`glibc` + Wine 9.0 `-march=pentium3 -mno-sse2`), extend `check-no-sse2.sh` to PE DLLs | 2D DirectDraw test `.exe` launches under `qemu-system-i386 -cpu pentium3`; zero SSE2 leaks |

*(Note: Bochs validates `0x0096` logic and PFIFO structure, but does NOT model AGP timing, real hardware hangs, vertex weighting, or NV11's second head.)*

### On-Hardware Phases (ASUS TUSL2-C + Real GeForce2 MX Over Gigabit SSH)
| Phase | Deliverable | Exit Gate |
|---|---|---|
| **H0** | First boot on TUSL2-C: capture `lspci -vvnn`, VBIOS dump, `0x100200` bus width (64-bit vs 128-bit!), `0x10020c` VRAM size, IDE UDMA mode; **prove `CONFIG_ITCO_WDT` + remote power-cycle recovery** | Machine reliably recovers from a deliberate hang with nobody physically present |
| **H1** | Load modular `nouveau` + Mesa Amber baseline with `mmiotrace` | Reference renders & kernel MMIO init traces archived |
| **H2** | Run `libcelsius` on `nouveau` backend + hardware microbenchmark suite | Every **`[hw-test]`** question answered: Z-reject before tex fetch, 16-bit color+Z24, vertex rate vs light count, AGP vs VRAM VBs, GPU-weighted shadow extrusion, pushbuffer `CALL` |
| **H3** | Switch `libcelsius` to our from-scratch `nv11drm.ko` (offscreen render targets + checksum readback first) | Matches H2 checksums bit-for-bit; passes overnight stress test + clean `kexec` cycles |
| **H4** | Add NV11 modesetting + VBLANK `NV_PCRTC_START` page flips (with `NVSetOwner` erratum, `arb.c` watermarks, cursor byte-swap) | Clean 640×480 through 1024×768 scanout with zero snow or hangs |
| **H5** | Showcase `libcelsius` engine demo: 8+ dynamic lights, DOT3 normal mapping, normalization cube maps, GPU-extruded stencil shadows | Hits target frame pacing within the measured bus bandwidth budget |
| **H6** | Ship custom lean `libGL` on `libcelsius` | Quake 1/2/3-era OpenGL game playable at native GF2 speed |
| **H7** | Fork Wine 9.0 builtin `ddraw` → `libcelsius` + ALSA audio + evdev input | Fixed target list of 3 real DX7 Windows `.exe` games running end-to-end at native GPU speed |

---

## 8. Confirmed Hardware & Target Games Profile

1. **Card:** GeForce2 MX with **64-bit DDR** (~2.66–2.9 GB/s effective bandwidth, matching 128-bit SDR — exact bus width & DDR bit confirmed via `0x100200` on first boot in H0). Comfortably supports ~7.5 full-screen layers/frame @ 640×480×32 or ~5.8 @ 1024×768×16 at 60 fps.
2. **Target Windows Games:**
   - **Unreal / UT99** (OpenGL 1.1/1.2 + Direct3D 7) — runs natively on custom `libGL` or DX7 `ddraw` fork.
   - **Vanilla WoW 1.12** (OpenGL `-opengl` mode + D3D9 fixed-function) — native OpenGL path works directly on `libGL`; D3D9 FFP supported via a thin fixed-function `d3d9` → `libcelsius` shim alongside `ddraw`.
   - **Need for Speed: Underground** & **Half-Life 2 (`-dxlevel 70`)** — use the **D3D9 API in fixed-function DX7 hardware mode** (HW T&L + 2-stage `SetTextureStageState`, zero shaders). Adding a lean FFP-only `d3d9` builtin shim over `libcelsius` (reusing the exact same `D3DTSS_*` → Register Combiner compiler as `ddraw`!) unlocks the entire 2002–2004 D3D9-FFP catalog at native GF2 speed.
3. **Wine `glibc` Profile:** Keep `musl` (`tusl2c_defconfig`) for ultra-lean bring-up and add a `glibc` profile (`tusl2c_wine_defconfig`) when Wine 9.0 work starts.
