// SPDX-License-Identifier: MIT
/*
 * What the card's fuses say about its shape: which dual-subslices (DSS, the blocks of execution units) exist.
 * Register steering and the list of compute engines both depend on it.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_gt_topology.c: load_dss_mask, get_num_dss_regs,
 * xe_gt_topology_init, xe_dss_mask_group_ffs, xe_gt_topology_has_dss_in_quadrant. Copyright (c) 2022 Intel
 * Corporation. A DG2 has one 32-bit register for each of the two masks. The EU and L3 bank masks Linux also loads
 * are only reported to user space there, and are not read here.
 */
#include "xe_core.h"

#define XE_DSS_FUSE_BITS    32      /* get_num_dss_regs: one register each on graphics 12.50 to 12.59 */

void xe_gt_topology_init(struct xe_device *xe)
{
    xe->gt.g_dss_mask = xe_mmio_read32(xe, XELP_GT_GEOMETRY_DSS_ENABLE);
    xe->gt.c_dss_mask = xe_mmio_read32(xe, XEHP_GT_COMPUTE_DSS_ENABLE);
}

/* Index of the first DSS at or after bit `from`, XE_DSS_FUSE_BITS when there is none. */
static unsigned int dss_mask_ffs_from(u32 mask, unsigned int from)
{
    if (from >= XE_DSS_FUSE_BITS)
        return XE_DSS_FUSE_BITS;
    mask &= ~0u << from;
    return mask ? (unsigned int)__builtin_ctz(mask) : XE_DSS_FUSE_BITS;
}

/*
 * Each of the up to four compute engines belongs to a quarter of the DSS space; with no DSS in its quarter an
 * engine does not exist.
 */
bool xe_gt_topology_has_dss_in_quadrant(const struct xe_device *xe, int quad)
{
    const u32 all_dss = xe->gt.g_dss_mask | xe->gt.c_dss_mask;
    const unsigned int dss_per_quad = XE_DSS_FUSE_BITS / 4;
    const unsigned int quad_first = dss_mask_ffs_from(all_dss, (unsigned int)quad * dss_per_quad);

    return quad_first < ((unsigned int)quad + 1) * dss_per_quad;
}
