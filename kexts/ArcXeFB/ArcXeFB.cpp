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
// The monitor's modes (0.5.0). The picture adopted has one mode, the firmware's. When ArcXe has lit the monitor
// itself, with its framebuffer in the same memory (ArcXe 0.18.0, display-takeover=1), it says so (arcxe_bridge.h,
// ARCXEFB_FN_DISPLAY) and hands over the monitor's list of modes and its EDID. From then on this framebuffer
// offers those modes (arcxefb_modes.h), answers DDC with the EDID, and tells IOGraphics that the connection
// changed, so that macOS reads the display anew: a named monitor with its resolutions and refresh rates in System
// Settings. A mode macOS sets goes to ArcXe (ARCXE_FN_DISPLAY_SET_MODE), which lights it; every mode's
// framebuffer begins at the address of the adopted one, with its own size and row length, so the aperture's
// address never changes and IOFramebuffer maps it anew after each mode set as it always does. The pointer is
// taken off the screen for the length of a mode set. Still nothing here writes the display engine.
// Two things about when and how the list changes, both learned from a WindowServer that aborted at every start
// (CoreDisplay's build_mode_list_if_needed, "ModeInfoCount is < 1", macOS 26.7.3) when the change had been made at
// boot before it ran: a WindowServer that starts still asks about the adopted mode by its number, so that number
// stays answered after the change (it stands for the mode that was lit at the change, and is not listed); and the
// change itself waits until a WindowServer has had its connection open for five seconds, so that it comes to a
// running WindowServer as a monitor plugged in does, which is the case that was seen to work.
//
// A second monitor (0.6.0). macOS has one IOFramebuffer for each display. When ArcXe's config asks for a second
// head (display-heads=2) it asks this framebuffer, early at boot, for a second object of this class on the same
// PCI device (arcxe_bridge.h, ARCXEFB_FN_SECOND_HEAD), so that WindowServer finds two framebuffers when it starts.
// The second one adopts no picture, is not the console, and answers "nothing connected" (IOGraphics then keeps it
// offline and asks it little: one placeholder mode that is never set). It does have video memory from its making,
// which ArcXe names in the request: where its screen will be, in the card's BAR 2, at one address for every mode.
// It must: CoreDisplay maps every framebuffer's video memory while WindowServer starts, connected or not, and
// drops one it cannot map (seen: "Failed to create FB 2 of 2 (Failed to map VRAM)"). When ArcXe has lit the
// second monitor on its head 1, in that memory, it hands that framebuffer what it hands the first (the monitor's
// modes, its EDID, the screen). From the connection-change interrupt on, that framebuffer is online and
// is to macOS what the first is after its own change: a named monitor whose modes ArcXe sets. Everything else in
// this file is the same code for both; fHead says which one an object is. The two do not declare a dependency
// (no IOFBDependentID): IOGraphics gives each a controller of its own, so a change of the second monitor's
// connection is processed for that framebuffer alone and the first display is not built anew with it.
//
// A third monitor (0.9.0): ArcXe's config display-heads=3 asks the first framebuffer for a third object as it asks
// for the second (the request names head 2, and its memory is the 32 MiB behind the second's), and everything said of
// the second above holds for it. The first one keeps both; a third is made only once the second is there.
//
// A fourth monitor (0.11.0): display-heads=4 asks for a fourth object the same way (head 3, the 32 MiB behind the
// third's), made only once the third is there.
//
// The pointer on the card's cursor plane (0.8.0). With display-flip=1 in ArcXe's config a frame of the desktop is
// shown from the buffer the card drew it into, which this screen's memory is no part of: a pointer drawn into that
// memory would not be seen. So before the pointer is drawn it is offered to ArcXe (arcxe_bridge.h, ARCXE_FN_CURSOR),
// which puts it on the head's cursor plane if it lit that head and frames may be flipped; then none is drawn here.
// Where ArcXe does not take it, everything is as in 0.4.0 to 0.7.0.
//
// Hot-plug (0.7.0). A framebuffer that has a monitor's modes is told by ArcXe when that monitor is unplugged
// (arcxe_bridge.h, ARCXEFB_FN_UNPLUGGED) and when a monitor is on its head again (ARCXEFB_FN_REPLUGGED: the same
// one or another, lit by ArcXe in the same memory, with its modes and EDID). For the first it answers "nothing
// connected" from then on and calls the connection-change interrupt: IOGraphics takes it offline and macOS has one
// display less. It keeps its lists and its memory meanwhile, so that whoever still asks about a mode is answered.
// For the second it takes the new lists in place of the old, the size that is lit, answers "connected" and calls
// the interrupt again: what worked for the second framebuffer's first monitor. (The second can come without the
// first: ArcXe never says "unplugged" of the last display macOS has, because WindowServer aborts when it has
// none. The lists are then replaced with the display connected throughout, as at the first word.) A mode number the new list has not
// (the monitor before had it) answers as the mode that is lit, like the adopted mode's number, for the reason
// given above. The change of lists keeps the five seconds' distance from a WindowServer's start that the first
// one keeps. The screen's address and the memory behind it never change.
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
#include <IOKit/IOLocks.h>
#include <pexpert/pexpert.h>
#include <kern/thread_call.h>
#include <kern/task.h>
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
#include "arcxe_cursor.h"
#include "arcxefb_modes.h"

#define ARCXEFB_VERSION "0.11.0"

// Two of IOGraphics' own values, from its published source (IOGraphicsTypesPrivate.h), not in the SDK's headers:
// the attribute IOFramebuffer sets on its power thread when the "low power" aggressiveness changes, and that
// aggressiveness. powerStateChange says why they are used here.
static const IOSelect kArcXeFBSpeedAttribute = ' dgs';                         // kIOFBSpeedAttribute
static const unsigned long kArcXeFBLowPowerAggressiveness =
    (unsigned long)(uint32_t)iokit_family_err(sub_iokit_graphics, 1);           // kIOFBLowPowerAggressiveness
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
    if (current_task() != kernel_task) return 0;
    vnode_t root = vfs_rootvnode();
    if (!root) return ENOENT;
    vnode_put(root);
    vfs_context_t ctx = vfs_context_create(nullptr);
    if (!ctx) return ENOMEM;
    vnode_t vp = NULLVP;
    int err = vnode_open(kTracePath, FWRITE | O_CREAT | O_APPEND, 0644, 0, &vp, ctx);
    if (err) {
        vfs_context_rele(ctx);
        return err;
    }
    int resid = 0;
    err = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)text, (int)len, 0, UIO_SYSSPACE,
                  IO_NODELOCKED | IO_APPEND | IO_SYNC | IO_UNIT, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
    if (!err && resid) err = EIO;
    if (!err) {
        VNOP_FSYNC(vp, MNT_WAIT, ctx);
        VNOP_IOCTL(vp, F_FULLFSYNC, (caddr_t)nullptr, 0, ctx);
    }
    vnode_close(vp, FWRITE, ctx);
    vfs_context_rele(ctx);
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

// boot-arg arcxefb10bit: 0 (default) 8-bit XRGB8888, 1 opt-in 10-bit XRGB2101010.
bool fb10Bit()
{
    uint32_t on = 0;
    PE_parse_boot_argn("arcxefb10bit", &on, sizeof(on));
    return on == 1;
}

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

const IODisplayModeID kModeID = ARCXEFB_MODE_ADOPTED;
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
    // Which of ArcXe's heads this framebuffer shows: 0, the one on the picture a firmware lit (matched by IOKit),
    // or 1 to 3, a further monitor's (made by the first: makeSecondHead). A further one is offline until ArcXe has
    // lit its monitor and said so; fOnline is what IOGraphics is told of the connection.
    uint32_t fHead = 0;
    volatile bool fOnline = true;
    volatile bool fStarted = false;             // start() has ended well
    static const uint32_t kHeads = ARCXE_DISPLAY_HEADS;
    ArcXeIntelFramebuffer *fExtra[kHeads] = {}; // on the first: the further ones by head, once asked for (retained)
    bool fExtraMaking[kHeads] = {};             // ... and that somebody is making one now (both under fModeLock)
    IOReturn makeSecondHead(ArcXeFBSecondHead *req);
    uint64_t fPlaceCapacity = 0;                // on a further one: how much memory its screen has for any mode
    static const char *headWordOf(uint32_t head) { return head == 1 ? "second" : head == 2 ? "third" : head == 3 ? "fourth" : "first"; }
    const char *headWord() const { return headWordOf(fHead); }
    // (what begins a log line of a further monitor's framebuffer, so that the trace says which of four it is)
    const char *tag() const { return fHead == 1 ? "second monitor: " : fHead == 2 ? "third monitor: " : fHead == 3 ? "fourth monitor: " : ""; }
    bool fEngineConfirmed = false;      // ArcXe's display read agreed (a confirmation, not a prerequisite)
    IOPCIDevice *fConsoleAdapter = nullptr;     // the other adapter the console is on (arcxefb=2), retained
    bool fPowerRegistered = false;      // the power driver is registered (enableController)
    // System sleep and wake (0.10.0; see powerStateChange). fPowerSeen: the last power state IOFramebuffer set on
    // IOGraphics' power thread (-1: none yet). fWakeOwed: woken from sleep, IOGraphics not yet told (it is told on
    // that thread only, once ArcXe has the card back); fWakeCall looks for ArcXe from a thread of its own.
    int fPowerSeen = -1;
    volatile bool fWakeOwed = false;
    volatile bool fDisplayAsleep = false;
    bool fSystemAsleep = false;
    volatile uint64_t fHwVblSeenAt = 0;
    volatile uint32_t fHwVblCount = 0;
    thread_call_t fWakeCall = nullptr;
    uint64_t fWakeOwedAt = 0;               // (mach_absolute_time)
    uint32_t fWakeLooks = 0, fWakeKicks = 0;
    uint32_t fSleepsSeen = 0, fWakesSeen = 0, fWakesLate = 0;
    void powerStateChange(uint32_t to);
    void callDisplayPower(bool on, bool force = false);
    void publishConnectorProps(const ArcXeFBDisplay *d);
    void wakeTell(const char *how);
    bool arcxeAwake();
    void wakeArm(uint32_t ms);
    void powerPublish();
    static void wakeWork(thread_call_param_t p0, thread_call_param_t p1);

    // The pointer (arcxe_cursor.h): this framebuffer says it has a hardware cursor and composites the pointer onto
    // the screen's memory itself. fCursor is NULL when it does not (boot-arg arcxefbcursor=0, or no memory).
    IOLock *fCursorLock = nullptr;          // held by whoever writes the screen's memory with the pointer in mind
    IOSimpleLock *fCursorPend = nullptr;    // the latest wish (image, place), set where nothing may wait. Never
                                            // taken at interrupt level (IOGraphics calls from threads), so
                                            // interrupts stay on: no symbol outside the supported KPIs is needed
    arcxe_cursor *fCursor = nullptr;        // under fCursorLock
    uint32_t *fCursorConv = nullptr;        // convertCursorImage writes here (IOGraphics serializes setCursorImage)
    uint32_t *fCursorStage = nullptr;       // the latest image: under fCursorPend, with the five below
    uint32_t fStageW = 0, fStageH = 0, fStageGen = 0;
    int32_t fPendX = 0, fPendY = 0;
    bool fPendVisible = false;
    uint32_t fCursorGen = 0;                // the image in fCursor (under fCursorLock)
    thread_call_t fCursorCall = nullptr;
    IOMemoryMap *fCursorMap = nullptr;      // the screen's memory, write-combining, for the pointer alone
    arcxe_cursor_screen fCursorScreen {};
    volatile uint32_t fPipeWriter = 0;      // ArcXe's display pipe writes the frames (and keeps the pointer on them)
    volatile uint64_t fCursorImages = 0, fCursorImagesRefused = 0, fCursorMoves = 0;
    uint64_t fCursorReported = ~0ull;
    uint32_t fCursorTicks = 0;
    uint32_t fCursorWatchRow = 0;
    // The card's cursor plane (0.8.0; arcxe_bridge.h, ARCXE_FN_CURSOR): ArcXe is asked to take the pointer before
    // it is drawn here. All of it under fCursorLock, on cursorWork's thread.
    IOService *fCursorArcXe = nullptr;      // the ArcXe service, retained, once found
    const OSSymbol *fCursorFn = nullptr;
    bool fPlanePointer = false;             // the plane has the pointer: none is drawn on the screen's memory
    uint32_t fPlaneGen = 0;                 // the image ArcXe was last handed (a fCursorGen)
    bool fPlaneGenValid = false;
    volatile uint64_t fPlaneTaken = 0, fPlaneNotTaken = 0;
    bool cursorToPlane(int32_t x, int32_t y, bool visible);
    // The monitor's modes (arcxefb_modes.h), once ArcXe has lit the monitor itself and said so. fModeLock: fDisp,
    // fJoined, fCurIndex and the size in fGeom, for the short time one of them is read or changed. Never held
    // across a call into ArcXe or IOGraphics.
    IOLock *fModeLock = nullptr;
    ArcXeFBDisplay *fDisp = nullptr;        // what ArcXe said: the monitor's modes, its EDID, the memory for them
    volatile bool fJoined = false;          // the lists are the monitor's (fDisp is there some time before: "armed")
    uint32_t fAliasIndex = 0;               // the monitor's mode the adopted mode's number stands for since then
    volatile uint64_t fServerAt = 0;        // when a WindowServer last opened its connection (0: none has)
    thread_call_t fJoinCall = nullptr;      // makes the change once WindowServer has been there long enough
    static void joinWork(thread_call_param_t p0, thread_call_param_t p1);
    void joinSchedule();
    const ArcXeDisplayMode *monitorMode(IODisplayModeID mode, uint32_t *index);
    bool fListMonitor = false;              // which list the last getDisplayModeCount counted (see getDisplayModes)
    uint32_t fCurIndex = 0;                 // which of the monitor's modes is lit, from 1
    // Scaled modes (0.11.0; arcxefb_modes.h): the timings macOS installed, each one of the monitor's modes with a
    // framebuffer of another size that ArcXe has the pipe's scaler fit to it. Under fModeLock. fCurScaled: the number
    // of the one that is lit (0: the framebuffer has the lit mode's own size). fListScaled: how many of them the
    // last getDisplayModeCount counted.
    arcxefb_scaled fScaled {};
    uint32_t fCurScaled = 0, fListScaled = 0, fListBase = 0;
    uint32_t fScaledAskedYes = 0, fScaledAskedNo = 0;       // timings macOS asked about: taken, not
    bool fScalerOn = true;                                   // (boot argument arcxefbscale=0: no scaled modes)
    const ArcXeDisplayMode *anyMode(IODisplayModeID mode, uint32_t *index, uint32_t *width, uint32_t *height, bool *scaled);
    void publishScaler();
    static bool timingOf(const void *description, IOByteCount size, arcxefb_timing *out);
    volatile uint64_t fFrameNs = 0;         // the vblank timer's period: the lit mode's (0: 60 Hz)
    uint32_t fModeSets = 0, fModeSetFailures = 0;
    uint8_t *fCursorBase = nullptr;         // the pointer's mapping of the screen (fCursorScreen.base while it draws)
    IOReturn displayJoined(const ArcXeFBDisplay *in);
    // Hot-plug (0.7.0), under fModeLock: the monitor that is to take the place of the one in fDisp (told by
    // ArcXe; taken at the next joinWork that is far enough from a WindowServer's start), that IOGraphics is to be
    // told of a connection change, and how often the lists were replaced.
    ArcXeFBDisplay *fNext = nullptr;
    bool fTellPending = false;
    uint32_t fReplaced = 0, fUnplugs = 0, fReplugs = 0;
    IOReturn displayUnplugged(const ArcXeFBUnplugged *in);
    IOReturn displayReplugged(const ArcXeFBDisplay *in);
    IOReturn setMonitorMode(IODisplayModeID mode);
    void cursorSuspend();
    void cursorResume(uint32_t width, uint32_t height, uint32_t rowBytes);
    void publishScreen();
    IOService *copyArcXe();

    bool cursorSetUp();
    void cursorTearDown();
    void cursorTick();
    static void cursorWork(thread_call_param_t p0, thread_call_param_t p1);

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
    bool isConsoleDevice() override { return fHead == 0; }
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override;
    IODeviceMemory *getVRAMRange() override;
    const char *getPixelFormats() override { return fb10Bit() ? kIO30BitDirectPixels "\0" : IO32BitDirectPixels "\0"; }
    IOItemCount getDisplayModeCount() override;
    IOReturn getDisplayModes(IODisplayModeID *modes) override;
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override;
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                 IOPixelInformation *info) override;
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override;
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override {
        return getCurrentDisplayMode(mode, depth);
    }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override;
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override;
    // Scaled modes (0.11.0): macOS asks whether a timing with a framebuffer of another size can be shown, and hands
    // over the ones it installs (arcxefb_modes.h, "Scaled modes").
    IOReturn validateDetailedTiming(void *description, IOByteCount descripSize) override;
    IOReturn setDetailedTimings(OSArray *array) override;
    IOReturn connectFlags(IOIndex connectIndex, IODisplayModeID mode, IOOptionBits *flags) override;
    bool hasDDCConnect(IOIndex connectIndex) override;
    IOReturn getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType, IOOptionBits options, UInt8 *data,
                         IOByteCount *length) override;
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

    IOReturn setCursorImage(void *cursorImage) override;
    IOReturn setCursorState(SInt32 x, SInt32 y, bool visible) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *p1, void *p2, void *p3,
                                  void *p4) override;
    IOReturn newUserClient(task_t owningTask, void *security_id, UInt32 type, IOUserClient **handler) override;
    void free() override;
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
        bool ok = false, mine = true;
        ~Decided() { if (!ok && mine) gFbState = kFbDeclined; }
    } decided;
    decided.mine = fHead == 0;              // (the second monitor's framebuffer decides nothing about the console)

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
    if (fHead == 0) {
        if (!adoptFirmwareFramebuffer(pci)) return false;
    } else {
        // A further monitor's: no picture yet, but the memory its screen will be in (makeSecondHead set where:
        // CoreDisplay maps a framebuffer's video memory when WindowServer starts, connected or not). A size for
        // the one placeholder mode it has until ArcXe lights its monitor; nothing is ever shown at it.
        const uint64_t phys = fGeom.phys;
        bzero(&fGeom, sizeof(fGeom));
        fGeom.phys = phys;
        fGeom.width = 1024;
        fGeom.height = 768;
        fGeom.rowBytes = arcxe_display_row_bytes(fGeom.width);
        fGeom.bytes = (uint64_t)fGeom.rowBytes * fGeom.height;
        fGeom.resolved = 1;
        fOnline = false;
        if (!phys || (phys & PAGE_MASK) || fPlaceCapacity < fGeom.bytes || fPlaceCapacity > (1ull << 30)) return false;
        FBLOG("the %s monitor's framebuffer: no picture adopted, %llu KiB at %#llx for its screen, offline until "
              "ArcXe lights its monitor", headWord(), (unsigned long long)(fPlaceCapacity >> 10), (unsigned long long)phys);
    }
    // What was adopted, for ArcXe's display pipe (arcxe_bridge.h), before the framebuffer is registered.
    setProperty("ArcXeFBVersion", ARCXEFB_VERSION);
    {
        // (scaled modes, 0.11.0: on unless the boot argument arcxefbscale=0 says otherwise)
        uint32_t scale = 1;
        PE_parse_boot_argn("arcxefbscale", &scale, sizeof(scale));
        fScalerOn = scale != 0;
    }
    setProperty(ARCXEFB_PROP_HEAD, (unsigned long long)fHead, 32);
    setProperty(ARCXEFB_PROP_HOTPLUG, kOSBooleanTrue);
    setProperty(ARCXEFB_PROP_FOREIGN, fGeom.foreign ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty(ARCXEFB_PROP_PHYSICAL, (unsigned long long)fGeom.phys, 64);
    setProperty(ARCXEFB_PROP_WIDTH, (unsigned long long)fGeom.width, 32);
    setProperty(ARCXEFB_PROP_HEIGHT, (unsigned long long)fGeom.height, 32);
    setProperty(ARCXEFB_PROP_ROWBYTES, (unsigned long long)fGeom.rowBytes, 32);
    fModeLock = IOLockAlloc();
    fJoinCall = thread_call_allocate(&ArcXeIntelFramebuffer::joinWork, this);
    fWakeCall = thread_call_allocate(&ArcXeIntelFramebuffer::wakeWork, this);
    if (!fModeLock || !fJoinCall || !fWakeCall) return false;
    // (before IOFramebuffer's start: its open() asks kIOHardwareCursorAttribute once, and may do so at once)
    const bool pointer = cursorSetUp();
    if (!IOFramebuffer::start(provider)) {
        FBLOG("IOFramebuffer's start refused - leaving the firmware framebuffer");
        fStopping = true;
        cursorTearDown();
        OSSafeReleaseNULL(fConsoleAdapter);
        return false;
    }
    setProperty("ArcXeFBCursor", pointer ? kOSBooleanTrue : kOSBooleanFalse);
    FBLOG("the pointer: %s", pointer ? "drawn by this driver (it answers as a hardware cursor)" :
          "IOFramebuffer's software cursor (arcxefbcursor=0, or no memory for it)");
    decided.ok = true;
    if (fHead == 0) {
        setLocation("0");
        gForeignPhys = fGeom.foreign ? fGeom.phys : 0;
        gFbState = fGeom.foreign ? kFbForeign : kFbOnCard;
    }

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
    setProperty("ArcXeFBMonitorModes", kOSBooleanFalse);
    fStarted = true;
    if (fHead == 0)
        FBLOG("%s: %ux%u published, vblank %s", ARCXEFB_VERSION, fGeom.width, fGeom.height,
              fVblCall ? "timer at 60 Hz" : "NOT available");
    else
        FBLOG("%s: the %s monitor's framebuffer published, offline, vblank %s", ARCXEFB_VERSION, headWord(),
              fVblCall ? "timer at 60 Hz" : "NOT available");
    return true;
}

// ArcXe asks for a further monitor's framebuffer (arcxe_bridge.h, ARCXEFB_FN_SECOND_HEAD): a second (head 1), third
// (head 2, 0.9.0) or fourth (head 3, 0.11.0) object of this class on the same PCI device, started and registered here
// as IOKit starts and registers the first. Asked again, the one there is answered. Only the first framebuffer makes
// one, only where its picture is the card's own, and a head's only once the head before it has its own.
IOReturn ArcXeIntelFramebuffer::makeSecondHead(ArcXeFBSecondHead *req)
{
    if (!req || (req->version != 1 && req->version != ARCXEFB_SECOND_HEAD_VERSION)) return kIOReturnBadArgument;
    const uint32_t head = req->version == 1 ? 1u : req->head;
    IOService **out = (IOService **)&req->framebuffer;
    *out = nullptr;
    if (head < 1 || head >= kHeads) return kIOReturnBadArgument;
    if (fHead != 0 || fStopping || !fModeLock || !fStarted) return kIOReturnNotReady;
    // The screen's memory: whole pages inside the BAR this framebuffer's own picture is in, no part of that picture,
    // and no part of another further head's.
    {
        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, getProvider());
        const uint64_t at = req->physical, n = req->capacity;
        uint64_t barAt = 0, barLen = 0;
        bool bar = false, overlap = false;
        // (the card's memory range this framebuffer's own picture begins in, as IOPCIFamily recorded it)
        for (UInt32 i = 0; pci && !fGeom.foreign && !bar && i < pci->getDeviceMemoryCount(); i++) {
            if (IODeviceMemory *m = pci->getDeviceMemoryWithIndex(i)) {
                barAt = m->getPhysicalAddress();
                barLen = m->getLength();
                bar = fGeom.phys >= barAt && fGeom.phys - barAt < barLen;
            }
        }
        IOLockLock(fModeLock);
        for (uint32_t h = 1; h < kHeads; h++) {
            const ArcXeIntelFramebuffer *o = fExtra[h];
            if (o && h != head && at < o->fGeom.phys + o->fPlaceCapacity && o->fGeom.phys < at + n) overlap = true;
        }
        IOLockUnlock(fModeLock);
        if (!bar || !n || (at & PAGE_MASK) || (n & PAGE_MASK) || n > (1ull << 30) || at < barAt || at - barAt > barLen ||
            n > barLen - (at - barAt) || fGeom.phys < barAt || (at < fGeom.phys + fGeom.bytes && fGeom.phys < at + n) ||
            overlap) {
            FBLOG("no %s framebuffer: %llu KiB at %#llx is not memory of the card's beside this picture%s",
                  headWordOf(head), (unsigned long long)(n >> 10), (unsigned long long)at,
                  overlap ? " and the other further screens" : "");
            return kIOReturnBadArgument;
        }
    }
    if (fGeom.foreign) return kIOReturnUnsupported;         // (a console on another adapter: no display engine in it)
    IOService *provider = getProvider();
    if (!provider) return kIOReturnNotReady;
    // One maker at a time: a framebuffer that IOFramebuffer's start has registered cannot be taken back (its stop
    // needs the controller that only its first open makes), so a second caller waits for the first one's result
    // ("not ready": ask again) instead of making one of its own to throw away.
    IOLockLock(fModeLock);
    ArcXeIntelFramebuffer *made = fExtra[head];
    const bool busy = !made && fExtraMaking[head];
    const bool order = head == 1 || fExtra[head - 1] != nullptr;    // (no third without a second, no fourth without a third: no gap)
    if (!made && !busy && order) fExtraMaking[head] = true;
    IOLockUnlock(fModeLock);
    if (busy) return kIOReturnNotReady;
    if (!made && !order) return kIOReturnNotPermitted;
    if (!made) {
        IOReturn why = kIOReturnSuccess;
        ArcXeIntelFramebuffer *fb = OSTypeAlloc(ArcXeIntelFramebuffer);
        if (!fb) {
            why = kIOReturnNoMemory;
        } else if (!fb->init(nullptr)) {
            why = kIOReturnNoMemory;
            OSSafeReleaseNULL(fb);
        } else {
            fb->fHead = head;
            fb->fOnline = false;
            fb->fGeom.phys = req->physical;
            fb->fPlaceCapacity = req->capacity;
            fb->setLocation(head == 1 ? "1" : head == 2 ? "2" : "3");   // (a path of its own beside the first one's)
            if (!fb->attach(provider)) {
                why = kIOReturnError;
                OSSafeReleaseNULL(fb);
            } else if (!fb->start(provider)) {
                FBLOG("the %s monitor's framebuffer did not start", headWordOf(head));
                fb->detach(provider);
                why = kIOReturnError;
                OSSafeReleaseNULL(fb);
            }
        }
        IOLockLock(fModeLock);
        fExtra[head] = fb;
        fExtraMaking[head] = false;
        IOLockUnlock(fModeLock);
        if (!fb) return why;
        made = fb;
        // (IOFramebuffer's start has registered it, as it registers the first)
        setProperty(head == 1 ? "ArcXeFBSecondHead" : head == 2 ? "ArcXeFBThirdHead" : "ArcXeFBFourthHead", kOSBooleanTrue);
        FBLOG("a framebuffer for a %s monitor is made and registered (ArcXe asked: display-heads=%u)",
              headWordOf(head), head + 1);
    }
    // (asked again: the one there, if it is the one asked for)
    if (made->fGeom.phys != req->physical || made->fPlaceCapacity != req->capacity) return kIOReturnBusy;
    *out = made;
    return kIOReturnSuccess;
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
        // The handler re-arms itself; fStopping ends that. Then cancel until the call is no longer queued, which is
        // when thread_call_free accepts it: it frees a call that is running too, and does not wait for it
        // (kern/thread_call.h). (thread_call_cancel_wait is not exported to kexts on macOS 26.)
        thread_call_cancel(fVblCall);
        while (!thread_call_free(fVblCall)) {
            thread_call_cancel(fVblCall);
            IOSleep(5);
        }
        fVblCall = nullptr;
    }
    if (fCursorCall) {
        thread_call_cancel(fCursorCall);
        while (!thread_call_free(fCursorCall)) {
            thread_call_cancel(fCursorCall);
            IOSleep(5);
        }
        fCursorCall = nullptr;
    }
    if (fJoinCall) {
        thread_call_cancel(fJoinCall);
        while (!thread_call_free(fJoinCall)) {
            thread_call_cancel(fJoinCall);
            IOSleep(5);
        }
        fJoinCall = nullptr;
    }
    if (fWakeCall) {
        fWakeOwed = false;
        thread_call_cancel(fWakeCall);
        while (!thread_call_free(fWakeCall)) {
            thread_call_cancel(fWakeCall);
            IOSleep(5);
        }
        fWakeCall = nullptr;
    }
    IOFramebuffer::stop(provider);
    gFbState = kFbDeclined;
    OSSafeReleaseNULL(fConsoleAdapter);
}

// --- The pointer --------------------------------------------------------------------------------------------------
//
// arcxe_cursor.h says why and how. What IOGraphics does with a framebuffer that has a hardware cursor (read in its
// published source, IOFramebuffer.cpp): open() asks kIOHardwareCursorAttribute once; setCursorImage() comes with a
// frame number that only convertCursorImage() understands, which writes the image in the format the descriptor
// names (here 32 bits, straight alpha, rows of the width it reports) or refuses (an image larger than the
// descriptor's); setCursorState() comes with the image's top left corner on this screen. Both arrive with
// IOGraphics' gates held, and setCursorState from the pointing device's own thread with the shared cursor lock
// taken: nothing may wait there. So both only note what is wanted and wake cursorWork, which draws.

// (stores that went to write-combining memory are in the screen's memory when this returns)
static inline void fbSfence() { __asm__ volatile("sfence"); }

bool ArcXeIntelFramebuffer::cursorSetUp()
{
    uint32_t want = 1;
    PE_parse_boot_argn("arcxefbcursor", &want, sizeof(want));
    if (!want) return false;
    const size_t pixels = (size_t)ARCXE_CURSOR_MAX * ARCXE_CURSOR_MAX * 4;
    fCursorLock = IOLockAlloc();
    fCursorPend = IOSimpleLockAlloc();
    fCursor = (arcxe_cursor *)IOMallocAligned(sizeof(arcxe_cursor), PAGE_SIZE);
    fCursorConv = (uint32_t *)IOMallocAligned(2 * pixels, PAGE_SIZE);      // (twice what the descriptor allows)
    fCursorStage = (uint32_t *)IOMallocAligned(pixels, PAGE_SIZE);
    // (the second monitor's framebuffer has no picture yet: its pointer gets a screen when ArcXe hands one over)
    const bool screen = fHead == 0 && fGeom.phys != 0 && fGeom.bytes != 0;
    if (screen) {
        if (IODeviceMemory *mem = getApertureRange(kIOFBSystemAperture)) {
            fCursorMap = mem->map(kIOMapWriteCombineCache);
            mem->release();
        }
    }
    fCursorCall = thread_call_allocate(&ArcXeIntelFramebuffer::cursorWork, this);
    if (!fCursorLock || !fCursorPend || !fCursor || !fCursorConv || !fCursorStage || !fCursorCall ||
        (screen && (!fCursorMap || !fCursorMap->getVirtualAddress() || fCursorMap->getLength() < fGeom.bytes))) {
        cursorTearDown();
        return false;
    }
    bzero(fCursor, sizeof(arcxe_cursor));
    if (screen) {
        fCursorBase = (uint8_t *)fCursorMap->getVirtualAddress();
        fCursorScreen.base = fCursorBase;
        fCursorScreen.width = fGeom.width;
        fCursorScreen.height = fGeom.height;
        fCursorScreen.bytes_per_row = fGeom.rowBytes;
    }
    return true;
}

// Only when nothing can come any more: before IOFramebuffer's start, or from free().
void ArcXeIntelFramebuffer::cursorTearDown()
{
    const size_t pixels = (size_t)ARCXE_CURSOR_MAX * ARCXE_CURSOR_MAX * 4;
    if (fCursorCall) {
        thread_call_cancel(fCursorCall);
        while (!thread_call_free(fCursorCall)) {
            thread_call_cancel(fCursorCall);
            IOSleep(5);
        }
        fCursorCall = nullptr;
    }
    bzero(&fCursorScreen, sizeof(fCursorScreen));
    fCursorBase = nullptr;
    OSSafeReleaseNULL(fCursorMap);
    OSSafeReleaseNULL(fCursorArcXe);
    OSSafeReleaseNULL(fCursorFn);
    fPlanePointer = false;
    if (fCursor) { IOFreeAligned(fCursor, sizeof(arcxe_cursor)); fCursor = nullptr; }
    if (fCursorConv) { IOFreeAligned(fCursorConv, 2 * pixels); fCursorConv = nullptr; }
    if (fCursorStage) { IOFreeAligned(fCursorStage, pixels); fCursorStage = nullptr; }
    if (fCursorPend) { IOSimpleLockFree(fCursorPend); fCursorPend = nullptr; }
    if (fCursorLock) { IOLockFree(fCursorLock); fCursorLock = nullptr; }
}

// (the display pipe may hold the pointer's lock and state for as long as it holds this object: arcxe_bridge.h)
void ArcXeIntelFramebuffer::free()
{
    fStopping = true;
    cursorTearDown();
    if (fJoinCall) {                        // (a start that failed before stop() could run)
        thread_call_cancel(fJoinCall);
        thread_call_free(fJoinCall);
        fJoinCall = nullptr;
    }
    if (fWakeCall) {
        thread_call_cancel(fWakeCall);
        thread_call_free(fWakeCall);
        fWakeCall = nullptr;
    }
    if (fDisp) { IOFree(fDisp, sizeof(ArcXeFBDisplay)); fDisp = nullptr; }
    if (fNext) { IOFree(fNext, sizeof(ArcXeFBDisplay)); fNext = nullptr; }
    if (fModeLock) { IOLockFree(fModeLock); fModeLock = nullptr; }
    for (uint32_t h = 0; h < kHeads; h++) OSSafeReleaseNULL(fExtra[h]);
    IOFramebuffer::free();
}

IOReturn ArcXeIntelFramebuffer::setCursorImage(void *cursorImage)
{
    if (!fCursor || fStopping) return kIOReturnUnsupported;
    IOHardwareCursorDescriptor desc;
    IOHardwareCursorInfo info;
    bzero(&desc, sizeof(desc));
    bzero(&info, sizeof(info));
    desc.majorVersion = kHardwareCursorDescriptorMajorVersion;
    desc.minorVersion = kHardwareCursorDescriptorMinorVersion;
    desc.width = desc.height = ARCXE_CURSOR_MAX;
    desc.bitDepth = 32;
    desc.supportedSpecialEncodings = kTransparentEncodedPixel | kInvertingEncodedPixel;
    desc.specialEncodings[kTransparentEncoding] = 0;
    desc.specialEncodings[kInvertingEncoding] = ARCXE_CURSOR_INVERT;
    info.majorVersion = kHardwareCursorInfoMajorVersion;
    info.minorVersion = kHardwareCursorInfoMinorVersion;
    info.hardwareCursorData = (UInt8 *)fCursorConv;
    // (false also while IOFramebuffer only asks what this cursor can do, at its open())
    const bool ok = convertCursorImage(cursorImage, &desc, &info) && info.cursorWidth && info.cursorHeight &&
                    info.cursorWidth <= ARCXE_CURSOR_MAX && info.cursorHeight <= ARCXE_CURSOR_MAX;
    IOSimpleLockLock(fCursorPend);
    if (ok) {
        memcpy(fCursorStage, fCursorConv, (size_t)info.cursorWidth * info.cursorHeight * 4);
        fStageW = info.cursorWidth;
        fStageH = info.cursorHeight;
        fCursorImages = fCursorImages + 1;
    } else {
        // An image this cursor cannot show: IOFramebuffer takes the pointer for a software one from here on and
        // draws none (it set none up beside a hardware cursor). The old picture must not stay standing.
        fStageW = fStageH = 0;
        fCursorImagesRefused = fCursorImagesRefused + 1;
    }
    fStageGen++;
    IOSimpleLockUnlock(fCursorPend);
    if (fCursorCall && !fStopping) thread_call_enter(fCursorCall);
    return ok ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn ArcXeIntelFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible)
{
    if (!fCursor || fStopping) return kIOReturnUnsupported;
    IOSimpleLockLock(fCursorPend);
    fPendX = x;
    fPendY = y;
    fPendVisible = visible;
    fCursorMoves = fCursorMoves + 1;
    IOSimpleLockUnlock(fCursorPend);
    if (fCursorCall && !fStopping) thread_call_enter(fCursorCall);
    return kIOReturnSuccess;
}

// The latest wish, drawn. On a thread of its own, where it may wait for whoever is writing a frame.
void ArcXeIntelFramebuffer::cursorWork(thread_call_param_t p0, thread_call_param_t)
{
    ArcXeIntelFramebuffer *me = (ArcXeIntelFramebuffer *)p0;
    if (me->fStopping || !me->fCursor) return;
    IOLockLock(me->fCursorLock);
    arcxe_cursor *c = me->fCursor;
    IOSimpleLockLock(me->fCursorPend);
    const bool newImage = me->fStageGen != me->fCursorGen;
    IOSimpleLockUnlock(me->fCursorPend);
    // (a new image: the old pointer comes off first, with the image it was drawn with)
    if (newImage) arcxe_cursor_erase(c, &me->fCursorScreen);
    IOSimpleLockLock(me->fCursorPend);
    if (me->fStageGen != me->fCursorGen) {
        if (c->drawn) {
            // (it changed again between the two looks and the pointer is still on: the next pass takes it)
        } else {
            const uint32_t w = me->fStageW, h = me->fStageH;
            if (w && h && w <= ARCXE_CURSOR_MAX && h <= ARCXE_CURSOR_MAX) {
                memcpy(c->image, me->fCursorStage, (size_t)w * h * 4);
                c->w = w; c->h = h;
            } else {
                c->w = c->h = 0;
            }
            me->fCursorGen = me->fStageGen;
        }
    }
    const bool again = me->fStageGen != me->fCursorGen;
    const int32_t x = me->fPendX, y = me->fPendY;
    const bool visible = me->fPendVisible;
    IOSimpleLockUnlock(me->fCursorPend);
    // (0.8.0) The card's cursor plane, where ArcXe takes the pointer (frames may then be shown from buffers this
    // screen's memory is no part of): nothing is drawn here, and what was drawn comes off. Else as before.
    if (!again && me->cursorToPlane(x, y, visible)) {
        if (!me->fPlanePointer) FBLOG("%sthe pointer: on the card's cursor plane from now on", me->tag());
        me->fPlanePointer = true;
        arcxe_cursor_erase(c, &me->fCursorScreen);
        c->x = x; c->y = y; c->visible = visible ? 1 : 0;
    } else if (!again || !me->fPlanePointer) {
        if (me->fPlanePointer) FBLOG("%sthe pointer: drawn on the screen's memory again", me->tag());
        me->fPlanePointer = false;
        arcxe_cursor_set(c, &me->fCursorScreen, nullptr, 0, 0, x, y, visible);
    }
    fbSfence();
    IOLockUnlock(me->fCursorLock);
    if (again && me->fCursorCall && !me->fStopping) thread_call_enter(me->fCursorCall);
}

// Hands the pointer as it is wanted now to ArcXe for the head's cursor plane. True: the plane has it. Called with
// fCursorLock held, on cursorWork's thread (it may wait: ArcXe enters its core for the registers).
bool ArcXeIntelFramebuffer::cursorToPlane(int32_t x, int32_t y, bool visible)
{
    if (fStopping || !fCursor) return false;
    if (!fCursorArcXe) fCursorArcXe = copyArcXe();
    if (!fCursorFn) fCursorFn = OSSymbol::withCString(ARCXE_FN_CURSOR);
    if (!fCursorArcXe || !fCursorFn) return false;
    const arcxe_cursor *c = fCursor;
    const bool have = c->w && c->h && c->w <= ARCXE_CURSOR_MAX && c->h <= ARCXE_CURSOR_MAX;
    ArcXeCursor io;
    bzero(&io, sizeof(io));
    io.version = ARCXE_CURSOR_VERSION;
    io.head = fHead;
    io.x = x;
    io.y = y;
    io.visible = visible && have ? 1 : 0;
    io.imageChanged = !fPlanePointer || !fPlaneGenValid || fPlaneGen != fCursorGen ? 1 : 0;
    io.width = have ? c->w : 0;
    io.height = have ? c->h : 0;
    io.image = have ? c->image : nullptr;
    const bool taken = fCursorArcXe->callPlatformFunction(fCursorFn, false, &io, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    if (taken) {
        fPlaneGen = fCursorGen;
        fPlaneGenValid = true;
        fPlaneTaken = fPlaneTaken + 1;
    } else {
        fPlaneGenValid = false;
        fPlaneNotTaken = fPlaneNotTaken + 1;
    }
    return taken;
}

// Every vertical blank (the timer's thread). While nobody keeps the pointer on the frames it writes (no display
// pipe: CoreDisplay's software compositor writes the screen's memory as it likes, since a hardware cursor is not
// its business), what was written over the pointer is found here and the pointer put back on it. Never waits.
void ArcXeIntelFramebuffer::cursorTick()
{
    if (!fCursor || fStopping) return;
    if (!fPipeWriter && fCursor->drawn && IOLockTryLock(fCursorLock)) {
        // (a row of the pointer a blank: every pixel looked at is a load from the card's memory, about 2 us each
        // where that memory is uncached; all of it only when the row had been written over)
        if (arcxe_cursor_watch(fCursor, &fCursorScreen, &fCursorWatchRow)) fbSfence();
        IOLockUnlock(fCursorLock);
    }
    // (about once a second, when something happened: the numbers, for the registry)
    if (++fCursorTicks < 60) return;
    fCursorTicks = 0;
    const uint64_t sum = fCursorImages + fCursorImagesRefused + fCursorMoves;
    if (sum == fCursorReported || !IOLockTryLock(fCursorLock)) return;
    fCursorReported = sum;
    const uint64_t paints = fCursor->paints, rows = fCursor->rows, healed = fCursor->healed;
    const bool drawn = fCursor->drawn != 0, plane = fPlanePointer;
    const uint32_t w = fCursor->w, h = fCursor->h;
    IOLockUnlock(fCursorLock);
    char text[320];
    snprintf(text, sizeof(text), "images %llu (refused %llu), moves %llu, paints %llu, frame rows with the pointer %llu, "
             "pixels put back %llu, %ux%u, %s, frames by %s; handed to the card's cursor plane %llu times (not taken %llu)",
             (unsigned long long)fCursorImages, (unsigned long long)fCursorImagesRefused, (unsigned long long)fCursorMoves,
             (unsigned long long)paints, (unsigned long long)rows, (unsigned long long)healed, w, h,
             plane ? "on the card's cursor plane" : drawn ? "on the screen" : "not on the screen",
             fPipeWriter ? "the display pipe" : "nobody this driver knows", (unsigned long long)fPlaneTaken,
             (unsigned long long)fPlaneNotTaken);
    setProperty("ArcXeFBCursorState", text);
}

IOReturn ArcXeIntelFramebuffer::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *p1,
                                                     void *p2, void *p3, void *p4)
{
    if (functionName && functionName->isEqualTo(ARCXEFB_FN_CURSOR_SHARE)) {
        arcxefb_cursor_share *share = (arcxefb_cursor_share *)p1;
        if (!share || share->version != ARCXEFB_CURSOR_SHARE_VERSION) return kIOReturnBadArgument;
        if (!fCursor || fStopping) return kIOReturnUnsupported;
        IOLockLock(fCursorLock);
        fPipeWriter = share->attach ? 1 : 0;
        IOLockUnlock(fCursorLock);
        share->lock = fCursorLock;
        share->cursor = fCursor;
        FBLOG("%sthe pointer: the display pipe %s", tag(), share->attach ? "writes the frames now and keeps it on them" :
              "has stopped writing frames");
        return kIOReturnSuccess;
    }
    if (functionName && functionName->isEqualTo(ARCXEFB_FN_DISPLAY)) return displayJoined((const ArcXeFBDisplay *)p1);
    if (functionName && functionName->isEqualTo(ARCXEFB_FN_SECOND_HEAD)) return makeSecondHead((ArcXeFBSecondHead *)p1);
    if (functionName && functionName->isEqualTo(ARCXEFB_FN_UNPLUGGED)) return displayUnplugged((const ArcXeFBUnplugged *)p1);
    if (functionName && functionName->isEqualTo(ARCXEFB_FN_REPLUGGED)) return displayReplugged((const ArcXeFBDisplay *)p1);
    if (functionName && functionName->isEqualTo(ARCXEFB_FN_VBLANK)) {
        const ArcXeFBVBlank *vb = (const ArcXeFBVBlank *)p1;
        if (!vb || vb->version != ARCXEFB_VBLANK_VERSION || vb->head != fHead) return kIOReturnBadArgument;
        fHwVblSeenAt = mach_absolute_time();
        OSIncrementAtomic((volatile SInt32 *)&fHwVblCount);
        const IOFBInterruptProc proc = fVbl.proc;
        OSObject *const target = fVbl.target;
        void *const ref = fVbl.ref;
        if (proc && fVbl.on && mach_absolute_time() >= fVblArmAt && haveVBLService && pagingState &&
            !fDisplayAsleep && getPowerState() == kPowerOn) {
            if (!fVblFirstLogged) {
                fVblFirstLogged = true;
                FBLOG("first vblank delivered (hw irq)");
            }
            proc(target, ref);
        }
        return kIOReturnSuccess;
    }
    return IOFramebuffer::callPlatformFunction(functionName, waitForFunction, p1, p2, p3, p4);
}

// --- The monitor's modes -----------------------------------------------------------------------------------------

IOService *ArcXeIntelFramebuffer::copyArcXe()
{
    IOService *arcxe = nullptr;
    IOService *pci = getProvider();
    if (OSIterator *it = pci ? pci->getClientIterator() : nullptr) {
        while (OSObject *o = it->getNextObject()) {
            IOService *s = OSDynamicCast(IOService, o);
            if (s && !arcxe && s->metaCast("ArcXe")) { arcxe = s; arcxe->retain(); }
        }
        it->release();
    }
    return arcxe;
}

// The screen as it is now, for whoever reads the registry (ArcXe reads these once, before it lights anything).
void ArcXeIntelFramebuffer::publishScreen()
{
    setProperty(ARCXEFB_PROP_WIDTH, (unsigned long long)fGeom.width, 32);
    setProperty(ARCXEFB_PROP_HEIGHT, (unsigned long long)fGeom.height, 32);
    setProperty(ARCXEFB_PROP_ROWBYTES, (unsigned long long)fGeom.rowBytes, 32);
}

// The pointer comes off the screen and nothing draws it until cursorResume: the screen's rows are about to have
// another length. (The display pipe, which writes frames under the same lock, then finds no pointer to keep.)
void ArcXeIntelFramebuffer::cursorSuspend()
{
    if (!fCursor) return;
    IOLockLock(fCursorLock);
    arcxe_cursor_erase(fCursor, &fCursorScreen);
    fbSfence();
    fCursorScreen.base = nullptr;
    IOLockUnlock(fCursorLock);
}

void ArcXeIntelFramebuffer::cursorResume(uint32_t width, uint32_t height, uint32_t rowBytes)
{
    if (!fCursor) return;
    IOLockLock(fCursorLock);
    fCursorScreen.base = fCursorBase;
    fCursorScreen.width = width;
    fCursorScreen.height = height;
    fCursorScreen.bytes_per_row = rowBytes;
    IOLockUnlock(fCursorLock);
    if (fCursorCall && !fStopping) thread_call_enter(fCursorCall);
}

// ArcXe has lit the monitor itself, in the memory of the picture adopted here, and says what the monitor is.
// Checked (arcxefb_display_check); then the modes are the monitor's, the EDID is there for DDC, and IOGraphics is
// told that the connection changed: WindowServer reads the display anew. Called on a thread of ArcXe's.
IOReturn ArcXeIntelFramebuffer::displayJoined(const ArcXeFBDisplay *in)
{
    if (!in || in->version != ARCXE_DISPLAY_LINK_VERSION) return kIOReturnBadArgument;
    if (fStopping || !fModeLock) return kIOReturnNotReady;
    if (in->head != fHead) return kIOReturnBadArgument;
    // Told again: the first word stands, and it is the same word only if it speaks of the same screen. (An ArcXe
    // that started anew may have its second head's framebuffers elsewhere; macOS has this one's address mapped.)
    if (fJoined) {
        if (in->screen.physical == fGeom.phys) return kIOReturnSuccess;
        FBLOG("%sthe monitor's modes from ArcXe are not taken: this framebuffer has a monitor already, on another screen",
              tag());
        return kIOReturnNotPermitted;
    }
    // The first framebuffer: is it the picture adopted here? A further one: it has none, and takes what is whole.
    const char *why = fHead == 0 ? arcxefb_display_check(in, &fGeom) :
                      arcxefb_display_check_place(in, fHead, fGeom.phys, fPlaceCapacity);
    if (why) {
        FBLOG("%sthe monitor's modes from ArcXe are not taken: %s", tag(), why);
        return kIOReturnNotPermitted;
    }
    ArcXeFBDisplay *copy = (ArcXeFBDisplay *)IOMalloc(sizeof(ArcXeFBDisplay));
    if (!copy) return kIOReturnNoMemory;
    memcpy(copy, in, sizeof(*copy));
    copy->monitor[sizeof(copy->monitor) - 1] = 0;
    if (fHead != 0) {
        // A further monitor's screen: the memory this framebuffer was made with (checked), with the size that
        // is lit. (IOFramebuffer has not asked for the aperture yet: the framebuffer is offline until joinWork
        // says otherwise.)
        IOLockLock(fModeLock);
        const bool fresh = !fDisp;
        if (fresh) {
            fGeom.width = copy->screen.width;
            fGeom.height = copy->screen.height;
            fGeom.rowBytes = copy->screen.rowBytes;
            fGeom.bytes = (uint64_t)copy->screen.rowBytes * copy->screen.height;
            fGeom.resolved = 1;
        }
        IOLockUnlock(fModeLock);
        if (fresh) publishScreen();
    }
    // The pointer's own mapping of the screen must hold any mode's framebuffer.
    if (fCursor && (!fCursorMap || fCursorMap->getLength() < copy->screen.capacity)) {
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)copy->screen.physical,
                                                                         (IOByteCount)copy->screen.capacity, kIODirectionInOut);
        IOMemoryMap *map = md ? md->map(kIOMapWriteCombineCache) : nullptr;
        OSSafeReleaseNULL(md);
        if (!map || !map->getVirtualAddress() || map->getLength() < copy->screen.capacity) {
            OSSafeReleaseNULL(map);
            IOFree(copy, sizeof(ArcXeFBDisplay));
            FBLOG("%sthe monitor's modes from ArcXe are not taken: the screen could not be mapped for every mode", tag());
            return kIOReturnNoMemory;
        }
        IOLockLock(fCursorLock);
        IOMemoryMap *old = fCursorMap;
        if (old) {
            arcxe_cursor_erase(fCursor, &fCursorScreen);
            fbSfence();
        }
        fCursorMap = map;
        fCursorBase = (uint8_t *)map->getVirtualAddress();
        fCursorScreen.base = fCursorBase;
        fCursorScreen.width = copy->screen.width;           // (the first framebuffer's: as they were)
        fCursorScreen.height = copy->screen.height;
        fCursorScreen.bytes_per_row = copy->screen.rowBytes;
        IOLockUnlock(fCursorLock);
        OSSafeReleaseNULL(old);
        if (fCursorCall && !fStopping) thread_call_enter(fCursorCall);
    }
    IOLockLock(fModeLock);
    const bool had = fDisp != nullptr;
    if (!had) {
        fDisp = copy;
        fCurIndex = copy->screen.modeIndex;
        fAliasIndex = copy->screen.modeIndex;
    }
    IOLockUnlock(fModeLock);
    if (had) {                                                  // (told twice at once: the first word stands)
        IOFree(copy, sizeof(ArcXeFBDisplay));
        return kIOReturnSuccess;
    }
    FBLOG("%s%s%s \"%s\", %u modes, %u bytes of EDID, %llu KiB for a framebuffer; lit %ux%u at "
          "%u.%03u Hz. macOS is told %s", fHead ? "the " : "", fHead ? headWord() : "",
          fHead ? " monitor is lit by ArcXe:" : "the monitor is ArcXe's now:",
          copy->monitor, copy->nmodes, copy->edidBytes,
          (unsigned long long)(copy->screen.capacity >> 10), copy->screen.width, copy->screen.height,
          copy->screen.refreshMilliHz / 1000, copy->screen.refreshMilliHz % 1000,
          fServerAt ? "once WindowServer has been connected for five seconds" : "once a WindowServer has connected");
    joinSchedule();
    return kIOReturnSuccess;
}

// The change is due five seconds after a WindowServer opened its connection: now, if that is past. That is the
// first one (the adopted mode's list becomes the monitor's), and every later one that replaces the lists (a
// monitor plugged in again: fNext).
void ArcXeIntelFramebuffer::joinSchedule()
{
    const uint64_t at = fServerAt;
    if (!at || !fJoinCall || fStopping) return;
    if (fJoined && !fNext) return;
    uint64_t wait;
    nanoseconds_to_absolutetime(5ull * 1000 * 1000 * 1000, &wait);
    thread_call_enter_delayed(fJoinCall, at + wait);            // (a deadline that is past runs at once)
}

// The lists become the monitor's and IOGraphics is told that the connection changed. And, once they are (0.7.0):
// the lists become those of a monitor that was plugged in again, or IOGraphics is told that the monitor went.
void ArcXeIntelFramebuffer::joinWork(thread_call_param_t p0, thread_call_param_t)
{
    ArcXeIntelFramebuffer *me = (ArcXeIntelFramebuffer *)p0;
    if (me->fStopping || !me->fModeLock) return;
    uint64_t wait;
    nanoseconds_to_absolutetime(5ull * 1000 * 1000 * 1000, &wait);
    // (the pointer comes off the screen before its rows may get another length; nothing draws it while offline)
    IOLockLock(me->fModeLock);
    const bool replaceDue = me->fJoined && me->fNext && me->fServerAt && mach_absolute_time() >= me->fServerAt + wait;
    IOLockUnlock(me->fModeLock);
    if (replaceDue) me->cursorSuspend();

    IOLockLock(me->fModeLock);
    const ArcXeFBDisplay *d = me->fDisp;
    const bool now = d && !me->fJoined;
    ArcXeFBDisplay *old = nullptr;
    bool replaced = false, tell = false, later = false;
    uint32_t offered = 0, current = 0, nmodes = 0, width = 0, height = 0, rowBytes = 0;
    char monitor[sizeof(d->monitor)] = "";
    if (now) {
        offered = arcxefb_mode_ids(d, nullptr, 0);
        current = arcxefb_mode_id_of(d, me->fCurIndex);
        me->fFrameNs = arcxefb_frame_ns(d->screen.refreshMilliHz);
        me->fJoined = true;
        me->fOnline = true;                 // (the second monitor's framebuffer: something is connected from here)
        tell = true;
    } else if (me->fJoined && me->fNext) {
        if (replaceDue) {
            old = me->fDisp;
            me->fDisp = me->fNext;
            me->fNext = nullptr;
            d = me->fDisp;
            me->fGeom.width = d->screen.width;
            me->fGeom.height = d->screen.height;
            me->fGeom.rowBytes = d->screen.rowBytes;
            me->fGeom.bytes = (uint64_t)d->screen.rowBytes * d->screen.height;
            me->fCurIndex = d->screen.modeIndex;
            me->fAliasIndex = d->screen.modeIndex;
            me->fFrameNs = arcxefb_frame_ns(d->screen.refreshMilliHz);
            // (the scaled modes were the monitor's before: macOS installs this one's when it has read it)
            me->fScaled.n = 0;
            me->fCurScaled = 0;
            me->fReplaced++;
            me->fReplugs++;
            me->fOnline = true;
            offered = arcxefb_mode_ids(d, nullptr, 0);
            current = arcxefb_mode_id_of(d, me->fCurIndex);
            replaced = tell = true;
        } else {
            later = true;                   // (a WindowServer is starting: once it has been there five seconds)
        }
    }
    if (me->fTellPending) tell = true;
    me->fTellPending = false;
    const bool online = me->fOnline;
    if (d) {
        nmodes = d->nmodes;
        strlcpy(monitor, d->monitor, sizeof(monitor));
    }
    width = me->fGeom.width;
    height = me->fGeom.height;
    rowBytes = me->fGeom.rowBytes;
    IOLockUnlock(me->fModeLock);
    if (old) IOFree(old, sizeof(ArcXeFBDisplay));
    if (replaceDue) me->cursorResume(width, height, rowBytes);
    if (later) me->joinSchedule();
    if (!tell) return;
    if (now || replaced) {
        me->setProperty("ArcXeFBMonitorModes", kOSBooleanTrue);
        me->setProperty("ArcXeFBMonitor", monitor);
        me->setProperty("ArcXeFBModesOffered", (unsigned long long)offered, 32);
        me->setProperty("ArcXeFBCurrentMode", (unsigned long long)current, 32);
    }
    if (replaced) me->publishScreen();
    if (now || replaced) {
        me->publishScaler();
        IOLockLock(me->fModeLock);
        const ArcXeFBDisplay *dp = me->fDisp;
        const uint32_t connType = dp ? dp->connectorType : 0;
        const uint32_t portNum = dp ? dp->portNumber : 0;
        IOLockUnlock(me->fModeLock);
        if (connType || portNum) {
            ArcXeFBDisplay tmp = {};
            tmp.connectorType = connType;
            tmp.portNumber = portNum;
            me->publishConnectorProps(&tmp);
        }
    }
    me->setProperty("ArcXeFBConnected", online ? kOSBooleanTrue : kOSBooleanFalse);
    // (each read once: unregisterInterrupt may clear them meanwhile)
    const IOFBInterruptProc proc = me->fConnect.proc;
    OSObject *const target = me->fConnect.target;
    void *const ref = me->fConnect.ref;
    const bool can = proc && me->fConnect.on;
    const char *what = can ? "telling IOGraphics that the connection changed" :
                       "no connection interrupt is registered, so nobody is told";
    if (now)
        FBLOG("%s%s%s: %u of %u offered, mode %#x lit, the %s mode's number stands for it; %s",
              me->fHead ? "the " : "", me->fHead ? me->headWord() : "",
              me->fHead ? " monitor is online with its modes" : "the modes are the monitor's from here", offered,
              nmodes, current, me->fHead ? "placeholder" : "adopted", what);
    else if (replaced)
        FBLOG("%sa monitor is plugged in again: \"%s\", %u of %u modes offered, mode %#x lit at %ux%u; connected; %s",
              me->tag(), monitor, offered, nmodes, current, width, height, what);
    else
        FBLOG("%sthe monitor is %s; %s", me->tag(), online ? "connected" : "unplugged: nothing connected from here", what);
    if (can) proc(target, ref);
}

// ArcXe: the monitor on this framebuffer's head is gone (arcxe_bridge.h, ARCXEFB_FN_UNPLUGGED). Nothing connected
// from here; the lists and the memory stay as they are. Called on a thread of ArcXe's.
IOReturn ArcXeIntelFramebuffer::displayUnplugged(const ArcXeFBUnplugged *in)
{
    if (!in || in->version != ARCXEFB_HOTPLUG_VERSION || in->head != fHead) return kIOReturnBadArgument;
    if (fStopping || !fModeLock || !fJoinCall) return kIOReturnNotReady;
    IOLockLock(fModeLock);
    const bool joined = fJoined;
    ArcXeFBDisplay *dropped = nullptr;
    bool was = false;
    if (joined) {
        was = fOnline;
        fOnline = false;
        dropped = fNext;                    // (a monitor that came and went again before macOS heard of it)
        fNext = nullptr;
        if (was) {
            fTellPending = true;
            fUnplugs++;
        }
    }
    const uint32_t unplugs = fUnplugs;
    IOLockUnlock(fModeLock);
    if (dropped) IOFree(dropped, sizeof(ArcXeFBDisplay));
    // (before the first word's change was made there is nothing to take back: the monitor's modes were never
    // macOS's. ArcXe does not ask then.)
    if (!joined) return kIOReturnNotReady;
    setProperty("ArcXeFBUnplugs", (unsigned long long)unplugs, 32);
    if (was) thread_call_enter(fJoinCall);
    return kIOReturnSuccess;
}

// ArcXe: a monitor is lit on this framebuffer's head again, in the same memory (ARCXEFB_FN_REPLUGGED). Checked
// (arcxefb_display_check_place); then its modes and EDID take the place of the ones there were and IOGraphics is
// told that the connection changed, five seconds after a WindowServer's start at the earliest. Called on a thread
// of ArcXe's.
IOReturn ArcXeIntelFramebuffer::displayReplugged(const ArcXeFBDisplay *in)
{
    if (!in || in->version != ARCXE_DISPLAY_LINK_VERSION || in->head != fHead) return kIOReturnBadArgument;
    if (fStopping || !fModeLock || !fJoinCall) return kIOReturnNotReady;
    ArcXeFBDisplay *copy = (ArcXeFBDisplay *)IOMalloc(sizeof(ArcXeFBDisplay));
    if (!copy) return kIOReturnNoMemory;
    memcpy(copy, in, sizeof(*copy));
    copy->monitor[sizeof(copy->monitor) - 1] = 0;
    char monitor[sizeof(copy->monitor)];
    strlcpy(monitor, copy->monitor, sizeof(monitor));
    const char *why = nullptr;
    ArcXeFBDisplay *dropped = nullptr;
    IOLockLock(fModeLock);
    // (Connected or not. ArcXe does not say "unplugged" of the last display macOS has, which macOS does not
    // survive losing: the monitor that comes then takes the place of the one before with the display connected
    // throughout, as the first monitor took the adopted picture's.)
    if (!fJoined || !fDisp) why = "this framebuffer never had a monitor's modes";
    else why = arcxefb_display_check_place(copy, fHead, fGeom.phys, fDisp->screen.capacity);
    if (!why) {
        dropped = fNext;
        fNext = copy;
    }
    IOLockUnlock(fModeLock);
    if (dropped) IOFree(dropped, sizeof(ArcXeFBDisplay));
    if (why) {
        IOFree(copy, sizeof(ArcXeFBDisplay));
        FBLOG("%sa monitor plugged in again is not taken from ArcXe: %s", tag(), why);
        return kIOReturnNotPermitted;
    }
    FBLOG("%sArcXe has lit a monitor on this framebuffer again: \"%s\", %u modes, %u bytes of EDID, %ux%u at %u.%03u Hz",
          tag(), monitor, in->nmodes, in->edidBytes, in->screen.width, in->screen.height,
          in->screen.refreshMilliHz / 1000, in->screen.refreshMilliHz % 1000);
    if (fServerAt) joinSchedule();
    else thread_call_enter(fJoinCall);      // (no WindowServer has connected: joinWork waits for one)
    return kIOReturnSuccess;
}

// A WindowServer opening its connection (CoreDisplay does at its start, and builds its list of modes then).
IOReturn ArcXeIntelFramebuffer::newUserClient(task_t owningTask, void *security_id, UInt32 type, IOUserClient **handler)
{
    const IOReturn r = IOFramebuffer::newUserClient(owningTask, security_id, type, handler);
    if (r == kIOReturnSuccess && type == kIOFBServerConnectType && !fStopping) {
        fServerAt = mach_absolute_time();
        FBLOG("a WindowServer opened its connection%s%s%s%s", fHead ? " to the " : "", fHead ? headWord() : "",
              fHead ? " monitor's framebuffer" : "",
              fJoined ? (fNext ? ": the monitor that was plugged in follows in five seconds" : "") :
              fDisp ? ": the monitor's modes follow in five seconds" : "");
        joinSchedule();
    }
    return r;
}

// One of the monitor's modes by its display mode number, once the lists are the monitor's (fModeLock held). The
// adopted mode's number is none of the list and still answers: as the mode that was lit when the lists changed.
const ArcXeDisplayMode *ArcXeIntelFramebuffer::monitorMode(IODisplayModeID mode, uint32_t *index)
{
    if (!fJoined || !fDisp) return nullptr;
    // (... and so does, once the lists were replaced, a number the monitor before had and this one has not)
    if (mode == kModeID || (fReplaced && arcxefb_mode_id_stale(fDisp, (uint32_t)mode))) {
        if (!arcxefb_mode_id_of(fDisp, fAliasIndex)) return nullptr;
        if (index) *index = fAliasIndex;
        return &fDisp->modes[fAliasIndex - 1];
    }
    return arcxefb_mode_by_id(fDisp, (uint32_t)mode, index);
}

// Any mode the framebuffer has by its number: one of the monitor's (monitorMode), or a scaled one macOS installed
// (0.11.0), which is one of the monitor's modes with a framebuffer of another size. *width, *height: the
// framebuffer's size in that mode. A number from the scaled modes' range that is not installed (a list that was
// replaced since, a monitor that went) answers as what is lit, as every number does that macOS may still hold:
// CoreDisplay asserts on one the framebuffer no longer knows. Called with fModeLock held.
const ArcXeDisplayMode *ArcXeIntelFramebuffer::anyMode(IODisplayModeID mode, uint32_t *index, uint32_t *width,
                                                       uint32_t *height, bool *scaled)
{
    const ArcXeDisplayMode *m = nullptr;
    uint32_t i = 0, w = 0, h = 0;
    bool sc = false;
    if (!fJoined || !fDisp) return nullptr;
    if ((uint32_t)mode >= ARCXEFB_SCALED_BASE) {
        const arcxefb_scaled_mode *sm = arcxefb_scaled_by_id(&fScaled, (uint32_t)mode);
        if (sm && arcxefb_mode_offered(fDisp, sm->index - 1)) {
            m = &fDisp->modes[sm->index - 1];
            i = sm->index;
            w = sm->width;
            h = sm->height;
            sc = true;
        } else if (arcxefb_mode_id_of(fDisp, fCurIndex)) {
            m = &fDisp->modes[fCurIndex - 1];
            i = fCurIndex;
            w = fGeom.width;
            h = fGeom.height;
            sc = w != m->width || h != m->height;
        }
    } else if ((m = monitorMode(mode, &i)) != nullptr) {
        w = m->width;
        h = m->height;
    }
    if (!m) return nullptr;
    if (index) *index = i;
    if (width) *width = w;
    if (height) *height = h;
    if (scaled) *scaled = sc;
    return m;
}

// The two calls come as a pair: the caller sizes its buffer by the count and then asks for the modes. ArcXe's
// word that the monitor is its own can come between the two, on another thread; the modes written are therefore
// those of the list the count spoke of, never more than it said.
IOItemCount ArcXeIntelFramebuffer::getDisplayModeCount()
{
    IOItemCount n = 1;
    if (!fModeLock) return n;
    IOLockLock(fModeLock);
    fListMonitor = fJoined && fDisp;
    fListScaled = 0;
    fListBase = 0;
    if (fListMonitor) {
        n = arcxefb_mode_ids(fDisp, nullptr, 0);
        fListBase = n;
        fListScaled = fScaled.n;            // (the scaled modes macOS installed, after the monitor's own)
        n += fListScaled;
    }
    IOLockUnlock(fModeLock);
    return n;
}

IOReturn ArcXeIntelFramebuffer::getDisplayModes(IODisplayModeID *modes)
{
    if (!modes) return kIOReturnBadArgument;
    bool monitor = false;
    if (fModeLock) {
        IOLockLock(fModeLock);
        if (fListMonitor && fDisp) {
            uint32_t ids[ARCXE_DISPLAY_MAX_MODES];
            const uint32_t n = arcxefb_mode_ids(fDisp, ids, ARCXE_DISPLAY_MAX_MODES);
            uint32_t at = 0;
            // (as many of the monitor's own as the count spoke of: another monitor's list, come between the two
            // calls with more modes, is cut to that, and one with fewer is filled up with its last)
            for (uint32_t i = 0; i < fListBase; i++)
                modes[at++] = (IODisplayModeID)(i < n ? ids[i] : n ? ids[n - 1] : 0);
            // (as many scaled ones as the count spoke of: fewer now are filled up with the last mode's number,
            // which is a mode twice in a list and no harm; more now wait for the next pair of calls)
            for (uint32_t k = 0; k < fListScaled; k++, at++)
                modes[at] = k < fScaled.n ? (IODisplayModeID)fScaled.m[k].id : modes[at ? at - 1 : 0];
            monitor = true;
        }
        IOLockUnlock(fModeLock);
    }
    if (!monitor) modes[0] = kModeID;
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth)
{
    IODisplayModeID now = kModeID;
    if (fModeLock) {
        IOLockLock(fModeLock);
        if (fJoined && fDisp) {
            now = (IODisplayModeID)arcxefb_mode_id_of(fDisp, fCurIndex);
            if (fCurScaled && arcxefb_scaled_by_id(&fScaled, fCurScaled)) now = (IODisplayModeID)fCurScaled;
        }
        IOLockUnlock(fModeLock);
    }
    if (mode) *mode = now;
    if (depth) *depth = 0;
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::connectFlags(IOIndex, IODisplayModeID mode, IOOptionBits *flags)
{
    IOOptionBits f = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
    if (fModeLock) {
        IOLockLock(fModeLock);
        if (fJoined && fDisp) {
            bool scaled = false;
            const ArcXeDisplayMode *m = anyMode(mode, nullptr, nullptr, nullptr, &scaled);
            f = m ? (kDisplayModeValidFlag | kDisplayModeSafeFlag |
                     ((m->flags & ARCXE_MODE_PREFERRED) && !scaled ? kDisplayModeDefaultFlag : 0)) : 0;
        }
        IOLockUnlock(fModeLock);
    }
    if (flags) *flags = f;
    return kIOReturnSuccess;
}

bool ArcXeIntelFramebuffer::hasDDCConnect(IOIndex connectIndex)
{
    if (connectIndex != 0 || !fModeLock) return false;
    IOLockLock(fModeLock);
    const bool has = fJoined && fDisp && fDisp->edidBytes >= 128;
    IOLockUnlock(fModeLock);
    return has;
}

// The monitor's EDID as ArcXe read it over the AUX channel, a block of 128 bytes at a time, from 1 (IODisplay
// asks for the first, then for as many more as the first says there are).
IOReturn ArcXeIntelFramebuffer::getDDCBlock(IOIndex connectIndex, UInt32 blockNumber, IOSelect blockType, IOOptionBits,
                                            UInt8 *data, IOByteCount *length)
{
    if (connectIndex != 0 || blockType != kIODDCBlockTypeEDID || !data || !length || *length < 128 || !fModeLock)
        return kIOReturnBadArgument;
    IOLockLock(fModeLock);
    const bool got = fJoined && fDisp && arcxefb_edid_block(fDisp, blockNumber, data);
    IOLockUnlock(fModeLock);
    if (!got) return kIOReturnUnsupported;
    *length = 128;
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::setDisplayMode(IODisplayModeID mode, IOIndex depth)
{
    if (depth != 0) return kIOReturnUnsupportedMode;
    if (!fJoined) return mode == kModeID ? kIOReturnSuccess : kIOReturnUnsupportedMode;
    return setMonitorMode(mode);
}

// One of the monitor's modes, set by ArcXe (which lights it, or lights the old one again). Called by IOFramebuffer
// with its locks held, between its "will change" and "did change"; afterwards it asks this driver for the mode's
// pixel information and the aperture and maps the screen anew.
IOReturn ArcXeIntelFramebuffer::setMonitorMode(IODisplayModeID mode)
{
    uint32_t index = 0, current = 0, wanted = 0, sequence = 0, fbW = 0, fbH = 0;
    bool scaled = false;
    IOLockLock(fModeLock);
    const bool known = anyMode(mode, &index, &fbW, &fbH, &scaled) != nullptr;
    // (0.7.0) Nothing connected, or a monitor that was plugged in is still to take the place of these lists: no
    // mode of a monitor that has gone is set.
    const bool away = !fOnline || fNext != nullptr;
    if (known) {                                                // (by the numbers of the list: the adopted mode's
        wanted = arcxefb_mode_id_of(fDisp, index);              // number and a second copy of a timing have one there)
        current = arcxefb_mode_id_of(fDisp, fCurIndex);
        sequence = fDisp->sequence;                             // (whose list the index is a place in)
        // (0.11.0: the same timing with a framebuffer of another size is another mode)
        if (fbW != fGeom.width || fbH != fGeom.height) current = 0;
    }
    IOLockUnlock(fModeLock);
    if (!known) return kIOReturnUnsupportedMode;
    if (wanted == current) return kIOReturnSuccess;             // (what is lit already, or was when the monitor went)
    if (away) return kIOReturnOffline;
    IOService *arcxe = copyArcXe();
    const OSSymbol *fn = OSSymbol::withCString(ARCXE_FN_DISPLAY_SET_MODE);
    if (!arcxe || !fn) {
        OSSafeReleaseNULL(arcxe);
        OSSafeReleaseNULL(fn);
        FBLOG("%smode %#x asked for, and ArcXe is not there to set it", tag(), (unsigned)mode);
        return kIOReturnNotReady;
    }
    ArcXeDisplaySetMode io;
    bzero(&io, sizeof(io));
    io.version = ARCXE_DISPLAY_LINK_VERSION;
    io.head = fHead;
    io.modeIndex = index;
    io.sequence = sequence;
    if (scaled) {
        io.fbWidth = fbW;
        io.fbHeight = fbH;
    }
    cursorSuspend();
    const IOReturn r = arcxe->callPlatformFunction(fn, false, &io, nullptr, nullptr, nullptr);
    fn->release();
    arcxe->release();
    // Whatever came of it, ArcXe's answer says what the screen is now (the old mode again after a failure). An
    // answer without a screen came from before anything was touched: the screen is as it was.
    const bool answered = io.screen.width && io.screen.height && io.screen.rowBytes >= io.screen.width * 4 &&
                          io.screen.physical == fGeom.phys && (uint64_t)io.screen.rowBytes * io.screen.height <= io.screen.capacity;
    IOLockLock(fModeLock);
    if (answered) {
        fGeom.width = io.screen.width;
        fGeom.height = io.screen.height;
        fGeom.rowBytes = io.screen.rowBytes;
        fGeom.bytes = (uint64_t)io.screen.rowBytes * io.screen.height;
        if (io.screen.modeIndex) fCurIndex = io.screen.modeIndex;
        fFrameNs = arcxefb_frame_ns(io.screen.refreshMilliHz);
        // (which number the lit mode has to macOS: the scaled one that was asked for and set; none when the screen
        // has the mode's own size; as before when a failed mode set lit the scaled mode again that was there)
        if (r == kIOReturnSuccess) fCurScaled = scaled ? (uint32_t)mode : 0;
        else if (!io.screen.scaled) fCurScaled = 0;
    }
    if (r == kIOReturnSuccess) fModeSets++; else fModeSetFailures++;
    const uint32_t sets = fModeSets, failures = fModeSetFailures;
    const uint32_t nowId = fCurScaled ? fCurScaled : fDisp ? arcxefb_mode_id_of(fDisp, fCurIndex) : 0;
    IOLockUnlock(fModeLock);
    cursorResume(fGeom.width, fGeom.height, fGeom.rowBytes);
    publishScreen();
    setProperty("ArcXeFBCurrentMode", (unsigned long long)nowId, 32);
    setProperty("ArcXeFBModeSets", (unsigned long long)sets, 32);
    setProperty("ArcXeFBModeSetFailures", (unsigned long long)failures, 32);
    FBLOG("%smode %#x asked for: %s (%#x); the screen is %ux%u, rows of %u, at %u.%03u Hz (mode %#x)", tag(), (unsigned)mode,
          r == kIOReturnSuccess ? "set" : "NOT set", r, fGeom.width, fGeom.height, fGeom.rowBytes,
          io.screen.refreshMilliHz / 1000, io.screen.refreshMilliHz % 1000, nowId);
    return r;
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
    uint64_t period;
    const uint64_t frameNs = me->fFrameNs;                      // (the lit mode's, once the monitor's modes are set here)
    nanoseconds_to_absolutetime(frameNs ? frameNs : kFrameNs, &period);
    const uint64_t now = mach_absolute_time();
    const uint64_t hwAt = me->fHwVblSeenAt;
    const bool hwFresh = hwAt != 0 && (now >= hwAt) && (now - hwAt) < (2 * period);
    // (each read once: unregisterInterrupt may clear them meanwhile)
    const IOFBInterruptProc proc = me->fVbl.proc;
    OSObject *const target = me->fVbl.target;
    void *const ref = me->fVbl.ref;
    if (!hwFresh && !me->fDisplayAsleep && proc && me->fVbl.on && now >= me->fVblArmAt && me->haveVBLService &&
        me->pagingState && me->getPowerState() == kPowerOn) {
        if (!me->fVblFirstLogged) {
            me->fVblFirstLogged = true;
            FBLOG("first vblank delivered");
        }
        proc(target, ref);
    }
    if (!me->fDisplayAsleep) me->cursorTick();

    uint64_t next = me->fVblNext + period;
    if (next <= now) next = now + period;       // fell behind: restart the cadence instead of firing a burst
    me->fVblNext = next;
    if (!me->fStopping && !me->fDisplayAsleep) thread_call_enter_delayed(me->fVblCall, next);
}

IODeviceMemory *ArcXeIntelFramebuffer::getApertureRange(IOPixelAperture aperture)
{
    if (aperture != kIOFBSystemAperture) return nullptr;
    if (!fGeom.phys || !fGeom.bytes) return nullptr;
    return IODeviceMemory::withRange((IOPhysicalAddress)fGeom.phys, (IOPhysicalLength)fGeom.bytes);
}

// The framebuffer's video memory, which CoreDisplay maps once when WindowServer starts, whether a monitor is
// connected or not, and keeps. The first framebuffer's: the picture it adopted (as before 0.6.0). The second's:
// all of the memory its screen has for any mode, from its making.
IODeviceMemory *ArcXeIntelFramebuffer::getVRAMRange()
{
    if (fHead == 0) return getApertureRange(kIOFBSystemAperture);
    if (!fGeom.phys || !fPlaceCapacity) return nullptr;
    return IODeviceMemory::withRange((IOPhysicalAddress)fGeom.phys, (IOPhysicalLength)fPlaceCapacity);
}

IOReturn ArcXeIntelFramebuffer::getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info)
{
    if (!info) return kIOReturnBadArgument;
    bool monitor = false, found = false, scaled = false;
    ArcXeDisplayMode m {};
    uint32_t mmW = 0, mmH = 0, fbW = 0, fbH = 0;
    if (fModeLock) {
        IOLockLock(fModeLock);
        if (fJoined && fDisp) {
            monitor = true;
            if (const ArcXeDisplayMode *p = anyMode(mode, nullptr, &fbW, &fbH, &scaled)) { m = *p; found = true; }
            mmW = fDisp->widthMm;
            mmH = fDisp->heightMm;
        }
        IOLockUnlock(fModeLock);
    }
    if (monitor ? !found : mode != kModeID) return kIOReturnBadArgument;
    bzero(info, sizeof(*info));
    info->maxDepthIndex = 0;
    if (!monitor) {
        info->nominalWidth = fGeom.width;
        info->nominalHeight = fGeom.height;
        info->refreshRate = 60 << 16;
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }
    // (a scaled mode's size is its framebuffer's: that is what macOS draws)
    info->nominalWidth = fbW;
    info->nominalHeight = fbH;
    info->refreshRate = (IOFixed1616)arcxefb_refresh_fixed(m.refreshMilliHz);
    info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag |
                  ((m.flags & ARCXE_MODE_PREFERRED) && !scaled ? kDisplayModeDefaultFlag : 0);
    info->imageWidth = (UInt16)(mmW > 0xffff ? 0 : mmW);
    info->imageHeight = (UInt16)(mmH > 0xffff ? 0 : mmH);
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                      IOPixelInformation *info)
{
    if (depth != 0 || aperture != kIOFBSystemAperture || !info) return kIOReturnUnsupportedMode;
    // The adopted mode: the picture's size. One of the monitor's: its own size, with rows as ArcXe makes them.
    uint32_t width = fGeom.width, height = fGeom.height, rowBytes = fGeom.rowBytes;
    bool monitor = false, found = false;
    if (fModeLock) {
        IOLockLock(fModeLock);
        if (fJoined && fDisp) {
            monitor = true;
            uint32_t fbW = 0, fbH = 0;
            if (anyMode(mode, nullptr, &fbW, &fbH, nullptr)) {
                width = fbW;
                height = fbH;
                rowBytes = arcxe_display_row_bytes(fbW);
                found = true;
            }
        }
        IOLockUnlock(fModeLock);
    }
    if (monitor ? !found : mode != kModeID) return kIOReturnUnsupportedMode;
    bzero(info, sizeof(*info));
    info->bytesPerRow = rowBytes;
    info->bitsPerPixel = 32;
    info->pixelType = kIORGBDirectPixels;
    info->componentCount = 3;
    if (fb10Bit()) {
        info->bitsPerComponent = 10;
        info->componentMasks[0] = 0x3FF00000;
        info->componentMasks[1] = 0x000FFC00;
        info->componentMasks[2] = 0x000003FF;
        strlcpy(info->pixelFormat, kIO30BitDirectPixels, sizeof(info->pixelFormat));
    } else {
        info->bitsPerComponent = 8;
        info->componentMasks[0] = 0x00FF0000;
        info->componentMasks[1] = 0x0000FF00;
        info->componentMasks[2] = 0x000000FF;
        strlcpy(info->pixelFormat, IO32BitDirectPixels, sizeof(info->pixelFormat));
    }
    info->activeWidth = width;
    info->activeHeight = height;
    return kIOReturnSuccess;
}

IOReturn ArcXeIntelFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info)
{
    if (!info) return kIOReturnUnsupportedMode;
    bool monitor = false, found = false, scaled = false;
    ArcXeDisplayMode m {};
    uint32_t fbW = 0, fbH = 0;
    if (fModeLock) {
        IOLockLock(fModeLock);
        if (fJoined && fDisp) {
            monitor = true;
            if (const ArcXeDisplayMode *p = anyMode(mode, nullptr, &fbW, &fbH, &scaled)) { m = *p; found = true; }
        }
        IOLockUnlock(fModeLock);
    }
    if (monitor ? !found : mode != kModeID) return kIOReturnUnsupportedMode;
    bzero(info, sizeof(*info));
    info->appleTimingID = kIOTimingIDInvalid;
    if (!monitor) return kIOReturnSuccess;      // the firmware's timing, which was never read
    // The monitor's own timing, as its EDID gives it and as ArcXe programs it.
    IODetailedTimingInformationV2 *t = &info->detailedInfo.v2;
    info->flags = kIODetailedTimingValid;
    t->signalConfig = kIODigitalSignal;
    t->pixelClock = t->minPixelClock = t->maxPixelClock = (UInt64)m.clock * 1000ull;
    t->horizontalActive = m.width;
    t->horizontalBlanking = m.htotal - m.width;
    t->verticalActive = m.height;
    t->verticalBlanking = m.vtotal - m.height;
    if (m.hsyncStart >= m.width && m.hsyncEnd > m.hsyncStart && m.hsyncEnd <= m.htotal) {
        t->horizontalSyncOffset = m.hsyncStart - m.width;
        t->horizontalSyncPulseWidth = m.hsyncEnd - m.hsyncStart;
    }
    if (m.vsyncStart >= m.height && m.vsyncEnd > m.vsyncStart && m.vsyncEnd <= m.vtotal) {
        t->verticalSyncOffset = m.vsyncStart - m.height;
        t->verticalSyncPulseWidth = m.vsyncEnd - m.vsyncStart;
    }
    t->horizontalSyncConfig = (m.flags & ARCXE_MODE_PHSYNC) ? kIOSyncPositivePolarity : 0;
    t->verticalSyncConfig = (m.flags & ARCXE_MODE_PVSYNC) ? kIOSyncPositivePolarity : 0;
    t->numLinks = 1;
    // The scaling fields mean something in every timing of a framebuffer that has a scaler: 0 and 0 for one of the
    // monitor's own modes, which is not scaled. macOS takes only a mode whose timing says so as the base of the
    // scaled modes it installs (CoreDisplay's IOFBBuildModeList: without the flag its log has "scaleBase = 0 x 0"
    // and no scaled mode is ever asked about; seen on macOS 26.7.3).
    if (fScalerOn) info->flags |= kIOScalingInfoValid;
    if (scaled) {
        // (the timing macOS installed, said back: the monitor's timing with the framebuffer's size)
        t->horizontalScaled = fbW;
        t->verticalScaled = fbH;
        t->__reservedA[0] = (UInt32)mode;
    }
    return kIOReturnSuccess;
}

// --- Scaled modes (0.11.0; arcxefb_modes.h) --------------------------------------------------------------------------

// The fields of a timing this driver goes by, out of what macOS passes: a mode description (which holds a timing) or
// a bare timing. The timing's display mode number is its first reserved word (IOGraphics' detailedTimingModeID).
bool ArcXeIntelFramebuffer::timingOf(const void *description, IOByteCount size, arcxefb_timing *out)
{
    const IODetailedTimingInformationV2 *t = nullptr;
    if (!description || !out) return false;
    if (size == sizeof(IOFBDisplayModeDescription)) {
        const IOFBDisplayModeDescription *d = (const IOFBDisplayModeDescription *)description;
        if (!(d->timingInfo.flags & kIODetailedTimingValid)) return false;
        t = &d->timingInfo.detailedInfo.v2;
    } else if (size >= sizeof(IODetailedTimingInformationV2)) {
        t = (const IODetailedTimingInformationV2 *)description;
    } else {
        return false;
    }
    bzero(out, sizeof(*out));
    out->id = t->__reservedA[0];
    out->clockHz = t->pixelClock;
    out->hActive = t->horizontalActive;
    out->hBlanking = t->horizontalBlanking;
    out->vActive = t->verticalActive;
    out->vBlanking = t->verticalBlanking;
    out->scaledWidth = t->horizontalScaled;
    out->scaledHeight = t->verticalScaled;
    out->scalerFlags = t->scalerFlags;
    out->hInset = t->horizontalScaledInset;
    out->vInset = t->verticalScaledInset;
    return true;
}

// macOS asks: can this timing be shown? Yes for one of the monitor's modes with a framebuffer of another size that
// ArcXe's scaler fits to it; no for everything else (the monitor's own modes are this framebuffer's list already,
// and no other timing is programmed here).
IOReturn ArcXeIntelFramebuffer::validateDetailedTiming(void *description, IOByteCount descripSize)
{
    arcxefb_timing t;
    if (!timingOf(description, descripSize, &t) || !fModeLock) return kIOReturnUnsupported;
    const char *why = "no monitor's modes";
    uint32_t index = 0, milliHz = 0, mmW = 0, mmH = 0;
    IOLockLock(fModeLock);
    if (fJoined && fDisp && fOnline && !fNext) {
        why = arcxefb_timing_check(fDisp, &t, &index);
        if (!why) {
            milliHz = fDisp->modes[index - 1].refreshMilliHz;
            mmW = fDisp->widthMm;
            mmH = fDisp->heightMm;
        }
    }
    if (why) fScaledAskedNo++; else fScaledAskedYes++;
    IOLockUnlock(fModeLock);
    if (why) return kIOReturnUnsupportedMode;
    // What the mode would be, said back in the description: macOS takes the mode's size and depths from what the
    // framebuffer returns here, not from the timing it sent (CoreDisplay's IOFBDriverPreflight copies nominalWidth,
    // nominalHeight and maxDepthIndex out of the answer; a framebuffer that leaves them as they came installs
    // modes of no size, which are dropped again. Apple's IONDRVFramebuffer fills them the same way).
    if (descripSize == sizeof(IOFBDisplayModeDescription)) {
        IOFBDisplayModeDescription *d = (IOFBDisplayModeDescription *)description;
        d->info.nominalWidth = t.scaledWidth;
        d->info.nominalHeight = t.scaledHeight;
        d->info.refreshRate = (IOFixed1616)arcxefb_refresh_fixed(milliHz);
        d->info.maxDepthIndex = 0;
        d->info.imageWidth = (UInt16)(mmW > 0xffff ? 0 : mmW);
        d->info.imageHeight = (UInt16)(mmH > 0xffff ? 0 : mmH);
    }
    return kIOReturnSuccess;
}

// macOS hands over the timings it installed (all of them, each time: the list replaces the one before; nullptr or an
// empty list: none). The scaled ones this driver takes are modes of the framebuffer from here.
IOReturn ArcXeIntelFramebuffer::setDetailedTimings(OSArray *array)
{
    if (!fModeLock) return kIOReturnUnsupported;
    const uint32_t count = array ? array->getCount() : 0;
    arcxefb_timing *t = count ? (arcxefb_timing *)IOMalloc(sizeof(arcxefb_timing) * count) : nullptr;
    uint32_t n = 0;
    if (count && !t) return kIOReturnNoMemory;
    for (uint32_t i = 0; i < count; i++) {
        OSData *data = OSDynamicCast(OSData, array->getObject(i));
        if (data && timingOf(data->getBytesNoCopy(), data->getLength(), &t[n])) n++;
    }
    IOLockLock(fModeLock);
    // (the scaled mode that is lit stays in the table whatever the new list says: the framebuffer has its size
    // until the next mode set, and what is said of the current mode must go on being that size)
    arcxefb_scaled_mode lit {};
    const arcxefb_scaled_mode *was = fCurScaled ? arcxefb_scaled_by_id(&fScaled, fCurScaled) : nullptr;
    if (was) lit = *was;
    uint32_t taken = arcxefb_scaled_install(&fScaled, fJoined ? fDisp : nullptr, t, n);
    if (fCurScaled && !arcxefb_scaled_by_id(&fScaled, fCurScaled)) {
        if (was && fScaled.n == ARCXEFB_SCALED_MAX) fScaled.n--;
        if (was) { fScaled.m[fScaled.n++] = lit; taken = fScaled.n; }
        else fCurScaled = 0;
    }
    const uint32_t yes = fScaledAskedYes, no = fScaledAskedNo;
    char most[48] = "";
    uint32_t mw = 0, mh = 0;
    for (uint32_t k = 0; k < fScaled.n; k++)
        if ((uint64_t)fScaled.m[k].width * fScaled.m[k].height > (uint64_t)mw * mh) { mw = fScaled.m[k].width; mh = fScaled.m[k].height; }
    if (mw) snprintf(most, sizeof(most), ", the largest %ux%u", mw, mh);
    IOLockUnlock(fModeLock);
    if (t) IOFree(t, sizeof(arcxefb_timing) * count);
    setProperty("ArcXeFBScaledModes", (unsigned long long)taken, 32);
    FBLOG("%smacOS installed %u timing(s): %u scaled mode(s) taken%s (asked about so far: %u taken, %u not)", tag(), count,
          taken, most, yes, no);
    return kIOReturnSuccess;
}

// What the scaler takes, said to macOS (IOFBScalerInfo), once this framebuffer has a monitor's modes: the largest
// framebuffer its screen's memory holds, scaled down or up to the monitor's mode. Without it macOS installs no scaled
// modes, as before 0.11.0 (boot argument arcxefbscale=0).
void ArcXeIntelFramebuffer::publishScaler()
{
    uint32_t w = 0, h = 0;
    IOLockLock(fModeLock);
    if (fJoined && fDisp && fScalerOn) arcxefb_scaler_most(fDisp, &w, &h);
    IOLockUnlock(fModeLock);
    if (!w || !h) {
        removeProperty(kIOFBScalerInfoKey);
        return;
    }
    IODisplayScalerInformation info;
    bzero(&info, sizeof(info));
    info.scalerFeatures = kIOScaleCanUpSamplePixels | kIOScaleCanDownSamplePixels;
    info.maxHorizontalPixels = w;
    info.maxVerticalPixels = h;
    if (OSData *data = OSData::withBytes(&info, sizeof(info))) {
        setProperty(kIOFBScalerInfoKey, data);
        data->release();
    }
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
    // "If the device supports a hardware cursor and implements the setCursorImage() and setCursorState() calls it
    // should return true for this attribute" (IOFramebuffer.h). Asked once, by IOFramebuffer::open().
    if (attribute == kIOHardwareCursorAttribute && fCursor) {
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
    if (attribute == kIOPowerStateAttribute) {
        // IOFramebuffer's power change, on IOGraphics' power thread (IONDRVFramebuffer switches its NDRV here).
        // Nothing to switch: ArcXe powers the card. What IOGraphics needs to hear of a system sleep and wake is
        // said here (powerStateChange).
        powerStateChange((uint32_t)value);
        return kIOReturnSuccess;
    }
    if (attribute == kIODriverPowerAttribute) {
        // (a muxed controller's power change: not this card's)
        FBLOG("%sdriver power %lu", tag(), (unsigned long)value);
        return kIOReturnSuccess;
    }
    if (attribute == kArcXeFBSpeedAttribute && fWakeOwed) {
        // On IOGraphics' power thread, asked for by wakeWork: the wake is told here.
        fWakeOwed = false;
        fWakesLate++;
        wakeTell("once ArcXe had the card back");
    }
    return IOFramebuffer::setAttribute(attribute, value);
}

// --- System sleep and wake (0.10.0) -------------------------------------------------------------------------------
//
// At a system sleep IOFramebuffer clears "pagingState" on every framebuffer (IOFramebuffer::systemPowerChange, in
// its published source), and from then on every call WindowServer makes waits in IOFramebuffer::_extEntry until the
// driver says the framebuffer is awake again: handleEvent(kIOFBNotifyDidWake), which only counts on IOGraphics'
// power thread. IONDRVFramebuffer says it in its power change, when it leaves its sleep state. 0.9.0 said nothing,
// and after the first wake WindowServer's main thread waited there until the watchdog restarted the Mac.
//
// The wake may not be told before ArcXe has the card back: IOFramebuffer then clears the screen through the CPU
// and lets WindowServer draw, into memory that ArcXe is still putting back. ArcXe and the framebuffers are power
// children of the same PCI device and are woken one at a time, in the order they joined: the first framebuffer
// before ArcXe, the others after it. So this power change cannot wait for ArcXe (ArcXe's wake waits behind it).
// A framebuffer woken before ArcXe instead owes the wake: wakeWork looks for ArcXe from a thread of its own, and
// once ArcXe is awake, has IOGraphics call this driver again on its power thread. The only such call a driver can
// cause is the "low power" speed: setAggressiveness(kIOFBLowPowerAggressiveness, the level it has) makes
// IOFramebuffer set kIOFBSpeedAttribute from there (IOFramebuffer::checkPowerWork), and setAttribute tells the
// wake then.
void ArcXeIntelFramebuffer::publishConnectorProps(const ArcXeFBDisplay *d)
{
    if (d->connectorType) {
        if (OSData *data = OSData::withBytes(&d->connectorType, sizeof(d->connectorType))) {
            setProperty("connector-type", data);
            data->release();
        }
    }
    if (d->portNumber) {
        if (OSData *data = OSData::withBytes(&d->portNumber, sizeof(d->portNumber))) {
            setProperty("port-number", data);
            data->release();
        }
    }
    setProperty("AAPL,display-alias", (unsigned long long)fHead, 32);
}

void ArcXeIntelFramebuffer::callDisplayPower(bool on, bool force)
{
    const bool was = fDisplayAsleep;
    if (!on) {
        fDisplayAsleep = true;
        if (fVblCall) thread_call_cancel(fVblCall);
        if (was && !force) return;
    } else {
        fDisplayAsleep = false;
    }
    if (!on || was || force) {
        IOService *arcxe = copyArcXe();
        const OSSymbol *fn = OSSymbol::withCString(ARCXE_FN_DISPLAY_POWER);
        if (arcxe && fn) {
            ArcXeDisplayPower req = { ARCXE_DISPLAY_POWER_VERSION, fHead, on ? 1u : 0u, 0u };
            const IOReturn r = arcxe->callPlatformFunction(fn, false, &req, nullptr, nullptr, nullptr);
            if (r != kIOReturnSuccess && r != kIOReturnUnsupported)
                FBLOG("%sdisplay %s returned %#x", tag(), on ? "wake" : "sleep", r);
        }
        OSSafeReleaseNULL(fn);
        OSSafeReleaseNULL(arcxe);
    }
    if (on && fVblCall && !fStopping) {
        uint64_t period;
        const uint64_t frameNs = fFrameNs;
        nanoseconds_to_absolutetime(frameNs ? frameNs : kFrameNs, &period);
        fVblNext = mach_absolute_time() + period;
        thread_call_enter_delayed(fVblCall, fVblNext);
    }
}

void ArcXeIntelFramebuffer::powerStateChange(uint32_t to)
{
    const int from = fPowerSeen;
    fPowerSeen = (int)to;
    FBLOG("%spower state attribute %u (was %d)", tag(), to, from);
    if (from < 0 || (uint32_t)from == to) return;  // (the first: open() has set pagingState already)
    if (to == kPowerOff) {
        // System sleep: IOFramebuffer has written down what it keeps and cleared pagingState. Said as
        // IONDRVFramebuffer says it (it resets what the wake restores); a wake still owed is dropped.
        fSystemAsleep = true;
        fSleepsSeen++;
        fWakeOwed = false;
        if (fWakeCall) thread_call_cancel(fWakeCall);
        if (fVblCall) thread_call_cancel(fVblCall);
        handleEvent(kIOFBNotifyWillSleep, (void *)true);
        powerPublish();
        return;
    }
    if (fSystemAsleep) {
        // Any transition out of kPowerOff (including DarkWake kPowerOff -> kPowerDoze) MUST signal
        // kIOFBNotifyDidWake once ArcXe is awake, otherwise IOFramebuffer::pagingState stays 0
        // and WindowServer deadlocks forever inside IOFramebuffer::_extEntry.
        fSystemAsleep = false;
        fDisplayAsleep = (to == kPowerDoze);
        fWakesSeen++;
        if (arcxeAwake()) {
            wakeTell("at once: ArcXe has the card back");
            return;
        }
        fWakeOwed = true;
        fWakeOwedAt = mach_absolute_time();
        fWakeLooks = 0;
        fWakeKicks = 0;
        FBLOG("%swoken before ArcXe (state %u): the wake is told once ArcXe has the card back", tag(), to);
        wakeArm(10);
        return;
    }
    if (fWakeOwed) {
        // Track latest requested display state; wakeTell applies it once ArcXe is awake.
        fDisplayAsleep = (to == kPowerDoze);
        return;
    }
    if (to == kPowerDoze) {
        callDisplayPower(false, false);
        return;
    }
    if (to == kPowerOn) {
        callDisplayPower(true, false);
        return;
    }
}

void ArcXeIntelFramebuffer::wakeTell(const char *how)
{
    if (fPowerSeen == kPowerDoze)
        callDisplayPower(false, true);
    else if (fPowerSeen == kPowerOn)
        callDisplayPower(true, true);
    FBLOG("%swake told to IOGraphics (state %d, %s)", tag(), fPowerSeen, how);
    handleEvent(kIOFBNotifyDidWake, (void *)true);
    powerPublish();
}

// What the sleeps and wakes came to, for whoever reads the registry (ArcXeFBPower).
void ArcXeIntelFramebuffer::powerPublish()
{
    OSDictionary *d = OSDictionary::withCapacity(6);
    if (!d) return;
    auto num = [d](const char *key, unsigned long long v) {
        if (OSNumber *n = OSNumber::withNumber(v, 32)) { d->setObject(key, n); n->release(); }
    };
    num("Sleeps", fSleepsSeen);
    num("Wakes", fWakesSeen);
    num("WakesToldLate", fWakesLate);
    num("LastWakeLooks", fWakeLooks);
    num("LastWakeKicks", fWakeKicks);
    d->setObject("WakeOwed", fWakeOwed ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("ArcXeFBPower", d);
    d->release();
}

// Whether ArcXe is not asleep (arcxe_bridge.h, ARCXE_FN_AWAKE). No ArcXe, or one that does not answer: nothing to
// wait for.
bool ArcXeIntelFramebuffer::arcxeAwake()
{
    IOService *arcxe = copyArcXe();
    const OSSymbol *fn = OSSymbol::withCString(ARCXE_FN_AWAKE);
    bool awake = true;
    if (arcxe && fn) {
        ArcXeAwake q;
        bzero(&q, sizeof(q));
        q.version = ARCXE_AWAKE_VERSION;
        if (arcxe->callPlatformFunction(fn, false, &q, nullptr, nullptr, nullptr) == kIOReturnSuccess)
            awake = q.awake != 0;
    }
    OSSafeReleaseNULL(fn);
    OSSafeReleaseNULL(arcxe);
    return awake;
}

void ArcXeIntelFramebuffer::wakeArm(uint32_t ms)
{
    if (!fWakeCall || fStopping) return;
    AbsoluteTime deadline;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    thread_call_enter_delayed(fWakeCall, deadline);
}

void ArcXeIntelFramebuffer::wakeWork(thread_call_param_t p0, thread_call_param_t)
{
    ArcXeIntelFramebuffer *me = (ArcXeIntelFramebuffer *)p0;
    if (me->fStopping || !me->fWakeOwed) return;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - me->fWakeOwedAt, &ns);
    const uint32_t ms = (uint32_t)(ns / 1000000ull);
    if (!me->fWakeKicks) {
        // ArcXe's wake takes a few hundred milliseconds when the card kept its power, longer when it put the video
        // memory back. After 30 seconds the wake is told anyway: WindowServer must not wait for ever.
        if (!me->arcxeAwake() && ms < 30000) {
            me->fWakeLooks++;
            me->wakeArm(10);
            return;
        }
        FBLOG("%sArcXe %s after %u ms (%u looks): IOGraphics' power thread is asked to call", me->tag(),
              ms < 30000 ? "is awake" : "is STILL asleep", ms, me->fWakeLooks);
    } else {
        FBLOG("%sthe wake is still owed %u ms after it came: asking IOGraphics' power thread again (%u)", me->tag(),
              ms, me->fWakeKicks);
    }
    // (the level it has: only the call matters)
    unsigned long level = 0;
    if (me->getAggressiveness(kArcXeFBLowPowerAggressiveness, &level) != kIOReturnSuccess) level = 0;
    me->fWakeKicks++;
    me->setAggressiveness(kArcXeFBLowPowerAggressiveness, level);
    // (told at once, normally; looked at again in a second, for a few times)
    if (me->fWakeKicks < 10) me->wakeArm(1000);
}

IOReturn ArcXeIntelFramebuffer::getAttributeForConnection(IOIndex index, IOSelect attribute, uintptr_t *value)
{
    if (index != 0) return kIOReturnBadArgument;
    switch (attribute) {
    case kConnectionEnable:
    case kConnectionCheckEnable:
        // (the second monitor's framebuffer: nothing connected until ArcXe has lit its monitor)
        if (value) *value = fOnline ? 1 : 0;
        return kIOReturnSuccess;
    case kConnectionFlags:
        if (value) *value = 0;
        return kIOReturnSuccess;
    case kConnectionChanged:
        return kIOReturnSuccess;
    case kConnectionSupportsHLDDCSense:
        // (the monitor's EDID, once ArcXe has read it and handed it over: hasDDCConnect, getDDCBlock)
        return hasDDCConnect(index) ? kIOReturnSuccess : kIOReturnUnsupported;
    case kConnectionSupportsAppleSense:
    case kConnectionSupportsLLDDCSense:
        return kIOReturnUnsupported;            // without an EDID macOS treats it as an unknown display
    default:
        return IOFramebuffer::getAttributeForConnection(index, attribute, value);
    }
}

IOReturn ArcXeIntelFramebuffer::setAttributeForConnection(IOIndex index, IOSelect attribute, uintptr_t value)
{
    switch (attribute) {
    case kConnectionPower:
        if (!fSystemAsleep && !fWakeOwed)
            callDisplayPower(value != 0, false);
        return kIOReturnSuccess;
    case kConnectionFlags:
    case kConnectionProbe:
        return kIOReturnSuccess;
    default:
        return IOFramebuffer::setAttributeForConnection(index, attribute, value);
    }
}
