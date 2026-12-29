// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * PGRAPH: Celsius engine init, context load, tile regions, error reporting.
 * Port of nvkm/engine/gr/nv10.c for chipsets below 0x17, reduced to a single
 * channel.
 *
 * There is no hardware context switching on Celsius. PGRAPH raises
 * CONTEXT_SWITCH when a method arrives from a channel it does not hold, and
 * the CPU then loads 319 registers plus the indirect T&L "pipe" state.
 * With one channel only the initial load is ever needed, and channel creation
 * does it up front, in process context: it takes 1000 register writes and waits
 * that have no place in an interrupt handler. State is never saved,
 * so nouveau's DMA_VTXBUF FIFO injection (method 0x018c, hidden state that MMIO
 * cannot restore) is not needed either: nouveau skips it too for a context
 * whose GLOBALSTATE1 instance is still zero. Multi-client support must add both.
 */
#include "nv11drm_drv.h"

bool nv11_gr_idle(struct nv11_device *nv, unsigned int us)
{
	return nv_poll(us, !nv_rd32(nv, NV_PGRAPH_STATUS));
}

/* ----------------------------------------------------------------- context */

/* nv10_gr_ctx_regs[], in the same order, as { first register, count }. */
static const struct {
	u32 reg;
	u32 count;
} nv11_gr_ctx_ranges[] = {
	{ NV_PGRAPH_CTX_SWITCH(0), 5 },
	{ NV_PGRAPH_CTX_CACHE(0, 0), 40 },
	{ NV_PGRAPH_CTX_USER, 1 },
	{ 0x401000, 4 },	/* DMA_START_0/1, DMA_LENGTH, DMA_MISC */
	{ 0x400770, 1 },	/* DMA_PITCH */
	{ 0x400640, 25 },	/* BOFFSET, BBASE, BPITCH, BLIMIT, BSWIZZLE2/5 */
	{ 0x400710, 2 },	/* SURFACE, STATE */
	{ 0x400724, 1 },	/* BPIXEL */
	{ 0x400718, 1 },	/* NOTIFY */
	{ 0x400800, 2 },	/* PATT_COLOR0/1 */
	{ 0x400900, 64 },	/* PATT_COLORRAM */
	{ 0x400808, 3 },	/* PATTERN, PATTERN_SHAPE */
	{ 0x400600, 2 },	/* MONO_COLOR0, ROP3 */
	{ 0x400814, 1 },	/* CHROMA */
	{ 0x400608, 2 },	/* BETA_AND, BETA_PREMULT */
	{ 0x400e70, 8 },
	{ 0x400ea0, 3 },
	{ 0x400e90, 4 },
	{ 0x400f00, 16 },	/* WINDOWCLIP_HORIZONTAL/VERTICAL */
	{ NV_PGRAPH_XFMODE0, 4 }, /* XFMODE0/1, GLOBALSTATE0/1 */
	{ 0x400830, 1 },	/* STORED_FMT */
	{ 0x40050c, 1 },	/* SOURCE_COLOR */
	{ 0x400400, 64 },	/* ABS_X_RAM, ABS_Y_RAM */
	{ 0x400514, 14 },	/* XY_LOGIC_MISC, CLIP, ICLIP, UCLIP */
	{ 0x400550, 8 },	/* UCLIPA */
	{ 0x400e40, 12 },	/* register combiners */
	{ 0x400e00, 16 },
	{ 0x40057c, 5 },	/* PASSTHRU_0/1/2, DIMX_TEXTURE, WDIMX_TEXTURE */
	{ 0x400774, 2 },	/* DVD_COLORFMT, SCALED_FORMAT */
	{ 0x400510, 1 },	/* MISC24_0 */
	{ 0x400570, 3 },	/* MISC24_1/2, VALID2 */
	{ 0x400500, 3 },	/* X_MISC, Y_MISC, VALID1 */
};

/* Fresh-context values from nv10_gr_chan_new(); everything else is zero. */
static u32 nv11_gr_ctx_default(u32 reg, u32 chid)
{
	switch (reg) {
	case NV_PGRAPH_CTX_USER:	return chid << 24;
	case NV_PGRAPH_XY_LOGIC_MISC0:	return 0x0001ffff;
	case 0x400e10:			return 0x00001000;
	case 0x400e14:			return 0x00001000;
	case 0x400e30:			return 0x00080008;
	case 0x400e34:			return 0x00080008;
	case 0x400e88:			return 0x08000000;
	case 0x400e9c:			return 0x4b7fffff;
	default:			return 0;
	}
}

/*
 * Default T&L pipe state from nv10_gr_create_pipe(). These banks power up with
 * garbage and unset constants turn into NaNs, so every word is written; only
 * the non-zero ones are listed here, by dword index within their bank.
 */
struct nv11_pipe_word {
	u16 index;
	u32 value;
};

static const struct nv11_pipe_word nv11_pipe_6400[] = {
	{ 211, 0x3f800000 },	/*  1.0 */
	{ 212, 0x40000000 },	/*  2.0 */
	{ 213, 0x40000000 },
	{ 214, 0x40000000 },
	{ 215, 0x40000000 },
	{ 218, 0x3f800000 },
	{ 220, 0x3f000000 },	/*  0.5 */
	{ 221, 0x3f000000 },
	{ 226, 0x3f800000 },
	{ 232, 0x3f800000 },
	{ 233, 0x3f800000 },
	{ 234, 0x3f800000 },
	{ 235, 0x3f800000 },
};

static const struct nv11_pipe_word nv11_pipe_6800[] = {
	{ 162, 0x3f800000 },
};

static const struct nv11_pipe_word nv11_pipe_6c00[] = {
	{ 4, 0xbf800000 },	/* -1.0 */
};

static const struct nv11_pipe_word nv11_pipe_7000[] = {
	{ 12, 0x7149f2ca },	/* 1e30 */
	{ 16, 0x7149f2ca },
	{ 20, 0x7149f2ca },
	{ 24, 0x7149f2ca },
	{ 28, 0x7149f2ca },
	{ 32, 0x7149f2ca },
	{ 36, 0x7149f2ca },
	{ 40, 0x7149f2ca },
};

struct nv11_pipe_bank {
	u32 addr;
	u32 bytes;
	const struct nv11_pipe_word *words;
	unsigned int nr_words;
};

#define PIPE_ZERO(a, n)		{ .addr = (a), .bytes = (n) }
#define PIPE_BANK(a, n, w)	{ .addr = (a), .bytes = (n), .words = (w), \
				  .nr_words = ARRAY_SIZE(w) }

/* Upload order of nv10_gr_load_pipe() after XFMODE has been restored. */
static const struct nv11_pipe_bank nv11_pipe_banks[] = {
	PIPE_BANK(0x6400, 0x3b0, nv11_pipe_6400),
	PIPE_BANK(0x6800, 0x2f0, nv11_pipe_6800),
	PIPE_BANK(0x6c00, 0x030, nv11_pipe_6c00),
	PIPE_BANK(0x7000, 0x130, nv11_pipe_7000),
	PIPE_ZERO(0x7400, 0x0c0),
	PIPE_ZERO(0x7800, 0x0c0),
	PIPE_ZERO(0x4400, 0x080),
	PIPE_ZERO(0x0000, 0x040),
	PIPE_ZERO(0x0040, 0x010),
};

static const struct nv11_pipe_bank nv11_pipe_bank_0200 = PIPE_ZERO(0x0200, 0x0c0);

static void nv11_pipe_upload(struct nv11_device *nv, const struct nv11_pipe_bank *bank)
{
	const struct nv11_pipe_word *word = bank->words;
	const struct nv11_pipe_word *end = word + bank->nr_words;
	unsigned int i;

	nv_wr32(nv, NV_PGRAPH_PIPE_ADDRESS, bank->addr);
	for (i = 0; i < bank->bytes / 4; i++) {
		u32 value = 0;

		if (word < end && word->index == i)
			value = word++->value;
		nv_wr32(nv, NV_PGRAPH_PIPE_DATA, value);
	}
}

static void nv11_pipe_fill(struct nv11_device *nv, u32 value, unsigned int count)
{
	while (count--)
		nv_wr32(nv, NV_PGRAPH_PIPE_DATA, value);
}

/* nv10_gr_load_pipe() with the state of nv10_gr_create_pipe(). */
static bool nv11_gr_load_pipe(struct nv11_device *nv)
{
	u32 xfmode0, xfmode1;
	unsigned int i;

	if (!nv11_gr_idle(nv, NV11_IDLE_US))
		return false;

	/* Put the transform engine into a known mode to load bank 0x0200. */
	xfmode0 = nv_rd32(nv, NV_PGRAPH_XFMODE0);
	xfmode1 = nv_rd32(nv, NV_PGRAPH_XFMODE1);
	nv_wr32(nv, NV_PGRAPH_XFMODE0, 0x10000000);
	nv_wr32(nv, NV_PGRAPH_XFMODE1, 0x00000000);

	nv_wr32(nv, NV_PGRAPH_PIPE_ADDRESS, 0x000064c0);
	nv11_pipe_fill(nv, 0x3f800000, 4);
	nv11_pipe_fill(nv, 0x00000000, 4);
	nv_wr32(nv, NV_PGRAPH_PIPE_ADDRESS, 0x00006ab0);
	nv11_pipe_fill(nv, 0x3f800000, 3);
	nv_wr32(nv, NV_PGRAPH_PIPE_ADDRESS, 0x00006a80);
	nv11_pipe_fill(nv, 0x00000000, 3);
	nv_wr32(nv, NV_PGRAPH_PIPE_ADDRESS, 0x00000040);
	nv11_pipe_fill(nv, 0x00000008, 1);

	nv11_pipe_upload(nv, &nv11_pipe_bank_0200);
	if (!nv11_gr_idle(nv, NV11_IDLE_US))
		return false;

	nv_wr32(nv, NV_PGRAPH_XFMODE0, xfmode0);
	nv_wr32(nv, NV_PGRAPH_XFMODE1, xfmode1);
	for (i = 0; i < ARRAY_SIZE(nv11_pipe_banks); i++)
		nv11_pipe_upload(nv, &nv11_pipe_banks[i]);
	return nv11_gr_idle(nv, NV11_IDLE_US);
}

/*
 * nv10_gr_load_context() for a channel that has never run. Process context,
 * nv->lock held. PGRAPH takes no methods meanwhile, so it cannot interrupt us.
 * False if it would not go idle; only an engine reset helps then.
 */
bool nv11_gr_load_context(struct nv11_device *nv, u32 chid)
{
	unsigned int i, n;

	nv_mask(nv, NV_PGRAPH_FIFO, NV_PGRAPH_FIFO_ACCESS, 0);
	if (!nv11_gr_idle(nv, NV11_IDLE_US))
		return false;

	for (i = 0; i < ARRAY_SIZE(nv11_gr_ctx_ranges); i++) {
		for (n = 0; n < nv11_gr_ctx_ranges[i].count; n++) {
			u32 reg = nv11_gr_ctx_ranges[i].reg + n * 4;

			nv_wr32(nv, reg, nv11_gr_ctx_default(reg, chid));
		}
	}

	if (!nv11_gr_load_pipe(nv))
		return false;

	nv_wr32(nv, NV_PGRAPH_CTX_CONTROL, 0x10010100);
	nv_mask(nv, NV_PGRAPH_CTX_USER, 0xff000000, chid << 24);
	nv_mask(nv, NV_PGRAPH_FFINTFC_ST2, 0x30000000, 0x00000000);

	WRITE_ONCE(nv->gr_load, false);
	nv_mask(nv, NV_PGRAPH_FIFO, NV_PGRAPH_FIFO_ACCESS, NV_PGRAPH_FIFO_ACCESS);
	return true;
}

/*
 * Drop the loaded context (the tail of nv10_gr_unload_context()), so that the
 * next client starts from defaults. Caller holds hw_lock with PFIFO stopped and
 * has either drained the channel or is about to reset the engine.
 */
void nv11_gr_unload_context(struct nv11_device *nv)
{
	nv_mask(nv, NV_PGRAPH_FIFO, NV_PGRAPH_FIFO_ACCESS, 0);
	nv11_gr_idle(nv, NV11_ATOMIC_IDLE_US);
	nv_wr32(nv, NV_PGRAPH_CTX_CONTROL, 0x10000000);
	nv_mask(nv, NV_PGRAPH_CTX_USER, 0xff000000, NV10_PFIFO_CHID_INVALID << 24);
	nv_mask(nv, NV_PGRAPH_FIFO, NV_PGRAPH_FIFO_ACCESS, NV_PGRAPH_FIFO_ACCESS);
}

/* Hard interrupt: leave PGRAPH stalled and let nv11_fault_work() load it. */
static void nv11_gr_context_switch(struct nv11_device *nv)
{
	u32 chid = (nv_rd32(nv, NV_PGRAPH_TRAPPED_ADDR) >> 20) & NV10_PFIFO_CHID_MASK;

	atomic_inc(&nv->gr_loads);
	if (!nv->chan.active || nv->chan.stopped || nv->chan.chid != chid) {
		nv11_fault(nv, NV11_FAULT_GR_CHANNEL, &chid, 1);
		return;
	}
	nv_mask(nv, NV_PGRAPH_FIFO, NV_PGRAPH_FIFO_ACCESS, 0);
	WRITE_ONCE(nv->gr_load, true);
	queue_work(system_long_wq, &nv->fault_work);
}

/* ------------------------------------------------------------------- setup */

/* nv10_gr_init(). Caller has just reset PGRAPH through PMC_ENABLE. */
void nv11_gr_init(struct nv11_device *nv)
{
	unsigned int i;

	nv_wr32(nv, NV_PGRAPH_INTR, 0xffffffff);
	nv_wr32(nv, NV_PGRAPH_INTR_EN, 0xffffffff);

	nv_wr32(nv, NV_PGRAPH_DEBUG_0, 0xffffffff);
	nv_wr32(nv, NV_PGRAPH_DEBUG_0, 0x00000000);
	nv_wr32(nv, NV_PGRAPH_DEBUG_1, 0x00118700);
	nv_wr32(nv, NV_PGRAPH_DEBUG_2, 0x25f92ad9);
	nv_wr32(nv, NV_PGRAPH_DEBUG_3, 0x55de0830 | BIT(29) | BIT(31));
	nv_wr32(nv, NV_PGRAPH_DEBUG_4, 0x00000000);

	for (i = 0; i < 5; i++)
		nv_wr32(nv, NV_PGRAPH_CTX_SWITCH(i), 0x00000000);
	nv_wr32(nv, NV_PGRAPH_STATE, 0xffffffff);

	nv_mask(nv, NV_PGRAPH_CTX_USER, 0xff000000, NV10_PFIFO_CHID_INVALID << 24);
	nv_wr32(nv, NV_PGRAPH_CTX_CONTROL, 0x10000100);
	nv_wr32(nv, NV_PGRAPH_FFINTFC_ST2, 0x08000000);
	nv_wr32(nv, NV_PGRAPH_FIFO, NV_PGRAPH_FIFO_ACCESS);

	for (i = 0; i < NV11_TILE_REGIONS; i++)
		nv11_tile_prog(nv, i);
}

/*
 * Write tile region @i to PFB and mirror it into PGRAPH. Both engines must be
 * idle: PGRAPH caches the regions, and PFB remaps addresses the moment they
 * change.
 */
void nv11_tile_prog(struct nv11_device *nv, int i)
{
	const struct nv11_tile *tile = &nv->tile[i];

	nv_wr32(nv, NV_PFB_TLIMIT(i), tile->limit);
	nv_wr32(nv, NV_PFB_TSIZE(i), tile->pitch);
	nv_wr32(nv, NV_PFB_TILE(i), tile->addr);
	nv_rd32(nv, NV_PFB_TILE(i));

	nv_wr32(nv, NV_PGRAPH_TLIMIT(i), tile->limit);
	nv_wr32(nv, NV_PGRAPH_TSIZE(i), tile->pitch);
	nv_wr32(nv, NV_PGRAPH_TILE(i), tile->addr);
}

/* -------------------------------------------------------------- interrupts */

struct nv11_bitname {
	u32 mask;
	const char *name;
};

static const struct nv11_bitname nv11_gr_nsource[] = {
	{ BIT(0), "NOTIFICATION" },
	{ BIT(1), "DATA_ERROR" },
	{ BIT(2), "PROTECTION_ERROR" },
	{ BIT(3), "RANGE_EXCEPTION" },
	{ BIT(4), "LIMIT_COLOR" },
	{ BIT(5), "LIMIT_ZETA" },
	{ BIT(6), "ILLEGAL_MTHD" },
	{ BIT(7), "DMA_R_PROTECTION" },
	{ BIT(8), "DMA_W_PROTECTION" },
	{ BIT(9), "FORMAT_EXCEPTION" },
	{ BIT(10), "PATCH_EXCEPTION" },
	{ BIT(11), "STATE_INVALID" },
	{ BIT(12), "DOUBLE_NOTIFY" },
	{ BIT(13), "NOTIFY_IN_USE" },
	{ BIT(14), "METHOD_CNT" },
	{ BIT(15), "BFR_NOTIFICATION" },
	{ BIT(16), "DMA_VTX_PROTECTION" },
	{ BIT(17), "DMA_WIDTH_A" },
	{ BIT(18), "DMA_WIDTH_B" },
	{}
};

static const struct nv11_bitname nv11_gr_nstatus[] = {
	{ BIT(23), "STATE_IN_USE" },
	{ BIT(24), "INVALID_STATE" },
	{ BIT(25), "BAD_ARGUMENT" },
	{ BIT(26), "PROTECTION_FAULT" },
	{}
};

static const char *nv11_bitnames(char *buf, size_t size, const struct nv11_bitname *bn, u32 val)
{
	size_t len = 0;

	buf[0] = '\0';
	for (; bn->mask; bn++) {
		if (val & bn->mask)
			len += scnprintf(buf + len, size - len, "%s%s", len ? " " : "", bn->name);
	}
	return buf;
}

/* Called with hw_lock held. */
void nv11_gr_intr(struct nv11_device *nv)
{
	u32 stat = nv_rd32(nv, NV_PGRAPH_INTR);
	u32 nsource = nv_rd32(nv, NV_PGRAPH_NSOURCE);
	u32 show = stat & ~NV_PGRAPH_INTR_CONTEXT_SWITCH;

	/* A bare NOTIFY is userspace asking for a wakeup, not an error. */
	if (show == NV_PGRAPH_INTR_NOTIFY && !(nsource & ~NV_PGRAPH_NSOURCE_NOTIFICATION))
		show = 0;
	if (show) {
		u32 nstatus = nv_rd32(nv, NV_PGRAPH_NSTATUS);
		u32 addr = nv_rd32(nv, NV_PGRAPH_TRAPPED_ADDR);
		u32 data = nv_rd32(nv, NV_PGRAPH_TRAPPED_DATA);
		u32 class = nv_rd32(nv, NV_PGRAPH_CTX_CACHE((addr >> 16) & 7, 0)) & 0xfff;
		const u32 arg[] = { show, nsource, nstatus, addr, data, class };

		atomic_inc(&nv->gr_errors);
		nv11_fault(nv, NV11_FAULT_GR, arg, ARRAY_SIZE(arg));
	}

	if (stat & NV_PGRAPH_INTR_CONTEXT_SWITCH) {
		nv_wr32(nv, NV_PGRAPH_INTR, NV_PGRAPH_INTR_CONTEXT_SWITCH);
		nv11_gr_context_switch(nv);
	}

	nv_wr32(nv, NV_PGRAPH_INTR, stat & ~NV_PGRAPH_INTR_CONTEXT_SWITCH);
	if (!READ_ONCE(nv->gr_load))
		nv_wr32(nv, NV_PGRAPH_FIFO, NV_PGRAPH_FIFO_ACCESS);
}

/* Process context. */
void nv11_gr_report(struct nv11_device *nv, const struct nv11_fault *f)
{
	u32 nsource = f->arg[1], nstatus = f->arg[2], addr = f->arg[3];
	char src[128], sta[64];

	if (f->kind == NV11_FAULT_GR_CHANNEL) {
		drm_err_ratelimited(&nv->drm, "PGRAPH switch to unknown channel %u\n", f->arg[0]);
		return;
	}
	drm_err_ratelimited(&nv->drm,
			    "PGRAPH intr %08x nsource %08x [%s] nstatus %08x [%s] ch %u subc %u class %04x mthd %04x data %08x\n",
			    f->arg[0], nsource,
			    nv11_bitnames(src, sizeof(src), nv11_gr_nsource, nsource),
			    nstatus, nv11_bitnames(sta, sizeof(sta), nv11_gr_nstatus, nstatus),
			    (addr >> 20) & NV10_PFIFO_CHID_MASK, (addr >> 16) & 7, f->arg[5],
			    addr & 0x1ffc, f->arg[4]);
}
