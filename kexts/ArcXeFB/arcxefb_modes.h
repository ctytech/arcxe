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
        return head ? "not the second head's monitor" : "not the first head's monitor";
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

static inline const char *arcxefb_display_check_second(const struct ArcXeFBDisplay *d, uint64_t physical, uint64_t capacity)
{
    return arcxefb_display_check_place(d, 1, physical, capacity);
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

/* Block `number` (from 1) of the EDID, 128 bytes to out: 1, or 0 when there is no such block. */
static inline int arcxefb_edid_block(const struct ArcXeFBDisplay *d, uint32_t number, uint8_t *out)
{
    if (!number || d->edidBytes > ARCXE_EDID_MAX || (uint64_t)number * 128 > d->edidBytes)
        return 0;
    memcpy(out, d->edid + (size_t)(number - 1) * 128, 128);
    return 1;
}

#endif
