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

/* kexts/ArcXe/arcxe_uapi.h, arcxe_metal.h and arcxe_pipe.h: the driver's user client (on the ArcXe service, and
 * the same client on its accelerator), and the selector of its door for marks */
#define AXM_ARCXE_USER_CLIENT_TYPE  0x41584531u
#define AXM_ARCXE_ACCEL_CLIENT_TYPE 0x41584532u
#define AXM_ARCXE_DOOR_MARK         0x41580011u

static struct {
    io_service_t service;           /* the ArcXe service, or in WindowServer its accelerator */
    uint32_t type;                  /* the client type to open on it */
    io_connect_t connect;           /* the connection the marks go through; 0 until the first mark */
    os_unfair_lock lock;
    _Atomic bool on;
} pipe_marks = { .lock = OS_UNFAIR_LOCK_INIT };

void axm_pipe_setup(void)
{
    const char *off = getenv("ARCXE_METAL_PIPE_MARKS");
    io_service_t service;
    CFTypeRef state;
    bool allowed = false;

    if (atomic_load(&pipe_marks.on) || (off && off[0] == '0' && !off[1]))
        return;
    service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ArcXe"));
    if (!service)
        return;
    state = IORegistryEntryCreateCFProperty(service, CFSTR("ArcXePipe"), kCFAllocatorDefault, 0);
    if (state && CFGetTypeID(state) == CFDictionaryGetTypeID()) {
        /* MarksAllowed: the test's pipe or the boot session's (0.14.0); ClientsAllowed alone from older kexts */
        CFTypeRef marks = CFDictionaryGetValue(state, CFSTR("MarksAllowed"));
        allowed = marks ? marks == kCFBooleanTrue : CFDictionaryGetValue(state, CFSTR("ClientsAllowed")) == kCFBooleanTrue;
    }
    if (state)
        CFRelease(state);
    uint32_t type = AXM_ARCXE_USER_CLIENT_TYPE;
    const char *process = getprogname();
    const bool compositor = process && !strcmp(process, "WindowServer");
    /* The pipe copies what its own client presents: WindowServer's frames, or a test program's that plays its
     * part as root. No surface of an ordinary user's program goes to the pipe (WindowServer composites those
     * into its frames), so such a program sends no marks: each would be a call into the kernel for nothing, and
     * in a sandbox the connection for them is refused in the first place. */
    if (!compositor && geteuid() != 0)
        allowed = false;
    if (allowed && compositor) {
        /* WindowServer's sandbox refuses a client of the bare ArcXe service, after the kernel has made it (0.13.1:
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
            type = AXM_ARCXE_ACCEL_CLIENT_TYPE;
        } else {
            if (accel)
                IOObjectRelease(accel);
            allowed = false;            /* no marks rather than a connection the sandbox refuses */
        }
    }
    os_unfair_lock_lock(&pipe_marks.lock);
    if (allowed && !pipe_marks.service) {
        pipe_marks.service = service;
        pipe_marks.type = type;
        service = IO_OBJECT_NULL;
        atomic_store(&pipe_marks.on, true);
    }
    os_unfair_lock_unlock(&pipe_marks.lock);
    if (service)
        IOObjectRelease(service);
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
        kr = IOConnectCallScalarMethod(connect, AXM_ARCXE_DOOR_MARK, in, 2, &err, &outs);
    /* a kext that does not take marks (the pipe went with a new bring-up, an older kext): no more of them */
    if (kr != KERN_SUCCESS)
        atomic_store(&pipe_marks.on, false);
}
