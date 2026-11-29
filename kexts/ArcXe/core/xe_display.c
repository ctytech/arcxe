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
 *                           disable_ddi_buf, intel_ddi_disable_transcoder_func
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
 * What Linux computes for a whole atomic state is computed here for the one case this driver has: pipe A, one
 * DisplayPort output, one linear XRGB8888 plane, nothing else on the card's display engine. Only watermark level 0
 * is enabled: the deeper levels exist for power states this driver never enters.
 */
#include <string.h>
#include "xe_core.h"
#include "xe_display.h"

#define PIPE            0u              /* pipe A */
#define TRANSCODER      0u              /* transcoder A */
#define DBUF_SLICES     0x3u            /* slices 1 and 2: what Linux gives pipe A alone on this card */
#define DDB_BLOCKS      2048u
#define DDB_CURSOR      32u             /* kept for a cursor plane, at the top, as Linux keeps it */
#define FB_GGTT_BYTES   (64u << 20)     /* 5120 x 2880 x 4 fits */
#define FB_ALIGN        ((u64)SZ_64K)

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
    return link_choices(&xe->display.ports[port], &none, mode->clock, 24, choices, ARRAY_SIZE(choices)) > 0 &&
           xe_display_cdclk_for(mode->clock, NULL) != 0;
}

/* --- detection --------------------------------------------------------------------------------------------------- */
static void aux_power(struct xe_device *xe, enum xe_port_id port, bool on)
{
    (void)xe_display_power_well(xe, XD_ICL_PWR_WELL_CTL_AUX2, xe->display.ports[port].vbt.aux_ch, on, true, "AUX");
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
    live = xe_display_hpd_live(xe);
    for (p = 0; p < XE_PORT_COUNT; p++) {
        struct xe_display_port *port = &d->ports[p];
        const struct xe_port_desc *pd = &xe_port_descs[p];
        bool keep_aux = d->active && d->port == p;
        int ret;

        /* (a pin of a port the board does not have floats: only the table's ports count) */
        port->connected = port->vbt.present && ((live >> p) & 1);
        port->dp_sink = false;
        port->edid_len = 0;
        memset(&port->info, 0, sizeof(port->info));
        if (!port->vbt.present || !port->connected)
            continue;
        if (!port->vbt.dp) {
            xe_info(xe, "display: port %s: something is plugged in, and the port is HDMI only: not driven by this "
                    "driver", pd->name);
            continue;
        }
        if (d->phy_failed & (1u << pd->phy))
            continue;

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

                usable++;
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
    }
    if (!usable)
        xe_info(xe, "display: nothing this driver can light is plugged in (hot-plug pins %#x)", live);
    return usable;
}

/* --- the framebuffer ---------------------------------------------------------------------------------------------- */
static void fb_release(struct xe_device *xe)
{
    struct xe_display_fb *fb = &xe->display.fb;

    if (!fb->bytes)
        return;
    xe_ggtt_unmap_range(xe, xe->display.ggtt_base, (u32)(fb->bytes >> XE_PAGE_SHIFT));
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
 * Video memory the CPU reaches, for width x height in 32 bits, behind the display's range of the global GTT:
 * allocated here, or the place the request names (checked by the caller with fb_fixed_fits).
 */
static int fb_create(struct xe_device *xe, u32 width, u32 height, const struct xe_display_request *req)
{
    struct xe_display *d = &xe->display;
    u32 stride;
    const u64 bytes = xe_display_fb_bytes(width, height, &stride);
    u64 offset;
    int ret;

    if (!d->ggtt_bytes) {
        ret = xe_ggtt_alloc_range(xe, FB_GGTT_BYTES, &d->ggtt_base);
        if (ret) {
            xe_err(xe, "display: no room in the global GTT for a framebuffer (error %d)", -ret);
            return ret;
        }
        d->ggtt_bytes = FB_GGTT_BYTES;
    }
    if (bytes > d->ggtt_bytes)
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
    ret = xe_ggtt_map_vram(xe, d->ggtt_base, offset, bytes);
    if (ret) {
        if (!req->fb_fixed)
            xe_ttm_vram_mgr_free(xe, offset, bytes);
        return ret;
    }
    d->fb.fixed = req->fb_fixed;
    d->fb.vram_offset = offset;
    d->fb.bytes = bytes;
    d->fb.ggtt = d->ggtt_base;
    d->fb.width = width;
    d->fb.height = height;
    d->fb.stride = stride;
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
    const u32 conf = rd(xe, XD_TRANSCONF(pipe));
    const u32 func = rd(xe, XD_TRANS_DDI_FUNC_CTL(pipe));
    const bool ours = d->active && pipe == PIPE;
    const struct xe_port_desc *pd = NULL;
    unsigned int port_id = 0, n;
    u32 v;

    if (conf == ~0u)
        return;
    if (ours) {                             /* this driver's own: the port is known, however far the mode set got */
        port_id = d->port;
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
        u8 d3 = 0x02;

        if (ours && d->link.trained)        /* the receiver may sleep (DPCD SET_POWER D3) */
            (void)xe_dp_aux_native_write(xe, d->ports[port_id].vbt.aux_ch, 0x600, &d3, 1);
        v = rd(xe, XD_DDI_BUF_CTL(pd->ddi));
        if (v & XD_DDI_BUF_CTL_ENABLE)
            wr(xe, XD_DDI_BUF_CTL(pd->ddi), v & ~XD_DDI_BUF_CTL_ENABLE);
        rmw(xe, XD_DP_TP_CTL(pipe), XD_DP_TP_CTL_ENABLE, 0);
        if (v & XD_DDI_BUF_CTL_ENABLE)
            (void)wait_reg(xe, XD_DDI_BUF_CTL(pd->ddi), XD_DDI_BUF_IS_IDLE, XD_DDI_BUF_IS_IDLE, 1000, NULL);
        wr(xe, XD_TRANS_CLK_SEL(pipe), 0);
        (void)xe_display_power_well(xe, XD_ICL_PWR_WELL_CTL_DDI2, pd->ddi, false, false, "DDI IO");
        xe_dp_mpllb_disable(xe, pd->phy);
        if (ours)
            aux_power(xe, (enum xe_port_id)port_id, false);
    } else {
        wr(xe, XD_TRANS_CLK_SEL(pipe), 0);
    }
}

static bool pipe_well_up(struct xe_device *xe, unsigned int pipe)
{
    return rd(xe, XD_HSW_PWR_WELL_CTL2) & XD_PWR_WELL_STATE(XD_PW_IDX_PW_A + pipe);
}

/* Everything dark: this driver's output, and any pipe somebody else left running. */
void xe_display_disable(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    bool own_done = false;
    unsigned int p;

    if (!d->hw_ready)
        return;
    xe_os_checkpoint(xe->os, "display: off");
    for (p = 0; p < XE_MAX_PIPES; p++) {
        u32 conf;

        if (!pipe_well_up(xe, p))
            continue;
        conf = rd(xe, XD_TRANSCONF(p));
        if (conf == ~0u || (!(conf & XD_TRANSCONF_ENABLE) && !(d->active && p == PIPE)))
            continue;
        if (!(d->active && p == PIPE)) {
            xe_info(xe, "display: pipe %c was lit by somebody else: switched off", 'A' + p);
            d->took_over = true;
        }
        pipe_off(xe, p);
        if (d->active && p == PIPE)
            own_done = true;
        (void)xe_display_power_well(xe, XD_HSW_PWR_WELL_CTL2, XD_PW_IDX_PW_A + p, false, false, "pipe");
    }
    if (d->active && !own_done)             /* (a mode set that ended before its pipe had power) */
        pipe_off(xe, PIPE);
    (void)xe_display_dbuf_slices(xe, 0x1);
    fb_release(xe);
    d->active = false;
    d->scaled = false;
    memset(&d->link, 0, sizeof(d->link));
}

/* --- on ------------------------------------------------------------------------------------------------------------ */
static void write_timings(struct xe_device *xe, const struct xe_mode *m)
{
    /* the vertical blank starts with the last active line: no latency, and the register's own start is unused */
    wr(xe, XD_TRANS_SET_CONTEXT_LATENCY(TRANSCODER), 0);
    wr(xe, XD_TRANS_VSYNCSHIFT(TRANSCODER), 0);
    wr(xe, XD_TRANS_HTOTAL(TRANSCODER), ((u32)(m->htotal - 1) << 16) | (u32)(m->hdisplay - 1));
    wr(xe, XD_TRANS_HBLANK(TRANSCODER), ((u32)(m->htotal - 1) << 16) | (u32)(m->hdisplay - 1));
    wr(xe, XD_TRANS_HSYNC(TRANSCODER), ((u32)(m->hsync_end - 1) << 16) | (u32)(m->hsync_start - 1));
    wr(xe, XD_TRANS_VTOTAL(TRANSCODER), ((u32)(m->vtotal - 1) << 16) | (u32)(m->vdisplay - 1));
    wr(xe, XD_TRANS_VBLANK(TRANSCODER), (u32)(m->vtotal - 1) << 16);
    wr(xe, XD_TRANS_VSYNC(TRANSCODER), ((u32)(m->vsync_end - 1) << 16) | (u32)(m->vsync_start - 1));
}

static void write_plane(struct xe_device *xe, bool arm)
{
    const struct xe_display *d = &xe->display;
    const struct xe_display_fb *fb = &d->fb;
    unsigned int level;

    wr(xe, XD_PLANE_STRIDE(PIPE), fb->stride / 64);
    wr(xe, XD_PLANE_POS(PIPE), 0);
    wr(xe, XD_PLANE_SIZE(PIPE), ((fb->height - 1) << 16) | (fb->width - 1));
    wr(xe, XD_PLANE_KEYVAL(PIPE), 0);
    wr(xe, XD_PLANE_KEYMSK(PIPE), 0);
    wr(xe, XD_PLANE_KEYMAX(PIPE), XD_PLANE_KEYMAX_ALPHA(0xff));
    wr(xe, XD_PLANE_OFFSET(PIPE), 0);
    wr(xe, XD_PLANE_COLOR_CTL(PIPE), XD_PLANE_COLOR_PLANE_GAMMA_DISABLE);
    wr(xe, XD_PLANE_WM(PIPE, 0), XD_PLANE_WM_EN | XD_PLANE_WM_LINES(d->wm.lines) | d->wm.blocks);
    for (level = 1; level < 8; level++)
        wr(xe, XD_PLANE_WM(PIPE, level), 0);
    wr(xe, XD_PLANE_WM_TRANS(PIPE), 0);
    wr(xe, XD_PLANE_BUF_CFG(PIPE), XD_PLANE_BUF_END(d->wm.ddb_end - 1) | XD_PLANE_BUF_START(d->wm.ddb_start));
    for (level = 0; level < 8; level++)
        wr(xe, XD_CUR_WM(PIPE, level), 0);
    wr(xe, XD_CUR_WM_TRANS(PIPE), 0);
    wr(xe, XD_CUR_BUF_CFG(PIPE), XD_PLANE_BUF_END(DDB_BLOCKS - 1) | XD_PLANE_BUF_START(DDB_BLOCKS - DDB_CURSOR));
    if (arm) {
        /* the control register arms itself when the plane was off; the surface register arms the rest */
        wr(xe, XD_PLANE_CTL(PIPE), XD_PLANE_CTL_ENABLE | XD_PLANE_CTL_ARB_SLOTS(1) | XD_PLANE_CTL_FORMAT_XRGB_8888);
        wr(xe, XD_PLANE_SURF(PIPE), fb->ggtt);
    }
}

/* The plane of a mode that was set with the plane left off (so that the framebuffer could be painted first). */
int xe_display_plane_on(struct xe_device *xe)
{
    if (!xe->display.active)
        return -XE_ENODEV;
    write_plane(xe, true);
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

static int light(struct xe_device *xe, enum xe_port_id port_id, const struct xe_mode *mode, u32 fb_w, u32 fb_h,
                 unsigned int bpc, const struct link_choice *choice, bool plane)
{
    struct xe_display *d = &xe->display;
    struct xe_display_port *port = &d->ports[port_id];
    const struct xe_port_desc *pd = &xe_port_descs[port_id];
    const u32 bpp = bpc * 3;
    const u32 pixel_rate = pipe_pixel_rate(mode, fb_w, fb_h);
    u32 func, v, linetime;
    int ret;

    d->link.rate = choice->rate;
    d->link.lanes = choice->lanes;

    xe_os_checkpoint(xe->os, "display: port clock and power");
    ret = xe_dp_mpllb_enable(xe, pd->phy, choice->rate);
    if (ret)
        return ret;
    ret = xe_display_power_well(xe, XD_ICL_PWR_WELL_CTL_DDI2, pd->ddi, true, false, "DDI IO");
    if (ret)
        return ret;
    wr(xe, XD_TRANS_CLK_SEL(TRANSCODER), XD_TRANS_CLK_SEL_PORT(pd->phy));
    wr(xe, XD_TRANS_DP2_CTL(TRANSCODER), 0);
    func = XD_TRANS_DDI_SELECT_PORT(pd->ddi) | XD_TRANS_DDI_MODE_SELECT_DP_SST |
           (bpc == 10 ? XD_TRANS_DDI_BPC_10 : XD_TRANS_DDI_BPC_8) | XD_DDI_PORT_WIDTH(choice->lanes) |
           ((mode->flags & XE_MODE_PVSYNC) ? XD_TRANS_DDI_PVSYNC : 0) |
           ((mode->flags & XE_MODE_PHSYNC) ? XD_TRANS_DDI_PHSYNC : 0);
    wr(xe, XD_TRANS_DDI_FUNC_CTL(TRANSCODER), func);

    xe_os_checkpoint(xe->os, "display: link training");
    ret = xe_dp_link_train(xe, port_id, TRANSCODER, &port->sink, &d->link);
    if (ret) {
        d->train_failures++;
        return ret;
    }
    xe_dp_link_stop(xe, port_id, TRANSCODER);
    wr(xe, XD_TRANS_MSA_MISC(TRANSCODER), XD_MSA_MISC_SYNC_CLOCK | (bpc == 10 ? XD_MSA_MISC_10_BPC : XD_MSA_MISC_8_BPC));

    xe_os_checkpoint(xe->os, "display: transcoder and pipe");
    wr(xe, XD_PIPESRC(PIPE), ((fb_w - 1) << 16) | (fb_h - 1));
    wr(xe, XD_PIPE_MISC(PIPE), (bpc == 10 ? XD_PIPE_MISC_BPC_10 : XD_PIPE_MISC_BPC_8) | XD_PIPE_MISC_PIXEL_ROUNDING_TRUNC);
    xe_display_compute_m_n(bpp, choice->lanes, mode->clock, choice->rate, &d->data_m, &d->data_n, &d->link_m,
                           &d->link_n);
    wr(xe, XD_PIPE_DATA_M1(TRANSCODER), XD_TU_SIZE(64) | d->data_m);
    wr(xe, XD_PIPE_DATA_N1(TRANSCODER), d->data_n);
    wr(xe, XD_PIPE_LINK_M1(TRANSCODER), d->link_m);
    wr(xe, XD_PIPE_LINK_N1(TRANSCODER), d->link_n);
    write_timings(xe, mode);
    wr(xe, XD_TRANS_VRR_CTL(TRANSCODER), 0);
    wr(xe, XD_TRANS_MULT(TRANSCODER), 0);
    rmw(xe, XD_CHICKEN_TRANS(TRANSCODER), XD_HSW_FRAME_START_DELAY_MASK, 0);
    wr(xe, XD_TRANSCONF(TRANSCODER), 0);
    (void)rd(xe, XD_TRANSCONF(TRANSCODER));

    if (d->scaled) {
        u32 x, y, w, h;

        scaled_window(mode, fb_w, fb_h, &x, &y, &w, &h);
        wr(xe, XD_PS_CTRL(PIPE), XD_PS_SCALER_EN);
        wr(xe, XD_PS_VPHASE(PIPE), XD_PS_Y_PHASE(0) | XD_PS_UV_RGB_PHASE(scaler_phase(fb_h, h)));
        wr(xe, XD_PS_HPHASE(PIPE), XD_PS_Y_PHASE(0) | XD_PS_UV_RGB_PHASE(scaler_phase(fb_w, w)));
        wr(xe, XD_PS_WIN_POS(PIPE), (x << 16) | y);
        wr(xe, XD_PS_WIN_SZ(PIPE), (w << 16) | h);
    }
    /* no gamma, no colour matrix, a black background */
    wr(xe, XD_GAMMA_MODE(PIPE), 0);
    wr(xe, XD_PIPE_CSC_MODE(PIPE), 0);
    wr(xe, XD_SKL_BOTTOM_COLOR(PIPE), 0);
    /* in eighths of a microsecond, rounded up as the Linux this was compared with on the card (6.18) rounds it */
    linetime = (mode->htotal * 1000u * 8u + mode->clock - 1) / mode->clock;
    wr(xe, XD_WM_LINETIME(PIPE), linetime > 0x1ff ? 0x1ff : linetime);
    /* Display WA #1153 and Wa_1605353570 as on every pipe; underrun recovery off (its bit is inverted on DG2);
     * Wa_14010547955 */
    rmw(xe, XD_PIPE_CHICKEN(PIPE), XD_UNDERRUN_RECOVERY_ENABLE_DG2,
        XD_PER_PIXEL_ALPHA_BYPASS_EN | XD_PIXEL_ROUNDING_TRUNC_FB_PASSTHRU | XD_DG2_RENDER_CCSTAG_4_3_EN);
    rmw(xe, XD_PIPE_MBUS_DBOX_CTL(PIPE),
        XD_MBUS_DBOX_B2B_TRANSACTIONS_MAX_MASK | XD_MBUS_DBOX_B2B_TRANSACTIONS_DELAY_MASK |
        XD_MBUS_DBOX_REGULATE_B2B_TRANSACTIONS_EN | XD_MBUS_DBOX_BW_CREDIT_MASK | XD_MBUS_DBOX_B_CREDIT_MASK |
        XD_MBUS_DBOX_A_CREDIT_MASK,
        XD_MBUS_DBOX_B2B_TRANSACTIONS_MAX(16) | XD_MBUS_DBOX_B2B_TRANSACTIONS_DELAY(1) |
        XD_MBUS_DBOX_REGULATE_B2B_TRANSACTIONS_EN | XD_MBUS_DBOX_BW_CREDIT(2) | XD_MBUS_DBOX_B_CREDIT(12) |
        XD_MBUS_DBOX_A_CREDIT(2));
    ret = compute_wm(pixel_rate, mode->htotal, fb_w, wm_latency_us(xe), DDB_BLOCKS - DDB_CURSOR, &d->wm);
    if (ret) {
        xe_err(xe, "display: no watermark for %ux%u at %u kHz fits the data buffer", fb_w, fb_h, pixel_rate);
        return ret;
    }
    d->wm.ddb_start = 0;
    d->wm.ddb_end = DDB_BLOCKS - DDB_CURSOR;
    write_plane(xe, false);

    xe_os_checkpoint(xe->os, "display: enable the transcoder");
    wr(xe, XD_TRANS_DDI_FUNC_CTL2(TRANSCODER), 0);
    wr(xe, XD_TRANS_DDI_FUNC_CTL(TRANSCODER), func | XD_TRANS_DDI_FUNC_ENABLE);
    rmw(xe, XD_PIPE_ARB_CTL(PIPE), 0, XD_PIPE_ARB_USE_PROG_SLOTS);     /* Wa_22012358565 */
    wr(xe, XD_TRANSCONF(TRANSCODER), XD_TRANSCONF_ENABLE);
    (void)rd(xe, XD_TRANSCONF(TRANSCODER));
    if (wait_reg(xe, XD_TRANSCONF(TRANSCODER), XD_TRANSCONF_STATE_ENABLE, XD_TRANSCONF_STATE_ENABLE, 100000, &v)) {
        xe_err(xe, "display: pipe A did not start (TRANSCONF %#x)", v);
        return -XE_ETIMEDOUT;
    }
    /* underruns of the start-up are not this picture's: the sticky bits are written back to clear them */
    wr(xe, XD_PIPE_STATUS(PIPE), rd(xe, XD_PIPE_STATUS(PIPE)));
    if (plane)
        write_plane(xe, true);
    return 0;
}

/*
 * Lights an output. Whatever was lit before goes dark first (a full mode set every time). On failure everything
 * is dark and the reason is in the log; -XE_ENODEV when nothing suitable is plugged in.
 */
int xe_display_modeset(struct xe_device *xe, const struct xe_display_request *req)
{
    struct xe_display *d = &xe->display;
    const unsigned int bpc = req->bpc == 10 ? 10 : 8;
    struct link_choice choices[12];
    const struct xe_mode *mode;
    struct xe_display_port *port;
    unsigned int nchoices, c, p;
    u32 fb_w, fb_h, cdclk;
    int port_id = -1, ret;

    if (!d->hw_ready)
        return -XE_ENODEV;
    d->modesets++;
    if (req->port >= 0 && req->port < XE_PORT_COUNT) {
        port_id = req->port;
    } else {
        for (p = 0; p < XE_PORT_COUNT && port_id < 0; p++)
            if (d->ports[p].dp_sink && d->ports[p].info.nmodes)
                port_id = (int)p;
    }
    if (port_id < 0 || !d->ports[port_id].dp_sink || !d->ports[port_id].info.nmodes) {
        ret = -XE_ENODEV;
        xe_err(xe, "display: no DisplayPort monitor with a readable EDID to light%s", port_id >= 0 ? " on that port" : "");
        goto fail;
    }
    port = &d->ports[port_id];
    if (req->mode_index)
        mode = req->mode_index <= port->info.nmodes ? &port->info.modes[req->mode_index - 1] : NULL;
    else
        mode = xe_display_pick_mode(&port->info, req->width, req->height, req->refresh_hz);
    if (!mode) {
        ret = -XE_EINVAL;
        xe_err(xe, "display: \"%s\" lists no %ux%u mode%s", port->info.name, req->width, req->height,
               req->refresh_hz ? " at that refresh rate" : "");
        goto fail;
    }
    fb_w = req->fb_width ? req->fb_width : mode->hdisplay;
    fb_h = req->fb_height ? req->fb_height : mode->vdisplay;
    /* the scaler takes a source up to 5120 wide and shrinks by less than three (its window keeps the shape) */
    if (fb_w < 64 || fb_h < 64 || fb_w > 5120 || fb_h > 4320 ||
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
    nchoices = link_choices(port, req, mode->clock, bpc * 3, choices, ARRAY_SIZE(choices));
    cdclk = xe_display_cdclk_for(pipe_pixel_rate(mode, fb_w, fb_h), NULL);
    if (!nchoices || !cdclk) {
        ret = -XE_EINVAL;
        xe_err(xe, "display: %ux%u at %u kHz and %u bits a colour is more than %s carries", mode->hdisplay,
               mode->vdisplay, mode->clock, bpc, nchoices ? "the card's display clock" : "the link to this monitor");
        goto fail;
    }

    xe_display_disable(xe);

    xe_os_checkpoint(xe->os, "display: framebuffer, core clock, pipe power");
    ret = fb_create(xe, fb_w, fb_h, req);
    if (ret)
        goto fail;
    ret = xe_display_set_cdclk(xe, cdclk);
    if (ret)
        goto fail_dark;
    ret = xe_display_power_well(xe, XD_HSW_PWR_WELL_CTL2, XD_PW_IDX_PW_A, true, false, "PW_A");
    if (ret)
        goto fail_dark;
    ret = xe_display_dbuf_slices(xe, DBUF_SLICES);
    if (ret)
        goto fail_dark;

    d->active = true;                       /* from here on xe_display_disable has this driver's own work to undo */
    d->port = (u8)port_id;
    d->bpc = (u8)bpc;
    d->mode = *mode;
    d->scaled = fb_w != mode->hdisplay || fb_h != mode->vdisplay;
    aux_power(xe, (enum xe_port_id)port_id, true);

    /* the link Linux would take first; when it does not train, the wider and faster ones that also carry the mode */
    for (c = 0; c < nchoices; c++) {
        ret = light(xe, (enum xe_port_id)port_id, mode, fb_w, fb_h, bpc, &choices[c], !req->plane_off);
        if (!ret)
            break;
        xe_err(xe, "display: port %s did not light at %u kHz x %u lanes (error %d)%s", xe_port_descs[port_id].name,
               choices[c].rate, choices[c].lanes, -ret, c + 1 < nchoices ? "; trying the next link" : "");
        /* dark again, keeping the framebuffer and the pipe's power for the next try */
        pipe_off(xe, PIPE);
        d->link.trained = false;
        if (c + 1 < nchoices)
            aux_power(xe, (enum xe_port_id)port_id, true);
    }
    if (ret)
        goto fail_dark;

    xe_info(xe, "display: port %s lit: %ux%u at %u.%03u Hz (%u kHz), %u bits a colour, link %u kHz x %u lanes "
            "(TPS%u, swing %u, pre-emphasis %u, %u+%u tries); framebuffer %ux%u stride %u at video memory %#llx%s, "
            "GTT %#x%s; core clock %u kHz", xe_port_descs[port_id].name, mode->hdisplay, mode->vdisplay,
            xe_mode_refresh_mhz(mode) / 1000, xe_mode_refresh_mhz(mode) % 1000, mode->clock, bpc, d->link.rate,
            d->link.lanes, d->link.pattern, d->link.vswing[0], d->link.preemph[0], d->link.cr_tries,
            d->link.eq_tries, fb_w, fb_h, d->fb.stride, (unsigned long long)d->fb.vram_offset,
            d->fb.fixed ? " (the place it was given)" : "", d->fb.ggtt, d->scaled ? ", scaled by the pipe" : "", d->cdclk);
    d->last_error = 0;
    return 0;

fail_dark:
    xe_display_disable(xe);
fail:
    d->modeset_failures++;
    d->last_error = ret;
    return ret;
}

/*
 * Is the picture going out? Looks, over `wait_ms`, at whether the pipe counts frames, whether it has reported an
 * underrun since the last look, and what the receiver says of the link (lanes locked, aligned, in sync). 0 when all
 * three are well; the log says which is not.
 */
int xe_display_check(struct xe_device *xe, u32 wait_ms)
{
    struct xe_display *d = &xe->display;
    u32 f0, f1, status;
    u8 st[4];
    int ret = 0;

    if (!d->active)
        return -XE_ENODEV;
    f0 = rd(xe, XD_PIPE_FRMCOUNT(PIPE));
    xe_os_usleep(wait_ms * 1000);
    f1 = rd(xe, XD_PIPE_FRMCOUNT(PIPE));
    d->last_frame_count = f1;
    status = rd(xe, XD_PIPE_STATUS(PIPE));
    if (f1 == f0) {
        xe_err(xe, "display: pipe A counted no frame in %u ms (frame count %u)", wait_ms, f1);
        ret = -XE_EIO;
    }
    if (status & (XD_PIPE_STATUS_UNDERRUN | XD_PIPE_STATUS_SOFT_UNDERRUN | XD_PIPE_STATUS_HARD_UNDERRUN |
                  XD_PIPE_STATUS_PORT_UNDERRUN)) {
        xe_err(xe, "display: pipe A reports an underrun (status %#x)", status);
        wr(xe, XD_PIPE_STATUS(PIPE), status);
        ret = -XE_EIO;
    }
    if (xe_dp_aux_native_read(xe, d->ports[d->port].vbt.aux_ch, 0x202, st, sizeof(st)) < 0) {
        xe_err(xe, "display: the receiver on port %s does not answer", xe_port_descs[d->port].name);
        return -XE_EIO;
    }
    memcpy(d->link.status, st, sizeof(st));
    {
        const u8 lane_mask = d->link.lanes == 4 ? 0x77 : d->link.lanes == 2 ? 0x77 : 0x07;
        const bool lanes_ok = (st[0] & lane_mask) == lane_mask && (d->link.lanes < 4 || (st[1] & 0x77) == 0x77);

        if (!lanes_ok || !(st[2] & 0x01)) {
            xe_err(xe, "display: the receiver reports the link lost (lane status %02x %02x, align %02x, sink %02x)",
                   st[0], st[1], st[2], st[3]);
            ret = -XE_EIO;
        } else if (!(st[3] & 0x01)) {
            xe_err(xe, "display: the receiver's link is up and it reports no stream in sync (sink status %02x)", st[3]);
            ret = -XE_EIO;
        }
    }
    return ret;
}

/* --- up and down --------------------------------------------------------------------------------------------------- */
int xe_display_init(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;
    int ret;

    if (d->hw_ready)
        return 0;
    d->supported = true;
    ret = xe_display_hw_init(xe);
    if (ret) {
        d->last_error = ret;
        return ret;
    }
    (void)xe_display_read_vbt(xe);
    xe_info(xe, "display: engine up: core clock %u kHz, configuration table %s", d->cdclk,
            d->vbt_valid ? "read from the card's flash" : "not found");
    return 0;
}

void xe_display_fini(struct xe_device *xe)
{
    struct xe_display *d = &xe->display;

    if (!d->hw_ready)
        return;
    xe_display_disable(xe);
    xe_display_hw_fini(xe);
}
