// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * PRAMIN: the 512 KiB instance memory window at BAR0 + 0x700000, backed by the
 * top of VRAM. Layout (nvkm/subdev/instmem/nv04.c):
 *
 *   0x00000  VBIOS image, never touched
 *   0x10000  RAMHT   handle -> object hash table, 4096 entries
 *   0x18000  RAMFC   32 saved channel contexts
 *   0x18800  RAMRO   PFIFO runout area
 *   0x18a00  heap    DMA objects, engine objects, PCI GART page table
 *
 * Only the kernel writes here. No DMA object covers this range, so userspace
 * command streams cannot reach it.
 */
#include <drm/drm_managed.h>

#include "nv11drm_drv.h"

int nv11_inst_new(struct nv11_device *nv, u32 size, u32 align, struct nv11_inst *inst)
{
	u32 i;
	int ret;

	size = ALIGN(size, 16);
	ret = drm_mm_insert_node_generic(&nv->inst_heap, &inst->node, size,
					 max(align, 16u), 0, DRM_MM_INSERT_LOW);
	if (ret)
		return ret;

	for (i = 0; i < size; i += 4)
		nv_wi32(nv, inst->node.start + i, 0);
	return 0;
}

void nv11_inst_del(struct nv11_inst *inst)
{
	if (drm_mm_node_allocated(&inst->node))
		drm_mm_remove_node(&inst->node);
}

/* ------------------------------------------------------------------ RAMHT */

static u32 nv11_ramht_hash(u32 chid, u32 handle)
{
	u32 hash = 0;

	while (handle) {
		hash ^= handle & (BIT(NV_RAMHT_BITS) - 1);
		handle >>= NV_RAMHT_BITS;
	}
	return hash ^ (chid << (NV_RAMHT_BITS - 4));
}

int nv11_ramht_insert(struct nv11_device *nv, u32 chid, u32 handle, u32 engine, u32 inst)
{
	u32 context = NV_RAMHT_CTX_VALID | chid << NV_RAMHT_CTX_CHID_SHIFT |
		      engine << NV_RAMHT_CTX_ENGINE_SHIFT | inst >> 4;
	u32 slot = nv11_ramht_hash(chid, handle);
	unsigned int probe;

	/* The puller gives up after RAMHT_SEARCH entries, so we must as well. */
	for (probe = 0; probe < NV_RAMHT_SEARCH; probe++) {
		u32 entry = NV_RAMHT_BASE + slot * 8;

		if (!(nv_ri32(nv, entry + 4) & NV_RAMHT_CTX_VALID)) {
			nv_wi32(nv, entry + 0, handle);
			nv_wi32(nv, entry + 4, context);
			return 0;
		}
		slot = (slot + 1) & (BIT(NV_RAMHT_BITS) - 1);
	}
	return -ENOSPC;
}

void nv11_ramht_remove_channel(struct nv11_device *nv, u32 chid)
{
	u32 entry;

	for (entry = NV_RAMHT_BASE; entry < NV_RAMHT_BASE + NV_RAMHT_SIZE; entry += 8) {
		u32 context = nv_ri32(nv, entry + 4);

		if ((context & NV_RAMHT_CTX_VALID) &&
		    ((context >> NV_RAMHT_CTX_CHID_SHIFT) & NV10_PFIFO_CHID_MASK) == chid) {
			nv_wi32(nv, entry + 4, 0);
			nv_wi32(nv, entry + 0, 0);
		}
	}
}

/* ------------------------------------------------------------ DMA objects */

/* A linear, read/write, 16-byte NV04 DMA object covering [base, base + size). */
static int nv11_dma_new(struct nv11_device *nv, u32 target, u32 base, u32 size,
			struct nv11_inst *inst)
{
	int ret = nv11_inst_new(nv, 16, 16, inst);
	u32 at = inst->node.start;

	if (ret)
		return ret;

	nv_wi32(nv, at + 0x0, NV_DMA_IN_MEMORY | target | (base & 0xfff) << 20);
	nv_wi32(nv, at + 0x4, size - 1);
	nv_wi32(nv, at + 0x8, (base & 0xfffff000) | NV_DMA_PAGE_RW);
	nv_wi32(nv, at + 0xc, (base & 0xfffff000) | NV_DMA_PAGE_RW);
	return 0;
}

/* Instance address of the kernel's DMA object for a memory domain. */
u32 nv11_dma_inst(struct nv11_device *nv, u32 domain)
{
	if (domain != NV11_DOMAIN_AGP)
		return nv->dma_vram.node.start;

	/* The PCI page table starts with its own DMA object header. */
	return nv->gart.bridge ? nv->dma_agp.node.start : nv->gart.table.node.start;
}

static int nv11_pcigart_table_new(struct nv11_device *nv)
{
	u32 at, i;
	int ret;

	ret = nv11_inst_new(nv, 8 + NV11_PCIGART_PTES * 4, 0x1000, &nv->gart.table);
	if (ret)
		return ret;

	at = nv->gart.table.node.start;
	nv_wi32(nv, at + 0, NV_DMA_PCI_PAGE_TABLE);
	nv_wi32(nv, at + 4, NV11_PCIGART_SIZE - 1);
	/*
	 * Unbound pages point at a scratch page rather than physical page 0,
	 * so a stray GPU access can never land in somebody else's memory.
	 */
	for (i = 0; i < NV11_PCIGART_PTES; i++)
		nv_wi32(nv, at + 8 + i * 4, nv->gart.scratch_dma | NV_DMA_PTE_PRESENT_RW);
	return 0;
}

static void nv11_pramin_fini(struct drm_device *drm, void *unused)
{
	struct nv11_device *nv = to_nv11(drm);

	nv11_inst_del(&nv->gart.table);
	nv11_inst_del(&nv->dma_notify);
	nv11_inst_del(&nv->ntfy_buf);
	nv11_inst_del(&nv->dma_agp);
	nv11_inst_del(&nv->dma_vram);
	drm_mm_takedown(&nv->inst_heap);
}

int nv11_pramin_init(struct nv11_device *nv)
{
	u32 i;
	int ret;

	drm_mm_init(&nv->inst_heap, NV_INST_HEAP_BASE, NV_INST_HEAP_SIZE);
	ret = drmm_add_action_or_reset(&nv->drm, nv11_pramin_fini, NULL);
	if (ret)
		return ret;

	/* A previous driver or kernel may have left anything here. */
	for (i = NV_RAMHT_BASE; i < NV_RAMRO_BASE + NV_RAMRO_SIZE; i += 4)
		nv_wi32(nv, i, 0);

	ret = nv11_dma_new(nv, NV_DMA_FLAGS_VRAM_LINEAR, 0, nv->vram_usable, &nv->dma_vram);
	if (ret)
		return ret;

	/*
	 * M2MF writes a 16-byte completion record, the second one of its
	 * notifier, after every copy, and hangs with STATE_INVALID if it has
	 * nowhere to put it. PRAMIN is VRAM seen backwards: offset x is at
	 * (top - x), in units of 16 bytes. A 64-byte block is the same
	 * memory either way, whatever the unit.
	 */
	ret = nv11_inst_new(nv, NV11_NOTIFY_SIZE, NV11_NOTIFY_SIZE, &nv->ntfy_buf);
	if (ret)
		return ret;
	ret = nv11_dma_new(nv, NV_DMA_FLAGS_VRAM_LINEAR,
			   nv->vram_size - nv->ntfy_buf.node.start - NV11_NOTIFY_SIZE,
			   NV11_NOTIFY_SIZE, &nv->dma_notify);
	if (ret)
		return ret;

	if (nv->gart.bridge)
		ret = nv11_dma_new(nv, NV_DMA_FLAGS_AGP_LINEAR, nv->gart.base,
				   nv->gart.size, &nv->dma_agp);
	else
		ret = nv11_pcigart_table_new(nv);
	if (ret)
		return ret;

	nv_ri32(nv, NV_RAMHT_BASE);	/* flush posted writes */
	return 0;
}
