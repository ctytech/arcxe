// SPDX-License-Identifier: MIT
/*
 * The bring-up sequence, in the order Linux v6.12 does it (drivers/gpu/drm/xe/xe_device.c xe_device_probe_early
 * and xe_device_probe, xe_gt.c xe_gt_init_hwconfig and xe_gt_init), cut off at the level the user asked for. The
 * PCI IDs are those of include/drm/intel/xe_pciids.h. Copyright (c) 2021-2024 Intel Corporation.
 */
#include <string.h>

#include "xe_core.h"

struct xe_id {
    u16 devid;
    enum xe_subplatform sub;
    const char *name;
};

static const struct xe_id xe_ids[] = {
    /* DG2-G10 */
    { 0x5690, XE_DG2_G10, "Intel Arc A770M" },
    { 0x5691, XE_DG2_G10, "Intel Arc A730M" },
    { 0x5692, XE_DG2_G10, "Intel Arc A550M" },
    { 0x56A0, XE_DG2_G10, "Intel Arc A770" },
    { 0x56A1, XE_DG2_G10, "Intel Arc A750" },
    { 0x56A2, XE_DG2_G10, "Intel Arc A580" },
    { 0x56BE, XE_DG2_G10, "Intel Arc (DG2-G10)" },
    { 0x56BF, XE_DG2_G10, "Intel Arc (DG2-G10)" },
    /* DG2-G11 */
    { 0x5693, XE_DG2_G11, "Intel Arc A370M" },
    { 0x5694, XE_DG2_G11, "Intel Arc A350M" },
    { 0x5695, XE_DG2_G11, "Intel Arc (DG2-G11)" },
    { 0x56A5, XE_DG2_G11, "Intel Arc A380" },
    { 0x56A6, XE_DG2_G11, "Intel Arc A310" },
    { 0x56B0, XE_DG2_G11, "Intel Arc Pro (DG2-G11)" },
    { 0x56B1, XE_DG2_G11, "Intel Arc Pro (DG2-G11)" },
    { 0x56BA, XE_DG2_G11, "Intel Arc (DG2-G11)" },
    { 0x56BB, XE_DG2_G11, "Intel Arc (DG2-G11)" },
    { 0x56BC, XE_DG2_G11, "Intel Arc (DG2-G11)" },
    { 0x56BD, XE_DG2_G11, "Intel Arc (DG2-G11)" },
    /* DG2-G12 */
    { 0x5696, XE_DG2_G12, "Intel Arc (DG2-G12)" },
    { 0x5697, XE_DG2_G12, "Intel Arc (DG2-G12)" },
    { 0x56A3, XE_DG2_G12, "Intel Arc (DG2-G12)" },
    { 0x56A4, XE_DG2_G12, "Intel Arc (DG2-G12)" },
    { 0x56B2, XE_DG2_G12, "Intel Arc Pro (DG2-G12)" },
    { 0x56B3, XE_DG2_G12, "Intel Arc Pro (DG2-G12)" },
};

static const char *const stage_names[XE_STAGE_COUNT] = {
    [XE_STAGE_NONE]       = "none",
    [XE_STAGE_IDENT]      = "identify",
    [XE_STAGE_MMIO]       = "registers",
    [XE_STAGE_PCODE]      = "pcode-ready",
    [XE_STAGE_LMEM]       = "vram-trained",
    [XE_STAGE_FORCEWAKE]  = "forcewake",
    [XE_STAGE_VRAM]       = "vram-layout",
    [XE_STAGE_GGTT]       = "ggtt",
    [XE_STAGE_DISPLAY]    = "display-readout",
    [XE_STAGE_GUC_FW]     = "guc-firmware",
    [XE_STAGE_WOPCM]      = "wopcm",
    [XE_STAGE_GUC_LOADED] = "guc-running",
    [XE_STAGE_HWCONFIG]   = "guc-hwconfig",
    [XE_STAGE_GT_INIT]    = "gt-init",
    [XE_STAGE_GUC_SUBMISSION] = "guc-submission",
    [XE_STAGE_GUC_CT]     = "guc-ct",
    [XE_STAGE_ENGINE]     = "engine-rcs0",
    [XE_STAGE_CONTEXT]    = "context",
    [XE_STAGE_FIRST_BATCH] = "first-batch",
    [XE_STAGE_MEM_OBJECTS] = "memory-objects",
    [XE_STAGE_MEM_BIND]   = "memory-bind",
    [XE_STAGE_MEM_BATCH]  = "memory-batch",
    [XE_STAGE_MEM_SCRATCH] = "memory-scratch",
    [XE_STAGE_MEM_REBIND] = "memory-rebind",
    [XE_STAGE_ENGINE_BCS] = "engine-bcs0",
    [XE_STAGE_COPY_BATCH] = "copy-batch",
    [XE_STAGE_MIGRATE]    = "migrate-init",
    [XE_STAGE_MIG_CLEAR]  = "migrate-clear",
    [XE_STAGE_MIG_COPY]   = "migrate-copy",
    [XE_STAGE_MIG_FRESH]  = "migrate-fresh",
    [XE_STAGE_DEFAULT_LRC] = "default-lrc",
    [XE_STAGE_CLIENT_OPEN] = "client-open",
    [XE_STAGE_CLIENT_EXEC] = "client-exec",
    [XE_STAGE_CLIENT_ISOLATION] = "client-isolation",
    [XE_STAGE_CLIENT_CLOSE] = "client-close",
    [XE_STAGE_IRQ_INSTALL] = "irq-install",
    [XE_STAGE_IRQ_GUC]    = "irq-guc",
    [XE_STAGE_IRQ_ENGINE] = "irq-engine",
    [XE_STAGE_IRQ_CLIENT] = "irq-client",
    [XE_STAGE_WA_GT]      = "wa-gt",
    [XE_STAGE_WA_ENGINE]  = "wa-engine",
    [XE_STAGE_WA_WHITELIST] = "wa-whitelist",
    [XE_STAGE_WA_LRC]     = "wa-context",
    [XE_STAGE_MOCS]       = "mocs",
    [XE_STAGE_GUC_PC]     = "guc-pc",
    [XE_STAGE_JOB_TIMER]  = "job-timer",
    [XE_STAGE_MEDIA_ENGINES] = "media-engines",
    [XE_STAGE_MEDIA_BATCH] = "media-batch",
    [XE_STAGE_MEDIA_LRC]  = "media-lrc",
    [XE_STAGE_MEDIA_CLIENT] = "media-client",
    [XE_STAGE_MEDIA_HUC]  = "media-huc",
};

const char *xe_stage_name(enum xe_stage stage)
{
    return (unsigned int)stage < XE_STAGE_COUNT ? stage_names[stage] : "?";
}

int xe_device_identify(u16 devid, enum xe_subplatform *sub, const char **name)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(xe_ids); i++) {
        if (xe_ids[i].devid == devid) {
            if (sub)
                *sub = xe_ids[i].sub;
            if (name)
                *name = xe_ids[i].name;
            return 0;
        }
    }
    return -XE_ENODEV;
}

void xe_device_init(struct xe_device *xe, struct xe_os *os, unsigned int level)
{
    memset(xe, 0, sizeof(*xe));
    xe->os = os;
    xe->level = level > XE_LEVEL_MAX ? XE_LEVEL_MAX : level;
    xe->guc.log_level = 1;
    xe->name = "unknown";
}

void xe_device_set_options(struct xe_device *xe, const struct xe_options *opt)
{
    xe->opt = *opt;
    if (opt->guc_log_level)
        xe->guc.log_level = opt->guc_log_level > 5 ? 5 : opt->guc_log_level;
}

static int stage_ident(struct xe_device *xe)
{
    const u16 vendor = xe_os_pci_read16(xe->os, 0x00);

    xe->devid = xe_os_pci_read16(xe->os, 0x02);
    xe->revid = xe_os_pci_read8(xe->os, 0x08);
    if (vendor != 0x8086 || xe_device_identify(xe->devid, &xe->subplatform, &xe->name)) {
        xe_err(xe, "%04x:%04x is not an Arc A-series (DG2) card this driver knows", vendor, xe->devid);
        return -XE_ENODEV;
    }
    /* what Linux's rule tables are matched against (xe_pci.c: dg2_desc, graphics_xehpg, media_xehpm) */
    xe->info.platform = XE_DG2;
    xe->info.subplatform = (u8)xe->subplatform;
    xe->info.graphics_verx100 = 1255;
    xe->info.media_verx100 = 1255;
    xe->info.is_dgfx = true;
    xe_step_pre_gmdid_get(xe);
    xe_wa_process_oob(xe);
    xe_info(xe, "%s [8086:%04x rev %02x], DG2-G%d, stepping %s", xe->name, xe->devid, xe->revid, xe->subplatform,
            xe_step_name(xe->info.step_graphics));
    return 0;
}

static int stage_mmio(struct xe_device *xe)
{
    if (xe_os_bar_len(xe->os, GTTMMADR_BAR) < SZ_16M) {
        xe_err(xe, "BAR 0 is %llu bytes; a DG2's register BAR is 16 MiB",
               (unsigned long long)xe_os_bar_len(xe->os, GTTMMADR_BAR));
        return -XE_ENXIO;
    }
    xe_os_checkpoint(xe->os, "registers: first read (GU_CNTL)");
    xe->gu_cntl = xe_mmio_read32(xe, GU_CNTL);
    if (xe->gu_cntl == ~0u) {
        xe_err(xe, "registers read 0xFFFFFFFF: BAR 0 is not decoding (memory space disabled or the card is off)");
        xe_os_device_lost(xe->os, "first register read");
        return -XE_EIO;
    }
    return 0;
}

/* Wakes the GT once and reads what only an awake GT can answer; proves force wake before anything depends on it. */
static int stage_forcewake(struct xe_device *xe)
{
    int ret;

    xe_force_wake_init(xe);
    if (xe->opt.settle_ms) {
        xe_os_checkpoint(xe->os, "forcewake: settle pause");
        xe_os_usleep(xe->opt.settle_ms * 1000);
    }
    xe_os_checkpoint(xe->os, "forcewake: wake the GT");
    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return ret;
    xe_os_checkpoint(xe->os, "forcewake: GT awake, read fuses");
    xe->mirror_fuse3 = xe_mmio_read32(xe, MIRROR_FUSE3);
    xe->vdbox_vebox_disable = xe_mmio_read32(xe, GT_VEBOX_VDBOX_DISABLE);
    xe_os_checkpoint(xe->os, "forcewake: let the GT sleep");
    return xe_force_wake_put(xe, XE_FW_GT);
}

/*
 * The video engines (config media=1), after the last of level 8's stages: four stages of their own (xe_media.c). One
 * that fails does not fail the run: what the stages set up is taken away again, and the device serves as it does
 * without them.
 */
static void device_media(struct xe_device *xe)
{
    static const struct {
        enum xe_stage stage;
        int (*run)(struct xe_device *xe);
    } stages[] = {
        { XE_STAGE_MEDIA_ENGINES, xe_gt_media_engines },
        { XE_STAGE_MEDIA_BATCH, xe_gt_media_batch },
        { XE_STAGE_MEDIA_LRC, xe_gt_media_lrc },
        { XE_STAGE_MEDIA_CLIENT, xe_gt_media_client },
    };
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(stages); i++) {
        int ret;

        xe_os_checkpoint(xe->os, xe_stage_name(stages[i].stage));
        ret = stages[i].run(xe);
        if (ret) {
            xe_err(xe, "stage %d (%s) failed, error %d: the video engines are taken away again; the device serves "
                   "without them", (int)stages[i].stage, xe_stage_name(stages[i].stage), -ret);
            xe_media_withdraw(xe, stages[i].stage, ret);
            xe->reached = XE_STAGE_JOB_TIMER;
            return;
        }
        xe->reached = stages[i].stage;
        if (xe->opt.stop_after && (unsigned int)xe->reached >= xe->opt.stop_after) {
            xe_info(xe, "stopping after stage %s, as the config asks", xe_stage_name(xe->reached));
            xe_media_test_abort(xe);
            return;
        }
    }

    /*
     * The HuC, which some of what the video engines do needs (xe_huc.c). Without it they stay as they are: a
     * client is told there is none, and is offered what does without.
     */
    if (xe_huc_wanted(xe)) {
        int ret;

        xe_os_checkpoint(xe->os, xe_stage_name(XE_STAGE_MEDIA_HUC));
        ret = xe_gt_media_huc(xe);
        if (!ret)
            xe->reached = XE_STAGE_MEDIA_HUC;
        else if (ret > 0)
            xe_info(xe, "no HuC firmware to load (%s): the video engines are offered without it",
                    xe->huc.have_place ? "the file i915/dg2_huc_gsc.bin is not installed" :
                                         "no video memory was kept for it");
        else
            xe_err(xe, "stage %d (%s) failed, error %d: the video engines are offered without the HuC",
                   (int)XE_STAGE_MEDIA_HUC, xe_stage_name(XE_STAGE_MEDIA_HUC), -ret);
    }
}

int xe_device_probe(struct xe_device *xe)
{
    int ret, first_error = 0;

    xe->failed = XE_STAGE_NONE;
    xe->error = 0;

#define RUN(stage_, call_)                                              \
    do {                                                                \
        xe_os_checkpoint(xe->os, xe_stage_name(stage_));                \
        ret = (call_);                                                  \
        if (ret)                                                        \
            goto fail;                                                  \
        if (xe->reached < (stage_))                                     \
            xe->reached = (stage_);                                     \
        if (xe->opt.stop_after && xe->reached >= xe->opt.stop_after) {  \
            xe_info(xe, "stopping after stage %s, as the config asks", xe_stage_name(xe->reached)); \
            xe_client_test_abort(xe);                                   \
            xe_state_test_abort(xe);                                    \
            return 0;                                                   \
        }                                                               \
    } while (0)

    RUN(XE_STAGE_IDENT, stage_ident(xe));
    if (xe->level < XE_LEVEL_PROBE)
        return 0;
    RUN(XE_STAGE_MMIO, stage_mmio(xe));
    RUN(XE_STAGE_PCODE, xe->opt.skip_pcode ? 0 : xe_pcode_ready(xe, 30u * 1000 * 1000));
    RUN(XE_STAGE_LMEM, xe_wait_for_lmem_ready(xe, 30u * 1000 * 1000));
    RUN(XE_STAGE_FORCEWAKE, stage_forcewake(xe));
    RUN(XE_STAGE_VRAM, xe_vram_probe(xe));
    RUN(XE_STAGE_GGTT, xe_ggtt_init_early(xe));
    xe_info(xe, "global GTT: %llu MiB of address space, %u KiB of entries",
            (unsigned long long)(xe->ggtt.size >> 20), xe->ggtt.gsm_size / SZ_1K);
    xe_os_checkpoint(xe->os, xe_stage_name(XE_STAGE_DISPLAY));
    xe_display_readout(xe);
    if (!xe_display_boot_pipe(xe, NULL))
        xe_info(xe, "no pipe is running: the firmware did not light a display on this card");
    xe->reached = XE_STAGE_DISPLAY;

    if (xe->level < XE_LEVEL_GUC)
        return 0;

    /* xe_guc_init and the load advance xe->reached themselves, one stage at a time. */
    RUN(XE_STAGE_WOPCM, xe_guc_init(xe));
    RUN(XE_STAGE_HWCONFIG, xe_guc_min_load_for_hwconfig(xe));

    if (xe->level < XE_LEVEL_BATCH)
        return 0;

    RUN(XE_STAGE_GT_INIT, xe_gt_init_engines(xe));
    RUN(XE_STAGE_GUC_SUBMISSION, xe_uc_load_for_submission(xe));
    RUN(XE_STAGE_GUC_CT, xe_gt_ct_probe(xe));
    RUN(XE_STAGE_ENGINE, xe_gt_engine_setup(xe));
    RUN(XE_STAGE_CONTEXT, xe_gt_context_setup(xe));
    RUN(XE_STAGE_FIRST_BATCH, xe_gt_first_batch(xe));

    if (xe->level < XE_LEVEL_MEMORY)
        return 0;

    RUN(XE_STAGE_MEM_OBJECTS, xe_gt_mem_objects(xe));
    RUN(XE_STAGE_MEM_BIND, xe_gt_mem_bind(xe));
    RUN(XE_STAGE_MEM_BATCH, xe_gt_mem_batch(xe));
    RUN(XE_STAGE_MEM_SCRATCH, xe_gt_mem_scratch(xe));
    RUN(XE_STAGE_MEM_REBIND, xe_gt_mem_rebind(xe));

    if (xe->level < XE_LEVEL_MIGRATE)
        return 0;

    RUN(XE_STAGE_ENGINE_BCS, xe_gt_copy_engine_setup(xe));
    RUN(XE_STAGE_COPY_BATCH, xe_gt_copy_batch(xe));
    RUN(XE_STAGE_MIGRATE, xe_gt_migrate_setup(xe));
    RUN(XE_STAGE_MIG_CLEAR, xe_gt_migrate_clear(xe));
    RUN(XE_STAGE_MIG_COPY, xe_gt_migrate_copy(xe));
    RUN(XE_STAGE_MIG_FRESH, xe_gt_migrate_fresh(xe));

    if (xe->level < XE_LEVEL_CLIENT)
        return 0;

    RUN(XE_STAGE_DEFAULT_LRC, xe_gt_record_default_lrcs(xe));
    RUN(XE_STAGE_CLIENT_OPEN, xe_gt_client_open(xe));
    RUN(XE_STAGE_CLIENT_EXEC, xe_gt_client_exec(xe));
    RUN(XE_STAGE_CLIENT_ISOLATION, xe_gt_client_isolation(xe));
    RUN(XE_STAGE_CLIENT_CLOSE, xe_gt_client_close(xe));

    if (xe->level < XE_LEVEL_IRQ)
        return 0;
    if (!xe_irq_wanted(xe)) {
        xe_info(xe, "irq=0: no interrupt is taken; every wait polls, as at level 6");
        return 0;
    }

    RUN(XE_STAGE_IRQ_INSTALL, xe_gt_irq_install(xe));
    RUN(XE_STAGE_IRQ_GUC, xe_gt_irq_guc(xe));
    RUN(XE_STAGE_IRQ_ENGINE, xe_gt_irq_engine(xe));
    RUN(XE_STAGE_IRQ_CLIENT, xe_gt_irq_client(xe));

    if (xe->level < XE_LEVEL_STATE)
        return 0;

    /*
     * Level 8. With st-go-on a stage that fails does not end the run: the stages after it are tried as well, so
     * that one run on a card says what the card makes of each of them. The run then ends as failed, at the first
     * stage that did, and serves nobody.
     */
#define RUN_STATE(stage_, call_)                                        \
    do {                                                                \
        xe_os_checkpoint(xe->os, xe_stage_name(stage_));                \
        ret = (call_);                                                  \
        if (ret && !xe->opt.state_go_on)                                \
            goto fail;                                                  \
        if (ret) {                                                      \
            xe_err(xe, "st-go-on: stage %d (%s) failed, error %d; the stages after it are tried all the same", \
                   (int)(stage_), xe_stage_name(stage_), -ret);         \
            xe_state_test_abort(xe);                                    \
            if (!first_error)                                           \
                first_error = ret;                                      \
        } else if (!first_error && xe->reached < (stage_)) {            \
            xe->reached = (stage_);                                     \
        }                                                               \
        if (xe->opt.stop_after && (unsigned int)(stage_) >= xe->opt.stop_after) \
            goto state_end;                                             \
    } while (0)

    RUN_STATE(XE_STAGE_WA_GT, xe_gt_state_wa_gt(xe));
    RUN_STATE(XE_STAGE_WA_ENGINE, xe_gt_state_wa_engine(xe));
    RUN_STATE(XE_STAGE_WA_WHITELIST, xe_gt_state_wa_whitelist(xe));
    RUN_STATE(XE_STAGE_WA_LRC, xe_gt_state_wa_lrc(xe));
    RUN_STATE(XE_STAGE_MOCS, xe_gt_state_mocs(xe));
    RUN_STATE(XE_STAGE_GUC_PC, xe_gt_state_guc_pc(xe));
    RUN_STATE(XE_STAGE_JOB_TIMER, xe_gt_state_job_timer(xe));
#undef RUN_STATE
#undef RUN

state_end:
    if (first_error) {
        /* the last stage may have passed, and would have let processes in */
        xe->serving = false;
        ret = first_error;
        goto fail;
    }
    if (xe->opt.stop_after && xe->reached >= xe->opt.stop_after) {
        xe_info(xe, "stopping after stage %s, as the config asks", xe_stage_name(xe->reached));
        xe_client_test_abort(xe);
        xe_state_test_abort(xe);
        return 0;
    }
    if (xe->serving && xe->reached == XE_STAGE_JOB_TIMER)
        (void)xe_gt_compute_init(xe);
    if (xe->opt.media && xe->serving && xe->reached == XE_STAGE_JOB_TIMER)
        device_media(xe);
    return 0;

fail:
    /* Stages run in order, so the one that failed is the one after the last that completed. */
    xe->failed = xe->reached + 1;
    xe->error = ret;
    xe_err(xe, "stopped at stage %d (%s), error %d; last completed stage: %s", xe->failed,
           xe_stage_name(xe->failed), -ret, xe_stage_name(xe->reached));
    return ret;
}

void xe_device_remove(struct xe_device *xe)
{
    /* (what a sleep kept, if the wake never came: system memory, nothing of the card's) */
    xe_pm_release(xe);
    if (xe->reached < XE_STAGE_GGTT)
        return;
    /*
     * The timer and the interrupt first: from here on nothing is announced, and what follows waits by polling, as
     * it did when it was written. Then contexts and engines (they need the GuC to let go of them); with the GuC stopped nothing
     * on the card walks a page table or uses a buffer, so what is left of those goes next; then the GuC's own
     * memory.
     */
    xe_job_timer_uninstall(xe);
    xe_irq_uninstall(xe);
    /* what this driver lit goes dark before the video memory its framebuffer is in is given up */
    xe_display_fini(xe);
    xe_gt_fini(xe);
    xe_pt_pool_fini(xe);
    xe_ttm_vram_mgr_fini(xe);
    xe_huc_fini(xe);
    xe_guc_fini(xe);
}
