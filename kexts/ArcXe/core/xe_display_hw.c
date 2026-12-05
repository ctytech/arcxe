// SPDX-License-Identifier: MIT
/*
 * The display engine below a mode: its power wells, the core display clock, the data buffer and memory bus, the
 * hot-plug pins, and the card's configuration table read out of its flash.
 *
 * Follows Linux v6.12 drivers/gpu/drm/i915/display:
 *   intel_display_power.c       icl_display_core_init, icl_display_core_uninit, intel_pch_reset_handshake,
 *                               gen12_dbuf_slices_config, gen9_dbuf_slice_set, icl_mbus_init
 *   intel_display_power_well.c  hsw_power_well_enable, hsw_power_well_disable, gen9_wait_for_power_well_fuses
 *   intel_display_power_map.c   xelpd_power_wells_main (which well has fuses, which only a fixed delay)
 *   intel_cdclk.c               dg2_cdclk_table, bxt_set_cdclk, _bxt_set_cdclk, icl_cdclk_pll_enable,
 *                               dg2_cdclk_squash_program, bxt_cdclk_ctl, bxt_de_pll_readout, bxt_get_cdclk
 *   intel_snps_phy.c            intel_snps_phy_wait_for_calibration
 *   intel_hotplug_irq.c         icp_hpd_irq_setup (the detection half; no interrupt is unmasked here),
 *                               icp_ddi_port_hotplug_long_detect's live bits
 *   intel_bios.c                spi_oprom_get_vbt
 * Copyright (c) Intel Corporation.
 *
 * Differences from Linux: no reference counts (this driver lights one output and knows what it needs), no DMC
 * firmware and so no DC states, no interrupts (hot-plug is looked at when somebody asks), power well 2 is simply
 * kept on while the display engine is up.
 */
#include <string.h>
#include "xe_core.h"
#include "xe_display.h"

const struct xe_port_desc xe_port_descs[XE_PORT_COUNT] = {
    /* (the DDC pins: gmbus_pins_dg2 and dg1_encoder_to_ddc_pin, GMBUS_PIN_1_BXT .. GMBUS_PIN_4_CNP, _9_TC1_ICP) */
    [XE_PORT_A]   = { "A",   0, 0, 0,    10, 0,  1 },   /* DVO_PORT_DPA, DVO_PORT_HDMIA */
    [XE_PORT_B]   = { "B",   1, 1, 1,    7,  1,  2 },
    [XE_PORT_C]   = { "C",   2, 2, 2,    8,  2,  3 },
    [XE_PORT_D]   = { "D",   7, 3, 3,    9,  3,  4 },   /* PORT_D_XELPD */
    [XE_PORT_TC1] = { "TC1", 3, 4, 0xff, 13, 14, 9 },   /* DVO_PORT_DPF, DVO_PORT_HDMIF */
};

#define CDCLK_REF_KHZ   38400u
#define CDCLK_RATIO     34u             /* every DG2 frequency is squashed out of the one 1305.6 MHz VCO */

static const struct {
    u32 cdclk;
    u16 waveform;
} dg2_cdclk_table[] = {
    { 163200, 0x8888 }, { 204000, 0x9248 }, { 244800, 0xa4a4 }, { 285600, 0xa54a }, { 326400, 0xaaaa },
    { 367200, 0xad5a }, { 408000, 0xb6b6 }, { 448800, 0xdbb6 }, { 489600, 0xeeee }, { 530400, 0xf7de },
    { 571200, 0xfefe }, { 612000, 0xfffe }, { 652800, 0xffff },
};

static inline u32 rd(struct xe_device *xe, u32 reg) { return xe_os_read32(xe->os, reg); }
static inline void wr(struct xe_device *xe, u32 reg, u32 v) { xe_os_write32(xe->os, reg, v); }
static inline void rmw(struct xe_device *xe, u32 reg, u32 clr, u32 set)
{
    wr(xe, reg, (rd(xe, reg) & ~clr) | set);
}

/* Polls until (reg & mask) == want. 0, or -XE_ETIMEDOUT with the last value read in *last. */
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
        xe_os_udelay(timeout_us > 2000 ? 100 : 10);
    }
    if (last)
        *last = v;
    return 0;
}

/* The lowest frequency of the table that carries a pipe of this pixel rate, and its squash waveform. */
u32 xe_display_cdclk_for(u32 pixel_rate_khz, u16 *waveform)
{
    /*
     * A pipe needs half its pixel rate (intel_pixel_rate_to_cdclk on display version 10 and later). Linux
     * also keeps it above twice the audio bit clock (192 MHz); the same floor is kept here so that the card is
     * programmed as Linux programs it, though nothing here plays sound.
     */
    u32 need = (pixel_rate_khz + 1) / 2, i;

    if (need < 192000)
        need = 192000;
    for (i = 0; i < ARRAY_SIZE(dg2_cdclk_table); i++) {
        if (dg2_cdclk_table[i].cdclk >= need) {
            if (waveform)
                *waveform = dg2_cdclk_table[i].waveform;
            return dg2_cdclk_table[i].cdclk;
        }
    }
    return 0;
}

/* The highest pixel rate a pipe may have, kHz: twice the fastest core clock. */
u32 xe_display_max_pixel_rate(void)
{
    return 2 * dg2_cdclk_table[ARRAY_SIZE(dg2_cdclk_table) - 1].cdclk;
}

static unsigned int popcount16(u32 v)
{
    unsigned int n = 0;

    for (v &= 0xffff; v; v &= v - 1)
        n++;
    return n;
}

/* What the core clock is now: 0 when its PLL is off (the card then runs on the 19.2 MHz bypass). */
static u32 cdclk_readout(struct xe_device *xe)
{
    const u32 pll = rd(xe, XD_DE_PLL_ENABLE), squash = rd(xe, XD_CDCLK_SQUASH_CTL);
    u32 vco;

    if (!(pll & XD_DE_PLL_PLL_ENABLE) || !(pll & XD_DE_PLL_LOCK))
        return 0;
    vco = (pll & XD_DE_PLL_RATIO_MASK) * CDCLK_REF_KHZ;
    /* the divider after the VCO is 2 for every DG2 frequency; the squasher passes n of every 16 pulses */
    if (squash & XD_CDCLK_SQUASH_ENABLE)
        return vco / 2 * popcount16(squash) / 16;
    return vco / 2;
}

/* Only with every pipe off: Linux changes it under a running pipe in step with the vertical blank; this does not. */
int xe_display_set_cdclk(struct xe_device *xe, u32 cdclk)
{
    struct xe_display *d = &xe->display;
    u16 waveform = 0;
    u32 i, pll;

    for (i = 0; i < ARRAY_SIZE(dg2_cdclk_table); i++)
        if (dg2_cdclk_table[i].cdclk == cdclk)
            waveform = dg2_cdclk_table[i].waveform;
    if (!waveform)
        return -XE_EINVAL;
    if (d->cdclk == cdclk)
        return 0;

    pll = rd(xe, XD_DE_PLL_ENABLE);
    if ((pll & XD_DE_PLL_PLL_ENABLE) && (pll & XD_DE_PLL_RATIO_MASK) != CDCLK_RATIO) {
        /* somebody's PLL at another ratio: off first (icl_cdclk_pll_disable) */
        wr(xe, XD_DE_PLL_ENABLE, pll & ~XD_DE_PLL_PLL_ENABLE);
        if (wait_reg(xe, XD_DE_PLL_ENABLE, XD_DE_PLL_LOCK, 0, 1000, NULL))
            xe_err(xe, "display: the core clock's PLL did not unlock");
        pll = 0;
    }
    if (pll & XD_DE_PLL_PLL_ENABLE) {
        /* Wa_15010685871: with the PLL running, the squasher is switched off before anything else is touched */
        wr(xe, XD_CDCLK_SQUASH_CTL, 0);
    } else {
        wr(xe, XD_DE_PLL_ENABLE, CDCLK_RATIO);
        wr(xe, XD_DE_PLL_ENABLE, CDCLK_RATIO | XD_DE_PLL_PLL_ENABLE);
        if (wait_reg(xe, XD_DE_PLL_ENABLE, XD_DE_PLL_LOCK, XD_DE_PLL_LOCK, 1000, &pll)) {
            xe_err(xe, "display: the core clock's PLL did not lock (BXT_DE_PLL_ENABLE %#x)", pll);
            d->cdclk = 0;
            return -XE_ETIMEDOUT;
        }
    }
    wr(xe, XD_CDCLK_SQUASH_CTL, XD_CDCLK_SQUASH_ENABLE | XD_CDCLK_SQUASH_WINDOW_SIZE(0xf) | waveform);
    /* divide by one after the VCO's fixed two, no pipe to wait for, and the frequency in half megahertz less one */
    wr(xe, XD_CDCLK_CTL, XD_CDCLK_CD2X_PIPE_NONE | (((cdclk - 1000 + 250) / 500) & XD_CDCLK_FREQ_DECIMAL_MASK));

    d->cdclk = cdclk_readout(xe);
    if (d->cdclk != cdclk) {
        xe_err(xe, "display: the core clock reads back as %u kHz, not the %u kHz that was set", d->cdclk, cdclk);
        return -XE_EIO;
    }
    return 0;
}

static int wait_fuses(struct xe_device *xe, unsigned int pg, const char *name)
{
    u32 v;

    if (wait_reg(xe, XD_SKL_FUSE_STATUS, XD_FUSE_PG_DIST_STATUS(pg), XD_FUSE_PG_DIST_STATUS(pg), 1000, &v)) {
        xe_err(xe, "display: power gate %u (%s) did not report its fuses distributed (SKL_FUSE_STATUS %#x)",
               pg, name, v);
        return -XE_ETIMEDOUT;
    }
    return 0;
}

/*
 * One power well's request bit, and the wait for its state. `reg` is the main register (pipes and power well 2,
 * which also have fuses to wait for), the DDI one or the AUX one; an AUX well on DG2 has no state to watch and
 * gets a fixed delay instead.
 */
int xe_display_power_well(struct xe_device *xe, u32 reg, unsigned int idx, bool on, bool fixed_delay,
                          const char *name)
{
    const bool has_fuses = reg == XD_HSW_PWR_WELL_CTL2;
    u32 v;
    int ret;

    if (!on) {
        rmw(xe, reg, XD_PWR_WELL_REQ(idx), 0);
        if (!fixed_delay)
            (void)wait_reg(xe, reg, XD_PWR_WELL_STATE(idx), 0, 1000, NULL);    /* another requester may hold it */
        return 0;
    }
    if (has_fuses && idx == XD_PW_IDX_PW_1) {
        ret = wait_fuses(xe, 0, "PG0");
        if (ret)
            return ret;
    }
    rmw(xe, reg, 0, XD_PWR_WELL_REQ(idx));
    if (fixed_delay) {
        xe_os_usleep(600);
    } else if (wait_reg(xe, reg, XD_PWR_WELL_STATE(idx), XD_PWR_WELL_STATE(idx), 2000, &v)) {
        xe_err(xe, "display: power well %s did not come up (register %#x reads %#x)", name, reg, v);
        rmw(xe, reg, XD_PWR_WELL_REQ(idx), 0);
        return -XE_ETIMEDOUT;
    }
    if (has_fuses) {
        ret = wait_fuses(xe, idx + 1, name);
        if (ret)
            rmw(xe, reg, XD_PWR_WELL_REQ(idx), 0);
        return ret;
    }
    return 0;
}

/* Powers the data buffer's slices in `mask` and lets the others go (bit 0 = slice 1). */
int xe_display_dbuf_slices(struct xe_device *xe, u32 mask)
{
    unsigned int s;
    int ret = 0;

    for (s = 0; s < 4; s++) {
        const u32 reg = XD_DBUF_CTL_S(s);
        const bool on = mask & (1u << s);
        u32 v;

        rmw(xe, reg, XD_DBUF_POWER_REQUEST, on ? XD_DBUF_POWER_REQUEST : 0);
        xe_os_udelay(10);
        if (wait_reg(xe, reg, XD_DBUF_POWER_STATE, on ? XD_DBUF_POWER_STATE : 0, 1000, &v)) {
            xe_err(xe, "display: data buffer slice %u did not switch %s (DBUF_CTL %#x)", s + 1, on ? "on" : "off", v);
            ret = -XE_ETIMEDOUT;
        }
    }
    return ret;
}

/* Where the hot-plug pins themselves are: a bit per enum xe_port_id. */
static u32 hpd_pins(struct xe_device *xe)
{
    const u32 isr = rd(xe, XD_SDEISR);
    u32 live = 0;
    unsigned int p;

    xe->display.hpd_isr = isr;
    for (p = 0; p < XE_PORT_COUNT; p++) {
        const struct xe_port_desc *pd = &xe_port_descs[p];

        if (isr & (pd->hpd_ddi == 0xff ? XD_SDE_TC_HOTPLUG_DG2(0) : XD_SDE_DDI_HOTPLUG(pd->hpd_ddi)))
            live |= 1u << p;
    }
    return live;
}

/*
 * Which ports have something plugged in: a bit per enum xe_port_id. A port's hot-plug pin; a port whose pin is
 * taken as up by hand (hpd_force); and an HDMI port whose pin is down while a monitor answers on its DDC pins
 * (ddc_seen, kept up to date by xe_display_ddc_probe and by every look).
 */
u32 xe_display_hpd_live(struct xe_device *xe)
{
    const u32 pins = hpd_pins(xe);

    /* (where the pins were when anybody last looked: a look that finds one down that was up asks its DDC pins at
     * once, xe_display_hpd_look) */
    xe->display.ddc_pins_were = pins;
    return pins | ((xe->display.hpd_force | xe->display.ddc_seen) & ((1u << XE_PORT_COUNT) - 1));
}

/* An HDMI-only port with DDC pins this card has: one whose monitor can be asked whether it is there. */
static bool ddc_port(const struct xe_display *d, unsigned int p)
{
    const struct xe_vbt_port *v = &d->ports[p].vbt;

    return v->present && v->hdmi && !v->dp && xe_gmbus_pin_valid(v->ddc_pin);
}

/*
 * HDMI hot-plug where the pin does not tell (ArcXe 0.30.0). An HDMI monitor's pin is the monitor's to raise, through
 * the cable and the board's level shifter, and on the A750 this was written with two monitors never raised port C's
 * while their DDC pins answered and a head lit on the port reached them. Linux reads an HDMI port only while its pin
 * is up and leaves such a monitor to the user (video=...:e). This driver also asks the DDC pins: one byte of the
 * EDID's address (0x50), which a monitor's EEPROM answers from the port's own 5 V whether the monitor is on or not,
 * and which nothing answers on an empty connector (the controller sees no acknowledge and says so at once).
 *
 * Asked here for one port now (detection), and by a look (xe_display_hpd_look) once a second while the pin is down,
 * and at once when the pin has just gone down. One missed answer is not a monitor gone: two in a row are.
 */
#define XE_DDC_PROBE_LOOKS  4u          /* looks between two probes of a port whose pin is down: a second */
#define XE_DDC_GONE_PROBES  2u

bool xe_display_ddc_probe(struct xe_device *xe, unsigned int p)
{
    struct xe_display *d = &xe->display;
    u8 byte = 0;

    if (p >= XE_PORT_COUNT || !d->hw_ready || !ddc_port(d, p))
        return false;
    d->ddc_probes++;
    if (!xe_gmbus_read(xe, d->ports[p].vbt.ddc_pin, XE_DDC_ADDR, 0, &byte, 1)) {
        d->ddc_seen |= 1u << p;
        d->ddc_miss[p] = 0;
        return true;
    }
    if (d->ddc_miss[p] < 255)
        d->ddc_miss[p]++;
    if (d->ddc_miss[p] >= XE_DDC_GONE_PROBES)
        d->ddc_seen &= ~(1u << p);
    return (d->ddc_seen >> p) & 1;
}

/*
 * One look at the hot-plug pins, for a driver that takes no display interrupt: where each pin is now, and the
 * pulses the card latched on each since the last look (icp_irq_handler reads them the same way: the detect bits of
 * the two control registers are sticky and are cleared by writing them back). Only the ports the board has count.
 * A few register reads, and a write only when a pulse was latched; nothing here waits. False when there was
 * nothing to look at: the display engine is not up, or the card does not answer.
 */
bool xe_display_hpd_look(struct xe_device *xe, struct xe_display_hpd *out)
{
    struct xe_display *d = &xe->display;
    u32 ddi, tc, live, pins, ddi_seen = 0, tc_seen = 0, check = 0;
    unsigned int p, i;
    bool due;

    memset(out, 0, sizeof(*out));
    if (!d->hw_ready)
        return false;
    ddi = rd(xe, XD_SHOTPLUG_CTL_DDI);
    tc = rd(xe, XD_SHOTPLUG_CTL_TC);
    /* A card that is not on the bus reads all ones: that is no look, least of all "every pin is low". */
    if (ddi == ~0u || tc == ~0u || rd(xe, XD_SDEISR) == ~0u)
        return false;
    /*
     * The HDMI ports whose pin is down (xe_display_ddc_probe): asked over their DDC pins once a second, and at once
     * when the pin was up at the look before. A port whose pin is up is not asked, and what was known of it by DDC
     * is forgotten. Every other second a head that sends scrambled TMDS has its monitor's setting looked at, as a
     * pulse on the pin would have it looked at (a monitor that wakes late, or loses power for a moment, forgets
     * the setting and need not pulse its pin): `check` is reported as short pulses.
     */
    pins = hpd_pins(xe);
    due = ++d->ddc_looks % XE_DDC_PROBE_LOOKS == 0;
    for (p = 0; p < XE_PORT_COUNT; p++) {
        if (d->ddc_looks % (2 * XE_DDC_PROBE_LOOKS) == 0)
            for (i = 0; i < XE_DISPLAY_HEADS; i++)
                if (d->head[i].active && d->head[i].port == p && d->head[i].hdmi_scrambling)
                    check |= 1u << p;
        if (!ddc_port(d, p) || ((d->hpd_force >> p) & 1))
            continue;
        if ((pins >> p) & 1) {
            d->ddc_seen &= ~(1u << p);
            d->ddc_miss[p] = 0;
            continue;
        }
        if (due || ((d->ddc_pins_were >> p) & 1))
            (void)xe_display_ddc_probe(xe, p);
    }
    d->ddc_pins_were = pins;
    live = pins | ((d->hpd_force | d->ddc_seen) & ((1u << XE_PORT_COUNT) - 1));
    out->pins = pins;
    out->ddc = d->ddc_seen;
    out->ctl_ddi = ddi;
    out->ctl_tc = tc;
    for (p = 0; p < XE_PORT_COUNT; p++) {
        const struct xe_port_desc *pd = &xe_port_descs[p];
        const bool tc_pin = pd->hpd_ddi == 0xff;
        const u32 reg = tc_pin ? tc : ddi;
        const u32 long_bit = tc_pin ? XD_ICP_TC_HPD_LONG_DETECT(0) : XD_SHOTPLUG_CTL_DDI_HPD_LONG_DETECT(pd->hpd_ddi);
        const u32 short_bit = tc_pin ? XD_ICP_TC_HPD_SHORT_DETECT(0) : XD_SHOTPLUG_CTL_DDI_HPD_SHORT_DETECT(pd->hpd_ddi);

        if (tc_pin)
            tc_seen |= reg & (long_bit | short_bit);
        else
            ddi_seen |= reg & (long_bit | short_bit);
        if (!d->ports[p].vbt.present)       /* (a pin of a port the board does not have floats) */
            continue;
        if ((live >> p) & 1)
            out->live |= 1u << p;
        if (reg & long_bit)
            out->pulse_long |= 1u << p;
        if ((reg & short_bit) || ((check >> p) & 1))
            out->pulse_short |= 1u << p;
    }
    if (ddi_seen)
        wr(xe, XD_SHOTPLUG_CTL_DDI, ddi);
    if (tc_seen)
        wr(xe, XD_SHOTPLUG_CTL_TC, tc);
    return true;
}

static u32 spi_read(struct xe_device *xe, u32 offset)
{
    wr(xe, XD_PRIMARY_SPI_ADDRESS, offset);
    return rd(xe, XD_PRIMARY_SPI_TRIGGER);
}

/* `n` bytes as hex digits into `out`, `sep` between them (0: none); `out` holds 3n (or 2n) + 1 characters. For the
 * log: the core has no printf of its own to do it. */
void xe_hex(char *out, const u8 *in, unsigned int n, char sep)
{
    static const char digits[] = "0123456789abcdef";
    unsigned int k;

    for (k = 0; k < n; k++) {
        *out++ = digits[in[k] >> 4];
        *out++ = digits[in[k] & 0xf];
        if (sep && k + 1 < n)
            *out++ = sep;
    }
    *out = 0;
}

/*
 * The configuration table, from the card's flash through its registers. That is where Linux finds it on a
 * discrete card whose option ROM the firmware did not map, and the only place it can be found in a virtual
 * machine that hides the ROM. Without one every port is taken as DisplayPort on its own AUX channel with straight
 * lanes, which is said in the log: on a board with crossed lanes no link will train.
 */
int xe_display_read_vbt(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    const u32 oprom_size = 0x200000, signature = 0x54425624;    /* "$VBT" */
    struct xe_vbt_port ports[XE_PORT_COUNT];
    u32 region, base, at, size, i;
    char why[80] = "";
    u8 *vbt;
    int ret;
    unsigned int p;

    d->vbt_valid = false;
    for (p = 0; p < XE_PORT_COUNT; p++) {
        struct xe_vbt_port *v = &d->ports[p].vbt;

        memset(v, 0, sizeof(*v));
        v->present = p != XE_PORT_TC1;
        v->dp = p != XE_PORT_C;
        v->hdmi = true;
        v->aux_ch = xe_port_descs[p].ddi;
        v->ddc_pin = xe_port_descs[p].ddc_pin;
        v->hdmi_level = -1;
    }

    xe_os_checkpoint(xe->os, "display: read the configuration table from the card's flash");
    region = rd(xe, XD_SPI_STATIC_REGIONS) & XD_OPTIONROM_SPI_REGIONID_MASK;
    wr(xe, XD_PRIMARY_SPI_REGIONID, region);
    base = rd(xe, XD_OROM_OFFSET) & XD_OROM_OFFSET_MASK;
    for (at = 0; at < oprom_size; at += 4)
        if (spi_read(xe, base + at) == signature)
            break;
    if (at >= oprom_size) {
        xe_info(xe, "display: no configuration table in the card's flash; taking ports A, B and D as DisplayPort "
                "with straight lanes");
        return -XE_ENOENT;
    }
    size = spi_read(xe, base + at + 24) & 0xffff;               /* struct vbt_header.vbt_size */
    if (size < 64 || size > 0x10000) {
        xe_err(xe, "display: the configuration table gives its size as %u bytes; not believed", size);
        return -XE_EINVAL;
    }
    vbt = xe_os_alloc(xe->os, ALIGN(size, 4u));
    if (!vbt) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    for (i = 0; i < size; i += 4) {
        const u32 w = spi_read(xe, base + at + i);

        memcpy(vbt + i, &w, 4);
    }
    ret = xe_vbt_parse(vbt, size, ports, why, sizeof(why));
    xe_os_free(xe->os, vbt, ALIGN(size, 4u));
    if (ret) {
        xe_err(xe, "display: the configuration table at flash offset %#x is not usable: %s", base + at, why);
        return -XE_EINVAL;
    }
    d->vbt_valid = true;
    d->vbt_size = (u16)size;
    for (p = 0; p < XE_PORT_COUNT; p++) {
        const struct xe_vbt_port *v = &ports[p];
        char hex[3 * sizeof(v->child) + 1];

        d->ports[p].vbt = *v;
        if (!v->present)
            continue;
        xe_info(xe, "display: port %s: %s%s%s, AUX channel %u%s", xe_port_descs[p].name,
                v->dp ? "DisplayPort" : "", v->dp && v->hdmi ? " and " : "",
                v->hdmi ? "HDMI" : "", v->aux_ch, v->lane_reversal ? ", lanes reversed" : "");
        if (v->hdmi)
            xe_info(xe, "display: port %s: DDC pins %u%s, HDMI level %d%s, HDMI clock up to %u kHz%s",
                    xe_port_descs[p].name, v->ddc_pin, xe_gmbus_pin_valid(v->ddc_pin) ? "" : " (not a pin this card has)",
                    v->hdmi_level, v->hdmi_level < 0 ? " (none given: the last row)" : "",
                    v->hdmi_max_tmds ? v->hdmi_max_tmds : XE_HDMI_SOURCE_MAX_TMDS, v->hdmi_max_tmds ? "" : " (the port's)");
        xe_hex(hex, v->child, v->child_len, ' ');
        xe_info(xe, "display: port %s: the table's entry (BDB %u): %s", xe_port_descs[p].name, v->bdb, hex);
    }
    return 0;
}

/*
 * Brings the display engine up from whatever state it is in (untouched after a reset, or left running by a
 * firmware): power well 1, the core clock, one slice of the data buffer, the memory bus, the PHYs' calibration,
 * hot-plug detection. A pipe that is running is not disturbed by any of it: every step is one Linux also takes
 * when it finds a firmware's picture.
 */
int xe_display_hw_init(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    unsigned int s, phy, p;
    u32 v, ddi_enables = 0;
    int ret;

    xe_os_checkpoint(xe->os, "display: power well 1");
    wr(xe, XD_DC_STATE_EN, 0);
    rmw(xe, XD_HSW_NDE_RSTWRN_OPT, 0, XD_RESET_PCH_HANDSHAKE_ENABLE);
    ret = xe_display_power_well(xe, XD_HSW_PWR_WELL_CTL2, XD_PW_IDX_PW_1, true, false, "PW_1");
    if (ret)
        return ret;

    xe_os_checkpoint(xe->os, "display: core clock");
    d->cdclk = cdclk_readout(xe);
    if (!d->cdclk) {
        ret = xe_display_set_cdclk(xe, dg2_cdclk_table[0].cdclk);
        if (ret)
            return ret;
    }

    xe_os_checkpoint(xe->os, "display: data buffer and memory bus");
    for (s = 0; s < 4; s++)
        rmw(xe, XD_DBUF_CTL_S(s), XD_DBUF_TRACKER_STATE_SERVICE_MASK, XD_DBUF_TRACKER_STATE_SERVICE(8));
    /* at least the first slice; slices somebody else has powered stay as they are until a mode is set */
    v = 1;
    for (s = 1; s < 4; s++)
        if (rd(xe, XD_DBUF_CTL_S(s)) & XD_DBUF_POWER_REQUEST)
            v |= 1u << s;
    ret = xe_display_dbuf_slices(xe, v);
    if (ret)
        return ret;
    for (s = 0; s < 2; s++)
        rmw(xe, XD_MBUS_ABOX_CTL(s),
            XD_MBUS_ABOX_BT_CREDIT_POOL1_MASK | XD_MBUS_ABOX_BT_CREDIT_POOL2_MASK | XD_MBUS_ABOX_B_CREDIT_MASK |
            XD_MBUS_ABOX_BW_CREDIT_MASK,
            XD_MBUS_ABOX_BT_CREDIT_POOL1(16) | XD_MBUS_ABOX_BT_CREDIT_POOL2(16) | XD_MBUS_ABOX_B_CREDIT(1) |
            XD_MBUS_ABOX_BW_CREDIT(1));

    xe_os_checkpoint(xe->os, "display: PHY calibration");
    d->phy_failed = 0;
    for (phy = 0; phy < 5; phy++) {
        if (wait_reg(xe, XD_DG2_PHY_MISC(phy), XD_DG2_PHY_DP_TX_ACK_MASK, 0, 25000, &v)) {
            d->phy_failed |= 1u << phy;
            xe_err(xe, "display: PHY %c did not finish its calibration (DG2_PHY_MISC %#x); its port is not used",
                   'A' + phy, v);
        }
    }

    /* Wa_14011508470, Wa_14011503030 */
    rmw(xe, XD_GEN11_CHICKEN_DCPR_2, 0, XD_DCPR_CLEAR_MEMSTAT_DIS | XD_DCPR_SEND_RESP_IMM | XD_DCPR_MASK_LPMODE |
        XD_DCPR_MASK_MAXLATENCY_MEMUP_CLR);
    wr(xe, XD_DISPLAY_ERR_FATAL_MASK, ~0u);

    /* ports C, D and TC1 have their lanes and AUX channels in power well 2 */
    xe_os_checkpoint(xe->os, "display: power well 2");
    ret = xe_display_power_well(xe, XD_HSW_PWR_WELL_CTL2, XD_PW_IDX_PW_2, true, false, "PW_2");
    if (ret)
        return ret;

    xe_os_checkpoint(xe->os, "display: hot-plug detection");
    wr(xe, XD_SHPD_FILTER_CNT, XD_SHPD_FILTER_CNT_250);
    for (p = 0; p < XE_PORT_COUNT; p++)
        if (xe_port_descs[p].hpd_ddi != 0xff)
            ddi_enables |= XD_SHOTPLUG_CTL_DDI_HPD_ENABLE(xe_port_descs[p].hpd_ddi);
    rmw(xe, XD_SHOTPLUG_CTL_DDI, 0, ddi_enables);
    rmw(xe, XD_SHOTPLUG_CTL_TC, 0, XD_ICP_TC_HPD_ENABLE(0));

    d->hw_ready = true;
    return 0;
}

/* Everything xe_display_hw_init switched on, off again; the caller has disabled the pipe. */
void xe_display_hw_fini(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    u32 pll;

    if (!d->hw_ready)
        return;
    d->hw_ready = false;
    (void)xe_display_power_well(xe, XD_HSW_PWR_WELL_CTL2, XD_PW_IDX_PW_2, false, false, "PW_2");
    (void)xe_display_dbuf_slices(xe, 0);
    /* icl_cdclk_pll_disable, as intel_cdclk_uninit_hw leaves it: on the bypass clock */
    wr(xe, XD_CDCLK_SQUASH_CTL, 0);
    pll = rd(xe, XD_DE_PLL_ENABLE);
    wr(xe, XD_DE_PLL_ENABLE, pll & ~XD_DE_PLL_PLL_ENABLE);
    (void)wait_reg(xe, XD_DE_PLL_ENABLE, XD_DE_PLL_LOCK, 0, 1000, NULL);
    d->cdclk = 0;
    (void)xe_display_power_well(xe, XD_HSW_PWR_WELL_CTL2, XD_PW_IDX_PW_1, false, false, "PW_1");
}
