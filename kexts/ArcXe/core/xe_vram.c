// SPDX-License-Identifier: MIT
/*
 * Video memory layout. Ported from Linux v6.12 drivers/gpu/drm/xe/xe_vram.c (tile_vram_size, get_flat_ccs_offset,
 * xe_vram_probe) and xe_ttm_stolen_mgr.c (detect_bar2_dgfx), Copyright (c) 2021-2024 Intel Corporation.
 *
 * Read only. BAR 2 is used at the size the firmware gave it; resizing it is OpenCore's job (ResizeGpuBars), not
 * something to do under a running macOS.
 */
#include "xe_core.h"

int xe_vram_probe(struct xe_device *xe)
{
    struct xe_vram *v = &xe->vram;
    u64 ccs_offset;
    int ret;

    v->io_start = xe_os_bar_start(xe->os, LMEM_BAR);
    v->io_size = xe_os_bar_len(xe->os, LMEM_BAR);
    if (!v->io_start || !v->io_size) {
        xe_err(xe, "BAR 2 (video memory) is not assigned; turn on Above 4G Decoding in the BIOS");
        return -XE_ENXIO;
    }

    xe_os_checkpoint(xe->os, "vram: wake the GT, read TILE_ADDR_RANGE and FLAT_CCS_BASE");
    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return ret;

    /*
     * Both registers are replicated per memory slice. On DG2 reads of this range (0x4000-0x4AFF) go to instance 1
     * by the hardware's default steering, which the driver never changes, so a plain read is right (Linux
     * dg2_implicit_steering_table).
     */
    v->tile_addr_range = xe_os_read32(xe->os, XEHP_TILE_ADDR_RANGE(0).__reg.addr);
    v->flat_ccs_base = xe_os_read32(xe->os, XEHP_FLAT_CCS_BASE_ADDR.__reg.addr);

    ret = xe_force_wake_put(xe, XE_FW_GT);
    if (ret)
        return ret;

    v->actual_size = (u64)FIELD_GET(GENMASK(14, 8), v->tile_addr_range) * SZ_1G;
    v->tile_offset = (u64)FIELD_GET(GENMASK(7, 1), v->tile_addr_range) * SZ_1G;

    /* Usable memory ends where the card's own flat CCS (compression metadata) area starts. */
    ccs_offset = (u64)REG_FIELD_GET(XEHP_FLAT_CCS_PTR, v->flat_ccs_base) * SZ_64K;

    if (!v->actual_size || ccs_offset <= v->tile_offset || ccs_offset - v->tile_offset > v->actual_size) {
        xe_err(xe, "video memory layout does not make sense: TILE_ADDR_RANGE %#x, FLAT_CCS_BASE %#x",
               v->tile_addr_range, v->flat_ccs_base);
        return -XE_EIO;
    }
    v->usable_size = ccs_offset - v->tile_offset;
    v->cpu_visible = v->usable_size < v->io_size ? v->usable_size : v->io_size;

    /* Stolen memory (the firmware's own, at the end of video memory): everything from DSMBASE up. */
    xe_os_checkpoint(xe->os, "vram: read DSMBASE");
    v->dsm_base = xe_mmio_read64_2x32(xe, DSMBASE) & BDSM_MASK;
    v->stolen_base = 0;
    v->stolen_size = 0;
    if (v->dsm_base >= v->tile_offset && v->dsm_base - v->tile_offset < v->actual_size) {
        v->stolen_base = v->dsm_base - v->tile_offset;
        v->stolen_size = ALIGN_DOWN(v->actual_size - v->stolen_base, (u64)SZ_1M);
    }

    xe_info(xe, "video memory: %llu MiB on the card, %llu MiB usable, %llu MiB reachable through BAR 2 (%llu MiB)%s",
            (unsigned long long)(v->actual_size >> 20), (unsigned long long)(v->usable_size >> 20),
            (unsigned long long)(v->cpu_visible >> 20), (unsigned long long)(v->io_size >> 20),
            v->cpu_visible < v->usable_size ? " - small BAR" : "");
    return 0;
}
