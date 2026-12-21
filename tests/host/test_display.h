/* SPDX-License-Identifier: MIT */
/*
 * Mode setting (kexts/ArcXe/core/xe_display*.c, xe_dp.c, xe_edid.c, xe_vbt.c) against the model's display engine
 * and its DisplayPort monitor (mock_display.c).
 *
 * The numbers a mode set is held to are not this project's own: they are the registers of this very card as the
 * Linux kernel (6.18, i915) had programmed them for this very monitor, read out of the running machine on
 * 2026-11-29 (2560 x 1440 at 60 Hz, 30 bits a pixel, four lanes of 2.7 Gbit/s on port B, lanes reversed). A mode
 * set here with the same choices must leave the same values.
 */
#ifndef TEST_DISPLAY_H
#define TEST_DISPLAY_H

/* The EDID of the monitor the card was lit on: base block, a CTA-861 extension, a DisplayID extension. */
static const u8 disp_edid[384] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x21, 0x63, 0x21, 0x25, 0x00, 0x00, 0x00, 0x00,
    0x17, 0x22, 0x01, 0x04, 0xb5, 0x36, 0x1f, 0x78, 0x3b, 0x5d, 0xc5, 0xaf, 0x4f, 0x43, 0xad, 0x27,
    0x0e, 0x50, 0x54, 0xa5, 0x4b, 0x00, 0x95, 0x00, 0xb3, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x6a, 0x5e, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20,
    0x35, 0x00, 0x1c, 0x36, 0x21, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0xfd, 0x00, 0x30, 0xfa, 0xfa,
    0xfa, 0x6e, 0x01, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x47,
    0x32, 0x35, 0x48, 0x34, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xff,
    0x00, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x31, 0x02, 0x0b,
    0x02, 0x03, 0x31, 0xf4, 0x48, 0x90, 0x04, 0x03, 0x01, 0x12, 0x3f, 0x13, 0x1f, 0x23, 0x09, 0x07,
    0x07, 0x83, 0x01, 0x00, 0x00, 0x6d, 0x1a, 0x00, 0x00, 0x02, 0x01, 0x30, 0xfa, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0xe6, 0x06, 0x07, 0x01, 0x63, 0x63, 0x00, 0xe3, 0x05, 0xe3, 0x01, 0xe2, 0x00,
    0x7f, 0xf9, 0xbd, 0x00, 0xa0, 0xa0, 0xa0, 0x32, 0x50, 0x20, 0x40, 0x35, 0x00, 0x1c, 0x36, 0x21,
    0x00, 0x00, 0x1a, 0x98, 0xe2, 0x00, 0xa0, 0xa0, 0xa0, 0x29, 0x50, 0x30, 0x20, 0x35, 0x00, 0x1c,
    0x36, 0x21, 0x00, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfb,
    0x70, 0x12, 0x79, 0x00, 0x00, 0x03, 0x01, 0x14, 0xb5, 0x3a, 0x01, 0x04, 0xff, 0x09, 0x9f, 0x00,
    0x2f, 0x80, 0x1f, 0x00, 0x9f, 0x05, 0x28, 0x00, 0x02, 0x00, 0x04, 0x00, 0x03, 0x01, 0x28, 0xf3,
    0x7b, 0x01, 0x04, 0xff, 0x09, 0x9f, 0x00, 0x2f, 0x80, 0x1f, 0x00, 0x9f, 0x05, 0x31, 0x00, 0x02,
    0x00, 0x04, 0x00, 0xfc, 0x80, 0x01, 0x04, 0xff, 0x09, 0x77, 0x00, 0x2f, 0x00, 0x1f, 0x00, 0x9f,
    0x05, 0x1e, 0x00, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1d, 0x90,
};

#define DISP_VBT_MAX 512

/*
 * A configuration table with the layout and the port entries of the card's own (BDB version 249, child devices of
 * 39 bytes): an unused entry, DisplayPort and HDMI on ports A, B and D, HDMI alone on C, every port's lanes
 * reversed or none. The card's own table is the board maker's and is not in this repository.
 */
static u32 disp_make_vbt(u8 *out, bool reversed, unsigned int bdb_version)
{
    static const struct { u16 type; u8 dvo_port, aux; } child[5] = {
        { 0, 0, 0 }, { 0x60d6, 10, 0x40 }, { 0x60d6, 7, 0x10 }, { 0x60d2, 2, 0x00 }, { 0x60d6, 9, 0x30 },
    };
    const u32 child_size = 39, defs = 5 + 5 * child_size, bdb_size = 22 + (3 + 8) + (3 + defs);
    u8 *bdb = out + 48, *blk;
    unsigned int k;

    memset(out, 0, DISP_VBT_MAX);
    memcpy(out, "$VBT TEST           ", 20);
    out[20] = 100;                              /* version */
    out[22] = 48;                               /* header_size */
    out[24] = (u8)(48 + bdb_size);              /* vbt_size */
    out[25] = (u8)((48 + bdb_size) >> 8);
    out[28] = 48;                               /* bdb_offset */
    memcpy(bdb, "BIOS_DATA_BLOCK ", 16);
    bdb[16] = (u8)bdb_version;
    bdb[17] = (u8)(bdb_version >> 8);
    bdb[18] = 22;
    bdb[20] = (u8)bdb_size;
    bdb[21] = (u8)(bdb_size >> 8);
    blk = bdb + 22;
    blk[0] = 1;                                 /* general features: skipped over */
    blk[1] = 8;
    blk += 3 + 8;
    blk[0] = 2;                                 /* general definitions */
    blk[1] = (u8)defs;
    blk[2] = (u8)(defs >> 8);
    blk[3] = 2;                                 /* crt_ddc_gmbus_pin */
    blk[3 + 4] = (u8)child_size;
    for (k = 0; k < 5; k++) {
        u8 *c = blk + 3 + 5 + k * child_size;

        c[2] = (u8)child[k].type;
        c[3] = (u8)(child[k].type >> 8);
        c[16] = child[k].dvo_port;
        c[23] = (u8)(0xc0 | (reversed ? 0x02 : 0));     /* four lanes; lane_reversal */
        c[25] = child[k].aux;
        if (child[k].dvo_port == 2) {
            c[7] = 7;                                   /* the HDMI port: transmitter row 7 (not the default 9), the
                                                         * platform's TMDS limit */
            c[19] = 3;                                  /* its DDC pins */
        }
    }
    return 48 + bdb_size;
}

static void test_edid(void)
{
    struct xe_edid_info info;
    const struct xe_mode *m;
    u8 bad[384];
    u32 i, seed = 12345;
    bool has_250 = false, has_1080p = false, has_vga = false;

    CHECK(xe_edid_block_valid(disp_edid) && xe_edid_block_valid(disp_edid + 128) && xe_edid_block_valid(disp_edid + 256));
    CHECK(xe_edid_parse(disp_edid, sizeof(disp_edid), &info) == 0);
    CHECK(!strcmp(info.name, "G25H4"));
    CHECK(info.extensions == 2 && info.bpc == 10 && info.width_cm == 54 && info.height_cm == 31);
    /* the preferred mode: what Linux printed for it ("2560x1440": 60 241700 2560 2608 2640 2720 1440 1443 1448 1481) */
    m = xe_display_pick_mode(&info, 0, 0, 0);
    CHECK(m && m == &info.modes[0] && (m->flags & XE_MODE_PREFERRED));
    CHECK(m->clock == 241700 && m->hdisplay == 2560 && m->hsync_start == 2608 && m->hsync_end == 2640 && m->htotal == 2720);
    CHECK(m->vdisplay == 1440 && m->vsync_start == 1443 && m->vsync_end == 1448 && m->vtotal == 1481);
    CHECK((m->flags & XE_MODE_PHSYNC) && !(m->flags & XE_MODE_PVSYNC));
    CHECK(xe_mode_refresh_mhz(m) > 59900 && xe_mode_refresh_mhz(m) < 60100);
    for (i = 0; i < info.nmodes; i++) {
        const struct xe_mode *o = &info.modes[i];

        CHECK(o->clock && o->hdisplay <= o->hsync_start && o->hsync_end <= o->htotal && o->vsync_end <= o->vtotal);
        if (o->hdisplay == 2560 && o->clock == 985570 && o->htotal == 2680 && o->vtotal == 1471)
            has_250 = true;                     /* from the DisplayID block */
        if (o->hdisplay == 1920 && o->vdisplay == 1080 && o->clock == 148500 && o->htotal == 2200)
            has_1080p = true;                   /* from the CTA block's code 16 */
        if (o->hdisplay == 640 && o->vdisplay == 480)
            has_vga = true;                     /* an established timing */
    }
    CHECK(has_250 && has_1080p && has_vga);
    CHECK(info.nmodes >= 10 && info.nmodes <= XE_MAX_MODES);
    /* by size: the 60 Hz one of 2560x1440 without a rate, the named rate with one, nothing for a size it lacks */
    m = xe_display_pick_mode(&info, 2560, 1440, 0);
    CHECK(m && m->clock == 241700);
    m = xe_display_pick_mode(&info, 2560, 1440, 144);
    CHECK(m && m->clock == 580080);
    m = xe_display_pick_mode(&info, 1920, 1080, 0);
    CHECK(m && m->clock == 148500 && m->htotal == 2200);
    CHECK(!xe_display_pick_mode(&info, 3840, 2160, 0) && !xe_display_pick_mode(&info, 2560, 1440, 75));

    /* only the base block: its modes alone; a base block with a bad sum or header: nothing */
    CHECK(xe_edid_parse(disp_edid, 128, &info) == 0 && info.nmodes >= 1 && info.nmodes < 6);
    memcpy(bad, disp_edid, sizeof(bad));
    bad[40] ^= 1;
    CHECK(xe_edid_parse(bad, sizeof(bad), &info) != 0 && info.nmodes == 0);
    memcpy(bad, disp_edid, sizeof(bad));
    bad[0] = 1;
    CHECK(xe_edid_parse(bad, sizeof(bad), &info) != 0);
    CHECK(xe_edid_parse(disp_edid, 100, &info) != 0);
    /* an extension with a bad sum is left out and the rest stands */
    memcpy(bad, disp_edid, sizeof(bad));
    bad[128 + 20] ^= 1;
    CHECK(xe_edid_parse(bad, sizeof(bad), &info) == 0 && info.nmodes >= 4);
    /* anything at all in the extensions, with their sums made right: no crash, sane modes or none */
    for (i = 0; i < 4000; i++) {
        unsigned int k, b;
        u8 sum;

        memcpy(bad, disp_edid, sizeof(bad));
        for (b = 1; b < 3; b++) {
            for (k = (i & 1) ? 1 : 2; k < 127; k++) {
                seed = seed * 1664525u + 1013904223u;
                if ((seed >> 24) < 96)
                    bad[b * 128 + k] = (u8)(seed >> 16);
            }
            for (sum = 0, k = 0; k < 127; k++)
                sum = (u8)(sum + bad[b * 128 + k]);
            bad[b * 128 + 127] = (u8)(0u - sum);
        }
        if (xe_edid_parse(bad, sizeof(bad), &info) == 0) {
            for (k = 0; k < info.nmodes; k++)
                if (!info.modes[k].clock || info.modes[k].hdisplay > info.modes[k].htotal ||
                    info.modes[k].vdisplay > info.modes[k].vtotal) {
                    CHECK(!"a parsed mode is not sane");
                    return;
                }
        }
    }
}

static void test_vbt(void)
{
    struct xe_vbt_port ports[XE_PORT_COUNT];
    u8 vbt[DISP_VBT_MAX], copy[DISP_VBT_MAX];
    char why[80];
    u32 len = disp_make_vbt(vbt, true, 249), i, seed = 99;
    FILE *f;

    CHECK(xe_vbt_parse(vbt, len, ports, why, sizeof(why)) == 0);
    CHECK(ports[XE_PORT_A].present && ports[XE_PORT_A].dp && ports[XE_PORT_A].hdmi && ports[XE_PORT_A].aux_ch == 0);
    CHECK(ports[XE_PORT_B].present && ports[XE_PORT_B].dp && ports[XE_PORT_B].aux_ch == 1 && ports[XE_PORT_B].lane_reversal);
    CHECK(ports[XE_PORT_C].present && !ports[XE_PORT_C].dp && ports[XE_PORT_C].hdmi);
    CHECK(ports[XE_PORT_D].present && ports[XE_PORT_D].dp && ports[XE_PORT_D].aux_ch == 7 && ports[XE_PORT_D].lane_reversal);
    CHECK(!ports[XE_PORT_TC1].present);
    CHECK(ports[XE_PORT_B].max_lanes == 4 && ports[XE_PORT_B].max_rate == 0);
    len = disp_make_vbt(vbt, false, 249);
    CHECK(xe_vbt_parse(vbt, len, ports, why, sizeof(why)) == 0 && !ports[XE_PORT_B].lane_reversal);
    /* an older table has no lane count field in those bits */
    len = disp_make_vbt(vbt, true, 230);
    CHECK(xe_vbt_parse(vbt, len, ports, why, sizeof(why)) == 0 && ports[XE_PORT_B].max_lanes == 0);

    /* not a table, a table cut short, a table whose sizes lie */
    len = disp_make_vbt(vbt, true, 249);
    memcpy(copy, vbt, sizeof(copy));
    copy[1] = 'X';
    CHECK(xe_vbt_parse(copy, len, ports, why, sizeof(why)) != 0 && !ports[XE_PORT_B].present && why[0]);
    CHECK(xe_vbt_parse(vbt, 40, ports, why, sizeof(why)) != 0);
    CHECK(xe_vbt_parse(vbt, len - 30, ports, why, sizeof(why)) != 0);
    memcpy(copy, vbt, sizeof(copy));
    copy[48 + 20] = 0xff;
    copy[48 + 21] = 0xff;
    CHECK(xe_vbt_parse(copy, len, ports, why, sizeof(why)) != 0);
    memcpy(copy, vbt, sizeof(copy));
    copy[48 + 22 + 11 + 3 + 4] = 8;             /* child devices of 8 bytes */
    CHECK(xe_vbt_parse(copy, len, ports, why, sizeof(why)) != 0);
    /* anything at all after the signatures: no read outside the table (the sanitizers watch), no crash */
    for (i = 0; i < 20000; i++) {
        unsigned int k;

        memcpy(copy, vbt, sizeof(copy));
        for (k = 20; k < len; k++) {
            seed = seed * 1664525u + 1013904223u;
            if ((seed >> 24) < 12 && (k < 48 || k >= 64))
                copy[k] = (u8)(seed >> 16);
        }
        (void)xe_vbt_parse(copy, len, ports, why, sizeof(why));
    }

    /* the card's own table, when a reading of it lies beside the checkout (it is not in the repository) */
    f = fopen("out/readings/modeset-2026-11-29/a750-vbt.bin", "rb");
    if (f) {
        static u8 real[65536];
        const size_t n = fread(real, 1, sizeof(real), f);

        fclose(f);
        CHECK(xe_vbt_parse(real, n, ports, why, sizeof(why)) == 0);
        CHECK(ports[XE_PORT_A].dp && ports[XE_PORT_B].dp && !ports[XE_PORT_C].dp && ports[XE_PORT_D].dp);
        CHECK(ports[XE_PORT_A].lane_reversal && ports[XE_PORT_B].lane_reversal && ports[XE_PORT_D].lane_reversal);
        CHECK(ports[XE_PORT_A].aux_ch == 0 && ports[XE_PORT_B].aux_ch == 1 && ports[XE_PORT_D].aux_ch == 7);
        if (g_verbose)
            printf("    (the card's own table: %zu bytes, parsed)\n", n);
    }
}

static void test_display_math(void)
{
    struct xe_edid_info info;
    struct xe_display_wm wm;
    const struct xe_mode *m;
    u32 dm, dn, lm, ln;
    u16 waveform = 0;

    CHECK(xe_edid_parse(disp_edid, sizeof(disp_edid), &info) == 0);
    m = xe_display_pick_mode(&info, 0, 0, 0);
    /* the ratios Linux programmed on the card for this mode at 30 bits on 4 x 270000 */
    xe_display_compute_m_n(30, 4, 241700, 270000, &dm, &dn, &lm, &ln);
    CHECK(dm == 7040022 && dn == 8388608 && lm == 469334 && ln == 524288);
    xe_display_compute_m_n(24, 4, 241700, 270000, &dm, &dn, &lm, &ln);
    CHECK(dm == 5632018 && dn == 8388608 && lm == 469334);
    /* a ratio of one or more never reaches a register: the mode would not have fitted the link */
    xe_display_compute_m_n(24, 1, 148500, 162000, &dm, &dn, &lm, &ln);
    CHECK(dm > dn && !xe_display_mode_fits(148500, 24, 162000, 1));
    /* what fits: Linux's "link rate required 906375 available 1080000" */
    CHECK(xe_display_mode_fits(241700, 30, 270000, 4) && !xe_display_mode_fits(241700, 30, 162000, 4));
    CHECK(xe_display_mode_fits(241700, 24, 270000, 4) && !xe_display_mode_fits(241700, 24, 162000, 4));
    CHECK(xe_display_mode_fits(148500, 24, 270000, 2) && !xe_display_mode_fits(148500, 24, 270000, 1));
    CHECK(xe_display_mode_fits(985570, 24, 810000, 4) && !xe_display_mode_fits(985570, 30, 810000, 4));
    /* the watermark Linux printed: level 0 of plane 1A, 21 blocks, 1 line, at least 25 blocks of buffer */
    CHECK(xe_display_compute_wm(m, 2560, 2016, &wm) == 0);
    CHECK(wm.blocks == 21 && wm.lines == 1 && wm.min_ddb == 25);
    CHECK(xe_display_compute_wm(m, 2560, 20, &wm) != 0);
    /* the core clock Linux chose for it, and the ends of the table */
    CHECK(xe_display_cdclk_for(241700, &waveform) == 204000 && waveform == 0x9248);
    CHECK(xe_display_cdclk_for(25175, &waveform) == 204000);
    CHECK(xe_display_cdclk_for(594000, &waveform) == 326400 && waveform == 0xaaaa);
    CHECK(xe_display_cdclk_for(1305600, &waveform) == 652800 && waveform == 0xffff);
    CHECK(xe_display_cdclk_for(1305602, &waveform) == 0);
}

/* A card as the virtual machine has it: no firmware lit anything, a monitor on port B, the table in the flash. */
static struct xe_os *disp_up(struct xe_device *xe, u8 *vbt, bool vbt_reversed, bool board_reversed)
{
    struct xe_os *os = up_to_stage(xe, XE_STAGE_MEM_REBIND, NULL);

    if (!os)
        return NULL;
    mock_poke32(os, 0x70008, 0);
    mock_poke32(os, 0x70180, 0);
    if (vbt)
        mock_display_set_vbt(os, vbt, disp_make_vbt(vbt, vbt_reversed, 249));
    os->disp.board_lanes_reversed = board_reversed;
    os->disp.sink[0].need_vswing = 1;                   /* what this monitor asked the card for under Linux */
    mock_display_plug(os, 1, 1, disp_edid, sizeof(disp_edid));
    return os;
}

static void disp_down(struct xe_device *xe, struct xe_os *os)
{
    if (os->disp.violations)
        printf("    the model's display engine was misused %u times; first: %s\n", os->disp.violations,
               os->disp.first_violation);
    CHECK(os->disp.violations == 0);
    xe_display_fini(xe);
    xe_device_remove(xe);
    mock_destroy(os);
}

static bool disp_all_dark(struct xe_os *os)
{
    return !(mock_peek32(os, 0x70008) & (1u << 31)) && !(mock_peek32(os, 0x70180) & (1u << 31)) &&
           !(mock_peek32(os, 0x60400) & (1u << 31)) && !(mock_peek32(os, 0x64100) & (1u << 31)) &&
           !(mock_peek32(os, 0x60540) & (1u << 31)) && !(mock_peek32(os, 0x46014) & (1u << 31)) &&
           !(mock_peek32(os, 0x169004) & (1u << 31)) && mock_peek32(os, 0x46140) == 0 &&
           !(mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(XD_PW_IDX_PW_A)) && mock_peek32(os, 0x45454) == 0 &&
           mock_peek32(os, 0x45444) == 0 && !os->disp.pipe[0].plane_on;
}

/* The whole way, held to what Linux left in this card's registers for this monitor. */
static void test_display_modeset(void)
{
    static const struct { u32 reg, mask, want; const char *name; } linux_regs[] = {
        { 0x60000, ~0u, 0x0a9f09ff, "TRANS_HTOTAL" },       { 0x60004, ~0u, 0x0a9f09ff, "TRANS_HBLANK" },
        { 0x60008, ~0u, 0x0a4f0a2f, "TRANS_HSYNC" },        { 0x6000c, ~0u, 0x05c8059f, "TRANS_VTOTAL" },
        { 0x60010, ~0u, 0x05c80000, "TRANS_VBLANK" },       { 0x60014, ~0u, 0x05a705a2, "TRANS_VSYNC" },
        { 0x6001c, ~0u, 0x09ff059f, "PIPESRC" },            { 0x60030, ~0u, 0x7e6b6c16, "PIPE_DATA_M1" },
        { 0x60034, ~0u, 0x00800000, "PIPE_DATA_N1" },       { 0x60040, ~0u, 0x00072956, "PIPE_LINK_M1" },
        { 0x60044, ~0u, 0x00080000, "PIPE_LINK_N1" },       { 0x60400, ~0u, 0x92110006, "TRANS_DDI_FUNC_CTL" },
        { 0x60410, ~0u, 0x00000041, "TRANS_MSA_MISC" },     { 0x60540, ~0u, 0x80040300, "DP_TP_CTL" },
        { 0x64100, ~0x80u, 0x80010006, "DDI_BUF_CTL B" },   { 0x46140, ~0u, 0x20000000, "TRANS_CLK_SEL" },
        { 0x46000, ~0u, 0x00380196, "CDCLK_CTL" },          { 0x46008, ~0u, 0x8f009248, "CDCLK_SQUASH_CTL" },
        { 0x46070, ~0u, 0xc0000022, "BXT_DE_PLL_ENABLE" },  { 0x45404, ~0u, 0x00000c0f, "PWR_WELL_CTL2" },
        { 0x45444, ~0u, 0x0000000c, "PWR_WELL_CTL_AUX2" },  { 0x45454, ~0u, 0x0000000c, "PWR_WELL_CTL_DDI2" },
        { 0x169000, ~0u, 0x088228fe, "MPLLB_CP" },          { 0x169004, ~0u, 0xab000020, "MPLLB_DIV" },
        { 0x169008, ~0u, 0x40000001, "MPLLB_FRACN1" },      { 0x16901c, ~0u, 0x000020b8, "MPLLB_DIV2" },
        { 0x46014, ~0u, 0xc0000000, "DG2_PLL_ENABLE B" },   { 0x169300, ~0u, 0x008c0000, "TX_EQ lane 0" },
        { 0x169330, ~0u, 0x008c0000, "TX_EQ lane 3" },      { 0x70008, ~0u, 0xc0000000, "TRANSCONF" },
        { 0x70030, 0x1e0, 0x00000120, "PIPE_MISC" },        { 0x70038, ~0u, 0x00009080, "PIPE_CHICKEN" },
        { 0x70028, 0x2000, 0x00002000, "PIPE_ARB_CTL" },    { 0x7003c, 0x01ffcf0f, 0x01038c02, "PIPE_MBUS_DBOX_CTL" },
        { 0x45270, ~0u, 0x0000005b, "WM_LINETIME" },        { 0x70180, ~0u, 0x94000000, "PLANE_CTL" },
        { 0x70188, ~0u, 0x000000a0, "PLANE_STRIDE" },       { 0x70190, ~0u, 0x059f09ff, "PLANE_SIZE" },
        { 0x701a0, ~0u, 0xff000000, "PLANE_KEYMAX" },       { 0x701cc, ~0u, 0x00002000, "PLANE_COLOR_CTL" },
        { 0x70240, ~0u, 0x80004015, "PLANE_WM level 0" },   { 0x45008, 0xc0f80000, 0xc0400000, "DBUF_CTL_S1" },
        { 0x44fe8, 0xc0f80000, 0xc0400000, "DBUF_CTL_S2" }, { 0x4421c, ~0u, 0xffffffff, "DISPLAY_ERR_FATAL_MASK" },
        { 0x46434, 0x0f000000, 0x0f000000, "CHICKEN_DCPR_2" }, { 0x46408, 0x10, 0x10, "NDE_RSTWRN_OPT" },
        { 0xc4030, ~0u, 0x00008888, "SHOTPLUG_CTL_DDI" },   { 0xc4038, ~0u, 0x000000f8, "SHPD_FILTER_CNT" },
        { 0x45038, 0x003f1f1f, 0x00111010, "MBUS_ABOX_CTL 0" }, { 0x45048, 0x003f1f1f, 0x00111010, "MBUS_ABOX_CTL 1" },
    };
    struct xe_display_request req = { .port = -1, .bpc = 10 };
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    u32 live0, f0, f1, i, pages;

    if (!os)
        return;
    live0 = xe.vram_mgr.live;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ENODEV);         /* nothing is up yet */
    CHECK(xe_display_init(&xe) == 0);
    CHECK(d->hw_ready && d->vbt_valid && d->cdclk == 163200 && !d->phy_failed);
    CHECK(d->ports[XE_PORT_B].vbt.lane_reversal && d->ports[XE_PORT_D].vbt.aux_ch == 7);
    CHECK(xe_display_init(&xe) == 0);                           /* a second time: nothing more to do */
    CHECK(xe_display_detect(&xe) == 1);
    CHECK(!d->ports[XE_PORT_A].connected && d->ports[XE_PORT_B].connected && d->ports[XE_PORT_B].dp_sink);
    CHECK(d->ports[XE_PORT_B].sink.max_rate == 810000 && d->ports[XE_PORT_B].sink.max_lanes == 4);
    CHECK(d->ports[XE_PORT_B].sink.tps4 && d->ports[XE_PORT_B].sink.enhanced_framing);
    CHECK(d->ports[XE_PORT_B].edid_len == 384 && !memcmp(d->ports[XE_PORT_B].edid, disp_edid, 384));
    CHECK(!strcmp(d->ports[XE_PORT_B].info.name, "G25H4"));
    CHECK(mock_peek32(os, 0x45444) == 0);                       /* the AUX channel's power is not left on */

    CHECK(xe_display_modeset(&xe, 0, &req) == 0);
    CHECK(d->head[0].active && d->head[0].port == XE_PORT_B && d->head[0].bpc == 10 && d->head[0].mode.clock == 241700);
    CHECK(d->head[0].link.rate == 270000 && d->head[0].link.lanes == 4 && d->head[0].link.trained && d->head[0].link.pattern == 4);
    CHECK(d->head[0].link.vswing[0] == 1 && d->head[0].link.preemph[0] == 0 && d->head[0].link.cr_tries == 2 && d->head[0].link.eq_tries == 1);
    CHECK(d->cdclk == 204000 && !d->head[0].scaled);
    for (i = 0; i < sizeof(linux_regs) / sizeof(linux_regs[0]); i++) {
        const u32 v = xe_os_read32(os, linux_regs[i].reg);

        if ((v & linux_regs[i].mask) != (linux_regs[i].want & linux_regs[i].mask))
            printf("    %s (%#x) is %#010x; Linux left %#010x on the card\n", linux_regs[i].name, linux_regs[i].reg,
                   v, linux_regs[i].want);
        CHECK((v & linux_regs[i].mask) == (linux_regs[i].want & linux_regs[i].mask));
    }
    /* the framebuffer: video memory the CPU reaches, behind the plane's GTT address, every page of it */
    CHECK(d->head[0].fb.width == 2560 && d->head[0].fb.height == 1440 && d->head[0].fb.stride == 10240 && d->head[0].fb.bytes >= 10240ull * 1440);
    CHECK(d->head[0].fb.vram_offset + d->head[0].fb.bytes <= xe.vram.cpu_visible && xe.vram_mgr.live == live0 + 1);
    CHECK(mock_peek32(os, 0x7019c) == d->head[0].fb.ggtt && os->disp.pipe[0].plane_on && os->disp.pipe[0].scan_vram == d->head[0].fb.vram_offset);
    pages = (u32)(d->head[0].fb.bytes >> 12);
    CHECK((mock_peek_pte(os, d->head[0].fb.ggtt + ((u64)(pages - 1) << 12)) & ~0xfffull) == d->head[0].fb.vram_offset + ((u64)(pages - 1) << 12));
    CHECK(mock_peek32(os, 0x7027c) == ((2015u << 16) | 0) && mock_peek32(os, 0x7017c) == ((2047u << 16) | 2016));
    /* it runs: sixty frames a second, no underrun, and the monitor says it has the stream */
    f0 = xe_os_read32(os, 0x70040);
    xe_os_usleep(1000000);
    f1 = xe_os_read32(os, 0x70040);
    CHECK(f1 - f0 >= 59 && f1 - f0 <= 61);
    CHECK(xe_display_check(&xe, 0, 100) == 0);
    CHECK(os->disp.pipe[0].pipe_enables == 1 && os->disp.pipe[0].plane_arms == 1 && os->disp.aux_timeouts == 0);
    CHECK(d->modesets == 1 && d->modeset_failures == 0 && d->train_failures == 0);

    /* the same again at 8 bits a colour: a full mode set, the old framebuffer given back */
    req.bpc = 0;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0);
    CHECK(d->head[0].bpc == 8 && xe.vram_mgr.live == live0 + 1 && os->disp.pipe[0].pipe_enables == 2 && os->disp.pipe[0].pipe_disables == 1);
    CHECK(xe_os_read32(os, 0x60400) == 0x92010006 && xe_os_read32(os, 0x60410) == 0x21);
    CHECK(xe_os_read32(os, 0x60030) == (0x7e000000u | 5632018) && (xe_os_read32(os, 0x70030) & 0x1e0) == 0x100);
    CHECK(xe_display_check(&xe, 0, 100) == 0);

    /* off: every enable gone in the registers, the memory and the addresses given back */
    xe_display_disable(&xe);
    CHECK(!d->head[0].active && disp_all_dark(os) && xe.vram_mgr.live == live0 && d->head[0].fb.bytes == 0);
    CHECK(mock_peek_pte(os, d->head[0].ggtt_base) == 0 && d->head[0].ggtt_bytes == (64u << 20));
    CHECK(xe_display_check(&xe, 0, 10) == -XE_ENODEV);
    CHECK((xe_os_read32(os, 0x45008) & (1u << 30)) && !(xe_os_read32(os, 0x44fe8) & (1u << 30)));
    disp_down(&xe, os);
}

/* Other modes of the same monitor, a scaled framebuffer, and the links they need. */
static void test_display_modes(void)
{
    struct xe_display_request req = { .port = XE_PORT_B };
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    u32 f0, f1;

    if (!os)
        return;
    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 1);
    /* 144 Hz: 580.08 MHz x 24 bits needs four lanes of 5.4 Gbit/s and a faster core clock */
    req.width = 2560; req.height = 1440; req.refresh_hz = 144;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0);
    CHECK(d->head[0].mode.clock == 580080 && d->head[0].link.rate == 540000 && d->head[0].link.lanes == 4 && d->cdclk == 326400);
    CHECK(mock_peek32(os, 0x169004) == 0xab000000 && mock_peek32(os, 0x46008) == 0x8f00aaaa);
    f0 = xe_os_read32(os, 0x70040);
    xe_os_usleep(1000000);
    f1 = xe_os_read32(os, 0x70040);
    CHECK(f1 - f0 >= 143 && f1 - f0 <= 145 && xe_display_check(&xe, 0, 50) == 0);
    /* 250 Hz: only HBR3 carries it */
    req.refresh_hz = 250;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0);
    CHECK(d->head[0].mode.clock == 985570 && d->head[0].link.rate == 810000 && d->head[0].link.lanes == 4 && d->cdclk == 530400);
    CHECK(mock_peek32(os, 0x169000) == 0x088226fe && mock_peek32(os, 0x16901c) == 0x2124);
    CHECK(xe_display_check(&xe, 0, 50) == 0);
    /* ... and at 30 bits not even that: refused before anything is touched, the picture stays */
    req.bpc = 10;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_EINVAL && d->head[0].active && d->head[0].mode.clock == 985570);
    req.bpc = 0;
    /* 1080p on two lanes when the request allows no more: 148.5 MHz x 24 on 2 x 270000 */
    req.width = 1920; req.height = 1080; req.refresh_hz = 60; req.max_lanes = 2;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0);
    CHECK(d->head[0].link.rate == 270000 && d->head[0].link.lanes == 2 && mock_peek32(os, 0x64100) == 0x80010002);
    CHECK((mock_peek32(os, 0x60400) & 0xe) == 0x2 && xe_display_check(&xe, 0, 50) == 0);
    req.max_lanes = 0;
    /* a mode it does not list, a port with nothing on it */
    req.width = 3840; req.height = 2160; req.refresh_hz = 0;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_EINVAL && d->head[0].active && d->head[0].mode.hdisplay == 1920);
    req.port = XE_PORT_A; req.width = req.height = 0;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ENODEV && d->head[0].active);
    req.port = -1;

    /* a framebuffer of another size (the virtual machine's desktop is 2560 x 1600): the pipe's scaler fits it */
    req.fb_width = 2560; req.fb_height = 1600;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0);
    CHECK(d->head[0].scaled && d->head[0].mode.vdisplay == 1440 && d->head[0].fb.height == 1600 && d->head[0].fb.stride == 10240);
    CHECK(mock_peek32(os, 0x6001c) == ((2559u << 16) | 1599) && mock_peek32(os, 0x70190) == ((1599u << 16) | 2559));
    /* its shape kept: 2304 x 1440 in the middle of 2560 x 1440 */
    CHECK(mock_peek32(os, 0x68180) == 0x80000000 && mock_peek32(os, 0x68174) == ((2304u << 16) | 1440));
    CHECK(mock_peek32(os, 0x68170) == (128u << 16) && (mock_peek32(os, 0x68188) & 1) == 1);
    CHECK(mock_peek32(os, 0x6000c) == 0x05c8059f && xe_display_check(&xe, 0, 50) == 0);
    /* a smaller one is enlarged the same way: 1280 x 1024 becomes 1800 x 1440 */
    req.fb_width = 1280; req.fb_height = 1024;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].scaled && mock_peek32(os, 0x68174) == ((1800u << 16) | 1440));
    CHECK(mock_peek32(os, 0x68170) == (380u << 16) && (mock_peek32(os, 0x68188) & 1) == 0);
    CHECK(d->cdclk == 204000 && xe_display_check(&xe, 0, 50) == 0);
    /* back to its own size: the scaler is off again */
    req.fb_width = req.fb_height = 0;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && !d->head[0].scaled && mock_peek32(os, 0x68180) == 0);
    /* a framebuffer the scaler cannot shrink that far */
    req.fb_width = 5120; req.fb_height = 4320;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_EINVAL && d->head[0].active);
    req.fb_width = req.fb_height = 0;

    /* painted before it is shown: the plane stays off until asked for */
    req.plane_off = true;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && !os->disp.pipe[0].plane_on && !(mock_peek32(os, 0x70180) >> 31));
    CHECK(xe_display_plane_on(&xe, 0) == 0 && os->disp.pipe[0].plane_on && os->disp.pipe[0].scan_vram == d->head[0].fb.vram_offset);
    disp_down(&xe, os);
}

/* What can go wrong on the way, and that the card is left dark and whole each time. */
static void test_display_failures(void)
{
    struct xe_display_request req = { .port = -1 };
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    u32 live0;

    if (!os)
        return;
    live0 = xe.vram_mgr.live;
    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 1);

    /* a receiver that wants more swing and pre-emphasis than the first try: the training follows it */
    os->disp.sink[0].need_vswing = 2; os->disp.sink[0].need_preemph = 1;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0);
    CHECK(d->head[0].link.vswing[0] == 2 && d->head[0].link.preemph[0] == 1 && d->head[0].link.trained);
    CHECK(mock_peek32(os, 0x169300) == ((55u << 18) | (7u << 10)) && xe_display_check(&xe, 0, 50) == 0);
    /* one that wants what the PHY does not have together (swing 3 with pre-emphasis 1): it ends, dark */
    os->disp.sink[0].need_vswing = 3; os->disp.sink[0].need_preemph = 1;
    CHECK(xe_display_modeset(&xe, 0, &req) != 0);
    CHECK(!d->head[0].active && disp_all_dark(os) && xe.vram_mgr.live == live0 && d->train_failures > 0);
    os->disp.sink[0].need_vswing = 1; os->disp.sink[0].need_preemph = 0;

    /* a rate at which this cable locks nothing: the next link that carries the mode is taken */
    os->disp.sink[0].fail_rate = 270000;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0);
    CHECK(d->head[0].link.rate == 540000 && d->head[0].link.lanes == 2 && xe_display_check(&xe, 0, 50) == 0);
    os->disp.sink[0].fail_rate = 0;

    /* replies that come late or garbled, and an EDID given four bytes at a time with a bad first read */
    os->disp.aux_defer_every = 3; os->disp.aux_garble = 2; os->disp.sink[0].edid_chunk = 4; os->disp.sink[0].edid_corrupt_once = true;
    CHECK(xe_display_detect(&xe) == 1 && d->ports[XE_PORT_B].edid_len == 384);
    CHECK(!memcmp(d->ports[XE_PORT_B].edid, disp_edid, 384) && os->disp.aux_defers > 20 && d->aux_retries > 20);
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && xe_display_check(&xe, 0, 50) == 0);
    os->disp.aux_defer_every = 0; os->disp.sink[0].edid_chunk = 0;

    /* the link dies under a running picture (the cable): the check says so */
    os->disp.sink[0].fail_rate = d->head[0].link.rate;
    CHECK(xe_display_check(&xe, 0, 50) != 0);
    os->disp.sink[0].fail_rate = 0;
    /* a pipe that stops counting frames; one that reports an underrun */
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && xe_display_check(&xe, 0, 50) == 0);
    os->disp.pipe[0].pipe_frozen = true;
    CHECK(xe_display_check(&xe, 0, 50) != 0);
    os->disp.pipe[0].pipe_frozen = false;
    os->disp.pipe[0].pipe_status = XD_PIPE_STATUS_UNDERRUN;
    CHECK(xe_display_check(&xe, 0, 50) != 0 && os->disp.pipe[0].pipe_status == 0 && xe_display_check(&xe, 0, 50) == 0);

    /* the port's PLL does not lock; pipe A's power well does not come up; the pipe does not start */
    os->disp.pll_never_locks = true;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ETIMEDOUT && !d->head[0].active && disp_all_dark(os));
    os->disp.pll_never_locks = false;
    os->disp.stuck_well = XD_PW_IDX_PW_A + 1;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ETIMEDOUT && !d->head[0].active && xe.vram_mgr.live == live0);
    os->disp.stuck_well = 0;
    os->disp.pipe[0].pipe_never_starts = true;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ETIMEDOUT && !d->head[0].active && disp_all_dark(os));
    os->disp.pipe[0].pipe_never_starts = false;
    /* no video memory for the framebuffer */
    {
        const u64 keep = xe.vram_mgr.visible_size;

        xe.vram_mgr.visible_size = 0;
        CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ENOSPC && !d->head[0].active && disp_all_dark(os));
        xe.vram_mgr.visible_size = keep;
    }
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && xe_display_check(&xe, 0, 50) == 0);

    /* the monitor is unplugged: detection finds nothing, a mode set has nothing to light and says so */
    os->disp.sink[0].sink_ddi = -1;
    CHECK(xe_display_detect(&xe) == 0 && !d->ports[XE_PORT_B].connected);
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ENODEV);
    xe_display_disable(&xe);
    CHECK(disp_all_dark(os) && xe.vram_mgr.live == live0);
    /* plugged into port D instead (the display engine's eighth port, the fourth PHY, AUX channel 7) */
    mock_display_plug(os, 7, 7, disp_edid, sizeof(disp_edid));
    CHECK(xe_display_detect(&xe) == 1 && d->ports[XE_PORT_D].dp_sink);
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].port == XE_PORT_D);
    CHECK((mock_peek32(os, 0x60400) >> 27) == (0x10 | 8) && mock_peek32(os, 0x46140) == 0x40000000);
    CHECK((mock_peek32(os, 0x64700) >> 31) && (xe_os_read32(os, 0x4601c) >> 30) == 3 && mock_peek32(os, 0x16b004) >> 31);
    CHECK(mock_peek32(os, 0x45454) == (3u << 14) && mock_peek32(os, 0x45444) == (3u << 14));
    CHECK(xe_display_check(&xe, 0, 50) == 0);
    /* an HDMI monitor on the HDMI-only port C: seen, said, not lit */
    xe_display_disable(&xe);
    mock_display_plug(os, 2, 2, disp_edid, sizeof(disp_edid));
    CHECK(xe_display_detect(&xe) == 0 && d->ports[XE_PORT_C].connected && !d->ports[XE_PORT_C].dp_sink);
    disp_down(&xe, os);
}

/* Without the table, on a board with crossed lanes: nothing trains, and the card is left dark. With it: lit. */
static void test_display_lane_reversal(void)
{
    struct xe_display_request req = { .port = -1 };
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, NULL, false, true);
    struct xe_display *d = &xe.display;

    if (!os)
        return;
    CHECK(xe_display_init(&xe) == 0 && !d->vbt_valid && os->disp.spi_reads > 100000);
    CHECK(d->ports[XE_PORT_B].vbt.present && d->ports[XE_PORT_B].vbt.dp && !d->ports[XE_PORT_B].vbt.lane_reversal);
    CHECK(xe_display_detect(&xe) == 1);                         /* the AUX channel has no lanes to cross */
    CHECK(xe_display_modeset(&xe, 0, &req) != 0 && !d->head[0].active && disp_all_dark(os));
    CHECK(d->train_failures >= 3 && os->disp.sink[0].cr_reached == 0);  /* every link that carries the mode was tried */
    disp_down(&xe, os);

    /* a table that says straight on a board that is straight; one that says reversed on a board that is */
    os = disp_up(&xe, vbt, false, false);
    if (!os)
        return;
    CHECK(xe_display_init(&xe) == 0 && d->vbt_valid && xe_display_detect(&xe) == 1);
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && mock_peek32(os, 0x64100) == 0x80000006);
    disp_down(&xe, os);
}

/* A picture a firmware lit is switched off in order before this driver's own is lit (and its memory left alone). */
static void test_display_takeover(void)
{
    struct xe_display_request req = { .port = -1 };
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = up_to_stage(&xe, XE_STAGE_MEM_REBIND, NULL);
    struct xe_display *d = &xe.display;
    const struct xe_pipe_state *boot;

    if (!os)
        return;
    /* as a firmware leaves port A: wells, clock, PLL, buffer, transcoder clock and function, HDMI */
    mock_display_set_vbt(os, vbt, disp_make_vbt(vbt, true, 249));
    os->disp.board_lanes_reversed = true;
    os->disp.sink[0].need_vswing = 1;
    mock_display_plug(os, 1, 1, disp_edid, sizeof(disp_edid));
    xe_os_write32(os, 0x45404, 0x80a);
    xe_os_write32(os, 0x45454, 0x2);
    mock_poke32(os, 0x46070, 0xc0000022);
    mock_poke32(os, 0x46008, 0x8f008888);
    xe_os_write32(os, 0x168004, 0x80000000);
    xe_os_write32(os, 0x46010, 0x80000000);
    mock_poke32(os, 0x64000, 0x80010006);
    mock_poke32(os, 0x46140, 0x10000000);
    mock_poke32(os, 0x60400, 0x88000000 | (1u << 24));
    mock_poke32(os, 0x60044, 0x80000);
    mock_poke32(os, 0x60034, 0x800000);
    os->disp.pipe[0].plane_on = true;
    boot = xe_display_boot_pipe(&xe, NULL);
    CHECK(boot && (mock_peek32(os, 0x70008) >> 31) && (mock_peek32(os, 0x70180) >> 31));

    CHECK(xe_display_init(&xe) == 0);
    /* bringing the engine up does not disturb the picture: the clock it runs on is kept */
    CHECK(d->cdclk == 163200 && (mock_peek32(os, 0x70008) >> 31) && (mock_peek32(os, 0x64000) >> 31));
    CHECK(xe_display_detect(&xe) == 1);
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->took_over && d->head[0].port == XE_PORT_B);
    /* port A is off, in every part; port B is lit; the framebuffer is not where the firmware's was */
    CHECK(!(mock_peek32(os, 0x64000) >> 31) && !(mock_peek32(os, 0x46010) >> 31) && !(mock_peek32(os, 0x168004) >> 31));
    CHECK(!(mock_peek32(os, 0x45454) & 0x3) && mock_peek32(os, 0x60400) == 0x92010006);
    CHECK(boot && d->head[0].fb.vram_offset >= boot->lmem_offset + (u64)boot->stride_bytes * boot->plane_h);
    CHECK(d->head[0].fb.ggtt != boot->plane_surf && xe_display_check(&xe, 0, 50) == 0);
    CHECK(os->disp.pipe[0].pipe_disables == 1 && os->disp.pipe[0].pipe_enables == 1);
    disp_down(&xe, os);
}

/* As a firmware leaves port A lit, on a card whose monitor sits on port B (the model's firmware plane is behind it). */
static struct xe_os *disp_firmware_up(struct xe_device *xe, u8 *vbt)
{
    struct xe_os *os = up_to_stage(xe, XE_STAGE_MEM_REBIND, NULL);

    if (!os)
        return NULL;
    mock_display_set_vbt(os, vbt, disp_make_vbt(vbt, true, 249));
    os->disp.board_lanes_reversed = true;
    os->disp.sink[0].need_vswing = 1;
    mock_display_plug(os, 1, 1, disp_edid, sizeof(disp_edid));
    xe_os_write32(os, 0x45404, 0x80a);
    xe_os_write32(os, 0x45454, 0x2);
    mock_poke32(os, 0x46070, 0xc0000022);
    mock_poke32(os, 0x46008, 0x8f008888);
    xe_os_write32(os, 0x168004, 0x80000000);
    xe_os_write32(os, 0x46010, 0x80000000);
    mock_poke32(os, 0x64000, 0x80010006);
    mock_poke32(os, 0x46140, 0x10000000);
    mock_poke32(os, 0x60400, 0x88000000 | (1u << 24));
    mock_poke32(os, 0x60044, 0x80000);
    mock_poke32(os, 0x60034, 0x800000);
    os->disp.pipe[0].plane_on = true;
    return os;
}

/*
 * The firmware's picture taken over in place (ArcXe 0.18.0): this driver's framebuffer in the video memory the
 * firmware's was in, which is kept out of the allocator; modes by their number; one framebuffer after another at
 * the same place; and what does not fit refused with the picture left alone.
 */
static void test_display_inplace(void)
{
    struct xe_display_request req = { .port = -1 };
    struct ArcXeDisplayState st;
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX], edid[ARCXE_EDID_MAX];
    struct xe_os *os = disp_firmware_up(&xe, vbt);
    struct xe_display *d = &xe.display;
    const struct xe_pipe_state *boot;
    u64 place = ~0ull, capacity = 0;
    u32 live0, row = 0, i, idx1080 = 0, idx144 = 0, n_possible = 0, pages;

    if (!os)
        return;
    boot = xe_display_boot_pipe(&xe, NULL);
    CHECK(boot != NULL);
    if (!boot) {
        disp_down(&xe, os);
        return;
    }
    live0 = xe.vram_mgr.live;
    /* the place: where the plane scans out from, and what was reserved with it, in whole 64 KiB */
    CHECK(arcxe_core_display_boot_place(&xe, &place, &capacity) == 0);
    CHECK(place == boot->lmem_offset && capacity >= (u64)boot->stride_bytes * boot->plane_h + 16 * (u64)SZ_1M);
    CHECK(!(capacity & 0xffff) && place + capacity <= xe.vram.cpu_visible);
    /* the two kexts and the core agree on a framebuffer's rows */
    for (i = 640; i <= 5120; i += 37)
        CHECK(xe_display_fb_bytes(i, 1, &row) && row == arcxe_display_row_bytes(i) && row >= i * 4 && !(row & 63));
    CHECK(arcxe_core_display_fb_bytes(2560, 1440, &row) == 10240ull * 1440 + 0 && row == 10240);

    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 1);
    CHECK(mock_peek32(os, 0x45444) == 0);                       /* an AUX channel that had no power has none again */
    /* ... and one that had it (a DisplayPort output a firmware lit holds it for its main link) keeps it */
    xe_os_write32(os, 0x45444, XD_PWR_WELL_REQ(1));
    CHECK(xe_display_detect(&xe) == 1 && (mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(1)));
    xe_os_write32(os, 0x45444, 0);
    /* the monitor's list as the framebuffer driver gets it: timings, which can be lit, nothing lit yet */
    arcxe_core_display_state(&xe, 0, &st);
    CHECK(st.nmodes >= 10 && st.modeIndex == 0 && !st.active && st.widthMm == 540 && st.heightMm == 310);
    for (i = 0; i < st.nmodes; i++) {
        const struct ArcXeDisplayMode *m = &st.modes[i];

        CHECK(m->htotal > m->width && m->vtotal > m->height && m->hsyncStart >= m->width && m->hsyncEnd > m->hsyncStart);
        CHECK(m->hsyncEnd <= m->htotal && m->vsyncStart >= m->height && m->vsyncEnd > m->vsyncStart && m->vsyncEnd <= m->vtotal);
        if (m->flags & ARCXE_MODE_POSSIBLE)
            n_possible++;
        if (m->width == 1920 && m->height == 1080 && !idx1080 && (m->flags & ARCXE_MODE_POSSIBLE))
            idx1080 = i + 1;
        if (m->width == 2560 && m->height == 1440 && m->clock == 580080)
            idx144 = i + 1;
    }
    CHECK(n_possible == st.nmodes && idx1080 && idx144 && (st.modes[0].flags & ARCXE_MODE_PREFERRED));
    CHECK(arcxe_core_display_edid(&xe, XE_PORT_B, edid, sizeof(edid)) == 384 && !memcmp(edid, disp_edid, 384));
    CHECK(arcxe_core_display_edid(&xe, XE_PORT_A, edid, sizeof(edid)) == 0);
    CHECK(arcxe_core_display_edid(&xe, XE_PORT_B, edid, 256) == 0);

    /* a framebuffer that does not fit the place: refused before anything is touched, the firmware's picture stays */
    req.fb_fixed = true; req.fb_vram_offset = place; req.fb_capacity = 4 * (u64)SZ_1M;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ENOSPC && !d->head[0].active && !d->took_over);
    CHECK((mock_peek32(os, 0x70008) >> 31) && (mock_peek32(os, 0x64000) >> 31) && os->disp.pipe[0].pipe_disables == 0);
    /* a place that is no whole page, one beyond what the CPU reaches */
    req.fb_capacity = capacity; req.fb_vram_offset = place + 0x800;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ENOSPC && !d->head[0].active);
    req.fb_vram_offset = xe.vram.cpu_visible;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ENOSPC && !d->head[0].active && os->disp.pipe[0].pipe_disables == 0);
    req.fb_vram_offset = place;

    /* taken over in place: the firmware's pipe off, the monitor's port lit, the framebuffer where the firmware's was */
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->took_over && d->head[0].active && d->head[0].port == XE_PORT_B);
    CHECK(d->head[0].fb.fixed && d->head[0].fb.vram_offset == place && d->head[0].fb.width == 2560 && d->head[0].fb.height == 1440 && d->head[0].fb.stride == 10240);
    CHECK(xe.vram_mgr.live == live0 && os->disp.pipe[0].plane_on && os->disp.pipe[0].scan_vram == place);
    CHECK(d->head[0].fb.ggtt == d->head[0].ggtt_base && d->head[0].fb.ggtt != boot->plane_surf);
    pages = (u32)(d->head[0].fb.bytes >> 12);
    CHECK((mock_peek_pte(os, d->head[0].fb.ggtt) & ~0xfffull) == place);
    CHECK((mock_peek_pte(os, d->head[0].fb.ggtt + ((u64)(pages - 1) << 12)) & ~0xfffull) == place + ((u64)(pages - 1) << 12));
    CHECK(!(mock_peek32(os, 0x64000) >> 31) && xe_display_check(&xe, 0, 50) == 0 && os->disp.pipe[0].pipe_disables == 1);
    arcxe_core_display_state(&xe, 0, &st);
    CHECK(st.active && st.fbFixed && st.modeIndex == 1 && st.fbVramOffset == place && st.fbRowBytes == 10240);

    /* another mode of the same size by its number: the same framebuffer in the same place */
    req.mode_index = idx144;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].mode.clock == 580080 && d->head[0].fb.vram_offset == place && d->head[0].fb.stride == 10240);
    arcxe_core_display_state(&xe, 0, &st);
    CHECK(st.modeIndex == idx144 && st.linkRate == 540000 && xe.vram_mgr.live == live0 && xe_display_check(&xe, 0, 50) == 0);
    /* a smaller one: shorter rows from the same first byte, the plane left off until the caller has cleared them */
    req.mode_index = idx1080; req.plane_off = true;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].fb.width == 1920 && d->head[0].fb.stride == 7680 && d->head[0].fb.vram_offset == place);
    CHECK(!os->disp.pipe[0].plane_on && xe_display_plane_on(&xe, 0) == 0 && os->disp.pipe[0].plane_on && os->disp.pipe[0].scan_vram == place);
    CHECK(mock_peek32(os, 0x70188) == 7680 / 64 && mock_peek32(os, 0x70190) == ((1079u << 16) | 1919) && !d->head[0].scaled);
    CHECK(xe_display_check(&xe, 0, 50) == 0);
    req.plane_off = false;
    /* a number the monitor does not have: refused, the picture stays */
    req.mode_index = st.nmodes + 1;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_EINVAL && d->head[0].active && d->head[0].fb.width == 1920);
    /* the desktop's size kept while another mode is lit: the pipe's scaler, still in place */
    req.mode_index = idx1080; req.fb_width = 2560; req.fb_height = 1440;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].scaled && d->head[0].fb.stride == 10240 && d->head[0].fb.vram_offset == place);
    arcxe_core_display_state(&xe, 0, &st);
    CHECK(st.scaled && st.fbWidth == 2560 && st.mode.width == 1920);
    req.fb_width = req.fb_height = 0;

    /* a mode set that fails on the way leaves the place alone: nothing of it goes back to the allocator */
    req.mode_index = 1;
    os->disp.pll_never_locks = true;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_ETIMEDOUT && !d->head[0].active && disp_all_dark(os) && xe.vram_mgr.live == live0);
    os->disp.pll_never_locks = false;
    CHECK(mock_peek_pte(os, d->head[0].ggtt_base) == 0);
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].fb.vram_offset == place && xe_display_check(&xe, 0, 50) == 0);
    /* off: the addresses given back, the memory not (it was never the allocator's), and an allocation of every
     * free byte the CPU reaches still does not get it */
    xe_display_disable(&xe);
    CHECK(!d->head[0].active && d->head[0].fb.bytes == 0 && xe.vram_mgr.live == live0 && mock_peek_pte(os, d->head[0].ggtt_base) == 0);
    {
        u64 got = 0;

        CHECK(xe_ttm_vram_mgr_alloc(&xe, 2 * (u64)SZ_1M, SZ_64K, XE_VRAM_ALLOC_VISIBLE, &got) == 0);
        CHECK(got >= place + capacity || got + 2 * (u64)SZ_1M <= place);
        xe_ttm_vram_mgr_free(&xe, got, 2 * (u64)SZ_1M);
    }
    /* without a place of its own it is an ordinary framebuffer again, elsewhere */
    req.fb_fixed = false;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && !d->head[0].fb.fixed && d->head[0].fb.vram_offset >= place + capacity);
    CHECK(xe.vram_mgr.live == live0 + 1);
    disp_down(&xe, os);

    /* a card no firmware lit has no such place; nor has one whose firmware's plane is not a plain 32-bit raster */
    os = disp_firmware_up(&xe, vbt);
    if (!os)
        return;
    CHECK(arcxe_core_display_boot_place(&xe, &place, &capacity) == 0);
    xe.pipe[0].plane_linear = false;
    CHECK(arcxe_core_display_boot_place(&xe, &place, &capacity) == -XE_ENODEV);
    xe.pipe[0].plane_linear = true;
    xe.pipe[0].plane_enabled = false;
    CHECK(arcxe_core_display_boot_place(&xe, &place, &capacity) == -XE_ENODEV);
    xe.pipe[0].plane_enabled = true;
    disp_down(&xe, os);
}

/*
 * Two monitors, two heads: pipe A and pipe C, each with its own port, PLL, slices of the data buffer and framebuffer.
 * One comes, changes its mode and goes with the other's picture running; the core clock they share is raised under
 * a running pipe and never taken down under one.
 */
static void test_display_two_heads(void)
{
    struct xe_display_request req = { .port = -1 }, req1 = { .port = -1 };
    struct ArcXeDisplayState st;
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    u64 place = 0, place2 = 0, capacity = 0;
    u32 live0;

    if (!os)
        return;
    os->disp.sink[1].need_vswing = 1;
    mock_display_plug_second(os, 7, 7, disp_edid, sizeof(disp_edid));       /* port D: DDI 7, AUX channel 7 */
    live0 = xe.vram_mgr.live;
    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 2);
    CHECK(d->ports[XE_PORT_B].dp_sink && d->ports[XE_PORT_D].dp_sink && xe_display_boot_port(&xe) == -1);
    /* a head that is none */
    CHECK(xe_display_modeset(&xe, XE_DISPLAY_HEADS, &req) == -XE_ENODEV && xe_display_check(&xe, XE_DISPLAY_HEADS, 10) == -XE_ENODEV);
    CHECK(xe_display_plane_on(&xe, XE_DISPLAY_HEADS) == -XE_ENODEV &&
          xe_display_place(&xe, XE_DISPLAY_HEADS, SZ_2M, &place) == -XE_ENODEV);

    /* head 0 takes the first monitor, as it always did; nothing of pipe C is touched */
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].port == XE_PORT_B && d->head[0].pipe == 0);
    CHECK(xe_display_check(&xe, 0, 50) == 0 && !(mock_peek32(os, 0x72008) >> 31) && d->cdclk == 204000);
    CHECK(!(xe_os_read32(os, 0x44300) & (1u << 30)) && !(mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(7)));
    /* the port head 0 has lit is not head 1's to take, and head 0's picture is not touched by the asking */
    req1.port = XE_PORT_B;
    CHECK(xe_display_modeset(&xe, 1, &req1) == -XE_EBUSY && d->head[0].active && !d->head[1].active);
    CHECK(os->disp.pipe[0].pipe_disables == 0 && xe_display_check(&xe, 0, 50) == 0);

    /* head 1 takes the monitor that is left: port D on pipe C, with pipe A's picture running throughout */
    req1.port = -1;
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && d->head[1].active && d->head[1].port == XE_PORT_D && d->head[1].pipe == 2);
    CHECK(os->disp.pipe[0].pipe_disables == 0 && os->disp.pipe[0].pipe_enables == 1 && os->disp.pipe[1].pipe_enables == 1);
    CHECK(xe_display_check(&xe, 0, 50) == 0 && xe_display_check(&xe, 1, 50) == 0);
    /* transcoder C: port D (the display engine's eighth) selected and enabled, clocked by PHY D; PLL D running */
    CHECK((mock_peek32(os, 0x62400) >> 27) == (0x10 | 8) && (mock_peek32(os, 0x46148) >> 28) == 4);
    CHECK((mock_peek32(os, 0x64700) >> 31) && (mock_peek32(os, 0x4601c) >> 31) && (mock_peek32(os, 0x16b004) >> 31));
    /* pipe C's power well, port D's lanes and AUX channel; port B's as they were */
    CHECK((mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(7)) && (mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(XD_PW_IDX_PW_A)));
    CHECK((mock_peek32(os, 0x45454) & XD_PWR_WELL_REQ(7)) && (mock_peek32(os, 0x45454) & XD_PWR_WELL_REQ(1)));
    CHECK((mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(7)) && (mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(1)));
    /* slices 3 and 4 powered for pipe C (Linux's rule), of which it uses slice 3's blocks (slice 4's are pipe D's),
     * beside 1 and 2 for pipe A; a plane's blocks counted from its own bus's first slice, the cursor's 32 at the top
     * of the head's own */
    CHECK((xe_os_read32(os, 0x45008) & (1u << 30)) && (xe_os_read32(os, 0x44fe8) & (1u << 30)));
    CHECK((xe_os_read32(os, 0x44300) & (1u << 30)) && (xe_os_read32(os, 0x44304) & (1u << 30)));
    CHECK(mock_peek32(os, 0x7227c) == (991u << 16) && mock_peek32(os, 0x7027c) == (2015u << 16));
    CHECK(mock_peek32(os, 0x7217c) == ((1023u << 16) | 992u) && mock_peek32(os, 0x7017c) == ((2047u << 16) | 2016u));
    CHECK(mock_peek32(os, 0x72240) == mock_peek32(os, 0x70240));
    /* its own timings and link ratios, its own framebuffer behind its own range of the global GTT */
    CHECK(mock_peek32(os, 0x62000) == mock_peek32(os, 0x60000) && mock_peek32(os, 0x6200c) == mock_peek32(os, 0x6000c));
    CHECK(mock_peek32(os, 0x62040) == mock_peek32(os, 0x60040) && mock_peek32(os, 0x6201c) == 0x09ff059f);
    CHECK(mock_peek32(os, 0x7219c) == d->head[1].fb.ggtt && d->head[1].fb.ggtt != d->head[0].fb.ggtt);
    CHECK(d->head[1].ggtt_base != d->head[0].ggtt_base && d->head[1].fb.vram_offset != d->head[0].fb.vram_offset);
    CHECK(os->disp.pipe[1].plane_on && os->disp.pipe[1].scan_vram == d->head[1].fb.vram_offset);
    CHECK(os->disp.pipe[0].scan_vram == d->head[0].fb.vram_offset && xe.vram_mgr.live == live0 + 2);
    /* what each head says of itself, and of the other */
    arcxe_core_display_state(&xe, 1, &st);
    CHECK(st.active && st.port == XE_PORT_D && st.monitorPort == XE_PORT_D && st.heads == 3 && st.modeIndex == 1);
    CHECK(st.sinks == ((1u << XE_PORT_B) | (1u << XE_PORT_D)) && st.fbVramOffset == d->head[1].fb.vram_offset);
    arcxe_core_display_state(&xe, 0, &st);
    CHECK(st.active && st.port == XE_PORT_B && st.monitorPort == XE_PORT_B && st.heads == 3 && !st.cdclkLiveChanges);
    arcxe_core_display_state(&xe, 2, &st);
    CHECK(!st.active && st.ready && !st.nmodes && st.heads == 3);             /* (no monitor is left for head 2) */
    arcxe_core_display_state(&xe, XE_DISPLAY_HEADS, &st);
    CHECK(!st.active && !st.ready && !st.nmodes);
    /* the port head 1 has lit is not head 0's either */
    req.port = XE_PORT_D;
    CHECK(xe_display_modeset(&xe, 0, &req) == -XE_EBUSY && d->head[0].active && d->head[0].port == XE_PORT_B);
    req.port = -1;

    /* head 0 to a mode that needs a faster core clock: raised under pipe C's running picture, as Linux raises it */
    req.width = 2560; req.height = 1440; req.refresh_hz = 240;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].mode.clock == 972680 && d->head[0].port == XE_PORT_B);
    CHECK(d->cdclk == 489600 && d->cdclk_live_changes == 1 && os->disp.cdclk_changes_live >= 1);
    CHECK(os->disp.pipe[1].pipe_disables == 0 && os->disp.pipe[1].plane_on && os->disp.pipe[0].pipe_disables == 1);
    CHECK(xe_display_check(&xe, 0, 50) == 0 && xe_display_check(&xe, 1, 50) == 0);
    /* ... and back: the clock is not taken down under a running pipe */
    req.refresh_hz = 60;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->cdclk == 489600 && d->cdclk_live_changes == 1);
    /* head 1 to a faster mode of its own: the clock is fast enough already, pipe A is not touched */
    req1.width = 2560; req1.height = 1440; req1.refresh_hz = 144;
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && d->head[1].mode.clock == 580080 && d->cdclk == 489600);
    CHECK(d->head[1].link.rate == 540000 && d->head[0].link.rate == 270000 && os->disp.pipe[0].pipe_disables == 2);
    CHECK(os->disp.pipe[1].pipe_disables == 1 && xe_display_check(&xe, 0, 50) == 0 && xe_display_check(&xe, 1, 50) == 0);
    /* a mode head 1's monitor has not: refused, both pictures as they were */
    req1.width = 1234;
    CHECK(xe_display_modeset(&xe, 1, &req1) == -XE_EINVAL && d->head[1].active && os->disp.pipe[1].pipe_disables == 1);
    /* a link that does not train on head 1: head 1 dark and given back, head 0 running */
    req1.width = 2560;
    os->disp.sink[1].need_vswing = 3; os->disp.sink[1].need_preemph = 1;
    CHECK(xe_display_modeset(&xe, 1, &req1) != 0 && !d->head[1].active && d->head[0].active);
    CHECK(xe.vram_mgr.live == live0 + 1 && !(mock_peek32(os, 0x4601c) >> 31) && xe_display_check(&xe, 0, 50) == 0);
    CHECK(!(xe_os_read32(os, 0x44300) & (1u << 30)) && (xe_os_read32(os, 0x44fe8) & (1u << 30)));
    os->disp.sink[1].need_vswing = 1; os->disp.sink[1].need_preemph = 0;
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && xe_display_check(&xe, 1, 50) == 0 && xe_display_check(&xe, 0, 50) == 0);

    /* head 1 goes dark alone: its port, its pipe's power and its slices with it; pipe A as it was */
    xe_display_head_off(&xe, 1);
    CHECK(!d->head[1].active && d->head[0].active && !(mock_peek32(os, 0x72008) >> 31) && !(mock_peek32(os, 0x64700) >> 31));
    CHECK(!(mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(7)) && !(xe_os_read32(os, 0x44300) & (1u << 30)));
    CHECK(!(xe_os_read32(os, 0x44304) & (1u << 30)) && (xe_os_read32(os, 0x44fe8) & (1u << 30)));
    CHECK(!(mock_peek32(os, 0x4601c) >> 31) && !(mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(7)));
    CHECK((mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(1)) && mock_peek32(os, 0x46148) == 0 && !os->disp.pipe[1].plane_on);
    CHECK(os->disp.pipe[0].pipe_disables == 2 && xe_display_check(&xe, 0, 50) == 0 && xe.vram_mgr.live == live0 + 1);
    CHECK(xe_display_check(&xe, 1, 10) == -XE_ENODEV && mock_peek_pte(os, d->head[1].ggtt_base) == 0);
    xe_display_head_off(&xe, 1);                                /* (dark already: nothing) */
    CHECK(d->head[0].active && xe_display_check(&xe, 0, 50) == 0);

    /* a place of head 1's own: every mode's framebuffer at one address, none of them the allocator's */
    CHECK(xe_display_place(&xe, 1, 19 * (u64)SZ_1M, &place) == 0 && !(place & (SZ_2M - 1)) && xe.vram_mgr.live == live0 + 2);
    CHECK(xe_display_place(&xe, 1, 8 * (u64)SZ_1M, &place2) == 0 && place2 == place && xe.vram_mgr.live == live0 + 2);
    CHECK(d->head[1].place_bytes == 20 * (u64)SZ_1M && place + 20 * (u64)SZ_1M <= xe.vram.cpu_visible);
    req1 = (struct xe_display_request){ .port = -1, .fb_fixed = true, .fb_vram_offset = place, .fb_capacity = 20 * (u64)SZ_1M };
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && d->head[1].fb.fixed && d->head[1].fb.vram_offset == place);
    req1.width = 1920; req1.height = 1080; req1.plane_off = true;
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && d->head[1].fb.width == 1920 && d->head[1].fb.vram_offset == place);
    CHECK(!os->disp.pipe[1].plane_on && xe_display_plane_on(&xe, 1) == 0 && os->disp.pipe[1].plane_on);
    CHECK(xe.vram_mgr.live == live0 + 2 && os->disp.pipe[1].scan_vram == place && xe_display_check(&xe, 1, 50) == 0);
    CHECK(os->disp.pipe[0].plane_on && os->disp.pipe[0].scan_vram == d->head[0].fb.vram_offset);
    /* a larger place cannot be had while a framebuffer lives in this one, nor one the head's GTT range cannot hold */
    CHECK(xe_display_place(&xe, 1, 40 * (u64)SZ_1M, &place2) == -XE_EBUSY);
    CHECK(xe_display_place(&xe, 1, 65 * (u64)SZ_1M, &place2) == -XE_E2BIG && d->head[1].place_offset == place);

    /* head 0 dark with head 1 lit: pipe C alone keeps its slices and the clock; slice 1 stays on (Linux keeps it on
     * always), slice 2 goes */
    xe_display_head_off(&xe, 0);
    CHECK(!d->head[0].active && d->head[1].active && xe_display_check(&xe, 1, 50) == 0 && os->disp.pipe[1].plane_on);
    CHECK((xe_os_read32(os, 0x45008) & (1u << 30)) && !(xe_os_read32(os, 0x44fe8) & (1u << 30)) &&
          (xe_os_read32(os, 0x44300) & (1u << 30)) && d->cdclk == 489600);
    CHECK(!(mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(XD_PW_IDX_PW_A)) && (mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(7)));
    /* ... and head 0 again beside it, on the monitor that is free */
    req = (struct xe_display_request){ .port = -1 };
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].port == XE_PORT_B && os->disp.pipe[1].pipe_disables == 4);
    CHECK(xe_display_check(&xe, 0, 50) == 0 && xe_display_check(&xe, 1, 50) == 0);
    /* everything off: both heads' registers, the framebuffer that was allocated; the place stays until the end */
    xe_display_disable(&xe);
    CHECK(!d->head[0].active && !d->head[1].active && disp_all_dark(os) && !(mock_peek32(os, 0x72008) >> 31));
    CHECK(!os->disp.pipe[1].plane_on && !(mock_peek32(os, 0x62400) >> 31) && !(mock_peek32(os, 0x64700) >> 31));
    CHECK(!(mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(7)) && xe.vram_mgr.live == live0 + 1);
    CHECK((xe_os_read32(os, 0x45008) & (1u << 30)) && !(xe_os_read32(os, 0x44300) & (1u << 30)));
    /* with every pipe off the clock goes back to what one mode needs */
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->cdclk == 204000 && xe_display_check(&xe, 0, 50) == 0);
    disp_down(&xe, os);

    /* A place kept for head 1 from the bring-up (the kexts': a second monitor's screen, told to the framebuffer
     * driver before the card was touched): right behind what is kept for the firmware's framebuffer. */
    {
        const struct xe_options kept = { .display_place_offset = 64 * (u64)SZ_1M,
                                         .display_place_bytes = ARCXE_SECOND_PLACE_BYTES };
        const struct xe_options bad_place = { .display_place_offset = 0, .display_place_bytes = ARCXE_SECOND_PLACE_BYTES };
        u64 got = 0, at = 0, n = 0;

        os = up_to_stage(&xe, XE_STAGE_MEM_REBIND, &kept);
        if (!os)
            return;
        /* (what the kexts and the memory manager both compute for a firmware's framebuffer) */
        CHECK(xe_ttm_vram_mgr_boot_fb_end(&xe.pipe[0]) == xe.pipe[0].lmem_offset +
              arcxe_display_boot_fb_keep((u64)xe.pipe[0].stride_bytes * xe.pipe[0].plane_h));
        CHECK(arcxe_display_boot_fb_keep(10240ull * 1440) == 32 * (u64)SZ_1M && arcxe_display_boot_fb_keep(1) == 32 * (u64)SZ_1M);
        CHECK(arcxe_display_boot_fb_keep(7680ull * 1080) == 32 * (u64)SZ_1M && arcxe_display_boot_fb_keep(15360ull * 2160) == 48 * (u64)SZ_1M);
        /* a further screen's memory: 32 MiB on a BAR of 256 MiB, 64 on a large one or by the config's word, and all
         * screens together within half of the BAR */
        CHECK(arcxe_display_place_each(256ull << 20, 4, 0, 32ull << 20) == 32ull << 20);
        CHECK(arcxe_display_place_each(8ull << 30, 4, 0, 32ull << 20) == 64ull << 20);
        CHECK(arcxe_display_place_each(256ull << 20, 2, 64, 32ull << 20) == 64ull << 20);
        CHECK(arcxe_display_place_each(256ull << 20, 4, 64, 32ull << 20) == 32ull << 20);
        CHECK(arcxe_display_place_each(8ull << 30, 4, 33, 32ull << 20) == 32ull << 20);
        CHECK(arcxe_display_place_each(8ull << 30, 4, 500, 32ull << 20) == 64ull << 20);
        CHECK(arcxe_display_place_each(8ull << 30, 4, 48, 32ull << 20) == 48ull << 20);
        mock_poke32(os, 0x70008, 0);                            /* (no firmware's pipe is running from here) */
        mock_poke32(os, 0x70180, 0);
        mock_display_set_vbt(os, vbt, disp_make_vbt(vbt, true, 249));
        os->disp.board_lanes_reversed = true;
        os->disp.sink[0].need_vswing = os->disp.sink[1].need_vswing = 1;
        mock_display_plug(os, 1, 1, disp_edid, sizeof(disp_edid));
        mock_display_plug_second(os, 7, 7, disp_edid, sizeof(disp_edid));
        live0 = xe.vram_mgr.live;
        CHECK(arcxe_core_display_kept_place(&xe, 1, &at, &n) == 0 && at == kept.display_place_offset && n == ARCXE_SECOND_PLACE_BYTES);
        /* nobody else is given any of it */
        CHECK(xe_ttm_vram_mgr_alloc(&xe, 200 * (u64)SZ_1M, SZ_2M, XE_VRAM_ALLOC_VISIBLE, &got) != 0);
        CHECK(xe_ttm_vram_mgr_alloc(&xe, 4 * (u64)SZ_1M, SZ_2M, XE_VRAM_ALLOC_VISIBLE, &got) == 0);
        CHECK(got + 4 * (u64)SZ_1M <= at || got >= at + n);
        xe_ttm_vram_mgr_free(&xe, got, 4 * (u64)SZ_1M);
        CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 2);
        /* head 1's place is that one, whatever is asked for that fits; head 0 has no such place */
        CHECK(xe_display_place(&xe, 1, 16 * (u64)SZ_1M, &place) == 0 && place == at && d->head[1].place_bytes == n);
        CHECK(xe_display_place(&xe, 1, n, &place2) == 0 && place2 == at && xe.vram_mgr.live == live0);
        CHECK(xe_display_place(&xe, 1, n + SZ_2M, &place2) == -XE_E2BIG);
        req = (struct xe_display_request){ .port = -1 };
        req1 = (struct xe_display_request){ .port = -1, .fb_fixed = true, .fb_vram_offset = at, .fb_capacity = n };
        CHECK(xe_display_modeset(&xe, 0, &req) == 0 && xe_display_modeset(&xe, 1, &req1) == 0);
        CHECK(d->head[1].fb.vram_offset == at && os->disp.pipe[1].scan_vram == at && xe_display_check(&xe, 1, 50) == 0);
        CHECK(xe.vram_mgr.live == live0 + 1);
        disp_down(&xe, os);                                     /* (given up without the place being "freed") */

        /* a place that is the firmware's own memory is not kept, and head 1 then has an allocated one as before */
        os = up_to_stage(&xe, XE_STAGE_MEM_REBIND, &bad_place);
        if (!os)
            return;
        CHECK(arcxe_core_display_kept_place(&xe, 1, &at, &n) == -XE_ENODEV && xe.vram_mgr.place_size == 0);
        mock_destroy(os);
    }

    /* On a card a firmware lit: its pipe is taken over by head 0 in place, and head 1 lights beside that. */
    os = disp_firmware_up(&xe, vbt);
    if (!os)
        return;
    os->disp.sink[1].need_vswing = 1;
    mock_display_plug_second(os, 7, 7, disp_edid, sizeof(disp_edid));
    live0 = xe.vram_mgr.live;
    /* (the firmware's port, as the bring-up's read of the display engine would have found it: port A, then D) */
    xe.pipe[0].ddi_func_ctl = mock_peek32(os, 0x60400);
    CHECK(xe_display_boot_port(&xe) == XE_PORT_A && arcxe_core_display_boot_port(&xe) == XE_PORT_A);
    xe.pipe[0].ddi_func_ctl = 0xc2000000;
    CHECK(xe_display_boot_port(&xe) == XE_PORT_D);
    xe.pipe[0].ddi_func_ctl = 0x82000000;
    CHECK(xe_display_boot_port(&xe) == -1);
    xe.pipe[0].ddi_func_ctl = mock_peek32(os, 0x60400);
    CHECK(arcxe_core_display_boot_place(&xe, &place, &capacity) == 0);
    CHECK(arcxe_core_display_place(&xe, 1, 16 * (u64)SZ_1M, &place2) == -XE_ENODEV);       /* (the engine is not up) */
    xe_os_write32(os, 0x44fe8, 1u << 31);                       /* (the firmware's pipe has slice 2 as well) */
    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 2);
    /* a head that was never lit, switched off: nothing of the firmware's picture is taken, its slices least of all */
    xe_display_head_off(&xe, 1);
    xe_display_head_off(&xe, 0);
    CHECK((xe_os_read32(os, 0x44fe8) & (1u << 30)) && (xe_os_read32(os, 0x45008) & (1u << 30)) && !d->took_over);
    CHECK((mock_peek32(os, 0x70008) >> 31) && (mock_peek32(os, 0x64000) >> 31) && os->disp.pipe[0].pipe_disables == 0);
    req = (struct xe_display_request){ .port = -1, .fb_fixed = true, .fb_vram_offset = place, .fb_capacity = capacity };
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->took_over && d->head[0].port == XE_PORT_B);
    CHECK(d->head[0].fb.vram_offset == place && os->disp.pipe[0].pipe_disables == 1 && xe.vram_mgr.live == live0);
    CHECK(arcxe_core_display_place(&xe, 1, 16 * (u64)SZ_1M, &place2) == 0 && xe.vram_mgr.live == live0 + 1);
    CHECK(place2 >= place + capacity || place2 + 16 * (u64)SZ_1M <= place);
    req1 = (struct xe_display_request){ .port = -1, .fb_fixed = true, .fb_vram_offset = place2,
                                        .fb_capacity = 16 * (u64)SZ_1M, .plane_off = true };
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && d->head[1].port == XE_PORT_D && !os->disp.pipe[1].plane_on);
    CHECK(xe_display_plane_on(&xe, 1) == 0 && os->disp.pipe[1].plane_on && os->disp.pipe[1].scan_vram == place2);
    CHECK(os->disp.pipe[0].pipe_disables == 1 && os->disp.pipe[0].scan_vram == place);
    CHECK(xe_display_check(&xe, 0, 50) == 0 && xe_display_check(&xe, 1, 50) == 0);
    arcxe_core_display_state(&xe, 1, &st);
    CHECK(st.active && st.fbFixed && st.fbVramOffset == place2 && st.tookOver && st.heads == 3);
    disp_down(&xe, os);
}

/* What ArcXeFB makes of the monitor ArcXe hands it (arcxefb_modes.h): the modes offered, their numbers, the checks. */
static void test_fb_modes(void)
{
    static struct ArcXeFBDisplay disp, bad;
    struct ArcXeDisplayState st;
    struct arcxefb_geom geom = { 0 };
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX], block[128];
    struct xe_os *os = disp_firmware_up(&xe, vbt);
    struct xe_display_request req = { .port = -1 };
    u64 place = 0, capacity = 0;
    u32 ids[ARCXE_DISPLAY_MAX_MODES], n, i, j, index = 0;

    if (!os)
        return;
    CHECK(arcxe_core_display_boot_place(&xe, &place, &capacity) == 0);
    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 1);
    req.fb_fixed = true; req.fb_vram_offset = place; req.fb_capacity = capacity;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0);
    arcxe_core_display_state(&xe, 0, &st);
    /* as ArcXe::displayJoin fills it */
    memset(&disp, 0, sizeof(disp));
    disp.version = ARCXE_DISPLAY_LINK_VERSION;
    disp.port = st.port;
    disp.screen.physical = 0x4000000000ull + place;
    disp.screen.capacity = capacity;
    disp.screen.width = st.fbWidth; disp.screen.height = st.fbHeight; disp.screen.rowBytes = st.fbRowBytes;
    disp.screen.modeIndex = st.modeIndex;
    disp.screen.refreshMilliHz = st.mode.refreshMilliHz;
    disp.nmodes = st.nmodes;
    memcpy(disp.modes, st.modes, sizeof(disp.modes));
    disp.edidBytes = arcxe_core_display_edid(&xe, st.port, disp.edid, sizeof(disp.edid));
    /* the picture ArcXeFB adopted from the firmware */
    geom.phys = disp.screen.physical; geom.width = 2560; geom.height = 1440; geom.rowBytes = 10240;
    geom.bytes = 10240ull * 1440; geom.resolved = 1;
    CHECK(arcxefb_display_check(&disp, &geom) == NULL);

    /* every mode that is offered has a number of its own, is found again by it, and no timing is offered twice */
    n = arcxefb_mode_ids(&disp, ids, ARCXE_DISPLAY_MAX_MODES);
    CHECK(n >= 8 && n <= st.nmodes && arcxefb_mode_ids(&disp, NULL, 0) == n);
    for (i = 0; i < n; i++) {
        const struct ArcXeDisplayMode *m = arcxefb_mode_by_id(&disp, ids[i], &index);

        CHECK(m && index == ids[i] - ARCXEFB_MODE_BASE && m == &disp.modes[index - 1]);
        CHECK(arcxefb_mode_id_of(&disp, index) == ids[i]);
        for (j = 0; m && j < i; j++) {
            const struct ArcXeDisplayMode *o = arcxefb_mode_by_id(&disp, ids[j], NULL);

            CHECK(o && !(o->width == m->width && o->height == m->height && o->clock == m->clock && o->htotal == m->htotal));
        }
    }
    CHECK(ids[0] == ARCXEFB_MODE_BASE + 1 && arcxefb_mode_id_of(&disp, st.modeIndex) == ARCXEFB_MODE_BASE + 1);
    CHECK(!arcxefb_mode_by_id(&disp, ARCXEFB_MODE_ADOPTED, NULL) && !arcxefb_mode_by_id(&disp, ARCXEFB_MODE_BASE, NULL));
    CHECK(!arcxefb_mode_by_id(&disp, ARCXEFB_MODE_BASE + st.nmodes + 1, NULL) && !arcxefb_mode_by_id(&disp, 0xffffffffu, NULL));
    CHECK(!arcxefb_mode_id_of(&disp, 0) && !arcxefb_mode_id_of(&disp, st.nmodes + 1));
    /* a second copy of a timing answers with the first one's number and is not offered itself */
    bad = disp;
    bad.modes[bad.nmodes] = bad.modes[0];
    bad.nmodes++;
    CHECK(arcxefb_mode_ids(&bad, NULL, 0) == n && !arcxefb_mode_offered(&bad, bad.nmodes - 1));
    CHECK(arcxefb_mode_id_of(&bad, bad.nmodes) == ARCXEFB_MODE_BASE + 1);
    /* a mode that cannot be lit, one whose framebuffer does not fit the memory, a timing that is none */
    bad = disp;
    bad.modes[0].flags &= ~ARCXE_MODE_POSSIBLE;
    CHECK(arcxefb_mode_ids(&bad, NULL, 0) == n - 1 && arcxefb_display_check(&bad, &geom) != NULL);
    bad = disp;
    bad.screen.capacity = 10240ull * 1440;
    CHECK(arcxefb_display_check(&bad, &geom) == NULL && arcxefb_mode_offered(&bad, 0));
    bad.screen.capacity = 10240ull * 1440 - 1;
    CHECK(arcxefb_display_check(&bad, &geom) != NULL && !arcxefb_mode_offered(&bad, 0));
    bad = disp;
    bad.modes[1].htotal = bad.modes[1].width;
    CHECK(!arcxefb_mode_offered(&bad, 1));
    bad.modes[1] = disp.modes[1];
    bad.modes[1].clock = 0;
    CHECK(!arcxefb_mode_offered(&bad, 1));

    /* what is not this framebuffer's picture is not taken */
    bad = disp; bad.version = ARCXE_DISPLAY_LINK_VERSION + 1;
    CHECK(arcxefb_display_check(&bad, &geom) != NULL);
    bad = disp; bad.screen.physical += 0x1000;
    CHECK(arcxefb_display_check(&bad, &geom) != NULL);
    bad = disp; bad.screen.rowBytes = 10304;
    CHECK(arcxefb_display_check(&bad, &geom) != NULL);
    bad = disp; bad.screen.scaled = 1;
    CHECK(arcxefb_display_check(&bad, &geom) != NULL);
    bad = disp; bad.screen.modeIndex = 0;
    CHECK(arcxefb_display_check(&bad, &geom) != NULL);
    bad = disp; bad.nmodes = ARCXE_DISPLAY_MAX_MODES + 1;
    CHECK(arcxefb_display_check(&bad, &geom) != NULL);
    bad = disp; bad.edidBytes = 200;
    CHECK(arcxefb_display_check(&bad, &geom) != NULL);
    bad = disp; bad.edidBytes = ARCXE_EDID_MAX + 128;
    CHECK(arcxefb_display_check(&bad, &geom) != NULL);
    /* (a mode of another size than the picture cannot be the one that is lit) */
    for (i = 0; i < disp.nmodes; i++) {
        if (disp.modes[i].width == 1920 && arcxefb_mode_offered(&disp, i)) {
            bad = disp; bad.screen.modeIndex = i + 1;
            CHECK(arcxefb_display_check(&bad, &geom) != NULL);
            break;
        }
    }
    CHECK(i < disp.nmodes);
    geom.foreign = 1;
    CHECK(arcxefb_display_check(&disp, &geom) != NULL);
    geom.foreign = 0;

    /* the second framebuffer adopted nothing: what ArcXe lit on its head 1 is its first picture, if it is whole */
    bad = disp;
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) != NULL);              /* (the first head's is not the second's) */
    bad.head = 1;
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) == NULL && arcxefb_display_check(&bad, &geom) != NULL);
    /* (a third framebuffer's, ArcXeFB 0.9.0: the word for head 2, and only for head 2) */
    bad.head = 2;
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) != NULL &&
          arcxefb_display_check_place(&bad, 2, disp.screen.physical, disp.screen.capacity) == NULL);
    bad.head = 1;
    /* (the memory it was made with, and no other: macOS has had that mapped since WindowServer started) */
    bad.screen.physical += 0x200000;
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) != NULL);
    bad = disp; bad.head = 1;
    CHECK(arcxefb_display_check_place(&bad, 1, 0, disp.screen.capacity) != NULL);
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity + 0x200000) != NULL);
    bad = disp; bad.head = 1; bad.screen.rowBytes = 10304;
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) != NULL);
    bad = disp; bad.head = 1; bad.screen.capacity = 10240ull * 1440 - 1;
    CHECK(arcxefb_display_check_place(&bad, 1, bad.screen.physical, bad.screen.capacity) != NULL);
    bad = disp; bad.head = 1; bad.screen.scaled = 1;
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) != NULL);
    bad = disp; bad.head = 1; bad.screen.modeIndex = 0;
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) != NULL);
    bad = disp; bad.head = 1; bad.screen.width = 1920; bad.screen.rowBytes = 7680; bad.screen.height = 1080;
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) != NULL);              /* (the mode lit is 2560 x 1440) */
    bad = disp; bad.head = 1; bad.edidBytes = 100;
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) != NULL);
    bad = disp; bad.head = 1; bad.version = 1;
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) != NULL);

    /* a monitor plugged in again (ArcXeFB 0.7.0): either framebuffer takes what is lit in the memory it has had,
     * of another size than the picture before too, which the first word's check would not */
    bad = disp;
    CHECK(arcxefb_display_check_place(&bad, 0, disp.screen.physical, disp.screen.capacity) == NULL);
    CHECK(arcxefb_display_check_place(&bad, 1, disp.screen.physical, disp.screen.capacity) != NULL);
    for (i = 0; i < disp.nmodes; i++) {
        if (disp.modes[i].width == 1920 && disp.modes[i].height == 1080 && arcxefb_mode_offered(&disp, i)) {
            bad.screen.modeIndex = i + 1; bad.screen.width = 1920; bad.screen.height = 1080; bad.screen.rowBytes = 7680;
            CHECK(arcxefb_display_check_place(&bad, 0, disp.screen.physical, disp.screen.capacity) == NULL);
            CHECK(arcxefb_display_check(&bad, &geom) != NULL);
            bad.screen.rowBytes = 7744;
            CHECK(arcxefb_display_check_place(&bad, 0, disp.screen.physical, disp.screen.capacity) != NULL);
            bad.screen.rowBytes = 7680; bad.screen.height = 1440;
            CHECK(arcxefb_display_check_place(&bad, 0, disp.screen.physical, disp.screen.capacity) != NULL);
            break;
        }
    }
    CHECK(i < disp.nmodes);
    bad = disp;
    CHECK(arcxefb_display_check_place(&bad, 0, disp.screen.physical + 0x1000, disp.screen.capacity) != NULL);
    CHECK(arcxefb_display_check_place(&bad, 0, disp.screen.physical, disp.screen.capacity - 0x10000) != NULL);
    bad.nmodes = 0;
    CHECK(arcxefb_display_check_place(&bad, 0, disp.screen.physical, disp.screen.capacity) != NULL);
    /* a number the list has not, which the monitor before may have had: only those */
    CHECK(!arcxefb_mode_id_stale(&disp, ids[0]) && !arcxefb_mode_id_stale(&disp, ARCXEFB_MODE_ADOPTED));
    CHECK(!arcxefb_mode_id_stale(&disp, ARCXEFB_MODE_BASE) && !arcxefb_mode_id_stale(&disp, 0xffffffffu));
    CHECK(st.nmodes < ARCXE_DISPLAY_MAX_MODES && arcxefb_mode_id_stale(&disp, ARCXEFB_MODE_BASE + ARCXE_DISPLAY_MAX_MODES));
    CHECK(arcxefb_mode_id_stale(&disp, ARCXEFB_MODE_BASE + st.nmodes + 1));
    CHECK(!arcxefb_mode_id_stale(&disp, ARCXEFB_MODE_BASE + ARCXE_DISPLAY_MAX_MODES + 1));

    /* the EDID, a block at a time from 1, as IODisplay asks for it */
    CHECK(disp.edidBytes == 384 && arcxefb_edid_block(&disp, 1, block) && !memcmp(block, disp_edid, 128));
    CHECK(block[126] == 2 && arcxefb_edid_block(&disp, 3, block) && !memcmp(block, disp_edid + 256, 128));
    CHECK(!arcxefb_edid_block(&disp, 0, block) && !arcxefb_edid_block(&disp, 4, block));
    /* refresh rates as IOKit wants them, and the vertical blank timer's period */
    CHECK(arcxefb_refresh_fixed(60000) == 60u << 16 && arcxefb_refresh_fixed(59940) == 3928227);
    CHECK(arcxefb_frame_ns(60000) == 16666666 && arcxefb_frame_ns(144000) == 6944444 && arcxefb_frame_ns(0) == 16666667);
    CHECK(arcxefb_frame_ns(249999) == 4000016 && arcxefb_frame_ns(5000000) == 16666667);
    disp_down(&xe, os);
}

/* The last byte of an EDID block makes its bytes sum to zero. */
static void disp_edid_sum(u8 *block)
{
    unsigned int i, sum = 0;

    for (i = 0; i < 127; i++)
        sum += block[i];
    block[127] = (u8)(0x100 - (sum & 0xff));
}

/*
 * Hot-plug in the core (ArcXe 0.20.0): the pins and the pulses the card latches, one port read anew with the
 * others and their running pictures left alone, the same monitor told from another, a monitor that is slow to
 * answer, a link the receiver lost, and a monitor that goes, comes back as another, or moves to another port.
 */
static void test_display_hotplug(void)
{
    const u32 A = 1u << XE_PORT_A, B = 1u << XE_PORT_B, D = 1u << XE_PORT_D;
    struct xe_display_request req = { .port = -1 }, req1 = { .port = -1 };
    static u8 other[384], small[128];
    struct xe_display_hpd hpd;
    struct ArcXeHotplugPins pins;
    struct ArcXeDisplayState st;
    struct xe_device xe;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    u64 place = 0, key_b, key_d;
    u32 changes = 77, live0, i, n_full, timeouts, c_off;

    if (!os)
        return;
    /* two other monitors: one that differs in its product number alone, one with a base block and nothing more */
    memcpy(other, disp_edid, sizeof(other));
    other[10] ^= 0x01;
    disp_edid_sum(other);
    memcpy(small, disp_edid, sizeof(small));
    small[11] ^= 0x10;
    small[126] = 0;
    disp_edid_sum(small);

    /* before the engine is up there is nothing to look at */
    CHECK(!xe_display_hpd_look(&xe, &hpd));
    arcxe_core_display_hotplug_look(&xe, &pins);
    CHECK(!hpd.live && !hpd.ctl_ddi && !pins.ready && !pins.live);
    CHECK(xe_display_detect_port(&xe, XE_PORT_B) == -XE_ENODEV && xe_display_link_check(&xe, 0) == -XE_ENODEV);
    CHECK(arcxe_core_display_monitor(&xe, XE_PORT_B, &st) == -XE_ENODEV && !xe_display_monitor_key(&xe, XE_PORT_B));

    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 1);
    live0 = xe.vram_mgr.live;
    /* one look: port B's pin, no pulse, the two control registers with their enables */
    CHECK(xe_display_hpd_look(&xe, &hpd));
    CHECK(hpd.live == B && !hpd.pulse_long && !hpd.pulse_short && hpd.ctl_ddi == 0x8888 && hpd.ctl_tc == 0x8);
    arcxe_core_display_hotplug_look(&xe, &pins);
    CHECK(pins.ready && pins.live == B && !pins.longPulse && !pins.shortPulse && pins.controlDdi == 0x8888);
    CHECK(os->disp.hpd_clears == 0);
    key_b = xe_display_monitor_key(&xe, XE_PORT_B);
    CHECK(key_b && !xe_display_monitor_key(&xe, XE_PORT_D) && !xe_display_monitor_key(&xe, XE_PORT_COUNT));
    CHECK(arcxe_core_display_monitor_key(&xe, XE_PORT_B) == key_b && !arcxe_core_display_heads_lit(&xe));
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && xe_display_check(&xe, 0, 50) == 0);
    CHECK(arcxe_core_display_heads_lit(&xe) == 1);
    /* a card that has dropped off the bus reads all ones: that is no look, and no pin is called low for it */
    os->disp.off_the_bus = true;
    CHECK(!xe_display_hpd_look(&xe, &hpd) && !hpd.live && !hpd.pulse_long);
    arcxe_core_display_hotplug_look(&xe, &pins);
    CHECK(!pins.ready && !pins.live && os->disp.hpd_clears == 0);
    os->disp.off_the_bus = false;
    arcxe_core_display_hotplug_look(&xe, &pins);
    CHECK(pins.ready && pins.live == B);

    /* a second monitor is plugged in while the first shows its picture: its pin comes up, a long pulse is latched */
    os->disp.sink[1].need_vswing = 1;
    mock_display_replug(os, 1, 7, 7, other, sizeof(other));
    xe_display_hpd_look(&xe, &hpd);
    CHECK(hpd.live == (B | D) && hpd.pulse_long == D && !hpd.pulse_short && os->disp.hpd_clears == 1);
    CHECK(mock_peek32(os, 0xc4030) == 0x8888);                  /* (the enables are as they were) */
    xe_display_hpd_look(&xe, &hpd);                             /* (the pulse was the last look's) */
    CHECK(hpd.live == (B | D) && !hpd.pulse_long && os->disp.hpd_clears == 1);
    /* that port alone is read; port B, what is known of it and its running picture are as they were */
    CHECK(!d->ports[XE_PORT_D].dp_sink && arcxe_core_display_detect_port(&xe, XE_PORT_D, &changes) == 1 && changes == 1);
    CHECK(d->ports[XE_PORT_D].dp_sink && d->ports[XE_PORT_D].connected && d->ports[XE_PORT_D].edid_len == 384);
    CHECK(!(mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(7)) && d->ports[XE_PORT_B].changes == 0);
    CHECK(os->disp.pipe[0].pipe_disables == 0 && xe_display_check(&xe, 0, 50) == 0);
    key_d = xe_display_monitor_key(&xe, XE_PORT_D);
    CHECK(key_d && key_d != key_b);
    CHECK(arcxe_core_display_monitor(&xe, XE_PORT_D, &st) == 0 && st.monitorPort == XE_PORT_D && st.nmodes >= 8);
    CHECK(!st.active && !st.modeIndex && !strcmp(st.monitor, "G25H4") && (st.modes[0].flags & ARCXE_MODE_POSSIBLE));
    n_full = st.nmodes;
    /* read again: the same monitor is no change. A port that is none, and one with nothing on it */
    CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_D, &changes) == 1 && changes == 1);
    CHECK(xe_display_detect_port(&xe, XE_PORT_COUNT) == -XE_ENODEV);
    CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_A, &changes) == 0 && changes == 0 && !d->ports[XE_PORT_A].connected);

    /* head 1 lights it, in a place of its own as the kexts have it */
    CHECK(xe_display_place(&xe, 1, 32 * (u64)SZ_1M, &place) == 0);
    req1 = (struct xe_display_request){ .port = XE_PORT_D, .fb_fixed = true, .fb_vram_offset = place,
                                        .fb_capacity = 32 * (u64)SZ_1M };
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && xe_display_check(&xe, 1, 50) == 0 && xe_display_check(&xe, 0, 50) == 0);

    /* a short pulse: the monitor asks to be looked at. Its link stands, and its interrupt vector is acknowledged */
    mock_display_pulse(os, 1, false);
    xe_display_hpd_look(&xe, &hpd);
    CHECK(hpd.pulse_short == D && !hpd.pulse_long && hpd.live == (B | D));
    CHECK(os->disp.sink[1].dpcd[0x201] && xe_display_link_check(&xe, 1) == 0 && !os->disp.sink[1].dpcd[0x201]);
    CHECK(arcxe_core_display_link_check(&xe, 0) == 0 && xe_display_link_check(&xe, 2) == -XE_ENODEV);
    /* the receiver has lost the link: it says so, and the mode set again trains it anew, pipe A running throughout */
    os->disp.sink[1].lose_link = true;
    mock_display_pulse(os, 1, false);
    xe_display_hpd_look(&xe, &hpd);
    CHECK(hpd.pulse_short == D && xe_display_link_check(&xe, 1) == -XE_EIO && xe_display_check(&xe, 1, 20) == -XE_EIO);
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && xe_display_link_check(&xe, 1) == 0 && xe_display_check(&xe, 1, 50) == 0);
    CHECK(d->head[1].fb.vram_offset == place && os->disp.pipe[0].pipe_disables == 0 && xe_display_check(&xe, 0, 50) == 0);

    /* a long pulse with the pin still up (the monitor wants to be read anew): the same monitor, no change, and the
     * lit port's AUX channel keeps its power over the reading */
    mock_display_pulse(os, 1, true);
    xe_display_hpd_look(&xe, &hpd);
    CHECK(hpd.pulse_long == D && hpd.live == (B | D));
    CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_D, &changes) == 1 && changes == 1);
    CHECK(xe_display_monitor_key(&xe, XE_PORT_D) == key_d && (mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(7)));
    CHECK(xe_display_check(&xe, 1, 50) == 0 && os->disp.pipe[1].pipe_disables == 1);

    /* a monitor that is plugged in and does not answer (it is waking): what was known is kept, three looks long */
    os->disp.sink[1].deaf = true;
    for (i = 0; i < 3; i++)
        CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_D, &changes) == -XE_EAGAIN && changes == 1);
    CHECK(d->ports[XE_PORT_D].dp_sink && d->ports[XE_PORT_D].info.nmodes && xe_display_monitor_key(&xe, XE_PORT_D) == key_d);
    /* ... it answers in time: nothing has happened */
    os->disp.sink[1].deaf = false;
    CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_D, &changes) == 1 && changes == 1 && !d->ports[XE_PORT_D].silent);
    /* ... or it never does: at the fourth look it is taken for gone, though its pin is up and its head still lit */
    os->disp.sink[1].deaf = true;
    for (i = 0; i < 3; i++)
        CHECK(xe_display_detect_port(&xe, XE_PORT_D) == -XE_EAGAIN);
    CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_D, &changes) == 0 && changes == 2 && !d->ports[XE_PORT_D].dp_sink);
    CHECK(!xe_display_monitor_key(&xe, XE_PORT_D) && d->ports[XE_PORT_D].connected && d->head[1].active);
    os->disp.sink[1].deaf = false;
    CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_D, &changes) == 1 && changes == 3);
    CHECK(xe_display_monitor_key(&xe, XE_PORT_D) == key_d && xe_display_check(&xe, 1, 50) == 0);

    /* the second monitor's cable is pulled */
    mock_display_unplug(os, 1);
    xe_display_hpd_look(&xe, &hpd);
    CHECK(hpd.live == B && hpd.pulse_long == D);
    CHECK(xe_display_link_check(&xe, 1) == -XE_ENODEV);         /* (nobody answers) */
    CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_D, &changes) == 0 && changes == 4 && !d->ports[XE_PORT_D].connected);
    CHECK(!xe_display_monitor_key(&xe, XE_PORT_D) && d->head[1].active);
    /* its head goes dark: nothing is asked of a monitor that is not there, and pipe A runs on */
    timeouts = os->disp.aux_timeouts;
    xe_display_head_off(&xe, 1);
    CHECK(os->disp.aux_timeouts == timeouts && !d->head[1].active && !(mock_peek32(os, 0x72008) >> 31));
    CHECK(!(mock_peek32(os, 0x64700) >> 31) && !(mock_peek32(os, 0x45404) & XD_PWR_WELL_REQ(7)));
    CHECK(!(xe_os_read32(os, 0x44300) & (1u << 30)) && !(mock_peek32(os, 0x45444) & XD_PWR_WELL_REQ(7)));
    CHECK(xe_display_check(&xe, 0, 50) == 0 && os->disp.pipe[0].pipe_disables == 0);
    CHECK(d->head[1].place_offset == place && xe.vram_mgr.live == live0 + 2);

    /* another monitor into the same port: read, another number, fewer modes; lit in the same place */
    os->disp.sink[1].need_vswing = 1;
    mock_display_replug(os, 1, 7, 7, small, sizeof(small));
    xe_display_hpd_look(&xe, &hpd);
    CHECK(hpd.live == (B | D) && hpd.pulse_long == D);
    CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_D, &changes) == 1 && changes == 5 && d->ports[XE_PORT_D].edid_len == 128);
    CHECK(xe_display_monitor_key(&xe, XE_PORT_D) && xe_display_monitor_key(&xe, XE_PORT_D) != key_d);
    CHECK(xe_display_monitor_key(&xe, XE_PORT_D) != key_b);
    CHECK(arcxe_core_display_monitor(&xe, XE_PORT_D, &st) == 0 && st.nmodes >= 1 && st.nmodes < n_full);
    CHECK(xe_display_modeset(&xe, 1, &req1) == 0 && d->head[1].fb.vram_offset == place && xe_display_check(&xe, 1, 50) == 0);
    CHECK(os->disp.pipe[0].pipe_disables == 0 && xe.vram_mgr.live == live0 + 2);

    /* the first monitor's cable is pulled while the second shows its picture, and goes into port A */
    c_off = os->disp.pipe[1].pipe_disables;
    mock_display_unplug(os, 0);
    xe_display_hpd_look(&xe, &hpd);
    CHECK(hpd.live == D && hpd.pulse_long == B);
    CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_B, &changes) == 0 && changes == 1 && !xe_display_monitor_key(&xe, XE_PORT_B));
    xe_display_head_off(&xe, 0);
    CHECK(!d->head[0].active && d->head[1].active && xe_display_check(&xe, 1, 50) == 0 && os->disp.pipe[1].plane_on);
    os->disp.sink[0].need_vswing = 1;
    mock_display_replug(os, 0, 0, 0, disp_edid, sizeof(disp_edid));        /* port A: DDI 0, AUX channel 0 */
    xe_display_hpd_look(&xe, &hpd);
    CHECK(hpd.live == (A | D) && hpd.pulse_long == A);
    CHECK(arcxe_core_display_detect_port(&xe, XE_PORT_A, &changes) == 1 && changes == 1);
    CHECK(xe_display_monitor_key(&xe, XE_PORT_A) == key_b);     /* (the same monitor, wherever it is plugged in) */
    req.port = XE_PORT_A;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].port == XE_PORT_A && xe_display_check(&xe, 0, 50) == 0);
    CHECK(xe_display_check(&xe, 1, 50) == 0 && os->disp.pipe[1].pipe_disables == c_off && (mock_peek32(os, 0x64000) >> 31));
    CHECK(arcxe_core_display_heads_lit(&xe) == 3);
    disp_down(&xe, os);
}

/* What a look at the pins means for the heads (arcxe_hotplug.h), with no card at all. */
static void test_hotplug_decide(void)
{
    const u32 A = 1u << 0, B = 1u << 1, D = 1u << 3;
    struct arcxe_hotplug_head heads[ARCXE_HOTPLUG_HEADS];
    struct arcxe_hotplug_step step;
    struct arcxe_hotplug s;
    unsigned int i;

    memset(&s, 0, sizeof(s));
    memset(heads, 0, sizeof(heads));        /* (a third head, 0.23.0: not usable unless a test says so) */
    /* two heads that show the monitors on B and D, both pins up: nothing, look after look */
    heads[0] = (struct arcxe_hotplug_head){ .usable = 1, .lit = 1, .port = 1 };
    heads[1] = (struct arcxe_hotplug_head){ .usable = 1, .lit = 1, .port = 3 };
    arcxe_hotplug_lit(&s, 0, 1);
    arcxe_hotplug_lit(&s, 1, 3);
    for (i = 0; i < 10; i++) {
        arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
        CHECK(!step.todo[0] && !step.todo[1]);
    }
    CHECK(s.looks == 10 && !s.gone && !s.come && !s.read && !s.link);
    /* D's pin low for less than a second of looks: not yet. Then: gone, and only the head that showed it */
    for (i = 1; i < ARCXE_HOTPLUG_GONE_LOOKS; i++) {
        arcxe_hotplug_decide(&s, B, i == 1 ? D : 0, 0, heads, 0, &step);
        CHECK(!step.todo[0] && !step.todo[1]);
    }
    arcxe_hotplug_decide(&s, B, 0, 0, heads, 0, &step);
    CHECK(!step.todo[0] && step.todo[1] == ARCXE_HOTPLUG_GONE && s.gone == 1);
    heads[1].lit = 0;
    for (i = 0; i < 5; i++) {
        arcxe_hotplug_decide(&s, B, 0, 0, heads, 0, &step);
        CHECK(!step.todo[0] && !step.todo[1]);
    }
    /* plugged in again: after two looks with the pin up the head that shows nothing lights it */
    arcxe_hotplug_decide(&s, B | D, D, 0, heads, 0, &step);
    CHECK(!step.todo[0] && !step.todo[1]);
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
    CHECK(!step.todo[0] && step.todo[1] == ARCXE_HOTPLUG_COME && step.port[1] == 3 && s.come == 1);
    heads[1].lit = 1;
    arcxe_hotplug_lit(&s, 1, 3);
    /* the pin away for a look, or for three, and back: read anew, not gone */
    arcxe_hotplug_decide(&s, B, 0, 0, heads, 0, &step);
    CHECK(!step.todo[1]);
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_READ && !step.todo[0] && s.gone == 1);
    for (i = 1; i < ARCXE_HOTPLUG_GONE_LOOKS; i++) {
        arcxe_hotplug_decide(&s, B, 0, 0, heads, 0, &step);
        CHECK(!step.todo[1]);
    }
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_READ && s.gone == 1);
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
    CHECK(!step.todo[1]);
    /* a long pulse latched with the pin up: read. A short one: the link. Both: read */
    arcxe_hotplug_decide(&s, B | D, D, 0, heads, 0, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_READ && !step.todo[0]);
    arcxe_hotplug_decide(&s, B | D, 0, D, heads, 0, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_LINK && !step.todo[0]);
    arcxe_hotplug_decide(&s, B | D, B | D, B | D, heads, 0, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_READ && step.todo[0] == ARCXE_HOTPLUG_READ);
    /* a pulse on a port no head shows is nobody's */
    arcxe_hotplug_decide(&s, B | D, A, A, heads, 0, &step);
    CHECK(!step.todo[0] && !step.todo[1]);
    /* a monitor that did not answer is read again at the next look, once */
    arcxe_hotplug_read_again(&s, 1);
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_READ);
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
    CHECK(!step.todo[1]);
    /* a head that is not usable is never touched, whatever its port's pin does */
    heads[1].usable = 0;
    for (i = 0; i < 2 * ARCXE_HOTPLUG_GONE_LOOKS; i++) {
        arcxe_hotplug_decide(&s, i < ARCXE_HOTPLUG_GONE_LOOKS ? B : B | D, D, D, heads, 0, &step);
        CHECK(!step.todo[0] && !step.todo[1]);
    }
    /* ... and its port is not another head's to take: the first head, dark, is not sent to the monitor it shows */
    heads[0].lit = 0;
    for (i = 0; i < 3; i++) {
        arcxe_hotplug_decide(&s, D, 0, 0, heads, 1, &step);
        CHECK(!step.todo[0] && !step.todo[1]);
    }
    heads[0].lit = 1;
    heads[1].usable = 1;
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
    CHECK(!step.todo[0] && !step.todo[1]);
    /* a look by hand: one is enough, for going and for coming */
    arcxe_hotplug_decide(&s, B, 0, 0, heads, 1, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_GONE);
    heads[1].lit = 0;
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 1, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_COME && step.port[1] == 3);
    heads[1].lit = 1;
    arcxe_hotplug_lit(&s, 1, 3);
    /* a pin held low by hand: gone though it is up, and not back before it is let go */
    arcxe_hotplug_hold(&s, 3);
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 1, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_GONE && s.held == D);
    heads[1].lit = 0;
    for (i = 0; i < 4; i++) {
        arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
        CHECK(!step.todo[0] && !step.todo[1]);
    }
    arcxe_hotplug_release(&s);
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 1, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_COME && step.port[1] == 3 && !s.held);
    heads[1].lit = 1;
    arcxe_hotplug_lit(&s, 1, 3);

    /* both unplugged; the second head's monitor comes back first: to the second head (the display it was) */
    for (i = 0; i < ARCXE_HOTPLUG_GONE_LOOKS; i++)
        arcxe_hotplug_decide(&s, 0, i ? 0 : B | D, 0, heads, 0, &step);
    CHECK(step.todo[0] == ARCXE_HOTPLUG_GONE && step.todo[1] == ARCXE_HOTPLUG_GONE);
    heads[0].lit = heads[1].lit = 0;
    arcxe_hotplug_decide(&s, D, D, 0, heads, 0, &step);
    arcxe_hotplug_decide(&s, D, 0, 0, heads, 0, &step);
    CHECK(!step.todo[0] && step.todo[1] == ARCXE_HOTPLUG_COME && step.port[1] == 3);
    heads[1].lit = 1;
    arcxe_hotplug_lit(&s, 1, 3);
    /* a monitor on a port that was nobody's: the head that shows nothing takes it */
    arcxe_hotplug_decide(&s, D | A, A, 0, heads, 0, &step);
    arcxe_hotplug_decide(&s, D | A, 0, 0, heads, 0, &step);
    CHECK(step.todo[0] == ARCXE_HOTPLUG_COME && step.port[0] == 0 && !step.todo[1]);
    /* it could not be lit: not tried again for a while, then again; twice as long after the next failure */
    arcxe_hotplug_failed(&s, 0);
    for (i = 1; i < ARCXE_HOTPLUG_RETRY_LOOKS; i++) {
        arcxe_hotplug_decide(&s, D | A, 0, 0, heads, 0, &step);
        CHECK(!step.todo[0] && !step.todo[1]);
    }
    arcxe_hotplug_decide(&s, D | A, 0, 0, heads, 0, &step);
    CHECK(step.todo[0] == ARCXE_HOTPLUG_COME && step.port[0] == 0);
    arcxe_hotplug_failed(&s, 0);
    for (i = 1; i < 2 * ARCXE_HOTPLUG_RETRY_LOOKS; i++) {
        arcxe_hotplug_decide(&s, D | A, 0, 0, heads, 0, &step);
        CHECK(!step.todo[0]);
    }
    arcxe_hotplug_decide(&s, D | A, 0, 0, heads, 0, &step);
    CHECK(step.todo[0] == ARCXE_HOTPLUG_COME);
    for (i = 0; i < 12; i++)
        arcxe_hotplug_failed(&s, 0);
    CHECK(s.wait[0] == ARCXE_HOTPLUG_RETRY_MOST * ARCXE_HOTPLUG_RETRY_LOOKS);
    /* a look by hand does not wait that out (nobody counts looks for it); the timer's looks do */
    arcxe_hotplug_decide(&s, D | A, 0, 0, heads, 0, &step);
    CHECK(!step.todo[0]);
    arcxe_hotplug_decide(&s, D | A, 0, 0, heads, 1, &step);
    CHECK(step.todo[0] == ARCXE_HOTPLUG_COME && step.port[0] == 0);
    arcxe_hotplug_failed(&s, 0);
    /* its pin down in between: what comes then is tried at once */
    arcxe_hotplug_decide(&s, D, 0, 0, heads, 0, &step);
    CHECK(!step.todo[0] && !s.wait[0]);
    arcxe_hotplug_decide(&s, D | A, 0, 0, heads, 0, &step);
    arcxe_hotplug_decide(&s, D | A, 0, 0, heads, 0, &step);
    CHECK(step.todo[0] == ARCXE_HOTPLUG_COME && step.port[0] == 0);

    /* two heads that show nothing and never did, two monitors: the lower port to the first head */
    memset(&s, 0, sizeof(s));
    heads[0] = (struct arcxe_hotplug_head){ .usable = 1 };
    heads[1] = (struct arcxe_hotplug_head){ .usable = 1 };
    arcxe_hotplug_decide(&s, A | B, 0, 0, heads, 0, &step);
    CHECK(!step.todo[0] && !step.todo[1]);
    arcxe_hotplug_decide(&s, A | B, 0, 0, heads, 0, &step);
    CHECK(step.todo[0] == ARCXE_HOTPLUG_COME && step.port[0] == 0 && step.todo[1] == ARCXE_HOTPLUG_COME && step.port[1] == 1);
    /* ... and each to the port it showed last, when both of those have a monitor again */
    memset(&s, 0, sizeof(s));
    arcxe_hotplug_lit(&s, 0, 3);
    arcxe_hotplug_lit(&s, 1, 1);
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 1, &step);
    CHECK(step.todo[0] == ARCXE_HOTPLUG_COME && step.port[0] == 3 && step.todo[1] == ARCXE_HOTPLUG_COME && step.port[1] == 1);
    /* one monitor for two heads: one head has it */
    arcxe_hotplug_decide(&s, A, 0, 0, heads, 1, &step);
    CHECK(step.todo[0] == ARCXE_HOTPLUG_COME && step.port[0] == 0 && !step.todo[1]);

    /* the last display macOS has: the one head that shows a monitor it knows, whichever that is */
    heads[0] = (struct arcxe_hotplug_head){ .usable = 1, .lit = 1, .port = 1 };
    heads[1] = (struct arcxe_hotplug_head){ .usable = 1, .lit = 1, .port = 3 };
    CHECK(!arcxe_hotplug_is_last(heads, 0) && !arcxe_hotplug_is_last(heads, 1));
    heads[1].lit = 0;
    CHECK(arcxe_hotplug_is_last(heads, 0) && !arcxe_hotplug_is_last(heads, 1));
    heads[1] = (struct arcxe_hotplug_head){ .usable = 0, .lit = 1, .port = 3 };     /* (lit by hand: not macOS's) */
    CHECK(arcxe_hotplug_is_last(heads, 0));
    heads[0].lit = 0;
    CHECK(arcxe_hotplug_is_last(heads, 0) && arcxe_hotplug_is_last(heads, 1));
    heads[0] = (struct arcxe_hotplug_head){ .usable = 1 };
    heads[1] = (struct arcxe_hotplug_head){ .usable = 1 };

    /* a link is trained anew three times, then left alone until the monitor has been quiet for a while */
    memset(&s, 0, sizeof(s));
    CHECK(arcxe_hotplug_may_relight(&s, 1) && arcxe_hotplug_may_relight(&s, 1) && arcxe_hotplug_may_relight(&s, 1));
    CHECK(!s.refused[1] && !arcxe_hotplug_may_relight(&s, 1) && s.refused[1] && arcxe_hotplug_may_relight(&s, 0));
    heads[0] = (struct arcxe_hotplug_head){ .usable = 1, .lit = 1, .port = 1 };
    heads[1] = (struct arcxe_hotplug_head){ .usable = 1, .lit = 1, .port = 3 };
    for (i = 1; i < ARCXE_HOTPLUG_RELIGHT_LOOKS; i++) {
        arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
        CHECK(!step.todo[0] && !step.todo[1]);
    }
    CHECK(!arcxe_hotplug_may_relight(&s, 1));
    /* ... and when that is forgotten, the head whose link was left lost is read again by itself, once */
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
    CHECK(step.todo[1] == ARCXE_HOTPLUG_READ && !step.todo[0] && !s.refused[1] && !s.burst[1]);
    arcxe_hotplug_decide(&s, B | D, 0, 0, heads, 0, &step);
    CHECK(!step.todo[1] && arcxe_hotplug_may_relight(&s, 1));
    /* what is no head and no port is nobody's */
    arcxe_hotplug_lit(&s, 5, 0);
    arcxe_hotplug_lit(&s, 0, 9);
    arcxe_hotplug_failed(&s, 9);
    arcxe_hotplug_hold(&s, 9);
    arcxe_hotplug_read_again(&s, 7);
    CHECK(!arcxe_hotplug_may_relight(&s, 9) && !s.held);
    heads[0] = (struct arcxe_hotplug_head){ .usable = 1, .lit = 1, .port = 9 };
    heads[1] = (struct arcxe_hotplug_head){ .usable = 0, .lit = 1, .port = 9 };
    arcxe_hotplug_decide(&s, 0, ~0u, ~0u, heads, 1, &step);
    CHECK(!step.todo[0] && !step.todo[1]);

    /* three heads (0.23.0): two that show nothing, monitors on C (an HDMI port: late) and D. DisplayPort first, as at
     * boot: the first free head takes D, the next C; and a head comes to a late port when nothing else is free */
    {
        const u32 C = 1u << 2;

        memset(&s, 0, sizeof(s));
        s.late = C;
        heads[0] = (struct arcxe_hotplug_head){ .usable = 1, .lit = 1, .port = 1 };
        heads[1] = (struct arcxe_hotplug_head){ .usable = 1, .lit = 0, .port = 0 };
        heads[2] = (struct arcxe_hotplug_head){ .usable = 1, .lit = 0, .port = 0 };
        arcxe_hotplug_decide(&s, B | C | D, 0, 0, heads, 1, &step);
        CHECK(step.todo[1] == ARCXE_HOTPLUG_COME && step.port[1] == 3 && step.todo[2] == ARCXE_HOTPLUG_COME && step.port[2] == 2);
        CHECK(!step.todo[0]);
        heads[2].usable = 0;
        arcxe_hotplug_decide(&s, B | C, 0, 0, heads, 1, &step);
        CHECK(step.todo[1] == ARCXE_HOTPLUG_COME && step.port[1] == 2);
        /* ... a head's own last port first, even a late one */
        arcxe_hotplug_lit(&s, 1, 2);
        arcxe_hotplug_decide(&s, B | C | D, 0, 0, heads, 1, &step);
        CHECK(step.todo[1] == ARCXE_HOTPLUG_COME && step.port[1] == 2);
    }
}

static struct {
    u32 calls, vbl, flip, hpd;
} g_test_disp_irq;

static void test_disp_irq_cb(void *ctx, u32 vblank_heads, u32 flip_heads, bool hpd)
{
    (void)ctx;
    g_test_disp_irq.calls++;
    g_test_disp_irq.vbl |= vblank_heads;
    g_test_disp_irq.flip |= flip_heads;
    if (hpd)
        g_test_disp_irq.hpd++;
}

/* Wave 1: display sleep/wake, display IRQs (VBlank/Flip/HPD), Tile4 scanout & 10-bit plane format. */
static void test_display_sleep_irq_tile4(void)
{
    struct xe_display_request req = { .port = -1 };
    struct xe_display_resume saved[XE_DISPLAY_HEADS];
    struct xe_device xe;
    struct xe_bo *bo = NULL;
    u8 vbt[DISP_VBT_MAX];
    struct xe_os *os = disp_up(&xe, vbt, true, true);
    struct xe_display *d = &xe.display;
    u32 pipe_ctl, stride, w, h;
    int slot;

    if (!os)
        return;
    memset(&g_test_disp_irq, 0, sizeof(g_test_disp_irq));
    CHECK(xe_display_init(&xe) == 0 && xe_display_detect(&xe) == 1);
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].active);

    /* Display IRQ enable & handling: VBlank + Flip-Done + HPD, no foreign count, no storm. */
    d->irq_cb = test_disp_irq_cb;
    d->irq_ctx = NULL;
    xe_display_irq_reset(&xe);
    CHECK(!d->irq_enabled && !d->irq_hpd_pending);
    xe_display_irq_postinstall(&xe);
    CHECK(d->irq_enabled && (mock_peek32(os, XD_GEN11_DISPLAY_INT_CTL) & XD_GEN11_DISPLAY_IRQ_ENABLE));
    CHECK((mock_peek32(os, XD_GEN8_DE_PIPE_IER(0)) & (XD_GEN8_PIPE_VBLANK | XD_GEN9_PIPE_PLANE1_FLIP_DONE)) ==
          (XD_GEN8_PIPE_VBLANK | XD_GEN9_PIPE_PLANE1_FLIP_DONE));
    CHECK((mock_peek32(os, XD_GEN8_DE_PIPE_IMR(0)) & (XD_GEN8_PIPE_VBLANK | XD_GEN9_PIPE_PLANE1_FLIP_DONE)) == 0);
    mock_poke32(os, XD_GEN11_DISPLAY_INT_CTL,
                XD_GEN11_DISPLAY_IRQ_ENABLE | XD_GEN8_DE_PIPE_IRQ(0) | XD_GEN8_DE_PCH_IRQ);
    mock_poke32(os, XD_GEN8_DE_PIPE_IIR(0), XD_GEN8_PIPE_VBLANK | XD_GEN9_PIPE_PLANE1_FLIP_DONE);
    mock_poke32(os, XD_SDEIIR, XD_SDE_DDI_HOTPLUG(1));
    CHECK(xe_display_irq_handle(&xe));
    CHECK(d->irq_vblank[0] == 1 && d->irq_flip[0] == 1 && d->irq_hpd == 1);
    CHECK(g_test_disp_irq.calls == 1 && g_test_disp_irq.vbl == 1 && g_test_disp_irq.flip == 1 &&
          g_test_disp_irq.hpd == 1);
    CHECK(!xe.irq.foreign && !xe.irq.storm);

    /* Display sleep -> system suspend -> system resume (DarkWake stays dark) -> display wake. */
    {
        u32 lit = 0;

        CHECK(xe_display_head_power(&xe, 0, false) == 0);
        CHECK(d->head[0].asleep && !d->head[0].active && d->head[0].sleep_saved.lit);
        xe_display_suspend(&xe, saved);
        CHECK(saved[0].lit && saved[0].was_asleep && saved[0].req.port == d->head[0].sleep_saved.req.port);
        CHECK(xe_display_resume(&xe, saved, &lit) == 0);
        CHECK((lit & 1u) == 0 && !d->head[0].active && d->head[0].asleep && d->head[0].sleep_saved.lit);
        CHECK(xe_display_head_power(&xe, 0, true) == 0);
        CHECK(!d->head[0].asleep && d->head[0].active);

        /* Awake -> system suspend -> system resume (relights and clears asleep). */
        xe_display_suspend(&xe, saved);
        CHECK(saved[0].lit && !saved[0].was_asleep);
        CHECK(xe_display_resume(&xe, saved, &lit) == 0);
        CHECK((lit & 1u) == 1u && d->head[0].active && !d->head[0].asleep);
    }

    /* Tile4 scanout pin alignment & PLANE_CTL/PLANE_STRIDE programming; unflip restores linear. */
    w = d->head[0].fb.width;
    h = d->head[0].fb.height;
    stride = (w * 4u + 127u) & ~127u;
    CHECK(xe_bo_create(&xe, ALIGN((u64)stride * h, (u64)SZ_64K), XE_BO_FLAG_VRAM, &bo) == 0 && bo != NULL);
    if (bo) {
        CHECK(xe_display_scanout_pin_tiled(&xe, bo, 0, w, h, w * 4u + 64u, 1) == -XE_EINVAL);
        slot = xe_display_scanout_pin_tiled(&xe, bo, 0, w, h, stride, 1);
        CHECK(slot >= 0);
        if (slot >= 0) {
            CHECK(xe_display_flip(&xe, 0, (u32)slot) == 0);
            CHECK(d->head[0].flip_tiled);
            pipe_ctl = mock_peek32(os, XD_PLANE_CTL(0));
            CHECK((pipe_ctl & XD_PLANE_CTL_TILED_MASK) == XD_PLANE_CTL_TILED_4);
            CHECK(mock_peek32(os, XD_PLANE_STRIDE(0)) == stride / 128u);
            xe_display_unflip(&xe, 0, false);
            CHECK(!d->head[0].flip_tiled);
            pipe_ctl = mock_peek32(os, XD_PLANE_CTL(0));
            CHECK((pipe_ctl & XD_PLANE_CTL_TILED_MASK) == XD_PLANE_CTL_TILED_LINEAR);
            xe_display_scanout_unpin(&xe, (u32)slot);
        }
        xe_bo_put(&xe, bo);
    }

    /* 10-bit link modeset keeps XRGB_8888 plane format by default, and selects XRGB_2101010 when fb_10bit is set. */
    req = (struct xe_display_request){ .port = -1, .bpc = 10 };
    CHECK(xe_display_modeset(&xe, 0, &req) == 0 && d->head[0].bpc == 10);
    CHECK((mock_peek32(os, XD_PLANE_CTL(0)) & XD_PLANE_CTL_FORMAT_MASK) == XD_PLANE_CTL_FORMAT_XRGB_8888);
    CHECK((mock_peek32(os, XD_PIPE_MISC(0)) & XD_PIPE_MISC_BPC_10) == XD_PIPE_MISC_BPC_10);
    d->head[0].fb_10bit = true;
    CHECK(xe_display_modeset(&xe, 0, &req) == 0);
    CHECK((mock_peek32(os, XD_PLANE_CTL(0)) & XD_PLANE_CTL_FORMAT_MASK) == XD_PLANE_CTL_FORMAT_XRGB_2101010);
    d->head[0].fb_10bit = false;

    d->irq_cb = NULL;
    disp_down(&xe, os);
}

#endif
