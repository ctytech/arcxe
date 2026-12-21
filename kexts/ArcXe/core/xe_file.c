// SPDX-License-Identifier: MIT
/*
 * Clients: a process that has the driver open, the handles it holds, and the calls it makes.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_device.c (xe_file_open, xe_file_close, the ioctl table xe_ioctls),
 * xe_bo.c (xe_gem_create_ioctl, xe_gem_mmap_offset_ioctl) and DRM's GEM_CLOSE. Copyright (c) 2021 Intel
 * Corporation.
 *
 * The calls take Linux's own structures (arcxe_uapi.h says how they travel). What is not ported answers
 * XE_EOPNOTSUPP where Linux would do the work, so that a port of Mesa sees what is missing: user fences and
 * DRM_IOCTL_XE_WAIT_USER_FENCE, the observation (OA) interface, and the pieces named in xe_vm.c, xe_exec.c and
 * xe_sync.c. Two calls of DRM's own are answered because libdrm makes them for Mesa: DRM_IOCTL_VERSION (the name
 * "xe" is how Mesa knows which calls to make) and DRM_IOCTL_GET_CAP (drm_ioctl.c: drm_version, drm_copy_field,
 * drm_getcap). Differences from Linux in what is ported:
 *   - A buffer stays where it was made. One made in video memory without DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM
 *     may lie where the CPU cannot reach it and then cannot be mapped into the process (XE_ENXIO); Linux moves it
 *     on the first access. With both placements named, video memory is tried first and system memory when it is
 *     full; a buffer that must be where the CPU reaches it goes to system memory earlier, when half of that part of
 *     a small-BAR card's video memory is taken (gem_create_ioctl).
 *   - System memory for buffers is wired, and all clients together may hold a fixed amount of it
 *     (client-sysmem-mb), which is what the memory-region query reports as that region's size.
 *   - A process cannot mmap() a connection: DRM_IOCTL_ARCXE_GEM_MMAP maps a buffer and returns the address. The
 *     view holds the buffer: its memory is not reused while any process can still see it.
 *
 * The core is not reentrant: the OS layer makes one call at a time, for all clients (one lock). A call that would
 * have to wait answers XE_EAGAIN instead; the OS layer lets go of the lock, waits (until an interrupt has been
 * handled once level 7 has armed them, else for a moment), and calls again.
 */
#include <string.h>

#include "xe_core.h"
#include "arcxe_uapi.h"

#define XE_FILE_MAX_MAPS        65536u
#define XE_HANDLE_FIRST_CAP     16u

/* --- handles ------------------------------------------------------------------------------------------------ */

int xe_handle_alloc(struct xe_device *xe, struct xe_handle_table *t, void *object, u32 *handle)
{
    u32 i;

    *handle = 0;
    if (t->used >= t->max)
        return -XE_ENOSPC;
    for (i = t->hint; i < t->cap && t->slot[i]; i++)
        ;
    if (i == t->cap) {
        u32 cap = t->cap ? t->cap * 2 : XE_HANDLE_FIRST_CAP;
        void **bigger;

        if (cap > t->max)
            cap = t->max;
        bigger = xe_os_alloc(xe->os, (size_t)cap * sizeof(*bigger));
        if (!bigger) {
            xe->heap_fail++;
            return -XE_ENOMEM;
        }
        if (t->cap) {
            memcpy(bigger, t->slot, (size_t)t->cap * sizeof(*bigger));
            xe_os_free(xe->os, t->slot, (size_t)t->cap * sizeof(*bigger));
        }
        t->slot = bigger;
        t->cap = cap;
    }
    t->slot[i] = object;
    t->used++;
    t->hint = i + 1;
    *handle = i + 1;
    return 0;
}

void *xe_handle_lookup(const struct xe_handle_table *t, u32 handle)
{
    return handle && handle <= t->cap ? t->slot[handle - 1] : NULL;
}

void *xe_handle_remove(struct xe_device *xe, struct xe_handle_table *t, u32 handle)
{
    void *object = xe_handle_lookup(t, handle);

    (void)xe;
    if (!object)
        return NULL;
    t->slot[handle - 1] = NULL;
    t->used--;
    if (handle - 1 < t->hint)
        t->hint = handle - 1;
    return object;
}

void xe_handle_table_fini(struct xe_device *xe, struct xe_handle_table *t)
{
    if (t->slot)
        xe_os_free(xe->os, t->slot, (size_t)t->cap * sizeof(*t->slot));
    t->slot = NULL;
    t->cap = t->used = t->hint = 0;
}

/* --- the device, as its clients see it ---------------------------------------------------------------------- */

/* What the GuC has sent since anybody last looked: contexts it reset, faults, requests it refused. */
void xe_device_poll(struct xe_device *xe)
{
    if (xe->wedged || !xe_guc_ct_enabled(xe))
        return;
    xe_guc_ct_receive(xe);
    if (xe->guc.ct.fast_req_failures != xe->ct_failures_seen) {
        xe->ct_failures_seen = xe->guc.ct.fast_req_failures;
        xe_device_declare_wedged(xe, "the GuC refused a request the driver made on a client's behalf");
    }
}

/*
 * The driver and the card no longer agree on what is on the card. The GT is reset, so that nothing on it refers to
 * any client's memory; from then on every job that had not finished is a failed one, and every call but the ones
 * that give things back fails with XE_ECANCELED until the device is brought up again.
 */
void xe_device_declare_wedged(struct xe_device *xe, const char *why)
{
    if (xe->wedged)
        return;
    xe->wedged = true;
    xe->serving = false;
    /* without clients this is the self-tests' business, and they have said what went wrong */
    if (xe->nfiles)
        xe_err(xe, "the device is wedged: %s. Clients' jobs fail from here on; the next bring-up starts it again",
               why);
    if (xe_guc_ct_enabled(xe) || xe->guc.submission_enabled) {
        if (!xe_gt_fw_get(xe)) {
            xe_os_checkpoint(xe->os, "wedged: GT reset");
            xe_gt_reset_hw(xe);
            xe_gt_fw_put(xe);
        }
    }
    /* what is left to do with the card (giving things back) is done by polling: nothing announces anything now */
    xe_irq_suspend(xe);
    /* (a job that had not finished is found failed by whoever next looks at it: xe_exec_queue_poll) */
}

/*
 * What the OS layer does between two tries of a call that answers XE_EAGAIN, for the clients inside the driver
 * (its own tests): sleep until an interrupt has been handled when interrupts announce everything, else pause.
 */
void xe_file_wait_again(struct xe_device *xe, u32 timeout_us)
{
    if (!xe_irq_armed(xe)) {
        xe_os_udelay(20);
        return;
    }
    timeout_us = xe_file_again_us(xe, timeout_us);
    if (timeout_us)
        xe_irq_client_waited(xe, !xe_os_irq_wait(xe->os, timeout_us));
}

/*
 * How long a thread may sleep, at most max_us, before it makes again the call that has just answered XE_EAGAIN:
 * until the moment the call named (xe_again_at), if it named one. 0: that moment has come, call again now.
 */
u32 xe_file_again_us(const struct xe_device *xe, u32 max_us)
{
    const u64 now = xe_os_time_us();

    if (!xe->again_at_us)
        return max_us;
    if (xe->again_at_us <= now)
        return 0;
    return xe->again_at_us - now < max_us ? (u32)(xe->again_at_us - now) : max_us;
}

/* --- open and close ----------------------------------------------------------------------------------------- */

/*
 * The buffer a process has mapped at a card's address in one of its address spaces, and how far into the buffer
 * that address is. For the display pipe (ArcXe 0.22.0): the Metal driver in a compositor knows where Mesa put an
 * image's memory in the address space, not which buffer of which connection that is. Only the process's own
 * connections are looked at, and a buffer of its own memory (a user pointer) is not answered. NULL: none.
 */
struct xe_bo *xe_file_bo_at(struct xe_device *xe, void *task, u64 addr, u64 *bo_offset)
{
    struct xe_file *xef;
    u32 h;

    if (!task)
        return NULL;
    for (xef = xe->files; xef; xef = xef->next) {
        if (xef->task != task)
            continue;
        for (h = 1; h <= xef->vms.cap; h++) {
            const struct xe_vm *vm = xe_handle_lookup(&xef->vms, h);
            const struct xe_vma *vma = vm ? xe_vm_find_vma(vm, addr) : NULL;

            if (!vma || !vma->bo || (vma->bo->flags & XE_BO_FLAG_USERPTR))
                continue;
            if (bo_offset)
                *bo_offset = vma->bo_offset + (addr - vma->start);
            return vma->bo;
        }
    }
    return NULL;
}

/*
 * A new client. task NULL is the driver itself (its own test, before the device serves processes); a process can
 * open only once level 6 has finished.
 */
int xe_file_open(struct xe_device *xe, void *task, bool admin, struct xe_file **out)
{
    struct xe_file *xef;

    *out = NULL;
    if (xe->wedged || (task && !xe->serving))
        return -XE_ENODEV;
    if (!xe->migrate || !xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER])
        return -XE_ENODEV;
    if (xe->nfiles >= XE_MAX_FILES) {
        xe->files_refused++;
        return -XE_EBUSY;
    }
    if (!xe_fence_stub(xe))
        return -XE_ENOMEM;
    xef = xe_os_alloc(xe->os, sizeof(*xef));
    if (!xef) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    xef->task = task;
    xef->admin = admin;
    xef->bos.max = XE_FILE_MAX_HANDLES;
    xef->syncobjs.max = XE_FILE_MAX_HANDLES;
    xef->vms.max = XE_FILE_MAX_VMS;
    xef->queues.max = XE_FILE_MAX_QUEUES;
    xef->next = xe->files;
    xe->files = xef;
    xe->nfiles++;
    *out = xef;
    return 0;
}

static void file_unmap(struct xe_device *xe, struct xe_file *xef, struct xe_user_map *m)
{
    xe_os_user_unmap(xe->os, xef->task, m->os_handle);
    m->bo->user_maps--;
    xe_bo_put(xe, m->bo);
    xe_os_free(xe->os, m, sizeof(*m));
    xef->nmaps--;
}

/*
 * The client is gone, or going. Everything it held goes, in the order that keeps the card from using memory that
 * is being given back: contexts first (the GuC lets go of each), then the views in the process, then the address
 * spaces with their mappings, then the buffers.
 */
void xe_file_close(struct xe_device *xe, struct xe_file *xef)
{
    struct xe_file **link;
    u32 h;

    if (!xef)
        return;
    xe_device_poll(xe);
    for (h = 1; h <= xef->queues.cap; h++)
        xe_exec_queue_user_destroy(xe, xe_handle_remove(xe, &xef->queues, h));
    while (xef->maps) {
        struct xe_user_map *m = xef->maps;

        xef->maps = m->next;
        file_unmap(xe, xef, m);
    }
    for (h = 1; h <= xef->vms.cap; h++) {
        struct xe_vm *vm = xe_handle_remove(xe, &xef->vms, h);

        if (vm && xe_vm_destroy(xe, vm))
            xe_err(xe, "a closing client's address space could not be freed");
    }
    for (h = 1; h <= xef->bos.cap; h++)
        xe_bo_put(xe, xe_handle_remove(xe, &xef->bos, h));
    for (h = 1; h <= xef->syncobjs.cap; h++)
        xe_syncobj_free(xe, xe_handle_remove(xe, &xef->syncobjs, h));
    xe_handle_table_fini(xe, &xef->queues);
    xe_handle_table_fini(xe, &xef->vms);
    xe_handle_table_fini(xe, &xef->bos);
    xe_handle_table_fini(xe, &xef->syncobjs);

    for (link = &xe->files; *link && *link != xef; link = &(*link)->next)
        ;
    if (*link) {
        *link = xef->next;
        xe->nfiles--;
    }
    xe_os_free(xe->os, xef, sizeof(*xef));
}

/* --- buffers ------------------------------------------------------------------------------------------------ */

#define XE_MEM_REGION_SYSMEM    BIT(0)      /* the instances the memory-region query reports: bits of `placement` */
#define XE_MEM_REGION_VRAM0     BIT(1)

static int gem_create_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_xe_gem_create *args = arg;
    const bool wc = args->cpu_caching == DRM_XE_GEM_CPU_CACHING_WC;
    struct xe_vm *vm = NULL;
    struct xe_bo *bo = NULL;
    u32 handle;
    int ret = -XE_ENOSPC;

    if (args->extensions || args->pad[0] || args->pad[1] || args->pad[2] || args->reserved[0] || args->reserved[1])
        return -XE_EINVAL;
    /* at least one valid memory placement must be specified */
    if ((args->placement & ~(XE_MEM_REGION_SYSMEM | XE_MEM_REGION_VRAM0)) || !args->placement)
        return -XE_EINVAL;
    if (args->flags & ~(u32)(DRM_XE_GEM_CREATE_FLAG_DEFER_BACKING | DRM_XE_GEM_CREATE_FLAG_SCANOUT |
                             DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM))
        return -XE_EINVAL;
    if (args->handle || !args->size || !IS_ALIGNED(args->size, (u64)XE_PAGE_SIZE))
        return -XE_EINVAL;
    if ((args->flags & DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM) && !(args->placement & XE_MEM_REGION_VRAM0))
        return -XE_EINVAL;
    if (!args->cpu_caching || args->cpu_caching > DRM_XE_GEM_CPU_CACHING_WC)
        return -XE_EINVAL;
    if ((args->placement & XE_MEM_REGION_VRAM0) && !wc)
        return -XE_EINVAL;
    if ((args->flags & DRM_XE_GEM_CREATE_FLAG_SCANOUT) && !wc)
        return -XE_EINVAL;
    if (args->vm_id) {
        vm = xe_handle_lookup(&xef->vms, args->vm_id);
        if (!vm)
            return -XE_ENOENT;
    }

    /*
     * On a card with a small BAR the video memory the CPU reaches is little (192 MiB of an A750's 8 GiB behind a
     * 256 MiB BAR 2), and every client's page tables come from it and from nowhere else. A buffer a client wants
     * to map, and names both placements for, was put there while there was room: some twenty programs' mapped
     * buffers filled it, and the next program's first bind had no page table (XE_ENOSPC; Mesa: "vm_bind failed
     * with errno 28", no device). So half of that part is kept for the page tables and for buffers that can lie
     * nowhere else, and such a buffer goes to system memory once only that half is left (0.21.0).
     */
    if ((args->placement & XE_MEM_REGION_VRAM0) && (args->placement & XE_MEM_REGION_SYSMEM) &&
        (args->flags & DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM) &&
        xe->vram_mgr.visible_avail < xe_ttm_vram_mgr_visible_reserve(xe) + ALIGN(args->size, (u64)SZ_64K))
        xe->vram_mgr.visible_spared++;
    else if (args->placement & XE_MEM_REGION_VRAM0)
        ret = xe_bo_create(xe, args->size, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER | XE_BO_FLAG_CPU_WC |
                           ((args->flags & DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM) ?
                            XE_BO_FLAG_NEEDS_CPU_ACCESS : 0), &bo);
    /* video memory is full (or the buffer is to be in system memory anyway) */
    if (ret == -XE_ENOSPC && (args->placement & XE_MEM_REGION_SYSMEM))
        ret = xe_bo_create(xe, args->size, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_USER | (wc ? XE_BO_FLAG_CPU_WC : 0), &bo);
    if (ret)
        return ret;
    bo->private_vm = vm;

    ret = xe_handle_alloc(xe, &xef->bos, bo, &handle);
    if (ret) {
        xe_bo_put(xe, bo);
        return ret;
    }
    args->handle = handle;
    return 0;
}

static int gem_close_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    const struct drm_gem_close *args = arg;
    struct xe_bo *bo;

    if (args->pad)
        return -XE_EINVAL;
    bo = xe_handle_remove(xe, &xef->bos, args->handle);
    if (!bo)
        return -XE_EINVAL;
    /* its mappings, and the views processes have of it, keep the memory until they go too */
    xe_bo_put(xe, bo);
    return 0;
}

static int gem_mmap_offset_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_xe_gem_mmap_offset *args = arg;

    (void)xe;
    if (args->extensions || args->reserved[0] || args->reserved[1] || args->flags)
        return -XE_EINVAL;
    if (!xe_handle_lookup(&xef->bos, args->handle))
        return -XE_ENOENT;
    args->offset = ARCXE_MMAP_OFFSET(args->handle);
    return 0;
}

static int arcxe_gem_mmap_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_arcxe_gem_mmap *args = arg;
    struct xe_user_map *m;
    struct xe_bo *bo;
    u32 handle = args->handle;
    int ret;

    if (args->flags || args->reserved[0] || args->reserved[1])
        return -XE_EINVAL;
    if (!handle) {
        if (!(args->offset & ARCXE_MMAP_OFFSET_TAG) || (args->offset & ~ARCXE_MMAP_OFFSET(0xfffffffull)))
            return -XE_EINVAL;
        handle = (u32)((args->offset & ~ARCXE_MMAP_OFFSET_TAG) >> 12);
    } else if (args->offset) {
        return -XE_EINVAL;
    }
    bo = xe_handle_lookup(&xef->bos, handle);
    if (!bo)
        return -XE_ENOENT;
    /* the driver's own client has no address space to map into */
    if (!xef->task)
        return -XE_EINVAL;
    /* where the CPU cannot reach, and nothing moves a buffer to where it can */
    if (!xe_bo_cpu_visible(xe, bo))
        return -XE_ENXIO;
    if (xef->nmaps >= XE_FILE_MAX_MAPS)
        return -XE_ENOSPC;

    m = xe_os_alloc(xe->os, sizeof(*m));
    if (!m) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    ret = xe_os_user_map(xe->os, xef->task, xe_bo_is_vram(bo) ? NULL : &bo->dma, bo->vram_offset, bo->size,
                         xe_bo_is_vram(bo) || (bo->flags & XE_BO_FLAG_CPU_WC), &m->addr, &m->os_handle);
    if (ret) {
        xe_os_free(xe->os, m, sizeof(*m));
        return ret;
    }
    m->bo = bo;
    m->size = bo->size;
    xe_bo_get(bo);
    bo->user_maps++;
    m->next = xef->maps;
    xef->maps = m;
    xef->nmaps++;
    args->addr = m->addr;
    args->size = m->size;
    return 0;
}

static int arcxe_gem_munmap_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    const struct drm_arcxe_gem_munmap *args = arg;
    struct xe_user_map **link, *m;

    if (args->reserved[0] || args->reserved[1])
        return -XE_EINVAL;
    for (link = &xef->maps; *link && (*link)->addr != args->addr; link = &(*link)->next)
        ;
    m = *link;
    if (!m)
        return -XE_ENOENT;
    *link = m->next;
    file_unmap(xe, xef, m);
    return 0;
}

static int arcxe_info_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_arcxe_info *args = arg;

    memset(args, 0, sizeof(*args));
    args->uapi_version = ARCXE_UAPI_VERSION;
    args->level = xe->level;
    args->time_ns = xe_os_time_us() * 1000ull;
    args->clients = xe->nfiles;
    args->flags = (xef->admin ? DRM_ARCXE_INFO_FLAG_ADMIN : 0) | (xe->wedged ? DRM_ARCXE_INFO_FLAG_WEDGED : 0) |
                  (xe_irq_armed(xe) ? DRM_ARCXE_INFO_FLAG_IRQ : 0);
    return 0;
}

/* --- DRM's own: who the driver is, and what it can do -------------------------------------------------------- */

/* The interface that is ported is that of Linux v6.12's xe driver, whose name and version these are (xe_drv.h). */
#define XE_DRIVER_NAME          "xe"
#define XE_DRIVER_DESC          "Intel Xe Graphics"
#define XE_DRIVER_DATE          "20201103"
#define XE_DRIVER_MAJOR         1
#define XE_DRIVER_MINOR         1
#define XE_DRIVER_PATCHLEVEL    0

/* drm_copy_field: as much of the text as the client's buffer takes, and always how long the text is. */
static int version_copy_field(struct xe_device *xe, struct xe_file *xef, u64 buf, __kernel_size_t *buf_len,
                              const char *value)
{
    const size_t full = strlen(value);
    const size_t len = full > *buf_len ? *buf_len : full;

    *buf_len = full;
    if (len && buf)
        return xe_os_copy_to_user(xe->os, xef->task, buf, value, len);
    return 0;
}

static int version_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_version *args = arg;
    int ret;

    args->version_major = XE_DRIVER_MAJOR;
    args->version_minor = XE_DRIVER_MINOR;
    args->version_patchlevel = XE_DRIVER_PATCHLEVEL;
    ret = version_copy_field(xe, xef, (u64)(uintptr_t)args->name, &args->name_len, XE_DRIVER_NAME);
    if (!ret)
        ret = version_copy_field(xe, xef, (u64)(uintptr_t)args->date, &args->date_len, XE_DRIVER_DATE);
    if (!ret)
        ret = version_copy_field(xe, xef, (u64)(uintptr_t)args->desc, &args->desc_len, XE_DRIVER_DESC);
    return ret;
}

/*
 * drm_getcap. Sync objects and their timelines exist. Buffers cannot be passed as file descriptors (PRIME): 0.
 * Everything else DRM can be asked about is mode setting, which this interface does not do.
 */
static int get_cap_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_get_cap *args = arg;

    (void)xe;
    (void)xef;
    args->value = 0;
    switch (args->capability) {
    case DRM_CAP_SYNCOBJ:
    case DRM_CAP_SYNCOBJ_TIMELINE:
        args->value = 1;
        return 0;
    case DRM_CAP_PRIME:
        return 0;
    default:
        return -XE_EOPNOTSUPP;
    }
}

static int query_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    return xe_query_ioctl(xe, xef, arg);
}

static int not_ported_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    (void)xe;
    (void)xef;
    (void)arg;
    return -XE_EOPNOTSUPP;
}

/* --- the calls ---------------------------------------------------------------------------------------------- */

struct xe_ioctl_desc {
    u32 nr;
    u32 size;
    int (*fn)(struct xe_device *xe, struct xe_file *xef, void *arg);
    bool when_wedged;       /* gives something back, or only reports: allowed on a wedged device */
};

#define XE_IOCTL(request_, type_, fn_, wedged_) { ARCXE_NR(request_), (u32)sizeof(type_), fn_, wedged_ }

static const struct xe_ioctl_desc xe_ioctls[] = {
    XE_IOCTL(DRM_IOCTL_XE_DEVICE_QUERY, struct drm_xe_device_query, query_ioctl, false),
    XE_IOCTL(DRM_IOCTL_XE_GEM_CREATE, struct drm_xe_gem_create, gem_create_ioctl, false),
    XE_IOCTL(DRM_IOCTL_XE_GEM_MMAP_OFFSET, struct drm_xe_gem_mmap_offset, gem_mmap_offset_ioctl, false),
    XE_IOCTL(DRM_IOCTL_XE_VM_CREATE, struct drm_xe_vm_create, xe_vm_create_ioctl, false),
    XE_IOCTL(DRM_IOCTL_XE_VM_DESTROY, struct drm_xe_vm_destroy, xe_vm_destroy_ioctl, true),
    XE_IOCTL(DRM_IOCTL_XE_VM_BIND, struct drm_xe_vm_bind, xe_vm_bind_ioctl, false),
    XE_IOCTL(DRM_IOCTL_XE_EXEC_QUEUE_CREATE, struct drm_xe_exec_queue_create, xe_exec_queue_create_ioctl, false),
    XE_IOCTL(DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, struct drm_xe_exec_queue_destroy, xe_exec_queue_destroy_ioctl, true),
    XE_IOCTL(DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, struct drm_xe_exec_queue_get_property,
             xe_exec_queue_get_property_ioctl, true),
    XE_IOCTL(DRM_IOCTL_XE_EXEC, struct drm_xe_exec, xe_exec_ioctl, false),
    XE_IOCTL(DRM_IOCTL_XE_WAIT_USER_FENCE, struct drm_xe_wait_user_fence, not_ported_ioctl, false),
    XE_IOCTL(DRM_IOCTL_XE_OBSERVATION, struct drm_xe_observation_param, not_ported_ioctl, false),
    XE_IOCTL(DRM_IOCTL_GEM_CLOSE, struct drm_gem_close, gem_close_ioctl, true),
    XE_IOCTL(DRM_IOCTL_SYNCOBJ_CREATE, struct drm_syncobj_create, xe_syncobj_create_ioctl, false),
    XE_IOCTL(DRM_IOCTL_SYNCOBJ_DESTROY, struct drm_syncobj_destroy, xe_syncobj_destroy_ioctl, true),
    XE_IOCTL(DRM_IOCTL_SYNCOBJ_WAIT, struct drm_syncobj_wait, xe_syncobj_wait_ioctl, true),
    XE_IOCTL(DRM_IOCTL_SYNCOBJ_RESET, struct drm_syncobj_array, xe_syncobj_reset_ioctl, true),
    XE_IOCTL(DRM_IOCTL_SYNCOBJ_SIGNAL, struct drm_syncobj_array, xe_syncobj_signal_ioctl, true),
    XE_IOCTL(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, struct drm_syncobj_timeline_wait, xe_syncobj_timeline_wait_ioctl, true),
    XE_IOCTL(DRM_IOCTL_SYNCOBJ_QUERY, struct drm_syncobj_timeline_array, xe_syncobj_query_ioctl, true),
    XE_IOCTL(DRM_IOCTL_SYNCOBJ_TRANSFER, struct drm_syncobj_transfer, xe_syncobj_transfer_ioctl, true),
    XE_IOCTL(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, struct drm_syncobj_timeline_array, xe_syncobj_timeline_signal_ioctl,
             true),
    XE_IOCTL(DRM_IOCTL_VERSION, struct drm_version, version_ioctl, true),
    XE_IOCTL(DRM_IOCTL_GET_CAP, struct drm_get_cap, get_cap_ioctl, true),
    XE_IOCTL(DRM_IOCTL_ARCXE_INFO, struct drm_arcxe_info, arcxe_info_ioctl, true),
    XE_IOCTL(DRM_IOCTL_ARCXE_GEM_MMAP, struct drm_arcxe_gem_mmap, arcxe_gem_mmap_ioctl, false),
    XE_IOCTL(DRM_IOCTL_ARCXE_GEM_MUNMAP, struct drm_arcxe_gem_munmap, arcxe_gem_munmap_ioctl, true),
};

/*
 * One call of a client: nr is the number of Linux's ioctl (ARCXE_NR), arg the call's structure, already in the
 * driver's memory, and size what the client says its size is. The structure is changed in place where the call
 * returns something. Returns 0 or a negative error; XE_EAGAIN means the caller should make the call again a
 * little later.
 */
int xe_file_ioctl(struct xe_device *xe, struct xe_file *xef, u32 nr, void *arg, u32 size)
{
    const struct xe_ioctl_desc *d = NULL;
    unsigned int i;
    int ret;

    for (i = 0; i < ARRAY_SIZE(xe_ioctls) && !d; i++)
        if (xe_ioctls[i].nr == nr)
            d = &xe_ioctls[i];
    xef->calls++;
    if (!d) {
        ret = -XE_ENOTTY;
    } else if (size != d->size || !arg) {
        ret = -XE_EINVAL;
    } else {
        xe->again_at_us = 0;
        xe_device_poll(xe);
        if (xe->wedged && !d->when_wedged)
            ret = -XE_ECANCELED;
        else
            ret = d->fn(xe, xef, arg);
    }
    if (ret && ret != -XE_EAGAIN)
        xef->refused++;
    return ret;
}

/* The size of the structure call nr takes, 0 for a call that does not exist: what the OS layer checks first. */
u32 xe_file_ioctl_size(u32 nr)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(xe_ioctls); i++)
        if (xe_ioctls[i].nr == nr)
            return xe_ioctls[i].size;
    return 0;
}

bool xe_file_is_sync_wait(u32 nr)
{
    return nr == ARCXE_NR(DRM_IOCTL_SYNCOBJ_WAIT) || nr == ARCXE_NR(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT);
}
