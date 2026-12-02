// SPDX-License-Identifier: MIT
/*
 * The DDC pins of a port, through the card's I2C controller (GMBUS): what an HDMI monitor says about itself (its
 * EDID at 0x50, behind the segment pointer at 0x30) and its status registers (SCDC, at 0x54). DisplayPort has its
 * own way to the same EDID (the AUX channel, xe_dp.c); an HDMI port has only this one.
 *
 * Follows Linux v6.12 drivers/gpu/drm/i915/display/intel_gmbus.c (do_gmbus_xfer, gmbus_index_xfer,
 * gmbus_xfer_read_chunk, gmbus_xfer_write_chunk, gmbus_wait, gmbus_wait_idle, gmbus_pins_dg2) and
 * drivers/gpu/drm/drm_edid.c (drm_do_probe_ddc_edid). Copyright (c) Intel Corporation and the DRM authors, MIT.
 * No interrupt is taken: the status register is polled, as Linux does where it has none. No fallback to driving
 * the pins by hand when the controller times out (Linux has one; nothing here needed it).
 */
#include <string.h>
#include "xe_core.h"
#include "xe_display.h"

static inline u32 rd(struct xe_device *xe, u32 reg) { return xe_os_read32(xe->os, reg); }
static inline void wr(struct xe_device *xe, u32 reg, u32 v) { xe_os_write32(xe->os, reg, v); }

/* The pins a DG2 has (gmbus_pins_dg2): ports A to D, and TC1. */
bool xe_gmbus_pin_valid(unsigned int pin)
{
    return (pin >= 1 && pin <= 4) || pin == 9;
}

/* Until the status has one of `status`, or the target refused (no acknowledge): 0, -XE_ENXIO, -XE_ETIMEDOUT. */
static int gmbus_wait(struct xe_device *xe, u32 status)
{
    const u64 end = xe_os_time_us() + 50000;
    u32 v;

    for (;;) {
        const bool late = xe_os_time_us() >= end;

        v = rd(xe, XD_GMBUS2);
        if (v & XD_GMBUS_SATOER)
            return -XE_ENXIO;
        if (v & status)
            return 0;
        if (late)
            return -XE_ETIMEDOUT;
        xe_os_udelay(20);
    }
}

static int gmbus_wait_idle(struct xe_device *xe)
{
    const u64 end = xe_os_time_us() + 10000;

    for (;;) {
        const bool late = xe_os_time_us() >= end;

        if (!(rd(xe, XD_GMBUS2) & XD_GMBUS_ACTIVE))
            return 0;
        if (late)
            return -XE_ETIMEDOUT;
        xe_os_udelay(20);
    }
}

struct gmbus_msg {
    u8 addr;
    bool read;
    u8 *buf;
    u16 len;                    /* 1 to 256 */
};

static int read_chunk(struct xe_device *xe, const struct gmbus_msg *m, u32 index)
{
    u8 *buf = m->buf;
    unsigned int len = m->len;
    int ret;

    wr(xe, XD_GMBUS1, index | XD_GMBUS_CYCLE_WAIT | XD_GMBUS_BYTE_COUNT(len) | XD_GMBUS_ADDR(m->addr) |
       XD_GMBUS_READ | XD_GMBUS_SW_RDY);
    while (len) {
        unsigned int loop = 0;
        u32 val;

        ret = gmbus_wait(xe, XD_GMBUS_HW_RDY);
        if (ret)
            return ret;
        val = rd(xe, XD_GMBUS3);
        do {
            *buf++ = (u8)val;
            val >>= 8;
        } while (--len && ++loop < 4);
    }
    return 0;
}

static int write_chunk(struct xe_device *xe, const struct gmbus_msg *m, u32 index)
{
    const u8 *buf = m->buf;
    unsigned int len = m->len, loop = 0;
    u32 val = 0;
    int ret;

    while (len && loop < 4) {
        val |= (u32)*buf++ << (8 * loop++);
        len--;
    }
    wr(xe, XD_GMBUS3, val);
    wr(xe, XD_GMBUS1, index | XD_GMBUS_CYCLE_WAIT | XD_GMBUS_BYTE_COUNT(m->len) | XD_GMBUS_ADDR(m->addr) |
       XD_GMBUS_SW_RDY);
    while (len) {
        val = 0;
        loop = 0;
        do {
            val |= (u32)*buf++ << (8 * loop);
        } while (--len && ++loop < 4);
        wr(xe, XD_GMBUS3, val);
        ret = gmbus_wait(xe, XD_GMBUS_HW_RDY);
        if (ret)
            return ret;
    }
    return 0;
}

/* A write of one byte to an address followed by a read from it: the controller's indexed cycle does both. */
static bool is_index(const struct gmbus_msg *msgs, unsigned int i, unsigned int num)
{
    return i + 1 < num && msgs[i].addr == msgs[i + 1].addr && !msgs[i].read && msgs[i].len == 1 &&
           msgs[i + 1].len > 0;
}

/* The messages as one transfer on the pins `pin`, ended by a stop: 0, or a negative error (do_gmbus_xfer). */
static int gmbus_xfer(struct xe_device *xe, unsigned int pin, const struct gmbus_msg *msgs, unsigned int num)
{
    struct xe_display *d = &xe->display;
    const u32 reg0 = XD_GMBUS_RATE_100KHZ | pin;
    unsigned int i, inc, tries = 0;
    int ret = 0;

    if (!xe_gmbus_pin_valid(pin))
        return -XE_EINVAL;
    d->gmbus_transfers++;
    for (i = 0; i < num; i++)
        if (!msgs[i].len || msgs[i].len > 256)
            return -XE_EINVAL;
retry:
    wr(xe, XD_GMBUS4, 0);
    wr(xe, XD_GMBUS0, reg0);
    for (i = 0; i < num; i += inc) {
        inc = 1;
        if (is_index(msgs, i, num)) {
            const u32 index = XD_GMBUS_CYCLE_INDEX | XD_GMBUS_INDEX(msgs[i].buf[0]);

            ret = msgs[i + 1].read ? read_chunk(xe, &msgs[i + 1], index) : write_chunk(xe, &msgs[i + 1], index);
            inc = 2;
        } else {
            ret = msgs[i].read ? read_chunk(xe, &msgs[i], 0) : write_chunk(xe, &msgs[i], 0);
        }
        if (!ret)
            ret = gmbus_wait(xe, XD_GMBUS_HW_WAIT_PHASE);
        if (ret == -XE_ETIMEDOUT)
            goto timeout;
        if (ret)
            goto nak;
    }
    /* the controller cannot stop on its first cycle: the stop is a cycle of its own, always */
    wr(xe, XD_GMBUS1, XD_GMBUS_CYCLE_STOP | XD_GMBUS_SW_RDY);
    if (gmbus_wait_idle(xe)) {
        d->gmbus_timeouts++;
        ret = -XE_ETIMEDOUT;
    }
    wr(xe, XD_GMBUS0, 0);
    return ret;

nak:
    /* idle first: a refusal cleared while the bus is still active leaves it active for the next transfer */
    d->gmbus_naks++;
    ret = -XE_ENXIO;
    if (gmbus_wait_idle(xe)) {
        d->gmbus_timeouts++;
        ret = -XE_ETIMEDOUT;
    }
    wr(xe, XD_GMBUS1, XD_GMBUS_SW_CLR_INT);
    wr(xe, XD_GMBUS1, 0);
    wr(xe, XD_GMBUS0, 0);
    /* a passive adapter sometimes refuses the first look: once more (Linux does the same) */
    if (ret == -XE_ENXIO && i == 0 && tries++ == 0)
        goto retry;
    return ret;

timeout:
    /* (Linux goes on by driving the pins by hand; this driver leaves the controller clean for the next transfer) */
    d->gmbus_timeouts++;
    wr(xe, XD_GMBUS1, XD_GMBUS_SW_CLR_INT);
    wr(xe, XD_GMBUS1, 0);
    wr(xe, XD_GMBUS0, 0);
    return -XE_ETIMEDOUT;
}

/* `len` bytes from register `index` of the I2C target at `addr` (7 bits) on the pins `pin`. */
int xe_gmbus_read(struct xe_device *xe, unsigned int pin, u8 addr, u8 index, u8 *buf, unsigned int len)
{
    struct gmbus_msg msgs[2] = {
        { .addr = addr, .read = false, .buf = &index, .len = 1 },
        { .addr = addr, .read = true, .buf = buf, .len = (u16)len },
    };

    if (!len || len > 256)
        return -XE_EINVAL;
    return gmbus_xfer(xe, pin, msgs, 2);
}

/* `len` bytes (1 to 4) to the I2C target at `addr`: for a register, its number first, then its value. */
int xe_gmbus_write(struct xe_device *xe, unsigned int pin, u8 addr, const u8 *buf, unsigned int len)
{
    u8 copy[4];
    struct gmbus_msg msg = { .addr = addr, .read = false, .buf = copy, .len = (u16)len };

    if (!len || len > sizeof(copy))
        return -XE_EINVAL;
    memcpy(copy, buf, len);
    return gmbus_xfer(xe, pin, &msg, 1);
}

/*
 * An HDMI 2.0 monitor's TMDS configuration (SCDC register 0x20: bit 0 scrambling, bit 1 the TMDS bit clock ratio
 * 1/40), read, changed and written back where it differs (drm_scdc_helper.c: drm_scdc_set_scrambling,
 * drm_scdc_set_high_tmds_clock_ratio).
 */
int xe_scdc_tmds_config(struct xe_device *xe, unsigned int pin, bool scrambling, bool high_ratio)
{
    u8 cfg = 0, want, w[2];
    int ret;

    ret = xe_gmbus_read(xe, pin, XE_SCDC_ADDR, 0x20, &cfg, 1);
    if (ret)
        return ret;
    want = (u8)((cfg & ~0x3u) | (scrambling ? 0x1 : 0) | (high_ratio ? 0x2 : 0));
    if (want == cfg)
        return 0;
    w[0] = 0x20;
    w[1] = want;
    return xe_gmbus_write(xe, pin, XE_SCDC_ADDR, w, 2);
}

/* One block of EDID, behind the segment pointer for the blocks past the first two (drm_do_probe_ddc_edid: five
 * tries, none more once nothing answers at all). */
static int ddc_read_block(struct xe_device *xe, unsigned int pin, unsigned int block, u8 *out)
{
    u8 segment = (u8)(block >> 1), offset = (u8)((block & 1) * XE_EDID_BLOCK);
    struct gmbus_msg msgs[3] = {
        { .addr = XE_DDC_SEGMENT_ADDR, .read = false, .buf = &segment, .len = 1 },
        { .addr = XE_DDC_ADDR, .read = false, .buf = &offset, .len = 1 },
        { .addr = XE_DDC_ADDR, .read = true, .buf = out, .len = XE_EDID_BLOCK },
    };
    const unsigned int skip = segment ? 0 : 1;
    unsigned int tries;
    int ret = -XE_EIO;

    for (tries = 0; tries < 5; tries++) {
        ret = gmbus_xfer(xe, pin, msgs + skip, 3 - skip);
        if (!ret || ret == -XE_ENXIO)
            break;
    }
    return ret;
}

/* The EDID of the monitor on the DDC pins `pin`: as xe_dp_read_edid does over an AUX channel. */
int xe_gmbus_read_edid(struct xe_device *xe, unsigned int pin, u8 *edid, u32 max, u32 *len)
{
    *len = 0;
    if (!xe_gmbus_pin_valid(pin))
        return -XE_EINVAL;
    return xe_dp_edid_assemble(xe, ddc_read_block, pin, edid, max, len);
}
