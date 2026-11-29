/* SPDX-License-Identifier: MIT */
/*
 * The seam between the C core (core/, built as C: Linux's headers do not compile as C++) and the IOKit side
 * (ArcXe.cpp, os-xnu.cpp), and the one structure ArcXe hands to ArcXeFB. Plain C types only.
 */
#ifndef ARCXE_BRIDGE_H
#define ARCXE_BRIDGE_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xe_os;

#define ARCXE_MAX_PIPES 4

struct ArcXePipeInfo {
    uint32_t enabled, planeEnabled, linear, xrgb8888;
    uint32_t hactive, vactive, htotal, vtotal;
    uint32_t planeWidth, planeHeight, strideBytes, planeSurf;
    uint64_t pte, lmemOffset, phys;
};

struct ArcXeInfo {
    uint32_t level, reached, failed;
    int32_t  error;
    const char *name, *reachedName, *failedName;
    uint16_t deviceID;
    uint8_t  revision, subplatform;
    uint64_t vramActual, vramUsable, vramCpuVisible, vramBarStart, vramBarSize, stolenBase, stolenSize;
    uint64_t ggttSize;
    uint32_t ggttWrites;
    uint32_t gucMajor, gucMinor, gucPatch, gucStatus, gucLoadMs, gucRunning, hwconfigSize, rp0MHz;
    uint32_t wopcmGucBase, wopcmGucSize, wopcmLockedByFirmware;
    struct ArcXePipeInfo pipe[ARCXE_MAX_PIPES];
    /* level 3 */
    uint64_t engineMask;                /* BIT(enum xe_hw_engine_id) of the engines the fuses leave */
    uint32_t engineCount;
    char     engines[160];              /* their names, space separated */
    uint32_t dssGeometry, dssCompute;
    uint32_t gucFullLoad, gucWaFlags, gucFeatureFlags, gucSubmission;
    uint32_t ctEnabled, ctSent, ctReceived, ctRefused, ctLastError, ctLastHint;
    uint32_t engineReady;               /* the render engine is set up */
    uint32_t batchRan, batchPassed, batchPageTables, batchValue, batchResult, batchMicroseconds;
    uint32_t gucResets, gucCatErrors;
    /* level 4 */
    uint32_t memManagerReady;
    uint64_t memFree, memFreeVisible, memReserved;      /* bytes of video memory */
    uint32_t memAllocations, memBuffers, memPageTables, memPageTablesTotal;
    uint32_t memObjectsOk, memBindOk, memBatchOk, memScratch, memScratchOk, memRebindOk, memHiddenBeyondBar;
    uint32_t memChecks, memMismatches, memJobs, memBarChecks, memInvalidations;
    uint32_t memMicroseconds[3];                        /* the batch, the scratch batch, the rebind batch */
    uint32_t heapFailures;
    /* level 5 */
    uint32_t copyEngineReady;           /* the copy engine is set up */
    uint32_t gucIdsInUse;               /* contexts that hold a GuC ID now */
    uint32_t copyBatchPassed, copyBatchValue[2], copyBatchResult[2], copyBatchMicroseconds;
    uint32_t migReady, migFailed, migGucId, migJobs, migClears, migCopies, migPtes, migCcsBlits;
    uint64_t migBytesCleared, migBytesCopied, migTestBytes;
    uint32_t migProbeOk, migClearOk, migCopyOk, migFreshOk;
    uint32_t migSamples, migChecks, migMismatches, migRenderJobs;
    uint32_t migDirtyBeyondBar, migMidBeyondBar, migFreshSamePlace;
    uint32_t migClearMicroseconds, migCopyMicroseconds[2], migFreshMicroseconds;
    uint32_t migPasses[4];              /* copy engine jobs: clear, copy in, copy out, the new buffer */
    /* level 6 */
    uint32_t defaultLrcRenderBytes, defaultLrcCopyBytes;    /* 0: not recorded */
    uint32_t referenceClockHz, euMaskPerDss;
    uint64_t l3BankMask;
    uint32_t serving, wedged, clients, clientContexts, clientJobs, clientBans;
    uint64_t clientSysmemBytes, clientSysmemLimit;
    uint32_t ctOpenOk, ctExecOk, ctIsolationOk, ctCloseOk;
    uint32_t ctChecks, ctMismatches, ctJobs, ctCalls, ctQueries;
    uint32_t ctRegsChecked, ctRegsLeaked, ctMemIsolated, ctHandlesIsolated, ctTargetBeyondBar;
    uint32_t ctMicroseconds[4];         /* A's two jobs, B's job, A's job after B's */
    /* level 7 */
    uint32_t irqInstalled, irqEnabled, irqGuc, irqEngines, irqStorm, irqLostDevice;
    uint32_t irqFoundTile, irqFoundMaster, irqFoundRenderEnable, irqFoundGucEnable;
    uint32_t irqHandled, irqEmpty, irqWhileOff, irqFromGuc, irqUserRender, irqUserCopy, irqOtherEngine, irqUnknown;
    uint32_t irqNotGt, irqLastNotGt, irqInvalidIdentity;
    uint32_t irqSleeps, irqWoken, irqByClock, irqPolled, irqMissed, irqWakes;
    uint32_t itInstallOk, itGucOk, itEngineOk, itClientOk;
    uint32_t itQuietMicroseconds, itQuietInterrupts;
    uint32_t itGucRequests, itGucInterrupts, itGucWoken, itGucMicroseconds;
    uint32_t itJobs[2], itUserInterrupts[2], itJobWoken[2], itJobMicroseconds[2][4];    /* render, copy */
    uint32_t itClientJobs, itClientSleeps, itClientWoken, itClientAgain, itClientCalls, itClientMicroseconds[3];
    uint32_t itChecks, itMismatches;
    /* level 8 */
    const char *stepping;
    uint32_t waOutOfBand, waGt, waEngine, waContext;        /* which table entries apply to the card, a bit each */
    uint32_t stGtOk, stEngineOk, stWhitelistOk, stContextOk, stMocsOk, stPcOk, stTimerOk;
    uint32_t stGtEntries, stGtChecked, stGtWrong, stGtWorkarounds, stGtTunings, stMediaWells, stTileRegister;
    uint32_t stEngineEntries[2], stEngineChecked[2], stEngineWrong[2];                 /* render, copy */
    uint32_t stWlEntries[2], stWlSlotsOk[2], stWlSlotsWrong[2], stWlReadAllowed, stWlReadDropped, stWlOtherRead;
    uint32_t stLrcEntries[2], stLrcInImage, stLrcImageOk, stLrcDirtied, stLrcContextChecked, stLrcContextOk, stLrcUserRead;
    uint32_t stLrcUserOk, stSvgBefore, stSvgAfter;
    uint32_t stWlRefusedBefore, stWlProven, stWlTimestampBefore, stWlTimestampAfter;
    /* the test's own whitelist entry: the register, what it holds, what a batch stored before, with and after it */
    uint32_t stWlTestRan, stWlTestShown, stWlTestRegister, stWlTestSlot, stWlTestValue, stWlTestBefore, stWlTestWith;
    uint32_t stWlTestAfter;
    /* the GT's list as the card had kept it: registers without their bits, and the first (~0: none) */
    uint32_t stGtUnsetFound, stGtUnsetFoundFirst, stGtUnsetSlept, stGtUnsetSleptFirst, stGtUnsetReset, stGtUnsetResetFirst;
    uint32_t stLrcUserRefused, stLrcUserInImage, stLrcUserImageOk;
    uint32_t stMocsRegisters, stMocsRegistersOk, stMocsFirstBefore;
    uint32_t pcStarted, pcGucRc, pcState, pcStartMicroseconds, pcRp0, pcRpe, pcRpn, pcMin, pcMax;
    uint32_t pcFreqIdle, pcFreqLoadMin, pcFreqLoadMax, pcRequestedIdle, pcRequestedLoad, pcReadings;
    uint32_t timerInstalled, timerArms, timerFired, timerBans, timerFoundReset, timerRetries;
    uint32_t stTimerLimitMs, stTimerBanMicroseconds, stTimerResets, stTimerJobAfter;
    uint32_t stResetEngineWrong, stResetSlotsWrong, stResetMocsWrong;
    uint32_t gucEngineResets;
};

/* Experiment switches from /Library/ArcXe/config, handed to the core (struct xe_options there). */
struct ArcXeOptions {
    uint32_t skipPcode, settleMs, stopAfter, fwTimeoutMs;
    uint32_t noSlpc, skipCtProbe, ggttBatch, batchTimeoutMs, gucLogLevel, keepContext;     /* level 3 */
    uint32_t onlyRcs, skipRegSr, simpleRing, noEngineCheck;
    uint32_t memNoScratch, memBigMb, memNoInval, memKeep, memRoBatch;                       /* level 4 */
    uint32_t migSizeKb, migNoCcs, migNoIdentity, migNoClear, migNoLrcRegs;                  /* level 5 */
    uint32_t clientEmptyLrc, clientNoFw, clientJobTimeoutMs, clientSysmemMb;                /* level 6 */
    uint32_t irqOff, irqNoGuc, irqNoEngine;                                                 /* level 7 */
    uint32_t waNoGt, waNoWhitelist, waNoLrc, noMocs, pcNoStart, pcGucRc, noJobTimer, gucRegsetLinux;   /* level 8 */
    uint32_t stateGoOn, pcWaitMs;
};

size_t arcxe_core_size(void);
void   arcxe_core_set_options(void *core, const struct ArcXeOptions *opt);
void   arcxe_core_init(void *core, struct xe_os *os, unsigned int level);
int    arcxe_core_probe(void *core);
void   arcxe_core_remove(void *core);
void   arcxe_core_info(const void *core, struct ArcXeInfo *info);
const void *arcxe_core_hwconfig(const void *core, uint32_t *size);
int    arcxe_core_identify(uint16_t devid, const char **name);
unsigned int arcxe_core_max_level(void);

/*
 * Clients (level 6). The core is not reentrant: the caller holds one lock around every one of these and around
 * arcxe_core_probe / arcxe_core_remove. A call returns 0 or a negative Darwin errno; -ARCXE_EAGAIN means "let go
 * of the lock, pause, and make the same call again".
 */
#define ARCXE_EAGAIN    35
/*
 * Interrupts (level 7). The core's handler is called by the OS layer with the same lock held (os/xe_os.h). When
 * arcxe_core_irq_armed says so, a thread whose call answered -ARCXE_EAGAIN sleeps until an interrupt has been
 * handled (xe_os_irq_wake) instead of pausing, with the lock let go, and then tells the core how the sleep ended.
 * It sleeps no longer than the core says: the call may have a time of its own after which it wants to be made again.
 */
int      arcxe_core_irq_armed(const void *core);
uint32_t arcxe_core_client_sleep_us(const void *core, uint32_t max_us);    /* 0: make the call again now */
void     arcxe_core_client_waited(void *core, int woken);
int      arcxe_core_serving(const void *core);
uint32_t arcxe_core_client_count(const void *core);
int      arcxe_core_client_open(void *core, void *task, int admin, void **client);
void     arcxe_core_client_close(void *core, void *client);
int      arcxe_core_client_call(void *core, void *client, uint32_t nr, void *arg, uint32_t size);
uint32_t arcxe_core_client_call_size(uint32_t nr);

/*
 * ArcXeFB asks ArcXe (callPlatformFunction on the ArcXe service, first argument a pointer to this) what the
 * firmware left on screen, to check the boot console against the display engine's own registers.
 */
#define ARCXE_FN_BOOT_DISPLAY       "ArcXeBootDisplay"
#define ARCXE_BOOT_DISPLAY_VERSION  1

enum { kArcXeBootDisplayNotReady = 0, kArcXeBootDisplayNone = 1, kArcXeBootDisplayValid = 2 };

struct ArcXeBootDisplay {
    uint32_t version;       /* in: ARCXE_BOOT_DISPLAY_VERSION */
    uint32_t state;         /* out: kArcXeBootDisplay* */
    uint32_t pipe;
    uint32_t reserved;
    struct ArcXePipeInfo info;
};

int arcxe_core_boot_display(const void *core, struct ArcXeBootDisplay *out);

/*
 * Mode setting (core/xe_display.h): what the IOKit side asks for and what it is told. The calls are made in the
 * core, like every other; a mode set sleeps for tens of milliseconds in there.
 */
#define ARCXE_DISPLAY_MAX_MODES 32
#define ARCXE_DISPLAY_PORTS     5

struct ArcXeDisplayRequest {
    int32_t  port;                  /* 0..4 = A, B, C, D, TC1; -1: the first DisplayPort monitor found */
    uint32_t width, height;         /* 0: the monitor's preferred mode */
    uint32_t refreshHz;             /* 0: up to 60 Hz of that size */
    uint32_t fbWidth, fbHeight;     /* 0: the mode's size; else scaled by the pipe */
    uint32_t bpc;                   /* 0 or 8, or 10 */
    uint32_t maxRate, maxLanes;     /* 0: no limit */
    uint32_t planeOff;              /* the framebuffer is painted before arcxe_core_display_plane_on shows it */
    uint32_t modeIndex;             /* 0: by size and refresh; else the monitor's mode of this number, from 1 */
    /* the framebuffer in a place the caller names (core/xe_display.h, fb_fixed): where a firmware's was */
    uint32_t fbFixed;
    uint64_t fbVramOffset, fbCapacity;
};

/* flags: bit 0 the preferred mode, bits 1 and 2 positive horizontal and vertical sync, bit 3 it can be lit (a
 * link to the monitor carries it at 8 bits a colour and the core clock has a frequency for it) */
#define ARCXE_MODE_PREFERRED    1u
#define ARCXE_MODE_PHSYNC       2u
#define ARCXE_MODE_PVSYNC       4u
#define ARCXE_MODE_POSSIBLE     8u
struct ArcXeDisplayMode {
    uint32_t width, height, refreshMilliHz, clock, flags;       /* clock: kHz */
    uint32_t htotal, hsyncStart, hsyncEnd, vtotal, vsyncStart, vsyncEnd;
};

struct ArcXeDisplayState {
    uint32_t ready, vbtValid, tookOver, cdclk;
    uint32_t connected, sinks;      /* a bit per port: something plugged in; a DisplayPort monitor with an EDID */
    uint32_t reversed;              /* a bit per port whose lanes the configuration table says are reversed */
    uint32_t active, port, bpc, scaled;
    struct ArcXeDisplayMode mode;
    uint32_t htotal, vtotal;
    uint32_t linkRate, lanes, pattern, vswing, preemph, crTries, eqTries;
    uint32_t fbWidth, fbHeight, fbRowBytes, fbGgtt;
    uint64_t fbVramOffset, fbBytes;
    uint32_t fbFixed;               /* the framebuffer is in a place the request named */
    uint32_t modeIndex;             /* which of modes[] is lit, from 1; 0: none of them (or nothing lit) */
    uint32_t widthMm, heightMm;     /* the monitor's picture, as its EDID says (0: it does not) */
    uint32_t modesets, failures, trainFailures, auxTransfers, auxRetries, auxFailures, frameCount;
    int32_t  lastError;
    /* the monitor on `port` when active, else on the first port with one */
    uint32_t monitorPort, sinkMaxRate, sinkMaxLanes, dpcdRev, nmodes;
    char monitor[16];
    struct ArcXeDisplayMode modes[ARCXE_DISPLAY_MAX_MODES];
};

int  arcxe_core_display_up(void *core);                 /* the engine, then a look at every port: monitors found */
int  arcxe_core_display_modeset(void *core, const struct ArcXeDisplayRequest *req);
int  arcxe_core_display_plane_on(void *core);
int  arcxe_core_display_check(void *core, uint32_t waitMs);
void arcxe_core_display_off(void *core);
void arcxe_core_display_state(const void *core, struct ArcXeDisplayState *out);
const char *arcxe_core_display_port_name(uint32_t port);
/* The EDID of the monitor on a port as it was read at the last detection: how many bytes were copied (0: none). */
uint32_t arcxe_core_display_edid(const void *core, uint32_t port, uint8_t *out, uint32_t cap);
/* What a framebuffer of this size takes in video memory, and its row length (core/xe_display.c). */
uint64_t arcxe_core_display_fb_bytes(uint32_t width, uint32_t height, uint32_t *rowBytes);

/*
 * A firmware's framebuffer as a place for this driver's own (ArcXe 0.18.0): where in video memory the plane the
 * firmware lit scans out from, and how many bytes from there were kept out of the allocator with it. 0, or a
 * negative error when no firmware lit a plain 32-bit plane the CPU reaches.
 */
int arcxe_core_display_boot_place(const void *core, uint64_t *vramOffset, uint64_t *capacity);

/*
 * Mode setting joined to the framebuffer macOS sees (ArcXe 0.18.0, ArcXeFB 0.5.0).
 *
 * ArcXeFB adopts the picture a firmware lit and offers its one mode. When ArcXe has lit the monitor itself with its
 * framebuffer in that same memory (a take-over in place), it tells ArcXeFB so:
 * callPlatformFunction(ARCXEFB_FN_DISPLAY, false, &ArcXeFBDisplay, 0, 0, 0) on the framebuffer. From then on the
 * framebuffer offers the monitor's modes and its EDID, tells IOGraphics that the connection changed, and sets a
 * mode by asking ArcXe: callPlatformFunction(ARCXE_FN_DISPLAY_SET_MODE, false, &ArcXeDisplaySetMode, 0, 0, 0) on
 * the ArcXe service, which answers with the screen as it then is (also when it failed and lit the old mode again).
 * Every mode's framebuffer begins at the same physical address; only its size and row length change, and all of
 * them fit in `capacity` bytes there, which both sides keep mapped.
 */
#define ARCXEFB_FN_DISPLAY              "ArcXeFBDisplay"
#define ARCXE_FN_DISPLAY_SET_MODE       "ArcXeDisplaySetMode"
#define ARCXE_DISPLAY_LINK_VERSION      1u
#define ARCXE_EDID_MAX                  512u

/* A framebuffer's row length for a width: a multiple of 64 bytes, the plane's unit. Both kexts and the core
 * (xe_display_fb_bytes) must say the same; the host tests hold them to it. */
static inline uint32_t arcxe_display_row_bytes(uint32_t width) { return (width * 4u + 63u) & ~63u; }

struct ArcXeScreen {
    uint64_t physical;              /* the first pixel, a CPU physical address in the card's BAR 2 */
    uint64_t capacity;              /* bytes there that any mode's framebuffer may use */
    uint32_t width, height, rowBytes;
    uint32_t modeIndex;             /* which of the monitor's modes is lit, from 1 */
    uint32_t refreshMilliHz;
    uint32_t scaled;                /* the mode lit is not the framebuffer's size: the pipe's scaler fits it */
};

struct ArcXeFBDisplay {
    uint32_t version;               /* in: ARCXE_DISPLAY_LINK_VERSION */
    uint32_t port;
    struct ArcXeScreen screen;
    uint32_t widthMm, heightMm;
    char monitor[16];
    uint32_t nmodes;
    struct ArcXeDisplayMode modes[ARCXE_DISPLAY_MAX_MODES];     /* the monitor's list, in its order */
    uint32_t edidBytes;             /* whole 128-byte blocks, 0: none */
    uint8_t edid[ARCXE_EDID_MAX];
};

struct ArcXeDisplaySetMode {
    uint32_t version;               /* in: ARCXE_DISPLAY_LINK_VERSION */
    uint32_t modeIndex;             /* in: the mode wanted, from 1 */
    struct ArcXeScreen screen;      /* out */
};

/*
 * What ArcXeFB says of the picture it adopted, as properties of its framebuffer (ArcXeIntelFramebuffer), set before
 * the framebuffer is registered. ArcXe reads them for the boot session's display pipe: when the console is another
 * display adapter's (a virtual machine: ARCXEFB_PROP_FOREIGN true) the display engine shows no plane to take the
 * framebuffer's place from, and the pipe's destination is this physical range instead, which ArcXe checks against
 * that adapter's BARs itself before it maps it.
 */
#define ARCXEFB_CLASS_NAME          "ArcXeIntelFramebuffer"
#define ARCXEFB_PROP_FOREIGN        "ArcXeFBForeignConsole"     /* boolean */
#define ARCXEFB_PROP_PHYSICAL       "ArcXeFBConsolePhysical"    /* number, 64 bits: the first pixel */
#define ARCXEFB_PROP_WIDTH          "ArcXeFBConsoleWidth"       /* numbers, 32 bits */
#define ARCXEFB_PROP_HEIGHT         "ArcXeFBConsoleHeight"
#define ARCXEFB_PROP_ROWBYTES       "ArcXeFBConsoleRowBytes"

/*
 * The pointer (arcxe_cursor.h). ArcXeFB composites it onto the screen's memory; the display pipe, which copies
 * every frame over that memory, asks for the two things it needs to do so without painting the pointer over:
 * callPlatformFunction(ARCXEFB_FN_CURSOR_SHARE, false, &share, 0, 0, 0) on the framebuffer. With attach 1 the
 * caller says that from now on it writes the screen's frames, each under `lock` and each row through
 * arcxe_cursor_row() with `cursor`; with attach 0 that it has stopped (the two pointers are then no longer its to
 * use). They live as long as the framebuffer object does: the caller keeps it retained while attached.
 * kIOReturnUnsupported: this framebuffer draws no pointer (boot-arg arcxefbcursor=0, or an older ArcXeFB).
 */
#define ARCXEFB_FN_CURSOR_SHARE         "ArcXeFBCursorShare"
#define ARCXEFB_CURSOR_SHARE_VERSION    1u
struct arcxe_cursor;
struct arcxefb_cursor_share {
    uint32_t version;               /* in: ARCXEFB_CURSOR_SHARE_VERSION */
    uint32_t attach;                /* in */
    void *lock;                     /* out: an IOLock */
    struct arcxe_cursor *cursor;    /* out */
};

#ifdef __cplusplus
}
#endif

#endif
