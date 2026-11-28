// SPDX-License-Identifier: MIT
/*
 * What the firmware (GOP) left on the display, read and never written: which pipes run, the mode, the primary
 * plane and where its pixels are. The framebuffer kext checks the boot console against this, and the GTT ranges
 * found here are kept out of the allocator so the picture survives.
 *
 * Register offsets are those of Linux v6.12 drivers/gpu/drm/i915 (i915_reg.h, display/skl_universal_plane_regs.h,
 * display/intel_cursor_regs.h); the lookup of the plane's memory through its GTT entry follows
 * display/intel_plane_initial.c (initial_plane_phys_lmem). Copyright (c) Intel Corporation, MIT.
 */
#include "xe_core.h"

#define PIPE_STEP               0x1000
#define TRANS_HTOTAL(p)         (0x60000 + (p) * PIPE_STEP)
#define TRANS_VTOTAL(p)         (0x6000c + (p) * PIPE_STEP)
#define PIPESRC(p)              (0x6001c + (p) * PIPE_STEP)
#define TRANS_DDI_FUNC_CTL(p)   (0x60400 + (p) * PIPE_STEP)
#define TRANSCONF(p)            (0x70008 + (p) * PIPE_STEP)
#define   TRANSCONF_ENABLE      (1u << 31)
#define CURCNTR(p)              (0x70080 + (p) * PIPE_STEP)
#define   CUR_MODE_MASK         0x3fu
#define CURBASE(p)              (0x70084 + (p) * PIPE_STEP)
#define PLANE_CTL_1(p)          (0x70180 + (p) * PIPE_STEP)
#define   PLANE_CTL_ENABLE      (1u << 31)
#define   PLANE_CTL_FORMAT(c)   (((c) >> 24) & 0xf)
#define   PLANE_CTL_FORMAT_XRGB_8888 4
#define   PLANE_CTL_TILED(c)    (((c) >> 10) & 0x7)
#define PLANE_STRIDE_1(p)       (0x70188 + (p) * PIPE_STEP)
#define   PLANE_STRIDE_MASK     0xfffu
#define PLANE_SIZE_1(p)         (0x70190 + (p) * PIPE_STEP)
#define PLANE_SURF_1(p)         (0x7019c + (p) * PIPE_STEP)
#define   PLANE_SURF_ADDR_MASK  0xfffff000u

#define CURSOR_MAX_BYTES        (256u * 256u * 4u)
#define SZ_64M_FALLBACK         0x04000000ull

void xe_display_readout(struct xe_device *xe)
{
    unsigned int p;

    for (p = 0; p < XE_MAX_PIPES; p++) {
        static const char *const pipe_cp[XE_MAX_PIPES] = {
            "display: pipe A registers", "display: pipe B registers",
            "display: pipe C registers", "display: pipe D registers",
        };
        struct xe_pipe_state *s = &xe->pipe[p];
        u32 v;

        xe_os_checkpoint(xe->os, pipe_cp[p]);
        s->transconf = xe_os_read32(xe->os, TRANSCONF(p));
        /* A pipe whose power well is off reads as all ones or all zeroes; neither is a running pipe. */
        s->enabled = s->transconf != ~0u && (s->transconf & TRANSCONF_ENABLE);
        if (!s->enabled)
            continue;

        s->ddi_func_ctl = xe_os_read32(xe->os, TRANS_DDI_FUNC_CTL(p));
        v = xe_os_read32(xe->os, TRANS_HTOTAL(p));
        s->hactive = (v & 0xffff) + 1;
        s->htotal = (v >> 16) + 1;
        v = xe_os_read32(xe->os, TRANS_VTOTAL(p));
        s->vactive = (v & 0xffff) + 1;
        s->vtotal = (v >> 16) + 1;
        v = xe_os_read32(xe->os, PIPESRC(p));
        s->src_w = (v >> 16) + 1;
        s->src_h = (v & 0xffff) + 1;

        s->cursor_ctl = xe_os_read32(xe->os, CURCNTR(p));
        s->cursor_base = xe_os_read32(xe->os, CURBASE(p));
        if (s->cursor_ctl & CUR_MODE_MASK)
            xe_ggtt_reserve(xe, s->cursor_base & PLANE_SURF_ADDR_MASK, CURSOR_MAX_BYTES);

        s->plane_ctl = xe_os_read32(xe->os, PLANE_CTL_1(p));
        s->plane_enabled = (s->plane_ctl & PLANE_CTL_ENABLE) != 0;
        if (!s->plane_enabled)
            continue;

        s->plane_linear = PLANE_CTL_TILED(s->plane_ctl) == 0;
        s->plane_xrgb8888 = PLANE_CTL_FORMAT(s->plane_ctl) == PLANE_CTL_FORMAT_XRGB_8888;
        s->plane_stride_reg = xe_os_read32(xe->os, PLANE_STRIDE_1(p));
        s->plane_size_reg = xe_os_read32(xe->os, PLANE_SIZE_1(p));
        s->plane_surf = xe_os_read32(xe->os, PLANE_SURF_1(p)) & PLANE_SURF_ADDR_MASK;
        s->plane_w = (s->plane_size_reg & 0xffff) + 1;
        s->plane_h = (s->plane_size_reg >> 16) + 1;
        /* A linear plane's stride is counted in 64-byte units. */
        s->stride_bytes = (s->plane_stride_reg & PLANE_STRIDE_MASK) * 64;

        if (s->plane_linear && s->stride_bytes)
            xe_ggtt_reserve(xe, s->plane_surf, (u64)s->stride_bytes * s->plane_h);
        else
            /* Tiled or unknown: the size is not known, so a generous range is kept. */
            xe_ggtt_reserve(xe, s->plane_surf, (u64)SZ_64M_FALLBACK);

        if ((u64)s->plane_surf < xe->ggtt.size) {
            xe_os_checkpoint(xe->os, "display: read the plane's global GTT entry");
            s->pte = xe_ggtt_read_pte(xe, s->plane_surf);
            s->pte_present = (s->pte & XE_PAGE_PRESENT) != 0;
            s->pte_lmem = (s->pte & XE_GGTT_PTE_DM) != 0;
        }
        if (s->pte_present && s->pte_lmem) {
            const u64 dpa = s->pte & XE_GGTT_PTE_ADDR_MASK;
            const u64 bytes = (u64)s->stride_bytes * s->plane_h;

            if (dpa >= xe->vram.tile_offset) {
                s->lmem_offset = dpa - xe->vram.tile_offset;
                if (bytes && s->lmem_offset < xe->vram.io_size && bytes <= xe->vram.io_size - s->lmem_offset)
                    s->phys = xe->vram.io_start + s->lmem_offset;
            }
        }

        xe_info(xe, "pipe %c: %ux%u (total %ux%u), plane %ux%u stride %u %s%s at GTT %#x -> %s %#llx%s",
                'A' + p, s->hactive, s->vactive, s->htotal, s->vtotal, s->plane_w, s->plane_h, s->stride_bytes,
                s->plane_linear ? "linear" : "TILED", s->plane_xrgb8888 ? " XRGB8888" : " (not XRGB8888)",
                s->plane_surf, s->pte_lmem ? "video memory" : "system memory",
                (unsigned long long)(s->pte & XE_GGTT_PTE_ADDR_MASK),
                s->phys ? "" : " (not reachable through BAR 2)");
    }
}

/* The pipe the firmware is showing its picture on: the first running one with a primary plane. */
const struct xe_pipe_state *xe_display_boot_pipe(const struct xe_device *xe, unsigned int *index)
{
    unsigned int p;

    for (p = 0; p < XE_MAX_PIPES; p++) {
        if (xe->pipe[p].enabled && xe->pipe[p].plane_enabled) {
            if (index)
                *index = p;
            return &xe->pipe[p];
        }
    }
    return NULL;
}
