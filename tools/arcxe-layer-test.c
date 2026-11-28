/* SPDX-License-Identifier: MIT */
/*
 * arcxe-layer-test: the layer between Mesa and ArcXe (anv/arcxe), on the card, without Mesa.
 *
 * It finds the card the way Mesa's device enumeration does (drmGetDevices2), opens it, and tries what the layer
 * adds to the driver's calls: the libdrm functions, one view per buffer however often it is mapped, a view that
 * outlives its handle, absolute timeouts given on CLOCK_MONOTONIC and measured by the driver on its own clock,
 * and engine timestamps against the clocks an application may name.
 *
 * Build (x86_64; <mesa> is a Mesa tree, for its include/drm-uapi):
 *   clang -arch x86_64 -O2 -Wall -I<mesa>/include -I<mesa>/include/drm-uapi -Ikexts/ArcXe -Ianv/arcxe \
 *       -Ianv/arcxe/libdrm tools/arcxe-layer-test.c anv/arcxe/intel_arcxe.c anv/arcxe/intel_arcxe_drm.c \
 *       -framework IOKit -framework CoreFoundation -o out/anv/arcxe-layer-test
 * Run as root, with the driver serving (level 6 or higher).
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <xf86drm.h>
#include "arcxe_uapi.h"
#include "intel_arcxe.h"

static int failed;
#define CHECK(c, ...) do { int ok_ = !!(c); if (!ok_) failed++; printf("  %s ", ok_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); printf("\n"); } while (0)

int main(void)
{
    drmDevicePtr devs[8];
    int n = drmGetDevices2(0, devs, 8);
    CHECK(n >= 1, "drmGetDevices2: %d device(s)", n);
    if (n < 1) return 1;
    for (int i = 0; i < n; i++)
        printf("    node %s  pci %04x:%04x rev %u sub %04x:%04x at %04x:%02x:%02x.%u\n", devs[i]->nodes[DRM_NODE_RENDER],
               devs[i]->deviceinfo.pci->vendor_id, devs[i]->deviceinfo.pci->device_id, devs[i]->deviceinfo.pci->revision_id,
               devs[i]->deviceinfo.pci->subvendor_id, devs[i]->deviceinfo.pci->subdevice_id,
               devs[i]->businfo.pci->domain, devs[i]->businfo.pci->bus, devs[i]->businfo.pci->dev, devs[i]->businfo.pci->func);
    CHECK(devs[0]->deviceinfo.pci->vendor_id == 0x8086 && devs[0]->deviceinfo.pci->device_id == 0x56a1, "it is the A750");

    int fd = intel_arcxe_open(devs[0]->nodes[DRM_NODE_RENDER]);
    CHECK(fd >= 0, "intel_arcxe_open: fd %d (%s)", fd, fd < 0 ? strerror(errno) : "open");
    if (fd < 0) return 1;
    drmFreeDevices(devs, n);

    drmDevicePtr one = NULL;
    CHECK(drmGetDevice2(fd, DRM_DEVICE_GET_PCI_REVISION, &one) == 0 && one && one->deviceinfo.pci->device_id == 0x56a1,
          "drmGetDevice2 on the descriptor");
    drmFreeDevice(&one);

    drmVersionPtr v = drmGetVersion(fd);
    CHECK(v && !strcmp(v->name, "xe"), "drmGetVersion: %s %d.%d.%d \"%s\" %s", v ? v->name : "?", v ? v->version_major : 0,
          v ? v->version_minor : 0, v ? v->version_patchlevel : 0, v ? v->desc : "", v ? v->date : "");
    drmFreeVersion(v);

    uint64_t cap = 0;
    CHECK(drmGetCap(fd, DRM_CAP_SYNCOBJ_TIMELINE, &cap) == 0 && cap == 1, "DRM_CAP_SYNCOBJ_TIMELINE = %llu", (unsigned long long)cap);

    struct drm_arcxe_info info;
    CHECK(drmIoctl(fd, DRM_IOCTL_ARCXE_INFO, &info) == 0, "ARCXE_INFO: uapi %u level %u clients %u flags %#x", info.uapi_version,
          info.level, info.clients, info.flags);

    /* a buffer, mapped at an offset */
    struct drm_xe_gem_create gc = { .size = 1 << 16, .placement = 1, .cpu_caching = DRM_XE_GEM_CPU_CACHING_WB };
    CHECK(drmIoctl(fd, DRM_IOCTL_XE_GEM_CREATE, &gc) == 0, "GEM_CREATE: handle %u", gc.handle);
    uint32_t *a = intel_arcxe_bo_mmap(fd, gc.handle, 0, 1 << 16);
    uint32_t *b = intel_arcxe_bo_mmap(fd, gc.handle, 4096, 8192);
    CHECK(a != MAP_FAILED && b != MAP_FAILED && (char *)b == (char *)a + 4096, "two mappings of one buffer: %p and %p, one view", (void *)a, (void *)b);
    if (a != MAP_FAILED && b != MAP_FAILED) {
        a[1024] = 0xa5c3e1f0;
        CHECK(b[0] == 0xa5c3e1f0, "the mapping at offset 4096 sees what the whole one wrote there (%#x)", b[0]);
        CHECK(intel_arcxe_bo_munmap(fd, gc.handle, b) == 0, "munmap of the second mapping");
        CHECK(a[1024] == 0xa5c3e1f0, "the first mapping is still there");
        a[0] = 0x11111111;
        /* the handle goes, the view stays; the next buffer gets the same number and its own view */
        struct drm_gem_close cl0 = { .handle = gc.handle };
        CHECK(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &cl0) == 0, "GEM_CLOSE with the buffer mapped");
        struct drm_xe_gem_create g2 = { .size = 1 << 16, .placement = 1, .cpu_caching = DRM_XE_GEM_CPU_CACHING_WB };
        CHECK(drmIoctl(fd, DRM_IOCTL_XE_GEM_CREATE, &g2) == 0, "GEM_CREATE again: handle %u (%s)", g2.handle,
              g2.handle == gc.handle ? "the same number" : "another number");
        uint32_t *c = intel_arcxe_bo_mmap(fd, g2.handle, 0, 1 << 16);
        CHECK(c != MAP_FAILED && c != a && c[0] == 0 && a[0] == 0x11111111, "the new buffer has its own view (%p), zeroed; the old one still reads %#x",
              (void *)c, a[0]);
        CHECK(intel_arcxe_bo_munmap(fd, gc.handle, a) == 0, "munmap of the closed buffer's mapping");
        CHECK(c != MAP_FAILED && (c[5] = 5) == 5, "the new buffer's view is untouched by it");
        CHECK(intel_arcxe_bo_munmap(fd, g2.handle, c) == 0, "munmap of the new buffer's mapping");
        CHECK(intel_arcxe_bo_munmap(fd, g2.handle, c) == -1 && errno == ENOENT, "a second munmap of it is refused");
        gc.handle = g2.handle;
    }
    CHECK(intel_arcxe_bo_mmap(fd, gc.handle, 1 << 16, 4096) == MAP_FAILED && errno == EINVAL, "a mapping beyond the buffer is refused");
    CHECK(intel_arcxe_bo_mmap(fd, 9999, 0, 4096) == MAP_FAILED && errno == ENOENT, "a mapping of no buffer is refused");

    /* absolute timeouts are on CLOCK_MONOTONIC for the caller */
    uint32_t so = 0;
    CHECK(drmSyncobjCreate(fd, 0, &so) == 0, "SYNCOBJ_CREATE: %u", so);
    for (int ms = 0; ms <= 250; ms += 250) {
        uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        int r = drmSyncobjWait(fd, &so, 1, ms ? (int64_t)(t0 + ms * 1000000ull) : 0, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL);
        uint64_t t1 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        double took = (t1 - t0) / 1e6;
        CHECK(r == -ETIME && took >= ms && took < ms + 60, "a wait of %d ms on an unsignalled object ends with %d (%s) after %.2f ms", ms, r,
              strerror(-r), took);
    }
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    int r = drmSyncobjWait(fd, &so, 1, (int64_t)(t0 - 5000000000ull), DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL);
    CHECK(r == -ETIME && (clock_gettime_nsec_np(CLOCK_MONOTONIC) - t0) < 20000000ull, "a deadline in the past does not wait (%d)", r);
    CHECK(drmSyncobjSignal(fd, &so, 1) == 0, "SYNCOBJ_SIGNAL");
    CHECK(drmSyncobjWait(fd, &so, 1, INT64_MAX, 0, NULL) == 0, "a wait for ever on a signalled object returns");
    uint64_t pt = 7; uint32_t tl = 0;
    CHECK(drmSyncobjCreate(fd, 0, &tl) == 0 && drmSyncobjTimelineSignal(fd, &tl, &pt, 1) == 0, "timeline signalled at 7");
    pt = 0;
    CHECK(drmSyncobjQuery(fd, &tl, &pt, 1) == 0 && pt == 7, "SYNCOBJ_QUERY: %llu", (unsigned long long)pt);
    int sf = -1;
    CHECK(drmSyncobjExportSyncFile(fd, so, &sf) == -1 && errno == ENOTSUP, "a sync file is refused");
    CHECK(drmSyncobjDestroy(fd, so) == 0 && drmSyncobjDestroy(fd, tl) == 0, "SYNCOBJ_DESTROY");

    /* engine timestamps against the clocks an application may name */
    const clockid_t clocks[] = { CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW, CLOCK_REALTIME, CLOCK_UPTIME_RAW };
    const char *names[] = { "CLOCK_MONOTONIC", "CLOCK_MONOTONIC_RAW", "CLOCK_REALTIME", "CLOCK_UPTIME_RAW" };
    for (int i = 0; i < 4; i++) {
        struct drm_xe_query_engine_cycles ec = { .eci = { .engine_class = DRM_XE_ENGINE_CLASS_RENDER }, .clockid = clocks[i] };
        struct drm_xe_device_query q = { .query = DRM_XE_DEVICE_QUERY_ENGINE_CYCLES, .size = sizeof(ec), .data = (uintptr_t)&ec };
        int rr = drmIoctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &q);
        uint64_t now = clock_gettime_nsec_np(clocks[i]);
        int64_t d = (int64_t)(now - ec.cpu_timestamp);
        CHECK(rr == 0 && d >= 0 && d < 5000000 && ec.clockid == clocks[i] && ec.engine_cycles,
              "ENGINE_CYCLES on %s: cycles %#llx, CPU time %lld ns before now, delta %llu ns", names[i],
              (unsigned long long)ec.engine_cycles, (long long)d, (unsigned long long)ec.cpu_delta);
    }
    struct drm_xe_query_engine_cycles ec = { .eci = { .engine_class = DRM_XE_ENGINE_CLASS_RENDER }, .clockid = 77 };
    struct drm_xe_device_query q = { .query = DRM_XE_DEVICE_QUERY_ENGINE_CYCLES, .size = sizeof(ec), .data = (uintptr_t)&ec };
    CHECK(drmIoctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &q) == -1 && errno == EINVAL, "a clock that does not exist is EINVAL");

    struct drm_gem_close cl = { .handle = gc.handle };
    CHECK(drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &cl) == 0, "GEM_CLOSE");
    CHECK(intel_arcxe_is_fd(fd), "the descriptor is ArcXe's");
    CHECK(intel_arcxe_close(fd) == 0 && !intel_arcxe_is_fd(fd), "intel_arcxe_close");
    CHECK(intel_arcxe_ioctl(fd, DRM_IOCTL_ARCXE_INFO, &info) == -1 && errno == EBADF, "a call on the closed descriptor is EBADF");
    printf("%s: %d failed\n", failed ? "FAILED" : "PASSED", failed);
    return failed != 0;
}
