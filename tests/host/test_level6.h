/* SPDX-License-Identifier: MIT */
/*
 * Level 6 on the model: default context images, and clients. Included by test_core.c, whose helpers it uses.
 */
#include "arcxe_uapi.h"
#include "instructions/xe_mi_commands.h"

#define T1  ((void *)(uintptr_t)0x1001)     /* processes, as the OS layer names them */
#define T2  ((void *)(uintptr_t)0x1002)

#define L6_BASE     ((2ull << 39) | (7ull << 30))
#define L6_BATCH    (L6_BASE + 0x100000)
#define L6_DATA     (L6_BASE + 0x200000)
#define L6_SYNC     (L6_BASE + 0x300000)
#define L6_HOLE     (L6_BASE + 0x400000)

#define SEMA_WAIT   ((0x1cu << 23) | (1u << 15) | (4u << 12) | 2u)
#define SRM         ((0x24u << 23) | 2u)
#define BB_START    ((0x31u << 23) | (1u << 8) | 1u)

static int ucall_(struct xe_device *xe, struct xe_file *xef, unsigned long request, void *arg, u32 size)
{
    return xe_file_ioctl(xe, xef, ARCXE_NR(request), arg, size);
}

#define UCALL(xef_, request_, arg_) ucall_(xe, xef_, request_, &(arg_), (u32)sizeof(arg_))
#define UP(p_)                      ((u64)(uintptr_t)(p_))

/*
 * The tests of clients run twice: on a device brought up to level 6, where every wait polls, and (g_irq_mode) on
 * one brought up to level 7, where waits sleep until the card's interrupt and the model's GuC acts when time passes.
 */
static int g_irq_mode;

static struct xe_os *up_serving(struct xe_device *xe, const struct xe_options *extra, u64 bar2)
{
    struct xe_os *os = fresh3();

    os->bar_len[2] = bar2 ? bar2 : 256ull * SZ_1M;
    os->async = g_irq_mode;
    xe_device_init(xe, os, g_irq_mode ? XE_LEVEL_IRQ : XE_LEVEL_CLIENT);
    if (extra)
        xe_device_set_options(xe, extra);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, g_irq_mode ? XE_STAGE_IRQ_CLIENT : XE_STAGE_CLIENT_CLOSE))
        return NULL;
    CHECK(xe->serving && !xe->wedged && xe->nfiles == 0);
    CHECK(xe_irq_armed(xe) == (g_irq_mode != 0));
    return os;
}

/* What must hold of the card's interrupt once the driver has let go of the card. */
static void check_irq_clean(struct xe_os *os, struct xe_device *xe)
{
    CHECK(!os->irq_handler && !os->irq_os_enabled && !os->irq_master && !os->irq_msg_pending);
    CHECK(os->irq_installs == os->irq_uninstalls);
    CHECK(os->irq_msgs_nobody == 0 && os->irq_master_on_at_uninstall == 0 && os->irq_handler_waits == 0);
    CHECK(os->irq_handler_stray_writes == 0 && os->irq_unmasked_reads == 0 && os->irq_runaway == 0);
    CHECK(os->irq_list_damage == 0);
    /* nothing of the GT's is left pending in the card, and no client's context is left on an engine's list */
    CHECK(os->irq_dw[0] == 0 && os->irq_dw[1] == 0 && !os->irq_dw_locked[0] && !os->irq_dw_locked[1]);
    CHECK(!xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_queues && !xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_queues);
    CHECK(os->irq_dw_bad_clears == 0 && os->irq_ident_unacked == 0 && os->irq_selector_bad == 0);
    CHECK(!xe->irq.installed && !xe->irq.enabled && !xe->irq.guc_enabled && !xe->irq.hwe_enabled);
    if (os->irq_installs) {
        /* everything of the GT's is off and masked again */
        CHECK(mock_peek32(os, RENDER_COPY_INTR_ENABLE.addr) == 0 && mock_peek32(os, GUC_SG_INTR_ENABLE.addr) == 0);
        CHECK(mock_peek32(os, RCS0_RSVD_INTR_MASK.addr) == ~0u && mock_peek32(os, BCS_RSVD_INTR_MASK.addr) == ~0u);
        CHECK(mock_peek32(os, GUC_SG_INTR_MASK.addr) == ~0u);
    }
}

/*
 * What the OS layer does when a client's call answers "again" (ArcXe::clientCall): with interrupts its thread
 * sleeps, the core let go, until one has been handled or the time is up, and tells the core which; without, it
 * pauses.
 */
static void u_again(struct xe_device *xe)
{
    if (xe_irq_armed(xe)) {
        const u32 us = xe_file_again_us(xe, 100000);

        if (us)
            xe_irq_client_waited(xe, mock_irq_idle_wait(xe->os, us) == 0);
    } else {
        xe_os_udelay(20);
    }
}

/* The model's GuC, when it acts as time passes, gets the moment it needs to see what it was just sent. */
static void u_settle(struct xe_os *os)
{
    if (os->async)
        xe_os_udelay(1);
}

/* jobs the bring-up's own clients ran before any of a test's: level 6's four, and level 7's three */
#define BASE_CLIENT_JOBS    (g_irq_mode ? 7u : 4u)

/* What must hold after level 6 is undone, on top of check_clean. */
static void check_clean6(struct xe_os *os, struct xe_device *xe)
{
    check_clean(os, xe);
    check_irq_clean(os, xe);
    CHECK(os->user_maps_live == 0 && os->user_bad_unmaps == 0 && os->user_map_shared_vram == 0);
    CHECK(os->user_map_cached_vram == 0);
    CHECK(!xe->files && xe->nfiles == 0 && xe->user_queues == 0 && !xe->user_fw_held && !xe->serving);
    CHECK(xe->sysmem_user_bytes == 0 && !xe->stub_fence);
    CHECK(!xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] && !xe->gt.default_lrc[XE_ENGINE_CLASS_COPY]);
    CHECK(!xe->gt.lrc_was_recorded);
}

static void done6(struct xe_os *os, struct xe_device *xe)
{
    xe_device_remove(xe);
    check_clean6(os, xe);
    mock_destroy(os);
}

/* --- what a process does, in a few lines each --------------------------------------------------------------- */

static int g_uerr;      /* what the last helper's call returned */

static u32 u_vm(struct xe_device *xe, struct xe_file *xef, u32 flags)
{
    struct drm_xe_vm_create c = { .flags = flags };

    g_uerr = UCALL(xef, DRM_IOCTL_XE_VM_CREATE, c);
    return g_uerr ? 0 : c.vm_id;
}

static u32 u_gem(struct xe_device *xe, struct xe_file *xef, u64 size, u32 placement, u32 flags, u16 caching, u32 vm)
{
    struct drm_xe_gem_create c = { .size = size, .placement = placement, .flags = flags, .cpu_caching = caching,
                                   .vm_id = vm };

    g_uerr = UCALL(xef, DRM_IOCTL_XE_GEM_CREATE, c);
    return g_uerr ? 0 : c.handle;
}

#define U_VRAM(xe_, xef_, size_)    u_gem(xe_, xef_, size_, 2, DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM, 2, 0)
#define U_HIDDEN(xe_, xef_, size_)  u_gem(xe_, xef_, size_, 2, 0, 2, 0)
#define U_SYS(xe_, xef_, size_)     u_gem(xe_, xef_, size_, 1, 0, 1, 0)

static int u_close(struct xe_device *xe, struct xe_file *xef, u32 handle)
{
    struct drm_gem_close c = { .handle = handle };

    return UCALL(xef, DRM_IOCTL_GEM_CLOSE, c);
}

static void *u_map(struct xe_device *xe, struct xe_file *xef, u32 handle)
{
    struct drm_arcxe_gem_mmap m = { .handle = handle };

    g_uerr = UCALL(xef, DRM_IOCTL_ARCXE_GEM_MMAP, m);
    return g_uerr ? NULL : (void *)(uintptr_t)m.addr;
}

static int u_unmap(struct xe_device *xe, struct xe_file *xef, void *addr)
{
    struct drm_arcxe_gem_munmap m = { .addr = UP(addr) };

    return UCALL(xef, DRM_IOCTL_ARCXE_GEM_MUNMAP, m);
}

static int u_bind_op(struct xe_device *xe, struct xe_file *xef, u32 vm, const struct drm_xe_vm_bind_op *op)
{
    struct drm_xe_vm_bind b = { .vm_id = vm, .num_binds = 1, .bind = *op };

    return UCALL(xef, DRM_IOCTL_XE_VM_BIND, b);
}

static int u_bind(struct xe_device *xe, struct xe_file *xef, u32 vm, u32 obj, u64 addr, u64 range)
{
    const struct drm_xe_vm_bind_op op = { .obj = obj, .addr = addr, .range = range, .op = DRM_XE_VM_BIND_OP_MAP };

    return u_bind_op(xe, xef, vm, &op);
}

static int u_unbind(struct xe_device *xe, struct xe_file *xef, u32 vm, u64 addr, u64 range)
{
    const struct drm_xe_vm_bind_op op = { .addr = addr, .range = range, .op = DRM_XE_VM_BIND_OP_UNMAP };

    return u_bind_op(xe, xef, vm, &op);
}

static u32 u_queue_class(struct xe_device *xe, struct xe_file *xef, u32 vm, u16 class)
{
    struct drm_xe_engine_class_instance eci = { .engine_class = class };
    struct drm_xe_exec_queue_create c = { .width = 1, .num_placements = 1, .vm_id = vm, .instances = UP(&eci) };

    g_uerr = UCALL(xef, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c);
    return g_uerr ? 0 : c.exec_queue_id;
}

static u32 u_queue(struct xe_device *xe, struct xe_file *xef, u32 vm)
{
    return u_queue_class(xe, xef, vm, DRM_XE_ENGINE_CLASS_RENDER);
}

static int u_queue_destroy(struct xe_device *xe, struct xe_file *xef, u32 q)
{
    struct drm_xe_exec_queue_destroy d = { .exec_queue_id = q };

    return UCALL(xef, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, d);
}

static u32 u_sync(struct xe_device *xe, struct xe_file *xef, u32 flags)
{
    struct drm_syncobj_create c = { .flags = flags };

    g_uerr = UCALL(xef, DRM_IOCTL_SYNCOBJ_CREATE, c);
    return g_uerr ? 0 : c.handle;
}

/* One exec call: the batch at addr, optionally waiting for one sync object and signalling another. */
static int u_exec(struct xe_device *xe, struct xe_file *xef, u32 q, u64 addr, u32 in, u32 out)
{
    struct drm_xe_sync syncs[2];
    struct drm_xe_exec e = { .exec_queue_id = q, .address = addr, .num_batch_buffer = addr ? 1 : 0 };
    u32 n = 0;

    memset(syncs, 0, sizeof(syncs));
    if (in)
        syncs[n++].handle = in;
    if (out) {
        syncs[n].flags = DRM_XE_SYNC_FLAG_SIGNAL;
        syncs[n++].handle = out;
    }
    e.num_syncs = n;
    e.syncs = n ? UP(syncs) : 0;
    return UCALL(xef, DRM_IOCTL_XE_EXEC, e);
}

/* One look at a sync object: 0 when it holds a finished fence, XE_ETIME when not. */
static int u_peek(struct xe_device *xe, struct xe_file *xef, u32 handle)
{
    struct drm_syncobj_wait w = { .handles = UP(&handle), .count_handles = 1 };

    return UCALL(xef, DRM_IOCTL_SYNCOBJ_WAIT, w);
}

/* Waits like a process: the call again and again, with a pause, until it stops saying "not yet". */
static int u_wait(struct xe_device *xe, struct xe_file *xef, u32 handle, u32 timeout_us)
{
    struct drm_syncobj_wait w = { .handles = UP(&handle), .count_handles = 1 };
    int ret, spins = 0;

    w.timeout_nsec = (s64)((xe_os_time_us() + timeout_us) * 1000ull);
    while ((ret = UCALL(xef, DRM_IOCTL_SYNCOBJ_WAIT, w)) == -XE_EAGAIN && spins++ < 2000000)
        u_again(xe);
    return ret;
}

static u32 *bb_sdi(u32 *cs, u64 addr, u32 value)
{
    *cs++ = MI_STORE_DATA_IMM | MI_SDI_NUM_DW(1);
    *cs++ = lower_32_bits(addr);
    *cs++ = upper_32_bits(addr);
    *cs++ = value;
    return cs;
}

static u32 *bb_sema(u32 *cs, u64 addr, u32 value)
{
    *cs++ = SEMA_WAIT;
    *cs++ = value;
    *cs++ = lower_32_bits(addr);
    *cs++ = upper_32_bits(addr);
    return cs;
}

/* A client with what most tests need: an address space with scratch, a batch buffer, a data page, a context. */
struct uclient {
    struct xe_file *xef;
    u32 vm, q, batch, data, sync, out;
    u32 *bb;                /* the batch, as the process sees it */
    volatile u32 *d;        /* the data page */
    volatile u32 *s;        /* a page the batch and the process take turns through */
};

static bool uclient_open(struct xe_device *xe, struct uclient *c, void *task, bool admin)
{
    memset(c, 0, sizeof(*c));
    CHECK(xe_file_open(xe, task, admin, &c->xef) == 0);
    if (!c->xef)
        return false;
    c->vm = u_vm(xe, c->xef, DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE);
    c->batch = U_VRAM(xe, c->xef, SZ_64K);
    c->data = U_SYS(xe, c->xef, SZ_4K);
    c->sync = U_SYS(xe, c->xef, SZ_4K);
    c->out = u_sync(xe, c->xef, 0);
    c->bb = u_map(xe, c->xef, c->batch);
    c->d = u_map(xe, c->xef, c->data);
    c->s = u_map(xe, c->xef, c->sync);
    CHECK(c->vm && c->batch && c->data && c->sync && c->out && c->bb && c->d && c->s);
    CHECK(u_bind(xe, c->xef, c->vm, c->batch, L6_BATCH, SZ_64K) == 0);
    CHECK(u_bind(xe, c->xef, c->vm, c->data, L6_DATA, SZ_4K) == 0);
    CHECK(u_bind(xe, c->xef, c->vm, c->sync, L6_SYNC, SZ_4K) == 0);
    c->q = u_queue(xe, c->xef, c->vm);
    CHECK(c->q != 0);
    return c->vm && c->batch && c->data && c->sync && c->out && c->bb && c->d && c->s && c->q;
}

/* Writes "store value at data+slot*4" at batch offset ofs and runs it, waiting. */
static int uclient_store(struct xe_device *xe, struct uclient *c, u32 ofs, u32 slot, u32 value)
{
    u32 *cs = c->bb + ofs / 4;
    int ret;

    cs = bb_sdi(cs, L6_DATA + slot * 4, value);
    *cs++ = MI_BATCH_BUFFER_END;
    do {
        ret = u_exec(xe, c->xef, c->q, L6_BATCH + ofs, 0, c->out);
        if (ret == -XE_EAGAIN)
            u_again(xe);
    } while (ret == -XE_EAGAIN);
    return ret ? ret : u_wait(xe, c->xef, c->out, 1000000);
}

/* --- default context images --------------------------------------------------------------------------------- */

static void test_default_lrc(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct xe_exec_queue *q;
    struct xe_options opt = { .stop_after = XE_STAGE_DEFAULT_LRC };
    const u32 *image;
    u32 ctx_before[2];
    int resets;

    /* recorded, with the model's mark that the engine saved its state into them, and no "do not restore" */
    os = fresh3();
    os->bar_len[2] = 256ull * SZ_1M;
    xe_device_init(xe, os, XE_LEVEL_CLIENT);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_DEFAULT_LRC))
        return;
    CHECK(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] && xe->gt.default_lrc[XE_ENGINE_CLASS_COPY]);
    CHECK(!xe->gt.default_lrc[XE_ENGINE_CLASS_VIDEO_DECODE] && !xe->gt.default_lrc[XE_ENGINE_CLASS_COMPUTE]);
    CHECK(!xe->serving && xe->nfiles == 0 && os->errors_logged == 0 && os->gt_resets == 0);
    /* the two contexts each recording used are gone again: only the copy engine's own is registered */
    CHECK(xe->guc.submission_state.queues == 1 && mock_registered_contexts(os) == 1 && xe->bos_live == 2);
    CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
    image = xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER];
    if (image) {
        const u32 *regs = image + LRC_PPHWSP_SIZE / 4;

        CHECK((regs[1] & 0xff800000u) == MI_LOAD_REGISTER_IMM);
        CHECK(regs[MOCK_STATE_DWORD] == (MOCK_STATE_MAGIC | MOCK_RCS));
        CHECK((regs[CTX_CONTEXT_CONTROL] & 0xffff) == CTX_CTRL_INHIBIT_SYN_CTX_SWITCH);
        /* the head the hardware saved: the ring of the context it was recorded from had been run to its end */
        CHECK(regs[CTX_RING_HEAD] != 0);
    }
    image = xe->gt.default_lrc[XE_ENGINE_CLASS_COPY];
    if (image)
        CHECK(image[LRC_PPHWSP_SIZE / 4 + MOCK_STATE_DWORD] == (MOCK_STATE_MAGIC | MOCK_BCS));
    /* three jobs on each engine for the recording (on top of what levels 3 to 5 ran) */
    ctx_before[0] = (u32)os->eng[MOCK_RCS].contexts_run;
    ctx_before[1] = (u32)os->eng[MOCK_BCS].contexts_run;
    /* each engine restored the first context of its recording from what it had saved */
    CHECK(os->ctx_saves > 0 && os->ctx_restores >= 2 && os->ctx_restores_inhibited >= 4);

    /* what the GuC is given: each class's image at its place in the ADS, the engine state's size beside it */
    {
        const struct xe_guc_ads_layout *l = &xe->guc.ads_layout;
        const u8 *ads = xe->guc.ads.cpu;
        const u32 rcs_size = (u32)xe_gt_lrc_size(XE_ENGINE_CLASS_RENDER), xcs_size = 2 * SZ_4K;
        /* render, video decode, video enhance, copy: the A750 model has all four */
        const u32 bcs_at = l->golden_lrc_offset + rcs_size + 2 * xcs_size;

        CHECK(!memcmp(ads + l->golden_lrc_offset, xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER], rcs_size));
        CHECK(!memcmp(ads + bcs_at, xe->gt.default_lrc[XE_ENGINE_CLASS_COPY], xcs_size));
        CHECK(l->golden_lrc_size >= rcs_size + 3 * xcs_size);
    }
    CHECK(xe->gt.user_info_ready && xe->gt.eu_mask_per_dss == 0xffff && xe->gt.l3_bank_mask == 0xff &&
          xe->gt.reference_clock == 19200000);

    /* a new context starts from the image: it says "restore", has its own ring registers and a clean status page */
    CHECK(xe_exec_queue_create(xe, &xe->gt.hw_engines[XE_HW_ENGINE_RCS0], NULL, EXEC_QUEUE_FLAG_KERNEL, &q) == 0);
    if (q) {
        const u32 *pphwsp = xe_lrc_image(&q->lrc);
        u32 i, nonzero = 0;

        CHECK(q->lrc.from_default && q->lrc_regs_emitted);
        CHECK(!(xe_lrc_read_ctx_reg(&q->lrc, CTX_CONTEXT_CONTROL) & CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT));
        CHECK(xe_lrc_read_ctx_reg(&q->lrc, CTX_RING_HEAD) == 0 && xe_lrc_read_ctx_reg(&q->lrc, CTX_RING_TAIL) == 0);
        CHECK(xe_lrc_read_ctx_reg(&q->lrc, CTX_RING_START) == xe_lrc_ring_ggtt_addr(&q->lrc));
        CHECK(pphwsp[LRC_PPHWSP_SIZE / 4 + MOCK_STATE_DWORD] == (MOCK_STATE_MAGIC | MOCK_RCS));
        for (i = 0; i < LRC_PPHWSP_SIZE / 4; i++)
            if (pphwsp[i] && i != LRC_SEQNO_PPHWSP_OFFSET / 4 && i != LRC_START_SEQNO_PPHWSP_OFFSET / 4)
                nonzero++;
        CHECK(nonzero == 0);
        xe_gt_exec_queue_release(xe, q);
    }
    /* with the control switch, from the empty image as before */
    xe->opt.client_empty_lrc = 1;
    CHECK(xe_exec_queue_create(xe, &xe->gt.hw_engines[XE_HW_ENGINE_BCS0], NULL, EXEC_QUEUE_FLAG_KERNEL, &q) == 0);
    if (q) {
        CHECK(!q->lrc.from_default && !q->lrc_regs_emitted);
        CHECK(xe_lrc_read_ctx_reg(&q->lrc, CTX_CONTEXT_CONTROL) & CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT);
        xe_gt_exec_queue_release(xe, q);
    }
    xe->opt.client_empty_lrc = 0;
    /* recording again changes nothing */
    CHECK(xe_gt_record_default_lrcs(xe) == 0);
    CHECK((u32)os->eng[MOCK_RCS].contexts_run == ctx_before[0] && (u32)os->eng[MOCK_BCS].contexts_run == ctx_before[1]);
    done6(os, xe);

    /* a card that keeps an idle context loaded: the driver has a second context take the engine once more */
    os = fresh3();
    os->bar_len[2] = 256ull * SZ_1M;
    os->ctx_saved_only_on_switch = true;
    xe_device_init(xe, os, XE_LEVEL_CLIENT);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_CLIENT_CLOSE))
        return;
    CHECK(xe->serving && xe->clienttest.close_ok && !xe->clienttest.regs_leaked && os->errors_logged == 0);
    CHECK(os->ctx_lite_restores > 0);
    done6(os, xe);

    /* a card whose saved image still says "do not restore": new contexts are told to restore all the same */
    os = fresh3();
    os->bar_len[2] = 256ull * SZ_1M;
    os->ctx_save_keeps_inhibit = true;
    xe_device_init(xe, os, XE_LEVEL_CLIENT);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_CLIENT_CLOSE))
        return;
    CHECK(xe->serving && xe->clienttest.regs_checked && !xe->clienttest.regs_leaked && os->errors_logged == 0);
    CHECK(((const u32 *)xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER])[LRC_PPHWSP_SIZE / 4 + CTX_CONTEXT_CONTROL] &
          CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT);
    done6(os, xe);

    /* what a recording runs on each engine: three jobs, or four where an idle context stays loaded */
    {
        int variant;

        for (variant = 0; variant < 2; variant++) {
            int rcs, bcs;

            os = up_to_stage(xe, XE_STAGE_MIG_FRESH, &(struct xe_options){ .mig_size_kb = 64 });
            if (!os)
                return;
            os->ctx_saved_only_on_switch = variant;
            rcs = os->eng[MOCK_RCS].contexts_run;
            bcs = os->eng[MOCK_BCS].contexts_run;
            CHECK(xe_gt_record_default_lrcs(xe) == 0);
            CHECK(os->eng[MOCK_RCS].contexts_run == rcs + 3 + variant);
            CHECK(os->eng[MOCK_BCS].contexts_run == bcs + 3 + variant);
            CHECK(os->errors_logged == 0 && xe->guc.submission_state.queues == 1);
            done6(os, xe);
        }
    }

    /* an image that is not one: nothing is built on it */
    os = up_to_stage(xe, XE_STAGE_MIG_FRESH, &(struct xe_options){ .mig_size_kb = 64 });
    if (!os)
        return;
    os->ctx_save_garbles = true;
    CHECK(xe_gt_record_default_lrcs(xe) == -XE_EIO);
    os->ctx_save_garbles = false;
    CHECK(os->errors_logged > 0 && !xe->serving);
    CHECK(!xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] && !xe->gt.default_lrc[XE_ENGINE_CLASS_COPY]);
    CHECK(xe->guc.submission_state.queues == 1 && xe->bos_live == 2);
    done6(os, xe);

    /* an engine that stops answering while the images are recorded */
    os = up_to_stage(xe, XE_STAGE_MIG_FRESH, NULL);
    if (!os)
        return;
    resets = os->gt_resets;
    os->engine_hang = true;
    CHECK(xe_gt_record_default_lrcs(xe) == -XE_ETIMEDOUT);
    CHECK(!xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] && os->errors_logged > 0);
    CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0 && os->gt_resets >= resets);
    CHECK(xe_file_open(xe, NULL, true, &(struct xe_file *){ NULL }) == -XE_ENODEV);
    done6(os, xe);

    /* running out of memory at any point of the recording leaves nothing behind */
    {
        int n, failed = 0;

        for (n = 0; n < 40; n++) {
            int ret;

            os = up_to_stage(xe, XE_STAGE_MIG_FRESH, NULL);
            if (!os)
                return;
            os->dma_fail_after = os->dma_allocs + n;
            ret = xe_gt_record_default_lrcs(xe);
            os->dma_fail_after = -1;
            if (ret) {
                failed++;
                CHECK(ret == -XE_ENOMEM);
                CHECK(!xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] && !xe->gt.default_lrc[XE_ENGINE_CLASS_COPY]);
            }
            CHECK(xe->guc.submission_state.queues == 1 && xe->bos_live == 2 && os->gt_resets == 0);
            done6(os, xe);
            if (!ret)
                break;
        }
        CHECK(failed >= 5 && n < 40);
    }
}

/* --- a full level 6 run ------------------------------------------------------------------------------------- */

static void check_client_run(struct xe_os *os, struct xe_device *xe, bool small_bar)
{
    const struct xe_clienttest *t = &xe->clienttest;

    CHECK(t->open_ok && t->exec_ok && t->isolation_ok && t->close_ok);
    CHECK(t->regs_checked && !t->regs_leaked && t->mem_isolated && t->handles_isolated);
    CHECK(t->target_beyond_bar == small_bar);
    CHECK(t->checks == 8 && t->mismatches == 0 && t->jobs == 4 && !t->a && !t->b);
    CHECK(t->got[0] == t->expect[0] && t->got[3] == 0 && t->got[7] == t->expect[7] && t->expect[7] != 0);
    CHECK(xe->serving && !xe->wedged && xe->nfiles == 0 && xe->user_queues == 0 && !xe->user_fw_held);
    CHECK(xe->client_jobs == 4 && xe->client_bans == 0);
    CHECK(xe->migtest.fresh_ok && xe->memtest.rebind_ok && xe->selftest.passed);       /* levels 3 to 5 ran first */
    /* what is left is what level 5 left: the copy engine's context and its two buffers */
    CHECK(xe_migrate_ready(xe) && xe->guc.submission_state.queues == 1 && mock_registered_contexts(os) == 1);
    CHECK(xe->bos_live == 2 && xe->pt_pool.tables == 1 && xe->vram_mgr.live == 3 && xe->sysmem_user_bytes == 0);
    CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
    /* the model: two register loads and four register stores in batches, B's read of nothing, no trouble */
    CHECK(os->lri_gpr == 2 && os->srm_stores == 4 && os->srm_dropped == 0);
    CHECK(os->preemptions == 0 && os->engine_resets == 0 && os->hangs == 0 && os->gt_resets == 0);
    CHECK(os->exec_fail_reason == NULL && os->ct_refusals == 0 && os->errors_logged == 0 && os->stale_tlb_uses == 0);
    CHECK(os->user_maps_live == 0 && os->vram_fb_maps == 0 && os->fb_gpu_writes == 0);
}

static void test_level6_clients(void)
{
    static const struct { u64 bar2; struct xe_options opt; bool loads_regs; } variants[] = {
        { 256ull * SZ_1M, { 0 }, false },                       /* the test PC */
        { 0, { 0 }, false },                                    /* BAR 2 covers all of video memory */
        { 256ull * SZ_1M, { .client_no_fw = 1 }, false },
        { 256ull * SZ_1M, { .simple_ring = 1, .mig_size_kb = 128 }, false },
        { 256ull * SZ_1M, { .mem_no_scratch = 1, .mig_size_kb = 64 }, false },
        { 256ull * SZ_1M, { .mig_no_ccs = 1, .mig_size_kb = 64 }, false },
        { 256ull * SZ_1M, { .mig_size_kb = 64 }, true },        /* a card on which "do not restore" loads registers */
        /* the control on such a card: nothing leaks even from the empty image */
        { 256ull * SZ_1M, { .client_empty_lrc = 1, .mig_size_kb = 64 }, true },
    };
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    unsigned int v, stage;

    for (v = 0; v < ARRAY_SIZE(variants); v++) {
        struct ArcXeInfo info;

        os = fresh3();
        os->bar_len[2] = variants[v].bar2 ? variants[v].bar2 : os->bar_len[2];
        os->inhibit_loads_registers = variants[v].loads_regs;
        xe_device_init(xe, os, XE_LEVEL_CLIENT);
        xe_device_set_options(xe, &variants[v].opt);
        CHECK(xe_device_probe(xe) == 0);
        if (!brought_up(os, xe, XE_STAGE_CLIENT_CLOSE))
            return;
        check_client_run(os, xe, variants[v].bar2 != 0);
        /* nothing is kept awake for clients that are gone, and with client-no-fw nothing ever was */
        CHECK((mock_peek32(os, FORCEWAKE_ACK_GT.addr) & 1) == 0);

        arcxe_core_info(xe, &info);
        CHECK(info.serving && !info.wedged && info.clients == 0 && info.ctOpenOk && info.ctExecOk &&
              info.ctIsolationOk && info.ctCloseOk && info.ctChecks == 8 && info.ctMismatches == 0);
        CHECK(info.defaultLrcRenderBytes == 14 * SZ_4K && info.defaultLrcCopyBytes == 2 * SZ_4K);
        CHECK(info.referenceClockHz == 19200000 && info.euMaskPerDss == 0xffff && info.l3BankMask == 0xff);
        CHECK(info.clientSysmemLimit == 1024ull * SZ_1M && info.clientJobs == 4 && info.ctRegsChecked);
        CHECK(arcxe_core_serving(xe) && arcxe_core_client_count(xe) == 0);

        /* a second bring-up on the same card finds it as a first one would */
        xe_device_remove(xe);
        check_clean6(os, xe);
        xe_device_init(xe, os, XE_LEVEL_CLIENT);
        xe_device_set_options(xe, &variants[v].opt);
        CHECK(xe_device_probe(xe) == 0);
        CHECK(xe->reached == XE_STAGE_CLIENT_CLOSE && xe->serving && xe->clienttest.close_ok);
        done6(os, xe);
    }

    /* the control: from the empty image, client B's context finds the register client A loaded */
    {
        const struct xe_options opt = { .client_empty_lrc = 1 };

        os = fresh3();
        os->bar_len[2] = 256ull * SZ_1M;
        xe_device_init(xe, os, XE_LEVEL_CLIENT);
        xe_device_set_options(xe, &opt);
        CHECK(xe_device_probe(xe) == -XE_EIO);
        CHECK(xe->failed == XE_STAGE_CLIENT_ISOLATION && xe->clienttest.regs_checked && xe->clienttest.regs_leaked);
        CHECK(xe->clienttest.mem_isolated && xe->clienttest.got[4] == xe->clienttest.expect[0] + 2);
        CHECK(!xe->serving && xe->nfiles == 0 && os->errors_logged > 0 && os->gt_resets == 0);
        CHECK(xe->bos_live == 2 && xe->guc.submission_state.queues == 1 && xe->user_queues == 0);
        CHECK(xe_file_open(xe, T1, false, &(struct xe_file *){ NULL }) == -XE_ENODEV);
        done6(os, xe);
    }

    /* stopping after each stage of the level leaves no client open, and serves only after the last */
    for (stage = XE_STAGE_DEFAULT_LRC; stage <= XE_STAGE_CLIENT_CLOSE; stage++) {
        const struct xe_options opt = { .stop_after = stage, .mig_size_kb = 64 };

        os = fresh3();
        os->bar_len[2] = 256ull * SZ_1M;
        xe_device_init(xe, os, XE_LEVEL_CLIENT);
        xe_device_set_options(xe, &opt);
        CHECK(xe_device_probe(xe) == 0);
        if (!brought_up(os, xe, (enum xe_stage)stage))
            return;
        CHECK(xe->nfiles == 0 && !xe->clienttest.a && !xe->clienttest.b && xe->user_queues == 0);
        CHECK(xe->serving == (stage == XE_STAGE_CLIENT_CLOSE) && os->errors_logged == 0);
        CHECK(xe->bos_live == 2 && xe->guc.submission_state.queues == 1 && !xe->user_fw_held);
        CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
        done6(os, xe);
    }

    /* levels below 6 neither record images nor serve */
    os = up_to_stage(xe, XE_STAGE_MIG_FRESH, NULL);
    if (!os)
        return;
    CHECK(!xe->serving && !xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] && !arcxe_core_serving(xe));
    CHECK(xe_file_open(xe, T1, false, &(struct xe_file *){ NULL }) == -XE_ENODEV);
    done6(os, xe);
}

/* Each stage of the client test, made to fail by the card. */
static void test_level6_failures(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct xe_options opt = { .mig_size_kb = 64 };
    int base;

    /* the render engine stops while client A's first job is on it: the job times out and the level stops there */
    opt.stop_after = XE_STAGE_CLIENT_OPEN;
    opt.batch_timeout_ms = 30;
    opt.client_job_timeout_ms = 10;
    os = fresh3();
    os->bar_len[2] = 256ull * SZ_1M;
    xe_device_init(xe, os, XE_LEVEL_CLIENT);
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0);
    if (!brought_up(os, xe, XE_STAGE_CLIENT_OPEN))
        return;
    /* (stopping after client-open closed the clients: the stages are run by hand from here) */
    CHECK(xe->nfiles == 0);
    xe->opt.stop_after = 0;
    CHECK(xe_gt_client_open(xe) == 0 && xe->nfiles == 2);
    os->rcs_hang = true;
    CHECK(xe_gt_client_exec(xe) == -XE_ECANCELED);
    CHECK(xe->nfiles == 0 && xe->user_queues == 0 && !xe->serving && os->errors_logged > 0);
    CHECK(xe->client_bans == 1 && xe->bos_live == 2);
    CHECK(xe_gt_client_isolation(xe) == -XE_ENODEV && xe_gt_client_close(xe) == -XE_ENODEV);
    done6(os, xe);

    /* video memory windows cannot be had for the clients' buffers */
    os = up_to_stage(xe, XE_STAGE_MIG_FRESH, &(struct xe_options){ .mig_size_kb = 64 });
    if (!os)
        return;
    CHECK(xe_gt_record_default_lrcs(xe) == 0 && xe_gt_client_open(xe) == 0);
    os->vram_map_fail = true;
    CHECK(xe_gt_client_exec(xe) != 0);
    os->vram_map_fail = false;
    CHECK(xe->nfiles == 0 && xe->bos_live == 2 && xe->user_queues == 0 && !xe->serving);
    /* and with the fault gone the whole level passes from its second stage on */
    CHECK(xe_gt_client_open(xe) == 0 && xe_gt_client_exec(xe) == 0 && xe_gt_client_isolation(xe) == 0 &&
          xe_gt_client_close(xe) == 0);
    CHECK(xe->serving);
    done6(os, xe);

    /* the copy engine cannot clear: no buffer for a client, so no client */
    os = up_to_stage(xe, XE_STAGE_MIG_FRESH, &(struct xe_options){ .mig_size_kb = 64 });
    if (!os)
        return;
    CHECK(xe_gt_record_default_lrcs(xe) == 0 && xe_gt_client_open(xe) == 0);
    os->bcs_hang = true;
    xe->opt.batch_timeout_ms = 30;
    CHECK(xe_gt_client_exec(xe) != 0);
    CHECK(xe->nfiles == 0 && !xe->serving && os->errors_logged > 0);
    done6(os, xe);

    /* closing must give everything back: a buffer the driver itself still holds is found */
    os = up_to_stage(xe, XE_STAGE_MIG_FRESH, &(struct xe_options){ .mig_size_kb = 64 });
    if (!os)
        return;
    CHECK(xe_gt_record_default_lrcs(xe) == 0 && xe_gt_client_open(xe) == 0 && xe_gt_client_exec(xe) == 0 &&
          xe_gt_client_isolation(xe) == 0);
    if (!xe->clienttest.a) {
        /* the client test did not get as far as this part of the test needs: it has failed above */
        done6(os, xe);
        return;
    }
    {
        struct xe_bo *held = xe_handle_lookup(&xe->clienttest.a->bos, xe->clienttest.a_target);

        xe_bo_get(held);
        base = os->errors_logged;
        CHECK(xe_gt_client_close(xe) == -XE_EIO);
        CHECK(!xe->serving && os->errors_logged > base);
        xe_bo_put(xe, held);
    }
    done6(os, xe);

    /* the GuC refuses a client's context: the device is wedged, and says so */
    os = up_to_stage(xe, XE_STAGE_MIG_FRESH, &(struct xe_options){ .mig_size_kb = 64 });
    if (!os)
        return;
    CHECK(xe_gt_record_default_lrcs(xe) == 0 && xe_gt_client_open(xe) == 0);
    os->guc_refuse_register = true;
    xe->opt.batch_timeout_ms = 30;
    CHECK(xe_gt_client_exec(xe) != 0);
    CHECK(xe->wedged && !xe->serving && xe->nfiles == 0 && os->gt_resets == 1);
    CHECK(xe_file_open(xe, NULL, true, &(struct xe_file *){ NULL }) == -XE_ENODEV);
    done6(os, xe);
}

/* --- the calls, one by one ---------------------------------------------------------------------------------- */

static void test_client_calls(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct xe_file *f = NULL, *g = NULL, *adm = NULL;
    u32 vm, vm2, h, h2, hv, hs, hp, q, s1, s2, i;
    u64 avail;
    void *p, *p2;
    int ret;

    os = up_serving(xe, &(struct xe_options){ .client_sysmem_mb = 8 }, 0);
    if (!os)
        return;
    CHECK(xe_file_open(xe, T1, false, &f) == 0 && xe_file_open(xe, T2, false, &g) == 0);
    CHECK(xe_file_open(xe, T1, true, &adm) == 0 && xe->nfiles == 3);
    if (!f || !g || !adm)
        return;

    /* the entry point itself */
    {
        struct drm_arcxe_info info;
        u8 junk[64] = { 0 };

        CHECK(xe_file_ioctl(xe, f, 0x7f, junk, sizeof(junk)) == -XE_ENOTTY);
        CHECK(xe_file_ioctl(xe, f, ARCXE_NR(DRM_IOCTL_ARCXE_INFO), &info, sizeof(info) - 4) == -XE_EINVAL);
        CHECK(xe_file_ioctl(xe, f, ARCXE_NR(DRM_IOCTL_ARCXE_INFO), NULL, sizeof(info)) == -XE_EINVAL);
        CHECK(UCALL(f, DRM_IOCTL_ARCXE_INFO, info) == 0);
        CHECK(info.uapi_version == ARCXE_UAPI_VERSION && info.level == xe->level && info.clients == 3 &&
              info.flags == (g_irq_mode ? DRM_ARCXE_INFO_FLAG_IRQ : 0u) && info.time_ns > 0);
        CHECK(UCALL(adm, DRM_IOCTL_ARCXE_INFO, info) == 0 &&
              info.flags == (DRM_ARCXE_INFO_FLAG_ADMIN | (g_irq_mode ? DRM_ARCXE_INFO_FLAG_IRQ : 0u)));
        CHECK(f->calls == 4 && f->refused == 3);
        CHECK(xe_file_ioctl_size(ARCXE_NR(DRM_IOCTL_XE_EXEC)) == sizeof(struct drm_xe_exec) &&
              xe_file_ioctl_size(0x7f) == 0);
        CHECK(arcxe_core_client_call_size(ARCXE_NR(DRM_IOCTL_XE_VM_BIND)) == sizeof(struct drm_xe_vm_bind));
        /* the numbers are Linux's */
        CHECK(ARCXE_NR(DRM_IOCTL_XE_DEVICE_QUERY) == 0x40 && ARCXE_NR(DRM_IOCTL_XE_EXEC) == 0x49 &&
              ARCXE_NR(DRM_IOCTL_GEM_CLOSE) == 0x09 && ARCXE_NR(DRM_IOCTL_SYNCOBJ_WAIT) == 0xc3);
        {
            struct drm_xe_wait_user_fence w = { 0 };
            struct drm_xe_observation_param o = { 0 };

            CHECK(UCALL(f, DRM_IOCTL_XE_WAIT_USER_FENCE, w) == -XE_EOPNOTSUPP);
            CHECK(UCALL(f, DRM_IOCTL_XE_OBSERVATION, o) == -XE_EOPNOTSUPP);
        }
    }

    /* device queries: size first, then data; a wrong size, a bad address and an unknown query are refused */
    {
        struct drm_xe_device_query dq = { .query = DRM_XE_DEVICE_QUERY_MEM_REGIONS };
        union { struct drm_xe_query_mem_regions r; struct drm_xe_query_config c; u8 b[1024]; } u;

        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && dq.size == 8 + 2 * sizeof(struct drm_xe_mem_region));
        dq.data = UP(&u);
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && u.r.num_mem_regions == 2);
        CHECK(u.r.mem_regions[0].total_size == 8ull * SZ_1M && u.r.mem_regions[1].total_size == xe->vram_mgr.size);
        /* how much is in use is not for every client to know */
        CHECK(u.r.mem_regions[1].used == 0 && u.r.mem_regions[1].cpu_visible_used == 0);
        CHECK(UCALL(adm, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && u.r.mem_regions[1].used > 0);
        dq.size--;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
        dq.size++;
        os->user_bad_addr = dq.data;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EFAULT);
        os->user_bad_addr = 0;
        dq.data = 0;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EFAULT);
        dq.data = UP(&u);
        dq.reserved[1] = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
        dq.reserved[1] = 0;
        dq.extensions = 8;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
        dq.extensions = 0;
        for (i = DRM_XE_DEVICE_QUERY_OA_UNITS; i < 12; i++) {
            dq.query = i;
            dq.size = 0;
            CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
        }
        memset(&dq, 0, sizeof(dq));
        dq.query = DRM_XE_DEVICE_QUERY_CONFIG;
        dq.size = sizeof(u.c) + 5 * 8;
        dq.data = UP(&u);
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 &&
              u.c.info[DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY] == 1);
        CHECK(UCALL(adm, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 &&
              u.c.info[DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY] == 2);
        /* the hwconfig table, whole */
        memset(&dq, 0, sizeof(dq));
        dq.query = DRM_XE_DEVICE_QUERY_HWCONFIG;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && dq.size == sizeof(a750_hwconfig));
        dq.data = UP(&u);
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && !memcmp(u.b, a750_hwconfig, sizeof(a750_hwconfig)));
        /* the topology: four masks, each with its size in front */
        memset(&dq, 0, sizeof(dq));
        memset(&u, 0xee, sizeof(u));
        dq.query = DRM_XE_DEVICE_QUERY_GT_TOPOLOGY;
        dq.size = 80;
        dq.data = UP(&u);
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0);
        {
            const u8 *b = u.b;
            static const u16 types[4] = { DRM_XE_TOPO_DSS_GEOMETRY, DRM_XE_TOPO_DSS_COMPUTE, DRM_XE_TOPO_L3_BANK,
                                          DRM_XE_TOPO_EU_PER_DSS };
            static const u32 bytes[4] = { 16, 16, 8, 8 };
            static const u64 first[4] = { 0xfffffff0, 0xfffffff0, 0xff, 0xffff };

            for (i = 0; i < 4; i++) {
                struct drm_xe_query_topology_mask m;
                u64 v = 0;

                memcpy(&m, b, sizeof(m));
                memcpy(&v, b + sizeof(m), 8);
                CHECK(m.gt_id == 0 && m.type == types[i] && m.num_bytes == bytes[i] && v == first[i]);
                b += sizeof(m) + m.num_bytes;
            }
            CHECK(b == u.b + 80 && u.b[80] == 0xee);
        }
        /* the firmware versions: the GuC's interface version; no HuC is loaded */
        {
            struct drm_xe_query_uc_fw_version fw = { .uc_type = XE_QUERY_UC_TYPE_GUC_SUBMISSION };

            memset(&dq, 0, sizeof(dq));
            dq.query = DRM_XE_DEVICE_QUERY_UC_FW_VERSION;
            dq.size = sizeof(fw);
            dq.data = UP(&fw);
            CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && fw.major_ver == xe->guc.fw.compat.major &&
                  fw.major_ver != 0);
            fw.uc_type = XE_QUERY_UC_TYPE_HUC;
            CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_ENODEV);
            fw.uc_type = 2;
            CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
            fw.uc_type = 0;
            fw.pad2 = 1;
            CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
        }
    }

    /* address spaces */
    CHECK(u_vm(xe, f, DRM_XE_VM_CREATE_FLAG_FAULT_MODE) == 0 && g_uerr == -XE_EINVAL);
    CHECK(u_vm(xe, f, DRM_XE_VM_CREATE_FLAG_LR_MODE | DRM_XE_VM_CREATE_FLAG_FAULT_MODE) == 0 && g_uerr == -XE_EINVAL);
    CHECK(u_vm(xe, f, DRM_XE_VM_CREATE_FLAG_LR_MODE) == 0 && g_uerr == -XE_EOPNOTSUPP);
    CHECK(u_vm(xe, f, 8) == 0 && g_uerr == -XE_EINVAL);
    {
        struct drm_xe_vm_create c = { .extensions = 1 };
        struct drm_xe_vm_destroy d = { .vm_id = 9 };

        CHECK(UCALL(f, DRM_IOCTL_XE_VM_CREATE, c) == -XE_EINVAL);
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_DESTROY, d) == -XE_ENOENT);
        d.vm_id = 1;
        d.pad = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_DESTROY, d) == -XE_EINVAL);
    }
    vm = u_vm(xe, f, DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE);
    vm2 = u_vm(xe, f, 0);
    CHECK(vm == 1 && vm2 == 2 && u_vm(xe, g, 0) == 1);     /* numbers are a client's own */

    /* buffers: what the call refuses */
    avail = xe->vram_mgr.avail;
    CHECK(!u_gem(xe, f, 0, 2, 0, 2, 0) && g_uerr == -XE_EINVAL);
    CHECK(!u_gem(xe, f, 0x1800, 2, 0, 2, 0) && g_uerr == -XE_EINVAL);
    CHECK(!u_gem(xe, f, SZ_64K, 0, 0, 2, 0) && g_uerr == -XE_EINVAL);
    CHECK(!u_gem(xe, f, SZ_64K, 4, 0, 2, 0) && g_uerr == -XE_EINVAL);
    CHECK(!u_gem(xe, f, SZ_64K, 2, 8, 2, 0) && g_uerr == -XE_EINVAL);
    CHECK(!u_gem(xe, f, SZ_64K, 2, 0, 0, 0) && g_uerr == -XE_EINVAL);
    CHECK(!u_gem(xe, f, SZ_64K, 2, 0, 3, 0) && g_uerr == -XE_EINVAL);
    CHECK(!u_gem(xe, f, SZ_64K, 2, 0, 1, 0) && g_uerr == -XE_EINVAL);      /* video memory is never mapped cached */
    CHECK(!u_gem(xe, f, SZ_64K, 3, 0, 1, 0) && g_uerr == -XE_EINVAL);
    CHECK(!u_gem(xe, f, SZ_4K, 1, DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM, 1, 0) && g_uerr == -XE_EINVAL);
    CHECK(!u_gem(xe, f, SZ_4K, 1, DRM_XE_GEM_CREATE_FLAG_SCANOUT, 1, 0) && g_uerr == -XE_EINVAL);
    CHECK(!u_gem(xe, f, SZ_4K, 1, 0, 1, 77) && g_uerr == -XE_ENOENT);
    CHECK(!u_gem(xe, f, 512ull * SZ_1M, 1, 0, 1, 0) && g_uerr == -XE_E2BIG);
    {
        struct drm_xe_gem_create c = { .size = SZ_4K, .placement = 1, .cpu_caching = 1, .handle = 5 };

        CHECK(UCALL(f, DRM_IOCTL_XE_GEM_CREATE, c) == -XE_EINVAL);
        c.handle = 0;
        c.pad[1] = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_GEM_CREATE, c) == -XE_EINVAL);
        c.pad[1] = 0;
        c.reserved[0] = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_GEM_CREATE, c) == -XE_EINVAL);
    }
    CHECK(xe->vram_mgr.avail == avail && xe->bos_live == 2 && f->bos.used == 0);

    /* a buffer in video memory is cleared before the handle exists, whatever was there */
    {
        u64 where;
        struct xe_bo *bo;

        CHECK(xe_ttm_vram_mgr_alloc(xe, SZ_64K, SZ_64K, XE_VRAM_ALLOC_VISIBLE, &where) == 0);
        vram_set(os, where, SZ_64K, 0x5a);
        ccs_set(os, where, SZ_64K, 0x77);
        xe_ttm_vram_mgr_free(xe, where, SZ_64K);
        hv = U_VRAM(xe, f, 0xf000);         /* 60 KiB: video memory comes in whole 64 KiB */
        bo = xe_handle_lookup(&f->bos, hv);
        CHECK(hv == 1 && bo && bo->vram_offset == where && bo->size == SZ_64K);
        CHECK(vram_is(os, where, SZ_64K, 0) && ccs_is(os, where, SZ_64K, 0));
    }
    hs = U_SYS(xe, f, SZ_16K);
    hp = u_gem(xe, f, SZ_64K, 2, DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM, 2, vm);   /* private to vm */
    CHECK(hs == 2 && hp == 3 && xe->sysmem_user_bytes == SZ_16K && xe->bos_live == 5);
    /* a handle is the lowest free number */
    CHECK(u_close(xe, f, hs) == 0 && u_close(xe, f, hs) == -XE_EINVAL && u_close(xe, f, 99) == -XE_EINVAL);
    CHECK(xe->sysmem_user_bytes == 0 && xe->bos_live == 4);
    hs = u_gem(xe, f, SZ_16K, 1, DRM_XE_GEM_CREATE_FLAG_DEFER_BACKING, 2, 0);       /* write-combined system memory */
    CHECK(hs == 2);

    /* views in the process */
    {
        struct drm_xe_gem_mmap_offset mo = { .handle = hv };
        struct drm_arcxe_gem_mmap m = { 0 };
        struct xe_bo *bo = xe_handle_lookup(&f->bos, hv);

        CHECK(UCALL(f, DRM_IOCTL_XE_GEM_MMAP_OFFSET, mo) == 0 && mo.offset == ARCXE_MMAP_OFFSET(hv));
        m.offset = mo.offset;
        CHECK(UCALL(f, DRM_IOCTL_ARCXE_GEM_MMAP, m) == 0 && m.size == SZ_64K);
        p = (void *)(uintptr_t)m.addr;
        CHECK(p == (void *)mock_vram(os, bo->vram_offset) && bo->user_maps == 1 && bo->refs == 2);
        mo.handle = 77;
        CHECK(UCALL(f, DRM_IOCTL_XE_GEM_MMAP_OFFSET, mo) == -XE_ENOENT);
        mo.handle = hv;
        mo.flags = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_GEM_MMAP_OFFSET, mo) == -XE_EINVAL);
        m.handle = hv;      /* a handle and an offset at once */
        CHECK(UCALL(f, DRM_IOCTL_ARCXE_GEM_MMAP, m) == -XE_EINVAL);
        m.handle = 0;
        m.offset = 0x1000;  /* not an offset the driver gave */
        CHECK(UCALL(f, DRM_IOCTL_ARCXE_GEM_MMAP, m) == -XE_EINVAL);
        m.offset = ARCXE_MMAP_OFFSET(77);
        CHECK(UCALL(f, DRM_IOCTL_ARCXE_GEM_MMAP, m) == -XE_ENOENT);
        m.offset = 0;
        m.handle = hv;
        m.flags = 1;
        CHECK(UCALL(f, DRM_IOCTL_ARCXE_GEM_MMAP, m) == -XE_EINVAL);
    }
    p2 = u_map(xe, f, hs);
    CHECK(p2 == ((struct xe_bo *)xe_handle_lookup(&f->bos, hs))->vaddr && os->user_maps_live == 2 && f->nmaps == 2);
    /* A second view of a buffer is a mapping of its own, and taking it away leaves the first. (ArcXe 0.8.0 on an
     * A750: IOKit handed the process the mapping it already had, and the first unmap took both views.) */
    {
        struct xe_bo *bo = xe_handle_lookup(&f->bos, hs);
        void *again = u_map(xe, f, hs);

        CHECK(again && os->user_maps_live == 3 && f->nmaps == 3 && bo->user_maps == 2 && os->user_maps_handed_out_again == 0);
        CHECK(mock_user_view_live(os, f->task, UP(again)) && mock_user_view_live(os, f->task, UP(p2)));
        CHECK(u_unmap(xe, f, again) == 0 && os->user_maps_live == 2 && f->nmaps == 2 && bo->user_maps == 1);
        CHECK(mock_user_view_live(os, f->task, UP(p2)) && os->user_bad_unmaps == 0);
        /* and the same with video memory, whose views are pieces of BAR 2 */
        again = u_map(xe, f, hv);
        CHECK(again && os->user_maps_live == 3 && os->user_maps_handed_out_again == 0);
        CHECK(u_unmap(xe, f, again) == 0 && os->user_maps_live == 2 && mock_user_view_live(os, f->task, UP(p)));
    }
    /* a buffer made without "must be reachable" lies beyond BAR 2 here, and cannot be shown to the process */
    {
        const u32 hidden = U_HIDDEN(xe, f, SZ_64K);

        CHECK(hidden && !xe_bo_cpu_visible(xe, xe_handle_lookup(&f->bos, hidden)));
        CHECK(!u_map(xe, f, hidden) && g_uerr == -XE_ENXIO && os->user_maps_live == 2);
        CHECK(u_close(xe, f, hidden) == 0);
    }
    CHECK(u_unmap(xe, f, (void *)0x1234000) == -XE_ENOENT && u_unmap(xe, g, p) == -XE_ENOENT);
    os->user_map_fail = true;
    CHECK(!u_map(xe, f, hs) && g_uerr == -XE_ENOMEM);
    os->user_map_fail = false;
    /* closing the handle while the process still sees the memory: it stays, and nobody else is given it */
    {
        const u64 where = ((struct xe_bo *)xe_handle_lookup(&f->bos, hv))->vram_offset;
        const u32 live = xe->bos_live;
        u32 other;

        CHECK(u_close(xe, f, hv) == 0 && xe->bos_live == live);
        other = U_VRAM(xe, g, SZ_64K);
        CHECK(other && ((struct xe_bo *)xe_handle_lookup(&g->bos, other))->vram_offset != where);
        CHECK(u_map(xe, g, other) != NULL && os->user_map_shared_vram == 0);
        ((volatile u8 *)p)[100] = 0x42;                         /* the view still works */
        CHECK(*mock_vram(os, where + 100) == 0x42);
        CHECK(u_unmap(xe, f, p) == 0 && xe->bos_live == live);      /* one gone, the other client's one more */
        CHECK(u_unmap(xe, f, p) == -XE_ENOENT);
        hv = U_VRAM(xe, f, SZ_64K);                             /* and now the place is free again */
        CHECK(hv == 1 && ((struct xe_bo *)xe_handle_lookup(&f->bos, hv))->vram_offset == where);
        CHECK(*mock_vram(os, where + 100) == 0);                /* ... and cleared */
    }

    /* mappings: what the call refuses */
    {
        struct drm_xe_vm_bind_op op = { .obj = hv, .addr = L6_BATCH, .range = SZ_64K, .op = DRM_XE_VM_BIND_OP_MAP };
        struct drm_xe_vm_bind b = { .vm_id = vm, .num_binds = 1 };
        struct drm_xe_vm_bind_op bad;
        const struct xe_vm *v = xe_handle_lookup(&f->vms, vm);

#define BAD_OP(field_, value_, err_)                                \
        do {                                                        \
            bad = op;                                               \
            bad.field_ = value_;                                    \
            CHECK(u_bind_op(xe, f, vm, &bad) == (err_));            \
        } while (0)
        BAD_OP(extensions, 1, -XE_EINVAL);
        BAD_OP(pad, 1, -XE_EINVAL);
        BAD_OP(pad2, 1, -XE_EINVAL);
        BAD_OP(reserved[2], 1, -XE_EINVAL);
        BAD_OP(pat_index, 4, -XE_EINVAL);
        BAD_OP(op, 5, -XE_EINVAL);
        BAD_OP(flags, 16, -XE_EINVAL);
        BAD_OP(flags, DRM_XE_VM_BIND_FLAG_NULL, -XE_EINVAL);            /* a null mapping of a buffer */
        BAD_OP(obj, 0, -XE_EINVAL);                                     /* a mapping of nothing */
        BAD_OP(op, DRM_XE_VM_BIND_OP_UNMAP, -XE_EINVAL);                /* unmap names no buffer */
        BAD_OP(op, DRM_XE_VM_BIND_OP_UNMAP_ALL, -XE_EINVAL);            /* unmap-all takes no range */
        BAD_OP(op, DRM_XE_VM_BIND_OP_MAP_USERPTR, -XE_EINVAL);          /* a user pointer is not a buffer */
        BAD_OP(op, DRM_XE_VM_BIND_OP_PREFETCH, -XE_EINVAL);
        BAD_OP(prefetch_mem_region_instance, 1, -XE_EINVAL);
        BAD_OP(addr, L6_BATCH + 0x800, -XE_EINVAL);
        BAD_OP(range, 0, -XE_EINVAL);
        BAD_OP(range, SZ_64K + 0x100, -XE_EINVAL);
        BAD_OP(obj_offset, 0x10, -XE_EINVAL);
        BAD_OP(addr, 1ull << 48, -XE_EINVAL);
        BAD_OP(addr, (1ull << 48) - SZ_4K, -XE_EINVAL);
        BAD_OP(range, 2 * SZ_64K, -XE_EINVAL);                          /* more than the buffer has */
        BAD_OP(obj_offset, SZ_64K, -XE_EINVAL);
        BAD_OP(addr, L6_BATCH + SZ_4K, -XE_EINVAL);                     /* video memory wants 64 KiB */
        BAD_OP(range, SZ_4K, -XE_EINVAL);
        BAD_OP(obj, 77, -XE_ENOENT);
#undef BAD_OP
        bad = (struct drm_xe_vm_bind_op){ .addr = L6_HOLE, .range = SZ_4K, .op = DRM_XE_VM_BIND_OP_MAP_USERPTR };
        CHECK(u_bind_op(xe, f, vm, &bad) == -XE_EINVAL);                /* a user pointer to address 0 */
        bad.op = DRM_XE_VM_BIND_OP_PREFETCH;
        CHECK(u_bind_op(xe, f, vm, &bad) == -XE_EOPNOTSUPP);
        /* a buffer the CPU maps cached must be mapped coherently; one mapped write-combined need not be */
        {
            const u32 cached = U_SYS(xe, f, SZ_4K);

            bad = (struct drm_xe_vm_bind_op){ .obj = cached, .addr = L6_HOLE, .range = SZ_4K, .pat_index = 1 };
            CHECK(u_bind_op(xe, f, vm, &bad) == -XE_EINVAL);
            bad.obj = hs;
            CHECK(u_bind_op(xe, f, vm, &bad) == 0);
            bad.pat_index = 0;
            bad.addr = L6_HOLE + SZ_4K;
            bad.obj_offset = SZ_4K;
            CHECK(u_bind_op(xe, f, vm, &bad) == 0);
            /* the caching mode is in the entries: index 1 sets the first of the three PAT bits */
            CHECK((entry_at((struct xe_vm *)v, L6_HOLE, NULL) ^ entry_at((struct xe_vm *)v, L6_HOLE + SZ_4K, NULL)) ==
                  ((((struct xe_bo *)xe_handle_lookup(&f->bos, hs))->dma.pages[0] ^
                    ((struct xe_bo *)xe_handle_lookup(&f->bos, hs))->dma.pages[1]) | BIT(3)));
            CHECK(u_unbind(xe, f, vm, L6_HOLE, 2 * SZ_4K) == 0 && v->nvmas == 0);       /* two whole mappings */
            CHECK(u_close(xe, f, cached) == 0);
        }
        b.bind = op;
        b.pad = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_EINVAL);
        b.pad = 0;
        b.reserved[0] = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_EINVAL);
        b.reserved[0] = 0;
        b.exec_queue_id = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_ENOENT);         /* no such queue (bind queues: level 9) */
        b.exec_queue_id = 0;
        b.vm_id = 9;
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_EINVAL);
        b.vm_id = vm;
        b.num_binds = XE_FILE_MAX_BINDS + 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_E2BIG);
        b.num_binds = 1;
        CHECK(v->nvmas == 0 && v->tables == 2);

        /* what it does */
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == 0 && v->nvmas == 1);
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == 0 && v->nvmas == 1); /* what was there is replaced */
        /* part of a mapping of video memory, but not whole 64 KiB units of it */
        CHECK(u_unbind(xe, f, vm, L6_BATCH + SZ_4K, SZ_4K) == -XE_EINVAL && v->nvmas == 1);
        CHECK(u_unbind(xe, f, vm, L6_BATCH - SZ_64K, 3 * SZ_64K) == 0 && v->nvmas == 0);
        CHECK(u_unbind(xe, f, vm, L6_BATCH, SZ_64K) == 0);              /* nothing there: not an error */
        /* the private buffer: in its own address space, and in no other */
        CHECK(u_bind(xe, f, vm2, hp, L6_DATA, SZ_64K) == -XE_EINVAL);
        CHECK(u_bind(xe, f, vm, hp, L6_DATA, SZ_64K) == 0 && v->nvmas == 1);
        /* a null mapping, read-only; and unmap-all, which takes every mapping of one buffer */
        bad = (struct drm_xe_vm_bind_op){ .addr = L6_HOLE, .range = SZ_2M, .flags = DRM_XE_VM_BIND_FLAG_NULL |
                                          DRM_XE_VM_BIND_FLAG_READONLY | DRM_XE_VM_BIND_FLAG_DUMPABLE };
        CHECK(u_bind_op(xe, f, vm, &bad) == 0);
        CHECK((entry_at((struct xe_vm *)v, L6_HOLE, NULL) & (XE_PAGE_PRESENT | XE_PAGE_RW | XE_PTE_NULL)) ==
              (XE_PAGE_PRESENT | XE_PTE_NULL));
        bad = (struct drm_xe_vm_bind_op){ .obj = hs, .addr = L6_SYNC + 8 * SZ_64K, .range = SZ_4K,
                                          .flags = DRM_XE_VM_BIND_FLAG_READONLY };
        CHECK(u_bind_op(xe, f, vm, &bad) == 0);
        CHECK((entry_at((struct xe_vm *)v, L6_SYNC + 8 * SZ_64K, NULL) & (XE_PAGE_PRESENT | XE_PAGE_RW)) ==
              XE_PAGE_PRESENT);
        CHECK(u_unbind(xe, f, vm, L6_SYNC + 8 * SZ_64K, SZ_4K) == 0);
        CHECK(u_bind(xe, f, vm, hs, L6_SYNC, SZ_4K) == 0 && u_bind(xe, f, vm, hs, L6_SYNC + SZ_64K, SZ_16K) == 0);
        CHECK(v->nvmas == 4 && ((struct xe_bo *)xe_handle_lookup(&f->bos, hs))->vmas == 2);
        bad = (struct drm_xe_vm_bind_op){ .obj = hs, .op = DRM_XE_VM_BIND_OP_UNMAP_ALL };
        CHECK(u_bind_op(xe, f, vm, &bad) == 0 && v->nvmas == 2);
        CHECK(((struct xe_bo *)xe_handle_lookup(&f->bos, hs))->vmas == 0);

        /* several operations in one call; one that fails takes the call's own mappings back */
        {
            struct drm_xe_vm_bind_op ops[3];
            const u32 tables = v->tables;

            memset(ops, 0, sizeof(ops));
            ops[0] = (struct drm_xe_vm_bind_op){ .obj = hv, .addr = L6_BATCH, .range = SZ_64K };
            ops[1] = (struct drm_xe_vm_bind_op){ .obj = hs, .addr = L6_SYNC, .range = SZ_4K };
            /* over the first page of a mapping of video memory: it would have to cut a 64 KiB unit */
            ops[2] = (struct drm_xe_vm_bind_op){ .obj = hs, .addr = L6_DATA, .range = SZ_4K };
            b = (struct drm_xe_vm_bind){ .vm_id = vm, .num_binds = 3, .vector_of_binds = UP(ops) };
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_EINVAL && v->nvmas == 2 && v->tables == tables);
            ops[2].obj = 77;
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_ENOENT && v->nvmas == 2);
            ops[2] = (struct drm_xe_vm_bind_op){ .obj = hs, .addr = L6_SYNC + SZ_4K, .range = SZ_4K, .obj_offset = SZ_4K };
            os->user_bad_addr = UP(ops);
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_EFAULT && v->nvmas == 2);
            os->user_bad_addr = 0;
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == 0 && v->nvmas == 5);
            ops[0] = (struct drm_xe_vm_bind_op){ .addr = L6_BATCH, .range = SZ_64K, .op = DRM_XE_VM_BIND_OP_UNMAP };
            ops[1] = (struct drm_xe_vm_bind_op){ .obj = hs, .op = DRM_XE_VM_BIND_OP_UNMAP_ALL };
            b.num_binds = 2;
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == 0 && v->nvmas == 2);
            /* four separate UNMAP ops in one VM_BIND call must issue exactly one TLB invalidation */
            {
                struct drm_xe_vm_bind_op bops[4];
                const int range_before = os->ct_range_invalidations;
                const u64 inv_before = v->invalidations;

                memset(bops, 0, sizeof(bops));
                for (int k = 0; k < 4; k++)
                    bops[k] = (struct drm_xe_vm_bind_op){ .obj = hs, .addr = L6_SYNC + (u64)k * SZ_64K, .range = SZ_4K };
                b = (struct drm_xe_vm_bind){ .vm_id = vm, .num_binds = 4, .vector_of_binds = UP(bops) };
                CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == 0 && v->nvmas == 6);
                for (int k = 0; k < 4; k++)
                    bops[k] = (struct drm_xe_vm_bind_op){ .addr = L6_SYNC + (u64)k * SZ_64K, .range = SZ_4K,
                                                          .op = DRM_XE_VM_BIND_OP_UNMAP };
                CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == 0 && v->nvmas == 2);
                CHECK(os->ct_range_invalidations == range_before + 1 && v->invalidations == inv_before + 1);
            }
        }
        /* destroying the address space lets go of what was mapped, and orphans the buffer that was private to it */
        {
            struct drm_xe_vm_destroy d = { .vm_id = vm };
            const u32 tables = xe->pt_pool.tables;

            CHECK(UCALL(f, DRM_IOCTL_XE_VM_DESTROY, d) == 0 && xe->pt_pool.tables < tables);
            CHECK(((struct xe_bo *)xe_handle_lookup(&f->bos, hp))->vmas == 0);
            vm = u_vm(xe, f, DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE);
            CHECK(vm == 1 && u_bind(xe, f, vm, hp, L6_DATA, SZ_64K) == -XE_EINVAL);
        }
    }

    /* sync objects */
    {
        struct drm_syncobj_create c = { .flags = 2 };
        struct drm_syncobj_destroy d = { .handle = 9 };
        u32 handles[2];
        struct drm_syncobj_wait w = { .handles = UP(handles), .count_handles = 2 };
        struct drm_syncobj_array a = { .handles = UP(handles), .count_handles = 2 };

        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_CREATE, c) == -XE_EINVAL);
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_DESTROY, d) == -XE_EINVAL);
        s1 = u_sync(xe, f, 0);
        s2 = u_sync(xe, f, DRM_SYNCOBJ_CREATE_SIGNALED);
        CHECK(s1 == 1 && s2 == 2);
        handles[0] = s1;
        handles[1] = s2;
        CHECK(u_peek(xe, f, s2) == 0);
        CHECK(u_peek(xe, f, s1) == -XE_EINVAL);                 /* nothing was ever put there */
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == -XE_EINVAL);
        w.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
        w.first_signaled = 99;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == 0 && w.first_signaled == 1);
        w.flags |= DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == -XE_ETIME);            /* no time given */
        w.timeout_nsec = (s64)((xe_os_time_us() + 1000) * 1000);
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == -XE_EAGAIN);           /* not yet, and not too late */
        CHECK(u_wait(xe, f, s2, 500) == 0);
        {
            /* a wait that runs out of time, at the time it was given */
            struct drm_syncobj_wait one = { .handles = UP(&s1), .count_handles = 1,
                                            .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT };
            const u64 start = xe_os_time_us();
            int spins = 0;

            one.timeout_nsec = (s64)((start + 5000) * 1000);
            while ((ret = UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, one)) == -XE_EAGAIN && spins++ < 100000)
                u_again(xe);
            CHECK(ret == -XE_ETIME && xe_os_time_us() - start >= 5000 && xe_os_time_us() - start < 6000);
        }
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_SIGNAL, a) == 0);
        w.first_signaled = 99;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == 0 && w.first_signaled == 0);
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_RESET, a) == 0);
        CHECK(u_peek(xe, f, s1) == -XE_EINVAL && u_peek(xe, f, s2) == -XE_EINVAL);
        w.flags = 16;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == -XE_EINVAL);
        w.flags = 0;
        w.count_handles = 0;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == 0);                    /* a wait for nothing, as on Linux */
        w.count_handles = 0;
        w.count_handles = 2;
        handles[1] = 77;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == -XE_ENOENT && UCALL(f, DRM_IOCTL_SYNCOBJ_SIGNAL, a) == -XE_ENOENT);
        CHECK(u_peek(xe, f, s1) == -XE_EINVAL);                 /* the first was not signalled either */
        handles[1] = s2;
        os->user_bad_addr = UP(handles);
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == -XE_EFAULT && UCALL(f, DRM_IOCTL_SYNCOBJ_RESET, a) == -XE_EFAULT);
        os->user_bad_addr = 0;
        a.pad = 1;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_SIGNAL, a) == -XE_EINVAL);
        d.handle = s2;
        d.pad = 1;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_DESTROY, d) == -XE_EINVAL);
        d.pad = 0;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_DESTROY, d) == 0 && UCALL(f, DRM_IOCTL_SYNCOBJ_DESTROY, d) == -XE_EINVAL);
        CHECK(UCALL(g, DRM_IOCTL_SYNCOBJ_DESTROY, d) == -XE_EINVAL);

        /* syncobj wait & xe_sync_parse_buf on both stack path (<= 8) and heap fallback (10) */
        {
            u32 many[10];
            struct drm_xe_sync sy[10];
            struct xe_sync_entry stack_ent[XE_SYNC_STACK_MAX];
            struct xe_sync_entry *parsed = NULL;
            struct drm_syncobj_wait mw = { .handles = UP(many), .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL };
            struct drm_syncobj_destroy dd = { 0 };

            for (int k = 0; k < 10; k++) {
                many[k] = u_sync(xe, f, DRM_SYNCOBJ_CREATE_SIGNALED);
                CHECK(many[k] != 0);
                sy[k] = (struct drm_xe_sync){ .type = DRM_XE_SYNC_TYPE_SYNCOBJ, .handle = many[k] };
            }
            mw.count_handles = 8;
            CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, mw) == 0 && mw.first_signaled == 0);
            mw.count_handles = 10;
            CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, mw) == 0 && mw.first_signaled == 0);
            CHECK(xe_sync_parse_buf(xe, f, UP(sy), 8, stack_ent, XE_SYNC_STACK_MAX, &parsed) == 0 &&
                  parsed == stack_ent);
            xe_sync_free_buf(xe, parsed, 8, stack_ent);
            parsed = NULL;
            CHECK(xe_sync_parse_buf(xe, f, UP(sy), 10, stack_ent, XE_SYNC_STACK_MAX, &parsed) == 0 &&
                  parsed != NULL && parsed != stack_ent);
            xe_sync_free_buf(xe, parsed, 10, stack_ent);
            for (int k = 0; k < 10; k++) {
                dd.handle = many[k];
                CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_DESTROY, dd) == 0);
            }
        }
    }

    /* contexts */
    {
        struct drm_xe_engine_class_instance eci[2] = { { .engine_class = DRM_XE_ENGINE_CLASS_RENDER },
                                                        { .engine_class = DRM_XE_ENGINE_CLASS_RENDER } };
        struct drm_xe_exec_queue_create c = { .width = 1, .num_placements = 1, .vm_id = vm, .instances = UP(eci) };
        struct drm_xe_exec_queue_create bad;
        struct drm_xe_ext_set_property ext[17];
        struct drm_xe_exec_queue_get_property gp = { 0 };
        const struct xe_exec_queue *xq;
        const u32 ids = xe->guc.submission_state.queues;

#define BAD_Q(field_, value_, err_)                                             \
        do {                                                                    \
            bad = c;                                                            \
            bad.field_ = value_;                                                \
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, bad) == (err_));     \
        } while (0)
        BAD_Q(flags, 2, -XE_EINVAL);                    /* (1 is the low-latency hint: test_low_latency) */
        BAD_Q(reserved[1], 1, -XE_EINVAL);
        BAD_Q(width, 0, -XE_EINVAL);
        BAD_Q(num_placements, 0, -XE_EINVAL);
        BAD_Q(num_placements, 10, -XE_EINVAL);
        BAD_Q(width, 2, -XE_EOPNOTSUPP);                /* a queue over two engines at once */
        BAD_Q(vm_id, 9, -XE_ENOENT);
        BAD_Q(instances, 0, -XE_EFAULT);
#undef BAD_Q
        os->user_bad_addr = UP(&ext[0]);
        c.extensions = UP(&ext[0]);
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EFAULT);
        c.extensions = 0;
        os->user_bad_addr = 0;
        /* a bind queue (test_level9.h): it takes a handle and nothing else */
        eci[0].engine_class = DRM_XE_ENGINE_CLASS_VM_BIND;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == 0 && c.exec_queue_id == 1);
        CHECK(xe->guc.submission_state.queues == ids && xe->user_queues == 0 && !xe->user_fw_held);
        CHECK(u_queue_destroy(xe, f, 1) == 0);
        eci[0].engine_class = DRM_XE_ENGINE_CLASS_VIDEO_DECODE;     /* on the card, but not set up */
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        eci[0].engine_class = DRM_XE_ENGINE_CLASS_COMPUTE;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        eci[0].engine_class = DRM_XE_ENGINE_CLASS_RENDER;
        eci[0].engine_instance = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        eci[0].engine_instance = 0;
        eci[0].gt_id = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        eci[0].gt_id = 0;
        /* two placements must be of one class */
        c.num_placements = 2;
        eci[1].engine_class = DRM_XE_ENGINE_CLASS_COPY;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        eci[1].engine_class = DRM_XE_ENGINE_CLASS_RENDER;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == 0 && c.exec_queue_id == 1);
        c.num_placements = 1;
        CHECK(xe->guc.submission_state.queues == ids + 1 && xe->user_queues == 1 && xe->user_fw_held);
        CHECK(mock_peek32(os, FORCEWAKE_ACK_GT.addr) & 1);         /* the GT is awake for the clients */

        /* properties: priority (above normal takes privilege) and time slice */
        memset(ext, 0, sizeof(ext));
        ext[0].property = DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY;
        ext[0].value = 2;
        c.extensions = UP(&ext[0]);
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EPERM);
        ext[0].value = 3;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        ext[0].value = 0;
        ext[0].base.next_extension = UP(&ext[1]);
        ext[1].property = DRM_XE_EXEC_QUEUE_SET_PROPERTY_TIMESLICE;
        ext[1].value = 5000;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == 0 && c.exec_queue_id == 2);
        xq = xe_handle_lookup(&f->queues, 2);
        CHECK(xq && xq->sched_props.priority == GUC_CLIENT_PRIORITY_NORMAL && xq->sched_props.timeslice_us == 5000 &&
              xq->xef == f && xq->lrc.from_default);
        ext[1].value = 0;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        ext[1].value = 10 * 1000 * 1000 + 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        ext[1].value = 1000;
        ext[1].property = 2;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        ext[1].property = 1;
        ext[1].base.name = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        ext[1].base.name = 0;
        ext[1].pad = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_EINVAL);
        ext[1].pad = 0;
        for (i = 0; i < 17; i++) {
            ext[i].property = DRM_XE_EXEC_QUEUE_SET_PROPERTY_TIMESLICE;
            ext[i].value = 1000 + i;
            ext[i].base.next_extension = i < 16 ? UP(&ext[i + 1]) : 0;
        }
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == -XE_E2BIG);
        ext[15].base.next_extension = 0;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == 0 && c.exec_queue_id == 3);
        CHECK(((const struct xe_exec_queue *)xe_handle_lookup(&f->queues, 3))->sched_props.timeslice_us == 1015);
        /* the privileged client: high priority, on the copy engine */
        ext[0].property = DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY;
        ext[0].value = 2;
        ext[0].base.next_extension = 0;
        eci[0].engine_class = DRM_XE_ENGINE_CLASS_COPY;
        c.vm_id = u_vm(xe, adm, 0);
        CHECK(UCALL(adm, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) == 0 && c.exec_queue_id == 1);
        xq = xe_handle_lookup(&adm->queues, 1);
        CHECK(xq && xq->sched_props.priority == GUC_CLIENT_PRIORITY_HIGH && xq->hwe->class == XE_ENGINE_CLASS_COPY);
        CHECK(xe->user_queues == 4 && xe->guc.submission_state.queues == ids + 4);

        gp.exec_queue_id = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, gp) == 0 && gp.value == 0);
        gp.property = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, gp) == -XE_EINVAL);
        gp.property = 0;
        gp.exec_queue_id = 9;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, gp) == -XE_ENOENT);
        gp.exec_queue_id = 1;
        gp.extensions = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, gp) == -XE_EINVAL);

        /* an address space cannot go while a context runs in it */
        {
            struct drm_xe_vm_destroy d = { .vm_id = vm };
            struct drm_xe_exec_queue_destroy qd = { .exec_queue_id = 3, .pad = 1 };

            CHECK(UCALL(f, DRM_IOCTL_XE_VM_DESTROY, d) == -XE_EBUSY);
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, qd) == -XE_EINVAL);
            CHECK(u_queue_destroy(xe, f, 3) == 0 && u_queue_destroy(xe, f, 3) == -XE_ENOENT);
            CHECK(u_queue_destroy(xe, f, 2) == 0 && u_queue_destroy(xe, g, 1) == -XE_ENOENT);
            CHECK(xe->user_queues == 2 && xe->guc.submission_state.queues == ids + 2);
        }
        q = 1;
    }

    /* exec: what the call refuses (nothing reaches the card) */
    {
        struct drm_xe_sync sy = { .flags = DRM_XE_SYNC_FLAG_SIGNAL, .handle = s1 };
        struct drm_xe_exec e = { .exec_queue_id = q, .address = L6_BATCH, .num_batch_buffer = 1 };
        struct drm_xe_exec bad;
        const int runs = os->contexts_run;

#define BAD_E(field_, value_, err_)                                     \
        do {                                                            \
            bad = e;                                                    \
            bad.field_ = value_;                                        \
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC, bad) == (err_));          \
        } while (0)
        BAD_E(extensions, 1, -XE_EINVAL);
        BAD_E(pad[2], 1, -XE_EINVAL);
        BAD_E(reserved[0], 1, -XE_EINVAL);
        BAD_E(exec_queue_id, 9, -XE_ENOENT);
        BAD_E(num_batch_buffer, 2, -XE_EINVAL);
        BAD_E(address, 0, -XE_EINVAL);
        BAD_E(address, L6_BATCH + 2, -XE_EINVAL);
        BAD_E(address, 1ull << 48, -XE_EINVAL);
        BAD_E(num_syncs, XE_FILE_MAX_SYNCS + 1, -XE_EINVAL);
        BAD_E(num_syncs, 1, -XE_EFAULT);                    /* a list of one at address 0 */
#undef BAD_E
        e.num_syncs = 1;
        e.syncs = UP(&sy);
        sy.type = DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC, e) == -XE_EINVAL);        /* a timeline's point is never 0 */
        sy.type = DRM_XE_SYNC_TYPE_USER_FENCE;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC, e) == -XE_EOPNOTSUPP);
        sy.type = 3;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC, e) == -XE_EINVAL);
        sy.type = 0;
        sy.flags = 2;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC, e) == -XE_EINVAL);
        sy.flags = 0;                                       /* to wait for: but nothing was put there */
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC, e) == -XE_EINVAL);
        sy.handle = 77;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC, e) == -XE_ENOENT);
        sy.handle = s1;
        sy.reserved[1] = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC, e) == -XE_EINVAL);
        CHECK(os->contexts_run == runs && xe->client_jobs == BASE_CLIENT_JOBS);
        /* without a batch: the sync object gets a fence that has finished, as the queue has run nothing */
        CHECK(u_exec(xe, f, q, 0, 0, s1) == 0 && u_peek(xe, f, s1) == 0 && os->contexts_run == runs);
    }

    /* limits: a client's address spaces and contexts, and the number of clients */
    {
        struct xe_file *many[XE_MAX_FILES + 1];
        u32 n = 0;

        for (i = 0; i < XE_FILE_MAX_VMS + 2; i++)
            if (u_vm(xe, g, 0))
                n++;
        CHECK(n == XE_FILE_MAX_VMS - 1 && g_uerr == -XE_ENOSPC);       /* g had one already */
        memset(many, 0, sizeof(many));
        for (i = 0, n = 0; i < XE_MAX_FILES + 1; i++)
            if (!xe_file_open(xe, T2, false, &many[i]))
                n++;
        CHECK(n == XE_MAX_FILES - 3 && xe->nfiles == XE_MAX_FILES);
        /* the one too many was counted, and the registry's account of the clients says all of it (0.21.0) */
        {
            const u32 refused = xe->files_refused;
            struct ArcXeClientsNow now;
            struct xe_file *over = NULL;

            CHECK(refused == 4);                /* (the loop above asked XE_MAX_FILES + 1 times with 3 open already) */
            CHECK(xe_file_open(xe, T2, false, &over) == -XE_EBUSY && !over && xe->files_refused == refused + 1);
            memset(&now, 0xff, sizeof(now));
            arcxe_core_clients_now(xe, &now);
            CHECK(now.open == XE_MAX_FILES && now.limit == XE_MAX_FILES && now.refusedFull == refused + 1);
            CHECK(now.contexts == xe->user_queues && now.sysmemBytes == xe->sysmem_user_bytes &&
                  now.sysmemLimit == xe_sysmem_limit(xe) && now.sysmemLimit >= now.sysmemBytes);
            CHECK(XE_MAX_FILES >= 256);         /* a desktop's processes, two opens each, and room for programs */
        }
        for (i = 0; i < XE_MAX_FILES + 1; i++)
            xe_file_close(xe, many[i]);
        CHECK(xe->nfiles == 3);
        {
            struct ArcXeClientsNow now;

            arcxe_core_clients_now(xe, &now);
            CHECK(now.open == 3 && now.refusedFull == xe->files_refused);
        }
    }
    /* all clients' system memory together has a limit */
    {
        const u32 fit = (u32)((xe_sysmem_limit(xe) - xe->sysmem_user_bytes) / SZ_2M);
        const u32 refused = xe->sysmem_refused;
        u64 held[256], sizes[256];
        u32 big[8], n = 0, nheld = 0;
        static const u64 steps[] = { SZ_1G, 16 * (u64)SZ_1M, SZ_1M, SZ_64K };

        for (i = 0; i < 8; i++) {
            big[i] = u_gem(xe, i & 1 ? f : g, SZ_2M, 1, 0, 1, 0);
            if (big[i])
                n++;
        }
        CHECK(n == fit && fit >= 2 && fit < 8 && g_uerr == -XE_ENOSPC);
        /* each refusal is counted, and the most that was ever held is kept (0.21.0: the registry's ArcXeClientsNow) */
        {
            struct ArcXeClientsNow now;

            CHECK(xe->sysmem_refused == refused + (8 - fit));
            CHECK(xe->sysmem_user_peak == xe->sysmem_user_bytes && xe->sysmem_user_peak + SZ_2M > xe_sysmem_limit(xe));
            arcxe_core_clients_now(xe, &now);
            CHECK(now.sysmemRefused == xe->sysmem_refused && now.sysmemPeak == xe->sysmem_user_peak &&
                  now.sysmemBytes == xe->sysmem_user_bytes && now.sysmemPeak <= now.sysmemLimit);
        }
        /* with both placements named, video memory is taken first; system memory when it is full */
        h = u_gem(xe, g, SZ_1M, 3, 0, 2, 0);
        CHECK(h && xe_bo_is_vram(xe_handle_lookup(&g->bos, h)));
        for (i = 0; i < ARRAY_SIZE(steps); i++)
            while (nheld < 256 && !xe_ttm_vram_mgr_alloc(xe, steps[i], SZ_64K, 0, &held[nheld])) {
                sizes[nheld] = steps[i];
                nheld++;
            }
        CHECK(nheld < 256 && xe->vram_mgr.avail < SZ_64K);
        h2 = u_gem(xe, g, 512ull * SZ_1M, 3, 0, 2, 0);
        CHECK(!h2 && g_uerr == -XE_E2BIG);                      /* too large for system memory too */
        h2 = u_gem(xe, g, SZ_2M, 3, 0, 2, 0);
        CHECK(!h2 && g_uerr == -XE_ENOSPC);                     /* and system memory is at its limit */
        CHECK(u_close(xe, g, big[0]) == 0);
        CHECK(xe->sysmem_user_peak > xe->sysmem_user_bytes);    /* the peak stays when a buffer goes */
        h2 = u_gem(xe, g, SZ_2M, 3, 0, 2, 0);
        CHECK(h2 && !xe_bo_is_vram(xe_handle_lookup(&g->bos, h2)));
        h2 = u_gem(xe, g, SZ_2M, 2, 0, 2, 0);
        CHECK(!h2 && g_uerr == -XE_ENOSPC);
        while (nheld--)
            xe_ttm_vram_mgr_free(xe, held[nheld], sizes[nheld]);
    }

    /*
     * The part of video memory the CPU reaches (a small BAR): buffers that must be mapped and may lie in system
     * memory too take it only down to its reserve, half of it; from there on they are put in system memory, and
     * what cannot lie anywhere else (page tables; a buffer with video memory as its only placement) still finds
     * room (0.21.0: some twenty programs' mapped buffers had left the next program's page tables none).
     */
    {
        static u32 mapped[4096];
        const u64 reserve = xe_ttm_vram_mgr_visible_reserve(xe);
        const u32 spared = xe->vram_mgr.visible_spared;
        struct ArcXeClientsNow now;
        u32 n = 0, in_vram = 0;

        CHECK(xe->vram_mgr.visible_size < xe->vram_mgr.size && reserve == xe->vram_mgr.visible_size / 2 && reserve >= SZ_2M);
        CHECK(xe->vram_mgr.visible_avail > reserve + SZ_1M);            /* (or the test shows nothing) */
        while (n < ARRAY_SIZE(mapped)) {
            mapped[n] = u_gem(xe, g, SZ_1M, 3, DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM, 2, 0);
            if (!mapped[n])
                break;
            if (!xe_bo_is_vram(xe_handle_lookup(&g->bos, mapped[n++])))
                break;
            in_vram++;
        }
        /* the first one that did not fit above the reserve is in system memory, and the reserve is whole */
        CHECK(in_vram >= 1 && n == in_vram + 1 && mapped[n - 1] && !xe_bo_is_vram(xe_handle_lookup(&g->bos, mapped[n - 1])));
        CHECK(xe->vram_mgr.visible_avail >= reserve && xe->vram_mgr.visible_avail < reserve + SZ_1M + SZ_64K);
        CHECK(xe->vram_mgr.visible_spared == spared + 1);
        arcxe_core_clients_now(xe, &now);
        CHECK(now.visibleBytes == xe->vram_mgr.visible_size && now.visibleFree == xe->vram_mgr.visible_avail &&
              now.visibleReserve == reserve && now.visibleSpared == spared + 1 && now.pageTables == xe->pt_pool.tables);
        /* a buffer that names video memory alone is still given what the reserve keeps */
        h = u_gem(xe, g, SZ_1M, 2, DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM, 2, 0);
        CHECK(h && xe_bo_is_vram(xe_handle_lookup(&g->bos, h)) && xe->vram_mgr.visible_avail < reserve);
        CHECK(u_close(xe, g, h) == 0);
        /* and so is a new address space with a mapping in it: its page tables */
        {
            const u32 tables = xe->pt_pool.tables;
            const u32 vm = u_vm(xe, f, 0);
            const u32 hb = U_HIDDEN(xe, f, SZ_64K);

            CHECK(vm && hb && u_bind(xe, f, vm, hb, 0x40000000ull, SZ_64K) == 0);
            CHECK(xe->pt_pool.tables > tables);
        }
        /* a buffer that need not be mapped is not sent away: video memory beyond the BAR has room */
        h = u_gem(xe, g, SZ_1M, 3, 0, 2, 0);
        CHECK(h && xe_bo_is_vram(xe_handle_lookup(&g->bos, h)) && xe->vram_mgr.visible_spared == spared + 1);
        CHECK(u_close(xe, g, h) == 0);
        while (n--)
            if (mapped[n])
                CHECK(u_close(xe, g, mapped[n]) == 0);
    }

    /* closing gives everything back, whatever was left open */
    xe_file_close(xe, f);
    xe_file_close(xe, g);
    xe_file_close(xe, adm);
    CHECK(xe->nfiles == 0 && xe->user_queues == 0 && !xe->user_fw_held && xe->sysmem_user_bytes == 0);
    CHECK(xe->bos_live == 2 && xe->pt_pool.tables == 1 && xe->vram_mgr.live == 3 && xe->vram_mgr.avail == avail);
    CHECK(xe->guc.submission_state.queues == 1 && mock_registered_contexts(os) == 1 && os->user_maps_live == 0);
    CHECK(os->gt_resets == 0 && os->errors_logged == 0 && xe->serving && xe_ttm_vram_mgr_check(xe));
    CHECK((mock_peek32(os, FORCEWAKE_ACK_GT.addr) & 1) == 0);
    done6(os, xe);
}

/* --- jobs ---------------------------------------------------------------------------------------------------- */

static void test_client_jobs(void)
{
    const struct xe_options opt = { .client_job_timeout_ms = 20, .mig_size_kb = 64 };
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient a, b;
    u32 i, *cs, s2, n;
    int ret, base_runs;

    os = up_serving(xe, &opt, 0);
    if (!os)
        return;
    if (!uclient_open(xe, &a, T1, false) || !uclient_open(xe, &b, T2, false))
        return;
    base_runs = os->eng[MOCK_RCS].contexts_run;

    /* one job after the other, far more than the ring holds at once: every one runs, in order */
    for (i = 0; i < 400; i++) {
        ret = uclient_store(xe, &a, (i % 16) * 64, i % 1024, 0xab000000u | i);
        if (ret || a.d[i % 1024] != (0xab000000u | i))
            break;
    }
    CHECK(i == 400);
    {
        const struct xe_exec_queue *xq = xe_handle_lookup(&a.xef->queues, a.q);

        CHECK(xq->jobs_submitted == 400 && xq->jobs_completed == 400 && !xq->pending && xq->lrc.next_seqno == 401);
        CHECK(os->eng[MOCK_RCS].contexts_run == base_runs + 400);
        /* the first job did not load the engine's context registers again: they came with the image */
        CHECK(xq->lrc.from_default && xq->lrc_regs_emitted);
    }
    CHECK(xe->client_jobs == BASE_CLIENT_JOBS + 400 && os->errors_logged == 0);

    /* jobs given faster than they finish: a batch that waits for the process, and others queued behind it */
    a.s[0] = 0;
    cs = bb_sema(a.bb, L6_SYNC, 1);
    cs = bb_sdi(cs, L6_DATA, 0x11110000);
    *cs++ = MI_BATCH_BUFFER_END;
    cs = bb_sdi(a.bb + 0x100, L6_DATA + 4, 0x22220000);
    *cs++ = MI_BATCH_BUFFER_END;
    a.d[0] = a.d[1] = 0;
    s2 = u_sync(xe, a.xef, 0);
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);
    CHECK(u_peek(xe, a.xef, a.out) == -XE_ETIME && a.d[0] == 0);
    /* a job that is to wait for the first is not taken yet: the call says "again" */
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH + 0x400, a.out, s2) == -XE_EAGAIN);
    CHECK(u_peek(xe, a.xef, s2) == -XE_EINVAL);
    /* nor is a mapping that is to wait for it made */
    {
        struct drm_xe_sync sy = { .handle = a.out };
        struct drm_xe_vm_bind bw = { .vm_id = a.vm, .num_binds = 1, .num_syncs = 1, .syncs = UP(&sy),
                                     .bind = { .obj = a.data, .addr = L6_HOLE, .range = SZ_4K } };
        const struct xe_vm *v = xe_handle_lookup(&a.xef->vms, a.vm);
        const u32 nvmas = v->nvmas;

        CHECK(UCALL(a.xef, DRM_IOCTL_XE_VM_BIND, bw) == -XE_EAGAIN && v->nvmas == nvmas);
        a.s[0] = 1;
        CHECK(u_wait(xe, a.xef, a.out, 1000000) == 0);
        CHECK(UCALL(a.xef, DRM_IOCTL_XE_VM_BIND, bw) == 0 && v->nvmas == nvmas + 1);
        CHECK(u_unbind(xe, a.xef, a.vm, L6_HOLE, SZ_4K) == 0);
        /* and the waiting job is put back for what follows */
        a.s[0] = 0;
        a.d[0] = 0;
        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0 && u_peek(xe, a.xef, a.out) == -XE_ETIME);
    }
    /* jobs that wait for nothing are taken until the ring is full */
    for (n = 0; n < 200; n++) {
        ret = u_exec(xe, a.xef, a.q, L6_BATCH + 0x400, 0, s2);
        if (ret)
            break;
    }
    CHECK(ret == -XE_EAGAIN && n > 90 && n < 125);
    CHECK(u_peek(xe, a.xef, s2) == -XE_ETIME && a.d[1] == 0);
    /* meanwhile another client's job runs: the waiting context is taken off the engine for it */
    CHECK(uclient_store(xe, &b, 0, 5, 0xb0b0b0b0) == 0 && b.d[5] == 0xb0b0b0b0);
    CHECK(os->preemptions >= 1 && a.d[0] == 0);
    /* the process lets the batch go on: everything queued behind it runs */
    a.s[0] = 1;
    CHECK(u_wait(xe, a.xef, s2, 1000000) == 0 && u_peek(xe, a.xef, a.out) == 0);
    CHECK(a.d[0] == 0x11110000 && a.d[1] == 0x22220000 && os->sema_waits >= 1);
    {
        /* what a job waited for stays in its sync object; what it is to signal is replaced */
        const struct xe_syncobj *in = xe_handle_lookup(&a.xef->syncobjs, a.out);
        const struct xe_syncobj *out = xe_handle_lookup(&a.xef->syncobjs, s2);
        const struct xe_fence *in_before = in->fence, *out_before = out->fence;

        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH + 0x400, a.out, s2) == 0 && u_wait(xe, a.xef, s2, 1000000) == 0);
        CHECK(in->fence == in_before && out->fence != out_before);
    }
    {
        const struct xe_exec_queue *xq = xe_handle_lookup(&a.xef->queues, a.q);

        CHECK(xq->jobs_submitted == 400 + 2 + n + 1 && xq->jobs_completed == xq->jobs_submitted && !xq->pending);
    }
    /* a job's time starts when it has the engine: one that waited behind a slow one is not taken for a slow one */
    {
        const u32 bans = xe->client_bans;

        a.s[0] = a.s[1] = 0;
        cs = bb_sema(a.bb + 0x180, L6_SYNC + 4, 1);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0 && u_exec(xe, a.xef, a.q, L6_BATCH + 0x600, 0, s2) == 0);
        CHECK(u_wait(xe, a.xef, a.out, 14000) == -XE_ETIME);            /* 14 of its 20 ms */
        a.s[0] = 1;
        CHECK(u_wait(xe, a.xef, a.out, 2000) == 0);
        CHECK(u_wait(xe, a.xef, s2, 14000) == -XE_ETIME);               /* 14 ms more: 28 since it was given */
        a.s[1] = 1;
        CHECK(u_wait(xe, a.xef, s2, 2000) == 0 && xe->client_bans == bans && os->errors_logged == 0);
    }
    CHECK(os->errors_logged == 0 && os->stale_tlb_uses == 0 && xe->client_bans == 0);

    /* a mapping changed while the context is idle is seen by the next job (the ring flushes what the engine cached) */
    {
        const u32 other = U_SYS(xe, a.xef, SZ_4K);
        volatile u32 *o = u_map(xe, a.xef, other);

        CHECK(other && o);
        CHECK(u_unbind(xe, a.xef, a.vm, L6_DATA, SZ_4K) == 0 && u_bind(xe, a.xef, a.vm, other, L6_DATA, SZ_4K) == 0);
        a.d[7] = 0;
        CHECK(uclient_store(xe, &a, 0x800, 7, 0x77007700) == 0 && o && o[7] == 0x77007700 && a.d[7] == 0);
        CHECK(u_unbind(xe, a.xef, a.vm, L6_DATA, SZ_4K) == 0 && u_bind(xe, a.xef, a.vm, a.data, L6_DATA, SZ_4K) == 0);
        CHECK(os->stale_tlb_uses == 0);
    }

    /* a job on the copy engine, in a context of its own */
    {
        const u32 cq = u_queue_class(xe, a.xef, a.vm, DRM_XE_ENGINE_CLASS_COPY);
        const int bcs_runs = os->eng[MOCK_BCS].contexts_run;

        CHECK(cq != 0);
        cs = bb_sdi(a.bb + 0x300, L6_DATA + 36, 0xc0c0c0c0);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(u_exec(xe, a.xef, cq, L6_BATCH + 0xc00, 0, a.out) == 0 && u_wait(xe, a.xef, a.out, 1000000) == 0);
        CHECK(a.d[9] == 0xc0c0c0c0 && os->eng[MOCK_BCS].contexts_run == bcs_runs + 1);
        CHECK(u_queue_destroy(xe, a.xef, cq) == 0);
    }

    /* a batch that never ends, alone on the engine: nobody notices until somebody waits; then, when the job's time
       is up, the context is taken away, which costs the GuC an engine reset */
    {
        struct drm_xe_exec_queue_get_property gp = { .exec_queue_id = a.q };
        const int resets = os->engine_resets;

        cs = a.bb + 0x200;
        *cs++ = BB_START;
        *cs++ = lower_32_bits(L6_BATCH + 0x800);
        *cs++ = upper_32_bits(L6_BATCH + 0x800);
        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH + 0x800, 0, a.out) == 0);
        u_settle(os);
        CHECK(os->hangs == 1);
        /* a job behind it */
        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH + 0x400, 0, s2) == 0);
        CHECK(UCALL(a.xef, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, gp) == 0 && gp.value == 0);
        CHECK(u_wait(xe, a.xef, a.out, 5000) == -XE_ETIME && xe->client_bans == 0);     /* 5 of its 20 ms */
        /* waiting for it: after the job's time is up the wait ends, the fence having failed */
        CHECK(u_wait(xe, a.xef, a.out, 1000000) == 0);
        CHECK(xe->client_bans == 1 && os->errors_logged > 0 && os->engine_resets == resets + 1 && os->gt_resets == 0);
        CHECK(u_peek(xe, a.xef, s2) == 0);                      /* the job behind it failed with it */
        CHECK(UCALL(a.xef, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, gp) == 0 && gp.value == 1);
        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH + 0x400, 0, s2) == -XE_ECANCELED);
        {
            const struct xe_exec_queue *xq = xe_handle_lookup(&a.xef->queues, a.q);

            CHECK((xq->state & EXEC_QUEUE_STATE_BANNED) && !(xq->state & EXEC_QUEUE_STATE_REGISTERED) && !xq->pending);
            CHECK(xq->last && xq->last->error == -XE_ETIME && xq->last->signaled);
        }
        /* the other client was never involved, and the client itself goes on with a new context */
        CHECK(uclient_store(xe, &b, 0, 6, 0xb1b1b1b1) == 0 && b.d[6] == 0xb1b1b1b1);
        CHECK(u_queue_destroy(xe, a.xef, a.q) == 0);
        a.q = u_queue(xe, a.xef, a.vm);
        CHECK(a.q && uclient_store(xe, &a, 0, 8, 0x88008800) == 0 && a.d[8] == 0x88008800);
    }

    /* a batch that never ends while another context wants the engine: the GuC resets the engine under it, long
       before the job's time is up, and the other context's job runs */
    {
        const int resets = os->engine_resets, errors = os->errors_logged;

        cs = a.bb + 0x200;
        *cs++ = MI_ARB_ON_OFF | MI_ARB_DISABLE;
        *cs++ = BB_START;
        *cs++ = lower_32_bits(L6_BATCH + 0x804);
        *cs++ = upper_32_bits(L6_BATCH + 0x804);
        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH + 0x800, 0, a.out) == 0);
        CHECK(uclient_store(xe, &b, 0, 7, 0xb2b2b2b2) == 0 && b.d[7] == 0xb2b2b2b2);
        CHECK(os->engine_resets == resets + 1);
        /* the reset is found when somebody next looks at the context */
        CHECK(u_exec(xe, a.xef, a.q, L6_BATCH + 0x400, 0, s2) == -XE_ECANCELED);
        CHECK(xe->client_bans == 2 && os->errors_logged > errors && xe->guc.resets_seen >= 1 && os->gt_resets == 0);
        CHECK(u_peek(xe, a.xef, a.out) == 0);
        {
            const struct xe_exec_queue *xq = xe_handle_lookup(&a.xef->queues, a.q);

            CHECK(xq->last && xq->last->error == -XE_ECANCELED);
        }
        CHECK(u_queue_destroy(xe, a.xef, a.q) == 0);
        a.q = u_queue(xe, a.xef, a.vm);
        CHECK(a.q && uclient_store(xe, &a, 0, 8, 0x99009900) == 0 && a.d[8] == 0x99009900);
    }

    /* a batch at an address where nothing is, in an address space without scratch: a fault, and the context goes */
    {
        const u32 vm = u_vm(xe, b.xef, 0);
        const u32 fq = u_queue(xe, b.xef, vm);
        const int bans = (int)xe->client_bans;

        CHECK(vm && fq);
        CHECK(u_exec(xe, b.xef, fq, L6_HOLE, 0, b.out) == 0);
        CHECK(u_wait(xe, b.xef, b.out, 1000000) == 0 && (int)xe->client_bans == bans + 1);
        CHECK(xe->guc.cat_errors_seen == 1 && os->gt_resets == 0);
        CHECK(u_exec(xe, b.xef, fq, L6_HOLE, 0, b.out) == -XE_ECANCELED);
        /* its other context is untouched */
        CHECK(uclient_store(xe, &b, 0, 8, 0xb3b3b3b3) == 0 && b.d[8] == 0xb3b3b3b3);
    }

    /* destroying a context with a job still waiting on it: the job's fence finishes, failed */
    a.s[0] = 0;
    cs = bb_sema(a.bb, L6_SYNC, 1);
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0 && u_peek(xe, a.xef, a.out) == -XE_ETIME);
    CHECK(u_queue_destroy(xe, a.xef, a.q) == 0 && u_peek(xe, a.xef, a.out) == 0 && os->gt_resets == 0);
    a.q = u_queue(xe, a.xef, a.vm);

    /* a process that vanishes with a job waiting, its buffers mapped and bound: everything is taken back */
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);
    {
        const u32 tables = xe->pt_pool.tables;

        xe_file_close(xe, a.xef);
        CHECK(xe->nfiles == 1 && xe->pt_pool.tables < tables && os->user_maps_live == 3 && os->gt_resets == 0);
        CHECK(uclient_store(xe, &b, 0, 9, 0xb4b4b4b4) == 0 && b.d[9] == 0xb4b4b4b4);
    }
    xe_file_close(xe, b.xef);
    CHECK(xe->nfiles == 0 && xe->user_queues == 0 && !xe->user_fw_held && xe->bos_live == 2 && xe->pt_pool.tables == 1);
    CHECK(xe->guc.submission_state.queues == 1 && mock_registered_contexts(os) == 1 && os->user_maps_live == 0);
    CHECK(xe->serving && !xe->wedged && os->gt_resets == 0);
    done6(os, xe);
}

/* A scripted client, for the failure sweeps: every call may fail; what matters is what is left afterwards. */
static u32 scripted_client(struct xe_device *xe, void *task)
{
    struct xe_file *xef = NULL;
    struct drm_xe_vm_bind_op ops[2];
    struct drm_xe_vm_bind bind;
    u32 vm, batch, data, out, q, *bb, ok = 0;
    volatile u32 *d;

    if (xe_file_open(xe, task, false, &xef))
        return 0;
    vm = u_vm(xe, xef, DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE);
    batch = U_VRAM(xe, xef, SZ_64K);
    data = U_SYS(xe, xef, SZ_4K);
    out = u_sync(xe, xef, 0);
    bb = u_map(xe, xef, batch);
    d = u_map(xe, xef, data);
    memset(ops, 0, sizeof(ops));
    ops[0] = (struct drm_xe_vm_bind_op){ .obj = batch, .addr = L6_BATCH, .range = SZ_64K };
    ops[1] = (struct drm_xe_vm_bind_op){ .obj = data, .addr = L6_DATA, .range = SZ_4K };
    bind = (struct drm_xe_vm_bind){ .vm_id = vm, .num_binds = 2, .vector_of_binds = UP(ops) };
    if (!UCALL(xef, DRM_IOCTL_XE_VM_BIND, bind))
        ok++;
    q = u_queue(xe, xef, vm);
    if (bb && d && q && ok) {
        u32 *cs = bb_sdi(bb, L6_DATA + 16, 0x5c5c5c5c);

        *cs++ = MI_BATCH_BUFFER_END;
        if (!u_exec(xe, xef, q, L6_BATCH, 0, out) && !u_wait(xe, xef, out, 200000) && d[4] == 0x5c5c5c5c)
            ok++;
    }
    /* some things given back by hand, the rest left to the close */
    u_unbind(xe, xef, vm, L6_DATA, SZ_4K);
    u_close(xe, xef, data);
    xe_file_close(xe, xef);
    return ok;
}

static void test_client_robustness(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient a, b;
    int n, worked = 0, failed = 0, heap;
    u32 *cs;

    /* the driver's own memory runs out at any point of a client's life, or the process's memory cannot be read */
    os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64 }, 0);
    if (!os)
        return;
    CHECK(scripted_client(xe, T1) == 2);
    heap = os->heap_live;
    for (n = 0; n < 120; n++) {
        const int total = os->heap_allocs;
        u32 ok;

        os->heap_fail_after = total + n;
        ok = scripted_client(xe, T1);
        os->heap_fail_after = -1;
        if (ok == 2)
            worked++;
        else
            failed++;
        CHECK(os->heap_live == heap && xe->nfiles == 0 && xe->bos_live == 2 && xe->user_queues == 0);
        CHECK(xe->pt_pool.tables == 1 && xe->vram_mgr.live == 3 && xe->guc.submission_state.queues == 1);
        CHECK(os->user_maps_live == 0 && os->gt_resets == 0 && !xe->wedged && xe->sysmem_user_bytes == 0);
        if (os->heap_allocs - total < n)
            break;                      /* the script needs fewer allocations than that: nothing failed */
    }
    if (g_verbose || !(failed >= 20 && worked >= 1 && n < 120))
        printf("    heap sweep: %d failed, %d worked, stopped at %d\n", failed, worked, n);
    CHECK(failed >= 20 && worked >= 1 && n < 120);
    for (n = 0, worked = failed = 0; n < 40; n++) {
        const int copies = os->user_copies_in + os->user_copies_out;
        u32 ok;

        os->user_fault_after = n;
        ok = scripted_client(xe, T1);
        os->user_fault_after = -1;
        if (ok == 2)
            worked++;
        else
            failed++;
        CHECK(os->heap_live == heap && xe->nfiles == 0 && xe->bos_live == 2 && xe->user_queues == 0);
        CHECK(xe->guc.submission_state.queues == 1 && os->user_maps_live == 0 && !xe->wedged);
        if (os->user_copies_in + os->user_copies_out - copies < n)
            break;
    }
    CHECK(failed >= 4 && worked >= 1 && n < 40);
    for (n = 0, worked = failed = 0; n < 40; n++) {
        const int total = os->dma_allocs;
        u32 ok;

        os->dma_fail_after = total + n;
        ok = scripted_client(xe, T1);
        os->dma_fail_after = -1;
        if (ok == 2)
            worked++;
        else
            failed++;
        CHECK(os->heap_live == heap && xe->nfiles == 0 && xe->bos_live == 2 && xe->user_queues == 0);
        CHECK(xe->guc.submission_state.queues == 1 && os->gt_resets == 0 && !xe->wedged && os->dma_live > 0);
        if (os->dma_allocs - total < n)
            break;
    }
    if (g_verbose || !(failed >= 2 && worked >= 1 && n < 40))
        printf("    dma sweep: %d failed, %d worked, stopped at %d\n", failed, worked, n);
    CHECK(failed >= 2 && worked >= 1 && n < 40);
    CHECK(os->errors_logged == 0 || os->errors_logged > 0);    /* refusals may be logged; nothing may be leaked */
    CHECK(xe->serving && scripted_client(xe, T2) == 2);
    done6(os, xe);

    /* the GuC stops answering while a context is taken back: the GT is reset, and every client learns of it */
    os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64 }, 0);
    if (!os)
        return;
    if (!uclient_open(xe, &a, T1, false) || !uclient_open(xe, &b, T2, false))
        return;
    CHECK(uclient_store(xe, &a, 0, 1, 0xa1a1a1a1) == 0 && uclient_store(xe, &b, 0, 1, 0xb1b1b1b1) == 0);
    /* b has a job waiting when it happens */
    b.s[0] = 0;
    cs = bb_sema(b.bb, L6_SYNC, 1);
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(u_exec(xe, b.xef, b.q, L6_BATCH, 0, b.out) == 0 && u_peek(xe, b.xef, b.out) == -XE_ETIME);
    os->ct_drop_replies = true;
    CHECK(u_queue_destroy(xe, a.xef, a.q) == 0);
    CHECK(xe->wedged && !xe->serving && os->gt_resets == 1 && os->errors_logged > 0);
    os->ct_drop_replies = false;
    {
        struct drm_arcxe_info info;
        struct drm_xe_exec_queue_get_property gp = { .exec_queue_id = b.q };
        struct xe_file *late = NULL;

        /* b's job is over, failed; its context is of no more use; nothing new can be started */
        CHECK(u_peek(xe, b.xef, b.out) == 0);
        CHECK(UCALL(b.xef, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, gp) == 0 && gp.value == 1);
        CHECK(u_exec(xe, b.xef, b.q, L6_BATCH, 0, b.out) == -XE_ECANCELED);
        CHECK(!U_SYS(xe, b.xef, SZ_4K) && g_uerr == -XE_ECANCELED);
        CHECK(!u_vm(xe, a.xef, 0) && g_uerr == -XE_ECANCELED);
        CHECK(u_bind(xe, a.xef, a.vm, a.data, L6_HOLE, SZ_4K) == -XE_ECANCELED);
        CHECK(UCALL(a.xef, DRM_IOCTL_ARCXE_INFO, info) == 0 && (info.flags & DRM_ARCXE_INFO_FLAG_WEDGED));
        CHECK(xe_file_open(xe, T1, false, &late) == -XE_ENODEV && !arcxe_core_serving(xe));
        /* but everything can be given back */
        CHECK(u_queue_destroy(xe, b.xef, b.q) == 0 && u_unmap(xe, b.xef, (void *)b.d) == 0);
        CHECK(u_close(xe, b.xef, b.data) == 0);
        {
            struct drm_xe_vm_destroy d = { .vm_id = b.vm };
            struct drm_syncobj_destroy sd = { .handle = b.out };

            CHECK(UCALL(b.xef, DRM_IOCTL_XE_VM_DESTROY, d) == 0 && UCALL(b.xef, DRM_IOCTL_SYNCOBJ_DESTROY, sd) == 0);
        }
    }
    xe_file_close(xe, a.xef);
    xe_file_close(xe, b.xef);
    CHECK(xe->nfiles == 0 && xe->user_queues == 0 && os->user_maps_live == 0 && os->gt_resets == 1);
    done6(os, xe);

    /* the GuC refuses a request made for a client: the same end */
    os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64 }, 0);
    if (!os)
        return;
    if (!uclient_open(xe, &a, T1, false))
        return;
    os->guc_refuse_register = true;
    cs = bb_sdi(a.bb, L6_DATA, 1);
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(u_exec(xe, a.xef, a.q, L6_BATCH, 0, a.out) == 0);         /* the refusal comes later */
    CHECK(u_wait(xe, a.xef, a.out, 100000) == 0 && xe->wedged && os->gt_resets == 1 && a.d[0] == 0);
    xe_file_close(xe, a.xef);
    done6(os, xe);

    /* a device removed under its clients (the kext being unloaded) takes them along */
    os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64 }, 0);
    if (!os)
        return;
    if (!uclient_open(xe, &a, T1, false) || !uclient_open(xe, &b, T2, true))
        return;
    CHECK(uclient_store(xe, &a, 0, 1, 0xa1a1a1a1) == 0);
    done6(os, xe);
}

/* Level 6 with the real GuC firmware file's header and sizes: the ADS, with the golden contexts in it, must fit. */
static void test_real_firmware_level6(const char *path)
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
    mock_set_hwconfig(os, a750_hwconfig, ARRAY_SIZE(a750_hwconfig));
    mock_set_firmware(os, data, (size_t)len);
    xe_device_init(xe, os, XE_LEVEL_CLIENT);
    CHECK(xe_device_probe(xe) == 0);
    if (brought_up(os, xe, XE_STAGE_CLIENT_CLOSE)) {
        check_client_run(os, xe, true);
        CHECK(xe->guc.ads_layout.total <= xe->guc.ads.npages * XE_PAGE_SIZE);
        if (uclient_open(xe, &c, T1, false)) {
            CHECK(uclient_store(xe, &c, 0, 3, 0x1234abcd) == 0 && c.d[3] == 0x1234abcd);
            xe_file_close(xe, c.xef);
        }
        done6(os, xe);
    }
    free(data);
}
