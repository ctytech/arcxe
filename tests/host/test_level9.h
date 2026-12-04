/* SPDX-License-Identifier: MIT */
/*
 * Level 9 on the model: the rest of Linux's xe interface that Mesa's ANV uses. Included by test_core.c, whose
 * helpers and those of test_level6.h it uses.
 */
#include "../../tools/arcxe-anv.h"

/* --- the calls ANV makes, in ANV's order (tools/arcxe-anv.h), on the model ------------------------------------ */

struct anv_host {
    struct xe_device *xe;
    struct xe_file *xef;
};

/* Ends a test where it cannot go on: the check fails, and what follows is not run. */
#define NEED(cond)                                                              \
    do {                                                                        \
        g_checks++;                                                             \
        if (!(cond)) {                                                          \
            g_failed++;                                                         \
            g_test_failed++;                                                    \
            printf("    FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
            printf("    (the test ends here: it cannot go on without that)\n"); \
            if (g_bail_armed)                                                   \
                longjmp(g_bail, 1);                                             \
            return;                                                             \
        }                                                                       \
    } while (0)

/* ioctl(), as tools/arcxe-client.c has it: the call again while the driver says "again"; 0 or the errno */
static int anv_host_call(void *ctx, unsigned long request, void *arg, size_t size)
{
    struct anv_host *h = ctx;
    int ret, spins = 0;

    while ((ret = xe_file_ioctl(h->xe, h->xef, ARCXE_NR(request), arg, (u32)size)) == -XE_EAGAIN && spins++ < 50000)
        u_again(h->xe);
    return -ret;
}

/* The sequence as one of several processes at once runs it: without comparing how much the device has in use. */
static int g_anv_shared;

/* One process running the whole sequence. Returns the checks that failed, or ~0 when it could not open. */
static u32 anv_client(struct xe_device *xe, void *task, bool admin, int stop_at, struct anv_dev *out)
{
    struct anv_host h = { .xe = xe };
    struct anv_dev d;

    if (xe_file_open(xe, task, admin, &h.xef))
        return ~0u;
    memset(&d, 0, sizeof(d));
    d.ctx = &h;
    d.call = anv_host_call;
    d.verbose = g_verbose > 1;
    d.quiet = !out;                     /* a run nobody looks at the details of is one that is made to fail */
    d.shared = g_anv_shared;
    d.frames = 12;
    d.stop_at = stop_at;
    anv_run(&d);
    if (stop_at == ANV_STOP_WAITING) {
        /* the process is in a wait for the job that never ends when it goes */
        struct drm_syncobj_timeline_wait w = { .handles = UP(&d.stuck_handle), .points = UP(&d.stuck_point),
                                               .count_handles = 1,
                                               .timeout_nsec = (s64)((xe_os_time_us() + 1000000) * 1000) };

        CHECK(xe_file_ioctl(xe, h.xef, ARCXE_NR(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT), &w, sizeof(w)) == -XE_EAGAIN);
    }
    /* a process that got to the end has given everything back itself; one that stopped leaves it to the close */
    if (stop_at == ANV_STOP_NONE && !d.failed)
        CHECK(h.xef->bos.used == 0 && h.xef->vms.used == 0 && h.xef->queues.used == 0 && h.xef->syncobjs.used == 0 &&
              h.xef->nmaps == 0);
    xe_file_close(xe, h.xef);
    if (d.host)
        free(d.host);
    if (out)
        *out = d;
    return d.failed;
}

static void test_level9_anv(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct anv_dev d;
    int heap, tables, live, ids, n, worked = 0, failed = 0;
    u64 avail;

    os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64 }, 0);
    if (!os)
        return;
    heap = os->heap_live;
    tables = (int)xe->pt_pool.tables;
    live = (int)xe->vram_mgr.live;
    ids = (int)xe->guc.submission_state.queues;
    avail = xe->vram_mgr.avail;

    /* the whole sequence, as an administrator's process (which is told how much memory is in use) and as anybody's */
    n = (int)anv_client(xe, T1, true, ANV_STOP_NONE, &d);
    /* (where it does not, the runs below, which are made to fail several hundred times, would say nothing) */
    NEED(n == 0);
    if (g_verbose || !(d.checks >= 60 && d.jobs == 29 && d.calls > 250))
        printf("    anv: %u checks, %u calls, %u jobs\n", d.checks, d.calls, d.jobs);
    CHECK(d.checks >= 60 && d.jobs == 29 && d.calls > 250 && d.admin);
    CHECK(d.vram_total == xe->vram_mgr.size && d.reference_clock == 19200000 && d.n_render == 1 && d.n_copy == 1);
    CHECK(os->heap_live == heap && xe->nfiles == 0 && xe->bos_live == 2 && xe->user_queues == 0 && !xe->user_fw_held);
    CHECK((int)xe->pt_pool.tables == tables && (int)xe->vram_mgr.live == live && xe->vram_mgr.avail == avail);
    CHECK((int)xe->guc.submission_state.queues == ids && os->user_maps_live == 0 && os->user_pins_live == 0);
    CHECK(xe->sysmem_user_bytes == 0 && xe->userptr_pins == 0 && os->user_pins_total == 1 && os->user_bad_unpins == 0);
    CHECK(os->errors_logged == 0 && os->gt_resets == 0 && os->stale_tlb_uses == 0 && !xe->wedged);
    NEED(anv_client(xe, T2, false, ANV_STOP_NONE, &d) == 0 && !d.admin);
    /* as one of several processes at once runs it: the four comparisons of memory in use are left out, nothing else */
    {
        const unsigned int all = d.checks;

        g_anv_shared = 1;
        n = (int)anv_client(xe, T1, true, ANV_STOP_NONE, &d);
        g_anv_shared = 0;
        CHECK(n == 0 && d.checks == 68 && all == 68 && d.jobs == 29);
    }
    CHECK(os->heap_live == heap && xe->bos_live == 2 && (int)xe->pt_pool.tables == tables && os->errors_logged == 0);

    /* a process that exits in the middle, with user pointers pinned, sparse binds and queues: nothing stays */
    NEED(anv_client(xe, T1, true, ANV_STOP_HOLDING, &d) == 0);
    CHECK(os->heap_live == heap && xe->nfiles == 0 && xe->bos_live == 2 && xe->user_queues == 0 && !xe->user_fw_held);
    CHECK((int)xe->pt_pool.tables == tables && (int)xe->vram_mgr.live == live && xe->vram_mgr.avail == avail);
    CHECK(os->user_maps_live == 0 && os->user_pins_live == 0 && xe->sysmem_user_bytes == 0 && xe->userptr_pins == 0);
    CHECK(os->errors_logged == 0 && os->gt_resets == 0 && !xe->wedged);
    /* ... and one that exits while it waits for a timeline point a job that never ends was to signal */
    n = os->engine_resets;
    NEED(anv_client(xe, T1, true, ANV_STOP_WAITING, &d) == 0 && d.stuck_handle);
    CHECK(os->heap_live == heap && xe->nfiles == 0 && xe->bos_live == 2 && xe->user_queues == 0);
    CHECK((int)xe->pt_pool.tables == tables && (int)xe->vram_mgr.live == live && xe->vram_mgr.avail == avail);
    CHECK((int)xe->guc.submission_state.queues == ids && os->user_pins_live == 0 && os->gt_resets == 0 && !xe->wedged);
    /* (the job waited: the context could be taken off the engine without a reset) */
    CHECK(os->engine_resets == n);
    os->errors_logged = 0;
    /* and the next process finds a driver that works */
    NEED(anv_client(xe, T2, true, ANV_STOP_NONE, &d) == 0 && os->errors_logged == 0);

    /* the driver's memory runs out at any allocation of the sequence, or the process's memory cannot be read */
    for (n = 0; n < 2000; n += n < 300 ? 1 : 7) {
        const int total = os->heap_allocs;
        u32 bad;

        os->heap_fail_after = total + n;
        bad = anv_client(xe, T1, n & 1, ANV_STOP_NONE, NULL);
        os->heap_fail_after = -1;
        if (bad)
            failed++;
        else
            worked++;
        CHECK(os->heap_live == heap && xe->nfiles == 0 && xe->bos_live == 2 && xe->user_queues == 0);
        CHECK((int)xe->pt_pool.tables == tables && (int)xe->vram_mgr.live == live && xe->vram_mgr.avail == avail);
        CHECK(os->user_maps_live == 0 && os->user_pins_live == 0 && xe->sysmem_user_bytes == 0 && !xe->wedged);
        CHECK(os->gt_resets == 0 && os->stale_tlb_uses == 0);
        if (os->heap_allocs - total < n)
            break;
    }
    if (g_verbose || !(failed >= 100 && worked >= 1 && n < 2000))
        printf("    anv heap sweep: %d failed, %d worked, stopped at %d\n", failed, worked, n);
    CHECK(failed >= 100 && worked >= 1 && n < 2000);
    for (n = 0, worked = failed = 0; n < 400; n++) {
        const int copies = os->user_copies_in + os->user_copies_out;
        u32 bad;

        os->user_fault_after = n;
        bad = anv_client(xe, T1, true, ANV_STOP_NONE, NULL);
        os->user_fault_after = -1;
        if (bad)
            failed++;
        else
            worked++;
        CHECK(os->heap_live == heap && xe->nfiles == 0 && xe->bos_live == 2 && xe->user_queues == 0);
        CHECK((int)xe->pt_pool.tables == tables && os->user_pins_live == 0 && xe->sysmem_user_bytes == 0 && !xe->wedged);
        if (os->user_copies_in + os->user_copies_out - copies < n)
            break;
    }
    if (g_verbose || !(failed >= 50 && worked >= 1 && n < 400))
        printf("    anv copy sweep: %d failed, %d worked, stopped at %d\n", failed, worked, n);
    CHECK(failed >= 50 && worked >= 1 && n < 400);
    /* the process's memory cannot be pinned */
    os->user_pin_fail = true;
    CHECK(anv_client(xe, T1, true, ANV_STOP_NONE, NULL) != 0);
    os->user_pin_fail = false;
    CHECK(os->heap_live == heap && xe->bos_live == 2 && os->user_pins_live == 0 && xe->sysmem_user_bytes == 0);
    os->errors_logged = 0;
    CHECK(anv_client(xe, T2, true, ANV_STOP_NONE, &d) == 0 && os->errors_logged == 0 && xe->serving);
    done6(os, xe);
}

/* --- timelines ------------------------------------------------------------------------------------------------ */

static int u_tl_signal(struct xe_device *xe, struct xe_file *xef, u32 handle, u64 point)
{
    struct drm_syncobj_timeline_array a = { .handles = UP(&handle), .points = UP(&point), .count_handles = 1 };

    return UCALL(xef, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, a);
}

static u64 u_tl_query(struct xe_device *xe, struct xe_file *xef, u32 handle, u32 flags)
{
    u64 point = ~0ull;
    struct drm_syncobj_timeline_array a = { .handles = UP(&handle), .points = UP(&point), .count_handles = 1,
                                            .flags = flags };

    g_uerr = UCALL(xef, DRM_IOCTL_SYNCOBJ_QUERY, a);
    return g_uerr ? ~0ull : point;
}

/* One look at a point of a timeline: 0 when it is there and finished (or, with WAIT_AVAILABLE, there). */
static int u_tl_peek(struct xe_device *xe, struct xe_file *xef, u32 handle, u64 point, u32 flags)
{
    struct drm_syncobj_timeline_wait w = { .handles = UP(&handle), .points = UP(&point), .count_handles = 1,
                                           .flags = flags };

    return UCALL(xef, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w);
}

static int u_transfer(struct xe_device *xe, struct xe_file *xef, u32 dst, u64 dst_point, u32 src, u64 src_point,
                      u32 flags)
{
    struct drm_syncobj_transfer t = { .src_handle = src, .dst_handle = dst, .src_point = src_point,
                                      .dst_point = dst_point, .flags = flags };

    return UCALL(xef, DRM_IOCTL_SYNCOBJ_TRANSFER, t);
}

static struct drm_xe_sync u_sy(u32 handle, u64 value, bool signal)
{
    struct drm_xe_sync s;

    memset(&s, 0, sizeof(s));
    s.type = value ? DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ : DRM_XE_SYNC_TYPE_SYNCOBJ;
    s.flags = signal ? DRM_XE_SYNC_FLAG_SIGNAL : 0;
    s.handle = handle;
    s.timeline_value = value;
    return s;
}

static int u_exec_syncs(struct xe_device *xe, struct xe_file *xef, u32 q, u64 addr, struct drm_xe_sync *syncs, u32 n)
{
    struct drm_xe_exec e = { .exec_queue_id = q, .address = addr, .num_batch_buffer = addr ? 1 : 0, .num_syncs = n,
                             .syncs = UP(syncs) };

    return UCALL(xef, DRM_IOCTL_XE_EXEC, e);
}

/*
 * A job that waits on the engine until slot `slot` of the client's sync page reads 1, then stores `value` into the
 * same slot of its data page. It signals `sync`: a point of a timeline when `point` is not 0.
 */
static int u_held_job(struct xe_device *xe, struct uclient *c, u32 q, u32 ofs, u32 slot, u32 value, u32 sync, u64 point)
{
    struct drm_xe_sync s = u_sy(sync, point, true);
    u32 *cs = c->bb + ofs / 4;
    int ret, spins = 0;

    c->s[slot] = 0;
    cs = bb_sema(cs, L6_SYNC + slot * 4, 1);
    cs = bb_sdi(cs, L6_DATA + slot * 4, value);
    *cs++ = MI_BATCH_BUFFER_END;
    do {
        ret = u_exec_syncs(xe, c->xef, q, L6_BATCH + ofs, &s, 1);
        if (ret == -XE_EAGAIN)
            u_again(xe);
    } while (ret == -XE_EAGAIN && spins++ < 100000);
    return ret;
}

/* Lets a held job go on, and gives the model's engine the time to run it to its end. */
static void u_release(struct xe_device *xe, struct uclient *c, u32 slot)
{
    int spins = 0;

    c->s[slot] = 1;
    while (c->d[slot] == 0 && spins++ < 100000)
        u_again(xe);
    u_settle(xe->os);
}

static const struct xe_fence *so_fence(const struct xe_file *xef, u32 handle)
{
    const struct xe_syncobj *so = xe_handle_lookup(&xef->syncobjs, handle);

    return so ? so->fence : NULL;
}

/*
 * What a test looks at through pointers the driver handed it. Where the driver is wrong the pointer may be
 * missing: the test must then fail a check, not fall over. So a missing fence, mapping or buffer reads as one
 * that is all zero, and NEED ends the test where it cannot go on.
 */
static const struct xe_fence g_no_fence;
static const struct xe_vma g_no_vma;
static const struct xe_bo g_no_bo;

static const struct xe_fence *SF(const struct xe_file *xef, u32 handle)
{
    const struct xe_fence *f = so_fence(xef, handle);

    return f ? f : &g_no_fence;
}

static const struct xe_fence *INNER(const struct xe_fence *f)
{
    return f && f->inner ? f->inner : &g_no_fence;
}

static const struct xe_vma *VMA(const struct xe_vm *vm, u64 addr)
{
    const struct xe_vma *v = xe_vm_find_vma(vm, addr);

    return v ? v : &g_no_vma;
}

static const struct xe_bo *VBO(const struct xe_vm *vm, u64 addr)
{
    const struct xe_vma *v = xe_vm_find_vma(vm, addr);

    return v && v->bo ? v->bo : &g_no_bo;
}

/* The bus address of page i of a buffer, or an address nothing has when the buffer or the page is not there. */
static u64 bo_page(const struct xe_bo *bo, u32 i)
{
    return bo && bo->dma.pages && i < bo->dma.npages ? bo->dma.pages[i] : ~7ull;
}

static u32 chain_len(const struct xe_fence *f)
{
    u32 n = 0;

    for (; f; f = f->is_point ? f->prev : NULL)
        n++;
    return n;
}

static void test_level9_timelines(void)
{
    const u32 all = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, sub = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
    const u32 avail = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE, last = DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED;
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient c;
    struct xe_file *f;
    const struct xe_fence *fe;
    struct drm_xe_sync sy[3];
    u32 tl, tl2, bin, bin2, q2, i;
    int heap, n;

    os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64 }, 0);
    if (!os || !uclient_open(xe, &c, T1, false))
        return;
    f = c.xef;
    q2 = u_queue_class(xe, f, c.vm, DRM_XE_ENGINE_CLASS_COPY);
    tl = u_sync(xe, f, 0);
    tl2 = u_sync(xe, f, 0);
    bin = u_sync(xe, f, 0);
    bin2 = u_sync(xe, f, DRM_SYNCOBJ_CREATE_SIGNALED);
    CHECK(q2 && tl && tl2 && bin && bin2);

    /* nothing was ever put there: no value, and no point to wait for unless the caller waits for a submit too */
    CHECK(u_tl_query(xe, f, tl, 0) == 0 && u_tl_query(xe, f, tl, last) == 0);
    CHECK(u_tl_peek(xe, f, tl, 1, 0) == -XE_EINVAL && u_tl_peek(xe, f, tl, 0, 0) == -XE_EINVAL);
    CHECK(u_tl_peek(xe, f, tl, 1, sub) == -XE_ETIME && u_tl_peek(xe, f, tl, 1, avail) == -XE_ETIME);
    /* a signalled binary object: no value either; its fence is "point 0" */
    CHECK(u_tl_query(xe, f, bin2, 0) == 0 && u_tl_peek(xe, f, bin2, 0, 0) == 0 && u_tl_peek(xe, f, bin2, 1, 0) == -XE_EINVAL);

    /* points that have finished when they are added (vkSignalSemaphore) */
    CHECK(u_tl_signal(xe, f, tl, 3) == 0);
    fe = so_fence(f, tl);
    CHECK(fe && fe->is_point && fe->point == 3 && fe->prev_point == 0 && !fe->prev && fe->inner == xe->stub_fence);
    CHECK(u_tl_query(xe, f, tl, 0) == 3 && u_tl_query(xe, f, tl, last) == 3);
    CHECK(u_tl_peek(xe, f, tl, 1, 0) == 0 && u_tl_peek(xe, f, tl, 3, 0) == 0 && u_tl_peek(xe, f, tl, 0, 0) == 0);
    CHECK(u_tl_peek(xe, f, tl, 4, 0) == -XE_EINVAL && u_tl_peek(xe, f, tl, 4, sub) == -XE_ETIME);
    CHECK(u_tl_peek(xe, f, tl, 4, avail) == -XE_ETIME && u_tl_peek(xe, f, tl, 3, avail) == 0);
    CHECK(u_tl_signal(xe, f, tl, 5) == 0 && u_tl_signal(xe, f, tl, 9) == 0 && u_tl_query(xe, f, tl, 0) == 9);
    fe = so_fence(f, tl);
    /* what has finished is forgotten: the newest point is all that is kept, with the value before it */
    CHECK(fe && fe->point == 9 && fe->prev_point == 5 && !fe->prev && chain_len(fe) == 1);
    CHECK(u_tl_peek(xe, f, tl, 4, 0) == 0 && u_tl_peek(xe, f, tl, 9, 0) == 0 && u_tl_peek(xe, f, tl, 10, 0) == -XE_EINVAL);
    heap = os->heap_live;
    for (i = 10; i < 2010; i++)
        CHECK(u_tl_signal(xe, f, tl, i) == 0);
    CHECK(os->heap_live == heap && u_tl_query(xe, f, tl, 0) == 2009 && chain_len(so_fence(f, tl)) == 1);

    /* a point that stands for a job: there, but not finished until the job is */
    CHECK(u_held_job(xe, &c, c.q, 0, 1, 0x111, tl, 2020) == 0);
    fe = so_fence(f, tl);
    CHECK(fe && fe->point == 2020 && fe->prev_point == 2009 && fe->inner && INNER(fe)->q && !INNER(fe)->is_point);
    CHECK(u_tl_query(xe, f, tl, 0) == 2009 && u_tl_query(xe, f, tl, last) == 2020);
    CHECK(u_tl_peek(xe, f, tl, 2020, 0) == -XE_ETIME && u_tl_peek(xe, f, tl, 2020, avail) == 0);
    CHECK(u_tl_peek(xe, f, tl, 2010, 0) == -XE_ETIME);          /* a value between two points waits for the later */
    CHECK(u_tl_peek(xe, f, tl, 2009, 0) == 0 && u_tl_peek(xe, f, tl, 7, 0) == 0);      /* what was reached stays reached */
    CHECK(u_tl_peek(xe, f, tl, 2021, sub) == -XE_ETIME && u_tl_peek(xe, f, tl, 2021, 0) == -XE_EINVAL);
    {
        /* a wait with time: "not yet", and then the time it was given */
        u64 point = 2020;
        struct drm_syncobj_timeline_wait w = { .handles = UP(&tl), .points = UP(&point), .count_handles = 1 };
        const u64 start = xe_os_time_us();
        int ret, spins = 0;

        w.timeout_nsec = (s64)((start + 3000) * 1000);
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == -XE_EAGAIN);
        while ((ret = UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w)) == -XE_EAGAIN && spins++ < 100000)
            u_again(xe);
        CHECK(ret == -XE_ETIME && xe_os_time_us() - start >= 3000 && xe_os_time_us() - start < 4000);
    }
    /* a second job, on the other engine, at a later point; then they finish in the other order */
    CHECK(u_held_job(xe, &c, q2, 0x400, 2, 0x222, tl, 2030) == 0);
    CHECK(chain_len(so_fence(f, tl)) == 2 && u_tl_query(xe, f, tl, last) == 2030 && u_tl_query(xe, f, tl, 0) == 2009);
    u_release(xe, &c, 2);
    CHECK(c.d[2] == 0x222 && c.d[1] == 0);
    /* the later point's own job is done, but a point is reached only when all before it are */
    CHECK(u_tl_peek(xe, f, tl, 2030, 0) == -XE_ETIME && u_tl_query(xe, f, tl, 0) == 2009);
    CHECK(u_tl_peek(xe, f, tl, 2020, 0) == -XE_ETIME);
    u_release(xe, &c, 1);
    CHECK(c.d[1] == 0x111 && u_tl_peek(xe, f, tl, 2030, 0) == 0 && u_tl_peek(xe, f, tl, 2020, 0) == 0);
    CHECK(u_tl_query(xe, f, tl, 0) == 2030);
    /* the next point finds the two finished ones and forgets them */
    /* (each queue keeps the fence of its last job) */
    CHECK(u_tl_signal(xe, f, tl, 2031) == 0 && chain_len(so_fence(f, tl)) == 1 && os->heap_live == heap + 2);

    /* several objects in one wait: all or any, each at a point of its own, and which was first */
    {
        u32 handles[3] = { tl2, tl, bin2 };
        u64 points[3] = { 4, 2031, 0 };
        struct drm_syncobj_timeline_wait w = { .handles = UP(handles), .points = UP(points), .count_handles = 3 };

        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == -XE_EINVAL);     /* tl2 holds nothing */
        w.flags = sub;
        w.first_signaled = 99;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == 0 && w.first_signaled == 1);
        w.flags = sub | all;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == -XE_ETIME);
        CHECK(u_tl_signal(xe, f, tl2, 4) == 0);
        w.first_signaled = 99;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == 0 && w.first_signaled == 0);
        points[1] = 2032;                                       /* not there yet: "available" says so by itself */
        w.flags = all | avail;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == -XE_ETIME);
        w.flags = avail;
        w.first_signaled = 99;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == 0 && w.first_signaled == 0);
        /* no points given: every object as one fence */
        w.points = 0;
        w.flags = all;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == 0);
        w.points = UP(points);
        /* what the call refuses (a flag nobody knows, on a call that would succeed without it) */
        w.flags = 16 | avail;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == -XE_EINVAL);
        w.flags = 0;
        os->user_bad_addr = UP(points);
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == -XE_EFAULT);
        os->user_bad_addr = UP(handles);
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == -XE_EFAULT);
        os->user_bad_addr = 0;
        handles[2] = 77;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == -XE_ENOENT);
        handles[2] = bin2;
        w.count_handles = 0;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w) == 0);
    }

    /* signal and query: what the calls refuse; several objects at once; all or nothing */
    {
        u32 handles[3] = { tl, tl2, tl };
        u64 points[3] = { 2040, 6, 2041 }, got[3] = { 0, 0, 0 };
        struct drm_syncobj_timeline_array a = { .handles = UP(handles), .points = UP(points), .count_handles = 3 };
        struct drm_syncobj_timeline_array qy = { .handles = UP(handles), .points = UP(got), .count_handles = 3 };

        a.flags = 1;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, a) == -XE_EINVAL);
        a.flags = 0;
        a.count_handles = 0;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, a) == -XE_EINVAL);
        a.count_handles = 3;
        handles[1] = 77;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, a) == -XE_ENOENT);
        handles[1] = tl2;
        os->user_bad_addr = UP(points);
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, a) == -XE_EFAULT);
        os->user_bad_addr = 0;
        for (n = 0; n < 8; n++) {
            const int total = os->heap_allocs;
            int ret;

            os->heap_fail_after = total + n;
            ret = UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, a);
            os->heap_fail_after = -1;
            if (!ret)
                break;
            CHECK(ret == -XE_ENOMEM && u_tl_query(xe, f, tl, 0) == 2031 && u_tl_query(xe, f, tl2, 0) == 4);
        }
        /* (the two queues' last fences, and the second timeline's one point, which it did not have before) */
        CHECK(n == 7 && os->heap_live == heap + 3);
        /* the same object twice in one call: two points, in the order given */
        CHECK(u_tl_query(xe, f, tl, 0) == 2041 && u_tl_query(xe, f, tl2, 0) == 6);
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_QUERY, qy) == 0 && got[0] == 2041 && got[1] == 6 && got[2] == 2041);
        qy.flags = 2;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_QUERY, qy) == -XE_EINVAL);
        qy.flags = 0;
        qy.count_handles = 0;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_QUERY, qy) == -XE_EINVAL);
        qy.count_handles = 3;
        os->user_bad_addr = UP(&got[1]);
        got[0] = got[2] = 0;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_QUERY, qy) == -XE_EFAULT && got[0] == 2041 && got[2] == 0);
        os->user_bad_addr = 0;
        handles[0] = 78;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_QUERY, qy) == -XE_ENOENT);
        /* no points given to a signal: each object gets point 0, which changes no value */
        handles[0] = tl;
        a.points = 0;
        a.count_handles = 1;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, a) == 0 && u_tl_query(xe, f, tl, 0) == 2041);
    }

    /* points out of order: the value does not go back, and a new run begins */
    CHECK(u_tl_signal(xe, f, tl, 100) == 0);
    fe = so_fence(f, tl);
    CHECK(fe && fe->point == 2041 && fe->prev_point == 0 && u_tl_query(xe, f, tl, 0) == 2041);
    CHECK(u_tl_peek(xe, f, tl, 2041, 0) == 0 && u_tl_peek(xe, f, tl, 50, 0) == 0 && u_tl_peek(xe, f, tl, 2042, 0) == -XE_EINVAL);
    {
        const u64 run = fe ? fe->run : 0;

        CHECK(u_tl_signal(xe, f, tl, 2050) == 0 && SF(f, tl)->prev_point == 2041 && SF(f, tl)->run == run);
    }
    /* ... behind an unfinished job: it still has to finish first, and the value before it cannot be told any more */
    CHECK(u_held_job(xe, &c, c.q, 0x800, 3, 0x333, tl, 2060) == 0 && u_tl_query(xe, f, tl, 0) == 2050);
    CHECK(u_tl_signal(xe, f, tl, 2055) == 0);
    fe = so_fence(f, tl);
    CHECK(fe && fe->point == 2060 && fe->prev && fe->prev->point == 2060 && fe->run != fe->prev->run);
    CHECK(u_tl_query(xe, f, tl, 0) == 0 && u_tl_query(xe, f, tl, last) == 2060);
    CHECK(u_tl_peek(xe, f, tl, 2060, 0) == -XE_ETIME && u_tl_peek(xe, f, tl, 2055, 0) == -XE_ETIME);
    u_release(xe, &c, 3);
    CHECK(u_tl_peek(xe, f, tl, 2060, 0) == 0 && u_tl_query(xe, f, tl, 0) == 2060);

    /* a binary object that becomes a timeline: what it held comes before the first point */
    CHECK(u_tl_signal(xe, f, bin2, 2) == 0 && u_tl_query(xe, f, bin2, 0) == 2 && chain_len(so_fence(f, bin2)) == 1);
    CHECK(u_held_job(xe, &c, c.q, 0xc00, 4, 0x444, bin, 0) == 0 && u_peek(xe, f, bin) == -XE_ETIME);
    CHECK(u_tl_signal(xe, f, bin, 1) == 0);
    fe = so_fence(f, bin);
    CHECK(fe && fe->is_point && fe->prev && !fe->prev->is_point && fe->prev->q && chain_len(fe) == 2);
    CHECK(u_tl_query(xe, f, bin, 0) == 0 && u_tl_peek(xe, f, bin, 1, 0) == -XE_ETIME && u_peek(xe, f, bin) == -XE_ETIME);
    u_release(xe, &c, 4);
    CHECK(u_tl_query(xe, f, bin, 0) == 1 && u_tl_peek(xe, f, bin, 1, 0) == 0 && u_peek(xe, f, bin) == 0);
    /* and a timeline that is used as a binary object again: signal and reset take the points away */
    {
        struct drm_syncobj_array a = { .handles = UP(&bin), .count_handles = 1 };

        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_SIGNAL, a) == 0 && so_fence(f, bin) == xe->stub_fence);
        CHECK(u_tl_query(xe, f, bin, 0) == 0 && u_tl_signal(xe, f, bin, 5) == 0);
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_RESET, a) == 0 && !so_fence(f, bin) && u_tl_query(xe, f, bin, 0) == 0);
    }

    /* in an exec: a point to wait for, and a point to signal */
    sy[0] = u_sy(tl, 0, false);
    sy[0].type = DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ;             /* a timeline's point is never 0 */
    CHECK(u_exec_syncs(xe, f, c.q, 0, sy, 1) == -XE_EINVAL);
    sy[0] = u_sy(tl, 3000, false);                              /* not reached, not even submitted */
    CHECK(u_exec_syncs(xe, f, c.q, 0, sy, 1) == -XE_EINVAL);
    sy[0] = u_sy(tl2, 1, false);
    sy[0].addr |= 1ull << 32;                                   /* the handle's upper half is not the handle's */
    CHECK(u_exec_syncs(xe, f, c.q, 0, sy, 1) == -XE_EINVAL);
    sy[0] = u_sy(tl2, 0, true);
    sy[0].addr |= 1ull << 40;
    CHECK(u_exec_syncs(xe, f, c.q, 0, sy, 1) == -XE_EINVAL);
    sy[0] = u_sy(77, 5, true);
    CHECK(u_exec_syncs(xe, f, c.q, 0, sy, 1) == -XE_ENOENT);
    sy[0] = u_sy(bin, 5, false);                                /* holds nothing */
    CHECK(u_exec_syncs(xe, f, c.q, 0, sy, 1) == -XE_EINVAL);
    /* a job that waits for the point of a job that has not finished: "again", until it has */
    CHECK(u_held_job(xe, &c, q2, 0x1000, 5, 0x555, tl, 2070) == 0);
    {
        u32 *cs = bb_sdi(c.bb + 0x1400 / 4, L6_DATA + 6 * 4, 0x666);
        int ret, spins = 0;

        *cs++ = MI_BATCH_BUFFER_END;
        sy[0] = u_sy(tl, 2070, false);
        sy[1] = u_sy(tl2, 10, true);
        sy[2] = u_sy(tl, 2080, true);
        CHECK(u_exec_syncs(xe, f, c.q, L6_BATCH + 0x1400, sy, 3) == -XE_EAGAIN);
        CHECK(u_tl_query(xe, f, tl2, last) == 6 && u_tl_query(xe, f, tl, last) == 2070 && c.d[6] == 0);
        /* a point that was reached long ago is waited for without a wait */
        sy[0] = u_sy(tl, 2031, false);
        CHECK(u_exec_syncs(xe, f, c.q, 0, sy, 1) == 0);
        sy[0] = u_sy(tl, 2070, false);
        u_release(xe, &c, 5);
        while ((ret = u_exec_syncs(xe, f, c.q, L6_BATCH + 0x1400, sy, 3)) == -XE_EAGAIN && spins++ < 100000)
            u_again(xe);
        CHECK(ret == 0 && u_tl_query(xe, f, tl2, last) == 10 && u_tl_query(xe, f, tl, last) == 2080);
        CHECK(u_wait(xe, f, tl2, 200000) == 0 && c.d[6] == 0x666 && u_tl_query(xe, f, tl2, 0) == 10);
        CHECK(u_tl_query(xe, f, tl, 0) == 2080);
    }
    /* no memory for the point an exec is to signal: nothing is submitted */
    {
        const u32 jobs = xe->client_jobs;

        for (n = 0; n < 6; n++) {
            const int total = os->heap_allocs;
            int ret;

            sy[0] = u_sy(tl, 2090, true);
            sy[1] = u_sy(tl2, 11, true);
            os->heap_fail_after = total + n;
            ret = u_exec_syncs(xe, f, c.q, L6_BATCH + 0x1400, sy, 2);
            os->heap_fail_after = -1;
            if (!ret)
                break;
            CHECK(ret == -XE_ENOMEM && xe->client_jobs == jobs && u_tl_query(xe, f, tl, last) == 2080 &&
                  u_tl_query(xe, f, tl2, last) == 10);
        }
        CHECK(n >= 3 && n < 6 && xe->client_jobs == jobs + 1 && u_wait(xe, f, tl2, 200000) == 0);
        CHECK(u_tl_query(xe, f, tl, 0) == 2090 && u_tl_query(xe, f, tl2, 0) == 11);
    }
    /* an exec without a batch hands out the fence of the queue's last job, to a point as well */
    sy[0] = u_sy(tl2, 20, true);
    CHECK(u_exec_syncs(xe, f, c.q, 0, sy, 1) == 0 && u_tl_query(xe, f, tl2, 0) == 20);

    /* a bind signals a point too, and it has finished when the call returns; a bind can wait for a point */
    {
        struct drm_xe_vm_bind b = { .vm_id = c.vm, .num_binds = 1, .num_syncs = 2, .syncs = UP(sy),
                                    .bind = { .obj = c.data, .addr = L6_HOLE, .range = SZ_4K } };
        int ret, spins = 0;

        CHECK(u_held_job(xe, &c, q2, 0x1800, 7, 0x777, tl, 2100) == 0);
        sy[0] = u_sy(tl, 2100, false);
        sy[1] = u_sy(tl2, 30, true);
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_EAGAIN && !xe_vm_find_vma(xe_handle_lookup(&f->vms, c.vm), L6_HOLE));
        CHECK(u_tl_query(xe, f, tl2, last) == 20);
        u_release(xe, &c, 7);
        while ((ret = UCALL(f, DRM_IOCTL_XE_VM_BIND, b)) == -XE_EAGAIN && spins++ < 100000)
            u_again(xe);
        CHECK(ret == 0 && u_tl_query(xe, f, tl2, 0) == 30 && xe_vm_find_vma(xe_handle_lookup(&f->vms, c.vm), L6_HOLE));
        /* a bind that fails signals nothing */
        b.bind.obj = 77;
        sy[0] = u_sy(tl2, 31, true);
        b.num_syncs = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_ENOENT && u_tl_query(xe, f, tl2, last) == 30);
        CHECK(u_unbind(xe, f, c.vm, L6_HOLE, SZ_4K) == 0);
    }

    /* a client that goes with jobs unfinished and points that stand for them leaves nothing */
    CHECK(u_held_job(xe, &c, c.q, 0x1c00, 8, 0x888, tl, 2200) == 0 && u_held_job(xe, &c, q2, 0x2000, 9, 0x999, tl, 2210) == 0);
    CHECK(u_transfer(xe, f, tl2, 40, tl, 2210, 0) == 0 && chain_len(so_fence(f, tl)) >= 2);
    xe_file_close(xe, f);
    CHECK(xe->nfiles == 0 && xe->user_queues == 0 && os->gt_resets == 0 && !xe->wedged);
    done6(os, xe);
}

/* --- transfers ------------------------------------------------------------------------------------------------ */

static void test_level9_transfers(void)
{
    const u32 sub = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient c;
    struct xe_file *f;
    const struct xe_fence *fe, *src;
    u32 a, b, t1, t2, tmp, q2;
    int heap, heap0, n;

    os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64 }, 0);
    if (!os || !uclient_open(xe, &c, T1, false))
        return;
    f = c.xef;
    q2 = u_queue_class(xe, f, c.vm, DRM_XE_ENGINE_CLASS_COPY);
    heap0 = os->heap_live;
    a = u_sync(xe, f, 0);
    b = u_sync(xe, f, 0);
    t1 = u_sync(xe, f, 0);
    t2 = u_sync(xe, f, 0);
    tmp = u_sync(xe, f, 0);
    CHECK(q2 && a && b && t1 && t2 && tmp);
    heap = os->heap_live;

    /* what the call refuses */
    {
        struct drm_syncobj_transfer t = { .src_handle = a, .dst_handle = b, .pad = 1 };

        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TRANSFER, t) == -XE_EINVAL);
    }
    CHECK(u_transfer(xe, f, 77, 0, a, 0, 0) == -XE_ENOENT && u_transfer(xe, f, b, 0, 77, 0, 0) == -XE_ENOENT);
    CHECK(u_transfer(xe, f, 77, 0, a, 0, 4) == -XE_ENOENT);            /* the destination is looked up first */
    CHECK(u_transfer(xe, f, b, 0, a, 0, 4) == -XE_EINVAL && u_transfer(xe, f, b, 0, a, 0, 1) == -XE_EINVAL);
    CHECK(u_transfer(xe, f, b, 0, a, 0, 0) == -XE_EINVAL);             /* the source holds nothing */
    CHECK(u_transfer(xe, f, b, 0, a, 0, sub) == -XE_EOPNOTSUPP);       /* waiting for a submit is not ported */
    CHECK(u_tl_signal(xe, f, t1, 5) == 0);
    CHECK(u_transfer(xe, f, b, 0, t1, 6, 0) == -XE_EINVAL && u_transfer(xe, f, b, 3, t1, 6, sub) == -XE_EOPNOTSUPP);
    /* ... also where everything else about the call is in order */
    {
        struct drm_syncobj_transfer t = { .src_handle = t1, .dst_handle = b, .src_point = 5, .pad = 1 };

        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_TRANSFER, t) == -XE_EINVAL);
    }
    CHECK(u_transfer(xe, f, b, 0, t1, 5, 4) == -XE_EINVAL && u_transfer(xe, f, b, 0, t1, 5, 1) == -XE_EINVAL);
    CHECK(!so_fence(f, b) && os->heap_live == heap + 1);

    /* a finished point into a binary object and into a timeline: a fence that has finished */
    CHECK(u_transfer(xe, f, b, 0, t1, 5, sub) == 0 && so_fence(f, b) == so_fence(f, t1) && u_peek(xe, f, b) == 0);
    CHECK(u_transfer(xe, f, t2, 3, t1, 4, 0) == 0);
    fe = so_fence(f, t2);
    CHECK(fe && fe->is_point && fe->point == 3 && fe->inner == xe->stub_fence && u_tl_query(xe, f, t2, 0) == 3);
    /* a point that was forgotten long ago */
    CHECK(u_tl_signal(xe, f, t1, 6) == 0 && u_tl_signal(xe, f, t1, 7) == 0);
    CHECK(u_transfer(xe, f, a, 0, t1, 5, 0) == 0 && so_fence(f, a) == xe->stub_fence);

    /* an unfinished job: the copy finishes when the job does */
    CHECK(u_held_job(xe, &c, c.q, 0, 1, 0x101, a, 0) == 0);
    src = so_fence(f, a);
    CHECK(u_transfer(xe, f, b, 0, a, 0, 0) == 0 && so_fence(f, b) == src && src->refs >= 3);
    CHECK(u_transfer(xe, f, t2, 9, a, 0, 0) == 0);
    fe = so_fence(f, t2);
    CHECK(fe && fe->point == 9 && fe->inner == src && !INNER(fe)->set);
    CHECK(u_peek(xe, f, b) == -XE_ETIME && u_tl_peek(xe, f, t2, 9, 0) == -XE_ETIME && u_tl_query(xe, f, t2, 0) == 3);
    /* into itself: a later point of the same timeline */
    CHECK(u_transfer(xe, f, t2, 12, t2, 9, 0) == 0 && SF(f, t2)->inner == src && u_tl_query(xe, f, t2, 0) == 3);
    u_release(xe, &c, 1);
    CHECK(u_peek(xe, f, b) == 0 && u_tl_peek(xe, f, t2, 12, 0) == 0 && u_tl_query(xe, f, t2, 0) == 12);

    /*
     * Many into one, as Mesa copies payloads: each source into a point of a temporary object, and the temporary
     * object as a whole (point 0) into the destinations. Two jobs on two engines and one that has finished.
     */
    CHECK(u_held_job(xe, &c, c.q, 0x400, 2, 0x202, a, 0) == 0 && u_held_job(xe, &c, q2, 0x800, 3, 0x303, t1, 20) == 0);
    CHECK(u_transfer(xe, f, tmp, 1, a, 0, 0) == 0 && u_transfer(xe, f, tmp, 2, t1, 20, 0) == 0 &&
          u_transfer(xe, f, tmp, 3, t2, 12, 0) == 0);
    CHECK(chain_len(so_fence(f, tmp)) == 3);
    CHECK(u_transfer(xe, f, b, 0, tmp, 0, 0) == 0 && so_fence(f, b) == so_fence(f, tmp));
    CHECK(u_transfer(xe, f, t2, 30, tmp, 0, 0) == 0);
    fe = so_fence(f, t2);
    /* the two unfinished jobs as one fence; the finished one is not carried along */
    CHECK(fe && fe->point == 30 && INNER(fe)->set && INNER(fe)->nset == 2 && !INNER(fe)->is_point);
    NEED(INNER(fe)->set && INNER(fe)->nset == 2);
    CHECK(INNER(fe)->set[0] != INNER(fe)->set[1] && INNER(fe)->set[0]->q && INNER(fe)->set[1]->q);
    CHECK(u_tl_query(xe, f, t2, 0) == 12 && u_peek(xe, f, b) == -XE_ETIME);
    /* a later point is added while the set is unfinished: the set is not forgotten, and the later point waits for it */
    CHECK(u_tl_signal(xe, f, t2, 31) == 0 && chain_len(so_fence(f, t2)) == 2 && u_tl_peek(xe, f, t2, 31, 0) == -XE_ETIME);
    u_release(xe, &c, 3);
    CHECK(u_tl_peek(xe, f, t2, 30, 0) == -XE_ETIME && u_peek(xe, f, b) == -XE_ETIME);  /* one of the two is not enough */
    u_release(xe, &c, 2);
    CHECK(u_tl_peek(xe, f, t2, 30, 0) == 0 && u_peek(xe, f, b) == 0 && u_tl_query(xe, f, t2, 0) == 31);
    /* ... and once it has finished, the next point leaves it behind */
    CHECK(u_tl_signal(xe, f, t2, 32) == 0 && chain_len(so_fence(f, t2)) == 1);
    /* a set, once on a timeline, can be taken from there in turn */
    CHECK(u_transfer(xe, f, a, 0, t2, 30, 0) == 0 && u_peek(xe, f, a) == 0);

    /* two jobs of one queue: the later one stands for both */
    CHECK(u_held_job(xe, &c, c.q, 0xc00, 4, 0x404, t1, 40) == 0 && u_held_job(xe, &c, c.q, 0x1000, 5, 0x505, t1, 50) == 0);
    CHECK(u_transfer(xe, f, t2, 60, t1, 50, 0) == 0);
    fe = so_fence(f, t2);
    CHECK(fe && !INNER(fe)->set && fe->inner == SF(f, t1)->inner && INNER(fe)->q);
    /* ... and a set that is put on a timeline again is taken apart, not nested */
    CHECK(u_held_job(xe, &c, q2, 0x1400, 6, 0x606, t1, 70) == 0);
    CHECK(u_transfer(xe, f, tmp, 10, t1, 70, 0) == 0 && INNER(SF(f, tmp))->set && INNER(SF(f, tmp))->nset == 2);
    /* (behind a later job of one of the set's queues: that job stands for the queue, the set's other job stays) */
    CHECK(u_held_job(xe, &c, q2, 0x2000, 9, 0x909, tmp, 11) == 0);
    CHECK(u_transfer(xe, f, a, 5, tmp, 11, 0) == 0);
    fe = so_fence(f, a);
    NEED(fe && fe->is_point && INNER(fe)->set && INNER(fe)->nset == 2);
    CHECK(!INNER(fe)->set[0]->set && !INNER(fe)->set[1]->set);
    CHECK(INNER(fe)->set[0] == SF(f, tmp)->inner && INNER(fe)->set[1]->q && INNER(fe)->set[1]->q != INNER(fe)->set[0]->q);
    u_release(xe, &c, 6);
    u_release(xe, &c, 4);
    CHECK(u_tl_peek(xe, f, a, 5, 0) == -XE_ETIME && c.d[5] == 0);
    u_release(xe, &c, 5);
    CHECK(u_tl_peek(xe, f, a, 5, 0) == -XE_ETIME && u_tl_peek(xe, f, tmp, 10, 0) == 0 && c.d[9] == 0);
    u_release(xe, &c, 9);
    CHECK(u_tl_peek(xe, f, a, 5, 0) == 0 && u_tl_peek(xe, f, t2, 60, 0) == 0 && u_tl_peek(xe, f, tmp, 11, 0) == 0);

    /* no memory at each allocation of a transfer: the destination is as it was */
    CHECK(u_held_job(xe, &c, c.q, 0x1800, 7, 0x707, t1, 80) == 0 && u_held_job(xe, &c, q2, 0x1c00, 8, 0x808, t1, 90) == 0);
    fe = so_fence(f, t2);
    for (n = 0; n < 10; n++) {
        const int total = os->heap_allocs;
        int ret;

        os->heap_fail_after = total + n;
        ret = u_transfer(xe, f, t2, 100, t1, 90, 0);
        os->heap_fail_after = -1;
        if (!ret)
            break;
        CHECK(ret == -XE_ENOMEM && so_fence(f, t2) == fe);
    }
    CHECK(n == 4 && SF(f, t2)->point == 100 && INNER(SF(f, t2))->nset == 2);
    u_release(xe, &c, 7);
    u_release(xe, &c, 8);
    CHECK(u_tl_peek(xe, f, t2, 100, 0) == 0);

    /* everything destroyed: every fence, point and set is gone */
    {
        const u32 all[5] = { a, b, t1, t2, tmp };
        u32 i;

        for (i = 0; i < 5; i++) {
            struct drm_syncobj_destroy d = { .handle = all[i] };

            CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_DESTROY, d) == 0);
        }
        /* (what is left of them is the fence of each queue's last job) */
        CHECK(os->heap_live == heap0 + 2);
        CHECK(u_queue_destroy(xe, f, c.q) == 0 && u_queue_destroy(xe, f, q2) == 0);
    }
    xe_file_close(xe, f);
    CHECK(os->errors_logged == 0);
    done6(os, xe);
}

/* --- taking part of a mapping away ---------------------------------------------------------------------------- */

#define X_NONE  (~0ull)
#define X_NULL  (~1ull)

/* Where the tables send an address: the card's address of the byte, X_NULL for a null mapping, X_NONE for nothing. */
static u64 xlate(struct xe_vm *vm, u64 addr)
{
    unsigned int level = 9;
    const u64 e = xe_pt_lookup(vm, addr, &level);
    const u64 size = 1ull << (12 + 9 * level);

    /* nothing below the root there: with scratch, the root's entry leads to a table of null entries */
    if (level > 2)
        return (vm->flags & XE_VM_FLAG_SCRATCH_PAGE) ? X_NULL : X_NONE;
    if (!(e & XE_PAGE_PRESENT))
        return X_NONE;
    if (e & XE_PTE_NULL)
        return X_NULL;
    return (e & XE_GGTT_PTE_ADDR_MASK & ~(size - 1)) + (addr & (size - 1));
}

static unsigned int level_at(struct xe_vm *vm, u64 addr)
{
    unsigned int level = 9;

    xe_pt_lookup(vm, addr, &level);
    return level;
}

/* Does [addr, addr + size) of the address space lead, page by page, to `bo` from `offset` on? */
static bool maps_bo(struct xe_device *xe, struct xe_vm *vm, u64 addr, u64 size, const struct xe_bo *bo, u64 offset)
{
    u64 o;

    for (o = 0; o < size; o += SZ_4K)
        if (xlate(vm, addr + o) != xe_bo_addr(xe, bo, offset + o))
            return false;
    return true;
}

static bool maps_all(struct xe_vm *vm, u64 addr, u64 size, u64 what, u64 step)
{
    u64 o;

    for (o = 0; o < size; o += step)
        if (xlate(vm, addr + o) != what)
            return false;
    return true;
}

static u32 vma_count(const struct xe_vm *vm)
{
    const struct xe_vma *v;
    u32 n = 0;

    for (v = vm->vmas; v; v = v->next) {
        n++;
        if (v->next && v->next->start < v->end)
            return ~0u;                 /* the list is out of order or overlaps */
    }
    return n;
}

static void test_level9_split(void)
{
    struct xe_device xe;
    struct xe_os *os = up_for_memory(&xe, 256ull * SZ_1M);
    struct xe_vm *vm = NULL;
    struct xe_bo *sys, *sysc, *sys2m, *v2m, *v1g, *small;
    const u64 base = (3ull << 39) | (5ull << 30);
    const u64 ps64 = XE_PTE_PS64;
    const struct xe_vma *v;
    unsigned int scratch, n, k;
    u32 tables, splits, units, vsplits;
    int heap;

    if (!os)
        return;
    CHECK(xe_bo_create(&xe, 8 * SZ_4K, XE_BO_FLAG_SYSTEM, &sys) == 0);
    CHECK(xe_bo_create(&xe, 3 * SZ_4K, XE_BO_FLAG_SYSTEM, &small) == 0);
    os->dma_contiguous = true;
    CHECK(xe_bo_create(&xe, 4 * SZ_64K, XE_BO_FLAG_SYSTEM, &sysc) == 0);
    CHECK(xe_bo_create(&xe, SZ_2M, XE_BO_FLAG_SYSTEM, &sys2m) == 0);
    os->dma_contiguous = false;
    CHECK(xe_bo_create(&xe, SZ_2M, XE_BO_FLAG_VRAM, &v2m) == 0);
    CHECK(xe_bo_create(&xe, SZ_1G + SZ_2M, XE_BO_FLAG_VRAM, &v1g) == 0);
    if (!sys || !small || !sysc || !sys2m || !v2m || !v1g)
        return;

    for (scratch = 0; scratch <= 1; scratch++) {
        const u64 none = scratch ? X_NULL : X_NONE;         /* what an address with nothing mapped reads as */
        const u32 base_tables = scratch ? 2 : 1;
        const u64 a = base, b = base + SZ_2M, s2 = base + 2 * SZ_2M, c = base + 4 * SZ_2M, g = base + SZ_1G;
        const u64 nh = base + 16ull * SZ_1G, m = base + 40ull * SZ_1G;

        CHECK(xe_vm_create(&xe, scratch ? XE_VM_FLAG_SCRATCH_PAGE : 0, &vm) == 0 && vm);
        if (!vm)
            return;

        /* what is not there, or cannot be done, changes nothing */
        CHECK(xe_vm_unbind_range(&xe, NULL, a, SZ_4K) == -XE_ENODEV);
        CHECK(xe_vm_unbind_range(&xe, vm, a, SZ_1G) == 0 && vm->nvmas == 0 && vm->tables == base_tables);

        /* system memory, page by page: the middle taken out of a mapping */
        CHECK(xe_vm_bind(&xe, vm, a, sys, 0, 8 * SZ_4K, 0) == 0 && maps_bo(&xe, vm, a, 8 * SZ_4K, sys, 0));
        tables = vm->tables;
        CHECK(xe_vm_unbind_range(&xe, vm, a + 2 * SZ_4K, 2 * SZ_4K) == 0);
        CHECK(vm->nvmas == 2 && vma_count(vm) == 2 && vm->vma_splits == 2 && vm->pt_splits == 0 && vm->tables == tables);
        /* (each piece holds the buffer: with fewer holds than pieces the buffer would go while it is mapped) */
        NEED(vm->nvmas == 2 && sys->vmas == 2 && sys->refs == 3);
        CHECK(maps_bo(&xe, vm, a, 2 * SZ_4K, sys, 0) && maps_all(vm, a + 2 * SZ_4K, 2 * SZ_4K, none, SZ_4K) &&
              maps_bo(&xe, vm, a + 4 * SZ_4K, 4 * SZ_4K, sys, 4 * SZ_4K));
        v = xe_vm_find_vma(vm, a + 5 * SZ_4K);
        CHECK(v && v->start == a + 4 * SZ_4K && v->end == a + 8 * SZ_4K && v->bo == sys && v->bo_offset == 4 * SZ_4K);
        v = xe_vm_find_vma(vm, a);
        CHECK(v && v->start == a && v->end == a + 2 * SZ_4K && v->bo_offset == 0 && !xe_vm_find_vma(vm, a + 2 * SZ_4K));
        /* the start of one, the end of the other */
        CHECK(xe_vm_unbind_range(&xe, vm, a - SZ_4K, 2 * SZ_4K) == 0 && xe_vm_unbind_range(&xe, vm, a + 7 * SZ_4K, SZ_64K) == 0);
        CHECK(vm->nvmas == 2 && vm->vma_splits == 4 && xlate(vm, a) == none && xlate(vm, a + 7 * SZ_4K) == none);
        CHECK(maps_bo(&xe, vm, a + SZ_4K, SZ_4K, sys, SZ_4K) && maps_bo(&xe, vm, a + 4 * SZ_4K, 3 * SZ_4K, sys, 4 * SZ_4K));
        CHECK(VMA(vm, a + SZ_4K)->bo_offset == SZ_4K);
        /* a range over two mappings, the gap between them and some of what is beyond: both go whole */
        CHECK(xe_vm_unbind_range(&xe, vm, a - SZ_64K, 4 * SZ_64K) == 0);
        CHECK(vm->nvmas == 0 && vm->tables == base_tables && sys->vmas == 0 && sys->refs == 1 && vm->vma_splits == 4);

        /* system memory in one piece: whole 64 KiB units carry the hint, and a unit that is cut loses it */
        CHECK(xe_vm_bind(&xe, vm, b, sysc, 0, 4 * SZ_64K, 0) == 0);
        for (k = 0; k < 64; k++)
            CHECK(xe_pt_lookup(vm, b + k * SZ_4K, NULL) & ps64);
        CHECK(xe_vm_unbind_range(&xe, vm, b + SZ_64K + SZ_4K, SZ_4K) == 0 && vm->pt_unit_splits == 1 && vm->pt_splits == 0);
        for (k = 0; k < 64; k++) {
            const u64 e = xe_pt_lookup(vm, b + k * SZ_4K, NULL);

            /* the second unit: no hint left, and its second page gone; the others as they were */
            CHECK(!!(e & ps64) == (k / 16 != 1));
            CHECK(xlate(vm, b + k * SZ_4K) == (k == 17 ? none : xe_bo_addr(&xe, sysc, k * SZ_4K)));
        }
        CHECK(vm->nvmas == 2 && sysc->vmas == 2);
        /* a cut where a unit ends takes no hint away */
        CHECK(xe_vm_unbind_range(&xe, vm, b + 2 * SZ_64K, SZ_64K) == 0 && vm->pt_unit_splits == 1 && vm->nvmas == 3);
        CHECK((xe_pt_lookup(vm, b, NULL) & ps64) && (xe_pt_lookup(vm, b + 3 * SZ_64K + SZ_4K, NULL) & ps64));
        CHECK(maps_all(vm, b + 2 * SZ_64K, SZ_64K, none, SZ_4K) && maps_bo(&xe, vm, b + 3 * SZ_64K, SZ_64K, sysc, 3 * SZ_64K));
        /* a second cut through a unit that has lost its hint already */
        CHECK(xe_vm_unbind_range(&xe, vm, b + SZ_64K + 8 * SZ_4K, 2 * SZ_4K) == 0 && vm->pt_unit_splits == 1);
        CHECK(xe_vm_unbind_range(&xe, vm, b, SZ_2M) == 0 && vm->nvmas == 0 && vm->tables == base_tables && sysc->vmas == 0);

        /* system memory mapped by one 2 MiB entry: the entry becomes a table, the table loses one page */
        CHECK(xe_vm_bind(&xe, vm, s2, sys2m, 0, SZ_2M, 0) == 0 && level_at(vm, s2 + SZ_1M) == 1);
        tables = vm->tables;
        splits = vm->pt_splits;
        units = vm->pt_unit_splits;
        CHECK(xe_vm_unbind_range(&xe, vm, s2 + 5 * SZ_64K + 3 * SZ_4K, SZ_4K) == 0);
        CHECK(vm->pt_splits == splits + 1 && vm->pt_unit_splits == units + 1 && vm->tables == tables + 1);
        CHECK(level_at(vm, s2) == 0 && maps_bo(&xe, vm, s2, 5 * SZ_64K + 3 * SZ_4K, sys2m, 0));
        CHECK(xlate(vm, s2 + 5 * SZ_64K + 3 * SZ_4K) == none);
        CHECK(maps_bo(&xe, vm, s2 + 5 * SZ_64K + 4 * SZ_4K, SZ_2M - 5 * SZ_64K - 4 * SZ_4K, sys2m, 5 * SZ_64K + 4 * SZ_4K));
        for (k = 0; k < 32; k++)
            CHECK(!!(xe_pt_lookup(vm, s2 + k * SZ_64K + SZ_4K, NULL) & ps64) == (k != 5));
        CHECK(xe_vm_unbind_range(&xe, vm, s2, SZ_2M) == 0 && vm->nvmas == 0 && vm->tables == base_tables);

        /* the end taken out of such a mapping: the one cut is the lower one, and it is inside the entry and a unit */
        CHECK(xe_vm_bind(&xe, vm, s2, sys2m, 0, SZ_2M, 0) == 0 && level_at(vm, s2) == 1);
        /* (first with the tables damaged: an entry that holds nothing inside a mapping; the cut is refused and says so.
         * What the driver reads of a table is its own copy of the entries, so that is what is damaged.) */
        {
            struct xe_pt *pt = vm->root;
            u64 saved, *e;

            while (pt && pt->level > 1)
                pt = pt->children ? pt->children[(s2 >> (12 + 9 * pt->level)) & 511] : NULL;
            NEED(pt && pt->level == 1 && pt->shadow);
            e = &pt->shadow[(s2 >> 21) & 511];
            saved = *e;
            *e = xe_pt_empty_pte(vm, 1);
            splits = vm->pt_splits;
            heap = os->heap_live;
            CHECK(xe_vm_unbind_range(&xe, vm, s2 + SZ_4K, SZ_4K) == -XE_EIO && os->errors_logged == 1);
            CHECK(vm->nvmas == 1 && vm->pt_splits == splits && os->heap_live == heap);
            *e = saved;
            os->errors_logged = 0;
        }
        splits = vm->pt_splits;
        units = vm->pt_unit_splits;
        CHECK(xe_vm_unbind_range(&xe, vm, s2 + SZ_2M - 3 * SZ_4K, SZ_1G) == 0);
        CHECK(vm->pt_splits == splits + 1 && vm->pt_unit_splits == units + 1 && vm->nvmas == 1 && level_at(vm, s2) == 0);
        CHECK(maps_bo(&xe, vm, s2, SZ_2M - 3 * SZ_4K, sys2m, 0) && maps_all(vm, s2 + SZ_2M - 3 * SZ_4K, 3 * SZ_4K, none, SZ_4K));
        /* ... and the start of what is left: the one cut is the upper one, in a unit that still has the hint */
        CHECK(xe_vm_unbind_range(&xe, vm, s2 - SZ_1G, SZ_1G + 2 * SZ_64K + 10 * SZ_4K) == 0);
        CHECK(vm->pt_splits == splits + 1 && vm->pt_unit_splits == units + 2 && vm->nvmas == 1);
        CHECK(maps_all(vm, s2, 2 * SZ_64K + 10 * SZ_4K, none, SZ_4K) &&
              maps_bo(&xe, vm, s2 + 2 * SZ_64K + 10 * SZ_4K, SZ_2M - 2 * SZ_64K - 13 * SZ_4K, sys2m, 2 * SZ_64K + 10 * SZ_4K));
        CHECK(VMA(vm, s2 + SZ_1M)->bo_offset == 2 * SZ_64K + 10 * SZ_4K && VMA(vm, s2 + SZ_1M)->start == s2 + 2 * SZ_64K + 10 * SZ_4K);
        CHECK(xe_vm_unbind_range(&xe, vm, s2, SZ_2M) == 0 && vm->nvmas == 0 && vm->tables == base_tables && sys2m->vmas == 0);
        /* the end of a mapping in 64 KiB units, cut inside a unit: that unit loses the hint, the one before keeps it */
        CHECK(xe_vm_bind(&xe, vm, b, sysc, 0, 4 * SZ_64K, 0) == 0);
        CHECK(xe_vm_unbind_range(&xe, vm, b + 3 * SZ_64K + 10 * SZ_4K, SZ_1G) == 0);
        CHECK(!(xe_pt_lookup(vm, b + 3 * SZ_64K, NULL) & ps64) && (xe_pt_lookup(vm, b + 2 * SZ_64K, NULL) & ps64));
        CHECK(xe_vm_unbind_range(&xe, vm, b, SZ_2M) == 0 && vm->nvmas == 0 && vm->tables == base_tables && sysc->vmas == 0);

        /* video memory by a 2 MiB entry: whole 64 KiB units can be taken out, less cannot */
        CHECK(xe_vm_bind(&xe, vm, c, v2m, 0, SZ_2M, 0) == 0 && level_at(vm, c) == 1);
        tables = vm->tables;
        splits = vm->pt_splits;
        vsplits = vm->vma_splits;
        CHECK(xe_vm_unbind_range(&xe, vm, c + SZ_4K, SZ_4K) == -XE_EINVAL);
        CHECK(xe_vm_unbind_range(&xe, vm, c + SZ_64K, SZ_4K) == -XE_EINVAL);
        CHECK(xe_vm_unbind_range(&xe, vm, c - SZ_64K, SZ_64K + SZ_4K) == -XE_EINVAL);
        /* (the lower end alone inside a unit, and the upper end alone) */
        CHECK(xe_vm_unbind_range(&xe, vm, c + SZ_2M - SZ_4K, SZ_1G + SZ_4K) == -XE_EINVAL);
        CHECK(xe_vm_unbind_range(&xe, vm, c - SZ_1G, SZ_1G + 3 * SZ_4K) == -XE_EINVAL);
        CHECK(vm->nvmas == 1 && vm->pt_splits == splits && vm->vma_splits == vsplits && level_at(vm, c) == 1 &&
              vm->tables == tables && v2m->vmas == 1);
        CHECK(xe_vm_unbind_range(&xe, vm, c + SZ_64K, 2 * SZ_64K) == 0);
        CHECK(vm->nvmas == 2 && vm->pt_splits == splits + 1 && vm->tables == tables + 1 && v2m->vmas == 2);
        CHECK(maps_bo(&xe, vm, c, SZ_64K, v2m, 0) && maps_all(vm, c + SZ_64K, 2 * SZ_64K, none, SZ_4K) &&
              maps_bo(&xe, vm, c + 3 * SZ_64K, SZ_2M - 3 * SZ_64K, v2m, 3 * SZ_64K));
        /* what is left is whole units with the hint, as the card wants video memory */
        for (k = 0; k < 512; k++)
            CHECK(!!(xe_pt_lookup(vm, c + k * SZ_4K, NULL) & ps64) == (k < 16 || k >= 48));
        CHECK((xe_pt_lookup(vm, c, NULL) & (XE_PPGTT_PTE_DM | XE_PAGE_RW)) == (XE_PPGTT_PTE_DM | XE_PAGE_RW));
        CHECK(xe_vm_unbind_range(&xe, vm, c + 3 * SZ_64K + SZ_4K, SZ_64K) == -XE_EINVAL && vm->nvmas == 2);
        CHECK(xe_vm_unbind_range(&xe, vm, c, SZ_2M) == 0 && vm->nvmas == 0 && vm->tables == base_tables && v2m->vmas == 0);
        /* the end taken out of it: the lower cut alone replaces the entry, and what stays is whole units */
        CHECK(xe_vm_bind(&xe, vm, c, v2m, 0, SZ_2M, 0) == 0 && level_at(vm, c) == 1);
        splits = vm->pt_splits;
        units = vm->pt_unit_splits;
        CHECK(xe_vm_unbind_range(&xe, vm, c + 30 * SZ_64K, SZ_1G) == 0);
        CHECK(vm->pt_splits == splits + 1 && vm->pt_unit_splits == units && vm->nvmas == 1 && level_at(vm, c) == 0);
        CHECK(maps_bo(&xe, vm, c, 30 * SZ_64K, v2m, 0) && maps_all(vm, c + 30 * SZ_64K, 2 * SZ_64K, none, SZ_4K));
        CHECK(xe_pt_lookup(vm, c + 29 * SZ_64K + SZ_4K, NULL) & ps64);
        CHECK(xe_vm_unbind_range(&xe, vm, c, SZ_2M) == 0 && vm->nvmas == 0 && vm->tables == base_tables && v2m->vmas == 0);

        /* video memory by a 1 GiB entry: two entries are replaced on the way down to the unit that goes */
        CHECK(xe_vm_bind(&xe, vm, g, v1g, 0, SZ_1G + SZ_2M, XE_VMA_READ_ONLY) == 0);
        CHECK(level_at(vm, g) == 2 && level_at(vm, g + SZ_1G) == 1);
        tables = vm->tables;
        splits = vm->pt_splits;
        CHECK(xe_vm_unbind_range(&xe, vm, g + 512ull * SZ_1M + 7 * SZ_64K, SZ_64K) == 0);
        CHECK(vm->pt_splits == splits + 2 && vm->tables == tables + 2 && vm->nvmas == 2 && v1g->vmas == 2);
        CHECK(level_at(vm, g) == 1 && level_at(vm, g + 512ull * SZ_1M) == 0 && level_at(vm, g + 514ull * SZ_1M) == 1 &&
              level_at(vm, g + SZ_1G) == 1);
        CHECK(xlate(vm, g) == xe_bo_addr(&xe, v1g, 0) && xlate(vm, g + SZ_1G - SZ_4K) == xe_bo_addr(&xe, v1g, SZ_1G - SZ_4K));
        CHECK(maps_bo(&xe, vm, g + 512ull * SZ_1M, 7 * SZ_64K, v1g, 512ull * SZ_1M) &&
              maps_all(vm, g + 512ull * SZ_1M + 7 * SZ_64K, SZ_64K, none, SZ_4K) &&
              maps_bo(&xe, vm, g + 512ull * SZ_1M + 8 * SZ_64K, SZ_2M - 8 * SZ_64K, v1g, 512ull * SZ_1M + 8 * SZ_64K));
        CHECK(xlate(vm, g + SZ_1G + SZ_1M) == xe_bo_addr(&xe, v1g, SZ_1G + SZ_1M));
        /* the pieces keep what the mapping was: read-only */
        CHECK(!(xe_pt_lookup(vm, g + 512ull * SZ_1M, NULL) & XE_PAGE_RW) && !(xe_pt_lookup(vm, g, NULL) & XE_PAGE_RW));
        for (n = 0; n < 512; n += 37)
            CHECK(xlate(vm, g + n * (u64)SZ_2M + 5 * SZ_4K) == (n == 256 ? xe_bo_addr(&xe, v1g, n * (u64)SZ_2M + 5 * SZ_4K) :
                                                               xe_bo_addr(&xe, v1g, n * (u64)SZ_2M + 5 * SZ_4K)));
        /* a cut where a 2 MiB entry ends, inside what was the 1 GiB entry: nothing more is replaced */
        splits = vm->pt_splits;
        CHECK(xe_vm_unbind_range(&xe, vm, g + 4 * SZ_2M, 2 * SZ_2M) == 0 && vm->pt_splits == splits && vm->nvmas == 3);
        CHECK(xlate(vm, g + 4 * SZ_2M) == none && xlate(vm, g + 6 * SZ_2M) == xe_bo_addr(&xe, v1g, 6 * SZ_2M));
        CHECK(xe_vm_unbind_range(&xe, vm, g, 2ull * SZ_1G) == 0 && vm->nvmas == 0 && vm->tables == base_tables && v1g->vmas == 0);

        /*
         * Mesa's null heap: 8 GiB that map nothing, a buffer mapped into the middle of it, "unbound" by mapping
         * nothing over it again, and all of it gone with one unmap.
         */
        CHECK(xe_vm_bind(&xe, vm, nh, NULL, 0, 8ull * SZ_1G, XE_VMA_NULL) == 0 && level_at(vm, nh + SZ_1G) == 2);
        CHECK(maps_all(vm, nh, 8ull * SZ_1G, X_NULL, SZ_1G / 2) && vm->nvmas == 1);
        tables = vm->tables;
        splits = vm->pt_splits;
        units = vm->pt_unit_splits;
        {
            const u64 at = nh + 3ull * SZ_1G + 5 * SZ_64K + SZ_4K;

            CHECK(xe_vm_unbind_range(&xe, vm, at, 3 * SZ_4K) == 0 && xe_vm_bind(&xe, vm, at, small, 0, 3 * SZ_4K, 0) == 0);
            CHECK(vm->nvmas == 3 && vm->pt_splits == splits + 2 && vm->pt_unit_splits == units + 1 && vm->tables == tables + 2);
            CHECK(maps_bo(&xe, vm, at, 3 * SZ_4K, small, 0) && xlate(vm, at - SZ_4K) == X_NULL && xlate(vm, at + 3 * SZ_4K) == X_NULL);
            CHECK(maps_all(vm, nh, 8ull * SZ_1G, X_NULL, SZ_1G / 2 + SZ_4K) && level_at(vm, nh + 3ull * SZ_1G) == 0 &&
                  level_at(vm, nh + 3ull * SZ_1G + SZ_2M) == 1 && level_at(vm, nh + 2ull * SZ_1G) == 2 && level_at(vm, at) == 0);
            /* the unit the buffer lies in has no hint; the unit after it does */
            CHECK(!(xe_pt_lookup(vm, at - SZ_4K, NULL) & ps64) && !(xe_pt_lookup(vm, at + 4 * SZ_4K, NULL) & ps64) &&
                  (xe_pt_lookup(vm, at + SZ_64K, NULL) & ps64));
            /* nothing over the buffer again: three pages of nothing, among nothing */
            CHECK(xe_vm_unbind_range(&xe, vm, at, 3 * SZ_4K) == 0 && xe_vm_bind(&xe, vm, at, NULL, 0, 3 * SZ_4K, XE_VMA_NULL) == 0);
            CHECK(vm->nvmas == 3 && small->vmas == 0 && small->refs == 1 && maps_all(vm, at - SZ_64K, 4 * SZ_64K, X_NULL, SZ_4K));
            /* and a buffer over the seam of two of those pieces, and beyond the heap's end over nothing at all */
            CHECK(xe_vm_unbind_range(&xe, vm, at - SZ_4K, 2 * SZ_4K) == 0 && xe_vm_bind(&xe, vm, at - SZ_4K, small, 0, 2 * SZ_4K, 0) == 0);
            CHECK(vm->nvmas == 4 && maps_bo(&xe, vm, at - SZ_4K, 2 * SZ_4K, small, 0) && xlate(vm, at + SZ_4K) == X_NULL);
        }
        CHECK(xe_vm_unbind_range(&xe, vm, nh, 8ull * SZ_1G) == 0);
        CHECK(vm->nvmas == 0 && vm->tables == base_tables && small->vmas == 0 && xlate(vm, nh + SZ_1G) == none);

        /* a range that cuts two mappings and holds a third and a gap */
        CHECK(xe_vm_bind(&xe, vm, m, sys, 0, 4 * SZ_4K, 0) == 0 && xe_vm_bind(&xe, vm, m + 8 * SZ_4K, small, 0, 3 * SZ_4K, 0) == 0 &&
              xe_vm_bind(&xe, vm, m + 11 * SZ_4K, sys, 4 * SZ_4K, 4 * SZ_4K, 0) == 0);
        vsplits = vm->vma_splits;
        CHECK(xe_vm_unbind_range(&xe, vm, m + 4 * SZ_4K, 4 * SZ_4K) == 0 && vm->nvmas == 3 && vm->vma_splits == vsplits);
        CHECK(xe_vm_unbind_range(&xe, vm, m + 2 * SZ_4K, 11 * SZ_4K) == 0);
        CHECK(vm->nvmas == 2 && vma_count(vm) == 2 && vm->vma_splits == vsplits + 2 && small->vmas == 0 && sys->vmas == 2);
        CHECK(maps_bo(&xe, vm, m, 2 * SZ_4K, sys, 0) && maps_all(vm, m + 2 * SZ_4K, 11 * SZ_4K, none, SZ_4K) &&
              maps_bo(&xe, vm, m + 13 * SZ_4K, 2 * SZ_4K, sys, 6 * SZ_4K));
        CHECK(xe_vm_unbind_range(&xe, vm, m, SZ_2M) == 0 && vm->nvmas == 0 && vm->tables == base_tables);

        /* no memory, at each allocation a cut makes in turn: what is mapped stays mapped, every byte of it */
        CHECK(xe_vm_bind(&xe, vm, g, v1g, 0, SZ_1G, 0) == 0);
        heap = os->heap_live;
        for (n = 0; n < 12; n++) {
            const int total = os->heap_allocs;
            int ret;

            os->heap_fail_after = total + (int)n;
            ret = xe_vm_unbind_range(&xe, vm, g + 100ull * SZ_1M + SZ_64K, SZ_64K);
            os->heap_fail_after = -1;
            if (!ret)
                break;
            CHECK(ret == -XE_ENOMEM && vm->nvmas == 1 && v1g->vmas == 1 && v1g->refs == 2);
            CHECK(xlate(vm, g + 100ull * SZ_1M + SZ_64K) == xe_bo_addr(&xe, v1g, 100ull * SZ_1M + SZ_64K) &&
                  xlate(vm, g + 3 * SZ_4K) == xe_bo_addr(&xe, v1g, 3 * SZ_4K) &&
                  xlate(vm, g + SZ_1G - SZ_4K) == xe_bo_addr(&xe, v1g, SZ_1G - SZ_4K) &&
                  xlate(vm, g + 100ull * SZ_1M) == xe_bo_addr(&xe, v1g, 100ull * SZ_1M));
        }
        /* How many tries failed: one for each of the two mappings' records, one for each of the three things the
         * first new table is made of (its record, its list of children, its copy of its entries), and one for the
         * second table's record. The first table stays where the second could not be made (what is mapped stays
         * mapped through it), so the try after that makes only the second and has memory for all of it. */
        CHECK(n == 2 + 3 + 1 && vm->nvmas == 2 && xlate(vm, g + 100ull * SZ_1M + SZ_64K) == none && os->heap_live > heap);
        CHECK(xlate(vm, g + 100ull * SZ_1M) == xe_bo_addr(&xe, v1g, 100ull * SZ_1M));

        /* the address space goes with its mappings in pieces: every table and every hold on a buffer goes too */
        CHECK(xe_vm_destroy(&xe, vm) == 0 && xe.pt_pool.tables == 0 && v1g->vmas == 0 && v1g->refs == 1);
        vm = NULL;
    }
    CHECK(os->errors_logged == 0);
    xe_bo_put(&xe, sys);
    xe_bo_put(&xe, small);
    xe_bo_put(&xe, sysc);
    xe_bo_put(&xe, sys2m);
    xe_bo_put(&xe, v2m);
    xe_bo_put(&xe, v1g);
    CHECK(xe.bos_live == 0);
    xe_device_remove(&xe);
    check_clean(os, &xe);
    mock_destroy(os);
}

/* --- binds as a client makes them: replacing, cutting, queues ------------------------------------------------- */

static struct xe_vm *u_vm_of(const struct xe_file *xef, u32 vm)
{
    return xe_handle_lookup(&xef->vms, vm);
}

static struct xe_bo *u_bo_of(const struct xe_file *xef, u32 handle)
{
    return xe_handle_lookup(&xef->bos, handle);
}

/* Runs the batch at offset ofs of the client's batch buffer and waits for it. */
static int u_run(struct xe_device *xe, struct uclient *c, u32 ofs)
{
    int ret, spins = 0;

    do {
        ret = u_exec(xe, c->xef, c->q, L6_BATCH + ofs, 0, c->out);
        if (ret == -XE_EAGAIN)
            u_again(xe);
    } while (ret == -XE_EAGAIN && spins++ < 100000);
    return ret ? ret : u_wait(xe, c->xef, c->out, 1000000);
}

/*
 * Linux's low-latency hint (0.26.0): a queue made with it is one the GuC is told to answer with a high frequency at
 * once (the key SLPM_GT_FREQUENCY of its policy), a queue without it is told nothing of the kind, and the device
 * says whether it takes the hint. mode 1 is the config's low-latency=0 (no queue has it), mode 2 its low-latency=2
 * (every client's queue has it).
 */
static void test_low_latency(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient c;
    unsigned int mode;

    for (mode = 0; mode < 3; mode++) {
        struct drm_xe_engine_class_instance eci = { .engine_class = DRM_XE_ENGINE_CLASS_RENDER };
        struct drm_xe_exec_queue_create qc = { .width = 1, .num_placements = 1, .instances = UP(&eci),
                                               .flags = DRM_XE_EXEC_QUEUE_LOW_LATENCY_HINT };
        union { struct drm_xe_query_config c; u64 words[8]; } u;
        struct drm_xe_device_query dq = { .query = DRM_XE_DEVICE_QUERY_CONFIG, .size = sizeof(u.c) + 5 * 8, .data = UP(&u) };
        const struct xe_exec_queue *plain, *asked;
        const bool hinted = mode != 1, all = mode == 2;
        u32 q0;

        os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64, .no_low_latency = mode == 1, .all_low_latency = mode == 2 }, 0);
        if (!os || !uclient_open(xe, &c, T1, false))
            return;
        memset(&u, 0, sizeof(u));
        CHECK(UCALL(c.xef, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0);
        CHECK(!!(u.c.info[DRM_XE_QUERY_CONFIG_FLAGS] & DRM_XE_QUERY_CONFIG_FLAG_HAS_LOW_LATENCY) == hinted);
        CHECK(u.c.info[DRM_XE_QUERY_CONFIG_FLAGS] & DRM_XE_QUERY_CONFIG_FLAG_HAS_VRAM);

        /* the client's first queue was made without the hint; a second one with it (taken or not, never an error) */
        qc.vm_id = c.vm;
        CHECK(UCALL(c.xef, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == 0 && qc.exec_queue_id);
        plain = xe_handle_lookup(&c.xef->queues, c.q);
        asked = xe_handle_lookup(&c.xef->queues, qc.exec_queue_id);
        NEED(plain && asked);
        CHECK(!!(plain->flags & EXEC_QUEUE_FLAG_LOW_LATENCY) == all && !!(asked->flags & EXEC_QUEUE_FLAG_LOW_LATENCY) == hinted);

        /* a job on each: the GuC hears of a queue's frequency only for one with the hint, and then just that */
        CHECK(uclient_store(xe, &c, 0, 1, 0x11a7) == 0 && c.d[1] == 0x11a7);
        q0 = c.q;
        c.q = qc.exec_queue_id;
        CHECK(uclient_store(xe, &c, 0x100, 2, 0x11a8) == 0 && c.d[2] == 0x11a8);
        c.q = q0;
        CHECK(os->ctx[plain->guc_id].policies == 1 && os->ctx[asked->guc_id].policies == 1);
        CHECK(os->ctx[plain->guc_id].freq_reqs == (all ? 1u : 0u) && os->ctx[asked->guc_id].freq_reqs == (hinted ? 1u : 0u));
        CHECK(os->ctx[plain->guc_id].freq_req == (all ? SLPC_CTX_FREQ_REQ_IS_COMPUTE : 0u));
        CHECK(os->ctx[asked->guc_id].freq_req == (hinted ? SLPC_CTX_FREQ_REQ_IS_COMPUTE : 0u));
        CHECK(os->ct_refusals == 0 && os->errors_logged == 0);

        xe_file_close(xe, c.xef);
        done6(os, xe);
    }
}

static void test_level9_binds(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient c;
    struct xe_file *f;
    struct xe_vm *v;
    const u64 A = L6_HOLE, B = L6_BASE + 64 * SZ_2M, N = L6_BASE + 8ull * SZ_1G;
    u32 big, other, v2m, bq, bq2, s1, tl, *cs, i, inv;
    volatile u32 *bigp, *otherp;
    unsigned int mode;

    for (mode = 0; mode < 2; mode++) {
        /* mode 1 is the control: mappings change without the card being told */
        os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64 }, 0);
        if (!os || !uclient_open(xe, &c, T1, false))
            return;
        xe->opt.mem_no_inval = mode;
        f = c.xef;
        v = u_vm_of(f, c.vm);
        big = U_SYS(xe, f, 16 * SZ_4K);
        other = U_SYS(xe, f, 4 * SZ_4K);
        bigp = u_map(xe, f, big);
        otherp = u_map(xe, f, other);
        if (!big || !other || !bigp || !otherp) {
            CHECK(big && other && bigp && otherp);
            return;
        }
        /*
         * A process's mapping where nothing was mapped: the card is not told to drop what it cached of the range
         * (XE_VMA_LAZY), though the engine has "nothing here" cached for it, as after this store that went nowhere.
         * The next job drops what the engine cached before its batch runs: the stores below arrive.
         */
        cs = bb_sdi(c.bb, A + 8, 0x5ca7);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(u_run(xe, &c, 0) == 0);
        inv = v->invalidations;
        i = (u32)os->ct_range_invalidations;
        CHECK(u_bind(xe, f, c.vm, big, A, 16 * SZ_4K) == 0);
        CHECK(v->invalidations == inv && (u32)os->ct_range_invalidations == i && bigp[2] == 0);

        /* a mapping over the middle of another: the middle is replaced, the rest stays where it was */
        cs = c.bb;
        for (i = 0; i < 16; i++)
            cs = bb_sdi(cs, A + i * SZ_4K + 8, 0xa000 + i);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(u_run(xe, &c, 0) == 0);
        for (i = 0; i < 16; i++)
            CHECK(bigp[i * 1024 + 2] == 0xa000 + i);
        CHECK(os->stale_tlb_uses == 0);
        {
            const struct drm_xe_vm_bind_op op = { .obj = other, .addr = A + 6 * SZ_4K, .range = 2 * SZ_4K,
                                                  .obj_offset = SZ_4K };

            CHECK(u_bind_op(xe, f, c.vm, &op) == 0 && v->nvmas == 6 && v->vma_splits == 2);
        }
        CHECK(u_bo_of(f, big)->vmas == 2 && u_bo_of(f, other)->vmas == 1);
        cs = c.bb;
        for (i = 0; i < 16; i++)
            cs = bb_sdi(cs, A + i * SZ_4K + 12, 0xb000 + i);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(u_run(xe, &c, 0) == 0);
        for (i = 0; i < 16; i++) {
            const bool replaced = i == 6 || i == 7;

            /* (the batch's first job flushed what the engine had cached, so the control shows nothing here) */
            CHECK(bigp[i * 1024 + 3] == (replaced ? 0 : 0xb000 + i));
            if (replaced)
                CHECK(otherp[(i - 5) * 1024 + 3] == 0xb000 + i);
        }
        CHECK(otherp[3] == 0 && otherp[3 * 1024 + 3] == 0);

        /*
         * Part of a mapping taken away under a batch that is on the engine: it has stored through the page, waits,
         * and stores through it again. The second store must go nowhere; one through the page next to it, which
         * stays mapped, must arrive.
         */
        c.s[0] = 0;
        cs = bb_sdi(c.bb + 0x100, A + 2 * SZ_4K + 16, 0xc001);
        cs = bb_sema(cs, L6_SYNC, 1);
        cs = bb_sdi(cs, A + 2 * SZ_4K + 16, 0xc002);
        cs = bb_sdi(cs, A + 3 * SZ_4K + 16, 0xc003);
        cs = bb_sdi(cs, L6_DATA + 40, 0xc004);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(u_exec(xe, f, c.q, L6_BATCH + 0x400, 0, c.out) == 0);
        for (i = 0; i < 100000 && bigp[2 * 1024 + 4] != 0xc001; i++)
            u_again(xe);
        CHECK(bigp[2 * 1024 + 4] == 0xc001 && u_peek(xe, f, c.out) == -XE_ETIME);
        inv = v->invalidations;
        CHECK(u_unbind(xe, f, c.vm, A + 2 * SZ_4K, SZ_4K) == 0 && v->nvmas == 7);
        CHECK(v->invalidations == inv + (mode ? 0 : 1));
        if (!mode)
            CHECK(os->last_inval_start == A + 2 * SZ_4K && os->last_inval_length == SZ_4K);
        c.s[0] = 1;
        CHECK(u_wait(xe, f, c.out, 1000000) == 0 && c.d[10] == 0xc004 && bigp[3 * 1024 + 4] == 0xc003);
        /* with the card told, the store was dropped; in the control it went to the page that had been unmapped */
        CHECK(bigp[2 * 1024 + 4] == (mode ? 0xc002 : 0xc001));

        /* the same under a batch that waits, with a mapping put over the page: the store must find the new buffer */
        c.s[1] = 0;
        cs = bb_sdi(c.bb + 0x200, A + 9 * SZ_4K + 20, 0xd001);
        cs = bb_sema(cs, L6_SYNC + 4, 1);
        cs = bb_sdi(cs, A + 9 * SZ_4K + 20, 0xd002);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(u_exec(xe, f, c.q, L6_BATCH + 0x800, 0, c.out) == 0);
        for (i = 0; i < 100000 && bigp[9 * 1024 + 5] != 0xd001; i++)
            u_again(xe);
        {
            const struct drm_xe_vm_bind_op op = { .obj = other, .addr = A + 9 * SZ_4K, .range = SZ_4K };

            CHECK(u_bind_op(xe, f, c.vm, &op) == 0);
        }
        c.s[1] = 1;
        CHECK(u_wait(xe, f, c.out, 1000000) == 0);
        CHECK(bigp[9 * 1024 + 5] == (mode ? 0xd002 : 0xd001) && otherp[5] == (mode ? 0 : 0xd002));
        CHECK(os->stale_tlb_uses == 0 && os->errors_logged == 0);

        if (mode) {
            xe_file_close(xe, f);
            done6(os, xe);
            continue;
        }

        /* a 2 MiB entry that is cut: the card is told to forget all of what the entry mapped, not just the hole */
        v2m = U_HIDDEN(xe, f, SZ_2M);
        NEED(v2m != 0);
        CHECK(u_bind(xe, f, c.vm, v2m, B, SZ_2M) == 0 && level_at(v, B) == 1);
        CHECK(u_unbind(xe, f, c.vm, B + 3 * SZ_64K, SZ_64K) == 0 && v->pt_splits == 1 && level_at(v, B) == 0);
        CHECK(os->last_inval_start <= B && os->last_inval_start + os->last_inval_length >= B + SZ_2M);
        CHECK(xlate(v, B + 3 * SZ_64K) == X_NULL && xlate(v, B + 4 * SZ_64K) == xe_bo_addr(xe, u_bo_of(f, v2m), 4 * SZ_64K));
        /* a range with nothing in it: nothing to forget, and nothing asked */
        inv = v->invalidations;
        CHECK(u_unbind(xe, f, c.vm, B + 3 * SZ_64K, SZ_64K) == 0 && u_unbind(xe, f, c.vm, N, SZ_1G) == 0 && v->invalidations == inv);
        /* one range over several mappings: one request */
        CHECK(u_unbind(xe, f, c.vm, B, SZ_2M) == 0 && v->invalidations == inv + 1 && u_bo_of(f, v2m)->vmas == 0);
        CHECK(os->last_inval_start <= B && os->last_inval_start + os->last_inval_length >= B + SZ_2M);

        /* an array of operations, one of which cannot be done: what the call mapped is emptied again */
        {
            struct drm_xe_vm_bind_op ops[3];
            struct drm_xe_vm_bind b = { .vm_id = c.vm, .num_binds = 3, .vector_of_binds = UP(ops) };
            const u32 nvmas = v->nvmas, tables = v->tables;

            memset(ops, 0, sizeof(ops));
            ops[0] = (struct drm_xe_vm_bind_op){ .obj = v2m, .addr = B, .range = SZ_2M };
            ops[1] = (struct drm_xe_vm_bind_op){ .obj = other, .addr = B + SZ_1M, .range = SZ_4K };     /* cuts ops[0]'s */
            ops[2] = (struct drm_xe_vm_bind_op){ .obj = other, .addr = B + SZ_2M, .range = SZ_4K, .pat_index = 9 };
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_EINVAL && v->nvmas == nvmas);    /* checked before anything */
            ops[2].pat_index = 0;
            /* the second cuts a 64 KiB unit of the first, which is video memory: refused, and the first is taken back */
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_EINVAL && v->nvmas == nvmas && v->tables == tables);
            CHECK(u_bo_of(f, v2m)->vmas == 0 && xlate(v, B) == X_NULL);
            ops[1].addr = B + SZ_2M + SZ_64K;
            ops[2] = (struct drm_xe_vm_bind_op){ .addr = B + SZ_64K, .range = SZ_64K, .op = DRM_XE_VM_BIND_OP_UNMAP };
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == 0 && v->nvmas == nvmas + 3 && u_bo_of(f, v2m)->vmas == 2);
            CHECK(u_unbind(xe, f, c.vm, B, 2 * SZ_2M) == 0 && v->nvmas == nvmas && v->tables == tables);
        }

        /* bind queues: a name for binds, and nothing on the card */
        {
            struct drm_xe_engine_class_instance eci[2] = { { .engine_class = DRM_XE_ENGINE_CLASS_VM_BIND },
                                                            { .engine_class = DRM_XE_ENGINE_CLASS_VM_BIND } };
            struct drm_xe_exec_queue_create qc = { .width = 1, .num_placements = 1, .instances = UP(eci), .vm_id = c.vm };
            struct drm_xe_ext_set_property ext = { .property = DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY, .value = 1 };
            struct drm_xe_exec_queue_get_property gp = { .property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN };
            struct drm_xe_vm_bind b = { .vm_id = c.vm };
            struct drm_xe_sync sy[2];
            const u32 ids = xe->guc.submission_state.queues, uq = xe->user_queues;
            const int ctx = mock_registered_contexts(os);

            qc.width = 2;
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == -XE_EINVAL);
            qc.width = 1;
            qc.num_placements = 2;
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == -XE_EINVAL);
            qc.num_placements = 1;
            eci[0].engine_instance = 1;
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == -XE_EINVAL);
            eci[0].engine_instance = 0;
            eci[0].gt_id = 1;
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == -XE_EINVAL);
            eci[0].gt_id = 0;
            qc.flags = 2;                               /* (1 is the low-latency hint: test_low_latency) */
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == -XE_EINVAL);
            qc.flags = 0;
            /* its extensions are checked like any queue's */
            qc.extensions = UP(&ext);
            ext.value = 3;
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == -XE_EINVAL);
            ext.value = 2;
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == -XE_EPERM);
            ext.value = 1;
            os->user_bad_addr = UP(&ext);
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == -XE_EFAULT);
            os->user_bad_addr = 0;
            CHECK(f->queues.used == 1);
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == 0 && (bq = qc.exec_queue_id) == 2);
            /* the address space named with it does not matter (Mesa leaves its own there), nor that there is none */
            qc.extensions = 0;
            qc.vm_id = 77;
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == 0 && (bq2 = qc.exec_queue_id) == 3);
            CHECK(xe->guc.submission_state.queues == ids && xe->user_queues == uq && mock_registered_contexts(os) == ctx);
            CHECK(v->queues == 1 && f->queues.used == 3);
            /* no memory for one */
            os->heap_fail_after = os->heap_allocs;
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == -XE_ENOMEM && f->queues.used == 3);
            os->heap_fail_after = -1;

            /* not for batches */
            CHECK(u_exec(xe, f, bq, L6_BATCH, 0, c.out) == -XE_EINVAL && u_exec(xe, f, bq, 0, 0, c.out) == -XE_EINVAL);
            gp.exec_queue_id = bq;
            gp.value = 9;
            CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, gp) == 0 && gp.value == 0);

            /* named in a bind; a queue that is not a bind queue, or is no queue, is refused before anything is done */
            b.num_binds = 1;
            b.bind = (struct drm_xe_vm_bind_op){ .obj = other, .addr = B, .range = SZ_4K };
            b.exec_queue_id = c.q;
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_EINVAL && xlate(v, B) == X_NULL);
            b.exec_queue_id = 9;
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_ENOENT && xlate(v, B) == X_NULL);
            b.exec_queue_id = bq;
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == 0 && xlate(v, B) == xe_bo_addr(xe, u_bo_of(f, other), 0));
            /* a bind without operations: "tell me when the queue's binds are done", which they are */
            s1 = u_sync(xe, f, 0);
            tl = u_sync(xe, f, 0);
            sy[0] = u_sy(s1, 0, true);
            sy[1] = u_sy(tl, 4, true);
            b.num_binds = 0;
            b.num_syncs = 2;
            b.syncs = UP(sy);
            b.exec_queue_id = bq2;
            CHECK(u_peek(xe, f, s1) == -XE_EINVAL);
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == 0 && u_peek(xe, f, s1) == 0 && u_tl_query(xe, f, tl, 0) == 4);
            b.exec_queue_id = 0;
            sy[1] = u_sy(tl, 5, true);
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == 0 && u_tl_query(xe, f, tl, 0) == 5);
            /* destroyed like any queue; the other is left to the close */
            CHECK(u_queue_destroy(xe, f, bq) == 0 && f->queues.used == 2 && u_queue_destroy(xe, f, bq) == -XE_ENOENT);
            b.exec_queue_id = bq;
            CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_ENOENT);
            CHECK(xe->guc.submission_state.queues == ids && xe->user_queues == uq);
        }

        /* the card never confirms forgetting a range that was cut out: it is unmapped, and its memory is kept */
        {
            const u32 bos = xe->bos_live;

            CHECK(u_bind(xe, f, c.vm, v2m, B + SZ_2M, SZ_2M) == 0);
            os->guc_drop_range_inval = true;
            CHECK(u_unbind(xe, f, c.vm, B + SZ_2M + SZ_64K, SZ_64K) == -XE_ETIMEDOUT);
            os->guc_drop_range_inval = false;
            CHECK(v->leaked >= 1 && v->zombie_vmas && xlate(v, B + SZ_2M + SZ_64K) == X_NULL);
            CHECK(xlate(v, B + SZ_2M) == xe_bo_addr(xe, u_bo_of(f, v2m), 0) && u_bo_of(f, v2m)->vmas == 3);
            CHECK(os->errors_logged > 0);
            os->errors_logged = 0;
            /* the buffer's handle goes, the address space goes: then the memory does */
            CHECK(u_close(xe, f, v2m) == 0 && xe->bos_live == bos);
        }
        xe_file_close(xe, f);
        CHECK(xe->nfiles == 0 && xe->bos_live == 2 && xe->user_queues == 0);
        done6(os, xe);
    }
}

/* --- user pointers -------------------------------------------------------------------------------------------- */

static int u_userptr(struct xe_device *xe, struct xe_file *xef, u32 vm, u64 addr, void *mem, u64 range, u32 flags)
{
    const struct drm_xe_vm_bind_op op = { .addr = addr, .range = range, .userptr = UP(mem), .flags = flags,
                                          .op = DRM_XE_VM_BIND_OP_MAP_USERPTR };

    return u_bind_op(xe, xef, vm, &op);
}

static void test_level9_userptr(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient c;
    struct xe_file *f, *own = NULL;
    struct xe_vm *v;
    const u64 P = L6_HOLE, P2 = L6_HOLE + 8 * SZ_2M;
    void *mem = NULL, *mem2 = NULL;
    volatile u32 *m;
    u32 *cs, i, bos, handles;
    int heap, n;

    os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64, .client_sysmem_mb = 8 }, 0);
    if (!os || !uclient_open(xe, &c, T1, true))
        return;
    f = c.xef;
    v = u_vm_of(f, c.vm);
    CHECK(posix_memalign(&mem, 4096, 8 * SZ_4K) == 0 && posix_memalign(&mem2, SZ_2M, SZ_2M) == 0);
    if (!mem || !mem2)
        return;
    m = mem;
    for (i = 0; i < 8 * 1024; i++)
        m[i] = 0x70000000 + i;
    heap = os->heap_live;
    bos = xe->bos_live;
    handles = f->bos.used;

    /* what the call refuses, and nothing is pinned */
    {
        struct drm_xe_vm_bind_op op = { .addr = P, .range = 4 * SZ_4K, .userptr = UP(mem), .op = DRM_XE_VM_BIND_OP_MAP_USERPTR };
        struct drm_xe_vm_bind_op bad;

#define BAD_U(field_, value_, err_)                                     \
        do {                                                            \
            bad = op;                                                   \
            bad.field_ = value_;                                        \
            CHECK(u_bind_op(xe, f, c.vm, &bad) == (err_));              \
        } while (0)
        BAD_U(obj, c.data, -XE_EINVAL);                                 /* a user pointer is not a buffer */
        BAD_U(pat_index, 1, -XE_EINVAL);                                /* the card must see it coherently */
        BAD_U(userptr, UP(mem) + 8, -XE_EINVAL);
        BAD_U(userptr, 0, -XE_EINVAL);
        BAD_U(range, 0, -XE_EINVAL);
        BAD_U(range, SZ_4K + 16, -XE_EINVAL);
        BAD_U(addr, P + 4, -XE_EINVAL);
        BAD_U(flags, DRM_XE_VM_BIND_FLAG_NULL, -XE_EINVAL);
        BAD_U(range, 16ull * SZ_1M, -XE_ENOSPC);                        /* more than clients may hold */
#undef BAD_U
        os->user_pin_fail = true;
        CHECK(u_bind_op(xe, f, c.vm, &op) == -XE_EFAULT);               /* not the process's to pin */
        os->user_pin_fail = false;
        os->user_bad_addr = UP(mem);
        CHECK(u_bind_op(xe, f, c.vm, &op) == -XE_EFAULT);
        os->user_bad_addr = 0;
        CHECK(os->user_pins_total == 0 && os->heap_live == heap && xe->bos_live == bos && xe->sysmem_user_bytes == 3 * SZ_4K - SZ_4K);
    }
    /* the driver's own client has no memory of its own */
    CHECK(xe_file_open(xe, NULL, false, &own) == 0);
    if (own) {
        const u32 ovm = u_vm(xe, own, 0);

        CHECK(ovm && u_userptr(xe, own, ovm, P, mem, SZ_4K, 0) == -XE_EINVAL && os->user_pins_total == 0);
        xe_file_close(xe, own);
    }
    /* the buffer layer refuses by itself what the call's checks keep from it: the layer below is not even asked */
    {
        struct xe_bo *ub = NULL;

        CHECK(xe_bo_create_userptr(xe, T1, UP(mem) + 8, SZ_4K, false, &ub) == -XE_EINVAL && !ub);
        CHECK(xe_bo_create_userptr(xe, T1, UP(mem), SZ_4K + 8, false, &ub) == -XE_EINVAL && !ub);
        CHECK(xe_bo_create_userptr(xe, NULL, UP(mem), SZ_4K, false, &ub) == -XE_EINVAL && !ub);
        CHECK(xe_bo_create_userptr(xe, T1, 0, SZ_4K, false, &ub) == -XE_EINVAL &&
              xe_bo_create_userptr(xe, T1, UP(mem), 0, false, &ub) == -XE_EINVAL && !ub);
        CHECK(os->user_bad_pins == 0 && os->user_pins_total == 0 && os->heap_live == heap);
    }

    /* mapped: pinned, counted, in the tables page by page, and no handle is made for it */
    NEED(u_userptr(xe, f, c.vm, P, mem, 8 * SZ_4K, 0) == 0);
    CHECK(os->user_pins_live == 1 && os->user_pins_ro == 0 && os->user_pinned_bytes == 8 * SZ_4K && xe->userptr_pins == 1);
    CHECK(xe->bos_live == bos + 1 && f->bos.used == handles && xe->sysmem_user_bytes == 2 * SZ_4K + 8 * SZ_4K && v->nvmas == 4);
    {
        const struct xe_vma *vma = xe_vm_find_vma(v, P);

        CHECK(vma && vma->bo && (vma->bo->flags & XE_BO_FLAG_USERPTR) && vma->bo->refs == 1 && vma->bo->vmas == 1 &&
              vma->bo->dma.npages == 8 && !vma->bo->dma.cpu && vma->end == P + 8 * SZ_4K);
        for (i = 0; vma && i < 8; i++)
            CHECK(xlate(v, P + i * SZ_4K) == bo_page(vma->bo, i) && (xe_pt_lookup(v, P + i * SZ_4K, NULL) & XE_PAGE_RW));
    }
    {
        /* an administrator's client is told how much is in use: the pinned memory is in it */
        struct drm_xe_device_query dq = { .query = DRM_XE_DEVICE_QUERY_MEM_REGIONS };
        union { struct drm_xe_query_mem_regions r; u8 b[256]; } u;

        dq.size = 8 + 2 * sizeof(struct drm_xe_mem_region);
        dq.data = UP(&u);
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && u.r.mem_regions[0].used == 10 * SZ_4K);
    }
    /* the card reads it and writes it; the process sees what the card wrote */
    cs = c.bb;
    for (i = 0; i < 8; i++) {
        *cs++ = (0x2eu << 23) | 3u;                                     /* MI_COPY_MEM_MEM: to the data page */
        *cs++ = lower_32_bits(L6_DATA + 4 * i);
        *cs++ = upper_32_bits(L6_DATA + 4 * i);
        *cs++ = lower_32_bits(P + i * SZ_4K + 12);
        *cs++ = upper_32_bits(P + i * SZ_4K + 12);
        cs = bb_sdi(cs, P + i * SZ_4K + 16, 0xee00 + i);
    }
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(u_run(xe, &c, 0) == 0);
    for (i = 0; i < 8; i++)
        CHECK(c.d[i] == 0x70000000 + i * 1024 + 3 && m[i * 1024 + 4] == 0xee00 + i && m[i * 1024 + 5] == 0x70000000 + i * 1024 + 5);

    /* part of it unmapped: the pages stay pinned while any piece of the mapping is left */
    CHECK(u_unbind(xe, f, c.vm, P + 2 * SZ_4K, 3 * SZ_4K) == 0 && v->nvmas == 5 && os->user_pins_live == 1);
    CHECK(xlate(v, P + 2 * SZ_4K) == X_NULL && xlate(v, P + 4 * SZ_4K) == X_NULL && VMA(v, P + 5 * SZ_4K)->bo_offset == 5 * SZ_4K);
    CHECK(VBO(v, P)->vmas == 2 && VBO(v, P)->refs == 2 && xe->sysmem_user_bytes == 10 * SZ_4K);
    cs = bb_sdi(c.bb, P + 7 * SZ_4K + 20, 0xff07);
    cs = bb_sdi(cs, P + 3 * SZ_4K + 20, 0xff03);
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(u_run(xe, &c, 0) == 0 && m[7 * 1024 + 5] == 0xff07 && m[3 * 1024 + 5] == 0x70000000 + 3 * 1024 + 5);
    CHECK(u_unbind(xe, f, c.vm, P, 2 * SZ_4K) == 0 && os->user_pins_live == 1);
    CHECK(u_unbind(xe, f, c.vm, P + 5 * SZ_4K, 3 * SZ_4K) == 0 && os->user_pins_live == 0 && xe->userptr_pins == 0);
    /* (the queue keeps the fence of its last job) */
    CHECK(xe->bos_live == bos && xe->sysmem_user_bytes == 2 * SZ_4K && os->heap_live == heap + 1 && os->user_bad_unpins == 0);

    /* read-only: pinned for reading, and the card may only read it */
    CHECK(u_userptr(xe, f, c.vm, P, mem, 2 * SZ_4K, DRM_XE_VM_BIND_FLAG_READONLY) == 0 && os->user_pins_ro == 1);
    CHECK(!(xe_pt_lookup(v, P, NULL) & XE_PAGE_RW) && (xe_pt_lookup(v, P, NULL) & XE_PAGE_PRESENT));
    /* something else mapped over it: it is replaced, and unpinned */
    CHECK(u_bind(xe, f, c.vm, c.data, P, SZ_4K) == 0 && os->user_pins_live == 1 && v->nvmas == 5);
    CHECK(u_bind(xe, f, c.vm, c.data, P + SZ_4K, SZ_4K) == 0 && os->user_pins_live == 0 && v->nvmas == 5);
    CHECK(u_unbind(xe, f, c.vm, P, 2 * SZ_4K) == 0 && xe->bos_live == bos);
    /* the same memory twice, at two addresses: two pins; and a user pointer over a user pointer */
    CHECK(u_userptr(xe, f, c.vm, P, mem, 4 * SZ_4K, 0) == 0 && u_userptr(xe, f, c.vm, P + SZ_64K, mem, 4 * SZ_4K, 0) == 0);
    CHECK(os->user_pins_live == 2 && xe->sysmem_user_bytes == 10 * SZ_4K);
    CHECK(u_userptr(xe, f, c.vm, P, (u8 *)mem + 4 * SZ_4K, 4 * SZ_4K, 0) == 0 && os->user_pins_live == 2);
    CHECK(xlate(v, P) == bo_page(VBO(v, P), 0) && xlate(v, P) != xlate(v, P + SZ_64K));
    /* as much as clients may hold, and no more */
    CHECK(u_userptr(xe, f, c.vm, P2, mem2, SZ_2M, 0) == 0 && os->user_pins_live == 3);
    CHECK(u_userptr(xe, f, c.vm, P2 + SZ_2M, mem2, SZ_2M, 0) == 0 && u_userptr(xe, f, c.vm, P2 + 2 * SZ_2M, mem2, SZ_2M, 0) == 0);
    CHECK(u_userptr(xe, f, c.vm, P2 + 3 * SZ_2M, mem2, SZ_2M, 0) == -XE_ENOSPC && os->user_pins_live == 5);
    /* a buffer cannot be made either while that much is pinned */
    CHECK(!U_SYS(xe, f, SZ_2M) && g_uerr == -XE_ENOSPC);
    CHECK(u_unbind(xe, f, c.vm, P2, 3 * SZ_2M) == 0 && os->user_pins_live == 2);

    /* the driver's memory runs out at each allocation of the call: nothing stays pinned */
    for (n = 0; n < 12; n++) {
        const int total = os->heap_allocs;
        int ret;

        os->heap_fail_after = total + n;
        ret = u_userptr(xe, f, c.vm, P2, mem2, SZ_64K, 0);
        os->heap_fail_after = -1;
        if (!ret)
            break;
        CHECK(ret == -XE_ENOMEM && os->user_pins_live == 2 && xlate(v, P2) == X_NULL);
    }
    CHECK(n >= 3 && n < 12 && os->user_pins_live == 3);
    /* pinned memory that happens to be one piece is mapped as such: by the 64 KiB hint, and by a 2 MiB entry */
    CHECK(u_unbind(xe, f, c.vm, P2, SZ_64K) == 0);
    os->dma_contiguous = true;
    CHECK(u_userptr(xe, f, c.vm, P2, mem2, SZ_2M, 0) == 0 && level_at(v, P2) == 1 && os->user_pins_live == 3);
    os->dma_contiguous = false;
    CHECK(u_unbind(xe, f, c.vm, P2 + SZ_64K, SZ_4K) == 0 && level_at(v, P2) == 0 && (xe_pt_lookup(v, P2, NULL) & XE_PTE_PS64) &&
          !(xe_pt_lookup(v, P2 + SZ_64K + SZ_4K, NULL) & XE_PTE_PS64) && os->user_pins_live == 3);

    /* the address space is destroyed with user pointers in it; the client goes with others */
    {
        const u32 vm2 = u_vm(xe, f, DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE);
        struct drm_xe_vm_destroy d = { .vm_id = vm2 };

        CHECK(vm2 && u_userptr(xe, f, vm2, P, mem, 8 * SZ_4K, 0) == 0 && os->user_pins_live == 4);
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_DESTROY, d) == 0 && os->user_pins_live == 3);
    }
    xe_file_close(xe, f);
    CHECK(os->user_pins_live == 0 && os->user_bad_unpins == 0 && xe->userptr_pins == 0 && xe->sysmem_user_bytes == 0);
    CHECK(xe->bos_live == 2 && os->errors_logged == 0);
    /* the memory is the test's again */
    m[0] = 1;
    free(mem);
    free(mem2);
    done6(os, xe);
}

/* --- what libdrm asks, the engine's clock, RC6, the whitelist's test entry ------------------------------------ */

/* What the model's card gives to any batch, changed at the two moments the test entry goes in and comes out. */
static u32 g_hook9_reg_in, g_hook9_reg_out;

static void hook9_checkpoint(struct xe_os *os, const char *what)
{
    if (strstr(what, "a test entry in a spare slot"))
        os->nonpriv_builtin_reg = g_hook9_reg_in;
    else if (strstr(what, "the test entry out of its slot"))
        os->nonpriv_builtin_reg = g_hook9_reg_out;
}

static void test_level9_misc(void)
{
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct xe_file *f = NULL;
    struct xe_options opt;
    struct ArcXeInfo info;

    os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64 }, 0);
    if (!os)
        return;
    CHECK(xe_file_open(xe, T1, false, &f) == 0);
    if (!f)
        return;

    /* an address the process does not have: the call fails with a fault, as it would in a kernel */
    {
        struct drm_syncobj_array sa = { .handles = 0x1000, .count_handles = 1 };

        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_RESET, sa) == -XE_EFAULT && os->user_wild_copies == 1);
    }
    /* DRM_IOCTL_VERSION: lengths always, text as far as the buffers reach */
    {
        struct drm_version dv;
        char name[8], date[16], desc[32];

        memset(&dv, 0, sizeof(dv));
        CHECK(UCALL(f, DRM_IOCTL_VERSION, dv) == 0 && dv.version_major == 1 && dv.version_minor == 1 &&
              dv.version_patchlevel == 0 && dv.name_len == 2 && dv.date_len == 8 && dv.desc_len == 17);
        memset(name, 'x', sizeof(name));
        memset(date, 'x', sizeof(date));
        memset(desc, 'x', sizeof(desc));
        dv.name = name;
        dv.date = date;
        dv.desc = desc;
        dv.date_len = 4;                /* a buffer too small gets what fits, and is told the whole length */
        dv.name_len = 8;
        dv.desc_len = 32;
        CHECK(UCALL(f, DRM_IOCTL_VERSION, dv) == 0 && !memcmp(name, "xexxxxxx", 8) && !memcmp(date, "2020xxxx", 8) &&
              !memcmp(desc, "Intel Xe Graphicsxxx", 20) && dv.name_len == 2 && dv.date_len == 8 && dv.desc_len == 17);
        os->user_bad_addr = UP(desc);
        CHECK(UCALL(f, DRM_IOCTL_VERSION, dv) == -XE_EFAULT);
        os->user_bad_addr = UP(name);
        CHECK(UCALL(f, DRM_IOCTL_VERSION, dv) == -XE_EFAULT);
        os->user_bad_addr = UP(date);
        CHECK(UCALL(f, DRM_IOCTL_VERSION, dv) == -XE_EFAULT);
        os->user_bad_addr = 0;
        CHECK(ARCXE_NR(DRM_IOCTL_VERSION) == 0 && xe_file_ioctl_size(0) == sizeof(dv) && sizeof(dv) == 64);
    }
    /* DRM_IOCTL_GET_CAP */
    {
        struct drm_get_cap cap = { .capability = DRM_CAP_SYNCOBJ_TIMELINE, .value = 7 };

        CHECK(UCALL(f, DRM_IOCTL_GET_CAP, cap) == 0 && cap.value == 1);
        cap = (struct drm_get_cap){ .capability = DRM_CAP_SYNCOBJ, .value = 7 };
        CHECK(UCALL(f, DRM_IOCTL_GET_CAP, cap) == 0 && cap.value == 1);
        cap = (struct drm_get_cap){ .capability = DRM_CAP_PRIME, .value = 7 };
        CHECK(UCALL(f, DRM_IOCTL_GET_CAP, cap) == 0 && cap.value == 0);
        cap = (struct drm_get_cap){ .capability = DRM_CAP_DUMB_BUFFER, .value = 7 };
        CHECK(UCALL(f, DRM_IOCTL_GET_CAP, cap) == -XE_EOPNOTSUPP && cap.value == 0);
        cap = (struct drm_get_cap){ .capability = DRM_CAP_TIMESTAMP_MONOTONIC, .value = 7 };
        CHECK(UCALL(f, DRM_IOCTL_GET_CAP, cap) == -XE_EOPNOTSUPP);
        CHECK(ARCXE_NR(DRM_IOCTL_GET_CAP) == 0x0c && ARCXE_NR(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT) == 0xca &&
              ARCXE_NR(DRM_IOCTL_SYNCOBJ_QUERY) == 0xcb && ARCXE_NR(DRM_IOCTL_SYNCOBJ_TRANSFER) == 0xcc &&
              ARCXE_NR(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL) == 0xcd);
        /* what cannot exist on a connection that is not a file is not a call at all */
        CHECK(xe_file_ioctl_size(ARCXE_NR(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD)) == 0 &&
              xe_file_ioctl_size(ARCXE_NR(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE)) == 0 &&
              xe_file_ioctl_size(ARCXE_NR(DRM_IOCTL_PRIME_HANDLE_TO_FD)) == 0 &&
              xe_file_ioctl_size(ARCXE_NR(DRM_IOCTL_PRIME_FD_TO_HANDLE)) == 0 &&
              xe_file_ioctl_size(ARCXE_NR(DRM_IOCTL_SYNCOBJ_EVENTFD)) == 0);
    }

    /* DRM_XE_DEVICE_QUERY_ENGINE_CYCLES */
    {
        struct drm_xe_query_engine_cycles ec = { .eci = { .engine_class = DRM_XE_ENGINE_CLASS_RENDER },
                                                 .clockid = ARCXE_CLOCK_ID };
        struct drm_xe_device_query dq = { .query = DRM_XE_DEVICE_QUERY_ENGINE_CYCLES };
        const int reads = os->timestamp_reads;
        u64 before, cycles, ns;

        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && dq.size == sizeof(ec) && sizeof(ec) == 40);
        dq.data = UP(&ec);
        before = xe_os_time_us();
        os->timestamp_step_us = 3;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && ec.width == 36 && os->timestamp_reads == reads + 3);
        os->timestamp_step_us = 0;
        /* the counter counts 19.2 MHz: 96 ticks in 5 us; the CPU's time was taken just before its lower half was read */
        CHECK(ec.cpu_timestamp >= before * 1000 && ec.cpu_timestamp <= (before + 20) * 1000);
        CHECK(ec.engine_cycles >= ec.cpu_timestamp / 1000 * 96 / 5 && ec.engine_cycles <= (ec.cpu_timestamp / 1000 + 12) * 96 / 5);
        /* how long the read of the lower half took: the two looks at the clock around it, and the read's own 3 us */
        CHECK(ec.cpu_delta >= 3000 && ec.cpu_delta <= 6000);
        CHECK(ec.eci.engine_class == DRM_XE_ENGINE_CLASS_RENDER && ec.clockid == ARCXE_CLOCK_ID);
        cycles = ec.engine_cycles;
        ns = ec.cpu_timestamp;
        xe_os_udelay(5000);
        ec.eci.engine_class = DRM_XE_ENGINE_CLASS_COPY;
        /* (the copy engine's own counter, which the model has that much ahead of the render engine's) */
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 &&
              ec.engine_cycles > cycles + MOCK_BCS_TIMESTAMP_LEAD + 5000 * 96 / 5 &&
              ec.engine_cycles < cycles + MOCK_BCS_TIMESTAMP_LEAD + 5200 * 96 / 5 && ec.cpu_timestamp > ns + 5000000);
        /* the upper half changes between the two reads of it: the pair is read again, and is of one moment */
        os->timestamp_offset = (1ull << 32) - (xe_os_time_us() + 4) * 96 / 5 - MOCK_BCS_TIMESTAMP_LEAD;
        os->timestamp_step_us = 2;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && os->timestamp_reads == reads + 3 + 3 + 5);
        CHECK((ec.engine_cycles >> 32) == 1 && (u32)ec.engine_cycles < 1000);
        /* ... every time: after three tries what there is is taken */
        os->timestamp_step_us = 300000000;
        os->timestamp_offset = 0;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && os->timestamp_reads == reads + 11 + 7);
        os->timestamp_step_us = 0;
        /* only what the query returns is written */
        ec.clockid = ARCXE_CLOCK_ID;
        ec.width = 0;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && ec.width == 36 && ec.clockid == ARCXE_CLOCK_ID);
        /* what it refuses: a clock the driver does not have, an engine it has not set up, a wrong size, a bad address */
        ec.clockid = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
        ec.clockid = ARCXE_CLOCK_ID;
        ec.eci.engine_class = DRM_XE_ENGINE_CLASS_COMPUTE;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
        ec.eci.engine_class = DRM_XE_ENGINE_CLASS_RENDER;
        ec.eci.engine_instance = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
        ec.eci.engine_instance = 0;
        ec.eci.gt_id = 1;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
        ec.eci.gt_id = 0;
        dq.size--;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EINVAL);
        dq.size++;
        os->user_bad_addr = UP(&ec);
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EFAULT);
        os->user_bad_addr = UP(&ec.engine_cycles);
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EFAULT);
        os->user_bad_addr = UP(&ec.cpu_timestamp);
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EFAULT);
        os->user_bad_addr = UP(&ec.cpu_delta);
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EFAULT);
        os->user_bad_addr = UP(&ec.width);
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EFAULT);
        os->user_bad_addr = 0;
        /* the GT cannot be woken */
        os->forcewake_dead = true;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == -XE_EIO);
        os->forcewake_dead = false;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0);
        /* the wells it woke are let go again, and nothing was read asleep */
        CHECK(xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0 && os->asleep_accesses == 0);
    }
    xe_file_close(xe, f);
    os->errors_logged = 0;
    done6(os, xe);

    /* RC6 given to the GuC and taken back: the two registers hold again what they held before */
    opt = (struct xe_options){ .pc_gucrc = 1 };
    os = fresh8();
    mock_poke32(os, RC_STATE.addr, 0x40000);
    mock_poke32(os, RC_CONTROL.addr, 0x08000000);
    os->gucrc_rc_state = 0x1;
    if (!up8_on(os, xe, 0, &opt))
        return;
    CHECK(os->gucrc && xe->guc.pc.gucrc && xe->guc.pc.rc_saved && xe->guc.pc.rc_state_found == 0x40000 &&
          xe->guc.pc.rc_control_found == 0x08000000);
    CHECK(mock_peek32(os, RC_STATE.addr) == 0x1 && mock_peek32(os, RC_CONTROL.addr) == 0x80040000);
    xe_device_remove(xe);
    CHECK(!os->gucrc && mock_peek32(os, RC_STATE.addr) == 0x40000 && mock_peek32(os, RC_CONTROL.addr) == 0x08000000);
    CHECK(xe->guc.pc.rc_restores == 1 && !xe->guc.pc.rc_saved);
    check_clean6(os, xe);
    /* a second bring-up on the same card takes them as it finds them again, and puts them back again */
    xe_device_init(xe, os, XE_LEVEL_STATE);
    opt.mig_size_kb = 64;
    xe_device_set_options(xe, &opt);
    CHECK(xe_device_probe(xe) == 0 && xe->guc.pc.rc_state_found == 0x40000 && mock_peek32(os, RC_STATE.addr) == 0x1);
    /* the GuC can no longer be told (the GT was reset under the clients): the registers are put back all the same */
    xe_device_declare_wedged(xe, "a test");
    mock_poke32(os, RC_STATE.addr, 0x1);
    mock_poke32(os, RC_CONTROL.addr, 0x80040000);
    xe_device_remove(xe);
    CHECK(mock_peek32(os, RC_STATE.addr) == 0x40000 && mock_peek32(os, RC_CONTROL.addr) == 0x08000000);
    /* (the GT was woken for the two writes, and let go again) */
    CHECK(xe->guc.pc.rc_restores == 1 && xe->fw[XE_FW_GT].ref == 0 && xe->fw[XE_FW_RENDER].ref == 0);
    mock_destroy(os);
    /* without pc-gucrc nothing of RC6 is read or written, also when RC6 is "taken back" from a GuC that never had it */
    os = fresh8();
    mock_poke32(os, RC_STATE.addr, 0x40000);
    mock_poke32(os, RC_CONTROL.addr, 0x08000000);
    if (!up8_on(os, xe, 0, NULL))
        return;
    CHECK(!xe->guc.pc.rc_saved && xe->guc.pc.rc_restores == 0);
    CHECK(xe_guc_pc_gucrc_disable(xe) == 0 && mock_peek32(os, RC_STATE.addr) == 0x40000 &&
          mock_peek32(os, RC_CONTROL.addr) == 0x08000000 && xe->guc.pc.rc_restores == 0);
    xe_device_remove(xe);
    CHECK(mock_peek32(os, RC_STATE.addr) == 0x40000 && xe->guc.pc.rc_restores == 0);
    mock_destroy(os);

    /* the whitelist's test entry: a register no batch is given, given through a slot and through nothing else */
    os = fresh8();
    if (!up8_on(os, xe, XE_STAGE_WA_WHITELIST, NULL))
        return;
    {
        const struct xe_statetest *t = &xe->statetest;

        CHECK(t->whitelist_ok && t->wl_test_ran && t->wl_test_shown && t->wl_test_reg == 0x20c4 && t->wl_test_slot == 3);
        CHECK(t->wl_test_mmio != 0 && t->wl_test_mmio == mock_peek32(os, 0x20c4) && t->wl_test_with == t->wl_test_mmio &&
              t->wl_test_before == 0 && t->wl_test_after == 0);
        /* the entry is gone again: the slot holds what the list leaves in a slot it does not use */
        CHECK(mock_peek32(os, 0x24d0 + 3 * 4) == 0x2094 && mock_peek32(os, 0x24d0) != 0x2094);
        arcxe_core_info(xe, &info);
        CHECK(info.stWlTestRan == 1 && info.stWlTestShown == 1 && info.stWlTestRegister == 0x20c4 &&
              info.stWlTestSlot == 3 && info.stWlTestValue == t->wl_test_mmio && info.stWlTestBefore == 0 &&
              info.stWlTestWith == t->wl_test_mmio && info.stWlTestAfter == 0);
    }
    /* each field of the report is its own */
    xe->statetest.wl_test_reg = 31;
    xe->statetest.wl_test_slot = 32;
    xe->statetest.wl_test_mmio = 33;
    xe->statetest.wl_test_before = 34;
    xe->statetest.wl_test_with = 35;
    xe->statetest.wl_test_after = 36;
    xe->statetest.wl_test_shown = false;
    arcxe_core_info(xe, &info);
    CHECK(info.stWlTestRan == 1 && info.stWlTestShown == 0 && info.stWlTestRegister == 31 && info.stWlTestSlot == 32 &&
          info.stWlTestValue == 33 && info.stWlTestBefore == 34 && info.stWlTestWith == 35 && info.stWlTestAfter == 36);
    xe_device_remove(xe);
    check_clean6(os, xe);
    mock_destroy(os);
    /* a card whose slots allow nothing: the lists read back, and the test entry shows that they do nothing */
    os = fresh8();
    os->nonpriv_ignored = true;
    os->nonpriv_builtin_timestamp = true;       /* (so that the stage's own check of the copy engine's timestamp passes) */
    if (!up8_on(os, xe, XE_STAGE_WA_WHITELIST, NULL))
        return;
    CHECK(xe->statetest.wl_test_ran && !xe->statetest.wl_test_shown && xe->statetest.wl_test_with == 0 &&
          xe->statetest.wl_test_mmio != 0);
    xe_device_remove(xe);
    mock_destroy(os);
    /* a card on which a batch that is refused a register keeps what it had there (the model's older behaviour) */
    os = fresh8();
    os->srm_refused_dropped = true;
    if (!up8_on(os, xe, XE_STAGE_WA_WHITELIST, NULL))
        return;
    CHECK(xe->statetest.wl_test_ran && xe->statetest.wl_test_shown && xe->statetest.wl_test_before == 0x5eed0005 &&
          xe->statetest.wl_test_after == 0x5eed0005 && xe->statetest.wl_test_with == xe->statetest.wl_test_mmio);
    xe_device_remove(xe);
    mock_destroy(os);
    /*
     * The register is given to any batch before the entry goes in and not after it has come out, and the other way
     * round: either way the three looks do not show what a slot does, and the stage says so.
     */
    {
        unsigned int k;

        for (k = 0; k < 2; k++) {
            os = fresh8();
            os->nonpriv_builtin_reg = k ? 0 : 0x20c4;
            g_hook9_reg_in = 0;
            g_hook9_reg_out = k ? 0x20c4 : 0;
            os->checkpoint_hook = hook9_checkpoint;
            if (!up8_on(os, xe, XE_STAGE_WA_WHITELIST, NULL))
                return;
            CHECK(xe->statetest.wl_test_ran && !xe->statetest.wl_test_shown && xe->statetest.wl_test_mmio != 0 &&
                  xe->statetest.wl_test_with == xe->statetest.wl_test_mmio);
            CHECK(xe->statetest.wl_test_before == (k ? 0 : xe->statetest.wl_test_mmio) &&
                  xe->statetest.wl_test_after == (k ? xe->statetest.wl_test_mmio : 0));
            xe_device_remove(xe);
            mock_destroy(os);
        }
    }
    /* a slot that keeps the test entry when it is taken out again: the engine's slots no longer hold its list */
    os = fresh8();
    os->nonpriv_sticky_slot = 3 + 1;
    expect_stop8(os, NULL, XE_STAGE_WA_WHITELIST, -XE_EIO, xe);
    CHECK(os->nonpriv_sticky_hits >= 1 && !xe->statetest.wl_test_ran && mock_peek32(os, 0x24d0 + 3 * 4) != 0x2094);
    done6(os, xe);
}

/* --- more of the same, each for one thing a mistake in the driver could get wrong ------------------------------- */

struct hook9 {
    struct xe_device *xe;
    struct xe_file *xef;
    u32 handle;
    u64 point;
    int ran, ret;
};

/* Another thread of the process, while the first sleeps between two tries of its call: it signals a timeline. */
static void hook9_signal(struct xe_os *os, void *arg)
{
    struct hook9 *h = arg;

    (void)os;
    if (h->ran++)
        return;
    h->ret = u_tl_signal(h->xe, h->xef, h->handle, h->point);
}

static void test_level9_more(void)
{
    static u32 many[XE_FILE_MAX_SYNCOBJ_ARRAY + 1];
    const u32 all = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, sub = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT;
    struct xe_device xe_, *xe = &xe_;
    struct xe_os *os;
    struct uclient c;
    struct xe_file *f;
    struct xe_vm *v;
    const struct xe_fence *fe, *j2;
    const u64 A = L6_HOLE, B = L6_BASE + 64 * SZ_2M;
    u32 tl, t2, a, q2, sysc, v1g, i;
    void *mem = NULL;
    int ret, n;

    os = up_serving(xe, &(struct xe_options){ .mig_size_kb = 64, .client_sysmem_mb = 8 }, 0);
    if (!os || !uclient_open(xe, &c, T1, false))
        return;
    f = c.xef;
    v = u_vm_of(f, c.vm);
    q2 = u_queue_class(xe, f, c.vm, DRM_XE_ENGINE_CLASS_COPY);
    tl = u_sync(xe, f, 0);
    t2 = u_sync(xe, f, 0);
    a = u_sync(xe, f, 0);
    CHECK(q2 && tl && t2 && a && posix_memalign(&mem, SZ_2M, SZ_2M) == 0);
    if (!mem)
        return;

    /* three jobs at three points; the two older ones finish: the timeline has reached the second */
    CHECK(u_held_job(xe, &c, c.q, 0, 1, 0x11, tl, 10) == 0 && u_held_job(xe, &c, c.q, 0x400, 2, 0x22, tl, 20) == 0 &&
          u_held_job(xe, &c, q2, 0x800, 3, 0x33, tl, 30) == 0);
    CHECK(u_tl_query(xe, f, tl, 0) == 0 && chain_len(so_fence(f, tl)) == 3);
    u_release(xe, &c, 1);
    CHECK(u_tl_query(xe, f, tl, 0) == 10 && u_tl_peek(xe, f, tl, 10, 0) == 0 && u_tl_peek(xe, f, tl, 11, 0) == -XE_ETIME);
    u_release(xe, &c, 2);
    CHECK(u_tl_query(xe, f, tl, 0) == 20 && u_tl_peek(xe, f, tl, 20, 0) == 0 && u_tl_peek(xe, f, tl, 30, 0) == -XE_ETIME);
    CHECK(chain_len(so_fence(f, tl)) == 3);                     /* nothing is forgotten before the next point is added */
    u_release(xe, &c, 3);
    CHECK(u_tl_query(xe, f, tl, 0) == 30);

    /* a binary wait knows no "available"; more objects than one call may name */
    {
        struct drm_syncobj_wait w = { .handles = UP(&tl), .count_handles = 1,
                                      .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE };
        struct drm_syncobj_timeline_wait tw = { .handles = UP(many), .count_handles = XE_FILE_MAX_SYNCOBJ_ARRAY + 1 };
        struct drm_syncobj_array sa = { .handles = UP(many), .count_handles = XE_FILE_MAX_SYNCOBJ_ARRAY + 1 };

        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == -XE_EINVAL);
        w.flags = 0;
        w.handles = UP(many);
        w.count_handles = XE_FILE_MAX_SYNCOBJ_ARRAY + 1;
        for (i = 0; i <= XE_FILE_MAX_SYNCOBJ_ARRAY; i++)
            many[i] = tl;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == -XE_ENOMEM && UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, tw) == -XE_ENOMEM &&
              UCALL(f, DRM_IOCTL_SYNCOBJ_SIGNAL, sa) == -XE_ENOMEM);
        w.count_handles = tw.count_handles = XE_FILE_MAX_SYNCOBJ_ARRAY;
        w.flags = tw.flags = all;
        CHECK(UCALL(f, DRM_IOCTL_SYNCOBJ_WAIT, w) == 0 && UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, tw) == 0);
    }

    /* a thread asleep over a point that another thread signals: no interrupt comes of it, and it wakes all the same */
    if (g_irq_mode) {
        struct hook9 hook = { .xe = xe, .xef = f, .handle = tl, .point = 40 };
        u64 point = 40;
        struct drm_syncobj_timeline_wait w = { .handles = UP(&tl), .points = UP(&point), .count_handles = 1, .flags = sub };
        const u32 timeouts = xe->irq.timeouts;
        const u64 start = xe_os_time_us();

        os->irq_idle_hook = hook9_signal;
        os->irq_idle_arg = &hook;
        w.timeout_nsec = (s64)((start + 50000) * 1000);
        for (n = 0; (ret = UCALL(f, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w)) == -XE_EAGAIN && n < 100000; n++)
            u_again(xe);
        os->irq_idle_hook = NULL;
        CHECK(ret == 0 && hook.ran >= 1 && hook.ret == 0 && xe_os_time_us() - start < 1000 && xe->irq.timeouts == timeouts);
    } else {
        CHECK(u_tl_signal(xe, f, tl, 40) == 0);
    }

    /* two jobs of one queue put on a timeline the other way round: it is still the later job that stands for both */
    CHECK(u_held_job(xe, &c, c.q, 0xc00, 4, 0x44, a, 0) == 0 && u_held_job(xe, &c, c.q, 0x1000, 5, 0x55, tl, 50) == 0);
    j2 = INNER(SF(f, tl));
    CHECK(u_transfer(xe, f, tl, 60, a, 0, 0) == 0 && SF(f, tl)->inner == so_fence(f, a));
    CHECK(u_transfer(xe, f, t2, 5, tl, 60, 0) == 0);
    fe = so_fence(f, t2);
    CHECK(fe && fe->point == 5 && !INNER(fe)->set && fe->inner == j2 && j2->seqno - SF(f, a)->seqno == 1);
    u_release(xe, &c, 4);
    CHECK(u_tl_peek(xe, f, t2, 5, 0) == -XE_ETIME);
    u_release(xe, &c, 5);
    CHECK(u_tl_peek(xe, f, t2, 5, 0) == 0 && u_tl_query(xe, f, tl, 0) == 60);

    /* a point with the value the newest has begins a new run as well: nothing before it counts for it */
    CHECK(u_held_job(xe, &c, c.q, 0x1400, 6, 0x66, t2, 5) == 0);
    CHECK(SF(f, t2)->point == 5 && SF(f, t2)->prev_point == 0 && u_tl_query(xe, f, t2, 0) == 0 &&
          u_tl_peek(xe, f, t2, 5, 0) == -XE_ETIME);
    /* an exec that waits for two things of which the first has finished waits for the second */
    {
        struct drm_xe_sync sy[3] = { u_sy(tl, 60, false), u_sy(t2, 5, false), u_sy(a, 0, true) };
        u32 *cs = bb_sdi(c.bb + 0x1800 / 4, L6_DATA + 7 * 4, 0x77);

        *cs++ = MI_BATCH_BUFFER_END;
        c.d[7] = 0;
        CHECK(u_exec_syncs(xe, f, q2, L6_BATCH + 0x1800, sy, 3) == -XE_EAGAIN && c.d[7] == 0);
        u_release(xe, &c, 6);
        for (n = 0; (ret = u_exec_syncs(xe, f, q2, L6_BATCH + 0x1800, sy, 3)) == -XE_EAGAIN && n < 100000; n++)
            u_again(xe);
        CHECK(ret == 0 && u_wait(xe, f, a, 200000) == 0 && c.d[7] == 0x77 && u_tl_query(xe, f, t2, 0) == 5);
    }
    /* no memory for the point an exec without a batch is to signal: it says so, and the timeline stays one */
    for (n = 0; n < 5; n++) {
        struct drm_xe_sync s1 = u_sy(t2, 70, true);
        const int total = os->heap_allocs;

        os->heap_fail_after = total + n;
        ret = u_exec_syncs(xe, f, c.q, 0, &s1, 1);
        os->heap_fail_after = -1;
        if (!ret)
            break;
        CHECK(ret == -XE_ENOMEM && SF(f, t2)->is_point && SF(f, t2)->point == 5);
    }
    CHECK(n == 2 && SF(f, t2)->is_point && u_tl_query(xe, f, t2, 0) == 70);

    /* a bind queue is not a queue for batches, whether or not the exec carries one */
    {
        struct drm_xe_engine_class_instance eci = { .engine_class = DRM_XE_ENGINE_CLASS_VM_BIND };
        struct drm_xe_exec_queue_create qc = { .width = 1, .num_placements = 1, .instances = UP(&eci) };

        CHECK(UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc) == 0);
        CHECK(u_exec(xe, f, qc.exec_queue_id, 0, 0, a) == -XE_EINVAL);
        CHECK(u_queue_destroy(xe, f, qc.exec_queue_id) == 0);
    }
    /* as many bind queues as a client may have queues; one that gets no number is not kept, whatever the reason */
    {
        static u32 made[XE_FILE_MAX_QUEUES];
        struct drm_xe_engine_class_instance eci = { .engine_class = DRM_XE_ENGINE_CLASS_VM_BIND };
        u32 nmade = 0, nomem = 0;
        int before = 0;

        for (ret = 0; !ret && nmade < XE_FILE_MAX_QUEUES; ) {
            struct drm_xe_exec_queue_create qc = { .width = 1, .num_placements = 1, .instances = UP(&eci) };

            /* (the queue itself is allocated; the table of numbers, when it has to grow for this one, is not) */
            before = os->heap_live;
            os->heap_fail_after = os->heap_allocs + 1;
            ret = UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc);
            os->heap_fail_after = -1;
            if (ret == -XE_ENOMEM) {
                CHECK(os->heap_live == before);
                nomem++;
                ret = UCALL(f, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, qc);
            }
            if (!ret)
                made[nmade++] = qc.exec_queue_id;
        }
        CHECK(ret == -XE_ENOSPC && nmade == XE_FILE_MAX_QUEUES - 2 && nomem >= 2 && os->heap_live == before);
        while (nmade)
            CHECK(u_queue_destroy(xe, f, made[--nmade]) == 0);
    }

    /* an unmap of a wide range in which one small mapping lies: the card is asked to forget the mapping, not the range */
    CHECK(u_bind(xe, f, c.vm, c.data, A + 3 * SZ_4K, SZ_4K) == 0);
    CHECK(u_unbind(xe, f, c.vm, A, 3ull * SZ_1G) == 0 && os->last_inval_start == A + 3 * SZ_4K &&
          os->last_inval_length == SZ_4K);
    CHECK(u_bind(xe, f, c.vm, c.data, A, SZ_4K) == 0 && u_bind(xe, f, c.vm, c.sync, A + 5 * SZ_4K, SZ_4K) == 0);
    CHECK(u_unbind(xe, f, c.vm, A, 3ull * SZ_1G) == 0 && os->last_inval_start <= A &&
          os->last_inval_start + os->last_inval_length >= A + 6 * SZ_4K && os->last_inval_length <= SZ_64K);

    /* a page cut out of a 64 KiB unit that carried the hint: the card is asked to forget the unit */
    os->dma_contiguous = true;
    sysc = U_SYS(xe, f, 2 * SZ_64K);
    os->dma_contiguous = false;
    CHECK(sysc && u_bind(xe, f, c.vm, sysc, A, 2 * SZ_64K) == 0 && (xe_pt_lookup(v, A + SZ_64K, NULL) & XE_PTE_PS64));
    CHECK(u_unbind(xe, f, c.vm, A + SZ_64K + 10 * SZ_4K, SZ_4K) == 0 && v->pt_unit_splits == 1);
    CHECK(os->last_inval_start == A + SZ_64K && os->last_inval_length == SZ_64K);
    /* (that page was in the unit's upper half; one in the lower half of the other unit: the whole unit as well) */
    CHECK(u_unbind(xe, f, c.vm, A + 5 * SZ_4K, SZ_4K) == 0 && v->pt_unit_splits == 2);
    CHECK(os->last_inval_start == A && os->last_inval_length == SZ_64K);
    CHECK(u_unbind(xe, f, c.vm, A, 2 * SZ_64K) == 0);

    /* a second cut, in the upper part of a mapping that was parted before: its entries are made anew from where it is */
    v1g = U_HIDDEN(xe, f, 2 * SZ_2M);
    NEED(v1g != 0);
    CHECK(u_bind(xe, f, c.vm, v1g, B, 2 * SZ_2M) == 0 && level_at(v, B + SZ_2M) == 1);
    CHECK(u_unbind(xe, f, c.vm, B + 20 * SZ_64K, SZ_64K) == 0 && level_at(v, B + SZ_2M) == 1);
    /*
     * (the lower cut replaced a 2 MiB entry: the card is asked to forget all that entry mapped, from its start, and
     * not just from the cut on; for 2 MiB the hardware takes nothing smaller than 16 MiB)
     */
    CHECK(os->last_inval_start == ALIGN_DOWN(B, (u64)SZ_16M) && os->last_inval_length == SZ_16M);
    CHECK(u_unbind(xe, f, c.vm, B + SZ_2M + 9 * SZ_64K, SZ_64K) == 0 && level_at(v, B + SZ_2M) == 0 && v->nvmas == 6);
    CHECK(maps_bo(xe, v, B + 21 * SZ_64K, 20 * SZ_64K, u_bo_of(f, v1g), 21 * SZ_64K) &&
          maps_bo(xe, v, B + SZ_2M + 10 * SZ_64K, SZ_2M - 10 * SZ_64K, u_bo_of(f, v1g), SZ_2M + 10 * SZ_64K));
    CHECK(u_unbind(xe, f, c.vm, B, 2 * SZ_2M) == 0 && u_bo_of(f, v1g)->vmas == 0);

    /* an array that fails after it mapped a user pointer: the pointer is unmapped and unpinned again */
    {
        struct drm_xe_vm_bind_op ops[3];
        struct drm_xe_vm_bind b = { .vm_id = c.vm, .num_binds = 3, .vector_of_binds = UP(ops) };

        memset(ops, 0, sizeof(ops));
        ops[0] = (struct drm_xe_vm_bind_op){ .obj = v1g, .addr = B, .range = SZ_2M };
        ops[1] = (struct drm_xe_vm_bind_op){ .addr = A, .range = 4 * SZ_4K, .userptr = UP(mem), .op = DRM_XE_VM_BIND_OP_MAP_USERPTR };
        ops[2] = (struct drm_xe_vm_bind_op){ .addr = B + SZ_4K, .range = SZ_4K, .op = DRM_XE_VM_BIND_OP_UNMAP };
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_EINVAL && os->user_pins_total == 1 && os->user_pins_live == 0);
        CHECK(xlate(v, A) == X_NULL && xlate(v, B) == X_NULL && xe->userptr_pins == 0 && u_bo_of(f, v1g)->vmas == 0);
        /* ... and one that fails before anything is done, with a user pointer already pinned for it */
        ops[2] = (struct drm_xe_vm_bind_op){ .obj = 77, .addr = B + SZ_2M, .range = SZ_4K };
        CHECK(UCALL(f, DRM_IOCTL_XE_VM_BIND, b) == -XE_ENOENT && os->user_pins_total == 2 && os->user_pins_live == 0);
    }

    /* pinned memory up to exactly what clients may hold, and not a page more; a pin that comes back a page short */
    {
        const u64 left = xe_sysmem_limit(xe) - xe->sysmem_user_bytes - 3 * SZ_2M;

        CHECK(left > 0 && left < SZ_2M && u_userptr(xe, f, c.vm, A, mem, SZ_2M, 0) == 0 &&
              u_userptr(xe, f, c.vm, A + SZ_2M, mem, SZ_2M, 0) == 0 && u_userptr(xe, f, c.vm, A + 2 * SZ_2M, mem, SZ_2M, 0) == 0);
        CHECK(u_userptr(xe, f, c.vm, B, mem, left + SZ_4K, 0) == -XE_ENOSPC);
        CHECK(u_userptr(xe, f, c.vm, B, mem, left, 0) == 0 && xe->sysmem_user_bytes == xe_sysmem_limit(xe));
        CHECK(u_userptr(xe, f, c.vm, B + SZ_2M, mem, SZ_4K, 0) == -XE_ENOSPC && os->user_pins_live == 4);
        CHECK(u_unbind(xe, f, c.vm, A, 3 * SZ_2M) == 0 && u_unbind(xe, f, c.vm, B, SZ_2M) == 0 && os->user_pins_live == 0);
        os->user_pin_short = true;
        n = os->user_pins_total;
        CHECK(u_userptr(xe, f, c.vm, A, mem, 4 * SZ_4K, 0) == -XE_EIO && os->user_pins_total == n + 1);
        os->user_pin_short = false;
        CHECK(os->user_pins_live == 0 && xe->userptr_pins == 0 && xlate(v, A) == X_NULL && os->errors_logged == 1);
        os->errors_logged = 0;
    }

    /* DRM_IOCTL_VERSION with a length and no buffer: the length is answered, nothing is written */
    {
        struct drm_version dv = { .name_len = 8, .date_len = 8, .desc_len = 8 };

        CHECK(UCALL(f, DRM_IOCTL_VERSION, dv) == 0 && dv.name_len == 2 && dv.desc_len == 17);
    }
    /* an engine's timestamp whose halves never agree is read three times and no more */
    {
        struct drm_xe_query_engine_cycles ec = { .eci = { .engine_class = DRM_XE_ENGINE_CLASS_RENDER },
                                                 .clockid = ARCXE_CLOCK_ID };
        struct drm_xe_device_query dq = { .query = DRM_XE_DEVICE_QUERY_ENGINE_CYCLES, .size = sizeof(ec), .data = UP(&ec) };
        const int reads = os->timestamp_reads;

        os->timestamp_step_us = 300000000;
        os->timestamp_reads_max = reads + 40;
        CHECK(UCALL(f, DRM_IOCTL_XE_DEVICE_QUERY, dq) == 0 && os->timestamp_reads == reads + 7);
        os->timestamp_step_us = 0;
        os->timestamp_reads_max = 0;
    }
    xe_file_close(xe, f);
    free(mem);
    CHECK(os->errors_logged == 0 && os->user_bad_unpins == 0);
    done6(os, xe);

    if (g_irq_mode)
        return;
    /* RC6: what was found is kept through a second start of frequency control, with the GuC's own values there */
    os = fresh8();
    mock_poke32(os, RC_STATE.addr, 0x40000);
    os->gucrc_rc_state = 0x1;
    if (!up8_on(os, xe, 0, &(struct xe_options){ .pc_gucrc = 1 }))
        return;
    CHECK(mock_peek32(os, RC_STATE.addr) == 0x1 && xe_guc_pc_start(xe) == 0 && xe->guc.pc.rc_state_found == 0x40000);
    xe_device_remove(xe);
    CHECK(mock_peek32(os, RC_STATE.addr) == 0x40000 && mock_peek32(os, RC_CONTROL.addr) == 0);
    mock_destroy(os);
    /* the whitelist's test entry on a card that gives its register to any batch: nothing is shown, and it says so */
    os = fresh8();
    os->nonpriv_builtin_reg = 0x20c4;
    if (!up8_on(os, xe, XE_STAGE_WA_WHITELIST, NULL))
        return;
    CHECK(xe->statetest.whitelist_ok && xe->statetest.wl_test_ran && !xe->statetest.wl_test_shown &&
          xe->statetest.wl_test_before == xe->statetest.wl_test_mmio && xe->statetest.wl_test_after == xe->statetest.wl_test_mmio);
    xe_device_remove(xe);
    mock_destroy(os);
}
