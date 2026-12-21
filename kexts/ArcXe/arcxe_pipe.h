/* SPDX-License-Identifier: MIT */
/*
 * The display pipe ("the middle route", docs/HOW-IT-WORKS.md section 9). Plain C, no kernel headers: ArcXe.cpp
 * does with IOKit what this file decides, and the host model (tests/host/mock_os.c) does the same with a registry,
 * surfaces and a message port of its own.
 *
 * What a display pipe is to macOS 26.6.1's presentation code (IOPresentment and CoreDisplay inside WindowServer;
 * read from that system's binaries, nothing of them is here):
 *
 *   an AGDC object    a service whose class is a subclass of Apple's AppleGraphicsDeviceControl. It is asked
 *                     "attributes": a number, bytes in, bytes out. Four matter: 1 (who it is), 0x980 (its
 *                     framebuffers), 0x921 (the end point: the mode's size and timing), 0x711 (what its pipeline
 *                     can do, sixteen kinds, of which only "planes" must be there).
 *   a pipe client     IOServiceOpen type 4 on a service of class IOAccelerator, speaking selectors 0 (which
 *                     pipe; an ID back), 2 (capabilities as serialized text), 3 (where completions go), 4 (a
 *                     transaction begins), 8 (it ends: a block of 0x118 bytes naming an IOSurface by its ID,
 *                     with a source, a destination and a dirty rectangle, a time and a token), 9 (wait for a
 *                     transaction), and for every transaction that carried a token one message back.
 *
 * What this pipe does with a transaction: it copies the named surface into memory. For the client of the
 * session of arcxe_boot.h (below) that memory is the screen, the memory the client's head shows, which ArcXe.cpp
 * maps (ARCXE_PIPE_DESTINATION_FB, that client's destination from its open on). Any other client names a second
 * surface (ARCXE_PIPE_SEL_DESTINATION, a selector of the project's own).
 *
 * With config display-flip=1 a transaction whose destination is the screen need not be copied at all: where the
 * Metal driver has told the kext which of the card's buffers holds a surface's frame ("scanouts", below), the pipe
 * has the display engine show that buffer itself and answers the transaction when the vertical blank has taken it.
 *
 * Who gets a pipe. Each way is off unless /Library/ArcXe/config asks for it:
 *   - the process the session of arcxe_boot.h belongs to: at boot, WindowServer (pipe-at-boot=1 with
 *     metal-at-boot=1 and windowserver-at-boot=1, for one boot, or desktop=1, for every boot); or, in the session's
 *     rehearsal after a bring-up by hand with metal=1, pipe=1 and boot-rehearsal=1, the test program
 *     arcxe-rehearse. The session makes the AGDC object, and the accelerator answers type 4 only to that process
 *     (ArcXe.cpp, pipeMayOpen);
 *   - otherwise, with pipe=1, a test program: the AGDC object exists only on request, for a time (sysctl
 *     debug.arcxe_agdc=<seconds>), after a bring-up asked for by hand whose config said pipe=1 and that ended
 *     serving, and it goes with the next bring-up. The rule is the accelerator service's (arcxe_metal.h), kept in
 *     a second struct arcxe_metal. The accelerator answers type 4 only while that permission holds, and only to
 *     root (arcxe_pipe_may_open).
 */
#ifndef ARCXE_PIPE_H
#define ARCXE_PIPE_H

#include <stdint.h>
#include <string.h>

#include "arcxe_cursor.h"

/* IOKit's return codes, as numbers (this file sees no kernel header). */
#define ARCXE_KIO_OK            0u
#define ARCXE_KIO_ERROR         0xe00002bcu     /* kIOReturnError */
#define ARCXE_KIO_NO_MEMORY     0xe00002bdu
#define ARCXE_KIO_NO_DEVICE     0xe00002c0u
#define ARCXE_KIO_NOT_PRIVILEGED 0xe00002c1u
#define ARCXE_KIO_BAD_ARGUMENT  0xe00002c2u
#define ARCXE_KIO_EXCLUSIVE     0xe00002c5u     /* kIOReturnExclusiveAccess */
#define ARCXE_KIO_UNSUPPORTED   0xe00002c7u
#define ARCXE_KIO_BUSY          0xe00002d5u
#define ARCXE_KIO_TIMEOUT       0xe00002d6u
#define ARCXE_KIO_NOT_READY     0xe00002d8u
#define ARCXE_KIO_NOT_PERMITTED 0xe00002e2u
#define ARCXE_KIO_NOT_FOUND     0xe00002f0u

static inline uint32_t arcxe_rd32(const void *p, size_t off) { uint32_t v; memcpy(&v, (const uint8_t *)p + off, 4); return v; }
static inline uint64_t arcxe_rd64(const void *p, size_t off) { uint64_t v; memcpy(&v, (const uint8_t *)p + off, 8); return v; }
static inline void arcxe_wr32(void *p, size_t off, uint32_t v) { memcpy((uint8_t *)p + off, &v, 4); }
static inline void arcxe_wr64(void *p, size_t off, uint64_t v) { memcpy((uint8_t *)p + off, &v, 8); }

/* ---------------------------------------------------------------------------------------------------------------
 * The AGDC object's answers.
 *
 * The layouts are those of the answers Apple's own smallest object of the class gives (the control object of
 * the GPU of a Mac in a virtual machine), field for field, with this card's values; where a field's meaning is
 * not known its value is that object's, and the comment says so.
 * ------------------------------------------------------------------------------------------------------------- */

#define ARCXE_AGDC_ATTR_VENDOR      0x1u
#define ARCXE_AGDC_ATTR_INIT        0x3u        /* the GPU wrangler's start signal: four bytes of flags */
#define ARCXE_AGDC_ATTR_PIPELINE    0x711u
#define ARCXE_AGDC_ATTR_ENDPOINT    0x921u
#define ARCXE_AGDC_ATTR_FBS         0x980u

#define ARCXE_AGDC_VENDOR_BYTES     0x2cu
#define ARCXE_AGDC_FBS_BYTES        0xdcu
#define ARCXE_AGDC_ENDPOINT_BYTES   0xb0u
#define ARCXE_AGDC_PIPELINE_BYTES   0x196cu
#define ARCXE_AGDC_PLANE_BYTES      0x32cu      /* one entry of kind "plane" */
#define ARCXE_AGDC_KIND_PLANE       0x10u
#define ARCXE_AGDC_CLASS_GPU        2u          /* the word at +0x28 of attribute 1: 1 and 2 are GPUs to user space */
#define ARCXE_AGDC_FORMAT_BGRA      0x10000u    /* a plane record's format bit that user space takes for BGRA */
#define ARCXE_AGDC_NAME             "ArcXe"

#define ARCXE_AGDC_EXTRA_FBS        3u          /* framebuffers beside the first: a second, third and fourth monitor's */

struct arcxe_agdc {
    uint32_t vendor, device;        /* the card's PCI IDs */
    uint32_t width, height;         /* the first framebuffer's mode: what the firmware set, or what was set since */
    /* The card's PCI device and its framebuffer as the class's kernel side wants them in attribute 0x980:
     * pointers to the registry entries themselves (Apple's base class turns them into registry IDs before the
     * answer leaves the kernel). The model puts tokens here. 0: there is no framebuffer, and the object is not made. */
    uint64_t pci_object, fb_object;
    /* Further framebuffers (a second, third and fourth monitor's: ArcXeFB's heads 1 to 3), each 0 where there is none,
     * and none after one that is 0. extra[0] is the second entry of attribute 0x980's list, and so framebuffer 1 to
     * the two attributes that are asked for a framebuffer by its place in that list (0x921, 0x711) and pipe 1 to
     * the pipe's clients (arcxe_pipe_set_index); extra[1] the third, framebuffer 2 and pipe 2; extra[2] the fourth.
     * The mode of each:
     * what its monitor is lit at, and until it is lit the first framebuffer's (an end point must have a size). */
    struct {
        uint64_t object;
        uint32_t width, height;
    } extra[ARCXE_AGDC_EXTRA_FBS];
    /* what was asked, for the record */
    uint32_t asked_vendor, asked_fbs, asked_endpoint, asked_planes, asked_other_kinds, asked_init, asked_unknown;
    uint32_t last_unknown;          /* the last attribute that is not one of the four */
    uint32_t bad_sizes;
};

static inline void arcxe_agdc_init(struct arcxe_agdc *a, uint32_t vendor, uint32_t device, uint32_t width, uint32_t height,
                                   uint64_t pci_object, uint64_t fb_object)
{
    memset(a, 0, sizeof(*a));
    a->vendor = vendor;
    a->device = device;
    a->width = width;
    a->height = height;
    a->pci_object = pci_object;
    a->fb_object = fb_object;
}

/* A further framebuffer beside the first, at place `fb` of the list (1 to 3; see struct arcxe_agdc). */
static inline void arcxe_agdc_extra(struct arcxe_agdc *a, uint32_t fb, uint64_t object, uint32_t width, uint32_t height)
{
    if (fb < 1 || fb > ARCXE_AGDC_EXTRA_FBS)
        return;
    a->extra[fb - 1].object = object;
    a->extra[fb - 1].width = width;
    a->extra[fb - 1].height = height;
}

/* How many framebuffers the object has (the first, and the further ones up to the first gap), and the mode of each
 * by its place in attribute 0x980's list. */
static inline uint32_t arcxe_agdc_fbs(const struct arcxe_agdc *a)
{
    uint32_t n = 1;

    while (n - 1 < ARCXE_AGDC_EXTRA_FBS && a->extra[n - 1].object)
        n++;
    return n;
}
static inline uint32_t arcxe_agdc_fb_width(const struct arcxe_agdc *a, uint32_t fb)
{
    return fb >= 1 && fb < arcxe_agdc_fbs(a) && a->extra[fb - 1].width ? a->extra[fb - 1].width : a->width;
}
static inline uint32_t arcxe_agdc_fb_height(const struct arcxe_agdc *a, uint32_t fb)
{
    return fb >= 1 && fb < arcxe_agdc_fbs(a) && a->extra[fb - 1].height ? a->extra[fb - 1].height : a->height;
}

/* May the object be made at all: a card, a framebuffer, a mode that is one. */
static inline int arcxe_agdc_valid(const struct arcxe_agdc *a)
{
    return a->vendor == 0x8086 && a->pci_object && a->fb_object && a->width >= 640 && a->height >= 480 &&
           a->width <= 16384 && a->height <= 16384;
}

/*
 * One attribute. in/in_size: what the caller sends (may be NULL/0); out and *out_size: where the answer goes
 * and how large the caller says it is (may be NULL). Returns an IOKit return code. Anything but the four is
 * "unsupported", which is what the class's callers take for "this object has no such thing".
 */
static inline uint32_t arcxe_agdc_attribute(struct arcxe_agdc *a, uint32_t attr, const void *in, size_t in_size, void *out,
                                            const size_t *out_size)
{
    const size_t out_bytes = out && out_size ? *out_size : 0;

    switch (attr) {
    case ARCXE_AGDC_ATTR_VENDOR:
        a->asked_vendor++;
        if (out_bytes != ARCXE_AGDC_VENDOR_BYTES) {
            a->bad_sizes++;
            return ARCXE_KIO_UNSUPPORTED;
        }
        memset(out, 0, ARCXE_AGDC_VENDOR_BYTES);
        arcxe_wr32(out, 0x00, 0x10000);                         /* (the virtual GPU's value; a version) */
        memcpy((uint8_t *)out + 0x04, ARCXE_AGDC_NAME, sizeof(ARCXE_AGDC_NAME));    /* a name, 32 bytes at most */
        arcxe_wr32(out, 0x24, (a->device << 16) | (a->vendor & 0xffff));            /* low half: the PCI vendor */
        arcxe_wr32(out, 0x28, ARCXE_AGDC_CLASS_GPU);
        return ARCXE_KIO_OK;

    case ARCXE_AGDC_ATTR_FBS:
        a->asked_fbs++;
        if (out_bytes != ARCXE_AGDC_FBS_BYTES) {
            a->bad_sizes++;
            return ARCXE_KIO_UNSUPPORTED;
        }
        memset(out, 0, ARCXE_AGDC_FBS_BYTES);
        {
            /* four masks with one bit for each framebuffer, from bit 1 up; five counts; the device; the
             * framebuffers. (With two framebuffers every count is 2, as with one every count is 1: Apple's
             * smallest object has one, and what each of the five counts apart was not decoded. Three: 3. Four: 4.) */
            const uint32_t n = arcxe_agdc_fbs(a);
            const uint64_t mask = ((1ull << (n + 1)) - 1) & ~1ull;
            uint32_t i;

            arcxe_wr64(out, 0x00, mask);
            arcxe_wr64(out, 0x08, mask);
            arcxe_wr64(out, 0x10, mask);
            arcxe_wr64(out, 0x18, mask);
            arcxe_wr32(out, 0x20, n);
            arcxe_wr32(out, 0x24, n);
            arcxe_wr32(out, 0x28, n);
            arcxe_wr32(out, 0x2c, n);
            arcxe_wr32(out, 0x30, n);                           /* how many of the entries from +0x3c count */
            arcxe_wr64(out, 0x34, a->pci_object);
            arcxe_wr64(out, 0x3c, a->fb_object);
            for (i = 1; i < n; i++)
                arcxe_wr64(out, 0x3c + 8 * i, a->extra[i - 1].object);
        }
        return ARCXE_KIO_OK;

    case ARCXE_AGDC_ATTR_ENDPOINT: {
        /* which framebuffer, by its place in attribute 0x980's list: the first word that comes in (none: the first) */
        const uint32_t fb = in && in_size >= 4 ? arcxe_rd32(in, 0) : 0;
        uint32_t width, height;

        a->asked_endpoint++;
        if (out_bytes != ARCXE_AGDC_ENDPOINT_BYTES || fb >= arcxe_agdc_fbs(a)) {
            a->bad_sizes++;
            return ARCXE_KIO_UNSUPPORTED;
        }
        width = arcxe_agdc_fb_width(a, fb);
        height = arcxe_agdc_fb_height(a, fb);
        memset(out, 0, ARCXE_AGDC_ENDPOINT_BYTES);
        arcxe_wr64(out, 0x08, 1);                               /* (the virtual GPU's value; bit 0 makes user space ask
                                                                 * for link capabilities, which this object has not) */
        arcxe_wr32(out, 0x1c, width);
        arcxe_wr32(out, 0x20, height);
        /* +0x2c: the pixel clock. 0: not known (the firmware's mode has no timing); user space then takes 60 Hz */
        arcxe_wr32(out, 0x44, width);                           /* active pixels of a line: the end point's width */
        arcxe_wr32(out, 0x54, height);                          /* active lines: its height. The blanking beside each: 0 */
        arcxe_wr64(out, 0x84, 1);                               /* (the virtual GPU's value) */
        return ARCXE_KIO_OK;
    }

    case ARCXE_AGDC_ATTR_PIPELINE: {
        uint32_t kind, fb, width, height;

        if (!in || in_size != ARCXE_AGDC_PIPELINE_BYTES || out_bytes != ARCXE_AGDC_PIPELINE_BYTES) {
            a->bad_sizes++;
            return ARCXE_KIO_UNSUPPORTED;
        }
        kind = arcxe_rd32(in, 4);
        fb = arcxe_rd32(in, 0);
        if (fb >= arcxe_agdc_fbs(a)) {                          /* which framebuffer: one this object has */
            a->bad_sizes++;
            return ARCXE_KIO_BAD_ARGUMENT;
        }
        width = arcxe_agdc_fb_width(a, fb);
        height = arcxe_agdc_fb_height(a, fb);
        if (kind != ARCXE_AGDC_KIND_PLANE) {
            a->asked_other_kinds++;
            return ARCXE_KIO_UNSUPPORTED;                       /* no scaler, no gamma, no matrix, no cursor plane... */
        }
        a->asked_planes++;
        /* (in and out may be one buffer: the two words read above are read before anything is written) */
        arcxe_wr32(out, 0x08, 1);                               /* one plane */
        memset((uint8_t *)out + 0x0c, 0, ARCXE_AGDC_PLANE_BYTES);
        /* The plane: no flags, no blending; two lists of records with one record each, as the virtual GPU's
         * plane has them: the mode's height, width, height, width, and the formats (BGRA). */
        arcxe_wr32(out, 0x0c + 0x1c, 1);
        arcxe_wr32(out, 0x0c + 0x24 + 0x00, height);
        arcxe_wr32(out, 0x0c + 0x24 + 0x04, width);
        arcxe_wr32(out, 0x0c + 0x24 + 0x08, height);
        arcxe_wr32(out, 0x0c + 0x24 + 0x0c, width);
        arcxe_wr32(out, 0x0c + 0x24 + 0x10, ARCXE_AGDC_FORMAT_BGRA);
        arcxe_wr32(out, 0x0c + 0x1a4, 1);
        arcxe_wr32(out, 0x0c + 0x1ac + 0x00, height);
        arcxe_wr32(out, 0x0c + 0x1ac + 0x04, width);
        arcxe_wr32(out, 0x0c + 0x1ac + 0x08, height);
        arcxe_wr32(out, 0x0c + 0x1ac + 0x0c, width);
        arcxe_wr32(out, 0x0c + 0x1ac + 0x10, ARCXE_AGDC_FORMAT_BGRA);
        return ARCXE_KIO_OK;
    }

    case ARCXE_AGDC_ATTR_INIT:
        /* The wrangler's "start": Apple's objects make their framebuffers and their accelerator on it. This
         * object makes nothing (its framebuffer is the firmware's and its accelerator has its own switch), and
         * says so by not having the attribute. */
        a->asked_init++;
        return ARCXE_KIO_UNSUPPORTED;

    default:
        a->asked_unknown++;
        a->last_unknown = attr;
        return ARCXE_KIO_UNSUPPORTED;
    }
}

/*
 * Attribute 0x980 as it leaves the kernel: the device and the framebuffers by their registry IDs, not by their
 * objects. Apple's base class does this for a task that comes through the class's own user client; the door
 * below does the same with this function before an answer goes to the test program, so that no kernel address
 * ever does. id_of: the registry ID of an object the answer names.
 */
static inline void arcxe_agdc_fbs_ids(void *answer, uint64_t (*id_of)(void *ctx, uint64_t object), void *ctx)
{
    uint32_t n = arcxe_rd32(answer, 0x30), i;
    uint64_t object = arcxe_rd64(answer, 0x34);

    arcxe_wr64(answer, 0x34, object ? id_of(ctx, object) : 0);
    if (n > 8)
        n = 8;
    for (i = 0; i < 20; i++) {
        object = arcxe_rd64(answer, 0x3c + 8 * i);
        arcxe_wr64(answer, 0x3c + 8 * i, i < n && object ? id_of(ctx, object) : 0);
    }
}

/* ---------------------------------------------------------------------------------------------------------------
 * The copy.
 * ------------------------------------------------------------------------------------------------------------- */

#define ARCXE_PIPE_DESTINATION_FB   0xffffffffu /* an image's id, internal only: the mapped firmware framebuffer, never an IOSurface */
#define ARCXE_PIPE_FORMAT_BGRA      0x42475241u     /* 'BGRA': the one format the plane says it takes */

struct arcxe_pipe_image {
    uint8_t *base;                  /* first row */
    uint64_t bytes;                 /* how much memory is there */
    uint32_t width, height, bytes_per_row;
    uint32_t format;                /* the surface's four-character code */
    uint32_t id;
    void *held[3];                  /* the caller's own, from its surface() to its release() */
    struct arcxe_cursor *overlay;   /* a destination the pointer is drawn on (arcxe_cursor.h), or NULL: rows that are
                                     * written go through arcxe_cursor_row(). The caller holds the pointer's lock
                                     * from its surface() to its release(). */
};

struct arcxe_pipe_rect {
    int64_t x, y, w, h;
};

/* An image this pipe can read or write: BGRA, with rows that hold its width and memory that holds its rows. */
static inline int arcxe_pipe_image_ok(const struct arcxe_pipe_image *im)
{
    return im->base && im->format == ARCXE_PIPE_FORMAT_BGRA && im->width && im->height && im->width <= 16384 &&
           im->height <= 16384 && im->bytes_per_row >= (uint64_t)im->width * 4 &&
           (uint64_t)im->bytes_per_row * (im->height - 1) + (uint64_t)im->width * 4 <= im->bytes;
}

/* a rectangle that lies inside a width and a height, and is not empty */
static inline int arcxe_pipe_rect_inside(const struct arcxe_pipe_rect *r, uint32_t width, uint32_t height)
{
    return r->w > 0 && r->h > 0 && r->x >= 0 && r->y >= 0 && r->x <= width && r->y <= height && r->w <= (int64_t)width - r->x &&
           r->h <= (int64_t)height - r->y;
}

/* a rectangle's far edge: where it begins plus its length, which may not wrap whatever the two are */
static inline int64_t arcxe_pipe_far(int64_t at, int64_t len)
{
    int64_t far;

    if (__builtin_add_overflow(at, len, &far))
        return len > 0 ? INT64_MAX : INT64_MIN;
    return far;
}

/*
 * Copies the rectangle sr of src to the rectangle dr of dst. The two must be the same size (this pipe says it
 * has no scaler, so nobody may ask for one) and lie inside their images; dirty, if it is not NULL, is in the
 * destination's coordinates and narrows what is written to its part of dr. Returns 0, or why not:
 * 1 an image that cannot be read or written, 2 a rectangle outside its image or empty, 3 scaling asked for,
 * 4 the two images are one and the same memory.
 */
static inline int arcxe_pipe_copy(const struct arcxe_pipe_image *src, const struct arcxe_pipe_image *dst,
                                  const struct arcxe_pipe_rect *sr, const struct arcxe_pipe_rect *dr,
                                  const struct arcxe_pipe_rect *dirty, uint64_t *pixels)
{
    int64_t x0, y0, x1, y1, y;

    if (pixels)
        *pixels = 0;
    if (!arcxe_pipe_image_ok(src) || !arcxe_pipe_image_ok(dst))
        return 1;
    if (!arcxe_pipe_rect_inside(sr, src->width, src->height) || !arcxe_pipe_rect_inside(dr, dst->width, dst->height))
        return 2;
    if (sr->w != dr->w || sr->h != dr->h)
        return 3;
    if (src->base == dst->base)
        return 4;
    /* what is written, in the destination's coordinates */
    x0 = dr->x; y0 = dr->y; x1 = dr->x + dr->w; y1 = dr->y + dr->h;
    if (dirty) {
        if (dirty->w <= 0 || dirty->h <= 0)
            return 0;                                           /* nothing changed: nothing to do */
        if (dirty->x > x0) x0 = dirty->x;
        if (dirty->y > y0) y0 = dirty->y;
        if (arcxe_pipe_far(dirty->x, dirty->w) < x1) x1 = arcxe_pipe_far(dirty->x, dirty->w);
        if (arcxe_pipe_far(dirty->y, dirty->h) < y1) y1 = arcxe_pipe_far(dirty->y, dirty->h);
        if (x0 >= x1 || y0 >= y1)
            return 0;
    }
    {
        const struct arcxe_cursor_screen screen = { dst->base, dst->width, dst->height, dst->bytes_per_row };

        for (y = y0; y < y1; y++) {
            const uint8_t *s = src->base + (uint64_t)(sr->y + (y - dr->y)) * src->bytes_per_row + (uint64_t)(sr->x + (x0 - dr->x)) * 4;
            uint8_t *d = dst->base + (uint64_t)y * dst->bytes_per_row + (uint64_t)x0 * 4;

            if (dst->overlay)
                arcxe_cursor_row(dst->overlay, &screen, y, x0, x1, s, d);      /* (the row, with the pointer on it) */
            else if (dst->id == ARCXE_PIPE_DESTINATION_FB)
                arcxe_screen_copy(d, s, (size_t)(x1 - x0) * 4);                 /* (a card's memory: arcxe_cursor.h) */
            else
                memcpy(d, s, (size_t)(x1 - x0) * 4);
        }
    }
    if (pixels)
        *pixels = (uint64_t)(x1 - x0) * (uint64_t)(y1 - y0);
    return 0;
}

/* ---------------------------------------------------------------------------------------------------------------
 * Surfaces the card is still writing.
 *
 * A transaction names a surface, and the pipe reads the surface's memory. With this project's Metal driver a
 * surface's memory holds a frame only when the driver has brought it back from the card, some time after the
 * command buffer that drew it was committed. Nothing in the transaction says whether that has happened (the
 * presentation code hands over the surface's ID and no event), so the driver says it: it marks a surface when
 * it commits work that writes it and takes the mark off when the surface's memory holds the result. A
 * transaction whose surface is marked waits, in its place in the queue, for the mark to go or for
 * ARCXE_PIPE_BUSY_LIMIT_US, whichever is first: a frame that is late is better than a pipe that stands still.
 * Marks belong to the client (the process) that made them and go with it.
 * ------------------------------------------------------------------------------------------------------------- */

#define ARCXE_PIPE_MARKS            64
#define ARCXE_PIPE_BUSY_LIMIT_US    250000u

struct arcxe_pipe_marks {
    struct {
        uint32_t surface;           /* 0: free */
        uint32_t count;
        uint64_t owner;             /* whose mark */
    } m[ARCXE_PIPE_MARKS];
    uint32_t marked, unmarked, refused, dropped;
};

/* delta +1: the card is to write this surface; -1: its memory holds the result. Returns an errno value. */
static inline int arcxe_pipe_mark(struct arcxe_pipe_marks *t, uint64_t owner, uint32_t surface, int delta)
{
    unsigned i, free_slot = ARCXE_PIPE_MARKS;

    if (!surface || !owner || (delta != 1 && delta != -1)) {
        t->refused++;
        return 22;                                              /* EINVAL */
    }
    for (i = 0; i < ARCXE_PIPE_MARKS; i++) {
        if (t->m[i].surface == surface && t->m[i].owner == owner)
            break;
        if (!t->m[i].surface && free_slot == ARCXE_PIPE_MARKS)
            free_slot = i;
    }
    if (i == ARCXE_PIPE_MARKS) {
        if (delta < 0) {
            t->refused++;
            return 2;                                           /* ENOENT: taking off a mark that is not there */
        }
        if (free_slot == ARCXE_PIPE_MARKS) {
            t->refused++;
            return 28;                                          /* ENOSPC: the pipe then does not wait for it */
        }
        i = free_slot;
        t->m[i].surface = surface;
        t->m[i].owner = owner;
        t->m[i].count = 0;
    }
    if (delta > 0) {
        if (t->m[i].count == 0xffffffffu) {
            t->refused++;
            return 34;                                          /* ERANGE */
        }
        t->m[i].count++;
        t->marked++;
    } else {
        t->unmarked++;
        if (--t->m[i].count == 0)
            t->m[i].surface = 0, t->m[i].owner = 0;
    }
    return 0;
}

static inline int arcxe_pipe_marked(const struct arcxe_pipe_marks *t, uint32_t surface)
{
    unsigned i;

    for (i = 0; i < ARCXE_PIPE_MARKS; i++)
        if (surface && t->m[i].surface == surface)
            return 1;
    return 0;
}

/* a client has gone: its marks go with it */
static inline void arcxe_pipe_marks_drop(struct arcxe_pipe_marks *t, uint64_t owner)
{
    unsigned i;

    for (i = 0; i < ARCXE_PIPE_MARKS; i++)
        if (t->m[i].surface && t->m[i].owner == owner) {
            t->m[i].surface = 0;
            t->m[i].owner = 0;
            t->m[i].count = 0;
            t->dropped++;
        }
}

/* ---------------------------------------------------------------------------------------------------------------
 * Scanouts: surfaces whose frames the display engine can show where the card drew them.
 *
 * A texture on a surface has an image of its own on the card, and a frame goes from that image into the surface's
 * memory (the card copies) and from there onto the screen (the pipe copies). With display-flip=1 the Metal driver
 * in the compositor makes such an image the way a plane reads one and names it to the kext: "surface S is the
 * buffer at this address of mine, so wide, so high, rows so long". The kext holds that buffer mapped for the display
 * engine (a slot of the core's, xe_display_scanout_pin) and keeps the pair here. A transaction that puts all of S
 * on all of a screen of S's size is then a flip: the plane is pointed at the buffer.
 *
 * What the surface's memory holds is then the driver's to decide, frame by frame: with each mark ("the card is to
 * write S") the kext answers whether S would be flipped now, and if so the driver leaves the copy into the
 * surface's memory out. Such a surface's memory is `behind` its image, and a transaction that cannot be flipped
 * after all (the mode changed in between) has nothing right to copy: it is answered without anything being shown,
 * the next mark gets a no, and the frame after that is copied as before.
 * ------------------------------------------------------------------------------------------------------------- */

#define ARCXE_PIPE_SCANOUTS         24          /* the core's slots (arcxe_bridge.h, ARCXE_SCANOUT_SLOTS) */

struct arcxe_pipe_scanout {
    uint64_t owner;                 /* whose (the process); 0: free */
    uint32_t surface;
    uint32_t width, height, row_bytes;
    uint32_t slot;                  /* the core's */
    int behind;                     /* the surface's memory does not hold its last frame: only the image does */
};

struct arcxe_pipe_scanouts {
    struct arcxe_pipe_scanout s[ARCXE_PIPE_SCANOUTS];
    uint32_t added, removed, refused, dropped;
};

static inline struct arcxe_pipe_scanout *arcxe_pipe_scanout_find(struct arcxe_pipe_scanouts *t, uint64_t owner, uint32_t surface)
{
    unsigned i;

    for (i = 0; i < ARCXE_PIPE_SCANOUTS; i++)
        if (owner && surface && t->s[i].owner == owner && t->s[i].surface == surface)
            return &t->s[i];
    return NULL;
}

/* A surface of a process is the buffer in `slot`. Returns an errno value: 17 (EEXIST) when the process has named
 * that surface already (it is taken off first), 28 when the table is full. */
static inline int arcxe_pipe_scanout_add(struct arcxe_pipe_scanouts *t, uint64_t owner, uint32_t surface, uint32_t width,
                                         uint32_t height, uint32_t row_bytes, uint32_t slot)
{
    unsigned i;

    if (!owner || !surface || !width || !height || row_bytes < (uint64_t)width * 4 || slot >= ARCXE_PIPE_SCANOUTS) {
        t->refused++;
        return 22;
    }
    if (arcxe_pipe_scanout_find(t, owner, surface)) {
        t->refused++;
        return 17;
    }
    for (i = 0; i < ARCXE_PIPE_SCANOUTS && t->s[i].owner; i++)
        ;
    if (i == ARCXE_PIPE_SCANOUTS) {
        t->refused++;
        return 28;
    }
    memset(&t->s[i], 0, sizeof(t->s[i]));
    t->s[i].owner = owner;
    t->s[i].surface = surface;
    t->s[i].width = width;
    t->s[i].height = height;
    t->s[i].row_bytes = row_bytes;
    t->s[i].slot = slot;
    t->added++;
    return 0;
}

/* The surface is no longer that buffer: *slot is the core's slot to let go of. 0, or 2 (ENOENT). */
static inline int arcxe_pipe_scanout_remove(struct arcxe_pipe_scanouts *t, uint64_t owner, uint32_t surface, uint32_t *slot)
{
    struct arcxe_pipe_scanout *e = arcxe_pipe_scanout_find(t, owner, surface);

    if (!e)
        return 2;
    *slot = e->slot;
    memset(e, 0, sizeof(*e));
    t->removed++;
    return 0;
}

/* A process has gone, or everybody (owner 0): its scanouts go with it. slots: the core's slots to let go of;
 * returns how many. */
static inline unsigned arcxe_pipe_scanouts_drop(struct arcxe_pipe_scanouts *t, uint64_t owner, uint32_t slots[ARCXE_PIPE_SCANOUTS])
{
    unsigned i, n = 0;

    for (i = 0; i < ARCXE_PIPE_SCANOUTS; i++)
        if (t->s[i].owner && (!owner || t->s[i].owner == owner)) {
            slots[n++] = t->s[i].slot;
            memset(&t->s[i], 0, sizeof(t->s[i]));
            t->dropped++;
        }
    return n;
}

/*
 * Which surfaces are worth a scanout: the ones that are presented. A compositor draws into many surfaces, and the
 * core has a few slots; the display's own surfaces are a handful that come round again and again. So the pipe
 * remembers the last few surfaces it was handed for the screen without a scanout, and a mark for one of them is
 * answered "name its buffer" (ARCXE_PIPE_MARK_WANTED): that frame is still copied, the next is flipped.
 */
#define ARCXE_PIPE_SHOWN            16

struct arcxe_pipe_shown {
    struct {
        uint64_t owner;
        uint32_t surface;
    } e[ARCXE_PIPE_SHOWN];
    uint32_t next;
};

static inline int arcxe_pipe_shown_has(const struct arcxe_pipe_shown *t, uint64_t owner, uint32_t surface)
{
    unsigned i;

    for (i = 0; i < ARCXE_PIPE_SHOWN; i++)
        if (owner && surface && t->e[i].owner == owner && t->e[i].surface == surface)
            return 1;
    return 0;
}

static inline void arcxe_pipe_shown_note(struct arcxe_pipe_shown *t, uint64_t owner, uint32_t surface)
{
    if (!owner || !surface || arcxe_pipe_shown_has(t, owner, surface))
        return;
    t->e[t->next % ARCXE_PIPE_SHOWN].owner = owner;
    t->e[t->next % ARCXE_PIPE_SHOWN].surface = surface;
    t->next++;
}

/* a process has gone, or everybody (owner 0) */
static inline void arcxe_pipe_shown_drop(struct arcxe_pipe_shown *t, uint64_t owner)
{
    unsigned i;

    for (i = 0; i < ARCXE_PIPE_SHOWN; i++)
        if (!owner || t->e[i].owner == owner)
            t->e[i].owner = 0, t->e[i].surface = 0;
}

/* The second answer of a mark (ARCXE_DOOR_MARK), to a driver that asks for it */
enum {
    ARCXE_PIPE_MARK_COPY = 0,       /* the surface's memory must hold the frame: the pipe will copy it from there */
    ARCXE_PIPE_MARK_FLIP,           /* the frame will be shown from the surface's scanout: its memory need not hold it */
    ARCXE_PIPE_MARK_WANTED,         /* as COPY; and the surface is one the pipe shows: name its buffer, if it has one */
};

/* What a mark is answered: e is the surface's scanout or NULL; showable: the core says a head would show it now;
 * shown: the pipe has been handed the surface for the screen. Sets what the scanout's memory will be. */
static inline int arcxe_pipe_mark_answer(struct arcxe_pipe_scanout *e, int showable, int shown)
{
    if (e) {
        e->behind = showable ? 1 : 0;
        return showable ? ARCXE_PIPE_MARK_FLIP : ARCXE_PIPE_MARK_COPY;
    }
    return shown ? ARCXE_PIPE_MARK_WANTED : ARCXE_PIPE_MARK_COPY;
}

/* What a flip may do with a transaction (the answer of arcxe_pipe_ops.flip) */
enum {
    ARCXE_PIPE_FLIP_SHOWN = 0,      /* the plane is pointed at the surface's buffer: nothing to copy */
    ARCXE_PIPE_FLIP_COPY,           /* not a surface or a transaction that can be flipped: copy it, as before */
    ARCXE_PIPE_FLIP_NOTHING,        /* it cannot be flipped now, and the surface's memory is behind: show nothing */
};

/* a rectangle of a transaction that is the whole of width x height (one the block left empty is) */
static inline int arcxe_pipe_rect_whole(const struct arcxe_pipe_rect *r, uint32_t width, uint32_t height)
{
    return (r->x == 0 && r->y == 0 && r->w == 0 && r->h == 0) || (r->x == 0 && r->y == 0 && r->w == width && r->h == height);
}

/*
 * A transaction puts the rectangle sr of a surface on the rectangle dr of its screen; e is the surface's scanout,
 * or NULL. SHOWN: try the flip (all of the surface on all of the screen: the plane's size is the screen's, and
 * whether the screen has the surface's size is the core's to say when it is asked). Else what to do instead.
 */
static inline int arcxe_pipe_flip_plan(const struct arcxe_pipe_scanout *e, const struct arcxe_pipe_rect *sr,
                                       const struct arcxe_pipe_rect *dr)
{
    if (!e)
        return ARCXE_PIPE_FLIP_COPY;
    if (arcxe_pipe_rect_whole(sr, e->width, e->height) && arcxe_pipe_rect_whole(dr, e->width, e->height))
        return ARCXE_PIPE_FLIP_SHOWN;
    return e->behind ? ARCXE_PIPE_FLIP_NOTHING : ARCXE_PIPE_FLIP_COPY;
}

/* ---------------------------------------------------------------------------------------------------------------
 * The pipe's client: one for each IOServiceOpen of type 4.
 * ------------------------------------------------------------------------------------------------------------- */

#define ARCXE_PIPE_CLIENT_TYPE      4u
#define ARCXE_PIPE_SEL_INDEX        0u
#define ARCXE_PIPE_SEL_CAPS         2u
#define ARCXE_PIPE_SEL_NOTIFY       3u
#define ARCXE_PIPE_SEL_BEGIN        4u
#define ARCXE_PIPE_SEL_END          8u
#define ARCXE_PIPE_SEL_WAIT         9u
/* The project's own, beyond the fourteen selectors Apple's pipe client has: */
#define ARCXE_PIPE_SEL_DESTINATION  0x41580001u /* one scalar in: the ID of the surface transactions are copied to */
#define ARCXE_PIPE_SEL_STATE        0x41580002u /* struct out: struct arcxe_pipe_state */

#define ARCXE_PIPE_NOTIFY_BYTES     0x18u
#define ARCXE_PIPE_BLOCK_BYTES      0x118u
#define ARCXE_PIPE_WAIT_BYTES       0xcu
#define ARCXE_PIPE_PLANES           2u
#define ARCXE_PIPE_QUEUE            8u          /* transactions ended and not yet completed, one client */
#define ARCXE_PIPE_MESSAGE_WORDS    11u

/* the block's mask at +0: what a transaction sets. User space can set seven bits: the two planes, the time, and
 * four things this pipe says it has not (a pipe scaler, bit 4; a colour matrix, 6; rotation, 11; blanking
 * extensions, 16). A plain frame of the presentation code is 0x101. WindowServer still sends the colour matrix
 * bit (0x40) on display fades/mode changes/wake even though AGDC does not advertise it; accept it cleanly. */
#define ARCXE_PIPE_SET_PLANE0       (1ull << 0)
#define ARCXE_PIPE_SET_PLANE1       (1ull << 1)
#define ARCXE_PIPE_SET_COLOR_MATRIX (1ull << 6)
#define ARCXE_PIPE_SET_TIME         (1ull << 8)
#define ARCXE_PIPE_SET_KNOWN        (ARCXE_PIPE_SET_PLANE0 | ARCXE_PIPE_SET_PLANE1 | ARCXE_PIPE_SET_COLOR_MATRIX | \
                                     ARCXE_PIPE_SET_TIME)

/* selector 9's flags: the level asked for in bits 0 and 1 (1: active, the frame is the one shown; 2: complete,
 * a later one has taken its place), bit 2: do not wait, bit 3: say the state instead */
#define ARCXE_PIPE_WAIT_LEVEL       3u
#define ARCXE_PIPE_WAIT_ACTIVE      1u
#define ARCXE_PIPE_WAIT_COMPLETE    2u
#define ARCXE_PIPE_WAIT_POLL        4u
#define ARCXE_PIPE_WAIT_QUERY       8u
/* ... and the states a query is answered with (the numbers Apple's pipe uses, which user space translates) */
#define ARCXE_PIPE_STATE_WAITING    0xe0078005u /* ended; the card has not finished its surface */
#define ARCXE_PIPE_STATE_QUEUED     0xe0078007u /* ended; ready to be shown */
#define ARCXE_PIPE_STATE_LIVE       0xe0078009u /* the one shown */
#define ARCXE_PIPE_STATE_RETIRED    0xe007800au /* a later one is shown */

/* a plane's kind */
#define ARCXE_PIPE_PLANE_EMPTY      0u
#define ARCXE_PIPE_PLANE_IOSURFACE  1u
#define ARCXE_PIPE_PLANE_ACCEL      2u          /* a surface of the older kind: this pipe has none */

/* the message's word 8 */
#define ARCXE_PIPE_DONE             1u
#define ARCXE_PIPE_FAILED           8u

/* what the pipe says of itself through selector 2: the two keys the presentation code reads, and no others */
#define ARCXE_PIPE_CAPS_TEXT \
    "<dict><key>DisplayPipeSupported</key><true/><key>TransactionsSupported</key><true/></dict>"

/* why a transaction failed (the low half of the message's word 1; 0 for one that was copied) */
enum arcxe_pipe_why {
    ARCXE_PIPE_WHY_NONE = 0,
    ARCXE_PIPE_WHY_NO_DESTINATION,  /* nowhere to copy to */
    ARCXE_PIPE_WHY_NO_SURFACE,      /* the named surface is not there (any more) */
    ARCXE_PIPE_WHY_FORMAT,          /* ... or is not one this pipe reads */
    ARCXE_PIPE_WHY_RECT,            /* a rectangle outside its surface */
    ARCXE_PIPE_WHY_SCALE,           /* source and destination differ in size */
    ARCXE_PIPE_WHY_PLANE,           /* plane 1, or a surface of the older kind */
    ARCXE_PIPE_WHY_UNKNOWN_SET,     /* the transaction sets something this pipe has not (a table, a matrix, a scaler) */
    ARCXE_PIPE_WHY_CLOSED,          /* the pipe went while it waited */
    ARCXE_PIPE_WHY_COUNT
};

/* for a report: one word for each reason */
static inline const char *arcxe_pipe_why_word(uint32_t why)
{
    static const char *const words[ARCXE_PIPE_WHY_COUNT] = {
        "Copied", "NoDestination", "NoSurface", "Format", "Rectangle", "Scale", "Plane", "UnknownSet", "Closed",
    };
    return why < ARCXE_PIPE_WHY_COUNT ? words[why] : "?";
}

struct arcxe_pipe_txn {
    uint32_t id;
    uint32_t state;                 /* ARCXE_PIPE_TXN_* */
    uint64_t token;                 /* 0: the client wants no message */
    uint64_t set;
    uint64_t when;                  /* the block's time, as it came */
    uint32_t options;
    uint32_t kind, surface;
    struct arcxe_pipe_rect src, dst, dirty;
    int has_dirty;
    uint64_t ended_us;              /* when selector 8 came */
    uint32_t why;                   /* decided at selector 8 already, or at the copy */
    uint64_t flipped_us;            /* ARCXE_PIPE_TXN_FLIPPING: when the plane was pointed at the surface */
};

enum { ARCXE_PIPE_TXN_FREE = 0, ARCXE_PIPE_TXN_OPEN, ARCXE_PIPE_TXN_QUEUED, ARCXE_PIPE_TXN_WAITING /* queued, for the card */,
       ARCXE_PIPE_TXN_FLIPPING /* the plane was pointed at its surface: waiting for the vertical blank to take it */ };

/* A flipped transaction is answered when the plane scans out from its surface: only then may the surface shown
 * before be drawn into again, and the client gives it out again when it has this answer. Looked at every so
 * often; a pipe that never says so (it counts no frames) is not waited for longer than the limit. */
#define ARCXE_PIPE_FLIP_POLL_US     1000u
#define ARCXE_PIPE_FLIP_LIMIT_US    100000u

struct arcxe_pipe_state {           /* what ARCXE_PIPE_SEL_STATE returns; also the client's counters */
    uint32_t begun, ended, completed, failed, messages, waits, waited_busy, gave_up_busy, refused, dropped;
    uint32_t last_id, last_done_id, last_why, queued;
    uint64_t pixels;
};

struct arcxe_pipe_client {
    uint64_t owner;                 /* the caller's name for this client; never 0 */
    int index_set, notify_set, closed;
    uint32_t pipes;                 /* how many pipes there are to choose from with selector 0: 1, or 2 or 3 with
                                     * further framebuffers (the caller's to set after arcxe_pipe_client_init) */
    uint32_t index;                 /* which pipe this client is: the framebuffer's place in the AGDC object's list */
    uint32_t next_id;
    uint32_t destination;           /* the surface transactions are copied to; 0: none */
    uint64_t unknown_sets;          /* every bit a transaction set that this pipe does not know, so far */
    struct arcxe_pipe_txn open;     /* begun and not ended */
    struct arcxe_pipe_txn q[ARCXE_PIPE_QUEUE];  /* ended, in order; q[0] is the oldest */
    uint32_t queued;
    struct arcxe_pipe_state s;
    /* how many transactions ended for each reason ([0]: copied, or nothing on the plane). Not part of the state a
     * client is handed (ARCXE_PIPE_SEL_STATE): for the driver's own report, which could not say what a failed
     * transaction of WindowServer's had failed on. */
    uint32_t why_count[ARCXE_PIPE_WHY_COUNT];
    uint32_t color_matrix_sets;     /* transactions that included ARCXE_PIPE_SET_COLOR_MATRIX (0x40) */
    /* frames shown where they were drawn (also not part of the state a client is handed): transactions flipped;
     * ones that could be neither flipped nor copied, so that nothing was shown; flips the plane did not take
     * within the limit; copies after which the plane had to be pointed back at the screen's own memory */
    uint32_t flips, flip_missed, flip_late, unflips;
};

/* What the caller does for the pipe. One caller at a time for one pipe (the caller's lock). */
struct arcxe_pipe_ops {
    /* Find the surface of this ID for the client's task and make its memory readable (and writable, if write):
     * fills im and returns 0, or nonzero if there is none. Every success is followed by one release. */
    int  (*surface)(void *ctx, uint64_t owner, uint32_t id, int write, struct arcxe_pipe_image *im);
    void (*release)(void *ctx, uint64_t owner, struct arcxe_pipe_image *im);
    /* the eleven words to the client's port; nonzero if they could not be sent */
    int  (*message)(void *ctx, uint64_t owner, const uint64_t words[ARCXE_PIPE_MESSAGE_WORDS]);
    /* Frames shown where they were drawn; all three NULL for a pipe that only copies. Asked only for a
     * transaction whose destination is the screen (ARCXE_PIPE_DESTINATION_FB).
     * flip: show this surface on screen `index` instead of copying it: ARCXE_PIPE_FLIP_*.
     * flip_done: nonzero when that screen's plane scans out from what it was last pointed at.
     * unflip: a frame was copied into the screen's own memory: the plane is to show that memory (again). */
    int  (*flip)(void *ctx, uint64_t owner, uint32_t index, uint32_t surface, const struct arcxe_pipe_rect *sr,
                 const struct arcxe_pipe_rect *dr);
    int  (*flip_done)(void *ctx, uint64_t owner, uint32_t index);
    void (*unflip)(void *ctx, uint64_t owner, uint32_t index);
};

#define ARCXE_PIPE_MAX_CLIENTS      8u

/* May this task open a pipe client (IOServiceOpen type 4 on the accelerator) by the test program's rule? allowed:
 * the config of the last bring-up said pipe=1, that bring-up was asked for by hand and ended serving. Only root's
 * processes are let in, so not WindowServer, the one program on the system that opens such a client by itself.
 * When the session of arcxe_boot.h has the pipe (pipe-at-boot=1, desktop=1 or a rehearsal), ArcXe.cpp's
 * pipeMayOpen does not ask this: it lets in that session's own process (WindowServer at boot, arcxe-rehearse in a
 * rehearsal) and no other. */
static inline uint32_t arcxe_pipe_may_open(int allowed, int is_root, uint32_t type, uint32_t open_now)
{
    if (type != ARCXE_PIPE_CLIENT_TYPE)
        return ARCXE_KIO_UNSUPPORTED;
    if (!allowed)
        return ARCXE_KIO_UNSUPPORTED;                           /* as if the accelerator had no such client at all */
    if (!is_root)
        return ARCXE_KIO_NOT_PRIVILEGED;
    if (open_now >= ARCXE_PIPE_MAX_CLIENTS)
        return ARCXE_KIO_BUSY;
    return ARCXE_KIO_OK;
}

static inline void arcxe_pipe_client_init(struct arcxe_pipe_client *c, uint64_t owner)
{
    memset(c, 0, sizeof(*c));
    c->owner = owner;
    c->next_id = 1;
    c->pipes = 1;
}

/* selector 0: which pipe: a framebuffer's place in the AGDC object's list (IOPresentment hands over just that).
 * There is one, number 0, or two or three. The ID that comes back is what user space then hands to IOSurface as "the
 * accelerator's ID" for every surface it puts on a plane; this pipe has no such ID and says 0. */
static inline uint32_t arcxe_pipe_set_index(struct arcxe_pipe_client *c, uint64_t index, uint64_t *id_out)
{
    if (c->closed)
        return ARCXE_KIO_NOT_READY;
    if (index >= (c->pipes ? c->pipes : 1u)) {
        c->s.refused++;
        return ARCXE_KIO_BAD_ARGUMENT;
    }
    c->index = (uint32_t)index;
    c->index_set = 1;
    *id_out = 0;
    return ARCXE_KIO_OK;
}

/* selector 2: the capabilities' text into out (cap bytes); *len: its length with the terminating zero */
static inline uint32_t arcxe_pipe_caps(const struct arcxe_pipe_client *c, char *out, size_t cap, size_t *len)
{
    const size_t n = sizeof(ARCXE_PIPE_CAPS_TEXT);

    *len = 0;
    if (c->closed)
        return ARCXE_KIO_NOT_READY;
    if (!out || cap < n)
        return ARCXE_KIO_NO_MEMORY;
    memcpy(out, ARCXE_PIPE_CAPS_TEXT, n);
    *len = n;
    return ARCXE_KIO_OK;
}

/* selector 3: the client has named a port. Of the 0x18 bytes only the 32-bit word at +0x10 is set by user space
 * (the rest is whatever was on its stack): it says which kind of message the port is for; nonzero is
 * "transactions", zero "the blank", which this pipe never sends. */
static inline uint32_t arcxe_pipe_notify(struct arcxe_pipe_client *c, const void *in, size_t in_size, int *transactions)
{
    *transactions = 0;
    if (c->closed)
        return ARCXE_KIO_NOT_READY;
    if (!in || in_size != ARCXE_PIPE_NOTIFY_BYTES) {
        c->s.refused++;
        return ARCXE_KIO_BAD_ARGUMENT;
    }
    if (arcxe_rd32(in, 0x10) == 0)                              /* (32 bits: the rest of the struct is not set by user space) */
        return ARCXE_KIO_UNSUPPORTED;                           /* a blank interrupt: there is none to tell of */
    c->notify_set = 1;
    *transactions = 1;
    return ARCXE_KIO_OK;
}

/* selector 4: a transaction begins. One at a time; a second begin before the end is "busy". */
static inline uint32_t arcxe_pipe_begin(struct arcxe_pipe_client *c, uint64_t *id_out)
{
    if (c->closed || !c->index_set)
        return ARCXE_KIO_NOT_READY;
    if (c->open.state == ARCXE_PIPE_TXN_OPEN || c->queued == ARCXE_PIPE_QUEUE) {
        c->s.refused++;
        return ARCXE_KIO_BUSY;
    }
    memset(&c->open, 0, sizeof(c->open));
    c->open.id = c->next_id++;
    if (!c->next_id)
        c->next_id = 1;                                         /* (0 is never an ID) */
    c->open.state = ARCXE_PIPE_TXN_OPEN;
    c->s.begun++;
    c->s.last_id = c->open.id;
    *id_out = c->open.id;
    return ARCXE_KIO_OK;
}

/* a rectangle of the block: four 32-bit floats, x, y, width, height. One that is not whole numbers, or not a
 * number, is no rectangle (w = -1). */
static inline void arcxe_pipe_block_rect(const void *block, size_t off, struct arcxe_pipe_rect *r)
{
    float f[4];
    int i;

    memcpy(f, (const uint8_t *)block + off, sizeof(f));
    r->x = r->y = 0;
    r->w = r->h = -1;
    for (i = 0; i < 4; i++)
        if (!(f[i] >= -65536.0f && f[i] <= 65536.0f) || (float)(int32_t)f[i] != f[i])
            return;
    r->x = (int32_t)f[0];
    r->y = (int32_t)f[1];
    r->w = (int32_t)f[2];
    r->h = (int32_t)f[3];
}

/*
 * selector 8: the transaction ends; the block says what it is. A block that is not one (its size, its ID) is
 * refused and the transaction stays open. One that is, is queued whatever it asks: what this pipe cannot do
 * is told by the transaction's message, as a transaction that failed, because the client waits for one message
 * for every transaction it ended with a token.
 */
static inline uint32_t arcxe_pipe_end(struct arcxe_pipe_client *c, const void *block, size_t size, uint64_t now_us)
{
    struct arcxe_pipe_txn *t = &c->open;
    const uint8_t *p0;

    if (c->closed || !c->index_set)
        return ARCXE_KIO_NOT_READY;
    if (!block || size != ARCXE_PIPE_BLOCK_BYTES || t->state != ARCXE_PIPE_TXN_OPEN || arcxe_rd32(block, 0x10) != t->id) {
        c->s.refused++;
        return ARCXE_KIO_BAD_ARGUMENT;
    }
    if (c->queued == ARCXE_PIPE_QUEUE) {                        /* (begin has made room; this is belt and braces) */
        c->s.refused++;
        return ARCXE_KIO_BUSY;
    }
    p0 = (const uint8_t *)block + 0x18;
    t->set = arcxe_rd64(block, 0x00);
    t->when = arcxe_rd64(block, 0x08);
    t->options = arcxe_rd32(block, 0x14);
    t->token = arcxe_rd64(block, 0x100);
    t->kind = arcxe_rd32(p0, 0x00);
    t->surface = arcxe_rd32(p0, 0x08);
    arcxe_pipe_block_rect(p0, 0x10, &t->src);
    arcxe_pipe_block_rect(p0, 0x20, &t->dst);
    arcxe_pipe_block_rect(p0, 0x30, &t->dirty);
    t->has_dirty = t->dirty.w > 0 && t->dirty.h > 0;
    t->why = ARCXE_PIPE_WHY_NONE;
    if (t->set & ~ARCXE_PIPE_SET_KNOWN) {
        t->why = ARCXE_PIPE_WHY_UNKNOWN_SET;
        c->unknown_sets |= t->set & ~ARCXE_PIPE_SET_KNOWN;      /* (which bits, for the report) */
    } else if ((t->set & ARCXE_PIPE_SET_PLANE1) && arcxe_rd32(p0, 0x40) != ARCXE_PIPE_PLANE_EMPTY)
        t->why = ARCXE_PIPE_WHY_PLANE;
    else if ((t->set & ARCXE_PIPE_SET_PLANE0) && t->kind == ARCXE_PIPE_PLANE_ACCEL)
        t->why = ARCXE_PIPE_WHY_PLANE;
    else if ((t->set & ARCXE_PIPE_SET_PLANE0) && t->kind == ARCXE_PIPE_PLANE_IOSURFACE && !t->surface)
        t->why = ARCXE_PIPE_WHY_NO_SURFACE;
    else if ((t->set & ARCXE_PIPE_SET_PLANE0) && t->kind > ARCXE_PIPE_PLANE_ACCEL)
        t->why = ARCXE_PIPE_WHY_PLANE;
    if (!t->why && (t->set & ARCXE_PIPE_SET_COLOR_MATRIX))
        c->color_matrix_sets++;
    t->state = ARCXE_PIPE_TXN_QUEUED;
    t->ended_us = now_us;
    c->q[c->queued++] = *t;
    memset(t, 0, sizeof(*t));
    c->s.ended++;
    c->s.queued = c->queued;
    return ARCXE_KIO_OK;
}

/* the eleven words of a transaction's message */
static inline void arcxe_pipe_words(const struct arcxe_pipe_txn *t, uint32_t why, uint64_t now_ticks,
                                    uint64_t words[ARCXE_PIPE_MESSAGE_WORDS])
{
    memset(words, 0, ARCXE_PIPE_MESSAGE_WORDS * sizeof(words[0]));
    words[0] = t->token;                                        /* the token, as it came */
    words[1] = ((uint64_t)t->id << 32) | why;                   /* high half the ID, low half a status */
    words[2] = now_ticks;                                       /* when it was shown: now, there is no blank to wait for */
    words[3] = now_ticks;                                       /* when it was completed */
    /* 4 to 7: left 0. Word 6 at 0 says "no blank timing in this message": the client keeps its own pacing */
    words[8] = why ? ARCXE_PIPE_FAILED : ARCXE_PIPE_DONE;
}

/* Does the oldest transaction's copy, or its flip (*flipped: the plane was pointed at its surface, and the
 * transaction is over when the plane has taken it): 0, or why not. */
static inline uint32_t arcxe_pipe_perform(struct arcxe_pipe_client *c, const struct arcxe_pipe_txn *t,
                                          const struct arcxe_pipe_ops *ops, void *ctx, int *flipped)
{
    struct arcxe_pipe_image src, dst;
    struct arcxe_pipe_rect sr = t->src, dr = t->dst;
    uint64_t pixels = 0;
    uint32_t why = ARCXE_PIPE_WHY_NONE;
    int r;

    if (t->why)
        return t->why;
    if (!(t->set & ARCXE_PIPE_SET_PLANE0) || t->kind == ARCXE_PIPE_PLANE_EMPTY)
        return ARCXE_PIPE_WHY_NONE;                             /* nothing on the plane: nothing to copy */
    if (!c->destination)
        return ARCXE_PIPE_WHY_NO_DESTINATION;
    if (c->destination == ARCXE_PIPE_DESTINATION_FB && ops->flip && t->kind == ARCXE_PIPE_PLANE_IOSURFACE) {
        const int plan = ops->flip(ctx, c->owner, c->index, t->surface, &sr, &dr);

        if (plan == ARCXE_PIPE_FLIP_SHOWN) {
            *flipped = 1;
            c->flips++;
            return ARCXE_PIPE_WHY_NONE;
        }
        if (plan == ARCXE_PIPE_FLIP_NOTHING) {
            c->flip_missed++;
            return ARCXE_PIPE_WHY_NONE;
        }
    }
    memset(&src, 0, sizeof(src));
    memset(&dst, 0, sizeof(dst));
    if (ops->surface(ctx, c->owner, t->surface, 0, &src))
        return ARCXE_PIPE_WHY_NO_SURFACE;
    if (ops->surface(ctx, c->owner, c->destination, 1, &dst)) {
        ops->release(ctx, c->owner, &src);
        return ARCXE_PIPE_WHY_NO_DESTINATION;
    }
    /* a rectangle the block left empty is the whole of its surface */
    if (sr.w == 0 && sr.h == 0 && sr.x == 0 && sr.y == 0)
        sr.w = src.width, sr.h = src.height;
    if (dr.w == 0 && dr.h == 0 && dr.x == 0 && dr.y == 0)
        dr.w = dst.width, dr.h = dst.height;
    r = arcxe_pipe_copy(&src, &dst, &sr, &dr, t->has_dirty ? &t->dirty : NULL, &pixels);
    if (r == 1 || r == 4)
        why = ARCXE_PIPE_WHY_FORMAT;
    else if (r == 2)
        why = ARCXE_PIPE_WHY_RECT;
    else if (r == 3)
        why = ARCXE_PIPE_WHY_SCALE;
    c->s.pixels += pixels;
    ops->release(ctx, c->owner, &dst);
    ops->release(ctx, c->owner, &src);
    /* (the frame is in the screen's own memory: if the plane shows a surface from an earlier flip, no longer) */
    if (!why && c->destination == ARCXE_PIPE_DESTINATION_FB && ops->unflip) {
        ops->unflip(ctx, c->owner, c->index);
        c->unflips++;
    }
    return why;
}

/*
 * The pipe's work: the transactions that have ended, oldest first. One whose surface the card is still writing
 * (marks; may be NULL) stays where it is, and so does everything behind it, until the mark goes or the limit is
 * over. Returns how many were completed; *again_us: 0, or in how many microseconds to call this again for the
 * one that waits. Called from the caller's worker, never from inside selector 8.
 */
static inline uint32_t arcxe_pipe_work(struct arcxe_pipe_client *c, const struct arcxe_pipe_ops *ops, void *ctx,
                                       const struct arcxe_pipe_marks *marks, uint64_t now_us, uint64_t now_ticks,
                                       uint32_t *again_us)
{
    uint32_t done = 0;

    *again_us = 0;
    while (c->queued && !c->closed) {
        struct arcxe_pipe_txn t = c->q[0];
        uint64_t words[ARCXE_PIPE_MESSAGE_WORDS];
        uint32_t why;

        if (t.state == ARCXE_PIPE_TXN_FLIPPING) {
            /* its surface is on the plane's registers: over when the plane scans out from it */
            if (ops->flip_done && !ops->flip_done(ctx, c->owner, c->index)) {
                if (now_us - t.flipped_us < ARCXE_PIPE_FLIP_LIMIT_US) {
                    *again_us = ARCXE_PIPE_FLIP_POLL_US;
                    break;
                }
                c->flip_late++;
            }
            why = ARCXE_PIPE_WHY_NONE;
        } else {
            int flipped = 0;

            if (!t.why && marks && (t.set & ARCXE_PIPE_SET_PLANE0) && t.kind == ARCXE_PIPE_PLANE_IOSURFACE &&
                arcxe_pipe_marked(marks, t.surface)) {
                if (now_us - t.ended_us < ARCXE_PIPE_BUSY_LIMIT_US) {
                    if (c->q[0].state == ARCXE_PIPE_TXN_QUEUED) {
                        c->q[0].state = ARCXE_PIPE_TXN_WAITING;     /* (counted once) */
                        c->s.waited_busy++;
                    }
                    *again_us = 500;
                    break;
                }
                c->s.gave_up_busy++;
            }
            why = arcxe_pipe_perform(c, &t, ops, ctx, &flipped);
            if (flipped && ops->flip_done && !ops->flip_done(ctx, c->owner, c->index)) {
                c->q[0].state = ARCXE_PIPE_TXN_FLIPPING;
                c->q[0].flipped_us = now_us;
                *again_us = ARCXE_PIPE_FLIP_POLL_US;
                break;
            }
        }
        memmove(&c->q[0], &c->q[1], (ARCXE_PIPE_QUEUE - 1) * sizeof(c->q[0]));
        memset(&c->q[ARCXE_PIPE_QUEUE - 1], 0, sizeof(c->q[0]));
        c->queued--;
        c->s.queued = c->queued;
        c->s.last_done_id = t.id;
        c->s.last_why = why;
        c->why_count[why < ARCXE_PIPE_WHY_COUNT ? why : ARCXE_PIPE_WHY_NONE]++;
        if (why)
            c->s.failed++;
        else
            c->s.completed++;
        if (t.token && c->notify_set) {
            arcxe_pipe_words(&t, why, now_ticks, words);
            if (!ops->message(ctx, c->owner, words))
                c->s.messages++;
            else
                c->s.dropped++;
        }
        done++;
    }
    return done;
}

/* Is this transaction still in the pipe (begun or queued)? IDs count up, so one that is not is over. */
static inline int arcxe_pipe_pending(const struct arcxe_pipe_client *c, uint32_t id)
{
    uint32_t i;

    if (c->open.state == ARCXE_PIPE_TXN_OPEN && c->open.id == id)
        return 1;
    for (i = 0; i < c->queued; i++)
        if (c->q[i].id == id)
            return 1;
    return 0;
}

/*
 * selector 9: wait for a transaction. The 0xc bytes: the ID, flags, a time in milliseconds. A transaction is
 * "active" once the pipe has done it (it is the frame shown) and "complete" once a later one has been done.
 * OK: the level asked for is reached. "Timeout": not yet; *wait_ms then says for how long the caller may
 * sleep and ask again (0: the client asked not to wait). With the query flag the answer is the state itself.
 */
static inline uint32_t arcxe_pipe_wait(struct arcxe_pipe_client *c, const void *in, size_t in_size, uint32_t *id, uint32_t *wait_ms)
{
    uint32_t flags, level, i;
    int done, older;

    *id = 0;
    *wait_ms = 0;
    if (c->closed)
        return ARCXE_KIO_NOT_READY;
    if (!in || in_size != ARCXE_PIPE_WAIT_BYTES) {
        c->s.refused++;
        return ARCXE_KIO_BAD_ARGUMENT;
    }
    *id = arcxe_rd32(in, 0);
    flags = arcxe_rd32(in, 4);
    level = flags & ARCXE_PIPE_WAIT_LEVEL;
    c->s.waits++;
    /* an ID that was never handed out (IDs count up from 1; next_id is the next one) */
    if (!*id || !c->s.last_id || (int32_t)(c->s.last_id - *id) < 0) {
        c->s.refused++;
        return ARCXE_KIO_BAD_ARGUMENT;
    }
    if (c->open.state == ARCXE_PIPE_TXN_OPEN && c->open.id == *id)
        return ARCXE_KIO_NOT_READY;                             /* begun and not ended: there is nothing to wait for yet */
    for (i = 0; i < c->queued; i++)
        if (c->q[i].id == *id) {
            if (flags & ARCXE_PIPE_WAIT_QUERY)
                return c->q[i].state == ARCXE_PIPE_TXN_WAITING ? ARCXE_PIPE_STATE_WAITING : ARCXE_PIPE_STATE_QUEUED;
            if (!(flags & ARCXE_PIPE_WAIT_POLL))
                *wait_ms = arcxe_rd32(in, 8) > 1000 ? 1000 : arcxe_rd32(in, 8);
            return ARCXE_KIO_TIMEOUT;
        }
    /* it is over: the last one done is the live one, the ones before it are retired */
    done = c->s.last_done_id && (int32_t)(c->s.last_done_id - *id) >= 0;
    older = done && c->s.last_done_id != *id;
    if (flags & ARCXE_PIPE_WAIT_QUERY)
        return older ? ARCXE_PIPE_STATE_RETIRED : ARCXE_PIPE_STATE_LIVE;
    if (level == ARCXE_PIPE_WAIT_COMPLETE && !older) {
        /* complete only when a later frame has taken its place, which may never come */
        if (!(flags & ARCXE_PIPE_WAIT_POLL))
            *wait_ms = arcxe_rd32(in, 8) > 1000 ? 1000 : arcxe_rd32(in, 8);
        return ARCXE_KIO_TIMEOUT;
    }
    return ARCXE_KIO_OK;
}

/* the project's own selector: where transactions are copied to */
static inline uint32_t arcxe_pipe_set_destination(struct arcxe_pipe_client *c, uint64_t surface)
{
    if (c->closed)
        return ARCXE_KIO_NOT_READY;
    if (surface > 0xffffffffu) {
        c->s.refused++;
        return ARCXE_KIO_BAD_ARGUMENT;
    }
    c->destination = (uint32_t)surface;
    return ARCXE_KIO_OK;
}

/* The client closes or dies: what waited is dropped (there is nobody to tell), and nothing is accepted after. */
static inline void arcxe_pipe_close(struct arcxe_pipe_client *c)
{
    c->s.dropped += c->queued + (c->open.state == ARCXE_PIPE_TXN_OPEN);
    c->queued = 0;
    c->s.queued = 0;
    memset(&c->open, 0, sizeof(c->open));
    memset(c->q, 0, sizeof(c->q));
    c->notify_set = 0;
    c->closed = 1;
}

/* ---------------------------------------------------------------------------------------------------------------
 * The door: selectors of the driver's own user client (ArcXeUserClient) for the display pipe. Through
 * ARCXE_DOOR_AGDC the test program asks the AGDC object's attributes, as root, while the test's pipe is allowed
 * (pipe=1): the AGDC class's own user client lets in only a task that holds an entitlement of Apple's, and this
 * object lets in no process but the one of the session of arcxe_boot.h (ArcXe.cpp,
 * ArcXeGraphicsDeviceControl::newUserClient). Through ARCXE_DOOR_MARK any process that may open the device marks
 * its own surfaces, while the test's pipe is allowed or the session has the pipe (at boot, WindowServer's Metal
 * driver marks what the card still writes). ARCXE_DOOR_SCANOUT: below.
 * ------------------------------------------------------------------------------------------------------------- */

#define ARCXE_DOOR_AGDC             0x41580010u /* struct in: arcxe_door_agdc + bytes; struct out: the same + answer */
#define ARCXE_DOOR_AGDC_DIRECT      0x80000000u /* in the attribute: ask the object's own method, not through Apple's base class */
#define ARCXE_DOOR_MARK             0x41580011u /* scalars in: surface ID, 1 or 0 (mark, unmark); out: an errno value,
                                                 * and, where a second is asked for with a mark, what the pipe
                                                 * will do with the surface: ARCXE_PIPE_MARK_* */
/* Scalars in: surface ID, the card's address of the buffer that holds its frame in the caller's address space
 * (0: the surface has no such buffer any more), width, height, bytes a row. Out: an errno value. Only the display
 * pipe's own process is listened to, and only with display-flip=1; anybody else is "unsupported". */
#define ARCXE_DOOR_SCANOUT          0x41580013u /* (0x41580012 is the one-shot grant: arcxe_metal.h) */
#define ARCXE_DOOR_MAX              0x2000u

struct arcxe_door_agdc {
    uint32_t attribute;
    uint32_t in_bytes;              /* how many bytes after this head go in */
    uint32_t out_bytes;             /* how large an answer is asked for; out: how large it is */
    uint32_t result;                /* out: the IOKit return code of the attribute call */
};

#endif
