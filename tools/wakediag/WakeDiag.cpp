/*
 * WakeDiag: what wakes an AMD machine from S3. A diagnostic kext, apart from the driver.
 *
 * macOS says "Wake reason: ?" when AppleACPIPlatform finds no armed GPE it can name. This kext reads the chipset's
 * own wake registers at four points of every sleep and logs them after the wake:
 *
 *   pre-sleep   IOPlatformSleepAction    thread context, the CPUs still running (IOCPUSleepKernel)
 *   quiesce     IOPlatformQuiesceAction  interrupts off, one CPU, immediately before the platform's final S3 write
 *                                        (xnu osfmk/i386/acpi.c: acpi_hibernate -> IOCPURunPlatformQuiesceActions
 *                                        -> func(refcon))
 *   active      IOPlatformActiveAction   interrupts off, first thing after the resume, before AppleACPIPlatform
 *                                        looks at the wake (acpi_sleep_kernel -> IOCPURunPlatformActiveActions)
 *   post-resume IOPlatformWakeAction     thread context, the CPUs running again
 *
 * Each time: PM1 status and enable, GPE0 status and enable (I/O ports, addresses from the FCH's PMx60 and PMx68),
 * the FCH SMI block's event, SCI and SMI status registers (ACPI MMIO 0xFED80200), and for every PCI function its
 * PMCSR (PME_Status, PME_En, D-state) and for every PCIe root port its Root Status (PME status and requester),
 * read through ECAM pages mapped beforehand. The functions named in the personality's DisarmPME lose PME_En at
 * the quiesce point, so that they cannot wake the machine. A sticky AER mask bit set at quiesce and read back at
 * active tells which functions kept their power, and PM1_CNT's SLP_TYP which sleep state was entered. At quiesce and active it only reads (and for DisarmPME
 * writes) registers, into static memory;
 * the report is written later from a thread call: IOLog lines starting "WakeDiag:" and the registry property
 * "WakeDiag".
 *
 * AMD only (family 10h and later, an FCH at 0xFED80000); on anything else it loads and does nothing. Register
 * layout from coreboot (src/soc/amd/common/block/include/amdblocks/acpimmio_map.h, acpi.h, and the Cezanne
 * smi.h for the SCI event numbers, which are named here as Cezanne's; Renoir's FCH is the same family).
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <architecture/i386/pio.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <mach/kmod.h>

#define WAKEDIAG_VERSION "0.4.0"

#define FCH_MMIO_BASE   0xFED80000ull
#define FCH_SMI         0x200        // SMI block
#define FCH_PMIO        0x300        // PM registers (PMxNN)
#define FCH_ACPI        0x800        // the ACPI registers' MMIO copy (PM1 at 0x00, GPE0 at 0x14)

enum { kMaxDev = 96, kSnapCount = 4 };
enum { kPreSleep, kQuiesce, kActive, kPostResume };
static const char *const kSnapName[kSnapCount] = { "pre-sleep", "quiesce", "active", "post-resume" };

struct Dev {
    char name[16];
    uint8_t bus, dev, fn, pm, pcie, type;    // pm, pcie: capability offsets (0: none); type: PCIe port type
    uint8_t hdr;                             // header type (1: a bridge)
    uint16_t aer;                            // AER extended capability offset (0: none)
    uint16_t vid, did, pmc;
    bool disarm;                             // named in DisarmPME: PME_En cleared at the quiesce point
    volatile uint8_t *cfg;                   // this function's ECAM page
};

struct Snap {
    uint64_t when;
    uint32_t seq, devs, valid;
    uint16_t pm1Sts, pm1En, pm1Cnt;
    uint32_t gpeSts, gpeEn;
    uint32_t smi[8];                         // SMIx00..1C: event status/enable, SCI trig/level/status/enable
    uint32_t smiSts[5];                      // SMIx80..90: SMI status 0..4
    uint16_t pmcsr[kMaxDev];
    uint32_t rootSts[kMaxDev];
    uint16_t cmd[kMaxDev];                   // Command: 0 once a function has been reset or lost its power
    uint32_t busNums[kMaxDev];               // a bridge's primary/secondary/subordinate bus numbers
};

static Dev            gDev[kMaxDev];
static volatile uint32_t gDevCount;
static Snap           gSnap[kSnapCount];
static volatile uint32_t gCalls[kSnapCount];
static uint16_t       gPm1, gGpe0, gTmr, gPm1Cnt;   // I/O ports
static volatile uint8_t *gFch;               // ACPI MMIO page
static uint8_t        gSciMap[64];
static uint64_t       gEcam;
static uint32_t       gEcamBuses;

static const char *const kEventName[64] = {
    "GENINT1_L", "GENINT2_L", "AGPIO3", "LPCPME", "AGPIO4", "LPCPD", "SPKR", "AGPIO5",
    "WAKE_L", "LPC_SMI_L", "AGPIO6", "AGPIO7", "USBOC0_L", "USBOC1_L", "USBOC2_L", "USBOC3_L",
    "AGPIO23", "ESPI_RESET_L", "FANIN0", "SYSRESET_L", "AGPIO40", "PWR_BTN_L", "AGPIO9", "AGPIO8",
    "MP2_WAKE", "MP2_GPIO0", "ESPI_SYS", "ESPI_WAKE_PME", "MP2_GPIO1", "GPP_PME", "NB_GPP_HOT_PLUG", "rsvd31",
    "WAKE_L2", "PSP", "rsvd34", "rsvd35", "ESPI_SCI_B", "WLAN_PME", "BT_PME", "AZPME",
    "USB_PD_I2C4", "GPIO_CTL", "rsvd42", "ALT_HPET_ALARM", "FAN_THERMAL", "ASF", "I2S_WAKE", "SMBUS0_MASTER",
    "TWARN", "TRAFFIC_MON", "ILLB", "PWRBUTTON_UP", "PROCHOT", "APU_HW", "NB_SCI", "RAS_SERR",
    "XHC0_PME", "XHC1_PME", "ACDC_TIMER", "rsvd59", "rsvd60", "rsvd61", "rsvd62", "rsvd63",
};

static inline uint32_t rd32(volatile uint8_t *p, uint32_t off) { return *(volatile uint32_t *)(p + off); }
static inline uint16_t rd16(volatile uint8_t *p, uint32_t off) { return *(volatile uint16_t *)(p + off); }
static inline uint8_t  rd8(volatile uint8_t *p, uint32_t off)  { return *(volatile uint8_t *)(p + off); }
static inline void wr16(volatile uint8_t *p, uint32_t off, uint16_t v) { *(volatile uint16_t *)(p + off) = v; }

// DisarmPME (the personality's list of PCI names, e.g. XHC0, XHC1): those functions may not wake the machine. At
// the quiesce point, after the snapshot, their PMCSR gets PME_En cleared and PME_Status written 1 to clear it,
// the D-state left as it is. Nothing is put back at the wake: the function comes back through IOPCIFamily, which
// sets PME_En again at the next sleep.
enum { kMaxDisarm = 8 };
static char           gDisarmName[kMaxDisarm][16];
static uint32_t       gDisarmNames;
struct Disarm { uint32_t seq; uint16_t before, after; };
static Disarm         gDisarm[kMaxDev];

// Whether a function kept its power through the sleep: AER's Correctable Error Mask bits are sticky (RWS). A PCIe
// reset (PERST#, hot reset) leaves them; only losing power (without aux power) clears them. At quiesce one clear
// mask bit of a harmless error (receiver, bad TLP, bad DLLP, replay rollover, replay timeout) is set on every
// function with AER; at the active point it is read back and the original value written again.
struct Sticky { uint32_t seq, orig, bit, atWake; };
static Sticky         gSticky[kMaxDev];
static const uint32_t kStickyBits[] = { 1u << 0, 1u << 6, 1u << 7, 1u << 8, 1u << 12 };
static inline void wr32(volatile uint8_t *p, uint32_t off, uint32_t v) { *(volatile uint32_t *)(p + off) = v; }

static void cpuid(uint32_t leaf, uint32_t r[4])
{
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(0));
}

static uint64_t rdmsr(uint32_t msr)
{
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((uint64_t)hi << 32) | lo;
}

// Interrupts may be off and only one CPU running: registers into static memory, nothing else.
static void capture(int which, uint32_t seq)
{
    Snap *s = &gSnap[which];
    s->valid = 0;
    s->when = mach_absolute_time();
    s->seq = seq;
    if (gPm1) { s->pm1Sts = inw(gPm1); s->pm1En = inw((uint16_t)(gPm1 + 2)); }
    if (gPm1Cnt) s->pm1Cnt = inw(gPm1Cnt);
    if (gGpe0) { s->gpeSts = inl(gGpe0); s->gpeEn = inl((uint16_t)(gGpe0 + 4)); }
    if (gFch) {
        for (uint32_t i = 0; i < 8; i++) s->smi[i] = rd32(gFch, FCH_SMI + 4 * i);
        for (uint32_t i = 0; i < 5; i++) s->smiSts[i] = rd32(gFch, FCH_SMI + 0x80 + 4 * i);
    }
    uint32_t n = gDevCount;
    for (uint32_t i = 0; i < n; i++) {
        const Dev &d = gDev[i];
        s->pmcsr[i] = d.pm ? rd16(d.cfg, d.pm + 4) : 0;
        s->rootSts[i] = (d.pcie && d.type == 4) ? rd32(d.cfg, d.pcie + 0x20) : 0;
        s->cmd[i] = rd16(d.cfg, 4);
        s->busNums[i] = d.hdr == 1 ? rd32(d.cfg, 0x18) & 0xffffff : 0;
    }
    s->devs = n;
    s->valid = 1;
}

class Line {
public:
    char b[960];
    size_t n = 0;
    Line() { b[0] = 0; }
    void add(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        if (n >= sizeof(b) - 1) return;
        va_list ap;
        va_start(ap, fmt);
        int w = vsnprintf(b + n, sizeof(b) - n, fmt, ap);
        va_end(ap);
        if (w > 0) n += (size_t)w < sizeof(b) - n ? (size_t)w : sizeof(b) - 1 - n;
    }
};

class WakeDiag : public IOService {
    OSDeclareDefaultStructors(WakeDiag)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override;

private:
    const OSSymbol *fSym[kSnapCount] = {};
    thread_call_t fEnumCall = nullptr, fReportCall = nullptr;
    IOMemoryMap *fFchMap = nullptr;
    IOMemoryMap *fCfgMap[kMaxDev] = {};
    uint32_t fSleeps = 0, fReports = 0;
    OSArray *fLog = nullptr;
    char fInfo[600];

    bool setupAmd();
    void enumerate();
    void report();
    void emit(const char *line);
    void describeSnap(int which, const Snap &s, uint64_t base);
    static void enumWork(thread_call_param_t self, thread_call_param_t);
    static void reportWork(thread_call_param_t self, thread_call_param_t);
};

OSDefineMetaClassAndStructors(WakeDiag, IOService)

bool WakeDiag::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    static const char *const keys[kSnapCount] = {
        "IOPlatformSleepAction", "IOPlatformQuiesceAction", "IOPlatformActiveAction", "IOPlatformWakeAction" };
    for (int i = 0; i < kSnapCount; i++) fSym[i] = OSSymbol::withCString(keys[i]);
    fEnumCall = thread_call_allocate(&WakeDiag::enumWork, this);
    fReportCall = thread_call_allocate(&WakeDiag::reportWork, this);
    fInfo[0] = 0;
    setProperty("WakeDiagVersion", WAKEDIAG_VERSION);
    gDisarmNames = 0;
    if (OSArray *list = OSDynamicCast(OSArray, getProperty("DisarmPME")))
        for (unsigned i = 0; i < list->getCount() && gDisarmNames < kMaxDisarm; i++)
            if (OSString *n = OSDynamicCast(OSString, list->getObject(i)))
                strlcpy(gDisarmName[gDisarmNames++], n->getCStringNoCopy(), sizeof(gDisarmName[0]));

    if (!setupAmd()) {
        IOLog("WakeDiag " WAKEDIAG_VERSION ": %s; doing nothing\n", fInfo);
        setProperty("WakeDiagInfo", fInfo);
        registerService();
        return true;
    }
    IOLog("WakeDiag " WAKEDIAG_VERSION ": %s\n", fInfo);
    setProperty("WakeDiagInfo", fInfo);

    // Last before the sleep and first after it: the sleep and quiesce queues run in rising priority, the wake
    // and active queues in falling priority (xnu iokit/Kernel/IOPlatformActions.cpp).
    for (int i = 0; i < kSnapCount; i++) {
        OSNumber *pri = OSNumber::withNumber(0x7fffff00ull, 32);
        setProperty(keys[i], pri);
        pri->release();
    }
    // The PCI functions are listed once the boot has settled (and again before a report if none were).
    uint64_t deadline;
    clock_interval_to_deadline(20, kSecondScale, &deadline);
    thread_call_enter_delayed(fEnumCall, deadline);
    registerService();      // installs the platform actions
    return true;
}

void WakeDiag::stop(IOService *provider)
{
    // (thread_call_cancel_wait is not exported to kexts: free fails while the call is still running)
    thread_call_t *calls[] = { &fEnumCall, &fReportCall };
    for (thread_call_t *c : calls) {
        if (!*c) continue;
        thread_call_cancel(*c);
        while (!thread_call_free(*c)) { thread_call_cancel(*c); IOSleep(5); }
        *c = nullptr;
    }
    gDevCount = 0;
    gFch = nullptr; gPm1 = gGpe0 = 0;
    for (int i = 0; i < kMaxDev; i++) if (fCfgMap[i]) { fCfgMap[i]->release(); fCfgMap[i] = nullptr; }
    if (fFchMap) { fFchMap->release(); fFchMap = nullptr; }
    for (int i = 0; i < kSnapCount; i++) if (fSym[i]) { fSym[i]->release(); fSym[i] = nullptr; }
    if (fLog) { fLog->release(); fLog = nullptr; }
    IOService::stop(provider);
}

bool WakeDiag::setupAmd()
{
    uint32_t r[4];
    cpuid(0, r);
    char vendor[13];
    memcpy(vendor, &r[1], 4); memcpy(vendor + 4, &r[3], 4); memcpy(vendor + 8, &r[2], 4); vendor[12] = 0;
    cpuid(1, r);
    uint32_t family = ((r[0] >> 8) & 0xf) + (((r[0] >> 8) & 0xf) == 0xf ? ((r[0] >> 20) & 0xff) : 0);
    uint32_t model = ((r[0] >> 4) & 0xf) | (((r[0] >> 8) & 0xf) == 0xf ? ((r[0] >> 16) & 0xf) << 4 : 0);
    if (strcmp(vendor, "AuthenticAMD") != 0 || family < 0x10) {
        snprintf(fInfo, sizeof(fInfo), "CPU %s family %#x: not an AMD machine this reads", vendor, family);
        return false;
    }

    // ECAM from MSRC001_0058 (MMIO Configuration Base Address): bit 0 enable, bits 5:2 bus range, 47:20 base.
    uint64_t mcfg = rdmsr(0xC0010058);
    if (mcfg & 1) { gEcam = mcfg & 0x0000fffffff00000ull; gEcamBuses = 1u << ((mcfg >> 2) & 0xf); }

    // The FCH's ACPI MMIO page: the SMI block, the PM registers and the ACPI registers' copy.
    IODeviceMemory *mem = IODeviceMemory::withRange(FCH_MMIO_BASE, 0x1000);
    if (mem) { fFchMap = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache); mem->release(); }
    volatile uint8_t *fch = fFchMap ? (volatile uint8_t *)fFchMap->getVirtualAddress() : nullptr;
    uint16_t pm1 = 0, gpe0 = 0, tmr = 0, cnt = 0;
    bool mmio = false;
    if (fch) {
        pm1 = rd16(fch, FCH_PMIO + 0x60); gpe0 = rd16(fch, FCH_PMIO + 0x68); tmr = rd16(fch, FCH_PMIO + 0x64);
        cnt = rd16(fch, FCH_PMIO + 0x62);
        mmio = pm1 != 0xffff && pm1 != 0 && gpe0 != 0xffff && gpe0 != 0;
    }
    if (!mmio) {            // the PM index/data ports instead
        auto pmio16 = [](uint8_t reg) -> uint16_t {
            outb(0xcd6, reg); uint8_t lo = inb(0xcd7); outb(0xcd6, (uint8_t)(reg + 1)); uint8_t hi = inb(0xcd7);
            return (uint16_t)(lo | (hi << 8));
        };
        pm1 = pmio16(0x60); gpe0 = pmio16(0x68); tmr = pmio16(0x64); cnt = pmio16(0x62);
    }
    if (pm1 == 0 || pm1 == 0xffff || gpe0 == 0 || gpe0 == 0xffff) {
        snprintf(fInfo, sizeof(fInfo), "AMD family %#x model %#x, but no ACPI register blocks (PMx60 %#x, PMx68 %#x)",
                 family, model, pm1, gpe0);
        return false;
    }
    gPm1 = pm1; gGpe0 = gpe0; gTmr = tmr;
    gPm1Cnt = (cnt && cnt != 0xffff) ? cnt : 0;

    // Checks: the PM timer runs at 3.579545 MHz; the MMIO copy of PM1_EN/GPE0_EN agrees with the ports.
    uint32_t t0 = inl(gTmr); IODelay(1000); uint32_t t1 = inl(gTmr);
    uint32_t ticks = (t1 - t0) & 0xffffff;
    char mirror[96] = "no MMIO";
    if (mmio) {
        gFch = fch;
        for (uint32_t i = 0; i < 64; i++) gSciMap[i] = rd8(fch, FCH_SMI + 0x40 + i);
        snprintf(mirror, sizeof(mirror), "MMIO copy: PM1_EN %#06x/%#06x, GPE0_EN %#010x/%#010x",
                 rd16(fch, FCH_ACPI + 2), inw((uint16_t)(gPm1 + 2)), rd32(fch, FCH_ACPI + 0x18), inl((uint16_t)(gGpe0 + 4)));
    }
    snprintf(fInfo, sizeof(fInfo),
             "AMD family %#x model %#x; ACPI PM1 at port %#x, GPE0 at %#x, PM timer %#x (%u ticks in 1 ms, 3580 expected); "
             "%s; ECAM %#llx, %u buses (MSRC001_0058 %#llx); FCH MMIO %s",
             family, model, gPm1, gGpe0, gTmr, ticks, mirror, gEcam, gEcamBuses, mcfg, mmio ? "used" : "off");
    return true;
}

void WakeDiag::enumerate()
{
    if (gDevCount || !gEcam) return;
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    if (!match) return;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return;
    uint32_t n = 0, skipped = 0;
    while (OSObject *o = it->getNextObject()) {
        IOPCIDevice *p = OSDynamicCast(IOPCIDevice, o);
        if (!p || n >= kMaxDev) { skipped++; continue; }
        uint8_t bus = p->getBusNumber(), dev = p->getDeviceNumber(), fn = p->getFunctionNumber();
        if (bus >= gEcamBuses) { skipped++; continue; }
        IODeviceMemory *mem = IODeviceMemory::withRange(gEcam + ((uint64_t)bus << 20) + ((uint64_t)dev << 15) + ((uint64_t)fn << 12), 0x1000);
        if (!mem) { skipped++; continue; }
        IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        mem->release();
        if (!map) { skipped++; continue; }
        Dev &d = gDev[n];
        d.cfg = (volatile uint8_t *)map->getVirtualAddress();
        uint32_t id = rd32(d.cfg, 0);
        if (id != p->configRead32(0)) { map->release(); skipped++; continue; }    // ECAM must see the same function
        strlcpy(d.name, p->getName(), sizeof(d.name));
        d.bus = bus; d.dev = dev; d.fn = fn;
        d.vid = (uint16_t)id; d.did = (uint16_t)(id >> 16);
        uint8_t off = 0;
        d.pm = p->findPCICapability(kIOPCIPowerManagementCapability, &off) ? off : 0;
        off = 0;
        d.pcie = p->findPCICapability(kIOPCIPCIExpressCapability, &off) ? off : 0;
        d.type = d.pcie ? (uint8_t)((rd16(d.cfg, d.pcie + 2) >> 4) & 0xf) : 0xff;
        d.pmc = d.pm ? rd16(d.cfg, d.pm + 2) : 0;
        d.disarm = false;
        d.hdr = rd8(d.cfg, 0x0e) & 0x7f;
        d.aer = 0;
        if (d.pcie) {
            uint32_t xo = 0x100;                // the extended capabilities' list
            for (int guard = 0; guard < 64 && xo >= 0x100 && xo < 0x1000; guard++) {
                uint32_t h = rd32(d.cfg, xo);
                if (h == 0 || h == 0xffffffff) break;
                if ((h & 0xffff) == 0x0001) { d.aer = (uint16_t)xo; break; }
                xo = (h >> 20) & 0xffc;
            }
        }
        gSticky[n] = Sticky{};
        for (uint32_t k = 0; k < gDisarmNames; k++) if (d.pm && !strcmp(d.name, gDisarmName[k])) d.disarm = true;
        gDisarm[n] = Disarm{};
        fCfgMap[n] = map;
        n++;
    }
    it->release();
    __atomic_thread_fence(__ATOMIC_RELEASE);
    gDevCount = n;
    Line l;
    l.add("WakeDiag: %u PCI functions read through ECAM (%u skipped); root ports:", n, skipped);
    for (uint32_t i = 0; i < n; i++)
        if (gDev[i].type == 4) l.add(" %s(%x:%x.%x)", gDev[i].name, gDev[i].bus, gDev[i].dev, gDev[i].fn);
    emit(l.b);
    Line w;
    w.add("WakeDiag: PME from D3cold possible on:");
    for (uint32_t i = 0; i < n; i++) if (gDev[i].pmc & 0x8000) w.add(" %s", gDev[i].name);
    emit(w.b);
    {
        Line a;
        a.add("WakeDiag: AER (for the sticky power check) on:");
        for (uint32_t i = 0; i < n; i++) if (gDev[i].aer) a.add(" %s", gDev[i].name);
        emit(a.b);
    }
    if (gDisarmNames) {
        Line x;
        x.add("WakeDiag: DisarmPME: PME_En cleared at each sleep's quiesce point on:");
        uint32_t found = 0;
        for (uint32_t i = 0; i < n; i++)
            if (gDev[i].disarm) { x.add(" %s(%x:%x.%x)", gDev[i].name, gDev[i].bus, gDev[i].dev, gDev[i].fn); found++; }
        if (found < gDisarmNames) {
            x.add("; not found (or without PM capability):");
            for (uint32_t k = 0; k < gDisarmNames; k++) {
                bool hit = false;
                for (uint32_t i = 0; i < n; i++) if (gDev[i].disarm && !strcmp(gDev[i].name, gDisarmName[k])) hit = true;
                if (!hit) x.add(" %s", gDisarmName[k]);
            }
        }
        emit(x.b);
    }
    if (gFch) {
        Line m;
        m.add("WakeDiag: SCI map (event:GPE, Cezanne names):");
        for (int e = 0; e < 64; e++) if (kEventName[e][0] != 'r') m.add(" %d:%02x", e, gSciMap[e] & 0x1f);
        emit(m.b);
    }
}

void WakeDiag::emit(const char *line)
{
    IOLog("%s\n", line);
    if (!fLog) fLog = OSArray::withCapacity(32);
    if (fLog) {
        OSString *s = OSString::withCString(line);
        if (s) { fLog->setObject(s); s->release(); }
    }
}

static void decodePm1(Line &l, uint16_t sts, uint16_t en)
{
    static const struct { int bit; const char *name; } kSts[] = {
        {15, "WAK"}, {14, "PCIEXP_WAKE"}, {10, "RTC"}, {9, "SLPBTN"}, {8, "PWRBTN"}, {5, "GBL"}, {4, "BM"}, {0, "TMR"} };
    l.add(" (");
    bool any = false;
    for (auto &b : kSts) if (sts & (1u << b.bit)) { l.add("%s%s", any ? " " : "", b.name); any = true; }
    if (!any) l.add("-");
    l.add(" | en:");
    if (en & (1u << 14)) l.add(" PCIEXP_WAKE_DIS");
    if (en & (1u << 10)) l.add(" RTC");
    if (en & (1u << 8)) l.add(" PWRBTN");
    if (en & (1u << 5)) l.add(" GBL");
    l.add(")");
}

static void gpeList(Line &l, uint32_t v)
{
    bool any = false;
    for (int b = 0; b < 32; b++) if (v & (1u << b)) { l.add("%s%02x", any ? "," : "", b); any = true; }
    if (!any) l.add("-");
}

void WakeDiag::describeSnap(int which, const Snap &s, uint64_t base)
{
    uint64_t ns = 0;
    if (s.when >= base) absolutetime_to_nanoseconds(s.when - base, &ns);
    const char *what = s.seq ? kSnapName[which] : "baseline";
    Line l;
    l.add("WakeDiag: sleep %u %s (+%llu ms): PM1 sts %04x en %04x", s.seq, what, ns / 1000000, s.pm1Sts, s.pm1En);
    decodePm1(l, s.pm1Sts, s.pm1En);
    if (gPm1Cnt) l.add("; PM1_CNT %04x (SLP_TYP %u%s%s)", s.pm1Cnt, (s.pm1Cnt >> 10) & 7, (s.pm1Cnt & 0x2000) ? " SLP_EN" : "",
                       (s.pm1Cnt & 1) ? " SCI_EN" : "");
    l.add("; GPE0 sts %08x en %08x [sts ", s.gpeSts, s.gpeEn);
    gpeList(l, s.gpeSts);
    l.add("; en ");
    gpeList(l, s.gpeEn);
    l.add("]");
    if (gFch)
        l.add("; SMI ev %08x/%08x sci-trig %08x lvl %08x sts %08x en %08x, smists %08x %08x %08x %08x %08x",
              s.smi[0], s.smi[1], s.smi[2], s.smi[3], s.smi[4], s.smi[5],
              s.smiSts[0], s.smiSts[1], s.smiSts[2], s.smiSts[3], s.smiSts[4]);
    emit(l.b);

    Line p;
    p.add("WakeDiag: sleep %u %s: PME_Status:", s.seq, what);
    bool any = false;
    for (uint32_t i = 0; i < s.devs; i++) {
        const Dev &d = gDev[i];
        if (d.pm && s.pmcsr[i] != 0xffff && (s.pmcsr[i] & 0x8000)) {
            p.add(" %s(%x:%x.%x D%u%s)", d.name, d.bus, d.dev, d.fn, s.pmcsr[i] & 3, (s.pmcsr[i] & 0x100) ? " en" : "");
            any = true;
        }
    }
    if (!any) p.add(" none");
    p.add("; root PME:");
    any = false;
    for (uint32_t i = 0; i < s.devs; i++) {
        const Dev &d = gDev[i];
        if (d.type == 4 && s.rootSts[i] != 0xffffffff && (s.rootSts[i] & 0x30000)) {
            uint16_t rid = (uint16_t)s.rootSts[i];
            p.add(" %s(%s%s from %x:%x.%x)", d.name, (s.rootSts[i] & 0x10000) ? "status" : "",
                  (s.rootSts[i] & 0x20000) ? " pending" : "", rid >> 8, (rid >> 3) & 0x1f, rid & 7);
            any = true;
        }
    }
    if (!any) p.add(" none");
    uint32_t unread = 0;
    for (uint32_t i = 0; i < s.devs; i++) if (gDev[i].pm && s.pmcsr[i] == 0xffff) unread++;
    if (unread) {
        p.add("; %u function(s) read as ffff:", unread);
        for (uint32_t i = 0; i < s.devs; i++)
            if (gDev[i].pm && s.pmcsr[i] == 0xffff) p.add(" %s(%x:%x.%x)", gDev[i].name, gDev[i].bus, gDev[i].dev, gDev[i].fn);
    }
    emit(p.b);
}

void WakeDiag::report()
{
    fReports++;
    if (fLog) { fLog->release(); fLog = nullptr; }
    if (!gDevCount) enumerate();
    static Snap snap[kSnapCount];         // too big for a thread call's stack
    memcpy(snap, gSnap, sizeof(snap));
    uint64_t base = snap[kQuiesce].valid ? snap[kQuiesce].when : snap[kPreSleep].when;
    Line h;
    h.add("WakeDiag: sleep %u: calls pre-sleep %u, quiesce %u, active %u, post-resume %u", fSleeps,
          gCalls[kPreSleep], gCalls[kQuiesce], gCalls[kActive], gCalls[kPostResume]);
    emit(h.b);
    for (int w = 0; w < kSnapCount; w++) if (snap[w].valid && snap[w].seq == fSleeps) describeSnap(w, snap[w], base);

    // At the quiesce point: what was already pending when the sleep was entered (any of it wakes the PC at once).
    const Snap &q0 = snap[kQuiesce];
    if (q0.valid && q0.seq == fSleeps) {
        Line q;
        q.add("WakeDiag: sleep %u: pending as it slept: GPE0 sts&en ", fSleeps);
        gpeList(q, q0.gpeSts & q0.gpeEn);
        q.add("; PM1");
        bool any = false;
        if ((q0.pm1Sts & (1u << 8)) && (q0.pm1En & (1u << 8))) { q.add(" PWRBTN"); any = true; }
        if ((q0.pm1Sts & (1u << 10)) && (q0.pm1En & (1u << 10))) { q.add(" RTC"); any = true; }
        if ((q0.pm1Sts & (1u << 14)) && !(q0.pm1En & (1u << 14))) { q.add(" PCIEXP_WAKE"); any = true; }
        if (!any) q.add(" -");
        emit(q.b);
    }

    // At the active point: which armed GPEs fired, and which FCH events lead to them.
    const Snap &a = snap[kActive];
    if (a.valid && a.seq == fSleeps) {
        Line g;
        g.add("WakeDiag: sleep %u: at the wake GPE0 sts&en ", fSleeps);
        gpeList(g, a.gpeSts & a.gpeEn);
        g.add(", sts not enabled ");
        gpeList(g, a.gpeSts & ~a.gpeEn);
        if (gFch) {
            for (int b = 0; b < 32; b++) {
                if (!(a.gpeSts & (1u << b))) continue;
                g.add("; GPE %02x <-", b);
                bool any = false;
                for (int e = 0; e < 64; e++)
                    if ((gSciMap[e] & 0x1f) == b && kEventName[e][0] != 'r') { g.add(" %d %s", e, kEventName[e]); any = true; }
                if (!any) g.add(" no mapped event");
            }
        }
        emit(g.b);
        const Snap &q = snap[kQuiesce];
        if (q.valid && q.seq == fSleeps) {
            Line e;
            e.add("WakeDiag: sleep %u: PME_En at quiesce:", fSleeps);
            for (uint32_t i = 0; i < q.devs; i++)
                if (gDev[i].pm && q.pmcsr[i] != 0xffff && (q.pmcsr[i] & 0x100))
                    e.add(" %s(D%u)", gDev[i].name, q.pmcsr[i] & 3);
            emit(e.b);
        }
    }
    if (gDisarmNames) {
        Line x;
        x.add("WakeDiag: sleep %u: disarmed at quiesce (PMCSR before->after):", fSleeps);
        bool any = false;
        for (uint32_t i = 0; i < gDevCount; i++)
            if (gDev[i].disarm && gDisarm[i].seq == fSleeps) {
                x.add(" %s %04x->%04x", gDev[i].name, gDisarm[i].before, gDisarm[i].after);
                any = true;
            }
        if (!any) x.add(" none");
        emit(x.b);
    }
    // Which functions came back reset (Command 0, or a bridge's bus numbers 0) at the first point after the resume:
    // what lost its power or saw PERST# during the sleep, before IOPCIFamily puts their configuration back.
    const Snap &qq = snap[kQuiesce], &aa = snap[kActive];
    if (qq.valid && aa.valid && qq.seq == fSleeps && aa.seq == fSleeps) {
        Line r, k;
        r.add("WakeDiag: sleep %u: reset at the wake (Command or bus numbers 0, not before):", fSleeps);
        k.add("WakeDiag: sleep %u: kept their configuration:", fSleeps);
        uint32_t nr = 0, nk = 0, nu = 0;
        for (uint32_t i = 0; i < aa.devs && i < qq.devs; i++) {
            const Dev &d = gDev[i];
            if (aa.cmd[i] == 0xffff) { nu++; continue; }
            bool lostCmd = qq.cmd[i] != 0 && qq.cmd[i] != 0xffff && aa.cmd[i] == 0;
            bool lostBus = d.hdr == 1 && (qq.busNums[i] & 0xffff00) && !(aa.busNums[i] & 0xffff00);
            if (lostCmd || lostBus) { r.add(" %s(%x:%x.%x)", d.name, d.bus, d.dev, d.fn); nr++; }
            else if (qq.cmd[i] != 0) { k.add(" %s", d.name); nk++; }
        }
        if (!nr) r.add(" none");
        if (!nk) k.add(" none");
        r.add("; %u unreadable then", nu);
        emit(r.b);
        emit(k.b);
    }
    {
        Line kept, lost, gone;
        kept.add("WakeDiag: sleep %u: sticky AER bit kept (had power throughout):", fSleeps);
        lost.add("WakeDiag: sleep %u: sticky AER bit lost (lost power):", fSleeps);
        gone.add("WakeDiag: sleep %u: sticky AER bit unreadable at the wake:", fSleeps);
        uint32_t nk = 0, nl = 0, ng = 0;
        for (uint32_t i = 0; i < gDevCount; i++) {
            const Dev &dv = gDev[i];
            const Sticky &t = gSticky[i];
            if (!t.bit || t.seq != fSleeps) continue;
            if (t.atWake == 0xffffffff) { gone.add(" %s", dv.name); ng++; }
            else if (t.atWake & t.bit) { kept.add(" %s", dv.name); nk++; }
            else { lost.add(" %s(%08x->%08x)", dv.name, t.orig | t.bit, t.atWake); nl++; }
        }
        if (!nk) kept.add(" none");
        if (!nl) lost.add(" none");
        emit(kept.b);
        emit(lost.b);
        if (ng) emit(gone.b);
    }
    OSDictionary *d = OSDictionary::withCapacity(4);
    if (d) {
        OSNumber *num = OSNumber::withNumber(fSleeps, 32);
        if (num) { d->setObject("Sleeps", num); num->release(); }
        if (fLog) d->setObject("LastReport", fLog);
        setProperty("WakeDiag", d);
        d->release();
    }
}

void WakeDiag::enumWork(thread_call_param_t self, thread_call_param_t)
{
    WakeDiag *me = (WakeDiag *)self;
    if (me->fLog) { me->fLog->release(); me->fLog = nullptr; }
    me->enumerate();
    // A baseline while running, for comparison with the sleeps.
    capture(kPreSleep, 0);
    me->describeSnap(kPreSleep, gSnap[kPreSleep], gSnap[kPreSleep].when);
    gSnap[kPreSleep].valid = 0;
    OSDictionary *d = OSDictionary::withCapacity(2);
    if (d) { if (me->fLog) d->setObject("Baseline", me->fLog); me->setProperty("WakeDiag", d); d->release(); }
}

void WakeDiag::reportWork(thread_call_param_t self, thread_call_param_t)
{
    ((WakeDiag *)self)->report();
}

IOReturn WakeDiag::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    for (int i = 0; i < kSnapCount; i++) {
        if (fn != fSym[i] || !fSym[i]) continue;
        OSIncrementAtomic((volatile SInt32 *)&gCalls[i]);
        if (i == kPreSleep) fSleeps++;
        capture(i, fSleeps);
        if (i == kQuiesce) {
            // Interrupts are off: register reads and writes only.
            uint32_t n = gDevCount;
            for (uint32_t k = 0; k < n; k++) {
                const Dev &d = gDev[k];
                if (!d.disarm) continue;
                uint16_t v = rd16(d.cfg, d.pm + 4);
                gDisarm[k].before = v;
                if (v != 0xffff) wr16(d.cfg, d.pm + 4, (uint16_t)((v & ~0x0100) | 0x8000));
                gDisarm[k].after = rd16(d.cfg, d.pm + 4);
                gDisarm[k].seq = fSleeps;
            }
            for (uint32_t k = 0; k < n; k++) {
                const Dev &d = gDev[k];
                Sticky &t = gSticky[k];
                t.bit = 0;
                if (!d.aer) continue;
                uint32_t v = rd32(d.cfg, d.aer + 0x14);
                if (v == 0xffffffff) continue;
                for (uint32_t b : kStickyBits) if (!(v & b)) { t.bit = b; break; }
                if (!t.bit) continue;
                wr32(d.cfg, d.aer + 0x14, v | t.bit);
                if (!(rd32(d.cfg, d.aer + 0x14) & t.bit)) { t.bit = 0; continue; }    // not writable
                t.orig = v;
                t.seq = fSleeps;
            }
        }
        if (i == kActive) {
            uint32_t n = gDevCount;
            for (uint32_t k = 0; k < n; k++) {
                const Dev &d = gDev[k];
                Sticky &t = gSticky[k];
                if (!t.bit || t.seq != fSleeps) continue;
                t.atWake = rd32(d.cfg, d.aer + 0x14);
                if (t.atWake != 0xffffffff) wr32(d.cfg, d.aer + 0x14, t.orig);
            }
        }
        if (i == kPostResume && fReportCall) {
            uint64_t deadline;
            clock_interval_to_deadline(2, kSecondScale, &deadline);
            thread_call_enter_delayed(fReportCall, deadline);
        }
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}

extern "C" kern_return_t _start(kmod_info_t *ki, void *d);
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d);
extern "C" { KMOD_EXPLICIT_DECL(com.arcxe.tools.WakeDiag, WAKEDIAG_VERSION, _start, _stop) }
extern "C" kern_return_t _start(kmod_info_t *ki, void *d) { return KERN_SUCCESS; }
extern "C" kern_return_t _stop(kmod_info_t *ki, void *d)  { return KERN_SUCCESS; }
