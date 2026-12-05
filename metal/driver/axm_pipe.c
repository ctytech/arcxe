/* SPDX-License-Identifier: MIT */
/* The driver's marks for the kext's display pipe: axm_pipe.h says what and why. */
#include "axm_pipe.h"

#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "axm_vk.h"                     /* axm_error */
#include "arcxe_metal.h"                /* ARCXE_ACCEL_CLIENT_TYPE: the driver's user client on the accelerator */
#include "arcxe_pipe.h"                 /* ARCXE_DOOR_MARK, ARCXE_DOOR_SCANOUT, and ARCXE_PIPE_MARK_*: a mark's answer */

/* kexts/ArcXe/arcxe_uapi.h's ARCXE_USER_CLIENT_TYPE: the same client on the ArcXe service. (That header pulls in
 * Linux's xe_drm.h, which this driver is not built with.) */
#define AXM_ARCXE_USER_CLIENT_TYPE  0x41584531u

static struct {
    io_service_t service;           /* the ArcXe service, or in WindowServer its accelerator */
    uint32_t type;                  /* the client type to open on it */
    io_connect_t connect;           /* the connection the marks go through; 0 until the first mark */
    os_unfair_lock lock;
    _Atomic bool on;
    _Atomic bool flips;             /* the kext shows frames where they were drawn, and this process's are the pipe's */
} pipe_marks = { .lock = OS_UNFAIR_LOCK_INIT };

/* what the kext's config says the desktop's compositor is told of GPU families (axm_pipe.h); 0: nothing */
static _Atomic int pipe_desktop_family;

void axm_pipe_setup(void)
{
    const char *off = getenv("ARCXE_METAL_PIPE_MARKS");
    io_service_t service;
    CFTypeRef state;
    bool allowed = false, flips = false;
    uint32_t type = AXM_ARCXE_USER_CLIENT_TYPE;
    const char *process = getprogname();
    const bool compositor = process && !strcmp(process, "WindowServer");

    if (atomic_load(&pipe_marks.on) || (off && off[0] == '0' && !off[1]))
        return;
    /* The pipe copies what its own client presents: WindowServer's frames, or a test program's that plays its
     * part as root. No surface of an ordinary user's program goes to the pipe (WindowServer composites those
     * into its frames), so such a program sends no marks: each would be a call into the kernel for nothing, and
     * in a sandbox the connection for them is refused in the first place. Nor does it read the pipe's state:
     * WebKit's GPU process may read only the registry properties its profile names, and every read of another is
     * a refusal in the system log. */
    if (!compositor && geteuid() != 0)
        return;
    service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ArcXe"));
    if (!service)
        return;
    state = IORegistryEntryCreateCFProperty(service, CFSTR("ArcXePipe"), kCFAllocatorDefault, 0);
    if (state && CFGetTypeID(state) == CFDictionaryGetTypeID()) {
        /* MarksAllowed: the test's pipe or the boot session's; ClientsAllowed alone from older kexts */
        CFTypeRef marks = CFDictionaryGetValue(state, CFSTR("MarksAllowed"));
        /* (config desktop-family=: the GPU family the desktop's compositor is told; a kext before 0.29.0 names none) */
        CFTypeRef family = CFDictionaryGetValue(state, CFSTR("DesktopFamily"));
        int32_t told = 0;

        if (compositor && family && CFGetTypeID(family) == CFNumberGetTypeID() &&
            CFNumberGetValue((CFNumberRef)family, kCFNumberSInt32Type, &told) && told >= 1 && told <= 3)
            atomic_store(&pipe_desktop_family, told);
        allowed = marks ? marks == kCFBooleanTrue : CFDictionaryGetValue(state, CFSTR("ClientsAllowed")) == kCFBooleanTrue;
        /* (config display-flip=1) */
        flips = CFDictionaryGetValue(state, CFSTR("FlipConfigured")) == kCFBooleanTrue;
    }
    if (state)
        CFRelease(state);
    if (allowed && compositor) {
        /* WindowServer's sandbox refuses a client of the bare ArcXe service, after the kernel has made it (the system log:
         * "deny(1) iokit-open-user-client ArcXeUserClient"). Open the same client on the accelerator child, as the
         * ANV layer does (anv/arcxe/intel_arcxe.c). */
        io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ArcXeAccelerator"));
        io_registry_entry_t parent = IO_OBJECT_NULL;
        uint64_t parent_id = 0, service_id = 0;
        bool same = false;

        if (accel && IORegistryEntryGetParentEntry(accel, kIOServicePlane, &parent) == KERN_SUCCESS) {
            same = IORegistryEntryGetRegistryEntryID(parent, &parent_id) == KERN_SUCCESS &&
                   IORegistryEntryGetRegistryEntryID(service, &service_id) == KERN_SUCCESS && parent_id == service_id;
            IOObjectRelease(parent);
        }
        if (same) {
            IOObjectRelease(service);
            service = accel;
            type = ARCXE_ACCEL_CLIENT_TYPE;
        } else {
            if (accel)
                IOObjectRelease(accel);
            allowed = false;            /* no marks rather than a connection the sandbox refuses */
        }
    }
    {
        /* frames are flipped only for the process whose frames the pipe shows: the compositor */
        const char *scan = getenv("ARCXE_METAL_SCANOUT");

        if (!compositor || (scan && scan[0] == '0' && !scan[1]))
            flips = false;
    }
    os_unfair_lock_lock(&pipe_marks.lock);
    if (allowed && !pipe_marks.service) {
        pipe_marks.service = service;
        pipe_marks.type = type;
        service = IO_OBJECT_NULL;
        atomic_store(&pipe_marks.on, true);
        atomic_store(&pipe_marks.flips, flips);
    }
    os_unfair_lock_unlock(&pipe_marks.lock);
    if (service)
        IOObjectRelease(service);
}

int axm_pipe_desktop_family(void)
{
    return atomic_load(&pipe_desktop_family);
}

bool axm_pipe_on(void)
{
    return atomic_load(&pipe_marks.on);
}

void axm_pipe_mark(uint32_t surface_id, bool busy)
{
    uint64_t in[2] = { surface_id, busy }, err = 0;
    uint32_t outs = 1;
    io_connect_t connect;
    kern_return_t kr = KERN_SUCCESS;

    if (!surface_id || !atomic_load(&pipe_marks.on))
        return;
    os_unfair_lock_lock(&pipe_marks.lock);
    if (!pipe_marks.connect)
        kr = IOServiceOpen(pipe_marks.service, mach_task_self(), pipe_marks.type, &pipe_marks.connect);
    connect = pipe_marks.connect;
    os_unfair_lock_unlock(&pipe_marks.lock);
    if (kr == KERN_SUCCESS)
        kr = IOConnectCallScalarMethod(connect, ARCXE_DOOR_MARK, in, 2, &err, &outs);
    /* a kext that does not take marks (the pipe went with a new bring-up, an older kext): no more of them */
    if (kr != KERN_SUCCESS)
        atomic_store(&pipe_marks.on, false);
}

bool axm_pipe_flips(void)
{
    return atomic_load(&pipe_marks.on) && atomic_load(&pipe_marks.flips);
}

/* the connection the marks go through, opened at the first call */
static kern_return_t pipe_connect(io_connect_t *connect)
{
    kern_return_t kr = KERN_SUCCESS;

    os_unfair_lock_lock(&pipe_marks.lock);
    if (!pipe_marks.connect)
        kr = IOServiceOpen(pipe_marks.service, mach_task_self(), pipe_marks.type, &pipe_marks.connect);
    *connect = pipe_marks.connect;
    os_unfair_lock_unlock(&pipe_marks.lock);
    return kr;
}

int axm_pipe_mark_ask(uint32_t surface_id)
{
    uint64_t in[2] = { surface_id, 1 }, out[2] = { 0, 0 };
    uint32_t outs = 2;
    io_connect_t connect;
    kern_return_t kr;

    if (!surface_id || !atomic_load(&pipe_marks.on))
        return AXM_PIPE_COPY;
    if (!atomic_load(&pipe_marks.flips)) {
        axm_pipe_mark(surface_id, true);
        return AXM_PIPE_COPY;
    }
    kr = pipe_connect(&connect);
    if (kr == KERN_SUCCESS)
        kr = IOConnectCallScalarMethod(connect, ARCXE_DOOR_MARK, in, 2, out, &outs);
    if (kr != KERN_SUCCESS) {
        axm_error("the display pipe took no mark that asks what it will do with a surface (%#x): no more marks", kr);
        atomic_store(&pipe_marks.on, false);
        atomic_store(&pipe_marks.flips, false);
        return AXM_PIPE_COPY;
    }
    /* (a kext that answers with one number knows nothing of flips) */
    if (outs < 2 || out[0])
        return AXM_PIPE_COPY;
    return out[1] == ARCXE_PIPE_MARK_FLIP ? AXM_PIPE_FLIP :
           out[1] == ARCXE_PIPE_MARK_WANTED ? AXM_PIPE_WANTED : AXM_PIPE_COPY;
}

int axm_pipe_scanout(uint32_t surface_id, uint64_t address, uint32_t width, uint32_t height, uint32_t row_bytes)
{
    uint64_t in[5] = { surface_id, address, width, height, row_bytes }, err = 0;
    uint32_t outs = 1;
    io_connect_t connect;
    kern_return_t kr;

    if (!surface_id || !atomic_load(&pipe_marks.flips))
        return 19;                                              /* ENODEV */
    kr = pipe_connect(&connect);
    if (kr == KERN_SUCCESS)
        kr = IOConnectCallScalarMethod(connect, ARCXE_DOOR_SCANOUT, in, 5, &err, &outs);
    if (kr != KERN_SUCCESS) {
        /* a kext that has no such call (an older one), or the pipe went: no flips from here on */
        axm_error("the display pipe was not to be told where surface %#x's frame is (%#x): frames are copied from here on",
                  surface_id, kr);
        atomic_store(&pipe_marks.flips, false);
        return 19;
    }
    return (int)err;
}
