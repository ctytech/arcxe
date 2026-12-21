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
    /* the video engines (0.27.0; core/xe_media.c): what the media stages did, and whether processes are offered them */
    uint32_t mdWanted, mdOffered, mdIrq, mdEnginesOk, mdBatchOk, mdLrcOk, mdClientOk;
    uint32_t mdFailedStage;                 /* the media stage that failed (0: none) */
    int32_t  mdError;
    const char *mdFailedName;
    uint32_t mdEngines, mdDecoders, mdEnhancers, mdEngineRegisters, mdEngineRegistersWrong, mdWhitelistEntries;
    uint32_t mdBatchInterrupts, mdBatchMicroseconds[12];
    uint32_t mdLrcClasses, mdLrcJobs;
    uint32_t mdClientListed, mdClientContexts, mdClientJobs, mdClientValues, mdClientWrong, mdClientSpread;
    uint32_t mdUserInterrupts[12];          /* user interrupts of each video engine that is set up, in order */
    uint32_t mdClientContextsNow[12];       /* clients' contexts on each now */
    char mdNames[96];                       /* their names, in that order */
    /* the HuC firmware (0.28.0; core/xe_huc.c, core/xe_heci.c): what the card's GSC was asked and said */
    uint32_t hucWanted, hucPlace, hucRunning, hucFoundRunning, hucPxpWasReady, hucLoads;
    uint32_t hucMajor, hucMinor, hucPatch, hucBuild, hucBytes;
    uint64_t hucPlaceOffset;
    uint32_t hucLoadMicroseconds, hucRestartMicroseconds, hucPxpStatus, hucStatus1, hucStatus5, hucLoadInfo;
    int32_t  hucError;
    const char *hucFailedAt, *heciFailedAt;
    uint32_t heciResets, heciSent, heciReceived, heciStray, heciTimeouts, heciClients, heciHostCsr, heciFirmwareCsr;
    uint32_t heciBusMajor, heciBusMinor;
    /* compute engine (CCS0 mode 1) */
    uint32_t computeOffered;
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
    uint32_t noLowLatency, allLowLatency;   /* config low-latency=0 and =2 (0.26.0) */
    uint32_t media, mediaNoIrq, mediaNoLrc; /* config media=1 and its two controls (0.27.0) */
    uint32_t mediaNoHuc;                    /* config media-no-huc=1: the HuC firmware is not asked for (0.28.0) */
    /* mode setting: video memory kept out of use for the further heads' framebuffers from the start (0: none) */
    uint64_t displayPlaceOffset, displayPlaceBytes;
    /* ports whose hot-plug pin is taken as up from the start, a bit per port (config display-force-port=) */
    uint32_t displayForcePorts;
    /* how many heads may be lit (config display-heads=): with 4 the first head leaves half of the data buffer it
     * shares with the fourth free from its first mode set on */
    uint32_t displayHeads;
    /* how much of displayPlaceBytes is one further head's (arcxe_display_place_each); 0: ARCXE_SECOND_PLACE_BYTES */
    uint64_t displayPlaceEach;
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
/* The clients as they are now (0.21.0), for the registry's ArcXeClientsNow: how many are open of how many there
 * may be, how many opens were refused because that many were, their contexts, and the system memory their buffers
 * hold of what all of them may hold together. Called inside the core, like everything here. */
struct ArcXeClientsNow {
    uint32_t open, limit, refusedFull, contexts;
    uint64_t sysmemBytes, sysmemLimit, sysmemPeak;
    uint32_t sysmemRefused;             /* buffers refused because the clients held as much as they may */
    /* the video memory the CPU reaches (BAR 2): all of it, what is free, what is kept from buffers that may lie in
     * system memory, how many such buffers were sent there, and the page tables that exist (4 KiB each, from it) */
    uint64_t visibleBytes, visibleFree, visibleReserve;
    uint32_t visibleSpared, pageTables;
};
void arcxe_core_clients_now(const void *core, struct ArcXeClientsNow *now);
int      arcxe_core_client_open(void *core, void *task, int admin, void **client);
void     arcxe_core_client_close(void *core, void *client);
int      arcxe_core_client_call(void *core, void *client, uint32_t nr, void *arg, uint32_t size);
uint32_t arcxe_core_client_call_size(uint32_t nr);
int      arcxe_core_client_is_sync_wait(uint32_t nr);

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
    int32_t  port;                  /* 0..4 = A, B, C, D, TC1; -1: the first monitor no other head has, DisplayPort
                                       before HDMI */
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
    /* HDMI, by hand (0.23.0): the transmitter row + 1 (0: the configuration table's); DVI mode to an HDMI monitor */
    uint32_t hdmiLevel, hdmiDvi;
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
    uint32_t connected, sinks;      /* a bit per port: something plugged in; a monitor with an EDID (either kind) */
    uint32_t hdmiSinks;             /* a bit per port: of those, an HDMI (or DVI) monitor on an HDMI port */
    uint32_t reversed;              /* a bit per port whose lanes the configuration table says are reversed */
    uint32_t heads;                 /* a bit per head that is lit */
    uint32_t cdclkLiveChanges;      /* the core clock raised under the other head's running pipe */
    /* from here: of the head asked about */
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
    /* HDMI (ArcXe 0.23.0): the head drives TMDS, not DisplayPort (linkRate is then the TMDS clock, lanes 0) */
    uint32_t hdmi, hdmiLevel, scdcStatus;
    uint32_t hdmiMode;              /* ... in HDMI mode with an AVI infoframe (else DVI); avi: its PB0 to PB5 */
    uint32_t hdmiScrambled;         /* ... 1: scrambled (HDMI 2.0); 2: and the clock lane at 1/40 (above 340 MHz) */
    uint8_t  avi[6];
    uint32_t gmbusTransfers, gmbusNaks, gmbusTimeouts, hpdIsr;
    /* the monitor's (below): on an HDMI port; an HDMI monitor (else DVI); the TMDS clock it may be sent, kHz */
    uint32_t sinkHdmiPort, sinkHdmi, sinkMaxTmds, sinkScdc;
    /* the monitor on `port` when active, else on the first port with one that no other head has lit */
    uint32_t monitorPort, sinkMaxRate, sinkMaxLanes, dpcdRev, nmodes;
    char monitor[16];
    struct ArcXeDisplayMode modes[ARCXE_DISPLAY_MAX_MODES];
};

/* How many outputs this driver lights at once (core/xe_display.h): head 0 is the one a firmware's picture is on,
 * head 1 a second monitor (pipe C), head 2 a third (pipe D, ArcXe 0.23.0), head 3 a fourth (pipe B, 0.30.0). Every
 * call below that lights, checks or describes something names its head. */
#define ARCXE_DISPLAY_HEADS     4

int  arcxe_core_display_up(void *core);                 /* the engine, then a look at every port: monitors found */
void arcxe_core_display_set_fb_10bit(void *core, bool on);
int  arcxe_core_display_modeset(void *core, uint32_t head, const struct ArcXeDisplayRequest *req);
int  arcxe_core_display_plane_on(void *core, uint32_t head);
int  arcxe_core_display_check(void *core, uint32_t head, uint32_t waitMs);
void arcxe_core_display_off(void *core);                /* every head, and any pipe somebody else lit */
int  arcxe_core_display_power(void *core, uint32_t head, int on);
void arcxe_core_display_head_off(void *core, uint32_t head);
struct ArcXeDisplayIrqStats {
    uint32_t enabled;
    uint32_t vblank[ARCXE_DISPLAY_HEADS];
    uint32_t flip[ARCXE_DISPLAY_HEADS];
    uint32_t hpd;
};
void arcxe_core_display_set_irq_cb(void *core,
                                   void (*cb)(void *ctx, uint32_t vblankHeads, uint32_t flipHeads, int hpd),
                                   void *ctx);
void arcxe_core_display_irq_stats(const void *core, struct ArcXeDisplayIrqStats *out);
void arcxe_core_display_state(const void *core, uint32_t head, struct ArcXeDisplayState *out);
const char *arcxe_core_display_port_name(uint32_t port);
/* What the pipe's scaler takes (core/xe_display.c): the largest framebuffer, and the highest pixel rate, kHz. */
void arcxe_core_display_scaler_limits(uint32_t *maxWidth, uint32_t *maxHeight, uint32_t *maxRateKHz);
/* The EDID of the monitor on a port as it was read at the last detection: how many bytes were copied (0: none). */
uint32_t arcxe_core_display_edid(const void *core, uint32_t port, uint8_t *out, uint32_t cap);
/* What a framebuffer of this size takes in video memory, and its row length (core/xe_display.c). */
uint64_t arcxe_core_display_fb_bytes(uint32_t width, uint32_t height, uint32_t *rowBytes);
/* A head's part of the place kept since the bring-up (ArcXeOptions.displayPlaceOffset; ARCXE_SECOND_PLACE_BYTES for
 * each head from 1 on): 0 and where it is and how large, or a negative error when none was asked for, it could not
 * be kept, or it holds no part for that head. */
int  arcxe_core_display_kept_place(const void *core, uint32_t head, uint64_t *vramOffset, uint64_t *bytes);
/* The port the firmware's picture goes out of, 0..4, or -1 when no firmware lit one. */
int  arcxe_core_display_boot_port(const void *core);
/*
 * Video memory of a head's own for its framebuffers (core/xe_display.c, xe_display_place): `bytes` where the CPU
 * reaches them, kept until the display engine is given up. For a head no firmware lit, whose framebuffer driver
 * needs one address that stays good over every mode set. 0, or a negative error.
 */
int  arcxe_core_display_place(void *core, uint32_t head, uint64_t bytes, uint64_t *vramOffset);

/*
 * Hot-plug (ArcXe 0.20.0; core/xe_display.h, xe_display_hpd_look). The driver takes no display interrupt: the
 * IOKit side looks at the pins a few times a second (arcxe_hotplug.h decides what a look means). A bit per port.
 */
struct ArcXeHotplugPins {
    uint32_t ready;                 /* the display engine is up: the rest means something */
    uint32_t live;                  /* something is plugged in now: the pin says so, or a monitor answers on an HDMI
                                       port's DDC pins while its pin is down, or the port is forced by hand */
    uint32_t pins, ddc;             /* ... the pins alone; and the ports taken as plugged in by their DDC pins */
    uint32_t longPulse, shortPulse; /* pulses the card latched since the last look */
    uint32_t controlDdi, controlTc; /* the two hot-plug control registers as read */
    uint32_t hdmiPorts;             /* ports the configuration table calls HDMI only (taken last by hot-plug) */
};
void arcxe_core_display_hotplug_look(void *core, struct ArcXeHotplugPins *out);
/* One port's monitor read anew, the other ports left alone. 1: a monitor that can be lit; 0: none; -ARCXE_EAGAIN:
 * a lit port's monitor is plugged in and did not answer (what was known is kept; ask again at the next look).
 * *changes: how often that port has been found with another monitor than before, or with none where one was. */
int  arcxe_core_display_detect_port(void *core, uint32_t port, uint32_t *changes);
/* A number that is the same for the same monitor (from its EDID); 0: none known on that port. */
uint64_t arcxe_core_display_monitor_key(const void *core, uint32_t port);
/* The monitor on a port, in the state's monitor fields (monitorPort, monitor, nmodes, modes, ...). 0 or negative. */
int  arcxe_core_display_monitor(const void *core, uint32_t port, struct ArcXeDisplayState *out);
/* Does the link a head trained still stand, by the receiver's own registers? 0; -EIO: lost (set the mode again);
 * -ENODEV: nothing lit there, or no answer. */
int  arcxe_core_display_link_check(void *core, uint32_t head);
/* A bit per head that is lit. */
uint32_t arcxe_core_display_heads_lit(const void *core);

/*
 * Sleep and wake (ArcXe 0.24.0; core/xe_pm.c). In a system sleep the card loses its power and everything on it. The
 * OS layer is in the core for both calls and lets nobody else in from the suspend to the end of the resume, and
 * nothing touches the card in between (its interrupt and timer least of all).
 *   arcxe_core_suspend: the clients' jobs are let finish (one that does not within two seconds loses its context),
 *     what is lit is written down, video memory and the global GTT's entries are kept in system memory, and the
 *     card stops: interrupt off, timer cancelled, GuC reset. 0: the card may lose its power. An error: what it held
 *     could not be kept; it is stopped all the same, and the resume wedges the device.
 *   arcxe_core_resume: after the OS has put the card's configuration space back. The card is brought back to where
 *     the bring-up had left it, its memory as it was, its heads lit again; the clients carry on. 0, or an error
 *     after which the device is wedged (clients' calls fail rather than hang).
 */
int  arcxe_core_suspend(void *core);
int  arcxe_core_resume(void *core);
struct ArcXePmState {
    uint32_t suspended;             /* between the two calls */
    uint32_t how;                   /* of the last suspend: 0 nothing to keep (the bring-up had not got far), 1 kept,
                                       2 lost (not kept: the resume wedges the device) */
    uint32_t suspends, resumes, failures, quiesceBans;
    uint64_t keptBytes, cpuBytes;   /* video memory kept at the last suspend; put back by the CPU at the last resume */
    uint32_t keptPieces, ggttEntries;
    uint32_t suspendUs, saveUs, resumeUs, restoreUs, displayUs;
    uint32_t headsLit;              /* a bit per head lit again at the last resume */
    int32_t  lastError;
    uint32_t wedged;
    char     failedAt[64];          /* the step the last resume failed at, or "" */
};
void arcxe_core_pm_state(const void *core, struct ArcXePmState *out);
/*
 * The GT's frequency (0.26.0), for `sysctl debug.arcxe_freq`. arcxe_core_freq: what it runs at now, in MHz (0: it
 * sleeps), and the lowest and highest the GuC's frequency control may choose (0 each while that control is not
 * running). arcxe_core_freq_floor: the lowest it may choose from now on, in MHz; 0 gives back what it was before the
 * first such call. A negative errno if frequency control is not running or the card has no such frequency.
 */
void arcxe_core_freq(void *core, uint32_t *actualMHz, uint32_t *minMHz, uint32_t *maxMHz);
/*
 * The video engines as they are now (0.27.0), for `sysctl debug.arcxe_media`, which makes one line of it: "offered"
 * or "not offered" (or why not), then for each video engine that is set up its name, the user interrupts it has
 * raised (a job's end) and the clients' contexts on it now, as name:interrupts/contexts.
 */
struct arcxe_media_status {
    uint32_t wanted, serving, offered;
    uint32_t huc;                   /* a verified HuC runs */
    const char *failedName;         /* the media stage that failed, "" for none, and its error */
    int32_t error;
    uint32_t engines;
    const char *name[12];
    uint32_t userInterrupts[12], contexts[12];
};
void arcxe_core_media_status(void *core, struct arcxe_media_status *out);
int  arcxe_core_freq_floor(void *core, uint32_t mhz);
/* A port's hot-plug pin taken as up whatever it says (on), or as it says again (off): for a monitor whose pin stays
 * down, by hand (Linux's connector forced "on"). The ports forced now, a bit per port. */
uint32_t arcxe_core_display_force_port(void *core, uint32_t port, int on);

/*
 * Frames shown where they were drawn (ArcXe 0.22.0; core/xe_display.c). A process's buffer that holds a frame the
 * way a plane reads one (video memory, linear, 32 bits a pixel, rows a multiple of 64 bytes) is pinned: held, and
 * mapped for the display engine, in one of a few slots. A head's plane is then pointed at a slot instead of at the
 * head's own framebuffer, and shows that buffer from the next vertical blank on. All of it in the core, like every
 * call here.
 */
#define ARCXE_SCANOUT_SLOTS     24
/* The buffer `task` has mapped at `gpuAddress` in an address space of its own: the slot (0 and up), or a negative
 * errno (-EINVAL: no such buffer, or not one a plane can show; -ENOSPC: every slot is in use; -ENODEV: no display). */
int  arcxe_core_scanout_pin(void *core, void *task, uint64_t gpuAddress, uint32_t width, uint32_t height, uint32_t rowBytes);
/* Lets go of a slot's buffer. One a plane shows is held until the plane shows something else. */
void arcxe_core_scanout_unpin(void *core, uint32_t slot);
/* 0: the head's plane shows the slot's buffer from the next vertical blank on. -ENODEV: the head is not lit by
 * this driver (never, as things are: copy); -ENOENT, -E2BIG: no such buffer, or not the screen's size (not now). */
int  arcxe_core_display_flip(void *core, uint32_t head, uint32_t slot);
/* 1: the plane scans out from what it was last pointed at; 0: the vertical blank that latches it has not come. */
int  arcxe_core_display_flip_done(void *core, uint32_t head);
/* The head's own framebuffer on its plane again (nothing if it is there already). */
void arcxe_core_display_unflip(void *core, uint32_t head);
/*
 * The pointer on the card's cursor plane: its picture (w x h pixels of 0xAARRGGBB, colours not multiplied by
 * alpha, rows of w; NULL: none), and where its top left corner is on the head's framebuffer. Kept while the head
 * is dark and shown when it is lit. 0 or a negative errno.
 */
int  arcxe_core_display_cursor_image(void *core, uint32_t head, const uint32_t *image, uint32_t w, uint32_t h);
int  arcxe_core_display_cursor_move(void *core, uint32_t head, int32_t x, int32_t y, int visible);
/* Would a head show the slot's buffer if its plane were pointed at it now: the head (0 and up), or -1 (no head
 * that this driver lit has a framebuffer of that size, or nothing is pinned there). */
int  arcxe_core_scanout_showable(const void *core, uint32_t slot);
struct ArcXeFlipState {
    uint32_t pins, unpins, refused, pinned;     /* scanouts: pinned so far, let go of, refused; pinned now */
    uint32_t deferred;                          /* let go of by their owner while a plane showed them */
    struct {
        uint32_t active, flipped, slot, flips, unflips;
        uint32_t cursorOn, cursorSide, cursorImages, cursorMoves, cursorShown, cursorHidden;
        int32_t  cursorX, cursorY;
    } head[ARCXE_DISPLAY_HEADS];
};
void arcxe_core_display_flip_state(const void *core, struct ArcXeFlipState *out);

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
#define ARCXE_DISPLAY_LINK_VERSION      4u      /* 2: both structures name their head (ArcXe 0.19.0); 3: and which
                                                   of the head's monitors they speak of (0.20.0, hot-plug); 4: a mode
                                                   may be set with a framebuffer of another size, which the pipe's
                                                   scaler fits (0.30.0, scaled modes) */
#define ARCXE_EDID_MAX                  512u

/* A monitor's screen: this much video memory at least, for every mode's framebuffer (3840 x 2160 fits, which is
 * also the framebuffer of the HiDPI desktop of 1920 x 1080 on a monitor of fewer pixels); and at most (5120 x 2880,
 * the HiDPI desktop of 2560 x 1440). */
#define ARCXE_SECOND_PLACE_BYTES        (32ull << 20)
#define ARCXE_PLACE_BYTES_MOST          (64ull << 20)

/*
 * How much video memory is kept out of use from a firmware's framebuffer's first byte: its rows rounded up to
 * 2 MiB, and 16 MiB more; since ArcXe 0.30.0 at least what every other screen has (ARCXE_SECOND_PLACE_BYTES), so
 * that the first monitor's scaled modes are not fewer than the others'. One formula for the core's memory manager
 * (xe_ttm_vram_mgr_boot_fb_end) and for ArcXe, which puts the second monitor's screen right behind it before the
 * card has been asked anything.
 */
static inline uint64_t arcxe_display_boot_fb_keep(uint64_t bytes)
{
    const uint64_t keep = ((bytes + 0x1fffffull) & ~0x1fffffull) + (16ull << 20);

    return keep < ARCXE_SECOND_PLACE_BYTES ? ARCXE_SECOND_PLACE_BYTES : keep;
}

/*
 * How much video memory each further monitor's screen is given (the second's, the third's, the fourth's; each is
 * right behind the one before). The screens live in the part of video memory the CPU reaches (BAR 2), which is also
 * where the card's page tables and the buffers programs map are: on a card whose BAR 2 is the usual 256 MiB that is
 * ARCXE_SECOND_PLACE_BYTES each, and all screens together never more than half of the BAR. Where the firmware has
 * made BAR 2 large (resizable BAR: 1 GiB and more) it is ARCXE_PLACE_BYTES_MOST. `configMb`: the config's own word
 * (display-place-mb=), 0: none.
 */
static inline uint64_t arcxe_display_place_each(uint64_t barBytes, uint32_t heads, uint32_t configMb, uint64_t firstKeep)
{
    uint64_t each = configMb ? (uint64_t)configMb << 20 : barBytes >= (1ull << 30) ? ARCXE_PLACE_BYTES_MOST : ARCXE_SECOND_PLACE_BYTES;

    each &= ~((2ull << 20) - 1);
    if (each < ARCXE_SECOND_PLACE_BYTES)
        each = ARCXE_SECOND_PLACE_BYTES;
    if (each > ARCXE_PLACE_BYTES_MOST)
        each = ARCXE_PLACE_BYTES_MOST;
    if (heads > 1 && firstKeep + (uint64_t)(heads - 1) * each > barBytes / 2)
        each = ARCXE_SECOND_PLACE_BYTES;
    return each;
}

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
    uint32_t head;                  /* which of ArcXe's heads this monitor is on: the framebuffer's own (ARCXEFB_PROP_HEAD) */
    uint32_t port;
    struct ArcXeScreen screen;
    uint32_t widthMm, heightMm;
    char monitor[16];
    uint32_t nmodes;
    struct ArcXeDisplayMode modes[ARCXE_DISPLAY_MAX_MODES];     /* the monitor's list, in its order */
    uint32_t edidBytes;             /* whole 128-byte blocks, 0: none */
    uint8_t edid[ARCXE_EDID_MAX];
    /* Which word about this head this is, from 1: one more each time a monitor is plugged in again. A mode is
     * asked for by its place in a monitor's list; the framebuffer says with this number whose list it means. */
    uint32_t sequence;
    /*
     * Scaled modes (ArcXe 0.30.0, ArcXeFB 0.11.0): what the pipe's scaler takes, so that the framebuffer driver can
     * say which framebuffers of another size than a mode it can show on that mode (arcxefb_modes.h,
     * arcxefb_scaled_check, which the host tests hold to the core's own answer). The largest framebuffer, and the
     * pixel rate the core clock carries (a framebuffer scaled down is read faster than the mode's clock). All 0:
     * no scaled modes.
     */
    uint32_t scalerMaxWidth, scalerMaxHeight, scalerMaxRateKHz;
    /* For system_profiler / IORegistry (ArcXe 0.31.0, ArcXeFB 0.12.0): connector-type (0x400 DP, 0x800 HDMI) and
     * 1-based port-number. Zero from an older ArcXe leaves them unset. */
    uint32_t connectorType;
    uint32_t portNumber;
};

struct ArcXeDisplaySetMode {
    uint32_t version;               /* in: ARCXE_DISPLAY_LINK_VERSION */
    uint32_t head;                  /* in: the asking framebuffer's head */
    uint32_t modeIndex;             /* in: the mode wanted, from 1 */
    struct ArcXeScreen screen;      /* out (all zero: nothing was touched and the screen is as it was) */
    uint32_t sequence;              /* in: the ArcXeFBDisplay.sequence of the list modeIndex is a place in */
    uint32_t fbWidth, fbHeight;     /* in: the framebuffer's size; 0: the mode's own. Another size is fitted to the
                                       mode by the pipe's scaler, its shape kept */
};

/*
 * A second monitor (ArcXe 0.19.0, ArcXeFB 0.6.0; config display-heads=2).
 *
 * macOS has one IOFramebuffer for each display, so a second monitor needs a second framebuffer object, and
 * WindowServer has to find it when it starts: CoreDisplay makes its displays, and IOPresentment its display pipes,
 * from the framebuffers there are then. ArcXe therefore asks for it early at boot, before it makes the AGDC object
 * that names the card's framebuffers: callPlatformFunction(ARCXEFB_FN_SECOND_HEAD, false, &ArcXeFBSecondHead, 0, 0,
 * 0) on the card's framebuffer, which makes a second object of its class on the same PCI device and answers with it
 * (not retained for the caller; it lives as long as the first). That one adopts no picture and says "nothing
 * connected" (an offline framebuffer, as every port of a card without a monitor on it is). But it must have
 * memory from the start: CoreDisplay maps every framebuffer's video memory when WindowServer starts, connected or
 * not, and drops one it cannot map for good ("Failed to create FB 2 of 2 (Failed to map VRAM)", seen on the first
 * try). So the request says where the second monitor's screen will be: `capacity` bytes at `physical` in the
 * card's BAR 2, which ArcXe chooses before the card is touched (right behind what is kept for the firmware's
 * framebuffer: arcxe_display_boot_fb_keep) and has the core keep out of use at every bring-up
 * (ArcXeOptions.displayPlaceOffset). When ArcXe has lit the second monitor (its head 1: pipe C, its framebuffers
 * in that memory, at one address for every mode) it tells that framebuffer what it tells the first
 * (ARCXEFB_FN_DISPLAY, with head 1 and that memory as the screen), and the framebuffer goes online with the
 * monitor's modes: to IOGraphics and WindowServer a monitor has been plugged in. Its modes are set through
 * ARCXE_FN_DISPLAY_SET_MODE with head 1.
 * The two framebuffers do not say they depend on each other (no IOFBDependentID): each has a controller of its
 * own in IOGraphics, so a change of one's connection is not a change of the other's.
 *
 * A third monitor (ArcXe 0.23.0, ArcXeFB 0.9.0; config display-heads=3): the same request again, version 2, naming
 * head 2, for a third framebuffer whose screen is the next ARCXE_SECOND_PLACE_BYTES of BAR 2. Version 1 (head 1, the
 * field `head` reserved and 0) is still what is asked for the second, so that a pair of kexts that do not match
 * still gives a second monitor; head 2 is asked for only once head 1's framebuffer was made. A fourth monitor
 * (ArcXe 0.30.0, ArcXeFB 0.11.0; config display-heads=4): version 2 again, naming head 3, once head 2's was made.
 */
#define ARCXEFB_FN_SECOND_HEAD          "ArcXeFBSecondHead"
#define ARCXEFB_SECOND_HEAD_VERSION     2u
struct ArcXeFBSecondHead {
    uint32_t version;               /* in: 1 (head 1) or ARCXEFB_SECOND_HEAD_VERSION */
    uint32_t head;                  /* in, version 2: which head, 1 to 3 (version 1: reserved, 0, and the head is 1) */
    uint64_t physical;              /* in: that monitor's screen, a CPU physical address in the card's BAR 2 */
    uint64_t capacity;              /* in: bytes there for any mode's framebuffer */
    void *framebuffer;              /* out: the head's framebuffer (an IOService), not retained */
};
#define ARCXEFB_PROP_HEAD               "ArcXeFBHead"               /* number, 32 bits: 0 to 3 */

/*
 * Hot-plug (ArcXe 0.20.0, ArcXeFB 0.7.0; config display-hotplug=1).
 *
 * A framebuffer that has a monitor's modes (ARCXEFB_FN_DISPLAY) is told when that monitor is unplugged, and when a
 * monitor is on its head again. Both are calls on the framebuffer, as that one is:
 *
 *   callPlatformFunction(ARCXEFB_FN_UNPLUGGED, false, &ArcXeFBUnplugged, 0, 0, 0): the head's monitor is gone and
 *   ArcXe is switching the head off. The framebuffer answers "nothing connected" from then on and tells IOGraphics
 *   that the connection changed: macOS takes the display away. It keeps its lists and its memory: a WindowServer
 *   that still asks about a mode gets an answer.
 *
 *   callPlatformFunction(ARCXEFB_FN_REPLUGGED, false, &ArcXeFBDisplay, 0, 0, 0): ArcXe has lit a monitor on that
 *   head again, in the same memory (the screen's address and capacity are the ones the framebuffer has had since
 *   its first word; the check is arcxefb_display_check_place). The same monitor or another: the structure carries
 *   its modes and EDID as the first word did. The framebuffer takes them in place of what it had, answers
 *   "connected", and tells IOGraphics: to macOS a monitor was plugged in. Where a WindowServer opened its
 *   connection less than five seconds ago the change waits until then, as the first one does.
 *
 * A framebuffer that can do this says so with the property ARCXEFB_PROP_HOTPLUG; ArcXe does nothing about a pin
 * for a framebuffer that does not (an older ArcXeFB keeps its monitor "connected" for good, as 0.19.0 had it).
 */
#define ARCXEFB_FN_UNPLUGGED            "ArcXeFBUnplugged"
#define ARCXEFB_FN_REPLUGGED            "ArcXeFBReplugged"
#define ARCXEFB_HOTPLUG_VERSION         1u
#define ARCXEFB_PROP_HOTPLUG            "ArcXeFBHotplug"            /* boolean */
struct ArcXeFBUnplugged {
    uint32_t version;               /* in: ARCXEFB_HOTPLUG_VERSION */
    uint32_t head;                  /* in: the framebuffer's own head */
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

/*
 * The pointer on the card's cursor plane (ArcXe 0.22.0, ArcXeFB 0.8.0; config display-flip=1).
 *
 * The pointer ArcXeFB draws lives in the screen's own memory. A frame that is shown from the buffer it was drawn
 * into (arcxe_pipe.h, "scanouts") never passes through that memory, so the pointer would not be on it. The display
 * engine has a plane for exactly this, and the framebuffer hands the pointer to it: before it draws,
 * callPlatformFunction(ARCXE_FN_CURSOR, false, &ArcXeCursor, 0, 0, 0) on the ArcXe service, from the thread that
 * would draw. kIOReturnSuccess: the head's cursor plane has the pointer, and the framebuffer takes its own off the
 * screen's memory and draws none. Anything else (no display-flip=1, a head this driver did not light, an older
 * ArcXe): the framebuffer draws it itself, as before. Asked again with every change, so the answer may change
 * with a mode set or a take-over.
 */
#define ARCXE_FN_CURSOR                 "ArcXeCursor"
#define ARCXE_CURSOR_VERSION            1u
struct ArcXeCursor {
    uint32_t version;               /* in: ARCXE_CURSOR_VERSION */
    uint32_t head;                  /* in: the asking framebuffer's head */
    int32_t  x, y;                  /* in: the picture's top left corner on that screen (may be off it) */
    uint32_t visible;               /* in: wanted on the screen */
    uint32_t imageChanged;          /* in: the picture below is another than at the last call that succeeded */
    uint32_t width, height;         /* in: the picture, at most 256 x 256; 0: none */
    const uint32_t *image;          /* in: 0xAARRGGBB, colours not multiplied by alpha, rows of `width`; NULL: none */
};

/*
 * Is the card back from a system sleep (ArcXe 0.24.0, ArcXeFB 0.10.0)?
 *
 * ArcXe and the framebuffers are power children of the same PCI device, woken one after another in an order
 * nobody picks: the first framebuffer is woken before ArcXe. A framebuffer must not tell IOGraphics it is awake
 * (IOFramebuffer::handleEvent(kIOFBNotifyDidWake): IOFramebuffer then clears the screen through the CPU and lets
 * WindowServer back in) while the card's memory is still being put back, and it cannot wait for ArcXe inside its
 * own power change, which ArcXe's waits behind. So it asks, from a thread of its own:
 * callPlatformFunction(ARCXE_FN_AWAKE, false, &ArcXeAwake, 0, 0, 0) on the ArcXe service. kIOReturnSuccess with
 * awake 1: ArcXe is not asleep (it has finished its wake, well or not, or never slept). Anything else: an older
 * ArcXe, which does not sleep the card: do not wait.
 */
#define ARCXE_FN_AWAKE                  "ArcXeAwake"
#define ARCXE_AWAKE_VERSION             1u
struct ArcXeAwake {
    uint32_t version;               /* in: ARCXE_AWAKE_VERSION */
    uint32_t awake;                 /* out: 1 unless ArcXe has put the card to sleep and not yet woken it */
    uint32_t sleeps, wakes;         /* out: how many of each so far */
    int32_t  wakeError;             /* out: the last wake's result (0: the card is back; else wedged) */
    uint32_t reserved;
};

/*
 * Display sleep and wake (kPowerDoze / kConnectionPower): ArcXeFB calls ARCXE_FN_DISPLAY_POWER on ArcXe to turn
 * a head's monitor off (DPCD D3, pipe off, keeping h->last and display layout intact) or relight it on wake.
 */
#define ARCXE_FN_DISPLAY_POWER          "ArcXeDisplayPower"
#define ARCXE_DISPLAY_POWER_VERSION     1u
struct ArcXeDisplayPower {
    uint32_t version;               /* in: ARCXE_DISPLAY_POWER_VERSION */
    uint32_t head;                  /* in: 0..3 */
    uint32_t on;                    /* in: 0 sleep, 1 wake */
    uint32_t reserved;
};

/*
 * Hardware VBlank notification from ArcXe's display IRQ thread_call into ArcXeFB.
 */
#define ARCXEFB_FN_VBLANK               "ArcXeFBVBlank"
#define ARCXEFB_VBLANK_VERSION          1u
struct ArcXeFBVBlank {
    uint32_t version;               /* in: ARCXEFB_VBLANK_VERSION */
    uint32_t head;                  /* in: 0..3 */
};

#define ARCXE_CONNECTOR_DP              0x00000400u
#define ARCXE_CONNECTOR_HDMI            0x00000800u

#ifdef __cplusplus
}
#endif

#endif
