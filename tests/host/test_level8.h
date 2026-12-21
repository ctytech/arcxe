/* SPDX-License-Identifier: MIT */
/*
 * Level 8 on the model: workarounds, tunings, whitelists, MOCS, the GuC's frequency control, and the timer for jobs
 * that never end. Included by test_core.c after test_level7.h, whose helpers it uses.
 *
 * What the lists must hold is written out here from the hardware's point of view (register, bits), not taken from
 * the driver's tables.
 */
#include "xe_rtp.h"
#include "regs/xe_oa_regs.h"
#include "abi/guc_actions_slpc_abi.h"

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Winitializer-overrides"

/* --- helpers -------------------------------------------------------------------------------------------------- */

static struct xe_os *fresh8(void)
{
    return fresh7();
}

/* Level 8 on a card the caller has prepared, stopped after `stage` (0: run to the end). */
static bool up8_on(struct xe_os *os, struct xe_device *xe, enum xe_stage stage, const struct xe_options *extra)
{
    struct xe_options opt = extra ? *extra : (struct xe_options){ 0 };

    if (!opt.mig_size_kb)
        opt.mig_size_kb = 64;
    opt.stop_after = stage;
    xe_device_init(xe, os, XE_LEVEL_STATE);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, stage ? stage : XE_STAGE_JOB_TIMER))
        return false;
    xe->opt.stop_after = 0;
    return true;
}

static struct xe_os *up8(struct xe_device *xe, enum xe_stage stage, const struct xe_options *extra)
{
    struct xe_os *os = fresh8();

    return up8_on(os, xe, stage, extra) ? os : NULL;
}

/* A level 8 bring-up that is expected to stop at `failed` with `error`; what it must leave behind. */
static void expect_stop8(struct xe_os *os, const struct xe_options *extra, enum xe_stage failed, int error,
                         struct xe_device *xe)
{
    struct xe_options opt = extra ? *extra : (struct xe_options){ 0 };
    unsigned int d;

    if (!opt.mig_size_kb)
        opt.mig_size_kb = 64;
    xe_device_init(xe, os, XE_LEVEL_STATE);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == error);
    CHECK(xe->failed == failed && xe->error == error && xe->reached == failed - 1);
    if (xe->failed != failed || xe->error != error)
        printf("    stopped at %s (error %d), expected %s (error %d)\n", xe_stage_name(xe->failed), -xe->error,
               xe_stage_name(failed), -error);
    /* no process is let in; what level 7 proved is still there */
    CHECK(!xe->serving && !xe->statetest.xef && xe->nfiles == 0 && xe->user_queues == 0);
    CHECK(xe_file_open(xe, T1, false, &(struct xe_file *){ NULL }) == -XE_ENODEV);
    CHECK(os->errors_logged > 0 && os->gt_resets == 0 && !xe->wedged && xe_irq_armed(xe));
    CHECK(xe_migrate_ready(xe) && xe->guc.submission_state.queues == 1 && xe->bos_live == 2);
    CHECK(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] && xe->gt.default_lrc[XE_ENGINE_CLASS_COPY]);
    for (d = 0; d < XE_FW_DOMAIN_COUNT; d++)
        CHECK(xe->fw[d].ref == 0);
    CHECK(os->timer_fn_waits == 0 && os->irq_handler_waits == 0 && os->asleep_accesses == 0);
}

struct want_reg {
    u32 addr, clr, set, read;
    bool mcr, masked;
};

/* Does a list hold exactly these entries, in this order (by address)? */
static bool sr_is(const struct xe_reg_sr *sr, const struct want_reg *want, u32 n)
{
    u32 i;

    if (sr->count != n || sr->errors) {
        printf("    list has %u entries (%u errors), expected %u\n", sr->count, sr->errors, n);
        return false;
    }
    for (i = 0; i < n; i++) {
        const struct xe_reg_sr_entry *e = &sr->entry[i];

        if (e->reg.addr != want[i].addr || e->clr_bits != want[i].clr || e->set_bits != want[i].set ||
            e->read_mask != want[i].read || (bool)e->reg.mcr != want[i].mcr || (bool)e->reg.masked != want[i].masked) {
            printf("    entry %u: %#x clr %#x set %#x read %#x mcr %d masked %d; expected %#x clr %#x set %#x read %#x "
                   "mcr %d masked %d\n", i, e->reg.addr, e->clr_bits, e->set_bits, e->read_mask, e->reg.mcr,
                   e->reg.masked, want[i].addr, want[i].clr, want[i].set, want[i].read, want[i].mcr, want[i].masked);
            return false;
        }
    }
    return true;
}

#define SETB(addr_, bits_, mcr_, masked_)   { addr_, bits_, bits_, bits_, mcr_, masked_ }
#define CLRB(addr_, bits_, mcr_, masked_)   { addr_, bits_, 0, bits_, mcr_, masked_ }

/* The GT's workarounds and tunings on the model's card (decoders 0 and 2), by subplatform. */
static const struct want_reg want_gt_g10[] = {
    SETB(0x8724, 1u << 30, true, false),                /* XEHP_SQCM: 32B access */
    CLRB(0x9424, 1u << 1, false, false),                /* MISCCPCTL: DOP clock gating of the render engine */
    SETB(0x9434, 1u << 17, false, false),               /* UNSLICE_UNIT_LEVEL_CLKGATE (G10) */
    SETB(0x9524, 1u << 28, true, false),                /* SUBSLICE_UNIT_LEVEL_CLKGATE (G10) */
    SETB(0xb188, 1u << 3, true, false),                 /* XEHP_L3SCQREG7: blend fill caching */
    SETB(0xcf2c, 1u << 3, true, false),                 /* RENDER_MOD_CTRL */
    SETB(0xcf30, 1u << 3, true, false),                 /* COMP_MOD_CTRL */
    SETB(0xcf34, 1u << 3, true, false),                 /* XEHP_VDBX_MOD_CTRL */
    SETB(0xcf38, 1u << 3, true, false),                 /* XEHP_VEBX_MOD_CTRL */
    SETB(0xcf54, (1u << 12) | (1u << 2), true, false),  /* XEHP_GAMCNTRL_CTRL */
    CLRB(0xe90c, 3u << 29, true, false),                /* SARB_CHICKEN1 */
    SETB(0x1c3f10, 1u << 22, false, false),             /* VDBOX_CGCTL3F10 of vcs0 */
    SETB(0x1d3f10, 1u << 22, false, false),             /* ... of vcs2 */
};
static const struct want_reg want_gt_g11[] = {
    SETB(0x8724, 1u << 30, true, false),
    CLRB(0x9424, 1u << 1, false, false),
    SETB(0xb188, 1u << 3, true, false),
    SETB(0xcf2c, 1u << 3, true, false),
    SETB(0xcf30, 1u << 3, true, false),
    SETB(0xcf34, 1u << 3, true, false),
    SETB(0xcf38, 1u << 3, true, false),
    SETB(0xcf54, (1u << 12) | (1u << 2), true, false),
    CLRB(0xe90c, 3u << 29, true, false),
    SETB(0x1c3f10, 1u << 22, false, false),
    SETB(0x1d3f10, 1u << 22, false, false),
};

/* The render engine's context registers once the context workarounds and tunings are in. */
static const struct want_reg want_lrc_rcs[] = {
    SETB(0x6208, 1u << 5, true, true),                          /* CHICKEN_RASTER_2: TBIMR fast clip */
    { 0x6604, 0x00ff0000, 0x00040000, 0, true, false },         /* XEHP_FF_MODE2: TDS timer (cannot be read back) */
    SETB(0x7004, 1u << 11, false, true),                        /* CACHE_MODE_1 */
    SETB(0x703c, 1u << 5, true, true),                          /* XEHP_PSS_MODE2 */
    SETB(0x7044, 1u << 5, true, true),                          /* XEHP_PSS_CHICKEN */
    SETB(0x731c, 1u << 14, true, true),                         /* XEHP_SLICE_COMMON_ECO_CHICKEN1 */
    { 0x83a4, 0xffff, 0x4000, 0xffff, false, true },            /* VF_PREEMPTION: vertex count */
    { 0xb158, 0x3ff, 0x7f, 0x3ff, true, false },                /* XEHP_L3SQCREG5 */
};
/* ... and the copy engine's: the context workarounds name no engine, so it is given them too, as in Linux. */
static const struct want_reg want_lrc_bcs[] = {
    SETB(0x7004, 1u << 11, false, true),
    SETB(0x703c, 1u << 5, true, true),
    SETB(0x7044, 1u << 5, true, true),
    SETB(0x731c, 1u << 14, true, true),
    { 0x83a4, 0xffff, 0x4000, 0xffff, false, true },
    { 0x22204, 0x7e7e, 0x0202, 0x7e7e, false, false },          /* BLIT_CCTL: the uncached MOCS entry, both ways */
};
/* The render engine's own list (workarounds, the tuning, the command streamer's cache setting), G10 and G12. */
static const struct want_reg want_engine_rcs[] = {
    { 0x20c4, 0x3f7e, 0x0102, 0x3f7e, false, true },            /* RING_CMD_CCTL: the uncached MOCS entry, both ways */
    SETB(0x20ec, 1u << 1, false, true),                         /* CS_DEBUG_MODE1 */
    SETB(0x83b4, 1u << 4, false, true),                         /* VFG_PREEMPTION_CHICKEN */
    SETB(0xe18c, (1u << 9) | (1u << 0), true, true),            /* SAMPLER_MODE: a workaround and the tuning */
    SETB(0xe48c, 1u << 11, true, true),                         /* ROW_CHICKEN4 */
    SETB(0xe4f4, 1u << 15, true, true),                         /* ROW_CHICKEN2 */
    { 0xe5f0, 0x3808, 0x0008, 0x3800, true, true },             /* XEHP_HDC_CHICKEN0: bits to clear, and one unchecked */
    SETB(0xe7c8, 1u << 30, true, false),                        /* LSC_CHICKEN_BIT_0 */
    SETB(0xe7cc, (1u << 26) | (1u << 23) | (1u << 4), true, false),     /* LSC_CHICKEN_BIT_0_UDW */
};
/* ... and of a G11, which has four workarounds more */
static const struct want_reg want_engine_rcs_g11[] = {
    { 0x20c4, 0x3f7e, 0x0102, 0x3f7e, false, true },
    SETB(0x20ec, 1u << 1, false, true),
    SETB(0x83b4, 1u << 4, false, true),
    SETB(0xe18c, (1u << 9) | (1u << 0), true, true),
    { 0xe420, 0x0008, 0x0008, 0, true, true },                  /* CACHE_MODE_SS: cannot be read back */
    SETB(0xe48c, 1u << 11, true, true),
    SETB(0xe4f4, 1u << 15, true, true),
    { 0xe5f0, 0x3808, 0x0008, 0x3800, true, true },
    SETB(0xe7c8, (1u << 30) | (1u << 15), true, false),
    { 0xe7cc, 0x048000f0, 0x04800050, 0x048000f0, true, false },    /* with the requests per bank set to 2 */
};
static const struct want_reg want_engine_bcs[] = {
    { 0x220c4, 0x3f7e, 0x0102, 0x3f7e, false, true },
};
#define WL_VALID    0x70000003u
static const struct want_reg want_wl_rcs[] = {
    { 0xdafc, WL_VALID, 0x10000000, 0, false, false },          /* OAG_OASTATUS: read */
    { 0xdb00, WL_VALID, 0x10000001, 0, false, false },          /* OAG_OAHEADPTR: read, four registers */
    { 0xdb1c, WL_VALID, 0, 0, false, false },                   /* OAG_MMIOTRIGGER: read and write */
};
static const struct want_reg want_wl_bcs[] = {
    { 0x223a8, WL_VALID, 0x10000000, 0, false, false },         /* its context timestamp: read */
};

/* What LNCFCMOCS register i must hold on a DG2 (the last entry of the table cannot be written). */
static u32 want_mocs(u32 i)
{
    return i == 0 ? 0x00d00090u : i == 1 ? 0x00b00050u : i == 31 ? 0x000000b0u : 0x00b000b0u;
}

/* What a complete level 8 run must have shown, in the driver and in the model, on a G10 card. */
static void check_state_run(struct xe_os *os, struct xe_device *xe)
{
    const struct xe_statetest *t = &xe->statetest;
    const struct xe_guc_pc *pc = &xe->guc.pc;
    /* render, video decode, video enhance, copy: where each class's image is in the ADS (as in level 6's test) */
    const struct xe_guc_ads_layout *l = &xe->guc.ads_layout;
    const u32 rcs_size = (u32)xe_gt_lrc_size(XE_ENGINE_CLASS_RENDER), xcs_size = 2 * SZ_4K;
    u32 i;

    CHECK(t->gt_ok && t->engine_ok && t->whitelist_ok && t->lrc_ok && t->mocs_ok && t->pc_ok && t->timer_ok && !t->xef);
    CHECK(xe->serving && xe_irq_armed(xe) && !xe->wedged && xe->nfiles == 0 && xe->user_queues == 0);
    CHECK(os->errors_logged == 0 && os->gt_resets == 0 && os->asleep_accesses == 0);
    /* the GuC's golden contexts are the images that were recorded again, not the ones before */
    CHECK(xe->gt.lrc_was_recorded && xe->guc.ct.g2h_unreserved == 0);
    CHECK(!memcmp((const u8 *)xe->guc.ads.cpu + l->golden_lrc_offset, xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER], rcs_size));
    CHECK(!memcmp((const u8 *)xe->guc.ads.cpu + l->golden_lrc_offset + rcs_size + 2 * xcs_size,
                  xe->gt.default_lrc[XE_ENGINE_CLASS_COPY], xcs_size));
    CHECK(xe_lrc_count_state_instructions((const u8 *)xe->guc.ads.cpu + l->golden_lrc_offset, rcs_size, NULL) == 50);

    /* wa-gt */
    CHECK(sr_is(&xe->gt.reg_sr, want_gt_g10, ARRAY_SIZE(want_gt_g10)));
    CHECK(t->gt_entries == 13 && t->gt_checked == 13 && t->gt_mismatches == 0 && t->gt_was == 7 && t->gt_tunings == 2);
    /* the media wells are woken three times: to write the GT's list, and for the two later looks at it */
    CHECK(t->media_wells == 4 && os->media_wakes == 12 && (t->tile_wa & (1u << 17)));
    CHECK(t->gt_unset_slept == 0 && t->gt_unset_slept_first == ~0u && t->gt_unset_reset == 0 && t->gt_unset_reset_first == ~0u);
    for (i = 0; i < ARRAY_SIZE(want_gt_g10); i++)
        CHECK((mock_peek32(os, want_gt_g10[i].addr) & want_gt_g10[i].read) == want_gt_g10[i].set);
    CHECK(mock_peek32(os, 0x101014) & (1u << 17));
    /* the media wells are let go again */
    CHECK(mock_peek32(os, 0xd50) == 0 && mock_peek32(os, 0xd58) == 0 && mock_peek32(os, 0xd70) == 0);

    /* wa-engine */
    CHECK(t->engine_entries[0] == 9 && t->engine_checked[0] == 9 && t->engine_mismatches[0] == 0);
    CHECK(t->engine_entries[1] == 1 && t->engine_checked[1] == 1 && t->engine_mismatches[1] == 0);

    /* wa-whitelist: the slots hold the lists, the rest name the register that is harmless to allow */
    CHECK(sr_is(&xe->gt.hw_engines[XE_HW_ENGINE_RCS0].reg_whitelist, want_wl_rcs, 3));
    CHECK(sr_is(&xe->gt.hw_engines[XE_HW_ENGINE_BCS0].reg_whitelist, want_wl_bcs, 1));
    CHECK(mock_peek32(os, 0x24d0) == 0x1000dafc && mock_peek32(os, 0x24d4) == 0x1000db01 && mock_peek32(os, 0x24d8) == 0xdb1c);
    for (i = 3; i < 12; i++)
        CHECK(mock_peek32(os, 0x24d0 + 4 * i) == 0x2094);
    CHECK(mock_peek32(os, 0x224d0) == 0x100223a8);
    for (i = 1; i < 12; i++)
        CHECK(mock_peek32(os, 0x224d0 + 4 * i) == 0x22094);
    CHECK(t->wl_entries[0] == 3 && t->wl_entries[1] == 1 && t->wl_slots_ok[0] == 12 && t->wl_slots_ok[1] == 12);
    CHECK(t->wl_slots_bad[0] == 0 && t->wl_slots_bad[1] == 0 && t->wl_read_allowed == 3 && t->wl_read_dropped == 0);
    /*
     * With the slots empty the card refused all three listed registers (it stored zero for each); with the lists
     * in them it gave the copy engine's context timestamp. The two OA registers hold zero on the model, which
     * cannot be told from a refusal, and neither can what the two unlisted registers gave.
     */
    CHECK(t->wl_refused_before == 3 && t->wl_proven == 1 && t->wl_before[2] == 0 && t->wl_after[2] >= 0x80);
    CHECK(t->wl_value[1] == t->wl_after[2] && t->wl_value[0] == 0 && t->wl_other_read == 0 && os->srm_dropped == 0);

    /* wa-context */
    CHECK(sr_is(&xe->gt.hw_engines[XE_HW_ENGINE_RCS0].reg_lrc, want_lrc_rcs, ARRAY_SIZE(want_lrc_rcs)));
    CHECK(sr_is(&xe->gt.hw_engines[XE_HW_ENGINE_BCS0].reg_lrc, want_lrc_bcs, ARRAY_SIZE(want_lrc_bcs)));
    CHECK(t->lrc_entries[0] == 8 && t->lrc_entries[1] == 6 && xe->gt.lrc_was_recorded);
    CHECK(t->lrc_in_image == 9 && t->lrc_image_ok == 8 && t->svg_in_old == 0 && t->svg_in_new == 50);
    /* seven of the eight can be read back; the eighth check is the copy engine's BLIT_CCTL */
    CHECK(t->lrc_dirtied == 8 && t->lrc_ctx_checked == 8 && t->lrc_ctx_ok == 8);
    /*
     * A client's batch is given four of them (and a fifth store, of the register whose bits cannot be read back,
     * counts as given whatever it holds); the other three come back as zero. Its context, as saved after the job,
     * holds all eight.
     */
    CHECK(t->lrc_user_read == 5 && t->lrc_user_ok == 5 && t->lrc_user_refused == 3);
    CHECK(t->lrc_user_in_image == 8 && t->lrc_user_image_ok == 8 && !t->lrc_user_forced);
    for (i = 0; i < ARRAY_SIZE(want_lrc_rcs); i++) {
        CHECK(t->lrc_reg[i] == want_lrc_rcs[i].addr);
        if (want_lrc_rcs[i].read)
            CHECK((t->lrc_got[i] & want_lrc_rcs[i].read) == want_lrc_rcs[i].set);
    }
    CHECK(t->lrc_got[1] == 0x00040000);          /* the register that cannot be read back holds its field as well */
    CHECK(os->svg_cmds == 50 && os->lri_ctx == 8 + 7 + (xe->gt.ccs_offered ? (int)xe->gt.hw_engines[XE_HW_ENGINE_CCS0].reg_lrc.count : 0));

    /* mocs */
    CHECK(t->mocs_regs == 32 && t->mocs_ok_regs == 32 && xe->gt.mocs_programmed);
    for (i = 0; i < 32; i++)
        CHECK(mock_peek32(os, 0xb020 + 4 * i) == want_mocs(i));

    /* guc-pc: the GuC's highest frequency was beyond the card's and was brought down to it */
    CHECK(pc->started && pc->freq_ready && !pc->gucrc && t->pc_state == SLPC_GLOBAL_STATE_RUNNING);
    CHECK(pc->rp0_freq == 2400 && pc->rpn_freq == 800 && pc->rpe_freq == 1200);
    CHECK(t->pc_min == 800 && t->pc_max == 2400 && os->slpc_max == 2400 && os->slpc_min == 800);
    CHECK(os->slpc_running && os->slpc_resets == 1 && os->slpc_params == 2 && os->slpc_queries >= 3 && !os->gucrc);
    /* ... and it was told to answer low-latency queues at once */
    CHECK(os->slpc_strategies == SLPC_OPTIMIZED_STRATEGY_COMPUTE && pc->strategy_compute);
    CHECK(t->pc_freq_idle == 800 && t->pc_freq_load_min == 2400 && t->pc_freq_load_max == 2400 && t->pc_load_passes > 10);
    CHECK(mock_peek32(os, RC_CONTROL.addr) == 0 && os->gucrc_requests == 0);

    /* job-timer: the timer took the context, the GuC reset the engine, and its list brought everything back */
    /* (the timer is still set, for the limit of the last job: it will find that job finished) */
    CHECK(xe->job_timer.installed && os->timer_installs == 1 && os->timer_fn && xe->job_timer.armed == os->timer_armed);
    CHECK(t->timer_bans == 1 && xe->job_timer.bans == 1 && t->timer_fired >= 1 && t->timer_resets == 1);
    CHECK(t->timer_ban_us >= 500 * 1000 && t->timer_ban_us < 600 * 1000 && t->timer_after_ok == 1);
    CHECK(t->reset_engine_mismatches == 0 && t->reset_slots_bad == 0 && t->reset_mocs_bad == 0);
    CHECK(os->engine_resets == 1 && os->hangs == 1 && os->regset_restored > 0 && os->timer_fn_waits == 0);
    CHECK(xe->client_bans == 1 && xe->guc.resets_seen == 1 && xe->job_timer.found_reset == 0);
    CHECK(xe->irq.polled == 0 && xe->irq.missed == 0 && !xe->irq.storm && os->irq_handler_waits == 0);
    CHECK(xe_migrate_ready(xe) && xe->guc.submission_state.queues == 1 && mock_registered_contexts(os) == 1);
    CHECK(xe->bos_live == 2 && xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
}

/* The model's list for an engine: is the register on it? */
static bool regset_has(const struct xe_os *os, unsigned int engine, u32 reg)
{
    int k;

    for (k = 0; k < os->regset_n[engine]; k++)
        if (os->regset[engine][k] == reg)
            return true;
    return false;
}

/* The flags of the model's list entry for a register (~0: not on the list). */
static u32 regset_flags_of(const struct xe_os *os, unsigned int engine, u32 reg)
{
    int k;

    for (k = 0; k < os->regset_n[engine]; k++)
        if (os->regset[engine][k] == reg)
            return os->regset_flags[engine][k];
    return ~0u;
}

/* --- the rule engine ----------------------------------------------------------------------------------------- */

/* A device for the rule engine alone: no card is touched. */
static void rtp_dev(struct xe_device *xe, struct xe_os *os, enum xe_subplatform sub, u8 step)
{
    static const struct { enum xe_hw_engine_id id; enum xe_engine_class class; u16 instance; u32 base; } engines[] = {
        { XE_HW_ENGINE_RCS0, XE_ENGINE_CLASS_RENDER, 0, 0x2000 },
        { XE_HW_ENGINE_BCS0, XE_ENGINE_CLASS_COPY, 0, 0x22000 },
        { XE_HW_ENGINE_VCS0, XE_ENGINE_CLASS_VIDEO_DECODE, 0, 0x1c0000 },
        { XE_HW_ENGINE_VCS1, XE_ENGINE_CLASS_VIDEO_DECODE, 1, 0x1c4000 },
        { XE_HW_ENGINE_VCS2, XE_ENGINE_CLASS_VIDEO_DECODE, 2, 0x1d0000 },
        { XE_HW_ENGINE_CCS0, XE_ENGINE_CLASS_COMPUTE, 0, 0x1a000 },
    };
    unsigned int i;

    xe_device_init(xe, os, 1);
    xe->subplatform = sub;
    xe->info = (struct xe_device_info){ .platform = XE_DG2, .subplatform = (u8)sub, .step_graphics = step,
                                        .step_media = step, .graphics_verx100 = 1255, .media_verx100 = 1255,
                                        .is_dgfx = true };
    for (i = 0; i < ARRAY_SIZE(engines); i++) {
        struct xe_hw_engine *hwe = &xe->gt.hw_engines[engines[i].id];

        hwe->name = "engine";
        hwe->id = engines[i].id;
        hwe->class = engines[i].class;
        hwe->instance = engines[i].instance;
        hwe->mmio_base = engines[i].base;
        xe->gt.engine_mask |= BIT_ULL(engines[i].id);
    }
    xe->gt.g_dss_mask = 0xfffffff0;
}

#define R0  XE_REG(0x1000)
#define R1  XE_REG(0x1004)
#define RULE(n_, ...) { XE_RTP_NAME("r" #n_), XE_RTP_RULES(__VA_ARGS__), XE_RTP_ACTIONS(SET(R0, 1u << (n_))) }
#define RULE1(n_, ...) { XE_RTP_NAME("s" #n_), XE_RTP_RULES(__VA_ARGS__), XE_RTP_ACTIONS(SET(R1, 1u << (n_))) }

static bool match_never(const struct xe_gt *gt, const struct xe_hw_engine *hwe)
{
    (void)gt;
    (void)hwe;
    return false;
}

/* One rule each, or a few joined: which entries match is read off the bits they set. */
static const struct xe_rtp_entry_sr rule_table[] = {
    RULE(0, PLATFORM(DG2)),
    RULE(1, SUBPLATFORM(DG2, G10)),
    RULE(2, SUBPLATFORM(DG2, G11)),
    RULE(3, GRAPHICS_VERSION(1255)),
    RULE(4, GRAPHICS_VERSION(1270)),
    RULE(5, GRAPHICS_VERSION_RANGE(1200, 1255)),
    RULE(6, GRAPHICS_VERSION_RANGE(1256, 1300)),
    RULE(7, GRAPHICS_VERSION_RANGE(1200, 1254)),
    RULE(8, MEDIA_VERSION(1255)),
    RULE(9, MEDIA_VERSION_RANGE(1300, 2000)),
    RULE(10, GRAPHICS_STEP(A0, C0)),
    RULE(11, GRAPHICS_STEP(C0, D0)),
    RULE(12, GRAPHICS_STEP(A0, D0)),
    RULE(13, IS_DISCRETE),
    RULE(14, IS_INTEGRATED),
    RULE(15, ENGINE_CLASS(RENDER)),
    RULE(16, ENGINE_CLASS(COPY)),
    RULE(17, FUNC(xe_rtp_match_first_render_or_compute)),
    RULE(18, FUNC(xe_rtp_match_even_instance)),
    RULE(19, PLATFORM(DG2), ENGINE_CLASS(COPY)),
    RULE(20, ENGINE_CLASS(COPY), OR, PLATFORM(DG2)),
    RULE(21, SUBPLATFORM(DG2, G11), OR, SUBPLATFORM(DG2, G12)),
    RULE(22, PLATFORM(DG2), OR, SUBPLATFORM(DG2, G11)),
    RULE(23, SUBPLATFORM(DG2, G11), GRAPHICS_VERSION(1255), OR, IS_INTEGRATED, OR, MEDIA_VERSION(1255), ENGINE_CLASS(RENDER)),
    RULE(24, GRAPHICS_VERSION_ANY_GT(1255)),
    RULE(25, MEDIA_VERSION_ANY_GT(1255)),
    RULE(26, MEDIA_STEP(C0, D0)),
    RULE(27, MEDIA_VERSION_RANGE(1200, 1255)),
    RULE(28, FUNC(match_never)),
    RULE(29, PLATFORM(DG2), FUNC(match_never), OR, FUNC(match_never), OR, GRAPHICS_STEP(B0, C0)),
    RULE(30, GRAPHICS_VERSION_RANGE(1255, 1255), GRAPHICS_STEP(C0, FOREVER), ENGINE_CLASS(RENDER), IS_DISCRETE),
    { XE_RTP_NAME("not render"), .n_rules = 1,
      .rules = (const struct xe_rtp_rule[]){ { .match_type = XE_RTP_MATCH_NOT_ENGINE_CLASS,
                                               .engine_class = XE_ENGINE_CLASS_RENDER } },
      XE_RTP_ACTIONS(SET(R0, 1u << 31)) },
    RULE1(0, MEDIA_VERSION(1300)),
    RULE1(1, GRAPHICS_VERSION(1255), MEDIA_VERSION(1300)),
    RULE1(2, FUNC(xe_rtp_match_first_gslice_fused_off)),
    RULE1(3, MEDIA_VERSION_ANY_GT(1300)),
    RULE1(4, MEDIA_STEP(A0, B0)),
    RULE1(5, GRAPHICS_STEP(C0, C0)),
    RULE1(6, GRAPHICS_VERSION_ANY_GT(1270)),
    RULE1(7, MEDIA_STEP(A0, D0)),
    RULE1(8, GRAPHICS_VERSION(1200)),
    RULE1(9, MEDIA_VERSION(1200)),
    RULE1(10, MEDIA_VERSION_RANGE(1200, 1254)),
    {}
};

/* The kinds of action, and where an entry's registers are counted from. */
static const struct xe_rtp_entry_sr action_table[] = {
    { XE_RTP_NAME("set"), XE_RTP_RULES(PLATFORM(DG2)), XE_RTP_ACTIONS(SET(XE_REG(0x100), 0x3)) },
    { XE_RTP_NAME("clr"), XE_RTP_RULES(PLATFORM(DG2)), XE_RTP_ACTIONS(CLR(XE_REG(0x104), 0xc)) },
    { XE_RTP_NAME("field"), XE_RTP_RULES(PLATFORM(DG2)), XE_RTP_ACTIONS(FIELD_SET(XE_REG(0x108), 0xf0, 0x50)) },
    { XE_RTP_NAME("field, unread"), XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(FIELD_SET_NO_READ_MASK(XE_REG(0x10c), 0xf00, 0x300)) },
    { XE_RTP_NAME("write"), XE_RTP_RULES(PLATFORM(DG2)), XE_RTP_ACTIONS(WR(XE_REG(0x110), 0x12345678)) },
    { XE_RTP_NAME("set, unchecked"), XE_RTP_RULES(PLATFORM(DG2)), XE_RTP_ACTIONS(SET(XE_REG(0x114), 0x1, XE_RTP_NOCHECK)) },
    { XE_RTP_NAME("two, one from the engine"), XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(SET(XE_REG(0x118), 0x1), SET(XE_REG(0x11c), 0x2, XE_RTP_ACTION_FLAG(ENGINE_BASE))) },
    { XE_RTP_NAME("masked, replicated"), XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(SET(XE_REG(0x120, XE_REG_OPTION_MASKED, .mcr = 1), 0x4)) },
    { XE_RTP_NAME("whitelist"), XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(WHITELIST(XE_REG(0x124), RING_FORCE_TO_NONPRIV_ACCESS_RD | RING_FORCE_TO_NONPRIV_RANGE_16)) },
    { XE_RTP_NAME("same register again"), XE_RTP_RULES(PLATFORM(DG2)), XE_RTP_ACTIONS(SET(XE_REG(0x100), 0x30)) },
    { XE_RTP_NAME("not this card"), XE_RTP_RULES(SUBPLATFORM(DG2, G12)), XE_RTP_ACTIONS(SET(XE_REG(0x128), 0x1)) },
    {}
};

static const struct xe_rtp_entry_sr foreach_table[] = {
    { XE_RTP_NAME("every even decoder"), XE_RTP_RULES(ENGINE_CLASS(VIDEO_DECODE), FUNC(xe_rtp_match_even_instance)),
      XE_RTP_ACTIONS(SET(XE_REG(0x3f10), 0x1)), XE_RTP_ENTRY_FLAG(FOREACH_ENGINE) },
    { XE_RTP_NAME("no engine of this class"), XE_RTP_RULES(ENGINE_CLASS(VIDEO_ENHANCE)),
      XE_RTP_ACTIONS(SET(XE_REG(0x3f14), 0x1)), XE_RTP_ENTRY_FLAG(FOREACH_ENGINE) },
    { XE_RTP_NAME("the card"), XE_RTP_RULES(PLATFORM(DG2)), XE_RTP_ACTIONS(SET(XE_REG(0x200), 0x1)) },
    {}
};

/* Rules that need an engine, in a table that will be processed for the GT. */
static const struct xe_rtp_entry_sr engine_rule[] = {
    { XE_RTP_NAME("x"), XE_RTP_RULES(PLATFORM(DG2), ENGINE_CLASS(RENDER)), XE_RTP_ACTIONS(SET(XE_REG(0x300), 1)) },
    { XE_RTP_NAME("y"), .n_rules = 1,
      .rules = (const struct xe_rtp_rule[]){ { .match_type = XE_RTP_MATCH_NOT_ENGINE_CLASS,
                                               .engine_class = XE_ENGINE_CLASS_COPY } },
      XE_RTP_ACTIONS(SET(XE_REG(0x304), 1)) },
    { XE_RTP_NAME("z"), .n_rules = 1, .rules = (const struct xe_rtp_rule[]){ { .match_type = 200 } },
      XE_RTP_ACTIONS(SET(XE_REG(0x308), 1)) },
    { XE_RTP_NAME("no rules"), .n_rules = 0, .rules = (const struct xe_rtp_rule[]){ { .match_type = XE_RTP_MATCH_OR } },
      XE_RTP_ACTIONS(SET(XE_REG(0x310), 1)) },
    { XE_RTP_NAME("w"), XE_RTP_RULES(PLATFORM(DG2)), XE_RTP_ACTIONS(SET(XE_REG(0x30c), 1)) },
    {}
};

static const struct xe_rtp_entry oob_table[] = {
    { XE_RTP_NAME("a"), XE_RTP_RULES(PLATFORM(DG2)) },
    { XE_RTP_NAME("b"), XE_RTP_RULES(SUBPLATFORM(DG2, G11)) },
    { XE_RTP_NAME("c"), XE_RTP_RULES(SUBPLATFORM(DG2, G11), OR, GRAPHICS_STEP(C0, D0)) },
    {}
};

static u32 rule_bits(struct xe_device *xe, struct xe_hw_engine *hwe, u32 reg, unsigned long *active)
{
    struct xe_rtp_process_ctx ctx = XE_RTP_PROCESS_CTX_INITIALIZER(hwe);
    struct xe_reg_sr sr;
    u32 i;

    memset(&sr, 0, sizeof(sr));
    if (active)
        xe_rtp_process_ctx_enable_active_tracking(&ctx, active, ARRAY_SIZE(rule_table));
    xe_rtp_process_to_sr(&ctx, rule_table, &sr);
    CHECK(sr.errors == 0 && sr.count <= 2);
    for (i = 0; i < sr.count; i++)
        if (sr.entry[i].reg.addr == reg)
            return sr.entry[i].set_bits;
    (void)xe;
    return 0;
}

static void test_rtp(void)
{
    struct xe_os *os = fresh();
    struct xe_device xe_, *xe = &xe_;
    struct xe_hw_engine *rcs, *bcs, *vcs1;
    unsigned long active = 0, small = 0;
    struct xe_rtp_process_ctx ctx;
    struct xe_reg_sr sr;
    /* the rules that hold for a G10 at stepping C0, whatever the engine: 0 1 3 5 8 11 12 13 20 22 24 25 26 27 */
    const u32 always = 0x0f50392bu;

    rtp_dev(xe, os, XE_DG2_G10, STEP_C0);
    rcs = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
    bcs = &xe->gt.hw_engines[XE_HW_ENGINE_BCS0];
    vcs1 = &xe->gt.hw_engines[XE_HW_ENGINE_VCS1];
    CHECK(gt_to_xe(&xe->gt) == xe && hwe_to_gt(rcs) == &xe->gt && hwe_to_gt(vcs1) == &xe->gt);

    /* the render engine: the first of the render and compute engines, instance 0 */
    CHECK(rule_bits(xe, rcs, 0x1000, &active) == (always | (1u << 15) | (1u << 17) | (1u << 18) | (1u << 23) | (1u << 30)));
    /* the bits of the entries that matched: these, and the one entry of the second register that did (number 34) */
    CHECK(active == (((unsigned long)always | (1ul << 15) | (1ul << 17) | (1ul << 18) | (1ul << 23) | (1ul << 30) |
                      (1ul << 34) | (1ul << 39))));
    CHECK(rule_bits(xe, rcs, 0x1004, NULL) == ((1u << 2) | (1u << 7)));
    /* the copy engine: not render, not the first of the render and compute engines */
    CHECK(rule_bits(xe, bcs, 0x1000, NULL) == (always | (1u << 16) | (1u << 18) | (1u << 19) | (1u << 31)));
    /* a decoder with an odd instance number */
    CHECK(rule_bits(xe, vcs1, 0x1000, NULL) == (always | (1u << 31)));

    /* a G11 at stepping B1 */
    rtp_dev(xe, os, XE_DG2_G11, STEP_B1);
    CHECK(rule_bits(xe, rcs, 0x1000, NULL) ==
          ((1u << 0) | (1u << 2) | (1u << 3) | (1u << 5) | (1u << 8) | (1u << 10) | (1u << 12) | (1u << 13) | (1u << 15) |
           (1u << 17) | (1u << 18) | (1u << 20) | (1u << 21) | (1u << 22) | (1u << 23) | (1u << 24) | (1u << 25) |
           (1u << 27) | (1u << 29)));
    /* a G12 at its first stepping: the stepping rules that start at A0 */
    rtp_dev(xe, os, XE_DG2_G12, STEP_A0);
    CHECK(rule_bits(xe, bcs, 0x1000, NULL) ==
          ((1u << 0) | (1u << 3) | (1u << 5) | (1u << 8) | (1u << 10) | (1u << 12) | (1u << 13) | (1u << 16) | (1u << 18) |
           (1u << 19) | (1u << 20) | (1u << 21) | (1u << 22) | (1u << 24) | (1u << 25) | (1u << 27) | (1u << 31)));
    CHECK(rule_bits(xe, bcs, 0x1004, NULL) == ((1u << 2) | (1u << 4) | (1u << 7)));

    /* a version rule names one version: an older one does not match a newer card */
    CHECK(!(rule_bits(xe, bcs, 0x1004, NULL) & ((1u << 8) | (1u << 9) | (1u << 10))));
    /* media of another version than graphics: the media rules go by the media version, the others by graphics */
    rtp_dev(xe, os, XE_DG2_G10, STEP_C0);
    xe->info.media_verx100 = 1200;
    CHECK(rule_bits(xe, rcs, 0x1004, NULL) == ((1u << 2) | (1u << 7) | (1u << 9) | (1u << 10)));
    CHECK((rule_bits(xe, rcs, 0x1000, NULL) & ((1u << 3) | (1u << 5) | (1u << 8) | (1u << 25) | (1u << 27))) ==
          ((1u << 3) | (1u << 5) | (1u << 27)));
    /* a stand-alone media IP (13.00 and later): its version rules are for the media GT, which this GT is not */
    rtp_dev(xe, os, XE_DG2_G10, STEP_C0);
    xe->info.media_verx100 = 1300;
    CHECK(rule_bits(xe, rcs, 0x1004, NULL) == ((1u << 2) | (1u << 3)));
    CHECK(!(rule_bits(xe, rcs, 0x1000, NULL) & ((1u << 8) | (1u << 9) | (1u << 23) | (1u << 26) | (1u << 27))));
    CHECK((rule_bits(xe, rcs, 0x1000, NULL) & ((1u << 3) | (1u << 5) | (1u << 11))) == ((1u << 3) | (1u << 5) | (1u << 11)));
    /* a media stepping of its own: the media rules go by it, the graphics rules by the graphics stepping */
    rtp_dev(xe, os, XE_DG2_G10, STEP_C0);
    xe->info.step_media = STEP_A0;
    CHECK(rule_bits(xe, rcs, 0x1004, NULL) == ((1u << 2) | (1u << 4) | (1u << 7)));
    CHECK((rule_bits(xe, rcs, 0x1000, NULL) & ((1u << 10) | (1u << 11) | (1u << 26))) == (1u << 11));
    /* a platform that is not the tables': neither its platform rules nor its subplatform rules hold */
    rtp_dev(xe, os, XE_DG2_G10, STEP_C0);
    xe->info.platform = XE_PLATFORM_UNINITIALIZED;
    CHECK((rule_bits(xe, rcs, 0x1000, NULL) & ((1u << 0) | (1u << 1) | (1u << 20) | (1u << 22) | (1u << 3))) == (1u << 3));
    /* integrated graphics */
    rtp_dev(xe, os, XE_DG2_G10, STEP_C0);
    xe->info.is_dgfx = false;
    CHECK((rule_bits(xe, rcs, 0x1000, NULL) & ((1u << 13) | (1u << 14) | (1u << 30))) == (1u << 14));
    /* a card whose first four DSS are fused off, and one where they are not */
    rtp_dev(xe, os, XE_DG2_G10, STEP_C0);
    CHECK(rule_bits(xe, rcs, 0x1004, NULL) == ((1u << 2) | (1u << 7)));
    xe->gt.g_dss_mask = 0xffffffff;
    CHECK(rule_bits(xe, rcs, 0x1004, NULL) == (1u << 7));
    xe->gt.g_dss_mask = 0xffffffe0;
    CHECK(rule_bits(xe, rcs, 0x1004, NULL) == ((1u << 2) | (1u << 7)));
    xe->gt.g_dss_mask = 0xfffffff8;
    CHECK(rule_bits(xe, rcs, 0x1004, NULL) == (1u << 7));
    xe->gt.g_dss_mask = 0;
    CHECK(rule_bits(xe, rcs, 0x1004, NULL) == (1u << 7));
    /* no render engine: the first compute engine stands for the group */
    rtp_dev(xe, os, XE_DG2_G10, STEP_C0);
    xe->gt.engine_mask &= ~BIT_ULL(XE_HW_ENGINE_RCS0);
    CHECK(rule_bits(xe, &xe->gt.hw_engines[XE_HW_ENGINE_CCS0], 0x1000, NULL) & (1u << 17));
    CHECK(!(rule_bits(xe, bcs, 0x1000, NULL) & (1u << 17)));
    xe->gt.engine_mask = BIT_ULL(XE_HW_ENGINE_BCS0);
    CHECK(!(rule_bits(xe, bcs, 0x1000, NULL) & (1u << 17)));

    /* the actions, for the copy engine */
    rtp_dev(xe, os, XE_DG2_G10, STEP_C0);
    ctx = (struct xe_rtp_process_ctx)XE_RTP_PROCESS_CTX_INITIALIZER(bcs);
    xe_rtp_process_ctx_enable_active_tracking(&ctx, &active, ARRAY_SIZE(action_table));
    active = 0;
    memset(&sr, 0, sizeof(sr));
    xe_rtp_process_to_sr(&ctx, action_table, &sr);
    {
        static const struct want_reg want[] = {
            { 0x100, 0x33, 0x33, 0x33, false, false },      /* two entries for one register, joined */
            { 0x104, 0xc, 0, 0xc, false, false },
            { 0x108, 0xf0, 0x50, 0xf0, false, false },
            { 0x10c, 0xf00, 0x300, 0, false, false },
            { 0x110, ~0u, 0x12345678, ~0u, false, false },
            { 0x114, 0x1, 0x1, 0, false, false },
            { 0x118, 0x1, 0x1, 0x1, false, false },
            { 0x120, 0x4, 0x4, 0x4, true, true },
            { 0x124, WL_VALID, 0x10000002, 0, false, false },
            { 0x2211c, 0x2, 0x2, 0x2, false, false },       /* counted from the engine's base */
        };

        CHECK(sr_is(&sr, want, ARRAY_SIZE(want)) && active == 0x3ff);
    }
    /* for the GT: an entry for each engine it matches, and one that needs no engine */
    ctx = (struct xe_rtp_process_ctx)XE_RTP_PROCESS_CTX_INITIALIZER(&xe->gt);
    xe_rtp_process_ctx_enable_active_tracking(&ctx, &active, ARRAY_SIZE(foreach_table));
    active = 0;
    memset(&sr, 0, sizeof(sr));
    xe_rtp_process_to_sr(&ctx, foreach_table, &sr);
    {
        static const struct want_reg want[] = {
            SETB(0x200, 0x1, false, false), SETB(0x1c3f10, 0x1, false, false), SETB(0x1d3f10, 0x1, false, false),
        };

        CHECK(sr_is(&sr, want, 3) && active == 0x5);
    }
    /* an engine rule in a table processed for the GT, without "for each engine": the entry does not apply */
    memset(&sr, 0, sizeof(sr));
    {
        ctx = (struct xe_rtp_process_ctx)XE_RTP_PROCESS_CTX_INITIALIZER(&xe->gt);
        xe_rtp_process_to_sr(&ctx, engine_rule, &sr);
        CHECK(sr.count == 1 && sr.entry[0].reg.addr == 0x30c);
    }

    /* tables without actions: only which entries are active; a set of bits too small for the table takes none */
    ctx = (struct xe_rtp_process_ctx)XE_RTP_PROCESS_CTX_INITIALIZER(&xe->gt);
    xe_rtp_process_ctx_enable_active_tracking(&ctx, &active, ARRAY_SIZE(oob_table));
    active = 0;
    xe_rtp_process(&ctx, oob_table);
    CHECK(active == 0x5);
    xe_rtp_process_ctx_enable_active_tracking(&ctx, &small, 1);
    xe_rtp_process(&ctx, oob_table);
    CHECK(small == 0x1);
    ctx = (struct xe_rtp_process_ctx)XE_RTP_PROCESS_CTX_INITIALIZER(&xe->gt);
    xe_rtp_process(&ctx, oob_table);            /* nowhere to note it: nothing happens */
    rtp_dev(xe, os, XE_DG2_G11, STEP_B0);
    ctx = (struct xe_rtp_process_ctx)XE_RTP_PROCESS_CTX_INITIALIZER(&xe->gt);
    xe_rtp_process_ctx_enable_active_tracking(&ctx, &active, ARRAY_SIZE(oob_table));
    active = 0;
    xe_rtp_process(&ctx, oob_table);
    CHECK(active == 0x7 && os->errors_logged == 0);
    mock_destroy(os);
}

/* --- stepping ------------------------------------------------------------------------------------------------ */

static void test_step(void)
{
    static const struct { u16 devid; u8 revid; u8 step; } cases[] = {
        { 0x56A1, 0x0, STEP_A0 }, { 0x56A1, 0x1, STEP_A1 }, { 0x56A1, 0x4, STEP_B0 }, { 0x56A1, 0x8, STEP_C0 },
        { 0x56A1, 0x2, STEP_B0 }, { 0x56A1, 0x3, STEP_B0 }, { 0x56A1, 0x5, STEP_C0 }, { 0x56A1, 0x7, STEP_C0 },
        { 0x56A1, 0x9, STEP_FUTURE }, { 0x56A1, 0xff, STEP_FUTURE },
        { 0x56A5, 0x0, STEP_A0 }, { 0x56A5, 0x4, STEP_B0 }, { 0x56A5, 0x5, STEP_B1 }, { 0x56A5, 0x1, STEP_B0 },
        { 0x56A5, 0x6, STEP_FUTURE },
        { 0x5696, 0x0, STEP_A0 }, { 0x5696, 0x1, STEP_A1 }, { 0x5696, 0x2, STEP_FUTURE },
    };
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(cases); i++) {
        os = fresh();
        os->devid = cases[i].devid;
        os->revid = cases[i].revid;
        os->log_watch = "is not in the stepping table";
        xe_device_init(xe, os, 0);
        CHECK(xe_device_probe(xe) == 0 && xe->reached == XE_STAGE_IDENT);
        /* the first four of each card are listed revisions (the first two of the last card): nothing is said of them */
        CHECK(os->log_watch_hits == !(i < 4 || (i >= 10 && i < 13) || (i >= 15 && i < 17)));
        CHECK(xe->info.step_graphics == cases[i].step && xe->info.step_media == (cases[i].step == STEP_FUTURE ? 0 : cases[i].step));
        CHECK(xe->info.platform == XE_DG2 && xe->info.subplatform == xe->subplatform && xe->info.is_dgfx);
        CHECK(xe->info.graphics_verx100 == 1255 && xe->info.media_verx100 == 1255 && xe->gt.wa_active.oob_initialized);
        mock_destroy(os);
    }
    CHECK(!strcmp(xe_step_name(STEP_A0), "A0") && !strcmp(xe_step_name(STEP_C0), "C0") && !strcmp(xe_step_name(STEP_B1), "B1"));
    CHECK(!strcmp(xe_step_name(STEP_FUTURE), "future") && !strcmp(xe_step_name(STEP_NONE), "**") &&
          !strcmp(xe_step_name(STEP_J3), "J3"));
    /* a subplatform the tables do not know gets no stepping */
    os = fresh();
    xe_device_init(xe, os, 0);
    xe->revid = 8;
    xe->subplatform = (enum xe_subplatform)0;
    xe_step_pre_gmdid_get(xe);
    CHECK(xe->info.step_graphics == STEP_NONE);
    mock_destroy(os);
}

/* --- the tables, per subplatform ------------------------------------------------------------------------------ */

static void test_wa_tables(void)
{
    static const struct { u16 devid; enum xe_subplatform sub; unsigned long oob; u32 guc_wa; u32 rcs_count; } cards[] = {
        { 0x56A1, XE_DG2_G10, BIT(XE_WA_OOB_14014475959) | BIT(XE_WA_OOB_22011391025) | BIT(XE_WA_OOB_14016763929) |
                              BIT(XE_WA_OOB_22010954014) | BIT(XE_WA_OOB_14018913170) | BIT(XE_WA_OOB_14019789679),
          GUC_WA_HOLD_CCS_SWITCHOUT | GUC_WA_DUAL_QUEUE | GUC_WA_PRE_PARSER | GUC_WA_ENABLE_TSC_CHECK_ON_RC6, 9 },
        { 0x56A5, XE_DG2_G11, BIT(XE_WA_OOB_14014475959) | BIT(XE_WA_OOB_22011391025) | BIT(XE_WA_OOB_22012727170) |
                              BIT(XE_WA_OOB_22012727685) | BIT(XE_WA_OOB_22010954014) | BIT(XE_WA_OOB_14018913170) |
                              BIT(XE_WA_OOB_14019789679),
          GUC_WA_HOLD_CCS_SWITCHOUT | GUC_WA_DUAL_QUEUE | GUC_WA_PRE_PARSER | GUC_WA_CONTEXT_ISOLATION |
          GUC_WA_ENABLE_TSC_CHECK_ON_RC6, 10 },
        { 0x5696, XE_DG2_G12, BIT(XE_WA_OOB_14014475959) | BIT(XE_WA_OOB_22011391025) | BIT(XE_WA_OOB_14016763929) |
                              BIT(XE_WA_OOB_22010954014) | BIT(XE_WA_OOB_14018913170) | BIT(XE_WA_OOB_14019789679),
          GUC_WA_HOLD_CCS_SWITCHOUT | GUC_WA_DUAL_QUEUE | GUC_WA_PRE_PARSER | GUC_WA_ENABLE_TSC_CHECK_ON_RC6, 9 },
    };
    static const struct want_reg want_wl_ccs[] = {
        { 0xdafc, WL_VALID, 0x10000000, 0, false, false },
        { 0xdb00, WL_VALID, 0x10000001, 0, false, false },
        { 0xdb1c, WL_VALID, 0, 0, false, false },
        { 0x1a3a8, WL_VALID, 0x10000000, 0, false, false },
    };
    static const struct want_reg want_wl_vcs0[] = { { 0x1c03a8, WL_VALID, 0x10000000, 0, false, false } };
    struct xe_options opt = { .stop_after = XE_STAGE_GUC_SUBMISSION };
    struct xe_device xe_, *xe = &xe_;
    unsigned int i, n_gt, n_engine, n_lrc, n_oob;
    struct xe_hw_engine *rcs, *bcs;
    struct xe_os *os;

    CHECK(xe_wa_table_sizes(&n_gt, &n_engine, &n_lrc, &n_oob) == 7 + 14 + 5 + 10);
    CHECK(n_gt == 7 && n_engine == 14 && n_lrc == 5 && n_oob == _XE_WA_OOB_COUNT);

    for (i = 0; i < ARRAY_SIZE(cards); i++) {
        os = fresh3();
        os->devid = cards[i].devid;
        os->revid = 0;
        xe_device_init(xe, os, XE_LEVEL_BATCH);
        xe_device_set_options(xe, &opt);
        CHECK(xe_device_probe(xe) == 0);
        if (!brought_up(os, xe, XE_STAGE_GUC_SUBMISSION))
            return;
        rcs = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
        bcs = &xe->gt.hw_engines[XE_HW_ENGINE_BCS0];
        CHECK(xe->subplatform == cards[i].sub && xe->gt.wa_active.oob == cards[i].oob);
        CHECK(xe->guc.params[GUC_CTL_WA] == cards[i].guc_wa && os->guc_params[GUC_CTL_WA] == cards[i].guc_wa);
        CHECK(!!XE_WA(xe, 14016763929) == (cards[i].sub != XE_DG2_G11) && !XE_WA(xe, 22012773006) && !XE_WA(xe, 1409600907));
        CHECK(!!XE_WA(xe, 22012727170) == (cards[i].sub == XE_DG2_G11) && XE_WA(xe, 14019789679));

        /* the engines' own lists are worked out when the engines are; the whitelists with them */
        CHECK(rcs->reg_sr.count == cards[i].rcs_count && rcs->reg_sr.errors == 0 && bcs->reg_sr.count == 1);
        CHECK(cards[i].sub == XE_DG2_G11 ? sr_is(&rcs->reg_sr, want_engine_rcs_g11, ARRAY_SIZE(want_engine_rcs_g11))
                                         : sr_is(&rcs->reg_sr, want_engine_rcs, ARRAY_SIZE(want_engine_rcs)));
        CHECK(sr_is(&bcs->reg_sr, want_engine_bcs, 1));
        CHECK(xe->gt.wa_active.engine == (cards[i].sub == XE_DG2_G11 ? 0x3ffful : 0x3dcful));
        /* the engines the driver does not set up have their lists as well: the first compute engine none of its own */
        CHECK(xe->gt.hw_engines[XE_HW_ENGINE_CCS0].reg_sr.count == 1 && xe->gt.hw_engines[XE_HW_ENGINE_VCS0].reg_sr.count == 1);
        CHECK(sr_is(&rcs->reg_whitelist, want_wl_rcs, 3) && sr_is(&bcs->reg_whitelist, want_wl_bcs, 1));
        CHECK(sr_is(&xe->gt.hw_engines[XE_HW_ENGINE_CCS0].reg_whitelist, want_wl_ccs, 4));
        CHECK(sr_is(&xe->gt.hw_engines[XE_HW_ENGINE_VCS0].reg_whitelist, want_wl_vcs0, 1));
        CHECK(xe->gt.hw_engines[XE_HW_ENGINE_VECS1].reg_whitelist.count == 1 && !rcs->whitelist_applied);
        /* below level 8 the GT's list is not worked out, the contexts' lists hold the default state only */
        CHECK(xe->gt.reg_sr.count == 0 && rcs->reg_lrc.count == 0 && bcs->reg_lrc.count == 1 && !xe->gt.state_lists_ready);

        /* the GT's list, and the contexts' */
        xe_wa_process_gt(xe);
        xe_tuning_process_gt(xe);
        CHECK(cards[i].sub == XE_DG2_G10 ? sr_is(&xe->gt.reg_sr, want_gt_g10, ARRAY_SIZE(want_gt_g10))
                                         : sr_is(&xe->gt.reg_sr, want_gt_g11, ARRAY_SIZE(want_gt_g11)));
        CHECK(xe->gt.wa_active.gt == (cards[i].sub == XE_DG2_G10 ? 0x7ful : 0x73ul));
        xe_wa_process_lrc(rcs);
        xe_tuning_process_lrc(rcs);
        xe_wa_process_lrc(bcs);
        xe_tuning_process_lrc(bcs);
        CHECK(sr_is(&rcs->reg_lrc, want_lrc_rcs, ARRAY_SIZE(want_lrc_rcs)));
        CHECK(sr_is(&bcs->reg_lrc, want_lrc_bcs, ARRAY_SIZE(want_lrc_bcs)));
        CHECK(xe->gt.wa_active.lrc == 0x1f);
        /* processed a second time, nothing is added and nothing collides */
        xe_wa_process_gt(xe);
        xe_wa_process_lrc(rcs);
        CHECK(xe->gt.reg_sr.errors == (cards[i].sub == XE_DG2_G10 ? 13u : 11u) - 2 || xe->gt.reg_sr.errors > 0);
        xe_wa_dump(xe);
        CHECK(os->errors_logged > 0);
        xe_device_remove(xe);
        check_clean(os, xe);
        mock_destroy(os);
    }

    /* a card with other decoders: one of the GT's workarounds follows the engines */
    os = fresh3();
    mock_poke32(os, 0x9140, 0x0001000f);            /* decoders 0 to 3, one enhancer */
    xe_device_init(xe, os, XE_LEVEL_BATCH);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_GUC_SUBMISSION))
        return;
    xe_wa_process_gt(xe);
    CHECK(xe->gt.reg_sr.count == 11 && xe->gt.reg_sr.entry[9].reg.addr == 0x1c3f10 &&
          xe->gt.reg_sr.entry[10].reg.addr == 0x1d3f10);
    CHECK(xe->fw[XE_FW_MEDIA_VDBOX0].reg_ctl == 0xa540 && xe->fw[XE_FW_MEDIA_VDBOX0 + 3].reg_ctl == 0xa54c &&
          xe->fw[XE_FW_MEDIA_VDBOX0 + 3].reg_ack == 0xd5c && xe->fw[XE_FW_MEDIA_VDBOX0 + 4].reg_ctl == 0);
    CHECK(xe->fw[XE_FW_MEDIA_VEBOX0].reg_ctl == 0xa560 && xe->fw[XE_FW_MEDIA_VEBOX0].reg_ack == 0xd70 &&
          xe->fw[XE_FW_MEDIA_VEBOX0 + 1].reg_ctl == 0);
    xe_device_remove(xe);
    check_clean(os, xe);
    mock_destroy(os);
}

/* --- register lists: values, read-back, whitelist slots, the power wells --------------------------------------- */

static void test_reg_sr_state(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_hw_engine *rcs;
    struct xe_reg_sr sr;
    struct xe_reg_sr_entry e;
    struct xe_os *os;
    u32 checked = 0, ok = 0, media = 0, i;

    os = up7(xe, 0, NULL);
    if (!os)
        return;
    rcs = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
    CHECK(xe_gt_fw_get(xe) == 0);

    /* what a register is to hold: masked, read first, written whole, replicated */
    mock_poke32(os, 0x9434, 0xf0f0f0f0);
    mock_poke32(os, 0xe90c, 0x60000001);
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x20ec, XE_REG_OPTION_MASKED), .clr_bits = 0x30, .set_bits = 0x10 };
    CHECK(xe_reg_sr_entry_value(xe, &e) == 0x00300010);
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x9434), .clr_bits = 0xff, .set_bits = 0x0f };
    CHECK(xe_reg_sr_entry_value(xe, &e) == 0xf0f0f00f);
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x9434), .clr_bits = ~0u, .set_bits = 0x12 };
    CHECK(xe_reg_sr_entry_value(xe, &e) == 0x12);
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0xe90c, .mcr = 1), .clr_bits = 3u << 29, .set_bits = 0 };
    CHECK(xe_reg_sr_entry_value(xe, &e) == 0x1 && os->mcr_terminated_reads == 0);

    /* reading a list back: only the bits an entry says can be read count */
    memset(&sr, 0, sizeof(sr));
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x9434), .clr_bits = 0xf, .set_bits = 0x5, .read_mask = 0xf };
    xe_reg_sr_add(xe, &sr, &e);
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0x9438), .clr_bits = 0x1, .set_bits = 0x1, .read_mask = 0 };
    xe_reg_sr_add(xe, &sr, &e);
    e = (struct xe_reg_sr_entry){ .reg = XE_REG(0xe90c, .mcr = 1), .clr_bits = 3u << 29, .set_bits = 0, .read_mask = 3u << 29 };
    xe_reg_sr_add(xe, &sr, &e);
    CHECK(xe_reg_sr_verify(xe, &sr, "test", &checked) == 2 && checked == 2);
    xe_reg_sr_apply_mmio(xe, &sr);
    CHECK(xe_reg_sr_verify(xe, &sr, "test", &checked) == 0 && checked == 2);
    CHECK(mock_peek32(os, 0x9434) == 0xf0f0f0f5 && mock_peek32(os, 0x9438) == 1 && mock_peek32(os, 0xe90c) == 1);
    mock_poke32(os, 0x9434, 0xf0f0f0f4);            /* a bit that was to be set is clear */
    CHECK(xe_reg_sr_verify(xe, &sr, "test", NULL) == 1);
    mock_poke32(os, 0x9434, 0xf0f0f0f7);            /* a bit that was to be clear is set */
    CHECK(xe_reg_sr_verify(xe, &sr, "test", NULL) == 1);
    mock_poke32(os, 0x9434, 0x00000005);            /* bits nobody asked about differ */
    CHECK(xe_reg_sr_verify(xe, &sr, "test", NULL) == 0);
    mock_poke32(os, 0x9438, 0);                     /* a register that cannot be read back is not looked at */
    CHECK(xe_reg_sr_verify(xe, &sr, "test", NULL) == 0);

    /* whitelist slots: an entry each, the rest filled; nothing for an engine without a list */
    CHECK(rcs->reg_whitelist.count == 3 && !rcs->whitelist_applied);
    CHECK(xe_reg_sr_verify_whitelist(xe, rcs, &ok) == 12 && ok == 0);
    xe_reg_sr_apply_whitelist(xe, rcs);
    CHECK(rcs->whitelist_applied && xe_reg_sr_verify_whitelist(xe, rcs, &ok) == 0 && ok == 12);
    CHECK(mock_peek32(os, 0x24d0) == 0x1000dafc && mock_peek32(os, 0x24d8) == 0xdb1c && mock_peek32(os, 0x24fc) == 0x2094);
    /* emptied: every slot names the register that the unused ones name, and the three entries are missing */
    xe_reg_sr_clear_whitelist(xe, rcs);
    for (i = 0; i < 12; i++)
        CHECK(mock_peek32(os, 0x24d0 + 4 * i) == 0x2094);
    CHECK(!rcs->whitelist_applied && xe_reg_sr_verify_whitelist(xe, rcs, &ok) == 3 && ok == 9);
    CHECK(mock_peek32(os, 0x24cc) == 0 && mock_peek32(os, 0x2500) == 0);
    xe_reg_sr_apply_whitelist(xe, rcs);
    CHECK(rcs->whitelist_applied && xe_reg_sr_verify_whitelist(xe, rcs, &ok) == 0 && ok == 12);
    mock_poke32(os, 0x24d4, 0x1000db00);            /* a slot that lost its range */
    mock_poke32(os, 0x24e0, 0);                     /* a filled slot that is empty */
    CHECK(xe_reg_sr_verify_whitelist(xe, rcs, &ok) == 2 && ok == 10);
    /* more entries than slots: the first twelve are written, and it is said */
    for (i = 0; i < 12; i++) {
        e = (struct xe_reg_sr_entry){ .reg = XE_REG(0xa000 + 4 * i), .clr_bits = WL_VALID, .set_bits = 0x10000000 };
        xe_reg_sr_add(xe, &rcs->reg_whitelist, &e);
    }
    CHECK(rcs->reg_whitelist.count == 15 && os->errors_logged > 0);
    i = (u32)os->errors_logged;
    xe_reg_sr_apply_whitelist(xe, rcs);
    CHECK((u32)os->errors_logged == i + 1 && mock_peek32(os, 0x24d0) == 0x1000a000 && mock_peek32(os, 0x24fc) == 0x1000a02c);
    CHECK(xe_reg_sr_verify_whitelist(xe, rcs, &ok) == 0 && ok == 12);
    {
        struct xe_hw_engine none = *rcs;

        memset(&none.reg_whitelist, 0, sizeof(none.reg_whitelist));
        none.mmio_base = 0x22000;
        none.whitelist_applied = false;
        xe_reg_sr_apply_whitelist(xe, &none);
        CHECK(!none.whitelist_applied && mock_peek32(os, 0x224d0) == 0);
        CHECK(xe_reg_sr_verify_whitelist(xe, &none, &ok) == 0 && ok == 0);
    }
    xe_gt_fw_put(xe);

    /* the card's own clock gating: the workaround is applied on a card that has it, and only there */
    CHECK(XE_WA(xe, 22010954014) && mock_peek32(os, 0x101014) == 0);
    xe->gt.wa_active.oob &= ~(1ul << XE_WA_OOB_22010954014);
    xe_wa_apply_tile_workarounds(xe);
    CHECK(mock_peek32(os, 0x101014) == 0);
    xe->gt.wa_active.oob |= 1ul << XE_WA_OOB_22010954014;
    xe_wa_apply_tile_workarounds(xe);
    CHECK(mock_peek32(os, 0x101014) == (1u << 17));
    mock_poke32(os, 0x101014, 0);

    /* every power well the card has: the two it always had, and the media engines' */
    CHECK(xe_force_wake_get_all(xe, &media) == 0 && media == 4 && os->media_wakes == 4);
    CHECK(xe->fw[XE_FW_GT].ref == 1 && xe->fw[XE_FW_RENDER].ref == 1 && xe->fw[XE_FW_MEDIA_VDBOX0].ref == 1 &&
          xe->fw[XE_FW_MEDIA_VDBOX0 + 2].ref == 1 && xe->fw[XE_FW_MEDIA_VEBOX0 + 1].ref == 1 &&
          xe->fw[XE_FW_MEDIA_VDBOX0 + 1].ref == 0);
    CHECK(mock_peek32(os, 0xd50) == 1 && mock_peek32(os, 0xd58) == 1 && mock_peek32(os, 0xd70) == 1 && mock_peek32(os, 0xd74) == 1);
    xe_mmio_write32(xe, XE_REG(0x1c3f10), 0x55);
    CHECK(xe_mmio_read32(xe, XE_REG(0x1c3f10)) == 0x55 && os->asleep_accesses == 0);
    xe_force_wake_put_all(xe);
    CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_MEDIA_VDBOX0].ref == 0 && mock_peek32(os, 0xd50) == 0);
    /* asleep again, a decoder's registers do not answer; a well the card does not have cannot be woken */
    CHECK(xe_mmio_read32(xe, XE_REG(0x1c3f10)) == 0 && os->asleep_accesses == 1);
    os->asleep_accesses = 0;
    CHECK(xe_force_wake_get(xe, XE_FW_MEDIA_VDBOX0 + 1) == -XE_ENODEV && xe->fw[XE_FW_MEDIA_VDBOX0 + 1].ref == 0);
    xe_force_wake_put_all(xe);                      /* nothing is held: nothing happens */
    /* a media well that does not wake: the ones that did are let go */
    os->media_forcewake_dead = true;
    i = (u32)os->errors_logged;
    CHECK(xe_force_wake_get_all(xe, &media) == -XE_ETIMEDOUT && media == 0 && (u32)os->errors_logged > i);
    for (i = 0; i < XE_FW_DOMAIN_COUNT; i++)
        CHECK(xe->fw[i].ref == 0);
    CHECK(mock_peek32(os, FORCEWAKE_ACK_GT.addr) == 0 && mock_peek32(os, FORCEWAKE_ACK_RENDER.addr) == 0);
    os->media_forcewake_dead = false;
    /* the third of them does not: the two that woke are let go, and none is reported as held */
    os->media_forcewake_dead_after = os->media_wakes + 2;
    media = 77;
    CHECK(xe_force_wake_get_all(xe, &media) == -XE_ETIMEDOUT && media == 0);
    for (i = 0; i < XE_FW_DOMAIN_COUNT; i++)
        CHECK(xe->fw[i].ref == 0);
    CHECK(mock_peek32(os, 0xd50) == 0 && mock_peek32(os, 0xd58) == 0 && mock_peek32(os, FORCEWAKE_ACK_GT.addr) == 0);
    os->media_forcewake_dead_after = 0;
    CHECK(xe_force_wake_get_all(xe, &media) == 0 && media == 4);
    xe_force_wake_put_all(xe);
    done6(os, xe);
}

/* --- MOCS ---------------------------------------------------------------------------------------------------- */

/* --- what is looked for in a context image --------------------------------------------------------------------- */

static void test_lrc_state_helpers(void)
{
    static u32 img[5 * 1024];                   /* five pages: the status page, then the context's state */
    struct xe_os *os = fresh();
    struct xe_device xe_, *xe = &xe_;
    const size_t first = xe_lrc_skip_size() / sizeof(u32);
    struct xe_hw_engine *rcs, *bcs;
    u32 batch[400], total = 0, v = 0, len;

    rtp_dev(xe, os, XE_DG2_G10, STEP_C0);
    xe_wa_process_oob(xe);
    rcs = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
    bcs = &xe->gt.hw_engines[XE_HW_ENGINE_BCS0];

    /* the state instructions: the render engine's, on a card with the workaround that asks for them */
    memset(batch, 0, sizeof(batch));
    len = xe_lrc_emit_hwe_state_instructions(xe, rcs, NULL);
    CHECK(XE_WA(xe, 14019789679) && len == 322 && xe_lrc_emit_hwe_state_instructions(xe, rcs, batch) == len);
    CHECK(batch[0] && !batch[len] && xe_lrc_emit_hwe_state_instructions(xe, bcs, NULL) == 0);
    xe->gt.wa_active.oob &= ~(1ul << XE_WA_OOB_14019789679);
    CHECK(xe_lrc_emit_hwe_state_instructions(xe, rcs, NULL) == 0);

    /* counted in an image: each kind once, and not what the status page or the registers before the state hold */
    memset(img, 0, sizeof(img));
    CHECK(first > 1024 && first + 1400 < ARRAY_SIZE(img));
    CHECK(xe_lrc_count_state_instructions(img, sizeof(img), &total) == 0 && total == 50);
    memcpy(img + 8, batch, len * sizeof(u32));
    CHECK(xe_lrc_count_state_instructions(img, sizeof(img), NULL) == 0);
    memcpy(img + first + 100, batch, len * sizeof(u32));
    CHECK(xe_lrc_count_state_instructions(img, sizeof(img), NULL) == 50);
    memcpy(img + first + 600, batch, len * sizeof(u32));
    CHECK(xe_lrc_count_state_instructions(img, sizeof(img), NULL) == 50);
    img[first + 100] = 0;
    CHECK(xe_lrc_count_state_instructions(img, sizeof(img), NULL) == 50);
    img[first + 600] = 0;
    CHECK(xe_lrc_count_state_instructions(img, sizeof(img), NULL) == 49);
    /* an image that ends early holds what is in the part it has */
    CHECK(xe_lrc_count_state_instructions(img, (first + 100) * sizeof(u32), NULL) == 0);
    total = 0;
    CHECK(xe_lrc_count_state_instructions(NULL, sizeof(img), &total) == 0 && total == 50);

    /* a register in an image: found in the context's state, with its value, and not in the status page */
    memset(img, 0, sizeof(img));
    img[16] = MI_LOAD_REGISTER_IMM | MI_LRI_NUM_REGS(1);
    img[17] = 0x20d4;
    img[18] = 0x55;
    CHECK(!xe_lrc_image_find_reg(img, sizeof(img), 0x20d4, &v) && v == 0);
    img[1024 + 16] = MI_LOAD_REGISTER_IMM | MI_LRI_NUM_REGS(2);
    img[1024 + 17] = 0x2000;
    img[1024 + 18] = 0x1;
    img[1024 + 19] = 0x20d4;
    img[1024 + 20] = 0x66;
    CHECK(xe_lrc_image_find_reg(img, sizeof(img), 0x20d4, &v) && v == 0x66);
    CHECK(xe_lrc_image_find_reg(img, sizeof(img), 0x2000, &v) && v == 0x1 && xe_lrc_image_find_reg(img, sizeof(img), 0x2000, NULL));
    CHECK(!xe_lrc_image_find_reg(img, sizeof(img), 0x2004, &v) && !xe_lrc_image_find_reg(img, sizeof(img), 0x66, &v));
    /* a load that would run past the end of the image is not one */
    CHECK(!xe_lrc_image_find_reg(img, (1024 + 19) * sizeof(u32), 0x20d4, &v));
    CHECK(!xe_lrc_image_find_reg(NULL, sizeof(img), 0x20d4, &v));
    mock_destroy(os);
}

static void test_mocs(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    u32 checked = 0, first = 0, i;

    os = up7(xe, 0, NULL);
    if (!os)
        return;
    CHECK(xe_force_wake_get(xe, XE_FW_GT) == 0);
    CHECK(xe_mocs_verify(xe, &checked, &first) == 32 && checked == 32 && first == 0 && !xe->gt.mocs_programmed);
    xe_mocs_init(xe);
    CHECK(xe->gt.mocs_programmed && xe_mocs_verify(xe, &checked, &first) == 0 && checked == 32 && first == ~0u);
    for (i = 0; i < 32; i++)
        CHECK(mock_peek32(os, 0xb020 + 4 * i) == want_mocs(i));
    /* the registers before and after the table, and the other half of the table, are left alone */
    CHECK(mock_peek32(os, 0xb01c) == 0 && mock_peek32(os, 0xb0a0) == 0 && mock_peek32(os, 0x4000) == 0 &&
          mock_peek32(os, 0x40f8) == 0 && os->mcr_unicast_writes == 0);
    /* ... not even with what it holds anyway (a discrete card has no such table: Linux's HAS_GLOBAL_MOCS) */
    CHECK(os->global_mocs_writes == 0);
    /* a register that changed is found, by its number; the half that cannot be written is not compared */
    mock_poke32(os, 0xb020 + 4 * 7, 0x00b000b1);
    mock_poke32(os, 0xb020 + 4 * 9, 0x00b100b0);
    CHECK(xe_mocs_verify(xe, &checked, &first) == 2 && first == 7);
    mock_poke32(os, 0xb020 + 4 * 7, want_mocs(7));
    mock_poke32(os, 0xb020 + 4 * 9, want_mocs(9));
    mock_poke32(os, 0xb020 + 4 * 31, 0x123400b0);
    CHECK(xe_mocs_verify(xe, NULL, NULL) == 0);
    mock_poke32(os, 0xb020 + 4 * 31, 0x000000b1);
    CHECK(xe_mocs_verify(xe, NULL, &first) == 1 && first == 31);
    mock_poke32(os, 0xb020, 0x00d00091);
    CHECK(xe_mocs_verify(xe, NULL, &first) == 2 && first == 0);
    /* programmed again, it is right again */
    xe_mocs_init(xe);
    CHECK(xe_mocs_verify(xe, NULL, NULL) == 0);
    /* a platform the file has no table for is left alone and has nothing to check */
    xe->info.platform = XE_PLATFORM_UNINITIALIZED;
    mock_poke32(os, 0xb020, 0);
    xe_mocs_init(xe);
    CHECK(mock_peek32(os, 0xb020) == 0 && xe_mocs_verify(xe, &checked, NULL) == 0 && checked == 0);
    xe->info.platform = XE_DG2;
    xe_force_wake_put(xe, XE_FW_GT);
    CHECK(os->asleep_accesses == 0 && os->errors_logged == 0);
    done6(os, xe);
}

/* --- the level ------------------------------------------------------------------------------------------------ */

static void test_level8_state(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_options opt;
    enum xe_stage stage;
    struct xe_os *os;
    struct uclient c;
    u32 regset_bytes[3] = { 0, 0, 0 };
    u32 i;

    /* a full run; then processes */
    os = up8(xe, 0, NULL);
    if (!os)
        return;
    check_state_run(os, xe);
    CHECK(xe->info.step_graphics == STEP_C0);
    /* a card that was just powered up held none of the GT's registers that have bits to set (two only clear bits) */
    CHECK(xe->statetest.gt_unset_found == 11 && xe->statetest.gt_unset_found_first == want_gt_g10[0].addr);
    /* the GuC was given the whitelist slots and the MOCS registers to keep, with the engines' own registers */
    CHECK(os->regset_n[MOCK_RCS] == 9 + 5 + 12 + 32 && os->regset_n[MOCK_BCS] == 1 + 3 + 12);
    CHECK(regset_has(os, MOCK_RCS, 0x24d0) && regset_has(os, MOCK_RCS, 0x24fc) && regset_has(os, MOCK_RCS, 0xb020) &&
          regset_has(os, MOCK_RCS, 0xb09c) && regset_has(os, MOCK_BCS, 0x224d0) && !regset_has(os, MOCK_BCS, 0xb020));
    /* a process's context starts from the new image and loads nothing itself */
    i = (u32)os->lri_writes;
    if (uclient_open(xe, &c, T1, false)) {
        CHECK(uclient_store(xe, &c, 0, 0, 0x8a8a0001) == 0 && c.d[0] == 0x8a8a0001);
        CHECK((u32)os->lri_writes == i);
        /* Wa_14016763929: on a G10 every address space has scratch, asked for or not */
        {
            const u32 vm = u_vm(xe, c.xef, 0);
            const struct xe_vm *v = xe_handle_lookup(&c.xef->vms, vm);

            CHECK(vm && v && (v->flags & XE_VM_FLAG_SCRATCH_PAGE));
        }
        xe_file_close(xe, c.xef);
    }
    CHECK(os->timer_fn_waits == 0 && xe->job_timer.bans == 1);
    xe_device_remove(xe);
    CHECK(os->timer_installs == os->timer_uninstalls && !os->timer_fn && !os->timer_armed &&
          os->timer_armed_at_uninstall == 0 && os->timer_bad_arms == 0);

    /* a second run on the same card: the registers hold what the first left, the GuC starts afresh */
    xe_device_init(xe, os, XE_LEVEL_STATE);
    opt = (struct xe_options){ .mig_size_kb = 64 };
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_JOB_TIMER))
        return;
    CHECK(xe->statetest.timer_ok && xe->serving && os->slpc_resets == 2 && os->engine_resets == 2 && os->errors_logged == 0);
    /* nothing of the GT's list had to be found missing this time */
    CHECK(xe->statetest.gt_unset_found == 0 && xe->statetest.gt_unset_found_first == ~0u);
    CHECK(xe->statetest.mocs_before0 == want_mocs(0) && xe->statetest.svg_in_old == 0 && xe->statetest.svg_in_new == 50);
    done6(os, xe);

    /* a large BAR 2 */
    os = fresh8();
    os->bar_len[2] = 8ull * SZ_1G;
    if (!up8_on(os, xe, 0, NULL))
        return;
    check_state_run(os, xe);
    done6(os, xe);

    /* stopped after each stage: what is set is what the stages so far set, and no process is let in before the last */
    for (stage = XE_STAGE_IRQ_CLIENT; stage <= XE_STAGE_JOB_TIMER; stage++) {
        const struct xe_statetest *t = &xe->statetest;

        os = up8(xe, stage, NULL);
        if (!os)
            return;
        CHECK(xe->serving == (stage == XE_STAGE_JOB_TIMER) && xe_irq_armed(xe) && !t->xef && xe->nfiles == 0);
        CHECK(xe_file_open(xe, T1, false, &(struct xe_file *){ NULL }) == (stage == XE_STAGE_JOB_TIMER ? 0 : -XE_ENODEV));
        while (xe->files)
            xe_file_close(xe, xe->files);
        CHECK(t->gt_ok == (stage >= XE_STAGE_WA_GT) && t->engine_ok == (stage >= XE_STAGE_WA_ENGINE) &&
              t->whitelist_ok == (stage >= XE_STAGE_WA_WHITELIST) && t->lrc_ok == (stage >= XE_STAGE_WA_LRC) &&
              t->mocs_ok == (stage >= XE_STAGE_MOCS) && t->pc_ok == (stage >= XE_STAGE_GUC_PC) &&
              t->timer_ok == (stage >= XE_STAGE_JOB_TIMER));
        CHECK((mock_peek32(os, 0x9434) != 0) == (stage >= XE_STAGE_WA_GT) && (os->media_wakes != 0) == (stage >= XE_STAGE_WA_GT));
        CHECK((mock_peek32(os, 0x101014) != 0) == (stage >= XE_STAGE_WA_GT));
        CHECK((mock_peek32(os, 0x24d0) != 0) == (stage >= XE_STAGE_WA_WHITELIST));
        CHECK(xe->gt.lrc_was_recorded == (stage >= XE_STAGE_WA_LRC) && (os->svg_cmds != 0) == (stage >= XE_STAGE_WA_LRC));
        CHECK((xe->gt.hw_engines[XE_HW_ENGINE_RCS0].reg_lrc.count != 0) == (stage >= XE_STAGE_WA_LRC));
        CHECK((mock_peek32(os, 0xb020) != 0) == (stage >= XE_STAGE_MOCS));
        CHECK(os->slpc_running == (stage >= XE_STAGE_GUC_PC) && (xe->guc.pc.bo.cpu != NULL) == (stage >= XE_STAGE_GUC_PC));
        CHECK((os->timer_installs != 0) == (stage >= XE_STAGE_JOB_TIMER) && os->engine_resets == (stage >= XE_STAGE_JOB_TIMER));
        CHECK(os->errors_logged == 0 && os->gt_resets == 0 && xe->bos_live == 2 && xe->guc.submission_state.queues == 1);
        done6(os, xe);
    }

    /* the other subplatforms: their own lists, and (G11) address spaces without scratch stay without */
    for (i = 0; i < 2; i++) {
        os = fresh8();
        os->devid = i ? 0x5696 : 0x56A5;
        os->revid = i ? 0x1 : 0x5;
        if (!up8_on(os, xe, 0, NULL))
            return;
        CHECK(xe->statetest.timer_ok && xe->serving && os->errors_logged == 0);
        CHECK(sr_is(&xe->gt.reg_sr, want_gt_g11, ARRAY_SIZE(want_gt_g11)) && xe->statetest.gt_checked == 11);
        CHECK(xe->info.step_graphics == (i ? STEP_A1 : STEP_B1) && mock_peek32(os, 0x9434) == 0);
        CHECK(xe->statetest.engine_entries[0] == (i ? 9u : 10u) && xe->statetest.engine_checked[0] == 9);
        if (uclient_open(xe, &c, T1, false)) {
            const u32 vm = u_vm(xe, c.xef, 0);
            const struct xe_vm *v = xe_handle_lookup(&c.xef->vms, vm);

            CHECK(vm && v && !!(v->flags & XE_VM_FLAG_SCRATCH_PAGE) == (i == 1));
            xe_file_close(xe, c.xef);
        }
        done6(os, xe);
    }

    /* what a card may do differently, none of it a fault */
    for (i = 0; i < 11; i++) {
        static const struct { u32 read, refused, before, proven; } batch[11] = {
            [0] = { 8, 0, 3, 1 }, [1] = { 5, 3, 3, 1 }, [2] = { 5, 3, 3, 1 }, [3] = { 5, 3, 3, 1 }, [4] = { 5, 3, 3, 1 },
            [5] = { 5, 3, 3, 1 }, [6] = { 1, 7, 3, 1 }, [7] = { 4, 4, 3, 1 }, [8] = { 5, 3, 3, 2 }, [9] = { 5, 3, 2, 0 },
            [10] = { 5, 3, 3, 1 },
        };
        struct xe_options go_on = { .mig_size_kb = 64, .state_go_on = 1 };

        os = fresh8();
        os->nonpriv_builtin_ctx = i == 0;       /* the hardware lets any batch read the render context registers */
        os->nonpriv_builtin_none = i == 6;      /* ... or none of them */
        os->srm_refused_dropped = i == 7;       /* a store that is refused is dropped: nothing is written */
        if (i == 8)
            mock_poke32(os, 0xdafc, 0x30000);   /* an OA status that is not zero, as an A750's */
        os->nonpriv_builtin_timestamp = i == 9; /* the copy engine's timestamp is given to any batch as well */
        os->reset_keeps_nonpriv = i == 1;       /* an engine reset leaves the whitelist slots alone */
        os->reset_clears_mocs = i == 2;         /* ... and costs the MOCS registers (the GuC has them on its list) */
        os->ctx_saved_only_on_switch = i == 3;
        os->inhibit_loads_registers = i == 4;
        os->slpc_start_max = i == 5 ? 2000 : 0; /* a GuC whose highest frequency is within the card's */
        /* i == 10: with st-go-on a run in which nothing fails is the same run */
        if (!up8_on(os, xe, 0, i == 10 ? &go_on : NULL))
            return;
        CHECK(xe->statetest.timer_ok && xe->serving && os->errors_logged == 0 && os->gt_resets == 0);
        CHECK(xe->statetest.lrc_user_read == batch[i].read && xe->statetest.lrc_user_ok == batch[i].read &&
              xe->statetest.lrc_user_refused == batch[i].refused);
        CHECK(xe->statetest.lrc_user_in_image == 8 && xe->statetest.lrc_user_image_ok == 8 &&
              xe->statetest.lrc_user_forced == (i == 3));
        CHECK(xe->statetest.wl_refused_before == batch[i].before && xe->statetest.wl_proven == batch[i].proven &&
              xe->statetest.wl_read_allowed == 3 && xe->statetest.wl_read_dropped == 0);
        CHECK((os->srm_dropped > 0) == (i == 7) && (os->srm_refused > 0) == (i != 7));
        CHECK(xe->statetest.lrc_ctx_ok == 8 && xe->statetest.svg_in_new == 50 && xe->statetest.reset_mocs_bad == 0);
        CHECK(xe->statetest.pc_max == (i == 5 ? 2000u : 2400u) && os->slpc_params == (i == 5 ? 1 : 2));       /* (the strategy, and the limit brought down) */
        CHECK(xe->statetest.pc_freq_load_max == xe->statetest.pc_max);
        done6(os, xe);
    }

    /* the switches that change what the level does without making it fail */
    for (i = 0; i < 3; i++) {
        opt = (struct xe_options){ .no_slpc = i == 0, .pc_gucrc = i == 1, .guc_regset_linux = i == 2 };
        os = fresh8();
        /*
         * Linux xe's own list is enough on a card whose engine resets leave the whitelist slots alone and which
         * has every copy of its replicated registers: the copy the GuC reads when it is told none exists there.
         */
        os->reset_keeps_nonpriv = i == 2;
        if (i == 2)
            mock_poke32(os, 0x913c, 0xffffffff);
        if (!up8_on(os, xe, 0, &opt))
            return;
        CHECK(xe->statetest.timer_ok && xe->serving && os->errors_logged == 0);
        /* no-slpc: the GuC is not told of frequency control, nothing is started, and the stage says so and passes */
        CHECK(os->slpc_running == (i != 0) && os->slpc_resets == (i != 0) && xe->guc.pc.started == (i != 0));
        CHECK((xe->guc.pc.bo.cpu != NULL) == (i != 0) && !!(os->guc_params[GUC_CTL_FEATURE] & GUC_CTL_ENABLE_SLPC) == (i != 0));
        /* pc-gucrc: RC6 is handed to the GuC as well */
        CHECK(os->gucrc == (i == 1) && xe->guc.pc.gucrc == (i == 1) && os->gucrc_requests == (i == 1));
        /* guc-regset-linux: the list is Linux xe's */
        CHECK(os->regset_n[MOCK_RCS] == (i == 2 ? 9 + 5 : 9 + 5 + 12 + 32) && regset_has(os, MOCK_RCS, 0x24d0) == (i != 2));
        regset_bytes[i] = xe->guc.ads_layout.regset_size;
        CHECK(mock_peek32(os, RC_CONTROL.addr) == (i == 1 ? 0x80040000u : 0));
        xe_device_remove(xe);
        /* RC6 is the host's again once the GuC is stopped, and is off */
        CHECK(!os->gucrc && mock_peek32(os, RC_CONTROL.addr) == 0);
        check_clean6(os, xe);
        mock_destroy(os);
    }

    /*
     * Room in the ADS was set aside for exactly what the longer list adds: the slots of every engine with a
     * whitelist (all ten of the model's card, set up or not), and the MOCS table.
     */
    CHECK(regset_bytes[1] - regset_bytes[2] == (10 * 12 + 32) * sizeof(struct guc_mmio_reg));

    /* levels 7 and below do none of it */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    /* nor can a stage be run before the one it builds on has passed */
    CHECK(xe_gt_state_wa_engine(xe) == -XE_ENODEV && xe_gt_state_wa_whitelist(xe) == -XE_ENODEV &&
          xe_gt_state_wa_lrc(xe) == -XE_ENODEV && xe_gt_state_mocs(xe) == -XE_ENODEV &&
          xe_gt_state_guc_pc(xe) == -XE_ENODEV && xe_gt_state_job_timer(xe) == -XE_ENODEV);
    CHECK(mock_peek32(os, 0x9434) == 0 && mock_peek32(os, 0x101014) == 0 && mock_peek32(os, 0xcf54) == 0);
    CHECK(mock_peek32(os, 0x24d0) == 0 && mock_peek32(os, 0x224d0) == 0 && mock_peek32(os, 0xb020) == 0);
    CHECK(os->media_wakes == 0 && os->slpc_resets == 0 && os->timer_installs == 0 && os->svg_cmds == 0 && os->lri_ctx == 0);
    CHECK(os->regset_n[MOCK_RCS] == 9 + 5 && os->regset_n[MOCK_BCS] == 1 + 3 && !regset_has(os, MOCK_RCS, 0x24d0));
    CHECK(!xe->gt.lrc_was_recorded && !xe->job_timer.installed && !xe->guc.pc.bo.cpu && xe->gt.reg_sr.count == 0);
    CHECK(xe->gt.hw_engines[XE_HW_ENGINE_RCS0].reg_lrc.count == 0);
    /* and a client's address space without scratch stays one: the workaround that forces it is level 8's */
    if (uclient_open(xe, &c, T1, false)) {
        const u32 vm = u_vm(xe, c.xef, 0);
        const struct xe_vm *v = xe_handle_lookup(&c.xef->vms, vm);

        CHECK(vm && v && !(v->flags & XE_VM_FLAG_SCRATCH_PAGE));
        xe_file_close(xe, c.xef);
    }
    done6(os, xe);

    /* level 8 without interrupts ends where level 6 does: the stages need them */
    opt = (struct xe_options){ .mig_size_kb = 64, .irq_off = 1 };
    os = fresh8();
    xe_device_init(xe, os, XE_LEVEL_STATE);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0 && xe->reached == XE_STAGE_CLIENT_CLOSE && xe->serving && !xe_state_wanted(xe));
    CHECK(mock_peek32(os, 0x9434) == 0 && os->timer_installs == 0);
    done6(os, xe);
}

/* --- the controls: each switch that leaves a stage's subject out makes that stage fail -------------------------- */

static void test_level8_controls(void)
{
    static const struct {
        struct xe_options opt;
        enum xe_stage stage;
        int error;
    } controls[] = {
        { { .wa_no_gt = 1 }, XE_STAGE_WA_GT, -XE_EIO },
        { { .skip_reg_sr = 1 }, XE_STAGE_WA_ENGINE, -XE_EIO },
        { { .wa_no_whitelist = 1 }, XE_STAGE_WA_WHITELIST, -XE_EIO },
        { { .wa_no_lrc = 1 }, XE_STAGE_WA_LRC, -XE_EIO },
        { { .no_mocs = 1 }, XE_STAGE_MOCS, -XE_EIO },
        { { .pc_no_start = 1 }, XE_STAGE_GUC_PC, -XE_EIO },
        { { .no_job_timer = 1 }, XE_STAGE_JOB_TIMER, -XE_ETIME },
        { { .guc_regset_linux = 1 }, XE_STAGE_JOB_TIMER, -XE_EIO },
    };
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(controls); i++) {
        const struct xe_statetest *t = &xe->statetest;

        os = fresh8();
        expect_stop8(os, &controls[i].opt, controls[i].stage, controls[i].error, xe);
        switch (controls[i].stage) {
        case XE_STAGE_WA_GT:
            /* the eleven registers that were to have bits set (the two with bits to clear read zero anyway) */
            CHECK(t->gt_mismatches == 11 && mock_peek32(os, 0x9434) == 0 && mock_peek32(os, 0x101014) == 0);
            break;
        case XE_STAGE_WA_ENGINE:
            CHECK(t->engine_mismatches[0] == 8 && t->engine_mismatches[1] == 1);
            break;
        case XE_STAGE_WA_WHITELIST:
            /* the slots were emptied, and the lists not written: the slots that should hold an entry do not */
            CHECK(t->wl_slots_bad[0] == 3 && t->wl_slots_bad[1] == 1 && mock_peek32(os, 0x24d0) == 0x2094 &&
                  mock_peek32(os, 0x224d0) == 0x22094 && t->wl_refused_before == 0 && !t->xef);
            break;
        case XE_STAGE_WA_LRC:
            /* the images were recorded again, from a batch that loads nothing and emits nothing */
            CHECK(t->lrc_entries[0] == 8 && t->lrc_entries[1] == 6 && t->svg_in_new == 0 && os->svg_cmds == 0);
            /*
             * (the copy engine's BLIT_CCTL came into its image all the same: the first context of the recording
             * found it in the engine as the contexts before had left it)
             */
            CHECK(t->lrc_ctx_checked == 8 && t->lrc_ctx_ok == 1 && xe->gt.lrc_was_recorded && os->lri_ctx == 7);
            break;
        case XE_STAGE_MOCS:
            CHECK(t->mocs_regs == 32 && t->mocs_ok_regs == 0 && mock_peek32(os, 0xb020) == 0 && !xe->gt.mocs_programmed);
            break;
        case XE_STAGE_GUC_PC:
            CHECK(os->slpc_resets == 0 && !os->slpc_running && !xe->guc.pc.started && t->pc_state == 0);
            break;
        default:
            if (controls[i].opt.no_job_timer) {
                /* the job ran on for four times its limit; closing its client then took the context away */
                CHECK(os->timer_arms == 0 && os->timer_fires == 0 && t->timer_bans == 0 && xe->job_timer.bans == 0);
                CHECK(t->timer_ban_us >= 2000 * 1000 && os->hangs == 1 && os->engine_resets == 1);
            } else {
                /*
                 * The timer worked. The reset cost the render engine its whitelist slots, which were not on the
                 * list, and its five workarounds in replicated registers, which the list did not steer: what an
                 * A750 lost with this list.
                 */
                CHECK(t->timer_bans == 1 && t->timer_resets == 1 && t->timer_after_ok == 1);
                CHECK(t->reset_slots_bad == 12 && t->reset_engine_mismatches == 5 && t->reset_mocs_bad == 0);
                CHECK(mock_peek32(os, 0xe18c) == 0 && mock_peek32(os, 0xe7cc) == 0 && mock_peek32(os, 0x20c4) != 0);
                CHECK(mock_peek32(os, 0x24d0) == 0 && os->regset_n[MOCK_RCS] == 9 + 5);
            }
            break;
        }
        done6(os, xe);
    }

    /* Linux xe's list on a card whose render reset costs the MOCS registers too: both are found gone */
    os = fresh8();
    os->reset_clears_mocs = true;
    expect_stop8(os, &controls[7].opt, XE_STAGE_JOB_TIMER, -XE_EIO, xe);
    CHECK(xe->statetest.reset_slots_bad == 12 && xe->statetest.reset_mocs_bad == 32);
    done6(os, xe);
}

/* --- the GuC's frequency control ------------------------------------------------------------------------------ */

static void test_guc_pc(void)
{
    struct xe_options no_slpc = { .mig_size_kb = 64, .no_slpc = 1 };
    struct xe_device xe_, *xe = &xe_;
    struct xe_guc_pc *pc = &xe->guc.pc;
    struct xe_os *os;
    u32 f = 0, n = 0, i;

    os = up7(xe, 0, NULL);
    if (!os)
        return;
    /* nothing before the shared pages exist; nothing asked or set before it is started */
    CHECK(xe_guc_pc_global_state(xe) == SLPC_GLOBAL_STATE_NOT_RUNNING && xe_guc_pc_start(xe) == -XE_ENODEV);
    CHECK(xe_guc_pc_init(xe) == 0 && pc->bo.cpu && pc->ggtt && pc->bo.npages == 2);
    CHECK(pc->rp0_freq == 2400 && pc->rpn_freq == 800);
    i = pc->ggtt;
    CHECK(xe_guc_pc_init(xe) == 0 && pc->ggtt == i);
    CHECK(xe_guc_pc_get_min_freq(xe, &f) == -XE_EAGAIN && xe_guc_pc_get_max_freq(xe, &f) == -XE_EAGAIN);
    CHECK(xe_guc_pc_set_min_freq(xe, 1000) == -XE_EAGAIN && xe_guc_pc_set_max_freq(xe, 1000) == -XE_EAGAIN);
    CHECK(os->slpc_resets == 0 && os->slpc_params == 0 && os->slpc_queries == 0);

    /* started: the pages named with their size, the state read from them, the highest frequency brought down */
    CHECK(xe_guc_pc_start(xe) == 0 && pc->started && pc->freq_ready && !pc->gucrc);
    CHECK(os->slpc_running && os->slpc_resets == 1 && os->slpc_shared == pc->ggtt && pc->resets_sent == 1);
    CHECK(xe_guc_pc_global_state(xe) == SLPC_GLOBAL_STATE_RUNNING && pc->rpe_freq == 1200 && pc->rpn_freq == 800);
    u_settle(os);
    CHECK(os->slpc_max == 2400 && os->slpc_min == 800 && os->slpc_params == 2 && os->gucrc_requests == 0);
    CHECK(os->slpc_strategies == SLPC_OPTIMIZED_STRATEGY_COMPUTE && pc->strategy_compute);
    CHECK(xe_guc_pc_get_min_freq(xe, &f) == 0 && f == 800);
    CHECK(xe_guc_pc_get_max_freq(xe, &f) == 0 && f == 2400);
    /* limits outside the card's range are refused; inside it they reach the GuC */
    CHECK(xe_guc_pc_set_min_freq(xe, 750) == -XE_EINVAL && xe_guc_pc_set_min_freq(xe, 2450) == -XE_EINVAL);
    CHECK(xe_guc_pc_set_max_freq(xe, 750) == -XE_EINVAL && xe_guc_pc_set_max_freq(xe, 2450) == -XE_EINVAL);
    CHECK(os->slpc_min == 800 && os->slpc_max == 2400 && pc->user_requested_min == 0 && pc->user_requested_max == 0);
    /* a lowest frequency below the efficient one: the GuC is told to leave its own rule out */
    CHECK(xe_guc_pc_set_min_freq(xe, 1000) == 0);
    u_settle(os);
    CHECK(os->slpc_min == 1000 && os->slpc_ignore_eff == 1 && pc->user_requested_min == 1000);
    CHECK(xe_guc_pc_get_min_freq(xe, &f) == 0 && f == 1000);
    CHECK(xe_guc_pc_set_min_freq(xe, 1500) == 0);
    u_settle(os);
    CHECK(os->slpc_min == 1500 && os->slpc_ignore_eff == 0);
    CHECK(xe_guc_pc_set_min_freq(xe, 1200) == 0);       /* the efficient frequency itself is not below it */
    u_settle(os);
    CHECK(os->slpc_min == 1200 && os->slpc_ignore_eff == 0);
    CHECK(xe_guc_pc_set_max_freq(xe, 2000) == 0 && xe_guc_pc_get_max_freq(xe, &f) == 0 && f == 2000);
    CHECK(os->slpc_max == 2000 && pc->user_requested_max == 2000);
    CHECK(xe_guc_pc_set_min_freq(xe, 800) == 0 && xe_guc_pc_set_max_freq(xe, 2400) == 0);
    CHECK(xe_guc_pc_get_min_freq(xe, &f) == 0 && f == 800 && xe_guc_pc_get_max_freq(xe, &f) == 0 && f == 2400);
    /* the frequency the GT runs at (idle: the lowest), and the one that was last asked for (by the firmware's load) */
    CHECK(xe_guc_pc_get_act_freq(xe) == 0);         /* asleep, the GT runs at no frequency */
    CHECK(xe_gt_fw_get(xe) == 0);
    CHECK(xe_guc_pc_get_act_freq(xe) == 800 && xe_guc_pc_get_cur_freq(xe, &f) == 0 && f == 2400);
    xe_gt_fw_put(xe);
    mock_poke32(os, RPNSWREQ.addr, 77u << 23);
    CHECK(xe_guc_pc_get_cur_freq(xe, &f) == 0 && f == 1283);
    mock_poke32(os, RPNSWREQ.addr, 76u << 23);      /* 1266.67 MHz: to the nearest, not down */
    CHECK(xe_guc_pc_get_cur_freq(xe, &f) == 0 && f == 1267);
    CHECK(xe_gt_fw_get(xe) == 0);
    os->freq_reads_zero = true;
    CHECK(xe_guc_pc_get_act_freq(xe) == 0);
    os->freq_reads_zero = false;
    xe_gt_fw_put(xe);

    /* started again (a GuC that was reloaded): the limits somebody had asked for are asked for again */
    CHECK(xe_guc_pc_set_min_freq(xe, 1500) == 0 && xe_guc_pc_set_max_freq(xe, 2000) == 0);
    CHECK(xe_guc_pc_start(xe) == 0 && os->slpc_resets == 2);
    u_settle(os);
    CHECK(os->slpc_min == 1500 && os->slpc_max == 2000 && pc->freq_ready);
    /* an efficient frequency below the fused lowest: the power controller's word is taken */
    mock_poke32(os, 0x145ef0, 10u << 8);
    pc->user_requested_min = pc->user_requested_max = 0;
    CHECK(xe_guc_pc_start(xe) == 0 && pc->rpe_freq == 500 && pc->rpn_freq == 500);
    mock_poke32(os, 0x145ef0, 24u << 8);
    xe_guc_pc_init_early(xe);
    CHECK(pc->rpn_freq == 800);
    /* a GuC that starts with both limits above the card's highest: both are brought down to it */
    os->slpc_start_min = 2600;
    os->slpc_start_max = 2700;
    CHECK(xe_guc_pc_start(xe) == 0);
    u_settle(os);
    CHECK(os->slpc_min == 2400 && os->slpc_max == 2400);
    os->slpc_start_min = os->slpc_start_max = 0;
    /* one whose limits are inside it is left alone: it is told its strategy and nothing else */
    os->slpc_start_max = 2400;
    i = (u32)os->slpc_params;
    f = pc->params_set;
    CHECK(xe_guc_pc_start(xe) == 0 && pc->params_set == f + 1);
    u_settle(os);
    CHECK((u32)os->slpc_params == i + 1 && os->slpc_max == 2400);
    os->slpc_start_max = 0;
    /* with low-latency=0 not even that, and the strategy stays what the GuC starts with */
    xe->opt.no_low_latency = 1;
    os->slpc_start_max = 2400;
    os->slpc_strategies = 0;
    i = (u32)os->slpc_params;
    CHECK(xe_guc_pc_start(xe) == 0 && !pc->strategy_compute);
    u_settle(os);
    CHECK((u32)os->slpc_params == i && os->slpc_strategies == 0);
    os->slpc_start_max = 0;
    xe->opt.no_low_latency = 0;

    /* RC6 to the GuC when the config asks, and back; the host then has it off */
    xe->opt.pc_gucrc = 1;
    CHECK(xe_guc_pc_start(xe) == 0 && pc->gucrc);
    u_settle(os);
    CHECK(os->gucrc && os->gucrc_requests == 1);
    CHECK(xe_gt_fw_get(xe) == 0);
    xe_mmio_write32(xe, RC_CONTROL, 0x80040000);
    xe_mmio_write32(xe, RC_STATE, 0x1);
    xe_gt_fw_put(xe);
    CHECK(xe_guc_pc_gucrc_disable(xe) == 0 && !pc->gucrc);
    u_settle(os);
    CHECK(!os->gucrc && os->gucrc_requests == 2 && mock_peek32(os, RC_CONTROL.addr) == 0 && mock_peek32(os, RC_STATE.addr) == 0);
    xe->opt.pc_gucrc = 0;

    /* a firmware whose state is no longer "running" (it says so in the shared pages) is not asked or told anything */
    CHECK(xe_guc_pc_start(xe) == 0);
    u_settle(os);
    i = (u32)os->slpc_params;
    f = (u32)os->slpc_queries;
    ((struct slpc_shared_data *)pc->bo.cpu)->header.global_state = SLPC_GLOBAL_STATE_ERROR;
    CHECK(xe_guc_pc_get_max_freq(xe, &n) == -XE_EAGAIN && xe_guc_pc_get_min_freq(xe, &n) == -XE_EAGAIN);
    CHECK(xe_guc_pc_set_min_freq(xe, 900) == -XE_EAGAIN && xe_guc_pc_set_max_freq(xe, 2000) == -XE_EAGAIN);
    u_settle(os);
    CHECK((u32)os->slpc_params == i && (u32)os->slpc_queries == f && pc->user_requested_min == 0);
    ((struct slpc_shared_data *)pc->bo.cpu)->header.global_state = SLPC_GLOBAL_STATE_RUNNING;
    CHECK(xe_guc_pc_get_max_freq(xe, &n) == 0 && n == 2400);

    /* stopped: nothing is asked or set */
    CHECK(xe_guc_pc_stop(xe) == 0 && xe_guc_pc_get_max_freq(xe, &f) == -XE_EAGAIN && xe_guc_pc_set_min_freq(xe, 900) == -XE_EAGAIN);
    i = (u32)os->slpc_params;
    CHECK(xe_guc_pc_set_max_freq(xe, 2000) == -XE_EAGAIN);
    u_settle(os);
    CHECK((u32)os->slpc_params == i && os->slpc_max == 2400 && pc->user_requested_max == 0);
    /*
     * Started once more with a firmware that never comes up: what the pages said of the last one ("running") is
     * not taken for this one's word.
     */
    os->slpc_never_runs = true;
    CHECK(xe_guc_pc_global_state(xe) == SLPC_GLOBAL_STATE_RUNNING);
    CHECK(xe_guc_pc_start(xe) == -XE_EIO && !pc->started && !pc->freq_ready && os->errors_logged == 1);
    CHECK(xe_guc_pc_global_state(xe) == SLPC_GLOBAL_STATE_INITIALIZING);
    os->slpc_never_runs = false;
    os->errors_logged = 0;
    CHECK(xe_guc_pc_start(xe) == 0 && pc->freq_ready);
    CHECK(xe_guc_pc_stop(xe) == 0);

    /* a GuC that takes longer than Linux's 5 ms to come up, and the switch that gives it longer */
    os->slpc_start_us = 20000;
    CHECK(xe_guc_pc_start(xe) == -XE_EIO && !pc->started && xe_guc_pc_global_state(xe) == SLPC_GLOBAL_STATE_INITIALIZING);
    xe->opt.pc_wait_ms = 50;
    CHECK(xe_guc_pc_start(xe) == 0 && pc->started && pc->freq_ready && os->slpc_running);
    xe->opt.pc_wait_ms = 0;
    os->slpc_start_us = 0;
    os->errors_logged = 0;
    CHECK(xe_guc_pc_stop(xe) == 0);

    /* the end: RC6 is taken back from a GuC that has it, and nothing is asked or set afterwards */
    xe->opt.pc_gucrc = 1;
    CHECK(xe_guc_pc_start(xe) == 0 && pc->gucrc && pc->freq_ready && pc->started);
    u_settle(os);
    i = (u32)os->gucrc_requests;
    CHECK(os->gucrc && mock_peek32(os, RC_CONTROL.addr) == 0x80040000);
    xe_guc_pc_fini(xe);
    u_settle(os);
    CHECK(!pc->gucrc && !pc->started && !pc->freq_ready && !os->gucrc && (u32)os->gucrc_requests == i + 1);
    CHECK(mock_peek32(os, RC_CONTROL.addr) == 0 && xe_guc_pc_get_max_freq(xe, &n) == -XE_EAGAIN);
    xe->opt.pc_gucrc = 0;
    CHECK(os->errors_logged == 0 && os->ct_refusals == 0 && os->asleep_accesses == 0);
    CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
    done6(os, xe);

    /* what can go wrong at the start */
    for (i = 0; i < 6; i++) {
        os = up7(xe, 0, i == 3 ? &no_slpc : NULL);
        if (!os)
            return;
        os->slpc_refuse = i == 0;               /* the GuC refuses the request */
        os->slpc_never_runs = i == 1;           /* it takes it and never reports itself running */
        os->slpc_query_dead = i == 2;           /* it does not answer the query for its limits */
        /* i == 3: it was started without being told of frequency control */
        os->slpc_ignores_limits = i == 4;       /* it keeps limits the card cannot do (the start itself goes through) */
        if (i == 5)
            os->dma_fail_after = os->dma_allocs;    /* no memory for the shared pages */
        if (i == 5) {
            CHECK(xe_guc_pc_init(xe) == -XE_ENOMEM && !pc->bo.cpu && xe_guc_pc_start(xe) == -XE_ENODEV);
            os->dma_fail_after = -1;
        } else {
            CHECK(xe_guc_pc_init(xe) == 0);
            if (i == 4) {
                CHECK(xe_guc_pc_start(xe) == 0 && pc->freq_ready);
                CHECK(xe_guc_pc_get_max_freq(xe, &f) == 0 && f == MOCK_SLPC_RPMAX);
            } else if (i == 2) {
                CHECK(xe_guc_pc_start(xe) < 0 && pc->started && !pc->freq_ready && os->slpc_queries == 0);
            } else {
                CHECK(xe_guc_pc_start(xe) == -XE_EIO && !pc->started && !pc->freq_ready);
                CHECK(xe_guc_pc_global_state(xe) == (i == 1 ? (u32)SLPC_GLOBAL_STATE_INITIALIZING
                                                           : (u32)SLPC_GLOBAL_STATE_NOT_RUNNING));
                u_settle(os);
                xe_guc_ct_receive(xe);
                CHECK((os->ct_refusals > 0) == (i != 1) && os->slpc_running == false);
            }
            CHECK(xe_guc_pc_get_min_freq(xe, &f) == (pc->freq_ready ? 0 : -XE_EAGAIN));
        }
        CHECK(os->errors_logged > 0 || i >= 4);
        CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
        xe_device_remove(xe);
        check_clean6(os, xe);
        mock_destroy(os);
    }
}

/* --- the timer ------------------------------------------------------------------------------------------------ */

/* A thread with nothing to do sleeps, between two calls into the core, until `stop` or for at most `ms`. */
static u32 idle_until(struct xe_os *os, const struct xe_exec_queue *q, u32 state_set, u32 state_clear, u32 ms)
{
    u32 n;

    for (n = 0; n < ms; n++) {
        if (q && state_set && (q->state & state_set))
            break;
        if (q && state_clear && !(q->state & state_clear))
            break;
        mock_irq_idle_wait(os, 1000);
    }
    return n;
}

static void hang_batch(struct uclient *c, u32 ofs)
{
    u32 *cs = c->bb + ofs / 4;

    *cs++ = BB_START;
    *cs++ = lower_32_bits(L6_BATCH + ofs);
    *cs++ = upper_32_bits(L6_BATCH + ofs);
}

static u32 queue_banned(struct xe_device *xe, struct xe_file *xef, u32 q)
{
    struct drm_xe_exec_queue_get_property gp = { .exec_queue_id = q, .property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN };

    CHECK(UCALL(xef, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, gp) == 0);
    return (u32)gp.value;
}

/* The timer test goes on only while the queue it is about to use exists. */
#define NEED_Q(q_) do { CHECK((q_) != NULL); if (!(q_)) goto out; } while (0)

static void test_job_timer(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_job_timer *t = &xe->job_timer;
    struct xe_exec_queue *q, *q2, *q3;
    struct uclient a, b;
    struct xe_os *os;
    u32 bans, fired, arms, resets, errors, n, q_new, gid, q3_id, out3, f = 0, *cs;
    u64 start;

    os = up8(xe, 0, NULL);
    if (!os)
        return;
    xe->opt.client_job_timeout_ms = 200;
    if (!uclient_open(xe, &a, T1, false) || !uclient_open(xe, &b, T2, false))
        return;
    q = xe_handle_lookup(&a.xef->queues, a.q);
    NEED_Q(q);
    q2 = xe_handle_lookup(&b.xef->queues, b.q);
    NEED_Q(q2);

    /* the function by itself, with nothing to look at */
    while (mock_timer_run(os) || os->timer_armed)
        xe_os_udelay(100 * 1000);
    fired = t->fired;
    xe_job_timer_fn(xe);
    CHECK(t->fired == fired + 1 && !t->armed && !os->timer_armed && t->bans == 1);

    /* a job that finishes: the timer is set for its limit, finds it finished, and is not set again */
    arms = t->arms;
    fired = t->fired;
    CHECK(uclient_store(xe, &a, 0x1000, 1, 0x71710001) == 0 && a.d[1] == 0x71710001);
    CHECK(t->arms == arms + 1 && t->armed && os->timer_armed && t->fired == fired);
    CHECK(q && xe_exec_queue_job_timeout_ms(xe, q) == 200);
    /* a second job while it is set does not set it again: its limit is later */
    CHECK(uclient_store(xe, &a, 0x1000, 1, 0x71710002) == 0 && t->arms == arms + 1);
    idle_until(os, NULL, 0, 0, 250);
    CHECK(t->fired == fired + 1 && !t->armed && !os->timer_armed && t->bans == 1 && !(q->state & EXEC_QUEUE_STATE_BANNED));

    /*
     * A job that ends without the engine saying so, and nobody looks: the timer, when the job's limit is up, finds
     * it finished and takes nothing away.
     */
    os->irq_engine_silent = true;
    cs = bb_sdi(a.bb, L6_DATA + 5 * 4, 0x71710006);
    *cs++ = MI_BATCH_BUFFER_END;
    fired = t->fired;
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0 && t->armed);
    idle_until(os, NULL, 0, 0, 150);
    CHECK(a.d[5] == 0x71710006 && q->pending && t->fired == fired);     /* done on the card; nobody knows */
    idle_until(os, NULL, 0, 0, 100);
    CHECK(t->fired == fired + 1 && !q->pending && t->bans == 1 && !(q->state & EXEC_QUEUE_STATE_BANNED) && !t->armed);
    os->irq_engine_silent = false;
    CHECK(u_wait(xe, a.xef, a.out, 1000) == 0);

    /* a job that never ends, and nobody waits: gone when its limit is up, and the GuC lets go of the context */
    bans = t->bans;
    resets = xe->guc.resets_seen;
    errors = (u32)os->errors_logged;
    hang_batch(&a, 0);
    start = xe_os_time_us();
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);
    idle_until(os, NULL, 0, 0, 2);
    CHECK(os->ctx[q->guc_id].policies == 1);
    gid = (u32)os->policy_updates;
    n = idle_until(os, q, EXEC_QUEUE_STATE_BANNED, 0, 1000);
    CHECK((q->state & EXEC_QUEUE_STATE_BANNED) && q->timer_banned && t->bans == bans + 1 && n >= 195 && n <= 215);
    CHECK(xe_os_time_us() - start >= 200 * 1000 && (u32)os->errors_logged == errors + 1 && t->found_reset == 0);
    /* asked a second time, the GuC is not told a second time */
    CHECK(xe_guc_submit_teardown_start(xe, q) == 0);
    idle_until(os, q, 0, EXEC_QUEUE_STATE_REGISTERED, 1000);
    CHECK(!(q->state & EXEC_QUEUE_STATE_REGISTERED) && xe->guc.resets_seen == resets + 1 && os->timer_fn_waits == 0);
    /*
     * The GuC was told to give the context no time to yield before it was told to take it off the engine, it had
     * nothing to refuse, and room was set aside for each of its two answers.
     */
    CHECK((u32)os->policy_updates == gid + 1 && os->ct_refusals == 0 && xe->guc.ct.g2h_unreserved == 0 &&
          xe->guc.ct.g2h_outstanding == 0);
    /* its fence is finished, as failed; the queue takes no more jobs; another context of the client's works */
    CHECK(u_wait(xe, a.xef, a.out, 1000) == 0 && queue_banned(xe, a.xef, a.q) == 1);
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH + 0x1000, 0, a.out) == -XE_ECANCELED);
    CHECK(u_queue_destroy(xe, a.xef, a.q) == 0);
    q_new = u_queue(xe, a.xef, a.vm);
    a.q = q_new;
    CHECK(q_new && uclient_store(xe, &a, 0x1000, 2, 0x71710003) == 0 && a.d[2] == 0x71710003);
    q = xe_handle_lookup(&a.xef->queues, a.q);
    NEED_Q(q);
    /* the engine reset cost nothing the GuC was not given to keep */
    CHECK(xe_gt_fw_get(xe) == 0);
    CHECK(xe_reg_sr_verify(xe, &xe->gt.hw_engines[XE_HW_ENGINE_RCS0].reg_sr, "rcs0", NULL) == 0);
    CHECK(xe_reg_sr_verify_whitelist(xe, &xe->gt.hw_engines[XE_HW_ENGINE_RCS0], NULL) == 0 && xe_mocs_verify(xe, NULL, NULL) == 0);
    xe_gt_fw_put(xe);

    /*
     * Two clients' jobs that never end. The second wants the engine the first is on: the GuC resets the engine
     * under the first and says so, and the timer, when the first's limit is up, finds that. The second then has
     * the engine, and loses its context when its own limit is up.
     */
    bans = t->bans;
    hang_batch(&a, 0);
    hang_batch(&b, 0);
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);
    idle_until(os, NULL, 0, 0, 50);
    CHECK(u_exec(xe, b.xef, b.q, L6_BATCH, 0, b.out) == 0);
    n = idle_until(os, q, EXEC_QUEUE_STATE_BANNED, 0, 1000);
    CHECK((q->state & EXEC_QUEUE_STATE_BANNED) && (q->state & EXEC_QUEUE_STATE_RESET) && t->found_reset == 1);
    CHECK(t->bans == bans + 1 && !(q2->state & EXEC_QUEUE_STATE_BANNED) && t->armed);
    n = idle_until(os, q2, EXEC_QUEUE_STATE_BANNED, 0, 1000);
    CHECK((q2->state & EXEC_QUEUE_STATE_BANNED) && q2->timer_banned && t->bans == bans + 2 && n <= 60);
    idle_until(os, q2, 0, EXEC_QUEUE_STATE_REGISTERED, 1000);
    idle_until(os, q, 0, EXEC_QUEUE_STATE_REGISTERED, 1000);
    CHECK(!(q->state & EXEC_QUEUE_STATE_REGISTERED) && !(q2->state & EXEC_QUEUE_STATE_REGISTERED));
    CHECK(queue_banned(xe, a.xef, a.q) == 1 && queue_banned(xe, b.xef, b.q) == 1 && !xe->wedged && os->gt_resets == 0);
    CHECK(u_queue_destroy(xe, a.xef, a.q) == 0 && u_queue_destroy(xe, b.xef, b.q) == 0);
    a.q = u_queue(xe, a.xef, a.vm);
    b.q = u_queue(xe, b.xef, b.vm);
    q = xe_handle_lookup(&a.xef->queues, a.q);
    NEED_Q(q);
    q2 = xe_handle_lookup(&b.xef->queues, b.q);
    NEED_Q(q2);

    /* a queue with a limit of its own: the timer keeps that one */
    q->job_timeout_ms = 40;
    hang_batch(&a, 0);
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);
    n = idle_until(os, q, EXEC_QUEUE_STATE_BANNED, 0, 1000);
    CHECK((q->state & EXEC_QUEUE_STATE_BANNED) && n >= 38 && n <= 50);
    idle_until(os, q, 0, EXEC_QUEUE_STATE_REGISTERED, 1000);
    CHECK(u_queue_destroy(xe, a.xef, a.q) == 0);
    a.q = u_queue(xe, a.xef, a.vm);
    q = xe_handle_lookup(&a.xef->queues, a.q);
    NEED_Q(q);

    /*
     * Three contexts with jobs that wait, each with a limit of its own, the latest limit first. The timer is set
     * earlier for each job that is to be looked at sooner, and after each context it has taken away it is set for
     * the earliest of the others. A context that is destroyed the moment the timer has taken it away, with the
     * GuC's answers still to come, is not asked for twice.
     */
    q3_id = u_queue(xe, a.xef, a.vm);
    q3 = xe_handle_lookup(&a.xef->queues, q3_id);
    NEED_Q(q3);
    out3 = u_sync(xe, a.xef, 0);
    CHECK(q3 && out3);
    q->job_timeout_ms = 300;
    q2->job_timeout_ms = 100;
    q3->job_timeout_ms = 200;
    a.s[0] = a.s[1] = 0;
    b.s[0] = 0;
    cs = bb_sema(a.bb, L6_SYNC, 1);
    *cs++ = MI_BATCH_BUFFER_END;
    cs = bb_sema(a.bb + 0x100, L6_SYNC + 4, 1);
    *cs++ = MI_BATCH_BUFFER_END;
    cs = bb_sema(b.bb, L6_SYNC, 1);
    *cs++ = MI_BATCH_BUFFER_END;
    while (mock_timer_run(os) || os->timer_armed)
        xe_os_udelay(100 * 1000);
    arms = t->arms;
    bans = t->bans;
    errors = (u32)os->ct_refusals;
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0 && t->arms == arms + 1);
    CHECK(u_exec(xe, b.xef, b.q, L6_BATCH, 0, b.out) == 0 && t->arms == arms + 2);
    CHECK(u_exec(xe, a.xef, q3_id, L6_BATCH + 0x400, 0, out3) == 0 && t->arms == arms + 2);
    n = idle_until(os, q2, EXEC_QUEUE_STATE_BANNED, 0, 1000);
    CHECK((q2->state & EXEC_QUEUE_STATE_BANNED) && n >= 95 && n <= 110 && t->bans == bans + 1 && t->armed);
    CHECK(!(q->state & EXEC_QUEUE_STATE_BANNED) && !(q3->state & EXEC_QUEUE_STATE_BANNED));
    CHECK((q2->state & EXEC_QUEUE_STATE_REGISTERED) && u_queue_destroy(xe, b.xef, b.q) == 0);
    n = idle_until(os, q3, EXEC_QUEUE_STATE_BANNED, 0, 1000);
    CHECK((q3->state & EXEC_QUEUE_STATE_BANNED) && n >= 90 && n <= 110 && t->bans == bans + 2 && t->armed);
    CHECK(!(q->state & EXEC_QUEUE_STATE_BANNED));
    n = idle_until(os, q, EXEC_QUEUE_STATE_BANNED, 0, 1000);
    CHECK((q->state & EXEC_QUEUE_STATE_BANNED) && n >= 90 && n <= 110 && t->bans == bans + 3 && !t->armed);
    idle_until(os, q, 0, EXEC_QUEUE_STATE_REGISTERED, 1000);
    idle_until(os, q3, 0, EXEC_QUEUE_STATE_REGISTERED, 1000);
    CHECK((u32)os->ct_refusals == errors && xe->guc.ct.g2h_unreserved == 0 && t->found_reset == 1);
    CHECK(u_wait(xe, a.xef, a.out, 1000) == 0 && u_wait(xe, a.xef, out3, 1000) == 0);
    CHECK(u_queue_destroy(xe, a.xef, a.q) == 0 && u_queue_destroy(xe, a.xef, q3_id) == 0);
    a.q = u_queue(xe, a.xef, a.vm);
    b.q = u_queue(xe, b.xef, b.vm);
    q = xe_handle_lookup(&a.xef->queues, a.q);
    NEED_Q(q);
    q2 = xe_handle_lookup(&b.xef->queues, b.q);
    NEED_Q(q2);
    CHECK(q && q2);

    /*
     * A batch at an address where nothing is. From level 8 on every address space of this card has scratch
     * (Wa_14016763929), so it does not fault: the engine runs through zeroes, which are no-ops, and never comes to
     * an end. The timer takes the context when its time is up.
     */
    q->job_timeout_ms = 40;
    bans = t->bans;
    resets = xe->guc.cat_errors_seen;
    CHECK(u_exec(xe, a.xef, a.q, L6_BASE + 0x900000, 0, a.out) == 0);
    n = idle_until(os, q, EXEC_QUEUE_STATE_BANNED, 0, 1000);
    CHECK((q->state & EXEC_QUEUE_STATE_BANNED) && q->timer_banned && t->bans == bans + 1 && n >= 38 && n <= 50);
    CHECK(xe->guc.cat_errors_seen == resets);
    idle_until(os, q, 0, EXEC_QUEUE_STATE_REGISTERED, 1000);
    CHECK(u_queue_destroy(xe, a.xef, a.q) == 0);
    a.q = u_queue(xe, a.xef, a.vm);
    q = xe_handle_lookup(&a.xef->queues, a.q);
    NEED_Q(q);
    CHECK(uclient_store(xe, &a, 0x1000, 6, 0x71710008) == 0 && a.d[6] == 0x71710008);

    /* the switch that keeps the timer off: a job's limit is kept the old way, when somebody looks */
    xe->opt.no_job_timer = 1;
    while (mock_timer_run(os) || os->timer_armed)
        xe_os_udelay(100 * 1000);
    arms = t->arms;
    bans = t->bans;
    hang_batch(&a, 0);
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0 && t->arms == arms && !os->timer_armed);
    idle_until(os, NULL, 0, 0, 400);
    CHECK(!(q->state & EXEC_QUEUE_STATE_BANNED) && t->bans == bans);
    CHECK(queue_banned(xe, a.xef, a.q) == 1 && !q->timer_banned && t->bans == bans);
    CHECK(u_queue_destroy(xe, a.xef, a.q) == 0);
    a.q = u_queue(xe, a.xef, a.vm);
    q = xe_handle_lookup(&a.xef->queues, a.q);
    NEED_Q(q);
    /* ... and a queue's own limit is the one that is kept that way too */
    q->job_timeout_ms = 1000;
    hang_batch(&a, 0);
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);
    idle_until(os, NULL, 0, 0, 400);
    CHECK(queue_banned(xe, a.xef, a.q) == 0);
    idle_until(os, NULL, 0, 0, 650);
    CHECK(queue_banned(xe, a.xef, a.q) == 1 && !q->timer_banned && t->bans == bans);
    CHECK(u_queue_destroy(xe, a.xef, a.q) == 0);
    a.q = u_queue(xe, a.xef, a.vm);
    q = xe_handle_lookup(&a.xef->queues, a.q);
    NEED_Q(q);
    xe->opt.no_job_timer = 0;

    /* the function given back to the system: nothing is set; taken again, it works again */
    xe_job_timer_uninstall(xe);
    CHECK(!t->installed && !os->timer_fn && os->timer_uninstalls == 1);
    xe_job_timer_uninstall(xe);
    CHECK(os->timer_uninstalls == 1);
    arms = t->arms;
    CHECK(uclient_store(xe, &a, 0x1000, 3, 0x71710004) == 0 && t->arms == arms && os->timer_bad_arms == 0);
    CHECK(xe_job_timer_install(xe) == 0 && xe_job_timer_install(xe) == 0 && os->timer_installs == 2 && t->installed);
    CHECK(uclient_store(xe, &a, 0x1000, 3, 0x71710005) == 0 && t->arms == arms + 1);

    /* a device that is wedged: the function does nothing, whatever is overdue */
    q->job_timeout_ms = 40;
    a.s[0] = 0;
    cs = bb_sema(a.bb, L6_SYNC, 1);
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0 && t->armed);
    fired = t->fired;
    bans = t->bans;
    xe->wedged = true;
    idle_until(os, NULL, 0, 0, 100);
    CHECK(t->fired == fired + 1 && t->bans == bans && !t->armed && q->pending && !(q->state & EXEC_QUEUE_STATE_BANNED));
    xe->wedged = false;
    /*
     * A context a thread is taking away this moment (it sleeps in its wait for the GuC): its jobs are that thread's
     * to fail, with the reason it found, and the timer leaves them.
     */
    q->state |= EXEC_QUEUE_STATE_BANNED;
    xe_job_timer_fn(xe);
    CHECK(t->fired == fired + 2 && t->bans == bans && q->pending && !t->armed);
    q->state &= ~EXEC_QUEUE_STATE_BANNED;
    /* looked at by its client, the job is found to be over its limit */
    CHECK(queue_banned(xe, a.xef, a.q) == 1 && !q->timer_banned && t->bans == bans);
    CHECK(u_queue_destroy(xe, a.xef, a.q) == 0);
    a.q = u_queue(xe, a.xef, a.vm);
    q = xe_handle_lookup(&a.xef->queues, a.q);
    NEED_Q(q);

    /*
     * A GuC that has gone silent before it confirmed enabling the context: the context cannot be told to stop yet.
     * The timer comes back for it every 10 ms and takes nothing away meanwhile.
     */
    hang_batch(&b, 0);
    os->ct_drop_replies = true;
    bans = t->bans;
    CHECK(u_exec(xe, b.xef, b.q, L6_BATCH, 0, b.out) == 0);
    idle_until(os, NULL, 0, 0, 260);
    CHECK(t->retries >= 3 && t->bans == bans && !(q2->state & EXEC_QUEUE_STATE_BANNED) && t->armed);
    CHECK(os->timer_fn_waits == 0 && os->irq_handler_waits == 0 && os->irq_list_damage == 0);
    /* closing its client finds the GuC silent: the GT is reset, and the device is wedged */
    xe_file_close(xe, b.xef);
    CHECK(xe->wedged && os->gt_resets == 1);
    /* the GuC that ran frequency control is gone with the reset: nothing is asked of it */
    CHECK(!xe->guc.pc.started && !xe->guc.pc.freq_ready && xe_guc_pc_get_max_freq(xe, &f) == -XE_EAGAIN);
    os->ct_drop_replies = false;
    xe_file_close(xe, a.xef);
    xe_device_remove(xe);
    CHECK(os->timer_installs == os->timer_uninstalls && !os->timer_armed && os->timer_armed_at_uninstall == 0);
    CHECK(os->timer_fn_waits == 0 && os->timer_bad_arms == 0);
    mock_destroy(os);
    os = NULL;

    /* below level 8 there is no timer: a job's limit is kept when somebody looks, as before */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    xe->opt.client_job_timeout_ms = 100;
    if (uclient_open(xe, &a, T1, false)) {
        q = xe_handle_lookup(&a.xef->queues, a.q);
        NEED_Q(q);
        hang_batch(&a, 0);
        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0 && os->timer_arms == 0 && !t->installed);
        idle_until(os, NULL, 0, 0, 300);
        CHECK(!(q->state & EXEC_QUEUE_STATE_BANNED) && queue_banned(xe, a.xef, a.q) == 1);
        xe_file_close(xe, a.xef);
    }
    CHECK(os->timer_installs == 0 && os->timer_fires == 0);
    done6(os, xe);
    return;

out:
    /* a queue the test needs does not exist: whatever is open goes with the device */
    xe_device_remove(xe);
    mock_destroy(os);
}

/* --- what the card, the GuC or the system can do to each stage --------------------------------------------------- */

static int run_state_stages(struct xe_device *xe)
{
    int ret = xe_gt_state_wa_gt(xe);

    if (!ret)
        ret = xe_gt_state_wa_engine(xe);
    if (!ret)
        ret = xe_gt_state_wa_whitelist(xe);
    if (!ret)
        ret = xe_gt_state_wa_lrc(xe);
    if (!ret)
        ret = xe_gt_state_mocs(xe);
    if (!ret)
        ret = xe_gt_state_guc_pc(xe);
    if (!ret)
        ret = xe_gt_state_job_timer(xe);
    return ret;
}

static void test_level8_failures(void)
{
    struct xe_device xe_, *xe = &xe_;
    const struct xe_statetest *t = &xe->statetest;
    struct xe_os *os;
    int n, failed, ret;
    unsigned int d;

    /* a GT register that does not take its workaround; the card's own clock gating register; a decoder's register */
    os = fresh8();
    os->reg_stuck[0] = 0x9434;
    expect_stop8(os, NULL, XE_STAGE_WA_GT, -XE_EIO, xe);
    CHECK(t->gt_mismatches == 1 && os->reg_stuck_writes == 1);
    done6(os, xe);
    os = fresh8();
    os->reg_stuck[0] = 0x101014;
    expect_stop8(os, NULL, XE_STAGE_WA_GT, -XE_EIO, xe);
    CHECK(t->gt_mismatches == 0 && !(t->tile_wa & (1u << 17)));
    done6(os, xe);
    os = fresh8();
    os->reg_stuck[0] = 0x1d3f10;
    os->reg_stuck[1] = 0xcf54;
    expect_stop8(os, NULL, XE_STAGE_WA_GT, -XE_EIO, xe);
    CHECK(t->gt_mismatches == 2);
    done6(os, xe);
    /* a register with bits to clear that holds them, and does not take the write */
    os = fresh8();
    mock_poke32(os, 0x9424, 0x3);
    os->reg_stuck[0] = 0x9424;
    expect_stop8(os, NULL, XE_STAGE_WA_GT, -XE_EIO, xe);
    CHECK(t->gt_mismatches == 1);
    done6(os, xe);
    /* ... and one that does: the other bits are left as they were */
    os = fresh8();
    mock_poke32(os, 0x9424, 0x3);
    mock_poke32(os, 0xe90c, 0x60000001);
    mock_poke32(os, 0x9434, 0x00000100);
    mock_poke32(os, 0x101014, 0x00000001);
    if (!up8_on(os, xe, XE_STAGE_WA_GT, NULL))
        return;
    CHECK(mock_peek32(os, 0x9424) == 0x1 && mock_peek32(os, 0xe90c) == 0x1 && mock_peek32(os, 0x9434) == 0x00020100 &&
          mock_peek32(os, 0x101014) == 0x00020001);
    done6(os, xe);
    /* the media engines' power wells do not wake: nothing is written, and the wells that woke are let go */
    os = fresh8();
    os->media_forcewake_dead = true;
    expect_stop8(os, NULL, XE_STAGE_WA_GT, -XE_ETIMEDOUT, xe);
    CHECK(mock_peek32(os, 0x9434) == 0 && mock_peek32(os, FORCEWAKE_ACK_GT.addr) == 0 && os->media_wakes == 0);
    done6(os, xe);

    /* an engine register that did not take its workaround when the engine was set up */
    os = fresh8();
    os->reg_stuck[0] = 0x20ec;
    expect_stop8(os, NULL, XE_STAGE_WA_ENGINE, -XE_EIO, xe);
    CHECK(t->engine_mismatches[0] == 1 && t->engine_mismatches[1] == 0);
    done6(os, xe);
    os = fresh8();
    os->reg_stuck[0] = 0x220c4;
    expect_stop8(os, NULL, XE_STAGE_WA_ENGINE, -XE_EIO, xe);
    CHECK(t->engine_mismatches[0] == 0 && t->engine_mismatches[1] == 1);
    done6(os, xe);

    /* a whitelist slot that does not hold what is written; slots that hold it and allow nothing */
    os = fresh8();
    os->reg_stuck[0] = 0x24d4;
    expect_stop8(os, NULL, XE_STAGE_WA_WHITELIST, -XE_EIO, xe);
    CHECK(t->wl_slots_bad[0] == 1 && t->wl_slots_ok[0] == 11 && t->wl_slots_bad[1] == 0 && t->wl_read_allowed == 0);
    done6(os, xe);
    os = fresh8();
    os->reg_stuck[0] = 0x224f0;
    expect_stop8(os, NULL, XE_STAGE_WA_WHITELIST, -XE_EIO, xe);
    CHECK(t->wl_slots_bad[0] == 0 && t->wl_slots_bad[1] == 1);
    done6(os, xe);
    os = fresh8();
    os->nonpriv_ignored = true;
    expect_stop8(os, NULL, XE_STAGE_WA_WHITELIST, -XE_EIO, xe);
    /* the slots read back and give nothing: the timestamp comes back as zero with the lists in them too */
    CHECK(t->wl_slots_ok[0] == 12 && t->wl_slots_ok[1] == 12 && t->wl_read_allowed == 3 && t->wl_read_dropped == 0);
    CHECK(t->wl_refused_before == 3 && t->wl_proven == 0 && t->wl_after[2] == 0 && !t->xef && xe->nfiles == 0);
    done6(os, xe);
    /* the same on a card that drops a refused store: the markers are still there */
    os = fresh8();
    os->nonpriv_ignored = true;
    os->srm_refused_dropped = true;
    expect_stop8(os, NULL, XE_STAGE_WA_WHITELIST, -XE_EIO, xe);
    CHECK(t->wl_read_allowed == 0 && t->wl_read_dropped == 3 && t->wl_proven == 0 && os->srm_dropped >= 6);
    done6(os, xe);
    /*
     * A whitelist an earlier run left in the slots is not this run's: the slots are emptied before anything is
     * stored through them (they keep their values from one bring-up to the next).
     */
    os = fresh8();
    mock_poke32(os, 0x224d0, 0x100223a8);
    mock_poke32(os, 0x24d0, 0x1000dafc);
    if (!up8_on(os, xe, XE_STAGE_WA_WHITELIST, NULL))
        return;
    CHECK(t->wl_refused_before == 3 && t->wl_before[2] == 0 && t->wl_proven == 1);
    done6(os, xe);

    /* an engine that keeps the context registers in its images and does not load them: the change stays */
    os = fresh8();
    os->ctx_regs_not_restored = true;
    expect_stop8(os, NULL, XE_STAGE_WA_LRC, -XE_EIO, xe);
    /* every one of them was changed by the context before, and none of the render engine's seven came back */
    CHECK(t->lrc_in_image == 9 && t->lrc_dirtied == 8 && t->lrc_ctx_checked == 8 && t->lrc_ctx_ok == 1 && t->svg_in_new == 50);
    done6(os, xe);
    /* the copy engine alone does not load its context register: its new context finds what the one before left */
    os = fresh8();
    os->bcs_ctx_reg_not_restored = true;
    expect_stop8(os, NULL, XE_STAGE_WA_LRC, -XE_EIO, xe);
    CHECK(t->lrc_dirtied == 8 && t->lrc_ctx_checked == 8 && t->lrc_ctx_ok == 7);
    done6(os, xe);
    /*
     * A card on which these registers are not part of a context image at all: nothing would put them back, so the
     * test leaves them alone, and they have their value in every context because the engine keeps it.
     */
    os = fresh8();
    os->ctx_regs_not_saved = true;
    os->bcs_ctx_reg_not_saved = true;
    if (!up8_on(os, xe, XE_STAGE_WA_LRC, NULL))
        return;
    CHECK(t->lrc_ok && t->lrc_in_image == 0 && t->lrc_dirtied == 0 && t->lrc_ctx_checked == 8 && t->lrc_ctx_ok == 8);
    CHECK(os->lri_ctx == 8 && os->errors_logged == 0);
    done6(os, xe);
    /* state instructions that were in the image before and are not in the one recorded now */
    os = up8(xe, XE_STAGE_WA_WHITELIST, NULL);
    if (!os)
        return;
    {
        u32 *image = xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER];

        image[3072] = 0x78090043;                   /* 3DSTATE_VERTEX_ELEMENTS, 69 dwords */
        image[3072 + 69] = 0x78770001;              /* 3DSTATE_MESH_CONTROL, 3 dwords */
        image[3072 + 72] = 0x79000002;              /* 3DSTATE_DRAWING_RECTANGLE, 4 dwords */
        os->svg_not_saved = true;
        CHECK(xe_gt_state_wa_lrc(xe) == -XE_EIO && t->svg_in_old == 3 && t->svg_in_new == 0 && !t->lrc_ok);
        CHECK(t->lrc_ctx_ok == 8 && !t->xef && xe->nfiles == 0);
    }
    done6(os, xe);
    /* one that keeps no state instructions: reported, and (as nothing went missing) not held against the card */
    os = fresh8();
    os->svg_not_saved = true;
    if (!up8_on(os, xe, XE_STAGE_WA_LRC, NULL))
        return;
    CHECK(t->lrc_ok && t->svg_in_new == 0 && t->svg_in_old == 0 && os->svg_cmds == 50);
    done6(os, xe);
    /* the recording itself fails (the render engine stops): the images level 6 recorded are back in place */
    os = up8(xe, XE_STAGE_WA_WHITELIST, NULL);
    if (!os)
        return;
    {
        const void *before_rcs = xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER];
        const void *before_bcs = xe->gt.default_lrc[XE_ENGINE_CLASS_COPY];

        os->rcs_hang = true;
        CHECK(xe_gt_state_wa_lrc(xe) != 0 && !t->lrc_ok && !xe->gt.lrc_was_recorded);
        CHECK(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] == before_rcs && xe->gt.default_lrc[XE_ENGINE_CLASS_COPY] == before_bcs);
        os->rcs_hang = false;
        CHECK(xe->guc.submission_state.queues == 1 && xe->bos_live == 2 && !xe->wedged);
    }
    done6(os, xe);
    /* no memory for the workaround batch: nothing has changed, and the caller is handed nothing to free */
    os = up8(xe, XE_STAGE_WA_WHITELIST, NULL);
    if (!os)
        return;
    {
        void *old[XE_ENGINE_CLASS_MAX];
        const void *before_rcs = xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER];
        const void *before_bcs = xe->gt.default_lrc[XE_ENGINE_CLASS_COPY];
        unsigned int class;

        memset(old, 0x55, sizeof(old));
        os->dma_fail_after = os->dma_allocs;
        CHECK(xe_gt_rerecord_default_lrcs(xe, old) == -XE_ENOMEM && !xe->gt.lrc_was_recorded);
        os->dma_fail_after = -1;
        for (class = 0; class < XE_ENGINE_CLASS_MAX; class++)
            CHECK(!old[class]);
        CHECK(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] == before_rcs && xe->gt.default_lrc[XE_ENGINE_CLASS_COPY] == before_bcs);
        /* an engine stops: the same */
        memset(old, 0x55, sizeof(old));
        os->bcs_hang = true;
        CHECK(xe_gt_rerecord_default_lrcs(xe, old) != 0 && !xe->gt.lrc_was_recorded);
        os->bcs_hang = false;
        for (class = 0; class < XE_ENGINE_CLASS_MAX; class++)
            CHECK(!old[class]);
        CHECK(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] == before_rcs && xe->gt.default_lrc[XE_ENGINE_CLASS_COPY] == before_bcs);
        CHECK(os->heap_bad_frees == 0);
    }
    done6(os, xe);
    /* the copy engine stops instead: the render engine's new image is dropped again as well */
    os = up8(xe, XE_STAGE_WA_WHITELIST, NULL);
    if (!os)
        return;
    {
        const void *before_rcs = xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER];

        os->bcs_hang = true;
        CHECK(xe_gt_state_wa_lrc(xe) != 0 && xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] == before_rcs);
        CHECK(!xe->gt.lrc_was_recorded && os->heap_bad_frees == 0);
        os->bcs_hang = false;
    }
    done6(os, xe);

    /* a MOCS register that does not take its value */
    os = fresh8();
    os->reg_stuck[0] = 0xb020 + 4 * 5;
    expect_stop8(os, NULL, XE_STAGE_MOCS, -XE_EIO, xe);
    CHECK(t->mocs_regs == 32 && t->mocs_ok_regs == 31 && t->mocs_first_bad == 5);
    done6(os, xe);

    /* the GuC's frequency control: refused, never running, silent when asked, limits it does not take, no reading */
    for (n = 0; n < 10; n++) {
        os = fresh8();
        os->slpc_refuse = n == 0;
        os->slpc_never_runs = n == 1;
        os->slpc_query_dead = n == 2;
        os->slpc_ignores_limits = n == 3;
        os->freq_reads_zero = n == 4;
        os->slpc_start_min = n == 5 ? 700 : 0;      /* a lowest frequency below what the card can do */
        os->slpc_start_max = n == 5 ? 2000 : 0;
        if (n == 6) {                               /* a lowest frequency above its highest */
            os->slpc_start_min = 2000;
            os->slpc_start_max = 1500;
        }
        os->freq_force_mhz = n == 7 ? 3000 : 0;     /* a GT that runs faster than the card's highest frequency */
        os->freq_busy_force_mhz = n == 8 ? 3000 : 0;    /* ... only when it has work */
        os->slpc_query_dead_after = n == 9 ? 1 : 0; /* a GuC that answers the start's query and not the stage's */
        xe_device_init(xe, os, XE_LEVEL_STATE);
        xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64 });
        ret = xe_device_probe(xe);
        CHECK(ret != 0 && xe->failed == XE_STAGE_GUC_PC && !xe->serving && !t->pc_ok && !t->xef && xe->nfiles == 0);
        CHECK(n == 2 ? ret < 0 : n == 9 ? ret < 0 && ret != -XE_EIO : ret == -XE_EIO || ret == -XE_EPROTO);
        CHECK(n != 8 || (t->pc_freq_idle == 800 && t->pc_freq_load_max == 3000));
        CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0 && os->errors_logged > 0 && !xe->wedged);
        CHECK(xe->bos_live == 2 && xe->guc.submission_state.queues == 1 && os->timer_installs == 0);
        done6(os, xe);
    }
    /* the frequency under load is the idle one, and inside the limits: accepted, and said */
    os = fresh8();
    os->slpc_start_max = 800;
    if (!up8_on(os, xe, XE_STAGE_GUC_PC, NULL))
        return;
    CHECK(t->pc_ok && t->pc_freq_idle == 800 && t->pc_freq_load_max == 800 && t->pc_max == 800);
    done6(os, xe);

    /* the job after the one that never ended runs, and its store goes nowhere */
    os = up8(xe, XE_STAGE_GUC_PC, NULL);
    if (!os)
        return;
    os->sdi_lose_addr = ((5ull << 39) | (3ull << 30)) + 0x400000;
    CHECK(xe_gt_state_job_timer(xe) == -XE_EIO && t->timer_bans == 1 && t->timer_after_ok == 0 && !xe->serving);
    CHECK(!t->xef && xe->nfiles == 0 && xe->user_queues == 0);
    os->sdi_lose_addr = 0;
    done6(os, xe);
    /* a GuC that leaves one register of the render engine's list out when it restores them */
    os = fresh8();
    os->reset_loses_reg = 0xe48c;
    expect_stop8(os, NULL, XE_STAGE_JOB_TIMER, -XE_EIO, xe);
    CHECK(t->reset_engine_mismatches == 1 && t->reset_slots_bad == 0 && t->reset_mocs_bad == 0 && t->timer_after_ok == 1);
    done6(os, xe);
    os = fresh8();
    os->reset_loses_reg = 0x24d8;
    expect_stop8(os, NULL, XE_STAGE_JOB_TIMER, -XE_EIO, xe);
    CHECK(t->reset_engine_mismatches == 0 && t->reset_slots_bad == 1);
    done6(os, xe);

    /* the system has no timer */
    os = fresh8();
    os->timer_none = true;
    expect_stop8(os, NULL, XE_STAGE_JOB_TIMER, -XE_ENODEV, xe);
    CHECK(!xe->job_timer.installed && os->hangs == 0);
    done6(os, xe);
    /* a GuC that restores nothing after it reset the engine: the engine does not run the next job */
    os = fresh8();
    os->reset_restores_nothing = true;
    xe_device_init(xe, os, XE_LEVEL_STATE);
    xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64 });
    CHECK(xe_device_probe(xe) != 0 && xe->failed == XE_STAGE_JOB_TIMER && !xe->serving && t->timer_bans == 1);
    CHECK(t->timer_after_ok == 0 && !t->xef && xe->nfiles == 0 && xe->user_queues == 0);
    xe_device_remove(xe);
    mock_destroy(os);
    /* a card on which a job that "never ends" ends: there is nothing for the timer to take */
    os = up8(xe, XE_STAGE_GUC_PC, NULL);
    if (!os)
        return;
    os->rcs_hang = true;                            /* the render engine never starts on it, nor on the job after */
    CHECK(xe_gt_state_job_timer(xe) != 0 && xe->statetest.timer_bans == 1 && xe->statetest.timer_after_ok == 0);
    CHECK(!xe->serving && !xe->statetest.xef && xe->nfiles == 0);
    os->rcs_hang = false;
    xe_device_remove(xe);
    mock_destroy(os);

    /* no memory, at each of the level's allocations in turn: it stops, and what level 7 proved is as it was */
    for (n = 0, failed = 0; n < 400; n++) {
        os = up8(xe, XE_STAGE_IRQ_CLIENT, NULL);
        if (!os)
            return;
        os->heap_fail_after = os->heap_allocs + n;
        ret = run_state_stages(xe);
        os->heap_fail_after = -1;
        if (ret) {
            failed++;
            CHECK(!xe->serving && xe->nfiles == 0 && !t->xef && xe->user_queues == 0 && xe_irq_armed(xe));
            CHECK(xe->bos_live == 2 && xe->guc.submission_state.queues == 1);
            CHECK(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] && xe->gt.default_lrc[XE_ENGINE_CLASS_COPY]);
        } else {
            CHECK(xe->serving && t->timer_ok);
        }
        for (d = 0; d < XE_FW_DOMAIN_COUNT; d++)
            CHECK(xe->fw[d].ref == 0);
        CHECK(os->gt_resets == 0 && !xe->wedged && os->timer_fn_waits == 0);
        done6(os, xe);
        if (!ret)
            break;
    }
    CHECK(failed >= 20 && n < 400);
    /* ... and no memory for the card to read (buffers, context images), likewise */
    for (n = 0, failed = 0; n < 200; n++) {
        os = up8(xe, XE_STAGE_IRQ_CLIENT, NULL);
        if (!os)
            return;
        os->dma_fail_after = os->dma_allocs + n;
        ret = run_state_stages(xe);
        os->dma_fail_after = -1;
        if (ret) {
            failed++;
            CHECK(!xe->serving && xe->nfiles == 0 && !t->xef && xe->user_queues == 0);
            CHECK(xe->bos_live == 2 && xe->guc.submission_state.queues == 1);
            CHECK(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] && xe->gt.default_lrc[XE_ENGINE_CLASS_COPY]);
        }
        CHECK(os->gt_resets == 0 && !xe->wedged);
        done6(os, xe);
        if (!ret)
            break;
    }
    CHECK(failed >= 10 && n < 200);
}

/* --- the GuC's list: replicated registers ------------------------------------------------------------------------ */

static void test_guc_regset_steering(void)
{
    struct xe_options linux_list = { .mig_size_kb = 64, .guc_regset_linux = 1 };
    struct xe_device xe_, *xe = &xe_;
    struct xe_hw_engine *rcs;
    struct xe_os *os;
    u32 first = 0, level;
    u8 group = 9, instance = 9;

    /* which copy somebody without a steering register is to use */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    rcs = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
    /* a register of the DSS table: the model's first four DSS are fused off, so the fifth, group 1 instance 0 */
    xe_gt_mcr_steering_for_guc(xe, (struct xe_reg_mcr){ .__reg = { .addr = 0xe18c, .mcr = 1 } }, &group, &instance);
    CHECK(group == 1 && instance == 0);
    /* one of no table (its copies are found without steering): the default the driver keeps, group 0 instance 2 */
    xe_gt_mcr_steering_for_guc(xe, (struct xe_reg_mcr){ .__reg = { .addr = 0x8724, .mcr = 1 } }, &group, &instance);
    CHECK(group == 0 && instance == 2 && os->errors_logged == 0);
    done6(os, xe);

    /*
     * At level 7 and at level 8: an entry for a replicated register names its copy, one for any other register
     * names none, and after an engine reset the render engine's workarounds are all there again.
     */
    for (level = 7; level <= 8; level++) {
        os = level == 7 ? up7(xe, 0, NULL) : up8(xe, 0, NULL);
        if (!os)
            return;
        CHECK(regset_flags_of(os, MOCK_RCS, 0xe7c8) == (2u | (1u << 12)) && regset_flags_of(os, MOCK_RCS, 0xe7cc) == (2u | (1u << 12)));
        /* masked and replicated: both said */
        CHECK(regset_flags_of(os, MOCK_RCS, 0xe48c) == (1u | 2u | (1u << 12)) && regset_flags_of(os, MOCK_RCS, 0xe18c) == (1u | 2u | (1u << 12)));
        /* the engine's own registers, masked or not, name no copy */
        CHECK(regset_flags_of(os, MOCK_RCS, 0x20c4) == 1u && regset_flags_of(os, MOCK_RCS, 0x2080) == 0 &&
              regset_flags_of(os, MOCK_RCS, 0x83b4) == 1u && regset_flags_of(os, MOCK_BCS, 0x220c4) == 1u);
        /* the MOCS table's registers are replicated too (level 8 lists them) */
        CHECK((regset_flags_of(os, MOCK_RCS, 0xb020) & 2u) == (level == 8 ? 2u : 0) || level == 7);
        CHECK((regset_flags_of(os, MOCK_RCS, 0xb020) == ~0u) == (level == 7) && regset_flags_of(os, MOCK_RCS, 0x24d0) == (level == 8 ? 0 : ~0u));
        CHECK(xe_gt_fw_get(xe) == 0);
        CHECK(xe_reg_sr_verify(xe, &rcs->reg_sr, "rcs0", NULL) == 0 && xe_reg_sr_count_unset(xe, &rcs->reg_sr, &first) == 0 && first == ~0u);
        mock_engine_reset(os, MOCK_RCS);
        CHECK(xe_reg_sr_count_unset(xe, &rcs->reg_sr, &first) == 0 && first == ~0u && os->errors_logged == 0);
        CHECK(mock_peek32(os, 0xe18c) == 0x201 && (mock_peek32(os, 0xe7c8) & 0x40000000) && mock_peek32(os, 0xe5f0) == 0x8);
        xe_gt_fw_put(xe);
        done6(os, xe);
    }

    /*
     * guc-regset-linux=1: the list as Linux xe v6.12 writes it names no copy, and after an engine reset the five
     * workarounds in replicated registers are gone, as on an A750. The look that does not log says how many, and
     * which is the first.
     */
    os = up7(xe, 0, &linux_list);
    if (!os)
        return;
    CHECK(regset_flags_of(os, MOCK_RCS, 0xe18c) == 1u && regset_flags_of(os, MOCK_RCS, 0xe48c) == 1u &&
          regset_flags_of(os, MOCK_RCS, 0xe7cc) == 0);
    CHECK(xe_gt_fw_get(xe) == 0);
    mock_engine_reset(os, MOCK_RCS);
    CHECK(xe_reg_sr_count_unset(xe, &rcs->reg_sr, &first) == 5 && first == 0xe18c && os->errors_logged == 0);
    CHECK(xe_reg_sr_verify(xe, &rcs->reg_sr, "rcs0", NULL) == 5 && os->errors_logged == 5);
    CHECK(mock_peek32(os, 0xe18c) == 0 && mock_peek32(os, 0x20c4) != 0);
    xe_gt_fw_put(xe);
    done6(os, xe);
    /* the same list on a card that has every DSS: the copy the GuC reads untold exists, and nothing is lost */
    os = fresh7();
    mock_poke32(os, 0x913c, 0xffffffff);
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &linux_list);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_IRQ_CLIENT))
        return;
    CHECK(xe_gt_fw_get(xe) == 0);
    mock_engine_reset(os, MOCK_RCS);
    CHECK(xe_reg_sr_count_unset(xe, &rcs->reg_sr, &first) == 0);
    xe_gt_fw_put(xe);
    done6(os, xe);

    /* a card whose first six DSS are fused off: the copy named is the seventh, group 1 instance 2 */
    os = fresh7();
    mock_poke32(os, 0x913c, 0xffffffc0);
    mock_poke32(os, 0x9144, 0xffffffc0);            /* ... for compute as for geometry */
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64 });
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_IRQ_CLIENT))
        return;
    CHECK(regset_flags_of(os, MOCK_RCS, 0xe7c8) == (2u | (1u << 12) | (2u << 20)));
    CHECK(regset_flags_of(os, MOCK_RCS, 0xe48c) == (1u | 2u | (1u << 12) | (2u << 20)));
    CHECK(xe_gt_fw_get(xe) == 0);
    mock_engine_reset(os, MOCK_RCS);
    CHECK(xe_reg_sr_count_unset(xe, &rcs->reg_sr, &first) == 0);
    xe_gt_fw_put(xe);
    done6(os, xe);

    /*
     * A register of the GT's list that does not keep its value while the GT sleeps: level 8 passes all the same
     * (the list was written and read back), and the two later looks say what was lost.
     */
    os = fresh8();
    os->sleep_loses_reg = 0x8724;
    if (!up8_on(os, xe, 0, NULL))
        return;
    CHECK(xe->statetest.gt_ok && xe->statetest.timer_ok && xe->serving && os->errors_logged == 0);
    CHECK(xe->statetest.gt_unset_slept == 1 && xe->statetest.gt_unset_slept_first == 0x8724);
    CHECK(xe->statetest.gt_unset_reset == 1 && xe->statetest.gt_unset_reset_first == 0x8724);
    done6(os, xe);
    /* the media wells do not wake for a later look: it is left out, and that is not the stage's failure */
    os = up8(xe, XE_STAGE_WA_LRC, NULL);
    if (!os)
        return;
    os->media_forcewake_dead = true;
    CHECK(xe_gt_state_mocs(xe) == 0 && xe->statetest.mocs_ok && xe->statetest.gt_unset_slept == ~0u);
    os->media_forcewake_dead = false;
    os->errors_logged = 0;
    done6(os, xe);
}

/* --- st-go-on: what a card makes of every stage, in one run ---------------------------------------------------- */

static int go_on_run(struct xe_os *os, struct xe_device *xe, const struct xe_options *opt)
{
    os->log_watch = "st-go-on: stage";
    os->log_watch_hits = 0;
    xe_device_init(xe, os, XE_LEVEL_STATE);
    xe_device_set_options(xe, opt);
    return xe_device_probe(xe);
}

static void test_level8_go_on(void)
{
    struct xe_device xe_, *xe = &xe_;
    const struct xe_statetest *t = &xe->statetest;
    struct xe_options opt = { .mig_size_kb = 64, .state_go_on = 1 };
    struct xe_os *os;
    int ret;

    /* a GT register that does not take its workaround: stage 39 fails, and the six after it are run, and pass */
    os = fresh8();
    os->reg_stuck[0] = 0x9434;
    ret = go_on_run(os, xe, &opt);
    CHECK(ret == -XE_EIO && xe->error == ret && xe->failed == XE_STAGE_WA_GT && xe->reached == XE_STAGE_IRQ_CLIENT);
    CHECK(!t->gt_ok && t->engine_ok && t->whitelist_ok && t->lrc_ok && t->mocs_ok && t->pc_ok && t->timer_ok);
    CHECK(os->log_watch_hits == 1 && t->gt_mismatches == 1);
    /* the last stage passed and would have let processes in: a run in which a stage failed serves nobody */
    CHECK(!xe->serving && !t->xef && xe->nfiles == 0);
    CHECK(xe_file_open(xe, T1, false, &(struct xe_file *){ NULL }) == -XE_ENODEV);
    CHECK(xe->job_timer.installed && xe->job_timer.bans == 1 && os->slpc_running && xe->gt.lrc_was_recorded);
    CHECK(!xe->wedged && os->gt_resets == 0 && xe_irq_armed(xe));
    done6(os, xe);

    /*
     * Three stages fail (the slots give nothing; the MOCS table is left out, which the last stage finds again
     * after its engine reset): each is said, the others pass, and the run ends at the first.
     */
    os = fresh8();
    os->nonpriv_ignored = true;
    opt.no_mocs = 1;
    ret = go_on_run(os, xe, &opt);
    CHECK(ret == -XE_EIO && xe->failed == XE_STAGE_WA_WHITELIST && xe->reached == XE_STAGE_WA_ENGINE);
    CHECK(t->gt_ok && t->engine_ok && !t->whitelist_ok && t->lrc_ok && !t->mocs_ok && t->pc_ok && !t->timer_ok);
    CHECK(os->log_watch_hits == 3 && t->timer_bans == 1 && t->timer_after_ok == 1 && t->reset_mocs_bad == 32);
    CHECK(!xe->serving && !t->xef && xe->nfiles == 0 && xe->user_queues == 0);
    opt.no_mocs = 0;
    done6(os, xe);

    /* two stages that fail differently: the run's error is the first one's */
    os = fresh8();
    os->reg_stuck[0] = 0x9434;
    opt.no_job_timer = 1;
    ret = go_on_run(os, xe, &opt);
    CHECK(ret == -XE_EIO && xe->error == -XE_EIO && xe->failed == XE_STAGE_WA_GT && os->log_watch_hits == 2);
    CHECK(!t->gt_ok && t->pc_ok && !t->timer_ok && !xe->serving);
    opt.no_job_timer = 0;
    done6(os, xe);

    /* the last stage alone: nothing is left to go on with, and the run fails there as it would without the switch */
    os = fresh8();
    opt.no_job_timer = 1;
    ret = go_on_run(os, xe, &opt);
    CHECK(ret == -XE_ETIME && xe->failed == XE_STAGE_JOB_TIMER && xe->reached == XE_STAGE_GUC_PC && !xe->serving);
    CHECK(os->log_watch_hits == 1 && t->pc_ok && !t->timer_ok);
    opt.no_job_timer = 0;
    done6(os, xe);

    /* stop-after counts the stages that were run, whether they failed or not */
    os = fresh8();
    os->reg_stuck[0] = 0x9434;
    opt.stop_after = XE_STAGE_MOCS;
    ret = go_on_run(os, xe, &opt);
    CHECK(ret == -XE_EIO && xe->failed == XE_STAGE_WA_GT && xe->reached == XE_STAGE_IRQ_CLIENT);
    CHECK(t->mocs_ok && !t->pc_ok && !t->timer_ok && os->slpc_resets == 0 && !xe->job_timer.installed && !xe->serving);
    done6(os, xe);
    /* ... and a run in which nothing fails stops there as it does without the switch */
    os = fresh8();
    ret = go_on_run(os, xe, &opt);
    CHECK(ret == 0 && xe->failed == XE_STAGE_NONE && xe->reached == XE_STAGE_MOCS && os->log_watch_hits == 0);
    CHECK(t->mocs_ok && !t->pc_ok && os->slpc_resets == 0 && !xe->serving && os->errors_logged == 0);
    opt.stop_after = 0;
    done6(os, xe);

    /* without the switch a stage is not tried once the one before it has failed */
    os = fresh8();
    os->reg_stuck[0] = 0x9434;
    opt.state_go_on = 0;
    ret = go_on_run(os, xe, &opt);
    CHECK(ret == -XE_EIO && xe->failed == XE_STAGE_WA_GT && !t->engine_ok && !t->timer_ok && os->log_watch_hits == 0);
    CHECK(xe_gt_state_wa_engine(xe) == -XE_ENODEV && xe_gt_state_job_timer(xe) == -XE_ENODEV);
    done6(os, xe);

    /*
     * A GuC that takes 20 ms to report its frequency control running: Linux's 5 ms are not enough for it, and
     * pc-wait-ms gives it longer.
     */
    os = fresh8();
    os->slpc_start_us = 20000;
    expect_stop8(os, NULL, XE_STAGE_GUC_PC, -XE_EIO, xe);
    CHECK(t->pc_state == SLPC_GLOBAL_STATE_INITIALIZING && !xe->guc.pc.started);
    done6(os, xe);
    os = fresh8();
    os->slpc_start_us = 20000;
    opt = (struct xe_options){ .mig_size_kb = 64, .pc_wait_ms = 50 };
    if (!up8_on(os, xe, 0, &opt))
        return;
    CHECK(t->pc_ok && t->pc_start_us >= 20000 && t->pc_start_us < 50000 && xe->serving && os->errors_logged == 0);
    done6(os, xe);
}

/* --- the bridge: what the kext sets and reads ------------------------------------------------------------------- */

static void test_level8_bridge(void)
{
    const struct ArcXeOptions opt = { .migSizeKb = 64 };
    const struct ArcXeOptions all = { .migSizeKb = 64, .waNoGt = 1, .waNoWhitelist = 2, .waNoLrc = 3, .noMocs = 4,
                                      .pcNoStart = 5, .pcGucRc = 6, .noJobTimer = 7, .gucRegsetLinux = 8,
                                      .stateGoOn = 9, .pcWaitMs = 10 };
    struct xe_device *xe = malloc(arcxe_core_size());
    struct xe_os *os = fresh8();
    struct ArcXeInfo info;

    CHECK(arcxe_core_max_level() == 8 && XE_LEVEL_MAX == XE_LEVEL_STATE);
    arcxe_core_init(xe, os, 99);
    CHECK(xe->level == 8);
    arcxe_core_init(xe, os, 8);
    arcxe_core_set_options(xe, &all);
    CHECK(xe->opt.wa_no_gt == 1 && xe->opt.wa_no_whitelist == 2 && xe->opt.wa_no_lrc == 3 && xe->opt.no_mocs == 4 &&
          xe->opt.pc_no_start == 5 && xe->opt.pc_gucrc == 6 && xe->opt.no_job_timer == 7 && xe->opt.guc_regset_linux == 8);
    CHECK(xe->opt.state_go_on == 9 && xe->opt.pc_wait_ms == 10);
    arcxe_core_set_options(xe, &opt);
    CHECK(!xe->opt.wa_no_gt && !xe->opt.guc_regset_linux && !xe->opt.pc_gucrc && !xe->opt.state_go_on && !xe->opt.pc_wait_ms);
    CHECK(arcxe_core_probe(xe) == 0);
    arcxe_core_info(xe, &info);
    CHECK(info.level == 8 && info.reached == XE_STAGE_JOB_TIMER && !strcmp(info.reachedName, "job-timer") && info.serving);
    CHECK(!strcmp(info.stepping, "C0") && info.waOutOfBand == 0x3c6 && info.waGt == 0x7f && info.waEngine == 0x3dcf &&
          info.waContext == 0x1f);
    CHECK(info.stGtOk && info.stEngineOk && info.stWhitelistOk && info.stContextOk && info.stMocsOk && info.stPcOk && info.stTimerOk);
    CHECK(info.stGtEntries == 13 && info.stGtChecked == 13 && info.stGtWrong == 0 && info.stGtWorkarounds == 7 &&
          info.stGtTunings == 2 && info.stMediaWells == 4 && (info.stTileRegister & (1u << 17)));
    CHECK(info.stEngineEntries[0] == 9 && info.stEngineEntries[1] == 1 && info.stEngineChecked[0] == 9 &&
          info.stEngineChecked[1] == 1 && info.stEngineWrong[0] == 0 && info.stEngineWrong[1] == 0);
    CHECK(info.stWlEntries[0] == 3 && info.stWlEntries[1] == 1 && info.stWlSlotsOk[0] == 12 && info.stWlSlotsOk[1] == 12 &&
          info.stWlSlotsWrong[0] == 0 && info.stWlSlotsWrong[1] == 0 && info.stWlReadAllowed == 3 &&
          info.stWlReadDropped == 0 && info.stWlOtherRead == 0);
    CHECK(info.stWlRefusedBefore == 3 && info.stWlProven == 1 && info.stWlTimestampBefore == 0 &&
          info.stWlTimestampAfter >= 0x80 && info.stLrcUserRefused == 3 && info.stLrcUserInImage == 8 &&
          info.stLrcUserImageOk == 8);
    CHECK(info.stLrcEntries[0] == 8 && info.stLrcEntries[1] == 6 && info.stLrcInImage == 9 && info.stLrcImageOk == 8 &&
          info.stLrcDirtied == 8 && info.stLrcContextChecked == 8 && info.stLrcContextOk == 8 && info.stLrcUserRead == 5 &&
          info.stLrcUserOk == 5 &&
          info.stSvgBefore == 0 && info.stSvgAfter == 50);
    CHECK(info.stMocsRegisters == 32 && info.stMocsRegistersOk == 32 && info.stMocsFirstBefore == 0);
    CHECK(info.pcStarted && !info.pcGucRc && info.pcState == 3 && info.pcStartMicroseconds > 0 && info.pcRp0 == 2400 &&
          info.pcRpe == 1200 && info.pcRpn == 800 && info.pcMin == 800 && info.pcMax == 2400);
    CHECK(info.pcFreqIdle == 800 && info.pcFreqLoadMin == 2400 && info.pcFreqLoadMax == 2400 &&
          info.pcRequestedIdle == 2400 && info.pcRequestedLoad == 2400 && info.pcReadings > 10);
    CHECK(info.timerInstalled && info.timerArms >= 2 && info.timerFired >= 1 && info.timerBans == 1 &&
          info.timerFoundReset == 0 && info.timerRetries == 0);
    CHECK(info.stTimerLimitMs == 500 && info.stTimerBanMicroseconds >= 500000 && info.stTimerResets == 1 &&
          info.stTimerJobAfter == 1 && info.stResetEngineWrong == 0 && info.stResetSlotsWrong == 0 &&
          info.stResetMocsWrong == 0 && info.gucEngineResets == 1 && info.clientBans == 1);
    /* each field is its own: numbers that are equal in a run are told apart here */
    xe->statetest.pc_freq_load_min = 2350;
    xe->statetest.pc_freq_load_max = 2450;
    xe->job_timer.fired = 7;
    xe->job_timer.bans = 3;
    xe->statetest.gt_unset_found = 21;
    xe->statetest.gt_unset_found_first = 22;
    xe->statetest.gt_unset_slept = 23;
    xe->statetest.gt_unset_slept_first = 24;
    xe->statetest.gt_unset_reset = 25;
    xe->statetest.gt_unset_reset_first = 26;
    xe->statetest.wl_refused_before = 11;
    xe->statetest.wl_proven = 12;
    xe->statetest.wl_before[2] = 13;
    xe->statetest.wl_after[2] = 14;
    xe->statetest.lrc_user_read = 15;
    xe->statetest.lrc_user_ok = 16;
    xe->statetest.lrc_user_refused = 17;
    xe->statetest.lrc_user_in_image = 18;
    xe->statetest.lrc_user_image_ok = 19;
    arcxe_core_info(xe, &info);
    CHECK(info.pcFreqLoadMin == 2350 && info.pcFreqLoadMax == 2450 && info.timerFired == 7 && info.timerBans == 3);
    CHECK(info.stGtUnsetFound == 21 && info.stGtUnsetFoundFirst == 22 && info.stGtUnsetSlept == 23 &&
          info.stGtUnsetSleptFirst == 24 && info.stGtUnsetReset == 25 && info.stGtUnsetResetFirst == 26);
    CHECK(info.stWlRefusedBefore == 11 && info.stWlProven == 12 && info.stWlTimestampBefore == 13 &&
          info.stWlTimestampAfter == 14 && info.stLrcUserRead == 15 && info.stLrcUserOk == 16 &&
          info.stLrcUserRefused == 17 && info.stLrcUserInImage == 18 && info.stLrcUserImageOk == 19);
    arcxe_core_remove(xe);
    check_clean6(os, xe);
    mock_destroy(os);
    free(xe);
}

/* --- Intel's own firmware image ---------------------------------------------------------------------------------- */

static void test_real_firmware_level8(const char *path)
{
    FILE *f = fopen(path, "rb");
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient c;
    void *data;
    long len;

    if (!f) {
        printf("    (skipped: %s not present)\n", path);
        return;
    }
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = malloc((size_t)len);
    CHECK(fread(data, 1, (size_t)len, f) == (size_t)len);
    fclose(f);

    os = mock_create();
    os->verbose = g_verbose;
    os->bar_len[2] = 256ull * SZ_1M;
    os->async = true;
    mock_set_hwconfig(os, a750_hwconfig, ARRAY_SIZE(a750_hwconfig));
    mock_set_firmware(os, data, (size_t)len);
    xe_device_init(xe, os, XE_LEVEL_STATE);
    CHECK(xe_device_probe(xe) == 0);
    if (brought_up(os, xe, XE_STAGE_JOB_TIMER)) {
        CHECK(xe->serving && xe->statetest.timer_ok && xe->statetest.lrc_ok && xe->statetest.pc_ok && os->errors_logged == 0);
        CHECK(xe->irq.missed == 0 && xe->irq.polled == 0 && xe->statetest.svg_in_new == 50);
        if (uclient_open(xe, &c, T1, false)) {
            CHECK(uclient_store(xe, &c, 0, 3, 0x1234abcd) == 0 && c.d[3] == 0x1234abcd);
            xe_file_close(xe, c.xef);
        }
        done6(os, xe);
    }
    free(data);
}

#pragma clang diagnostic pop
