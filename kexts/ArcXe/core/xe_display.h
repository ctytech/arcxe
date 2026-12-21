/* SPDX-License-Identifier: MIT */
/*
 * Mode setting: the card's display engine, driven by this driver instead of adopted from a firmware.
 *
 * What is here is a head, four times: a pipe and its transcoder, one output, the pipe's primary plane on a linear
 * XRGB8888 framebuffer in video memory, and pipe scaler 1 when the framebuffer is not the mode's size. Head 0 is
 * pipe A, head 1 pipe C, head 2 pipe D, head 3 pipe B (why B is last: xe_display.c). The output is DisplayPort
 * (single stream, 8b/10b, up to HBR3) or, since ArcXe 0.23.0, HDMI on a port the configuration table calls HDMI
 * only (8 bits a colour: HDMI mode with an AVI infoframe to an HDMI monitor, DVI mode to a DVI one; since 0.30.0 at
 * any TMDS clock from 25 to 600 MHz, above 340 MHz with HDMI 2.0's scrambling; no audio, no deep colour). Since
 * ArcXe 0.22.0 also the pipe's cursor plane, and the primary plane pointed at a client's buffer instead of the
 * head's own framebuffer ("scanouts", below). No DSC, no MST, no power saving.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/i915/display (Copyright (c) Intel Corporation, MIT); each file names
 * the functions it follows. The register offsets and bit names below are those of i915_reg.h and of the display
 * headers beside it (intel_display_power_well.h, intel_dp_aux_regs.h, intel_snps_phy_regs.h, intel_gmbus_regs.h,
 * skl_universal_plane_regs.h, skl_watermark_regs.h, intel_vbt_defs.h); they are written out here because those
 * headers do not compile outside Linux.
 */
#ifndef XE_DISPLAY_H
#define XE_DISPLAY_H

#include <linux/types.h>

struct xe_device;

/* --- registers ------------------------------------------------------------------------------------------------ */
/* power */
#define XD_SKL_FUSE_STATUS              0x42000
#define   XD_FUSE_DOWNLOAD_STATUS       (1u << 31)
#define   XD_FUSE_PG_DIST_STATUS(pg)    (1u << (27 - (pg)))
#define XD_HSW_PWR_WELL_CTL2            0x45404         /* the driver's request register */
#define XD_ICL_PWR_WELL_CTL_AUX2        0x45444
#define XD_ICL_PWR_WELL_CTL_DDI2        0x45454
#define   XD_PWR_WELL_REQ(idx)          (0x2u << ((idx) * 2))
#define   XD_PWR_WELL_STATE(idx)        (0x1u << ((idx) * 2))
#define   XD_PW_IDX_PW_1                0
#define   XD_PW_IDX_PW_2                1
#define   XD_PW_IDX_PW_A                5               /* pipe A's well on display version 13 */
#define XD_DC_STATE_EN                  0x45504
#define XD_HSW_NDE_RSTWRN_OPT           0x46408
#define   XD_RESET_PCH_HANDSHAKE_ENABLE (1u << 4)
#define XD_GEN11_CHICKEN_DCPR_2         0x46434
#define   XD_DCPR_MASK_MAXLATENCY_MEMUP_CLR (1u << 27)
#define   XD_DCPR_MASK_LPMODE           (1u << 26)
#define   XD_DCPR_SEND_RESP_IMM         (1u << 25)
#define   XD_DCPR_CLEAR_MEMSTAT_DIS     (1u << 24)
#define XD_DISPLAY_ERR_FATAL_MASK       0x4421c
/* core display clock */
#define XD_CDCLK_CTL                    0x46000
#define   XD_CDCLK_CD2X_PIPE_NONE       (7u << 19)
#define   XD_CDCLK_FREQ_DECIMAL_MASK    0x7ffu
#define XD_CDCLK_SQUASH_CTL             0x46008
#define   XD_CDCLK_SQUASH_ENABLE        (1u << 31)
#define   XD_CDCLK_SQUASH_WINDOW_SIZE(x) ((u32)(x) << 24)
#define   XD_CDCLK_SQUASH_WAVEFORM_MASK 0xffffu
#define XD_DE_PLL_ENABLE                0x46070
#define   XD_DE_PLL_PLL_ENABLE          (1u << 31)
#define   XD_DE_PLL_LOCK                (1u << 30)
#define   XD_DE_PLL_RATIO_MASK          0xffu
/* data buffer, memory bus */
#define XD_DBUF_CTL_S(slice)            ((slice) == 0 ? 0x45008 : (slice) == 1 ? 0x44fe8 : (slice) == 2 ? 0x44300 : 0x44304)
#define   XD_DBUF_POWER_REQUEST         (1u << 31)
#define   XD_DBUF_POWER_STATE           (1u << 30)
#define   XD_DBUF_TRACKER_STATE_SERVICE_MASK (0x1fu << 19)
#define   XD_DBUF_TRACKER_STATE_SERVICE(x) ((u32)(x) << 19)
#define XD_MBUS_ABOX_CTL(i)             ((i) == 0 ? 0x45038 : (i) == 1 ? 0x45048 : 0x4504c)
#define   XD_MBUS_ABOX_BW_CREDIT_MASK   (3u << 20)
#define   XD_MBUS_ABOX_BW_CREDIT(x)     ((u32)(x) << 20)
#define   XD_MBUS_ABOX_B_CREDIT_MASK    (0xfu << 16)
#define   XD_MBUS_ABOX_B_CREDIT(x)      ((u32)(x) << 16)
#define   XD_MBUS_ABOX_BT_CREDIT_POOL2_MASK (0x1fu << 8)
#define   XD_MBUS_ABOX_BT_CREDIT_POOL2(x) ((u32)(x) << 8)
#define   XD_MBUS_ABOX_BT_CREDIT_POOL1_MASK 0x1fu
#define   XD_MBUS_ABOX_BT_CREDIT_POOL1(x) ((u32)(x))
#define XD_MBUS_CTL                     0x4438c
#define   XD_MBUS_JOIN                  (1u << 31)
#define   XD_MBUS_HASHING_MODE_MASK     (1u << 30)
#define   XD_MBUS_JOIN_PIPE_SELECT_MASK (7u << 26)
#define   XD_MBUS_JOIN_PIPE_SELECT_NONE (7u << 26)
#define XD_PIPE_MBUS_DBOX_CTL(p)        (0x7003c + (p) * 0x1000)
#define   XD_MBUS_DBOX_B2B_TRANSACTIONS_MAX_MASK (0x1fu << 20)
#define   XD_MBUS_DBOX_B2B_TRANSACTIONS_MAX(x) ((u32)(x) << 20)
#define   XD_MBUS_DBOX_B2B_TRANSACTIONS_DELAY_MASK (7u << 17)
#define   XD_MBUS_DBOX_B2B_TRANSACTIONS_DELAY(x) ((u32)(x) << 17)
#define   XD_MBUS_DBOX_REGULATE_B2B_TRANSACTIONS_EN (1u << 16)
#define   XD_MBUS_DBOX_BW_CREDIT_MASK   (3u << 14)
#define   XD_MBUS_DBOX_BW_CREDIT(x)     ((u32)(x) << 14)
#define   XD_MBUS_DBOX_B_CREDIT_MASK    (0x1fu << 8)
#define   XD_MBUS_DBOX_B_CREDIT(x)      ((u32)(x) << 8)
#define   XD_MBUS_DBOX_A_CREDIT_MASK    0xfu
#define   XD_MBUS_DBOX_A_CREDIT(x)      ((u32)(x))
/* the card's own flash, where its configuration table (VBT) is */
#define XD_PRIMARY_SPI_TRIGGER          0x102040
#define XD_PRIMARY_SPI_ADDRESS          0x102080
#define XD_PRIMARY_SPI_REGIONID         0x102084
#define XD_SPI_STATIC_REGIONS           0x102090
#define   XD_OPTIONROM_SPI_REGIONID_MASK 0xffu
#define XD_OROM_OFFSET                  0x1020c0
#define   XD_OROM_OFFSET_MASK           (0x1fu << 16)
/* display interrupts (GEN11+/DG2; Linux i915_reg.h v6.12) */
#define XD_GEN11_DISPLAY_INT_CTL        0x44200
#define   XD_GEN11_DISPLAY_IRQ_ENABLE   (1u << 31)
#define   XD_GEN8_DE_PCH_IRQ            (1u << 23)
#define   XD_GEN8_DE_MISC_IRQ           (1u << 22)
#define   XD_GEN11_DE_HPD_IRQ           (1u << 21)
#define   XD_GEN8_DE_PORT_IRQ           (1u << 20)
#define   XD_GEN8_DE_PIPE_IRQ(pipe)     (1u << (16 + (pipe)))
#define XD_GEN8_DE_PIPE_ISR(pipe)       (0x44400 + (pipe) * 0x10)
#define XD_GEN8_DE_PIPE_IMR(pipe)       (0x44404 + (pipe) * 0x10)
#define XD_GEN8_DE_PIPE_IIR(pipe)       (0x44408 + (pipe) * 0x10)
#define XD_GEN8_DE_PIPE_IER(pipe)       (0x4440c + (pipe) * 0x10)
#define   XD_GEN9_PIPE_PLANE1_FLIP_DONE (1u << 3)
#define   XD_GEN8_PIPE_VBLANK           (1u << 0)
#define XD_GEN8_DE_PORT_ISR             0x44440
#define XD_GEN8_DE_PORT_IMR             0x44444
#define XD_GEN8_DE_PORT_IIR             0x44448
#define XD_GEN8_DE_PORT_IER             0x4444c
#define XD_GEN8_DE_MISC_ISR             0x44460
#define XD_GEN8_DE_MISC_IMR             0x44464
#define XD_GEN8_DE_MISC_IIR             0x44468
#define XD_GEN8_DE_MISC_IER             0x4446c
#define XD_GEN11_DE_HPD_ISR             0x44470
#define XD_GEN11_DE_HPD_IMR             0x44474
#define XD_GEN11_DE_HPD_IIR             0x44478
#define XD_GEN11_DE_HPD_IER             0x4447c
/* hot-plug (the card's "south" side) */
#define XD_SDEISR                       0xc4000
#define XD_SDEIMR                       0xc4004
#define XD_SDEIIR                       0xc4008
#define XD_SDEIER                       0xc400c
#define   XD_SDE_DDI_HOTPLUG(pin)       (1u << (16 + (pin)))
#define   XD_SDE_TC_HOTPLUG_DG2(tc)     (1u << (25 + (tc)))
#define XD_SHOTPLUG_CTL_DDI             0xc4030
#define   XD_SHOTPLUG_CTL_DDI_HPD_ENABLE(pin) (0x8u << ((pin) * 4))
#define   XD_SHOTPLUG_CTL_DDI_HPD_LONG_DETECT(pin) (0x2u << ((pin) * 4))    /* sticky; written back to clear */
#define   XD_SHOTPLUG_CTL_DDI_HPD_SHORT_DETECT(pin) (0x1u << ((pin) * 4))
#define XD_SHOTPLUG_CTL_TC              0xc4034
#define   XD_ICP_TC_HPD_ENABLE(tc)      (0x8u << ((tc) * 4))
#define   XD_ICP_TC_HPD_LONG_DETECT(tc) (0x2u << ((tc) * 4))
#define   XD_ICP_TC_HPD_SHORT_DETECT(tc) (0x1u << ((tc) * 4))
#define XD_SHPD_FILTER_CNT              0xc4038
#define   XD_SHPD_FILTER_CNT_250        0x000f8
/* the I2C controller of the DDC pins (GMBUS), at the south display's base 0xc0000 */
#define XD_GMBUS0                       0xc5100         /* rate and pin pair */
#define   XD_GMBUS_RATE_100KHZ          (0u << 8)
#define XD_GMBUS1                       0xc5104         /* command */
#define   XD_GMBUS_SW_CLR_INT           (1u << 31)
#define   XD_GMBUS_SW_RDY               (1u << 30)
#define   XD_GMBUS_CYCLE_WAIT           (1u << 25)
#define   XD_GMBUS_CYCLE_INDEX          (2u << 25)
#define   XD_GMBUS_CYCLE_STOP           (4u << 25)
#define   XD_GMBUS_BYTE_COUNT(n)        ((u32)(n) << 16)
#define   XD_GMBUS_INDEX(i)             ((u32)(i) << 8)
#define   XD_GMBUS_ADDR(a)              ((u32)(a) << 1)
#define   XD_GMBUS_READ                 1u
#define XD_GMBUS2                       0xc5108         /* status */
#define   XD_GMBUS_INUSE                (1u << 15)
#define   XD_GMBUS_HW_WAIT_PHASE        (1u << 14)
#define   XD_GMBUS_HW_RDY               (1u << 11)
#define   XD_GMBUS_SATOER               (1u << 10)      /* the target did not acknowledge */
#define   XD_GMBUS_ACTIVE               (1u << 9)
#define XD_GMBUS3                       0xc510c         /* four bytes of data, the first in the low byte */
#define XD_GMBUS4                       0xc5110         /* interrupt mask */
#define XD_GMBUS5                       0xc5120         /* a two-byte index */
/* port */
#define XD_DDI_BUF_CTL(port)            (0x64000 + (port) * 0x100)
#define   XD_DDI_BUF_CTL_ENABLE         (1u << 31)
#define   XD_DDI_BUF_PORT_REVERSAL      (1u << 16)
#define   XD_DDI_BUF_IS_IDLE            (1u << 7)
#define   XD_DDI_PORT_WIDTH(lanes)      (((u32)(lanes) - 1) << 1)
#define XD_DP_AUX_CH_CTL(ch)            (0x64010 + (ch) * 0x100)
#define   XD_AUX_SEND_BUSY              (1u << 31)
#define   XD_AUX_DONE                   (1u << 30)
#define   XD_AUX_INTERRUPT              (1u << 29)
#define   XD_AUX_TIME_OUT_ERROR         (1u << 28)
#define   XD_AUX_TIME_OUT_MAX           (3u << 26)
#define   XD_AUX_RECEIVE_ERROR          (1u << 25)
#define   XD_AUX_MESSAGE_SIZE_MASK      (0x1fu << 20)
#define   XD_AUX_MESSAGE_SIZE(x)        ((u32)(x) << 20)
#define   XD_AUX_FW_SYNC_PULSE(c)       (((u32)(c) - 1) << 5)
#define   XD_AUX_SYNC_PULSE(c)          ((u32)(c) - 1)
#define XD_DP_AUX_CH_DATA(ch, i)        (0x64014 + (ch) * 0x100 + (i) * 4)
#define XD_DG2_PHY_MISC(phy)            ((phy) == 4 ? 0x64c14 : 0x64c00 + (phy) * 4)
#define   XD_DG2_PHY_DP_TX_ACK_MASK     (0xfu << 20)
#define XD_DG2_PLL_ENABLE(phy)          ((phy) == 4 ? 0x46030 : 0x46010 + (phy) * 4)
#define   XD_PLL_ENABLE                 (1u << 31)
#define   XD_PLL_LOCK                   (1u << 30)
/* Synopsys PHY */
#define XD_SNPS_PHY(phy, reg)           ((reg) + (phy) * 0x1000)
#define XD_SNPS_PHY_MPLLB_CP(phy)       XD_SNPS_PHY(phy, 0x168000)
#define XD_SNPS_PHY_MPLLB_DIV(phy)      XD_SNPS_PHY(phy, 0x168004)
#define   XD_SNPS_PHY_MPLLB_FORCE_EN    (1u << 31)
#define XD_SNPS_PHY_MPLLB_FRACN1(phy)   XD_SNPS_PHY(phy, 0x168008)
#define XD_SNPS_PHY_MPLLB_FRACN2(phy)   XD_SNPS_PHY(phy, 0x16800c)
#define XD_SNPS_PHY_MPLLB_SSCEN(phy)    XD_SNPS_PHY(phy, 0x168014)
#define XD_SNPS_PHY_MPLLB_SSCSTEP(phy)  XD_SNPS_PHY(phy, 0x168018)
#define XD_SNPS_PHY_MPLLB_DIV2(phy)     XD_SNPS_PHY(phy, 0x16801c)
#define   XD_SNPS_PHY_MPLLB_HDMI_DIV_MASK (7u << 15)
#define XD_SNPS_PHY_REF_CONTROL(phy)    XD_SNPS_PHY(phy, 0x168188)
#define   XD_SNPS_PHY_REF_CONTROL_REF_RANGE (0x1fu << 27)
#define XD_SNPS_PHY_TX_EQ(ln, phy)      XD_SNPS_PHY(phy, 0x168300 + (ln) * 0x10)
#define   XD_SNPS_PHY_TX_EQ_MAIN(x)     ((u32)(x) << 18)
#define   XD_SNPS_PHY_TX_EQ_POST(x)     ((u32)(x) << 10)
#define   XD_SNPS_PHY_TX_EQ_PRE(x)      ((u32)(x) << 2)
/* transcoder */
#define XD_TRANS(t, reg)                ((reg) + (t) * 0x1000)
#define XD_TRANS_HTOTAL(t)              XD_TRANS(t, 0x60000)
#define XD_TRANS_HBLANK(t)              XD_TRANS(t, 0x60004)
#define XD_TRANS_HSYNC(t)               XD_TRANS(t, 0x60008)
#define XD_TRANS_VTOTAL(t)              XD_TRANS(t, 0x6000c)
#define XD_TRANS_VBLANK(t)              XD_TRANS(t, 0x60010)
#define XD_TRANS_VSYNC(t)               XD_TRANS(t, 0x60014)
#define XD_PIPESRC(p)                   XD_TRANS(p, 0x6001c)
#define XD_TRANS_VSYNCSHIFT(t)          XD_TRANS(t, 0x60028)
#define XD_TRANS_MULT(t)                XD_TRANS(t, 0x6002c)
#define XD_PIPE_DATA_M1(t)              XD_TRANS(t, 0x60030)
#define   XD_TU_SIZE(x)                 (((u32)(x) - 1) << 25)
#define XD_PIPE_DATA_N1(t)              XD_TRANS(t, 0x60034)
#define XD_PIPE_LINK_M1(t)              XD_TRANS(t, 0x60040)
#define XD_PIPE_LINK_N1(t)              XD_TRANS(t, 0x60044)
#define XD_PIPE_CRC_CTL(p)              XD_TRANS(p, 0x60050)
#define   XD_PIPE_CRC_ENABLE            (1u << 31)
#define   XD_PIPE_CRC_SOURCE_DMUX       (4u << 28)
#define XD_PIPE_CRC_RES(p)              XD_TRANS(p, 0x60064)
#define XD_TRANS_SET_CONTEXT_LATENCY(t) XD_TRANS(t, 0x6007c)
#define XD_TRANS_DP2_CTL(t)             XD_TRANS(t, 0x600a0)
#define XD_TRANS_DDI_FUNC_CTL(t)        XD_TRANS(t, 0x60400)
#define   XD_TRANS_DDI_FUNC_ENABLE      (1u << 31)
#define   XD_TRANS_DDI_SELECT_PORT(port) (((u32)(port) + 1) << 27)
#define   XD_TRANS_DDI_PORT_MASK        (0xfu << 27)
#define   XD_TRANS_DDI_PORT_OF(v)       ((((v) >> 27) & 0xf) - 1)
#define   XD_TRANS_DDI_MODE_SELECT_MASK (7u << 24)
#define   XD_TRANS_DDI_MODE_SELECT_HDMI (0u << 24)
#define   XD_TRANS_DDI_MODE_SELECT_DVI  (1u << 24)
#define   XD_TRANS_DDI_MODE_SELECT_DP_SST (2u << 24)
#define   XD_TRANS_DDI_MODE_OF(v)       (((v) >> 24) & 7)
#define   XD_TRANS_DDI_BPC_8            (0u << 20)
#define   XD_TRANS_DDI_BPC_10           (1u << 20)
#define   XD_TRANS_DDI_PVSYNC           (1u << 17)
#define   XD_TRANS_DDI_PHSYNC           (1u << 16)
#define   XD_TRANS_DDI_HIGH_TMDS_CHAR_RATE (1u << 4)
#define   XD_TRANS_DDI_HDMI_SCRAMBLING  (1u << 0)
#define XD_TRANS_DDI_FUNC_CTL2(t)       XD_TRANS(t, 0x60404)
#define XD_TRANS_MSA_MISC(t)            XD_TRANS(t, 0x60410)
#define   XD_MSA_MISC_SYNC_CLOCK        (1u << 0)
#define   XD_MSA_MISC_8_BPC             (1u << 5)
#define   XD_MSA_MISC_10_BPC            (2u << 5)
#define XD_TRANS_VRR_CTL(t)             XD_TRANS(t, 0x60420)
/* the transcoder's data islands (infoframes and packets) on an HDMI output */
#define XD_HSW_TVIDEO_DIP_CTL(t)        XD_TRANS(t, 0x60200)
#define   XD_VIDEO_DIP_ENABLES          ((1u << 28) | (1u << 23) | (1u << 20) | (1u << 16) | (1u << 12) | (1u << 8) | \
                                         (1u << 4) | (1u << 0))    /* DRM, AS, VSC, GCP, AVI, VS, GMP, SPD */
#define   XD_VIDEO_DIP_ENABLE_GCP_HSW   (1u << 16)
#define   XD_VIDEO_DIP_ENABLE_AVI_HSW   (1u << 12)
#define XD_HSW_TVIDEO_DIP_GCP(t)        XD_TRANS(t, 0x60210)
#define XD_HSW_TVIDEO_DIP_AVI_DATA(t, i) XD_TRANS(t, 0x60220 + (i) * 4)
#define   XD_VIDEO_DIP_DATA_SIZE        32u
#define XD_DP_TP_CTL(t)                 XD_TRANS(t, 0x60540)
#define   XD_DP_TP_CTL_ENABLE           (1u << 31)
#define   XD_DP_TP_CTL_ENHANCED_FRAME_ENABLE (1u << 18)
#define   XD_DP_TP_CTL_LINK_TRAIN_MASK  (7u << 8)
#define   XD_DP_TP_CTL_LINK_TRAIN_PAT1  (0u << 8)
#define   XD_DP_TP_CTL_LINK_TRAIN_PAT2  (1u << 8)
#define   XD_DP_TP_CTL_LINK_TRAIN_IDLE  (2u << 8)
#define   XD_DP_TP_CTL_LINK_TRAIN_NORMAL (3u << 8)
#define   XD_DP_TP_CTL_LINK_TRAIN_PAT3  (4u << 8)
#define   XD_DP_TP_CTL_LINK_TRAIN_PAT4  (5u << 8)
#define XD_DP_TP_STATUS(t)              XD_TRANS(t, 0x60544)
#define   XD_DP_TP_STATUS_IDLE_DONE     (1u << 25)
#define XD_TRANS_CLK_SEL(t)             (0x46140 + (t) * 4)
#define   XD_TRANS_CLK_SEL_PORT(phy)    (((u32)(phy) + 1) << 28)
#define   XD_TRANS_CLK_SEL_OF(v)        (((v) >> 28) - 1)
#define XD_CHICKEN_TRANS(t)             ((t) == 0 ? 0x420c0 : (t) == 1 ? 0x420c4 : (t) == 2 ? 0x420c8 : 0x420d8)
#define   XD_HSW_FRAME_START_DELAY_MASK (3u << 27)
#define   XD_FECSTALL_DIS_DPTSTREAM_DPTTG (1u << 23)
#define XD_TRANSCONF(t)                 XD_TRANS(t, 0x70008)
#define   XD_TRANSCONF_ENABLE           (1u << 31)
#define   XD_TRANSCONF_STATE_ENABLE     (1u << 30)
/* pipe */
#define XD_PIPE(p, reg)                 ((reg) + (p) * 0x1000)
#define XD_PIPEDSL(p)                   XD_PIPE(p, 0x70000)
#define   XD_PIPEDSL_LINE_MASK          0xfffffu
#define XD_PIPE_ARB_CTL(p)              XD_PIPE(p, 0x70028)
#define   XD_PIPE_ARB_USE_PROG_SLOTS    (1u << 13)
#define XD_PIPE_MISC(p)                 XD_PIPE(p, 0x70030)
#define   XD_PIPE_MISC_PIXEL_ROUNDING_TRUNC (1u << 8)
#define   XD_PIPE_MISC_BPC_8            (0u << 5)
#define   XD_PIPE_MISC_BPC_10           (1u << 5)
#define XD_SKL_BOTTOM_COLOR(p)          XD_PIPE(p, 0x70034)
#define XD_PIPE_CHICKEN(p)              XD_PIPE(p, 0x70038)
#define   XD_UNDERRUN_RECOVERY_ENABLE_DG2 (1u << 30)
#define   XD_PIXEL_ROUNDING_TRUNC_FB_PASSTHRU (1u << 15)
#define   XD_DG2_RENDER_CCSTAG_4_3_EN   (1u << 12)
#define   XD_PER_PIXEL_ALPHA_BYPASS_EN  (1u << 7)
#define XD_PIPE_FRMCOUNT(p)             XD_PIPE(p, 0x70040)
#define XD_PIPE_STATUS(p)               XD_PIPE(p, 0x70058)
#define   XD_PIPE_STATUS_UNDERRUN       (1u << 31)
#define   XD_PIPE_STATUS_SOFT_UNDERRUN  (1u << 28)
#define   XD_PIPE_STATUS_HARD_UNDERRUN  (1u << 27)
#define   XD_PIPE_STATUS_PORT_UNDERRUN  (1u << 26)
#define XD_WM_LINETIME(p)               (0x45270 + (p) * 4)
#define XD_GAMMA_MODE(p)                (0x4a480 + (p) * 0x800)
#define XD_PIPE_CSC_MODE(p)             (0x49028 + (p) * 0x100)
/* pipe scaler 1 */
#define XD_PS_PWR_GATE(p)               (0x68160 + (p) * 0x800)
#define XD_PS_WIN_POS(p)                (0x68170 + (p) * 0x800)
#define XD_PS_WIN_SZ(p)                 (0x68174 + (p) * 0x800)
#define XD_PS_CTRL(p)                   (0x68180 + (p) * 0x800)
#define   XD_PS_SCALER_EN               (1u << 31)
#define XD_PS_VPHASE(p)                 (0x68188 + (p) * 0x800)
#define XD_PS_HPHASE(p)                 (0x68194 + (p) * 0x800)
#define   XD_PS_Y_PHASE(x)              ((u32)(x) << 16)
#define   XD_PS_UV_RGB_PHASE(x)         ((u32)(x))
#define   XD_PS_PHASE_TRIP              1u
/* primary plane, cursor */
#define XD_CURCNTR(p)                   XD_PIPE(p, 0x70080)
#define   XD_MCURSOR_ARB_SLOTS(x)       ((u32)(x) << 28)
#define   XD_MCURSOR_MODE_128_ARGB_AX   0x22u
#define   XD_MCURSOR_MODE_256_ARGB_AX   0x23u
#define   XD_MCURSOR_MODE_64_ARGB_AX    0x27u
#define XD_CURBASE(p)                   XD_PIPE(p, 0x70084)
#define XD_CURPOS(p)                    XD_PIPE(p, 0x70088)
#define   XD_CURSOR_POS_Y_SIGN          (1u << 31)
#define   XD_CURSOR_POS_X_SIGN          (1u << 15)
#define XD_CUR_FBC_CTL(p)               XD_PIPE(p, 0x700a0)
#define XD_CUR_WM(p, level)             XD_PIPE(p, 0x70140 + (level) * 4)
#define XD_CUR_WM_TRANS(p)              XD_PIPE(p, 0x70168)
#define XD_CUR_BUF_CFG(p)               XD_PIPE(p, 0x7017c)
#define XD_PLANE_CTL(p)                 XD_PIPE(p, 0x70180)
#define   XD_PLANE_CTL_ENABLE           (1u << 31)
#define   XD_PLANE_CTL_ARB_SLOTS(x)     ((u32)(x) << 28)
#define   XD_PLANE_CTL_FORMAT_MASK      (0xfu << 24)
#define   XD_PLANE_CTL_FORMAT_XRGB_2101010 (2u << 24)
#define   XD_PLANE_CTL_FORMAT_XRGB_8888 (4u << 24)
#define   XD_PLANE_CTL_TILED_MASK       (7u << 10)
#define   XD_PLANE_CTL_TILED_LINEAR     (0u << 10)
#define   XD_PLANE_CTL_TILED_4          (5u << 10)
#define XD_PLANE_STRIDE(p)              XD_PIPE(p, 0x70188)
#define XD_PLANE_POS(p)                 XD_PIPE(p, 0x7018c)
#define XD_PLANE_SIZE(p)                XD_PIPE(p, 0x70190)
#define XD_PLANE_KEYVAL(p)              XD_PIPE(p, 0x70194)
#define XD_PLANE_KEYMSK(p)              XD_PIPE(p, 0x70198)
#define XD_PLANE_SURF(p)                XD_PIPE(p, 0x7019c)
#define XD_PLANE_KEYMAX(p)              XD_PIPE(p, 0x701a0)
#define XD_PLANE_SURFLIVE(p)            XD_PIPE(p, 0x701ac)     /* what the plane scans out from now */
#define   XD_PLANE_SURF_ADDR_MASK       0xfffff000u
#define   XD_PLANE_KEYMAX_ALPHA(a)      ((u32)(a) << 24)
#define XD_PLANE_OFFSET(p)              XD_PIPE(p, 0x701a4)
#define XD_PLANE_AUX_DIST(p)            XD_PIPE(p, 0x701c0)
#define XD_PLANE_COLOR_CTL(p)           XD_PIPE(p, 0x701cc)
#define   XD_PLANE_COLOR_PLANE_GAMMA_DISABLE (1u << 13)
#define XD_PLANE_WM(p, level)           XD_PIPE(p, 0x70240 + (level) * 4)
#define   XD_PLANE_WM_EN                (1u << 31)
#define   XD_PLANE_WM_LINES(x)          ((u32)(x) << 14)
#define XD_PLANE_WM_TRANS(p)            XD_PIPE(p, 0x70268)
#define XD_PLANE_BUF_CFG(p)             XD_PIPE(p, 0x7027c)
#define   XD_PLANE_BUF_END(x)           ((u32)(x) << 16)
#define   XD_PLANE_BUF_START(x)         ((u32)(x))
#define XD_PLANE_CTL_N(p, n)            (XD_PLANE_CTL(p) + (n) * 0x100)    /* planes 2 and up: n = 1.. */
#define XD_PLANE_SURF_N(p, n)           (XD_PLANE_SURF(p) + (n) * 0x100)

/* --- the card's ports ------------------------------------------------------------------------------------------ */
/*
 * A DG2 has five: A, B, C, D and one Type-C style port (TC1). The display engine numbers D as its eighth port
 * (the register blocks of ports 3 to 6 are the Type-C ports of other chips), while its PHY is the fourth.
 */
enum xe_port_id { XE_PORT_A, XE_PORT_B, XE_PORT_C, XE_PORT_D, XE_PORT_TC1, XE_PORT_COUNT };

struct xe_port_desc {
    char name[4];
    u8 ddi;                     /* index of DDI_BUF_CTL, of TRANS_DDI_FUNC_CTL's port select, of the AUX channel
                                   and of the port's two power wells */
    u8 phy;                     /* index of the Synopsys PHY, of its PLL and of TRANS_CLK_SEL's select */
    u8 hpd_ddi;                 /* hot-plug pin on the DDI register, or 0xff: the pin is TC pin 0 */
    u8 vbt_dp, vbt_hdmi;        /* the configuration table's names for it (DVO_PORT_DPx, DVO_PORT_HDMIx) */
    u8 ddc_pin;                 /* its DDC pins' number on the I2C controller when the table names none */
};
extern const struct xe_port_desc xe_port_descs[XE_PORT_COUNT];

/* --- modes ----------------------------------------------------------------------------------------------------- */
#define XE_MODE_PHSYNC      (1u << 0)
#define XE_MODE_PVSYNC      (1u << 1)
#define XE_MODE_INTERLACE   (1u << 2)   /* such modes are parsed and never offered */
#define XE_MODE_PREFERRED   (1u << 3)   /* the first detailed timing of the EDID */

struct xe_mode {
    u32 clock;                  /* pixel clock, kHz */
    u16 hdisplay, hsync_start, hsync_end, htotal;
    u16 vdisplay, vsync_start, vsync_end, vtotal;
    u32 flags;
};

static inline u32 xe_mode_refresh_mhz(const struct xe_mode *m)
{
    const u64 px = (u64)m->htotal * m->vtotal;

    return px ? (u32)(((u64)m->clock * 1000000ull + px / 2) / px) : 0;
}

/* What pipe scaler 1 takes of a framebuffer that is not the mode's size (xe_display_modeset): this wide and high at
 * most, shrunk by less than three each way. */
#define XE_SCALER_MAX_WIDTH     5120u
#define XE_SCALER_MAX_HEIGHT    4320u

#define XE_EDID_BLOCK       128
#define XE_EDID_MAX_BLOCKS  4
#define XE_MAX_MODES        32

struct xe_edid_info {
    char name[14];              /* the monitor's name, "" when it gives none */
    u16 manufacturer, product;
    u8  width_cm, height_cm;
    u8  bpc;                    /* bits a colour the panel says it takes (0: it does not say) */
    u8  extensions;             /* blocks the base block announces */
    bool hdmi;                  /* a CTA extension with HDMI's vendor block: an HDMI monitor, not a DVI one */
    bool hdmi2;                 /* ... and HDMI Forum's block: an HDMI 2.0 monitor */
    bool scdc;                  /* HDMI Forum's block says the monitor has the status registers (SCDC) */
    bool scramble;              /* ... and can be sent scrambled TMDS (that block names a highest TMDS rate) */
    bool scramble_low;          /* ... at 340 MHz and below as well (LTE_340Mcsc_scramble) */
    bool rgb_qs;                /* its video capability block: the RGB range can be chosen by the AVI infoframe's Q */
    u32 max_tmds;               /* kHz of TMDS clock the HDMI blocks allow, 0: they do not say */
    struct xe_mode modes[XE_MAX_MODES];
    u32 nmodes;
};

/* xe_edid.c: plain parsing, no card */
bool xe_edid_block_valid(const u8 *block);
int  xe_edid_parse(const u8 *edid, size_t len, struct xe_edid_info *out);
u8   xe_edid_cta_vic(const struct xe_mode *m);     /* the CTA-861 number of a mode's timing, 0: none this code knows */

/* --- what the configuration table says about a port ------------------------------------------------------------ */
struct xe_vbt_port {
    bool present;
    bool dp, hdmi;
    bool lane_reversal;
    u8   aux_ch;                /* AUX channel register index */
    u8   max_lanes;             /* 0: no limit given */
    u32  max_rate;              /* kHz of the link, 0: no limit given */
    u8   ddc_pin;               /* the DDC pins' number on the I2C controller (GMBUS) */
    s8   hdmi_level;            /* the row of the transmitter table an HDMI output takes, -1: the table's default */
    u32  hdmi_max_tmds;         /* kHz, 0: no limit given */
    u8   child[40];             /* the table's entry for the port as it was read (for the log) */
    u8   child_len;
    u16  bdb;                   /* the version of the table's data block it was read from */
};

/* xe_vbt.c */
int  xe_vbt_parse(const u8 *vbt, size_t len, struct xe_vbt_port ports[XE_PORT_COUNT], char *why, size_t why_len);

/* --- HDMI ------------------------------------------------------------------------------------------------------ */
/* A TMDS clock this driver can put on an HDMI port (at 8 bits a colour the TMDS clock is the pixel clock). */
#define XE_HDMI_MIN_TMDS        25000u
#define XE_HDMI_SCRAMBLE_ABOVE  340000u         /* above: HDMI 2.0, scrambled, the TMDS clock a fortieth of the bit rate */
#define XE_HDMI_SOURCE_MAX_TMDS 600000u         /* what the port does (intel_hdmi_source_max_tmds_clock, display 13) */

/* One setting of a Synopsys PHY's PLL (MPLLB): the register words Linux's tables give, and the clock, kHz. */
struct xe_mpllb_state {
    u32 clock;
    u32 cp, div, div2, fracn1, fracn2, sscen, sscstep;
};

/* xe_hdmi.c */
const struct xe_mpllb_state *xe_hdmi_pll_state(u32 clock);
unsigned int xe_hdmi_pll_states(const struct xe_mpllb_state **states);
void xe_hdmi_pll_compute(u32 clock, struct xe_mpllb_state *out);
bool xe_hdmi_pll(u32 clock, struct xe_mpllb_state *out);
u32  xe_mpllb_clock(const struct xe_mpllb_state *s);
bool xe_hdmi_scrambled(const struct xe_vbt_port *vbt, const struct xe_edid_info *info, u32 clock);
u32  xe_hdmi_max_tmds(const struct xe_vbt_port *vbt, const struct xe_edid_info *info);
bool xe_hdmi_clock_ok(const struct xe_vbt_port *vbt, const struct xe_edid_info *info, u32 clock);
unsigned int xe_hdmi_level(const struct xe_vbt_port *vbt);
/* The AVI infoframe for RGB at full range of mode m to that monitor, as the DIP registers take it (header, a hole,
 * the checksum and the 13 data bytes: 18 bytes, 32 written) */
#define XE_HDMI_AVI_BYTES       18u
void xe_hdmi_avi_infoframe(const struct xe_edid_info *info, const struct xe_mode *m, u8 out[XE_HDMI_AVI_BYTES]);

/* --- DisplayPort ----------------------------------------------------------------------------------------------- */
#define XE_DP_MAX_LANES     4
#define XE_DPCD_RECEIVER_CAP 16

struct xe_dp_sink {
    u8  dpcd[XE_DPCD_RECEIVER_CAP];
    u32 max_rate;               /* kHz: 162000, 270000, 540000 or 810000 */
    u8  max_lanes;
    bool enhanced_framing, tps3, tps4, downspread;
};

struct xe_dp_link {
    u32 rate;                   /* kHz */
    u8  lanes;
    u8  vswing[XE_DP_MAX_LANES], preemph[XE_DP_MAX_LANES];     /* what the training ended on */
    u8  pattern;                /* the equalisation pattern used: 2, 3 or 4 */
    u8  cr_tries, eq_tries;
    u8  status[6];              /* DPCD 0x202..0x207 as last read */
    bool trained;
};

/* --- the state ------------------------------------------------------------------------------------------------- */
struct xe_display_port {
    struct xe_vbt_port vbt;
    bool connected;             /* hot-plug pin live */
    bool dp_sink;               /* a DisplayPort receiver answered on the AUX channel */
    bool hdmi_sink;             /* an HDMI (or DVI) monitor's EDID came over the DDC pins */
    struct xe_dp_sink sink;
    u8   edid[XE_EDID_BLOCK * XE_EDID_MAX_BLOCKS];
    u32  edid_len;
    struct xe_edid_info info;
    u32  changes;               /* looks that found another monitor here than the look before, or none where one was */
    u8   silent;                /* looks in a row at which a lit port's monitor did not answer (xe_display_detect_port) */
};

/*
 * What the hot-plug pins say, a bit per enum xe_port_id (xe_display_hpd_look). `live` is the pin now. The two
 * pulses are what the card latched since the last look: a long one is a monitor that came, went, or took its pin
 * away for a moment to be read anew; a short one is a monitor asking to be looked at (its link is in trouble).
 */
struct xe_display_hpd {
    u32 live, pulse_long, pulse_short;
    u32 pins;                   /* the pins alone: `live` without the ports taken as up by hand or found over DDC */
    u32 ddc;                    /* HDMI ports whose pin is down and whose monitor answers on the DDC pins */
    u32 ctl_ddi, ctl_tc;        /* the two control registers as they were read, for the report */
};

struct xe_display_fb {
    u64 vram_offset;            /* where in video memory */
    u64 bytes;                  /* whole pages */
    u32 ggtt;                   /* where the display engine finds it */
    u32 width, height, stride;
    bool fixed;                 /* video memory the caller named (a firmware's framebuffer): not this code's to free */
};

struct xe_display_wm {
    u16 blocks, lines, min_ddb;
    u16 ddb_start, ddb_end;     /* the plane's share of the data buffer, end exclusive */
};

/*
 * A client's buffer the plane of a head can be pointed at, instead of the head's own framebuffer (ArcXe 0.22.0):
 * a frame the card drew is then shown where it was drawn, and nobody copies it. The buffer is video memory of one
 * piece, linear, 32 bits a pixel, with rows the plane takes (a multiple of 64 bytes); it is held, and mapped at a
 * place of its own in the global GTT, from the pin to the unpin. The places are a fixed few ranges that are given
 * out again: the global GTT's allocator gives nothing back.
 */
#define XE_SCANOUT_SLOTS        24              /* (a display's surfaces are four at a time, seen on macOS 26.7.3:
                                                   four displays' and some to spare; 16 until ArcXe 0.30.0) */
#define XE_SCANOUT_SLOT_BYTES   (64u << 20)     /* 5120 x 2880 x 4 fits, as a head's own framebuffer */

struct xe_bo;
struct xe_scanout {
    struct xe_bo *bo;           /* held; NULL: the slot is free */
    u64 vram_offset;            /* of the first pixel, in video memory */
    u64 bytes;                  /* mapped: whole pages */
    u32 width, height, stride;
    u8  tiling;                 /* 0: linear, 1: Tile4 (I915_FORMAT_MOD_4_TILED) */
    bool dying;                 /* let go of by its owner while a plane showed it: held until no plane does */
};

/*
 * The cursor plane of a head: the pointer as the display engine itself draws it over whatever the primary plane
 * shows. Its picture is system memory in the global GTT, 64, 128 or 256 pixels square, ARGB with the colours
 * already multiplied by alpha (what the plane wants).
 */
#define XE_CURSOR_MAX           256u
#define XE_CURSOR_BYTES         (XE_CURSOR_MAX * XE_CURSOR_MAX * 4u)    /* one picture: 256 KiB */

struct xe_display_cursor {
    /* two pictures' worth of video memory the CPU reaches (the display engine of a discrete card scans out of
     * video memory only), mapped once: a new picture is written into the one the plane does not show */
    u64  vram_offset;
    u32 *cpu;                   /* NULL until the first picture comes */
    u32  ggtt;
    u8   which;                 /* the half the plane shows: 0 or 1 */
    u32  size;                  /* the picture's side now: 64, 128 or 256; 0: no picture */
    s32  x, y;                  /* its top left corner, in the framebuffer's pixels (may be off it) */
    bool visible;               /* wanted */
    bool on;                    /* the plane is switched on */
    u32  images, moves, shown, hidden;      /* for the report */
};

/*
 * A head: one pipe with its transcoder, lighting one port. Which pipe a head is never changes (xe_display.c,
 * head_pipes): head 0 is pipe A, head 1 is pipe C, head 2 is pipe D, head 3 is pipe B.
 */
#define XE_DISPLAY_HEADS    4

/* what to light */
struct xe_display_request {
    int  port;                  /* enum xe_port_id, or -1: the first port with a monitor no other head has, DisplayPort
                                   before HDMI (xe_display_auto_port) */
    u32  width, height;         /* 0: the monitor's preferred mode; else the mode of that size (and refresh) */
    u32  refresh_hz;            /* 0: the highest the list has for that size, up to 60 Hz if there is one */
    u32  fb_width, fb_height;   /* 0: the mode's size; else a framebuffer of this size, scaled to the mode */
    u8   bpc;                   /* 0 or 8: 8 bits a colour; 10 */
    u32  max_rate;              /* 0: no limit beyond the sink's and the table's; else kHz */
    u8   max_lanes;             /* 0: no limit */
    bool plane_off;             /* leave the plane off: the caller paints the framebuffer, then xe_display_plane_on */
    u32  mode_index;            /* 0: choose by size and refresh; else the monitor's mode of this number, from 1 */
    /*
     * The framebuffer in a place the caller names instead of one allocated here: fb_capacity bytes of video memory
     * at fb_vram_offset that are kept out of the allocator (the range a firmware's picture was reserved with). The
     * picture a framebuffer driver adopted there, and everybody's mappings of it, then stay where they are over a
     * mode set. A mode whose framebuffer does not fit is refused before anything is touched.
     */
    bool fb_fixed;
    u64  fb_vram_offset, fb_capacity;
    /* HDMI, by hand: the transmitter row (+1; 0: the table's), and DVI instead of HDMI mode to an HDMI monitor */
    u8   hdmi_level_plus1;
    bool hdmi_dvi;
};

/* what a head showed when the card went to sleep, to be lit the same way at wake (xe_display_suspend) */
struct xe_display_resume {
    bool lit;
    bool fb_owned;              /* its framebuffer was allocated by the mode set, not a place it was given */
    bool flipped;               /* it showed a client's buffer, in this slot */
    bool was_asleep;            /* powered down by display sleep before system sleep: stay dark until display wake */
    u8   flip_slot;
    struct xe_display_request req;
};

struct xe_display_head {
    bool active;
    bool asleep;                /* powered down for display sleep (kPowerDoze): preserved in sleep_saved */
    u8   pipe;                  /* the pipe and transcoder this head is */
    u8   port;                  /* enum xe_port_id */
    u8   bpc;                   /* 8 or 10 */
    bool hdmi;                  /* the port sends TMDS, not DisplayPort: there is no link */
    bool hdmi_mode;             /* ... in HDMI mode, with an AVI infoframe and the general control packet (else DVI) */
    bool hdmi_scrambling;       /* ... scrambled (HDMI 2.0), which the monitor was told over its status registers */
    bool hdmi_high_ratio;       /* ... with the TMDS clock a fortieth of the bit rate (a TMDS rate above 340 MHz) */
    u8 scdc_said;               /* 1 + the SCDC status flags the log last had of this head's monitor (0: none yet):
                                   a scrambled head is checked every other second, and says a status once */
    u8   hdmi_level;            /* the transmitter table's row it was lit with */
    u8   avi[XE_HDMI_AVI_BYTES];    /* the AVI infoframe sent (HDMI mode) */
    struct xe_mode mode;
    struct xe_dp_link link;
    struct xe_display_fb fb;
    struct xe_display_wm wm;
    /* the head's blocks of its memory bus's data buffer, [start, start + count), and the slices that are powered
     * for them, as the mode set that lit it found them (xe_display.c, head_ddb) */
    u16  ddb_start, ddb_count;
    u8   slices;
    bool scaled;                /* the framebuffer is not the mode's size: pipe scaler 1 fits it */
    u32  data_m, data_n, link_m, link_n;

    /* the framebuffer's place in the global GTT: one range, kept for good and re-pointed at each framebuffer */
    u32  ggtt_base, ggtt_bytes;
    /*
     * A place of this head's own in video memory for framebuffers of any mode (xe_display_place): what a head
     * that never had a firmware's framebuffer gives a framebuffer driver to keep mapped over its mode sets.
     */
    u64  place_offset, place_bytes;
    u32  last_frame_count;      /* PIPE_FRMCOUNT when last looked at */

    /* what the plane shows instead of fb: a scanout (xe_display_flip), until a mode set or xe_display_unflip */
    bool flipped;
    bool flip_tiled;            /* true if PLANE_CTL currently has XD_PLANE_CTL_TILED_4 set */
    bool fb_10bit;              /* true: XRGB_2101010 primary plane format (opt-in via arcxefb10bit=1) */
    u8   flip_slot;
    u32  flip_surf;             /* the address PLANE_SURF was last given: fb.ggtt, or the scanout's */
    u32  flips, unflips;
    struct xe_display_cursor cursor;
    struct xe_display_wm cursor_wm;
    u32  latency_us;            /* the memory latency the head's watermarks were computed with */
    struct xe_display_resume sleep_saved;   /* preserved across display sleep (xe_display_head_power) */
};

struct xe_display {
    bool supported;             /* the PCI ID's display engine is one this code knows */
    bool hw_ready;              /* power well 1, the core clock and the data buffer are up */
    bool took_over;             /* a pipe somebody else had lit was switched off first */
    bool vbt_valid;
    u16  vbt_size;
    u32  cdclk;                 /* kHz, 0: the core clock's PLL is off */
    u32  phy_failed;            /* a bit per PHY whose calibration did not finish */
    struct xe_display_port ports[XE_PORT_COUNT];

    /* what is lit */
    struct xe_display_head head[XE_DISPLAY_HEADS];

    /* clients' buffers a plane can show (xe_display_scanout_pin); a slot's place in the global GTT is kept for good */
    struct xe_scanout scanout[XE_SCANOUT_SLOTS];
    u32  scanout_ggtt[XE_SCANOUT_SLOTS];
    u32  scanout_pins, scanout_unpins, scanout_refused, scanout_deferred;

    /* counts, for the report */
    u32  modesets, modeset_failures, aux_transfers, aux_retries, aux_failures, train_failures;
    u32  gmbus_transfers, gmbus_naks, gmbus_timeouts;
    u32  scdc_retold;           /* a monitor told again that its TMDS is scrambled, having forgotten it as it woke */
    u32  hpd_isr;               /* SDEISR as the pins were last looked at (every pin, the table's ports or not) */
    u32  hpd_force;             /* ports whose pin is taken as up whatever it says (by hand: a monitor whose pin stays
                                   down, as Linux's connector forced "on"); a bit per enum xe_port_id */
    /* HDMI ports whose pin is down while a monitor answers on their DDC pins (xe_display_ddc_probe), a bit per
     * enum xe_port_id; probes in a row a port did not answer; the pins when last read; looks and probes made */
    u32  ddc_seen, ddc_pins_were, ddc_looks, ddc_probes;
    u8   ddc_miss[XE_PORT_COUNT];
    u32  cdclk_live_changes;    /* the core clock raised while another head's pipe ran */
    bool split_ab;              /* pipe A has slice 1 of the data buffer alone, so that pipe B (head 3) can have slice 2
                                   beside it: from the start where four heads are configured, else from the first time
                                   head 3 is lit (xe_display.c) */
    int  last_error;

    /* display interrupts (GEN11_DISPLAY_INT_CTL, per-pipe VBLANK / FLIP_DONE, south HPD) */
    bool irq_enabled;
    u32  irq_vblank_mask;       /* bit per head whose VBLANK IRQ is unmasked */
    u32  irq_vblank[XE_DISPLAY_HEADS];
    u32  irq_flip[XE_DISPLAY_HEADS];
    u64  irq_vblank_us[XE_DISPLAY_HEADS];
    u32  irq_hpd;
    u32  irq_hpd_pending;
    void (*irq_cb)(void *ctx, u32 vblank_heads, u32 flip_heads, bool hpd);
    void *irq_ctx;
};

/* xe_display.c */
int  xe_display_init(struct xe_device *xe);
int  xe_display_detect(struct xe_device *xe);
int  xe_display_detect_port(struct xe_device *xe, unsigned int port);
u64  xe_display_monitor_key(const struct xe_device *xe, unsigned int port);
int  xe_display_link_check(struct xe_device *xe, unsigned int head);
int  xe_display_modeset(struct xe_device *xe, unsigned int head, const struct xe_display_request *req);
void xe_display_set_fb_10bit(struct xe_device *xe, bool on);
int  xe_display_head_power(struct xe_device *xe, unsigned int head, bool on);
void xe_display_head_off(struct xe_device *xe, unsigned int head);
void xe_display_disable(struct xe_device *xe);
void xe_display_fini(struct xe_device *xe);
int  xe_display_plane_on(struct xe_device *xe, unsigned int head);
int  xe_display_check(struct xe_device *xe, unsigned int head, u32 wait_ms);
int  xe_display_place(struct xe_device *xe, unsigned int head, u64 bytes, u64 *offset);
#define XE_HEAD_PLACE_BYTES     (32ull << 20)   /* a head's part of a kept place that holds more than one (3840 x 2160) */
bool xe_display_kept_place(const struct xe_device *xe, unsigned int head, u64 *start, u64 *bytes);
int  xe_display_boot_port(const struct xe_device *xe);
bool xe_display_port_usable(const struct xe_display_port *port);
int  xe_display_auto_port(const struct xe_display *d, const struct xe_display_head *h);
const struct xe_mode *xe_display_pick_mode(const struct xe_edid_info *info, u32 width, u32 height, u32 refresh_hz);
bool xe_display_mode_possible(const struct xe_device *xe, unsigned int port, const struct xe_mode *mode);
u64  xe_display_fb_bytes(u32 width, u32 height, u32 *stride);
bool xe_display_mode_fits(u32 clock, u32 bpp, u32 rate, u32 lanes);
void xe_display_compute_m_n(u32 bpp, u32 lanes, u32 pixel_clock, u32 link_clock, u32 *data_m, u32 *data_n,
                            u32 *link_m, u32 *link_n);
int  xe_display_compute_wm(const struct xe_mode *mode, u32 fb_width, u32 ddb_blocks, struct xe_display_wm *wm);
u32  xe_display_cdclk_for(u32 pixel_rate_khz, u16 *waveform);
u32  xe_display_max_pixel_rate(void);
/* frames shown where they were drawn (ArcXe 0.22.0) */
int  xe_display_scanout_check(const struct xe_bo *bo, u64 bo_offset, u32 width, u32 height, u32 stride);
int  xe_display_scanout_pin(struct xe_device *xe, struct xe_bo *bo, u64 bo_offset, u32 width, u32 height, u32 stride);
int  xe_display_scanout_pin_tiled(struct xe_device *xe, struct xe_bo *bo, u64 bo_offset, u32 width, u32 height,
                                  u32 stride, u8 tiling);
void xe_display_scanout_unpin(struct xe_device *xe, unsigned int slot);
void xe_display_scanout_fini(struct xe_device *xe);
int  xe_display_flip(struct xe_device *xe, unsigned int head, unsigned int slot);
int  xe_display_flip_done(struct xe_device *xe, unsigned int head);
void xe_display_unflip(struct xe_device *xe, unsigned int head, bool wait);
int  xe_display_scanout_showable(const struct xe_device *xe, unsigned int slot);
/* the cursor plane */
u32  xe_display_cursor_side(u32 w, u32 h);
void xe_display_cursor_convert(u32 *dst, u32 side, const u32 *image, u32 w, u32 h);
u32  xe_display_cursor_pos(s32 x, s32 y);
bool xe_display_cursor_on_screen(s32 x, s32 y, u32 side, u32 fb_width, u32 fb_height);
int  xe_display_cursor_image(struct xe_device *xe, unsigned int head, const u32 *image, u32 w, u32 h);
int  xe_display_cursor_move(struct xe_device *xe, unsigned int head, s32 x, s32 y, bool visible);
/* sleep and wake (xe_pm.c) */
void xe_display_suspend(struct xe_device *xe, struct xe_display_resume *heads);
int  xe_display_resume(struct xe_device *xe, const struct xe_display_resume *heads, u32 *lit);
/* display interrupts (xe_irq.c) */
void xe_display_irq_reset(struct xe_device *xe);
void xe_display_irq_postinstall(struct xe_device *xe);
void xe_display_irq_enable_head(struct xe_device *xe, unsigned int head);
void xe_display_irq_disable_head(struct xe_device *xe, unsigned int head);
bool xe_display_irq_handle(struct xe_device *xe);

/* xe_display_hw.c: power, clocks, data buffer, hot-plug, the configuration table */
int  xe_display_hw_init(struct xe_device *xe);
void xe_display_hw_fini(struct xe_device *xe);
int  xe_display_power_well(struct xe_device *xe, u32 reg, unsigned int idx, bool on, bool fixed_delay, const char *name);
int  xe_display_set_cdclk(struct xe_device *xe, u32 cdclk);
int  xe_display_dbuf_slices(struct xe_device *xe, u32 mask);
u32  xe_display_hpd_live(struct xe_device *xe);
bool xe_display_ddc_probe(struct xe_device *xe, unsigned int port);
void xe_hex(char *out, const u8 *in, unsigned int n, char sep);
bool xe_display_hpd_look(struct xe_device *xe, struct xe_display_hpd *out);
int  xe_display_read_vbt(struct xe_device *xe);

/* xe_dp.c: the AUX channel, the receiver's capabilities, EDID, link training, the PHY */
int  xe_dp_aux_native_read(struct xe_device *xe, unsigned int aux_ch, u32 addr, u8 *buf, unsigned int len);
int  xe_dp_aux_native_write(struct xe_device *xe, unsigned int aux_ch, u32 addr, const u8 *buf, unsigned int len);
int  xe_dp_read_sink(struct xe_device *xe, unsigned int aux_ch, struct xe_dp_sink *sink);
int  xe_dp_read_edid(struct xe_device *xe, unsigned int aux_ch, u8 *edid, u32 max, u32 *len);
int  xe_dp_mpllb_enable(struct xe_device *xe, unsigned int phy, u32 rate);
int  xe_mpllb_enable(struct xe_device *xe, unsigned int phy, const struct xe_mpllb_state *s);
void xe_dp_mpllb_disable(struct xe_device *xe, unsigned int phy);
void xe_snps_set_level(struct xe_device *xe, unsigned int phy, unsigned int level);
int  xe_dp_link_train(struct xe_device *xe, enum xe_port_id port, unsigned int transcoder,
                      const struct xe_dp_sink *sink, struct xe_dp_link *link);
void xe_dp_link_stop(struct xe_device *xe, enum xe_port_id port, unsigned int transcoder);
int  xe_dp_edid_assemble(struct xe_device *xe, int (*read_block)(struct xe_device *xe, unsigned int bus,
                         unsigned int block, u8 *buf), unsigned int bus, u8 *edid, u32 max, u32 *len);

/* xe_gmbus.c: the DDC pins (I2C over the card's GMBUS controller): an HDMI monitor's EDID and its status registers */
#define XE_DDC_ADDR             0x50
#define XE_DDC_SEGMENT_ADDR     0x30
#define XE_SCDC_ADDR            0x54
int  xe_gmbus_read(struct xe_device *xe, unsigned int pin, u8 addr, u8 index, u8 *buf, unsigned int len);
int  xe_gmbus_write(struct xe_device *xe, unsigned int pin, u8 addr, const u8 *buf, unsigned int len);
int  xe_scdc_tmds_config(struct xe_device *xe, unsigned int pin, bool scrambling, bool high_ratio);
int  xe_gmbus_read_edid(struct xe_device *xe, unsigned int pin, u8 *edid, u32 max, u32 *len);
bool xe_gmbus_pin_valid(unsigned int pin);

#endif
