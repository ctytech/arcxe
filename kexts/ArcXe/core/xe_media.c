// SPDX-License-Identifier: MIT
/*
 * The video engines: the decoders (VCS, which also encode) and the enhancers (VECS) a DG2's fuses leave. Four
 * stages after level 8's, run when the config says media=1:
 *   media-engines   every video engine is set up as the render and the copy engine were (its workaround registers,
 *                   a status page, execlist mode), with its own power well awake for it, and the two classes' user
 *                   interrupts are enabled and unmasked
 *   media-batch     every one of them runs a batch from the global GTT that stores a value into a host page, with
 *                   only the GT's wells held: the GuC wakes the engine's own. The wait for it sleeps, and the
 *                   engine's user interrupt must come for it
 *   media-lrc       the default context image of each of the two classes is recorded on its first engine, Linux's
 *                   way (a first context that runs the class's workaround batch, a second that takes the engine, the
 *                   first again), and handed to the GuC; then a context made from it runs a job on every engine of
 *                   the class
 *   media-client    a client inside the driver is told of the engines by the engine query, makes a context on each
 *                   and runs a batch through its own page tables on each; contexts that name every decoder as a
 *                   placement must be spread over them; closing the client gives everything back. From here on
 *                   processes are told of the video engines and may make contexts on them
 *
 * A stage that fails does not fail the bring-up (xe_device.c): xe_media_withdraw takes back what the stages set up
 * and the device serves without video engines.
 *
 * What Linux does for these engines is what it does for every engine, in the same functions as for the render and
 * the copy engine (xe_hw_engine.c, xe_lrc.c, xe_gt.c xe_gt_record_default_lrcs, xe_irq.c xe_irq_enable_hwe, and
 * xe_ring_ops.c __emit_job_gen12_video, which on a card without an auxiliary table is __emit_job_gen12_simple with
 * the pre-parser switched off around the first flush). What is this driver's own is that they come after everything
 * else, by a config key, and can be taken away again. The HuC firmware, which some codecs need (H.265 decode, an
 * encoder's rate control), is a fifth stage of its own, media-huc (xe_huc.c): on a DG2 only the card's GSC can
 * load it, and whether it does changes nothing of what the four stages here set up.
 */
#include <string.h>

#include "xe_core.h"
#include "xe_client_test.h"
#include "regs/xe_engine_regs.h"

#define MEDIA_TIMEOUT_MS        2000u
#define MEDIA_IRQ_SETTLE_US     (20u * 1000)    /* how long a finished job's interrupt is given to arrive */
#define MEDIA_RESULT_SLOTS      32u         /* dwords of the client's result page the last stage uses at most */

static const enum xe_engine_class media_classes[2] = { XE_ENGINE_CLASS_VIDEO_DECODE, XE_ENGINE_CLASS_VIDEO_ENHANCE };

/* The video engines the card has (up: only those that are set up), decoders first, in the order of their numbers. */
static unsigned int media_list(struct xe_device *xe, struct xe_hw_engine *list[XE_MEDIA_MAX_ENGINES], bool up)
{
    struct xe_hw_engine *hwe;
    unsigned int id, n = 0;

    for_each_hw_engine(hwe, xe, id)
        if (xe_hw_engine_is_media(hwe) && (!up || hwe->ring_enabled) && n < XE_MEDIA_MAX_ENGINES)
            list[n++] = hwe;
    return n;
}

/* The GT's wells and the engine's own: what touching a video engine's registers needs. */
static int media_fw_get(struct xe_device *xe, const struct xe_hw_engine *hwe)
{
    int ret = xe_gt_fw_get(xe);

    if (ret)
        return ret;
    ret = xe_force_wake_get(xe, hwe->domain);
    if (ret) {
        xe_err(xe, "the power well of %s did not wake (error %d)", hwe->name, -ret);
        xe_gt_fw_put(xe);
    }
    return ret;
}

static void media_fw_put(struct xe_device *xe, const struct xe_hw_engine *hwe)
{
    xe_force_wake_put(xe, hwe->domain);
    xe_gt_fw_put(xe);
}

/* One job of a context of the driver's own, its batch in the global GTT, waited for. The caller holds the wells. */
static int media_kernel_job(struct xe_device *xe, struct xe_exec_queue *q, u32 batch_ggtt, const char *what)
{
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : MEDIA_TIMEOUT_MS;
    const u32 failures_before = xe->guc.ct.fast_req_failures;
    u32 seqno = 0;
    int ret = 0;

    if (!(q->state & EXEC_QUEUE_STATE_REGISTERED))
        ret = xe_guc_submit_register(xe, q);
    if (!ret) {
        seqno = q->lrc.next_seqno++;
        xe_ring_ops_emit_job(xe, q, batch_ggtt, seqno);
        ret = xe_guc_submit_exec_queue(xe, q);
    }
    if (!ret)
        ret = xe_guc_submit_job_wait(xe, q, seqno, failures_before, timeout_ms);
    if (ret) {
        xe_err(xe, "%s on %s: job %u did not complete (error %d; started: %u, finished: %u)", what, q->hwe->name,
               seqno, -ret, xe_lrc_start_seqno(&q->lrc), xe_lrc_seqno(&q->lrc));
        xe_gt_job_log_state(xe, q, what);
    }
    return ret;
}

/* The client of the last stage, if a stage ended early: closing it gives back whatever it held. */
void xe_media_test_abort(struct xe_device *xe)
{
    struct xe_mediatest *m = &xe->media;

    if (m->xef) {
        xe_file_close(xe, m->xef);
        m->xef = NULL;
    }
}

/*
 * Takes back what the media stages set up: the client, the offer to processes, the interrupts, the two classes'
 * default images and the engines' status pages. The device is as it was after level 8. `failed` and `error` say why,
 * for the report.
 */
void xe_media_withdraw(struct xe_device *xe, enum xe_stage failed, int error)
{
    struct xe_mediatest *m = &xe->media;
    struct xe_hw_engine *list[XE_MEDIA_MAX_ENGINES];
    unsigned int i, n;

    xe_media_test_abort(xe);
    m->offered = false;
    if (m->irq) {
        m->irq = false;
        if (!xe->wedged && !xe_gt_fw_get(xe)) {
            xe_irq_disable_media(xe);
            xe_gt_fw_put(xe);
        }
    }
    for (i = 0; i < ARRAY_SIZE(media_classes); i++) {
        const enum xe_engine_class class = media_classes[i];

        if (xe->gt.default_lrc[class])
            xe_os_free(xe->os, xe->gt.default_lrc[class], xe_gt_lrc_size(class));
        xe->gt.default_lrc[class] = NULL;
    }
    n = media_list(xe, list, true);
    for (i = 0; i < n; i++)
        xe_hw_engine_fini(xe, list[i]);
    m->engines_ok = m->batch_ok = m->lrc_ok = m->client_ok = false;
    m->failed = failed;
    m->error = error;
}

/* --- stage media-engines ------------------------------------------------------------------------------------ */

int xe_gt_media_engines(struct xe_device *xe)
{
    struct xe_mediatest *m = &xe->media;
    struct xe_hw_engine *list[XE_MEDIA_MAX_ENGINES];
    unsigned int i, n;
    int ret;

    memset(m, 0, sizeof(*m));
    if (!xe->serving || !xe_irq_armed(xe))
        return -XE_ENODEV;
    n = media_list(xe, list, false);
    if (!n) {
        xe_err(xe, "this card's fuses leave no video engine (GT_VEBOX_VDBOX_DISABLE reads %#x)",
               xe->vdbox_vebox_disable);
        return -XE_ENODEV;
    }

    for (i = 0; i < n; i++) {
        struct xe_hw_engine *hwe = list[i];
        u32 checked = 0;

        xe_os_checkpoint(xe->os, hwe->class == XE_ENGINE_CLASS_VIDEO_DECODE ?
                         "media-engines: a decoder: wake its power well, set it up" :
                         "media-engines: an enhancer: wake its power well, set it up");
        ret = media_fw_get(xe, hwe);
        if (ret)
            return ret;
        ret = xe_hw_engine_init(xe, hwe);
        if (!ret) {
            m->engine_entries += hwe->reg_sr.count;
            m->engine_mismatches += xe_reg_sr_verify(xe, &hwe->reg_sr, hwe->name, &checked);
            m->engine_checked += checked;
            if (hwe->reg_whitelist.count) {
                xe_reg_sr_apply_whitelist(xe, hwe);
                m->whitelist_entries += hwe->reg_whitelist.count;
            }
            xe_hw_engine_log_state(xe, hwe, "set up");
        }
        media_fw_put(xe, hwe);
        if (ret)
            return ret;
        m->engines++;
        if (hwe->class == XE_ENGINE_CLASS_VIDEO_DECODE)
            m->decoders++;
        else
            m->enhancers++;
    }
    if (m->engine_mismatches) {
        xe_err(xe, "%u of the video engines' %u workaround register(s) do not read back as written",
               m->engine_mismatches, m->engine_checked);
        return -XE_EIO;
    }

    xe_os_checkpoint(xe->os, "media-engines: enable and unmask the two video classes' user interrupts");
    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;
    if (!xe->opt.media_no_irq) {
        m->irq = true;
        xe_irq_enable_hwe(xe);
    } else {
        xe_info(xe, "media-no-irq: the video engines' interrupts are left masked, as the config asks; stage "
                "media-batch must fail");
    }
    xe_gt_fw_put(xe);

    m->engines_ok = true;
    xe_info(xe, "%u video engine(s) set up: %u decoder(s), %u enhancer(s); %u workaround register(s) read back as "
            "written, %u whitelist entr%s; their interrupts are %s", m->engines, m->decoders, m->enhancers,
            m->engine_checked, m->whitelist_entries, m->whitelist_entries == 1 ? "y" : "ies",
            m->irq ? "unmasked" : "left masked");
    return 0;
}

/* --- stage media-batch -------------------------------------------------------------------------------------- */

int xe_gt_media_batch(struct xe_device *xe)
{
    struct xe_mediatest *m = &xe->media;
    struct xe_irq *irq = &xe->irq;
    struct xe_hw_engine *list[XE_MEDIA_MAX_ENGINES];
    unsigned int i, n;
    int ret = 0;

    if (!m->engines_ok)
        return -XE_ENODEV;
    n = media_list(xe, list, true);

    for (i = 0; i < n && !ret; i++) {
        struct xe_hw_engine *hwe = list[i];
        struct xe_exec_queue *q = NULL;
        struct xe_bo *batch = NULL, *target = NULL;
        const u32 user_before = hwe->irq_user, woken_before = irq->woken;
        const u32 missed_before = irq->missed, polled_before = irq->polled;
        u64 start;
        u32 *cs;

        xe_os_checkpoint(xe->os, hwe->class == XE_ENGINE_CLASS_VIDEO_DECODE ?
                         "media-batch: a context in the global GTT on a decoder; its batch, waited for asleep" :
                         "media-batch: a context in the global GTT on an enhancer; its batch, waited for asleep");
        ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &batch);
        if (!ret)
            ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &target);
        if (!ret)
            ret = xe_exec_queue_create(xe, hwe, NULL, EXEC_QUEUE_FLAG_KERNEL, &q);
        if (!ret) {
            m->batch_value[i] = (0xED100000u + ((u32)i << 16)) | ((u32)xe_os_time_us() & 0xffffu);
            cs = batch->vaddr;
            *cs++ = MI_STORE_DATA_IMM | MI_SDI_GGTT | MI_SDI_NUM_DW(1);
            *cs++ = target->ggtt;
            *cs++ = 0;
            *cs++ = m->batch_value[i];
            *cs++ = MI_BATCH_BUFFER_END;
            /* only the GT's wells: the engine's own is the GuC's to wake, as it will be for a client's job */
            ret = xe_gt_fw_get(xe);
        }
        if (!ret) {
            start = xe_os_time_us();
            ret = media_kernel_job(xe, q, batch->ggtt, "media-batch");
            m->batch_us[i] = (u32)(xe_os_time_us() - start);
            m->batch_result[i] = *(const volatile u32 *)target->vaddr;
            if (!ret && m->batch_result[i] != m->batch_value[i]) {
                xe_err(xe, "%s: its target page holds %#x (the batch stores %#x)", hwe->name, m->batch_result[i],
                       m->batch_value[i]);
                ret = -XE_EIO;
            }
            if (!ret) {
                const u64 settle = xe_os_time_us();
                const char *trouble = NULL;

                /*
                 * The job has finished: its interrupt has come, or is on its way (the handler runs while this
                 * waits). On a card a short job can be over before the wait for it began to sleep, so that an
                 * interrupt ended the sleep is counted and not asked for.
                 */
                while (hwe->irq_user == user_before && xe_irq_enabled(xe) &&
                       xe_os_time_us() - settle < MEDIA_IRQ_SETTLE_US)
                    xe_os_irq_wait(xe->os, 500);
                if (irq->polled != polled_before)
                    trouble = "its interrupt was pending in the card's registers, but the message never arrived";
                else if (irq->missed != missed_before)
                    trouble = "the clock found it, and no interrupt had announced it";
                else if (hwe->irq_user == user_before)
                    trouble = "no user interrupt of the engine came";
                if (trouble) {
                    xe_err(xe, "%s executed its batch, and %s%s", hwe->name, trouble,
                           m->irq ? "" : " (media-no-irq: its interrupt is masked)");
                    ret = -XE_EIO;
                } else {
                    m->batch_irqs++;
                    if (irq->woken != woken_before)
                        m->batch_woken++;
                }
            }
            xe_gt_fw_put(xe);
        }
        xe_gt_exec_queue_release(xe, q);
        xe_bo_put(xe, target);
        xe_bo_put(xe, batch);
        if (!ret)
            xe_info(xe, "%s executed its batch: %#x written to host memory %u us after submission; its user "
                    "interrupt came", hwe->name, m->batch_result[i], m->batch_us[i]);
    }
    if (ret)
        return ret;
    m->batch_ok = true;
    return 0;
}

/* --- stage media-lrc ---------------------------------------------------------------------------------------- */

int xe_gt_media_lrc(struct xe_device *xe)
{
    struct xe_mediatest *m = &xe->media;
    struct xe_hw_engine *list[XE_MEDIA_MAX_ENGINES];
    struct xe_bo *batch = NULL;
    unsigned int i, c, n;
    int ret = 0;

    if (!m->batch_ok)
        return -XE_ENODEV;
    n = media_list(xe, list, true);

    for (c = 0; c < ARRAY_SIZE(media_classes) && !ret; c++) {
        struct xe_hw_engine *first = NULL;

        for (i = 0; i < n && !first; i++)
            if (list[i]->class == media_classes[c])
                first = list[i];
        if (!first)
            continue;
        if (xe->opt.media_no_lrc) {
            xe_info(xe, "media-no-lrc: no default image is recorded for the class of %s, as the config asks; this "
                    "stage must fail", first->name);
            continue;
        }
        ret = media_fw_get(xe, first);
        if (ret)
            break;
        ret = xe_gt_record_class_lrc(xe, first);
        media_fw_put(xe, first);
        if (!ret)
            m->lrc_classes++;
    }
    if (ret)
        return ret;

    /* a context made from the class's image, on every engine of the class: the image is one engine's */
    ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &batch);
    if (ret)
        return ret;
    *(u32 *)batch->vaddr = MI_BATCH_BUFFER_END;
    for (i = 0; i < n && !ret; i++) {
        struct xe_exec_queue *q = NULL;

        xe_os_checkpoint(xe->os, "media-lrc: a context made from the class's image runs a job");
        ret = xe_exec_queue_create(xe, list[i], NULL, EXEC_QUEUE_FLAG_KERNEL, &q);
        if (!ret && !q->lrc.from_default) {
            xe_err(xe, "a new context on %s does not start from a default image: its class has none", list[i]->name);
            ret = -XE_EIO;
        }
        if (!ret)
            ret = xe_gt_fw_get(xe);
        if (!ret) {
            ret = media_kernel_job(xe, q, batch->ggtt, "media-lrc");
            xe_gt_fw_put(xe);
        }
        xe_gt_exec_queue_release(xe, q);
        if (!ret)
            m->lrc_jobs++;
    }
    xe_bo_put(xe, batch);
    if (ret)
        return ret;

    m->lrc_ok = true;
    xe_info(xe, "default context images recorded for %u video class(es) and given to the GuC; a context made from "
            "its class's image ran a job on each of the %u engine(s)", m->lrc_classes, m->lrc_jobs);
    return 0;
}

/* --- stage media-client ------------------------------------------------------------------------------------- */

static void media_check(struct xe_device *xe, u32 want, u32 got, const char *what, const char *engine)
{
    struct xe_mediatest *m = &xe->media;

    m->checks++;
    if (want != got) {
        m->mismatches++;
        xe_err(xe, "media-client: %s (%s): found %#x, expected %#x", what, engine, got, want);
    }
}

/* A queue of the client's on the placements given; *hwe is the engine it was put on. */
static int media_queue(struct xe_device *xe, struct xe_file *xef, u32 vm, const struct drm_xe_engine_class_instance *eci,
                       u16 placements, u32 *q, struct xe_hw_engine **hwe)
{
    struct drm_xe_exec_queue_create qc;
    const struct xe_exec_queue *xq;
    int ret;

    memset(&qc, 0, sizeof(qc));
    qc.width = 1;
    qc.num_placements = placements;
    qc.vm_id = vm;
    qc.instances = UPTR(eci);
    ret = CALL(xef, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc);
    *q = qc.exec_queue_id;
    xq = ret ? NULL : xe_handle_lookup(&xef->queues, qc.exec_queue_id);
    *hwe = xq ? xq->hwe : NULL;
    return ret;
}

int xe_gt_media_client(struct xe_device *xe)
{
    struct xe_mediatest *m = &xe->media;
    struct xe_hw_engine *list[XE_MEDIA_MAX_ENGINES], *on;
    union {
        struct drm_xe_query_engines engines;
        u8 bytes[sizeof(struct drm_xe_query_engines) + (XE_MEDIA_MAX_ENGINES + 4) * sizeof(struct drm_xe_engine)];
    } u;
    struct drm_xe_engine_class_instance eci[XE_MEDIA_MAX_ENGINES];
    struct drm_xe_device_query query;
    struct drm_xe_vm_bind_op ops[2];
    struct drm_xe_vm_bind bind;
    struct xe_file *xef = NULL;
    volatile u32 *batch, *data;
    u32 vm = 0, h_batch = 0, h_data = 0, sync = 0, slot = 0, seed, listed[2] = { 0, 0 }, q, spread_mask = 0;
    const u32 woken_before = xe->irq.woken;
    const u32 base_bos = xe->bos_live, base_ids = xe->guc.submission_state.queues;
    const u32 base_tables = xe->pt_pool.tables, base_allocs = xe->vram_mgr.live;
    const u64 base_avail = xe->vram_mgr.avail;
    unsigned int i, c, n, k;
    int ret;

    if (!m->lrc_ok)
        return -XE_ENODEV;
    n = media_list(xe, list, true);
    seed = ((u32)xe_os_time_us() & 0x0000ffffu) | 0xC11E0000u;

    /* the stage's own client is a client like any other: it is told of the engines and may name them from here */
    m->offered = true;

    xe_os_checkpoint(xe->os, "media-client: a client, its address space and buffers, the engine query");
    ret = xe_file_open(xe, NULL, false, &xef);
    if (ret) {
        xe_err(xe, "a client could not be opened inside the driver (error %d)", -ret);
        return ret;
    }
    m->xef = xef;
    ret = ct_vm_and_queue(xe, xef, false, &vm, NULL);
    if (!ret)
        ret = ct_gem(xe, xef, SZ_64K, true, true, &h_batch);
    if (!ret)
        ret = ct_gem(xe, xef, SZ_4K, false, false, &h_data);
    if (!ret)
        ret = ct_syncobj(xe, xef, &sync);
    if (!ret) {
        ct_bind_op(&ops[0], h_batch, CT_BATCH_ADDR, SZ_64K);
        ct_bind_op(&ops[1], h_data, CT_RESULT_ADDR, SZ_4K);
        memset(&bind, 0, sizeof(bind));
        bind.vm_id = vm;
        bind.num_binds = 2;
        bind.vector_of_binds = UPTR(ops);
        ret = CALL(xef, DRM_IOCTL_XE_VM_BIND, bind);
    }
    batch = ret ? NULL : ct_bo_cpu(xe, xef, h_batch);
    data = ret ? NULL : ct_bo_cpu(xe, xef, h_data);
    if (!ret && (!batch || !data))
        ret = -XE_ENOMEM;
    if (ret) {
        xe_err(xe, "media-client: the client could not set itself up (error %d)", -ret);
        goto fail;
    }

    /* as a process asks: first how large the answer is, then for it */
    memset(&u, 0, sizeof(u));
    memset(&query, 0, sizeof(query));
    query.query = DRM_XE_DEVICE_QUERY_ENGINES;
    ret = CALL(xef, DRM_IOCTL_XE_DEVICE_QUERY, query);
    if (!ret && (!query.size || query.size > sizeof(u)))
        ret = -XE_E2BIG;
    if (!ret) {
        query.data = UPTR(&u);
        ret = CALL(xef, DRM_IOCTL_XE_DEVICE_QUERY, query);
    }
    if (ret) {
        xe_err(xe, "media-client: the engine query failed (error %d)", -ret);
        goto fail;
    }
    for (i = 0; i < u.engines.num_engines; i++) {
        const struct drm_xe_engine_class_instance *e = &u.engines.engines[i].instance;

        if (e->engine_class == DRM_XE_ENGINE_CLASS_VIDEO_DECODE && e->engine_instance == listed[0])
            listed[0]++;
        else if (e->engine_class == DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE && e->engine_instance == listed[1])
            listed[1]++;
    }
    m->client_engines_listed = listed[0] + listed[1];
    const u32 base_engines = 2u + (xe->gt.ccs_offered ? 1u : 0u);
    if (listed[0] != m->decoders || listed[1] != m->enhancers || u.engines.num_engines != base_engines + m->engines) {
        xe_err(xe, "media-client: the engine query lists %u engine(s), %u decoder(s) and %u enhancer(s) in order "
               "among them; %u decoder(s) and %u enhancer(s) are set up", u.engines.num_engines, listed[0], listed[1],
               m->decoders, m->enhancers);
        ret = -XE_EIO;
        goto fail;
    }

    /* a context on each engine by itself, and a batch through the client's page tables on each */
    for (i = 0; i < n; i++) {
        struct ct_bb bb = { .cs = batch + 64 * slot };
        const u32 value = seed + (slot << 8);

        memset(&eci[0], 0, sizeof(eci[0]));
        eci[0].engine_class = list[i]->class == XE_ENGINE_CLASS_VIDEO_DECODE ? DRM_XE_ENGINE_CLASS_VIDEO_DECODE :
                                                                                 DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE;
        eci[0].engine_instance = list[i]->logical_instance;
        xe_os_checkpoint(xe->os, "media-client: a context on one video engine; a batch through its page tables");
        ret = media_queue(xe, xef, vm, eci, 1, &q, &on);
        if (ret || on != list[i]) {
            xe_err(xe, "media-client: a context on %s could not be made (error %d)", list[i]->name, -ret);
            ret = ret ? ret : -XE_EIO;
            goto fail;
        }
        m->client_queues++;
        data[slot] = 0;
        ct_sdi(&bb, CT_RESULT_ADDR + 4 * slot, value);
        ct_emit(&bb, MI_BATCH_BUFFER_END);
        ret = ct_run(xe, xef, q, CT_BATCH_ADDR + 4 * 64 * slot, 0, sync, "media-client", NULL);
        if (ret)
            goto fail;
        m->client_jobs++;
        media_check(xe, value, data[slot], "what the batch stored through the client's page tables", list[i]->name);
        slot++;
    }

    /* contexts that name every engine of a class, as Mesa's do: they must be spread over the engines */
    for (c = 0; c < ARRAY_SIZE(media_classes); c++) {
        u16 count = 0;

        for (i = 0; i < n; i++) {
            if (list[i]->class != media_classes[c])
                continue;
            memset(&eci[count], 0, sizeof(eci[count]));
            eci[count].engine_class = c ? DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE : DRM_XE_ENGINE_CLASS_VIDEO_DECODE;
            eci[count].engine_instance = list[i]->logical_instance;
            count++;
        }
        if (count < 2)
            continue;
        xe_os_checkpoint(xe->os, "media-client: contexts with every engine of a class as placements");
        for (k = 0; k < count && slot < MEDIA_RESULT_SLOTS; k++) {
            struct ct_bb bb = { .cs = batch + 64 * slot };
            const u32 value = seed + (slot << 8);

            ret = media_queue(xe, xef, vm, eci, count, &q, &on);
            if (ret || !on) {
                xe_err(xe, "media-client: a context with %u placements could not be made (error %d)", count, -ret);
                ret = ret ? ret : -XE_EIO;
                goto fail;
            }
            m->client_queues++;
            if (!c)
                spread_mask |= (u32)BIT(on->logical_instance);
            data[slot] = 0;
            ct_sdi(&bb, CT_RESULT_ADDR + 4 * slot, value);
            ct_emit(&bb, MI_BATCH_BUFFER_END);
            ret = ct_run(xe, xef, q, CT_BATCH_ADDR + 4 * 64 * slot, 0, sync, "media-client", NULL);
            if (ret)
                goto fail;
            m->client_jobs++;
            media_check(xe, value, data[slot], "what a batch of a context with several placements stored", on->name);
            slot++;
        }
        if (!c) {
            m->client_spread = (u32)__builtin_popcount(spread_mask);
            /* the first engine already has one context of the stage's, so the next `count` go round all of them */
            media_check(xe, count, m->client_spread, "engines that contexts naming every decoder were put on", "vcs");
        }
    }
    m->client_values = m->checks;
    m->client_wrong = m->mismatches;
    m->client_irq_sleeps = xe->irq.woken - woken_before;

    xe_os_checkpoint(xe->os, "media-client: close the client");
    xe_file_close(xe, xef);
    m->xef = NULL;
    xef = NULL;
    for (i = 0; i < n; i++)
        if (list[i]->irq_queues || list[i]->user_queues)
            m->mismatches++;
    if (xe->wedged || xe->nfiles || xe->user_queues || xe->bos_live != base_bos ||
        xe->guc.submission_state.queues != base_ids || xe->pt_pool.tables != base_tables ||
        xe->vram_mgr.live != base_allocs || xe->vram_mgr.avail != base_avail || m->mismatches) {
        xe_err(xe, "media-client: %u value(s) of %u wrong, or closing the client did not give everything back: %u "
               "clients, %u contexts, %u buffers (%u before), %u GuC IDs (%u), %u page tables (%u)%s", m->client_wrong,
               m->client_values, xe->nfiles, xe->user_queues, xe->bos_live, base_bos,
               xe->guc.submission_state.queues, base_ids, xe->pt_pool.tables, base_tables,
               xe->wedged ? "; the device is wedged" : "");
        return -XE_EIO;
    }

    m->client_ok = true;
    xe_info(xe, "a client ran %u job(s) on the video engines through the calls: %u engine(s) listed, %u context(s), "
            "%u value(s) right; contexts naming every decoder went onto %u engine(s). Processes are offered the video "
            "engines", m->client_jobs, m->client_engines_listed, m->client_queues, m->client_values, m->client_spread);
    return 0;

fail:
    xe_media_test_abort(xe);
    return ret;
}
