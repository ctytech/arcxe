// SPDX-License-Identifier: MIT
/*
 * Who has which part of video memory.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_ttm_vram_mgr.c (__xe_ttm_vram_mgr_init, xe_ttm_vram_mgr_new,
 * xe_ttm_vram_mgr_del) and the placement rules of xe_bo.c (add_vram): a buffer the CPU must reach is placed where
 * BAR 2 reaches, everything else is placed from the top down so that the reachable part is the last to fill up.
 * Copyright (c) 2021-2022 Intel Corporation.
 *
 * Differences from Linux: its manager is a buddy allocator (drm_buddy) that may hand a buffer out in several
 * pieces; this one keeps a sorted list of free ranges and every allocation is one piece, which is what lets a
 * buffer be mapped with the largest page-table entries its size allows. Buffers the CPU must reach are also placed
 * from the top of the reachable part down, away from the bottom of video memory where the firmware keeps what the
 * display is showing. That range, and stolen memory if it lies inside the usable part, are never handed out
 * (Linux takes the firmware's framebuffer over as a pinned buffer at its address, intel_alloc_initial_plane_obj).
 */
#include <string.h>

#include "xe_core.h"
#include "arcxe_bridge.h"

#define MGR_FIRST_EXTENTS   32
#define MGR_MIN_ALIGN       ((u64)SZ_4K)

static u64 visible_part(const struct xe_vram_mgr *m, u64 start, u64 size)
{
    if (start >= m->visible_size)
        return 0;
    return start + size <= m->visible_size ? size : m->visible_size - start;
}

/* Room for `extra` more free ranges than there are now. Nothing is changed when the memory is not to be had. */
static int mgr_room(struct xe_device *xe, struct xe_vram_mgr *m, u32 extra)
{
    struct xe_vram_extent *bigger;
    u32 cap = m->cap ? m->cap : MGR_FIRST_EXTENTS;

    if (m->nfree + extra <= m->cap)
        return 0;
    while (cap < m->nfree + extra)
        cap *= 2;
    bigger = xe_os_alloc(xe->os, (size_t)cap * sizeof(*bigger));
    if (!bigger) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    if (m->nfree)
        memcpy(bigger, m->free, (size_t)m->nfree * sizeof(*bigger));
    if (m->free)
        xe_os_free(xe->os, m->free, (size_t)m->cap * sizeof(*bigger));
    m->free = bigger;
    m->cap = cap;
    return 0;
}

static void mgr_remove(struct xe_vram_mgr *m, u32 i)
{
    memmove(&m->free[i], &m->free[i + 1], (size_t)(m->nfree - i - 1) * sizeof(m->free[0]));
    m->nfree--;
}

static void mgr_insert(struct xe_vram_mgr *m, u32 i, u64 start, u64 size)
{
    memmove(&m->free[i + 1], &m->free[i], (size_t)(m->nfree - i) * sizeof(m->free[0]));
    m->free[i].start = start;
    m->free[i].size = size;
    m->nfree++;
}

/* Takes [start, start + size), which lies inside free range i, out of it. The caller made room for one more. */
static void mgr_carve(struct xe_vram_mgr *m, u32 i, u64 start, u64 size)
{
    const u64 e_start = m->free[i].start, e_end = e_start + m->free[i].size;
    const u64 end = start + size;

    if (start == e_start && end == e_end) {
        mgr_remove(m, i);
    } else if (start == e_start) {
        m->free[i].start = end;
        m->free[i].size = e_end - end;
    } else if (end == e_end) {
        m->free[i].size = start - e_start;
    } else {
        m->free[i].size = start - e_start;
        mgr_insert(m, i + 1, end, e_end - end);
    }
    m->avail -= size;
    m->visible_avail -= visible_part(m, start, size);
}

/* Keeps [start, end) from ever being handed out, as far as it is free. Used while the manager is being set up. */
static int mgr_reserve(struct xe_device *xe, struct xe_vram_mgr *m, u64 start, u64 end)
{
    u32 i;
    int ret;

    if (end > m->size)
        end = m->size;
    if (start >= end)
        return 0;
    if (m->nresv == XE_VRAM_MAX_RESERVED)
        return -XE_ENOSPC;
    m->resv[m->nresv].start = start;
    m->resv[m->nresv].size = end - start;
    m->nresv++;
    ret = mgr_room(xe, m, 1);
    if (ret)
        return ret;
    for (i = 0; i < m->nfree; i++) {
        const u64 e_start = m->free[i].start, e_end = e_start + m->free[i].size;
        const u64 s = start > e_start ? start : e_start, e = end < e_end ? end : e_end;

        if (s >= e)
            continue;
        mgr_carve(m, i, s, e - s);
        m->reserved += e - s;
        /* a range has at most one piece of [start, end) in it, and what follows it has moved by at most one */
        ret = mgr_room(xe, m, 1);
        if (ret)
            return ret;
        i = (u32)-1;
    }
    return 0;
}

/* Where the range kept for a firmware's plane ends: the plane, rounded up, and 16 MiB more. */
u64 xe_ttm_vram_mgr_boot_fb_end(const struct xe_pipe_state *p)
{
    return p->lmem_offset + arcxe_display_boot_fb_keep((u64)p->stride_bytes * p->plane_h);
}

/* Is [start, start + size) free, all of it, in one piece? */
static bool mgr_all_free(const struct xe_vram_mgr *m, u64 start, u64 size)
{
    u32 i;

    for (i = 0; i < m->nfree; i++)
        if (start >= m->free[i].start && size <= m->free[i].size && start - m->free[i].start <= m->free[i].size - size)
            return true;
    return false;
}

int xe_ttm_vram_mgr_init(struct xe_device *xe)
{
    struct xe_vram_mgr *m = &xe->vram_mgr;
    const struct xe_vram *v = &xe->vram;
    unsigned int i;
    int ret;

    if (m->ready)
        return 0;
    if (xe->reached < XE_STAGE_DISPLAY) {
        /* which part the firmware's display uses is not known yet */
        return -XE_ENODEV;
    }
    memset(m, 0, sizeof(*m));
    m->size = ALIGN_DOWN(v->usable_size, (u64)SZ_64K);
    m->visible_size = ALIGN_DOWN(v->cpu_visible < m->size ? v->cpu_visible : m->size, (u64)SZ_64K);
    if (!m->size || !m->visible_size)
        return -XE_ENODEV;

    ret = mgr_room(xe, m, 1);
    if (ret)
        return ret;
    mgr_insert(m, 0, 0, m->size);
    m->avail = m->size;
    m->visible_avail = m->visible_size;

    for (i = 0; i < XE_MAX_PIPES && !ret; i++) {
        const struct xe_pipe_state *p = &xe->pipe[i];

        if (!p->enabled || !p->plane_enabled || !p->pte_present || !p->pte_lmem)
            continue;
        /* the plane, and a generous margin for whatever the firmware keeps next to it (cursor, a second buffer) */
        ret = mgr_reserve(xe, m, ALIGN_DOWN(p->lmem_offset, (u64)SZ_2M), xe_ttm_vram_mgr_boot_fb_end(p));
    }
    if (!ret && v->stolen_base && v->stolen_base < m->size)
        ret = mgr_reserve(xe, m, ALIGN_DOWN(v->stolen_base, (u64)SZ_64K), m->size);
    /*
     * The second head's place (xe_options): somebody outside was told, before the card was touched, that a second
     * monitor's screen will be there. Kept only if it is whole pages the CPU reaches and nothing else has any of
     * it (the firmware's display, stolen memory); if not, there is no such place and the log says why.
     */
    if (!ret && xe->opt.display_place_bytes) {
        const u64 at = xe->opt.display_place_offset, bytes = xe->opt.display_place_bytes;

        if ((at & (SZ_2M - 1)) || (bytes & (SZ_2M - 1)) || at >= m->visible_size || bytes > m->visible_size - at ||
            !mgr_all_free(m, at, bytes)) {
            xe_err(xe, "video memory manager: the %llu MiB at %#llx asked for as the second head's place are not "
                   "free memory the CPU reaches: not kept", (unsigned long long)(bytes >> 20), (unsigned long long)at);
        } else {
            ret = mgr_reserve(xe, m, at, at + bytes);
            if (!ret) {
                m->place_start = at;
                m->place_size = bytes;
            }
        }
    }
    /*
     * The GSC's (xe_huc.c). What its registers name as its memory already (a restart of the machine in which the
     * card kept its power, or another driver before this one): it may still be writing there, so nobody else gets
     * it. And, when the HuC is wanted, the place this driver gives it: the last 8 MiB the CPU reaches.
     */
    if (!ret) {
        u64 base = 0, bytes = 0, place = 0;

        if (xe_huc_wanted(xe) && m->visible_size >= 4ull * XE_HUC_PLACE_BYTES) {
            place = ALIGN_DOWN(m->visible_size, (u64)SZ_2M) - XE_HUC_PLACE_BYTES;
            if (mgr_all_free(m, place, XE_HUC_PLACE_BYTES)) {
                ret = mgr_reserve(xe, m, place, place + XE_HUC_PLACE_BYTES);
                if (!ret) {
                    xe->huc.place = place;
                    xe->huc.have_place = true;
                }
            } else {
                xe_err(xe, "video memory manager: the 8 MiB at %#llx for the GSC and the HuC are not free: no HuC",
                       (unsigned long long)place);
            }
        }
        xe_heci_ext_op_mem_read(xe, &base, &bytes);
        if (!ret && bytes && base >= v->tile_offset) {
            const u64 at = ALIGN_DOWN(base - v->tile_offset, (u64)SZ_64K);
            const u64 end = ALIGN(base - v->tile_offset + bytes, (u64)SZ_64K);

            if (xe->huc.have_place && at >= place && end <= place + XE_HUC_PLACE_BYTES) {
                /* its own place of an earlier bring-up */
            } else if (end <= m->size && mgr_all_free(m, at, end - at)) {
                ret = mgr_reserve(xe, m, at, end);
                xe_info(xe, "video memory manager: %llu KiB at %#llx are named to the card's GSC as its memory: "
                        "kept out of use", (unsigned long long)((end - at) >> 10), (unsigned long long)at);
            } else {
                xe_err(xe, "video memory manager: the card's GSC was told %llu KiB at %#llx are its memory, and "
                       "they are not free memory of the card's", (unsigned long long)(bytes >> 10),
                       (unsigned long long)base);
            }
        }
    }
    if (ret) {
        xe_ttm_vram_mgr_fini(xe);
        return ret;
    }
    m->ready = true;
    xe_info(xe, "video memory manager: %llu MiB free, %llu MiB of it where the CPU can reach; %llu MiB kept for the "
            "firmware's display%s", (unsigned long long)(m->avail >> 20),
            (unsigned long long)(m->visible_avail >> 20), (unsigned long long)(m->reserved >> 20),
            v->stolen_base && v->stolen_base < m->size ? " and stolen memory" : "");
    return 0;
}

void xe_ttm_vram_mgr_fini(struct xe_device *xe)
{
    struct xe_vram_mgr *m = &xe->vram_mgr;

    if (m->ready && m->live)
        xe_err(xe, "%u allocation(s) of video memory were never freed", m->live);
    if (m->free)
        xe_os_free(xe->os, m->free, (size_t)m->cap * sizeof(m->free[0]));
    memset(m, 0, sizeof(*m));
    xe->huc.have_place = false;
}

/*
 * One piece of video memory: size bytes (whole 4 KiB pages) at a multiple of align (a power of two). The highest
 * place that fits is taken. It is given back whole, with the offset and size it was handed out with: the manager
 * keeps no record of what is allocated, only of what is free and of what is reserved.
 */
int xe_ttm_vram_mgr_alloc(struct xe_device *xe, u64 size, u64 align, u32 flags, u64 *offset)
{
    struct xe_vram_mgr *m = &xe->vram_mgr;
    const u64 limit = (flags & XE_VRAM_ALLOC_VISIBLE) ? m->visible_size : m->size;
    u32 i;
    int ret;

    if (!m->ready)
        return -XE_ENODEV;
    if (!size || !IS_ALIGNED(size, MGR_MIN_ALIGN) || align < MGR_MIN_ALIGN || (align & (align - 1)))
        return -XE_EINVAL;
    /* one more range if this one is cut out of the middle of another, and one for the day it is freed */
    ret = mgr_room(xe, m, m->live + 2);
    if (ret)
        return ret;

    for (i = m->nfree; i-- > 0; ) {
        const u64 e_start = m->free[i].start;
        u64 top = e_start + m->free[i].size, at;

        if (e_start >= limit)
            continue;
        if (top > limit)
            top = limit;
        if (top - e_start < size)
            continue;
        at = ALIGN_DOWN(top - size, align);
        if (at < e_start)
            continue;
        mgr_carve(m, i, at, size);
        m->live++;
        *offset = at;
        return 0;
    }
    return -XE_ENOSPC;
}

/*
 * How much of the part the CPU reaches is kept from clients' buffers that could lie in system memory as well
 * (xe_file.c, gem_create_ioctl): half of it on a card whose BAR does not reach all of its video memory, nothing
 * on one whose BAR does.
 */
u64 xe_ttm_vram_mgr_visible_reserve(const struct xe_device *xe)
{
    const struct xe_vram_mgr *m = &xe->vram_mgr;

    if (!m->ready || m->visible_size >= m->size)
        return 0;
    return m->visible_size / 2;
}

void xe_ttm_vram_mgr_free(struct xe_device *xe, u64 offset, u64 size)
{
    struct xe_vram_mgr *m = &xe->vram_mgr;
    bool with_prev, with_next, bad;
    u32 i;

    if (!m->ready || !size)
        return;
    bad = !m->live || offset + size > m->size || offset + size < offset;
    for (i = 0; i < m->nresv && !bad; i++)
        bad = offset < m->resv[i].start + m->resv[i].size && m->resv[i].start < offset + size;
    for (i = 0; i < m->nfree && m->free[i].start <= offset; i++)
        ;
    /* i: the first free range that starts above offset */
    if (bad || (i > 0 && m->free[i - 1].start + m->free[i - 1].size > offset) ||
        (i < m->nfree && offset + size > m->free[i].start)) {
        xe_err(xe, "video memory [%#llx, +%#llx) was freed twice or never allocated", (unsigned long long)offset,
               (unsigned long long)size);
        return;
    }
    with_prev = i > 0 && m->free[i - 1].start + m->free[i - 1].size == offset;
    with_next = i < m->nfree && offset + size == m->free[i].start;
    if (with_prev && with_next) {
        m->free[i - 1].size += size + m->free[i].size;
        mgr_remove(m, i);
    } else if (with_prev) {
        m->free[i - 1].size += size;
    } else if (with_next) {
        m->free[i].start = offset;
        m->free[i].size += size;
    } else {
        /* room for this was made when the range was allocated */
        if (m->nfree >= m->cap) {
            xe_err(xe, "no room to record video memory [%#llx, +%#llx) as free: it stays out of use",
                   (unsigned long long)offset, (unsigned long long)size);
            m->live--;
            return;
        }
        mgr_insert(m, i, offset, size);
    }
    m->live--;
    m->avail += size;
    m->visible_avail += visible_part(m, offset, size);
}

/* Is the list of free ranges what it must always be? For tests and for a paranoid moment in the bring-up. */
bool xe_ttm_vram_mgr_check(const struct xe_device *xe)
{
    const struct xe_vram_mgr *m = &xe->vram_mgr;
    u64 avail = 0, visible = 0, last_end = 0;
    u32 i;

    if (!m->ready)
        return false;
    if (m->nfree > m->cap)
        return false;
    for (i = 0; i < m->nfree; i++) {
        const u64 start = m->free[i].start, size = m->free[i].size;

        if (!size || start + size > m->size || start + size < start)
            return false;
        if (i && start <= last_end)             /* sorted, and never touching: touching ranges are one range */
            return false;
        last_end = start + size;
        avail += size;
        visible += visible_part(m, start, size);
    }
    return avail == m->avail && visible == m->visible_avail;
}
