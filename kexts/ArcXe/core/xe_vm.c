// SPDX-License-Identifier: MIT
/*
 * An address space: 48 bits of GPU addresses with buffers mapped into it, for the contexts that run in it.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_vm.c (xe_vm_create and xe_vm_create_scratch, xe_vm_pdp4_descriptor,
 * xe_vm_bind_ioctl with vm_bind_ioctl_check_args and xe_vm_bind_ioctl_validate_bo, what its MAP, MAP_USERPTR,
 * UNMAP and UNMAP_ALL operations come to, xe_vm_close_and_put) and xe_pt.c (bind_op_prepare's and
 * unbind_op_prepare's rules for when the card's cached translations must go, and invalidation_fence_work_func:
 * tables and memory are let go only after the card confirmed). Copyright (c) 2021-2022 Intel Corporation.
 *
 * Differences from Linux: mappings are kept in a sorted list, not an interval tree, and an operation is carried
 * out at once and waited for, where Linux queues it and signals a fence. So a bind is finished when the call
 * returns, the sync objects it was to signal hold a finished fence, and a bind queue (xe_exec.c) orders nothing.
 * A MAP replaces whatever its range held and an UNMAP takes any range out, as on Linux (its REMAP), but in two
 * steps where Linux makes one: first the range is emptied, with the mappings and page-table entries it cuts
 * through split (xe_vm_unbind_range, xe_pt_split), then the new mapping is written. What stays mapped is never
 * touched; the range itself reads as unmapped in between. A user pointer's pages are pinned when it is mapped
 * and stay the same pages until it is unmapped, where Linux follows the process's address space and maps again
 * what changed. There are no faulting address spaces (DG2 cannot), no eviction to rebind after. An
 * address space is an object of its own but is not counted by reference: it goes when the last context in it has.
 * One made with XE_VM_FLAG_MIGRATION gets only its root table here: the copy engine's context fills in the rest by
 * hand (xe_migrate.c), and nothing can be mapped into it with xe_vm_bind.
 */
#include <string.h>

#include "xe_core.h"
#include "arcxe_uapi.h"

#define XE_VM_SIZE  (1ull << 48)

static bool vm_card_may_run(const struct xe_device *xe)
{
    return xe_guc_ct_enabled(xe) && xe->guc.submission_enabled;
}

/*
 * Has the card drop what it cached about [start, end) of this address space, and waits until it says it has.
 * When the GuC is not scheduling anything, no engine can be holding a translation and there is nothing to do.
 */
static int vm_invalidate(struct xe_device *xe, struct xe_vm *vm, u64 start, u64 end)
{
    int ret;

    if (!vm_card_may_run(xe) || xe->opt.mem_no_inval)
        return 0;
    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return ret;
    ret = xe_gt_tlb_invalidation_range(xe, start, end, 0);
    xe_force_wake_put(xe, XE_FW_GT);
    vm->invalidations++;
    return ret;
}

int xe_vm_create(struct xe_device *xe, u32 flags, struct xe_vm **out)
{
    struct xe_vm *vm;
    int ret;

    *out = NULL;
    if (flags & ~(XE_VM_FLAG_SCRATCH_PAGE | XE_VM_FLAG_MIGRATION))
        return -XE_EINVAL;
    /* the copy engine's address space has no scratch: what it does not map must fault */
    if ((flags & XE_VM_FLAG_MIGRATION) && (flags & XE_VM_FLAG_SCRATCH_PAGE))
        return -XE_EINVAL;
    ret = xe_ttm_vram_mgr_init(xe);
    if (ret)
        return ret;

    vm = xe_os_alloc(xe->os, sizeof(*vm));
    if (!vm) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    vm->flags = flags;
    vm->bind_gen = 1;

    if (flags & XE_VM_FLAG_SCRATCH_PAGE) {
        /* xe_vm_create_scratch: one table per level from the largest huge entry up to below the root */
        ret = xe_pt_create(xe, vm, MAX_HUGEPTE_LEVEL, &vm->scratch_pt);
        if (ret)
            goto err;
        xe_pt_populate_empty(vm, vm->scratch_pt);
    }
    ret = xe_pt_create(xe, vm, XE_VM_MAX_LEVEL, &vm->root);
    if (ret) {
        if (vm->scratch_pt)
            xe_pt_destroy(xe, vm, vm->scratch_pt);
        goto err;
    }
    xe_pt_populate_empty(vm, vm->root);
    *out = vm;
    return 0;

err:
    xe_os_free(xe->os, vm, sizeof(*vm));
    return ret;
}

/* The mapping that covers addr, or NULL. */
const struct xe_vma *xe_vm_find_vma(const struct xe_vm *vm, u64 addr)
{
    const struct xe_vma *vma;

    for (vma = vm->vmas; vma && vma->start <= addr; vma = vma->next)
        if (addr < vma->end)
            return vma;
    return NULL;
}

/*
 * Maps size bytes of bo, from bo_offset on, at addr. With XE_VMA_NULL and no buffer the range maps nothing: reads
 * give zero and writes are dropped. Everything is a multiple of 4 KiB, and of 64 KiB when the buffer is in video
 * memory. Fails with XE_EBUSY when any of the range is mapped already.
 */
int xe_vm_bind(struct xe_device *xe, struct xe_vm *vm, u64 addr, struct xe_bo *bo, u64 bo_offset, u64 size,
               u32 flags)
{
    return xe_vm_bind_pat(xe, vm, addr, bo, bo_offset, size, flags, XE_PAT_INDEX_WB);
}

/* The same, with the caching mode the entries name: an index into the table xe_pat.c programs. */
int xe_vm_bind_pat(struct xe_device *xe, struct xe_vm *vm, u64 addr, struct xe_bo *bo, u64 bo_offset, u64 size,
                   u32 flags, u16 pat_index)
{
    struct xe_vma *prev = NULL, *next, *vma;
    struct xe_pt *dead = NULL;
    int ret;

    if (!vm)
        return -XE_ENODEV;
    if (xe_vm_is_migration(vm))
        return -XE_EINVAL;
    if ((flags & ~(XE_VMA_READ_ONLY | XE_VMA_NULL | XE_VMA_LAZY)) || pat_index >= XE_PAT_ENTRIES)
        return -XE_EINVAL;
    if (!size || !IS_ALIGNED(addr | size | bo_offset, (u64)XE_PAGE_SIZE) || addr >= XE_VM_SIZE ||
        size > XE_VM_SIZE - addr)
        return -XE_EINVAL;
    if (!bo != !!(flags & XE_VMA_NULL))
        return -XE_EINVAL;
    if (bo) {
        if (bo_offset >= bo->size || size > bo->size - bo_offset)
            return -XE_EINVAL;
        /* this card must see video memory through 64 KiB units or larger */
        if (xe_bo_is_vram(bo) && !IS_ALIGNED(addr | size | xe_bo_addr(xe, bo, bo_offset), (u64)SZ_64K))
            return -XE_EINVAL;
    } else if (bo_offset) {
        return -XE_EINVAL;
    }

    for (next = vm->vmas; next && next->start < addr; next = next->next)
        prev = next;
    if ((next && next->start < addr + size) || (prev && prev->end > addr))
        return -XE_EBUSY;

    vma = xe_os_alloc(xe->os, sizeof(*vma));
    if (!vma) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    vma->start = addr;
    vma->end = addr + size;
    vma->bo = bo;
    vma->bo_offset = bo_offset;
    vma->flags = flags;
    vma->pat_index = pat_index;

    ret = xe_pt_bind(xe, vm, vma);
    if (ret) {
        /* nothing can have used the half-written range: it is not a mapping yet, so no invalidation */
        xe_pt_unbind(xe, vm, vma->start, vma->end, &dead);
        xe_pt_destroy_list(xe, vm, dead);
        xe_os_free(xe->os, vma, sizeof(*vma));
        return ret;
    }

    vma->next = next;
    if (prev)
        prev->next = vma;
    else
        vm->vmas = vma;
    vm->nvmas++;
    vm->bind_gen++;
    if (bo) {
        xe_bo_get(bo);
        bo->vmas++;
    }

    /*
     * With scratch, the card may have cached "nothing here" for these addresses (bind_op_prepare). Linux leaves
     * that to the flush at the start of the next batch unless the context runs without one. Here the driver's own
     * mappings may be made under a running batch (the memory test does it), so the card is told now; a process's
     * mappings are for its next jobs and are left to that flush (XE_VMA_LAZY).
     */
    if ((vm->flags & XE_VM_FLAG_SCRATCH_PAGE) && !(flags & XE_VMA_LAZY)) {
        ret = vm_invalidate(xe, vm, vma->start, vma->end);
        if (ret)
            xe_err(xe, "the card did not confirm dropping what it cached of [%#llx, %#llx) after a new mapping "
                   "(error %d)", (unsigned long long)vma->start, (unsigned long long)vma->end, -ret);
        /* the mapping stands: at worst the card still sees nothing there until its next flush */
    }
    return 0;
}

/*
 * Accumulator for unmaps/splits performed in a single VM_BIND call (or standalone unbind), so the card is sent a
 * single GuC TLB invalidation covering the union of all modified ranges before any freed tables or buffers return.
 */
struct vm_inval_batch {
    struct xe_vma *gone, **gone_tail;
    struct xe_pt *dead;
    u64 inv_lo, inv_hi;
};

static void vm_batch_init(struct vm_inval_batch *b)
{
    b->gone = NULL;
    b->gone_tail = &b->gone;
    b->dead = NULL;
    b->inv_lo = ~0ull;
    b->inv_hi = 0;
}

/*
 * Takes every mapping that lies in [addr, end) out of the address space; none may reach across either end. Their
 * entries are emptied and queued onto `b` together with [inv_lo, inv_hi) if the caller names such a range
 * (page-table entries it replaced to make the cut). The caller must flush `b` (vm_flush_batch) before dropping
 * any buffers or signalling fences.
 */
static void vm_collect_range(struct xe_device *xe, struct xe_vm *vm, u64 addr, u64 end, u64 inv_lo, u64 inv_hi,
                             struct vm_inval_batch *b)
{
    struct xe_vma **slot, *vma;

    if (inv_lo < b->inv_lo)
        b->inv_lo = inv_lo;
    if (inv_hi > b->inv_hi)
        b->inv_hi = inv_hi;
    for (slot = &vm->vmas; *slot && (*slot)->start < addr; slot = &(*slot)->next)
        ;
    while ((vma = *slot) && vma->start < end) {
        xe_pt_unbind(xe, vm, vma->start, vma->end, &b->dead);
        if (vma->start < b->inv_lo)
            b->inv_lo = vma->start;
        if (vma->end > b->inv_hi)
            b->inv_hi = vma->end;
        *slot = vma->next;
        vma->next = NULL;
        vm->nvmas--;
        *b->gone_tail = vma;
        b->gone_tail = &vma->next;
    }
}

static int vm_flush_batch(struct xe_device *xe, struct xe_vm *vm, struct vm_inval_batch *b)
{
    struct xe_vma *vma;
    struct xe_pt *pt;
    int ret;

    if (!b->gone && !b->dead && b->inv_lo >= b->inv_hi)
        return 0;

    ret = vm_invalidate(xe, vm, b->inv_lo, b->inv_hi);
    if (ret) {
        /*
         * The card may still translate through what was just removed. Neither the tables nor the buffers may be
         * reused while that is so: they stay allocated until the address space itself goes.
         */
        xe_err(xe, "the card did not confirm dropping what it cached of [%#llx, %#llx) (error %d): its tables and "
               "memory stay allocated", (unsigned long long)b->inv_lo, (unsigned long long)b->inv_hi, -ret);
        while ((vma = b->gone)) {
            b->gone = vma->next;
            vma->next = vm->zombie_vmas;
            vm->zombie_vmas = vma;
            vm->leaked++;
        }
        while ((pt = b->dead)) {
            b->dead = pt->next;
            pt->next = vm->zombie_pts;
            vm->zombie_pts = pt;
            vm->leaked++;
        }
        vm_batch_init(b);
        return ret;
    }

    xe_pt_destroy_list(xe, vm, b->dead);
    while ((vma = b->gone)) {
        b->gone = vma->next;
        if (vma->bo) {
            vma->bo->vmas--;
            xe_bo_put(xe, vma->bo);
        }
        xe_os_free(xe->os, vma, sizeof(*vma));
    }
    vm_batch_init(b);
    return 0;
}

static int vm_unbind_batch(struct xe_device *xe, struct xe_vm *vm, u64 addr, u64 size, struct vm_inval_batch *b)
{
    const struct xe_vma *vma;

    if (!vm)
        return -XE_ENODEV;
    for (vma = vm->vmas; vma && vma->start < addr; vma = vma->next)
        ;
    if (!vma || vma->start != addr || vma->end - vma->start != size)
        return -XE_ENOENT;
    vm_collect_range(xe, vm, addr, addr + size, ~0ull, 0, b);
    return 0;
}

/* Removes the mapping that is exactly [addr, addr + size). */
int xe_vm_unbind(struct xe_device *xe, struct xe_vm *vm, u64 addr, u64 size)
{
    struct vm_inval_batch b;
    int ret;

    vm_batch_init(&b);
    ret = vm_unbind_batch(xe, vm, addr, size, &b);
    if (ret)
        return ret;
    return vm_flush_batch(xe, vm, &b);
}

/* The mapping that addr lies inside of, with part of it on either side, or NULL. */
static struct xe_vma *vm_vma_across(const struct xe_vm *vm, u64 addr)
{
    struct xe_vma *vma;

    for (vma = vm->vmas; vma && vma->start < addr; vma = vma->next)
        if (vma->end > addr)
            return vma;
    return NULL;
}

/*
 * Parts the mapping in two at addr, where its entries have been parted already (xe_pt_split): it keeps what is
 * below, `upper` becomes what is above. Both hold the buffer.
 */
static void vm_split_vma(struct xe_vm *vm, struct xe_vma *vma, u64 addr, struct xe_vma *upper)
{
    *upper = *vma;
    upper->start = addr;
    if (vma->bo) {
        upper->bo_offset = vma->bo_offset + (addr - vma->start);
        xe_bo_get(vma->bo);
        vma->bo->vmas++;
    }
    vma->end = addr;
    vma->next = upper;
    vm->nvmas++;
    vm->vma_splits++;
}

/*
 * Takes [addr, addr + range) out of the address space, whatever is there (Linux: the UNMAP and REMAP operations
 * drm_gpuvm makes of an unmap, and of a map over something). A mapping that reaches across an end of the range is
 * parted there and the part outside stays as it is, entry for entry. A range with nothing in it is not an error.
 *
 * XE_EINVAL: an end of the range lies inside a 64 KiB unit of a mapping of video memory. Nothing is changed when
 * the call fails for that or for want of memory. If the card does not confirm that it forgot the range, the range
 * is unmapped all the same and what was in it stays allocated (vm_remove_range).
 */
static int vm_unbind_range_batch(struct xe_device *xe, struct xe_vm *vm, u64 addr, u64 range, struct vm_inval_batch *b)
{
    const u64 end = addr + range;
    struct xe_vma *lo, *hi, *spare[2] = { NULL, NULL };
    u64 inv_lo = ~0ull, inv_hi = 0;
    int ret = 0;

    if (!vm)
        return -XE_ENODEV;
    lo = vm_vma_across(vm, addr);
    hi = vm_vma_across(vm, end);

    /* xe_pt_stage_bind's needs_64K, which Linux's rebind of the remainder runs into */
    if ((lo && lo->bo && xe_bo_is_vram(lo->bo) && !IS_ALIGNED(addr, (u64)SZ_64K)) ||
        (hi && hi->bo && xe_bo_is_vram(hi->bo) && !IS_ALIGNED(end, (u64)SZ_64K)))
        return -XE_EINVAL;
    if (lo)
        spare[0] = xe_os_alloc(xe->os, sizeof(*spare[0]));
    if (hi)
        spare[1] = xe_os_alloc(xe->os, sizeof(*spare[1]));
    if ((lo && !spare[0]) || (hi && !spare[1])) {
        xe->heap_fail++;
        ret = -XE_ENOMEM;
    }
    /* the tables first: a cut leaves what is mapped as it was, in smaller entries */
    if (!ret && lo)
        ret = xe_pt_split(xe, vm, lo, addr, &inv_lo, &inv_hi);
    if (!ret && hi)
        ret = xe_pt_split(xe, vm, hi, end, &inv_lo, &inv_hi);
    if (ret) {
        if (spare[0])
            xe_os_free(xe->os, spare[0], sizeof(*spare[0]));
        if (spare[1])
            xe_os_free(xe->os, spare[1], sizeof(*spare[1]));
        return ret;
    }
    /* then the mappings (when one mapping holds the whole range, its upper part is what the second cut parts) */
    if (lo)
        vm_split_vma(vm, lo, addr, spare[0]);
    if (hi)
        vm_split_vma(vm, vm_vma_across(vm, end), end, spare[1]);
    vm_collect_range(xe, vm, addr, end, inv_lo, inv_hi, b);
    return 0;
}

int xe_vm_unbind_range(struct xe_device *xe, struct xe_vm *vm, u64 addr, u64 range)
{
    struct vm_inval_batch b;
    int ret;

    vm_batch_init(&b);
    ret = vm_unbind_range_batch(xe, vm, addr, range, &b);
    if (ret)
        return ret;
    return vm_flush_batch(xe, vm, &b);
}

static int vm_unbind_bo_batch(struct xe_device *xe, struct xe_vm *vm, const struct xe_bo *bo, u32 *removed,
                              struct vm_inval_batch *b)
{
    const struct xe_vma *vma;
    u64 from = 0;
    int ret = 0;

    if (removed)
        *removed = 0;
    if (!vm)
        return -XE_ENODEV;
    for (;;) {
        u64 start, size;
        int err;

        /* (what ends at or before `from` has had its turn: the search moves on whatever a mapping looks like) */
        for (vma = vm->vmas; vma && (vma->bo != bo || vma->end <= from); vma = vma->next)
            ;
        if (!vma)
            return ret;
        start = vma->start;
        size = vma->end - vma->start;
        from = vma->end;
        err = vm_unbind_batch(xe, vm, start, size, b);
        if (err && !ret)
            ret = err;
        if (!err && removed)
            (*removed)++;
    }
}

/*
 * Removes every mapping of bo from the address space (Linux: DRM_XE_VM_BIND_OP_UNMAP_ALL). Returns the first error;
 * mappings after a failed one are still tried, so that as little as possible is left behind.
 */
int xe_vm_unbind_bo(struct xe_device *xe, struct xe_vm *vm, const struct xe_bo *bo, u32 *removed)
{
    struct vm_inval_batch b;
    int ret, flush;

    vm_batch_init(&b);
    ret = vm_unbind_bo_batch(xe, vm, bo, removed, &b);
    flush = vm_flush_batch(xe, vm, &b);
    return ret ? ret : flush;
}

static void vm_free_vmas(struct xe_device *xe, struct xe_vma *list)
{
    while (list) {
        struct xe_vma *next = list->next;

        if (list->bo) {
            list->bo->vmas--;
            xe_bo_put(xe, list->bo);
        }
        xe_os_free(xe->os, list, sizeof(*list));
        list = next;
    }
}

/*
 * Frees the address space: its tables, and its hold on every buffer still mapped. No context may be using it;
 * with none, no engine walks these tables, so nothing needs to be invalidated first.
 */
int xe_vm_destroy(struct xe_device *xe, struct xe_vm *vm)
{
    if (!vm)
        return 0;
    if (vm->queues) {
        xe_err(xe, "an address space was to be freed while %u context(s) still run in it", vm->queues);
        return -XE_EBUSY;
    }
    vm_free_vmas(xe, vm->vmas);
    vm_free_vmas(xe, vm->zombie_vmas);
    xe_pt_destroy_list(xe, vm, vm->zombie_pts);
    xe_pt_destroy_tree(xe, vm, vm->root);
    if (vm->scratch_pt)
        xe_pt_destroy(xe, vm, vm->scratch_pt);
    if (vm->tables)
        xe_err(xe, "an address space was freed with %u of its page tables unaccounted for", vm->tables);
    xe_os_free(xe->os, vm, sizeof(*vm));
    return 0;
}

/* What goes into a context's PDP0: the root table. */
u64 xe_vm_pdp4_descriptor(const struct xe_vm *vm)
{
    return xe_pde_encode_addr(vm->root->dpa, XE_PAT_INDEX_WB);
}

/* --- what a client asks for (xe_vm_create_ioctl, xe_vm_destroy_ioctl, xe_vm_bind_ioctl) ---------------------- */

#define ALL_DRM_XE_VM_CREATE_FLAGS  (DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE | DRM_XE_VM_CREATE_FLAG_LR_MODE | \
                                     DRM_XE_VM_CREATE_FLAG_FAULT_MODE)

int xe_vm_create_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_xe_vm_create *args = arg;
    struct xe_vm *vm;
    u32 id;
    int ret;

    if (args->extensions || args->reserved[0] || args->reserved[1])
        return -XE_EINVAL;
    /*
     * Wa_14016763929 (DG2-G10 and G12): every address space gets scratch, asked for or not. One of the workarounds
     * of level 8; below it a client still gets the faulting address space it asked for, as the levels were proven.
     */
    if (XE_WA(xe, 14016763929) && xe->level >= XE_LEVEL_STATE)
        args->flags |= DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE;
    if (args->flags & ~(u32)ALL_DRM_XE_VM_CREATE_FLAGS)
        return -XE_EINVAL;
    if ((args->flags & DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE) && (args->flags & DRM_XE_VM_CREATE_FLAG_FAULT_MODE))
        return -XE_EINVAL;
    if (!(args->flags & DRM_XE_VM_CREATE_FLAG_LR_MODE) && (args->flags & DRM_XE_VM_CREATE_FLAG_FAULT_MODE))
        return -XE_EINVAL;
    /* a DG2 cannot fault (no USM) */
    if (args->flags & DRM_XE_VM_CREATE_FLAG_FAULT_MODE)
        return -XE_EINVAL;
    /* long-running mode needs preempt fences and a rebind worker: not ported */
    if (args->flags & DRM_XE_VM_CREATE_FLAG_LR_MODE)
        return -XE_EOPNOTSUPP;

    ret = xe_vm_create(xe, (args->flags & DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE) ? XE_VM_FLAG_SCRATCH_PAGE : 0, &vm);
    if (ret)
        return ret;
    ret = xe_handle_alloc(xe, &xef->vms, vm, &id);
    if (ret) {
        xe_vm_destroy(xe, vm);
        return ret;
    }
    args->vm_id = id;
    return 0;
}

/*
 * Unlike Linux's, an address space here is not counted by reference: it cannot go while a context still runs in
 * it. The client destroys its exec queues first (Mesa does).
 */
int xe_vm_destroy_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    const struct drm_xe_vm_destroy *args = arg;
    struct xe_vm *vm;
    u32 h;

    if (args->pad || args->reserved[0] || args->reserved[1])
        return -XE_EINVAL;
    vm = xe_handle_lookup(&xef->vms, args->vm_id);
    if (!vm)
        return -XE_ENOENT;
    if (vm->queues)
        return -XE_EBUSY;
    xe_handle_remove(xe, &xef->vms, args->vm_id);
    /* a buffer that was private to it can be mapped nowhere any more */
    for (h = 1; h <= xef->bos.cap; h++) {
        struct xe_bo *bo = xe_handle_lookup(&xef->bos, h);

        if (bo && bo->private_vm == vm)
            bo->private_vm = (const struct xe_vm *)bo;      /* no address space has this address */
    }
    return xe_vm_destroy(xe, vm);
}

#define SUPPORTED_BIND_FLAGS    (DRM_XE_VM_BIND_FLAG_READONLY | DRM_XE_VM_BIND_FLAG_IMMEDIATE | \
                                 DRM_XE_VM_BIND_FLAG_NULL | DRM_XE_VM_BIND_FLAG_DUMPABLE)

/*
 * vm_bind_ioctl_check_args, for one operation, and the checks xe_vm_bind_ioctl makes against the buffer. For a
 * user pointer *bo_out is a buffer object made here around the process's pinned pages: the caller lets go of it
 * when the call is over, and the mapping, if one is made, keeps it.
 */
static int vm_bind_check_op(struct xe_device *xe, const struct xe_file *xef, const struct xe_vm *vm,
                            const struct drm_xe_vm_bind_op *op, struct xe_bo **bo_out)
{
    const bool is_null = op->flags & DRM_XE_VM_BIND_FLAG_NULL;
    struct xe_bo *bo = NULL;

    *bo_out = NULL;
    if (op->extensions || op->pad || op->pad2 || op->reserved[0] || op->reserved[1] || op->reserved[2])
        return -XE_EINVAL;
    if (op->pat_index >= XE_PAT_ENTRIES)
        return -XE_EINVAL;
    if (op->op > DRM_XE_VM_BIND_OP_PREFETCH || (op->flags & ~(u32)SUPPORTED_BIND_FLAGS) ||
        (op->obj && is_null) || (op->obj_offset && is_null) ||
        (op->op != DRM_XE_VM_BIND_OP_MAP && is_null) ||
        (!op->obj && op->op == DRM_XE_VM_BIND_OP_MAP && !is_null) ||
        (!op->obj && op->op == DRM_XE_VM_BIND_OP_UNMAP_ALL) ||
        (op->addr && op->op == DRM_XE_VM_BIND_OP_UNMAP_ALL) ||
        (op->range && op->op == DRM_XE_VM_BIND_OP_UNMAP_ALL) ||
        (op->obj && op->op == DRM_XE_VM_BIND_OP_MAP_USERPTR) ||
        /* the process reads and writes its own memory cached: the card must see it coherently */
        (!xe_pat_index_coherent(op->pat_index) && op->op == DRM_XE_VM_BIND_OP_MAP_USERPTR) ||
        (op->obj && op->op == DRM_XE_VM_BIND_OP_PREFETCH) ||
        (op->prefetch_mem_region_instance && op->op != DRM_XE_VM_BIND_OP_PREFETCH) ||
        op->prefetch_mem_region_instance > 1 ||
        (op->obj && op->op == DRM_XE_VM_BIND_OP_UNMAP))
        return -XE_EINVAL;
    if (!IS_ALIGNED(op->obj_offset | op->addr | op->range, (u64)XE_PAGE_SIZE) ||
        (!op->range && op->op != DRM_XE_VM_BIND_OP_UNMAP_ALL))
        return -XE_EINVAL;
    /* moving a buffer ahead of its use: buffers do not move here, and Mesa does not ask */
    if (op->op == DRM_XE_VM_BIND_OP_PREFETCH)
        return -XE_EOPNOTSUPP;
    if (op->range > XE_VM_SIZE || op->addr > XE_VM_SIZE - op->range)
        return -XE_EINVAL;

    if (op->op == DRM_XE_VM_BIND_OP_MAP_USERPTR)
        return xe_bo_create_userptr(xe, xef->task, op->userptr, op->range,
                                    op->flags & DRM_XE_VM_BIND_FLAG_READONLY, bo_out);
    if (!op->obj)
        return 0;
    bo = xe_handle_lookup(&xef->bos, op->obj);
    if (!bo)
        return -XE_ENOENT;
    if (op->op == DRM_XE_VM_BIND_OP_MAP) {
        if (op->range > bo->size || op->obj_offset > bo->size - op->range)
            return -XE_EINVAL;
        /* XE_BO_FLAG_INTERNAL_64K: this card reads video memory through 64 KiB units or larger */
        if (xe_bo_is_vram(bo) && !IS_ALIGNED(op->obj_offset | op->addr | op->range, (u64)SZ_64K))
            return -XE_EINVAL;
        /* a buffer the CPU maps cached must be mapped coherently on the GPU side */
        if (!xe_pat_index_coherent(op->pat_index) && !(bo->flags & XE_BO_FLAG_CPU_WC))
            return -XE_EINVAL;
        if (bo->private_vm && bo->private_vm != vm)
            return -XE_EINVAL;
    }
    *bo_out = bo;
    return 0;
}

/*
 * DRM_IOCTL_XE_VM_BIND. Every operation is carried out before the call returns, so a sync object the call is to
 * signal is signalled when it does, and a bind queue (exec_queue_id) has nothing to keep in order: it is checked
 * and otherwise ignored. A call without operations only hands out that finished fence, which is how Mesa waits
 * for a bind queue to be idle. Difference from Linux: when an operation of an array fails, the ranges the
 * operations before it mapped are emptied again, but what those operations removed or replaced stays removed.
 */
int xe_vm_bind_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    const struct drm_xe_vm_bind *args = arg;
    struct drm_xe_vm_bind_op *ops = NULL;
    const struct drm_xe_vm_bind_op *op;
    struct xe_sync_entry syncs_s[XE_SYNC_STACK_MAX];
    struct xe_sync_entry *syncs = NULL;
    struct xe_bo *bos_s[8];
    struct xe_bo **bos = NULL;
    struct xe_vm *vm;
    u32 i, done = 0;
    int ret;

    if (args->pad || args->pad2 || args->reserved[0] || args->reserved[1] || args->extensions)
        return -XE_EINVAL;
    if (args->num_binds > XE_FILE_MAX_BINDS)
        return -XE_E2BIG;
    if (args->exec_queue_id) {
        const struct xe_exec_queue *q = xe_handle_lookup(&xef->queues, args->exec_queue_id);

        if (!q)
            return -XE_ENOENT;
        if (!(q->flags & EXEC_QUEUE_FLAG_VM))
            return -XE_EINVAL;
    }
    vm = xe_handle_lookup(&xef->vms, args->vm_id);
    if (!vm)
        return -XE_EINVAL;

    if (args->num_binds > 1) {
        ops = xe_os_alloc(xe->os, (size_t)args->num_binds * sizeof(*ops));
        if (!ops) {
            xe->heap_fail++;
            return -XE_ENOMEM;
        }
        ret = xe_os_copy_from_user(xe->os, xef->task, args->vector_of_binds, ops,
                                   (size_t)args->num_binds * sizeof(*ops));
        if (ret)
            goto out;
        op = ops;
    } else {
        op = &args->bind;
    }
    if (args->num_binds) {
        if (args->num_binds <= ARRAY_SIZE(bos_s)) {
            bos = bos_s;
            memset(bos, 0, (size_t)args->num_binds * sizeof(*bos));
        } else {
            bos = xe_os_alloc(xe->os, (size_t)args->num_binds * sizeof(*bos));
            if (!bos) {
                xe->heap_fail++;
                ret = -XE_ENOMEM;
                goto out;
            }
        }
    }
    for (i = 0; i < args->num_binds; i++) {
        ret = vm_bind_check_op(xe, xef, vm, &op[i], &bos[i]);
        if (ret)
            goto out;
    }

    ret = xe_sync_parse_buf(xe, xef, args->syncs, args->num_syncs, syncs_s, ARRAY_SIZE(syncs_s), &syncs);
    if (ret)
        goto out;
    if (xe_sync_in_pending(xe, syncs, args->num_syncs)) {
        ret = -XE_EAGAIN;
        goto out;
    }

    {
        struct vm_inval_batch batch;

        vm_batch_init(&batch);
        for (i = 0; i < args->num_binds; i++, done++) {
            switch (op[i].op) {
            case DRM_XE_VM_BIND_OP_MAP:
            case DRM_XE_VM_BIND_OP_MAP_USERPTR:
                /* what the range held goes first, in part or whole: a MAP replaces */
                ret = vm_unbind_range_batch(xe, vm, op[i].addr, op[i].range, &batch);
                if (!ret)
                    ret = xe_vm_bind_pat(xe, vm, op[i].addr, bos[i],
                                         op[i].op == DRM_XE_VM_BIND_OP_MAP ? op[i].obj_offset : 0, op[i].range,
                                         ((op[i].flags & DRM_XE_VM_BIND_FLAG_READONLY) ? XE_VMA_READ_ONLY : 0) |
                                         ((op[i].flags & DRM_XE_VM_BIND_FLAG_NULL) ? XE_VMA_NULL : 0) | XE_VMA_LAZY,
                                         op[i].pat_index);
                break;
            case DRM_XE_VM_BIND_OP_UNMAP:
                ret = vm_unbind_range_batch(xe, vm, op[i].addr, op[i].range, &batch);
                break;
            default:    /* DRM_XE_VM_BIND_OP_UNMAP_ALL */
                ret = vm_unbind_bo_batch(xe, vm, bos[i], NULL, &batch);
                break;
            }
            if (ret)
                break;
        }
        if (ret) {
            /* empty again what this call mapped, and flush the combined invalidation once */
            while (done--)
                if (op[done].op == DRM_XE_VM_BIND_OP_MAP || op[done].op == DRM_XE_VM_BIND_OP_MAP_USERPTR)
                    vm_unbind_range_batch(xe, vm, op[done].addr, op[done].range, &batch);
            vm_flush_batch(xe, vm, &batch);
            goto out;
        }
        ret = vm_flush_batch(xe, vm, &batch);
        if (ret)
            goto out;
    }
    xe_sync_signal_out(xe, syncs, args->num_syncs, xe_fence_stub(xe));

out:
    xe_sync_free_buf(xe, syncs, args->num_syncs, syncs_s);
    if (bos) {
        /* a user pointer's pages are the mapping's now, if it was made; this call's hold on them ends */
        for (i = 0; i < args->num_binds; i++)
            if (bos[i] && (bos[i]->flags & XE_BO_FLAG_USERPTR))
                xe_bo_put(xe, bos[i]);
        if (bos != bos_s)
            xe_os_free(xe->os, bos, (size_t)args->num_binds * sizeof(*bos));
    }
    if (ops)
        xe_os_free(xe->os, ops, (size_t)args->num_binds * sizeof(*ops));
    return ret;
}
