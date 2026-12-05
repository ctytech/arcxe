// SPDX-License-Identifier: MIT
/*
 * HDMI on a DG2 port: the PLL settings that make a TMDS clock, and what limits that clock.
 *
 * Linux v6.12 does not compute the Synopsys PHY's PLL (MPLLB) for HDMI ("Can only support fixed HDMI frequencies
 * until we have a proper algorithm", intel_mpllb_calc_state): it has 44 settings and lights HDMI at those clocks
 * only. The words below are those tables' (drivers/gpu/drm/i915/display/intel_snps_phy.c, dg2_hdmi_25_175 ..
 * dg2_hdmi_593407, in the order of dg2_hdmi_tables[]), each field put in its place as intel_snps_phy_regs.h has
 * them; every one gives its own clock by intel_mpllb_calc_port_clock (xe_mpllb_clock, which the host tests run over
 * all of them). Copyright (c) Intel Corporation, MIT.
 *
 * Since ArcXe 0.30.0 a clock that has no table entry is computed (xe_hdmi_pll_compute), after the algorithm later
 * Linux has for it (intel_snps_hdmi_pll.c, Copyright (c) 2025 Synopsys, Inc., Intel Corporation, MIT; Linux keeps
 * the tables and computes the rest, as this file does). So a monitor's mode at any pixel clock can be lit, 3840 x
 * 2160 at 60 Hz with reduced blanking (533.25 MHz) for one.
 *
 * The limits follow intel_hdmi.c (hdmi_port_clock_valid, intel_hdmi_max_tmds_clock,
 * intel_hdmi_source_max_tmds_clock, intel_hdmi_compute_config's scrambling) and intel_bios.c
 * (intel_bios_hdmi_max_tmds_clock, intel_bios_hdmi_level_shift). Above 340 MHz the TMDS is HDMI 2.0's: scrambled,
 * with the clock lane at a fortieth of the bit rate, both told to the monitor over its status registers (SCDC)
 * before the port sends (xe_display.c, light).
 */
#include <string.h>
#include "xe_core.h"
#include "xe_display.h"

/* clock (kHz), MPLLB_CP, _DIV, _DIV2, _FRACN1, _FRACN2, _SSCEN, _SSCSTEP */
static const struct xe_mpllb_state dg2_hdmi[] = {
    {  25175, 0x0a801ef8, 0x280004a0, 0x00009080, 0xc000008f, 0x00478f37, 0x40000000, 0x00000000 },   /* dg2_hdmi_25_175 */
    {  27000, 0x0a801ef8, 0x280004a0, 0x0000908c, 0xc0000005, 0x00026666, 0x40000000, 0x00000000 },   /* dg2_hdmi_27_0 */
    {  74250, 0x08801ef8, 0x2b000460, 0x00009056, 0xc0000005, 0x00026666, 0x40000000, 0x00000000 },   /* dg2_hdmi_74_25 */
    { 148500, 0x08801ef8, 0x2b000440, 0x00009056, 0xc0000005, 0x00026666, 0x40000000, 0x00000000 },   /* dg2_hdmi_148_5 */
    { 297000, 0x0c801cf8, 0x2b000420, 0x00009056, 0xc000ffff, 0x66666666, 0x40000000, 0x00000000 },   /* dg2_hdmi_297 */
    { 594000, 0x08801ef8, 0x2b000400, 0x00009056, 0xc0000005, 0x00026666, 0x40000000, 0x00000000 },   /* dg2_hdmi_594 */
    {  25200, 0x0e801cf8, 0x280004a0, 0x00009080, 0xc000ffff, 0x0a3da3d7, 0x40000000, 0x00000000 },   /* dg2_hdmi_25200 */
    {  27027, 0x0c801cf8, 0x280004a0, 0x0000908c, 0xc000ffff, 0xb5db7c84, 0x40000000, 0x00000000 },   /* dg2_hdmi_27027 */
    {  28320, 0x0c801cf8, 0x280004a0, 0x00009094, 0xc000ffff, 0x76c89fbe, 0x40000000, 0x00000000 },   /* dg2_hdmi_28320 */
    {  30240, 0x0c801cf8, 0x280004a0, 0x000090a0, 0xc000ffff, 0xa5e2c49b, 0x40000000, 0x00000000 },   /* dg2_hdmi_30240 */
    {  31500, 0x0e801cf8, 0x2b000480, 0x00009044, 0xc000ffff, 0x66666666, 0x40000000, 0x00000000 },   /* dg2_hdmi_31500 */
    {  36000, 0x0c801cf8, 0x2b000480, 0x00009052, 0xc000ffff, 0x99989999, 0x40000000, 0x00000000 },   /* dg2_hdmi_36000 */
    {  40000, 0x0c801cf8, 0x2a000080, 0x00009060, 0x4000ffff, 0x00000000, 0x40000000, 0x00000000 },   /* dg2_hdmi_40000 */
    {  49500, 0x0c801cf8, 0x29000480, 0x0000907e, 0xc000ffff, 0x33333333, 0x40000000, 0x00000000 },   /* dg2_hdmi_49500 */
    {  50000, 0x0c801cf8, 0x29000080, 0x00009080, 0x4000ffff, 0x00000000, 0x40000000, 0x00000000 },   /* dg2_hdmi_50000 */
    {  57284, 0x0c801cf8, 0x28000480, 0x00009096, 0xc000ffff, 0xc225a786, 0x40000000, 0x00000000 },   /* dg2_hdmi_57284 */
    {  58000, 0x0c801cf8, 0x28000480, 0x00009098, 0xc000ffff, 0xcccbcccc, 0x40000000, 0x00000000 },   /* dg2_hdmi_58000 */
    {  65000, 0x0e801cf8, 0x2b000060, 0x00009048, 0x4000ffff, 0x00000000, 0x40000000, 0x00000000 },   /* dg2_hdmi_65000 */
    {  71000, 0x0c801cf8, 0x2b000460, 0x00009050, 0xc000ffff, 0xcccbcccc, 0x40000000, 0x00000000 },   /* dg2_hdmi_71000 */
    {  74176, 0x0c801cf8, 0x2b000460, 0x00009056, 0xc000ffff, 0xab35573e, 0x40000000, 0x00000000 },   /* dg2_hdmi_74176 */
    {  75000, 0x0c801cf8, 0x2b000060, 0x00009058, 0x4000ffff, 0x00000000, 0x40000000, 0x00000000 },   /* dg2_hdmi_75000 */
    {  78750, 0x0c801cf8, 0x2a000060, 0x0000905e, 0x4000ffff, 0x00000000, 0x40000000, 0x00000000 },   /* dg2_hdmi_78750 */
    {  85500, 0x0c801cf8, 0x2a000460, 0x00009068, 0xc000ffff, 0x66666666, 0x40000000, 0x00000000 },   /* dg2_hdmi_85500 */
    {  88750, 0x0e801ef8, 0x29000060, 0x0000906e, 0x4000ffff, 0x00000000, 0x40000000, 0x00000000 },   /* dg2_hdmi_88750 */
    { 106500, 0x0c801cf8, 0x28000460, 0x0000908a, 0xc000ffff, 0x33333333, 0x40000000, 0x00000000 },   /* dg2_hdmi_106500 */
    { 108000, 0x0c801cf8, 0x28000460, 0x0000908c, 0xc000ffff, 0x66666666, 0x40000000, 0x00000000 },   /* dg2_hdmi_108000 */
    { 115500, 0x0c801cf8, 0x28000460, 0x00009098, 0xc000ffff, 0x66666666, 0x40000000, 0x00000000 },   /* dg2_hdmi_115500 */
    { 119000, 0x0c801cf8, 0x28000460, 0x0000909e, 0xc000ffff, 0x33333333, 0x40000000, 0x00000000 },   /* dg2_hdmi_119000 */
    { 135000, 0x0e801ef8, 0x2b000040, 0x0000904c, 0x4000ffff, 0x00000000, 0x40000000, 0x00000000 },   /* dg2_hdmi_135000 */
    { 138500, 0x0c801cf8, 0x2b000440, 0x0000904e, 0xc000ffff, 0x66666666, 0x40000000, 0x00000000 },   /* dg2_hdmi_138500 */
    { 147160, 0x0c801cf8, 0x2b000440, 0x00009054, 0xc000ffff, 0x1a9fdd2f, 0x40000000, 0x00000000 },   /* dg2_hdmi_147160 */
    { 148352, 0x0c801cf8, 0x2b000440, 0x00009056, 0xc000ffff, 0xab35573e, 0x40000000, 0x00000000 },   /* dg2_hdmi_148352 */
    { 154000, 0x0c801af8, 0x2a000440, 0x0000905a, 0xc000ffff, 0x99989999, 0x40000000, 0x00000000 },   /* dg2_hdmi_154000 */
    { 162000, 0x0c801cf8, 0x2a000440, 0x00009060, 0xc000ffff, 0xcccbcccc, 0x40000000, 0x00000000 },   /* dg2_hdmi_162000 */
    { 209800, 0x0e801cf8, 0x28000440, 0x00009086, 0xc000ffff, 0x1eb8eb85, 0x40000000, 0x00000000 },   /* dg2_hdmi_209800 */
    { 241500, 0x0c801cf8, 0x28000440, 0x000090a0, 0xc000ffff, 0x99989999, 0x40000000, 0x00000000 },   /* dg2_hdmi_241500 */
    { 262750, 0x0e801cf8, 0x2b000420, 0x00009048, 0xc000ffff, 0xcccb8ccc, 0x40000000, 0x00000000 },   /* dg2_hdmi_262750 */
    { 267300, 0x0e801cf8, 0x2b000420, 0x0000904a, 0xc000ffff, 0x8f5b75c2, 0x40000000, 0x00000000 },   /* dg2_hdmi_267300 */
    { 268500, 0x0e801cf8, 0x2b000420, 0x0000904a, 0xc000ffff, 0x3333b333, 0x40000000, 0x00000000 },   /* dg2_hdmi_268500 */
    { 296703, 0x0c801cf8, 0x2b000420, 0x00009056, 0xc000ffff, 0x8fc45731, 0x40000000, 0x00000000 },   /* dg2_hdmi_296703 */
    { 319890, 0x0c801cf8, 0x2a000420, 0x0000905e, 0xc000ffff, 0x353ffa5e, 0x40000000, 0x00000000 },   /* dg2_hdmi_319890 */
    { 497750, 0x0c801ef8, 0x28000420, 0x000090a6, 0xc000ffff, 0xcccb8ccc, 0x40000000, 0x00000000 },   /* dg2_hdmi_497750 */
    { 592000, 0x0c801cf8, 0x2b000400, 0x00009056, 0xc000ffff, 0x33333333, 0x40000000, 0x00000000 },   /* dg2_hdmi_592000 */
    { 593407, 0x0c801cf8, 0x2b000400, 0x00009056, 0xc000ffff, 0x1d7d5738, 0x40000000, 0x00000000 },   /* dg2_hdmi_593407 */
};

const struct xe_mpllb_state *xe_hdmi_pll_state(u32 clock)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(dg2_hdmi); i++)
        if (dg2_hdmi[i].clock == clock)
            return &dg2_hdmi[i];
    return NULL;
}

unsigned int xe_hdmi_pll_states(const struct xe_mpllb_state **states)
{
    *states = dg2_hdmi;
    return ARRAY_SIZE(dg2_hdmi);
}

static u64 isqrt64(u64 x)
{
    u64 m = 1ull << 62, y = 0;

    while (m > x)
        m >>= 2;
    for (; m; m >>= 2) {
        const u64 b = y + m;

        y >>= 1;
        if (x >= b) {
            x -= b;
            y += m;
        }
    }
    return y;
}

/* The value at x of the line from (0, y1) to (dx, y2). */
static u64 curve_at(u64 y1, u64 y2, u32 x, u32 dx)
{
    return y2 >= y1 ? y1 + (y2 - y1) * x / dx : y1 - (y1 - y2) * x / dx;
}

/*
 * The PLL's setting for any TMDS clock from 25 to 600 MHz (kHz), computed.
 *
 * The dividers are Linux's (compute_hdmi_tmds_pll): the oscillator runs at five times the TMDS clock times the
 * power of two that puts it between 2.5 and 5 GHz, the reference is 50 MHz (100 MHz halved), the multiplier's
 * fraction is in sixteen bits of quotient and sixteen of remainder over 0xffff. The oscillator's band and the two
 * charge-pump currents come from Synopsys's three curves over the oscillator's frequency, four straight pieces each
 * (dg2_curve_0, _1, _2; the second set of pieces is for an oscillator above 5 GHz, which no TMDS clock up to 600 MHz
 * needs):
 *
 *   integral      = 17921328.16 x R / (c0 x c1 x c2 x 2)                    R: oscillator over reference
 *   proportional  = 1460281 x sqrt(4 x c0 x integral x R / (275 x c1 x c2))
 *
 * which is get_ana_cp_int_prop with its scale factors multiplied out, both rounded to the nearest whole number. The
 * arithmetic here is this file's own, not Linux's line by line: Linux's, in the copy read (its interpolation
 * divides a negative slope as an unsigned number, and one division of a curve by its scale gives 0), does not give
 * the charge-pump values of Linux's own tables, and this does: for the 38 clocks of the table above that Intel
 * generated (25200 and all after it) and for 297 MHz, every word comes out as the table has it, which the host
 * tests hold it to. The other five entries are older settings made by hand; the table is asked first, so they are
 * what is used for their clocks, as in Linux.
 */
void xe_hdmi_pll_compute(u32 clock, struct xe_mpllb_state *out)
{
    static const u32 piece_khz[5] = { 2500000, 3000000, 3500000, 4000000, 5000000 };
    /* each curve at a piece's two ends: c0 times 1e9, c1 as it is, c2 times 1e12 */
    static const u64 c0[4][2] = { { 34149871, 39803269 }, { 36034544, 40601014 }, { 35646940, 40016109 },
                                  { 35127987, 41889522 } };
    static const u64 c1[4][2] = { { 851770000000ull, 793852271600ull }, { 956726035800ull, 888572071600ull },
                                  { 1093797909000ull, 1035281939000ull }, { 1319412424000ull, 1172790000000ull } };
    static const u64 c2[4][2] = { { 2186930000ull, 2835287134ull }, { 2395395343ull, 2932270687ull },
                                  { 2351887545ull, 2861031697ull }, { 2294149152ull, 3091730000ull } };
    const u32 ref_khz = 50000;
    u32 tx_div = 0, vco_khz, mult, frac, quot, rem, a, x, dx, cp_int, cp_prop, fracn;
    u64 v0, v1, v2, r;

    memset(out, 0, sizeof(*out));
    if (clock < XE_HDMI_MIN_TMDS || clock > XE_HDMI_SOURCE_MAX_TMDS)
        return;
    while (tx_div < 5 && (((u64)clock * 5) << (tx_div + 1)) <= 4999999)
        tx_div++;
    vco_khz = (clock * 5u) << tx_div;
    mult = (vco_khz / ref_khz - 16) * 2;
    frac = (u32)(((u64)(vco_khz % ref_khz) << 32) / ref_khz);
    quot = frac >> 16;
    rem = frac & 0xffff;
    rem -= rem >> 15;
    fracn = quot || rem;

    for (a = 0; a < 3 && vco_khz > piece_khz[a + 1]; a++)
        ;
    x = vco_khz - piece_khz[a];
    dx = piece_khz[a + 1] - piece_khz[a];
    v0 = curve_at(c0[a][0], c0[a][1], x, dx);
    v1 = curve_at(c1[a][0], c1[a][1], x, dx);
    v2 = curve_at(c2[a][0], c2[a][1], x, dx);
    /* (c0 x c1 x c2 as 1e8 times it: seven digits of each factor, which is more than the curves are good for) */
    r = v0 * (v1 / 1000000) / 10000 * (v2 / 1000);
    r = (112008301ull * 160 * vco_khz + r / 2) / r;
    cp_int = r < 1 ? 1 : r > 127 ? 127 : (u32)r;
    /* (ten thousand times the square of the proportional current, so that its root is the current in hundredths) */
    r = v0 * cp_int * vco_khz / ((v1 / 1000000) * (v2 / 1000) / 1000000);
    r = (isqrt64(r * 6203405 / 1000000000) + 50) / 100;
    cp_prop = r < 1 ? 1 : r > 127 ? 127 : (u32)r;

    out->clock = clock;
    /* MPLLB_CP: integral, its gain (64), proportional, its gain (124) */
    out->cp = (cp_int << 25) | (64u << 17) | (cp_prop << 9) | (124u << 1);
    /* MPLLB_DIV: the divide-by-five clock, V2I 2, the oscillator's band, the phase mixer with a fraction, TX divider */
    out->div = (1u << 29) | (2u << 26) | ((3 - a) << 24) | (fracn << 10) | (tx_div << 5);
    /* MPLLB_DIV2: HDMI divider 1, the reference halved, the multiplier */
    out->div2 = (1u << 15) | (1u << 12) | mult;
    out->fracn1 = (fracn << 31) | (1u << 30) | 0xffffu;
    out->fracn2 = (rem << 16) | quot;
    out->sscen = 1u << 30;
}

/* The PLL's setting for a TMDS clock: Linux's table's where it has one, else computed. False: no such clock. */
bool xe_hdmi_pll(u32 clock, struct xe_mpllb_state *out)
{
    const struct xe_mpllb_state *s = xe_hdmi_pll_state(clock);

    if (s)
        *out = *s;
    else
        xe_hdmi_pll_compute(clock, out);
    return out->clock == clock && clock != 0;
}

/* The clock a PLL setting gives, kHz, from a 100 MHz reference (intel_mpllb_calc_port_clock). */
u32 xe_mpllb_clock(const struct xe_mpllb_state *s)
{
    const u32 ref_div = (s->div2 >> 12) & 7, mult = (s->div2 & 0xfff) / 2 + 16, tx_div = (s->div >> 5) & 7;
    u32 refclk = 100000, quot = 0, rem = 0, den = 1;
    u64 num, d;

    if (!ref_div)
        return 0;
    refclk >>= ref_div - 1;
    if (s->fracn1 & (1u << 31)) {
        quot = s->fracn2 & 0xffff;
        rem = s->fracn2 >> 16;
        den = s->fracn1 & 0xffff;
        if (!den)
            return 0;
    }
    num = (u64)refclk * (((u64)mult << 16) + quot) + ((u64)refclk * rem + den / 2) / den;
    d = 10ull << (tx_div + 16);
    return (u32)((num + d / 2) / d);
}

/* What the port itself sends at most: 600 MHz on this display version, less if the configuration table says so. */
static u32 source_max_tmds(const struct xe_vbt_port *vbt)
{
    return vbt->hdmi_max_tmds && vbt->hdmi_max_tmds < XE_HDMI_SOURCE_MAX_TMDS ? vbt->hdmi_max_tmds :
                                                                                XE_HDMI_SOURCE_MAX_TMDS;
}

/* May the TMDS to this monitor be scrambled at all: an HDMI 2.0 monitor that can be told so, on a port that goes
 * above 340 MHz (source_supports_scrambling: a board with an HDMI 1.4 retimer behind the port says so by its limit). */
static bool can_scramble(const struct xe_vbt_port *vbt, const struct xe_edid_info *info)
{
    return info->hdmi && info->scdc && info->scramble && source_max_tmds(vbt) > XE_HDMI_SCRAMBLE_ABOVE;
}

/*
 * The highest TMDS clock the monitor on an HDMI port may be sent: the port's, the monitor's (its HDMI blocks; 165
 * MHz for a DVI monitor that says nothing), and 340 MHz where the TMDS cannot be scrambled.
 */
u32 xe_hdmi_max_tmds(const struct xe_vbt_port *vbt, const struct xe_edid_info *info)
{
    u32 max = source_max_tmds(vbt);

    if (info->max_tmds) {
        if (info->max_tmds < max)
            max = info->max_tmds;
    } else if (!info->hdmi && max > 165000) {
        max = 165000;
    }
    if (max > XE_HDMI_SCRAMBLE_ABOVE && !can_scramble(vbt, info))
        max = XE_HDMI_SCRAMBLE_ABOVE;
    return max;
}

/* Can a mode of this pixel clock go out of that HDMI port to that monitor, at 8 bits a colour? */
bool xe_hdmi_clock_ok(const struct xe_vbt_port *vbt, const struct xe_edid_info *info, u32 clock)
{
    return clock >= XE_HDMI_MIN_TMDS && clock <= xe_hdmi_max_tmds(vbt, info);
}

/* Is the TMDS of that clock scrambled to that monitor: always above 340 MHz, below it where the monitor says it
 * takes that too (intel_hdmi_compute_config). */
bool xe_hdmi_scrambled(const struct xe_vbt_port *vbt, const struct xe_edid_info *info, u32 clock)
{
    return can_scramble(vbt, info) && (clock > XE_HDMI_SCRAMBLE_ABOVE || info->scramble_low);
}

/*
 * The AVI infoframe Linux sends an HDMI monitor for RGB (drm_hdmi_avi_infoframe_from_display_mode,
 * drm_hdmi_avi_infoframe_quant_range, hdmi_avi_infoframe_pack_only; intel_write_infoframe's hole): version 2, the
 * mode's CTA number and the picture aspect that number has, the active format "as the picture", underscanned,
 * graphics. The range is full (what macOS composites): Q says so where the monitor lets the range be chosen (its
 * video capability block's QS) or where full is the mode's default anyway (no CTA number, or 640 x 480); else Q is
 * "default", as CTA-861 requires. YQ follows Q only for an HDMI 2.0 monitor (one with HDMI Forum's block). A number
 * above 64 (the 3840 x 2160 timings) is said only to an HDMI 2.0 monitor: an older one knows them by HDMI's own
 * numbers in a vendor infoframe, which this driver does not send, and takes the timing without a number
 * (drm_mode_cea_vic).
 */
void xe_hdmi_avi_infoframe(const struct xe_edid_info *info, const struct xe_mode *m, u8 out[XE_HDMI_AVI_BYTES])
{
    const u8 known = xe_edid_cta_vic(m);
    const u8 vic = known > 64 && !info->hdmi2 ? 0 : known;
    const bool full_default = vic <= 1;
    const u8 aspect = !vic ? 0 : (vic == 1 || vic == 2 || vic == 17) ? 1 : 2;   /* none, 4:3, 16:9 */
    const u8 q = info->rgb_qs || full_default ? 2 : 0;
    const u8 yq = info->hdmi2 && q == 2 ? 1 : 0;
    unsigned int i;
    u8 sum = 0;

    memset(out, 0, XE_HDMI_AVI_BYTES);
    out[0] = 0x82;                          /* HB0..2: type AVI, version 2, 13 bytes */
    out[1] = 0x02;
    out[2] = 0x0d;
    /* out[3]: the hole the DIP registers have after the header (ECC) */
    out[5] = (u8)((0 << 5) | (1 << 4) | 2);         /* PB1: RGB, active format present, underscanned */
    out[6] = (u8)((0 << 6) | (aspect << 4) | 8);    /* PB2: no colorimetry, the picture aspect, active = picture */
    out[7] = (u8)(q << 2);                          /* PB3: quantization range */
    out[8] = vic;                                   /* PB4 */
    out[9] = (u8)(yq << 6);                         /* PB5: YQ, content graphics, no repetition */
    for (i = 0; i < 3; i++)
        sum = (u8)(sum + out[i]);
    for (i = 5; i < XE_HDMI_AVI_BYTES; i++)
        sum = (u8)(sum + out[i]);
    out[4] = (u8)(0x100 - sum);                     /* PB0: the checksum of header and payload */
}

/* The row of the transmitter table (xe_dp.c, dg2_snps_trans) an HDMI port's lanes take: the configuration table's
 * own when it has one (version 158 and later), else the last row (dg2_snps_trans.hdmi_default_entry). */
unsigned int xe_hdmi_level(const struct xe_vbt_port *vbt)
{
    return vbt->hdmi_level >= 0 && vbt->hdmi_level <= 9 ? (unsigned int)vbt->hdmi_level : 9;
}
