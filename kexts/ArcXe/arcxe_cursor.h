/* SPDX-License-Identifier: MIT */
/*
 * The pointer, drawn by the driver (ArcXeFB 0.4.0, ArcXe 0.16.1). Plain C, no kernel headers: ArcXeFB.cpp and
 * ArcXe.cpp do with IOKit what this file decides, and the host tests (tests/host/test_cursor.h) run it on plain
 * memory.
 *
 * Why it exists. A framebuffer that says it has no hardware cursor gets IOFramebuffer's software one: the kernel
 * draws the pointer straight into the screen's memory, and CoreDisplay and SkyLight count on that ("the cursor is
 * in the framebuffer": they composite no pointer into their frames, unless a scaled mode forces them to). With the
 * display pipe every frame is copied over that same memory, so the pointer was painted over by each frame and came
 * back only with the next move: on the first physical display the pipe drove it was simply not there.
 *
 * What is done instead. ArcXeFB says it has a hardware cursor (kIOHardwareCursorAttribute), takes the image
 * (setCursorImage, through IOFramebuffer's convertCursorImage: 32 bits, straight alpha) and the position
 * (setCursorState), and composites the pointer onto the screen's memory itself, keeping what lies beneath. Whoever
 * else writes that memory with the driver's knowledge, the display pipe's copy of a frame, does it under the same
 * lock and through arcxe_cursor_row(): the rows the pointer is on are written with the pointer already on them and
 * the frame's own pixels are kept as "beneath". So a frame never shows without its pointer and a move never
 * restores stale pixels. Where something writes the screen without the driver's knowledge (CoreDisplay's software
 * compositor on a boot without the pipe), arcxe_cursor_validate() at each vertical blank finds the pixels that are
 * no longer what was drawn, takes them for the new "beneath" and draws the pointer on them again.
 *
 * It is a software cursor by the hardware cursor's interface. The card's own cursor plane (a register write per
 * move and no pixel copied) is programmed since ArcXe 0.22.0 (core/xe_display.c) and takes the pointer where
 * frames are shown from buffers this memory is no part of (config display-flip=1; arcxe_bridge.h, ARCXE_FN_CURSOR):
 * what is here then draws nothing, and draws again whenever the plane does not take the pointer.
 *
 * Pixels: the screen is XRGB8888 (a little-endian 32-bit word 0x00RRGGBB, the top byte ignored); an image pixel
 * is 0xAARRGGBB with straight (not premultiplied) alpha; alpha 0 with colour ffffff inverts what is beneath (the
 * "inverting" special encoding of IOHardwareCursorDescriptor), any other alpha 0 leaves it.
 */
#ifndef ARCXE_CURSOR_H
#define ARCXE_CURSOR_H

#include <stdint.h>
#include <string.h>

#define ARCXE_CURSOR_MAX        256u            /* kIOFBMaxCursorWidth: no larger image is ever offered */
#define ARCXE_CURSOR_INVERT     0x00ffffffu     /* the pixel value that inverts */

struct arcxe_cursor_screen {
    uint8_t *base;                  /* first row; NULL: there is no screen to draw on */
    uint32_t width, height, bytes_per_row;
};

struct arcxe_cursor {
    /* the image in force and where its top left corner is on the screen (which may be off it) */
    uint32_t w, h;
    int32_t x, y;
    int visible;                    /* wanted on the screen */
    /* what is composited on the screen now: the image above at (dx, dy), dw x dh; drawn 0: nothing */
    int drawn;
    int32_t dx, dy;
    uint32_t dw, dh;
    /* counters, for the registry */
    uint64_t paints, erases, rows, healed;
    uint32_t image[ARCXE_CURSOR_MAX * ARCXE_CURSOR_MAX];    /* rows of w */
    uint32_t under[ARCXE_CURSOR_MAX * ARCXE_CURSOR_MAX];    /* the screen beneath, rows of dw (valid where on screen) */
    uint32_t shown[ARCXE_CURSOR_MAX * ARCXE_CURSOR_MAX];    /* what was written there, rows of dw */
};

static inline int arcxe_cursor_screen_ok(const struct arcxe_cursor_screen *s)
{
    return s && s->base && s->width && s->height && s->width <= 16384 && s->height <= 16384 &&
           s->bytes_per_row >= (uint64_t)s->width * 4;
}

/* One pixel of the image over one of the screen. */
static inline uint32_t arcxe_cursor_px(uint32_t s, uint32_t d)
{
    const uint32_t a = s >> 24;
    uint32_t rb, g;

    if (a == 0xff)
        return s & 0x00ffffffu;
    if (!a)
        return (s & 0x00ffffffu) == ARCXE_CURSOR_INVERT ? (d ^ 0x00ffffffu) & 0x00ffffffu : d;
    /* (c * a + d * (255 - a)) / 255, rounded, for red and blue together and for green */
    rb = (s & 0x00ff00ffu) * a + (d & 0x00ff00ffu) * (255u - a) + 0x00800080u;
    rb = ((rb + ((rb >> 8) & 0x00ff00ffu)) >> 8) & 0x00ff00ffu;
    g = ((s >> 8) & 0xffu) * a + ((d >> 8) & 0xffu) * (255u - a) + 0x80u;
    g = ((g + (g >> 8)) >> 8) & 0xffu;
    return rb | (g << 8);
}

/*
 * The screen's memory is a card's, and on some machines it is uncached however it is mapped (an AMD processor
 * under OpenCore's "Fix PAT" kernel patches has no write-combining for a device's memory: the first physical
 * display this ran on). There every access is a bus cycle of its own: a store about 25 ns, a load about 2 us,
 * whatever its width. XNU's memcpy is "rep movsb", which on such memory moves a byte at a time: a frame of
 * 2560 x 1440 took 0.45 s. So the screen is written in the widest stores there are without the vector registers
 * (64 bits), read as seldom as can be and never a byte at a time, and never through memcpy. The stores go through
 * a volatile lvalue so that no compiler makes one memcpy, or vector stores, of the loop again.
 */
typedef uint64_t __attribute__((aligned(1), may_alias)) arcxe_u64u;
typedef uint32_t __attribute__((aligned(1), may_alias)) arcxe_u32u;

static inline uint32_t arcxe_cursor_rd(const uint8_t *p) { return *(const volatile arcxe_u32u *)p; }
static inline void arcxe_cursor_wr(uint8_t *p, uint32_t v) { *(volatile arcxe_u32u *)p = v; }

/* bytes (a multiple of 4) from plain memory to the screen's: 64-bit stores at addresses that are multiples of 8 */
static inline void arcxe_screen_copy(uint8_t *dst, const uint8_t *src, size_t bytes)
{
    if (bytes >= 4 && ((uintptr_t)dst & 4)) {
        *(volatile arcxe_u32u *)dst = *(const arcxe_u32u *)src;
        dst += 4; src += 4; bytes -= 4;
    }
    for (; bytes >= 8; dst += 8, src += 8, bytes -= 8)
        *(volatile arcxe_u64u *)dst = *(const arcxe_u64u *)src;
    if (bytes >= 4)
        *(volatile arcxe_u32u *)dst = *(const arcxe_u32u *)src;
}

/*
 * The part of the drawn rectangle that is on the screen: columns [*x0, *x1) and rows [*y0, *y1) in screen
 * coordinates. Returns 0 when nothing is drawn or none of it is on the screen.
 */
static inline int arcxe_cursor_clip(const struct arcxe_cursor *c, const struct arcxe_cursor_screen *s, int64_t *x0,
                                    int64_t *y0, int64_t *x1, int64_t *y1)
{
    if (!c->drawn || !c->dw || !c->dh || c->dw > ARCXE_CURSOR_MAX || c->dh > ARCXE_CURSOR_MAX)
        return 0;
    *x0 = c->dx < 0 ? 0 : c->dx;
    *y0 = c->dy < 0 ? 0 : c->dy;
    *x1 = (int64_t)c->dx + c->dw;
    *y1 = (int64_t)c->dy + c->dh;
    if (*x1 > (int64_t)s->width) *x1 = s->width;
    if (*y1 > (int64_t)s->height) *y1 = s->height;
    return *x0 < *x1 && *y0 < *y1;
}

/* Takes the pointer off the screen: what was beneath goes back. */
static inline void arcxe_cursor_erase(struct arcxe_cursor *c, const struct arcxe_cursor_screen *s)
{
    int64_t x0, y0, x1, y1, x, y;

    if (!c->drawn)
        return;
    if (arcxe_cursor_screen_ok(s) && arcxe_cursor_clip(c, s, &x0, &y0, &x1, &y1)) {
        for (y = y0; y < y1; y++) {
            const uint32_t *u = &c->under[(uint64_t)(y - c->dy) * c->dw + (uint64_t)(x0 - c->dx)];
            uint8_t *d = s->base + (uint64_t)y * s->bytes_per_row + (uint64_t)x0 * 4;

            for (x = x0; x < x1; x++, u++, d += 4)
                arcxe_cursor_wr(d, *u);
        }
    }
    c->drawn = 0;
    c->erases++;
}

/* Puts the image in force on the screen at its place, if it is wanted there. Nothing may be drawn when it is called. */
static inline void arcxe_cursor_paint(struct arcxe_cursor *c, const struct arcxe_cursor_screen *s)
{
    int64_t x0, y0, x1, y1, x, y;

    if (c->drawn || !c->visible || !c->w || !c->h || c->w > ARCXE_CURSOR_MAX || c->h > ARCXE_CURSOR_MAX ||
        !arcxe_cursor_screen_ok(s))
        return;
    c->dx = c->x; c->dy = c->y; c->dw = c->w; c->dh = c->h;
    c->drawn = 1;
    if (!arcxe_cursor_clip(c, s, &x0, &y0, &x1, &y1)) {
        c->drawn = 0;                               /* all of it is off the screen */
        return;
    }
    for (y = y0; y < y1; y++) {
        const uint64_t at = (uint64_t)(y - c->dy) * c->dw + (uint64_t)(x0 - c->dx);
        uint8_t *d = s->base + (uint64_t)y * s->bytes_per_row + (uint64_t)x0 * 4;

        for (x = x0; x < x1; x++, d += 4) {
            const uint64_t i = at + (uint64_t)(x - x0);
            const uint32_t u = arcxe_cursor_rd(d) & 0x00ffffffu, p = arcxe_cursor_px(c->image[i], u);

            c->under[i] = u;
            c->shown[i] = p;
            arcxe_cursor_wr(d, p);
        }
    }
    c->paints++;
}

/*
 * A new image, position or visibility: the old pointer off, the new one on. image NULL keeps the image in force;
 * otherwise it is w x h pixels in rows of w (w and h within ARCXE_CURSOR_MAX, or the pointer is taken off and
 * stays off until an image that fits comes).
 */
static inline void arcxe_cursor_set(struct arcxe_cursor *c, const struct arcxe_cursor_screen *s, const uint32_t *image,
                                    uint32_t w, uint32_t h, int32_t x, int32_t y, int visible)
{
    if (!image && c->drawn && c->dx == x && c->dy == y && visible)
        return;                                     /* where it is already */
    arcxe_cursor_erase(c, s);
    if (image) {
        if (!w || !h || w > ARCXE_CURSOR_MAX || h > ARCXE_CURSOR_MAX) {
            c->w = c->h = 0;
        } else {
            memcpy(c->image, image, (size_t)w * h * 4);
            c->w = w; c->h = h;
        }
    }
    c->x = x; c->y = y; c->visible = visible ? 1 : 0;
    arcxe_cursor_paint(c, s);
}

/*
 * For whoever writes a row of the screen with new content while the pointer may be on it: src holds the new
 * pixels of screen row y for columns [x0, x1), and dst is where column x0 of that row is on the screen. Writes the
 * whole of [x0, x1): the new pixels, with the pointer on them where it lies, and keeps the new pixels as what is
 * beneath. (dst == NULL only updates what is beneath: for a writer that has written the row itself.)
 */
static inline void arcxe_cursor_row(struct arcxe_cursor *c, const struct arcxe_cursor_screen *s, int64_t y, int64_t x0,
                                    int64_t x1, const uint8_t *src, uint8_t *dst)
{
    int64_t cx0, cy0, cx1, cy1, a, b, x;

    if (x0 >= x1)
        return;
    if (!c || !arcxe_cursor_clip(c, s, &cx0, &cy0, &cx1, &cy1) || y < cy0 || y >= cy1) {
        if (dst) arcxe_screen_copy(dst, src, (size_t)(x1 - x0) * 4);
        return;
    }
    a = cx0 > x0 ? cx0 : x0;
    b = cx1 < x1 ? cx1 : x1;
    if (a >= b) {
        if (dst) arcxe_screen_copy(dst, src, (size_t)(x1 - x0) * 4);
        return;
    }
    if (dst && a > x0)
        arcxe_screen_copy(dst, src, (size_t)(a - x0) * 4);
    for (x = a; x < b; x++) {
        const uint64_t i = (uint64_t)(y - c->dy) * c->dw + (uint64_t)(x - c->dx);
        const uint32_t u = *(const arcxe_u32u *)(src + (uint64_t)(x - x0) * 4) & 0x00ffffffu;   /* (plain memory) */
        const uint32_t p = arcxe_cursor_px(c->image[i], u);

        c->under[i] = u;
        c->shown[i] = p;
        if (dst) arcxe_cursor_wr(dst + (uint64_t)(x - x0) * 4, p);
    }
    if (dst && b < x1)
        arcxe_screen_copy(dst + (uint64_t)(b - x0) * 4, src + (uint64_t)(b - x0) * 4, (size_t)(x1 - b) * 4);
    c->rows++;
}

/*
 * Did somebody write over the pointer without telling? Every pixel of the drawn rectangle's rows [first, last)
 * (rows of the image, cut to what is on the screen; last 0: all of them) that is no longer what was written is
 * taken for new content beneath, and the pointer is drawn on it again. Returns how many pixels had changed.
 * Every pixel looked at is a load from the screen's memory: where that is slow (above), the caller looks at a row
 * a time and at all of them only once a row has shown a change (arcxe_cursor_watch).
 */
static inline uint32_t arcxe_cursor_validate_rows(struct arcxe_cursor *c, const struct arcxe_cursor_screen *s,
                                                  uint32_t first, uint32_t last)
{
    int64_t x0, y0, x1, y1, x, y;
    uint32_t changed = 0;

    if (!arcxe_cursor_screen_ok(s) || !arcxe_cursor_clip(c, s, &x0, &y0, &x1, &y1))
        return 0;
    if (last && (int64_t)c->dy + last < y1) y1 = (int64_t)c->dy + last;
    if ((int64_t)c->dy + first > y0) y0 = (int64_t)c->dy + first;
    for (y = y0; y < y1; y++) {
        const uint64_t at = (uint64_t)(y - c->dy) * c->dw + (uint64_t)(x0 - c->dx);
        uint8_t *d = s->base + (uint64_t)y * s->bytes_per_row + (uint64_t)x0 * 4;

        for (x = x0; x < x1; x++, d += 4) {
            const uint64_t i = at + (uint64_t)(x - x0);
            const uint32_t v = arcxe_cursor_rd(d) & 0x00ffffffu;

            if (v == c->shown[i])
                continue;
            c->under[i] = v;
            c->shown[i] = arcxe_cursor_px(c->image[i], v);
            if (c->shown[i] != v)
                arcxe_cursor_wr(d, c->shown[i]);
            changed++;
        }
    }
    c->healed += changed;
    return changed;
}

static inline uint32_t arcxe_cursor_validate(struct arcxe_cursor *c, const struct arcxe_cursor_screen *s)
{
    return arcxe_cursor_validate_rows(c, s, 0, 0);
}

/*
 * The watch, a step at each vertical blank: one row of the pointer, the next each time (*row is the caller's,
 * kept between calls), and the whole pointer at once when that row had been written over. Returns how many
 * pixels were put back.
 */
static inline uint32_t arcxe_cursor_watch(struct arcxe_cursor *c, const struct arcxe_cursor_screen *s, uint32_t *row)
{
    uint32_t changed;

    if (!c->drawn || !c->dh)
        return 0;
    if (*row >= c->dh)
        *row = 0;
    changed = arcxe_cursor_validate_rows(c, s, *row, *row + 1);
    (*row)++;
    if (changed)
        changed += arcxe_cursor_validate(c, s);
    return changed;
}

#endif
