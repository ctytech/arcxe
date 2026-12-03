/*
 * Copyright © 2023 Google, Inc.
 * Copyright (c) 2026 the ArcXe project
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * The part of libdrm's <xf86drm.h> that Mesa's Intel Vulkan driver uses, for macOS, where there is no libdrm and
 * the kernel driver is ArcXe.kext. The device types are the ones Mesa's own src/util/libdrm.h declares for
 * systems without libdrm (which is where the first copyright line comes from); the functions have libdrm's names,
 * arguments and return values and are implemented in src/intel/dev/arcxe/intel_arcxe_drm.c on top of
 * intel_arcxe_ioctl(). So util/u_sync_provider.c (through which vk_drm_syncobj.c reaches them) and vk_instance.c
 * call them as they are; anv-macos.patch leaves the four fd functions out of vk_drm_syncobj.c's sync type.
 *
 * A "device node" here is not a path in /dev but the name of an ArcXe service ("arcxe:<registry entry ID>"),
 * which intel_arcxe_open() takes in place of open().
 */
#ifndef ARCXE_XF86DRM_H
#define ARCXE_XF86DRM_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "drm-uapi/drm.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DRM_NODE_PRIMARY 0
#define DRM_NODE_CONTROL 1
#define DRM_NODE_RENDER  2
#define DRM_NODE_MAX     3

#define DRM_BUS_PCI       0
#define DRM_BUS_USB       1
#define DRM_BUS_PLATFORM  2
#define DRM_BUS_HOST1X    3

typedef struct _drmPciBusInfo {
   uint16_t domain;
   uint8_t bus;
   uint8_t dev;
   uint8_t func;
} drmPciBusInfo, *drmPciBusInfoPtr;

typedef struct _drmPciDeviceInfo {
   uint16_t vendor_id;
   uint16_t device_id;
   uint16_t subvendor_id;
   uint16_t subdevice_id;
   uint8_t revision_id;
} drmPciDeviceInfo, *drmPciDeviceInfoPtr;

#define DRM_PLATFORM_DEVICE_NAME_LEN 512

typedef struct _drmPlatformBusInfo {
   char fullname[DRM_PLATFORM_DEVICE_NAME_LEN];
} drmPlatformBusInfo, *drmPlatformBusInfoPtr;

typedef struct _drmPlatformDeviceInfo {
   char **compatible; /* NULL terminated list of compatible strings */
} drmPlatformDeviceInfo, *drmPlatformDeviceInfoPtr;

#define DRM_HOST1X_DEVICE_NAME_LEN 512

typedef struct _drmHost1xBusInfo {
   char fullname[DRM_HOST1X_DEVICE_NAME_LEN];
} drmHost1xBusInfo, *drmHost1xBusInfoPtr;

typedef struct _drmDevice {
   char **nodes; /* DRM_NODE_MAX sized array */
   int available_nodes; /* DRM_NODE_* bitmask */
   int bustype;
   union {
      drmPciBusInfoPtr pci;
      drmPlatformBusInfoPtr platform;
      drmHost1xBusInfoPtr host1x;
   } businfo;
   union {
      drmPciDeviceInfoPtr pci;
   } deviceinfo;
} drmDevice, *drmDevicePtr;

typedef struct _drmVersion {
   int     version_major;        /**< Major version */
   int     version_minor;        /**< Minor version */
   int     version_patchlevel;   /**< Patch level */
   int     name_len;             /**< Length of name buffer */
   char    *name;                /**< Name of driver */
   int     date_len;             /**< Length of date buffer */
   char    *date;                /**< User-space buffer to hold date */
   int     desc_len;             /**< Length of desc buffer */
   char    *desc;                /**< User-space buffer to hold desc */
} drmVersion, *drmVersionPtr;

/* A call to the driver, made again while it answers EINTR or EAGAIN. Returns 0, or -1 with errno set. */
int drmIoctl(int fd, unsigned long request, void *arg);

drmVersionPtr drmGetVersion(int fd);
void drmFreeVersion(drmVersionPtr version);
int drmGetCap(int fd, uint64_t capability, uint64_t *value);

/* The ArcXe devices: one per service in the I/O registry, with a render node only. */
#define DRM_DEVICE_GET_PCI_REVISION (1 << 0)
int drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices);
int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device);
void drmFreeDevice(drmDevicePtr *device);
void drmFreeDevices(drmDevicePtr devices[], int count);

/* Sync objects. As in libdrm, the two waits return 0 or a negative errno; the others 0, or -1 with errno set. */
int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle);
int drmSyncobjDestroy(int fd, uint32_t handle);
int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
                   uint32_t *first_signaled);
int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count);
int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count);
int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count);
int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles,
                           int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled);
int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count);
int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count, uint32_t flags);
int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle, uint64_t src_point,
                       uint32_t flags);

/* These pass a file descriptor, which a connection to ArcXe cannot do: they fail with ENOTSUP. */
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd);
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle);
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd);
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd);

#ifdef __cplusplus
}
#endif

#endif
