// SPDX-License-Identifier: MIT
/*
 * Force wake: the GT's power wells sleep on their own, and their registers read as garbage until a well is asked
 * to stay awake and acknowledges. Ported from Linux v6.12 drivers/gpu/drm/xe/xe_force_wake.c (Copyright (c) 2022
 * Intel Corporation).
 *
 * Not locked: bring-up runs on one thread. The submission path will need the lock Linux has here.
 */
#include "xe_core.h"

#define XE_FORCE_WAKE_ACK_TIMEOUT_MS 50

#define FW_VAL  ((u32)FORCEWAKE_MT(FORCEWAKE_KERNEL))
#define FW_MASK ((u32)FORCEWAKE_MT_MASK(FORCEWAKE_KERNEL))

void xe_force_wake_init(struct xe_device *xe)
{
    xe->fw[XE_FW_GT].reg_ctl = FORCEWAKE_GT.addr;
    xe->fw[XE_FW_GT].reg_ack = FORCEWAKE_ACK_GT.addr;
    xe->fw[XE_FW_GT].ref = 0;
    xe->fw[XE_FW_RENDER].reg_ctl = FORCEWAKE_RENDER.addr;
    xe->fw[XE_FW_RENDER].reg_ack = FORCEWAKE_ACK_RENDER.addr;
    xe->fw[XE_FW_RENDER].ref = 0;
}

/*
 * xe_force_wake_init_engines: the media engines are each in a power well of their own. A well is known here only
 * if its engine is one the card has. Nothing wakes them before level 8, which needs the decoders' wells for one
 * of the GT's workarounds.
 */
void xe_force_wake_init_engines(struct xe_device *xe)
{
    unsigned int i, j;

    for (i = XE_HW_ENGINE_VCS0, j = 0; i <= XE_HW_ENGINE_VCS7; ++i, ++j) {
        struct xe_fw_domain *d = &xe->fw[XE_FW_MEDIA_VDBOX0 + j];

        d->reg_ctl = (xe->gt.engine_mask & BIT_ULL(i)) ? FORCEWAKE_MEDIA_VDBOX(j).addr : 0;
        d->reg_ack = d->reg_ctl ? FORCEWAKE_ACK_MEDIA_VDBOX(j).addr : 0;
    }
    for (i = XE_HW_ENGINE_VECS0, j = 0; i <= XE_HW_ENGINE_VECS3; ++i, ++j) {
        struct xe_fw_domain *d = &xe->fw[XE_FW_MEDIA_VEBOX0 + j];

        d->reg_ctl = (xe->gt.engine_mask & BIT_ULL(i)) ? FORCEWAKE_MEDIA_VEBOX(j).addr : 0;
        d->reg_ack = d->reg_ctl ? FORCEWAKE_ACK_MEDIA_VEBOX(j).addr : 0;
    }
}

static void domain_ctl(struct xe_device *xe, struct xe_fw_domain *d, bool wake)
{
    xe_os_write32(xe->os, d->reg_ctl, FW_MASK | (wake ? FW_VAL : 0));
}

static int domain_wait(struct xe_device *xe, struct xe_fw_domain *d, enum xe_fw_domain_id id, bool wake)
{
    const struct xe_reg ack = { .addr = d->reg_ack };
    u32 value = 0;
    int ret;

    const u32 timeout_ms = xe->opt.fw_timeout_ms ? xe->opt.fw_timeout_ms : XE_FORCE_WAKE_ACK_TIMEOUT_MS;

    ret = xe_mmio_wait32(xe, ack, FW_VAL, wake ? FW_VAL : 0, timeout_ms * 1000, &value, true);
    if (ret)
        xe_err(xe, "force wake domain %d did not acknowledge %s: reg[%#x] = %#x", id, wake ? "wake" : "sleep",
               d->reg_ack, value);
    if (value == ~0u) {
        /* What else still answers tells a dead GT from a card that is gone from the bus. */
        xe_err(xe, "force wake domain %d reads 0xFFFFFFFF: GU_CNTL %#x, PCODE_MAILBOX %#x, control reg[%#x] %#x",
               id, xe_mmio_read32(xe, GU_CNTL), xe_os_read32(xe->os, 0x138124), d->reg_ctl,
               xe_os_read32(xe->os, d->reg_ctl));
        xe_os_device_lost(xe->os, wake ? "force wake acknowledge (wake)" : "force wake acknowledge (sleep)");
        ret = -XE_EIO;
    }
    return ret;
}

int xe_force_wake_get(struct xe_device *xe, enum xe_fw_domain_id id)
{
    struct xe_fw_domain *d = &xe->fw[id];
    int ret;

    if (!d->reg_ctl)
        return -XE_ENODEV;      /* a well the card does not have, or one nobody initialised */
    if (d->ref++)
        return 0;
    domain_ctl(xe, d, true);
    ret = domain_wait(xe, d, id, true);
    if (ret) {
        /* leave the well as it was found, and the count matching it */
        domain_ctl(xe, d, false);
        d->ref--;
    }
    return ret;
}

int xe_force_wake_put(struct xe_device *xe, enum xe_fw_domain_id id)
{
    struct xe_fw_domain *d = &xe->fw[id];

    if (!d->ref)
        return -XE_EINVAL;
    if (--d->ref)
        return 0;
    domain_ctl(xe, d, false);
    return domain_wait(xe, d, id, false);
}

/*
 * Every well the card has (Linux: XE_FORCEWAKE_ALL). If one does not wake, those that did are let go again.
 * *media_wells counts the media wells among them.
 */
int xe_force_wake_get_all(struct xe_device *xe, u32 *media_wells)
{
    unsigned int id;
    u32 media = 0;
    int ret = 0;

    for (id = 0; id < XE_FW_DOMAIN_COUNT; id++) {
        if (!xe->fw[id].reg_ctl)
            continue;
        ret = xe_force_wake_get(xe, (enum xe_fw_domain_id)id);
        if (ret)
            break;
        if (id >= XE_FW_MEDIA_VDBOX0)
            media++;
    }
    if (ret) {
        while (id--)
            if (xe->fw[id].reg_ctl)
                xe_force_wake_put(xe, (enum xe_fw_domain_id)id);
    }
    if (media_wells)
        *media_wells = ret ? 0 : media;
    return ret;
}

void xe_force_wake_put_all(struct xe_device *xe)
{
    unsigned int id = XE_FW_DOMAIN_COUNT;

    while (id--)
        if (xe->fw[id].reg_ctl && xe->fw[id].ref)
            xe_force_wake_put(xe, (enum xe_fw_domain_id)id);
}

/*
 * After a sleep the card has come back with every well asleep and nobody asking for it; the counts are what the
 * driver still holds. Each well somebody holds is asked for again, with nothing counted twice. (Linux has nothing of
 * the kind: its references are all let go of before it suspends.)
 */
int xe_force_wake_restore(struct xe_device *xe)
{
    unsigned int id;
    int ret = 0;

    for (id = 0; id < XE_FW_DOMAIN_COUNT; id++) {
        struct xe_fw_domain *d = &xe->fw[id];
        int err;

        if (!d->reg_ctl || !d->ref)
            continue;
        domain_ctl(xe, d, true);
        err = domain_wait(xe, d, (enum xe_fw_domain_id)id, true);
        if (err && !ret)
            ret = err;
    }
    return ret;
}
