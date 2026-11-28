// SPDX-License-Identifier: MIT
/*
 * WOPCM: the write-once protected memory the GuC runs from, and its two lock-once registers. Ported from Linux
 * v6.12 drivers/gpu/drm/xe/xe_wopcm.c, Copyright (c) 2022 Intel Corporation.
 */
#include "xe_core.h"

/* Linux uses a fixed 4 MiB on discrete cards. */
#define DGFX_WOPCM_SIZE             SZ_4M
#define MAX_WOPCM_SIZE              SZ_8M
/* 16 KiB of WOPCM is reserved above the HuC firmware. */
#define WOPCM_RESERVED_SIZE         SZ_16K
/* 16 KiB reserved at the start of the GuC's part, 8 KiB of that for its stack. */
#define GUC_WOPCM_RESERVED          SZ_16K
#define GUC_WOPCM_STACK_RESERVED    SZ_8K
#define GUC_WOPCM_OFFSET_ALIGNMENT  (1u << GUC_WOPCM_OFFSET_SHIFT)
/* 36 KiB reserved at the end of WOPCM for the hardware's context. */
#define WOPCM_HW_CTX_RESERVED       (SZ_32K + SZ_4K)

u32 xe_wopcm_size(const struct xe_device *xe)
{
    (void)xe;
    return DGFX_WOPCM_SIZE;
}

static int check_layout(u32 wopcm_size, u32 guc_base, u32 guc_size, u32 guc_fw_size, u32 huc_fw_size,
                        const char **why)
{
    u32 size = wopcm_size - WOPCM_HW_CTX_RESERVED;

    if (guc_base >= size || guc_size > size - guc_base) {
        *why = "GuC region does not fit in WOPCM";
        return -XE_E2BIG;
    }
    size = guc_fw_size + GUC_WOPCM_RESERVED + GUC_WOPCM_STACK_RESERVED;
    if (guc_size < size) {
        *why = "GuC region is too small for the GuC firmware";
        return -XE_E2BIG;
    }
    size = huc_fw_size + WOPCM_RESERVED_SIZE;
    if (guc_base < size) {
        *why = "no room below the GuC region for the HuC firmware";
        return -XE_E2BIG;
    }
    *why = "ok";
    return 0;
}

/* Partitions a WOPCM of wopcm_size for a GuC image of guc_fw_size bytes (header + code). Pure. */
int xe_wopcm_layout(u32 wopcm_size, u32 guc_fw_size, u32 huc_fw_size, u32 *guc_base, u32 *guc_size, const char **why)
{
    u32 base, size;

    if (!guc_fw_size || guc_fw_size >= wopcm_size || huc_fw_size >= wopcm_size) {
        *why = "firmware does not fit in WOPCM at all";
        return -XE_E2BIG;
    }
    base = ALIGN(huc_fw_size + WOPCM_RESERVED_SIZE, GUC_WOPCM_OFFSET_ALIGNMENT);
    if (base > wopcm_size - WOPCM_HW_CTX_RESERVED)
        base = wopcm_size - WOPCM_HW_CTX_RESERVED;
    size = (wopcm_size - WOPCM_HW_CTX_RESERVED - base) & GUC_WOPCM_SIZE_MASK;

    *guc_base = base;
    *guc_size = size;
    return check_layout(wopcm_size, base, size, guc_fw_size, huc_fw_size, why);
}

/* GT force wake must be held. */
int xe_wopcm_init(struct xe_device *xe)
{
    struct xe_wopcm *w = &xe->guc.wopcm;
    const u32 guc_fw_size = xe_uc_fw_upload_size(&xe->guc.fw);
    const u32 reg_base = xe_mmio_read32(xe, DMA_GUC_WOPCM_OFFSET);
    const u32 reg_size = xe_mmio_read32(xe, GUC_WOPCM_SIZE);
    const char *why = "ok";
    u32 mask;
    int ret;

    w->size = xe_wopcm_size(xe);
    w->locked_by_firmware = (reg_size & GUC_WOPCM_SIZE_LOCKED) && (reg_base & GUC_WOPCM_OFFSET_VALID);

    if (w->locked_by_firmware) {
        /*
         * Both registers lock on their first write and stay locked until the card is reset, so this is the state
         * after the BIOS programmed them or after an earlier load. The values are taken as they are and checked
         * against the largest WOPCM there is.
         */
        w->guc_base = reg_base & GUC_WOPCM_OFFSET_MASK;
        w->guc_size = reg_size & GUC_WOPCM_SIZE_MASK;
        w->size = MAX_WOPCM_SIZE;
        ret = check_layout(w->size, w->guc_base, w->guc_size, guc_fw_size, 0, &why);
        if (ret)
            xe_err(xe, "WOPCM is already locked at [%uK, +%uK) and that does not fit this firmware: %s",
                   w->guc_base / SZ_1K, w->guc_size / SZ_1K, why);
        else
            xe_info(xe, "WOPCM already locked: GuC at [%uK, +%uK)", w->guc_base / SZ_1K, w->guc_size / SZ_1K);
        return ret;
    }

    ret = xe_wopcm_layout(w->size, guc_fw_size, 0, &w->guc_base, &w->guc_size, &why);
    if (ret) {
        xe_err(xe, "WOPCM cannot be partitioned for a %u byte GuC image: %s", guc_fw_size, why);
        return ret;
    }

    mask = GUC_WOPCM_SIZE_MASK | GUC_WOPCM_SIZE_LOCKED;
    ret = xe_mmio_write32_and_verify(xe, GUC_WOPCM_SIZE, w->guc_size, mask, w->guc_size | GUC_WOPCM_SIZE_LOCKED);
    if (!ret) {
        mask = GUC_WOPCM_OFFSET_MASK | GUC_WOPCM_OFFSET_VALID;
        ret = xe_mmio_write32_and_verify(xe, DMA_GUC_WOPCM_OFFSET, w->guc_base, mask,
                                         w->guc_base | GUC_WOPCM_OFFSET_VALID);
    }
    if (ret) {
        xe_err(xe, "WOPCM registers did not take: DMA_GUC_WOPCM_OFFSET = %#x, GUC_WOPCM_SIZE = %#x",
               xe_mmio_read32(xe, DMA_GUC_WOPCM_OFFSET), xe_mmio_read32(xe, GUC_WOPCM_SIZE));
        return ret;
    }
    xe_info(xe, "WOPCM %uK: GuC at [%uK, +%uK)", w->size / SZ_1K, w->guc_base / SZ_1K, w->guc_size / SZ_1K);
    return 0;
}
