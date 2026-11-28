// SPDX-License-Identifier: MIT
/*
 * Which stepping of the chip this is. A DG2 has no register that says (later hardware has GMD_ID); the PCI revision
 * is looked up in a table per subplatform. Workaround rules can name a range of steppings.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_step.c: dg2_g10_revid_step_tbl, dg2_g11_revid_step_tbl,
 * dg2_g12_revid_step_tbl, xe_step_pre_gmdid_get, xe_step_name. Copyright (c) 2022 Intel Corporation. The tables of
 * the other platforms, the base die steppings (PVC) and xe_step_gmdid_get are not ported: this driver identifies
 * DG2 cards only.
 */
#include "xe_core.h"

#define COMMON_STEP(x_) { .graphics = STEP_##x_, .media = STEP_##x_ }

static const struct xe_step_info dg2_g10_revid_step_tbl[] = {
    [0x0] = COMMON_STEP(A0),
    [0x1] = COMMON_STEP(A1),
    [0x4] = COMMON_STEP(B0),
    [0x8] = COMMON_STEP(C0),
};

static const struct xe_step_info dg2_g11_revid_step_tbl[] = {
    [0x0] = COMMON_STEP(A0),
    [0x4] = COMMON_STEP(B0),
    [0x5] = COMMON_STEP(B1),
};

static const struct xe_step_info dg2_g12_revid_step_tbl[] = {
    [0x0] = COMMON_STEP(A0),
    [0x1] = COMMON_STEP(A1),
};

/* Fills xe->info.step_graphics and step_media from xe->revid and the subplatform. */
void xe_step_pre_gmdid_get(struct xe_device *xe)
{
    const struct xe_step_info *revids = NULL;
    struct xe_step_info step = { 0 };
    u16 revid = xe->revid;
    size_t size = 0;

    if (xe->subplatform == XE_DG2_G10) {
        revids = dg2_g10_revid_step_tbl;
        size = ARRAY_SIZE(dg2_g10_revid_step_tbl);
    } else if (xe->subplatform == XE_DG2_G11) {
        revids = dg2_g11_revid_step_tbl;
        size = ARRAY_SIZE(dg2_g11_revid_step_tbl);
    } else if (xe->subplatform == XE_DG2_G12) {
        revids = dg2_g12_revid_step_tbl;
        size = ARRAY_SIZE(dg2_g12_revid_step_tbl);
    }

    /* Not using the stepping scheme for the platform yet. */
    if (!revids)
        goto out;

    if (revid < size && revids[revid].graphics != STEP_NONE) {
        step = revids[revid];
    } else {
        xe_info(xe, "PCI revision %#04x is not in the stepping table", revid);

        /*
         * A gap in the table: the next revision that is listed is used. A workaround that is known to apply up to
         * some stepping then still applies to the unknown one before it.
         */
        while (revid < size && revids[revid].graphics == STEP_NONE)
            revid++;

        if (revid < size) {
            xe_info(xe, "using the steppings of revision %#04x", revid);
            step = revids[revid];
        } else {
            xe_info(xe, "a revision newer than the table: treated as a future stepping");
            step.graphics = STEP_FUTURE;
        }
    }

out:
    xe->info.step_graphics = step.graphics;
    xe->info.step_media = step.media;
}

#define STEP_NAME_CASE(name)    \
    case STEP_##name:           \
        return #name;

const char *xe_step_name(u8 step)
{
    switch (step) {
    STEP_NAME_LIST(STEP_NAME_CASE);
    case STEP_FUTURE:
        return "future";
    default:
        return "**";
    }
}
