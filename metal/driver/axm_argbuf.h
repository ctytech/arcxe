/* SPDX-License-Identifier: MIT */
/*
 * Argument buffers, as far as they are arithmetic: the numbers textures and samplers go by, and where each member
 * of an argument buffer lies in its bytes.
 *
 *   What an argument buffer holds. A Metal function may take a struct of textures, samplers, pointers to buffers
 *   and plain values as one buffer argument. The bytes of that buffer are what Apple's compiler lays the struct
 *   out as: eight bytes for each texture, sampler and pointer, the plain values as in C. The shaders the
 *   translator makes read those bytes on the card: a texture's eight bytes are a number whose low 17 bits index
 *   the heap of all textures (axm_vk.h), a sampler's low 11 bits index the heap's samplers, and a pointer's eight
 *   bytes are the buffer's address on the card. So the number a texture or sampler goes by (Metal's
 *   gpuResourceID) is its slot in the heap, and a buffer's (gpuAddress) is where the card sees it.
 *
 *   axm_ids        which slots of the heap are taken. A slot is not handed out again before every other free one
 *                  has been: a number left in a buffer after its texture is gone then names nothing for as long
 *                  as can be.
 *   axm_id_*       a slot as the eight bytes, with a mark in the upper half that says "texture" or "sampler"
 *                  (the shaders mask it away; the driver, where it reads a buffer's bytes itself, tells by it
 *                  that the eight bytes are what it handed out).
 *   axm_arg_layout the members of an argument buffer: which argument index ([[id(n)]]) is what kind of thing and
 *                  where it lies. From what Metal's library says of the function (offsets given), or from a
 *                  program's list of descriptors (placed here, in the order of their indices, as C places the
 *                  members of a struct).
 *
 * Plain C, no Metal and no Vulkan in it, so the host tests run it (tests/host/test_metal4.h).
 */
#ifndef AXM_ARGBUF_H
#define AXM_ARGBUF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* --- slots ---------------------------------------------------------------------------------------------------- */

struct axm_ids {
    uint64_t *taken;            /* a bit per slot */
    uint32_t slots;             /* how many there are */
    uint32_t first;             /* the lowest that is handed out (those below are the driver's own) */
    uint32_t next;              /* where the search for a free one begins */
    uint32_t used;              /* how many are taken */
};

/* 0, or -1 (no memory, or no slot to hand out). */
static inline int axm_ids_init(struct axm_ids *ids, uint32_t slots, uint32_t first)
{
    memset(ids, 0, sizeof(*ids));
    if (!first || first >= slots)
        return -1;
    ids->taken = calloc((size_t)slots / 64 + 1, sizeof(*ids->taken));
    if (!ids->taken)
        return -1;
    ids->slots = slots;
    ids->first = first;
    ids->next = first;
    return 0;
}

static inline void axm_ids_free(struct axm_ids *ids)
{
    free(ids->taken);
    memset(ids, 0, sizeof(*ids));
}

static inline bool axm_ids_taken(const struct axm_ids *ids, uint32_t slot)
{
    return ids->taken && slot < ids->slots && (ids->taken[slot / 64] >> (slot % 64) & 1);
}

/* A free slot, taken; 0 if there is none. */
static inline uint32_t axm_ids_take(struct axm_ids *ids)
{
    if (!ids->taken || ids->used >= ids->slots - ids->first)
        return 0;
    for (uint32_t tried = 0; tried < ids->slots - ids->first; tried++) {
        const uint32_t slot = ids->next;

        ids->next = slot + 1 >= ids->slots ? ids->first : slot + 1;
        if (!(ids->taken[slot / 64] >> (slot % 64) & 1)) {
            ids->taken[slot / 64] |= (uint64_t)1 << (slot % 64);
            ids->used++;
            return slot;
        }
    }
    return 0;
}

/* Gives a slot back; false if it was not taken (then nothing changes). */
static inline bool axm_ids_give(struct axm_ids *ids, uint32_t slot)
{
    if (slot < ids->first || !axm_ids_taken(ids, slot))
        return false;
    ids->taken[slot / 64] &= ~((uint64_t)1 << (slot % 64));
    ids->used--;
    return true;
}

/* --- a slot as the eight bytes of an argument buffer ----------------------------------------------------------- */

#define AXM_ID_TEXTURE  0x41580001u     /* the upper half of a texture's number */
#define AXM_ID_SAMPLER  0x41580002u     /* and of a sampler's */

static inline uint64_t axm_id_make(uint32_t mark, uint32_t slot)
{
    return slot ? (uint64_t)mark << 32 | slot : 0;      /* (nothing has the number 0: it is Metal's "no texture") */
}

/* The slot a number names, if it is one this driver handed out for that kind of thing; else 0. */
static inline uint32_t axm_id_slot(uint64_t id, uint32_t mark, uint32_t slots)
{
    const uint32_t slot = (uint32_t)id;

    return (uint32_t)(id >> 32) == mark && slot < slots ? slot : 0;
}

/* The eight bytes at `offset` of a buffer's `len` bytes; 0 if they are not all inside it. */
static inline uint64_t axm_id_read(const void *bytes, uint64_t len, uint64_t offset)
{
    uint64_t id = 0;

    if (!bytes || offset > len || len - offset < sizeof(id))
        return 0;
    memcpy(&id, (const uint8_t *)bytes + offset, sizeof(id));
    return id;
}

/* --- where the members of an argument buffer lie --------------------------------------------------------------- */

enum { AXM_ARG_NONE = 0, AXM_ARG_TEXTURE, AXM_ARG_SAMPLER, AXM_ARG_BUFFER, AXM_ARG_CONSTANT };

#define AXM_ARG_UNPLACED    UINT64_MAX      /* an offset that axm_arg_place is to choose */
#define AXM_ARG_MAX_MEMBERS 4096
#define AXM_ARG_MAX_BYTES   ((uint64_t)1 << 32)

struct axm_arg_member {
    uint32_t index;             /* the argument index of its first element */
    uint32_t count;             /* 1; an array's length: its elements have the indices index .. index + count - 1 */
    uint32_t size, align;       /* of one element, in bytes (8 and 8 for a texture, a sampler, a pointer) */
    uint32_t stride;            /* from one element to the next */
    uint64_t offset;
    uint8_t kind;               /* AXM_ARG_* */
};

struct axm_arg_layout {
    struct axm_arg_member *m;
    uint32_t n, cap;
    uint64_t length;            /* the bytes one argument buffer of this layout takes */
    uint32_t align;
};

static inline void axm_arg_free(struct axm_arg_layout *l)
{
    free(l->m);
    memset(l, 0, sizeof(*l));
}

static inline bool axm_arg_pow2_(uint32_t x) { return x && !(x & (x - 1)); }

/*
 * One member more. `offset` is where it lies, or AXM_ARG_UNPLACED. 0, or -1: a member of no size or length, an
 * alignment that is no power of two, indices that some other member has, bytes beyond what a buffer can be, or no
 * memory. A layout is all placed or all unplaced; mixing is refused.
 */
static inline int axm_arg_add(struct axm_arg_layout *l, uint8_t kind, uint32_t index, uint32_t count, uint32_t size, uint32_t align,
                              uint64_t offset)
{
    struct axm_arg_member *m;
    uint64_t stride, bytes;

    if (kind < AXM_ARG_TEXTURE || kind > AXM_ARG_CONSTANT || !count || !size || !axm_arg_pow2_(align) || count > UINT32_MAX - index ||
        l->n >= AXM_ARG_MAX_MEMBERS)
        return -1;
    stride = ((uint64_t)size + align - 1) & ~((uint64_t)align - 1);
    bytes = stride * (count - 1) + size;
    if (stride > UINT32_MAX || bytes > AXM_ARG_MAX_BYTES || (offset != AXM_ARG_UNPLACED && offset > AXM_ARG_MAX_BYTES - bytes))
        return -1;
    for (uint32_t i = 0; i < l->n; i++) {
        const struct axm_arg_member *o = &l->m[i];

        if (index < o->index + o->count && o->index < index + count)
            return -1;
        if ((o->offset == AXM_ARG_UNPLACED) != (offset == AXM_ARG_UNPLACED))
            return -1;
    }
    if (l->n == l->cap) {
        const uint32_t cap = l->cap ? l->cap * 2 : 16;
        struct axm_arg_member *grown = realloc(l->m, cap * sizeof(*grown));

        if (!grown)
            return -1;
        l->m = grown;
        l->cap = cap;
    }
    m = &l->m[l->n++];
    m->index = index;
    m->count = count;
    m->size = size;
    m->align = align;
    m->stride = (uint32_t)stride;
    m->offset = offset;
    m->kind = kind;
    return 0;
}

/*
 * Ends the layout: members without a place are put behind each other in the order of their argument indices, each
 * at the next multiple of its alignment, as a C compiler lays out a struct (and as Apple's compiler lays out the
 * struct a function declares, if its members are declared in that order). The whole is as long as its last byte,
 * rounded up to the largest alignment. 0, or -1 if it would be longer than a buffer can be.
 */
static inline int axm_arg_place(struct axm_arg_layout *l)
{
    uint64_t end = 0;
    uint32_t align = 1;

    /* in the order of the indices (few members: sorted by insertion) */
    for (uint32_t i = 1; i < l->n; i++) {
        const struct axm_arg_member m = l->m[i];
        uint32_t k = i;

        while (k && l->m[k - 1].index > m.index) {
            l->m[k] = l->m[k - 1];
            k--;
        }
        l->m[k] = m;
    }
    for (uint32_t i = 0; i < l->n; i++) {
        struct axm_arg_member *m = &l->m[i];
        const uint64_t bytes = (uint64_t)m->stride * (m->count - 1) + m->size;

        if (m->offset == AXM_ARG_UNPLACED) {
            const uint64_t at = (end + m->align - 1) & ~((uint64_t)m->align - 1);

            if (at > AXM_ARG_MAX_BYTES - bytes)
                return -1;
            m->offset = at;
        }
        if (m->offset + bytes > end)
            end = m->offset + bytes;
        if (m->align > align)
            align = m->align;
    }
    /* (no member ends beyond the limit, and the limit is a multiple of every alignment: nor does the whole) */
    end = (end + align - 1) & ~((uint64_t)align - 1);
    l->length = end;
    l->align = align;
    return 0;
}

/* The member that has argument index `index`, and which of its elements that is; NULL if none has it. */
static inline const struct axm_arg_member *axm_arg_find(const struct axm_arg_layout *l, uint32_t index, uint32_t *element)
{
    for (uint32_t i = 0; i < l->n; i++) {
        const struct axm_arg_member *m = &l->m[i];

        if (index >= m->index && index - m->index < m->count) {
            if (element)
                *element = index - m->index;
            return m;
        }
    }
    return NULL;
}

/* Where element `element` of a member lies in the argument buffer. */
static inline uint64_t axm_arg_offset(const struct axm_arg_member *m, uint32_t element)
{
    return m->offset + (uint64_t)m->stride * element;
}

/*
 * What a Metal data type (MTLDataType's values) is as a member of an argument buffer: its kind, and for a plain
 * value its size and alignment in bytes as the Metal Shading Language defines them (a vector of three is as large
 * as one of four; a matrix is columns of such vectors). AXM_ARG_NONE for a type that is none of these (a struct or
 * an array, which have types of their own to be asked, and what this driver has not: pipeline states, function
 * tables, acceleration structures).
 */
static inline uint8_t axm_arg_type(uint32_t type, uint32_t *size, uint32_t *align)
{
    /* per family of scalar: the first value of its four (scalar, 2, 3, 4), and a scalar's bytes */
    static const struct { uint32_t first, bytes; } vectors[] = {
        { 3, 4 },   /* float */     { 16, 2 },  /* half */      { 29, 4 },  /* int */       { 33, 4 },  /* uint */
        { 37, 2 },  /* short */     { 41, 2 },  /* ushort */    { 45, 1 },  /* char */      { 49, 1 },  /* uchar */
        { 53, 1 },  /* bool */      { 81, 8 },  /* long */      { 85, 8 },  /* ulong */     { 121, 2 }, /* bfloat */
    };
    /* matrices, columns x rows: float 7 .. 15, half 20 .. 28, in the order 2x2 2x3 2x4 3x2 3x3 3x4 4x2 4x3 4x4 */
    static const struct { uint32_t first, bytes; } matrices[] = { { 7, 4 }, { 20, 2 } };

    *size = *align = 0;
    if (type == 58 || type == 59 || type == 60) {       /* texture, sampler, pointer */
        *size = *align = 8;
        return type == 58 ? AXM_ARG_TEXTURE : type == 59 ? AXM_ARG_SAMPLER : AXM_ARG_BUFFER;
    }
    for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
        if (type >= vectors[i].first && type < vectors[i].first + 4) {
            const uint32_t n = type - vectors[i].first + 1;

            *size = *align = vectors[i].bytes * (n == 3 ? 4 : n);
            return AXM_ARG_CONSTANT;
        }
    }
    for (size_t i = 0; i < sizeof(matrices) / sizeof(matrices[0]); i++) {
        if (type >= matrices[i].first && type < matrices[i].first + 9) {
            const uint32_t columns = (type - matrices[i].first) / 3 + 2, rows = (type - matrices[i].first) % 3 + 2;

            *align = matrices[i].bytes * (rows == 3 ? 4 : rows);
            *size = *align * columns;
            return AXM_ARG_CONSTANT;
        }
    }
    return AXM_ARG_NONE;
}

#endif
