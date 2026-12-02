// SPDX-License-Identifier: MIT
/*
 * DisplayPort on a DG2 port: the AUX channel, what the receiver says it can do, its EDID, the port's PLL in the
 * Synopsys PHY, and link training.
 *
 * Follows Linux v6.12:
 *   drivers/gpu/drm/i915/display/intel_dp_aux.c            intel_dp_aux_xfer, skl_get_aux_send_ctl,
 *                                                           intel_dp_aux_wait_done, intel_dp_aux_pack/unpack
 *   drivers/gpu/drm/display/drm_dp_helper.c                 drm_dp_dpcd_access, drm_dp_i2c_do_msg (the retries on
 *                                                           a deferred or failed transaction),
 *                                                           drm_dp_read_dpcd_caps (the extended capabilities)
 *   drivers/gpu/drm/drm_edid.c                              drm_do_probe_ddc_edid (segment, offset, block)
 *   drivers/gpu/drm/i915/display/intel_snps_phy.c           dg2_dp_rbr_100 .. dg2_dp_hbr3_100, intel_mpllb_enable,
 *                                                           intel_mpllb_disable, intel_snps_phy_set_signal_levels
 *   drivers/gpu/drm/i915/display/intel_ddi_buf_trans.c      _dg2_snps_trans
 *   drivers/gpu/drm/i915/display/intel_ddi.c                intel_ddi_prepare_link_retrain, intel_ddi_set_link_train,
 *                                                           intel_ddi_set_idle_link_train, intel_wait_ddi_buf_active
 *   drivers/gpu/drm/i915/display/intel_dp_link_training.c   intel_dp_prepare_link_train,
 *                                                           intel_dp_link_training_clock_recovery,
 *                                                           intel_dp_link_training_channel_equalization,
 *                                                           intel_dp_get_adjust_train, intel_dp_stop_link_train
 * Copyright (c) Intel Corporation and the DRM authors, MIT. The protocol itself is VESA's DisplayPort 1.4a.
 *
 * Not here: 128b/132b (UHBR) links, link-training repeaters (LTTPRs are left in their transparent mode),
 * multi-stream, FEC and DSC, eDP's panel power sequencing and its own link rates.
 */
#include <string.h>
#include "xe_core.h"
#include "xe_display.h"

static inline u32 rd(struct xe_device *xe, u32 reg) { return xe_os_read32(xe->os, reg); }
static inline void wr(struct xe_device *xe, u32 reg, u32 v) { xe_os_write32(xe->os, reg, v); }
static inline void rmw(struct xe_device *xe, u32 reg, u32 clr, u32 set)
{
    wr(xe, reg, (rd(xe, reg) & ~clr) | set);
}

static int wait_reg(struct xe_device *xe, u32 reg, u32 mask, u32 want, u32 timeout_us, u32 *last)
{
    const u64 end = xe_os_time_us() + timeout_us;
    u32 v;

    for (;;) {
        const bool late = xe_os_time_us() >= end;

        v = rd(xe, reg);
        if ((v & mask) == want)
            break;
        if (late) {
            if (last)
                *last = v;
            return -XE_ETIMEDOUT;
        }
        xe_os_udelay(10);
    }
    if (last)
        *last = v;
    return 0;
}

/* --- the AUX channel -------------------------------------------------------------------------------------------- */
#define AUX_NATIVE_WRITE    0x8
#define AUX_NATIVE_READ     0x9
#define AUX_I2C_WRITE       0x0
#define AUX_I2C_READ        0x1
#define AUX_I2C_MOT         0x4         /* "middle of transaction": the I2C bus is not released afterwards */
#define AUX_REPLY_MASK      0x3
#define AUX_REPLY_ACK       0x0
#define AUX_REPLY_NACK      0x1
#define AUX_REPLY_DEFER     0x2
#define AUX_I2C_REPLY_MASK  0xc
#define AUX_I2C_REPLY_NACK  0x4
#define AUX_I2C_REPLY_DEFER 0x8
#define AUX_MAX_PAYLOAD     16
#define AUX_RETRIES         32

/* The data registers take a message four bytes to a register, first byte in the top bits. */
static u32 aux_pack(const u8 *src, int bytes)
{
    u32 v = 0;
    int i;

    if (bytes > 4)
        bytes = 4;
    for (i = 0; i < bytes; i++)
        v |= (u32)src[i] << ((3 - i) * 8);
    return v;
}

static void aux_unpack(u32 src, u8 *dst, int bytes)
{
    int i;

    if (bytes > 4)
        bytes = 4;
    for (i = 0; i < bytes; i++)
        dst[i] = (u8)(src >> ((3 - i) * 8));
}

/*
 * One transaction: `send_bytes` out, up to `recv_size` back. Returns the bytes received (the first is the reply
 * code), or -XE_ETIMEDOUT when nothing answered (nothing is plugged in, or it is asleep), -XE_EIO on a garbled
 * reply, -XE_EBUSY when the channel never became free. The channel's power well is the caller's business.
 */
static int aux_xfer(struct xe_device *xe, unsigned int ch, const u8 *send, int send_bytes, u8 *recv, int recv_size)
{
    const u32 ctl = XD_DP_AUX_CH_CTL(ch);
    /* the sync pulse counts are the ones Linux uses from Skylake on: 8 + 10 precharge and 32 */
    const u32 send_ctl = XD_AUX_SEND_BUSY | XD_AUX_DONE | XD_AUX_TIME_OUT_ERROR | XD_AUX_TIME_OUT_MAX |
                         XD_AUX_RECEIVE_ERROR | XD_AUX_MESSAGE_SIZE((u32)send_bytes) | XD_AUX_FW_SYNC_PULSE(18) |
                         XD_AUX_SYNC_PULSE(32);
    u32 status = 0;
    int try, i, recv_bytes;

    if (send_bytes > 20 || recv_size > 20)
        return -XE_E2BIG;
    xe->display.aux_transfers++;
    for (try = 0; try < 3; try++) {
        status = rd(xe, ctl);
        if (!(status & XD_AUX_SEND_BUSY))
            break;
        xe_os_usleep(1000);
    }
    if (try == 3) {
        xe_err(xe, "display: AUX channel %u is busy and stays busy (DP_AUX_CH_CTL %#x)", ch, status);
        return -XE_EBUSY;
    }

    /* The specification asks for at least three tries. */
    for (try = 0; try < 5; try++) {
        for (i = 0; i < send_bytes; i += 4)
            wr(xe, XD_DP_AUX_CH_DATA(ch, (u32)i >> 2), aux_pack(send + i, send_bytes - i));
        wr(xe, ctl, send_ctl);
        (void)wait_reg(xe, ctl, XD_AUX_SEND_BUSY, 0, 10000, &status);
        /* done, and any error, are cleared by writing them back */
        wr(xe, ctl, status | XD_AUX_DONE | XD_AUX_TIME_OUT_ERROR | XD_AUX_RECEIVE_ERROR);
        if (status & XD_AUX_SEND_BUSY)
            return -XE_EBUSY;
        if (status & XD_AUX_TIME_OUT_ERROR) {       /* the hardware's own time-out already was the 400 us pause */
            xe->display.aux_retries++;
            continue;
        }
        if (status & XD_AUX_RECEIVE_ERROR) {
            xe->display.aux_retries++;
            xe_os_usleep(400);
            continue;
        }
        if (status & XD_AUX_DONE)
            break;
    }
    if (status & XD_AUX_RECEIVE_ERROR)
        return -XE_EIO;
    if ((status & XD_AUX_TIME_OUT_ERROR) || !(status & XD_AUX_DONE))
        return -XE_ETIMEDOUT;

    recv_bytes = (int)((status & XD_AUX_MESSAGE_SIZE_MASK) >> 20);
    if (recv_bytes == 0 || recv_bytes > 20)
        return -XE_EBUSY;
    if (recv_bytes > recv_size)
        recv_bytes = recv_size;
    for (i = 0; i < recv_bytes; i += 4)
        aux_unpack(rd(xe, XD_DP_AUX_CH_DATA(ch, (u32)i >> 2)), recv + i, recv_bytes - i);
    return recv_bytes;
}

/* A read or write of the receiver's own registers (DPCD). Returns `len`, or a negative error. */
static int aux_native(struct xe_device *xe, unsigned int ch, u8 request, u32 addr, u8 *buf, unsigned int len)
{
    u8 tx[20], rx[20];
    int retry, ret = -XE_EIO;

    if (!len || len > AUX_MAX_PAYLOAD)
        return -XE_EINVAL;
    for (retry = 0; retry < AUX_RETRIES; retry++) {
        int txlen = 4;

        tx[0] = (u8)(((u32)request << 4) | ((addr >> 16) & 0xf));
        tx[1] = (u8)(addr >> 8);
        tx[2] = (u8)addr;
        tx[3] = (u8)(len - 1);
        if (request == AUX_NATIVE_WRITE) {
            memcpy(tx + 4, buf, len);
            txlen += (int)len;
        }
        ret = aux_xfer(xe, ch, tx, txlen, rx, request == AUX_NATIVE_WRITE ? 2 : (int)len + 1);
        if (ret == -XE_ETIMEDOUT && retry >= 6)
            break;                          /* nothing there: seven hardware time-outs of 4 ms are enough */
        if (ret < 0) {
            xe_os_usleep(500);
            continue;
        }
        switch ((rx[0] >> 4) & AUX_REPLY_MASK) {
        case AUX_REPLY_ACK:
            if (request == AUX_NATIVE_WRITE)
                return (int)len;
            if (ret - 1 == (int)len) {
                memcpy(buf, rx + 1, len);
                return (int)len;
            }
            ret = -XE_EPROTO;               /* a short read: ask again */
            xe_os_usleep(500);
            continue;
        case AUX_REPLY_DEFER:
            ret = -XE_EBUSY;
            xe->display.aux_retries++;
            xe_os_usleep(500);
            continue;
        default:
            return -XE_EIO;                 /* refused */
        }
    }
    xe->display.aux_failures++;
    return ret;
}

int xe_dp_aux_native_read(struct xe_device *xe, unsigned int aux_ch, u32 addr, u8 *buf, unsigned int len)
{
    return aux_native(xe, aux_ch, AUX_NATIVE_READ, addr, buf, len);
}

int xe_dp_aux_native_write(struct xe_device *xe, unsigned int aux_ch, u32 addr, const u8 *buf, unsigned int len)
{
    u8 copy[AUX_MAX_PAYLOAD];

    if (!len || len > AUX_MAX_PAYLOAD)
        return -XE_EINVAL;
    memcpy(copy, buf, len);
    return aux_native(xe, aux_ch, AUX_NATIVE_WRITE, addr, copy, len);
}

/*
 * One step of an I2C transfer carried over the AUX channel. With len 0 it is the address alone (a start, or with
 * no MOT the stop). A read returns how many bytes came (a receiver may give fewer than asked); a write returns len.
 */
static int aux_i2c(struct xe_device *xe, unsigned int ch, u8 request, u8 i2c_addr, u8 *buf, unsigned int len)
{
    const bool read = (request & 0x3) == AUX_I2C_READ;
    u8 tx[20], rx[20];
    int retry, ret = -XE_EIO;

    if (len > AUX_MAX_PAYLOAD)
        return -XE_EINVAL;
    for (retry = 0; retry < AUX_RETRIES; retry++) {
        int txlen = 3;

        tx[0] = (u8)(request << 4);
        tx[1] = 0;
        tx[2] = i2c_addr;
        if (len) {
            tx[3] = (u8)(len - 1);
            txlen = 4;
            if (!read) {
                memcpy(tx + 4, buf, len);
                txlen += (int)len;
            }
        }
        ret = aux_xfer(xe, ch, tx, txlen, rx, read ? (int)len + 1 : 2);
        if (ret == -XE_ETIMEDOUT && retry >= 6)
            break;
        if (ret < 0) {
            xe_os_usleep(500);
            continue;
        }
        if (((rx[0] >> 4) & AUX_REPLY_MASK) == AUX_REPLY_DEFER) {
            ret = -XE_EBUSY;
            xe->display.aux_retries++;
            xe_os_usleep(500);
            continue;
        }
        if (((rx[0] >> 4) & AUX_REPLY_MASK) != AUX_REPLY_ACK)
            return -XE_EIO;
        if (((rx[0] >> 4) & AUX_I2C_REPLY_MASK) == AUX_I2C_REPLY_DEFER) {
            ret = -XE_EBUSY;                /* the receiver is still talking to its EEPROM */
            xe->display.aux_retries++;
            xe_os_usleep(500);
            continue;
        }
        if (((rx[0] >> 4) & AUX_I2C_REPLY_MASK) == AUX_I2C_REPLY_NACK)
            return -XE_ENXIO;               /* no such I2C device, or it did not take the byte */
        if (!read)
            return (int)len;
        if (ret - 1 > 0)
            memcpy(buf, rx + 1, (size_t)(ret - 1));
        return ret - 1;
    }
    xe->display.aux_failures++;
    return ret;
}

#define DDC_ADDR            0x50
#define DDC_SEGMENT_ADDR    0x30

static int edid_read_block(struct xe_device *xe, unsigned int ch, unsigned int block, u8 *out)
{
    u8 segment = (u8)(block >> 1), offset = (u8)((block & 1) * XE_EDID_BLOCK);
    unsigned int got = 0, stalls = 0;
    int ret;

    if (segment) {
        ret = aux_i2c(xe, ch, AUX_I2C_WRITE | AUX_I2C_MOT, DDC_SEGMENT_ADDR, &segment, 1);
        if (ret < 0)
            goto stop;
    }
    ret = aux_i2c(xe, ch, AUX_I2C_WRITE | AUX_I2C_MOT, DDC_ADDR, &offset, 1);
    if (ret < 0)
        goto stop;
    while (got < XE_EDID_BLOCK) {
        const unsigned int want = XE_EDID_BLOCK - got < AUX_MAX_PAYLOAD ? XE_EDID_BLOCK - got : AUX_MAX_PAYLOAD;

        ret = aux_i2c(xe, ch, AUX_I2C_READ | AUX_I2C_MOT, DDC_ADDR, out + got, want);
        if (ret < 0)
            goto stop;
        if (ret == 0 && ++stalls > 8) {
            ret = -XE_EIO;
            goto stop;
        }
        got += (unsigned int)ret;
    }
    ret = 0;
stop:
    /* the address alone, without MOT: the receiver ends the I2C transfer */
    (void)aux_i2c(xe, ch, AUX_I2C_READ, DDC_ADDR, NULL, 0);
    return ret;
}

/* The base block and as many extension blocks as it announces and `max` holds; *len is what was read, whole. */
/*
 * A monitor's EDID, block by block, through `read_block` on `bus` (an AUX channel, or the DDC pins of an HDMI port):
 * the base block (three tries; it must be one), then the extensions it announces as far as `max` holds them. A
 * block that cannot be read ends the EDID there and the blocks before it stand (drm_edid.c, _drm_do_get_edid).
 */
int xe_dp_edid_assemble(struct xe_device *xe, int (*read_block)(struct xe_device *xe, unsigned int bus,
                        unsigned int block, u8 *buf), unsigned int bus, u8 *edid, u32 max, u32 *len)
{
    static const u8 header[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    unsigned int try, block, blocks;
    int ret = -XE_EIO;

    *len = 0;
    if (max < XE_EDID_BLOCK)
        return -XE_EINVAL;
    for (try = 0; try < 3; try++) {
        ret = read_block(xe, bus, 0, edid);
        if (!ret && !memcmp(edid, header, sizeof(header)) && xe_edid_block_valid(edid))
            break;
        if (!ret)
            ret = -XE_EPROTO;               /* it answered, with something that is not an EDID */
        if (ret == -XE_ETIMEDOUT || ret == -XE_ENXIO)
            return ret;
    }
    if (ret)
        return ret;
    *len = XE_EDID_BLOCK;

    blocks = 1u + edid[126];
    if (blocks > max / XE_EDID_BLOCK)
        blocks = max / XE_EDID_BLOCK;
    for (block = 1; block < blocks; block++) {
        u8 *at = edid + block * XE_EDID_BLOCK;

        for (try = 0; try < 3; try++) {
            ret = read_block(xe, bus, block, at);
            if (!ret && xe_edid_block_valid(at))
                break;
            if (!ret)
                ret = -XE_EPROTO;
        }
        if (ret) {
            xe_info(xe, "display: EDID extension block %u could not be read (error %d); the blocks before it stand",
                    block, -ret);
            break;
        }
        *len += XE_EDID_BLOCK;
    }
    return 0;
}

int xe_dp_read_edid(struct xe_device *xe, unsigned int aux_ch, u8 *edid, u32 max, u32 *len)
{
    return xe_dp_edid_assemble(xe, edid_read_block, aux_ch, edid, max, len);
}

/* --- what the receiver can do ----------------------------------------------------------------------------------- */
#define DPCD_REV                    0x000
#define DPCD_MAX_LINK_RATE          0x001
#define DPCD_MAX_LANE_COUNT         0x002
#define DPCD_MAX_DOWNSPREAD         0x003
#define DPCD_TRAINING_AUX_RD_INTERVAL 0x00e
#define DPCD_LINK_BW_SET            0x100
#define DPCD_TRAINING_PATTERN_SET   0x102
#define DPCD_DOWNSPREAD_CTRL        0x107
#define DPCD_LANE0_1_STATUS         0x202
#define DPCD_SET_POWER              0x600
#define DPCD_EXT_RECEIVER_CAP       0x2200

static u32 bw_code_to_rate(u8 code)
{
    return (u32)code * 27000;
}

int xe_dp_read_sink(struct xe_device *xe, unsigned int aux_ch, struct xe_dp_sink *sink)
{
    u8 ext[XE_DPCD_RECEIVER_CAP];
    int ret;

    memset(sink, 0, sizeof(*sink));
    ret = xe_dp_aux_native_read(xe, aux_ch, DPCD_REV, sink->dpcd, XE_DPCD_RECEIVER_CAP);
    if (ret < 0)
        return ret;
    if (!sink->dpcd[DPCD_REV])
        return -XE_ENODEV;                  /* an AUX reply from something that is not a receiver */
    /* A receiver of DisplayPort 1.3 or later keeps what it can really do in a second copy and shows older
     * sources a modest one here. */
    if ((sink->dpcd[DPCD_TRAINING_AUX_RD_INTERVAL] & 0x80) &&
        xe_dp_aux_native_read(xe, aux_ch, DPCD_EXT_RECEIVER_CAP, ext, sizeof(ext)) == (int)sizeof(ext) &&
        ext[DPCD_REV] >= sink->dpcd[DPCD_REV])
        memcpy(sink->dpcd, ext, sizeof(ext));

    sink->max_rate = bw_code_to_rate(sink->dpcd[DPCD_MAX_LINK_RATE]);
    if (sink->max_rate > 810000)
        sink->max_rate = 810000;
    if (sink->max_rate != 162000 && sink->max_rate != 270000 && sink->max_rate != 540000 && sink->max_rate != 810000)
        sink->max_rate = sink->max_rate > 540000 ? 540000 : sink->max_rate > 270000 ? 270000 : 162000;
    sink->max_lanes = sink->dpcd[DPCD_MAX_LANE_COUNT] & 0x1f;
    if (sink->max_lanes > 4)
        sink->max_lanes = 4;
    if (sink->max_lanes == 3)
        sink->max_lanes = 2;
    if (!sink->max_lanes)
        return -XE_ENODEV;
    sink->enhanced_framing = sink->dpcd[DPCD_MAX_LANE_COUNT] & 0x80;
    sink->tps3 = sink->dpcd[DPCD_MAX_LANE_COUNT] & 0x40;
    sink->tps4 = sink->dpcd[DPCD_MAX_DOWNSPREAD] & 0x80;
    sink->downspread = sink->dpcd[DPCD_MAX_DOWNSPREAD] & 0x01;
    return 0;
}

/* --- the port's PLL (MPLLB of the Synopsys PHY), 100 MHz reference ---------------------------------------------- */
#define CP_INT(x)           ((u32)(x) << 25)
#define CP_INT_GS(x)        ((u32)(x) << 17)
#define CP_PROP(x)          ((u32)(x) << 9)
#define CP_PROP_GS(x)       ((u32)(x) << 1)
#define DIV_DIV5_CLK_EN     (1u << 29)
#define DIV_V2I(x)          ((u32)(x) << 26)
#define DIV_FREQ_VCO(x)     ((u32)(x) << 24)
#define DIV_PMIX_EN         (1u << 10)
#define DIV_TX_CLK_DIV(x)   ((u32)(x) << 5)
#define DIV2_REF_CLK_DIV(x) ((u32)(x) << 12)
#define DIV2_MULTIPLIER(x)  ((u32)(x))
#define FRACN_EN            (1u << 31)
#define FRACN_CGG_UPDATE_EN (1u << 30)
#define FRACN_DEN(x)        ((u32)(x))
#define FRACN_REM(x)        ((u32)(x) << 16)
#define FRACN_QUOT(x)       ((u32)(x))

static const struct xe_mpllb_state dg2_dp_100[] = {
    {   /* dg2_dp_rbr_100 */
        .clock = 162000,
        .cp = CP_INT(4) | CP_PROP(20) | CP_INT_GS(65) | CP_PROP_GS(127),
        .div = DIV_DIV5_CLK_EN | DIV_TX_CLK_DIV(2) | DIV_PMIX_EN | DIV_V2I(2) | DIV_FREQ_VCO(2),
        .div2 = DIV2_REF_CLK_DIV(2) | DIV2_MULTIPLIER(226),
        .fracn1 = FRACN_CGG_UPDATE_EN | FRACN_EN | FRACN_DEN(5),
        .fracn2 = FRACN_QUOT(39321) | FRACN_REM(3),
    },
    {   /* dg2_dp_hbr1_100 */
        .clock = 270000,
        .cp = CP_INT(4) | CP_PROP(20) | CP_INT_GS(65) | CP_PROP_GS(127),
        .div = DIV_DIV5_CLK_EN | DIV_TX_CLK_DIV(1) | DIV_V2I(2) | DIV_FREQ_VCO(3),
        .div2 = DIV2_REF_CLK_DIV(2) | DIV2_MULTIPLIER(184),
        .fracn1 = FRACN_CGG_UPDATE_EN | FRACN_DEN(1),
    },
    {   /* dg2_dp_hbr2_100 */
        .clock = 540000,
        .cp = CP_INT(4) | CP_PROP(20) | CP_INT_GS(65) | CP_PROP_GS(127),
        .div = DIV_DIV5_CLK_EN | DIV_V2I(2) | DIV_FREQ_VCO(3),
        .div2 = DIV2_REF_CLK_DIV(2) | DIV2_MULTIPLIER(184),
        .fracn1 = FRACN_CGG_UPDATE_EN | FRACN_DEN(1),
    },
    {   /* dg2_dp_hbr3_100 */
        .clock = 810000,
        .cp = CP_INT(4) | CP_PROP(19) | CP_INT_GS(65) | CP_PROP_GS(127),
        .div = DIV_DIV5_CLK_EN | DIV_V2I(2),
        .div2 = DIV2_REF_CLK_DIV(2) | DIV2_MULTIPLIER(292),
        .fracn1 = FRACN_CGG_UPDATE_EN | FRACN_DEN(1),
    },
};

int xe_dp_mpllb_enable(struct xe_device *xe, unsigned int phy, u32 rate)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(dg2_dp_100); i++)
        if (dg2_dp_100[i].clock == rate)
            return xe_mpllb_enable(xe, phy, &dg2_dp_100[i]);
    return -XE_EINVAL;
}

/* The PLL of a PHY at one of Linux's settings (DisplayPort's above, HDMI's in xe_hdmi.c): intel_mpllb_enable. */
int xe_mpllb_enable(struct xe_device *xe, unsigned int phy, const struct xe_mpllb_state *s)
{
    const u32 enable_reg = XD_DG2_PLL_ENABLE(phy);
    u32 v;

    wr(xe, XD_SNPS_PHY_MPLLB_CP(phy), s->cp);
    wr(xe, XD_SNPS_PHY_MPLLB_DIV(phy), s->div);
    wr(xe, XD_SNPS_PHY_MPLLB_DIV2(phy), s->div2);
    wr(xe, XD_SNPS_PHY_MPLLB_SSCEN(phy), s->sscen);
    wr(xe, XD_SNPS_PHY_MPLLB_SSCSTEP(phy), s->sscstep);
    wr(xe, XD_SNPS_PHY_MPLLB_FRACN1(phy), s->fracn1);
    wr(xe, XD_SNPS_PHY_MPLLB_FRACN2(phy), s->fracn2);
    rmw(xe, enable_reg, 0, XD_PLL_ENABLE);
    /*
     * The force keeps the PLL running while the lanes are programmed. Not before the enable: that would start it
     * before it has sampled the dividers.
     */
    wr(xe, XD_SNPS_PHY_MPLLB_DIV(phy), s->div | XD_SNPS_PHY_MPLLB_FORCE_EN);
    if (wait_reg(xe, enable_reg, XD_PLL_LOCK, XD_PLL_LOCK, 5000, &v)) {
        xe_err(xe, "display: PHY %c's PLL did not lock at %u kHz (enable register %#x)", 'A' + phy, s->clock, v);
        return -XE_ETIMEDOUT;
    }
    return 0;
}

void xe_dp_mpllb_disable(struct xe_device *xe, unsigned int phy)
{
    const u32 enable_reg = XD_DG2_PLL_ENABLE(phy);
    u32 v;

    rmw(xe, enable_reg, XD_PLL_ENABLE, 0);
    rmw(xe, XD_SNPS_PHY_MPLLB_DIV(phy), XD_SNPS_PHY_MPLLB_FORCE_EN, 0);
    if (wait_reg(xe, enable_reg, XD_PLL_LOCK, 0, 5000, &v))
        xe_err(xe, "display: PHY %c's PLL did not stop (enable register %#x)", 'A' + phy, v);
}

/* --- link training ---------------------------------------------------------------------------------------------- */
/* Transmitter settings by voltage swing and pre-emphasis level: main cursor, pre-cursor, post-cursor. */
static const struct { u8 vswing, pre, post; } dg2_snps_trans[] = {
    { 25, 0, 0 },   /* VS 0, pre-emph 0 */
    { 32, 0, 6 },   /* VS 0, pre-emph 1 */
    { 35, 0, 10 },  /* VS 0, pre-emph 2 */
    { 43, 0, 17 },  /* VS 0, pre-emph 3 */
    { 35, 0, 0 },   /* VS 1, pre-emph 0 */
    { 45, 0, 8 },   /* VS 1, pre-emph 1 */
    { 48, 0, 14 },  /* VS 1, pre-emph 2 */
    { 47, 0, 0 },   /* VS 2, pre-emph 0 */
    { 55, 0, 7 },   /* VS 2, pre-emph 1 */
    { 62, 0, 0 },   /* VS 3, pre-emph 0 */
};

/* The table's row for a pair: swing and pre-emphasis together never exceed 3. */
static unsigned int trans_level(unsigned int vs, unsigned int pe)
{
    static const u8 first[4] = { 0, 4, 7, 9 };

    if (vs > 3)
        vs = 3;
    if (pe > 3 - vs)
        pe = 3 - vs;
    return first[vs] + pe;
}

/* Every lane of a PHY at one row of the table: what an HDMI output takes (intel_snps_phy_set_signal_levels with
 * intel_ddi_hdmi_level, which is one level for all four lanes). */
void xe_snps_set_level(struct xe_device *xe, unsigned int phy, unsigned int level)
{
    unsigned int ln;

    if (level >= ARRAY_SIZE(dg2_snps_trans))
        level = ARRAY_SIZE(dg2_snps_trans) - 1;
    for (ln = 0; ln < 4; ln++)
        wr(xe, XD_SNPS_PHY_TX_EQ(ln, phy), XD_SNPS_PHY_TX_EQ_MAIN(dg2_snps_trans[level].vswing) |
           XD_SNPS_PHY_TX_EQ_PRE(dg2_snps_trans[level].pre) | XD_SNPS_PHY_TX_EQ_POST(dg2_snps_trans[level].post));
}

static void set_signal_levels(struct xe_device *xe, unsigned int phy, const struct xe_dp_link *link)
{
    unsigned int ln;

    for (ln = 0; ln < 4; ln++) {
        const unsigned int level = trans_level(link->vswing[ln], link->preemph[ln]);

        wr(xe, XD_SNPS_PHY_TX_EQ(ln, phy), XD_SNPS_PHY_TX_EQ_MAIN(dg2_snps_trans[level].vswing) |
           XD_SNPS_PHY_TX_EQ_PRE(dg2_snps_trans[level].pre) | XD_SNPS_PHY_TX_EQ_POST(dg2_snps_trans[level].post));
    }
}

#define TRAIN_PATTERN_1         0x01
#define TRAIN_PATTERN_2         0x02
#define TRAIN_PATTERN_3         0x03
#define TRAIN_PATTERN_4         0x07
#define TRAIN_SCRAMBLING_DISABLE 0x20
#define TRAIN_MAX_SWING_REACHED (1u << 2)
#define TRAIN_PRE_EMPH_SHIFT    3
#define TRAIN_MAX_PRE_EMPHASIS_REACHED (1u << 5)
#define LANE_CR_DONE            0x1
#define LANE_CHANNEL_EQ_DONE    0x2
#define LANE_SYMBOL_LOCKED      0x4
#define INTERLANE_ALIGN_DONE    0x1

static u8 lane_status(const u8 *status, unsigned int lane)
{
    return (status[lane >> 1] >> ((lane & 1) * 4)) & 0xf;
}

static bool clock_recovery_ok(const u8 *status, unsigned int lanes)
{
    unsigned int l;

    for (l = 0; l < lanes; l++)
        if (!(lane_status(status, l) & LANE_CR_DONE))
            return false;
    return true;
}

static bool channel_eq_ok(const u8 *status, unsigned int lanes)
{
    const u8 all = LANE_CR_DONE | LANE_CHANNEL_EQ_DONE | LANE_SYMBOL_LOCKED;
    unsigned int l;

    if (!(status[2] & INTERLANE_ALIGN_DONE))
        return false;
    for (l = 0; l < lanes; l++)
        if ((lane_status(status, l) & all) != all)
            return false;
    return true;
}

/* What the receiver asks for next: the highest request of any lane, for all of them, within what the PHY does. */
static void get_adjust_train(const u8 *status, struct xe_dp_link *link)
{
    unsigned int l, v = 0, p = 0;

    for (l = 0; l < link->lanes; l++) {
        const u8 req = (status[4 + (l >> 1)] >> ((l & 1) * 4)) & 0xf;

        if ((req & 3u) > v)
            v = req & 3u;
        if (((req >> 2) & 3u) > p)
            p = (req >> 2) & 3u;
    }
    if (p > 3)
        p = 3;
    if (v > 3 - p)
        v = 3 - p;
    for (l = 0; l < XE_DP_MAX_LANES; l++) {
        link->vswing[l] = (u8)v;
        link->preemph[l] = (u8)p;
    }
}

static u8 train_set_byte(const struct xe_dp_link *link, unsigned int lane)
{
    const unsigned int v = link->vswing[lane], p = link->preemph[lane];
    u8 b = (u8)(v | (p << TRAIN_PRE_EMPH_SHIFT));

    if (v >= 3)
        b |= TRAIN_MAX_SWING_REACHED;
    if (p == 3)
        b |= TRAIN_MAX_PRE_EMPHASIS_REACHED;
    return b;
}

/* The pattern on the wire, then the pattern and the lanes' settings to the receiver, in one write as it wants. */
static int set_link_train(struct xe_device *xe, unsigned int aux, unsigned int transcoder, u8 dpcd_pattern,
                          const struct xe_dp_link *link)
{
    u8 buf[1 + XE_DP_MAX_LANES];
    unsigned int l;
    u32 tp;

    switch (dpcd_pattern & 0x0f) {
    case TRAIN_PATTERN_1: tp = XD_DP_TP_CTL_LINK_TRAIN_PAT1; break;
    case TRAIN_PATTERN_2: tp = XD_DP_TP_CTL_LINK_TRAIN_PAT2; break;
    case TRAIN_PATTERN_3: tp = XD_DP_TP_CTL_LINK_TRAIN_PAT3; break;
    default:              tp = XD_DP_TP_CTL_LINK_TRAIN_PAT4; break;
    }
    rmw(xe, XD_DP_TP_CTL(transcoder), XD_DP_TP_CTL_LINK_TRAIN_MASK, tp);
    buf[0] = dpcd_pattern;
    for (l = 0; l < link->lanes; l++)
        buf[1 + l] = train_set_byte(link, l);
    return xe_dp_aux_native_write(xe, aux, DPCD_TRAINING_PATTERN_SET, buf, 1 + link->lanes) < 0 ? -XE_EIO : 0;
}

static int update_link_train(struct xe_device *xe, unsigned int aux, unsigned int phy, const struct xe_dp_link *link)
{
    u8 buf[XE_DP_MAX_LANES];
    unsigned int l;

    set_signal_levels(xe, phy, link);
    for (l = 0; l < link->lanes; l++)
        buf[l] = train_set_byte(link, l);
    return xe_dp_aux_native_write(xe, aux, DPCD_TRAINING_PATTERN_SET + 1, buf, link->lanes) < 0 ? -XE_EIO : 0;
}

/*
 * Trains the link at link->rate with link->lanes: the port's buffer is switched on sending pattern 1, the receiver
 * is told the rate and lane count, and the two phases run as the specification orders them. On success the port
 * sends idle patterns and xe_dp_link_stop is to follow; on failure the caller switches the port off again.
 * The PLL, the transcoder's clock and both of the port's power wells are up already.
 */
int xe_dp_link_train(struct xe_device *xe, enum xe_port_id port, unsigned int transcoder,
                     const struct xe_dp_sink *sink, struct xe_dp_link *link)
{
    const struct xe_port_desc *pd = &xe_port_descs[port];
    const struct xe_vbt_port *vbt = &xe->display.ports[port].vbt;
    const unsigned int aux = vbt->aux_ch, ddi = pd->ddi, phy = pd->phy;
    const u8 rd_interval = sink->dpcd[DPCD_TRAINING_AUX_RD_INTERVAL] & 0x7f;
    const u32 cr_delay_us = (sink->dpcd[DPCD_REV] >= 0x14 || !rd_interval) ? 100 : (u32)rd_interval * 4000;
    const u32 eq_delay_us = !rd_interval ? 400 : (u32)rd_interval * 4000;
    const unsigned int max_cr_tries = sink->dpcd[DPCD_REV] >= 0x14 ? 10 : 80;
    unsigned int voltage_tries, tries;
    bool max_vswing_reached = false;
    u8 buf[2], pattern;
    u32 v;

    link->trained = false;
    link->cr_tries = link->eq_tries = 0;
    memset(link->vswing, 0, sizeof(link->vswing));
    memset(link->preemph, 0, sizeof(link->preemph));
    memset(link->status, 0, sizeof(link->status));

    /* the receiver awake */
    buf[0] = 0x01;
    if (xe_dp_aux_native_write(xe, aux, DPCD_SET_POWER, buf, 1) < 0)
        return -XE_EIO;
    xe_os_usleep(1000);

    /* intel_ddi_prepare_link_retrain */
    v = rd(xe, XD_DP_TP_CTL(transcoder));
    if (v & XD_DP_TP_CTL_ENABLE) {
        const u32 b = rd(xe, XD_DDI_BUF_CTL(ddi));

        if (b & XD_DDI_BUF_CTL_ENABLE)
            wr(xe, XD_DDI_BUF_CTL(ddi), b & ~XD_DDI_BUF_CTL_ENABLE);
        wr(xe, XD_DP_TP_CTL(transcoder), v & ~XD_DP_TP_CTL_ENABLE);
        (void)rd(xe, XD_DP_TP_CTL(transcoder));
        if (b & XD_DDI_BUF_CTL_ENABLE)
            (void)wait_reg(xe, XD_DDI_BUF_CTL(ddi), XD_DDI_BUF_IS_IDLE, XD_DDI_BUF_IS_IDLE, 1000, NULL);
    }
    set_signal_levels(xe, phy, link);
    wr(xe, XD_DP_TP_CTL(transcoder), XD_DP_TP_CTL_ENABLE | XD_DP_TP_CTL_LINK_TRAIN_PAT1 |
       (sink->enhanced_framing ? XD_DP_TP_CTL_ENHANCED_FRAME_ENABLE : 0));
    (void)rd(xe, XD_DP_TP_CTL(transcoder));
    wr(xe, XD_DDI_BUF_CTL(ddi), XD_DDI_BUF_CTL_ENABLE | XD_DDI_PORT_WIDTH(link->lanes) |
       (vbt->lane_reversal ? XD_DDI_BUF_PORT_REVERSAL : 0));
    (void)rd(xe, XD_DDI_BUF_CTL(ddi));
    if (wait_reg(xe, XD_DDI_BUF_CTL(ddi), XD_DDI_BUF_IS_IDLE, 0, 1200, &v))
        xe_err(xe, "display: port %s's buffer did not leave idle (DDI_BUF_CTL %#x)", pd->name, v);

    /* intel_dp_prepare_link_train: no spread (the PLL tables have none), 8b/10b coding, then rate and lanes */
    buf[0] = 0x00;
    buf[1] = 0x01;
    if (xe_dp_aux_native_write(xe, aux, DPCD_DOWNSPREAD_CTRL, buf, 2) < 0)
        return -XE_EIO;
    buf[0] = (u8)(link->rate / 27000);
    buf[1] = (u8)(link->lanes | (sink->enhanced_framing ? 0x80 : 0));
    if (xe_dp_aux_native_write(xe, aux, DPCD_LINK_BW_SET, buf, 2) < 0)
        return -XE_EIO;

    /* clock recovery */
    if (set_link_train(xe, aux, transcoder, TRAIN_PATTERN_1 | TRAIN_SCRAMBLING_DISABLE, link))
        return -XE_EIO;
    voltage_tries = 1;
    for (tries = 0; ; tries++) {
        const u8 old_vswing = link->vswing[0];

        if (tries == max_cr_tries) {
            xe_err(xe, "display: port %s: clock recovery not reached in %u tries at %u kHz x %u", pd->name,
                   max_cr_tries, link->rate, link->lanes);
            return -XE_EIO;
        }
        link->cr_tries = (u8)(tries + 1);
        xe_os_usleep(cr_delay_us);
        if (xe_dp_aux_native_read(xe, aux, DPCD_LANE0_1_STATUS, link->status, 6) < 0)
            return -XE_EIO;
        if (clock_recovery_ok(link->status, link->lanes))
            break;
        if (voltage_tries == 5 || max_vswing_reached) {
            xe_err(xe, "display: port %s: no clock recovery at %u kHz x %u (%s; lane status %02x %02x)", pd->name,
                   link->rate, link->lanes, max_vswing_reached ? "the most swing was tried" : "the same swing five times",
                   link->status[0], link->status[1]);
            return -XE_EIO;
        }
        get_adjust_train(link->status, link);
        if (update_link_train(xe, aux, phy, link))
            return -XE_EIO;
        voltage_tries = link->vswing[0] == old_vswing ? voltage_tries + 1 : 1;
        if (train_set_byte(link, 0) & TRAIN_MAX_SWING_REACHED)
            max_vswing_reached = true;
    }

    /* channel equalisation, with the best pattern both ends have */
    link->pattern = sink->tps4 ? 4 : sink->tps3 ? 3 : 2;
    pattern = link->pattern == 4 ? TRAIN_PATTERN_4 :
              (u8)((link->pattern == 3 ? TRAIN_PATTERN_3 : TRAIN_PATTERN_2) | TRAIN_SCRAMBLING_DISABLE);
    if (set_link_train(xe, aux, transcoder, pattern, link))
        return -XE_EIO;
    for (tries = 0; ; tries++) {
        if (tries == 5) {
            xe_err(xe, "display: port %s: channel equalisation not reached at %u kHz x %u (lane status %02x %02x, "
                   "align %02x)", pd->name, link->rate, link->lanes, link->status[0], link->status[1],
                   link->status[2]);
            return -XE_EIO;
        }
        link->eq_tries = (u8)(tries + 1);
        xe_os_usleep(eq_delay_us);
        if (xe_dp_aux_native_read(xe, aux, DPCD_LANE0_1_STATUS, link->status, 6) < 0)
            return -XE_EIO;
        if (!clock_recovery_ok(link->status, link->lanes)) {
            xe_err(xe, "display: port %s: clock recovery lost during equalisation at %u kHz x %u", pd->name,
                   link->rate, link->lanes);
            return -XE_EIO;
        }
        if (channel_eq_ok(link->status, link->lanes))
            break;
        get_adjust_train(link->status, link);
        if (update_link_train(xe, aux, phy, link))
            return -XE_EIO;
    }

    /* intel_ddi_set_idle_link_train */
    rmw(xe, XD_DP_TP_CTL(transcoder), XD_DP_TP_CTL_LINK_TRAIN_MASK, XD_DP_TP_CTL_LINK_TRAIN_IDLE);
    if (wait_reg(xe, XD_DP_TP_STATUS(transcoder), XD_DP_TP_STATUS_IDLE_DONE, XD_DP_TP_STATUS_IDLE_DONE, 2000, NULL))
        xe_err(xe, "display: port %s: timed out waiting for the idle patterns to be sent", pd->name);
    link->trained = true;
    return 0;
}

/* The receiver is told training is over, and the port goes from idle patterns to the picture. */
void xe_dp_link_stop(struct xe_device *xe, enum xe_port_id port, unsigned int transcoder)
{
    u8 off = 0;

    (void)xe_dp_aux_native_write(xe, xe->display.ports[port].vbt.aux_ch, DPCD_TRAINING_PATTERN_SET, &off, 1);
    rmw(xe, XD_DP_TP_CTL(transcoder), XD_DP_TP_CTL_LINK_TRAIN_MASK, XD_DP_TP_CTL_LINK_TRAIN_NORMAL);
}
