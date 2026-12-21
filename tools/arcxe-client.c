// SPDX-License-Identifier: MIT
/*
 * arcxe-client: a process that opens ArcXe the way a Mesa port would and runs jobs on the card.
 *
 *     clang -O2 -Wall -Ikexts/ArcXe -Ivendor/linux/include/uapi/drm tools/arcxe-client.c \
 *           -framework IOKit -framework CoreFoundation -o out/arcxe-client
 *     sudo out/arcxe-client            (administrators only, unless the config has client-any-user=1)
 *
 * What it does, each step checked:
 *   open, the driver's information call, every device query
 *   an address space, buffers in video memory and system memory, views of them in this process
 *   a buffer in system memory and one in video memory each viewed twice: two mappings, and giving one view back
 *   leaves the other
 *   mappings (three in one call), a context on the render engine, a batch written here and run there
 *   many jobs one after the other; a job on the copy engine
 *   a second connection: its own address space and context; it must see neither the first one's memory nor the
 *   register the first one's context loaded; the first one's context must find both again afterwards
 *   a job that waits for this process while the other connection's job runs
 *   calls with handles that do not exist
 * Options:
 *   --jobs <n>     how many jobs the latency test runs (default 200)
 *   --gap <us>     the process stays away from the driver for this long between two jobs of that test (it spins, so
 *                  the gap is exact); with it the test also says how the jobs' times are spread
 *   --hang         also run a batch that never ends: the driver must take the context away (about 5 s)
 *   --hang-noarb   the same with preemption switched off in the batch: the GuC has to reset the engine
 *   --hang-alone   the same as --hang, but nothing else wants the engine meanwhile: only the driver's own time limit
 *                  for a job ends it
 *   --fault        also run a batch at an address where nothing is, in an address space made without scratch. From
 *                  level 8 on a DG2-G10 or G12 gets scratch all the same (Wa_14016763929): the batch then runs
 *                  through zeroes and loses its context when its time is up (about 5 s), not at once
 *   --srm <r,r,..> instead of the tests: a batch stores these registers (hexadecimal offsets) into a page that
 *                  holds a marker for each, and what the page holds afterwards is printed. A batch of a process is
 *                  not privileged: this shows what the card lets it read
 *   --srm-copy <r,r,..>  the same from a context on the copy engine
 *   --lri <r=v,..> with --srm: the batch first loads these registers with these values
 *   --leak         exit without closing or destroying anything: the driver must take it all back
 *   --die-waiting  the same, with a job still waiting on the engine for this process
 *   --anv          instead of the tests above: the calls Mesa's Vulkan driver makes, in its order and with its
 *                  arguments, from finding out what the device is to a destroyed VkDevice (tools/arcxe-anv.h says
 *                  which): timelines, bind queues, the null heap and mappings over it, sparse binds, a host
 *                  pointer, payload copies, timestamps
 *   --anv-frames <n>   how many submits its frame loop makes (default 200)
 *   --anv-loop <n>     the whole sequence n times, each on a connection of its own
 *   --anv-shared       other processes use the device at the same time: how much memory the device says is in use,
 *                      which is all of theirs too, is not compared with what it was when this one opened it
 *   --anv-hold         go through the sequence and exit without giving anything back: with this process's memory
 *                      pinned for the card, sparse binds in place and queues open
 *   --anv-die-waiting  the same, and with a thread waiting for a timeline point that a job which never ends was to
 *                      signal
 *   -v             print every value checked
 * Exit status 0 when every check passed.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include "arcxe_uapi.h"
#include "arcxe-anv.h"

#define SZ_4K   0x1000u
#define SZ_64K  0x10000u
#define SZ_1M   0x100000u

#define MI_NOOP                 0u
#define MI_BATCH_BUFFER_END     (0x0au << 23)
#define MI_ARB_ON_OFF           (0x08u << 23)
#define MI_STORE_DATA_IMM       ((0x20u << 23) | 2u)
#define MI_LOAD_REGISTER_IMM    ((0x22u << 23) | 1u)
#define MI_STORE_REGISTER_MEM   ((0x24u << 23) | 2u)
#define MI_COPY_MEM_MEM         ((0x2eu << 23) | 3u)
#define MI_SEMAPHORE_WAIT       ((0x1cu << 23) | (1u << 15) | (4u << 12) | 2u)
#define MI_BATCH_BUFFER_START   ((0x31u << 23) | (1u << 8) | 1u)
#define RCS_GPR0                0x2600u     /* the render engine's first general-purpose register */

#define BASE        ((6ull << 39) | (2ull << 30))
#define BATCH_ADDR  (BASE + 0x100000)
#define DATA_ADDR   (BASE + 0x200000)
#define HIDDEN_ADDR (BASE + 0x400000)
#define SYNC_ADDR   (BASE + 0x600000)
#define HOLE_ADDR   (BASE + 0x800000)

static int g_checks, g_failed, g_verbose;

static void check_(int ok, const char *fmt, ...)
{
    va_list ap;

    g_checks++;
    if (ok && !g_verbose)
        return;
    if (!ok)
        g_failed++;
    printf("  %s ", ok ? "ok  " : "FAIL");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

#define CHECK(cond, ...)    check_(!!(cond), __VA_ARGS__)

static uint64_t now_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

/* What ioctl(fd, request, arg) is on Linux. Returns 0, or -1 with errno set. */
static int xe_ioctl_(io_connect_t c, unsigned long request, void *arg, size_t size)
{
    for (;;) {
        uint64_t err = 0;
        uint32_t nerr = 1;
        size_t out = size;
        const kern_return_t kr = IOConnectCallMethod(c, ARCXE_NR(request), NULL, 0, arg, size, &err, &nerr, arg, &out);

        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "  IOConnectCallMethod(%#x): %#x\n", ARCXE_NR(request), kr);
            errno = EIO;
            return -1;
        }
        if (err == EAGAIN)
            continue;
        if (err) {
            errno = (int)err;
            return -1;
        }
        return 0;
    }
}

#define XE_IOCTL(c_, request_, arg_)    xe_ioctl_(c_, request_, &(arg_), sizeof(arg_))
#define UP(p_)                          ((uint64_t)(uintptr_t)(p_))

struct client {
    io_connect_t c;
    uint32_t vm, q, batch, data, hidden, sync, out, out2;
    uint32_t *bb;
    volatile uint32_t *d, *s;
};

static io_connect_t open_driver(void)
{
    const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ArcXe"));
    io_connect_t c = IO_OBJECT_NULL;
    kern_return_t kr;

    if (!service) {
        fprintf(stderr, "ArcXe is not loaded\n");
        return IO_OBJECT_NULL;
    }
    kr = IOServiceOpen(service, mach_task_self(), ARCXE_USER_CLIENT_TYPE, &c);
    IOObjectRelease(service);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "IOServiceOpen: %#x (%s)\n", kr,
                kr == kIOReturnNotPrivileged || (kr == kIOReturnUnsupported && geteuid() != 0) ?
                "administrators only: run with sudo, or set client-any-user=1" :
                "is the driver at level 6, and did its last bring-up end with \"serving\"?");
        return IO_OBJECT_NULL;
    }
    return c;
}

static uint32_t vm_create(io_connect_t c, uint32_t flags)
{
    struct drm_xe_vm_create v = { .flags = flags };

    return XE_IOCTL(c, DRM_IOCTL_XE_VM_CREATE, v) ? 0 : v.vm_id;
}

static uint32_t gem_create(io_connect_t c, uint64_t size, int vram, int visible)
{
    struct drm_xe_gem_create g = { .size = size, .placement = vram ? 2 : 1,
                                   .flags = visible ? DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM : 0,
                                   .cpu_caching = vram ? DRM_XE_GEM_CPU_CACHING_WC : DRM_XE_GEM_CPU_CACHING_WB };

    return XE_IOCTL(c, DRM_IOCTL_XE_GEM_CREATE, g) ? 0 : g.handle;
}

static void *gem_map(io_connect_t c, uint32_t handle, uint64_t *size)
{
    struct drm_arcxe_gem_mmap m = { .handle = handle };

    if (XE_IOCTL(c, DRM_IOCTL_ARCXE_GEM_MMAP, m))
        return NULL;
    if (size)
        *size = m.size;
    return (void *)(uintptr_t)m.addr;
}

static int gem_unmap(io_connect_t c, const volatile void *addr)
{
    struct drm_arcxe_gem_munmap m = { .addr = UP(addr) };

    return XE_IOCTL(c, DRM_IOCTL_ARCXE_GEM_MUNMAP, m);
}

/* Can four bytes at p be read? A write into a pipe copies them in the kernel, which answers EFAULT where the
 * process would have faulted. 1 yes, 0 no, -1 could not tell. */
static int can_read(const volatile void *p)
{
    int fds[2];
    char sink[4];

    if (pipe(fds))
        return -1;
    const ssize_t n = write(fds[1], (const void *)p, sizeof(sink));
    const int e = errno;
    if (n == (ssize_t)sizeof(sink))
        (void)!read(fds[0], sink, sizeof(sink));
    close(fds[0]);
    close(fds[1]);
    return n == (ssize_t)sizeof(sink) ? 1 : e == EFAULT ? 0 : -1;
}

/*
 * Two views of one buffer are two mappings: each has an address of its own, both show the same memory, and giving
 * one back leaves the other. Without kIOMapUnique IOKit hands the process the mapping it already has, at the same
 * address, and the first unmap takes both views (docs/RECORD.md has what the card showed).
 */
static void two_views(io_connect_t c, int vram)
{
    const char *where = vram ? "video memory" : "system memory";
    const uint32_t h = gem_create(c, 1 << 16, vram, vram);
    volatile uint32_t *v1 = h ? gem_map(c, h, NULL) : NULL, *v2 = h ? gem_map(c, h, NULL) : NULL;
    struct drm_gem_close cl = { .handle = h };

    CHECK(h && v1 && v2, "a buffer in %s mapped twice", where);
    if (!h || !v1 || !v2)
        return;
    CHECK(v1 != v2, "the two views are mappings of their own (%p and %p)", (void *)v1, (void *)v2);
    v1[5] = 0x600df00d;
    CHECK(v2[5] == 0x600df00d, "what is written through one view is read through the other (%#x)", v2[5]);
    CHECK(gem_unmap(c, v1) == 0, "the first view given back");
    const int still = can_read(&v2[5]);
    CHECK(still == 1, "the second view is still there after that (%s)", still == 1 ? "readable" : still == 0 ?
          "gone: the first unmap took it too" : "could not be probed");
    if (still == 1)
        CHECK(v2[5] == 0x600df00d, "and still shows the buffer (%#x)", v2[5]);
    /* given back even when the first unmap took its mapping too: the driver's record of the view is still there */
    CHECK(gem_unmap(c, v2) == 0, "the second view given back");
    CHECK(gem_unmap(c, v2) == -1 && errno == ENOENT, "and not a third time (errno %d)", errno);
    CHECK(XE_IOCTL(c, DRM_IOCTL_GEM_CLOSE, cl) == 0, "the buffer closed");
}

static uint32_t syncobj_create(io_connect_t c)
{
    struct drm_syncobj_create s = { 0 };

    return XE_IOCTL(c, DRM_IOCTL_SYNCOBJ_CREATE, s) ? 0 : s.handle;
}

static uint32_t queue_create(io_connect_t c, uint32_t vm, uint16_t class)
{
    struct drm_xe_engine_class_instance eci = { .engine_class = class };
    struct drm_xe_exec_queue_create q = { .width = 1, .num_placements = 1, .vm_id = vm, .instances = UP(&eci) };

    return XE_IOCTL(c, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, q) ? 0 : q.exec_queue_id;
}

static int queue_banned(io_connect_t c, uint32_t q)
{
    struct drm_xe_exec_queue_get_property p = { .exec_queue_id = q, .property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN };

    return XE_IOCTL(c, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, p) ? -1 : (int)p.value;
}

static int exec(io_connect_t c, uint32_t q, uint64_t addr, uint32_t out)
{
    struct drm_xe_sync s = { .type = DRM_XE_SYNC_TYPE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL, .handle = out };
    struct drm_xe_exec e = { .exec_queue_id = q, .num_syncs = 1, .syncs = UP(&s), .address = addr,
                             .num_batch_buffer = 1 };

    return XE_IOCTL(c, DRM_IOCTL_XE_EXEC, e);
}

/* 0 when the sync object's fence has finished within the time, -1 with errno ETIME when not. */
static int wait_sync(io_connect_t c, uint32_t handle, uint64_t timeout_ms)
{
    struct drm_syncobj_wait w = { .handles = UP(&handle), .count_handles = 1,
                                  .timeout_nsec = (int64_t)(now_ns() + timeout_ms * 1000000ull) };

    return XE_IOCTL(c, DRM_IOCTL_SYNCOBJ_WAIT, w);
}

static uint32_t *emit_sdi(uint32_t *cs, uint64_t addr, uint32_t value)
{
    *cs++ = MI_STORE_DATA_IMM;
    *cs++ = (uint32_t)addr;
    *cs++ = (uint32_t)(addr >> 32);
    *cs++ = value;
    return cs;
}

static uint32_t *emit_copy(uint32_t *cs, uint64_t dst, uint64_t src)
{
    *cs++ = MI_COPY_MEM_MEM;
    *cs++ = (uint32_t)dst;
    *cs++ = (uint32_t)(dst >> 32);
    *cs++ = (uint32_t)src;
    *cs++ = (uint32_t)(src >> 32);
    return cs;
}

static uint32_t *emit_srm(uint32_t *cs, uint32_t reg, uint64_t addr)
{
    *cs++ = MI_STORE_REGISTER_MEM;
    *cs++ = reg;
    *cs++ = (uint32_t)addr;
    *cs++ = (uint32_t)(addr >> 32);
    return cs;
}

/* An address space with scratch, a batch buffer, a data page, a page for taking turns, a context: all mapped. */
static int client_setup(struct client *k, int with_hidden)
{
    struct drm_xe_vm_bind_op ops[4];
    struct drm_xe_sync s = { .type = DRM_XE_SYNC_TYPE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL };
    struct drm_xe_vm_bind bind = { 0 };
    uint64_t size = 0;
    uint32_t n = 0;

    k->vm = vm_create(k->c, DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE);
    k->batch = gem_create(k->c, SZ_64K, 1, 1);
    k->data = gem_create(k->c, SZ_4K, 0, 0);
    k->sync = gem_create(k->c, SZ_4K, 0, 0);
    k->hidden = with_hidden ? gem_create(k->c, SZ_1M, 1, 0) : 0;
    k->out = syncobj_create(k->c);
    k->out2 = syncobj_create(k->c);
    CHECK(k->vm && k->batch && k->data && k->sync && k->out && k->out2 && (k->hidden || !with_hidden),
          "address space %u, buffers %u %u %u %u, sync objects %u %u", k->vm, k->batch, k->data, k->sync, k->hidden,
          k->out, k->out2);
    k->bb = gem_map(k->c, k->batch, &size);
    k->d = gem_map(k->c, k->data, NULL);
    k->s = gem_map(k->c, k->sync, NULL);
    CHECK(k->bb && k->d && k->s && size == SZ_64K, "buffers mapped into this process at %p %p %p", (void *)k->bb,
          (void *)k->d, (void *)k->s);
    if (!k->bb || !k->d || !k->s)
        return -1;
    CHECK(k->bb[0] == 0 && k->bb[1000] == 0 && k->bb[SZ_64K / 4 - 1] == 0 && k->d[0] == 0,
          "new buffers read as zero (%#x %#x %#x %#x)", k->bb[0], k->bb[1000], k->bb[SZ_64K / 4 - 1], k->d[0]);

    memset(ops, 0, sizeof(ops));
    ops[n++] = (struct drm_xe_vm_bind_op){ .obj = k->batch, .addr = BATCH_ADDR, .range = SZ_64K };
    ops[n++] = (struct drm_xe_vm_bind_op){ .obj = k->data, .addr = DATA_ADDR, .range = SZ_4K };
    ops[n++] = (struct drm_xe_vm_bind_op){ .obj = k->sync, .addr = SYNC_ADDR, .range = SZ_4K };
    if (with_hidden)
        ops[n++] = (struct drm_xe_vm_bind_op){ .obj = k->hidden, .addr = HIDDEN_ADDR, .range = SZ_1M };
    s.handle = k->out;
    bind.vm_id = k->vm;
    bind.num_binds = n;
    bind.vector_of_binds = UP(ops);
    bind.num_syncs = 1;
    bind.syncs = UP(&s);
    CHECK(!XE_IOCTL(k->c, DRM_IOCTL_XE_VM_BIND, bind) && !wait_sync(k->c, k->out, 0),
          "%u mappings in one bind call, its sync object signalled on return", n);
    k->q = queue_create(k->c, k->vm, DRM_XE_ENGINE_CLASS_RENDER);
    CHECK(k->q, "a context on the render engine: exec queue %u", k->q);
    return k->q ? 0 : -1;
}

/* Runs the batch at batch offset ofs and waits. Returns the nanoseconds from the exec call to the wait's return. */
static int64_t run(struct client *k, uint32_t ofs, const char *what)
{
    const uint64_t t0 = now_ns();
    int ret = exec(k->c, k->q, BATCH_ADDR + ofs, k->out);

    if (!ret)
        ret = wait_sync(k->c, k->out, 3000);
    if (ret || queue_banned(k->c, k->q) != 0) {
        CHECK(0, "%s: %s", what, ret ? strerror(errno) : "the context was taken away");
        return -1;
    }
    return (int64_t)(now_ns() - t0);
}

static uint32_t g_level;        /* the level of the driver's last bring-up */
static int g_has_ccs;

static void queries(io_connect_t c)
{
    union { uint64_t w[128]; struct drm_xe_query_config cfg; struct drm_xe_query_mem_regions mem;
            struct drm_xe_query_engines eng; struct drm_xe_query_gt_list gt; uint8_t b[1024]; } u;
    struct drm_xe_device_query q;
    struct drm_arcxe_info info = { 0 };
    uint32_t i;

    CHECK(!XE_IOCTL(c, DRM_IOCTL_ARCXE_INFO, info) && info.uapi_version == ARCXE_UAPI_VERSION,
          "driver information: interface %u, level %u, %u client(s), flags %#x: waits %s", info.uapi_version,
          info.level, info.clients, info.flags, (info.flags & DRM_ARCXE_INFO_FLAG_IRQ) ?
          "sleep until the card's interrupt" : "poll");
    g_level = info.level;
    {
        const int64_t skew = (int64_t)(now_ns() - info.time_ns);

        CHECK(skew > -50000000 && skew < 50000000, "the driver's clock is this process's CLOCK_UPTIME_RAW (%lld ns apart)",
              (long long)skew);
    }

#define QUERY(which_)                                                                   \
    (memset(&q, 0, sizeof(q)), memset(&u, 0, sizeof(u)), q.query = (which_),            \
     !XE_IOCTL(c, DRM_IOCTL_XE_DEVICE_QUERY, q) && q.size && q.size <= sizeof(u) &&     \
     (q.data = UP(&u), !XE_IOCTL(c, DRM_IOCTL_XE_DEVICE_QUERY, q)))

    CHECK(QUERY(DRM_XE_DEVICE_QUERY_CONFIG) && (u.cfg.info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID] & 0xffff) == 0x56a1,
          "config: device %#llx, flags %#llx, alignment %#llx, %llu address bits, highest priority %llu",
          (unsigned long long)u.cfg.info[0], (unsigned long long)u.cfg.info[1], (unsigned long long)u.cfg.info[2],
          (unsigned long long)u.cfg.info[3], (unsigned long long)u.cfg.info[4]);
    CHECK(QUERY(DRM_XE_DEVICE_QUERY_MEM_REGIONS) && u.mem.num_mem_regions == 2,
          "memory regions: system %llu MiB (%llu KiB used); video %llu MiB, %llu MiB of it reachable, %llu KiB used "
          "(%llu KiB of the reachable part)",
          (unsigned long long)(u.mem.mem_regions[0].total_size >> 20), (unsigned long long)(u.mem.mem_regions[0].used >> 10),
          (unsigned long long)(u.mem.mem_regions[1].total_size >> 20),
          (unsigned long long)(u.mem.mem_regions[1].cpu_visible_size >> 20),
          (unsigned long long)(u.mem.mem_regions[1].used >> 10),
          (unsigned long long)(u.mem.mem_regions[1].cpu_visible_used >> 10));
    /* always shown: what was in use before this process made anything */
    if (!g_verbose)
        printf("  in use at open: system %llu KiB, video %llu KiB (%llu KiB reachable)\n",
               (unsigned long long)(u.mem.mem_regions[0].used >> 10), (unsigned long long)(u.mem.mem_regions[1].used >> 10),
               (unsigned long long)(u.mem.mem_regions[1].cpu_visible_used >> 10));
    {
        uint32_t have_rcs = 0, have_bcs = 0, have_ccs = 0, have_vcs = 0, have_vecs = 0;

        if (QUERY(DRM_XE_DEVICE_QUERY_ENGINES) && u.eng.num_engines >= 2) {
            for (i = 0; i < u.eng.num_engines; i++) {
                const uint16_t cls = u.eng.engines[i].instance.engine_class;

                if (cls == DRM_XE_ENGINE_CLASS_RENDER) have_rcs++;
                else if (cls == DRM_XE_ENGINE_CLASS_COPY) have_bcs++;
                else if (cls == DRM_XE_ENGINE_CLASS_COMPUTE) have_ccs++;
                else if (cls == DRM_XE_ENGINE_CLASS_VIDEO_DECODE) have_vcs++;
                else if (cls == DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE) have_vecs++;
            }
        }
        g_has_ccs = have_ccs != 0;
        CHECK(have_rcs >= 1 && have_bcs >= 1,
              "engines: %u (%u render, %u copy, %u compute, %u decode, %u enhance)",
              u.eng.num_engines, have_rcs, have_bcs, have_ccs, have_vcs, have_vecs);
    }
    CHECK(QUERY(DRM_XE_DEVICE_QUERY_GT_LIST) && u.gt.num_gt == 1 && u.gt.gt_list[0].reference_clock,
          "GT list: %u GT, timestamps at %u Hz", u.gt.num_gt, u.gt.gt_list[0].reference_clock);
    CHECK(QUERY(DRM_XE_DEVICE_QUERY_HWCONFIG), "hwconfig table: %u bytes, begins %#x %#x %#x", q.size,
          (uint32_t)u.w[0], (uint32_t)(u.w[0] >> 32), (uint32_t)u.w[1]);
    if (QUERY(DRM_XE_DEVICE_QUERY_GT_TOPOLOGY)) {
        const uint8_t *b = u.b;
        uint64_t masks[4] = { 0 };

        for (i = 0; i < 4 && b < u.b + q.size; i++) {
            struct drm_xe_query_topology_mask m;

            memcpy(&m, b, sizeof(m));
            memcpy(&masks[i], b + sizeof(m), m.num_bytes < 8 ? m.num_bytes : 8);
            b += sizeof(m) + m.num_bytes;
        }
        CHECK(i == 4 && masks[0], "topology: geometry DSS %#llx, compute DSS %#llx, L3 banks %#llx, EUs per DSS %#llx",
              (unsigned long long)masks[0], (unsigned long long)masks[1], (unsigned long long)masks[2],
              (unsigned long long)masks[3]);
    } else {
        CHECK(0, "topology query: %s", strerror(errno));
    }
    {
        struct drm_xe_query_uc_fw_version fw = { .uc_type = XE_QUERY_UC_TYPE_GUC_SUBMISSION };

        memset(&q, 0, sizeof(q));
        q.query = DRM_XE_DEVICE_QUERY_UC_FW_VERSION;
        q.size = sizeof(fw);
        q.data = UP(&fw);
        CHECK(!XE_IOCTL(c, DRM_IOCTL_XE_DEVICE_QUERY, q) && fw.major_ver, "GuC submission interface %u.%u.%u",
              fw.major_ver, fw.minor_ver, fw.patch_ver);
    }
#undef QUERY
}

static void refusals(struct client *k)
{
    struct drm_gem_close gc = { .handle = 9999 };
    struct drm_xe_vm_destroy vd = { .vm_id = 9999 };
    struct drm_xe_exec_queue_destroy qd = { .exec_queue_id = 9999 };
    struct drm_xe_vm_bind bind = { .vm_id = k->vm, .num_binds = 1,
                                   .bind = { .obj = 9999, .addr = HOLE_ADDR, .range = SZ_4K } };
    struct drm_xe_exec e = { .exec_queue_id = 9999, .address = BATCH_ADDR, .num_batch_buffer = 1 };
    struct drm_xe_wait_user_fence wf = { 0 };
    uint8_t junk[64] = { 0 };
    uint64_t err = 0;
    uint32_t nerr = 1;
    size_t out = sizeof(junk);
    int r[6], e_[6];

    r[0] = XE_IOCTL(k->c, DRM_IOCTL_GEM_CLOSE, gc);                 e_[0] = errno;
    r[1] = XE_IOCTL(k->c, DRM_IOCTL_XE_VM_DESTROY, vd);             e_[1] = errno;
    r[2] = XE_IOCTL(k->c, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, qd);     e_[2] = errno;
    r[3] = XE_IOCTL(k->c, DRM_IOCTL_XE_VM_BIND, bind);              e_[3] = errno;
    r[4] = XE_IOCTL(k->c, DRM_IOCTL_XE_EXEC, e);                    e_[4] = errno;
    r[5] = XE_IOCTL(k->c, DRM_IOCTL_XE_WAIT_USER_FENCE, wf);        e_[5] = errno;
    CHECK(r[0] && e_[0] == EINVAL && r[1] && e_[1] == ENOENT && r[2] && e_[2] == ENOENT && r[3] && e_[3] == ENOENT &&
          r[4] && e_[4] == ENOENT && r[5] && e_[5] == EOPNOTSUPP,
          "handles that do not exist are refused (errno %d %d %d %d %d), a call that is not ported says so (%d)",
          e_[0], e_[1], e_[2], e_[3], e_[4], e_[5]);
    /* a call number the driver does not have, and a structure of the wrong size */
    CHECK(IOConnectCallMethod(k->c, 0x7f, NULL, 0, junk, sizeof(junk), &err, &nerr, junk, &out) == KERN_SUCCESS &&
          err == ENOTTY, "an unknown call number: errno %llu", (unsigned long long)err);
    nerr = 1;
    out = sizeof(junk);
    CHECK(IOConnectCallMethod(k->c, ARCXE_NR(DRM_IOCTL_XE_EXEC), NULL, 0, junk, 24, &err, &nerr, junk, &out) ==
          KERN_SUCCESS && err == EINVAL, "a structure of the wrong size: errno %llu", (unsigned long long)err);
    /* calls by number (ARCXE_SEL_BY_NUMBER, interface version 3): one that is there, one that is not, and a
     * number that cannot be one, or none */
    {
        struct drm_arcxe_info info = { 0 };
        uint64_t nr = ARCXE_NR(DRM_IOCTL_ARCXE_INFO);
        size_t n = sizeof(info);

        nerr = 1;
        CHECK(IOConnectCallMethod(k->c, ARCXE_SEL_BY_NUMBER, &nr, 1, &info, sizeof(info), &err, &nerr, &info, &n) ==
              KERN_SUCCESS && nerr == 1 && !err && info.uapi_version == ARCXE_UAPI_VERSION,
              "a call by number: errno %llu, interface %u", (unsigned long long)err, info.uapi_version);
        nr = 0x7f;
        nerr = 1;
        out = sizeof(junk);
        CHECK(IOConnectCallMethod(k->c, ARCXE_SEL_BY_NUMBER, &nr, 1, junk, sizeof(junk), &err, &nerr, junk, &out) ==
              KERN_SUCCESS && err == ENOTTY, "an unknown call number, by number: errno %llu", (unsigned long long)err);
        nr = 0x100 | ARCXE_NR(DRM_IOCTL_ARCXE_INFO);
        nerr = 1;
        n = sizeof(info);
        const kern_return_t wide = IOConnectCallMethod(k->c, ARCXE_SEL_BY_NUMBER, &nr, 1, &info, sizeof(info), &err,
                                                       &nerr, &info, &n);
        nerr = 1;
        n = sizeof(info);
        const kern_return_t none = IOConnectCallMethod(k->c, ARCXE_SEL_BY_NUMBER, NULL, 0, &info, sizeof(info), &err,
                                                       &nerr, &info, &n);
        CHECK(wide == kIOReturnBadArgument && none == kIOReturnBadArgument,
              "by number, a number wider than a byte or none at all: refused (%#x, %#x)", wide, none);
    }
    /* a list at an address this process does not have */
    {
        struct drm_xe_exec bad = { .exec_queue_id = k->q, .address = BATCH_ADDR, .num_batch_buffer = 1,
                                   .num_syncs = 1, .syncs = 0x10 };

        CHECK(XE_IOCTL(k->c, DRM_IOCTL_XE_EXEC, bad) && errno == EFAULT, "a list at a bad address: errno %d", errno);
    }
}

/* --- --anv: the calls Mesa's ANV makes (tools/arcxe-anv.h) ------------------------------------------------------ */

static int anv_call(void *ctx, unsigned long request, void *arg, size_t size)
{
    return xe_ioctl_(*(io_connect_t *)ctx, request, arg, size) ? errno : 0;
}

static uint64_t anv_now(void *ctx)
{
    (void)ctx;
    return now_ns();
}

static void anv_say(void *ctx, const char *what)
{
    (void)ctx;
    printf("anv: %s\n", what);
}

struct anv_waiter {
    io_connect_t c;
    uint32_t handle;
    uint64_t point;
};

/* A thread that waits for a timeline point for ever: the process exits under it. */
static void *anv_wait_thread(void *arg)
{
    struct anv_waiter *w = arg;
    struct drm_syncobj_timeline_wait tw = { .handles = UP(&w->handle), .points = UP(&w->point), .count_handles = 1,
                                            .timeout_nsec = INT64_MAX };

    xe_ioctl_(w->c, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &tw, sizeof(tw));
    return NULL;
}

static int anv_main(unsigned int frames, unsigned int loops, int stop_at, int shared, int verbose)
{
    unsigned int n, failed = 0;

    for (n = 0; n < loops; n++) {
        io_connect_t c = open_driver();
        struct anv_dev d;

        if (!c)
            return 1;
        memset(&d, 0, sizeof(d));
        d.ctx = &c;
        d.call = anv_call;
        d.now = anv_now;
        d.step = loops == 1 ? anv_say : NULL;
        d.verbose = verbose;
        d.frames = frames;
        d.shared = shared;
        d.stop_at = n + 1 == loops ? stop_at : ANV_STOP_NONE;
        anv_run(&d);
        failed += d.failed;
        printf("anv: %s; %u checks, %u failed; %u calls, %u jobs; submit to fence signalled: best %llu us, mean %llu us "
               "over %u submits\n", d.stop_at == ANV_STOP_NONE ? "the whole sequence" : "the sequence, up to where it "
               "stops", d.checks, d.failed, d.calls, d.jobs, (unsigned long long)(d.exec_ns_best / 1000),
               (unsigned long long)(d.exec_ns_total / (d.frames ? d.frames : 1) / 1000), d.frames);
        if (d.stop_at == ANV_STOP_NONE) {
            IOServiceClose(c);
            continue;
        }
        if (d.stop_at == ANV_STOP_WAITING) {
            static struct anv_waiter w;
            pthread_t t;

            w.c = c;
            w.handle = d.stuck_handle;
            w.point = d.stuck_point;
            if (pthread_create(&t, NULL, anv_wait_thread, &w))
                printf("anv: could not start the waiting thread\n");
            usleep(300000);
            printf("anv: exiting with a thread waiting for timeline point %llu of sync object %u, a job on the "
                   "engine, this process's memory pinned and everything open\n", (unsigned long long)w.point,
                   w.handle);
        } else {
            printf("anv: exiting with this process's memory pinned, sparse binds, five queues and every buffer "
                   "open\n");
        }
        _exit(failed ? 1 : 0);
    }
    return failed ? 1 : 0;
}

int main(int argc, char **argv)
{
    struct client a = { 0 }, b = { 0 };
    int anv = 0, anv_stop = ANV_STOP_NONE, anv_frames = 200, anv_loops = 1, anv_shared = 0;
    int jobs = 200, hang = 0, hang_noarb = 0, hang_alone = 0, fault = 0, leak = 0, die_waiting = 0, i;
    const char *srm = NULL, *lri = NULL;
    int srm_copy = 0, gap_us = 0;
    unsigned spread[6] = { 0 };
    uint32_t seed, v_hidden, v_direct, v_secret_a, v_secret_b, *cs;
    int64_t ns, best = INT64_MAX, total = 0;
    uint64_t hsize = 0;

    setvbuf(stdout, NULL, _IONBF, 0);
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--jobs") && i + 1 < argc)
            jobs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--gap") && i + 1 < argc)
            gap_us = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--hang"))
            hang = 1;
        else if (!strcmp(argv[i], "--hang-noarb"))
            hang_noarb = 1;
        else if (!strcmp(argv[i], "--hang-alone"))
            hang = hang_alone = 1;
        else if (!strcmp(argv[i], "--fault"))
            fault = 1;
        else if ((!strcmp(argv[i], "--srm") || !strcmp(argv[i], "--srm-copy")) && i + 1 < argc) {
            srm_copy = !strcmp(argv[i], "--srm-copy");
            srm = argv[++i];
        } else if (!strcmp(argv[i], "--lri") && i + 1 < argc)
            lri = argv[++i];
        else if (!strcmp(argv[i], "--leak"))
            leak = 1;
        else if (!strcmp(argv[i], "--die-waiting"))
            leak = die_waiting = 1;
        else if (!strcmp(argv[i], "--anv"))
            anv = 1;
        else if (!strcmp(argv[i], "--anv-frames") && i + 1 < argc)
            anv_frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--anv-loop") && i + 1 < argc)
            anv_loops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--anv-shared"))
            anv = anv_shared = 1;
        else if (!strcmp(argv[i], "--anv-hold")) {
            anv = 1;
            anv_stop = ANV_STOP_HOLDING;
        } else if (!strcmp(argv[i], "--anv-die-waiting")) {
            anv = 1;
            anv_stop = ANV_STOP_WAITING;
        } else if (!strcmp(argv[i], "-v"))
            g_verbose = 1;
        else {
            fprintf(stderr, "usage: arcxe-client [--jobs n] [--hang] [--hang-noarb] [--hang-alone] [--fault] [--leak] "
                    "[--die-waiting] [--gap us] [--srm r,r,..] [--srm-copy r,r,..] [--lri r=v,..] [--anv] "
                    "[--anv-frames n] [--anv-loop n] [--anv-shared] [--anv-hold] [--anv-die-waiting] [-v]\n");
            return 2;
        }
    }
    if (anv)
        return anv_main((unsigned int)(anv_frames > 0 ? anv_frames : 1), (unsigned int)(anv_loops > 0 ? anv_loops : 1),
                        anv_stop, anv_shared, g_verbose);
    seed = (uint32_t)now_ns() | 1;
    v_hidden = 0x10000000u | (seed & 0x00ffffff);
    v_direct = 0x20000000u | (seed & 0x00ffffff);
    v_secret_a = 0x30000000u | (seed & 0x00ffffff);
    v_secret_b = 0x40000000u | (seed & 0x00ffffff);

    printf("arcxe-client: opening the driver\n");
    a.c = open_driver();
    if (!a.c)
        return 1;
    queries(a.c);

    printf("client A: address space, buffers, mappings, a context\n");
    if (client_setup(&a, 1))
        goto out;
    if (srm) {
        /* what a batch may read: each register stored over a marker; a store the card refuses leaves its mark */
        uint32_t regs[64], n = 0, k, q = a.q;
        const char *p;
        char *end;
        int64_t ns;

        cs = a.bb;
        for (p = lri; p && *p; p = *end ? end + 1 : end) {
            const uint32_t reg = (uint32_t)strtoul(p, &end, 16);
            uint32_t value = 0;

            if (*end == '=')
                value = (uint32_t)strtoul(end + 1, &end, 16);
            *cs++ = MI_LOAD_REGISTER_IMM;
            *cs++ = reg;
            *cs++ = value;
            printf("  the batch loads register %#x with %#x\n", reg, value);
        }
        for (p = srm; *p && n < 64; p = *end ? end + 1 : end) {
            regs[n] = (uint32_t)strtoul(p, &end, 16);
            a.d[n] = 0x5a5a0000u | n;
            cs = emit_srm(cs, regs[n], DATA_ADDR + 4 * n);
            n++;
        }
        *cs++ = MI_BATCH_BUFFER_END;
        if (srm_copy)
            q = queue_create(a.c, a.vm, DRM_XE_ENGINE_CLASS_COPY);
        a.q = q;
        ns = q ? run(&a, 0, "the batch that stores registers") : -1;
        printf("--srm%s: %u register(s) from a context on the %s engine (%lld us)\n", srm_copy ? "-copy" : "", n,
               srm_copy ? "copy" : "render", (long long)(ns / 1000));
        for (k = 0; k < n; k++)
            printf("  register %#x: %s%#x\n", regs[k], a.d[k] == (0x5a5a0000u | k) ? "not stored, the marker is still there: " :
                   "", a.d[k]);
        goto out;
    }
    /* the buffer made without "must be reachable": on a small BAR it lies where it cannot be mapped */
    {
        void *p = gem_map(a.c, a.hidden, &hsize);
        const int e = errno;

        if (p)
            printf("  note: the 1 MiB buffer could be mapped (BAR 2 reaches it): its contents are checked by the GPU "
                   "all the same\n");
        else
            CHECK(e == ENXIO, "the buffer beyond BAR 2 cannot be mapped into the process (errno %d)", e);
    }

    two_views(a.c, 0);
    two_views(a.c, 1);

    printf("client A: first job\n");
    cs = a.bb;
    cs = emit_sdi(cs, HIDDEN_ADDR + 0x40, v_hidden);
    cs = emit_copy(cs, DATA_ADDR + 0, HIDDEN_ADDR + 0x40);
    cs = emit_sdi(cs, DATA_ADDR + 4, v_direct);
    *cs++ = MI_LOAD_REGISTER_IMM;
    *cs++ = RCS_GPR0;
    *cs++ = v_secret_a;
    cs = emit_srm(cs, RCS_GPR0, DATA_ADDR + 8);
    *cs++ = MI_BATCH_BUFFER_END;
    ns = run(&a, 0, "first job");
    CHECK(ns >= 0 && a.d[0] == v_hidden && a.d[1] == v_direct,
          "the batch stored %#x beyond the CPU's reach and copied it out (found %#x), and stored %#x (found %#x); "
          "%lld us from exec to done", v_hidden, a.d[0], v_direct, a.d[1], (long long)(ns / 1000));
    CHECK(a.d[2] == v_secret_a, "the batch loaded CS_GPR0 with %#x and read it back (found %#x)", v_secret_a, a.d[2]);

    printf("client A: %d jobs, one after the other\n", jobs);
    for (i = 0; i < jobs; i++) {
        const uint32_t ofs = 0x1000 + (uint32_t)(i % 32) * 64;

        cs = emit_sdi(a.bb + ofs / 4, DATA_ADDR + 64 + (uint64_t)(i % 256) * 4, 0x50000000u | (uint32_t)i);
        *cs++ = MI_BATCH_BUFFER_END;
        ns = run(&a, ofs, "a job of the series");
        if (ns < 0 || a.d[16 + i % 256] != (0x50000000u | (uint32_t)i))
            break;
        total += ns;
        if (ns < best)
            best = ns;
        spread[ns < 100000 ? 0 : ns < 200000 ? 1 : ns < 400000 ? 2 : ns < 800000 ? 3 : ns < 1600000 ? 4 : 5]++;
        if (gap_us > 0) {
            const uint64_t until = now_ns() + (uint64_t)gap_us * 1000;

            while (now_ns() < until)
                ;
        }
    }
    CHECK(i == jobs, "%d of %d jobs ran and stored their value; exec to done: best %lld us, mean %lld us", i, jobs,
          (long long)(best / 1000), (long long)(i ? total / i / 1000 : 0));
    printf("  with %d us between jobs: %u took under 100 us, %u 100 to 200, %u 200 to 400, %u 400 to 800, %u 800 to "
           "1600, %u longer\n", gap_us, spread[0], spread[1], spread[2], spread[3], spread[4], spread[5]);

    printf("client A: a job on the copy engine\n");
    {
        struct drm_xe_exec_queue_destroy qd;
        const uint32_t rq = a.q;

        a.q = queue_create(a.c, a.vm, DRM_XE_ENGINE_CLASS_COPY);
        cs = emit_sdi(a.bb + 0x800, DATA_ADDR + 12, 0x60000000u | (seed & 0xffff));
        *cs++ = MI_BATCH_BUFFER_END;
        ns = a.q ? run(&a, 0x2000, "the copy engine's job") : -1;
        CHECK(ns >= 0 && a.d[3] == (0x60000000u | (seed & 0xffff)), "a context on the copy engine ran a batch (%lld us)",
              (long long)(ns / 1000));
        qd = (struct drm_xe_exec_queue_destroy){ .exec_queue_id = a.q };
        CHECK(!a.q || !XE_IOCTL(a.c, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, qd), "and was destroyed");
        a.q = rq;
    }

    printf("client B: a second connection\n");
    b.c = open_driver();
    if (!b.c || client_setup(&b, 0))
        goto out;
    b.d[0] = b.d[1] = 0xffffffff;
    cs = b.bb;
    cs = emit_copy(cs, DATA_ADDR + 0, HIDDEN_ADDR + 0x40);      /* where A's value is, in A's address space */
    cs = emit_sdi(cs, HIDDEN_ADDR + 0x40, 0x0bad0bad);
    cs = emit_srm(cs, RCS_GPR0, DATA_ADDR + 4);                 /* the register A's context loaded */
    *cs++ = MI_LOAD_REGISTER_IMM;
    *cs++ = RCS_GPR0;
    *cs++ = v_secret_b;
    cs = emit_srm(cs, RCS_GPR0, DATA_ADDR + 8);
    *cs++ = MI_BATCH_BUFFER_END;
    ns = run(&b, 0, "client B's job");
    CHECK(ns >= 0 && b.d[0] == 0, "B read the address of A's buffer: %#x (must be 0, not %#x)", b.d[0], v_hidden);
    CHECK(b.d[1] != v_secret_a, "B's new context read CS_GPR0: %#x (must not be A's %#x)", b.d[1], v_secret_a);
    CHECK(b.d[2] == v_secret_b, "B loaded CS_GPR0 itself: %#x", b.d[2]);
    /* A again */
    a.d[4] = a.d[5] = 0xffffffff;
    cs = a.bb + 0xc00;
    cs = emit_copy(cs, DATA_ADDR + 16, HIDDEN_ADDR + 0x40);
    cs = emit_srm(cs, RCS_GPR0, DATA_ADDR + 20);
    *cs++ = MI_BATCH_BUFFER_END;
    ns = run(&a, 0x3000, "client A's job after B's");
    CHECK(ns >= 0 && a.d[4] == v_hidden, "A's buffer still holds %#x after B wrote to its address (found %#x)",
          v_hidden, a.d[4]);
    CHECK(a.d[5] == v_secret_a, "A's context came back with CS_GPR0 = %#x (found %#x)", v_secret_a, a.d[5]);

    printf("a job that waits for this process, while the other client's job runs\n");
    a.s[0] = 0;
    a.d[6] = 0;
    cs = a.bb + 0x1000;
    *cs++ = MI_SEMAPHORE_WAIT;
    *cs++ = 1;
    *cs++ = (uint32_t)SYNC_ADDR;
    *cs++ = (uint32_t)(SYNC_ADDR >> 32);
    cs = emit_sdi(cs, DATA_ADDR + 24, 0x70000000u | (seed & 0xffff));
    *cs++ = MI_BATCH_BUFFER_END;
    CHECK(!exec(a.c, a.q, BATCH_ADDR + 0x4000, a.out2), "A's waiting job was taken");
    usleep(20000);
    CHECK(wait_sync(a.c, a.out2, 0) && errno == ETIME && a.d[6] == 0, "after 20 ms it has not finished (errno %d)", errno);
    cs = emit_sdi(b.bb + 0x400, DATA_ADDR + 12, 0x80000000u | (seed & 0xffff));
    *cs++ = MI_BATCH_BUFFER_END;
    ns = run(&b, 0x1000, "client B's job while A's waits");
    CHECK(ns >= 0 && b.d[3] == (0x80000000u | (seed & 0xffff)), "B's job ran meanwhile (%lld us)", (long long)(ns / 1000));
    a.s[0] = 1;
    CHECK(!wait_sync(a.c, a.out2, 3000) && a.d[6] == (0x70000000u | (seed & 0xffff)),
          "once this process wrote the word it waited for, A's job finished (found %#x)", a.d[6]);

    printf("calls that must be refused\n");
    refusals(&a);

    if (g_has_ccs) {
        const uint32_t cq = queue_create(a.c, a.vm, DRM_XE_ENGINE_CLASS_COMPUTE);
        const uint32_t want = 0xc05e0000u | (seed & 0xffff);

        printf("compute engine (CCS0): a batch that writes to memory\n");
        a.d[8] = 0;
        cs = emit_sdi(a.bb + 0x1800, DATA_ADDR + 32, want);
        *cs++ = MI_BATCH_BUFFER_END;
        CHECK(cq != 0, "CCS0 compute queue created (id %u)", cq);
        if (cq) {
            struct drm_xe_exec_queue_destroy qd = { .exec_queue_id = cq };

            CHECK(!exec(a.c, cq, BATCH_ADDR + 0x6000, a.out2) && !wait_sync(a.c, a.out2, 3000) && a.d[8] == want,
                  "CCS0 batch wrote %#x (expected %#x)", a.d[8], want);
            XE_IOCTL(a.c, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, qd);
        }
    }

    if (fault) {
        const uint32_t vm = vm_create(b.c, 0), q = queue_create(b.c, vm, DRM_XE_ENGINE_CLASS_RENDER);
        const uint64_t t0 = now_ns();

        printf("--fault: a batch at an address where nothing is\n");
        CHECK(vm && q && !exec(b.c, q, HOLE_ADDR, b.out2) && !wait_sync(b.c, b.out2, 10000), "the job was taken and ended");
        CHECK(queue_banned(b.c, q) == 1, "its context was taken away after %llu ms%s",
              (unsigned long long)((now_ns() - t0) / 1000000), g_level >= 8 ?
              " (from level 8 on this card's address spaces all have scratch: the batch ran through zeroes until "
              "its time was up)" : "");
        ns = run(&b, 0x1000, "client B's other context after the fault");
        CHECK(ns >= 0, "B's other context still runs jobs");
    }
    if (hang || hang_noarb) {
        const uint32_t q = queue_create(b.c, b.vm, DRM_XE_ENGINE_CLASS_RENDER);
        const uint64_t t0 = now_ns();

        printf("--hang%s: a batch that never ends\n", hang_noarb ? "-noarb" : "");
        cs = b.bb + 0x800;
        if (hang_noarb)
            *cs++ = MI_ARB_ON_OFF;          /* arbitration off: the context cannot be preempted */
        else
            *cs++ = MI_NOOP;
        *cs++ = MI_BATCH_BUFFER_START;
        *cs++ = (uint32_t)(BATCH_ADDR + 0x2004);
        *cs++ = (uint32_t)((BATCH_ADDR + 0x2004) >> 32);
        CHECK(q && !exec(b.c, q, BATCH_ADDR + 0x2000, b.out2), "the job was taken");
        /* the other client is not held up */
        cs = emit_sdi(a.bb + 0x1400, DATA_ADDR + 28, 0x90000000u | (seed & 0xffff));
        *cs++ = MI_BATCH_BUFFER_END;
        if (!hang_alone) {
            ns = run(&a, 0x5000, "client A's job while B's hangs");
            CHECK(ns >= 0 && a.d[7] == (0x90000000u | (seed & 0xffff)), "A's job ran while B's hung (%lld ms)",
                  (long long)(ns / 1000000));
        }
        CHECK(!wait_sync(b.c, b.out2, 20000), "the wait for the hung job ended after %llu ms",
              (unsigned long long)((now_ns() - t0) / 1000000));
        CHECK(queue_banned(b.c, q) == 1, "its context was taken away");
        CHECK(exec(b.c, q, BATCH_ADDR + 0x1000, b.out2) && errno == ECANCELED, "and takes no more jobs (errno %d)", errno);
        ns = run(&b, 0x1000, "client B's first context after the hang");
        CHECK(ns >= 0, "B's first context still runs jobs");
        ns = run(&a, 0x5000, "client A's job after the hang");
        CHECK(ns >= 0, "and so does A's");
    }

    if (die_waiting) {
        a.s[0] = 0;
        CHECK(!exec(a.c, a.q, BATCH_ADDR + 0x4000, a.out2) && wait_sync(a.c, a.out2, 0) && errno == ETIME,
              "--die-waiting: a job is on the engine, waiting for this process");
    }

out:
    printf("%d checks, %d failed\n", g_checks, g_failed);
    if (leak) {
        printf("%s: exiting with everything open\n", die_waiting ? "--die-waiting" : "--leak");
        _exit(g_failed ? 1 : 0);
    }
    /* B is closed with everything it holds; A gives some things back by hand first */
    if (b.c)
        IOServiceClose(b.c);
    if (a.c) {
        struct drm_xe_exec_queue_destroy qd = { .exec_queue_id = a.q };
        struct drm_gem_close gc = { .handle = a.data };

        if (a.q)
            XE_IOCTL(a.c, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, qd);
        if (a.data)
            XE_IOCTL(a.c, DRM_IOCTL_GEM_CLOSE, gc);
        IOServiceClose(a.c);
    }
    return g_failed ? 1 : 0;
}
