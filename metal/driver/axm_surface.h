/* SPDX-License-Identifier: MIT */
/*
 * ArcXe's Metal driver: a texture on an IOSurface whose own pages are given to the card (plain C, run by the host
 * tests).
 *
 * A CAMetalLayer makes an IOSurface for each drawable and asks the device for a texture on it
 * (newTextureWithDescriptor:iosurface:plane:); WindowServer is handed the surface, not the texture, and reads the
 * surface's memory. The texture keeps an image of its own on the card. The surface's pages are given to the card
 * as a buffer (the kext pins them: a Vulkan buffer on memory of the process), and a command buffer that wrote the
 * texture ends with a copy, run by the card, of the image into those pages. What is decided here: whether a
 * surface's memory can be given that way, and where in the buffer the copy goes.
 *
 * The card's copy between an image and a buffer takes the buffer's rows as a number of pixels and the place of
 * the first pixel as bytes, so: the rows must be whole pixels long, the plane must begin at a whole pixel, and
 * everything the copy touches must lie inside the pages that were given.
 */
#ifndef AXM_SURFACE_H
#define AXM_SURFACE_H

#include <stdbool.h>
#include <stdint.h>

struct axm_surface_place {
    uint64_t offset;        /* of the plane's first pixel in the buffer that is the surface's memory, in bytes */
    uint32_t row_pixels;    /* a row of the plane, in pixels (the copy's row length) */
    uint64_t bytes;         /* the buffer: the surface's whole memory */
};

/* How many bytes of the plane a picture of width x height pixels reaches into: every row but the last whole, the
 * last one only as far as its last pixel. 0 if that does not fit a 64-bit number. */
static inline uint64_t axm_surface_extent(uint64_t row_bytes, uint32_t width, uint32_t height, uint32_t pixel_bytes)
{
    const uint64_t last = (uint64_t)width * pixel_bytes;

    if (!width || !height || !pixel_bytes || !row_bytes)
        return 0;
    if ((uint64_t)(height - 1) > (UINT64_MAX - last) / row_bytes)
        return 0;
    return (uint64_t)(height - 1) * row_bytes + last;
}

/*
 * Can the surface's memory be given to the card, and where does a texture's picture lie in it?
 *   base, size        the surface's whole memory as it is mapped in this process
 *   mapped            how many bytes from base on are known to be mapped in this process, readable and writable
 *                     (the caller asks the kernel); 0 if that is not known
 *   plane             where the texture's plane begins (base itself for a surface of one plane)
 *   row_bytes         a row of that plane
 *   width, height     the texture, in pixels
 *   pixel_bytes       bytes of a pixel of the texture's format
 *   page              what the card's driver wants a program's memory aligned to (0: it takes none)
 * NULL and *out filled in, or why not (the texture is then kept in step through the CPU, as before).
 *
 * The card is given whole pages. A layer's surfaces are whole pages; a surface made with a plain IOSurfaceCreate,
 * and every pixel buffer of CoreVideo's, ends in the middle of its last page. Memory is mapped by the page, so
 * the rest of that page is the surface's mapping too, and the card is given it with the rest if the kernel says
 * the mapping reaches that far (mapped): nothing is copied beyond the surface's own bytes either way.
 */
static inline const char *axm_surface_plan(uint64_t base, uint64_t size, uint64_t mapped, uint64_t plane, uint64_t row_bytes,
                                           uint32_t width, uint32_t height, uint32_t pixel_bytes, uint64_t page,
                                           struct axm_surface_place *out)
{
    const uint64_t extent = axm_surface_extent(row_bytes, width, height, pixel_bytes);
    uint64_t whole = size;

    out->offset = 0;
    out->row_pixels = 0;
    out->bytes = 0;
    if (!page || (page & (page - 1)))
        return "the card's driver takes no memory of a program";
    if (!base || !size)
        return "the surface has no memory in this process";
    if (base & (page - 1))
        return "the surface's memory does not begin on a page";
    if (size > UINT64_MAX - base)
        return "the surface's memory wraps around";
    if (size & (page - 1)) {
        /* the pages it lies in, if all of them are mapped */
        if (size > UINT64_MAX - (page - 1))
            return "the surface's memory wraps around";
        whole = (size + page - 1) & ~(page - 1);
        if (whole > UINT64_MAX - base)
            return "the surface's memory wraps around";
        if (mapped < whole)
            return "the surface's memory does not end on a page, and its last page is not known to be mapped";
    }
    if (!extent)
        return "a texture or a row of nothing";
    if (row_bytes % pixel_bytes || row_bytes / pixel_bytes > UINT32_MAX)
        return "the surface's rows are not whole pixels";
    if (row_bytes < (uint64_t)width * pixel_bytes)
        return "the surface's rows are shorter than the texture's";
    if (plane < base || plane - base >= size)
        return "the plane is not in the surface's memory";
    /* (the place of a copy's first pixel must be whole pixels, and whole words, into the buffer) */
    if ((plane - base) % pixel_bytes || ((plane - base) & 3))
        return "the plane does not begin at a whole pixel of the surface's memory";
    if (extent > size - (plane - base))
        return "the texture reaches beyond the surface's memory";
    out->offset = plane - base;
    out->row_pixels = (uint32_t)(row_bytes / pixel_bytes);
    out->bytes = whole;
    return NULL;
}

/*
 * Must a texture on a surface be brought in step with the surface before a command reads it? A surface has a
 * seed, a number that the system moves on whenever the surface is locked for writing, and that this driver moves
 * on itself when the card has written the surface's pages. The texture remembers the seed the surface had when
 * its image last took the surface's contents.
 *   known, have       that seed, if the texture has one that still holds
 *   now               the surface's seed now
 *   trust             whether seeds are gone by at all (ARCXE_METAL_SURFACE_SEED=0 in the environment: no)
 * A surface that has not changed is not copied to the card again: on a desktop most windows have not.
 */
static inline bool axm_surface_in_needed(bool known, uint32_t have, uint32_t now, bool trust)
{
    return !trust || !known || have != now;
}

/*
 * When a command buffer that presents a drawable tells the drawable: only if it completed. A command buffer that
 * failed (a lost device, a batch the card did not take) has not put its frame into the surface, and what the
 * surface holds is not shown. Metal's own command buffer does the same when it is scheduled ("unless it has an
 * error"); this driver has to wait for the end, because the frame is in the surface only then.
 */
enum { AXM_PRESENT_NOW = 0, AXM_PRESENT_AT_TIME, AXM_PRESENT_AFTER_DURATION };
static inline bool axm_present_goes(bool completed, bool has_error)
{
    return completed && !has_error;
}

#endif
