/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the plain C that came with the features every Metal device has (docs/HOW-IT-WORKS.md section 8):
 *
 *   axm_spv_push_to_uniform   a kernel's block of push constants read from a uniform buffer instead (for a
 *                             dispatch whose number of threadgroups the card itself wrote)
 *   axm_spv_nonuniform        the accesses into an array of textures marked as differing from thread to thread
 *   axm_bind_build            arrays of textures as one argument, and the driver's own binding
 *   axm_heap.h                which ranges of a heap are taken
 *
 * Included by test_core.c after test_metal2.h, whose helpers it uses (spv_scan, spv_op, refl_add, bind_at).
 */
#include <malloc/malloc.h>

#include "axm_heap.h"
#include "spirv_probe2.h"

/* --- helpers ---------------------------------------------------------------------------------------------------- */

/* A copy of `len` bytes of a module that ends at a page that cannot be read (a read beyond it ends the test
 * program), as whole words; NULL if the copy is not aligned (a length that is not whole words). */
static uint32_t *m3_guarded(const uint32_t *words, size_t len, void **base, size_t *mapped)
{
    u8 *copy = guarded_copy((const u8 *)words, len, base, mapped);

    if (!copy)
        return NULL;
    if ((uintptr_t)copy & 3) {
        munmap(*base, *mapped);
        *base = NULL;
        return NULL;
    }
    return (uint32_t *)(void *)copy;
}

static unsigned int m3_count(const uint32_t *w, size_t bytes, uint32_t first, uint32_t third)
{
    unsigned int n = 0;

    for (size_t i = 5; i < bytes / 4; ) {
        const uint32_t len = w[i] >> 16;

        if (!len || len > bytes / 4 - i)
            break;
        if (w[i] == first && (len < 3 || w[i + 2] == third))
            n++;
        i += len;
    }
    return n;
}

/* the reflection of spirv_probe_a, as its header says */
static void m3_probe_reflection(struct axm_reflection *r)
{
    memset(r, 0, sizeof(*r));
    refl_add(r, AXM_RES_STORAGE_TEXTURE, 4, 484);
    r->b[r->n - 1].count = 3;
    refl_add(r, AXM_RES_TEXTURE, 1, 33);
    r->b[r->n - 1].count = 2;
    refl_add(r, AXM_RES_BUFFER, 0, 0);
    r->dispatch = AXM_DISPATCH_THREADS_DYNAMIC;
}

/* --- push constants read from a uniform buffer ------------------------------------------------------------------ */

static void test_metal_push_to_uniform(void)
{
    const size_t bytes = sizeof(spirv_probe_a), n = bytes / 4;
    struct axm_spv_info before, after;
    struct axm_reflection refl;
    struct axm_bind_table table;
    struct spv_made m;
    char err[160] = "";
    size_t nb = 0, first = 0;
    uint32_t *u = axm_spv_push_to_uniform(spirv_probe_a, bytes, 0, AXM_BINDING_DISPATCH, &nb);

    /* the translator's kernel: two instructions more, and nothing else changed but the storage class */
    CHECK(u != NULL && nb == bytes + 8 * 4);
    if (!u)
        return;
    CHECK(spv_scan(spirv_probe_a, bytes, &before) == 0 && before.push_constants);
    CHECK(axm_spv_scan(u, nb, &after, err, sizeof(err)) == 0 && !after.push_constants);
    CHECK(after.nvars == before.nvars + 1 && after.spec_ids == before.spec_ids && after.model == before.model);
    {
        const struct axm_spv_var *v = spv_var(&after, 0, AXM_BINDING_DISPATCH);

        CHECK(v && v->kind == AXM_SPV_UNIFORM_BUFFER && v->count == 1);
        CHECK(!spv_var(&before, 0, AXM_BINDING_DISPATCH));
    }
    for (uint32_t i = 0; i < before.nvars; i++) {
        const struct axm_spv_var *v = spv_var(&after, before.vars[i].set, before.vars[i].binding);

        CHECK(v && v->kind == before.vars[i].kind && v->count == before.vars[i].count && v->dim == before.vars[i].dim);
    }
    while (first < n && u[first] == spirv_probe_a[first])
        first++;
    CHECK(first < n && u[first] == (4u << 16 | 71) && u[first + 2] == 34 && u[first + 3] == 0 && u[first + 4] == (4u << 16 | 71) &&
          u[first + 5] == u[first + 1] && u[first + 6] == 33 && u[first + 7] == AXM_BINDING_DISPATCH);
    {
        unsigned int changed = 0, other = 0;

        for (size_t i = first; i < n; i++) {
            if (u[i + 8] == spirv_probe_a[i])
                continue;
            if (spirv_probe_a[i] == 9 && u[i + 8] == 2)
                changed++;
            else
                other++;
        }
        /* (the two pointer types and the variable) */
        CHECK(changed == 3 && other == 0);
    }
    /* into another set and binding */
    {
        size_t nb2 = 0;
        uint32_t *u2 = axm_spv_push_to_uniform(spirv_probe_a, bytes, 3, 77, &nb2);
        struct axm_spv_info info;

        CHECK(u2 && axm_spv_scan(u2, nb2, &info, err, sizeof(err)) == 0 && spv_var(&info, 3, 77) && !spv_var(&info, 0, AXM_BINDING_DISPATCH));
        free(u2);
    }
    /* its table: the driver's own binding is there, fed by nothing of Metal's; without the change it is not */
    m3_probe_reflection(&refl);
    CHECK(axm_bind_build(&after, 0, &refl, &table, err, sizeof(err)) == 0);
    CHECK(table.n == 4 && bind_at(&table, AXM_BINDING_DISPATCH) && bind_at(&table, AXM_BINDING_DISPATCH)->res == AXM_RES_DISPATCH &&
          bind_at(&table, AXM_BINDING_DISPATCH)->count == 1);
    CHECK(axm_bind_build(&before, 0, &refl, &table, err, sizeof(err)) == 0 && table.n == 3 && !bind_at(&table, AXM_BINDING_DISPATCH));
    free(u);

    /* the module cut short at every length: nothing beyond it is read; what comes back, if anything, is the
     * cut module with the two instructions */
    for (size_t len = 0; len < bytes; len++) {
        void *base = NULL;
        size_t mapped = 0, got = 99;
        uint32_t *copy = m3_guarded(spirv_probe_a, len, &base, &mapped);
        static uint32_t dummy[8];
        uint32_t *r = axm_spv_push_to_uniform(copy ? copy : dummy, len, 0, AXM_BINDING_DISPATCH, &got);

        if (!(r ? got == len + 32 && !(len & 3) : got == 0)) {
            CHECK(!"a cut module: nothing, or the module and two instructions");
            len = bytes;
        }
        free(r);
        if (base)
            munmap(base, mapped);
    }
    /* every word damaged three ways */
    for (size_t i = 0; i < n; i++) {
        for (int how = 0; how < 3; how++) {
            void *base = NULL;
            size_t mapped = 0, got = 99;
            uint32_t *copy = m3_guarded(spirv_probe_a, bytes, &base, &mapped);
            uint32_t *r;

            if (!copy)
                continue;
            copy[i] = how == 0 ? 0 : how == 1 ? 0xffffffffu : copy[i] ^ 0x80000000u;
            r = axm_spv_push_to_uniform(copy, bytes, 0, AXM_BINDING_DISPATCH, &got);
            if (!(r ? got == bytes + 32 : got == 0)) {
                CHECK(!"a damaged module: nothing, or a module two instructions longer");
                i = n;
            }
            free(r);
            munmap(base, mapped);
        }
    }
    /* modules made here: no push constants; two blocks of them; none of the decorations the new ones go beside */
    spv_begin(&m, 16);
    spv_op(&m, 71, 2, 9u, 2u);                                  /* OpDecorate %9 Block */
    spv_op(&m, 30, 1, 9u);                                      /* OpTypeStruct %9 */
    spv_op(&m, 32, 3, 10u, 2u, 9u);                             /* OpTypePointer %10 Uniform %9 */
    spv_op(&m, 59, 3, 10u, 11u, 2u);                            /* OpVariable %10 %11 Uniform */
    CHECK(!axm_spv_push_to_uniform(m.w, m.n * 4, 0, 5, &nb) && nb == 0);
    spv_begin(&m, 16);
    spv_op(&m, 71, 2, 9u, 2u);
    spv_op(&m, 30, 1, 9u);
    spv_op(&m, 32, 3, 10u, 9u, 9u);                             /* OpTypePointer %10 PushConstant %9 */
    spv_op(&m, 59, 3, 10u, 11u, 9u);                            /* OpVariable %10 %11 PushConstant */
    {
        uint32_t *one = axm_spv_push_to_uniform(m.w, m.n * 4, 0, 5, &nb);

        CHECK(one && nb == (m.n + 8) * 4);
        free(one);
    }
    spv_op(&m, 59, 3, 10u, 12u, 9u);                            /* a second variable of push constants */
    CHECK(!axm_spv_push_to_uniform(m.w, m.n * 4, 0, 5, &nb) && nb == 0);
    spv_begin(&m, 16);
    spv_op(&m, 30, 1, 9u);
    spv_op(&m, 32, 3, 10u, 9u, 9u);
    spv_op(&m, 59, 3, 10u, 11u, 9u);
    CHECK(!axm_spv_push_to_uniform(m.w, m.n * 4, 0, 5, &nb) && nb == 0);
    CHECK(!axm_spv_push_to_uniform(m.w, m.n * 4 - 1, 0, 5, &nb) && !axm_spv_push_to_uniform(m.w, 16, 0, 5, &nb));
    /* a length that is not whole words is no module, though the words before it are one */
    nb = 99;
    CHECK(!axm_spv_push_to_uniform(spirv_probe_a, bytes + 2, 0, 5, &nb) && nb == 0);
    /* what comes back is as long as it says, for modules of 64 lengths in a row: some of them are exactly a size
     * the allocator hands out, and a block that is a word short shows there */
    for (unsigned int pad = 0; pad < 64; pad++) {
        uint32_t *one;

        spv_begin(&m, 16);
        spv_op(&m, 71, 2, 9u, 2u);
        spv_op(&m, 30, 1, 9u);
        spv_op(&m, 32, 3, 10u, 9u, 9u);
        spv_op(&m, 59, 3, 10u, 11u, 9u);
        for (unsigned int k = 0; k < pad; k++)
            spv_op(&m, 0, 0);                                   /* OpNop */
        one = axm_spv_push_to_uniform(m.w, m.n * 4, 0, 5, &nb);
        CHECK(one && nb == (m.n + 8) * 4 && malloc_size(one) >= nb);
        free(one);
    }
    /* a variable's instruction too short to say its storage class, at the module's very end: nothing is read
     * beyond it (the copy ends at a page that cannot be read) */
    spv_begin(&m, 16);
    spv_op(&m, 71, 2, 9u, 2u);
    spv_op(&m, 59, 2, 10u, 11u);
    {
        void *base = NULL;
        size_t mapped = 0;
        uint32_t *copy = m3_guarded(m.w, m.n * 4, &base, &mapped);

        CHECK(copy != NULL);
        if (copy) {
            nb = 99;
            CHECK(!axm_spv_push_to_uniform(copy, m.n * 4, 0, 5, &nb) && nb == 0);
            munmap(base, mapped);
        }
    }
    /* a module that has something of its own at the driver's binding is refused when its table is built */
    spv_begin(&m, 16);
    spv_op(&m, 71, 2, 9u, 2u);
    spv_op(&m, 71, 3, 11u, 34u, 0u);
    spv_op(&m, 71, 3, 11u, 33u, (uint32_t)AXM_BINDING_DISPATCH);
    spv_op(&m, 30, 1, 9u);
    spv_op(&m, 32, 3, 10u, 12u, 9u);                            /* OpTypePointer %10 StorageBuffer %9 */
    spv_op(&m, 59, 3, 10u, 11u, 12u);
    CHECK(spv_scan(m.w, m.n * 4, &after) == 0 && after.nvars == 1 && after.vars[0].kind == AXM_SPV_STORAGE_BUFFER);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_BUFFER, 0, AXM_BINDING_DISPATCH);
    CHECK(axm_bind_build(&after, 0, &refl, &table, err, sizeof(err)) < 0 && strstr(err, "keeps for itself"));
}

/* --- arrays of textures: the accesses that differ from thread to thread ----------------------------------------- */

/* A module made here: an array of two images reached by an in-bounds access chain, loaded, and made into a sampled
 * image with a sampler. With `nops` instructions that do nothing at its end; with an extension of another name
 * that is as long as the one the decoration needs; with a capability behind everything else (no module has that). */
static void m3_chain_module(struct spv_made *m, unsigned int nops, bool other_ext, bool late_cap)
{
    spv_begin(m, 32);
    spv_op(m, 17, 1, 1u);                                                   /* OpCapability Shader */
    if (other_ext) {
        uint32_t e[7];

        memcpy(e, "SPV_XXX_descriptor_indexing", 28);
        spv_op(m, 10, 7, e[0], e[1], e[2], e[3], e[4], e[5], e[6]);         /* OpExtension */
    }
    spv_op(m, 71, 3, 9u, 34u, 0u);
    spv_op(m, 71, 3, 9u, 33u, 40u);
    spv_op(m, 22, 2, 2u, 32u);                                              /* OpTypeFloat %2 32 */
    spv_op(m, 25, 8, 5u, 2u, 1u, 0u, 0u, 0u, 1u, 0u);                       /* OpTypeImage %5: 2D, sampled */
    spv_op(m, 26, 1, 12u);                                                  /* OpTypeSampler %12 */
    spv_op(m, 27, 2, 13u, 5u);                                              /* OpTypeSampledImage %13 %5 */
    spv_op(m, 21, 3, 3u, 32u, 0u);                                          /* OpTypeInt %3 */
    spv_op(m, 43, 3, 3u, 6u, 2u);                                           /* OpConstant %3 %6 2 */
    spv_op(m, 28, 3, 7u, 5u, 6u);                                           /* OpTypeArray %7 %5 %6 */
    spv_op(m, 32, 3, 8u, 0u, 7u);                                           /* OpTypePointer %8 UniformConstant %7 */
    spv_op(m, 32, 3, 14u, 0u, 5u);
    spv_op(m, 32, 3, 15u, 0u, 12u);
    spv_op(m, 59, 3, 8u, 9u, 0u);                                           /* OpVariable %8 %9: the array */
    spv_op(m, 59, 3, 15u, 16u, 0u);                                         /* a sampler */
    spv_op(m, 66, 4, 14u, 20u, 9u, 6u);                                     /* %20 = OpInBoundsAccessChain %14 %9 %6 */
    spv_op(m, 61, 3, 5u, 21u, 20u);                                         /* %21 = OpLoad %5 %20 */
    spv_op(m, 61, 3, 12u, 22u, 16u);                                        /* %22 = OpLoad %12 %16 */
    spv_op(m, 86, 4, 13u, 23u, 21u, 22u);                                   /* %23 = OpSampledImage %13 %21 %22 */
    for (unsigned int k = 0; k < nops; k++)
        spv_op(m, 0, 0);                                                    /* OpNop */
    if (late_cap)
        spv_op(m, 17, 1, 1u);
}

static void test_metal_nonuniform(void)
{
    static const struct { const uint32_t *words; size_t bytes; } plain[3] = {
        { spirv_probe_v, sizeof(spirv_probe_v) }, { spirv_probe_f, sizeof(spirv_probe_f) }, { spirv_probe_k, sizeof(spirv_probe_k) },
    };
    const size_t bytes = sizeof(spirv_probe_a), n = bytes / 4;
    struct axm_spv_info before, after;
    struct spv_made m;
    char err[160] = "";
    size_t nb = 99;
    uint32_t *u = axm_spv_nonuniform(spirv_probe_a, bytes, &nb);

    /* the translator's kernel: three capabilities, the extension (it is SPIR-V 1.4), and a decoration for each of
     * the two accesses into an array and for what each loads */
    CHECK(u != NULL && nb == bytes + (6 + 8 + 4 * 3) * 4);
    if (!u)
        return;
    CHECK(spv_scan(spirv_probe_a, bytes, &before) == 0 && axm_spv_scan(u, nb, &after, err, sizeof(err)) == 0);
    CHECK(after.nvars == before.nvars && after.push_constants == before.push_constants && after.spec_ids == before.spec_ids);
    for (uint32_t i = 0; i < before.nvars; i++) {
        const struct axm_spv_var *v = spv_var(&after, before.vars[i].set, before.vars[i].binding);

        CHECK(v && v->kind == before.vars[i].kind && v->count == before.vars[i].count);
    }
    CHECK(m3_count(u, nb, 3u << 16 | 71, 5300) == 4 && m3_count(spirv_probe_a, bytes, 3u << 16 | 71, 5300) == 0);
    CHECK(m3_count(u, nb, 2u << 16 | 17, 0) == m3_count(spirv_probe_a, bytes, 2u << 16 | 17, 0) + 3);
    {
        unsigned int caps[3] = { 0, 0, 0 }, ext = 0;
        size_t kept = 0;

        for (size_t i = 5; i < nb / 4; i += u[i] >> 16) {
            if (u[i] == (2u << 16 | 17))
                caps[0] += u[i + 1] == 5301, caps[1] += u[i + 1] == 5307, caps[2] += u[i + 1] == 5309;
            if ((u[i] & 0xffff) == 10)
                ext += !memcmp(&u[i + 1], "SPV_EXT_descriptor_indexing", 28);
        }
        CHECK(caps[0] == 1 && caps[1] == 1 && caps[2] == 1 && ext == 1);
        /* every word of the module it was made of is still there, in order */
        for (size_t i = 0; i < nb / 4 && kept < n; i++)
            if (u[i] == spirv_probe_a[kept])
                kept++;
        CHECK(kept == n);
    }
    /* done again to what it made: the capabilities and the extension are there and are not declared twice */
    {
        size_t nb2 = 99;
        uint32_t *u2 = axm_spv_nonuniform(u, nb, &nb2);
        unsigned int ext = 0;

        CHECK(u2 && nb2 == nb + 4 * 3 * 4);
        for (size_t i = 5; u2 && i < nb2 / 4; i += u2[i] >> 16)
            if ((u2[i] & 0xffff) == 10)
                ext += !memcmp(&u2[i + 1], "SPV_EXT_descriptor_indexing", 28);
        CHECK(u2 && ext == 1 && m3_count(u2, nb2, 2u << 16 | 17, 0) == m3_count(u, nb, 2u << 16 | 17, 0));
        free(u2);
    }
    /* the decorated IDs are results of the module's own instructions */
    for (size_t i = 5; i < nb / 4; i += u[i] >> 16)
        if (u[i] == (3u << 16 | 71) && u[i + 2] == 5300)
            CHECK(u[i + 1] > 0 && u[i + 1] < u[3]);
    free(u);
    /* SPIR-V 1.5 and later need no extension for the decoration */
    {
        void *base = NULL;
        size_t mapped = 0;
        uint32_t *copy = m3_guarded(spirv_probe_a, bytes, &base, &mapped);

        CHECK(copy != NULL);
        if (copy) {
            copy[1] = 0x00010500;
            u = axm_spv_nonuniform(copy, bytes, &nb);
            CHECK(u && nb == bytes + (6 + 4 * 3) * 4);
            free(u);
            munmap(base, mapped);
        }
    }
    /* modules without an array of textures: nothing to do, and that is said */
    for (unsigned int k = 0; k < 3; k++) {
        nb = 99;
        CHECK(!axm_spv_nonuniform(plain[k].words, plain[k].bytes, &nb) && nb == 0);
    }
    /* no module at all: refused, and that is said differently */
    nb = 99;
    CHECK(!axm_spv_nonuniform(spirv_probe_a, bytes - 1, &nb) && nb == 1);
    nb = 99;
    CHECK(!axm_spv_nonuniform(spirv_probe_a, 16, &nb) && nb == 1);
    /* cut short at every length, and every word damaged three ways: nothing beyond the module is read */
    for (size_t len = 0; len < bytes; len++) {
        void *base = NULL;
        size_t mapped = 0, got = 99;
        uint32_t *copy = m3_guarded(spirv_probe_a, len, &base, &mapped);
        static uint32_t dummy[8];
        uint32_t *r = axm_spv_nonuniform(copy ? copy : dummy, len, &got);

        if (!(r ? got > len && got <= len + (6 + 8 + 4 * 3) * 4 : got <= 1)) {
            CHECK(!"a cut module: nothing, or a module a little longer");
            len = bytes;
        }
        free(r);
        if (base)
            munmap(base, mapped);
    }
    for (size_t i = 0; i < n; i++) {
        for (int how = 0; how < 3; how++) {
            void *base = NULL;
            size_t mapped = 0, got = 99;
            uint32_t *copy = m3_guarded(spirv_probe_a, bytes, &base, &mapped);
            uint32_t *r;

            if (!copy)
                continue;
            copy[i] = how == 0 ? 0 : how == 1 ? 0xffffffffu : copy[i] ^ 0x80000000u;
            r = axm_spv_nonuniform(copy, bytes, &got);
            /* (a damaged module may have more or fewer things to decorate: at most one for each of its words) */
            if (!(r ? got > bytes && got <= bytes + (6 + 8) * 4 + 3 * bytes : got <= 1)) {
                CHECK(!"a damaged module: nothing, or a module that is longer");
                i = n;
            }
            free(r);
            munmap(base, mapped);
        }
    }
    /* an ID bound larger than the module has words: no module has that many IDs */
    {
        void *base = NULL;
        size_t mapped = 0;
        uint32_t *copy = m3_guarded(spirv_probe_a, bytes, &base, &mapped);

        CHECK(copy != NULL);
        if (copy) {
            copy[3] = (uint32_t)n + 1;
            nb = 99;
            CHECK(!axm_spv_nonuniform(copy, bytes, &nb) && nb == 1);
            munmap(base, mapped);
        }
    }
    /* a module made here (m3_chain_module): the chain, the image and the sampled image are decorated, the
     * sampler's load is not */
    m3_chain_module(&m, 0, false, false);
    u = axm_spv_nonuniform(m.w, m.n * 4, &nb);
    CHECK(u && nb == (m.n + 6 + 8 + 9) * 4 && m3_count(u, nb, 3u << 16 | 71, 5300) == 3);
    if (u) {
        bool chain = false, image = false, sampled = false, sampler = false;

        for (size_t i = 5; i < nb / 4; i += u[i] >> 16) {
            if (u[i] == (3u << 16 | 71) && u[i + 2] == 5300)
                chain |= u[i + 1] == 20, image |= u[i + 1] == 21, sampled |= u[i + 1] == 23, sampler |= u[i + 1] == 22;
        }
        CHECK(chain && image && sampled && !sampler);
        /* the capability that was there is not declared again; the new ones come behind it, before everything else */
        CHECK(m3_count(u, nb, 2u << 16 | 17, 0) == 4 && u[9] == (2u << 16 | 17) && u[10] == 1 && u[11] == (2u << 16 | 17));
        free(u);
    }
    /* what comes back is as long as it says, for modules of 64 lengths in a row: some of them are exactly a size
     * the allocator hands out, and a block that is a few words short shows there */
    for (unsigned int pad = 0; pad < 64; pad++) {
        m3_chain_module(&m, pad, false, false);
        u = axm_spv_nonuniform(m.w, m.n * 4, &nb);
        CHECK(u && nb == (m.n + 6 + 8 + 9) * 4 && malloc_size(u) >= nb);
        free(u);
    }
    /* another extension whose name is as long is not the one: the one is still added, once */
    m3_chain_module(&m, 0, true, false);
    u = axm_spv_nonuniform(m.w, m.n * 4, &nb);
    CHECK(u && nb == (m.n + 6 + 8 + 9) * 4);
    if (u) {
        unsigned int ext = 0;

        for (size_t i = 5; i < nb / 4; i += u[i] >> 16)
            if ((u[i] & 0xffff) == 10)
                ext += !memcmp(&u[i + 1], "SPV_EXT_descriptor_indexing", 28);
        CHECK(ext == 1);
        free(u);
    }
    /* a capability behind the types (no module is like that): refused, not copied in the wrong order */
    m3_chain_module(&m, 0, false, true);
    nb = 99;
    CHECK(!axm_spv_nonuniform(m.w, m.n * 4, &nb) && nb == 1);
    /* an access chain too short to name its base, at the module's very end: nothing is read beyond it */
    spv_begin(&m, 8);
    spv_op(&m, 17, 1, 1u);
    spv_op(&m, 22, 2, 2u, 32u);
    spv_op(&m, 65, 2, 2u, 3u);
    {
        void *base = NULL;
        size_t mapped = 0;
        uint32_t *copy = m3_guarded(m.w, m.n * 4, &base, &mapped);

        CHECK(copy != NULL);
        if (copy) {
            nb = 99;
            CHECK(!axm_spv_nonuniform(copy, m.n * 4, &nb) && nb == 0);
            munmap(base, mapped);
        }
    }
}

/* --- arrays of textures in a stage's table ----------------------------------------------------------------------- */

/* A module with one bound variable at set 0, binding 40: an array (of `length`, or without a length if 0) of
 * images (sampled 1, storage 2) or of samplers (kind 0). */
static void m3_array_module(struct spv_made *m, unsigned int sampled, uint32_t length)
{
    spv_begin(m, 16);
    spv_op(m, 71, 3, 9u, 34u, 0u);
    spv_op(m, 71, 3, 9u, 33u, 40u);
    spv_op(m, 22, 2, 2u, 32u);
    if (sampled)
        spv_op(m, 25, 8, 5u, 2u, 1u, 0u, 0u, 0u, (uint32_t)sampled, 0u);
    else
        spv_op(m, 26, 1, 5u);
    spv_op(m, 21, 3, 3u, 32u, 0u);
    spv_op(m, 43, 3, 3u, 6u, length);
    if (length)
        spv_op(m, 28, 3, 7u, 5u, 6u);
    else
        spv_op(m, 29, 2, 7u, 5u);
    spv_op(m, 32, 3, 8u, 0u, 7u);
    spv_op(m, 59, 3, 8u, 9u, 0u);
}

/*
 * An array of samplers as an argument of the function itself (2026-11-29): the translator's reflection names it
 * once, with its first binding and its length, and the module has a sampler for each member at the bindings that
 * follow (found with a browser's WebGL: docs/HOW-IT-WORKS.md, section 8, "A browser's GPU process on the card").
 */
static void test_metal_bind_sampler_array(void)
{
    struct axm_spv_info info;
    struct axm_reflection refl;
    struct axm_bind_table t;
    char err[200] = "";

    /* what the translator makes of `array<texture2d<float>, 2> texs [[texture(0)]], array<sampler, 3> samps [[sampler(5)]]` */
    memset(&info, 0, sizeof(info));
    info.nvars = 4;
    info.vars[0] = (struct axm_spv_var){ .set = 0, .binding = 32, .kind = AXM_SPV_SAMPLED_IMAGE, .dim = AXM_DIM_2D, .count = 2 };
    for (uint32_t i = 0; i < 3; i++)
        info.vars[1 + i] = (struct axm_spv_var){ .set = 0, .binding = 165 + i, .kind = AXM_SPV_SAMPLER, .count = 1 };
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_TEXTURE, 0, 32);
    refl.b[0].count = 2;
    refl_add(&refl, AXM_RES_SAMPLER, 5, 165);
    refl.b[1].count = 3;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 4);
    /* each member is a sampler of its own, fed from the slot of its number */
    CHECK(bind_at(&t, 165) && bind_at(&t, 165)->res == AXM_RES_SAMPLER && bind_at(&t, 165)->slot == 5 && bind_at(&t, 165)->count == 1);
    CHECK(bind_at(&t, 166) && bind_at(&t, 166)->res == AXM_RES_SAMPLER && bind_at(&t, 166)->slot == 6);
    CHECK(bind_at(&t, 167) && bind_at(&t, 167)->res == AXM_RES_SAMPLER && bind_at(&t, 167)->slot == 7);
    /* a function that uses only the last member has only that one in its module */
    info.nvars = 2;
    info.vars[1].binding = 167;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 2 && bind_at(&t, 167) && bind_at(&t, 167)->slot == 7);
    /* a sampler beyond the array's last member is named by nothing */
    info.vars[1].binding = 168;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "does not name"));
    /* nor is one before its first, and a reflection of one sampler is no array */
    info.vars[1].binding = 164;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "does not name"));
    info.vars[1].binding = 166;
    refl.b[1].count = 1;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "does not name"));
    refl.b[1].count = 3;
    /* something that is not a sampler at a member's binding: not a member */
    info.vars[1].kind = AXM_SPV_SAMPLED_IMAGE;
    info.vars[1].dim = AXM_DIM_2D;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "does not name"));
    info.vars[1].kind = AXM_SPV_SAMPLER;
    /* an array whose last members have no sampler slot (Metal has 16): the first that has none is refused */
    refl.b[1].metal_index = AXM_SLOTS_SAMPLER - 2;
    info.vars[1].binding = 166;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && bind_at(&t, 166)->slot == AXM_SLOTS_SAMPLER - 1);
    info.vars[1].binding = 167;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "beyond what Metal has"));
}

static void test_metal_bind_arrays(void)
{
    struct axm_spv_info info;
    struct axm_reflection refl;
    struct axm_bind_table t;
    struct spv_made m;
    char err[200] = "";

    /* the translator's kernel: three written textures from slot 4, two read ones from slot 1, a buffer */
    CHECK(spv_scan(spirv_probe_a, sizeof(spirv_probe_a), &info) == 0 && info.nvars == 3);
    m3_probe_reflection(&refl);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 3);
    CHECK(bind_at(&t, 484) && bind_at(&t, 484)->res == AXM_RES_STORAGE_TEXTURE && bind_at(&t, 484)->slot == 4 && bind_at(&t, 484)->count == 3);
    CHECK(bind_at(&t, 33) && bind_at(&t, 33)->res == AXM_RES_TEXTURE && bind_at(&t, 33)->slot == 1 && bind_at(&t, 33)->count == 2);
    CHECK(bind_at(&t, 0) && bind_at(&t, 0)->res == AXM_RES_BUFFER && bind_at(&t, 0)->count == 1 && t.buffers == 1);
    /* a reflection that gives the array another length, or calls it another kind, is a disagreement */
    refl.b[0].count = 2;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "how long"));
    m3_probe_reflection(&refl);
    refl.b[1].res = AXM_RES_STORAGE_TEXTURE;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "disagree"));

    /* modules made here */
    for (uint32_t length = 1; length <= 128; length += length < 4 ? 1 : 31) {
        m3_array_module(&m, 1, length);
        CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 1 && info.vars[0].count == length);
        memset(&refl, 0, sizeof(refl));
        refl_add(&refl, AXM_RES_TEXTURE, 0, 40);
        refl.b[0].count = length;
        CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 1 && t.e[0].count == length && t.e[0].slot == 0);
        /* from a slot so high that the array's last member has none: refused */
        refl.b[0].metal_index = AXM_SLOTS_TEXTURE - length + 1;
        CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "beyond what Metal has"));
        refl.b[0].metal_index = AXM_SLOTS_TEXTURE - length;
        CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.e[0].slot == AXM_SLOTS_TEXTURE - length);
    }
    /* written textures */
    m3_array_module(&m, 2, 5);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_STORAGE_TEXTURE, 7, 40);
    refl.b[0].count = 5;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.e[0].res == AXM_RES_STORAGE_TEXTURE && t.e[0].count == 5 && t.e[0].slot == 7);
    /* an array of samplers, and an array without a length: not in the driver */
    m3_array_module(&m, 0, 2);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.vars[0].kind == AXM_SPV_SAMPLER && info.vars[0].count == 2);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_SAMPLER, 0, 40);
    refl.b[0].count = 2;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "array of samplers"));
    m3_array_module(&m, 1, 0);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.vars[0].count == 0);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_TEXTURE, 0, 40);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) < 0 && strstr(err, "without a length"));
    /* one binding declared twice as arrays of different lengths: two kinds of argument */
    m3_array_module(&m, 1, 2);
    spv_op(&m, 71, 3, 11u, 34u, 0u);
    spv_op(&m, 71, 3, 11u, 33u, 40u);
    spv_op(&m, 43, 3, 3u, 12u, 2u);
    spv_op(&m, 28, 3, 13u, 5u, 12u);
    spv_op(&m, 32, 3, 14u, 0u, 13u);
    spv_op(&m, 59, 3, 14u, 11u, 0u);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 2);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_TEXTURE, 0, 40);
    refl.b[0].count = 2;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 1 && t.e[0].count == 2);
}

/* --- a heap's ranges --------------------------------------------------------------------------------------------- */

enum { M3_HEAP = 4096 };

/* The heap's own account against a count of bytes kept here. */
static bool m3_heap_agrees(const struct axm_heap *h, const u8 *taken)
{
    uint64_t used = 0;

    for (unsigned int i = 0; i < M3_HEAP; i++)
        used += taken[i] != 0;
    if (axm_heap_used(h) != used)
        return false;
    for (uint64_t align = 1; align <= 256; align *= 4) {
        uint64_t best = 0, run = 0;

        for (uint64_t i = 0; i <= M3_HEAP; i++) {
            if (i < M3_HEAP && !taken[i]) {
                if (!run && i % align)
                    continue;           /* (a run begins at an aligned byte) */
                run++;
            } else {
                best = run > best ? run : best;
                run = 0;
            }
        }
        if (axm_heap_largest(h, align) != best)
            return false;
    }
    return true;
}

static void test_metal_heap(void)
{
    static u8 taken[M3_HEAP];
    struct { uint64_t offset, size; bool live; } r[64];
    struct axm_heap h;
    uint64_t off = 99, seed = 12345;
    unsigned int nr = 0;

    axm_heap_init(&h, M3_HEAP);
    CHECK(axm_heap_used(&h) == 0 && axm_heap_largest(&h, 1) == M3_HEAP && axm_heap_largest(&h, 4096) == M3_HEAP);
    /* what cannot be: nothing, more than the heap, an alignment that is no power of two */
    CHECK(axm_heap_alloc(&h, 0, 1, &off) < 0 && axm_heap_alloc(&h, M3_HEAP + 1, 1, &off) < 0 && axm_heap_alloc(&h, 16, 3, &off) < 0 &&
          axm_heap_alloc(&h, UINT64_MAX, 1, &off) < 0 && off == 99 && h.n == 0);
    CHECK(axm_heap_largest(&h, 3) == 0);
    /* first fit: the lowest aligned place */
    CHECK(axm_heap_alloc(&h, 100, 1, &off) == 0 && off == 0);
    CHECK(axm_heap_alloc(&h, 100, 64, &off) == 0 && off == 128);
    CHECK(axm_heap_alloc(&h, 20, 4, &off) == 0 && off == 100);          /* (the gap before the second) */
    CHECK(axm_heap_alloc(&h, 8, 8, &off) == 0 && off == 120);
    CHECK(axm_heap_alloc(&h, 9, 1, &off) == 0 && off == 228);
    CHECK(axm_heap_used(&h) == 100 + 100 + 20 + 8 + 9 && h.n == 5);
    CHECK(!axm_heap_free(&h, 100, 21) && !axm_heap_free(&h, 101, 20) && axm_heap_free(&h, 100, 20) && !axm_heap_free(&h, 100, 20));
    CHECK(axm_heap_alloc(&h, 24, 1, &off) == 0 && off == 237);          /* (20 bytes at 100 do not hold 24) */
    CHECK(axm_heap_alloc(&h, 20, 1, &off) == 0 && off == 100);
    /* the whole heap, when it is empty, and not a byte more */
    axm_heap_fini(&h);
    axm_heap_init(&h, M3_HEAP);
    CHECK(axm_heap_alloc(&h, M3_HEAP, 4096, &off) == 0 && off == 0 && axm_heap_alloc(&h, 1, 1, &off) < 0 && axm_heap_largest(&h, 1) == 0);
    CHECK(axm_heap_free(&h, 0, M3_HEAP) && axm_heap_largest(&h, 1) == M3_HEAP);
    /* an alignment larger than what is left */
    CHECK(axm_heap_alloc(&h, 1, 1, &off) == 0 && off == 0 && axm_heap_alloc(&h, 1, 8192, &off) < 0 &&
          axm_heap_alloc(&h, 1, 1ull << 63, &off) < 0 && axm_heap_largest(&h, 4096) == 0);
    axm_heap_fini(&h);

    /* many ranges taken and given back in a made-up order, against a count of the bytes kept here: never two on
     * one byte, every one aligned and inside, always the lowest place that fits */
    axm_heap_init(&h, M3_HEAP);
    memset(taken, 0, sizeof(taken));
    memset(r, 0, sizeof(r));
    for (unsigned int step = 0; step < 4000; step++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        const unsigned int pick = (unsigned int)(seed >> 33) % 64;

        if (r[pick].live) {
            if (!axm_heap_free(&h, r[pick].offset, r[pick].size)) {
                CHECK(!"a range that was taken is given back");
                break;
            }
            memset(taken + r[pick].offset, 0, (size_t)r[pick].size);
            r[pick].live = false;
        } else {
            const uint64_t size = 1 + (seed >> 40) % 300, align = 1ull << ((seed >> 50) % 7);
            uint64_t want = UINT64_MAX;
            int ret;

            for (uint64_t at = 0; at + size <= M3_HEAP && want == UINT64_MAX; at += align) {
                uint64_t i = 0;

                while (i < size && !taken[at + i])
                    i++;
                if (i == size)
                    want = at;
            }
            off = UINT64_MAX;
            ret = axm_heap_alloc(&h, size, align, &off);
            if ((want == UINT64_MAX) != (ret < 0) || (ret == 0 && off != want)) {
                CHECK(!"the lowest aligned place that is free, or none if there is none");
                break;
            }
            if (ret == 0) {
                memset(taken + off, 1, (size_t)size);
                r[pick].offset = off, r[pick].size = size, r[pick].live = true;
                nr++;
            }
        }
        if (!m3_heap_agrees(&h, taken)) {
            CHECK(!"what the heap says is used and what is largest is what is");
            break;
        }
    }
    CHECK(nr > 500);
    axm_heap_fini(&h);

    /* a placement heap: ranges where the program says, on each other if it says so; each byte counts once */
    axm_heap_init(&h, M3_HEAP);
    CHECK(axm_heap_place(&h, 0, 0) < 0 && axm_heap_place(&h, M3_HEAP, 1) < 0 && axm_heap_place(&h, 1, M3_HEAP) < 0 &&
          axm_heap_place(&h, UINT64_MAX, 2) < 0 && axm_heap_place(&h, 8, UINT64_MAX) < 0 && h.n == 0);
    CHECK(axm_heap_place(&h, 1000, 500) == 0 && axm_heap_place(&h, 1200, 100) == 0 && axm_heap_place(&h, 1400, 600) == 0 &&
          axm_heap_place(&h, 0, 10) == 0 && axm_heap_place(&h, M3_HEAP - 1, 1) == 0);
    CHECK(axm_heap_used(&h) == 1000 + 10 + 1 && h.n == 5);
    CHECK(axm_heap_largest(&h, 1) == M3_HEAP - 1 - 2000 && axm_heap_largest(&h, 1024) == 4095 - 2048);
    CHECK(axm_heap_free(&h, 1200, 100) && axm_heap_used(&h) == 1011 && axm_heap_free(&h, 1000, 500) && axm_heap_used(&h) == 611);
    /* (first fit goes around ranges that lie on each other: 1200 bytes fit behind the first ten, and then 100
     * do not fit in the 90 before 1300, nor anywhere before the end of the range that reaches 2000) */
    CHECK(axm_heap_place(&h, 1300, 200) == 0 && axm_heap_alloc(&h, 1200, 1, &off) == 0 && off == 10);
    CHECK(axm_heap_alloc(&h, 100, 1, &off) == 0 && off == 2000 && axm_heap_alloc(&h, 90, 2, &off) == 0 && off == 1210);
    axm_heap_fini(&h);
    /* a range that lies inside another: the search for room does not go back to the inner one's end */
    axm_heap_init(&h, M3_HEAP);
    CHECK(axm_heap_place(&h, 1000, 500) == 0 && axm_heap_place(&h, 1200, 100) == 0);
    CHECK(axm_heap_largest(&h, 1) == M3_HEAP - 1500 && axm_heap_used(&h) == 500);   /* (room begins behind the outer one) */
    CHECK(axm_heap_alloc(&h, 1100, 1, &off) == 0 && off == 1500);
    CHECK(axm_heap_largest(&h, 1) == M3_HEAP - 2600 && axm_heap_used(&h) == 500 + 1100);
    axm_heap_fini(&h);
    /* a heap as large as a number can say (only its ranges are kept here): a place that cannot be rounded up to
     * its alignment is no place, it does not wrap around to the heap's beginning */
    axm_heap_init(&h, UINT64_MAX);
    CHECK(axm_heap_place(&h, 0, UINT64_MAX - 100) == 0 && axm_heap_alloc(&h, 8, 4096, &off) < 0 && axm_heap_alloc(&h, 8, 1ull << 63, &off) < 0);
    CHECK(axm_heap_largest(&h, 4096) == 0 && axm_heap_largest(&h, 1) == 100);
    /* (the place behind the range is odd: nothing aligned to 4 fits there, 100 bytes aligned to nothing do) */
    CHECK(axm_heap_alloc(&h, 100, 4, &off) < 0 && axm_heap_alloc(&h, 100, 1, &off) == 0 && off == UINT64_MAX - 100);
    axm_heap_fini(&h);
    /* more ranges than the first table holds: it grows */
    axm_heap_init(&h, M3_HEAP);
    for (unsigned int i = 0; i < 200; i++)
        CHECK(axm_heap_alloc(&h, 16, 16, &off) == 0 && off == 16 * i);
    CHECK(h.n == 200 && axm_heap_used(&h) == 3200 && axm_heap_largest(&h, 1) == M3_HEAP - 3200);
    for (unsigned int i = 0; i < 200; i += 2)
        CHECK(axm_heap_free(&h, 16 * i, 16));
    CHECK(h.n == 100 && axm_heap_largest(&h, 32) == M3_HEAP - 3200 && axm_heap_alloc(&h, 17, 1, &off) == 0 && off == 3200);
    axm_heap_fini(&h);
}
