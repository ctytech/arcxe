/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the plain C that came with argument buffers (docs/HOW-IT-WORKS.md section 8):
 *
 *   axm_argbuf.h      which slots of the heap of all textures are taken (axm_ids), a slot as the eight bytes of an
 *                     argument buffer (axm_id_*), and where the members of an argument buffer lie (axm_arg_*)
 *   axm_bind_build    the heap as a set of its own, the members of an argument buffer that the translator leaves
 *                     in a function's own set, and the table of buffer addresses
 *
 * Included by test_core.c after test_metal3.h, whose helpers it uses (spv_scan, refl_add, bind_at, guarded_copy).
 */
#include "axm_argbuf.h"
#include "spirv_probe3.h"

/* --- slots ------------------------------------------------------------------------------------------------------ */

static void test_metal_ids(void)
{
    enum { SLOTS = 200, FIRST = 6 };
    struct axm_ids ids;
    bool mine[SLOTS];
    uint32_t have = 0, seed = 12345;

    /* nothing to hand out: refused */
    CHECK(axm_ids_init(&ids, SLOTS, 0) < 0 && axm_ids_init(&ids, SLOTS, SLOTS) < 0 && axm_ids_init(&ids, 4, 9) < 0);
    CHECK(axm_ids_take(&ids) == 0 && !axm_ids_taken(&ids, 7) && !axm_ids_give(&ids, 7));
    CHECK(axm_ids_init(&ids, SLOTS, FIRST) == 0 && ids.used == 0);
    /* (the map has a bit for every slot: measured against the block the allocator gave) */
    CHECK(ids.taken && malloc_size(ids.taken) >= ((size_t)SLOTS + 63) / 64 * sizeof(uint64_t));
    /* the first slots are never handed out; the others once each, in order, and then none */
    memset(mine, 0, sizeof(mine));
    for (uint32_t i = FIRST; i < SLOTS; i++) {
        const uint32_t slot = axm_ids_take(&ids);

        CHECK(slot == i && axm_ids_taken(&ids, slot));
        if (slot >= FIRST && slot < SLOTS)
            mine[slot] = true;
    }
    CHECK(ids.used == SLOTS - FIRST && axm_ids_take(&ids) == 0 && ids.used == SLOTS - FIRST);
    for (uint32_t i = 0; i < FIRST; i++)
        CHECK(!axm_ids_taken(&ids, i) && !axm_ids_give(&ids, i));
    CHECK(!axm_ids_taken(&ids, SLOTS) && !axm_ids_taken(&ids, SLOTS + 64) && !axm_ids_taken(&ids, UINT32_MAX));
    CHECK(!axm_ids_give(&ids, SLOTS) && !axm_ids_give(&ids, UINT32_MAX));
    /* one given back is the one handed out next, since it is the only one; given back twice it is refused */
    CHECK(axm_ids_give(&ids, 77) && !axm_ids_taken(&ids, 77) && ids.used == SLOTS - FIRST - 1 && !axm_ids_give(&ids, 77));
    CHECK(axm_ids_take(&ids) == 77 && ids.used == SLOTS - FIRST);
    /* a slot is not handed out again before every other free one has been: with three free, the one given back
     * last comes last if the search stands behind it */
    CHECK(axm_ids_give(&ids, 80) && axm_ids_give(&ids, 100) && axm_ids_give(&ids, 78));
    CHECK(axm_ids_take(&ids) == 78 && axm_ids_give(&ids, 78));
    CHECK(axm_ids_take(&ids) == 80 && axm_ids_take(&ids) == 100 && axm_ids_take(&ids) == 78);
    /* behind the last slot the search goes on at the first that is handed out, not at 0 */
    CHECK(axm_ids_give(&ids, SLOTS - 1) && axm_ids_give(&ids, FIRST));
    CHECK(axm_ids_take(&ids) == SLOTS - 1 && axm_ids_take(&ids) == FIRST && axm_ids_take(&ids) == 0);
    /* a made-up order of takes and gives, against a list the test keeps itself */
    have = SLOTS - FIRST;
    for (unsigned int step = 0; step < 20000; step++) {
        seed = seed * 1103515245u + 12345u;
        const uint32_t pick = (seed >> 8) % SLOTS;

        if ((seed >> 4) & 1) {
            const uint32_t slot = axm_ids_take(&ids);

            if (have == SLOTS - FIRST) {
                CHECK(slot == 0);
            } else {
                CHECK(slot >= FIRST && slot < SLOTS && !mine[slot]);
                if (slot >= FIRST && slot < SLOTS) {
                    mine[slot] = true;
                    have++;
                }
            }
        } else {
            const bool was = pick >= FIRST && mine[pick];

            CHECK(axm_ids_give(&ids, pick) == was);
            if (was) {
                mine[pick] = false;
                have--;
            }
        }
        if (ids.used != have) {
            CHECK(ids.used == have);
            break;
        }
    }
    for (uint32_t i = 0; i < SLOTS; i++)
        if (axm_ids_taken(&ids, i) != mine[i]) {
            CHECK(axm_ids_taken(&ids, i) == mine[i]);
            break;
        }
    axm_ids_free(&ids);
    CHECK(ids.taken == NULL && ids.slots == 0 && axm_ids_take(&ids) == 0);
    /* as many slots as the heap has: the last one is handed out, the one behind it is not there */
    CHECK(axm_ids_init(&ids, 131072, 6) == 0);
    for (uint32_t i = 6; i < 131072; i++)
        if (axm_ids_take(&ids) != i) {
            CHECK(false);
            break;
        }
    CHECK(ids.used == 131066 && axm_ids_taken(&ids, 131071) && !axm_ids_taken(&ids, 131072) && axm_ids_take(&ids) == 0);
    axm_ids_free(&ids);
    /* (130 slots are two words of the map and two bits of a third: the block the allocator gives for two words
     * holds no third) */
    CHECK(axm_ids_init(&ids, 130, 1) == 0 && malloc_size(ids.taken) >= 3 * sizeof(uint64_t));
    axm_ids_free(&ids);
    /* a slot count that is a multiple of 64, and one that is one more: the bit of the last slot is the map's own */
    for (uint32_t slots = 64; slots <= 65; slots++) {
        CHECK(axm_ids_init(&ids, slots, 1) == 0);
        for (uint32_t i = 1; i < slots; i++)
            CHECK(axm_ids_take(&ids) == i);
        CHECK(axm_ids_take(&ids) == 0 && axm_ids_taken(&ids, slots - 1) && axm_ids_give(&ids, slots - 1) && axm_ids_take(&ids) == slots - 1);
        axm_ids_free(&ids);
    }
}

static void test_metal_id_bytes(void)
{
    static const u8 bytes[24] = { 0x06, 0x00, 0x00, 0x00, 0x01, 0x00, 0x58, 0x41,      /* a texture's number, slot 6 */
                                  0xff, 0x07, 0x00, 0x00, 0x02, 0x00, 0x58, 0x41,      /* a sampler's, slot 2047 */
                                  0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88 };
    void *base = NULL;
    size_t mapped = 0;

    /* a number is the slot with the mark of its kind above it; no slot, no number */
    CHECK(axm_id_make(AXM_ID_TEXTURE, 6) == 0x4158000100000006ull && axm_id_make(AXM_ID_SAMPLER, 2047) == 0x41580002000007ffull);
    CHECK(axm_id_make(AXM_ID_TEXTURE, 0) == 0 && axm_id_make(AXM_ID_SAMPLER, 0) == 0);
    CHECK(AXM_ID_TEXTURE != AXM_ID_SAMPLER);
    /* what the shaders see of it: the slot, in the low 17 bits of a texture's and the low 11 of a sampler's */
    CHECK((axm_id_make(AXM_ID_TEXTURE, 131071) & 131071) == 131071 && (axm_id_make(AXM_ID_SAMPLER, 2047) & 2047) == 2047);
    CHECK((uint32_t)axm_id_make(AXM_ID_TEXTURE, 131071) == 131071);
    /* the slot of a number: only of this kind, only inside the heap */
    CHECK(axm_id_slot(0x4158000100000006ull, AXM_ID_TEXTURE, 131072) == 6);
    CHECK(axm_id_slot(0x4158000100000006ull, AXM_ID_SAMPLER, 2048) == 0);
    CHECK(axm_id_slot(0x41580002000007ffull, AXM_ID_SAMPLER, 2048) == 2047 && axm_id_slot(0x4158000200000800ull, AXM_ID_SAMPLER, 2048) == 0);
    CHECK(axm_id_slot(0x415800010001ffffull, AXM_ID_TEXTURE, 131072) == 131071 && axm_id_slot(0x4158000100020000ull, AXM_ID_TEXTURE, 131072) == 0);
    CHECK(axm_id_slot(6, AXM_ID_TEXTURE, 131072) == 0 && axm_id_slot(0, AXM_ID_TEXTURE, 131072) == 0);
    CHECK(axm_id_slot(0x4158000100000000ull, AXM_ID_TEXTURE, 131072) == 0);
    CHECK(axm_id_slot(0xffffffff00000006ull, AXM_ID_TEXTURE, 131072) == 0);
    /* (every bit of the mark counts: one that differs in its lowest bit alone is no number) */
    CHECK(axm_id_slot(0x4158000000000006ull, AXM_ID_TEXTURE, 131072) == 0 && axm_id_slot(0x4158000300000006ull, AXM_ID_SAMPLER, 2048) == 0);
    CHECK(axm_id_slot(0xc158000100000006ull, AXM_ID_TEXTURE, 131072) == 0);
    for (uint32_t slot = 1; slot < 131072; slot += 977)
        CHECK(axm_id_slot(axm_id_make(AXM_ID_TEXTURE, slot), AXM_ID_TEXTURE, 131072) == slot);
    /* eight bytes of a buffer, the low byte first; none unless all eight are inside it */
    CHECK(axm_id_read(bytes, sizeof(bytes), 0) == 0x4158000100000006ull && axm_id_read(bytes, sizeof(bytes), 8) == 0x41580002000007ffull);
    CHECK(axm_id_read(bytes, sizeof(bytes), 16) == 0x8877665544332211ull && axm_id_read(bytes, sizeof(bytes), 3) == 0x0007ff4158000100ull);
    CHECK(axm_id_read(bytes, sizeof(bytes), 17) == 0 && axm_id_read(bytes, sizeof(bytes), 24) == 0 && axm_id_read(bytes, sizeof(bytes), 25) == 0);
    CHECK(axm_id_read(bytes, 7, 0) == 0 && axm_id_read(bytes, 8, 0) == 0x4158000100000006ull && axm_id_read(bytes, 8, 1) == 0);
    CHECK(axm_id_read(bytes, sizeof(bytes), UINT64_MAX) == 0 && axm_id_read(bytes, sizeof(bytes), UINT64_MAX - 3) == 0);
    CHECK(axm_id_read(NULL, 64, 0) == 0 && axm_id_read(bytes, 0, 0) == 0);
    /* at every offset of a buffer that ends at a page that cannot be read */
    for (size_t len = 0; len <= sizeof(bytes); len++) {
        const u8 *copy = guarded_copy(bytes, len, &base, &mapped);

        if (!copy) {
            CHECK(copy != NULL);
            break;
        }
        for (uint64_t offset = 0; offset <= sizeof(bytes) + 2; offset++) {
            uint64_t want = 0;

            if (offset + 8 <= len)
                memcpy(&want, bytes + offset, 8);
            if (axm_id_read(copy, len, offset) != want) {
                CHECK(axm_id_read(copy, len, offset) == want);
                break;
            }
        }
        munmap(base, mapped);
    }
}

/* --- where the members of an argument buffer lie ------------------------------------------------------------------ */

/* struct Wide of tools/metal/amt_argbuf.m, as a list of descriptors says it: (kind, argument index, array length,
 * size, alignment), and where Apple's device puts each (measured through its encoder: "layout") */
struct m4_member {
    uint8_t kind;
    uint32_t index, count, size, align, offset;
};
static const struct m4_member m4_wide[] = {
    { AXM_ARG_TEXTURE, 0, 1, 8, 8, 0 },    { AXM_ARG_SAMPLER, 1, 1, 8, 8, 8 },     { AXM_ARG_BUFFER, 2, 1, 8, 8, 16 },
    { AXM_ARG_CONSTANT, 3, 1, 4, 4, 24 },  { AXM_ARG_TEXTURE, 4, 3, 8, 8, 32 },    { AXM_ARG_SAMPLER, 7, 2, 8, 8, 56 },
    { AXM_ARG_CONSTANT, 9, 1, 16, 16, 80 }, { AXM_ARG_BUFFER, 10, 1, 8, 8, 96 },   { AXM_ARG_CONSTANT, 11, 1, 1, 1, 104 },
    { AXM_ARG_CONSTANT, 12, 1, 16, 16, 112 },
};
#define M4_WIDE (sizeof(m4_wide) / sizeof(m4_wide[0]))

/* The layout of struct Wide with its members added in the order `order` names, placed here or as given. */
static int m4_wide_layout(struct axm_arg_layout *l, const unsigned int *order, bool placed)
{
    memset(l, 0, sizeof(*l));
    for (unsigned int i = 0; i < M4_WIDE; i++) {
        const struct m4_member *m = &m4_wide[order ? order[i] : i];

        if (axm_arg_add(l, m->kind, m->index, m->count, m->size, m->align, placed ? m->offset : AXM_ARG_UNPLACED))
            return -1;
    }
    return axm_arg_place(l);
}

static void test_metal_arg_layout(void)
{
    static const unsigned int backwards[M4_WIDE] = { 9, 8, 7, 6, 5, 4, 3, 2, 1, 0 }, mixed[M4_WIDE] = { 4, 0, 9, 2, 7, 1, 8, 3, 6, 5 };
    /* where each argument index of struct Wide lies (the three textures and two samplers of the arrays one by one) */
    static const uint32_t at[13] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 104, 112 };
    static const uint8_t kinds[13] = { AXM_ARG_TEXTURE, AXM_ARG_SAMPLER, AXM_ARG_BUFFER, AXM_ARG_CONSTANT, AXM_ARG_TEXTURE, AXM_ARG_TEXTURE,
                                       AXM_ARG_TEXTURE, AXM_ARG_SAMPLER, AXM_ARG_SAMPLER, AXM_ARG_CONSTANT, AXM_ARG_BUFFER, AXM_ARG_CONSTANT,
                                       AXM_ARG_CONSTANT };
    const unsigned int *orders[3] = { NULL, backwards, mixed };
    struct axm_arg_layout l;
    uint32_t element = 99;

    /* placed here, from descriptors in any order, and placed as a function's reflection gives it: the same, and
     * what Apple's device has (128 bytes, aligned to 16) */
    for (unsigned int pass = 0; pass < 6; pass++) {
        CHECK(m4_wide_layout(&l, orders[pass % 3], pass >= 3) == 0);
        CHECK(l.n == M4_WIDE && l.length == 128 && l.align == 16);
        for (uint32_t index = 0; index < 13; index++) {
            const struct axm_arg_member *m = axm_arg_find(&l, index, &element);

            CHECK(m != NULL && m->kind == kinds[index] && axm_arg_offset(m, element) == at[index]);
        }
        CHECK(axm_arg_find(&l, 13, &element) == NULL && axm_arg_find(&l, UINT32_MAX, &element) == NULL);
        /* an array: the member of its first index, and which element */
        CHECK(axm_arg_find(&l, 6, &element) == axm_arg_find(&l, 4, NULL) && element == 2);
        CHECK(axm_arg_find(&l, 8, &element) == axm_arg_find(&l, 7, NULL) && element == 1);
        CHECK(axm_arg_find(&l, 3, &element) != NULL && element == 0);
        axm_arg_free(&l);
        CHECK(l.m == NULL && l.n == 0);
    }
    /* no members: no bytes */
    memset(&l, 0, sizeof(l));
    CHECK(axm_arg_place(&l) == 0 && l.length == 0 && l.align == 1 && axm_arg_find(&l, 0, NULL) == NULL);
    /* one byte: one byte; a byte and then eight bytes aligned to eight: sixteen */
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 0, 1, 1, 1, AXM_ARG_UNPLACED) == 0 && axm_arg_place(&l) == 0 && l.length == 1 && l.align == 1);
    axm_arg_free(&l);
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 0, 1, 1, 1, AXM_ARG_UNPLACED) == 0 && axm_arg_add(&l, AXM_ARG_TEXTURE, 1, 1, 8, 8, AXM_ARG_UNPLACED) == 0);
    CHECK(axm_arg_place(&l) == 0 && l.length == 16 && l.align == 8 && l.m[1].offset == 8);
    axm_arg_free(&l);
    /* an array of values whose size is no multiple of their alignment: each at the next multiple (three of a
     * 12-byte value aligned to 8 take 16 + 16 + 12 bytes, rounded up to 48) */
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 5, 3, 12, 8, AXM_ARG_UNPLACED) == 0 && axm_arg_place(&l) == 0);
    CHECK(l.m[0].stride == 16 && l.length == 48 && axm_arg_offset(&l.m[0], 2) == 32 && axm_arg_find(&l, 7, &element) && element == 2);
    CHECK(axm_arg_find(&l, 4, NULL) == NULL && axm_arg_find(&l, 8, NULL) == NULL);
    axm_arg_free(&l);
    /* members with places: the length is the last byte, rounded up to the largest alignment, whatever the order */
    CHECK(axm_arg_add(&l, AXM_ARG_BUFFER, 1, 1, 8, 8, 40) == 0 && axm_arg_add(&l, AXM_ARG_CONSTANT, 0, 1, 4, 4, 0) == 0);
    CHECK(axm_arg_place(&l) == 0 && l.length == 48 && l.align == 8 && l.m[0].index == 0 && l.m[1].offset == 40);
    axm_arg_free(&l);
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 0, 1, 3, 1, 61) == 0 && axm_arg_add(&l, AXM_ARG_TEXTURE, 1, 1, 8, 8, 8) == 0);
    CHECK(axm_arg_place(&l) == 0 && l.length == 64 && l.align == 8);
    axm_arg_free(&l);

    /* what is refused: no kind, no count, no size, an alignment that is none, indices that wrap */
    CHECK(axm_arg_add(&l, AXM_ARG_NONE, 0, 1, 8, 8, 0) < 0 && axm_arg_add(&l, AXM_ARG_CONSTANT + 1, 0, 1, 8, 8, 0) < 0);
    CHECK(axm_arg_add(&l, AXM_ARG_TEXTURE, 0, 0, 8, 8, 0) < 0 && axm_arg_add(&l, AXM_ARG_TEXTURE, 0, 1, 0, 8, 0) < 0);
    /* (an array of no members of one byte each: its bytes, counted as for an array, come out as exactly the limit) */
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 0, 0, 1, 1, 0) < 0 && axm_arg_add(&l, AXM_ARG_CONSTANT, 0, 0, 1, 1, AXM_ARG_UNPLACED) < 0);
    CHECK(axm_arg_add(&l, AXM_ARG_TEXTURE, 0, 1, 8, 0, 0) < 0 && axm_arg_add(&l, AXM_ARG_TEXTURE, 0, 1, 8, 12, 0) < 0);
    CHECK(axm_arg_add(&l, AXM_ARG_TEXTURE, UINT32_MAX, 2, 8, 8, 0) < 0 && axm_arg_add(&l, AXM_ARG_TEXTURE, UINT32_MAX - 1, 2, 8, 8, 0) < 0);
    CHECK(l.n == 0);
    CHECK(axm_arg_add(&l, AXM_ARG_TEXTURE, UINT32_MAX - 2, 2, 8, 8, 0) == 0 && axm_arg_find(&l, UINT32_MAX - 1, &element) && element == 1);
    axm_arg_free(&l);
    /* more bytes than a buffer can be: in one member, by its place, and when the members are placed */
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 0, UINT32_MAX, 8, 8, 0) < 0 && axm_arg_add(&l, AXM_ARG_CONSTANT, 0, 1 << 29, 8, 8, 0) == 0);
    axm_arg_free(&l);
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 0, (1u << 29) + 1, 8, 8, 0) < 0);
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 0, 1, 8, 8, AXM_ARG_MAX_BYTES - 8) == 0 && axm_arg_add(&l, AXM_ARG_CONSTANT, 1, 1, 8, 8, AXM_ARG_MAX_BYTES - 7) < 0);
    CHECK(axm_arg_place(&l) == 0 && l.length == AXM_ARG_MAX_BYTES);
    axm_arg_free(&l);
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 0, 1 << 28, 8, 8, AXM_ARG_UNPLACED) == 0 && axm_arg_add(&l, AXM_ARG_CONSTANT, 1 << 28, 1 << 28, 8, 8, AXM_ARG_UNPLACED) == 0);
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 1 << 29, 1, 1, 1, AXM_ARG_UNPLACED) == 0 && axm_arg_place(&l) < 0);
    axm_arg_free(&l);
    /* a size so large that its stride has no 32 bits */
    CHECK(axm_arg_add(&l, AXM_ARG_CONSTANT, 0, 1, UINT32_MAX, 2, 0) < 0 && l.n == 0);
    /* two members with an argument index in common, whichever comes first and wherever they meet */
    CHECK(axm_arg_add(&l, AXM_ARG_TEXTURE, 4, 3, 8, 8, AXM_ARG_UNPLACED) == 0);
    CHECK(axm_arg_add(&l, AXM_ARG_SAMPLER, 6, 1, 8, 8, AXM_ARG_UNPLACED) < 0 && axm_arg_add(&l, AXM_ARG_SAMPLER, 4, 1, 8, 8, AXM_ARG_UNPLACED) < 0);
    CHECK(axm_arg_add(&l, AXM_ARG_SAMPLER, 2, 3, 8, 8, AXM_ARG_UNPLACED) < 0 && axm_arg_add(&l, AXM_ARG_SAMPLER, 0, 100, 8, 8, AXM_ARG_UNPLACED) < 0);
    CHECK(axm_arg_add(&l, AXM_ARG_SAMPLER, 7, 1, 8, 8, AXM_ARG_UNPLACED) == 0 && axm_arg_add(&l, AXM_ARG_SAMPLER, 3, 1, 8, 8, AXM_ARG_UNPLACED) == 0 && l.n == 3);
    /* a layout is all placed or all to be placed */
    CHECK(axm_arg_add(&l, AXM_ARG_SAMPLER, 20, 1, 8, 8, 64) < 0 && l.n == 3);
    axm_arg_free(&l);
    CHECK(axm_arg_add(&l, AXM_ARG_SAMPLER, 20, 1, 8, 8, 64) == 0 && axm_arg_add(&l, AXM_ARG_SAMPLER, 21, 1, 8, 8, AXM_ARG_UNPLACED) < 0);
    axm_arg_free(&l);
    /* as many members as there may be, and not one more (the table grows on the way) */
    for (uint32_t i = 0; i < AXM_ARG_MAX_MEMBERS; i++)
        if (axm_arg_add(&l, AXM_ARG_TEXTURE, AXM_ARG_MAX_MEMBERS - 1 - i, 1, 8, 8, AXM_ARG_UNPLACED)) {
            CHECK(false);
            break;
        }
    CHECK(l.n == AXM_ARG_MAX_MEMBERS && axm_arg_add(&l, AXM_ARG_TEXTURE, AXM_ARG_MAX_MEMBERS, 1, 8, 8, AXM_ARG_UNPLACED) < 0);
    /* (the table has room for all of them: measured against the block the allocator gave) */
    CHECK(l.m && malloc_size(l.m) >= AXM_ARG_MAX_MEMBERS * sizeof(*l.m));
    CHECK(axm_arg_place(&l) == 0 && l.length == 8ull * AXM_ARG_MAX_MEMBERS);
    for (uint32_t i = 0; i < AXM_ARG_MAX_MEMBERS; i += 97) {
        const struct axm_arg_member *m = axm_arg_find(&l, i, NULL);

        CHECK(m && m->offset == 8ull * i);      /* (added backwards: placed in the order of the indices) */
    }
    axm_arg_free(&l);
}

static void test_metal_arg_types(void)
{
    /* Metal's data types by their numbers (MTLDataType.h), with the bytes and the alignment the Metal Shading
     * Language gives each: scalars, vectors of two, three (as four) and four, matrices as columns */
    static const struct { uint32_t type, size, align; } values[] = {
        { 3, 4, 4 },   { 4, 8, 8 },   { 5, 16, 16 }, { 6, 16, 16 },                                    /* float .. float4 */
        { 7, 16, 8 },  { 8, 32, 16 }, { 9, 32, 16 }, { 10, 24, 8 }, { 11, 48, 16 }, { 12, 48, 16 },    /* float2x2 .. 3x4 */
        { 13, 32, 8 }, { 14, 64, 16 }, { 15, 64, 16 },                                                 /* float4x2 .. 4x4 */
        { 16, 2, 2 },  { 17, 4, 4 },  { 18, 8, 8 },  { 19, 8, 8 },                                     /* half .. half4 */
        { 20, 8, 4 },  { 21, 16, 8 }, { 22, 16, 8 }, { 23, 12, 4 }, { 24, 24, 8 }, { 25, 24, 8 },      /* half2x2 .. 3x4 */
        { 26, 16, 4 }, { 27, 32, 8 }, { 28, 32, 8 },
        { 29, 4, 4 },  { 30, 8, 8 },  { 31, 16, 16 }, { 32, 16, 16 },                                  /* int */
        { 33, 4, 4 },  { 34, 8, 8 },  { 35, 16, 16 }, { 36, 16, 16 },                                  /* uint */
        { 37, 2, 2 },  { 38, 4, 4 },  { 39, 8, 8 },  { 40, 8, 8 },                                     /* short */
        { 41, 2, 2 },  { 42, 4, 4 },  { 43, 8, 8 },  { 44, 8, 8 },                                     /* ushort */
        { 45, 1, 1 },  { 46, 2, 2 },  { 47, 4, 4 },  { 48, 4, 4 },                                     /* char */
        { 49, 1, 1 },  { 50, 2, 2 },  { 51, 4, 4 },  { 52, 4, 4 },                                     /* uchar */
        { 53, 1, 1 },  { 54, 2, 2 },  { 55, 4, 4 },  { 56, 4, 4 },                                     /* bool */
        { 81, 8, 8 },  { 82, 16, 16 }, { 83, 32, 32 }, { 84, 32, 32 },                                 /* long */
        { 85, 8, 8 },  { 86, 16, 16 }, { 87, 32, 32 }, { 88, 32, 32 },                                 /* ulong */
        { 121, 2, 2 }, { 122, 4, 4 }, { 123, 8, 8 }, { 124, 8, 8 },                                    /* bfloat */
    };
    /* what is no plain value, texture, sampler or pointer */
    static const uint32_t none[] = { 0, 1, 2, 57, 61, 62, 77, 78, 79, 80, 89, 115, 116, 117, 118, 120, 125, 139, 140, 1000, UINT32_MAX };
    uint32_t size = 9, align = 9;
    bool known[141] = { false };

    for (unsigned int i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
        CHECK(axm_arg_type(values[i].type, &size, &align) == AXM_ARG_CONSTANT && size == values[i].size && align == values[i].align);
        known[values[i].type] = true;
    }
    CHECK(axm_arg_type(58, &size, &align) == AXM_ARG_TEXTURE && size == 8 && align == 8);
    CHECK(axm_arg_type(59, &size, &align) == AXM_ARG_SAMPLER && size == 8 && align == 8);
    CHECK(axm_arg_type(60, &size, &align) == AXM_ARG_BUFFER && size == 8 && align == 8);
    known[58] = known[59] = known[60] = true;
    for (unsigned int i = 0; i < sizeof(none) / sizeof(none[0]); i++)
        CHECK(axm_arg_type(none[i], &size, &align) == AXM_ARG_NONE && size == 0 && align == 0);
    /* and every other number up to the last Metal has is none of them */
    for (uint32_t type = 0; type <= 140; type++)
        if (!known[type] && axm_arg_type(type, &size, &align) != AXM_ARG_NONE) {
            CHECK(axm_arg_type(type, &size, &align) == AXM_ARG_NONE);
            break;
        }
    /* every value's size is a multiple of its alignment or smaller by a vector's padding only (a matrix of
     * columns of three: 3x2 is three columns of two, 24 bytes aligned to 8) */
    for (unsigned int i = 0; i < sizeof(values) / sizeof(values[0]); i++)
        CHECK(values[i].size % values[i].align == 0);
}

/* --- the tables: what an argument buffer brings ------------------------------------------------------------------- */

/* the reflection of probe_b, as spirv_probe3.h says */
static void m4_probe_reflection(struct axm_reflection *r)
{
    memset(r, 0, sizeof(*r));
    refl_add(r, AXM_RES_BUFFER, 2, 2);
    refl_add(r, AXM_RES_EMBEDDED_TEXTURE, 0, 32);
    r->b[r->n - 1].count = 3;
    r->b[r->n - 1].buffer_index = 2;
    r->b[r->n - 1].field_offset = 0;
    refl_add(r, AXM_RES_EMBEDDED_STORAGE_TEXTURE, 1, 481);
    r->b[r->n - 1].buffer_index = 2;
    r->b[r->n - 1].field_offset = 24;
    refl_add(r, AXM_RES_EMBEDDED_SAMPLER, 0, 160);
    r->b[r->n - 1].buffer_index = 2;
    r->b[r->n - 1].field_offset = 32;
    /* (the pointer: no descriptor) */
    r->b[r->n].res = AXM_RES_NONE;
    r->b[r->n].metal_index = 5;
    r->n++;
    refl_add(r, AXM_RES_ADDRESS_TABLE, 0, 640);
    r->dispatch = AXM_DISPATCH_THREADS_DYNAMIC;
}

/* What a module declares, made by hand: one bound variable. */
static void m4_var(struct axm_spv_info *info, uint32_t set, uint32_t binding, uint8_t kind, uint32_t count)
{
    struct axm_spv_var *v = &info->vars[info->nvars++];

    memset(v, 0, sizeof(*v));
    v->set = set;
    v->binding = binding;
    v->kind = kind;
    v->dim = AXM_DIM_2D;
    v->count = count;
}

static void test_metal_bind_argbuf(void)
{
    struct axm_spv_info info;
    struct axm_reflection refl;
    struct axm_bind_table t;
    const struct axm_bind_entry *e;
    char err[200] = "";

    /* the kernel as the driver has it translated: everything through the heap; in its own set the argument
     * buffer, the table of addresses and the sampler's own binding */
    CHECK(spv_scan(spirv_probe_heap, sizeof(spirv_probe_heap), &info) == 0 && info.nvars == 6);
    m4_probe_reflection(&refl);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0);
    CHECK(t.n == 3 && t.heap && t.addresses && t.embedded && t.images == 0 && t.buffers == 1u << 2 && t.nstatic == 0);
    CHECK(bind_at(&t, 2) && bind_at(&t, 2)->res == AXM_RES_BUFFER && bind_at(&t, 2)->slot == 2);
    CHECK(bind_at(&t, 640) && bind_at(&t, 640)->res == AXM_RES_ADDRESS_TABLE && bind_at(&t, 640)->count == 1);
    e = bind_at(&t, 160);
    CHECK(e && e->res == AXM_RES_EMBEDDED_SAMPLER && e->slot == 2 && e->field_offset == 32 && e->count == 1);
    CHECK(!bind_at(&t, 0) && !bind_at(&t, 1) && !bind_at(&t, 32) && !bind_at(&t, 481));

    /* the kernel as the translator made it before: the array of textures and the written texture in its own set */
    CHECK(spv_scan(spirv_probe_embedded, sizeof(spirv_probe_embedded), &info) == 0 && info.nvars == 6);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0);
    CHECK(t.n == 5 && t.heap && t.addresses && t.embedded && t.images == 4 && t.buffers == 1u << 2);
    e = bind_at(&t, 32);
    CHECK(e && e->res == AXM_RES_EMBEDDED_TEXTURE && e->slot == 2 && e->field_offset == 0 && e->count == 3 && e->dim == AXM_DIM_2D);
    e = bind_at(&t, 481);
    CHECK(e && e->res == AXM_RES_EMBEDDED_STORAGE_TEXTURE && e->slot == 2 && e->field_offset == 24 && e->count == 1);
    e = bind_at(&t, 160);
    CHECK(e && e->res == AXM_RES_EMBEDDED_SAMPLER && e->slot == 2 && e->field_offset == 32);
    CHECK(bind_at(&t, 640) && bind_at(&t, 640)->res == AXM_RES_ADDRESS_TABLE);
    /* the fragment function's place: its own set is 1, the heap stays 2 */
    for (uint32_t i = 0; i < info.nvars; i++)
        if (info.vars[i].set == 0)
            info.vars[i].set = 1;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == 0 && t.n == 5 && t.heap);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "a set this driver does not fill"));
    /* a reflection that calls a member another kind, or gives the array another length: a disagreement */
    CHECK(spv_scan(spirv_probe_embedded, sizeof(spirv_probe_embedded), &info) == 0);
    m4_probe_reflection(&refl);
    refl.b[1].res = AXM_RES_EMBEDDED_STORAGE_TEXTURE;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "disagree on what"));
    m4_probe_reflection(&refl);
    refl.b[2].res = AXM_RES_EMBEDDED_TEXTURE;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "disagree on what"));
    m4_probe_reflection(&refl);
    refl.b[3].res = AXM_RES_EMBEDDED_TEXTURE;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "disagree on what"));
    m4_probe_reflection(&refl);
    refl.b[5].res = AXM_RES_EMBEDDED_SAMPLER;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "disagree on what"));
    m4_probe_reflection(&refl);
    refl.b[1].count = 4;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "how long"));
    /* the argument buffer in a buffer slot Metal has not */
    m4_probe_reflection(&refl);
    refl.b[1].buffer_index = AXM_SLOTS_BUFFER;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "a buffer Metal has not"));
    refl.b[1].buffer_index = AXM_SLOTS_BUFFER - 1;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && bind_at(&t, 32)->slot == AXM_SLOTS_BUFFER - 1);
    m4_probe_reflection(&refl);
    refl.b[3].buffer_index = UINT32_MAX;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "a buffer Metal has not"));
    /* a member whose eight bytes, for the last of the array, lie beyond what an offset can say */
    m4_probe_reflection(&refl);
    refl.b[1].field_offset = UINT32_MAX - 24;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && bind_at(&t, 32)->field_offset == UINT32_MAX - 24);
    refl.b[1].field_offset = UINT32_MAX - 23;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "a buffer Metal has not"));

    /* modules made by hand. The heap: its three arrays, each without a length, and nothing else in that set */
    memset(&info, 0, sizeof(info));
    m4_var(&info, 2, 0, AXM_SPV_SAMPLED_IMAGE, 0);
    m4_var(&info, 2, 0, AXM_SPV_SAMPLED_IMAGE, 0);      /* (a variable for each kind of texture: the same binding) */
    m4_var(&info, 2, 1, AXM_SPV_SAMPLER, 0);
    m4_var(&info, 2, 2, AXM_SPV_STORAGE_IMAGE, 0);
    memset(&refl, 0, sizeof(refl));
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 0 && t.heap && !t.embedded && !t.addresses);
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == 0 && t.n == 0 && t.heap);
    /* a module without any of it does not use the heap */
    memset(&info, 0, sizeof(info));
    m4_var(&info, 0, 3, AXM_SPV_STORAGE_BUFFER, 1);
    refl_add(&refl, AXM_RES_BUFFER, 3, 3);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 1 && !t.heap && !t.embedded && !t.addresses && t.images == 0);
    {
        /* per case: binding, kind, count; all refused */
        static const struct { uint32_t binding; uint8_t kind; uint32_t count; } bad[] = {
            { 0, AXM_SPV_SAMPLER, 0 },          { 0, AXM_SPV_STORAGE_IMAGE, 0 },    { 0, AXM_SPV_STORAGE_BUFFER, 0 },
            { 1, AXM_SPV_SAMPLED_IMAGE, 0 },    { 1, AXM_SPV_STORAGE_IMAGE, 0 },    { 2, AXM_SPV_SAMPLED_IMAGE, 0 },
            { 2, AXM_SPV_SAMPLER, 0 },          { 3, AXM_SPV_OTHER, 0 },            { 4, AXM_SPV_OTHER, 0 },
            { 3, AXM_SPV_SAMPLED_IMAGE, 0 },    { 0, AXM_SPV_SAMPLED_IMAGE, 1 },    { 0, AXM_SPV_SAMPLED_IMAGE, 131072 },
            { 1, AXM_SPV_SAMPLER, 1 },          { 2, AXM_SPV_STORAGE_IMAGE, 8 },    { 0, AXM_SPV_COMBINED, 0 },
        };

        for (unsigned int i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            memset(&info, 0, sizeof(info));
            m4_var(&info, 2, bad[i].binding, bad[i].kind, bad[i].count);
            memset(&refl, 0, sizeof(refl));
            CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "does not keep there"));
        }
    }
    /* a stage whose own set is 2 has no heap there: the variable is an argument like any other */
    memset(&info, 0, sizeof(info));
    m4_var(&info, 2, 0, AXM_SPV_SAMPLED_IMAGE, 0);
    memset(&refl, 0, sizeof(refl));
    CHECK(axm_bind_build(&info, 2, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "without a length"));

    /* the table of addresses: a storage buffer, and only where the reflection says it is one */
    memset(&info, 0, sizeof(info));
    m4_var(&info, 0, 640, AXM_SPV_STORAGE_BUFFER, 1);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_ADDRESS_TABLE, 0, 640);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 1 && t.addresses && t.buffers == 0 && !t.heap);
    refl.b[0].metal_index = 9999;       /* (it is no argument of the function: its index means nothing) */
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.addresses);
    info.vars[0].kind = AXM_SPV_UNIFORM_BUFFER;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0);
    info.vars[0].kind = AXM_SPV_SAMPLED_IMAGE;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "disagree on what"));
    info.vars[0].kind = AXM_SPV_STORAGE_BUFFER;
    refl.b[0].res = AXM_RES_BUFFER;
    refl.b[0].metal_index = 31;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "beyond what Metal has"));

    /* members in a function's own set: an array of textures as long as the driver takes, and not one longer */
    for (uint32_t length = 1; length <= AXM_EMBEDDED_MAX + 1; length += length < 3 ? 1 : length < AXM_EMBEDDED_MAX ? AXM_EMBEDDED_MAX - length : 1) {
        memset(&info, 0, sizeof(info));
        m4_var(&info, 0, 40, AXM_SPV_SAMPLED_IMAGE, length);
        memset(&refl, 0, sizeof(refl));
        refl_add(&refl, AXM_RES_EMBEDDED_TEXTURE, 7, 40);
        refl.b[0].count = length;
        refl.b[0].buffer_index = 30;
        refl.b[0].field_offset = 16;
        if (length <= AXM_EMBEDDED_MAX) {
            CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 1 && t.embedded && t.images == length);
            CHECK(t.e[0].res == AXM_RES_EMBEDDED_TEXTURE && t.e[0].count == length && t.e[0].slot == 30 && t.e[0].field_offset == 16 && t.buffers == 0);
        } else {
            CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "longer"));
        }
    }
    /* (its number among the embedded textures is no texture slot: one beyond the slots is taken) */
    memset(&info, 0, sizeof(info));
    m4_var(&info, 0, 40, AXM_SPV_STORAGE_IMAGE, 2);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_EMBEDDED_STORAGE_TEXTURE, 4000, 40);
    refl.b[0].count = 2;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.e[0].res == AXM_RES_EMBEDDED_STORAGE_TEXTURE && t.e[0].count == 2 && t.images == 2);
    /* an array of samplers that are members is refused like any array of samplers */
    memset(&info, 0, sizeof(info));
    m4_var(&info, 0, 160, AXM_SPV_SAMPLER, 2);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_EMBEDDED_SAMPLER, 0, 160);
    refl.b[0].count = 2;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "array of samplers"));
    /* a sampler of the function's own, an ordinary one and a member, side by side */
    memset(&info, 0, sizeof(info));
    m4_var(&info, 0, 160, AXM_SPV_SAMPLER, 1);
    m4_var(&info, 0, 161, AXM_SPV_SAMPLER, 1);
    m4_var(&info, 0, 162, AXM_SPV_SAMPLER, 1);
    m4_var(&info, 0, 33, AXM_SPV_SAMPLED_IMAGE, 1);
    m4_var(&info, 0, 34, AXM_SPV_SAMPLED_IMAGE, 1);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_SAMPLER, 0, 160);
    refl_add(&refl, AXM_RES_EMBEDDED_SAMPLER, 0, 161);
    refl.b[1].buffer_index = 1;
    refl.b[1].field_offset = 8;
    refl_add(&refl, AXM_RES_STATIC_SAMPLER, 0, 162);
    refl_add(&refl, AXM_RES_TEXTURE, 1, 33);
    refl_add(&refl, AXM_RES_EMBEDDED_TEXTURE, 0, 34);
    refl.b[4].buffer_index = 1;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 5 && t.nstatic == 1 && t.embedded && t.images == 2);
    CHECK(bind_at(&t, 160)->res == AXM_RES_SAMPLER && bind_at(&t, 161)->res == AXM_RES_EMBEDDED_SAMPLER && bind_at(&t, 161)->slot == 1);
    CHECK(bind_at(&t, 161)->field_offset == 8 && bind_at(&t, 162)->res == AXM_RES_STATIC_SAMPLER && bind_at(&t, 162)->slot == 0);
    CHECK(bind_at(&t, 33)->res == AXM_RES_TEXTURE && bind_at(&t, 33)->slot == 1 && bind_at(&t, 34)->res == AXM_RES_EMBEDDED_TEXTURE);
    CHECK(bind_at(&t, 34)->slot == 1 && bind_at(&t, 34)->field_offset == 0);
}
