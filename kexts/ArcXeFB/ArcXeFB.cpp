// SPDX-License-Identifier: MIT
//
// ArcXeFB (class ArcXeIntelFramebuffer): the macOS framebuffer (IOFramebuffer) for an Arc A-series card, at its
// first stage: it takes over the picture the firmware (GOP) lit and publishes it as one fixed mode. It writes
// nothing to the display engine.
//
// What it is for: it puts this driver, not Apple's generic firmware framebuffer (IONDRVFramebuffer), in the
// IOFramebuffer seat on the card, with the same pixels on screen, so the later stages (the display pipe, the
// accelerator, mode setting) have a display stack of their own to grow in. It does not make anything faster by
// itself. One thing it changes at once: the class name contains "Intel", and CoreDisplay turns IOPresentment
// (and so display pipes and a Metal compositor for this display) on only when some IOFramebuffer's class name
// says Intel, AMD, NVIDIA or Apple's paravirtual GPU; with Apple's IONDRVFramebuffer it stays off for the life
// of WindowServer (docs/HOW-IT-WORKS.md section 9, "ArcXe 0.14.0"). So this framebuffer is the prerequisite for
// the boot display pipe ever carrying a frame on this machine.
//
// It starts only with boot-arg arcxefb=1 (and WhateverGreen, if loaded, with gfxrst=4), and only if the boot
// console is 32 bits per pixel with a sane size and pitch, at a physical address inside one of the card's memory
// BARs (arcxefb_check_console: at this driver's early probe XNU still holds the console's physical address, with
// its bit-0 flag; later, kexts see a kernel virtual mapping there instead). If ArcXe on the same card has already
// read the display engine, its plane must agree (arcxefb_check_engine); ArcXeFB does not wait for that read,
// because a long wait in start() holds up ArcXe's own start() on the same PCI device. Otherwise start() fails with
// the reason logged and IONDRVFramebuffer takes the device as before; the firmware's picture is never left without
// a driver.
//
// Power (0.2.1): the three power states of Apple's IONDRVFramebuffer (off, doze, on; only "on" usable), registered
// in enableController() as that driver does, so IOFramebuffer's own power machinery (display power, the usable
// state, the power-on notifications) runs as it does for Apple's framebuffers. Nothing is switched in any state.
// 0.2.0 registered no power driver: its framebuffer stayed in power state 0 for the whole boot. 0.2.1 registered
// one but its "on" gave its children no power, so it fell to doze at once; 0.2.2 gives kIOPMPowerOn in "on".
//
// Robustness (0.2.3), for a card that can drop off the bus early in a boot (seen on the A750 test machine, with
// either framebuffer): start() declines when the card does not answer configuration reads (vendor not Intel), and
// memory decoding is switched on only by a 16-bit write of a command register that was read and answered (Apple's
// setMemoryEnable does a 32-bit read-modify-write and writes all ones back to a card that is gone). A vblank is
// delivered only when IOFramebuffer has enabled the interrupt, its VBL machinery exists (IOFramebuffer::open
// registers the handler before it makes the two event sources handleVBL dereferences unchecked, so nothing is
// delivered for 250 ms after the registration), and the framebuffer is in its "on" power state.
// Trace (0.2.4): each step also goes to ArcXe's trace, forced to disk (fbTrace below).
//
// A console on another display adapter (0.3.0, boot-arg arcxefb=2): the card in a virtual machine. Passed through
// (VFIO) without its option ROM, no firmware lights a display on the card; the boot console, and so the screen the
// desktop is on, is the emulated adapter's (QEMU's VMware SVGA adapter on the test VM: a plain 32-bit raster in that
// adapter's BAR 1, which QEMU shows as it is written). With arcxefb=2 this framebuffer, still on the card's PCI
// device, adopts that raster instead: the registry then has what it has on a PC whose firmware lit the card (one
// "Intel" framebuffer, under the card, beside ArcXe, its AGDC object and its accelerator), and ArcXe's display pipe
// copies each frame into the raster's memory as it would into the firmware's plane. Two things make that sound:
//   - Apple's firmware framebuffer must not drive the same memory from the adapter's own PCI device. A second
//     class of this kext, ArcXeConsoleHolder, is matched on display adapters in the IOFramebuffer category above
//     IONDRVFramebuffer and holds the adapter that has the console, but only once ArcXeIntelFramebuffer has
//     published that very console; if it declines or does not come, the holder declines too and Apple's
//     framebuffer takes the adapter as on a system without this kext. The holder touches nothing.
//   - ArcXeIntelFramebuffer declines if the adapter already has a framebuffer of its own.
// Nothing of the display engine is involved, so ArcXe is not asked about a plane. arcxefb=1 never looks beyond the
// card's own BARs.
//
// The approach (adopt the firmware framebuffer after checking it; a 60 Hz timer for vblank; never fail once
// started) is that of nullmoth/nvidia-macos-driver's NMGopFB, which credits PrimeBridge
// (https://github.com/myvoow/PrimeBridge, MIT) for the idea. No code is taken from either.

#include <IOKit/IOLib.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <libkern/version.h>
#include <mach/kmod.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <stdarg.h>

#include "arcxe_bridge.h"
#include "arcxefb_geom.h"

#define ARCXEFB_VERSION "0.3.0"
// Every line goes to the kernel log and, durably, to ArcXe's trace (/Library/ArcXe/trace.log, as "  fb: ..."): a
// boot that dies loses what the unified log held of its last 10-20 seconds, and on the A750 the card could drop off
// the bus within ArcXeFB's first seconds. Each line is forced to disk as ArcXe's are. At ArcXeFB's start the volume
// with /Library may not be mounted yet: lines wait in memory (up to 32) and a thread call retries every 250 ms for
// up to 30 s. The guard in the trace reads only ArcXe's "== begin" / "== end" lines; these do not count.
static void fbTrace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define FBLOG(fmt, ...) do { IOLog("ArcXeFB: " fmt "\n", ##__VA_ARGS__); fbTrace(fmt, ##__VA_ARGS__); } while (0)

namespace {
const char *const kTracePath = "/Library/ArcXe/trace.log";
enum { kTraceLines = 32, kTraceLineBytes = 240, kTraceTries = 120 };
IOLock *gTraceLock = nullptr;
thread_call_t gTraceCall = nullptr;
char gTracePending[kTraceLines][kTraceLineBytes];
unsigned gTraceCount = 0, gTraceDropped = 0, gTraceTries = 0;
volatile bool gTraceStopping = false;

uint64_t uptimeMs()
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ull;
}

int traceAppend(const char *text, size_t len)
{
    vnode_t root = vfs_rootvnode();
    if (!root) return ENOENT;
    vnode_put(root);
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULLVP;
    int err = vnode_open(kTracePath, FWRITE | O_CREAT | O_APPEND, 0644, 0, &vp, ctx);
    if (err) return err;
    int resid = 0;
    err = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)text, (int)len, 0, UIO_SYSSPACE,
                  IO_NODELOCKED | IO_APPEND | IO_SYNC | IO_UNIT, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
    if (!err && resid) err = EIO;
    if (!err) {
        VNOP_FSYNC(vp, MNT_WAIT, ctx);
        VNOP_IOCTL(vp, F_FULLFSYNC, (caddr_t)nullptr, 0, ctx);
    }
    vnode_close(vp, FWRITE, ctx);
    return err;
}

// The thread call: write what waits, oldest first; if the volume is not there yet, try again in 250 ms.
void traceFlush(thread_call_param_t, thread_call_param_t)
{
    for (;;) {
        char line[kTraceLineBytes];
        IOLockLock(gTraceLock);
        if (!gTraceCount || gTraceStopping) {
            IOLockUnlock(gTraceLock);
            return;
        }
        strlcpy(line, gTracePending[0], sizeof(line));
        IOLockUnlock(gTraceLock);
        const int err = traceAppend(line, strlen(line));
        IOLockLock(gTraceLock);
        if (err) {
            const bool again = ++gTraceTries < kTraceTries && !gTraceStopping;
            IOLockUnlock(gTraceLock);
            if (again) {
                uint64_t deadline;
                clock_interval_to_deadline(250, kMillisecondScale, &deadline);
                thread_call_enter_delayed(gTraceCall, deadline);
            }
            return;
        }
        gTraceTries = 0;
        for (unsigned i = 1; i < gTraceCount; i++) memcpy(gTracePending[i - 1], gTracePending[i], kTraceLineBytes);
        gTraceCount--;
        IOLockUnlock(gTraceLock);
    }
}
}

static void fbTrace(const char *fmt, ...)
{
    if (!gTraceLock || !gTraceCall || gTraceStopping) return;
    char line[kTraceLineBytes];
    const int head = snprintf(line, sizeof(line), "[%6llu ms]   fb: ", (unsigned long long)uptimeMs());
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + head, sizeof(line) - (size_t)head - 1, fmt, ap);
    va_end(ap);
    const size_t n = strlen(line);
    line[n] = '\n';
    line[n + 1] = 0;
    IOLockLock(gTraceLock);
    if (gTraceCount < kTraceLines) strlcpy(gTracePending[gTraceCount++], line, kTraceLineBytes);
    else gTraceDropped++;
    IOLockUnlock(gTraceLock);
    thread_call_enter(gTraceCall);
}

extern "C" kern_return_t _start(kmod_info_t *ki, void *d);
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(com.arcxe.driver.ArcXeFB, ARCXEFB_VERSION, _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *ki, void *d)
{
    gTraceLock = IOLockAlloc();
    // (once: a flush never runs beside another, which would write a line twice)
    gTraceCall = gTraceLock ? thread_call_allocate_with_options(&traceFlush, nullptr, THREAD_CALL_PRIORITY_KERNEL,
                                                                THREAD_CALL_OPTIONS_ONCE) : nullptr;
    return KERN_SUCCESS;
}
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)
{
    gTraceStopping = true;
    if (gTraceCall) {
        thread_call_cancel(gTraceCall);
        while (!thread_call_free(gTraceCall)) {
            thread_call_cancel(gTraceCall);
            IOSleep(5);
        }
        gTraceCall = nullptr;
    }
    if (gTraceLock) { IOLockFree(gTraceLock); gTraceLock = nullptr; }
    return KERN_SUCCESS;
}

namespace {
// What ArcXeIntelFramebuffer has decided, for ArcXeConsoleHolder (the same kext, another PCI device, another
// thread): nothing yet; that it does not start; that it publishes the picture on the card itself; or that it
// publishes a console on another adapter, at gForeignPhys.
enum { kFbUndecided = 0, kFbDeclined = 1, kFbOnCard = 2, kFbForeign = 3 };
volatile uint32_t gFbState = kFbUndecided;
volatile uint64_t gForeignPhys = 0;

// boot-arg arcxefb: 0 (default) off, 1 the card's own firmware picture, 2 also a console on another adapter.
uint32_t fbMode()
{
    uint32_t on = 0;
    PE_parse_boot_argn("arcxefb", &on, sizeof(on));
    return (on == 1 || on == 2) ? on : 0;
}

uint32_t pciProperty32(IOService *nub, const char *key)
{
    OSData *d = OSDynamicCast(OSData, nub->getProperty(key));
    return (d && d->getLength() >= 4) ? *(const uint32_t *)d->getBytesNoCopy() : 0;
}

// The memory ranges IOPCIFamily recorded for a PCI device. Nothing is read from the device.
unsigned deviceBars(IOPCIDevice *pci, arcxefb_bar *bars, unsigned max)
{
    unsigned n = 0;
    const UInt32 count = pci->getDeviceMemoryCount();
    for (UInt32 i = 0; i < count && n < max; i++) {
        if (IODeviceMemory *m = pci->getDeviceMemoryWithIndex(i)) {
            bars[n].phys = m->getPhysicalAddress();
            bars[n].len = m->getLength();
            n++;
        }
    }
    return n;
}

const IODisplayModeID kModeID = 1;
// The firmware does not say the refresh rate and reading it needs the PLL state, which this stage does not decode.
const uint64_t kFrameNs = 16666667ull;

// The power states of Apple's IONDRVFramebuffer (IONDRVFramebuffer::initForPM): off, doze, on. Only "on" is usable.
// Fields: version, capabilityFlags, outputPowerCharacter, inputPowerRequirement, then eight zeros.
// "On" gives kIOPMPowerOn to the framebuffer's power children: the AppleDisplay below it needs that from its parent
// to power up, and its request is what holds the framebuffer on. 0.2.1 gave nothing in any state; on the A750 the
// framebuffer then dropped from on to doze at once and stayed there, and its AppleDisplay sat at 0 wanting 3.
enum { kPowerOff = 0, kPowerDoze = 1, kPowerOn = 2, kPowerStateCount = 3 };
IOPMPowerState gPowerStates[kPowerStateCount] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, 0, 0, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};
}

class ArcXeIntelFramebuffer : public IOFramebuffer {
    OSDeclareDefaultStructors(ArcXeIntelFramebuffer)

    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; bool on = false; };
    Irq fVbl, fConnect;
    thread_call_t fVblCall = nullptr;
    uint64_t fVblNext = 0;
    uint64_t fVblArmAt = ~0ull;          // no vblank is delivered before this (registerForInterruptType)
    bool fVblFirstLogged = false;
    volatile bool fStopping = false;
    arcxefb_geom fGeom {};
    bool fEngineConfirmed = false;      // ArcXe's display read agreed (a confirmation, not a prerequisite)
    IOPCIDevice *fConsoleAdapter = nullptr;     // the other adapter the console is on (arcxefb=2), retained
    bool fPowerRegistered = false;      // the power driver is registered (enableController)

    static void vblFire(thread_call_param_t p0, thread_call_param_t p1);
    bool adoptFirmwareFramebuffer(IOPCIDevice *pci);
    bool findForeignConsole(IOPCIDevice *card, const PE_Video &v);
    int  askArcXe(IOPCIDevice *pci, ArcXeBootDisplay *out, uint32_t waitMs);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    // Once started, nothing here may fail: a framebuffer that refuses enableController or its first mode is dead
    // for good and WindowServer aborts on it.
    IOReturn enableController() override;
    IOReturn setPowerState(unsigned long ordinal, IOService *device) override;
    bool isConsoleDevice() override { return true; }
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
    IODeviceMemory *getVRAMRange() override { return getApertureRange(kIOFBSystemAperture); }
    const char *getPixelFormats() override { return IO32BitDirectPixels "\0"; }
    IOItemCount getDisplayModeCount() override { return 1; }
    IOReturn getDisplayModes(IODisplayModeID *modes) override { modes[0] = kModeID; return kIOReturnSuccess; }
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override;
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                 IOPixelInformation *info) override;
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override {
        *mode = kModeID; *depth = 0; return kIOReturnSuccess;
    }
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override {
        return getCurrentDisplayMode(mode, depth);
    }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override {
        return (mode == kModeID && depth == 0) ? kIOReturnSuccess : kIOReturnUnsupportedMode;
    }
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override;
    IOReturn connectFlags(IOIndex, IODisplayModeID, IOOptionBits *flags) override {
        if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }
    IOItemCount getConnectionCount() override { return 1; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits) override { return kIOReturnSuccess; }
    // Colour tables are accepted and dropped: the firmware's identity ramp stays in the pipe.
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *, bool) override { return kIOReturnSuccess; }
    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }

    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref,
                                      void **interruptRef) override;
    IOReturn unregisterInterrupt(void *interruptRef) override;
    IOReturn setInterruptState(void *interruptRef, UInt32 state) override;

    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override;
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override;
    IOReturn getAttributeForConnection(IOIndex index, IOSelect attribute, uintptr_t *value) override;
    IOReturn setAttributeForConnection(IOIndex index, IOSelect attribute, uintptr_t value) override;
};

OSDefineMetaClassAndStructors(ArcXeIntelFramebuffer, IOFramebuffer)

IOService *ArcXeIntelFramebuffer::probe(IOService *provider, SInt32 *score)
{
    if (version_major != 24 && version_major != 25) return nullptr;     // macOS 15 and 26
    if (!OSDynamicCast(IOPCIDevice, provider)) return nullptr;
    char flag[8];
    if (PE_parse_boot_argn("-arcxeoff", flag, sizeof(flag))) return nullptr;
    if (!fbMode()) return nullptr;                                       // default: the firmware framebuffer stays
    return IOFramebuffer::probe(provider, score);
}

// Asks the ArcXe driver on the same PCI device what the display engine is scanning out. Returns 1 with *out filled
// when it answered, 0 when ArcXe is absent, off, or stopped before it read the display. Waits up to waitMs: at
// boot ArcXe publishes early but keeps the card untouched for about twenty seconds before its bring-up reads the
// display, and callPlatformFunction answers kIOReturnNotReady until then, so the wait must span that.
int ArcXeIntelFramebuffer::askArcXe(IOPCIDevice *pci, ArcXeBootDisplay *out, uint32_t waitMs)
{
    const OSSymbol *fn = OSSymbol::withCString(ARCXE_FN_BOOT_DISPLAY);
    if (!fn) return 0;
    int answered = 0;
    const uint32_t step = 100;
    const uint32_t tries = (waitMs / step) + 1;
    for (uint32_t t = 0; t < tries && !answered && !fStopping; t++) {
        IOService *arcxe = nullptr;
        if (OSIterator *it = pci->getClientIterator()) {
            while (OSObject *o = it->getNextObject()) {
                IOService *s = OSDynamicCast(IOService, o);
                if (s && s->metaCast("ArcXe")) { arcxe = s; arcxe->retain(); break; }
            }
            it->release();
        }
        IOReturn r = kIOReturnNotReady;
        if (arcxe) {
            bzero(out, sizeof(*out));
            out->version = ARCXE_BOOT_DISPLAY_VERSION;
            r = arcxe->callPlatformFunction(fn, true, out, nullptr, nullptr, nullptr);
            arcxe->release();
            if (r == kIOReturnSuccess) answered = 1;
            else if (r != kIOReturnNotReady) break;                     // off, or stopped early: no answer coming
        }
        if (!answered) IOSleep(step);
    }
    fn->release();
    return answered;
}

bool ArcXeIntelFramebuffer::adoptFirmwareFramebuffer(IOPCIDevice *pci)
{
    PE_Video v {};
    if (getPlatform()->getConsoleInfo(&v) != kIOReturnSuccess) {
        FBLOG("no boot console information - leaving the firmware framebuffer");
        return false;
    }
    FBLOG("boot console: base %#llx %lux%lu depth %lu rowBytes %lu (bit 0 of the base: a physical address)",
          (unsigned long long)v.v_baseAddr, v.v_width, v.v_height, v.v_depth, v.v_rowBytes);

    arcxefb_bar bars[6];
    unsigned n = 0;
    for (unsigned i = 0; i < 6; i++) {
        if (IODeviceMemory *m = pci->getDeviceMemoryWithRegister((UInt8)(kIOPCIConfigBaseAddress0 + 4 * i))) {
            bars[n].phys = m->getPhysicalAddress();
            bars[n].len = m->getLength();
            n++;
        }
    }
    int verdict = arcxefb_check_console((uint64_t)v.v_baseAddr, v.v_width, v.v_height, v.v_rowBytes, v.v_depth,
                                        bars, n, &fGeom);
    // The card in a virtual machine: the console is the emulated adapter's (arcxefb=2 only).
    if (verdict == ARCXEFB_OUTSIDE_BARS && fbMode() == 2) return findForeignConsole(pci, v);
    if (verdict != ARCXEFB_OK) {
        FBLOG("%s - leaving the firmware framebuffer", arcxefb_verdict_text(verdict));
        return false;
    }

    // ArcXeFB owns the address now, from the console itself. If ArcXe happens to have read the display engine
    // already (a running system, or a fast boot), confirm the plane against it; if ArcXe disagrees, decline. But
    // ArcXeFB does not wait out ArcXe's ~20 s boot settle for it: a long wait here would hold up ArcXe's own
    // start() on this PCI device, and ArcXe could not read the display until this returned. So the wait is short
    // and the confirmation optional.
    uint32_t engineMs = 1500;
    PE_parse_boot_argn("arcxefb-engine-ms", &engineMs, sizeof(engineMs));
    if (engineMs > 10000) engineMs = 10000;
    ArcXeBootDisplay bd;
    if (askArcXe(pci, &bd, engineMs)) {
        if (bd.state != kArcXeBootDisplayValid) {
            FBLOG("ArcXe is up but shows no running pipe on this card - leaving the firmware framebuffer");
            return false;
        }
        verdict = arcxefb_check_engine(&fGeom, &bd.info);
        if (verdict != ARCXEFB_OK) {
            FBLOG("%s (pipe %c: %ux%u stride %u at %#llx) - leaving the firmware framebuffer",
                  arcxefb_verdict_text(verdict), 'A' + bd.pipe, bd.info.planeWidth, bd.info.planeHeight,
                  bd.info.strideBytes, (unsigned long long)bd.info.phys);
            return false;
        }
        fEngineConfirmed = true;
    }
    FBLOG("firmware framebuffer %ux%u rowBytes %u at %#llx in BAR %u (%s)", fGeom.width, fGeom.height,
          fGeom.rowBytes, (unsigned long long)fGeom.phys, fGeom.bar,
          fEngineConfirmed ? "confirmed by the display engine" : "from the boot console, engine not read in time");
    return true;
}

// arcxefb=2, and the console is not in the card's BARs: is it wholly inside a memory range of another display
// adapter (PCI class 03)? Read from the registry only. That adapter must have no framebuffer of its own yet (Apple's
// would then already be driving the same memory); ArcXeConsoleHolder keeps it so once this one has started.
bool ArcXeIntelFramebuffer::findForeignConsole(IOPCIDevice *card, const PE_Video &v)
{
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
    OSSafeReleaseNULL(match);
    int verdict = ARCXEFB_OUTSIDE_BARS;
    unsigned adapters = 0;
    while (it) {
        IOPCIDevice *other = OSDynamicCast(IOPCIDevice, it->getNextObject());
        if (!other) break;
        if (other == card || ((pciProperty32(other, "class-code") >> 16) & 0xff) != 0x03) continue;
        adapters++;
        arcxefb_bar bars[8];
        const unsigned n = deviceBars(other, bars, 8);
        verdict = arcxefb_check_console_on((uint64_t)v.v_baseAddr, v.v_width, v.v_height, v.v_rowBytes, v.v_depth,
                                           nullptr, 0, bars, n, 1, &fGeom);
        if (verdict != ARCXEFB_OK) continue;
        fConsoleAdapter = other;
        fConsoleAdapter->retain();
        break;
    }
    OSSafeReleaseNULL(it);
    if (!fConsoleAdapter) {
        FBLOG("%s; nor of the %u other display adapter(s) (arcxefb=2) - leaving the firmware framebuffer",
              arcxefb_verdict_text(ARCXEFB_OUTSIDE_BARS), adapters);
        return false;
    }
    const uint32_t ven = pciProperty32(fConsoleAdapter, "vendor-id"), dev = pciProperty32(fConsoleAdapter, "device-id");
    bool hasFramebuffer = false;
    if (OSIterator *kids = fConsoleAdapter->getChildIterator(gIOServicePlane)) {
        while (OSObject *o = kids->getNextObject()) {
            if (OSDynamicCast(IOFramebuffer, o)) hasFramebuffer = true;
        }
        kids->release();
    }
    if (hasFramebuffer) {
        FBLOG("the boot console is on another display adapter (%04x:%04x %s), which already has a framebuffer of its "
              "own - leaving it", ven & 0xffff, dev & 0xffff, fConsoleAdapter->getName());
        OSSafeReleaseNULL(fConsoleAdapter);
        return false;
    }
    FBLOG("the boot console is on another display adapter (%04x:%04x %s): %ux%u rowBytes %u at %#llx in its memory "
          "range %u - adopted as this card's display (arcxefb=2; the display engine has no part in it)",
          ven & 0xffff, dev & 0xffff, fConsoleAdapter->getName(), fGeom.width, fGeom.height, fGeom.rowBytes,
          (unsigned long long)fGeom.phys, fGeom.bar);
    return true;
}

bool ArcXeIntelFramebuffer::start(IOService *provider)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return false;
    // (whatever comes of this start, the holder of another adapter must not wait for it in vain)
    struct Decided {
        bool ok = false;
        ~Decided() { if (!ok) gFbState = kFbDeclined; }
    } decided;

    // WhateverGreen copies the boot screen out of the old framebuffer's mapping when a new framebuffer opens; with
    // the firmware framebuffer gone that mapping is too, and the Mac panics, unless gfxrst=4 tells it not to
    // (documented by the reference project, docs/TROUBLESHOOTING.md).
    if (const OSSymbol *weg = OSSymbol::withCString("WhateverGreen")) {
        const bool loaded = OSMetaClass::getMetaClassWithName(weg) != nullptr;
        weg->release();
        uint32_t gfxrst = 0;
        PE_parse_boot_argn("gfxrst", &gfxrst, sizeof(gfxrst));
        if (loaded && gfxrst != 4) {
            FBLOG("WhateverGreen is loaded without boot-arg gfxrst=4 - leaving the firmware framebuffer");
            return false;
        }
    }

    // Is the card there? (It can drop off the bus early in a boot: then it reads all ones, and this framebuffer
    // would publish a display on nothing.)
    // (one read first: a card that is gone makes each read wait for a completion timeout)
    FBLOG("%s start: asking the card", ARCXEFB_VERSION);
    const uint16_t vendor = pci->configRead16(kIOPCIConfigVendorID);
    if (vendor != 0x8086) {
        FBLOG("the card does not answer (vendor %04x) - leaving the firmware framebuffer", vendor);
        return false;
    }
    const uint16_t device = pci->configRead16(kIOPCIConfigDeviceID), command = pci->configRead16(kIOPCIConfigCommand);
    if (command == 0xffff) {
        FBLOG("the card does not answer (device %04x command %04x) - leaving the firmware framebuffer", device, command);
        return false;
    }
    FBLOG("the card answers: %04x:%04x command %04x", vendor, device, command);
    // The firmware leaves memory decoding on. Only if it is not: a 16-bit write of the command register just read
    // (not setMemoryEnable, which rewrites command and status from a 32-bit read and would also clear the status
    // register's error bits).
    if (!(command & kIOPCICommandMemorySpace)) pci->configWrite16(kIOPCIConfigCommand, command | kIOPCICommandMemorySpace);
    if (!adoptFirmwareFramebuffer(pci)) return false;
    // What was adopted, for ArcXe's display pipe (arcxe_bridge.h), before the framebuffer is registered.
    setProperty("ArcXeFBVersion", ARCXEFB_VERSION);
    setProperty(ARCXEFB_PROP_FOREIGN, fGeom.foreign ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty(ARCXEFB_PROP_PHYSICAL, (unsigned long long)fGeom.phys, 64);
    setProperty(ARCXEFB_PROP_WIDTH, (unsigned long long)fGeom.width, 32);
    setProperty(ARCXEFB_PROP_HEIGHT, (unsigned long long)fGeom.height, 32);
    setProperty(ARCXEFB_PROP_ROWBYTES, (unsigned long long)fGeom.rowBytes, 32);
    if (!IOFramebuffer::start(provider)) {
        FBLOG("IOFramebuffer's start refused - leaving the firmware framebuffer");
        OSSafeReleaseNULL(fConsoleAdapter);
        return false;
    }
    decided.ok = true;
    gForeignPhys = fGeom.foreign ? fGeom.phys : 0;
    gFbState = fGeom.foreign ? kFbForeign : kFbOnCard;

    setProperty("ArcXeFBEngineConfirmed", fEngineConfirmed ? kOSBooleanTrue : kOSBooleanFalse);

    // One call object, re-armed from its own handler: a vblank never queues a second one.
    fVblCall = thread_call_allocate_with_options(&ArcXeIntelFramebuffer::vblFire, this, THREAD_CALL_PRIORITY_HIGH,
                                                 THREAD_CALL_OPTIONS_ONCE);
    if (fVblCall) {
        uint64_t period;
        nanoseconds_to_absolutetime(kFrameNs, &period);
        fVblNext = mach_absolute_time() + period;
        thread_call_enter_delayed(fVblCall, fVblNext);
    }
    FBLOG("%s: %ux%u published, vblank %s", ARCXEFB_VERSION, fGeom.width, fGeom.height,
          fVblCall ? "timer at 60 Hz" : "NOT available");
    return true;
}

// Called once, by IOFramebuffer::open(), with IOGraphics' gates held, when the framebuffer is first opened. As in
// IONDRVFramebuffer (enableController -> initForPM): register the power driver here, where IOFramebuffer's controller
// exists to carry the state changes, hold the highest state until the display's objects join below (the clamp), and
// ask for no less than doze. IOFramebuffer::setPowerState (not overridden in effect) then does the work and
// acknowledges through its controller, which sets kIODriverPowerAttribute on this framebuffer (accepted below).
// Nothing here may fail: a framebuffer whose enableController fails is dead for good.
IOReturn ArcXeIntelFramebuffer::enableController()
{
    if (!fPowerRegistered) {
        const IOReturn r = registerPowerDriver(this, gPowerStates, kPowerStateCount);
        if (r == kIOReturnSuccess) {
            fPowerRegistered = true;
            temporaryPowerClampOn();
            changePowerStateTo(kPowerDoze);
        }
        setProperty("ArcXeFBPowerDriver", fPowerRegistered ? kOSBooleanTrue : kOSBooleanFalse);
        FBLOG("power driver %s (%#x): states off, doze, on", fPowerRegistered ? "registered" : "NOT registered", r);
    }
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::setPowerState(unsigned long ordinal, IOService *device)
{
    FBLOG("power state %lu asked (now %u)", ordinal, (unsigned)getPowerState());
    return IOFramebuffer::setPowerState(ordinal, device);
}

void ArcXeIntelFramebuffer::stop(IOService *provider)
{
    fStopping = true;
    FBLOG("stop");
    if (fVblCall) {
        // The handler re-arms itself; fStopping ends that. Then cancel until the call is neither queued nor running,
        // which is when thread_call_free accepts it. (thread_call_cancel_wait is not exported to kexts on macOS 26.)
        thread_call_cancel(fVblCall);
        while (!thread_call_free(fVblCall)) {
            thread_call_cancel(fVblCall);
            IOSleep(5);
        }
        fVblCall = nullptr;
    }
    IOFramebuffer::stop(provider);
    gFbState = kFbDeclined;
    OSSafeReleaseNULL(fConsoleAdapter);
}

// --- ArcXeConsoleHolder ------------------------------------------------------------------------------------------
//
// With arcxefb=2, on a display adapter that is not Intel's and has the boot console in one of its memory ranges: it
// takes the adapter's IOFramebuffer match category (probe score above IONDRVFramebuffer's), so that Apple's firmware
// framebuffer does not start on the adapter while ArcXeIntelFramebuffer shows the same memory from the card. It
// holds only what ArcXeIntelFramebuffer has really published: start() waits (10 s at most) for that framebuffer to
// say so and declines otherwise, after which IOKit gives the adapter to IONDRVFramebuffer as if this kext were not
// there. It reads and writes nothing of the adapter and is no framebuffer itself.
class ArcXeConsoleHolder : public IOService {
    OSDeclareDefaultStructors(ArcXeConsoleHolder)

    static bool consoleHere(IOPCIDevice *pci, arcxefb_geom *g);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(ArcXeConsoleHolder, IOService)

bool ArcXeConsoleHolder::consoleHere(IOPCIDevice *pci, arcxefb_geom *g)
{
    PE_Video v {};
    if (getPlatform()->getConsoleInfo(&v) != kIOReturnSuccess) return false;
    arcxefb_bar bars[8];
    const unsigned n = deviceBars(pci, bars, 8);
    return arcxefb_check_console((uint64_t)v.v_baseAddr, v.v_width, v.v_height, v.v_rowBytes, v.v_depth, bars, n, g) ==
           ARCXEFB_OK;
}

IOService *ArcXeConsoleHolder::probe(IOService *provider, SInt32 *score)
{
    if (version_major != 24 && version_major != 25) return nullptr;
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;
    char flag[8];
    if (PE_parse_boot_argn("-arcxeoff", flag, sizeof(flag))) return nullptr;
    if (fbMode() != 2) return nullptr;
    // (never an Intel adapter: the card itself is ArcXeIntelFramebuffer's, a processor's GPU has drivers of Apple's)
    if ((pciProperty32(pci, "vendor-id") & 0xffff) == 0x8086) return nullptr;
    if (((pciProperty32(pci, "class-code") >> 16) & 0xff) != 0x03) return nullptr;
    arcxefb_geom g {};
    if (!consoleHere(pci, &g)) return nullptr;
    return IOService::probe(provider, score);
}

bool ArcXeConsoleHolder::start(IOService *provider)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    arcxefb_geom g {};
    if (!pci || !consoleHere(pci, &g)) return false;
    uint32_t state = kFbUndecided;
    for (unsigned t = 0; t < 100; t++) {
        state = gFbState;
        if (state != kFbUndecided) break;
        IOSleep(100);
    }
    if (state != kFbForeign || gForeignPhys != g.phys) {
        FBLOG("holder: ArcXeIntelFramebuffer %s the console on %s - leaving this adapter to the firmware framebuffer",
              state == kFbUndecided ? "did not come to publish" : state == kFbDeclined ? "declined" :
              "publishes another picture than", pci->getName());
        return false;
    }
    if (!IOService::start(provider)) return false;
    setProperty("ArcXeFBVersion", ARCXEFB_VERSION);
    setProperty(ARCXEFB_PROP_PHYSICAL, (unsigned long long)g.phys, 64);
    FBLOG("holder: %s (%04x:%04x) is held: its console at %#llx is shown by ArcXeIntelFramebuffer on the card, and "
          "Apple's firmware framebuffer stays off it", pci->getName(), pciProperty32(pci, "vendor-id") & 0xffff,
          pciProperty32(pci, "device-id") & 0xffff, (unsigned long long)g.phys);
    return true;
}

void ArcXeIntelFramebuffer::vblFire(thread_call_param_t p0, thread_call_param_t)
{
    ArcXeIntelFramebuffer *me = (ArcXeIntelFramebuffer *)p0;
    if (me->fStopping) return;
    // (each read once: unregisterInterrupt may clear them meanwhile)
    const IOFBInterruptProc proc = me->fVbl.proc;
    OSObject *const target = me->fVbl.target;
    void *const ref = me->fVbl.ref;
    if (proc && me->fVbl.on && mach_absolute_time() >= me->fVblArmAt && me->haveVBLService && me->pagingState &&
        me->getPowerState() == kPowerOn) {
        if (!me->fVblFirstLogged) {
            me->fVblFirstLogged = true;
            FBLOG("first vblank delivered");
        }
        proc(target, ref);
    }

    uint64_t period;
    nanoseconds_to_absolutetime(kFrameNs, &period);
    const uint64_t now = mach_absolute_time();
    uint64_t next = me->fVblNext + period;
    if (next <= now) next = now + period;       // fell behind: restart the cadence instead of firing a burst
    me->fVblNext = next;
    if (!me->fStopping) thread_call_enter_delayed(me->fVblCall, next);
}

IODeviceMemory *ArcXeIntelFramebuffer::getApertureRange(IOPixelAperture aperture)
{
    if (aperture != kIOFBSystemAperture) return nullptr;
    return IODeviceMemory::withRange((IOPhysicalAddress)fGeom.phys, (IOPhysicalLength)fGeom.bytes);
}

IOReturn ArcXeIntelFramebuffer::getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info)
{
    if (mode != kModeID || !info) return kIOReturnBadArgument;
    bzero(info, sizeof(*info));
    info->nominalWidth = fGeom.width;
    info->nominalHeight = fGeom.height;
    info->refreshRate = 60 << 16;
    info->maxDepthIndex = 0;
    info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                      IOPixelInformation *info)
{
    if (mode != kModeID || depth != 0 || aperture != kIOFBSystemAperture || !info) return kIOReturnUnsupportedMode;
    bzero(info, sizeof(*info));
    info->bytesPerRow = fGeom.rowBytes;
    info->bitsPerPixel = 32;
    info->pixelType = kIORGBDirectPixels;
    info->componentCount = 3;
    info->bitsPerComponent = 8;
    info->componentMasks[0] = 0x00FF0000;
    info->componentMasks[1] = 0x0000FF00;
    info->componentMasks[2] = 0x000000FF;
    strlcpy(info->pixelFormat, IO32BitDirectPixels, sizeof(info->pixelFormat));
    info->activeWidth = fGeom.width;
    info->activeHeight = fGeom.height;
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info)
{
    if (mode != kModeID || !info) return kIOReturnUnsupportedMode;
    bzero(info, sizeof(*info));
    info->appleTimingID = kIOTimingIDInvalid;   // the firmware's timing, which this stage does not read
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref,
                                           void **interruptRef)
{
    Irq *irq = type == kIOFBVBLInterruptType ? &fVbl : type == kIOFBConnectInterruptType ? &fConnect : nullptr;
    if (!irq) return kIOReturnUnsupported;
    irq->target = target;
    irq->ref = ref;
    if (irq == &fVbl) {
        // IOFramebuffer::open() makes the event sources handleVBL uses (unchecked) only after this returns.
        uint64_t grace;
        nanoseconds_to_absolutetime(250ull * 1000 * 1000, &grace);
        fVblArmAt = mach_absolute_time() + grace;
    }
    irq->proc = proc;
    // Enabled from the start: IOFramebuffer's throttle expects it (one vblank, then it disables the interrupt
    // and enables it again 5 s later; nothing else enables it first).
    irq->on = true;
    if (interruptRef) *interruptRef = irq;
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::unregisterInterrupt(void *interruptRef)
{
    if (interruptRef != &fVbl && interruptRef != &fConnect) return kIOReturnBadArgument;
    Irq *irq = (Irq *)interruptRef;
    irq->on = false;
    irq->proc = nullptr;
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::setInterruptState(void *interruptRef, UInt32 state)
{
    if (interruptRef != &fVbl && interruptRef != &fConnect) return kIOReturnBadArgument;
    ((Irq *)interruptRef)->on = state != 0;
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value)
{
    if (attribute == kIOWindowServerActiveAttribute) {
        if (value) *value = 1;
        return kIOReturnSuccess;
    }
    return IOFramebuffer::getAttribute(attribute, value);
}

IOReturn ArcXeIntelFramebuffer::setAttribute(IOSelect attribute, uintptr_t value)
{
    if (attribute == kIOWindowServerActiveAttribute) return kIOReturnSuccess;
    if (attribute == kIOPowerAttribute) {
        // Nothing to switch: the display engine is the firmware's. IOGraphics still expects its notifications
        // around the change and a success.
        if (!value) handleEvent(kIOFBNotifyWillPowerOff);
        const IOReturn r = IOFramebuffer::setAttribute(attribute, value);
        if (value) handleEvent(kIOFBNotifyDidPowerOn);
        return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
    }
    if (attribute == kIODriverPowerAttribute || attribute == kIOPowerStateAttribute) {
        // IOFramebuffer's controller carrying a power state change to the driver (IONDRVFramebuffer switches its NDRV
        // here): nothing to switch, the display engine is the firmware's.
        FBLOG("%s %lu", attribute == kIODriverPowerAttribute ? "driver power" : "power state attribute",
              (unsigned long)value);
        return kIOReturnSuccess;
    }
    return IOFramebuffer::setAttribute(attribute, value);
}

IOReturn ArcXeIntelFramebuffer::getAttributeForConnection(IOIndex index, IOSelect attribute, uintptr_t *value)
{
    if (index != 0) return kIOReturnBadArgument;
    switch (attribute) {
    case kConnectionEnable:
    case kConnectionCheckEnable:
        if (value) *value = 1;
        return kIOReturnSuccess;
    case kConnectionFlags:
        if (value) *value = 0;
        return kIOReturnSuccess;
    case kConnectionSupportsHLDDCSense:
    case kConnectionSupportsAppleSense:
    case kConnectionSupportsLLDDCSense:
        return kIOReturnUnsupported;            // no EDID yet: macOS treats it as an unknown display
    default:
        return IOFramebuffer::getAttributeForConnection(index, attribute, value);
    }
}

IOReturn ArcXeIntelFramebuffer::setAttributeForConnection(IOIndex index, IOSelect attribute, uintptr_t value)
{
    switch (attribute) {
    case kConnectionPower:
    case kConnectionFlags:
    case kConnectionProbe:
        return kIOReturnSuccess;
    default:
        return IOFramebuffer::setAttributeForConnection(index, attribute, value);
    }
}
