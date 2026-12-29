// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * Modesetting for the NV11: head 0, the on-chip DAC and the VGA connector.
 *
 * Sequences and register values follow nouveau's dispnv04 (crtc.c, hw.c, dac.c,
 * arb.c). Head 1 is never touched: on this chip an unused head can hold a VPLL
 * far out of range, and merely reading its palette then locks up the machine.
 *
 * Text mode and KMS take turns. While the CRTC is off, the card shows the
 * BIOS's VGA text mode and vgacon owns it. Enabling the CRTC moves the consoles
 * to dummycon first; disabling it reloads the registers saved at probe time and
 * hands them back. A client that exits or dies loses its framebuffers, which
 * disables the CRTC, so its last close always ends at the text console.
 */
#include <linux/console.h>
#include <linux/font.h>
#include <linux/i2c.h>
#include <linux/i2c-algo-bit.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/screen_info.h>
#include <linux/seq_file.h>
#include <linux/vgaarb.h>
#include <linux/vt.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_edid.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modes.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_plane_helper.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

#include "nv11drm_drv.h"

static bool nv11_modeset = true;
module_param_named(modeset, nv11_modeset, bool, 0444);
MODULE_PARM_DESC(modeset, "Drive the VGA connector of an NV11 (default: true)");

/* 1920x1200 at 60 Hz: a quarter of the memory bandwidth, half of what the DAC does. */
#define NV11_MAX_PCLK_KHZ	165000

/* The VCO limits every NV11 VBIOS carries in its BMP table. */
#define NV11_VCO_MIN_KHZ	200000
#define NV11_VCO_MAX_KHZ	400000

#define NV11_CRTC_FIFO_BYTES	1536	/* per head on two-headed chips */

/* A flip waits for the next vblank, 23 ms away at the lowest refresh rate. */
#define NV11_FLIP_TIMEOUT_MS	250

/* Everything a mode set changes, in the form both directions load. */
struct nv11_mode_regs {
	/* PRAMDAC */
	u32 cursync;
	u32 vpll;
	u32 pll_select;
	u32 sel_clk;
	u32 general;
	u32 test;
	u32 tv_setup;
	u32 fp_tg;
	/* PCRTC */
	u32 engine_ctrl;
	u32 cursor;
	u32 r830;
	u32 r834;
	u32 config;
	u32 start;
	/* VGA */
	u8 misc;
	u8 sr[5];
	u8 cr[0x60];
	u8 gr[9];
	u8 ar[21];
	u8 lut[256][3];
};

struct nv11_disp {
	struct nv11_device *nv;
	struct drm_plane *plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
	struct i2c_adapter ddc;
	struct i2c_algo_bit_data ddc_bits;

	spinlock_t cr_lock;		/* CRTC index/data pairs */
	u8 cr_lock_state;		/* CR1F as found */
	u32 crystal_khz;
	bool saved;
	bool dead;			/* nv11_disp_fini() has been here */

	/*
	 * Who owns ENGINE_CTRL of head 0: a DDC transfer from start to end, or a
	 * change between text and graphics. Taken after nv11_hw_enter() and any
	 * modeset lock.
	 */
	struct mutex route_lock;
	bool text;			/* the saved VGA state is on screen */
	u32 ddc_route;			/* ENGINE_CTRL_I2C before the transfer */
	int ddc_idx;			/* the transfer's nv11_hw_enter() */

	struct nv11_mode_regs bios;
	struct nv11_mode_regs mode;
	u32 burst, lwm;			/* CRTC FIFO, bytes */
	u32 vtotal;			/* lines, for the interrupt handler */
	u32 line_us;			/* how long one takes, rounded up */

	/*
	 * Under drm->event_lock. A pending flip owns its event and one vblank
	 * reference; nv11_flip_finish() is the only place that gives them up.
	 */
	bool flip_pending;
	u32 flip_start;
	struct drm_pending_vblank_event *flip_event;
	const struct drm_crtc_commit *flip_commit;	/* whose flip; only compared */

	/* Also under event_lock: 64 bits take two loads on this CPU. */
	struct nv11_disp_stats {
		u64 vblanks, sync_flips, async_flips, late_flips, forced_flips;
	} stats;
};
#define crtc_to_disp(c) container_of(c, struct nv11_disp, crtc)

/* The extended CRTC registers, in the order nv_load_state_ext() writes them. */
static const u8 nv11_ext_cr[] = {
	NV_CR_RPC0, NV_CR_RPC1, NV_CR_LSR, NV_CR_PIXEL, NV_CR_HEB, NV_CR_ENH,
	NV_CR_FF, NV_CR_FFLWM, NV_CR_ILACE, NV_CR_SCRATCH3, NV_CR_SCRATCH4,
	NV_CR_EBR, NV_CR_CSB, NV_CR_4B, NV_CR_TVOUT_LATENCY,
};

/* ----------------------------------------------------------- VGA registers */

/* vgacon uses the same index register through port 0x3d4, also from IRQs. */
static u8 nv11_rd_cr_head(struct nv11_disp *d, int head, u8 i)
{
	unsigned long flags;
	u8 val;

	spin_lock_irqsave(&d->cr_lock, flags);
	nv_wr08(d->nv, NV_PRMCIO_CRX(head), i);
	val = nv_rd08(d->nv, NV_PRMCIO_CR(head));
	spin_unlock_irqrestore(&d->cr_lock, flags);
	return val;
}

static u8 nv11_rd_cr(struct nv11_disp *d, u8 i)
{
	return nv11_rd_cr_head(d, 0, i);
}

static void nv11_wr_cr(struct nv11_disp *d, u8 i, u8 val)
{
	unsigned long flags;

	spin_lock_irqsave(&d->cr_lock, flags);
	nv_wr08(d->nv, NV_PRMCIO_CRX(0), i);
	nv_wr08(d->nv, NV_PRMCIO_CR(0), val);
	spin_unlock_irqrestore(&d->cr_lock, flags);
}

static u8 nv11_rd_sr(struct nv11_disp *d, u8 i)
{
	nv_wr08(d->nv, NV_PRMVIO_SRX, i);
	return nv_rd08(d->nv, NV_PRMVIO_SR);
}

static void nv11_wr_sr(struct nv11_disp *d, u8 i, u8 val)
{
	nv_wr08(d->nv, NV_PRMVIO_SRX, i);
	nv_wr08(d->nv, NV_PRMVIO_SR, val);
}

/*
 * Bit 5 of the attribute index decides who owns the palette: set, the display;
 * clear, the CPU, and the screen shows the border colour meanwhile.
 */
static void nv11_palette_access(struct nv11_disp *d, bool cpu)
{
	nv_rd08(d->nv, NV_PRMCIO_INP0);
	nv_wr08(d->nv, NV_PRMCIO_ARX, cpu ? 0x00 : 0x20);
}

/* NVSetOwner(): route the VGA registers shared by both heads to head 0. */
static void nv11_own_head0(struct nv11_disp *d)
{
	/* CR44 is only safe to write after CR1F of both heads has been read. */
	nv11_rd_cr_head(d, 0, NV_CR_LOCK);
	nv11_rd_cr_head(d, 1, NV_CR_LOCK);
	nv11_wr_cr(d, NV_CR_OWNER, 0);
	/* Twice, or the change does not always stick. */
	nv11_wr_cr(d, NV_CR_OWNER_COMMIT, 0);
	nv11_wr_cr(d, NV_CR_OWNER_COMMIT, 0);
}

static void nv11_protect(struct nv11_disp *d, bool on)
{
	u8 sr1 = nv11_rd_sr(d, 1);

	if (on) {
		nv11_wr_sr(d, 0, 1);
		nv11_wr_sr(d, 1, sr1 | 0x20);
	} else {
		nv11_wr_sr(d, 1, sr1 & ~0x20);
		nv11_wr_sr(d, 0, 3);
	}
	nv11_palette_access(d, on);
}

/* ------------------------------------------------------ save and load state */

static void nv11_state_save(struct nv11_disp *d, struct nv11_mode_regs *r)
{
	struct nv11_device *nv = d->nv;
	int i;

	r->cursync = nv_rd32(nv, NV_PRAMDAC_CURSYNC);
	r->vpll = nv_rd32(nv, NV_PRAMDAC_VPLL1);
	r->pll_select = nv_rd32(nv, NV_PRAMDAC_PLL_SELECT);
	r->sel_clk = nv_rd32(nv, NV_PRAMDAC_SEL_CLK);
	r->general = nv_rd32(nv, NV_PRAMDAC_GENERAL_CONTROL);
	r->test = nv_rd32(nv, NV_PRAMDAC_TEST_CONTROL);
	r->tv_setup = nv_rd32(nv, NV_PRAMDAC_TV_SETUP);
	r->fp_tg = nv_rd32(nv, NV_PRAMDAC_FP_TG_CONTROL);

	r->engine_ctrl = nv_rd32(nv, NV_PCRTC_ENGINE_CTRL);
	r->cursor = nv_rd32(nv, NV_PCRTC_CURSOR_CONFIG);
	r->r830 = nv_rd32(nv, NV_PCRTC_830);
	r->r834 = nv_rd32(nv, NV_PCRTC_834);
	r->config = nv_rd32(nv, NV_PCRTC_CONFIG);
	r->start = nv_rd32(nv, NV_PCRTC_START);

	r->misc = nv_rd08(nv, NV_PRMVIO_MISC_RD);
	for (i = 0; i < 25; i++)
		r->cr[i] = nv11_rd_cr(d, i);
	for (i = 0; i < ARRAY_SIZE(nv11_ext_cr); i++)
		r->cr[nv11_ext_cr[i]] = nv11_rd_cr(d, nv11_ext_cr[i]);
	for (i = 0; i < ARRAY_SIZE(r->sr); i++)
		r->sr[i] = nv11_rd_sr(d, i);
	for (i = 0; i < ARRAY_SIZE(r->gr); i++) {
		nv_wr08(nv, NV_PRMVIO_GRX, i);
		r->gr[i] = nv_rd08(nv, NV_PRMVIO_GR);
	}

	nv11_palette_access(d, true);
	for (i = 0; i < ARRAY_SIZE(r->ar); i++) {
		nv_rd08(nv, NV_PRMCIO_INP0);
		nv_wr08(nv, NV_PRMCIO_ARX, i);
		r->ar[i] = nv_rd08(nv, NV_PRMCIO_AR_RD);
	}
	nv11_palette_access(d, false);

	nv_wr08(nv, NV_PRMDIO_PIXEL_MASK, 0xff);
	nv_wr08(nv, NV_PRMDIO_READ_ADDR, 0);
	for (i = 0; i < sizeof(r->lut); i++)
		((u8 *)r->lut)[i] = nv_rd08(nv, NV_PRMDIO_DATA);
}

/* setPLL_single(): the order keeps the VCO in range on the way. */
static void nv11_vpll_set(struct nv11_device *nv, u32 pll)
{
	u32 old = nv_rd32(nv, NV_PRAMDAC_VPLL1);
	u32 old_n = (old >> 8) & 0xff, old_m = old & 0xff;
	u32 n = (pll >> 8) & 0xff, m = pll & 0xff;

	if (old == pll)
		return;
	if (old_m && m && old_n / old_m < n / m)
		nv_wr32(nv, NV_PRAMDAC_VPLL1, (pll & 0xffff0000) | (old & 0xffff));
	else
		nv_wr32(nv, NV_PRAMDAC_VPLL1, (old & 0xffff0000) | (pll & 0xffff));
	nv_rd32(nv, NV_PRAMDAC_VPLL1);
	nv_wr32(nv, NV_PRAMDAC_VPLL1, pll);
}

/* nouveau_hw_load_state(). Takes the I2C route along, so no DDC transfer may run. */
static void nv11_state_load(struct nv11_disp *d, const struct nv11_mode_regs *r)
{
	struct nv11_device *nv = d->nv;
	int i;

	lockdep_assert_held(&d->route_lock);
	nv11_own_head0(d);
	nv11_protect(d, true);

	nv_wr32(nv, NV_PRAMDAC_CURSYNC, r->cursync);
	nv11_vpll_set(nv, r->vpll);
	nv_wr32(nv, NV_PRAMDAC_PLL_SELECT, r->pll_select);
	nv_wr32(nv, NV_PRAMDAC_SEL_CLK, r->sel_clk);
	nv_wr32(nv, NV_PRAMDAC_GENERAL_CONTROL, r->general);
	nv_wr32(nv, NV_PRAMDAC_TV_SETUP, r->tv_setup);
	nv_wr32(nv, NV_PRAMDAC_FP_TG_CONTROL, r->fp_tg);
	nv_wr32(nv, NV_PRAMDAC_TEST_CONTROL, r->test);

	nv_wr32(nv, NV_PCRTC_ENGINE_CTRL, r->engine_ctrl);
	nv_wr32(nv, NV_PCRTC_CURSOR_CONFIG, r->cursor);
	nv_wr32(nv, NV_PCRTC_830, r->r830);
	nv_wr32(nv, NV_PCRTC_834, r->r834);
	nv_wr32(nv, NV_PCRTC_CONFIG, r->config);
	for (i = 0; i < ARRAY_SIZE(nv11_ext_cr); i++)
		nv11_wr_cr(d, nv11_ext_cr[i], r->cr[nv11_ext_cr[i]]);
	nv_wr32(nv, NV_PCRTC_START, r->start);

	nv_wr08(nv, NV_PRMDIO_PIXEL_MASK, 0xff);
	nv_wr08(nv, NV_PRMDIO_WRITE_ADDR, 0);
	for (i = 0; i < sizeof(r->lut); i++)
		nv_wr08(nv, NV_PRMDIO_DATA, ((const u8 *)r->lut)[i]);

	nv_wr08(nv, NV_PRMVIO_MISC_WR, r->misc);
	/* Stay in reset and blanked until the end. */
	for (i = 1; i < ARRAY_SIZE(r->sr); i++)
		nv11_wr_sr(d, i, i == 1 ? r->sr[i] | 0x20 : r->sr[i]);

	/* CR11 bit 7 write-protects CR00-07; ascending order sets it last. */
	nv11_wr_cr(d, 0x11, r->cr[0x11] & ~0x80);
	for (i = 0; i < 25; i++)
		nv11_wr_cr(d, i, r->cr[i]);

	for (i = 0; i < ARRAY_SIZE(r->gr); i++) {
		nv_wr08(nv, NV_PRMVIO_GRX, i);
		nv_wr08(nv, NV_PRMVIO_GR, r->gr[i]);
	}
	nv11_palette_access(d, true);
	for (i = 0; i < ARRAY_SIZE(r->ar); i++) {
		nv_rd08(nv, NV_PRMCIO_INP0);
		nv_wr08(nv, NV_PRMCIO_ARX, i);
		nv_wr08(nv, NV_PRMCIO_ARX, r->ar[i]);
	}

	nv11_protect(d, false);
}

/* --------------------------------------------------------- the text console */

/*
 * Earlier drivers handed out the VRAM below the VGA planes, and the BIOS font
 * only exists there. If the glyphs for blank and full block are not what they
 * must be in any font, load the kernel's copy of the same code page 437 font.
 */
static void nv11_vga_font_check(struct nv11_device *nv)
{
	const struct font_desc *font;
	bool good = true;
	int c, y;

#define NV11_GLYPH(c, y) (nv->vram + 4 * ((c) * 32 + (y)) + 2)
	for (y = 0; y < 16; y++)
		good &= readb(NV11_GLYPH(' ', y)) == 0x00 && readb(NV11_GLYPH(0xdb, y)) == 0xff;
	if (good)
		return;

	font = find_font("VGA8x16");
	if (!font)
		return;
	for (c = 0; c < 256; c++) {
		for (y = 0; y < 32; y++)
			writeb(y < 16 ? ((const u8 *)font->data)[c * 16 + y] : 0,
			       NV11_GLYPH(c, y));
	}
#undef NV11_GLYPH
	wmb();	/* drain the write-combining buffers */
	drm_info(&nv->drm, "VGA font was overwritten, reloaded it\n");
}

/* Bind the consoles to vgacon, which repaints them, or to dummycon. */
static void nv11_console_bind(struct nv11_device *nv, bool vga)
{
#if IS_ENABLED(CONFIG_VGA_CONSOLE)
	if (!nv->vgacon)
		return;
	if (vga && nv->vram)
		nv11_vga_font_check(nv);
	console_lock();
	if (con_is_bound(&vga_con) != vga)
		do_take_over_console(vga ? &vga_con : &dummy_con, 0, MAX_NR_CONSOLES - 1, 1);
	console_unlock();
#endif
}

/* Before the firmware framebuffer is removed, which takes vgacon with it. */
void nv11_console_probe(struct nv11_device *nv)
{
#if IS_ENABLED(CONFIG_VGA_CONSOLE)
	console_lock();
	nv->vgacon = nv->pdev == vga_default_device() &&
		     screen_info_video_type(&screen_info) == VIDEO_TYPE_VGAC &&
		     con_is_bound(&vga_con);
	console_unlock();
#endif
}

/* For whoever gives up on, or never wanted, the display: text goes on. */
void nv11_console_restore(struct nv11_device *nv)
{
	nv11_console_bind(nv, true);
}

static void nv11_text_restore(struct nv11_disp *d)
{
	if (d->text)
		return;
	mutex_lock(&d->route_lock);
	nv11_state_load(d, &d->bios);
	d->text = true;
	mutex_unlock(&d->route_lock);
	nv11_console_bind(d->nv, true);
}

/* ---------------------------------------------------------- mode programming */

/*
 * getMNP_single() with the limits above; @khz is the pixel clock. 0 if nothing
 * comes within the 0.5 % that VESA allows.
 */
static u32 nv11_vpll_calc(const struct nv11_disp *d, u32 khz)
{
	const u32 ref = d->crystal_khz;
	u32 best = 0, best_delta = U32_MAX;
	u32 p, m, n;

	for (p = 0; p <= 4; p++) {
		u32 vco = khz << p;

		if (vco < NV11_VCO_MIN_KHZ || vco > NV11_VCO_MAX_KHZ)
			continue;
		for (m = 1; m <= 13; m++) {	/* keeps the PFD above 1 MHz */
			u32 out, delta;

			n = DIV_ROUND_CLOSEST(vco * m, ref);
			if (n < 1 || n > 255)
				continue;
			out = DIV_ROUND_CLOSEST(n * ref, m << p);
			delta = abs_diff(out, khz);
			if (delta < best_delta) {
				best_delta = delta;
				best = p << 16 | n << 8 | m;
			}
		}
	}
	return best_delta <= khz / 200 ? best : 0;
}

static u32 nv11_pll_khz(struct nv11_disp *d, u32 reg)
{
	u32 pll = nv_rd32(d->nv, reg);
	u32 m = max(pll & 0xff, 1u);

	return (d->crystal_khz * ((pll >> 8) & 0xff) / m) >> ((pll >> 16) & 7);
}

/*
 * nv10_calc_arb(): when the CRTC FIFO asks for memory (lwm) and how much it
 * takes at a time (burst). Too low a watermark shows up as sparkles under load.
 *
 * nouveau takes the bus width from a strap that is wrong on this board, the
 * PLL rate as the memory clock although the SDRAM runs at half of it, and page
 * miss timings from PFB_CFG1, which this VBIOS leaves at 0. Use the real width
 * and clock, and assume slow pages.
 */
static void nv11_calc_arb(struct nv11_disp *d, int pclk_khz, int bpp)
{
	struct nv11_device *nv = d->nv;
	const int burst_lat = 80;	/* ns another client may be held up */
	int mclk = max_t(int, nv11_pll_khz(d, NV_PRAMDAC_MPLL) / 2, 100000);
	int nvclk = max_t(int, nv11_pll_khz(d, NV_PRAMDAC_NVPLL), 100000);
	u32 cfg1 = nv_rd32(nv, NV_PFB_CFG1);
	int page_miss = max_t(int, ((cfg1 >> 4) & 0xf) + (cfg1 >> 31), 8);
	int fill = mclk * (nv->vram_width / 8);		/* kB/s */
	int drain = pclk_khz * (bpp / 8);		/* kB/s */
	int mclks = 18 + (nv->vram_ddr ? 1 : 2) * nv->vram_width / 32;
	int fill_lat, extra_lat, burst, min_lwm, max_lwm;

	fill_lat = mclks * 1000 * 1000 / mclk + 9 * 1000 * 1000 / nvclk +
		   4 * 1000 * 1000 / pclk_khz;
	extra_lat = (4 * page_miss + mclks + (bpp == 32 ? 8 : 4)) * 1000 * 1000 / mclk;
	extra_lat += fill_lat + extra_lat + burst_lat;	/* the other head */

	burst = burst_lat * (fill / 1000) / 1000;
	burst = rounddown_pow_of_two(clamp(burst, 16, 1024));

	min_lwm = (fill_lat + extra_lat) * (drain / 1000) / 1000 + 1;
	max_lwm = NV11_CRTC_FIFO_BYTES - burst + fill_lat * (drain / 1000) / 1000 +
		  burst * (drain / 1000) / (fill / 1000);
	d->burst = burst;
	d->lwm = clamp(min_lwm + 10 * (max_lwm - min_lwm) / 100, 8, NV11_CRTC_FIFO_BYTES - burst);
}

/* Move bit @from of @val to bit @to. */
#define NV11_BIT(val, from, to)	((((val) >> (from)) & 1) << (to))

/* nv_crtc_mode_set_vga() and nv_crtc_mode_set_regs() for a CRT */
static void nv11_mode_calc(struct nv11_disp *d, const struct drm_display_mode *m,
			   const struct drm_framebuffer *fb, u32 start)
{
	static const u8 sr[5] = { 0x00, 0x01, 0x0f, 0x00, 0x0e };
	static const u8 gr[9] = { [5] = 0x40, [6] = 0x05, [7] = 0x0f, [8] = 0xff };
	const struct nv11_mode_regs *bios = &d->bios;
	struct nv11_mode_regs *r = &d->mode;
	int hde = m->crtc_hdisplay / 8 - 1, hbs = hde;
	int hrs = m->crtc_hsync_start / 8 + 1, hre = m->crtc_hsync_end / 8 + 1;
	int hdt = m->crtc_htotal / 8 - 5, hbe = m->crtc_htotal / 8 - 1;
	int vde = m->crtc_vdisplay - 1, vbs = vde;
	int vrs = m->crtc_vsync_start - 1, vre = m->crtc_vsync_end - 1;
	int vdt = m->crtc_vtotal - 2, vbe = m->crtc_vtotal - 1;
	int pitch = fb->pitches[0] / 8;
	int bpp = fb->format->cpp[0] * 8;
	int i;

	*r = *bios;

	r->misc = 0x23;
	if (m->flags & DRM_MODE_FLAG_NHSYNC)
		r->misc |= 0x40;
	if (m->flags & DRM_MODE_FLAG_NVSYNC)
		r->misc |= 0x80;

	memcpy(r->sr, sr, sizeof(sr));
	memcpy(r->gr, gr, sizeof(gr));
	for (i = 0; i < 16; i++)
		r->ar[i] = i;
	r->ar[0x10] = 0x01;
	r->ar[0x11] = 0x00;
	r->ar[0x12] = 0x0f;
	r->ar[0x13] = 0x00;
	r->ar[0x14] = 0x00;

	memset(r->cr, 0, 25);
	r->cr[0x00] = hdt;
	r->cr[0x01] = hde;
	r->cr[0x02] = hbs;
	r->cr[0x03] = 0x80 | (hbe & 0x1f);
	r->cr[0x04] = hrs;
	r->cr[0x05] = NV11_BIT(hbe, 5, 7) | (hre & 0x1f);
	r->cr[0x06] = vdt;
	r->cr[0x07] = NV11_BIT(vdt, 8, 0) | NV11_BIT(vde, 8, 1) | NV11_BIT(vrs, 8, 2) |
		      NV11_BIT(vbs, 8, 3) | 0x10 | NV11_BIT(vdt, 9, 5) |
		      NV11_BIT(vde, 9, 6) | NV11_BIT(vrs, 9, 7);
	r->cr[0x09] = 0x40 | NV11_BIT(vbs, 9, 5);
	r->cr[0x10] = vrs;
	r->cr[0x11] = 0xa0 | (vre & 0x0f);
	r->cr[0x12] = vde;
	r->cr[0x13] = pitch;
	r->cr[0x15] = vbs;
	r->cr[0x16] = vbe;
	r->cr[0x17] = 0xc3;
	r->cr[0x18] = 0xff;

	r->cr[NV_CR_RPC0] = ((pitch >> 8) & 7) << 5;
	r->cr[NV_CR_RPC1] = m->crtc_hdisplay < 1280 ? 0x04 : 0x00;
	r->cr[NV_CR_LSR] = NV11_BIT(vdt, 10, 0) | NV11_BIT(vde, 10, 1) | NV11_BIT(vrs, 10, 2) |
			   NV11_BIT(vbs, 10, 3) | NV11_BIT(hbe, 6, 4);
	r->cr[NV_CR_HEB] = NV11_BIT(hdt, 8, 0) | NV11_BIT(hde, 8, 1) | NV11_BIT(hbs, 8, 2) |
			   NV11_BIT(hrs, 8, 3);
	r->cr[NV_CR_EBR] = 0;		/* line bit 11, no such modes */
	r->cr[NV_CR_ILACE] = 0xff;	/* not interlaced */
	r->cr[NV_CR_PIXEL] = bpp / 8 == 4 ? 3 : 2;
	r->cr[NV_CR_ENH] &= ~0x20;
	r->cr[NV_CR_SCRATCH3] = 0x22;	/* tells the VBIOS: CRT */
	r->cr[NV_CR_CSB] = 0;		/* digital vibrance */
	r->cr[NV_CR_4B] |= 0x80;
	r->cr[NV_CR_TVOUT_LATENCY] += 4;
	d->vtotal = m->crtc_vtotal;
	d->line_us = DIV_ROUND_UP(m->crtc_htotal * 1000, m->crtc_clock);
	nv11_calc_arb(d, m->crtc_clock, bpp);
	r->cr[NV_CR_FF] = ilog2(d->burst >> 4);
	r->cr[NV_CR_FFLWM] = d->lwm >> 3;

	r->engine_ctrl = NV_PCRTC_ENGINE_CTRL_I2C;
	r->cursor = NV_PCRTC_CURSOR_CONFIG_NV11;
	r->r830 = m->crtc_vdisplay - 3;
	r->r834 = m->crtc_vdisplay - 1;
	r->config = NV_PCRTC_CONFIG_START_HSYNC;
	r->start = start;

	r->cursync = BIT(25);
	r->vpll = nv11_vpll_calc(d, m->crtc_clock);
	r->pll_select = (bios->pll_select & ~NV_PRAMDAC_PLL_SELECT_TV) |
			NV_PRAMDAC_PLL_SELECT_PROG | NV_PRAMDAC_PLL_SELECT_VPLL1;
	r->sel_clk = bios->sel_clk & ~(5 << 16);
	r->general = NV_PRAMDAC_GENERAL_PIXMIX_ON | NV_PRAMDAC_GENERAL_VGA_STATE_SEL |
		     NV_PRAMDAC_GENERAL_BPC_8 | NV_PRAMDAC_GENERAL_PIPE_LONG |
		     (bpp == 16 ? NV_PRAMDAC_GENERAL_ALT_MODE : 0);
	r->test = NV_PRAMDAC_TEST_CONTROL_RUN;
	r->tv_setup = 0;
	r->fp_tg = NV_PRAMDAC_FP_TG_OFF;

	/* Identity; for 565 the missing low bits repeat the high ones. */
	for (i = 0; i < 256; i++) {
		r->lut[i][0] = bpp == 16 ? (i & 0xf8) | i >> 5 : i;
		r->lut[i][1] = bpp == 16 ? (i & 0xfc) | i >> 6 : i;
		r->lut[i][2] = r->lut[i][0];
	}
}

/*
 * DPMS off: the CRTC stops, so no picture, no sync pulses and no more reading from
 * the framebuffer. A mode set undoes all of it.
 */
static void nv11_blank(struct nv11_disp *d)
{
	nv11_wr_sr(d, 1, nv11_rd_sr(d, 1) | 0x20);
	nv11_wr_cr(d, 0x17, nv11_rd_cr(d, 0x17) & ~0x80);
	nv11_wr_cr(d, NV_CR_RPC1, nv11_rd_cr(d, NV_CR_RPC1) | 0xc0);
	nv11_rd_cr(d, NV_CR_RPC1);	/* it has arrived when we return */
}

/* -------------------------------------------------------------------- plane */

static const u32 nv11_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,	/* alpha is ignored */
	DRM_FORMAT_RGB565,
};

static u32 nv11_scanout_start(const struct drm_plane_state *state)
{
	const struct drm_framebuffer *fb = state->fb;

	return (u32)to_nv11_bo(fb->obj[0])->node.start + fb->offsets[0] +
	       (state->src.y1 >> 16) * fb->pitches[0] +
	       (state->src.x1 >> 16) * fb->format->cpp[0];
}

static int nv11_plane_check(struct drm_plane *plane, struct drm_atomic_state *state)
{
	struct drm_plane_state *new = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *crtc_state;
	int ret;

	if (!new->crtc)
		return 0;
	crtc_state = drm_atomic_get_new_crtc_state(state, new->crtc);
	ret = drm_atomic_helper_check_plane_state(new, crtc_state, DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING, false, true);
	if (ret)
		return ret;
	/* There is no way to show nothing but a blank screen. */
	if (!new->visible)
		return crtc_state->enable ? -EINVAL : 0;
	/* START has dword granularity. */
	return nv11_scanout_start(new) & 3 ? -EINVAL : 0;
}

/* The CRTC callbacks do the work, they know whether to wait for vblank. */
static void nv11_plane_update(struct drm_plane *plane, struct drm_atomic_state *state)
{
}

static const struct drm_plane_helper_funcs nv11_plane_helper = {
	.atomic_check = nv11_plane_check,
	.atomic_update = nv11_plane_update,
	.atomic_disable = nv11_plane_update,
};

static const struct drm_plane_funcs nv11_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.reset = drm_atomic_helper_plane_reset,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

/* --------------------------------------------------------------------- CRTC */

/* Still in the vertical blank, with time to get a new START in? */
static bool nv11_in_vblank(struct nv11_disp *d)
{
	u32 raster = nv_rd32(d->nv, NV_PCRTC_RASTER);

	return (raster & NV_PCRTC_RASTER_VBLANK) &&
	       (raster & NV_PCRTC_RASTER_LINE) + 2 < d->vtotal;
}

/*
 * The new START is written, or no longer matters: tell the client and drop the
 * vblank reference. Caller holds event_lock and has seen flip_pending.
 */
static void nv11_flip_finish(struct nv11_disp *d)
{
	lockdep_assert_held(&d->nv->drm.event_lock);

	d->flip_pending = false;
	if (d->flip_event)
		drm_crtc_send_vblank_event(&d->crtc, d->flip_event);
	d->flip_event = NULL;
	d->flip_commit = NULL;
	drm_crtc_vblank_put(&d->crtc);
}

/* PCRTC interrupt, already acknowledged. */
void nv11_disp_vblank(struct nv11_device *nv)
{
	struct nv11_disp *d = nv->disp;
	unsigned long flags;

	drm_crtc_handle_vblank(&d->crtc);

	spin_lock_irqsave(&nv->drm.event_lock, flags);
	d->stats.vblanks++;
	if (d->flip_pending) {
		/*
		 * START takes effect on the next line. If something kept
		 * interrupts off until the picture had begun, wait a frame
		 * rather than tear.
		 */
		if (nv11_in_vblank(d)) {
			nv_wr32(nv, NV_PCRTC_START, d->flip_start);
			d->stats.sync_flips++;
			nv11_flip_finish(d);
		} else {
			d->stats.late_flips++;
		}
	}
	spin_unlock_irqrestore(&nv->drm.event_lock, flags);
}

/*
 * The vblank interrupt never came, or always too late. Flip by hand, and only
 * report it once the CRTC has left the old buffer: its memory may be reused
 * right after. A CRTC that stands still never does, so switch it off then; the
 * next mode set starts it again. If @commit's own flip got done at the last
 * moment, the one that is pending now belongs to its successor: hands off.
 */
static void nv11_flip_force(struct nv11_disp *d, const struct drm_crtc_commit *commit)
{
	struct nv11_device *nv = d->nv;
	bool forced = false, moves = true;
	u32 line;

	spin_lock_irq(&nv->drm.event_lock);
	if (d->flip_pending && d->flip_commit == commit) {
		nv_wr32(nv, NV_PCRTC_START, d->flip_start);
		line = nv_rd32(nv, NV_PCRTC_RASTER) & NV_PCRTC_RASTER_LINE;
		/* START counts from the next line. Two have begun within two line
		 * times, 32 us each at 640x480; the third is for safety. */
		moves = nv_poll(3 * d->line_us,
				((nv_rd32(nv, NV_PCRTC_RASTER) & NV_PCRTC_RASTER_LINE) +
				 d->vtotal - line) % d->vtotal >= 2);
		if (!moves)
			nv11_blank(d);
		d->stats.forced_flips++;
		nv11_flip_finish(d);
		forced = true;
	}
	spin_unlock_irq(&nv->drm.event_lock);
	if (forced)
		drm_err_ratelimited(&nv->drm, "no vblank for %u ms, %s\n", NV11_FLIP_TIMEOUT_MS,
				    moves ? "flipped without it" :
				    "the CRTC stands still, switched it off");
}

/*
 * What the registers can hold, given the crtc_* timings that go into them. Clients
 * may ask at any time, even after shutdown, so this never looks at the card.
 */
static enum drm_mode_status nv11_timings_valid(const struct nv11_disp *d,
					       const struct drm_display_mode *m)
{
	if (READ_ONCE(d->nv->dying))
		return MODE_ERROR;
	if (m->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN | DRM_MODE_FLAG_DBLCLK))
		return MODE_NO_INTERLACE;
	if (m->vscan > 1)
		return MODE_NO_VSCAN;	/* nv11_mode_calc() repeats no lines */
	if (m->crtc_clock > NV11_MAX_PCLK_KHZ)
		return MODE_CLOCK_HIGH;
	if (m->crtc_clock < (NV11_VCO_MIN_KHZ >> 4))
		return MODE_CLOCK_LOW;

	/* The horizontal unit is 8 pixels; sync moves to a multiple of it. */
	if ((m->crtc_hdisplay & 7) || m->crtc_hdisplay < 320 || m->crtc_htotal > 4096)
		return MODE_H_ILLEGAL;
	if (m->crtc_hsync_start < m->crtc_hdisplay || m->crtc_hsync_end > m->crtc_htotal ||
	    m->crtc_htotal / 8 < m->crtc_hdisplay / 8 + 5)
		return MODE_H_ILLEGAL;
	if (m->crtc_hsync_end / 8 <= m->crtc_hsync_start / 8 ||
	    m->crtc_hsync_end / 8 - m->crtc_hsync_start / 8 > 31)
		return MODE_HSYNC_WIDE;		/* 5 bits */
	if (m->crtc_htotal / 8 - m->crtc_hdisplay / 8 > 127)
		return MODE_HBLANK_WIDE;	/* 7 bits */

	if (m->crtc_vdisplay < 200 || m->crtc_vtotal > 2048)
		return MODE_V_ILLEGAL;
	if (m->crtc_vsync_start < m->crtc_vdisplay || m->crtc_vsync_end > m->crtc_vtotal ||
	    m->crtc_vtotal < m->crtc_vdisplay + 2)
		return MODE_V_ILLEGAL;
	if (m->crtc_vsync_end <= m->crtc_vsync_start ||
	    m->crtc_vsync_end - m->crtc_vsync_start > 15)
		return MODE_VSYNC_WIDE;		/* 4 bits */
	if (m->crtc_vtotal - m->crtc_vdisplay > 255)
		return MODE_VBLANK_WIDE;	/* 8 bits */

	return nv11_vpll_calc(d, m->crtc_clock) ? MODE_OK : MODE_CLOCK_RANGE;
}

static enum drm_mode_status nv11_crtc_mode_valid(struct drm_crtc *crtc,
						 const struct drm_display_mode *mode)
{
	struct drm_display_mode m;

	/* Modes on a probe list do not have their crtc_* fields yet. */
	drm_mode_init(&m, mode);
	drm_mode_set_crtcinfo(&m, 0);
	return nv11_timings_valid(crtc_to_disp(crtc), &m);
}

static int nv11_crtc_check(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct drm_crtc_state *new = drm_atomic_get_new_crtc_state(state, crtc);
	struct nv11_disp *d = crtc_to_disp(crtc);

	if (!new->enable)
		return 0;
	if (READ_ONCE(d->nv->dying))
		return -ENODEV;
	/* The adjusted mode is what nv11_mode_calc() programs. */
	if (drm_atomic_crtc_needs_modeset(new) &&
	    nv11_timings_valid(d, &new->adjusted_mode) != MODE_OK)
		return -EINVAL;
	return drm_atomic_helper_check_crtc_primary_plane(new);
}

static void nv11_crtc_enable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct nv11_disp *d = crtc_to_disp(crtc);
	struct drm_plane_state *plane = drm_atomic_get_new_plane_state(state, d->plane);
	const struct drm_display_mode *m = &crtc->state->adjusted_mode;

	if (!plane)
		plane = d->plane->state;	/* DPMS on */
	if (WARN_ON(!plane->fb))
		return;

	if (d->text) {
		nv11_console_bind(d->nv, false);
		if (d->bios.fp_tg & NV_PRAMDAC_FP_TG_ON) {
			/* nv04_dfp_disable(): the VGA timing takes over again. */
			nv_wr32(d->nv, NV_PRAMDAC_FP_TG_CONTROL, NV_PRAMDAC_FP_TG_OFF);
			msleep(50);
		}
	}

	nv11_mode_calc(d, m, plane->fb, nv11_scanout_start(plane));
	mutex_lock(&d->route_lock);
	nv11_state_load(d, &d->mode);
	d->text = false;
	mutex_unlock(&d->route_lock);
	drm_dbg_kms(&d->nv->drm, "mode " DRM_MODE_FMT " vpll %08x burst %u lwm %u\n",
		    DRM_MODE_ARG(m), d->mode.vpll, d->burst, d->lwm);
	drm_crtc_vblank_on(crtc);
}

static void nv11_crtc_disable(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct nv11_disp *d = crtc_to_disp(crtc);
	struct drm_device *drm = crtc->dev;

	nv11_blank(d);

	/* Only still there if the interrupt never came. Its old buffer may be
	 * reused after this, and nothing reads it any more. */
	spin_lock_irq(&drm->event_lock);
	if (d->flip_pending)
		nv11_flip_finish(d);
	spin_unlock_irq(&drm->event_lock);

	drm_crtc_vblank_off(crtc);

	spin_lock_irq(&drm->event_lock);
	if (crtc->state->event && !crtc->state->active) {
		drm_crtc_send_vblank_event(crtc, crtc->state->event);
		crtc->state->event = NULL;
	}
	spin_unlock_irq(&drm->event_lock);
}

static void nv11_crtc_flush(struct drm_crtc *crtc, struct drm_atomic_state *state)
{
	struct nv11_disp *d = crtc_to_disp(crtc);
	struct drm_crtc_state *crtc_state = crtc->state;
	struct drm_plane_state *plane = drm_atomic_get_new_plane_state(state, d->plane);
	bool now = drm_atomic_crtc_needs_modeset(crtc_state) || crtc_state->async_flip || !plane;
	bool vblank = !WARN_ON(drm_crtc_vblank_get(crtc));

	if (!vblank)
		now = true;	/* no interrupt will come */

	spin_lock_irq(&crtc->dev->event_lock);
	/*
	 * Commits wait for the flip before them, so this takes two failures in a
	 * row. The older flip never reached the screen and never will.
	 */
	if (WARN_ON_ONCE(d->flip_pending))
		nv11_flip_finish(d);
	if (now) {
		if (plane && plane->fb)
			nv_wr32(d->nv, NV_PCRTC_START, nv11_scanout_start(plane));
		if (crtc_state->async_flip)
			d->stats.async_flips++;
		if (crtc_state->event)
			drm_crtc_send_vblank_event(crtc, crtc_state->event);
	} else {
		d->flip_start = nv11_scanout_start(plane);
		d->flip_event = crtc_state->event;
		d->flip_commit = state->crtcs[drm_crtc_index(crtc)].commit;
		d->flip_pending = true;
	}
	crtc_state->event = NULL;
	spin_unlock_irq(&crtc->dev->event_lock);

	if (now && vblank)
		drm_crtc_vblank_put(crtc);
}

static const struct drm_crtc_helper_funcs nv11_crtc_helper = {
	.mode_valid = nv11_crtc_mode_valid,
	.atomic_check = nv11_crtc_check,
	.atomic_enable = nv11_crtc_enable,
	.atomic_disable = nv11_crtc_disable,
	.atomic_flush = nv11_crtc_flush,
};

static int nv11_vblank_enable(struct drm_crtc *crtc)
{
	struct nv11_device *nv = to_nv11(crtc->dev);
	unsigned long flags;

	spin_lock_irqsave(&nv->hw_lock, flags);
	nv->irq_masked &= ~NV_PMC_INTR_PCRTC0;	/* a new start, if it was stuck */
	spin_unlock_irqrestore(&nv->hw_lock, flags);

	nv_wr32(nv, NV_PCRTC_INTR_0(0), NV_PCRTC_INTR_VBLANK);
	nv_wr32(nv, NV_PCRTC_INTR_EN_0(0), NV_PCRTC_INTR_VBLANK);
	return 0;
}

static void nv11_vblank_disable(struct drm_crtc *crtc)
{
	nv_wr32(to_nv11(crtc->dev), NV_PCRTC_INTR_EN_0(0), 0);
}

static const struct drm_crtc_funcs nv11_crtc_funcs = {
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.reset = drm_atomic_helper_crtc_reset,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	.enable_vblank = nv11_vblank_enable,
	.disable_vblank = nv11_vblank_disable,
};

/* ---------------------------------------------------------------- connector */

/* nvkm's nv04 I2C bus: a register pair with one bit per line. */
static void nv11_ddc_drive(struct nv11_disp *d, u8 bit, int state)
{
	u8 val = nv11_rd_cr(d, NV_CR_DDC_DRIVE);

	nv11_wr_cr(d, NV_CR_DDC_DRIVE, (state ? val | bit : val & ~bit) | 0x01);
}

static void nv11_ddc_setscl(void *data, int state)
{
	nv11_ddc_drive(data, 0x20, state);
}

static void nv11_ddc_setsda(void *data, int state)
{
	nv11_ddc_drive(data, 0x10, state);
}

static int nv11_ddc_getscl(void *data)
{
	return !!(nv11_rd_cr(data, NV_CR_DDC_SENSE) & 0x04);
}

static int nv11_ddc_getsda(void *data)
{
	return !!(nv11_rd_cr(data, NV_CR_DDC_SENSE) & 0x08);
}

/*
 * The port only answers while head 0 has it selected; text mode does not, and
 * gets its setting back. Mode changes and shutdown wait from pre to post, some
 * 30 ms for an EDID block, so neither can find the route changed under it.
 */
static int nv11_ddc_pre_xfer(struct i2c_adapter *adap)
{
	struct nv11_disp *d = container_of(adap, struct nv11_disp, ddc);
	int idx;

	if (!nv11_hw_enter(d->nv, &idx))
		return -ENODEV;
	mutex_lock(&d->route_lock);
	d->ddc_idx = idx;
	d->ddc_route = nv_mask(d->nv, NV_PCRTC_ENGINE_CTRL, NV_PCRTC_ENGINE_CTRL_I2C,
			       NV_PCRTC_ENGINE_CTRL_I2C) & NV_PCRTC_ENGINE_CTRL_I2C;
	return 0;
}

static void nv11_ddc_post_xfer(struct i2c_adapter *adap)
{
	struct nv11_disp *d = container_of(adap, struct nv11_disp, ddc);
	int idx = d->ddc_idx;

	nv_mask(d->nv, NV_PCRTC_ENGINE_CTRL, NV_PCRTC_ENGINE_CTRL_I2C, d->ddc_route);
	mutex_unlock(&d->route_lock);
	nv11_hw_exit(d->nv, idx);
}

static void nv11_ddc_fini(void *data)
{
	i2c_del_adapter(data);
}

static int nv11_ddc_init(struct nv11_disp *d)
{
	struct device *dev = d->nv->drm.dev;
	int ret;

	d->ddc_bits.data = d;
	d->ddc_bits.setsda = nv11_ddc_setsda;
	d->ddc_bits.setscl = nv11_ddc_setscl;
	d->ddc_bits.getsda = nv11_ddc_getsda;
	d->ddc_bits.getscl = nv11_ddc_getscl;
	d->ddc_bits.pre_xfer = nv11_ddc_pre_xfer;
	d->ddc_bits.post_xfer = nv11_ddc_post_xfer;
	d->ddc_bits.udelay = 10;
	d->ddc_bits.timeout = msecs_to_jiffies(3);

	d->ddc.owner = THIS_MODULE;
	d->ddc.dev.parent = dev;
	d->ddc.algo_data = &d->ddc_bits;
	strscpy(d->ddc.name, "nv11drm VGA DDC", sizeof(d->ddc.name));
	ret = i2c_bit_add_bus(&d->ddc);
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, nv11_ddc_fini, &d->ddc);
}

/* No EDID proves nothing: old monitors and cheap cables have no DDC. */
static int nv11_connector_detect(struct drm_connector *connector,
				 struct drm_modeset_acquire_ctx *ctx, bool force)
{
	return drm_probe_ddc(connector->ddc) ? connector_status_connected :
					       connector_status_unknown;
}

static int nv11_connector_get_modes(struct drm_connector *connector)
{
	static const struct { u16 w, h; } dmt[] = { { 1024, 768 }, { 800, 600 }, { 640, 480 } };
	const struct drm_edid *edid = drm_edid_read(connector);
	int i, count;

	drm_edid_connector_update(connector, edid);
	count = drm_edid_connector_add_modes(connector);
	drm_edid_free(edid);

	/* Every VGA monitor does these; duplicates are merged by the core. */
	for (i = 0; i < ARRAY_SIZE(dmt); i++) {
		struct drm_display_mode *m = drm_mode_find_dmt(connector->dev, dmt[i].w,
							       dmt[i].h, 60, false);

		if (!m)
			continue;
		if (!count && !i)
			m->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_probed_add(connector, m);
	}
	return count + ARRAY_SIZE(dmt);
}

static const struct drm_connector_helper_funcs nv11_connector_helper = {
	.detect_ctx = nv11_connector_detect,
	.get_modes = nv11_connector_get_modes,
};

static const struct drm_connector_funcs nv11_connector_funcs = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

/* -------------------------------------------------------------- mode config */

static struct drm_framebuffer *nv11_fb_create(struct drm_device *drm, struct drm_file *file,
					      const struct drm_mode_fb_cmd2 *cmd)
{
	struct nv11_device *nv = to_nv11(drm);
	struct drm_framebuffer *fb = drm_gem_fb_create(drm, file, cmd);
	struct nv11_bo *bo;

	if (IS_ERR(fb))
		return fb;

	bo = to_nv11_bo(fb->obj[0]);
	if (bo->domain != NV11_DOMAIN_VRAM_LOW) {
		drm_dbg_kms(drm, "framebuffer is not in VRAM_LOW\n");
		goto invalid;
	}
	/* The CRTC reads through the tile region, but does not know its pitch. */
	if (bo->tile >= 0 && fb->pitches[0] != nv->tile[bo->tile].pitch) {
		drm_dbg_kms(drm, "pitch %u of a buffer tiled at %u\n", fb->pitches[0],
			    nv->tile[bo->tile].pitch);
		goto invalid;
	}
	if ((fb->pitches[0] & 7) || fb->pitches[0] / 8 > 0x7ff) {
		drm_dbg_kms(drm, "pitch %u cannot be programmed\n", fb->pitches[0]);
		goto invalid;
	}
	return fb;

invalid:
	drm_framebuffer_put(fb);
	return ERR_PTR(-EINVAL);
}

/* Pitch and pixel format only change in a mode set, a flip just moves START. */
static int nv11_atomic_check(struct drm_device *drm, struct drm_atomic_state *state)
{
	struct drm_plane_state *old, *new;
	struct drm_plane *plane;
	int i;

	for_each_oldnew_plane_in_state(state, plane, old, new, i) {
		struct drm_crtc_state *crtc_state;

		if (!old->fb || !new->fb || !new->crtc)
			continue;
		if (old->fb->pitches[0] == new->fb->pitches[0] &&
		    old->fb->format->cpp[0] == new->fb->format->cpp[0])
			continue;
		crtc_state = drm_atomic_get_crtc_state(state, new->crtc);
		if (IS_ERR(crtc_state))
			return PTR_ERR(crtc_state);
		crtc_state->mode_changed = true;
	}
	return drm_atomic_helper_check(drm, state);
}

/*
 * Until the flip is done, the CRTC reads the old framebuffer, and the cleanup
 * that follows drops its last reference. The helper only waits and complains;
 * a flip that got lost has to be brought to its end first.
 *
 * After hw_done the next commit may free the CRTC state, so do not look there. The
 * reference in @state lasts as long as @state.
 */
static void nv11_wait_for_flip(struct nv11_disp *d, struct drm_atomic_state *state)
{
	struct drm_crtc_commit *commit = state->crtcs[drm_crtc_index(&d->crtc)].commit;

	if (commit && !wait_for_completion_timeout(&commit->flip_done,
						   msecs_to_jiffies(NV11_FLIP_TIMEOUT_MS)))
		nv11_flip_force(d, commit);
	drm_atomic_helper_wait_for_flip_done(&d->nv->drm, state);
}

static void nv11_commit_tail(struct drm_atomic_state *state)
{
	struct drm_device *drm = state->dev;
	struct nv11_disp *d = to_nv11(drm)->disp;

	drm_atomic_helper_commit_modeset_disables(drm, state);
	drm_atomic_helper_commit_modeset_enables(drm, state);
	drm_atomic_helper_commit_planes(drm, state, DRM_PLANE_COMMIT_ACTIVE_ONLY);
	/*
	 * Off for good, as opposed to DPMS off or the gap in a mode change.
	 * Uses the new state: nobody can swap in another before hw_done.
	 */
	if (!d->crtc.state->enable)
		nv11_text_restore(d);
	drm_atomic_helper_commit_hw_done(state);
	nv11_wait_for_flip(d, state);
	drm_atomic_helper_cleanup_planes(drm, state);
}

static const struct drm_mode_config_funcs nv11_mode_config_funcs = {
	.fb_create = nv11_fb_create,
	.atomic_check = nv11_atomic_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static const struct drm_mode_config_helper_funcs nv11_mode_config_helper = {
	.atomic_commit_tail = nv11_commit_tail,
};

/* ----------------------------------------------------------- setup, teardown */

static int nv11_kms_init(struct nv11_disp *d)
{
	struct drm_device *drm = &d->nv->drm;
	int ret;

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	drm->mode_config.min_width = 320;
	drm->mode_config.min_height = 200;
	drm->mode_config.max_width = 2048;
	drm->mode_config.max_height = 2048;
	drm->mode_config.preferred_depth = 24;
	drm->mode_config.async_page_flip = true;
	drm->mode_config.funcs = &nv11_mode_config_funcs;
	drm->mode_config.helper_private = &nv11_mode_config_helper;

	d->plane = __drmm_universal_plane_alloc(drm, sizeof(*d->plane), 0, 1, &nv11_plane_funcs,
						nv11_formats, ARRAY_SIZE(nv11_formats), NULL,
						DRM_PLANE_TYPE_PRIMARY, NULL);
	if (IS_ERR(d->plane))
		return PTR_ERR(d->plane);
	drm_plane_helper_add(d->plane, &nv11_plane_helper);

	ret = drmm_crtc_init_with_planes(drm, &d->crtc, d->plane, NULL, &nv11_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&d->crtc, &nv11_crtc_helper);

	ret = drmm_encoder_init(drm, &d->encoder, NULL, DRM_MODE_ENCODER_DAC, NULL);
	if (ret)
		return ret;
	d->encoder.possible_crtcs = drm_crtc_mask(&d->crtc);

	ret = nv11_ddc_init(d);
	if (ret)
		return ret;
	ret = drmm_connector_init(drm, &d->connector, &nv11_connector_funcs,
				  DRM_MODE_CONNECTOR_VGA, &d->ddc);
	if (ret)
		return ret;
	drm_connector_helper_add(&d->connector, &nv11_connector_helper);
	ret = drm_connector_attach_encoder(&d->connector, &d->encoder);
	if (ret)
		return ret;

	ret = drm_vblank_init(drm, 1);
	if (ret)
		return ret;
	drm_mode_config_reset(drm);
	return 0;
}

/* Runs after the interrupt handler is installed and the engines are up. */
int nv11_disp_init(struct nv11_device *nv)
{
	struct drm_device *drm = &nv->drm;
	struct nv11_disp *d;
	int ret;

	if (nv->chipset != 0x11 || !nv11_modeset) {
		drm->driver_features &= ~(DRIVER_MODESET | DRIVER_ATOMIC);
		nv11_console_restore(nv);
		return 0;
	}

	d = drmm_kzalloc(drm, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->nv = nv;
	spin_lock_init(&d->cr_lock);
	ret = drmm_mutex_init(drm, &d->route_lock);
	if (ret)
		return ret;
	d->crystal_khz = nv_rd32(nv, NV_PEXTDEV_BOOT_0) & NV_PEXTDEV_BOOT_0_CRYSTAL_14318 ?
			 14318 : 13500;

	/* While locked, the extended registers read as zero. */
	d->cr_lock_state = nv11_rd_cr(d, NV_CR_LOCK);
	nv11_wr_cr(d, NV_CR_LOCK, NV_CR_LOCK_UNLOCK);
	nv11_own_head0(d);
	nv11_state_save(d, &d->bios);
	d->saved = true;
	d->text = true;
	nv->vgacon &= d->bios.cr[NV_CR_PIXEL] == 0;
	nv->disp = d;

	ret = nv11_kms_init(d);
	if (ret) {
		drm_err(drm, "modesetting setup failed: %d\n", ret);
		return ret;
	}

	/* Removing the firmware framebuffer has also removed vgacon. */
	nv11_console_bind(nv, true);
	drm_info(drm, "VGA connector on head 0, text mode saved%s\n",
		 nv->vgacon ? "" : ", no VGA console to hand back");
	return 0;
}

/* Read the EDID once, so that sysfs is right before the first client asks. */
void nv11_disp_probe(struct nv11_device *nv)
{
	struct drm_device *drm = &nv->drm;
	struct nv11_disp *d = nv->disp;
	int modes;

	if (!d)
		return;
	mutex_lock(&drm->mode_config.mutex);
	modes = d->connector.funcs->fill_modes(&d->connector, drm->mode_config.max_width,
					       drm->mode_config.max_height);
	drm_info(drm, "%s: %s, %d modes\n", d->connector.name,
		 d->connector.status == connector_status_connected ? "monitor found over DDC" :
		 "no DDC, assuming a monitor that takes the VESA modes", modes);
	mutex_unlock(&drm->mode_config.mutex);
}

/* Back to the state the BIOS left. Rendering has ended, and no client gets in. */
void nv11_disp_fini(struct nv11_device *nv)
{
	struct nv11_disp *d = nv->disp;

	if (!d || !d->saved || d->dead)
		return;
	d->dead = true;

	if (nv->drm.mode_config.funcs && d->crtc.state)
		drm_atomic_helper_shutdown(&nv->drm);
	nv_wr32(nv, NV_PCRTC_INTR_EN_0(0), 0);
	nv_wr32(nv, NV_PCRTC_INTR_0(0), NV_PCRTC_INTR_VBLANK);

	nv11_text_restore(d);		/* if the shutdown commit failed */
	if (d->cr_lock_state == 0)
		nv11_wr_cr(d, NV_CR_LOCK, NV_CR_LOCK_LOCK);
}

void nv11_disp_show(struct nv11_device *nv, struct seq_file *m)
{
	struct nv11_disp *d = nv->disp;
	struct drm_crtc *crtc = &d->crtc;
	struct nv11_disp_stats stats;

	spin_lock_irq(&nv->drm.event_lock);
	stats = d->stats;
	spin_unlock_irq(&nv->drm.event_lock);

	drm_modeset_lock(&crtc->mutex, NULL);
	if (crtc->state->active) {
		const struct drm_display_mode *mode = &crtc->state->adjusted_mode;

		seq_printf(m, "display:    %s@%d %u bpp, pitch %u, vpll %08x, fifo burst %u lwm %u\n",
			   mode->name, drm_mode_vrefresh(mode), d->mode.cr[NV_CR_PIXEL] == 3 ? 32 : 16,
			   (d->mode.cr[0x13] | (d->mode.cr[NV_CR_RPC0] >> 5) << 8) * 8,
			   d->mode.vpll, d->burst, d->lwm);
	} else {
		seq_printf(m, "display:    %s\n", d->text ? "VGA text" : "off");
	}
	drm_modeset_unlock(&crtc->mutex);
	seq_printf(m, "scanout:    start %08x raster %08x\n", nv_rd32(nv, NV_PCRTC_START),
		   nv_rd32(nv, NV_PCRTC_RASTER));
	seq_printf(m, "vblank:     %llu irqs, flips %llu sync %llu async %llu late %llu forced\n",
		   stats.vblanks, stats.sync_flips, stats.async_flips, stats.late_flips,
		   stats.forced_flips);
}
