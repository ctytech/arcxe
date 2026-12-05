/* SPDX-License-Identifier: MIT */
/*
 * HDMI and the third head (ArcXe 0.23.0): the PLL settings, the limits on a TMDS clock, what the configuration table
 * and the EDID say of an HDMI port and monitor, the DDC pins through the model's GMBUS, and three monitors lit at
 * once (two DisplayPort, one HDMI on pipe D) with nothing of one head's picture touched by the others.
 */

/* A detailed timing descriptor (18 bytes). */
static void hdmi_put_dtd(u8 *d, u32 clock_khz, u16 ha, u16 hb, u16 hso, u16 hsw, u16 va, u16 vb, u16 vso, u16 vsw,
                         u8 flags)
{
    const u32 c = clock_khz / 10;

    d[0] = (u8)c;
    d[1] = (u8)(c >> 8);
    d[2] = (u8)ha;
    d[3] = (u8)hb;
    d[4] = (u8)(((ha >> 8) << 4) | (hb >> 8));
    d[5] = (u8)va;
    d[6] = (u8)vb;
    d[7] = (u8)(((va >> 8) << 4) | (vb >> 8));
    d[8] = (u8)hso;
    d[9] = (u8)hsw;
    d[10] = (u8)(((vso & 0xf) << 4) | (vsw & 0xf));
    d[11] = (u8)(((hso >> 8) << 6) | ((hsw >> 8) << 4) | ((vso >> 4) << 2) | (vsw >> 4));
    d[12] = 0x58;                               /* 600 x 340 mm */
    d[13] = 0x54;
    d[14] = 0x21;
    d[17] = flags;
}

static void hdmi_sum(u8 *block)
{
    u8 sum = 0;
    unsigned int i;

    for (i = 0; i < 127; i++)
        sum = (u8)(sum + block[i]);
    block[127] = (u8)(0u - sum);
}

/*
 * The EDID of an HDMI monitor of 2560 x 1440: a base block (preferred 2560 x 1440 at 60 Hz, 241.5 MHz, one of the
 * PLL's settings; 640 x 480, 800 x 600 and 1024 x 768 as established timings) and a CTA extension (1080p, 720p,
 * 480p, 640 x 480 by code; a 2560 x 1440 at 75 Hz of 302 MHz, which is no setting the PLL has). `vsdb`: HDMI's own
 * vendor block (else the monitor is a DVI one), with `max5` x 5 MHz as its TMDS limit (0: none given); `hf`: HDMI
 * Forum's block, with `hf_max5` and the status registers.
 */
static bool hdmi_edid_qs;                   /* the extension has a video capability block with QS */
static u8 hdmi_edid_hf_flags = 0x80;        /* HDMI Forum's block, byte 6: SCDC present (0x80), LTE_340Mcsc_scramble (0x08) */

static u32 hdmi_make_edid(u8 *e, bool vsdb, u8 max5, bool hf, u8 hf_max5)
{
    static const u8 header[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
    static const char name[13] = { 'H', 'D', 'M', 'I', ' ', 'T', 'E', 'S', 'T', '\n', ' ', ' ', ' ' };
    u8 *x = e + 128;
    unsigned int i, at;

    memset(e, 0, 256);
    memcpy(e, header, sizeof(header));
    e[8] = 0x52;                                /* "TST" */
    e[9] = 0x74;
    e[10] = 0x34;
    e[11] = 0x12;
    e[18] = 1;
    e[19] = 3;
    e[20] = 0x80;                               /* digital */
    e[21] = 60;
    e[22] = 34;
    e[23] = 120;
    e[24] = 0x0a;
    e[35] = 0x21;                               /* 640 x 480 and 800 x 600 at 60 Hz */
    e[36] = 0x08;                               /* 1024 x 768 at 60 Hz */
    for (i = 38; i < 54; i++)
        e[i] = 1;
    hdmi_put_dtd(e + 54, 241500, 2560, 160, 48, 32, 1440, 41, 3, 5, 0x1a);
    e[72 + 3] = 0xfc;                           /* the monitor's name */
    memcpy(e + 72 + 5, name, sizeof(name));
    e[90 + 3] = 0x10;                           /* two descriptors of nothing */
    e[108 + 3] = 0x10;
    e[126] = 1;
    hdmi_sum(e);

    x[0] = 0x02;
    x[1] = 0x03;
    at = 4;
    x[at++] = (2 << 5) | 4;                     /* video: 1080p (native), 720p, 480p, 640 x 480 */
    x[at++] = 0x80 | 16;
    x[at++] = 4;
    x[at++] = 3;
    x[at++] = 1;
    if (vsdb) {
        x[at++] = (3 << 5) | 7;
        x[at++] = 0x03;
        x[at++] = 0x0c;
        x[at++] = 0x00;
        x[at++] = 0x10;                         /* physical address 1.0.0.0 */
        x[at++] = 0x00;
        x[at++] = 0x00;
        x[at++] = max5;
    }
    if (hf) {
        x[at++] = (3 << 5) | 7;
        x[at++] = 0xd8;
        x[at++] = 0x5d;
        x[at++] = 0xc4;
        x[at++] = 0x01;
        x[at++] = hf_max5;
        x[at++] = hdmi_edid_hf_flags;
        x[at++] = 0x00;
    }
    if (hdmi_edid_qs) {
        x[at++] = (7 << 5) | 2;                 /* extended tag 0: video capability, QS */
        x[at++] = 0x00;
        x[at++] = 0x40;
    }
    x[2] = (u8)at;
    hdmi_put_dtd(x + at, 302000, 2560, 160, 48, 32, 1440, 41, 3, 5, 0x1a);
    hdmi_sum(x);
    return 256;
}

static void test_hdmi_tables(void)
{
    const struct xe_mpllb_state *st, *s;
    struct xe_vbt_port vbt;
    struct xe_edid_info info;
    unsigned int n, i;

    /* every setting Linux has gives its own clock by Linux's formula, is an HDMI one, and is found by its clock */
    n = xe_hdmi_pll_states(&st);
    CHECK(n == 44);
    for (i = 0; i < n; i++) {
        const u32 c = xe_mpllb_clock(&st[i]);

        CHECK(c + 1 >= st[i].clock && c <= st[i].clock + 1);
        CHECK(st[i].div2 & XD_SNPS_PHY_MPLLB_HDMI_DIV_MASK);
        CHECK(!(st[i].div & XD_SNPS_PHY_MPLLB_FORCE_EN));
        CHECK(xe_hdmi_pll_state(st[i].clock) == &st[i]);
    }
    s = xe_hdmi_pll_state(241500);
    CHECK(s && s->cp == 0x0c801cf8 && s->div == 0x28000440 && s->div2 == 0x000090a0 && s->fracn2 == 0x99989999);
    CHECK(xe_hdmi_pll_state(148500) && xe_hdmi_pll_state(25175) && xe_hdmi_pll_state(594000));
    CHECK(!xe_hdmi_pll_state(241700) && !xe_hdmi_pll_state(0) && !xe_hdmi_pll_state(302000));

    /*
     * A clock the table has not is computed (ArcXe 0.30.0). The computation is held to Linux's own results: for the
     * 38 settings Intel generated (25200 and all after it) and for 297 MHz it gives the table's words, every one;
     * the five older settings differ in how they write the same clock.
     */
    {
        struct xe_mpllb_state c;
        unsigned int same = 0;
        u32 clock;

        for (i = 0; i < n; i++) {
            xe_hdmi_pll_compute(st[i].clock, &c);
            CHECK(c.clock == st[i].clock && xe_mpllb_clock(&c) == st[i].clock);
            if (c.cp == st[i].cp && c.div == st[i].div && c.div2 == st[i].div2 && c.fracn1 == st[i].fracn1 &&
                c.fracn2 == st[i].fracn2 && c.sscen == st[i].sscen && c.sscstep == st[i].sscstep)
                same++;
            else
                CHECK(i < 6 && i != 4);
        }
        CHECK(same == 39);
        /* every clock from 25 to 600 MHz: its own clock back by Linux's formula, an HDMI setting, the charge pump's
         * currents where the table's are (6 or 7, and 13 to 15), the oscillator's band and the divider in range */
        for (clock = XE_HDMI_MIN_TMDS; clock <= XE_HDMI_SOURCE_MAX_TMDS; clock += clock < 30000 || clock > 590000 ? 1 : 7) {
            xe_hdmi_pll_compute(clock, &c);
            CHECK(c.clock == clock && xe_mpllb_clock(&c) == clock);
            CHECK((c.div2 & XD_SNPS_PHY_MPLLB_HDMI_DIV_MASK) && !(c.div & XD_SNPS_PHY_MPLLB_FORCE_EN));
            CHECK((c.cp >> 25) >= 5 && (c.cp >> 25) <= 8 && ((c.cp >> 9) & 0x7f) >= 12 && ((c.cp >> 9) & 0x7f) <= 16);
            CHECK(((c.div >> 5) & 7) <= 5 && ((c.div >> 26) & 3) == 2 && (c.cp & 0x00fe00fe) == ((64u << 17) | (124u << 1)));
        }
        /* 3840 x 2160 at 60 Hz with reduced blanking, which no table has; outside 25 to 600 MHz there is nothing */
        CHECK(xe_hdmi_pll(533250, &c) && c.clock == 533250 && xe_mpllb_clock(&c) == 533250 && c.div2 == 0x0000904a);
        CHECK(xe_hdmi_pll(241500, &c) && c.cp == s->cp && c.fracn2 == s->fracn2);
        CHECK(xe_hdmi_pll(594000, &c) && c.cp == 0x08801ef8 && c.fracn1 == 0xc0000005);     /* (the table's, asked first) */
        CHECK(!xe_hdmi_pll(24999, &c) && !xe_hdmi_pll(600001, &c) && !xe_hdmi_pll(0, &c));
        xe_hdmi_pll_compute(24999, &c);
        CHECK(!c.clock && !c.div);
    }

    /* the limits: at least 25 MHz, at most what port and monitor allow, and 340 MHz to a monitor that cannot be sent
     * scrambled TMDS */
    memset(&vbt, 0, sizeof(vbt));
    vbt.hdmi_level = -1;
    memset(&info, 0, sizeof(info));
    info.hdmi = true;
    CHECK(xe_hdmi_max_tmds(&vbt, &info) == XE_HDMI_SCRAMBLE_ABOVE);
    CHECK(xe_hdmi_clock_ok(&vbt, &info, 241500) && xe_hdmi_clock_ok(&vbt, &info, 25175) && xe_hdmi_clock_ok(&vbt, &info, 319890));
    CHECK(xe_hdmi_clock_ok(&vbt, &info, 241700) && xe_hdmi_clock_ok(&vbt, &info, 340000) && !xe_hdmi_clock_ok(&vbt, &info, 24999));
    CHECK(!xe_hdmi_clock_ok(&vbt, &info, 497750) && !xe_hdmi_clock_ok(&vbt, &info, 594000) &&
          !xe_hdmi_clock_ok(&vbt, &info, 340001));
    CHECK(!xe_hdmi_scrambled(&vbt, &info, 241500) && !xe_hdmi_scrambled(&vbt, &info, 594000));
    info.max_tmds = 300000;
    CHECK(xe_hdmi_clock_ok(&vbt, &info, 297000) && !xe_hdmi_clock_ok(&vbt, &info, 319890));
    /* a limit above 340 MHz without the status registers to say "scrambled" over: 340 MHz */
    info.max_tmds = 600000;
    CHECK(xe_hdmi_max_tmds(&vbt, &info) == XE_HDMI_SCRAMBLE_ABOVE);
    /* an HDMI 2.0 monitor: up to its limit and the port's 600 MHz, scrambled above 340 MHz only */
    info.hdmi2 = info.scdc = info.scramble = true;
    CHECK(xe_hdmi_max_tmds(&vbt, &info) == 600000 && xe_hdmi_clock_ok(&vbt, &info, 594000) &&
          xe_hdmi_clock_ok(&vbt, &info, 533250) && !xe_hdmi_clock_ok(&vbt, &info, 600001));
    CHECK(xe_hdmi_scrambled(&vbt, &info, 594000) && xe_hdmi_scrambled(&vbt, &info, 340001) &&
          !xe_hdmi_scrambled(&vbt, &info, 340000) && !xe_hdmi_scrambled(&vbt, &info, 148500));
    /* ... one that takes scrambled TMDS at the low rates too is sent it at every rate */
    info.scramble_low = true;
    CHECK(xe_hdmi_scrambled(&vbt, &info, 148500) && xe_hdmi_scrambled(&vbt, &info, 594000));
    info.scramble_low = false;
    info.max_tmds = 450000;
    CHECK(xe_hdmi_max_tmds(&vbt, &info) == 450000 && !xe_hdmi_clock_ok(&vbt, &info, 594000));
    info.max_tmds = 600000;
    /* a port the board limits to 340 MHz or less (an HDMI 1.4 part behind it) scrambles nothing */
    vbt.hdmi_max_tmds = 340000;
    CHECK(xe_hdmi_max_tmds(&vbt, &info) == 340000 && !xe_hdmi_scrambled(&vbt, &info, 340000));
    info.scramble_low = true;
    CHECK(!xe_hdmi_scrambled(&vbt, &info, 148500));
    info.scramble_low = false;
    vbt.hdmi_max_tmds = 165000;
    CHECK(xe_hdmi_clock_ok(&vbt, &info, 148500) && !xe_hdmi_clock_ok(&vbt, &info, 241500));
    /* a DVI monitor that names no limit: single-link DVI's 165 MHz */
    vbt.hdmi_max_tmds = 0;
    memset(&info, 0, sizeof(info));
    CHECK(xe_hdmi_max_tmds(&vbt, &info) == 165000 && !xe_hdmi_clock_ok(&vbt, &info, 241500));
    /* the transmitter row: the table's, the last row when it gives none or one past the end */
    CHECK(xe_hdmi_level(&vbt) == 9);
    vbt.hdmi_level = 3;
    CHECK(xe_hdmi_level(&vbt) == 3);
    vbt.hdmi_level = 0;
    CHECK(xe_hdmi_level(&vbt) == 0);
    vbt.hdmi_level = 31;
    CHECK(xe_hdmi_level(&vbt) == 9);
}

static void test_hdmi_edid_and_table(void)
{
    struct xe_vbt_port ports[XE_PORT_COUNT];
    struct xe_edid_info info;
    u8 e[256], vbt[DISP_VBT_MAX];
    char why[80];
    u32 len, i;
    bool vga = false, p1080 = false, p75 = false;

    /* an HDMI monitor: its blocks, its modes */
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, true, 68, false, 0), &info) == 0);
    CHECK(info.hdmi && info.max_tmds == 340000 && !info.scdc && !info.hdmi2 && !info.scramble && !strcmp(info.name, "HDMI TEST"));
    CHECK(info.modes[0].clock == 241500 && (info.modes[0].flags & XE_MODE_PREFERRED) && (info.modes[0].flags & XE_MODE_PHSYNC));
    for (i = 0; i < info.nmodes; i++) {
        vga |= info.modes[i].hdisplay == 640 && info.modes[i].clock == 25175;
        p1080 |= info.modes[i].hdisplay == 1920 && info.modes[i].clock == 148500;
        p75 |= info.modes[i].hdisplay == 2560 && info.modes[i].clock == 302000;
    }
    CHECK(vga && p1080 && p75);
    /* HDMI Forum's block: its limit above 340 MHz and the status registers */
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, true, 68, true, 120), &info) == 0);
    CHECK(info.hdmi && info.max_tmds == 600000 && info.scdc && info.hdmi2 && info.scramble && !info.scramble_low);
    /* ... one that gives no more than 340 MHz leaves the other's */
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, true, 60, true, 60), &info) == 0 && info.max_tmds == 300000 && info.scdc);
    /* ... one that names no rate has the registers and is not said to take scrambled TMDS; LTE_340Mcsc_scramble */
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, true, 60, true, 0), &info) == 0 && info.scdc && info.hdmi2 && !info.scramble);
    hdmi_edid_hf_flags = 0x88;
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, true, 60, true, 120), &info) == 0 && info.scramble && info.scramble_low);
    hdmi_edid_hf_flags = 0x80;
    /* a DVI monitor: no HDMI block; and an HDMI one that names no limit */
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, false, 0, false, 0), &info) == 0 && !info.hdmi && !info.max_tmds);
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, true, 0, false, 0), &info) == 0 && info.hdmi && !info.max_tmds);
    /* the video capability block's QS: the RGB range can be chosen */
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, true, 68, false, 0), &info) == 0 && !info.rgb_qs);
    hdmi_edid_qs = true;
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, true, 68, false, 0), &info) == 0 && info.rgb_qs && info.hdmi);
    hdmi_edid_qs = false;
    /* the CTA numbers of the timings this driver knows */
    for (i = 0; i < info.nmodes; i++) {
        const u8 vic = xe_edid_cta_vic(&info.modes[i]);

        if (info.modes[i].hdisplay == 1920 && info.modes[i].clock == 148500 && info.modes[i].htotal == 2200)
            CHECK(vic == 16);
        if (info.modes[i].hdisplay == 2560)
            CHECK(vic == 0);
    }
    /* the DisplayPort monitor of the other tests is no HDMI one */
    CHECK(xe_edid_parse(disp_edid, sizeof(disp_edid), &info) == 0 && !info.hdmi && !info.scdc);

    /* the configuration table: the HDMI port's DDC pins, its transmitter row, its limit; the others' too */
    len = disp_make_vbt(vbt, true, 249);
    CHECK(xe_vbt_parse(vbt, len, ports, why, sizeof(why)) == 0);
    CHECK(ports[XE_PORT_C].ddc_pin == 3 && ports[XE_PORT_C].hdmi_level == 7 && ports[XE_PORT_C].hdmi_max_tmds == 0);
    CHECK(ports[XE_PORT_C].child_len == 39 && ports[XE_PORT_C].child[16] == 2 && ports[XE_PORT_C].bdb == 249);
    CHECK(ports[XE_PORT_B].ddc_pin == 2 && ports[XE_PORT_D].ddc_pin == 4 && ports[XE_PORT_A].ddc_pin == 1);
    CHECK(ports[XE_PORT_B].hdmi_level == 0);    /* (the table's own field, which Linux takes as it is) */
    /* the limit's field (BDB 204 on), and a table from before the row's field (158) */
    vbt[48 + 22 + 11 + 3 + 5 + 3 * 39 + 7] = (4 << 5) | 7;
    CHECK(xe_vbt_parse(vbt, len, ports, why, sizeof(why)) == 0 && ports[XE_PORT_C].hdmi_max_tmds == 340000);
    vbt[48 + 22 + 11 + 3 + 5 + 3 * 39 + 7] = (2 << 5) | 7;
    CHECK(xe_vbt_parse(vbt, len, ports, why, sizeof(why)) == 0 && ports[XE_PORT_C].hdmi_max_tmds == 165000);
    vbt[48 + 22 + 11 + 3 + 5 + 3 * 39 + 19] = 0;                /* no pins named: the port's own */
    CHECK(xe_vbt_parse(vbt, len, ports, why, sizeof(why)) == 0 && ports[XE_PORT_C].ddc_pin == 3);
    len = disp_make_vbt(vbt, true, 150);
    CHECK(xe_vbt_parse(vbt, len, ports, why, sizeof(why)) == 0 && ports[XE_PORT_C].hdmi_level == -1 &&
          ports[XE_PORT_C].hdmi_max_tmds == 0);
}

/*
 * Three monitors: DisplayPort on B and D, HDMI on C. Heads 0 and 1 take the DisplayPort ones as two heads did
 * before, head 2 the HDMI one, on pipe D, in slice 4, in HDMI mode with an AVI infoframe at the table's transmitter
 * row (7; the model's monitor locks at that row only). Each comes, changes mode and goes with the others' pictures
 * running.
 */
static void test_display_three_heads(void)
{
    struct xe_display_request req = { .port = -1 }, req1 = { .port = -1 }, req2 = { .port = -1 };
    struct ArcXeDisplayState st;
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX], hedid[256];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    u32 live0, disables0, disables1, i, possible = 0, not_possible = 0;

    if (!os)
        return;
    os->disp.sink[1].need_vswing = 1;
    mock_display_plug_second(os, 7, 7, disp_edid, sizeof(disp_edid));       /* port D: DDI 7, AUX channel 7 */
    mock_display_plug_hdmi(os, 2, 2, 3, 7, hedid, hdmi_make_edid(hedid, true, 68, false, 0));  /* port C, pins 3 */
    live0 = xe.vram_mgr.live;
    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 3);
    CHECK(d->ports[XE_PORT_C].hdmi_sink && !d->ports[XE_PORT_C].dp_sink && d->ports[XE_PORT_C].info.hdmi);
    CHECK(d->ports[XE_PORT_B].dp_sink && d->ports[XE_PORT_D].dp_sink && !d->ports[XE_PORT_B].hdmi_sink);
    CHECK(d->gmbus_transfers >= 2 && !d->gmbus_naks && !d->gmbus_timeouts && os->disp.gmbus.stops >= 2);
    CHECK(d->ports[XE_PORT_C].edid_len == 256 && !memcmp(d->ports[XE_PORT_C].edid, hedid, 256));
    /* nothing went over port C's AUX channel, and its AUX power was never asked for */
    CHECK(!(mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(2)));
    /* DisplayPort first: head 0 and head 1 would take B and D, head 2 the HDMI monitor */
    CHECK(xe_display_auto_port(d, &d->head[0]) == XE_PORT_B);

    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].port == XE_PORT_B && !d->head[0].hdmi);
    CHECK(xe_display_auto_port(d, &d->head[1]) == XE_PORT_D);
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && d->head[1].port == XE_PORT_D && d->head[1].pipe == 2);
    arcxe_core_display_state(&xe, 2, &st);
    CHECK(!st.active && st.monitorPort == XE_PORT_C && st.sinkHdmiPort && st.sinkHdmi && st.sinkMaxTmds == 340000);
    CHECK(st.sinks == ((1u << XE_PORT_B) | (1u << XE_PORT_C) | (1u << XE_PORT_D)) && st.hdmiSinks == (1u << XE_PORT_C));
    for (i = 0; i < st.nmodes; i++) {
        if (st.modes[i].flags & ARCXE_MODE_POSSIBLE)
            possible++;
        else
            not_possible++;
        /* (302 MHz: no setting Linux's table has, and computed since ArcXe 0.30.0) */
        if (st.modes[i].clock == 241500 || st.modes[i].clock == 148500 || st.modes[i].clock == 302000)
            CHECK(st.modes[i].flags & ARCXE_MODE_POSSIBLE);
    }
    CHECK(possible >= 7 && not_possible == 0);
    disables0 = os->disp.pipe[0].pipe_disables;
    disables1 = os->disp.pipe[1].pipe_disables;

    /* head 2: the HDMI monitor on pipe D, the other two pictures running throughout */
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && d->head[2].active && d->head[2].port == XE_PORT_C);
    CHECK(d->head[2].pipe == 3 && d->head[2].hdmi && d->head[2].hdmi_level == 7 && d->head[2].mode.clock == 241500);
    CHECK(mock_display_hdmi_signal(os, 2) && !mock_display_hdmi_signal(os, 0));
    CHECK(os->disp.pipe[0].pipe_disables == disables0 && os->disp.pipe[1].pipe_disables == disables1);
    CHECK(xe_display_check(&xe, 0, 50) == 0 && xe_display_check(&xe, 1, 50) == 0 && xe_display_check(&xe, 2, 50) == 0);
    CHECK(xe_display_link_check(&xe, 2) == 0);
    /* transcoder D: port C selected, HDMI mode (an HDMI monitor), 8 bits, enabled; clocked by PHY C at 241.5 MHz;
     * port C's buffer reversed */
    CHECK((mock_peek32(os, 0x63400) >> 27) == (0x10 | 3) && XD_TRANS_DDI_MODE_OF(mock_peek32(os, 0x63400)) == 0);
    CHECK((mock_peek32(os, 0x4614c) >> 28) == 3 && (mock_peek32(os, 0x46018) >> 31) && (mock_peek32(os, 0x16a004) >> 31));
    CHECK(mock_peek32(os, 0x64200) == (XD_DDI_BUF_CTL_ENABLE | XD_DDI_BUF_PORT_REVERSAL));
    /* the general control packet (empty) and the AVI infoframe: RGB, active format as the picture, underscanned; an
     * IT timing (no CTA number): no aspect, full range stated (Q 2, its default anyway); no link N */
    CHECK((mock_peek32(os, 0x63200) & XD_VIDEO_DIP_ENABLES) == (XD_VIDEO_DIP_ENABLE_GCP_HSW | XD_VIDEO_DIP_ENABLE_AVI_HSW));
    CHECK(mock_peek32(os, 0x63210) == 0 && mock_peek32(os, 0x63220) == 0x000d0282 && !mock_peek32(os, 0x63044));
    CHECK((mock_peek32(os, 0x63224) & 0xffffff00u) == 0x08081200u && mock_peek32(os, 0x63228) == 0);
    CHECK(!mock_peek32(os, 0x63230) && !mock_peek32(os, 0x6323c) && d->head[2].hdmi_mode);
    /* pipe D's power well, port C's lanes; no AUX for port C; slices 3 and 4 both, each pipe its own blocks */
    CHECK((mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(8)) && (mock_peek32(os, 0x45454) & XD_PWR_WELL_REQ(2)));
    CHECK(!(mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(2)));
    CHECK((xe_os_read32(os, 0x44300) & (1u << 30)) && (xe_os_read32(os, 0x44304) & (1u << 30)));
    CHECK(mock_peek32(os, 0x7327c) == ((2015u << 16) | 1024u) && mock_peek32(os, 0x7227c) == (991u << 16));
    CHECK(mock_peek32(os, 0x7317c) == ((2047u << 16) | 2016u));
    CHECK(os->disp.pipe[2].plane_on && os->disp.pipe[2].scan_vram == d->head[2].fb.vram_offset);
    CHECK(xe.vram_mgr.live == live0 + 3 && d->head[2].ggtt_base != d->head[1].ggtt_base);
    arcxe_core_display_state(&xe, 2, &st);
    CHECK(st.active && st.hdmi && st.port == XE_PORT_C && st.linkRate == 241500 && !st.lanes && st.modeIndex == 1);
    CHECK(st.heads == 7 && st.hdmiLevel == 7);
    /* the port head 2 has is not another head's */
    req.port = XE_PORT_C;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_EBUSY && d->head[0].port == XE_PORT_B);
    req.port = -1;

    /* a monitor with status registers: what it says it locked to is read and kept */
    os->disp.sink[2].scdc = true;
    d->ports[XE_PORT_C].info.scdc = true;
    CHECK(xe_display_check(&xe, 2, 20) == 0 && d->head[2].link.status[0] == 0x0f);
    /* ... one that can scramble and was left scrambling by somebody else: told to stop before the port sends */
    d->ports[XE_PORT_C].info.max_tmds = 600000;
    d->ports[XE_PORT_C].info.hdmi2 = d->ports[XE_PORT_C].info.scramble = true;
    os->disp.sink[2].scdc_tmds_config = 0x3;
    CHECK(!mock_display_hdmi_signal(os, 2));
    req2 = (struct xe_display_request){ .port = -1 };
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && os->disp.sink[2].scdc_tmds_config == 0 && os->disp.sink[2].scdc_writes == 1);
    CHECK(mock_display_hdmi_signal(os, 2) && xe_display_check(&xe, 2, 20) == 0 && d->head[2].mode.clock == 241500);
    /* (and not told again when it is right) */
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && os->disp.sink[2].scdc_writes == 1);

    /* head 2's mode changed: 1080p; deep colour asked for is refused for 8 bits; the others untouched. 1080p is CTA
     * code 16 (16:9), whose default range is limited: this monitor cannot be told otherwise (no QS), so Q is "default";
     * it is an HDMI 2.0 monitor now (SCDC), but YQ follows a Q of full only */
    req2.width = 1920; req2.height = 1080; req2.bpc = 10;
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && d->head[2].mode.clock == 148500 && d->head[2].bpc == 8);
    CHECK((mock_peek32(os, 0x63224) & 0xffffff00u) == 0x00281200u && mock_peek32(os, 0x63228) == 16);
    /* ... one that can be told: Q full, and YQ full with it (an HDMI 2.0 monitor) */
    d->ports[XE_PORT_C].info.rgb_qs = true;
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && (mock_peek32(os, 0x63224) & 0xffffff00u) == 0x08281200u &&
          mock_peek32(os, 0x63228) == (16u | (0x40u << 8)));
    d->ports[XE_PORT_C].info.rgb_qs = false;
    /* DVI by hand to the same monitor: no data islands, DVI mode, and a picture all the same */
    req2.hdmi_dvi = true;
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && !d->head[2].hdmi_mode && XD_TRANS_DDI_MODE_OF(mock_peek32(os, 0x63400)) == 1);
    CHECK(!(mock_peek32(os, 0x63200) & XD_VIDEO_DIP_ENABLES) && mock_display_hdmi_signal(os, 2));
    /* ... and another transmitter row by hand: the monitor of this board locks at row 7 only */
    req2.hdmi_dvi = false;
    req2.hdmi_level_plus1 = 5;
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && d->head[2].hdmi_level == 4 && !mock_display_hdmi_signal(os, 2));
    req2.hdmi_level_plus1 = 0;
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && d->head[2].hdmi_level == 7 && d->head[2].hdmi_mode);
    CHECK(mock_display_hdmi_signal(os, 2) && xe_display_check(&xe, 2, 50) == 0);
    CHECK(os->disp.pipe[0].pipe_disables == disables0 && os->disp.pipe[1].pipe_disables == disables1);
    /* a mode Linux's table has no setting for (302 MHz): lit with a computed one; back to 1080p */
    req2 = (struct xe_display_request){ .port = -1, .width = 2560, .height = 1440, .refresh_hz = 75 };
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && d->head[2].active && d->head[2].mode.clock == 302000);
    CHECK(mock_display_hdmi_signal(os, 2) && xe_display_check(&xe, 2, 50) == 0 && !d->head[2].hdmi_scrambling);
    CHECK(mock_peek32(os, 0x16a01c) == ((1u << 15) | (1u << 12) | 88u));       /* PHY C: 3.02 GHz over 50 MHz, less 16, doubled */
    /* a mode the monitor does not list: refused before anything is touched */
    req2.refresh_hz = 90;
    CHECK(xe_display_modeset(&xe, 2, &req2) == -XE_EINVAL && d->head[2].active && d->head[2].mode.clock == 302000);
    req2 = (struct xe_display_request){ .port = -1, .width = 1920, .height = 1080 };
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && d->head[2].mode.clock == 148500 && mock_display_hdmi_signal(os, 2));
    /* head 0 to a mode that needs a faster core clock: raised under pipes C and D */
    req.width = 2560; req.height = 1440; req.refresh_hz = 240;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->cdclk == 489600 && mock_display_hdmi_signal(os, 2));
    CHECK(xe_display_check(&xe, 1, 50) == 0 && xe_display_check(&xe, 2, 50) == 0);

    /* head 2 dark alone: port C, its PLL, pipe D's power; slices 3 and 4 stay for pipe C */
    xe_display_head_off(&xe, 2);
    CHECK(!d->head[2].active && d->head[1].active && d->head[0].active && !mock_display_hdmi_signal(os, 2));
    CHECK(!(mock_peek32(os, 0x64200) >> 31) && !(mock_peek32(os, 0x46018) >> 31) && !(mock_peek32(os, 0x73008) >> 31));
    CHECK(!(mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(8)) && !(mock_peek32(os, 0x45454) & XD_PWR_WELL_REQ(2)));
    CHECK((xe_os_read32(os, 0x44300) & (1u << 30)) && (xe_os_read32(os, 0x44304) & (1u << 30)));
    CHECK(xe_display_check(&xe, 0, 50) == 0 && xe_display_check(&xe, 1, 50) == 0 && xe.vram_mgr.live == live0 + 2);
    /* head 1 dark, head 2 lit again beside head 0: slices 3 and 4 for it, slice 4's blocks. (Told no port, head 2
     * would take the DisplayPort monitor that is free now: DisplayPort first.) */
    xe_display_head_off(&xe, 1);
    req2 = (struct xe_display_request){ .port = -1 };
    CHECK(xe_display_auto_port(d, &d->head[2]) == XE_PORT_D);
    req2.port = XE_PORT_C;
    CHECK(xe_display_modeset(&xe, 2, &req2) == 0 && d->head[2].port == XE_PORT_C && mock_display_hdmi_signal(os, 2));
    CHECK((xe_os_read32(os, 0x44300) & (1u << 30)) && (xe_os_read32(os, 0x44304) & (1u << 30)) &&
          mock_peek32(os, 0x7327c) == ((2015u << 16) | 1024u));
    CHECK(xe_display_check(&xe, 0, 50) == 0 && xe_display_check(&xe, 2, 50) == 0);
    /* ... and head 1 back beside it: its port is D again (DisplayPort first) */
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && d->head[1].port == XE_PORT_D && mock_display_hdmi_signal(os, 2));
    CHECK(xe_display_check(&xe, 1, 50) == 0 && xe_display_check(&xe, 2, 50) == 0);

    /* the HDMI monitor unplugged and back: the port read anew over its pins */
    mock_display_unplug(os, 2);
    CHECK(xe_display_detect_port(&xe, XE_PORT_C) == 0 && !d->ports[XE_PORT_C].hdmi_sink && d->ports[XE_PORT_C].changes == 1);
    xe_display_head_off(&xe, 2);
    mock_display_replug(os, 2, 2, -1, hedid, 256);
    CHECK(xe_display_detect_port(&xe, XE_PORT_C) == 1 && d->ports[XE_PORT_C].hdmi_sink);
    /* a monitor whose DDC pins do not answer: plugged in, nothing to light, a refusal counted */
    os->disp.sink[2].ddc_deaf = true;
    CHECK(xe_display_detect_port(&xe, XE_PORT_C) == 0 && !d->ports[XE_PORT_C].hdmi_sink && d->gmbus_naks >= 1);
    os->disp.sink[2].ddc_deaf = false;
    /*
     * A pin that stays down with the monitor there (seen on a card: port C's, with two monitors). Linux does not see
     * such a monitor; this driver asks the port's DDC pins (ArcXe 0.30.0), at detection and at the looks.
     */
    {
        struct xe_display_hpd hpd;
        const u32 c = 1u << XE_PORT_C;
        unsigned int k;

        os->disp.sink[2].hpd_low = true;
        CHECK(xe_display_detect(&xe) == 3 && d->ports[XE_PORT_C].connected && d->ports[XE_PORT_C].hdmi_sink);
        CHECK(!(d->hpd_isr & XD_SDE_DDI_HOTPLUG(2)) && (d->ddc_seen & c) && (xe_display_hpd_live(&xe) & c));
        CHECK(xe_display_hpd_look(&xe, &hpd) && (hpd.live & c) && !(hpd.pins & c) && (hpd.ddc & c));
        CHECK(xe_display_detect_port(&xe, XE_PORT_C) == 1);
        /* its cable pulled: one probe without an answer is not yet a monitor gone, two are (a second apart) */
        os->disp.sink[2].ddc_deaf = true;
        for (k = 0; k < 4; k++)
            CHECK(xe_display_hpd_look(&xe, &hpd));
        CHECK((hpd.live & c) && d->ddc_miss[XE_PORT_C] == 1);
        for (k = 0; k < 4; k++)
            CHECK(xe_display_hpd_look(&xe, &hpd));
        CHECK(!(hpd.live & c) && !(hpd.ddc & c) && !(d->ddc_seen & c));
        CHECK(xe_display_detect_port(&xe, XE_PORT_C) == 0 && !d->ports[XE_PORT_C].hdmi_sink);
        /* ... and back: seen at the next probe, read anew */
        os->disp.sink[2].ddc_deaf = false;
        for (k = 0; k < 4; k++)
            CHECK(xe_display_hpd_look(&xe, &hpd));
        CHECK((hpd.live & c) && (hpd.ddc & c) && xe_display_detect_port(&xe, XE_PORT_C) == 1 && d->ports[XE_PORT_C].hdmi_sink);
        /* a pin that is up is the pin's word alone: nothing is asked over DDC, and what DDC said is forgotten */
        os->disp.sink[2].hpd_low = false;
        k = d->ddc_probes;
        CHECK(xe_display_hpd_look(&xe, &hpd) && (hpd.live & c) && (hpd.pins & c) && !(hpd.ddc & c) && d->ddc_probes == k);
        /* the pin goes down with the monitor still there (it sleeps): asked at that very look, so never seen gone */
        os->disp.sink[2].hpd_low = true;
        CHECK(xe_display_hpd_look(&xe, &hpd) && (hpd.live & c) && !(hpd.pins & c) && d->ddc_probes == k + 1);
        os->disp.sink[2].hpd_low = false;
        /* a DisplayPort port is not asked over DDC: its pin and its AUX channel say everything */
        CHECK(!xe_display_ddc_probe(&xe, XE_PORT_B) && !xe_display_ddc_probe(&xe, XE_PORT_COUNT));
        /* by hand (Linux's connector forced on) a port is taken as up whatever pin and DDC say */
        os->disp.sink[2].hpd_low = os->disp.sink[2].ddc_deaf = true;
        CHECK(xe_display_hpd_look(&xe, &hpd));
        for (k = 0; k < 8; k++)
            CHECK(xe_display_hpd_look(&xe, &hpd));
        CHECK(!(hpd.live & c) && xe_display_detect_port(&xe, XE_PORT_C) == 0 && !d->ports[XE_PORT_C].connected);
        CHECK(arcxe_core_display_force_port(&xe, XE_PORT_C, 1) == c);
        CHECK(xe_display_hpd_look(&xe, &hpd) && (hpd.live & c));
        CHECK(xe_display_detect_port(&xe, XE_PORT_C) == 0 && d->ports[XE_PORT_C].connected && !d->ports[XE_PORT_C].hdmi_sink);
        os->disp.sink[2].ddc_deaf = false;
        CHECK(xe_display_detect_port(&xe, XE_PORT_C) == 1 && d->ports[XE_PORT_C].hdmi_sink);
        CHECK(arcxe_core_display_force_port(&xe, XE_PORT_C, 0) == 0);
        os->disp.sink[2].hpd_low = false;
    }

    xe_display_disable(&xe);
    CHECK(!d->head[0].active && !d->head[1].active && !d->head[2].active && !(mock_peek32(os, 0x73008) >> 31));
    CHECK(!(mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(8)) && !(mock_peek32(os, 0x64200) >> 31));
    disp_down(&xe, os);
}

/* A card with an HDMI monitor alone: head 0 lights it (no firmware picture), and a DVI monitor at 165 MHz at most. */
static void test_display_hdmi_alone(void)
{
    struct xe_display_request req = { .port = -1 };
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX], hedid[256];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;

    if (!os)
        return;
    mock_display_unplug(os, 0);
    mock_display_plug_hdmi(os, 2, 2, 3, 7, hedid, hdmi_make_edid(hedid, false, 0, false, 0));    /* DVI */
    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 1 && !d->ports[XE_PORT_C].info.hdmi);
    /* the preferred mode is 241.5 MHz, more than single-link DVI: asked for by size, refused; asked for as "the
     * preferred", the largest that can be lit instead (1080p at 60 Hz, not the 640 x 480 the list has first) */
    req.width = 2560; req.height = 1440;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_EINVAL && !d->head[0].active);
    req.width = 0; req.height = 0;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].mode.clock == 148500 && d->head[0].mode.hdisplay == 1920);
    req.width = 1920; req.height = 1080;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].port == XE_PORT_C && d->head[0].hdmi && d->head[0].pipe == 0);
    CHECK(mock_display_hdmi_signal(os, 2) && xe_display_check(&xe, 0, 50) == 0);
    CHECK((mock_peek32(os, 0x60400) >> 27) == (0x10 | 3) && (mock_peek32(os, 0x46140) >> 28) == 3);
    /* a DVI monitor: DVI mode, no data islands */
    CHECK(XD_TRANS_DDI_MODE_OF(mock_peek32(os, 0x60400)) == 1 && !(mock_peek32(os, 0x60200) & XD_VIDEO_DIP_ENABLES) &&
          !d->head[0].hdmi_mode);
    /* a board that wants another transmitter row than the table's: no picture (the driver goes by the table) */
    os->disp.sink[2].hdmi_level = 5;
    CHECK(!mock_display_hdmi_signal(os, 2));
    os->disp.sink[2].hdmi_level = 7;
    xe_display_disable(&xe);
    CHECK(disp_all_dark(os) && !(mock_peek32(os, 0x64200) >> 31) && !mock_display_hdmi_signal(os, 2));
    disp_down(&xe, os);
}

/*
 * The EDID of a real 3840 x 2160 HDMI 2.0 monitor (an MSI PS321URV), as this driver read it over the DDC pins of an
 * A750's HDMI connector: preferred 3840 x 2160 at 60 Hz with reduced blanking (533.25 MHz, no setting Linux's table
 * has), the CTA timings up to 3840 x 2160 at 60 Hz (594 MHz), HDMI Forum's block with 600 MHz and the status
 * registers, and a video capability block with QS.
 */
static const u8 hdmi4k_edid[256] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x36, 0x69, 0xa9, 0x3d, 0x77, 0x00, 0x00, 0x00,
    0x08, 0x1f, 0x01, 0x03, 0x80, 0x47, 0x28, 0x78, 0x3a, 0xdd, 0x75, 0xae, 0x4f, 0x44, 0xad, 0x27,
    0x0b, 0x50, 0x54, 0x23, 0x08, 0x00, 0x81, 0x40, 0x81, 0x80, 0x95, 0x00, 0x81, 0xc0, 0xb3, 0x00,
    0xd1, 0xc0, 0x01, 0x01, 0x01, 0x01, 0x4d, 0xd0, 0x00, 0xa0, 0xf0, 0x70, 0x3e, 0x80, 0x30, 0x30,
    0x35, 0x00, 0xc4, 0x8f, 0x21, 0x00, 0x00, 0x1a, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40,
    0x58, 0x2c, 0x45, 0x00, 0xc4, 0x8f, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x1e,
    0x3c, 0x1e, 0x86, 0x36, 0x00, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc,
    0x00, 0x4d, 0x53, 0x49, 0x20, 0x50, 0x53, 0x33, 0x32, 0x31, 0x55, 0x52, 0x56, 0x0a, 0x01, 0x99,
    0x02, 0x03, 0x4c, 0xf1, 0x4f, 0x01, 0x02, 0x03, 0x11, 0x12, 0x13, 0x0e, 0x0f, 0x1d, 0x1e, 0x90,
    0x04, 0x60, 0x61, 0x5f, 0x23, 0x09, 0x07, 0x07, 0x83, 0x01, 0x00, 0x00, 0xe2, 0x00, 0x6a, 0x6b,
    0x03, 0x0c, 0x00, 0x10, 0x00, 0x38, 0x3c, 0x20, 0x00, 0x20, 0x01, 0x67, 0xd8, 0x5d, 0xc4, 0x01,
    0x78, 0x80, 0x03, 0x68, 0x1a, 0x00, 0x00, 0x01, 0x01, 0x28, 0x3c, 0xe6, 0xe3, 0x05, 0xe3, 0x01,
    0xe4, 0x0f, 0x00, 0x30, 0x00, 0xe6, 0x06, 0x07, 0x01, 0x73, 0x5a, 0x17, 0x56, 0x5e, 0x00, 0xa0,
    0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0x00, 0xc4, 0x8f, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc9,
};

/*
 * Four monitors on an A750's four connectors (ArcXe 0.30.0): DisplayPort on A, B and D, the 3840 x 2160 HDMI 2.0
 * monitor on C. Head 3 is pipe B, which shares slices 1 and 2 of the data buffer with pipe A: with four heads
 * configured, head 0 has slice 1 alone from its first mode set, and head 3 comes, changes mode and goes in slice 2
 * with nothing of the other three's pictures changing. The HDMI monitor is lit at its preferred 533.25 MHz, which is
 * HDMI 2.0: a computed PLL setting, scrambled, the clock lane at a fortieth, and the monitor told so first.
 */
static void test_display_four_heads(void)
{
    struct xe_display_request req = { .port = -1 }, req3 = { .port = -1 };
    struct ArcXeDisplayState st;
    struct xe_display_hpd hpd;
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    const struct xe_edid_info *info;
    u32 live0, dis[3], i, k4 = 0, k30 = 0, func;

    if (!os)
        return;
    os->disp.sink[1].need_vswing = os->disp.sink[3].need_vswing = 1;
    mock_display_plug_second(os, 7, 7, disp_edid, sizeof(disp_edid));       /* port D */
    mock_display_replug(os, 3, 0, 0, disp_edid, sizeof(disp_edid));         /* port A: DDI 0, AUX channel 0 */
    mock_display_plug_hdmi(os, 2, 2, 3, 7, hdmi4k_edid, sizeof(hdmi4k_edid));       /* port C, DDC pins 3 */
    os->disp.sink[2].scdc = true;
    live0 = xe.vram_mgr.live;
    xe.opt.display_heads = 4;
    CHECK(xe_display_init(&xe) == 0 && d->split_ab && xe_display_detect(&xe) == 4);
    info = &d->ports[XE_PORT_C].info;
    CHECK(d->ports[XE_PORT_C].hdmi_sink && !strcmp(info->name, "MSI PS321URV") && info->hdmi && info->hdmi2 && info->scdc);
    CHECK(info->scramble && !info->scramble_low && info->max_tmds == 600000 && info->rgb_qs);
    CHECK(info->modes[0].clock == 533250 && info->modes[0].hdisplay == 3840 && info->modes[0].vdisplay == 2160 &&
          (info->modes[0].flags & XE_MODE_PREFERRED));
    for (i = 0; i < info->nmodes; i++) {
        if (info->modes[i].clock == 594000 && info->modes[i].htotal == 4400)
            k4 = i + 1;                         /* 3840 x 2160 at 60 Hz by its CTA number, 97 */
        if (info->modes[i].clock == 297000 && info->modes[i].hdisplay == 3840 && info->modes[i].htotal == 4400)
            k30 = i + 1;                        /* ... at 30 Hz, number 95 */
        CHECK(xe_display_mode_possible(&xe, XE_PORT_C, &info->modes[i]));
    }
    CHECK(k4 && k30 && xe_edid_cta_vic(&info->modes[k4 - 1]) == 97 && xe_edid_cta_vic(&info->modes[k30 - 1]) == 95);

    /* heads 0 to 2 take the DisplayPort monitors in port order: A, B, D. Pipe A has slice 1 alone: its plane blocks
     * 0 to 991, its cursor the 32 above, and slice 2 is not even powered */
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].port == XE_PORT_A && d->head[0].pipe == 0);
    CHECK(d->head[0].ddb_count == 1024 && d->head[0].slices == 0x1);
    CHECK(mock_peek32(os, 0x7027c) == (991u << 16) && mock_peek32(os, 0x7017c) == ((1023u << 16) | 992u));
    CHECK((xe_os_read32(os, 0x45008) & (1u << 30)) && !(xe_os_read32(os, 0x44fe8) & (1u << 30)));
    CHECK(xe_display_modeset(&xe, 1, &req) == 0 && d->head[1].port == XE_PORT_B && d->head[1].pipe == 2);
    CHECK(xe_display_modeset(&xe, 2, &req) == 0 && d->head[2].port == XE_PORT_D && d->head[2].pipe == 3);
    CHECK(xe_display_auto_port(d, &d->head[3]) == XE_PORT_C);
    for (i = 0; i < 3; i++)
        dis[i] = os->disp.pipe[i].pipe_disables;

    /* head 3: the HDMI monitor on pipe B, at its preferred mode */
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && d->head[3].active && d->head[3].pipe == 1 && d->head[3].port == XE_PORT_C);
    CHECK(d->head[3].mode.clock == 533250 && d->head[3].mode.hdisplay == 3840 && d->head[3].hdmi && d->head[3].hdmi_mode);
    CHECK(d->head[3].hdmi_scrambling && d->head[3].hdmi_high_ratio && d->head[3].fb.width == 3840 && d->head[3].fb.stride == 15360);
    /* the monitor was told, once, before the port sent: scrambled, a fortieth; and it has a picture */
    CHECK(os->disp.sink[2].scdc_tmds_config == 0x3 && os->disp.sink[2].scdc_writes == 1 && mock_display_hdmi_signal(os, 2));
    /* transcoder B: port C, HDMI mode, scrambling, the high TMDS rate; clocked by PHY C, whose PLL is the computed
     * setting (5.3325 GHz... halved: 2.66625 GHz over 50 MHz is 53.325: multiplier (53 - 16) x 2) */
    func = mock_peek32(os, 0x61400);
    CHECK((func >> 27) == (0x10 | 3) && XD_TRANS_DDI_MODE_OF(func) == 0 && (func & XD_TRANS_DDI_HDMI_SCRAMBLING) &&
          (func & XD_TRANS_DDI_HIGH_TMDS_CHAR_RATE));
    CHECK((mock_peek32(os, 0x46144) >> 28) == 3 && mock_peek32(os, 0x16a01c) == ((1u << 15) | (1u << 12) | 74u));
    CHECK((mock_peek32(os, 0x61200) & XD_VIDEO_DIP_ENABLES) == (XD_VIDEO_DIP_ENABLE_GCP_HSW | XD_VIDEO_DIP_ENABLE_AVI_HSW));
    /* the AVI infoframe: no CTA number (not a CTA timing), full range said (QS), and YQ with it (HDMI 2.0) */
    CHECK((mock_peek32(os, 0x61224) & 0xffffff00u) == 0x08081200u && mock_peek32(os, 0x61228) == (0x40u << 8));
    /* pipe B's power well, slice 2 with its blocks 1024 to 2015 and the cursor's above; pipe A's as they were */
    CHECK((mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(XD_PW_IDX_PW_A + 1)) && (xe_os_read32(os, 0x44fe8) & (1u << 30)));
    CHECK(mock_peek32(os, 0x7127c) == ((2015u << 16) | 1024u) && mock_peek32(os, 0x7117c) == ((2047u << 16) | 2016u));
    CHECK(mock_peek32(os, 0x7027c) == (991u << 16) && d->head[3].ddb_start == 1024 && d->head[3].slices == 0x2);
    CHECK(os->disp.pipe[3].plane_on && os->disp.pipe[3].scan_vram == d->head[3].fb.vram_offset);
    /* the core clock carries half of 533.25 MHz, raised under the three running pipes, none of which was touched */
    CHECK(d->cdclk >= 266625 && d->cdclk_live_changes >= 1);
    for (i = 0; i < 3; i++)
        CHECK(os->disp.pipe[i].pipe_disables == dis[i]);
    for (i = 0; i < 4; i++)
        CHECK(xe_display_check(&xe, i, 50) == 0);
    CHECK(d->head[3].link.status[0] == 0x0f && d->head[3].link.status[1] == 0x01 && xe_display_link_check(&xe, 3) == 0);
    CHECK(xe.vram_mgr.live == live0 + 4);
    arcxe_core_display_state(&xe, 3, &st);
    CHECK(st.active && st.hdmi && st.hdmiMode && st.hdmiScrambled == 2 && st.linkRate == 533250 && st.heads == 15);
    CHECK(st.fbWidth == 3840 && st.fbHeight == 2160 && st.modeIndex == 1 && st.sinkMaxTmds == 600000);

    /* the same picture at the CTA timing (594 MHz): Linux's own table setting, and the timing's number in the
     * infoframe (97, 16:9) for an HDMI 2.0 monitor */
    req3.mode_index = k4;
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && d->head[3].mode.clock == 594000 && mock_display_hdmi_signal(os, 2));
    CHECK(mock_peek32(os, 0x16a000) == 0x08801ef8 && (mock_peek32(os, 0x61224) & 0xffffff00u) == 0x08281200u &&
          mock_peek32(os, 0x61228) == (97u | (0x40u << 8)));
    CHECK(os->disp.sink[2].scdc_tmds_config == 0x3 && xe_display_check(&xe, 3, 50) == 0);
    /* 30 Hz (297 MHz) is HDMI 1.4's TMDS: not scrambled, a tenth, and the monitor told that too */
    req3.mode_index = k30;
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && d->head[3].mode.clock == 297000 && !d->head[3].hdmi_scrambling);
    func = mock_peek32(os, 0x61400);
    CHECK(!(func & (XD_TRANS_DDI_HDMI_SCRAMBLING | XD_TRANS_DDI_HIGH_TMDS_CHAR_RATE)) && os->disp.sink[2].scdc_tmds_config == 0);
    CHECK(mock_display_hdmi_signal(os, 2) && xe_display_check(&xe, 3, 50) == 0 && xe_display_link_check(&xe, 3) == 0);
    /* DVI mode by hand stops at 340 MHz: refused before anything is touched */
    req3.mode_index = k4;
    req3.hdmi_dvi = true;
    CHECK(xe_display_modeset(&xe, 3, &req3) == -XE_EINVAL && d->head[3].active && d->head[3].mode.clock == 297000);
    req3 = (struct xe_display_request){ .port = -1 };
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && d->head[3].mode.clock == 533250 && mock_display_hdmi_signal(os, 2));

    /* the monitor loses its power for a moment and forgets what it was told: it shows nothing, the check and the
     * look after a pulse both say so, and the mode set again tells it anew */
    os->disp.sink[2].scdc_tmds_config = 0;
    CHECK(!mock_display_hdmi_signal(os, 2) && xe_display_link_check(&xe, 3) == -XE_EIO && xe_display_check(&xe, 3, 20) == -XE_EIO);
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && os->disp.sink[2].scdc_tmds_config == 0x3 && mock_display_hdmi_signal(os, 2));
    CHECK(xe_display_link_check(&xe, 3) == 0 && xe_display_check(&xe, 3, 50) == 0);
    /* a monitor that slept wakes with the clock and has forgotten at once (seen on a card): the mode set itself
     * finds that, stops the port, tells the monitor again and starts the port; twice, if it must */
    os->disp.sink[2].scdc_forgets = 1;
    i = os->disp.sink[2].scdc_writes;
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && os->disp.sink[2].scdc_tmds_config == 0x3 && d->scdc_retold == 1);
    CHECK(mock_display_hdmi_signal(os, 2) && xe_display_check(&xe, 3, 50) == 0 && os->disp.sink[2].scdc_writes == i + 1);
    os->disp.sink[2].scdc_forgets = 2;
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && d->scdc_retold == 3 && mock_display_hdmi_signal(os, 2));
    /* ... one that never keeps it is left after a few tries, lit and showing nothing: the check says so */
    os->disp.sink[2].scdc_forgets = 100;
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && d->scdc_retold == 7 && !mock_display_hdmi_signal(os, 2));
    CHECK(xe_display_check(&xe, 3, 20) == -XE_EIO && xe_display_link_check(&xe, 3) == -XE_EIO);
    os->disp.sink[2].scdc_forgets = 0;
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && mock_display_hdmi_signal(os, 2));
    /* nothing pulses when a monitor forgets later: every other second the look reports a head that sends scrambled
     * TMDS as a short pulse does, so that the setting is looked at; also where the pin is down and the monitor is
     * known by its DDC pins */
    for (i = 0, func = 0; i < 8; i++) {
        CHECK(xe_display_hpd_look(&xe, &hpd) && (hpd.live & (1u << XE_PORT_C)));
        func |= hpd.pulse_short;
    }
    CHECK(func == (1u << XE_PORT_C) && !(hpd.ddc & (1u << XE_PORT_C)));
    os->disp.sink[2].hpd_low = true;
    for (i = 0, func = 0; i < 8; i++) {
        CHECK(xe_display_hpd_look(&xe, &hpd) && (hpd.live & (1u << XE_PORT_C)));
        func |= hpd.pulse_short;
    }
    CHECK(func == (1u << XE_PORT_C) && (hpd.ddc & (1u << XE_PORT_C)));
    os->disp.sink[2].hpd_low = false;
    for (i = 0; i < 3; i++)
        CHECK(os->disp.pipe[i].pipe_disables == dis[i]);

    /* head 3 dark alone: port C, its PLL, pipe B's power and slice 2; the other three run on */
    xe_display_head_off(&xe, 3);
    CHECK(!d->head[3].active && !mock_display_hdmi_signal(os, 2) && !(mock_peek32(os, 0x71008) >> 31));
    CHECK(!(mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(XD_PW_IDX_PW_A + 1)) && !(xe_os_read32(os, 0x44fe8) & (1u << 30)));
    CHECK((xe_os_read32(os, 0x45008) & (1u << 30)) && (xe_os_read32(os, 0x44300) & (1u << 30)));
    for (i = 0; i < 3; i++)
        CHECK(xe_display_check(&xe, i, 50) == 0 && os->disp.pipe[i].pipe_disables == dis[i]);
    /* head 0's mode changed with the others running, and head 3 back beside it */
    req.width = 1920; req.height = 1080;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && mock_peek32(os, 0x7027c) == (991u << 16));
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && mock_display_hdmi_signal(os, 2));
    for (i = 0; i < 4; i++)
        CHECK(xe_display_check(&xe, i, 50) == 0);

    xe_display_disable(&xe);
    CHECK(!d->head[0].active && !d->head[3].active && !(mock_peek32(os, 0x71008) >> 31) && !(mock_peek32(os, 0x64200) >> 31));
    disp_down(&xe, os);

    /*
     * Where four heads were not configured, head 0 has both slices, as before 0.30.0 and as Linux gives a pipe that
     * runs alone. Head 3 is then not lit beside it: pipe A's share would have to shrink under its picture. Once head
     * 3 has been lit (with head 0 dark), head 0 takes one slice from then on.
     */
    os = disp_up(&xe, vbt, true, true);
    if (!os)
        return;
    d = &xe.display;
    mock_display_plug_hdmi(os, 2, 2, 3, 7, hdmi4k_edid, sizeof(hdmi4k_edid));
    os->disp.sink[2].scdc = true;
    CHECK(xe_display_init(&xe) == 0 && !d->split_ab && xe_display_detect(&xe) == 2);
    req = (struct xe_display_request){ .port = -1 };
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].port == XE_PORT_B && d->head[0].ddb_count == 2048);
    CHECK(mock_peek32(os, 0x7027c) == (2015u << 16) && (xe_os_read32(os, 0x44fe8) & (1u << 30)));
    i = os->disp.pipe[0].pipe_disables;
    CHECK(xe_display_modeset(&xe, 3, &req3) == -XE_EBUSY && !d->head[3].active && !d->split_ab);
    CHECK(os->disp.pipe[0].pipe_disables == i && xe_display_check(&xe, 0, 50) == 0);
    xe_display_head_off(&xe, 0);
    req3.port = XE_PORT_C;                      /* (told no port it would take the DisplayPort monitor that is free now) */
    CHECK(xe_display_modeset(&xe, 3, &req3) == 0 && d->head[3].pipe == 1 && d->split_ab && mock_display_hdmi_signal(os, 2));
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].ddb_count == 1024 && mock_peek32(os, 0x7027c) == (991u << 16));
    CHECK(xe_display_check(&xe, 0, 50) == 0 && xe_display_check(&xe, 3, 50) == 0 && mock_display_hdmi_signal(os, 2));
    xe_display_disable(&xe);
    disp_down(&xe, os);
}
