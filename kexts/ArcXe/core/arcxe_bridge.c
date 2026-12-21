// SPDX-License-Identifier: MIT
/* The C side of arcxe_bridge.h: flattens struct xe_device into types the IOKit side can read. */
#include <string.h>

#include "xe_core.h"
#include "arcxe_bridge.h"

size_t arcxe_core_size(void)
{
    return sizeof(struct xe_device);
}

unsigned int arcxe_core_max_level(void)
{
    return XE_LEVEL_MAX;
}

void arcxe_core_init(void *core, struct xe_os *os, unsigned int level)
{
    xe_device_init(core, os, level);
}

void arcxe_core_set_options(void *core, const struct ArcXeOptions *opt)
{
    const struct xe_options o = {
        .skip_pcode = opt->skipPcode,
        .settle_ms = opt->settleMs,
        .stop_after = opt->stopAfter,
        .fw_timeout_ms = opt->fwTimeoutMs,
        .no_slpc = opt->noSlpc,
        .skip_ct_probe = opt->skipCtProbe,
        .ggtt_batch = opt->ggttBatch,
        .batch_timeout_ms = opt->batchTimeoutMs,
        .guc_log_level = opt->gucLogLevel,
        .keep_context = opt->keepContext,
        .only_rcs = opt->onlyRcs,
        .skip_reg_sr = opt->skipRegSr,
        .simple_ring = opt->simpleRing,
        .no_engine_check = opt->noEngineCheck,
        .mem_no_scratch = opt->memNoScratch,
        .mem_big_mb = opt->memBigMb,
        .mem_no_inval = opt->memNoInval,
        .mem_keep = opt->memKeep,
        .mem_ro_batch = opt->memRoBatch,
        .mig_size_kb = opt->migSizeKb,
        .mig_no_ccs = opt->migNoCcs,
        .mig_no_identity = opt->migNoIdentity,
        .mig_no_clear = opt->migNoClear,
        .mig_no_lrc_regs = opt->migNoLrcRegs,
        .client_empty_lrc = opt->clientEmptyLrc,
        .client_no_fw = opt->clientNoFw,
        .client_job_timeout_ms = opt->clientJobTimeoutMs,
        .client_sysmem_mb = opt->clientSysmemMb,
        .irq_off = opt->irqOff,
        .irq_no_guc = opt->irqNoGuc,
        .irq_no_engine = opt->irqNoEngine,
        .wa_no_gt = opt->waNoGt,
        .wa_no_whitelist = opt->waNoWhitelist,
        .wa_no_lrc = opt->waNoLrc,
        .no_mocs = opt->noMocs,
        .pc_no_start = opt->pcNoStart,
        .pc_gucrc = opt->pcGucRc,
        .no_job_timer = opt->noJobTimer,
        .guc_regset_linux = opt->gucRegsetLinux,
        .state_go_on = opt->stateGoOn,
        .pc_wait_ms = opt->pcWaitMs,
        .no_low_latency = opt->noLowLatency,
        .all_low_latency = opt->allLowLatency,
        .media = opt->media,
        .media_no_irq = opt->mediaNoIrq,
        .media_no_lrc = opt->mediaNoLrc,
        .media_no_huc = opt->mediaNoHuc,
        .display_place_offset = opt->displayPlaceOffset,
        .display_place_bytes = opt->displayPlaceBytes,
        .display_force_ports = opt->displayForcePorts,
        .display_heads = opt->displayHeads,
        .display_place_each = opt->displayPlaceEach,
    };

    xe_device_set_options(core, &o);
}

int arcxe_core_probe(void *core)
{
    return xe_device_probe(core);
}

void arcxe_core_remove(void *core)
{
    xe_device_remove(core);
}

int arcxe_core_identify(uint16_t devid, const char **name)
{
    return xe_device_identify(devid, NULL, name);
}

static void fill_pipe(const struct xe_pipe_state *s, struct ArcXePipeInfo *p)
{
    p->enabled = s->enabled;
    p->planeEnabled = s->plane_enabled;
    p->linear = s->plane_linear;
    p->xrgb8888 = s->plane_xrgb8888;
    p->hactive = s->hactive;
    p->vactive = s->vactive;
    p->htotal = s->htotal;
    p->vtotal = s->vtotal;
    p->planeWidth = s->plane_w;
    p->planeHeight = s->plane_h;
    p->strideBytes = s->stride_bytes;
    p->planeSurf = s->plane_surf;
    p->pte = s->pte;
    p->lmemOffset = s->lmem_offset;
    p->phys = s->phys;
}

void arcxe_core_info(const void *core, struct ArcXeInfo *info)
{
    const struct xe_device *xe = core;
    unsigned int i;

    memset(info, 0, sizeof(*info));
    info->level = xe->level;
    info->reached = xe->reached;
    info->failed = xe->failed;
    info->error = xe->error;
    info->name = xe->name;
    info->reachedName = xe_stage_name(xe->reached);
    info->failedName = xe_stage_name(xe->failed);
    info->deviceID = xe->devid;
    info->revision = xe->revid;
    info->subplatform = (uint8_t)xe->subplatform;
    info->vramActual = xe->vram.actual_size;
    info->vramUsable = xe->vram.usable_size;
    info->vramCpuVisible = xe->vram.cpu_visible;
    info->vramBarStart = xe->vram.io_start;
    info->vramBarSize = xe->vram.io_size;
    info->stolenBase = xe->vram.stolen_base;
    info->stolenSize = xe->vram.stolen_size;
    info->ggttSize = xe->ggtt.size;
    info->ggttWrites = xe->ggtt.writes;
    info->gucMajor = xe->guc.fw.release.major;
    info->gucMinor = xe->guc.fw.release.minor;
    info->gucPatch = xe->guc.fw.release.patch;
    info->gucStatus = xe->guc.status;
    info->gucLoadMs = xe->guc.load_ms;
    info->gucRunning = xe->guc.running;
    info->hwconfigSize = xe->reached >= XE_STAGE_HWCONFIG ? xe->guc.hwconfig_size : 0;
    info->rp0MHz = xe->rp0_mhz;
    info->wopcmGucBase = xe->guc.wopcm.guc_base;
    info->wopcmGucSize = xe->guc.wopcm.guc_size;
    info->wopcmLockedByFirmware = xe->guc.wopcm.locked_by_firmware;
    for (i = 0; i < XE_MAX_PIPES && i < ARCXE_MAX_PIPES; i++)
        fill_pipe(&xe->pipe[i], &info->pipe[i]);

    if (xe->reached >= XE_STAGE_GT_INIT) {
        size_t used = 0;

        info->engineMask = xe->gt.engine_mask;
        info->dssGeometry = xe->gt.g_dss_mask;
        info->dssCompute = xe->gt.c_dss_mask;
        for (i = 0; i < XE_NUM_HW_ENGINES; i++) {
            const char *name = xe->gt.hw_engines[i].name;
            size_t n;

            if (!name)
                continue;
            info->engineCount++;
            n = strlen(name);
            if (used + n + 2 > sizeof(info->engines))
                continue;
            if (used)
                info->engines[used++] = ' ';
            memcpy(info->engines + used, name, n + 1);
            used += n;
        }
    }
    info->gucFullLoad = xe->guc.full_load;
    info->gucWaFlags = xe->guc.params[GUC_CTL_WA];
    info->gucFeatureFlags = xe->guc.params[GUC_CTL_FEATURE];
    info->gucSubmission = xe->guc.submission_enabled;
    info->ctEnabled = xe_guc_ct_enabled(xe);
    info->ctSent = xe->guc.ct.h2g_sent;
    info->ctReceived = xe->guc.ct.g2h_received;
    info->ctRefused = xe->guc.ct.fast_req_failures;
    info->ctLastError = xe->guc.ct.last_error;
    info->ctLastHint = xe->guc.ct.last_hint;
    info->engineReady = xe->gt.hw_engines[XE_HW_ENGINE_RCS0].ring_enabled;
    info->batchRan = xe->reached >= XE_STAGE_CONTEXT && xe->selftest.seqno != 0;
    info->batchPassed = xe->selftest.passed;
    info->batchPageTables = !xe->opt.ggtt_batch;
    info->batchValue = xe->selftest.value;
    info->batchResult = xe->selftest.result;
    info->batchMicroseconds = xe->selftest.exec_us;
    info->gucResets = xe->guc.resets_seen;
    info->gucCatErrors = xe->guc.cat_errors_seen;

    {
        const struct xe_memtest *m = &xe->memtest;

        info->memManagerReady = xe->vram_mgr.ready;
        info->memFree = xe->vram_mgr.avail;
        info->memFreeVisible = xe->vram_mgr.visible_avail;
        info->memReserved = xe->vram_mgr.reserved;
        info->memAllocations = xe->vram_mgr.live;
        info->memBuffers = xe->bos_live;
        info->memPageTables = xe->pt_pool.tables;
        info->memPageTablesTotal = xe->pt_pool.tables_total;
        info->memObjectsOk = m->objects_ok;
        info->memBindOk = m->bind_ok;
        info->memBatchOk = m->batch_ok;
        info->memScratch = m->scratch;
        info->memScratchOk = m->scratch_ok;
        info->memRebindOk = m->rebind_ok;
        info->memHiddenBeyondBar = m->hidden_beyond_bar;
        info->memChecks = m->checks;
        info->memMismatches = m->mismatches;
        info->memJobs = m->jobs;
        info->memBarChecks = m->bar_checks;
        for (i = 0; i < 3; i++)
            info->memMicroseconds[i] = m->exec_us[i];
        info->memInvalidations = m->invalidations;
        info->heapFailures = xe->heap_fail;
    }

    {
        const struct xe_copytest *c = &xe->copytest;
        const struct xe_migtest *t = &xe->migtest;
        const struct xe_migrate *mig = xe->migrate;

        info->copyEngineReady = xe->gt.hw_engines[XE_HW_ENGINE_BCS0].ring_enabled;
        info->gucIdsInUse = xe->guc.submission_state.idm.used;
        info->copyBatchPassed = c->passed;
        for (i = 0; i < 2; i++) {
            info->copyBatchValue[i] = c->value[i];
            info->copyBatchResult[i] = c->result[i];
        }
        info->copyBatchMicroseconds = c->exec_us;
        if (mig) {
            info->migReady = !mig->failed;
            info->migFailed = mig->failed;
            info->migGucId = mig->q ? mig->q->guc_id : 0;
            info->migJobs = mig->jobs;
            info->migClears = mig->clears;
            info->migCopies = mig->copies;
            info->migPtes = mig->ptes_emitted;
            info->migCcsBlits = mig->ccs_blits;
            info->migBytesCleared = mig->bytes_cleared;
            info->migBytesCopied = mig->bytes_copied;
        }
        info->migTestBytes = t->size;
        info->migProbeOk = t->probe_ok;
        info->migClearOk = t->clear_ok;
        info->migCopyOk = t->copy_ok;
        info->migFreshOk = t->fresh_ok;
        info->migSamples = t->samples;
        info->migChecks = t->checks;
        info->migMismatches = t->mismatches;
        info->migRenderJobs = t->jobs;
        info->migDirtyBeyondBar = t->dirty_beyond_bar;
        info->migMidBeyondBar = t->mid_beyond_bar;
        info->migFreshSamePlace = t->fresh_same_place;
        info->migClearMicroseconds = t->clear_us;
        info->migCopyMicroseconds[0] = t->copy_us[0];
        info->migCopyMicroseconds[1] = t->copy_us[1];
        info->migFreshMicroseconds = t->fresh_us;
        for (i = 0; i < 4; i++)
            info->migPasses[i] = t->passes[i];
    }

    {
        const struct xe_clienttest *t = &xe->clienttest;

        if (xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER])
            info->defaultLrcRenderBytes = (uint32_t)xe_gt_lrc_size(XE_ENGINE_CLASS_RENDER);
        if (xe->gt.default_lrc[XE_ENGINE_CLASS_COPY])
            info->defaultLrcCopyBytes = (uint32_t)xe_gt_lrc_size(XE_ENGINE_CLASS_COPY);
        info->referenceClockHz = xe->gt.reference_clock;
        info->euMaskPerDss = xe->gt.eu_mask_per_dss;
        info->l3BankMask = xe->gt.l3_bank_mask;
        info->serving = xe->serving;
        info->wedged = xe->wedged;
        info->clients = xe->nfiles;
        info->clientContexts = xe->user_queues;
        info->clientJobs = xe->client_jobs;
        info->clientBans = xe->client_bans;
        info->clientSysmemBytes = xe->sysmem_user_bytes;
        info->clientSysmemLimit = xe_sysmem_limit(xe);
        info->ctOpenOk = t->open_ok;
        info->ctExecOk = t->exec_ok;
        info->ctIsolationOk = t->isolation_ok;
        info->ctCloseOk = t->close_ok;
        info->ctChecks = t->checks;
        info->ctMismatches = t->mismatches;
        info->ctJobs = t->jobs;
        info->ctCalls = t->calls;
        info->ctQueries = t->queries_ok;
        info->ctRegsChecked = t->regs_checked;
        info->ctRegsLeaked = t->regs_leaked;
        info->ctMemIsolated = t->mem_isolated;
        info->ctHandlesIsolated = t->handles_isolated;
        info->ctTargetBeyondBar = t->target_beyond_bar;
        for (i = 0; i < 4; i++)
            info->ctMicroseconds[i] = t->exec_us[i];
    }

    {
        /* the video engines (xe_media.c) */
        const struct xe_mediatest *m = &xe->media;
        const struct xe_hw_engine *hwe;
        unsigned int id, n = 0;
        size_t used = 0;

        info->mdWanted = xe->opt.media;
        info->mdOffered = m->offered;
        info->mdIrq = m->irq;
        info->mdEnginesOk = m->engines_ok;
        info->mdBatchOk = m->batch_ok;
        info->mdLrcOk = m->lrc_ok;
        info->mdClientOk = m->client_ok;
        info->mdFailedStage = (uint32_t)m->failed;
        info->mdFailedName = m->failed ? xe_stage_name(m->failed) : "";
        info->mdError = m->error;
        info->mdEngines = m->engines;
        info->mdDecoders = m->decoders;
        info->mdEnhancers = m->enhancers;
        info->mdEngineRegisters = m->engine_checked;
        info->mdEngineRegistersWrong = m->engine_mismatches;
        info->mdWhitelistEntries = m->whitelist_entries;
        info->mdBatchInterrupts = m->batch_irqs;
        for (i = 0; i < 12; i++)
            info->mdBatchMicroseconds[i] = m->batch_us[i];
        info->mdLrcClasses = m->lrc_classes;
        info->mdLrcJobs = m->lrc_jobs;
        info->mdClientListed = m->client_engines_listed;
        info->mdClientContexts = m->client_queues;
        info->mdClientJobs = m->client_jobs;
        info->mdClientValues = m->client_values;
        info->mdClientWrong = m->client_wrong;
        info->mdClientSpread = m->client_spread;
        info->hucWanted = xe_huc_wanted(xe);
        info->hucPlace = xe->huc.have_place;
        info->hucPlaceOffset = xe->huc.place;
        info->hucRunning = xe->huc.running;
        info->hucFoundRunning = xe->huc.found_running;
        info->hucPxpWasReady = xe->huc.pxp_was_ready;
        info->hucLoads = xe->huc.loads;
        info->hucMajor = xe->huc.version.major;
        info->hucMinor = xe->huc.version.minor;
        info->hucPatch = xe->huc.version.patch;
        info->hucBuild = xe->huc.build;
        info->hucBytes = (uint32_t)xe->huc.size;
        info->hucLoadMicroseconds = xe->huc.load_us;
        info->hucRestartMicroseconds = xe->huc.pxp_wait_us;
        info->hucPxpStatus = xe->huc.pxp_status;
        info->hucStatus1 = xe->huc.fwsts1;
        info->hucStatus5 = xe->huc.fwsts5;
        info->hucLoadInfo = xe->huc.load_info;
        info->hucError = xe->huc.error;
        info->hucFailedAt = xe->huc.failed_at ? xe->huc.failed_at : "";
        info->heciFailedAt = xe->heci.failed_at ? xe->heci.failed_at : "";
        info->heciResets = xe->heci.resets;
        info->heciSent = xe->heci.sent;
        info->heciReceived = xe->heci.received;
        info->heciStray = xe->heci.stray;
        info->heciTimeouts = xe->heci.timeouts;
        info->heciClients = xe->heci.nclients;
        info->heciHostCsr = xe->heci.last_hcsr;
        info->heciFirmwareCsr = xe->heci.last_mecsr;
        info->heciBusMajor = xe->heci.major;
        info->heciBusMinor = xe->heci.minor;
        info->computeOffered = xe->gt.ccs_offered;
        info->mdNames[0] = 0;
        for (id = 0; id < XE_NUM_HW_ENGINES; id++) {
            size_t len;

            hwe = &xe->gt.hw_engines[id];
            if (!hwe->name || !hwe->ring_enabled || !xe_hw_engine_is_media(hwe) || n >= 12)
                continue;
            info->mdUserInterrupts[n] = hwe->irq_user;
            info->mdClientContextsNow[n] = hwe->user_queues;
            len = strlen(hwe->name);
            if (used + len + 2 < sizeof(info->mdNames)) {
                if (used)
                    info->mdNames[used++] = ' ';
                memcpy(info->mdNames + used, hwe->name, len + 1);
                used += len;
            }
            n++;
        }
    }

    {
        const struct xe_statetest *t = &xe->statetest;
        const struct xe_guc_pc *pc = &xe->guc.pc;
        const struct xe_job_timer *timer = &xe->job_timer;

        info->stepping = xe_step_name(xe->info.step_graphics);
        info->waOutOfBand = (uint32_t)xe->gt.wa_active.oob;
        info->waGt = (uint32_t)xe->gt.wa_active.gt;
        info->waEngine = (uint32_t)xe->gt.wa_active.engine;
        info->waContext = (uint32_t)xe->gt.wa_active.lrc;
        info->stGtOk = t->gt_ok;
        info->stEngineOk = t->engine_ok;
        info->stWhitelistOk = t->whitelist_ok;
        info->stContextOk = t->lrc_ok;
        info->stMocsOk = t->mocs_ok;
        info->stPcOk = t->pc_ok;
        info->stTimerOk = t->timer_ok;
        info->stGtEntries = t->gt_entries;
        info->stGtChecked = t->gt_checked;
        info->stGtWrong = t->gt_mismatches;
        info->stGtWorkarounds = t->gt_was;
        info->stGtTunings = t->gt_tunings;
        info->stMediaWells = t->media_wells;
        info->stTileRegister = t->tile_wa;
        for (i = 0; i < 2; i++) {
            info->stEngineEntries[i] = t->engine_entries[i];
            info->stEngineChecked[i] = t->engine_checked[i];
            info->stEngineWrong[i] = t->engine_mismatches[i];
            info->stWlEntries[i] = t->wl_entries[i];
            info->stWlSlotsOk[i] = t->wl_slots_ok[i];
            info->stWlSlotsWrong[i] = t->wl_slots_bad[i];
            info->stLrcEntries[i] = t->lrc_entries[i];
        }
        info->stWlReadAllowed = t->wl_read_allowed;
        info->stWlReadDropped = t->wl_read_dropped;
        info->stWlOtherRead = t->wl_other_read;
        info->stLrcInImage = t->lrc_in_image;
        info->stLrcImageOk = t->lrc_image_ok;
        info->stLrcDirtied = t->lrc_dirtied;
        info->stLrcContextChecked = t->lrc_ctx_checked;
        info->stLrcContextOk = t->lrc_ctx_ok;
        info->stLrcUserRead = t->lrc_user_read;
        info->stLrcUserOk = t->lrc_user_ok;
        info->stGtUnsetFound = t->gt_unset_found;
        info->stGtUnsetFoundFirst = t->gt_unset_found_first;
        info->stGtUnsetSlept = t->gt_unset_slept;
        info->stGtUnsetSleptFirst = t->gt_unset_slept_first;
        info->stGtUnsetReset = t->gt_unset_reset;
        info->stGtUnsetResetFirst = t->gt_unset_reset_first;
        info->stWlRefusedBefore = t->wl_refused_before;
        info->stWlProven = t->wl_proven;
        info->stWlTimestampBefore = t->wl_before[2];
        info->stWlTimestampAfter = t->wl_after[2];
        info->stWlTestRan = t->wl_test_ran;
        info->stWlTestShown = t->wl_test_shown;
        info->stWlTestRegister = t->wl_test_reg;
        info->stWlTestSlot = t->wl_test_slot;
        info->stWlTestValue = t->wl_test_mmio;
        info->stWlTestBefore = t->wl_test_before;
        info->stWlTestWith = t->wl_test_with;
        info->stWlTestAfter = t->wl_test_after;
        info->stLrcUserRefused = t->lrc_user_refused;
        info->stLrcUserInImage = t->lrc_user_in_image;
        info->stLrcUserImageOk = t->lrc_user_image_ok;
        info->stSvgBefore = t->svg_in_old;
        info->stSvgAfter = t->svg_in_new;
        info->stMocsRegisters = t->mocs_regs;
        info->stMocsRegistersOk = t->mocs_ok_regs;
        info->stMocsFirstBefore = t->mocs_before0;
        info->pcStarted = pc->started;
        info->pcGucRc = pc->gucrc;
        info->pcState = t->pc_state;
        info->pcStartMicroseconds = t->pc_start_us;
        info->pcRp0 = pc->rp0_freq;
        info->pcRpe = pc->rpe_freq;
        info->pcRpn = pc->rpn_freq;
        info->pcMin = t->pc_min;
        info->pcMax = t->pc_max;
        info->pcFreqIdle = t->pc_freq_idle;
        info->pcFreqLoadMin = t->pc_freq_load_min;
        info->pcFreqLoadMax = t->pc_freq_load_max;
        info->pcRequestedIdle = t->pc_req_idle;
        info->pcRequestedLoad = t->pc_req_load;
        info->pcReadings = t->pc_load_passes;
        info->timerInstalled = timer->installed;
        info->timerArms = timer->arms;
        info->timerFired = timer->fired;
        info->timerBans = timer->bans;
        info->timerFoundReset = timer->found_reset;
        info->timerRetries = timer->retries;
        info->stTimerLimitMs = t->timer_timeout_ms;
        info->stTimerBanMicroseconds = t->timer_ban_us;
        info->stTimerResets = t->timer_resets;
        info->stTimerJobAfter = t->timer_after_ok;
        info->stResetEngineWrong = t->reset_engine_mismatches;
        info->stResetSlotsWrong = t->reset_slots_bad;
        info->stResetMocsWrong = t->reset_mocs_bad;
        info->gucEngineResets = xe->guc.resets_seen;
    }

    {
        const struct xe_irq *irq = &xe->irq;
        const struct xe_irqtest *t = &xe->irqtest;
        unsigned int j;

        info->irqInstalled = irq->installed;
        info->irqEnabled = irq->enabled;
        info->irqGuc = irq->guc_enabled;
        info->irqEngines = irq->hwe_enabled;
        info->irqStorm = irq->storm;
        info->irqLostDevice = irq->lost_device;
        info->irqFoundTile = irq->found_tile;
        info->irqFoundMaster = irq->found_master;
        info->irqFoundRenderEnable = irq->found_render_enable;
        info->irqFoundGucEnable = irq->found_guc_enable;
        info->irqHandled = irq->handled;
        info->irqEmpty = irq->runs_empty;
        info->irqWhileOff = irq->while_disabled;
        info->irqFromGuc = irq->guc;
        info->irqUserRender = xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_user;
        info->irqUserCopy = xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_user;
        for (i = 0; i < XE_NUM_HW_ENGINES; i++)
            info->irqOtherEngine += xe->gt.hw_engines[i].irq_other;
        info->irqUnknown = irq->unknown + irq->guc_other;
        info->irqNotGt = irq->foreign;
        info->irqLastNotGt = irq->last_foreign;
        info->irqInvalidIdentity = irq->invalid_identity;
        info->irqSleeps = irq->sleeps;
        info->irqWoken = irq->woken;
        info->irqByClock = irq->timeouts;
        info->irqPolled = irq->polled;
        info->irqMissed = irq->missed;
        info->irqWakes = irq->wakes;
        info->itInstallOk = t->install_ok;
        info->itGucOk = t->guc_ok;
        info->itEngineOk = t->engine_ok;
        info->itClientOk = t->client_ok;
        info->itQuietMicroseconds = t->quiet_us;
        info->itQuietInterrupts = t->quiet_irqs;
        info->itGucRequests = t->guc_requests;
        info->itGucInterrupts = t->guc_irqs;
        info->itGucWoken = t->guc_woken;
        info->itGucMicroseconds = t->guc_us;
        for (i = 0; i < 2; i++) {
            info->itJobs[i] = t->jobs[i];
            info->itUserInterrupts[i] = t->user_irqs[i];
            info->itJobWoken[i] = t->job_woken[i];
            for (j = 0; j < 4 && j < XE_IRQTEST_JOBS; j++)
                info->itJobMicroseconds[i][j] = t->job_us[i][j];
        }
        info->itClientJobs = t->client_jobs;
        info->itClientSleeps = t->client_sleeps;
        info->itClientWoken = t->client_woken;
        info->itClientAgain = t->client_again;
        info->itClientCalls = t->client_calls;
        for (i = 0; i < 3; i++)
            info->itClientMicroseconds[i] = t->client_us[i];
        info->itChecks = t->checks;
        info->itMismatches = t->mismatches;
    }
}

/* --- clients ------------------------------------------------------------------------------------------------ */

_Static_assert(ARCXE_EAGAIN == XE_EAGAIN, "the bridge's and the core's 'again' are one number");

int arcxe_core_irq_armed(const void *core)
{
    return xe_irq_armed(core);
}

uint32_t arcxe_core_client_sleep_us(const void *core, uint32_t max_us)
{
    return xe_file_again_us(core, max_us);
}

void arcxe_core_client_waited(void *core, int woken)
{
    xe_irq_client_waited(core, woken != 0);
}

int arcxe_core_serving(const void *core)
{
    const struct xe_device *xe = core;

    return xe->serving && !xe->wedged;
}

uint32_t arcxe_core_client_count(const void *core)
{
    return ((const struct xe_device *)core)->nfiles;
}

void arcxe_core_clients_now(const void *core, struct ArcXeClientsNow *now)
{
    const struct xe_device *xe = core;

    now->open = xe->nfiles;
    now->limit = XE_MAX_FILES;
    now->refusedFull = xe->files_refused;
    now->contexts = xe->user_queues;
    now->sysmemBytes = xe->sysmem_user_bytes;
    now->sysmemLimit = xe_sysmem_limit(xe);
    now->sysmemPeak = xe->sysmem_user_peak;
    now->sysmemRefused = xe->sysmem_refused;
    now->visibleBytes = xe->vram_mgr.visible_size;
    now->visibleFree = xe->vram_mgr.visible_avail;
    now->visibleReserve = xe_ttm_vram_mgr_visible_reserve(xe);
    now->visibleSpared = xe->vram_mgr.visible_spared;
    now->pageTables = xe->pt_pool.tables;
}

int arcxe_core_client_open(void *core, void *task, int admin, void **client)
{
    struct xe_file *xef = NULL;
    int ret;

    *client = NULL;
    if (!task)
        return -XE_EINVAL;          /* a process, not the driver */
    ret = xe_file_open(core, task, admin != 0, &xef);
    *client = xef;
    return ret;
}

void arcxe_core_client_close(void *core, void *client)
{
    xe_file_close(core, client);
}

int arcxe_core_client_call(void *core, void *client, uint32_t nr, void *arg, uint32_t size)
{
    return xe_file_ioctl(core, client, nr, arg, size);
}

const void *arcxe_core_hwconfig(const void *core, uint32_t *size)
{
    const struct xe_device *xe = core;

    if (xe->reached < XE_STAGE_HWCONFIG || !xe->guc.hwconfig.cpu) {
        *size = 0;
        return NULL;
    }
    *size = xe->guc.hwconfig_size;
    return xe->guc.hwconfig.cpu;
}

int arcxe_core_boot_display(const void *core, struct ArcXeBootDisplay *out)
{
    const struct xe_device *xe = core;
    const struct xe_pipe_state *pipe;
    unsigned int index = 0;

    if (out->version != ARCXE_BOOT_DISPLAY_VERSION)
        return -XE_EINVAL;
    memset(&out->info, 0, sizeof(out->info));
    out->pipe = 0;
    if (xe->reached < XE_STAGE_DISPLAY) {
        /* either still starting or stopped before the display was read; the caller tells the two apart */
        out->state = kArcXeBootDisplayNotReady;
        return 0;
    }
    pipe = xe_display_boot_pipe(xe, &index);
    if (!pipe) {
        out->state = kArcXeBootDisplayNone;
        return 0;
    }
    out->state = kArcXeBootDisplayValid;
    out->pipe = index;
    fill_pipe(pipe, &out->info);
    return 0;
}

uint32_t arcxe_core_client_call_size(uint32_t nr)
{
    return xe_file_ioctl_size(nr);
}

int arcxe_core_client_is_sync_wait(uint32_t nr)
{
    return xe_file_is_sync_wait(nr) ? 1 : 0;
}

/* --- mode setting ------------------------------------------------------------------------------------------- */
_Static_assert(ARCXE_DISPLAY_HEADS == XE_DISPLAY_HEADS, "the bridge and the core count the same heads");
_Static_assert(ARCXE_SCANOUT_SLOTS == XE_SCANOUT_SLOTS, "the bridge and the core count the same scanout slots");
_Static_assert(ARCXE_SECOND_PLACE_BYTES == XE_HEAD_PLACE_BYTES, "a head's part of the kept place is one size on both sides");

/* A framebuffer is video memory: nothing can be lit before the manager of it is up (level 4). */
static bool display_possible(const struct xe_device *xe)
{
    return xe->reached >= XE_STAGE_MEM_OBJECTS && xe->vram_mgr.ready && !xe->wedged;
}

int arcxe_core_display_boot_place(const void *core, uint64_t *vramOffset, uint64_t *capacity)
{
    const struct xe_device *xe = core;
    const struct xe_pipe_state *pipe = xe_display_boot_pipe(xe, NULL);
    u64 end, limit;

    if (!pipe || !display_possible(xe) || !pipe->plane_linear || !pipe->plane_xrgb8888 || !pipe->pte_lmem || !pipe->phys)
        return -XE_ENODEV;
    /* what the memory manager kept for it (xe_ttm_vram_mgr_init), as far as the CPU reaches and short of stolen memory */
    end = xe_ttm_vram_mgr_boot_fb_end(pipe);
    limit = xe->vram_mgr.visible_size;
    if (xe->vram.stolen_base && xe->vram.stolen_base < limit)
        limit = xe->vram.stolen_base;
    if (end > limit)
        end = limit;
    if ((pipe->lmem_offset & (XE_PAGE_SIZE - 1)) || end <= pipe->lmem_offset)
        return -XE_ENODEV;
    *vramOffset = pipe->lmem_offset;
    *capacity = ALIGN_DOWN(end - pipe->lmem_offset, (u64)SZ_64K);
    return *capacity ? 0 : -XE_ENODEV;
}

int arcxe_core_display_up(void *core)
{
    struct xe_device *xe = core;
    int ret;

    if (!display_possible(xe))
        return -XE_ENODEV;
    ret = xe_display_init(xe);
    if (ret)
        return ret;
    return xe_display_detect(xe);
}

void arcxe_core_display_set_fb_10bit(void *core, bool on)
{
    xe_display_set_fb_10bit(core, on);
}

int arcxe_core_display_modeset(void *core, uint32_t head, const struct ArcXeDisplayRequest *req)
{
    struct xe_device *xe = core;
    const struct xe_display_request r = {
        .port = req->port, .width = req->width, .height = req->height, .refresh_hz = req->refreshHz,
        .fb_width = req->fbWidth, .fb_height = req->fbHeight, .bpc = (u8)req->bpc, .max_rate = req->maxRate,
        .max_lanes = (u8)req->maxLanes, .plane_off = req->planeOff != 0, .mode_index = req->modeIndex,
        .fb_fixed = req->fbFixed != 0, .fb_vram_offset = req->fbVramOffset, .fb_capacity = req->fbCapacity,
        .hdmi_level_plus1 = (u8)(req->hdmiLevel <= 10 ? req->hdmiLevel : 0), .hdmi_dvi = req->hdmiDvi != 0,
    };

    if (!display_possible(xe) || !xe->display.hw_ready)
        return -XE_ENODEV;
    return xe_display_modeset(xe, head, &r);
}

int arcxe_core_display_plane_on(void *core, uint32_t head)
{
    return xe_display_plane_on(core, head);
}

int arcxe_core_display_check(void *core, uint32_t head, uint32_t waitMs)
{
    return xe_display_check(core, head, waitMs);
}

void arcxe_core_display_off(void *core)
{
    xe_display_disable(core);
}

void arcxe_core_display_head_off(void *core, uint32_t head)
{
    xe_display_head_off(core, head);
}

int arcxe_core_display_power(void *core, uint32_t head, int on)
{
    struct xe_device *xe = core;

    if (!display_possible(xe) || !xe->display.hw_ready)
        return -XE_ENODEV;
    return xe_display_head_power(xe, head, on != 0);
}

static void (*g_disp_irq_cb)(void *ctx, uint32_t vblankHeads, uint32_t flipHeads, int hpd);
static void *g_disp_irq_ctx;

static void disp_irq_trampoline(void *ctx, u32 vblank_heads, u32 flip_heads, bool hpd)
{
    (void)ctx;
    if (g_disp_irq_cb)
        g_disp_irq_cb(g_disp_irq_ctx, vblank_heads, flip_heads, hpd ? 1 : 0);
}

void arcxe_core_display_set_irq_cb(void *core,
                                   void (*cb)(void *ctx, uint32_t vblankHeads, uint32_t flipHeads, int hpd),
                                   void *ctx)
{
    struct xe_device *xe = core;

    g_disp_irq_cb = cb;
    g_disp_irq_ctx = ctx;
    xe->display.irq_cb = cb ? disp_irq_trampoline : NULL;
    xe->display.irq_ctx = NULL;
}

void arcxe_core_display_irq_stats(const void *core, struct ArcXeDisplayIrqStats *out)
{
    const struct xe_device *xe = core;
    const struct xe_display *d = &xe->display;
    unsigned int i;

    memset(out, 0, sizeof(*out));
    out->enabled = d->irq_enabled ? 1u : 0u;
    out->hpd = d->irq_hpd;
    for (i = 0; i < XE_DISPLAY_HEADS && i < ARCXE_DISPLAY_HEADS; i++) {
        out->vblank[i] = d->irq_vblank[i];
        out->flip[i] = d->irq_flip[i];
    }
}

int arcxe_core_scanout_pin(void *core, void *task, uint64_t gpuAddress, uint32_t width, uint32_t height, uint32_t rowBytes)
{
    struct xe_device *xe = core;
    struct xe_bo *bo;
    u64 offset = 0;

    if (!display_possible(xe) || !xe->display.hw_ready)
        return -XE_ENODEV;
    bo = xe_file_bo_at(xe, task, gpuAddress, &offset);
    if (!bo)
        return -XE_EINVAL;
    return xe_display_scanout_pin(xe, bo, offset, width, height, rowBytes);
}

void arcxe_core_scanout_unpin(void *core, uint32_t slot)
{
    xe_display_scanout_unpin(core, slot);
}

int arcxe_core_display_flip(void *core, uint32_t head, uint32_t slot)
{
    struct xe_device *xe = core;

    if (!display_possible(xe))
        return -XE_ENODEV;
    return xe_display_flip(xe, head, slot);
}

int arcxe_core_display_flip_done(void *core, uint32_t head)
{
    struct xe_device *xe = core;

    return display_possible(xe) ? xe_display_flip_done(xe, head) : 1;
}

void arcxe_core_display_unflip(void *core, uint32_t head)
{
    xe_display_unflip(core, head, false);
}

int arcxe_core_display_cursor_image(void *core, uint32_t head, const uint32_t *image, uint32_t w, uint32_t h)
{
    struct xe_device *xe = core;

    if (!display_possible(xe))
        return -XE_ENODEV;
    return xe_display_cursor_image(xe, head, image, w, h);
}

int arcxe_core_display_cursor_move(void *core, uint32_t head, int32_t x, int32_t y, int visible)
{
    struct xe_device *xe = core;

    if (!display_possible(xe))
        return -XE_ENODEV;
    return xe_display_cursor_move(xe, head, x, y, visible != 0);
}

int arcxe_core_scanout_showable(const void *core, uint32_t slot)
{
    const struct xe_device *xe = core;

    return display_possible(xe) ? xe_display_scanout_showable(xe, slot) : -1;
}

void arcxe_core_display_flip_state(const void *core, struct ArcXeFlipState *out)
{
    const struct xe_device *xe = core;
    const struct xe_display *d = &xe->display;
    unsigned int i;

    memset(out, 0, sizeof(*out));
    out->pins = d->scanout_pins;
    out->unpins = d->scanout_unpins;
    out->refused = d->scanout_refused;
    out->deferred = d->scanout_deferred;
    for (i = 0; i < XE_SCANOUT_SLOTS; i++)
        out->pinned += d->scanout[i].bo != NULL;
    for (i = 0; i < XE_DISPLAY_HEADS; i++) {
        const struct xe_display_head *h = &d->head[i];

        out->head[i].active = h->active;
        out->head[i].flipped = h->flipped;
        out->head[i].slot = h->flip_slot;
        out->head[i].flips = h->flips;
        out->head[i].unflips = h->unflips;
        out->head[i].cursorOn = h->cursor.on;
        out->head[i].cursorSide = h->cursor.size;
        out->head[i].cursorImages = h->cursor.images;
        out->head[i].cursorMoves = h->cursor.moves;
        out->head[i].cursorShown = h->cursor.shown;
        out->head[i].cursorHidden = h->cursor.hidden;
        out->head[i].cursorX = h->cursor.x;
        out->head[i].cursorY = h->cursor.y;
    }
}

int arcxe_core_display_kept_place(const void *core, uint32_t head, uint64_t *vramOffset, uint64_t *bytes)
{
    const struct xe_device *xe = core;
    u64 at, n;

    if (!display_possible(xe) || !xe_display_kept_place(xe, head, &at, &n))
        return -XE_ENODEV;
    *vramOffset = at;
    *bytes = n;
    return 0;
}

int arcxe_core_display_boot_port(const void *core)
{
    return xe_display_boot_port(core);
}

int arcxe_core_display_place(void *core, uint32_t head, uint64_t bytes, uint64_t *vramOffset)
{
    struct xe_device *xe = core;
    u64 at = 0;
    int ret;

    if (!display_possible(xe) || !vramOffset)
        return -XE_ENODEV;
    ret = xe_display_place(xe, head, bytes, &at);
    if (!ret)
        *vramOffset = at;
    return ret;
}

const char *arcxe_core_display_port_name(uint32_t port)
{
    return port < XE_PORT_COUNT ? xe_port_descs[port].name : "?";
}

static void fill_mode(const struct xe_mode *m, struct ArcXeDisplayMode *out)
{
    out->width = m->hdisplay;
    out->height = m->vdisplay;
    out->refreshMilliHz = xe_mode_refresh_mhz(m);
    out->clock = m->clock;
    out->flags = ((m->flags & XE_MODE_PREFERRED) ? ARCXE_MODE_PREFERRED : 0) |
                 ((m->flags & XE_MODE_PHSYNC) ? ARCXE_MODE_PHSYNC : 0) |
                 ((m->flags & XE_MODE_PVSYNC) ? ARCXE_MODE_PVSYNC : 0);
    out->htotal = m->htotal;
    out->hsyncStart = m->hsync_start;
    out->hsyncEnd = m->hsync_end;
    out->vtotal = m->vtotal;
    out->vsyncStart = m->vsync_start;
    out->vsyncEnd = m->vsync_end;
}

uint32_t arcxe_core_display_edid(const void *core, uint32_t port, uint8_t *out, uint32_t cap)
{
    const struct xe_device *xe = core;
    const struct xe_display_port *p;

    if (port >= XE_PORT_COUNT || !out)
        return 0;
    p = &xe->display.ports[port];
    if (!xe_display_port_usable(p) || !p->edid_len || p->edid_len > cap || p->edid_len > sizeof(p->edid))
        return 0;
    memcpy(out, p->edid, p->edid_len);
    return p->edid_len;
}

uint64_t arcxe_core_display_fb_bytes(uint32_t width, uint32_t height, uint32_t *rowBytes)
{
    return xe_display_fb_bytes(width, height, rowBytes);
}

/* The monitor's part of a state: what `mon` is, its modes, and which of them head `h` has lit there (if it has). */
static void fill_monitor(const struct xe_device *xe, const struct xe_display_head *h, const struct xe_display_port *mon,
                         struct ArcXeDisplayState *out)
{
    unsigned int i;

    out->sinkMaxRate = mon->sink.max_rate;
    out->sinkMaxLanes = mon->sink.max_lanes;
    out->dpcdRev = mon->sink.dpcd[0];
    out->sinkHdmiPort = mon->hdmi_sink;
    out->sinkHdmi = mon->info.hdmi;
    out->sinkScdc = mon->info.scdc;
    out->sinkMaxTmds = mon->hdmi_sink ? xe_hdmi_max_tmds(&mon->vbt, &mon->info) : 0;
    out->nmodes = mon->info.nmodes < ARCXE_DISPLAY_MAX_MODES ? mon->info.nmodes : ARCXE_DISPLAY_MAX_MODES;
    for (i = 0; i < sizeof(out->monitor) - 1 && mon->info.name[i]; i++)
        out->monitor[i] = mon->info.name[i];
    out->widthMm = mon->info.width_cm * 10u;
    out->heightMm = mon->info.height_cm * 10u;
    for (i = 0; i < out->nmodes; i++) {
        const struct xe_mode *m = &mon->info.modes[i];

        fill_mode(m, &out->modes[i]);
        if (xe_display_mode_possible(xe, out->monitorPort, m))
            out->modes[i].flags |= ARCXE_MODE_POSSIBLE;
        if (h->active && h->port == out->monitorPort && !out->modeIndex && m->clock == h->mode.clock &&
            m->hdisplay == h->mode.hdisplay && m->vdisplay == h->mode.vdisplay && m->htotal == h->mode.htotal &&
            m->vtotal == h->mode.vtotal)
            out->modeIndex = i + 1;
    }
}

void arcxe_core_display_state(const void *core, uint32_t head, struct ArcXeDisplayState *out)
{
    const struct xe_device *xe = core;
    const struct xe_display *d = &xe->display;
    const struct xe_display_head *h = &d->head[head < XE_DISPLAY_HEADS ? head : 0];
    const struct xe_display_port *mon = NULL;
    unsigned int p, i;
    int auto_port;

    memset(out, 0, sizeof(*out));
    if (head >= XE_DISPLAY_HEADS)
        return;
    out->ready = d->hw_ready;
    out->vbtValid = d->vbt_valid;
    out->tookOver = d->took_over;
    out->cdclk = d->cdclk;
    out->cdclkLiveChanges = d->cdclk_live_changes;
    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        if (d->head[i].active)
            out->heads |= 1u << i;
    /* this head's monitor: the one it has lit, else the first that no other head has, DisplayPort before HDMI */
    auto_port = h->active ? (int)h->port : xe_display_auto_port(d, h);
    for (p = 0; p < XE_PORT_COUNT; p++) {
        if (d->ports[p].connected)
            out->connected |= 1u << p;
        if (xe_display_port_usable(&d->ports[p])) {
            out->sinks |= 1u << p;
            if (d->ports[p].hdmi_sink)
                out->hdmiSinks |= 1u << p;
            if ((int)p == auto_port) {
                mon = &d->ports[p];
                out->monitorPort = p;
            }
        }
        if (d->ports[p].vbt.present && d->ports[p].vbt.lane_reversal)
            out->reversed |= 1u << p;
    }
    out->active = h->active;
    out->port = h->port;
    out->bpc = h->bpc;
    out->scaled = h->scaled;
    if (h->active) {
        fill_mode(&h->mode, &out->mode);
        out->htotal = h->mode.htotal;
        out->vtotal = h->mode.vtotal;
    }
    out->linkRate = h->link.rate;
    out->lanes = h->link.lanes;
    out->pattern = h->link.pattern;
    out->vswing = h->link.vswing[0];
    out->preemph = h->link.preemph[0];
    out->crTries = h->link.cr_tries;
    out->eqTries = h->link.eq_tries;
    out->fbWidth = h->fb.width;
    out->fbHeight = h->fb.height;
    out->fbRowBytes = h->fb.stride;
    out->fbGgtt = h->fb.ggtt;
    out->fbVramOffset = h->fb.vram_offset;
    out->fbBytes = h->fb.bytes;
    out->fbFixed = h->fb.fixed;
    out->modesets = d->modesets;
    out->failures = d->modeset_failures;
    out->trainFailures = d->train_failures;
    out->auxTransfers = d->aux_transfers;
    out->auxRetries = d->aux_retries;
    out->auxFailures = d->aux_failures;
    out->frameCount = h->last_frame_count;
    out->lastError = d->last_error;
    out->hdmi = h->active && h->hdmi;
    out->hdmiLevel = h->hdmi_level;
    out->hdmiMode = h->active && h->hdmi && h->hdmi_mode;
    out->hdmiScrambled = h->active && h->hdmi && h->hdmi_scrambling ? (h->hdmi_high_ratio ? 2 : 1) : 0;
    for (i = 0; i < 6; i++)
        out->avi[i] = h->avi[4 + i];
    out->scdcStatus = h->hdmi ? h->link.status[0] : 0;
    if (out->hdmi)
        out->linkRate = h->mode.clock;
    out->gmbusTransfers = d->gmbus_transfers;
    out->gmbusNaks = d->gmbus_naks;
    out->gmbusTimeouts = d->gmbus_timeouts;
    out->hpdIsr = d->hpd_isr;
    if (mon)
        fill_monitor(xe, h, mon, out);
}

/*
 * The monitor on one port, whichever head has it or none: its name, link limits and modes, in the fields of the
 * state that describe "the monitor" (the rest of *out is zero). 0, or -XE_ENODEV when no monitor this driver can
 * light is known there. For hot-plug, which must choose a mode for a monitor before any head has lit it.
 */
int arcxe_core_display_monitor(const void *core, uint32_t port, struct ArcXeDisplayState *out)
{
    const struct xe_device *xe = core;
    const struct xe_display_port *mon;
    static const struct xe_display_head none;

    memset(out, 0, sizeof(*out));
    if (port >= XE_PORT_COUNT)
        return -XE_ENODEV;
    mon = &xe->display.ports[port];
    if (!xe_display_port_usable(mon))
        return -XE_ENODEV;
    out->ready = xe->display.hw_ready;
    out->monitorPort = port;
    fill_monitor(xe, &none, mon, out);
    return 0;
}

void arcxe_core_display_hotplug_look(void *core, struct ArcXeHotplugPins *out)
{
    struct xe_device *xe = core;
    struct xe_display_hpd hpd;

    memset(out, 0, sizeof(*out));
    if (!display_possible(xe) || !xe->display.hw_ready)
        return;
    if (!xe_display_hpd_look(xe, &hpd))
        return;
    out->ready = 1;
    out->live = hpd.live;
    out->longPulse = hpd.pulse_long;
    out->shortPulse = hpd.pulse_short;
    out->pins = hpd.pins;
    out->ddc = hpd.ddc;
    out->controlDdi = hpd.ctl_ddi;
    out->controlTc = hpd.ctl_tc;
    {
        unsigned int p;

        for (p = 0; p < XE_PORT_COUNT; p++) {
            const struct xe_vbt_port *v = &xe->display.ports[p].vbt;

            if (v->present && v->hdmi && !v->dp)
                out->hdmiPorts |= 1u << p;
        }
    }
}

int arcxe_core_display_detect_port(void *core, uint32_t port, uint32_t *changes)
{
    struct xe_device *xe = core;
    int ret;

    if (!display_possible(xe) || port >= XE_PORT_COUNT)
        return -XE_ENODEV;
    ret = xe_display_detect_port(xe, port);
    if (changes)
        *changes = xe->display.ports[port].changes;
    return ret;
}

uint64_t arcxe_core_display_monitor_key(const void *core, uint32_t port)
{
    return xe_display_monitor_key(core, port);
}

uint32_t arcxe_core_display_heads_lit(const void *core)
{
    const struct xe_device *xe = core;
    uint32_t lit = 0;
    unsigned int i;

    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        if (xe->display.head[i].active)
            lit |= 1u << i;
    return lit;
}

void arcxe_core_display_scaler_limits(uint32_t *maxWidth, uint32_t *maxHeight, uint32_t *maxRateKHz)
{
    *maxWidth = XE_SCALER_MAX_WIDTH;
    *maxHeight = XE_SCALER_MAX_HEIGHT;
    *maxRateKHz = xe_display_max_pixel_rate();
}

uint32_t arcxe_core_display_force_port(void *core, uint32_t port, int on)
{
    struct xe_device *xe = core;

    if (port < XE_PORT_COUNT) {
        if (on)
            xe->display.hpd_force |= 1u << port;
        else
            xe->display.hpd_force &= ~(1u << port);
    }
    return xe->display.hpd_force;
}

int arcxe_core_display_link_check(void *core, uint32_t head)
{
    struct xe_device *xe = core;

    if (!display_possible(xe))
        return -XE_ENODEV;
    return xe_display_link_check(xe, head);
}

int arcxe_core_suspend(void *core)
{
    return xe_pm_suspend(core);
}

int arcxe_core_resume(void *core)
{
    return xe_pm_resume(core);
}

void arcxe_core_pm_state(const void *core, struct ArcXePmState *out)
{
    const struct xe_device *xe = core;
    const struct xe_pm *pm = &xe->pm;

    memset(out, 0, sizeof(*out));
    out->suspended = pm->suspended;
    out->how = pm->how == XE_PM_KEPT ? 1 : pm->how == XE_PM_LOST ? 2 : 0;
    out->suspends = pm->suspends;
    out->resumes = pm->resumes;
    out->failures = pm->failures;
    out->quiesceBans = pm->quiesce_bans;
    out->keptBytes = pm->kept_bytes;
    out->cpuBytes = pm->cpu_bytes;
    out->keptPieces = pm->kept_pieces;
    out->ggttEntries = pm->ggtt_entries;
    out->suspendUs = pm->suspend_us;
    out->saveUs = pm->save_us;
    out->resumeUs = pm->resume_us;
    out->restoreUs = pm->restore_us;
    out->displayUs = pm->display_us;
    out->headsLit = pm->heads_lit;
    out->lastError = pm->last_error;
    out->wedged = xe->wedged;
    if (pm->failed_at) {
        size_t i;

        for (i = 0; i + 1 < sizeof(out->failedAt) && pm->failed_at[i]; i++)
            out->failedAt[i] = pm->failed_at[i];
    }
}

void arcxe_core_media_status(void *core, struct arcxe_media_status *out)
{
    struct xe_device *xe = core;
    const struct xe_mediatest *m = &xe->media;
    unsigned int id;

    memset(out, 0, sizeof(*out));
    out->wanted = xe->opt.media;
    out->failedName = m->failed ? xe_stage_name(m->failed) : "";
    out->error = m->error;
    out->serving = xe->serving && !xe->wedged && !xe->pm.suspended;
    out->offered = m->offered;
    out->huc = xe->huc.running;
    for (id = 0; id < XE_NUM_HW_ENGINES && out->engines < 12; id++) {
        const struct xe_hw_engine *hwe = &xe->gt.hw_engines[id];

        if (!hwe->name || !hwe->ring_enabled || !xe_hw_engine_is_media(hwe))
            continue;
        out->name[out->engines] = hwe->name;
        out->userInterrupts[out->engines] = hwe->irq_user;
        out->contexts[out->engines] = hwe->user_queues;
        out->engines++;
    }
}

void arcxe_core_freq(void *core, uint32_t *actualMHz, uint32_t *minMHz, uint32_t *maxMHz)
{
    struct xe_device *xe = core;
    u32 lo = 0, hi = 0;

    *actualMHz = *minMHz = *maxMHz = 0;
    if (!xe->serving || xe->wedged || xe->pm.suspended)
        return;
    *actualMHz = xe_guc_pc_get_act_freq(xe);
    if (!xe_guc_pc_get_min_freq(xe, &lo))
        *minMHz = lo;
    if (!xe_guc_pc_get_max_freq(xe, &hi))
        *maxMHz = hi;
}

int arcxe_core_freq_floor(void *core, uint32_t mhz)
{
    struct xe_device *xe = core;
    u32 now = 0;
    int ret;

    if (!xe->serving || xe->wedged || xe->pm.suspended)
        return -XE_ENODEV;
    /* (what it was before anybody asked: kept for the way back) */
    if (!xe->guc.pc.floor_before) {
        ret = xe_guc_pc_get_min_freq(xe, &now);
        if (ret)
            return ret;
        xe->guc.pc.floor_before = now;
    }
    return xe_guc_pc_set_min_freq(xe, mhz ? mhz : xe->guc.pc.floor_before);
}
