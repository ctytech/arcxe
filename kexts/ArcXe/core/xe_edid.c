// SPDX-License-Identifier: MIT
/*
 * What a monitor says about itself: the EDID's base block, a CTA-861 extension and a DisplayID extension, read
 * for the timings the driver can program, and (since ArcXe 0.23.0) the CTA extension's HDMI blocks: whether the
 * monitor is an HDMI one, the TMDS clock it takes, whether it has status registers. Plain parsing; nothing here
 * touches the card.
 *
 * The layouts are VESA's (E-EDID 1.4, DisplayID 1.3 and 2.0) and CTA-861's; the few fixed timings named by number
 * are from CTA-861 and VESA DMT, as Linux lists them (drivers/gpu/drm/drm_edid.c: edid_cea_modes_1, drm_dmt_modes).
 * Interlaced timings are dropped. Not read: standard timings (they need the GTF/CVT formulas), range limits,
 * everything about colour and audio.
 */
#include <string.h>
#include "xe_display.h"

static const u8 edid_header[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };

static u32 le16(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8); }

/* A block is whole when its bytes sum to zero; the base block also begins with the fixed header. */
bool xe_edid_block_valid(const u8 *block)
{
    u8 sum = 0;
    unsigned int i;

    for (i = 0; i < XE_EDID_BLOCK; i++)
        sum = (u8)(sum + block[i]);
    return sum == 0;
}

static bool mode_sane(const struct xe_mode *m)
{
    return m->clock && m->hdisplay >= 320 && m->vdisplay >= 200 &&
           m->hdisplay <= m->hsync_start && m->hsync_start < m->hsync_end && m->hsync_end <= m->htotal &&
           m->vdisplay <= m->vsync_start && m->vsync_start < m->vsync_end && m->vsync_end <= m->vtotal;
}

static void add_mode(struct xe_edid_info *out, const struct xe_mode *m)
{
    u32 i;

    if (!mode_sane(m) || (m->flags & XE_MODE_INTERLACE))
        return;
    for (i = 0; i < out->nmodes; i++) {
        const struct xe_mode *o = &out->modes[i];

        if (o->clock == m->clock && o->hdisplay == m->hdisplay && o->vdisplay == m->vdisplay &&
            o->htotal == m->htotal && o->vtotal == m->vtotal)
            return;
    }
    if (out->nmodes == XE_MAX_MODES)
        return;
    out->modes[out->nmodes++] = *m;
}

/* An 18-byte detailed timing descriptor. False when it is one of the other descriptors (pixel clock 0). */
static bool parse_dtd(const u8 *d, struct xe_mode *m)
{
    const u32 clock = le16(d);
    u32 hact, hblank, vact, vblank, hso, hspw, vso, vspw;

    if (!clock)
        return false;
    hact = d[2] | ((u32)(d[4] & 0xf0) << 4);
    hblank = d[3] | ((u32)(d[4] & 0x0f) << 8);
    vact = d[5] | ((u32)(d[7] & 0xf0) << 4);
    vblank = d[6] | ((u32)(d[7] & 0x0f) << 8);
    hso = d[8] | ((u32)(d[11] & 0xc0) << 2);
    hspw = d[9] | ((u32)(d[11] & 0x30) << 4);
    vso = (d[10] >> 4) | ((u32)(d[11] & 0x0c) << 2);
    vspw = (d[10] & 0x0f) | ((u32)(d[11] & 0x03) << 4);

    memset(m, 0, sizeof(*m));
    m->clock = clock * 10;
    m->hdisplay = (u16)hact;
    m->hsync_start = (u16)(hact + hso);
    m->hsync_end = (u16)(hact + hso + hspw);
    m->htotal = (u16)(hact + hblank);
    m->vdisplay = (u16)vact;
    m->vsync_start = (u16)(vact + vso);
    m->vsync_end = (u16)(vact + vso + vspw);
    m->vtotal = (u16)(vact + vblank);
    if (d[17] & 0x80)
        m->flags |= XE_MODE_INTERLACE;
    if ((d[17] & 0x18) == 0x18) {           /* digital separate sync: the two polarities are given */
        if (d[17] & 0x04)
            m->flags |= XE_MODE_PVSYNC;
        if (d[17] & 0x02)
            m->flags |= XE_MODE_PHSYNC;
    }
    return true;
}

struct fixed_mode {
    u8 id;
    struct xe_mode mode;
};

#define FM(id_, clk, hd, hss, hse, ht, vd, vss, vse, vt, fl) \
    { id_, { clk, hd, hss, hse, ht, vd, vss, vse, vt, fl } }

/* CTA-861 video identification codes this driver knows the timings of. */
static const struct fixed_mode cta_modes[] = {
    FM(1,  25175,  640,  656,  752,  800,  480,  490,  492,  525, 0),
    FM(3,  27000,  720,  736,  798,  858,  480,  489,  495,  525, 0),
    FM(4,  74250, 1280, 1390, 1430, 1650,  720,  725,  730,  750, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(16, 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(17, 27000,  720,  732,  796,  864,  576,  581,  586,  625, 0),
    FM(19, 74250, 1280, 1720, 1760, 1980,  720,  725,  730,  750, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(31, 148500, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(32, 74250, 1920, 2558, 2602, 2750, 1080, 1084, 1089, 1125, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(33, 74250, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(34, 74250, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(63, 297000, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(64, 297000, 1920, 2448, 2492, 2640, 1080, 1084, 1089, 1125, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    /* 3840 x 2160 at 24, 25, 30, 50 and 60 Hz (ArcXe 0.30.0; the last two need HDMI 2.0's 594 MHz) */
    FM(93, 297000, 3840, 5116, 5204, 5500, 2160, 2168, 2178, 2250, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(94, 297000, 3840, 4896, 4984, 5280, 2160, 2168, 2178, 2250, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(95, 297000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(96, 594000, 3840, 4896, 4984, 5280, 2160, 2168, 2178, 2250, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
    FM(97, 594000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, XE_MODE_PHSYNC | XE_MODE_PVSYNC),
};

/* Established timings (bits of bytes 35 and 36) this driver knows the timings of: 60 Hz only. */
static const struct fixed_mode established_modes[] = {
    FM(0x05, 25175,  640,  656,  752,  800,  480,  490,  492,  525, 0),                             /* byte 35 bit 5 */
    FM(0x00, 40000,  800,  840,  968, 1056,  600,  601,  605,  628, XE_MODE_PHSYNC | XE_MODE_PVSYNC), /* byte 35 bit 0 */
    FM(0x13, 65000, 1024, 1048, 1184, 1344,  768,  771,  777,  806, 0),                             /* byte 36 bit 3 */
};

/* The CTA-861 number of a mode's timing (Linux's drm_match_cea_mode, for the codes listed above), 0: none. */
u8 xe_edid_cta_vic(const struct xe_mode *m)
{
    unsigned int n;

    for (n = 0; n < sizeof(cta_modes) / sizeof(cta_modes[0]); n++) {
        const struct xe_mode *c = &cta_modes[n].mode;

        if (c->clock == m->clock && c->hdisplay == m->hdisplay && c->vdisplay == m->vdisplay &&
            c->htotal == m->htotal && c->vtotal == m->vtotal && c->hsync_start == m->hsync_start &&
            c->vsync_start == m->vsync_start)
            return cta_modes[n].id;
    }
    return 0;
}

static void parse_cta(const u8 *ext, struct xe_edid_info *out)
{
    const unsigned int dtd_start = ext[2];
    unsigned int end, i;

    /* data blocks lie between byte 4 and the first detailed timing (or the block's end when there is none) */
    end = dtd_start >= 4 && dtd_start <= XE_EDID_BLOCK - 1 ? dtd_start : (dtd_start == 0 ? XE_EDID_BLOCK - 1 : 4);
    for (i = 4; i < end; ) {
        const unsigned int tag = ext[i] >> 5, len = ext[i] & 0x1f;
        unsigned int k;

        if (i + 1 + len > end)
            break;
        if (tag == 2) {                     /* video data block: one code a byte */
            for (k = 0; k < len; k++) {
                const u8 b = ext[i + 1 + k];
                /* codes 1 to 64 may carry a "native" flag in bit 7; 65 to 127 and 193 up are plain */
                const u8 vic = (b >= 129 && b <= 192) ? (u8)(b & 0x7f) : b;
                unsigned int n;

                for (n = 0; n < sizeof(cta_modes) / sizeof(cta_modes[0]); n++)
                    if (cta_modes[n].id == vic)
                        add_mode(out, &cta_modes[n].mode);
            }
        } else if (tag == 3 && len >= 3) {  /* vendor-specific data block: the vendor's IEEE number, then its own */
            const u32 oui = (u32)ext[i + 1] | ((u32)ext[i + 2] << 8) | ((u32)ext[i + 3] << 16);

            /* (drm_edid.c: drm_detect_hdmi_monitor, drm_parse_hdmi_vsdb_video, drm_parse_hdmi_forum_scds) */
            if (oui == 0x000c03) {          /* HDMI Licensing's: an HDMI monitor; byte 7, the TMDS limit in 5 MHz */
                out->hdmi = true;
                if (len >= 7 && ext[i + 7] && !out->max_tmds)
                    out->max_tmds = ext[i + 7] * 5000u;
            } else if (oui == 0xc45dd8 && len >= 6) {   /* HDMI Forum's: the limit above 340 MHz, SCDC, scrambling */
                const u32 max = ext[i + 5] * 5000u;

                out->hdmi2 = true;
                if (max > 340000)
                    out->max_tmds = max;
                out->scdc = ext[i + 6] & 0x80;
                /* (a monitor with the status registers that names a highest rate takes scrambled TMDS; some also
                 * at 340 MHz and below: LTE_340Mcsc_scramble) */
                out->scramble = out->scdc && max;
                out->scramble_low = out->scramble && (ext[i + 6] & 0x08);
            }
        } else if (tag == 7 && len >= 2 && ext[i + 1] == 0) {     /* video capability block (extended tag 0) */
            out->rgb_qs = ext[i + 2] & 0x40;                    /* QS (drm_parse_vcdb, EDID_CEA_VCDB_QS) */
        }
        i += 1 + len;
    }
    if (dtd_start >= 4) {
        for (i = dtd_start; i + 18 <= XE_EDID_BLOCK - 1; i += 18) {
            struct xe_mode m;

            if (!parse_dtd(ext + i, &m))
                break;
            add_mode(out, &m);
        }
    }
}

/* A 20-byte DisplayID detailed timing: type I (pixel clock in 10 kHz) or type VII (in kHz). */
static void parse_displayid_timing(const u8 *t, bool khz, struct xe_edid_info *out)
{
    const u32 raw = (u32)t[0] | ((u32)t[1] << 8) | ((u32)t[2] << 16);
    const u32 hact = le16(t + 4) + 1, hblank = le16(t + 6) + 1;
    const u32 hso = (le16(t + 8) & 0x7fff) + 1, hsw = le16(t + 10) + 1;
    const u32 vact = le16(t + 12) + 1, vblank = le16(t + 14) + 1;
    const u32 vso = (le16(t + 16) & 0x7fff) + 1, vsw = le16(t + 18) + 1;
    struct xe_mode m;

    if (hact + hblank > 0xffff || vact + vblank > 0xffff)
        return;
    memset(&m, 0, sizeof(m));
    m.clock = khz ? raw + 1 : (raw + 1) * 10;
    m.hdisplay = (u16)hact;
    m.hsync_start = (u16)(hact + hso);
    m.hsync_end = (u16)(hact + hso + hsw);
    m.htotal = (u16)(hact + hblank);
    m.vdisplay = (u16)vact;
    m.vsync_start = (u16)(vact + vso);
    m.vsync_end = (u16)(vact + vso + vsw);
    m.vtotal = (u16)(vact + vblank);
    if (le16(t + 8) & 0x8000)
        m.flags |= XE_MODE_PHSYNC;
    if (le16(t + 16) & 0x8000)
        m.flags |= XE_MODE_PVSYNC;
    if ((t[3] & 0x10) && !khz)              /* type I: bit 4 of the options says interlaced */
        m.flags |= XE_MODE_INTERLACE;
    add_mode(out, &m);
}

static void parse_displayid(const u8 *ext, struct xe_edid_info *out)
{
    /* ext[0] is the EDID extension tag; the DisplayID section follows: version, payload bytes, type, count */
    const unsigned int payload = ext[2];
    unsigned int i = 5, end = 5 + payload;

    if (end > XE_EDID_BLOCK - 1)
        end = XE_EDID_BLOCK - 1;
    while (i + 3 <= end) {
        const u8 tag = ext[i];
        const unsigned int len = ext[i + 2];
        unsigned int k;

        if (i + 3 + len > end)
            break;
        if (tag == 0 && len == 0)
            break;
        if (tag == 0x03 || tag == 0x22)
            for (k = 0; k + 20 <= len; k += 20)
                parse_displayid_timing(ext + i + 3 + k, tag == 0x22, out);
        i += 3 + len;
    }
}

/*
 * Reads `len` bytes of EDID (whole blocks). The base block must be whole; an extension block that is not, or that
 * was not read, is left out and the rest stands. Returns 0, or a negative number when there is no base block.
 */
int xe_edid_parse(const u8 *edid, size_t len, struct xe_edid_info *out)
{
    unsigned int i, blocks;

    memset(out, 0, sizeof(*out));
    if (len < XE_EDID_BLOCK || memcmp(edid, edid_header, sizeof(edid_header)) || !xe_edid_block_valid(edid))
        return -1;

    out->manufacturer = (u16)((edid[8] << 8) | edid[9]);
    out->product = (u16)le16(edid + 10);
    out->width_cm = edid[21];
    out->height_cm = edid[22];
    out->extensions = edid[126];
    if ((edid[20] & 0x80) && edid[19] >= 4) {       /* digital input, EDID 1.4: bits 6..4 are the colour depth */
        static const u8 depth[8] = { 0, 6, 8, 10, 12, 14, 16, 0 };

        out->bpc = depth[(edid[20] >> 4) & 7];
    }

    /* the four descriptors: detailed timings first (the first of them is the preferred mode), then others */
    for (i = 0; i < 4; i++) {
        const u8 *d = edid + 54 + i * 18;
        struct xe_mode m;

        if (parse_dtd(d, &m)) {
            if (!out->nmodes)
                m.flags |= XE_MODE_PREFERRED;
            add_mode(out, &m);
        } else if (d[3] == 0xfc) {                  /* the monitor's name: 13 characters, ended by a line feed */
            unsigned int k;

            for (k = 0; k < 13 && d[5 + k] != 0x0a && d[5 + k] >= 0x20 && d[5 + k] < 0x7f; k++)
                out->name[k] = (char)d[5 + k];
            while (k && out->name[k - 1] == ' ')
                k--;
            out->name[k] = 0;
        }
    }

    blocks = (unsigned int)(len / XE_EDID_BLOCK);
    if (blocks > 1u + out->extensions)
        blocks = 1u + out->extensions;
    for (i = 1; i < blocks; i++) {
        const u8 *ext = edid + i * XE_EDID_BLOCK;

        if (!xe_edid_block_valid(ext))
            continue;
        if (ext[0] == 0x02)
            parse_cta(ext, out);
        else if (ext[0] == 0x70)
            parse_displayid(ext, out);
    }

    if (edid[35] & 0x20)
        add_mode(out, &established_modes[0].mode);
    if (edid[35] & 0x01)
        add_mode(out, &established_modes[1].mode);
    if (edid[36] & 0x08)
        add_mode(out, &established_modes[2].mode);
    return 0;
}
