/* SPDX-License-Identifier: MIT */
/*
 * The OS interface of the ArcXe core.
 *
 * Everything under core/ is plain C and reaches the machine only through these functions. kexts/ArcXe/os-xnu.cpp
 * implements them on XNU; tests/host/mock_os.c implements them on a register-level model of a DG2 card, so the same
 * core runs in a test on any Mac.
 */
#ifndef XE_OS_H
#define XE_OS_H

#include <linux/types.h>

struct xe_os;

/* BAR 0 (GTTMMADR, 16 MiB): registers in the first 4 MiB, the global GTT's entries in the last 8 MiB. */
u32  xe_os_read32(struct xe_os *os, u32 offset);
void xe_os_write32(struct xe_os *os, u32 offset, u32 value);
u64  xe_os_read64(struct xe_os *os, u32 offset);
void xe_os_write64(struct xe_os *os, u32 offset, u64 value);

/* PCI configuration space and BARs of the card. A missing BAR has length 0. */
u16  xe_os_pci_read16(struct xe_os *os, u32 offset);
u8   xe_os_pci_read8(struct xe_os *os, u32 offset);
u64  xe_os_bar_start(struct xe_os *os, unsigned int bar);
u64  xe_os_bar_len(struct xe_os *os, unsigned int bar);

/* Time. udelay never sleeps; usleep may. */
void xe_os_udelay(u32 usec);
void xe_os_usleep(u32 usec);
u64  xe_os_time_us(void);
u64  xe_os_time_ns(void);       /* the same clock, read to the nanosecond: for pairing it with the card's counters */

void xe_os_log(struct xe_os *os, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/*
 * A named point in the bring-up, made durable (on disk) before the step after it runs, so that a machine which
 * freezes in that step still says where it was. May block for a disk write.
 */
void xe_os_checkpoint(struct xe_os *os, const char *what);

/*
 * The core saw the register BAR read all ones where it had just been answering. The OS layer records what it can
 * still see of the card from outside it (PCI configuration space of the card and of the bridges above it).
 */
void xe_os_device_lost(struct xe_os *os, const char *where);

/*
 * System memory the GPU reads and writes: zeroed, whole pages, wired. pages[i] is the address the *device* uses for
 * page i (a bus address: the physical address, or an IOMMU address when one is active).
 */
struct xe_dma {
    void *cpu;
    u64  *pages;
    u32   npages;
    void *priv;
};
int  xe_os_dma_alloc(struct xe_os *os, size_t size, struct xe_dma *dma);
void xe_os_dma_free(struct xe_os *os, struct xe_dma *dma);

/*
 * Zeroed kernel memory for the driver's own bookkeeping; the card never sees it. May sleep. NULL when there is none.
 * The size given to the free is the size that was asked for.
 */
void *xe_os_alloc(struct xe_os *os, size_t size);
void  xe_os_free(struct xe_os *os, void *p, size_t size);

/*
 * A window onto video memory through BAR 2, uncached: for what the card insists on finding there (page tables) and
 * for buffers the CPU fills or reads. offset and size are whole pages. Several windows may be open at once; each is
 * closed with the address and size it was opened with. NULL when BAR 2 does not reach that far or cannot be mapped.
 */
void *xe_os_vram_map(struct xe_os *os, u64 offset, size_t size);
void  xe_os_vram_unmap(struct xe_os *os, void *cpu, size_t size);

/*
 * A process that has the driver open (level 6). `task` is the OS layer's own name for it, handed to the core when
 * the client opens; NULL means the driver itself, whose "user" addresses are kernel addresses.
 *
 * Copies fail with a negative error (XE_EFAULT) when the address is not the process's to read or write.
 */
int  xe_os_copy_from_user(struct xe_os *os, void *task, u64 uaddr, void *dst, size_t size);
int  xe_os_copy_to_user(struct xe_os *os, void *task, u64 uaddr, const void *src, size_t size);

/*
 * A view of memory in the process: all of a system-memory allocation (dma), or, with dma NULL, size bytes of video
 * memory from vram_offset on (whole pages, where BAR 2 reaches). write_combine picks the caching of the view;
 * video memory is always write-combined. The view stays until xe_os_user_unmap, which the core calls before the
 * memory behind it may be given to anybody else. Every call makes a view of its own: a second view of the same
 * memory in the same process is another mapping, and taking one away leaves the other.
 */
int  xe_os_user_map(struct xe_os *os, void *task, const struct xe_dma *dma, u64 vram_offset, u64 size,
                    bool write_combine, u64 *addr, void **handle);
void xe_os_user_unmap(struct xe_os *os, void *task, void *handle);

/*
 * A process's own memory as something the card reads and writes (level 9: a user pointer). size bytes from uaddr
 * on, whole pages, are wired, and dma describes them as xe_os_dma_alloc describes its own: pages[i] is the
 * device's address of page i. dma->cpu stays NULL: the core has no view of them. With read_only the pages only
 * have to be readable by the process, and the card must only be let read them.
 *
 * The pages stay wired, and stay the pages they were at this moment, until xe_os_user_unpin, whatever the process
 * does with the addresses meanwhile (unmaps them, maps something else there, exits). Called on a thread of the
 * process; the unpin may come from any thread. XE_EFAULT: the range is not the process's to use that way.
 */
int  xe_os_user_pin(struct xe_os *os, void *task, u64 uaddr, u64 size, bool read_only, struct xe_dma *dma);
void xe_os_user_unpin(struct xe_os *os, struct xe_dma *dma);

/*
 * The card's interrupt (level 7): one message-signalled interrupt.
 *
 * The core is not reentrant, and the handler is core code. So the OS layer calls handler(arg) on a thread, never in
 * interrupt context, and only when no other thread is running core code: between two calls into the core, or while
 * the one caller that is in the core is inside xe_os_irq_wait. Nothing of the card is touched in interrupt context.
 *
 *   xe_os_irq_install     asks the OS for the interrupt and names the handler. Nothing is delivered before
 *                         xe_os_irq_enable. XE_ENODEV: the OS has no message-signalled interrupt to give for this
 *                         card (the core then stays with polling).
 *   xe_os_irq_uninstall   the handler is not called again once this has returned.
 *   xe_os_irq_enable,     delivery on and off at the OS's side. An interrupt that arrives while it is off is delivered
 *   xe_os_irq_disable     when it is switched on again, or dropped by an uninstall.
 *   xe_os_irq_wait        the caller has nothing to do until an interrupt: lets the handler run, and returns 0 as soon
 *                         as xe_os_irq_wake has been called since the wait began, or XE_ETIMEDOUT after timeout_us.
 *   xe_os_irq_wake        ends the waits in progress: the one in the core, and those of the OS layer's own threads
 *                         that sleep because a client's call answered XE_EAGAIN. Called by the handler.
 */
int  xe_os_irq_install(struct xe_os *os, void (*handler)(void *arg), void *arg);
void xe_os_irq_uninstall(struct xe_os *os);
void xe_os_irq_enable(struct xe_os *os);
void xe_os_irq_disable(struct xe_os *os);
int  xe_os_irq_wait(struct xe_os *os, u32 timeout_us);
void xe_os_irq_wake(struct xe_os *os);

/*
 * A timer (level 8): one, for the device. fn(arg) is called once at or after when_us (on xe_os_time_us's clock),
 * under the rule of the interrupt handler above: on a thread, and only when no other thread is running core code
 * (between two calls into the core, or while the one caller that is in the core is inside xe_os_irq_wait). Like the
 * handler, fn never calls xe_os_irq_wait.
 *
 *   xe_os_timer_install   names the function. Nothing is called before xe_os_timer_arm.
 *   xe_os_timer_arm       sets the time, replacing one that was set. A time that has passed means "as soon as the
 *                         rule allows".
 *   xe_os_timer_cancel    fn is not called for a time set before this.
 *   xe_os_timer_uninstall fn is not called again once this has returned.
 */
int  xe_os_timer_install(struct xe_os *os, void (*fn)(void *arg), void *arg);
void xe_os_timer_uninstall(struct xe_os *os);
void xe_os_timer_arm(struct xe_os *os, u64 when_us);
void xe_os_timer_cancel(struct xe_os *os);

/* A firmware file by its linux-firmware name ("i915/dg2_guc_70.bin"). The data stays valid until the put. */
int  xe_os_firmware_get(struct xe_os *os, const char *name, const void **data, size_t *size);
void xe_os_firmware_put(struct xe_os *os, const void *data, size_t size);
/* A second firmware file beside the first, held at the same time ("i915/dg2_huc_gsc.bin"). It is looked for once:
 * XE_ENOENT when it is not there, with no wait for a volume (the first file was read from the same one). */
int  xe_os_firmware2_get(struct xe_os *os, const char *name, const void **data, size_t *size);
void xe_os_firmware2_put(struct xe_os *os, const void *data, size_t size);

#endif
