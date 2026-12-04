/* SPDX-License-Identifier: MIT */
/*
 * What a process says to ArcXe.
 *
 * The calls are Linux's xe interface, with its own structures and numbers: vendor/linux/include/uapi/drm/xe_drm.h
 * (and drm.h for the sync objects and GEM_CLOSE), unmodified. What differs is how a call travels. Linux has
 * ioctl(fd, request, &arg); here a process opens the ArcXe service (IOServiceOpen, type ARCXE_USER_CLIENT_TYPE)
 * and makes
 *
 *     IOConnectCallMethod(connect, ARCXE_NR(request), NULL, 0, &arg, sizeof(arg), &err, &one, &arg, &size)
 *
 * The structure goes in and comes back; the one scalar that comes back is 0 or a Darwin errno value, which is
 * what ioctl would have left in errno. EAGAIN means "call again", as it does to libdrm's drmIoctl.
 *
 * Or the same call with the selector ARCXE_SEL_BY_NUMBER and the number as the one scalar that goes in (interface
 * version 3, ArcXe 0.25.0):
 *
 *     uint64_t nr = ARCXE_NR(request);
 *     IOConnectCallMethod(connect, ARCXE_SEL_BY_NUMBER, &nr, 1, &arg, sizeof(arg), &err, &one, &arg, &size)
 *
 * It is for processes whose sandbox lists the method numbers they may use on a graphics card's connection: WebKit's
 * GPU process (Safari, every web view) lets through the numbers of Apple's own accelerators without a word, and
 * reports every other call, with telemetry, a log line a call. 256 is on the list Apple's profile has for every CPU,
 * and can never be the number of a Linux call (one byte). A driver before version 3 answers it ENOTTY.
 *
 * Three things have no Linux counterpart and are ArcXe's own calls, below:
 *   - a process cannot mmap() a connection, so a buffer is mapped with DRM_IOCTL_ARCXE_GEM_MMAP (by handle, or by
 *     the offset DRM_IOCTL_XE_GEM_MMAP_OFFSET returned) and unmapped with DRM_IOCTL_ARCXE_GEM_MUNMAP;
 *   - absolute timeouts (DRM_IOCTL_SYNCOBJ_WAIT, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT) are on the driver's clock, which
 *     DRM_IOCTL_ARCXE_INFO returns. It is the time since boot, not counting sleep: CLOCK_UPTIME_RAW.
 *
 * The driver knows that one clock and no other. DRM_XE_DEVICE_QUERY_ENGINE_CYCLES, which on Linux takes one of
 * Linux's clocks, takes ARCXE_CLOCK_ID here and reports the CPU's time on it; any other clockid is XE_EINVAL.
 *
 * Calls that hand out or take a file descriptor do not exist: a connection is not a file. That is PRIME
 * (DRM_IOCTL_PRIME_HANDLE_TO_FD, _FD_TO_HANDLE), sync objects and sync files as descriptors
 * (DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, _FD_TO_HANDLE, _EVENTFD) and the observation stream.
 */
#ifndef ARCXE_UAPI_H
#define ARCXE_UAPI_H

#ifndef __user
#define __user
#endif
#include "xe_drm.h"

#define ARCXE_UAPI_VERSION      3               /* 2: timelines, bind queues, user pointers, engine cycles (0.8.0);
                                                 * 3: calls by number, ARCXE_SEL_BY_NUMBER (0.25.0) */
#define ARCXE_CLOCK_ID          8               /* CLOCK_UPTIME_RAW, as <time.h> on macOS numbers it */
#define ARCXE_USER_CLIENT_TYPE  0x41584531u     /* "AXE1" */

/* The selector of a call: the number of Linux's ioctl. */
#define ARCXE_NR(request)       ((unsigned int)((request) & 0xff))
/* ... or this one, with that number as the one scalar input (above) */
#define ARCXE_SEL_BY_NUMBER     256u

#define DRM_ARCXE_INFO          0x50
#define DRM_ARCXE_GEM_MMAP      0x51
#define DRM_ARCXE_GEM_MUNMAP    0x52

struct drm_arcxe_info {
	__u32 uapi_version;     /* ARCXE_UAPI_VERSION */
	__u32 level;            /* the level the driver was brought up to */
	__u64 time_ns;          /* now, on the clock absolute timeouts are measured on */
	__u32 clients;          /* connections open, this one included */
	__u32 flags;
#define DRM_ARCXE_INFO_FLAG_ADMIN       (1 << 0)    /* this client may raise priorities */
#define DRM_ARCXE_INFO_FLAG_WEDGED      (1 << 1)    /* the GT was reset: every call fails until the next bring-up */
#define DRM_ARCXE_INFO_FLAG_IRQ         (1 << 2)    /* waits sleep until the card's interrupt (level 7); else they poll */
	__u64 reserved[4];
};

struct drm_arcxe_gem_mmap {
	__u32 handle;           /* the buffer, or 0 and ... */
	__u32 flags;            /* must be 0 */
	__u64 offset;           /* ... what DRM_IOCTL_XE_GEM_MMAP_OFFSET gave for it */
	__u64 addr;             /* out: where the buffer is in the process */
	__u64 size;             /* out: its size */
	__u64 reserved[2];
};

struct drm_arcxe_gem_munmap {
	__u64 addr;             /* what DRM_IOCTL_ARCXE_GEM_MMAP returned */
	__u64 reserved[2];
};

#define DRM_IOCTL_ARCXE_INFO        DRM_IOR(DRM_COMMAND_BASE + DRM_ARCXE_INFO, struct drm_arcxe_info)
#define DRM_IOCTL_ARCXE_GEM_MMAP    DRM_IOWR(DRM_COMMAND_BASE + DRM_ARCXE_GEM_MMAP, struct drm_arcxe_gem_mmap)
#define DRM_IOCTL_ARCXE_GEM_MUNMAP  DRM_IOW(DRM_COMMAND_BASE + DRM_ARCXE_GEM_MUNMAP, struct drm_arcxe_gem_munmap)

/*
 * Two flags of Linux's interface that are younger than the v6.12 headers in vendor/linux (they are in the xe_drm.h
 * Mesa is built with, with these values): a queue whose work is to be answered with a high frequency at once and not
 * after the GuC has watched it for a second (drm_xe_exec_queue_create.flags), and the device's word that it takes
 * that flag (DRM_XE_QUERY_CONFIG_FLAGS).
 */
#ifndef DRM_XE_EXEC_QUEUE_LOW_LATENCY_HINT
#define DRM_XE_EXEC_QUEUE_LOW_LATENCY_HINT          (1 << 0)
#endif
#ifndef DRM_XE_QUERY_CONFIG_FLAG_HAS_LOW_LATENCY
#define DRM_XE_QUERY_CONFIG_FLAG_HAS_LOW_LATENCY    (1 << 1)
#endif

/* What DRM_IOCTL_XE_GEM_MMAP_OFFSET returns for a handle: a token, not a file offset. */
#define ARCXE_MMAP_OFFSET_TAG       (1ull << 40)
#define ARCXE_MMAP_OFFSET(handle)   (ARCXE_MMAP_OFFSET_TAG | ((__u64)(handle) << 12))

#endif
