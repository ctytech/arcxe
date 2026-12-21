// SPDX-License-Identifier: MIT
/*
 * The model's display engine, and up to three monitors on its ports: DisplayPort, or HDMI (since ArcXe 0.23.0).
 *
 * It answers what a DG2's display registers answer to the sequence xe_display.c runs: power wells that come up
 * when asked, PLLs that lock, a data buffer, the flash with the configuration table, hot-plug pins, an AUX
 * channel with a receiver behind it (its capability registers, its EDID over I2C, and a link-training state
 * machine that wants the lanes the way the board has them and the voltage levels the test names), pipes that
 * count frames at the rate their timings and their link ratio give, and planes that must be armed on mapped
 * memory. Three pipes are modelled, A, C and D: the three the driver's heads are. A monitor gets its signal from
 * whichever of their transcoders has the monitor's port selected. An HDMI monitor has no AUX channel: its EDID and
 * its status registers (SCDC) are behind the DDC pins, which the card's I2C controller (GMBUS) drives; it gets a
 * picture from TMDS at the clock its transcoder's timings ask for, sent at the transmitter level its board needs.
 *
 * And it keeps count of what real hardware punishes without saying so: a port buffer enabled before its PLL has
 * locked, a transcoder enabled without power, a core clock taken below what a running pipe needs, a slice of the
 * data buffer taken from a running pipe, a plane armed on addresses with nothing behind them. A test checks that
 * count stayed zero.
 */
#include <stdio.h>
#include <string.h>
#include "xe_core.h"
#include "mock_os.h"

#define D(os) (&(os)->disp)

static const unsigned int model_pipes[MOCK_PIPES] = { 0, 2, 3, 1 };     /* pipe A, pipe C, pipe D, pipe B */

static void violation(struct xe_os *os, const char *what)
{
    struct mock_display *d = D(os);

    if (!d->violations++)
        snprintf(d->first_violation, sizeof(d->first_violation), "%s", what);
}

/* The model's number for a pipe (0: A, 1: C, 2: D), or -1 for a pipe that is not modelled. */
static int model_of_pipe(unsigned int pipe)
{
    unsigned int i;

    for (i = 0; i < MOCK_PIPES; i++)
        if (model_pipes[i] == pipe)
            return (int)i;
    return -1;
}

/* --- small readings of the model's own registers -------------------------------------------------------------- */
static bool main_well(struct xe_os *os, unsigned int idx) { return mock_peek32(os, 0x45404) & XD_PWR_WELL_STATE(idx); }
static bool ddi_well(struct xe_os *os, unsigned int idx) { return mock_peek32(os, 0x45454) & XD_PWR_WELL_STATE(idx); }
static bool aux_well(struct xe_os *os, unsigned int idx) { return mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(idx); }
static bool cdclk_locked(struct xe_os *os) { return mock_peek32(os, 0x46070) & XD_DE_PLL_LOCK; }

static int phy_of_pll_reg(u32 off)
{
    switch (off) {
    case 0x46010: return 0;
    case 0x46014: return 1;
    case 0x46018: return 2;
    case 0x4601c: return 3;
    case 0x46030: return 4;
    default:      return -1;
    }
}

/* A port's PLL runs once it is enabled and forced; it stops when both are taken away. */
static bool pll_locked(struct xe_os *os, unsigned int phy)
{
    const bool enable = mock_peek32(os, XD_DG2_PLL_ENABLE(phy)) & XD_PLL_ENABLE;
    const bool force = mock_peek32(os, XD_SNPS_PHY_MPLLB_DIV(phy)) & XD_SNPS_PHY_MPLLB_FORCE_EN;

    if (D(os)->pll_never_locks)
        return false;
    return enable && force;
}

/* The link rate a PHY's PLL registers give, from the multiplier and the divider after it (kHz, 0: unknown). */
static u32 pll_rate(struct xe_os *os, unsigned int phy)
{
    const u32 mult = mock_peek32(os, XD_SNPS_PHY_MPLLB_DIV2(phy)) & 0xfff;
    const u32 tx_div = (mock_peek32(os, XD_SNPS_PHY_MPLLB_DIV(phy)) >> 5) & 7;

    if (mult == 226 && tx_div == 2)
        return 162000;
    if (mult == 184 && tx_div == 1)
        return 270000;
    if (mult == 184 && tx_div == 0)
        return 540000;
    if (mult == 292 && tx_div == 0)
        return 810000;
    return 0;
}

static const struct xe_port_desc *desc_by_ddi(int ddi)
{
    unsigned int p;

    for (p = 0; p < XE_PORT_COUNT; p++)
        if (xe_port_descs[p].ddi == ddi)
            return &xe_port_descs[p];
    return NULL;
}

static bool transcoder_running(struct xe_os *os, unsigned int t)
{
    return mock_peek32(os, XD_TRANSCONF(t)) & XD_TRANSCONF_ENABLE;
}

/* The modelled transcoder that has this port selected, or -1: where a monitor on the port gets its signal from. */
static int transcoder_of_ddi(struct xe_os *os, int ddi)
{
    unsigned int i;

    for (i = 0; i < MOCK_PIPES; i++) {
        const u32 func = mock_peek32(os, XD_TRANS_DDI_FUNC_CTL(model_pipes[i]));

        if ((func & XD_TRANS_DDI_PORT_MASK) && (int)XD_TRANS_DDI_PORT_OF(func) == ddi)
            return (int)model_pipes[i];
    }
    return -1;
}

/* What the core clock is by its registers, kHz (0: its PLL is off). */
static u32 cdclk_khz(struct xe_os *os, u32 pll, u32 squash)
{
    u32 n = 0, v;

    if (!(pll & XD_DE_PLL_PLL_ENABLE))
        return 0;
    if (!(squash & XD_CDCLK_SQUASH_ENABLE))
        return (pll & XD_DE_PLL_RATIO_MASK) * 38400u / 2;
    for (v = squash & 0xffff; v; v &= v - 1)
        n++;
    return (pll & XD_DE_PLL_RATIO_MASK) * 38400u / 2 * n / 16;
}

/* The clock a PHY's PLL makes by its registers (the formula of intel_mpllb_calc_port_clock), kHz. */
static u32 pll_clock(struct xe_os *os, unsigned int phy)
{
    struct xe_mpllb_state st;

    memset(&st, 0, sizeof(st));
    st.div = mock_peek32(os, XD_SNPS_PHY_MPLLB_DIV(phy));
    st.div2 = mock_peek32(os, XD_SNPS_PHY_MPLLB_DIV2(phy));
    st.fracn1 = mock_peek32(os, XD_SNPS_PHY_MPLLB_FRACN1(phy));
    st.fracn2 = mock_peek32(os, XD_SNPS_PHY_MPLLB_FRACN2(phy));
    return xe_mpllb_clock(&st);
}

/* A transcoder that sends TMDS (HDMI or DVI mode) rather than DisplayPort. */
static bool transcoder_tmds(struct xe_os *os, unsigned int t)
{
    return XD_TRANS_DDI_MODE_OF(mock_peek32(os, XD_TRANS_DDI_FUNC_CTL(t))) <= 1;
}

/* The pixel clock a running transcoder's timings give, kHz: by its link ratio on DisplayPort, the PLL's own on
 * HDMI (8 bits a colour: the TMDS clock is the pixel clock). */
static u32 pipe_clock_khz(struct xe_os *os, unsigned int t)
{
    const struct xe_port_desc *pd = desc_by_ddi((int)XD_TRANS_DDI_PORT_OF(mock_peek32(os, XD_TRANS_DDI_FUNC_CTL(t))));
    const u32 link_m = mock_peek32(os, XD_PIPE_LINK_M1(t)), link_n = mock_peek32(os, XD_PIPE_LINK_N1(t));

    if (!pd)
        return 0;
    if (transcoder_tmds(os, t))
        return pll_locked(os, pd->phy) ? pll_clock(os, pd->phy) : 0;
    if (!link_n)
        return 0;
    return (u32)((u64)link_m * pll_rate(os, pd->phy) / link_n);
}

/* --- the monitors ------------------------------------------------------------------------------------------------ */
static struct mock_sink *sink_on_aux(struct xe_os *os, unsigned int ch)
{
    unsigned int i;

    for (i = 0; i < MOCK_SINKS; i++)
        if (D(os)->sink[i].sink_ddi >= 0 && !D(os)->sink[i].hdmi && D(os)->sink[i].sink_aux == (int)ch)
            return &D(os)->sink[i];
    return NULL;
}

static struct mock_sink *sink_on_ddc(struct xe_os *os, unsigned int pin)
{
    unsigned int i;

    for (i = 0; i < MOCK_SINKS; i++)
        if (D(os)->sink[i].sink_ddi >= 0 && D(os)->sink[i].hdmi && D(os)->sink[i].ddc_pin == (int)pin)
            return &D(os)->sink[i];
    return NULL;
}

/* The pattern the port is sending, in the receiver's numbering (0: the picture or idle). */
static u8 wire_pattern(struct xe_os *os, int t)
{
    const u32 tp = t >= 0 ? mock_peek32(os, XD_DP_TP_CTL(t)) : 0;

    if (!(tp & XD_DP_TP_CTL_ENABLE))
        return 0xff;
    switch (tp & XD_DP_TP_CTL_LINK_TRAIN_MASK) {
    case XD_DP_TP_CTL_LINK_TRAIN_PAT1: return 1;
    case XD_DP_TP_CTL_LINK_TRAIN_PAT2: return 2;
    case XD_DP_TP_CTL_LINK_TRAIN_PAT3: return 3;
    case XD_DP_TP_CTL_LINK_TRAIN_PAT4: return 7;
    default:                           return 0;
    }
}

/* Is anything arriving at the receiver that it could lock to, at the rate and lane count it was told? */
static bool link_physical(struct xe_os *os, const struct mock_sink *d, int t)
{
    const struct xe_port_desc *pd = desc_by_ddi(d->sink_ddi);
    const u32 buf = pd ? mock_peek32(os, XD_DDI_BUF_CTL(pd->ddi)) : 0;
    const u32 lanes = d->dpcd[0x101] & 0x1f, rate = (u32)d->dpcd[0x100] * 27000;

    if (!pd || t < 0 || !(buf & XD_DDI_BUF_CTL_ENABLE) || !ddi_well(os, pd->ddi) || !pll_locked(os, pd->phy))
        return false;
    if (!!(buf & XD_DDI_BUF_PORT_REVERSAL) != D(os)->board_lanes_reversed)
        return false;
    if (((buf >> 1) & 7) + 1 != lanes || !lanes || pll_rate(os, pd->phy) != rate || !rate)
        return false;
    if (XD_TRANS_CLK_SEL_OF(mock_peek32(os, XD_TRANS_CLK_SEL(t))) != pd->phy)
        return false;
    if (d->fail_rate && rate == d->fail_rate)
        return false;
    if (d->dpcd[0x108] != 0x01)             /* it was not told 8b/10b */
        return false;
    return true;
}

/* A lane's levels as the receiver was told them, valid only if the PHY's registers hold that table row. */
static bool lane_levels(struct xe_os *os, const struct mock_sink *d, unsigned int lane, unsigned int *vs, unsigned int *pe)
{
    static const struct { u8 vswing, pre, post; } trans[] = {
        { 25, 0, 0 }, { 32, 0, 6 }, { 35, 0, 10 }, { 43, 0, 17 }, { 35, 0, 0 },
        { 45, 0, 8 }, { 48, 0, 14 }, { 47, 0, 0 }, { 55, 0, 7 }, { 62, 0, 0 },
    };
    static const u8 first[4] = { 0, 4, 7, 9 };
    const struct xe_port_desc *pd = desc_by_ddi(d->sink_ddi);
    const u8 set = d->dpcd[0x103 + lane];
    u32 eq;
    unsigned int level;

    *vs = set & 3;
    *pe = (set >> 3) & 3;
    if (!pd || *vs + *pe > 3)
        return false;
    level = first[*vs] + *pe;
    eq = mock_peek32(os, XD_SNPS_PHY_TX_EQ(lane, pd->phy));
    return eq == (XD_SNPS_PHY_TX_EQ_MAIN(trans[level].vswing) | XD_SNPS_PHY_TX_EQ_PRE(trans[level].pre) |
                  XD_SNPS_PHY_TX_EQ_POST(trans[level].post));
}

/* DPCD 0x202..0x207 as the receiver would give them now. */
static void sink_status(struct xe_os *os, struct mock_sink *d, u8 st[6])
{
    const int t = transcoder_of_ddi(os, d->sink_ddi);
    const u8 pattern = d->dpcd[0x102] & 0x0f, wire = wire_pattern(os, t);
    const unsigned int lanes = d->dpcd[0x101] & 0x1f;
    const bool phys = link_physical(os, d, t);
    unsigned int l;
    bool cr_all = lanes > 0, eq_all = lanes > 0;

    memset(st, 0, 6);
    for (l = 0; l < 4; l++) {
        unsigned int vs, pe;
        const bool levels = lane_levels(os, d, l, &vs, &pe);
        u8 lane = 0;

        if (l < lanes) {
            if (pattern == 0) {
                if (d->trained && phys && !d->lose_link)
                    lane = 0x7;
            } else if (phys && levels && wire == pattern) {
                if (vs >= d->need_vswing)
                    lane |= 0x1;
                if (pattern != 1 && (lane & 1) && pe >= d->need_preemph && (pattern != 7 || (d->dpcd[3] & 0x80)))
                    lane |= 0x6;
            }
            if (!(lane & 1))
                cr_all = false;
            if ((lane & 7) != 7)
                eq_all = false;
        }
        st[l >> 1] |= (u8)(lane << ((l & 1) * 4));
        st[4 + (l >> 1)] |= (u8)((d->need_vswing | (d->need_preemph << 2)) << ((l & 1) * 4));
    }
    if (pattern == 1) {
        d->trained = false;
        if (cr_all)
            d->cr_reached++;
    } else if (pattern != 0 && eq_all) {
        d->trained = true;
    }
    if (eq_all)
        st[2] |= 0x01;                      /* the lanes are aligned with each other */
    /* the stream: the link trained, the port sending the picture, and a transcoder feeding it */
    if (pattern == 0 && d->trained && phys && wire == 0 && transcoder_running(os, (unsigned int)t) &&
        (mock_peek32(os, XD_DP_TP_CTL(t)) & XD_DP_TP_CTL_LINK_TRAIN_MASK) == XD_DP_TP_CTL_LINK_TRAIN_NORMAL)
        st[3] |= 0x01;
}

static u8 dpcd_read(struct xe_os *os, struct mock_sink *d, u32 addr)
{
    if (addr >= 0x2200 && addr < 0x2210)
        return d->dpcd_ext[addr - 0x2200];
    if (addr >= 0x202 && addr <= 0x207) {
        u8 st[6];

        sink_status(os, d, st);
        return st[addr - 0x202];
    }
    return addr < sizeof(d->dpcd) ? d->dpcd[addr] : 0;
}

static void dpcd_write(struct mock_sink *d, u32 addr, u8 v)
{
    if (addr >= 0x100 && addr < sizeof(d->dpcd))
        d->dpcd[addr] = v;
    if (addr == 0x102) {
        d->pattern_writes++;
        if ((v & 0x0f) == 1) {
            d->trained = false;
            d->lose_link = false;           /* trained anew from here */
        }
    }
    if (addr == 0x201)                      /* the interrupt vector: written back to acknowledge */
        d->dpcd[0x201] = 0;
}

static u32 pack(const u8 *b, int n)
{
    u32 v = 0;
    int i;

    for (i = 0; i < n && i < 4; i++)
        v |= (u32)b[i] << ((3 - i) * 8);
    return v;
}

/* One AUX transaction on channel `ch`: the request is in the data registers, `n` bytes of it. */
static void aux_transaction(struct xe_os *os, unsigned int ch, unsigned int n)
{
    struct mock_display *g = D(os);
    struct mock_sink *d = sink_on_aux(os, ch);
    const u32 ctl = XD_DP_AUX_CH_CTL(ch);
    u8 tx[20], rx[20];
    unsigned int i, len, rn = 1;
    u32 addr;
    u8 req;

    g->aux_transactions++;
    for (i = 0; i < 20; i++)
        tx[i] = (u8)(mock_peek32(os, XD_DP_AUX_CH_DATA(ch, i >> 2)) >> ((3 - (i & 3)) * 8));
    if (!aux_well(os, ch))
        violation(os, "an AUX transaction on a channel whose power well is off");
    if (!d || d->deaf || !aux_well(os, ch) || n < 3) {
        g->aux_timeouts++;
        mock_poke32(os, ctl, XD_AUX_DONE | XD_AUX_TIME_OUT_ERROR);
        return;
    }
    if (g->aux_garble) {                    /* a reply that did not decode, once */
        g->aux_garble--;
        mock_poke32(os, ctl, XD_AUX_DONE | XD_AUX_RECEIVE_ERROR);
        return;
    }
    memset(rx, 0, sizeof(rx));
    req = tx[0] >> 4;
    addr = ((u32)(tx[0] & 0xf) << 16) | ((u32)tx[1] << 8) | tx[2];
    len = n > 3 ? tx[3] + 1u : 0;
    if (g->aux_defer_every && ++g->aux_defer_count % g->aux_defer_every == 0) {
        rx[0] = (req & 0x8) ? 0x20 : 0x80;  /* native: AUX defer; I2C: the bus is still busy */
        g->aux_defers++;
    } else if (req == 0x9) {                /* native read */
        for (i = 0; i < len && i < 16; i++)
            rx[1 + i] = dpcd_read(os, d, addr + i);
        rn = 1 + i;
    } else if (req == 0x8) {                /* native write */
        for (i = 0; i < len && 4 + i < n; i++)
            dpcd_write(d, addr + i, tx[4 + i]);
    } else if ((req & 0x3) == 0x0) {        /* I2C write: the segment pointer or the EDID's word offset */
        if (tx[2] == 0x30 && len == 1)
            d->edid_segment = tx[4];
        else if (tx[2] == 0x50 && len == 1)
            d->edid_offset = tx[4];
        else if (tx[2] != 0x50 && tx[2] != 0x30)
            rx[0] = 0x40;                   /* nobody at that I2C address */
    } else if ((req & 0x3) == 0x1) {        /* I2C read */
        if (tx[2] != 0x50 || !d->edid) {
            rx[0] = 0x40;
        } else if (len) {
            unsigned int give = d->edid_chunk && d->edid_chunk < len ? d->edid_chunk : len;

            for (i = 0; i < give; i++) {
                const u32 at = (u32)d->edid_segment * 256 + d->edid_offset;

                rx[1 + i] = at < d->edid_len ? d->edid[at] : 0;
                if (d->edid_corrupt_once && at == 127) {
                    rx[1 + i] ^= 0x55;
                    d->edid_corrupt_once = false;
                }
                d->edid_offset++;
            }
            rn = 1 + give;
        } else if (!(req & 0x4)) {
            d->edid_segment = 0;            /* the stop: the segment pointer falls back */
            d->edid_stops++;
        }
    }
    for (i = 0; i < rn; i += 4)
        mock_poke32(os, XD_DP_AUX_CH_DATA(ch, i >> 2), pack(rx + i, (int)(rn - i)));
    mock_poke32(os, ctl, XD_AUX_DONE | XD_AUX_MESSAGE_SIZE(rn));
}

/* --- HDMI ----------------------------------------------------------------------------------------------------------- */
/*
 * Does an HDMI monitor get a picture: its port's buffer sending, with the board's lanes, at the transmitter row it
 * needs on every lane, from a PLL running at one of HDMI's settings, selected as the clock of a transcoder that
 * runs in HDMI or DVI mode with this port.
 */
static bool hdmi_signal(struct xe_os *os, const struct mock_sink *k)
{
    static const struct { u8 vswing, pre, post; } trans[] = {
        { 25, 0, 0 }, { 32, 0, 6 }, { 35, 0, 10 }, { 43, 0, 17 }, { 35, 0, 0 },
        { 45, 0, 8 }, { 48, 0, 14 }, { 47, 0, 0 }, { 55, 0, 7 }, { 62, 0, 0 },
    };
    const struct xe_port_desc *pd = k->hdmi ? desc_by_ddi(k->sink_ddi) : NULL;
    const int t = pd ? transcoder_of_ddi(os, k->sink_ddi) : -1;
    const u32 buf = pd ? mock_peek32(os, XD_DDI_BUF_CTL(pd->ddi)) : 0;
    unsigned int ln;

    if (!pd || t < 0 || !(buf & XD_DDI_BUF_CTL_ENABLE) || !ddi_well(os, pd->ddi) || !pll_locked(os, pd->phy))
        return false;
    if (!!(buf & XD_DDI_BUF_PORT_REVERSAL) != D(os)->board_lanes_reversed)
        return false;
    if (!(mock_peek32(os, XD_SNPS_PHY_MPLLB_DIV2(pd->phy)) & XD_SNPS_PHY_MPLLB_HDMI_DIV_MASK) || !pll_clock(os, pd->phy))
        return false;                       /* (a DisplayPort setting: no TMDS clock) */
    if (!transcoder_running(os, (unsigned int)t) || !transcoder_tmds(os, (unsigned int)t) ||
        !(mock_peek32(os, XD_TRANS_DDI_FUNC_CTL(t)) & XD_TRANS_DDI_FUNC_ENABLE) ||
        XD_TRANS_CLK_SEL_OF(mock_peek32(os, XD_TRANS_CLK_SEL(t))) != pd->phy)
        return false;
    {
        /* HDMI 2.0: the monitor must have been told what the transcoder does (scrambled or not, the clock lane at a
         * tenth or a fortieth of the bit rate); above 340 MHz there is only scrambled TMDS at a fortieth, and DVI
         * mode is never scrambled */
        const u32 func = mock_peek32(os, XD_TRANS_DDI_FUNC_CTL(t));
        const bool scr = func & XD_TRANS_DDI_HDMI_SCRAMBLING, high = func & XD_TRANS_DDI_HIGH_TMDS_CHAR_RATE;

        if (!!(k->scdc_tmds_config & 0x1) != scr || !!(k->scdc_tmds_config & 0x2) != high)
            return false;
        if ((pll_clock(os, pd->phy) > 340000) != high || (high && !scr) || (scr && XD_TRANS_DDI_MODE_OF(func) != 0))
            return false;
    }
    for (ln = 0; ln < 4; ln++)
        if (mock_peek32(os, XD_SNPS_PHY_TX_EQ(ln, pd->phy)) != (XD_SNPS_PHY_TX_EQ_MAIN(trans[k->hdmi_level].vswing) |
            XD_SNPS_PHY_TX_EQ_PRE(trans[k->hdmi_level].pre) | XD_SNPS_PHY_TX_EQ_POST(trans[k->hdmi_level].post)))
            return false;
    return true;
}

bool mock_display_hdmi_signal(struct xe_os *os, unsigned int sink)
{
    struct mock_sink *k = &D(os)->sink[sink < MOCK_SINKS ? sink : 0];
    const bool on = sink < MOCK_SINKS && hdmi_signal(os, k);

    if (on)
        k->hdmi_locks++;
    return on;
}

/* Whether a TMDS clock reaches the monitor at all: the port's buffer is on and its PLL runs. A monitor says "clock
 * detected" of that alone, also of a stream it cannot read (seen on a card: a monitor that had forgotten what it
 * was told said status 01). */
static bool hdmi_clock(struct xe_os *os, const struct mock_sink *k)
{
    const struct xe_port_desc *pd = k->hdmi ? desc_by_ddi(k->sink_ddi) : NULL;

    return pd && (mock_peek32(os, XD_DDI_BUF_CTL(pd->ddi)) & XD_DDI_BUF_CTL_ENABLE) && ddi_well(os, pd->ddi) &&
           pll_locked(os, pd->phy) && pll_clock(os, pd->phy);
}

/* A byte of an HDMI monitor's status registers (SCDC): Status_Flags_0 says what it locked to, TMDS_Config what it
 * was told; the rest read 0. */
static u8 scdc_reg(struct xe_os *os, const struct mock_sink *k, u32 reg)
{
    if (reg == 0x20)
        return k->scdc_tmds_config;
    if (reg == 0x21)                        /* Scrambler_Status: it is unscrambling what it gets */
        return hdmi_signal(os, k) && (k->scdc_tmds_config & 0x1) ? 0x01 : 0;
    return reg != 0x40 ? 0 : hdmi_signal(os, k) ? 0x0f : hdmi_clock(os, k) ? 0x01 : 0;
}

/*
 * The I2C controller (GMBUS): a command register write starts a cycle on the pins GMBUS0 names. A target that is
 * not there, or will not answer, refuses (SATOER) until the software clear. A read cycle's bytes come four at a time
 * from GMBUS3, each set announced by HW_RDY; after the last, and after a write, the cycle waits (HW_WAIT_PHASE) for
 * the next one or the stop. The EDID's segment pointer falls back to 0 at a stop, as E-DDC has it.
 */
static void gmbus_command(struct xe_os *os, u32 v)
{
    struct mock_display *d = D(os);
    const unsigned int pin = mock_peek32(os, XD_GMBUS0) & 0x1f, cycle = (v >> 25) & 7;
    struct mock_sink *k = sink_on_ddc(os, pin);
    const u8 addr = (u8)((v >> 1) & 0x7f);
    const u32 count = (v >> 16) & 0x1ff;

    mock_poke32(os, XD_GMBUS1, v);
    if (v & XD_GMBUS_SW_CLR_INT) {
        d->gmbus.nak = d->gmbus.active = d->gmbus.wait_phase = false;
        d->gmbus.remaining = 0;
        return;
    }
    if (!(v & XD_GMBUS_SW_RDY))
        return;
    if (cycle == 4) {                       /* the stop */
        d->gmbus.active = d->gmbus.wait_phase = false;
        d->gmbus.remaining = 0;
        d->gmbus.stops++;
        if (k)
            k->edid_segment = 0;
        return;
    }
    if (!(mock_peek32(os, XD_GMBUS0) & 0x1f))
        violation(os, "a GMBUS cycle with no pins selected");
    d->gmbus.active = true;
    d->gmbus.wait_phase = false;
    d->gmbus.remaining = 0;
    d->gmbus.transfers++;
    if (d->gmbus.nak)
        return;
    if (!k || k->ddc_deaf || (addr != XE_DDC_ADDR && addr != XE_DDC_SEGMENT_ADDR && addr != XE_SCDC_ADDR) ||
        (addr == XE_SCDC_ADDR && !k->scdc) || (addr == XE_DDC_ADDR && !k->edid)) {
        d->gmbus.nak = true;
        d->gmbus.naks++;
        return;
    }
    if (cycle & 2) {                        /* an index cycle: the register first */
        if (addr == XE_DDC_ADDR)
            k->edid_offset = (u8)(v >> 8);
        d->gmbus.at = (v >> 8) & 0xff;
    }
    if (!(v & XD_GMBUS_READ)) {
        const u32 data = mock_peek32(os, XD_GMBUS3);

        if (count > 4 || (cycle & 2))
            violation(os, "a GMBUS write the model does not have (more than four bytes, or indexed)");
        if (addr == XE_DDC_SEGMENT_ADDR)
            k->edid_segment = (u8)data;
        else if (addr == XE_DDC_ADDR)
            k->edid_offset = (u8)data;
        else if (addr == XE_SCDC_ADDR && count == 2 && (u8)data == 0x20) {
            k->scdc_tmds_config = (u8)(data >> 8);
            k->scdc_writes++;
        }
        d->gmbus.wait_phase = true;
        return;
    }
    d->gmbus.addr = addr;
    d->gmbus.read = true;
    d->gmbus.remaining = count;
    if (addr == XE_DDC_ADDR)
        d->gmbus.at = (u32)k->edid_segment * 256 + k->edid_offset;
    else if (addr == XE_DDC_SEGMENT_ADDR)
        violation(os, "a read of the EDID's segment pointer");
    if (!count)
        d->gmbus.wait_phase = true;
}

static u32 gmbus_status(struct xe_os *os)
{
    const struct mock_display *d = D(os);
    u32 v = d->gmbus.active ? XD_GMBUS_ACTIVE : 0;

    if (d->gmbus.nak)
        v |= XD_GMBUS_SATOER;
    else if (d->gmbus.remaining)
        v |= XD_GMBUS_HW_RDY;
    else if (d->gmbus.wait_phase)
        v |= XD_GMBUS_HW_WAIT_PHASE;
    return v;
}

static u32 gmbus_data(struct xe_os *os)
{
    struct mock_display *d = D(os);
    struct mock_sink *k = sink_on_ddc(os, mock_peek32(os, XD_GMBUS0) & 0x1f);
    u32 v = 0;
    unsigned int i;

    if (!d->gmbus.remaining || !k)
        return 0;
    for (i = 0; i < 4 && d->gmbus.remaining; i++, d->gmbus.remaining--) {
        u8 b = 0;

        if (d->gmbus.addr == XE_DDC_ADDR) {
            b = d->gmbus.at < k->edid_len ? k->edid[d->gmbus.at] : 0;
            k->edid_offset++;
        } else if (d->gmbus.addr == XE_SCDC_ADDR) {
            b = scdc_reg(os, k, d->gmbus.at);
        }
        v |= (u32)b << (8 * i);
        d->gmbus.at++;
        d->gmbus.bytes++;
    }
    if (!d->gmbus.remaining)
        d->gmbus.wait_phase = true;
    return v;
}

/* --- the pipes ----------------------------------------------------------------------------------------------------- */
/* Frames since the transcoder was enabled, at the rate its timings and its link ratio give. */
static u32 frame_count(struct xe_os *os, unsigned int m)
{
    struct mock_pipe *d = &D(os)->pipe[m];
    const unsigned int t = model_pipes[m];
    const u32 ht = (mock_peek32(os, XD_TRANS_HTOTAL(t)) >> 16) + 1, vt = (mock_peek32(os, XD_TRANS_VTOTAL(t)) >> 16) + 1;
    u64 clock_khz, elapsed;

    if (!transcoder_running(os, t) || d->pipe_frozen)
        return d->frames_at_stop;
    clock_khz = pipe_clock_khz(os, t);
    if (!clock_khz)
        return d->frames_at_stop;
    elapsed = xe_os_time_us() - d->pipe_start_us;
    return d->frames_at_stop + (u32)(elapsed * clock_khz / ((u64)ht * vt * 1000));
}

static void arm_plane(struct xe_os *os, unsigned int m, u32 surf)
{
    struct mock_pipe *d = &D(os)->pipe[m];
    const unsigned int p = model_pipes[m];
    const unsigned int bus = p <= 1 ? 0 : 2;    /* pipes A and B: slices 1 and 2; pipes C and D: slices 3 and 4 */
    const u32 ctl = mock_peek32(os, XD_PLANE_CTL(p));
    const u32 stride = mock_peek32(os, XD_PLANE_STRIDE(p)) *
                       ((ctl & XD_PLANE_CTL_TILED_MASK) == XD_PLANE_CTL_TILED_4 ? 128 : 64);
    const u32 size = mock_peek32(os, XD_PLANE_SIZE(p));
    const u32 w = (size & 0xffff) + 1, h = (size >> 16) + 1;
    const u32 wm0 = mock_peek32(os, XD_PLANE_WM(p, 0)), cfg = mock_peek32(os, XD_PLANE_BUF_CFG(p));
    const u32 ddb = ((cfg >> 16) & 0xfff) + 1 - (cfg & 0xfff);
    const u32 start = cfg & 0xfff, end = (cfg >> 16) & 0xfff;
    bool starve = false;
    unsigned int b, q;
    u64 a;

    if (!(ctl & XD_PLANE_CTL_ENABLE)) {
        d->plane_on = false;
        return;
    }
    d->plane_on = true;
    d->plane_arms++;
    if (!main_well(os, XD_PW_IDX_PW_A + p))
        violation(os, "a plane armed on a pipe without power");
    if (stride < w * 4)
        violation(os, "a plane whose stride is shorter than its width");
    for (a = surf; a < (u64)surf + (u64)stride * h; a += 0x1000) {
        const u64 pte = mock_peek_pte(os, a);

        if (!(pte & XE_PAGE_PRESENT) || !(pte & XE_GGTT_PTE_DM)) {
            violation(os, "a plane armed on global GTT addresses with no video memory behind them");
            break;
        }
    }
    d->scan_vram = mock_peek_pte(os, surf) & ~0xfffull;
    /* a watermark the buffer cannot hold, or none, or blocks beyond the bus's two slices or in a slice without
     * power: the pipe starves */
    if (!(wm0 & XD_PLANE_WM_EN) || (wm0 & 0xfff) >= ddb || start > end || end >= 2048)
        starve = true;
    for (b = start / 1024; !starve && b <= end / 1024; b++)
        if (!(mock_peek32(os, XD_DBUF_CTL_S(bus + b)) & XD_DBUF_POWER_STATE))
            starve = true;
    if (starve)
        d->pipe_status |= XD_PIPE_STATUS_UNDERRUN;
    /* another pipe on the same bus whose plane is on with some of the same blocks: both read garbage */
    for (q = 0; q < MOCK_PIPES; q++) {
        const unsigned int op = model_pipes[q];
        const u32 ocfg = mock_peek32(os, XD_PLANE_BUF_CFG(op));

        if (q == m || (op <= 1 ? 0u : 2u) != bus || !D(os)->pipe[q].plane_on)
            continue;
        if (start <= ((ocfg >> 16) & 0xfff) && (ocfg & 0xfff) <= end)
            violation(os, "two pipes' planes given the same blocks of the data buffer");
    }
}

/* The plane's surface register was written: the plane scans out from there after the next vertical blank (at once
 * on a pipe that does not run). */
static void arm_surf(struct xe_os *os, unsigned int m, u32 surf)
{
    struct mock_pipe *d = &D(os)->pipe[m];

    if (!transcoder_running(os, model_pipes[m])) {
        d->surf_live = surf & XD_PLANE_SURF_ADDR_MASK;
        d->surf_is_pending = false;
        return;
    }
    d->surf_pending = surf & XD_PLANE_SURF_ADDR_MASK;
    d->surf_pending_frame = frame_count(os, m);
    d->surf_is_pending = true;
}

static u32 surf_live(struct xe_os *os, unsigned int m)
{
    struct mock_pipe *d = &D(os)->pipe[m];

    if (d->surf_is_pending && (!transcoder_running(os, model_pipes[m]) || frame_count(os, m) != d->surf_pending_frame)) {
        d->surf_live = d->surf_pending;
        d->surf_is_pending = false;
    }
    return d->surf_live;
}

/* The cursor's base register was written: the cursor plane takes its control, position and base. */
static void arm_cursor(struct xe_os *os, unsigned int m, u32 base)
{
    struct mock_pipe *d = &D(os)->pipe[m];
    const unsigned int p = model_pipes[m];
    const u32 ctl = mock_peek32(os, XD_CURCNTR(p)), mode = ctl & 0x3f, pos = mock_peek32(os, XD_CURPOS(p));
    const u32 side = mode == XD_MCURSOR_MODE_64_ARGB_AX ? 64 : mode == XD_MCURSOR_MODE_128_ARGB_AX ? 128 :
                     mode == XD_MCURSOR_MODE_256_ARGB_AX ? 256 : 0;
    const u32 src = mock_peek32(os, XD_PIPESRC(p)), w = (src >> 16) + 1, h = (src & 0xffff) + 1;
    const s64 x = (pos & XD_CURSOR_POS_X_SIGN) ? -(s64)(pos & 0x7fff) : (s64)(pos & 0x7fff);
    const s64 y = (pos & XD_CURSOR_POS_Y_SIGN) ? -(s64)((pos >> 16) & 0x7fff) : (s64)((pos >> 16) & 0x7fff);
    const u32 wm0 = mock_peek32(os, XD_CUR_WM(p, 0)), cfg = mock_peek32(os, XD_CUR_BUF_CFG(p));
    u64 a;

    d->cursor_arms++;
    d->cursor_mode = mode;
    d->cursor_base = base;
    d->cursor_pos = pos;
    if (!mode) {
        d->cursor_on = false;
        return;
    }
    d->cursor_on = true;
    if (!side)
        violation(os, "a cursor armed in a mode that is no ARGB mode");
    if (!main_well(os, XD_PW_IDX_PW_A + p) || !transcoder_running(os, p))
        violation(os, "a cursor armed on a pipe that does not run");
    if (!(ctl & XD_MCURSOR_ARB_SLOTS(1)))
        violation(os, "a cursor armed without its arbitration slots (Wa_22012358565)");
    if (x >= (s64)w || y >= (s64)h || x + side <= 0 || y + side <= 0)
        violation(os, "a cursor armed wholly outside its pipe");
    if (!(wm0 & XD_PLANE_WM_EN) || (wm0 & 0xfff) >= ((cfg >> 16) & 0xfff) + 1 - (cfg & 0xfff))
        violation(os, "a cursor armed without a watermark its share of the data buffer holds");
    for (a = base; side && a < (u64)base + (u64)side * side * 4; a += 0x1000) {
        const u64 pte = mock_peek_pte(os, a);

        if (!(pte & XE_PAGE_PRESENT) || !(pte & XE_GGTT_PTE_DM)) {
            violation(os, "a cursor armed on global GTT addresses with no video memory behind them");
            break;
        }
    }
}

/* --- the two hooks of the register model --------------------------------------------------------------------------- */
static void follow_wells(struct xe_os *os, u32 off, u32 value)
{
    struct mock_display *d = D(os);
    unsigned int idx, m;
    u32 v = 0;

    for (idx = 0; idx < 16; idx++) {
        if (!(value & XD_PWR_WELL_REQ(idx)))
            continue;
        v |= XD_PWR_WELL_REQ(idx);
        if (!(off == 0x45404 && d->stuck_well == idx + 1))
            v |= XD_PWR_WELL_STATE(idx);
    }
    for (m = 0; m < MOCK_PIPES && off == 0x45404 && d->model_pipe; m++)
        if (!(v & XD_PWR_WELL_STATE(XD_PW_IDX_PW_A + model_pipes[m])) && transcoder_running(os, model_pipes[m]))
            violation(os, "a pipe's power well switched off under its running transcoder");
    mock_poke32(os, off, v);
}

/* The core clock is about to be `khz`: no running pipe may need more than that (half its pixel rate). */
static void cdclk_change(struct xe_os *os, u32 khz, const char *what)
{
    struct mock_display *d = D(os);
    unsigned int m;
    bool running = false;

    for (m = 0; m < MOCK_PIPES && d->model_pipe; m++) {
        if (!transcoder_running(os, model_pipes[m]))
            continue;
        running = true;
        if (khz < (pipe_clock_khz(os, model_pipes[m]) + 1) / 2)
            violation(os, what);
    }
    if (running)
        d->cdclk_changes_live++;
}

bool mock_display_read(struct xe_os *os, u32 off, u32 *v)
{
    struct mock_display *d = D(os);
    const u32 raw = off < (16u << 20) ? mock_peek32(os, off) : 0;
    unsigned int p, idx, s;
    int phy, m;

    d->reads++;
    if (d->off_the_bus && (off == 0xc4000 || off == 0xc4030 || off == 0xc4034)) {
        *v = ~0u;
        return true;
    }
    switch (off) {
    case 0x42000:
        *v = XD_FUSE_DOWNLOAD_STATUS | XD_FUSE_PG_DIST_STATUS(0);
        for (idx = 0; idx < 9; idx++)
            if (main_well(os, idx))
                *v |= XD_FUSE_PG_DIST_STATUS(idx + 1);
        return true;
    case 0x102040: {
        const u32 at = d->spi_addr - d->vbt_flash_at;
        u32 w = 0;

        d->spi_reads++;
        if (d->vbt && d->spi_addr >= d->vbt_flash_at && at < d->vbt_len)
            memcpy(&w, d->vbt + at, d->vbt_len - at >= 4 ? 4 : d->vbt_len - at);
        *v = w;
        return true;
    }
    case 0x1020c0:
        *v = d->orom_offset;
        return true;
    case 0xc4030:
        *v = raw | d->hpd_latch_ddi;
        return true;
    case 0xc4034:
        *v = raw | d->hpd_latch_tc;
        return true;
    case XD_GMBUS2:
        *v = gmbus_status(os);
        return true;
    case XD_GMBUS3:
        *v = gmbus_data(os);
        return true;
    case 0xc4000:
        *v = 0;
        for (s = 0; s < MOCK_SINKS; s++) {
            if (d->sink[s].sink_ddi < 0 || d->sink[s].hpd_low)
                continue;
            for (p = 0; p < XE_PORT_COUNT; p++) {
                const struct xe_port_desc *pd = &xe_port_descs[p];

                if ((int)pd->ddi != d->sink[s].sink_ddi)
                    continue;
                if (pd->hpd_ddi == 0xff) {
                    if (mock_peek32(os, 0xc4034) & XD_ICP_TC_HPD_ENABLE(0))
                        *v |= XD_SDE_TC_HOTPLUG_DG2(0);
                } else if (mock_peek32(os, 0xc4030) & XD_SHOTPLUG_CTL_DDI_HPD_ENABLE(pd->hpd_ddi)) {
                    *v |= XD_SDE_DDI_HOTPLUG(pd->hpd_ddi);
                }
            }
        }
        return true;
    default:
        break;
    }
    /* the registers of a modelled pipe or of its transcoder: the same offsets, a block of 0x1000 for each */
    m = off >= 0x60000 && off < 0x74000 ? model_of_pipe((off >> 12) & 0xf) : -1;
    if (m >= 0) {
        const unsigned int t = model_pipes[m];

        switch (off & ~0xf000u) {
        case 0x60544:                       /* DP_TP_STATUS */
            *v = (mock_peek32(os, XD_DP_TP_CTL(t)) & XD_DP_TP_CTL_LINK_TRAIN_MASK) == XD_DP_TP_CTL_LINK_TRAIN_IDLE &&
                 !d->no_idle_done ? XD_DP_TP_STATUS_IDLE_DONE : 0;
            return true;
        case 0x70008:
            if (!d->model_pipe)
                return false;
            *v = raw | ((raw & XD_TRANSCONF_ENABLE) && !d->pipe[m].pipe_never_starts ? XD_TRANSCONF_STATE_ENABLE : 0);
            return true;
        case 0x70040:
            if (!d->model_pipe)
                return false;
            *v = frame_count(os, (unsigned int)m);
            return true;
        case 0x70058:
            *v = d->pipe[m].pipe_status;
            return true;
        case 0x701ac:                       /* PLANE_SURFLIVE */
            if (!d->model_pipe)
                return false;
            *v = surf_live(os, (unsigned int)m);
            return true;
        default:
            break;
        }
    }
    phy = phy_of_pll_reg(off);
    if (phy >= 0) {
        *v = (raw & ~XD_PLL_LOCK) | (pll_locked(os, (unsigned int)phy) ? XD_PLL_LOCK : 0);
        return true;
    }
    if (off >= 0x64000 && off < 0x64900 && (off & 0xff) == 0) {
        *v = (raw & ~XD_DDI_BUF_IS_IDLE) | ((raw & XD_DDI_BUF_CTL_ENABLE) ? 0 : XD_DDI_BUF_IS_IDLE);
        return true;
    }
    return false;
}

bool mock_display_write(struct xe_os *os, u32 off, u32 value)
{
    struct mock_display *d = D(os);
    unsigned int s;
    int m;

    switch (off) {
    case 0x45404:
    case 0x45444:
    case 0x45454:
        follow_wells(os, off, value);
        return true;
    case 0x46070:
        if (!(value & XD_DE_PLL_PLL_ENABLE))
            cdclk_change(os, 0, "the core clock's PLL switched off under a running pipe");
        mock_poke32(os, off, (value & ~XD_DE_PLL_LOCK) |
                    ((value & XD_DE_PLL_PLL_ENABLE) && !d->cdclk_never_locks ? XD_DE_PLL_LOCK : 0));
        return true;
    case 0x46008:
        /* the squasher: more pulses under a running pipe is what Linux does on this card; fewer than the pipe
         * needs is a picture lost */
        cdclk_change(os, cdclk_khz(os, mock_peek32(os, 0x46070), value),
                     "the core clock taken below what a running pipe needs");
        return false;
    case 0x102080:
        d->spi_addr = value;
        return false;
    case XD_GMBUS1:
        gmbus_command(os, value);
        return true;
    case 0xc4030:
    case 0xc4034: {
        /* the enables are kept; a detect bit written as 1 is cleared (0x3 of each pin's four bits) */
        u32 *latch = off == 0xc4030 ? &d->hpd_latch_ddi : &d->hpd_latch_tc;

        if (*latch & value & 0x33333333u)
            d->hpd_clears++;
        *latch &= ~(value & 0x33333333u);
        mock_poke32(os, off, value & 0x88888888u);
        return true;
    }
    default:
        break;
    }
    m = off >= 0x60000 && off < 0x74000 ? model_of_pipe((off >> 12) & 0xf) : -1;
    if (m >= 0) {
        struct mock_pipe *mp = &d->pipe[m];
        const unsigned int t = model_pipes[m];

        switch (off & ~0xf000u) {
        case 0x70008:
            if (!d->model_pipe)
                return false;
            if ((value & XD_TRANSCONF_ENABLE) && !transcoder_running(os, t)) {
                const u32 func = mock_peek32(os, XD_TRANS_DDI_FUNC_CTL(t));
                const struct xe_port_desc *pd = desc_by_ddi((int)XD_TRANS_DDI_PORT_OF(func));

                if (!main_well(os, XD_PW_IDX_PW_A + t))
                    violation(os, "a transcoder enabled with its pipe's power well off");
                if (!cdclk_locked(os))
                    violation(os, "a transcoder enabled without a core clock");
                if (!(func & XD_TRANS_DDI_FUNC_ENABLE) || !pd)
                    violation(os, "a transcoder enabled before its DDI function");
                else if (transcoder_tmds(os, t) ? !pll_locked(os, pd->phy) :
                         !(mock_peek32(os, XD_DDI_BUF_CTL(pd->ddi)) & XD_DDI_BUF_CTL_ENABLE) || !pll_locked(os, pd->phy))
                    violation(os, "a transcoder enabled on a port that is not running");
                if (mock_peek32(os, XD_PLANE_CTL(t)) & XD_PLANE_CTL_ENABLE)
                    violation(os, "a transcoder enabled with its plane already on");
                if (!transcoder_tmds(os, t) && (!mock_peek32(os, XD_PIPE_LINK_N1(t)) || !mock_peek32(os, XD_PIPE_DATA_N1(t))))
                    violation(os, "a transcoder enabled without its link ratios");
                if (XD_TRANS_DDI_MODE_OF(func) == 1 && (mock_peek32(os, XD_HSW_TVIDEO_DIP_CTL(t)) & XD_VIDEO_DIP_ENABLES))
                    violation(os, "a DVI transcoder enabled with data islands on");
                if (XD_TRANS_DDI_MODE_OF(func) == 0 && (mock_peek32(os, XD_HSW_TVIDEO_DIP_CTL(t)) & XD_VIDEO_DIP_ENABLE_AVI_HSW)) {
                    /* an AVI infoframe a monitor takes: its header, and bytes that sum to 0 (the hole at 3 aside) */
                    u8 b[32], sum = 0;
                    unsigned int k;

                    for (k = 0; k < 32; k++)
                        b[k] = (u8)(mock_peek32(os, XD_HSW_TVIDEO_DIP_AVI_DATA(t, k / 4)) >> (8 * (k % 4)));
                    for (k = 0; k < 18; k++)
                        if (k != 3)
                            sum = (u8)(sum + b[k]);
                    if (b[0] != 0x82 || b[1] != 2 || b[2] != 13 || b[3] || sum)
                        violation(os, "an HDMI transcoder enabled with an AVI infoframe no monitor takes");
                }
                if (cdclk_khz(os, mock_peek32(os, 0x46070), mock_peek32(os, 0x46008)) < (pipe_clock_khz(os, t) + 1) / 2)
                    violation(os, "a transcoder enabled with a core clock too slow for its pixel rate");
                mp->pipe_start_us = xe_os_time_us();
                mp->pipe_enables++;
            } else if (!(value & XD_TRANSCONF_ENABLE) && transcoder_running(os, t)) {
                mp->frames_at_stop = frame_count(os, (unsigned int)m);
                mp->pipe_disables++;
            }
            return false;
        case 0x70180:
            if (d->model_pipe && !(value & XD_PLANE_CTL_ENABLE))
                mp->plane_on = false;
            return false;
        case 0x7019c:
            if (d->model_pipe) {
                mock_poke32(os, off, value);
                arm_plane(os, (unsigned int)m, value);
                arm_surf(os, (unsigned int)m, value);
                return true;
            }
            return false;
        case 0x70084:                       /* CURBASE */
            if (d->model_pipe) {
                mock_poke32(os, off, value);
                arm_cursor(os, (unsigned int)m, value);
                return true;
            }
            return false;
        case 0x70058:
            mp->pipe_status &= ~value;
            return true;
        default:
            break;
        }
    }
    for (s = 0; s < 4; s++) {
        if (off == (u32)XD_DBUF_CTL_S(s)) {
            /* (slices 1 and 2 are on pipe A's bus, 3 and 4 on the bus of pipes C and D) */
            if (d->model_pipe && !(value & XD_DBUF_POWER_REQUEST) && (mock_peek32(os, off) & XD_DBUF_POWER_STATE)) {
                unsigned int q;

                for (q = 0; q < MOCK_PIPES; q++) {
                    const unsigned int op = model_pipes[q], bus = op <= 1 ? 0 : 2;
                    const u32 cfg = mock_peek32(os, XD_PLANE_BUF_CFG(op));

                    if (transcoder_running(os, op) && d->pipe[q].plane_on && s >= bus + (cfg & 0xfff) / 1024 &&
                        s <= bus + ((cfg >> 16) & 0xfff) / 1024)
                        violation(os, "a slice of the data buffer switched off under the pipe that uses it");
                }
            }
            mock_poke32(os, off, (value & ~XD_DBUF_POWER_STATE) | ((value & XD_DBUF_POWER_REQUEST) ? XD_DBUF_POWER_STATE : 0));
            return true;
        }
    }
    if (off >= 0x64000 && off < 0x64900) {
        const unsigned int ddi = (off - 0x64000) >> 8;

        if ((off & 0xff) == 0x10) {         /* DP_AUX_CH_CTL */
            if (value & XD_AUX_SEND_BUSY)
                aux_transaction(os, ddi, (value & XD_AUX_MESSAGE_SIZE_MASK) >> 20);
            else                            /* done and the errors are cleared by writing them */
                mock_poke32(os, off, mock_peek32(os, off) &
                            ~(value & (XD_AUX_DONE | XD_AUX_TIME_OUT_ERROR | XD_AUX_RECEIVE_ERROR)));
            return true;
        }
        if ((off & 0xff) == 0 && (value & XD_DDI_BUF_CTL_ENABLE)) {
            const struct xe_port_desc *pd = desc_by_ddi((int)ddi);

            if (pd && !pll_locked(os, pd->phy))
                violation(os, "a port's buffer enabled before its PLL locked");
            if (pd && !ddi_well(os, pd->ddi))
                violation(os, "a port's buffer enabled without its lanes' power");
            /* (an HDMI monitor that wakes with the clock and forgets what it was told over its status registers) */
            {
                unsigned int s;

                for (s = 0; s < MOCK_SINKS; s++) {
                    struct mock_sink *k = &D(os)->sink[s];

                    if (k->hdmi && k->sink_ddi == (int)ddi && k->scdc_forgets) {
                        k->scdc_forgets--;
                        k->scdc_tmds_config = 0;
                    }
                }
            }
        }
    }
    return false;
}

/* --- for the tests --------------------------------------------------------------------------------------------------- */
void mock_display_reset(struct xe_os *os)
{
    struct mock_display *d = D(os);
    /* what the G25H4 this was written against reports: DisplayPort 1.2 to old sources, 1.4 and HBR3 in the
     * extended field, four lanes, enhanced framing, TPS3 and TPS4, 4 ms between equalisation reads */
    static const u8 base[16] = { 0x12, 0x14, 0xc4, 0x81, 0x01, 0x00, 0x01, 0xc0, 0x02, 0x02, 0x06, 0x00, 0x00, 0x00, 0x81, 0x00 };
    static const u8 ext[16] = { 0x14, 0x1e, 0xc4, 0x81, 0x01, 0x00, 0x01, 0xc0, 0x02, 0x02, 0x06, 0x00, 0x00, 0x00, 0x81, 0x00 };
    unsigned int s;

    memset(d, 0, sizeof(*d));
    for (s = 0; s < MOCK_SINKS; s++) {
        d->sink[s].sink_ddi = -1;
        d->sink[s].sink_aux = -1;
        d->sink[s].ddc_pin = -1;
        memcpy(d->sink[s].dpcd, base, sizeof(base));
        memcpy(d->sink[s].dpcd_ext, ext, sizeof(ext));
    }
    d->orom_offset = 0x00030000;
    d->vbt_flash_at = 0x00030000 + 0x4a20;
}

static void plug(struct xe_os *os, unsigned int s, int ddi, int aux_ch, const u8 *edid, u32 edid_len)
{
    struct mock_display *d = D(os);

    d->sink[s].sink_ddi = ddi;
    d->sink[s].sink_aux = aux_ch;
    d->sink[s].edid = edid;
    d->sink[s].edid_len = edid_len;
    d->model_pipe = true;
}

/* A monitor on the port with that DDI index, answering on that AUX channel. */
void mock_display_plug(struct xe_os *os, int ddi, int aux_ch, const u8 *edid, u32 edid_len)
{
    plug(os, 0, ddi, aux_ch, edid, edid_len);
}

/* ... and a second one, on another port. */
void mock_display_plug_second(struct xe_os *os, int ddi, int aux_ch, const u8 *edid, u32 edid_len)
{
    plug(os, 1, ddi, aux_ch, edid, edid_len);
}

void mock_display_plug_hdmi(struct xe_os *os, unsigned int sink, int ddi, int ddc_pin, u8 level, const u8 *edid,
                            u32 edid_len)
{
    struct mock_sink *k;

    if (sink >= MOCK_SINKS)
        return;
    k = &D(os)->sink[sink];
    plug(os, sink, ddi, -1, edid, edid_len);
    k->hdmi = true;
    k->ddc_pin = ddc_pin;
    k->hdmi_level = level < 10 ? level : 9;
}

void mock_display_set_vbt(struct xe_os *os, const u8 *vbt, u32 len)
{
    D(os)->vbt = vbt;
    D(os)->vbt_len = len;
}

/* The latch of the pin of the port with that DDI index: a pulse is latched only where detection is enabled. */
static void hpd_latch(struct xe_os *os, int ddi, bool long_pulse)
{
    struct mock_display *d = D(os);
    const struct xe_port_desc *pd = desc_by_ddi(ddi);

    if (!pd)
        return;
    if (pd->hpd_ddi == 0xff) {
        if (mock_peek32(os, 0xc4034) & XD_ICP_TC_HPD_ENABLE(0))
            d->hpd_latch_tc |= long_pulse ? XD_ICP_TC_HPD_LONG_DETECT(0) : XD_ICP_TC_HPD_SHORT_DETECT(0);
    } else if (mock_peek32(os, 0xc4030) & XD_SHOTPLUG_CTL_DDI_HPD_ENABLE(pd->hpd_ddi)) {
        d->hpd_latch_ddi |= long_pulse ? XD_SHOTPLUG_CTL_DDI_HPD_LONG_DETECT(pd->hpd_ddi) :
                                         XD_SHOTPLUG_CTL_DDI_HPD_SHORT_DETECT(pd->hpd_ddi);
    }
}

/* The cable of monitor `sink` pulled: its pin goes down (a long pulse is latched), and the monitor forgets what
 * it was told (a monitor that is plugged in again knows nothing of a link). The port goes on sending to nobody. */
void mock_display_unplug(struct xe_os *os, unsigned int sink)
{
    struct mock_sink *k = &D(os)->sink[sink < MOCK_SINKS ? sink : 0];

    if (sink >= MOCK_SINKS || k->sink_ddi < 0)
        return;
    hpd_latch(os, k->sink_ddi, true);
    k->sink_ddi = k->sink_aux = -1;
    k->trained = false;
    k->lose_link = false;
    k->scdc_tmds_config = 0;
    memset(k->dpcd + 0x100, 0, sizeof(k->dpcd) - 0x100);
}

/* ... and a monitor plugged in while the driver runs: into that port, with that EDID. */
void mock_display_replug(struct xe_os *os, unsigned int sink, int ddi, int aux_ch, const u8 *edid, u32 edid_len)
{
    if (sink >= MOCK_SINKS)
        return;
    plug(os, sink, ddi, aux_ch, edid, edid_len);
    hpd_latch(os, ddi, true);
}

/* A monitor pulses its pin without going away: short ("look at me": the interrupt vector says why) or long. */
void mock_display_pulse(struct xe_os *os, unsigned int sink, bool long_pulse)
{
    struct mock_sink *k = &D(os)->sink[sink < MOCK_SINKS ? sink : 0];

    if (sink >= MOCK_SINKS || k->sink_ddi < 0)
        return;
    hpd_latch(os, k->sink_ddi, long_pulse);
    if (!long_pulse)
        k->dpcd[0x201] |= 0x04;             /* (CP_IRQ stands in for any reason) */
}

/*
 * The card lost its power and has it again (a system sleep): no pipe, plane or cursor runs and nothing is latched or
 * in flight on the DDC pins (their registers are zero again with the rest of BAR 0). The monitors stay plugged in;
 * having seen the signal go, they know nothing of a link, and an HDMI one is no longer told to scramble.
 */
void mock_display_power_cycle(struct xe_os *os)
{
    struct mock_display *d = D(os);
    unsigned int p, s;

    for (p = 0; p < MOCK_PIPES; p++) {
        struct mock_pipe *mp = &d->pipe[p];

        mp->plane_on = false;
        mp->pipe_start_us = 0;
        mp->scan_vram = 0;
        mp->pipe_status = 0;
        mp->surf_live = mp->surf_pending = mp->surf_pending_frame = 0;
        mp->surf_is_pending = false;
        mp->cursor_on = false;
        mp->cursor_mode = mp->cursor_base = mp->cursor_pos = 0;
    }
    for (s = 0; s < MOCK_SINKS; s++) {
        struct mock_sink *k = &d->sink[s];

        k->trained = false;
        k->lose_link = false;
        k->cr_reached = 0;
        k->edid_segment = k->edid_offset = 0;
        k->scdc_tmds_config = 0;
        memset(k->dpcd + 0x100, 0, sizeof(k->dpcd) - 0x100);
    }
    d->hpd_latch_ddi = d->hpd_latch_tc = 0;
    d->gmbus.active = d->gmbus.nak = d->gmbus.wait_phase = false;
    d->gmbus.remaining = 0;
    d->cdclk_changes_live = 0;
}
