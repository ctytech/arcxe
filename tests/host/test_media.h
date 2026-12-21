/* SPDX-License-Identifier: MIT */
/*
 * The video engines on the model (xe_media.c, config media=1): the four stages after level 8's, what they leave on
 * the card, what a process may do with the engines afterwards, the controls, and a sleep. Included by test_core.c
 * after test_pm.h, whose helpers and those of the levels before it uses.
 *
 * The model's card has the engines of the A750 this was first run on: decoders 0 and 2, enhancers 0 and 1.
 */

#define MEDIA_IRQS      ((u32)(GT_RENDER_USER_INTERRUPT | GT_RENDER_PIPECTL_NOTIFY_INTERRUPT))
#define MEDIA_DMASK     (MEDIA_IRQS << 16 | MEDIA_IRQS)

static const int media_model_engines[4] = { MOCK_VCS(0), MOCK_VCS(2), MOCK_VECS(0), MOCK_VECS(1) };

/* Level 8 and the media stages on a card the caller has prepared, stopped after `stage` (0: run to the end). */
static bool up_media_on(struct xe_os *os, struct xe_device *xe, enum xe_stage stage, const struct xe_options *extra)
{
    struct xe_options opt = extra ? *extra : (struct xe_options){ 0 };

    if (!opt.mig_size_kb)
        opt.mig_size_kb = 64;
    opt.media = 1;
    opt.stop_after = stage;
    xe_device_init(xe, os, XE_LEVEL_STATE);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, stage ? stage : XE_STAGE_MEDIA_CLIENT))
        return false;
    xe->opt.stop_after = 0;
    return true;
}

/* The engine query, as a process asks it; how many engines of the class it lists. */
static u32 media_listed(struct xe_device *xe, struct xe_file *xef, u16 class, u32 *total)
{
    union {
        struct drm_xe_query_engines engines;
        u8 bytes[sizeof(struct drm_xe_query_engines) + 16 * sizeof(struct drm_xe_engine)];
    } u;
    struct drm_xe_device_query q = { .query = DRM_XE_DEVICE_QUERY_ENGINES };
    u32 i, n = 0;

    memset(&u, 0, sizeof(u));
    CHECK(UCALL(xef, DRM_IOCTL_XE_DEVICE_QUERY, q) == 0 && q.size && q.size <= sizeof(u));
    q.data = UP(&u);
    CHECK(UCALL(xef, DRM_IOCTL_XE_DEVICE_QUERY, q) == 0);
    for (i = 0; i < u.engines.num_engines; i++)
        if (u.engines.engines[i].instance.engine_class == class && u.engines.engines[i].instance.engine_instance == n)
            n++;
    if (total)
        *total = u.engines.num_engines;
    return n;
}

/* A queue of the process's on the engines named (each: class and its number in the class). 0: refused (g_uerr). */
static u32 media_uqueue(struct xe_device *xe, struct xe_file *xef, u32 vm, u16 class, const u16 *instances, u16 count)
{
    struct drm_xe_engine_class_instance eci[8];
    struct drm_xe_exec_queue_create c = { .width = 1, .num_placements = count, .vm_id = vm, .instances = UP(eci) };
    u16 i;

    memset(eci, 0, sizeof(eci));
    for (i = 0; i < count && i < 8; i++) {
        eci[i].engine_class = class;
        eci[i].engine_instance = instances[i];
    }
    g_uerr = UCALL(xef, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c);
    return g_uerr ? 0 : c.exec_queue_id;
}

/* "store value at data+slot*4" at batch offset ofs, run in queue q of the client, waited for. */
static int media_store(struct xe_device *xe, struct uclient *c, u32 q, u32 ofs, u32 slot, u32 value)
{
    u32 *cs = c->bb + ofs / 4;
    int ret;

    cs = bb_sdi(cs, L6_DATA + slot * 4, value);
    *cs++ = MI_BATCH_BUFFER_END;
    do {
        ret = u_exec(xe, c->xef, q, L6_BATCH + ofs, 0, c->out);
        if (ret == -XE_EAGAIN)
            u_again(xe);
    } while (ret == -XE_EAGAIN);
    return ret ? ret : u_wait(xe, c->xef, c->out, 1000000);
}

/* What the stages must have left on the card for every video engine it has, and for none it has not. */
static void check_media_card(struct xe_os *os, struct xe_device *xe)
{
    unsigned int i;

    for (i = 0; i < 4; i++) {
        const struct mock_engine *eng = &os->eng[media_model_engines[i]];

        CHECK((mock_peek32(os, eng->base + 0x29c) & GFX_DISABLE_LEGACY_MODE) && mock_peek32(os, eng->base + 0x80) &&
              !(mock_peek32(os, eng->base + 0x9c) & STOP_RING));
        CHECK(eng->contexts_run > 0 && eng->batches_executed > 0);
    }
    CHECK(os->eng[MOCK_VCS(1)].contexts_run == 0 && os->eng[MOCK_VCS(3)].contexts_run == 0 &&
          os->eng[MOCK_VECS(2)].contexts_run == 0 && mock_peek32(os, os->eng[MOCK_VCS(1)].base + 0x80) == 0);
    CHECK(mock_peek32(os, VCS_VECS_INTR_ENABLE.addr) == MEDIA_DMASK &&
          mock_peek32(os, VCS0_VCS1_INTR_MASK.addr) == ~MEDIA_DMASK &&
          mock_peek32(os, VCS2_VCS3_INTR_MASK.addr) == ~MEDIA_DMASK &&
          mock_peek32(os, VECS0_VECS1_INTR_MASK.addr) == ~MEDIA_DMASK);
    CHECK(xe->gt.default_lrc[XE_ENGINE_CLASS_VIDEO_DECODE] && xe->gt.default_lrc[XE_ENGINE_CLASS_VIDEO_ENHANCE]);
}

/* The card as it must be when the video engines were never set up, or were taken away again. */
static void check_media_gone(struct xe_os *os, struct xe_device *xe)
{
    const struct xe_mediatest *m = &xe->media;
    unsigned int i, d;

    CHECK(!m->offered && !m->irq && !m->xef && !m->client_ok);
    for (i = 0; i < 4; i++) {
        const struct mock_engine *eng = &os->eng[media_model_engines[i]];
        const struct xe_hw_engine *hwe;
        unsigned int id;

        CHECK(mock_peek32(os, eng->base + 0x80) == 0);                  /* no status page of the driver's */
        for_each_hw_engine(hwe, xe, id)
            if (hwe->mmio_base == eng->base)
                CHECK(!hwe->ring_enabled && !hwe->hwsp.cpu && !hwe->irq_queues && !hwe->user_queues);
    }
    CHECK(mock_peek32(os, VCS_VECS_INTR_ENABLE.addr) == 0 && mock_peek32(os, VCS0_VCS1_INTR_MASK.addr) == ~0u &&
          mock_peek32(os, VCS2_VCS3_INTR_MASK.addr) == ~0u && mock_peek32(os, VECS0_VECS1_INTR_MASK.addr) == ~0u);
    CHECK(!xe->gt.default_lrc[XE_ENGINE_CLASS_VIDEO_DECODE] && !xe->gt.default_lrc[XE_ENGINE_CLASS_VIDEO_ENHANCE]);
    CHECK(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] && xe->gt.default_lrc[XE_ENGINE_CLASS_COPY]);
    for (d = 0; d < XE_FW_DOMAIN_COUNT; d++)
        CHECK(xe->fw[d].ref == 0);
}

/* A process that is not offered the video engines: it is told of two engines and may name no other. */
static void check_media_refused(struct xe_device *xe)
{
    static const u16 zero = 0;
    struct uclient c;
    u32 total = 0;

    CHECK(uclient_open(xe, &c, T1, false));
    if (!c.xef)
        return;
    CHECK(media_listed(xe, c.xef, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, &total) == 0 &&
          total == 2u + (xe->gt.ccs_offered ? 1u : 0u));
    CHECK(media_listed(xe, c.xef, DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE, NULL) == 0);
    CHECK(media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, &zero, 1) == 0 && g_uerr == -XE_EINVAL);
    CHECK(media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE, &zero, 1) == 0 && g_uerr == -XE_EINVAL);
    /* the render engine serves it as before */
    CHECK(uclient_store(xe, &c, 0, 0, 0x600d) == 0 && c.d[0] == 0x600d);
    xe_file_close(xe, c.xef);
}

/* --- the stages, and a process on the engines ----------------------------------------------------------------- */

static void test_media_bringup(void)
{
    static const u16 both[2] = { 0, 1 }, second = 1, third = 2;
    static struct xe_device dev;
    struct xe_device *xe = &dev;
    struct xe_os *os = fresh8();
    const struct xe_mediatest *m = &xe->media;
    struct uclient c;
    u32 q[4], total = 0, user[4], k;
    int run2, exec2;
    unsigned int d;

    if (!up_media_on(os, xe, 0, NULL))
        return;
    CHECK(xe->serving && m->offered && m->engines_ok && m->batch_ok && m->lrc_ok && m->client_ok && m->irq);
    CHECK(m->engines == 4 && m->decoders == 2 && m->enhancers == 2 && m->failed == XE_STAGE_NONE && !m->xef);
    CHECK(m->engine_entries == 4 && m->engine_checked == 4 && m->engine_mismatches == 0 && m->whitelist_entries == 4);
    CHECK(m->batch_irqs == 4 && m->lrc_classes == 2 && m->lrc_jobs == 4 && m->client_engines_listed == 4);
    CHECK(m->client_jobs == 8 && m->client_queues == 8 && m->client_spread == 2 && m->mismatches == 0);
    for (k = 0; k < 4; k++)
        CHECK(m->batch_result[k] == m->batch_value[k] && (m->batch_value[k] >> 20) == 0xED1);
    CHECK(os->asleep_accesses == 0 && os->errors_logged == 0 && !xe->wedged && xe->nfiles == 0);
    CHECK(os->gt_resets == 0 && os->stale_tlb_uses == 0 && xe->irq.missed == 0 && xe->irq.polled == 0);
    /* every job of a client's on a decoder dropped the bitstream unit's translations with the engine's */
    CHECK(os->bsd_flushes_missing == 0 && os->eng[MOCK_VCS(0)].tlb_flushes > 0 && os->eng[MOCK_VCS(2)].tlb_flushes > 0);
    check_media_card(os, xe);
    for (k = 0; k < 4; k++)
        CHECK(os->irq_raised[media_model_engines[k]] > 0 && os->irq_gated[media_model_engines[k]] == 0);
    /* the image a class's contexts start from carries the model's mark of that class's engine state */
    CHECK(((const u32 *)xe->gt.default_lrc[XE_ENGINE_CLASS_VIDEO_DECODE])[LRC_PPHWSP_SIZE / 4 + MOCK_STATE_DWORD] ==
          (MOCK_STATE_MAGIC | 0x80 | GUC_VIDEO_CLASS));
    CHECK(((const u32 *)xe->gt.default_lrc[XE_ENGINE_CLASS_VIDEO_ENHANCE])[LRC_PPHWSP_SIZE / 4 + MOCK_STATE_DWORD] ==
          (MOCK_STATE_MAGIC | 0x80 | GUC_VIDEOENHANCE_CLASS));
    for (d = 0; d < XE_FW_DOMAIN_COUNT; d++)
        CHECK(xe->fw[d].ref == 0);

    /* a process: it is told of six engines, the decoders and the enhancers numbered from 0 in their classes */
    CHECK(uclient_open(xe, &c, T1, false));
    if (!c.xef)
        return;
    CHECK(media_listed(xe, c.xef, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, &total) == 2 &&
          total == 6u + (xe->gt.ccs_offered ? 1u : 0u));
    CHECK(media_listed(xe, c.xef, DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE, NULL) == 2);
    CHECK(media_listed(xe, c.xef, DRM_XE_ENGINE_CLASS_RENDER, NULL) == 1);

    /* what it may not name: a decoder the card does not have, a class nobody set up, two classes in one queue */
    CHECK(media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, &third, 1) == 0 && g_uerr == -XE_EINVAL);
    CHECK(media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_COMPUTE, &second, 1) == 0 && g_uerr == -XE_EINVAL);
    CHECK(media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_RENDER, &second, 1) == 0 && g_uerr == -XE_EINVAL);
    {
        struct drm_xe_engine_class_instance eci[2] = { { .engine_class = DRM_XE_ENGINE_CLASS_VIDEO_DECODE },
                                                       { .engine_class = DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE } };
        struct drm_xe_exec_queue_create qc = { .width = 1, .num_placements = 2, .vm_id = c.vm, .instances = UP(eci) };

        CHECK(UCALL(c.xef, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == -XE_EINVAL);
    }

    /* the second decoder by name: its jobs run on that engine, and its interrupt announces them */
    q[0] = media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, &second, 1);
    CHECK(q[0] != 0);
    run2 = os->eng[MOCK_VCS(2)].batches_executed;
    exec2 = os->eng[MOCK_VCS(0)].batches_executed;
    user[0] = xe->gt.hw_engines[XE_HW_ENGINE_VCS2].irq_user;
    CHECK(media_store(xe, &c, q[0], 0x000, 0, 0xd0d0) == 0 && c.d[0] == 0xd0d0);
    CHECK(os->eng[MOCK_VCS(2)].batches_executed == run2 + 1 && os->eng[MOCK_VCS(0)].batches_executed == exec2);
    CHECK(xe->gt.hw_engines[XE_HW_ENGINE_VCS2].irq_user == user[0] + 1 && xe->irq.missed == 0);

    /* queues that name both decoders, as Mesa's do: the first goes where no context of a client's is yet */
    q[1] = media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, both, 2);
    q[2] = media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, both, 2);
    q[3] = media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE, both, 2);
    CHECK(q[1] && q[2] && q[3]);
    CHECK(xe->gt.hw_engines[XE_HW_ENGINE_VCS0].user_queues == 2 && xe->gt.hw_engines[XE_HW_ENGINE_VCS2].user_queues == 1 &&
          xe->gt.hw_engines[XE_HW_ENGINE_VECS0].user_queues == 1 && xe->gt.hw_engines[XE_HW_ENGINE_VECS1].user_queues == 0);
    for (k = 1; k < 4; k++)
        CHECK(media_store(xe, &c, q[k], 0x100 * k, k, 0xe000 + k) == 0 && c.d[k] == 0xe000 + k);
    CHECK(os->eng[MOCK_VCS(0)].batches_executed == exec2 + 2 && os->eng[MOCK_VCS(2)].batches_executed == run2 + 1);
    CHECK(u_queue_destroy(xe, c.xef, q[1]) == 0 && xe->gt.hw_engines[XE_HW_ENGINE_VCS0].user_queues == 1);

    /* the render engine beside them, and the copy engine's clears, as before */
    CHECK(uclient_store(xe, &c, 0x800, 8, 0x1234) == 0 && c.d[8] == 0x1234);

    /*
     * A buffer mapped where another was, between two jobs of a decoder: the second job must store into the new one.
     * (A process's mapping is not announced to the card: the flush ahead of the job's batch is all that makes the
     * decoder see it.)
     */
    {
        const u32 other = U_SYS(xe, c.xef, SZ_4K);
        volatile u32 *o = u_map(xe, c.xef, other);
        const int stale = os->stale_tlb_uses;

        CHECK(other && o && media_store(xe, &c, q[0], 0xa00, 20, 0xaaaa) == 0 && c.d[20] == 0xaaaa);
        CHECK(u_unbind(xe, c.xef, c.vm, L6_DATA, SZ_4K) == 0 && u_bind(xe, c.xef, c.vm, other, L6_DATA, SZ_4K) == 0);
        if (o) {
            o[20] = 0;
            CHECK(media_store(xe, &c, q[0], 0xb00, 20, 0xbbbb) == 0 && o[20] == 0xbbbb && c.d[20] == 0xaaaa);
        }
        CHECK(os->stale_tlb_uses == stale && os->bsd_flushes_missing == 0);
    }

    xe_file_close(xe, c.xef);
    CHECK(xe->user_queues == 0 && xe->gt.hw_engines[XE_HW_ENGINE_VCS0].user_queues == 0 &&
          xe->gt.hw_engines[XE_HW_ENGINE_VCS2].user_queues == 0 && xe->gt.hw_engines[XE_HW_ENGINE_VECS0].user_queues == 0);
    CHECK(os->asleep_accesses == 0 && os->errors_logged == 0 && !xe->wedged);
    done6(os, xe);
}

/* Without media=1 nothing of it happens: the engines are described to the GuC and that is all, as before. */
static void test_media_off(void)
{
    static struct xe_device dev;
    struct xe_device *xe = &dev;
    struct xe_os *os = up8(xe, 0, NULL);
    unsigned int i;

    if (!os)
        return;
    CHECK(xe->serving && xe->reached == XE_STAGE_JOB_TIMER && xe->media.failed == XE_STAGE_NONE && !xe->media.engines);
    for (i = 0; i < 4; i++)
        CHECK(os->eng[media_model_engines[i]].contexts_run == 0);
    check_media_gone(os, xe);
    check_media_refused(xe);
    done6(os, xe);
}

/* --- a job that never ends on a decoder ------------------------------------------------------------------------ */

static void test_media_hang(void)
{
    static const u16 first = 0, second = 1;
    static struct xe_device dev;
    struct xe_device *xe = &dev;
    struct xe_os *os = fresh8();
    struct drm_xe_exec_queue_get_property prop = { .property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN };
    struct uclient c;
    u32 q0, q1, q0b, bans;
    u32 *cs;

    if (!up_media_on(os, xe, 0, &(struct xe_options){ .client_job_timeout_ms = 200 }))
        return;
    CHECK(uclient_open(xe, &c, T1, false));
    if (!c.xef)
        return;
    q0 = media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, &first, 1);
    q1 = media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, &second, 1);
    CHECK(q0 && q1);
    CHECK(media_store(xe, &c, q0, 0x000, 0, 0x1111) == 0 && c.d[0] == 0x1111);

    /* a batch that jumps to itself, on the first decoder: the timer takes its context away, and only that */
    cs = c.bb + 0x400 / 4;
    *cs++ = MI_BATCH_BUFFER_START | BIT(8) | XE_INSTR_NUM_DW(3);
    *cs++ = lower_32_bits(L6_BATCH + 0x400);
    *cs++ = upper_32_bits(L6_BATCH + 0x400);
    bans = xe->client_bans;
    CHECK(u_exec(xe, c.xef, q0, L6_BATCH + 0x400, 0, c.out) == 0);
    CHECK(u_wait(xe, c.xef, c.out, 3000000) == 0);         /* (a sync object is signalled by a job that failed too) */
    prop.exec_queue_id = q0;
    CHECK(UCALL(c.xef, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, prop) == 0 && prop.value == 1);
    CHECK(xe->client_bans == bans + 1 && !xe->wedged && os->gt_resets == 0);

    /* the second decoder was not touched by it, a new context on the first one runs, and so does the render engine */
    prop.exec_queue_id = q1;
    CHECK(UCALL(c.xef, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, prop) == 0 && prop.value == 0);
    CHECK(media_store(xe, &c, q1, 0x100, 1, 0x2222) == 0 && c.d[1] == 0x2222);
    q0b = media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, &first, 1);
    CHECK(q0b && media_store(xe, &c, q0b, 0x200, 2, 0x3333) == 0 && c.d[2] == 0x3333);
    CHECK(uclient_store(xe, &c, 0x300, 3, 0x4444) == 0 && c.d[3] == 0x4444);
    /* the engine the GuC had to reset is as the stages left it */
    check_media_card(os, xe);
    xe_file_close(xe, c.xef);
    CHECK(os->asleep_accesses == 0 && !xe->wedged && xe->user_queues == 0);
    done6(os, xe);
}

/* --- the controls, and a card without video engines ------------------------------------------------------------ */

/* A bring-up whose media stage `failed` must fail with `error`: the device serves, without video engines. */
static void expect_media_fail(struct xe_os *os, const struct xe_options *extra, enum xe_stage failed, int error,
                              struct xe_device *xe)
{
    struct xe_options opt = extra ? *extra : (struct xe_options){ 0 };

    if (!opt.mig_size_kb)
        opt.mig_size_kb = 64;
    opt.media = 1;
    xe_device_init(xe, os, XE_LEVEL_STATE);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    CHECK(xe->reached == XE_STAGE_JOB_TIMER && xe->failed == XE_STAGE_NONE && xe->error == 0 && xe->serving);
    CHECK(xe->media.failed == failed && xe->media.error == error);
    if (xe->media.failed != failed || xe->media.error != error)
        printf("    the media stages stopped at %s (error %d), expected %s (error %d)\n",
               xe_stage_name(xe->media.failed), -xe->media.error, xe_stage_name(failed), -error);
    CHECK(os->errors_logged > 0 && os->asleep_accesses == 0);
}

static void test_media_controls(void)
{
    static struct xe_device dev;
    struct xe_device *xe = &dev;
    struct xe_os *os;
    unsigned int stage;

    /* their interrupts left masked: the batch runs, and the wait for it is not ended by an interrupt */
    os = fresh8();
    expect_media_fail(os, &(struct xe_options){ .media_no_irq = 1 }, XE_STAGE_MEDIA_BATCH, -XE_EIO, xe);
    CHECK(!xe->wedged && os->gt_resets == 0 && os->eng[MOCK_VCS(0)].batches_executed == 1 &&
          os->irq_gated[MOCK_IRQ_VCS(0)] > 0 && xe->media.batch_irqs == 0);
    check_media_gone(os, xe);
    check_media_refused(xe);
    done6(os, xe);

    /* no default image for the classes: a new context would start from whatever the engine holds */
    os = fresh8();
    expect_media_fail(os, &(struct xe_options){ .media_no_lrc = 1 }, XE_STAGE_MEDIA_LRC, -XE_EIO, xe);
    CHECK(!xe->wedged && xe->media.lrc_classes == 0 && xe->media.lrc_jobs == 0);
    check_media_gone(os, xe);
    check_media_refused(xe);
    done6(os, xe);

    /* a card whose fuses leave no video engine */
    os = fresh8();
    mock_poke32(os, 0x9140, 0);
    expect_media_fail(os, NULL, XE_STAGE_MEDIA_ENGINES, -XE_ENODEV, xe);
    CHECK(!xe->wedged && xe->media.engines == 0);
    check_media_gone(os, xe);
    check_media_refused(xe);
    done6(os, xe);

    /* a decoder that never executes what it is given: the stage's context is taken back, the device serves */
    os = fresh8();
    os->media_hang = true;
    os->media_hang_engine = MOCK_VCS(2);
    expect_media_fail(os, &(struct xe_options){ .batch_timeout_ms = 50 }, XE_STAGE_MEDIA_BATCH, -XE_ETIMEDOUT, xe);
    CHECK(os->eng[MOCK_VCS(0)].batches_executed == 1 && os->eng[MOCK_VCS(2)].batches_executed == 0);
    if (!xe->wedged) {
        check_media_gone(os, xe);
        check_media_refused(xe);
    }
    done6(os, xe);

    /* stopped after each stage: what there is by then, and no process is offered an engine before the last */
    for (stage = XE_STAGE_MEDIA_ENGINES; stage <= XE_STAGE_MEDIA_CLIENT; stage++) {
        const struct xe_mediatest *m = &xe->media;

        os = fresh8();
        if (!up_media_on(os, xe, (enum xe_stage)stage, NULL))
            return;
        CHECK(xe->serving && m->engines_ok && m->engines == 4 && m->irq && !m->xef && m->failed == XE_STAGE_NONE);
        CHECK(m->batch_ok == (stage >= XE_STAGE_MEDIA_BATCH) && m->lrc_ok == (stage >= XE_STAGE_MEDIA_LRC) &&
              m->client_ok == (stage >= XE_STAGE_MEDIA_CLIENT) && m->offered == (stage >= XE_STAGE_MEDIA_CLIENT));
        if (stage < XE_STAGE_MEDIA_CLIENT)
            check_media_refused(xe);
        CHECK(os->asleep_accesses == 0 && os->errors_logged == 0);
        done6(os, xe);
    }
}

/* --- a sleep in which the card loses its power, and a second bring-up ------------------------------------------ */

static void test_media_sleep(void)
{
    static const u16 second = 1, zero = 0;
    static struct xe_device dev;
    struct xe_device *xe = &dev;
    struct xe_os *os = fresh8();
    struct uclient c;
    u32 q, qe, round;

    if (!up_media_on(os, xe, 0, NULL))
        return;
    CHECK(uclient_open(xe, &c, T1, false));
    if (!c.xef)
        return;
    q = media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_DECODE, &second, 1);
    qe = media_uqueue(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE, &zero, 1);
    CHECK(q && qe && media_store(xe, &c, q, 0, 0, 0xaaa1) == 0 && c.d[0] == 0xaaa1);

    for (round = 0; round < 2; round++) {
        CHECK(xe_pm_suspend(xe) == 0 && xe->pm.suspended && xe->pm.quiesce_bans == 0);
        mock_power_cycle(os);
        CHECK(mock_peek32(os, os->eng[MOCK_VCS(2)].base + 0x80) == 0 && mock_peek32(os, VCS_VECS_INTR_ENABLE.addr) == 0);
        CHECK(xe_pm_resume(xe) == 0 && !xe->pm.suspended && !xe->wedged);
        if (xe->pm.failed_at)
            printf("    the wake failed at: %s\n", xe->pm.failed_at);
        /* the engines, their interrupts and the classes' images are back; the process's contexts go on */
        check_media_card(os, xe);
        CHECK(xe->media.offered && xe->media.irq && xe_irq_armed(xe));
        CHECK(media_store(xe, &c, q, 0x100 + 0x100 * round, 1 + round, 0xbbb0 + round) == 0 &&
              c.d[1 + round] == 0xbbb0 + round);
        CHECK(media_store(xe, &c, qe, 0x400 + 0x100 * round, 4 + round, 0xccc0 + round) == 0 &&
              c.d[4 + round] == 0xccc0 + round);
        CHECK(xe->irq.missed == 0);
    }
    xe_file_close(xe, c.xef);
    CHECK(os->power_cycles == 2 && os->asleep_accesses == 0 && os->stale_tlb_uses == 0);

    /* the device taken down and brought up again on the same card: the stages pass a second time */
    xe_device_remove(xe);
    if (!up_media_on(os, xe, 0, NULL))
        return;
    CHECK(xe->media.offered && xe->media.client_jobs == 8 && xe->media.mismatches == 0);
    check_media_card(os, xe);
    done6(os, xe);
}
