// SPDX-License-Identifier: MIT
/*
 * Mode setting: finding what is plugged in, choosing a mode and a link for it, and the sequence that lights it:
 * framebuffer, clocks, the port and its training, the transcoder's timings, the pipe, the plane. And the way back.
 *
 * Follows Linux v6.12 drivers/gpu/drm/i915/display:
 *   intel_display.c         hsw_crtc_enable, hsw_configure_cpu_transcoder, intel_set_transcoder_timings,
 *                           intel_set_pipe_src_size, bdw_set_pipe_misc, hsw_set_transconf, hsw_set_linetime_wm,
 *                           icl_set_pipe_chicken, intel_enable_transcoder, intel_disable_transcoder,
 *                           intel_cpu_transcoder_set_m1_n1, intel_link_compute_m_n
 *   intel_ddi.c             tgl_ddi_pre_enable_dp, intel_ddi_enable_transcoder_clock,
 *                           intel_ddi_config_transcoder_func, intel_ddi_enable_transcoder_func, intel_enable_ddi,
 *                           intel_ddi_set_dp_msa, intel_ddi_post_disable_hdmi_or_sst, intel_ddi_post_disable_dp,
 *                           disable_ddi_buf, intel_ddi_disable_transcoder_func; for HDMI intel_ddi_pre_enable_hdmi,
 *                           intel_enable_ddi_hdmi, intel_ddi_post_disable_hdmi, intel_wait_ddi_buf_active,
 *                           intel_ddi_transcoder_func_reg_val_get
 *   intel_hdmi.c            intel_hdmi_detect (the EDID over the DDC pins), hsw_set_infoframes and
 *                           hsw_write_infoframe (the AVI infoframe and the general control packet)
 *   intel_dp.c              intel_dp_compute_link_config_wide (lowest rate, fewest lanes that carry the mode),
 *                           intel_dp_link_required, intel_dp_set_power
 *   skl_universal_plane.c   icl_plane_update_noarm, icl_plane_update_arm, icl_plane_disable_arm, skl_plane_ctl,
 *                           glk_plane_color_ctl
 *   skl_watermark.c         skl_compute_wm_params, skl_compute_plane_wm (level 0), skl_wm_method1/2,
 *                           skl_read_wm_latency, adjust_wm_latency, intel_mbus_dbox_update, skl_write_plane_wm
 *   skl_scaler.c            skl_pfit_enable, skl_scaler_calc_phase, skl_scaler_disable
 *   intel_plane_initial.c   (the reverse of it: a framebuffer in video memory behind global GTT entries)
 * Copyright (c) Intel Corporation.
 *
 * What Linux computes for a whole atomic state is computed here for the one case this driver has, four times: a
 * pipe, one output (DisplayPort or HDMI), one linear XRGB8888 plane. Only watermark level 0 is enabled: the deeper
 * levels exist for power states this driver never enters.
 *
 * Two heads (skl_watermark.c: dg2_allowed_dbufs, skl_crtc_allocate_ddb, mbus_ddb_offset; intel_cdclk.c:
 * intel_cdclk_can_squash, _bxt_set_cdclk). Head 0 is pipe A, where a firmware puts its picture. Head 1 is pipe C
 * and not B, for the data buffer: on this card pipes A and B share slices 1 and 2, one each when both run, so
 * lighting B would shrink A's share under a running picture, which Linux does in step with the vertical blank.
 * Pipe C has slices 3 and 4, behind a memory bus of their own, whether A runs or not. So the second head comes
 * and goes with nothing of the first one's changing, and a plane's blocks are numbered from its own bus's first
 * slice. The third head (ArcXe 0.23.0) is pipe D, which shares that bus with C: Linux gives C slice 3 and D slice 4
 * when both run, and so does this driver, always, whether the other runs or not. Head 1 then has the 1024 blocks
 * of slice 3 (numbered 0 to 1023), head 2 the 1024 of slice 4 (1024 to 2047), and neither's share changes under
 * the other's picture. A level-0 watermark takes a few dozen blocks even at 2560 x 1440 and 240 Hz: half a pair is
 * plenty. Head 0 keeps slices 1 and 2. The one thing the heads share is the core clock, which must carry the
 * fastest of them: it is raised under a running pipe the way Linux raises it on this card (the squasher's
 * waveform; the PLL stays locked), and lowered only when every pipe is off.
 *
 * The fourth head (ArcXe 0.30.0) is pipe B, the one that was avoided: it shares slices 1 and 2 with pipe A, and
 * Linux gives A slice 1 and B slice 2 when both run. This driver does what it does for C and D: where a fourth head
 * may come, pipe A has slice 1 alone from the mode set that lights it (d->split_ab: four heads configured, or head 3
 * lit once), so that nothing of A's changes when B comes or goes. Head 0 then has blocks 0 to 1023 and head 3 blocks
 * 1024 to 2047 of that bus. With three heads or fewer configured, head 0 has both slices as before. Head 3 is not lit
 * beside a head 0 that has both.
 */
#include <string.h>
#include "xe_core.h"
#include "xe_display.h"

static const u8 head_pipes[XE_DISPLAY_HEADS] = { 0, 2, 3, 1 };      /* pipe A, pipe C, pipe D, pipe B */
#define DDB_SLICE       1024u           /* blocks of one slice of the data buffer */

/*
 * A head's blocks of its memory bus's data buffer, [start, start + count), and the slices that are powered while it
 * runs (Linux's dg2_allowed_dbufs). Pipes C and D: slices 3 and 4 are powered whenever either runs, C has slice 3's
 * blocks and D slice 4's. Pipes A and B: A has slices 1 and 2, or slice 1 alone where B may run (d->split_ab), and B
 * has slice 2. Taken once, at the mode set that lights the head (h->ddb_start, ddb_count, slices).
 */
static void head_ddb(const struct xe_display *d, unsigned int head, u16 *start, u16 *count, u8 *slices)
{
    switch (head) {
    case 0:
        *start = 0;
        *count = d->split_ab ? DDB_SLICE : 2 * DDB_SLICE;
        *slices = d->split_ab ? 0x1 : 0x3;
        break;
    case 1:
        *start = 0;
        *count = DDB_SLICE;
        *slices = 0xc;
        break;
    case 2:
        *start = DDB_SLICE;
        *count = DDB_SLICE;
        *slices = 0xc;
        break;
    default:
        *start = DDB_SLICE;
        *count = DDB_SLICE;
        *slices = 0x2;
        break;
    }
}
#define DDB_CURSOR      32u             /* kept for a cursor plane, at the top of a head's blocks, as Linux keeps it */
#define FB_GGTT_BYTES   (64u << 20)     /* 5120 x 2880 x 4 fits */
#define FB_ALIGN        ((u64)SZ_64K)

static void scanout_reap(struct xe_device *xe);

static inline u32 rd(struct xe_device *xe, u32 reg) { return xe_os_read32(xe->os, reg); }
static inline void wr(struct xe_device *xe, u32 reg, u32 v) { xe_os_write32(xe->os, reg, v); }
static inline void rmw(struct xe_device *xe, u32 reg, u32 clr, u32 set)
{
    wr(xe, reg, (rd(xe, reg) & ~clr) | set);
}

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
        xe_os_usleep(100);
    }
    if (last)
        *last = v;
    return 0;
}

/* --- arithmetic ------------------------------------------------------------------------------------------------- */
/* A link of `lanes` at `rate` (kHz) carries rate x lanes kilobytes a second of pixels after 8b/10b coding. */
bool xe_display_mode_fits(u32 clock, u32 bpp, u32 rate, u32 lanes)
{
    return ((u64)clock * bpp + 7) / 8 <= (u64)rate * lanes;
}

static u32 roundup_pow_of_two32(u32 v)
{
    u32 p = 1;

    while (p < v && p < 0x80000000u)
        p <<= 1;
    return p;
}

/*
 * The two ratios a DisplayPort transmitter is programmed with: pixel data to link capacity, and pixel clock to
 * link clock. The data ratio's denominator is the fixed 0x800000 the Linux kernel on this card was seen to
 * program (6.18: 7040022 / 8388608 for 2560 x 1440 at 30 bits on four lanes of 2.7 Gbit/s); v6.12 rounds the
 * denominator to a power of two instead, the same ratio to within the same rounding.
 */
void xe_display_compute_m_n(u32 bpp, u32 lanes, u32 pixel_clock, u32 link_clock, u32 *data_m, u32 *data_n,
                            u32 *link_m, u32 *link_n)
{
    const u64 dm = ((u64)pixel_clock * bpp + 7) / 8, dn = (u64)link_clock * lanes;
    u32 n;

    *data_n = 0x800000;
    *data_m = dn ? (u32)(dm * *data_n / dn) : 0;
    n = roundup_pow_of_two32(link_clock);
    if (n > 0x80000)
        n = 0x80000;
    *link_n = n;
    *link_m = link_clock ? (u32)((u64)pixel_clock * n / link_clock) : 0;
    while (*data_m > 0xffffff || *data_n > 0xffffff) {
        *data_m >>= 1;
        *data_n >>= 1;
    }
    while (*link_m > 0xffffff || *link_n > 0xffffff) {
        *link_m >>= 1;
        *link_n >>= 1;
    }
}

/*
 * Where a framebuffer of another size goes in the mode: as large as fits with its shape kept, in the middle, with
 * black beside or above it. (A framebuffer of the mode's size fills it.)
 */
static void scaled_window(const struct xe_mode *mode, u32 fb_w, u32 fb_h, u32 *x, u32 *y, u32 *w, u32 *h)
{
    *w = mode->hdisplay;
    *h = mode->vdisplay;
    if ((u64)fb_w * mode->vdisplay > (u64)fb_h * mode->hdisplay)
        *h = (u32)((u64)fb_h * mode->hdisplay / fb_w) & ~1u;
    else if ((u64)fb_w * mode->vdisplay < (u64)fb_h * mode->hdisplay)
        *w = (u32)((u64)fb_w * mode->vdisplay / fb_h) & ~1u;
    *x = (mode->hdisplay - *w) / 2;
    *y = (mode->vdisplay - *h) / 2;
}

/* The pipe's pixel rate: the mode's clock, more when the framebuffer is scaled down onto it. */
static u32 pipe_pixel_rate(const struct xe_mode *mode, u32 fb_w, u32 fb_h)
{
    u64 rate = mode->clock;
    u32 x, y, w, h;

    scaled_window(mode, fb_w, fb_h, &x, &y, &w, &h);
    if (fb_w > w)
        rate = (rate * fb_w + w - 1) / w;
    if (fb_h > h)
        rate = (rate * fb_h + h - 1) / h;
    return (u32)rate;
}

/*
 * Watermark level 0 of a linear four-bytes-a-pixel plane `fb_width` wide on a pipe of `pixel_rate`, with
 * `latency_us` of memory latency, and its share of `ddb_blocks`. Fixed point as Linux has it (16.16).
 */
static int compute_wm(u32 pixel_rate, u32 htotal, u32 fb_width, u32 latency_us, u32 ddb_blocks,
                      struct xe_display_wm *wm)
{
    const u32 cpp = 4, block = 512;
    const u32 bytes_per_line = fb_width * cpp;
    const u32 blocks_per_line = (bytes_per_line + block - 1) / block + 1;
    const u32 linetime_us = (u32)((((u64)htotal * 1000 << 16) / pixel_rate + 0xffff) >> 16);
    u64 method1, method2, selected;
    u32 blocks, lines, min_ddb;

    if (!pixel_rate || !htotal || !latency_us)
        return -XE_EINVAL;
    /* method 1: what the plane fetches during the latency; method 2: whole lines of it */
    method1 = ((((u64)latency_us * pixel_rate * cpp) << 16) + 1000ull * block - 1) / (1000ull * block) + (1ull << 16);
    method2 = (u64)(((u64)latency_us * pixel_rate + (u64)htotal * 1000 - 1) / ((u64)htotal * 1000)) *
              ((u64)blocks_per_line << 16);
    if (cpp * htotal / block < 1 && bytes_per_line / block < 1)
        selected = method2;
    else if (latency_us >= linetime_us)
        selected = method2;
    else
        selected = method1;

    blocks = (u32)((selected + 0xffff) >> 16) + 1;
    if (blocks < blocks_per_line)
        blocks = blocks_per_line;
    lines = (u32)((selected + ((u64)blocks_per_line << 16) - 1) / ((u64)blocks_per_line << 16));
    min_ddb = blocks + (blocks + 9) / 10;
    if (min_ddb < blocks)
        min_ddb = blocks;
    min_ddb += 1;
    if (lines > 255 || blocks > 0xfff || min_ddb > ddb_blocks)
        return -XE_ENOSPC;
    wm->blocks = (u16)blocks;
    wm->lines = (u16)lines;
    wm->min_ddb = (u16)min_ddb;
    return 0;
}

int xe_display_compute_wm(const struct xe_mode *mode, u32 fb_width, u32 ddb_blocks, struct xe_display_wm *wm)
{
    /* 3 us: what Linux takes for level 0 on display version 12 and later when the card reports none */
    return compute_wm(mode->clock, mode->htotal, fb_width, 3, ddb_blocks, wm);
}

/* (skl_scaler_calc_phase: the scaler's initial phase for a ratio of source to destination, 16.16) */
static u32 scaler_phase(u32 src, u32 dst)
{
    const int scale = (int)(((u64)src << 16) / dst);
    int phase = -0x8000 + scale / 2;
    u32 trip = 0;

    if (phase < 0)
        phase = 0x10000 + phase;
    else
        trip = XD_PS_PHASE_TRIP;
    return (((u32)phase >> 2) & 0xfffe) | trip;
}

/* --- choosing ---------------------------------------------------------------------------------------------------- */
/*
 * The mode of a size from a monitor's list: the preferred one for no size; else of that size the one with the
 * refresh asked for, or with none asked for the highest up to 60 Hz (the highest of all when every one is above).
 */
const struct xe_mode *xe_display_pick_mode(const struct xe_edid_info *info, u32 width, u32 height, u32 refresh_hz)
{
    const struct xe_mode *best = NULL;
    u32 i, best_hz = 0;

    if (!info->nmodes)
        return NULL;
    if (!width || !height) {
        for (i = 0; i < info->nmodes; i++)
            if (info->modes[i].flags & XE_MODE_PREFERRED)
                return &info->modes[i];
        return &info->modes[0];
    }
    for (i = 0; i < info->nmodes; i++) {
        const struct xe_mode *m = &info->modes[i];
        const u32 hz = (xe_mode_refresh_mhz(m) + 500) / 1000;

        if (m->hdisplay != width || m->vdisplay != height)
            continue;
        if (refresh_hz) {
            if (hz == refresh_hz)
                return m;
            continue;
        }
        if (!best || (hz <= 60 && (best_hz > 60 || hz > best_hz)) || (hz > 60 && best_hz > 60 && hz < best_hz)) {
            best = m;
            best_hz = hz;
        }
    }
    return best;
}

static u32 min_nonzero(u32 a, u32 b)
{
    return !a ? b : !b ? a : a < b ? a : b;
}

struct link_choice {
    u32 rate;
    u8 lanes;
};

/* Every link that carries the mode, the one Linux would take first: lowest rate, then fewest lanes. */
static unsigned int link_choices(const struct xe_display_port *port, const struct xe_display_request *req,
                                 u32 clock, u32 bpp, struct link_choice *out, unsigned int max)
{
    static const u32 rates[] = { 162000, 270000, 540000, 810000 };
    const u32 max_rate = min_nonzero(min_nonzero(port->sink.max_rate, port->vbt.max_rate), req->max_rate);
    const u32 max_lanes = min_nonzero(min_nonzero(port->sink.max_lanes, port->vbt.max_lanes), req->max_lanes);
    unsigned int r, n = 0;
    u32 lanes;

    for (r = 0; r < ARRAY_SIZE(rates); r++) {
        if (rates[r] > max_rate)
            break;
        for (lanes = 1; lanes <= max_lanes && lanes <= 4; lanes <<= 1) {
            if (!xe_display_mode_fits(clock, bpp, rates[r], lanes) || n == max)
                continue;
            out[n].rate = rates[r];
            out[n].lanes = (u8)lanes;
            n++;
        }
    }
    return n;
}

/*
 * Can this mode of the monitor on `port` be lit at all, at 8 bits a colour: does some link to it carry the mode,
 * and has the core clock a frequency for it? What a framebuffer driver offers of the monitor's list.
 */
bool xe_display_mode_possible(const struct xe_device *xe, unsigned int port, const struct xe_mode *mode)
{
    static const struct xe_display_request none = { .port = -1 };
    struct link_choice choices[12];

    if (port >= XE_PORT_COUNT || !mode->clock || !mode->htotal || !mode->vtotal || (mode->flags & XE_MODE_INTERLACE))
        return false;
    if (mode->hdisplay < 64 || mode->vdisplay < 64 || mode->hdisplay > 5120 || mode->vdisplay > 4320)
        return false;
    if (xe->display.ports[port].hdmi_sink)
        return xe_hdmi_clock_ok(&xe->display.ports[port].vbt, &xe->display.ports[port].info, mode->clock) &&
               xe_display_cdclk_for(mode->clock, NULL) != 0;
    return link_choices(&xe->display.ports[port], &none, mode->clock, 24, choices, ARRAY_SIZE(choices)) > 0 &&
           xe_display_cdclk_for(mode->clock, NULL) != 0;
}

/* --- detection --------------------------------------------------------------------------------------------------- */
/* The head that has this port lit, or this pipe running: none when it is nobody's, or somebody else's. */
static struct xe_display_head *head_on_port(struct xe_display *d, unsigned int port)
{
    unsigned int i;

    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        if (d->head[i].active && d->head[i].port == port)
            return &d->head[i];
    return NULL;
}

static unsigned int head_index(const struct xe_display *d, const struct xe_display_head *h)
{
    return (unsigned int)(h - d->head);
}

static struct xe_display_head *head_on_pipe(struct xe_display *d, unsigned int pipe)
{
    unsigned int i;

    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        if (d->head[i].active && d->head[i].pipe == pipe)
            return &d->head[i];
    return NULL;
}

static void aux_power(struct xe_device *xe, enum xe_port_id port, bool on)
{
    (void)xe_display_power_well(xe, XD_ICL_PWR_WELL_CTL_AUX2, xe->display.ports[port].vbt.aux_ch, on, true, "AUX");
}

/*
 * What is plugged into an HDMI port, read over its DDC pins into `port`: the monitor's EDID, and from it whether
 * it is an HDMI monitor or a DVI one and the TMDS clock it takes (intel_hdmi_detect, intel_hdmi_set_edid). 1 when
 * there is a monitor with a mode this driver can light, else 0.
 */
static int port_read_hdmi(struct xe_device *xe, unsigned int p, struct xe_display_port *port)
{
    const struct xe_port_desc *pd = &xe_port_descs[p];
    const struct xe_mode *m;
    unsigned int i, possible = 0;
    int ret;

    ret = xe_gmbus_read_edid(xe, port->vbt.ddc_pin, port->edid, sizeof(port->edid), &port->edid_len);
    if (ret || xe_edid_parse(port->edid, port->edid_len, &port->info) || !port->info.nmodes) {
        xe_info(xe, "display: port %s: plugged in, and no usable EDID over DDC pins %u (error %d, %u bytes)",
                pd->name, port->vbt.ddc_pin, -ret, port->edid_len);
        port->edid_len = 0;
        memset(&port->info, 0, sizeof(port->info));
        return 0;
    }
    for (i = 0; i < port->info.nmodes; i++)
        if (xe_hdmi_clock_ok(&port->vbt, &port->info, port->info.modes[i].clock))
            possible++;
    /* (a monitor with no mode this driver can light is no monitor it has: nothing to offer, nothing to choose) */
    port->hdmi_sink = possible > 0;
    for (i = 0; i < port->edid_len; i += 64) {
        char hex[64 * 2 + 1];

        xe_hex(hex, port->edid + i, port->edid_len - i < 64 ? port->edid_len - i : 64, 0);
        xe_info(xe, "display: port %s: EDID %3u: %s", pd->name, i, hex);
    }
    m = xe_display_pick_mode(&port->info, 0, 0, 0);
    xe_info(xe, "display: port %s: \"%s\", %s, TMDS up to %u kHz%s%s%s; %u modes (%u at clocks this driver can make "
            "for HDMI), preferred %ux%u at %u.%03u Hz (%u kHz)%s", pd->name, port->info.name,
            port->info.hdmi ? "HDMI" : "DVI", xe_hdmi_max_tmds(&port->vbt, &port->info),
            port->info.max_tmds ? "" : " (the monitor gives no limit)", port->info.scdc ? ", status registers (SCDC)" : "",
            port->info.rgb_qs ? ", RGB range selectable (QS)" : ", RGB range not selectable",
            port->info.nmodes, possible, m->hdisplay, m->vdisplay, xe_mode_refresh_mhz(m) / 1000,
            xe_mode_refresh_mhz(m) % 1000, m->clock,
            xe_hdmi_clock_ok(&port->vbt, &port->info, m->clock) ? "" : " (not one of them)");
    if (!possible) {
        port->edid_len = 0;
        memset(&port->info, 0, sizeof(port->info));
    }
    return possible ? 1 : 0;
}

/*
 * What is plugged into one port, into `port` (whose vbt is the port's). A DisplayPort output is read over its AUX
 * channel: the receiver's capabilities and the monitor's EDID. A port the configuration table calls HDMI only is
 * read over its DDC pins (port_read_hdmi). 1 when there is a monitor this driver can light, else 0, with the log
 * saying what was found instead. The caller has seen the port's pin live.
 */
static int port_read(struct xe_device *xe, unsigned int p, struct xe_display_port *port)
{
    struct xe_display *d = &xe->display;
    const struct xe_port_desc *pd = &xe_port_descs[p];
    bool keep_aux = head_on_port(d, p) != NULL;
    int ret, usable = 0;

    port->dp_sink = false;
    port->hdmi_sink = false;
    port->edid_len = 0;
    memset(&port->info, 0, sizeof(port->info));
    if (d->phy_failed & (1u << pd->phy))
        return 0;
    if (!port->vbt.dp) {
        if (port->vbt.hdmi && xe_gmbus_pin_valid(port->vbt.ddc_pin))
            return port_read_hdmi(xe, p, port);
        xe_info(xe, "display: port %s: something is plugged in, and the port is neither DisplayPort nor HDMI with DDC "
                "pins this card has", pd->name);
        return 0;
    }

    /*
     * A port whose AUX channel has power already keeps it: on this display engine a DisplayPort output's main
     * link holds that power for as long as it is lit (Linux: intel_ddi_main_link_aux_domain, display versions
     * below 14), so on a port a firmware lit, switching it off after the look could take the picture with it.
     */
    if (rd(xe, XD_ICL_PWR_WELL_CTL_AUX2) & XD_PWR_WELL_REQ(port->vbt.aux_ch))
        keep_aux = true;
    if (!keep_aux)
        aux_power(xe, (enum xe_port_id)p, true);
    ret = xe_dp_read_sink(xe, port->vbt.aux_ch, &port->sink);
    if (ret) {
        xe_info(xe, "display: port %s: plugged in, and no DisplayPort receiver answers on AUX channel %u "
                "(error %d)%s", pd->name, port->vbt.aux_ch, -ret,
                port->vbt.hdmi ? ": an HDMI or DVI monitor, which this driver does not drive" : "");
    } else {
        port->dp_sink = true;
        ret = xe_dp_read_edid(xe, port->vbt.aux_ch, port->edid, sizeof(port->edid), &port->edid_len);
        if (ret || xe_edid_parse(port->edid, port->edid_len, &port->info) || !port->info.nmodes) {
            xe_info(xe, "display: port %s: DisplayPort %u.%u receiver, %u kHz x %u, and no usable EDID "
                    "(error %d, %u bytes)", pd->name, port->sink.dpcd[0] >> 4, port->sink.dpcd[0] & 0xf,
                    port->sink.max_rate, port->sink.max_lanes, -ret, port->edid_len);
            port->info.nmodes = 0;
        } else {
            const struct xe_mode *m = xe_display_pick_mode(&port->info, 0, 0, 0);

            usable = 1;
            xe_info(xe, "display: port %s: \"%s\", DisplayPort %u.%u, up to %u kHz x %u lanes%s; %u modes, "
                    "preferred %ux%u at %u.%03u Hz (%u kHz)", pd->name, port->info.name,
                    port->sink.dpcd[0] >> 4, port->sink.dpcd[0] & 0xf, port->sink.max_rate,
                    port->sink.max_lanes, port->sink.tps4 ? ", TPS4" : port->sink.tps3 ? ", TPS3" : "",
                    port->info.nmodes, m->hdisplay, m->vdisplay, xe_mode_refresh_mhz(m) / 1000,
                    xe_mode_refresh_mhz(m) % 1000, m->clock);
        }
    }
    if (!keep_aux)
        aux_power(xe, (enum xe_port_id)p, false);
    return usable;
}

/* A monitor of either kind that answered with modes: one a head can light. */
bool xe_display_port_usable(const struct xe_display_port *port)
{
    return (port->dp_sink || port->hdmi_sink) && port->info.nmodes;
}

/*
 * The port a head that is not told which lights (and whose monitor the state of an unlit head describes): the
 * first with a monitor this driver can light that no other head has lit, DisplayPort before HDMI. (So the two
 * DisplayPort monitors a configuration of two heads had before HDMI was driven stay on the heads they were on, and
 * an HDMI monitor beside them is the third.) -1: none.
 */
int xe_display_auto_port(const struct xe_display *d, const struct xe_display_head *h)
{
    unsigned int pass, p, i;

    for (pass = 0; pass < 2; pass++) {
        for (p = 0; p < XE_PORT_COUNT; p++) {
            const struct xe_display_port *port = &d->ports[p];
            bool others = false;

            if (!xe_display_port_usable(port) || port->hdmi_sink != (pass == 1))
                continue;
            for (i = 0; i < XE_DISPLAY_HEADS; i++)
                if (&d->head[i] != h && d->head[i].active && d->head[i].port == p)
                    others = true;
            if (!others)
                return (int)p;
        }
    }
    return -1;
}

/*
 * Looks at every port: its hot-plug pin, and where something is plugged into a DisplayPort output, the receiver's
 * capabilities and the monitor's EDID. Returns how many outputs could be lit, or a negative error.
 */
int xe_display_detect(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    u32 live;
    unsigned int p;
    int usable = 0;

    if (!d->hw_ready)
        return -XE_ENODEV;
    xe_os_checkpoint(xe->os, "display: detect");
    /* (an HDMI port whose pin is down is asked over its DDC pins whether a monitor is there: xe_display_ddc_probe) */
    live = xe_display_hpd_live(xe);
    for (p = 0; p < XE_PORT_COUNT; p++)
        if (!((live >> p) & 1) && xe_display_ddc_probe(xe, p))
            xe_info(xe, "display: port %s: its hot-plug pin is down and a monitor answers on its DDC pins: taken as "
                    "plugged in", xe_port_descs[p].name);
    live = xe_display_hpd_live(xe);
    for (p = 0; p < XE_PORT_COUNT; p++) {
        struct xe_display_port *port = &d->ports[p];

        /* (a pin of a port the board does not have floats: only the table's ports count) */
        port->connected = port->vbt.present && ((live >> p) & 1);
        port->dp_sink = false;
        port->hdmi_sink = false;
        port->edid_len = 0;
        port->silent = 0;
        memset(&port->info, 0, sizeof(port->info));
        if (!port->vbt.present || !port->connected)
            continue;
        usable += port_read(xe, p, port);
    }
    if (!usable)
        xe_info(xe, "display: nothing this driver can light is plugged in (hot-plug pins %#x)", live);
    xe_info(xe, "display: hot-plug pins: SDEISR %#x, SHOTPLUG_CTL_DDI %#x, SHOTPLUG_CTL_TC %#x", d->hpd_isr,
            rd(xe, XD_SHOTPLUG_CTL_DDI), rd(xe, XD_SHOTPLUG_CTL_TC));
    return usable;
}

/*
 * One port looked at anew, the others left as they are: what hot-plug needs, where a look at every port would
 * read a list of modes anew under a framebuffer driver that knows another monitor's modes by their numbers.
 *
 * 1: a monitor this driver can light is there; 0: nothing is, or nothing it can light. What the port is known to
 * have is replaced by what was found, and port->changes counts when that is another monitor than before (another
 * EDID), or none where one was. One case keeps what was known: a port a head has lit whose monitor is plugged in
 * and does not answer (a monitor that is waking, or one whose AUX channel is busy for an instant). Then the
 * answer is -XE_EAGAIN, at most XE_DETECT_SILENT_LOOKS times in a row; after that the monitor counts as gone.
 */
#define XE_DETECT_SILENT_LOOKS  3

int xe_display_detect_port(struct xe_device *xe, unsigned int p)
{
    struct xe_display *d = &xe->display;
    struct xe_display_port *port, *seen;
    bool had, same;
    int usable;

    if (!d->hw_ready || p >= XE_PORT_COUNT)
        return -XE_ENODEV;
    port = &d->ports[p];
    had = xe_display_port_usable(port);
    if (port->vbt.present && !((xe_display_hpd_live(xe) >> p) & 1))
        (void)xe_display_ddc_probe(xe, p);  /* (an HDMI port whose pin is down: is a monitor there all the same?) */
    if (!port->vbt.present || !((xe_display_hpd_live(xe) >> p) & 1)) {
        if (had) {
            port->changes++;
            xe_info(xe, "display: port %s: \"%s\" is unplugged", xe_port_descs[p].name, port->info.name);
        }
        port->connected = port->dp_sink = port->hdmi_sink = false;
        port->edid_len = 0;
        port->silent = 0;
        memset(&port->info, 0, sizeof(port->info));
        return 0;
    }
    seen = xe_os_alloc(xe->os, sizeof(*seen));
    if (!seen) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    memset(seen, 0, sizeof(*seen));
    seen->vbt = port->vbt;
    usable = port_read(xe, p, seen);
    if (!usable && had && head_on_port(d, p) && port->silent < XE_DETECT_SILENT_LOOKS) {
        port->silent++;
        xe_os_free(xe->os, seen, sizeof(*seen));
        return -XE_EAGAIN;
    }
    same = usable && had && seen->edid_len == port->edid_len && !memcmp(seen->edid, port->edid, port->edid_len);
    if (!same && (had || usable))
        port->changes++;
    port->connected = true;
    port->dp_sink = seen->dp_sink;
    port->hdmi_sink = seen->hdmi_sink;
    port->sink = seen->sink;
    memcpy(port->edid, seen->edid, sizeof(port->edid));
    port->edid_len = seen->edid_len;
    port->info = seen->info;
    port->silent = 0;
    xe_os_free(xe->os, seen, sizeof(*seen));
    return usable;
}

/*
 * A number for the monitor on a port, from the EDID it gave at the last look (FNV-1a over all of it): the same
 * number is the same monitor to whoever remembers one. 0: no monitor this driver can light is known there.
 */
u64 xe_display_monitor_key(const struct xe_device *xe, unsigned int p)
{
    const struct xe_display_port *port;
    u64 key = 0xcbf29ce484222325ull;
    u32 i;

    if (p >= XE_PORT_COUNT)
        return 0;
    port = &xe->display.ports[p];
    if (!xe_display_port_usable(port) || !port->edid_len || port->edid_len > sizeof(port->edid))
        return 0;
    for (i = 0; i < port->edid_len; i++)
        key = (key ^ port->edid[i]) * 0x100000001b3ull;
    return key ? key : 1;
}

/* What DPCD 0x202..0x205 say of a link of `lanes`: every lane locked, the lanes aligned. */
static bool link_status_ok(const u8 *st, unsigned int lanes)
{
    const u8 lane_mask = lanes >= 2 ? 0x77 : 0x07;

    return (st[0] & lane_mask) == lane_mask && (lanes < 4 || (st[1] & 0x77) == 0x77) && (st[2] & 0x01);
}

/*
 * A monitor pulsed its hot-plug pin (a short pulse: "look at me"), or took it away for a moment: is the link a
 * head lit still what it was trained to be? Reads the receiver's interrupt vector and link status (intel_dp.c,
 * intel_dp_short_pulse: intel_dp_check_device_service_irq, intel_dp_check_link_state) and acknowledges the vector.
 * 0: the link stands. -XE_EIO: the receiver lost it (the caller sets the mode again, which trains it anew).
 * -XE_ENODEV: nothing lit on that head, or the receiver does not answer.
 */
int xe_display_link_check(struct xe_device *xe, unsigned int head)
{
    struct xe_display *d = &xe->display;
    struct xe_display_head *h;
    unsigned int aux;
    u8 st[6];

    if (!d->hw_ready || head >= XE_DISPLAY_HEADS || !d->head[head].active)
        return -XE_ENODEV;
    h = &d->head[head];
    if (h->hdmi) {
        /*
         * TMDS has no link to lose, with one exception: a monitor that is sent scrambled TMDS forgets that it was
         * told so when it loses power or its cable for a moment, and then shows noise or nothing. Linux looks at
         * the monitor's TMDS configuration after a pulse on the pin and sets the mode again when it is not what
         * the port sends (intel_hdmi_reset_link); so does this, through the caller.
         */
        const struct xe_display_port *port = &d->ports[h->port];
        u8 cfg = 0;

        if (!h->hdmi_scrambling)
            return 0;
        if (xe_gmbus_read(xe, port->vbt.ddc_pin, XE_SCDC_ADDR, 0x20, &cfg, 1))
            return -XE_ENODEV;
        if ((cfg & 0x3) == (0x1 | (h->hdmi_high_ratio ? 0x2 : 0)))
            return 0;
        xe_info(xe, "display: the monitor on port %s has lost its scrambling setting (SCDC TMDS configuration %02x)",
                xe_port_descs[h->port].name, cfg);
        return -XE_EIO;
    }
    aux = d->ports[h->port].vbt.aux_ch;
    /* 0x200 sink count, 0x201 the interrupt vector, 0x202.. lane status, alignment, sink status */
    if (xe_dp_aux_native_read(xe, aux, 0x200, st, sizeof(st)) < 0)
        return -XE_ENODEV;
    if (st[1])
        (void)xe_dp_aux_native_write(xe, aux, 0x201, &st[1], 1);
    memcpy(h->link.status, st + 2, 4);
    if (!link_status_ok(st + 2, h->link.lanes)) {
        xe_info(xe, "display: the receiver on port %s reports the link lost (lane status %02x %02x, align %02x, "
                "interrupt vector %02x)", xe_port_descs[h->port].name, st[2], st[3], st[4], st[1]);
        return -XE_EIO;
    }
    return 0;
}

/* --- the framebuffer ---------------------------------------------------------------------------------------------- */
static void fb_release(struct xe_device *xe, struct xe_display_head *h)
{
    struct xe_display_fb *fb = &h->fb;

    if (!fb->bytes)
        return;
    xe_ggtt_unmap_range(xe, h->ggtt_base, (u32)(fb->bytes >> XE_PAGE_SHIFT));
    if (!fb->fixed)
        xe_ttm_vram_mgr_free(xe, fb->vram_offset, fb->bytes);
    memset(fb, 0, sizeof(*fb));
}

/* What a framebuffer of width x height takes: rows of a multiple of 64 bytes (the plane's unit), whole 64 KiB. */
u64 xe_display_fb_bytes(u32 width, u32 height, u32 *stride)
{
    const u32 row = ALIGN(width * 4, 64u);

    if (stride)
        *stride = row;
    return ALIGN((u64)row * height, FB_ALIGN);
}

/* May a framebuffer of that size live in the place the request names? */
static bool fb_fixed_fits(const struct xe_device *xe, const struct xe_display_request *req, u32 width, u32 height)
{
    const u64 bytes = xe_display_fb_bytes(width, height, NULL);

    return !(req->fb_vram_offset & (XE_PAGE_SIZE - 1)) && bytes <= req->fb_capacity && bytes <= FB_GGTT_BYTES &&
           req->fb_vram_offset < xe->vram.cpu_visible && req->fb_capacity <= xe->vram.cpu_visible - req->fb_vram_offset;
}

/*
 * Video memory the CPU reaches, for width x height in 32 bits, behind the head's range of the global GTT:
 * allocated here, or the place the request names (checked by the caller with fb_fixed_fits).
 */
static int fb_create(struct xe_device *xe, struct xe_display_head *h, u32 width, u32 height,
                     const struct xe_display_request *req)
{
    u32 stride;
    const u64 bytes = xe_display_fb_bytes(width, height, &stride);
    u64 offset;
    int ret;

    if (!h->ggtt_bytes) {
        ret = xe_ggtt_alloc_range(xe, FB_GGTT_BYTES, &h->ggtt_base);
        if (ret) {
            xe_err(xe, "display: no room in the global GTT for a framebuffer (error %d)", -ret);
            return ret;
        }
        h->ggtt_bytes = FB_GGTT_BYTES;
    }
    if (bytes > h->ggtt_bytes)
        return -XE_E2BIG;
    if (req->fb_fixed) {
        offset = req->fb_vram_offset;
    } else {
        ret = xe_ttm_vram_mgr_alloc(xe, bytes, FB_ALIGN, XE_VRAM_ALLOC_VISIBLE, &offset);
        if (ret) {
            xe_err(xe, "display: no %llu KiB of CPU-reachable video memory for a %ux%u framebuffer (error %d)",
                   (unsigned long long)(bytes >> 10), width, height, -ret);
            return ret;
        }
    }
    ret = xe_ggtt_map_vram(xe, h->ggtt_base, offset, bytes);
    if (ret) {
        if (!req->fb_fixed)
            xe_ttm_vram_mgr_free(xe, offset, bytes);
        return ret;
    }
    h->fb.fixed = req->fb_fixed;
    h->fb.vram_offset = offset;
    h->fb.bytes = bytes;
    h->fb.ggtt = h->ggtt_base;
    h->fb.width = width;
    h->fb.height = height;
    h->fb.stride = stride;
    return 0;
}

/* --- off ----------------------------------------------------------------------------------------------------------- */
static const struct xe_port_desc *port_by_ddi(unsigned int ddi, unsigned int *id)
{
    unsigned int p;

    for (p = 0; p < XE_PORT_COUNT; p++) {
        if (xe_port_descs[p].ddi == ddi) {
            if (id)
                *id = p;
            return &xe_port_descs[p];
        }
    }
    return NULL;
}

/*
 * Switches one pipe off with whatever feeds it, in Linux's order: planes, transcoder, its DDI function, the
 * scaler, then the port: its buffer, the transcoder's clock, the port's lane power, its PLL. Works on a pipe this
 * driver lit and on one a firmware lit (which is how a firmware's picture is taken over).
 */
static void pipe_off(struct xe_device *xe, unsigned int pipe)
{
    struct xe_display *d = &xe->display;
    const struct xe_display_head *h = head_on_pipe(d, pipe);
    const u32 conf = rd(xe, XD_TRANSCONF(pipe));
    const u32 func = rd(xe, XD_TRANS_DDI_FUNC_CTL(pipe));
    const bool ours = h != NULL;
    const struct xe_port_desc *pd = NULL;
    unsigned int port_id = 0, n;
    u32 v;

    if (conf == ~0u)
        return;
    if (ours) {                             /* this driver's own: the port is known, however far the mode set got */
        port_id = h->port;
        pd = &xe_port_descs[port_id];
    } else if (func != ~0u && (func & XD_TRANS_DDI_PORT_MASK)) {
        pd = port_by_ddi(XD_TRANS_DDI_PORT_OF(func), &port_id);
    }

    for (n = 0; n < 5; n++) {
        wr(xe, XD_PLANE_CTL_N(pipe, n), 0);
        wr(xe, XD_PLANE_SURF_N(pipe, n), 0);
    }
    wr(xe, XD_CURCNTR(pipe), 0);
    wr(xe, XD_CURBASE(pipe), 0);
    if (conf & XD_TRANSCONF_ENABLE) {
        xe_os_usleep(40000);                /* the plane's off takes effect at the next vertical blank */
        wr(xe, XD_TRANSCONF(pipe), conf & ~XD_TRANSCONF_ENABLE);
        rmw(xe, XD_CHICKEN_TRANS(pipe), XD_FECSTALL_DIS_DPTSTREAM_DPTTG, 0);
        if (wait_reg(xe, XD_TRANSCONF(pipe), XD_TRANSCONF_STATE_ENABLE, 0, 100000, &v))
            xe_err(xe, "display: pipe %c did not stop (TRANSCONF %#x)", 'A' + pipe, v);
    }
    wr(xe, XD_TRANS_DDI_FUNC_CTL2(pipe), 0);
    if (func != ~0u)
        wr(xe, XD_TRANS_DDI_FUNC_CTL(pipe), func & ~(XD_TRANS_DDI_FUNC_ENABLE | XD_TRANS_DDI_PORT_MASK |
                                                      XD_TRANS_DDI_MODE_SELECT_MASK));
    wr(xe, XD_PS_CTRL(pipe), 0);
    wr(xe, XD_PS_WIN_POS(pipe), 0);
    wr(xe, XD_PS_WIN_SZ(pipe), 0);

    if (pd) {
        const bool hdmi = ours ? h->hdmi : func != ~0u && (func & XD_TRANS_DDI_FUNC_ENABLE) &&
                                           XD_TRANS_DDI_MODE_OF(func) <= 1;
        u8 d3 = 0x02;

        /* the receiver may sleep (DPCD SET_POWER D3), if there is one: a monitor that was unplugged is not asked */
        if (ours && !hdmi && h->link.trained && ((xe_display_hpd_live(xe) >> port_id) & 1))
            (void)xe_dp_aux_native_write(xe, d->ports[port_id].vbt.aux_ch, 0x600, &d3, 1);
        /* an HDMI output's data islands off with it (intel_ddi_post_disable_hdmi: set_infoframes, false) */
        if (hdmi)
            rmw(xe, XD_HSW_TVIDEO_DIP_CTL(pipe), XD_VIDEO_DIP_ENABLES, 0);
        v = rd(xe, XD_DDI_BUF_CTL(pd->ddi));
        if (v & XD_DDI_BUF_CTL_ENABLE)
            wr(xe, XD_DDI_BUF_CTL(pd->ddi), v & ~XD_DDI_BUF_CTL_ENABLE);
        rmw(xe, XD_DP_TP_CTL(pipe), XD_DP_TP_CTL_ENABLE, 0);
        if (v & XD_DDI_BUF_CTL_ENABLE)
            (void)wait_reg(xe, XD_DDI_BUF_CTL(pd->ddi), XD_DDI_BUF_IS_IDLE, XD_DDI_BUF_IS_IDLE, 1000, NULL);
        wr(xe, XD_TRANS_CLK_SEL(pipe), 0);
        (void)xe_display_power_well(xe, XD_ICL_PWR_WELL_CTL_DDI2, pd->ddi, false, false, "DDI IO");
        xe_dp_mpllb_disable(xe, pd->phy);
        if (ours && !hdmi)
            aux_power(xe, (enum xe_port_id)port_id, false);
    } else {
        wr(xe, XD_TRANS_CLK_SEL(pipe), 0);
    }
}

static bool pipe_well_up(struct xe_device *xe, unsigned int pipe)
{
    return rd(xe, XD_HSW_PWR_WELL_CTL2) & XD_PWR_WELL_STATE(XD_PW_IDX_PW_A + pipe);
}

/* The slices of the data buffer the lit heads have between them, and the first one always (intel_dbuf_enabled_slices:
 * "we always enable slice S1 as per the Bspec display initialization sequence"). */
static u32 dbuf_slices_wanted(const struct xe_display *d)
{
    u32 mask = 0x1;
    unsigned int i;

    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        if (d->head[i].active)
            mask |= d->head[i].slices;
    return mask;
}

static void head_dark(struct xe_device *xe, struct xe_display_head *h)
{
    fb_release(xe, h);
    h->active = false;
    h->scaled = false;
    h->flipped = false;
    h->flip_surf = 0;
    h->cursor.on = false;                   /* (pipe_off switched the plane off; the picture and the place are kept) */
    scanout_reap(xe);                       /* (a client's buffer this head still showed is nobody's now) */
    memset(&h->link, 0, sizeof(h->link));
}

/* Every running pipe that is no head's: somebody else lit it (a firmware). Off, in order, and its power with it. */
static void foreign_pipes_off(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    unsigned int p;

    for (p = 0; p < XE_MAX_PIPES; p++) {
        u32 conf;

        if (!pipe_well_up(xe, p) || head_on_pipe(d, p))
            continue;
        conf = rd(xe, XD_TRANSCONF(p));
        if (conf == ~0u || !(conf & XD_TRANSCONF_ENABLE))
            continue;
        xe_info(xe, "display: pipe %c was lit by somebody else: switched off", 'A' + p);
        d->took_over = true;
        pipe_off(xe, p);
        (void)xe_display_power_well(xe, XD_HSW_PWR_WELL_CTL2, XD_PW_IDX_PW_A + p, false, false, "pipe");
    }
}

/*
 * One head dark: its pipe and port, its pipe's power, its framebuffer, and (slices) its slices of the data buffer.
 * The slices are touched only where this driver has set them: for a head that was lit, or for a mode set that
 * failed beside the other head's picture. A head that was never lit has none, and the ones that are powered may
 * be a firmware's running pipe's (xe_display_hw_init leaves them for that reason).
 */
static void head_off(struct xe_device *xe, struct xe_display_head *h, bool slices)
{
    struct xe_display *d = &xe->display;

    if (h->active) {
        slices = true;
        xe_display_irq_disable_head(xe, (unsigned int)(h - d->head));
        pipe_off(xe, h->pipe);
        if (pipe_well_up(xe, h->pipe))
            (void)xe_display_power_well(xe, XD_HSW_PWR_WELL_CTL2, XD_PW_IDX_PW_A + h->pipe, false, false, "pipe");
    }
    head_dark(xe, h);
    if (slices)
        (void)xe_display_dbuf_slices(xe, dbuf_slices_wanted(d));
}

/* One head dark; the other head's picture, and anybody else's, is not touched by any of it. */
void xe_display_head_off(struct xe_device *xe, unsigned int head)
{
    struct xe_display *d = &xe->display;

    if (!d->hw_ready || head >= XE_DISPLAY_HEADS)
        return;
    d->head[head].asleep = false;
    head_off(xe, &d->head[head], false);
}

static void save_head_resume(const struct xe_device *xe, const struct xe_display_head *h, struct xe_display_resume *r)
{
    const struct xe_display *d = &xe->display;
    const struct xe_display_port *port;
    unsigned int k;

    memset(r, 0, sizeof(*r));
    if (!h->active || !h->fb.bytes || h->port >= XE_PORT_COUNT)
        return;
    port = &d->ports[h->port];
    r->lit = true;
    r->fb_owned = !h->fb.fixed;
    r->flipped = h->flipped;
    r->flip_slot = h->flip_slot;
    r->req.port = h->port;
    for (k = 0; k < port->info.nmodes; k++)
        if (!memcmp(&port->info.modes[k], &h->mode, sizeof(h->mode)))
            break;
    if (k < port->info.nmodes) {
        r->req.mode_index = k + 1;
    } else {
        r->req.width = h->mode.hdisplay;
        r->req.height = h->mode.vdisplay;
        r->req.refresh_hz = (xe_mode_refresh_mhz(&h->mode) + 500) / 1000;
    }
    r->req.fb_width = h->fb.width;
    r->req.fb_height = h->fb.height;
    r->req.bpc = h->bpc;
    r->req.fb_fixed = true;
    r->req.fb_vram_offset = h->fb.vram_offset;
    r->req.fb_capacity = h->fb.bytes;
    if (h->hdmi) {
        r->req.hdmi_level_plus1 = (u8)(h->hdmi_level + 1);
        r->req.hdmi_dvi = !h->hdmi_mode;
    }
}

/* Display sleep and wake (kPowerDoze / kConnectionPower): powers down the head's pipe and DP sink (D3) while
 * remembering its mode and framebuffer so wake relights the exact same picture without disturbing macOS layout. */
int xe_display_head_power(struct xe_device *xe, unsigned int head, bool on)
{
    struct xe_display *d = &xe->display;
    struct xe_display_head *h;
    int ret;

    if (!d->hw_ready || head >= XE_DISPLAY_HEADS)
        return -XE_ENODEV;
    h = &d->head[head];
    if (!on) {
        if (h->asleep)
            return 0;
        if (!h->active)
            return -XE_ENODEV;
        save_head_resume(xe, h, &h->sleep_saved);
        h->sleep_saved.flipped = false;
        h->asleep = true;
        head_off(xe, h, true);
        xe_info(xe, "display: head %u asleep (pipe %c off, DP sink D3)", head, 'A' + h->pipe);
        return 0;
    }
    if (!h->asleep)
        return 0;
    h->asleep = false;
    if (!h->sleep_saved.lit)
        return 0;
    if (h->sleep_saved.fb_owned)
        h->fb.fixed = true;
    ret = xe_display_modeset(xe, head, &h->sleep_saved.req);
    if (ret)
        ret = xe_display_modeset(xe, head, &h->sleep_saved.req);
    if (h->sleep_saved.fb_owned && h->fb.bytes && h->fb.vram_offset == h->sleep_saved.req.fb_vram_offset)
        h->fb.fixed = false;
    if (!ret)
        xe_info(xe, "display: head %u awake (pipe %c relit)", head, 'A' + h->pipe);
    else
        xe_err(xe, "display: head %u failed to wake (error %d)", head, -ret);
    return ret;
}

/* Everything dark: this driver's outputs, and any pipe somebody else left running. */
void xe_display_disable(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    unsigned int p, i;

    if (!d->hw_ready)
        return;
    xe_os_checkpoint(xe->os, "display: off");
    /* (in the pipes' order, whoever lit each) */
    for (p = 0; p < XE_MAX_PIPES; p++) {
        struct xe_display_head *h = head_on_pipe(d, p);
        u32 conf;

        if (!pipe_well_up(xe, p))
            continue;
        conf = rd(xe, XD_TRANSCONF(p));
        if (conf == ~0u || (!(conf & XD_TRANSCONF_ENABLE) && !h))
            continue;
        if (!h) {
            xe_info(xe, "display: pipe %c was lit by somebody else: switched off", 'A' + p);
            d->took_over = true;
        }
        pipe_off(xe, p);
        if (h)
            h->active = false;              /* (its port is off: nothing of it is undone a second time) */
        (void)xe_display_power_well(xe, XD_HSW_PWR_WELL_CTL2, XD_PW_IDX_PW_A + p, false, false, "pipe");
    }
    for (i = 0; i < XE_DISPLAY_HEADS; i++) {
        if (d->head[i].active)              /* (a mode set that ended before its pipe had power) */
            pipe_off(xe, d->head[i].pipe);
        d->head[i].active = false;
    }
    (void)xe_display_dbuf_slices(xe, 0x1);
    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        head_dark(xe, &d->head[i]);
}

/* --- on ------------------------------------------------------------------------------------------------------------ */
static void write_timings(struct xe_device *xe, unsigned int t, const struct xe_mode *m)
{
    /* the vertical blank starts with the last active line: no latency, and the register's own start is unused */
    wr(xe, XD_TRANS_SET_CONTEXT_LATENCY(t), 0);
    wr(xe, XD_TRANS_VSYNCSHIFT(t), 0);
    wr(xe, XD_TRANS_HTOTAL(t), ((u32)(m->htotal - 1) << 16) | (u32)(m->hdisplay - 1));
    wr(xe, XD_TRANS_HBLANK(t), ((u32)(m->htotal - 1) << 16) | (u32)(m->hdisplay - 1));
    wr(xe, XD_TRANS_HSYNC(t), ((u32)(m->hsync_end - 1) << 16) | (u32)(m->hsync_start - 1));
    wr(xe, XD_TRANS_VTOTAL(t), ((u32)(m->vtotal - 1) << 16) | (u32)(m->vdisplay - 1));
    wr(xe, XD_TRANS_VBLANK(t), (u32)(m->vtotal - 1) << 16);
    wr(xe, XD_TRANS_VSYNC(t), ((u32)(m->vsync_end - 1) << 16) | (u32)(m->vsync_start - 1));
}

static void cursor_apply(struct xe_device *xe, struct xe_display_head *h, bool force);

static void write_plane(struct xe_device *xe, struct xe_display_head *h, bool arm)
{
    const struct xe_display_fb *fb = &h->fb;
    const unsigned int pipe = h->pipe;
    const u32 ddb_end = (u32)h->ddb_start + h->ddb_count;
    unsigned int level;

    wr(xe, XD_PLANE_STRIDE(pipe), fb->stride / 64);
    wr(xe, XD_PLANE_POS(pipe), 0);
    wr(xe, XD_PLANE_SIZE(pipe), ((fb->height - 1) << 16) | (fb->width - 1));
    wr(xe, XD_PLANE_KEYVAL(pipe), 0);
    wr(xe, XD_PLANE_KEYMSK(pipe), 0);
    wr(xe, XD_PLANE_KEYMAX(pipe), XD_PLANE_KEYMAX_ALPHA(0xff));
    wr(xe, XD_PLANE_OFFSET(pipe), 0);
    wr(xe, XD_PLANE_COLOR_CTL(pipe), XD_PLANE_COLOR_PLANE_GAMMA_DISABLE);
    wr(xe, XD_PLANE_WM(pipe, 0), XD_PLANE_WM_EN | XD_PLANE_WM_LINES(h->wm.lines) | h->wm.blocks);
    for (level = 1; level < 8; level++)
        wr(xe, XD_PLANE_WM(pipe, level), 0);
    wr(xe, XD_PLANE_WM_TRANS(pipe), 0);
    wr(xe, XD_PLANE_BUF_CFG(pipe), XD_PLANE_BUF_END(h->wm.ddb_end - 1) | XD_PLANE_BUF_START(h->wm.ddb_start));
    for (level = 0; level < 8; level++)
        wr(xe, XD_CUR_WM(pipe, level), 0);
    wr(xe, XD_CUR_WM_TRANS(pipe), 0);
    wr(xe, XD_CUR_BUF_CFG(pipe), XD_PLANE_BUF_END(ddb_end - 1) | XD_PLANE_BUF_START(ddb_end - DDB_CURSOR));
    if (arm) {
        /* the control register arms itself when the plane was off; the surface register arms the rest.
         * Keep XRGB_8888 for the 32-bit XRGB8888 linear framebuffer even when the pipe/link outputs 10 bpc. */
        wr(xe, XD_PLANE_CTL(pipe), XD_PLANE_CTL_ENABLE | XD_PLANE_CTL_ARB_SLOTS(1) |
           (h->fb_10bit ? XD_PLANE_CTL_FORMAT_XRGB_2101010 : XD_PLANE_CTL_FORMAT_XRGB_8888) |
           XD_PLANE_CTL_TILED_LINEAR);
        wr(xe, XD_PLANE_SURF(pipe), fb->ggtt);
        /* (the head's own framebuffer again, whatever a flip had put there; and the pointer's plane, whose
         * watermark the lines above have just switched off, as it is wanted) */
        h->flipped = false;
        h->flip_tiled = false;
        h->flip_surf = fb->ggtt;
        cursor_apply(xe, h, true);
    }
}

/* Opt-in 10-bit XRGB2101010 primary plane format for all heads (arcxefb10bit=1). */
void xe_display_set_fb_10bit(struct xe_device *xe, bool on)
{
    unsigned int i;

    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        xe->display.head[i].fb_10bit = on;
}

/* The plane of a mode that was set with the plane left off (so that the framebuffer could be painted first). */
int xe_display_plane_on(struct xe_device *xe, unsigned int head)
{
    if (head >= XE_DISPLAY_HEADS || !xe->display.head[head].active)
        return -XE_ENODEV;
    write_plane(xe, &xe->display.head[head], true);
    return 0;
}

static u32 wm_latency_us(struct xe_device *xe)
{
    u32 val = 0;

    /* GEN9_PCODE_READ_MEM_LATENCY, first set: level 0 in the low byte; a card that reports 0 gets Linux's 3 us */
    if (xe_pcode_read(xe, 0x6, &val) || !(val & 0xff))
        return 3;
    return val & 0xff;
}

/*
 * The pipe and its port lit with what the head says (h->hdmi: which kind of output; for DisplayPort the link in
 * `choice`). DisplayPort in tgl_ddi_pre_enable_dp's order: the port's clock and power, the link trained, then the
 * transcoder and pipe, which start on a running link. HDMI in intel_ddi_pre_enable_hdmi's and intel_enable_ddi_hdmi's:
 * the port's clock and power, the transcoder and pipe started, and the port's buffer last, at the transmitter levels
 * of the configuration table. The plane is armed at the end unless `plane` is false.
 */
static int light(struct xe_device *xe, struct xe_display_head *h, enum xe_port_id port_id, const struct xe_mode *mode,
                 u32 fb_w, u32 fb_h, unsigned int bpc, const struct link_choice *choice, bool plane)
{
    struct xe_display *d = &xe->display;
    struct xe_display_port *port = &d->ports[port_id];
    const struct xe_port_desc *pd = &xe_port_descs[port_id];
    const unsigned int pipe = h->pipe, t = h->pipe;
    const u32 bpp = bpc * 3;
    const u32 pixel_rate = pipe_pixel_rate(mode, fb_w, fb_h);
    u32 func, v, linetime;
    int ret;

    xe_os_checkpoint(xe->os, "display: port clock and power");
    if (h->hdmi) {
        struct xe_mpllb_state pll;

        memset(&h->link, 0, sizeof(h->link));
        ret = xe_hdmi_pll(mode->clock, &pll) ? xe_mpllb_enable(xe, pd->phy, &pll) : -XE_EINVAL;
    } else {
        h->link.rate = choice->rate;
        h->link.lanes = choice->lanes;
        ret = xe_dp_mpllb_enable(xe, pd->phy, choice->rate);
    }
    if (ret)
        return ret;
    ret = xe_display_power_well(xe, XD_ICL_PWR_WELL_CTL_DDI2, pd->ddi, true, false, "DDI IO");
    if (ret)
        return ret;
    wr(xe, XD_TRANS_CLK_SEL(t), XD_TRANS_CLK_SEL_PORT(pd->phy));
    func = XD_TRANS_DDI_SELECT_PORT(pd->ddi) | (bpc == 10 ? XD_TRANS_DDI_BPC_10 : XD_TRANS_DDI_BPC_8) |
           ((mode->flags & XE_MODE_PVSYNC) ? XD_TRANS_DDI_PVSYNC : 0) |
           ((mode->flags & XE_MODE_PHSYNC) ? XD_TRANS_DDI_PHSYNC : 0);
    if (h->hdmi) {
        /*
         * The data islands (hsw_set_infoframes), while the transcoder's DDI function is off: every one off first,
         * whatever whoever had the transcoder left. To an HDMI monitor HDMI mode, with the general control packet
         * (nothing to say at 8 bits a colour) and the AVI infoframe: the AVI one's data with its enable off, every
         * byte of the 32 written so that the hardware's ECC is right, then its enable (hsw_write_infoframe). Without
         * it some monitors guess the RGB range anew all the time, and a grey ramp flashes. To a DVI monitor, or
         * when asked, DVI mode: no data islands at all.
         */
        rmw(xe, XD_HSW_TVIDEO_DIP_CTL(t), XD_VIDEO_DIP_ENABLES, 0);
        if (h->hdmi_mode) {
            u32 dip = rd(xe, XD_HSW_TVIDEO_DIP_CTL(t)), k;

            wr(xe, XD_HSW_TVIDEO_DIP_GCP(t), 0);
            dip |= XD_VIDEO_DIP_ENABLE_GCP_HSW;
            wr(xe, XD_HSW_TVIDEO_DIP_CTL(t), dip);
            xe_hdmi_avi_infoframe(&port->info, mode, h->avi);
            for (k = 0; k < XD_VIDEO_DIP_DATA_SIZE; k += 4) {
                u32 w = 0;
                unsigned int b;

                for (b = 0; b < 4; b++)
                    if (k + b < XE_HDMI_AVI_BYTES)
                        w |= (u32)h->avi[k + b] << (8 * b);
                wr(xe, XD_HSW_TVIDEO_DIP_AVI_DATA(t, k / 4), w);
            }
            wr(xe, XD_HSW_TVIDEO_DIP_CTL(t), dip | XD_VIDEO_DIP_ENABLE_AVI_HSW);
            func |= XD_TRANS_DDI_MODE_SELECT_HDMI;
            /* HDMI 2.0 (intel_ddi_transcoder_func_reg_val_get): the transcoder scrambles, and above 340 MHz sends
             * the clock lane at a fortieth of the bit rate */
            if (h->hdmi_scrambling)
                func |= XD_TRANS_DDI_HDMI_SCRAMBLING;
            if (h->hdmi_high_ratio)
                func |= XD_TRANS_DDI_HIGH_TMDS_CHAR_RATE;
        } else {
            memset(h->avi, 0, sizeof(h->avi));
            func |= XD_TRANS_DDI_MODE_SELECT_DVI;
        }
        wr(xe, XD_TRANS_DDI_FUNC_CTL(t), func);
    } else {
        wr(xe, XD_TRANS_DP2_CTL(t), 0);
        func |= XD_TRANS_DDI_MODE_SELECT_DP_SST | XD_DDI_PORT_WIDTH(choice->lanes);
        wr(xe, XD_TRANS_DDI_FUNC_CTL(t), func);

        xe_os_checkpoint(xe->os, "display: link training");
        ret = xe_dp_link_train(xe, port_id, t, &port->sink, &h->link);
        if (ret) {
            d->train_failures++;
            return ret;
        }
        xe_dp_link_stop(xe, port_id, t);
        wr(xe, XD_TRANS_MSA_MISC(t), XD_MSA_MISC_SYNC_CLOCK | (bpc == 10 ? XD_MSA_MISC_10_BPC : XD_MSA_MISC_8_BPC));
    }

    xe_os_checkpoint(xe->os, "display: transcoder and pipe");
    wr(xe, XD_PIPESRC(pipe), ((fb_w - 1) << 16) | (fb_h - 1));
    wr(xe, XD_PIPE_MISC(pipe), (bpc == 10 ? XD_PIPE_MISC_BPC_10 : XD_PIPE_MISC_BPC_8) | XD_PIPE_MISC_PIXEL_ROUNDING_TRUNC);
    if (!h->hdmi) {
        xe_display_compute_m_n(bpp, choice->lanes, mode->clock, choice->rate, &h->data_m, &h->data_n, &h->link_m,
                               &h->link_n);
        wr(xe, XD_PIPE_DATA_M1(t), XD_TU_SIZE(64) | h->data_m);
        wr(xe, XD_PIPE_DATA_N1(t), h->data_n);
        wr(xe, XD_PIPE_LINK_M1(t), h->link_m);
        wr(xe, XD_PIPE_LINK_N1(t), h->link_n);
    } else {
        h->data_m = h->data_n = h->link_m = h->link_n = 0;
    }
    write_timings(xe, t, mode);
    wr(xe, XD_TRANS_VRR_CTL(t), 0);
    wr(xe, XD_TRANS_MULT(t), 0);
    rmw(xe, XD_CHICKEN_TRANS(t), XD_HSW_FRAME_START_DELAY_MASK, 0);
    wr(xe, XD_TRANSCONF(t), 0);
    (void)rd(xe, XD_TRANSCONF(t));

    if (h->scaled) {
        u32 x, y, w, hh;

        scaled_window(mode, fb_w, fb_h, &x, &y, &w, &hh);
        wr(xe, XD_PS_CTRL(pipe), XD_PS_SCALER_EN);
        wr(xe, XD_PS_VPHASE(pipe), XD_PS_Y_PHASE(0) | XD_PS_UV_RGB_PHASE(scaler_phase(fb_h, hh)));
        wr(xe, XD_PS_HPHASE(pipe), XD_PS_Y_PHASE(0) | XD_PS_UV_RGB_PHASE(scaler_phase(fb_w, w)));
        wr(xe, XD_PS_WIN_POS(pipe), (x << 16) | y);
        wr(xe, XD_PS_WIN_SZ(pipe), (w << 16) | hh);
    }
    /* no gamma, no colour matrix, a black background */
    wr(xe, XD_GAMMA_MODE(pipe), 0);
    wr(xe, XD_PIPE_CSC_MODE(pipe), 0);
    wr(xe, XD_SKL_BOTTOM_COLOR(pipe), 0);
    /* in eighths of a microsecond, rounded up as the Linux this was compared with on the card (6.18) rounds it */
    linetime = (mode->htotal * 1000u * 8u + mode->clock - 1) / mode->clock;
    wr(xe, XD_WM_LINETIME(pipe), linetime > 0x1ff ? 0x1ff : linetime);
    /* Display WA #1153 and Wa_1605353570 as on every pipe; underrun recovery off (its bit is inverted on DG2);
     * Wa_14010547955 */
    rmw(xe, XD_PIPE_CHICKEN(pipe), XD_UNDERRUN_RECOVERY_ENABLE_DG2,
        XD_PER_PIXEL_ALPHA_BYPASS_EN | XD_PIXEL_ROUNDING_TRUNC_FB_PASSTHRU | XD_DG2_RENDER_CCSTAG_4_3_EN);
    rmw(xe, XD_PIPE_MBUS_DBOX_CTL(pipe),
        XD_MBUS_DBOX_B2B_TRANSACTIONS_MAX_MASK | XD_MBUS_DBOX_B2B_TRANSACTIONS_DELAY_MASK |
        XD_MBUS_DBOX_REGULATE_B2B_TRANSACTIONS_EN | XD_MBUS_DBOX_BW_CREDIT_MASK | XD_MBUS_DBOX_B_CREDIT_MASK |
        XD_MBUS_DBOX_A_CREDIT_MASK,
        XD_MBUS_DBOX_B2B_TRANSACTIONS_MAX(16) | XD_MBUS_DBOX_B2B_TRANSACTIONS_DELAY(1) |
        XD_MBUS_DBOX_REGULATE_B2B_TRANSACTIONS_EN | XD_MBUS_DBOX_BW_CREDIT(2) | XD_MBUS_DBOX_B_CREDIT(12) |
        XD_MBUS_DBOX_A_CREDIT(2));
    h->latency_us = wm_latency_us(xe);
    ret = compute_wm(pixel_rate, mode->htotal, fb_w, h->latency_us, h->ddb_count - DDB_CURSOR, &h->wm);
    if (ret) {
        xe_err(xe, "display: no watermark for %ux%u at %u kHz fits the data buffer", fb_w, fb_h, pixel_rate);
        return ret;
    }
    /* (counted from the first slice of the pipe's own memory bus; the cursor's blocks above the plane's) */
    h->wm.ddb_start = h->ddb_start;
    h->wm.ddb_end = (u16)(h->ddb_start + h->ddb_count - DDB_CURSOR);
    write_plane(xe, h, false);

    xe_os_checkpoint(xe->os, "display: enable the transcoder");
    wr(xe, XD_TRANS_DDI_FUNC_CTL2(t), 0);
    wr(xe, XD_TRANS_DDI_FUNC_CTL(t), func | XD_TRANS_DDI_FUNC_ENABLE);
    rmw(xe, XD_PIPE_ARB_CTL(pipe), 0, XD_PIPE_ARB_USE_PROG_SLOTS);     /* Wa_22012358565 */
    wr(xe, XD_TRANSCONF(t), XD_TRANSCONF_ENABLE);
    (void)rd(xe, XD_TRANSCONF(t));
    if (wait_reg(xe, XD_TRANSCONF(t), XD_TRANSCONF_STATE_ENABLE, XD_TRANSCONF_STATE_ENABLE, 100000, &v)) {
        xe_err(xe, "display: pipe %c did not start (TRANSCONF %#x)", 'A' + pipe, v);
        return -XE_ETIMEDOUT;
    }
    if (h->hdmi) {
        /* the port: every lane at the table's level, then its buffer, which must leave idle within 1.2 ms on a
         * DG2 (intel_wait_ddi_buf_active). The port width and the levels of DisplayPort mean nothing to TMDS. */
        xe_os_checkpoint(xe->os, "display: the HDMI port's buffer");
        /*
         * What the monitor is to expect, said over its status registers before the port sends anything
         * (intel_enable_ddi_hdmi, intel_hdmi_handle_sink_scrambling): scrambled or not, and the clock lane at a
         * tenth or a fortieth of the bit rate. Also when it is neither: a monitor that can scramble may have been
         * left scrambling by whoever drove it last. HDMI 2.0 has the source wait 1 to 100 ms after the clock ratio
         * was written (drm_scdc_set_high_tmds_clock_ratio waits up to 2 ms).
         */
        if (port->info.scdc && port->info.scramble) {
            const int r = xe_scdc_tmds_config(xe, port->vbt.ddc_pin, h->hdmi_scrambling, h->hdmi_high_ratio);

            if (r)
                xe_err(xe, "display: the monitor on port %s did not take %s over its status registers (error %d)%s",
                       pd->name, h->hdmi_scrambling ? "the scrambling" : "its scrambling off", -r,
                       h->hdmi_scrambling ? ": it will show nothing" : "");
            xe_os_usleep(2000);
        }
        xe_snps_set_level(xe, pd->phy, h->hdmi_level);
        wr(xe, XD_DDI_BUF_CTL(pd->ddi), XD_DDI_BUF_CTL_ENABLE |
           (port->vbt.lane_reversal ? XD_DDI_BUF_PORT_REVERSAL : 0));
        /* (Linux waits up to 1.2 ms on a DG2 and goes on whatever it finds: intel_wait_ddi_buf_active) */
        if (wait_reg(xe, XD_DDI_BUF_CTL(pd->ddi), XD_DDI_BUF_IS_IDLE, 0, 1200, &v))
            xe_err(xe, "display: port %s's buffer stayed idle (DDI_BUF_CTL %#x)", pd->name, v);
        /*
         * A monitor that slept wakes when the clock comes, and may then have forgotten what it was told a moment
         * before: its TMDS configuration reads 0 again and it locks to nothing (seen on a card with a 3840 x 2160
         * monitor that had shown nothing since the boot: "sees the clock yes, channels locked none", and the same
         * mode set a few seconds later took). Linux finds this at the pulse the waking monitor gives its hot-plug
         * pin and sets the mode again (intel_hdmi_reset_link); here the monitor's setting is looked at while the
         * mode is being set: where it is not what the port sends, the port's buffer stops, the monitor is told
         * again, and the buffer starts (HDMI 2.0: nothing is sent while the monitor's clock ratio is changed). A
         * few times, a tenth of a second apart; what is lost later is the hot-plug look's to find
         * (xe_display_link_check).
         */
        if (h->hdmi_scrambling && port->info.scdc) {
            const u8 want = (u8)(0x1 | (h->hdmi_high_ratio ? 0x2 : 0));
            unsigned int tries;

            for (tries = 0; tries < 4; tries++) {
                u8 cfg = 0;

                xe_os_usleep(tries ? 100000 : 50000);
                if (xe_gmbus_read(xe, port->vbt.ddc_pin, XE_SCDC_ADDR, 0x20, &cfg, 1) || (cfg & 0x3) == want)
                    break;
                d->scdc_retold++;
                xe_info(xe, "display: the monitor on port %s has forgotten that its TMDS is scrambled (configuration "
                        "%02x): the port stops, it is told again, the port starts", pd->name, cfg);
                wr(xe, XD_DDI_BUF_CTL(pd->ddi), rd(xe, XD_DDI_BUF_CTL(pd->ddi)) & ~XD_DDI_BUF_CTL_ENABLE);
                (void)wait_reg(xe, XD_DDI_BUF_CTL(pd->ddi), XD_DDI_BUF_IS_IDLE, XD_DDI_BUF_IS_IDLE, 1000, NULL);
                (void)xe_scdc_tmds_config(xe, port->vbt.ddc_pin, h->hdmi_scrambling, h->hdmi_high_ratio);
                xe_os_usleep(2000);
                wr(xe, XD_DDI_BUF_CTL(pd->ddi), XD_DDI_BUF_CTL_ENABLE |
                   (port->vbt.lane_reversal ? XD_DDI_BUF_PORT_REVERSAL : 0));
                (void)wait_reg(xe, XD_DDI_BUF_CTL(pd->ddi), XD_DDI_BUF_IS_IDLE, 0, 1200, NULL);
            }
        }
    }
    /* underruns of the start-up are not this picture's: the sticky bits are written back to clear them */
    wr(xe, XD_PIPE_STATUS(pipe), rd(xe, XD_PIPE_STATUS(pipe)));
    if (plane)
        write_plane(xe, h, true);
    return 0;
}

/*
 * Lights an output on a head. What that head had lit goes dark first (a full mode set every time), and so does
 * any pipe somebody else left running; the other head's picture stays. On failure the head is dark and the reason
 * is in the log; -XE_ENODEV when nothing suitable is plugged in.
 */
int xe_display_modeset(struct xe_device *xe, unsigned int head, const struct xe_display_request *req)
{
    struct xe_display *d = &xe->display;
    unsigned int bpc = req->bpc == 10 ? 10 : 8;
    struct link_choice choices[12];
    const struct xe_mode *mode;
    struct xe_display_port *port;
    struct xe_display_head *h, *taken;
    unsigned int nchoices, c, i;
    u32 fb_w, fb_h, cdclk;
    u16 ddb_start, ddb_count;
    u8 slices;
    bool others = false, hdmi;
    char running[10] = "";
    int port_id = -1, ret;

    if (!d->hw_ready || head >= XE_DISPLAY_HEADS)
        return -XE_ENODEV;
    h = &d->head[head];
    h->pipe = head_pipes[head];
    d->modesets++;
    if (req->port >= 0 && req->port < XE_PORT_COUNT)
        port_id = req->port;
    else
        port_id = xe_display_auto_port(d, h);
    if (port_id < 0 || !xe_display_port_usable(&d->ports[port_id])) {
        ret = -XE_ENODEV;
        xe_err(xe, "display: no monitor with a readable EDID to light%s", port_id >= 0 ? " on that port" :
               head ? " that the other heads have not" : "");
        goto fail;
    }
    taken = head_on_port(d, (unsigned int)port_id);
    if (taken && taken != h) {
        ret = -XE_EBUSY;
        xe_err(xe, "display: port %s is lit by head %u", xe_port_descs[port_id].name, head_index(d, taken));
        goto fail;
    }
    port = &d->ports[port_id];
    hdmi = port->hdmi_sink;
    if (hdmi && bpc != 8) {
        /* (deep colour on HDMI is a faster TMDS clock and a general control packet: not done) */
        xe_info(xe, "display: port %s is HDMI: 8 bits a colour, not %u", xe_port_descs[port_id].name, bpc);
        bpc = 8;
    }
    if (req->mode_index)
        mode = req->mode_index <= port->info.nmodes ? &port->info.modes[req->mode_index - 1] : NULL;
    else
        mode = xe_display_pick_mode(&port->info, req->width, req->height, req->refresh_hz);
    /*
     * The monitor's preferred mode, asked for by not naming one, that cannot be lit (an HDMI clock the PLL has no
     * setting for, a mode more than the link carries): the largest that can, at the refresh nearest 60 Hz from
     * below, as Linux's console takes the first of a list it sorted by size. A mode asked for by its size or its
     * number is that mode or nothing.
     */
    if (mode && !req->mode_index && !req->width && !req->height && !xe_display_mode_possible(xe, (unsigned int)port_id, mode)) {
        const struct xe_mode *pref = mode, *best = NULL;
        u32 best_hz = 0;
        unsigned int k;

        for (k = 0; k < port->info.nmodes; k++) {
            const struct xe_mode *m = &port->info.modes[k];
            const u32 hz = (xe_mode_refresh_mhz(m) + 500) / 1000;
            const u64 area = (u64)m->hdisplay * m->vdisplay, best_area = best ? (u64)best->hdisplay * best->vdisplay : 0;

            if (!xe_display_mode_possible(xe, (unsigned int)port_id, m))
                continue;
            if (!best || area > best_area ||
                (area == best_area && ((hz <= 60 && (best_hz > 60 || hz > best_hz)) || (hz > 60 && best_hz > 60 && hz < best_hz)))) {
                best = m;
                best_hz = hz;
            }
        }
        if (best) {
            mode = best;
            xe_info(xe, "display: \"%s\"'s preferred %ux%u at %u kHz cannot be lit: %ux%u at %u.%03u Hz (%u kHz) "
                    "instead", port->info.name, pref->hdisplay, pref->vdisplay, pref->clock, mode->hdisplay,
                    mode->vdisplay, xe_mode_refresh_mhz(mode) / 1000, xe_mode_refresh_mhz(mode) % 1000, mode->clock);
        }
    }
    if (!mode) {
        ret = -XE_EINVAL;
        xe_err(xe, "display: \"%s\" lists no %ux%u mode%s", port->info.name, req->width, req->height,
               req->refresh_hz ? " at that refresh rate" : "");
        goto fail;
    }
    fb_w = req->fb_width ? req->fb_width : mode->hdisplay;
    fb_h = req->fb_height ? req->fb_height : mode->vdisplay;
    /* the scaler takes a source up to 5120 wide and shrinks by less than three (its window keeps the shape) */
    if (fb_w < 64 || fb_h < 64 || fb_w > XE_SCALER_MAX_WIDTH || fb_h > XE_SCALER_MAX_HEIGHT ||
        fb_w >= 3u * mode->hdisplay || fb_h >= 3u * mode->vdisplay ||
        (u64)fb_w * mode->vdisplay >= 12ull * fb_h * mode->hdisplay ||
        (u64)fb_h * mode->hdisplay >= 12ull * fb_w * mode->vdisplay) {
        ret = -XE_EINVAL;
        xe_err(xe, "display: a %ux%u framebuffer cannot be shown in %ux%u", fb_w, fb_h, mode->hdisplay, mode->vdisplay);
        goto fail;
    }
    if (req->fb_fixed && !fb_fixed_fits(xe, req, fb_w, fb_h)) {
        ret = -XE_ENOSPC;
        xe_err(xe, "display: a %ux%u framebuffer does not fit the %llu KiB of video memory at %#llx it was to live in",
               fb_w, fb_h, (unsigned long long)(req->fb_capacity >> 10), (unsigned long long)req->fb_vram_offset);
        goto fail;
    }
    if (hdmi) {
        /* one try, at the mode's own clock: TMDS has no rates and lanes to choose from. (DVI mode by hand stops
         * at 340 MHz: what is above is HDMI 2.0's.) */
        nchoices = xe_hdmi_clock_ok(&port->vbt, &port->info, mode->clock) &&
                   !(req->hdmi_dvi && mode->clock > XE_HDMI_SCRAMBLE_ABOVE) ? 1 : 0;
        memset(choices, 0, sizeof(choices));
    } else {
        nchoices = link_choices(port, req, mode->clock, bpc * 3, choices, ARRAY_SIZE(choices));
    }
    cdclk = xe_display_cdclk_for(pipe_pixel_rate(mode, fb_w, fb_h), NULL);
    if (!nchoices || !cdclk) {
        ret = -XE_EINVAL;
        if (hdmi && !nchoices)
            xe_err(xe, "display: %ux%u at %u kHz is not a clock for HDMI to \"%s\" (25 to %u MHz%s)", mode->hdisplay,
                   mode->vdisplay, mode->clock, port->info.name, xe_hdmi_max_tmds(&port->vbt, &port->info) / 1000,
                   req->hdmi_dvi ? "; DVI mode up to 340 MHz" : "");
        else
            xe_err(xe, "display: %ux%u at %u kHz and %u bits a colour is more than %s carries", mode->hdisplay,
                   mode->vdisplay, mode->clock, bpc, nchoices ? "the card's display clock" : "the link to this monitor");
        goto fail;
    }
    /*
     * Pipe B (head 3) beside pipe A: each has one slice of the bus they share, and A's share is not changed under
     * its running picture. So B is lit only beside an A that has slice 1 alone, and from the first time B is lit, A
     * is given slice 1 alone at its next mode set (d->split_ab; set from the start where four heads are configured).
     */
    if (head == 3 && d->head[0].active && d->head[0].ddb_count > DDB_SLICE) {
        ret = -XE_EBUSY;
        xe_err(xe, "display: pipe A (the first head) has both slices of the data buffer pipe B shares with it: a "
               "fourth head is lit only where four were configured from the start (display-heads=4), or after the "
               "first head was switched off");
        goto fail;
    }
    /* the core clock carries the fastest of the heads */
    for (i = 0; i < XE_DISPLAY_HEADS; i++) {
        const struct xe_display_head *o = &d->head[i];
        size_t n = strlen(running);
        u32 need;

        if (o == h || !o->active)
            continue;
        others = true;
        if (n + 3 <= sizeof(running)) {         /* ("A", "A,C", "A,C,D", "A,C,D,B": for the log) */
            if (n)
                running[n++] = ',';
            running[n++] = (char)('A' + o->pipe);
            running[n] = 0;
        }
        need = xe_display_cdclk_for(pipe_pixel_rate(&o->mode, o->fb.width, o->fb.height), NULL);
        if (need > cdclk)
            cdclk = need;
    }

    if (others) {
        foreign_pipes_off(xe);
        xe_display_head_off(xe, head);
    } else {
        xe_display_disable(xe);
    }

    xe_os_checkpoint(xe->os, "display: framebuffer, core clock, pipe power");
    ret = fb_create(xe, h, fb_w, fb_h, req);
    if (ret)
        goto fail;
    if (!others) {
        ret = xe_display_set_cdclk(xe, cdclk);
    } else if (d->cdclk < cdclk) {
        /* under the other head's running pipe: up only, by the squasher (intel_cdclk_can_squash) */
        xe_info(xe, "display: core clock %u kHz -> %u kHz while pipe %s runs", d->cdclk, cdclk, running);
        d->cdclk_live_changes++;
        ret = xe_display_set_cdclk(xe, cdclk);
    }
    if (ret)
        goto fail_dark;
    ret = xe_display_power_well(xe, XD_HSW_PWR_WELL_CTL2, XD_PW_IDX_PW_A + h->pipe, true, false,
                                h->pipe == 0 ? "PW_A" : h->pipe == 1 ? "PW_B" : h->pipe == 2 ? "PW_C" : "PW_D");
    if (ret)
        goto fail_dark;
    /* this head's slices beside the ones the other heads have */
    if (head == 3)
        d->split_ab = true;
    head_ddb(d, head, &ddb_start, &ddb_count, &slices);
    ret = xe_display_dbuf_slices(xe, (others ? dbuf_slices_wanted(d) : 0x1) | slices);
    if (ret)
        goto fail_dark;

    h->active = true;                       /* from here on switching the head off has this driver's own work to undo */
    h->ddb_start = ddb_start;
    h->ddb_count = ddb_count;
    h->slices = slices;
    h->port = (u8)port_id;
    h->bpc = (u8)bpc;
    h->hdmi = hdmi;
    h->hdmi_mode = hdmi && port->info.hdmi && !req->hdmi_dvi;
    h->hdmi_scrambling = h->hdmi_mode && xe_hdmi_scrambled(&port->vbt, &port->info, mode->clock);
    h->hdmi_high_ratio = h->hdmi_scrambling && mode->clock > XE_HDMI_SCRAMBLE_ABOVE;
    h->scdc_said = 0;
    h->hdmi_level = (u8)(req->hdmi_level_plus1 && req->hdmi_level_plus1 <= 10 ? req->hdmi_level_plus1 - 1 :
                         xe_hdmi_level(&port->vbt));
    h->mode = *mode;
    h->scaled = fb_w != mode->hdisplay || fb_h != mode->vdisplay;
    if (!hdmi)
        aux_power(xe, (enum xe_port_id)port_id, true);

    /* the link Linux would take first; when it does not train, the wider and faster ones that also carry the mode */
    for (c = 0; c < nchoices; c++) {
        ret = light(xe, h, (enum xe_port_id)port_id, mode, fb_w, fb_h, bpc, &choices[c], !req->plane_off);
        if (!ret)
            break;
        if (hdmi)
            xe_err(xe, "display: port %s did not light as HDMI at %u kHz (error %d)", xe_port_descs[port_id].name,
                   mode->clock, -ret);
        else
            xe_err(xe, "display: port %s did not light at %u kHz x %u lanes (error %d)%s", xe_port_descs[port_id].name,
                   choices[c].rate, choices[c].lanes, -ret, c + 1 < nchoices ? "; trying the next link" : "");
        /* dark again, keeping the framebuffer and the pipe's power for the next try */
        pipe_off(xe, h->pipe);
        h->link.trained = false;
        if (c + 1 < nchoices && !hdmi)
            aux_power(xe, (enum xe_port_id)port_id, true);
    }
    if (ret)
        goto fail_dark;

    if (hdmi) {
        char avi[3 * 6] = "none";

        if (h->hdmi_mode)
            xe_hex(avi, h->avi + 4, 6, ' ');            /* PB0 (the checksum) to PB5 */
        xe_info(xe, "display: port %s lit on pipe %c: %ux%u at %u.%03u Hz (%u kHz), 8 bits a colour, %s, TMDS %u kHz, "
                "transmitter level %u%s; framebuffer %ux%u stride %u at video memory %#llx%s, GTT %#x%s; core clock %u kHz; "
                "AVI PB0-5 %s", xe_port_descs[port_id].name, 'A' + h->pipe, mode->hdisplay, mode->vdisplay,
                xe_mode_refresh_mhz(mode) / 1000, xe_mode_refresh_mhz(mode) % 1000, mode->clock,
                !h->hdmi_mode ? "DVI mode" : h->hdmi_high_ratio ? "HDMI 2.0 mode (scrambled, clock ratio 1/40) with an "
                "AVI infoframe" : h->hdmi_scrambling ? "HDMI mode (scrambled) with an AVI infoframe" :
                "HDMI mode with an AVI infoframe", mode->clock, h->hdmi_level,
                port->vbt.lane_reversal ? ", lanes reversed" : "", fb_w, fb_h, h->fb.stride,
                (unsigned long long)h->fb.vram_offset, h->fb.fixed ? " (the place it was given)" : "", h->fb.ggtt,
                h->scaled ? ", scaled by the pipe" : "", d->cdclk, avi);
    } else {
        char on_pipe[] = " on pipe ?";

        on_pipe[sizeof(on_pipe) - 2] = (char)('A' + h->pipe);
        xe_info(xe, "display: port %s lit%s: %ux%u at %u.%03u Hz (%u kHz), %u bits a colour, link %u kHz x %u lanes "
                "(TPS%u, swing %u, pre-emphasis %u, %u+%u tries); framebuffer %ux%u stride %u at video memory %#llx%s, "
                "GTT %#x%s; core clock %u kHz", xe_port_descs[port_id].name, h->pipe ? on_pipe : "", mode->hdisplay,
                mode->vdisplay, xe_mode_refresh_mhz(mode) / 1000, xe_mode_refresh_mhz(mode) % 1000, mode->clock, bpc,
                h->link.rate, h->link.lanes, h->link.pattern, h->link.vswing[0], h->link.preemph[0], h->link.cr_tries,
                h->link.eq_tries, fb_w, fb_h, h->fb.stride, (unsigned long long)h->fb.vram_offset,
                h->fb.fixed ? " (the place it was given)" : "", h->fb.ggtt, h->scaled ? ", scaled by the pipe" : "", d->cdclk);
    }
    h->asleep = false;
    d->last_error = 0;
    xe_display_irq_enable_head(xe, head);
    return 0;

fail_dark:
    if (others)
        head_off(xe, h, true);              /* (its slices may be on already: back to the other head's alone) */
    else
        xe_display_disable(xe);
fail:
    d->modeset_failures++;
    d->last_error = ret;
    return ret;
}

/*
 * Is a head's picture going out? Looks, over `wait_ms`, at whether the pipe counts frames, whether it has reported
 * an underrun since the last look, and what the receiver says of the link (lanes locked, aligned, in sync). 0 when
 * all three are well; the log says which is not.
 */
int xe_display_check(struct xe_device *xe, unsigned int head, u32 wait_ms)
{
    struct xe_display *d = &xe->display;
    struct xe_display_head *h;
    unsigned int pipe;
    u32 f0, f1, status;
    u8 st[4];
    int ret = 0;

    if (head >= XE_DISPLAY_HEADS || !d->head[head].active)
        return -XE_ENODEV;
    h = &d->head[head];
    pipe = h->pipe;
    f0 = rd(xe, XD_PIPE_FRMCOUNT(pipe));
    xe_os_usleep(wait_ms * 1000);
    f1 = rd(xe, XD_PIPE_FRMCOUNT(pipe));
    h->last_frame_count = f1;
    status = rd(xe, XD_PIPE_STATUS(pipe));
    if (f1 == f0) {
        xe_err(xe, "display: pipe %c counted no frame in %u ms (frame count %u)", 'A' + pipe, wait_ms, f1);
        ret = -XE_EIO;
    }
    if (status & (XD_PIPE_STATUS_UNDERRUN | XD_PIPE_STATUS_SOFT_UNDERRUN | XD_PIPE_STATUS_HARD_UNDERRUN |
                  XD_PIPE_STATUS_PORT_UNDERRUN)) {
        xe_err(xe, "display: pipe %c reports an underrun (status %#x)", 'A' + pipe, status);
        wr(xe, XD_PIPE_STATUS(pipe), status);
        ret = -XE_EIO;
    }
    if (h->hdmi) {
        /*
         * TMDS has no link the receiver reports on as DisplayPort's does. What there is: the port's buffer is out of
         * idle, and an HDMI 2.0 monitor with status registers (SCDC) says whether it sees the clock and has locked
         * each of the three channels (Status_Flags_0, 0x40: clock detected, channels 0 to 2 locked). Read where the
         * monitor has them; a monitor that does not is judged by the pipe alone.
         */
        const struct xe_display_port *port = &d->ports[h->port];
        const u32 buf = rd(xe, XD_DDI_BUF_CTL(xe_port_descs[h->port].ddi));
        u8 flags = 0;

        if (!(buf & XD_DDI_BUF_CTL_ENABLE) || (buf & XD_DDI_BUF_IS_IDLE)) {
            xe_err(xe, "display: port %s's buffer is not sending (DDI_BUF_CTL %#x)", xe_port_descs[h->port].name, buf);
            ret = -XE_EIO;
        }
        if (port->info.scdc) {
            const int r = xe_gmbus_read(xe, port->vbt.ddc_pin, XE_SCDC_ADDR, 0x40, &flags, 1);

            h->link.status[0] = flags;
            if (r)
                xe_info(xe, "display: the monitor on port %s did not answer at its status registers (error %d)",
                        xe_port_descs[h->port].name, -r);
            else if ((flags & 0x0f) != 0x0f && h->scdc_said != (u8)((flags & 0x0f) + 1))
                xe_err(xe, "display: the monitor on port %s sees the clock %s, channels locked %s%s%s (SCDC status "
                       "%02x)", xe_port_descs[h->port].name, (flags & 1) ? "yes" : "no", (flags & 2) ? "0" : "",
                       (flags & 4) ? "1" : "", (flags & 8) ? "2" : "", flags);
            if (!r)
                h->scdc_said = (u8)((flags & 0x0f) + 1);
            /* scrambled TMDS that the monitor does not unscramble is a picture of noise: that is a fault (its
             * Scrambler_Status, 0x21 bit 0, says what it does; some monitors set it late or never). A fault only
             * of a monitor that sees the clock: one that sees none is not looking at this input (it sleeps, or
             * shows another), a mode set would tell it nothing, and it is told when it is lit next. */
            if (!r && h->hdmi_scrambling) {
                u8 cfg = 0, scrambler = 0;

                if (!xe_gmbus_read(xe, port->vbt.ddc_pin, XE_SCDC_ADDR, 0x20, &cfg, 1) && (flags & 1) &&
                    (cfg & 0x3) != (0x1 | (h->hdmi_high_ratio ? 0x2 : 0))) {
                    xe_err(xe, "display: the monitor on port %s is not set to scrambled TMDS%s (SCDC TMDS "
                           "configuration %02x)", xe_port_descs[h->port].name,
                           h->hdmi_high_ratio ? " at the 1/40 clock ratio" : "", cfg);
                    ret = -XE_EIO;
                }
                if (!xe_gmbus_read(xe, port->vbt.ddc_pin, XE_SCDC_ADDR, 0x21, &scrambler, 1))
                    h->link.status[1] = scrambler;
            }
        }
        return ret;
    }
    if (xe_dp_aux_native_read(xe, d->ports[h->port].vbt.aux_ch, 0x202, st, sizeof(st)) < 0) {
        xe_err(xe, "display: the receiver on port %s does not answer", xe_port_descs[h->port].name);
        return -XE_EIO;
    }
    memcpy(h->link.status, st, sizeof(st));
    {
        if (!link_status_ok(st, h->link.lanes)) {
            xe_err(xe, "display: the receiver on port %s reports the link lost (lane status %02x %02x, align %02x, "
                   "sink %02x)", xe_port_descs[h->port].name, st[0], st[1], st[2], st[3]);
            ret = -XE_EIO;
        } else if (!(st[3] & 0x01)) {
            xe_err(xe, "display: the link to port %s is up and its receiver reports no stream in sync (sink status "
                   "%02x)", xe_port_descs[h->port].name, st[3]);
            ret = -XE_EIO;
        }
    }
    return ret;
}

/* --- frames shown where they were drawn --------------------------------------------------------------------------- */
/*
 * Until ArcXe 0.22.0 every frame of a desktop composited on the card was copied twice: by the card out of the
 * image it was drawn into, into the memory of the surface macOS presents, and by the CPU from there into the
 * head's framebuffer, 14.7 MB each time at 2560 x 1440. A plane does not care whose memory it scans out from: with
 * the image itself made the way the plane reads one (linear, rows of a multiple of 64 bytes, in video memory) and
 * mapped in the global GTT, a frame is shown by writing its address to PLANE_SURF. Nothing here is Linux's code;
 * what Linux does for a page flip (intel_atomic_plane.c and skl_universal_plane.c: pin the framebuffer in the
 * global GTT, write the stride, write the surface register, which arms the update for the next vertical blank) is
 * followed. The plane's size, format, watermark and share of the data buffer stay what the mode set made them:
 * a scanout is shown only when it has the size of the head's own framebuffer.
 */

/* May this piece of a buffer be shown by a plane? 0, or why not. Plain arithmetic: nothing is touched. */
int xe_display_scanout_check(const struct xe_bo *bo, u64 bo_offset, u32 width, u32 height, u32 stride)
{
    u64 bytes;

    if (!bo || !xe_bo_is_vram(bo))
        return -XE_EINVAL;                  /* (the display engine of a discrete card reads video memory only) */
    if (!width || !height || width > 16384 || height > 16384)
        return -XE_EINVAL;
    /* rows as the plane takes them: a multiple of 64 bytes, no longer than Linux lets a linear plane's be */
    if (stride < (u64)width * 4 || (stride & 63) || stride > 32768)
        return -XE_EINVAL;
    if (bo_offset & (XE_PAGE_SIZE - 1))
        return -XE_EINVAL;
    bytes = ALIGN((u64)stride * height, (u64)XE_PAGE_SIZE);
    if (bo_offset > bo->size || bytes > bo->size - bo_offset)
        return -XE_EINVAL;
    if (bytes > XE_SCANOUT_SLOT_BYTES)
        return -XE_E2BIG;
    return 0;
}

/*
 * Holds the buffer and maps width x height of it, from bo_offset on, at a place in the global GTT. The slot's
 * number (0 and up), or a negative error. The buffer is held until xe_display_scanout_unpin.
 */
int xe_display_scanout_pin_tiled(struct xe_device *xe, struct xe_bo *bo, u64 bo_offset, u32 width, u32 height,
                                 u32 stride, u8 tiling)
{
    struct xe_display *d = &xe->display;
    struct xe_scanout *s;
    unsigned int slot;
    u64 bytes;
    int ret;

    if (!d->hw_ready)
        return -XE_ENODEV;
    if (tiling > 1 || (tiling == 1 && (stride & 127)))
        return -XE_EINVAL;
    ret = xe_display_scanout_check(bo, bo_offset, width, height, stride);
    if (ret) {
        d->scanout_refused++;
        return ret;
    }
    scanout_reap(xe);
    for (slot = 0; slot < XE_SCANOUT_SLOTS && d->scanout[slot].bo; slot++)
        ;
    if (slot == XE_SCANOUT_SLOTS) {
        d->scanout_refused++;
        return -XE_ENOSPC;
    }
    if (!d->scanout_ggtt[slot]) {
        ret = xe_ggtt_alloc_range(xe, XE_SCANOUT_SLOT_BYTES, &d->scanout_ggtt[slot]);
        if (ret) {
            xe_err(xe, "display: no room in the global GTT for a client's frame (error %d)", -ret);
            d->scanout_ggtt[slot] = 0;
            d->scanout_refused++;
            return ret;
        }
    }
    bytes = ALIGN((u64)stride * height, (u64)XE_PAGE_SIZE);
    ret = xe_ggtt_map_vram(xe, d->scanout_ggtt[slot], bo->vram_offset + bo_offset, bytes);
    if (ret) {
        d->scanout_refused++;
        return ret;
    }
    xe_bo_get(bo);
    s = &d->scanout[slot];
    s->bo = bo;
    s->vram_offset = bo->vram_offset + bo_offset;
    s->bytes = bytes;
    s->width = width;
    s->height = height;
    s->stride = stride;
    s->tiling = tiling;
    d->scanout_pins++;
    return (int)slot;
}

int xe_display_scanout_pin(struct xe_device *xe, struct xe_bo *bo, u64 bo_offset, u32 width, u32 height, u32 stride)
{
    return xe_display_scanout_pin_tiled(xe, bo, bo_offset, width, height, stride, 0);
}

/* Does a plane scan out from this slot's buffer, or is one about to (its registers point there)? */
static bool scanout_shown(struct xe_device *xe, unsigned int slot)
{
    struct xe_display *d = &xe->display;
    unsigned int i;

    for (i = 0; i < XE_DISPLAY_HEADS; i++) {
        const struct xe_display_head *h = &d->head[i];

        if (!h->active)
            continue;
        if (h->flipped && h->flip_slot == slot)
            return true;
        if ((rd(xe, XD_PLANE_SURFLIVE(h->pipe)) & XD_PLANE_SURF_ADDR_MASK) == d->scanout_ggtt[slot])
            return true;
    }
    return false;
}

static void scanout_release(struct xe_device *xe, unsigned int slot)
{
    struct xe_display *d = &xe->display;
    struct xe_scanout *s = &d->scanout[slot];

    xe_ggtt_unmap_range(xe, d->scanout_ggtt[slot], (u32)(s->bytes >> XE_PAGE_SHIFT));
    xe_bo_put(xe, s->bo);
    memset(s, 0, sizeof(*s));
    d->scanout_unpins++;
}

/* The buffers that were let go of while a plane showed them, and that no plane shows any more: now they go. */
static void scanout_reap(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    unsigned int slot;

    for (slot = 0; slot < XE_SCANOUT_SLOTS; slot++)
        if (d->scanout[slot].bo && d->scanout[slot].dying && !scanout_shown(xe, slot))
            scanout_release(xe, slot);
}

/*
 * Lets go of a slot's buffer. One that a plane shows stays held and mapped until the plane shows something else
 * (the next flip, a frame that is copied, a mode set): its owner is done with it, the picture on the screen is
 * not, and the head's own framebuffer may hold a frame from long ago. The slot is not given out meanwhile.
 */
void xe_display_scanout_unpin(struct xe_device *xe, unsigned int slot)
{
    struct xe_display *d = &xe->display;

    if (slot >= XE_SCANOUT_SLOTS || !d->scanout[slot].bo || d->scanout[slot].dying)
        return;
    if (d->hw_ready && scanout_shown(xe, slot)) {
        d->scanout[slot].dying = true;
        d->scanout_deferred++;
        return;
    }
    scanout_release(xe, slot);
}

/* Everything goes, now: the display engine is being given up. A head that shows a client's buffer shows its own
 * framebuffer first, for a whole frame, before the memory can be anybody else's. */
void xe_display_scanout_fini(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    unsigned int slot, i;

    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        xe_display_unflip(xe, i, true);
    for (slot = 0; slot < XE_SCANOUT_SLOTS; slot++)
        if (d->scanout[slot].bo)
            scanout_release(xe, slot);
}

/*
 * Points a head's plane at a pinned buffer. It is shown from the next vertical blank on (xe_display_flip_done
 * says when that has been). -XE_ENODEV: the head is not lit by this driver; -XE_ENOENT: nothing is pinned in that
 * slot; -XE_E2BIG: the buffer is not the size of the head's framebuffer, which is the plane's size.
 */
int xe_display_flip(struct xe_device *xe, unsigned int head, unsigned int slot)
{
    struct xe_display *d = &xe->display;
    struct xe_display_head *h;
    const struct xe_scanout *s;

    if (!d->hw_ready || head >= XE_DISPLAY_HEADS || !d->head[head].active)
        return -XE_ENODEV;
    if (slot >= XE_SCANOUT_SLOTS || !d->scanout[slot].bo || d->scanout[slot].dying)
        return -XE_ENOENT;
    h = &d->head[head];
    s = &d->scanout[slot];
    if (s->width != h->fb.width || s->height != h->fb.height)
        return -XE_E2BIG;
    const bool tiled = s->tiling == 1;
    if (tiled != h->flip_tiled) {
        wr(xe, XD_PLANE_CTL(h->pipe), XD_PLANE_CTL_ENABLE | XD_PLANE_CTL_ARB_SLOTS(1) |
           (h->fb_10bit ? XD_PLANE_CTL_FORMAT_XRGB_2101010 : XD_PLANE_CTL_FORMAT_XRGB_8888) |
           (tiled ? XD_PLANE_CTL_TILED_4 : XD_PLANE_CTL_TILED_LINEAR));
        h->flip_tiled = tiled;
    }
    wr(xe, XD_PLANE_STRIDE(h->pipe), tiled ? (s->stride / 128) : (s->stride / 64));
    wr(xe, XD_PLANE_SURF(h->pipe), d->scanout_ggtt[slot]);
    h->flipped = true;
    h->flip_slot = (u8)slot;
    h->flip_surf = d->scanout_ggtt[slot];
    h->flips++;
    return 0;
}

/* Has the plane taken what it was last pointed at? 1: it scans out from there now (or the head is dark and
 * there is nothing to wait for); 0: not yet, the vertical blank that latches it has not come. */
int xe_display_flip_done(struct xe_device *xe, unsigned int head)
{
    struct xe_display *d = &xe->display;
    const struct xe_display_head *h;

    if (!d->hw_ready || head >= XE_DISPLAY_HEADS || !d->head[head].active)
        return 1;
    h = &d->head[head];
    if ((rd(xe, XD_PLANE_SURFLIVE(h->pipe)) & XD_PLANE_SURF_ADDR_MASK) != h->flip_surf)
        return 0;
    scanout_reap(xe);                       /* (what the plane showed before is free of it) */
    return 1;
}

/* The head's own framebuffer on its plane again. With wait: not back before the plane has let go of the buffer it
 * showed (or 100 ms have passed: a pipe that counts no frames must not hold a buffer for good). */
void xe_display_unflip(struct xe_device *xe, unsigned int head, bool wait)
{
    struct xe_display *d = &xe->display;
    struct xe_display_head *h;
    unsigned int n;

    if (head >= XE_DISPLAY_HEADS || !d->head[head].flipped)
        return;
    h = &d->head[head];
    h->flipped = false;
    h->unflips++;
    if (!d->hw_ready || !h->active || !h->fb.bytes)
        return;
    if (h->flip_tiled) {
        wr(xe, XD_PLANE_CTL(h->pipe), XD_PLANE_CTL_ENABLE | XD_PLANE_CTL_ARB_SLOTS(1) |
           (h->fb_10bit ? XD_PLANE_CTL_FORMAT_XRGB_2101010 : XD_PLANE_CTL_FORMAT_XRGB_8888) |
           XD_PLANE_CTL_TILED_LINEAR);
        h->flip_tiled = false;
    }
    wr(xe, XD_PLANE_STRIDE(h->pipe), h->fb.stride / 64);
    wr(xe, XD_PLANE_SURF(h->pipe), h->fb.ggtt);
    h->flip_surf = h->fb.ggtt;
    for (n = 0; wait && n < 100 && !xe_display_flip_done(xe, head); n++)
        xe_os_usleep(1000);
}

/* Would a head show the slot's buffer if its plane were pointed at it now? The head, or -1. */
int xe_display_scanout_showable(const struct xe_device *xe, unsigned int slot)
{
    const struct xe_display *d = &xe->display;
    unsigned int i;

    if (!d->hw_ready || slot >= XE_SCANOUT_SLOTS || !d->scanout[slot].bo || d->scanout[slot].dying)
        return -1;
    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        if (d->head[i].active && d->head[i].fb.width == d->scanout[slot].width &&
            d->head[i].fb.height == d->scanout[slot].height)
            return (int)i;
    return -1;
}

/* --- the cursor plane ---------------------------------------------------------------------------------------------- */
/*
 * Follows Linux v6.12 intel_cursor.c (i9xx_cursor_ctl, i9xx_cursor_update_arm, intel_cursor_position) and the
 * cursor's part of skl_watermark.c. The plane takes a square picture of 64, 128 or 256 pixels, ARGB, linear, rows
 * of exactly its width; its place may be off the screen to the left and top (sign and magnitude). On this display
 * engine the control register carries no pipe, gamma or matrix bit, only the mode and Wa_22012358565's arbitration
 * slots. The writes are in Linux's order: the watermark, the control, the position, the base, which arms the rest.
 * The pointer's share of the data buffer is the 32 blocks the mode set already keeps at the top (CUR_BUF_CFG).
 */

/* The smallest side the plane has for a picture of w x h; 0: none (no picture, or one too large). */
u32 xe_display_cursor_side(u32 w, u32 h)
{
    const u32 m = w > h ? w : h;

    if (!w || !h || m > XE_CURSOR_MAX)
        return 0;
    return m <= 64 ? 64 : m <= 128 ? 128 : 256;
}

/*
 * A picture of w x h pixels (rows of w; 0xAARRGGBB with the colours as they are, the way IOFramebuffer hands a
 * pointer over) into a square of `side`, the colours multiplied by alpha, the rest see-through. A pixel that
 * "inverts what is beneath" (alpha 0, colour ffffff: arcxe_cursor.h) is something the plane cannot do; it becomes
 * half a grey, which is seen on light and on dark.
 */
void xe_display_cursor_convert(u32 *dst, u32 side, const u32 *image, u32 w, u32 h)
{
    u32 x, y;

    for (y = 0; y < side; y++) {
        for (x = 0; x < side; x++) {
            const u32 px = x < w && y < h ? image[(size_t)y * w + x] : 0;
            const u32 a = px >> 24;
            u32 out;

            if (a == 0xff) {
                out = px;
            } else if (!a) {
                out = (px & 0x00ffffffu) == 0x00ffffffu ? 0x80808080u : 0;
            } else {
                const u32 r = (((px >> 16) & 0xff) * a + 127) / 255, g = (((px >> 8) & 0xff) * a + 127) / 255;
                const u32 b = ((px & 0xff) * a + 127) / 255;

                out = (a << 24) | (r << 16) | (g << 8) | b;
            }
            /* (video memory: one store a pixel, never read back) */
            *(volatile u32 *)&dst[(size_t)y * side + x] = out;
        }
    }
}

/* CURPOS for a top left corner: sign and magnitude, each in fifteen bits. */
u32 xe_display_cursor_pos(s32 x, s32 y)
{
    u32 pos = 0, ax = (u32)(x < 0 ? -(s64)x : x), ay = (u32)(y < 0 ? -(s64)y : y);

    if (ax > 0x7fff)
        ax = 0x7fff;
    if (ay > 0x7fff)
        ay = 0x7fff;
    if (x < 0)
        pos |= XD_CURSOR_POS_X_SIGN;
    if (y < 0)
        pos |= XD_CURSOR_POS_Y_SIGN;
    return pos | (ay << 16) | ax;
}

/* Is any of a picture of `side` at (x, y) on a screen of that size? One that is not must be switched off: the
 * plane may not lie wholly outside its pipe. */
bool xe_display_cursor_on_screen(s32 x, s32 y, u32 side, u32 fb_width, u32 fb_height)
{
    return side && (s64)x < (s64)fb_width && (s64)y < (s64)fb_height && (s64)x + side > 0 && (s64)y + side > 0;
}

/* The plane as the head's cursor state wants it. force: every register, whatever was written before (after a mode
 * set, whose own writes switch the pointer's watermark off). */
static void cursor_apply(struct xe_device *xe, struct xe_display_head *h, bool force)
{
    struct xe_display_cursor *c = &h->cursor;
    const unsigned int pipe = h->pipe;
    bool want;

    if (!h->active) {
        c->on = false;
        return;
    }
    want = c->visible && c->cpu && xe_display_cursor_on_screen(c->x, c->y, c->size, h->fb.width, h->fb.height);
    if (want && (!c->on || force)) {
        /* the pointer's watermark: a plane as wide as its picture, four bytes a pixel, in its 32 blocks */
        if (compute_wm(pipe_pixel_rate(&h->mode, h->fb.width, h->fb.height), h->mode.htotal, c->size,
                       h->latency_us ? h->latency_us : 3, DDB_CURSOR, &h->cursor_wm))
            want = false;
    }
    if (!want) {
        if (c->on || force) {
            wr(xe, XD_CUR_WM(pipe, 0), 0);
            wr(xe, XD_CURCNTR(pipe), 0);
            wr(xe, XD_CURBASE(pipe), 0);
            if (c->on)
                c->hidden++;
        }
        c->on = false;
        return;
    }
    if (!c->on || force) {
        wr(xe, XD_CUR_WM(pipe, 0), XD_PLANE_WM_EN | XD_PLANE_WM_LINES(h->cursor_wm.lines) | h->cursor_wm.blocks);
        wr(xe, XD_CUR_FBC_CTL(pipe), 0);
        c->shown++;
    }
    /* (always the three, in this order: a write to any of them cancels an update that was armed and not yet taken) */
    wr(xe, XD_CURCNTR(pipe), XD_MCURSOR_ARB_SLOTS(1) | (c->size == 64 ? XD_MCURSOR_MODE_64_ARGB_AX :
                                                          c->size == 128 ? XD_MCURSOR_MODE_128_ARGB_AX :
                                                                           XD_MCURSOR_MODE_256_ARGB_AX));
    wr(xe, XD_CURPOS(pipe), xe_display_cursor_pos(c->x, c->y));
    wr(xe, XD_CURBASE(pipe), c->ggtt + (c->which ? XE_CURSOR_BYTES : 0));
    c->on = true;
}

/*
 * The pointer's picture for a head: w x h pixels in rows of w, as xe_display_cursor_convert takes them; NULL or a
 * size the plane has not: no picture, and the plane is off until one comes. The head need not be lit: the picture
 * is kept and shown when it is. 0 or a negative error (no memory for it).
 */
int xe_display_cursor_image(struct xe_device *xe, unsigned int head, const u32 *image, u32 w, u32 h)
{
    struct xe_display *d = &xe->display;
    struct xe_display_cursor *c;
    const u32 side = image ? xe_display_cursor_side(w, h) : 0;
    int ret;

    if (!d->hw_ready || head >= XE_DISPLAY_HEADS)
        return -XE_ENODEV;
    c = &d->head[head].cursor;
    c->images++;
    if (!side) {
        c->size = 0;
        cursor_apply(xe, &d->head[head], false);
        return 0;
    }
    if (!c->cpu) {
        u64 offset;
        u32 ggtt = 0;
        void *cpu;

        ret = xe_ttm_vram_mgr_alloc(xe, 2 * XE_CURSOR_BYTES, SZ_64K, XE_VRAM_ALLOC_VISIBLE, &offset);
        if (ret)
            return ret;
        cpu = xe_os_vram_map(xe->os, offset, 2 * XE_CURSOR_BYTES);
        ret = cpu ? xe_ggtt_alloc_range(xe, 2 * XE_CURSOR_BYTES, &ggtt) : -XE_ENOMEM;
        if (!ret)
            ret = xe_ggtt_map_vram(xe, ggtt, offset, 2 * XE_CURSOR_BYTES);
        if (ret) {
            if (cpu)
                xe_os_vram_unmap(xe->os, cpu, 2 * XE_CURSOR_BYTES);
            xe_ttm_vram_mgr_free(xe, offset, 2 * XE_CURSOR_BYTES);
            xe_err(xe, "display: no place for the pointer's picture (error %d)", -ret);
            return ret;
        }
        c->vram_offset = offset;
        c->cpu = cpu;
        c->ggtt = ggtt;
        c->which = 0;
    }
    /* into the half the plane does not show; the base register's write then swaps the two at a vertical blank */
    c->which ^= 1;
    xe_display_cursor_convert(c->cpu + (c->which ? XE_CURSOR_BYTES / 4 : 0), side, image, w, h);
    c->size = side;
    /* (a picture of another side is another mode: every register) */
    cursor_apply(xe, &d->head[head], true);
    return 0;
}

/* Where the pointer's top left corner is on a head's framebuffer, and whether it is wanted there at all. */
int xe_display_cursor_move(struct xe_device *xe, unsigned int head, s32 x, s32 y, bool visible)
{
    struct xe_display *d = &xe->display;
    struct xe_display_cursor *c;

    if (!d->hw_ready || head >= XE_DISPLAY_HEADS)
        return -XE_ENODEV;
    c = &d->head[head].cursor;
    c->x = x;
    c->y = y;
    c->visible = visible;
    c->moves++;
    cursor_apply(xe, &d->head[head], false);
    return 0;
}

/* --- a head's own place ------------------------------------------------------------------------------------------- */
/*
 * The part of the range the memory manager kept since the bring-up (xe_options: displayPlaceOffset) that is a head's:
 * all of it for head 1 when it holds one head's place, else one head's part for each head from 1 on, in order
 * (xe_options: display_place_each; XE_HEAD_PLACE_BYTES where none is named).
 */
bool xe_display_kept_place(const struct xe_device *xe, unsigned int head, u64 *start, u64 *bytes)
{
    const u64 size = xe->vram_mgr.place_size;
    const u64 each = xe->opt.display_place_each ? xe->opt.display_place_each : XE_HEAD_PLACE_BYTES;

    if (!size || !head || head >= XE_DISPLAY_HEADS)
        return false;
    if (size < 2 * each) {
        if (head != 1)
            return false;
        *start = xe->vram_mgr.place_start;
        *bytes = size;
        return true;
    }
    if ((u64)head * each > size)
        return false;
    *start = xe->vram_mgr.place_start + (u64)(head - 1) * each;
    *bytes = each;
    return true;
}

/*
 * `bytes` of video memory the CPU reaches, kept for a head's framebuffers until the display engine is given up:
 * where a mode set with fb_fixed puts them, so that a framebuffer driver's mapping of the screen stays good over
 * every mode set. (Head 0 on a card a firmware lit has the firmware's framebuffer for that; this is for a head
 * no firmware lit.) Asked for again, the same place is answered if it is large enough; a larger one only while
 * the head has no framebuffer in the old one.
 */
int xe_display_place(struct xe_device *xe, unsigned int head, u64 bytes, u64 *offset)
{
    struct xe_display *d = &xe->display;
    struct xe_display_head *h;
    u64 at, kept;
    int ret;

    if (!d->hw_ready || head >= XE_DISPLAY_HEADS || !bytes)
        return -XE_ENODEV;
    h = &d->head[head];
    bytes = ALIGN(bytes, (u64)SZ_2M);
    if (bytes > FB_GGTT_BYTES)
        return -XE_E2BIG;
    if (h->place_bytes >= bytes) {
        *offset = h->place_offset;
        return 0;
    }
    /* a head a place was kept for since the bring-up (xe_options): that one, and no other */
    if (xe_display_kept_place(xe, head, &at, &kept)) {
        if (bytes > kept)
            return -XE_E2BIG;
        h->place_offset = at;
        h->place_bytes = kept;
        *offset = h->place_offset;
        return 0;
    }
    if (h->place_bytes) {
        if (h->fb.bytes && h->fb.fixed)
            return -XE_EBUSY;
        xe_ttm_vram_mgr_free(xe, h->place_offset, h->place_bytes);
        h->place_offset = h->place_bytes = 0;
    }
    ret = xe_ttm_vram_mgr_alloc(xe, bytes, (u64)SZ_2M, XE_VRAM_ALLOC_VISIBLE, &at);
    if (ret) {
        xe_err(xe, "display: no %llu MiB of CPU-reachable video memory for head %u's framebuffers (error %d)",
               (unsigned long long)(bytes >> 20), head, -ret);
        return ret;
    }
    h->place_offset = at;
    h->place_bytes = bytes;
    *offset = at;
    return 0;
}

/* The port a firmware's picture goes out of (the first running pipe's), or -1: so that a take-over lights the
 * monitor the firmware lit, whichever else is plugged in. */
int xe_display_boot_port(const struct xe_device *xe)
{
    const struct xe_pipe_state *pipe = xe_display_boot_pipe(xe, NULL);
    unsigned int p, ddi;

    if (!pipe || pipe->ddi_func_ctl == ~0u || !(pipe->ddi_func_ctl & XD_TRANS_DDI_PORT_MASK))
        return -1;
    ddi = XD_TRANS_DDI_PORT_OF(pipe->ddi_func_ctl);
    for (p = 0; p < XE_PORT_COUNT; p++)
        if (xe_port_descs[p].ddi == ddi)
            return (int)p;
    return -1;
}

/* --- sleep and wake ------------------------------------------------------------------------------------------- */
/*
 * Before a sleep: what each head shows, as a request that lights it the same way again (its port, its mode by its
 * number in the monitor's list, its framebuffer where it is, the HDMI row and mode it had), and the client's buffer
 * it showed instead, if any. Nothing is switched off: the card loses its power, and what the monitors show until
 * then is the picture as it was. Linux: intel_display_driver_suspend, which keeps the atomic state to restore.
 */
void xe_display_suspend(struct xe_device *xe, struct xe_display_resume *heads)
{
    struct xe_display *d = &xe->display;
    unsigned int i;

    memset(heads, 0, sizeof(*heads) * XE_DISPLAY_HEADS);
    if (!d->hw_ready)
        return;
    for (i = 0; i < XE_DISPLAY_HEADS; i++) {
        const struct xe_display_head *h = &d->head[i];

        if (h->asleep && h->sleep_saved.lit) {
            heads[i] = h->sleep_saved;
            heads[i].was_asleep = true;
            continue;
        }
        save_head_resume(xe, h, &heads[i]);
    }
}

/* --- display interrupts (GEN11+/DG2) ------------------------------------------------------------------------ */

static void de_irq_clear_block(struct xe_device *xe, u32 imr, u32 iir, u32 ier)
{
    wr(xe, imr, ~0u);
    wr(xe, ier, 0);
    wr(xe, iir, ~0u);
    (void)rd(xe, iir);
    wr(xe, iir, ~0u);
}

/* Masks and clears every display interrupt source so no unowned interrupt can fire and trip irq_storm_off. */
void xe_display_irq_reset(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    unsigned int p;

    d->irq_enabled = false;
    d->irq_vblank_mask = 0;
    d->irq_hpd_pending = 0;
    if (!d->hw_ready)
        return;
    wr(xe, XD_GEN11_DISPLAY_INT_CTL, 0);
    for (p = 0; p < XE_MAX_PIPES; p++)
        de_irq_clear_block(xe, XD_GEN8_DE_PIPE_IMR(p), XD_GEN8_DE_PIPE_IIR(p), XD_GEN8_DE_PIPE_IER(p));
    de_irq_clear_block(xe, XD_GEN8_DE_PORT_IMR, XD_GEN8_DE_PORT_IIR, XD_GEN8_DE_PORT_IER);
    de_irq_clear_block(xe, XD_GEN8_DE_MISC_IMR, XD_GEN8_DE_MISC_IIR, XD_GEN8_DE_MISC_IER);
    de_irq_clear_block(xe, XD_GEN11_DE_HPD_IMR, XD_GEN11_DE_HPD_IIR, XD_GEN11_DE_HPD_IER);
    de_irq_clear_block(xe, XD_SDEIMR, XD_SDEIIR, XD_SDEIER);
}

void xe_display_irq_postinstall(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    unsigned int i, p;
    u32 sde_bits = 0;

    if (!d->hw_ready)
        return;
    d->irq_enabled = true;
    for (p = 0; p < XE_PORT_COUNT; p++) {
        if (!d->ports[p].vbt.present)
            continue;
        const struct xe_port_desc *pd = &xe_port_descs[p];

        sde_bits |= pd->hpd_ddi == 0xff ? XD_SDE_TC_HOTPLUG_DG2(0) : XD_SDE_DDI_HOTPLUG(pd->hpd_ddi);
    }
    if (sde_bits) {
        wr(xe, XD_SDEIIR, sde_bits);
        wr(xe, XD_SDEIER, sde_bits);
        wr(xe, XD_SDEIMR, ~sde_bits);
    }
    wr(xe, XD_GEN11_DISPLAY_INT_CTL, XD_GEN11_DISPLAY_IRQ_ENABLE);
    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        if (d->head[i].active)
            xe_display_irq_enable_head(xe, i);
}

void xe_display_irq_enable_head(struct xe_device *xe, unsigned int head)
{
    struct xe_display *d = &xe->display;
    const u32 bits = XD_GEN8_PIPE_VBLANK | XD_GEN9_PIPE_PLANE1_FLIP_DONE;
    unsigned int pipe;

    if (!d->hw_ready || !d->irq_enabled || head >= XE_DISPLAY_HEADS || !d->head[head].active)
        return;
    pipe = d->head[head].pipe;
    wr(xe, XD_GEN8_DE_PIPE_IIR(pipe), bits);
    wr(xe, XD_GEN8_DE_PIPE_IER(pipe), bits);
    wr(xe, XD_GEN8_DE_PIPE_IMR(pipe), ~bits);
    d->irq_vblank_mask |= 1u << head;
}

void xe_display_irq_disable_head(struct xe_device *xe, unsigned int head)
{
    struct xe_display *d = &xe->display;
    unsigned int pipe;

    if (!d->hw_ready || head >= XE_DISPLAY_HEADS)
        return;
    pipe = d->head[head].pipe;
    d->irq_vblank_mask &= ~(1u << head);
    de_irq_clear_block(xe, XD_GEN8_DE_PIPE_IMR(pipe), XD_GEN8_DE_PIPE_IIR(pipe), XD_GEN8_DE_PIPE_IER(pipe));
}

/* Handles DISPLAY_IRQ (bit 16 of GFX_MSTR_IRQ) inside dg1_irq_service(). Never blocks; only invokes irq_cb
 * (which schedules a thread_call) for owned heads. Returns true if any display interrupt bit was serviced. */
bool xe_display_irq_handle(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    u32 ctl, vblank_heads = 0, flip_heads = 0;
    bool handled = false, hpd = false;
    unsigned int i;

    if (!d->hw_ready || !d->irq_enabled)
        return false;
    ctl = rd(xe, XD_GEN11_DISPLAY_INT_CTL);
    if (!ctl || ctl == ~0u)
        return false;
    wr(xe, XD_GEN11_DISPLAY_INT_CTL, ctl & ~XD_GEN11_DISPLAY_IRQ_ENABLE);
    for (i = 0; i < XE_DISPLAY_HEADS; i++) {
        const struct xe_display_head *h = &d->head[i];
        u32 iir;

        if (!(ctl & XD_GEN8_DE_PIPE_IRQ(h->pipe)))
            continue;
        iir = rd(xe, XD_GEN8_DE_PIPE_IIR(h->pipe));
        if (iir && iir != ~0u) {
            wr(xe, XD_GEN8_DE_PIPE_IIR(h->pipe), iir);
            handled = true;
            if (h->active && (iir & XD_GEN8_PIPE_VBLANK)) {
                d->irq_vblank[i]++;
                d->irq_vblank_us[i] = xe_os_time_us();
                vblank_heads |= 1u << i;
            }
            if (h->active && (iir & XD_GEN9_PIPE_PLANE1_FLIP_DONE)) {
                d->irq_flip[i]++;
                flip_heads |= 1u << i;
            }
        }
    }
    if (ctl & XD_GEN8_DE_PCH_IRQ) {
        const u32 sde = rd(xe, XD_SDEIIR);
        if (sde && sde != ~0u) {
            wr(xe, XD_SDEIIR, sde);
            handled = true;
            d->irq_hpd++;
            d->irq_hpd_pending |= sde;
            hpd = true;
        }
    }
    if (ctl & XD_GEN8_DE_PORT_IRQ) {
        const u32 piir = rd(xe, XD_GEN8_DE_PORT_IIR);
        if (piir && piir != ~0u) { wr(xe, XD_GEN8_DE_PORT_IIR, piir); handled = true; }
    }
    if (ctl & XD_GEN8_DE_MISC_IRQ) {
        const u32 miir = rd(xe, XD_GEN8_DE_MISC_IIR);
        if (miir && miir != ~0u) { wr(xe, XD_GEN8_DE_MISC_IIR, miir); handled = true; }
    }
    if (ctl & XD_GEN11_DE_HPD_IRQ) {
        const u32 hiir = rd(xe, XD_GEN11_DE_HPD_IIR);
        if (hiir && hiir != ~0u) { wr(xe, XD_GEN11_DE_HPD_IIR, hiir); handled = true; hpd = true; }
    }
    wr(xe, XD_GEN11_DISPLAY_INT_CTL, XD_GEN11_DISPLAY_IRQ_ENABLE);
    if ((vblank_heads || flip_heads || hpd) && d->irq_cb)
        d->irq_cb(d->irq_ctx, vblank_heads, flip_heads, hpd);
    return handled;
}

/*
 * After a sleep, with the video memory back: the display engine is brought up again (power wells, core clock, data
 * buffer, PHYs, hot-plug), and each head that was lit is lit as it was, in the heads' order, its framebuffer where it
 * was and with what was in it. A head that showed a client's buffer shows it again. *lit: a bit per head that is.
 * Returns the first error; the heads after a failed one are still tried.
 *
 * Linux: intel_display_driver_resume (the atomic state committed again). The monitors' lists of modes and their
 * receivers' capabilities are the ones read before the sleep; hot-plug looks at the pins again from here on.
 */
int xe_display_resume(struct xe_device *xe, const struct xe_display_resume *heads, u32 *lit)
{
    struct xe_display *d = &xe->display;
    unsigned int i;
    int ret, first = 0;

    *lit = 0;
    if (!d->supported)
        return 0;
    /*
     * What the power cycle took: nothing is lit, the core clock's PLL is off, every register is as reset. What this
     * driver keeps (the framebuffers and their places in the global GTT, the pointers' pictures, the clients' buffers
     * pinned for the planes) is still its own; a framebuffer the mode set allocated is held as a place it was given
     * until the head is lit, so that the mode set's switching everything off first does not give its memory away.
     */
    d->hw_ready = false;
    d->cdclk = 0;
    for (i = 0; i < XE_DISPLAY_HEADS; i++) {
        struct xe_display_head *h = &d->head[i];

        h->active = false;
        h->asleep = false;
        h->flipped = false;
        h->cursor.on = false;
        memset(&h->link, 0, sizeof(h->link));
        if (heads[i].lit && heads[i].fb_owned && !heads[i].was_asleep)
            h->fb.fixed = true;
    }
    ret = xe_display_hw_init(xe);
    if (ret) {
        d->last_error = ret;
        xe_err(xe, "display: the engine did not come up again after the sleep (error %d)", -ret);
        return ret;
    }
    if (xe_irq_armed(xe)) {
        xe_display_irq_reset(xe);
        xe_display_irq_postinstall(xe);
    }
    for (i = 0; i < XE_DISPLAY_HEADS; i++) {
        const struct xe_display_resume *r = &heads[i];
        struct xe_display_head *h = &d->head[i];

        if (!r->lit)
            continue;
        if (r->was_asleep) {
            h->sleep_saved = *r;
            h->sleep_saved.was_asleep = false;
            h->asleep = true;
            if (r->fb_owned)
                h->fb.fixed = false;
            continue;
        }
        ret = xe_display_modeset(xe, i, &r->req);
        if (ret)
            ret = xe_display_modeset(xe, i, &r->req);
        if (r->fb_owned) {
            /* the framebuffer is the head's own again; one a failed mode set let go of goes back to the allocator */
            if (h->fb.bytes && h->fb.vram_offset == r->req.fb_vram_offset)
                h->fb.fixed = false;
            else if (!h->fb.bytes)
                xe_ttm_vram_mgr_free(xe, r->req.fb_vram_offset, r->req.fb_capacity);
        }
        if (ret) {
            xe_err(xe, "display: head %u was not lit again after the sleep (error %d)", i, -ret);
            if (!first)
                first = ret;
            continue;
        }
        *lit |= 1u << i;
        if (r->flipped && xe_display_flip(xe, i, r->flip_slot))
            xe_info(xe, "display: head %u shows its own framebuffer after the sleep: the client's buffer it showed "
                    "is gone", i);
    }
    return first;
}

/* --- up and down --------------------------------------------------------------------------------------------------- */
int xe_display_init(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    unsigned int i;
    int ret;

    if (d->hw_ready)
        return 0;
    d->supported = true;
    for (i = 0; i < XE_DISPLAY_HEADS; i++)
        d->head[i].pipe = head_pipes[i];
    d->hpd_force = xe->opt.display_force_ports & ((1u << XE_PORT_COUNT) - 1);
    if (xe->opt.display_heads >= 4)
        d->split_ab = true;
    ret = xe_display_hw_init(xe);
    if (ret) {
        d->last_error = ret;
        return ret;
    }
    (void)xe_display_read_vbt(xe);
    if (xe_irq_armed(xe)) {
        xe_display_irq_reset(xe);
        xe_display_irq_postinstall(xe);
    }
    xe_info(xe, "display: engine up: core clock %u kHz, configuration table %s", d->cdclk,
            d->vbt_valid ? "read from the card's flash" : "not found");
    return 0;
}

void xe_display_fini(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    unsigned int i;

    if (!d->hw_ready)
        return;
    xe_display_disable(xe);
    xe_display_scanout_fini(xe);            /* (no plane shows a client's buffer now: they are let go of) */
    for (i = 0; i < XE_DISPLAY_HEADS; i++) {
        struct xe_display_cursor *c = &d->head[i].cursor;

        if (c->cpu) {
            xe_ggtt_unmap_range(xe, c->ggtt, (2 * XE_CURSOR_BYTES) >> XE_PAGE_SHIFT);
            xe_os_vram_unmap(xe->os, c->cpu, 2 * XE_CURSOR_BYTES);
            xe_ttm_vram_mgr_free(xe, c->vram_offset, 2 * XE_CURSOR_BYTES);
            memset(c, 0, sizeof(*c));
        }
        /* (a place the memory manager kept from the start was never the allocator's) */
        if (d->head[i].place_bytes && !(xe->vram_mgr.place_size && d->head[i].place_offset >= xe->vram_mgr.place_start &&
                                        d->head[i].place_offset < xe->vram_mgr.place_start + xe->vram_mgr.place_size))
            xe_ttm_vram_mgr_free(xe, d->head[i].place_offset, d->head[i].place_bytes);
        d->head[i].place_offset = d->head[i].place_bytes = 0;
    }
    xe_display_hw_fini(xe);
}
