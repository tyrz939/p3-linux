# NV11 modesetting

`nv11drm.ko` drives the VGA connector of the GeForce2 MX through head 0. Measured on 30 December 2026
on the target machine (NV11 rev b2, Dell U2412M on VGA). The code is in
[`nv11drm_disp.c`](../drivers/nv11drm/nv11drm_disp.c); sequences follow nouveau's `dispnv04`.

```sh
modprobe nv11drm                 # modeset=0: render only
p3mark --present --loop          # all four scenes, 15 s each, until Ctrl-C
p3mark --vsync --scene 3         # tear-free
p3mark --present --bpp 16        # R5G6B5 + Z16: faster, but scene 2 has no shadows
cat /sys/kernel/debug/nv11drm/status
```

From C, with libcelsius: `cel_display_open()`, `cel_display_backbuffer()`, `cel_display_present()`,
`cel_display_finish()`, `cel_display_close()`; see `celsius.h`. There are three buffers if memory allows: a
frame is shown when the next one is presented, so the GPU can still be drawing it when the call returns.
`cel_display_finish()` shows the last one.

## Behaviour

- 640x480, 800x600 and 1024x768 at 60 Hz always exist. EDID adds more, up to a 165 MHz pixel clock.
- XRGB8888, ARGB8888 (alpha ignored) and RGB565, linear or tiled, from `VRAM_LOW` only.
- While the CRTC is off, the card shows the BIOS text mode and vgacon owns it. Closing the DRM file
  is enough to get there, so a crashed client leaves a usable console.
- A flip whose vertical blank does not come within 250 ms is made by hand and counted as `forced`.
- An interrupt source that keeps the line up, 1000 times within 250 ms, is masked: the sound card is on it, too.
- The first 256 KiB of VRAM hold the VGA text and font. The allocator never hands them out.

## Facts about the chip that nouveau does not document

1. **`0x600808` is the raster position**: line in bits 10:0, vertical blank in bit 16. `0x600868`,
   which nouveau reads, does not count lines on this chip.
2. **The vertical blank interrupt fires at the first blank line**, 0.3 ms before vsync at 640x480.
   With `PCRTC_CONFIG` = 2, writing `PCRTC_START` from it is free of tearing.
3. **The extended CRTC registers read as zero while CR1F is locked.** Unlock before saving them.
4. **DDC of the VGA connector** is CR3F (drive) and CR3E (sense) on head 0.
5. **The VGA planes are interleaved in VRAM**: plane p, offset o is byte 4·o + p.
6. **`PMC_INTR_0` lags behind.** Read right after `PCRTC_INTR_0` has been acknowledged, it still shows the
   vertical blank, although no second interrupt follows. One look there does not tell a stuck source.

## FIFO watermark

nouveau computes it from a bus width strap that is wrong on this board and from the memory PLL, which
runs at twice the SDRAM clock. The driver uses the measured width and clock and assumes slow pages.

To check for underflow without looking at the monitor, a test program showed a picture with a white
left and a black right half, kept the memory busy with clears and blits, and sampled the DAC's sense
comparator (`0x6013c2` bit 4) against the beam position. Any light in the right half is corruption.

| Watermark (bytes) | 640x480x32 | 1024x768x32 |
|---|---|---|
| as programmed | 288: clean | 472: clean |
| a quarter of that | clean | clean |
| 32 | up to 6 % wrong | up to 30 % wrong |
| 8 | up to 38 % wrong | up to 43 % wrong |

800x600x32, 1024x768x16 and 1920x1200x16 were clean as programmed and at a quarter, too. 1920x1200x32
was only tested without load.

## Not tested

- The forced flip, and the masking of a source that is really stuck: neither has happened yet.
- The `.shutdown` hook (reboot, kexec). It runs the same restore code as module removal, but with
  clients possibly still open.
- NV15. The driver stays render only there.
