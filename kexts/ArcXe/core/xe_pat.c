// SPDX-License-Identifier: MIT
/*
 * PAT: the table a page-table entry's PAT bits index to choose how the GPU caches what the entry maps. The driver
 * programs it; entries are then written with the index that means what they need.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_pat.c for DG2 (xe_pat_init_early's XE_DG2 branch): xelp_pat_table
 * programmed through program_pat_mcr. Copyright (c) 2023 Intel Corporation.
 */
#include "xe_core.h"

#define _PAT_INDEX(index)       _PICK_EVEN_2RANGES(index, 8, 0x4800, 0x4804, 0x4848, 0x484c)

#define XELP_MEM_TYPE_MASK      REG_GENMASK(1, 0)
#define XELP_PAT_WB             REG_FIELD_PREP(XELP_MEM_TYPE_MASK, 3)
#define XELP_PAT_WT             REG_FIELD_PREP(XELP_MEM_TYPE_MASK, 2)
#define XELP_PAT_WC             REG_FIELD_PREP(XELP_MEM_TYPE_MASK, 1)
#define XELP_PAT_UC             REG_FIELD_PREP(XELP_MEM_TYPE_MASK, 0)

/* Index 0 (XE_PAT_INDEX_WB) is what this driver's page tables use; 3 is uncached, 2 write-through. */
static const u32 xelp_pat_table[] = {
    [0] = XELP_PAT_WB,
    [1] = XELP_PAT_WC,
    [2] = XELP_PAT_WT,
    [3] = XELP_PAT_UC,
};

void xe_pat_init(struct xe_device *xe)
{
    unsigned int i;

    /* These registers are replicated; a multicast write sets every copy. */
    for (i = 0; i < ARRAY_SIZE(xelp_pat_table); i++) {
        const struct xe_reg_mcr reg_mcr = XE_REG_MCR(_PAT_INDEX(i));

        xe_gt_mcr_multicast_write(xe, reg_mcr, xelp_pat_table[i]);
    }
}
