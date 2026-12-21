/* SPDX-License-Identifier: MIT */
/*
 * The calls Mesa's Intel Vulkan driver (ANV) makes to an xe device, in the order and with the arguments it makes
 * them, from finding out what the device is to a destroyed VkDevice. Every result is checked.
 *
 * Read off Mesa 26.3.0-rc3 (commit 90a959eb): src/intel/dev/xe/intel_device_info.c, the files of
 * src/intel/common/xe and src/intel/vulkan/xe, src/intel/common/intel_bind_timeline.c,
 * src/intel/vulkan/anv_device.c, anv_allocator.c, anv_sparse.c, anv_queue.c and
 * src/vulkan/runtime/vk_drm_syncobj.c. No code is taken from Mesa: this makes the
 * same calls, with batches of its own (a few MI commands whose effect the process can see).
 *
 * It is used twice: by tools/arcxe-client.c (--anv), where a call is IOConnectCallMethod on a connection to the
 * kext, and by tests/host/test_level9.h, where it is a call into the core on the model of the card. Whoever
 * includes it gives struct anv_dev a `call` that behaves like ioctl(): 0, or the errno; a call the driver answers
 * with "again" is made again inside it, as Mesa's intel_ioctl does.
 *
 * The parts, and Mesa's function for each:
 *   identify     drmGetVersion; intel_device_info_xe_get_info_from_fd; anv_xe_physical_device_get_parameters;
 *                vk_drm_syncobj_get_type; xe_gem_read_render_timestamp; xe_engine_get_info; the GuC and HuC
 *                version questions
 *   create       anv_xe_device_setup_vm; intel_bind_timeline_init; anv_device_bind_null_va; the workaround buffer
 *                and a batch buffer inside the null heap (xe_gem_create, xe_gem_mmap, xe_vm_bind_bo);
 *                anv_xe_create_engine for a render queue and a copy queue, each with its bind queue, the copy queue
 *                with its companion render queue; the init batch (xe_queue_exec_async) and the wait for it
 *   frames       vkQueueSubmit with a timeline semaphore to wait for, one to signal and a fence
 *                (xe_queue_exec_locked, vk_drm_syncobj_wait_many, _get_value, _reset); a burst of jobs each waiting
 *                for the one before; a job on the copy queue and its companion; wait-before-signal
 *   sparse       anv_init_sparse_bindings, anv_sparse_bind_vm_bind through the bind queue, anv_free_sparse_bindings
 *   host pointer anv_device_import_bo_from_host_ptr (DRM_XE_VM_BIND_OP_MAP_USERPTR) and its unbind by range
 *   payloads     vk_drm_syncobj_copy_payloads: one to one, and many to many through a temporary sync object
 *   status       anv_xe_device_check_status; intel_device_info_update_memory_info; vkGetCalibratedTimestamps
 *   destroy      anv_xe_destroy_engine (queue idle, bind queue idle), xe_vm_unbind_bo, xe_gem_close, the null
 *                heap, intel_bind_timeline_finish, anv_xe_device_destroy_vm
 */
#ifndef ARCXE_ANV_H
#define ARCXE_ANV_H

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "arcxe_uapi.h"

#define ANV_MI_BATCH_BUFFER_END     (0x0au << 23)
#define ANV_MI_STORE_DATA_IMM       ((0x20u << 23) | 2u)
#define ANV_MI_COPY_MEM_MEM         ((0x2eu << 23) | 3u)
#define ANV_MI_SEMAPHORE_WAIT       ((0x1cu << 23) | (1u << 15) | (4u << 12) | 2u)

#define ANV_64K             0x10000ull
#define ANV_NULL_HEAP       0x0000000400000000ull   /* anv's null_initialized_heap: 8 GiB that read as zero */
#define ANV_NULL_SIZE       (8ull << 30)
#define ANV_HIGH            0x0000700000000000ull   /* its high heap: ordinary buffers */
#define ANV_SPARSE          0x0000710000000000ull
#define ANV_HOSTPTR         0x0000720000000000ull
#define ANV_BATCH_ADDR      (ANV_NULL_HEAP + (3ull << 30) + 5 * ANV_64K)    /* a batch buffer, inside the null heap */
#define ANV_WA_ADDR         (ANV_HIGH + 0x100000)
#define ANV_USER_ADDR       (ANV_HIGH + 0x200000)
#define ANV_SMEM_ADDR       (ANV_HIGH + 0x300000)
#define ANV_SPARSE_BLOCK    ANV_64K
#define ANV_HOST_PAGES      12u

#define ANV_STOP_NONE       0
#define ANV_STOP_HOLDING    1       /* return with everything open and in use: user pointers, sparse binds, queues */
#define ANV_STOP_WAITING    2       /* ... and with a job on the engine that never ends, which is to signal
                                       timeline point stuck_point of sync object stuck_handle */

/* drm_sched_priority, as Mesa's include/drm-uapi/gpu_scheduler.h numbers it */
#define ANV_PRIORITY_NORMAL 1

struct anv_dev {
    /* from whoever runs it */
    void *ctx;
    int (*call)(void *ctx, unsigned long request, void *arg, size_t size);
    int verbose;
    int quiet;                          /* a failed check is counted and not printed: for runs that are made to fail */
    int shared;                         /* other processes use the device meanwhile: what it says of memory in use is
                                         * all of theirs too, and is not compared with what it was */
    unsigned int frames;                /* submits in the frame loop (0: 16) */
    int stop_at;                        /* ANV_STOP_* */
    void (*step)(void *ctx, const char *what);      /* optional: told what comes next */

    /* results */
    unsigned int checks, failed;
    unsigned int calls, jobs;
    uint64_t exec_ns_total, exec_ns_best;           /* from the exec call to the fence wait's return, when now() is set */
    uint64_t (*now)(void *ctx);                     /* optional: a clock, for those two */
    uint32_t stuck_handle;
    uint64_t stuck_point;

    /* what the device said */
    uint32_t admin;
    uint64_t sys_total, vram_total, vram_visible, sys_used0, vram_used0;
    uint32_t min_alignment, va_bits, max_priority, reference_clock;
    uint32_t n_render, n_copy, n_compute, guc_version;
    int sys_instance, vram_instance;

    /* the device as anv keeps it */
    uint32_t vm, bind_timeline;
    uint64_t bind_point;
    uint32_t q_render, q_render_bind, q_copy, q_copy_bind, q_companion;
    uint32_t wa_bo, batch_bo, user_bo, smem_bo, sparse_bo;
    volatile uint32_t *wa, *batch, *user, *smem, *sparse;
    void *host;
    int host_bound, sparse_bound, null_bound;
};

static void anv_check_(struct anv_dev *d, int ok, const char *fmt, ...)
{
    va_list ap;

    d->checks++;
    if (!ok)
        d->failed++;
    if (d->quiet || (ok && !d->verbose))
        return;
    printf("  %s anv: ", ok ? "ok  " : "FAIL");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

#define ANV_CHECK(d_, cond_, ...)   anv_check_(d_, !!(cond_), __VA_ARGS__)
#define ANV_CALL(d_, request_, arg_) ((d_)->calls++, (d_)->call((d_)->ctx, request_, &(arg_), sizeof(arg_)))
#define ANV_UP(p_)                  ((uint64_t)(uintptr_t)(p_))

static void anv_step(struct anv_dev *d, const char *what)
{
    if (d->step)
        d->step(d->ctx, what);
    if (d->verbose)
        printf("anv: %s\n", what);
}

/* --- helpers: one of Mesa's small functions each -------------------------------------------------------------- */

/* xe_query_alloc_fetch: the size first, then the data. The caller frees it. */
static void *anv_query(struct anv_dev *d, uint32_t id, uint32_t *len)
{
    struct drm_xe_device_query q = { .query = id };
    void *data;

    if (ANV_CALL(d, DRM_IOCTL_XE_DEVICE_QUERY, q) || !q.size)
        return NULL;
    data = calloc(1, q.size);
    if (!data)
        return NULL;
    q.data = ANV_UP(data);
    if (ANV_CALL(d, DRM_IOCTL_XE_DEVICE_QUERY, q)) {
        free(data);
        return NULL;
    }
    if (len)
        *len = q.size;
    return data;
}

static uint32_t anv_syncobj_create(struct anv_dev *d, uint32_t flags)
{
    struct drm_syncobj_create c = { .flags = flags };

    return ANV_CALL(d, DRM_IOCTL_SYNCOBJ_CREATE, c) ? 0 : c.handle;
}

static int anv_syncobj_destroy(struct anv_dev *d, uint32_t handle)
{
    struct drm_syncobj_destroy x = { .handle = handle };

    return ANV_CALL(d, DRM_IOCTL_SYNCOBJ_DESTROY, x);
}

/* vk_drm_syncobj_wait_many, for one sync object that is not a timeline */
static int anv_wait(struct anv_dev *d, uint32_t handle, int64_t abs_timeout, uint32_t flags)
{
    struct drm_syncobj_wait w = { .handles = ANV_UP(&handle), .count_handles = 1, .timeout_nsec = abs_timeout,
                                  .flags = flags };

    return ANV_CALL(d, DRM_IOCTL_SYNCOBJ_WAIT, w);
}

static int anv_timeline_wait(struct anv_dev *d, uint32_t handle, uint64_t point, int64_t abs_timeout, uint32_t flags)
{
    struct drm_syncobj_timeline_wait w = { .handles = ANV_UP(&handle), .points = ANV_UP(&point), .count_handles = 1,
                                           .timeout_nsec = abs_timeout, .flags = flags };

    return ANV_CALL(d, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, w);
}

static int anv_timeline_signal(struct anv_dev *d, uint32_t handle, uint64_t point)
{
    struct drm_syncobj_timeline_array a = { .handles = ANV_UP(&handle), .points = ANV_UP(&point), .count_handles = 1 };

    return ANV_CALL(d, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, a);
}

static uint64_t anv_query_point(struct anv_dev *d, uint32_t handle)
{
    uint64_t point = ~0ull;
    struct drm_syncobj_timeline_array a = { .handles = ANV_UP(&handle), .points = ANV_UP(&point), .count_handles = 1 };

    return ANV_CALL(d, DRM_IOCTL_SYNCOBJ_QUERY, a) ? ~0ull : point;
}

static int anv_transfer(struct anv_dev *d, uint32_t dst, uint64_t dst_point, uint32_t src, uint64_t src_point)
{
    struct drm_syncobj_transfer t = { .src_handle = src, .dst_handle = dst, .src_point = src_point,
                                      .dst_point = dst_point };

    return ANV_CALL(d, DRM_IOCTL_SYNCOBJ_TRANSFER, t);
}

/* The driver's clock, on which absolute timeouts are (Mesa: os_time_get_absolute_timeout on CLOCK_MONOTONIC). */
static int64_t anv_deadline(struct anv_dev *d, uint64_t from_now_ns)
{
    struct drm_arcxe_info info;

    memset(&info, 0, sizeof(info));
    if (ANV_CALL(d, DRM_IOCTL_ARCXE_INFO, info))
        return 0;
    return (int64_t)(info.time_ns + from_now_ns);
}

/* vk_sync_to_drm_xe_sync */
static struct drm_xe_sync anv_sync(uint32_t handle, uint64_t value, int signal)
{
    struct drm_xe_sync s;

    memset(&s, 0, sizeof(s));
    s.type = value ? DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ : DRM_XE_SYNC_TYPE_SYNCOBJ;
    s.flags = signal ? DRM_XE_SYNC_FLAG_SIGNAL : 0;
    s.handle = handle;
    s.timeline_value = value;
    return s;
}

/* the wait every exec carries: for the binds issued so far (intel_bind_timeline_get_last_point) */
static struct drm_xe_sync anv_bind_wait(const struct anv_dev *d)
{
    struct drm_xe_sync s;

    memset(&s, 0, sizeof(s));
    s.type = DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ;
    s.handle = d->bind_timeline;
    s.timeline_value = d->bind_point;
    return s;
}

/*
 * xe_gem_create as anv_device_alloc_bo calls it: video memory, and system memory as well when the buffer is to be
 * mapped; write-combined; private to the device's address space. sys_only is ANV_BO_ALLOC_NO_LOCAL_MEM.
 */
static uint32_t anv_bo_alloc(struct anv_dev *d, uint64_t size, int mapped, int sys_only)
{
    struct drm_xe_gem_create c;

    memset(&c, 0, sizeof(c));
    c.vm_id = d->vm;
    c.size = (size + d->min_alignment - 1) & ~((uint64_t)d->min_alignment - 1);
    if (sys_only) {
        c.placement = 1u << d->sys_instance;
        c.cpu_caching = DRM_XE_GEM_CPU_CACHING_WB;
    } else {
        c.placement = (1u << d->vram_instance) | (mapped ? 1u << d->sys_instance : 0);
        c.cpu_caching = DRM_XE_GEM_CPU_CACHING_WC;
        if (mapped && d->vram_total > d->vram_visible)
            c.flags |= DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM;
    }
    return ANV_CALL(d, DRM_IOCTL_XE_GEM_CREATE, c) ? 0 : c.handle;
}

/* xe_gem_mmap: the offset from the driver, then the mapping. Linux: mmap(fd, offset); here ArcXe's own call. */
static void *anv_bo_map(struct anv_dev *d, uint32_t handle)
{
    struct drm_xe_gem_mmap_offset o = { .handle = handle };
    struct drm_arcxe_gem_mmap m;

    if (ANV_CALL(d, DRM_IOCTL_XE_GEM_MMAP_OFFSET, o))
        return NULL;
    memset(&m, 0, sizeof(m));
    m.offset = o.offset;
    if (ANV_CALL(d, DRM_IOCTL_ARCXE_GEM_MMAP, m))
        return NULL;
    return (void *)(uintptr_t)m.addr;
}

static int anv_bo_unmap(struct anv_dev *d, volatile void *addr)
{
    struct drm_arcxe_gem_munmap m = { .addr = ANV_UP(addr) };

    return ANV_CALL(d, DRM_IOCTL_ARCXE_GEM_MUNMAP, m);
}

static int anv_bo_close(struct anv_dev *d, uint32_t handle)
{
    struct drm_gem_close c = { .handle = handle };

    return ANV_CALL(d, DRM_IOCTL_GEM_CLOSE, c);
}

/*
 * xe_vm_bind_op for one operation that signals the bind timeline (xe_vm_bind_bo, xe_vm_unbind_bo,
 * anv_device_bind_null_va): the point is taken, the call made, and every later exec waits for it.
 */
static int anv_bind_one(struct anv_dev *d, struct drm_xe_vm_bind_op op)
{
    struct drm_xe_sync sync;
    struct drm_xe_vm_bind b;

    memset(&sync, 0, sizeof(sync));
    sync.type = DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ;
    sync.flags = DRM_XE_SYNC_FLAG_SIGNAL;
    sync.handle = d->bind_timeline;
    sync.timeline_value = ++d->bind_point;
    memset(&b, 0, sizeof(b));
    b.vm_id = d->vm;
    b.num_binds = 1;
    b.bind = op;
    b.num_syncs = 1;
    b.syncs = ANV_UP(&sync);
    return ANV_CALL(d, DRM_IOCTL_XE_VM_BIND, b);
}

static struct drm_xe_vm_bind_op anv_op_map(uint32_t obj, uint64_t addr, uint64_t range, uint16_t pat)
{
    struct drm_xe_vm_bind_op op;

    memset(&op, 0, sizeof(op));
    op.obj = obj;
    op.addr = addr;
    op.range = range;
    op.op = DRM_XE_VM_BIND_OP_MAP;
    op.pat_index = pat;
    return op;
}

static struct drm_xe_vm_bind_op anv_op_null(uint64_t addr, uint64_t range)
{
    struct drm_xe_vm_bind_op op = anv_op_map(0, addr, range, 0);

    op.flags = DRM_XE_VM_BIND_FLAG_NULL;
    return op;
}

static struct drm_xe_vm_bind_op anv_op_unmap(uint64_t addr, uint64_t range)
{
    struct drm_xe_vm_bind_op op = anv_op_map(0, addr, range, 0);

    op.op = DRM_XE_VM_BIND_OP_UNMAP;
    return op;
}

static struct drm_xe_vm_bind_op anv_op_unmap_all(uint32_t obj)
{
    struct drm_xe_vm_bind_op op = anv_op_map(obj, 0, 0, 0);

    op.op = DRM_XE_VM_BIND_OP_UNMAP_ALL;
    return op;
}

/* create_engine: every engine of the class the query listed, and always the priority extension */
static uint32_t anv_queue_create(struct anv_dev *d, uint16_t engine_class, uint32_t count)
{
    struct drm_xe_engine_class_instance inst[8];
    struct drm_xe_ext_set_property prio;
    struct drm_xe_exec_queue_create c;
    uint32_t i;

    memset(inst, 0, sizeof(inst));
    for (i = 0; i < count && i < 8; i++) {
        inst[i].engine_class = engine_class;
        inst[i].engine_instance = (uint16_t)i;
    }
    memset(&prio, 0, sizeof(prio));
    prio.base.name = DRM_XE_EXEC_QUEUE_EXTENSION_SET_PROPERTY;
    prio.property = DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY;
    prio.value = ANV_PRIORITY_NORMAL;
    memset(&c, 0, sizeof(c));
    c.instances = ANV_UP(inst);
    c.vm_id = d->vm;
    c.width = 1;
    c.num_placements = (uint16_t)(count < 8 ? count : 8);
    c.extensions = ANV_UP(&prio);
    return ANV_CALL(d, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) ? 0 : c.exec_queue_id;
}

/* the bind queue create_engine makes for a queue that can bind sparse memory: the same structure, used again */
static uint32_t anv_bind_queue_create(struct anv_dev *d)
{
    struct drm_xe_engine_class_instance inst;
    struct drm_xe_exec_queue_create c;

    memset(&inst, 0, sizeof(inst));
    inst.engine_class = DRM_XE_ENGINE_CLASS_VM_BIND;
    memset(&c, 0, sizeof(c));
    c.instances = ANV_UP(&inst);
    c.vm_id = d->vm;
    c.width = 1;
    c.num_placements = 1;
    return ANV_CALL(d, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, c) ? 0 : c.exec_queue_id;
}

static int anv_queue_destroy(struct anv_dev *d, uint32_t q)
{
    struct drm_xe_exec_queue_destroy x = { .exec_queue_id = q };

    return ANV_CALL(d, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, x);
}

static int anv_exec(struct anv_dev *d, uint32_t q, uint64_t addr, struct drm_xe_sync *syncs, uint32_t nsyncs)
{
    struct drm_xe_exec e;

    memset(&e, 0, sizeof(e));
    e.exec_queue_id = q;
    e.num_batch_buffer = addr ? 1 : 0;
    e.address = addr;
    e.syncs = ANV_UP(syncs);
    e.num_syncs = nsyncs;
    if (addr)
        d->jobs++;
    return ANV_CALL(d, DRM_IOCTL_XE_EXEC, e);
}

/* anv_xe_wait_exec_queue_idle: an exec without a batch hands out the fence of the queue's last job */
static int anv_queue_idle(struct anv_dev *d, uint32_t q)
{
    const uint32_t sync = anv_syncobj_create(d, 0);
    struct drm_xe_sync s = anv_sync(sync, 0, 1);
    int ret;

    if (!sync)
        return -1;
    ret = anv_exec(d, q, 0, &s, 1);
    if (!ret)
        ret = anv_wait(d, sync, INT64_MAX, 0);
    anv_syncobj_destroy(d, sync);
    return ret;
}

/* bind_engine_idle: a bind call without operations does the same for a bind queue */
static int anv_bind_queue_idle(struct anv_dev *d, uint32_t q)
{
    const uint32_t sync = anv_syncobj_create(d, 0);
    struct drm_xe_sync s = anv_sync(sync, 0, 1);
    struct drm_xe_vm_bind b;
    int ret;

    if (!sync)
        return -1;
    memset(&b, 0, sizeof(b));
    b.vm_id = d->vm;
    b.exec_queue_id = q;
    b.num_syncs = 1;
    b.syncs = ANV_UP(&s);
    ret = ANV_CALL(d, DRM_IOCTL_XE_VM_BIND, b);
    if (!ret)
        ret = anv_wait(d, sync, INT64_MAX, 0);
    anv_syncobj_destroy(d, sync);
    return ret;
}

static volatile uint32_t *anv_sdi(volatile uint32_t *cs, uint64_t addr, uint32_t value)
{
    *cs++ = ANV_MI_STORE_DATA_IMM;
    *cs++ = (uint32_t)addr;
    *cs++ = (uint32_t)(addr >> 32);
    *cs++ = value;
    return cs;
}

static volatile uint32_t *anv_copy(volatile uint32_t *cs, uint64_t dst, uint64_t src)
{
    *cs++ = ANV_MI_COPY_MEM_MEM;
    *cs++ = (uint32_t)dst;
    *cs++ = (uint32_t)(dst >> 32);
    *cs++ = (uint32_t)src;
    *cs++ = (uint32_t)(src >> 32);
    return cs;
}

/*
 * One batch, run and waited for the way a submit with a fence is: the exec signals a sync object and waits for the
 * binds; then the fence is waited for. Batch offsets are in dwords from the start of the batch buffer.
 */
static int anv_run_batch(struct anv_dev *d, uint32_t q, uint32_t ofs_dw, const char *what)
{
    const uint32_t fence = anv_syncobj_create(d, 0);
    struct drm_xe_sync syncs[2];
    int ret;

    if (!fence)
        return -1;
    syncs[0] = anv_sync(fence, 0, 1);
    syncs[1] = anv_bind_wait(d);
    ret = anv_exec(d, q, ANV_BATCH_ADDR + 4ull * ofs_dw, syncs, 2);
    ANV_CHECK(d, ret == 0, "%s: exec (errno %d)", what, ret);
    if (!ret) {
        ret = anv_wait(d, fence, anv_deadline(d, 10000000000ull),
                       DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL);
        ANV_CHECK(d, ret == 0, "%s: the wait for its fence (errno %d)", what, ret);
    }
    anv_syncobj_destroy(d, fence);
    return ret;
}

/* xe_gem_read_correlate_cpu_gpu_timestamp for the render engine: its counter, and the CPU's time when it was read */
static int anv_cycles(struct anv_dev *d, struct drm_xe_query_engine_cycles *ec)
{
    struct drm_xe_device_query q = { .query = DRM_XE_DEVICE_QUERY_ENGINE_CYCLES, .size = sizeof(*ec),
                                     .data = ANV_UP(ec) };

    memset(ec, 0, sizeof(*ec));
    ec->eci.engine_class = DRM_XE_ENGINE_CLASS_RENDER;
    ec->clockid = ARCXE_CLOCK_ID;
    d->calls++;
    return d->call(d->ctx, DRM_IOCTL_XE_DEVICE_QUERY, &q, sizeof(q));
}

/* --- identify -------------------------------------------------------------------------------------------------- */

static int anv_identify(struct anv_dev *d)
{
    struct drm_xe_query_mem_regions *regions;
    struct drm_xe_query_config *config;
    struct drm_xe_query_gt_list *gts;
    struct drm_xe_query_engines *engines;
    struct drm_arcxe_info info;
    uint32_t len = 0, i;
    void *p;

    anv_step(d, "identify: version, device queries, sync object type");
    /* drmGetVersion: the lengths first, then the strings; the name decides which driver Mesa's is talking to */
    {
        struct drm_version v;
        char name[16], date[16], desc[64];
        int ret;

        memset(&v, 0, sizeof(v));
        ret = ANV_CALL(d, DRM_IOCTL_VERSION, v);
        ANV_CHECK(d, ret == 0 && v.name_len == 2 && v.date_len > 0 && v.desc_len > 0 && v.desc_len < sizeof(desc),
                  "DRM_IOCTL_VERSION, lengths: errno %d, name %zu, date %zu, desc %zu", ret, (size_t)v.name_len,
                  (size_t)v.date_len, (size_t)v.desc_len);
        memset(name, 0, sizeof(name));
        memset(date, 0, sizeof(date));
        memset(desc, 0, sizeof(desc));
        v.name = name;
        v.date = date;
        v.desc = desc;
        ret = ANV_CALL(d, DRM_IOCTL_VERSION, v);
        ANV_CHECK(d, ret == 0 && !strcmp(name, "xe") && v.version_major == 1,
                  "DRM_IOCTL_VERSION: errno %d, \"%s\" %d.%d.%d, \"%s\", \"%s\"", ret, name, v.version_major,
                  v.version_minor, v.version_patchlevel, date, desc);
    }
    memset(&info, 0, sizeof(info));
    ANV_CHECK(d, ANV_CALL(d, DRM_IOCTL_ARCXE_INFO, info) == 0 && info.uapi_version >= 2,
              "DRM_IOCTL_ARCXE_INFO: interface version %u, level %u", info.uapi_version, info.level);
    d->admin = info.flags & DRM_ARCXE_INFO_FLAG_ADMIN;

    /* intel_device_info_xe_get_info_from_fd: regions, config, GTs, hwconfig, topology */
    regions = anv_query(d, DRM_XE_DEVICE_QUERY_MEM_REGIONS, NULL);
    ANV_CHECK(d, regions && regions->num_mem_regions == 2, "memory regions");
    d->sys_instance = d->vram_instance = -1;
    for (i = 0; regions && i < regions->num_mem_regions; i++) {
        const struct drm_xe_mem_region *r = &regions->mem_regions[i];

        if (r->mem_class == DRM_XE_MEM_REGION_CLASS_SYSMEM) {
            d->sys_instance = r->instance;
            d->sys_total = r->total_size;
            d->sys_used0 = r->used;
        } else if (r->mem_class == DRM_XE_MEM_REGION_CLASS_VRAM) {
            d->vram_instance = r->instance;
            d->vram_total = r->total_size;
            d->vram_visible = r->cpu_visible_size;
            d->vram_used0 = r->used;
        }
    }
    free(regions);
    ANV_CHECK(d, d->sys_instance >= 0 && d->vram_instance >= 0 && d->sys_total && d->vram_total &&
              d->vram_visible && d->vram_visible <= d->vram_total,
              "regions: system memory %llu MiB (instance %d), video memory %llu MiB of which %llu MiB can be mapped "
              "(instance %d)", (unsigned long long)(d->sys_total >> 20), d->sys_instance,
              (unsigned long long)(d->vram_total >> 20), (unsigned long long)(d->vram_visible >> 20),
              d->vram_instance);
    if (d->sys_instance < 0 || d->vram_instance < 0)
        return -1;

    config = anv_query(d, DRM_XE_DEVICE_QUERY_CONFIG, NULL);
    ANV_CHECK(d, config && config->num_params > DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY, "config");
    if (!config)
        return -1;
    d->min_alignment = (uint32_t)config->info[DRM_XE_QUERY_CONFIG_MIN_ALIGNMENT];
    d->va_bits = (uint32_t)config->info[DRM_XE_QUERY_CONFIG_VA_BITS];
    ANV_CHECK(d, (config->info[DRM_XE_QUERY_CONFIG_FLAGS] & DRM_XE_QUERY_CONFIG_FLAG_HAS_VRAM) &&
              d->min_alignment == ANV_64K && d->va_bits == 48 &&
              (config->info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID] & 0xffff) != 0,
              "config: device %#llx, flags %#llx, alignment %u, %u address bits",
              (unsigned long long)config->info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID],
              (unsigned long long)config->info[DRM_XE_QUERY_CONFIG_FLAGS], d->min_alignment, d->va_bits);
    free(config);

    gts = anv_query(d, DRM_XE_DEVICE_QUERY_GT_LIST, NULL);
    ANV_CHECK(d, gts && gts->num_gt >= 1 && gts->gt_list[0].type == DRM_XE_QUERY_GT_TYPE_MAIN &&
              gts->gt_list[0].reference_clock, "GT list: reference clock %u Hz",
              gts ? gts->gt_list[0].reference_clock : 0);
    d->reference_clock = gts ? gts->gt_list[0].reference_clock : 0;
    free(gts);

    p = anv_query(d, DRM_XE_DEVICE_QUERY_HWCONFIG, &len);
    ANV_CHECK(d, p && len >= 12 && !(len & 3), "hwconfig table: %u bytes", len);
    free(p);

    /* xe_query_topology: a list of masks, each with a type and a length */
    p = anv_query(d, DRM_XE_DEVICE_QUERY_GT_TOPOLOGY, &len);
    {
        const uint8_t *at = p, *end = at ? at + len : NULL;
        unsigned int dss = 0, eus = 0, banks = 0, k;

        while (at && at + sizeof(struct drm_xe_query_topology_mask) <= end) {
            const struct drm_xe_query_topology_mask *m = (const void *)at;

            for (k = 0; k < m->num_bytes; k++) {
                const unsigned int bits = (unsigned int)__builtin_popcount(m->mask[k]);

                if (m->type == DRM_XE_TOPO_DSS_GEOMETRY)
                    dss += bits;
                else if (m->type == DRM_XE_TOPO_EU_PER_DSS)
                    eus += bits;
                else if (m->type == DRM_XE_TOPO_L3_BANK)
                    banks += bits;
            }
            at = (const uint8_t *)&m->mask[m->num_bytes];
        }
        ANV_CHECK(d, p && at == end && dss && eus, "topology: %u geometry DSS, %u EUs per DSS, %u L3 banks", dss, eus,
                  banks);
    }
    free(p);

    /* anv_xe_physical_device_get_parameters: the config again, for the highest priority this process may ask for */
    config = anv_query(d, DRM_XE_DEVICE_QUERY_CONFIG, NULL);
    d->max_priority = config ? (uint32_t)config->info[DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY] : 0;
    ANV_CHECK(d, config && d->max_priority >= ANV_PRIORITY_NORMAL, "highest queue priority: %u", d->max_priority);
    free(config);

    /* protected content and the HuC: Mesa takes a refusal as "not there" */
    {
        struct drm_xe_query_uc_fw_version huc = { .uc_type = XE_QUERY_UC_TYPE_HUC };
        struct drm_xe_device_query q = { .query = DRM_XE_DEVICE_QUERY_UC_FW_VERSION, .size = sizeof(huc),
                                         .data = ANV_UP(&huc) };
        uint64_t pxp[2] = { 0, 0 };
        struct drm_xe_device_query q2 = { .query = 9 /* DRM_XE_DEVICE_QUERY_PXP_STATUS */, .size = sizeof(pxp),
                                          .data = ANV_UP(pxp) };
        const int r1 = ANV_CALL(d, DRM_IOCTL_XE_DEVICE_QUERY, q2), r2 = ANV_CALL(d, DRM_IOCTL_XE_DEVICE_QUERY, q);

        ANV_CHECK(d, r1 != 0, "no protected content (errno %d), HuC query errno %d (ver %u.%u.%u)",
                  r1, r2, r2 == 0 ? huc.major_ver : 0, r2 == 0 ? huc.minor_ver : 0, r2 == 0 ? huc.patch_ver : 0);
    }

    /* vk_drm_syncobj_get_type: create signalled, a wait that must not block, timelines, destroy */
    {
        const uint32_t s = anv_syncobj_create(d, DRM_SYNCOBJ_CREATE_SIGNALED);
        struct drm_get_cap cap = { .capability = DRM_CAP_SYNCOBJ_TIMELINE };
        const int w = anv_wait(d, s, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL);
        const int c = ANV_CALL(d, DRM_IOCTL_GET_CAP, cap);

        ANV_CHECK(d, s && w == 0 && c == 0 && cap.value == 1 && anv_syncobj_destroy(d, s) == 0,
                  "sync object type: handle %u, wait errno %d, timelines errno %d value %llu", s, w, c,
                  (unsigned long long)cap.value);
    }

    /* xe_gem_read_render_timestamp: can the render engine's timestamp be read, and paired with the CPU's clock */
    {
        struct drm_xe_query_engine_cycles ec;
        const int ret = anv_cycles(d, &ec);

        ANV_CHECK(d, ret == 0 && ec.width == 36 && ec.engine_cycles && ec.cpu_timestamp,
                  "engine cycles: errno %d, %llu at %llu ns (read took %llu ns), %u bits", ret,
                  (unsigned long long)ec.engine_cycles, (unsigned long long)ec.cpu_timestamp,
                  (unsigned long long)ec.cpu_delta, ec.width);
    }

    /* xe_engine_get_info, and the GuC's submission version, which decides whether compute engines are used */
    engines = anv_query(d, DRM_XE_DEVICE_QUERY_ENGINES, NULL);
    for (i = 0; engines && i < engines->num_engines; i++) {
        const uint16_t c = engines->engines[i].instance.engine_class;

        d->n_render += c == DRM_XE_ENGINE_CLASS_RENDER;
        d->n_copy += c == DRM_XE_ENGINE_CLASS_COPY;
        d->n_compute += c == DRM_XE_ENGINE_CLASS_COMPUTE;
    }
    ANV_CHECK(d, engines && d->n_render >= 1 && d->n_copy >= 1, "engines: %u render, %u copy, %u compute",
              d->n_render, d->n_copy, d->n_compute);
    free(engines);
    {
        struct drm_xe_query_uc_fw_version guc = { .uc_type = XE_QUERY_UC_TYPE_GUC_SUBMISSION };
        struct drm_xe_device_query q = { .query = DRM_XE_DEVICE_QUERY_UC_FW_VERSION, .size = sizeof(guc),
                                         .data = ANV_UP(&guc) };
        const int ret = ANV_CALL(d, DRM_IOCTL_XE_DEVICE_QUERY, q);

        d->guc_version = guc.major_ver << 16 | guc.minor_ver << 8 | guc.patch_ver;
        ANV_CHECK(d, ret == 0 && guc.branch_ver == 0 && d->guc_version >= (1u << 16 | 1u << 8 | 3u),
                  "GuC submission version %u.%u.%u", guc.major_ver, guc.minor_ver, guc.patch_ver);
    }
    return d->n_render && d->n_copy ? 0 : -1;
}

/* --- create ---------------------------------------------------------------------------------------------------- */

static int anv_create(struct anv_dev *d)
{
    struct drm_xe_vm_create vc = { .flags = DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE };
    struct drm_xe_vm_bind_op op;
    volatile uint32_t *cs;
    int ret;

    anv_step(d, "create: address space, bind timeline, the null heap, buffers, queues, the init batch");
    ret = ANV_CALL(d, DRM_IOCTL_XE_VM_CREATE, vc);
    d->vm = vc.vm_id;
    ANV_CHECK(d, ret == 0 && d->vm, "VM_CREATE with scratch (errno %d)", ret);
    /* intel_bind_timeline_init: a sync object created signalled, used as a timeline from the first bind on */
    d->bind_timeline = anv_syncobj_create(d, DRM_SYNCOBJ_CREATE_SIGNALED);
    ANV_CHECK(d, d->bind_timeline, "the bind timeline's sync object");
    if (!d->vm || !d->bind_timeline)
        return -1;

    /* anv_device_bind_null_va: 8 GiB that map nothing */
    ret = anv_bind_one(d, anv_op_null(ANV_NULL_HEAP, ANV_NULL_SIZE));
    d->null_bound = !ret;
    ANV_CHECK(d, ret == 0, "the null heap: 8 GiB of nothing at %#llx (errno %d)", (unsigned long long)ANV_NULL_HEAP,
              ret);

    /* the workaround buffer: mapped, captured in an error dump */
    d->wa_bo = anv_bo_alloc(d, 8192, 1, 0);
    d->wa = d->wa_bo ? anv_bo_map(d, d->wa_bo) : NULL;
    op = anv_op_map(d->wa_bo, ANV_WA_ADDR, ANV_64K, 1);
    op.flags = DRM_XE_VM_BIND_FLAG_DUMPABLE;
    ret = d->wa ? anv_bind_one(d, op) : -1;
    ANV_CHECK(d, d->wa_bo && d->wa && ret == 0, "the workaround buffer: handle %u, mapped at %p, bound (errno %d)",
              d->wa_bo, (void *)(uintptr_t)d->wa, ret);
    /* a new buffer holds nothing of anybody's */
    ANV_CHECK(d, d->wa && d->wa[0] == 0 && d->wa[1023] == 0 && d->wa[16383] == 0, "a new buffer reads as zero");

    /* a batch buffer: anv puts those into the null heap, over what is mapped there */
    d->batch_bo = anv_bo_alloc(d, ANV_64K, 1, 0);
    d->batch = d->batch_bo ? anv_bo_map(d, d->batch_bo) : NULL;
    ret = d->batch ? anv_bind_one(d, anv_op_map(d->batch_bo, ANV_BATCH_ADDR, ANV_64K, 1)) : -1;
    ANV_CHECK(d, d->batch_bo && d->batch && ret == 0, "a batch buffer inside the null heap (errno %d)", ret);

    /* a buffer of the application's in video memory, and one that must be in system memory */
    d->user_bo = anv_bo_alloc(d, 2 * ANV_64K, 1, 0);
    d->user = d->user_bo ? anv_bo_map(d, d->user_bo) : NULL;
    ret = d->user ? anv_bind_one(d, anv_op_map(d->user_bo, ANV_USER_ADDR, 2 * ANV_64K, 1)) : -1;
    ANV_CHECK(d, d->user && ret == 0, "a buffer in video memory, mapped and bound (errno %d)", ret);
    d->smem_bo = anv_bo_alloc(d, ANV_64K, 1, 1);
    d->smem = d->smem_bo ? anv_bo_map(d, d->smem_bo) : NULL;
    ret = d->smem ? anv_bind_one(d, anv_op_map(d->smem_bo, ANV_SMEM_ADDR, ANV_64K, 0)) : -1;
    ANV_CHECK(d, d->smem && ret == 0, "a buffer in system memory, mapped and bound (errno %d)", ret);
    if (!d->wa || !d->batch || !d->user || !d->smem)
        return -1;

    /* the queues: render with its bind queue; copy with its bind queue and its companion render queue */
    d->q_render = anv_queue_create(d, DRM_XE_ENGINE_CLASS_RENDER, d->n_render);
    d->q_render_bind = anv_bind_queue_create(d);
    d->q_copy = anv_queue_create(d, DRM_XE_ENGINE_CLASS_COPY, d->n_copy);
    d->q_copy_bind = anv_bind_queue_create(d);
    d->q_companion = anv_queue_create(d, DRM_XE_ENGINE_CLASS_RENDER, d->n_render);
    ANV_CHECK(d, d->q_render && d->q_render_bind && d->q_copy && d->q_copy_bind && d->q_companion,
              "queues: render %u (bind queue %u), copy %u (bind queue %u, companion %u)", d->q_render,
              d->q_render_bind, d->q_copy, d->q_copy_bind, d->q_companion);
    if (!d->q_render || !d->q_render_bind || !d->q_copy || !d->q_copy_bind || !d->q_companion)
        return -1;

    /* the init batch of each queue (anv_async_submit: a binary sync object to signal, the binds to wait for) */
    cs = anv_sdi(d->batch, ANV_WA_ADDR + 64, 0x1a1a0001);
    *cs++ = ANV_MI_BATCH_BUFFER_END;
    cs = anv_sdi(d->batch + 16, ANV_WA_ADDR + 68, 0x1a1a0002);
    *cs++ = ANV_MI_BATCH_BUFFER_END;
    cs = anv_sdi(d->batch + 32, ANV_WA_ADDR + 72, 0x1a1a0003);
    *cs++ = ANV_MI_BATCH_BUFFER_END;
    anv_run_batch(d, d->q_render, 0, "the render queue's init batch");
    anv_run_batch(d, d->q_copy, 16, "the copy queue's init batch");
    anv_run_batch(d, d->q_companion, 32, "the companion queue's init batch");
    ANV_CHECK(d, d->wa[16] == 0x1a1a0001 && d->wa[17] == 0x1a1a0002 && d->wa[18] == 0x1a1a0003,
              "the init batches ran: %#x %#x %#x", d->wa[16], d->wa[17], d->wa[18]);
    return 0;
}

/* --- frames ---------------------------------------------------------------------------------------------------- */

static int anv_frames(struct anv_dev *d)
{
    const unsigned int frames = d->frames ? d->frames : 16;
    const uint32_t wait_flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
    const uint32_t fence = anv_syncobj_create(d, 0), tl = anv_syncobj_create(d, 0);
    struct drm_xe_sync syncs[4];
    unsigned int i, bad = 0, late = 0;
    volatile uint32_t *cs;
    uint64_t value;
    int ret;

    anv_step(d, "frames: submits with a timeline semaphore and a fence");
    /* a timeline semaphore with an initial value (vk_drm_syncobj_init) */
    ret = anv_timeline_signal(d, tl, 1);
    value = anv_query_point(d, tl);
    ANV_CHECK(d, fence && tl && ret == 0 && value == 1, "a timeline semaphore at 1 (errno %d, value %llu)", ret,
              (unsigned long long)value);
    if (!fence || !tl)
        return -1;
    /* an unsignalled fence, looked at: not ready, and the look does not block */
    ret = anv_wait(d, fence, 0, wait_flags);
    ANV_CHECK(d, ret == ETIME, "a fence nothing was submitted for: errno %d", ret);

    for (i = 0; i < frames; i++) {
        const uint64_t k = i + 1;
        const uint32_t ofs = 64 + (i % 64) * 8;
        uint64_t t0 = 0;

        /* vk_queue_submit: is the point the submit waits for there, or must it be waited for first? */
        ret = anv_timeline_wait(d, tl, k, 0, wait_flags | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE);
        bad += ret != 0;
        cs = anv_sdi(d->batch + ofs, ANV_USER_ADDR + 4 * (i % 1024), 0xf0000000u + i);
        *cs++ = ANV_MI_BATCH_BUFFER_END;
        syncs[0] = anv_sync(tl, k, 0);
        syncs[1] = anv_sync(tl, k + 1, 1);
        syncs[2] = anv_sync(fence, 0, 1);
        syncs[3] = anv_bind_wait(d);
        if (d->now)
            t0 = d->now(d->ctx);
        ret = anv_exec(d, d->q_render, ANV_BATCH_ADDR + 4ull * ofs, syncs, 4);
        bad += ret != 0;
        /* vkWaitForFences */
        if (!ret)
            ret = anv_wait(d, fence, anv_deadline(d, 10000000000ull), wait_flags);
        if (d->now && !ret) {
            const uint64_t ns = d->now(d->ctx) - t0;

            d->exec_ns_total += ns;
            if (!d->exec_ns_best || ns < d->exec_ns_best)
                d->exec_ns_best = ns;
        }
        bad += ret != 0;
        /* vkGetSemaphoreCounterValue; the job's store; vkResetFences */
        late += anv_query_point(d, tl) != k + 1;
        late += d->user[i % 1024] != 0xf0000000u + i;
        {
            struct drm_syncobj_array a = { .handles = ANV_UP(&fence), .count_handles = 1 };

            bad += ANV_CALL(d, DRM_IOCTL_SYNCOBJ_RESET, a) != 0;
        }
    }
    ANV_CHECK(d, !bad && !late, "%u submits, each waiting for the timeline's value and raising it: %u call(s) "
              "failed, %u result(s) wrong", frames, bad, late);
    value = anv_query_point(d, tl);
    ANV_CHECK(d, value == frames + 1, "the timeline semaphore reads %llu", (unsigned long long)value);

    /* a burst: eight jobs handed over without waiting, each to run after the one before it */
    anv_step(d, "frames: a burst of jobs that wait for each other");
    for (i = 0, bad = 0; i < 8; i++) {
        const uint32_t ofs = 1024 + i * 16;

        /* each adds one to what the job before it left: the order is in the result */
        cs = anv_copy(d->batch + ofs, ANV_USER_ADDR + 0x8000 + 4 * (i + 1), ANV_USER_ADDR + 0x8000 + 4 * i);
        cs = anv_sdi(cs, ANV_USER_ADDR + 0x9000 + 4 * i, 0xb0000000u + i);
        *cs++ = ANV_MI_BATCH_BUFFER_END;
        syncs[0] = anv_sync(tl, value + i, 0);
        syncs[1] = anv_sync(tl, value + i + 1, 1);
        syncs[2] = anv_bind_wait(d);
        if (!i)
            d->user[0x8000 / 4] = 0x600d0000;
        bad += anv_exec(d, d->q_render, ANV_BATCH_ADDR + 4ull * ofs, syncs, 3) != 0;
    }
    /* vkWaitSemaphores for the last value; a value nobody will signal is not there */
    ret = !bad ? anv_timeline_wait(d, tl, value + 8, anv_deadline(d, 10000000000ull), wait_flags) : EIO;
    ANV_CHECK(d, !bad && ret == 0 && anv_query_point(d, tl) == value + 8 && d->user[0x8000 / 4 + 8] == 0x600d0000 &&
              d->user[0x9000 / 4 + 7] == 0xb0000007, "the burst: %u exec(s) failed, wait errno %d, value %llu, "
              "the last job read %#x", bad, ret, (unsigned long long)anv_query_point(d, tl),
              d->user[0x8000 / 4 + 8]);
    ret = anv_timeline_wait(d, tl, value + 9, 0, wait_flags | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE);
    ANV_CHECK(d, ret == ETIME, "a value that was not submitted yet is not available: errno %d", ret);
    value += 8;

    /* a job on the copy queue, and its companion on the render queue waiting for the same things */
    anv_step(d, "frames: the copy queue and its companion");
    {
        const uint32_t s_copy = anv_syncobj_create(d, 0), s_comp = anv_syncobj_create(d, 0);

        cs = anv_sdi(d->batch + 2048, ANV_SMEM_ADDR + 16, 0xc0c0c0c0);
        *cs++ = ANV_MI_BATCH_BUFFER_END;
        cs = anv_sdi(d->batch + 2064, ANV_SMEM_ADDR + 20, 0xc1c1c1c1);
        *cs++ = ANV_MI_BATCH_BUFFER_END;
        syncs[0] = anv_sync(tl, value, 0);
        syncs[1] = anv_sync(s_copy, 0, 1);
        syncs[2] = anv_bind_wait(d);
        ret = anv_exec(d, d->q_copy, ANV_BATCH_ADDR + 4ull * 2048, syncs, 3);
        syncs[1] = anv_sync(s_comp, 0, 1);
        ret |= anv_exec(d, d->q_companion, ANV_BATCH_ADDR + 4ull * 2064, syncs, 3);
        if (!ret) {
            ret |= anv_wait(d, s_copy, anv_deadline(d, 10000000000ull), wait_flags);
            ret |= anv_wait(d, s_comp, anv_deadline(d, 10000000000ull), wait_flags);
        }
        ANV_CHECK(d, s_copy && s_comp && ret == 0 && d->smem[4] == 0xc0c0c0c0 && d->smem[5] == 0xc1c1c1c1,
                  "copy queue and companion: errno %d, stored %#x and %#x in system memory", ret, d->smem[4],
                  d->smem[5]);
        anv_syncobj_destroy(d, s_copy);
        anv_syncobj_destroy(d, s_comp);
    }
    ANV_CHECK(d, anv_syncobj_destroy(d, fence) == 0 && anv_syncobj_destroy(d, tl) == 0, "fence and semaphore destroyed");
    return 0;
}

/* --- sparse ---------------------------------------------------------------------------------------------------- */

static int anv_sparse(struct anv_dev *d)
{
    const uint32_t sem = anv_syncobj_create(d, 0);
    struct drm_xe_vm_bind_op ops[2];
    struct drm_xe_sync sync;
    struct drm_xe_vm_bind b;
    volatile uint32_t *cs;
    int ret;

    anv_step(d, "sparse: a resource of nothing, memory bound into it through the bind queue, and taken out again");
    /* anv_init_sparse_bindings: the whole resource maps nothing; no queue, nothing to signal */
    memset(&b, 0, sizeof(b));
    b.vm_id = d->vm;
    b.num_binds = 1;
    b.bind = anv_op_null(ANV_SPARSE, 4 * ANV_SPARSE_BLOCK);
    ret = ANV_CALL(d, DRM_IOCTL_XE_VM_BIND, b);
    d->sparse_bound = !ret;
    ANV_CHECK(d, ret == 0, "a sparse resource of four blocks, all nothing (errno %d)", ret);

    d->sparse_bo = anv_bo_alloc(d, 2 * ANV_SPARSE_BLOCK, 1, 0);
    d->sparse = d->sparse_bo ? anv_bo_map(d, d->sparse_bo) : NULL;
    ANV_CHECK(d, d->sparse_bo && d->sparse && sem, "memory for it");
    if (!d->sparse || !sem)
        return -1;

    /* vkQueueBindSparse: two blocks of the buffer into blocks 1 and 3, on the bind queue, signalling a semaphore */
    memset(ops, 0, sizeof(ops));
    ops[0] = anv_op_map(d->sparse_bo, ANV_SPARSE + ANV_SPARSE_BLOCK, ANV_SPARSE_BLOCK, 1);
    ops[1] = anv_op_map(d->sparse_bo, ANV_SPARSE + 3 * ANV_SPARSE_BLOCK, ANV_SPARSE_BLOCK, 1);
    ops[1].obj_offset = ANV_SPARSE_BLOCK;
    sync = anv_sync(sem, 0, 1);
    memset(&b, 0, sizeof(b));
    b.vm_id = d->vm;
    b.exec_queue_id = d->q_render_bind;
    b.num_binds = 2;
    b.vector_of_binds = ANV_UP(ops);
    b.num_syncs = 1;
    b.syncs = ANV_UP(&sync);
    ret = ANV_CALL(d, DRM_IOCTL_XE_VM_BIND, b);
    ANV_CHECK(d, ret == 0 && anv_wait(d, sem, anv_deadline(d, 5000000000ull), DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0,
              "two blocks bound on the bind queue, the semaphore signalled (errno %d)", ret);

    /* a job that writes through all four blocks and reads them back into the user buffer */
    d->user[0x2000 / 4] = d->user[0x2000 / 4 + 1] = d->user[0x2000 / 4 + 2] = d->user[0x2000 / 4 + 3] = 0x77777777;
    cs = d->batch + 3072;
    cs = anv_sdi(cs, ANV_SPARSE + 0 * ANV_SPARSE_BLOCK + 32, 0x5a000000);
    cs = anv_sdi(cs, ANV_SPARSE + 1 * ANV_SPARSE_BLOCK + 32, 0x5a000001);
    cs = anv_sdi(cs, ANV_SPARSE + 2 * ANV_SPARSE_BLOCK + 32, 0x5a000002);
    cs = anv_sdi(cs, ANV_SPARSE + 3 * ANV_SPARSE_BLOCK + 32, 0x5a000003);
    cs = anv_copy(cs, ANV_USER_ADDR + 0x2000, ANV_SPARSE + 0 * ANV_SPARSE_BLOCK + 32);
    cs = anv_copy(cs, ANV_USER_ADDR + 0x2004, ANV_SPARSE + 1 * ANV_SPARSE_BLOCK + 32);
    cs = anv_copy(cs, ANV_USER_ADDR + 0x2008, ANV_SPARSE + 2 * ANV_SPARSE_BLOCK + 32);
    cs = anv_copy(cs, ANV_USER_ADDR + 0x200c, ANV_SPARSE + 3 * ANV_SPARSE_BLOCK + 32);
    *cs++ = ANV_MI_BATCH_BUFFER_END;
    anv_run_batch(d, d->q_render, 3072, "a job through the sparse resource");
    ANV_CHECK(d, d->user[0x2000 / 4] == 0 && d->user[0x2000 / 4 + 1] == 0x5a000001 && d->user[0x2000 / 4 + 2] == 0 &&
              d->user[0x2000 / 4 + 3] == 0x5a000003 && d->sparse[8] == 0x5a000001 &&
              d->sparse[ANV_SPARSE_BLOCK / 4 + 8] == 0x5a000003,
              "bound blocks hold what was written (%#x, %#x), unbound ones read zero (%#x, %#x); the buffer has "
              "%#x and %#x", d->user[0x2000 / 4 + 1], d->user[0x2000 / 4 + 3], d->user[0x2000 / 4],
              d->user[0x2000 / 4 + 2], d->sparse[8], d->sparse[ANV_SPARSE_BLOCK / 4 + 8]);

    /* unbinding a block is binding nothing over it */
    memset(&b, 0, sizeof(b));
    b.vm_id = d->vm;
    b.exec_queue_id = d->q_render_bind;
    b.num_binds = 1;
    b.bind = anv_op_null(ANV_SPARSE + ANV_SPARSE_BLOCK, ANV_SPARSE_BLOCK);
    ret = ANV_CALL(d, DRM_IOCTL_XE_VM_BIND, b);
    cs = anv_sdi(d->batch + 3200, ANV_SPARSE + ANV_SPARSE_BLOCK + 32, 0x5b5b5b5b);
    cs = anv_copy(cs, ANV_USER_ADDR + 0x2004, ANV_SPARSE + 1 * ANV_SPARSE_BLOCK + 32);
    cs = anv_copy(cs, ANV_USER_ADDR + 0x200c, ANV_SPARSE + 3 * ANV_SPARSE_BLOCK + 32);
    *cs++ = ANV_MI_BATCH_BUFFER_END;
    anv_run_batch(d, d->q_render, 3200, "a job after one block was unbound");
    ANV_CHECK(d, ret == 0 && d->user[0x2000 / 4 + 1] == 0 && d->user[0x2000 / 4 + 3] == 0x5a000003 &&
              d->sparse[8] == 0x5a000001, "the unbound block reads zero and takes no write, its neighbour is as it "
              "was (errno %d; %#x, %#x; the buffer still has %#x)", ret, d->user[0x2000 / 4 + 1],
              d->user[0x2000 / 4 + 3], d->sparse[8]);
    anv_syncobj_destroy(d, sem);
    return 0;
}

static void anv_sparse_free(struct anv_dev *d)
{
    struct drm_xe_vm_bind b;
    int ret = 0;

    /* anv_free_sparse_bindings: the whole resource in one unmap, whatever it is made of by now */
    if (d->sparse_bound) {
        memset(&b, 0, sizeof(b));
        b.vm_id = d->vm;
        b.num_binds = 1;
        b.bind = anv_op_unmap(ANV_SPARSE, 4 * ANV_SPARSE_BLOCK);
        ret = ANV_CALL(d, DRM_IOCTL_XE_VM_BIND, b);
        d->sparse_bound = 0;
    }
    if (d->sparse)
        ret |= anv_bo_unmap(d, d->sparse);
    if (d->sparse_bo) {
        ret |= anv_bind_one(d, anv_op_unmap_all(d->sparse_bo));
        ret |= anv_bo_close(d, d->sparse_bo);
    }
    ANV_CHECK(d, ret == 0, "the sparse resource and its memory given back (errno %d)", ret);
    d->sparse = NULL;
    d->sparse_bo = 0;
}

/* --- host pointer ---------------------------------------------------------------------------------------------- */

static int anv_host_pointer(struct anv_dev *d)
{
    struct drm_xe_vm_bind_op op;
    volatile uint32_t *cs, *host;
    unsigned int i, bad = 0;
    void *mem = NULL;
    int ret;

    anv_step(d, "host pointer: this process's own memory, read and written by the card");
    if (posix_memalign(&mem, 4096, ANV_HOST_PAGES * 4096))
        mem = NULL;
    ANV_CHECK(d, mem != NULL, "%u pages of this process's memory", ANV_HOST_PAGES);
    if (!mem)
        return -1;
    d->host = mem;
    host = mem;
    for (i = 0; i < ANV_HOST_PAGES * 1024; i++)
        host[i] = 0x48000000u + i;

    /* anv_device_import_bo_from_host_ptr: no handle; the pointer is in the bind itself, cached and coherent */
    op = anv_op_map(0, ANV_HOSTPTR, ANV_HOST_PAGES * 4096ull, 0);
    op.op = DRM_XE_VM_BIND_OP_MAP_USERPTR;
    op.userptr = ANV_UP(mem);
    ret = anv_bind_one(d, op);
    d->host_bound = !ret;
    ANV_CHECK(d, ret == 0, "DRM_XE_VM_BIND_OP_MAP_USERPTR (errno %d)", ret);
    if (ret)
        return -1;

    /* the card reads a dword of every page into the user buffer and writes one into every page */
    cs = d->batch + 4096;
    for (i = 0; i < ANV_HOST_PAGES; i++) {
        cs = anv_copy(cs, ANV_USER_ADDR + 0x3000 + 4 * i, ANV_HOSTPTR + 4096ull * i + 40);
        cs = anv_sdi(cs, ANV_HOSTPTR + 4096ull * i + 80, 0x9d000000u + i);
    }
    *cs++ = ANV_MI_BATCH_BUFFER_END;
    anv_run_batch(d, d->q_render, 4096, "a job on the process's memory");
    for (i = 0; i < ANV_HOST_PAGES; i++) {
        bad += d->user[0x3000 / 4 + i] != 0x48000000u + i * 1024 + 10;
        bad += host[i * 1024 + 20] != 0x9d000000u + i;
        bad += host[i * 1024 + 21] != 0x48000000u + i * 1024 + 21;
    }
    ANV_CHECK(d, !bad, "the card read %u pages of it and wrote into each: %u value(s) wrong", ANV_HOST_PAGES, bad);
    return 0;
}

static void anv_host_pointer_free(struct anv_dev *d)
{
    int ret = 0;

    /* xe_vm_unbind_bo for a host pointer: by range, there being no handle */
    if (d->host_bound)
        ret = anv_bind_one(d, anv_op_unmap(ANV_HOSTPTR, ANV_HOST_PAGES * 4096ull));
    d->host_bound = 0;
    if (d->host) {
        volatile uint32_t *host = d->host;

        /* the memory is the process's again, and still its own */
        host[7] = 0x12345678;
        ANV_CHECK(d, ret == 0 && host[7] == 0x12345678 && host[20] == 0x9d000000u,
                  "the host pointer unbound; the memory is as the card left it (errno %d)", ret);
        free(d->host);
        d->host = NULL;
    }
}

/* --- payloads -------------------------------------------------------------------------------------------------- */

static int anv_payloads(struct anv_dev *d)
{
    const uint32_t wait_flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL;
    const uint32_t a = anv_syncobj_create(d, 0), b = anv_syncobj_create(d, 0), c = anv_syncobj_create(d, 0);
    const uint32_t tl = anv_syncobj_create(d, 0), tl2 = anv_syncobj_create(d, 0), tmp = anv_syncobj_create(d, 0);
    struct drm_xe_sync syncs[2];
    volatile uint32_t *cs;
    int ret;

    anv_step(d, "payloads: what one sync object waits for, copied into others");
    ANV_CHECK(d, a && b && c && tl && tl2 && tmp, "six sync objects");
    if (!a || !b || !c || !tl || !tl2 || !tmp)
        return -1;
    /* one job signals a binary object and point 3 of a timeline */
    cs = anv_sdi(d->batch + 5120, ANV_WA_ADDR + 128, 0x7a7a0001);
    *cs++ = ANV_MI_BATCH_BUFFER_END;
    syncs[0] = anv_sync(a, 0, 1);
    syncs[1] = anv_bind_wait(d);
    ret = anv_exec(d, d->q_render, ANV_BATCH_ADDR + 4ull * 5120, syncs, 2);
    ret |= anv_timeline_signal(d, tl, 3);
    /* one to one: binary into binary, a timeline's point into a point of another */
    ret |= anv_transfer(d, b, 0, a, 0);
    ret |= anv_transfer(d, tl2, 2, tl, 3);
    ANV_CHECK(d, ret == 0 && anv_wait(d, b, anv_deadline(d, 5000000000ull), wait_flags) == 0 &&
              anv_query_point(d, tl2) == 2 && d->wa[32] == 0x7a7a0001,
              "one to one: errno %d; the copy finished with the job, the second timeline reads %llu", ret,
              (unsigned long long)anv_query_point(d, tl2));
    /* many to many: through a temporary object, a point per source, taken out again as a whole */
    ret = anv_transfer(d, tmp, 1, a, 0);
    ret |= anv_transfer(d, tmp, 2, tl, 3);
    ret |= anv_transfer(d, c, 0, tmp, 0);
    ret |= anv_transfer(d, tl2, 7, tmp, 0);
    ANV_CHECK(d, ret == 0 && anv_wait(d, c, anv_deadline(d, 5000000000ull), wait_flags) == 0 &&
              anv_query_point(d, tl2) == 7, "many to many: errno %d; the second timeline reads %llu", ret,
              (unsigned long long)anv_query_point(d, tl2));
    ret = anv_syncobj_destroy(d, a) | anv_syncobj_destroy(d, b) | anv_syncobj_destroy(d, c) |
          anv_syncobj_destroy(d, tl) | anv_syncobj_destroy(d, tl2) | anv_syncobj_destroy(d, tmp);
    ANV_CHECK(d, ret == 0, "the six destroyed");
    return 0;
}

/* --- status ---------------------------------------------------------------------------------------------------- */

static void anv_status(struct anv_dev *d, uint64_t cycles0, uint64_t cpu0)
{
    const uint32_t queues[5] = { d->q_render, d->q_render_bind, d->q_copy, d->q_copy_bind, d->q_companion };
    struct drm_xe_query_mem_regions *regions;
    unsigned int i, banned = 0, failed = 0;

    anv_step(d, "status: queues, memory in use, timestamps");
    /* anv_xe_device_check_status */
    for (i = 0; i < 5; i++) {
        struct drm_xe_exec_queue_get_property p = { .exec_queue_id = queues[i],
                                                    .property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN };

        failed += ANV_CALL(d, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, p) != 0;
        banned += p.value != 0;
    }
    ANV_CHECK(d, !failed && !banned, "no queue is banned (%u question(s) failed, %u banned)", failed, banned);

    /* intel_device_info_update_memory_info */
    regions = anv_query(d, DRM_XE_DEVICE_QUERY_MEM_REGIONS, NULL);
    for (i = 0; regions && i < regions->num_mem_regions; i++) {
        const struct drm_xe_mem_region *r = &regions->mem_regions[i];

        if (d->admin && !d->shared && r->mem_class == DRM_XE_MEM_REGION_CLASS_VRAM)
            ANV_CHECK(d, r->used > d->vram_used0 && r->used <= r->total_size && r->total_size == d->vram_total,
                      "video memory in use: %llu KiB (%llu KiB when the device was opened)",
                      (unsigned long long)(r->used >> 10), (unsigned long long)(d->vram_used0 >> 10));
        if (d->admin && !d->shared && r->mem_class == DRM_XE_MEM_REGION_CLASS_SYSMEM)
            ANV_CHECK(d, r->used > d->sys_used0 && r->used <= r->total_size,
                      "system memory in use: %llu KiB (%llu KiB when the device was opened)",
                      (unsigned long long)(r->used >> 10), (unsigned long long)(d->sys_used0 >> 10));
    }
    ANV_CHECK(d, regions != NULL, "memory regions, again");
    free(regions);

    /*
     * vkGetCalibratedTimestamps: since the queues were made (the driver keeps the GT awake while there are any) the
     * engine's counter has moved on as the CPU's clock has, at the GT's rate
     */
    {
        struct drm_xe_query_engine_cycles ec;
        uint64_t cycles, ns, want, off;
        const int ret = anv_cycles(d, &ec);

        cycles = (ec.engine_cycles - cycles0) & ((1ull << 36) - 1);
        ns = ec.cpu_timestamp - cpu0;
        want = ns / 1000 * d->reference_clock / 1000000;
        off = cycles > want ? cycles - want : want - cycles;
        ANV_CHECK(d, ret == 0 && ec.cpu_timestamp > cpu0 && cycles && off <= want / 20 + 2000,
                  "timestamps: %llu cycles in %llu us, %llu expected at %u Hz (errno %d)",
                  (unsigned long long)cycles, (unsigned long long)(ns / 1000), (unsigned long long)want,
                  d->reference_clock, ret);
    }
}

/* --- destroy --------------------------------------------------------------------------------------------------- */

static void anv_destroy(struct anv_dev *d)
{
    struct drm_xe_vm_destroy vd = { .vm_id = d->vm };
    uint64_t point;
    int ret;

    anv_step(d, "destroy: queues, buffers, the null heap, the bind timeline, the address space");
    /* anv_xe_destroy_engine: wait until the queue is idle, then destroy it; the bind queue the same way */
    ret = anv_queue_idle(d, d->q_render) | anv_queue_destroy(d, d->q_render);
    ret |= anv_bind_queue_idle(d, d->q_render_bind) | anv_queue_destroy(d, d->q_render_bind);
    ret |= anv_queue_idle(d, d->q_copy) | anv_queue_destroy(d, d->q_copy);
    ret |= anv_queue_idle(d, d->q_companion) | anv_queue_destroy(d, d->q_companion);
    ret |= anv_bind_queue_idle(d, d->q_copy_bind) | anv_queue_destroy(d, d->q_copy_bind);
    ANV_CHECK(d, ret == 0, "the five queues idle and destroyed (errno %d)", ret);

    /* buffers: out of the process, out of the address space, closed */
    ret = anv_bo_unmap(d, d->user) | anv_bind_one(d, anv_op_unmap_all(d->user_bo)) | anv_bo_close(d, d->user_bo);
    ret |= anv_bo_unmap(d, d->smem) | anv_bind_one(d, anv_op_unmap_all(d->smem_bo)) | anv_bo_close(d, d->smem_bo);
    ret |= anv_bo_unmap(d, d->wa) | anv_bind_one(d, anv_op_unmap_all(d->wa_bo)) | anv_bo_close(d, d->wa_bo);
    /* the batch buffer lies in the null heap: unbinding it is binding nothing in its place */
    ret |= anv_bo_unmap(d, d->batch) | anv_bind_one(d, anv_op_null(ANV_BATCH_ADDR, ANV_64K)) |
           anv_bo_close(d, d->batch_bo);
    ANV_CHECK(d, ret == 0, "four buffers unmapped, unbound and closed (errno %d)", ret);

    /* the null heap, in one unmap of 8 GiB */
    ret = anv_bind_one(d, anv_op_unmap(ANV_NULL_HEAP, ANV_NULL_SIZE));
    ANV_CHECK(d, ret == 0, "the null heap unmapped (errno %d)", ret);

    /* intel_bind_timeline_finish: the last bind must have finished before the address space goes */
    point = d->bind_point;
    ret = anv_timeline_wait(d, d->bind_timeline, point, INT64_MAX, 0);
    ANV_CHECK(d, ret == 0 && anv_query_point(d, d->bind_timeline) == point,
              "the bind timeline reached its last point, %llu (errno %d)", (unsigned long long)point, ret);
    ret = anv_syncobj_destroy(d, d->bind_timeline);
    ret |= ANV_CALL(d, DRM_IOCTL_XE_VM_DESTROY, vd);
    ANV_CHECK(d, ret == 0, "bind timeline and address space destroyed (errno %d)", ret);

    /* nothing of it is left in the driver (which only shows while no other process makes or frees anything) */
    if (d->admin && !d->shared) {
        struct drm_xe_query_mem_regions *regions = anv_query(d, DRM_XE_DEVICE_QUERY_MEM_REGIONS, NULL);
        unsigned int i;

        for (i = 0; regions && i < regions->num_mem_regions; i++) {
            const struct drm_xe_mem_region *r = &regions->mem_regions[i];
            const uint64_t was = r->mem_class == DRM_XE_MEM_REGION_CLASS_VRAM ? d->vram_used0 : d->sys_used0;

            ANV_CHECK(d, r->used == was, "%s memory in use is what it was when the device was opened: %llu KiB "
                      "(%llu KiB then)", r->mem_class == DRM_XE_MEM_REGION_CLASS_VRAM ? "video" : "system",
                      (unsigned long long)(r->used >> 10), (unsigned long long)(was >> 10));
        }
        free(regions);
    }
}

/*
 * A job that never ends, which is to signal point 1 of a new timeline: the process that exits, or is killed, while
 * it waits for that point leaves the job on the engine and the driver must take it away.
 */
static int anv_stuck_job(struct anv_dev *d)
{
    struct drm_xe_sync syncs[2];
    volatile uint32_t *cs = d->batch + 6144;
    int ret;

    d->stuck_handle = anv_syncobj_create(d, 0);
    d->stuck_point = 1;
    d->wa[256] = 0;
    *cs++ = ANV_MI_SEMAPHORE_WAIT;
    *cs++ = 1;                                  /* until the dword reads 1, and nobody will write that */
    *cs++ = (uint32_t)(ANV_WA_ADDR + 1024);
    *cs++ = (uint32_t)((ANV_WA_ADDR + 1024) >> 32);
    *cs++ = ANV_MI_BATCH_BUFFER_END;
    syncs[0] = anv_sync(d->stuck_handle, d->stuck_point, 1);
    syncs[1] = anv_bind_wait(d);
    ret = anv_exec(d, d->q_render, ANV_BATCH_ADDR + 4ull * 6144, syncs, 2);
    ANV_CHECK(d, d->stuck_handle && ret == 0, "a job that never ends is on the render engine (errno %d)", ret);
    /* its point is there, and has not been reached */
    ret = anv_timeline_wait(d, d->stuck_handle, 1, 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE);
    ANV_CHECK(d, ret == 0 && anv_timeline_wait(d, d->stuck_handle, 1, 0, 0) == ETIME,
              "its timeline point is available and not signalled");
    return ret;
}

/* The whole sequence. Returns 0 when it got to its end (or to stop_at) with every check passed. */
static int anv_run(struct anv_dev *d)
{
    struct drm_xe_query_engine_cycles ec;

    if (anv_identify(d) || anv_create(d))
        return -1;
    anv_cycles(d, &ec);
    anv_frames(d);
    anv_sparse(d);
    anv_host_pointer(d);
    anv_payloads(d);
    anv_status(d, ec.engine_cycles, ec.cpu_timestamp);
    if (d->stop_at == ANV_STOP_WAITING)
        anv_stuck_job(d);
    if (d->stop_at != ANV_STOP_NONE)
        return d->failed ? -1 : 0;
    anv_host_pointer_free(d);
    anv_sparse_free(d);
    anv_destroy(d);
    return d->failed ? -1 : 0;
}

#endif
