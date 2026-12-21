/* SPDX-License-Identifier: MIT */
/*
 * Copyright (c) 2026 the ArcXe project
 *
 * How Mesa's Intel drivers reach ArcXe.kext on macOS: see intel_arcxe.h.
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <os/log.h>

#include "arcxe_uapi.h"         /* Linux's xe_drm.h and drm.h, and ArcXe's three calls of its own */
#include "arcxe_metal.h"        /* the accelerator client type WindowServer uses */
#include "intel_arcxe.h"

/* --- descriptors and their connections ---------------------------------------------------------------------- */

/* Descriptors are small numbers, 256 by default, more if raised; intel_arcxe_open refuses 10240 (OPEN_MAX) and up. */
#define ARCXE_MAX_FD 10240

static _Atomic uint32_t arcxe_conn[ARCXE_MAX_FD];       /* the io_connect_t behind a descriptor, or 0 */
static uint64_t arcxe_entry[ARCXE_MAX_FD];              /* the registry entry ID of its service */

/* How calls travel (arcxe_uapi.h): each with its own number as the selector, or, to a driver of interface version 3
 * or later, all with ARCXE_SEL_BY_NUMBER, which WebKit's GPU-process sandbox lets through without reporting each
 * call. Learnt at the first connection: 1 by number, -1 not (the driver is older), 0 not known yet. */
static _Atomic int arcxe_by_number;

static io_connect_t
arcxe_conn_of(int fd)
{
   if (fd < 0 || fd >= ARCXE_MAX_FD)
      return IO_OBJECT_NULL;
   return (io_connect_t)atomic_load_explicit(&arcxe_conn[fd], memory_order_acquire);
}

bool
intel_arcxe_is_fd(int fd)
{
   return arcxe_conn_of(fd) != IO_OBJECT_NULL;
}

/* --- what the I/O registry says about a device --------------------------------------------------------------- */

/* A property of a PCI device: up to four bytes, little endian ("vendor-id", "device-id", "revision-id", ...). */
static bool
arcxe_pci_prop(io_registry_entry_t pci, CFStringRef key, uint32_t *value)
{
   CFTypeRef prop = IORegistryEntryCreateCFProperty(pci, key, kCFAllocatorDefault, 0);
   bool ok = false;

   if (prop && CFGetTypeID(prop) == CFDataGetTypeID()) {
      const CFIndex len = CFDataGetLength((CFDataRef)prop);
      uint8_t bytes[4] = { 0 };

      if (len >= 1) {
         CFDataGetBytes((CFDataRef)prop, CFRangeMake(0, len < 4 ? len : 4), bytes);
         *value = (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
         ok = true;
      }
   }
   if (prop)
      CFRelease(prop);
   return ok;
}

static bool
arcxe_describe(io_service_t service, struct intel_arcxe_device_desc *d)
{
   io_registry_entry_t pci = IO_OBJECT_NULL;
   uint32_t vendor = 0, device = 0, revision = 0, subvendor = 0, subdevice = 0, reg = 0;

   memset(d, 0, sizeof(*d));
   if (IORegistryEntryGetRegistryEntryID(service, &d->entry_id) != KERN_SUCCESS)
      return false;
   snprintf(d->node, sizeof(d->node), INTEL_ARCXE_NODE_PREFIX "%llx", (unsigned long long)d->entry_id);

   /* ArcXe is attached to the card's IOPCIDevice */
   if (IORegistryEntryGetParentEntry(service, kIOServicePlane, &pci) != KERN_SUCCESS)
      return false;
   const bool ok = arcxe_pci_prop(pci, CFSTR("vendor-id"), &vendor) &&
                   arcxe_pci_prop(pci, CFSTR("device-id"), &device) &&
                   arcxe_pci_prop(pci, CFSTR("revision-id"), &revision);
   arcxe_pci_prop(pci, CFSTR("subsystem-vendor-id"), &subvendor);
   arcxe_pci_prop(pci, CFSTR("subsystem-id"), &subdevice);
   /* "reg": the first cell is the device's address, bus << 16 | device << 11 | function << 8 */
   if (arcxe_pci_prop(pci, CFSTR("reg"), &reg)) {
      d->pci_bus = (reg >> 16) & 0xff;
      d->pci_dev = (reg >> 11) & 0x1f;
      d->pci_func = (reg >> 8) & 0x7;
   }
   IOObjectRelease(pci);

   d->vendor_id = (uint16_t)vendor;
   d->device_id = (uint16_t)device;
   d->revision_id = (uint8_t)revision;
   d->subvendor_id = (uint16_t)subvendor;
   d->subdevice_id = (uint16_t)subdevice;
   return ok;
}

int
intel_arcxe_enumerate(struct intel_arcxe_device_desc *out, int max)
{
   io_iterator_t it = IO_OBJECT_NULL;
   io_service_t service;
   int n = 0;

   if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("ArcXe"), &it) != KERN_SUCCESS)
      return 0;
   while ((service = IOIteratorNext(it)) != IO_OBJECT_NULL) {
      if (n < max && arcxe_describe(service, &out[n]))
         n++;
      IOObjectRelease(service);
   }
   IOObjectRelease(it);
   return n;
}

bool
intel_arcxe_describe_fd(int fd, struct intel_arcxe_device_desc *out)
{
   if (!arcxe_conn_of(fd))
      return false;

   /* by the entry ID the descriptor was opened with: a connection does not say which service it is on
    * (IOConnectGetService asks the user client, and ArcXe's does not answer). The dictionary is consumed. */
   const io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(arcxe_entry[fd]));
   if (!service)
      return false;
   const bool ok = arcxe_describe(service, out);
   IOObjectRelease(service);
   return ok;
}

/* --- views of buffers in this process ------------------------------------------------------------------------ */

/*
 * The driver maps a whole buffer, at an address it chooses, and unmaps it by that address. Mesa maps parts of a
 * buffer, the same buffer several times over when it holds many small allocations (a slab), and unmaps each part
 * by itself. So there is one view of a buffer in the process, made when Mesa first maps any part of it and kept
 * in a small idle LRU cache after its last part is unmapped, until evicted or until GEM_CLOSE. Mesa's mappings
 * are pointers into it, and are counted.
 *
 * As on Linux, a view outlives the handle: when the handle is closed while refs > 0 the view stays until it is
 * unmapped, but the number may name another buffer from then on, so the view is no longer found by it for a new
 * mapping.
 */
struct arcxe_view {
   struct arcxe_view *next;
   struct arcxe_view *idle_prev, *idle_next;
   int fd;
   uint32_t handle;
   bool closed;               /* the handle was closed while parts of the buffer were mapped */
   bool on_idle;              /* refs == 0 and sitting in the idle LRU cache */
   uint32_t refs;             /* Mesa's mappings in this view */
   uint64_t base;             /* where the driver put the buffer, and what it unmaps it by */
   uint64_t size;
};

#define ARCXE_VIEW_BUCKETS 1024
#define ARCXE_IDLE_MAX_COUNT 256
#define ARCXE_IDLE_MAX_BYTES (256ull << 20)
#define ARCXE_IDLE_MAX_VIEW  (16ull << 20)

/* Held across table/LRU updates and GEM_MMAP misses; evictions and unmaps run outside this lock. */
static pthread_mutex_t arcxe_view_lock = PTHREAD_MUTEX_INITIALIZER;
static struct arcxe_view *arcxe_views[ARCXE_VIEW_BUCKETS];
static struct arcxe_view *arcxe_idle_head, *arcxe_idle_tail;
static uint32_t arcxe_idle_count;
static uint64_t arcxe_idle_bytes;

static int arcxe_ioctl_retry(int fd, unsigned long request, void *arg);

static unsigned
arcxe_view_bucket(int fd, uint32_t handle)
{
   return (((unsigned)fd * 2654435761u) ^ (handle * 2246822519u)) % ARCXE_VIEW_BUCKETS;
}

static void
arcxe_idle_remove(struct arcxe_view *v)
{
   if (!v->on_idle)
      return;
   if (v->idle_prev)
      v->idle_prev->idle_next = v->idle_next;
   else
      arcxe_idle_head = v->idle_next;
   if (v->idle_next)
      v->idle_next->idle_prev = v->idle_prev;
   else
      arcxe_idle_tail = v->idle_prev;
   v->idle_prev = v->idle_next = NULL;
   v->on_idle = false;
   arcxe_idle_count--;
   arcxe_idle_bytes -= v->size;
}

static void
arcxe_idle_push_tail(struct arcxe_view *v)
{
   if (v->on_idle)
      return;
   v->idle_prev = arcxe_idle_tail;
   v->idle_next = NULL;
   if (arcxe_idle_tail)
      arcxe_idle_tail->idle_next = v;
   else
      arcxe_idle_head = v;
   arcxe_idle_tail = v;
   v->on_idle = true;
   arcxe_idle_count++;
   arcxe_idle_bytes += v->size;
}

static void
arcxe_view_unlink(struct arcxe_view *v)
{
   struct arcxe_view **link = &arcxe_views[arcxe_view_bucket(v->fd, v->handle)];

   while (*link && *link != v)
      link = &(*link)->next;
   if (*link == v)
      *link = v->next;
}

/* Collect oldest idle views to unmap (all of them if `all`, else while over budget). Caller holds arcxe_view_lock. */
static unsigned
arcxe_idle_evict_collect(bool all, int *fds, uint64_t *addrs, unsigned max)
{
   unsigned n = 0;

   while (n < max && arcxe_idle_head &&
          (all || arcxe_idle_count > ARCXE_IDLE_MAX_COUNT || arcxe_idle_bytes > ARCXE_IDLE_MAX_BYTES)) {
      struct arcxe_view *v = arcxe_idle_head;

      arcxe_idle_remove(v);
      arcxe_view_unlink(v);
      fds[n] = v->fd;
      addrs[n] = v->base;
      n++;
      free(v);
   }
   return n;
}

static void
arcxe_unmap_batch(const int *fds, const uint64_t *addrs, unsigned n)
{
   for (unsigned i = 0; i < n; i++) {
      struct drm_arcxe_gem_munmap unmap = { .addr = addrs[i] };

      arcxe_ioctl_retry(fds[i], DRM_IOCTL_ARCXE_GEM_MUNMAP, &unmap);
   }
}

/* The connection is closing: the driver takes every view of this client out of the process. */
static void
arcxe_views_forget(int fd)
{
   pthread_mutex_lock(&arcxe_view_lock);
   for (unsigned b = 0; b < ARCXE_VIEW_BUCKETS; b++) {
      struct arcxe_view **link = &arcxe_views[b];

      while (*link) {
         struct arcxe_view *v = *link;

         if (v->fd == fd) {
            arcxe_idle_remove(v);
            *link = v->next;
            free(v);
         } else {
            link = &v->next;
         }
      }
   }
   pthread_mutex_unlock(&arcxe_view_lock);
}

/* Drop any idle (refs == 0) cached view for (fd, handle) before GEM_CLOSE; unmap runs outside the lock. */
static void
arcxe_views_flush_idle_handle(int fd, uint32_t handle)
{
   uint64_t addr = 0;
   bool found = false;

   pthread_mutex_lock(&arcxe_view_lock);
   for (struct arcxe_view *v = arcxe_views[arcxe_view_bucket(fd, handle)]; v; v = v->next) {
      if (v->fd == fd && v->handle == handle && !v->closed && v->refs == 0) {
         arcxe_idle_remove(v);
         arcxe_view_unlink(v);
         addr = v->base;
         found = true;
         free(v);
         break;
      }
   }
   pthread_mutex_unlock(&arcxe_view_lock);
   if (found) {
      struct drm_arcxe_gem_munmap unmap = { .addr = addr };

      arcxe_ioctl_retry(fd, DRM_IOCTL_ARCXE_GEM_MUNMAP, &unmap);
   }
}

/* DRM_IOCTL_GEM_CLOSE went through: what is still mapped of that buffer stays, under no name. */
static void
arcxe_views_handle_closed(int fd, uint32_t handle)
{
   pthread_mutex_lock(&arcxe_view_lock);
   for (struct arcxe_view *v = arcxe_views[arcxe_view_bucket(fd, handle)]; v; v = v->next) {
      if (v->fd == fd && v->handle == handle)
         v->closed = true;
   }
   pthread_mutex_unlock(&arcxe_view_lock);
}

/* --- open and close ------------------------------------------------------------------------------------------ */

/* Does the process's sandbox, if it has one, refuse to read this file? Asked without a report (a refused open is
 * a line in the system log). sandbox_check and SANDBOX_CHECK_NO_REPORT are libsystem_sandbox's; without them the
 * answer is no, and the open itself answers. */
typedef int (*arcxe_sandbox_check_fn)(pid_t pid, const char *operation, int type, ...);
static arcxe_sandbox_check_fn arcxe_sandbox_check;
static const int *arcxe_sandbox_no_report;

static void
arcxe_sandbox_lookup(void)
{
   arcxe_sandbox_check = (arcxe_sandbox_check_fn)dlsym(RTLD_DEFAULT, "sandbox_check");
   arcxe_sandbox_no_report = (const int *)dlsym(RTLD_DEFAULT, "SANDBOX_CHECK_NO_REPORT");
}

static bool
arcxe_sandbox_refuses_read(const char *path)
{
   static pthread_once_t once = PTHREAD_ONCE_INIT;

   pthread_once(&once, arcxe_sandbox_lookup);
   /* (1: SANDBOX_FILTER_PATH; the answer is 1 for a refusal, 0 for none and for a process without a sandbox) */
   return arcxe_sandbox_check && arcxe_sandbox_no_report &&
          arcxe_sandbox_check(getpid(), "file-read-data", 1 | *arcxe_sandbox_no_report, path) == 1;
}

/* A descriptor for a connection: a file this process may open, opened read only. /dev/null if it may (with
 * O_RDWR the open failed in a browser's GPU process: its sandbox lets it read /dev/null and not write it); else
 * this library's own file, which every process that has it loaded was allowed to open, since dyld opened it to
 * map it (WebKit's GPU process may not open /dev/null at all, and a card that had just been opened was "no card"
 * there). Nothing is ever read from or written to it, and nothing asks what file it is. */
static int
arcxe_descriptor(void)
{
   int fd = arcxe_sandbox_refuses_read("/dev/null") ? -1 : open("/dev/null", O_RDONLY | O_CLOEXEC);
   Dl_info self;

   if (fd < 0 && dladdr((const void *)&arcxe_descriptor, &self) && self.dli_fname)
      fd = open(self.dli_fname, O_RDONLY | O_CLOEXEC);
   return fd;
}

/* Does the driver take calls by number? Asked once, with the one call every version has. A driver before version 3
 * answers the selector ENOTTY; anything else that goes wrong leaves the question open for the next connection. */
static void
arcxe_learn_by_number(io_connect_t conn)
{
   if (atomic_load_explicit(&arcxe_by_number, memory_order_acquire))
      return;

   struct drm_arcxe_info info = { 0 };
   const uint64_t nr = ARCXE_NR(DRM_IOCTL_ARCXE_INFO);
   uint64_t err = 0;
   uint32_t nerr = 1;
   size_t out = sizeof(info);
   const kern_return_t kr = IOConnectCallMethod(conn, ARCXE_SEL_BY_NUMBER, &nr, 1, &info, sizeof(info), &err, &nerr,
                                                &info, &out);
   if (kr != KERN_SUCCESS || nerr < 1)
      return;
   if (!err && info.uapi_version >= 3)
      atomic_store_explicit(&arcxe_by_number, 1, memory_order_release);
   else if (err == ENOTTY)
      atomic_store_explicit(&arcxe_by_number, -1, memory_order_release);
}

int
intel_arcxe_open(const char *node)
{
   const size_t prefix = strlen(INTEL_ARCXE_NODE_PREFIX);
   unsigned long long id;
   char *end;

   if (!node || strncmp(node, INTEL_ARCXE_NODE_PREFIX, prefix) != 0) {
      errno = ENOENT;
      return -1;
   }
   errno = 0;
   id = strtoull(node + prefix, &end, 16);
   if (errno || end == node + prefix || *end) {
      errno = ENOENT;
      return -1;
   }

   /* IOServiceGetMatchingService consumes the dictionary */
   io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(id));
   if (!service) {
      errno = ENOENT;
      return -1;
   }

   /* The same user client can be opened in two places: on the ArcXe service itself, and on its accelerator child
    * while that is published (kexts/ArcXe/arcxe_metal.h). A sandbox that lets a process use a GPU at all names
    * the class IOAccelerator, never ArcXe: WindowServer's does, and so do the browsers' GPU processes
    * ("iokit-connection IOAccelerator"). So the accelerator is tried first, by every process, and the service
    * itself only when there is no accelerator or it says no. `id` stays the ArcXe entry's, which the device
    * description is read from. */
   io_connect_t conn = IO_OBJECT_NULL;
   kern_return_t kr = kIOReturnNotFound;
   io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ArcXeAccelerator"));
   if (accel) {
      io_registry_entry_t parent = IO_OBJECT_NULL;
      unsigned long long parent_id = 0;
      bool same = false;

      if (IORegistryEntryGetParentEntry(accel, kIOServicePlane, &parent) == KERN_SUCCESS) {
         same = IORegistryEntryGetRegistryEntryID(parent, &parent_id) == KERN_SUCCESS && parent_id == id;
         IOObjectRelease(parent);
      }
      if (same)
         kr = IOServiceOpen(accel, mach_task_self(), ARCXE_ACCEL_CLIENT_TYPE, &conn);
      IOObjectRelease(accel);
   }
   if (kr != KERN_SUCCESS) {
      conn = IO_OBJECT_NULL;
      kr = IOServiceOpen(service, mach_task_self(), ARCXE_USER_CLIENT_TYPE, &conn);
   }
   IOObjectRelease(service);
   if (kr != KERN_SUCCESS) {
      /* Only an administrator's process may open the device unless client-any-user=1; the kernel reports a
       * refused user client as "unsupported". When the driver is not serving it reports the same to root. */
      if (kr == kIOReturnNoMemory)
         errno = ENOMEM;
      else if (kr == kIOReturnNotPrivileged || (kr == kIOReturnUnsupported && geteuid() != 0))
         errno = EACCES;
      else
         errno = ENXIO;
      return -1;
   }

   arcxe_learn_by_number(conn);

   /* (the descriptor is a number to find the connection by and nothing is ever read from or written to it) */
   const int fd = arcxe_descriptor();
   if (fd < 0 || fd >= ARCXE_MAX_FD) {
      if (fd >= 0)
         close(fd);
      IOServiceClose(conn);
      errno = EMFILE;
      return -1;
   }
   arcxe_entry[fd] = id;
   atomic_store_explicit(&arcxe_conn[fd], conn, memory_order_release);
   return fd;
}

int
intel_arcxe_close(int fd)
{
   if (fd >= 0 && fd < ARCXE_MAX_FD) {
      const io_connect_t conn = (io_connect_t)atomic_exchange_explicit(&arcxe_conn[fd], 0, memory_order_acq_rel);

      if (conn) {
         arcxe_views_forget(fd);
         IOServiceClose(conn);
      }
   }
   /* last, so that the number cannot be handed out again while the table still names the old connection */
   return close(fd);
}

/* --- calls --------------------------------------------------------------------------------------------------- */

/* A no-copy Metal buffer may be backed by VM_PROT_READ memory (Core Animation does this in WindowServer). The
 * mapping must then be read-only on the GPU too, and IOMemoryDescriptor must wire it for a device that only reads. */
static bool
arcxe_range_read_only(uintptr_t pointer, uint64_t bytes)
{
   mach_vm_address_t at = pointer;

   if (!pointer || !bytes || bytes > UINT64_MAX - at)
      return false;
   const mach_vm_address_t end = at + bytes;
   while (at < end) {
      mach_vm_address_t base = at;
      mach_vm_size_t size = 0;
      struct vm_region_basic_info_64 info;
      mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
      mach_port_t object = MACH_PORT_NULL;
      const kern_return_t kr = mach_vm_region(mach_task_self(), &base, &size, VM_REGION_BASIC_INFO_64,
                                              (vm_region_info_t)&info, &count, &object);
      if (object != MACH_PORT_NULL)
         mach_port_deallocate(mach_task_self(), object);
      if (kr != KERN_SUCCESS || (info.protection & (VM_PROT_READ | VM_PROT_WRITE)) != VM_PROT_READ ||
          base > at || size < at - base || base + size <= at)
         return false;
      at = base + size;
   }
   return true;
}

static int
arcxe_call(io_connect_t conn, unsigned long request, void *arg)
{
   /* <sys/ioccom.h>: the size of the structure is part of the request, as on Linux */
   const size_t size = IOCPARM_LEN(request);
   uint64_t err = 0;
   uint32_t nerr = 1;
   size_t out = size;

   const uint64_t nr = ARCXE_NR(request);
   const kern_return_t kr =
      atomic_load_explicit(&arcxe_by_number, memory_order_acquire) > 0
         ? IOConnectCallMethod(conn, ARCXE_SEL_BY_NUMBER, &nr, 1, arg, size, &err, &nerr, arg, &out)
         : IOConnectCallMethod(conn, (uint32_t)nr, NULL, 0, arg, size, &err, &nerr, arg, &out);
   if (kr != KERN_SUCCESS) {
      /* the connection is gone (the driver was stopped, or the service terminated) or the call never arrived */
      errno = (kr == MACH_SEND_INVALID_DEST || kr == kIOReturnNotOpen || kr == kIOReturnNoDevice) ? ENODEV : EIO;
      return -1;
   }
   if (nerr < 1) {
      errno = EIO;
      return -1;
   }
   if (err) {
      if (request == DRM_IOCTL_XE_VM_BIND) {
         const struct drm_xe_vm_bind *bind = arg;
         os_log_error(OS_LOG_DEFAULT, "ArcXe ANV: VM_BIND failed with errno %d (%u operations, exec queue %u)",
                      (int)err, bind->num_binds, bind->exec_queue_id);
      }
      errno = (int)err;
      return -1;
   }
   return 0;
}

/*
 * An absolute time on Mesa's clock as the same moment on the driver's. Zero and negative values (do not wait) and
 * INT64_MAX (wait for ever) mean the same on both.
 */
static int64_t
arcxe_abs_time(int64_t t)
{
   if (t <= 0 || t == INT64_MAX)
      return t;

   const int64_t mesa_now = (int64_t)clock_gettime_nsec_np(INTEL_ARCXE_MESA_CLOCK);
   const int64_t left = t > mesa_now ? t - mesa_now : 0;
   const int64_t driver_now = (int64_t)clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

   return left > INT64_MAX - driver_now ? INT64_MAX : driver_now + left;
}

/* DRM_XE_DEVICE_QUERY_ENGINE_CYCLES: asked on the driver's clock, answered on the clock the caller named. */
static int
arcxe_engine_cycles(io_connect_t conn, unsigned long request, struct drm_xe_device_query *query)
{
   struct drm_xe_query_engine_cycles *cycles = (struct drm_xe_query_engine_cycles *)(uintptr_t)query->data;
   const __s32 asked = cycles->clockid;

   cycles->clockid = ARCXE_CLOCK_ID;
   const int ret = arcxe_call(conn, request, query);
   const int err = errno;
   cycles->clockid = asked;
   if (ret) {
      errno = err;
      return ret;
   }

   /* how far the clock that was asked for is ahead of the driver's, read between two looks at the driver's */
   const uint64_t before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
   const uint64_t there = clock_gettime_nsec_np((clockid_t)asked);
   const uint64_t after = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

   if (!there) {
      errno = EINVAL;           /* not a clock of this system, as the driver on Linux would say */
      return -1;
   }
   cycles->cpu_timestamp += there - (before + (after - before) / 2);
   return 0;
}

int
intel_arcxe_ioctl(int fd, unsigned long request, void *arg)
{
   const io_connect_t conn = arcxe_conn_of(fd);

   if (!conn) {
      errno = EBADF;
      return -1;
   }

   if (request == DRM_IOCTL_XE_VM_BIND) {
      const struct drm_xe_vm_bind *bind = arg;
      struct drm_xe_vm_bind copy = *bind;
      struct drm_xe_vm_bind_op *ops = NULL;
      bool changed = false;

      if (copy.num_binds > 1) {
         const size_t ops_bytes = (size_t)copy.num_binds * sizeof(*ops);
         if (ops_bytes / copy.num_binds != sizeof(*ops)) {
            errno = ENOMEM;
            return -1;
         }
         ops = malloc(ops_bytes);
         if (!ops) {
            errno = ENOMEM;
            return -1;
         }
         memcpy(ops, (const void *)(uintptr_t)copy.vector_of_binds, ops_bytes);
         copy.vector_of_binds = (uintptr_t)ops;
      }
      for (uint32_t i = 0; i < copy.num_binds; i++) {
         struct drm_xe_vm_bind_op *op = copy.num_binds == 1 ? &copy.bind : &ops[i];

         if (op->op == DRM_XE_VM_BIND_OP_MAP_USERPTR && !(op->flags & DRM_XE_VM_BIND_FLAG_READONLY) &&
             arcxe_range_read_only((uintptr_t)op->userptr, op->range)) {
            op->flags |= DRM_XE_VM_BIND_FLAG_READONLY;
            changed = true;
         }
      }
      const int ret = arcxe_call(conn, request, changed ? &copy : arg);
      free(ops);
      return ret;
   }

   /* The structures of the waits are copied, so that a call that is made again (EAGAIN) converts the caller's
    * time again and not a converted one. */
   if (request == DRM_IOCTL_SYNCOBJ_WAIT) {
      struct drm_syncobj_wait *wait = arg, copy = *wait;

      copy.timeout_nsec = arcxe_abs_time(wait->timeout_nsec);
      const int ret = arcxe_call(conn, request, &copy);
      wait->first_signaled = copy.first_signaled;
      return ret;
   }
   if (request == DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT) {
      struct drm_syncobj_timeline_wait *wait = arg, copy = *wait;

      copy.timeout_nsec = arcxe_abs_time(wait->timeout_nsec);
      const int ret = arcxe_call(conn, request, &copy);
      wait->first_signaled = copy.first_signaled;
      return ret;
   }
   if (request == DRM_IOCTL_XE_DEVICE_QUERY) {
      struct drm_xe_device_query *query = arg;

      if (query->query == DRM_XE_DEVICE_QUERY_ENGINE_CYCLES && query->data &&
          query->size == sizeof(struct drm_xe_query_engine_cycles) &&
          ((struct drm_xe_query_engine_cycles *)(uintptr_t)query->data)->clockid != ARCXE_CLOCK_ID)
         return arcxe_engine_cycles(conn, request, query);
   }
   if (request == DRM_IOCTL_GEM_CLOSE) {
      const uint32_t handle = ((const struct drm_gem_close *)arg)->handle;
      int ret;

      arcxe_views_flush_idle_handle(fd, handle);
      ret = arcxe_call(conn, request, arg);
      if (!ret)
         arcxe_views_handle_closed(fd, handle);
      return ret;
   }
   return arcxe_call(conn, request, arg);
}

/* A call that is made again while the driver says "not yet", as intel_ioctl() and drmIoctl() do. */
static int
arcxe_ioctl_retry(int fd, unsigned long request, void *arg)
{
   int ret;

   do {
      ret = intel_arcxe_ioctl(fd, request, arg);
   } while (ret == -1 && (errno == EINTR || errno == EAGAIN));
   return ret;
}

/* --- mapping buffers ----------------------------------------------------------------------------------------- */

void *
intel_arcxe_bo_mmap(int fd, uint32_t handle, uint64_t offset, uint64_t size)
{
   const unsigned bucket = arcxe_view_bucket(fd, handle);
   struct arcxe_view *view;
   void *ptr = MAP_FAILED;
   int err = 0;

   for (int attempt = 0; attempt < 2; attempt++) {
      pthread_mutex_lock(&arcxe_view_lock);
      for (view = arcxe_views[bucket]; view; view = view->next) {
         if (view->fd == fd && view->handle == handle && !view->closed)
            break;
      }
      if (!view) {
         struct drm_arcxe_gem_mmap map = { .handle = handle };

         view = calloc(1, sizeof(*view));
         if (!view) {
            err = ENOMEM;
         } else if (arcxe_ioctl_retry(fd, DRM_IOCTL_ARCXE_GEM_MMAP, &map)) {
            err = errno;
            free(view);
            view = NULL;
            if (!attempt && (err == ENOMEM || err == ENOSPC) && arcxe_idle_head) {
               int fds[ARCXE_IDLE_MAX_COUNT];
               uint64_t addrs[ARCXE_IDLE_MAX_COUNT];
               const unsigned nev = arcxe_idle_evict_collect(true, fds, addrs, ARCXE_IDLE_MAX_COUNT);

               pthread_mutex_unlock(&arcxe_view_lock);
               arcxe_unmap_batch(fds, addrs, nev);
               continue;
            }
         } else {
            view->fd = fd;
            view->handle = handle;
            view->base = map.addr;
            view->size = map.size;
            view->next = arcxe_views[bucket];
            arcxe_views[bucket] = view;
         }
      }
      if (view) {
         if (view->on_idle)
            arcxe_idle_remove(view);
         if (offset > view->size || size > view->size - offset) {
            uint64_t unmap_addr = 0;
            bool do_unmap = false;

            err = EINVAL;
            if (!view->refs) {
               arcxe_view_unlink(view);
               unmap_addr = view->base;
               do_unmap = true;
               free(view);
            }
            pthread_mutex_unlock(&arcxe_view_lock);
            if (do_unmap) {
               struct drm_arcxe_gem_munmap unmap = { .addr = unmap_addr };

               arcxe_ioctl_retry(fd, DRM_IOCTL_ARCXE_GEM_MUNMAP, &unmap);
            }
            errno = err;
            return MAP_FAILED;
         }
         view->refs++;
         ptr = (void *)(uintptr_t)(view->base + offset);
      }
      pthread_mutex_unlock(&arcxe_view_lock);
      break;
   }
   if (ptr == MAP_FAILED)
      errno = err;
   return ptr;
}

int
intel_arcxe_bo_munmap(int fd, uint32_t handle, void *ptr)
{
   const uint64_t addr = (uint64_t)(uintptr_t)ptr;
   struct arcxe_view **link, *view;
   int ev_fds[32];
   uint64_t ev_addrs[32];
   unsigned nev = 0;
   int ret = 0;

   pthread_mutex_lock(&arcxe_view_lock);
   for (link = &arcxe_views[arcxe_view_bucket(fd, handle)]; *link; link = &(*link)->next) {
      view = *link;
      if (view->fd == fd && view->handle == handle && addr >= view->base && addr - view->base < view->size)
         break;
   }
   view = *link;
   if (!view) {
      pthread_mutex_unlock(&arcxe_view_lock);
      errno = ENOENT;
      return -1;
   }
   if (--view->refs == 0) {
      if (view->closed || view->size > ARCXE_IDLE_MAX_VIEW) {
         *link = view->next;
         ev_fds[0] = fd;
         ev_addrs[0] = view->base;
         nev = 1;
         free(view);
      } else {
         arcxe_idle_push_tail(view);
         nev = arcxe_idle_evict_collect(false, ev_fds, ev_addrs, 32);
      }
   }
   pthread_mutex_unlock(&arcxe_view_lock);
   if (nev)
      arcxe_unmap_batch(ev_fds, ev_addrs, nev);
   return ret;
}
