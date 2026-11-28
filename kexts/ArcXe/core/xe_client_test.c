// SPDX-License-Identifier: MIT
/*
 * Level 6's test of the client interface, on the card, before any process is let in.
 *
 * Two clients are opened inside the driver and make the calls a process would make, through the same entry point
 * (xe_file_ioctl) with the same structures; only the addresses they pass for lists are the kernel's own. The
 * stages:
 *   client-open       both clients open; every device query is asked and compared with what the driver knows
 *   client-exec       client A makes three buffers (two in video memory, one of them where the CPU cannot reach
 *                     when BAR 2 is small), an address space, a context on the render engine and sync objects;
 *                     binds with one call; runs a batch that writes through all three and loads a register of its
 *                     context; runs a second one that waits for the first
 *   client-isolation  client B, with its own address space and context, runs a batch that reads the address A's
 *                     buffer is at and the register A loaded: it must find neither. A then runs again and must
 *                     find both as it left them: the hardware saved and restored its context around B's.
 *   client-close      both clients are closed without having destroyed anything; everything they held must be
 *                     back. The device then serves processes.
 *
 * This is ArcXe's own; nothing in Linux corresponds to it (its selftests are the nearest thing).
 *
 * Level 7's last stage, irq-client, is at the end of this file: one more client, whose waits sleep.
 */
#include <string.h>

#include "xe_core.h"
#include "arcxe_uapi.h"
#include "regs/xe_engine_regs.h"
#include "instructions/xe_mi_commands.h"
#include "xe_client_test.h"

enum {
    CV_TARGET = 0,      /* A stores it into its hidden buffer, copies it out */
    CV_DIRECT,          /* A stores it straight into its result page */
    CV_SECRET_A,        /* A loads it into CS_GPR0 */
    CV_SECOND,          /* A's second job */
    CV_SECRET_B,        /* B loads it into CS_GPR0 */
    CV_JUNK,            /* B stores it at the address of A's buffer, where B has nothing */
};

static u32 ct_value(const struct xe_clienttest *t, unsigned int which)
{
    return 0x40000000u | ((t->seed & 0xfffff) << 8) | (which + 1);
}

int ct_call(struct xe_device *xe, struct xe_file *xef, unsigned long request, void *arg, u32 size)
{
    xe->clienttest.calls++;
    return xe_file_ioctl(xe, xef, ARCXE_NR(request), arg, size);
}

/* Waits for a sync object the way a process does: the call, again and again, until it stops saying "not yet". */
int ct_wait(struct xe_device *xe, struct xe_file *xef, u32 handle, u32 *us)
{
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : CLIENT_TIMEOUT_MS;
    const u64 start = xe_os_time_us();
    struct drm_syncobj_wait w;
    int ret;

    memset(&w, 0, sizeof(w));
    w.handles = UPTR(&handle);
    w.count_handles = 1;
    w.timeout_nsec = (s64)((start + (u64)timeout_ms * 1000) * 1000);
    for (;;) {
        ret = CALL(xef, DRM_IOCTL_SYNCOBJ_WAIT, w);
        if (ret != -XE_EAGAIN)
            break;
        xe_file_wait_again(xe, CLIENT_WAIT_SLICE_US);
    }
    if (us)
        *us = (u32)(xe_os_time_us() - start);
    return ret;
}

void xe_client_test_abort(struct xe_device *xe)
{
    struct xe_clienttest *t = &xe->clienttest;

    xe_file_close(xe, t->b);
    xe_file_close(xe, t->a);
    t->a = t->b = NULL;
}

static int ct_fail(struct xe_device *xe, int ret)
{
    xe_client_test_abort(xe);
    return ret ? ret : -XE_EIO;
}

/* --- stage client-open -------------------------------------------------------------------------------------- */

/* Asks one query the way user space does: first for its size, then for the data. */
static int ct_query(struct xe_device *xe, struct xe_file *xef, u32 which, void *buf, u32 cap, u32 *size)
{
    struct drm_xe_device_query q;
    int ret;

    memset(&q, 0, sizeof(q));
    q.query = which;
    ret = CALL(xef, DRM_IOCTL_XE_DEVICE_QUERY, q);
    if (ret)
        return ret;
    *size = q.size;
    if (!q.size || q.size > cap)
        return -XE_E2BIG;
    q.data = UPTR(buf);
    return CALL(xef, DRM_IOCTL_XE_DEVICE_QUERY, q);
}

int xe_gt_client_open(struct xe_device *xe)
{
    struct xe_clienttest *t = &xe->clienttest;
    union {
        u64 words[64];
        struct drm_xe_query_engines engines;
        struct drm_xe_query_mem_regions regions;
        struct drm_xe_query_config config;
        struct drm_xe_query_gt_list gts;
        struct drm_xe_query_uc_fw_version fw;
        u8 bytes[512];
    } u;
    struct drm_arcxe_info info;
    u32 size = 0, i, ok = 0;
    int ret;

    memset(t, 0, sizeof(*t));
    t->seed = ((u32)xe_os_time_us() & 0x000fffffu) | 1;
    t->base_bos = xe->bos_live;
    t->base_guc_ids = xe->guc.submission_state.queues;
    t->base_tables = xe->pt_pool.tables;
    t->base_allocs = xe->vram_mgr.live;
    t->base_vram_avail = xe->vram_mgr.avail;
    xe->ct_failures_seen = xe->guc.ct.fast_req_failures;

    xe_os_checkpoint(xe->os, "client-open: two clients, and the device queries");
    ret = xe_file_open(xe, NULL, true, &t->a);
    if (!ret)
        ret = xe_file_open(xe, NULL, false, &t->b);
    if (ret) {
        xe_err(xe, "a client could not be opened inside the driver (error %d)", -ret);
        return ct_fail(xe, ret);
    }

    memset(&u, 0, sizeof(u));
    ret = ct_query(xe, t->a, DRM_XE_DEVICE_QUERY_CONFIG, &u, sizeof(u), &size);
    if (!ret && u.config.num_params == DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY + 1 &&
        u.config.info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID] == (xe->devid | ((u32)xe->revid << 16)) &&
        (u.config.info[DRM_XE_QUERY_CONFIG_FLAGS] & DRM_XE_QUERY_CONFIG_FLAG_HAS_VRAM) &&
        u.config.info[DRM_XE_QUERY_CONFIG_MIN_ALIGNMENT] == SZ_64K && u.config.info[DRM_XE_QUERY_CONFIG_VA_BITS] == 48)
        ok |= BIT(DRM_XE_DEVICE_QUERY_CONFIG);

    memset(&u, 0, sizeof(u));
    ret = ct_query(xe, t->a, DRM_XE_DEVICE_QUERY_MEM_REGIONS, &u, sizeof(u), &size);
    if (!ret && u.regions.num_mem_regions == 2 &&
        u.regions.mem_regions[0].mem_class == DRM_XE_MEM_REGION_CLASS_SYSMEM &&
        u.regions.mem_regions[1].mem_class == DRM_XE_MEM_REGION_CLASS_VRAM &&
        u.regions.mem_regions[1].instance == 1 && u.regions.mem_regions[1].min_page_size == SZ_64K &&
        u.regions.mem_regions[1].total_size == xe->vram_mgr.size &&
        u.regions.mem_regions[1].cpu_visible_size == xe->vram_mgr.visible_size &&
        u.regions.mem_regions[1].used == xe->vram_mgr.size - xe->vram_mgr.avail)
        ok |= BIT(DRM_XE_DEVICE_QUERY_MEM_REGIONS);

    memset(&u, 0, sizeof(u));
    ret = ct_query(xe, t->a, DRM_XE_DEVICE_QUERY_ENGINES, &u, sizeof(u), &size);
    if (!ret && u.engines.num_engines == 2 &&
        u.engines.engines[0].instance.engine_class == DRM_XE_ENGINE_CLASS_RENDER &&
        u.engines.engines[1].instance.engine_class == DRM_XE_ENGINE_CLASS_COPY)
        ok |= BIT(DRM_XE_DEVICE_QUERY_ENGINES);

    memset(&u, 0, sizeof(u));
    ret = ct_query(xe, t->a, DRM_XE_DEVICE_QUERY_GT_LIST, &u, sizeof(u), &size);
    if (!ret && u.gts.num_gt == 1 && u.gts.gt_list[0].type == DRM_XE_QUERY_GT_TYPE_MAIN &&
        u.gts.gt_list[0].reference_clock == xe->gt.reference_clock && xe->gt.reference_clock &&
        u.gts.gt_list[0].near_mem_regions == BIT(1))
        ok |= BIT(DRM_XE_DEVICE_QUERY_GT_LIST);

    memset(&u, 0, sizeof(u));
    ret = ct_query(xe, t->a, DRM_XE_DEVICE_QUERY_GT_TOPOLOGY, &u, sizeof(u), &size);
    if (!ret && size == 80) {
        const struct drm_xe_query_topology_mask *m = (const void *)u.bytes;
        u32 dss = 0;

        memcpy(&dss, m->mask, sizeof(dss));
        if (m->type == DRM_XE_TOPO_DSS_GEOMETRY && m->num_bytes == 16 && dss == xe->gt.g_dss_mask)
            ok |= BIT(DRM_XE_DEVICE_QUERY_GT_TOPOLOGY);
    }

    /* the hwconfig table is large: only its size is asked for, and the first bytes are fetched into a small buffer */
    {
        struct drm_xe_device_query q;

        memset(&q, 0, sizeof(q));
        q.query = DRM_XE_DEVICE_QUERY_HWCONFIG;
        ret = CALL(t->a, DRM_IOCTL_XE_DEVICE_QUERY, q);
        if (!ret && q.size == xe->guc.hwconfig_size && q.size)
            ok |= BIT(DRM_XE_DEVICE_QUERY_HWCONFIG);
    }

    memset(&u, 0, sizeof(u));
    {
        struct drm_xe_device_query q;

        memset(&q, 0, sizeof(q));
        q.query = DRM_XE_DEVICE_QUERY_UC_FW_VERSION;
        q.size = sizeof(u.fw);
        q.data = UPTR(&u.fw);
        u.fw.uc_type = XE_QUERY_UC_TYPE_GUC_SUBMISSION;
        ret = CALL(t->a, DRM_IOCTL_XE_DEVICE_QUERY, q);
        if (!ret && u.fw.major_ver == xe->guc.fw.compat.major && u.fw.minor_ver == xe->guc.fw.compat.minor)
            ok |= BIT(DRM_XE_DEVICE_QUERY_UC_FW_VERSION);
    }

    t->queries_ok = ok;
    for (i = 0; i <= DRM_XE_DEVICE_QUERY_UC_FW_VERSION; i++) {
        if (i == DRM_XE_DEVICE_QUERY_ENGINE_CYCLES || (ok & BIT(i)))
            continue;
        xe_err(xe, "device query %u did not answer what the driver knows of the device", i);
        return ct_fail(xe, -XE_EIO);
    }

    memset(&info, 0, sizeof(info));
    ret = CALL(t->b, DRM_IOCTL_ARCXE_INFO, info);
    if (ret || info.uapi_version != ARCXE_UAPI_VERSION || info.clients != 2 ||
        (info.flags & DRM_ARCXE_INFO_FLAG_ADMIN)) {
        xe_err(xe, "the driver's own information call answered wrongly (error %d, %u clients, flags %#x)", -ret,
               info.clients, info.flags);
        return ct_fail(xe, ret);
    }

    t->open_ok = true;
    xe_info(xe, "two clients open inside the driver; device queries answered: config, memory regions (%llu MiB of "
            "video memory, %llu MiB of it reachable), engines (render, copy), GT list (timestamps at %u Hz), "
            "topology, hwconfig (%u bytes), GuC interface %u.%u", (unsigned long long)(xe->vram_mgr.size >> 20),
            (unsigned long long)(xe->vram_mgr.visible_size >> 20), xe->gt.reference_clock, xe->guc.hwconfig_size,
            xe->guc.fw.compat.major, xe->guc.fw.compat.minor);
    return 0;
}

/* --- a client's objects ------------------------------------------------------------------------------------- */

int ct_gem(struct xe_device *xe, struct xe_file *xef, u64 size, bool vram, bool visible, u32 *handle)
{
    struct drm_xe_gem_create c;
    int ret;

    memset(&c, 0, sizeof(c));
    c.size = size;
    c.placement = vram ? BIT(1) : BIT(0);
    c.flags = visible ? DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM : 0;
    c.cpu_caching = vram ? DRM_XE_GEM_CPU_CACHING_WC : DRM_XE_GEM_CPU_CACHING_WB;
    ret = CALL(xef, DRM_IOCTL_XE_GEM_CREATE, c);
    *handle = c.handle;
    return ret;
}

int ct_syncobj(struct xe_device *xe, struct xe_file *xef, u32 *handle)
{
    struct drm_syncobj_create c;
    int ret;

    memset(&c, 0, sizeof(c));
    ret = CALL(xef, DRM_IOCTL_SYNCOBJ_CREATE, c);
    *handle = c.handle;
    return ret;
}

int ct_vm_and_queue(struct xe_device *xe, struct xe_file *xef, bool with_queue, u32 *vm, u32 *q)
{
    struct drm_xe_engine_class_instance eci = { .engine_class = DRM_XE_ENGINE_CLASS_RENDER };
    struct drm_xe_exec_queue_create qc;
    int ret = 0;

    if (!with_queue) {
        struct drm_xe_vm_create vc;

        memset(&vc, 0, sizeof(vc));
        vc.flags = DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE;
        ret = CALL(xef, DRM_IOCTL_XE_VM_CREATE, vc);
        *vm = vc.vm_id;
        return ret;
    }
    memset(&qc, 0, sizeof(qc));
    qc.width = 1;
    qc.num_placements = 1;
    qc.vm_id = *vm;
    qc.instances = UPTR(&eci);
    ret = CALL(xef, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc);
    *q = qc.exec_queue_id;
    return ret;
}

/* A context on the first engine of a class (ct_vm_and_queue makes one on the render engine). */
int ct_queue_class(struct xe_device *xe, struct xe_file *xef, u32 vm, u16 engine_class, u32 *q)
{
    struct drm_xe_engine_class_instance eci = { .engine_class = engine_class };
    struct drm_xe_exec_queue_create qc;
    int ret;

    memset(&qc, 0, sizeof(qc));
    qc.width = 1;
    qc.num_placements = 1;
    qc.vm_id = vm;
    qc.instances = UPTR(&eci);
    ret = CALL(xef, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc);
    *q = qc.exec_queue_id;
    return ret;
}

void ct_bind_op(struct drm_xe_vm_bind_op *op, u32 obj, u64 addr, u64 range)
{
    memset(op, 0, sizeof(*op));
    op->obj = obj;
    op->addr = addr;
    op->range = range;
    op->op = DRM_XE_VM_BIND_OP_MAP;
}

/* Runs the batch at addr in the client's queue, with an optional sync object to wait for first, and waits. */
int ct_run(struct xe_device *xe, struct xe_file *xef, u32 q, u64 addr, u32 in_sync, u32 out_sync,
                  const char *what, u32 *us)
{
    struct xe_clienttest *t = &xe->clienttest;
    struct drm_xe_sync syncs[2];
    struct drm_xe_exec e;
    u32 n = 0;
    int ret;

    memset(syncs, 0, sizeof(syncs));
    if (in_sync) {
        syncs[n].type = DRM_XE_SYNC_TYPE_SYNCOBJ;
        syncs[n++].handle = in_sync;
    }
    syncs[n].type = DRM_XE_SYNC_TYPE_SYNCOBJ;
    syncs[n].flags = DRM_XE_SYNC_FLAG_SIGNAL;
    syncs[n++].handle = out_sync;

    memset(&e, 0, sizeof(e));
    e.exec_queue_id = q;
    e.num_syncs = n;
    e.syncs = UPTR(syncs);
    e.address = addr;
    e.num_batch_buffer = 1;
    while ((ret = CALL(xef, DRM_IOCTL_XE_EXEC, e)) == -XE_EAGAIN)
        xe_file_wait_again(xe, CLIENT_WAIT_SLICE_US);
    if (!ret)
        ret = ct_wait(xe, xef, out_sync, us);
    if (!ret) {
        /* a sync object is signalled by a job that failed too: whether it did is asked of the context */
        struct drm_xe_exec_queue_get_property prop;

        memset(&prop, 0, sizeof(prop));
        prop.exec_queue_id = q;
        prop.property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN;
        ret = CALL(xef, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, prop);
        if (!ret && prop.value)
            ret = -XE_ECANCELED;
    }
    if (ret) {
        const struct xe_exec_queue *xq = xe_handle_lookup(&xef->queues, q);

        xe_err(xe, "%s: the job did not finish (error %d)%s", what, -ret,
               ret == -XE_ETIME ? ": the sync object it was to signal never was" :
               ret == -XE_ECANCELED ? ": its context was taken away" : "");
        if (xq)
            xe_gt_job_log_state(xe, xq, what);
        return ret;
    }
    t->jobs++;
    return 0;
}

static void ct_check(struct xe_device *xe, unsigned int slot, u32 want, u32 got, const char *what)
{
    struct xe_clienttest *t = &xe->clienttest;

    t->expect[slot] = want;
    t->got[slot] = got;
    t->checks++;
    if (want != got) {
        t->mismatches++;
        xe_err(xe, "%s: found %#x, expected %#x", what, got, want);
    }
}

volatile u32 *ct_bo_cpu(struct xe_device *xe, struct xe_file *xef, u32 handle)
{
    struct xe_bo *bo = xe_handle_lookup(&xef->bos, handle);
    void *cpu = NULL;

    if (!bo)
        return NULL;
    if (!xe_bo_is_vram(bo))
        return bo->vaddr;
    /* the view is left open: it goes with the buffer */
    if (bo->vaddr)
        return bo->vaddr;
    return xe_bo_vmap(xe, bo, &cpu) ? NULL : cpu;
}

/* --- stage client-exec -------------------------------------------------------------------------------------- */

int xe_gt_client_exec(struct xe_device *xe)
{
    struct xe_clienttest *t = &xe->clienttest;
    const u32 gpr = CS_GPR0(xe->gt.hw_engines[XE_HW_ENGINE_RCS0].mmio_base);
    struct drm_xe_exec_queue_get_property prop;
    struct drm_xe_vm_bind_op ops[3];
    struct drm_xe_sync bind_sync;
    struct drm_xe_vm_bind bind;
    struct drm_xe_exec e;
    volatile u32 *batch, *result;
    const struct xe_bo *target;
    struct ct_bb bb;
    int ret;

    if (!t->a || !t->b)
        return -XE_ENODEV;
    t->batch_addr = CT_BATCH_ADDR;
    t->target_addr = CT_TARGET_ADDR;
    t->result_addr = CT_RESULT_ADDR;

    xe_os_checkpoint(xe->os, "client-exec: buffers (the one in video memory is cleared by the copy engine)");
    ret = ct_vm_and_queue(xe, t->a, false, &t->a_vm, NULL);
    if (!ret)
        ret = ct_gem(xe, t->a, SZ_64K, true, true, &t->a_batch);
    if (!ret)
        ret = ct_gem(xe, t->a, SZ_64K, true, false, &t->a_target);
    if (!ret)
        ret = ct_gem(xe, t->a, SZ_4K, false, false, &t->a_result);
    if (!ret)
        ret = ct_syncobj(xe, t->a, &t->a_sync[0]);
    if (!ret)
        ret = ct_syncobj(xe, t->a, &t->a_sync[1]);
    if (ret) {
        xe_err(xe, "client A could not make its address space, buffers and sync objects (error %d)", -ret);
        return ct_fail(xe, ret);
    }
    target = xe_handle_lookup(&t->a->bos, t->a_target);
    t->target_beyond_bar = !xe_bo_cpu_visible(xe, target);

    xe_os_checkpoint(xe->os, "client-exec: three mappings in one bind call, and a context");
    ct_bind_op(&ops[0], t->a_batch, t->batch_addr, SZ_64K);
    ct_bind_op(&ops[1], t->a_target, t->target_addr, SZ_64K);
    ct_bind_op(&ops[2], t->a_result, t->result_addr, SZ_4K);
    memset(&bind_sync, 0, sizeof(bind_sync));
    bind_sync.type = DRM_XE_SYNC_TYPE_SYNCOBJ;
    bind_sync.flags = DRM_XE_SYNC_FLAG_SIGNAL;
    bind_sync.handle = t->a_sync[0];
    memset(&bind, 0, sizeof(bind));
    bind.vm_id = t->a_vm;
    bind.num_binds = 3;
    bind.vector_of_binds = UPTR(ops);
    bind.num_syncs = 1;
    bind.syncs = UPTR(&bind_sync);
    ret = CALL(t->a, DRM_IOCTL_XE_VM_BIND, bind);
    if (!ret)
        ret = ct_wait(xe, t->a, t->a_sync[0], NULL);        /* a bind is done when the call returns */
    if (!ret)
        ret = ct_vm_and_queue(xe, t->a, true, &t->a_vm, &t->a_q);
    if (ret) {
        xe_err(xe, "client A could not map its buffers and make a context (error %d)", -ret);
        return ct_fail(xe, ret);
    }

    batch = ct_bo_cpu(xe, t->a, t->a_batch);
    result = ct_bo_cpu(xe, t->a, t->a_result);
    if (!batch || !result) {
        xe_err(xe, "the driver could not look into client A's batch and result buffers");
        return ct_fail(xe, -XE_ENOMEM);
    }
    if (batch[0] || batch[1] || batch[0x100]) {
        xe_err(xe, "client A's new buffer in video memory does not read as zero: %#x %#x", batch[0], batch[1]);
        return ct_fail(xe, -XE_EIO);
    }

    /* first job: into the hidden buffer and back out, straight into the result, and a register of the context */
    bb.cs = batch;
    bb.len = 0;
    ct_sdi(&bb, t->target_addr + CT_TARGET_OFS, ct_value(t, CV_TARGET));
    ct_copy(&bb, t->result_addr + 0, t->target_addr + CT_TARGET_OFS);
    ct_sdi(&bb, t->result_addr + 4, ct_value(t, CV_DIRECT));
    ct_lri(&bb, gpr, ct_value(t, CV_SECRET_A));
    ct_srm(&bb, gpr, t->result_addr + 8);
    ct_emit(&bb, MI_BATCH_BUFFER_END);
    /* second job, further on in the same buffer */
    bb.cs = batch + 0x100;
    bb.len = 0;
    ct_sdi(&bb, t->result_addr + 12, ct_value(t, CV_SECOND));
    ct_emit(&bb, MI_BATCH_BUFFER_END);

    xe_os_checkpoint(xe->os, "client-exec: first job (exec call, then waiting on its sync object)");
    ret = ct_run(xe, t->a, t->a_q, t->batch_addr, 0, t->a_sync[1], "client A's first job", &t->exec_us[0]);
    if (ret)
        return ct_fail(xe, ret);
    ct_check(xe, 0, ct_value(t, CV_TARGET), result[0], "what the batch stored beyond the CPU's reach and copied out");
    ct_check(xe, 1, ct_value(t, CV_DIRECT), result[1], "what the batch stored into system memory");
    t->regs_checked = result[2] == ct_value(t, CV_SECRET_A);
    if (!t->regs_checked)
        xe_info(xe, "the card did not let the batch load and read back CS_GPR0 (it read %#x): whether one context "
                "sees another's registers cannot be checked", result[2]);

    xe_os_checkpoint(xe->os, "client-exec: second job, made to wait for the first");
    ret = ct_run(xe, t->a, t->a_q, t->batch_addr + 0x400, t->a_sync[1], t->a_sync[0], "client A's second job",
                 &t->exec_us[1]);
    if (ret)
        return ct_fail(xe, ret);
    ct_check(xe, 2, ct_value(t, CV_SECOND), result[3], "what the second job stored");

    /* an exec without a batch hands out the fence of the last job, which has finished */
    memset(&bind_sync, 0, sizeof(bind_sync));
    bind_sync.type = DRM_XE_SYNC_TYPE_SYNCOBJ;
    bind_sync.flags = DRM_XE_SYNC_FLAG_SIGNAL;
    bind_sync.handle = t->a_sync[1];
    memset(&e, 0, sizeof(e));
    e.exec_queue_id = t->a_q;
    e.num_syncs = 1;
    e.syncs = UPTR(&bind_sync);
    ret = CALL(t->a, DRM_IOCTL_XE_EXEC, e);
    if (!ret)
        ret = ct_wait(xe, t->a, t->a_sync[1], NULL);
    memset(&prop, 0, sizeof(prop));
    prop.exec_queue_id = t->a_q;
    prop.property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN;
    if (!ret)
        ret = CALL(t->a, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, prop);
    if (ret || prop.value) {
        xe_err(xe, "after two jobs client A's context is %s (error %d)", prop.value ? "banned" : "not answering",
               -ret);
        return ct_fail(xe, ret);
    }
    if (t->mismatches)
        return ct_fail(xe, -XE_EIO);

    t->exec_ok = true;
    xe_info(xe, "client A ran two jobs through the calls: buffers by handle (the hidden one at %#llx, %s), three "
            "mappings from one bind call, a context on the render engine (GuC ID %u), exec with sync objects; the "
            "jobs were found finished %u and %u us after their exec calls", (unsigned long long)target->vram_offset,
            t->target_beyond_bar ? "beyond BAR 2" : "within BAR 2",
            ((const struct xe_exec_queue *)xe_handle_lookup(&t->a->queues, t->a_q))->guc_id, t->exec_us[0],
            t->exec_us[1]);
    return 0;
}

/* --- stage client-isolation --------------------------------------------------------------------------------- */

int xe_gt_client_isolation(struct xe_device *xe)
{
    struct xe_clienttest *t = &xe->clienttest;
    const u32 gpr = CS_GPR0(xe->gt.hw_engines[XE_HW_ENGINE_RCS0].mmio_base);
    struct drm_xe_exec_queue_destroy qd;
    struct drm_syncobj_destroy sd;
    struct drm_xe_vm_destroy vd;
    struct drm_xe_vm_bind_op ops[2];
    struct drm_xe_vm_bind bind;
    struct drm_gem_close gc;
    volatile u32 *batch, *result, *a_batch, *a_result;
    struct ct_bb bb;
    int ret, r[4];

    if (!t->a || !t->b || !t->exec_ok)
        return -XE_ENODEV;

    /* B holds nothing yet: the numbers that are A's handles mean nothing to it */
    memset(&gc, 0, sizeof(gc));
    gc.handle = t->a_result;
    memset(&vd, 0, sizeof(vd));
    vd.vm_id = t->a_vm;
    memset(&qd, 0, sizeof(qd));
    qd.exec_queue_id = t->a_q;
    memset(&sd, 0, sizeof(sd));
    sd.handle = t->a_sync[1];
    r[0] = CALL(t->b, DRM_IOCTL_GEM_CLOSE, gc);
    r[1] = CALL(t->b, DRM_IOCTL_XE_VM_DESTROY, vd);
    r[2] = CALL(t->b, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, qd);
    r[3] = CALL(t->b, DRM_IOCTL_SYNCOBJ_DESTROY, sd);
    t->handles_isolated = r[0] == -XE_EINVAL && r[1] == -XE_ENOENT && r[2] == -XE_ENOENT && r[3] == -XE_EINVAL &&
                          xe_handle_lookup(&t->a->bos, t->a_result) && xe_handle_lookup(&t->a->vms, t->a_vm) &&
                          xe_handle_lookup(&t->a->queues, t->a_q) && xe_handle_lookup(&t->a->syncobjs, t->a_sync[1]);
    if (!t->handles_isolated) {
        xe_err(xe, "client B could act on client A's handles (the four calls returned %d %d %d %d)", r[0], r[1],
               r[2], r[3]);
        return ct_fail(xe, -XE_EIO);
    }

    xe_os_checkpoint(xe->os, "client-isolation: client B's own address space, buffers and context");
    ret = ct_vm_and_queue(xe, t->b, false, &t->b_vm, NULL);
    if (!ret)
        ret = ct_gem(xe, t->b, SZ_64K, true, true, &t->b_batch);
    if (!ret)
        ret = ct_gem(xe, t->b, SZ_4K, false, false, &t->b_result);
    if (!ret)
        ret = ct_syncobj(xe, t->b, &t->b_sync);
    if (!ret) {
        /* at the very addresses A uses; nothing where A has its hidden buffer */
        ct_bind_op(&ops[0], t->b_batch, t->batch_addr, SZ_64K);
        ct_bind_op(&ops[1], t->b_result, t->result_addr, SZ_4K);
        memset(&bind, 0, sizeof(bind));
        bind.vm_id = t->b_vm;
        bind.num_binds = 2;
        bind.vector_of_binds = UPTR(ops);
        ret = CALL(t->b, DRM_IOCTL_XE_VM_BIND, bind);
    }
    if (!ret)
        ret = ct_vm_and_queue(xe, t->b, true, &t->b_vm, &t->b_q);
    if (ret) {
        xe_err(xe, "client B could not set itself up (error %d)", -ret);
        return ct_fail(xe, ret);
    }
    batch = ct_bo_cpu(xe, t->b, t->b_batch);
    result = ct_bo_cpu(xe, t->b, t->b_result);
    a_batch = ct_bo_cpu(xe, t->a, t->a_batch);
    a_result = ct_bo_cpu(xe, t->a, t->a_result);
    if (!batch || !result || !a_batch || !a_result)
        return ct_fail(xe, -XE_ENOMEM);

    result[0] = 0xffffffffu;
    result[1] = 0xffffffffu;
    bb.cs = batch;
    bb.len = 0;
    ct_copy(&bb, t->result_addr + 0, t->target_addr + CT_TARGET_OFS);       /* where A's value is, in A's space */
    ct_sdi(&bb, t->target_addr + CT_TARGET_OFS, ct_value(t, CV_JUNK));
    ct_srm(&bb, gpr, t->result_addr + 4);                                   /* the register A loaded */
    ct_lri(&bb, gpr, ct_value(t, CV_SECRET_B));
    ct_srm(&bb, gpr, t->result_addr + 8);
    ct_emit(&bb, MI_BATCH_BUFFER_END);

    xe_os_checkpoint(xe->os, "client-isolation: client B's job reads A's address and A's register");
    ret = ct_run(xe, t->b, t->b_q, t->batch_addr, 0, t->b_sync, "client B's job", &t->exec_us[2]);
    if (ret)
        return ct_fail(xe, ret);
    ct_check(xe, 3, 0, result[0], "what client B read at the address of client A's buffer");
    t->mem_isolated = result[0] == 0;
    if (t->regs_checked) {
        t->regs_leaked = result[1] == ct_value(t, CV_SECRET_A);
        t->expect[4] = 0;
        t->got[4] = result[1];
        t->checks++;
        if (t->regs_leaked) {
            t->mismatches++;
            xe_err(xe, "client B's new context read %#x from CS_GPR0: the value client A's context had loaded%s",
                   result[1], xe->opt.client_empty_lrc ? " (client-empty-lrc: its context started from the empty "
                   "image, as the config asks)" : "");
        }
        ct_check(xe, 5, ct_value(t, CV_SECRET_B), result[2], "what client B loaded into CS_GPR0 itself");
    }

    /* A once more: its buffer and its register must be as it left them */
    a_result[4] = 0xffffffffu;
    a_result[5] = 0xffffffffu;
    bb.cs = a_batch + 0x200;
    bb.len = 0;
    ct_copy(&bb, t->result_addr + 16, t->target_addr + CT_TARGET_OFS);
    ct_srm(&bb, gpr, t->result_addr + 20);
    ct_emit(&bb, MI_BATCH_BUFFER_END);
    xe_os_checkpoint(xe->os, "client-isolation: client A again, after B had the engine");
    ret = ct_run(xe, t->a, t->a_q, t->batch_addr + 0x800, 0, t->a_sync[0], "client A's job after client B's",
                 &t->exec_us[3]);
    if (ret)
        return ct_fail(xe, ret);
    ct_check(xe, 6, ct_value(t, CV_TARGET), a_result[4], "client A's hidden buffer after client B wrote to its address");
    if (t->regs_checked)
        ct_check(xe, 7, ct_value(t, CV_SECRET_A), a_result[5],
                 "client A's CS_GPR0 after client B's context had the engine");
    if (t->mismatches)
        return ct_fail(xe, -XE_EIO);

    t->isolation_ok = true;
    xe_info(xe, "client B (GuC ID %u) found nothing of client A: A's handles mean nothing to it, the address of "
            "A's buffer read as zero and its store there went nowhere%s", ((const struct xe_exec_queue *)
            xe_handle_lookup(&t->b->queues, t->b_q))->guc_id, t->regs_checked ?
            ", and CS_GPR0 did not hold what A loaded; A's context came back with its register and its buffer as "
            "it left them" : "; registers could not be checked");
    return 0;
}

/* --- stage client-close ------------------------------------------------------------------------------------- */

int xe_gt_client_close(struct xe_device *xe)
{
    struct xe_clienttest *t = &xe->clienttest;
    const u32 ids_open = xe->guc.submission_state.queues;

    if (!t->a || !t->b || !t->isolation_ok)
        return -XE_ENODEV;
    /* neither has destroyed anything: closing must */
    xe_os_checkpoint(xe->os, "client-close: client B goes (its context is taken back from the GuC)");
    xe_file_close(xe, t->b);
    t->b = NULL;
    xe_os_checkpoint(xe->os, "client-close: client A goes");
    xe_file_close(xe, t->a);
    t->a = NULL;

    if (xe->wedged || xe->nfiles || xe->user_queues || xe->user_fw_held || xe->sysmem_user_bytes ||
        xe->bos_live != t->base_bos || xe->guc.submission_state.queues != t->base_guc_ids ||
        xe->pt_pool.tables != t->base_tables || xe->vram_mgr.live != t->base_allocs ||
        xe->vram_mgr.avail != t->base_vram_avail || !xe_ttm_vram_mgr_check(xe) ||
        xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_queues || xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_queues) {
        xe_err(xe, "closing the clients did not give everything back: %u clients, %u contexts, %u buffers (%u "
               "before), %u GuC IDs (%u), %u page tables (%u), %u allocations of video memory (%u), %llu KiB of it "
               "free (%llu), %llu bytes of system memory%s", xe->nfiles, xe->user_queues, xe->bos_live, t->base_bos,
               xe->guc.submission_state.queues, t->base_guc_ids, xe->pt_pool.tables, t->base_tables,
               xe->vram_mgr.live, t->base_allocs, (unsigned long long)(xe->vram_mgr.avail >> 10),
               (unsigned long long)(t->base_vram_avail >> 10), (unsigned long long)xe->sysmem_user_bytes,
               xe->wedged ? "; the device is wedged" : "");
        return -XE_EIO;
    }

    t->close_ok = true;
    /* processes are let in by the last stage of the level: this one, unless level 7's follow */
    xe->serving = !xe_irq_wanted(xe);
    xe_info(xe, "both clients closed without destroying anything, and everything is back: %u contexts taken back "
            "from the GuC, buffers, page tables and video memory as before; %u calls made, %u values checked. %s",
            ids_open - t->base_guc_ids, t->calls, t->checks, xe->serving ? "The device now serves processes" :
            "Before it serves processes, the card's interrupt is taken (level 7)");
    return 0;
}

/* --- level 7: stage irq-client ------------------------------------------------------------------------------ */


struct ct_word_wait {
    const volatile u32 *word;
    u32 value;
};

static bool ct_word_is(struct xe_device *xe, void *arg)
{
    const struct ct_word_wait *w = arg;

    (void)xe;
    return *w->word == w->value;
}

/* One exec call, not made again: the answer is what the test is after. */
int ct_exec_once(struct xe_device *xe, struct xe_file *xef, u32 q, u64 addr, u32 in_sync, u32 out_sync)
{
    struct drm_xe_sync syncs[2];
    struct drm_xe_exec e;
    u32 n = 0;

    memset(syncs, 0, sizeof(syncs));
    if (in_sync) {
        syncs[n].type = DRM_XE_SYNC_TYPE_SYNCOBJ;
        syncs[n++].handle = in_sync;
    }
    syncs[n].type = DRM_XE_SYNC_TYPE_SYNCOBJ;
    syncs[n].flags = DRM_XE_SYNC_FLAG_SIGNAL;
    syncs[n++].handle = out_sync;
    memset(&e, 0, sizeof(e));
    e.exec_queue_id = q;
    e.num_syncs = n;
    e.syncs = UPTR(syncs);
    e.address = addr;
    e.num_batch_buffer = 1;
    return CALL(xef, DRM_IOCTL_XE_EXEC, e);
}

/*
 * The waits of a client, with interrupts: a client inside the driver, through the calls a process makes.
 *   - a job, and the wait on its sync object: the call answers "not yet", the thread sleeps as the OS layer's
 *     would, and the job's user interrupt wakes it;
 *   - an exec that must wait: a job that stores, waits for the driver, and stores again is on the engine; a second
 *     job is told to wait for it, and its exec call answers "again". The driver lets the first job go on and
 *     sleeps: the first job's interrupt must wake it, and the exec must then be taken.
 * The client is closed without having destroyed anything, and everything must be back. Then processes are let in.
 */
int xe_gt_irq_client(struct xe_device *xe)
{
    struct xe_irqtest *t = &xe->irqtest;
    struct xe_clienttest *ctest = &xe->clienttest;
    struct xe_irq *irq = &xe->irq;
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : CLIENT_TIMEOUT_MS;
    const u32 calls0 = ctest->calls, jobs0 = ctest->jobs;
    const u32 base_bos = xe->bos_live, base_ids = xe->guc.submission_state.queues;
    const u32 base_tables = xe->pt_pool.tables, base_allocs = xe->vram_mgr.live;
    const u64 base_avail = xe->vram_mgr.avail;
    const u32 seed = (((u32)xe_os_time_us() & 0xfffffu) | 1) << 8;
    const u32 v[4] = { 0x70000001u | seed, 0x70000002u | seed, 0x70000003u | seed, 0x70000004u | seed };
    const struct xe_hw_engine *rcs = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
    struct drm_xe_exec_queue_get_property prop;
    struct drm_xe_vm_bind_op ops[2];
    struct drm_xe_vm_bind bind;
    u32 vm = 0, q = 0, h_batch = 0, h_data = 0, sync[3] = { 0, 0, 0 };
    u32 sleeps0, woken0, timeouts0, polled0, missed0, user0, k;
    volatile u32 *batch, *data;
    struct ct_word_wait at_wait;
    struct xe_file *xef = NULL;
    struct ct_bb bb;
    u64 start;
    int ret;

    if (!t->engine_ok || !xe_irq_armed(xe))
        return -XE_ENODEV;
    polled0 = irq->polled;
    missed0 = irq->missed;

    xe_os_checkpoint(xe->os, "irq-client: a client, its buffers, address space, context and sync objects");
    ret = xe_file_open(xe, NULL, false, &xef);
    if (ret) {
        xe_err(xe, "a client could not be opened inside the driver (error %d)", -ret);
        return xe_irq_test_fail(xe, ret);
    }
    t->xef = xef;
    ret = ct_vm_and_queue(xe, xef, false, &vm, NULL);
    if (!ret)
        ret = ct_gem(xe, xef, SZ_64K, true, true, &h_batch);
    if (!ret)
        ret = ct_gem(xe, xef, SZ_4K, false, false, &h_data);
    for (k = 0; k < 3 && !ret; k++)
        ret = ct_syncobj(xe, xef, &sync[k]);
    if (!ret) {
        ct_bind_op(&ops[0], h_batch, CT_BATCH_ADDR, SZ_64K);
        ct_bind_op(&ops[1], h_data, CT_RESULT_ADDR, SZ_4K);
        memset(&bind, 0, sizeof(bind));
        bind.vm_id = vm;
        bind.num_binds = 2;
        bind.vector_of_binds = UPTR(ops);
        ret = CALL(xef, DRM_IOCTL_XE_VM_BIND, bind);
    }
    if (!ret)
        ret = ct_vm_and_queue(xe, xef, true, &vm, &q);
    batch = ret ? NULL : ct_bo_cpu(xe, xef, h_batch);
    data = ret ? NULL : ct_bo_cpu(xe, xef, h_data);
    if (ret || !batch || !data) {
        xe_err(xe, "the client could not set itself up (error %d)", -ret);
        return xe_irq_test_fail(xe, ret ? ret : -XE_ENOMEM);
    }

    /* A: one store. B: a store, a wait for the driver, a store. C: one store. */
    bb.cs = batch;
    bb.len = 0;
    ct_sdi(&bb, CT_RESULT_ADDR + 0, v[0]);
    ct_emit(&bb, MI_BATCH_BUFFER_END);
    bb.cs = batch + 0x100;
    bb.len = 0;
    ct_sdi(&bb, CT_RESULT_ADDR + 4, v[1]);
    ct_emit(&bb, CT_SEMAPHORE_WAIT);
    ct_emit(&bb, CT_SEMA_GO);
    ct_emit(&bb, lower_32_bits(CT_RESULT_ADDR + CT_SEMA_OFS));
    ct_emit(&bb, upper_32_bits(CT_RESULT_ADDR + CT_SEMA_OFS));
    ct_sdi(&bb, CT_RESULT_ADDR + 8, v[2]);
    ct_emit(&bb, MI_BATCH_BUFFER_END);
    bb.cs = batch + 0x200;
    bb.len = 0;
    ct_sdi(&bb, CT_RESULT_ADDR + 12, v[3]);
    ct_emit(&bb, MI_BATCH_BUFFER_END);

    /* a job and the wait on its sync object */
    xe_os_checkpoint(xe->os, "irq-client: a job; the wait on its sync object sleeps until the interrupt");
    sleeps0 = irq->sleeps;
    woken0 = irq->woken;
    user0 = rcs->irq_user;
    ret = ct_run(xe, xef, q, CT_BATCH_ADDR, 0, sync[0], "the client's job", &t->client_us[0]);
    if (ret)
        return xe_irq_test_fail(xe, ret);
    if (rcs->irq_user == user0)
        xe_os_irq_wait(xe->os, 5000);
    if (rcs->irq_user == user0) {
        xe_err(xe, "the client's job finished (its sync object says so) and no user interrupt came");
        return xe_irq_test_fail(xe, -XE_EIO);
    }
    t->client_sleeps = irq->sleeps - sleeps0;
    t->client_woken = irq->woken - woken0;

    /* an exec that must wait */
    xe_os_checkpoint(xe->os, "irq-client: a job that waits for the driver, and a second one told to wait for it");
    ret = ct_exec_once(xe, xef, q, CT_BATCH_ADDR + 0x400, 0, sync[1]);
    if (!ret) {
        /* no interrupt says that a batch has reached its semaphore: this is looked for */
        at_wait.word = &data[1];
        at_wait.value = v[1];
        ret = xe_guc_ct_wait(xe, ct_word_is, &at_wait, timeout_ms * 1000, XE_WAIT_POLL);
    }
    if (ret) {
        xe_err(xe, "the job that is to wait for the driver did not get as far as its wait (error %d)", -ret);
        return xe_irq_test_fail(xe, ret);
    }
    ret = ct_exec_once(xe, xef, q, CT_BATCH_ADDR + 0x800, sync[1], sync[2]);
    if (ret != -XE_EAGAIN) {
        xe_err(xe, "an exec that must wait for a job on the engine answered %d, not \"again\"", ret);
        return xe_irq_test_fail(xe, ret ? ret : -XE_EIO);
    }
    t->client_again = 1;
    sleeps0 = irq->sleeps;
    woken0 = irq->woken;
    timeouts0 = irq->timeouts;
    start = xe_os_time_us();
    data[CT_SEMA_OFS / 4] = CT_SEMA_GO;         /* the first job goes on, and ends */
    for (;;) {
        xe_file_wait_again(xe, CLIENT_WAIT_SLICE_US);
        ret = ct_exec_once(xe, xef, q, CT_BATCH_ADDR + 0x800, sync[1], sync[2]);
        if (ret != -XE_EAGAIN || xe_os_time_us() - start > (u64)timeout_ms * 1000)
            break;
        t->client_again++;
    }
    t->client_us[1] = (u32)(xe_os_time_us() - start);
    if (ret) {
        xe_err(xe, "the exec that had to wait was not taken after the job it waited for was let go (error %d)", -ret);
        return xe_irq_test_fail(xe, ret);
    }
    if (irq->woken == woken0 || irq->sleeps == sleeps0 || irq->timeouts != timeouts0) {
        xe_err(xe, "the exec that had to wait was taken, but its thread was not woken by the interrupt of the job "
               "it waited for (%u sleeps, %u ended by an interrupt, %u by the clock)", irq->sleeps - sleeps0,
               irq->woken - woken0, irq->timeouts - timeouts0);
        return xe_irq_test_fail(xe, -XE_EIO);
    }
    t->client_sleeps += irq->sleeps - sleeps0;
    t->client_woken += irq->woken - woken0;
    ret = ct_wait(xe, xef, sync[2], &t->client_us[2]);
    memset(&prop, 0, sizeof(prop));
    prop.exec_queue_id = q;
    prop.property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN;
    if (!ret)
        ret = CALL(xef, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, prop);
    if (ret || prop.value) {
        xe_err(xe, "the job that had to wait did not finish (error %d%s)", -ret, prop.value ? ", context banned" : "");
        return xe_irq_test_fail(xe, ret ? ret : -XE_ECANCELED);
    }

    for (k = 0; k < 4; k++) {
        t->checks++;
        if (data[k] != v[k]) {
            t->mismatches++;
            xe_err(xe, "the client's job %u stored %#x, and %#x was found", k, v[k], data[k]);
        }
    }
    if (t->mismatches)
        return xe_irq_test_fail(xe, -XE_EIO);

    xe_os_checkpoint(xe->os, "irq-client: the client goes (its context is taken back from the GuC, asleep)");
    xe_file_close(xe, xef);
    t->xef = NULL;
    t->client_calls = ctest->calls - calls0;
    t->client_jobs = ctest->jobs - jobs0 + 2;       /* B and C were not run through ct_run */
    ctest->calls = calls0;
    ctest->jobs = jobs0;
    if (xe->wedged || xe->nfiles || xe->user_queues || xe->bos_live != base_bos ||
        xe->guc.submission_state.queues != base_ids || xe->pt_pool.tables != base_tables ||
        xe->vram_mgr.live != base_allocs || xe->vram_mgr.avail != base_avail || !xe_irq_armed(xe) ||
        rcs->irq_queues || xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_queues) {
        xe_err(xe, "closing the client with interrupts on did not give everything back: %u clients, %u contexts, %u "
               "buffers (%u before), %u GuC IDs (%u), %u page tables (%u)%s%s", xe->nfiles, xe->user_queues,
               xe->bos_live, base_bos, xe->guc.submission_state.queues, base_ids, xe->pt_pool.tables, base_tables,
               rcs->irq_queues || xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_queues ?
               "; a context is still on an engine's list of unfinished jobs" : "",
               xe->wedged ? "; the device is wedged" : "");
        return xe_irq_test_fail(xe, -XE_EIO);
    }
    /* from the client's first buffer to its last context given back: nothing may have been left to the clock */
    if (irq->polled != polled0 || irq->missed != missed0 || irq->storm) {
        xe_err(xe, "during the client's run %u interrupt(s) were found pending by the clock and %u event(s) had not "
               "been announced%s", irq->polled - polled0, irq->missed - missed0,
               irq->storm ? "; the card's interrupt was switched off" : "");
        return xe_irq_test_fail(xe, -XE_EIO);
    }

    t->polled = irq->polled;
    t->missed = irq->missed;
    t->client_ok = true;
    /* processes are let in by the last stage of the level: this one, unless level 8's follow */
    xe->serving = !xe_state_wanted(xe);
    xe_info(xe, "a client's waits sleep until the interrupt: its job was found finished %u us after the exec call "
            "(%u sleeps, %u of them ended by an interrupt); an exec that had to wait for a job on the engine "
            "answered \"again\" %u time(s) and was taken %u us after that job was let go; %u jobs, %u calls. In all "
            "%u interrupts handled (GuC %u, %s %u, %s %u), none found pending or unannounced by the clock. %s",
            t->client_us[0], t->client_sleeps, t->client_woken, t->client_again,
            t->client_us[1], t->client_jobs, t->client_calls, irq->handled, irq->guc, rcs->name, rcs->irq_user,
            xe->gt.hw_engines[XE_HW_ENGINE_BCS0].name, xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_user,
            xe->serving ? "The device now serves processes" :
            "Before it serves processes, the register state a 3D job relies on is set up (level 8)");
    return 0;
}
