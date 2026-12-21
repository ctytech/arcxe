// SPDX-License-Identifier: MIT
/*
 * The card's interrupt: the top-level handler, the GT's interrupt registers, and what a wait does once interrupts
 * announce what it waits for.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_irq.c, the path a DG2 takes (GRAPHICS_VERx100 >= 1210):
 * mask_and_disable, dg1_intr_disable, dg1_intr_enable, gu_misc_irq_ack, xe_irq_enable_hwe, gt_engine_identity,
 * gt_other_irq_handler, gt_irq_handler, dg1_irq_handler, gt_irq_reset, dg1_irq_reset, dg1_irq_reset_mstr,
 * xe_irq_reset, xe_irq_postinstall, irq_uninstall, xe_irq_install, xe_irq_suspend.
 * Copyright (c) 2021 Intel Corporation.
 *
 * The hierarchy, bottom up: an engine (or the GuC) raises a 16-bit vector; if its class is enabled
 * (RENDER_COPY_INTR_ENABLE, GUC_SG_INTR_ENABLE) and the vector is not masked for the instance (RCS0_RSVD_INTR_MASK,
 * BCS_RSVD_INTR_MASK, GUC_SG_INTR_MASK) the instance's bit appears in GT_INTR_DW0/1; that sets the GT's bit in
 * GFX_MSTR_IRQ and the tile's in DG1_MSTR_TILE_INTR, whose bit 31 lets the card send its interrupt message. The
 * handler goes down the same way: master off, read and acknowledge the tile and the graphics master, and for every
 * bit of GT_INTR_DW select it, read which engine and which vector it was from the identity register, acknowledge.
 *
 * Who runs what (the core is not reentrant; os/xe_os.h says how the OS layer keeps to it):
 *   - Linux runs dg1_irq_handler in interrupt context and leaves the rest to a worker (the GuC's messages) and to
 *     an irq_work (the fences of finished jobs), under ct->lock and the fence lock. Here nothing runs in interrupt
 *     context: the OS layer calls xe_irq_handler on a thread, holding the same lock every caller of the core holds,
 *     and the handler does all three parts in one go. It never waits and never sleeps.
 *   - A caller that is inside the core lets the handler run in exactly one place: xe_irq_wait. That is where the
 *     polling waits called xe_guc_ct_receive themselves, so a message is handled at the same points as before.
 *
 * Differences from Linux:
 *   - Only the render and the copy engine get their interrupts enabled: the engines this driver has set up. Linux
 *     enables every class the card has, and on a DG2 the HECI interrupt of the GSC interface as well, for a driver
 *     (mei) that does not exist here.
 *   - The display engine's interrupt registers are not touched (Linux: xe_display_irq_reset, _postinstall,
 *     _handler): the display is the firmware's and macOS's. GU_MISC's backlight interrupt (GSE) is not enabled. If
 *     the master control reports the display or anything else that is not the GT's, it is counted and left alone.
 *   - A guard Linux does not have: after XE_IRQ_STORM_LIMIT interrupts in a row with nothing in them for this
 *     driver, the interrupt is switched off for good and every wait goes back to polling. A kext that shares its
 *     card must not be able to take the machine down with an interrupt it does not know how to quiet.
 *   - When the sources are switched off (before the interrupt is taken, and when it is given back) whatever is
 *     still pending in GT_INTR_DW is serviced and dropped (gt_irq_flush), so that a run never inherits a pending
 *     bit from the one before it.
 *   - A sleeping wait still looks for itself every XE_IRQ_WAIT_SLICE_US (xe_irq_clock_look), and says what it
 *     found: an interrupt pending in the registers whose message never came (polled), or a message or a finished
 *     job that nothing announced (missed). Linux waits out its timeout.
 */
#include <string.h>

#include "xe_core.h"
#include "xe_display.h"

/* Interrupt registers for a unit are always consecutive and ordered ISR, IMR, IIR, IER. */
#define IMR(offset)     XE_REG((offset) + 0x4)
#define IIR(offset)     XE_REG((offset) + 0x8)
#define IER(offset)     XE_REG((offset) + 0xc)

#define IDENTITY_SPIN_US        100     /* Linux: "specs do not specify how long to spin wait, so we do ~100us" */

enum { IRQ_NONE = 0, IRQ_NOT_OURS, IRQ_OURS };

/* --- the registers ------------------------------------------------------------------------------------------ */

/* Mask and disable all interrupts of one unit. */
static void mask_and_disable(struct xe_device *xe, u32 irqregs)
{
    xe_mmio_write32(xe, IMR(irqregs), ~0u);
    /* Posting read */
    xe_mmio_read32(xe, IMR(irqregs));

    xe_mmio_write32(xe, IER(irqregs), 0);

    /* IIR can theoretically queue up two events. Be paranoid. */
    xe_mmio_write32(xe, IIR(irqregs), ~0u);
    xe_mmio_read32(xe, IIR(irqregs));
    xe_mmio_write32(xe, IIR(irqregs), ~0u);
    xe_mmio_read32(xe, IIR(irqregs));
}

static u32 dg1_intr_disable(struct xe_device *xe)
{
    u32 val;

    /* First disable interrupts */
    xe_mmio_write32(xe, DG1_MSTR_TILE_INTR, 0);

    /* Get the indication levels and ack the master unit */
    val = xe_mmio_read32(xe, DG1_MSTR_TILE_INTR);
    if (!val)
        return 0;

    xe_mmio_write32(xe, DG1_MSTR_TILE_INTR, val);
    return val;
}

static void dg1_intr_enable(struct xe_device *xe, bool stall)
{
    xe_mmio_write32(xe, DG1_MSTR_TILE_INTR, DG1_MSTR_IRQ);
    if (stall)
        xe_mmio_read32(xe, DG1_MSTR_TILE_INTR);
}

static u32 gu_misc_irq_ack(struct xe_device *xe, u32 master_ctl)
{
    u32 iir;

    if (!(master_ctl & GU_MISC_IRQ))
        return 0;

    iir = xe_mmio_read32(xe, IIR(GU_MISC_IRQ_OFFSET));
    if (iir)
        xe_mmio_write32(xe, IIR(GU_MISC_IRQ_OFFSET), iir);
    return iir;
}

/*
 * Enable and unmask the interrupts of the engines this driver has set up: the user interrupt a job ends with, and
 * the notification a PIPE_CONTROL can ask for (Linux enables both when the GuC schedules).
 */
void xe_irq_enable_hwe(struct xe_device *xe)
{
    const u32 irqs = GT_RENDER_USER_INTERRUPT | GT_RENDER_PIPECTL_NOTIFY_INTERRUPT;
    const u32 dmask = irqs << 16 | irqs, smask = irqs << 16;

    /* Enable interrupts for each engine class: render in the upper half, copy in the lower */
    xe_mmio_write32(xe, RENDER_COPY_INTR_ENABLE, dmask);

    /* Unmask interrupts for each engine instance */
    xe_mmio_write32(xe, RCS0_RSVD_INTR_MASK, ~smask);
    xe_mmio_write32(xe, BCS_RSVD_INTR_MASK, ~smask);

    /* Compute engine (CCS0 in mode 1): class enable in upper half, instance 0 mask in upper half. */
    if (xe->gt.hw_engines[XE_HW_ENGINE_CCS0].name && xe->gt.hw_engines[XE_HW_ENGINE_CCS0].ring_enabled) {
        xe_mmio_write32(xe, CCS_RSVD_INTR_ENABLE, smask);
        xe_mmio_write32(xe, CCS0_CCS1_INTR_MASK, ~smask);
    }

    /*
     * The video engines, once the media stages have set them up (xe_media.c; Linux enables them with the others):
     * the decoders' class in the upper half of the enable and the enhancers' in the lower, and two instances to a
     * mask register, the even one in its upper half.
     */
    if (xe->media.irq) {
        xe_mmio_write32(xe, VCS_VECS_INTR_ENABLE, dmask);
        xe_mmio_write32(xe, VCS0_VCS1_INTR_MASK, ~dmask);
        xe_mmio_write32(xe, VCS2_VCS3_INTR_MASK, ~dmask);
        xe_mmio_write32(xe, VECS0_VECS1_INTR_MASK, ~dmask);
    }
}

/* The video engines' interrupts off again and masked, as gt_irq_reset leaves them (xe_media_withdraw). */
void xe_irq_disable_media(struct xe_device *xe)
{
    xe_mmio_write32(xe, VCS_VECS_INTR_ENABLE, 0);
    xe_mmio_write32(xe, VCS0_VCS1_INTR_MASK, ~0u);
    xe_mmio_write32(xe, VCS2_VCS3_INTR_MASK, ~0u);
    xe_mmio_write32(xe, VECS0_VECS1_INTR_MASK, ~0u);
}

static void gt_irq_reset(struct xe_device *xe)
{
    const u32 ccs_mask = xe_hw_engine_mask_per_class(xe, XE_ENGINE_CLASS_COMPUTE);

    /* Disable RCS, BCS, VCS and VECS class engines. */
    xe_mmio_write32(xe, RENDER_COPY_INTR_ENABLE, 0);
    xe_mmio_write32(xe, VCS_VECS_INTR_ENABLE, 0);
    if (ccs_mask)
        xe_mmio_write32(xe, CCS_RSVD_INTR_ENABLE, 0);

    /* Restore masks irqs on RCS, BCS, VCS and VECS engines. (A DG2 has one copy engine.) */
    xe_mmio_write32(xe, RCS0_RSVD_INTR_MASK, ~0u);
    xe_mmio_write32(xe, BCS_RSVD_INTR_MASK, ~0u);
    xe_mmio_write32(xe, VCS0_VCS1_INTR_MASK, ~0u);
    xe_mmio_write32(xe, VCS2_VCS3_INTR_MASK, ~0u);
    xe_mmio_write32(xe, VECS0_VECS1_INTR_MASK, ~0u);
    if (ccs_mask & (BIT(0) | BIT(1)))
        xe_mmio_write32(xe, CCS0_CCS1_INTR_MASK, ~0u);
    if (ccs_mask & (BIT(2) | BIT(3)))
        xe_mmio_write32(xe, CCS2_CCS3_INTR_MASK, ~0u);

    /* a DG2 reaches its GSC through HECI (HAS_HECI_GSCFI) */
    xe_mmio_write32(xe, GUNIT_GSC_INTR_ENABLE, 0);
    xe_mmio_write32(xe, GUNIT_GSC_INTR_MASK, ~0u);
    xe_mmio_write32(xe, HECI2_RSVD_INTR_MASK, ~0u);

    xe_mmio_write32(xe, GPM_WGBOXPERF_INTR_ENABLE, 0);
    xe_mmio_write32(xe, GPM_WGBOXPERF_INTR_MASK, ~0u);
    xe_mmio_write32(xe, GUC_SG_INTR_ENABLE, 0);
    xe_mmio_write32(xe, GUC_SG_INTR_MASK, ~0u);
}

static u32 gt_engine_identity(struct xe_device *xe, unsigned int bank, unsigned int bit);

/*
 * With every source off, what is still pending in GT_INTR_DW is of no use to anybody, and it must not stay: a
 * source whose bit is already set there raises no new interrupt. Each pending bit is serviced the way the handler
 * does it (select, read the identity, acknowledge) and dropped. i915 does this for single bits
 * (gen11_gt_reset_one_iir); xe has no counterpart, because it never takes over a card it left with something pending.
 */
static void gt_irq_flush(struct xe_device *xe)
{
    unsigned int bank, bit;

    for (bank = 0; bank < 2; bank++) {
        const u32 intr_dw = xe_mmio_read32(xe, GT_INTR_DW(bank));

        if (!intr_dw || intr_dw == ~0u)
            continue;
        for (bit = 0; bit < 32; bit++)
            if (intr_dw & BIT(bit))
                gt_engine_identity(xe, bank, bit);
        xe_mmio_write32(xe, GT_INTR_DW(bank), intr_dw);
    }
}

/* Everything of the GT's off and masked, the master off. The display engine's interrupts are not this driver's. */
static void xe_irq_reset(struct xe_device *xe)
{
    /* dg1_irq_reset */
    dg1_intr_disable(xe);
    gt_irq_reset(xe);
    gt_irq_flush(xe);
    mask_and_disable(xe, PCU_IRQ_OFFSET);

    mask_and_disable(xe, GU_MISC_IRQ_OFFSET);
    xe_display_irq_reset(xe);

    /*
     * The tile's top-level status register should be the last one to be reset to avoid possible bit re-latching
     * from lower level interrupts (dg1_irq_reset_mstr).
     */
    xe_mmio_write32(xe, GFX_MSTR_IRQ, ~0u);
}

/* --- the handler -------------------------------------------------------------------------------------------- */

void xe_irq_wake(struct xe_device *xe)
{
    xe->irq.wakes++;
    xe_os_irq_wake(xe->os);
}

static u32 gt_engine_identity(struct xe_device *xe, unsigned int bank, unsigned int bit)
{
    u64 end;
    u32 ident;

    xe_mmio_write32(xe, IIR_REG_SELECTOR(bank), 1u << bit);

    end = xe_os_time_us() + IDENTITY_SPIN_US;
    do {
        ident = xe_mmio_read32(xe, INTR_IDENTITY_REG(bank));
    } while (!(ident & INTR_DATA_VALID) && xe_os_time_us() < end);

    if (!(ident & INTR_DATA_VALID)) {
        if (xe->irq.invalid_identity++ < 3)
            xe_err(xe, "INTR_IDENTITY_REG%u:%u %#010x not valid", bank, bit, ident);
        return 0;
    }

    xe_mmio_write32(xe, INTR_IDENTITY_REG(bank), ident);
    return ident;
}

static bool gt_other_irq_handler(struct xe_device *xe, u16 instance, u16 iir)
{
    if (instance == OTHER_GUC_INSTANCE) {
        xe_guc_irq_handler(xe, iir);
        return true;
    }
    if (xe->irq.unknown++ < 3)
        xe_err(xe, "unhandled other interrupt instance=%#x, iir=%#x", instance, iir);
    return false;
}

/* Returns whether any of it was for something this driver has. */
static bool gt_irq_handler(struct xe_device *xe, u32 master_ctl)
{
    u32 identity[32];
    unsigned int bank, bit;
    bool ours = false;

    for (bank = 0; bank < 2; bank++) {
        u32 intr_dw;

        if (!(master_ctl & GT_DW_IRQ(bank)))
            continue;

        intr_dw = xe_mmio_read32(xe, GT_INTR_DW(bank));
        xe->irq.last_dw[bank] = intr_dw;
        for (bit = 0; bit < 32; bit++)
            if (intr_dw & BIT(bit))
                identity[bit] = gt_engine_identity(xe, bank, bit);
        xe_mmio_write32(xe, GT_INTR_DW(bank), intr_dw);

        for (bit = 0; bit < 32; bit++) {
            struct xe_hw_engine *hwe;
            u16 instance, intr_vec;
            u32 class;

            if (!(intr_dw & BIT(bit)) || !identity[bit])
                continue;
            class = INTR_ENGINE_CLASS(identity[bit]);
            instance = (u16)INTR_ENGINE_INSTANCE(identity[bit]);
            intr_vec = (u16)INTR_ENGINE_INTR(identity[bit]);

            hwe = xe_gt_hw_engine(xe, (enum xe_engine_class)class, instance);
            if (hwe) {
                xe_hw_engine_handle_irq(xe, hwe, intr_vec);
                ours = true;
                continue;
            }
            if (class == XE_ENGINE_CLASS_OTHER) {
                ours |= gt_other_irq_handler(xe, instance, intr_vec);
            } else if (xe->irq.unknown++ < 3) {
                xe_err(xe, "interrupt of an engine this card does not have: class %u instance %u, vector %#x", class,
                       instance, intr_vec);
            }
        }
    }
    return ours;
}

/*
 * dg1_irq_handler, after its look at irq.enabled: the top-level handler for platforms with a "master tile"
 * interrupt register, which is consulted before the "graphics master" one.
 */
static int dg1_irq_service(struct xe_device *xe)
{
    struct xe_irq *irq = &xe->irq;
    u32 master_tile_ctl, master_ctl;
    bool ours = false;

    master_tile_ctl = dg1_intr_disable(xe);
    if (!master_tile_ctl) {
        dg1_intr_enable(xe, false);
        return IRQ_NONE;
    }

    if (master_tile_ctl & DG1_MSTR_TILE(0)) {
        master_ctl = xe_mmio_read32(xe, GFX_MSTR_IRQ);

        /*
         * We might be in irq handler just when PCIe DPC is initiated and all MMIO reads will be returned with all
         * 1's. Ignore this irq as device is inaccessible.
         */
        if (master_ctl == ~0u) {
            irq->lost_device = true;
            irq->enabled = false;
            xe_os_device_lost(xe->os, "interrupt handler");
            return IRQ_NOT_OURS;
        }

        xe_mmio_write32(xe, GFX_MSTR_IRQ, master_ctl);
        irq->last_master = master_ctl;

        ours = gt_irq_handler(xe, master_ctl);

        if (master_ctl & DISPLAY_IRQ)
            ours |= xe_display_irq_handle(xe);

        gu_misc_irq_ack(xe, master_ctl);
        if (master_ctl & ~(GT_DW_IRQ(0) | GT_DW_IRQ(1) | (xe->display.irq_enabled ? DISPLAY_IRQ : 0u))) {
            irq->foreign++;
            irq->last_foreign = master_ctl & ~(GT_DW_IRQ(0) | GT_DW_IRQ(1) |
                                               (xe->display.irq_enabled ? DISPLAY_IRQ : 0u));
        }
    }

    dg1_intr_enable(xe, false);
    if (ours)
        irq->idle_run = 0;
    return ours ? IRQ_OURS : IRQ_NOT_OURS;
}

/* Too many interrupts that are nobody's here: the card's interrupt is given up, and every wait polls again. */
static void irq_storm_off(struct xe_device *xe)
{
    struct xe_irq *irq = &xe->irq;

    irq->storm = true;
    irq->enabled = false;
    irq->guc_enabled = irq->hwe_enabled = false;
    xe_irq_reset(xe);
    xe_os_irq_disable(xe->os);
    xe_err(xe, "%u interrupts in a row with nothing in them for this driver (master control %#x, not the GT's: "
           "%#x): the card's interrupt is switched off, waits poll from here on", irq->idle_run, irq->last_master,
           irq->last_foreign);
    /* whoever sleeps looks for itself from now on */
    xe_irq_wake(xe);
}

/*
 * The handler the OS layer calls, on a thread, with the core held (os/xe_os.h). It never waits: what it finds is
 * handled at once, and those who wait are woken.
 */
void xe_irq_handler(void *arg)
{
    struct xe_device *xe = arg;
    struct xe_irq *irq = &xe->irq;

    if (!irq->enabled) {
        /* Linux: IRQ_NONE. One that was on its way when the driver switched them off: the card is not touched. */
        irq->while_disabled++;
        return;
    }

    switch (dg1_irq_service(xe)) {
    case IRQ_OURS:
        irq->handled++;
        return;
    case IRQ_NONE:
        irq->none++;
        break;
    default:
        break;
    }
    irq->runs_empty++;
    if (irq->enabled && ++irq->idle_run >= XE_IRQ_STORM_LIMIT)
        irq_storm_off(xe);
}

/* --- install, uninstall ------------------------------------------------------------------------------------- */

static void xe_irq_postinstall(struct xe_device *xe)
{
    xe_display_irq_postinstall(xe);
    dg1_intr_enable(xe, true);
}

/*
 * Takes the card's interrupt. Every source is masked first, so that the first interrupt can only be one this driver
 * unmasks later (xe_guc_enable_irq, xe_irq_enable_hwe). XE_ENODEV when the OS has none to give.
 */
int xe_irq_install(struct xe_device *xe)
{
    struct xe_irq *irq = &xe->irq;
    int err;

    if (irq->installed)
        return 0;
    memset(irq, 0, sizeof(*irq));
    irq->found_tile = xe_mmio_read32(xe, DG1_MSTR_TILE_INTR);
    irq->found_master = xe_mmio_read32(xe, GFX_MSTR_IRQ);
    /* (GT_INTR_DW is not read here: a read with something pending holds the register until it is serviced) */
    irq->found_render_enable = xe_mmio_read32(xe, RENDER_COPY_INTR_ENABLE);
    irq->found_render_mask = xe_mmio_read32(xe, RCS0_RSVD_INTR_MASK);
    irq->found_guc_enable = xe_mmio_read32(xe, GUC_SG_INTR_ENABLE);
    irq->found_guc_mask = xe_mmio_read32(xe, GUC_SG_INTR_MASK);

    xe_irq_reset(xe);

    err = xe_os_irq_install(xe->os, xe_irq_handler, xe);
    if (err)
        return err;
    irq->installed = true;

    irq->enabled = true;
    xe_os_irq_enable(xe->os);

    xe_irq_postinstall(xe);
    return 0;
}

/* irq_uninstall: no interrupt of the card's can arrive after this, and the handler is not called again. */
void xe_irq_uninstall(struct xe_device *xe)
{
    struct xe_irq *irq = &xe->irq;

    if (!irq->installed)
        return;
    irq->enabled = false;
    irq->guc_enabled = irq->hwe_enabled = false;
    xe_irq_reset(xe);
    xe_os_irq_disable(xe->os);
    xe_os_irq_uninstall(xe->os);
    irq->installed = false;
}

/*
 * xe_irq_suspend: no new interrupts, and the sources off, with the handler kept. For when the GT has been reset
 * under everybody (the device is wedged): what is left to do is done by polling.
 */
void xe_irq_suspend(struct xe_device *xe)
{
    struct xe_irq *irq = &xe->irq;

    if (!irq->installed || !irq->enabled)
        return;
    irq->enabled = false;
    irq->guc_enabled = irq->hwe_enabled = false;
    xe_os_irq_disable(xe->os);
    xe_irq_reset(xe);
}

/*
 * xe_irq_resume: after a sleep, the card's sources are as a power cycle leaves them. Everything masked and cleared,
 * the event source and the master enabled again, and what had been unmasked before the sleep unmasked again: the
 * GuC's message, the engines' user interrupt. Not after a storm took the interrupt away: that stays as it was.
 */
void xe_irq_resume(struct xe_device *xe, bool guc, bool hwe)
{
    struct xe_irq *irq = &xe->irq;

    if (!irq->installed || irq->storm)
        return;
    xe_irq_reset(xe);
    irq->enabled = true;
    xe_os_irq_enable(xe->os);
    xe_irq_postinstall(xe);
    if (guc) {
        if (!xe->opt.irq_no_guc)
            xe_guc_enable_irq(xe);
        irq->guc_enabled = true;
    }
    if (hwe) {
        if (!xe->opt.irq_no_engine)
            xe_irq_enable_hwe(xe);
        irq->hwe_enabled = true;
    }
}

/* --- waiting ------------------------------------------------------------------------------------------------ */

/*
 * The one place a caller in the core lets the handler run. Sleeps until an interrupt has been handled that woke
 * the waiters (0), or until the time is up (XE_ETIMEDOUT). Either way the caller looks at what it waits for again.
 */
int xe_irq_wait(struct xe_device *xe, u32 timeout_us)
{
    xe->irq.sleeps++;
    if (!xe_os_irq_wait(xe->os, timeout_us)) {
        xe->irq.woken++;
        return 0;
    }
    xe->irq.timeouts++;
    return -XE_ETIMEDOUT;
}

/*
 * A sleep was ended by the clock, not by an interrupt. That is the normal end of a wait for something that takes
 * long; it is also what a lost interrupt looks like. So the sleeper looks for itself, the way a polling wait does:
 *   - at the interrupt registers. Something of the GT's pending there means the card raised its interrupt and the
 *     message never arrived (or is only now on its way): it is handled here, and counted as polled.
 *   - at the GuC's ring and at the jobs of the clients' contexts. Something there with nothing pending in the
 *     registers was never announced at all: counted as missed.
 * Returns which of the two it was, if either.
 */
int xe_irq_clock_look(struct xe_device *xe)
{
    struct xe_irq *irq = &xe->irq;
    const u32 g2h_before = xe->guc.ct.g2h_received;
    struct xe_hw_engine *hwe;
    unsigned int id;
    u32 finished = 0;

    if (!xe_irq_enabled(xe))
        return XE_IRQ_LOOK_NOTHING;
    if (dg1_irq_service(xe) == IRQ_OURS) {
        irq->polled++;
        return XE_IRQ_LOOK_PENDING;
    }
    if (!irq->enabled)
        return XE_IRQ_LOOK_NOTHING;
    if (irq->guc_enabled && xe_guc_ct_enabled(xe)) {
        const int ret = xe_guc_ct_receive(xe);

        if (ret < 0 && !xe->guc.ct.irq_error)
            xe->guc.ct.irq_error = ret;
    }
    if (irq->hwe_enabled) {
        for_each_hw_engine(hwe, xe, id)
            finished += xe_hw_fence_irq_run(xe, hwe);
    }
    if (xe->guc.ct.g2h_received != g2h_before || finished) {
        irq->missed++;
        xe_irq_wake(xe);
        return XE_IRQ_LOOK_UNANNOUNCED;
    }
    return XE_IRQ_LOOK_NOTHING;
}

/*
 * A wait found what it waited for after a look by the clock that had found nothing: a job of the driver's own, whose
 * end only the waiter can see. Either its interrupt is pending after all (it arrived in the instant between the two
 * looks), or it was never announced.
 */
void xe_irq_note_unannounced(struct xe_device *xe)
{
    if (!xe_irq_enabled(xe))
        return;
    if (dg1_irq_service(xe) == IRQ_OURS)
        xe->irq.polled++;
    else
        xe->irq.missed++;
}

/*
 * What the OS layer reports after a client's thread slept because its call had answered XE_EAGAIN: woken by an
 * interrupt, or by the clock (and then somebody has to look).
 */
void xe_irq_client_waited(struct xe_device *xe, bool woken)
{
    xe->irq.sleeps++;
    if (woken) {
        xe->irq.woken++;
        return;
    }
    xe->irq.timeouts++;
    xe_irq_clock_look(xe);
}

void xe_irq_log_state(struct xe_device *xe, const char *why)
{
    const struct xe_irq *irq = &xe->irq;

    xe_info(xe, "interrupts (%s): %s%s%s%s; handled %u, empty %u, while off %u; GuC %u, rcs0 %u, bcs0 %u, unknown %u, "
            "not the GT's %u (last %#x); sleeps %u: woken %u, by the clock %u; found by the clock: pending %u, "
            "unannounced %u; master tile %#x, master %#x, render/copy enable %#x, masks %#x %#x, GuC enable %#x mask "
            "%#x", why, irq->installed ? (irq->enabled ? "on" : "installed, off") : "not installed",
            irq->guc_enabled ? ", GuC" : "", irq->hwe_enabled ? ", engines" : "", irq->storm ? ", STORM" : "",
            irq->handled, irq->none, irq->while_disabled, irq->guc, xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_user,
            xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_user, irq->unknown, irq->foreign, irq->last_foreign, irq->sleeps,
            irq->woken, irq->timeouts, irq->polled, irq->missed, xe_mmio_read32(xe, DG1_MSTR_TILE_INTR),
            xe_mmio_read32(xe, GFX_MSTR_IRQ), xe_mmio_read32(xe, RENDER_COPY_INTR_ENABLE), xe_mmio_read32(xe, RCS0_RSVD_INTR_MASK),
            xe_mmio_read32(xe, BCS_RSVD_INTR_MASK), xe_mmio_read32(xe, GUC_SG_INTR_ENABLE),
            xe_mmio_read32(xe, GUC_SG_INTR_MASK));
}
