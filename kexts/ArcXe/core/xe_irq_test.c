// SPDX-License-Identifier: MIT
/*
 * Level 7's self-test: the card's interrupt, taken one step at a time, each step proven before the next.
 *
 *   irq-install   every interrupt source of the GT masked, the card's interrupt taken from the system, the master
 *                 enabled. Nothing is unmasked yet, so nothing may arrive: the line is watched for a while.
 *   irq-guc       the GuC's interrupt unmasked. A request is sent whose completion the GuC reports with a message,
 *                 and the wait for it sleeps: it must be the interrupt that ends it.
 *   irq-engine    the user interrupts of the render and the copy engine unmasked. Two contexts of the driver's own,
 *                 one per engine, run four jobs each. From the second job on the GuC has nothing to report about a
 *                 context, so only the engine's interrupt can end the wait.
 *   irq-client    (xe_client_test.c) a client inside the driver, through the calls a process makes: a wait on a
 *                 sync object, and an exec that has to wait for another job, both asleep until the interrupt.
 *
 * What a stage counts as failure, besides the job or request itself failing: an interrupt that did not come
 * although what it announces happened; one that was pending in the registers while its message never arrived; and
 * not one wait that was ended by an interrupt. If a stage fails the interrupt is given back, and the device is as
 * it was after level 6, except that it does not serve processes.
 *
 * This is ArcXe's own; nothing in Linux corresponds to it.
 */
#include <string.h>

#include "xe_core.h"
#include "regs/xe_engine_regs.h"
#include "instructions/xe_mi_commands.h"

#define IRQ_QUIET_US            20000u      /* how long the line is watched with everything masked */
#define IRQ_SETTLE_US           5000u       /* how long an interrupt may take to arrive after what it announces */
#define IRQ_BATCH_TIMEOUT_MS    2000u
#define IRQ_JOB_BYTES           32u         /* each job's batch: a store and the end, at its own place in the page */
#define IRQ_QUEUE_FLAGS         (EXEC_QUEUE_FLAG_KERNEL | EXEC_QUEUE_FLAG_HIGH_PRIORITY)

struct irq_snap {
    u32 guc, user[2], sleeps, woken, timeouts, polled, missed, g2h;
};

static const enum xe_hw_engine_id irq_engines[2] = { XE_HW_ENGINE_RCS0, XE_HW_ENGINE_BCS0 };

static void irq_snap(const struct xe_device *xe, struct irq_snap *s)
{
    const struct xe_irq *irq = &xe->irq;

    s->guc = irq->guc;
    s->user[0] = xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_user;
    s->user[1] = xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_user;
    s->sleeps = irq->sleeps;
    s->woken = irq->woken;
    s->timeouts = irq->timeouts;
    s->polled = irq->polled;
    s->missed = irq->missed;
    s->g2h = xe->guc.ct.g2h_received;
}

/* What went wrong with the announcing, if anything, since the snapshot. */
static const char *irq_trouble(const struct xe_device *xe, const struct irq_snap *s)
{
    if (xe->irq.storm)
        return "the card's interrupt had to be switched off";
    if (xe->irq.polled != s->polled)
        return "its interrupt was pending in the card's registers, but the message never arrived";
    if (xe->irq.missed != s->missed)
        return "the clock found it, and no interrupt had announced it";
    return NULL;
}

/* An interrupt that has not been handled yet gets the time to arrive: the handler runs while this waits. */
static void irq_settle(struct xe_device *xe, const u32 *counter, u32 before)
{
    const u64 start = xe_os_time_us();

    while (*counter == before && xe_irq_enabled(xe)) {
        const u64 elapsed = xe_os_time_us() - start;

        if (elapsed >= IRQ_SETTLE_US)
            break;
        xe_os_irq_wait(xe->os, 500);
    }
}

/* A stage failed: its client, if it had one open, goes, and interrupts that are not proven are not left on. */
int xe_irq_test_fail(struct xe_device *xe, int ret)
{
    xe_file_close(xe, xe->irqtest.xef);
    xe->irqtest.xef = NULL;
    xe_irq_log_state(xe, "the stage failed");
    xe->irqtest.polled = xe->irq.polled;
    xe->irqtest.missed = xe->irq.missed;
    xe_irq_uninstall(xe);
    return ret ? ret : -XE_EIO;
}

/* --- stage irq-install -------------------------------------------------------------------------------------- */

int xe_gt_irq_install(struct xe_device *xe)
{
    struct xe_irqtest *t = &xe->irqtest;
    struct xe_irq *irq = &xe->irq;
    u64 start;
    int ret;

    memset(t, 0, sizeof(*t));

    xe_os_checkpoint(xe->os, "irq-install: mask every source of the GT, ask the system for the card's interrupt");
    ret = xe_irq_install(xe);
    if (ret) {
        xe_err(xe, "the system has no interrupt for this card (error %d): waits stay with polling", -ret);
        return ret;
    }
    xe_info(xe, "interrupt registers as found: master tile %#x, master %#x, render/copy enable %#x (mask %#x), GuC "
            "enable %#x (mask %#x)", irq->found_tile, irq->found_master, irq->found_render_enable,
            irq->found_render_mask, irq->found_guc_enable, irq->found_guc_mask);

    /* nothing is unmasked yet: an interrupt now is one this driver did not ask for */
    xe_os_checkpoint(xe->os, "irq-install: master enabled, every source masked: watch the line");
    start = xe_os_time_us();
    for (;;) {
        const u64 elapsed = xe_os_time_us() - start;

        if (!xe_irq_enabled(xe) || elapsed >= IRQ_QUIET_US)
            break;
        xe_os_irq_wait(xe->os, (u32)(IRQ_QUIET_US - elapsed));
    }
    t->quiet_us = (u32)(xe_os_time_us() - start);
    t->quiet_irqs = irq->handled + irq->runs_empty + irq->while_disabled;

    if (irq->storm || !xe_irq_enabled(xe)) {
        xe_err(xe, "with every source of the GT masked the card kept interrupting (%u times in %u us; master control "
               "%#x): something else on the card raises its interrupt, and this driver cannot quiet it",
               t->quiet_irqs, t->quiet_us, irq->last_master);
        return xe_irq_test_fail(xe, -XE_EIO);
    }
    if (irq->handled) {
        xe_err(xe, "an interrupt of the GT arrived although every one of them is masked (GT_INTR_DW %#x %#x)",
               irq->last_dw[0], irq->last_dw[1]);
        return xe_irq_test_fail(xe, -XE_EIO);
    }

    t->install_ok = true;
    xe_info(xe, "the card's interrupt is taken: every source of the GT masked, the master enabled, and in %u us %u "
            "interrupt(s) arrived%s", t->quiet_us, t->quiet_irqs,
            t->quiet_irqs ? " (none of them the GT's: see the master control in the report)" : "");
    return 0;
}

/* --- stage irq-guc ------------------------------------------------------------------------------------------ */

int xe_gt_irq_guc(struct xe_device *xe)
{
    struct xe_irqtest *t = &xe->irqtest;
    struct xe_irq *irq = &xe->irq;
    const char *trouble;
    struct irq_snap s;
    u64 start;
    int ret;

    if (!t->install_ok || !xe_irq_enabled(xe))
        return -XE_ENODEV;
    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return xe_irq_test_fail(xe, ret);

    xe_os_checkpoint(xe->os, "irq-guc: unmask the GuC's interrupt");
    if (!xe->opt.irq_no_guc)
        xe_guc_enable_irq(xe);
    else
        xe_info(xe, "irq-no-guc: the GuC's interrupt is left masked, as the config asks; this stage must fail");
    irq->guc_enabled = true;

    /*
     * The request level 3 proved the channel with: the GuC flushes its GTT cache and reports that with a message.
     * The wait for it sleeps now, and while it sleeps nobody but the handler reads the GuC's ring: the message can
     * only arrive by interrupt, or be found by the clock, which is what the stage fails on.
     */
    xe_os_checkpoint(xe->os, "irq-guc: a request over the buffer channel; the wait for its completion sleeps");
    irq_snap(xe, &s);
    start = xe_os_time_us();
    ret = xe_gt_tlb_invalidation_guc(xe);
    t->guc_us = (u32)(xe_os_time_us() - start);
    if (ret) {
        xe_err(xe, "the request over the buffer channel failed with the GuC's interrupt unmasked (error %d)", -ret);
        xe_guc_ct_log_state(xe, "irq-guc");
        goto fail;
    }
    t->guc_requests = 1;
    t->guc_irqs = irq->guc - s.guc;
    t->guc_woken = irq->woken - s.woken;
    trouble = irq_trouble(xe, &s);
    if (!trouble && !t->guc_irqs)
        trouble = "no interrupt of the GuC's came";
    if (!trouble && !t->guc_woken)
        trouble = "the wait for it was not ended by an interrupt";
    if (trouble) {
        xe_err(xe, "the GuC's message arrived (%u received since the request), and %s",
               xe->guc.ct.g2h_received - s.g2h, trouble);
        ret = -XE_EIO;
        goto fail;
    }
    xe_force_wake_put(xe, XE_FW_GT);

    t->guc_ok = true;
    xe_info(xe, "the GuC's interrupt works: %u request(s), %u interrupt(s) of the GuC's; the wait slept and the "
            "interrupt ended it, %u us after the request", t->guc_requests, t->guc_irqs, t->guc_us);
    return 0;

fail:
    xe_force_wake_put(xe, XE_FW_GT);
    return xe_irq_test_fail(xe, ret);
}

/* --- stage irq-engine --------------------------------------------------------------------------------------- */

int xe_gt_irq_engine(struct xe_device *xe)
{
    struct xe_irqtest *t = &xe->irqtest;
    struct xe_irq *irq = &xe->irq;
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : IRQ_BATCH_TIMEOUT_MS;
    struct xe_exec_queue *q[2] = { NULL, NULL };
    struct xe_bo *batch[2] = { NULL, NULL }, *target[2] = { NULL, NULL };
    struct xe_hw_engine *hwe[2];
    u32 user_before[2], imr[2];
    unsigned int i, j;
    bool fw = false;
    int ret;

    if (!t->guc_ok || !xe_irq_enabled(xe))
        return -XE_ENODEV;
    /* the handler will walk these lists from here on: with no client there is, nothing may be on them */
    if (xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_queues || xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_queues) {
        xe_err(xe, "no client has a context, and an engine's list of contexts with unfinished jobs is not empty");
        return xe_irq_test_fail(xe, -XE_EIO);
    }

    xe_os_checkpoint(xe->os, "irq-engine: two contexts in the global GTT, one per engine, four batches each");
    for (i = 0; i < 2; i++) {
        hwe[i] = &xe->gt.hw_engines[irq_engines[i]];
        user_before[i] = hwe[i]->irq_user;
        ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &batch[i]);
        if (!ret)
            ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &target[i]);
        if (!ret)
            ret = xe_exec_queue_create(xe, hwe[i], NULL, IRQ_QUEUE_FLAGS, &q[i]);
        if (ret)
            goto fail;
        /* the low byte is the job's number; the rest changes with every run */
        t->value[i] = (0x17C00000u + (i << 20)) | (((u32)xe_os_time_us() & 0xfffu) << 8);
        for (j = 0; j < XE_IRQTEST_JOBS; j++) {
            u32 *cs = (u32 *)((u8 *)batch[i]->vaddr + j * IRQ_JOB_BYTES);

            *cs++ = MI_STORE_DATA_IMM | MI_SDI_GGTT | MI_SDI_NUM_DW(1);
            *cs++ = target[i]->ggtt + 4 * j;
            *cs++ = 0;
            *cs++ = t->value[i] | j;
            *cs++ = MI_BATCH_BUFFER_END;
        }
    }

    ret = xe_gt_fw_get(xe);
    if (ret)
        goto fail;
    fw = true;

    xe_os_checkpoint(xe->os, "irq-engine: unmask the user interrupt of the render and of the copy engine");
    if (!xe->opt.irq_no_engine)
        xe_irq_enable_hwe(xe);
    else
        xe_info(xe, "irq-no-engine: the engines' interrupts are left masked, as the config asks; this stage must fail");
    irq->hwe_enabled = true;
    for (i = 0; i < 2; i++)
        imr[i] = xe_hw_engine_mmio_read32(xe, hwe[i], RING_IMR(0));

    xe_os_checkpoint(xe->os, "irq-engine: register both contexts with the GuC; jobs, each waited for asleep");
    for (i = 0; i < 2 && !ret; i++)
        ret = xe_guc_submit_register(xe, q[i]);
    if (ret)
        goto fail;

    for (i = 0; i < 2; i++) {
        for (j = 0; j < XE_IRQTEST_JOBS; j++) {
            const u32 failures_before = xe->guc.ct.fast_req_failures;
            const char *trouble;
            struct irq_snap s;
            u32 seqno, got;
            u64 start;

            irq_snap(xe, &s);
            seqno = q[i]->lrc.next_seqno++;
            xe_ring_ops_emit_job(xe, q[i], batch[i]->ggtt + j * IRQ_JOB_BYTES, seqno);
            start = xe_os_time_us();
            ret = xe_guc_submit_exec_queue(xe, q[i]);
            if (!ret)
                ret = xe_guc_submit_job_wait(xe, q[i], seqno, failures_before, timeout_ms);
            t->job_us[i][j] = (u32)(xe_os_time_us() - start);
            got = ((const volatile u32 *)target[i]->vaddr)[j];
            if (j == XE_IRQTEST_JOBS - 1)
                t->result[i] = got;
            if (!ret && got != (t->value[i] | j))
                ret = -XE_EIO;
            if (ret) {
                xe_err(xe, "%s, job %u with its interrupt unmasked: its target holds %#x (the batch stores %#x); "
                       "started %u, finished %u; context %u in state %#x (error %d)", hwe[i]->name, j, got,
                       t->value[i] | j, xe_lrc_start_seqno(&q[i]->lrc), xe_lrc_seqno(&q[i]->lrc), q[i]->guc_id,
                       q[i]->state, -ret);
                xe_gt_job_log_state(xe, q[i], "irq-engine");
                goto fail;
            }
            t->jobs[i]++;

            /* the job has finished: its interrupt has come, or is on its way */
            irq_settle(xe, &hwe[i]->irq_user, s.user[i]);
            trouble = irq_trouble(xe, &s);
            if (!trouble && hwe[i]->irq_user == s.user[i])
                trouble = "no user interrupt came";
            if (trouble) {
                xe_err(xe, "%s: job %u finished (%#x is in its target page), and %s", hwe[i]->name, j, got, trouble);
                ret = -XE_EIO;
                goto fail;
            }
            /* from the second job on the GuC reports nothing: only the engine's interrupt can have ended the wait */
            if (j && irq->woken != s.woken && irq->timeouts == s.timeouts && irq->guc == s.guc)
                t->job_woken[i]++;
        }
        t->user_irqs[i] = hwe[i]->irq_user - user_before[i];
        if (!t->job_woken[i]) {
            xe_err(xe, "%s: its user interrupt came for every job (%u), but each job had finished before the wait "
                   "began to sleep: that the interrupt ends a wait could not be shown", hwe[i]->name,
                   t->user_irqs[i]);
            ret = -XE_EIO;
            goto fail;
        }
    }
    xe_gt_fw_put(xe);
    fw = false;

    xe_info(xe, "the engines' user interrupts work: %s ran %u jobs and raised %u, %u of the waits were ended by "
            "nothing else (%u %u %u %u us from submission to the wait's return); %s ran %u and raised %u, %u waits "
            "(%u %u %u %u us); RING_IMR as found: %#x %#x", hwe[0]->name, t->jobs[0], t->user_irqs[0],
            t->job_woken[0], t->job_us[0][0], t->job_us[0][1], t->job_us[0][2], t->job_us[0][3], hwe[1]->name,
            t->jobs[1], t->user_irqs[1], t->job_woken[1], t->job_us[1][0], t->job_us[1][1], t->job_us[1][2],
            t->job_us[1][3], imr[0], imr[1]);

    /* both contexts are given back: the GuC's confirmations are waited for asleep as well */
    for (i = 0; i < 2; i++) {
        xe_gt_exec_queue_release(xe, q[i]);
        xe_bo_put(xe, batch[i]);
        xe_bo_put(xe, target[i]);
    }
    if (xe->wedged || irq->storm)
        return xe_irq_test_fail(xe, -XE_EIO);
    t->engine_ok = true;
    return 0;

fail:
    if (fw)
        xe_gt_fw_put(xe);
    for (i = 0; i < 2; i++) {
        xe_gt_exec_queue_release(xe, q[i]);
        xe_bo_put(xe, batch[i]);
        xe_bo_put(xe, target[i]);
    }
    return xe_irq_test_fail(xe, ret);
}
