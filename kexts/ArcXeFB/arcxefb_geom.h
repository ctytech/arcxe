/* SPDX-License-Identifier: MIT */
/*
 * ArcXeFB's decisions, in plain C with no kernel headers so tests/host/test_core.c runs the same code:
 *   1. is the picture the firmware left a plain 32-bit raster of a sane size (arcxefb_check_console);
 *   2. where is it, and does the display engine agree (arcxefb_check_engine).
 *
 * The framebuffer's physical address is the boot console's own, when XNU marks it physical. XNU keeps flags in
 * PE_Video.v_baseAddr's two low bits and sets bit 0 for a physical address; at the instant ArcXeFB probes (before
 * IONDRVFramebuffer, whose probe score is lower, would map it) the A750's console base is 0x2000000001, i.e. the
 * card's BAR 2 base with that flag. ArcXeFB takes it only when the flag is set and the whole picture lies inside
 * one of the card's memory BARs. (Later, once the firmware framebuffer has been mapped, PE_Video reports a kernel
 * VIRTUAL address instead, 0xffffffee...; ArcXe's own boot-pipe read sees that later address and gets the physical
 * one from the display engine instead. ArcXeFB runs early enough to use the console's physical address directly,
 * which also means it need not wait for ArcXe's ~20 s settle and bring-up, and so does not hold up ArcXe's own
 * start on the same PCI device.)
 *
 * When ArcXe has read the display engine, arcxefb_check_engine cross-checks the plane against the console: linear
 * XRGB8888, the console's size and stride, and the same physical address. At boot ArcXe is rarely ready in time,
 * so that is a confirmation when it is available, not a requirement. A "no" from the console check, or a
 * disagreement from the engine when it did answer, keeps ArcXeFB from starting and Apple's firmware framebuffer
 * (IONDRVFramebuffer) keeps the screen.
 *
 * A console on another display adapter (0.3.0, boot-arg arcxefb=2). In a virtual machine the card is passed through
 * without its firmware having lit a display, and the boot console is the emulated adapter's (seen: QEMU's VMware
 * SVGA adapter, console base 0x80000001, inside that adapter's BAR 1). The console is then not inside the card's
 * BARs at all. With arcxefb=2, and only then, a console that lies wholly inside one memory BAR of another display
 * adapter is taken as well (arcxefb_check_console_on, geom.foreign = 1): the same plain raster, published by this
 * framebuffer on the card, while ArcXeFB's holder keeps Apple's firmware framebuffer off that adapter so that one
 * framebuffer, not two, owns the picture. The display engine has no part in such a picture, so there is no engine
 * confirmation for it.
 */
#ifndef ARCXEFB_GEOM_H
#define ARCXEFB_GEOM_H

#include <stdint.h>
#include "arcxe_bridge.h"

enum arcxefb_verdict {
    ARCXEFB_OK = 0,
    ARCXEFB_NO_CONSOLE,     /* no dimension */
    ARCXEFB_NOT_32BPP,      /* the only pixel layout this driver publishes is 8:8:8 in 32 bits */
    ARCXEFB_BAD_PITCH,      /* row length below width * 4 or not a multiple of 4 */
    ARCXEFB_BAD_SIZE,       /* a dimension over 16384 or more than 1 GiB in all */
    ARCXEFB_CONSOLE_VIRTUAL,/* the console's base is not marked physical (bit 0): its location cannot be trusted */
    ARCXEFB_OUTSIDE_BARS,   /* the console's physical address is not wholly inside one memory BAR of this card
                             * (nor, where another adapter's were given and allowed, inside one of those) */
    ARCXEFB_ENGINE_FORMAT,  /* the plane on screen is tiled or not XRGB8888: its memory is not a plain raster */
    ARCXEFB_ENGINE_SIZE,    /* the plane's size or stride is not the console's */
    ARCXEFB_ENGINE_ADDRESS  /* the plane does not scan out of the console's address inside BAR 2 */
};

static inline const char *arcxefb_verdict_text(int v)
{
    switch (v) {
    case ARCXEFB_OK:             return "ok";
    case ARCXEFB_NO_CONSOLE:     return "the firmware left no framebuffer";
    case ARCXEFB_NOT_32BPP:      return "the firmware framebuffer is not 32 bits per pixel";
    case ARCXEFB_BAD_PITCH:      return "the firmware framebuffer's row length is below width * 4 or not a multiple of 4";
    case ARCXEFB_BAD_SIZE:       return "the firmware framebuffer's size is out of range";
    case ARCXEFB_CONSOLE_VIRTUAL:return "the boot console's address is not marked physical";
    case ARCXEFB_OUTSIDE_BARS:   return "the firmware framebuffer is not inside a memory BAR of this card (or, with arcxefb=2, of the adapter given)";
    case ARCXEFB_ENGINE_FORMAT:  return "the plane on screen is tiled or not XRGB8888";
    case ARCXEFB_ENGINE_SIZE:    return "the plane on screen has another size or stride than the firmware framebuffer";
    case ARCXEFB_ENGINE_ADDRESS: return "the plane on screen does not scan out of the firmware framebuffer's address";
    default:                     return "?";
    }
}

struct arcxefb_bar { uint64_t phys, len; };

struct arcxefb_geom {
    uint64_t phys;          /* CPU physical address of the first pixel, from the display engine */
    uint64_t bytes;         /* rowBytes * height */
    uint32_t width, height, rowBytes;
    unsigned int bar;       /* index into the bars[] the engine's address was found in */
    int resolved;           /* phys/bar are set (arcxefb_check_engine succeeded) */
    int foreign;            /* the console is another display adapter's, not the card's (arcxefb_check_console_on) */
};

/*
 * Which of the BARs holds [phys, phys + bytes) wholly: its index, or -1. Compared as offsets, so that neither
 * start + len nor phys + bytes is ever formed. Also what ArcXe asks before it maps a console ArcXeFB reported.
 */
static inline int arcxefb_range_in_bars(uint64_t phys, uint64_t bytes, const struct arcxefb_bar *bars,
                                        unsigned int nbars)
{
    unsigned int i;

    if (!bytes)
        return -1;
    for (i = 0; i < nbars; i++) {
        const uint64_t start = bars[i].phys, len = bars[i].len;

        if (!len || phys < start || phys - start >= len || bytes > len - (phys - start))
            continue;
        return (int)i;
    }
    return -1;
}

/*
 * The boot console as the platform expert reports it (PE_Video). base is v_baseAddr with XNU's two flag bits:
 * bit 0 set marks a physical address, which this takes (cleared of the two bits) as the framebuffer's location,
 * and requires to lie wholly inside one of the card's memory BARs. A base that is not marked physical is refused
 * (ARCXEFB_CONSOLE_VIRTUAL): ArcXeFB does not guess a location. Fills width/height/rowBytes/bytes, and on success
 * phys/bar, with resolved = 1.
 */
static inline int arcxefb_check_console(uint64_t base, uint64_t width, uint64_t height, uint64_t rowBytes,
                                        uint64_t depth, const struct arcxefb_bar *bars, unsigned int nbars,
                                        struct arcxefb_geom *out)
{
    uint64_t bytes, phys;
    int i;

    out->phys = 0;
    out->bar = 0;
    out->resolved = 0;
    out->foreign = 0;
    if (!width || !height)
        return ARCXEFB_NO_CONSOLE;
    if (depth != 32)
        return ARCXEFB_NOT_32BPP;
    if (width > 16384 || height > 16384 || rowBytes > (1ull << 30))
        return ARCXEFB_BAD_SIZE;
    if (rowBytes < width * 4 || (rowBytes & 3))
        return ARCXEFB_BAD_PITCH;
    bytes = rowBytes * height;              /* at most 2^30 * 2^14: cannot wrap */
    if (bytes > (1ull << 30))
        return ARCXEFB_BAD_SIZE;
    out->width = (uint32_t)width;
    out->height = (uint32_t)height;
    out->rowBytes = (uint32_t)rowBytes;
    out->bytes = bytes;
    if (!(base & 1))
        return ARCXEFB_CONSOLE_VIRTUAL;
    phys = base & ~3ull;
    i = arcxefb_range_in_bars(phys, bytes, bars, nbars);
    if (i < 0)
        return ARCXEFB_OUTSIDE_BARS;
    out->phys = phys;
    out->bar = (unsigned int)i;
    out->resolved = 1;
    return ARCXEFB_OK;
}

/*
 * The same, for a machine whose boot console may be another display adapter's (arcxefb=2): the card's BARs first;
 * only if the console is a sound raster that lies outside all of them, and other_allowed, the other adapter's.
 * A console found there is marked foreign, and its bar is an index into other[]. Every other verdict is the
 * card's own: a console that is unsound, or not marked physical, is no better on another adapter.
 */
static inline int arcxefb_check_console_on(uint64_t base, uint64_t width, uint64_t height, uint64_t rowBytes,
                                           uint64_t depth, const struct arcxefb_bar *card, unsigned int ncard,
                                           const struct arcxefb_bar *other, unsigned int nother, int other_allowed,
                                           struct arcxefb_geom *out)
{
    int v = arcxefb_check_console(base, width, height, rowBytes, depth, card, ncard, out);

    if (v != ARCXEFB_OUTSIDE_BARS || !other_allowed || !other || !nother)
        return v;
    v = arcxefb_check_console(base, width, height, rowBytes, depth, other, nother, out);
    if (v == ARCXEFB_OK)
        out->foreign = 1;
    return v;
}

/*
 * pipe is what ArcXe read from the display engine for the pipe the firmware lit, when ArcXe was ready to answer.
 * A confirmation of the console check, not a substitute: the plane must be a linear XRGB8888 primary of the
 * console's size and stride, scanning out of the same physical address the console gave (pipe->phys, which ArcXe
 * set to BAR 2's base plus the plane's offset in video memory). g must already be resolved from the console.
 */
static inline int arcxefb_check_engine(const struct arcxefb_geom *g, const struct ArcXePipeInfo *pipe)
{
    if (!pipe->linear || !pipe->xrgb8888)
        return ARCXEFB_ENGINE_FORMAT;
    if (pipe->planeWidth != g->width || pipe->planeHeight != g->height || pipe->strideBytes != g->rowBytes)
        return ARCXEFB_ENGINE_SIZE;
    if (!pipe->phys || pipe->phys != g->phys)
        return ARCXEFB_ENGINE_ADDRESS;
    return ARCXEFB_OK;
}

#endif
