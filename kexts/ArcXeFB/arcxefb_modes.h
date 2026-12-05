/* SPDX-License-Identifier: MIT */
/*
 * ArcXeFB's modes once ArcXe has lit the monitor itself (ArcXeFB 0.5.0), in plain C with no kernel headers so that
 * tests/host/test_core.c runs the same code: which of the monitor's modes the framebuffer offers to macOS, under
 * which numbers, what it says of each, and whether what ArcXe tells it (arcxe_bridge.h, struct ArcXeFBDisplay) is
 * a picture it can go on with.
 *
 * Until ArcXe tells it anything the framebuffer has the one mode of the picture it adopted (ARCXEFB_MODE_ADOPTED).
 * Afterwards it has the monitor's: mode number n of the monitor's list (from 1) is display mode
 * ARCXEFB_MODE_BASE + n. Not every one is offered: only those ArcXe says can be lit, whose framebuffer fits the
 * memory there is for it, and that are no second copy of an earlier one (an EDID often lists a timing twice, in
 * its base block and in an extension).
 */
#ifndef ARCXEFB_MODES_H
#define ARCXEFB_MODES_H

#include <stdint.h>
#include <string.h>
#include "arcxe_bridge.h"
#include "arcxefb_geom.h"

#define ARCXEFB_MODE_ADOPTED    1u
#define ARCXEFB_MODE_BASE       0x1000u

/* Is the monitor's mode i (from 0) offered? */
static inline int arcxefb_mode_offered(const struct ArcXeFBDisplay *d, uint32_t i)
{
    const struct ArcXeDisplayMode *m;
    uint32_t j;

    if (i >= d->nmodes || i >= ARCXE_DISPLAY_MAX_MODES)
        return 0;
    m = &d->modes[i];
    if (!(m->flags & ARCXE_MODE_POSSIBLE) || m->width < 640 || m->height < 480 || m->width > 16384 || m->height > 16384)
        return 0;
    if (!m->clock || !m->refreshMilliHz || m->htotal <= m->width || m->vtotal <= m->height)
        return 0;
    if ((uint64_t)arcxe_display_row_bytes(m->width) * m->height > d->screen.capacity)
        return 0;
    /* (a mode like an earlier one is like it in all of the above too: if that one was not offered, neither is this) */
    for (j = 0; j < i; j++) {
        const struct ArcXeDisplayMode *e = &d->modes[j];

        if (e->width == m->width && e->height == m->height && e->clock == m->clock && e->htotal == m->htotal &&
            e->vtotal == m->vtotal)
            return 0;
    }
    return 1;
}

/* The display mode numbers offered, in the monitor's order: how many there are; the first `max` go to ids. */
static inline uint32_t arcxefb_mode_ids(const struct ArcXeFBDisplay *d, uint32_t *ids, uint32_t max)
{
    uint32_t i, n = 0;

    for (i = 0; i < d->nmodes && i < ARCXE_DISPLAY_MAX_MODES; i++) {
        if (!arcxefb_mode_offered(d, i))
            continue;
        if (ids && n < max)
            ids[n] = ARCXEFB_MODE_BASE + i + 1;
        n++;
    }
    return n;
}

/* The monitor's mode behind a display mode number, if it is one that is offered; its number from 1 in *index. */
static inline const struct ArcXeDisplayMode *arcxefb_mode_by_id(const struct ArcXeFBDisplay *d, uint32_t id, uint32_t *index)
{
    uint32_t i;

    if (id <= ARCXEFB_MODE_BASE || id - ARCXEFB_MODE_BASE > ARCXE_DISPLAY_MAX_MODES)
        return NULL;
    i = id - ARCXEFB_MODE_BASE - 1;
    if (!arcxefb_mode_offered(d, i))
        return NULL;
    if (index)
        *index = i + 1;
    return &d->modes[i];
}

/* The display mode number of the monitor's mode `index` (from 1), which need not be the entry that is offered:
 * a second copy of a timing answers with the number of the first. 0: none. */
static inline uint32_t arcxefb_mode_id_of(const struct ArcXeFBDisplay *d, uint32_t index)
{
    const struct ArcXeDisplayMode *m;
    uint32_t j;

    if (!index || index > d->nmodes || index > ARCXE_DISPLAY_MAX_MODES)
        return 0;
    m = &d->modes[index - 1];
    for (j = 0; j < index; j++) {
        const struct ArcXeDisplayMode *e = &d->modes[j];

        if (e->width == m->width && e->height == m->height && e->clock == m->clock && e->htotal == m->htotal &&
            e->vtotal == m->vtotal)
            return arcxefb_mode_offered(d, j) ? ARCXEFB_MODE_BASE + j + 1 : 0;
    }
    return 0;
}

/* A refresh rate in thousandths of a hertz as IOKit's 16.16 fixed point, and as a frame's length in nanoseconds. */
static inline uint32_t arcxefb_refresh_fixed(uint32_t milli_hz)
{
    return (uint32_t)(((uint64_t)milli_hz << 16) / 1000u);
}

static inline uint64_t arcxefb_frame_ns(uint32_t milli_hz)
{
    /* (between 10 and 1000 Hz; anything else is taken for 60) */
    if (milli_hz < 10000u || milli_hz > 1000000u)
        return 16666667ull;
    return 1000000000000ull / milli_hz;
}

/*
 * What ArcXe says it lit: is it the picture this framebuffer has (g), with one of the monitor's modes on it that
 * can be offered? NULL when it is, else why not. The framebuffer goes on as it was when it is not.
 */
static inline const char *arcxefb_display_check(const struct ArcXeFBDisplay *d, const struct arcxefb_geom *g)
{
    const struct ArcXeDisplayMode *m;

    if (d->version != ARCXE_DISPLAY_LINK_VERSION)
        return "another version of the interface";
    if (d->head != 0)
        return "not the first head's monitor";
    if (g->foreign || !g->resolved)
        return "this framebuffer's picture is not on the card";
    if (d->screen.physical != g->phys)
        return "the picture is at another address than the one adopted";
    if (d->screen.width != g->width || d->screen.height != g->height || d->screen.rowBytes != g->rowBytes)
        return "the picture has another size or row length than the one adopted";
    if (d->screen.capacity < g->bytes || d->screen.capacity > (1ull << 30))
        return "the memory given for the modes does not hold the picture there is";
    if (d->screen.scaled)
        return "the mode that is lit is not the desktop's size (the pipe scales it): no mode to call current";
    if (!d->nmodes || d->nmodes > ARCXE_DISPLAY_MAX_MODES)
        return "no list of modes";
    if (d->edidBytes > ARCXE_EDID_MAX || (d->edidBytes % 128))
        return "an EDID that is not whole blocks";
    if (!arcxefb_mode_id_of(d, d->screen.modeIndex))
        return "the mode that is lit is not one that can be offered";
    m = &d->modes[d->screen.modeIndex - 1];
    if (m->width != g->width || m->height != g->height || arcxe_display_row_bytes(m->width) != g->rowBytes)
        return "the mode that is lit has another size or row length than the picture";
    return NULL;
}

/*
 * The same question for a framebuffer whose screen is a place it already knows: `capacity` bytes at `physical`
 * that it has given to macOS. That is the second framebuffer at its first word (ArcXeFB 0.6.0: it adopted no
 * picture, but was told at its making where its screen would be: arcxe_bridge.h, struct ArcXeFBSecondHead), and
 * either framebuffer when a monitor is plugged in again (0.7.0: ARCXEFB_FN_REPLUGGED), which may be another
 * monitor with another size lit. What ArcXe says it lit on `head` is taken if it is that very memory, with rows
 * of the length both kexts compute and one of the monitor's modes of that very size lit on it. NULL when it is,
 * else why not.
 */
static inline const char *arcxefb_display_check_place(const struct ArcXeFBDisplay *d, uint32_t head, uint64_t physical,
                                                      uint64_t capacity)
{
    const struct ArcXeDisplayMode *m;

    if (d->version != ARCXE_DISPLAY_LINK_VERSION)
        return "another version of the interface";
    if (d->head != head)
        return head == 1 ? "not the second head's monitor" : head == 2 ? "not the third head's monitor" :
               head == 3 ? "not the fourth head's monitor" : "not the first head's monitor";
    if (!physical || d->screen.physical != physical || d->screen.capacity != capacity)
        return "the screen is not the memory this framebuffer was made with";
    if (d->screen.width < 640 || d->screen.height < 480 || d->screen.width > 16384 || d->screen.height > 16384)
        return "a screen of no usable size";
    if (d->screen.rowBytes != arcxe_display_row_bytes(d->screen.width))
        return "rows of another length than a framebuffer of that width has";
    if ((uint64_t)d->screen.rowBytes * d->screen.height > d->screen.capacity || d->screen.capacity > (1ull << 30))
        return "the memory given for the modes does not hold the picture there is";
    if (d->screen.scaled)
        return "the mode that is lit is not the screen's size (the pipe scales it): no mode to call current";
    if (!d->nmodes || d->nmodes > ARCXE_DISPLAY_MAX_MODES)
        return "no list of modes";
    if (d->edidBytes > ARCXE_EDID_MAX || (d->edidBytes % 128))
        return "an EDID that is not whole blocks";
    if (!arcxefb_mode_id_of(d, d->screen.modeIndex))
        return "the mode that is lit is not one that can be offered";
    m = &d->modes[d->screen.modeIndex - 1];
    if (m->width != d->screen.width || m->height != d->screen.height)
        return "the mode that is lit has another size than the screen";
    return NULL;
}

/*
 * A display mode number that the list does not have, asked about after the monitor changed (0.7.0): is it one the
 * monitor before this one may have had? Such a number answers as the mode that was lit when the lists changed, as
 * the adopted mode's number does: CoreDisplay asserts when a number it still holds is unknown to the framebuffer.
 */
static inline int arcxefb_mode_id_stale(const struct ArcXeFBDisplay *d, uint32_t id)
{
    return id > ARCXEFB_MODE_BASE && id - ARCXEFB_MODE_BASE <= ARCXE_DISPLAY_MAX_MODES && !arcxefb_mode_by_id(d, id, NULL);
}

/*
 * Scaled modes (ArcXeFB 0.11.0, ArcXe 0.30.0): a framebuffer of another size than the monitor's mode, which the
 * pipe's scaler fits to the mode. This is how macOS gets its "looks like" resolutions: a framebuffer of 5120 x 2880
 * shown on a 3840 x 2160 monitor is the HiDPI desktop of 2560 x 1440, one of 3840 x 2160 on a 2560 x 1440 monitor
 * that of 1920 x 1080.
 *
 * macOS makes such modes itself (CoreDisplay, with the code that was IOGraphics' IOGraphicsLib). A framebuffer that
 * publishes what its scaler takes (the property IOFBScalerInfo) is asked, timing by timing, whether it can show a
 * "detailed timing" whose horizontalScaled and verticalScaled say the framebuffer's size
 * (IOFramebuffer::validateDetailedTiming); the ones it takes are then handed over as a list
 * (IOFramebuffer::setDetailedTimings), each with a display mode number macOS chose, from 0x80000000 on, and are
 * modes of the framebuffer from then on. What is here is the framebuffer driver's side of that in plain C: which
 * such timings are taken, the list of the ones installed, and what each is to the rest of the driver (one of the
 * monitor's modes, and a size).
 */
#define ARCXEFB_SCALED_BASE     0x80000000u     /* kIODisplayModeIDReservedBase */
#define ARCXEFB_SCALED_MAX      256u            /* (macOS 26.7.3 installs some fifteen sizes for each refresh rate of the
                                                   monitor's largest mode: 86 on a monitor with six rates) */

struct arcxefb_timing {             /* the fields of an IODetailedTimingInformationV2 this driver goes by */
    uint32_t id;                    /* the display mode number macOS gave it (0: none yet, a timing that is only asked about) */
    uint64_t clockHz;
    uint32_t hActive, hBlanking, vActive, vBlanking;
    uint32_t scaledWidth, scaledHeight;     /* the framebuffer's size; 0: the timing's own */
    uint32_t scalerFlags, hInset, vInset;   /* stretching, rotation, an inset picture: none of which is done */
};

struct arcxefb_scaled_mode {        /* one that is installed */
    uint32_t id;
    uint32_t index;                 /* the monitor's mode it is shown on, from 1 */
    uint32_t width, height;         /* the framebuffer's size */
};

struct arcxefb_scaled {
    struct arcxefb_scaled_mode m[ARCXEFB_SCALED_MAX];
    uint32_t n;
    uint32_t installs, refused;     /* lists taken; timings of them that were not (for the report) */
};

/* The monitor's mode (from 1) a timing is: the same active size and blanking, the clock within one part in 200
 * (macOS computes a timing's clock again from its own reading of the EDID). The first that is offered; 0: none. */
static inline uint32_t arcxefb_timing_index(const struct ArcXeFBDisplay *d, const struct arcxefb_timing *t)
{
    uint32_t i;

    for (i = 0; i < d->nmodes && i < ARCXE_DISPLAY_MAX_MODES; i++) {
        const struct ArcXeDisplayMode *m = &d->modes[i];
        const uint64_t hz = (uint64_t)m->clock * 1000u;

        if (!arcxefb_mode_offered(d, i) || m->width != t->hActive || m->height != t->vActive ||
            m->htotal - m->width != t->hBlanking || m->vtotal - m->height != t->vBlanking)
            continue;
        if (t->clockHz > hz + hz / 200 || t->clockHz + hz / 200 < hz)
            continue;
        return i + 1;
    }
    return 0;
}

/*
 * May a framebuffer of width x height be shown on the monitor's mode m by the pipe's scaler? NULL, or why not. The
 * rules are the core's (core/xe_display.c, xe_display_modeset and pipe_pixel_rate; the host tests hold the two to
 * the same answers): a size the scaler takes, shrunk by less than three each way, a shape not more than twelve
 * times the mode's or a twelfth of it, a framebuffer that fits the screen's memory, and a pixel rate the core clock
 * carries (a picture scaled down is read that much faster than the mode's clock). The picture keeps its shape: one
 * of another shape than the mode has black beside or above it.
 */
static inline const char *arcxefb_scaled_check(const struct ArcXeFBDisplay *d, const struct ArcXeDisplayMode *m,
                                               uint32_t width, uint32_t height)
{
    uint64_t rate = m->clock;
    uint32_t w = m->width, h = m->height;

    if (!d->scalerMaxWidth || !d->scalerMaxHeight || !d->scalerMaxRateKHz)
        return "ArcXe named no scaler";
    if (width == m->width && height == m->height)
        return "the mode's own size: not a scaled mode";
    if (width < 640 || height < 480 || width > d->scalerMaxWidth || height > d->scalerMaxHeight)
        return "a size the scaler does not take";
    if (width >= 3u * m->width || height >= 3u * m->height)
        return "shrunk by three or more";
    if ((uint64_t)width * m->height >= 12ull * height * m->width || (uint64_t)height * m->width >= 12ull * width * m->height)
        return "too far from the mode's shape";
    if ((uint64_t)arcxe_display_row_bytes(width) * height > d->screen.capacity)
        return "more than the screen's memory holds";
    /* the window the picture is fitted into, and how much faster than the mode's clock it is read */
    if ((uint64_t)width * m->height > (uint64_t)height * m->width)
        h = (uint32_t)((uint64_t)height * m->width / width) & ~1u;
    else if ((uint64_t)width * m->height < (uint64_t)height * m->width)
        w = (uint32_t)((uint64_t)width * m->height / height) & ~1u;
    if (!w || !h)
        return "too far from the mode's shape";
    if (width > w)
        rate = (rate * width + w - 1) / w;
    if (height > h)
        rate = (rate * height + h - 1) / h;
    if (rate > d->scalerMaxRateKHz)
        return "a pixel rate above what the card's display clock carries";
    return NULL;
}

/*
 * A timing macOS asks about, or hands over: is it one of the monitor's modes with a framebuffer the scaler fits to
 * it? NULL when it is (*index: the mode, from 1), else why not. A timing that is not scaled is not taken: the
 * monitor's own modes are this driver's list already.
 */
static inline const char *arcxefb_timing_check(const struct ArcXeFBDisplay *d, const struct arcxefb_timing *t, uint32_t *index)
{
    uint32_t i;

    if (!t->scaledWidth || !t->scaledHeight)
        return "not a scaled timing";
    if (t->scalerFlags || t->hInset || t->vInset)
        return "stretched, rotated or inset: the scaler keeps the picture's shape and fills the mode";
    i = arcxefb_timing_index(d, t);
    if (!i)
        return "not one of the monitor's modes";
    if (index)
        *index = i;
    return arcxefb_scaled_check(d, &d->modes[i - 1], t->scaledWidth, t->scaledHeight);
}

/* The list macOS hands over replaces the one before: the timings of it that are taken (with a number from
 * ARCXEFB_SCALED_BASE on, each number once) are the scaled modes from here. How many were taken. */
static inline uint32_t arcxefb_scaled_install(struct arcxefb_scaled *s, const struct ArcXeFBDisplay *d,
                                              const struct arcxefb_timing *t, uint32_t count)
{
    uint32_t i, j;

    s->n = 0;
    s->installs++;
    for (i = 0; i < count; i++) {
        uint32_t index = 0;
        int twice = 0;

        for (j = 0; j < s->n; j++)
            twice |= s->m[j].id == t[i].id;
        if (t[i].id < ARCXEFB_SCALED_BASE || twice || s->n == ARCXEFB_SCALED_MAX || !d || arcxefb_timing_check(d, &t[i], &index)) {
            s->refused++;
            continue;
        }
        s->m[s->n].id = t[i].id;
        s->m[s->n].index = index;
        s->m[s->n].width = t[i].scaledWidth;
        s->m[s->n].height = t[i].scaledHeight;
        s->n++;
    }
    return s->n;
}

/* The scaled mode of that number, or NULL. */
static inline const struct arcxefb_scaled_mode *arcxefb_scaled_by_id(const struct arcxefb_scaled *s, uint32_t id)
{
    uint32_t j;

    for (j = 0; id >= ARCXEFB_SCALED_BASE && j < s->n; j++)
        if (s->m[j].id == id)
            return &s->m[j];
    return NULL;
}

/* The largest framebuffer of the shape 16:9 the screen's memory and the scaler hold, for the property that tells
 * macOS what to ask for (IOFBScalerInfo's two numbers are sides, not an area): 5120 x 2880 where 64 MiB are there,
 * 3840 x 2160 with 32. */
static inline void arcxefb_scaler_most(const struct ArcXeFBDisplay *d, uint32_t *width, uint32_t *height)
{
    static const uint16_t sides[][2] = { { 5120, 2880 }, { 4096, 2304 }, { 3840, 2160 }, { 3200, 1800 }, { 2560, 1440 },
                                         { 1920, 1080 }, { 1280, 720 } };
    uint32_t k;

    *width = *height = 0;
    for (k = 0; k < sizeof(sides) / sizeof(sides[0]); k++) {
        if (sides[k][0] > d->scalerMaxWidth || sides[k][1] > d->scalerMaxHeight ||
            (uint64_t)arcxe_display_row_bytes(sides[k][0]) * sides[k][1] > d->screen.capacity)
            continue;
        *width = sides[k][0];
        *height = sides[k][1];
        return;
    }
}

/* Block `number` (from 1) of the EDID, 128 bytes to out: 1, or 0 when there is no such block. */
static inline int arcxefb_edid_block(const struct ArcXeFBDisplay *d, uint32_t number, uint8_t *out)
{
    if (!number || d->edidBytes > ARCXE_EDID_MAX || (uint64_t)number * 128 > d->edidBytes)
        return 0;
    memcpy(out, d->edid + (size_t)(number - 1) * 128, 128);
    return 1;
}

#endif
