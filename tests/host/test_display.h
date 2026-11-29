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
    os->disp.need_vswing = 1;                   /* what this monitor asked the card for under Linux */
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
           mock_peek32(os, 0x45444) == 0 && !os->disp.plane_on;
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
    CHECK(xe_display_modeset(&xe, &req) == -XE_ENODEV);         /* nothing is up yet */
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

    CHECK(xe_display_modeset(&xe, &req) == 0);
    CHECK(d->active && d->port == XE_PORT_B && d->bpc == 10 && d->mode.clock == 241700);
    CHECK(d->link.rate == 270000 && d->link.lanes == 4 && d->link.trained && d->link.pattern == 4);
    CHECK(d->link.vswing[0] == 1 && d->link.preemph[0] == 0 && d->link.cr_tries == 2 && d->link.eq_tries == 1);
    CHECK(d->cdclk == 204000 && !d->scaled);
    for (i = 0; i < sizeof(linux_regs) / sizeof(linux_regs[0]); i++) {
        const u32 v = xe_os_read32(os, linux_regs[i].reg);

        if ((v & linux_regs[i].mask) != (linux_regs[i].want & linux_regs[i].mask))
            printf("    %s (%#x) is %#010x; Linux left %#010x on the card\n", linux_regs[i].name, linux_regs[i].reg,
                   v, linux_regs[i].want);
        CHECK((v & linux_regs[i].mask) == (linux_regs[i].want & linux_regs[i].mask));
    }
    /* the framebuffer: video memory the CPU reaches, behind the plane's GTT address, every page of it */
    CHECK(d->fb.width == 2560 && d->fb.height == 1440 && d->fb.stride == 10240 && d->fb.bytes >= 10240ull * 1440);
    CHECK(d->fb.vram_offset + d->fb.bytes <= xe.vram.cpu_visible && xe.vram_mgr.live == live0 + 1);
    CHECK(mock_peek32(os, 0x7019c) == d->fb.ggtt && os->disp.plane_on && os->disp.scan_vram == d->fb.vram_offset);
    pages = (u32)(d->fb.bytes >> 12);
    CHECK((mock_peek_pte(os, d->fb.ggtt + ((u64)(pages - 1) << 12)) & ~0xfffull) == d->fb.vram_offset + ((u64)(pages - 1) << 12));
    CHECK(mock_peek32(os, 0x7027c) == ((2015u << 16) | 0) && mock_peek32(os, 0x7017c) == ((2047u << 16) | 2016));
    /* it runs: sixty frames a second, no underrun, and the monitor says it has the stream */
    f0 = xe_os_read32(os, 0x70040);
    xe_os_usleep(1000000);
    f1 = xe_os_read32(os, 0x70040);
    CHECK(f1 - f0 >= 59 && f1 - f0 <= 61);
    CHECK(xe_display_check(&xe, 100) == 0);
    CHECK(os->disp.pipe_enables == 1 && os->disp.plane_arms == 1 && os->disp.aux_timeouts == 0);
    CHECK(d->modesets == 1 && d->modeset_failures == 0 && d->train_failures == 0);

    /* the same again at 8 bits a colour: a full mode set, the old framebuffer given back */
    req.bpc = 0;
    CHECK(xe_display_modeset(&xe, &req) == 0);
    CHECK(d->bpc == 8 && xe.vram_mgr.live == live0 + 1 && os->disp.pipe_enables == 2 && os->disp.pipe_disables == 1);
    CHECK(xe_os_read32(os, 0x60400) == 0x92010006 && xe_os_read32(os, 0x60410) == 0x21);
    CHECK(xe_os_read32(os, 0x60030) == (0x7e000000u | 5632018) && (xe_os_read32(os, 0x70030) & 0x1e0) == 0x100);
    CHECK(xe_display_check(&xe, 100) == 0);

    /* off: every enable gone in the registers, the memory and the addresses given back */
    xe_display_disable(&xe);
    CHECK(!d->active && disp_all_dark(os) && xe.vram_mgr.live == live0 && d->fb.bytes == 0);
    CHECK(mock_peek_pte(os, d->ggtt_base) == 0 && d->ggtt_bytes == (64u << 20));
    CHECK(xe_display_check(&xe, 10) == -XE_ENODEV);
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
    CHECK(xe_display_modeset(&xe, &req) == 0);
    CHECK(d->mode.clock == 580080 && d->link.rate == 540000 && d->link.lanes == 4 && d->cdclk == 326400);
    CHECK(mock_peek32(os, 0x169004) == 0xab000000 && mock_peek32(os, 0x46008) == 0x8f00aaaa);
    f0 = xe_os_read32(os, 0x70040);
    xe_os_usleep(1000000);
    f1 = xe_os_read32(os, 0x70040);
    CHECK(f1 - f0 >= 143 && f1 - f0 <= 145 && xe_display_check(&xe, 50) == 0);
    /* 250 Hz: only HBR3 carries it */
    req.refresh_hz = 250;
    CHECK(xe_display_modeset(&xe, &req) == 0);
    CHECK(d->mode.clock == 985570 && d->link.rate == 810000 && d->link.lanes == 4 && d->cdclk == 530400);
    CHECK(mock_peek32(os, 0x169000) == 0x088226fe && mock_peek32(os, 0x16901c) == 0x2124);
    CHECK(xe_display_check(&xe, 50) == 0);
    /* ... and at 30 bits not even that: refused before anything is touched, the picture stays */
    req.bpc = 10;
    CHECK(xe_display_modeset(&xe, &req) == -XE_EINVAL && d->active && d->mode.clock == 985570);
    req.bpc = 0;
    /* 1080p on two lanes when the request allows no more: 148.5 MHz x 24 on 2 x 270000 */
    req.width = 1920; req.height = 1080; req.refresh_hz = 60; req.max_lanes = 2;
    CHECK(xe_display_modeset(&xe, &req) == 0);
    CHECK(d->link.rate == 270000 && d->link.lanes == 2 && mock_peek32(os, 0x64100) == 0x80010002);
    CHECK((mock_peek32(os, 0x60400) & 0xe) == 0x2 && xe_display_check(&xe, 50) == 0);
    req.max_lanes = 0;
    /* a mode it does not list, a port with nothing on it */
    req.width = 3840; req.height = 2160; req.refresh_hz = 0;
    CHECK(xe_display_modeset(&xe, &req) == -XE_EINVAL && d->active && d->mode.hdisplay == 1920);
    req.port = XE_PORT_A; req.width = req.height = 0;
    CHECK(xe_display_modeset(&xe, &req) == -XE_ENODEV && d->active);
    req.port = -1;

    /* a framebuffer of another size (the virtual machine's desktop is 2560 x 1600): the pipe's scaler fits it */
    req.fb_width = 2560; req.fb_height = 1600;
    CHECK(xe_display_modeset(&xe, &req) == 0);
    CHECK(d->scaled && d->mode.vdisplay == 1440 && d->fb.height == 1600 && d->fb.stride == 10240);
    CHECK(mock_peek32(os, 0x6001c) == ((2559u << 16) | 1599) && mock_peek32(os, 0x70190) == ((1599u << 16) | 2559));
    /* its shape kept: 2304 x 1440 in the middle of 2560 x 1440 */
    CHECK(mock_peek32(os, 0x68180) == 0x80000000 && mock_peek32(os, 0x68174) == ((2304u << 16) | 1440));
    CHECK(mock_peek32(os, 0x68170) == (128u << 16) && (mock_peek32(os, 0x68188) & 1) == 1);
    CHECK(mock_peek32(os, 0x6000c) == 0x05c8059f && xe_display_check(&xe, 50) == 0);
    /* a smaller one is enlarged the same way: 1280 x 1024 becomes 1800 x 1440 */
    req.fb_width = 1280; req.fb_height = 1024;
    CHECK(xe_display_modeset(&xe, &req) == 0 && d->scaled && mock_peek32(os, 0x68174) == ((1800u << 16) | 1440));
    CHECK(mock_peek32(os, 0x68170) == (380u << 16) && (mock_peek32(os, 0x68188) & 1) == 0);
    CHECK(d->cdclk == 204000 && xe_display_check(&xe, 50) == 0);
    /* back to its own size: the scaler is off again */
    req.fb_width = req.fb_height = 0;
    CHECK(xe_display_modeset(&xe, &req) == 0 && !d->scaled && mock_peek32(os, 0x68180) == 0);
    /* a framebuffer the scaler cannot shrink that far */
    req.fb_width = 5120; req.fb_height = 4320;
    CHECK(xe_display_modeset(&xe, &req) == -XE_EINVAL && d->active);
    req.fb_width = req.fb_height = 0;

    /* painted before it is shown: the plane stays off until asked for */
    req.plane_off = true;
    CHECK(xe_display_modeset(&xe, &req) == 0 && !os->disp.plane_on && !(mock_peek32(os, 0x70180) >> 31));
    CHECK(xe_display_plane_on(&xe) == 0 && os->disp.plane_on && os->disp.scan_vram == d->fb.vram_offset);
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
    os->disp.need_vswing = 2; os->disp.need_preemph = 1;
    CHECK(xe_display_modeset(&xe, &req) == 0);
    CHECK(d->link.vswing[0] == 2 && d->link.preemph[0] == 1 && d->link.trained);
    CHECK(mock_peek32(os, 0x169300) == ((55u << 18) | (7u << 10)) && xe_display_check(&xe, 50) == 0);
    /* one that wants what the PHY does not have together (swing 3 with pre-emphasis 1): it ends, dark */
    os->disp.need_vswing = 3; os->disp.need_preemph = 1;
    CHECK(xe_display_modeset(&xe, &req) != 0);
    CHECK(!d->active && disp_all_dark(os) && xe.vram_mgr.live == live0 && d->train_failures > 0);
    os->disp.need_vswing = 1; os->disp.need_preemph = 0;

    /* a rate at which this cable locks nothing: the next link that carries the mode is taken */
    os->disp.fail_rate = 270000;
    CHECK(xe_display_modeset(&xe, &req) == 0);
    CHECK(d->link.rate == 540000 && d->link.lanes == 2 && xe_display_check(&xe, 50) == 0);
    os->disp.fail_rate = 0;

    /* replies that come late or garbled, and an EDID given four bytes at a time with a bad first read */
    os->disp.aux_defer_every = 3; os->disp.aux_garble = 2; os->disp.edid_chunk = 4; os->disp.edid_corrupt_once = true;
    CHECK(xe_display_detect(&xe) == 1 && d->ports[XE_PORT_B].edid_len == 384);
    CHECK(!memcmp(d->ports[XE_PORT_B].edid, disp_edid, 384) && os->disp.aux_defers > 20 && d->aux_retries > 20);
    CHECK(xe_display_modeset(&xe, &req) == 0 && xe_display_check(&xe, 50) == 0);
    os->disp.aux_defer_every = 0; os->disp.edid_chunk = 0;

    /* the link dies under a running picture (the cable): the check says so */
    os->disp.fail_rate = d->link.rate;
    CHECK(xe_display_check(&xe, 50) != 0);
    os->disp.fail_rate = 0;
    /* a pipe that stops counting frames; one that reports an underrun */
    CHECK(xe_display_modeset(&xe, &req) == 0 && xe_display_check(&xe, 50) == 0);
    os->disp.pipe_frozen = true;
    CHECK(xe_display_check(&xe, 50) != 0);
    os->disp.pipe_frozen = false;
    os->disp.pipe_status = XD_PIPE_STATUS_UNDERRUN;
    CHECK(xe_display_check(&xe, 50) != 0 && os->disp.pipe_status == 0 && xe_display_check(&xe, 50) == 0);

    /* the port's PLL does not lock; pipe A's power well does not come up; the pipe does not start */
    os->disp.pll_never_locks = true;
    CHECK(xe_display_modeset(&xe, &req) == -XE_ETIMEDOUT && !d->active && disp_all_dark(os));
    os->disp.pll_never_locks = false;
    os->disp.stuck_well = XD_PW_IDX_PW_A + 1;
    CHECK(xe_display_modeset(&xe, &req) == -XE_ETIMEDOUT && !d->active && xe.vram_mgr.live == live0);
    os->disp.stuck_well = 0;
    os->disp.pipe_never_starts = true;
    CHECK(xe_display_modeset(&xe, &req) == -XE_ETIMEDOUT && !d->active && disp_all_dark(os));
    os->disp.pipe_never_starts = false;
    /* no video memory for the framebuffer */
    {
        const u64 keep = xe.vram_mgr.visible_size;

        xe.vram_mgr.visible_size = 0;
        CHECK(xe_display_modeset(&xe, &req) == -XE_ENOSPC && !d->active && disp_all_dark(os));
        xe.vram_mgr.visible_size = keep;
    }
    CHECK(xe_display_modeset(&xe, &req) == 0 && xe_display_check(&xe, 50) == 0);

    /* the monitor is unplugged: detection finds nothing, a mode set has nothing to light and says so */
    os->disp.sink_ddi = -1;
    CHECK(xe_display_detect(&xe) == 0 && !d->ports[XE_PORT_B].connected);
    CHECK(xe_display_modeset(&xe, &req) == -XE_ENODEV);
    xe_display_disable(&xe);
    CHECK(disp_all_dark(os) && xe.vram_mgr.live == live0);
    /* plugged into port D instead (the display engine's eighth port, the fourth PHY, AUX channel 7) */
    mock_display_plug(os, 7, 7, disp_edid, sizeof(disp_edid));
    CHECK(xe_display_detect(&xe) == 1 && d->ports[XE_PORT_D].dp_sink);
    CHECK(xe_display_modeset(&xe, &req) == 0 && d->port == XE_PORT_D);
    CHECK((mock_peek32(os, 0x60400) >> 27) == (0x10 | 8) && mock_peek32(os, 0x46140) == 0x40000000);
    CHECK((mock_peek32(os, 0x64700) >> 31) && (xe_os_read32(os, 0x4601c) >> 30) == 3 && mock_peek32(os, 0x16b004) >> 31);
    CHECK(mock_peek32(os, 0x45454) == (3u << 14) && mock_peek32(os, 0x45444) == (3u << 14));
    CHECK(xe_display_check(&xe, 50) == 0);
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
    CHECK(xe_display_modeset(&xe, &req) != 0 && !d->active && disp_all_dark(os));
    CHECK(d->train_failures >= 3 && os->disp.cr_reached == 0);  /* every link that carries the mode was tried */
    disp_down(&xe, os);

    /* a table that says straight on a board that is straight; one that says reversed on a board that is */
    os = disp_up(&xe, vbt, false, false);
    if (!os)
        return;
    CHECK(xe_display_init(&xe) == 0 && d->vbt_valid && xe_display_detect(&xe) == 1);
    CHECK(xe_display_modeset(&xe, &req) == 0 && mock_peek32(os, 0x64100) == 0x80000006);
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
    os->disp.need_vswing = 1;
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
    os->disp.plane_on = true;
    boot = xe_display_boot_pipe(&xe, NULL);
    CHECK(boot && (mock_peek32(os, 0x70008) >> 31) && (mock_peek32(os, 0x70180) >> 31));

    CHECK(xe_display_init(&xe) == 0);
    /* bringing the engine up does not disturb the picture: the clock it runs on is kept */
    CHECK(d->cdclk == 163200 && (mock_peek32(os, 0x70008) >> 31) && (mock_peek32(os, 0x64000) >> 31));
    CHECK(xe_display_detect(&xe) == 1);
    CHECK(xe_display_modeset(&xe, &req) == 0 && d->took_over && d->port == XE_PORT_B);
    /* port A is off, in every part; port B is lit; the framebuffer is not where the firmware's was */
    CHECK(!(mock_peek32(os, 0x64000) >> 31) && !(mock_peek32(os, 0x46010) >> 31) && !(mock_peek32(os, 0x168004) >> 31));
    CHECK(!(mock_peek32(os, 0x45454) & 0x3) && mock_peek32(os, 0x60400) == 0x92010006);
    CHECK(boot && d->fb.vram_offset >= boot->lmem_offset + (u64)boot->stride_bytes * boot->plane_h);
    CHECK(d->fb.ggtt != boot->plane_surf && xe_display_check(&xe, 50) == 0);
    CHECK(os->disp.pipe_disables == 1 && os->disp.pipe_enables == 1);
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
    os->disp.need_vswing = 1;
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
    os->disp.plane_on = true;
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
    arcxe_core_display_state(&xe, &st);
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
    CHECK(xe_display_modeset(&xe, &req) == -XE_ENOSPC && !d->active && !d->took_over);
    CHECK((mock_peek32(os, 0x70008) >> 31) && (mock_peek32(os, 0x64000) >> 31) && os->disp.pipe_disables == 0);
    /* a place that is no whole page, one beyond what the CPU reaches */
    req.fb_capacity = capacity; req.fb_vram_offset = place + 0x800;
    CHECK(xe_display_modeset(&xe, &req) == -XE_ENOSPC && !d->active);
    req.fb_vram_offset = xe.vram.cpu_visible;
    CHECK(xe_display_modeset(&xe, &req) == -XE_ENOSPC && !d->active && os->disp.pipe_disables == 0);
    req.fb_vram_offset = place;

    /* taken over in place: the firmware's pipe off, the monitor's port lit, the framebuffer where the firmware's was */
    CHECK(xe_display_modeset(&xe, &req) == 0 && d->took_over && d->active && d->port == XE_PORT_B);
    CHECK(d->fb.fixed && d->fb.vram_offset == place && d->fb.width == 2560 && d->fb.height == 1440 && d->fb.stride == 10240);
    CHECK(xe.vram_mgr.live == live0 && os->disp.plane_on && os->disp.scan_vram == place);
    CHECK(d->fb.ggtt == d->ggtt_base && d->fb.ggtt != boot->plane_surf);
    pages = (u32)(d->fb.bytes >> 12);
    CHECK((mock_peek_pte(os, d->fb.ggtt) & ~0xfffull) == place);
    CHECK((mock_peek_pte(os, d->fb.ggtt + ((u64)(pages - 1) << 12)) & ~0xfffull) == place + ((u64)(pages - 1) << 12));
    CHECK(!(mock_peek32(os, 0x64000) >> 31) && xe_display_check(&xe, 50) == 0 && os->disp.pipe_disables == 1);
    arcxe_core_display_state(&xe, &st);
    CHECK(st.active && st.fbFixed && st.modeIndex == 1 && st.fbVramOffset == place && st.fbRowBytes == 10240);

    /* another mode of the same size by its number: the same framebuffer in the same place */
    req.mode_index = idx144;
    CHECK(xe_display_modeset(&xe, &req) == 0 && d->mode.clock == 580080 && d->fb.vram_offset == place && d->fb.stride == 10240);
    arcxe_core_display_state(&xe, &st);
    CHECK(st.modeIndex == idx144 && st.linkRate == 540000 && xe.vram_mgr.live == live0 && xe_display_check(&xe, 50) == 0);
    /* a smaller one: shorter rows from the same first byte, the plane left off until the caller has cleared them */
    req.mode_index = idx1080; req.plane_off = true;
    CHECK(xe_display_modeset(&xe, &req) == 0 && d->fb.width == 1920 && d->fb.stride == 7680 && d->fb.vram_offset == place);
    CHECK(!os->disp.plane_on && xe_display_plane_on(&xe) == 0 && os->disp.plane_on && os->disp.scan_vram == place);
    CHECK(mock_peek32(os, 0x70188) == 7680 / 64 && mock_peek32(os, 0x70190) == ((1079u << 16) | 1919) && !d->scaled);
    CHECK(xe_display_check(&xe, 50) == 0);
    req.plane_off = false;
    /* a number the monitor does not have: refused, the picture stays */
    req.mode_index = st.nmodes + 1;
    CHECK(xe_display_modeset(&xe, &req) == -XE_EINVAL && d->active && d->fb.width == 1920);
    /* the desktop's size kept while another mode is lit: the pipe's scaler, still in place */
    req.mode_index = idx1080; req.fb_width = 2560; req.fb_height = 1440;
    CHECK(xe_display_modeset(&xe, &req) == 0 && d->scaled && d->fb.stride == 10240 && d->fb.vram_offset == place);
    arcxe_core_display_state(&xe, &st);
    CHECK(st.scaled && st.fbWidth == 2560 && st.mode.width == 1920);
    req.fb_width = req.fb_height = 0;

    /* a mode set that fails on the way leaves the place alone: nothing of it goes back to the allocator */
    req.mode_index = 1;
    os->disp.pll_never_locks = true;
    CHECK(xe_display_modeset(&xe, &req) == -XE_ETIMEDOUT && !d->active && disp_all_dark(os) && xe.vram_mgr.live == live0);
    os->disp.pll_never_locks = false;
    CHECK(mock_peek_pte(os, d->ggtt_base) == 0);
    CHECK(xe_display_modeset(&xe, &req) == 0 && d->fb.vram_offset == place && xe_display_check(&xe, 50) == 0);
    /* off: the addresses given back, the memory not (it was never the allocator's), and an allocation of every
     * free byte the CPU reaches still does not get it */
    xe_display_disable(&xe);
    CHECK(!d->active && d->fb.bytes == 0 && xe.vram_mgr.live == live0 && mock_peek_pte(os, d->ggtt_base) == 0);
    {
        u64 got = 0;

        CHECK(xe_ttm_vram_mgr_alloc(&xe, 2 * (u64)SZ_1M, SZ_64K, XE_VRAM_ALLOC_VISIBLE, &got) == 0);
        CHECK(got >= place + capacity || got + 2 * (u64)SZ_1M <= place);
        xe_ttm_vram_mgr_free(&xe, got, 2 * (u64)SZ_1M);
    }
    /* without a place of its own it is an ordinary framebuffer again, elsewhere */
    req.fb_fixed = false;
    CHECK(xe_display_modeset(&xe, &req) == 0 && !d->fb.fixed && d->fb.vram_offset >= place + capacity);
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
    CHECK(xe_display_modeset(&xe, &req) == 0);
    arcxe_core_display_state(&xe, &st);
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
    bad = disp; bad.version = 2;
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

#endif
