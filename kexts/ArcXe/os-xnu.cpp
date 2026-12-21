// SPDX-License-Identifier: MIT
//
// The XNU implementation of os/xe_os.h: everything the C core asks of the machine.
//
// Kept to interfaces the reference project (nullmoth/nvidia-macos-driver, kexts/NVRM/os-xnu*.cpp) is known to load
// with on macOS 15 and 26: IOPCIDevice, IOBufferMemoryDescriptor, the vnode KPI for firmware files.

#include <IOKit/IOLib.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <kern/thread_call.h>
#include <IOKit/IOInterrupts.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <libkern/libkern.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/mount.h>
#include <sys/vnode.h>
#include <stdarg.h>

#include "arcxe_xnu.h"
#include "arcxe_guard.h"
#include "arcxe_iomap.h"

// arcxe_iomap.h names IOKit's mapping options in plain C, for the host model; they must be IOKit's
static_assert(ARCXE_IOMAP_ANYWHERE == kIOMapAnywhere && ARCXE_IOMAP_UNIQUE == kIOMapUnique &&
              ARCXE_IOMAP_CACHE_MASK == kIOMapCacheMask && ARCXE_IOMAP_DEFAULT_CACHE == kIOMapDefaultCache &&
              ARCXE_IOMAP_WRITE_COMBINE == kIOMapWriteCombineCache, "arcxe_iomap.h does not match IOMapTypes.h");

extern "C" {

// --- registers -------------------------------------------------------------------------------------------------------
// A read outside the mapping answers all ones, like a register that does not decode; a write there is dropped.

u32 xe_os_read32(struct xe_os *os, u32 offset)
{
    if (!os->bar0 || (uint64_t)offset + 4 > os->bar0Len) return ~0u;
    return *(volatile uint32_t *)(os->bar0 + offset);
}

void xe_os_write32(struct xe_os *os, u32 offset, u32 value)
{
    if (!os->bar0 || (uint64_t)offset + 4 > os->bar0Len) return;
    *(volatile uint32_t *)(os->bar0 + offset) = value;
}

u64 xe_os_read64(struct xe_os *os, u32 offset)
{
    if (!os->bar0 || (uint64_t)offset + 8 > os->bar0Len) return ~0ull;
    return *(volatile uint64_t *)(os->bar0 + offset);
}

void xe_os_write64(struct xe_os *os, u32 offset, u64 value)
{
    if (!os->bar0 || (uint64_t)offset + 8 > os->bar0Len) return;
    *(volatile uint64_t *)(os->bar0 + offset) = value;
}

u16 xe_os_pci_read16(struct xe_os *os, u32 offset) { return os->pci->configRead16((UInt8)offset); }
u8  xe_os_pci_read8(struct xe_os *os, u32 offset)  { return os->pci->configRead8((UInt8)offset); }

u64 xe_os_bar_start(struct xe_os *os, unsigned int bar) { return bar < 6 ? os->barStart[bar] : 0; }
u64 xe_os_bar_len(struct xe_os *os, unsigned int bar)   { return bar < 6 ? os->barLen[bar] : 0; }

// --- time ------------------------------------------------------------------------------------------------------------

void xe_os_udelay(u32 usec) { IODelay(usec); }

void xe_os_usleep(u32 usec)
{
    if (usec < 1000) IODelay(usec);
    else IOSleep((usec + 999) / 1000);
}

u64 xe_os_time_ns(void)
{
    uint64_t abs, ns;
    clock_get_uptime(&abs);
    absolutetime_to_nanoseconds(abs, &ns);
    return ns;
}

u64 xe_os_time_us(void)
{
    return xe_os_time_ns() / 1000;
}

// --- log -------------------------------------------------------------------------------------------------------------
// Every line goes to the kernel log and into a buffer ArcXe publishes in the I/O registry, because the unified log
// drops and redacts kernel lines freely and a bring-up report has to be complete.

void xe_os_log(struct xe_os *os, const char *fmt, ...)
{
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    // While processes are served a line is something a client caused (a context taken away, a wedged device). A
    // client must not be able to fill the kernel log or the disk: after a fixed number the rest are only counted.
    if (os->serving && !os->pmHold && os->servingLogLines++ >= ARCXE_SERVING_LOG_LINES) {
        os->logDropped++;
        return;
    }
    IOLog("ArcXe: %s\n", line);
    if (os->traceOn) arcxe_trace_write(os, "  log: %s", line);
    if (!os->logLock || !os->log) return;
    IOLockLock(os->logLock);
    const size_t n = strlen(line);
    if (os->logUsed + n + 1 <= os->logSize) {
        memcpy(os->log + os->logUsed, line, n);
        os->log[os->logUsed + n] = '\n';
        os->logUsed += (uint32_t)(n + 1);
        os->logLines++;
    } else {
        os->logDropped++;
    }
    IOLockUnlock(os->logLock);
}

// --- the bring-up trace ---------------------------------------------------------------------------------------------
// One line per step, appended to /Library/ArcXe/trace.log and forced onto the disk itself (F_FULLFSYNC, so a held
// power button loses nothing) before the step it names runs. The file is opened and closed around every line: there
// is no state to lose and nothing held if the machine stops.

static int traceAppend(const char *text, size_t len)
{
    if (current_task() != kernel_task) return 0;
    vnode_t root = vfs_rootvnode();
    if (!root) return ENOENT;                   // no root filesystem yet
    vnode_put(root);

    vfs_context_t ctx = vfs_context_create(nullptr);
    if (!ctx) return ENOMEM;
    vnode_t vp = NULLVP;
    int err = vnode_open(ARCXE_TRACE_PATH, FWRITE | O_CREAT | O_APPEND, 0644, 0, &vp, ctx);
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

int arcxe_trace_write(struct xe_os *os, const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    const int head = snprintf(line, sizeof(line), "[%6llu ms] ", (unsigned long long)(xe_os_time_us() / 1000));
    va_start(ap, fmt);
    vsnprintf(line + head, sizeof(line) - (size_t)head - 1, fmt, ap);
    va_end(ap);
    size_t n = strlen(line);
    line[n++] = '\n';
    if (os->pmHold && os->logLock) {
        // (re-checked under the lock: arcxe_trace_release ends the hold under it)
        IOLockLock(os->logLock);
        if (os->pmHold) {
            if (os->traceHoldUsed + n <= sizeof(os->traceHold)) {
                memcpy(os->traceHold + os->traceHoldUsed, line, n);
                os->traceHoldUsed += (uint32_t)n;
            } else {
                os->traceHoldDropped++;
            }
            IOLockUnlock(os->logLock);
            return 0;
        }
        IOLockUnlock(os->logLock);
    }
    const int err = traceAppend(line, n);
    if (err) os->traceErrors++;
    return err;
}

void arcxe_trace_release(struct xe_os *os)
{
    if (!os->logLock) {
        os->pmHold = false;
        return;
    }
    char *text = (char *)IOMalloc(sizeof(os->traceHold));
    IOLockLock(os->logLock);
    const uint32_t used = text ? os->traceHoldUsed : 0, dropped = os->traceHoldDropped;
    if (text && used) memcpy(text, os->traceHold, used);
    os->traceHoldUsed = 0;
    os->traceHoldDropped = 0;
    os->pmHold = false;
    IOLockUnlock(os->logLock);
    if (used && traceAppend(text, used)) os->traceErrors++;
    if (text) IOFree(text, sizeof(os->traceHold));
    if (dropped) arcxe_trace_write(os, "  (%u line(s) of the power change did not fit the buffer they were held in)", dropped);
}

void xe_os_checkpoint(struct xe_os *os, const char *what)
{
    // A bring-up records every step durably. Work done for a client does not: a disk write per step would make a
    // buffer allocation cost milliseconds, and the steps are the same ones the bring-up has just shown to work.
    // Never write a checkpoint on a user process's thread (e.g. WindowServer calling displaySetModeForFb during
    // bring-up): doing so triggers a sandbox denial even with kernel vfs context.
    if (os->traceOn && !os->serving && current_task() == kernel_task) arcxe_trace_write(os, "  %s", what);
}

// --- what the card looks like from outside --------------------------------------------------------------------------
// Configuration space of the card and of every bridge between it and the root: it stays readable when the card's
// memory decode is off or the card is in D3, and reads all ones when the card is gone from the bus.

static void snapshotOne(struct xe_os *os, IOPCIDevice *dev, unsigned depth)
{
    const uint16_t ven = dev->configRead16(0x00), did = dev->configRead16(0x02);
    const uint16_t cmd = dev->configRead16(0x04), sts = dev->configRead16(0x06);
    const bool bridge = (dev->configRead8(0x0e) & 0x7f) == 1;
    UInt8 pm = 0, pcie = 0;
    uint16_t pmcsr = 0xffff, devsta = 0xffff, lnkctl = 0xffff, lnksta = 0xffff;
    if (dev->findPCICapability(kIOPCIPowerManagementCapability, &pm) && pm) pmcsr = dev->configRead16(pm + 4);
    if (dev->findPCICapability(kIOPCIPCIExpressCapability, &pcie) && pcie) {
        devsta = dev->configRead16(pcie + 0x0a);
        lnkctl = dev->configRead16(pcie + 0x10);
        lnksta = dev->configRead16(pcie + 0x12);
    }
    if (bridge) {
        xe_os_log(os, "pci   bridge+%u %04x:%04x cmd %04x sts %04x pmcsr %04x devsta %04x lnkctl %04x lnksta %04x "
                  "buses %u-%u mem %04x-%04x pref %04x-%04x bridgectl %04x", depth, ven, did, cmd, sts, pmcsr, devsta,
                  lnkctl, lnksta, dev->configRead8(0x19), dev->configRead8(0x1a), dev->configRead16(0x20),
                  dev->configRead16(0x22), dev->configRead16(0x24), dev->configRead16(0x26), dev->configRead16(0x3e));
    } else {
        xe_os_log(os, "pci   card %04x:%04x cmd %04x sts %04x pmcsr %04x devsta %04x lnkctl %04x lnksta %04x "
                  "BAR0 %08x%08x BAR2 %08x%08x", ven, did, cmd, sts, pmcsr, devsta, lnkctl, lnksta,
                  dev->configRead32(0x14), dev->configRead32(0x10), dev->configRead32(0x1c), dev->configRead32(0x18));
    }
}

// The link as the port above the card sees it, in one short line for the trace: the root port (the last PCI device
// on the way up, the processor's or chipset's port; never part of the card) with its link status, device status and,
// if it has the capability, its AER uncorrectable and root error status; with card, also the vendor ID and link
// status of every device between that port and the card, and the card's own vendor ID and command register.
// Configuration space only. Without card nothing of the card is read at all.
size_t arcxe_link_words(struct xe_os *os, char *out, size_t cap, bool card, uint16_t *rootDevsta)
{
    if (rootDevsta) *rootDevsta = 0xffff;
    if (!out || !cap) return 0;
    out[0] = 0;
    IOPCIDevice *chain[8];
    unsigned n = 0, depth = 0;
    for (IOService *s = os->pci; s && depth < 12 && n < 8; s = s->getProvider(), depth++)
        if (IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, s)) chain[n++] = dev;
    if (n < 2) return (size_t)snprintf(out, cap, "no port above the card");
    size_t len = 0;
    IOPCIDevice *root = chain[n - 1];
    UInt8 pcie = 0;
    uint16_t lnksta = 0xffff, devsta = 0xffff;
    if (root->findPCICapability(kIOPCIPCIExpressCapability, &pcie) && pcie) {
        lnksta = root->configRead16(pcie + 0x12);
        devsta = root->configRead16(pcie + 0x0a);
    }
    if (rootDevsta) *rootDevsta = devsta;
    IOByteCount aer = 0;
    len += (size_t)snprintf(out + len, cap - len, "root %s lnksta %04x devsta %04x", root->getName(), lnksta, devsta);
    if (len < cap && root->extendedFindPCICapability(kIOPCIExpressErrorReportingCapability, &aer) && aer)
        len += (size_t)snprintf(out + len, cap - len, " aer ue %08x root %08x", root->extendedConfigRead32(aer + 0x04),
                                root->extendedConfigRead32(aer + 0x30));
    if (card && (devsta == 0xffff || (devsta & 0x7))) {
        // The root port reports an error (or does not answer): the card is not read, since a card that has gone
        // from the bus makes every read wait for a completion timeout.
        if (len < cap) len += (size_t)snprintf(out + len, cap - len, " | the card is not read (the root port reports an error)");
    } else if (card) {
        for (int i = (int)n - 2; i >= 0 && len < cap; i--) {
            IOPCIDevice *d = chain[i];
            UInt8 pc = 0;
            const uint16_t ven = d->configRead16(0x00);
            uint16_t ls = 0xffff;
            if (d->findPCICapability(kIOPCIPCIExpressCapability, &pc) && pc) ls = d->configRead16(pc + 0x12);
            if (i == 0)
                len += (size_t)snprintf(out + len, cap - len, " | card %04x cmd %04x", ven, d->configRead16(0x04));
            else
                len += (size_t)snprintf(out + len, cap - len, " | %s %04x lnksta %04x", d->getName(), ven, ls);
        }
    }
    return len < cap ? len : cap - 1;
}

// PCIe Advanced Error Reporting, read at boot (config boot-aer=1, or 2 to clear what was read). The error status
// registers are sticky: they survive a warm reset, so on the boot after one that died they still say what went
// wrong on the link (an unexpected link-down, completion timeouts, receiver errors and so on). Each device from the
// root port down to the card gets one trace line. Nothing of the card is read if the root port reports an error in
// this boot, or once a device on the way down does not answer. Configuration space only; with clear, the status
// bits that were set are written back (they are write-one-to-clear), so the next boot shows only what is new.
static size_t aerNames(uint32_t v, bool ue, char *out, size_t cap)
{
    static const struct { uint8_t bit; const char *name; } kUE[] = {
        {4, "data-link-protocol"}, {5, "surprise-down"}, {12, "poisoned-TLP"}, {13, "flow-control"},
        {14, "completion-timeout"}, {15, "completer-abort"}, {16, "unexpected-completion"}, {17, "receiver-overflow"},
        {18, "malformed-TLP"}, {19, "ECRC"}, {20, "unsupported-request"}, {21, "ACS"}, {22, "internal"},
    }, kCE[] = {
        {0, "receiver"}, {6, "bad-TLP"}, {7, "bad-DLLP"}, {8, "replay-rollover"}, {12, "replay-timeout"},
        {13, "advisory-non-fatal"}, {14, "corrected-internal"}, {15, "header-log-overflow"},
    };
    size_t len = 0;
    if (cap) out[0] = 0;
    const auto *table = ue ? kUE : kCE;
    const unsigned count = ue ? sizeof(kUE) / sizeof(kUE[0]) : sizeof(kCE) / sizeof(kCE[0]);
    for (unsigned i = 0; i < count && len < cap; i++)
        if (v & (1u << table[i].bit))
            len += (size_t)snprintf(out + len, cap - len, "%s%s", len ? "," : "", table[i].name);
    if (!v && len < cap) len += (size_t)snprintf(out + len, cap - len, "none");
    return len;
}

void arcxe_aer_report(struct xe_os *os, bool clear)
{
    IOPCIDevice *chain[8];
    unsigned n = 0, depth = 0;
    for (IOService *s = os->pci; s && depth < 12 && n < 8; s = s->getProvider(), depth++)
        if (IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, s)) chain[n++] = dev;
    if (n < 1) return;
    IOPCIDevice *root = chain[n - 1];
    UInt8 rpcie = 0;
    uint16_t rdevsta = 0xffff;
    if (root->findPCICapability(kIOPCIPCIExpressCapability, &rpcie) && rpcie) rdevsta = root->configRead16(rpcie + 0x0a);
    const bool rootError = rdevsta == 0xffff || (rdevsta & 0x7);
    for (int i = (int)n - 1; i >= 0; i--) {
        IOPCIDevice *d = chain[i];
        if (i != (int)n - 1) {
            if (rootError) {
                arcxe_trace_write(os, "  aer: the root port reports an error in this boot (Device Status %04x): "
                                  "nothing of the card is read", rdevsta);
                return;
            }
            const uint16_t vendor = d->configRead16(0x00);
            if (vendor == 0xffff || vendor == 0x0000) {
                arcxe_trace_write(os, "  aer %s: does not answer (vendor %04x): nothing below it is read", d->getName(),
                                  vendor);
                return;
            }
        }
        UInt8 pcie = 0;
        uint16_t devsta = 0xffff, lnksta = 0xffff;
        if (d->findPCICapability(kIOPCIPCIExpressCapability, &pcie) && pcie) {
            devsta = d->configRead16(pcie + 0x0a);
            lnksta = d->configRead16(pcie + 0x12);
        }
        IOByteCount aer = 0;
        if (!d->extendedFindPCICapability(kIOPCIExpressErrorReportingCapability, &aer) || !aer) {
            arcxe_trace_write(os, "  aer %s %04x:%04x: no AER capability; devsta %04x lnksta %04x", d->getName(),
                              d->configRead16(0x00), d->configRead16(0x02), devsta, lnksta);
            continue;
        }
        const uint32_t ue = d->extendedConfigRead32(aer + 0x04), uemask = d->extendedConfigRead32(aer + 0x08);
        const uint32_t uesev = d->extendedConfigRead32(aer + 0x0c), ce = d->extendedConfigRead32(aer + 0x10);
        const uint32_t ctl = d->extendedConfigRead32(aer + 0x18);
        uint32_t hdr[4];
        for (unsigned k = 0; k < 4; k++) hdr[k] = d->extendedConfigRead32(aer + 0x1c + 4 * k);
        char uen[200], cen[120];
        aerNames(ue, true, uen, sizeof(uen));
        aerNames(ce, false, cen, sizeof(cen));
        bool cleared = false;
        if (clear && ue != 0xffffffff && ce != 0xffffffff && (ue || ce)) {
            if (ue) d->extendedConfigWrite32(aer + 0x04, ue);
            if (ce) d->extendedConfigWrite32(aer + 0x10, ce);
            cleared = true;
        }
        arcxe_trace_write(os, "  aer %s %04x:%04x: uncorrectable %08x [%s] severity %08x mask %08x | correctable "
                          "%08x [%s] | first %u header %08x %08x %08x %08x | devsta %04x lnksta %04x%s",
                          d->getName(), d->configRead16(0x00), d->configRead16(0x02), ue, uen, uesev, uemask, ce, cen,
                          ctl & 0x1f, hdr[0], hdr[1], hdr[2], hdr[3], devsta, lnksta, cleared ? " (cleared)" : "");
    }
}

void arcxe_pci_snapshot(struct xe_os *os, const char *when)
{
    xe_os_log(os, "pci snapshot (%s)", when);
    unsigned depth = 0;
    for (IOService *s = os->pci; s && depth < 12; s = s->getProvider(), depth++) {
        if (IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, s)) snapshotOne(os, dev, depth);
    }
}

// Samples configuration space of the card and its bridges every stepMs for durationMs and logs a line whenever
// anything differs from the sample before: power state, memory decode, link status, BAR, bridge windows. With mmio,
// one register (GU_CNTL) is read as well, to see when the register BAR itself stops answering. Nothing is written.
void arcxe_pci_watch(struct xe_os *os, uint32_t durationMs, uint32_t stepMs, bool mmio)
{
    enum { kMaxDevs = 6 };
    IOPCIDevice *devs[kMaxDevs];
    UInt8 pm[kMaxDevs], pcie[kMaxDevs];
    unsigned ndevs = 0, depth = 0;
    for (IOService *s = os->pci; s && depth < 12 && ndevs < kMaxDevs; s = s->getProvider(), depth++) {
        if (IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, s)) {
            pm[ndevs] = pcie[ndevs] = 0;
            dev->findPCICapability(kIOPCIPowerManagementCapability, &pm[ndevs]);
            dev->findPCICapability(kIOPCIPCIExpressCapability, &pcie[ndevs]);
            devs[ndevs++] = dev;
        }
    }
    if (stepMs < 5) stepMs = 5;
    char last[360] = "", now[360];
    uint32_t samples = 0, changes = 0;
    const uint64_t start = xe_os_time_us();
    xe_os_log(os, "watch: %u ms every %u ms, %u devices%s; fields per device: vendor cmd pmcsr devsta lnksta (card: +BAR0, "
              "bridges: +bridgectl +membase)", durationMs, stepMs, ndevs, mmio ? ", plus GU_CNTL" : "");
    for (;;) {
        const uint32_t t = (uint32_t)((xe_os_time_us() - start) / 1000);
        size_t n = 0;
        for (unsigned i = 0; i < ndevs && n < sizeof(now) - 60; i++) {
            IOPCIDevice *d = devs[i];
            n += (size_t)snprintf(now + n, sizeof(now) - n, "%s%04x %04x %04x %04x %04x %08x", i ? " | " : "",
                                  d->configRead16(0x00), d->configRead16(0x04),
                                  pm[i] ? d->configRead16(pm[i] + 4) : 0xffff,
                                  pcie[i] ? d->configRead16(pcie[i] + 0x0a) : 0xffff,
                                  pcie[i] ? d->configRead16(pcie[i] + 0x12) : 0xffff,
                                  i ? ((uint32_t)d->configRead16(0x3e) << 16) | d->configRead16(0x20) : d->configRead32(0x10));
        }
        if (mmio && n < sizeof(now) - 20)
            snprintf(now + n, sizeof(now) - n, " || GU %08x", xe_os_read32(os, 0x101010));
        samples++;
        if (strncmp(now, last, sizeof(now))) {
            xe_os_log(os, "watch +%5u ms: %s", t, now);
            strlcpy(last, now, sizeof(last));
            changes++;
        }
        if (t >= durationMs || os->stopping) break;
        IOSleep(stepMs);
    }
    xe_os_log(os, "watch: done, %u samples, %u distinct states", samples, changes);
}

// Follows the IOKit power state of the card, of every PCI device above it and of the framebuffer driver on it for
// durationMs, logging each change. It asks IOKit only: neither registers nor configuration space are read, so it is
// safe at any time, including while the display stack is starting.
void arcxe_pm_watch(struct xe_os *os, uint32_t durationMs, uint32_t stepMs)
{
    enum { kMaxDevs = 6 };
    IOService *devs[kMaxDevs + 1];
    uint32_t last[kMaxDevs + 1];
    unsigned ndevs = 0, depth = 0;
    for (IOService *s = os->pci; s && depth < 12 && ndevs < kMaxDevs; s = s->getProvider(), depth++) {
        if (OSDynamicCast(IOPCIDevice, s)) { devs[ndevs] = s; last[ndevs] = ~0u; ndevs++; }
    }
    IOService *fb = nullptr;            // retained once found
    uint32_t fbLast = ~0u, changes = 0;
    if (stepMs < 1) stepMs = 1;
    const uint64_t start = xe_os_time_us();
    xe_os_log(os, "settle: %u ms, following IOKit power states of %u PCI devices (2 = on); no hardware access",
              durationMs, ndevs);
    for (uint32_t tick = 0;; tick++) {
        const uint32_t t = (uint32_t)((xe_os_time_us() - start) / 1000);
        for (unsigned i = 0; i < ndevs; i++) {
            const uint32_t st = devs[i]->getPowerState();
            if (st != last[i]) {
                xe_os_log(os, "settle +%5u ms: %s power state %d -> %u", t, devs[i]->getName(), (int)last[i], st);
                last[i] = st;
                changes++;
            }
        }
        if (!fb && (tick % 25) == 0) {
            if (OSIterator *it = os->pci->getClientIterator()) {
                while (OSObject *o = it->getNextObject()) {
                    IOService *c = OSDynamicCast(IOService, o);
                    if (c && c->metaCast("IOFramebuffer")) { fb = c; fb->retain(); break; }
                }
                it->release();
            }
            if (fb) xe_os_log(os, "settle +%5u ms: framebuffer driver %s (%s) is on the card", t, fb->getName(),
                              fb->getMetaClass()->getClassName());
        }
        if (fb) {
            const uint32_t st = fb->getPowerState();
            if (st != fbLast) {
                xe_os_log(os, "settle +%5u ms: framebuffer power state %d -> %u", t, (int)fbLast, st);
                fbLast = st;
                changes++;
            }
        }
        if (t >= durationMs || os->stopping) break;
        IOSleep(stepMs);
    }
    if (fb) fb->release();
    xe_os_log(os, "settle: done, %u power state changes seen", changes);
}

// Is the card where a driver may touch it: present, in D0, memory decode on? Configuration space only.
bool arcxe_pci_ready(struct xe_os *os)
{
    IOPCIDevice *dev = os->pci;
    const uint16_t ven = dev->configRead16(0x00), cmd = dev->configRead16(0x04);
    UInt8 pm = 0;
    uint16_t pmcsr = 0;
    if (dev->findPCICapability(kIOPCIPowerManagementCapability, &pm) && pm) pmcsr = dev->configRead16(pm + 4);
    const bool ok = ven == 0x8086 && (cmd & 0x2) && (pmcsr & 0x3) == 0;
    if (!ok)
        xe_os_log(os, "ERROR: the card is not usable right now: vendor %04x, command %04x, PMCSR %04x (D%u)", ven, cmd,
                  pmcsr, pmcsr & 0x3);
    return ok;
}

void xe_os_device_lost(struct xe_os *os, const char *where)
{
    os->deviceLost++;
    arcxe_pci_snapshot(os, where);
}

// Reads the start or the end (tail) of a small root-owned file. *len is how much was read.
int arcxe_read_small(const char *path, char *buf, size_t cap, size_t *len, bool tail)
{
    *len = 0;
    vnode_t root = vfs_rootvnode();
    if (!root) return ENOENT;
    vnode_put(root);

    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULLVP;
    int err = vnode_open(path, FREAD, 0, 0, &vp, ctx);
    if (err) return err;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    err = vnode_getattr(vp, &va, ctx);
    if (!err && (va.va_uid != 0 || (va.va_mode & 022))) err = EPERM;
    if (!err && va.va_data_size) {
        const size_t n = va.va_data_size < cap ? (size_t)va.va_data_size : cap;
        const off_t off = tail ? (off_t)(va.va_data_size - n) : 0;
        int resid = 0;
        err = vn_rdwr(UIO_READ, vp, (caddr_t)buf, (int)n, off, UIO_SYSSPACE, IO_NODELOCKED, vfs_context_ucred(ctx),
                      &resid, vfs_context_proc(ctx));
        if (!err) *len = n - (size_t)resid;
    }
    vnode_close(vp, FREAD, ctx);
    return err;
}

// Replace a small root-owned file's contents and force them onto disk. The old contents are truncated first: a
// caller consuming a one-shot switch must not leave that switch behind if the machine stops during the write.
int arcxe_replace_small(const char *path, const char *buf, size_t len)
{
    vnode_t root = vfs_rootvnode();
    if (!root) return ENOENT;
    vnode_put(root);
    if (len > 16384) return EFBIG;

    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULLVP;
    int err = vnode_open(path, FWRITE, 0, 0, &vp, ctx);
    if (err) return err;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    err = vnode_getattr(vp, &va, ctx);
    if (!err && (va.va_uid != 0 || (va.va_mode & 022))) err = EPERM;
    if (!err) {
        VATTR_INIT(&va);
        VATTR_SET(&va, va_data_size, 0);
        err = vnode_setattr(vp, &va, ctx);
    }
    if (!err && len) {
        int resid = 0;
        err = vn_rdwr(UIO_WRITE, vp, (caddr_t)(uintptr_t)buf, (int)len, 0, UIO_SYSSPACE,
                      IO_NODELOCKED | IO_SYNC | IO_UNIT, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (!err && resid) err = EIO;
    }
    if (!err) {
        err = VNOP_FSYNC(vp, MNT_WAIT, ctx);
        if (!err) err = VNOP_IOCTL(vp, F_FULLFSYNC, (caddr_t)nullptr, 0, ctx);
    }
    vnode_close(vp, FWRITE, ctx);
    return err;
}

// --- memory the GPU reads and writes ---------------------------------------------------------------------------------
// Wired pages below 2^46 (the widest address a DG2 can use). The address given to the card is the page's physical
// address: this requires that no IOMMU remaps the card (OpenCore: Kernel > Quirks > DisableIoMapper), exactly as the
// reference driver does. If one does remap it, the card reads garbage, its boot ROM rejects the firmware and the
// bring-up stops with that error; nothing is corrupted, because the card is only ever told to read these pages
// until the GuC is running.

struct ArcXeDmaPriv {
    IOBufferMemoryDescriptor *pages;    // the buffer itself
    IOBufferMemoryDescriptor *table;    // the u64 address per page
};

int xe_os_dma_alloc(struct xe_os *os, size_t size, struct xe_dma *dma)
{
    const size_t bytes = (size + PAGE_SIZE - 1) & ~((size_t)PAGE_SIZE - 1);
    const uint32_t npages = (uint32_t)(bytes / PAGE_SIZE);
    bzero(dma, sizeof(*dma));
    if (!bytes || bytes > (256u << 20)) return -EINVAL;

    ArcXeDmaPriv *priv = IONewZero(ArcXeDmaPriv, 1);
    if (!priv) return -ENOMEM;
    priv->pages = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, kIODirectionInOut, bytes,
                                                                   0x00003FFFFFFFF000ull);
    priv->table = IOBufferMemoryDescriptor::withCapacity(npages * sizeof(uint64_t), kIODirectionInOut);
    bool prepared = false;
    if (priv->pages && priv->table && priv->pages->prepare() == kIOReturnSuccess) {
        prepared = true;
        uint64_t *table = (uint64_t *)priv->table->getBytesNoCopy();
        bool ok = true;
        for (uint32_t i = 0; i < npages && ok; i++) {
            IOByteCount len = 0;
            const addr64_t phys = priv->pages->getPhysicalSegment((IOByteCount)i * PAGE_SIZE, &len, kIOMemoryMapperNone);
            ok = phys && !(phys & (PAGE_SIZE - 1)) && len >= PAGE_SIZE;
            table[i] = phys;
        }
        if (ok) {
            bzero(priv->pages->getBytesNoCopy(), bytes);
            dma->cpu = priv->pages->getBytesNoCopy();
            dma->pages = table;
            dma->npages = npages;
            dma->priv = priv;
            os->dmaLive++;
            return 0;
        }
    }
    if (prepared) priv->pages->complete();
    OSSafeReleaseNULL(priv->pages);
    OSSafeReleaseNULL(priv->table);
    IODelete(priv, ArcXeDmaPriv, 1);
    return -ENOMEM;
}

void xe_os_dma_free(struct xe_os *os, struct xe_dma *dma)
{
    ArcXeDmaPriv *priv = (ArcXeDmaPriv *)dma->priv;
    if (!priv) return;
    priv->pages->complete();
    OSSafeReleaseNULL(priv->pages);
    OSSafeReleaseNULL(priv->table);
    IODelete(priv, ArcXeDmaPriv, 1);
    bzero(dma, sizeof(*dma));
    os->dmaLive--;
}

// --- a window onto video memory --------------------------------------------------------------------------------------
// Windows onto BAR 2, mapped uncached so that what the core writes (page tables, a batch) is in video memory before
// the card is told to look. The firmware's framebuffer at the start of BAR 2 is mapped by macOS's own framebuffer
// driver; the core never asks for that part.

void *xe_os_vram_map(struct xe_os *os, u64 offset, size_t size)
{
    if (!size || (offset & (PAGE_SIZE - 1)) || (size & (PAGE_SIZE - 1))) return nullptr;
    if (offset + size > os->barLen[2] || offset + size < offset) return nullptr;
    unsigned slot = 0;
    while (slot < ARCXE_MAX_VRAM_MAPS && os->vramMaps[slot].map) slot++;
    if (slot == ARCXE_MAX_VRAM_MAPS) return nullptr;
    IODeviceMemory *mem = os->pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    if (!mem) return nullptr;
    IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache, offset, size);
    if (!map) return nullptr;
    if (map->getLength() < size || !map->getVirtualAddress()) { map->release(); return nullptr; }
    os->vramMaps[slot].map = map;
    os->vramMaps[slot].cpu = (void *)map->getVirtualAddress();
    os->vramMaps[slot].size = size;
    os->vramMapsLive++;
    return os->vramMaps[slot].cpu;
}

void xe_os_vram_unmap(struct xe_os *os, void *cpu, size_t size)
{
    for (unsigned slot = 0; cpu && slot < ARCXE_MAX_VRAM_MAPS; slot++) {
        if (!os->vramMaps[slot].map || os->vramMaps[slot].cpu != cpu) continue;
        if (os->vramMaps[slot].size != size) os->vramBadUnmaps++;
        os->vramMaps[slot].map->release();
        os->vramMaps[slot].map = nullptr;
        os->vramMaps[slot].cpu = nullptr;
        os->vramMaps[slot].size = 0;
        os->vramMapsLive--;
        return;
    }
    os->vramBadUnmaps++;        // not a window that is open
}

// --- the core's bookkeeping memory -----------------------------------------------------------------------------------

void *xe_os_alloc(struct xe_os *os, size_t size)
{
    if (!size) return nullptr;
    void *p = IOMallocZero(size);
    if (p) {
        os->heapLive++;
        os->heapBytes += size;
    }
    return p;
}

void xe_os_free(struct xe_os *os, void *p, size_t size)
{
    if (!p) return;
    IOFree(p, size);
    os->heapLive--;
    os->heapBytes -= size;
}

// --- processes -------------------------------------------------------------------------------------------------------
// `task` is the task that opened the user client. Its memory is read and written only on its own threads (a call it
// makes); the driver's own client (task NULL) passes kernel addresses.

int xe_os_copy_from_user(struct xe_os *os, void *task, u64 uaddr, void *dst, size_t size)
{
    if (!uaddr) return -EFAULT;
    if (!task) {
        memcpy(dst, (const void *)(uintptr_t)uaddr, size);
        return 0;
    }
    if (current_task() != (task_t)task || copyin((user_addr_t)uaddr, dst, size)) {
        os->userCopyFaults++;
        return -EFAULT;
    }
    return 0;
}

int xe_os_copy_to_user(struct xe_os *os, void *task, u64 uaddr, const void *src, size_t size)
{
    if (!uaddr) return -EFAULT;
    if (!task) {
        memcpy((void *)(uintptr_t)uaddr, src, size);
        return 0;
    }
    if (current_task() != (task_t)task || copyout(src, (user_addr_t)uaddr, size)) {
        os->userCopyFaults++;
        return -EFAULT;
    }
    return 0;
}

// A buffer in the process's address space: the wired pages of a system-memory buffer, or a piece of BAR 2. The
// mapping is the driver's object: it stays until xe_os_user_unmap, whatever the process does with the address.
// It is a mapping of its own every time (kIOMapUnique, in arcxe_user_map_options): without that IOKit hands back
// the mapping the task already has of the same memory, and unmapping one view below would take away the other.
int xe_os_user_map(struct xe_os *os, void *task, const struct xe_dma *dma, u64 vram_offset, u64 size,
                   bool write_combine, u64 *addr, void **handle)
{
    *addr = 0;
    *handle = nullptr;
    if (!task || !size || (size & (PAGE_SIZE - 1))) return -EINVAL;
    IOMemoryMap *map = nullptr;
    if (dma) {
        ArcXeDmaPriv *priv = (ArcXeDmaPriv *)dma->priv;
        if (!priv || !priv->pages || size != (u64)dma->npages * PAGE_SIZE) return -EINVAL;
        map = priv->pages->createMappingInTask((task_t)task, 0, arcxe_user_map_options(write_combine));
    } else {
        if ((vram_offset & (PAGE_SIZE - 1)) || vram_offset + size > os->barLen[2] || vram_offset + size < vram_offset)
            return -ENXIO;
        IODeviceMemory *mem = os->pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
        if (!mem) return -ENXIO;
        map = mem->createMappingInTask((task_t)task, 0, arcxe_user_map_options(true), vram_offset, size);
    }
    if (!map) return -ENOMEM;
    if (map->getLength() < size || !map->getAddress()) {
        map->release();
        return -ENOMEM;
    }
    *addr = map->getAddress();
    *handle = map;
    os->userMapsLive++;
    return 0;
}

void xe_os_user_unmap(struct xe_os *os, void *task, void *handle)
{
    IOMemoryMap *map = (IOMemoryMap *)handle;
    if (!map) return;
    map->unmap();           // out of the process now, not when the last reference to the object goes
    map->release();
    os->userMapsLive--;
}

// A range of the process's own memory, wired for the card (a user pointer). An IOMemoryDescriptor on the range,
// prepared: from then on the pages are wired and are held by the descriptor, not by the process's mapping of them, so
// they stay these pages until complete(), whatever the process does with the addresses, and after it has exited. The
// address given to the card is the page's physical address, as for the driver's own pages (no IOMMU: see above).

struct ArcXePinPriv {
    IOMemoryDescriptor *mem;            // the process's range
    IOBufferMemoryDescriptor *table;    // the u64 address per page
    uint64_t bytes;
};

int xe_os_user_pin(struct xe_os *os, void *task, u64 uaddr, u64 size, bool read_only, struct xe_dma *dma)
{
    bzero(dma, sizeof(*dma));
    if (!task || !uaddr || !size || ((uaddr | size) & (PAGE_SIZE - 1)) || uaddr + size < uaddr) return -EINVAL;
    const uint64_t npages = size / PAGE_SIZE;
    if (npages > 0x1000000ull) return -EINVAL;              // 64 GiB: what a buffer object may be at most
    // a process's memory is wired on its own thread, in a call it makes
    if (current_task() != (task_t)task) return -EFAULT;

    ArcXePinPriv *priv = IONewZero(ArcXePinPriv, 1);
    if (!priv) return -ENOMEM;
    int err = -ENOMEM;
    // kIODirectionOut: the card only reads the memory, and the process need only be able to read it
    priv->mem = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)uaddr, (mach_vm_size_t)size,
                                                     read_only ? kIODirectionOut : kIODirectionInOut, (task_t)task);
    priv->table = IOBufferMemoryDescriptor::withCapacity((vm_size_t)(npages * sizeof(uint64_t)), kIODirectionInOut);
    bool prepared = false;
    if (priv->mem && priv->table) {
        err = -EFAULT;                                      // not the process's memory to use that way
        const IOReturn preparedResult = priv->mem->prepare();
        if (preparedResult != kIOReturnSuccess)
            IOLog("ArcXe: cannot wire %llu bytes of a client: prepare %#x\n", (unsigned long long)size, preparedResult);
        if (preparedResult == kIOReturnSuccess) {
            prepared = true;
            uint64_t *table = (uint64_t *)priv->table->getBytesNoCopy();
            bool ok = true;
            for (uint64_t i = 0; i < npages && ok; i++) {
                IOByteCount len = 0;
                const addr64_t phys = priv->mem->getPhysicalSegment((IOByteCount)(i * PAGE_SIZE), &len,
                                                                    kIOMemoryMapperNone);
                // (a DG2's page-table entry holds 46 bits of address)
                ok = phys && !(phys & (PAGE_SIZE - 1)) && len >= PAGE_SIZE && !(phys >> 46);
                if (!ok)
                    IOLog("ArcXe: cannot get client page %llu of %llu: physical %#llx, length %u\n",
                          (unsigned long long)i, (unsigned long long)npages, (unsigned long long)phys, (unsigned)len);
                table[i] = phys;
            }
            if (ok) {
                priv->bytes = size;
                dma->pages = table;
                dma->npages = (u32)npages;
                dma->priv = priv;
                os->userPinsLive++;
                os->userPinnedBytes += size;
                return 0;
            }
        }
    } else {
        IOLog("ArcXe: cannot describe %llu bytes of a client or its page table\n", (unsigned long long)size);
    }
    if (prepared) priv->mem->complete();
    OSSafeReleaseNULL(priv->mem);
    OSSafeReleaseNULL(priv->table);
    IODelete(priv, ArcXePinPriv, 1);
    return err;
}

void xe_os_user_unpin(struct xe_os *os, struct xe_dma *dma)
{
    ArcXePinPriv *priv = (ArcXePinPriv *)dma->priv;
    if (!priv) return;
    priv->mem->complete();
    os->userPinsLive--;
    os->userPinnedBytes -= priv->bytes;
    OSSafeReleaseNULL(priv->mem);
    OSSafeReleaseNULL(priv->table);
    IODelete(priv, ArcXePinPriv, 1);
    bzero(dma, sizeof(*dma));
}

// --- the card's interrupt --------------------------------------------------------------------------------------------
// One message-signalled interrupt (MSI), through an IOInterruptEventSource on a work loop of the driver's own. IOKit's
// part in interrupt context is its own (it notes the interrupt and wakes the work loop's thread); the action below
// runs on that thread, takes the core's lock and calls the core's handler. Nothing of the card is touched in
// interrupt context, and the core's handler never runs beside another thread that is in the core (arcxe_xnu.h).
//
// The event source is made at the first install and kept until the driver stops (arcxe_irq_teardown): it cannot be
// taken off its work loop with the core's lock held, because that waits for an action that may be waiting for the
// lock. Install and uninstall therefore only name and forget the handler and switch delivery on and off.

static struct xe_os *sIrqOS;        // the one card this driver has

static void arcxeIrqAction(OSObject *owner, IOInterruptEventSource *source, int count)
{
    struct xe_os *os = sIrqOS;
    if (!os || !os->coreLock) return;
    IOLockLock(os->coreLock);
    if (os->cardOff) {
        // (asleep, or waking before the card's configuration space is back: nothing of the card is touched)
        os->irqWhileOff++;
        IOLockUnlock(os->coreLock);
        return;
    }
    os->irqActions++;
    if (os->irqHandler) os->irqHandler(os->irqArg);
    else os->irqIgnored++;
    IOLockUnlock(os->coreLock);
}

static uint16_t msiControl(struct xe_os *os)
{
    UInt8 cap = 0;
    if (!os->pci->findPCICapability(kIOPCIMSICapability, &cap) || !cap) return 0xffff;
    return os->pci->configRead16(cap + 2);
}

int xe_os_irq_install(struct xe_os *os, void (*handler)(void *arg), void *arg)
{
    if (!os->irqSource) {
        // Which of the interrupts IOKit lists for the card is message-signalled.
        int index = -1, type = 0;
        for (int i = 0; i < 8; i++) {
            int t = 0;
            const IOReturn r = os->pci->getInterruptType(i, &t);
            if (r != kIOReturnSuccess) {
                if (!i) xe_os_log(os, "interrupt: IOKit lists no interrupt for the card (getInterruptType: %#x)", r);
                break;
            }
            xe_os_log(os, "interrupt %d of the card: IOKit type %#x%s", i, t,
                      (t & kIOInterruptTypePCIMessaged) ? " (message-signalled)" : "");
            if (index < 0 && (t & kIOInterruptTypePCIMessaged)) { index = i; type = t; }
        }
        if (index < 0) {
            xe_os_log(os, "ERROR: IOKit has no message-signalled interrupt for the card");
            return -ENODEV;
        }
        os->msiControlBefore = msiControl(os);
        IOWorkLoop *loop = IOWorkLoop::workLoop();
        IOInterruptEventSource *source = loop ?
            IOInterruptEventSource::interruptEventSource(os->service, &arcxeIrqAction, os->pci, index) : nullptr;
        if (!source) {
            // registerInterrupt on the PCI device said no: somebody else has this interrupt, or MSI cannot be set up
            xe_os_log(os, "ERROR: IOKit would not register interrupt %d of the card (type %#x, MSI control %#06x)%s",
                      index, type, os->msiControlBefore, loop ? "" : ": no work loop");
            OSSafeReleaseNULL(loop);
            return -ENODEV;
        }
        source->disable();                  // nothing is delivered before xe_os_irq_enable
        const IOReturn added = loop->addEventSource(source);
        if (added != kIOReturnSuccess) {
            xe_os_log(os, "ERROR: the interrupt's event source could not be added to its work loop (%#x)", added);
            source->release();
            loop->release();
            return -ENODEV;
        }
        os->irqWorkLoop = loop;
        os->irqSource = source;
        os->irqIndex = index;
        os->irqType = type;
        xe_os_log(os, "interrupt %d of the card registered (type %#x); MSI control word %#06x", index, type,
                  os->msiControlBefore);
    }
    sIrqOS = os;
    os->irqHandler = handler;
    os->irqArg = arg;
    return 0;
}

void xe_os_irq_uninstall(struct xe_os *os)
{
    // (with the core's lock held: an action that is waiting for it finds no handler)
    os->irqHandler = nullptr;
    os->irqArg = nullptr;
    if (os->irqSource && os->irqOn) os->irqSource->disable();
    os->irqOn = false;
}

void xe_os_irq_enable(struct xe_os *os)
{
    if (!os->irqSource) return;
    os->irqSource->enable();
    os->irqOn = true;
    os->msiControlAfter = msiControl(os);
}

void xe_os_irq_disable(struct xe_os *os)
{
    if (os->irqSource && os->irqOn) os->irqSource->disable();
    os->irqOn = false;
}

// The caller is in the core and holds its lock: the sleep lets go of the lock, which is what lets the interrupt's
// thread in, and has it again when it returns.
int xe_os_irq_wait(struct xe_os *os, u32 timeout_us)
{
    if (!os->coreLock) return -ETIMEDOUT;
    AbsoluteTime deadline;
    clock_interval_to_deadline(timeout_us ? timeout_us : 1, kMicrosecondScale, &deadline);
    os->irqWaits++;
    os->irqWaiters++;
    const int how = IOLockSleepDeadline(os->coreLock, &os->irqEvent, deadline, THREAD_UNINT);
    os->irqWaiters--;
    return how == THREAD_AWAKENED ? 0 : -ETIMEDOUT;
}

void xe_os_irq_wake(struct xe_os *os)
{
    if (!os->coreLock) return;
    os->irqWakes++;
    if (os->irqWaiters)
        IOLockWakeup(os->coreLock, &os->irqEvent, false);
}

// The driver stops: the event source comes off its work loop. Not with the core's lock held (see above).
void arcxe_irq_teardown(struct xe_os *os)
{
    if (os->irqSource) {
        os->irqSource->disable();
        if (os->irqWorkLoop) os->irqWorkLoop->removeEventSource(os->irqSource);
        os->irqSource->release();
        os->irqSource = nullptr;
    }
    OSSafeReleaseNULL(os->irqWorkLoop);
    os->irqOn = false;
    if (sIrqOS == os) sIrqOS = nullptr;
}

// --- the core's timer ------------------------------------------------------------------------------------------------
// One thread call. Its function runs on a thread of the kernel's, takes the core's lock and calls the core's function,
// which, like the interrupt's handler, never sleeps: so it runs between two callers of the core or while the one
// caller is asleep in xe_os_irq_wait, and never beside one. The call is made at the first install and kept until the
// driver stops; install and uninstall only name and forget the core's function.

static void arcxeTimerCall(thread_call_param_t param0, thread_call_param_t param1)
{
    struct xe_os *os = (struct xe_os *)param0;
    if (!os || !os->coreLock) return;
    IOLockLock(os->coreLock);
    if (os->cardOff) {
        os->timerWhileOff++;
    } else if (os->timerFn) {
        os->timerFires++;
        os->timerFn(os->timerArg);
    } else {
        os->timerIgnored++;
    }
    IOLockUnlock(os->coreLock);
}

int xe_os_timer_install(struct xe_os *os, void (*fn)(void *arg), void *arg)
{
    if (!os->coreLock) return -ENODEV;
    if (!os->timerCall) {
        os->timerCall = thread_call_allocate(&arcxeTimerCall, (thread_call_param_t)os);
        if (!os->timerCall) {
            xe_os_log(os, "ERROR: the kernel gave no thread call for the timer");
            return -ENODEV;
        }
    }
    os->timerFn = fn;
    os->timerArg = arg;
    return 0;
}

void xe_os_timer_uninstall(struct xe_os *os)
{
    // (with the core's lock held: a call that is waiting for it finds no function)
    os->timerFn = nullptr;
    os->timerArg = nullptr;
    if (os->timerCall) thread_call_cancel(os->timerCall);
}

void xe_os_timer_arm(struct xe_os *os, u64 when_us)
{
    if (!os->timerCall || !os->timerFn) return;
    const u64 now = xe_os_time_us();
    const u64 delta = when_us > now ? when_us - now : 1;
    AbsoluteTime deadline;
    clock_interval_to_deadline((uint32_t)(delta > 0xffffffffull ? 0xffffffffull : delta), kMicrosecondScale, &deadline);
    os->timerArms++;
    thread_call_cancel(os->timerCall);
    thread_call_enter_delayed(os->timerCall, deadline);
}

void xe_os_timer_cancel(struct xe_os *os)
{
    if (os->timerCall) thread_call_cancel(os->timerCall);
}

// The driver stops: the call is freed once it is neither waiting nor running. Not with the core's lock held.
void arcxe_timer_teardown(struct xe_os *os)
{
    if (!os->timerCall) return;
    os->timerFn = nullptr;
    thread_call_cancel(os->timerCall);
    for (int tries = 0; tries < 1000 && !thread_call_free(os->timerCall); tries++) IOSleep(1);
    os->timerCall = nullptr;
}

// --- firmware files --------------------------------------------------------------------------------------------------
// Read with the vnode KPI. The file must be owned by root and not writable by anyone else: the card's boot ROM
// checks Intel's signature on the image, but the header is parsed by this driver first.

static int readFirmwareFile(const char *path, IOBufferMemoryDescriptor **out, size_t *outSize)
{
    vnode_t root = vfs_rootvnode();
    if (!root) return ENOENT;                   // no root filesystem yet
    vnode_put(root);

    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULLVP;
    int err = vnode_open(path, FREAD, 0, 0, &vp, ctx);
    if (err) return err;

    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    err = vnode_getattr(vp, &va, ctx);
    IOBufferMemoryDescriptor *md = nullptr;
    if (!err) {
        if (va.va_uid != 0 || (va.va_mode & 022)) err = EPERM;
        else if (va.va_data_size < 128 || va.va_data_size > (16u << 20)) err = EFBIG;
    }
    if (!err) {
        md = IOBufferMemoryDescriptor::withCapacity((vm_size_t)va.va_data_size, kIODirectionInOut);
        if (!md) err = ENOMEM;
    }
    if (!err) {
        int resid = 0;
        err = vn_rdwr(UIO_READ, vp, (caddr_t)md->getBytesNoCopy(), (int)va.va_data_size, 0, UIO_SYSSPACE,
                      IO_NODELOCKED, vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (!err && resid) err = EIO;
    }
    vnode_close(vp, FREAD, ctx);
    if (err) { OSSafeReleaseNULL(md); return err; }
    *out = md;
    *outSize = (size_t)va.va_data_size;
    return 0;
}

int xe_os_firmware_get(struct xe_os *os, const char *name, const void **data, size_t *size)
{
    char path[256];
    if (os->firmware) return -EBUSY;
    if (snprintf(path, sizeof(path), "%s/%s", ARCXE_FIRMWARE_DIR, name) >= (int)sizeof(path)) return -EINVAL;

    // /Library is on the Data volume, which can mount after the kext starts; wait for the file for up to a minute.
    IOBufferMemoryDescriptor *md = nullptr;
    size_t len = 0;
    int err = ENOENT;
    for (int tries = 0; tries < 120; tries++) {
        err = readFirmwareFile(path, &md, &len);
        if (err != ENOENT || os->stopping) break;
        IOSleep(500);
    }
    if (err == EPERM)
        xe_os_log(os, "ERROR: %s must be owned by root and not writable by group or others", path);
    if (err) return -err;
    os->firmware = md;
    *data = md->getBytesNoCopy();
    *size = len;
    return 0;
}

void xe_os_firmware_put(struct xe_os *os, const void *data, size_t size)
{
    OSSafeReleaseNULL(os->firmware);
}

int xe_os_firmware2_get(struct xe_os *os, const char *name, const void **data, size_t *size)
{
    char path[256];
    if (os->firmware2) return -EBUSY;
    if (snprintf(path, sizeof(path), "%s/%s", ARCXE_FIRMWARE_DIR, name) >= (int)sizeof(path)) return -EINVAL;

    IOBufferMemoryDescriptor *md = nullptr;
    size_t len = 0;
    const int err = readFirmwareFile(path, &md, &len);
    if (err == EPERM)
        xe_os_log(os, "ERROR: %s must be owned by root and not writable by group or others", path);
    if (err) return -err;
    os->firmware2 = md;
    *data = md->getBytesNoCopy();
    *size = len;
    return 0;
}

void xe_os_firmware2_put(struct xe_os *os, const void *data, size_t size)
{
    OSSafeReleaseNULL(os->firmware2);
}

} // extern "C"
