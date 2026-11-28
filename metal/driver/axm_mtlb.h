/* SPDX-License-Identifier: MIT */
/*
 * The container of a Metal library ("MTLB"): a header, a list of functions (name, kind, where its bitcode is) and
 * the bitcode of each, one LLVM module per function. This reads the list. The layout is the one Apple's compiler
 * writes on macOS 26 (file version 2.9); it is not documented by Apple, and what does not fit is refused.
 *
 *   header, 88 bytes:  "MTLB"; ...; at 24 the function list's offset and size; at 72 the bitcode's offset and size
 *   function list:     a count (32 bits), then per function its size (32 bits) and tagged fields until "ENDT":
 *                      a four-letter tag, a 16-bit size, the value. NAME: the name, with its terminating zero;
 *                      TYPE: one byte (0 vertex, 1 fragment, 2 kernel); MDSZ: the bitcode's size (64 bits);
 *                      OFFT: three 64-bit offsets, the third the bitcode's, from the start of the bitcode part
 *
 * A library can come from a program's own file, so nothing is believed: every offset and size is checked against
 * the length before it is used. Plain C, so the host tests run it (tests/host/test_metal.h), also on libraries
 * that are cut short or damaged.
 */
#ifndef AXM_MTLB_H
#define AXM_MTLB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline uint16_t axm_rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t axm_rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static inline uint64_t axm_rd64(const uint8_t *p) { return axm_rd32(p) | (uint64_t)axm_rd32(p + 4) << 32; }

struct axm_mtlb_function {
    char name[128];
    int type;                   /* 0 vertex, 1 fragment, 2 kernel; others are not entry points of a pipeline */
    uint64_t bitcode, size;     /* offset from the start of the library */
};

/* The functions of a library, or -1: every offset and size is checked against the length before it is used. */
static inline int axm_mtlb_functions(const uint8_t *lib, size_t len, struct axm_mtlb_function **out, unsigned int *count, char *err, size_t errlen)
{
    uint64_t list, list_size, bc, bc_size, p, end;
    struct axm_mtlb_function *f;
    uint32_t n, i;

    *out = NULL;
    *count = 0;
    if (len < 88 || memcmp(lib, "MTLB", 4)) {
        snprintf(err, errlen, "not a Metal library (no MTLB header)");
        return -1;
    }
    list = axm_rd64(lib + 24);
    list_size = axm_rd64(lib + 32);
    bc = axm_rd64(lib + 72);
    bc_size = axm_rd64(lib + 80);
    if (list > len || list_size > len - list || list_size < 4 || bc > len || bc_size > len - bc) {
        snprintf(err, errlen, "a Metal library whose parts lie outside it");
        return -1;
    }
    /* (the list's size does not count the word that holds the number of entries) */
    end = list + 4 + list_size <= len ? list + 4 + list_size : len;
    n = axm_rd32(lib + list);
    if (!n || n > 65536 || !(f = calloc(n, sizeof(*f)))) {
        snprintf(err, errlen, "a Metal library with %u functions", n);
        return -1;
    }
    p = list + 4;
    for (i = 0; i < n; i++) {
        uint64_t q, entry_end, offset = 0;
        bool have_name = false, have_size = false, have_offset = false;

        if (p + 4 > end)
            break;
        entry_end = p + axm_rd32(lib + p);
        if (entry_end > end || entry_end < p + 8)
            break;
        f[i].type = -1;
        for (q = p + 4; q + 4 <= entry_end; ) {
            const uint8_t *tag = lib + q;
            uint16_t size;

            if (!memcmp(tag, "ENDT", 4))
                break;
            if (q + 6 > entry_end)
                break;
            size = axm_rd16(lib + q + 4);
            q += 6;
            if (q + size > entry_end)
                break;
            if (!memcmp(tag, "NAME", 4) && size && size <= sizeof(f[i].name) && !lib[q + size - 1]) {
                memcpy(f[i].name, lib + q, size);
                have_name = true;
            } else if (!memcmp(tag, "TYPE", 4) && size >= 1) {
                f[i].type = lib[q];
            } else if (!memcmp(tag, "MDSZ", 4) && size >= 8) {
                f[i].size = axm_rd64(lib + q);
                have_size = true;
            } else if (!memcmp(tag, "OFFT", 4) && size >= 24) {
                offset = axm_rd64(lib + q + 16);       /* public metadata, private metadata, bitcode */
                have_offset = true;
            }
            q += size;
        }
        if (!have_name || !have_size || !have_offset || offset > bc_size || f[i].size > bc_size - offset || !f[i].size)
            break;
        f[i].bitcode = bc + offset;
        p = entry_end;
    }
    if (i != n) {
        free(f);
        snprintf(err, errlen, "a Metal library whose list of functions this driver cannot read (entry %u of %u)", i + 1, n);
        return -1;
    }
    *out = f;
    *count = n;
    return 0;
}

#endif
