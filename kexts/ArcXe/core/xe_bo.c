// SPDX-License-Identifier: MIT
/*
 * Buffer objects: a piece of memory the GPU uses, in system memory or in video memory.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_bo.c: ___xe_bo_create_locked (the size and alignment rules: a buffer
 * in video memory is whole 64 KiB units on a card with XE_VRAM_FLAGS_NEED64K, which DG2 is), add_vram (placement),
 * __xe_bo_addr, xe_bo_vmap, xe_bo_put, and xe_bo_move (the one case of it that exists here: a new buffer, which has
 * no contents to move and is cleared instead). Copyright (c) 2021 Intel Corporation.
 *
 * Differences from Linux: no TTM underneath, so a buffer stays where it was created (no eviction, no migration
 * between system and video memory), is always backed from the start, and is one piece when it is in video memory.
 *
 * A user pointer (DRM_XE_VM_BIND_OP_MAP_USERPTR) is a buffer object too, around pages of the process that the OS
 * layer pinned (xe_bo_create_userptr; Linux: xe_vma_userptr_pin_pages and xe_hmm.c). It has no handle: the
 * mappings made of it hold it, and its pages are unpinned when the last of them goes. Pinned memory counts
 * against the same limit as clients' buffers in system memory. Linux pins for the moment and follows the process's
 * address space (an MMU notifier, and a repin before the next exec); here the pages stay pinned and stay the same
 * for the mapping's life.
 *
 * Clearing follows Linux's rule. A buffer made for a process (XE_BO_FLAG_USER; Linux: ttm_bo_type_device) in video
 * memory is cleared by the copy engine, contents and compression metadata, before xe_bo_create returns it, and
 * cannot be made at all while the copy engine's context does not exist. A buffer the driver makes for itself is
 * not cleared: it holds whatever was in video memory, and the driver writes what it needs. System memory comes
 * zeroed from the OS either way.
 */
#include <string.h>

#include "xe_core.h"

#define XE_BO_MAX_SIZE      (64ull * SZ_1G)

/* The alignment the largest entries a buffer of this size could be mapped with need (what a buddy block has). */
static u64 vram_align_for(u64 size)
{
    if (size >= SZ_1G)
        return SZ_1G;
    if (size >= SZ_2M)
        return SZ_2M;
    return SZ_64K;
}

int xe_bo_create(struct xe_device *xe, u64 size, u32 flags, struct xe_bo **out)
{
    const bool vram = flags & XE_BO_FLAG_VRAM;
    struct xe_bo *bo;
    int ret;

    *out = NULL;
    if (!size || size > XE_BO_MAX_SIZE)
        return -XE_EINVAL;
    if (!(flags & (XE_BO_FLAG_SYSTEM | XE_BO_FLAG_VRAM)) ||
        ((flags & XE_BO_FLAG_SYSTEM) && (flags & XE_BO_FLAG_VRAM)) ||
        (flags & ~(XE_BO_FLAG_SYSTEM | XE_BO_FLAG_VRAM | XE_BO_FLAG_NEEDS_CPU_ACCESS | XE_BO_FLAG_GGTT |
                   XE_BO_FLAG_USER | XE_BO_FLAG_CPU_WC)))
        return -XE_EINVAL;
    /* video memory in the global GTT is possible on this hardware; nothing here needs it yet */
    if (vram && (flags & XE_BO_FLAG_GGTT))
        return -XE_EINVAL;
    if (!vram && size > SZ_256M)
        return -XE_E2BIG;
    /* clients' buffers in system memory are wired: all of them together get so much and no more */
    if (!vram && (flags & XE_BO_FLAG_USER) &&
        xe->sysmem_user_bytes + ALIGN(size, (u64)XE_PAGE_SIZE) > xe_sysmem_limit(xe)) {
        xe->sysmem_refused++;
        return -XE_ENOSPC;
    }
    /* a process's buffer in video memory must be cleared, and only the copy engine can do that */
    if (vram && (flags & XE_BO_FLAG_USER) && !xe_migrate_ready(xe) && !xe->opt.mig_no_clear)
        return -XE_ENODEV;

    bo = xe_os_alloc(xe->os, sizeof(*bo));
    if (!bo) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    bo->flags = flags;
    bo->refs = 1;

    if (vram) {
        bo->size = ALIGN(size, (u64)SZ_64K);
        ret = xe_ttm_vram_mgr_alloc(xe, bo->size, vram_align_for(bo->size),
                                    (flags & XE_BO_FLAG_NEEDS_CPU_ACCESS) ? XE_VRAM_ALLOC_VISIBLE : 0,
                                    &bo->vram_offset);
        if (ret)
            goto err;
    } else {
        bo->size = ALIGN(size, (u64)XE_PAGE_SIZE);
        ret = xe_os_dma_alloc(xe->os, (size_t)bo->size, &bo->dma);
        if (ret) {
            memset(&bo->dma, 0, sizeof(bo->dma));
            goto err;
        }
        bo->vaddr = bo->dma.cpu;
        if (flags & XE_BO_FLAG_USER) {
            xe->sysmem_user_bytes += bo->size;
            if (xe->sysmem_user_bytes > xe->sysmem_user_peak)
                xe->sysmem_user_peak = xe->sysmem_user_bytes;
        }
        if (flags & XE_BO_FLAG_GGTT) {
            ret = xe_ggtt_insert_dma(xe, &bo->dma, &bo->ggtt);
            if (ret) {
                bo->ggtt = 0;
                xe_os_dma_free(xe->os, &bo->dma);
                if (flags & XE_BO_FLAG_USER)
                    xe->sysmem_user_bytes -= bo->size;
                goto err;
            }
        }
    }
    xe->bos_live++;

    if (vram && (flags & XE_BO_FLAG_USER)) {
        if (xe->opt.mig_no_clear) {
            xe_info(xe, "a buffer for a process (%llu KiB of video memory at %#llx) is handed out WITHOUT being "
                    "cleared (mig-no-clear)", (unsigned long long)(bo->size >> 10),
                    (unsigned long long)bo->vram_offset);
        } else {
            /* xe_bo_move: move_lacks_source, to video memory */
            ret = xe_migrate_clear(xe, bo, XE_MIGRATE_CLEAR_FLAG_FULL);
            if (ret) {
                xe_err(xe, "a new buffer (%llu KiB of video memory at %#llx) could not be cleared (error %d): it "
                       "is not handed out", (unsigned long long)(bo->size >> 10),
                       (unsigned long long)bo->vram_offset, -ret);
                xe_bo_put(xe, bo);
                return ret;
            }
        }
    }
    *out = bo;
    return 0;

err:
    xe_os_free(xe->os, bo, sizeof(*bo));
    return ret;
}

/*
 * A buffer object around size bytes of the process `task`, from uaddr on, pinned. The caller holds the one
 * reference. XE_EFAULT: not the process's memory to use that way. XE_ENOSPC: clients hold as much system memory
 * as they may.
 */
int xe_bo_create_userptr(struct xe_device *xe, void *task, u64 uaddr, u64 size, bool read_only, struct xe_bo **out)
{
    struct xe_bo *bo;
    int ret;

    *out = NULL;
    /* the driver's own client has no memory of its own to pin */
    if (!task || !uaddr || !size || !IS_ALIGNED(uaddr | size, (u64)XE_PAGE_SIZE) || size > XE_BO_MAX_SIZE)
        return -XE_EINVAL;
    if (xe->sysmem_user_bytes + size > xe_sysmem_limit(xe)) {
        xe->sysmem_refused++;
        return -XE_ENOSPC;
    }
    bo = xe_os_alloc(xe->os, sizeof(*bo));
    if (!bo) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    bo->flags = XE_BO_FLAG_SYSTEM | XE_BO_FLAG_USER | XE_BO_FLAG_USERPTR;
    bo->refs = 1;
    bo->size = size;
    ret = xe_os_user_pin(xe->os, task, uaddr, size, read_only, &bo->dma);
    if (ret) {
        xe_os_free(xe->os, bo, sizeof(*bo));
        return ret;
    }
    if ((u64)bo->dma.npages * XE_PAGE_SIZE != size) {
        xe_err(xe, "%llu bytes of a process's memory were pinned as %u pages", (unsigned long long)size,
               bo->dma.npages);
        xe_os_user_unpin(xe->os, &bo->dma);
        xe_os_free(xe->os, bo, sizeof(*bo));
        return -XE_EIO;
    }
    xe->sysmem_user_bytes += size;
    if (xe->sysmem_user_bytes > xe->sysmem_user_peak)
        xe->sysmem_user_peak = xe->sysmem_user_bytes;
    xe->userptr_pins++;
    xe->bos_live++;
    *out = bo;
    return 0;
}

void xe_bo_get(struct xe_bo *bo)
{
    bo->refs++;
}

/* Drops a reference. With the last one the memory goes back: nothing on the card may still refer to it. */
void xe_bo_put(struct xe_device *xe, struct xe_bo *bo)
{
    if (!bo)
        return;
    if (!bo->refs) {
        xe_err(xe, "a buffer object was released more often than it was taken");
        return;
    }
    if (--bo->refs)
        return;
    if (bo->vmas)
        xe_err(xe, "a buffer object is freed while %u mapping(s) still refer to it", bo->vmas);
    if (bo->user_maps)
        xe_err(xe, "a buffer object is freed while %u process view(s) of it are open", bo->user_maps);

    if (xe_bo_is_vram(bo)) {
        if (bo->vaddr)
            xe_os_vram_unmap(xe->os, bo->vaddr, (size_t)bo->size);
        xe_ttm_vram_mgr_free(xe, bo->vram_offset, bo->size);
    } else {
        if (bo->ggtt)
            xe_ggtt_remove(xe, bo->ggtt, bo->dma.npages);
        if (bo->flags & XE_BO_FLAG_USERPTR) {
            xe_os_user_unpin(xe->os, &bo->dma);
            xe->userptr_pins--;
        } else {
            xe_os_dma_free(xe->os, &bo->dma);
        }
        if ((bo->flags & XE_BO_FLAG_USER) && xe->sysmem_user_bytes >= bo->size)
            xe->sysmem_user_bytes -= bo->size;
    }
    xe->bos_live--;
    xe_os_free(xe->os, bo, sizeof(*bo));
}

/*
 * A CPU view of the buffer. System memory always has one; video memory gets a window through BAR 2, which is only
 * possible where BAR 2 reaches (create the buffer with XE_BO_FLAG_NEEDS_CPU_ACCESS). Every vmap needs its vunmap.
 */
int xe_bo_vmap(struct xe_device *xe, struct xe_bo *bo, void **cpu)
{
    *cpu = NULL;
    if (xe_bo_is_vram(bo) && !bo->vmaps) {
        if (!xe_bo_cpu_visible(xe, bo))
            return -XE_ENXIO;
        bo->vaddr = xe_os_vram_map(xe->os, bo->vram_offset, (size_t)bo->size);
        if (!bo->vaddr)
            return -XE_ENOMEM;
    }
    bo->vmaps++;
    *cpu = bo->vaddr;
    return 0;
}

void xe_bo_vunmap(struct xe_device *xe, struct xe_bo *bo)
{
    if (!bo->vmaps)
        return;
    if (--bo->vmaps || !xe_bo_is_vram(bo))
        return;
    xe_os_vram_unmap(xe->os, bo->vaddr, (size_t)bo->size);
    bo->vaddr = NULL;
}

/*
 * The address the card uses for the page at offset: its own address for video memory, a bus address for system
 * memory (__xe_bo_addr).
 */
u64 xe_bo_addr(const struct xe_device *xe, const struct xe_bo *bo, u64 offset)
{
    if (xe_bo_is_vram(bo))
        return xe->vram.tile_offset + bo->vram_offset + offset;
    return bo->dma.pages[offset >> XE_PAGE_SHIFT] + (offset & (XE_PAGE_SIZE - 1));
}

/*
 * How many bytes from offset on are one piece as the card sees them, up to 1 GiB (the largest page-table entry):
 * what Linux's xe_res_cursor reports as the size of the current segment.
 */
u64 xe_bo_contig(const struct xe_bo *bo, u64 offset)
{
    u64 page, run;

    if (offset >= bo->size)
        return 0;
    if (xe_bo_is_vram(bo))
        return bo->size - offset;

    page = offset >> XE_PAGE_SHIFT;
    run = XE_PAGE_SIZE - (offset & (XE_PAGE_SIZE - 1));
    while (page + 1 < bo->dma.npages && run < SZ_1G && bo->dma.pages[page + 1] == bo->dma.pages[page] + XE_PAGE_SIZE) {
        run += XE_PAGE_SIZE;
        page++;
    }
    return run;
}
