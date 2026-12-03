/* SPDX-License-Identifier: MIT */
/*
 * Copyright (c) 2026 the ArcXe project
 *
 * How Mesa's Intel drivers reach ArcXe.kext on macOS.
 *
 * On Linux these drivers hold a DRM file descriptor and say everything through it: ioctl(fd), mmap(fd), libdrm.
 * ArcXe takes the same calls with the same structures and numbers (Linux's xe interface), but a process reaches
 * it through a connection to an IOUserClient, which is not a file. This layer keeps Mesa's side as it is: Mesa
 * goes on holding an `int fd`. The descriptor is a real one (on /dev/null, or on this library's own file where a
 * sandbox refuses /dev/null), so that closing or duplicating it by mistake is harmless, and a table says which
 * connection belongs to it.
 *
 *   intel_arcxe_open()      IOServiceOpen on the ArcXe service a node name stands for
 *   intel_arcxe_ioctl()     IOConnectCallMethod: the selector is the number of the Linux ioctl (or, to a driver
 *                           that has it, ARCXE_SEL_BY_NUMBER with that number as a scalar), the structure goes in
 *                           and comes back, the one scalar that comes back is the errno
 *   intel_arcxe_bo_mmap()   DRM_IOCTL_ARCXE_GEM_MMAP in place of DRM_IOCTL_XE_GEM_MMAP_OFFSET and mmap()
 *   intel_arcxe_bo_munmap() DRM_IOCTL_ARCXE_GEM_MUNMAP in place of munmap()
 *
 * The driver knows one clock, the time since boot without sleep (CLOCK_UPTIME_RAW). Mesa measures absolute
 * timeouts on CLOCK_MONOTONIC and asks for engine timestamps against a clock the application names.
 * intel_arcxe_ioctl() converts both, so nothing above it knows about the driver's clock.
 *
 * Calls that hand out or take a file descriptor (PRIME, sync files, sync-object descriptors, the observation
 * stream) do not exist on ArcXe: the driver refuses them, and the libdrm functions for sync-object descriptors
 * (intel_arcxe_drm.c) fail with ENOTSUP.
 */
#ifndef INTEL_ARCXE_H
#define INTEL_ARCXE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The name of a device, where Linux has the path of a device node: "arcxe:" and the registry entry ID in hex. */
#define INTEL_ARCXE_NODE_PREFIX "arcxe:"

/* The clock Mesa measures absolute timeouts on (os_time_get_nano(): CLOCK_MONOTONIC on every POSIX system). */
#define INTEL_ARCXE_MESA_CLOCK  CLOCK_MONOTONIC

struct intel_arcxe_device_desc {
   uint64_t entry_id;         /* of the ArcXe service in the I/O registry */
   char node[40];             /* what intel_arcxe_open() takes */
   uint16_t vendor_id;        /* from the PCI device the service is attached to */
   uint16_t device_id;
   uint16_t subvendor_id;
   uint16_t subdevice_id;
   uint8_t revision_id;
   uint16_t pci_domain;
   uint8_t pci_bus;
   uint8_t pci_dev;
   uint8_t pci_func;
};

/* The ArcXe services in the I/O registry. Returns how many were written to `out` (at most `max`). */
int intel_arcxe_enumerate(struct intel_arcxe_device_desc *out, int max);

/* The device a descriptor from intel_arcxe_open() is connected to. */
bool intel_arcxe_describe_fd(int fd, struct intel_arcxe_device_desc *out);

/* Returns a descriptor, or -1 with errno set: ENOENT (no such service), EACCES (the driver serves administrators
 * only and this process is not one), ENXIO (the driver is not serving processes), ENOMEM (no memory), EMFILE. */
int intel_arcxe_open(const char *node);

/* Closes the connection (the driver then takes back everything the client held) and the descriptor. A descriptor
 * that is not one of ours is closed as close() would. */
int intel_arcxe_close(int fd);

bool intel_arcxe_is_fd(int fd);

/* What ioctl(fd, request, arg) is on Linux: 0, or -1 with errno set. EAGAIN means "call again". */
int intel_arcxe_ioctl(int fd, unsigned long request, void *arg);

/* Maps `size` bytes at `offset` of a buffer. The driver maps the whole buffer and chooses the address; a buffer
 * has one view in the process, and every mapping of it is a pointer into that view. Returns MAP_FAILED with
 * errno set on failure. */
void *intel_arcxe_bo_mmap(int fd, uint32_t handle, uint64_t offset, uint64_t size);

/* Gives a mapping back; `ptr` is what intel_arcxe_bo_mmap() returned for `handle`. The buffer leaves the process
 * with its last mapping. Returns 0, or -1 with errno set (ENOENT: not a mapping of that buffer). */
int intel_arcxe_bo_munmap(int fd, uint32_t handle, void *ptr);

#ifdef __cplusplus
}
#endif

#endif
