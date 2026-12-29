// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * nv11drm - DRM driver for one GeForce2 MX (NV11), or the NV15 that Bochs
 * emulates. NV11 also gets modesetting (nv11drm_disp.c); on NV15 whatever mode
 * the BIOS or vesafb set stays on screen.
 *
 * This file: PCI probe, chip detection, engine reset, interrupts, shutdown and
 * debugfs.
 */
#include <linux/aperture.h>
#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/seq_file.h>

#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>

#include "nv11drm_drv.h"

/* ---------------------------------------------------------- chip detection */

static int nv11_detect(struct nv11_device *nv)
{
	resource_size_t bar1_size = pci_resource_len(nv->pdev, 1);
	u32 cfg0;

	nv->boot0 = nv_rd32(nv, NV_PMC_BOOT_0);
	nv->chipset = (nv->boot0 & 0x1ff00000) >> 20;
	if (nv->chipset != 0x11 && nv->chipset != 0x15) {
		drm_err(&nv->drm, "unsupported chipset, PMC_BOOT_0 %08x\n", nv->boot0);
		return -ENODEV;
	}

	nv->vram_size = nv_rd32(nv, NV_PFB_CSTATUS) & NV_PFB_CSTATUS_SIZE;
	if (nv->vram_size < SZ_16M || nv->vram_size > bar1_size) {
		drm_err(&nv->drm, "implausible VRAM size %u MiB (BAR1 is %u MiB)\n",
			nv->vram_size >> 20, (u32)(bar1_size >> 20));
		return -ENODEV;
	}
	nv->vram_usable = nv->vram_size - NV_PRAMIN_SIZE;
	nv->vram_split = nv->vram_size / 2;

	cfg0 = nv_rd32(nv, NV_PFB_CFG0);
	nv->vram_ddr = cfg0 & NV_PFB_CFG0_DDR;
	switch (FIELD_GET(NV_PFB_CFG0_WIDTH, cfg0)) {
	case NV_PFB_CFG0_WIDTH_128:
		nv->vram_width = 128;
		break;
	case NV_PFB_CFG0_WIDTH_32:
		nv->vram_width = 32;
		break;
	default:
		nv->vram_width = 64;
		break;
	}
	return 0;
}

static void nv11_banner(struct nv11_device *nv)
{
	u32 strap = nv_rd32(nv, NV_PEXTDEV_BOOT_0);

	drm_info(&nv->drm, "NV%02X rev %02x (boot0 %08x), Celsius 3D class 0x0096, irq %d\n",
		 nv->chipset, nv->boot0 & 0xff, nv->boot0, nv->pdev->irq);
	/*
	 * PFB_CFG0 is what the memory controller really uses; the strap is what
	 * nouveau's arb.c reads. Print both, bandwidth planning depends on it.
	 */
	drm_info(&nv->drm, "VRAM %u MiB, %u-bit %s (PFB_CFG0 %08x; straps %08x say %d-bit)\n",
		 nv->vram_size >> 20, nv->vram_width, nv->vram_ddr ? "DDR" : "SDR",
		 nv_rd32(nv, NV_PFB_CFG0), strap,
		 strap & NV_PEXTDEV_BOOT_0_RAM_WIDTH_128 ? 128 : 64);
	drm_info(&nv->drm, "VRAM_LOW %08x-%08x, VRAM_HIGH %08x-%08x, PRAMIN 512 KiB at the top\n",
		 0, nv->vram_split - 1, nv->vram_split, nv->vram_usable - 1);
	if (nv->gart.bridge)
		drm_info(&nv->drm, "AGP aperture %u MiB at %pa, command %08x\n",
			 nv->gart.size >> 20, &nv->gart.base, nv11_agp_command(nv));
	else
		drm_info(&nv->drm, "PCI GART %u MiB\n", nv->gart.size >> 20);
	if (nv->vram_mtrr < 0 || nv->gart.mtrr < 0)
		drm_warn(&nv->drm, "no write-combining MTRR for %s, uploads will be slow\n",
			 nv->vram_mtrr < 0 ? "VRAM" : "AGP");
}

/* ------------------------------------------------------------ engine setup */

/* Keep PTIMER ticking at the rate the VBIOS chose (nv04_timer_init()). */
static void nv11_timer_init(struct nv11_device *nv, u32 n, u32 d)
{
	if (!n || !d) {
		n = 1;
		d = 1;
	}
	while (n > 0xffff || d > 0xffff) {
		n >>= 1;
		d >>= 1;
	}
	nv_wr32(nv, NV_PTIMER_INTR_EN_0, 0);
	nv_wr32(nv, NV_PTIMER_NUMERATOR, n);
	nv_wr32(nv, NV_PTIMER_DENOMINATOR, d);
}

/* Interrupt sources this driver never uses. Head 0 belongs to nv11drm_disp.c. */
static void nv11_mask_unused_irqs(struct nv11_device *nv)
{
	int heads = nv->chipset == 0x11 ? 2 : 1;
	int i;

	for (i = nv->disp ? 1 : 0; i < heads; i++) {
		nv_wr32(nv, NV_PCRTC_INTR_EN_0(i), 0);
		nv_wr32(nv, NV_PCRTC_INTR_0(i), 0xffffffff);
	}
	nv_wr32(nv, NV_PVIDEO_INTR_EN, 0);
	nv_wr32(nv, NV_PVIDEO_INTR, 0xffffffff);
	nv_wr32(nv, NV_PTIMER_INTR_EN_0, 0);
	nv_wr32(nv, NV_PTIMER_INTR_0, 0xffffffff);
	nv_wr32(nv, NV_PBUS_GPIO_INTR_EN, 0);
	nv_wr32(nv, NV_PBUS_GPIO_INTR, 0xffffffff);
	nv_wr32(nv, NV_PBUS_INTR_EN_0, 0);
	nv_wr32(nv, NV_PBUS_INTR_0, 0xffffffff);
}

/*
 * Bring the card into a known state no matter what ran before: a cold boot,
 * vesafb, nouveau, or a previous kernel that kexec'd us without a re-POST.
 * nvkm_agp_preinit() followed by nv04_mc_init().
 */
static void nv11_hw_reset(struct nv11_device *nv)
{
	const u32 engines = NV_PMC_ENABLE_PFIFO | NV_PMC_ENABLE_PGRAPH | NV_PMC_ENABLE_PTIMER;
	u32 n = nv_rd32(nv, NV_PTIMER_NUMERATOR);
	u32 d = nv_rd32(nv, NV_PTIMER_DENOMINATOR);

	nv_wr32(nv, NV_PMC_INTR_EN_0, 0);

	/* The engine reset has to happen with bus mastering off. */
	pci_clear_master(nv->pdev);
	nv11_gart_disable(nv);
	nv_mask(nv, NV_PMC_ENABLE, engines, 0);
	nv_rd32(nv, NV_PMC_ENABLE);
	nv_wr32(nv, NV_PMC_ENABLE, 0xffffffff);
	nv_rd32(nv, NV_PMC_ENABLE);
	nv_wr32(nv, NV_PBUS_PCI(NV_PCI_ROM_SHADOW), 1);	/* ROM access off */

	nv11_mask_unused_irqs(nv);
	nv11_timer_init(nv, n, d);
	pci_set_master(nv->pdev);	/* back on: also resets the AGP state */
}

/*
 * Keep our handler out of a register sequence that takes too long to run with
 * interrupts off: the card stays silent, everybody else on the line does not
 * notice, and pending sources fire again afterwards. nv->lock held.
 */
void nv11_irq_hold(struct nv11_device *nv)
{
	unsigned long flags;

	spin_lock_irqsave(&nv->hw_lock, flags);
	nv->irq_off = true;
	nv_wr32(nv, NV_PMC_INTR_EN_0, 0);
	nv_rd32(nv, NV_PMC_INTR_EN_0);
	spin_unlock_irqrestore(&nv->hw_lock, flags);
}

void nv11_irq_release(struct nv11_device *nv)
{
	unsigned long flags;

	spin_lock_irqsave(&nv->hw_lock, flags);
	if (!nv->quiet) {
		nv->irq_off = false;
		memset(nv->irq_watch, 0, sizeof(nv->irq_watch));
		nv->irq_suspect = 0;
		nv->irq_masked = 0;
		nv_wr32(nv, NV_PMC_INTR_EN_0, 1);
	}
	spin_unlock_irqrestore(&nv->hw_lock, flags);
}

/*
 * Recover from a hang. Everything the engines held is lost, so the caller must
 * already have stopped the channel. Process context, caller holds nv->lock.
 */
void nv11_engine_reset(struct nv11_device *nv)
{
	const u32 engines = NV_PMC_ENABLE_PFIFO | NV_PMC_ENABLE_PGRAPH;

	atomic_inc(&nv->resets);
	nv11_irq_hold(nv);
	nv11_fifo_halt(nv);
	nv_mask(nv, NV_PMC_ENABLE, engines, 0);
	nv_rd32(nv, NV_PMC_ENABLE);
	nv_mask(nv, NV_PMC_ENABLE, engines, engines);
	nv_rd32(nv, NV_PMC_ENABLE);
	nv11_gr_init(nv);
	nv11_fifo_init(nv);
	nv11_irq_release(nv);
}

/* What the queue gets to finish at shutdown before it is cut off. */
#define NV11_SHUTDOWN_DRAIN_MS	100

/*
 * First half of the way out: no more rendering, whatever state the GPU is in.
 * Everything here is bounded and nothing waits for a client. The display keeps
 * its interrupt, turning the CRTC off needs it.
 */
static void nv11_render_halt(struct nv11_device *nv)
{
	unsigned long flags;

	mutex_lock(&nv->lock);
	if (!nv->halted) {
		if (!nv11_channel_freeze(nv, NV11_SHUTDOWN_DRAIN_MS))
			drm_warn(&nv->drm, "PGRAPH busy at shutdown (status %08x), forcing reset\n",
				 nv_rd32(nv, NV_PGRAPH_STATUS));

		/* From here on nobody but us touches PFIFO, PGRAPH and USERD. */
		spin_lock_irqsave(&nv->hw_lock, flags);
		WRITE_ONCE(nv->halted, true);
		nv->gr_load = false;
		spin_unlock_irqrestore(&nv->hw_lock, flags);

		nv11_irq_hold(nv);
		nv11_fifo_halt(nv);
		nv11_gr_idle(nv, NV11_IDLE_US);
		nv_wr32(nv, NV_PGRAPH_INTR_EN, 0);
		nv_wr32(nv, NV_PGRAPH_INTR, 0xffffffff);
		/* Hold both in reset. The next driver enables them again. */
		nv_mask(nv, NV_PMC_ENABLE, NV_PMC_ENABLE_PFIFO | NV_PMC_ENABLE_PGRAPH, 0);
		nv_rd32(nv, NV_PMC_ENABLE);
		nv11_irq_release(nv);
	}
	mutex_unlock(&nv->lock);
	wake_up_all(&nv->fence_wq);

	/* Both see halted and leave the hardware alone if they still run. */
	cancel_delayed_work_sync(&nv->watchdog);
	cancel_work_sync(&nv->fault_work);
}

/*
 * Stop the GPU for good. After this returns it issues no bus cycles and raises
 * no interrupts, so a kexec'd kernel can safely reuse every page: kexec does
 * not reset the card, and a live pushbuffer would keep writing to RAM that now
 * belongs to the new kernel. Works on a hung GPU too, all waits are bounded:
 * rendering ends first, so nothing the display code waits for can depend on it.
 * Idempotent; used by both .shutdown and .remove.
 *
 * Buffers may be freed at any time meanwhile. nv11_bo_free() does all of it under
 * nv->lock: before halted it waits for the GPU, after that there is no DMA left
 * that could reach the pages.
 */
static void nv11_quiesce(struct nv11_device *nv)
{
	unsigned long flags;
	int i;

	WRITE_ONCE(nv->dying, true);
	nv11_render_halt(nv);
	/* Whoever got in before that finishes: DDC, debugfs, new buffers. */
	synchronize_srcu(&nv->hw_srcu);
	nv11_disp_fini(nv);

	mutex_lock(&nv->lock);
	if (nv->quiet) {
		mutex_unlock(&nv->lock);
		return;
	}

	spin_lock_irqsave(&nv->hw_lock, flags);
	nv->quiet = true;
	nv->irq_off = true;
	nv_wr32(nv, NV_PMC_INTR_EN_0, 0);
	nv_rd32(nv, NV_PMC_INTR_EN_0);

	/* Whoever drives the framebuffer next expects plain linear VRAM. */
	for (i = 0; i < NV11_TILE_REGIONS; i++) {
		nv_wr32(nv, NV_PFB_TILE(i), 0);
		nv_wr32(nv, NV_PFB_TLIMIT(i), 0);
		nv_wr32(nv, NV_PFB_TSIZE(i), 0);
	}
	nv11_mask_unused_irqs(nv);
	spin_unlock_irqrestore(&nv->hw_lock, flags);

	nv11_gart_disable(nv);
	pci_clear_master(nv->pdev);
	mutex_unlock(&nv->lock);
	cancel_work_sync(&nv->fault_work);	/* the last bus error, if any */

	/* User mappings of BAR1, the aperture and USERD must not outlive this. */
	unmap_mapping_range(nv->drm.anon_inode->i_mapping, 0, 0, 1);

	/* The next kernel sizes its own MTRRs; leave it none of ours. */
	arch_phys_wc_del(nv->gart.mtrr);
	arch_phys_wc_del(nv->vram_mtrr);
	nv->gart.mtrr = 0;
	nv->vram_mtrr = 0;
}

/* -------------------------------------------------------------- interrupts */

/* Note a fault for nv11_fault_work(). Caller holds hw_lock. */
void nv11_fault(struct nv11_device *nv, enum nv11_fault_kind kind, const u32 *arg,
		unsigned int nr)
{
	if (nv->nr_faults < NV11_FAULTS) {
		struct nv11_fault *f = &nv->fault[nv->nr_faults++];

		f->kind = kind;
		memset(f->arg, 0, sizeof(f->arg));
		if (nr)
			memcpy(f->arg, arg, nr * sizeof(*arg));
	} else {
		nv->faults_lost++;
	}
	queue_work(system_long_wq, &nv->fault_work);
}

/* Everything an interrupt asks for that takes longer than a few registers. */
static void nv11_fault_work(struct work_struct *work)
{
	struct nv11_device *nv = container_of(work, struct nv11_device, fault_work);
	struct nv11_channel *ch = &nv->chan;
	struct nv11_fault fault[NV11_FAULTS];
	unsigned int i, nr, lost;

	/* First of all, PGRAPH is waiting. */
	mutex_lock(&nv->lock);
	if (!nv->halted && ch->active && !ch->stopped) {
		if (READ_ONCE(ch->dead))
			nv11_channel_kill(nv, "lost its pushbuffer");
		else if (READ_ONCE(nv->gr_load) && !nv11_gr_load_context(nv, ch->chid))
			nv11_channel_kill(nv, "got no PGRAPH context");
	}
	mutex_unlock(&nv->lock);

	spin_lock_irq(&nv->hw_lock);
	nr = nv->nr_faults;
	lost = nv->faults_lost;
	memcpy(fault, nv->fault, nr * sizeof(*fault));
	nv->nr_faults = 0;
	nv->faults_lost = 0;
	spin_unlock_irq(&nv->hw_lock);

	for (i = 0; i < nr; i++) {
		switch (fault[i].kind) {
		case NV11_FAULT_GR:
		case NV11_FAULT_GR_CHANNEL:
			nv11_gr_report(nv, &fault[i]);
			break;
		case NV11_FAULT_BUS:
			drm_err_ratelimited(&nv->drm, "PBUS bus error\n");
			break;
		case NV11_FAULT_STUCK:
			drm_err(&nv->drm, "interrupt source %08x does not clear, %s\n",
				fault[i].arg[0], fault[i].arg[1] ?
				"even masked; all GPU interrupts are off" : "masked");
			break;
		default:
			nv11_fifo_report(nv, &fault[i]);
			break;
		}
	}
	if (lost)
		drm_err_ratelimited(&nv->drm, "%u more GPU errors not shown\n", lost);
}

/*
 * So many in a row and in so little time only come from a source that raises the
 * line again as soon as we let go of it. A single look proves nothing: PMC still
 * shows a vblank right after PCRTC has been told to drop it.
 */
#define NV11_IRQ_STUCK_MAX	1000
#define NV11_IRQ_STUCK_TIME	(HZ / 4)

/*
 * We answer "handled" for a source that stays up, so the kernel never notices
 * and would call us forever, on a line that others need. Switch it off where it
 * comes from; the others go on. The watchdog and the flip timeout pick up what
 * then goes missing.
 *
 * PMC itself only has one switch for all sources. That is for one that has been
 * masked and still stays up just as long again; an engine reset lifts it.
 */
static void nv11_irq_quarantine(struct nv11_device *nv, u32 source)
{
	const u32 arg[] = { source, !!(nv->irq_masked & source) };

	nv11_fault(nv, NV11_FAULT_STUCK, arg, ARRAY_SIZE(arg));
	if (nv->irq_masked & source) {
		nv->irq_off = true;
		return;
	}
	nv->irq_masked |= source;

	if (source == NV_PMC_INTR_PGRAPH)
		nv_wr32(nv, NV_PGRAPH_INTR_EN, 0);
	else if (source == NV_PMC_INTR_PFIFO)
		nv_wr32(nv, NV_PFIFO_INTR_EN_0, 0);
	else if (source == NV_PMC_INTR_PBUS)
		nv_wr32(nv, NV_PBUS_INTR_EN_0, 0);
	else if (source == NV_PMC_INTR_PCRTC0)
		nv_wr32(nv, NV_PCRTC_INTR_EN_0(0), 0);
}

/*
 * @stuck were still up after they had been handled. Each source counts for
 * itself, and starts over once it is seen down. Caller holds hw_lock.
 */
static void nv11_irq_track(struct nv11_device *nv, u32 stuck)
{
	unsigned long scan = stuck | nv->irq_suspect;
	unsigned int i;

	for_each_set_bit(i, &scan, 32) {
		struct nv11_irq_watch *w = &nv->irq_watch[i];

		if (!(stuck & BIT(i))) {
			w->count = 0;
			continue;
		}
		if (!w->count || time_after(jiffies, w->since + NV11_IRQ_STUCK_TIME)) {
			w->since = jiffies;
			w->count = 0;
		}
		if (++w->count >= NV11_IRQ_STUCK_MAX) {
			w->count = 0;
			nv11_irq_quarantine(nv, BIT(i));
		}
	}
	nv->irq_suspect = stuck;
}

static irqreturn_t nv11_irq(int irq, void *arg)
{
	struct nv11_device *nv = arg;
	irqreturn_t ret = IRQ_NONE;
	bool vblank = false, wake = false;
	u32 stat, unused;

	spin_lock(&nv->hw_lock);
	if (nv->irq_off)
		goto out;

	/* nv04_mc_intr_unarm(): the shared line drops while we work. */
	nv_wr32(nv, NV_PMC_INTR_EN_0, 0);
	nv_rd32(nv, NV_PMC_INTR_EN_0);
	stat = nv_rd32(nv, NV_PMC_INTR_0);
	if (stat == 0xffffffff || !stat)
		goto rearm;
	ret = IRQ_HANDLED;

	if (!nv->halted) {
		if (stat & NV_PMC_INTR_PGRAPH)
			nv11_gr_intr(nv);
		if (stat & NV_PMC_INTR_PFIFO)
			nv11_fifo_intr(nv);
		/* A vblank says nothing about fences. */
		wake = stat & (NV_PMC_INTR_PGRAPH | NV_PMC_INTR_PFIFO);
	}
	if (stat & NV_PMC_INTR_PBUS) {
		u32 bus = nv_rd32(nv, NV_PBUS_INTR_0);

		if (bus & NV_PBUS_INTR_BUS_ERROR)
			nv11_fault(nv, NV11_FAULT_BUS, NULL, 0);
		nv_wr32(nv, NV_PBUS_INTR_0, bus);
	}

	unused = stat & (NV_PMC_INTR_PCRTC0 | NV_PMC_INTR_PCRTC1 | NV_PMC_INTR_PVIDEO |
			 NV_PMC_INTR_PTIMER);
	if ((stat & NV_PMC_INTR_PCRTC0) && nv->disp) {
		u32 crtc = nv_rd32(nv, NV_PCRTC_INTR_0(0));

		nv_wr32(nv, NV_PCRTC_INTR_0(0), crtc);
		vblank = crtc & NV_PCRTC_INTR_VBLANK;
		unused &= ~NV_PMC_INTR_PCRTC0;
	}
	if (unused) {
		/* Somebody re-enabled these behind our back (VBIOS, X11 vesa). */
		nv11_mask_unused_irqs(nv);
		if (!(nv->irq_masked & NV_PMC_INTR_PBUS))
			nv_wr32(nv, NV_PBUS_INTR_EN_0, NV_PBUS_INTR_BUS_ERROR);
	}

	nv11_irq_track(nv, stat & nv_rd32(nv, NV_PMC_INTR_0));
	if (wake)
		wake_up_all(&nv->fence_wq);
rearm:
	if (!nv->irq_off)
		nv_wr32(nv, NV_PMC_INTR_EN_0, 1);
out:
	spin_unlock(&nv->hw_lock);
	/* Takes the DRM event and vblank locks, which must not nest in ours. */
	if (vblank)
		nv11_disp_vblank(nv);
	return ret;
}

/* ----------------------------------------------------------------- debugfs */

static int nv11_status_show(struct seq_file *m, void *unused)
{
	static const char * const pool_name[NV11_POOLS] = { "vram_low", "vram_high", "gart" };
	struct nv11_device *nv = m->private;
	struct nv11_channel *ch = &nv->chan;
	pid_t pid;
	int i, idx;

	/* Registers are off limits from here on, or behind nv->lock and halted. */
	if (!nv11_hw_enter(nv, &idx)) {
		seq_puts(m, "GPU halted\n");
		return 0;
	}

	seq_printf(m, "chipset:    NV%02X rev %02x\n", nv->chipset, nv->boot0 & 0xff);
	seq_printf(m, "vram:       %u MiB, %u-bit %s\n", nv->vram_size >> 20, nv->vram_width,
		   nv->vram_ddr ? "DDR" : "SDR");
	seq_printf(m, "gart:       %s, %u MiB", nv->gart.bridge ? "AGP" : "PCI",
		   nv->gart.size >> 20);
	if (nv->gart.bridge)
		seq_printf(m, " at %pa, agp command %08x", &nv->gart.base, nv11_agp_command(nv));
	seq_putc(m, '\n');
	seq_printf(m, "mtrr:       vram %d, agp %d (negative: failed, 0: not needed)\n",
		   nv->vram_mtrr, nv->gart.mtrr);

	mutex_lock(&nv->mm_lock);
	for (i = 0; i < NV11_POOLS; i++)
		seq_printf(m, "%-11s %llu bytes free of %llu\n", pool_name[i],
			   nv->pool_size[i] - nv->pool_used[i], nv->pool_size[i]);
	for (i = 0; i < NV11_TILE_REGIONS; i++) {
		if (nv->tile[i].addr)
			seq_printf(m, "tile %d:     %08x-%08x pitch %04x status %08x\n", i,
				   nv->tile[i].addr & ~(u32)NV_PFB_TILE_ENABLE, nv->tile[i].limit,
				   nv->tile[i].pitch, nv_rd32(nv, NV_PFB_TSTATUS(i)));
	}
	mutex_unlock(&nv->mm_lock);

	if (nv->disp)
		nv11_disp_show(nv, m);
	else
		seq_puts(m, "display:    render only\n");

	mutex_lock(&nv->lock);
	seq_printf(m, "channels:   %d active%s\n", ch->active, nv->halted ? " (GPU halted)" : "");
	if (nv->halted) {
		/* The engines are held in reset, do not touch their registers. */
		mutex_unlock(&nv->lock);
		nv11_hw_exit(nv, idx);
		return 0;
	}
	if (ch->active) {
		u32 get, put;

		nv11_channel_get_put(nv, &get, &put);
		rcu_read_lock();
		pid = pid_nr(rcu_dereference(ch->owner->pid));
		rcu_read_unlock();
		seq_printf(m, "channel %u:  pid %d get %08x put %08x ref %08x%s\n", ch->chid,
			   pid, get, put,
			   nv11_channel_reference(nv),
			   ch->dead ? " DEAD" : "");
	}

	seq_printf(m, "pfifo:      caches %08x mode %08x push1 %08x dma_push %08x dma_state %08x cache1_status %08x\n",
		   nv_rd32(nv, NV_PFIFO_CACHES), nv_rd32(nv, NV_PFIFO_MODE),
		   nv_rd32(nv, NV_PFIFO_CACHE1_PUSH1), nv_rd32(nv, NV_PFIFO_CACHE1_DMA_PUSH),
		   nv_rd32(nv, NV_PFIFO_CACHE1_DMA_STATE), nv_rd32(nv, NV_PFIFO_CACHE1_STATUS));
	seq_printf(m, "pgraph:     status %08x ctx_control %08x ctx_user %08x intr %08x nsource %08x nstatus %08x\n",
		   nv_rd32(nv, NV_PGRAPH_STATUS), nv_rd32(nv, NV_PGRAPH_CTX_CONTROL),
		   nv_rd32(nv, NV_PGRAPH_CTX_USER), nv_rd32(nv, NV_PGRAPH_INTR),
		   nv_rd32(nv, NV_PGRAPH_NSOURCE), nv_rd32(nv, NV_PGRAPH_NSTATUS));
	mutex_unlock(&nv->lock);
	seq_printf(m, "errors:     pgraph %d pfifo %d resets %d\n", atomic_read(&nv->gr_errors),
		   atomic_read(&nv->fifo_errors), atomic_read(&nv->resets));
	seq_printf(m, "recovery:   hangs %d context irqs %d\n", atomic_read(&nv->hangs),
		   atomic_read(&nv->gr_loads));

	nv11_hw_exit(nv, idx);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(nv11_status);

/* -------------------------------------------------------------- DRM driver */

static int nv11_get_param_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct nv11_device *nv = to_nv11(drm);
	struct drm_nv11_get_param *args = data;

	if (args->pad)
		return -EINVAL;

	switch (args->param) {
	case NV11_PARAM_CHIPSET:
		args->value = nv->chipset;
		return 0;
	case NV11_PARAM_VRAM_SIZE:
		args->value = nv->vram_size;
		return 0;
	case NV11_PARAM_VRAM_DDR:
		args->value = nv->vram_ddr;
		return 0;
	case NV11_PARAM_VRAM_BUS_WIDTH:
		args->value = nv->vram_width;
		return 0;
	case NV11_PARAM_AGP_SIZE:
		args->value = nv->gart.size;
		return 0;
	case NV11_PARAM_CLASS_3D:
		args->value = 0x0096;
		return 0;
	case NV11_PARAM_VRAM_SPLIT:
		args->value = nv->vram_split;
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct drm_ioctl_desc nv11_ioctls[] = {
	DRM_IOCTL_DEF_DRV(NV11_GET_PARAM, nv11_get_param_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(NV11_GEM_NEW, nv11_gem_new_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(NV11_CHANNEL_NEW, nv11_channel_new_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(NV11_WAIT_FENCE, nv11_wait_fence_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(NV11_CHANNEL_FREE, nv11_channel_free_ioctl, DRM_RENDER_ALLOW),
};

static const struct drm_driver nv11_drm_driver = {
	.driver_features = DRIVER_GEM | DRIVER_RENDER | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops = &nv11_fops,
	.ioctls = nv11_ioctls,
	.num_ioctls = ARRAY_SIZE(nv11_ioctls),
	.name = NV11_DRM_NAME,
	.desc = "GeForce2 MX (NV11) / NV15 Celsius",
	.date = "20261230",
	.major = 1,
	.minor = 1,
};

/* --------------------------------------------------------------------- PCI */

/* Runs after the last file, and so the last mapping of the page, is gone. */
static void nv11_snapshot_free(struct drm_device *drm, void *page)
{
	free_page((unsigned long)page);
}

static void nv11_hw_srcu_fini(struct drm_device *drm, void *srcu)
{
	cleanup_srcu_struct(srcu);
}

static int nv11_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct nv11_device *nv;
	int ret;

	nv = devm_drm_dev_alloc(dev, &nv11_drm_driver, struct nv11_device, drm);
	if (IS_ERR(nv))
		return PTR_ERR(nv);
	nv->pdev = pdev;

	/* vesafb owns BAR1 until told otherwise. */
	nv11_console_probe(nv);
	ret = aperture_remove_conflicting_pci_devices(pdev, NV11_DRM_NAME);
	if (ret)
		goto console;

	spin_lock_init(&nv->hw_lock);
	init_waitqueue_head(&nv->fence_wq);
	INIT_DELAYED_WORK(&nv->watchdog, nv11_watchdog);
	INIT_WORK(&nv->fault_work, nv11_fault_work);
	nv->irq_off = true;	/* the line is shared, so the handler may run early */
	ret = init_srcu_struct(&nv->hw_srcu);
	if (!ret)
		ret = drmm_add_action_or_reset(&nv->drm, nv11_hw_srcu_fini, &nv->hw_srcu);
	if (!ret)
		ret = drmm_mutex_init(&nv->drm, &nv->lock);
	if (!ret)
		ret = drmm_mutex_init(&nv->drm, &nv->mm_lock);
	if (ret)
		goto console;
	nv->chan.stopped = true;
	nv->chan.snapshot = (u32 *)get_zeroed_page(GFP_KERNEL);
	if (!nv->chan.snapshot) {
		ret = -ENOMEM;
		goto console;
	}
	ret = drmm_add_action_or_reset(&nv->drm, nv11_snapshot_free, nv->chan.snapshot);
	if (ret)
		goto console;

	ret = pcim_enable_device(pdev);
	if (ret)
		goto console;
	ret = pci_request_regions(pdev, NV11_DRM_NAME);
	if (ret)
		goto console;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto console;
	if (pci_resource_len(pdev, 0) < NV_MMIO_SIZE) {
		ret = dev_err_probe(dev, -ENODEV, "BAR0 is too small\n");
		goto console;
	}

	nv->mmio_phys = pci_resource_start(pdev, 0);
	nv->vram_phys = pci_resource_start(pdev, 1);
	nv->mmio = devm_ioremap(dev, nv->mmio_phys, NV_MMIO_SIZE);
	if (!nv->mmio) {
		ret = -ENOMEM;
		goto console;
	}

	ret = nv11_detect(nv);
	if (ret)
		goto console;

	/* From here on nv11_quiesce() is the way out: it undoes both MTRRs. */
	nv->vram_mtrr = arch_phys_wc_add(nv->vram_phys, pci_resource_len(pdev, 1));
	nv->vram = devm_ioremap_wc(dev, nv->vram_phys, nv->vram_usable);
	if (!nv->vram) {
		ret = -ENOMEM;
		goto quiesce;
	}

	ret = nv11_gart_probe(nv);
	if (ret)
		goto quiesce;
	nv11_hw_reset(nv);
	ret = nv11_pramin_init(nv);
	if (ret)
		goto quiesce;
	ret = nv11_gem_init(nv);
	if (ret)
		goto quiesce;
	ret = nv11_gart_init(nv);
	if (ret)
		goto quiesce;

	ret = devm_request_irq(dev, pdev->irq, nv11_irq, IRQF_SHARED, NV11_DRM_NAME, nv);
	if (ret) {
		drm_err(&nv->drm, "cannot get irq %d: %d\n", pdev->irq, ret);
		goto quiesce;
	}

	nv11_gr_init(nv);
	nv11_fifo_init(nv);
	nv_wr32(nv, NV_PBUS_INTR_EN_0, NV_PBUS_INTR_BUS_ERROR);
	nv11_irq_release(nv);

	nv11_banner(nv);

	ret = nv11_disp_init(nv);
	if (ret)
		goto quiesce;

	pci_set_drvdata(pdev, nv);
	ret = drm_dev_register(&nv->drm, 0);
	if (ret)
		goto quiesce;

	nv->debugfs = debugfs_create_dir(NV11_DRM_NAME, NULL);
	debugfs_create_file("status", 0444, nv->debugfs, nv, &nv11_status_fops);
	nv11_disp_probe(nv);
	return 0;

quiesce:
	nv11_quiesce(nv);
console:
	nv11_console_restore(nv);
	return ret;
}

static void nv11_remove(struct pci_dev *pdev)
{
	struct nv11_device *nv = pci_get_drvdata(pdev);

	debugfs_remove_recursive(nv->debugfs);
	/* DMA ends first. The clients may stay, with nothing behind them. */
	nv11_quiesce(nv);
	drm_dev_unplug(&nv->drm);
}

/* Reboot, poweroff and, most importantly, kexec. */
static void nv11_shutdown(struct pci_dev *pdev)
{
	struct nv11_device *nv = pci_get_drvdata(pdev);

	if (!nv)
		return;
	nv11_quiesce(nv);
	drm_info(&nv->drm, "GPU halted, bus mastering off\n");
}

static const struct pci_device_id nv11_pci_ids[] = {
	{ PCI_VDEVICE(NVIDIA, 0x0110) },	/* GeForce2 MX / MX 400 */
	{ PCI_VDEVICE(NVIDIA, 0x0111) },	/* GeForce2 MX 100 / 200 */
	{ PCI_VDEVICE(NVIDIA, 0x0112) },	/* GeForce2 Go */
	{ PCI_VDEVICE(NVIDIA, 0x0113) },	/* Quadro2 MXR / EX / Go */
	{ PCI_VDEVICE(NVIDIA, 0x0150) },	/* GeForce2 GTS / Pro, Bochs */
	{ PCI_VDEVICE(NVIDIA, 0x0151) },	/* GeForce2 Ti */
	{ PCI_VDEVICE(NVIDIA, 0x0152) },	/* GeForce2 Ultra */
	{ PCI_VDEVICE(NVIDIA, 0x0153) },	/* Quadro2 Pro */
	{}
};
MODULE_DEVICE_TABLE(pci, nv11_pci_ids);

static struct pci_driver nv11_pci_driver = {
	.name = NV11_DRM_NAME,
	.id_table = nv11_pci_ids,
	.probe = nv11_probe,
	.remove = nv11_remove,
	.shutdown = nv11_shutdown,
	/* rmmod is refused while the device is in use; a sysfs unbind is not. */
	.driver.suppress_bind_attrs = true,
};
module_pci_driver(nv11_pci_driver);

MODULE_DESCRIPTION("DRM driver for GeForce2 MX (NV11) and NV15 Celsius");
MODULE_AUTHOR("p3-linux");
MODULE_LICENSE("Dual MIT/GPL");
