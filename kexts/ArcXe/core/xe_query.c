// SPDX-License-Identifier: MIT
/*
 * What a client can ask about the device.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_query.c: xe_query_ioctl, query_engines, query_mem_regions,
 * query_config, query_gt_list, query_hwconfig, query_gt_topology, query_uc_fw_version, query_engine_cycles with
 * __read_timestamps. Copyright (c) 2022 Intel Corporation.
 *
 * Differences from Linux: only the engines the driver has set up are listed (the render and the copy engine);
 * the system-memory region is as large as the driver lets clients' buffers and pinned memory be in total, not
 * half the machine's memory; engine cycles are paired with the driver's one clock (ARCXE_CLOCK_ID), where Linux
 * offers five of its own; the OA units are not ported and answer XE_EINVAL, as an unknown query does.
 */
#include <string.h>

#include "xe_core.h"
#include "arcxe_uapi.h"
#include "regs/xe_engine_regs.h"

#define XE_DEFAULT_SYSMEM_MB    1024u

/* The size-then-data protocol every query follows. Returns 1 when the caller only asked for the size. */
static int query_size(struct drm_xe_device_query *query, size_t size)
{
    if (query->size == 0) {
        query->size = (u32)size;
        return 1;
    }
    return query->size != size ? -XE_EINVAL : 0;
}

static int query_out(struct xe_device *xe, struct xe_file *xef, const struct drm_xe_device_query *query,
                     void *data, size_t size, int ret)
{
    if (!ret)
        ret = xe_os_copy_to_user(xe->os, xef->task, query->data, data, size);
    xe_os_free(xe->os, data, size);
    return ret;
}

static void *query_buf(struct xe_device *xe, size_t size)
{
    void *p = xe_os_alloc(xe->os, size);

    if (!p)
        xe->heap_fail++;
    return p;
}

/* The DRM class of an engine clients are told of, or -1: the render and the copy engine, and once the media stages
 * have passed the video engines (xe_media.c). */
static int user_engine_class(const struct xe_device *xe, const struct xe_hw_engine *hwe)
{
    if (!hwe->name || !hwe->ring_enabled)
        return -1;
    switch (hwe->class) {
    case XE_ENGINE_CLASS_RENDER:        return DRM_XE_ENGINE_CLASS_RENDER;
    case XE_ENGINE_CLASS_COMPUTE:       return xe->gt.ccs_offered && hwe->logical_instance == 0 ?
                                               DRM_XE_ENGINE_CLASS_COMPUTE : -1;
    case XE_ENGINE_CLASS_COPY:          return DRM_XE_ENGINE_CLASS_COPY;
    case XE_ENGINE_CLASS_VIDEO_DECODE:  return xe->media.offered ? DRM_XE_ENGINE_CLASS_VIDEO_DECODE : -1;
    case XE_ENGINE_CLASS_VIDEO_ENHANCE: return xe->media.offered ? DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE : -1;
    default:                            return -1;
    }
}

static u32 user_engine_count(const struct xe_device *xe)
{
    unsigned int id;
    u32 n = 0;

    for (id = 0; id < XE_NUM_HW_ENGINES; id++)
        if (user_engine_class(xe, &xe->gt.hw_engines[id]) >= 0)
            n++;
    return n;
}

static int query_engines(struct xe_device *xe, struct xe_file *xef, struct drm_xe_device_query *query)
{
    const size_t size = sizeof(struct drm_xe_query_engines) + user_engine_count(xe) * sizeof(struct drm_xe_engine);
    struct drm_xe_query_engines *engines;
    unsigned int id;
    u32 i = 0;
    int ret = query_size(query, size);

    if (ret)
        return ret < 0 ? ret : 0;
    engines = query_buf(xe, size);
    if (!engines)
        return -XE_ENOMEM;
    for (id = 0; id < XE_NUM_HW_ENGINES; id++) {
        const struct xe_hw_engine *hwe = &xe->gt.hw_engines[id];
        const int class = user_engine_class(xe, hwe);

        if (class < 0)
            continue;
        engines->engines[i].instance.engine_class = (u16)class;
        engines->engines[i++].instance.engine_instance = hwe->logical_instance;
    }
    engines->num_engines = i;
    return query_out(xe, xef, query, engines, size, 0);
}

u64 xe_sysmem_limit(const struct xe_device *xe)
{
    return (u64)(xe->opt.client_sysmem_mb ? xe->opt.client_sysmem_mb : XE_DEFAULT_SYSMEM_MB) << 20;
}

static int query_mem_regions(struct xe_device *xe, struct xe_file *xef, struct drm_xe_device_query *query)
{
    const size_t size = sizeof(struct drm_xe_query_mem_regions) + 2 * sizeof(struct drm_xe_mem_region);
    const struct xe_vram_mgr *m = &xe->vram_mgr;
    struct drm_xe_query_mem_regions *r;
    int ret = query_size(query, size);

    if (ret)
        return ret < 0 ? ret : 0;
    r = query_buf(xe, size);
    if (!r)
        return -XE_ENOMEM;
    r->num_mem_regions = 2;
    /* the instance is the bit of the placement mask DRM_IOCTL_XE_GEM_CREATE takes */
    r->mem_regions[0].mem_class = DRM_XE_MEM_REGION_CLASS_SYSMEM;
    r->mem_regions[0].instance = 0;
    r->mem_regions[0].min_page_size = XE_PAGE_SIZE;
    r->mem_regions[0].total_size = xe_sysmem_limit(xe);
    r->mem_regions[1].mem_class = DRM_XE_MEM_REGION_CLASS_VRAM;
    r->mem_regions[1].instance = 1;
    r->mem_regions[1].min_page_size = SZ_64K;           /* XE_VRAM_FLAGS_NEED64K */
    r->mem_regions[1].total_size = m->size;
    r->mem_regions[1].cpu_visible_size = m->visible_size;
    /* how much is in use is only told to a privileged client (perfmon_capable) */
    if (xef->admin) {
        r->mem_regions[0].used = xe->sysmem_user_bytes;
        r->mem_regions[1].used = m->size - m->avail;
        r->mem_regions[1].cpu_visible_used = m->visible_size - m->visible_avail;
    }
    return query_out(xe, xef, query, r, size, 0);
}

static int query_config(struct xe_device *xe, struct xe_file *xef, struct drm_xe_device_query *query)
{
    const u32 num_params = DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY + 1;
    const size_t size = sizeof(struct drm_xe_query_config) + num_params * sizeof(u64);
    struct drm_xe_query_config *config;
    int ret = query_size(query, size);

    if (ret)
        return ret < 0 ? ret : 0;
    config = query_buf(xe, size);
    if (!config)
        return -XE_ENOMEM;
    config->num_params = num_params;
    config->info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID] = xe->devid | ((u32)xe->revid << 16);
    config->info[DRM_XE_QUERY_CONFIG_FLAGS] = DRM_XE_QUERY_CONFIG_FLAG_HAS_VRAM;
    /* (a queue may be made with the low-latency hint: Linux after v6.12 says so on every device) */
    if (!xe->opt.no_low_latency)
        config->info[DRM_XE_QUERY_CONFIG_FLAGS] |= DRM_XE_QUERY_CONFIG_FLAG_HAS_LOW_LATENCY;
    config->info[DRM_XE_QUERY_CONFIG_MIN_ALIGNMENT] = SZ_64K;
    config->info[DRM_XE_QUERY_CONFIG_VA_BITS] = 48;
    config->info[DRM_XE_QUERY_CONFIG_MAX_EXEC_QUEUE_PRIORITY] = xef->admin ? 2 : 1;     /* HIGH : NORMAL */
    return query_out(xe, xef, query, config, size, 0);
}

static int query_gt_list(struct xe_device *xe, struct xe_file *xef, struct drm_xe_device_query *query)
{
    const size_t size = sizeof(struct drm_xe_query_gt_list) + sizeof(struct drm_xe_gt);
    struct drm_xe_query_gt_list *gt_list;
    int ret = query_size(query, size);

    if (ret)
        return ret < 0 ? ret : 0;
    gt_list = query_buf(xe, size);
    if (!gt_list)
        return -XE_ENOMEM;
    gt_list->num_gt = 1;
    gt_list->gt_list[0].type = DRM_XE_QUERY_GT_TYPE_MAIN;
    gt_list->gt_list[0].reference_clock = xe->gt.reference_clock;
    gt_list->gt_list[0].near_mem_regions = BIT(1);      /* video memory */
    gt_list->gt_list[0].far_mem_regions = BIT(0);       /* system memory */
    /* a DG2 has no GMD_ID register: the IP version fields stay zero, as on Linux */
    return query_out(xe, xef, query, gt_list, size, 0);
}

static int query_hwconfig(struct xe_device *xe, struct xe_file *xef, struct drm_xe_device_query *query)
{
    const size_t size = xe->guc.hwconfig_size;
    int ret = query_size(query, size);

    if (ret)
        return ret < 0 ? ret : 0;
    if (!size || !xe->guc.hwconfig.cpu)
        return -XE_ENODEV;
    return xe_os_copy_to_user(xe->os, xef->task, query->data, xe->guc.hwconfig.cpu, size);
}

/* Linux's masks are bitmaps of unsigned longs: 96 bits of DSS (two longs), 64 of L3 banks, 32 of EUs (one). */
#define TOPO_DSS_BYTES  16u
#define TOPO_L3_BYTES   8u
#define TOPO_EU_BYTES   8u

static u8 *topo_put(u8 *p, u16 type, const void *mask, u32 have, u32 bytes)
{
    const struct drm_xe_query_topology_mask topo = { .gt_id = 0, .type = type, .num_bytes = bytes };

    memcpy(p, &topo, sizeof(topo));
    memcpy(p + sizeof(topo), mask, have);       /* the rest of the mask stays zero */
    return p + sizeof(topo) + bytes;
}

static int query_gt_topology(struct xe_device *xe, struct xe_file *xef, struct drm_xe_device_query *query)
{
    const size_t size = 4 * sizeof(struct drm_xe_query_topology_mask) + 2 * TOPO_DSS_BYTES + TOPO_L3_BYTES +
                        TOPO_EU_BYTES;
    u8 *buf, *p;
    int ret = query_size(query, size);

    if (ret)
        return ret < 0 ? ret : 0;
    buf = query_buf(xe, size);
    if (!buf)
        return -XE_ENOMEM;
    p = topo_put(buf, DRM_XE_TOPO_DSS_GEOMETRY, &xe->gt.g_dss_mask, sizeof(xe->gt.g_dss_mask), TOPO_DSS_BYTES);
    p = topo_put(p, DRM_XE_TOPO_DSS_COMPUTE, &xe->gt.c_dss_mask, sizeof(xe->gt.c_dss_mask), TOPO_DSS_BYTES);
    p = topo_put(p, DRM_XE_TOPO_L3_BANK, &xe->gt.l3_bank_mask, sizeof(xe->gt.l3_bank_mask), TOPO_L3_BYTES);
    /* a DG2's EUs are SIMD8 ones */
    p = topo_put(p, DRM_XE_TOPO_EU_PER_DSS, &xe->gt.eu_mask_per_dss, sizeof(xe->gt.eu_mask_per_dss), TOPO_EU_BYTES);
    return query_out(xe, xef, query, buf, size, p == buf + size ? 0 : -XE_EIO);
}

static int query_uc_fw_version(struct xe_device *xe, struct xe_file *xef, struct drm_xe_device_query *query)
{
    const size_t size = sizeof(struct drm_xe_query_uc_fw_version);
    struct drm_xe_query_uc_fw_version resp;
    int ret = query_size(query, size);

    if (ret)
        return ret < 0 ? ret : 0;
    ret = xe_os_copy_from_user(xe->os, xef->task, query->data, &resp, size);
    if (ret)
        return ret;
    if (resp.pad || resp.pad2 || resp.reserved)
        return -XE_EINVAL;
    switch (resp.uc_type) {
    case XE_QUERY_UC_TYPE_GUC_SUBMISSION:
        resp.branch_ver = 0;
        resp.major_ver = xe->guc.fw.compat.major;
        resp.minor_ver = xe->guc.fw.compat.minor;
        resp.patch_ver = xe->guc.fw.compat.patch;
        break;
    case XE_QUERY_UC_TYPE_HUC:
        /* what the card's GSC loaded and verified (xe_huc.c); Mesa takes "no such device" for "no HuC" */
        if (!xe->huc.running)
            return -XE_ENODEV;
        resp.branch_ver = 0;
        resp.major_ver = xe->huc.version.major;
        resp.minor_ver = xe->huc.version.minor;
        resp.patch_ver = xe->huc.version.patch;
        break;
    default:
        return -XE_EINVAL;
    }
    return xe_os_copy_to_user(xe->os, xef->task, query->data, &resp, size);
}

/*
 * DRM_XE_DEVICE_QUERY_ENGINE_CYCLES: an engine's timestamp counter and the CPU's time at the moment it was read,
 * for a client that wants to place the card's timestamps on its own clock. The counter is 36 bits in two
 * registers; the lower half is read between two looks at the clock (cpu_delta is how far apart they were), and
 * the read is made again if the upper half changed under it.
 */
static int query_engine_cycles(struct xe_device *xe, struct xe_file *xef, struct drm_xe_device_query *query)
{
    const size_t size = sizeof(struct drm_xe_query_engine_cycles);
    struct drm_xe_query_engine_cycles resp;
    struct xe_hw_engine *hwe;
    u32 upper, lower, old_upper, loop = 0;
    int ret = query_size(query, size);

    if (ret)
        return ret < 0 ? ret : 0;
    ret = xe_os_copy_from_user(xe->os, xef->task, query->data, &resp, size);
    if (ret)
        return ret;
    if (resp.clockid != ARCXE_CLOCK_ID)
        return -XE_EINVAL;
    hwe = xe_user_engine(xe, &resp.eci);
    if (!hwe)
        return -XE_EINVAL;
    if (xe_gt_fw_get(xe))
        return -XE_EIO;

    upper = xe_mmio_read32(xe, RING_TIMESTAMP_UDW(hwe->mmio_base));
    do {
        resp.cpu_timestamp = xe_os_time_ns();
        lower = xe_mmio_read32(xe, RING_TIMESTAMP(hwe->mmio_base));
        resp.cpu_delta = xe_os_time_ns() - resp.cpu_timestamp;
        old_upper = upper;
        upper = xe_mmio_read32(xe, RING_TIMESTAMP_UDW(hwe->mmio_base));
    } while (upper != old_upper && loop++ < 2);
    resp.engine_cycles = (u64)upper << 32 | lower;
    xe_gt_fw_put(xe);
    resp.width = 36;

    /* only what the query returns is written: the client's engine and clock stay as it gave them */
    ret = xe_os_copy_to_user(xe->os, xef->task, query->data + offsetof(struct drm_xe_query_engine_cycles, engine_cycles),
                             &resp.engine_cycles, sizeof(resp.engine_cycles));
    if (!ret)
        ret = xe_os_copy_to_user(xe->os, xef->task,
                                 query->data + offsetof(struct drm_xe_query_engine_cycles, cpu_timestamp),
                                 &resp.cpu_timestamp, sizeof(resp.cpu_timestamp));
    if (!ret)
        ret = xe_os_copy_to_user(xe->os, xef->task, query->data + offsetof(struct drm_xe_query_engine_cycles, cpu_delta),
                                 &resp.cpu_delta, sizeof(resp.cpu_delta));
    if (!ret)
        ret = xe_os_copy_to_user(xe->os, xef->task, query->data + offsetof(struct drm_xe_query_engine_cycles, width),
                                 &resp.width, sizeof(resp.width));
    return ret;
}

int xe_query_ioctl(struct xe_device *xe, struct xe_file *xef, struct drm_xe_device_query *query)
{
    if (query->extensions || query->reserved[0] || query->reserved[1])
        return -XE_EINVAL;
    switch (query->query) {
    case DRM_XE_DEVICE_QUERY_ENGINES:       return query_engines(xe, xef, query);
    case DRM_XE_DEVICE_QUERY_MEM_REGIONS:   return query_mem_regions(xe, xef, query);
    case DRM_XE_DEVICE_QUERY_CONFIG:        return query_config(xe, xef, query);
    case DRM_XE_DEVICE_QUERY_GT_LIST:       return query_gt_list(xe, xef, query);
    case DRM_XE_DEVICE_QUERY_HWCONFIG:      return query_hwconfig(xe, xef, query);
    case DRM_XE_DEVICE_QUERY_GT_TOPOLOGY:   return query_gt_topology(xe, xef, query);
    case DRM_XE_DEVICE_QUERY_UC_FW_VERSION: return query_uc_fw_version(xe, xef, query);
    case DRM_XE_DEVICE_QUERY_ENGINE_CYCLES: return query_engine_cycles(xe, xef, query);
    default:                                return -XE_EINVAL;
    }
}
