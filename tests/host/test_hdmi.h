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
        x[at++] = 0x80;                         /* SCDC present */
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

    /* the limits: the PLL's settings, at least 25 MHz, at most what port, monitor and this driver allow */
    memset(&vbt, 0, sizeof(vbt));
    vbt.hdmi_level = -1;
    memset(&info, 0, sizeof(info));
    info.hdmi = true;
    CHECK(xe_hdmi_max_tmds(&vbt, &info) == XE_HDMI_MAX_TMDS);
    CHECK(xe_hdmi_clock_ok(&vbt, &info, 241500) && xe_hdmi_clock_ok(&vbt, &info, 25175) && xe_hdmi_clock_ok(&vbt, &info, 319890));
    CHECK(!xe_hdmi_clock_ok(&vbt, &info, 497750) && !xe_hdmi_clock_ok(&vbt, &info, 594000) &&
          !xe_hdmi_clock_ok(&vbt, &info, 241700));
    info.max_tmds = 300000;
    CHECK(xe_hdmi_clock_ok(&vbt, &info, 297000) && !xe_hdmi_clock_ok(&vbt, &info, 319890));
    info.max_tmds = 600000;
    CHECK(xe_hdmi_max_tmds(&vbt, &info) == XE_HDMI_MAX_TMDS);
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
    CHECK(info.hdmi && info.max_tmds == 340000 && !info.scdc && !strcmp(info.name, "HDMI TEST"));
    CHECK(info.modes[0].clock == 241500 && (info.modes[0].flags & XE_MODE_PREFERRED) && (info.modes[0].flags & XE_MODE_PHSYNC));
    for (i = 0; i < info.nmodes; i++) {
        vga |= info.modes[i].hdisplay == 640 && info.modes[i].clock == 25175;
        p1080 |= info.modes[i].hdisplay == 1920 && info.modes[i].clock == 148500;
        p75 |= info.modes[i].hdisplay == 2560 && info.modes[i].clock == 302000;
    }
    CHECK(vga && p1080 && p75);
    /* HDMI Forum's block: its limit above 340 MHz and the status registers */
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, true, 68, true, 120), &info) == 0);
    CHECK(info.hdmi && info.max_tmds == 600000 && info.scdc);
    /* ... one that gives no more than 340 MHz leaves the other's */
    CHECK(xe_edid_parse(e, hdmi_make_edid(e, true, 60, true, 60), &info) == 0 && info.max_tmds == 300000 && info.scdc);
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
        if (st.modes[i].clock == 302000)
            CHECK(!(st.modes[i].flags & ARCXE_MODE_POSSIBLE));
        if (st.modes[i].clock == 241500 || st.modes[i].clock == 148500)
            CHECK(st.modes[i].flags & ARCXE_MODE_POSSIBLE);
    }
    CHECK(possible >= 6 && not_possible == 1);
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
    /* a mode the PLL has no setting for: refused before anything is touched */
    req2 = (struct xe_display_request){ .port = -1, .width = 2560, .height = 1440, .refresh_hz = 75 };
    CHECK(xe_display_modeset(&xe, 2, &req2) == -XE_EINVAL && d->head[2].active && d->head[2].mode.clock == 148500);
    CHECK(mock_display_hdmi_signal(os, 2));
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
    /* a pin that stays down with the monitor there: not seen, as Linux does not see it */
    os->disp.sink[2].hpd_low = true;
    CHECK(xe_display_detect(&xe) == 2 && !d->ports[XE_PORT_C].connected && !(d->hpd_isr & XD_SDE_DDI_HOTPLUG(2)));
    /* ... unless its pin is taken as up by hand (Linux's connector forced on): then it is read over its pins */
    CHECK(arcxe_core_display_force_port(&xe, XE_PORT_C, 1) == (1u << XE_PORT_C));
    CHECK(xe_display_detect_port(&xe, XE_PORT_C) == 1 && d->ports[XE_PORT_C].hdmi_sink && d->ports[XE_PORT_C].connected);
    CHECK(arcxe_core_display_force_port(&xe, XE_PORT_C, 0) == 0 && xe_display_detect_port(&xe, XE_PORT_C) == 0);
    os->disp.sink[2].hpd_low = false;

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
