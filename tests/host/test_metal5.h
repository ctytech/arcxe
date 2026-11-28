/* SPDX-License-Identifier: MIT */
/*
 * Host tests for the plain C that came with drawables (docs/HOW-IT-WORKS.md section 8, "How a layer gets its
 * drawables"):
 *
 *   axm_surface.h              whether an IOSurface's memory can be given to the card, where a texture's picture
 *                              lies in it, and when a command buffer tells a drawable that it is presented
 *   axm_sampler_anisotropy     (axm_bind.h) the anisotropy a sampler state is given on the card
 *   axm_spv_simd_groups        (axm_spirv.h) whether a kernel counts on the threads of a SIMD group running in step
 *
 * Included by test_core.c after test_metal4.h.
 */
#include "axm_surface.h"

/* (the surface's memory as it was before stage 18: how far it is mapped beyond its own bytes is not known) */
#define PLAN(base, size, ...) axm_surface_plan(base, size, 0, __VA_ARGS__)

static void test_metal_surface(void)
{
    enum { PAGE = 4096 };
    const uint64_t base = 0x10af5a000ull;
    struct axm_surface_place p;

    /* a layer's surfaces as they were measured on the card: BGRA, rows padded to 256 bytes, whole pages */
    static const struct { uint32_t w, h; uint64_t row, size; } seen[] = {
        { 64, 48, 256, 12288 }, { 1, 1, 256, 4096 }, { 33, 17, 256, 8192 }, { 100, 50, 512, 28672 },
        { 641, 479, 2816, 1351680 }, { 1000, 700, 4096, 2867200 }, { 2560, 1440, 10240, 14745600 },
    };
    for (unsigned i = 0; i < sizeof(seen) / sizeof(seen[0]); i++) {
        memset(&p, 0xee, sizeof(p));
        CHECK(PLAN(base, seen[i].size, base, seen[i].row, seen[i].w, seen[i].h, 4, PAGE, &p) == NULL);
        CHECK(p.offset == 0 && p.row_pixels == seen[i].row / 4 && p.bytes == seen[i].size);
        /* what the copy touches: every row but the last whole, the last as far as its last pixel */
        CHECK(axm_surface_extent(seen[i].row, seen[i].w, seen[i].h, 4) == (uint64_t)(seen[i].h - 1) * seen[i].row + (uint64_t)seen[i].w * 4);
        CHECK(axm_surface_extent(seen[i].row, seen[i].w, seen[i].h, 4) <= seen[i].size);
    }
    /* the extent itself */
    CHECK(axm_surface_extent(256, 64, 1, 4) == 256 && axm_surface_extent(256, 1, 1, 4) == 4 && axm_surface_extent(256, 1, 2, 4) == 260);
    CHECK(axm_surface_extent(512, 64, 3, 8) == 2 * 512 + 512 && axm_surface_extent(100, 10, 5, 4) == 440);
    CHECK(axm_surface_extent(256, 0, 4, 4) == 0 && axm_surface_extent(256, 4, 0, 4) == 0 && axm_surface_extent(256, 4, 4, 0) == 0 &&
          axm_surface_extent(0, 4, 4, 4) == 0);
    /* (one that does not fit a number: nothing, not a small number) */
    CHECK(axm_surface_extent(UINT64_MAX / 2, 4, 4, 4) == 0 && axm_surface_extent(UINT64_MAX, 1, 2, 1) == 0);
    CHECK(axm_surface_extent(UINT64_MAX - 3, 1, 1, 4) == 4 && axm_surface_extent((UINT64_MAX - 4) / 3, 1, 4, 4) == (UINT64_MAX - 4) / 3 * 3 + 4);

    /* a surface that is exactly as large as the picture, and one a byte too small in each way */
    CHECK(PLAN(base, 2 * PAGE, base, 1024, 256, 8, 4, PAGE, &p) == NULL && p.row_pixels == 256 && p.bytes == 2 * PAGE);
    CHECK(PLAN(base, 2 * PAGE, base, 1024, 256, 9, 4, PAGE, &p) != NULL && p.bytes == 0 && p.row_pixels == 0 && p.offset == 0);
    CHECK(PLAN(base, 2 * PAGE, base, 1024, 257, 8, 4, PAGE, &p) != NULL);
    /* the last row need not be whole: 7 rows of 1024 and 256 bytes of the eighth end 768 bytes before the end */
    CHECK(PLAN(base, 2 * PAGE, base, 1024, 64, 8, 4, PAGE, &p) == NULL);
    CHECK(PLAN(base, 2 * PAGE, base + 768, 1024, 64, 8, 4, PAGE, &p) == NULL && p.offset == 768);
    CHECK(PLAN(base, 2 * PAGE, base + 772, 1024, 64, 8, 4, PAGE, &p) != NULL);
    /* rows as short as the picture; shorter */
    CHECK(PLAN(base, PAGE, base, 400, 100, 10, 4, PAGE, &p) == NULL && p.row_pixels == 100);
    CHECK(PLAN(base, PAGE, base, 396, 100, 10, 4, PAGE, &p) != NULL);
    /* rows that are not whole pixels */
    CHECK(PLAN(base, PAGE, base, 402, 100, 10, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 4 * PAGE, base, 1028, 64, 8, 8, PAGE, &p) != NULL);
    CHECK(PLAN(base, 4 * PAGE, base, 1032, 64, 8, 8, PAGE, &p) == NULL && p.row_pixels == 129);
    /* memory that does not begin, or does not end, on a page; none; a page size of nothing or not a power of two */
    CHECK(PLAN(base + 16, 2 * PAGE, base + 16, 1024, 256, 8, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 2 * PAGE - 16, base, 1024, 256, 7, 4, PAGE, &p) != NULL);
    CHECK(PLAN(0, 2 * PAGE, 0, 1024, 256, 8, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 0, base, 1024, 256, 8, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 2 * PAGE, base, 1024, 256, 8, 4, 0, &p) != NULL);
    CHECK(PLAN(base, 3 * 4096, base, 1024, 256, 8, 4, 3 * 4096, &p) != NULL);
    /* (a page size that is not a power of two, with memory whose address and size have none of the bits of that
     * size less one: still refused, and for that reason) */
    CHECK(PLAN(0x10af54000ull, 0x4000, 0x10af54000ull, 1024, 256, 8, 4, 0x3000, &p) != NULL);
    CHECK(strstr(PLAN(0x10af54000ull, 0x4000, 0x10af54000ull, 1024, 256, 8, 4, 0x3000, &p), "takes no memory") != NULL);
    /* (each refusal says its own reason: the driver writes it into its trace) */
    CHECK(strstr(PLAN(base, 2 * PAGE, base, 1024, 256, 8, 4, 0, &p), "takes no memory") != NULL);
    CHECK(strstr(PLAN(base, 0, base, 1024, 256, 8, 4, PAGE, &p), "no memory in this process") != NULL);
    CHECK(strstr(PLAN(0, 2 * PAGE, 0, 1024, 256, 8, 4, PAGE, &p), "no memory in this process") != NULL);
    CHECK(strstr(PLAN(base + 16, 2 * PAGE, base + 16, 1024, 256, 8, 4, PAGE, &p), "on a page") != NULL);
    CHECK(strstr(PLAN(base, 2 * PAGE, base, 1024, 257, 8, 4, PAGE, &p), "shorter than the texture") != NULL);
    CHECK(strstr(PLAN(base, 2 * PAGE, base, 1024, 256, 9, 4, PAGE, &p), "reaches beyond") != NULL);
    /* (a larger page: what is whole 4 KiB pages is not whole 16 KiB pages) */
    CHECK(PLAN(base, 2 * PAGE, base, 1024, 256, 8, 4, 16384, &p) != NULL);
    CHECK(PLAN(0x10af5c000ull, 16384, 0x10af5c000ull, 1024, 256, 8, 4, 16384, &p) == NULL);
    /* a plane of a surface with several: inside the memory, at a whole pixel and a whole word */
    CHECK(PLAN(base, 8 * PAGE, base + 4 * PAGE, 1024, 256, 16, 4, PAGE, &p) == NULL && p.offset == 4 * PAGE && p.bytes == 8 * PAGE);
    CHECK(PLAN(base, 8 * PAGE, base + 4 * PAGE, 1024, 256, 17, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 8 * PAGE, base + 4 * PAGE + 2, 1024, 64, 8, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 8 * PAGE, base + 4 * PAGE + 2, 1024, 64, 8, 2, PAGE, &p) != NULL);     /* (whole pixels, not whole words) */
    CHECK(PLAN(base, 8 * PAGE, base + 4 * PAGE + 4, 1024, 64, 8, 2, PAGE, &p) == NULL && p.offset == 4 * PAGE + 4);
    CHECK(PLAN(base, 8 * PAGE, base + 4 * PAGE + 4, 1024, 64, 8, 8, PAGE, &p) != NULL);     /* (whole words, not whole pixels) */
    /* a plane before the memory, at its end, behind it */
    CHECK(PLAN(base, 2 * PAGE, base - 4, 1024, 16, 1, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 2 * PAGE, base + 2 * PAGE, 1024, 16, 1, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 2 * PAGE, base + 2 * PAGE - 4, 1024, 1, 1, 4, PAGE, &p) == NULL && p.offset == 2 * PAGE - 4);
    CHECK(PLAN(base, 2 * PAGE, base + 2 * PAGE - 4, 1024, 2, 1, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 2 * PAGE, base + 4 * PAGE, 1024, 1, 1, 4, PAGE, &p) != NULL);
    /* memory at the top of the address space, and numbers that wrap */
    CHECK(PLAN(UINT64_MAX - 2 * PAGE + 1, 2 * PAGE, UINT64_MAX - 2 * PAGE + 1, 1024, 256, 8, 4, PAGE, &p) != NULL);
    CHECK(PLAN(UINT64_MAX - 4 * PAGE + 1, 2 * PAGE, UINT64_MAX - 4 * PAGE + 1, 1024, 256, 8, 4, PAGE, &p) == NULL);
    CHECK(PLAN(base, 2 * PAGE, base, UINT64_MAX - 3, 1, 2, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 2 * PAGE, base, (uint64_t)UINT32_MAX * 4 + 4, 1, 1, 4, PAGE, &p) != NULL);     /* (a row of 2^32 pixels) */
    CHECK(PLAN(base, 1ull << 40, base, (uint64_t)UINT32_MAX * 4, 1, 1, 4, PAGE, &p) == NULL && p.row_pixels == UINT32_MAX);
    /* a texture or a row of nothing */
    CHECK(PLAN(base, 2 * PAGE, base, 1024, 0, 8, 4, PAGE, &p) != NULL && PLAN(base, 2 * PAGE, base, 1024, 8, 0, 4, PAGE, &p) != NULL);
    CHECK(PLAN(base, 2 * PAGE, base, 0, 8, 8, 4, PAGE, &p) != NULL);

    /* presenting: only a command buffer that completed, and has no error */
    CHECK(axm_present_goes(true, false) && !axm_present_goes(false, false) && !axm_present_goes(true, true) && !axm_present_goes(false, true));
    CHECK(AXM_PRESENT_NOW == 0 && AXM_PRESENT_AT_TIME == 1 && AXM_PRESENT_AFTER_DURATION == 2);
}

static void test_metal_anisotropy(void)
{
    struct axm_sampler_state s;

    memset(&s, 0, sizeof(s));
    /* linear filters: the state's number, as far as the card goes */
    s.min_filter = s.mag_filter = AXM_FILTER_LINEAR;
    for (unsigned n = 0; n <= 16; n++) {
        s.max_anisotropy = (uint16_t)n;
        CHECK(axm_sampler_anisotropy(&s, 16) == (n > 1 ? n : 1));
        CHECK(axm_sampler_anisotropy(&s, 8) == (n > 8 ? 8 : n > 1 ? n : 1));
        CHECK(axm_sampler_anisotropy(&s, 2) == (n > 1 ? 2 : 1));
        /* a card without the filter */
        CHECK(axm_sampler_anisotropy(&s, 0) == 1 && axm_sampler_anisotropy(&s, 1) == 1);
    }
    s.max_anisotropy = 16;
    /* a mip filter does not matter */
    for (unsigned mip = 0; mip < 3; mip++) {
        s.mip_filter = (uint8_t)mip;
        CHECK(axm_sampler_anisotropy(&s, 16) == 16);
    }
    /* a nearest filter, either one or both: no anisotropic filter, whatever the number (the card's would take
     * linear taps where the program asked for texels) */
    s.min_filter = AXM_FILTER_NEAREST;
    CHECK(axm_sampler_anisotropy(&s, 16) == 1);
    s.mag_filter = AXM_FILTER_NEAREST;
    CHECK(axm_sampler_anisotropy(&s, 16) == 1);
    s.min_filter = AXM_FILTER_LINEAR;
    CHECK(axm_sampler_anisotropy(&s, 16) == 1);
    s.mag_filter = AXM_FILTER_LINEAR;
    CHECK(axm_sampler_anisotropy(&s, 16) == 16);
    /* (what a filter is goes by the two values the driver knows, not by "not nearest") */
    s.min_filter = 2;
    CHECK(axm_sampler_anisotropy(&s, 16) == 1);
}

/* A module of the given instructions behind a header whose bound is `bound`. Returns its length in bytes. */
static size_t m5_module(uint32_t *out, uint32_t bound, const uint32_t *body, size_t words)
{
    out[0] = AXM_SPV_MAGIC;
    out[1] = 0x00010500;
    out[2] = 0;
    out[3] = bound;
    out[4] = 0;
    memcpy(out + 5, body, words * sizeof(*out));
    return (5 + words) * sizeof(*out);
}

static void test_metal_simd_groups(void)
{
    enum { CAP = 2u << 16 | 17, TYPE_INT = 4u << 16 | 21, CONSTANT = 4u << 16 | 43, BARRIER = 4u << 16 | 224 };
    uint32_t m[64];
    size_t bytes;

    /* Metal's simdgroup_barrier as the translator writes it: OpControlBarrier with the subgroup as its scope */
    {
        const uint32_t body[] = { CAP, 1, TYPE_INT, 1, 32, 0, CONSTANT, 1, 2, 3, CONSTANT, 1, 3, 264, BARRIER, 2, 2, 3 };
        bytes = m5_module(m, 4, body, sizeof(body) / 4);
        CHECK(axm_spv_simd_groups(m, bytes) == 1);
        /* cut short at every length, and with every word damaged three ways: an answer, and no read beyond it */
        for (size_t len = 0; len <= bytes; len++) {
            void *base = NULL;
            size_t mapped = 0;
            uint32_t *copy = m3_guarded(m, len, &base, &mapped);

            if (len & 3) {
                CHECK(axm_spv_simd_groups(m, len) == -1);
            } else if (copy || !len) {
                const int r = axm_spv_simd_groups(copy ? copy : m, len);

                CHECK(len == bytes ? r == 1 : (r == -1 || r == 0));
            }
            if (base)
                munmap(base, mapped);
        }
        for (size_t i = 0; i < bytes / 4; i++) {
            static const uint32_t flips[3] = { 0x1, 0x10000, 0xffffffff };

            for (int k = 0; k < 3; k++) {
                void *base = NULL;
                size_t mapped = 0;
                uint32_t *copy = m3_guarded(m, bytes, &base, &mapped);

                if (!copy)
                    continue;
                copy[i] ^= flips[k];
                const int r = axm_spv_simd_groups(copy, bytes);
                CHECK(r == -1 || r == 0 || r == 1);
                munmap(base, mapped);
            }
        }
    }
    /* a barrier for the whole threadgroup (scope 2) is not one; nor one whose memory scope alone is the subgroup */
    {
        const uint32_t body[] = { CAP, 1, TYPE_INT, 1, 32, 0, CONSTANT, 1, 2, 2, CONSTANT, 1, 3, 3, BARRIER, 2, 3, 3 };
        bytes = m5_module(m, 4, body, sizeof(body) / 4);
        CHECK(axm_spv_simd_groups(m, bytes) == 0);
        /* the same with the execution scope the subgroup and the memory scope the threadgroup */
        m[5 + 15] = 3, m[5 + 16] = 2;
        CHECK(axm_spv_simd_groups(m, bytes) == 1);
    }
    /* no barrier at all, though the module has a constant 3; and a barrier whose scope is no constant of the module */
    {
        const uint32_t body[] = { CAP, 1, TYPE_INT, 1, 32, 0, CONSTANT, 1, 2, 3 };
        bytes = m5_module(m, 4, body, sizeof(body) / 4);
        CHECK(axm_spv_simd_groups(m, bytes) == 0);
    }
    {
        const uint32_t body[] = { CAP, 1, TYPE_INT, 1, 32, 0, CONSTANT, 1, 2, 3, BARRIER, 3, 2, 2 };
        bytes = m5_module(m, 4, body, sizeof(body) / 4);
        CHECK(axm_spv_simd_groups(m, bytes) == 0);
        /* (a scope beyond the module's IDs is not looked up) */
        m[5 + 11] = 4;
        CHECK(axm_spv_simd_groups(m, bytes) == 0);
        m[5 + 11] = 0x7fffffff;
        CHECK(axm_spv_simd_groups(m, bytes) == 0);
    }
    /* a constant of 64 bits whose low word is 3 is no scope (five words), and one whose value is 3 but which is
     * defined behind the barrier is not what the barrier named */
    {
        const uint32_t body[] = { CAP, 1, TYPE_INT, 1, 64, 0, 5u << 16 | 43, 1, 2, 3, 0, BARRIER, 2, 2, 2 };
        bytes = m5_module(m, 4, body, sizeof(body) / 4);
        CHECK(axm_spv_simd_groups(m, bytes) == 0);
    }
    {
        const uint32_t body[] = { CAP, 1, TYPE_INT, 1, 32, 0, BARRIER, 2, 2, 2, CONSTANT, 1, 2, 3 };
        bytes = m5_module(m, 4, body, sizeof(body) / 4);
        CHECK(axm_spv_simd_groups(m, bytes) == 0);
    }
    /* the capabilities for operations across a subgroup (61 to 68), and their neighbours */
    for (uint32_t cap = 55; cap <= 75; cap++) {
        const uint32_t body[] = { CAP, 1, CAP, cap, TYPE_INT, 1, 32, 0 };
        bytes = m5_module(m, 2, body, sizeof(body) / 4);
        CHECK(axm_spv_simd_groups(m, bytes) == (cap >= 61 && cap <= 68));
    }
    /* what is no module: another first word, a bound of nothing, a bound larger than the module has words, an
     * instruction of no words, one that reaches beyond the end */
    {
        const uint32_t body[] = { CAP, 1, TYPE_INT, 1, 32, 0, CONSTANT, 1, 2, 3, CONSTANT, 1, 3, 264, BARRIER, 2, 2, 3 };
        bytes = m5_module(m, 4, body, sizeof(body) / 4);
        m[0] ^= 1;
        CHECK(axm_spv_simd_groups(m, bytes) == -1);
        m[0] ^= 1;
        m[3] = 0;
        CHECK(axm_spv_simd_groups(m, bytes) == -1);
        m[3] = (uint32_t)(bytes / 4) + 1;
        CHECK(axm_spv_simd_groups(m, bytes) == -1);
        m[3] = (uint32_t)(bytes / 4);
        CHECK(axm_spv_simd_groups(m, bytes) == 1);
        m[3] = 4;
        m[5] = 17;                                  /* (a length of 0) */
        CHECK(axm_spv_simd_groups(m, bytes) == -1);
        m[5] = CAP;
        m[5 + 14] = 5u << 16 | 224;                 /* (the last instruction a word longer than the module) */
        CHECK(axm_spv_simd_groups(m, bytes) == -1);
        CHECK(axm_spv_simd_groups(m, 16) == -1 && axm_spv_simd_groups(m, 0) == -1 && axm_spv_simd_groups(m, bytes - 1) == -1);
    }
    /* only a capability is a capability, and only a barrier a barrier: an integer type whose ID is the number of a
     * subgroup capability (the module's bound is 70, so it is as many words long), and a decoration of the
     * constant that is the subgroup's scope */
    {
        uint32_t big[5 + 70];
        uint32_t body[70];

        for (size_t i = 0; i < 70; i++)
            body[i] = 1u << 16;                     /* OpNop */
        body[0] = CAP, body[1] = 1;
        body[2] = TYPE_INT, body[3] = 64, body[4] = 32, body[5] = 0;
        bytes = m5_module(big, 70, body, 70);
        CHECK(axm_spv_simd_groups(big, bytes) == 0);
    }
    {
        const uint32_t body[] = { CAP, 1, 4u << 16 | 71, 2, 34, 0, TYPE_INT, 1, 32, 0, CONSTANT, 1, 2, 3 };
        bytes = m5_module(m, 4, body, sizeof(body) / 4);
        CHECK(axm_spv_simd_groups(m, bytes) == 0);
        /* (the decoration behind the constant, where the constant is known when it is read) */
        const uint32_t behind[] = { CAP, 1, TYPE_INT, 1, 32, 0, CONSTANT, 1, 2, 3, 4u << 16 | 71, 2, 34, 0 };
        bytes = m5_module(m, 4, behind, sizeof(behind) / 4);
        CHECK(axm_spv_simd_groups(m, bytes) == 0);
    }
    /* the kernels the translator made for the other tests use no SIMD group */
    CHECK(axm_spv_simd_groups(spirv_probe_a, sizeof(spirv_probe_a)) == 0);
    CHECK(AXM_SIMD_GROUP_THREADS == 32);
}
