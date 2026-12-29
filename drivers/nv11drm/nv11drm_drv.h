/* SPDX-License-Identifier: GPL-2.0 OR MIT */
/* nv11drm internal state and interfaces. */
#ifndef NV11DRM_DRV_H
#define NV11DRM_DRV_H

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/spinlock.h>
#include <linux/srcu.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <drm/drm_device.h>
#include <drm/drm_gem.h>
#include <drm/drm_mm.h>
#include <drm/drm_print.h>

#include "nv11drm_hw.h"
#include "nv11drm_uapi.h"

struct agp_bridge_data;
struct agp_memory;
struct nv11_disp;
struct seq_file;

#define NV11_POOLS		3	/* indexed by NV11_DOMAIN_* */
#define NV11_DOMAIN_USERD	3	/* internal: channel doorbell object */

/* PCI GART: 128 MiB, single level, 4 KiB pages, table lives in PRAMIN. */
#define NV11_PCIGART_SIZE	(128u << 20)
#define NV11_PCIGART_PTES	(NV11_PCIGART_SIZE >> 12)

/* A free-standing allocation inside the PRAMIN instance heap. */
struct nv11_inst {
	struct drm_mm_node node;
};

struct nv11_bo {
	struct drm_gem_object base;
	u32 domain;
	int tile;			/* hardware tile region or -1 */
	struct drm_mm_node node;	/* node.start == gpu_offset */

	struct agp_memory *agp;		/* AGP backing store */
	struct page **pages;		/* PCI GART backing store */
	dma_addr_t *dma;
	unsigned int npages;		/* pages allocated and DMA-mapped */
};
#define to_nv11_bo(gem) container_of(gem, struct nv11_bo, base)

struct nv11_tile {
	u32 addr;			/* 0 = region unused */
	u32 limit;
	u32 pitch;
};

#define NV11_CHAN_OBJECTS	10
#define NV11_CHAN_HANDLES	(NV11_CHAN_OBJECTS + 3)	/* plus three DMA objects */
#define NV11_NOTIFY_SIZE	64

/*
 * The one hardware channel. Written under nv11_device.lock. active, dead and
 * gen are also read locklessly by fence waiters, which never dereference
 * anything that channel teardown frees.
 */
struct nv11_channel {
	bool active;
	bool dead;			/* fatal pusher error, needs CHANNEL_FREE */
	/*
	 * DMA mode is off. PFIFO takes any access to USERD for PIO now: a read
	 * raises RUNOUT, a write executes as a method. Everybody has to use
	 * the snapshot instead. Changes under both lock and hw_lock.
	 */
	bool stopped;
	u32 *snapshot;			/* a page: USERD GET, PUT, REFERENCE at the stop */
	u32 gen;			/* bumped on every create and destroy */
	u32 chid;
	struct drm_file *owner;
	struct nv11_bo *push;
	struct nv11_bo *userd;
	struct nv11_inst obj[NV11_CHAN_OBJECTS];
	unsigned int nr_obj;
	u16 ht_slot[NV11_CHAN_HANDLES];	/* RAMHT entries to clear at the end */
	unsigned int nr_ht;
};

/*
 * What the hard interrupt handler saw. It only acknowledges and takes notes:
 * the line is shared with the sound card, and one message to a serial console
 * takes longer than an audio period. nv11_fault_work() does the talking.
 */
enum nv11_fault_kind {
	NV11_FAULT_GR,			/* intr, nsource, nstatus, addr, data, class */
	NV11_FAULT_GR_CHANNEL,		/* chid */
	NV11_FAULT_CACHE,		/* chid, method, data */
	NV11_FAULT_PUSHER,		/* chid, get, put, state, push */
	NV11_FAULT_FIFO,		/* intr */
	NV11_FAULT_BUS,
	NV11_FAULT_STUCK,		/* PMC source that ignores the acknowledge, and the mask? */
};

struct nv11_fault {
	enum nv11_fault_kind kind;
	u32 arg[6];
};

#define NV11_FAULTS		8

/* How long one PMC source has been up without a break, in interrupts. */
struct nv11_irq_watch {
	unsigned int count;
	unsigned long since;		/* jiffies at the first of them */
};

/* What the watchdog saw last; any difference is progress. */
struct nv11_progress {
	u32 get;
	u32 ref;
	u32 cache_get;
	u32 cache_put;
	u32 gr_status;
};

struct nv11_device {
	struct drm_device drm;
	struct pci_dev *pdev;

	void __iomem *mmio;		/* BAR0 */
	void __iomem *vram;		/* BAR1, write-combined */
	resource_size_t mmio_phys;
	resource_size_t vram_phys;
	int vram_mtrr;

	u32 boot0;
	u32 chipset;
	u32 vram_size;			/* total */
	u32 vram_usable;		/* total minus PRAMIN */
	u32 vram_split;
	u32 vram_width;
	bool vram_ddr;

	struct {
		struct agp_bridge_data *bridge;	/* NULL: PCI GART */
		u32 mode;
		resource_size_t base;
		u32 size;
		int mtrr;
		bool enabled;
		struct page *scratch;
		dma_addr_t scratch_dma;
		struct nv11_inst table;
	} gart;

	struct drm_mm inst_heap;	/* PRAMIN */
	struct nv11_inst dma_vram;
	struct nv11_inst dma_agp;	/* unused with PCI GART */
	struct nv11_inst ntfy_buf;	/* scratch notifier for M2MF */
	struct nv11_inst dma_notify;

	/* Lock order: mm_lock, lock, hw_lock. */
	struct mutex mm_lock;		/* pools, pool_used, tile allocation */
	struct drm_mm pool[NV11_POOLS];
	u64 pool_size[NV11_POOLS];
	u64 pool_used[NV11_POOLS];
	struct nv11_tile tile[NV11_TILE_REGIONS];

	struct mutex lock;		/* channel lifetime, halted, inst_heap */
	spinlock_t hw_lock;		/* PFIFO/PGRAPH sequences versus the IRQ */

	/*
	 * The way out goes dying, halted, quiet; each is set once. Whoever uses
	 * the hardware for a client outside of nv->lock does it between
	 * nv11_hw_enter() and nv11_hw_exit(). nv11_quiesce() sets dying, which
	 * keeps new users out, and waits for those inside before it goes quiet.
	 */
	struct srcu_struct hw_srcu;
	bool dying;
	bool halted;			/* PFIFO and PGRAPH are off for good */
	bool quiet;			/* so is everything else; registers may be gone */
	bool irq_off;			/* PMC interrupts are masked, by whoever set this */
	struct nv11_channel chan;
	wait_queue_head_t fence_wq;

	struct delayed_work watchdog;	/* runs while there is a live channel */
	struct {			/* under lock */
		u32 gen;
		bool idle;
		ktime_t since;		/* of the last progress */
		struct nv11_progress seen;
	} wd;

	/* Interrupt handler to nv11_fault_work(), under hw_lock. */
	struct work_struct fault_work;
	struct nv11_fault fault[NV11_FAULTS];
	unsigned int nr_faults;
	unsigned int faults_lost;
	bool gr_load;			/* PGRAPH waits for its context */
	struct nv11_irq_watch irq_watch[32];	/* by PMC_INTR_0 bit */
	u32 irq_suspect;		/* sources with a count in irq_watch */
	u32 irq_masked;			/* sources switched off where they come from */

	struct nv11_disp *disp;		/* NULL: render only */
	bool vgacon;			/* the consoles were on vgacon before us */

	atomic_t gr_errors;
	atomic_t fifo_errors;
	atomic_t resets;
	atomic_t hangs;
	atomic_t gr_loads;		/* context switches PGRAPH asked for */
	struct dentry *debugfs;
};
#define to_nv11(d) container_of(d, struct nv11_device, drm)

/* ------------------------------------------------------------------- MMIO */
static inline u32 nv_rd32(struct nv11_device *nv, u32 reg)
{
	return readl(nv->mmio + reg);
}

static inline void nv_wr32(struct nv11_device *nv, u32 reg, u32 val)
{
	writel(val, nv->mmio + reg);
}

static inline u8 nv_rd08(struct nv11_device *nv, u32 reg)
{
	return readb(nv->mmio + reg);
}

static inline void nv_wr08(struct nv11_device *nv, u32 reg, u8 val)
{
	writeb(val, nv->mmio + reg);
}

/* Clear @mask, set @val; returns the previous value. */
static inline u32 nv_mask(struct nv11_device *nv, u32 reg, u32 mask, u32 val)
{
	u32 old = nv_rd32(nv, reg);

	nv_wr32(nv, reg, (old & ~mask) | val);
	return old;
}

static inline u32 nv_ri32(struct nv11_device *nv, u32 inst)
{
	return nv_rd32(nv, NV_PRAMIN + inst);
}

static inline void nv_wi32(struct nv11_device *nv, u32 inst, u32 val)
{
	nv_wr32(nv, NV_PRAMIN + inst, val);
}

/*
 * May a client's request still touch the card? If so, it stays usable until
 * nv11_hw_exit(). Nests, and may be held across sleeps, but only bounded ones:
 * shutdown waits for it. Never wait for it with a lock held that a user takes.
 */
static inline bool nv11_hw_enter(struct nv11_device *nv, int *idx)
{
	*idx = srcu_read_lock(&nv->hw_srcu);
	if (likely(!READ_ONCE(nv->dying)))
		return true;
	srcu_read_unlock(&nv->hw_srcu, *idx);
	return false;
}

static inline void nv11_hw_exit(struct nv11_device *nv, int idx)
{
	srcu_read_unlock(&nv->hw_srcu, idx);
}

/* Busy-poll @cond for up to @us microseconds; true once it holds. */
#define nv_poll(us, cond)						\
({									\
	unsigned int __left = (us);					\
	bool __ok;							\
									\
	while (!(__ok = (cond)) && __left--)				\
		udelay(1);						\
	__ok;								\
})

/*
 * Upper bound for any single wait done with interrupts off, a RAMHT lookup or
 * an engine that was seen idle before. Whatever needs longer is a job for
 * process context, which has NV11_IDLE_US per step.
 */
#define NV11_ATOMIC_IDLE_US	100
#define NV11_IDLE_US		2000

/* --------------------------------------------------------- nv11drm_pramin.c */
int nv11_pramin_init(struct nv11_device *nv);
int nv11_inst_new(struct nv11_device *nv, u32 size, u32 align, struct nv11_inst *inst);
void nv11_inst_del(struct nv11_inst *inst);
int nv11_ramht_insert(struct nv11_device *nv, u32 chid, u32 handle, u32 engine, u32 inst);
void nv11_ramht_remove(struct nv11_device *nv, u32 slot);
u32 nv11_dma_inst(struct nv11_device *nv, u32 domain);

/* ----------------------------------------------------------- nv11drm_gart.c */
int nv11_gart_probe(struct nv11_device *nv);
int nv11_gart_init(struct nv11_device *nv);
void nv11_gart_disable(struct nv11_device *nv);
int nv11_gart_bind(struct nv11_device *nv, struct nv11_bo *bo);
void nv11_gart_unbind(struct nv11_device *nv, struct nv11_bo *bo);
u32 nv11_agp_command(struct nv11_device *nv);

/* ------------------------------------------------------------ nv11drm_gem.c */
extern const struct file_operations nv11_fops;
int nv11_gem_init(struct nv11_device *nv);
int nv11_gem_new_ioctl(struct drm_device *drm, void *data, struct drm_file *file);
struct nv11_bo *nv11_userd_new(struct nv11_device *nv, u32 chid);

/* ----------------------------------------------------------- nv11drm_fifo.c */
void nv11_fifo_init(struct nv11_device *nv);
void nv11_fifo_intr(struct nv11_device *nv);
void nv11_fifo_report(struct nv11_device *nv, const struct nv11_fault *f);
bool nv11_fifo_pause(struct nv11_device *nv);
void nv11_fifo_resume(struct nv11_device *nv);
void nv11_fifo_halt(struct nv11_device *nv);
void nv11_channel_get_put(struct nv11_device *nv, u32 *get, u32 *put);
u32 nv11_channel_reference(struct nv11_device *nv);
bool nv11_gpu_quiet(struct nv11_device *nv);
bool nv11_channel_freeze(struct nv11_device *nv, unsigned int ms);
void nv11_channel_kill(struct nv11_device *nv, const char *why);
void nv11_watchdog(struct work_struct *work);
void nv11_channel_release(struct nv11_device *nv, struct drm_file *file);
int nv11_channel_new_ioctl(struct drm_device *drm, void *data, struct drm_file *file);
int nv11_channel_free_ioctl(struct drm_device *drm, void *data, struct drm_file *file);
int nv11_wait_fence_ioctl(struct drm_device *drm, void *data, struct drm_file *file);

/* ------------------------------------------------------------- nv11drm_gr.c */
void nv11_gr_init(struct nv11_device *nv);
bool nv11_gr_idle(struct nv11_device *nv, unsigned int us);
bool nv11_gr_load_context(struct nv11_device *nv, u32 chid);
void nv11_gr_unload_context(struct nv11_device *nv);
void nv11_gr_intr(struct nv11_device *nv);
void nv11_gr_report(struct nv11_device *nv, const struct nv11_fault *f);
void nv11_tile_prog(struct nv11_device *nv, int i);

/* ----------------------------------------------------------- nv11drm_disp.c */
int nv11_disp_init(struct nv11_device *nv);
void nv11_disp_probe(struct nv11_device *nv);
void nv11_disp_fini(struct nv11_device *nv);
void nv11_disp_vblank(struct nv11_device *nv);
void nv11_disp_show(struct nv11_device *nv, struct seq_file *m);
void nv11_console_probe(struct nv11_device *nv);
void nv11_console_restore(struct nv11_device *nv);

/* ------------------------------------------------------------ nv11drm_drv.c */
void nv11_engine_reset(struct nv11_device *nv);
void nv11_irq_hold(struct nv11_device *nv);
void nv11_irq_release(struct nv11_device *nv);
void nv11_fault(struct nv11_device *nv, enum nv11_fault_kind kind, const u32 *arg,
		unsigned int nr);

#endif /* NV11DRM_DRV_H */
