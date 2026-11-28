/* SPDX-License-Identifier: MIT */
/*
 * What a Metal heap keeps of its memory: which ranges are taken. A heap is one allocation on the card; its
 * buffers and textures are placed in it, by the heap (MTLHeapTypeAutomatic: first fit, at the lowest place that
 * is aligned and free) or by the program (MTLHeapTypePlacement: where it says, and ranges may then lie on each
 * other: that is what a placement heap is for).
 *
 * Plain C, no Metal and no Vulkan in it, so the host tests run it (tests/host/test_metal3.h).
 */
#ifndef AXM_HEAP_H
#define AXM_HEAP_H

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct axm_heap_range {
    uint64_t offset, size;
};

struct axm_heap {
    uint64_t size;
    uint32_t n, cap;
    struct axm_heap_range *r;       /* the taken ranges, by rising offset (ranges a program placed may overlap) */
};

static inline void axm_heap_init(struct axm_heap *h, uint64_t size)
{
    memset(h, 0, sizeof(*h));
    h->size = size;
}

static inline void axm_heap_fini(struct axm_heap *h)
{
    free(h->r);
    memset(h, 0, sizeof(*h));
}

/* a multiple of align (a power of two, or 1) that is not below v; UINT64_MAX if there is none */
static inline uint64_t axm_heap_up_(uint64_t v, uint64_t align)
{
    if (align < 2)
        return v;
    if (v > UINT64_MAX - (align - 1))
        return UINT64_MAX;
    return (v + align - 1) & ~(align - 1);
}

/* Notes [offset, offset + size) as taken, keeping the order. 0, or -1 without memory. */
static inline int axm_heap_take_(struct axm_heap *h, uint64_t offset, uint64_t size)
{
    uint32_t at = 0;

    if (h->n == h->cap) {
        const uint32_t cap = h->cap ? h->cap * 2 : 16;
        struct axm_heap_range *grown = cap > h->cap ? realloc(h->r, cap * sizeof(*grown)) : NULL;

        if (!grown)
            return -1;
        h->r = grown;
        h->cap = cap;
    }
    while (at < h->n && h->r[at].offset <= offset)
        at++;
    memmove(&h->r[at + 1], &h->r[at], (h->n - at) * sizeof(*h->r));
    h->r[at].offset = offset;
    h->r[at].size = size;
    h->n++;
    return 0;
}

/*
 * The lowest place for `size` bytes aligned to `align` (a power of two) that no taken range touches. 0 and the
 * place, or -1: nothing free that is large enough, a size of nothing, an alignment that is no power of two.
 */
static inline int axm_heap_alloc(struct axm_heap *h, uint64_t size, uint64_t align, uint64_t *offset)
{
    uint64_t at = 0;

    if (!size || size > h->size || (align & (align - 1)))
        return -1;
    /* (the ranges are in order of their starts: a place below a range's end is moved behind it) */
    for (uint32_t i = 0; i < h->n; i++) {
        const uint64_t start = h->r[i].offset, end = start + h->r[i].size;

        at = axm_heap_up_(at, align);
        if (at <= h->size - size && at + size <= start)
            break;                          /* it fits before this range */
        if (end > at)
            at = end;
    }
    at = axm_heap_up_(at, align);
    if (at > h->size - size)
        return -1;
    if (axm_heap_take_(h, at, size))
        return -1;
    *offset = at;
    return 0;
}

/* A range where the program says (a placement heap): it must lie in the heap; it may lie on others. */
static inline int axm_heap_place(struct axm_heap *h, uint64_t offset, uint64_t size)
{
    if (!size || offset > h->size || size > h->size - offset)
        return -1;
    return axm_heap_take_(h, offset, size);
}

/* Gives the range that begins at `offset` and is `size` long back. True if there was one. */
static inline bool axm_heap_free(struct axm_heap *h, uint64_t offset, uint64_t size)
{
    for (uint32_t i = 0; i < h->n; i++) {
        if (h->r[i].offset == offset && h->r[i].size == size) {
            memmove(&h->r[i], &h->r[i + 1], (h->n - i - 1) * sizeof(*h->r));
            h->n--;
            return true;
        }
    }
    return false;
}

/* The bytes that are taken: each byte once, however many ranges lie on it. */
static inline uint64_t axm_heap_used(const struct axm_heap *h)
{
    uint64_t used = 0, upto = 0;

    for (uint32_t i = 0; i < h->n; i++) {
        const uint64_t start = h->r[i].offset > upto ? h->r[i].offset : upto, end = h->r[i].offset + h->r[i].size;

        if (end > start) {
            used += end - start;
            upto = end;
        }
    }
    return used;
}

/* The most bytes one new range aligned to `align` could have. */
static inline uint64_t axm_heap_largest(const struct axm_heap *h, uint64_t align)
{
    uint64_t best = 0, at = 0;

    if (align & (align - 1))
        return 0;
    for (uint32_t i = 0; i <= h->n; i++) {
        const uint64_t start = i < h->n ? h->r[i].offset : h->size, from = axm_heap_up_(at, align);

        if (from < start && start - from > best)
            best = start - from;
        if (i < h->n && h->r[i].offset + h->r[i].size > at)
            at = h->r[i].offset + h->r[i].size;
    }
    return best;
}

#endif
