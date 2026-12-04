// SPDX-License-Identifier: MIT
/*
 * The second GuC load: the one a GuC that schedules contexts is started with.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_uc.c: xe_uc_init_post_hwconfig (xe_uc_sanitize_reset,
 * xe_guc_init_post_hwconfig) and the first step of xe_uc_init_hw (xe_guc_upload). Copyright (c) 2022 Intel
 * Corporation. The steps of xe_uc_init_hw after it are stages of their own here (xe_gt.c). No HuC is loaded here: on a DG2 that is
 * the card's GSC's to do, asked much later (xe_huc.c); there is no GSC firmware to load. The GuC's context ID manager (xe_guc_submit_init, which Linux calls from xe_guc_init) is
 * set up here, where contexts first become possible; its doorbell manager and its power-conservation state, which
 * xe_guc_init_post_hwconfig also sets up, are not ported yet.
 */
#include "xe_core.h"

int xe_uc_load_for_submission(struct xe_device *xe)
{
    int ret;

    ret = xe_guc_submit_init(xe);
    if (ret)
        return ret;
    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return ret;

    /* xe_uc_sanitize_reset: the GuC that answered the hwconfig request goes away */
    xe_os_checkpoint(xe->os, "guc: reset before the second load");
    xe_guc_sanitize(xe);
    ret = xe_guc_reset(xe);
    if (ret)
        goto out;

    xe_guc_init_params_post_hwconfig(xe);

    xe_os_checkpoint(xe->os, "guc: full ADS, upload, wait for the firmware");
    ret = xe_guc_upload(xe);
    if (ret)
        goto out;
    xe_info(xe, "GuC reloaded for submission: workaround flags %#x, feature flags %#x, ADS %u bytes "
            "(register lists %u, golden contexts %u)", xe->guc.params[GUC_CTL_WA], xe->guc.params[GUC_CTL_FEATURE],
            xe->guc.ads_layout.total, xe->guc.ads_layout.regset_size, xe->guc.ads_layout.golden_lrc_size);
out:
    xe_force_wake_put(xe, XE_FW_GT);
    return ret;
}
