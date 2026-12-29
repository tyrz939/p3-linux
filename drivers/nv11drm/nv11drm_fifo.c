// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * PFIFO: DMA pushbuffer channel, doorbell, fences.
 * Port of nvkm/engine/fifo/nv04.c and nv10.c.
 *
 * Submission needs no syscall: userspace writes methods into its pushbuffer,
 * issues an sfence and stores the new end offset in USERD + 0x40. PFIFO then
 * switches to the channel (loading RAMFC), fetches, resolves object handles
 * through RAMHT and feeds PGRAPH.
 */
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/sched/signal.h>

#include <drm/drm_file.h>
#include <drm/drm_vma_manager.h>

#include "nv11drm_drv.h"

/* Fence waits spin this long before sleeping, then back off between polls. */
#define NV11_FENCE_SPIN_US	20
#define NV11_FENCE_POLL_MIN_US	50
#define NV11_FENCE_POLL_MAX_US	100

static unsigned int nv11_hang_ms = 2000;
module_param_named(hang_ms, nv11_hang_ms, uint, 0644);
MODULE_PARM_DESC(hang_ms, "Reset the GPU after this long without progress on queued work, in ms (default: 2000, 0: only when a buffer or channel is freed)");

/* The same limit for whoever has to wait for the GPU, watchdog or not. */
static unsigned int nv11_hang_limit(void)
{
	unsigned int ms = READ_ONCE(nv11_hang_ms);

	return ms ? clamp(ms, 100u, 60000u) : 2000;
}

/* ------------------------------------------------------------- engine level */

/* nv04_fifo_init(). Caller has just reset PFIFO through PMC_ENABLE. */
void nv11_fifo_init(struct nv11_device *nv)
{
	nv_wr32(nv, NV_PFIFO_CACHES, 0);
	nv_wr32(nv, NV_PFIFO_MODE, 0);

	nv_wr32(nv, NV_PFIFO_DELAY_0, 0x000000ff);
	nv_wr32(nv, NV_PFIFO_DMA_TIMESLICE, 0x0101ffff);

	nv_wr32(nv, NV_PFIFO_RAMHT, NV_PFIFO_RAMHT_SEARCH_128 |
				    (NV_RAMHT_BITS - 9) << 16 |
				    NV_RAMHT_BASE >> 8);
	nv_wr32(nv, NV_PFIFO_RAMRO, NV_RAMRO_BASE >> 8);
	nv_wr32(nv, NV_PFIFO_RAMFC, NV_RAMFC_BASE >> 8);

	nv_wr32(nv, NV_PFIFO_CACHE1_PUSH1, NV10_PFIFO_CHID_INVALID);

	nv_wr32(nv, NV_PFIFO_INTR_0, 0xffffffff);
	nv_wr32(nv, NV_PFIFO_INTR_EN_0, 0xffffffff);

	nv_wr32(nv, NV_PFIFO_CACHE1_PUSH0, 1);
	nv_wr32(nv, NV_PFIFO_CACHE1_PULL0, 1);
	nv_wr32(nv, NV_PFIFO_CACHES, 1);
}

/*
 * nv04_fifo_pause(). Caller holds hw_lock. False if the puller is stuck in a
 * lookup: it may then still hand work to PGRAPH, so nothing that needs a quiet
 * GPU may go on.
 */
bool nv11_fifo_pause(struct nv11_device *nv)
{
	bool ok;

	nv_wr32(nv, NV_PFIFO_CACHES, 0);
	nv_mask(nv, NV_PFIFO_CACHE1_PULL0, NV_PFIFO_CACHE1_PULL0_ACCESS, 0);

	/*
	 * Stopping the puller while it translates a handle can leave a wrong
	 * instance behind and hand it to PGRAPH after the restart. Wait for the
	 * lookup to finish, then invalidate its result.
	 */
	ok = nv_poll(NV11_ATOMIC_IDLE_US, !(nv_rd32(nv, NV_PFIFO_CACHE1_PULL0) &
					    NV_PFIFO_CACHE1_PULL0_HASH_BUSY));
	if (nv_rd32(nv, NV_PFIFO_CACHE1_PULL0) & NV_PFIFO_CACHE1_PULL0_HASH_FAILED)
		nv_wr32(nv, NV_PFIFO_INTR_0, NV_PFIFO_INTR_CACHE_ERROR);
	nv_wr32(nv, NV_PFIFO_CACHE1_HASH, 0);
	return ok;
}

/* nv04_fifo_start(). Caller holds hw_lock. */
void nv11_fifo_resume(struct nv11_device *nv)
{
	nv_mask(nv, NV_PFIFO_CACHE1_PULL0, NV_PFIFO_CACHE1_PULL0_ACCESS,
		NV_PFIFO_CACHE1_PULL0_ACCESS);
	nv_wr32(nv, NV_PFIFO_CACHES, 1);
}

/*
 * Stop all fetching for good (shutdown, unload, engine reset): no new channel
 * switches, stop the pusher and let its outstanding bus reads finish, then stop
 * the puller too. Whatever CACHE1 still holds is lost; callers that care have
 * drained the channel. Every wait is bounded, so this also works on a hung GPU.
 * Process context, nv->lock held, interrupts masked by nv11_irq_hold().
 */
void nv11_fifo_halt(struct nv11_device *nv)
{
	nv_wr32(nv, NV_PFIFO_CACHES, 0);
	nv_poll(1000, !(nv_rd32(nv, NV_PFIFO_CACHES) & NV_PFIFO_CACHES_DMA_SUSPEND_BUSY));

	nv_mask(nv, NV_PFIFO_CACHE1_DMA_PUSH, NV_PFIFO_CACHE1_DMA_PUSH_ACCESS, 0);
	nv_poll(1000, !(nv_rd32(nv, NV_PFIFO_CACHE1_DMA_PUSH) & NV_PFIFO_CACHE1_DMA_PUSH_BUSY));
	nv_wr32(nv, NV_PFIFO_CACHE1_PUSH0, 0);

	nv11_fifo_pause(nv);	/* the reset that follows ends a stuck lookup */

	nv_wr32(nv, NV_PFIFO_MODE, 0);
	nv_wr32(nv, NV_PFIFO_INTR_EN_0, 0);
	nv_wr32(nv, NV_PFIFO_INTR_0, 0xffffffff);
}

/* -------------------------------------------------------------- interrupts */

static void nv11_fifo_cache_error(struct nv11_device *nv, u32 chid, u32 get)
{
	/* CACHE1_GET wraps at 0x800 even though higher values can be read. */
	u32 slot = (get & 0x7ff) >> 2;
	u32 mthd = nv_rd32(nv, NV_PFIFO_CACHE1_METHOD(slot));
	u32 data = nv_rd32(nv, NV_PFIFO_CACHE1_DATA(slot));
	const u32 arg[] = { chid, mthd, data };

	atomic_inc(&nv->fifo_errors);
	nv11_fault(nv, NV11_FAULT_CACHE, arg, ARRAY_SIZE(arg));

	/* Skip the offending method and go on. */
	nv_wr32(nv, NV_PFIFO_CACHE1_DMA_PUSH, 0);
	nv_wr32(nv, NV_PFIFO_INTR_0, NV_PFIFO_INTR_CACHE_ERROR);

	nv_mask(nv, NV_PFIFO_CACHE1_PUSH0, 1, 0);
	nv_wr32(nv, NV_PFIFO_CACHE1_GET, get + 4);
	nv_mask(nv, NV_PFIFO_CACHE1_PUSH0, 1, 1);
	nv_wr32(nv, NV_PFIFO_CACHE1_HASH, 0);

	nv_mask(nv, NV_PFIFO_CACHE1_DMA_PUSH, NV_PFIFO_CACHE1_DMA_PUSH_ACCESS,
		NV_PFIFO_CACHE1_DMA_PUSH_ACCESS);
	nv_wr32(nv, NV_PFIFO_CACHE1_PULL0, 1);
}

static void nv11_fifo_dma_pusher(struct nv11_device *nv, u32 chid)
{
	u32 get = nv_rd32(nv, NV_PFIFO_CACHE1_DMA_GET);
	u32 put = nv_rd32(nv, NV_PFIFO_CACHE1_DMA_PUT);
	u32 push = nv_rd32(nv, NV_PFIFO_CACHE1_DMA_PUSH);
	u32 state = nv_rd32(nv, NV_PFIFO_CACHE1_DMA_STATE);
	const u32 arg[] = { chid, get, put, state, push };

	atomic_inc(&nv->fifo_errors);

	/*
	 * The rest of the stream is lost, and with it any fence it contained.
	 * nv11_fault_work() takes the channel down.
	 */
	if (get != put)
		nv_wr32(nv, NV_PFIFO_CACHE1_DMA_GET, put);
	if (nv->chan.active && nv->chan.chid == chid)
		WRITE_ONCE(nv->chan.dead, true);
	nv11_fault(nv, NV11_FAULT_PUSHER, arg, ARRAY_SIZE(arg));

	nv_wr32(nv, NV_PFIFO_CACHE1_DMA_STATE, 0);
	nv_wr32(nv, NV_PFIFO_CACHE1_DMA_PUSH, NV_PFIFO_CACHE1_DMA_PUSH_ACCESS);
	nv_wr32(nv, NV_PFIFO_INTR_0, NV_PFIFO_INTR_DMA_PUSHER);
}

/* nv04_fifo_intr(). Called with hw_lock held. */
void nv11_fifo_intr(struct nv11_device *nv)
{
	u32 stat = nv_rd32(nv, NV_PFIFO_INTR_0) & nv_rd32(nv, NV_PFIFO_INTR_EN_0);
	u32 reassign = nv_rd32(nv, NV_PFIFO_CACHES) & NV_PFIFO_CACHES_REASSIGN;
	u32 chid, get;

	nv_wr32(nv, NV_PFIFO_CACHES, 0);
	chid = nv_rd32(nv, NV_PFIFO_CACHE1_PUSH1) & NV10_PFIFO_CHID_MASK;
	get = nv_rd32(nv, NV_PFIFO_CACHE1_GET);

	if (stat & NV_PFIFO_INTR_CACHE_ERROR) {
		nv11_fifo_cache_error(nv, chid, get);
		stat &= ~NV_PFIFO_INTR_CACHE_ERROR;
	}
	if (stat & NV_PFIFO_INTR_DMA_PUSHER) {
		nv11_fifo_dma_pusher(nv, chid);
		stat &= ~NV_PFIFO_INTR_DMA_PUSHER;
	}
	if (stat & NV_PFIFO_INTR_SEMAPHORE) {
		nv_wr32(nv, NV_PFIFO_INTR_0, NV_PFIFO_INTR_SEMAPHORE);
		nv_mask(nv, NV_PFIFO_CACHE1_SEMAPHORE, 0, 1);
		nv_wr32(nv, NV_PFIFO_CACHE1_GET, get + 4);
		nv_wr32(nv, NV_PFIFO_CACHE1_PULL0, 1);
		stat &= ~NV_PFIFO_INTR_SEMAPHORE;
	}
	if (stat) {
		nv11_fault(nv, NV11_FAULT_FIFO, &stat, 1);
		nv_mask(nv, NV_PFIFO_INTR_EN_0, stat, 0);
		nv_wr32(nv, NV_PFIFO_INTR_0, stat);
	}

	nv_wr32(nv, NV_PFIFO_CACHES, reassign);
}

/* Process context. */
void nv11_fifo_report(struct nv11_device *nv, const struct nv11_fault *f)
{
	static const char * const err[] = {
		"NONE", "CALL_SUBR_ACTIVE", "INVALID_MTHD", "RET_SUBR_INACTIVE",
		"INVALID_CMD", "IB_EMPTY", "MEM_FAULT", "UNK",
	};
	const u32 *arg = f->arg;

	switch (f->kind) {
	case NV11_FAULT_CACHE:
		drm_err_ratelimited(&nv->drm,
				    "PFIFO CACHE_ERROR ch %u subc %u mthd %04x data %08x%s\n",
				    arg[0], (arg[1] >> 13) & 7, arg[1] & 0x1ffc, arg[2],
				    (arg[1] & 0x1ffc) == 0 ?
				    " (bind of an unknown object handle?)" : "");
		break;
	case NV11_FAULT_PUSHER:
		drm_err_ratelimited(&nv->drm,
				    "PFIFO DMA_PUSHER ch %u get %08x put %08x state %08x (%s) push %08x\n",
				    arg[0], arg[1], arg[2], arg[3], err[arg[3] >> 29], arg[4]);
		break;
	default:
		drm_warn(&nv->drm, "PFIFO unhandled intr %08x, masked\n", arg[0]);
		break;
	}
}

/* ------------------------------------------------------------ channel setup */

/* Engine objects every channel gets, all from nouveau's nv15 class list. */
static const struct {
	u32 handle;
	u32 class;
} nv11_objects[NV11_CHAN_OBJECTS] = {
	{ NV11_HANDLE_NULL,	0x0030 },
	{ NV11_HANDLE_M2MF,	0x0039 },
	{ NV11_HANDLE_ROP,	0x0043 },
	{ NV11_HANDLE_PATTERN,	0x0044 },
	{ NV11_HANDLE_GDI,	0x004a },
	{ NV11_HANDLE_SWZSURF,	0x0052 },
	{ NV11_HANDLE_SURF2D,	0x0062 },
	{ NV11_HANDLE_SIFM,	0x0089 },
	{ NV11_HANDLE_3D,	0x0096 },
	{ NV11_HANDLE_BLIT,	0x009f },
};

/* The last executed SET_REFERENCE, i.e. the fence. Safe at any time. */
u32 nv11_channel_reference(struct nv11_device *nv)
{
	struct nv11_channel *ch = &nv->chan;
	unsigned long flags;
	u32 ref;

	spin_lock_irqsave(&nv->hw_lock, flags);
	if (ch->stopped || nv->halted)
		ref = READ_ONCE(ch->snapshot[NV11_USERD_REFERENCE / 4]);
	else
		ref = nv_rd32(nv, NV_USERD(ch->chid) + NV11_USERD_REFERENCE);
	spin_unlock_irqrestore(&nv->hw_lock, flags);
	return ref;
}

/*
 * Where the pusher is and how far it may go. USERD is no source for this: on
 * real NV11 DMA_PUT is write-only there and reads as 0 (Bochs returns it). The
 * live values are in CACHE1 while the channel is loaded and in RAMFC while it
 * is not; a doorbell for an unloaded channel lands in RAMFC, too.
 *
 * With a single channel the only switch is the first load. PFIFO leaves the
 * RAMFC copy alone then, so a race with it reads as "busy", never as "idle".
 */
void nv11_channel_get_put(struct nv11_device *nv, u32 *get, u32 *put)
{
	u32 chid = nv->chan.chid;

	if (nv->chan.stopped) {
		*put = READ_ONCE(nv->chan.snapshot[NV11_USERD_DMA_PUT / 4]);
		*get = READ_ONCE(nv->chan.snapshot[NV11_USERD_DMA_GET / 4]);
	} else if ((nv_rd32(nv, NV_PFIFO_CACHE1_PUSH1) & NV10_PFIFO_CHID_MASK) == chid) {
		*put = nv_rd32(nv, NV_PFIFO_CACHE1_DMA_PUT);
		*get = nv_rd32(nv, NV_PFIFO_CACHE1_DMA_GET);
	} else {
		u32 fc = NV_RAMFC_BASE + chid * NV_RAMFC_STRIDE;

		*put = nv_ri32(nv, fc + NV10_RAMFC_DMA_PUT);
		*get = nv_ri32(nv, fc + NV10_RAMFC_DMA_GET);
	}
}

static void nv11_channel_del_objects(struct nv11_device *nv)
{
	struct nv11_channel *ch = &nv->chan;

	while (ch->nr_ht)
		nv11_ramht_remove(nv, ch->ht_slot[--ch->nr_ht]);
	while (ch->nr_obj)
		nv11_inst_del(&ch->obj[--ch->nr_obj]);
}

static int nv11_channel_add_handle(struct nv11_device *nv, u32 handle, u32 engine, u32 inst)
{
	struct nv11_channel *ch = &nv->chan;
	int slot = nv11_ramht_insert(nv, ch->chid, handle, engine, inst);

	if (slot < 0)
		return slot;
	ch->ht_slot[ch->nr_ht++] = slot;
	return 0;
}

static int nv11_channel_add_objects(struct nv11_device *nv)
{
	const struct {
		u32 handle;
		u32 inst;
	} dma[NV11_CHAN_HANDLES - NV11_CHAN_OBJECTS] = {
		{ NV11_HANDLE_DMA_VRAM, nv11_dma_inst(nv, NV11_DOMAIN_VRAM_LOW) },
		{ NV11_HANDLE_DMA_AGP, nv11_dma_inst(nv, NV11_DOMAIN_AGP) },
		{ NV11_HANDLE_DMA_NOTIFY, nv->dma_notify.node.start },
	};
	struct nv11_channel *ch = &nv->chan;
	unsigned int i;
	int ret = 0;

	for (i = 0; !ret && i < ARRAY_SIZE(dma); i++)
		ret = nv11_channel_add_handle(nv, dma[i].handle, NV_RAMHT_ENGINE_SW, dma[i].inst);

	for (i = 0; !ret && i < ARRAY_SIZE(nv11_objects); i++) {
		struct nv11_inst *obj = &ch->obj[i];

		ret = nv11_inst_new(nv, 16, 16, obj);
		if (ret)
			break;
		ch->nr_obj++;
		nv_wi32(nv, obj->node.start, nv11_objects[i].class);
		ret = nv11_channel_add_handle(nv, nv11_objects[i].handle, NV_RAMHT_ENGINE_GR,
					      obj->node.start);
	}

	if (ret)
		nv11_channel_del_objects(nv);
	return ret;
}

static void nv11_ramfc_clear(struct nv11_device *nv, u32 chid)
{
	u32 fc = NV_RAMFC_BASE + chid * NV_RAMFC_STRIDE;
	u32 i;

	for (i = 0; i < NV_RAMFC_STRIDE; i += 4)
		nv_wi32(nv, fc + i, 0);
}

/* nv10_chan_ramfc_write() + nv04_chan_start() */
static void nv11_channel_start(struct nv11_device *nv, u32 offset, u32 push_inst)
{
	u32 chid = nv->chan.chid;
	u32 fc = NV_RAMFC_BASE + chid * NV_RAMFC_STRIDE;
	unsigned long flags;

	nv11_ramfc_clear(nv, chid);
	nv_wi32(nv, fc + NV10_RAMFC_DMA_PUT, offset);
	nv_wi32(nv, fc + NV10_RAMFC_DMA_GET, offset);
	nv_wi32(nv, fc + NV10_RAMFC_DMA_INSTANCE, push_inst >> 4);
	nv_wi32(nv, fc + NV10_RAMFC_DMA_FETCH, NV_PFIFO_DMA_FETCH_TRIG_128_BYTES |
					       NV_PFIFO_DMA_FETCH_SIZE_128_BYTES |
					       NV_PFIFO_DMA_FETCH_MAX_REQS_8);
	nv_ri32(nv, fc);

	spin_lock_irqsave(&nv->hw_lock, flags);
	nv_mask(nv, NV_PFIFO_MODE, BIT(chid), BIT(chid));
	nv->chan.stopped = false;	/* USERD is a doorbell from here on */
	spin_unlock_irqrestore(&nv->hw_lock, flags);
}

/* nv04_chan_stop(), without saving a state that nobody will load again. */
static void nv11_channel_stop(struct nv11_device *nv)
{
	static const u32 ramfc_regs[] = {
		NV_PFIFO_CACHE1_DMA_PUT, NV_PFIFO_CACHE1_DMA_GET,
		NV_PFIFO_CACHE1_REF_CNT, NV_PFIFO_CACHE1_DMA_INSTANCE,
		NV_PFIFO_CACHE1_DMA_DCOUNT, NV_PFIFO_CACHE1_DMA_STATE,
		NV_PFIFO_CACHE1_DMA_FETCH, NV_PFIFO_CACHE1_ENGINE,
		NV_PFIFO_CACHE1_PULL1,
	};
	u32 chid = nv->chan.chid;
	u32 *snap = nv->chan.snapshot;
	unsigned long flags;
	unsigned int i;
	u32 get, put, ref;

	if (nv->chan.stopped)
		return;

	/*
	 * A client whose channel is stopped under it lives on until its next
	 * fence wait fails. Take its doorbell away first: the next access
	 * faults, waits for nv->lock and gets the snapshot.
	 */
	drm_vma_node_unmap(&nv->chan.userd->base.vma_node, nv->drm.anon_inode->i_mapping);

	ref = nv11_channel_reference(nv);
	nv11_channel_get_put(nv, &get, &put);

	spin_lock_irqsave(&nv->hw_lock, flags);
	memset(snap, 0, PAGE_SIZE);
	snap[NV11_USERD_REFERENCE / 4] = ref;
	snap[NV11_USERD_DMA_GET / 4] = get;
	snap[NV11_USERD_DMA_PUT / 4] = put;
	nv->chan.stopped = true;

	nv_wr32(nv, NV_PFIFO_CACHES, 0);

	if ((nv_rd32(nv, NV_PFIFO_CACHE1_PUSH1) & NV10_PFIFO_CHID_MASK) == chid) {
		nv_mask(nv, NV_PFIFO_CACHE1_DMA_PUSH, NV_PFIFO_CACHE1_DMA_PUSH_ACCESS, 0);
		nv_wr32(nv, NV_PFIFO_CACHE1_PUSH0, 0);
		nv_mask(nv, NV_PFIFO_CACHE1_PULL0, NV_PFIFO_CACHE1_PULL0_ACCESS, 0);

		for (i = 0; i < ARRAY_SIZE(ramfc_regs); i++)
			nv_wr32(nv, ramfc_regs[i], 0);

		/*
		 * Empty CACHE1 with GET last, so it never looks non-empty, and
		 * drop errors the dying channel left pending. The interrupt
		 * handler would otherwise "skip" a method that no longer exists
		 * and make the puller run through 127 stale slots.
		 */
		nv_wr32(nv, NV_PFIFO_CACHE1_PUT, 0);
		nv_wr32(nv, NV_PFIFO_CACHE1_GET, 0);
		nv_wr32(nv, NV_PFIFO_INTR_0, NV_PFIFO_INTR_CACHE_ERROR |
					     NV_PFIFO_INTR_DMA_PUSHER |
					     NV_PFIFO_INTR_SEMAPHORE);
		nv_wr32(nv, NV_PFIFO_CACHE1_PUSH1, NV10_PFIFO_CHID_INVALID);
		/* Before the caches go live again, unlike nouveau: nothing can
		 * then pick the dying channel up a second time. */
		nv_mask(nv, NV_PFIFO_MODE, BIT(chid), 0);
		nv_wr32(nv, NV_PFIFO_CACHE1_PUSH0, 1);
		nv_wr32(nv, NV_PFIFO_CACHE1_PULL0, 1);
	}
	nv_mask(nv, NV_PFIFO_MODE, BIT(chid), 0);

	nv11_gr_unload_context(nv);
	WRITE_ONCE(nv->gr_load, false);
	nv_wr32(nv, NV_PFIFO_CACHES, 1);
	spin_unlock_irqrestore(&nv->hw_lock, flags);

	nv11_ramfc_clear(nv, chid);
}

/* Checked in the order commands travel, so none can slip past. nv->lock held. */
static bool nv11_channel_idle(struct nv11_device *nv)
{
	u32 get = 0, put = 0;

	if (!nv->chan.stopped)
		nv11_channel_get_put(nv, &get, &put);
	/* A method that waits for its context shows up in none of the others. */
	return !READ_ONCE(nv->gr_load) && get == put &&
	       (nv_rd32(nv, NV_PFIFO_CACHE1_STATUS) & NV_PFIFO_CACHE1_STATUS_EMPTY) &&
	       !nv_rd32(nv, NV_PGRAPH_STATUS);
}

static void nv11_progress_read(struct nv11_device *nv, struct nv11_progress *p)
{
	u32 put;

	nv11_channel_get_put(nv, &p->get, &put);
	p->ref = nv11_channel_reference(nv);
	p->cache_get = nv_rd32(nv, NV_PFIFO_CACHE1_GET);
	p->cache_put = nv_rd32(nv, NV_PFIFO_CACHE1_PUT);
	p->gr_status = nv_rd32(nv, NV_PGRAPH_STATUS);
}

/*
 * Wait for the queue to run dry. A long queue is no hang as long as it moves,
 * but one that loops forever is, so there is a limit on the whole as well.
 * False if either expired. Sleeps, so never under hw_lock.
 *
 * nv11_fault_work() cannot load a context that PGRAPH asks for meanwhile: it needs
 * nv->lock, which our caller holds. The queue would never move, so do it here.
 */
static bool nv11_channel_drain(struct nv11_device *nv, unsigned int ms)
{
	struct nv11_progress seen, now;
	ktime_t start = ktime_get(), since = start;

	nv11_progress_read(nv, &seen);
	for (;;) {
		ktime_t t = ktime_get();

		if (READ_ONCE(nv->gr_load)) {
			if (!nv11_gr_load_context(nv, nv->chan.chid))
				return false;
			since = t;
		}
		if (nv11_channel_idle(nv))
			return true;
		nv11_progress_read(nv, &now);
		if (memcmp(&seen, &now, sizeof(now))) {
			seen = now;
			since = t;
		}
		if (ktime_ms_delta(t, since) >= ms || ktime_ms_delta(t, start) >= 5 * (s64)ms)
			return false;
		usleep_range(50, 200);
	}
}

/*
 * The channel is beyond help: take the doorbell away, stop it, reset both
 * engines and tell everybody who waits. What is left is an idle GPU and a
 * client that gets -EIO until it frees the channel. Caller holds nv->lock.
 */
void nv11_channel_kill(struct nv11_device *nv, const char *why)
{
	struct nv11_progress p;
	u32 get, put;

	nv11_progress_read(nv, &p);
	nv11_channel_get_put(nv, &get, &put);
	drm_err(&nv->drm,
		"channel %u %s: get %08x put %08x ref %08x cache1 %03x/%03x status %08x pgraph %08x, resetting\n",
		nv->chan.chid, why, get, put, p.ref, p.cache_get, p.cache_put,
		nv_rd32(nv, NV_PFIFO_CACHE1_STATUS), p.gr_status);

	WRITE_ONCE(nv->chan.dead, true);
	nv11_channel_stop(nv);
	nv11_engine_reset(nv);
	wake_up_all(&nv->fence_wq);
}

/*
 * Hold off new submissions and wait up to @ms without progress for the queued
 * ones. The next doorbell access faults and waits for nv->lock, which the
 * caller holds, in nv11_vm_fault(). Without this a busy client could keep the
 * queue from ever running dry, or submit just after it was seen empty.
 */
bool nv11_channel_freeze(struct nv11_device *nv, unsigned int ms)
{
	struct nv11_channel *ch = &nv->chan;

	if (nv->halted || !ch->active || ch->stopped)
		return true;
	drm_vma_node_unmap(&ch->userd->base.vma_node, nv->drm.anon_inode->i_mapping);
	return nv11_channel_drain(nv, ms);
}

/*
 * Make the GPU let go of everything: not just PGRAPH, but also commands still
 * waiting in the pushbuffer or CACHE1. If it does not, reset it: a dead client
 * is better than stray DMA into freed pages. Either way the GPU is idle on
 * return and stays so until the caller drops nv->lock. False if the client did
 * not survive.
 */
bool nv11_gpu_quiet(struct nv11_device *nv)
{
	if (nv11_channel_freeze(nv, nv11_hang_limit()))
		return true;
	atomic_inc(&nv->hangs);
	nv11_channel_kill(nv, "hung");
	return false;
}

/* ---------------------------------------------------------------- watchdog */

static void nv11_watchdog_arm(struct nv11_device *nv)
{
	mod_delayed_work(system_long_wq, &nv->watchdog,
			 msecs_to_jiffies(nv11_hang_limit() / 4));
}

/*
 * Nothing on this chip reports a hang, and a client that waits without a
 * timeout would never find out. Look at the live channel every now and then:
 * with work outstanding, something between DMA_GET and PGRAPH has to move.
 */
void nv11_watchdog(struct work_struct *work)
{
	struct nv11_device *nv = container_of(to_delayed_work(work), struct nv11_device, watchdog);
	struct nv11_channel *ch = &nv->chan;
	struct nv11_progress now;
	ktime_t t;
	bool idle;

	mutex_lock(&nv->lock);
	if (nv->halted || !ch->active || ch->stopped)
		goto out;	/* the next channel starts it again */

	t = ktime_get();
	idle = nv11_channel_idle(nv);
	nv11_progress_read(nv, &now);
	/* Work that arrived after an idle check gets the full time, too. */
	if (idle || nv->wd.idle || nv->wd.gen != ch->gen ||
	    memcmp(&nv->wd.seen, &now, sizeof(now))) {
		nv->wd.gen = ch->gen;
		nv->wd.idle = idle;
		nv->wd.since = t;
		nv->wd.seen = now;
	} else if (READ_ONCE(nv11_hang_ms) &&
		   ktime_ms_delta(t, nv->wd.since) >= nv11_hang_limit()) {
		atomic_inc(&nv->hangs);
		nv11_channel_kill(nv, "made no progress");
		goto out;
	}
	nv11_watchdog_arm(nv);
out:
	mutex_unlock(&nv->lock);
}

/* ---------------------------------------------------------------- lifetime */

/*
 * Tear down the active channel. Caller holds nv->lock and must put the returned
 * pushbuffer reference after dropping it: freeing a buffer takes the same lock.
 */
static struct nv11_bo *nv11_channel_destroy(struct nv11_device *nv)
{
	struct nv11_channel *ch = &nv->chan;
	struct drm_vma_offset_node *vma = &ch->userd->base.vma_node;
	struct nv11_bo *push, *userd;
	unsigned long flags;

	/*
	 * Revoke the doorbell before anything else. Later stores through an old
	 * mapping raise SIGBUS; if they reached a channel whose DMA mode is off,
	 * PFIFO would execute them as PIO methods.
	 */
	drm_vma_node_revoke(vma, ch->owner);
	drm_vma_node_unmap(vma, nv->drm.anon_inode->i_mapping);

	if (!nv->halted) {
		nv11_gpu_quiet(nv);
		nv11_channel_stop(nv);
		nv11_channel_del_objects(nv);
	} else {
		/* PFIFO is off for good; only the bookkeeping is left. */
		ch->nr_ht = 0;
		while (ch->nr_obj)
			nv11_inst_del(&ch->obj[--ch->nr_obj]);
	}

	push = ch->push;
	userd = ch->userd;
	spin_lock_irqsave(&nv->hw_lock, flags);
	ch->active = false;
	ch->dead = false;
	ch->push = NULL;
	ch->userd = NULL;
	ch->owner = NULL;
	WRITE_ONCE(ch->gen, ch->gen + 1);
	spin_unlock_irqrestore(&nv->hw_lock, flags);
	wake_up_all(&nv->fence_wq);

	drm_gem_object_put(&userd->base);	/* no backing store, takes no lock */
	return push;
}

/* DRM file release: runs before the file's GEM handles are dropped. */
void nv11_channel_release(struct nv11_device *nv, struct drm_file *file)
{
	struct nv11_bo *push = NULL;

	mutex_lock(&nv->lock);
	if (nv->chan.active && nv->chan.owner == file)
		push = nv11_channel_destroy(nv);
	mutex_unlock(&nv->lock);
	if (push)
		drm_gem_object_put(&push->base);
}

/* ------------------------------------------------------------------ ioctls */

int nv11_channel_new_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct nv11_device *nv = to_nv11(drm);
	struct drm_nv11_channel_new *args = data;
	struct nv11_channel *ch = &nv->chan;
	struct drm_gem_object *gem;
	struct nv11_bo *push, *userd;
	unsigned long flags;
	int idx, ret;

	if (args->flags)
		return -EINVAL;
	if (!nv11_hw_enter(nv, &idx))
		return -ENODEV;

	gem = drm_gem_object_lookup(file, args->push_handle);
	if (!gem) {
		ret = -ENOENT;
		goto exit;
	}
	push = to_nv11_bo(gem);

	mutex_lock(&nv->lock);
	if (nv->halted) {
		ret = -ENODEV;
		goto unlock;
	}
	if (ch->active) {
		ret = -EBUSY;
		goto unlock;
	}

	ch->chid = 0;
	userd = nv11_userd_new(nv, ch->chid);
	if (IS_ERR(userd)) {
		ret = PTR_ERR(userd);
		goto unlock;
	}
	ret = drm_vma_node_allow(&userd->base.vma_node, file);
	if (ret)
		goto put_userd;
	ret = nv11_channel_add_objects(nv);
	if (ret)
		goto revoke;
	if (!nv11_gr_load_context(nv, ch->chid)) {
		drm_err(&nv->drm, "PGRAPH is busy without a channel, resetting\n");
		nv11_engine_reset(nv);
		if (!nv11_gr_load_context(nv, ch->chid)) {
			nv11_channel_del_objects(nv);
			ret = -EIO;
			goto revoke;
		}
	}

	spin_lock_irqsave(&nv->hw_lock, flags);
	ch->owner = file;
	ch->push = push;	/* takes over the lookup reference */
	ch->userd = userd;
	ch->dead = false;
	WRITE_ONCE(ch->gen, ch->gen + 1);
	ch->active = true;
	spin_unlock_irqrestore(&nv->hw_lock, flags);

	nv11_channel_start(nv, push->node.start, nv11_dma_inst(nv, push->domain));
	nv11_watchdog_arm(nv);

	args->chid = ch->chid;
	args->userd_size = NV11_USERD_SIZE;
	args->userd_offset = drm_vma_node_offset_addr(&userd->base.vma_node);
	args->push_offset = push->node.start;

	mutex_unlock(&nv->lock);
	nv11_hw_exit(nv, idx);
	return 0;

revoke:
	drm_vma_node_revoke(&userd->base.vma_node, file);
put_userd:
	drm_gem_object_put(&userd->base);
unlock:
	mutex_unlock(&nv->lock);
	drm_gem_object_put(gem);
exit:
	nv11_hw_exit(nv, idx);
	return ret;
}

int nv11_channel_free_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct nv11_device *nv = to_nv11(drm);
	struct drm_nv11_channel_free *args = data;
	struct nv11_bo *push = NULL;
	int idx;

	if (args->pad)
		return -EINVAL;
	if (!nv11_hw_enter(nv, &idx))
		return -ENODEV;

	mutex_lock(&nv->lock);
	if (nv->chan.active && nv->chan.owner == file && nv->chan.chid == args->chid)
		push = nv11_channel_destroy(nv);
	mutex_unlock(&nv->lock);
	if (push)
		drm_gem_object_put(&push->base);

	nv11_hw_exit(nv, idx);
	return push ? 0 : -ENOENT;
}

/* A reason to stop waiting other than the fence itself, or 0. */
static int nv11_wait_broken(struct nv11_device *nv, u32 gen)
{
	if (READ_ONCE(nv->halted))
		return -ENODEV;
	if (READ_ONCE(nv->chan.gen) != gen || READ_ONCE(nv->chan.dead))
		return -EIO;
	return 0;
}

/*
 * Read the fence. The device may go away while a client sleeps, so only the
 * register access itself is inside nv11_hw_enter(): held across the sleep, it
 * would make shutdown wait for a fence that nobody will ever signal.
 */
static int nv11_fence_read(struct nv11_device *nv, u32 gen, u32 *ref)
{
	int idx, ret;

	if (!nv11_hw_enter(nv, &idx))
		return -ENODEV;
	ret = nv11_wait_broken(nv, gen);
	*ref = nv11_channel_reference(nv);
	nv11_hw_exit(nv, idx);
	return ret;
}

/* Time to stop sleeping? Reached, dead and unplugged all count. */
static bool nv11_fence_done(struct nv11_device *nv, u32 gen, u32 fence)
{
	u32 ref = 0;

	return nv11_fence_read(nv, gen, &ref) || (s32)(ref - fence) >= 0;
}

int nv11_wait_fence_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct nv11_device *nv = to_nv11(drm);
	struct drm_nv11_wait_fence *args = data;
	bool forever = args->timeout_ns < 0;
	unsigned int poll_us = NV11_FENCE_POLL_MIN_US;
	ktime_t start = ktime_get(), spin_end = ktime_add_us(start, NV11_FENCE_SPIN_US);
	ktime_t end = forever ? KTIME_MAX : ktime_add_safe(start, args->timeout_ns);
	u32 gen;
	int ret;

	if (args->pad)
		return -EINVAL;

	mutex_lock(&nv->lock);
	gen = nv->chan.gen;
	ret = nv->halted ? -ENODEV :
	      nv->chan.active && nv->chan.owner == file && args->chid == nv->chan.chid ? 0 :
	      -ENOENT;
	mutex_unlock(&nv->lock);
	if (ret)
		return ret;

	for (;;) {
		/*
		 * Read the clock before the reference, so that a wait which was
		 * preempted past its deadline still sees a reached fence.
		 */
		ktime_t now = ktime_get();

		ret = nv11_fence_read(nv, gen, &args->reference);
		/* A fence reached before the channel died still counts. */
		if (ret != -ENODEV && READ_ONCE(nv->chan.gen) == gen &&
		    (s32)(args->reference - args->fence) >= 0) {
			ret = 0;
			break;
		}
		if (ret)
			break;
		if (ktime_compare(now, end) >= 0) {
			ret = -ETIME;
			break;
		}

		if (ktime_before(now, spin_end)) {
			cpu_relax();
			continue;
		}

		/* REFERENCE raises no interrupt, so poll with a growing period.
		 * A NOTIFY method or an error interrupt ends the sleep early. */
		ret = wait_event_interruptible_hrtimeout(nv->fence_wq,
			nv11_fence_done(nv, gen, args->fence),
			min_t(ktime_t, ktime_sub(end, now), ns_to_ktime(poll_us * NSEC_PER_USEC)));
		if (ret == -ERESTARTSYS)
			break;
		poll_us = min(poll_us * 2, NV11_FENCE_POLL_MAX_US);
	}

	/* A restarted or repeated call continues with the time that is left. */
	if (!forever)
		args->timeout_ns = max_t(s64, 0, ktime_to_ns(ktime_sub(end, ktime_get())));
	return ret;
}
