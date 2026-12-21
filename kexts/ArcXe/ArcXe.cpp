// SPDX-License-Identifier: MIT
//
// ArcXe: the core kext for Intel Arc A-series (DG2) cards. It claims the card's PCI device beside whatever drives
// the display, runs the bring-up in core/ on its own thread, and publishes what it found in the I/O registry.
//
//   boot-arg        effect
//   -arcxeoff       the driver leaves the card alone (the way back from any problem)
//   arcxe=1         default: look only (identity, memory layout, the firmware's display); no register is written
//                   except the GT wake request and the power controller's status mailbox
//   arcxe=2         also load the GuC firmware and ask it for its hwconfig table
//   arcxe=3         also reload the GuC for submission, open its buffer channel, set up the render engine and have
//                   the GPU execute a self-test batch
//   arcxe=4         also manage video memory and run the memory self-test
//   arcxe=5         also set up the copy engine, give it a context of its own, and have it clear and copy buffers
//   arcxe=6         also record the default context images, try the client interface from inside the driver, and
//                   then serve processes through it (ArcXeUserClient, at the end of this file; arcxe_uapi.h)
//   arcxe=7         also take the card's interrupt (MSI), unmask the GuC's and the engines' interrupts and prove
//                   each, so that a wait for the GuC or for a job sleeps instead of polling
//   arcxe=8         also set up the register state a 3D job relies on: the GT's workarounds and tunings, the
//                   engines' whitelists, the context workarounds in the default context images, the MOCS table, the
//                   GuC's frequency control, and a timer for jobs that never end
//   -arcxenoguard   ignore the boot guard
// /Library/ArcXe/config, lines of "key=<number>", is read at every run and can be changed without touching
// OpenCore:
//   level=<n>          overrides arcxe=<n>; 0 keeps the driver off
//   auto=0             do not run the bring-up at boot; wait for `sudo sysctl debug.arcxe_run=1`
//   busmaster=1        enable bus mastering before the first register access (Linux always does)
//   skip-pcode=1, settle-ms=<n>, stop-after=<stage number>, fw-timeout-ms=<n>     experiments (core/xe_core.h)
//   ggtt-batch=1, simple-ring=1, only-rcs=1, skip-reg-sr=1, no-slpc=1, skip-ct-probe=1, keep-context=1,
//   no-engine-check=1, batch-timeout-ms=<n>, guc-log-level=<n>
//                      level 3 experiments (core/xe_core.h, struct xe_options)
//   mem-no-scratch=1, mem-big-mb=<n>, mem-no-inval=1, mem-keep=1, mem-ro-batch=1         level 4 experiments
//   mig-size-kb=<n>, mig-no-ccs=1, mig-no-identity=1, mig-no-clear=1, mig-no-lrc-regs=1   level 5 experiments
//   client-empty-lrc=1, client-no-fw=1, client-job-timeout-ms=<n>, client-sysmem-mb=<n>   level 6 experiments
//   irq=0              level 7: take no interrupt; every wait polls, as at level 6
//   irq-no-guc=1, irq-no-engine=1      level 7 controls: leave that interrupt masked; its stage must then fail
//   wa-no-gt=1, wa-no-whitelist=1, wa-no-lrc=1, no-mocs=1, pc-no-start=1, no-job-timer=1
//                      level 8 controls: leave that stage's subject out; the stage must then fail (skip-reg-sr=1
//                      is the control of stage wa-engine)
//   no-slpc=1          level 8: leave the GuC's frequency control off (stage guc-pc is passed over)
//   pc-gucrc=1         level 8: also hand RC6 to the GuC, as Linux does (default: RC6 is left as it was found)
//   low-latency=<n>    1 (default): a client's queue made with Linux's low-latency hint is one the GuC answers
//                      with a high frequency at once; 2: every client's queue is; 0: none is (0.26.0)
//   desktop-family=N   with desktop=1 (0.29.0): the GPU family the desktop's compositor is told its Metal device is
//                      of. Nothing of the kernel's depends on it: the number is handed to the Metal driver in
//                      WindowServer, which has no environment anybody could set (the entry DesktopFamily of the
//                      registry property ArcXePipe; metal/driver/axm_pipe.h). 3: Metal3, which is also what the
//                      Metal driver answers when no number is given; 2: up to Mac2; 1: Common1 alone, the answer
//                      WindowServer got until 2026-12-05, with which Core Animation draws with its functions for
//                      floats instead of those for halves. Any other number is no number. Read at boot
//   guc-regset-linux=1 level 8: give the GuC exactly Linux xe's save/restore list, without the whitelist slots and
//                      MOCS registers
//   media=1            0.27.0: after level 8's stages, the video engines (the decoders, which also encode, and the
//                      enhancers; core/xe_media.c): each is set up and runs a batch, their classes' default context
//                      images are recorded, a client inside the driver runs jobs on them, and processes are then
//                      told of them and may make contexts on them (Mesa's Vulkan video queues). A stage of these
//                      that fails leaves the device serving without video engines; ArcXeMedia in the registry says
//                      which. No HuC firmware is loaded
//                      0.28.0: and the HuC firmware, if /Library/ArcXe/firmware/i915/dg2_huc_gsc.bin is there: the
//                      card's GSC is given 4 MiB of video memory, asked over its HECI interface to load and
//                      verify the image, and clients are then told a HuC runs (Mesa offers H.265 and VP9 decode
//                      and an encoder's rate control with it). Without the file, or if the GSC does not do it,
//                      the video engines are offered without. media-no-huc=1: it is not asked for
//   media-no-irq=1, media-no-lrc=1     its controls: the video engines' interrupts stay masked; no default image
//                      is recorded for their classes. Stage media-batch, or media-lrc, must then fail
//   st-go-on=1         level 8: a stage that fails does not end the run; the stages after it are tried too, and the
//                      run ends as failed at the first that did. For finding out what a card makes of each stage
//   pc-wait-ms=<n>     level 8: how long the GuC's frequency control is given to report a state (default: 5 ms)
//   clients=0          level 6: run the driver's own client test but let no process open the device
//   client-any-user=1  level 6: let any user's processes open the device (default: administrators only)
//   watch-ms=<n>, watch-step-ms=<n>, watch-mmio=1     before the run, sample the card's and its bridges' PCI
//                      configuration space for that long and log every change (nothing is written)
//   boot-settle-ms=<n> how long a run at boot waits before its first access to the card (default 20000)
//   boot-aer=1|2        diagnostics: at boot, one trace line per device from the root port down to the card with its
//                      PCIe AER status (sticky: what went wrong before the last warm reset); 2 also clears it. Nothing
//                      of the card is read if the root port reports an error in this boot. Default 0, off
//   boot-heartbeat-s=<n> diagnostics: from the start at boot until n s of uptime (at most 600), also when the
//                      driver then stays off, a trace line about the link above the card each time it changes
//                      and every 5 s, read from the root port only (nothing of the card). Default 0, off
//   metal=1            allow the service Metal looks for (arcxe_metal.h). It is still not there: after a bring-up
//                      asked for by hand that ended serving, `sudo sysctl debug.arcxe_metal=<seconds>` publishes it
//                      for that long, and `=0` takes it away. Never at boot.
//   pipe=1             allow the display pipe (arcxe_pipe.h; docs/HOW-IT-WORKS.md section 9). Nothing is there by
//                      it alone. After a bring-up asked for by hand that ended serving:
//                      `sudo sysctl debug.arcxe_agdc=<seconds>` makes the AGDC object for that long (`=0` takes it
//                      away), and while the accelerator service is published (metal=1 and debug.arcxe_metal) it
//                      answers IOServiceOpen type 4, the pipe's client, to root's processes. Never at boot, and
//                      gone with the next bring-up.
//   metal-at-boot=1, windowserver-at-boot=1, pipe-at-boot=1
//                      the one-shot boot experiment: removed from this file before anything is published, then
//                      one session for this boot, bound to one WindowServer (arcxe_boot.h): the service at boot
//                      (no timer), its Metal grant, and the display pipe with its AGDC object made before
//                      IOPresentment's map. Only if this boot's bring-up will run (auto=1, guard open).
//   desktop=1          the same session at every boot, and the setting stays (0.16.0): WindowServer composites on
//                      the card whenever this boot's bring-up runs (level 8, auto=1, the boot guard open). Its
//                      own brake: after two sessions in a row whose WindowServer ended within 20 s of taking the
//                      device, none is offered until /Library/ArcXe/desktop-guard is removed (arcxe_guard.h).
//   boot-rehearsal=1   with metal=1 and pipe=1, after a bring-up by hand: the same session at once, bound to the
//                      test program arcxe-rehearse instead of WindowServer (tests/metal/run_lifecycle.sh)
//   display=1          mode setting (core/xe_display.h): after a bring-up that got as far as level 4, bring the
//                      card's display engine up, look for a monitor (DisplayPort; since 0.23.0 also HDMI on a port
//                      the configuration table calls HDMI only) and light it, with a test picture,
//                      at its preferred mode. Only on a card no firmware lit (a virtual machine): a pipe a firmware
//                      left running is the framebuffer driver's picture and is not taken by this setting
//   display-width=<n>, display-height=<n>, display-hz=<n>, display-bpc=10, display-port=<1..5 for A, B, C, D, TC1>
//                      the mode display=1 lights instead of the preferred one, and where
//   display-mirror=1   with display=1, where the boot console is on another display adapter (a virtual machine):
//                      no test picture; the framebuffer has the console's size (the pipe's scaler fits it to the
//                      monitor) and the console's screen is copied to it, sixty times a second at most and only
//                      when it changed: the desktop, on the card's own output. The sysctl's word is "mirror"
//   display-takeover=1 with display=1, on a card a firmware did light and whose picture ArcXeFB adopted (a PC):
//                      take that picture over. The firmware's pipe is switched off and the monitor lit again by
//                      this driver, at the desktop's size, with the framebuffer in the very memory the firmware's
//                      was in: the desktop, the framebuffer driver and everybody's mappings stay where they are,
//                      and the screen is dark for the length of a mode set. The sysctl's word is "takeover"
//   display-modes=1    with that: tell ArcXeFB (arcxe_bridge.h, ARCXEFB_FN_DISPLAY). It then offers macOS the
//                      monitor's modes and its EDID instead of the one mode it adopted, and a mode chosen in System
//                      Settings is set by this driver. The sysctl's word is "modes"
//   display-heads=2    with those three (display=1, display-takeover=1, display-modes=1): a second monitor (0.19.0).
//                      ArcXeFB is asked, early at boot, for a second framebuffer (arcxe_bridge.h,
//                      ARCXEFB_FN_SECOND_HEAD; ArcXeFB 0.6.0), which is offline until, after the take-over, this
//                      driver has lit a second DisplayPort monitor on its second head (pipe C) and told that
//                      framebuffer: macOS then has a second display, as after a monitor was plugged in, and sets
//                      its modes through this driver. Without a second monitor the second framebuffer stays
//                      offline for the boot. The sysctl's words are "head=1" (or "second"): "on head=1",
//                      "1920x1080@60 head=1", "check head=1", "off head=1", "modes head=1"
//   display-heads=3    the same with a third monitor (0.23.0): ArcXeFB (0.9.0) is asked for a third framebuffer
//                      too, whose screen is the 32 MiB behind the second's, and the third head (pipe D) lights the
//                      monitor neither other head has. Each head takes the first such monitor in port order,
//                      DisplayPort before HDMI (so two DisplayPort monitors stay where display-heads=2 had them, and
//                      an HDMI monitor beside them is the third). The sysctl's words are "head=2" (or "third")
//   display-heads=4    the same with a fourth monitor (0.30.0): ArcXeFB (0.11.0) is asked for a fourth framebuffer,
//                      whose screen is the 32 MiB behind the third's, and the fourth head (pipe B) lights the monitor
//                      no other head has. Pipe B shares two slices of the data buffer with pipe A: with this
//                      setting the first head takes one of them from the mode set of the take-over on, so that the
//                      fourth comes and goes without the first one's picture changing (core/xe_display.c). Every
//                      connector of an A750 (three DisplayPort and one HDMI) then shows a monitor. The sysctl's
//                      words are "head=3" (or "fourth")
//   display-place-mb=<32..64>  (0.30.0) how much video memory each further monitor's screen has, which is the
//                      largest framebuffer a scaled mode of it can have: 32 holds 3840 x 2160 (the HiDPI desktop of
//                      1920 x 1080), 64 holds 5120 x 2880 (that of 2560 x 1440). Without the key: 32, and 64 where
//                      the firmware made BAR 2 large (resizable BAR, 1 GiB and more). All screens together are
//                      given at most half of BAR 2 (the card's page tables live there too): 64 does not fit four
//                      monitors on a card whose BAR 2 is 256 MiB, and 32 is then taken
//   display-force-port=<1..5 for A, B, C, D, TC1>  (0.23.0) that port's hot-plug pin is taken as up whatever it says,
//                      so that a monitor whose pin never comes up is read and lit (Linux's video=<connector>:e). Seen
//                      on an A750 whose HDMI connector (port C) never raises its pin. By hand: "force port=C",
//                      "unforce port=C", and "detect port=C" (that one port read anew)
//   display-hotplug=1  with display-modes=1 (0.20.0; arcxe_hotplug.h): once the framebuffer driver has the
//                      monitor's modes, the hot-plug pins are looked at four times a second. A monitor that is
//                      unplugged: its head goes dark and macOS is told that the display is disconnected (ArcXeFB
//                      0.7.0, ARCXEFB_FN_UNPLUGGED). A monitor that is plugged in, the same or another, into the
//                      same port or another: a head that shows nothing lights it, in the memory that head's
//                      framebuffer has always had, and macOS is told that a display is connected. With
//                      display-heads=2 that is also a second monitor plugged in after a boot with one. A monitor
//                      that pulses its pin has its link checked and trained anew if it lost it. No display
//                      interrupt is taken. The sysctl's words are "hotplug" (one look now), "unplug head=1" (that
//                      head's monitor is treated as unplugged until "replug") and "replug"
//   display-flip=1     with display-takeover=1 and desktop=1 (0.22.0; arcxe_pipe.h "scanouts", core/xe_display.c):
//                      a frame the desktop's compositor drew on the card is shown where it was drawn. Its Metal
//                      driver names the card's buffer that holds a display surface's frame, the display pipe points
//                      the head's plane at that buffer instead of copying the frame onto the screen, and answers
//                      when the vertical blank has taken it; the copy the card made of every frame into the
//                      surface's own memory is left out too. The pointer is then on the card's cursor plane
//                      (ArcXeFB 0.8.0 hands its picture and its place over, ARCXE_FN_CURSOR). A head this driver
//                      did not light, a surface that is not the screen's size, a transaction that is not all of
//                      one on all of the other: copied as before
//   `sudo sysctl debug.arcxe_display=<words>` does the same by hand at any time after such a bring-up:
//                      "on" (the preferred mode), "2560x1440" or "2560x1440@144", "off", "detect", "check"; and with
//                      a mode: "port=B", "bpc=10", "fb=2560x1600" (a framebuffer of that size, scaled by the pipe),
//                      "lanes=2", "rate=540000", "takeover" (also switch off a pipe a firmware lit; in place where
//                      ArcXeFB has its picture), "modes" (alone, or with a mode). Reading it gives what is lit;
//                      `ioreg -r -c ArcXe -d 1` has the whole of it under ArcXeDisplay
//
// Why a run at boot waits: this kext and Apple's firmware framebuffer driver (IONDRVFramebuffer) are matched on the
// card in the same instant, when macOS loads its System and Auxiliary kernel collections about 14 s into boot. On
// the A750 test machine, every boot in which this driver touched the card in the first few hundred milliseconds
// after that (registers, or configuration space alone) ended with the card gone from the PCI bus and the machine
// frozen; the same accesses a minute later succeeded every time. So at boot nothing reads or writes the card until
// the settle time is over; meanwhile only IOKit's own power-state bookkeeping is watched and logged. That goes for
// probe() and start() too, which run in that same instant: they use IOKit's cached properties only.
// `sudo sysctl debug.arcxe_run=1` runs the bring-up again on the running system, with the config as it is then.
//
// Trace and boot guard (arcxe_guard.h): every step of the bring-up is written to /Library/ArcXe/trace.log and
// forced to disk before it runs, so a machine that freezes says where. When the last attempt began and never ended,
// the driver stays off until the trace is removed. Nothing touches the card unless the trace can be written.
// (The first version kept a counter in NVRAM instead; on its first run on hardware the write was never flushed and
// the "sync now" request it sent was stored as a variable of its own, so the guard did not work. No NVRAM is used.)
//
// The mechanics here (own _start/_stop, one driver per match category on the PCI device, a start-up thread, named
// platform functions between kexts, a boot guard) follow nullmoth/nvidia-macos-driver's NVRM.kext; no code is
// taken from it.

#include <IOKit/IOLib.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLocks.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <IOKit/graphics/IOAccelerator.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <libkern/version.h>
#include <mach/kmod.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sysctl.h>

#include "arcxe_xnu.h"
#include "arcxe_bridge.h"
#include "arcxe_guard.h"
#include "arcxe_metal.h"
#include "arcxe_pipe.h"
#include "arcxe_boot.h"
#include "arcxe_hotplug.h"
#include "arcxe_agdc_class.h"
#include "../ArcXeFB/arcxefb_geom.h"       // where a console may lie (plain C, shared with ArcXeFB and the host tests)

#define ARCXE_VERSION "0.31.0"
#define ARCXE_WAKE_QUIET_MS 10000u      // no hot-plug look for this long after a wake: the monitors wake at their pace

extern "C" kern_return_t _start(kmod_info_t *ki, void *d);
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(com.arcxe.driver.ArcXe, ARCXE_VERSION, _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }

namespace {

void setNumber(OSDictionary *d, const char *key, uint64_t value, unsigned bits = 64)
{
    if (OSNumber *n = OSNumber::withNumber(value, bits)) { d->setObject(key, n); n->release(); }
}

void setString(OSDictionary *d, const char *key, const char *value)
{
    if (OSString *s = OSString::withCString(value)) { d->setObject(key, s); s->release(); }
}

} // namespace

// The service Metal looks for (arcxe_metal.h): a subclass of IOGraphicsFamily's IOAccelerator, because Metal asks
// IOKit for the services of that class, and nothing more than that. It has no user client and no method of its own.
// The reserved bytes are not used: they make the object large enough for IOAccelerator's own members should a
// later macOS give that class some (in the SDK and in macOS 26 it has none), and ArcXe checks the size the running
// kernel reports before it makes one.
//
// Since 0.10.0 it answers one kind of IOServiceOpen, type 4, the display pipe's client (ArcXePipeClient below),
// and that only while the pipe is allowed (pipe=1 and the rest: arcxe_pipe.h) and only to root's processes. For
// everything else, and whenever the pipe is not allowed, the answer is IOService's own, as in 0.9.0.
class ArcXe;

class ArcXeAccelerator : public IOAccelerator {
    OSDeclareDefaultStructors(ArcXeAccelerator)
public:
    uint8_t reserved[256];
    ArcXe *fOwner;                                  // set before the service is attached; ArcXe outlives it

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(ArcXeAccelerator, IOAccelerator)

static IOReturn arcxe_new_accelerator_client(ArcXeAccelerator *accel, task_t owningTask, void *securityID, UInt32 type,
                                             OSDictionary *properties, IOUserClient **handler);

// The AGDC object (arcxe_pipe.h, arcxe_agdc_class.h): a subclass of Apple's AppleGraphicsDeviceControl. What it
// answers is arcxe_agdc_attribute(); what it is here is what the reading of the class's other users asks of it
// (docs/HOW-IT-WORKS.md section 9, "The middle route, read to its end"):
//   - it carries the property NeedsPolicyDriver = false before it is started, so AppleGraphicsDevicePolicy's
//     probe declines it;
//   - it refuses attribute 3, the GPU wrangler's start signal, like everything else that is not one of the four;
//   - it hangs under ArcXe, not directly under the card's PCI device (AppleGraphicsPowerManagement keeps a
//     pointer to an object whose parent is named like a GPU, and never lets go of it);
//   - attribute 0x980 names the PCI device and the framebuffer as the objects they are, which this object holds
//     for as long as it lives (two framebuffers where a second monitor has one of its own, 0.19.0: the second
//     is the second entry, and so framebuffer 1 to attributes 0x921 and 0x711 and pipe 1 to the pipe's clients;
//     three with a third monitor, 0.23.0, the third being framebuffer 2 and pipe 2; four with a fourth, 0.30.0);
//   - it lets no task open it: Apple's base class would let in WindowServer, which is not to meet it yet;
//   - it can be taken away: the base class's terminate refuses while the provider lives, so this one goes
//     straight to IOService's.
// It holds everything it needs itself (the answers, a lock, the two objects), so a late question from the
// wrangler, which keeps a reference of its own for a while after the object was taken away, finds all of it.
class ArcXeGraphicsDeviceControl : public AppleGraphicsDeviceControl {
    OSDeclareDefaultStructors(ArcXeGraphicsDeviceControl)

    IOLock *fLock;
    arcxe_agdc fDesc;
    IOPCIDevice *fCard;
    IOFramebuffer *fFramebuffer;
    IOFramebuffer *fExtra[ARCXE_AGDC_EXTRA_FBS];    // the second, third and fourth monitors', in that order, or nothing
    ArcXe *fOwner;                                  // the boot session's admission; ArcXe outlives the object

public:
    bool setUp(const arcxe_agdc *desc, IOPCIDevice *card, IOFramebuffer *framebuffer, IOFramebuffer *const *extra,
               ArcXe *owner);
    void copyDesc(arcxe_agdc *out);
    uint32_t framebuffers();
    void setMode(uint32_t head, uint32_t width, uint32_t height);
    uint64_t registryIDOf(uint64_t object);
    void free() override;

    using AppleGraphicsDeviceControl::vendor_doDeviceAttribute;
    IOReturn vendor_doDeviceAttribute(unsigned int attribute, unsigned long *in, unsigned long inSize, unsigned long *out,
                                      unsigned long *outSize, IOExternalMethodArguments *arguments) override;
    bool terminate(IOOptionBits options = 0) override;
    IOReturn message(UInt32 type, IOService *provider, void *argument = NULL) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(ArcXeGraphicsDeviceControl, AppleGraphicsDeviceControl)

bool ArcXeGraphicsDeviceControl::setUp(const arcxe_agdc *desc, IOPCIDevice *card, IOFramebuffer *framebuffer,
                                       IOFramebuffer *const *extra, ArcXe *owner)
{
    if (!desc || !card || !framebuffer || !arcxe_agdc_valid(desc)) return false;
    // (the description names each further framebuffer exactly when there is one, in order: none after a gap)
    for (unsigned i = 0; i < ARCXE_AGDC_EXTRA_FBS; i++) {
        IOFramebuffer *f = extra ? extra[i] : nullptr;
        if ((desc->extra[i].object != 0) != (f != nullptr) || (f && desc->extra[i].object != (uint64_t)(uintptr_t)f))
            return false;
        if (f && i && !extra[i - 1]) return false;
    }
    fLock = IOLockAlloc();
    if (!fLock) return false;
    fOwner = owner;
    fDesc = *desc;
    fCard = card;
    fCard->retain();
    fFramebuffer = framebuffer;
    fFramebuffer->retain();
    for (unsigned i = 0; i < ARCXE_AGDC_EXTRA_FBS; i++) {
        fExtra[i] = extra ? extra[i] : nullptr;
        if (fExtra[i]) fExtra[i]->retain();
    }
    return true;
}

void ArcXeGraphicsDeviceControl::free()
{
    for (unsigned i = 0; i < ARCXE_AGDC_EXTRA_FBS; i++) OSSafeReleaseNULL(fExtra[i]);
    OSSafeReleaseNULL(fFramebuffer);
    OSSafeReleaseNULL(fCard);
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    AppleGraphicsDeviceControl::free();
}

void ArcXeGraphicsDeviceControl::copyDesc(arcxe_agdc *out)
{
    bzero(out, sizeof(*out));
    if (!fLock) return;
    IOLockLock(fLock);
    *out = fDesc;
    IOLockUnlock(fLock);
}

// How many framebuffers the object names (and so how many pipes its clients choose from).
uint32_t ArcXeGraphicsDeviceControl::framebuffers()
{
    if (!fLock) return 1;
    IOLockLock(fLock);
    const uint32_t n = arcxe_agdc_fbs(&fDesc);
    IOLockUnlock(fLock);
    return n;
}

// The mode this object answers with for a framebuffer, after that framebuffer has set another (mode setting,
// 0.18.0) or, for a further one, once its monitor is lit (0.19.0). A head's framebuffer is the head's place in the
// list: head 1 the second entry, head 2 the third.
void ArcXeGraphicsDeviceControl::setMode(uint32_t head, uint32_t width, uint32_t height)
{
    if (!fLock) return;
    IOLockLock(fLock);
    if (head == 0) {
        fDesc.width = width;
        fDesc.height = height;
    } else if (head - 1 < ARCXE_AGDC_EXTRA_FBS && fDesc.extra[head - 1].object) {
        fDesc.extra[head - 1].width = width;
        fDesc.extra[head - 1].height = height;
    }
    IOLockUnlock(fLock);
}

// The registry ID of one of the objects attribute 0x980 names; 0 for anything else.
uint64_t ArcXeGraphicsDeviceControl::registryIDOf(uint64_t object)
{
    if (object && object == (uint64_t)(uintptr_t)fFramebuffer) return fFramebuffer->getRegistryEntryID();
    for (unsigned i = 0; object && i < ARCXE_AGDC_EXTRA_FBS; i++)
        if (fExtra[i] && object == (uint64_t)(uintptr_t)fExtra[i]) return fExtra[i]->getRegistryEntryID();
    if (object && object == (uint64_t)(uintptr_t)fCard) return fCard->getRegistryEntryID();
    return 0;
}

IOReturn ArcXeGraphicsDeviceControl::vendor_doDeviceAttribute(unsigned int attribute, unsigned long *in, unsigned long inSize,
                                                              unsigned long *out, unsigned long *outSize,
                                                              IOExternalMethodArguments *arguments)
{
    if (!fLock) return kIOReturnUnsupported;
    size_t size = outSize ? (size_t)*outSize : 0;
    IOLockLock(fLock);
    const uint32_t r = arcxe_agdc_attribute(&fDesc, attribute, in, (size_t)inSize, out, outSize ? &size : nullptr);
    IOLockUnlock(fLock);
    return (IOReturn)r;
}

bool ArcXeGraphicsDeviceControl::terminate(IOOptionBits options)
{
    return IOService::terminate(options);
}

// The class's one message asks for the GPU's PCI device. The base class answers with the object's provider if that
// is one; this object's provider is ArcXe, so it answers with the card itself.
IOReturn ArcXeGraphicsDeviceControl::message(UInt32 type, IOService *provider, void *argument)
{
    if (type == 0xe001400a && argument && fCard) {
        *(IOPCIDevice **)argument = fCard;
        return kIOReturnSuccess;
    }
    return AppleGraphicsDeviceControl::message(type, provider, argument);
}

// (newUserClient is defined after ArcXe: the boot session decides who may open the object)

// The pipe's client: one for each IOServiceOpen of type 4 on the accelerator. What the selectors do is
// arcxe_pipe.h's; this class carries the calls there and back, under ArcXe's pipe lock. Defined after ArcXe.
class ArcXePipeClient : public IOUserClient {
    OSDeclareDefaultStructors(ArcXePipeClient)

    ArcXe *fOwner;
    task_t fTask;
    int fPid;                                       // the opener's, for the boot session's identity
    bool fRoot, fListed, fAsyncSet;
    OSAsyncReference64 fAsync;

    void closePipe();

public:
    arcxe_pipe_client fPipe;                        // under the owner's pipe lock

    task_t task() const { return fTask; }
    int pid() const { return fPid; }
    ArcXe *owner() const { return fOwner; }
    int sendWords(const uint64_t *words);
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
};

OSDefineMetaClassAndStructors(ArcXePipeClient, IOUserClient)

class ArcXe : public IOService {
    OSDeclareDefaultStructors(ArcXe)

    IOPCIDevice *fPCI = nullptr;
    xe_os fOS {};
    IOBufferMemoryDescriptor *fCoreMem = nullptr;   // struct xe_device, owned by the C core
    IOBufferMemoryDescriptor *fLogMem = nullptr;
    void *fCore = nullptr;
    uint32_t fLevel = 1;
    volatile UInt32 fThread = 0;                    // 0 none, 1 running, 2 bring-up finished, 3 stayed off
    uint32_t fBootLevel = 1;                        // from boot-args, before the config file
    bool fNoGuard = false;
    bool fManual = false;                           // this run was asked for through the sysctl
    bool fCoreUsed = false;                         // the core holds state from an earlier run
    bool fSysctl = false;
    // The core is not reentrant. Whoever calls into it is "in the core" from coreEnter() to coreLeave(): a client's
    // call, a bring-up, the removal. The lock, and how the card's interrupt (level 7) fits in, are in arcxe_xnu.h.
    bool fServing = false;                          // processes may open the device (under the core's lock)
    bool fServeClients = true;                      // config: clients=
    bool fAnyUser = false;                          // config: client-any-user=
    // The service Metal looks for: when it may exist is arcxe_metal.h's to say. All of this is under fMetalLock.
    IOLock *fMetalLock = nullptr;
    arcxe_metal fMetal {};
    ArcXeAccelerator *fAccel = nullptr;
    // Withdrawn but not yet terminated. A withdrawal under a lock only takes the object out of fAccel/fAgdc;
    // reapWithdrawn() terminates it after every lock is let go, never from a client's own call (a synchronous
    // termination waits for the clients' calls to end, and their stop() takes these locks: 0.13.1 deadlocked so).
    ArcXeAccelerator *fAccelGoing = nullptr;        // under fMetalLock
    thread_call_t fMetalCall = nullptr;             // takes the service away when its time is up
    bool fMetalSysctl = false;
    // The one-shot boot experiment's session (arcxe_boot.h): which WindowServer it belongs to, and whether it is
    // over. fBootLock is a leaf: nothing else is taken while it is held.
    IOLock *fBootLock = nullptr;
    arcxe_boot fBoot {};
    // A rehearsal of the session after a bring-up by hand (boot-rehearsal=1 with metal=1 and pipe=1): the same
    // objects and rules, bound to a test program of that name instead of WindowServer, which it never admits.
    bool fBootRehearsal = false;                    // under fBootLock
    bool bootNameMatches(const char *name);
    static const arcxe_metal_ops sMetalOps;
    static int metalOpPublish(void *ctx);
    static void metalOpWithdraw(void *ctx);
    static void metalOpTimerArm(void *ctx, uint64_t when_us);
    static void metalOpTimerCancel(void *ctx);
    static void metalTimerEntry(thread_call_param_t p0, thread_call_param_t p1);
    void metalReset(const char *why);
    void metalReport();
    void reapWithdrawn();
    void bootWithdraw(const char *why);
    void bootReport();

    // The display pipe (arcxe_pipe.h). fPipeLock: the AGDC object's switch and the object, whether a pipe client
    // may be opened, the open clients and each one's state, the marks. Never taken while fMetalLock is wanted
    // (the accelerator's end, under fMetalLock, ends its clients, which take fPipeLock: that order and no other).
    IOLock *fPipeLock = nullptr;
    arcxe_metal fAgdcSwitch {};                     // when the AGDC object may exist: the accelerator service's rule
    ArcXeGraphicsDeviceControl *fAgdc = nullptr;
    ArcXeGraphicsDeviceControl *fAgdcGoing = nullptr;   // withdrawn, not yet terminated (reapWithdrawn)
    thread_call_t fAgdcCall = nullptr;              // takes the object away when its time is up
    thread_call_t fPipeCall = nullptr;              // the pipe's work: copies and messages
    bool fAgdcSysctl = false;
    bool fPipeAllowed = false;                      // pipe=1, a bring-up by hand, serving (the test's surface pipe)
    bool fPipeBoot = false;                         // pipe-at-boot=1 consumed at this boot: the boot session's pipe
    bool fPipeReady = false;                        // the fixed framebuffer is mapped and the AGDC object exists
    bool fBootWithdrawPending = false;              // the session's WindowServer died: the worker withdraws
    bool fGrantTracePending = false;                // the grant was given: the worker writes the trace line
    int fGrantTracePid = 0;
    bool fDesktop = false;                          // this boot's session came from desktop=1 (it has a guard)
    uint32_t fDesktopEarlyEnds = 0;                 // what /Library/ArcXe/desktop-guard said at this boot
    uint64_t fGrantUs = 0;                          // when the session's WindowServer took the device
    char fBootWhyNot[96] {};                        // why the boot pipe was not made, for the report
    // A screen the pipe copies frames to, one for each framebuffer (arcxe_pipe.h: a pipe client says which with
    // selector 0, the framebuffer's place in the AGDC object's list). [0]: the firmware framebuffer's memory, or
    // the console on another display adapter. [1]: the second monitor's, which is the place head 1's framebuffers
    // live in (0.19.0); [2]: the third monitor's, head 2's (0.23.0). All of it under fPipeLock.
    struct PipeScreen {
        arcxe_pipe_image image {};          // the screen's memory, kept mapped for every transaction
        size_t mapBytes = 0;
        IOMemoryMap *map = nullptr;
        // The pointer ArcXeFB draws on this screen (arcxe_bridge.h, arcxe_cursor.h): its lock and its state, while
        // the pipe is attached; the framebuffer is retained meanwhile.
        arcxefb_cursor_share cursorShare {};
        IOService *cursorFb = nullptr;
        uint32_t modeWidth = 0, modeHeight = 0;     // the mode the AGDC object answers with for this framebuffer
        uint64_t copies = 0;                // transactions of this screen's pipe that were copied
        bool flipped = false;               // the head's plane was last pointed at a client's buffer by this pipe
        uint64_t flips = 0;                 // transactions of this screen's pipe that were shown so
    };
    PipeScreen fScreen[ARCXE_DISPLAY_HEADS];
    uint64_t fPipeCopyUs = 0, fPipeCopyLastUs = 0, fPipeCopyMaxUs = 0, fPipeCopyPasses = 0;    // under fPipeLock
    void cursorAttach(bool on);
    void cursorAttachHead(uint32_t head);
    bool screenAttachHead(uint32_t head);
    void screenDetachHead(uint32_t head);
    // The framebuffers of the heads beside the first (ArcXeFB's heads 1 and 2; config display-heads=2 or 3), [0]
    // unused: asked for once, early at boot, before the AGDC object names the card's framebuffers, in order (head 2's
    // only where head 1's was made). Retained until the driver stops. Set before anything else can use them and never
    // changed afterwards.
    IOService *fHeadFb[ARCXE_DISPLAY_HEADS] = {};
    bool isHeadFb(const OSObject *o) const {
        for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) if (o && o == fHeadFb[h]) return true;
        return false;
    }
    uint32_t extraFbs() const {                     // how many of them there are (they are made in order)
        uint32_t n = 0;
        while (n + 1 < ARCXE_DISPLAY_HEADS && fHeadFb[n + 1]) n++;
        return n;
    }
    // Where their screens are: video memory those framebuffers have given to macOS since they were made, one
    // ARCXE_SECOND_PLACE_BYTES for each from fExtraPlaceOffset on, which the core is told to keep out of use at every
    // bring-up from then on (ArcXeOptions; the core gives head h its h-th part).
    uint64_t fExtraPlaceOffset = 0, fExtraPlaceBytes = 0;
    // ... and how much each has (arcxe_display_place_each: 32 MiB, 64 where BAR 2 is large or the config says so)
    uint64_t fPlaceEach = ARCXE_SECOND_PLACE_BYTES;
    uint32_t fPlaceCfgMb = 0;                       // config: display-place-mb=
    int fDisplayHeadsCfg = 1;                       // config: display-heads=
    void extraHeadsEarly(uint32_t heads, bool wanted, const char *whyNot);
    IOService *copyFramebufferOfHead(uint32_t head);
    static const char *headWord(uint32_t head) { return head == 0 ? "first" : head == 1 ? "second" : head == 2 ? "third" : "fourth"; }
    // ... as the registry's keys have it ("ArcXeDisplaySecond", "FlipsThirdScreen"), and the pipe a head is
    // (core/xe_display.c, head_pipes: A, C, D, B)
    static const char *headKey(uint32_t head) { return head == 0 ? "First" : head == 1 ? "Second" : head == 2 ? "Third" : "Fourth"; }
    static char headPipe(uint32_t head) { return head < 4 ? "ACDB"[head] : '?'; }
    // A lit head's output in the status lines: "link 270000 kHz x 4" (DisplayPort), "HDMI 148500 kHz" (HDMI mode)
    // or "HDMI (as DVI) 148500 kHz" (lanes are DisplayPort's: an HDMI head has none)
    static const char *linkWords(char *out, size_t cap, const ArcXeDisplayState &st) {
        if (st.hdmi) snprintf(out, cap, "HDMI%s %u kHz", !st.hdmiMode ? " (as DVI)" : st.hdmiScrambled ? " (scrambled)" : "", st.linkRate);
        else snprintf(out, cap, "link %u kHz x %u", st.linkRate, st.lanes);
        return out;
    }
    uint32_t fBringUpsRefused = 0;                  // bring-ups refused because the device was open (0.15.2)
    bool fScreenForeign = false;                    // the screen is another display adapter's memory, not the card's
    uint64_t fScreenWordWriteUs = 0;
    uint64_t fScreenReadUs = 0, fScreenWriteUs = 0; // the speed test of the screen's mapping: a MiB read, written back
    uint64_t fSourceReadUs = 0, fSourceReads = 0;   // a MiB of a frame's surface read, summed over the first frames
    uint8_t *fProbe = nullptr;                      // a MiB of plain memory for the two
    void screenSpeedTest();
public:
    void sourceSpeedProbe(const arcxe_pipe_image *im);     // called with the pipe lock held (a frame's surface)
private:
    uint16_t fDeviceID = 0;
    arcxe_pipe_marks fPipeMarks {};
    // Frames shown where they were drawn (0.22.0, config display-flip=1; arcxe_pipe.h "scanouts"). The table is
    // under fPipeLock; the core's slots it names are pinned and let go of inside the core, without that lock.
    bool fFlipCfg = false;                          // config: display-flip=1
    uint32_t fDesktopFamily = 0;                    // config: desktop-family=1..3 (0.29.0); 0: none named
    arcxe_pipe_scanouts fScanouts {};
    arcxe_pipe_shown fPipeShown {};                 // the surfaces the pipe was handed for the screen (fPipeLock)
    uint32_t fFlipAnswers[3] = {};                  // marks answered: copy it, it will be flipped, name its buffer (fPipeLock)
    uint32_t fFlipCoreRefused = 0;                  // flips the core did not make (fPipeLock)
    int fFlipCoreLastError = 0;
    volatile SInt32 fCursorPlaneCalls = 0, fCursorPlaneShown = 0;
    // What became of the calls that name a scanout (ARCXE_DOOR_SCANOUT), for the report: how many came, how many
    // were not listened to and why (a bit each: 1 no display-flip=1, 2 no boot pipe, 4 the pipe is not ready, 8 not
    // the session's process, 16 arguments), the last error of one that was, and what the last one asked for.
    volatile SInt32 fScanoutCalls = 0, fScanoutCallsRefused = 0, fScanoutCallsFailed = 0;
    volatile UInt32 fScanoutRefusedWhy = 0;
    volatile SInt32 fScanoutLastError = 0;
    uint64_t fScanoutLastAddress = 0;
    uint32_t fScanoutLastWidth = 0, fScanoutLastHeight = 0, fScanoutLastRow = 0;
    // A head's pointer is on its cursor plane: what its framebuffer was last answered (cursorForFb). Only such a
    // head's frames are flipped: a pointer drawn into the screen's own memory is on no frame shown from elsewhere,
    // and a framebuffer driver that never asks (an older ArcXeFB, arcxefbcursor=0) draws it there.
    volatile bool fCursorOnPlane[ARCXE_DISPLAY_HEADS] = {};
    void scanoutsDrop(task_t task);                 // not called with fPipeLock held, nor in the core
    IOReturn cursorForFb(struct ArcXeCursor *io);
public:
    int pipeFlip(task_t task, int pid, uint32_t index, uint32_t surface, const arcxe_pipe_rect *sr, const arcxe_pipe_rect *dr);
    int pipeFlipDone(uint32_t index);
    void pipeUnflip(uint32_t index);
private:
    ArcXePipeClient *fPipeClients[ARCXE_PIPE_MAX_CLIENTS] {};
    arcxe_pipe_state fPipeClosed {};                // the sum of what closed clients did
    uint32_t fPipeClosedWhy[ARCXE_PIPE_WHY_COUNT] = {};     // ... and why their transactions ended
    uint64_t fPipeClosedUnknownSets = 0;            // ... and the bits of what they set that this pipe does not know
    uint32_t fPipeClosedColorMatrixSets = 0;
    uint32_t fPipeClosedFlips[4] = {};              // ... and their flips, missed flips, late flips, unflips
    uint32_t fPipeOpens = 0, fPipeOpensRefused = 0, fAgdcClassRefusals = 0;
    char fAgdcWhyNot[96] {};
    static const arcxe_metal_ops sAgdcOps;
    static int agdcOpPublish(void *ctx);
    static void agdcOpWithdraw(void *ctx);
    static void agdcOpTimerArm(void *ctx, uint64_t when_us);
    static void agdcOpTimerCancel(void *ctx);
    static void agdcTimerEntry(thread_call_param_t p0, thread_call_param_t p1);
    static void pipeWorkEntry(thread_call_param_t p0, thread_call_param_t p1);
    static uint64_t doorRegistryID(void *ctx, uint64_t object);
    void pipeReset(const char *why);
    void pipeReport();
    void displayIrqReport();
    void bootPipeEarly();
    bool consoleMode(uint32_t *width, uint32_t *height, uint32_t *rowBytes, char *why, size_t whyLen);
    IOMemoryMap *bootPipeMapForeign(IOService *fb, uint32_t width, uint32_t height, uint32_t rowBytes, char *why,
                                    size_t whyLen);
    void bootPipeFailed(const char *why);
    void bootPipeAfterBringUp(const ArcXeInfo &info);
    // the boot console's rows (the firmware framebuffer), read before the card may be touched
    uint32_t fConsoleRowBytes = 0;
    // The boot heartbeat (config boot-heartbeat-s=<seconds>, diagnostics only): from this driver's start until that
    // much uptime, a trace line about the link above the card, read from the root port only (nothing of the card),
    // each second it changes and every five seconds anyway. The trace is forced to disk line by line, so after a
    // boot that froze it shows how long the kernel lived and whether the link was up until then.
    thread_call_t fBeatCall = nullptr;
    uint32_t fBeatUntilMs = 0, fBeatTicks = 0;
    char fBeatLast[200] {};
    bool fBeatDumped = false;           // the PCI snapshot of an error the root port reported was taken
    static void beatEntry(thread_call_param_t p0, thread_call_param_t p1);
    void beatStart(uint32_t seconds);

    // mode setting (core/xe_display.h): what this driver itself lit on the card's own outputs
    IOLock *fDisplayLock = nullptr;                 // one request at a time; nothing else is taken under it but the core
    IOMemoryMap *fDisplayMap = nullptr;             // the framebuffer, write-combining, for the test picture
    bool fDisplaySysctl = false;
    bool fFreqSysctl = false;
    bool fMediaSysctl = false;
    int fDisplayCfg = 0;                            // config: display=
    ArcXeDisplayRequest fDisplayCfgReq {};          // config: display-width= and the others
    char fDisplayStatus[160] {};                    // what the sysctl reads (under fDisplayLock)
    void displayReport(uint32_t head, const ArcXeDisplayState &st, const char *note);
    void displayPaint(const ArcXeDisplayState &st);
    void displayUnmap();
    int displayLight(const ArcXeDisplayRequest &req, bool takeover, bool mirror, const char *who, bool placeOnly = false);
    // The framebuffer in place (0.18.0): on a card a firmware lit, what this driver lights lives in the video
    // memory the firmware's framebuffer was in, which is the picture ArcXeFB adopted and the desktop is on. All of
    // it under fDisplayLock. Joined: ArcXeFB has been given the monitor's modes and sets them through this driver.
    // Heads 1 to 3 (0.19.0, 0.23.0, 0.30.0), a second monitor on pipe C, a third on pipe D and a fourth on pipe B, are always "in place": no
    // firmware lit them, so each one's place is video memory of that head's own (arcxe_core_display_place), large
    // enough for its monitor's largest mode.
    struct DisplayHead {
        bool inPlace = false, joined = false;
        bool asleep = false;        // powered down by display sleep (ARCXE_FN_DISPLAY_POWER)
        // Hot-plug (0.20.0): the port the head's monitor is on and a number for that monitor (from its EDID), as
        // its framebuffer driver was last told; gone: that monitor was unplugged, the head is dark, macOS was told.
        bool gone = false;
        // ... and ghost: gone, but macOS was not told, because it was the last display it had (it does not
        // survive having none: arcxe_hotplug.h). The framebuffer still answers "connected"; told as soon as
        // another head shows a monitor, or never, if this head's monitor comes back first.
        bool ghost = false;
        uint32_t port = 0;
        uint64_t monitorKey = 0;
        uint32_t sequence = 0;      // how many monitors its framebuffer was told of (ArcXeFBDisplay.sequence)
        uint64_t placeOffset = 0, placeCapacity = 0;    // that memory: where in video memory, how much of it
        uint32_t placeWidth = 0, placeHeight = 0, placeRowBytes = 0;    // the desktop's framebuffer there now
        ArcXeDisplayRequest last {};                    // the request that lit what is lit, to light it again
        uint32_t fbModeSets = 0, fbModeSetFailures = 0, fbRelit = 0;
    };
    DisplayHead fHead[ARCXE_DISPLAY_HEADS];
    char fDisplayStatusH[ARCXE_DISPLAY_HEADS][160] {};  // heads 1 and 2's lines of what the sysctl reads ([0] unused:
                                                        // fDisplayStatus is head 0's) (under fDisplayLock)
    char *headStatus(uint32_t head) { return head && head < ARCXE_DISPLAY_HEADS ? fDisplayStatusH[head] : fDisplayStatus; }
    bool anyJoined() const {
        for (uint32_t h = 0; h < ARCXE_DISPLAY_HEADS; h++) if (fHead[h].joined) return true;
        return false;
    }
    IOService *copyCardFramebuffer(uint64_t *phys, uint32_t *width, uint32_t *height, uint32_t *rowBytes);
    int displayJoin(uint32_t head, const char *who);
    int displayLightHead(uint32_t head, const ArcXeDisplayRequest &req, const char *who);
    void displayPaintAt(volatile uint32_t *base, uint32_t w, uint32_t h, uint32_t row, bool black);
    // display-modes=1 at boot: the framebuffer driver is told only once WindowServer composites (five seconds after
    // the display pipe's first frame), or after a minute when no frame comes. A WindowServer that starts while the
    // list of modes changes under it aborts (CoreDisplay's build_mode_list_if_needed; seen on macOS 26.7.3).
    thread_call_t fJoinCall = nullptr;
    bool fJoinPending = false, fJoinFrameSeen = false;          // under fPipeLock
    static void joinEntry(thread_call_param_t p0, thread_call_param_t p1);
    void joinLater(uint32_t seconds);
    IOReturn displaySetModeForFb(ArcXeDisplaySetMode *io);
    // Hot-plug (0.20.0; arcxe_hotplug.h, config display-hotplug=1). A thread call looks at the pins every
    // ARCXE_HOTPLUG_LOOK_MS once the framebuffer driver has a monitor's modes; what a look means is decided in
    // arcxe_hotplug.h and done by the four functions below. Everything of it is under fDisplayLock.
    thread_call_t fHotplugCall = nullptr;
    thread_call_t fDispIrqCall = nullptr;
    volatile uint32_t fDispIrqVblMask = 0, fDispIrqFlipMask = 0, fDispIrqHpd = 0;
    volatile SInt32 fDispIrqBusy = 0;
    static void displayIrqTrampoline(void *ctx, uint32_t vblankHeads, uint32_t flipHeads, int hpd);
    static void displayIrqEntry(thread_call_param_t p0, thread_call_param_t p1);
    IOReturn displayPowerForFb(ArcXeDisplayPower *io);
    bool fHotplugCfg = false;                       // config: display-hotplug=1
    bool fHotplugOn = false;                        // the pins are looked at
    arcxe_hotplug fHotplug {};
    ArcXeHotplugPins fHotplugPins {};               // the last look
    uint32_t fHotplugLongLooks = 0, fHotplugShortLooks = 0;     // looks that found a pulse latched
    uint32_t fHotplugUnplugs = 0, fHotplugPlugs = 0, fHotplugReads = 0, fHotplugLinkChecks = 0, fHotplugRelights = 0;
    uint32_t fHotplugFailures = 0;
    uint32_t fHotplugSaid = 0;                      // ports whose monitor could not be lit, and the log has it
    uint32_t fHotplugGoneRefused = 0;               // heads whose framebuffer did not take "unplugged", and the log has it
    volatile SInt32 fHotplugBusy = 0;               // looks that are running (the thread call's): stop() waits for them
    char fHotplugLast[200] {};
    static void hotplugEntry(thread_call_param_t p0, thread_call_param_t p1);
    bool hotplugCapable();
    void hotplugStart(const char *who);
    void hotplugLook(bool byHand);
    void hotplugHeads(arcxe_hotplug_head *heads);
    void hotplugGhosts();
    int  hotplugByHand(int what, uint32_t head);
    bool hotplugGone(uint32_t head, const char *why);
    void hotplugCome(uint32_t head, uint32_t port);
    void hotplugRead(uint32_t head);
    void hotplugLink(uint32_t head);
    void hotplugRelight(uint32_t head, const char *why);
    void hotplugReport();
    void fillFbDisplay(uint32_t head, const ArcXeDisplayState &st, ArcXeFBDisplay *d);
    bool screenRemap(uint32_t head, uint64_t capacity);
    void screenGeometry(uint32_t head, uint32_t width, uint32_t height, uint32_t rowBytes);
    void placeClear(uint32_t head, uint64_t bytes, bool testPicture = false, uint32_t w = 0, uint32_t h = 0, uint32_t row = 0);
    // The mirror (display-mirror=1): the boot console's screen, which is another display adapter's memory, copied
    // to the framebuffer this driver lit. Everything of it is under fDisplayLock.
    thread_call_t fMirrorCall = nullptr;
    IOMemoryMap *fMirrorSrcMap = nullptr;           // the console's memory
    bool fMirrorOn = false, fDisplayCfgMirror = false;
    uint32_t fMirrorWidth = 0, fMirrorHeight = 0, fMirrorSrcRow = 0, fMirrorDstRow = 0;
    uint64_t fMirrorSeenPasses = 0, fMirrorSeenPaints = 0;
    int64_t fMirrorCurY0 = 0, fMirrorCurY1 = 0;     // the rows the pointer was on when last looked at
    uint32_t fMirrorSinceFull = 0;
    uint64_t fMirrorFull = 0, fMirrorPartial = 0, fMirrorNs = 0, fMirrorLastNs = 0, fMirrorMaxNs = 0;
    uint32_t fMirrorRowsCompared = 0, fMirrorRowsEqual = 0;     // the last check's sample of rows, both screens
    void mirrorCompare();
    static void mirrorEntry(thread_call_param_t p0, thread_call_param_t p1);
    void mirrorTick();
    bool mirrorConsole(uint32_t *width, uint32_t *height, uint32_t *rowBytes, IOMemoryMap **map, char *why, size_t whyLen);
    void mirrorStart(const ArcXeDisplayState &st, IOMemoryMap *src, uint32_t rowBytes);
    void mirrorStop();
public:
    int displayRequest(const char *text);
    void displayStatus(char *out, size_t cap);
private:

    void stayOff(const char *why);
    void coreEnter();
    bool coreEnterIfAwake();
    void coreLeave();
    bool coreIdleSleep(uint32_t usec);

    // Sleep and wake (0.24.0; core/xe_pm.c). Two power states, off and on, under the PCI device: the system's sleep
    // takes the card's power, and setPowerState(0) comes before it goes, setPowerState(1) after it is back with its
    // configuration space restored. fAsleep: from the beginning of the sleep's change to the end of the wake's. The
    // framebuffer driver's calls are refused at once meanwhile (it may call with IOGraphics' gate held, and nothing
    // that holds that gate may wait for a wake: the sleep would never finish), and the driver's own work (the pipe's
    // copies, hot-plug looks, the mirror, mode setting by hand) waits. A client's call waits at coreEnter. Nothing is
    // written to the trace file from inside a change (the disk may be asleep): its lines are held and written by
    // fWakeCall after the wake.
    volatile bool fAsleep = false;
    bool fPMRegistered = false;
    uint32_t fSleeps = 0, fWakes = 0;
    int fSleepError = 0, fWakeError = 0;
    uint32_t fSleepMs = 0, fWakeMs = 0;             // how long the last two changes took
    uint64_t fWokeUs = 0;                           // when the last wake ended (hot-plug looks wait a while after it)
    thread_call_t fWakeCall = nullptr;              // after a wake: the trace's held lines, the report
    static void wakeEntry(thread_call_param_t p0, thread_call_param_t p1);
    void pmSleep();
    void pmWake();
    void pmReport();
public:
    IOReturn setPowerState(unsigned long ordinal, IOService *device) override;
private:

public:
    // What the boot session's WindowServer did with the device (diagnostics only, for the trace line written when it
    // has gone): its connections, its calls, the failed ones, the last call and the last failure. Racy by design.
    volatile SInt32 fSessOpens = 0, fSessCalls = 0, fSessFails = 0, fSessLastErr = 0;
    volatile UInt32 fSessLastNr = 0, fSessLastFailNr = 0;
    void sessionCall(uint32_t nr, int err)
    {
        OSIncrementAtomic(&fSessCalls);
        fSessLastNr = nr;
        if (err) {
            OSIncrementAtomic(&fSessFails);
            fSessLastFailNr = nr;
            fSessLastErr = err;
        }
    }
    void sessionCountsReset()
    {
        fSessOpens = fSessCalls = fSessFails = fSessLastErr = 0;
        fSessLastNr = fSessLastFailNr = 0;
    }
    bool requestRun();
    int metalRequest(uint32_t seconds);
    IOReturn windowServerOnce(IOExternalMethodArguments *args, task_t task, int pid, bool *holder);
    void grantHolderClosed(task_t task, int pid, bool died);
    uint32_t metalSecondsLeft();
    int agdcRequest(uint32_t seconds);
    uint32_t agdcSecondsLeft();
    uint32_t freqNow();
    void mediaStatus(char *words, size_t size);
    int freqFloor(uint32_t mhz);
    void reportsRefresh() { if (!fOS.stopping) { pipeReport(); clientsReport(); } }
    void clientsReport();
    // the boot session (arcxe_boot.h), asked in the opener's own context: binds the first WindowServer
    arcxe_boot_answer bootAdmit(arcxe_boot_part part, task_t task, bool commit);
    bool bootOwns(task_t task, int pid);
    bool bootDeviceAdmits(task_t task);
    // for ArcXeAccelerator and ArcXePipeClient
    IOReturn pipeMayOpen(UInt32 type, bool root, task_t task);
    int pipeScreenForTask(task_t task, int pid, uint32_t index, arcxe_pipe_image *out, bool write);  // called with the pipe lock held
    bool pipeClientOpen(ArcXePipeClient *client);
    void pipeClientClose(ArcXePipeClient *client);
    void pipeLock() { IOLockLock(fPipeLock); }
    void pipeUnlock() { IOLockUnlock(fPipeLock); }
    void pipeKick(uint32_t after_us = 0);
    static const arcxe_pipe_ops sPipeOps;
    // for ArcXeUserClient: the door (arcxe_pipe.h)
    IOReturn door(uint32_t selector, IOExternalMethodArguments *args, task_t task, bool admin, bool *marked);
    void pipeMarksDrop(task_t task);
    // for ArcXeUserClient
    IOReturn clientOpen(task_t task, bool admin, bool bootAdmitted, void **client);
    void clientClose(void *client);
    int clientCall(void *client, uint32_t nr, void *arg, uint32_t size);

private:

    static void bringUpEntry(void *arg, wait_result_t);
    void bringUp();
    void publishReport();
    void publishLog();

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override;
};

OSDefineMetaClassAndStructors(ArcXe, IOService)

// Only the boot session's object opens, and only to its WindowServer (arcxe_boot.h): IOPresentment opens it while
// CoreDisplay builds its map at WindowServer's start, which binds the session to that process if nothing has yet.
// Apple's base class then makes the client and checks the entitlement (com.apple.private.gpuwrangler or
// ...applegraphicsdevicecontrol: WindowServer has one). Every other process, and every process once the session is
// over, is refused as if no AGDC object would open: no map, no display pipe, the ordinary software path.
IOReturn ArcXeGraphicsDeviceControl::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                                   OSDictionary *properties, IOUserClient **handler)
{
    if (handler) *handler = nullptr;
    if (getProperty("ArcXeBootPipe") != kOSBooleanTrue || !fOwner || isInactive()) return kIOReturnNotPermitted;
    const arcxe_boot_answer would = fOwner->bootAdmit(ARCXE_BOOT_AGDC_CLIENT, owningTask, false);
    if (would != ARCXE_BOOT_ADMIT) {
        IOLog("ArcXe: AGDC client of type %u refused to pid %d: %s\n", type, proc_selfpid(), arcxe_boot_words(would));
        return kIOReturnNotPermitted;
    }
    const IOReturn r = AppleGraphicsDeviceControl::newUserClient(owningTask, securityID, type, properties, handler);
    const bool made = r == kIOReturnSuccess && handler && *handler;
    if (made) fOwner->bootAdmit(ARCXE_BOOT_AGDC_CLIENT, owningTask, true);
    IOLog("ArcXe: AGDC client of the boot session, type %u, pid %d: %#x%s\n", type, proc_selfpid(), r,
          made ? "" : ", no client");
    return r;
}

// debug.arcxe_run: writing 1 (root only) runs the bring-up again, now, on its own thread.
static ArcXe *gArcXe;

static int arcxe_sysctl_run SYSCTL_HANDLER_ARGS
{
    int value = 0;
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value != 1) return EINVAL;
    ArcXe *me = gArcXe;
    if (!me) return ENXIO;
    return me->requestRun() ? 0 : EBUSY;
}

SYSCTL_PROC(_debug, OID_AUTO, arcxe_run, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, &arcxe_sysctl_run, "I",
            "write 1 to run the ArcXe bring-up now");

// debug.arcxe_metal: reading gives the seconds for which Metal still finds the accelerator service (0: it is not
// there). Writing a number (root only) publishes it for that many seconds, if the last bring-up allows it; writing
// 0 takes it away.
static int arcxe_sysctl_metal SYSCTL_HANDLER_ARGS
{
    ArcXe *me = gArcXe;
    int value = me ? (int)me->metalSecondsLeft() : 0;
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value < 0) return EINVAL;
    me = gArcXe;
    if (!me) return ENXIO;
    return me->metalRequest((uint32_t)value);
}

SYSCTL_PROC(_debug, OID_AUTO, arcxe_metal, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, &arcxe_sysctl_metal,
            "I", "seconds for which Metal finds the ArcXe accelerator service; write 0 to take it away");

// debug.arcxe_agdc: the same for the display pipe's AGDC object (arcxe_pipe.h). Reading gives the seconds it still
// has (0: it is not there). Root writes a number of seconds to make it for that long, or 0 to take it away.
// A read also writes the pipe's and the boot session's reports anew (`ioreg -r -c ArcXe`: ArcXePipe,
// ArcXeBootSession): otherwise they are written only when something of the pipe comes or goes, and for the whole of
// a session's life they showed the counts of its first second (0.15.1).
static int arcxe_sysctl_agdc SYSCTL_HANDLER_ARGS
{
    ArcXe *me = gArcXe;
    int value = me ? (int)me->agdcSecondsLeft() : 0;
    if (me && !req->newptr) me->reportsRefresh();
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value < 0) return EINVAL;
    me = gArcXe;
    if (!me) return ENXIO;
    return me->agdcRequest((uint32_t)value);
}

SYSCTL_PROC(_debug, OID_AUTO, arcxe_agdc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, &arcxe_sysctl_agdc,
            "I", "seconds for which the ArcXe display pipe's AGDC object exists; write 0 to take it away");

// debug.arcxe_display: mode setting by hand (the words are at the top of this file). Reading says what is lit.
static int arcxe_sysctl_display SYSCTL_HANDLER_ARGS
{
    char words[704] = "";                   // (what is lit on four heads; what is written is read from the first 160)
    ArcXe *me = gArcXe;
    if (me) me->displayStatus(words, sizeof(words));
    const int err = sysctl_handle_string(oidp, words, sizeof(words), req);
    if (err || !req->newptr) return err;
    me = gArcXe;
    if (!me) return ENXIO;
    return me->displayRequest(words);
}

SYSCTL_PROC(_debug, OID_AUTO, arcxe_display, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            &arcxe_sysctl_display, "A", "ArcXe mode setting: on, off, detect, check, or <width>x<height>[@<hz>] with options");

// debug.arcxe_freq (0.26.0): the frequency the card's GT runs at now, in MHz (0: it sleeps, or the driver is not
// serving). Root writes a frequency in MHz: the lowest the GuC's frequency control may choose from then on (the
// card's own steps; one it has not is refused), or 0 for what it was before. It is not kept over a restart.
static int arcxe_sysctl_freq SYSCTL_HANDLER_ARGS
{
    ArcXe *me = gArcXe;
    int value = me ? (int)me->freqNow() : 0;
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value < 0) return EINVAL;
    me = gArcXe;
    if (!me) return ENXIO;
    return me->freqFloor((uint32_t)value);
}

SYSCTL_PROC(_debug, OID_AUTO, arcxe_freq, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, &arcxe_sysctl_freq,
            "I", "the frequency of the card's GT in MHz; write the lowest the driver may choose, 0 for the card's own");

// debug.arcxe_media (0.27.0): the video engines as they are now, in one line: whether processes are offered them,
// and for each that is set up its user interrupts (a job's end) and the clients' contexts on it, name:n/n.
static int arcxe_sysctl_media SYSCTL_HANDLER_ARGS
{
    char words[192] = "the driver is not there";
    ArcXe *me = gArcXe;

    if (me) me->mediaStatus(words, sizeof(words));
    return sysctl_handle_string(oidp, words, sizeof(words), req);
}

SYSCTL_PROC(_debug, OID_AUTO, arcxe_media, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            &arcxe_sysctl_media, "A", "ArcXe's video engines: offered or not, and each one's interrupts/contexts");

// One thread at a time is in the core. It may sleep in there (xe_os_irq_wait lets go of the lock, so that the
// interrupt's thread can run the core's handler); the flag keeps every other caller out meanwhile.
void ArcXe::coreEnter()
{
    IOLockLock(fOS.coreLock);
    // (and not from a sleep's suspend to the end of the wake's resume: the card may have no power)
    if (fOS.coreBusy || fOS.suspended) {
        fOS.coreWaiters++;
        while (fOS.coreBusy || fOS.suspended) IOLockSleep(fOS.coreLock, &fOS.busyEvent, THREAD_UNINT);
        fOS.coreWaiters--;
    }
    fOS.coreBusy = true;
}

bool ArcXe::coreEnterIfAwake()
{
    IOLockLock(fOS.coreLock);
    while (fOS.coreBusy && !fOS.suspended && !fOS.stopping) {
        fOS.coreWaiters++;
        IOLockSleep(fOS.coreLock, &fOS.busyEvent, THREAD_UNINT);
        fOS.coreWaiters--;
    }
    if (fOS.suspended || fOS.stopping || fAsleep) {
        IOLockUnlock(fOS.coreLock);
        return false;
    }
    fOS.coreBusy = true;
    return true;
}

void ArcXe::coreLeave()
{
    fOS.coreBusy = false;
    if (fOS.coreWaiters) IOLockWakeup(fOS.coreLock, &fOS.busyEvent, true);
    IOLockUnlock(fOS.coreLock);
}

// A thread that is in the core, but between two calls of a client: it sleeps until an interrupt has been handled
// that woke the waiters (true) or until the time is up, and other callers may be in the core meanwhile. It is in
// the core again when this returns.
bool ArcXe::coreIdleSleep(uint32_t usec)
{
    AbsoluteTime deadline;
    clock_interval_to_deadline(usec ? usec : 1, kMicrosecondScale, &deadline);
    fOS.coreBusy = false;
    if (fOS.coreWaiters) IOLockWakeup(fOS.coreLock, &fOS.busyEvent, true);
    fOS.irqWaiters++;
    const int how = IOLockSleepDeadline(fOS.coreLock, &fOS.irqEvent, deadline, THREAD_UNINT);
    fOS.irqWaiters--;
    if (fOS.coreBusy || fOS.suspended) {
        fOS.coreWaiters++;
        while (fOS.coreBusy || fOS.suspended) IOLockSleep(fOS.coreLock, &fOS.busyEvent, THREAD_UNINT);
        fOS.coreWaiters--;
    }
    fOS.coreBusy = true;
    return how == THREAD_AWAKENED;
}

// --- sleep and wake (0.24.0) -----------------------------------------------------------------------------------------

namespace {
IOPMPowerState sPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};
}

// Synchronous: the card's state is kept (or put back) before this returns. Never longer than the clients' jobs take
// to finish (two seconds at most) and the copies (about 1.6 GB/s each way).
IOReturn ArcXe::setPowerState(unsigned long ordinal, IOService *)
{
    if (fOS.stopping || !fOS.coreLock) return kIOPMAckImplied;
    if (ordinal == 0) pmSleep();
    else pmWake();
    return kIOPMAckImplied;
}

// The system goes to sleep: the card loses its power when this returns. Whoever is in the core finishes first;
// from then on the core is this thread's, and nobody else gets in until the wake has put the card back.
void ArcXe::pmSleep()
{
    if (fAsleep) return;
    if (fThread == 1) {
        // Wait briefly for an in-flight bring-up thread to finish before suspending the core.
        for (int tries = 0; tries < 100 && fThread == 1; tries++) IOSleep(50);
    }
    const uint64_t t0 = xe_os_time_us();
    fOS.pmHold = true;                  // (before anything can log: the trace's lines wait for the wake)
    fAsleep = true;
    IOLockLock(fOS.coreLock);
    if (fOS.coreBusy || fOS.suspended) {
        fOS.coreWaiters++;
        while (fOS.coreBusy || fOS.suspended) IOLockSleep(fOS.coreLock, &fOS.busyEvent, THREAD_UNINT);
        fOS.coreWaiters--;
    }
    fOS.coreBusy = true;
    const bool used = fCoreUsed && fCore;
    const int err = used ? arcxe_core_suspend(fCore) : 0;      // (lets go of the lock while clients' jobs finish)
    fOS.suspended = true;
    fOS.cardOff = true;
    fOS.coreBusy = false;
    IOLockUnlock(fOS.coreLock);
    fSleeps++;
    fSleepError = err;
    fSleepMs = (uint32_t)((xe_os_time_us() - t0) / 1000);
    ArcXePmState st = {};
    if (used) arcxe_core_pm_state(fCore, &st);
    IOLog("ArcXe: sleep %u: %s in %u ms (%llu MiB of video memory kept, %u client context(s) taken away; error %d)\n",
          fSleeps, !used ? "nothing to keep" : st.how == 1 ? "the card's state kept" : "the card's state NOT kept",
          fSleepMs, (unsigned long long)(st.keptBytes >> 20), st.quiesceBans, err);
    arcxe_trace_write(&fOS, "== power: sleep %u: %s in %u ms (%llu MiB kept in %u piece(s), %u GTT entries, %u client "
                      "context(s) taken away; error %d)", fSleeps, !used ? "nothing to keep" : st.how == 1 ?
                      "the card's state kept" : "the card's state NOT kept: the wake will find the device wedged",
                      fSleepMs, (unsigned long long)(st.keptBytes >> 20), st.keptPieces, st.ggttEntries,
                      st.quiesceBans, err);
}

// The system is back, and so is the card's configuration space: the card is put back as it was, and the core is
// let go of. What needs the disk or other locks is done a little later, on fWakeCall.
void ArcXe::pmWake()
{
    if (!fAsleep) return;               // (the call at the registration, and any while awake)
    const uint64_t t0 = xe_os_time_us();
    IOLockLock(fOS.coreLock);
    if (fOS.coreBusy) {
        fOS.coreWaiters++;
        while (fOS.coreBusy) IOLockSleep(fOS.coreLock, &fOS.busyEvent, THREAD_UNINT);
        fOS.coreWaiters--;
    }
    fOS.coreBusy = true;
    fOS.cardOff = false;
    const bool used = fCoreUsed && fCore;
    const int err = used ? arcxe_core_resume(fCore) : 0;
    fOS.suspended = false;
    fOS.coreBusy = false;
    IOLockWakeup(fOS.coreLock, &fOS.busyEvent, false);     // (everyone who waited at coreEnter)
    IOLockUnlock(fOS.coreLock);
    fWakes++;
    fWakeError = err;
    fWakeMs = (uint32_t)((xe_os_time_us() - t0) / 1000);
    fWokeUs = xe_os_time_us();
    fAsleep = false;
    ArcXePmState st = {};
    if (used) arcxe_core_pm_state(fCore, &st);
    if (fDisplayLock) {
        IOLockLock(fDisplayLock);
        for (uint32_t h = 0; h < ARCXE_DISPLAY_HEADS; h++) {
            if (st.headsLit & (1u << h))
                fHead[h].asleep = false;
        }
        IOLockUnlock(fDisplayLock);
    }
    IOLog("ArcXe: wake %u: %s in %u ms (heads lit %#x; error %d%s%s)\n", fWakes, !used ? "nothing to put back" :
          err ? "the card did NOT come back: the device is wedged" : "the card is back", fWakeMs, st.headsLit, err,
          st.failedAt[0] ? "; failed at: " : "", st.failedAt);
    arcxe_trace_write(&fOS, "== power: wake %u: %s in %u ms (%llu MiB put back, %llu KiB of it by the CPU; heads lit %#x; "
                      "copies %u ms, display %u ms; interrupts %u and timer calls %u while the card was off; error %d%s%s)",
                      fWakes, !used ? "nothing to put back" : err ? "the card did NOT come back: the device is wedged" :
                      "the card is back", fWakeMs, (unsigned long long)(st.keptBytes >> 20),
                      (unsigned long long)(st.cpuBytes >> 10), st.headsLit, st.restoreUs / 1000, st.displayUs / 1000,
                      fOS.irqWhileOff, fOS.timerWhileOff, err, st.failedAt[0] ? "; failed at: " : "", st.failedAt);
    pipeKick(0);                        // (the pipe's work stopped while asleep)
    if (fWakeCall) {
        AbsoluteTime deadline;
        clock_interval_to_deadline(3, kSecondScale, &deadline);
        thread_call_enter_delayed(fWakeCall, deadline);
    }
}

// A few seconds after a wake, on a thread of its own: the lines held since the sleep go to the trace file, and the
// report is brought up to date.
void ArcXe::wakeEntry(thread_call_param_t p0, thread_call_param_t)
{
    ArcXe *me = (ArcXe *)p0;
    if (me->fOS.stopping) return;
    if (me->fAsleep) return;            // (asleep again already: the next wake calls this again)
    arcxe_trace_release(&me->fOS);
    me->pmReport();
}

void ArcXe::mediaStatus(char *words, size_t size)
{
    arcxe_media_status st;
    bool have = false;

    coreEnter();
    if (fCoreUsed && fCore) { arcxe_core_media_status(fCore, &st); have = true; }
    coreLeave();
    if (!have) { snprintf(words, size, "no bring-up has run"); return; }
    if (!st.wanted) snprintf(words, size, "not asked for (media=1 in the config)");
    else if (st.failedName && st.failedName[0])
        snprintf(words, size, "not offered: stage %s failed (error %d)", st.failedName, -st.error);
    else if (!st.serving) snprintf(words, size, "not offered: the device does not serve");
    else snprintf(words, size, "%s", !st.offered ? "not offered" : st.huc ? "offered, HuC" : "offered, no HuC");
    size_t used = strlen(words);
    for (uint32_t i = 0; i < st.engines && used + 1 < size; i++) {
        snprintf(words + used, size - used, " %s:%u/%u", st.name[i], st.userInterrupts[i], st.contexts[i]);
        used += strlen(words + used);
    }
}

uint32_t ArcXe::freqNow()
{
    uint32_t actual = 0, lo = 0, hi = 0;
    coreEnter();
    if (fCoreUsed && fCore) arcxe_core_freq(fCore, &actual, &lo, &hi);
    coreLeave();
    if (OSNumber *n = OSNumber::withNumber(lo, 32)) { setProperty("ArcXeFrequencyFloorMHz", n); n->release(); }
    if (OSNumber *n = OSNumber::withNumber(hi, 32)) { setProperty("ArcXeFrequencyCeilingMHz", n); n->release(); }
    return actual;
}

int ArcXe::freqFloor(uint32_t mhz)
{
    int ret = -ENXIO;
    coreEnter();
    if (fCoreUsed && fCore) ret = arcxe_core_freq_floor(fCore, mhz);
    coreLeave();
    return ret < 0 ? -ret : ret;
}

void ArcXe::pmReport()
{
    ArcXePmState st = {};
    coreEnter();
    if (fCoreUsed && fCore) arcxe_core_pm_state(fCore, &st);
    coreLeave();
    OSDictionary *d = OSDictionary::withCapacity(16);
    if (!d) return;
    auto num = [d](const char *key, unsigned long long v, unsigned bits) {
        if (OSNumber *n = OSNumber::withNumber(v, bits)) { d->setObject(key, n); n->release(); }
    };
    num("Sleeps", fSleeps, 32);
    num("Wakes", fWakes, 32);
    num("SleepError", (uint32_t)fSleepError, 32);
    num("WakeError", (uint32_t)fWakeError, 32);
    num("SleepMs", fSleepMs, 32);
    num("WakeMs", fWakeMs, 32);
    num("Kept", st.how, 32);
    num("KeptBytes", st.keptBytes, 64);
    num("KeptPieces", st.keptPieces, 32);
    num("CpuBytes", st.cpuBytes, 64);
    num("GttEntries", st.ggttEntries, 32);
    num("ContextsTakenAway", st.quiesceBans, 32);
    num("SaveMs", st.saveUs / 1000, 32);
    num("RestoreMs", st.restoreUs / 1000, 32);
    num("DisplayMs", st.displayUs / 1000, 32);
    num("HeadsLit", st.headsLit, 32);
    num("Failures", st.failures, 32);
    num("Wedged", st.wedged, 32);
    num("InterruptsWhileOff", fOS.irqWhileOff, 32);
    num("TimerCallsWhileOff", fOS.timerWhileOff, 32);
    if (st.failedAt[0]) {
        if (OSString *str = OSString::withCString(st.failedAt)) { d->setObject("FailedAt", str); str->release(); }
    }
    setProperty("ArcXePower", d);
    d->release();
}

bool ArcXe::requestRun()
{
    if (fAsleep) return false;
    const UInt32 state = fThread;
    if (state == 1 || !OSCompareAndSwap(state, 1, &fThread)) return false;     // a run is in progress
    fManual = true;
    retain();
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(&ArcXe::bringUpEntry, this, &th) != KERN_SUCCESS) {
        fManual = false;
        fThread = state;
        release();
        return false;
    }
    thread_deallocate(th);
    return true;
}

IOService *ArcXe::probe(IOService *provider, SInt32 *score)
{
    if (version_major != 24 && version_major != 25) return nullptr;     // macOS 15 (Darwin 24) and 26 (Darwin 25)
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) return nullptr;
    char flag[8];
    if (PE_parse_boot_argn("-arcxeoff", flag, sizeof(flag))) { IOLog("ArcXe: off by boot-arg\n"); return nullptr; }
    // The IDs come from the properties IOPCIFamily recorded when it enumerated the bus, not from the card: probe()
    // runs in the instant the display stack starts on this device, and nothing may touch the card then (see above).
    uint32_t ven = 0, dev = 0;
    if (OSData *d = OSDynamicCast(OSData, pci->getProperty("vendor-id"))) {
        if (d->getLength() >= 4) ven = *(const uint32_t *)d->getBytesNoCopy();
    }
    if (OSData *d = OSDynamicCast(OSData, pci->getProperty("device-id"))) {
        if (d->getLength() >= 4) dev = *(const uint32_t *)d->getBytesNoCopy();
    }
    const char *name = nullptr;
    if (ven != 0x8086 || arcxe_core_identify((uint16_t)dev, &name)) return nullptr;
    return IOService::probe(provider, score);
}

bool ArcXe::start(IOService *provider)
{
    fPCI = OSDynamicCast(IOPCIDevice, provider);
    if (!fPCI || !IOService::start(provider)) return false;

    uint32_t level = 1;
    PE_parse_boot_argn("arcxe", &level, sizeof(level));
    if (level > arcxe_core_max_level()) level = arcxe_core_max_level();
    fLevel = fBootLevel = level;

    char flag[8];
    fNoGuard = PE_parse_boot_argn("-arcxenoguard", flag, sizeof(flag));

    fCoreMem = IOBufferMemoryDescriptor::withCapacity(arcxe_core_size(), kIODirectionInOut);
    fLogMem = IOBufferMemoryDescriptor::withCapacity(ARCXE_LOG_BYTES, kIODirectionInOut);
    fOS.logLock = IOLockAlloc();
    fOS.coreLock = IOLockAlloc();
    fOS.service = this;
    fMetalLock = IOLockAlloc();
    fMetalCall = thread_call_allocate(&ArcXe::metalTimerEntry, (thread_call_param_t)this);
    fPipeLock = IOLockAlloc();
    fAgdcCall = thread_call_allocate(&ArcXe::agdcTimerEntry, (thread_call_param_t)this);
    fPipeCall = thread_call_allocate(&ArcXe::pipeWorkEntry, (thread_call_param_t)this);
    fBootLock = IOLockAlloc();
    fDisplayLock = IOLockAlloc();
    fMirrorCall = thread_call_allocate(&ArcXe::mirrorEntry, (thread_call_param_t)this);
    fJoinCall = thread_call_allocate(&ArcXe::joinEntry, (thread_call_param_t)this);
    fHotplugCall = thread_call_allocate(&ArcXe::hotplugEntry, (thread_call_param_t)this);
    fDispIrqCall = thread_call_allocate(&ArcXe::displayIrqEntry, (thread_call_param_t)this);
    if (!fCoreMem || !fLogMem || !fOS.logLock || !fOS.coreLock || !fMetalLock || !fPipeLock || !fBootLock ||
        !fDisplayLock) {
        stop(provider);
        return false;
    }
    fCore = fCoreMem->getBytesNoCopy();
    bzero(fCore, arcxe_core_size());
    fOS.log = (char *)fLogMem->getBytesNoCopy();
    fOS.logSize = ARCXE_LOG_BYTES;
    fOS.pci = fPCI;

    for (unsigned i = 0; i < 6; i++) {
        if (IODeviceMemory *m = fPCI->getDeviceMemoryWithRegister((UInt8)(kIOPCIConfigBaseAddress0 + 4 * i))) {
            fOS.barStart[i] = m->getPhysicalAddress();
            fOS.barLen[i] = m->getLength();
        }
    }

    setProperty("ArcXeVersion", ARCXE_VERSION);
    setProperty("ArcXeState", "starting");
    setProperty("ArcXeServing", kOSBooleanFalse);
    setProperty("ArcXeBringUpEnded", kOSBooleanFalse);

    // The parent and its sysctls are registered before the thread can publish a child at boot.
    gArcXe = this;
    sysctl_register_oid(&sysctl__debug_arcxe_run);
    fSysctl = true;
    sysctl_register_oid(&sysctl__debug_arcxe_metal);
    fMetalSysctl = true;
    sysctl_register_oid(&sysctl__debug_arcxe_agdc);
    fAgdcSysctl = true;
    sysctl_register_oid(&sysctl__debug_arcxe_display);
    fDisplaySysctl = true;
    sysctl_register_oid(&sysctl__debug_arcxe_freq);
    fFreqSysctl = true;
    sysctl_register_oid(&sysctl__debug_arcxe_media);
    fMediaSysctl = true;

    // Power (0.24.0): off and on, in the power plane under the PCI device. The first setPowerState(1) comes at the
    // registration and finds nothing asleep; the driver asks to stay on, and only a system sleep takes it to off.
    fWakeCall = thread_call_allocate(&ArcXe::wakeEntry, (thread_call_param_t)this);
    if (fWakeCall) {
        PMinit();
        fPCI->joinPMtree(this);
        const IOReturn pm = registerPowerDriver(this, sPowerStates, 2);
        fPMRegistered = true;
        if (pm == kIOReturnSuccess) changePowerStateTo(1);
        else IOLog("ArcXe: the power driver was not registered (%#x): a system sleep takes the card's power unseen\n", pm);
        setProperty("ArcXePowerDriver", pm == kIOReturnSuccess ? kOSBooleanTrue : kOSBooleanFalse);
    }
    registerService();

    // start() itself touches neither the card nor anything persistent: all of that is the thread's, after the trace
    // file has taken its first line.
    retain();
    fThread = 1;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(&ArcXe::bringUpEntry, this, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        fThread = 0;
        release();
        IOLog("ArcXe: could not start the bring-up thread\n");
        setProperty("ArcXeState", "off: no thread");
    }
    return true;
}

void ArcXe::bringUpEntry(void *arg, wait_result_t)
{
    ArcXe *me = (ArcXe *)arg;
    me->bringUp();
    me->release();
    thread_terminate(current_thread());
}

void ArcXe::stayOff(const char *why)
{
    IOLog("ArcXe: not running: %s\n", why);
    setProperty("ArcXeState", why);
    setProperty("ArcXeBringUpEnded", kOSBooleanTrue);
    fManual = false;
    OSCompareAndSwap(1, 3, &fThread);
}

void ArcXe::bringUp()
{
    const bool manual = fManual;

    // Not while a process has the device open, and that is looked at before anything else (0.15.2). Until 0.15.1
    // the refusal came after the boot session, the service Metal looks for and the display pipe had been withdrawn
    // and the config read (who may open the device among it): a `sysctl debug.arcxe_run=1` beside a WindowServer
    // that composites on the card (it holds the device open for its whole life) would have taken its pipe and its
    // accelerator and then been refused. A bring-up that is refused changes nothing. (The same question is asked
    // again further down, where the answer also closes the device to new clients for the length of the run.)
    {
        coreEnter();
        const uint32_t openNow = fCoreUsed ? arcxe_core_client_count(fCore) : 0;
        coreLeave();
        if (openNow) {
            arcxe_trace_write(&fOS, ARCXE_TRACE_OFF " (%u client(s) have the device open: no bring-up while they do; "
                              "nothing was withdrawn)", openNow);
            IOLog("ArcXe: no bring-up while %u client(s) have the device open; nothing was withdrawn\n", openNow);
            setProperty("ArcXeBringUpRefused", (unsigned long long)++fBringUpsRefused, 32);
            fManual = false;
            OSCompareAndSwap(1, 2, &fThread);
            return;
        }
    }

    // Nor while the desktop is on a picture this driver lit in the firmware's framebuffer (0.18.0): a bring-up
    // begins by giving the core back, the display goes dark with it, and the next one would find no firmware's
    // picture to say where the framebuffer driver's memory is.
    if (manual && fDisplayLock) {
        IOLockLock(fDisplayLock);
        const bool inPlace = fHead[0].inPlace || anyJoined();
        IOLockUnlock(fDisplayLock);
        if (inPlace) {
            arcxe_trace_write(&fOS, ARCXE_TRACE_OFF " (the desktop's picture is lit by this driver: no bring-up; "
                              "nothing was withdrawn)");
            IOLog("ArcXe: no bring-up while the desktop's picture is lit by this driver; nothing was withdrawn\n");
            setProperty("ArcXeBringUpRefused", (unsigned long long)++fBringUpsRefused, 32);
            fManual = false;
            OSCompareAndSwap(1, 2, &fThread);
            return;
        }
    }

    // Whatever comes of this run, a boot session ends, and the service Metal looks for goes, and with it the
    // permission to publish it. The AGDC object goes before the service (a display must never be left with a
    // map and no device), and with the service go the pipe's clients, which hang on it.
    bootWithdraw("a bring-up begins");
    setProperty("ArcXeServing", kOSBooleanFalse);
    setProperty("ArcXeBringUpEnded", kOSBooleanFalse);

    // 1. The trace must take a line before anything else happens. /Library is on the Data volume, which can still be
    //    mounting when the kext starts, so "not there" is retried for a while.
    int err = ENOENT;
    for (int tries = 0; tries < 40 && !fOS.stopping; tries++) {
        // (not even the card's ID is read here: at boot this line is written while the display stack starts)
        err = arcxe_trace_write(&fOS, "%s: ArcXe " ARCXE_VERSION, manual ? "run" : "boot");
        if (err != ENOENT) break;
        IOSleep(250);
    }
    if (err) {
        IOLog("ArcXe: cannot write " ARCXE_TRACE_PATH " (error %d)\n", err);
        stayOff("off: the trace file cannot be written (is /Library/ArcXe there?)");
        return;
    }
    fOS.traceOn = true;

    // 2. The boot guard, from what earlier runs left in the trace, and the settings from the config file.
    unsigned unfinished = 0;
    int autoRun = 1, busMaster = 0, watchMs = 0, watchStepMs = 50, watchMmio = 0, bootSettleMs = 20000, metal = 0, pipe = 0;
    int metalAtBoot = -1, windowServerAtBoot = -1, pipeAtBoot = -1, rehearsal = 0, heartbeatS = 0, bootAer = 0;
    int desktop = 0, displayCfg = 0, displayMirror = 0, displayTakeover = 0, displayModes = 0, displayHeads = 1;
    int displayHotplug = 0;
    int displayFlip = 0;
    int desktopFamily = 0;
    int displayForcePort = 0;                       // display-force-port=<1..5>: that port's pin taken as up
    int displayPlaceMb = 0;                         // display-place-mb=<32..64>: a further screen's video memory
    ArcXeDisplayRequest displayReq = {};
    displayReq.port = -1;
    bool bootMetal = false;
    ArcXeOptions opt = {};
    fLevel = fBootLevel;
    if (IOBufferMemoryDescriptor *scratch = IOBufferMemoryDescriptor::withCapacity(16384, kIODirectionInOut)) {
        char *text = (char *)scratch->getBytesNoCopy();
        size_t len = 0;
        if (!arcxe_read_small(ARCXE_TRACE_PATH, text, 16384, &len, true))
            unfinished = arcxe_guard_unfinished(text, len);
        if (!arcxe_read_small(ARCXE_CONFIG_PATH, text, 16384, &len, false)) {
            const int level = arcxe_config_int(text, len, "level=", -1);
            if (level >= 0) fLevel = (uint32_t)level > arcxe_core_max_level() ? arcxe_core_max_level() : (uint32_t)level;
            autoRun = arcxe_config_int(text, len, "auto=", 1);
            busMaster = arcxe_config_int(text, len, "busmaster=", 0);
            watchMs = arcxe_config_int(text, len, "watch-ms=", 0);
            watchStepMs = arcxe_config_int(text, len, "watch-step-ms=", 50);
            watchMmio = arcxe_config_int(text, len, "watch-mmio=", 0);
            bootSettleMs = arcxe_config_int(text, len, "boot-settle-ms=", 20000);
            opt.skipPcode = (uint32_t)arcxe_config_int(text, len, "skip-pcode=", 0);
            opt.settleMs = (uint32_t)arcxe_config_int(text, len, "settle-ms=", 0);
            opt.stopAfter = (uint32_t)arcxe_config_int(text, len, "stop-after=", 0);
            opt.fwTimeoutMs = (uint32_t)arcxe_config_int(text, len, "fw-timeout-ms=", 0);
            opt.noSlpc = (uint32_t)arcxe_config_int(text, len, "no-slpc=", 0);
            opt.skipCtProbe = (uint32_t)arcxe_config_int(text, len, "skip-ct-probe=", 0);
            opt.ggttBatch = (uint32_t)arcxe_config_int(text, len, "ggtt-batch=", 0);
            opt.batchTimeoutMs = (uint32_t)arcxe_config_int(text, len, "batch-timeout-ms=", 0);
            opt.gucLogLevel = (uint32_t)arcxe_config_int(text, len, "guc-log-level=", 0);
            opt.keepContext = (uint32_t)arcxe_config_int(text, len, "keep-context=", 0);
            opt.onlyRcs = (uint32_t)arcxe_config_int(text, len, "only-rcs=", 0);
            opt.skipRegSr = (uint32_t)arcxe_config_int(text, len, "skip-reg-sr=", 0);
            opt.simpleRing = (uint32_t)arcxe_config_int(text, len, "simple-ring=", 0);
            opt.noEngineCheck = (uint32_t)arcxe_config_int(text, len, "no-engine-check=", 0);
            opt.memNoScratch = (uint32_t)arcxe_config_int(text, len, "mem-no-scratch=", 0);
            opt.memBigMb = (uint32_t)arcxe_config_int(text, len, "mem-big-mb=", 0);
            opt.memNoInval = (uint32_t)arcxe_config_int(text, len, "mem-no-inval=", 0);
            opt.memKeep = (uint32_t)arcxe_config_int(text, len, "mem-keep=", 0);
            opt.memRoBatch = (uint32_t)arcxe_config_int(text, len, "mem-ro-batch=", 0);
            opt.migSizeKb = (uint32_t)arcxe_config_int(text, len, "mig-size-kb=", 0);
            opt.migNoCcs = (uint32_t)arcxe_config_int(text, len, "mig-no-ccs=", 0);
            opt.migNoIdentity = (uint32_t)arcxe_config_int(text, len, "mig-no-identity=", 0);
            opt.migNoClear = (uint32_t)arcxe_config_int(text, len, "mig-no-clear=", 0);
            opt.migNoLrcRegs = (uint32_t)arcxe_config_int(text, len, "mig-no-lrc-regs=", 0);
            opt.clientEmptyLrc = (uint32_t)arcxe_config_int(text, len, "client-empty-lrc=", 0);
            opt.clientNoFw = (uint32_t)arcxe_config_int(text, len, "client-no-fw=", 0);
            opt.clientJobTimeoutMs = (uint32_t)arcxe_config_int(text, len, "client-job-timeout-ms=", 0);
            opt.clientSysmemMb = (uint32_t)arcxe_config_int(text, len, "client-sysmem-mb=", 0);
            opt.irqOff = arcxe_config_int(text, len, "irq=", 1) == 0;
            opt.irqNoGuc = (uint32_t)arcxe_config_int(text, len, "irq-no-guc=", 0);
            opt.irqNoEngine = (uint32_t)arcxe_config_int(text, len, "irq-no-engine=", 0);
            opt.waNoGt = (uint32_t)arcxe_config_int(text, len, "wa-no-gt=", 0);
            opt.waNoWhitelist = (uint32_t)arcxe_config_int(text, len, "wa-no-whitelist=", 0);
            opt.waNoLrc = (uint32_t)arcxe_config_int(text, len, "wa-no-lrc=", 0);
            opt.noMocs = (uint32_t)arcxe_config_int(text, len, "no-mocs=", 0);
            opt.pcNoStart = (uint32_t)arcxe_config_int(text, len, "pc-no-start=", 0);
            opt.pcGucRc = (uint32_t)arcxe_config_int(text, len, "pc-gucrc=", 0);
            opt.noJobTimer = (uint32_t)arcxe_config_int(text, len, "no-job-timer=", 0);
            opt.gucRegsetLinux = (uint32_t)arcxe_config_int(text, len, "guc-regset-linux=", 0);
            opt.stateGoOn = (uint32_t)arcxe_config_int(text, len, "st-go-on=", 0);
            opt.pcWaitMs = (uint32_t)arcxe_config_int(text, len, "pc-wait-ms=", 0);
            opt.media = arcxe_config_int(text, len, "media=", 0) == 1;
            opt.mediaNoIrq = (uint32_t)arcxe_config_int(text, len, "media-no-irq=", 0);
            opt.mediaNoLrc = (uint32_t)arcxe_config_int(text, len, "media-no-lrc=", 0);
            opt.mediaNoHuc = (uint32_t)arcxe_config_int(text, len, "media-no-huc=", 0);
            {
                // low-latency=2 (default): every client's queue is given the low-latency hint so the GuC raises the
                // GT frequency at once under SLPC_OPTIMIZED_STRATEGY_COMPUTE instead of ramping slowly from RPn;
                // =1 (Linux default): only queues created with DRM_XE_EXEC_QUEUE_LOW_LATENCY_HINT; =0: none is, the
                // GuC is not told of the strategy either, and the device says it takes no hint.
                const int ll = arcxe_config_int(text, len, "low-latency=", 2);
                opt.noLowLatency = ll == 0;
                opt.allLowLatency = ll == 2;
            }
            fServeClients = arcxe_config_int(text, len, "clients=", 1) != 0;
            fAnyUser = arcxe_config_int(text, len, "client-any-user=", 0) != 0;
            metal = arcxe_config_int(text, len, "metal=", 0);
            pipe = arcxe_config_int(text, len, "pipe=", 0);
            rehearsal = arcxe_config_int(text, len, "boot-rehearsal=", 0);
            heartbeatS = arcxe_config_int(text, len, "boot-heartbeat-s=", 0);
            bootAer = arcxe_config_int(text, len, "boot-aer=", 0);
            metalAtBoot = arcxe_config_int(text, len, "metal-at-boot=", -1);
            windowServerAtBoot = arcxe_config_int(text, len, "windowserver-at-boot=", -1);
            pipeAtBoot = arcxe_config_int(text, len, "pipe-at-boot=", -1);
            desktop = arcxe_config_int(text, len, "desktop=", 0);
            displayCfg = arcxe_config_int(text, len, "display=", 0);
            displayReq.width = (uint32_t)arcxe_config_int(text, len, "display-width=", 0);
            displayReq.height = (uint32_t)arcxe_config_int(text, len, "display-height=", 0);
            displayReq.refreshHz = (uint32_t)arcxe_config_int(text, len, "display-hz=", 0);
            displayReq.bpc = (uint32_t)arcxe_config_int(text, len, "display-bpc=", 0);
            displayReq.port = arcxe_config_int(text, len, "display-port=", 0) - 1;
            displayMirror = arcxe_config_int(text, len, "display-mirror=", 0);
            displayTakeover = arcxe_config_int(text, len, "display-takeover=", 0);
            displayModes = arcxe_config_int(text, len, "display-modes=", 0);
            displayHeads = arcxe_config_int(text, len, "display-heads=", 1);
            displayHotplug = arcxe_config_int(text, len, "display-hotplug=", 0);
            displayFlip = arcxe_config_int(text, len, "display-flip=", 0);
            desktopFamily = arcxe_config_int(text, len, "desktop-family=", 0);
            displayForcePort = arcxe_config_int(text, len, "display-force-port=", 0);
            displayPlaceMb = arcxe_config_int(text, len, "display-place-mb=", 0);
            if (!manual && (metalAtBoot >= 0 || windowServerAtBoot >= 0 || pipeAtBoot >= 0)) {
                len = arcxe_config_without(text, len, "metal-at-boot=");
                len = arcxe_config_without(text, len, "windowserver-at-boot=");
                len = arcxe_config_without(text, len, "pipe-at-boot=");
                const int consumeError = arcxe_replace_small(ARCXE_CONFIG_PATH, text, len);
                arcxe_trace_write(&fOS, "== metal: one-shot boot marks %s (error %d)",
                                  consumeError ? "could not be consumed" : "consumed before publishing", consumeError);
                // (nothing of a session exists unless the marks are gone from the file: a boot after a failure
                // must be an ordinary one; and none unless this boot's bring-up will run, for without it the card
                // never serves and WindowServer would wait for a device that cannot come)
                const bool willRun = fLevel > 0 && autoRun && (unfinished < ARCXE_GUARD_LIMIT || fNoGuard);
                bootMetal = !consumeError && metalAtBoot == 1 && willRun;
                if (!consumeError && metalAtBoot == 1 && !willRun)
                    arcxe_trace_write(&fOS, "== metal: one-shot boot marks consumed, but this boot has no bring-up "
                                      "(level %u, auto %d, unfinished %u): nothing is published", fLevel, autoRun,
                                      unfinished);
                const bool grant = bootMetal && windowServerAtBoot == 1;
                const bool pipeBoot = grant && pipeAtBoot == 1;     // a pipe without a device is an assertion
                if (bootMetal) {
                    IOLockLock(fBootLock);
                    arcxe_boot_start(&fBoot, grant, pipeBoot);
                    fBootRehearsal = false;
                    IOLockUnlock(fBootLock);
                    sessionCountsReset();
                }
                IOLockLock(fPipeLock);
                fPipeBoot = pipeBoot;
                fBootWhyNot[0] = 0;
                IOLockUnlock(fPipeLock);
            } else if (!manual && desktop == 1) {
                // desktop=1: the same session, at every boot, the setting left where it is. Whether it is offered
                // is the guard's (arcxe_guard.h): not after two sessions in a row that ended at once.
                char guard[64];
                size_t guardLen = 0;
                const bool haveGuard = !arcxe_read_small(ARCXE_DESKTOP_GUARD_PATH, guard, sizeof(guard), &guardLen, false);
                fDesktopEarlyEnds = haveGuard ? arcxe_desktop_early_ends(guard, guardLen) : 0;
                const bool willRun = fLevel >= arcxe_core_max_level() && autoRun &&
                                     (unfinished < ARCXE_GUARD_LIMIT || fNoGuard);
                if (!arcxe_desktop_guard_open(fDesktopEarlyEnds)) {
                    arcxe_trace_write(&fOS, "== desktop: no session at this boot: the last %u in a row ended within %u s of "
                                      "WindowServer taking the device (remove " ARCXE_DESKTOP_GUARD_PATH ", or run "
                                      "install.sh, to try again)", fDesktopEarlyEnds, ARCXE_DESKTOP_EARLY_MS / 1000);
                    IOLog("ArcXe: desktop=1, but the last %u sessions ended at once: none at this boot\n", fDesktopEarlyEnds);
                } else if (!willRun) {
                    arcxe_trace_write(&fOS, "== desktop: no session at this boot: it has no full bring-up (level %u, auto "
                                      "%d, unfinished %u)", fLevel, autoRun, unfinished);
                } else {
                    bootMetal = true;
                    fDesktop = true;
                    IOLockLock(fBootLock);
                    arcxe_boot_start(&fBoot, 1, 1);
                    fBootRehearsal = false;
                    IOLockUnlock(fBootLock);
                    sessionCountsReset();
                    IOLockLock(fPipeLock);
                    fPipeBoot = true;
                    fBootWhyNot[0] = 0;
                    IOLockUnlock(fPipeLock);
                    arcxe_trace_write(&fOS, "== desktop: a session for this boot's WindowServer (desktop=1; %u early "
                                      "end(s) before it)", fDesktopEarlyEnds);
                }
            }
        }
        scratch->release();
    }
    // (before the guard and the other reasons to stay off: a boot on which the driver does nothing can freeze too)
    if (!manual && heartbeatS > 0) beatStart((uint32_t)(heartbeatS > 600 ? 600 : heartbeatS));
    // What the last boot's link errors left in the sticky AER registers (config boot-aer=1, 2 also clears them).
    if (!manual && bootAer > 0) arcxe_aer_report(&fOS, bootAer >= 2);
    setProperty("ArcXePipeExpected", fPipeBoot ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("ArcXePipeReady", kOSBooleanFalse);
    setProperty("ArcXePipeState", fPipeBoot ? "expected" : "none");
    // display-heads=2 (or 3): the further monitors' framebuffers must be there before WindowServer starts and before
    // the AGDC object below names the card's framebuffers. Asked of ArcXeFB now, at boot only, from the registry
    // alone (nothing of the card is touched). Each is offline until this boot's bring-up has lit a monitor on its
    // head; they are asked for only where that can happen and macOS can then be told (a take-over with the
    // framebuffer's modes).
    fDisplayHeadsCfg = displayHeads;
    if (!manual) fPlaceCfgMb = displayPlaceMb > 0 ? (uint32_t)displayPlaceMb : 0;
    fHotplugCfg = !manual ? displayHotplug == 1 : fHotplugCfg;
    fFlipCfg = !manual ? displayFlip == 1 : fFlipCfg;
    fDesktopFamily = !manual ? (desktopFamily >= 1 && desktopFamily <= 3 ? (uint32_t)desktopFamily : 0) : fDesktopFamily;
    if (!manual && displayHeads >= 2) {
        const bool willRun = fLevel >= 4 && autoRun && (unfinished < ARCXE_GUARD_LIMIT || fNoGuard);
        const char *whyNot = displayHeads > ARCXE_DISPLAY_HEADS ? "this driver has four heads" :
                             displayCfg < 1 || displayTakeover != 1 || displayModes != 1 ?
                             "it needs display=1, display-takeover=1 and display-modes=1 with it" :
                             displayMirror == 1 ? "not with display-mirror=1" :
                             !willRun ? "this boot has no bring-up that reaches level 4" : nullptr;
        extraHeadsEarly(displayHeads > ARCXE_DISPLAY_HEADS ? ARCXE_DISPLAY_HEADS : (uint32_t)displayHeads,
                        whyNot == nullptr, whyNot);
    }
    // (the further monitors' screens are macOS's from the moment their framebuffers were made: the core keeps that
    // memory out of use at this bring-up and at every later one of this boot)
    opt.displayPlaceOffset = fExtraPlaceOffset;
    opt.displayPlaceBytes = fExtraPlaceBytes;
    // (with a fourth framebuffer the first head leaves pipe B its half of the data buffer the two share)
    opt.displayHeads = extraFbs() + 1;
    opt.displayPlaceEach = fPlaceEach;
    // (display-force-port=<1..5 for A, B, C, D, TC1>: a monitor whose hot-plug pin stays down is looked for anyway)
    opt.displayForcePorts = displayForcePort >= 1 && displayForcePort <= (int)ARCXE_DISPLAY_PORTS ?
                            1u << (displayForcePort - 1) : 0;
    if (opt.displayForcePorts)
        arcxe_trace_write(&fOS, "== display: display-force-port=%d: port %s's hot-plug pin is taken as up", displayForcePort,
                          arcxe_core_display_port_name((uint32_t)displayForcePort - 1));
    // A one-shot boot experiment publishes the bare service before the bring-up, for the whole boot (no timer:
    // arcxe_metal_boot_keep). It grants nothing by itself: the bundle's gate gives WindowServer a device only if
    // windowserver-at-boot=1 was consumed and the card serves processes.
    if (bootMetal) {
        IOLockLock(fMetalLock);
        const arcxe_metal_result bootResult = arcxe_metal_boot_keep(&fMetal, &sMetalOps, this);
        IOLockUnlock(fMetalLock);
        IOLog("ArcXe: %s accelerator service at boot %s\n", fDesktop ? "desktop=1:" : "one-shot",
              bootResult == ARCXE_METAL_OK ? "published" : "failed");
        arcxe_trace_write(&fOS, "== metal: %s accelerator service at boot %s (result %d), kept for the boot",
                          fDesktop ? "desktop=1:" : "one-shot", bootResult == ARCXE_METAL_OK ? "published" : "failed",
                          (int)bootResult);
        metalReport();
        // The display pipe's AGDC object must be there before WindowServer's CoreDisplay builds IOPresentment's
        // map (about a second after this point at boot; one attempt only), so it is made now, from what the boot
        // console says of the firmware framebuffer, without touching the card. The mapping of the framebuffer
        // and every copy wait for the bring-up.
        if (fPipeBoot && bootResult == ARCXE_METAL_OK) bootPipeEarly();
        else if (fPipeBoot) bootPipeFailed("the accelerator service was not published");
    }
    setProperty("ArcXeLevel", (unsigned long long)fLevel, 32);
    if (fLevel == 0) {
        arcxe_trace_write(&fOS, ARCXE_TRACE_OFF " (level 0)");
        stayOff("off: level 0");
        return;
    }
    if (!manual && !autoRun) {
        arcxe_trace_write(&fOS, ARCXE_TRACE_OFF " (auto=0: waiting for sysctl debug.arcxe_run=1)");
        stayOff("idle: auto=0, waiting for `sudo sysctl debug.arcxe_run=1`");
        return;
    }
    // A run asked for by hand is its own permission; only automatic starts are held back by the guard.
    if (!manual && unfinished >= ARCXE_GUARD_LIMIT && !fNoGuard) {
        arcxe_trace_write(&fOS, ARCXE_TRACE_OFF " (boot guard: %u attempt(s) before this boot never finished)", unfinished);
        stayOff("off: boot guard (the last attempt never finished; see /Library/ArcXe/trace.log)");
        return;
    }

    // A bring-up takes the card apart and puts it together again: not while a process has it open. From here until
    // the run has ended no process can open it either.
    coreEnter();
    const uint32_t clientsOpen = fCoreUsed ? arcxe_core_client_count(fCore) : 0;
    if (!clientsOpen) {
        fServing = false;
        fOS.serving = false;
    }
    coreLeave();
    if (clientsOpen) {
        arcxe_trace_write(&fOS, ARCXE_TRACE_OFF " (%u client(s) have the device open: no bring-up while they do)",
                          clientsOpen);
        IOLog("ArcXe: no bring-up while %u client(s) have the device open\n", clientsOpen);
        setProperty("ArcXeServing", fServing ? kOSBooleanTrue : kOSBooleanFalse);     // (as it was: still serving)
        setProperty("ArcXeBringUpEnded", kOSBooleanTrue);
        fManual = false;
        OSCompareAndSwap(1, 2, &fThread);
        return;
    }

    // 3. The attempt.
    arcxe_trace_write(&fOS, ARCXE_TRACE_BEGIN " level=%u version=" ARCXE_VERSION " %s unfinished-before=%u "
                      "busmaster=%d skip-pcode=%u settle-ms=%u stop-after=%u fw-timeout-ms=%u boot-settle-ms=%d "
                      "ggtt-batch=%u no-slpc=%u skip-ct-probe=%u batch-timeout-ms=%u guc-log-level=%u keep-context=%u "
                      "only-rcs=%u skip-reg-sr=%u simple-ring=%u no-engine-check=%u mem-no-scratch=%u mem-big-mb=%u "
                      "mem-no-inval=%u mem-keep=%u mem-ro-batch=%u mig-size-kb=%u mig-no-ccs=%u mig-no-identity=%u "
                      "mig-no-clear=%u mig-no-lrc-regs=%u client-empty-lrc=%u client-no-fw=%u "
                      "client-job-timeout-ms=%u client-sysmem-mb=%u clients=%d client-any-user=%d irq=%d "
                      "irq-no-guc=%u irq-no-engine=%u wa-no-gt=%u wa-no-whitelist=%u wa-no-lrc=%u no-mocs=%u "
                      "pc-no-start=%u pc-gucrc=%u no-job-timer=%u guc-regset-linux=%u st-go-on=%u pc-wait-ms=%u "
                      "low-latency=%u media=%u media-no-irq=%u media-no-lrc=%u media-no-huc=%u metal=%d pipe=%d",
                      fLevel, manual ? "manual" : "boot", unfinished, busMaster, opt.skipPcode, opt.settleMs,
                      opt.stopAfter, opt.fwTimeoutMs, manual ? 0 : bootSettleMs, opt.ggttBatch, opt.noSlpc,
                      opt.skipCtProbe, opt.batchTimeoutMs, opt.gucLogLevel, opt.keepContext, opt.onlyRcs,
                      opt.skipRegSr, opt.simpleRing, opt.noEngineCheck, opt.memNoScratch, opt.memBigMb,
                      opt.memNoInval, opt.memKeep, opt.memRoBatch, opt.migSizeKb, opt.migNoCcs, opt.migNoIdentity,
                      opt.migNoClear, opt.migNoLrcRegs, opt.clientEmptyLrc, opt.clientNoFw, opt.clientJobTimeoutMs,
                      opt.clientSysmemMb, fServeClients ? 1 : 0, fAnyUser ? 1 : 0, opt.irqOff ? 0 : 1, opt.irqNoGuc,
                      opt.irqNoEngine, opt.waNoGt, opt.waNoWhitelist, opt.waNoLrc, opt.noMocs, opt.pcNoStart,
                      opt.pcGucRc, opt.noJobTimer, opt.gucRegsetLinux, opt.stateGoOn, opt.pcWaitMs,
                      opt.noLowLatency ? 0u : opt.allLowLatency ? 2u : 1u, opt.media, opt.mediaNoIrq,
                      opt.mediaNoLrc, opt.mediaNoHuc, metal, pipe);
    setProperty("ArcXeState", "running");
    // What an earlier run lit goes dark with that run's core (xe_device_remove): its framebuffer is video memory
    // the next run hands out anew.
    IOLockLock(fDisplayLock);
    displayUnmap();
    fDisplayCfg = displayCfg;
    fDisplayCfgReq = displayReq;
    fDisplayCfgMirror = displayMirror == 1;
    strlcpy(fDisplayStatus, "off (a bring-up is running)", sizeof(fDisplayStatus));
    // (a further monitor lit by hand goes dark with the core; one macOS has keeps a bring-up from running at all)
    for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) {
        fHead[h] = DisplayHead();
        fDisplayStatusH[h][0] = 0;
    }
    IOLockUnlock(fDisplayLock);
    removeProperty("ArcXeDisplay");
    if (fCoreUsed) {
        coreEnter();
        xe_os_checkpoint(&fOS, "release what the previous run held");
        arcxe_core_remove(fCore);
        fCoreUsed = false;
        coreLeave();
    }
    IOLockLock(fOS.logLock);
    fOS.logUsed = fOS.logLines = fOS.logDropped = 0;
    IOLockUnlock(fOS.logLock);

    xe_os_log(&fOS, "ArcXe %s, level %u, %s run, BAR0 %#llx+%#llx, BAR2 %#llx+%#llx", ARCXE_VERSION, fLevel,
              manual ? "manual" : "boot", fOS.barStart[0], fOS.barLen[0], fOS.barStart[2], fOS.barLen[2]);

    // At boot the display stack is starting on this very card right now (see the top of this file): keep off it.
    if (!manual && bootSettleMs > 0) {
        xe_os_checkpoint(&fOS, "settle: waiting for the display stack, no hardware access");
        arcxe_pm_watch(&fOS, (uint32_t)bootSettleMs, 2);
        if (fOS.stopping) {
            if (fPipeBoot) bootPipeFailed("the driver stopped while waiting");
            stayOff("off: stopped while waiting");
            return;
        }
    }

    xe_os_checkpoint(&fOS, "pci: is the card in D0 with memory decode on");
    if (!arcxe_pci_ready(&fOS)) {
        // Where it went: configuration space of the card and of every port above it (link status, device status),
        // which tells a link that is down from a card that answers but is off or not decoding.
        // (the root port's view only when it reports an error: arcxe_link_words then reads nothing of the card)
        char words[200];
        arcxe_link_words(&fOS, words, sizeof(words), true);
        arcxe_trace_write(&fOS, "  link: %s", words);
        arcxe_trace_write(&fOS, ARCXE_TRACE_END " (the card is not in a state to be touched)");
        setProperty("ArcXeState", "stopped: the card is not in D0");
        if (fPipeBoot) bootPipeFailed("the card is not in D0");
        setProperty("ArcXeBringUpEnded", kOSBooleanTrue);
        fManual = false;
        OSCompareAndSwap(1, 3, &fThread);
        return;
    }
    arcxe_pci_snapshot(&fOS, "before anything is touched");

    // The firmware leaves both of these on; the command register is only written when it has to be.
    const uint16_t command = fPCI->configRead16(kIOPCIConfigCommand);
    if (!(command & kIOPCICommandMemorySpace)) {
        xe_os_checkpoint(&fOS, "pci: enable memory decode");
        fPCI->setMemoryEnable(true);
    }
    if ((busMaster || fLevel >= 2) && !(command & kIOPCICommandBusMaster)) {
        // Needed for the firmware load (the card reads host memory); Linux enables it before any register access.
        xe_os_checkpoint(&fOS, "pci: enable bus mastering");
        fPCI->setBusMasterEnable(true);
    }
    if (watchMs > 0 && !watchMmio) {
        xe_os_checkpoint(&fOS, "watch: PCI configuration space only");
        arcxe_pci_watch(&fOS, (uint32_t)watchMs, (uint32_t)watchStepMs, false);
    }
    if (!fOS.bar0Map) {
        xe_os_checkpoint(&fOS, "pci: map BAR 0");
        fOS.bar0Map = fPCI->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0, kIOMapInhibitCache);
        if (fOS.bar0Map) {
            fOS.bar0 = (volatile uint8_t *)fOS.bar0Map->getVirtualAddress();
            fOS.bar0Len = fOS.bar0Map->getLength();
        }
    }

    if (watchMs > 0 && watchMmio) {
        xe_os_checkpoint(&fOS, "watch: PCI configuration space and one register");
        arcxe_pci_watch(&fOS, (uint32_t)watchMs, (uint32_t)watchStepMs, true);
    }

    // The run is in the core from its first step to its last: once it has taken the card's interrupt (level 7), the
    // handler runs only while the run sleeps in one of its waits.
    coreEnter();
    bzero(fCore, arcxe_core_size());
    arcxe_core_init(fCore, &fOS, fLevel);
    arcxe_core_set_options(fCore, &opt);
    fCoreUsed = true;
    arcxe_core_display_set_irq_cb(fCore, &ArcXe::displayIrqTrampoline, this);
    arcxe_core_probe(fCore);
    coreLeave();

    arcxe_pci_snapshot(&fOS, "after the run");
    xe_os_checkpoint(&fOS, "publish: report in the I/O registry");
    publishReport();

    ArcXeInfo info;
    coreEnter();
    arcxe_core_info(fCore, &info);
    coreLeave();
    // display=1: the card's own output, where no firmware lit one. Inside the attempt, before its end is written:
    // a machine that froze in here would have the boot guard keep the driver off at its next boot.
    IOLockLock(fDisplayLock);
    strlcpy(fDisplayStatus, "off", sizeof(fDisplayStatus));
    IOLockUnlock(fDisplayLock);
    if (displayCfg >= 1 && !info.failed && !fOS.stopping) {
        xe_os_checkpoint(&fOS, "display=1: light the card's own output");
        const int derr = displayLight(displayReq, displayTakeover == 1, displayMirror == 1, "display=1", true);
        arcxe_trace_write(&fOS, "== display: display=1: %s (error %d)", derr ? "nothing lit" : "lit", derr);
        // display-heads=2 (3): a second (and third) monitor, on the further heads, once the first shows the desktop
        // in its place. Only where ArcXeFB made the head's framebuffer at this boot: a monitor lit with nothing in
        // macOS to draw on it would show the test picture for good. Each head takes the first monitor no other
        // has, DisplayPort before HDMI.
        if (!derr && fHeadFb[1] && !fOS.stopping) {
            IOLockLock(fDisplayLock);
            const bool firstInPlace = fHead[0].inPlace;
            IOLockUnlock(fDisplayLock);
            for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS && fHeadFb[h] && !fOS.stopping; h++) {
                char who[24];
                snprintf(who, sizeof(who), "display-heads=%u", extraFbs() + 1);
                if (!firstInPlace) {
                    arcxe_trace_write(&fOS, "== display: %s: the first head is not in the firmware's framebuffer: no %s "
                                      "monitor is lit", who, headWord(h));
                    break;
                }
                xe_os_checkpoint(&fOS, h == 1 ? "display-heads: light a second monitor" : h == 2 ?
                                 "display-heads: light a third monitor" : "display-heads: light a fourth monitor");
                ArcXeDisplayRequest req = {};
                req.port = -1;
                const int serr = displayLightHead(h, req, who);
                arcxe_trace_write(&fOS, "== display: %s: %s%s%s (error %d)", who, serr == ENODEV ? "no " : serr ? "the " : "a ",
                                  headWord(h), serr == ENODEV ? " monitor: its framebuffer stays offline" : serr ?
                                  " monitor was not lit: its framebuffer stays offline" : " monitor is lit", serr);
                // (a head that did not light leaves its monitor free: the next head would take that one instead of
                // its own. The further heads wait for hot-plug, which tries again.)
                if (serr && serr != ENODEV) break;
            }
        }
        if (!derr && displayModes == 1 && fJoinCall) {
            IOLockLock(fPipeLock);
            fJoinPending = true;
            fJoinFrameSeen = false;
            IOLockUnlock(fPipeLock);
            joinLater(60);
            arcxe_trace_write(&fOS, "== display: display-modes=1: the framebuffer driver is told five seconds after the "
                              "display pipe's first frame (WindowServer composites then), or in a minute");
        }
    }
    arcxe_trace_write(&fOS, ARCXE_TRACE_END " reached=%s%s%s%s", info.reachedName, info.failed ? " stopped-at=" : "",
                      info.failed ? info.failedName : "",
                      info.serving ? (fServeClients ? " serving" : " not-serving(clients=0)") : "");
    // From here on processes may open the device, if the run got that far and the config lets them.
    coreEnter();
    fOS.servingLogLines = 0;
    fOS.serving = info.serving != 0;
    fServing = fServeClients && arcxe_core_serving(fCore);
    coreLeave();
    // What this run leaves for the service Metal looks for: the permission at most. Publishing it takes the sysctl.
    IOLockLock(fMetalLock);
    arcxe_metal_bringup_done(&fMetal, manual ? 1 : 0, metal, fServing ? 1 : 0);
    IOLockUnlock(fMetalLock);
    metalReport();
    // ... and for the display pipe: a manual run keeps the test-only surface destination; at a boot with the
    // session's pipe the AGDC object is already there (bootPipeEarly), and now the firmware's plane, as the
    // display engine says it is, is checked against what the console said and mapped for the copies.
    IOLockLock(fPipeLock);
    arcxe_metal_bringup_done(&fAgdcSwitch, manual ? 1 : 0, pipe, fServing ? 1 : 0);
    fPipeAllowed = manual && pipe == 1 && fServing;
    bool modeFromConsole = false;
    if (!fPipeBoot) {
        fScreen[0].modeWidth = fScreen[0].modeHeight = 0;
        for (unsigned i = 0; i < ARCXE_MAX_PIPES; i++) {
            if (info.pipe[i].enabled && info.pipe[i].hactive && info.pipe[i].vactive) {
                fScreen[0].modeWidth = info.pipe[i].hactive;
                fScreen[0].modeHeight = info.pipe[i].vactive;
                break;
            }
        }
        // No pipe of the card's is running (the card passed through to a virtual machine, where no firmware lit
        // it): the mode the AGDC object answers with is then the boot console's, the screen the desktop is on.
        if (!fScreen[0].modeWidth) {
            uint32_t w = 0, h = 0, rowBytes = 0;
            if (consoleMode(&w, &h, &rowBytes, nullptr, 0)) {
                fScreen[0].modeWidth = w;
                fScreen[0].modeHeight = h;
                modeFromConsole = true;
            }
        }
        fDeviceID = info.deviceID;
    }
    IOLockUnlock(fPipeLock);
    if (modeFromConsole)
        IOLog("ArcXe: display pipe: no pipe of the card's is running; the mode is the boot console's, %ux%u\n",
              fScreen[0].modeWidth, fScreen[0].modeHeight);
    if (!manual && fPipeBoot) bootPipeAfterBringUp(info);
    // The rehearsal: a session as a boot would make it, now, for the test program arcxe-rehearse.
    if (manual && rehearsal == 1 && metal == 1 && pipe == 1 && fServing) {
        IOLockLock(fBootLock);
        arcxe_boot_start(&fBoot, 1, 1);
        fBootRehearsal = true;
        IOLockUnlock(fBootLock);
        sessionCountsReset();
        IOLockLock(fPipeLock);
        fPipeBoot = true;
        fPipeAllowed = false;                       // (not the test's surface pipe: the session's)
        fBootWhyNot[0] = 0;
        IOLockUnlock(fPipeLock);
        setProperty("ArcXePipeExpected", kOSBooleanTrue);
        setProperty("ArcXePipeState", "expected");
        // (the pipe first, then the service: the running WindowServer's Metal asks the bundle at the publish, and
        // its gate then finds the pipe decided and is refused at once, by name)
        bootPipeEarly();
        bootPipeAfterBringUp(info);
        IOLockLock(fMetalLock);
        const arcxe_metal_result r = arcxe_metal_boot_keep(&fMetal, &sMetalOps, this);
        IOLockUnlock(fMetalLock);
        arcxe_trace_write(&fOS, "== boot: rehearsal of the boot session for arcxe-rehearse (service %s)",
                          r == ARCXE_METAL_OK ? "published" : "not published");
        IOLog("ArcXe: rehearsal of the boot session for arcxe-rehearse (service %s)\n", r == ARCXE_METAL_OK ? "published" : "not published");
        metalReport();
    }
    setProperty("ArcXeServing", fServing ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("ArcXeBringUpEnded", kOSBooleanTrue);
    pipeReport();
    fManual = false;
    OSCompareAndSwap(1, 2, &fThread);
}

// --- mode setting (core/xe_display.h) --------------------------------------------------------------------------------

// (stores that went to write-combining memory are in the screen's memory when this returns)
static inline void arcxe_sfence() { __asm__ volatile("sfence"); }

void ArcXe::displayUnmap()
{
    mirrorStop();
    OSSafeReleaseNULL(fDisplayMap);
}

// --- the mirror -----------------------------------------------------------------------------------------------------

// The boot console as ArcXeFB adopted it, if it is another display adapter's memory: its size, and a mapping of it.
bool ArcXe::mirrorConsole(uint32_t *width, uint32_t *height, uint32_t *rowBytes, IOMemoryMap **map, char *why, size_t whyLen)
{
    IOService *fb = nullptr;
    if (OSIterator *it = fPCI ? fPCI->getChildIterator(gIOServicePlane) : nullptr) {
        while (OSObject *o = it->getNextObject()) {
            IOService *f = OSDynamicCast(IOService, o);
            if (f && !fb && f->metaCast(ARCXEFB_CLASS_NAME)) { fb = f; fb->retain(); }
        }
        it->release();
    }
    if (!fb) { strlcpy(why, "ArcXeFB is not on the card: there is no console of its to mirror", whyLen); return false; }
    OSNumber *wN = OSDynamicCast(OSNumber, fb->getProperty(ARCXEFB_PROP_WIDTH));
    OSNumber *hN = OSDynamicCast(OSNumber, fb->getProperty(ARCXEFB_PROP_HEIGHT));
    OSNumber *rbN = OSDynamicCast(OSNumber, fb->getProperty(ARCXEFB_PROP_ROWBYTES));
    bool ok = false;
    if (fb->getProperty(ARCXEFB_PROP_FOREIGN) != kOSBooleanTrue || !wN || !hN || !rbN) {
        strlcpy(why, "the console is not on another display adapter: there is nothing to mirror", whyLen);
    } else {
        *width = wN->unsigned32BitValue();
        *height = hN->unsigned32BitValue();
        *rowBytes = rbN->unsigned32BitValue();
        if (!map) ok = true;
        else ok = (*map = bootPipeMapForeign(fb, *width, *height, *rowBytes, why, whyLen)) != nullptr;
    }
    fb->release();
    return ok;
}

// Called with fDisplayLock held, the framebuffer mapped.
void ArcXe::mirrorStart(const ArcXeDisplayState &st, IOMemoryMap *src, uint32_t rowBytes)
{
    fMirrorSrcMap = src;
    fMirrorWidth = st.fbWidth;
    fMirrorHeight = st.fbHeight;
    fMirrorSrcRow = rowBytes;
    fMirrorDstRow = st.fbRowBytes;
    fMirrorSeenPasses = ~0ull;                      // (the first tick copies everything)
    fMirrorSeenPaints = 0;
    fMirrorCurY0 = fMirrorCurY1 = 0;
    fMirrorSinceFull = 0;
    fMirrorFull = fMirrorPartial = fMirrorNs = fMirrorLastNs = fMirrorMaxNs = 0;
    fMirrorOn = true;
    if (fMirrorCall) thread_call_enter(fMirrorCall);
}

// Called with fDisplayLock held. A tick that is waiting for the lock finds the mirror off and does nothing.
void ArcXe::mirrorStop()
{
    if (fMirrorOn) {
        fMirrorOn = false;
        if (fMirrorCall) thread_call_cancel(fMirrorCall);
    }
    OSSafeReleaseNULL(fMirrorSrcMap);
}

// Called with fDisplayLock held: 32 rows spread over the screen, read from the console and from the framebuffer
// the card scans out, and counted when they are the same. On a screen that is not changing all of them are.
void ArcXe::mirrorCompare()
{
    fMirrorRowsCompared = fMirrorRowsEqual = 0;
    if (!fMirrorOn || !fMirrorSrcMap || !fDisplayMap || fMirrorHeight < 32) return;
    const uint8_t *src = (const uint8_t *)fMirrorSrcMap->getVirtualAddress();
    const uint8_t *dst = (const uint8_t *)fDisplayMap->getVirtualAddress();
    for (uint32_t i = 0; i < 32; i++) {
        const size_t y = (size_t)fMirrorHeight * i / 32 + fMirrorHeight / 64;
        const volatile uint32_t *a = (const volatile uint32_t *)(src + y * fMirrorSrcRow);
        const volatile uint32_t *b = (const volatile uint32_t *)(dst + y * fMirrorDstRow);
        bool same = true;
        for (uint32_t x = 0; x < fMirrorWidth && same; x++) same = a[x] == b[x];
        fMirrorRowsCompared++;
        if (same) fMirrorRowsEqual++;
    }
}

void ArcXe::mirrorEntry(thread_call_param_t p0, thread_call_param_t)
{
    ((ArcXe *)p0)->mirrorTick();
}

// One look, sixty times a second: has the display pipe written a frame to the console's screen, has the pointer
// moved on it? Then those rows are copied (a frame: all of them). When no pipe writes the screen (the software
// compositor draws into it without telling anybody) all of it is copied fifteen times a second, and twice a
// second in any case.
void ArcXe::mirrorTick()
{
    if (fOS.stopping || !fDisplayLock) return;
    IOLockLock(fDisplayLock);
    if (!fMirrorOn || !fMirrorSrcMap || !fDisplayMap) { IOLockUnlock(fDisplayLock); return; }
    if (fAsleep) {                                  // (nothing copied to a card without power; looked at again later)
        if (fMirrorCall && !fOS.stopping) {
            AbsoluteTime deadline;
            clock_interval_to_deadline(100, kMillisecondScale, &deadline);
            thread_call_enter_delayed(fMirrorCall, deadline);
        }
        IOLockUnlock(fDisplayLock);
        return;
    }
    uint64_t passes = 0, paints = 0;
    int64_t curY0 = 0, curY1 = 0;
    bool pipeWrites = false;
    IOLockLock(fPipeLock);
    passes = fPipeCopyPasses;
    pipeWrites = fPipeReady;
    if (fScreen[0].cursorFb && fScreen[0].cursorShare.lock && fScreen[0].cursorShare.cursor) {
        IOLockLock((IOLock *)fScreen[0].cursorShare.lock);
        const arcxe_cursor *c = fScreen[0].cursorShare.cursor;
        paints = c->paints + c->erases;
        if (c->drawn) { curY0 = c->dy; curY1 = (int64_t)c->dy + c->dh; }
        IOLockUnlock((IOLock *)fScreen[0].cursorShare.lock);
    }
    IOLockUnlock(fPipeLock);

    const uint32_t every = pipeWrites ? 30 : 4;
    int64_t y0 = 0, y1 = 0;
    if (passes != fMirrorSeenPasses || ++fMirrorSinceFull >= every) {
        y1 = fMirrorHeight;
        fMirrorSinceFull = 0;
        fMirrorFull++;
    } else if (paints != fMirrorSeenPaints) {
        // the rows the pointer was on, and the rows it is on now
        const bool was = fMirrorCurY1 > fMirrorCurY0, is = curY1 > curY0;
        if (was && is) {
            y0 = curY0 < fMirrorCurY0 ? curY0 : fMirrorCurY0;
            y1 = curY1 > fMirrorCurY1 ? curY1 : fMirrorCurY1;
        } else if (was) {
            y0 = fMirrorCurY0; y1 = fMirrorCurY1;
        } else if (is) {
            y0 = curY0; y1 = curY1;
        }
        if (y0 < 0) y0 = 0;
        if (y1 > (int64_t)fMirrorHeight) y1 = fMirrorHeight;
        if (y1 > y0) fMirrorPartial++;
    }
    fMirrorSeenPasses = passes;
    fMirrorSeenPaints = paints;
    fMirrorCurY0 = curY0;
    fMirrorCurY1 = curY1;
    if (y1 > y0) {
        const uint8_t *src = (const uint8_t *)fMirrorSrcMap->getVirtualAddress();
        uint8_t *dst = (uint8_t *)fDisplayMap->getVirtualAddress();
        const uint64_t t0 = mach_absolute_time();
        for (int64_t y = y0; y < y1; y++)
            arcxe_screen_copy(dst + (size_t)y * fMirrorDstRow, src + (size_t)y * fMirrorSrcRow, (size_t)fMirrorWidth * 4);
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
        fMirrorNs += ns;
        fMirrorLastNs = ns;
        if (ns > fMirrorMaxNs) fMirrorMaxNs = ns;
    }
    if (fMirrorOn && fMirrorCall && !fOS.stopping) {
        AbsoluteTime deadline;
        clock_interval_to_deadline(16667, kMicrosecondScale, &deadline);
        thread_call_enter_delayed(fMirrorCall, deadline);
    }
    IOLockUnlock(fDisplayLock);
}

// A picture that says the whole raster is there and the right way round: a one-pixel white edge on all four
// sides, eight colour bars, a grey ramp under them, and a cross through the middle.
void ArcXe::displayPaint(const ArcXeDisplayState &st)
{
    const uint32_t w = st.fbWidth, h = st.fbHeight, row = st.fbRowBytes;
    if (!fDisplayMap || !w || !h || row < w * 4 || fDisplayMap->getLength() < (uint64_t)row * h) return;
    displayPaintAt((volatile uint32_t *)fDisplayMap->getVirtualAddress(), w, h, row, false);
}

// The test picture (bars, a ramp, a chequered band, a white edge and a cross), or black, into a mapped framebuffer.
void ArcXe::displayPaintAt(volatile uint32_t *base, uint32_t w, uint32_t h, uint32_t row, bool black)
{
    static const uint32_t bars[8] = { 0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000,
                                      0xff0000ff, 0xff101010 };
    if (!base || !w || !h || row < w * 4) return;
    if (black) {
        for (uint32_t y = 0; y < h; y++) {
            volatile uint64_t *px = (volatile uint64_t *)((volatile uint8_t *)base + (size_t)y * row);
            for (uint32_t x = 0; x < row / 8; x++) px[x] = 0;
        }
        arcxe_sfence();
        return;
    }
    const uint32_t rampTop = h * 2 / 3, rampEnd = h * 5 / 6;
    for (uint32_t y = 0; y < h; y++) {
        volatile uint32_t *px = (volatile uint32_t *)((volatile uint8_t *)base + (size_t)y * row);
        for (uint32_t x = 0; x < w; x++) {
            uint32_t c;
            if (x == 0 || y == 0 || x == w - 1 || y == h - 1) c = 0xffffffff;
            else if (x == w / 2 || y == h / 2) c = 0xffffffff;
            else if (y < rampTop) c = bars[(uint64_t)x * 8 / w];
            else if (y < rampEnd) { const uint32_t g = (uint32_t)((uint64_t)x * 255 / (w - 1)); c = 0xff000000 | g << 16 | g << 8 | g; }
            else c = ((x / 32 + y / 32) & 1) ? 0xff404040 : 0xff202020;
            px[x] = c;
        }
    }
    arcxe_sfence();
}

// What a head has lit, for the registry: ArcXeDisplay (head 0, as before 0.19.0), ArcXeDisplaySecond (head 1),
// ArcXeDisplayThird (head 2, 0.23.0) and ArcXeDisplayFourth (head 3, 0.30.0).
void ArcXe::displayReport(uint32_t head, const ArcXeDisplayState &st, const char *note)
{
    if (head >= ARCXE_DISPLAY_HEADS) return;
    const DisplayHead &H = fHead[head];
    OSDictionary *d = OSDictionary::withCapacity(40);
    if (!d) return;
    auto num = [&](const char *key, uint64_t v) {
        if (OSNumber *n = OSNumber::withNumber(v, 64)) { d->setObject(key, n); n->release(); }
    };
    auto str = [&](const char *key, const char *v) {
        if (OSString *o = OSString::withCString(v)) { d->setObject(key, o); o->release(); }
    };
    auto ports = [&](const char *key, uint32_t mask) {
        char words[32] = "";
        for (uint32_t p = 0; p < ARCXE_DISPLAY_PORTS; p++) {
            if (!(mask & (1u << p))) continue;
            if (words[0]) strlcat(words, " ", sizeof(words));
            strlcat(words, arcxe_core_display_port_name(p), sizeof(words));
        }
        str(key, words[0] ? words : "none");
    };
    char words[96];
    str("State", st.active ? "lit" : st.ready ? "dark" : "off");
    if (note && note[0]) str("Note", note);
    d->setObject("EngineUp", st.ready ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("ConfigurationTable", st.vbtValid ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("TookOverFirmwarePipe", st.tookOver ? kOSBooleanTrue : kOSBooleanFalse);
    num("CoreClockKHz", st.cdclk);
    ports("PluggedIn", st.connected);
    ports("DisplayPortMonitors", st.sinks & ~st.hdmiSinks);
    ports("HDMIMonitors", st.hdmiSinks);
    ports("LanesReversed", st.reversed);
    if (st.hpdIsr) num("HotplugPinsRegister", st.hpdIsr);
    num("DDCTransfers", st.gmbusTransfers);
    num("DDCRefusals", st.gmbusNaks);
    num("DDCTimeouts", st.gmbusTimeouts);
    if (st.nmodes) {
        str("Monitor", st.monitor);
        str("MonitorPort", arcxe_core_display_port_name(st.monitorPort));
        if (st.sinkHdmiPort)
            snprintf(words, sizeof(words), "%s, TMDS up to %u kHz%s", st.sinkHdmi ? "HDMI" : "DVI", st.sinkMaxTmds,
                     st.sinkScdc ? ", status registers (SCDC)" : "");
        else
            snprintf(words, sizeof(words), "DisplayPort %u.%u, up to %u kHz x %u lanes", st.dpcdRev >> 4, st.dpcdRev & 0xf,
                     st.sinkMaxRate, st.sinkMaxLanes);
        str("MonitorLink", words);
        if (OSArray *modes = OSArray::withCapacity(st.nmodes ? st.nmodes : 1)) {
            for (uint32_t i = 0; i < st.nmodes; i++) {
                snprintf(words, sizeof(words), "%ux%u@%u.%03u (%u kHz)%s%s", st.modes[i].width, st.modes[i].height,
                         st.modes[i].refreshMilliHz / 1000, st.modes[i].refreshMilliHz % 1000, st.modes[i].clock,
                         (st.modes[i].flags & 1) ? " preferred" : "",
                         (st.modes[i].flags & ARCXE_MODE_POSSIBLE) ? "" : " (cannot be lit)");
                if (OSString *o = OSString::withCString(words)) { modes->setObject(o); o->release(); }
            }
            d->setObject("Modes", modes);
            modes->release();
        }
    }
    if (st.active) {
        str("Port", arcxe_core_display_port_name(st.port));
        snprintf(words, sizeof(words), "%ux%u@%u.%03u", st.mode.width, st.mode.height, st.mode.refreshMilliHz / 1000,
                 st.mode.refreshMilliHz % 1000);
        str("Mode", words);
        num("PixelClockKHz", st.mode.clock);
        num("BitsPerColour", st.bpc);
        if (st.hdmi) {
            if (st.hdmiMode)
                snprintf(words, sizeof(words), "HDMI%s, TMDS %u kHz, transmitter level %u, AVI PB0-5 %02x %02x %02x %02x %02x %02x",
                         st.hdmiScrambled == 2 ? " 2.0 (scrambled, clock ratio 1/40)" : st.hdmiScrambled ? " (scrambled)" : "",
                         st.linkRate, st.hdmiLevel, st.avi[0], st.avi[1], st.avi[2], st.avi[3], st.avi[4], st.avi[5]);
            else
                snprintf(words, sizeof(words), "HDMI in DVI mode, TMDS %u kHz, transmitter level %u", st.linkRate, st.hdmiLevel);
            str("Output", words);
            if (st.sinkScdc) num("SCDCStatus", st.scdcStatus);
        } else {
            str("Output", "DisplayPort");
        }
        num("LinkRateKHz", st.linkRate);
        num("Lanes", st.lanes);
        num("TrainingPattern", st.pattern);
        num("VoltageSwing", st.vswing);
        num("PreEmphasis", st.preemph);
        num("ClockRecoveryTries", st.crTries);
        num("EqualisationTries", st.eqTries);
        num("FramebufferWidth", st.fbWidth);
        num("FramebufferHeight", st.fbHeight);
        num("FramebufferRowBytes", st.fbRowBytes);
        num("FramebufferVideoMemoryOffset", st.fbVramOffset);
        num("FramebufferGTT", st.fbGgtt);
        d->setObject("ScaledByThePipe", st.scaled ? kOSBooleanTrue : kOSBooleanFalse);
        num("FrameCount", st.frameCount);
    }
    // (head 0: its place is the firmware's framebuffer. Heads 1 and 2: video memory of the head's own)
    d->setObject(head ? "InAPlaceOfItsOwn" : "InTheFirmwareFramebuffer", H.inPlace ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("FramebufferSetsModes", H.joined ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("Unplugged", H.gone ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("UnpluggedAndMacOSNotTold", H.ghost ? kOSBooleanTrue : kOSBooleanFalse);
    num("Head", head);
    num("HeadsLit", st.heads);
    num("CoreClockRaisedUnderARunningPipe", st.cdclkLiveChanges);
    if (head) {
        char key[32];
        snprintf(key, sizeof(key), "%sFramebuffer", headKey(head));
        d->setObject(key, fHeadFb[head] ? kOSBooleanTrue : kOSBooleanFalse);
    }
    if (H.inPlace) {
        num("PlaceVideoMemoryOffset", H.placeOffset);
        num("PlaceBytes", H.placeCapacity);
        num("DesktopWidth", H.placeWidth);
        num("DesktopHeight", H.placeHeight);
        num("DesktopRowBytes", H.placeRowBytes);
        num("ModeIndex", st.modeIndex);
        num("FramebufferModeSets", H.fbModeSets);
        num("FramebufferModeSetFailures", H.fbModeSetFailures);
        num("LitAgainAfterAFailure", H.fbRelit);
    }
    if (!head) d->setObject("Mirror", fMirrorOn ? kOSBooleanTrue : kOSBooleanFalse);
    if (!head && (fMirrorOn || fMirrorFull)) {
        num("MirrorFullCopies", fMirrorFull);
        num("MirrorPointerCopies", fMirrorPartial);
        num("MirrorCopyMicroseconds", fMirrorNs / 1000);
        num("MirrorCopyLastMicroseconds", fMirrorLastNs / 1000);
        num("MirrorCopyMaxMicroseconds", fMirrorMaxNs / 1000);
        if (fMirrorRowsCompared) {
            num("MirrorRowsCompared", fMirrorRowsCompared);
            num("MirrorRowsEqual", fMirrorRowsEqual);
        }
    }
    num("ModeSets", st.modesets);
    num("ModeSetFailures", st.failures);
    num("TrainingFailures", st.trainFailures);
    num("AUXTransfers", st.auxTransfers);
    num("AUXRetries", st.auxRetries);
    num("AUXFailures", st.auxFailures);
    num("LastError", (uint64_t)(uint32_t)(st.lastError < 0 ? -st.lastError : st.lastError));
    char key[32];
    snprintf(key, sizeof(key), "ArcXeDisplay%s", head ? headKey(head) : "");
    setProperty(key, d);
    d->release();
    displayIrqReport();
}

// The project's framebuffer of a head, retained: the one on the card's boot picture (head 0: the object of its
// class under the card that is no further monitor's), or a further monitor's (heads 1 and 2). Nothing if there is
// none.
IOService *ArcXe::copyFramebufferOfHead(uint32_t head)
{
    IOService *fb = nullptr;
    if (head >= ARCXE_DISPLAY_HEADS) return nullptr;
    if (head) {
        fb = fHeadFb[head];
        if (fb) fb->retain();
        return fb;
    }
    if (OSIterator *it = fPCI ? fPCI->getChildIterator(gIOServicePlane) : nullptr) {
        while (OSObject *o = it->getNextObject()) {
            IOService *f = OSDynamicCast(IOService, o);
            if (f && !fb && !isHeadFb(f) && f->metaCast(ARCXEFB_CLASS_NAME)) { fb = f; fb->retain(); }
        }
        it->release();
    }
    return fb;
}

// The project's framebuffer on the card, when it sits on the card's own picture (not on a console that is another
// display adapter's): retained, with what it says of the picture it adopted. Nothing otherwise.
IOService *ArcXe::copyCardFramebuffer(uint64_t *phys, uint32_t *width, uint32_t *height, uint32_t *rowBytes)
{
    IOService *fb = nullptr;
    if (OSIterator *it = fPCI ? fPCI->getChildIterator(gIOServicePlane) : nullptr) {
        while (OSObject *o = it->getNextObject()) {
            IOService *f = OSDynamicCast(IOService, o);
            if (f && !fb && !isHeadFb(f) && f->metaCast(ARCXEFB_CLASS_NAME)) { fb = f; fb->retain(); }
        }
        it->release();
    }
    if (!fb) return nullptr;
    // (copied, not looked at in place: the framebuffer replaces the three sizes at each mode it sets)
    OSObject *pO = fb->copyProperty(ARCXEFB_PROP_PHYSICAL), *wO = fb->copyProperty(ARCXEFB_PROP_WIDTH);
    OSObject *hO = fb->copyProperty(ARCXEFB_PROP_HEIGHT), *rbO = fb->copyProperty(ARCXEFB_PROP_ROWBYTES);
    OSNumber *pN = OSDynamicCast(OSNumber, pO), *wN = OSDynamicCast(OSNumber, wO);
    OSNumber *hN = OSDynamicCast(OSNumber, hO), *rbN = OSDynamicCast(OSNumber, rbO);
    const bool ok = fb->getProperty(ARCXEFB_PROP_FOREIGN) == kOSBooleanFalse && pN && wN && hN && rbN;
    if (ok) {
        *phys = pN->unsigned64BitValue();
        *width = wN->unsigned32BitValue();
        *height = hN->unsigned32BitValue();
        *rowBytes = rbN->unsigned32BitValue();
    }
    OSSafeReleaseNULL(pO);
    OSSafeReleaseNULL(wO);
    OSSafeReleaseNULL(hO);
    OSSafeReleaseNULL(rbO);
    if (!ok) OSSafeReleaseNULL(fb);
    return fb;
}

// The pipe's own mapping of a head's screen, made large enough for any mode's framebuffer in the place. True when
// it is (or when the pipe has no mapping of that screen at all: then there is nothing to grow).
bool ArcXe::screenRemap(uint32_t head, uint64_t capacity)
{
    if (head >= ARCXE_DISPLAY_HEADS) return false;
    bool ok = true;
    IOLockLock(fPipeLock);
    PipeScreen &S = fScreen[head];
    if (S.image.base && !(head == 0 && fScreenForeign) && S.mapBytes < capacity) {
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
            (IOPhysicalAddress)(fOS.barStart[2] + fHead[head].placeOffset), (IOByteCount)capacity, kIODirectionInOut);
        IOMemoryMap *map = md ? md->map(kIOMapWriteCombineCache) : nullptr;
        OSSafeReleaseNULL(md);
        if (map && map->getVirtualAddress() && map->getLength() >= capacity) {
            // (the copies run under this lock: none is using the old mapping now)
            OSSafeReleaseNULL(S.map);
            S.map = map;
            S.mapBytes = (size_t)capacity;
            S.image.base = (uint8_t *)map->getVirtualAddress();
            S.image.bytes = capacity;
        } else {
            OSSafeReleaseNULL(map);
            ok = false;
        }
    }
    IOLockUnlock(fPipeLock);
    return ok;
}

// A head's framebuffer has another size from now on: what the display pipe writes that screen's frames into, and
// the mode the AGDC object answers with for it.
void ArcXe::screenGeometry(uint32_t head, uint32_t width, uint32_t height, uint32_t rowBytes)
{
    if (head >= ARCXE_DISPLAY_HEADS) return;
    IOLockLock(fPipeLock);
    PipeScreen &S = fScreen[head];
    if (S.image.base && !(head == 0 && fScreenForeign) && (uint64_t)rowBytes * height <= S.mapBytes) {
        S.image.width = width;
        S.image.height = height;
        S.image.bytes_per_row = rowBytes;
    }
    S.modeWidth = width;
    S.modeHeight = height;
    if (fAgdc) fAgdc->setMode(head, width, height);
    IOLockUnlock(fPipeLock);
}

// Black in the first `bytes` of a head's place, before a plane of another size shows what the old one left there.
// Or, for a monitor no framebuffer driver has (head 1 lit by hand), the test picture of w x h in rows of `row`.
void ArcXe::placeClear(uint32_t head, uint64_t bytes, bool testPicture, uint32_t w, uint32_t h, uint32_t row)
{
    if (head >= ARCXE_DISPLAY_HEADS) return;
    const uint64_t mapped = (bytes + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (!bytes || mapped > fHead[head].placeCapacity || !fOS.barStart[2]) return;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)(fOS.barStart[2] + fHead[head].placeOffset), (IOByteCount)mapped, kIODirectionInOut);
    IOMemoryMap *map = md ? md->map(kIOMapWriteCombineCache) : nullptr;
    OSSafeReleaseNULL(md);
    if (map && map->getVirtualAddress() && map->getLength() >= mapped) {
        if (testPicture && w && h && row >= w * 4 && (uint64_t)row * h <= mapped) {
            displayPaintAt((volatile uint32_t *)map->getVirtualAddress(), w, h, row, false);
        } else {
            volatile uint64_t *px = (volatile uint64_t *)map->getVirtualAddress();
            for (uint64_t i = 0; i < mapped / 8; i++) px[i] = 0;
            arcxe_sfence();
        }
    }
    OSSafeReleaseNULL(map);
}

// Lights what `req` asks for, with the test picture; or, on a card whose firmware lit the picture ArcXeFB adopted,
// in that picture's own memory with the desktop left on it ("in place"). The answer is an errno value; why is in
// the log and in ArcXeDisplay's Note.
int ArcXe::displayLight(const ArcXeDisplayRequest &reqIn, bool takeover, bool mirror, const char *who, bool placeOnly)
{
    if (!fDisplayLock || fOS.stopping) return ENXIO;
    ArcXeDisplayRequest req = reqIn;
    ArcXeDisplayState st = {};
    ArcXeBootDisplay boot = {};
    char note[160] = "";
    int err = 0, found = 0, check = 0;
    uint32_t mirrorRow = 0;
    IOMemoryMap *mirrorSrc = nullptr;
    uint64_t fbPhys = 0, placeOffset = 0, placeCapacity = 0;
    uint32_t fbW = 0, fbH = 0, fbRow = 0;
    bool place = false;
    IOService *cardFb = mirror ? nullptr : copyCardFramebuffer(&fbPhys, &fbW, &fbH, &fbRow);
    req.planeOff = 1;
    boot.version = ARCXE_BOOT_DISPLAY_VERSION;

    IOLockLock(fDisplayLock);
    if (anyJoined()) {
        // (reading the sysctl still says what is lit. Any framebuffer's: lighting the first head looks at
        // every port anew, and a framebuffer that has a monitor's modes knows them by their place in the list)
        IOLockUnlock(fDisplayLock);
        OSSafeReleaseNULL(cardFb);
        IOLog("ArcXe: display (%s): a framebuffer sets the modes now (System Settings): nothing done\n", who);
        return EBUSY;
    }
    displayUnmap();                         // (a mode set gives the old framebuffer back)
    if (mirror) {
        // the framebuffer is the console's size, whatever the mode: the pipe's scaler fits the one to the other
        uint32_t w = 0, h = 0;
        if (!mirrorConsole(&w, &h, &mirrorRow, &mirrorSrc, note, sizeof(note))) {
            snprintf(fDisplayStatus, sizeof(fDisplayStatus), "not lit: %s", note);
            IOLockUnlock(fDisplayLock);
            IOLog("ArcXe: display (%s): %s\n", who, fDisplayStatus);
            return ENODEV;
        }
        req.fbWidth = w;
        req.fbHeight = h;
    }
    coreEnter();
    if (!fCoreUsed) {
        err = ENXIO;
        strlcpy(note, "no bring-up has run", sizeof(note));
    } else {
        arcxe_core_display_state(fCore, 0, &st);
        arcxe_core_boot_display(fCore, &boot);
        const bool firmware = boot.state == kArcXeBootDisplayValid;
        // A pipe a firmware lit is the picture the framebuffer driver adopted and the desktop is on: taking it
        // away is asked for in so many words.
        if (firmware && !st.active && !st.tookOver && !takeover) {
            err = EBUSY;
            strlcpy(note, "a firmware lit this card's display; it is taken over only when asked (\"takeover\")", sizeof(note));
        } else if (firmware && cardFb) {
            // ... and what is lit instead lives in the firmware's framebuffer: the desktop's size and rows, in the
            // memory ArcXeFB, IOFramebuffer, WindowServer and the display pipe have mapped.
            const uint32_t w = fHead[0].inPlace ? fHead[0].placeWidth : fbW, h = fHead[0].inPlace ? fHead[0].placeHeight : fbH;
            const uint32_t wantRow = fHead[0].inPlace ? fHead[0].placeRowBytes : fbRow;
            uint32_t row = 0;
            if (arcxe_core_display_boot_place(fCore, &placeOffset, &placeCapacity) ||
                fOS.barStart[2] + placeOffset != fbPhys) {
                err = ENODEV;
                strlcpy(note, "the framebuffer driver's picture is not where the firmware's plane was: not taken over", sizeof(note));
            } else if (arcxe_core_display_fb_bytes(w, h, &row) > placeCapacity || row != wantRow) {
                err = EINVAL;
                snprintf(note, sizeof(note), "the desktop's %ux%u with rows of %u bytes cannot be this driver's framebuffer "
                         "(rows of %u): not taken over", w, h, wantRow, row);
            } else {
                place = true;
                req.fbFixed = 1;
                req.fbVramOffset = placeOffset;
                req.fbCapacity = placeCapacity;
                req.fbWidth = w;
                req.fbHeight = h;
                req.planeOff = 0;           // (nothing is painted: the desktop is in that memory)
            }
        } else if (firmware && placeOnly && !st.active) {
            // (at boot a firmware's picture is taken over only into its own memory: a framebuffer elsewhere, with
            // a test picture on it, would leave whoever has the firmware's picture with a dark screen)
            err = ENODEV;
            strlcpy(note, "a firmware lit this card and ArcXeFB is not on its picture: not taken over", sizeof(note));
        }
        if (!err) {
            found = arcxe_core_display_up(fCore);
            {
                uint32_t fb10 = 0;
                PE_parse_boot_argn("arcxefb10bit", &fb10, sizeof(fb10));
                if (fb10 == 1) arcxe_core_display_set_fb_10bit(fCore, true);
            }
            if (found < 0) {
                err = found == -ENODEV ? ENODEV : EIO;
                snprintf(note, sizeof(note), "the display engine did not come up, or the bring-up did not reach level 4 (error %d)", -found);
            } else if (found == 0) {
                err = ENODEV;
                strlcpy(note, "no monitor with a readable EDID is plugged in", sizeof(note));
            } else {
                // In place and no port asked for: the monitor the firmware's picture is on, whichever else is
                // plugged in (the desktop stays on the screen it was on; other monitors are the further heads').
                if (place && req.port < 0 && !st.active) {
                    ArcXeDisplayState seen = {};
                    arcxe_core_display_state(fCore, 0, &seen);
                    const int bootPort = arcxe_core_display_boot_port(fCore);
                    if (bootPort >= 0 && (seen.sinks & (1u << bootPort))) req.port = bootPort;
                    IOLog("ArcXe: display (%s): the firmware's picture is on port %s%s\n", who,
                          bootPort >= 0 ? arcxe_core_display_port_name((uint32_t)bootPort) : "?",
                          req.port >= 0 ? ": that monitor is lit again" : ", which has no monitor this driver can light: the first found is taken");
                }
                // in place and no mode asked for: the desktop's own size, where the monitor has it
                const bool sized = place && !req.width && !req.height && !req.modeIndex;
                const bool wasLit = st.active != 0;
                if (sized) { req.width = req.fbWidth; req.height = req.fbHeight; }
                int r = arcxe_core_display_modeset(fCore, 0, &req);
                if (r == -EINVAL && sized) {    // (it has not: its preferred mode, the desktop scaled into it)
                    req.width = req.height = 0;
                    r = arcxe_core_display_modeset(fCore, 0, &req);
                }
                if (r && place) {
                    // If that went dark, the desktop is on nothing. Once more; then what this driver had lit before.
                    arcxe_core_display_state(fCore, 0, &st);
                    if (!st.active || !wasLit) {
                        IOLog("ArcXe: display (%s): the mode set in place failed (error %d): once more\n", who, -r);
                        r = arcxe_core_display_modeset(fCore, 0, &req);
                        if (r && fHead[0].inPlace && fHead[0].last.fbFixed) {
                            arcxe_core_display_state(fCore, 0, &st);
                            if (!st.active && !arcxe_core_display_modeset(fCore, 0, &fHead[0].last)) {
                                fHead[0].fbRelit++;
                                strlcpy(note, "the mode was not set; what was lit before is lit again", sizeof(note));
                            }
                        }
                    }
                }
                if (r) {
                    err = r == -ENODEV ? ENODEV : r == -EINVAL ? EINVAL : r == -ENOSPC ? ENOSPC : EIO;
                    if (!note[0]) snprintf(note, sizeof(note), "the mode was not set (error %d): see the log", -r);
                }
            }
        }
        arcxe_core_display_state(fCore, 0, &st);
    }
    coreLeave();
    OSSafeReleaseNULL(cardFb);

    if (!err && st.active && place) {
        coreEnter();
        if (fCoreUsed) {
            check = arcxe_core_display_check(fCore, 0, 300);
            arcxe_core_display_state(fCore, 0, &st);
        }
        coreLeave();
        fHead[0].inPlace = true;
        fHead[0].placeOffset = placeOffset;
        fHead[0].placeCapacity = placeCapacity;
        fHead[0].placeWidth = st.fbWidth;
        fHead[0].placeHeight = st.fbHeight;
        fHead[0].placeRowBytes = st.fbRowBytes;
        fHead[0].last = req;
        fHead[0].last.port = (int32_t)st.port;      // (the port it was lit on: what is lit again is that monitor)
        fHead[0].port = st.port;
        if (check) strlcpy(note, "lit, and the check afterwards found a fault: see the log", sizeof(note));
    } else if (!err && st.active) {
        // The framebuffer as IOFramebuffer maps a screen: write-combining, from a descriptor of its own.
        const uint64_t at = fOS.barStart[2] + st.fbVramOffset;
        IOMemoryDescriptor *md = fOS.barStart[2] && st.fbVramOffset + st.fbBytes <= fOS.barLen[2] ?
            IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)at, (IOByteCount)st.fbBytes, kIODirectionInOut) : nullptr;
        fDisplayMap = md ? md->map(kIOMapWriteCombineCache) : nullptr;
        OSSafeReleaseNULL(md);
        if (fDisplayMap && !mirror) displayPaint(st);
        else if (!fDisplayMap) strlcpy(note, "the framebuffer could not be mapped: it is shown as it was found", sizeof(note));
        if (fDisplayMap && mirror && mirrorSrc) {
            mirrorStart(st, mirrorSrc, mirrorRow);
            mirrorSrc = nullptr;
            IOLockUnlock(fDisplayLock);
            IOSleep(40);                    // (the first copy, before the plane shows what video memory held)
            IOLockLock(fDisplayLock);
        }
        coreEnter();
        if (fCoreUsed) {
            arcxe_core_display_plane_on(fCore, 0);
            check = arcxe_core_display_check(fCore, 0, 300);
            arcxe_core_display_state(fCore, 0, &st);
        }
        coreLeave();
        if (check) strlcpy(note, "lit, and the check afterwards found a fault: see the log", sizeof(note));
    }
    OSSafeReleaseNULL(mirrorSrc);
    char lw[48];
    if (st.active)
        snprintf(fDisplayStatus, sizeof(fDisplayStatus), "lit: port %s \"%s\" %ux%u@%u.%03u, %s, frame %u%s%s%s",
                 arcxe_core_display_port_name(st.port), st.monitor, st.mode.width, st.mode.height,
                 st.mode.refreshMilliHz / 1000, st.mode.refreshMilliHz % 1000, linkWords(lw, sizeof(lw), st), st.frameCount,
                 fMirrorOn ? ", mirroring the console" : "", st.fbFixed ? ", in the firmware's framebuffer" : "",
                 check ? " (check failed)" : "");
    else
        snprintf(fDisplayStatus, sizeof(fDisplayStatus), "%s%s%s", st.ready ? "dark" : "off", note[0] ? ": " : "", note);
    displayReport(0, st, note);
    IOLockUnlock(fDisplayLock);

    IOLog("ArcXe: display (%s): %s%s%s\n", who, fDisplayStatus, st.active && note[0] ? ": " : "", st.active ? note : "");
    arcxe_trace_write(&fOS, "== display (%s): %s", who, fDisplayStatus);
    return err ? err : check ? EIO : 0;
}

// Lights a further monitor on head 1 (pipe C), head 2 (pipe D, 0.23.0) or head 3 (pipe B, 0.30.0), beside whatever
// the other heads show.
// Its framebuffer lives in a place of that head's own in video memory, large enough for the monitor's largest mode,
// so that ArcXeFB's framebuffer of that head (if there is one) can be given one address for every mode. With that
// framebuffer there, the screen starts black and macOS draws on it once displayJoin(head) has told the framebuffer;
// without it (by hand, a card whose ArcXeFB has no such head) the test picture is shown. The answer is an errno value.
int ArcXe::displayLightHead(uint32_t head, const ArcXeDisplayRequest &reqIn, const char *who)
{
    if (!fDisplayLock || fOS.stopping) return ENXIO;
    if (head < 1 || head >= ARCXE_DISPLAY_HEADS) return EINVAL;
    IOService *const headFb = fHeadFb[head];
    char *const status = headStatus(head);
    const size_t statusCap = sizeof(fDisplayStatusH[0]);
    ArcXeDisplayRequest req = reqIn;
    ArcXeDisplayState st = {}, st0 = {};
    ArcXeBootDisplay boot = {};
    char note[160] = "";
    int err = 0, check = 0;
    uint64_t offset = 0, capacity = 0;
    boot.version = ARCXE_BOOT_DISPLAY_VERSION;

    IOLockLock(fDisplayLock);
    DisplayHead &H = fHead[head];
    if (H.joined) {
        IOLockUnlock(fDisplayLock);
        IOLog("ArcXe: display (%s): the %s monitor's framebuffer sets its modes now (System Settings): nothing done\n",
              who, headWord(head));
        return EBUSY;
    }
    coreEnter();
    if (!fCoreUsed) {
        err = ENXIO;
        strlcpy(note, "no bring-up has run", sizeof(note));
    } else {
        arcxe_core_display_state(fCore, 0, &st0);
        arcxe_core_boot_display(fCore, &boot);
        // A firmware's picture that this driver has not taken over is the desktop's: lighting anything switches
        // every pipe of somebody else's off (core/xe_display.c), so the first head comes first.
        if (boot.state == kArcXeBootDisplayValid && !st0.tookOver && !st0.active) {
            err = EBUSY;
            strlcpy(note, "a firmware lit this card's display and it is not taken over: the first head first (\"on takeover\")", sizeof(note));
        } else {
            const int found = st0.ready ? 1 : arcxe_core_display_up(fCore);
            {
                uint32_t fb10 = 0;
                PE_parse_boot_argn("arcxefb10bit", &fb10, sizeof(fb10));
                if (fb10 == 1) arcxe_core_display_set_fb_10bit(fCore, true);
            }
            arcxe_core_display_state(fCore, head, &st);
            if (found < 0) {
                err = found == -ENODEV ? ENODEV : EIO;
                snprintf(note, sizeof(note), "the display engine did not come up (error %d)", -found);
            } else if (!st.nmodes || (req.port >= 0 && !(st.sinks & (1u << req.port)))) {
                err = ENODEV;
                if (req.port >= 0) strlcpy(note, "no monitor with a readable EDID on that port", sizeof(note));
                else snprintf(note, sizeof(note), "no %s monitor with a readable EDID is plugged in", headWord(head));
            } else {
                // The place: room for the largest mode that can be lit of the monitor the head will have (the one
                // the state above describes: the first the other heads have not). A port that was named may have
                // another monitor on it: then room for any.
                uint64_t most = 0;
                for (uint32_t i = 0; i < st.nmodes; i++) {
                    if (!(st.modes[i].flags & ARCXE_MODE_POSSIBLE)) continue;
                    const uint64_t b = arcxe_core_display_fb_bytes(st.modes[i].width, st.modes[i].height, nullptr);
                    if (b > most) most = b;
                }
                if (req.port >= 0 && (uint32_t)req.port != st.monitorPort) most = 64ull << 20;
                // (by hand, where no framebuffer driver has the head: a framebuffer of another size, "fb=", which
                // the pipe's scaler fits to the mode)
                if (!headFb && req.fbWidth && req.fbHeight) {
                    const uint64_t b = arcxe_core_display_fb_bytes(req.fbWidth, req.fbHeight, nullptr);
                    if (b > most) most = b;
                }
                if (most < (16ull << 20)) most = 16ull << 20;
                if (most > (64ull << 20)) most = 64ull << 20;
                const uint64_t want = (most + (2ull << 20) - 1) & ~((2ull << 20) - 1);
                uint64_t keptOffset = 0, keptBytes = 0;
                int r = 0;
                if (!arcxe_core_display_kept_place(fCore, head, &keptOffset, &keptBytes)) {
                    // The head's framebuffer's screen: its part of the place the core has kept since the bring-up,
                    // which is the memory that framebuffer gave macOS. All of it, whatever this monitor's modes need
                    // (one that does not fit is not offered, and a preferred mode that does not fit is not lit).
                    r = arcxe_core_display_place(fCore, head, keptBytes, &offset);
                    capacity = keptBytes;
                    if (!r && (offset != fExtraPlaceOffset + (uint64_t)(head - 1) * fPlaceEach ||
                               keptBytes != fPlaceEach)) r = -EINVAL;
                } else if (headFb) {
                    // (the framebuffer has a screen and the core could not keep it: nothing may be lit elsewhere
                    // and called that framebuffer's)
                    r = -ENOSPC;
                } else if (H.inPlace && H.placeCapacity >= want) {
                    offset = H.placeOffset;
                    capacity = H.placeCapacity;
                } else {
                    r = arcxe_core_display_place(fCore, head, want, &offset);
                    capacity = want;
                }
                if (r) {
                    err = r == -EBUSY ? EBUSY : ENOMEM;
                    snprintf(note, sizeof(note), "no video memory the CPU reaches for the %s monitor's framebuffers "
                             "(%llu MiB wanted, error %d)%s", headWord(head), (unsigned long long)(want >> 20), -r,
                             headFb ? ": the place its framebuffer was made with was not kept" : "");
                } else {
                    req.fbFixed = 1;
                    req.fbVramOffset = offset;
                    req.fbCapacity = capacity;
                    // (the mode's own size on a screen macOS is to have: its scaled modes are the framebuffer
                    // driver's to ask for, displaySetModeForFb)
                    if (headFb) req.fbWidth = req.fbHeight = 0;
                    req.planeOff = 1;
                    r = arcxe_core_display_modeset(fCore, head, &req);
                    if (r) {
                        err = r == -ENODEV ? ENODEV : r == -EINVAL ? EINVAL : r == -ENOSPC ? ENOSPC : r == -EBUSY ? EBUSY : EIO;
                        snprintf(note, sizeof(note), "the mode was not set on the %s head (error %d): see the log",
                                 headWord(head), -r);
                    }
                }
            }
        }
        arcxe_core_display_state(fCore, head, &st);
    }
    coreLeave();

    if (!err && st.active) {
        H.inPlace = true;
        H.placeOffset = offset;
        H.placeCapacity = capacity;
        H.placeWidth = st.fbWidth;
        H.placeHeight = st.fbHeight;
        H.placeRowBytes = st.fbRowBytes;
        H.last = req;
        H.last.planeOff = 0;
        H.last.port = (int32_t)st.port;
        H.port = st.port;
        // Black where a framebuffer driver will have macOS draw, the test picture where nobody will.
        placeClear(head, (uint64_t)st.fbRowBytes * st.fbHeight, headFb == nullptr, st.fbWidth, st.fbHeight, st.fbRowBytes);
        coreEnter();
        if (fCoreUsed) {
            arcxe_core_display_plane_on(fCore, head);
            check = arcxe_core_display_check(fCore, head, 300);
            arcxe_core_display_state(fCore, head, &st);
        }
        coreLeave();
        if (check) strlcpy(note, "lit, and the check afterwards found a fault: see the log", sizeof(note));
    } else if (!err) {
        err = EIO;
    }
    char lw[48];
    if (st.active)
        snprintf(status, statusCap, "%s: lit: port %s \"%s\" %ux%u@%u.%03u, %s, frame %u, on pipe %c%s",
                 headWord(head), arcxe_core_display_port_name(st.port), st.monitor, st.mode.width, st.mode.height,
                 st.mode.refreshMilliHz / 1000, st.mode.refreshMilliHz % 1000, linkWords(lw, sizeof(lw), st),
                 st.frameCount, headPipe(head), check ? " (check failed)" : "");
    else
        snprintf(status, statusCap, "%s: dark%s%s", headWord(head), note[0] ? ": " : "", note);
    displayReport(head, st, note);
    IOLockUnlock(fDisplayLock);
    // (the size the AGDC object answers with for the head's framebuffer, and the pipe's screen for it if a boot
    // session's pipe is waiting for it)
    if (!err && st.active) {
        screenGeometry(head, st.fbWidth, st.fbHeight, st.fbRowBytes);
        screenAttachHead(head);
    }
    IOLog("ArcXe: display (%s): %s%s%s\n", who, status, st.active && note[0] ? ": " : "", st.active ? note : "");
    arcxe_trace_write(&fOS, "== display (%s): %s", who, status);
    return err ? err : check ? EIO : 0;
}

// A head's picture is this driver's, in that head's place (head 0: the firmware's framebuffer; heads 1 and 2: their
// own): the head's framebuffer driver is told, with the monitor's modes and its EDID (arcxe_bridge.h). From its
// answer on it offers them to macOS and sets one by asking this driver (displaySetModeForFb). For heads 1 and 2
// that is also what puts their framebuffers online. The answer is an errno value.
int ArcXe::displayJoin(uint32_t head, const char *who)
{
    if (!fDisplayLock || fOS.stopping || head >= ARCXE_DISPLAY_HEADS) return ENXIO;
    uint64_t fbPhys = 0;
    uint32_t fbW = 0, fbH = 0, fbRow = 0;
    IOService *fb = head == 0 ? copyCardFramebuffer(&fbPhys, &fbW, &fbH, &fbRow) : copyFramebufferOfHead(head);
    ArcXeFBDisplay *d = (ArcXeFBDisplay *)IOMalloc(sizeof(ArcXeFBDisplay));
    ArcXeDisplayState st = {};
    char note[160] = "";
    int err = 0;

    IOLockLock(fDisplayLock);
    DisplayHead &H = fHead[head];
    if (!fb) {
        err = ENODEV;
        if (head)
            snprintf(note, sizeof(note), "ArcXeFB has no %s framebuffer (config display-heads=%u at boot): none to give the "
                     "%s monitor's modes to", headWord(head), head + 1, headWord(head));
        else
            strlcpy(note, "ArcXeFB is not on the card's own picture: there is no framebuffer to give the modes to", sizeof(note));
    } else if (!d) {
        err = ENOMEM;
    } else if (H.joined) {
        strlcpy(note, "the framebuffer has the monitor's modes already", sizeof(note));
    } else if (!H.inPlace) {
        err = ENXIO;
        if (head)
            snprintf(note, sizeof(note), "the %s monitor is not lit yet (\"on head=%u\" first)", headWord(head), head);
        else
            strlcpy(note, "nothing is lit in the firmware's framebuffer yet (\"on takeover\" first)", sizeof(note));
    } else {
        uint64_t key = 0;
        bzero(d, sizeof(*d));
        coreEnter();
        if (fCoreUsed) {
            arcxe_core_display_state(fCore, head, &st);
            if (st.active) {
                d->edidBytes = arcxe_core_display_edid(fCore, st.port, d->edid, sizeof(d->edid));
                key = arcxe_core_display_monitor_key(fCore, st.port);
            }
        }
        coreLeave();
        if (!st.active || !st.fbFixed) {
            err = ENXIO;
            if (head) snprintf(note, sizeof(note), "the %s monitor is not lit in its place", headWord(head));
            else strlcpy(note, "nothing is lit in the firmware's framebuffer", sizeof(note));
        } else if (!screenRemap(head, H.placeCapacity)) {
            err = ENOMEM;
            strlcpy(note, "the display pipe's screen could not be mapped for every mode", sizeof(note));
        } else {
            fillFbDisplay(head, st, d);
            const OSSymbol *fn = OSSymbol::withCString(ARCXEFB_FN_DISPLAY);
            const IOReturn r = fn ? fb->callPlatformFunction(fn, false, d, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
            OSSafeReleaseNULL(fn);
            if (r != kIOReturnSuccess) {
                err = r == kIOReturnUnsupported ? ENOTSUP : EIO;
                snprintf(note, sizeof(note), "the framebuffer driver did not take the %s%smonitor's modes (%#x)%s",
                         head ? headWord(head) : "", head ? " " : "", r, r == kIOReturnUnsupported ||
                         r == kIOReturnBadArgument ? ": an ArcXeFB of another version" : "");
            } else {
                H.joined = true;
                H.gone = false;
                H.port = st.port;
                H.monitorKey = key;
                H.sequence = d->sequence;
                arcxe_hotplug_lit(&fHotplug, head, st.port);
                snprintf(note, sizeof(note), "the %s%sframebuffer has the monitor's %u modes and %u bytes of EDID; modes are "
                         "set through it", head ? headWord(head) : "", head ? " " : "", st.nmodes, d->edidBytes);
            }
        }
        displayReport(head, st, note);
    }
    IOLockUnlock(fDisplayLock);
    if (d) IOFree(d, sizeof(ArcXeFBDisplay));
    OSSafeReleaseNULL(fb);
    IOLog("ArcXe: display (%s, modes%s%s%s): %s (error %d)\n", who, head ? ", " : "", head ? headWord(head) : "",
          head ? " monitor" : "", note, err);
    arcxe_trace_write(&fOS, "== display (%s, modes%s%s%s): %s (error %d)", who, head ? ", " : "", head ? headWord(head) : "",
                      head ? " monitor" : "", note, err);
    return err;
}

void ArcXe::joinLater(uint32_t seconds)
{
    if (!fJoinCall || fOS.stopping) return;
    AbsoluteTime deadline;
    clock_interval_to_deadline(seconds, kSecondScale, &deadline);
    thread_call_cancel(fJoinCall);
    thread_call_enter_delayed(fJoinCall, deadline);
}

void ArcXe::joinEntry(thread_call_param_t p0, thread_call_param_t)
{
    ArcXe *me = (ArcXe *)p0;
    if (me->fOS.stopping || !me->fPipeLock) return;
    IOLockLock(me->fPipeLock);
    const bool pending = me->fJoinPending, frame = me->fJoinFrameSeen;
    me->fJoinPending = false;
    IOLockUnlock(me->fPipeLock);
    if (!pending) return;
    const int jerr = me->displayJoin(0, frame ? "display-modes=1, after the first frame" : "display-modes=1, no frame in a minute");
    arcxe_trace_write(&me->fOS, "== display: display-modes=1: %s (error %d)",
                      jerr ? "the framebuffer keeps its one mode" : "the framebuffer has the monitor's modes", jerr);
    // The further monitors, where this driver has lit them and ArcXeFB has framebuffers for them: plugged in, to
    // macOS, one after the other.
    for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) {
        IOLockLock(me->fDisplayLock);
        const bool lit = me->fHead[h].inPlace && !me->fHead[h].joined && me->fHeadFb[h] != nullptr;
        IOLockUnlock(me->fDisplayLock);
        if (!lit) continue;
        char who[24];
        snprintf(who, sizeof(who), "display-heads=%u", me->extraFbs() + 1);
        const int serr = me->displayJoin(h, who);
        arcxe_trace_write(&me->fOS, "== display: %s: the %s framebuffer %s (error %d)", who, headWord(h),
                          serr ? "stays offline" : "has its monitor's modes and goes online", serr);
    }
    // display-hotplug=1: from here on a monitor may go and come.
    if (!jerr && me->fHotplugCfg) me->hotplugStart("display-hotplug=1");
}

// ArcXeFB's setDisplayMode, once it has the monitor's modes: the mode of that number, its framebuffer of the
// mode's own size at the same place; or, for a scaled mode (0.30.0), a framebuffer of the size the request names,
// which the pipe's scaler fits to the mode. A mode whose framebuffer has another size than the last is shown only after
// the place was made black and the display pipe knows the new size. When the mode cannot be lit, the one before
// is lit again. Called with IOGraphics' locks held, from WindowServer's thread; it waits for the mode set.
// io->head says which framebuffer asks: only that head's pipe goes dark for the mode set, the other monitor's
// picture runs on.
IOReturn ArcXe::displaySetModeForFb(ArcXeDisplaySetMode *io)
{
    if (!io || io->version != ARCXE_DISPLAY_LINK_VERSION || io->head >= ARCXE_DISPLAY_HEADS) return kIOReturnBadArgument;
    if (!fDisplayLock || fOS.stopping || fAsleep) return kIOReturnNotReady;   // (asleep: never wait, see fAsleep)
    // (Not refused while a bring-up runs: at boot the framebuffer is given its modes from inside the bring-up, and
    // WindowServer may set one before its last lines are written. The core is whole whenever the framebuffer has
    // the modes: a later bring-up is refused while the desktop is on this picture.)
    const uint32_t head = io->head;
    ArcXeDisplayState st = {};
    ArcXeDisplayRequest req = {};
    IOReturn result = kIOReturnSuccess;
    uint32_t w = 0, h = 0, row = 0;
    int r = 0, check = 0;
    bool changes = false, relit = false;
    const uint64_t t0 = mach_absolute_time();

    IOLockLock(fDisplayLock);
    DisplayHead &H = fHead[head];
    if (!H.joined || !H.inPlace) {
        IOLockUnlock(fDisplayLock);
        return kIOReturnNotPermitted;
    }
    if (io->sequence != H.sequence) {
        // (a place in the list of a monitor that has gone since: the framebuffer has not taken the one that is
        // there now yet. Nothing is touched, and nothing is said of the screen.)
        IOLockUnlock(fDisplayLock);
        return kIOReturnOffline;
    }
    if (H.gone) {
        // (its monitor was unplugged and the head is dark: no mode is set on nothing. The screen is as it was.)
        io->screen.physical = fOS.barStart[2] + H.placeOffset;
        io->screen.capacity = H.placeCapacity;
        io->screen.width = H.placeWidth;
        io->screen.height = H.placeHeight;
        io->screen.rowBytes = H.placeRowBytes;
        IOLockUnlock(fDisplayLock);
        return kIOReturnOffline;
    }
    if (!coreEnterIfAwake()) {
        IOLockUnlock(fDisplayLock);
        return kIOReturnNotReady;
    }
    if (!fCoreUsed) {
        r = -ENXIO;
    } else {
        arcxe_core_display_state(fCore, head, &st);
        const uint32_t i = io->modeIndex;
        if (!st.active || !i || i > st.nmodes || !(st.modes[i - 1].flags & ARCXE_MODE_POSSIBLE)) {
            r = -EINVAL;
        } else {
            w = io->fbWidth && io->fbHeight ? io->fbWidth : st.modes[i - 1].width;
            h = io->fbWidth && io->fbHeight ? io->fbHeight : st.modes[i - 1].height;
            if (w > 16384 || h > 16384) r = -EINVAL;
            else if (arcxe_core_display_fb_bytes(w, h, &row) > H.placeCapacity) r = -ENOSPC;
        }
        if (!r) {
            changes = w != H.placeWidth || h != H.placeHeight || row != H.placeRowBytes;
            req.port = (int32_t)st.port;
            req.modeIndex = i;
            req.fbFixed = 1;
            req.fbVramOffset = H.placeOffset;
            req.fbCapacity = H.placeCapacity;
            req.fbWidth = w;
            req.fbHeight = h;
            req.planeOff = changes ? 1 : 0;
            r = arcxe_core_display_modeset(fCore, head, &req);
            if (r) {
                arcxe_core_display_state(fCore, head, &st);
                // dark: the mode that was lit, and once more if that does not light at the first try
                if (!st.active) relit = arcxe_core_display_modeset(fCore, head, &H.last) == 0 ||
                                        arcxe_core_display_modeset(fCore, head, &H.last) == 0;
            }
        }
        arcxe_core_display_state(fCore, head, &st);
    }
    coreLeave();
    if (!r) {
        if (changes) {
            screenGeometry(head, w, h, row);
            placeClear(head, (uint64_t)row * h);
            if (coreEnterIfAwake()) {
                if (fCoreUsed) arcxe_core_display_plane_on(fCore, head);
                coreLeave();
            }
        }
        H.placeWidth = w;
        H.placeHeight = h;
        H.placeRowBytes = row;
        H.last = req;
        H.last.planeOff = 0;
        H.fbModeSets++;
        if (coreEnterIfAwake()) {
            if (fCoreUsed) {
                check = arcxe_core_display_check(fCore, head, 100);
                arcxe_core_display_state(fCore, head, &st);
            }
            coreLeave();
        }
    } else {
        H.fbModeSetFailures++;
        if (relit) H.fbRelit++;
        result = r == -EINVAL ? kIOReturnUnsupportedMode : r == -ENOSPC ? kIOReturnNoSpace : kIOReturnError;
    }
    io->screen.physical = fOS.barStart[2] + H.placeOffset;
    io->screen.capacity = H.placeCapacity;
    io->screen.width = H.placeWidth;
    io->screen.height = H.placeHeight;
    io->screen.rowBytes = H.placeRowBytes;
    io->screen.modeIndex = st.modeIndex;
    io->screen.refreshMilliHz = st.mode.refreshMilliHz;
    io->screen.scaled = st.scaled;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    char note[160];
    if (!r)
        snprintf(note, sizeof(note), "the %s%sframebuffer set mode %u in %llu ms%s%s%s", head ? headWord(head) : "",
                 head ? " " : "", io->modeIndex, ns / 1000000, changes ? ", a framebuffer of another size" : "",
                 st.scaled ? ", which the pipe scales" : "", check ? "; the check afterwards found a fault" : "");
    else
        snprintf(note, sizeof(note), "the %s%sframebuffer asked for mode %u: not set (error %d); %s", head ? headWord(head) : "",
                 head ? " " : "", io->modeIndex, -r, relit ? "what was lit before is lit again" : st.active ?
                 "what was lit stays" : "NOTHING IS LIT");
    char *status = headStatus(head);
    char lw[48];
    if (st.active)
        snprintf(status, sizeof(fDisplayStatus), "%s%slit: port %s \"%s\" %ux%u@%u.%03u, %s, frame %u, "
                 "%s, set by the framebuffer%s", head ? headWord(head) : "", head ? ": " : "",
                 arcxe_core_display_port_name(st.port), st.monitor, st.mode.width, st.mode.height,
                 st.mode.refreshMilliHz / 1000, st.mode.refreshMilliHz % 1000, linkWords(lw, sizeof(lw), st),
                 st.frameCount, head == 1 ? "on pipe C" : head == 2 ? "on pipe D" : head == 3 ? "on pipe B" :
                 "in the firmware's framebuffer", check ? " (check failed)" : "");
    else
        snprintf(status, sizeof(fDisplayStatus), "%s%sdark: %s", head ? headWord(head) : "", head ? ": " : "", note);
    displayReport(head, st, note);
    IOLockUnlock(fDisplayLock);
    // (no line in the trace from here: this is WindowServer's thread, which may not write that file. ArcXeFB
    // records each mode it set there, from a thread of the kernel's)
    IOLog("ArcXe: display: %s\n", note);
    return result;
}

// What a head's framebuffer driver is told of the monitor that is lit there (arcxe_bridge.h, struct ArcXeFBDisplay):
// the screen in the head's place, the monitor's modes. The EDID is the caller's to put in (it is read in the core).
// Called with fDisplayLock held.
void ArcXe::fillFbDisplay(uint32_t head, const ArcXeDisplayState &st, ArcXeFBDisplay *d)
{
    const DisplayHead &H = fHead[head];
    d->version = ARCXE_DISPLAY_LINK_VERSION;
    d->head = head;
    d->sequence = H.sequence + 1;           // (H.sequence itself once the framebuffer has taken it)
    d->port = st.port;
    d->screen.physical = fOS.barStart[2] + H.placeOffset;
    d->screen.capacity = H.placeCapacity;
    d->screen.width = H.placeWidth;
    d->screen.height = H.placeHeight;
    d->screen.rowBytes = H.placeRowBytes;
    d->screen.modeIndex = st.modeIndex;
    d->screen.refreshMilliHz = st.mode.refreshMilliHz;
    d->screen.scaled = st.scaled;
    d->widthMm = st.widthMm;
    d->heightMm = st.heightMm;
    strlcpy(d->monitor, st.monitor, sizeof(d->monitor));
    d->nmodes = st.nmodes;
    for (uint32_t i = 0; i < st.nmodes; i++) d->modes[i] = st.modes[i];
    d->edidBytes -= d->edidBytes % 128;
    // (0.30.0: what the pipe's scaler takes, for the framebuffer driver's scaled modes)
    arcxe_core_display_scaler_limits(&d->scalerMaxWidth, &d->scalerMaxHeight, &d->scalerMaxRateKHz);
    d->connectorType = st.hdmi ? ARCXE_CONNECTOR_HDMI : ARCXE_CONNECTOR_DP;
    d->portNumber = st.port + 1;
}

// --- hot-plug (arcxe_hotplug.h) -------------------------------------------------------------------------------------

// Can the framebuffer driver be told that a monitor went or came (ArcXeFB 0.7.0 says so with a property)?
bool ArcXe::hotplugCapable()
{
    IOService *fb = copyFramebufferOfHead(0);
    const bool can = fb && fb->getProperty(ARCXEFB_PROP_HOTPLUG) == kOSBooleanTrue;
    OSSafeReleaseNULL(fb);
    return can;
}

void ArcXe::hotplugEntry(thread_call_param_t p0, thread_call_param_t)
{
    ArcXe *me = (ArcXe *)p0;
    // (counted before anything of the driver's is touched: stop() waits for this count before it frees a lock)
    OSIncrementAtomic(&me->fHotplugBusy);
    if (!me->fOS.stopping && me->fDisplayLock) {
        me->hotplugLook(false);
        thread_call_t call = me->fHotplugCall;
        if (call && !me->fOS.stopping) {
            IOLockLock(me->fDisplayLock);
            const bool on = me->fHotplugOn;
            IOLockUnlock(me->fDisplayLock);
            if (on && !me->fOS.stopping) {
                AbsoluteTime deadline;
                clock_interval_to_deadline(ARCXE_HOTPLUG_LOOK_MS, kMillisecondScale, &deadline);
                thread_call_enter_delayed(call, deadline);
            }
        }
    }
    OSDecrementAtomic(&me->fHotplugBusy);
}

// The pins are looked at from here on (config display-hotplug=1, once the framebuffer driver has the first
// monitor's modes).
void ArcXe::hotplugStart(const char *who)
{
    thread_call_t call = fHotplugCall;
    if (!fDisplayLock || !call || fOS.stopping) return;
    const bool can = hotplugCapable();
    IOLockLock(fDisplayLock);
    const bool was = fHotplugOn;
    if (can) fHotplugOn = true;
    snprintf(fHotplugLast, sizeof(fHotplugLast), "%s", can ? "the pins are looked at from here" :
             "not looked at: the framebuffer driver cannot be told (an ArcXeFB older than 0.7.0)");
    IOLockUnlock(fDisplayLock);
    if (can && !was && !fOS.stopping) {
        AbsoluteTime deadline;
        clock_interval_to_deadline(ARCXE_HOTPLUG_LOOK_MS, kMillisecondScale, &deadline);
        thread_call_enter_delayed(call, deadline);
    }
    IOLog("ArcXe: hot-plug (%s): %s\n", who, can ? "the pins are looked at every 250 ms" :
          "off: ArcXeFB is older than 0.7.0 and cannot be told that a monitor went or came");
    arcxe_trace_write(&fOS, "== display: hot-plug (%s): %s", who, can ? "the hot-plug pins are looked at every 250 ms" :
                      "off: the framebuffer driver cannot be told (an ArcXeFB older than 0.7.0)");
    hotplugReport();
}

// One look at the pins, and what follows from it (arcxe_hotplug.h). From the thread call, or by hand (one look is
// then enough to take a pin's word). Never while a bring-up runs.
void ArcXe::hotplugLook(bool byHand)
{
    if (!fDisplayLock || fOS.stopping || fThread == 1) return;
    // Not while asleep, and not in the first seconds after a wake: the monitors wake at their own pace, and a pin
    // that is down meanwhile is a monitor coming back, not one unplugged.
    if (fAsleep || (!byHand && fWokeUs && xe_os_time_us() - fWokeUs < ARCXE_WAKE_QUIET_MS * 1000ull)) return;
    arcxe_hotplug_head heads[ARCXE_HOTPLUG_HEADS] = {};
    arcxe_hotplug_step step = {};
    ArcXeHotplugPins pins = {};
    IOLockLock(fDisplayLock);
    hotplugHeads(heads);
    bool anyUsable = false;
    for (uint32_t h = 0; h < ARCXE_HOTPLUG_HEADS; h++) anyUsable |= heads[h].usable != 0;
    if (anyUsable && coreEnterIfAwake()) {
        if (fCoreUsed) arcxe_core_display_hotplug_look(fCore, &pins);
        coreLeave();
    }
    if (pins.ready) {
        fHotplug.late = pins.hdmiPorts;     // (DisplayPort before HDMI, as at boot: xe_display_auto_port)
        arcxe_hotplug_decide(&fHotplug, pins.live, pins.longPulse, pins.shortPulse, heads, byHand ? 1 : 0, &step);
        fHotplugPins = pins;
        fHotplugSaid &= pins.live;          // (what was said of a port holds until its pin has been down)
        if (pins.longPulse) fHotplugLongLooks++;
        if (pins.shortPulse) fHotplugShortLooks++;
    }
    IOLockUnlock(fDisplayLock);
    if (!pins.ready) return;

    bool did = false;
    for (uint32_t h = 0; h < ARCXE_DISPLAY_HEADS; h++) {
        switch (step.todo[h]) {
        case ARCXE_HOTPLUG_GONE: hotplugGone(h, "its hot-plug pin is low"); did = true; break;
        case ARCXE_HOTPLUG_READ: hotplugRead(h); did = true; break;
        case ARCXE_HOTPLUG_LINK: hotplugLink(h); did = true; break;
        default: break;
        }
    }
    for (uint32_t h = 0; h < ARCXE_DISPLAY_HEADS; h++) {
        if (step.todo[h] != ARCXE_HOTPLUG_COME) continue;
        hotplugCome(h, step.port[h]);
        did = true;
    }
    hotplugGhosts();
    if (did || byHand) hotplugReport();
}

// The heads as arcxe_hotplug.h wants them. Called with fDisplayLock held.
// A head takes part once its framebuffer driver has had a monitor's modes; a further head also when it never had a
// monitor (a boot with fewer: its framebuffer is offline and waits for exactly this), but not before the boot's own
// word to the framebuffers has been said, nor while a monitor lit on it by hand has no framebuffer.
void ArcXe::displayIrqTrampoline(void *ctx, uint32_t vblankHeads, uint32_t flipHeads, int hpd)
{
    ArcXe *me = (ArcXe *)ctx;
    if (!me || me->fOS.stopping) return;
    if (vblankHeads) __atomic_fetch_or(&me->fDispIrqVblMask, vblankHeads, __ATOMIC_RELEASE);
    if (flipHeads) __atomic_fetch_or(&me->fDispIrqFlipMask, flipHeads, __ATOMIC_RELEASE);
    if (hpd) __atomic_store_n(&me->fDispIrqHpd, 1u, __ATOMIC_RELEASE);
    if (me->fDispIrqCall) thread_call_enter(me->fDispIrqCall);
}

void ArcXe::displayIrqEntry(thread_call_param_t p0, thread_call_param_t)
{
    ArcXe *me = (ArcXe *)p0;
    OSIncrementAtomic(&me->fDispIrqBusy);
    if (!me->fOS.stopping && !me->fAsleep) {
        const uint32_t vbl = __atomic_exchange_n(&me->fDispIrqVblMask, 0u, __ATOMIC_ACQ_REL);
        const uint32_t flip = __atomic_exchange_n(&me->fDispIrqFlipMask, 0u, __ATOMIC_ACQ_REL);
        const uint32_t hpd = __atomic_exchange_n(&me->fDispIrqHpd, 0u, __ATOMIC_ACQ_REL);
        if (flip) me->pipeKick(0);
        if (vbl) {
            if (const OSSymbol *fn = OSSymbol::withCString(ARCXEFB_FN_VBLANK)) {
                for (uint32_t h = 0; h < ARCXE_DISPLAY_HEADS; h++) {
                    if (!(vbl & (1u << h))) continue;
                    IOService *fb = me->copyFramebufferOfHead(h);
                    if (fb) {
                        ArcXeFBVBlank vb = { ARCXEFB_VBLANK_VERSION, h };
                        fb->callPlatformFunction(fn, false, &vb, nullptr, nullptr, nullptr);
                        fb->release();
                    }
                }
                fn->release();
            }
        }
        if (hpd && me->fHotplugCall && !me->fOS.stopping)
            thread_call_enter(me->fHotplugCall);
    }
    OSDecrementAtomic(&me->fDispIrqBusy);
}

IOReturn ArcXe::displayPowerForFb(ArcXeDisplayPower *io)
{
    if (!io || io->version != ARCXE_DISPLAY_POWER_VERSION || io->head >= ARCXE_DISPLAY_HEADS)
        return kIOReturnBadArgument;
    if (fAsleep || fOS.stopping || !fDisplayLock || !fCoreUsed)
        return kIOReturnNotReady;
    const uint32_t head = io->head;
    const int on = io->on ? 1 : 0;
    int r = 0;
    IOLockLock(fDisplayLock);
    DisplayHead &H = fHead[head];
    if (!H.inPlace) {
        IOLockUnlock(fDisplayLock);
        return kIOReturnUnsupported;
    }
    if (!coreEnterIfAwake()) {
        IOLockUnlock(fDisplayLock);
        return kIOReturnNotReady;
    }
    if (fCoreUsed) {
        if (!on) arcxe_core_display_unflip(fCore, head);
        r = arcxe_core_display_power(fCore, head, on);
    } else {
        r = -ENODEV;
    }
    coreLeave();
    if (!r) H.asleep = (on == 0);
    IOLockUnlock(fDisplayLock);
    if (on && !r) pipeKick(0);
    return r ? (r == -ENODEV ? kIOReturnNotReady : kIOReturnError) : kIOReturnSuccess;
}

void ArcXe::hotplugHeads(arcxe_hotplug_head *heads)
{
    static_assert(ARCXE_HOTPLUG_HEADS == ARCXE_DISPLAY_HEADS, "hot-plug decides for every head");
    bzero(heads, sizeof(arcxe_hotplug_head) * ARCXE_HOTPLUG_HEADS);
    if (fHead[0].asleep) {
        heads[0].usable = 0;
        heads[0].lit = 1;
        heads[0].port = fHead[0].port;
    } else {
        heads[0].usable = fHead[0].inPlace && fHead[0].joined;
        heads[0].lit = heads[0].usable && !fHead[0].gone;
        heads[0].port = fHead[0].port;
    }
    for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) {
        if (fHead[h].asleep) {
            heads[h].usable = 0;
            heads[h].lit = 1;
            heads[h].port = fHead[h].port;
            continue;
        }
        heads[h].usable = fHeadFb[h] != nullptr && fHead[0].inPlace && fHead[0].joined && (!fHead[h].inPlace || fHead[h].joined);
        // (lit whether usable or not: a monitor lit by hand keeps its port from the other heads)
        heads[h].lit = fHead[h].inPlace && !fHead[h].gone;
        heads[h].port = fHead[h].port;
    }
}

// A head whose monitor went while it was macOS's last display (a ghost: dark, and its framebuffer still says
// "connected"), and another head that shows a monitor now: macOS is told that the ghost's display is disconnected.
// At every look, so that a framebuffer that does not take the word yet is asked again.
void ArcXe::hotplugGhosts()
{
    if (!fDisplayLock || fOS.stopping) return;
    for (uint32_t head = 0; head < ARCXE_DISPLAY_HEADS; head++) {
        arcxe_hotplug_head heads[ARCXE_HOTPLUG_HEADS];
        IOLockLock(fDisplayLock);
        hotplugHeads(heads);
        const bool tell = fHead[head].ghost && fHead[head].gone && !arcxe_hotplug_is_last(heads, head);
        IOLockUnlock(fDisplayLock);
        if (!tell) continue;
        IOService *fb = copyFramebufferOfHead(head);
        char note[200] = "";
        IOLockLock(fDisplayLock);
        DisplayHead &H = fHead[head];
        if (fb && H.ghost && H.gone) {
            ArcXeFBUnplugged u = {};
            u.version = ARCXEFB_HOTPLUG_VERSION;
            u.head = head;
            const OSSymbol *fn = OSSymbol::withCString(ARCXEFB_FN_UNPLUGGED);
            const IOReturn r = fn ? fb->callPlatformFunction(fn, false, &u, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
            OSSafeReleaseNULL(fn);
            if (r == kIOReturnSuccess) {
                H.ghost = false;
                snprintf(note, sizeof(note), "the %s monitor went while it was the last display macOS had; another is there "
                         "now, and macOS is told that this one is disconnected", headWord(head));
                snprintf(headStatus(head), sizeof(fDisplayStatus), "%s%sunplugged: dark", head ? headWord(head) : "",
                         head ? ": " : "");
                strlcpy(fHotplugLast, note, sizeof(fHotplugLast));
            }
        }
        IOLockUnlock(fDisplayLock);
        OSSafeReleaseNULL(fb);
        if (note[0]) {
            IOLog("ArcXe: hot-plug: %s\n", note);
            arcxe_trace_write(&fOS, "== display: hot-plug: %s", note);
        }
    }
}

// The sysctl's words: 0 "hotplug" (one look now), 1 "unplug" (the head's monitor is treated as unplugged: its
// port's pin is taken for low until "replug"), 2 "replug". The answer is an errno value.
int ArcXe::hotplugByHand(int what, uint32_t head)
{
    if (!fDisplayLock || fOS.stopping || head >= ARCXE_DISPLAY_HEADS) return ENXIO;
    if (!hotplugCapable()) return ENOTSUP;
    IOLockLock(fDisplayLock);
    int err = 0;
    if (what == 1) {
        const DisplayHead &H = fHead[head];
        if (!H.inPlace || !H.joined || H.gone) err = ENXIO;        // (no monitor macOS has on that head)
        else arcxe_hotplug_hold(&fHotplug, H.port);
    } else if (what == 2) {
        arcxe_hotplug_release(&fHotplug);
    }
    IOLockUnlock(fDisplayLock);
    if (err) return err;
    IOLog("ArcXe: hot-plug (sysctl): %s%s%s\n", what == 1 ? "the " : "", what == 1 ? headWord(head) : "",
          what == 1 ? " head's monitor is treated as unplugged" : what == 2 ? "no pin is held low any more" : "a look");
    hotplugLook(true);
    return 0;
}

// A head's monitor is gone (unplugged; or another one is on its port; or its link cannot be trained again): macOS
// is told through the head's framebuffer driver, and the head goes dark. The head's place in video memory, the
// display pipe's screen there and the framebuffer's hold on both stay as they are: the next monitor on this head
// is lit in the same memory. True when it was done.
bool ArcXe::hotplugGone(uint32_t head, const char *why)
{
    if (!fDisplayLock || fOS.stopping || head >= ARCXE_DISPLAY_HEADS) return false;
    IOService *fb = copyFramebufferOfHead(head);
    ArcXeDisplayState *st = (ArcXeDisplayState *)IOMalloc(sizeof(ArcXeDisplayState));
    char note[200] = "";
    bool done = false;
    if (st) bzero(st, sizeof(*st));
    IOLockLock(fDisplayLock);
    DisplayHead &H = fHead[head];
    if (fb && st && H.inPlace && H.joined && !H.gone) {
        // The last display macOS has is not taken from it (arcxe_hotplug.h): the head goes dark all the same,
        // and its framebuffer is told later, or never (hotplugGhosts, hotplugCome).
        arcxe_hotplug_head heads[ARCXE_HOTPLUG_HEADS];
        hotplugHeads(heads);
        const bool last = arcxe_hotplug_is_last(heads, head);
        IOReturn r = kIOReturnSuccess;
        if (!last) {
            ArcXeFBUnplugged u = {};
            u.version = ARCXEFB_HOTPLUG_VERSION;
            u.head = head;
            const OSSymbol *fn = OSSymbol::withCString(ARCXEFB_FN_UNPLUGGED);
            r = fn ? fb->callPlatformFunction(fn, false, &u, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
            OSSafeReleaseNULL(fn);
        }
        if (r == kIOReturnSuccess) {
            H.gone = true;
            H.ghost = last;
            coreEnter();
            if (fCoreUsed) {
                // (what the port has now: nothing, where the pin is low)
                arcxe_core_display_detect_port(fCore, H.port, nullptr);
                arcxe_core_display_head_off(fCore, head);
                arcxe_core_display_state(fCore, head, st);
            }
            coreLeave();
            fHotplugUnplugs++;
            done = true;
            snprintf(note, sizeof(note), "the %s monitor, on port %s, is gone (%s): its head is dark and %s",
                     headWord(head), arcxe_core_display_port_name(H.port), why, last ?
                     "macOS is not told: it is the last display it has" : "macOS is told that the display is disconnected");
            fHotplugGoneRefused &= ~(1u << head);
        } else {
            // Not taken (the framebuffer has the monitor's modes from ArcXe and has not made them macOS's yet:
            // up to five seconds after a WindowServer's start). Asked again at the next look, said once.
            arcxe_hotplug_read_again(&fHotplug, head);
            if (!(fHotplugGoneRefused & (1u << head))) {
                fHotplugGoneRefused |= 1u << head;
                fHotplugFailures++;
                snprintf(note, sizeof(note), "the %s monitor, on port %s, is gone (%s) and its framebuffer driver does not "
                         "take the word yet (%#x): said again at every look until it does", headWord(head),
                         arcxe_core_display_port_name(H.port), why, r);
            }
        }
        if (note[0]) {
            snprintf(headStatus(head), sizeof(fDisplayStatus), "%s%s%s", head ? headWord(head) : "", head ? ": " : "",
                     done ? (H.ghost ? "unplugged: dark (macOS keeps the display: its last)" : "unplugged: dark") :
                     "its monitor is gone and macOS could not be told yet");
            strlcpy(fHotplugLast, note, sizeof(fHotplugLast));
            displayReport(head, *st, note);
        }
    }
    IOLockUnlock(fDisplayLock);
    OSSafeReleaseNULL(fb);
    if (st) IOFree(st, sizeof(ArcXeDisplayState));
    if (note[0]) {
        IOLog("ArcXe: hot-plug: %s\n", note);
        arcxe_trace_write(&fOS, "== display: hot-plug: %s", note);
    }
    return done;
}

// A monitor on `port`, which no head shows, and a head that shows nothing: that head lights it and macOS is told.
// A further head when it never had a monitor (a boot with fewer monitors): as at boot (displayLightHead, then
// displayJoin, which puts its framebuffer online). A head that had one: in the place it has, at the mode that
// monitor had if it is the same monitor, else at the new one's preferred mode (the first of its list that fits
// the place if that one does not); black; then its framebuffer driver is given the monitor's modes and EDID in
// place of the ones it had (ARCXEFB_FN_REPLUGGED).
void ArcXe::hotplugCome(uint32_t head, uint32_t port)
{
    if (!fDisplayLock || fOS.stopping || head >= ARCXE_DISPLAY_HEADS || port >= ARCXE_DISPLAY_PORTS) return;
    struct Work { ArcXeDisplayState mon, st; ArcXeFBDisplay d; };
    Work *w = (Work *)IOMalloc(sizeof(Work));
    if (!w) return;
    bzero(w, sizeof(*w));
    IOService *fb = copyFramebufferOfHead(head);
    char note[200] = "";
    int found = -ENXIO, check = 0;
    uint64_t key = 0;
    bool first = false, lit = false;

    // What is on the port.
    IOLockLock(fDisplayLock);
    {
        DisplayHead &H = fHead[head];
        const bool wanted = fb && (head >= 1 && !H.inPlace ? true : H.inPlace && H.joined && H.gone);
        if (!wanted) {
            IOLockUnlock(fDisplayLock);
            OSSafeReleaseNULL(fb);
            IOFree(w, sizeof(Work));
            return;
        }
        first = head >= 1 && !H.inPlace;
        coreEnter();
        if (fCoreUsed) {
            found = arcxe_core_display_detect_port(fCore, port, nullptr);
            if (found == 1) {
                key = arcxe_core_display_monitor_key(fCore, port);
                arcxe_core_display_monitor(fCore, port, &w->mon);
            }
        }
        coreLeave();
        if (found != 1) {
            arcxe_hotplug_failed(&fHotplug, port);
            fHotplugFailures++;
            // (said once for as long as it stays plugged in: it is tried again every so often, for good)
            if (!(fHotplugSaid & (1u << port))) {
                fHotplugSaid |= 1u << port;
                snprintf(note, sizeof(note), "port %s: something is plugged in, and %s: not lit (tried again every so often)",
                         arcxe_core_display_port_name(port), found == 0 ? "it is no monitor with a readable EDID" :
                         "it does not answer yet");
                strlcpy(fHotplugLast, note, sizeof(fHotplugLast));
            }
        }
    }
    IOLockUnlock(fDisplayLock);

    if (found == 1 && first) {
        ArcXeDisplayRequest req = {};
        req.port = (int32_t)port;
        int err = displayLightHead(head, req, "hot-plug");
        // Its preferred mode does not fit the head's screen's memory, or is more than its output carries: the first
        // modes of its list that can be lit and fit, a few of them.
        unsigned tries = 0;
        for (uint32_t i = 0; (err == ENOSPC || err == EINVAL) && i < w->mon.nmodes && tries < 4; i++) {
            const ArcXeDisplayMode &m = w->mon.modes[i];
            if (!(m.flags & ARCXE_MODE_POSSIBLE) ||
                arcxe_core_display_fb_bytes(m.width, m.height, nullptr) > fPlaceEach) continue;
            req.modeIndex = i + 1;
            tries++;
            err = displayLightHead(head, req, "hot-plug");
        }
        // (lit and the check afterwards found a fault: its framebuffer is told all the same, as at boot)
        IOLockLock(fDisplayLock);
        const bool wasLit = fHead[head].inPlace;
        IOLockUnlock(fDisplayLock);
        if (wasLit) err = displayJoin(head, "hot-plug");
        IOLockLock(fDisplayLock);
        if (!err) {
            fHotplugPlugs++;
            lit = true;
            snprintf(note, sizeof(note), "a %s monitor, \"%s\" on port %s, was plugged in: lit on the %s head, and its "
                     "framebuffer goes online", headWord(head), w->mon.monitor, arcxe_core_display_port_name(port),
                     headWord(head));
        } else {
            // Lit and nobody to draw on it: dark again, so that the next try starts where this one did.
            if (wasLit && !fHead[head].joined) {
                coreEnter();
                if (fCoreUsed) arcxe_core_display_head_off(fCore, head);
                coreLeave();
                fHead[head].inPlace = false;
                snprintf(headStatus(head), sizeof(fDisplayStatus), "%s: dark: its framebuffer did not take the monitor",
                         headWord(head));
            }
            arcxe_hotplug_failed(&fHotplug, port);
            fHotplugFailures++;
            if (!(fHotplugSaid & (1u << port))) {
                fHotplugSaid |= 1u << port;
                snprintf(note, sizeof(note), "a %s monitor, \"%s\" on port %s, was plugged in and is not shown (error %d): "
                         "tried again every so often", headWord(head), w->mon.monitor, arcxe_core_display_port_name(port), err);
            }
        }
        if (note[0]) strlcpy(fHotplugLast, note, sizeof(fHotplugLast));
        const bool detach = !lit && wasLit && !fHead[head].inPlace;
        IOLockUnlock(fDisplayLock);
        if (detach) screenDetachHead(head);
    } else if (found == 1) {
        IOLockLock(fDisplayLock);
        DisplayHead &H = fHead[head];
        if (H.inPlace && H.joined && H.gone && H.ghost && key && key == H.monitorKey) {
            // macOS never lost this display (it was its last) and its monitor is back: the mode it had is set
            // again, in the same memory with the desktop in it, and macOS is told nothing.
            ArcXeDisplayRequest req = H.last;
            req.port = (int32_t)port;
            req.planeOff = 0;
            int r = -ENXIO;
            coreEnter();
            if (fCoreUsed) {
                r = arcxe_core_display_modeset(fCore, head, &req);
                if (r) r = arcxe_core_display_modeset(fCore, head, &req);
                if (!r) check = arcxe_core_display_check(fCore, head, 100);
                arcxe_core_display_state(fCore, head, &w->st);
            }
            coreLeave();
            if (!r && w->st.active) {
                H.gone = H.ghost = false;
                H.last = req;
                H.last.port = (int32_t)w->st.port;
                H.port = w->st.port;
                arcxe_hotplug_lit(&fHotplug, head, w->st.port);
                fHotplugSaid &= ~(1u << w->st.port);
                fHotplugPlugs++;
                lit = true;
                snprintf(note, sizeof(note), "the %s monitor, \"%s\", is back on port %s: lit again at %ux%u@%u.%03u; macOS "
                         "kept the display meanwhile and is told nothing%s", headWord(head), w->st.monitor,
                         arcxe_core_display_port_name(w->st.port), w->st.mode.width, w->st.mode.height,
                         w->st.mode.refreshMilliHz / 1000, w->st.mode.refreshMilliHz % 1000,
                         check ? " (the check afterwards found a fault)" : "");
                char lw[48];
                snprintf(headStatus(head), sizeof(fDisplayStatus), "%s%slit: port %s \"%s\" %ux%u@%u.%03u, "
                         "%s, frame %u, back%s", head ? headWord(head) : "", head ? ": " : "",
                         arcxe_core_display_port_name(w->st.port),
                         w->st.monitor, w->st.mode.width, w->st.mode.height, w->st.mode.refreshMilliHz / 1000,
                         w->st.mode.refreshMilliHz % 1000, linkWords(lw, sizeof(lw), w->st), w->st.frameCount,
                         check ? " (check failed)" : "");
            } else {
                arcxe_hotplug_failed(&fHotplug, port);
                fHotplugFailures++;
                if (!(fHotplugSaid & (1u << port)))
                    snprintf(note, sizeof(note), "\"%s\" is back on port %s and could not be lit on the %s head (error %d): "
                             "tried again every so often", w->mon.monitor, arcxe_core_display_port_name(port),
                             headWord(head), -r);
                fHotplugSaid |= 1u << port;
            }
            if (note[0]) {
                strlcpy(fHotplugLast, note, sizeof(fHotplugLast));
                displayReport(head, w->st, note);
            }
        } else if (H.inPlace && H.joined && H.gone) {
            const bool same = key && key == H.monitorKey;
            ArcXeDisplayRequest req = {};
            if (same) req = H.last;                         // (the mode macOS had on it)
            // (0.30.0: at the mode's own size. A scaled mode is macOS's to set again, once the framebuffer driver
            // has the monitor's modes anew and macOS has installed its scaled timings on them.)
            req.fbWidth = req.fbHeight = 0;
            req.port = (int32_t)port;
            req.fbFixed = 1;
            req.fbVramOffset = H.placeOffset;
            req.fbCapacity = H.placeCapacity;
            req.planeOff = 1;
            int r = -ENXIO;
            coreEnter();
            if (fCoreUsed) {
                r = arcxe_core_display_modeset(fCore, head, &req);
                // Not lit (another monitor's preferred mode may not fit the place, or be more than a link
                // carries): the first modes of its list that can be lit and fit, a few of them.
                unsigned tries = 0;
                for (uint32_t i = 0; r && i < w->mon.nmodes && tries < 4; i++) {
                    const ArcXeDisplayMode &m = w->mon.modes[i];
                    if (!(m.flags & ARCXE_MODE_POSSIBLE) ||
                        arcxe_core_display_fb_bytes(m.width, m.height, nullptr) > H.placeCapacity) continue;
                    ArcXeDisplayRequest alt = {};
                    alt.port = (int32_t)port;
                    alt.modeIndex = i + 1;
                    alt.fbFixed = 1;
                    alt.fbVramOffset = H.placeOffset;
                    alt.fbCapacity = H.placeCapacity;
                    alt.planeOff = 1;
                    tries++;
                    r = arcxe_core_display_modeset(fCore, head, &alt);
                    if (!r) req = alt;
                }
                arcxe_core_display_state(fCore, head, &w->st);
            }
            coreLeave();
            if (!r && w->st.active && !w->st.scaled && w->st.fbFixed) {
                const DisplayHead before = H;               // (as the framebuffer driver knows it, if it does not take this)
                H.placeWidth = w->st.fbWidth;
                H.placeHeight = w->st.fbHeight;
                H.placeRowBytes = w->st.fbRowBytes;
                H.last = req;
                H.last.port = (int32_t)w->st.port;
                H.last.planeOff = 0;
                H.port = w->st.port;
                // The pipe's screen and the AGDC object's answer for this framebuffer; black where the last
                // monitor's picture was; then the plane.
                screenGeometry(head, w->st.fbWidth, w->st.fbHeight, w->st.fbRowBytes);
                placeClear(head, (uint64_t)w->st.fbRowBytes * w->st.fbHeight);
                coreEnter();
                if (fCoreUsed) {
                    arcxe_core_display_plane_on(fCore, head);
                    check = arcxe_core_display_check(fCore, head, 100);
                    arcxe_core_display_state(fCore, head, &w->st);
                    w->d.edidBytes = arcxe_core_display_edid(fCore, w->st.port, w->d.edid, sizeof(w->d.edid));
                }
                coreLeave();
                fillFbDisplay(head, w->st, &w->d);
                const OSSymbol *fn = OSSymbol::withCString(ARCXEFB_FN_REPLUGGED);
                const IOReturn fr = fn ? fb->callPlatformFunction(fn, false, &w->d, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
                OSSafeReleaseNULL(fn);
                if (fr == kIOReturnSuccess) {
                    // (a ghost: its framebuffer was "connected" all along and takes the new monitor in place of
                    // the old as it took its first one: macOS reads the display anew)
                    H.gone = H.ghost = false;
                    H.monitorKey = key;
                    H.sequence = w->d.sequence;
                    fHotplugSaid &= ~(1u << w->st.port);
                    arcxe_hotplug_lit(&fHotplug, head, w->st.port);
                    fHotplugPlugs++;
                    lit = true;
                    snprintf(note, sizeof(note), "%s monitor, \"%s\" on port %s, was plugged in: lit on the %s head at %ux%u@"
                             "%u.%03u and macOS is told that a display is connected%s", same ? "the same" : "another",
                             w->st.monitor, arcxe_core_display_port_name(w->st.port), headWord(head),
                             w->st.mode.width, w->st.mode.height, w->st.mode.refreshMilliHz / 1000,
                             w->st.mode.refreshMilliHz % 1000, check ? " (the check afterwards found a fault)" : "");
                    char lw[48];
                    snprintf(headStatus(head), sizeof(fDisplayStatus), "%s%slit: port %s \"%s\" %ux%u@%u.%03u, "
                             "%s, frame %u, plugged in%s", head ? headWord(head) : "", head ? ": " : "",
                             arcxe_core_display_port_name(w->st.port), w->st.monitor, w->st.mode.width, w->st.mode.height,
                             w->st.mode.refreshMilliHz / 1000, w->st.mode.refreshMilliHz % 1000,
                             linkWords(lw, sizeof(lw), w->st), w->st.frameCount, check ? " (check failed)" : "");
                } else {
                    coreEnter();
                    if (fCoreUsed) {
                        arcxe_core_display_head_off(fCore, head);
                        arcxe_core_display_state(fCore, head, &w->st);
                    }
                    coreLeave();
                    // (the head, the pipe's screen and the AGDC object's answer as they were: what the framebuffer
                    // driver still has)
                    H = before;
                    screenGeometry(head, before.placeWidth, before.placeHeight, before.placeRowBytes);
                    if (!(fHotplugSaid & (1u << port)))
                        snprintf(note, sizeof(note), "a monitor on port %s was lit on the %s head and its framebuffer driver "
                                 "did not take it (%#x): dark again", arcxe_core_display_port_name(port),
                                 headWord(head), fr);
                }
            } else {
                if (!r) {                                   // (lit, and not as a framebuffer can have it)
                    coreEnter();
                    if (fCoreUsed) {
                        arcxe_core_display_head_off(fCore, head);
                        arcxe_core_display_state(fCore, head, &w->st);
                    }
                    coreLeave();
                }
                if (!(fHotplugSaid & (1u << port)))
                    snprintf(note, sizeof(note), "\"%s\" on port %s was plugged in and could not be lit on the %s head (error "
                             "%d): tried again every so often", w->mon.monitor, arcxe_core_display_port_name(port),
                             headWord(head), -r);
            }
            if (!lit) {
                arcxe_hotplug_failed(&fHotplug, port);
                fHotplugFailures++;
                fHotplugSaid |= 1u << port;
            }
            if (note[0]) {
                strlcpy(fHotplugLast, note, sizeof(fHotplugLast));
                displayReport(head, w->st, note);
            }
        }
        IOLockUnlock(fDisplayLock);
    }
    OSSafeReleaseNULL(fb);
    IOFree(w, sizeof(Work));
    if (note[0]) {
        IOLog("ArcXe: hot-plug: %s\n", note);
        arcxe_trace_write(&fOS, "== display: hot-plug: %s", note);
    }
}

// The pin of a head's monitor was away for a moment and is back: the port is read anew. The same monitor: its link
// is checked, and trained anew if the monitor says it lost it. Another monitor, or one that has stopped answering:
// the head's monitor is gone (what is there now comes at a later look). One that does not answer yet is read
// again at the next look.
void ArcXe::hotplugRead(uint32_t head)
{
    if (!fDisplayLock || fOS.stopping || head >= ARCXE_DISPLAY_HEADS) return;
    int found = -ENXIO, link = 0;
    uint64_t key = 0, had = 0;
    bool valid = false, dark = false;
    IOLockLock(fDisplayLock);
    DisplayHead &H = fHead[head];
    if (H.inPlace && H.joined && !H.gone) {
        valid = true;
        had = H.monitorKey;
        coreEnter();
        if (fCoreUsed) {
            // (dark in the core while macOS has the display: a link that did not train again, and a framebuffer
            // that would not hear of it then)
            dark = !(arcxe_core_display_heads_lit(fCore) & (1u << head));
            if (!dark) {
                found = arcxe_core_display_detect_port(fCore, H.port, nullptr);
                key = arcxe_core_display_monitor_key(fCore, H.port);
                if (found == 1 && key == had) link = arcxe_core_display_link_check(fCore, head);
            }
        }
        coreLeave();
        fHotplugReads++;
        // (not answering yet, or the look itself failed: once more at the next look)
        if (!dark && found < 0 && found != -ENXIO) arcxe_hotplug_read_again(&fHotplug, head);
    }
    IOLockUnlock(fDisplayLock);
    if (!valid) return;
    if (dark) hotplugGone(head, "its head is dark");
    else if (found < 0) return;
    else if (found != 1) hotplugGone(head, "its monitor does not answer any more");
    else if (key != had) hotplugGone(head, "another monitor is on its port");
    else if (link == -EIO) hotplugRelight(head, "its pin was away for a moment and the monitor reports the link lost");
}

// A short pulse: the monitor asks to be looked at. Its link is trained anew if it says it lost it.
void ArcXe::hotplugLink(uint32_t head)
{
    if (!fDisplayLock || fOS.stopping || head >= ARCXE_DISPLAY_HEADS) return;
    int link = 0;
    IOLockLock(fDisplayLock);
    const DisplayHead &H = fHead[head];
    if (H.inPlace && H.joined && !H.gone) {
        coreEnter();
        if (fCoreUsed) link = arcxe_core_display_link_check(fCore, head);
        coreLeave();
        fHotplugLinkChecks++;
    }
    IOLockUnlock(fDisplayLock);
    if (link == -EIO) hotplugRelight(head, "the monitor asked to be looked at and reports the link lost");
}

// The mode a head has, set again: what trains its link anew. The framebuffer is the same memory with the same
// picture in it, and macOS is told nothing: to it the display never went. A head whose link does not train again is
// gone. Not more often than arcxe_hotplug_may_relight allows.
void ArcXe::hotplugRelight(uint32_t head, const char *why)
{
    if (!fDisplayLock || fOS.stopping || head >= ARCXE_DISPLAY_HEADS) return;
    char note[200] = "";
    int r = 0, check = 0;
    bool tried = false;
    IOLockLock(fDisplayLock);
    DisplayHead &H = fHead[head];
    if (H.inPlace && H.joined && !H.gone) {
        const bool refusedBefore = fHotplug.refused[head] != 0;
        if (!arcxe_hotplug_may_relight(&fHotplug, head)) {
            if (!refusedBefore)             // (said once; looked at again when half a minute has passed)
                snprintf(note, sizeof(note), "the %s monitor: %s; its link was trained anew %u times lately: left as it is "
                         "for half a minute", headWord(head), why, ARCXE_HOTPLUG_RELIGHT_BURST);
        } else {
            tried = true;
            coreEnter();
            if (fCoreUsed) {
                r = arcxe_core_display_modeset(fCore, head, &H.last);
                if (r) r = arcxe_core_display_modeset(fCore, head, &H.last);
                if (!r) check = arcxe_core_display_check(fCore, head, 100);
            } else {
                r = -ENXIO;
            }
            coreLeave();
            if (!r) {
                fHotplugRelights++;
                snprintf(note, sizeof(note), "the %s monitor: %s; its mode was set again and the link trained anew%s",
                         headWord(head), why, check ? " (the check afterwards found a fault)" : "");
            }
        }
        if (note[0]) strlcpy(fHotplugLast, note, sizeof(fHotplugLast));
    }
    IOLockUnlock(fDisplayLock);
    if (note[0]) {
        IOLog("ArcXe: hot-plug: %s\n", note);
        arcxe_trace_write(&fOS, "== display: hot-plug: %s", note);
    }
    if (tried && r) hotplugGone(head, "its link could not be trained again");
}

// `ioreg -r -c ArcXe -d 1`: ArcXeHotplug says whether the pins are looked at, what they said last and what was done.
void ArcXe::hotplugReport()
{
    if (!fDisplayLock) return;
    IOLockLock(fDisplayLock);
    const arcxe_hotplug hp = fHotplug;
    const ArcXeHotplugPins pins = fHotplugPins;
    const bool on = fHotplugOn, cfg = fHotplugCfg;
    const uint32_t longLooks = fHotplugLongLooks, shortLooks = fHotplugShortLooks, unplugs = fHotplugUnplugs;
    const uint32_t plugs = fHotplugPlugs, reads = fHotplugReads, links = fHotplugLinkChecks, relights = fHotplugRelights;
    const uint32_t failures = fHotplugFailures;
    char last[sizeof(fHotplugLast)];
    strlcpy(last, fHotplugLast, sizeof(last));
    IOLockUnlock(fDisplayLock);
    OSDictionary *d = OSDictionary::withCapacity(20);
    if (!d) return;
    auto ports = [&](const char *key, uint32_t mask) {
        char words[32] = "";
        for (uint32_t p = 0; p < ARCXE_DISPLAY_PORTS; p++) {
            if (!(mask & (1u << p))) continue;
            if (words[0]) strlcat(words, " ", sizeof(words));
            strlcat(words, arcxe_core_display_port_name(p), sizeof(words));
        }
        setString(d, key, words[0] ? words : "none");
    };
    d->setObject("Config", cfg ? kOSBooleanTrue : kOSBooleanFalse);
    d->setObject("Watching", on ? kOSBooleanTrue : kOSBooleanFalse);
    setNumber(d, "LookMilliseconds", ARCXE_HOTPLUG_LOOK_MS, 32);
    setNumber(d, "Looks", hp.looks, 32);
    ports("PinsUp", pins.live);
    // (0.30.0: what of that the pins themselves say, and the HDMI ports whose pin is down while their monitor answers
    // on the DDC pins, which is how such a monitor is seen to come and go)
    ports("PinsThemselves", pins.pins);
    ports("FoundOverDDC", pins.ddc);
    ports("HeldLowByHand", hp.held);
    setNumber(d, "ControlDDI", pins.controlDdi, 32);
    setNumber(d, "ControlTC", pins.controlTc, 32);
    setNumber(d, "LooksWithALongPulse", longLooks, 32);
    setNumber(d, "LooksWithAShortPulse", shortLooks, 32);
    setNumber(d, "Unplugged", unplugs, 32);
    setNumber(d, "PluggedIn", plugs, 32);
    setNumber(d, "ReadAnew", reads, 32);
    setNumber(d, "LinkChecks", links, 32);
    setNumber(d, "LinksTrainedAnew", relights, 32);
    setNumber(d, "Failures", failures, 32);
    if (last[0]) setString(d, "Last", last);
    setProperty("ArcXeHotplug", d);
    d->release();
}

void ArcXe::displayStatus(char *out, size_t cap)
{
    if (!fDisplayLock || !cap) return;
    hotplugReport();                        // (the looks are counted in memory: the registry has them when asked)
    IOLockLock(fDisplayLock);
    strlcpy(out, fDisplayStatus[0] ? fDisplayStatus : "off", cap);
    for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) {
        if (!fDisplayStatusH[h][0]) continue;
        strlcat(out, "; ", cap);
        strlcat(out, fDisplayStatusH[h], cap);
    }
    IOLockUnlock(fDisplayLock);
}

static bool arcxe_parse_uint(const char **p, uint32_t *out)
{
    const char *s = *p;
    uint64_t v = 0;
    if (*s < '0' || *s > '9') return false;
    while (*s >= '0' && *s <= '9' && v < 100000000ull) v = v * 10 + (uint64_t)(*s++ - '0');
    *p = s;
    *out = (uint32_t)v;
    return true;
}

// "<w>x<h>" with an optional "@<hz>"
static bool arcxe_parse_size(const char *s, uint32_t *w, uint32_t *h, uint32_t *hz)
{
    if (!arcxe_parse_uint(&s, w) || (*s != 'x' && *s != 'X')) return false;
    s++;
    if (!arcxe_parse_uint(&s, h)) return false;
    if (*s == '@') {
        s++;
        if (!hz || !arcxe_parse_uint(&s, hz)) return false;
    }
    return *s == 0 && *w && *h;
}

// What the sysctl was told. The answer is an errno value.
int ArcXe::displayRequest(const char *text)
{
    if (!fDisplayLock || fOS.stopping) return ENXIO;
    if (fAsleep) return EBUSY;                                  // a sleep or a wake is in progress
    if (fThread == 1) return EBUSY;                             // a bring-up is running
    ArcXeDisplayRequest req = {};
    req.port = -1;
    bool on = false, off = false, detect = false, checkOnly = false, takeover = false, mirror = false, modes = false;
    int force = -1;                         // "force" (1) / "unforce" (0): a port's pin taken as up, or not
    int hotplugWord = -1;                   // 0: one look now; 1: "unplug"; 2: "replug"
    uint32_t head = 0, hotplugWords = 0;
    char buf[160];
    strlcpy(buf, text ? text : "", sizeof(buf));
    for (char *word = buf; *word; ) {
        while (*word == ' ' || *word == ',' || *word == '\n' || *word == '\t') word++;
        char *end = word;
        while (*end && *end != ' ' && *end != ',' && *end != '\n' && *end != '\t') end++;
        const bool last = *end == 0;
        *end = 0;
        uint32_t a = 0, b = 0, c = 0;
        const char *value = word;
        if (!*word) { }
        else if (!strcmp(word, "on") || !strcmp(word, "preferred")) on = true;
        else if (!strcmp(word, "off")) off = true;
        else if (!strcmp(word, "detect")) detect = true;
        else if (!strcmp(word, "check")) checkOnly = true;
        else if (!strcmp(word, "takeover")) takeover = true;
        else if (!strcmp(word, "mirror")) { mirror = true; on = true; }
        else if (!strcmp(word, "modes")) modes = true;
        else if (!strcmp(word, "hotplug")) { hotplugWord = 0; hotplugWords++; }
        else if (!strcmp(word, "unplug")) { hotplugWord = 1; hotplugWords++; }
        else if (!strcmp(word, "replug")) { hotplugWord = 2; hotplugWords++; }
        else if (!strcmp(word, "second")) head = 1;
        else if (!strcmp(word, "third")) head = 2;
        else if (!strcmp(word, "fourth")) head = 3;
        else if (!strcmp(word, "force")) force = 1;
        else if (!strcmp(word, "unforce")) force = 0;
        else if (!strncmp(word, "head=", 5)) { value = word + 5; if (!arcxe_parse_uint(&value, &a) || *value || a >= ARCXE_DISPLAY_HEADS) return EINVAL; head = a; }
        else if (!strncmp(word, "port=", 5)) {
            int found = -1;
            for (uint32_t p = 0; p < ARCXE_DISPLAY_PORTS; p++)
                if (!strcmp(word + 5, arcxe_core_display_port_name(p))) found = (int)p;
            if (found < 0) return EINVAL;
            req.port = found;
        }
        else if (!strncmp(word, "bpc=", 4)) { value = word + 4; if (!arcxe_parse_uint(&value, &a) || *value || (a != 8 && a != 10)) return EINVAL; req.bpc = a; }
        else if (!strncmp(word, "lanes=", 6)) { value = word + 6; if (!arcxe_parse_uint(&value, &a) || *value || (a != 1 && a != 2 && a != 4)) return EINVAL; req.maxLanes = a; }
        else if (!strncmp(word, "rate=", 5)) { value = word + 5; if (!arcxe_parse_uint(&value, &a) || *value) return EINVAL; req.maxRate = a; }
        else if (!strncmp(word, "level=", 6)) { value = word + 6; if (!arcxe_parse_uint(&value, &a) || *value || a > 9) return EINVAL; req.hdmiLevel = a + 1; }
        else if (!strcmp(word, "dvi")) req.hdmiDvi = 1;
        else if (!strncmp(word, "fb=", 3)) { if (!arcxe_parse_size(word + 3, &a, &b, nullptr)) return EINVAL; req.fbWidth = a; req.fbHeight = b; }
        else if (arcxe_parse_size(word, &a, &b, &c)) { req.width = a; req.height = b; req.refreshHz = c; on = true; }
        else return EINVAL;
        if (last) break;
        word = end + 1;
    }
    // hot-plug by hand: a look now, or a head's monitor treated as unplugged until "replug"
    if (hotplugWords) {
        if (hotplugWords != 1 || on || off || detect || checkOnly || takeover || mirror || modes) return EINVAL;
        return hotplugByHand(hotplugWord, head);
    }
    // "force port=X" / "unforce port=X": that port's pin taken as up whatever it says, or not any more; then that
    // one port is read anew. "detect port=X": that one port read anew. Neither for a port a head shows (its
    // framebuffer driver knows its monitor's modes by their numbers).
    if ((force >= 0 || detect) && req.port >= 0) {
        if (on || off || checkOnly || takeover || mirror || modes || (force >= 0 && detect)) return EINVAL;
        int found = -ENXIO;
        uint32_t forced = 0, changes = 0;
        IOLockLock(fDisplayLock);
        bool shown = false;
        for (uint32_t h = 0; h < ARCXE_DISPLAY_HEADS; h++) shown |= fHead[h].inPlace && fHead[h].port == (uint32_t)req.port;
        coreEnter();
        if (fCoreUsed && !shown) {
            if (force >= 0) forced = arcxe_core_display_force_port(fCore, (uint32_t)req.port, force);
            ArcXeDisplayState st0 = {};
            arcxe_core_display_state(fCore, 0, &st0);
            if (st0.ready) found = arcxe_core_display_detect_port(fCore, (uint32_t)req.port, &changes);
        }
        coreLeave();
        IOLockUnlock(fDisplayLock);
        if (shown) return EBUSY;
        IOLog("ArcXe: display (sysctl): port %s %sread anew: %s (forced ports %#x, changes %u)\n",
              arcxe_core_display_port_name((uint32_t)req.port), force == 1 ? "forced on and " : force == 0 ? "back to its pin and " : "",
              found == 1 ? "a monitor that can be lit" : found == 0 ? "nothing that can be lit" : "not read", forced, changes);
        arcxe_trace_write(&fOS, "== display (sysctl): port %s %sread anew: %s (error %d)", arcxe_core_display_port_name((uint32_t)req.port),
                          force == 1 ? "forced on and " : force == 0 ? "back to its pin and " : "",
                          found == 1 ? "a monitor that can be lit" : found == 0 ? "nothing that can be lit" : "not read",
                          found < 0 ? -found : 0);
        return found < 0 ? (found == -ENXIO ? ENXIO : EIO) : 0;
    }
    if (force >= 0) return EINVAL;
    // "modes" alone: what is lit in a head's place already is given to that head's framebuffer driver
    if (modes && !on && !off && !detect && !checkOnly && !mirror) return displayJoin(head, "sysctl");
    if (off + detect + checkOnly + on != 1 || (modes && (!on || mirror))) return EINVAL;
    // A further head: a second (pipe C), third (pipe D) or fourth (pipe B) monitor beside the first. No take-over (the first
    // head's), no mirror; and a framebuffer of another size than the mode ("fb=", scaled by the pipe) only where no
    // framebuffer driver has the head: a screen macOS has gets its scaled modes from macOS (0.30.0).
    if (head >= 1 && (takeover || mirror || detect)) return EINVAL;
    if (head >= 1 && (req.fbWidth || req.fbHeight) && (fHeadFb[head] || modes)) return EINVAL;
    if (on && head >= 1) {
        const int lit = displayLightHead(head, req, "sysctl");
        return lit || !modes ? lit : displayJoin(head, "sysctl");
    }
    if (on) {
        const int lit = displayLight(req, takeover, mirror, "sysctl");
        return lit || !modes ? lit : displayJoin(0, "sysctl");
    }
    {
        // The desktop is on what is lit in a head's place: it is not switched off from here ("off" alone is every
        // head). And once a framebuffer has a monitor's modes by their numbers, the list is not read anew under it.
        IOLockLock(fDisplayLock);
        const bool inPlace0 = fHead[0].inPlace, joined = anyJoined(), joinedHead = fHead[head].joined;
        bool joinedExtra = false;
        for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) joinedExtra |= fHead[h].joined;
        IOLockUnlock(fDisplayLock);
        if ((off && head == 0 && (inPlace0 || joinedExtra)) || (off && head >= 1 && joinedHead) || (detect && joined))
            return EBUSY;
    }

    ArcXeDisplayState st = {};
    char note[120] = "";
    int err = 0;
    IOLockLock(fDisplayLock);
    if (off && head == 0) displayUnmap();
    coreEnter();
    if (!fCoreUsed) {
        err = ENXIO;
    } else if (off && head >= 1) {
        arcxe_core_display_head_off(fCore, head);
        strlcpy(note, "switched off through the sysctl", sizeof(note));
    } else if (off) {
        arcxe_core_display_off(fCore);
        strlcpy(note, "switched off through the sysctl", sizeof(note));
    } else if (detect) {
        const int found = arcxe_core_display_up(fCore);
        if (found < 0) { err = found == -ENODEV ? ENODEV : EIO; snprintf(note, sizeof(note), "the display engine did not come up (error %d)", -found); }
        else snprintf(note, sizeof(note), "%d monitor(s) found", found);
    } else {
        const int r = arcxe_core_display_check(fCore, head, 500);
        if (r) { err = r == -ENODEV ? ENODEV : EIO; snprintf(note, sizeof(note), "the check found a fault (error %d): see the log", -r); }
        else strlcpy(note, "checked: frames counted, no underrun, the monitor has the stream", sizeof(note));
        if (head == 0) mirrorCompare();
    }
    if (fCoreUsed) arcxe_core_display_state(fCore, head, &st);
    coreLeave();
    if (off) {
        // ("off" alone is every head. What went dark is nobody's place any more; the video memory of a further
        // head's place stays the core's until the display engine is given up.)
        for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) {
            if (head && h != head) continue;
            fHead[h].inPlace = false;
            fDisplayStatusH[h][0] = 0;
        }
        if (head == 0) fHead[0].inPlace = false;
    }
    char *status = headStatus(head);
    char lw[48];
    if (st.active)
        snprintf(status, sizeof(fDisplayStatus), "%s%slit: port %s \"%s\" %ux%u@%u.%03u, %s, frame %u%s%s",
                 head ? headWord(head) : "", head ? ": " : "", arcxe_core_display_port_name(st.port), st.monitor,
                 st.mode.width, st.mode.height, st.mode.refreshMilliHz / 1000, st.mode.refreshMilliHz % 1000,
                 linkWords(lw, sizeof(lw), st), st.frameCount,
                 head == 1 ? ", on pipe C" : head == 2 ? ", on pipe D" : head == 3 ? ", on pipe B" : "", err ? " (check failed)" : "");
    else if (head)
        snprintf(status, sizeof(fDisplayStatus), "%s: dark%s%s", headWord(head), note[0] ? ": " : "", note);
    else
        snprintf(status, sizeof(fDisplayStatus), "%s%s%s", st.ready ? "dark" : "off", note[0] ? ": " : "", note);
    if (!err || st.ready) displayReport(head, st, note);
    if (off && head == 0 && fCoreUsed) {
        // (every head went dark with the first: the further ones' reports say so too)
        for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) {
            ArcXeDisplayState sth = {};
            coreEnter();
            if (fCoreUsed) arcxe_core_display_state(fCore, h, &sth);
            coreLeave();
            displayReport(h, sth, note);
        }
    }
    IOLockUnlock(fDisplayLock);
    if (off) {
        for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++)
            if (!head || h == head) screenDetachHead(h);
    }
    IOLog("ArcXe: display (sysctl %s%s%s%s): %s\n", off ? "off" : detect ? "detect" : "check", head ? ", " : "",
          head ? headWord(head) : "", head ? " head" : "", status);
    return err;
}

// --- the service Metal looks for (arcxe_metal.h) ---------------------------------------------------------------------

const arcxe_metal_ops ArcXe::sMetalOps = {
    &ArcXe::metalOpPublish, &ArcXe::metalOpWithdraw, &ArcXe::metalOpTimerArm, &ArcXe::metalOpTimerCancel,
};

int ArcXe::metalOpPublish(void *ctx)
{
    ArcXe *me = (ArcXe *)ctx;
    arcxe_metal_service svc;
    arcxe_metal_describe(&svc);
    // Without the timer nothing would take the service away again: then it is not made. Nor while the last one
    // is still being terminated.
    if (!me->fMetalCall || me->fAccel || me->fAccelGoing) return EBUSY;
    // The classes are what arcxe_metal.h says they are, and the object holds the running kernel's IOAccelerator.
    const OSMetaClass *cls = ArcXeAccelerator::metaClass, *above = cls ? cls->getSuperClass() : nullptr;
    if (!cls || !above || strcmp(cls->getClassName(), svc.class_name) || strcmp(above->getClassName(), svc.super_name) ||
        strcmp(me->getMetaClass()->getClassName(), svc.parent_class) || above->getClassSize() > sizeof(ArcXeAccelerator)) {
        IOLog("ArcXe: the accelerator service's classes are not as expected (%s is %u bytes here): not published\n",
              above ? above->getClassName() : "?", above ? above->getClassSize() : 0);
        return EINVAL;
    }
    ArcXeAccelerator *a = OSTypeAlloc(ArcXeAccelerator);
    if (!a) return ENOMEM;
    if (!a->init()) { a->release(); return ENOMEM; }
    for (unsigned i = 0; i < 2; i++) a->setProperty(svc.keys[i], svc.values[i]);
    a->setProperty("ArcXeVersion", ARCXE_VERSION);
    a->fOwner = me;
    if (!a->attach(me)) { a->release(); return EIO; }
    a->registerService(kIOServiceSynchronous);
    me->fAccel = a;
    return 0;
}

// Called under fMetalLock: only takes the object out of fAccel. reapWithdrawn() terminates it after the lock.
void ArcXe::metalOpWithdraw(void *ctx)
{
    ArcXe *me = (ArcXe *)ctx;
    ArcXeAccelerator *a = me->fAccel;
    me->fAccel = nullptr;
    if (!a) return;
    if (me->fAccelGoing) {                      // (cannot happen: publish refuses while one is going)
        IOLog("ArcXe: an accelerator withdrawn while another was still going: terminated asynchronously\n");
        a->terminate(kIOServiceRequired);
        a->release();
        return;
    }
    me->fAccelGoing = a;
}

// Terminates what the withdrawals took out, with no lock of this driver held. Synchronous: when it returns the
// objects are out of the registry and every client of theirs has been stopped. Never called from a client's own
// call (a synchronous termination waits for the clients' calls to return), only from the sysctls, the timers,
// the pipe's worker, a bring-up and the driver's stop.
void ArcXe::reapWithdrawn()
{
    ArcXeGraphicsDeviceControl *d = nullptr;
    ArcXeAccelerator *a = nullptr;
    if (fPipeLock) {
        IOLockLock(fPipeLock);
        d = fAgdcGoing;
        fAgdcGoing = nullptr;
        IOLockUnlock(fPipeLock);
    }
    if (d) {
        d->terminate(kIOServiceRequired | kIOServiceSynchronous);
        d->release();
    }
    if (fMetalLock) {
        IOLockLock(fMetalLock);
        a = fAccelGoing;
        fAccelGoing = nullptr;
        IOLockUnlock(fMetalLock);
    }
    if (a) {
        a->terminate(kIOServiceRequired | kIOServiceSynchronous);
        a->release();
    }
}

void ArcXe::metalOpTimerArm(void *ctx, uint64_t when_us)
{
    ArcXe *me = (ArcXe *)ctx;
    if (!me->fMetalCall) return;
    const uint64_t now = xe_os_time_us();
    const uint64_t ms = when_us > now ? (when_us - now + 999) / 1000 : 1;
    AbsoluteTime deadline;
    clock_interval_to_deadline((uint32_t)ms, kMillisecondScale, &deadline);
    thread_call_cancel(me->fMetalCall);
    thread_call_enter_delayed(me->fMetalCall, deadline);
}

void ArcXe::metalOpTimerCancel(void *ctx)
{
    ArcXe *me = (ArcXe *)ctx;
    if (me->fMetalCall) thread_call_cancel(me->fMetalCall);
}

void ArcXe::metalTimerEntry(thread_call_param_t p0, thread_call_param_t)
{
    ArcXe *me = (ArcXe *)p0;
    IOLockLock(me->fMetalLock);
    const int was = me->fMetal.published;
    arcxe_metal_timer(&me->fMetal, &sMetalOps, me, xe_os_time_us());
    const bool gone = was && !me->fMetal.published;
    IOLockUnlock(me->fMetalLock);
    if (!gone) return;
    me->reapWithdrawn();
    IOLog("ArcXe: the accelerator service's time is up: taken away\n");
    if (!me->fOS.stopping) {
        arcxe_trace_write(&me->fOS, "== metal: time is up, the accelerator service is taken away");
        me->metalReport();
    }
}

// The service goes and nothing allows a new one until a bring-up says so. Not from a client's own call.
void ArcXe::metalReset(const char *why)
{
    if (!fMetalLock) return;
    IOLockLock(fMetalLock);
    const int was = fMetal.published;
    arcxe_metal_reset(&fMetal, &sMetalOps, this);
    IOLockUnlock(fMetalLock);
    reapWithdrawn();
    metalReport();
    if (!was) return;
    IOLog("ArcXe: the accelerator service is taken away (%s)\n", why);
    if (!fOS.stopping) arcxe_trace_write(&fOS, "== metal: the accelerator service is taken away (%s)", why);
}

// A boot session ends: nobody is admitted any more, then the AGDC object, the framebuffer's mapping and the pipe's
// permission go (the next WindowServer must find no map), then the accelerator with every client of it. Safe to
// call when there is no session. Not from a client's own call (the pipe's worker does it for a dead WindowServer).
void ArcXe::bootWithdraw(const char *why)
{
    bool ended = false;
    if (fBootLock) {
        IOLockLock(fBootLock);
        ended = arcxe_boot_end(&fBoot) != 0;
        IOLockUnlock(fBootLock);
    }
    // (fBootRehearsal stays as it was until the next session starts: a session that is over admits nobody, and
    // the name it would have bound is only reported)
    pipeReset(why);
    metalReset(why);
    bootReport();
    if (!ended) return;
    IOLog("ArcXe: the boot session is over (%s)\n", why);
    if (!fOS.stopping) arcxe_trace_write(&fOS, "== boot: the session is over (%s)", why);
}

uint32_t ArcXe::metalSecondsLeft()
{
    if (!fMetalLock) return 0;
    IOLockLock(fMetalLock);
    const uint32_t left = arcxe_metal_seconds_left(&fMetal, xe_os_time_us());
    IOLockUnlock(fMetalLock);
    return left;
}

// What the sysctl asks for. The answer is an errno value.
int ArcXe::metalRequest(uint32_t seconds)
{
    if (!fMetalLock || fOS.stopping) return ENXIO;
    if (seconds && fThread == 1) return EBUSY;      // a bring-up is running: it took the service away and decides anew
    IOLockLock(fMetalLock);
    const bool bootService = fMetal.published && fMetal.persistent;
    IOLockUnlock(fMetalLock);
    if (!seconds && bootService) {
        // the boot session's service: the whole session goes, the AGDC object before the accelerator
        bootWithdraw("asked through debug.arcxe_metal=0");
        return 0;
    }
    IOLockLock(fMetalLock);
    const int was = fMetal.published;
    const arcxe_metal_result r = arcxe_metal_request(&fMetal, &sMetalOps, this, seconds, xe_os_time_us());
    const int is = fMetal.published;
    IOLockUnlock(fMetalLock);
    reapWithdrawn();
    static const char *const why[] = {
        "", "the config of the last bring-up has no metal=1", "the last bring-up was not asked for by hand",
        "the device is not serving processes", "too long", "the registry did not take the service",
    };
    if (r != ARCXE_METAL_OK) {
        IOLog("ArcXe: no accelerator service: %s\n", why[r]);
        arcxe_trace_write(&fOS, "== metal: asked for %u s, refused: %s", seconds, why[r]);
    } else if (seconds) {
        IOLog("ArcXe: the accelerator service is %s for %u s: Metal finds " ARCXE_METAL_PLUGIN "\n",
              was ? "kept" : "published", seconds);
        arcxe_trace_write(&fOS, "== metal: the accelerator service is %s for %u s", was ? "kept" : "published", seconds);
    } else if (was && !is) {
        IOLog("ArcXe: the accelerator service is taken away (asked)\n");
        arcxe_trace_write(&fOS, "== metal: the accelerator service is taken away (asked)");
    }
    metalReport();
    switch (r) {
    case ARCXE_METAL_OK:            return 0;
    case ARCXE_METAL_NOT_ALLOWED:
    case ARCXE_METAL_BOOT_RUN:      return EPERM;
    case ARCXE_METAL_NOT_SERVING:   return ENXIO;
    case ARCXE_METAL_TOO_LONG:      return EINVAL;
    default:                        return EIO;
    }
}

// `ioreg -r -c ArcXe`: ArcXeMetal says whether the service may be published, whether it is, and what has happened.
void ArcXe::metalReport()
{
    if (!fMetalLock) return;
    IOLockLock(fMetalLock);
    const arcxe_metal m = fMetal;
    const uint32_t left = arcxe_metal_seconds_left(&fMetal, xe_os_time_us());
    IOLockUnlock(fMetalLock);
    IOLockLock(fMetalLock);
    const bool object = fAccel != nullptr, going = fAccelGoing != nullptr;
    IOLockUnlock(fMetalLock);
    if (OSDictionary *d = OSDictionary::withCapacity(16)) {
        d->setObject("ConfigAllows", m.config ? kOSBooleanTrue : kOSBooleanFalse);
        d->setObject("RunByHand", m.manual ? kOSBooleanTrue : kOSBooleanFalse);
        d->setObject("Serving", m.serving ? kOSBooleanTrue : kOSBooleanFalse);
        d->setObject("Published", m.published ? kOSBooleanTrue : kOSBooleanFalse);
        d->setObject("Persistent", m.persistent ? kOSBooleanTrue : kOSBooleanFalse);
        d->setObject("Object", object ? kOSBooleanTrue : kOSBooleanFalse);          // fAccel, as the driver holds it
        d->setObject("Terminating", going ? kOSBooleanTrue : kOSBooleanFalse);
        setNumber(d, "SecondsLeftWhenReported", left, 32);
        setNumber(d, "Publishes", m.publishes, 32);
        setNumber(d, "Withdrawals", m.withdrawals, 32);
        setNumber(d, "Expiries", m.expiries, 32);
        setNumber(d, "Refused", m.refused, 32);
        setNumber(d, "Failed", m.failed, 32);
        setString(d, "Plugin", ARCXE_METAL_PLUGIN);
        setProperty("ArcXeMetal", d);
        d->release();
    }
}

// --- the display pipe (arcxe_pipe.h) ---------------------------------------------------------------------------------

const arcxe_metal_ops ArcXe::sAgdcOps = {
    &ArcXe::agdcOpPublish, &ArcXe::agdcOpWithdraw, &ArcXe::agdcOpTimerArm, &ArcXe::agdcOpTimerCancel,
};

// Makes the AGDC object. Called under fPipeLock. Nothing is called on the card or on its framebuffer: the mode is
// what the last bring-up read from the display engine's registers, and the framebuffer is only found and held.
int ArcXe::agdcOpPublish(void *ctx)
{
    ArcXe *me = (ArcXe *)ctx;
    me->fAgdcWhyNot[0] = 0;
    // Without the timer nothing would take the object away again: then it is not made. Nor while the last one is
    // still being terminated.
    if (!me->fAgdcCall || me->fAgdc || me->fAgdcGoing) return EBUSY;
    // The class the running kernel has must be the one arcxe_agdc_class.h describes, slot for slot.
    const char *why = arcxe_agdc_class_check();
    if (!why && ArcXeGraphicsDeviceControl::metaClass->getSuperClass() != AppleGraphicsDeviceControl::metaClass)
        why = "the subclass does not sit on the class";
    if (why) {
        me->fAgdcClassRefusals++;
        strlcpy(me->fAgdcWhyNot, why, sizeof(me->fAgdcWhyNot));
        IOLog("ArcXe: AppleGraphicsDeviceControl is not the class this driver knows (%s): no AGDC object\n", why);
        return EINVAL;
    }
    // The card's framebuffer: the one service directly under the card's PCI device that is an IOFramebuffer. And,
    // where ArcXeFB was asked for them, the further monitors' (each says which it is: ARCXEFB_PROP_HEAD), which are
    // not counted as the card's: framebuffers 1 and 2 of the list, in their heads' order.
    IOFramebuffer *fb = nullptr, *extra[ARCXE_AGDC_EXTRA_FBS] = {};
    unsigned found = 0;
    if (OSIterator *it = me->fPCI->getChildIterator(gIOServicePlane)) {
        while (OSObject *o = it->getNextObject()) {
            if (IOFramebuffer *f = OSDynamicCast(IOFramebuffer, o)) {
                if (me->isHeadFb(f)) {
                    for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS && h - 1 < ARCXE_AGDC_EXTRA_FBS; h++)
                        if (f == me->fHeadFb[h] && !extra[h - 1]) { extra[h - 1] = f; f->retain(); }
                    continue;
                }
                if (!found++) { fb = f; fb->retain(); }
            }
        }
        it->release();
    }
    // (none after a gap: a further head's framebuffer is a pipe only if every one before it is)
    for (unsigned i = 1; i < ARCXE_AGDC_EXTRA_FBS; i++)
        if (!extra[i - 1]) OSSafeReleaseNULL(extra[i]);
    if (found != 1) {
        OSSafeReleaseNULL(fb);
        for (unsigned i = 0; i < ARCXE_AGDC_EXTRA_FBS; i++) OSSafeReleaseNULL(extra[i]);
        snprintf(me->fAgdcWhyNot, sizeof(me->fAgdcWhyNot), "%u framebuffers under the card, not one", found);
        IOLog("ArcXe: no AGDC object: %s\n", me->fAgdcWhyNot);
        return ENODEV;
    }
    arcxe_agdc desc;
    arcxe_agdc_init(&desc, 0x8086, me->fDeviceID, me->fScreen[0].modeWidth, me->fScreen[0].modeHeight, (uint64_t)(uintptr_t)me->fPCI,
                    (uint64_t)(uintptr_t)fb);
    // (a further monitor's end point: its own mode once it is lit, the first one's size until then)
    for (unsigned i = 0; i < ARCXE_AGDC_EXTRA_FBS; i++)
        if (extra[i]) arcxe_agdc_extra(&desc, i + 1, (uint64_t)(uintptr_t)extra[i], me->fScreen[i + 1].modeWidth,
                                       me->fScreen[i + 1].modeHeight);
    ArcXeGraphicsDeviceControl *d = arcxe_agdc_valid(&desc) ? OSTypeAlloc(ArcXeGraphicsDeviceControl) : nullptr;
    if (!d || !d->init() || !d->setUp(&desc, me->fPCI, fb, extra, me)) {
        OSSafeReleaseNULL(d);
        for (unsigned i = 0; i < ARCXE_AGDC_EXTRA_FBS; i++) OSSafeReleaseNULL(extra[i]);
        fb->release();
        strlcpy(me->fAgdcWhyNot, "no mode read from the card, or no memory", sizeof(me->fAgdcWhyNot));
        IOLog("ArcXe: no AGDC object: %s (%ux%u)\n", me->fAgdcWhyNot, me->fScreen[0].modeWidth, me->fScreen[0].modeHeight);
        return EINVAL;
    }
    fb->release();                                          // (the object holds it now)
    if (arcxe_agdc_fbs(&desc) > 1) d->setProperty("ArcXeFramebuffers", (unsigned long long)arcxe_agdc_fbs(&desc), 32);
    for (unsigned i = 0; i < ARCXE_AGDC_EXTRA_FBS; i++) OSSafeReleaseNULL(extra[i]);
    d->setProperty("NeedsPolicyDriver", kOSBooleanFalse);   // before the start: AppleGraphicsDevicePolicy declines
    d->setProperty("ArcXeVersion", ARCXE_VERSION);
    if (me->fPipeBoot) d->setProperty("ArcXeBootPipe", kOSBooleanTrue);
    if (!d->attach(me)) { d->release(); return EIO; }
    // Apple's start asks the object its two questions, enters it in the class's table and registers it.
    if (!d->start(me)) {
        d->detach(me);
        d->release();
        strlcpy(me->fAgdcWhyNot, "the class's start refused", sizeof(me->fAgdcWhyNot));
        return EIO;
    }
    me->fAgdc = d;
    return 0;
}

// Called under fPipeLock: only takes the object out of fAgdc. reapWithdrawn() terminates it after the lock.
void ArcXe::agdcOpWithdraw(void *ctx)
{
    ArcXe *me = (ArcXe *)ctx;
    ArcXeGraphicsDeviceControl *d = me->fAgdc;
    me->fAgdc = nullptr;
    if (!d) return;
    if (me->fAgdcGoing) {                       // (cannot happen: publish refuses while one is going)
        IOLog("ArcXe: an AGDC object withdrawn while another was still going: terminated asynchronously\n");
        d->terminate(kIOServiceRequired);
        d->release();
        return;
    }
    me->fAgdcGoing = d;
}

void ArcXe::agdcOpTimerArm(void *ctx, uint64_t when_us)
{
    ArcXe *me = (ArcXe *)ctx;
    if (!me->fAgdcCall) return;
    const uint64_t now = xe_os_time_us();
    const uint64_t ms = when_us > now ? (when_us - now + 999) / 1000 : 1;
    AbsoluteTime deadline;
    clock_interval_to_deadline((uint32_t)ms, kMillisecondScale, &deadline);
    thread_call_cancel(me->fAgdcCall);
    thread_call_enter_delayed(me->fAgdcCall, deadline);
}

void ArcXe::agdcOpTimerCancel(void *ctx)
{
    ArcXe *me = (ArcXe *)ctx;
    if (me->fAgdcCall) thread_call_cancel(me->fAgdcCall);
}

void ArcXe::agdcTimerEntry(thread_call_param_t p0, thread_call_param_t)
{
    ArcXe *me = (ArcXe *)p0;
    IOLockLock(me->fPipeLock);
    const int was = me->fAgdcSwitch.published;
    arcxe_metal_timer(&me->fAgdcSwitch, &sAgdcOps, me, xe_os_time_us());
    const bool gone = was && !me->fAgdcSwitch.published;
    IOLockUnlock(me->fPipeLock);
    if (!gone) return;
    me->reapWithdrawn();
    IOLog("ArcXe: the AGDC object's time is up: taken away\n");
    if (!me->fOS.stopping) {
        arcxe_trace_write(&me->fOS, "== pipe: time is up, the AGDC object is taken away");
        me->pipeReport();
    }
}

// A bring-up begins, a boot session ends, root takes the object away, or the driver stops: the AGDC object goes,
// the framebuffer's mapping is released, the pipe is not allowed (neither the test's nor the boot session's), the
// marks are forgotten. The pipe's clients stay with the accelerator: a transaction of theirs fails from now on
// ("no destination") and is still answered. Not from a client's own call.
void ArcXe::pipeReset(const char *why)
{
    if (!fPipeLock) return;
    IOLockLock(fPipeLock);
    const int was = fAgdcSwitch.published;
    bool hadScreen = false;
    for (uint32_t h = 0; h < ARCXE_DISPLAY_HEADS; h++) hadScreen |= fScreen[h].image.base != nullptr;
    const bool hadBoot = fPipeBoot;
    arcxe_metal_reset(&fAgdcSwitch, &sAgdcOps, this);
    fPipeAllowed = false;
    fPipeBoot = false;
    fPipeReady = false;
    bzero(&fPipeMarks, sizeof(fPipeMarks));
    // (the copies run under this lock: none is using the mappings now)
    for (uint32_t h = 0; h < ARCXE_DISPLAY_HEADS; h++) {
        if (!fScreen[h].image.base) continue;
        OSSafeReleaseNULL(fScreen[h].map);
        if (h == 0) fScreenForeign = false;
        bzero(&fScreen[h].image, sizeof(fScreen[h].image));
        fScreen[h].mapBytes = 0;
    }
    IOLockUnlock(fPipeLock);
    scanoutsDrop(nullptr);              // (no surface's buffer is shown or held any more; nothing if there was none)
    cursorAttach(false);                // (the pointer is ArcXeFB's alone again; nothing if it was never shared)
    reapWithdrawn();
    setProperty("ArcXePipeReady", kOSBooleanFalse);
    if (hadBoot) setProperty("ArcXePipeState", "withdrawn");
    pipeReport();
    if (hadScreen && !fOS.stopping) arcxe_trace_write(&fOS, "== pipe: the framebuffer mapping is released (%s)", why);
    if (!was) return;
    IOLog("ArcXe: the AGDC object is taken away (%s)\n", why);
    if (!fOS.stopping) arcxe_trace_write(&fOS, "== pipe: the AGDC object is taken away (%s)", why);
}

// --- the boot session's display pipe ---

// The boot console's mode (IOPlatformExpert::getConsoleInfo): 32 bits a pixel, rows long enough. The console's
// address is not looked at. False, with the reason in why (if given), when there is none that can be used.
bool ArcXe::consoleMode(uint32_t *width, uint32_t *height, uint32_t *rowBytes, char *why, size_t whyLen)
{
    PE_Video console;
    bzero(&console, sizeof(console));
    IOPlatformExpert *platform = getPlatform();
    const IOReturn got = platform ? platform->getConsoleInfo(&console) : kIOReturnNotFound;
    const uint64_t rb = console.v_rowBytes, w = console.v_width, h = console.v_height;
    char text[96] = "";
    if (got != kIOReturnSuccess)
        snprintf(text, sizeof(text), "no boot console information (%#x)", got);
    else if (console.v_depth != 32)
        snprintf(text, sizeof(text), "the boot console is not 32 bits a pixel (%lu)", (unsigned long)console.v_depth);
    else if (!w || !h || w > 16384 || h > 16384 || rb < w * 4 || rb > (1u << 20))
        snprintf(text, sizeof(text), "the boot console's mode is not usable (%llux%llu, %llu a row)", w, h, rb);
    if (text[0]) {
        if (why && whyLen) strlcpy(why, text, whyLen);
        return false;
    }
    *width = (uint32_t)w;
    *height = (uint32_t)h;
    *rowBytes = (uint32_t)rb;
    return true;
}

// The boot session's pipe on a console that is not the card's (ArcXeFB with arcxefb=2: the card in a virtual
// machine, the console on the emulated display adapter). ArcXeFB says where the picture it adopted is; that is
// believed only if it is the console's mode and lies wholly inside a memory range of a display adapter (PCI class
// 03) other than the card, as the registry has them. Then the range is mapped, write-combined as IOFramebuffer maps
// it. Returns the mapping (the caller's to release) or nothing, with the reason in why.
IOMemoryMap *ArcXe::bootPipeMapForeign(IOService *fb, uint32_t width, uint32_t height, uint32_t rowBytes, char *why,
                                       size_t whyLen)
{
    OSNumber *physN = OSDynamicCast(OSNumber, fb->getProperty(ARCXEFB_PROP_PHYSICAL));
    OSNumber *wN = OSDynamicCast(OSNumber, fb->getProperty(ARCXEFB_PROP_WIDTH));
    OSNumber *hN = OSDynamicCast(OSNumber, fb->getProperty(ARCXEFB_PROP_HEIGHT));
    OSNumber *rbN = OSDynamicCast(OSNumber, fb->getProperty(ARCXEFB_PROP_ROWBYTES));
    if (!physN || !wN || !hN || !rbN) {
        strlcpy(why, "the framebuffer does not say where its console is", whyLen);
        return nullptr;
    }
    const uint64_t phys = physN->unsigned64BitValue();
    if (wN->unsigned32BitValue() != width || hN->unsigned32BitValue() != height || rbN->unsigned32BitValue() != rowBytes) {
        snprintf(why, whyLen, "the framebuffer's console (%ux%u, %u a row) is not the boot console's %ux%u, %u",
                 wN->unsigned32BitValue(), hN->unsigned32BitValue(), rbN->unsigned32BitValue(), width, height, rowBytes);
        return nullptr;
    }
    const uint64_t bytes = (uint64_t)rowBytes * height;
    const uint64_t mapped = (bytes + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (!bytes || mapped < bytes || (phys & (PAGE_SIZE - 1))) {
        strlcpy(why, "the framebuffer's console is not a whole number of pages from a page's start", whyLen);
        return nullptr;
    }
    bool inside = false;
    char where[40] = "";
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
    OSSafeReleaseNULL(match);
    while (it && !inside) {
        IOPCIDevice *other = OSDynamicCast(IOPCIDevice, it->getNextObject());
        if (!other) break;
        uint32_t classCode = 0;
        if (OSData *d = OSDynamicCast(OSData, other->getProperty("class-code")))
            if (d->getLength() >= 4) classCode = *(const uint32_t *)d->getBytesNoCopy();
        if (other == fPCI || ((classCode >> 16) & 0xff) != 0x03) continue;
        arcxefb_bar bars[8];
        unsigned n = 0;
        const UInt32 count = other->getDeviceMemoryCount();
        for (UInt32 i = 0; i < count && n < 8; i++) {
            if (IODeviceMemory *m = other->getDeviceMemoryWithIndex(i)) {
                bars[n].phys = m->getPhysicalAddress();
                bars[n].len = m->getLength();
                n++;
            }
        }
        // (the whole pages that will be mapped, not only the rows)
        if (arcxefb_range_in_bars(phys, mapped, bars, n) >= 0) {
            inside = true;
            strlcpy(where, other->getName() ? other->getName() : "?", sizeof(where));
        }
    }
    OSSafeReleaseNULL(it);
    if (!inside) {
        snprintf(why, whyLen, "the framebuffer's console (%#llx) is not inside another display adapter's memory", phys);
        return nullptr;
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress((IOPhysicalAddress)phys, (IOByteCount)mapped,
                                                                     kIODirectionInOut);
    IOMemoryMap *map = md ? md->map(kIOMapWriteCombineCache) : nullptr;
    OSSafeReleaseNULL(md);
    if (!map) {
        strlcpy(why, "the console on the other display adapter could not be mapped", whyLen);
        return nullptr;
    }
    IOLog("ArcXe: boot display pipe: the console is on another display adapter (%s), %#llx, %llu bytes\n", where, phys, bytes);
    arcxe_trace_write(&fOS, "== pipe: the console is on another display adapter (%s) at %#llx: mapped there, the display "
                      "engine has no part in it", where, phys);
    return map;
}

// display-heads=2 or 3, at boot: ArcXeFB is asked for the further monitors' framebuffers (arcxe_bridge.h,
// ARCXEFB_FN_SECOND_HEAD), head 1's and then head 2's. The card's framebuffer is matched on the card in the same
// instant as this driver and is waited for in the registry, for a second at most: this runs in front of the display
// pipe's AGDC object, which must be there before WindowServer builds its map (bootPipeEarly). This driver touches
// nothing of the card here; each framebuffer that is made reads the card's configuration space as the first one did
// moments earlier (vendor, device, command). Once made, a framebuffer stays for the boot (an IOFramebuffer cannot be
// taken away under WindowServer) and so does this driver's hold on it. Head 2's is asked for only when head 1's was
// made: the AGDC object lists them in order, with no gap.
void ArcXe::extraHeadsEarly(uint32_t heads, bool wanted, const char *whyNot)
{
    char cfg[24];
    snprintf(cfg, sizeof(cfg), "display-heads=%u", heads);
    if (fHeadFb[1]) return;
    if (!wanted) {
        IOLog("ArcXe: %s: no further framebuffer: %s\n", cfg, whyNot ? whyNot : "");
        arcxe_trace_write(&fOS, "== display: %s: no further framebuffer is asked for: %s", cfg, whyNot ? whyNot : "");
        return;
    }
    // Where their screens will be, decided from the registry alone: right behind what the core's memory manager
    // keeps for the firmware's framebuffer (the same formula: arcxe_display_boot_fb_keep), in BAR 2, one
    // ARCXE_SECOND_PLACE_BYTES for each head. Each framebuffer gives its memory to macOS at once (CoreDisplay maps
    // every framebuffer's video memory when WindowServer starts), and the core is told to keep it at every bring-up
    // of this boot.
    const OSSymbol *fn = OSSymbol::withCString(ARCXEFB_FN_SECOND_HEAD);
    IOService *fb = nullptr;
    uint64_t placeOffset = 0, fbPhys = 0;
    uint32_t fbW = 0, fbH = 0, fbRow = 0;
    const char *whyNotPlace = nullptr;
    IOReturn r = kIOReturnNotReady;
    for (unsigned tries = 0; fn && tries < 40 && !fOS.stopping && !fb; tries++) {
        fb = copyCardFramebuffer(&fbPhys, &fbW, &fbH, &fbRow);
        if (!fb) IOSleep(25);
    }
    if (fb) {
        const uint64_t bar = fOS.barStart[2], barLen = fOS.barLen[2];
        // (how much each further screen has: by the size of BAR 2, or the config's word)
        fPlaceEach = arcxe_display_place_each(barLen, heads, fPlaceCfgMb, arcxe_display_boot_fb_keep((uint64_t)fbRow * fbH));
        const uint64_t want = (uint64_t)(heads - 1) * fPlaceEach;
        if (!bar || fbPhys < bar || fbPhys - bar >= barLen || !fbRow || !fbH) {
            whyNotPlace = "the card's framebuffer is not in BAR 2";
            r = kIOReturnUnsupported;
        } else {
            const uint64_t first = (fbPhys - bar) & ~((2ull << 20) - 1);
            placeOffset = (fbPhys - bar + arcxe_display_boot_fb_keep((uint64_t)fbRow * fbH) + (2ull << 20) - 1) & ~((2ull << 20) - 1);
            if (placeOffset <= first || placeOffset > barLen || want > barLen - placeOffset) {
                whyNotPlace = "BAR 2 has no room behind the firmware's framebuffer for the further screens";
                r = kIOReturnNoSpace;
            }
        }
    }
    for (uint32_t h = 1; h < heads && h < ARCXE_DISPLAY_HEADS && fn && fb && !whyNotPlace && !fOS.stopping; h++) {
        IOService *made = nullptr;
        const uint64_t at = placeOffset + (uint64_t)(h - 1) * fPlaceEach;
        r = kIOReturnNotReady;
        for (unsigned tries = 0; tries < 40 && !fOS.stopping; tries++) {
            ArcXeFBSecondHead req = {};
            // (head 1 as 0.19.0 asked for it, which every ArcXeFB since 0.6.0 knows; head 2 by number, 0.9.0)
            req.version = h == 1 ? 1u : ARCXEFB_SECOND_HEAD_VERSION;
            req.head = h == 1 ? 0u : h;
            req.physical = fOS.barStart[2] + at;
            req.capacity = fPlaceEach;
            r = fb->callPlatformFunction(fn, false, &req, nullptr, nullptr, nullptr);
            made = (IOService *)req.framebuffer;
            if (r != kIOReturnNotReady) break;              // (not ready: its own start has not ended yet)
            IOSleep(25);
        }
        if (r == kIOReturnSuccess && made) {
            made->retain();
            fHeadFb[h] = made;
            if (h == 1) fExtraPlaceOffset = placeOffset;
            fExtraPlaceBytes = (uint64_t)h * fPlaceEach;
            IOLog("ArcXe: %s: ArcXeFB made the %s monitor's framebuffer\n", cfg, headWord(h));
            arcxe_trace_write(&fOS, "== display: %s: ArcXeFB made a framebuffer for a %s monitor (offline until one is "
                              "lit); its screen: %llu MiB of video memory at %#llx", cfg, headWord(h),
                              (unsigned long long)(fPlaceEach >> 20), (unsigned long long)at);
        } else {
            IOLog("ArcXe: %s: no %s framebuffer (%#x)\n", cfg, headWord(h), r);
            arcxe_trace_write(&fOS, "== display: %s: no %s framebuffer (%#x): %s", cfg, headWord(h), r,
                              r == kIOReturnUnsupported || r == kIOReturnBadArgument ?
                              (h == 1 ? "ArcXeFB is older than 0.6.0" : h == 2 ? "ArcXeFB is older than 0.9.0, which has one "
                               "further head" : "ArcXeFB is older than 0.11.0, which has two further heads") :
                              r == kIOReturnNotReady ? "ArcXeFB did not finish starting" : "ArcXeFB could not make it");
            break;                                          // (none after a gap)
        }
    }
    if (!fHeadFb[1] && (whyNotPlace || !fb)) {
        IOLog("ArcXe: %s: no second framebuffer (%#x)\n", cfg, r);
        arcxe_trace_write(&fOS, "== display: %s: no second framebuffer (%#x): %s", cfg, r, whyNotPlace ? whyNotPlace :
                          "ArcXeFB is not on the card's own picture (boot argument arcxefb=1)");
    }
    OSSafeReleaseNULL(fn);
    OSSafeReleaseNULL(fb);
    setProperty("ArcXeSecondFramebuffer", fHeadFb[1] ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("ArcXeThirdFramebuffer", fHeadFb[2] ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("ArcXeFourthFramebuffer", fHeadFb[3] ? kOSBooleanTrue : kOSBooleanFalse);
}

// The boot session's AGDC object, made before the card may be touched (bringUp, before the settle). What it answers
// needs the mode and the two objects attribute 0x980 names. The mode is the boot console's: the firmware
// framebuffer the booter left (IOPlatformExpert::getConsoleInfo; 32 bits a pixel, rows long enough). It is taken
// only if that console is this card's, which the registry says without the card: the one framebuffer under the
// card is the card's boot display and holds exactly the console's rows (IOFBMemorySize). That framebuffer is
// either this project's own `ArcXeIntelFramebuffer` (ArcXeFB, which must be in the seat for a frame to reach the
// screen at all: section 9, the CoreDisplay vendor test) or, if ArcXeFB did not start, Apple's `IONDRVFramebuffer`
// boot display (named "Display_boot"). The AGDC object names whichever it is in attribute 0x980, and IOPresentment
// keys the pipe by that framebuffer's registry ID. The console's address is not used: by now it is the kernel's
// mapping of it, not a physical address (seen on the A750: 0xffffffee86000000).
// Nothing is read from the card or its configuration space, and nothing is called on the framebuffer. The
// bring-up later checks the display engine's own plane against the console's mode (bootPipeAfterBringUp) and
// takes the framebuffer's place in video memory from the plane, before anything is copied.
void ArcXe::bootPipeEarly()
{
    uint32_t width32 = 0, height32 = 0, rowBytes32 = 0;
    const uint64_t bar2Len = fOS.barLen[2];
    char why[96] = "";
    if (!consoleMode(&width32, &height32, &rowBytes32, why, sizeof(why))) {
        bootPipeFailed(why);
        return;
    }
    const uint64_t rowBytes = rowBytes32, width = width32, height = height32;
    // The card's framebuffer: ArcXeFB (ArcXeIntelFramebuffer) or Apple's boot display (.Display_boot), both matched
    // on the card in the same instant as this driver and usually registered already. Waited for in the registry
    // only, never on the card. The one found is what the AGDC object names; its memory must be the console's rows.
    unsigned found = 0;
    char fbName[48] = "";
    uint64_t fbMemory = 0;
    bool fbForeign = false;
    for (unsigned tries = 0; tries < 100 && !fOS.stopping; tries++) {
        found = 0;
        if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
            while (OSObject *o = it->getNextObject()) {
                IOFramebuffer *f = OSDynamicCast(IOFramebuffer, o);
                if (!f || isHeadFb(f) || found++) continue;         // (a further monitor's is not the card's boot display)
                strlcpy(fbName, f->getName() ? f->getName() : "", sizeof(fbName));
                if (OSNumber *n = OSDynamicCast(OSNumber, f->getProperty("IOFBMemorySize"))) fbMemory = n->unsigned64BitValue();
                fbForeign = f->getProperty(ARCXEFB_PROP_FOREIGN) == kOSBooleanTrue;
            }
            it->release();
        }
        if (found) break;
        IOSleep(50);
    }
    const char *bare = fbName[0] == '.' ? fbName + 1 : fbName;
    const bool knownFb = !strcmp(bare, "ArcXeIntelFramebuffer") || !strcmp(bare, "Display_boot");
    char text[96] = "";
    if (found != 1)
        snprintf(text, sizeof(text), "%u framebuffers under the card after waiting, not one", found);
    else if (!knownFb)
        snprintf(text, sizeof(text), "the card's framebuffer (%s) is not ArcXeFB or the boot display", fbName);
    // IOFBMemorySize is a sanity cross-check, not the source of truth: the AGDC object names the framebuffer by
    // its registry ID and takes the mode from the boot console (already validated), not from the framebuffer. At
    // boot this runs in a ~0.4 s window before CoreDisplay builds IOPresentment's map, racing the framebuffer's
    // own start() (where IOFBMemorySize is set), so a not-yet-started framebuffer reads 0 here. Reject only a
    // size that is set and wrong; 0 (not started) is accepted on the console's word, and waited on no further.
    else if (fbMemory && fbMemory != rowBytes * height)
        snprintf(text, sizeof(text), "the card's framebuffer holds %llu bytes, the console's rows %llu", fbMemory, rowBytes * height);
    // (a console in the card's video memory must fit in BAR 2; one on another adapter, which ArcXeFB says it
    // adopted, is not there at all: bootPipeAfterBringUp checks where that one is)
    else if (!fbForeign && (!bar2Len || rowBytes * height > bar2Len))
        snprintf(text, sizeof(text), "the boot console's %llu bytes do not fit in BAR 2 (%#llx)", rowBytes * height, bar2Len);
    if (text[0]) {
        bootPipeFailed(text);
        return;
    }
    IOLog("ArcXe: boot pipe: the card's framebuffer is %s (IOFBMemorySize %llu)\n", fbName, fbMemory);
    // The device ID as IOPCIFamily recorded it (probe() reads it the same way: no access to the card).
    uint32_t dev = 0;
    if (OSData *d = OSDynamicCast(OSData, fPCI->getProperty("device-id")))
        if (d->getLength() >= 4) dev = *(const uint32_t *)d->getBytesNoCopy();
    IOLockLock(fPipeLock);
    fScreen[0].modeWidth = (uint32_t)width;
    fScreen[0].modeHeight = (uint32_t)height;
    // (a further monitor's end point has the console's size until that monitor is lit: an end point needs one)
    for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) fScreen[h].modeWidth = fScreen[h].modeHeight = 0;
    fDeviceID = (uint16_t)dev;
    fConsoleRowBytes = (uint32_t)rowBytes;
    const arcxe_metal_result r = fPipeBoot ? arcxe_metal_boot_keep(&fAgdcSwitch, &sAgdcOps, this) : ARCXE_METAL_FAILED;
    char whyNot[96];
    strlcpy(whyNot, fAgdcWhyNot, sizeof(whyNot));
    IOLockUnlock(fPipeLock);
    if (r != ARCXE_METAL_OK) {
        snprintf(text, sizeof(text), "the AGDC object was not made%s%s", whyNot[0] ? ": " : "", whyNot);
        bootPipeFailed(text);
        return;
    }
    IOLog("ArcXe: boot display pipe: AGDC object made before the bring-up, for the console's %llux%llu "
          "(%llu bytes a row) on the card's boot display %s\n", width, height, rowBytes, fbName);
    arcxe_trace_write(&fOS, "== pipe: boot session AGDC object made early: console %llux%llu, %llu a row, framebuffer %s%s%s",
                      width, height, rowBytes, fbName, fbForeign ? " (the console is another display adapter's)" : "",
                      fHeadFb[3] ? "; and the second, third and fourth monitors' framebuffers, as framebuffers 1 to 3" :
                      fHeadFb[2] ? "; and the second and third monitors' framebuffers, as framebuffers 1 and 2" :
                      fHeadFb[1] ? "; and the second monitor's framebuffer, as framebuffer 1" : "");
    pipeReport();
}

// The boot session's pipe cannot be: said in the registry at once, so that the bundle's gate stops waiting and
// refuses WindowServer a device (a pipe that does not work, with or without a device, is worse than none). The AGDC
// object is taken away if nobody has opened it yet: then CoreDisplay has no map, and WindowServer the software path.
void ArcXe::bootPipeFailed(const char *why)
{
    IOLockLock(fBootLock);
    const bool bound = fBoot.bound != 0;
    IOLockUnlock(fBootLock);
    IOLockLock(fPipeLock);
    strlcpy(fBootWhyNot, why, sizeof(fBootWhyNot));
    fPipeReady = false;
    const bool hadAgdc = fAgdcSwitch.published != 0;
    if (!bound) arcxe_metal_take_away(&fAgdcSwitch, &sAgdcOps, this);
    IOLockUnlock(fPipeLock);
    reapWithdrawn();
    setProperty("ArcXePipeReady", kOSBooleanFalse);
    setProperty("ArcXePipeState", "failed");
    IOLog("ArcXe: boot display pipe not made: %s%s\n", why,
          hadAgdc ? (bound ? " (its AGDC object stays: WindowServer has opened it)" : " (its AGDC object is taken away)") : "");
    if (!fOS.stopping) arcxe_trace_write(&fOS, "== pipe: boot display pipe not made: %s", why);
    pipeReport();
}

// The bring-up has ended. The display engine's own plane must be the console's (the AGDC object has answered with
// that mode since boot) before the framebuffer is mapped and the pipe is ready.
void ArcXe::bootPipeAfterBringUp(const ArcXeInfo &info)
{
    IOLockLock(fPipeLock);
    const bool early = fAgdcSwitch.published != 0;
    const uint32_t width = fScreen[0].modeWidth, height = fScreen[0].modeHeight, rowBytes = fConsoleRowBytes;
    IOLockUnlock(fPipeLock);
    if (!early) return;                                     // (bootPipeFailed has said why)
    if (!fServing) { bootPipeFailed("the bring-up did not end serving"); return; }
    // The card's framebuffer may be ArcXeFB on a console that is another display adapter's (a virtual machine):
    // then there is no plane to check and the framebuffer's memory is not video memory.
    IOService *foreignFb = nullptr;
    if (OSIterator *it = fPCI->getChildIterator(gIOServicePlane)) {
        while (OSObject *o = it->getNextObject()) {
            IOFramebuffer *f = OSDynamicCast(IOFramebuffer, o);
            if (f && !foreignFb && f->getProperty(ARCXEFB_PROP_FOREIGN) == kOSBooleanTrue) { foreignFb = f; foreignFb->retain(); }
        }
        it->release();
    }
    if (foreignFb) {
        char whyNot[128] = "";
        IOMemoryMap *map = bootPipeMapForeign(foreignFb, width, height, rowBytes, whyNot, sizeof(whyNot));
        foreignFb->release();
        if (!map) { bootPipeFailed(whyNot); return; }
        IOLockLock(fPipeLock);
        bool ready = false;
        if (fPipeBoot && fAgdcSwitch.published && !fScreen[0].image.base) {
            fScreen[0].map = map;
            fScreenForeign = true;
            fScreen[0].mapBytes = (size_t)map->getLength();
            fScreen[0].image.base = (uint8_t *)map->getVirtualAddress();
            fScreen[0].image.bytes = (uint64_t)rowBytes * height;
            fScreen[0].image.width = width;
            fScreen[0].image.height = height;
            fScreen[0].image.bytes_per_row = rowBytes;
            fScreen[0].image.format = ARCXE_PIPE_FORMAT_BGRA;
            fScreen[0].image.id = ARCXE_PIPE_DESTINATION_FB;
            fPipeReady = true;
            ready = true;
        }
        IOLockUnlock(fPipeLock);
        if (!ready) {
            map->release();
            bootPipeFailed("the session's pipe went while the console was mapped");
            return;
        }
        setProperty("ArcXePipeReady", kOSBooleanTrue);
        setProperty("ArcXePipeState", "ready");
        cursorAttach(true);
        screenSpeedTest();
        IOLog("ArcXe: boot display pipe ready (%ux%u, stride %u, a console on another display adapter)\n", width, height, rowBytes);
        arcxe_trace_write(&fOS, "== pipe: boot display pipe ready (%ux%u, stride %u, a console on another display adapter)",
                          width, height, rowBytes);
        return;
    }
    // The card's own picture. Either the firmware's plane, as the bring-up read it, which must be the console's; or,
    // when this driver has lit the monitor itself in the firmware's framebuffer since (display-takeover=1), that
    // place with the desktop's size as it is now. fDisplayLock is held until the screen is the pipe's, so that a
    // mode the framebuffer sets meanwhile finds either no screen yet or the one it has to resize.
    char why[96] = "";
    uint32_t sw = width, sh = height, srow = rowBytes;
    uint64_t consoleOffset = 0, wanted = 0;
    IOLockLock(fDisplayLock);
    const bool inPlace = fHead[0].inPlace;
    if (inPlace) {
        sw = fHead[0].placeWidth;
        sh = fHead[0].placeHeight;
        srow = fHead[0].placeRowBytes;
        consoleOffset = fHead[0].placeOffset;
        wanted = fHead[0].joined ? fHead[0].placeCapacity : 0;       // (room for every mode the framebuffer may set)
    } else {
        const ArcXePipeInfo *screen = nullptr;
        for (unsigned i = 0; i < ARCXE_MAX_PIPES; i++) {
            if (info.pipe[i].enabled && info.pipe[i].hactive && info.pipe[i].vactive) { screen = &info.pipe[i]; break; }
        }
        if (!screen)
            snprintf(why, sizeof(why), "the display engine has no enabled pipe");
        else if (!screen->planeEnabled || !screen->linear || !screen->xrgb8888)
            snprintf(why, sizeof(why), "the plane is not an enabled linear XRGB8888 one");
        else if (screen->hactive != width || screen->vactive != height || screen->planeWidth != width ||
                 screen->planeHeight != height)
            snprintf(why, sizeof(why), "the plane (%ux%u, pipe %ux%u) is not the console's %ux%u", screen->planeWidth,
                     screen->planeHeight, screen->hactive, screen->vactive, width, height);
        else if (screen->strideBytes != rowBytes)
            snprintf(why, sizeof(why), "the plane's stride %u is not the console's %u", screen->strideBytes, rowBytes);
        else
            consoleOffset = screen->lmemOffset;             // the framebuffer's place in video memory, by the plane
    }
    if (why[0]) { IOLockUnlock(fDisplayLock); bootPipeFailed(why); return; }
    const uint64_t bytes = (uint64_t)srow * sh;
    uint64_t mapped = (bytes + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    if (wanted > mapped) mapped = wanted;
    if (!bytes || mapped < bytes || consoleOffset > fOS.barLen[2] || mapped > fOS.barLen[2] - consoleOffset) {
        IOLockUnlock(fDisplayLock);
        bootPipeFailed("the plane does not fit in BAR 2");
        return;
    }
    // A mapping of its own, write-combining, from a memory descriptor of its own: as IOFramebuffer maps a screen,
    // and as bootPipeMapForeign does. Not through xe_os_vram_map, the core's uncached window onto video memory
    // (0.16.0: a frame of 2560 x 1440 took 0.45 s to write, seen being painted from the top down), and not as a
    // second, write-combining mapping of BAR 2's own IODeviceMemory either (0.16.1: the same 0.45 s; that object
    // is mapped uncached by the core first, and a later mapping of it evidently keeps its memory type).
    IOMemoryDescriptor *screenMd = fOS.barStart[2] ? IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)(fOS.barStart[2] + consoleOffset), (IOByteCount)mapped, kIODirectionInOut) : nullptr;
    IOMemoryMap *screenMap = screenMd ? screenMd->map(kIOMapWriteCombineCache) : nullptr;
    OSSafeReleaseNULL(screenMd);
    uint8_t *base = screenMap && screenMap->getLength() >= mapped ? (uint8_t *)screenMap->getVirtualAddress() : nullptr;
    if (!base) {
        IOLockUnlock(fDisplayLock);
        OSSafeReleaseNULL(screenMap);
        bootPipeFailed("the framebuffer could not be mapped");
        return;
    }
    IOLockLock(fPipeLock);
    bool ready = false;
    if (fPipeBoot && fAgdcSwitch.published && !fScreen[0].image.base) {
        fScreen[0].map = screenMap;
        fScreenForeign = false;
        fScreen[0].mapBytes = (size_t)mapped;
        fScreen[0].image.base = base;
        fScreen[0].image.bytes = mapped;
        fScreen[0].image.width = sw;
        fScreen[0].image.height = sh;
        fScreen[0].image.bytes_per_row = srow;
        fScreen[0].image.format = ARCXE_PIPE_FORMAT_BGRA;
        fScreen[0].image.id = ARCXE_PIPE_DESTINATION_FB;
        fPipeReady = true;
        ready = true;
    }
    IOLockUnlock(fPipeLock);
    IOLockUnlock(fDisplayLock);
    if (!ready) {
        screenMap->release();
        bootPipeFailed("the session's pipe went while the framebuffer was mapped");
        return;
    }
    setProperty("ArcXePipeReady", kOSBooleanTrue);
    setProperty("ArcXePipeState", "ready");
    cursorAttach(true);
    screenSpeedTest();
    IOLog("ArcXe: boot display pipe ready (%ux%u, stride %u%s)\n", sw, sh, srow,
          inPlace ? ", the picture lit by this driver in the firmware's framebuffer" : "");
    arcxe_trace_write(&fOS, "== pipe: boot display pipe ready (%ux%u, stride %u%s)", sw, sh, srow,
                      inPlace ? ", lit by this driver in the firmware's framebuffer" : "");
    // The further monitors' screens, where this driver has lit them: the pipe's further destinations.
    for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) screenAttachHead(h);
}

// A further monitor's screen as a destination of the pipe (pipe 1 or 2: that framebuffer's place in the AGDC object's
// list): the head's place in video memory, all of it mapped, write-combining, with the size that is lit there now.
// Only for a boot session's pipe whose AGDC object names that framebuffer, and only once the head is lit. True when
// the screen is the pipe's (now or already).
bool ArcXe::screenAttachHead(uint32_t head)
{
    if (head < 1 || head >= ARCXE_DISPLAY_HEADS || !fHeadFb[head] || !fDisplayLock || !fPipeLock || fOS.stopping) return false;
    // fDisplayLock is held until the screen is the pipe's (as for the first screen, bootPipeAfterBringUp): a mode
    // the head's framebuffer sets meanwhile finds either no screen yet or the one it has to resize.
    IOLockLock(fDisplayLock);
    const DisplayHead H = fHead[head];
    IOLockLock(fPipeLock);
    const bool have = fScreen[head].image.base != nullptr;
    // (the AGDC object must name this framebuffer: pipe `head` exists only then)
    const bool named = fAgdc && fAgdc->framebuffers() > head;
    const bool wanted = fPipeBoot && fPipeReady && fAgdcSwitch.published && !have && named;
    IOLockUnlock(fPipeLock);
    if (have || !wanted || !H.inPlace || !H.placeCapacity || !fOS.barStart[2] || H.placeOffset > fOS.barLen[2] ||
        H.placeCapacity > fOS.barLen[2] - H.placeOffset || (uint64_t)H.placeRowBytes * H.placeHeight > H.placeCapacity) {
        IOLockUnlock(fDisplayLock);
        return have;
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        (IOPhysicalAddress)(fOS.barStart[2] + H.placeOffset), (IOByteCount)H.placeCapacity, kIODirectionInOut);
    IOMemoryMap *map = md ? md->map(kIOMapWriteCombineCache) : nullptr;
    OSSafeReleaseNULL(md);
    bool taken = false;
    if (map && map->getVirtualAddress() && map->getLength() >= H.placeCapacity) {
        IOLockLock(fPipeLock);
        if (fPipeBoot && fPipeReady && fAgdcSwitch.published && !fScreen[head].image.base) {
            PipeScreen &S = fScreen[head];
            S.map = map;
            S.mapBytes = (size_t)H.placeCapacity;
            S.image.base = (uint8_t *)map->getVirtualAddress();
            S.image.bytes = H.placeCapacity;
            S.image.width = H.placeWidth;
            S.image.height = H.placeHeight;
            S.image.bytes_per_row = H.placeRowBytes;
            S.image.format = ARCXE_PIPE_FORMAT_BGRA;
            S.image.id = ARCXE_PIPE_DESTINATION_FB;
            S.modeWidth = H.placeWidth;
            S.modeHeight = H.placeHeight;
            if (fAgdc) fAgdc->setMode(head, H.placeWidth, H.placeHeight);
            taken = true;
        }
        IOLockUnlock(fPipeLock);
    }
    IOLockUnlock(fDisplayLock);
    if (!taken) {
        OSSafeReleaseNULL(map);
        if (!map) arcxe_trace_write(&fOS, "== pipe: the %s monitor's screen could not be mapped: its pipe has no destination",
                                    headWord(head));
        return false;
    }
    cursorAttachHead(head);
    IOLog("ArcXe: the display pipe's %s screen is ready (%ux%u, stride %u, the %s monitor)\n", headWord(head), H.placeWidth,
          H.placeHeight, H.placeRowBytes, headWord(head));
    arcxe_trace_write(&fOS, "== pipe: the %s monitor's screen is the pipe's %s destination (%ux%u, stride %u, %llu KiB "
                      "mapped)", headWord(head), headWord(head), H.placeWidth, H.placeHeight, H.placeRowBytes,
                      (unsigned long long)(H.placeCapacity >> 10));
    return true;
}

// A further monitor went dark (by hand): its screen is no destination of the pipe's any more, before the video
// memory of its place can become another's. The pointer's lock and state go back to the head's framebuffer.
// Never called with fPipeLock or fDisplayLock held.
void ArcXe::screenDetachHead(uint32_t head)
{
    if (!fPipeLock || head < 1 || head >= ARCXE_DISPLAY_HEADS) return;
    IOLockLock(fPipeLock);
    PipeScreen &S = fScreen[head];
    IOMemoryMap *map = S.map;
    IOService *fb = S.cursorFb;
    const bool had = S.image.base != nullptr;
    // (the copies run under this lock: none is using the mapping now)
    S.map = nullptr;
    S.mapBytes = 0;
    bzero(&S.image, sizeof(S.image));
    S.cursorFb = nullptr;
    bzero(&S.cursorShare, sizeof(S.cursorShare));
    IOLockUnlock(fPipeLock);
    OSSafeReleaseNULL(map);
    if (fb) {
        arcxefb_cursor_share share {};
        share.version = ARCXEFB_CURSOR_SHARE_VERSION;
        share.attach = 0;
        if (const OSSymbol *fn = OSSymbol::withCString(ARCXEFB_FN_CURSOR_SHARE)) {
            fb->callPlatformFunction(fn, false, &share, nullptr, nullptr, nullptr);
            fn->release();
        }
        fb->release();
    }
    if (had && !fOS.stopping)
        arcxe_trace_write(&fOS, "== pipe: the %s monitor's screen is no destination any more (it went dark)", headWord(head));
}

uint32_t ArcXe::agdcSecondsLeft()
{
    if (!fPipeLock) return 0;
    IOLockLock(fPipeLock);
    const uint32_t left = arcxe_metal_seconds_left(&fAgdcSwitch, xe_os_time_us());
    IOLockUnlock(fPipeLock);
    return left;
}

// What the sysctl asks for. The answer is an errno value.
int ArcXe::agdcRequest(uint32_t seconds)
{
    if (!fPipeLock || fOS.stopping) return ENXIO;
    if (seconds && fThread == 1) return EBUSY;      // a bring-up is running: it took the object away and decides anew
    IOLockLock(fPipeLock);
    const bool bootPipe = fPipeBoot;
    IOLockUnlock(fPipeLock);
    if (!seconds && bootPipe) {
        // the boot session's pipe: the object, the framebuffer's mapping and the pipe's permission go together;
        // the accelerator (WindowServer's device) stays, and the pipe's transactions fail from now on
        pipeReset("asked through debug.arcxe_agdc=0");
        return 0;
    }
    IOLockLock(fPipeLock);
    const int was = fAgdcSwitch.published;
    const arcxe_metal_result r = arcxe_metal_request(&fAgdcSwitch, &sAgdcOps, this, seconds, xe_os_time_us());
    const int is = fAgdcSwitch.published;
    char whyNot[96];
    strlcpy(whyNot, fAgdcWhyNot, sizeof(whyNot));
    IOLockUnlock(fPipeLock);
    reapWithdrawn();
    static const char *const why[] = {
        "", "the config of the last bring-up has no pipe=1", "the last bring-up was not asked for by hand",
        "the device is not serving processes", "too long", "the object was not made",
    };
    if (r != ARCXE_METAL_OK) {
        IOLog("ArcXe: no AGDC object: %s%s%s\n", why[r], whyNot[0] ? ": " : "", whyNot);
        arcxe_trace_write(&fOS, "== pipe: AGDC object asked for %u s, refused: %s%s%s", seconds, why[r], whyNot[0] ? ": " : "",
                          whyNot);
    } else if (seconds) {
        IOLog("ArcXe: the AGDC object is %s for %u s\n", was ? "kept" : "made", seconds);
        arcxe_trace_write(&fOS, "== pipe: the AGDC object is %s for %u s", was ? "kept" : "made", seconds);
    } else if (was && !is) {
        IOLog("ArcXe: the AGDC object is taken away (asked)\n");
        arcxe_trace_write(&fOS, "== pipe: the AGDC object is taken away (asked)");
    }
    pipeReport();
    switch (r) {
    case ARCXE_METAL_OK:            return 0;
    case ARCXE_METAL_NOT_ALLOWED:
    case ARCXE_METAL_BOOT_RUN:      return EPERM;
    case ARCXE_METAL_NOT_SERVING:   return ENXIO;
    case ARCXE_METAL_TOO_LONG:      return EINVAL;
    default:                        return EIO;
    }
}

// `ioreg -r -c ArcXe`: ArcXePipe says whether the pipe is allowed, what of it is there, and what has happened.
// The clients as they are now, in the registry (ArcXeClientsNow; 0.21.0). ArcXeClients is the end of the bring-up;
// with every program given a device (ArcXeMTLDriver.allow: a star) what matters is how many hold the card at this
// moment and what they hold. Brought up to date like the pipe's counts: when debug.arcxe_agdc is read.
void ArcXe::clientsReport()
{
    if (!fCoreUsed || !fCore) return;
    struct ArcXeClientsNow now = {};
    coreEnter();
    arcxe_core_clients_now(fCore, &now);
    coreLeave();
    if (OSDictionary *d = OSDictionary::withCapacity(13)) {
        setNumber(d, "Open", now.open, 32);
        setNumber(d, "Limit", now.limit, 32);
        setNumber(d, "RefusedAtTheLimit", now.refusedFull, 32);
        setNumber(d, "Contexts", now.contexts, 32);
        setNumber(d, "SystemMemoryBytes", now.sysmemBytes);
        setNumber(d, "SystemMemoryLimitBytes", now.sysmemLimit);
        setNumber(d, "SystemMemoryPeakBytes", now.sysmemPeak);
        setNumber(d, "SystemMemoryRefusals", now.sysmemRefused, 32);
        setNumber(d, "ReachableVideoMemoryBytes", now.visibleBytes);
        setNumber(d, "ReachableVideoMemoryFreeBytes", now.visibleFree);
        setNumber(d, "ReachableVideoMemoryKeptBytes", now.visibleReserve);
        setNumber(d, "MappedBuffersSentToSystemMemory", now.visibleSpared, 32);
        setNumber(d, "PageTables", now.pageTables, 32);
        setProperty("ArcXeClientsNow", d);
        d->release();
    }
}

void ArcXe::pipeReport()
{
    if (!fPipeLock) return;
    IOLockLock(fPipeLock);
    const arcxe_metal m = fAgdcSwitch;
    const uint32_t left = arcxe_metal_seconds_left(&fAgdcSwitch, xe_os_time_us());
    const bool allowed = fPipeAllowed;
    arcxe_pipe_state sum = fPipeClosed;
    uint32_t whySum[ARCXE_PIPE_WHY_COUNT];
    for (unsigned w = 0; w < ARCXE_PIPE_WHY_COUNT; w++) whySum[w] = fPipeClosedWhy[w];
    uint64_t unknownSets = fPipeClosedUnknownSets;
    uint32_t colorMatrixSets = fPipeClosedColorMatrixSets;
    uint32_t open = 0, queuedNow = 0, lastWhy = 0;
    uint32_t flipSum[4] = { fPipeClosedFlips[0], fPipeClosedFlips[1], fPipeClosedFlips[2], fPipeClosedFlips[3] };
    for (unsigned i = 0; i < ARCXE_PIPE_MAX_CLIENTS; i++) {
        if (!fPipeClients[i]) continue;
        const arcxe_pipe_state *c = &fPipeClients[i]->fPipe.s;
        flipSum[0] += fPipeClients[i]->fPipe.flips; flipSum[1] += fPipeClients[i]->fPipe.flip_missed;
        flipSum[2] += fPipeClients[i]->fPipe.flip_late; flipSum[3] += fPipeClients[i]->fPipe.unflips;
        for (unsigned w = 0; w < ARCXE_PIPE_WHY_COUNT; w++) whySum[w] += fPipeClients[i]->fPipe.why_count[w];
        unknownSets |= fPipeClients[i]->fPipe.unknown_sets;
        colorMatrixSets += fPipeClients[i]->fPipe.color_matrix_sets;
        queuedNow += c->queued;
        lastWhy = c->last_why;
        open++;
        sum.begun += c->begun; sum.ended += c->ended; sum.completed += c->completed; sum.failed += c->failed;
        sum.messages += c->messages; sum.waits += c->waits; sum.waited_busy += c->waited_busy;
        sum.gave_up_busy += c->gave_up_busy; sum.refused += c->refused; sum.dropped += c->dropped; sum.pixels += c->pixels;
    }
    const arcxe_pipe_marks marks = fPipeMarks;
    const uint32_t opens = fPipeOpens, opensRefused = fPipeOpensRefused, classRefusals = fAgdcClassRefusals;
    const uint32_t width = fScreen[0].modeWidth, height = fScreen[0].modeHeight;
    // (each screen's own: how many frames were written to it; the further monitors' sizes and whether they are there)
    uint64_t copiesH[ARCXE_DISPLAY_HEADS], flipsH[ARCXE_DISPLAY_HEADS];
    uint32_t widthH[ARCXE_DISPLAY_HEADS], heightH[ARCXE_DISPLAY_HEADS];
    bool screenH[ARCXE_DISPLAY_HEADS], fbH[ARCXE_DISPLAY_HEADS];
    for (uint32_t h = 0; h < ARCXE_DISPLAY_HEADS; h++) {
        copiesH[h] = fScreen[h].copies;
        flipsH[h] = fScreen[h].flips;
        widthH[h] = fScreen[h].image.width;
        heightH[h] = fScreen[h].image.height;
        screenH[h] = fScreen[h].image.base != nullptr;
        fbH[h] = h && fHeadFb[h] != nullptr;
    }
    const uint64_t copies0 = copiesH[0];
    const bool bootPipe = fPipeBoot;
    const bool agdcGoing = fAgdcGoing != nullptr;
    // (frames shown where they were drawn, 0.22.0)
    const arcxe_pipe_scanouts scanouts = fScanouts;
    const uint64_t flips0 = flipsH[0];
    const uint32_t flipYes = fFlipAnswers[ARCXE_PIPE_MARK_FLIP], flipNo = fFlipAnswers[ARCXE_PIPE_MARK_COPY];
    const uint32_t flipWanted = fFlipAnswers[ARCXE_PIPE_MARK_WANTED], flipCoreRefused = fFlipCoreRefused;
    const int flipCoreLastError = fFlipCoreLastError;
    const uint64_t scanLastAddress = fScanoutLastAddress;
    const uint32_t scanLastW = fScanoutLastWidth, scanLastH = fScanoutLastHeight, scanLastRow = fScanoutLastRow;
    ArcXeGraphicsDeviceControl *d = fAgdc;
    if (d) d->retain();
    IOLockUnlock(fPipeLock);
    ArcXeFlipState flipState;
    bzero(&flipState, sizeof(flipState));
    if (fFlipCfg && fOS.coreLock && !fOS.stopping) {
        coreEnter();
        if (fCoreUsed) arcxe_core_display_flip_state(fCore, &flipState);
        coreLeave();
    }
    displayIrqReport();
    bootReport();
    arcxe_agdc desc;
    bzero(&desc, sizeof(desc));
    if (d) { d->copyDesc(&desc); d->release(); }
    if (OSDictionary *dict = OSDictionary::withCapacity(40)) {
        dict->setObject("ConfigAllows", m.config ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("RunByHand", m.manual ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("Serving", m.serving ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("ClientsAllowed", allowed ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("MarksAllowed", (allowed || bootPipe) ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("AGDCPublished", m.published ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("AGDCObject", d ? kOSBooleanTrue : kOSBooleanFalse);         // fAgdc, as the driver holds it
        dict->setObject("AGDCTerminating", agdcGoing ? kOSBooleanTrue : kOSBooleanFalse);
        dict->setObject("AGDCPersistent", m.persistent ? kOSBooleanTrue : kOSBooleanFalse);
        setNumber(dict, "AGDCSecondsLeftWhenReported", left, 32);
        setNumber(dict, "AGDCPublishes", m.publishes, 32);
        setNumber(dict, "AGDCWithdrawals", m.withdrawals, 32);
        setNumber(dict, "AGDCExpiries", m.expiries, 32);
        setNumber(dict, "AGDCRefused", m.refused, 32);
        setNumber(dict, "AGDCFailed", m.failed, 32);
        setNumber(dict, "AGDCClassRefusals", classRefusals, 32);
        setNumber(dict, "ModeWidth", width, 32);
        setNumber(dict, "ModeHeight", height, 32);
        setNumber(dict, "ScreenFrames", copies0, 64);
        for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) {
            if (!fbH[h]) continue;
            const char *w = headKey(h);
            char key[40];
            snprintf(key, sizeof(key), "%sScreen", w);
            dict->setObject(key, screenH[h] ? kOSBooleanTrue : kOSBooleanFalse);
            snprintf(key, sizeof(key), "%sScreenFrames", w);
            setNumber(dict, key, copiesH[h], 64);
            snprintf(key, sizeof(key), "%sScreenWidth", w);
            setNumber(dict, key, widthH[h], 32);
            snprintf(key, sizeof(key), "%sScreenHeight", w);
            setNumber(dict, key, heightH[h], 32);
        }
        if (m.published) {
            setNumber(dict, "AskedVendor", desc.asked_vendor, 32);
            setNumber(dict, "AskedFramebuffers", desc.asked_fbs, 32);
            setNumber(dict, "AskedEndPoint", desc.asked_endpoint, 32);
            setNumber(dict, "AskedPlanes", desc.asked_planes, 32);
            setNumber(dict, "AskedOtherKinds", desc.asked_other_kinds, 32);
            setNumber(dict, "AskedInit", desc.asked_init, 32);
            setNumber(dict, "AskedUnknown", desc.asked_unknown, 32);
            setNumber(dict, "LastUnknown", desc.last_unknown, 32);
            setNumber(dict, "BadSizes", desc.bad_sizes, 32);
        }
        setNumber(dict, "ClientsOpen", open, 32);
        setNumber(dict, "ClientOpens", opens, 32);
        setNumber(dict, "ClientOpensRefused", opensRefused, 32);
        setNumber(dict, "Begun", sum.begun, 32);
        setNumber(dict, "Ended", sum.ended, 32);
        setNumber(dict, "Completed", sum.completed, 32);
        setNumber(dict, "Failed", sum.failed, 32);
        // (why: one count for each reason a transaction can fail for, arcxe_pipe.h; only those that occurred)
        for (unsigned w = 1; w < ARCXE_PIPE_WHY_COUNT; w++) {
            if (!whySum[w]) continue;
            char key[40];
            snprintf(key, sizeof(key), "Failed%s", arcxe_pipe_why_word(w));
            setNumber(dict, key, whySum[w], 32);
        }
        setNumber(dict, "QueuedNow", queuedNow, 32);
        setString(dict, "LastEndedAs", arcxe_pipe_why_word(lastWhy));
        setNumber(dict, "ReportedAtMs", xe_os_time_us() / 1000, 64);
        setNumber(dict, "Messages", sum.messages, 32);
        setNumber(dict, "WaitedForTheCard", sum.waited_busy, 32);
        setNumber(dict, "GaveUpWaiting", sum.gave_up_busy, 32);
        if (unknownSets) setNumber(dict, "UnknownSetBits", unknownSets, 64);
        setNumber(dict, "ColorMatrixSets", colorMatrixSets, 32);
        setNumber(dict, "Dropped", sum.dropped, 32);
        setNumber(dict, "Refused", sum.refused, 32);
        setNumber(dict, "Pixels", sum.pixels, 64);
        setNumber(dict, "ScreenMiBReadMicroseconds", fScreenReadUs, 64);      // (screenSpeedTest; 0: not run)
        setNumber(dict, "ScreenMiBWriteMicroseconds", fScreenWriteUs, 64);
        setNumber(dict, "ScreenMiBWordWriteMicroseconds", fScreenWordWriteUs, 64);
        setNumber(dict, "SourceMiBReadMicroseconds", fSourceReads ? fSourceReadUs / fSourceReads : 0, 64);
        setNumber(dict, "CopyPasses", fPipeCopyPasses, 64);             // (passes of the worker that completed a frame)
        setNumber(dict, "CopyMicroseconds", fPipeCopyUs, 64);
        setNumber(dict, "CopyLastMicroseconds", fPipeCopyLastUs, 64);
        setNumber(dict, "CopyMaxMicroseconds", fPipeCopyMaxUs, 64);
        // Frames shown where they were drawn (display-flip=1): how many transactions were, how many could be
        // neither flipped nor copied, how many flips the plane was not seen to take; the scanouts named and held;
        // what the marks were answered; and each head's plane and cursor plane as the core has them.
        dict->setObject("FlipConfigured", fFlipCfg ? kOSBooleanTrue : kOSBooleanFalse);
        // (config desktop-family=: what WindowServer's Metal driver is to answer of GPU families; absent: its own answer)
        if (fDesktopFamily) setNumber(dict, "DesktopFamily", fDesktopFamily, 32);
        if (fFlipCfg) {
            uint32_t named = 0;
            for (unsigned i = 0; i < ARCXE_PIPE_SCANOUTS; i++) named += scanouts.s[i].owner != 0;
            setNumber(dict, "Flips", flipSum[0], 32);
            setNumber(dict, "FlipsMissed", flipSum[1], 32);
            setNumber(dict, "FlipsLate", flipSum[2], 32);
            setNumber(dict, "FlipsUndoneByACopy", flipSum[3], 32);
            setNumber(dict, "FlipsFirstScreen", flips0, 64);
            setNumber(dict, "FlipsSecondScreen", flipsH[1], 64);
            if (fbH[2]) setNumber(dict, "FlipsThirdScreen", flipsH[2], 64);
            if (fbH[3]) setNumber(dict, "FlipsFourthScreen", flipsH[3], 64);
            setNumber(dict, "FlipsRefusedByTheCore", flipCoreRefused, 32);
            if (flipCoreRefused) setNumber(dict, "FlipsRefusedLastError", (uint32_t)-flipCoreLastError, 32);
            setNumber(dict, "MarksAnsweredFlip", flipYes, 32);
            setNumber(dict, "MarksAnsweredCopy", flipNo, 32);
            setNumber(dict, "MarksAnsweredNameIt", flipWanted, 32);
            setNumber(dict, "ScanoutCalls", (uint32_t)fScanoutCalls, 32);
            setNumber(dict, "ScanoutCallsNotListenedTo", (uint32_t)fScanoutCallsRefused, 32);
            if (fScanoutCallsRefused) setNumber(dict, "ScanoutCallsNotListenedToWhyBits", fScanoutRefusedWhy, 32);
            setNumber(dict, "ScanoutCallsFailed", (uint32_t)fScanoutCallsFailed, 32);
            if (fScanoutCallsFailed) setNumber(dict, "ScanoutCallsLastError", (uint32_t)fScanoutLastError, 32);
            if (scanLastAddress) {
                char text[96];
                snprintf(text, sizeof(text), "%ux%u, rows of %u bytes, at the card's address %#llx", scanLastW, scanLastH,
                         scanLastRow, (unsigned long long)scanLastAddress);
                setString(dict, "ScanoutLastNamed", text);
            }
            setNumber(dict, "ScanoutsNow", named, 32);
            setNumber(dict, "ScanoutsAdded", scanouts.added, 32);
            setNumber(dict, "ScanoutsRemoved", scanouts.removed, 32);
            setNumber(dict, "ScanoutsRefused", scanouts.refused, 32);
            setNumber(dict, "ScanoutsDropped", scanouts.dropped, 32);
            setNumber(dict, "ScanoutPins", flipState.pins, 32);
            setNumber(dict, "ScanoutUnpins", flipState.unpins, 32);
            setNumber(dict, "ScanoutPinsRefused", flipState.refused, 32);
            setNumber(dict, "ScanoutsPinnedNow", flipState.pinned, 32);
            setNumber(dict, "ScanoutUnpinsDeferred", flipState.deferred, 32);
            setNumber(dict, "CursorPlaneCalls", (uint32_t)fCursorPlaneCalls, 32);
            setNumber(dict, "CursorPlaneTaken", (uint32_t)fCursorPlaneShown, 32);
            for (unsigned h = 0; h < ARCXE_DISPLAY_HEADS; h++) {
                if (h >= 2 && !fbH[h] && !flipState.head[h].active) continue;
                char text[200], key[24];
                snprintf(text, sizeof(text), "%s; the plane shows %s (flips %u, back to its own %u); the cursor plane is %s "
                         "(%u px, at %d,%d; pictures %u, moves %u, on %u, off %u)%s",
                         flipState.head[h].active ? "lit by this driver" : "not lit by this driver",
                         flipState.head[h].flipped ? "a surface's buffer" : "the head's own framebuffer",
                         flipState.head[h].flips, flipState.head[h].unflips, flipState.head[h].cursorOn ? "on" : "off",
                         flipState.head[h].cursorSide, flipState.head[h].cursorX, flipState.head[h].cursorY,
                         flipState.head[h].cursorImages, flipState.head[h].cursorMoves, flipState.head[h].cursorShown,
                         flipState.head[h].cursorHidden,
                         fCursorOnPlane[h] ? "" : "; the framebuffer has not handed it the pointer: frames are copied");
                snprintf(key, sizeof(key), "Flip%sHead", headKey(h));
                setString(dict, key, text);
            }
        }
        setNumber(dict, "Marked", marks.marked, 32);
        setNumber(dict, "Unmarked", marks.unmarked, 32);
        setNumber(dict, "MarksRefused", marks.refused, 32);
        setNumber(dict, "MarksDropped", marks.dropped, 32);
        setProperty("ArcXePipe", dict);
        dict->release();
    }
}

// `ioreg -r -c ArcXe`: ArcXeBootSession, the boot session as it is now (arcxe_boot.h), written whenever it changes.
// Takes the pipe lock and then the boot lock, each alone; not called with either held.
void ArcXe::bootReport()
{
    if (!fPipeLock || !fBootLock) return;
    IOLockLock(fPipeLock);
    const bool bootPipe = fPipeBoot, ready = fPipeReady, mapped = fScreen[0].image.base != nullptr, foreign = fScreenForeign;
    char bootWhyNot[96];
    strlcpy(bootWhyNot, fBootWhyNot, sizeof(bootWhyNot));
    IOLockUnlock(fPipeLock);
    IOLockLock(fBootLock);
    const arcxe_boot boot = fBoot;
    const bool rehearsal = fBootRehearsal;
    IOLockUnlock(fBootLock);
    if (OSDictionary *b = OSDictionary::withCapacity(20)) {
        b->setObject("Active", boot.active ? kOSBooleanTrue : kOSBooleanFalse);
        b->setObject("Rehearsal", rehearsal ? kOSBooleanTrue : kOSBooleanFalse);
        b->setObject("Grant", boot.grant ? kOSBooleanTrue : kOSBooleanFalse);
        b->setObject("Pipe", boot.pipe ? kOSBooleanTrue : kOSBooleanFalse);
        b->setObject("Bound", boot.bound ? kOSBooleanTrue : kOSBooleanFalse);
        b->setObject("Granted", boot.granted ? kOSBooleanTrue : kOSBooleanFalse);
        b->setObject("Over", boot.over ? kOSBooleanTrue : kOSBooleanFalse);
        setNumber(b, "Pid", (uint64_t)(uint32_t)boot.pid, 32);
        setNumber(b, "AGDCClientsAdmitted", boot.admitted[ARCXE_BOOT_AGDC_CLIENT], 32);
        setNumber(b, "AGDCClientsRefused", boot.refused[ARCXE_BOOT_AGDC_CLIENT], 32);
        setNumber(b, "PipeClientsAdmitted", boot.admitted[ARCXE_BOOT_PIPE_CLIENT], 32);
        setNumber(b, "PipeClientsRefused", boot.refused[ARCXE_BOOT_PIPE_CLIENT], 32);
        setNumber(b, "GrantsRefused", boot.refused[ARCXE_BOOT_GRANT], 32);
        setNumber(b, "HolderCloses", boot.holder_closes, 32);
        setNumber(b, "HolderExits", boot.holder_exits, 32);
        setNumber(b, "Ends", boot.ends, 32);
        b->setObject("PipeOfTheSession", bootPipe ? kOSBooleanTrue : kOSBooleanFalse);
        b->setObject("PipeReady", ready ? kOSBooleanTrue : kOSBooleanFalse);
        b->setObject("FramebufferMapped", mapped ? kOSBooleanTrue : kOSBooleanFalse);
        b->setObject("FramebufferOnAnotherAdapter", foreign ? kOSBooleanTrue : kOSBooleanFalse);
        setString(b, "PipeWhyNot", bootWhyNot);
        setProperty("ArcXeBootSession", b);
        b->release();
    }
}

// --- the pipe's clients ---

// Called in the opener's context (newUserClient). The boot session's pipe is for its WindowServer only, from
// the start: IOPresentment opens it while CoreDisplay builds its map, before Metal is asked and before the card
// serves processes. The test's pipe (pipe=1, by hand) is root's.
IOReturn ArcXe::pipeMayOpen(UInt32 type, bool root, task_t task)
{
    if (!fPipeLock || fOS.stopping || type != ARCXE_PIPE_CLIENT_TYPE) return kIOReturnUnsupported;
    IOLockLock(fPipeLock);
    uint32_t open = 0;
    for (unsigned i = 0; i < ARCXE_PIPE_MAX_CLIENTS; i++) open += fPipeClients[i] != nullptr;
    const bool boot = fPipeBoot, allowed = fPipeAllowed;
    IOLockUnlock(fPipeLock);
    uint32_t r;
    if (boot) {
        const arcxe_boot_answer a = bootAdmit(ARCXE_BOOT_PIPE_CLIENT, task, true);
        r = a != ARCXE_BOOT_ADMIT ? ARCXE_KIO_UNSUPPORTED : open >= ARCXE_PIPE_MAX_CLIENTS ? ARCXE_KIO_BUSY : ARCXE_KIO_OK;
        if (a != ARCXE_BOOT_ADMIT) IOLog("ArcXe: a display pipe client refused: %s\n", arcxe_boot_words(a));
    } else {
        r = arcxe_pipe_may_open(allowed ? 1 : 0, root ? 1 : 0, type, open);
    }
    if (r != ARCXE_KIO_OK) {
        IOLockLock(fPipeLock);
        fPipeOpensRefused++;
        IOLockUnlock(fPipeLock);
    }
    return (IOReturn)r;
}

// The fixed destination, for the boot session's WindowServer, once the bring-up has checked and mapped it.
// Called with the pipe lock held (fBootLock is a leaf).
// (stores that went to write-combining memory are in the card's memory when this returns)

int ArcXe::pipeScreenForTask(task_t task, int pid, uint32_t index, arcxe_pipe_image *out, bool write)
{
    // (index: which pipe the client is, the framebuffer's place in the AGDC object's list. The second monitor's
    // screen is there only while that monitor is lit: until then its pipe's transactions have no destination.)
    if (!out || index >= ARCXE_DISPLAY_HEADS || !fPipeBoot || !fPipeReady || !fScreen[index].image.base || !bootOwns(task, pid))
        return -1;
    PipeScreen &S = fScreen[index];
    *out = S.image;
    if (write) S.copies++;
    // The screen has a pointer on it that ArcXeFB draws: the frame is written under that pointer's lock and with
    // the pointer on its rows (pipeOpRelease gives the lock back). Only for the image that is written: a
    // transaction that names the screen as its source too must not take the lock twice.
    if (write && S.cursorShare.lock && S.cursorShare.cursor) {
        IOLockLock((IOLock *)S.cursorShare.lock);
        out->overlay = S.cursorShare.cursor;
        out->held[0] = S.cursorShare.lock;
    }
    return 0;
}

// ... and how fast is a frame's surface read through the kernel's mapping of it? A MiB of each of the first
// sixteen frames, into plain memory.
void ArcXe::sourceSpeedProbe(const arcxe_pipe_image *im)
{
    const size_t mib = 1u << 20;
    if (fSourceReads >= 16 || !fProbe || !im->base || im->bytes < mib) return;
    const uint64_t t0 = xe_os_time_us();
    memcpy(fProbe, im->base, mib);
    const uint64_t us = xe_os_time_us() - t0;
    fSourceReadUs += us ? us : 1;
    fSourceReads++;
}

// How fast is the screen's memory through the pipe's mapping? A MiB of it read into plain memory and written back
// as it was (nothing on the screen changes), each timed. Write-combining memory takes a MiB in well under a
// millisecond; uncached, in about thirty. Under the pipe's lock and the pointer's, so that nobody draws meanwhile.
void ArcXe::screenSpeedTest()
{
    const size_t mib = 1u << 20;
    if (!fProbe) fProbe = (uint8_t *)IOMallocAligned(mib, PAGE_SIZE);
    if (!fProbe) return;
    uint64_t rd = 0, wr = 0;
    IOLockLock(fPipeLock);
    if (fPipeReady && fScreen[0].image.base && fScreen[0].image.bytes >= mib) {
        IOLock *pointer = (IOLock *)fScreen[0].cursorShare.lock;
        if (pointer) IOLockLock(pointer);
        const uint64_t t0 = xe_os_time_us();
        memcpy(fProbe, fScreen[0].image.base, mib);
        const uint64_t t1 = xe_os_time_us();
        memcpy(fScreen[0].image.base, fProbe, mib);
        arcxe_sfence();
        const uint64_t t2 = xe_os_time_us();
        arcxe_screen_copy(fScreen[0].image.base, fProbe, mib);          // (the same again, as the pipe writes it)
        arcxe_sfence();
        const uint64_t t3 = xe_os_time_us();
        if (pointer) IOLockUnlock(pointer);
        rd = t1 - t0; wr = t2 - t1;
        fScreenReadUs = rd ? rd : 1; fScreenWriteUs = wr ? wr : 1;
        fScreenWordWriteUs = t3 - t2 ? t3 - t2 : 1;
    }
    IOLockUnlock(fPipeLock);
    if (!rd && !wr) return;
    IOLog("ArcXe: the screen's memory through the pipe's mapping: a MiB read in %llu us (memcpy), written in %llu us "
          "(memcpy) and in %llu us (64-bit stores)\n", rd, wr, fScreenWordWriteUs);
    arcxe_trace_write(&fOS, "== pipe: the screen's memory: a MiB read in %llu us, written in %llu us by memcpy and in %llu us "
                      "by 64-bit stores (a frame is %llu KiB)", rd, wr, fScreenWordWriteUs,
                      (unsigned long long)(((uint64_t)fScreen[0].image.bytes_per_row * fScreen[0].image.height) >> 10));
}

// Tells ArcXeFB that the pipe writes a screen's frames from now on, and takes the pointer's lock and state of that
// screen's framebuffer. Never called with fPipeLock held: the framebuffer takes its own lock for it.
void ArcXe::cursorAttachHead(uint32_t head)
{
    if (head >= ARCXE_DISPLAY_HEADS) return;
    IOService *fb = copyFramebufferOfHead(head);
    if (!fb) return;
    arcxefb_cursor_share share {};
    share.version = ARCXEFB_CURSOR_SHARE_VERSION;
    share.attach = 1;
    const OSSymbol *fn = OSSymbol::withCString(ARCXEFB_FN_CURSOR_SHARE);
    const IOReturn r = fn ? fb->callPlatformFunction(fn, false, &share, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
    OSSafeReleaseNULL(fn);
    bool taken = false;
    if (r == kIOReturnSuccess && share.lock && share.cursor) {
        IOLockLock(fPipeLock);
        if (fPipeReady && fScreen[head].image.base && !fScreen[head].cursorFb) {
            fScreen[head].cursorShare = share;
            fScreen[head].cursorFb = fb;
            taken = true;
        }
        IOLockUnlock(fPipeLock);
    }
    IOLog("ArcXe: the pointer on the pipe's %s%sscreen: %s (%#x)\n", head ? headWord(head) : "", head ? " " : "",
          taken ? "ArcXeFB's, drawn with each frame" : "not shared by the framebuffer", r);
    arcxe_trace_write(&fOS, "== pipe: the pointer%s%s%s: %s (%#x)", head ? " on the " : "", head ? headWord(head) : "",
                      head ? " monitor" : "", taken ? "ArcXeFB's, drawn with each frame" : "not shared", r);
    if (!taken) {
        if (r == kIOReturnSuccess) {            // (said yes and the pipe went meanwhile: take the word back)
            share.attach = 0;
            if (const OSSymbol *fn2 = OSSymbol::withCString(ARCXEFB_FN_CURSOR_SHARE)) {
                fb->callPlatformFunction(fn2, false, &share, nullptr, nullptr, nullptr);
                fn2->release();
            }
        }
        fb->release();
    }
}

// ... for the first screen (on), or no longer for any (off): the pointers' locks and states are given back.
void ArcXe::cursorAttach(bool on)
{
    if (on) {
        cursorAttachHead(0);
        return;
    }
    for (uint32_t head = 0; head < ARCXE_DISPLAY_HEADS; head++) {
        IOLockLock(fPipeLock);
        IOService *fb = fScreen[head].cursorFb;
        fScreen[head].cursorFb = nullptr;
        bzero(&fScreen[head].cursorShare, sizeof(fScreen[head].cursorShare));
        IOLockUnlock(fPipeLock);
        if (!fb) continue;
        arcxefb_cursor_share share {};
        share.version = ARCXEFB_CURSOR_SHARE_VERSION;
        share.attach = 0;
        if (const OSSymbol *fn = OSSymbol::withCString(ARCXEFB_FN_CURSOR_SHARE)) {
            fb->callPlatformFunction(fn, false, &share, nullptr, nullptr, nullptr);
            fn->release();
        }
        fb->release();
    }
}

bool ArcXe::pipeClientOpen(ArcXePipeClient *client)
{
    bool ok = false;
    IOLockLock(fPipeLock);
    const bool boot = fPipeBoot && bootOwns(client->task(), client->pid());
    if (!fOS.stopping && (boot || (!fPipeBoot && fPipeAllowed))) {
        for (unsigned i = 0; i < ARCXE_PIPE_MAX_CLIENTS && !ok; i++) {
            if (!fPipeClients[i]) {
                fPipeClients[i] = client;
                arcxe_pipe_client_init(&client->fPipe, (uint64_t)(uintptr_t)client->task());
                if (boot) {
                    client->fPipe.destination = ARCXE_PIPE_DESTINATION_FB;
                    // (a pipe for each framebuffer the session's AGDC object names)
                    if (fAgdc) client->fPipe.pipes = fAgdc->framebuffers();
                }
                fPipeOpens++;
                ok = true;
            }
        }
    }
    if (!ok) fPipeOpensRefused++;
    IOLockUnlock(fPipeLock);
    return ok;
}

void ArcXe::pipeClientClose(ArcXePipeClient *client)
{
    if (!fPipeLock) return;
    IOLockLock(fPipeLock);
    for (unsigned i = 0; i < ARCXE_PIPE_MAX_CLIENTS; i++) {
        if (fPipeClients[i] != client) continue;
        fPipeClients[i] = nullptr;
        arcxe_pipe_close(&client->fPipe);
        const arcxe_pipe_state *c = &client->fPipe.s;
        fPipeClosed.begun += c->begun; fPipeClosed.ended += c->ended; fPipeClosed.completed += c->completed;
        fPipeClosed.failed += c->failed; fPipeClosed.messages += c->messages; fPipeClosed.waits += c->waits;
        fPipeClosed.waited_busy += c->waited_busy; fPipeClosed.gave_up_busy += c->gave_up_busy;
        fPipeClosed.refused += c->refused; fPipeClosed.dropped += c->dropped; fPipeClosed.pixels += c->pixels;
        for (unsigned w = 0; w < ARCXE_PIPE_WHY_COUNT; w++) fPipeClosedWhy[w] += client->fPipe.why_count[w];
        fPipeClosedUnknownSets |= client->fPipe.unknown_sets;
        fPipeClosedColorMatrixSets += client->fPipe.color_matrix_sets;
        fPipeClosedFlips[0] += client->fPipe.flips; fPipeClosedFlips[1] += client->fPipe.flip_missed;
        fPipeClosedFlips[2] += client->fPipe.flip_late; fPipeClosedFlips[3] += client->fPipe.unflips;
    }
    IOLockUnlock(fPipeLock);
}

void ArcXe::pipeKick(uint32_t after_us)
{
    if (!fPipeCall || fOS.stopping) return;
    if (!after_us) {
        thread_call_enter(fPipeCall);
        return;
    }
    AbsoluteTime deadline;
    clock_interval_to_deadline(after_us, kMicrosecondScale, &deadline);
    thread_call_enter_delayed(fPipeCall, deadline);
}

// The pipe's work, on its own thread call: every client's transactions that have ended, oldest first.
void ArcXe::pipeWorkEntry(thread_call_param_t p0, thread_call_param_t)
{
    ArcXe *me = (ArcXe *)p0;
    uint32_t again = 0;
    bool joinSoon = false;
    // (asleep: the screens are the card's memory, which has no power; the wake kicks the work again)
    if (me->fAsleep) return;
    IOLockLock(me->fPipeLock);
    for (unsigned i = 0; i < ARCXE_PIPE_MAX_CLIENTS; i++) {
        ArcXePipeClient *c = me->fPipeClients[i];
        uint32_t wait = 0;
        if (!c) continue;
        // (how long the copies take: the one number that says whether the screen's memory is written at speed)
        const uint32_t before = c->fPipe.s.completed;
        const uint64_t t0 = xe_os_time_us();
        arcxe_pipe_work(&c->fPipe, &sPipeOps, c, &me->fPipeMarks, t0, mach_absolute_time(), &wait);
        if (c->fPipe.s.completed != before) {
            const uint64_t us = xe_os_time_us() - t0;
            me->fPipeCopyUs += us;
            me->fPipeCopyLastUs = us;
            if (us > me->fPipeCopyMaxUs) me->fPipeCopyMaxUs = us;
            me->fPipeCopyPasses++;
            if (me->fJoinPending && !me->fJoinFrameSeen) joinSoon = me->fJoinFrameSeen = true;
        }
        if (wait && (!again || wait < again)) again = wait;
    }
    const bool withdraw = me->fBootWithdrawPending, traceGrant = me->fGrantTracePending;
    const int grantPid = me->fGrantTracePid;
    me->fBootWithdrawPending = me->fGrantTracePending = false;
    IOLockUnlock(me->fPipeLock);
    if (again) me->pipeKick(again);
    if (joinSoon) me->joinLater(5);         // (display-modes=1: WindowServer composites; its displays are set up)
    // What a client's call may not do itself: write the trace (a file write in WindowServer's context is checked
    // against its sandbox, which refuses it) and withdraw (a synchronous termination waits for the calls of the
    // clients it ends). Here, on the worker's own thread, both are safe.
    if (traceGrant && !me->fOS.stopping)
        arcxe_trace_write(&me->fOS, "== metal: WindowServer (pid %d) took the boot session's one-shot grant", grantPid);
    if (withdraw && !me->fOS.stopping) {
        // What it had done with the device, and whether the card was still on the bus when it went: a WindowServer
        // that died because the card vanished, and one that died while the card answered, are different problems.
        char words[200];
        arcxe_link_words(&me->fOS, words, sizeof(words), true);
        arcxe_trace_write(&me->fOS, "== boot: the session's WindowServer has gone: its objects are withdrawn (it had "
                          "%d connection(s), %d call(s), %d failed; last call %#x, last failure %#x error %d; %s)",
                          (int)me->fSessOpens, (int)me->fSessCalls, (int)me->fSessFails, (unsigned)me->fSessLastNr,
                          (unsigned)me->fSessLastFailNr, (int)me->fSessLastErr, words);
        me->bootWithdraw("WindowServer went away");
        // desktop=1's brake: how long that WindowServer had the device, counted in the guard's file.
        if (me->fDesktop && me->fGrantUs) {
            const uint64_t livedMs = (xe_os_time_us() - me->fGrantUs) / 1000;
            const uint32_t before = me->fDesktopEarlyEnds, after = arcxe_desktop_after_end(before, livedMs);
            me->fGrantUs = 0;
            me->fDesktopEarlyEnds = after;
            int err = 0;
            if (after != before) {
                char line[32];
                const size_t n = arcxe_desktop_guard_line(line, after);
                err = arcxe_replace_small(ARCXE_DESKTOP_GUARD_PATH, line, n);
            }
            arcxe_trace_write(&me->fOS, "== desktop: the session's WindowServer left %llu.%03llu s after it took the "
                              "device%s (early ends in a row: %u -> %u%s)", livedMs / 1000, livedMs % 1000,
                              livedMs < ARCXE_DESKTOP_EARLY_MS ? ": EARLY" : "", before, after,
                              err ? ", the guard's file could not be written" : "");
        }
    }
}

void ArcXe::beatStart(uint32_t seconds)
{
    if (!fBeatCall) fBeatCall = thread_call_allocate_with_options(&ArcXe::beatEntry, this, THREAD_CALL_PRIORITY_KERNEL,
                                                                 THREAD_CALL_OPTIONS_ONCE);
    if (!fBeatCall) return;
    fBeatUntilMs = seconds * 1000;
    fBeatTicks = 0;
    fBeatLast[0] = 0;
    fBeatDumped = false;
    arcxe_trace_write(&fOS, "  heartbeat: every second until %u s of uptime, the root port only (nothing of the card "
                      "is read); a line when it changes and every 5 s", seconds);
    thread_call_enter(fBeatCall);
}

void ArcXe::beatEntry(thread_call_param_t p0, thread_call_param_t)
{
    ArcXe *me = (ArcXe *)p0;
    thread_call_t call = me->fBeatCall;             // (stop() clears the member before it cancels and frees)
    if (me->fOS.stopping || !call) return;
    const uint32_t now = (uint32_t)(xe_os_time_us() / 1000);
    char words[200];
    uint16_t devsta = 0xffff;
    arcxe_link_words(&me->fOS, words, sizeof(words), false, &devsta);
    const bool changed = strncmp(words, me->fBeatLast, sizeof(me->fBeatLast)) != 0;
    if (changed || (me->fBeatTicks % 5) == 0)
        arcxe_trace_write(&me->fOS, "  heartbeat %s: %s", changed ? "(changed)" : "", words);
    strlcpy(me->fBeatLast, words, sizeof(me->fBeatLast));
    // The root port reports an error (Device Status: correctable, non-fatal, fatal): said once, and nothing of the
    // card is read. (0.14.2 read the card's and its ports' configuration space here: on the A750 the card was then
    // gone from the bus every time, each read waited for a completion timeout, and every such boot died within a
    // second of it. Reads of a device that is gone are the one thing a driver can add to that.)
    if (devsta != 0xffff && (devsta & 0x7) && !me->fBeatDumped) {
        me->fBeatDumped = true;
        arcxe_trace_write(&me->fOS, "  heartbeat: the root port reports a PCIe error (Device Status %04x: %s%s%s); "
                          "nothing of the card is read", devsta, (devsta & 4) ? "fatal " : "",
                          (devsta & 2) ? "non-fatal " : "", (devsta & 1) ? "correctable" : "");
    }
    me->fBeatTicks++;
    if (now >= me->fBeatUntilMs) {
        arcxe_trace_write(&me->fOS, "  heartbeat: done after %u samples", me->fBeatTicks);
        return;
    }
    uint64_t deadline;
    clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
    if (!me->fOS.stopping) thread_call_enter_delayed(call, deadline);
}

// A surface by its ID, for the client's task, with its memory wired and mapped: IOSurface's own functions
// (arcxe_agdc_class.h). im->held: the surface, its memory, the mapping, for the release.
static int pipeOpSurface(void *ctx, uint64_t, uint32_t id, int write, struct arcxe_pipe_image *im)
{
    ArcXePipeClient *client = (ArcXePipeClient *)ctx;
    if (id == ARCXE_PIPE_DESTINATION_FB)
        return client && client->owner() ? client->owner()->pipeScreenForTask(client->task(), client->pid(), client->fPipe.index,
                                                                              im, write != 0) : -1;
    IOSurfaceRoot *root = arcxe_iosurface_root();
    if (!root || !id) return -1;
    IOSurface *s = arcxe_iosurface_lookup(root, id, client->task());
    if (!s) return -1;
    IOMemoryDescriptor *md = nullptr;
    IOMemoryMap *map = nullptr;
    bool prepared = false, ok = false;
    do {
        if (arcxe_iosurface_protection(s)) break;                       // protected content is not copied
        if (arcxe_iosurface_plane_count(s) > 1) break;                  // a planar surface is not BGRA
        md = arcxe_iosurface_memory(s);
        if (!md) break;
        md->retain();
        const uint64_t width = arcxe_iosurface_plane_width(s, 0), height = arcxe_iosurface_plane_height(s, 0);
        const uint64_t row = arcxe_iosurface_plane_bytes_per_row(s, 0);
        const uint64_t offset = arcxe_iosurface_aligned_offset(s) + arcxe_iosurface_plane_offset(s, 0);
        const uint64_t length = md->getLength();
        if (!width || !height || width > 16384 || height > 16384 || row < width * 4 || row > (1u << 20)) break;
        if (offset > length || row * (height - 1) + width * 4 > length - offset) break;
        if (md->prepare() != kIOReturnSuccess) break;                   // pageable memory: wired for the copy
        prepared = true;
        map = md->map(write ? 0 : kIOMapReadOnly);
        if (!map || !map->getVirtualAddress()) break;
        bzero(im, sizeof(*im));
        im->base = (uint8_t *)map->getVirtualAddress() + offset;
        im->bytes = length - offset;
        im->width = (uint32_t)width;
        im->height = (uint32_t)height;
        im->bytes_per_row = (uint32_t)row;
        im->format = arcxe_iosurface_format(s);
        im->id = id;
        im->held[0] = s;
        im->held[1] = md;
        im->held[2] = map;
        ok = true;
        if (!write && client->owner()) client->owner()->sourceSpeedProbe(im);
    } while (false);
    if (ok) return 0;
    OSSafeReleaseNULL(map);
    if (prepared) md->complete();
    OSSafeReleaseNULL(md);
    ((OSObject *)s)->release();
    return -1;
}

static void pipeOpRelease(void *, uint64_t, struct arcxe_pipe_image *im)
{
    if (im->id == ARCXE_PIPE_DESTINATION_FB) {              // the screen: nothing of IOSurface's is held for it
        arcxe_sfence();
        if (im->overlay && im->held[0]) IOLockUnlock((IOLock *)im->held[0]);     // (pipeScreenForTask took it)
        bzero(im, sizeof(*im));
        return;
    }
    IOMemoryMap *map = (IOMemoryMap *)im->held[2];
    IOMemoryDescriptor *md = (IOMemoryDescriptor *)im->held[1];
    OSObject *s = (OSObject *)im->held[0];
    if (map) map->release();
    if (md) { md->complete(); md->release(); }
    if (s) s->release();
    bzero(im, sizeof(*im));
}

static int pipeOpMessage(void *ctx, uint64_t, const uint64_t words[ARCXE_PIPE_MESSAGE_WORDS])
{
    return ((ArcXePipeClient *)ctx)->sendWords(words);
}

// Frames shown where they were drawn (arcxe_pipe.h): the three are asked with the pipe lock held.
static int pipeOpFlip(void *ctx, uint64_t, uint32_t index, uint32_t surface, const struct arcxe_pipe_rect *sr,
                      const struct arcxe_pipe_rect *dr)
{
    ArcXePipeClient *client = (ArcXePipeClient *)ctx;
    return client && client->owner() ? client->owner()->pipeFlip(client->task(), client->pid(), index, surface, sr, dr) :
                                       ARCXE_PIPE_FLIP_COPY;
}

static int pipeOpFlipDone(void *ctx, uint64_t, uint32_t index)
{
    ArcXePipeClient *client = (ArcXePipeClient *)ctx;
    return client && client->owner() ? client->owner()->pipeFlipDone(index) : 1;
}

static void pipeOpUnflip(void *ctx, uint64_t, uint32_t index)
{
    ArcXePipeClient *client = (ArcXePipeClient *)ctx;
    if (client && client->owner()) client->owner()->pipeUnflip(index);
}

const arcxe_pipe_ops ArcXe::sPipeOps = { &pipeOpSurface, &pipeOpRelease, &pipeOpMessage, &pipeOpFlip, &pipeOpFlipDone,
                                         &pipeOpUnflip };
_Static_assert(ARCXE_PIPE_SCANOUTS == ARCXE_SCANOUT_SLOTS, "the pipe's table has a place for each of the core's slots");
_Static_assert(ARCXE_DOOR_SCANOUT != ARCXE_DOOR_WS_ONCE && ARCXE_DOOR_SCANOUT != ARCXE_DOOR_MARK && ARCXE_DOOR_SCANOUT != ARCXE_DOOR_AGDC &&
               ARCXE_DOOR_MARK != ARCXE_DOOR_WS_ONCE && ARCXE_DOOR_AGDC != ARCXE_DOOR_WS_ONCE,
               "each of the door's calls has a number of its own");

// A transaction of the boot session's WindowServer puts a surface on screen `index`: shown where the card drew it,
// if the Metal driver has named the buffer (a scanout) and the head can be pointed at it. Called with the pipe lock
// held; the core is entered under it (nothing takes the two the other way round).
int ArcXe::pipeFlip(task_t task, int pid, uint32_t index, uint32_t surface, const arcxe_pipe_rect *sr, const arcxe_pipe_rect *dr)
{
    if (!fFlipCfg || index >= ARCXE_DISPLAY_HEADS || !fPipeBoot || !fPipeReady || !fScreen[index].image.base ||
        (index == 0 && fScreenForeign) || !bootOwns(task, pid))
        return ARCXE_PIPE_FLIP_COPY;
    arcxe_pipe_scanout *e = arcxe_pipe_scanout_find(&fScanouts, (uint64_t)(uintptr_t)task, surface);
    // (a surface the pipe is handed for the screen and has no buffer named for: its next mark says so)
    if (!e) arcxe_pipe_shown_note(&fPipeShown, (uint64_t)(uintptr_t)task, surface);
    const int plan = arcxe_pipe_flip_plan(e, sr, dr);
    if (plan != ARCXE_PIPE_FLIP_SHOWN) return plan;
    int r = -ENODEV;
    if (fCursorOnPlane[index]) {            // (else the pointer is in the screen's own memory: frames go there)
        coreEnter();
        if (fCoreUsed) r = arcxe_core_display_flip(fCore, index, e->slot);
        coreLeave();
    }
    if (!r) {
        fScreen[index].flipped = true;
        fScreen[index].flips++;
        return ARCXE_PIPE_FLIP_SHOWN;
    }
    fFlipCoreRefused++;
    fFlipCoreLastError = r;
    return e->behind ? ARCXE_PIPE_FLIP_NOTHING : ARCXE_PIPE_FLIP_COPY;
}

int ArcXe::pipeFlipDone(uint32_t index)
{
    if (index >= ARCXE_DISPLAY_HEADS) return 1;
    coreEnter();
    const int done = fCoreUsed ? arcxe_core_display_flip_done(fCore, index) : 1;
    coreLeave();
    return done;
}

// A frame was copied into the screen's own memory: the plane shows that memory, not the buffer of an earlier flip.
void ArcXe::pipeUnflip(uint32_t index)
{
    if (index >= ARCXE_DISPLAY_HEADS || !fScreen[index].flipped) return;
    fScreen[index].flipped = false;
    coreEnter();
    if (fCoreUsed) arcxe_core_display_unflip(fCore, index);
    coreLeave();
}

// A process's scanouts go (it closed the connection it named them through, or ended), or everybody's (task NULL:
// the pipe is taken away). The core lets go of each buffer; a head that shows one shows its own framebuffer first.
void ArcXe::scanoutsDrop(task_t task)
{
    if (!fPipeLock) return;
    uint32_t slots[ARCXE_PIPE_SCANOUTS];
    IOLockLock(fPipeLock);
    const unsigned n = arcxe_pipe_scanouts_drop(&fScanouts, (uint64_t)(uintptr_t)task, slots);
    arcxe_pipe_shown_drop(&fPipeShown, (uint64_t)(uintptr_t)task);
    if (n) for (uint32_t h = 0; h < ARCXE_DISPLAY_HEADS; h++) fScreen[h].flipped = false;
    IOLockUnlock(fPipeLock);
    if (!n || !fOS.coreLock) return;
    coreEnter();
    if (fCoreUsed) for (unsigned i = 0; i < n; i++) arcxe_core_scanout_unpin(fCore, slots[i]);
    coreLeave();
}

// The pointer, from ArcXeFB (arcxe_bridge.h, ARCXE_FN_CURSOR): onto the head's cursor plane, when frames may be
// shown from buffers the software pointer is not in. Success: the plane has it. Anything else: the framebuffer
// draws the pointer itself, as before.
IOReturn ArcXe::cursorForFb(ArcXeCursor *io)
{
    if (!io || io->version != ARCXE_CURSOR_VERSION || io->head >= ARCXE_DISPLAY_HEADS) return kIOReturnBadArgument;
    if (!fFlipCfg || !fDisplayLock || fOS.stopping) {
        fCursorOnPlane[io->head] = false;
        return kIOReturnUnsupported;
    }
    if (fAsleep) {                                  // (never wait for a wake: see fAsleep)
        fCursorOnPlane[io->head] = false;
        return kIOReturnNotReady;
    }
    if (io->image && (!io->width || !io->height || io->width > 256 || io->height > 256)) return kIOReturnBadArgument;
    OSIncrementAtomic(&fCursorPlaneCalls);
    if (!coreEnterIfAwake()) {
        fCursorOnPlane[io->head] = false;
        return kIOReturnNotReady;
    }
    int r = -ENODEV;
    if (fCoreUsed) {
        ArcXeFlipState st;
        arcxe_core_display_flip_state(fCore, &st);
        if (st.head[io->head].active) {
            r = 0;
            // (also when the core has none: it was made anew since the framebuffer last handed one over)
            if (io->imageChanged || !st.head[io->head].cursorSide)
                r = arcxe_core_display_cursor_image(fCore, io->head, io->image, io->width, io->height);
            if (!r) r = arcxe_core_display_cursor_move(fCore, io->head, io->x, io->y, io->visible != 0);
        }
    }
    coreLeave();
    fCursorOnPlane[io->head] = r == 0;
    if (r) return r == -ENODEV ? kIOReturnNotReady : kIOReturnError;
    OSIncrementAtomic(&fCursorPlaneShown);
    return kIOReturnSuccess;
}

// The boot session's one Metal device grant (arcxe_boot.h), asked for by the bundle's gate in WindowServer through
// the accelerator's client. Its windowserver-at-boot=1 mark was removed before anything was published; nothing is
// read or written here but kernel memory (the trace line is the worker's: WindowServer's sandbox refuses the file).
// *holder: this connection is the grant's, which the bundle keeps open for the process's life; its death is the
// process's end (grantHolderClosed).
IOReturn ArcXe::windowServerOnce(IOExternalMethodArguments *args, task_t task, int pid, bool *holder)
{
    if (!args || args->scalarInputCount || args->scalarOutputCount < 1 || !args->scalarOutput)
        return kIOReturnBadArgument;
    if (!fMetalLock || !fPipeLock || fOS.stopping || fThread == 1 || !fServing)
        return kIOReturnNotReady;

    int err = 0;
    IOLockLock(fMetalLock);
    const bool published = fMetal.published && fMetal.persistent;
    IOLockUnlock(fMetalLock);
    IOLockLock(fPipeLock);
    const bool pipeOk = !fPipeBoot || fPipeReady;           // a session's pipe that is not ready: no device either
    IOLockUnlock(fPipeLock);
    arcxe_boot_answer a = ARCXE_BOOT_ADMIT;
    if (!published)
        err = ENXIO;
    else if (!pipeOk)
        err = EAGAIN;
    else if ((a = bootAdmit(ARCXE_BOOT_GRANT, task, true)) != ARCXE_BOOT_ADMIT)
        err = a == ARCXE_BOOT_OTHER_PROCESS || a == ARCXE_BOOT_NOT_WINDOWSERVER ? EPERM : ENOENT;
    if (!err) {
        *holder = true;
        IOLockLock(fPipeLock);
        fGrantTracePending = true;
        fGrantTracePid = pid;
        fGrantUs = xe_os_time_us();
        IOLockUnlock(fPipeLock);
        pipeKick();
        IOLog("ArcXe: WindowServer (pid %d) took the boot session's one-shot Metal grant\n", pid);
    } else {
        IOLog("ArcXe: the one-shot Metal grant refused to pid %d: error %d (%s)\n", pid, err,
              err == EAGAIN ? "the session's display pipe is not ready" : err == ENXIO ? "no boot service" : arcxe_boot_words(a));
    }
    args->scalarOutput[0] = (uint64_t)err;
    args->scalarOutputCount = 1;
    return kIOReturnSuccess;
}

// The grant's connection has closed. died: IOKit said its last send right went away (clientDied), as it does when
// the process ends. Only that, with the process gone or exiting, is WindowServer's end: then the session is over
// and its objects are withdrawn, by the worker, after this close has returned. Anything else (a close while the
// process lives, a withdrawal that stops the client) changes nothing. Never waits, never terminates anything.
void ArcXe::grantHolderClosed(task_t task, int pid, bool died)
{
    if (!fBootLock) return;
    bool alive = true;
    if (died) {
        alive = false;
        if (proc_t p = proc_find(pid)) {
            alive = !proc_exiting(p);
            proc_rele(p);
        }
    }
    IOLockLock(fBootLock);
    const int end = arcxe_boot_holder_closed(&fBoot, (uint64_t)(uintptr_t)task, pid, died ? 1 : 0, alive ? 1 : 0);
    IOLockUnlock(fBootLock);
    bootReport();
    IOLog("ArcXe: the boot grant's connection of pid %d %s (the process is %s)%s\n", pid, died ? "died" : "was closed",
          alive ? "alive" : "gone or exiting", end ? ": WindowServer has gone, the session's objects will be withdrawn" : "");
    if (!end || !fPipeLock) return;
    IOLockLock(fPipeLock);
    fBootWithdrawPending = true;
    IOLockUnlock(fPipeLock);
    pipeKick();
}

// Is this the process the session is for: WindowServer, or in a rehearsal only the test program arcxe-rehearse.
bool ArcXe::bootNameMatches(const char *name)
{
    IOLockLock(fBootLock);
    const bool rehearsal = fBootRehearsal;
    IOLockUnlock(fBootLock);
    return !strncmp(name, rehearsal ? "arcxe-rehearse" : "WindowServer", 32);
}

// Asked in the opener's own context (newUserClient, start, an external method): the opener's pid and name are
// the current process's. commit: admit and bind; otherwise only say what would be answered.
arcxe_boot_answer ArcXe::bootAdmit(arcxe_boot_part part, task_t task, bool commit)
{
    if (!fBootLock || !task || task != current_task()) return ARCXE_BOOT_NOT_WINDOWSERVER;
    char name[32] = "";
    proc_selfname(name, sizeof(name));
    const int pid = proc_selfpid();
    const int windowServer = bootNameMatches(name);
    IOLockLock(fBootLock);
    const arcxe_boot_answer a = commit ? arcxe_boot_admit(&fBoot, part, (uint64_t)(uintptr_t)task, pid, windowServer) :
                                         arcxe_boot_check(&fBoot, part, (uint64_t)(uintptr_t)task, pid, windowServer);
    const bool counted = commit && fBoot.active;
    IOLockUnlock(fBootLock);
    if (counted) bootReport();
    return a;
}

bool ArcXe::bootOwns(task_t task, int pid)
{
    if (!fBootLock) return false;
    IOLockLock(fBootLock);
    const bool owns = arcxe_boot_owns(&fBoot, (uint64_t)(uintptr_t)task, pid) != 0;
    IOLockUnlock(fBootLock);
    return owns;
}

// May this process (not an administrator's) open the device through the accelerator? Only the boot session's
// WindowServer, or a WindowServer the session would still give its grant to: no config switch for any user.
bool ArcXe::bootDeviceAdmits(task_t task)
{
    if (!fBootLock || !task || task != current_task()) return false;
    const int pid = proc_selfpid();
    char name[32] = "";
    proc_selfname(name, sizeof(name));
    const int windowServer = bootNameMatches(name);
    IOLockLock(fBootLock);
    const bool ok = arcxe_boot_owns(&fBoot, (uint64_t)(uintptr_t)task, pid) ||
                    arcxe_boot_check(&fBoot, ARCXE_BOOT_GRANT, (uint64_t)(uintptr_t)task, pid, windowServer) == ARCXE_BOOT_ADMIT;
    IOLockUnlock(fBootLock);
    return ok;
}

// --- the door (arcxe_pipe.h): the test program's way to the AGDC object's attributes, and the Metal driver's to
// the marks, through ArcXeUserClient ---

uint64_t ArcXe::doorRegistryID(void *ctx, uint64_t object)
{
    return ((ArcXeGraphicsDeviceControl *)ctx)->registryIDOf(object);
}

void ArcXe::pipeMarksDrop(task_t task)
{
    if (!fPipeLock) return;
    IOLockLock(fPipeLock);
    arcxe_pipe_marks_drop(&fPipeMarks, (uint64_t)(uintptr_t)task);
    IOLockUnlock(fPipeLock);
    if (task) scanoutsDrop(task);       // (what it named through the same door goes with it)
    pipeKick();
}

IOReturn ArcXe::door(uint32_t selector, IOExternalMethodArguments *args, task_t task, bool admin, bool *marked)
{
    if (!fPipeLock || fOS.stopping) return kIOReturnUnsupported;
    if (selector == ARCXE_DOOR_MARK) {
        // any process that may open the device may mark its own surfaces: two scalars in, one out (an errno value)
        if (args->scalarInputCount != 2 || !args->scalarInput || args->scalarOutputCount < 1 || !args->scalarOutput)
            return kIOReturnBadArgument;
        // (the test's pipe, or the boot session's: its WindowServer's Metal driver marks what the card still writes)
        const uint64_t owner = (uint64_t)(uintptr_t)task;
        const uint32_t surface = (uint32_t)args->scalarInput[0];
        const bool wantsFlip = args->scalarOutputCount >= 2 && args->scalarInput[1];
        IOLockLock(fPipeLock);
        const bool allowed = fPipeAllowed || fPipeBoot;
        const int err = allowed ? arcxe_pipe_mark(&fPipeMarks, owner, surface, args->scalarInput[1] ? 1 : -1) : 0;
        // (0.22.0) The card is to write a surface, and the driver asks what the pipe will do with it. One that has
        // a scanout: will its frame be shown from there? That is the core's to say, which knows what each head
        // shows now; it is asked without this lock. One that has none and that the pipe has been handed: "name it".
        const bool asks = allowed && !err && wantsFlip && fFlipCfg;
        const arcxe_pipe_scanout *e = asks ? arcxe_pipe_scanout_find(&fScanouts, owner, surface) : nullptr;
        const bool named = e != nullptr;
        const uint32_t slot = e ? e->slot : 0;
        const bool shown = asks && !named && arcxe_pipe_shown_has(&fPipeShown, owner, surface);
        IOLockUnlock(fPipeLock);
        if (!allowed) return kIOReturnUnsupported;
        int answer = ARCXE_PIPE_MARK_COPY;
        if (asks) {
            bool showable = false;
            if (named) {
                coreEnter();
                const int head = fCoreUsed ? arcxe_core_scanout_showable(fCore, slot) : -1;
                coreLeave();
                // (... and only on a head whose pointer is on its cursor plane: pipeFlip says the same)
                showable = head >= 0 && head < (int)ARCXE_DISPLAY_HEADS && fCursorOnPlane[head];
            }
            IOLockLock(fPipeLock);
            arcxe_pipe_scanout *now = named ? arcxe_pipe_scanout_find(&fScanouts, owner, surface) : nullptr;
            if (now && now->slot != slot) now = nullptr;            // (it went meanwhile, and came again elsewhere)
            answer = named && !now ? ARCXE_PIPE_MARK_COPY : arcxe_pipe_mark_answer(now, showable, shown);
            fFlipAnswers[answer]++;
            IOLockUnlock(fPipeLock);
        }
        if (!err && args->scalarInput[1]) *marked = true;
        if (!err && !args->scalarInput[1]) pipeKick();              // a transaction may have waited for this
        args->scalarOutput[0] = (uint64_t)err;
        if (args->scalarOutputCount >= 2) {
            args->scalarOutput[1] = (uint64_t)answer;
            args->scalarOutputCount = 2;
        } else {
            args->scalarOutputCount = 1;
        }
        return kIOReturnSuccess;
    }
    if (selector == ARCXE_DOOR_SCANOUT) {
        // The boot session's compositor names the card's buffer that holds a display surface's frame, or takes
        // the word back (address 0). Five scalars in, one out (an errno value).
        OSIncrementAtomic(&fScanoutCalls);
        if (args->scalarInputCount != 5 || !args->scalarInput || args->scalarOutputCount < 1 || !args->scalarOutput) {
            OSIncrementAtomic(&fScanoutCallsRefused);
            OSBitOrAtomic(16, &fScanoutRefusedWhy);
            return kIOReturnBadArgument;
        }
        const uint64_t owner = (uint64_t)(uintptr_t)task;
        const uint64_t address = args->scalarInput[1];
        if (args->scalarInput[0] > 0xffffffffull || !args->scalarInput[0] || args->scalarInput[2] > 16384 ||
            args->scalarInput[3] > 16384 || args->scalarInput[4] > 0xffffffffull) {
            OSIncrementAtomic(&fScanoutCallsRefused);
            OSBitOrAtomic(16, &fScanoutRefusedWhy);
            return kIOReturnBadArgument;
        }
        const uint32_t surface = (uint32_t)args->scalarInput[0], width = (uint32_t)args->scalarInput[2];
        const uint32_t height = (uint32_t)args->scalarInput[3], rowBytes = (uint32_t)args->scalarInput[4];
        uint32_t oldSlot = 0;
        IOLockLock(fPipeLock);
        const uint32_t whyNot = (fFlipCfg ? 0 : 1u) | (fPipeBoot ? 0 : 2u) | (fPipeReady ? 0 : 4u) |
                                (bootOwns(task, proc_selfpid()) ? 0 : 8u);
        const bool allowed = !whyNot;
        const bool had = allowed && arcxe_pipe_scanout_remove(&fScanouts, owner, surface, &oldSlot) == 0;
        if (address) {
            fScanoutLastAddress = address;
            fScanoutLastWidth = width; fScanoutLastHeight = height; fScanoutLastRow = rowBytes;
        }
        IOLockUnlock(fPipeLock);
        if (!allowed) {
            OSIncrementAtomic(&fScanoutCallsRefused);
            OSBitOrAtomic(whyNot, &fScanoutRefusedWhy);
            return kIOReturnUnsupported;
        }
        int err = 0, slot = -1;
        coreEnter();
        if (!fCoreUsed) {
            err = ENODEV;
        } else {
            if (had) arcxe_core_scanout_unpin(fCore, oldSlot);
            if (address) {
                slot = arcxe_core_scanout_pin(fCore, task, address, width, height, rowBytes);
                if (slot < 0) err = -slot;
            } else if (!had) {
                err = ENOENT;
            }
        }
        coreLeave();
        if (!err && address) {
            IOLockLock(fPipeLock);
            // (the pipe may have gone between the two locks: then nothing is kept)
            err = fPipeBoot && fPipeReady ? arcxe_pipe_scanout_add(&fScanouts, owner, surface, width, height, rowBytes, (uint32_t)slot) : ENODEV;
            IOLockUnlock(fPipeLock);
            if (err) {
                coreEnter();
                if (fCoreUsed) arcxe_core_scanout_unpin(fCore, (uint32_t)slot);
                coreLeave();
            } else {
                *marked = true;         // (this connection's end takes them away: pipeMarksDrop)
            }
        }
        if (err) {
            OSIncrementAtomic(&fScanoutCallsFailed);
            fScanoutLastError = err;
        }
        args->scalarOutput[0] = (uint64_t)err;
        args->scalarOutputCount = 1;
        return kIOReturnSuccess;
    }
    if (selector != ARCXE_DOOR_AGDC) return kIOReturnUnsupported;
    if (!admin) return kIOReturnNotPrivileged;
    // the request and the answer: a head and bytes, in the call's own buffers or, when larger than IOKit carries
    // in a message, in memory descriptors
    const uint64_t inTotal = args->structureInputDescriptor ? args->structureInputDescriptor->getLength() : args->structureInputSize;
    const uint64_t outTotal = args->structureOutputDescriptor ? args->structureOutputDescriptor->getLength() : args->structureOutputSize;
    if (inTotal < sizeof(arcxe_door_agdc) || inTotal > ARCXE_DOOR_MAX || outTotal < sizeof(arcxe_door_agdc) || outTotal > ARCXE_DOOR_MAX)
        return kIOReturnBadArgument;
    if (!args->structureInputDescriptor && !args->structureInput) return kIOReturnBadArgument;
    if (!args->structureOutputDescriptor && !args->structureOutput) return kIOReturnBadArgument;
    IOLockLock(fPipeLock);
    const bool allowed = fPipeAllowed;
    ArcXeGraphicsDeviceControl *d = fAgdc;
    if (d) d->retain();
    IOLockUnlock(fPipeLock);
    if (!allowed) { OSSafeReleaseNULL(d); return kIOReturnUnsupported; }
    if (!d) return kIOReturnNoDevice;
    IOReturn ret = kIOReturnNoMemory;
    // (two buffers of whole words: the class's methods take their bytes as pointers to unsigned long)
    uint64_t *in = (uint64_t *)IOMallocZero(ARCXE_DOOR_MAX), *out = (uint64_t *)IOMallocZero(ARCXE_DOOR_MAX);
    if (in && out) {
        ret = kIOReturnSuccess;
        if (args->structureInputDescriptor) {
            IOMemoryDescriptor *md = args->structureInputDescriptor;
            if (md->prepare() != kIOReturnSuccess) ret = kIOReturnVMError;
            else {
                if (md->readBytes(0, in, (IOByteCount)inTotal) != inTotal) ret = kIOReturnVMError;
                md->complete();
            }
        } else {
            memcpy(in, args->structureInput, (size_t)inTotal);
        }
    }
    if (ret == kIOReturnSuccess) {
        arcxe_door_agdc head;
        memcpy(&head, in, sizeof(head));
        const bool direct = (head.attribute & ARCXE_DOOR_AGDC_DIRECT) != 0;
        const uint32_t attribute = head.attribute & ~ARCXE_DOOR_AGDC_DIRECT;
        if (head.in_bytes != inTotal - sizeof(head) || head.out_bytes > outTotal - sizeof(head)) {
            ret = kIOReturnBadArgument;
        } else {
            unsigned long outSize = head.out_bytes;
            unsigned long *inBytes = head.in_bytes ? (unsigned long *)(in + sizeof(head) / 8) : nullptr;
            unsigned long *outBytes = head.out_bytes ? (unsigned long *)(out + sizeof(head) / 8) : nullptr;
            // through Apple's base class, as a caller in the kernel asks (its filter, then the object), or, with
            // the flag, the object's own method alone
            if (direct)
                head.result = (uint32_t)d->vendor_doDeviceAttribute(attribute, inBytes, head.in_bytes, outBytes,
                                                                     head.out_bytes ? &outSize : nullptr,
                                                                     (IOExternalMethodArguments *)nullptr);
            else
                head.result = (uint32_t)d->doDeviceAttribute(attribute, inBytes, head.in_bytes, outBytes,
                                                             head.out_bytes ? &outSize : nullptr);
            if (outSize > head.out_bytes) outSize = head.out_bytes;
            // no address leaves the kernel: the objects attribute 0x980 names become their registry IDs
            if (attribute == ARCXE_AGDC_ATTR_FBS && outBytes) {
                if (head.result == ARCXE_KIO_OK && head.out_bytes == ARCXE_AGDC_FBS_BYTES) arcxe_agdc_fbs_ids(outBytes, &ArcXe::doorRegistryID, d);
                else bzero(outBytes, head.out_bytes);
            }
            head.out_bytes = (uint32_t)outSize;
            memcpy(out, &head, sizeof(head));
            if (args->structureOutputDescriptor) {
                IOMemoryDescriptor *md = args->structureOutputDescriptor;
                if (md->prepare() != kIOReturnSuccess) ret = kIOReturnVMError;
                else {
                    if (md->writeBytes(0, out, (IOByteCount)outTotal) != outTotal) ret = kIOReturnVMError;
                    md->complete();
                    args->structureOutputDescriptorSize = (uint32_t)outTotal;
                }
            } else {
                memcpy(args->structureOutput, out, (size_t)outTotal);
                args->structureOutputSize = (uint32_t)outTotal;
            }
        }
    }
    if (in) IOFree(in, ARCXE_DOOR_MAX);
    if (out) IOFree(out, ARCXE_DOOR_MAX);
    d->release();
    return ret;
}

// --- clients ---------------------------------------------------------------------------------------------------------

IOReturn ArcXe::clientOpen(task_t task, bool admin, bool bootAdmitted, void **client)
{
    *client = nullptr;
    if (!fOS.coreLock || !fCore) return kIOReturnNotReady;
    if (!admin && !fAnyUser && !bootAdmitted) return kIOReturnNotPrivileged;
    if (fThread == 1) return kIOReturnNotReady;         // a bring-up is running: it has the core until it ends
    coreEnter();
    int ret = -ENODEV;
    if (fServing && !fOS.stopping) ret = arcxe_core_client_open(fCore, task, admin ? 1 : 0, client);
    coreLeave();
    switch (ret) {
    case 0:         return kIOReturnSuccess;
    case -EBUSY:    return kIOReturnBusy;               // as many clients as the driver takes
    case -ENOMEM:   return kIOReturnNoMemory;
    default:        return kIOReturnNotReady;           // not brought up to level 6, or wedged
    }
}

void ArcXe::clientClose(void *client)
{
    if (!client || !fOS.coreLock) return;
    coreEnter();
    if (fCore && fCoreUsed) arcxe_core_client_close(fCore, client);
    coreLeave();
}

// One call of a client. "Again" from the core means the call would have to wait (for a job, for room in a ring).
// The thread then waits outside the core and makes the call again, for a tenth of a second at most; after that the
// process is told to make it again itself (EAGAIN), so that a thread never stays in the kernel for long.
//   With interrupts (level 7): it sleeps until the interrupt handler has woken the waiters (a job ended, the GuC
//   wrote a message), and tells the core how the sleep ended: one that the clock ended makes the core look for
//   itself, in case an interrupt was lost.
//   Without (levels below 7, irq=0, or an interrupt the driver had to give up): it pauses and tries again, as it
//   did at level 6.
int ArcXe::clientCall(void *client, uint32_t nr, void *arg, uint32_t size)
{
    uint64_t start = 0;
    const uint64_t limit = 100 * 1000;
    const bool syncWait = arcxe_core_client_is_sync_wait(nr) != 0;
    for (;;) {
        coreEnter();
        const bool alive = fCore && fCoreUsed && !fOS.stopping;
        const int ret = alive ? arcxe_core_client_call(fCore, client, nr, arg, size) : -ENODEV;
        if (ret != -ARCXE_EAGAIN) {
            coreLeave();
            return ret;
        }
        const uint64_t now = xe_os_time_us();
        if (!start) start = now;
        const uint64_t waited = now - start;
        if (waited > limit) {
            coreLeave();
            return ret;
        }
        if (arcxe_core_irq_armed(fCore)) {
            if (syncWait && waited < 65 && !fOS.coreWaiters) {
                coreLeave();
                IODelay(2);
                continue;
            }
            // (the call may have named a moment of its own: a wait's time running out, a job's time limit)
            const uint32_t usec = arcxe_core_client_sleep_us(fCore, (uint32_t)(limit - waited) + 1);
            if (usec) {
                const bool woken = coreIdleSleep(usec);
                if (fCore && fCoreUsed && !fOS.stopping) arcxe_core_client_waited(fCore, woken ? 1 : 0);
            }
            coreLeave();
        } else {
            coreLeave();
            if (waited < 2000) IODelay(20);             // a job is usually done within a few tens of microseconds
            else IOSleep(1);
        }
    }
}

void ArcXe::publishLog()
{
    OSArray *lines = OSArray::withCapacity(64);
    if (!lines) return;
    IOLockLock(fOS.logLock);
    uint32_t start = 0;
    for (uint32_t i = 0; i < fOS.logUsed; i++) {
        if (fOS.log[i] != '\n') continue;
        char line[400];
        const uint32_t n = (i - start) < sizeof(line) - 1 ? (i - start) : (uint32_t)sizeof(line) - 1;
        memcpy(line, fOS.log + start, n);
        line[n] = 0;
        if (OSString *s = OSString::withCString(line)) { lines->setObject(s); s->release(); }
        start = i + 1;
    }
    IOLockUnlock(fOS.logLock);
    setProperty("ArcXeLog", lines);
    lines->release();
}

void ArcXe::displayIrqReport()
{
    if (!fCoreUsed || !fOS.coreLock || fOS.stopping) return;
    ArcXeDisplayIrqStats di = {};
    coreEnter();
    if (fCoreUsed && !fOS.stopping) arcxe_core_display_irq_stats(fCore, &di);
    coreLeave();
    if (OSDictionary *d = OSDictionary::withCapacity(10)) {
        d->setObject("Enabled", di.enabled ? kOSBooleanTrue : kOSBooleanFalse);
        setNumber(d, "VBlank0", di.vblank[0], 32);
        setNumber(d, "VBlank1", di.vblank[1], 32);
        setNumber(d, "VBlank2", di.vblank[2], 32);
        setNumber(d, "VBlank3", di.vblank[3], 32);
        setNumber(d, "Flip0", di.flip[0], 32);
        setNumber(d, "Flip1", di.flip[1], 32);
        setNumber(d, "Flip2", di.flip[2], 32);
        setNumber(d, "Flip3", di.flip[3], 32);
        setNumber(d, "HPD", di.hpd, 32);
        setProperty("ArcXeDisplayIrq", d);
        d->release();
    }
}

// Everything a report needs, readable with `ioreg -l -w0 -r -c ArcXe` (tools/arcxe-report.sh).
void ArcXe::publishReport()
{
    ArcXeInfo info;
    coreEnter();
    arcxe_core_info(fCore, &info);
    coreLeave();

    setProperty("ArcXeDevice", info.name);
    setProperty("ArcXeStage", info.reachedName);
    setProperty("ArcXeStageNumber", (unsigned long long)info.reached, 32);
    if (info.failed) {
        setProperty("ArcXeFailedStage", info.failedName);
        setProperty("ArcXeError", (unsigned long long)(uint32_t)(-info.error), 32);
    } else {
        removeProperty("ArcXeFailedStage");
        removeProperty("ArcXeError");
    }
    setProperty("ArcXeDeviceLost", (unsigned long long)fOS.deviceLost, 32);
    setProperty("ArcXeState", info.failed ? "stopped" : "done");

    if (info.vramActual) {
        if (OSDictionary *d = OSDictionary::withCapacity(8)) {
            setNumber(d, "ActualMB", info.vramActual >> 20);
            setNumber(d, "UsableMB", info.vramUsable >> 20);
            setNumber(d, "CpuVisibleMB", info.vramCpuVisible >> 20);
            setNumber(d, "BarStart", info.vramBarStart);
            setNumber(d, "BarMB", info.vramBarSize >> 20);
            setNumber(d, "StolenBase", info.stolenBase);
            setNumber(d, "StolenMB", info.stolenSize >> 20);
            setProperty("ArcXeVRAM", d);
            d->release();
        }
    }
    if (info.ggttSize) {
        if (OSDictionary *d = OSDictionary::withCapacity(2)) {
            setNumber(d, "SizeMB", info.ggttSize >> 20);
            setNumber(d, "EntriesWritten", info.ggttWrites, 32);
            setProperty("ArcXeGGTT", d);
            d->release();
        }
    }
    if (info.gucMajor) {
        if (OSDictionary *d = OSDictionary::withCapacity(8)) {
            char ver[32];
            snprintf(ver, sizeof(ver), "%u.%u.%u", info.gucMajor, info.gucMinor, info.gucPatch);
            setString(d, "Firmware", ver);
            setNumber(d, "Status", info.gucStatus);
            setNumber(d, "LoadMs", info.gucLoadMs, 32);
            d->setObject("Running", info.gucRunning ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "HwconfigBytes", info.hwconfigSize, 32);
            setNumber(d, "WopcmGucBase", info.wopcmGucBase, 32);
            setNumber(d, "WopcmGucSize", info.wopcmGucSize, 32);
            d->setObject("WopcmLockedBeforeStart", info.wopcmLockedByFirmware ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "Rp0MHz", info.rp0MHz, 32);
            d->setObject("FullLoad", info.gucFullLoad ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("Submission", info.gucSubmission ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "WorkaroundFlags", info.gucWaFlags, 32);
            setNumber(d, "FeatureFlags", info.gucFeatureFlags, 32);
            setProperty("ArcXeGuC", d);
            d->release();
        }
        uint32_t size = 0;
        if (const void *table = arcxe_core_hwconfig(fCore, &size)) {
            if (OSData *data = OSData::withBytes(table, size)) { setProperty("ArcXeHwconfig", data); data->release(); }
        }
    }
    // Level 3: the engines, the GuC's buffer channel, and the self-test batch.
    if (info.engineCount) {
        if (OSDictionary *d = OSDictionary::withCapacity(6)) {
            setString(d, "Names", info.engines);
            setNumber(d, "Count", info.engineCount, 32);
            setNumber(d, "Mask", info.engineMask);
            setNumber(d, "GeometryDSS", info.dssGeometry);
            setNumber(d, "ComputeDSS", info.dssCompute);
            d->setObject("RenderEngineReady", info.engineReady ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("ComputeOffered", info.computeOffered ? kOSBooleanTrue : kOSBooleanFalse);
            setProperty("ArcXeEngines", d);
            d->release();
        }
    } else {
        removeProperty("ArcXeEngines");
    }
    displayIrqReport();
    if (info.ctSent || info.ctEnabled) {
        if (OSDictionary *d = OSDictionary::withCapacity(6)) {
            d->setObject("Enabled", info.ctEnabled ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "Sent", info.ctSent, 32);
            setNumber(d, "Received", info.ctReceived, 32);
            setNumber(d, "Refused", info.ctRefused, 32);
            setNumber(d, "LastError", info.ctLastError, 32);
            setNumber(d, "LastHint", info.ctLastHint, 32);
            setProperty("ArcXeCT", d);
            d->release();
        }
    } else {
        removeProperty("ArcXeCT");
    }
    if (info.batchRan) {
        if (OSDictionary *d = OSDictionary::withCapacity(8)) {
            d->setObject("Passed", info.batchPassed ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("ThroughPageTables", info.batchPageTables ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "Stored", info.batchValue);        // 64-bit numbers: ioreg prints a 32-bit one with its
            setNumber(d, "Found", info.batchResult);        // top bit set as if it were negative
            setNumber(d, "Microseconds", info.batchMicroseconds, 32);
            setNumber(d, "EngineResets", info.gucResets, 32);
            setNumber(d, "MemoryFaults", info.gucCatErrors, 32);
            setProperty("ArcXeBatch", d);
            d->release();
        }
    } else {
        removeProperty("ArcXeBatch");
    }
    // Level 4: the video memory manager, and the memory self-test.
    if (info.memManagerReady || info.memChecks) {
        if (OSDictionary *d = OSDictionary::withCapacity(24)) {
            setNumber(d, "FreeBytes", info.memFree);
            setNumber(d, "FreeReachableBytes", info.memFreeVisible);
            setNumber(d, "ReservedBytes", info.memReserved);
            setNumber(d, "Allocations", info.memAllocations, 32);
            setNumber(d, "Buffers", info.memBuffers, 32);
            setNumber(d, "PageTables", info.memPageTables, 32);
            setNumber(d, "PageTablesEver", info.memPageTablesTotal, 32);
            setNumber(d, "WindowsOpen", fOS.vramMapsLive, 32);
            setNumber(d, "WindowErrors", fOS.vramBadUnmaps, 32);
            setNumber(d, "BookkeepingAllocations", (uint32_t)fOS.heapLive, 32);
            setNumber(d, "BookkeepingBytes", fOS.heapBytes);
            setNumber(d, "BookkeepingFailures", info.heapFailures, 32);
            if (info.memObjectsOk || info.memChecks) {
                d->setObject("TestBuffers", info.memObjectsOk ? kOSBooleanTrue : kOSBooleanFalse);
                d->setObject("TestMappings", info.memBindOk ? kOSBooleanTrue : kOSBooleanFalse);
                d->setObject("TestBatch", info.memBatchOk ? kOSBooleanTrue : kOSBooleanFalse);
                d->setObject("TestScratch", info.memScratchOk ? kOSBooleanTrue : kOSBooleanFalse);
                d->setObject("TestScratchTried", info.memScratch ? kOSBooleanTrue : kOSBooleanFalse);
                d->setObject("TestRebind", info.memRebindOk ? kOSBooleanTrue : kOSBooleanFalse);
                d->setObject("HiddenBufferBeyondBAR2", info.memHiddenBeyondBar ? kOSBooleanTrue : kOSBooleanFalse);
                setNumber(d, "ValuesChecked", info.memChecks, 32);
                setNumber(d, "ValuesWrong", info.memMismatches, 32);
                setNumber(d, "Jobs", info.memJobs, 32);
                setNumber(d, "BAR2QwordsChecked", info.memBarChecks, 32);
                setNumber(d, "RangeInvalidations", info.memInvalidations, 32);
                setNumber(d, "BatchMicroseconds", info.memMicroseconds[0], 32);
                setNumber(d, "ScratchMicroseconds", info.memMicroseconds[1], 32);
                setNumber(d, "RebindMicroseconds", info.memMicroseconds[2], 32);
            }
            setProperty("ArcXeMemory", d);
            d->release();
        }
    } else {
        removeProperty("ArcXeMemory");
    }
    // Level 6: default context images, the driver's own client test, and whether processes are served.
    if (info.defaultLrcRenderBytes || info.ctCalls) {
        if (OSDictionary *d = OSDictionary::withCapacity(32)) {
            setNumber(d, "DefaultImageRenderBytes", info.defaultLrcRenderBytes, 32);
            setNumber(d, "DefaultImageCopyBytes", info.defaultLrcCopyBytes, 32);
            setNumber(d, "TimestampHz", info.referenceClockHz, 32);
            setNumber(d, "EUsPerDSSMask", info.euMaskPerDss);
            setNumber(d, "L3BankMask", info.l3BankMask);
            d->setObject("CoreServing", info.serving ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("Wedged", info.wedged ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("AnyUser", fAnyUser ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "SystemMemoryLimitBytes", info.clientSysmemLimit);
            d->setObject("TestOpen", info.ctOpenOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestExec", info.ctExecOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestIsolation", info.ctIsolationOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestClose", info.ctCloseOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("RegistersChecked", info.ctRegsChecked ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("RegistersLeaked", info.ctRegsLeaked ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("MemoryIsolated", info.ctMemIsolated ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("HandlesIsolated", info.ctHandlesIsolated ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("HiddenBufferBeyondBAR2", info.ctTargetBeyondBar ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "QueriesAnswered", info.ctQueries, 32);
            setNumber(d, "Calls", info.ctCalls, 32);
            setNumber(d, "Jobs", info.ctJobs, 32);
            setNumber(d, "ValuesChecked", info.ctChecks, 32);
            setNumber(d, "ValuesWrong", info.ctMismatches, 32);
            setNumber(d, "FirstJobMicroseconds", info.ctMicroseconds[0], 32);
            setNumber(d, "SecondJobMicroseconds", info.ctMicroseconds[1], 32);
            setNumber(d, "OtherClientJobMicroseconds", info.ctMicroseconds[2], 32);
            setNumber(d, "JobAfterOtherClientMicroseconds", info.ctMicroseconds[3], 32);
            setProperty("ArcXeClients", d);
            d->release();
        }
    } else {
        removeProperty("ArcXeClients");
    }
    // Level 8: the register state. Which workarounds apply, and what each stage of the self-test showed.
    setProperty("ArcXeStepping", info.stepping ? info.stepping : "?");
    if (info.stGtEntries || info.stGtOk) {
        if (OSDictionary *d = OSDictionary::withCapacity(96)) {
            setNumber(d, "WorkaroundsOutOfBand", info.waOutOfBand);
            setNumber(d, "WorkaroundsGT", info.waGt);
            setNumber(d, "WorkaroundsEngine", info.waEngine);
            setNumber(d, "WorkaroundsContext", info.waContext);
            d->setObject("TestGT", info.stGtOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestEngines", info.stEngineOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestWhitelist", info.stWhitelistOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestContext", info.stContextOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestMOCS", info.stMocsOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestFrequencyControl", info.stPcOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestJobTimer", info.stTimerOk ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "GTRegisters", info.stGtEntries, 32);
            setNumber(d, "GTRegistersReadBack", info.stGtChecked, 32);
            setNumber(d, "GTRegistersWrong", info.stGtWrong, 32);
            setNumber(d, "GTWorkarounds", info.stGtWorkarounds, 32);
            setNumber(d, "GTTuningRegisters", info.stGtTunings, 32);
            setNumber(d, "MediaWellsWoken", info.stMediaWells, 32);
            setNumber(d, "ClockGateRegister", info.stTileRegister);
            for (unsigned e = 0; e < 2; e++) {
                char key[48];
                const char *engine = e ? "Copy" : "Render";
                snprintf(key, sizeof(key), "%sEngineRegisters", engine);
                setNumber(d, key, info.stEngineEntries[e], 32);
                snprintf(key, sizeof(key), "%sEngineRegistersReadBack", engine);
                setNumber(d, key, info.stEngineChecked[e], 32);
                snprintf(key, sizeof(key), "%sEngineRegistersWrong", engine);
                setNumber(d, key, info.stEngineWrong[e], 32);
                snprintf(key, sizeof(key), "%sWhitelistEntries", engine);
                setNumber(d, key, info.stWlEntries[e], 32);
                snprintf(key, sizeof(key), "%sWhitelistSlotsReadBack", engine);
                setNumber(d, key, info.stWlSlotsOk[e], 32);
                snprintf(key, sizeof(key), "%sWhitelistSlotsWrong", engine);
                setNumber(d, key, info.stWlSlotsWrong[e], 32);
                snprintf(key, sizeof(key), "%sContextRegisters", engine);
                setNumber(d, key, info.stLrcEntries[e], 32);
            }
            setNumber(d, "WhitelistReadsAllowed", info.stWlReadAllowed, 32);
            setNumber(d, "WhitelistReadsDropped", info.stWlReadDropped, 32);
            setNumber(d, "WhitelistOtherReads", info.stWlOtherRead, 32);
            setNumber(d, "GTRegistersUnsetAsFound", info.stGtUnsetFound, 32);
            setNumber(d, "GTRegistersUnsetAsFoundFirst", info.stGtUnsetFoundFirst, 32);
            setNumber(d, "GTRegistersUnsetAfterSleep", info.stGtUnsetSlept, 32);
            setNumber(d, "GTRegistersUnsetAfterSleepFirst", info.stGtUnsetSleptFirst, 32);
            setNumber(d, "GTRegistersUnsetAfterReset", info.stGtUnsetReset, 32);
            setNumber(d, "GTRegistersUnsetAfterResetFirst", info.stGtUnsetResetFirst, 32);
            setNumber(d, "WhitelistRefusedWithSlotsEmpty", info.stWlRefusedBefore, 32);
            setNumber(d, "WhitelistGivenThroughSlots", info.stWlProven, 32);
            setNumber(d, "CopyTimestampWithSlotsEmpty", info.stWlTimestampBefore, 32);
            setNumber(d, "CopyTimestampThroughSlot", info.stWlTimestampAfter, 32);
            if (info.stWlTestRan) {
                d->setObject("WhitelistTestEntryShown", info.stWlTestShown ? kOSBooleanTrue : kOSBooleanFalse);
                setNumber(d, "WhitelistTestEntryRegister", info.stWlTestRegister, 32);
                setNumber(d, "WhitelistTestEntrySlot", info.stWlTestSlot, 32);
                setNumber(d, "WhitelistTestEntryRegisterHolds", info.stWlTestValue, 32);
                setNumber(d, "WhitelistTestEntryStoredBefore", info.stWlTestBefore, 32);
                setNumber(d, "WhitelistTestEntryStoredWith", info.stWlTestWith, 32);
                setNumber(d, "WhitelistTestEntryStoredAfter", info.stWlTestAfter, 32);
            }
            setNumber(d, "ContextRegistersInImage", info.stLrcInImage, 32);
            setNumber(d, "ContextRegistersInImageSet", info.stLrcImageOk, 32);
            setNumber(d, "ContextRegistersChangedFirst", info.stLrcDirtied, 32);
            setNumber(d, "ContextRegistersRead", info.stLrcContextChecked, 32);
            setNumber(d, "ContextRegistersReadSet", info.stLrcContextOk, 32);
            setNumber(d, "ContextRegistersReadByClient", info.stLrcUserRead, 32);
            setNumber(d, "ContextRegistersReadByClientSet", info.stLrcUserOk, 32);
            setNumber(d, "ContextRegistersRefusedToClient", info.stLrcUserRefused, 32);
            setNumber(d, "ContextRegistersInClientContext", info.stLrcUserInImage, 32);
            setNumber(d, "ContextRegistersInClientContextSet", info.stLrcUserImageOk, 32);
            setNumber(d, "StateInstructionsBefore", info.stSvgBefore, 32);
            setNumber(d, "StateInstructionsAfter", info.stSvgAfter, 32);
            setNumber(d, "MOCSRegisters", info.stMocsRegisters, 32);
            setNumber(d, "MOCSRegistersReadBack", info.stMocsRegistersOk, 32);
            setNumber(d, "MOCSFirstRegisterBefore", info.stMocsFirstBefore);
            d->setObject("FrequencyControlStarted", info.pcStarted ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("RC6GivenToGuC", info.pcGucRc ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "FrequencyControlState", info.pcState, 32);
            setNumber(d, "FrequencyControlStartMicroseconds", info.pcStartMicroseconds, 32);
            setNumber(d, "RP0MHz", info.pcRp0, 32);
            setNumber(d, "RPeMHz", info.pcRpe, 32);
            setNumber(d, "RPnMHz", info.pcRpn, 32);
            setNumber(d, "GuCMinMHz", info.pcMin, 32);
            setNumber(d, "GuCMaxMHz", info.pcMax, 32);
            setNumber(d, "IdleMHz", info.pcFreqIdle, 32);
            setNumber(d, "LoadMinMHz", info.pcFreqLoadMin, 32);
            setNumber(d, "LoadMaxMHz", info.pcFreqLoadMax, 32);
            setNumber(d, "IdleRequestedMHz", info.pcRequestedIdle, 32);
            setNumber(d, "LoadRequestedMHz", info.pcRequestedLoad, 32);
            setNumber(d, "LoadReadings", info.pcReadings, 32);
            d->setObject("TimerInstalled", info.timerInstalled ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "TimerSet", info.timerArms, 32);
            setNumber(d, "TimerRan", info.timerFired, 32);
            setNumber(d, "TimerTookContexts", info.timerBans, 32);
            setNumber(d, "TimerFoundReset", info.timerFoundReset, 32);
            setNumber(d, "TimerRetries", info.timerRetries, 32);
            setNumber(d, "TimerThreadCalls", fOS.timerFires, 32);
            setNumber(d, "TimerThreadCallsIgnored", fOS.timerIgnored, 32);
            setNumber(d, "TestJobLimitMilliseconds", info.stTimerLimitMs, 32);
            setNumber(d, "TestJobTakenMicroseconds", info.stTimerBanMicroseconds, 32);
            setNumber(d, "TestEngineResets", info.stTimerResets, 32);
            setNumber(d, "TestJobAfter", info.stTimerJobAfter, 32);
            setNumber(d, "AfterResetEngineRegistersWrong", info.stResetEngineWrong, 32);
            setNumber(d, "AfterResetWhitelistSlotsWrong", info.stResetSlotsWrong, 32);
            setNumber(d, "AfterResetMOCSRegistersWrong", info.stResetMocsWrong, 32);
            setNumber(d, "EngineResetsReported", info.gucEngineResets, 32);
            setNumber(d, "ContextsTakenAway", info.clientBans, 32);
            setProperty("ArcXeRegisterState", d);
            d->release();
        }
    } else {
        removeProperty("ArcXeRegisterState");
    }
    // The video engines (0.27.0, config media=1): what the media stages did, and what the engines have done since.
    if (info.mdWanted || info.mdEngines) {
        if (OSDictionary *d = OSDictionary::withCapacity(40)) {
            d->setObject("Wanted", info.mdWanted ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("Offered", info.mdOffered ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("Interrupts", info.mdIrq ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestEngines", info.mdEnginesOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestBatch", info.mdBatchOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestContext", info.mdLrcOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestClient", info.mdClientOk ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "FailedStage", info.mdFailedStage, 32);
            setString(d, "FailedStageName", info.mdFailedName ? info.mdFailedName : "");
            setNumber(d, "FailedError", (uint32_t)(info.mdError < 0 ? -info.mdError : info.mdError), 32);
            setString(d, "Engines", info.mdNames);
            setNumber(d, "EnginesSetUp", info.mdEngines, 32);
            setNumber(d, "Decoders", info.mdDecoders, 32);
            setNumber(d, "Enhancers", info.mdEnhancers, 32);
            setNumber(d, "EngineRegistersReadBack", info.mdEngineRegisters, 32);
            setNumber(d, "EngineRegistersWrong", info.mdEngineRegistersWrong, 32);
            setNumber(d, "WhitelistEntries", info.mdWhitelistEntries, 32);
            setNumber(d, "BatchInterrupts", info.mdBatchInterrupts, 32);
            setNumber(d, "DefaultImages", info.mdLrcClasses, 32);
            setNumber(d, "DefaultImageJobs", info.mdLrcJobs, 32);
            setNumber(d, "ClientEnginesListed", info.mdClientListed, 32);
            setNumber(d, "ClientContexts", info.mdClientContexts, 32);
            setNumber(d, "ClientJobs", info.mdClientJobs, 32);
            setNumber(d, "ClientValues", info.mdClientValues, 32);
            setNumber(d, "ClientValuesWrong", info.mdClientWrong, 32);
            setNumber(d, "ClientDecodersUsed", info.mdClientSpread, 32);
            if (OSArray *a = OSArray::withCapacity(12)) {
                OSArray *b = OSArray::withCapacity(12), *c = OSArray::withCapacity(12);

                for (uint32_t i = 0; i < info.mdEngines && i < 12; i++) {
                    if (OSNumber *num = OSNumber::withNumber(info.mdBatchMicroseconds[i], 32)) {
                        a->setObject(num);
                        num->release();
                    }
                    if (b) {
                        if (OSNumber *num = OSNumber::withNumber(info.mdUserInterrupts[i], 32)) {
                            b->setObject(num);
                            num->release();
                        }
                    }
                    if (c) {
                        if (OSNumber *num = OSNumber::withNumber(info.mdClientContextsNow[i], 32)) {
                            c->setObject(num);
                            num->release();
                        }
                    }
                }
                d->setObject("BatchMicroseconds", a);
                a->release();
                if (b) {
                    d->setObject("UserInterrupts", b);
                    b->release();
                }
                if (c) {
                    d->setObject("ClientContextsNow", c);
                    c->release();
                }
            }
            // the HuC firmware (0.28.0): what the card's GSC was asked for it, and what it and the card said
            d->setObject("HuCWanted", info.hucWanted ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("HuC", info.hucRunning ? kOSBooleanTrue : kOSBooleanFalse);
            if (info.hucWanted) {
                char hucVersion[40];
                snprintf(hucVersion, sizeof(hucVersion), "%u.%u.%u (build %u)", info.hucMajor, info.hucMinor,
                         info.hucPatch, info.hucBuild);
                setString(d, "HuCVersion", info.hucBytes ? hucVersion : "");
                setNumber(d, "HuCFileBytes", info.hucBytes, 32);
                d->setObject("HuCPlaceKept", info.hucPlace ? kOSBooleanTrue : kOSBooleanFalse);
                setNumber(d, "HuCPlaceVideoMemoryOffset", info.hucPlaceOffset, 64);
                d->setObject("HuCFoundRunning", info.hucFoundRunning ? kOSBooleanTrue : kOSBooleanFalse);
                d->setObject("GSCHadItsMemory", info.hucPxpWasReady ? kOSBooleanTrue : kOSBooleanFalse);
                setNumber(d, "HuCLoads", info.hucLoads, 32);
                setNumber(d, "HuCLoadMicroseconds", info.hucLoadMicroseconds, 32);
                setNumber(d, "GSCRestartMicroseconds", info.hucRestartMicroseconds, 32);
                setNumber(d, "GSCAnswerStatus", info.hucPxpStatus, 32);
                setNumber(d, "GSCStatus1", info.hucStatus1, 32);
                setNumber(d, "GSCStatus5", info.hucStatus5, 32);
                setNumber(d, "HuCLoadInfoRegister", info.hucLoadInfo, 32);
                setString(d, "HuCFailedAt", info.hucFailedAt ? info.hucFailedAt : "");
                setNumber(d, "HuCError", (uint32_t)(info.hucError < 0 ? -info.hucError : info.hucError), 32);
                setString(d, "HECIFailedAt", info.heciFailedAt ? info.heciFailedAt : "");
                setNumber(d, "HECIResets", info.heciResets, 32);
                setNumber(d, "HECIMessagesSent", info.heciSent, 32);
                setNumber(d, "HECIMessagesReceived", info.heciReceived, 32);
                setNumber(d, "HECIMessagesNotExpected", info.heciStray, 32);
                setNumber(d, "HECITimeouts", info.heciTimeouts, 32);
                setNumber(d, "HECIClients", info.heciClients, 32);
                setNumber(d, "HECIBusVersion", info.heciBusMajor * 100 + info.heciBusMinor, 32);
                setNumber(d, "HECIHostRegister", info.heciHostCsr, 32);
                setNumber(d, "HECIFirmwareRegister", info.heciFirmwareCsr, 32);
            }
            setProperty("ArcXeMedia", d);
            d->release();
        }
    } else {
        removeProperty("ArcXeMedia");
    }
    // Level 7: the card's interrupt. What arrived since it was taken, and what the self-test showed.
    if (info.irqInstalled || info.itQuietMicroseconds || fOS.irqSource) {
        if (OSDictionary *d = OSDictionary::withCapacity(64)) {
            d->setObject("Installed", info.irqInstalled ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("On", info.irqEnabled ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("GuC", info.irqGuc ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("Engines", info.irqEngines ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("SwitchedOffStorm", info.irqStorm ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("DeviceLost", info.irqLostDevice ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "IOKitIndex", (uint32_t)fOS.irqIndex, 32);
            setNumber(d, "IOKitType", (uint32_t)fOS.irqType, 32);
            setNumber(d, "MSIControlBefore", fOS.msiControlBefore, 32);
            setNumber(d, "MSIControlAfter", fOS.msiControlAfter, 32);
            setNumber(d, "IOKitActions", fOS.irqActions, 32);
            setNumber(d, "IOKitActionsIgnored", fOS.irqIgnored, 32);
            setNumber(d, "FoundMasterTile", info.irqFoundTile);
            setNumber(d, "FoundMaster", info.irqFoundMaster);
            setNumber(d, "FoundRenderCopyEnable", info.irqFoundRenderEnable);
            setNumber(d, "FoundGuCEnable", info.irqFoundGucEnable);
            setNumber(d, "Handled", info.irqHandled, 32);
            setNumber(d, "Empty", info.irqEmpty, 32);
            setNumber(d, "WhileOff", info.irqWhileOff, 32);
            setNumber(d, "FromGuC", info.irqFromGuc, 32);
            setNumber(d, "UserRender", info.irqUserRender, 32);
            setNumber(d, "UserCopy", info.irqUserCopy, 32);
            setNumber(d, "OtherVectors", info.irqOtherEngine, 32);
            setNumber(d, "Unknown", info.irqUnknown, 32);
            setNumber(d, "NotTheGTs", info.irqNotGt, 32);
            setNumber(d, "LastNotTheGTs", info.irqLastNotGt);
            setNumber(d, "IdentityInvalid", info.irqInvalidIdentity, 32);
            setNumber(d, "Sleeps", info.irqSleeps, 32);
            setNumber(d, "SleepsEndedByInterrupt", info.irqWoken, 32);
            setNumber(d, "SleepsEndedByClock", info.irqByClock, 32);
            setNumber(d, "FoundPendingByClock", info.irqPolled, 32);
            setNumber(d, "FoundUnannouncedByClock", info.irqMissed, 32);
            setNumber(d, "Wakes", info.irqWakes, 32);
            d->setObject("TestInstall", info.itInstallOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestGuC", info.itGucOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestEngines", info.itEngineOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestClient", info.itClientOk ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "QuietMicroseconds", info.itQuietMicroseconds, 32);
            setNumber(d, "QuietInterrupts", info.itQuietInterrupts, 32);
            setNumber(d, "GuCRequests", info.itGucRequests, 32);
            setNumber(d, "GuCInterrupts", info.itGucInterrupts, 32);
            setNumber(d, "GuCWaitsEndedByInterrupt", info.itGucWoken, 32);
            setNumber(d, "GuCMicroseconds", info.itGucMicroseconds, 32);
            setNumber(d, "RenderJobs", info.itJobs[0], 32);
            setNumber(d, "RenderUserInterrupts", info.itUserInterrupts[0], 32);
            setNumber(d, "RenderWaitsEndedByInterrupt", info.itJobWoken[0], 32);
            setNumber(d, "CopyJobs", info.itJobs[1], 32);
            setNumber(d, "CopyUserInterrupts", info.itUserInterrupts[1], 32);
            setNumber(d, "CopyWaitsEndedByInterrupt", info.itJobWoken[1], 32);
            for (unsigned e = 0; e < 2; e++) {
                for (unsigned j = 0; j < 4; j++) {
                    char key[40];
                    snprintf(key, sizeof(key), "%sJob%uMicroseconds", e ? "Copy" : "Render", j + 1);
                    setNumber(d, key, info.itJobMicroseconds[e][j], 32);
                }
            }
            setNumber(d, "ClientJobs", info.itClientJobs, 32);
            setNumber(d, "ClientCalls", info.itClientCalls, 32);
            setNumber(d, "ClientSleeps", info.itClientSleeps, 32);
            setNumber(d, "ClientSleepsEndedByInterrupt", info.itClientWoken, 32);
            setNumber(d, "ClientExecAgain", info.itClientAgain, 32);
            setNumber(d, "ClientJobMicroseconds", info.itClientMicroseconds[0], 32);
            setNumber(d, "ClientExecWaitMicroseconds", info.itClientMicroseconds[1], 32);
            setNumber(d, "ClientWaitedJobMicroseconds", info.itClientMicroseconds[2], 32);
            setNumber(d, "ValuesChecked", info.itChecks, 32);
            setNumber(d, "ValuesWrong", info.itMismatches, 32);
            setProperty("ArcXeInterrupts", d);
            d->release();
        }
    } else {
        removeProperty("ArcXeInterrupts");
    }
    // Level 5: the copy engine, two contexts at once, and the copy engine's own context.
    if (info.copyEngineReady || info.migTestBytes || info.copyBatchPassed) {
        if (OSDictionary *d = OSDictionary::withCapacity(32)) {
            d->setObject("CopyEngineReady", info.copyEngineReady ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "ContextIDsInUse", info.gucIdsInUse, 32);
            d->setObject("TwoContexts", info.copyBatchPassed ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "RenderStored", info.copyBatchValue[0]);
            setNumber(d, "RenderFound", info.copyBatchResult[0]);
            setNumber(d, "CopyStored", info.copyBatchValue[1]);
            setNumber(d, "CopyFound", info.copyBatchResult[1]);
            setNumber(d, "TwoContextsMicroseconds", info.copyBatchMicroseconds, 32);
            d->setObject("ContextReady", info.migReady ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("ContextFailed", info.migFailed ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "ContextID", info.migGucId, 32);
            setNumber(d, "Jobs", info.migJobs, 32);
            setNumber(d, "Clears", info.migClears, 32);
            setNumber(d, "Copies", info.migCopies, 32);
            setNumber(d, "BytesCleared", info.migBytesCleared);
            setNumber(d, "BytesCopied", info.migBytesCopied);
            setNumber(d, "PageTableEntriesWritten", info.migPtes, 32);
            setNumber(d, "CcsBlits", info.migCcsBlits, 32);
            d->setObject("TestFirstJob", info.migProbeOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestClear", info.migClearOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestCopy", info.migCopyOk ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("TestNewBuffer", info.migFreshOk ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "TestBytes", info.migTestBytes);
            setNumber(d, "TestSamples", info.migSamples, 32);
            setNumber(d, "ValuesChecked", info.migChecks, 32);
            setNumber(d, "ValuesWrong", info.migMismatches, 32);
            setNumber(d, "RenderJobs", info.migRenderJobs, 32);
            d->setObject("ClearedBufferBeyondBAR2", info.migDirtyBeyondBar ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("CopyBeyondBAR2", info.migMidBeyondBar ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("NewBufferWhereDataWas", info.migFreshSamePlace ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "ClearMicroseconds", info.migClearMicroseconds, 32);
            setNumber(d, "CopyInMicroseconds", info.migCopyMicroseconds[0], 32);
            setNumber(d, "CopyOutMicroseconds", info.migCopyMicroseconds[1], 32);
            setNumber(d, "NewBufferMicroseconds", info.migFreshMicroseconds, 32);
            setNumber(d, "ClearPasses", info.migPasses[0], 32);
            setNumber(d, "CopyInPasses", info.migPasses[1], 32);
            setNumber(d, "CopyOutPasses", info.migPasses[2], 32);
            setNumber(d, "NewBufferPasses", info.migPasses[3], 32);
            setProperty("ArcXeMigrate", d);
            d->release();
        }
    } else {
        removeProperty("ArcXeMigrate");
    }
    for (unsigned p = 0; p < ARCXE_MAX_PIPES; p++) {
        const ArcXePipeInfo &pi = info.pipe[p];
        if (!pi.enabled) continue;
        if (OSDictionary *d = OSDictionary::withCapacity(16)) {
            char key[24];
            setNumber(d, "HActive", pi.hactive, 32);
            setNumber(d, "VActive", pi.vactive, 32);
            setNumber(d, "HTotal", pi.htotal, 32);
            setNumber(d, "VTotal", pi.vtotal, 32);
            d->setObject("PlaneEnabled", pi.planeEnabled ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("PlaneLinear", pi.linear ? kOSBooleanTrue : kOSBooleanFalse);
            d->setObject("PlaneXRGB8888", pi.xrgb8888 ? kOSBooleanTrue : kOSBooleanFalse);
            setNumber(d, "PlaneWidth", pi.planeWidth, 32);
            setNumber(d, "PlaneHeight", pi.planeHeight, 32);
            setNumber(d, "PlaneStride", pi.strideBytes, 32);
            setNumber(d, "PlaneGTTAddress", pi.planeSurf, 32);
            setNumber(d, "PlaneGTTEntry", pi.pte);
            setNumber(d, "PlaneVRAMOffset", pi.lmemOffset);
            setNumber(d, "PlanePhysical", pi.phys);
            snprintf(key, sizeof(key), "ArcXePipe%c", 'A' + p);
            setProperty(key, d);
            d->release();
        }
    }

    // What System Information shows for the card. A model the user set in OpenCore's DeviceProperties is kept.
    xe_os_checkpoint(&fOS, "publish: model and VRAM properties on the PCI device");
    if (info.reached >= 1 && !fPCI->getProperty("model")) {
        if (OSData *model = OSData::withBytes(info.name, (unsigned int)strlen(info.name) + 1)) {
            fPCI->setProperty("model", model);
            model->release();
        }
    }
    if (info.vramUsable) {
        fPCI->setProperty("VRAM,totalsize", info.vramUsable, 64);
        fPCI->setProperty("VRAM,totalMB", info.vramUsable >> 20, 32);
    }

    if (fOS.logDropped) setProperty("ArcXeLogDropped", (unsigned long long)fOS.logDropped, 32);
    if (fOS.traceErrors) setProperty("ArcXeTraceErrors", (unsigned long long)fOS.traceErrors, 32);
    xe_os_checkpoint(&fOS, "publish: log");
    publishLog();
}

IOReturn ArcXe::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fn && fn->isEqualTo(ARCXE_FN_BOOT_DISPLAY)) {
        ArcXeBootDisplay *req = (ArcXeBootDisplay *)p1;
        if (!req || req->version != ARCXE_BOOT_DISPLAY_VERSION) return kIOReturnBadArgument;
        req->state = kArcXeBootDisplayNotReady;
        if (fThread == 1) return kIOReturnNotReady;             // still starting: ask again
        if (fThread != 2 || !fCore) return kIOReturnUnsupported; // off, or never started
        if (arcxe_core_boot_display(fCore, req)) return kIOReturnBadArgument;
        // finished, but stopped before the display was read
        return req->state == kArcXeBootDisplayNotReady ? kIOReturnUnsupported : kIOReturnSuccess;
    }
    if (fn && fn->isEqualTo(ARCXE_FN_DISPLAY_SET_MODE)) return displaySetModeForFb((ArcXeDisplaySetMode *)p1);
    if (fn && fn->isEqualTo(ARCXE_FN_DISPLAY_POWER)) return displayPowerForFb((ArcXeDisplayPower *)p1);
    if (fn && fn->isEqualTo(ARCXE_FN_CURSOR)) return cursorForFb((ArcXeCursor *)p1);
    if (fn && fn->isEqualTo(ARCXE_FN_AWAKE)) {
        ArcXeAwake *req = (ArcXeAwake *)p1;
        if (!req || req->version != ARCXE_AWAKE_VERSION) return kIOReturnBadArgument;
        req->awake = fAsleep ? 0 : 1;
        req->sleeps = fSleeps;
        req->wakes = fWakes;
        req->wakeError = fWakeError;
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

void ArcXe::stop(IOService *provider)
{
    fOS.stopping = true;
    if (fOS.coreLock) {
        IOLockLock(fOS.coreLock);
        fServing = false;
        IOLockUnlock(fOS.coreLock);
    }
    if (fSysctl) { sysctl_unregister_oid(&sysctl__debug_arcxe_run); fSysctl = false; }
    if (fMetalSysctl) { sysctl_unregister_oid(&sysctl__debug_arcxe_metal); fMetalSysctl = false; }
    if (fAgdcSysctl) { sysctl_unregister_oid(&sysctl__debug_arcxe_agdc); fAgdcSysctl = false; }
    if (fDisplaySysctl) { sysctl_unregister_oid(&sysctl__debug_arcxe_display); fDisplaySysctl = false; }
    if (fFreqSysctl) { sysctl_unregister_oid(&sysctl__debug_arcxe_freq); fFreqSysctl = false; }
    if (fMediaSysctl) { sysctl_unregister_oid(&sysctl__debug_arcxe_media); fMediaSysctl = false; }
    if (gArcXe == this) gArcXe = nullptr;
    // (no power change after this: one that is in progress ends first)
    if (fPMRegistered) {
        PMstop();
        fPMRegistered = false;
    }
    if (fWakeCall) {
        thread_call_t call = fWakeCall;
        fWakeCall = nullptr;
        thread_call_cancel(call);
        for (int tries = 0; tries < 1000 && !thread_call_free(call); tries++) {
            thread_call_cancel(call);
            IOSleep(1);
        }
    }
    while (fThread == 1) IOSleep(50);
    // A request for a mode that is in progress ends first; what is lit goes dark with the core, below.
    if (fDisplayLock) {
        IOLockLock(fDisplayLock);
        displayUnmap();
        IOLockUnlock(fDisplayLock);
    }
    if (fJoinCall) {
        thread_call_t call = fJoinCall;
        fJoinCall = nullptr;
        thread_call_cancel(call);
        for (int tries = 0; tries < 1000 && !thread_call_free(call); tries++) {
            thread_call_cancel(call);
            IOSleep(1);
        }
    }
    if (fCoreUsed && fCore)
        arcxe_core_display_set_irq_cb(fCore, nullptr, nullptr);
    if (fDispIrqCall) {
        thread_call_t call = fDispIrqCall;
        fDispIrqCall = nullptr;
        thread_call_cancel(call);
        for (int tries = 0; tries < 5000 && fDispIrqBusy > 0; tries++) IOSleep(1);
        for (int tries = 0; tries < 1000 && !thread_call_free(call); tries++) {
            thread_call_cancel(call);
            IOSleep(1);
        }
    }
    if (fHotplugCall) {
        // A look that is running ends first: it may be in the middle of a mode set, and it takes fDisplayLock
        // again and again. (thread_call_free succeeds on a call that is still executing, so that alone is no
        // wait; fHotplugBusy is.) fOS.stopping keeps a look from arming the call again.
        thread_call_t call = fHotplugCall;
        fHotplugCall = nullptr;
        thread_call_cancel(call);
        for (int tries = 0; tries < 30000 && fHotplugBusy > 0; tries++) IOSleep(1);
        for (int tries = 0; tries < 1000 && !thread_call_free(call); tries++) {
            thread_call_cancel(call);
            IOSleep(1);
        }
    }
    if (fMirrorCall) {
        thread_call_t call = fMirrorCall;
        bool freed = false;
        fMirrorCall = nullptr;
        thread_call_cancel(call);
        for (int tries = 0; tries < 1000 && !(freed = thread_call_free(call)); tries++) {
            thread_call_cancel(call);
            IOSleep(1);
        }
        if (!freed && fDisplayLock) fDisplayLock = nullptr;     // (a call that could not be freed keeps its lock)
    }
    // A boot session ends; the AGDC object and the service Metal looks for go before anything they stand for
    // does, and their timers with them.
    bootWithdraw("the driver stops");
    // The four calls go now (none starts again: they check fOS.stopping), and the locks once every call is freed.
    // thread_call_free frees a call that is no longer queued, a running one too, without waiting for it; unlike the
    // hot-plug looks above, nothing counts these calls, so one that is running then may still take a lock after it
    // is freed. A call that could not be freed keeps them all, and they are lost with the driver.
    {
        bool freed = true;
        thread_call_t calls[4] = { fMetalCall, fAgdcCall, fPipeCall, fBeatCall };
        fMetalCall = fAgdcCall = fPipeCall = fBeatCall = nullptr;
        for (unsigned i = 0; i < 4; i++) {
            if (!calls[i]) continue;
            bool one = false;
            thread_call_cancel(calls[i]);
            // (cancelled again on each try: a call running now may have queued itself once more before it saw
            // fOS.stopping, and a queued call is not freed)
            for (int tries = 0; tries < 1000 && !(one = thread_call_free(calls[i])); tries++) {
                thread_call_cancel(calls[i]);
                IOSleep(1);
            }
            freed = freed && one;
        }
        if (freed) {
            if (fMetalLock) { IOLockFree(fMetalLock); fMetalLock = nullptr; }
            if (fPipeLock) { IOLockFree(fPipeLock); fPipeLock = nullptr; }
            if (fProbe) { IOFreeAligned(fProbe, 1u << 20); fProbe = nullptr; }
            if (fBootLock) { IOLockFree(fBootLock); fBootLock = nullptr; }
        }
    }
    // (a client that is still open is closed by the core: ArcXeUserClient::stop has run for each before this)
    if (fOS.coreLock) coreEnter();
    if (fCore && fCoreUsed) arcxe_core_remove(fCore);           // gives the interrupt back, stops the GuC, frees
    fCoreUsed = false;
    if (fOS.coreLock) coreLeave();
    if (fDisplayLock) { IOLockFree(fDisplayLock); fDisplayLock = nullptr; }
    arcxe_timer_teardown(&fOS);                                 // (without the lock: see os-xnu.cpp)
    arcxe_irq_teardown(&fOS);
    fThread = 0;
    fCore = nullptr;
    for (unsigned slot = 0; slot < ARCXE_MAX_VRAM_MAPS; slot++) {
        OSSafeReleaseNULL(fOS.vramMaps[slot].map);
        fOS.vramMaps[slot].cpu = nullptr;
    }
    OSSafeReleaseNULL(fOS.bar0Map);
    fOS.bar0 = nullptr;
    fOS.bar0Len = 0;
    if (fOS.logLock) {
        IOLock *lock = fOS.logLock;
        fOS.logLock = nullptr;
        fOS.log = nullptr;
        IOLockFree(lock);
    }
    OSSafeReleaseNULL(fLogMem);
    OSSafeReleaseNULL(fCoreMem);
    for (uint32_t h = 1; h < ARCXE_DISPLAY_HEADS; h++) OSSafeReleaseNULL(fHeadFb[h]);
    if (fOS.coreLock) {
        IOLock *lock = fOS.coreLock;
        fOS.coreLock = nullptr;
        IOLockFree(lock);
    }
    IOService::stop(provider);
}

// --- the accelerator's one user client: the display pipe's (arcxe_pipe.h) ----------------------------------------------

IOReturn ArcXeAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                         IOUserClient **handler)
{
    if (type == ARCXE_ACCEL_CLIENT_TYPE)
        return arcxe_new_accelerator_client(this, owningTask, securityID, type, properties, handler);
    const bool root = IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
    // Anything but an allowed type 4 is answered as an accelerator without user clients answers it (0.9.0).
    if (type != ARCXE_PIPE_CLIENT_TYPE || !fOwner || !handler)
        return IOAccelerator::newUserClient(owningTask, securityID, type, properties, handler);
    const IOReturn may = fOwner->pipeMayOpen(type, root, owningTask);
    if (may == kIOReturnUnsupported)
        return IOAccelerator::newUserClient(owningTask, securityID, type, properties, handler);
    if (may != kIOReturnSuccess) return may;
    ArcXePipeClient *client = OSTypeAlloc(ArcXePipeClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnBadArgument;
    }
    if (!client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnBusy;
    }
    *handler = client;
    return kIOReturnSuccess;
}

bool ArcXePipeClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
    if (type != ARCXE_PIPE_CLIENT_TYPE || !owningTask) return false;
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) return false;
    fTask = owningTask;
    fPid = proc_selfpid();                          // (newUserClient runs in the opener's context)
    fRoot = IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
    // who may open one is pipeMayOpen's to say (root for the test's pipe, the boot session's WindowServer for its
    // own), and it has said yes before this object is made
    return true;
}

bool ArcXePipeClient::start(IOService *provider)
{
    ArcXeAccelerator *accel = OSDynamicCast(ArcXeAccelerator, provider);
    fOwner = accel ? accel->fOwner : nullptr;
    if (!fOwner || !IOUserClient::start(provider)) return false;
    if (!fOwner->pipeClientOpen(this)) {
        IOUserClient::stop(provider);
        return false;
    }
    fListed = true;
    return true;
}

// The client closes, dies, or its accelerator goes: what waited is dropped, the port's right is given back.
// Safe to call more than once.
void ArcXePipeClient::closePipe()
{
    if (!fOwner || !fListed) return;
    fOwner->pipeLock();
    const bool listed = fListed, async = fAsyncSet;
    fListed = false;
    fAsyncSet = false;
    fOwner->pipeUnlock();
    if (!listed) return;
    fOwner->pipeClientClose(this);
    if (async) releaseAsyncReference64(fAsync);
    // (a pipe client's close is not WindowServer's end: IOPresentment may close and reopen its pipe, and a
    // withdrawal closes it too. Only the grant's connection stands for the process: grantHolderClosed)
}

IOReturn ArcXePipeClient::clientClose()
{
    closePipe();
    terminate();
    return kIOReturnSuccess;
}

void ArcXePipeClient::stop(IOService *provider)
{
    closePipe();
    IOUserClient::stop(provider);
}

// The eleven words to the port the client named with selector 3. Called under the owner's pipe lock.
int ArcXePipeClient::sendWords(const uint64_t *words)
{
    if (!fAsyncSet) return -1;
    io_user_reference_t args[ARCXE_PIPE_MESSAGE_WORDS];
    for (unsigned i = 0; i < ARCXE_PIPE_MESSAGE_WORDS; i++) args[i] = words[i];
    return sendAsyncResult64(fAsync, kIOReturnSuccess, args, ARCXE_PIPE_MESSAGE_WORDS) == kIOReturnSuccess ? 0 : -1;
}

IOReturn ArcXePipeClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                                         OSObject *, void *)
{
    if (!args || !fOwner) return kIOReturnBadArgument;
    if (current_task() != fTask) return kIOReturnNotPermitted;
    IOReturn r = kIOReturnUnsupported;
    switch (selector) {
    case ARCXE_PIPE_SEL_INDEX: {
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarOutputCount < 1 || !args->scalarOutput)
            return kIOReturnBadArgument;
        uint64_t id = 0;
        fOwner->pipeLock();
        r = (IOReturn)arcxe_pipe_set_index(&fPipe, args->scalarInput[0], &id);
        fOwner->pipeUnlock();
        if (r == kIOReturnSuccess) { args->scalarOutput[0] = id; args->scalarOutputCount = 1; }
        return r;
    }
    case ARCXE_PIPE_SEL_CAPS: {
        // user space gives room for 0x4000 bytes, more than IOKit carries in the message: a memory descriptor
        char text[256];
        size_t len = 0;
        fOwner->pipeLock();
        r = (IOReturn)arcxe_pipe_caps(&fPipe, text, sizeof(text), &len);
        fOwner->pipeUnlock();
        if (r != kIOReturnSuccess) return r;
        if (IOMemoryDescriptor *md = args->structureOutputDescriptor) {
            if (md->getLength() < len) return kIOReturnNoSpace;
            if (md->prepare() != kIOReturnSuccess) return kIOReturnVMError;
            const bool whole = md->writeBytes(0, text, len) == len;
            md->complete();
            if (!whole) return kIOReturnVMError;
            args->structureOutputDescriptorSize = (uint32_t)len;
            return kIOReturnSuccess;
        }
        if (!args->structureOutput || args->structureOutputSize < len) return kIOReturnNoSpace;
        memcpy(args->structureOutput, text, len);
        args->structureOutputSize = (uint32_t)len;
        return kIOReturnSuccess;
    }
    case ARCXE_PIPE_SEL_NOTIFY: {
        if (args->asyncWakePort == MACH_PORT_NULL || !args->asyncReference || !args->asyncReferenceCount ||
            args->structureInputDescriptor || !args->structureInput)
            return kIOReturnBadArgument;
        int transactions = 0;
        OSAsyncReference64 old;
        bool hadOld = false;
        fOwner->pipeLock();
        r = (IOReturn)arcxe_pipe_notify(&fPipe, args->structureInput, args->structureInputSize, &transactions);
        if (r == kIOReturnSuccess) {
            // the reference as IOKit handed it over, port and all, for every message from now on
            hadOld = fAsyncSet;
            if (hadOld) bcopy(fAsync, old, sizeof(old));
            bzero(fAsync, sizeof(fAsync));
            const uint32_t n = args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count;
            bcopy(args->asyncReference, fAsync, n * sizeof(fAsync[0]));
            fAsyncSet = true;
        }
        fOwner->pipeUnlock();
        if (hadOld) releaseAsyncReference64(old);
        return r;
    }
    case ARCXE_PIPE_SEL_BEGIN: {
        if (args->scalarOutputCount < 1 || !args->scalarOutput) return kIOReturnBadArgument;
        uint64_t id = 0;
        fOwner->pipeLock();
        r = (IOReturn)arcxe_pipe_begin(&fPipe, &id);
        fOwner->pipeUnlock();
        if (r == kIOReturnSuccess) { args->scalarOutput[0] = id; args->scalarOutputCount = 1; }
        return r;
    }
    case ARCXE_PIPE_SEL_END: {
        if (args->structureInputDescriptor || !args->structureInput) return kIOReturnBadArgument;
        fOwner->pipeLock();
        r = (IOReturn)arcxe_pipe_end(&fPipe, args->structureInput, args->structureInputSize, xe_os_time_us());
        fOwner->pipeUnlock();
        if (r == kIOReturnSuccess) fOwner->pipeKick();              // the copy and the message are the worker's
        return r;
    }
    case ARCXE_PIPE_SEL_WAIT: {
        if (args->structureInputDescriptor || !args->structureInput) return kIOReturnBadArgument;
        uint64_t deadline = 0;
        for (;;) {
            uint32_t id = 0, ms = 0;
            fOwner->pipeLock();
            r = (IOReturn)arcxe_pipe_wait(&fPipe, args->structureInput, args->structureInputSize, &id, &ms);
            fOwner->pipeUnlock();
            if (r != (IOReturn)ARCXE_KIO_TIMEOUT || !ms) return r;
            if (isInactive()) return r;                 // being terminated: a withdrawal waits for this call
            const uint64_t now = xe_os_time_us();
            if (!deadline) deadline = now + (uint64_t)ms * 1000;
            if (now >= deadline) return r;
            IOSleep(1);
        }
    }
    case ARCXE_PIPE_SEL_DESTINATION: {
        if (args->scalarInputCount != 1 || !args->scalarInput) return kIOReturnBadArgument;
        fOwner->pipeLock();
        r = (IOReturn)arcxe_pipe_set_destination(&fPipe, args->scalarInput[0]);
        fOwner->pipeUnlock();
        return r;
    }
    case ARCXE_PIPE_SEL_STATE: {
        if (args->structureOutputDescriptor || !args->structureOutput || args->structureOutputSize != sizeof(arcxe_pipe_state))
            return kIOReturnBadArgument;
        fOwner->pipeLock();
        memcpy(args->structureOutput, &fPipe.s, sizeof(arcxe_pipe_state));
        fOwner->pipeUnlock();
        return kIOReturnSuccess;
    }
    default:
        // Apple's client has eight selectors more (the display mode's scaler, gamma and linearization tables, a
        // surface copy, a diagnostic text): this pipe says it has none of that, and nobody is to ask
        return kIOReturnUnsupported;
    }
}

// --- the user client -------------------------------------------------------------------------------------------------
// One per IOServiceOpen. A call is IOConnectCallMethod with the selector the number of Linux's ioctl, the call's
// structure as both structure input and structure output, and one scalar output: 0 or a Darwin errno value
// (arcxe_uapi.h). The connection belongs to the task that opened it: lists the structures point at are read from
// that task's memory, so calls from any other task are refused.

class ArcXeUserClient : public IOUserClient {
    OSDeclareDefaultStructors(ArcXeUserClient)

    ArcXe *fOwner = nullptr;
    task_t fTask = TASK_NULL;
    void *fClient = nullptr;            // the core's name for this client; nullptr once closed
    bool fAdmin = false;
    bool fMarked = false;               // it has marked a surface for the pipe (arcxe_pipe.h): its marks go with it
    bool fGrant = false;                // this connection took the boot session's grant (the bundle keeps it open)
    bool fSession = false;              // opened by the boot session's WindowServer: its calls are counted
    volatile bool fDied = false;        // IOKit called clientDied: the last send right went away
    int fPid = 0;                       // the opener's

    void closeClient();

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn clientDied() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
};

OSDefineMetaClassAndStructors(ArcXeUserClient, IOUserClient)

#define ARCXE_USER_CLIENT_TYPE 0x41584531u      // "AXE1": arcxe_uapi.h, which is C and is not included here
#define ARCXE_SEL_BY_NUMBER    256u             // a call with its number as the one scalar input (arcxe_uapi.h)
#define ARCXE_CALL_MAX_BYTES   512u

static IOReturn arcxe_new_accelerator_client(ArcXeAccelerator *accel, task_t owningTask, void *securityID, UInt32 type,
                                             OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (!accel || !accel->fOwner || type != ARCXE_ACCEL_CLIENT_TYPE) return kIOReturnUnsupported;
    ArcXeUserClient *client = OSTypeAlloc(ArcXeUserClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnBadArgument;
    }
    if (!client->attach(accel)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(accel)) {
        client->detach(accel);
        client->release();
        return kIOReturnNotPermitted;
    }
    *handler = client;
    return kIOReturnSuccess;
}

bool ArcXeUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties)
{
    if ((type != ARCXE_USER_CLIENT_TYPE && type != ARCXE_ACCEL_CLIENT_TYPE) || !owningTask) return false;
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties)) return false;
    fTask = owningTask;
    fPid = proc_selfpid();              // (newUserClient runs in the opener's context)
    fAdmin = IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
    return true;
}

bool ArcXeUserClient::start(IOService *provider)
{
    fOwner = OSDynamicCast(ArcXe, provider);
    if (!fOwner) {
        ArcXeAccelerator *accel = OSDynamicCast(ArcXeAccelerator, provider);
        fOwner = accel ? accel->fOwner : nullptr;
    }
    if (!fOwner || !IOUserClient::start(provider)) return false;
    // A process that is not an administrator's opens the device only if the config lets any user, or, through the
    // accelerator, if it is the boot session's WindowServer (arcxe_boot.h).
    const bool viaAccelerator = OSDynamicCast(ArcXeAccelerator, provider) != nullptr;
    const bool bootAdmitted = viaAccelerator && !fAdmin && fOwner->bootDeviceAdmits(fTask);
    if (fOwner->clientOpen(fTask, fAdmin, bootAdmitted, &fClient) != kIOReturnSuccess) {
        IOUserClient::stop(provider);
        return false;
    }
    if (bootAdmitted) {
        fSession = true;
        OSIncrementAtomic(&fOwner->fSessOpens);
    }
    return true;
}

// Everything the client held goes: its contexts are taken back from the GuC, its views are taken out of the process,
// its buffers are freed. Safe to call more than once, and from stop() as well as from clientClose().
void ArcXeUserClient::closeClient()
{
    void *client = fClient;
    if (client && OSCompareAndSwapPtr(client, nullptr, &fClient) && fOwner) {
        fOwner->clientClose(client);
        if (fMarked) fOwner->pipeMarksDrop(fTask);
        // A close is not the process's end (ANV reconnects, a connection the sandbox refuses is closed by IOKit at
        // once, a withdrawal stops every client). Only the grant's connection can say so, and only if it died.
        if (fGrant) fOwner->grantHolderClosed(fTask, fPid, fDied);
    }
}

// The last send right of the connection went away: the process ended (or let go of it without a close). Then
// IOUserClient's own clientDied closes it, as a close would.
IOReturn ArcXeUserClient::clientDied()
{
    fDied = true;
    return IOUserClient::clientDied();
}

IOReturn ArcXeUserClient::clientClose()
{
    closeClient();
    terminate();
    return kIOReturnSuccess;
}

void ArcXeUserClient::stop(IOService *provider)
{
    closeClient();
    IOUserClient::stop(provider);
}

IOReturn ArcXeUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                         IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
    if (!args || !fOwner) return kIOReturnBadArgument;
    if (current_task() != fTask) return kIOReturnNotPermitted;
    if (selector == ARCXE_DOOR_WS_ONCE) {
        if (!fClient) return kIOReturnNotReady;
        return fOwner->windowServerOnce(args, fTask, fPid, &fGrant);
    }
    // the door to the display pipe (arcxe_pipe.h): two selectors of ArcXe's own, far from Linux's numbers
    if (selector == ARCXE_DOOR_AGDC || selector == ARCXE_DOOR_MARK || selector == ARCXE_DOOR_SCANOUT) {
        if (!fClient) return kIOReturnNotReady;
        return fOwner->door(selector, args, fTask, fAdmin, &fMarked);
    }
    if (args->scalarOutputCount < 1 || !args->scalarOutput) return kIOReturnBadArgument;
    // the same call, its number as the scalar: for a sandbox that lists the method numbers it lets through without
    // a report, as WebKit's GPU process's does (arcxe_uapi.h). A Linux number is one byte, so this never reaches the
    // doors above.
    if (selector == ARCXE_SEL_BY_NUMBER) {
        if (args->scalarInputCount != 1 || !args->scalarInput || args->scalarInput[0] > 0xff) return kIOReturnBadArgument;
        selector = (uint32_t)args->scalarInput[0];
    }
    // the call's structure, in and out, the size the call takes and no other; never out of line
    const uint32_t size = arcxe_core_client_call_size(selector);
    int err;
    if (!size) {
        err = ENOTTY;
    } else if (size > ARCXE_CALL_MAX_BYTES || args->structureInputDescriptor || args->structureOutputDescriptor ||
               !args->structureInput || !args->structureOutput || args->structureInputSize != size ||
               args->structureOutputSize != size) {
        err = EINVAL;
    } else {
        uint8_t buf[ARCXE_CALL_MAX_BYTES];
        memcpy(buf, args->structureInput, size);
        void *client = fClient;
        err = client ? -fOwner->clientCall(client, selector, buf, size) : ENODEV;
        memcpy(args->structureOutput, buf, size);
    }
    if (fSession) fOwner->sessionCall(selector, err);
    args->scalarOutput[0] = (uint64_t)err;
    args->scalarOutputCount = 1;
    return kIOReturnSuccess;
}
