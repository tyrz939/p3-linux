// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * System memory as seen by the GPU (NV11_DOMAIN_AGP).
 *
 * AGP:      buffers are bound into the chipset's aperture; CPU and GPU both use
 *           the aperture address. GPU reads are not snooped, so the CPU side is
 *           write-combined and needs an sfence before each doorbell.
 * PCI GART: fallback for Bochs, "agp=0" and boards without a usable bridge. A
 *           flat page table in PRAMIN; PCI cycles snoop the CPU caches, so CPU
 *           mappings stay cached.
 */
#include <linux/agp_backend.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>

#include <drm/drm_managed.h>

#include "nv11drm_drv.h"

#define NV11_AGPSTAT_MODE_3_0	BIT(3)	/* AGPSTAT_MODE_3_0, private to drivers/char/agp */

static int nv11_agp = -1;
module_param_named(agp, nv11_agp, int, 0444);
MODULE_PARM_DESC(agp, "AGP rate: -1 = best (default), 0 = off (PCI GART), 1/2/4 = force");

#if IS_REACHABLE(CONFIG_AGP)

static int nv11_agp_probe(struct nv11_device *nv)
{
	struct agp_bridge_data *bridge;
	struct agp_kern_info info;
	int rate = nv11_agp;

	if (!rate) {
		drm_info(&nv->drm, "AGP disabled by module parameter\n");
		return -ENODEV;
	}
	if (!pci_find_capability(nv->pdev, PCI_CAP_ID_AGP))
		return -ENODEV;

	bridge = agp_backend_acquire(nv->pdev);
	if (!bridge) {
		drm_info(&nv->drm, "no AGP bridge available\n");
		return -ENODEV;
	}

	if (agp_copy_info(bridge, &info) || info.cant_use_aperture ||
	    !info.aper_base || !info.aper_size) {
		drm_warn(&nv->drm, "AGP bridge has no usable aperture\n");
		agp_backend_release(bridge);
		return -ENODEV;
	}

	nv->gart.mode = info.mode;
	if (rate > 0) {
		if (nv->gart.mode & NV11_AGPSTAT_MODE_3_0)
			rate /= 4;
		nv->gart.mode = (nv->gart.mode & ~0x7) | (rate & 0x7);
	}
	nv->gart.bridge = bridge;
	nv->gart.base = info.aper_base;
	nv->gart.size = info.aper_size << 20;
	nv->gart.mtrr = arch_phys_wc_add(nv->gart.base, nv->gart.size);
	return 0;
}

static void nv11_agp_set_mode(struct nv11_device *nv, u32 mode)
{
	agp_enable(nv->gart.bridge, mode);
}

static void nv11_agp_release(struct nv11_device *nv)
{
	agp_backend_release(nv->gart.bridge);
}

static int nv11_agp_bind(struct nv11_device *nv, struct nv11_bo *bo)
{
	int ret;

	bo->agp = agp_allocate_memory(nv->gart.bridge, bo->base.size >> PAGE_SHIFT,
				      AGP_NORMAL_MEMORY);
	if (!bo->agp)
		return -ENOMEM;

	ret = agp_bind_memory(bo->agp, bo->node.start >> PAGE_SHIFT);
	if (ret) {
		agp_free_memory(bo->agp);
		bo->agp = NULL;
	}
	return ret;
}

static void nv11_agp_unbind(struct nv11_bo *bo)
{
	if (!bo->agp)
		return;
	agp_unbind_memory(bo->agp);
	agp_free_memory(bo->agp);
	bo->agp = NULL;
}

#else /* !CONFIG_AGP */

static int nv11_agp_probe(struct nv11_device *nv) { return -ENODEV; }
static void nv11_agp_set_mode(struct nv11_device *nv, u32 mode) { }
static void nv11_agp_release(struct nv11_device *nv) { }
static int nv11_agp_bind(struct nv11_device *nv, struct nv11_bo *bo) { return -ENODEV; }
static void nv11_agp_unbind(struct nv11_bo *bo) { }

#endif

/* Runs after the last DRM file is closed, so no buffer is bound any more. */
static void nv11_gart_fini(struct drm_device *drm, void *unused)
{
	struct nv11_device *nv = to_nv11(drm);

	if (nv->gart.bridge) {
		nv11_agp_release(nv);
		nv->gart.bridge = NULL;
	}
	if (nv->gart.scratch) {
		dma_unmap_page(&nv->pdev->dev, nv->gart.scratch_dma, PAGE_SIZE,
			       DMA_BIDIRECTIONAL);
		__free_page(nv->gart.scratch);
		nv->gart.scratch = NULL;
	}
}

/* Choose AGP or PCI GART. Does not touch the GPU. */
int nv11_gart_probe(struct nv11_device *nv)
{
	struct device *dev = &nv->pdev->dev;
	int ret;

	ret = drmm_add_action_or_reset(&nv->drm, nv11_gart_fini, NULL);
	if (ret)
		return ret;

	if (!nv11_agp_probe(nv))
		return 0;

	nv->gart.scratch = alloc_page(GFP_KERNEL | __GFP_ZERO);
	if (!nv->gart.scratch)
		return -ENOMEM;
	nv->gart.scratch_dma = dma_map_page(dev, nv->gart.scratch, 0, PAGE_SIZE,
					    DMA_BIDIRECTIONAL);
	if (dma_mapping_error(dev, nv->gart.scratch_dma)) {
		__free_page(nv->gart.scratch);
		nv->gart.scratch = NULL;
		return -ENOMEM;
	}
	nv->gart.size = NV11_PCIGART_SIZE;
	return 0;
}

/* Negotiate the AGP link. The GPU must be freshly reset and idle. */
int nv11_gart_init(struct nv11_device *nv)
{
	if (!nv->gart.bridge)
		return 0;

	nv11_agp_set_mode(nv, nv->gart.mode);
	nv->gart.enabled = true;
	return 0;
}

/*
 * Take the card off the AGP protocol (nvkm_agp_preinit()). Fast writes go
 * first and on the bridge side too: if only the card dropped them, the next
 * CPU write to it could hang the bus. Also undoes whatever a VBIOS or a
 * previous kernel had enabled.
 */
void nv11_gart_disable(struct nv11_device *nv)
{
	u32 cmd = nv11_agp_command(nv);

	if (nv->gart.bridge && ((cmd | nv->gart.mode) & PCI_AGP_COMMAND_FW))
		nv11_agp_set_mode(nv, nv->gart.mode & ~PCI_AGP_COMMAND_FW);

	if (nv->gart.bridge || (cmd & PCI_AGP_COMMAND_AGP))
		nv_wr32(nv, NV_PBUS_PCI(NV_PCI_AGP_COMMAND), 0);
	nv->gart.enabled = false;
}

u32 nv11_agp_command(struct nv11_device *nv)
{
	return nv_rd32(nv, NV_PBUS_PCI(NV_PCI_AGP_COMMAND));
}

/* --------------------------------------------------------- PCI GART pages */

static void nv11_pcigart_set(struct nv11_device *nv, struct nv11_bo *bo, bool map)
{
	u32 pte = nv->gart.table.node.start + 8 + (bo->node.start >> PAGE_SHIFT) * 4;
	unsigned int i;

	for (i = 0; i < bo->npages; i++, pte += 4)
		nv_wi32(nv, pte, (map ? bo->dma[i] : nv->gart.scratch_dma) |
				 NV_DMA_PTE_PRESENT_RW);
	nv_ri32(nv, nv->gart.table.node.start);
}

static void nv11_pcigart_free_pages(struct nv11_device *nv, struct nv11_bo *bo)
{
	while (bo->npages) {
		bo->npages--;
		dma_unmap_page(&nv->pdev->dev, bo->dma[bo->npages], PAGE_SIZE,
			       DMA_BIDIRECTIONAL);
		/* Drops our reference; a live CPU mapping would hold its own. */
		__free_page(bo->pages[bo->npages]);
	}
	kvfree(bo->pages);
	kvfree(bo->dma);
	bo->pages = NULL;
	bo->dma = NULL;
}

static int nv11_pcigart_bind(struct nv11_device *nv, struct nv11_bo *bo)
{
	struct device *dev = &nv->pdev->dev;
	unsigned int n = bo->base.size >> PAGE_SHIFT;

	bo->pages = kvcalloc(n, sizeof(*bo->pages), GFP_KERNEL);
	bo->dma = kvcalloc(n, sizeof(*bo->dma), GFP_KERNEL);
	if (!bo->pages || !bo->dma)
		goto fail;

	while (bo->npages < n) {
		struct page *page = alloc_page(GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN);
		dma_addr_t dma;

		if (!page)
			goto fail;
		dma = dma_map_page(dev, page, 0, PAGE_SIZE, DMA_BIDIRECTIONAL);
		if (dma_mapping_error(dev, dma)) {
			__free_page(page);
			goto fail;
		}
		bo->pages[bo->npages] = page;
		bo->dma[bo->npages] = dma;
		bo->npages++;
	}

	nv11_pcigart_set(nv, bo, true);
	return 0;

fail:
	nv11_pcigart_free_pages(nv, bo);
	return -ENOMEM;
}

/* ------------------------------------------------------------------------ */

int nv11_gart_bind(struct nv11_device *nv, struct nv11_bo *bo)
{
	return nv->gart.bridge ? nv11_agp_bind(nv, bo) : nv11_pcigart_bind(nv, bo);
}

/* The GPU no longer uses the buffer. The caller holds nv->lock and made sure. */
void nv11_gart_unbind(struct nv11_device *nv, struct nv11_bo *bo)
{
	lockdep_assert_held(&nv->lock);

	if (nv->gart.bridge) {
		nv11_agp_unbind(bo);
		return;
	}
	if (!bo->pages)
		return;
	/* The table is in PRAMIN, which outlasts bus mastering but not .remove.
	 * quiet changes under nv->lock after the one and before the other. */
	if (!nv->quiet)
		nv11_pcigart_set(nv, bo, false);
	nv11_pcigart_free_pages(nv, bo);
}
