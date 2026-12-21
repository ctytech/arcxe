// SPDX-License-Identifier: MIT
/*
 * Sleep and wake. In a system sleep (S3) the card loses its power: its configuration space, every register, the GuC,
 * the display engine and all of its video memory (the global GTT's entries and the compression metadata with it).
 * System memory is kept, and with it everything of the driver's that lives there: the contexts' images and rings,
 * the status pages, the GuC's buffers, the default context images. xe_pm_suspend keeps the rest in system memory and
 * xe_pm_resume puts the card back as it was, so that the clients (WindowServer, Metal programs) carry on as if
 * nothing had happened: their buffers hold what they held, at the same places in video memory, mapped at the same
 * addresses, and their contexts are registered with the new GuC when they next submit.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_pm.c (xe_pm_suspend, xe_pm_resume), with what they call: xe_bo_evict_all
 * and xe_bo_restore_kernel / xe_bo_restore_user (xe_bo_evict.c), xe_gt_suspend and xe_gt_resume with do_gt_restart
 * (xe_gt.c), xe_irq_suspend and xe_irq_resume (xe_irq.c), guc_exec_queue_start (xe_guc_submit.c) and
 * intel_display_driver_suspend / _resume. Copyright (c) 2022 Intel Corporation.
 *
 * Differences from Linux: no TTM, so nothing is evicted buffer by buffer. Every range of video memory the manager has
 * handed out (or keeps: the firmware's framebuffer and the heads' places) is copied to system memory as it is, by the
 * copy engine, with its compression metadata (XY_CTRL_SURF_COPY_BLT, as Linux keeps a buffer's CCS pages), and back
 * at wake. The copy engine's own page tables are put back by the CPU first (Linux: xe_bo_restore_kernel, by memcpy),
 * and so are all the other address spaces' tables, which share their chunks with them. The global GTT's entries are
 * read before the sleep and written back as they were (Linux rebuilds its entries from its buffer objects). Clients'
 * jobs are let finish first (Linux stops its schedulers); one that does not, in time, loses its context.
 *
 * The caller (the OS layer) is in the core, and no client may come in from xe_pm_suspend to the end of xe_pm_resume:
 * the card may be off in between. Video memory processes have mapped should not be written meanwhile: what a process
 * writes there after the copy is lost at the wake. (Those mappings are not taken away; the clients' own work is
 * stopped at the core, and WindowServer draws nothing while the displays are asleep.)
 */
#include <string.h>

#include "xe_core.h"
#include "xe_display.h"

/* --- what is kept ------------------------------------------------------------------------------------------------- */

static void pm_free(struct xe_device *xe, struct xe_pm *pm)
{
    u32 i;

    for (i = 0; i < pm->npieces; i++) {
        xe_bo_put(xe, pm->pieces[i].data);
        xe_bo_put(xe, pm->pieces[i].ccs);
    }
    if (pm->pieces)
        xe_os_free(xe->os, pm->pieces, sizeof(*pm->pieces) * pm->pieces_cap);
    pm->pieces = NULL;
    pm->npieces = pm->pieces_cap = 0;
    for (i = 0; i < pm->nggtt; i++) {
        struct xe_pm_ggtt *g = &pm->ggtt[i];

        if (g->ptes)
            xe_os_free(xe->os, g->ptes, (size_t)((g->end - g->start) >> XE_PAGE_SHIFT) * sizeof(u64));
        g->ptes = NULL;
    }
    pm->nggtt = 0;
}

static int piece_add(struct xe_device *xe, struct xe_pm *pm, u64 start, u64 size, volatile u64 *cpu, bool skip)
{
    struct xe_pm_piece *p;

    if (pm->npieces == pm->pieces_cap) {
        const u32 cap = pm->pieces_cap ? 2 * pm->pieces_cap : 64;
        struct xe_pm_piece *bigger = xe_os_alloc(xe->os, sizeof(*bigger) * cap);

        if (!bigger) {
            xe->heap_fail++;
            return -XE_ENOMEM;
        }
        memset(bigger, 0, sizeof(*bigger) * cap);
        if (pm->pieces) {
            memcpy(bigger, pm->pieces, sizeof(*bigger) * pm->npieces);
            xe_os_free(xe->os, pm->pieces, sizeof(*pm->pieces) * pm->pieces_cap);
        }
        pm->pieces = bigger;
        pm->pieces_cap = cap;
    }
    p = &pm->pieces[pm->npieces++];
    memset(p, 0, sizeof(*p));
    p->vram_offset = start;
    p->size = size;
    p->cpu = cpu;
    p->skip = skip;
    return 0;
}

/* Video memory the copy engine reads its own tables and batches from: put back by the CPU, or not at all. */
struct pm_special {
    u64 start, end;
    volatile u64 *cpu;          /* the window the CPU writes it back through; NULL: not kept */
};

/* sp has room for cap ranges: every chunk of page tables (xe->pt_pool.nchunks), the copy engine's tables and batches */
static u32 pm_specials(struct xe_device *xe, struct pm_special *sp, u32 cap)
{
    const struct xe_migrate *m = xe->migrate;
    const struct xe_pt_chunk *c;
    u32 n = 0;

    /*
     * Every chunk of page tables: the copy engine's root is in one, and its walk must find it before the first
     * job. The other address spaces' tables come along: one way back is as good as the other for them.
     */
    for (c = xe->pt_pool.chunks; c && n < cap - 2; c = c->next) {
        sp[n].start = c->offset;
        sp[n].end = c->offset + XE_PT_CHUNK_SIZE;
        sp[n].cpu = (volatile u64 *)c->cpu;
        n++;
    }
    if (m && m->pt_bo && m->pt_cpu) {
        sp[n].start = m->pt_bo->vram_offset;
        sp[n].end = m->pt_bo->vram_offset + m->pt_bo->size;
        sp[n].cpu = (volatile u64 *)m->pt_cpu;
        n++;
    }
    if (m && m->bb_bo) {
        sp[n].start = m->bb_bo->vram_offset;
        sp[n].end = m->bb_bo->vram_offset + m->bb_bo->size;
        sp[n].cpu = NULL;
        n++;
    }
    return n;
}

/*
 * What is in use: everything in [0, size) of the manager's that is not on its free list (the reserved ranges and
 * the heads' places are never there), in whole 64 KiB, cut where the special ranges begin and end and into pieces no
 * larger than one buffer of system memory.
 */
static int pm_plan(struct xe_device *xe, struct xe_pm *pm)
{
    const struct xe_vram_mgr *mgr = &xe->vram_mgr;
    const u32 cap = xe->pt_pool.nchunks + 2;
    struct pm_special *sp = xe_os_alloc(xe->os, sizeof(*sp) * cap);
    u64 at = 0;
    u32 i, nsp;
    int ret = 0;

    if (!sp) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    nsp = pm_specials(xe, sp, cap);
    for (i = 0; i <= mgr->nfree; i++) {
        const u64 end = ALIGN(i < mgr->nfree ? mgr->free[i].start : mgr->size, (u64)SZ_64K);
        u64 p = ALIGN_DOWN(at, (u64)SZ_64K);

        if (i < mgr->nfree)
            at = mgr->free[i].start + mgr->free[i].size;
        while (p < end) {
            u64 piece_end = end;
            volatile u64 *cpu = NULL;
            bool special = false;
            u32 k;

            for (k = 0; k < nsp; k++) {
                if (p >= sp[k].start && p < sp[k].end) {
                    special = true;
                    if (sp[k].end < piece_end)
                        piece_end = sp[k].end;
                    cpu = sp[k].cpu ? sp[k].cpu + (p - sp[k].start) / sizeof(u64) : NULL;
                    ret = piece_add(xe, pm, p, piece_end - p, cpu, !sp[k].cpu);
                    if (ret)
                        goto out;
                    break;
                }
                if (sp[k].start > p && sp[k].start < piece_end)
                    piece_end = sp[k].start;
            }
            if (!special) {
                if (piece_end - p > XE_PM_PIECE_MAX)
                    piece_end = p + XE_PM_PIECE_MAX;
                ret = piece_add(xe, pm, p, piece_end - p, NULL, false);
                if (ret)
                    goto out;
            }
            p = piece_end;
        }
    }
out:
    xe_os_free(xe->os, sp, sizeof(*sp) * cap);
    return ret;
}

/* --- the global GTT ----------------------------------------------------------------------------------------------- */

static int ggtt_keep(struct xe_device *xe, struct xe_pm *pm, u64 start, u64 end)
{
    struct xe_pm_ggtt *g;
    u64 a, n;

    start = ALIGN_DOWN(start, (u64)XE_PAGE_SIZE);
    end = ALIGN(end, (u64)XE_PAGE_SIZE);
    if (end > xe->ggtt.size)
        end = xe->ggtt.size;
    if (start >= end || pm->nggtt == ARRAY_SIZE(pm->ggtt))
        return 0;
    n = (end - start) >> XE_PAGE_SHIFT;
    g = &pm->ggtt[pm->nggtt];
    g->ptes = xe_os_alloc(xe->os, (size_t)n * sizeof(u64));
    if (!g->ptes) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    g->start = start;
    g->end = end;
    pm->nggtt++;
    for (a = 0; a < n; a++)
        g->ptes[a] = xe_ggtt_read_pte(xe, start + (a << XE_PAGE_SHIFT));
    pm->ggtt_entries += (u32)n;
    return 0;
}

/* Everything handed out (it grows down from the top), and the ranges kept for others (a firmware's plane). */
static int pm_ggtt_save(struct xe_device *xe, struct xe_pm *pm)
{
    const struct xe_ggtt *gt = &xe->ggtt;
    unsigned int i;
    int ret;

    ret = ggtt_keep(xe, pm, gt->next_top, gt->size);
    for (i = 0; i < gt->nreserved && !ret; i++) {
        if (gt->reserved[i].start >= gt->next_top)
            continue;
        ret = ggtt_keep(xe, pm, gt->reserved[i].start,
                        gt->reserved[i].end < gt->next_top ? gt->reserved[i].end : gt->next_top);
    }
    return ret;
}

static void pm_ggtt_restore(struct xe_device *xe, const struct xe_pm *pm)
{
    u32 i;
    u64 a;

    for (i = 0; i < pm->nggtt; i++) {
        const struct xe_pm_ggtt *g = &pm->ggtt[i];

        for (a = 0; a < (g->end - g->start) >> XE_PAGE_SHIFT; a++)
            xe_ggtt_write_pte(xe, g->start + (a << XE_PAGE_SHIFT), g->ptes[a]);
    }
    /* the last write reaches the card before anything that walks it (as xe_ggtt_invalidate's callers rely on) */
    if (pm->nggtt)
        (void)xe_ggtt_read_pte(xe, pm->ggtt[0].start);
}

/* --- video memory ------------------------------------------------------------------------------------------------- */

static int pm_vram_save(struct xe_device *xe, struct xe_pm *pm)
{
    u32 i;
    int ret;

    for (i = 0; i < pm->npieces; i++) {
        struct xe_pm_piece *p = &pm->pieces[i];

        if (p->skip)
            continue;
        ret = xe_bo_create(xe, p->size, XE_BO_FLAG_SYSTEM, &p->data);
        if (!ret && !p->cpu)
            ret = xe_bo_create(xe, ALIGN((u64)xe_device_ccs_bytes(xe, p->size), (u64)XE_PAGE_SIZE),
                               XE_BO_FLAG_SYSTEM, &p->ccs);
        if (ret) {
            xe_err(xe, "sleep: no system memory to keep %llu KiB of video memory at %#llx in (error %d)",
                   (unsigned long long)(p->size >> 10), (unsigned long long)p->vram_offset, -ret);
            return ret;
        }
        /* the tables are kept without their metadata: nothing reads them compressed */
        ret = xe_migrate_vram_transfer(xe, p->vram_offset, p->size, p->data, 0, p->ccs, 0, false);
        if (ret) {
            xe_err(xe, "sleep: the copy engine did not copy %llu KiB of video memory at %#llx (error %d)",
                   (unsigned long long)(p->size >> 10), (unsigned long long)p->vram_offset, -ret);
            return ret;
        }
        pm->kept_bytes += p->size;
        pm->kept_pieces++;
    }
    return 0;
}

/* The tables the copy engine walks, by the CPU, through BAR 2: before its first job. */
static int pm_vram_restore_cpu(struct xe_device *xe, struct xe_pm *pm)
{
    u32 i;

    for (i = 0; i < pm->npieces; i++) {
        const struct xe_pm_piece *p = &pm->pieces[i];
        const u64 *src;
        u64 n, q;

        if (p->skip || !p->cpu || !p->data)
            continue;
        src = (const u64 *)p->data->vaddr;
        n = p->size / sizeof(u64);
        for (q = 0; q < n; q++)
            p->cpu[q] = src[q];
        if (p->cpu[0] != src[0] || p->cpu[n - 1] != src[n - 1]) {
            xe_err(xe, "wake: video memory at %#llx did not read back as the CPU wrote it",
                   (unsigned long long)p->vram_offset);
            return -XE_EIO;
        }
        pm->cpu_bytes += p->size;
    }
    return 0;
}

/* The rest, contents and metadata, by the copy engine. */
static int pm_vram_restore(struct xe_device *xe, struct xe_pm *pm)
{
    u32 i;
    int ret;

    for (i = 0; i < pm->npieces; i++) {
        const struct xe_pm_piece *p = &pm->pieces[i];

        if (p->skip || p->cpu || !p->data)
            continue;
        ret = xe_migrate_vram_transfer(xe, p->vram_offset, p->size, p->data, 0, p->ccs, 0, true);
        if (ret) {
            xe_err(xe, "wake: the copy engine did not put back %llu KiB of video memory at %#llx (error %d)",
                   (unsigned long long)(p->size >> 10), (unsigned long long)p->vram_offset, -ret);
            return ret;
        }
    }
    return 0;
}

/* --- suspend ------------------------------------------------------------------------------------------------------ */

/* The interrupt, the timer and the GuC stop: the card may lose its power from here on. */
static void pm_stop(struct xe_device *xe)
{
    xe_os_timer_cancel(xe->os);
    xe->job_timer.armed = false;
    xe_display_irq_reset(xe);
    xe_irq_suspend(xe);
    if (xe->guc.upload_started && !xe_force_wake_get(xe, XE_FW_GT)) {
        /* Linux: xe_uc_suspend (the GuC is let go of: XE_GUC_ACTION_CLIENT_SOFT_RESET, then a sanitize) */
        xe_guc_sanitize(xe);
        (void)xe_guc_reset(xe);
        xe_force_wake_put(xe, XE_FW_GT);
    } else {
        xe_guc_sanitize(xe);
    }
}

/*
 * Before the sleep: the clients' jobs finish, what is lit is written down, video memory and the global GTT's entries
 * are kept in system memory, and the interrupt, the timer and the GuC stop. Returns 0 when the card may lose its
 * power; an error when what it holds could not be kept, in which case what was kept is let go of, the card is
 * stopped all the same (the sleep goes on whatever is answered) and wake finds the device wedged.
 */
int xe_pm_suspend(struct xe_device *xe)
{
    struct xe_pm *pm = &xe->pm;
    const u64 start = xe_os_time_us();
    struct xe_irq *irq = &xe->irq;
    unsigned int id, lit;
    u64 t;
    int ret;

    if (pm->suspended)
        return 0;
    pm_free(xe, pm);
    pm->suspends++;
    pm->quiesce_bans = 0;
    pm->kept_bytes = pm->cpu_bytes = 0;
    pm->kept_pieces = pm->ggtt_entries = 0;
    pm->save_us = pm->suspend_us = 0;
    memset(pm->heads, 0, sizeof(pm->heads));

    if (xe->reached < XE_STAGE_GGTT) {
        pm->how = XE_PM_NOTHING;
        pm->suspended = true;
        return 0;
    }
    if (!xe_migrate_ready(xe) || xe->wedged || !xe->guc.submission_enabled) {
        xe_info(xe, "sleep: the bring-up %s; what it set up is not kept, and wake finds the device wedged",
                xe->wedged ? "had ended in a wedged device" : "had not got as far as the copy engine");
        ret = -XE_ENODEV;
        goto lost;
    }

    xe_os_checkpoint(xe->os, "sleep: the clients' jobs finish");
    pm->quiesce_bans = xe_exec_quiesce(xe, XE_PM_QUIESCE_MS);

    /* what is on now is what is put back on */
    xe_display_suspend(xe, pm->heads);
    for (id = 0; id < XE_FW_DOMAIN_COUNT; id++)
        pm->fw_refs[id] = xe->fw[id].ref;
    pm->irq_on = irq->installed && irq->enabled;
    pm->irq_guc = irq->guc_enabled;
    pm->irq_hwe = irq->hwe_enabled;
    pm->pc_started = xe->guc.pc.started;

    xe_os_checkpoint(xe->os, "sleep: video memory to system memory");
    t = xe_os_time_us();
    ret = pm_plan(xe, pm);
    if (!ret)
        ret = pm_vram_save(xe, pm);
    if (!ret)
        ret = pm_ggtt_save(xe, pm);
    pm->save_us = (u32)(xe_os_time_us() - t);
    if (ret)
        goto lost;

    xe_os_checkpoint(xe->os, "sleep: interrupt, timer and GuC stopped");
    pm_stop(xe);
    pm->how = XE_PM_KEPT;
    pm->suspended = true;
    pm->suspend_us = (u32)(xe_os_time_us() - start);
    for (id = 0, lit = 0; id < XE_DISPLAY_HEADS; id++)
        lit += pm->heads[id].lit;
    xe_info(xe, "sleep: %llu MiB of video memory kept in %u piece(s), %u GTT entries, %u lit head(s) written down; "
            "%u client context(s) taken away; %u ms (%u ms of it copying)", (unsigned long long)(pm->kept_bytes >> 20),
            pm->kept_pieces, pm->ggtt_entries, lit, pm->quiesce_bans, pm->suspend_us / 1000, pm->save_us / 1000);
    return 0;

lost:
    pm_free(xe, pm);
    pm_stop(xe);
    pm->how = XE_PM_LOST;
    pm->suspended = true;
    pm->last_error = ret;
    pm->suspend_us = (u32)(xe_os_time_us() - start);
    return ret;
}

/* --- resume ------------------------------------------------------------------------------------------------------- */

static int pm_fail(struct xe_device *xe, struct xe_pm *pm, const char *step, int ret)
{
    pm->failures++;
    pm->last_error = ret;
    pm->failed_at = step;
    xe_err(xe, "wake: %s failed (error %d): the device is wedged until the next bring-up", step, -ret);
    return ret;
}

/* Linux: xe_gt_resume, do_gt_restart. The GT's and the engines' registers, as the bring-up left them. */
static int pm_gt_restart(struct xe_device *xe)
{
    struct xe_hw_engine *hwe;
    unsigned int id;
    int ret;

    ret = xe_force_wake_get_all(xe, NULL);
    if (ret)
        return ret;
    xe_pat_init(xe);
    xe_gt_mcr_set_implicit_defaults(xe);
    if (xe->reached >= XE_STAGE_WA_GT && !xe->opt.wa_no_gt) {
        xe_wa_apply_tile_workarounds(xe);
        xe_reg_sr_apply_mmio(xe, &xe->gt.reg_sr);
    }
    ret = xe_wopcm_init(xe);
    if (!ret && xe->gt.ccs_offered)
        xe_gt_ccs_mode_apply(xe);
    for_each_hw_engine(hwe, xe, id) {
        if (ret)
            break;
        ret = xe_hw_engine_resume(xe, hwe);
    }
    xe_force_wake_put_all(xe);
    return ret;
}

/* Linux: xe_uc_init_hw. The GuC from scratch, as xe_uc_load_for_submission loaded it, and its channel. */
static int pm_guc_restart(struct xe_device *xe)
{
    int ret;

    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return ret;
    xe_guc_sanitize(xe);
    ret = xe_guc_reset(xe);
    if (!ret) {
        xe_guc_init_params_post_hwconfig(xe);
        ret = xe_guc_upload(xe);
    }
    if (!ret)
        ret = xe_guc_enable_communication(xe);
    if (!ret) {
        xe_guc_post_load_init(xe);
        /* the golden contexts the GuC resets engines to (they were written into the ADS after the first load) */
        xe_guc_ads_populate_post_load(xe);
    }
    xe_force_wake_put(xe, XE_FW_GT);
    return ret;
}

/* What level 8 wrote that is not in an engine's or the GT's list: the whitelists' slots, the MOCS table. */
static void pm_state_restart(struct xe_device *xe)
{
    struct xe_hw_engine *hwe;
    unsigned int id;

    /* every well: a video engine's slots are in its own (xe_media.c) */
    if (xe_force_wake_get_all(xe, NULL))
        return;
    for_each_hw_engine(hwe, xe, id)
        if (hwe->whitelist_applied)
            xe_reg_sr_apply_whitelist(xe, hwe);
    if (xe->gt.mocs_programmed)
        xe_mocs_init(xe);
    xe_force_wake_put_all(xe);
}

/*
 * After the sleep, with the card's configuration space restored by the OS: the card is brought back to where the
 * bring-up had left it, its video memory and global GTT as they were kept, and what was lit is lit again. The clients
 * may come in when this returns. An error leaves the device wedged: clients' calls fail rather than hang.
 */
int xe_pm_resume(struct xe_device *xe)
{
    struct xe_pm *pm = &xe->pm;
    const u64 start = xe_os_time_us();
    bool answers = false;
    u64 t;
    int ret;

    if (!pm->suspended)
        return 0;
    pm->resumes++;
    pm->failed_at = NULL;
    pm->restore_us = pm->display_us = pm->resume_us = 0;
    pm->heads_lit = 0;

    if (pm->how == XE_PM_NOTHING) {
        pm->suspended = false;
        return 0;
    }

    xe_os_checkpoint(xe->os, "wake: the card answers");
    xe->gu_cntl = xe_mmio_read32(xe, GU_CNTL);
    if (xe->gu_cntl == ~0u) {
        xe_os_device_lost(xe->os, "wake: first register read");
        ret = pm_fail(xe, pm, "reading the card's registers", -XE_EIO);
        goto wedged;
    }
    answers = true;
    if (pm->how != XE_PM_KEPT) {
        ret = pm_fail(xe, pm, "the state was not kept at the sleep", -XE_ENODEV);
        goto wedged;
    }
    if (!xe->opt.skip_pcode) {
        ret = xe_pcode_ready(xe, 30u * 1000 * 1000);
        if (ret) {
            ret = pm_fail(xe, pm, "waiting for the power controller", ret);
            goto wedged;
        }
    }
    ret = xe_wait_for_lmem_ready(xe, 30u * 1000 * 1000);
    if (ret) {
        ret = pm_fail(xe, pm, "waiting for video memory", ret);
        goto wedged;
    }
    ret = xe_force_wake_restore(xe);
    if (ret) {
        ret = pm_fail(xe, pm, "waking the power wells the driver holds", ret);
        goto wedged;
    }

    xe_os_checkpoint(xe->os, "wake: global GTT, the copy engine's tables");
    t = xe_os_time_us();
    pm_ggtt_restore(xe, pm);
    ret = pm_vram_restore_cpu(xe, pm);
    if (ret) {
        ret = pm_fail(xe, pm, "putting the page tables back", ret);
        goto wedged;
    }

    xe_os_checkpoint(xe->os, "wake: GT registers, engines");
    ret = pm_gt_restart(xe);
    if (ret) {
        ret = pm_fail(xe, pm, "setting the GT and its engines up", ret);
        goto wedged;
    }

    xe_os_checkpoint(xe->os, "wake: GuC");
    xe_guc_submit_resume_rings(xe);
    ret = pm_guc_restart(xe);
    if (ret) {
        ret = pm_fail(xe, pm, "loading the GuC", ret);
        goto wedged;
    }
    if (pm->irq_on)
        xe_irq_resume(xe, pm->irq_guc, pm->irq_hwe);
    pm_state_restart(xe);
    /*
     * The HuC, if one ran before the sleep: a card that lost its power has lost it, and its GSC has started anew.
     * Clients have been told there is one, so a wake without it is said aloud; their jobs that need it then run
     * into the job timer.
     */
    if (xe->huc.loads && xe_huc_wanted(xe) && xe_huc_load(xe))
        xe_err(xe, "wake: the HuC is not back: what the video engines do with it will not finish");
    if (pm->pc_started && xe_guc_pc_start(xe))
        xe_err(xe, "wake: the GuC's frequency control did not start again; the card runs at its default clocks");

    xe_os_checkpoint(xe->os, "wake: video memory back");
    ret = pm_vram_restore(xe, pm);
    pm->restore_us = (u32)(xe_os_time_us() - t);
    if (ret) {
        ret = pm_fail(xe, pm, "putting video memory back", ret);
        goto wedged;
    }
    xe_ggtt_invalidate(xe);

    xe_os_checkpoint(xe->os, "wake: the display");
    t = xe_os_time_us();
    ret = xe_display_resume(xe, pm->heads, &pm->heads_lit);
    pm->display_us = (u32)(xe_os_time_us() - t);
    if (ret)
        xe_err(xe, "wake: not every head was lit again (error %d)", -ret);

    pm_free(xe, pm);
    pm->suspended = false;
    pm->resume_us = (u32)(xe_os_time_us() - start);
    xe_info(xe, "wake: the card is back: %llu MiB of video memory put back (%llu KiB by the CPU) in %u ms, heads lit "
            "%#x in %u ms; %u ms in all", (unsigned long long)(pm->kept_bytes >> 20),
            (unsigned long long)(pm->cpu_bytes >> 10), pm->restore_us / 1000, pm->heads_lit, pm->display_us / 1000,
            pm->resume_us / 1000);
    return 0;

wedged:
    /*
     * The power wells the driver counts as held are asked for again, as far as a card that answers lets them be:
     * whatever reads registers from here on (the teardown) expects them awake.
     */
    if (answers)
        (void)xe_force_wake_restore(xe);
    pm_free(xe, pm);
    pm->suspended = false;
    pm->resume_us = (u32)(xe_os_time_us() - start);
    xe_device_declare_wedged(xe, "the card did not come back from the sleep");
    return ret;
}

/* The device goes away while what a suspend kept is still held (a resume that never came). */
void xe_pm_release(struct xe_device *xe)
{
    pm_free(xe, &xe->pm);
    xe->pm.suspended = false;
}
