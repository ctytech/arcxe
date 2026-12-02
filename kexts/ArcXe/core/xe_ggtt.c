// SPDX-License-Identifier: MIT
/*
 * The global GTT: one page table, in the upper half of BAR 0, that maps a 4 GiB address space the display engine
 * and the GuC use. Ported from Linux v6.12 drivers/gpu/drm/xe/xe_ggtt.c (probe_gsm_size, xe_ggtt_init_early,
 * xelp_ggtt_pte_encode_bo, xe_ggtt_set_pte) and xe_gt_tlb_invalidation.c (the register path of
 * xe_gt_tlb_invalidation_ggtt), Copyright (c) 2021-2023 Intel Corporation.
 *
 * Differences from Linux, all because the firmware's picture must stay on screen until this driver has a display
 * of its own:
 *   - nothing is cleared: Linux fills every free entry with a scratch page, this driver writes only the entries of
 *     its own allocations;
 *   - the ranges the firmware's planes scan out from are reserved before the first allocation (xe_ggtt_reserve);
 *   - allocation is a simple top-down bump, enough for the handful of long-lived buffers the GuC needs.
 */
#include <string.h>

#include "xe_core.h"

#define SNB_GMCH_CTRL           0x50
#define BDW_GMCH_GGMS_SHIFT     6
#define BDW_GMCH_GGMS_MASK      0x3

#define GSM_OFFSET              SZ_8M

int xe_ggtt_init_early(struct xe_device *xe)
{
    struct xe_ggtt *g = &xe->ggtt;
    const u16 gmch_ctl = xe_os_pci_read16(xe->os, SNB_GMCH_CTRL);
    const u16 ggms = (gmch_ctl >> BDW_GMCH_GGMS_SHIFT) & BDW_GMCH_GGMS_MASK;

    g->gsm_size = ggms ? SZ_1M << ggms : 0;
    if (!g->gsm_size) {
        xe_err(xe, "the card reports no global GTT (GMCH control %#x)", gmch_ctl);
        return -XE_ENOMEM;
    }
    if (xe_os_bar_len(xe->os, GTTMMADR_BAR) < (u64)GSM_OFFSET + g->gsm_size) {
        xe_err(xe, "BAR 0 is %llu bytes, too small for %u bytes of GTT entries at 8 MiB",
               (unsigned long long)xe_os_bar_len(xe->os, GTTMMADR_BAR), g->gsm_size);
        return -XE_ENXIO;
    }

    g->size = (u64)(g->gsm_size / 8) * XE_PAGE_SIZE;
    /* GuC addresses above GUC_GGTT_TOP do not go through the GTT, so nothing is ever placed there. */
    if (g->size > GUC_GGTT_TOP)
        g->size = GUC_GGTT_TOP;
    g->floor = xe_wopcm_size(xe);
    g->next_top = g->size;
    g->nreserved = 0;
    g->writes = 0;
    return 0;
}

u64 xe_ggtt_read_pte(struct xe_device *xe, u64 addr)
{
    return xe_os_read64(xe->os, GSM_OFFSET + (u32)(addr >> XE_PAGE_SHIFT) * 8);
}

static void ggtt_set_pte(struct xe_device *xe, u64 addr, u64 pte)
{
    xe_os_write64(xe->os, GSM_OFFSET + (u32)(addr >> XE_PAGE_SHIFT) * 8, pte);
    xe->ggtt.writes++;
}

/* An entry as it was read before a sleep (xe_pm.c), written back as it was. */
void xe_ggtt_write_pte(struct xe_device *xe, u64 addr, u64 pte)
{
    ggtt_set_pte(xe, addr, pte);
}

int xe_ggtt_reserve(struct xe_device *xe, u64 start, u64 size)
{
    struct xe_ggtt *g = &xe->ggtt;

    if (!size)
        return 0;
    if (g->nreserved == XE_GGTT_MAX_RESERVED)
        return -XE_ENOSPC;
    g->reserved[g->nreserved].start = ALIGN_DOWN(start, (u64)XE_PAGE_SIZE);
    g->reserved[g->nreserved].end = ALIGN(start + size, (u64)XE_PAGE_SIZE);
    g->nreserved++;
    return 0;
}

/* Lowest start of a reserved range that overlaps [start, end), or U64_MAX. */
static u64 ggtt_reserved_below(const struct xe_ggtt *g, u64 start, u64 end)
{
    u64 lowest = U64_MAX;
    unsigned int i;

    for (i = 0; i < g->nreserved; i++)
        if (g->reserved[i].start < end && start < g->reserved[i].end && g->reserved[i].start < lowest)
            lowest = g->reserved[i].start;
    return lowest;
}

void xe_ggtt_invalidate(struct xe_device *xe)
{
    /*
     * Once the GuC schedules contexts its TLB of GTT lookups is flushed by a request over its message channel, as
     * Linux does (xe_gt_tlb_invalidation_ggtt). If that fails the register is still there.
     */
    if (xe_guc_ct_enabled(xe) && xe->guc.submission_enabled && !xe_gt_tlb_invalidation_guc(xe))
        return;
    /* Before that, through this register. */
    if (xe_force_wake_get(xe, XE_FW_GT))
        return;
    xe_mmio_write32(xe, GUC_TLB_INV_CR, GUC_TLB_INV_CR_INVALIDATE);
    xe_force_wake_put(xe, XE_FW_GT);
}

/*
 * Maps host pages at the highest free address. Addresses are 64 KiB aligned: DG2 wants that for anything backed by
 * video memory, and keeping one rule for every mapping costs nothing here.
 */
int xe_ggtt_insert_dma(struct xe_device *xe, const struct xe_dma *dma, u32 *ggtt_addr)
{
    struct xe_ggtt *g = &xe->ggtt;
    const u64 size = ALIGN((u64)dma->npages * XE_PAGE_SIZE, (u64)SZ_64K);
    u64 top = ALIGN_DOWN(g->next_top, (u64)SZ_64K);
    u64 start, pte = 0;
    u32 i;

    if (!dma->npages)
        return -XE_EINVAL;
    for (i = 0; i < dma->npages; i++) {
        if (dma->pages[i] & ~XE_GGTT_PTE_ADDR_MASK) {
            xe_err(xe, "page %u of a GPU buffer is at %#llx, outside what a GTT entry can hold", i,
                   (unsigned long long)dma->pages[i]);
            return -XE_EINVAL;
        }
    }

    for (;;) {
        u64 blocker;

        if (top < g->floor + size)
            return -XE_ENOSPC;
        start = top - size;
        blocker = ggtt_reserved_below(g, start, top);
        if (blocker == U64_MAX)
            break;
        top = ALIGN_DOWN(blocker, (u64)SZ_64K);
    }

    for (i = 0; i < dma->npages; i++) {
        pte = dma->pages[i] | XE_PAGE_PRESENT;      /* system memory: XE_GGTT_PTE_DM stays clear */
        ggtt_set_pte(xe, start + (u64)i * XE_PAGE_SIZE, pte);
    }
    /* Reading the last entry back posts the writes and shows whether the table took them. */
    if (xe_ggtt_read_pte(xe, start + (u64)(dma->npages - 1) * XE_PAGE_SIZE) != pte) {
        xe_err(xe, "global GTT entries at %#llx did not hold what was written", (unsigned long long)start);
        for (i = 0; i < dma->npages; i++)
            ggtt_set_pte(xe, start + (u64)i * XE_PAGE_SIZE, 0);
        return -XE_EIO;
    }
    xe_ggtt_invalidate(xe);

    g->next_top = start;
    *ggtt_addr = (u32)start;
    return 0;
}

/*
 * A range of addresses with nothing behind it yet, for somebody who will point it at different memory over time
 * (the display's framebuffer). Taken from the top like every mapping, and like them never given back.
 */
int xe_ggtt_alloc_range(struct xe_device *xe, u32 size, u32 *ggtt_addr)
{
    struct xe_ggtt *g = &xe->ggtt;
    const u64 bytes = ALIGN((u64)size, (u64)SZ_64K);
    u64 top = ALIGN_DOWN(g->next_top, (u64)SZ_64K), start;

    if (!bytes)
        return -XE_EINVAL;
    for (;;) {
        u64 blocker;

        if (top < g->floor + bytes)
            return -XE_ENOSPC;
        start = top - bytes;
        blocker = ggtt_reserved_below(g, start, top);
        if (blocker == U64_MAX)
            break;
        top = ALIGN_DOWN(blocker, (u64)SZ_64K);
    }
    g->next_top = start;
    *ggtt_addr = (u32)start;
    return 0;
}

/* Points `size` bytes of addresses from ggtt_addr on at video memory: what the display engine scans out from. */
int xe_ggtt_map_vram(struct xe_device *xe, u32 ggtt_addr, u64 vram_offset, u64 size)
{
    const u32 npages = (u32)(size >> XE_PAGE_SHIFT);
    u64 pte = 0;
    u32 i;

    if (!npages || (size & (XE_PAGE_SIZE - 1)) || (vram_offset & (XE_PAGE_SIZE - 1)) ||
        vram_offset + size > xe->vram.usable_size)
        return -XE_EINVAL;
    for (i = 0; i < npages; i++) {
        pte = (xe->vram.tile_offset + vram_offset + (u64)i * XE_PAGE_SIZE) | XE_GGTT_PTE_DM | XE_PAGE_PRESENT;
        ggtt_set_pte(xe, (u64)ggtt_addr + (u64)i * XE_PAGE_SIZE, pte);
    }
    if (xe_ggtt_read_pte(xe, (u64)ggtt_addr + (u64)(npages - 1) * XE_PAGE_SIZE) != pte) {
        xe_err(xe, "global GTT entries at %#x did not hold what was written", ggtt_addr);
        xe_ggtt_unmap_range(xe, ggtt_addr, npages);
        return -XE_EIO;
    }
    xe_ggtt_invalidate(xe);
    return 0;
}

void xe_ggtt_unmap_range(struct xe_device *xe, u32 ggtt_addr, u32 npages)
{
    xe_ggtt_remove(xe, ggtt_addr, npages);
}

void xe_ggtt_remove(struct xe_device *xe, u32 ggtt_addr, u32 npages)
{
    u32 i;

    for (i = 0; i < npages; i++)
        ggtt_set_pte(xe, (u64)ggtt_addr + (u64)i * XE_PAGE_SIZE, 0);
    xe_ggtt_invalidate(xe);
}

/* Host pages for the card, mapped at a GTT address of their own. */
int xe_ggtt_buf_alloc(struct xe_device *xe, size_t size, struct xe_dma *dma, u32 *ggtt)
{
    int ret = xe_os_dma_alloc(xe->os, ALIGN(size, (size_t)XE_PAGE_SIZE), dma);

    if (ret) {
        memset(dma, 0, sizeof(*dma));
        return ret;
    }
    ret = xe_ggtt_insert_dma(xe, dma, ggtt);
    if (ret) {
        xe_os_dma_free(xe->os, dma);
        memset(dma, 0, sizeof(*dma));
    }
    return ret;
}

void xe_ggtt_buf_free(struct xe_device *xe, struct xe_dma *dma, u32 *ggtt)
{
    if (!dma->cpu)
        return;
    xe_ggtt_remove(xe, *ggtt, dma->npages);
    xe_os_dma_free(xe->os, dma);
    memset(dma, 0, sizeof(*dma));
    *ggtt = 0;
}
