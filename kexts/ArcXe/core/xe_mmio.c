// SPDX-License-Identifier: MIT
/*
 * Register helpers. Ported from Linux v6.12 drivers/gpu/drm/xe/xe_mmio.c (Copyright (c) 2021-2023 Intel
 * Corporation): xe_mmio_rmw32, xe_mmio_read64_2x32, xe_mmio_wait32, xe_mmio_wait32_not, xe_mmio_write32_and_verify.
 */
#include "xe_core.h"

u32 xe_mmio_rmw32(struct xe_device *xe, struct xe_reg reg, u32 clr, u32 set)
{
    u32 old = xe_mmio_read32(xe, reg);

    xe_mmio_write32(xe, reg, (old & ~clr) | set);
    return old;
}

/*
 * The hardware only supports register reads of 32 bits or less, so a 64-bit register is read as two halves, and
 * read again while the upper half is still changing.
 */
u64 xe_mmio_read64_2x32(struct xe_device *xe, struct xe_reg reg)
{
    struct xe_reg reg_udw = { .addr = reg.addr + 0x4 };
    u32 ldw = 0, udw = 0, oldudw, retries;

    oldudw = xe_mmio_read32(xe, reg_udw);
    for (retries = 5; retries; --retries) {
        ldw = xe_mmio_read32(xe, reg);
        udw = xe_mmio_read32(xe, reg_udw);
        if (udw == oldudw)
            break;
        oldudw = udw;
    }
    return (u64)udw << 32 | ldw;
}

int xe_mmio_write32_and_verify(struct xe_device *xe, struct xe_reg reg, u32 val, u32 mask, u32 eval)
{
    xe_mmio_write32(xe, reg, val);
    return (xe_mmio_read32(xe, reg) & mask) != eval ? -XE_EINVAL : 0;
}

/* Polls with a doubling pause until (reg & mask) == val (or != val for want_equal false), or the time is up. */
static int mmio_wait32(struct xe_device *xe, struct xe_reg reg, u32 mask, u32 val, u32 timeout_us, u32 *out,
                       bool atomic, bool want_equal)
{
    const u64 end = xe_os_time_us() + timeout_us;
    u32 wait = 10;
    u32 read;
    int ret = -XE_ETIMEDOUT;

    for (;;) {
        u64 now;

        read = xe_mmio_read32(xe, reg);
        if (((read & mask) == val) == want_equal) {
            ret = 0;
            break;
        }
        now = xe_os_time_us();
        if (now >= end)
            break;
        if (wait > end - now)
            wait = (u32)(end - now);
        if (atomic)
            xe_os_udelay(wait);
        else
            xe_os_usleep(wait);
        if (wait < 20000)
            wait <<= 1;
    }
    if (ret) {
        /* one last look, in case the thread was held up for longer than the pause it asked for */
        read = xe_mmio_read32(xe, reg);
        if (((read & mask) == val) == want_equal)
            ret = 0;
    }
    if (out)
        *out = read;
    return ret;
}

int xe_mmio_wait32(struct xe_device *xe, struct xe_reg reg, u32 mask, u32 val, u32 timeout_us, u32 *out, bool atomic)
{
    return mmio_wait32(xe, reg, mask, val, timeout_us, out, atomic, true);
}

int xe_mmio_wait32_not(struct xe_device *xe, struct xe_reg reg, u32 mask, u32 val, u32 timeout_us, u32 *out,
                       bool atomic)
{
    return mmio_wait32(xe, reg, mask, val, timeout_us, out, atomic, false);
}
