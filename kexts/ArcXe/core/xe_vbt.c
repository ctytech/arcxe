// SPDX-License-Identifier: MIT
/*
 * The card's own configuration table (the "video BIOS table"): which of its ports are wired to a connector, as
 * DisplayPort or HDMI, with which AUX channel, and whether the board's designer crossed the lanes on the way.
 * The last is not a detail: on the A750 this was written with every port has its lanes reversed, and a link
 * trained without knowing that never locks.
 *
 * Follows Linux v6.12 drivers/gpu/drm/i915/display/intel_bios.c (intel_bios_is_valid_vbt, parse_general_definitions,
 * dvo_port_to_port with xelpd_port_mapping, map_aux_ch, parse_bdb_230_dp_max_link_rate) and intel_vbt_defs.h
 * (struct vbt_header, bdb_header, bdb_general_definitions, child_device_config), and for HDMI map_ddc_pin (direct
 * on a discrete card), intel_bios_hdmi_level_shift and _intel_bios_hdmi_max_tmds_clock. Copyright (c) Intel
 * Corporation. Only the general definitions block is read, and of a port only what the first line names, its
 * DDC pins and the two HDMI settings.
 */
#include <string.h>
#include "xe_display.h"

#define VBT_HEADER_SIZE         48      /* signature[20], version, header_size, vbt_size, checksum, reserved,
                                           bdb_offset, aim_offset[4] */
#define BDB_HEADER_SIZE         22      /* signature[16], version, header_size, bdb_size */
#define BDB_GENERAL_DEFINITIONS 2
#define GENERAL_DEFS_HEADER     5       /* crt_ddc_gmbus_pin, a byte of bits, boot_display[2], child_dev_size */

/* offsets in struct child_device_config */
#define CHILD_DEVICE_TYPE       2
#define CHILD_HDMI              7       /* hdmi_level_shifter_value:5 (BDB 158 and later) hdmi_max_data_rate:3 (204) */
#define CHILD_DVO_PORT          16
#define CHILD_DDC_PIN           19
#define CHILD_FLAGS             23      /* efp_routed:1 lane_reversal:1 lspcon:1 iboost:1 hpd_invert:1
                                           use_vbt_vswing:1 dp_max_lane_count:2 */
#define CHILD_AUX_CHANNEL       25
#define CHILD_DP_MAX_LINK_RATE  38      /* :3, BDB 216 and later */
#define CHILD_MIN_SIZE          27

#define DEVICE_TYPE_NOT_HDMI_OUTPUT     (1u << 11)
#define DEVICE_TYPE_TMDS_DVI_SIGNALING  (1u << 4)
#define DEVICE_TYPE_DISPLAYPORT_OUTPUT  (1u << 2)

static u32 rd16(const u8 *p) { return (u32)p[0] | ((u32)p[1] << 8); }
static u32 rd32(const u8 *p) { return rd16(p) | (rd16(p + 2) << 16); }

static void say(char *why, size_t len, const char *text)
{
    size_t n = strlen(text);

    if (!why || !len)
        return;
    if (n >= len)
        n = len - 1;
    memcpy(why, text, n);
    why[n] = 0;
}

/* The table's name for an AUX channel -> the index of its registers on display version 13 (map_aux_ch). */
static int aux_index(u8 vbt_aux)
{
    switch (vbt_aux) {
    case 0x40: return 0;        /* DP_AUX_A */
    case 0x10: return 1;        /* DP_AUX_B */
    case 0x20: return 2;        /* DP_AUX_C */
    case 0x30: return 7;        /* DP_AUX_D: AUX_CH_D_XELPD */
    case 0x50: return 8;        /* DP_AUX_E: AUX_CH_E_XELPD */
    case 0x60: return 3;        /* DP_AUX_F: AUX_CH_USBC1 */
    default:   return -1;
    }
}

/* hdmi_max_data_rate (HDMI_MAX_DATA_RATE_*) -> kHz, 0: the platform's */
static u32 hdmi_max_tmds(unsigned int bdb_version, u8 field)
{
    if (bdb_version < 204)
        return 0;
    switch (field) {
    case 1: return 297000;
    case 2: return 165000;
    case 3: return 594000;
    case 4: return 340000;
    case 5: return 300000;
    default: return 0;
    }
}

static u32 max_link_rate(unsigned int bdb_version, u8 field)
{
    if (bdb_version >= 230) {
        switch (field & 7) {
        case 1: return 270000;
        case 2: return 540000;
        case 3: return 810000;
        case 7: return 162000;
        default: return 0;      /* no limit, or one of the 128b/132b rates this driver does not do anyway */
        }
    }
    if (bdb_version >= 216) {
        switch (field & 7) {
        case 1: return 540000;
        case 2: return 270000;
        case 3: return 162000;
        default: return 810000;
        }
    }
    return 0;
}

/*
 * Fills ports[] from a table of `len` bytes. Returns 0, or a negative number with the reason in `why` when the
 * table is not one (ports[] is then all absent).
 */
int xe_vbt_parse(const u8 *vbt, size_t len, struct xe_vbt_port ports[XE_PORT_COUNT], char *why, size_t why_len)
{
    u32 vbt_size, bdb_off, bdb_version, bdb_hdr, bdb_size, i;
    const u8 *bdb;

    memset(ports, 0, sizeof(ports[0]) * XE_PORT_COUNT);
    if (len < VBT_HEADER_SIZE || memcmp(vbt, "$VBT", 4)) {
        say(why, why_len, "no $VBT signature");
        return -1;
    }
    vbt_size = rd16(vbt + 24);
    bdb_off = rd32(vbt + 28);
    if (vbt_size > len || bdb_off < VBT_HEADER_SIZE || bdb_off + BDB_HEADER_SIZE > vbt_size) {
        say(why, why_len, "the header's sizes do not fit the table");
        return -1;
    }
    bdb = vbt + bdb_off;
    if (memcmp(bdb, "BIOS_DATA_BLOCK ", 16)) {
        say(why, why_len, "no BIOS_DATA_BLOCK signature");
        return -1;
    }
    bdb_version = rd16(bdb + 16);
    bdb_hdr = rd16(bdb + 18);
    bdb_size = rd16(bdb + 20);
    if (bdb_hdr < BDB_HEADER_SIZE || bdb_size < bdb_hdr || bdb_off + bdb_size > vbt_size) {
        say(why, why_len, "the data block's sizes do not fit the table");
        return -1;
    }

    for (i = bdb_hdr; i + 3 <= bdb_size; ) {
        const u8 id = bdb[i];
        const u32 size = rd16(bdb + i + 1);
        const u8 *blk = bdb + i + 3;
        u32 child_size, n, k;

        if (i + 3 + size > bdb_size)
            break;
        i += 3 + size;
        if (id != BDB_GENERAL_DEFINITIONS)
            continue;
        if (size < GENERAL_DEFS_HEADER) {
            say(why, why_len, "the general definitions block is too short");
            return -1;
        }
        child_size = blk[4];
        if (child_size < CHILD_MIN_SIZE) {
            say(why, why_len, "the child devices are too short to hold a port's configuration");
            return -1;
        }
        n = (size - GENERAL_DEFS_HEADER) / child_size;
        for (k = 0; k < n; k++) {
            const u8 *c = blk + GENERAL_DEFS_HEADER + k * child_size;
            const u32 type = rd16(c + CHILD_DEVICE_TYPE);
            const bool dp = type & DEVICE_TYPE_DISPLAYPORT_OUTPUT;
            const bool hdmi = !(type & DEVICE_TYPE_NOT_HDMI_OUTPUT) && (type & DEVICE_TYPE_TMDS_DVI_SIGNALING);
            unsigned int p;

            if (!type || (!dp && !hdmi))
                continue;
            for (p = 0; p < XE_PORT_COUNT; p++) {
                const struct xe_port_desc *d = &xe_port_descs[p];
                struct xe_vbt_port *v = &ports[p];
                int aux;

                if (c[CHILD_DVO_PORT] != d->vbt_dp && c[CHILD_DVO_PORT] != d->vbt_hdmi)
                    continue;
                if (v->present)
                    break;                  /* a second entry for the port: the first one stands, as in Linux */
                v->present = true;
                v->dp = dp;
                v->hdmi = hdmi;
                v->bdb = (u16)bdb_version;
                v->child_len = (u8)(child_size < sizeof(v->child) ? child_size : sizeof(v->child));
                memcpy(v->child, c, v->child_len);
                v->ddc_pin = c[CHILD_DDC_PIN] ? c[CHILD_DDC_PIN] : d->ddc_pin;     /* 0: the platform's */
                v->hdmi_level = bdb_version >= 158 ? (s8)(c[CHILD_HDMI] & 0x1f) : -1;
                v->hdmi_max_tmds = hdmi_max_tmds(bdb_version, (u8)(c[CHILD_HDMI] >> 5));
                v->lane_reversal = (c[CHILD_FLAGS] >> 1) & 1;
                if (bdb_version >= 244 && (c[CHILD_FLAGS] >> 6))
                    v->max_lanes = (u8)((c[CHILD_FLAGS] >> 6) + 1);
                aux = aux_index(c[CHILD_AUX_CHANNEL]);
                v->aux_ch = aux >= 0 ? (u8)aux : d->ddi;    /* none named: the port's own channel */
                if (child_size > CHILD_DP_MAX_LINK_RATE)
                    v->max_rate = max_link_rate(bdb_version, c[CHILD_DP_MAX_LINK_RATE]);
                break;
            }
        }
        return 0;
    }
    say(why, why_len, "no general definitions block");
    return -1;
}
