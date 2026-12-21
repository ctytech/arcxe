/* SPDX-License-Identifier: MIT */
/* What the two IOKit-side files of ArcXe share: the OS layer's state. The C core sees struct xe_os as opaque. */
#ifndef ARCXE_XNU_H
#define ARCXE_XNU_H

#include <stdint.h>
#include <stddef.h>

class IOPCIDevice;
class IOService;
class IOMemoryMap;
class IOBufferMemoryDescriptor;
class IOWorkLoop;
class IOInterruptEventSource;
struct _IOLock;

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

#define ARCXE_FIRMWARE_DIR  "/Library/ArcXe/firmware"
#define ARCXE_LOG_BYTES     (64u * 1024)
#define ARCXE_MAX_VRAM_MAPS 128
#define ARCXE_SERVING_LOG_LINES 200     /* lines the driver logs for its clients between two bring-ups, at most */

struct xe_os {
    IOPCIDevice *pci;
    IOMemoryMap *bar0Map;
    volatile uint8_t *bar0;
    uint64_t bar0Len;
    uint64_t barStart[6], barLen[6];

    struct _IOLock *logLock;
    char    *log;
    uint32_t logSize, logUsed, logLines, logDropped;

    IOBufferMemoryDescriptor *firmware;
    IOBufferMemoryDescriptor *firmware2;    /* the second file (the HuC's), while the core holds it */
    /* the core's windows onto video memory through BAR 2 */
    struct { IOMemoryMap *map; void *cpu; size_t size; } vramMaps[ARCXE_MAX_VRAM_MAPS];
    uint32_t vramMapsLive, vramBadUnmaps;
    int dmaLive;
    int heapLive;               /* the core's bookkeeping allocations, and their bytes */
    uint64_t heapBytes;
    volatile bool stopping;

    /* level 6: while the device serves processes */
    volatile bool serving;      /* checkpoints are not written to disk, and what is logged is limited */
    uint32_t servingLogLines;
    int userMapsLive;           /* views of buffers in processes */
    int userPinsLive;           /* ranges of processes' own memory pinned for the card (user pointers) */
    uint64_t userPinnedBytes;
    uint32_t userCopyFaults;

    /*
     * The lock around the core, and the card's interrupt (level 7).
     *
     * The core is not reentrant. One thread at a time is "in the core": it holds coreLock and has set coreBusy
     * (ArcXe::coreEnter). It keeps coreBusy for as long as it is in there, and lets go of coreLock in one place
     * only: when it sleeps in xe_os_irq_wait. The interrupt's thread takes coreLock and nothing else, so the
     * core's handler runs either between two callers or while the one caller sleeps there, and never beside one.
     * A client's thread whose call answered "again" sleeps on the same event with coreBusy given up, so that other
     * callers get in meanwhile (ArcXe::clientCall).
     */
    struct _IOLock *coreLock;
    bool coreBusy;
    uint32_t coreWaiters;       /* threads sleeping on busyEvent (under coreLock) */
    uint32_t irqWaiters;        /* threads sleeping on irqEvent (under coreLock) */
    char busyEvent, irqEvent;   /* what threads sleep on: only their addresses matter */
    IOService *service;         /* the ArcXe service: owner of the interrupt event source */
    IOWorkLoop *irqWorkLoop;    /* created at the first install, kept until the driver stops */
    IOInterruptEventSource *irqSource;
    void (*irqHandler)(void *arg);      /* the core's, while it has the interrupt (under coreLock) */
    void *irqArg;
    int  irqIndex, irqType;     /* which of the card's interrupts, and what IOKit says it is */
    bool irqOn;
    uint32_t irqActions;        /* times IOKit ran the event source's action */
    uint32_t irqIgnored;        /* ... with no handler installed */
    uint32_t irqWaits, irqWakes;
    uint16_t msiControlBefore, msiControlAfter;     /* the MSI capability's control word around the enable */

    /*
     * The core's timer (level 8): a thread call. Its function runs under the same rule as the interrupt's: it
     * takes coreLock and nothing else, and the core's function never sleeps.
     */
    struct thread_call *timerCall;      /* made at the first install, kept until the driver stops */
    void (*timerFn)(void *arg);         /* the core's, while it has the timer (under coreLock) */
    void *timerArg;
    uint32_t timerArms, timerFires, timerIgnored;

    /*
     * Sleep and wake (ArcXe 0.24.0; ArcXe::setPowerState).
     *   suspended (under coreLock): the core is the power-management thread's from the suspend to the end of the
     *     resume. ArcXe::coreEnter waits while it is set; the power thread itself does not ask.
     *   cardOff: from the end of the suspend to the beginning of the resume the card has no power. The interrupt's
     *     action and the timer's function touch nothing then (an interrupt may be delivered at the wake before the
     *     card's configuration space is back).
     *   pmHold: a power change is in progress, or has just ended. What would be written to the trace file is held in
     *     traceHold and written out after the wake (arcxe_trace_release): the disk may already be asleep, and a
     *     synchronous write would hold up the system's sleep. Lines logged meanwhile do not count against a serving
     *     device's budget (they are not a client's doing).
     */
    bool suspended;
    volatile bool cardOff;
    volatile bool pmHold;
    char traceHold[16384];
    uint32_t traceHoldUsed, traceHoldDropped;
    uint32_t irqWhileOff, timerWhileOff;

    uint32_t deviceLost;        /* times the core reported the register BAR reading all ones */
    bool     traceOn;           /* the trace file took its first line: steps are being recorded durably */
    uint32_t traceErrors;
};


/* The declarations of os/xe_os.h, repeated here for C++: that header pulls in the Linux type shims. */
extern "C" {
struct xe_dma {
    void *cpu;
    u64  *pages;
    u32   npages;
    void *priv;
};
u32  xe_os_read32(struct xe_os *os, u32 offset);
void xe_os_write32(struct xe_os *os, u32 offset, u32 value);
u64  xe_os_read64(struct xe_os *os, u32 offset);
void xe_os_write64(struct xe_os *os, u32 offset, u64 value);
u16  xe_os_pci_read16(struct xe_os *os, u32 offset);
u8   xe_os_pci_read8(struct xe_os *os, u32 offset);
u64  xe_os_bar_start(struct xe_os *os, unsigned int bar);
u64  xe_os_bar_len(struct xe_os *os, unsigned int bar);
void xe_os_udelay(u32 usec);
void xe_os_usleep(u32 usec);
u64  xe_os_time_us(void);
void xe_os_log(struct xe_os *os, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void xe_os_checkpoint(struct xe_os *os, const char *what);
void xe_os_device_lost(struct xe_os *os, const char *where);
int  xe_os_dma_alloc(struct xe_os *os, size_t size, struct xe_dma *dma);
void xe_os_dma_free(struct xe_os *os, struct xe_dma *dma);
void *xe_os_alloc(struct xe_os *os, size_t size);
void xe_os_free(struct xe_os *os, void *p, size_t size);
void *xe_os_vram_map(struct xe_os *os, u64 offset, size_t size);
void xe_os_vram_unmap(struct xe_os *os, void *cpu, size_t size);
int  xe_os_firmware_get(struct xe_os *os, const char *name, const void **data, size_t *size);
void xe_os_firmware_put(struct xe_os *os, const void *data, size_t size);
int  xe_os_copy_from_user(struct xe_os *os, void *task, u64 uaddr, void *dst, size_t size);
int  xe_os_copy_to_user(struct xe_os *os, void *task, u64 uaddr, const void *src, size_t size);
int  xe_os_user_map(struct xe_os *os, void *task, const struct xe_dma *dma, u64 vram_offset, u64 size,
                    bool write_combine, u64 *addr, void **handle);
void xe_os_user_unmap(struct xe_os *os, void *task, void *handle);
int  xe_os_irq_install(struct xe_os *os, void (*handler)(void *arg), void *arg);
void xe_os_irq_uninstall(struct xe_os *os);
void xe_os_irq_enable(struct xe_os *os);
void xe_os_irq_disable(struct xe_os *os);
int  xe_os_irq_wait(struct xe_os *os, u32 timeout_us);
void xe_os_irq_wake(struct xe_os *os);
int  xe_os_timer_install(struct xe_os *os, void (*fn)(void *arg), void *arg);
void xe_os_timer_uninstall(struct xe_os *os);
void xe_os_timer_arm(struct xe_os *os, u64 when_us);
void xe_os_timer_cancel(struct xe_os *os);

/* os-xnu.cpp: the bring-up trace and the small state files in /Library/ArcXe (see arcxe_guard.h). */
int  arcxe_trace_write(struct xe_os *os, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* The lines held while os->pmHold was set, to the trace file, and the hold ends. Not from a power change itself. */
void arcxe_trace_release(struct xe_os *os);
int  arcxe_read_small(const char *path, char *buf, size_t cap, size_t *len, bool tail);
int  arcxe_replace_small(const char *path, const char *buf, size_t len);
void arcxe_pci_snapshot(struct xe_os *os, const char *when);
/* One line for the trace: the root port's link (and AER) state; with card, also every port down to the card. */
size_t arcxe_link_words(struct xe_os *os, char *out, size_t cap, bool card, uint16_t *rootDevsta = nullptr);
/* PCIe AER of the root port and every device down to the card, one trace line each (sticky: survives a warm
   reset); nothing of the card is read if the root port reports an error. With clear, the bits read are cleared. */
void arcxe_aer_report(struct xe_os *os, bool clear);
void arcxe_pci_watch(struct xe_os *os, uint32_t durationMs, uint32_t stepMs, bool mmio);
void arcxe_pm_watch(struct xe_os *os, uint32_t durationMs, uint32_t stepMs);
bool arcxe_pci_ready(struct xe_os *os);
void arcxe_irq_teardown(struct xe_os *os);
void arcxe_timer_teardown(struct xe_os *os);
}

#endif
