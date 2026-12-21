/* SPDX-License-Identifier: MIT */
/* The device. See AXMDriver.h. */
#import "AXMDriver.h"
#import "axm_translate.h"
#import "axm_pipe.h"
#import "../arcxe_mtl_gate.h"
#import "axm_shaders_spv.h"

#import <IOKit/IOKitLib.h>
#import <objc/message.h>
#import <objc/runtime.h>
#import <os/log.h>

#include <dlfcn.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>

NSString *const AXMErrorDomain = @"ArcXeMTLDriver";

/* --- log, errors, and what an absent method does ------------------------------------------------------------- */

static bool axm_verbose(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("ARCXE_METAL_LOG");

        on = e && e[0] == '1' && !e[1];
    }
    return on == 1;
}

void axm_log(const char *fmt, ...)
{
    char line[512];
    va_list ap;

    if (!axm_verbose())
        return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(stderr, "ArcXeMTL: %s\n", line);
}

/* ARCXE_METAL_TRACE=1: a line for every pass, draw, dispatch and copy a program asks for (what one of Apple's
 * frameworks does with the device is read from it). */
bool axm_tracing(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("ARCXE_METAL_TRACE");

        on = e && e[0] == '1' && !e[1];
    }
    return on == 1;
}

void axm_trace_line(const char *fmt, ...)
{
    char line[512];
    va_list ap;

    if (!axm_tracing())
        return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(stderr, "ArcXeMTL: trace: %s\n", line);
}

void axm_error(const char *fmt, ...)
{
    char line[768];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    os_log_error(OS_LOG_DEFAULT, "ArcXeMTL: %{public}s", line);
    if (axm_verbose())
        fprintf(stderr, "ArcXeMTL: ERROR: %s\n", line);
}

NSError *axm_nserror(NSString *domain, NSInteger code, NSString *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    NSString *text = [[NSString alloc] initWithFormat:fmt arguments:ap];
    va_end(ap);
    axm_error("%s", text.UTF8String);
    return [NSError errorWithDomain:domain code:code userInfo:@{ NSLocalizedDescriptionKey : text }];
}

/* The signature of a method the class does not have, from the protocols it says it answers. */
NSMethodSignature *axm_signature(Class cls, SEL sel)
{
    for (Class c = cls; c; c = class_getSuperclass(c)) {
        unsigned int n = 0;
        Protocol *__unsafe_unretained *list = class_copyProtocolList(c, &n);

        for (unsigned int i = 0; i < n; i++) {
            for (int required = 1; required >= 0; required--) {
                const struct objc_method_description d = protocol_getMethodDescription(list[i], sel, required, YES);

                if (d.types) {
                    free(list);
                    return [NSMethodSignature signatureWithObjCTypes:d.types];
                }
            }
        }
        free(list);
    }
    return [NSMethodSignature signatureWithObjCTypes:"@@:"];
}

/* Says once per selector that this driver does not have the method, and answers nil or zero. */
void axm_absent(id object, NSInvocation *inv)
{
    static NSMutableSet *said;
    static dispatch_once_t once;
    NSString *key = [NSString stringWithFormat:@"-[%s %s]", object_getClassName(object), sel_getName(inv.selector)];
    const NSUInteger len = inv.methodSignature.methodReturnLength;

    dispatch_once(&once, ^{ said = [NSMutableSet new]; });
    @synchronized(said) {
        if (![said containsObject:key]) {
            /* ARCXE_METAL_ABSENT=<file>: each such method is also written there, a line each (for whoever wants
             * to know what a program asked for; the name is read when a method is first missed) */
            const char *list = getenv("ARCXE_METAL_ABSENT");
            FILE *f = list && list[0] ? fopen(list, "a") : NULL;

            [said addObject:key];
            axm_error("%s is not in this driver yet: it answers nil", key.UTF8String);
            if (f) {
                fprintf(f, "%s\n", key.UTF8String);
                fclose(f);
            }
        }
    }
    if (len) {
        void *zero = calloc(1, len);

        [inv setReturnValue:zero];
        free(zero);
    }
}

@implementation AXMObject {
    _Atomic uint64_t _traceID;
}
- (uint64_t)globalTraceObjectID
{
    static _Atomic uint64_t next = 1;
    uint64_t id = atomic_load(&_traceID), none = 0;

    if (!id) {
        id = atomic_fetch_add(&next, 1);
        if (!atomic_compare_exchange_strong(&_traceID, &none, id))
            id = none;
    }
    return id;
}
- (NSUInteger)protectionOptions { return 0; }
/* (Core Animation's renderer sets it on every command buffer; nothing here is protected content, and 0 is what it sets) */
- (void)setProtectionOptions:(NSUInteger)options { }
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
    return [super methodSignatureForSelector:sel] ?: axm_signature(object_getClass(self), sel);
}
- (void)forwardInvocation:(NSInvocation *)inv { axm_absent(self, inv); }
@end

static _Atomic uint64_t g_stats[AXM_STAT_COUNT];
bool axm_stat_times;

__attribute__((constructor)) static void axm_stat_start(void)
{
    const char *e = getenv("ARCXE_METAL_TIMES");

    axm_stat_times = e && e[0] == '1' && !e[1];
}

void axm_stat(enum axm_stat what, uint64_t n)
{
    if (what < AXM_STAT_COUNT)
        atomic_fetch_add_explicit(&g_stats[what], n, memory_order_relaxed);
}

VkCompareOp axm_compare_op(MTLCompareFunction f)
{
    switch (f) {
    case MTLCompareFunctionNever:           return VK_COMPARE_OP_NEVER;
    case MTLCompareFunctionLess:            return VK_COMPARE_OP_LESS;
    case MTLCompareFunctionEqual:           return VK_COMPARE_OP_EQUAL;
    case MTLCompareFunctionLessEqual:       return VK_COMPARE_OP_LESS_OR_EQUAL;
    case MTLCompareFunctionGreater:         return VK_COMPARE_OP_GREATER;
    case MTLCompareFunctionNotEqual:        return VK_COMPARE_OP_NOT_EQUAL;
    case MTLCompareFunctionGreaterEqual:    return VK_COMPARE_OP_GREATER_OR_EQUAL;
    case MTLCompareFunctionAlways:          return VK_COMPARE_OP_ALWAYS;
    }
    return VK_COMPARE_OP_ALWAYS;
}

/* --- the device ----------------------------------------------------------------------------------------------- */

/* The directory this library is in: Mesa's driver and the shader translator lie beside it. */
static NSString *axm_own_directory(void)
{
    Dl_info info;

    if (!dladdr((const void *)&axm_own_directory, &info) || !info.dli_fname)
        return nil;
    return [[NSString stringWithUTF8String:info.dli_fname] stringByDeletingLastPathComponent];
}

/* A library beside this one, if code may be loaded from it (arcxe_gate_code_ok). */
NSString *axm_trusted_library(NSString *name)
{
    NSString *path = [axm_own_directory() stringByAppendingPathComponent:name];
    struct stat st;

    if (!path || stat(path.fileSystemRepresentation, &st))
        return nil;
    if (!arcxe_gate_code_ok(S_ISREG(st.st_mode), st.st_uid, st.st_mode & 07777, geteuid())) {
        axm_error("%s is not loaded: it must be a file of root's or of this user's that nobody else can write",
                  path.UTF8String);
        return nil;
    }
    return path;
}

@interface _MTLDevice (AXMUsed)
- (id)_deviceWrapper;
- (void)_setDeviceWrapper:(id)wrapper;
- (void)initLimits;
@end

/*
 * ARCXE_METAL_ASKED=<file>: every yes-or-no property of Metal's base class that this driver does not answer itself
 * (some 250 "supports..." of _MTLDevice, not public, answered there from the GPU families a device says it is of)
 * is written to the file the first time someone asks it, with the answer. For finding out what a framework decides
 * by: the answers themselves are not changed.
 */
static void axm_watch_properties(Class cls)
{
    const char *path = getenv("ARCXE_METAL_ASKED");
    Class base = class_getSuperclass(cls);
    unsigned int n = 0;

    if (!path || !path[0] || !base)
        return;
    NSString *file = @(path);
    Method *list = class_copyMethodList(base, &n);
    for (unsigned int i = 0; i < n; i++) {
        const SEL sel = method_getName(list[i]);
        const char *name = sel_getName(sel);
        char ret[8];

        method_getReturnType(list[i], ret, sizeof(ret));
        if (strchr(name, ':') || method_getNumberOfArguments(list[i]) != 2 || (ret[0] != 'c' && ret[0] != 'B') ||
            (strncmp(name, "supports", 8) && strncmp(name, "is", 2) && strncmp(name, "are", 3) && strncmp(name, "requires", 8)))
            continue;
        BOOL (*super_imp)(id, SEL) = (BOOL (*)(id, SEL))method_getImplementation(list[i]);
        __block _Atomic int said = 0;
        /* (added to the driver's class only where it has no answer of its own: class_addMethod leaves those alone) */
        class_addMethod(cls, sel, imp_implementationWithBlock(^BOOL(id self) {
            const BOOL answer = super_imp(self, sel);

            if (!atomic_exchange(&said, 1)) {
                static _Atomic int stacks;
                FILE *f = fopen(file.fileSystemRepresentation, "a");

                if (f) {
                    fprintf(f, "%s %d\n", sel_getName(sel), answer);
                    /* (ARCXE_METAL_ASKED_BY=1: who asks, for the first few questions: the device asked and the callers) */
                    if (getenv("ARCXE_METAL_ASKED_BY") && atomic_fetch_add(&stacks, 1) < 6) {
                        fprintf(f, "  asked of device %p by:\n", (__bridge void *)self);
                        for (NSString *frame in [[NSThread callStackSymbols] subarrayWithRange:NSMakeRange(0, MIN(14u, [NSThread callStackSymbols].count))])
                            fprintf(f, "    %s\n", frame.UTF8String);
                    }
                    fclose(f);
                }
            }
            return answer;
        }), method_getTypeEncoding(list[i]));
    }
    free(list);
}

@implementation AXMFence
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
@end

@implementation AXMDevice {
    io_service_t _port;
    uint64_t _registryID;
    NSString *_name;
    id _acceleratorService;             /* Metal's own object for the service this device was made on */
    __weak id _deviceWrapper;           /* what Metal has wrapped this device in, if anything (_setDeviceWrapper:) */
    AXMBuffer *_noBuffer;
    AXMSamplerState *_noSampler;
    NSMutableDictionary<NSNumber *, AXMTexture *> *_noTextures;
    AXMTexelBuffer *_noTexels[3];       /* by AXM_COMP_* */
    BOOL _maximizeCompilation;
    NSMutableArray<NSData *> *_pixelStates;     /* sampler states with coordinates in pixels: number n is at n - 1 */
    NSMapTable<NSData *, AXMShader *> *_shaders;    /* by what the bitcode is; a shader stays while something uses it */
    VkPipeline _wordsPipeline;                  /* shaders/dispatch_words.comp */
    VkPipelineLayout _wordsLayout;
    VkDescriptorSetLayout _wordsSet;
    bool _wordsFailed;
    VkPipeline _pickPipeline[3];                /* shaders/stencil_pick.frag, per format of the target */
    VkFormat _pickFormat[3];
    VkPipelineLayout _pickLayout;
    VkDescriptorSetLayout _pickSet;
    bool _pickFailed;
}

- (instancetype)initWithAcceleratorPort:(mach_port_t)port
{
    char err[256] = "";

    static dispatch_once_t watch;

    dispatch_once(&watch, ^{ axm_watch_properties([AXMDevice class]); });
    axm_argument_hooks();
    /* (from here on the object can be released again: _MTLDevice's dealloc crashes on one that was never initialised) */
    self = [super init];
    if (!self)
        return nil;
    NSString *driver = axm_trusted_library(@"libvulkan_intel.dylib");
    if (!driver) {
        axm_error("no Metal device: no libvulkan_intel.dylib beside the driver");
        return nil;
    }
    /* (before Mesa meets the card: where it may keep what it compiles, if anywhere) */
    axm_store_mesa(driver.fileSystemRepresentation);
    if (axm_vk_up(driver.fileSystemRepresentation, err, sizeof(err))) {
        axm_error("no Metal device in %s: %s", getprogname(), err);
        return nil;
    }
    axm_pipe_setup();                   /* (whether the kext's display pipe wants to hear of surfaces: axm_pipe.h) */
    /* A fragment function that gives its fragment's stencil reference ([[stencil]]): the card's driver takes that
     * as it is (VK_EXT_shader_stencil_export). The translator is told, because by itself it rewrites such a function
     * for hardware that cannot, into one a driver has to draw with once for each bit of the stencil (NOTICE). It
     * reads the switch at each translation, and none has been asked for yet. */
    if (axm_vk_info()->stencil_export)
        setenv("NVMTL_STENCIL_EXPORT_NATIVE", "1", 1);
    if (port && IOObjectRetain(port) == KERN_SUCCESS) {
        _port = port;
        IORegistryEntryGetRegistryEntryID(port, &_registryID);
    }
    _name = [NSString stringWithUTF8String:axm_vk_info()->name];
    _noTextures = [NSMutableDictionary new];
    _pixelStates = [NSMutableArray new];
    _shaders = [NSMapTable strongToWeakObjectsMapTable];
    if ([self respondsToSelector:@selector(initLimits)])
        [self initLimits];
    axm_log("device %s for %s, registry ID %#llx, Vulkan %u.%u.%u", _name.UTF8String, getprogname(), _registryID,
            VK_API_VERSION_MAJOR(axm_vk_info()->api_version), VK_API_VERSION_MINOR(axm_vk_info()->api_version),
            VK_API_VERSION_PATCH(axm_vk_info()->api_version));
    return self;
}

- (void)dealloc
{
    if (_port)
        IOObjectRelease(_port);
}

- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel
{
    return [super methodSignatureForSelector:sel] ?: axm_signature(object_getClass(self), sel);
}
- (void)forwardInvocation:(NSInvocation *)inv { axm_absent(self, inv); }

/* what Metal's loader and its base class ask of a device */
- (void)_setAcceleratorService:(id)service { _acceleratorService = service; }
/* The device for an accelerator's registry ID (MTLCopyDeviceForRegistryID, read in Metal of macOS 26.6.1:
 * _MTLIOAccelCopyDeviceForRegistryID) is not looked for among MTLCopyAllDevices() by registryID: Metal takes its own
 * object for the service, that object's device, and asks the device for its wrapper; what comes back is the answer.
 * _MTLDevice says nil there, and a wrapper it is given it drops; Metal's own driver class (MTLIOAccelDevice) keeps
 * the wrapper weakly and answers the wrapper's wrapper, or itself when it has none. Without these two methods
 * MTLCopyDeviceForRegistryID gave nil for a device that Metal lists, and CoreDisplay, which makes its Metal device
 * for a display's accelerator that way (CoreDisplay::CreateMetalDevice), found none: for a display with a display
 * pipe that is the assertion "Failed to create MetalDevice" that ended WindowServer 1.4 s after it had taken this
 * device (the boot of 2026-11-28 09:30 in the VM; tools/arcxe-regid.m asks the same outside WindowServer). */
/* Said outright, not left to what Metal's base class makes of the families: Core Animation asks its tile kernels
 * (tile_*, 13 of the 24 kernels of its library) only of a device that says yes here, and none of them builds on
 * this driver (their modules use imageblocks, which the translator gives a binding its reflection does not name).
 * A yes would be the end of WindowServer at the first of them. tools/arcxe-kernel.m checks both sides. */
- (BOOL)supportsTileShaders { return NO; }
- (void)_setDeviceWrapper:(id)wrapper { _deviceWrapper = wrapper; }
- (id)_deviceWrapper
{
    id wrapper = _deviceWrapper;
    return wrapper ? [wrapper _deviceWrapper] : self;
}
- (mach_port_t)acceleratorPort { return _port; }
- (uint64_t)registryID { return _registryID; }
- (NSUInteger)featureProfile { return 10002; }     /* the highest of the three macOS profiles initLimits has a table for */

/* --- what it says of itself --- */

- (NSString *)name { return _name; }
/* (not public. Metal's base class says "Apple" for every device. Core Animation's renderer takes the answer in
 * lower case and looks for "intel" in it, three times, when it makes its context, and SkyLight's compositor looks
 * for "Intel" in the name: the card is Intel's, and says so in both.) */
- (NSString *)vendorName { return @"Intel"; }
- (BOOL)isLowPower { return NO; }
- (BOOL)isRemovable { return NO; }
/*
 * No display is driven through this device, and it says so. The answer is the driver's switch for the day one is:
 * WindowServer composites with Metal if any device answers NO when it starts (docs/HOW-IT-WORKS.md section 9).
 * At this stage the answer is YES to every process but one: the test program, when it asks otherwise for itself
 * (ARCXE_METAL_HEADLESS=0 in the environment of a process named arcxe-metal: arcxe_gate_headless), so that what
 * a program does with a device that is not headless can be tried without any other process seeing one.
 */
- (BOOL)isHeadless
{
    static _Atomic int answer = -1;

    if (atomic_load(&answer) < 0)
        atomic_store(&answer, arcxe_gate_headless(getprogname(), getenv(ARCXE_MTL_HEADLESS_ENV)));
    return atomic_load(&answer) != 0;
}
/* (not public; SkyLight's compositor and CoreDisplay ask it of the device they composite on: whether its queues
 * take a priority band. Apple's drivers answer it from the kernel's configuration; there is one priority here.) */
- (BOOL)supportPriorityBand { return NO; }
- (BOOL)hasUnifiedMemory { return NO; }
- (MTLDeviceLocation)location { return MTLDeviceLocationSlot; }
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)maxTransferRate { return 0; }
- (uint64_t)peerGroupID { return 0; }
- (uint32_t)peerIndex { return 0; }
- (uint32_t)peerCount { return 0; }
- (uint64_t)recommendedMaxWorkingSetSize { return axm_vk_info()->device_bytes; }
/* (not public; Core Image asks them when it makes a context: the card's own memory, and what of the system's it may have) */
- (uint64_t)dedicatedMemorySize { return axm_vk_info()->device_bytes; }
- (uint64_t)sharedMemorySize { return axm_vk_info()->host_bytes; }
- (NSUInteger)currentAllocatedSize { return (NSUInteger)axm_vk_allocated(); }
- (NSUInteger)maxBufferLength { return (NSUInteger)axm_vk_info()->max_buffer_bytes; }

/*
 * _MTLDevice answers these from tables of Apple's own cards. Each is answered here from what this driver does
 * and what the card says; what is not in this driver is "no", whatever the card could do.
 *
 * supportsFamily: says yes to Common1, Common2, Common3 and to Mac2 (and Mac1, which Apple's headers no longer
 * name: the same family before macOS 13), since 2026-12-05 to Metal3, and no to every Apple family and to Metal4.
 *
 * Metal3. No table of Apple's that could be read says what the family holds (the edition of October 2026 names for
 * each feature the first Apple family alone, and Apple's forum says of the name that it stands for "a set of the
 * latest Metal features"); Metal's own base class answers the question from the kind of device, not from features
 * (-[_MTLDevice initGPUFamilySupport]). What programs take a yes for is what has no question of its own: mesh
 * shaders, above all. So the claim is made with what a Mac2 card with Metal 3 has and this driver now does, each
 * with tests of tools/arcxe-metal's part metal3 that pass on the card and on Apple's device: tessellation, mesh
 * and object functions, ray tracing in kernels and in render functions, function tables, binary archives, fast
 * resource loading, primitive IDs and LOD queries, and argument buffers of tier 2. What is still missing says so
 * when asked (docs/HOW-IT-WORKS.md, section 8, "Metal 3"). ARCXE_METAL_FAMILY=mac2 gives the answers of before.
 *
 * What a family is, is written in one place only: Apple's "Metal Feature Set Tables". The edition of 2020-10-21
 * is the last found with columns for the families a card that is not Apple's can be of (Common1 to Common3,
 * Mac2); the edition of October 2026 has only the first Apple family of each feature. Until this stage the
 * answer was Common1 alone, the one family of which the driver had every row with a test.
 *
 * Why more now: a program does not ask a family to learn of one feature, it asks it to decide whether to run on
 * the device at all. ANGLE's Metal backend, which is what a browser draws WebGL and its own pages with, asks
 * Apple7 and then Mac2 and gives up on two noes; so does Dawn, the browsers' WebGPU. Every Mac that runs macOS
 * 13 or later says yes to Mac2, so "no" is an answer nothing is written for. And the card is of that class: what
 * Mac2 names that was missing here was missing in this driver, not in the hardware.
 *
 * So Mac2 is claimed, and the rows of Common2, Common3 and Mac2 are in docs/HOW-IT-WORKS.md (section 8, "What the
 * device says of itself") with what answers each: those that are there with their tests, and those that are not
 * yet (the calls answer nil and say so in the log, as every call does that is not in this driver).
 * ARCXE_METAL_FAMILY=common1 in a process's environment gives the answer of before (Common1 alone), and
 * ARCXE_METAL_NO_FAMILY=1 no family at all, so that what a program does differently can be seen.
 *
 * WindowServer is told what every program is told, since 2026-12-05: Metal3. Until then it was told Common1
 * alone, because Core Animation's renderer chooses other functions for a device of family Mac2 (a struct of
 * halves for a layer's values: the functions named ...Xh... instead of ...Xc...), one of which the translator
 * refused (Tc33Xh_Isrc: a half4 read from a union whose first member begins with a float4), and the renderer
 * ends the process when a pipeline state is refused. The translator reads such a load now (NOTICE), the test
 * program's compositor, server and pipe parts run with the answer, and a desktop was started and used with it
 * (docs/HOW-IT-WORKS.md, section 9, "The desktop on Metal 3"). WindowServer has no environment anybody can set:
 * desktop-family=1 (Common1 alone) or =2 (up to Mac2) in the kext's config gives its device the older answers
 * at the next boot (axm_pipe.h, axm_pipe_desktop_family; ArcXe 0.29.0), and it says in the system log, once,
 * which answer it gives.
 *
 * Metal's own base class does not answer its private yes-or-no properties from this method: they come from an
 * object it makes when the loader adds the device (initFeatureQueries), out of the device's featureProfile.
 * Measured through the loader on macOS 26.6.1, the same build with and without ARCXE_METAL_NO_FAMILY=1: of the
 * 259 such properties none changes its answer when Common1 is claimed, so nothing is overridden on its account
 * (what the driver answers itself is below, AXM_YES and AXM_NO).
 */
/* What the device claims in this process: 0 no family; 1 Common1 alone; 2 up to Mac2; 3 Metal3 too. */
static int axm_family_claim(void)
{
    static _Atomic int claim = -1;

    if (atomic_load(&claim) < 0) {
        const char *only = getenv("ARCXE_METAL_FAMILY"), *name = getprogname();
        const bool compositor = name && !strcmp(name, "WindowServer");
        /* (the kext's config may name the desktop's: only WindowServer is given a number, and only 1 to 3) */
        const int desktop = axm_pipe_desktop_family();
        const int says = getenv("ARCXE_METAL_NO_FAMILY") ? 0 : only && !strcmp(only, "common1") ? 1 :
                         only && !strcmp(only, "mac2") ? 2 : only && !strcmp(only, "metal3") ? 3 : desktop ? desktop : 3;
        int none = -1;

        /* (said once by the thread that decided: what a WindowServer was told cannot be asked of it afterwards) */
        if (atomic_compare_exchange_strong(&claim, &none, says) && compositor)
            os_log(OS_LOG_DEFAULT, "ArcXeMTL: WindowServer's device answers GPU family %{public}s (%{public}s)",
                   says >= 3 ? "Metal3" : says == 2 ? "Mac2" : says == 1 ? "Common1" : "none",
                   desktop ? "desktop-family in the kext's config" : "the driver's own answer");
    }
    return atomic_load(&claim);
}

- (BOOL)supportsFamily:(MTLGPUFamily)family
{
    const int claim = axm_family_claim();

    axm_log("asked: supportsFamily:%ld", (long)family);
    switch ((long)family) {
    case MTLGPUFamilyCommon1:
        return claim >= 1;
    case MTLGPUFamilyCommon2:
    case MTLGPUFamilyCommon3:
    case 2001:                      /* MTLGPUFamilyMac1: gone from the headers, still asked */
    case MTLGPUFamilyMac2:
        return claim >= 2;
    case MTLGPUFamilyMetal3:
        /* (what the family adds needs the card's own mesh stages; the rest of it is this driver's: below) */
        return claim >= 3 && axm_vk_info()->mesh && axm_vk_info()->features.tessellationShader;
    default:
        return NO;
    }
}
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"    /* (the older way to ask the same; still asked) */
- (BOOL)supportsFeatureSet:(MTLFeatureSet)featureSet
{
    axm_log("asked: supportsFeatureSet:%lu", (unsigned long)featureSet);
    return NO;
}
#pragma clang diagnostic pop

static bool format_has(VkFormat f, VkFormatFeatureFlags want)
{
    VkFormatProperties p;

    axm_vk_format(f, &p);
    return (p.optimalTilingFeatures & want) == want;
}

- (BOOL)supportsTextureSampleCount:(NSUInteger)count
{
    const VkPhysicalDeviceLimits *l = &axm_vk_info()->limits;
    const uint32_t all = l->framebufferColorSampleCounts & l->framebufferDepthSampleCounts & l->framebufferStencilSampleCounts &
                         l->sampledImageColorSampleCounts;

    return count && count <= 64 && !(count & (count - 1)) && (all & count);
}

- (BOOL)isDepth24Stencil8PixelFormatSupported
{
    return format_has(VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT);
}
- (BOOL)supportsBCTextureCompression { return axm_vk_info()->features.textureCompressionBC; }
- (BOOL)supports32BitFloatFiltering { return format_has(VK_FORMAT_R32G32B32A32_SFLOAT, VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT); }
- (BOOL)supports32BitMSAA
{
    return axm_vk_image_ok(VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_TYPE_2D, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 0, 4, NULL);
}
/* Tier 2's formats can be read and written as storage on this card, and the translator's kernels do not name a format. */
- (MTLReadWriteTextureTier)readWriteTextureSupport
{
    static const VkFormat tier2[] = { VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R32_SINT, VK_FORMAT_R32G32B32A32_SFLOAT,
                                      VK_FORMAT_R32G32B32A32_UINT, VK_FORMAT_R32G32B32A32_SINT, VK_FORMAT_R16G16B16A16_SFLOAT,
                                      VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16B16A16_SINT, VK_FORMAT_R8G8B8A8_UNORM,
                                      VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R16_SFLOAT, VK_FORMAT_R16_UINT,
                                      VK_FORMAT_R16_SINT, VK_FORMAT_R8_UNORM, VK_FORMAT_R8_UINT, VK_FORMAT_R8_SINT };

    for (unsigned int i = 0; i < sizeof(tier2) / sizeof(tier2[0]); i++)
        if (!format_has(tier2[i], VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
            return i >= 3 ? MTLReadWriteTextureTier1 : MTLReadWriteTextureTierNone;
    return MTLReadWriteTextureTier2;
}
/* Argument buffers (AXMArgument.m). How many different sampler states a program may name in them is how many
 * slots the heap has for samplers, less the one that stands for "no sampler". */
/* (tier 2 with the Metal3 claim: everything the tier adds is tested, argbuf.nested, .indexed, .written, .direct;
 * what it does not reach is the tables' counts for Apple's later cards: this heap has 131,066 textures and 2,047
 * sampler states for the whole process, and says the second below) */
- (MTLArgumentBuffersTier)argumentBuffersSupport
{
    return axm_family_claim() >= 3 && axm_heap_possible() ? MTLArgumentBuffersTier2 : MTLArgumentBuffersTier1;
}
- (NSUInteger)maxArgumentBufferSamplerCount { return axm_heap_possible() ? AXM_HEAP_SAMPLERS - 1 : 0; }
/* (acceleration structures built on the card, and functions of every kind that send rays into them, where the
 * card's driver has both: AXMAccel.m; metal3.ray) */
- (BOOL)supportsRaytracing { return axm_vk_info()->rays; }
- (BOOL)supportsRaytracingFromRender { return axm_vk_info()->rays; }
/* (function tables that a program fills when it runs: a choice among the functions a pipeline linked, AXMFunctions.m;
 * metal3.functions) */
- (BOOL)supportsFunctionPointers { return YES; }
- (BOOL)supportsFunctionPointersFromRender { return YES; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supportsRenderDynamicLibraries { return NO; }
/* (a function that asks which level a sample would read: the card answers it, SPIR-V's OpImageQueryLod; metal3.query_lod) */
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsPullModelInterpolation { return NO; }
- (BOOL)supportsShaderBarycentricCoordinates { return NO; }
- (BOOL)areBarycentricCoordsSupported { return NO; }
/* Where a pixel's samples lie can be chosen per pass, if the card's driver has it (asked when the device is made). */
- (BOOL)areProgrammableSamplePositionsSupported { return axm_vk_info()->sample_locations; }
- (BOOL)supportsProgrammableSamplePositions { return axm_vk_info()->sample_locations; }
- (NSUInteger)maxCustomSamplePositions
{
    const uint32_t counts = axm_vk_info()->sample_locations ? axm_vk_info()->sample_location_counts & 0x1f : 0;

    return counts & 16 ? 16 : counts & 8 ? 8 : counts & 4 ? 4 : counts & 2 ? 2 : 0;
}
/* The offsets of the buffers a function is given: what the card's driver wants of them (not _MTLDevice's table). */
- (NSUInteger)minConstantBufferAlignmentBytes { return MAX((NSUInteger)axm_vk_info()->limits.minStorageBufferOffsetAlignment, 4u); }
/* (_MTLDevice has no answer of its own to this one: it ends the process) */
- (BOOL)supportsPlacementSparse { return NO; }
/* Raster order groups, where the card's driver has the interlock they are made of (family.raster_order). */
- (BOOL)areRasterOrderGroupsSupported { return axm_vk_info()->raster_order; }
- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)layerCount { return NO; }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count == 1; }
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint { return NO; }
- (NSArray *)counterSets { return nil; }
- (NSUInteger)sparseTileSizeInBytes { return 0; }
- (NSUInteger)maximumConcurrentCompilationTaskCount { return 1; }
- (BOOL)shouldMaximizeConcurrentCompilation { return _maximizeCompilation; }
- (void)setShouldMaximizeConcurrentCompilation:(BOOL)on { _maximizeCompilation = on; }
- (MTLSize)maxThreadsPerThreadgroup
{
    const VkPhysicalDeviceLimits *l = &axm_vk_info()->limits;

    return MTLSizeMake(l->maxComputeWorkGroupSize[0], l->maxComputeWorkGroupSize[1], l->maxComputeWorkGroupSize[2]);
}
/* (how much memory the threads of one threadgroup may share: MoltenVK asks, for Vulkan's maxComputeSharedMemorySize) */
- (NSUInteger)maxThreadgroupMemoryLength { return axm_vk_info()->limits.maxComputeSharedMemorySize; }
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format { return 16; }
/* (where in a buffer a texture buffer may begin: the card's alignment for a view of a buffer, and whole texels) */
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format
{
    const struct axm_format *f = axm_format(format);
    NSUInteger align = (NSUInteger)MAX(axm_vk_info()->limits.minTexelBufferOffsetAlignment, (VkDeviceSize)16);

    while (f && f->bytes && align % f->bytes)
        align *= 2;
    return align;
}

/*
 * The same questions as Metal's base class asks itself: some 250 yes-or-no properties that are not public
 * (-[_MTLDevice supports...]), which _MTLDevice answers from the GPU families a device says it is of, so that for
 * this device, which claims no family, every one is "no". Apple's frameworks decide by them (SceneKit asks eleven
 * when it makes a renderer, Core Image and Metal Performance Shaders fourteen). The ones below are answered "yes"
 * here, each because a test of tools/arcxe-metal that uses it passes on the card and on Apple's device; the test
 * is named beside it. Everything else stays what _MTLDevice says: no.
 */
#define AXM_YES(property) - (BOOL)property { return YES; }
AXM_YES(supportsBaseVertexInstanceDrawing)          /* bind.indexed, bind.layouts */
AXM_YES(supportsIndirectDrawAndDispatch)            /* bind.indirect, compute.indirect, gaps.indirect_gpu */
AXM_YES(supportsDepthClipMode)                      /* raster.depth_clip */
AXM_YES(supportsMSAADepthResolve)                   /* gaps.resolve_depth.sample0 */
AXM_YES(supportsMSAADepthResolveFilter)             /* gaps.resolve_depth.min, .max */
AXM_YES(supportsMSAAStencilResolve)                 /* gaps.resolve_stencil.sample0 */
- (BOOL)supportsMSAAStencilResolveFilter { return axm_vk_info()->stencil_export; }  /* gaps.resolve_stencil.min, .max */
AXM_YES(supportsCombinedMSAAStoreAndResolveAction)  /* raster.msaa_store_resolve, every.store_late.both */
AXM_YES(supportsNonUniformThreadgroupSize)          /* compute.threads */
AXM_YES(supportsTextureCubeArray)                   /* gaps.cube_array */
AXM_YES(supportsTextureSwizzle)                     /* gaps.swizzle */
AXM_YES(supportsArrayOfTextures)                    /* every.texture_array.read */
AXM_YES(supportsWritableArrayOfTextures)            /* every.texture_array.written */
AXM_YES(supportsReadWriteBufferArguments)           /* compute.buffers */
AXM_YES(supportsReadWriteTextureArguments)          /* compute.tex_rw */
AXM_YES(supportsReadWriteTextureArgumentsTier2)     /* compute.tex_rw, all 18 formats of tier 2 */
AXM_YES(supportsSamplerCompareFunction)             /* texture.sampler_compare */
AXM_YES(supportsMirrorClampToEdgeSamplerMode)       /* texture.sampler_address */
AXM_YES(supportsBlackOrWhiteSamplerBorderColors)    /* texture.sampler_address (the three border colours) */
AXM_YES(supportsCountingOcclusionQuery)             /* every.visibility */
AXM_YES(supportsResourceHeaps)                      /* every.heap */
AXM_YES(supportsPlacementHeaps)                     /* every.heap (heap.placement) */
AXM_YES(isPlacementHeapSupported)
AXM_YES(supportsLinearTextureFromSharedBuffer)      /* every.linear_texture */
AXM_YES(supportsRenderToLinearTextures)             /* every.linear_texture (drawn into) */
AXM_YES(supportsSRGBwrites)                         /* texture.format.*_sRGB (rendered to), raster.blend_srgb */
AXM_YES(supportsBGR10A2)                            /* gaps.format.BGR10A2Unorm */
AXM_YES(supportsInt64)                              /* compute.arith (64-bit integers) */
#undef AXM_YES
/*
 * One that Metal's base class answers "yes" for a device of family Mac2 and that is "no" here: a texture whose
 * pixels are a program's own memory, with no copy (newTiledTextureWithBytesNoCopy:..., not public). This card
 * reads no memory of a program's: every texture is the card's own, filled by a copy. Core Animation's renderer
 * asks before it makes a texture of a picture it holds on the CPU (CA::OGL::MetalContext::copy_image_to_texture,
 * read in QuartzCore of macOS 26.7.3): with a yes it asked for such a texture for every picture, was answered nil
 * and wrote an error into the system log each time (81 in the first minutes of a desktop that was told Mac2,
 * 2026-12-05); with a no it asks for a linear texture on a buffer, which is refused on purpose (AXMResources.m),
 * and fills a texture of its own, as it did when WindowServer was told Common1 alone.
 */
- (BOOL)supportsBufferlessClientStorageTexture { return NO; }
/*
 * Sixteen more of that kind (seventeen until min_lod_clamp() was carried by the translator, below): "yes" from Metal's base class for a device of family Mac2, to every program since the
 * claim (2026-11-29), and each the name of something this driver has not. A program that took the yes was given nil,
 * a refused descriptor or nothing drawn at the call; it is told before it asks now. What a property stands for is
 * Apple's own line for it (Metal's binary has a table of them: "RGB9E5 & RG11B10 vertex fetch" for
 * supportsExtendedVertexFormats). Metal itself checks descriptors by three of these, and CoreRE (RealityKit's
 * engine) and ParavirtualizedGraphics each ask three. The other properties the claim turned to "yes", those a test
 * covers and those still open, are in docs/HOW-IT-WORKS.md, section 9, "The desktop on Metal 3".
 */
#define AXM_NO(property) - (BOOL)property { return NO; }
- (BOOL)supportsDynamicAttributeStride { return YES; } /* vkCmdBindVertexBuffers2 + VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE */
- (BOOL)supportsExtendedVertexFormats
{
    VkFormatProperties a, b;

    axm_vk_format(VK_FORMAT_B10G11R11_UFLOAT_PACK32, &a);
    axm_vk_format(VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, &b);
    return ((a.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT) &&
            (b.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) ? YES : NO;
}
AXM_NO(supportsForceSeamsOnCubemaps)                /* a sampler descriptor's wish for seams is not read: the card filters across a cube's edges */
AXM_NO(supportsGPUStatistics)                       /* nothing of the card's work is counted for a program: no counters, no statistics of a command buffer */
AXM_NO(supportsHeapAccelerationStructureAllocation) /* a heap places buffers and textures (AXMResources.m), no acceleration structures */
AXM_NO(supportsIndirectStageInRegion)               /* setStageInRegionWithIndirectBuffer:indirectBufferOffset: is not in this driver */
AXM_NO(supportsIndirectTessellation)                /* patches drawn with their arguments in a buffer draw nothing (AXMCommands.m) */
AXM_NO(supportsPerformanceStateAssertion)           /* newPerformanceStateAssertion:error: is _MTLDevice's own, which answers nil and an error */
AXM_NO(supportsRayTracingBuffersFromTables)         /* no intersection function tables, so no buffers of theirs */
AXM_NO(supportsRayTracingCurves)                    /* a geometry of curves is refused with the reason (AXMAccel.m) */
AXM_NO(supportsRayTracingIndirectInstanceAccelerationStructureBuild)    /* that descriptor is refused: the processor writes the instances' records */
AXM_NO(supportsRayTracingMultiLevelInstancing)      /* an instance names a primitive structure: Vulkan's structures have two levels */
AXM_NO(supportsRayTracingPerPrimitiveData)          /* a geometry's primitive data buffer is not read */
AXM_NO(supportsSharedTextureHandles)                /* newSharedTextureWithDescriptor: and newSharedTextureWithHandle: answer nil */
AXM_NO(supportsStatefulDynamicLibraries)            /* no dynamic libraries of any kind (supportsDynamicLibraries, above) */
AXM_NO(supportsTexture2DMultisampleArray)           /* MTLTextureType2DMultisampleArray is refused when a texture is made (AXMResources.m) */
#undef AXM_NO
/* (A sample's min_lod_clamp(): the translator carries it on every sample since 2026-12-05, as SPIR-V's MinLod operand
 * where the card computes the level, which needs the card's shaderResourceMinLod; texture.mip_min_lod. It had been
 * one of the noes above for some hours, when only a sample with gradients kept its clamp.) */
- (BOOL)supportsShaderMinLODClamp { return axm_vk_info()->features.shaderResourceMinLod; }

/* The positions of the samples in a pixel: Vulkan's standard ones, which the card says it uses. In Metal's
 * terms: the origin at a pixel's top left, 0 to 1. */
- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count
{
    static const float p2[][2] = { { 0.75f, 0.75f }, { 0.25f, 0.25f } };
    static const float p4[][2] = { { 0.375f, 0.125f }, { 0.875f, 0.375f }, { 0.125f, 0.625f }, { 0.625f, 0.875f } };
    static const float p8[][2] = { { 0.5625f, 0.3125f }, { 0.4375f, 0.6875f }, { 0.8125f, 0.5625f }, { 0.3125f, 0.1875f },
                                   { 0.1875f, 0.8125f }, { 0.0625f, 0.4375f }, { 0.6875f, 0.9375f }, { 0.9375f, 0.0625f } };
    static const float p16[][2] = { { 0.5625f, 0.5625f }, { 0.4375f, 0.3125f }, { 0.3125f, 0.625f }, { 0.75f, 0.4375f },
                                    { 0.1875f, 0.375f }, { 0.625f, 0.8125f }, { 0.8125f, 0.6875f }, { 0.6875f, 0.1875f },
                                    { 0.375f, 0.875f }, { 0.5f, 0.0625f }, { 0.25f, 0.125f }, { 0.125f, 0.75f },
                                    { 0.0f, 0.5f }, { 0.9375f, 0.25f }, { 0.875f, 0.9375f }, { 0.0625f, 0.0f } };
    const float (*table)[2] = count == 2 ? p2 : count == 4 ? p4 : count == 8 ? p8 : count == 16 ? p16 : NULL;

    for (NSUInteger i = 0; positions && i < count; i++)
        positions[i] = count == 1 || !table ? MTLSamplePositionMake(0.5f, 0.5f) : MTLSamplePositionMake(table[i][0], table[i][1]);
}

/* --- what a program left unbound --- */

- (AXMBuffer *)axmNoBuffer
{
    @synchronized(self) {
        if (!_noBuffer)
            _noBuffer = (AXMBuffer *)[self newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        return _noBuffer;
    }
}

- (AXMSamplerState *)axmNoSampler
{
    @synchronized(self) {
        if (!_noSampler)
            _noSampler = (AXMSamplerState *)[self newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        return _noSampler;
    }
}

- (AXMTexture *)axmNoTextureOfDim:(uint8_t)dim arrayed:(bool)arrayed multisampled:(bool)ms storage:(bool)storage
{
    NSNumber *key = @(dim | (arrayed ? 16 : 0) | (ms ? 32 : 0) | (storage ? 64 : 0));

    @synchronized(self) {
        AXMTexture *t = _noTextures[key];

        if (!t) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor new];

            d.pixelFormat = MTLPixelFormatRGBA8Unorm;
            d.width = d.height = 1;
            d.usage = MTLTextureUsageShaderRead | (storage ? MTLTextureUsageShaderWrite : 0);
            d.storageMode = MTLStorageModePrivate;
            d.textureType = dim == AXM_DIM_3D ? MTLTextureType3D :
                            dim == AXM_DIM_CUBE ? (arrayed ? MTLTextureTypeCubeArray : MTLTextureTypeCube) :
                            dim == AXM_DIM_1D ? (arrayed ? MTLTextureType1DArray : MTLTextureType1D) :
                            ms ? MTLTextureType2DMultisample : arrayed ? MTLTextureType2DArray : MTLTextureType2D;
            if (ms)
                d.sampleCount = 4;
            t = (AXMTexture *)[self newTextureWithDescriptor:d];
            if (t)
                _noTextures[key] = t;
        }
        return t;
    }
}

- (AXMTexelBuffer *)axmNoTexelsOfComp:(uint8_t)comp
{
    static const MTLPixelFormat formats[3] = { [AXM_COMP_FLOAT] = MTLPixelFormatR32Float, [AXM_COMP_SINT] = MTLPixelFormatR32Sint,
                                               [AXM_COMP_UINT] = MTLPixelFormatR32Uint };

    if (comp > AXM_COMP_UINT)
        return nil;
    @synchronized(self) {
        if (!_noTexels[comp]) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:formats[comp] width:16
                                                                                   resourceOptions:MTLResourceStorageModePrivate
                                                                                             usage:MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite];

            _noTexels[comp] = (AXMTexelBuffer *)[self newTextureWithDescriptor:d];
        }
        return _noTexels[comp];
    }
}

/* --- what shaders are made with --- */

- (uint8_t)axmPixelState:(const struct axm_sampler_state *)state
{
    struct axm_sampler_state clean;

    /* (field by field into zeroed memory: the bytes between the fields are part of what is compared) */
    memset(&clean, 0, sizeof(clean));
    clean.min_filter = state->min_filter;
    clean.mag_filter = state->mag_filter;
    clean.mip_filter = state->mip_filter;
    memcpy(clean.address, state->address, sizeof(clean.address));
    clean.compare = state->compare;
    clean.compare_on = state->compare_on;
    clean.pixel_coordinates = true;
    clean.border = state->border;
    clean.max_anisotropy = state->max_anisotropy;
    clean.lod_min = state->lod_min;
    clean.lod_max = state->lod_max;
    clean.lod_bias = state->lod_bias;
    NSData *d = [NSData dataWithBytes:&clean length:sizeof(clean)];
    @synchronized(_pixelStates) {
        const NSUInteger i = [_pixelStates indexOfObject:d];

        if (i != NSNotFound)
            return (uint8_t)(i + 1);
        if (_pixelStates.count >= 255)
            return 0;
        [_pixelStates addObject:d];
        return (uint8_t)_pixelStates.count;
    }
}

- (NSString *)axmPixelStateJSON:(uint8_t)number
{
    static NSString *const filter[] = { @"Nearest", @"Linear" }, *const mip[] = { @"None", @"Nearest", @"Linear" };
    static NSString *const compare[] = { @"Never", @"Less", @"Equal", @"LessEqual", @"Greater", @"NotEqual", @"GreaterEqual", @"Always" };
    static NSString *const border[] = { @"TransparentBlack", @"OpaqueBlack", @"OpaqueWhite" };
    /* (the translator has no mirrored clamp; Metal defines coordinates in pixels for clamp to edge only) */
    static NSString *const address[] = { [AXM_ADDRESS_CLAMP_TO_EDGE] = @"ClampToEdge", [AXM_ADDRESS_MIRROR_CLAMP_TO_EDGE] = @"ClampToEdge",
                                         [AXM_ADDRESS_REPEAT] = @"Repeat", [AXM_ADDRESS_MIRROR_REPEAT] = @"MirroredRepeat",
                                         [AXM_ADDRESS_CLAMP_TO_ZERO] = @"ClampToZero", [AXM_ADDRESS_CLAMP_TO_BORDER] = @"ClampToBorder" };
    struct axm_sampler_state s;

    @synchronized(_pixelStates) {
        if (!number || number > _pixelStates.count)
            return nil;
        memcpy(&s, _pixelStates[number - 1].bytes, sizeof(s));
    }
    if (s.min_filter > 1 || s.mag_filter > 1 || s.mip_filter > 2 || s.compare > 7 || s.border > 2 || s.address[0] > 5 || s.address[1] > 5 ||
        s.address[2] > 5)
        return nil;
    return [NSString stringWithFormat:@"{\"min_filter\":\"%@\",\"mag_filter\":\"%@\",\"mip_filter\":\"%@\",\"address_mode_s\":\"%@\","
            "\"address_mode_t\":\"%@\",\"address_mode_r\":\"%@\",\"coordinates\":\"Pixel\",\"compare_function\":\"%@\","
            "\"max_anisotropy\":%u,\"lod_min_clamp\":%.9g,\"lod_max_clamp\":%.9g,\"border_color\":\"%@\","
            "\"reduction\":\"WeightedAverage\",\"lod_bias\":%.9g}",
            filter[s.min_filter], filter[s.mag_filter], mip[s.mip_filter], address[s.address[0]], address[s.address[1]],
            address[s.address[2]], s.compare_on ? compare[s.compare] : @"None", MAX(s.max_anisotropy, 1u), (double)s.lod_min,
            (double)MIN(s.lod_max, 1000.0f), border[s.border], (double)s.lod_bias];
}

- (AXMShader *)axmShaderForHash:(NSData *)hash make:(AXMShader *(^)(void))make
{
    @synchronized(_shaders) {
        AXMShader *s = [_shaders objectForKey:hash];

        if (!s) {
            s = make();
            if (s)
                [_shaders setObject:s forKey:hash];
        }
        return s;
    }
}

- (NSDictionary<NSString *, NSNumber *> *)axmStatistics
{
    static NSString *const names[AXM_STAT_COUNT] = {
        [AXM_STAT_SURFACE_IN] = @"surface-in", [AXM_STAT_SURFACE_IN_SKIPPED] = @"surface-in-skipped",
        [AXM_STAT_SURFACE_IN_CPU] = @"surface-in-cpu", [AXM_STAT_SURFACE_OUT] = @"surface-out",
        [AXM_STAT_SURFACE_OUT_SKIPPED] = @"surface-out-skipped",
        [AXM_STAT_STORE_HIT] = @"store-hit", [AXM_STAT_STORE_MISS] = @"store-miss", [AXM_STAT_STORE_BAD] = @"store-bad",
        [AXM_STAT_STORE_WRITTEN] = @"store-written", [AXM_STAT_TRANSLATED] = @"translated", [AXM_STAT_DRAWS] = @"draws",
        [AXM_STAT_SETS] = @"sets", [AXM_STAT_COMMAND_BUFFERS] = @"command-buffers", [AXM_STAT_NS_DRAW] = @"ns-draw",
        [AXM_STAT_NS_SETS] = @"ns-sets", [AXM_STAT_NS_COMMIT] = @"ns-commit",
        [AXM_STAT_PIPELINES_BEGUN] = @"pipelines-begun", [AXM_STAT_PIPELINES_DONE] = @"pipelines-done",
    };
    NSMutableDictionary *d = [NSMutableDictionary new];

    for (int i = 0; i < AXM_STAT_COUNT; i++)
        d[names[i]] = @(atomic_load_explicit(&g_stats[i], memory_order_relaxed));
    return d;
}

- (bool)axmDispatchWords:(VkPipeline *)pipeline layout:(VkPipelineLayout *)layout setLayout:(VkDescriptorSetLayout *)setLayout
{
    static const struct axm_set_binding bindings[2] = { { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 }, { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 } };
    char err[256] = "";

    @synchronized(self) {
        if (!_wordsPipeline && !_wordsFailed) {
            if (axm_set_layout_create(bindings, 2, VK_SHADER_STAGE_COMPUTE_BIT, &_wordsSet) ||
                axm_pipeline_layout_create(&_wordsSet, 1, 0, 5 * sizeof(uint32_t), VK_SHADER_STAGE_COMPUTE_BIT, &_wordsLayout) ||
                axm_compute_pipeline_create(axm_dispatch_words_comp_spv, sizeof(axm_dispatch_words_comp_spv), _wordsLayout, NULL, NULL, false,
                                            &_wordsPipeline, err, sizeof(err))) {
                axm_error("the driver's own kernel (dispatch_words) could not be made: %s", err);
                _wordsFailed = true;
            }
        }
        *pipeline = _wordsPipeline;
        *layout = _wordsLayout;
        *setLayout = _wordsSet;
        return _wordsPipeline != VK_NULL_HANDLE;
    }
}

- (bool)axmStencilPick:(VkPipeline *)pipeline format:(VkFormat)format layout:(VkPipelineLayout *)layout
             setLayout:(VkDescriptorSetLayout *)setLayout
{
    static const struct axm_set_binding bindings[2] = { { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1 }, { 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1 } };
    char err[256] = "";

    *pipeline = VK_NULL_HANDLE;
    @synchronized(self) {
        if (_pickFailed || !axm_vk_info()->stencil_export)
            return false;
        if (!_pickLayout &&
            (axm_set_layout_create(bindings, 2, VK_SHADER_STAGE_FRAGMENT_BIT, &_pickSet) ||
             axm_pipeline_layout_create(&_pickSet, 1, 0, 2 * sizeof(int32_t), VK_SHADER_STAGE_FRAGMENT_BIT, &_pickLayout))) {
            axm_error("the driver's own pass for the stencil resolve could not be made: no layout");
            _pickFailed = true;
            return false;
        }
        *layout = _pickLayout;
        *setLayout = _pickSet;
        for (unsigned i = 0; i < 3; i++) {
            if (_pickPipeline[i] && _pickFormat[i] == format) {
                *pipeline = _pickPipeline[i];
                return true;
            }
            if (_pickPipeline[i])
                continue;
            /* nothing but stencil is written: no colour, no depth; one sample, as a resolve target has */
            const struct axm_render_pipeline_desc d = {
                .vs = axm_whole_target_vert_spv, .vs_bytes = sizeof(axm_whole_target_vert_spv),
                .fs = axm_stencil_pick_frag_spv, .fs_bytes = sizeof(axm_stencil_pick_frag_spv),
                .layout = _pickLayout, .stencil_format = format, .samples = 1,
                .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, .polygon_mode = VK_POLYGON_MODE_FILL,
            };
            if (axm_render_pipeline_create(&d, &_pickPipeline[i], err, sizeof(err))) {
                axm_error("the driver's own pass for the stencil resolve could not be made: %s", err);
                _pickPipeline[i] = VK_NULL_HANDLE;
                _pickFailed = true;
                return false;
            }
            _pickFormat[i] = format;
            *pipeline = _pickPipeline[i];
            return true;
        }
        return false;       /* (there are three formats with stencil) */
    }
}

/* --- what this driver has not: said, and nil, instead of what _MTLDevice would make of it --- */

#define AXM_NOT_YET(what) do { axm_error_once("%s is not in this driver yet: it answers nil", what); return nil; } while (0)
/* (argument encoders are _MTLDevice's to make, out of the layout and the encoder this driver gives it: AXMArgument.m) */

- (id<MTLDynamicLibrary>)newDynamicLibrary:(id<MTLLibrary>)library error:(NSError **)error { AXM_NOT_YET("newDynamicLibrary:"); }
- (id<MTLDynamicLibrary>)newDynamicLibraryWithURL:(NSURL *)url error:(NSError **)error { AXM_NOT_YET("newDynamicLibraryWithURL:"); }
/* (events are below, with the queues: a shared event is Metal's own object, which _MTLDevice makes) */
- (id<MTLRasterizationRateMap>)newRasterizationRateMapWithDescriptor:(MTLRasterizationRateMapDescriptor *)d { AXM_NOT_YET("newRasterizationRateMapWithDescriptor:"); }
- (id<MTLCounterSampleBuffer>)newCounterSampleBufferWithDescriptor:(MTLCounterSampleBufferDescriptor *)d error:(NSError **)error { AXM_NOT_YET("newCounterSampleBufferWithDescriptor:"); }

- (id<MTLTexture>)newSharedTextureWithDescriptor:(MTLTextureDescriptor *)d { AXM_NOT_YET("newSharedTextureWithDescriptor:"); }
- (id<MTLTexture>)newSharedTextureWithHandle:(MTLSharedTextureHandle *)handle { AXM_NOT_YET("newSharedTextureWithHandle:"); }

/* (a stitched library is _MTLDevice's own work, like every library: Apple's compiler service stitches the
 * functions into new ones, whose bitcode the driver takes as it takes any function's. Core Image builds every
 * kernel it runs that way.) */
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                                                            reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error { AXM_NOT_YET("tile render pipelines"); }
/* (mesh render pipelines: AXMLibrary.m, axm_mesh.h) */

/* --- events, queues and buffers --- */

/*
 * An event of the driver's own: a number command buffers of this device set and wait for (AXMCommands.m).
 * newSharedEvent, newSharedEventWithHandle: and newSharedEventWithMachPort: are not here on purpose: they are
 * _MTLDevice's, which makes Metal's own _MTLSharedEvent, an IOSurfaceSharedEvent: a number the IOSurface kext
 * keeps, which crosses to another process by its port or with a surface, and which needs nothing of a GPU's
 * kernel driver. A command buffer of this driver sets it and waits for it like any other holder of it.
 */
/* A fence. The encoders take one and do nothing with it (updateFence:, waitForFence:): every pass, copy and
 * dispatch here begins with a barrier over everything, so what a fence orders is in order already. The object
 * is made: Maps, Weather and Journal ask for one when they start. */
- (id<MTLFence>)newFence
{
    AXMFence *fence = [AXMFence new];

    fence->_dev = self;
    return (id<MTLFence>)fence;
}

- (id<MTLEvent>)newEvent
{
    AXMEvent *e = [AXMEvent new];

    e->_dev = self;
    return e;
}


- (id<MTLCommandQueue>)newCommandQueue { return [self newCommandQueueWithMaxCommandBufferCount:64]; }

- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count
{
    return [[AXMCommandQueue alloc] initWithDevice:self];
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    AXMBuffer *b = [AXMBuffer new];
    const bool is_private = (options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate;
    const int rc = (!length || length > self.maxBufferLength) ? -1 :
                   is_private ? axm_buffer_create_private(&b->_b, length) : axm_buffer_create(&b->_b, length);

    if (rc) {
        axm_error("no buffer of %lu bytes", (unsigned long)length);
        return nil;
    }
    if (b->_b.map)
        memset(b->_b.map, 0, length);       /* a new shared Metal buffer reads as zeroes */
    b->_dev = self;
    b->_options = options;
    return b;
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)bytes length:(NSUInteger)length options:(MTLResourceOptions)options
{
    AXMBuffer *b = [AXMBuffer new];

    if (!length || length > self.maxBufferLength || axm_buffer_create(&b->_b, length)) {
        axm_error("no buffer of %lu bytes", (unsigned long)length);
        return nil;
    }
    if (bytes)
        memcpy(b->_b.map, bytes, length);
    else
        memset(b->_b.map, 0, length);
    b->_dev = self;
    b->_options = options;
    return b;
}

static void axm_log_host_regions(void *pointer, NSUInteger length)
{
    mach_vm_address_t at = (mach_vm_address_t)pointer;
    const mach_vm_address_t end = at + length;

    for (unsigned i = 0; i < 8 && at < end; i++) {
        mach_vm_address_t base = at;
        mach_vm_size_t size = 0;
        struct vm_region_basic_info_64 info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        const kern_return_t kr = mach_vm_region(mach_task_self(), &base, &size, VM_REGION_BASIC_INFO_64,
                                                (vm_region_info_t)&info, &count, &object);
        if (object != MACH_PORT_NULL)
            mach_port_deallocate(mach_task_self(), object);
        if (kr != KERN_SUCCESS) {
            axm_error("no-copy region at %p: mach_vm_region error %#x", (void *)(uintptr_t)at, kr);
            return;
        }
        axm_error("no-copy region %p + %#llx: protection %#x/%#x, user wired %u, shared %d",
                  (void *)(uintptr_t)base, (unsigned long long)size, info.protection, info.max_protection,
                  info.user_wired_count, info.shared);
        if (base > at || size < at - base || base + size <= at)
            return;
        at = base + size;
    }
}

/* The program's own pages as the buffer: the card reads and writes them where they are (the kext pins them). */
- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options
                              deallocator:(void (^)(void *pointer, NSUInteger length))deallocator
{
    AXMBuffer *b = [AXMBuffer new];

    if (!axm_vk_info()->host_pointers || axm_buffer_wrap(&b->_b, pointer, length)) {
        axm_error("no buffer on the program's own memory (%lu bytes at %p): it must be whole pages, and the card must take them",
                  (unsigned long)length, pointer);
        axm_log_host_regions(pointer, length);
        return nil;
    }
    b->_dev = self;
    b->_options = options;
    b->_deallocator = [deallocator copy];
    return b;
}

@end
