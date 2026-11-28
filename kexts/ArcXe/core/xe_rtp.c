// SPDX-License-Identifier: MIT
/*
 * Register table processing: Linux's tables of "on this hardware, set these bits of that register" are lists of
 * entries, each with rules (which platform, stepping, engine) and actions. This walks a table and, for every entry
 * whose rules match the card, adds its actions to a save/restore list (xe_reg_sr.c).
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_rtp.c: has_samedia, rule_matches, rtp_add_sr_entry,
 * rtp_process_one_sr, rtp_get_context, xe_rtp_process_ctx_enable_active_tracking, rtp_mark_active,
 * xe_rtp_process_to_sr, xe_rtp_process, xe_rtp_match_even_instance, xe_rtp_match_first_render_or_compute,
 * xe_rtp_match_first_gslice_fused_off. Copyright (c) 2022 Intel Corporation. The tables are written with Intel's
 * own macros (vendor/linux: xe_rtp.h, xe_rtp_types.h).
 *
 * Differences from Linux: the set of active entries is one word, not a bitmap of any length (the tables here hold
 * what a DG2 can match and are short); there is one GT, which is never the stand-alone media GT of later hardware.
 */
#include "xe_core.h"
#include "xe_rtp.h"

static bool has_samedia(const struct xe_device *xe)
{
    return xe->info.media_verx100 >= 1300;
}

/* There is one GT, the primary one. */
static bool xe_gt_is_media_type(const struct xe_gt *gt)
{
    (void)gt;
    return false;
}

static bool rule_matches(const struct xe_device *xe, struct xe_gt *gt, struct xe_hw_engine *hwe,
                         const struct xe_rtp_rule *rules, unsigned int n_rules)
{
    const struct xe_rtp_rule *r;
    unsigned int i, rcount = 0;
    bool match;

    for (r = rules, i = 0; i < n_rules; r = &rules[++i]) {
        switch (r->match_type) {
        case XE_RTP_MATCH_OR:
            /*
             * This is only reached if a complete set of rules passed or none were evaluated. For both cases,
             * shortcut the other rules and return the proper value.
             */
            goto done;
        case XE_RTP_MATCH_PLATFORM:
            match = xe->info.platform == r->platform;
            break;
        case XE_RTP_MATCH_SUBPLATFORM:
            match = xe->info.platform == r->platform && xe->info.subplatform == r->subplatform;
            break;
        case XE_RTP_MATCH_GRAPHICS_VERSION:
            match = xe->info.graphics_verx100 == r->ver_start && (!has_samedia(xe) || !xe_gt_is_media_type(gt));
            break;
        case XE_RTP_MATCH_GRAPHICS_VERSION_RANGE:
            match = xe->info.graphics_verx100 >= r->ver_start && xe->info.graphics_verx100 <= r->ver_end &&
                    (!has_samedia(xe) || !xe_gt_is_media_type(gt));
            break;
        case XE_RTP_MATCH_GRAPHICS_VERSION_ANY_GT:
            match = xe->info.graphics_verx100 == r->ver_start;
            break;
        case XE_RTP_MATCH_GRAPHICS_STEP:
            match = xe->info.step_graphics >= r->step_start && xe->info.step_graphics < r->step_end &&
                    (!has_samedia(xe) || !xe_gt_is_media_type(gt));
            break;
        case XE_RTP_MATCH_MEDIA_VERSION:
            match = xe->info.media_verx100 == r->ver_start && (!has_samedia(xe) || xe_gt_is_media_type(gt));
            break;
        case XE_RTP_MATCH_MEDIA_VERSION_RANGE:
            match = xe->info.media_verx100 >= r->ver_start && xe->info.media_verx100 <= r->ver_end &&
                    (!has_samedia(xe) || xe_gt_is_media_type(gt));
            break;
        case XE_RTP_MATCH_MEDIA_STEP:
            match = xe->info.step_media >= r->step_start && xe->info.step_media < r->step_end &&
                    (!has_samedia(xe) || xe_gt_is_media_type(gt));
            break;
        case XE_RTP_MATCH_MEDIA_VERSION_ANY_GT:
            match = xe->info.media_verx100 == r->ver_start;
            break;
        case XE_RTP_MATCH_INTEGRATED:
            match = !xe->info.is_dgfx;
            break;
        case XE_RTP_MATCH_DISCRETE:
            match = xe->info.is_dgfx;
            break;
        case XE_RTP_MATCH_ENGINE_CLASS:
            if (!hwe)
                return false;
            match = hwe->class == r->engine_class;
            break;
        case XE_RTP_MATCH_NOT_ENGINE_CLASS:
            if (!hwe)
                return false;
            match = hwe->class != r->engine_class;
            break;
        case XE_RTP_MATCH_FUNC:
            match = r->match_func(gt, hwe);
            break;
        default:
            match = false;
        }

        if (!match) {
            /* Advance rules until we find XE_RTP_MATCH_OR to check if there's another set of conditions to check */
            while (++i < n_rules && rules[i].match_type != XE_RTP_MATCH_OR)
                ;

            if (i >= n_rules)
                return false;

            rcount = 0;
        } else {
            rcount++;
        }
    }

done:
    if (!rcount)
        return false;

    return true;
}

static void rtp_add_sr_entry(const struct xe_rtp_action *action, struct xe_device *xe, u32 mmio_base,
                             struct xe_reg_sr *sr)
{
    struct xe_reg_sr_entry sr_entry = {
        .reg = action->reg,
        .clr_bits = action->clr_bits,
        .set_bits = action->set_bits,
        .read_mask = action->read_mask,
    };

    sr_entry.reg.addr += mmio_base;
    xe_reg_sr_add(xe, sr, &sr_entry);
}

static bool rtp_process_one_sr(const struct xe_rtp_entry_sr *entry, struct xe_device *xe, struct xe_gt *gt,
                               struct xe_hw_engine *hwe, struct xe_reg_sr *sr)
{
    const struct xe_rtp_action *action;
    u32 mmio_base;
    unsigned int i;

    if (!rule_matches(xe, gt, hwe, entry->rules, entry->n_rules))
        return false;

    for (i = 0, action = &entry->actions[0]; i < entry->n_actions; action++, i++) {
        if ((entry->flags & XE_RTP_ENTRY_FLAG_FOREACH_ENGINE) || (action->flags & XE_RTP_ACTION_FLAG_ENGINE_BASE))
            mmio_base = hwe->mmio_base;
        else
            mmio_base = 0;

        rtp_add_sr_entry(action, xe, mmio_base, sr);
    }

    return true;
}

static void rtp_get_context(struct xe_rtp_process_ctx *ctx, struct xe_hw_engine **hwe, struct xe_gt **gt,
                            struct xe_device **xe)
{
    switch (ctx->type) {
    case XE_RTP_PROCESS_TYPE_GT:
        *hwe = NULL;
        *gt = ctx->gt;
        *xe = gt_to_xe(*gt);
        break;
    case XE_RTP_PROCESS_TYPE_ENGINE:
        *hwe = ctx->hwe;
        *gt = hwe_to_gt(*hwe);
        *xe = gt_to_xe(*gt);
        break;
    }
}

/*
 * xe_rtp_process_ctx_enable_active_tracking: sets where the entries whose rules match are noted, a bit each. Bits
 * are never cleared.
 */
void xe_rtp_process_ctx_enable_active_tracking(struct xe_rtp_process_ctx *ctx, unsigned long *active_entries,
                                               size_t n_entries)
{
    ctx->active_entries = active_entries;
    ctx->n_entries = n_entries;
}

static void rtp_mark_active(struct xe_rtp_process_ctx *ctx, unsigned int idx)
{
    if (!ctx->active_entries)
        return;

    if (idx >= ctx->n_entries || idx >= 8 * sizeof(*ctx->active_entries))
        return;

    *ctx->active_entries |= 1ul << idx;
}

/*
 * xe_rtp_process_to_sr: walks the table (it ends with an entry without a name) and adds the actions of every entry
 * whose rules match to sr. An entry's registers are counted from an engine's base when the entry or the action says
 * so.
 */
void xe_rtp_process_to_sr(struct xe_rtp_process_ctx *ctx, const struct xe_rtp_entry_sr *entries, struct xe_reg_sr *sr)
{
    const struct xe_rtp_entry_sr *entry;
    struct xe_hw_engine *hwe = NULL;
    struct xe_gt *gt = NULL;
    struct xe_device *xe = NULL;

    rtp_get_context(ctx, &hwe, &gt, &xe);

    for (entry = entries; entry && entry->name; entry++) {
        bool match = false;

        if (entry->flags & XE_RTP_ENTRY_FLAG_FOREACH_ENGINE) {
            struct xe_hw_engine *each_hwe;
            unsigned int id;

            for_each_hw_engine(each_hwe, xe, id)
                match |= rtp_process_one_sr(entry, xe, gt, each_hwe, sr);
        } else {
            match = rtp_process_one_sr(entry, xe, gt, hwe, sr);
        }

        if (match)
            rtp_mark_active(ctx, (unsigned int)(entry - entries));
    }
}

/*
 * xe_rtp_process: walks a table of entries that have rules and no action (it ends with an entry without rules);
 * what it leaves behind is which of them are active.
 */
void xe_rtp_process(struct xe_rtp_process_ctx *ctx, const struct xe_rtp_entry *entries)
{
    const struct xe_rtp_entry *entry;
    struct xe_hw_engine *hwe;
    struct xe_gt *gt;
    struct xe_device *xe;

    rtp_get_context(ctx, &hwe, &gt, &xe);

    for (entry = entries; entry && entry->rules; entry++) {
        if (!rule_matches(xe, gt, hwe, entry->rules, entry->n_rules))
            continue;

        rtp_mark_active(ctx, (unsigned int)(entry - entries));
    }
}

bool xe_rtp_match_even_instance(const struct xe_gt *gt, const struct xe_hw_engine *hwe)
{
    (void)gt;
    return hwe->instance % 2 == 0;
}

bool xe_rtp_match_first_render_or_compute(const struct xe_gt *gt, const struct xe_hw_engine *hwe)
{
    const u64 render_compute_mask = gt->engine_mask & (XE_HW_ENGINE_CCS_MASK | XE_HW_ENGINE_RCS_MASK);

    return render_compute_mask && hwe->id == (enum xe_hw_engine_id)__builtin_ctzll(render_compute_mask);
}

bool xe_rtp_match_first_gslice_fused_off(const struct xe_gt *gt, const struct xe_hw_engine *hwe)
{
    const unsigned int dss_per_gslice = 4;
    unsigned int dss;

    (void)hwe;
    if (!gt->g_dss_mask)
        return false;

    dss = (unsigned int)__builtin_ctz(gt->g_dss_mask);

    return dss >= dss_per_gslice;
}
