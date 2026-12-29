# NV11 hardware microbenchmarks

Measured on 29 December 2026 on the target machine, with `nv11drm.ko` and libcelsius from this tree.

| | |
|---|---|
| Card | LeadTek GeForce2 MX400, NV11 rev b2, 64 MiB, AGP 4x (command `1f000104`) |
| Core clock | 199.7 MHz (`NVPLL` 0x0001fb09, 14.318 MHz crystal) |
| Memory PLL | 332.9 MHz (`MPLL` 0x00005d04) |
| Memory controller | `PFB_CFG0` 0x08c10110: 128 bit, SDR. The straps (0x80004c47) say 64 bit. |
| Host | Pentium III-S, 1470 MHz, ASUS TUSL2-C |

Source: [`celsius/tests/bench_hw.c`](../celsius/tests/bench_hw.c). To repeat:

```sh
make -C celsius CROSS=1 all            # builds build/p3/bench_hw, checks for SSE2
make -C celsius bench-hw               # optional: validates every stream on the software GPU
scp -O celsius/build/p3/bench_hw root@HOST:/tmp/nv11_bench
ssh root@HOST /tmp/nv11_bench          # about 3.5 minutes; or name groups: a b c d e f g w h
```

Every figure is the best of three runs of at least 150 ms, from the doorbell to the fence. The tables
are the output of the second of two complete passes. GPU figures differed by less than 2 % between the
passes, CPU copies by up to 5 %. The GPU logged no errors in either. 1 GB = 10^9 bytes, 1 MB = 10^6.
"bytes/pixel" is what the operation has to move; it is not measured.

## Findings

1. **Memory delivers at least 2.27 GB/s.** That rules out 64-bit SDR at 166 MHz, whose ceiling is
   1.33 GB/s: the straps are wrong and `PFB_CFG0` is right. It is 85 % of 2.66 GB/s. Bandwidth alone
   cannot tell 128-bit SDR from 64-bit DDR, which have the same peak; `PFB_CFG0` says SDR.
2. **16 bit is 1.7x to 1.9x faster than 32 bit** as soon as a pixel touches Z or blends. Only an opaque
   layer without Z gains nothing: it runs into the two pixel pipes (390 of 399 Mpixel/s).
3. **Colour and Z must be in different halves of VRAM.** In the same half, blending with a Z test drops
   from 185 to 27 Mpixel/s (6.9x). Opaque layers lose only 16 %. Tiling is worth another 1.7x.
4. **There is no early Z.** An expensive texture costs the same behind a wall as in front of it (15 and
   15 Mpixel/s; 7 and 7 with two). A Z prepass saves colour bandwidth, never texturing.
5. **The alpha test does save the framebuffer work.** Rejected pixels cost no blend and no Z write:
   387 instead of 185 to 188 Mpixel/s, the pixel pipes' limit.
6. **Lights decide the vertex rate.** 27.9 Mvertex/s without, 4.0 with 8 directional lights, 3.0 with 8
   point lights. One point light costs about as much as three directional ones.
7. **The vertex cache is a 16-entry FIFO**, for lists and strips alike. Blocks of **7** quads are the
   optimum (0.60 transforms per triangle); 8 is as bad as no reuse between rows (1.16).
8. **Indexed lists beat short strips.** Setup takes about 23.8 M triangles/s, and the degenerate ones that
   join strips count in full. At w = 3, unlit: list 23.7, strip 14.4 Mtriangle/s. With 8 lights, both
   are equal.
9. **Two-matrix weighting takes the eye-space w from modelview 0 only.** The infinite extrusion matrix
   does not work on NV11, the finite one does. Weighting costs 3.2x: 6.9 instead of 22.0 Mvertex/s.
10. **Upload through AGP memory.** The CPU writes 361 MB/s to AGP memory but 190 MB/s to VRAM, and
    `cel_copy` moves 683 MB/s from there. Use copies of 16 KiB or more. Never read VRAM with the CPU.
11. **DXT1 is the only format that is nearly free:** 307 Mpixel/s against 185 for A8R8G8B8 at 1:1, and
    2.6x faster when minified without mipmaps.

## What P3Mark gained from this

Measured on 30 December 2026 with `p3mark --present --frames 120` (vsync off) on the same machine, before and
after `demos/p3mark` was reworked along the findings above. FPS; the GPU logged no errors in any run.

| mode | build | 1 water | 2 DOT3 | 3 chrome | 4 portal | score |
|---|---|---:|---:|---:|---:|---:|
| 640x480x32 | before | 23.9 | 9.4 | 34.8 | 22.4 | 2046 |
| | after | 66.2 | 39.6 | 78.0 | 52.8 | 5732 |
| 800x600x32 | before | 20.4 | 6.2 | 30.7 | 16.3 | 1588 |
| | after | 50.5 | 26.6 | 63.3 | 37.3 | 4218 |
| 1024x768x32 | before | 16.0 | 4.0 | 24.7 | 10.9 | 1147 |
| | after | 35.3 | 16.5 | 46.2 | 24.4 | 2848 |
| 640x480x16 | after | 79.0 | 66.3 | 89.8 | 68.6 | 7538 |
| 800x600x16 | after | 63.4 | 46.5 | 76.5 | 50.6 | 5812 |
| 1024x768x16 | after | 47.3 | 30.7 | 59.8 | 35.0 | 4174 |

`--bpp 16` is new. It has no stencil, so scene 2 has no shadows there and its figures do not compare with
32 bit. `--profile` drains the GPU after every pass and prints the time each one took.

### Pipelined presentation

Also on 30 December 2026: `cel_display_present()` no longer drains the GPU before a flip. It queues the frame
in a third buffer and shows the one before, whose fence is all it waits for. In the same step, scenes 2 and 4
lost redundant CPU work. "before" is the "after" of the table above; "after" ran 15 s per scene, except
800x600x16 and 1024x768x16, which ran 120 frames.

| mode | build | 1 water | 2 DOT3 | 3 chrome | 4 portal | score |
|---|---|---:|---:|---:|---:|---:|
| 640x480x32 | before | 66.2 | 39.6 | 78.0 | 52.8 | 5732 |
| | after | 67.7 | 40.3 | 79.0 | 53.6 | 5830 |
| 800x600x32 | before | 50.5 | 26.6 | 63.3 | 37.3 | 4218 |
| | after | 51.4 | 27.0 | 63.8 | 37.6 | 4271 |
| 1024x768x32 | before | 35.3 | 16.5 | 46.2 | 24.4 | 2848 |
| | after | 35.8 | 16.8 | 46.3 | 24.4 | 2869 |
| 640x480x16 | before | 79.0 | 66.3 | 89.8 | 68.6 | 7538 |
| | after | 81.3 | 67.3 | 91.2 | 69.9 | 7683 |
| 800x600x16 | after | 64.8 | 47.0 | 77.7 | 51.8 | 5916 |
| 1024x768x16 | after | 48.1 | 30.9 | 60.5 | 35.6 | 4228 |
| 640x480x32, `--vsync` | before | 60.0 | 30.0 | 60.0 | 30.0 | 4242 |
| | after | 60.0 | 40.2 | 60.0 | 53.6 | 5278 |

- **Without vsync there is little to win**, 1 to 2 %: every scene is limited by the GPU, and the CPU was already
  recording while it worked. **With vsync it is 24 %**: two buffers round a frame up to whole refreshes.
- The price is one more frame of latency and a third colour buffer.
- CPU time to build a frame: scene 2 from 1.95 to 1.51 ms (vectors to the eye once per vertex, not once per
  light), scene 4 from 1.69 to 1.27 ms (the ribbons share one path; states already in effect are not sent again).

Two things the microbenchmarks above did not show:

- **Strips need their rows walked in the right direction.** Blocks of 7 quads fit the 16-entry FIFO only
  if every pair names the old vertex before the new one evicts it. The other way round the misses cascade:
  the water temple took 50.6 ms per frame with 7 columns, against 42.4 ms after `grid_strips()` was turned round.
- **Tile pitches that are odd multiples of 256 are slow at 16 bit.** 640x480x16 scored 6402 with a pitch of
  1280 and 7302 with 1536, 2048 or 4096; 800x600x16 went from 4446 (1792) to 5606 (2048). 32 bit does not
  care. `cel_tile_pitch()` now picks multiples of 512 only.

## a) VRAM bandwidth, 1024x768

| operation | Mpixel/s | bytes/pixel | GB/s |
|---|---:|---:|---:|
| 2D fill, 32 bpp (`cel_clear` colour) | 525 | 4 | 2.10 |
| 2D fill, Z24S8 (`cel_clear` depth + stencil) | 538 | 4 | 2.15 |
| 2D fill, 16 bpp | 1046 | 2 | 2.09 |
| 2D blit, 32 bpp, between two surfaces | 254 | 8 | 2.03 |
| 3D flat fill, 32 bpp | 367 | 4 | 1.47 |
| 3D additive blend, 32 bpp | 189 | 8 | 1.51 |
| 3D flat fill, Z test + write | 188 | 12 | 2.26 |
| 3D additive blend, Z test + write | 142 | 16 | 2.27 |
| textured quad, A8R8G8B8 1:1, nearest | 185 | 8 | 1.48 |
| textured quad, A8R8G8B8 1:1, nearest, blended | 124 | 12 | 1.49 |

## b) 16-bit versus 32-bit fill rate, Mpixel/s

| layer | R5G6B5 + Z16 | A8R8G8B8 + Z24S8 | ratio |
|---|---:|---:|---:|
| opaque, no Z | 390 | 364 | 1.07x |
| opaque, Z test + write | 358 | 188 | 1.90x |
| opaque, Z test only | 369 | 207 | 1.78x |
| alpha blend, no Z | 356 | 187 | 1.90x |
| alpha blend, Z test only | 348 | 185 | 1.88x |
| additive blend, Z test only | 349 | 185 | 1.88x |
| DXT1 bilinear, Z test + write | 297 | 163 | 1.82x |
| DXT1 bilinear, alpha blend, Z test only | 269 | 155 | 1.74x |

## c) Colour/Z placement, 32 bit, Mpixel/s (worst .. best of 8 distances between the buffers, 16 KiB steps if tiled, else 4 KiB)

| placement | opaque, Z test + write | alpha blend, Z test |
|---|---:|---:|
| Z in VRAM_HIGH, tiled (library default) | 188 | 185 |
| Z in VRAM_LOW, tiled | 157 | 27 |
| Z in VRAM_HIGH, linear | 107 | 110 |
| Z in VRAM_LOW, linear | 89 .. 91 | 32 .. 33 |

## d) Depth rejection against texturing, 32 bit, Mpixel/s

"behind": the Z buffer holds 0, every pixel fails. "in front": it holds 1.

| quad | texels per pixel step | in front | behind | behind, no colour writes |
|---|---:|---:|---:|---:|
| no texture | 0 | 207 | 302 | 386 |
| 1 texture (A8R8G8B8, nearest) | 1 | 126 | 191 | 313 |
| 1 texture (A8R8G8B8, nearest) | 8 | 15 | 15 | 16 |
| 2 textures, same | 1 | 72 | 81 | 113 |
| 2 textures, same | 8 | 7 | 7 | 7 |

## e) Alpha test, 32 bit, Mpixel/s

| layer | test off | on, all pass | on, all rejected | gain |
|---|---:|---:|---:|---:|
| opaque, no Z | 364 | 364 | 387 | 1.06x |
| additive blend, no Z | 187 | 187 | 386 | 2.06x |
| additive blend, Z test only | 185 | 185 | 386 | 2.09x |
| opaque, Z test + write | 188 | 188 | 386 | 2.05x |

## f1) Vertex fetch and transform, no lighting, culled triangles, Mvertex/s

| vertex | primitive | VRAM | AGP |
|---|---|---:|---:|
| position, 12-byte stride | one long strip (1 vertex each) | 22.0 | 22.0 |
| position, 12-byte stride | triangle list (3 vertices each) | 27.9 | 27.9 |
| position + normal, 32-byte stride | one long strip (1 vertex each) | 22.0 | 20.4 |
| position + normal, 32-byte stride | triangle list (3 vertices each) | 27.9 | 21.3 |

## f2) Hardware lights, strip from VRAM, Mvertex/s

| lights | directional | point | spot | point, local viewer + normalize |
|---:|---:|---:|---:|---:|
| 0 | 22.04 | 22.04 | 22.04 | 22.04 |
| 1 | 18.64 | 9.03 | 8.64 | 8.65 |
| 2 | 13.71 | 7.96 | 7.13 | 7.67 |
| 4 | 7.65 | 5.54 | 4.64 | 5.52 |
| 8 | 3.99 | 2.98 | 2.41 | 2.98 |

## f3) Post-transform vertex cache: indices cycling through K vertices

Transforms per index, from the time and the cost of one vertex with 8 point lights (336 ns).

| K | triangle list | triangle strip |
|---:|---:|---:|
| 6 | 0.06 | 0.17 |
| 7 | 0.05 | 0.16 |
| 8 | 0.05 | 0.16 |
| 9 | 0.05 | 0.16 |
| 10 | 0.05 | 0.16 |
| 11 | 0.05 | 0.15 |
| 12 | 0.05 | 0.15 |
| 13 | 0.05 | 0.15 |
| 14 | 0.05 | 0.14 |
| 15 | 0.05 | 0.14 |
| 16 | 0.05 | 0.14 |
| 17 | 1.01 | 1.01 |
| 18 | 1.02 | 1.02 |
| 19 | 1.02 | 1.01 |
| 20 | 1.01 | 1.02 |
| 21 | 1.01 | 1.01 |
| 22 | 1.01 | 1.01 |
| 23 | 1.01 | 1.01 |
| 24 | 1.02 | 1.02 |

## f4) Indexed 240x240-quad grid in blocks of w columns

"T&L": 8 point lights, transforms per triangle. "unlit": Mtriangle/s with no lights, from VRAM.

| w | list T&L | strip T&L | list unlit | strip unlit | strip indices per triangle |
|---:|---:|---:|---:|---:|---:|
| 2 | 0.84 | 0.78 | 23.7 | 11.9 | 2.00 |
| 3 | 0.69 | 0.69 | 23.7 | 14.4 | 1.67 |
| 4 | 0.65 | 0.65 | 23.3 | 15.8 | 1.50 |
| 5 | 0.63 | 0.62 | 23.7 | 17.1 | 1.40 |
| 6 | 0.61 | 0.60 | 23.3 | 17.9 | 1.33 |
| 7 | 0.60 | 0.59 | 23.7 | 18.4 | 1.29 |
| 8 | 1.16 | 1.14 | 23.7 | 19.1 | 1.25 |
| 10 | 1.14 | 1.12 | 23.7 | 19.8 | 1.20 |
| 12 | 1.12 | 1.10 | 23.7 | 20.5 | 1.17 |
| 240 | 1.04 | 1.02 | 14.9 | 15.1 | 1.01 |

## g) Texture formats, 1024x1024, opaque 32-bit target, no Z, Mpixel/s

| format | 1:1 bilinear | 2 textures 1:1 | 4x magnified | trilinear, between levels | 2x minified, no mipmaps |
|---|---:|---:|---:|---:|---:|
| DXT1 (4 bit) | 307 | 162 | 316 | 222 | 241 |
| DXT5 (8 bit) | 289 | 115 | 317 | 176 | 167 |
| R5G6B5 (16 bit) | 238 | 122 | 307 | 160 | 149 |
| A8R8G8B8 (32 bit) | 185 | 86 | 297 | 103 | 92 |

## h1) Two-matrix weighting

A quad with weight w, MV0 = identity, MV1 = identity but for its last element 0.5. If all four components are blended, w = 0 draws it at twice the distance.

| weight | MV1[3][3] | drawn at eye w = 1 | drawn at eye w = 0.5 |
|---:|---:|---|---|
| 1 | 0.5 | yes | no |
| 0 | 1 | yes | no |
| 0 | 0.5 | yes | no |

Shadow volume side extruded by MV1, 256x256: pixels in front of a wall 60 m away. The finite one uses distance 1000.

| matrix | hardware | software, w blended | software, w from MV0 |
|---|---:|---:|---:|
| `cel_mat4_shadow_extrude()` | 2820 | 2850 | 2850 |
| `cel_mat4_shadow_extrude_infinite()` | 3072 | 2850 | 3104 |

Throughput, unlit strip from VRAM, 32-byte stride: 22.0 Mvertex/s with one matrix, 6.9 Mvertex/s weighted.

## h2) GPU copies (`cel_copy`, M2MF), MB/s

| bytes per copy | AGP to VRAM | VRAM to AGP | VRAM to VRAM |
|---:|---:|---:|---:|
| 64 | 32 | 33 | 38 |
| 256 | 110 | 86 | 133 |
| 1024 | 287 | 150 | 332 |
| 4096 | 503 | 187 | 504 |
| 16384 | 625 | 198 | 564 |
| 65536 | 669 | 201 | 579 |
| 1048576 | 683 | 202 | 584 |
| 4194304 | 684 | 202 | 584 |

## h3) CPU copies, MB/s

| method | RAM to VRAM (WC) | RAM to AGP (WC) | 4 KiB in L1 to VRAM | 4 KiB in L1 to AGP | RAM to RAM |
|---|---:|---:|---:|---:|---:|
| libc `memcpy` | 190 | 361 | 216 | 665 | 212 |
| dword loop | 185 | 349 | 216 | 632 | 195 |
| SSE `movntps` + prefetch | 191 | 357 | 216 | 639 | 365 |

CPU reads (libc `memcpy` to RAM): 10.4 MB/s from VRAM, 44.1 MB/s from AGP memory.

## Notes on the tables

- **c)** All eight 16 KiB steps gave the same result, as did 4 KiB steps to within 2 %. So the conflict is
  not between the banks inside a chip; the two 32 MiB halves behave like two separately opened ranks.
  With Z in `VRAM_HIGH` the distance was not varied.
- **d)** Two effects mix at 1:1: a pixel behind the wall saves its colour write (126 to 191 with one
  texture). It is still not free, since masking the colour writes as well gives 313; the reason was not
  investigated. Only the 8x rows, limited by texture fetches, isolate the question of early Z, and there
  nothing changes.
- **f1, f2)** Zero-area triangles, all culled. One long strip makes one triangle per vertex and hits the
  setup limit at 22.0 M/s before the T&L unit's 27.9 M/s, so the rows for 0 and 1 directional lights
  understate T&L.
- **f1)** AGP becomes the limit at 32 bytes per vertex: 21.3 M x 32 bytes = 682 MB/s, the same as `cel_copy`.
- **f3)** Below 17 vertices the figure is not a transform rate but the setup limit.
- **h1)** The 30 pixels between hardware and software are probably the precision of the depth
  interpolation where the side meets the wall; that was not examined further.

## Hardware behaviour found along the way

Each was isolated with a probe on the card. The software GPU or the validator now catches the first three
and the M2MF limits, so such mistakes no longer need the card to show up.

| Behaviour | Consequence |
|---|---|
| Cube maps are looked up with (s, t, **q**); r is ignored | libcelsius copies r to q in the texture matrix; `cel_sampler.cube_q` skips that |
| `RT_FORMAT` has no Z16 bit; Z16 is implied by R5G6B5 | 0x113 raises `DATA_ERROR` (the value still takes effect); the library now sends 0x103 |
| M2MF needs a valid `DMA_NOTIFY` object | without one it copies, then hangs with `STATE_INVALID` |
| M2MF writes a 16-byte record at offset 16 of the notifier after every copy | the object must point at reserved memory |
| M2MF limits: pitch 32767, line length 0x3fffff, 2047 lines | one more raises `DATA_ERROR`; there is no 4096-byte limit |
| PRAMIN offset x is VRAM address (top - x), in 16-byte units | matters for any DMA object that points into PRAMIN |
| `USERD` `DMA_PUT` is write-only, reads 0 | read `CACHE1` or `RAMFC` |
| Any access to `USERD` of a channel with DMA mode off is taken for PIO | reads raise `RUNOUT`; writes would execute as methods |
