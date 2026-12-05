/* SPDX-License-Identifier: MIT */
/*
 * ArcXeMTLDriver.bundle's own binary: the class Metal's loader asks for (MetalPluginClassName of the ArcXe
 * accelerator service, kexts/ArcXe/arcxe_metal.h), and nothing of the driver itself.
 *
 * Metal loads this into every process that uses Metal while the service is in the registry, checks that the
 * class is a subclass of its own _MTLDevice, and sends it alloc and initWithAcceleratorPort:. Most of those
 * processes are not to get a device (arcxe_mtl_gate.h), so this binary is small and does nothing when it is
 * loaded; the driver (libarcxe_metal.dylib, with Mesa's Vulkan driver beside it) is loaded only for a process
 * that gets one.
 *
 * What Metal does with the answer (read from Metal of macOS 26.6.1, docs/HOW-IT-WORKS.md section 9): it keeps
 * its record of the service whether a device came or not, asks this class once for each service that is
 * published, never again for the same one, and lets the record go when the service is taken away. A nil is
 * "this driver has no device for this process", and nothing of Metal's minds it.
 *
 * Since the bundle may be inside any process, WindowServer among them, the refusal is kept to this: no file is
 * touched for a process the name or the environment decides; the list is opened without blocking and read only
 * if it is root's own regular file (arcxe_mtl_gate_file.h); nothing is written but one line in the system log,
 * which is the gate's record of who asked and what it answered; no lock is taken, nothing is thrown, and no
 * other library is loaded before the answer is yes.
 *
 * Two things are as they are because of what _MTLDevice does (macOS 26.6.1):
 *   - its dealloc crashes on an object that was never initialised (dispatch_release of a queue that is not
 *     there). So "no device" must not be an allocated, uninitialised _MTLDevice that is released: alloc hands
 *     out a small object of another class instead, and that one decides;
 *   - its initWithAcceleratorPort: is "does not recognise the selector": a driver has to have its own.
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <mach/mach.h>
#import <objc/runtime.h>
#import <os/log.h>

#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include "arcxe_metal.h"
#include "arcxe_mtl_gate.h"
#include "arcxe_mtl_gate_file.h"

@interface _MTLDevice : NSObject
@end

/* The class Metal is told of. No object of it is ever made. */
@interface ArcXeMTLDevice : _MTLDevice
@end

/* What its alloc hands out: it answers initWithAcceleratorPort: with the driver's device, or with nil. */
@interface ArcXeMTLGate : NSObject
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end

/* Does the string property name start with prefix? */
static bool gate_string_starts(io_registry_entry_t entry, CFStringRef name, const char *prefix)
{
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, name, kCFAllocatorDefault, 0);
    char text[64] = "";
    bool starts = false;

    if (value && CFGetTypeID(value) == CFStringGetTypeID() &&
        CFStringGetCString((CFStringRef)value, text, sizeof(text), kCFStringEncodingUTF8))
        starts = !strncmp(text, prefix, strlen(prefix));
    if (value)
        CFRelease(value);
    return starts;
}

/* A boot service is deliberately published before the card's long bring-up (about 20 s of settling at boot).
 * WindowServer asks Metal only once, so its one-shot device waits for ArcXeServing on the parent service, and for
 * ArcXePipeReady when the boot session has a display pipe: at most about forty seconds, and not at all once the
 * kernel says it cannot come (the session's pipe failed or was withdrawn; the bring-up ended without serving). */
static bool gate_wait_for_card(mach_port_t port, const char **why)
{
    io_registry_entry_t parent = IO_OBJECT_NULL;
    bool ready = false, hopeless = false;

    *why = "no parent service";
    if (!port || IORegistryEntryGetParentEntry(port, kIOServicePlane, &parent) != KERN_SUCCESS)
        return false;
    CFTypeRef expected = IORegistryEntryCreateCFProperty(parent, CFSTR("ArcXePipeExpected"), kCFAllocatorDefault, 0);
    const bool pipeExpected = expected == kCFBooleanTrue;
    if (expected)
        CFRelease(expected);
    *why = "the card was not ready in time";
    for (unsigned int i = 0; i < 4000 && !ready && !hopeless; i++) {
        /* ArcXeBringUpEnded before ArcXeServing: the kernel sets ArcXeServing first and ArcXeBringUpEnded last,
         * so an end read here makes the ArcXeServing read after it final. Read the other way round,
         * a bring-up that ended between the two reads looked like one that ended without serving: WindowServer was
         * refused its device the moment the card came (a boot of 2026-12-02), and CoreDisplay then aborted on the
         * AGDC object it had already opened. */
        CFTypeRef ended = IORegistryEntryCreateCFProperty(parent, CFSTR("ArcXeBringUpEnded"), kCFAllocatorDefault, 0);
        CFTypeRef serving = IORegistryEntryCreateCFProperty(parent, CFSTR("ArcXeServing"), kCFAllocatorDefault, 0);
        CFTypeRef pipe = pipeExpected ?
            IORegistryEntryCreateCFProperty(parent, CFSTR("ArcXePipeReady"), kCFAllocatorDefault, 0) : NULL;

        ready = serving == kCFBooleanTrue && (!pipeExpected || pipe == kCFBooleanTrue);
        if (!ready && pipeExpected && (gate_string_starts(parent, CFSTR("ArcXePipeState"), "failed") ||
                                       gate_string_starts(parent, CFSTR("ArcXePipeState"), "withdrawn"))) {
            hopeless = true;
            *why = "the boot session's display pipe failed";
        } else if (!ready && serving != kCFBooleanTrue && ended == kCFBooleanTrue) {
            hopeless = true;
            *why = "the bring-up ended without serving";
        }
        if (ended)
            CFRelease(ended);
        if (serving)
            CFRelease(serving);
        if (pipe)
            CFRelease(pipe);
        if (!ready && !hopeless)
            usleep(10000);
    }
    IOObjectRelease(parent);
    if (ready)
        *why = "";
    return ready;
}

/* Ask the kernel to consume WindowServer's in-kernel one-shot grant. Opening this accelerator client is also
 * the proof that the process may use the card; no state file is read or written in WindowServer. */
static io_connect_t g_windowserver_grant;       // kept for WindowServer's life: its close withdraws a boot pipe

static bool gate_claim_windowserver(mach_port_t port, int *error)
{
    io_connect_t connection = IO_OBJECT_NULL;
    uint64_t answer = 0;
    uint32_t count = 1;
    kern_return_t kr;

    *error = 0;
    kr = IOServiceOpen(port, mach_task_self(), ARCXE_ACCEL_CLIENT_TYPE, &connection);
    if (kr == KERN_SUCCESS)
        kr = IOConnectCallScalarMethod(connection, ARCXE_DOOR_WS_ONCE, NULL, 0, &answer, &count);
    const bool ok = kr == KERN_SUCCESS && count == 1 && answer == 0;
    if (ok && !g_windowserver_grant) {
        g_windowserver_grant = connection;
        connection = IO_OBJECT_NULL;
    }
    if (connection != IO_OBJECT_NULL)
        IOServiceClose(connection);
    if (kr == KERN_SUCCESS && count != 1)
        kr = kIOReturnUnsupported;
    *error = kr == KERN_SUCCESS && answer ? (int)answer : (int)kr;
    return ok;
}

/*
 * A file of the bundle this binary is in, by its path from Contents/MacOS: is it there, and is it code this
 * process may load (a regular file of root's or of this user's that nobody else can write)?
 */
enum gate_file { GATE_FILE_ABSENT, GATE_FILE_REFUSED, GATE_FILE_OK };

static enum gate_file gate_bundle_file(const char *from_macos, char path[PATH_MAX])
{
    struct stat st;
    Dl_info info;
    char *slash;

    path[0] = 0;
    if (!dladdr((const void *)&gate_bundle_file, &info) || !info.dli_fname ||
        strlen(info.dli_fname) + strlen(from_macos) + 1 > PATH_MAX)
        return GATE_FILE_ABSENT;
    strlcpy(path, info.dli_fname, PATH_MAX);
    if (!(slash = strrchr(path, '/')))
        return GATE_FILE_ABSENT;
    strlcpy(slash, from_macos, PATH_MAX - (size_t)(slash - path));
    if (stat(path, &st))
        return GATE_FILE_ABSENT;
    return arcxe_gate_code_ok(S_ISREG(st.st_mode), st.st_uid, st.st_mode & 07777, geteuid()) ? GATE_FILE_OK : GATE_FILE_REFUSED;
}

/* The driver: Contents/Resources/libarcxe_metal.dylib of the bundle this binary is in. */
static Class gate_load_driver(void)
{
    char path[PATH_MAX];

    if (gate_bundle_file("/../Resources/libarcxe_metal.dylib", path) != GATE_FILE_OK) {
        os_log_error(OS_LOG_DEFAULT, "ArcXeMTL: %{public}s is not loaded: it must be there, a file of root's or of "
                     "this user's, and nobody else may be able to write it", path);
        return Nil;
    }
    if (!dlopen(path, RTLD_NOW | RTLD_LOCAL)) {
        os_log_error(OS_LOG_DEFAULT, "ArcXeMTL: %{public}s", dlerror());
        return Nil;
    }
    return objc_getClass("AXMDevice");
}

/*
 * The card's video decoder and encoder, for a process that got a device, if the bundle was built with them
 * (Contents/Resources/ArcXeVideo.bundle; build/build_metal.sh VIDEO=). Nothing of Metal's: VideoToolbox takes a
 * decoder or encoder that is not Apple's only from the process itself, and this bundle is what of ArcXe is in
 * the process. All that is loaded here is the few lines that tell VideoToolbox, once VideoToolbox is in the
 * process (video/ArcXeVideoRegister.c); the rest follows when the process decodes or encodes video. A file named
 * ARCXE_VIDEO_OFF_PATH switches it off for the whole machine.
 */
static void gate_load_video(void)
{
    char path[PATH_MAX];

    if (!access(ARCXE_VIDEO_OFF_PATH, F_OK))
        return;

    switch (gate_bundle_file("/../Resources/ArcXeVideo.bundle/Contents/MacOS/ArcXeVideoRegister", path)) {
    case GATE_FILE_ABSENT:
        return;
    case GATE_FILE_REFUSED:
        os_log_error(OS_LOG_DEFAULT, "ArcXeMTL: %{public}s is not loaded: it must be a file of root's or of this "
                     "user's, and nobody else may be able to write it", path);
        return;
    case GATE_FILE_OK:
        if (!dlopen(path, RTLD_NOW | RTLD_LOCAL))
            os_log_error(OS_LOG_DEFAULT, "ArcXeMTL: %{public}s", dlerror());
        return;
    }
}

@implementation ArcXeMTLGate

- (id)initWithAcceleratorPort:(mach_port_t)port
{
    const char *name = getprogname();
    enum arcxe_gate_answer answer;
    Class driver;

    if (name && !strcmp(name, "WindowServer")) {
        int claimError = 0, environmentError = 0;
        const char *notReady = "";
        const bool ready = gate_wait_for_card(port, &notReady);
        const bool once = ready ? gate_claim_windowserver(port, &claimError) : false;

        if (once && setenv(ARCXE_MTL_HEADLESS_ENV, "0", 1))
            environmentError = errno;
        answer = once && !environmentError ? ARCXE_GATE_WINDOWSERVER_ONCE : ARCXE_GATE_WINDOWSERVER;
        os_log(OS_LOG_DEFAULT, "ArcXeMTL gate: %{public}s (%d): %{public}s (claim error %#x, card ready %d%{public}s%{public}s, "
               "environment error %d)", name, getpid(), arcxe_gate_words(answer), claimError, ready,
               notReady[0] ? ": " : "", notReady, environmentError);
    } else if (arcxe_gate_early(name, getenv(ARCXE_MTL_ENV), &answer)) {
        /* decided without the list: no file is touched when the name or environment decides */
        os_log(OS_LOG_DEFAULT, "ArcXeMTL gate: %{public}s (%d): %{public}s", name ? name : "", getpid(), arcxe_gate_words(answer));
    } else {
        char list[16384];
        size_t len = 0;
        int err = 0;
        const enum arcxe_gate_list_state state = arcxe_gate_read_list(ARCXE_MTL_ALLOW_PATH, 0, list, sizeof(list), &len, &err);

        /* (a list that was not read to its end is not believed: what takes this process off may stand in the rest) */
        if (state != ARCXE_GATE_LIST_READ)
            len = 0;
        answer = arcxe_gate_decide(name, NULL, len ? list : NULL, len);
        os_log(OS_LOG_DEFAULT, "ArcXeMTL gate: %{public}s (%d): %{public}s (%{public}s, errno %d)", name, getpid(),
               arcxe_gate_words(answer), arcxe_gate_list_words(state), err);
    }
    if (!arcxe_gate_yes(answer))
        return nil;
    /* A program the list gives a device is not ours and was not written for a driver that refuses a shader: the driver is
     * told to answer a pipeline state it cannot make with one that draws nothing (metal/driver/AXMLibrary.m,
     * axm_lenient). Not if the program's environment already says either way. */
    if (arcxe_gate_by_list(answer))
        setenv(ARCXE_MTL_LENIENT_ENV, "1", 0);
    driver = gate_load_driver();
    if (!driver)
        return nil;
    id device = [[driver alloc] initWithAcceleratorPort:port];
    if (device && answer != ARCXE_GATE_WINDOWSERVER_ONCE && answer != ARCXE_GATE_WINDOWSERVER)
        gate_load_video();
    return device;
}

@end

@implementation ArcXeMTLDevice

+ (instancetype)alloc { return (id)[ArcXeMTLGate alloc]; }
+ (instancetype)allocWithZone:(NSZone *)zone { return (id)[ArcXeMTLGate allocWithZone:zone]; }

@end
