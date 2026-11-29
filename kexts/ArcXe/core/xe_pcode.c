// SPDX-License-Identifier: MIT
/*
 * The two things a discrete card's own firmware must finish before a driver may use it: the power controller
 * (pcode) reports its start-up complete, and video memory is trained. Ported from Linux v6.12
 * drivers/gpu/drm/xe/xe_pcode.c (__pcode_mailbox_rw, pcode_try_request, xe_pcode_ready) and xe_device.c
 * (wait_for_lmem_ready), Copyright (c) 2022-2023 Intel Corporation.
 */
#include "xe_core.h"
#include "xe_pcode_api.h"

static int pcode_mailbox_rw(struct xe_device *xe, u32 mbox, u32 *data0, u32 timeout_ms)
{
    u32 err;
    int ret;

    if (xe_mmio_read32(xe, PCODE_MAILBOX) & PCODE_READY)
        return -XE_EBUSY;

    xe_mmio_write32(xe, PCODE_DATA0, *data0);
    xe_mmio_write32(xe, PCODE_DATA1, 0);
    xe_mmio_write32(xe, PCODE_MAILBOX, PCODE_READY | mbox);

    ret = xe_mmio_wait32(xe, PCODE_MAILBOX, PCODE_READY, 0, timeout_ms * 1000, NULL, false);
    if (ret)
        return ret;

    *data0 = xe_mmio_read32(xe, PCODE_DATA0);
    err = xe_mmio_read32(xe, PCODE_MAILBOX) & PCODE_ERROR_MASK;
    return err ? -XE_EPROTO : 0;
}

/* One read through the mailbox: *val goes in as the request's data and comes back as the answer. */
int xe_pcode_read(struct xe_device *xe, u32 mbox, u32 *val)
{
    return pcode_mailbox_rw(xe, mbox, val, 1);
}

int xe_pcode_ready(struct xe_device *xe, u32 timeout_us)
{
    const u64 end = xe_os_time_us() + timeout_us;
    u32 wait = 10;

    xe_os_checkpoint(xe->os, "pcode: status request through the mailbox");
    for (;;) {
        u32 request = DGFX_GET_INIT_STATUS;
        int status = pcode_mailbox_rw(xe, DGFX_PCODE_STATUS, &request, 1);

        xe->pcode_status = request;
        if (!status && (request & DGFX_INIT_STATUS_COMPLETE) == DGFX_INIT_STATUS_COMPLETE)
            return 0;
        if (xe_os_time_us() >= end) {
            xe_err(xe, "pcode did not report its start-up complete: last status %d, data %#x", status, request);
            return -XE_ETIMEDOUT;
        }
        xe_os_usleep(wait);
        if (wait < 50000)
            wait <<= 1;
    }
}

/*
 * The boot firmware initialises video memory and checks its health. If training failed the power controller keeps
 * the GT powered down and nothing past this point can work.
 */
int xe_wait_for_lmem_ready(struct xe_device *xe, u32 timeout_us)
{
    const u64 end = xe_os_time_us() + timeout_us;

    for (;;) {
        xe->gu_cntl = xe_mmio_read32(xe, GU_CNTL);
        if (xe->gu_cntl & LMEM_INIT)
            return 0;
        if (xe_os_time_us() >= end) {
            xe_err(xe, "video memory was not initialised by the card's firmware: GU_CNTL = %#x", xe->gu_cntl);
            return -XE_ETIMEDOUT;
        }
        xe_os_usleep(20000);
    }
}
