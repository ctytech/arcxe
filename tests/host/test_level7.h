/* SPDX-License-Identifier: MIT */
/*
 * Level 7 on the model: the card's interrupt. Included by test_core.c after test_level6.h, whose helpers it uses.
 * (The tests of clients in test_level6.h are run a second time on a level 7 device as well: see main.)
 */

#define IRQ_RENDER_COPY_ENABLE  0x00110011u     /* user interrupt and PIPE_CONTROL notify, for both classes */
#define IRQ_ENGINE_MASK         0xffeeffffu     /* ... unmasked for the instance in the upper half */
#define IRQ_GUC_ENABLE          0x80000000u     /* GUC2HOST, primary GuC */
#define IRQ_GUC_MASK            0x7fffffffu

/* A card for level 7: a small BAR 2, and a GuC that acts when time passes, as a real one does. */
static struct xe_os *fresh7(void)
{
    struct xe_os *os = fresh3();

    os->bar_len[2] = 256ull * SZ_1M;
    os->async = true;
    return os;
}

/* Level 7, stopped after `stage` (0: run to the end). */
static struct xe_os *up7(struct xe_device *xe, enum xe_stage stage, const struct xe_options *extra)
{
    struct xe_os *os = fresh7();
    struct xe_options opt = extra ? *extra : (struct xe_options){ 0 };

    if (!opt.mig_size_kb)
        opt.mig_size_kb = 64;
    opt.stop_after = stage;
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, stage ? stage : XE_STAGE_IRQ_CLIENT))
        return NULL;
    xe->opt.stop_after = 0;
    return os;
}

/* A level 7 bring-up that is expected to stop at `failed` with `error`; what it must leave behind. */
static void expect_stop7(struct xe_os *os, const struct xe_options *extra, enum xe_stage failed, int error,
                         struct xe_device *xe)
{
    struct xe_options opt = extra ? *extra : (struct xe_options){ 0 };

    if (!opt.mig_size_kb)
        opt.mig_size_kb = 64;
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == error);
    CHECK(xe->failed == failed && xe->error == error && xe->reached == failed - 1);
    if (xe->failed != failed)
        printf("    stopped at %s (error %d), expected %s\n", xe_stage_name(xe->failed), -xe->error,
               xe_stage_name(failed));
    /* interrupts that were not proven are not left on, and no process is let in */
    CHECK(!xe->serving && !xe->irq.installed && !xe->irq.enabled && !xe_irq_armed(xe) && !xe->irqtest.xef);
    CHECK(!os->irq_handler && !os->irq_master && xe->nfiles == 0 && xe->user_queues == 0);
    CHECK(xe_file_open(xe, T1, false, &(struct xe_file *){ NULL }) == -XE_ENODEV);
    CHECK(os->errors_logged > 0 && os->gt_resets == 0 && !xe->wedged);
    /* what level 6 left is still there, and only that */
    CHECK(xe_migrate_ready(xe) && xe->guc.submission_state.queues == 1 && xe->bos_live == 2);
    CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
}

/* What a complete level 7 run must have shown, in the driver and in the model. */
static void check_irq_run(struct xe_os *os, struct xe_device *xe)
{
    const struct xe_irqtest *t = &xe->irqtest;
    const struct xe_irq *irq = &xe->irq;

    CHECK(t->install_ok && t->guc_ok && t->engine_ok && t->client_ok && !t->xef);
    CHECK(t->quiet_us >= 20000 && t->quiet_us < 21000 && t->quiet_irqs == 0);
    CHECK(t->guc_requests == 1 && t->guc_irqs == 1 && t->guc_woken == 1);
    CHECK(t->jobs[0] == XE_IRQTEST_JOBS && t->jobs[1] == XE_IRQTEST_JOBS);
    CHECK(t->user_irqs[0] == XE_IRQTEST_JOBS && t->user_irqs[1] == XE_IRQTEST_JOBS);
    CHECK(t->job_woken[0] == XE_IRQTEST_JOBS - 1 && t->job_woken[1] == XE_IRQTEST_JOBS - 1);
    CHECK(t->result[0] == (t->value[0] | 3) && t->result[1] == (t->value[1] | 3) && t->value[0] != t->value[1]);
    CHECK(t->client_jobs == 3 && t->client_again == 1 && t->client_woken >= 2 && t->client_sleeps == t->client_woken);
    CHECK(t->checks == 4 && t->mismatches == 0 && t->polled == 0 && t->missed == 0);
    CHECK(xe->clienttest.jobs == 4 && xe->client_jobs == 7);        /* level 6's counts are left as they were */

    CHECK(irq->installed && irq->enabled && irq->guc_enabled && irq->hwe_enabled && !irq->storm && !irq->lost_device);
    CHECK(xe->serving && xe_irq_armed(xe) && !xe->wedged && xe->nfiles == 0 && xe->user_queues == 0);
    CHECK(irq->polled == 0 && irq->missed == 0 && irq->none == 0 && irq->runs_empty == 0 && irq->while_disabled == 0);
    CHECK(irq->unknown == 0 && irq->foreign == 0 && irq->invalid_identity == 0 && irq->guc_other == 0);
    CHECK(irq->sleeps > 0 && irq->woken == irq->sleeps && irq->timeouts == 0);
    CHECK(irq->guc > 0 && xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_user >= XE_IRQTEST_JOBS + 3);
    CHECK(xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_user >= XE_IRQTEST_JOBS);
    CHECK(xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_other == 0 && !xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_queues);
    /* what the registers were found holding: nothing enabled, everything masked, stale bits in the master */
    CHECK(irq->found_master == MOCK_IRQ_STALE_MASTER && irq->found_tile == 0 && irq->found_render_enable == 0 &&
          irq->found_guc_enable == 0 && irq->found_render_mask == ~0u && irq->found_guc_mask == ~0u);

    /* the registers as Linux leaves them for the render and the copy engine and for the GuC */
    CHECK(os->irq_master && os->irq_os_enabled && os->irq_handler);
    CHECK(mock_peek32(os, RENDER_COPY_INTR_ENABLE.addr) == IRQ_RENDER_COPY_ENABLE);
    CHECK(mock_peek32(os, RCS0_RSVD_INTR_MASK.addr) == IRQ_ENGINE_MASK);
    CHECK(mock_peek32(os, BCS_RSVD_INTR_MASK.addr) == IRQ_ENGINE_MASK);
    CHECK(mock_peek32(os, GUC_SG_INTR_ENABLE.addr) == IRQ_GUC_ENABLE && mock_peek32(os, GUC_SG_INTR_MASK.addr) == IRQ_GUC_MASK);
    /* nothing of the engines this driver has not set up, and nothing of the display's */
    CHECK(mock_peek32(os, VCS_VECS_INTR_ENABLE.addr) == 0 && mock_peek32(os, CCS_RSVD_INTR_ENABLE.addr) == 0);
    CHECK(mock_peek32(os, GUNIT_GSC_INTR_ENABLE.addr) == 0 && mock_peek32(os, 0x44200) == 0 && mock_peek32(os, 0x4440c) == 0);
    /* GU misc and PCU masked, disabled and with nothing latched, as Linux has them outside its display code */
    CHECK(mock_peek32(os, GU_MISC_IRQ_OFFSET + 4) == ~0u && mock_peek32(os, GU_MISC_IRQ_OFFSET + 12) == 0);
    CHECK(mock_peek32(os, PCU_IRQ_OFFSET + 4) == ~0u && mock_peek32(os, PCU_IRQ_OFFSET + 12) == 0);
    CHECK(mock_peek32(os, GU_MISC_IRQ_OFFSET + 8) == 0 && mock_peek32(os, PCU_IRQ_OFFSET + 8) == 0);
    /* (the handler looks at GU misc's status only when the master control names GU misc: never, in a clean run) */
    CHECK(os->irq_gu_misc_iir_reads == 2 * (os->irq_installs + os->irq_uninstalls));
    /* nothing left pending anywhere, the stale master bits gone */
    CHECK(os->irq_gfx == 0 && os->irq_tile == 0 && os->irq_dw[0] == 0 && os->irq_dw[1] == 0 && !os->irq_msg_pending);
    CHECK(!os->irq_dw_locked[0] && !os->irq_dw_locked[1] && os->irq_ident[0] == 0);

    /* the model: every message was answered by one call of the handler, which found something each time */
    CHECK(os->irq_installs == os->irq_uninstalls + 1 && os->irq_msgs > 0 && os->irq_msgs == os->irq_handler_calls);
    CHECK(irq->handled == (u32)os->irq_handler_calls && os->irq_lost == 0 && os->irq_msgs_nobody == 0);
    CHECK(os->irq_dw_bad_clears == 0 && os->irq_ident_unacked == 0 && os->irq_selector_bad == 0);
    CHECK(os->irq_handler_waits == 0 && os->irq_handler_stray_writes == 0 && os->irq_spurious_calls == 0);
    /* until the driver unmasked them, the GuC's and the engines' events went nowhere */
    CHECK(os->irq_gated[MOCK_IRQ_GUC] > 0 && os->irq_gated[MOCK_IRQ_RCS] > 0 && os->irq_gated[MOCK_IRQ_BCS] > 0);
    CHECK(irq->guc + (u32)os->irq_gated[MOCK_IRQ_GUC] >= (u32)os->irq_raised[MOCK_IRQ_GUC] - 2);
    CHECK(os->errors_logged == 0 && os->gt_resets == 0 && os->engine_resets == 0 && os->exec_fail_reason == NULL);
    CHECK(xe_migrate_ready(xe) && xe->guc.submission_state.queues == 1 && mock_registered_contexts(os) == 1);
    CHECK(xe->bos_live == 2 && xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
}

/* --- the stages ---------------------------------------------------------------------------------------------- */

static void test_level7_interrupts(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient c;
    enum xe_stage stage;
    u32 i;

    /* the whole level; then a process's jobs, each waited for asleep; then the same card once more */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    check_irq_run(os, xe);
    if (uclient_open(xe, &c, T1, false)) {
        const u32 sleeps = xe->irq.sleeps, user = xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_user;

        for (i = 0; i < 20; i++)
            CHECK(uclient_store(xe, &c, 0, i, 0x7a000000u | i) == 0 && c.d[i] == (0x7a000000u | i));
        CHECK(xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_user == user + 20);
        CHECK(xe->irq.sleeps >= sleeps + 20 && xe->irq.woken == xe->irq.sleeps && xe->irq.timeouts == 0);
        CHECK(xe->irq.polled == 0 && xe->irq.missed == 0 && os->irq_idle_waits >= 20);
        xe_file_close(xe, c.xef);
    }
    xe_device_remove(xe);
    check_clean6(os, xe);
    CHECK(os->irq_dropped_at_uninstall == 0);
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64 });
    os->errors_logged = 0;
    CHECK(xe_device_probe(xe) == 0);
    CHECK(xe->reached == XE_STAGE_IRQ_CLIENT && xe->serving && xe->irqtest.client_ok && os->irq_installs == 2);
    CHECK(xe->irq.polled == 0 && xe->irq.missed == 0 && xe->irq.found_master == 0 && os->errors_logged == 0);
    done6(os, xe);

    /* a large BAR 2, and the render engine's plain ring */
    os = fresh7();
    os->bar_len[2] = 8ull * SZ_1G;
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64, .simple_ring = 1 });
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_IRQ_CLIENT))
        return;
    CHECK(xe->serving && xe->irqtest.client_ok && xe->irq.missed == 0 && xe->irq.polled == 0);
    done6(os, xe);

    /* a card whose identity register takes a few reads to become valid: the handler waits for it, as Linux does */
    os = fresh7();
    os->irq_identity_delay = 3;
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64 });
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_IRQ_CLIENT))
        return;
    CHECK(xe->serving && xe->irq.invalid_identity == 0 && xe->irq.missed == 0 && xe->irq.polled == 0);
    CHECK(xe->irqtest.user_irqs[0] == XE_IRQTEST_JOBS && os->irq_ident_unacked == 0 && os->errors_logged == 0);
    done6(os, xe);

    /* stopped after each stage: what is armed is what the stages so far armed, and no process is let in */
    for (stage = XE_STAGE_CLIENT_CLOSE; stage < XE_STAGE_IRQ_CLIENT; stage++) {
        os = up7(xe, stage, NULL);
        if (!os)
            return;
        CHECK(!xe->serving && xe->nfiles == 0 && os->errors_logged == 0);
        CHECK(xe_file_open(xe, T1, false, &(struct xe_file *){ NULL }) == -XE_ENODEV);
        CHECK(xe->irq.installed == (stage >= XE_STAGE_IRQ_INSTALL) && os->irq_master == (stage >= XE_STAGE_IRQ_INSTALL));
        CHECK(xe->irq.guc_enabled == (stage >= XE_STAGE_IRQ_GUC) && xe->irq.hwe_enabled == (stage >= XE_STAGE_IRQ_ENGINE));
        CHECK(mock_peek32(os, GUC_SG_INTR_ENABLE.addr) == (stage >= XE_STAGE_IRQ_GUC ? IRQ_GUC_ENABLE : 0));
        CHECK(mock_peek32(os, RENDER_COPY_INTR_ENABLE.addr) == (stage >= XE_STAGE_IRQ_ENGINE ? IRQ_RENDER_COPY_ENABLE : 0));
        CHECK(!xe_irq_armed(xe) || stage >= XE_STAGE_IRQ_ENGINE);
        CHECK(xe->irqtest.install_ok == (stage >= XE_STAGE_IRQ_INSTALL) && xe->irqtest.guc_ok == (stage >= XE_STAGE_IRQ_GUC));
        CHECK(xe->irqtest.engine_ok == (stage >= XE_STAGE_IRQ_ENGINE) && !xe->irqtest.client_ok);
        CHECK(xe->guc.submission_state.queues == 1 && xe->bos_live == 2 && xe->irq.missed == 0 && xe->irq.polled == 0);
        /* with only the GuC's interrupt on, a wait for the GuC sleeps and a wait for a job still polls */
        if (stage == XE_STAGE_IRQ_GUC) {
            const u32 sleeps = xe->irq.sleeps;
            struct xe_bo *bo = NULL;

            CHECK(xe_irq_announces(xe, XE_WAIT_G2H) && !xe_irq_announces(xe, XE_WAIT_G2H | XE_WAIT_JOB));
            CHECK(xe_bo_create(xe, SZ_64K, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER, &bo) == 0);   /* a job of the copy engine */
            CHECK(xe->irq.sleeps == sleeps && os->irq_gated[MOCK_IRQ_BCS] > 0);
            xe_bo_put(xe, bo);
            CHECK(xe_gt_fw_get(xe) == 0 && xe_gt_tlb_invalidation_guc(xe) == 0);
            xe_gt_fw_put(xe);
            CHECK(xe->irq.sleeps == sleeps + 1 && xe->irq.woken == xe->irq.sleeps);
        }
        done6(os, xe);
    }

    /* irq=0: level 7 is level 6, and nothing of the interrupt is touched */
    os = fresh7();
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64, .irq_off = 1 });
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_CLIENT_CLOSE))
        return;
    CHECK(xe->serving && !xe->irq.installed && !xe_irq_armed(xe) && os->irq_installs == 0 && !os->irq_master);
    CHECK(os->irq_gfx == MOCK_IRQ_STALE_MASTER && os->irq_msgs == 0 && xe->irq.sleeps == 0);
    CHECK(mock_peek32(os, RENDER_COPY_INTR_ENABLE.addr) == 0 && mock_peek32(os, GUC_SG_INTR_MASK.addr) == ~0u);
    CHECK(mock_peek32(os, GU_MISC_IRQ_OFFSET + 4) == 0 && mock_peek32(os, GU_MISC_IRQ_OFFSET + 12) == GU_MISC_GSE);
    CHECK(mock_peek32(os, PCU_IRQ_OFFSET + 12) == 0x3 && mock_peek32(os, PCU_IRQ_OFFSET + 8) == 0x2);
    if (uclient_open(xe, &c, T1, false)) {
        CHECK(uclient_store(xe, &c, 0, 1, 0x12121212) == 0 && c.d[1] == 0x12121212 && os->irq_idle_waits == 0);
        xe_file_close(xe, c.xef);
    }
    done6(os, xe);

    /* and so is level 6 itself on this card: every event of the GuC's and the engines' goes nowhere */
    os = fresh7();
    xe_device_init(xe, os, XE_LEVEL_CLIENT);
    xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64 });
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_CLIENT_CLOSE))
        return;
    CHECK(xe->serving && os->irq_installs == 0 && !os->irq_master && os->irq_msgs == 0 && os->irq_tile == 0);
    CHECK(os->irq_raised[MOCK_IRQ_GUC] > 0 && os->irq_gated[MOCK_IRQ_GUC] == os->irq_raised[MOCK_IRQ_GUC]);
    CHECK(os->irq_raised[MOCK_IRQ_RCS] > 0 && os->irq_gated[MOCK_IRQ_RCS] == os->irq_raised[MOCK_IRQ_RCS]);
    CHECK(os->irq_gated[MOCK_IRQ_BCS] == os->irq_raised[MOCK_IRQ_BCS] && os->irq_dw[0] == 0);
    done6(os, xe);

    /*
     * A card that answers inside the very write that asks it (the model without its GuC taking time): every job is
     * done before a wait for it can begin to sleep. A message from the GuC still wakes a wait, because nobody but
     * the handler reads it; but for a job the interrupts come and end nothing, and the level says so rather than
     * pass.
     */
    os = fresh7();
    os->async = false;
    expect_stop7(os, NULL, XE_STAGE_IRQ_ENGINE, -XE_EIO, xe);
    CHECK(xe->irqtest.guc_ok && xe->irqtest.guc_requests == 1 && xe->irqtest.guc_woken == 1 && !xe->irqtest.engine_ok);
    CHECK(xe->irqtest.jobs[0] == XE_IRQTEST_JOBS && xe->irqtest.user_irqs[0] == XE_IRQTEST_JOBS);
    CHECK(xe->irqtest.job_woken[0] == 0 && xe->irqtest.jobs[1] == 0 && xe->irq.missed == 0 && xe->irq.polled == 0);
    done6(os, xe);
}

/* The two controls: an interrupt left masked must make its stage fail, and for the right reason. */
static void test_level7_controls(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;

    os = fresh7();
    expect_stop7(os, &(struct xe_options){ .irq_no_guc = 1 }, XE_STAGE_IRQ_GUC, -XE_EIO, xe);
    /* the message arrived and was found by the clock, one slice into the wait; no interrupt of the GuC's ever came */
    CHECK(xe->irqtest.guc_requests == 1 && xe->irq.guc == 0 && xe->irqtest.missed == 1 && xe->irqtest.polled == 0);
    CHECK(xe->irqtest.guc_us >= XE_IRQ_WAIT_SLICE_US && xe->irqtest.guc_us < 2 * XE_IRQ_WAIT_SLICE_US);
    CHECK(os->irq_gated[MOCK_IRQ_GUC] == os->irq_raised[MOCK_IRQ_GUC] && os->irq_msgs == 0);
    done6(os, xe);

    os = fresh7();
    expect_stop7(os, &(struct xe_options){ .irq_no_engine = 1 }, XE_STAGE_IRQ_ENGINE, -XE_EIO, xe);
    /* the first job finished (the GuC's message about its context woke the wait); its own interrupt never came */
    CHECK(xe->irqtest.guc_ok && xe->irqtest.jobs[0] == 1 && xe->irqtest.jobs[1] == 0);
    CHECK(xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_user == 0 && xe->irq.guc > 0);
    CHECK(os->irq_gated[MOCK_IRQ_RCS] == os->irq_raised[MOCK_IRQ_RCS]);
    CHECK(mock_peek32(os, RENDER_COPY_INTR_ENABLE.addr) == 0);
    done6(os, xe);
}

/* --- what the card or the system can do to it ---------------------------------------------------------------- */

/* The four stages of the level, by hand, on a device that stopped after level 6's last. */
static int run_irq_stages(struct xe_device *xe)
{
    int ret = xe_gt_irq_install(xe);

    if (!ret)
        ret = xe_gt_irq_guc(xe);
    if (!ret)
        ret = xe_gt_irq_engine(xe);
    if (!ret)
        ret = xe_gt_irq_client(xe);
    return ret;
}

/* What a test does as the n-th wait of the core's begins. */
struct wait7 {
    struct xe_device *xe;
    int seen;
    int lose_at;                /* the card's next message is lost */
    int hold_at;                /* somebody takes a reference on the stage's client's first buffer */
    struct xe_bo *held;
};

static void wait7_hook(struct xe_os *os, void *arg)
{
    struct wait7 *w = arg;

    w->seen++;
    if (w->seen == w->lose_at)
        os->irq_lose_next = 1;
    if (w->seen == w->hold_at && w->xe->irqtest.xef) {
        w->held = xe_handle_lookup(&w->xe->irqtest.xef->bos, 1);
        if (w->held)
            xe_bo_get(w->held);
    }
}

static void test_level7_failures(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    int n, failed, ret;

    /* the system has no interrupt to give for the card: the level stops there, and polling is what it was */
    os = fresh7();
    os->irq_no_msi = true;
    expect_stop7(os, NULL, XE_STAGE_IRQ_INSTALL, -XE_ENODEV, xe);
    CHECK(os->irq_installs == 0 && !xe->irqtest.install_ok && os->irq_msgs == 0);
    xe_device_remove(xe);
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64, .irq_off = 1 });
    os->errors_logged = 0;
    CHECK(xe_device_probe(xe) == 0 && xe->reached == XE_STAGE_CLIENT_CLOSE && xe->serving && os->errors_logged == 0);
    done6(os, xe);

    /* the card's messages never arrive: the first wait is ended by the clock, which finds the interrupt pending */
    os = fresh7();
    os->irq_msgs_lost = true;
    expect_stop7(os, NULL, XE_STAGE_IRQ_GUC, -XE_EIO, xe);
    CHECK(xe->irqtest.polled == 1 && xe->irqtest.missed == 0 && xe->irq.guc == 1 && xe->irq.handled == 0);
    CHECK(os->irq_lost == 1 && os->irq_handler_calls == 0 && xe->irq.timeouts == 1);
    CHECK(xe->irqtest.guc_us >= XE_IRQ_WAIT_SLICE_US && xe->irqtest.guc_us < 2 * XE_IRQ_WAIT_SLICE_US);
    done6(os, xe);

    /* a GuC that writes its message and raises nothing */
    os = fresh7();
    os->irq_guc_silent = true;
    expect_stop7(os, NULL, XE_STAGE_IRQ_GUC, -XE_EIO, xe);
    CHECK(xe->irqtest.missed == 1 && xe->irqtest.polled == 0 && xe->irq.guc == 0 && os->irq_msgs == 0);
    done6(os, xe);

    /* engines whose user interrupt raises nothing */
    os = fresh7();
    os->irq_engine_silent = true;
    expect_stop7(os, NULL, XE_STAGE_IRQ_ENGINE, -XE_EIO, xe);
    CHECK(xe->irqtest.guc_ok && xe->irqtest.jobs[0] == 1 && xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_user == 0);
    done6(os, xe);

    /*
     * Something on the card that is not the GT's keeps its interrupt up (a display interrupt somebody enabled):
     * the handler cannot quiet it, and gives the interrupt up after XE_IRQ_STORM_LIMIT of them instead of taking
     * the machine with it.
     */
    os = fresh7();
    os->irq_display_stuck = true;
    expect_stop7(os, NULL, XE_STAGE_IRQ_INSTALL, -XE_EIO, xe);
    CHECK(xe->irq.storm && xe->irq.foreign == XE_IRQ_STORM_LIMIT && xe->irq.handled == 0 && xe->irq.none == 0);
    CHECK(os->irq_handler_calls == (int)XE_IRQ_STORM_LIMIT && xe->irq.last_foreign == DISPLAY_IRQ);
    CHECK(xe->irqtest.quiet_irqs == XE_IRQ_STORM_LIMIT);
    done6(os, xe);

    /* an identity register that never becomes valid: the interrupt cannot be told from another, and is not acted on */
    os = fresh7();
    os->irq_identity_dead = true;
    expect_stop7(os, NULL, XE_STAGE_IRQ_GUC, -XE_EIO, xe);
    /* (once in the handler, once more when the driver let go of the interrupt and tried to drop what was pending) */
    CHECK(xe->irq.invalid_identity == 2 && xe->irq.guc == 0 && xe->irqtest.missed == 1);
    /* the driver wrote the bit off as Linux does, and the model's card refused: that much is this fault's doing */
    CHECK(os->irq_dw_bad_clears == 2 && os->irq_dw[0] == INTR_GUC);
    os->irq_dw_bad_clears = 0;
    os->irq_dw[0] = 0;
    done6(os, xe);

    /* the GuC stops answering in the middle of the level: the request fails as it does when it is polled */
    os = up7(xe, XE_STAGE_IRQ_INSTALL, NULL);
    if (!os)
        return;
    os->ct_drop_replies = true;
    CHECK(xe_gt_irq_guc(xe) == -XE_ETIMEDOUT);
    CHECK(!xe->irq.installed && !xe->serving && os->errors_logged > 0 && !os->irq_master);
    CHECK(xe->irq.timeouts >= 250000 / XE_IRQ_WAIT_SLICE_US && xe->irq.missed == 0 && xe->irq.polled == 0);
    os->ct_drop_replies = false;
    done6(os, xe);

    /* an engine that stops in the middle of the level */
    os = up7(xe, XE_STAGE_IRQ_GUC, &(struct xe_options){ .batch_timeout_ms = 30 });
    if (!os)
        return;
    os->bcs_hang = true;
    CHECK(xe_gt_irq_engine(xe) == -XE_ETIMEDOUT);
    CHECK(xe->irqtest.jobs[0] == XE_IRQTEST_JOBS && xe->irqtest.jobs[1] == 0 && !xe->irqtest.engine_ok);
    CHECK(!xe->irq.installed && !xe->serving && xe->guc.submission_state.queues == 1 && xe->bos_live == 2);
    CHECK(xe_gt_irq_client(xe) == -XE_ENODEV);
    os->bcs_hang = false;
    done6(os, xe);

    /* a job of the copy engine's whose store goes nowhere: its interrupt comes, and the stage looks at the value */
    os = up7(xe, XE_STAGE_IRQ_GUC, NULL);
    if (!os)
        return;
    os->bcs_store_lost = true;
    CHECK(xe_gt_irq_engine(xe) == -XE_EIO);
    CHECK(xe->irqtest.jobs[0] == XE_IRQTEST_JOBS && xe->irqtest.jobs[1] == 0 && !xe->irqtest.engine_ok);
    CHECK(!xe->irq.installed && xe->guc.submission_state.queues == 1 && xe->bos_live == 2 && os->gt_resets == 0);
    os->bcs_store_lost = false;
    done6(os, xe);

    /* the client stage: each of its four stores lost in turn (they go to its result page, a dword each) */
    for (n = 0; n < 4; n++) {
        os = up7(xe, XE_STAGE_IRQ_ENGINE, &(struct xe_options){ .batch_timeout_ms = 30 });
        if (!os)
            return;
        os->sdi_lose_addr = ((5ull << 39) | (3ull << 30)) + 0x400000 + 4 * (u64)n;
        CHECK(xe_gt_irq_client(xe) != 0);
        CHECK(!xe->serving && !xe->irqtest.client_ok && !xe->irq.installed && xe->nfiles == 0 && !xe->irqtest.xef);
        /* (without its first store the job that waits for the driver is never seen to wait: the stage stops there) */
        CHECK((n == 1) == (xe->irqtest.mismatches == 0) && xe->irqtest.mismatches <= 1);
        CHECK(xe->bos_live == 2 && xe->guc.submission_state.queues == 1 && os->gt_resets == 0 && !xe->wedged);
        os->sdi_lose_addr = 0;
        done6(os, xe);
    }

    /* a card on which a batch does not wait when told to: the exec that was to wait is taken at once, and that is not what the stage is for */
    os = up7(xe, XE_STAGE_IRQ_ENGINE, NULL);
    if (!os)
        return;
    os->sema_ignored = true;
    CHECK(xe_gt_irq_client(xe) == -XE_EIO);
    CHECK(xe->irqtest.client_again == 0 && !xe->serving && xe->nfiles == 0 && xe->bos_live == 2);
    done6(os, xe);

    /*
     * The client stage with one interrupt lost, at each of its waits in turn (its buffer being cleared, its
     * mappings announced, its jobs, its context given back): wherever it is, the clock finds it and the stage fails.
     */
    {
        struct wait7 w = { 0 };
        int waits;

        os = up7(xe, XE_STAGE_IRQ_ENGINE, NULL);
        if (!os)
            return;
        w.xe = xe;
        os->irq_wait_hook = wait7_hook;
        os->irq_wait_arg = &w;
        CHECK(xe_gt_irq_client(xe) == 0 && xe->serving);
        waits = w.seen;
        CHECK(waits >= 6 && waits < 40);
        os->irq_wait_hook = NULL;
        done6(os, xe);
        for (n = 1; n <= waits; n++) {
            os = up7(xe, XE_STAGE_IRQ_ENGINE, NULL);
            if (!os)
                return;
            memset(&w, 0, sizeof(w));
            w.xe = xe;
            w.lose_at = n;
            os->irq_wait_hook = wait7_hook;
            os->irq_wait_arg = &w;
            CHECK(xe_gt_irq_client(xe) == -XE_EIO);
            CHECK(xe->irqtest.polled == 1 && xe->irqtest.missed == 0 && os->irq_lost == 1);
            CHECK(!xe->serving && !xe->irq.installed && xe->nfiles == 0 && xe->bos_live == 2 && os->gt_resets == 0);
            os->irq_wait_hook = NULL;
            done6(os, xe);
        }
        /* a buffer of the client's that somebody still holds when the client has gone: found, as at level 6 */
        os = up7(xe, XE_STAGE_IRQ_ENGINE, NULL);
        if (!os)
            return;
        memset(&w, 0, sizeof(w));
        w.xe = xe;
        w.hold_at = waits - 1;
        os->irq_wait_hook = wait7_hook;
        os->irq_wait_arg = &w;
        CHECK(xe_gt_irq_client(xe) == -XE_EIO && w.held && !xe->serving && xe->bos_live == 3);
        os->irq_wait_hook = NULL;
        xe_bo_put(xe, w.held);
        done6(os, xe);
    }

    /* no memory, at each of the level's allocations in turn: it stops, and leaves the device as level 6 left it */
    for (n = 0, failed = 0; n < 200; n++) {
        os = up7(xe, XE_STAGE_CLIENT_CLOSE, NULL);
        if (!os)
            return;
        os->heap_fail_after = os->heap_allocs + n;
        ret = run_irq_stages(xe);
        os->heap_fail_after = -1;
        if (ret) {
            failed++;
            CHECK(!xe->serving && !xe->irq.installed && !os->irq_master && xe->nfiles == 0 && !xe->irqtest.xef);
            CHECK(xe->bos_live == 2 && xe->guc.submission_state.queues == 1 && xe->user_queues == 0);
        } else {
            CHECK(xe->serving && xe_irq_armed(xe));
        }
        CHECK(os->gt_resets == 0 && !xe->wedged);
        done6(os, xe);
        if (!ret)
            break;
    }
    CHECK(failed >= 10 && n < 200);
    for (n = 0, failed = 0; n < 100; n++) {
        os = up7(xe, XE_STAGE_CLIENT_CLOSE, NULL);
        if (!os)
            return;
        os->dma_fail_after = os->dma_allocs + n;
        ret = run_irq_stages(xe);
        os->dma_fail_after = -1;
        if (ret) {
            failed++;
            CHECK(ret == -XE_ENOMEM && !xe->serving && !xe->irq.installed && xe->nfiles == 0);
            CHECK(xe->bos_live == 2 && xe->guc.submission_state.queues == 1);
        }
        CHECK(os->gt_resets == 0 && !xe->wedged);
        done6(os, xe);
        if (!ret)
            break;
    }
    CHECK(failed >= 6 && n < 100);
}

/* --- the handler --------------------------------------------------------------------------------------------- */

static const struct xe_fence *sync_fence(struct xe_file *xef, u32 handle)
{
    const struct xe_syncobj *so = xe_handle_lookup(&xef->syncobjs, handle);

    return so ? so->fence : NULL;
}

static void test_irq_handler(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_hw_engine *rcs = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0], *bcs = &xe->gt.hw_engines[XE_HW_ENGINE_BCS0];
    struct xe_os *os;
    struct uclient c;
    u32 i, writes, handled, guc, user_r, user_b, cq, s2, *cs;
    int idle;

    os = up7(xe, 0, NULL);
    if (!os || !uclient_open(xe, &c, T1, false))
        return;

    /* a call of the handler with nothing behind it: it looks, finds nothing, and leaves the master on */
    handled = xe->irq.handled;
    mock_irq_spurious(os);
    CHECK(xe->irq.none == 1 && xe->irq.runs_empty == 1 && xe->irq.idle_run == 1 && xe->irq.handled == handled);
    CHECK(xe->irq.enabled && os->irq_master && xe->irq.wakes > 0);
    /* an interrupt with something in it starts the count again */
    CHECK(uclient_store(xe, &c, 0, 0, 0x51515151) == 0 && xe->irq.idle_run == 0);
    /* one fewer than the limit, in a row, is borne */
    for (i = 0; i < XE_IRQ_STORM_LIMIT - 1; i++)
        mock_irq_spurious(os);
    CHECK(xe->irq.enabled && !xe->irq.storm && xe->irq.idle_run == XE_IRQ_STORM_LIMIT - 1 && os->errors_logged == 0);
    CHECK(uclient_store(xe, &c, 0, 1, 0x52525252) == 0 && xe->irq.idle_run == 0 && xe_irq_armed(xe));
    /* something that is not the GT's, once: acknowledged where Linux does (GU misc), counted, and that is all */
    i = (u32)os->irq_gu_misc_iir_reads;
    mock_irq_foreign(os);
    CHECK(os->irq_msg_pending && mock_irq_deliver(os) && (u32)os->irq_gu_misc_iir_reads == i + 1);
    CHECK(xe->irq.foreign == 1 && xe->irq.last_foreign == GU_MISC_IRQ && xe->irq.idle_run == 1 && xe->irq.enabled);
    CHECK(os->irq_gfx == 0 && os->irq_tile == 0 && os->irq_master && mock_peek32(os, GU_MISC_IRQ_OFFSET + 8) == 0);

    /* three sources at once: one message, one call of the handler, and it is the handler that finishes the jobs */
    cq = u_queue_class(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_COPY);
    s2 = u_sync(xe, c.xef, 0);
    CHECK(cq && s2);
    cs = bb_sdi(c.bb + 0x40, L6_DATA + 40, 0xaaaa0001);
    *cs++ = MI_BATCH_BUFFER_END;
    cs = bb_sdi(c.bb + 0x80, L6_DATA + 44, 0xaaaa0002);
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(u_queue_destroy(xe, c.xef, c.q) == 0);
    c.q = u_queue(xe, c.xef, c.vm);                 /* a new context: the GuC will report on it */
    handled = xe->irq.handled;
    guc = xe->irq.guc;
    user_r = rcs->irq_user;
    user_b = bcs->irq_user;
    CHECK(u_exec(xe, c.xef, c.q, L6_BATCH + 0x100, 0, c.out) == 0 && u_exec(xe, c.xef, cq, L6_BATCH + 0x200, 0, s2) == 0);
    CHECK(!os->irq_msg_pending && !sync_fence(c.xef, c.out)->signaled && rcs->irq_queues && bcs->irq_queues);
    xe_os_udelay(5);                                /* the card does its work */
    CHECK(os->irq_msg_pending && c.d[10] == 0xaaaa0001 && c.d[11] == 0xaaaa0002);
    CHECK(!sync_fence(c.xef, c.out)->signaled && !sync_fence(c.xef, s2)->signaled);
    CHECK(mock_irq_deliver(os) && !mock_irq_deliver(os));
    CHECK(xe->irq.handled == handled + 1 && xe->irq.guc == guc + 1 && rcs->irq_user == user_r + 1 &&
          bcs->irq_user == user_b + 1);
    CHECK(sync_fence(c.xef, c.out)->signaled && sync_fence(c.xef, s2)->signaled && !rcs->irq_queues && !bcs->irq_queues);
    CHECK(sync_fence(c.xef, c.out)->error == 0 && u_peek(xe, c.xef, c.out) == 0 && u_peek(xe, c.xef, s2) == 0);

    /*
     * An engine this driver has not set up raises its interrupt all the same (the third video decoder, which is in
     * the second GT_INTR_DW): serviced like any other, counted for that engine, and no other engine's jobs looked at.
     */
    {
        const struct xe_hw_engine *vcs0 = &xe->gt.hw_engines[XE_HW_ENGINE_VCS0], *vcs2 = &xe->gt.hw_engines[XE_HW_ENGINE_VCS2];
        const u32 unknown = xe->irq.unknown, errors = (u32)os->errors_logged;

        user_r = rcs->irq_user;
        guc = xe->irq.guc;
        mock_irq_stray(os, 1, 2, XE_ENGINE_CLASS_VIDEO_DECODE, 2, GT_RENDER_USER_INTERRUPT);
        CHECK(os->irq_msg_pending && mock_irq_deliver(os) && !os->irq_msg_pending);
        CHECK(vcs2->name && vcs2->irq_user == 1 && vcs0->irq_user == 0 && rcs->irq_user == user_r && xe->irq.unknown == unknown);
        CHECK(os->irq_dw[1] == 0 && os->irq_gfx == 0 && os->irq_tile == 0 && os->irq_master && xe->irq.last_dw[1] == BIT(2));
        /* the GSC's interrupt (class "other", but not the GuC): serviced, and not taken for a message of the GuC's */
        mock_irq_stray(os, 0, 31, XE_ENGINE_CLASS_OTHER, OTHER_GSC_INSTANCE, 0x20);
        CHECK(mock_irq_deliver(os) && xe->irq.unknown == unknown + 1 && xe->irq.guc == guc && os->irq_dw[0] == 0);
        /* an engine the card does not have */
        mock_irq_stray(os, 1, 28, XE_ENGINE_CLASS_VIDEO_ENHANCE, 3, GT_RENDER_USER_INTERRUPT);
        CHECK(mock_irq_deliver(os) && xe->irq.unknown == unknown + 2 && os->irq_dw[1] == 0 && rcs->irq_user == user_r);
        CHECK((u32)os->errors_logged == errors + 2 && xe->irq.enabled && xe->irq.idle_run == 2);
        os->errors_logged = (int)errors;
        /* a vector of the render engine's that is not the user interrupt (PIPE_CONTROL's notify): counted apart */
        mock_irq_raise(os, MOCK_IRQ_RCS, GT_RENDER_PIPECTL_NOTIFY_INTERRUPT);
        CHECK(mock_irq_deliver(os) && rcs->irq_other == 1 && rcs->irq_user == user_r && xe->irq.idle_run == 0);
        /* and one the driver did not unmask (a context switch) goes nowhere */
        mock_irq_raise(os, MOCK_IRQ_RCS, GT_CONTEXT_SWITCH_INTERRUPT);
        CHECK(!os->irq_msg_pending && os->irq_dw[0] == 0);
    }

    /*
     * An interrupt at every point of the handler: while it handles one of the GuC's, the render engine raises its
     * own at the n-th register access, for every n. Wherever it lands it is handled, in the same run or in one
     * more, and nothing is left pending, held or switched off.
     */
    {
        const u32 polled = xe->irq.polled, missed = xe->irq.missed;
        int n, landed = 0;

        for (n = 1; n < 64; n++) {
            user_r = rcs->irq_user;
            guc = xe->irq.guc;
            mock_irq_raise(os, MOCK_IRQ_GUC, GUC_INTR_GUC2HOST);
            os->irq_inject_src = MOCK_IRQ_RCS;
            os->irq_inject_vec = GT_RENDER_USER_INTERRUPT;
            os->irq_inject_after = n;
            CHECK(mock_irq_deliver(os));
            if (os->irq_inject_after) {
                os->irq_inject_after = 0;       /* the handler was done before the n-th access */
                break;
            }
            landed++;
            while (mock_irq_deliver(os))
                ;
            CHECK(rcs->irq_user == user_r + 1 && xe->irq.guc == guc + 1);
            CHECK(os->irq_dw[0] == 0 && !os->irq_dw_locked[0] && os->irq_gfx == 0 && os->irq_tile == 0);
            CHECK(os->irq_master && !os->irq_msg_pending && os->irq_ident[0] == 0 && xe->irq.enabled);
        }
        CHECK(landed >= 8 && landed < 40);
        /* the same under the look a sleeper takes when the clock ends its sleep */
        for (n = 1; n < 64; n++) {
            user_r = rcs->irq_user;
            os->irq_inject_src = MOCK_IRQ_RCS;
            os->irq_inject_vec = GT_RENDER_USER_INTERRUPT;
            os->irq_inject_after = n;
            xe_irq_clock_look(xe);
            if (os->irq_inject_after) {
                os->irq_inject_after = 0;
                break;
            }
            while (mock_irq_deliver(os))
                ;
            CHECK(rcs->irq_user == user_r + 1 && os->irq_dw[0] == 0 && !os->irq_dw_locked[0] && os->irq_tile == 0);
            CHECK(os->irq_master && !os->irq_msg_pending);
        }
        CHECK(n >= 3 && !xe->irq.storm && xe->irq.missed == missed && xe->irq.polled <= polled + (u32)n);
        CHECK(os->irq_dw_bad_clears == 0 && os->irq_ident_unacked == 0 && os->irq_selector_bad == 0);
        CHECK(uclient_store(xe, &c, 0, 3, 0x54545454) == 0 && xe->irq.idle_run == 0);
    }

    /* delivery switched off at the system's side: a message waits, and comes when it is switched on again */
    cs = bb_sdi(c.bb + 0xc0, L6_DATA + 48, 0xaaaa0003);
    *cs++ = MI_BATCH_BUFFER_END;
    xe_os_irq_disable(os);
    CHECK(u_exec(xe, c.xef, c.q, L6_BATCH + 0x300, 0, c.out) == 0);
    xe_os_udelay(5);
    CHECK(os->irq_msg_pending && !mock_irq_deliver(os) && !sync_fence(c.xef, c.out)->signaled);
    xe_os_irq_enable(os);
    CHECK(mock_irq_deliver(os) && sync_fence(c.xef, c.out)->signaled && c.d[12] == 0xaaaa0003);

    /* the limit, in a row: the interrupt is given up, and every wait polls again */
    idle = os->irq_idle_waits;
    for (i = 0; i < XE_IRQ_STORM_LIMIT; i++)
        mock_irq_spurious(os);
    CHECK(xe->irq.storm && !xe->irq.enabled && !xe_irq_armed(xe) && xe->irq.installed && os->errors_logged == 1);
    CHECK(xe->irq.idle_run == XE_IRQ_STORM_LIMIT && os->irq_handler_calls > 0);
    CHECK(!os->irq_master && !os->irq_os_enabled && mock_peek32(os, RENDER_COPY_INTR_ENABLE.addr) == 0);
    CHECK(mock_peek32(os, GUC_SG_INTR_MASK.addr) == ~0u);
    CHECK(!xe->irq.guc_enabled && !xe->irq.hwe_enabled);
    CHECK(uclient_store(xe, &c, 0, 2, 0x53535353) == 0 && c.d[2] == 0x53535353 && os->irq_idle_waits == idle);
    CHECK(xe->serving && !xe->wedged);
    /* a sleeper's look by the clock, should one still come, leaves the card alone as well */
    writes = os->nwrites;
    CHECK(xe_irq_clock_look(xe) == XE_IRQ_LOOK_NOTHING && os->nwrites == writes && !os->irq_master);
    xe_irq_note_unannounced(xe);
    xe_irq_client_waited(xe, false);
    CHECK(os->nwrites == writes && !os->irq_master && xe->irq.missed == 0 && xe->irq.polled <= 64);
    /* one more that was on its way: the card is not touched for it */
    writes = os->nwrites;
    mock_irq_spurious(os);
    CHECK(xe->irq.while_disabled == 1 && os->nwrites == writes);
    xe_file_close(xe, c.xef);
    done6(os, xe);

    /* the device is wedged (the GT reset under everybody): no more interrupts, and one on its way touches nothing */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    xe_device_declare_wedged(xe, "a test");
    CHECK(xe->wedged && !xe->irq.enabled && xe->irq.installed && !xe_irq_armed(xe));
    CHECK(!os->irq_master && !os->irq_os_enabled && os->irq_handler && os->gt_resets == 1);
    writes = os->nwrites;
    mock_irq_spurious(os);
    CHECK(xe->irq.while_disabled == 1 && os->nwrites == writes && xe->irq.none == 0);
    CHECK(xe_irq_clock_look(xe) == XE_IRQ_LOOK_NOTHING && os->nwrites == writes && !os->irq_master);
    done6(os, xe);

    /* the card drops off the bus: the handler sees registers read all ones, and stops touching it */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    os->bar_dead = true;
    mock_irq_spurious(os);
    CHECK(xe->irq.lost_device && !xe->irq.enabled && !xe_irq_armed(xe) && os->device_lost == 1);
    mock_irq_spurious(os);
    CHECK(xe->irq.while_disabled == 1 && os->device_lost == 1);
    os->bar_dead = false;
    done6(os, xe);
}

/* --- waits that sleep ---------------------------------------------------------------------------------------- */

static bool wait_never(struct xe_device *xe, void *arg)
{
    (void)xe;
    (*(u32 *)arg)++;
    return false;
}

static bool wait_at_once(struct xe_device *xe, void *arg)
{
    (void)xe;
    (*(u32 *)arg)++;
    return true;
}

static bool wait_storm(struct xe_device *xe, void *arg)
{
    (void)arg;
    return xe->irq.storm;
}

static bool wait_g2h_arrived(struct xe_device *xe, void *arg)
{
    return xe->guc.ct.g2h_received != *(const u32 *)arg;
}

static void test_irq_waits(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct xe_bo *bo = NULL;
    u32 looks = 0, sleeps, timeouts;
    int ret_irq, ret_poll, ret_irq2, ret_poll2;
    u64 start;

    os = up7(xe, 0, NULL);
    if (!os)
        return;
    CHECK(xe_gt_fw_get(xe) == 0);

    /* a wait for what never happens: its whole time, a slice at a time, each ended by the clock, nothing found */
    sleeps = xe->irq.sleeps;
    timeouts = xe->irq.timeouts;
    start = xe_os_time_us();
    CHECK(xe_guc_ct_wait(xe, wait_never, &looks, 35000, XE_WAIT_G2H) == -XE_ETIMEDOUT);
    CHECK(xe_os_time_us() - start >= 35000 && xe_os_time_us() - start < 36000);
    CHECK(xe->irq.sleeps == sleeps + 4 && xe->irq.timeouts == timeouts + 4 && looks >= 5 && looks <= 10);
    CHECK(xe->irq.missed == 0 && xe->irq.polled == 0 && xe->irq.woken == sleeps);
    /* of a kind no interrupt announces: it polls, and never sleeps */
    sleeps = xe->irq.sleeps;
    start = xe_os_time_us();
    CHECK(xe_guc_ct_wait(xe, wait_never, &looks, 3000, XE_WAIT_POLL) == -XE_ETIMEDOUT && xe->irq.sleeps == sleeps);
    CHECK(xe_os_time_us() - start >= 3000 && xe_os_time_us() - start < 6000);
    /* for what is so already: no sleep; and no time at all still gets a look */
    looks = 0;
    CHECK(xe_guc_ct_wait(xe, wait_at_once, &looks, 1000000, XE_WAIT_G2H | XE_WAIT_JOB) == 0 && looks == 1);
    CHECK(xe_guc_ct_wait(xe, wait_never, &looks, 0, XE_WAIT_G2H) == -XE_ETIMEDOUT && xe->irq.sleeps == sleeps);

    /* a message of the card's lost on its way: the clock finds the interrupt pending, a slice later, and handles it */
    os->irq_lose_next = 1;
    start = xe_os_time_us();
    CHECK(xe_gt_tlb_invalidation_guc(xe) == 0);
    CHECK(xe_os_time_us() - start >= XE_IRQ_WAIT_SLICE_US && xe_os_time_us() - start < 2 * XE_IRQ_WAIT_SLICE_US);
    CHECK(xe->irq.polled == 1 && xe->irq.missed == 0 && os->irq_lost == 1 && os->irq_lose_next == 0);
    /* and the next one is announced again */
    start = xe_os_time_us();
    CHECK(xe_gt_tlb_invalidation_guc(xe) == 0 && xe_os_time_us() - start < 200 && xe->irq.polled == 1);
    /* a GuC that writes and raises nothing: the clock finds the message itself */
    os->irq_guc_silent = true;
    CHECK(xe_gt_tlb_invalidation_guc(xe) == 0 && xe->irq.missed == 1 && xe->irq.polled == 1);
    os->irq_guc_silent = false;
    /* a job of the driver's own (the copy engine clears a new buffer): its interrupt lost, then never raised */
    os->irq_lose_next = 1;
    CHECK(xe_bo_create(xe, SZ_64K, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER, &bo) == 0 && xe->irq.polled == 2);
    xe_bo_put(xe, bo);
    os->irq_engine_silent = true;
    CHECK(xe_bo_create(xe, SZ_64K, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER, &bo) == 0 && xe->irq.missed == 2);
    CHECK(xe->irq.polled == 2 && os->errors_logged == 0);
    xe_bo_put(xe, bo);
    /*
     * ... and raised late, at the n-th register access of the looks the sleeper takes when the clock ends its sleep
     * (a look at the registers, which finds nothing; then, the job being done all the same, a second one). Up to
     * the second look's read it is found pending; after that it was not announced in time, and comes afterwards.
     */
    {
        const struct xe_hw_engine *bcs = &xe->gt.hw_engines[XE_HW_ENGINE_BCS0];
        int n;

        for (n = 1; n <= 8; n++) {
            const u32 polled = xe->irq.polled, missed = xe->irq.missed, user = bcs->irq_user;

            os->irq_inject_src = MOCK_IRQ_BCS;
            os->irq_inject_vec = GT_RENDER_USER_INTERRUPT;
            os->irq_inject_after = n;
            CHECK(xe_bo_create(xe, SZ_64K, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER, &bo) == 0);
            xe_bo_put(xe, bo);
            /* a message may have gone out as well, when the master was on at that instant: it finds nothing more */
            while (mock_irq_deliver(os))
                ;
            if (n <= 5) {
                CHECK(xe->irq.polled == polled + 1 && xe->irq.missed == missed && bcs->irq_user == user + 1);
                CHECK(os->irq_inject_after == 0);
            } else {
                CHECK(xe->irq.polled == polled && xe->irq.missed == missed + 1 && bcs->irq_user == user + (n == 6));
                CHECK((n == 6) == (os->irq_inject_after == 0));
                os->irq_inject_after = 0;
            }
            CHECK(os->irq_dw[0] == 0 && os->irq_master && !os->irq_dw_locked[0] && !os->irq_msg_pending);
        }
    }
    os->irq_engine_silent = false;
    CHECK(xe_irq_armed(xe) && !xe->wedged);

    /*
     * A wait with no time at all still looks once: a message whose interrupt was lost is found by it (a client's new
     * context, which the GuC reports on).
     */
    {
        const u32 polled = xe->irq.polled;
        struct uclient c;
        u32 before, *cs;

        if (!uclient_open(xe, &c, T1, false))
            return;
        cs = bb_sdi(c.bb, L6_DATA, 0x0a0a0a0a);
        *cs++ = MI_BATCH_BUFFER_END;
        os->irq_msgs_lost = true;
        before = xe->guc.ct.g2h_received;
        CHECK(u_exec(xe, c.xef, c.q, L6_BATCH, 0, c.out) == 0);
        xe_os_udelay(5);
        CHECK(!os->irq_msg_pending && xe->guc.ct.g2h_received == before && os->irq_dw[0] != 0);
        CHECK(xe_guc_ct_wait(xe, wait_g2h_arrived, &before, 0, XE_WAIT_G2H) == 0 && xe->irq.polled == polled + 1);
        CHECK(sync_fence(c.xef, c.out)->signaled && c.d[0] == 0x0a0a0a0a && os->irq_dw[0] == 0);
        os->irq_msgs_lost = false;
        xe_file_close(xe, c.xef);
    }

    /* the GuC goes silent under a wait that sleeps: the same answer, after the same time, as under one that polls */
    os->ct_drop_replies = true;
    start = xe_os_time_us();
    ret_irq = xe_gt_tlb_invalidation_guc(xe);
    CHECK(ret_irq == -XE_ETIMEDOUT && xe_os_time_us() - start >= 250000 && xe_os_time_us() - start < 262000);
    xe_gt_fw_put(xe);
    os->ct_drop_replies = false;
    done6(os, xe);

    /* the channel breaks under a wait that sleeps: what a wait that polls is returned for the same break */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    CHECK(xe_gt_fw_get(xe) == 0);
    os->ct_corrupt_g2h = true;
    ret_irq = xe_gt_tlb_invalidation_guc(xe);
    CHECK(xe->guc.ct.g2h.info.broken && xe->irq.handled > 0);
    /* whoever waits next is told the channel is dead, as a wait that polls is, and does not wait for it */
    start = xe_os_time_us();
    ret_irq2 = xe_gt_tlb_invalidation_guc(xe);
    CHECK(xe_os_time_us() - start < 1000);
    xe_gt_fw_put(xe);
    done6(os, xe);
    os = up_to_stage(xe, XE_STAGE_MIG_FRESH, &(struct xe_options){ .mig_size_kb = 64 });
    if (!os)
        return;
    CHECK(xe_gt_fw_get(xe) == 0);
    os->ct_corrupt_g2h = true;
    ret_poll = xe_gt_tlb_invalidation_guc(xe);
    ret_poll2 = xe_gt_tlb_invalidation_guc(xe);
    xe_gt_fw_put(xe);
    done6(os, xe);
    CHECK(ret_irq == ret_poll && ret_irq == -XE_EPROTO && ret_irq2 == ret_poll2 && ret_irq2 == -XE_EPIPE);

    /* the interrupt is given up while the driver sleeps in the core: the sleeper is woken, and polls from there */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    timeouts = xe->irq.timeouts;
    os->irq_display_stuck = true;
    mock_irq_foreign(os);
    start = xe_os_time_us();
    CHECK(xe_guc_ct_wait(xe, wait_storm, NULL, 50000, XE_WAIT_G2H) == 0 && xe->irq.storm);
    CHECK(xe->irq.timeouts == timeouts && xe_os_time_us() - start < 1000 && !os->irq_master);
    done6(os, xe);

    /* how long a thread may sleep before it makes its call again: until the moment the call named, if it named one */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    xe->again_at_us = 0;
    CHECK(xe_file_again_us(xe, 100000) == 100000 && xe_file_again_us(xe, 1) == 1);
    xe->again_at_us = xe_os_time_us() + 500;
    CHECK(xe_file_again_us(xe, 100000) <= 500 && xe_file_again_us(xe, 100000) >= 490 && xe_file_again_us(xe, 50) == 50);
    xe->again_at_us = xe_os_time_us() - 1;
    CHECK(xe_file_again_us(xe, 100000) == 0);
    xe->again_at_us = xe_os_time_us() + 1;              /* (the look at the clock takes that long) */
    CHECK(xe_file_again_us(xe, 100000) == 0);
    xe_again_at(xe, 7);
    xe_again_at(xe, 9);
    CHECK(xe->again_at_us == 7);
    xe->again_at_us = 0;
    xe_again_at(xe, 9);
    CHECK(xe->again_at_us == 9);
    done6(os, xe);
}

/* --- clients ------------------------------------------------------------------------------------------------- */

/* How many contexts are on an engine's list, or -1 if the list is not a list. */
static int irq_list_len(const struct xe_hw_engine *hwe)
{
    const struct xe_exec_queue *q, *prev = NULL;
    int n = 0;

    for (q = hwe->irq_queues; q; prev = q, q = q->irq_next, n++)
        if (q->irq_prev != prev || !q->irq_linked || q->hwe != hwe || !q->pending || n > 1000)
            return -1;
    return n;
}

/* A list that is not what it must be is not walked again: the test ends there. */
#define LIST_IS(hwe_, want_)                                    \
    do {                                                        \
        CHECK(irq_list_len(hwe_) == (want_));                   \
        if (irq_list_len(hwe_) != (want_))                      \
            return;                                             \
    } while (0)

struct hook7 {
    struct xe_device *xe;
    struct uclient *other;      /* a second client that works while the first sleeps */
    struct xe_file *xef;        /* or: the first client's own second thread */
    u32 signal;                 /* ... which signals this sync object */
    volatile u32 *release;      /* a word the sleeper's batch waits for */
    bool after_storm;           /* ... once the driver has given the interrupt up */
    int ran, ret;
};

static void hook7_run(struct xe_os *os, void *arg)
{
    struct hook7 *h = arg;
    struct xe_device *xe = h->xe;

    (void)os;
    if (h->after_storm && !xe->irq.storm)
        return;
    if (h->ran++)
        return;
    if (h->other)
        h->ret = uclient_store(xe, h->other, 0, 2, 0xb7b7b7b7);
    if (h->signal) {
        struct drm_syncobj_array a = { .handles = UP(&h->signal), .count_handles = 1 };

        h->ret = UCALL(h->xef, DRM_IOCTL_SYNCOBJ_SIGNAL, a);
    }
    if (h->release)
        *h->release = 1;
}

static void test_level7_clients(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_hw_engine *rcs = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
    struct xe_os *os;
    struct uclient a, b;
    struct hook7 hook;
    u32 i, *cs, sleeps, user, s1;
    u64 start;
    int ret;

    os = up7(xe, 0, NULL);
    if (!os || !uclient_open(xe, &a, T1, false) || !uclient_open(xe, &b, T2, false))
        return;

    /* job after job, each waited for: every wait is ended by its job's interrupt, and by nothing else */
    sleeps = xe->irq.sleeps;
    user = rcs->irq_user;
    for (i = 0; i < 200; i++) {
        ret = uclient_store(xe, &a, (i % 16) * 64, i % 1024, 0xa7000000u | i);
        if (ret || a.d[i % 1024] != (0xa7000000u | i))
            break;
    }
    CHECK(i == 200 && rcs->irq_user == user + 200 && os->irq_raised[MOCK_IRQ_RCS] >= 200);
    CHECK(xe->irq.sleeps >= sleeps + 200 && xe->irq.woken == xe->irq.sleeps && xe->irq.timeouts == 0);
    CHECK(xe->irq.missed == 0 && xe->irq.polled == 0 && xe->irq.none == 0 && !rcs->irq_queues);

    /*
     * While one client's thread sleeps over a job that waits for it, the core is free: another client runs a job
     * from start to finish (its own waits asleep), and then lets the first one's batch go on.
     */
    a.s[0] = 0;
    a.d[0] = 0;
    cs = bb_sema(a.bb, L6_SYNC, 1);
    cs = bb_sdi(cs, L6_DATA, 0x11117777);
    *cs++ = MI_BATCH_BUFFER_END;
    memset(&hook, 0, sizeof(hook));
    hook.xe = xe;
    hook.other = &b;
    hook.release = &a.s[0];
    os->irq_idle_hook = hook7_run;
    os->irq_idle_arg = &hook;
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);
    CHECK(u_wait(xe, a.xef, a.out, 1000000) == 0);
    os->irq_idle_hook = NULL;
    CHECK(hook.ran >= 1 && hook.ret == 0 && b.d[2] == 0xb7b7b7b7 && a.d[0] == 0x11117777);
    CHECK(xe->irq.missed == 0 && xe->irq.polled == 0 && os->preemptions >= 1 && xe->client_bans == 0);

    /* a sync object another thread signals: no interrupt comes of that, and the sleeper is woken all the same */
    s1 = u_sync(xe, a.xef, 0);
    memset(&hook, 0, sizeof(hook));
    hook.xe = xe;
    hook.xef = a.xef;
    hook.signal = s1;
    os->irq_idle_hook = hook7_run;
    os->irq_idle_arg = &hook;
    {
        struct drm_syncobj_wait w = { .handles = UP(&s1), .count_handles = 1,
                                      .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT };
        const u32 timeouts = xe->irq.timeouts;

        start = xe_os_time_us();
        w.timeout_nsec = (s64)((start + 50000) * 1000);
        while ((ret = UCALL(a.xef, DRM_IOCTL_SYNCOBJ_WAIT, w)) == -XE_EAGAIN)
            u_again(xe);
        CHECK(ret == 0 && hook.ran >= 1 && hook.ret == 0 && xe_os_time_us() - start < 1000);
        CHECK(xe->irq.timeouts == timeouts);
    }
    os->irq_idle_hook = NULL;

    /* a wait with a time of its own sleeps no longer than that, however far off the next interrupt is */
    a.s[0] = 0;
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);
    start = xe_os_time_us();
    CHECK(u_wait(xe, a.xef, a.out, 3000) == -XE_ETIME);
    CHECK(xe_os_time_us() - start >= 3000 && xe_os_time_us() - start < 3200 && xe->client_bans == 0);
    /*
     * ... and that time is the call's own: an exec that has to wait for the same job, made next, is told to sleep
     * for as long as the OS layer lets it (the job's own limit is seconds away), not until the old wait's time.
     */
    {
        const u32 s3 = u_sync(xe, a.xef, 0), timeouts = xe->irq.timeouts;
        const int idle = os->irq_idle_waits;

        cs = bb_sdi(a.bb + 0x100, L6_DATA + 4, 0x22227777);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH + 0x400, a.out, s3) == -XE_EAGAIN);
        CHECK(xe_file_again_us(xe, 100000) == 100000 && xe_file_again_us(xe, 7) == 7);
        a.s[0] = 1;
        while ((ret = u_exec(xe, a.xef, a.q, L6_BATCH + 0x400, a.out, s3)) == -XE_EAGAIN)
            u_again(xe);
        CHECK(ret == 0 && os->irq_idle_waits == idle + 1 && u_wait(xe, a.xef, s3, 1000000) == 0 && a.d[1] == 0x22227777);
        CHECK(xe->irq.timeouts == timeouts && xe->irq.missed == 0);
    }

    /*
     * Several contexts of one client on the engine at once, each with a job that waits for the process: they are
     * all on the engine's list, in whatever order they come and go, and one interrupt finishes every job that ended.
     */
    {
        u32 q[3], out[3], k;

        for (k = 0; k < 3; k++) {
            q[k] = u_queue(xe, a.xef, a.vm);
            out[k] = u_sync(xe, a.xef, 0);
            a.s[4 + k] = 0;
            cs = bb_sema(a.bb + 0x200 + 0x40 * k, L6_SYNC + 16 + 4 * k, 1);
            cs = bb_sdi(cs, L6_DATA + 64 + 4 * k, 0x33330000u | k);
            *cs++ = MI_BATCH_BUFFER_END;
            CHECK(q[k] && out[k] && u_exec(xe, a.xef, q[k], L6_BATCH + 0x800 + 0x100 * k, 0, out[k]) == 0);
            LIST_IS(rcs, (int)k + 1);
        }
        /* the one in the middle of the list first */
        a.s[5] = 1;
        CHECK(u_wait(xe, a.xef, out[1], 1000000) == 0 && a.d[17] == 0x33330001);
        LIST_IS(rcs, 2);
        CHECK(u_peek(xe, a.xef, out[0]) == -XE_ETIME && u_peek(xe, a.xef, out[2]) == -XE_ETIME);
        /* the other two in the same instant: found finished by the handler, before any call looks */
        a.s[4] = a.s[6] = 1;
        for (k = 0; k < 8 && irq_list_len(rcs) > 0; k++) {
            xe_os_udelay(5);
            while (mock_irq_deliver(os))
                ;
        }
        LIST_IS(rcs, 0);
        CHECK(sync_fence(a.xef, out[0])->signaled && sync_fence(a.xef, out[2])->signaled);
        CHECK(a.d[16] == 0x33330000 && a.d[18] == 0x33330002);
        /* a context destroyed with its job still waiting comes off the list, wherever it is on it */
        a.s[4] = a.s[5] = a.s[6] = 0;
        for (k = 0; k < 3; k++)
            CHECK(u_exec(xe, a.xef, q[k], L6_BATCH + 0x800 + 0x100 * k, 0, out[k]) == 0);
        LIST_IS(rcs, 3);
        CHECK(u_queue_destroy(xe, a.xef, q[2]) == 0);
        LIST_IS(rcs, 2);
        CHECK(u_queue_destroy(xe, a.xef, q[0]) == 0);
        LIST_IS(rcs, 1);
        CHECK(rcs->irq_queues->irq_next == NULL && u_queue_destroy(xe, a.xef, q[1]) == 0);
        LIST_IS(rcs, 0);
        CHECK(os->gt_resets == 0);
        CHECK(sync_fence(a.xef, out[0])->signaled && sync_fence(a.xef, out[0])->error == -XE_ECANCELED);
        CHECK(xe->irq.missed == 0 && xe->irq.polled == 0 && xe->client_bans == 0);
    }

    /* the interrupt of a client's job lost on its way: the sleeper's clock finds it pending and the job done */
    {
        const u32 polled = xe->irq.polled;

        os->irq_lose_next = 1;
        start = xe_os_time_us();
        CHECK(uclient_store(xe, &a, 0x400, 20, 0x20202020) == 0 && a.d[20] == 0x20202020);
        CHECK(xe->irq.polled == polled + 1 && xe->irq.missed == 0 && os->irq_lost == 1);
        CHECK(xe_os_time_us() - start >= 100000 && xe_os_time_us() - start < 101000);
    }
    /* an engine that raises nothing: the clock finds the job finished with no interrupt to show for it */
    os->irq_engine_silent = true;
    CHECK(uclient_store(xe, &a, 0x400, 21, 0x21212121) == 0 && a.d[21] == 0x21212121 && xe->irq.missed == 1);
    os->irq_engine_silent = false;
    CHECK(uclient_store(xe, &a, 0x400, 22, 0x22222222) == 0 && xe->irq.missed == 1 && os->errors_logged == 0);

    /*
     * The card starts interrupting for something that is not the GT's and cannot be quieted, with a client asleep
     * over a job: the interrupt is given up, the sleeper is woken, and its job is found by polling.
     */
    {
        const u32 timeouts = xe->irq.timeouts;

        a.s[0] = 0;
        cs = bb_sema(a.bb, L6_SYNC, 1);
        cs = bb_sdi(cs, L6_DATA + 92, 0x23232323);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);
        memset(&hook, 0, sizeof(hook));
        hook.xe = xe;
        hook.release = &a.s[0];
        hook.after_storm = true;
        os->irq_idle_hook = hook7_run;
        os->irq_idle_arg = &hook;
        os->irq_display_stuck = true;
        mock_irq_foreign(os);
        CHECK(u_wait(xe, a.xef, a.out, 1000000) == 0 && a.d[23] == 0x23232323 && hook.ran >= 1);
        CHECK(xe->irq.timeouts == timeouts);            /* the sleeper was woken, not left to its clock */
        os->irq_idle_hook = NULL;
    }
    CHECK(xe->irq.storm && !xe_irq_armed(xe) && !os->irq_master && os->errors_logged == 1 && xe->serving);
    CHECK(uclient_store(xe, &b, 0x400, 24, 0x24242424) == 0 && b.d[24] == 0x24242424 && !xe->wedged);
    xe_file_close(xe, a.xef);
    xe_file_close(xe, b.xef);
    CHECK(xe->nfiles == 0 && xe->user_queues == 0 && xe->guc.submission_state.queues == 1 && os->gt_resets == 0);
    done6(os, xe);

    /* ... and with the driver itself asleep in the core over a job of its own (the copy engine clears a buffer) */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    {
        struct xe_bo *bo = NULL;

        const u32 timeouts = xe->irq.timeouts;

        os->irq_display_stuck = true;
        mock_irq_foreign(os);
        CHECK(xe_bo_create(xe, SZ_64K, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER, &bo) == 0 && xe->irq.storm);
        CHECK(xe->irq.timeouts == timeouts);
        CHECK(!xe_irq_armed(xe) && os->irq_handler_calls >= (int)XE_IRQ_STORM_LIMIT && xe_migrate_ready(xe));
        xe_bo_put(xe, bo);
    }
    done6(os, xe);

    /*
     * A batch that never ends, alone on the engine, with its client asleep over it and no interrupt to come: the
     * sleeper is up again when the job's time is over, not a tenth of a second later, and the context is taken away.
     */
    os = up7(xe, 0, &(struct xe_options){ .client_job_timeout_ms = 20 });
    if (!os || !uclient_open(xe, &a, T1, false))
        return;
    cs = a.bb;
    *cs++ = BB_START;
    *cs++ = lower_32_bits(L6_BATCH);
    *cs++ = upper_32_bits(L6_BATCH);
    start = xe_os_time_us();
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0 && u_wait(xe, a.xef, a.out, 1000000) == 0);
    CHECK(xe_os_time_us() - start >= 20000 && xe_os_time_us() - start < 22000);
    CHECK(xe->client_bans == 1 && sync_fence(a.xef, a.out)->error == -XE_ETIME && os->engine_resets == 1);
    CHECK(!xe->wedged && xe_irq_armed(xe) && xe->irq.missed == 0 && xe->irq.polled == 0 && !rcs->irq_queues);
    xe_file_close(xe, a.xef);
    done6(os, xe);

    /* the GuC refuses a client's context with the client asleep: the device is wedged, and its interrupt goes too */
    os = up7(xe, 0, NULL);
    if (!os || !uclient_open(xe, &a, T1, false))
        return;
    os->guc_refuse_register = true;
    cs = bb_sdi(a.bb, L6_DATA, 0x99990000);
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);
    CHECK(u_wait(xe, a.xef, a.out, 1000000) == 0);
    CHECK(xe->wedged && !xe->serving && !xe->irq.enabled && xe->irq.installed && !os->irq_master && os->gt_resets == 1);
    CHECK(sync_fence(a.xef, a.out)->error == -XE_ECANCELED && a.d[0] == 0);
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == -XE_ECANCELED);
    xe_file_close(xe, a.xef);
    done6(os, xe);
}

/* --- letting go of the card with an interrupt on its way ------------------------------------------------------ */

static void test_level7_teardown(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient c;
    u32 *cs;
    int calls;

    /* the device is removed with a job finished and its interrupt not yet handled: the handler is not called for it */
    os = up7(xe, 0, NULL);
    if (!os || !uclient_open(xe, &c, T1, false))
        return;
    cs = bb_sdi(c.bb, L6_DATA, 0x7e7e0001);
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(u_exec(xe, c.xef, c.q, L6_BATCH, 0, c.out) == 0);
    xe_os_udelay(5);
    CHECK(os->irq_msg_pending && c.d[0] == 0x7e7e0001);
    calls = os->irq_handler_calls;
    xe_device_remove(xe);
    CHECK(os->irq_dropped_at_uninstall == 1 && os->irq_handler_calls == calls && !os->irq_handler);
    mock_irq_spurious(os);                          /* and one that comes later finds nobody */
    CHECK(os->irq_spurious_calls == 0 && os->irq_msgs_nobody == 0);
    check_clean6(os, xe);
    /* what was pending in the card was dropped with it: the next bring-up on this card starts clean, and passes */
    CHECK(os->irq_dw[0] == 0 && os->irq_gfx == 0);
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64 });
    CHECK(xe_device_probe(xe) == 0 && xe->reached == XE_STAGE_IRQ_CLIENT && xe->serving && os->errors_logged == 0);
    CHECK(xe->irqtest.quiet_irqs == 0 && xe->irq.missed == 0 && xe->irq.polled == 0 && xe->irq.unknown == 0);
    CHECK(xe->irqtest.user_irqs[0] == XE_IRQTEST_JOBS);
    done6(os, xe);

    /* ... with a job still on the engine, waiting for its process, and another context's interrupt pending */
    os = up7(xe, 0, NULL);
    if (!os || !uclient_open(xe, &c, T1, false))
        return;
    {
        const u32 cq = u_queue_class(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_COPY), s2 = u_sync(xe, c.xef, 0);

        c.s[0] = 0;
        cs = bb_sema(c.bb, L6_SYNC, 1);
        *cs++ = MI_BATCH_BUFFER_END;
        cs = bb_sdi(c.bb + 0x40, L6_DATA + 4, 0x7e7e0002);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(u_exec(xe, c.xef, c.q, L6_BATCH, 0, c.out) == 0 && u_exec(xe, c.xef, cq, L6_BATCH + 0x100, 0, s2) == 0);
        xe_os_udelay(5);
        CHECK(os->irq_msg_pending && c.d[1] == 0x7e7e0002 && os->sema_waits >= 1);
    }
    xe_device_remove(xe);
    CHECK(os->irq_dropped_at_uninstall == 1 && os->gt_resets == 0);
    check_clean6(os, xe);
    mock_destroy(os);

    /* a new bring-up over a device with an interrupt pending: the old one is dropped, and the new level is quiet */
    os = up7(xe, 0, NULL);
    if (!os)
        return;
    mock_irq_foreign(os);
    CHECK(os->irq_msg_pending);
    xe_device_remove(xe);
    CHECK(os->irq_dropped_at_uninstall == 1);
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    xe_device_set_options(xe, &(struct xe_options){ .mig_size_kb = 64 });
    CHECK(xe_device_probe(xe) == 0 && xe->reached == XE_STAGE_IRQ_CLIENT && xe->serving);
    CHECK(xe->irqtest.quiet_irqs == 0 && xe->irq.foreign == 0 && xe->irq.none == 0 && os->errors_logged == 0);
    done6(os, xe);

    /* wedged with an interrupt pending: it stays where it is until the driver lets go, and is never handled */
    os = up7(xe, 0, NULL);
    if (!os || !uclient_open(xe, &c, T1, false))
        return;
    cs = bb_sdi(c.bb, L6_DATA, 0x7e7e0003);
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(u_exec(xe, c.xef, c.q, L6_BATCH, 0, c.out) == 0);
    xe_os_udelay(5);
    CHECK(os->irq_msg_pending);
    calls = os->irq_handler_calls;
    xe_device_declare_wedged(xe, "a test");
    CHECK(os->irq_msg_pending && !mock_irq_deliver(os) && os->irq_handler_calls == calls);
    CHECK(u_wait(xe, c.xef, c.out, 100000) == 0 && sync_fence(c.xef, c.out)->signaled);
    xe_device_remove(xe);
    CHECK(os->irq_dropped_at_uninstall == 1 && os->irq_handler_calls == calls);
    check_clean6(os, xe);
    mock_destroy(os);
}

/* The whole of level 7 with Intel's own firmware image (its private data decides where everything in the ADS is). */
static void test_real_firmware_level7(const char *path)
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
    xe_device_init(xe, os, XE_LEVEL_IRQ);
    CHECK(xe_device_probe(xe) == 0);
    if (brought_up(os, xe, XE_STAGE_IRQ_CLIENT)) {
        CHECK(xe->serving && xe_irq_armed(xe) && xe->irqtest.client_ok && xe->irq.missed == 0 && xe->irq.polled == 0);
        CHECK(xe->migtest.fresh_ok && xe->clienttest.close_ok && os->errors_logged == 0);
        if (uclient_open(xe, &c, T1, false)) {
            CHECK(uclient_store(xe, &c, 0, 3, 0x1234abcd) == 0 && c.d[3] == 0x1234abcd);
            CHECK(xe->irq.woken == xe->irq.sleeps && xe->irq.timeouts == 0);
            xe_file_close(xe, c.xef);
        }
        done6(os, xe);
    }
    free(data);
}

/* --- the way the kext drives it: through the bridge ----------------------------------------------------------- */

/* ArcXe::clientCall, with the model's idle wait where the kext lets go of the core and sleeps. */
static int bridge_call(void *core, struct xe_os *os, void *client, unsigned long request, void *arg, u32 size, int *slept)
{
    const u64 start = xe_os_time_us(), limit = 100 * 1000;

    for (;;) {
        const int ret = arcxe_core_client_call(core, client, ARCXE_NR(request), arg, size);
        const u64 waited = xe_os_time_us() - start;

        if (ret != -ARCXE_EAGAIN || waited > limit)
            return ret;
        if (arcxe_core_irq_armed(core)) {
            const u32 usec = arcxe_core_client_sleep_us(core, (u32)(limit - waited) + 1);

            if (usec) {
                (*slept)++;
                arcxe_core_client_waited(core, mock_irq_idle_wait(os, usec) == 0);
            }
        } else {
            xe_os_udelay(20);
        }
    }
}

static void test_level7_bridge(void)
{
    const struct ArcXeOptions opt = { .migSizeKb = 64 }, off = { .migSizeKb = 64, .irqOff = 1 };
    const struct ArcXeOptions ctl = { .migSizeKb = 64, .irqNoGuc = 1 }, ctl2 = { .migSizeKb = 64, .irqNoEngine = 1 };
    struct xe_device *xe = malloc(arcxe_core_size());
    struct xe_os *os = fresh7();
    struct ArcXeInfo info;
    void *client = NULL;
    int slept = 0;
    u64 start;

    CHECK(arcxe_core_max_level() == XE_LEVEL_STATE);
    arcxe_core_init(xe, os, 7);
    arcxe_core_set_options(xe, &ctl);
    CHECK(xe->opt.irq_no_guc == 1 && xe->opt.irq_no_engine == 0 && !xe->opt.irq_off);
    arcxe_core_set_options(xe, &ctl2);
    CHECK(xe->opt.irq_no_guc == 0 && xe->opt.irq_no_engine == 1 && !xe->opt.irq_off);
    arcxe_core_set_options(xe, &off);
    CHECK(xe->opt.irq_off == 1 && !xe->opt.irq_no_guc);
    arcxe_core_set_options(xe, &opt);
    CHECK(arcxe_core_probe(xe) == 0 && arcxe_core_irq_armed(xe) == 1);
    arcxe_core_info(xe, &info);
    CHECK(info.level == 7 && info.reached == XE_STAGE_IRQ_CLIENT && !strcmp(info.reachedName, "irq-client") && info.serving);
    CHECK(info.irqInstalled && info.irqEnabled && info.irqGuc && info.irqEngines && !info.irqStorm && !info.irqLostDevice);
    CHECK(info.irqFoundMaster == MOCK_IRQ_STALE_MASTER && info.irqFoundTile == 0 && info.irqFoundRenderEnable == 0);
    CHECK(info.irqHandled == xe->irq.handled && info.irqHandled > 0 && info.irqEmpty == 0 && info.irqWhileOff == 0);
    CHECK(info.irqFromGuc == xe->irq.guc && info.irqUserRender == xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_user);
    CHECK(info.irqUserCopy == xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_user && info.irqUserCopy >= 4);
    CHECK(info.irqSleeps == xe->irq.sleeps && info.irqWoken == info.irqSleeps && info.irqByClock == 0);
    CHECK(info.irqPolled == 0 && info.irqMissed == 0 && info.irqUnknown == 0 && info.irqNotGt == 0 && info.irqWakes > 0);
    CHECK(info.itInstallOk && info.itGucOk && info.itEngineOk && info.itClientOk && info.itQuietInterrupts == 0);
    CHECK(info.itQuietMicroseconds >= 20000 && info.itGucRequests == 1 && info.itGucInterrupts == 1 && info.itGucWoken == 1);
    CHECK(info.itJobs[0] == 4 && info.itJobs[1] == 4 && info.itUserInterrupts[0] == 4 && info.itUserInterrupts[1] == 4);
    CHECK(info.itJobWoken[0] == 3 && info.itJobWoken[1] == 3 && info.itJobMicroseconds[0][0] > 0 && info.itJobMicroseconds[1][3] > 0);
    CHECK(info.itClientJobs == 3 && info.itClientAgain == 1 && info.itClientWoken >= 2 && info.itClientCalls > 10);
    CHECK(info.itClientMicroseconds[0] > 0 && info.itClientMicroseconds[1] > 0 && info.itChecks == 4 && info.itMismatches == 0);
    CHECK(info.ctJobs == 4 && info.clientJobs == 7);

    /* a process, as the kext serves it: its wait sleeps once, for as long as the core says, and is woken */
    CHECK(arcxe_core_irq_armed(xe) && arcxe_core_client_open(xe, T1, 0, &client) == 0 && client);
    if (client) {
        struct uclient c;
        struct drm_syncobj_wait w;
        u32 *cs;

        memset(&c, 0, sizeof(c));
        c.xef = client;
        c.vm = u_vm(xe, c.xef, DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE);
        c.batch = U_VRAM(xe, c.xef, SZ_64K);
        c.data = U_SYS(xe, c.xef, SZ_4K);
        c.out = u_sync(xe, c.xef, 0);
        c.bb = u_map(xe, c.xef, c.batch);
        c.d = u_map(xe, c.xef, c.data);
        CHECK(c.bb && c.d && u_bind(xe, c.xef, c.vm, c.batch, L6_BATCH, SZ_64K) == 0 &&
              u_bind(xe, c.xef, c.vm, c.data, L6_DATA, SZ_4K) == 0);
        c.q = u_queue(xe, c.xef, c.vm);
        if (c.bb && c.d && c.q) {
            cs = bb_sdi(c.bb, L6_DATA, 0xb41d6e00);
            *cs++ = MI_BATCH_BUFFER_END;
            CHECK(u_exec(xe, c.xef, c.q, L6_BATCH, 0, c.out) == 0);
            memset(&w, 0, sizeof(w));
            w.handles = UP(&c.out);
            w.count_handles = 1;
            w.timeout_nsec = (s64)((xe_os_time_us() + 1000000) * 1000);
            CHECK(bridge_call(xe, os, client, DRM_IOCTL_SYNCOBJ_WAIT, &w, sizeof(w), &slept) == 0);
            CHECK(slept == 1 && c.d[0] == 0xb41d6e00 && xe->irq.woken == xe->irq.sleeps && xe->irq.timeouts == 0);
            /* a wait that runs out of time, slept through in one piece, and not a microsecond longer than asked */
            c.d[1] = 0;
            cs = bb_sema(c.bb + 0x40, L6_DATA + 4, 1);
            *cs++ = MI_BATCH_BUFFER_END;
            CHECK(u_exec(xe, c.xef, c.q, L6_BATCH + 0x100, 0, c.out) == 0);
            start = xe_os_time_us();
            w.timeout_nsec = (s64)((start + 2500) * 1000);
            slept = 0;
            CHECK(bridge_call(xe, os, client, DRM_IOCTL_SYNCOBJ_WAIT, &w, sizeof(w), &slept) == -XE_ETIME);
            CHECK(slept == 1 && xe->irq.timeouts == 1 && xe->irq.sleeps == xe->irq.woken + 1);
            CHECK(xe_os_time_us() - start >= 2500 && xe_os_time_us() - start < 2600);
            /* the job goes on with its interrupt lost on the way: the kext's sleeper finds it pending */
            os->irq_lose_next = 1;
            c.d[1] = 1;
            w.timeout_nsec = (s64)((xe_os_time_us() + 1000000) * 1000);
            CHECK(bridge_call(xe, os, client, DRM_IOCTL_SYNCOBJ_WAIT, &w, sizeof(w), &slept) == 0);
        }
        arcxe_core_client_close(xe, client);
    }
    arcxe_core_info(xe, &info);
    CHECK(info.clients == 0 && info.irqByClock == 2 && info.irqPolled == 1 && info.irqMissed == 0);

    /* irq=0 through the bridge: level 7 is level 6 */
    arcxe_core_remove(xe);
    check_clean6(os, xe);
    arcxe_core_init(xe, os, 7);
    arcxe_core_set_options(xe, &off);
    CHECK(arcxe_core_probe(xe) == 0 && !arcxe_core_irq_armed(xe) && arcxe_core_serving(xe));
    arcxe_core_info(xe, &info);
    CHECK(info.reached == XE_STAGE_CLIENT_CLOSE && !info.irqInstalled && !info.itInstallOk && info.irqSleeps == 0);
    CHECK(arcxe_core_client_sleep_us(xe, 100) == 100);
    arcxe_core_remove(xe);
    check_clean6(os, xe);
    mock_destroy(os);
    free(xe);
}
