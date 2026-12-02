// SPDX-License-Identifier: MIT
/*
 * HDMI on a DG2 port: the PLL settings that make a TMDS clock, and what limits that clock.
 *
 * The Synopsys PHY's PLL (MPLLB) is not computed here: Linux v6.12 has no algorithm for it under a licence it can
 * use either ("Can only support fixed HDMI frequencies until we have a proper algorithm", intel_mpllb_calc_state),
 * and lights HDMI on this card only at the 44 clocks it has a table for. So does this driver. The words below are
 * those tables' (drivers/gpu/drm/i915/display/intel_snps_phy.c, dg2_hdmi_25_175 .. dg2_hdmi_593407, in the order of
 * dg2_hdmi_tables[]), each field put in its place as intel_snps_phy_regs.h has them; every one gives its own clock
 * by intel_mpllb_calc_port_clock (xe_mpllb_clock, which the host tests run over all of them). Copyright (c) Intel
 * Corporation, MIT.
 *
 * The limits follow intel_hdmi.c (hdmi_port_clock_valid, intel_hdmi_max_tmds_clock,
 * intel_hdmi_source_max_tmds_clock) and intel_bios.c (intel_bios_hdmi_max_tmds_clock,
 * intel_bios_hdmi_level_shift), with one of this driver's own: no TMDS clock above 340 MHz, which would need
 * HDMI 2.0's scrambling, set up over the monitor's status registers (SCDC). Not done.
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

/*
 * The highest TMDS clock the monitor on an HDMI port may be sent: the port's (594 MHz on this display version, less
 * if the configuration table says so), the monitor's (its HDMI blocks; 165 MHz for a DVI monitor that says
 * nothing), and this driver's own 340 MHz.
 */
u32 xe_hdmi_max_tmds(const struct xe_vbt_port *vbt, const struct xe_edid_info *info)
{
    u32 max = XE_HDMI_SOURCE_MAX_TMDS;

    if (vbt->hdmi_max_tmds && vbt->hdmi_max_tmds < max)
        max = vbt->hdmi_max_tmds;
    if (info->max_tmds) {
        if (info->max_tmds < max)
            max = info->max_tmds;
    } else if (!info->hdmi && max > 165000) {
        max = 165000;
    }
    return max < XE_HDMI_MAX_TMDS ? max : XE_HDMI_MAX_TMDS;
}

/* Can a mode of this pixel clock go out of that HDMI port to that monitor, at 8 bits a colour? */
bool xe_hdmi_clock_ok(const struct xe_vbt_port *vbt, const struct xe_edid_info *info, u32 clock)
{
    return clock >= XE_HDMI_MIN_TMDS && clock <= xe_hdmi_max_tmds(vbt, info) && xe_hdmi_pll_state(clock);
}

/*
 * The AVI infoframe Linux sends an HDMI monitor for RGB (drm_hdmi_avi_infoframe_from_display_mode,
 * drm_hdmi_avi_infoframe_quant_range, hdmi_avi_infoframe_pack_only; intel_write_infoframe's hole): version 2, the
 * mode's CTA number and the picture aspect that number has, the active format "as the picture", underscanned,
 * graphics. The range is full (what macOS composites): Q says so where the monitor lets the range be chosen (its
 * video capability block's QS) or where full is the mode's default anyway (no CTA number, or 640 x 480); else Q is
 * "default", as CTA-861 requires. YQ follows Q only for an HDMI 2.0 monitor (one with HDMI Forum's block).
 */
void xe_hdmi_avi_infoframe(const struct xe_edid_info *info, const struct xe_mode *m, u8 out[XE_HDMI_AVI_BYTES])
{
    const u8 vic = xe_edid_cta_vic(m);
    const bool full_default = vic <= 1;
    const u8 aspect = !vic ? 0 : (vic == 1 || vic == 2) ? 1 : 2;     /* none, 4:3, 16:9 */
    const u8 q = info->rgb_qs || full_default ? 2 : 0;
    const u8 yq = info->scdc && q == 2 ? 1 : 0;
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
