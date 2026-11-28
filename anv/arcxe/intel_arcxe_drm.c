/* SPDX-License-Identifier: MIT */
/*
 * Copyright (c) 2026 the ArcXe project
 *
 * The libdrm functions Mesa's Intel Vulkan driver uses (libdrm/xf86drm.h in this directory), on ArcXe.
 *
 * The names, arguments and return values are libdrm's, so that the callers need no change. Nothing here is
 * libdrm's code: each function is a call to ArcXe through intel_arcxe_ioctl(), or a look at the I/O registry.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <xf86drm.h>

#include "intel_arcxe.h"

int
drmIoctl(int fd, unsigned long request, void *arg)
{
   int ret;

   do {
      ret = intel_arcxe_ioctl(fd, request, arg);
   } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
   return ret;
}

/* --- who the driver is --------------------------------------------------------------------------------------- */

void
drmFreeVersion(drmVersionPtr version)
{
   if (!version)
      return;
   free(version->name);
   free(version->date);
   free(version->desc);
   free(version);
}

/* DRM_IOCTL_VERSION is asked twice: for the lengths of the three strings, then for the strings. */
drmVersionPtr
drmGetVersion(int fd)
{
   struct drm_version v;
   drmVersionPtr out;

   memset(&v, 0, sizeof(v));
   if (drmIoctl(fd, DRM_IOCTL_VERSION, &v))
      return NULL;

   out = calloc(1, sizeof(*out));
   if (!out)
      return NULL;
   out->name = calloc(1, v.name_len + 1);
   out->date = calloc(1, v.date_len + 1);
   out->desc = calloc(1, v.desc_len + 1);
   if (!out->name || !out->date || !out->desc) {
      drmFreeVersion(out);
      return NULL;
   }
   v.name = out->name;
   v.date = out->date;
   v.desc = out->desc;
   if (drmIoctl(fd, DRM_IOCTL_VERSION, &v)) {
      drmFreeVersion(out);
      return NULL;
   }
   /* the buffers are one byte longer than what was asked for, so the strings end */
   out->version_major = v.version_major;
   out->version_minor = v.version_minor;
   out->version_patchlevel = v.version_patchlevel;
   out->name_len = (int)v.name_len;
   out->date_len = (int)v.date_len;
   out->desc_len = (int)v.desc_len;
   return out;
}

int
drmGetCap(int fd, uint64_t capability, uint64_t *value)
{
   struct drm_get_cap cap = { .capability = capability };
   const int ret = drmIoctl(fd, DRM_IOCTL_GET_CAP, &cap);

   if (ret)
      return ret;
   *value = cap.value;
   return 0;
}

/* --- devices ------------------------------------------------------------------------------------------------- */

/* One allocation: the device, its node names, and what it says about the bus and the PCI device. */
struct arcxe_drm_device {
   drmDevice base;
   char *nodes[DRM_NODE_MAX];
   drmPciBusInfo bus;
   drmPciDeviceInfo pci;
   char render_node[sizeof(((struct intel_arcxe_device_desc *)0)->node)];
};

static drmDevicePtr
arcxe_drm_device(const struct intel_arcxe_device_desc *desc)
{
   struct arcxe_drm_device *d = calloc(1, sizeof(*d));

   if (!d)
      return NULL;
   memcpy(d->render_node, desc->node, sizeof(d->render_node));
   /* a render node and nothing else: there is no display side to be master of */
   d->nodes[DRM_NODE_RENDER] = d->render_node;
   d->bus = (drmPciBusInfo) { .domain = desc->pci_domain, .bus = desc->pci_bus, .dev = desc->pci_dev,
                              .func = desc->pci_func };
   d->pci = (drmPciDeviceInfo) { .vendor_id = desc->vendor_id, .device_id = desc->device_id,
                                 .subvendor_id = desc->subvendor_id, .subdevice_id = desc->subdevice_id,
                                 .revision_id = desc->revision_id };
   d->base.nodes = d->nodes;
   d->base.available_nodes = 1 << DRM_NODE_RENDER;
   d->base.bustype = DRM_BUS_PCI;
   d->base.businfo.pci = &d->bus;
   d->base.deviceinfo.pci = &d->pci;
   return &d->base;
}

void
drmFreeDevice(drmDevicePtr *device)
{
   if (!device)
      return;
   free(*device);       /* the drmDevice is the first member of the allocation */
   *device = NULL;
}

void
drmFreeDevices(drmDevicePtr devices[], int count)
{
   if (!devices)
      return;
   for (int i = 0; i < count; i++)
      drmFreeDevice(&devices[i]);
}

#define ARCXE_DRM_MAX_DEVICES 16

/* Returns how many devices there are (devices == NULL) or how many were written, or a negative errno. */
int
drmGetDevices2(uint32_t flags, drmDevicePtr devices[], int max_devices)
{
   struct intel_arcxe_device_desc desc[ARCXE_DRM_MAX_DEVICES];
   const int found = intel_arcxe_enumerate(desc, ARCXE_DRM_MAX_DEVICES);
   int n = 0;

   (void)flags;
   if (!devices)
      return found;
   for (int i = 0; i < found && n < max_devices; i++) {
      devices[n] = arcxe_drm_device(&desc[i]);
      if (!devices[n]) {
         drmFreeDevices(devices, n);
         return -ENOMEM;
      }
      n++;
   }
   return n;
}

int
drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *device)
{
   struct intel_arcxe_device_desc desc;

   (void)flags;
   if (!device)
      return -EINVAL;
   if (!intel_arcxe_describe_fd(fd, &desc))
      return -ENODEV;
   *device = arcxe_drm_device(&desc);
   return *device ? 0 : -ENOMEM;
}

/* --- sync objects -------------------------------------------------------------------------------------------- */

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
   struct drm_syncobj_create args = { .flags = flags };
   const int ret = drmIoctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &args);

   if (ret)
      return ret;
   *handle = args.handle;
   return 0;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
   struct drm_syncobj_destroy args = { .handle = handle };

   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &args);
}

/* The absolute time is on Mesa's clock; intel_arcxe_ioctl() puts it on the driver's. */
int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
               uint32_t *first_signaled)
{
   struct drm_syncobj_wait args = {
      .handles = (uintptr_t)handles,
      .timeout_nsec = timeout_nsec,
      .count_handles = num_handles,
      .flags = flags,
   };

   if (drmIoctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &args) < 0)
      return -errno;
   if (first_signaled)
      *first_signaled = args.first_signaled;
   return 0;
}

int
drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles, int64_t timeout_nsec,
                       unsigned flags, uint32_t *first_signaled)
{
   struct drm_syncobj_timeline_wait args = {
      .handles = (uintptr_t)handles,
      .points = (uintptr_t)points,
      .timeout_nsec = timeout_nsec,
      .count_handles = num_handles,
      .flags = flags,
   };

   if (drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, &args) < 0)
      return -errno;
   if (first_signaled)
      *first_signaled = args.first_signaled;
   return 0;
}

int
drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count)
{
   struct drm_syncobj_array args = { .handles = (uintptr_t)handles, .count_handles = handle_count };

   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_RESET, &args);
}

int
drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count)
{
   struct drm_syncobj_array args = { .handles = (uintptr_t)handles, .count_handles = handle_count };

   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &args);
}

int
drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
   struct drm_syncobj_timeline_array args = {
      .handles = (uintptr_t)handles,
      .points = (uintptr_t)points,
      .count_handles = handle_count,
   };

   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL, &args);
}

int
drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count, uint32_t flags)
{
   struct drm_syncobj_timeline_array args = {
      .handles = (uintptr_t)handles,
      .points = (uintptr_t)points,
      .count_handles = handle_count,
      .flags = flags,
   };

   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_QUERY, &args);
}

int
drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count)
{
   return drmSyncobjQuery2(fd, handles, points, handle_count, 0);
}

int
drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle, uint64_t src_point,
                   uint32_t flags)
{
   struct drm_syncobj_transfer args = {
      .src_handle = src_handle,
      .dst_handle = dst_handle,
      .src_point = src_point,
      .dst_point = dst_point,
      .flags = flags,
   };

   return drmIoctl(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &args);
}

/* --- what passes a file descriptor --------------------------------------------------------------------------- */

static int
arcxe_no_descriptors(void)
{
   errno = ENOTSUP;
   return -1;
}

int
drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd)
{
   (void)fd; (void)handle; (void)obj_fd;
   return arcxe_no_descriptors();
}

int
drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle)
{
   (void)fd; (void)obj_fd; (void)handle;
   return arcxe_no_descriptors();
}

int
drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd)
{
   (void)fd; (void)handle; (void)sync_file_fd;
   return arcxe_no_descriptors();
}

int
drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd)
{
   (void)fd; (void)handle; (void)sync_file_fd;
   return arcxe_no_descriptors();
}
