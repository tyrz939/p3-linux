// SPDX-License-Identifier: GPL-2.0 OR MIT
/*
 * Buffer objects at fixed addresses.
 *
 * VRAM is split in half: colour and textures below the split, depth/stencil
 * above it. nouveau_bo.c does the same on Celsius because colour and zeta then
 * hit different memory controller units, which it measured as up to 9 times
 * faster. Buffers never move, so there is no TTM and there are no relocations.
 */
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_vma_manager.h>

#include "nv11drm_drv.h"

/* ------------------------------------------------------------ tile regions */

/* The hardware takes 256 * {1, 3, 5, 7} * 2^n. */
static bool nv11_tile_pitch_valid(u32 pitch)
{
	u32 units = pitch >> 8;

	if (!pitch || (pitch & 0xff) || pitch > NV11_TILE_PITCH_MAX)
		return false;
	return (units >> __ffs(units)) <= 7;
}

/*
 * Load region @i into both engines. PFB remaps addresses the moment a region
 * changes, so nothing may be in flight: the caller holds nv->lock and got the
 * GPU quiet under it. False if an engine disagrees; nothing is written then.
 */
static bool nv11_tile_update(struct nv11_device *nv, int i)
{
	unsigned long flags;
	bool ok;

	if (nv->halted)
		return true;	/* nv11_quiesce() clears all of them */

	spin_lock_irqsave(&nv->hw_lock, flags);
	ok = nv11_fifo_pause(nv) && nv11_gr_idle(nv, NV11_ATOMIC_IDLE_US);
	if (ok)
		nv11_tile_prog(nv, i);
	nv11_fifo_resume(nv);
	spin_unlock_irqrestore(&nv->hw_lock, flags);

	if (ok && nv->tile[i].addr && !(nv_rd32(nv, NV_PFB_TSTATUS(i)) & NV_PFB_TSTATUS_VALID))
		drm_dbg(&nv->drm, "tile region %d not reported valid\n", i);
	return ok;
}

/*
 * Claim a region for [addr, addr + size); -1 if there is none to be had, and
 * the buffer stays linear. mm_lock held.
 */
static int nv11_tile_get(struct nv11_device *nv, u32 addr, u32 size, u32 pitch)
{
	bool ok;
	int i;

	for (i = 0; i < NV11_TILE_REGIONS && nv->tile[i].addr; i++)
		;
	if (i == NV11_TILE_REGIONS)
		return -1;

	mutex_lock(&nv->lock);
	nv11_gpu_quiet(nv);
	nv->tile[i].addr = NV_PFB_TILE_ENABLE | addr;
	nv->tile[i].limit = addr + size - 1;
	nv->tile[i].pitch = pitch;
	ok = nv11_tile_update(nv, i);
	if (!ok)
		memset(&nv->tile[i], 0, sizeof(nv->tile[i]));
	mutex_unlock(&nv->lock);

	if (!ok)
		drm_warn(&nv->drm, "GPU not idle, tile region %d left alone\n", i);
	return ok ? i : -1;
}

/* Give a region back. mm_lock and nv->lock held, the GPU is quiet. */
static void nv11_tile_put(struct nv11_device *nv, int i)
{
	memset(&nv->tile[i], 0, sizeof(nv->tile[i]));
	if (nv11_tile_update(nv, i))
		return;

	/* The range is about to be reused, so the region cannot stay. A reset
	 * reloads every region from the table, this one as unused. */
	drm_warn(&nv->drm, "GPU not idle, resetting to clear tile region %d\n", i);
	if (nv->chan.active && !nv->chan.stopped)
		nv11_channel_kill(nv, "blocks a tile region");
	else
		nv11_engine_reset(nv);
}

/* --------------------------------------------------------- buffer lifetime */

/*
 * Freeing is one step under both locks. From the moment the GPU is seen idle
 * until the range is back in its pool no client can submit anything, so queued
 * commands can neither reach pages that belong to somebody else by now nor a
 * successor in VRAM. Once nv->halted is set the GPU is idle for good, and
 * everything below knows that, so this needs no gate of its own: skipping the wait
 * because a shutdown has begun would free pages under DMA that has not ended yet.
 * The last reference is never dropped with nv->lock held,
 * except for the doorbell object, which has no node and skips all this.
 */
static void nv11_bo_free(struct drm_gem_object *gem)
{
	struct nv11_device *nv = to_nv11(gem->dev);
	struct nv11_bo *bo = to_nv11_bo(gem);

	if (drm_mm_node_allocated(&bo->node)) {
		mutex_lock(&nv->mm_lock);
		mutex_lock(&nv->lock);
		nv11_gpu_quiet(nv);
		nv11_gart_unbind(nv, bo);
		if (bo->tile >= 0)
			nv11_tile_put(nv, bo->tile);
		nv->pool_used[bo->domain] -= bo->node.size;
		drm_mm_remove_node(&bo->node);
		mutex_unlock(&nv->lock);
		mutex_unlock(&nv->mm_lock);
	}

	drm_gem_object_release(gem);
	kfree(bo);
}

static int nv11_bo_mmap(struct drm_gem_object *gem, struct vm_area_struct *vma)
{
	struct nv11_device *nv = to_nv11(gem->dev);
	struct nv11_bo *bo = to_nv11_bo(gem);
	unsigned long size = vma->vm_end - vma->vm_start;
	resource_size_t phys;
	pgprot_t prot = vm_get_page_prot(vma->vm_flags);

	if (READ_ONCE(nv->halted))
		return -ENODEV;
	/* Copy-on-write makes no sense for device memory. */
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;

	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);

	if (bo->pages) {
		unsigned long addr = vma->vm_start;
		unsigned int i;
		int ret;

		/* PCI GART pages: PCI cycles are snooped, keep them cached. */
		for (i = 0; i < size >> PAGE_SHIFT; i++, addr += PAGE_SIZE) {
			ret = vm_insert_page(vma, addr, bo->pages[i]);
			if (ret)
				return ret;
		}
		return 0;
	}

	switch (bo->domain) {
	case NV11_DOMAIN_VRAM_LOW:
	case NV11_DOMAIN_VRAM_HIGH:
		phys = nv->vram_phys + bo->node.start;
		prot = pgprot_writecombine(prot);
		break;
	case NV11_DOMAIN_AGP:
		phys = nv->gart.base + bo->node.start;
		prot = pgprot_writecombine(prot);
		break;
	case NV11_DOMAIN_USERD:
		/* Mapped on first use by nv11_vm_fault(). */
		vm_flags_set(vma, VM_IO | VM_PFNMAP);
		vma->vm_page_prot = pgprot_noncached(prot);
		return 0;
	default:
		return -EINVAL;
	}

	/*
	 * Without PAT (disabled on Pentium III) "writecombine" is UC-minus, and
	 * the MTRRs set up at probe time turn it into real write-combining.
	 */
	vma->vm_page_prot = prot;
	return io_remap_pfn_range(vma, vma->vm_start, phys >> PAGE_SHIFT, size, prot);
}

/*
 * Doorbell pages are inserted here, under nv->lock, so that a mapping created
 * while its channel is being torn down cannot survive and reach the next one.
 * Everything else is fully mapped by mmap(); a fault there means the mapping
 * has been revoked.
 */
static vm_fault_t nv11_vm_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct drm_gem_object *gem = vma->vm_private_data;
	struct nv11_device *nv = to_nv11(gem->dev);
	struct nv11_bo *bo = to_nv11_bo(gem);
	vm_fault_t ret = VM_FAULT_SIGBUS;
	resource_size_t phys;

	if (bo->domain != NV11_DOMAIN_USERD)
		return ret;

	mutex_lock(&nv->lock);
	if (!nv->halted && nv->chan.active && nv->chan.userd == bo && nv->chan.stopped) {
		/* Plain memory: reads are harmless, doorbells go nowhere, and
		 * the client learns of the loss from its next fence wait. */
		ret = vmf_insert_pfn_prot(vma, vmf->address,
					  virt_to_phys(nv->chan.snapshot) >> PAGE_SHIFT,
					  vm_get_page_prot(vma->vm_flags));
	} else if (!nv->halted && nv->chan.active && nv->chan.userd == bo) {
		phys = nv->mmio_phys + NV_USERD(nv->chan.chid) +
		       (vmf->address & PAGE_MASK) - vma->vm_start;
		ret = vmf_insert_pfn(vma, vmf->address, phys >> PAGE_SHIFT);
	}
	mutex_unlock(&nv->lock);
	return ret;
}

static const struct vm_operations_struct nv11_vm_ops = {
	.fault = nv11_vm_fault,
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};

static const struct drm_gem_object_funcs nv11_gem_funcs = {
	.free = nv11_bo_free,
	.mmap = nv11_bo_mmap,
	.vm_ops = &nv11_vm_ops,
};

static struct nv11_bo *nv11_bo_alloc(struct nv11_device *nv, u32 domain, size_t size)
{
	struct nv11_bo *bo = kzalloc(sizeof(*bo), GFP_KERNEL);
	int ret;

	if (!bo)
		return ERR_PTR(-ENOMEM);

	bo->domain = domain;
	bo->tile = -1;
	bo->base.funcs = &nv11_gem_funcs;
	drm_gem_private_object_init(&nv->drm, &bo->base, size);

	ret = drm_gem_create_mmap_offset(&bo->base);
	if (ret) {
		drm_gem_object_put(&bo->base);
		return ERR_PTR(ret);
	}
	return bo;
}

/* The channel doorbell as an mmap()-able object without a handle. */
struct nv11_bo *nv11_userd_new(struct nv11_device *nv, u32 chid)
{
	return nv11_bo_alloc(nv, NV11_DOMAIN_USERD, NV11_USERD_SIZE);
}

/* New buffers are zeroed so they never expose another process's pixels. */
static void nv11_vram_clear(struct nv11_device *nv, u32 offset, u32 size)
{
	while (size) {
		u32 chunk = min_t(u32, size, SZ_256K);

		memset_io(nv->vram + offset, 0, chunk);
		offset += chunk;
		size -= chunk;
		cond_resched();
	}
	wmb();	/* drain the write-combining buffers */
}

int nv11_gem_new_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct nv11_device *nv = to_nv11(drm);
	struct drm_nv11_gem_new *args = data;
	bool vram = args->domain != NV11_DOMAIN_AGP;
	bool tiled = args->flags & NV11_FLAG_TILED;
	u32 align = PAGE_SIZE;
	struct nv11_bo *bo;
	u64 size;
	int idx, ret;

	if (args->domain >= NV11_POOLS || (args->flags & ~NV11_FLAG_TILED))
		return -EINVAL;
	if (!args->size)
		return -EINVAL;
	if (args->size > nv->pool_size[args->domain])
		return -ENOSPC;
	if (tiled ? !vram || !nv11_tile_pitch_valid(args->tile_pitch) : args->tile_pitch != 0)
		return -EINVAL;

	size = args->size;
	if (tiled) {
		/*
		 * nouveau_bo_fixup_align(): 16 KiB start, whole 32-line tiles.
		 * Regions also end on 16 KiB; keep the next buffer out of ours.
		 */
		u32 unit = 32 * args->tile_pitch;

		if (!IS_ALIGNED(unit, NV11_TILE_ALIGN))
			unit *= 2;
		size = roundup_u64(size, unit);
		align = NV11_TILE_ALIGN;
	}
	size = PAGE_ALIGN(size);

	/* Keeps VRAM and the GART there until the buffer is cleared and bound. */
	if (!nv11_hw_enter(nv, &idx))
		return -ENODEV;

	bo = nv11_bo_alloc(nv, args->domain, size);
	if (IS_ERR(bo)) {
		ret = PTR_ERR(bo);
		goto exit;
	}

	mutex_lock(&nv->mm_lock);
	ret = drm_mm_insert_node_generic(&nv->pool[args->domain], &bo->node, size, align, 0,
					 DRM_MM_INSERT_BEST);
	if (!ret) {
		nv->pool_used[args->domain] += size;
		if (tiled)
			bo->tile = nv11_tile_get(nv, bo->node.start, size, args->tile_pitch);
	}
	mutex_unlock(&nv->mm_lock);
	if (ret)
		goto put;

	/* After the tile region is live: it changes where the bytes land. */
	if (vram)
		nv11_vram_clear(nv, bo->node.start, size);
	else
		ret = nv11_gart_bind(nv, bo);
	if (ret)
		goto put;

	args->size = size;
	args->flags = bo->tile >= 0 ? NV11_FLAG_TILED : 0;
	args->gpu_offset = bo->node.start;
	args->map_offset = drm_vma_node_offset_addr(&bo->base.vma_node);
	ret = drm_gem_handle_create(file, &bo->base, &args->handle);
put:
	drm_gem_object_put(&bo->base);	/* the handle holds its own reference */
exit:
	nv11_hw_exit(nv, idx);
	return ret;
}

/* ------------------------------------------------------------------- setup */

static void nv11_gem_fini(struct drm_device *drm, void *unused)
{
	struct nv11_device *nv = to_nv11(drm);
	int i;

	for (i = 0; i < NV11_POOLS; i++)
		drm_mm_takedown(&nv->pool[i]);
}

int nv11_gem_init(struct nv11_device *nv)
{
	const u32 low = nv->vram_split - NV11_VGA_PLANES_SIZE;

	nv->pool_size[NV11_DOMAIN_VRAM_LOW] = low;
	nv->pool_size[NV11_DOMAIN_VRAM_HIGH] = nv->vram_usable - nv->vram_split;
	nv->pool_size[NV11_DOMAIN_AGP] = nv->gart.size;

	/* The VGA text console keeps its characters and font at the bottom. */
	drm_mm_init(&nv->pool[NV11_DOMAIN_VRAM_LOW], NV11_VGA_PLANES_SIZE, low);
	drm_mm_init(&nv->pool[NV11_DOMAIN_VRAM_HIGH], nv->vram_split,
		    nv->vram_usable - nv->vram_split);
	drm_mm_init(&nv->pool[NV11_DOMAIN_AGP], 0, nv->gart.size);
	return drmm_add_action_or_reset(&nv->drm, nv11_gem_fini, NULL);
}

/*
 * drm_release() drops GEM handles before it calls ->postclose(), which would
 * free buffers under a running channel. Tear the channel down first.
 */
static int nv11_release(struct inode *inode, struct file *filp)
{
	struct drm_file *file = filp->private_data;

	nv11_channel_release(to_nv11(file->minor->dev), file);
	return drm_release(inode, filp);
}

const struct file_operations nv11_fops = {
	.owner = THIS_MODULE,
	.open = drm_open,
	.release = nv11_release,
	.unlocked_ioctl = drm_ioctl,
	.compat_ioctl = drm_compat_ioctl,
	.poll = drm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = drm_gem_mmap,
	.fop_flags = FOP_UNSIGNED_OFFSET,
};
