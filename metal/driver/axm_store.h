/* SPDX-License-Identifier: MIT */
/*
 * A store of translated shaders on disk: what an entry is and when it is believed. Plain C, so that the host tests
 * run it (tests/host/test_metal6.h); the files themselves are axm_store.m's.
 *
 * Why: a function's way from AIR to SPIR-V goes through the shader translator, and that is slow: Core Animation's
 * renderer makes some hundreds of pipelines when it starts, 19 seconds of one processor on the test machine, in
 * every process, at every start. The translation of a function depends on nothing but the function's bitcode,
 * what the driver asks of the translator for it, and which translator and driver they are, so it can be kept.
 *
 * Where: in the user's own cache folder (~/Library/Caches/ArcXe/shaders/<builds>/, or what
 * ARCXE_METAL_SHADER_STORE names; ARCXE_METAL_SHADER_STORE=0: no store), one file per translation, named by its
 * key. A user without a home folder (WindowServer's is one) has no ~/Library/Caches; for such a process the
 * store is in the cache folder the system gives every user (confstr's _CS_DARWIN_USER_CACHE_DIR, under
 * /var/folders), which is that user's own and nobody else's. Nothing is ever written to a system location, and a
 * process of root's keeps no store at all.
 *
 * Beside the translations, under the same rules: what Mesa compiled from them. The way from SPIR-V to the
 * card's code is Mesa's compiler, ten seconds for the pipelines Core Animation's renderer makes when it starts
 * and twenty-two for one of SkyLight's shadow blurs. Mesa has a cache on disk of its own for exactly this (one
 * file per compiled shader, named by a key over the SPIR-V and the state it was compiled for). It is compiled
 * into the project's build of Mesa and off there; the driver switches it on for its own process and names the
 * directory: <store>/pipelines/<Mesa's build>/. That it is safe against a stale or damaged file is partly
 * Mesa's doing and partly the directory's:
 *   - stale: the directory is named by the UUID of the Mesa library that is loaded, so another build's files
 *     are in another directory; and Mesa puts its own mark of the build at the head of every file and compares it;
 *   - damaged: Mesa keeps a CRC-32 of each file's contents in the file and takes a file whose sum is not its
 *     contents' for a miss, compiles, and writes a good one;
 *   - somebody else's: the directory is this user's own, mode 0700, checked before Mesa is told of it, so no
 *     other user can have put a file there.
 *
 * An entry is a convenience and never an authority, so:
 *   - the key is a SHA-256 over everything the translation depends on, the two builds included: an entry of
 *     another translator or another driver is simply not found (stale entries cannot be read by mistake);
 *   - a file is read only if it is a regular file of this user's own that nobody else can write, in a directory
 *     of this user's own that nobody else can write: what is run on the card is not taken from anyone else;
 *   - what is read is checked from end to end before a byte of it is used: its head, its key, its lengths against
 *     the file's length, a sum over all of it, and that the SPIR-V begins as SPIR-V. A file that fails any of it
 *     (cut short by a full disk, damaged, written by something else) is taken away, the function is translated
 *     as if there had been none, and a good entry is written in its place;
 *   - a file is written beside its place and moved there when it is whole, so that no reader sees half of one.
 */
#ifndef AXM_STORE_H
#define AXM_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define AXM_STORE_MAGIC     0x53584d41u     /* "AMXS" in the file */
#define AXM_STORE_VERSION   1u
#define AXM_STORE_KEY       32              /* a SHA-256 */
#define AXM_STORE_MAX       (8u << 20)      /* an entry larger than this is not kept and not read */
#define AXM_SPIRV_MAGIC     0x07230203u

enum axm_store_kind {
    AXM_STORE_TRANSLATION = 1,      /* a: the SPIR-V the translator gave; b: its reflection (may be empty) */
    AXM_STORE_FACTS = 2,            /* a: what the driver reads off a function's text (one byte of flags); b: empty */
};

struct axm_store_head {
    uint32_t magic, version;
    uint8_t key[AXM_STORE_KEY];
    uint32_t kind;
    uint32_t a_bytes, b_bytes;
    uint32_t zero;                  /* (keeps the sum on an 8-byte boundary; must be 0) */
    uint64_t sum;                   /* over the head with this field 0, then a, then b */
};

/* FNV-1a, 64 bits: finds a damaged file; it is no protection against someone who means to change one (the
 * owner and mode rules are that). */
static inline uint64_t axm_store_sum(const void *data, size_t len, uint64_t h)
{
    const uint8_t *p = data;
    size_t i;

    for (i = 0; i < len; i++)
        h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}
#define AXM_STORE_SUM_START 0xcbf29ce484222325ull

static inline uint64_t axm_store_sum_of(const struct axm_store_head *head, const void *a, const void *b)
{
    struct axm_store_head h = *head;
    uint64_t s;

    h.sum = 0;
    s = axm_store_sum(&h, sizeof(h), AXM_STORE_SUM_START);
    s = axm_store_sum(a, head->a_bytes, s);
    return axm_store_sum(b, head->b_bytes, s);
}

/* How long an entry of these two parts is; 0 if it is not one that is kept (too large, or a part too large to count). */
static inline size_t axm_store_size(size_t a_bytes, size_t b_bytes)
{
    if (a_bytes > AXM_STORE_MAX || b_bytes > AXM_STORE_MAX || sizeof(struct axm_store_head) + a_bytes + b_bytes > AXM_STORE_MAX)
        return 0;
    return sizeof(struct axm_store_head) + a_bytes + b_bytes;
}

/* What makes a's bytes an entry of this kind at all: a translation is SPIR-V (whole words, a header, the magic),
 * facts are one byte. */
static inline bool axm_store_part_ok(uint32_t kind, const void *a, size_t a_bytes, size_t b_bytes)
{
    uint32_t first;

    if (kind == AXM_STORE_FACTS)
        return a_bytes == 1 && b_bytes == 0;
    if (kind != AXM_STORE_TRANSLATION || a_bytes < 20 || (a_bytes & 3))
        return false;
    memcpy(&first, a, 4);
    return first == AXM_SPIRV_MAGIC;
}

/* Writes an entry into out (cap bytes). Returns its length, or 0 if it is not one that is kept or does not fit. */
static inline size_t axm_store_pack(uint8_t *out, size_t cap, const uint8_t key[AXM_STORE_KEY], uint32_t kind, const void *a,
                                    size_t a_bytes, const void *b, size_t b_bytes)
{
    const size_t size = axm_store_size(a_bytes, b_bytes);
    struct axm_store_head h;

    if (!size || size > cap || !axm_store_part_ok(kind, a, a_bytes, b_bytes))
        return 0;
    memset(&h, 0, sizeof(h));
    h.magic = AXM_STORE_MAGIC;
    h.version = AXM_STORE_VERSION;
    memcpy(h.key, key, AXM_STORE_KEY);
    h.kind = kind;
    h.a_bytes = (uint32_t)a_bytes;
    h.b_bytes = (uint32_t)b_bytes;
    h.sum = axm_store_sum_of(&h, a, b);
    memcpy(out, &h, sizeof(h));
    memcpy(out + sizeof(h), a, a_bytes);
    if (b_bytes)
        memcpy(out + sizeof(h) + a_bytes, b, b_bytes);
    return size;
}

/*
 * Is this file's content the entry of this key and kind? NULL, with where its two parts lie in the file, or why
 * not. Nothing of the file is believed before all of it has been checked.
 */
static inline const char *axm_store_check(const uint8_t *file, size_t len, const uint8_t key[AXM_STORE_KEY], uint32_t kind,
                                          const uint8_t **a, uint32_t *a_bytes, const uint8_t **b, uint32_t *b_bytes)
{
    struct axm_store_head h;

    *a = *b = NULL;
    *a_bytes = *b_bytes = 0;
    if (!file || len < sizeof(h))
        return "shorter than an entry's head";
    if (len > AXM_STORE_MAX)
        return "longer than an entry may be";
    memcpy(&h, file, sizeof(h));
    if (h.magic != AXM_STORE_MAGIC)
        return "not an entry of this store";
    if (h.version != AXM_STORE_VERSION)
        return "an entry of another version of the store";
    if (h.zero)
        return "a head that is not an entry's";
    if (h.kind != kind)
        return "an entry of another kind";
    if (memcmp(h.key, key, AXM_STORE_KEY))
        return "an entry of another key";
    /* (the two lengths are the file's own word: they are measured against the file before they are used) */
    if (h.a_bytes > len - sizeof(h) || h.b_bytes > len - sizeof(h) - h.a_bytes || sizeof(h) + (size_t)h.a_bytes + h.b_bytes != len)
        return "lengths that are not the file's";
    if (!axm_store_part_ok(kind, file + sizeof(h), h.a_bytes, h.b_bytes))
        return kind == AXM_STORE_TRANSLATION ? "no SPIR-V where the SPIR-V should be" : "not the facts of a function";
    if (axm_store_sum_of(&h, file + sizeof(h), file + sizeof(h) + h.a_bytes) != h.sum)
        return "damaged (its sum is not its contents')";
    *a = file + sizeof(h);
    *a_bytes = h.a_bytes;
    *b = file + sizeof(h) + h.a_bytes;
    *b_bytes = h.b_bytes;
    return NULL;
}

/* The file's name for a key: 64 hexadecimal digits and ".axm" (out: at least 69 bytes). */
static inline void axm_store_name(const uint8_t key[AXM_STORE_KEY], char *out)
{
    static const char hex[] = "0123456789abcdef";
    int i;

    for (i = 0; i < AXM_STORE_KEY; i++) {
        out[2 * i] = hex[key[i] >> 4];
        out[2 * i + 1] = hex[key[i] & 15];
    }
    memcpy(out + 2 * AXM_STORE_KEY, ".axm", 5);
}

/* Is this name an entry's (and nothing that leads elsewhere)? */
static inline bool axm_store_name_ok(const char *name)
{
    size_t i;

    if (!name || strlen(name) != 2 * AXM_STORE_KEY + 4 || strcmp(name + 2 * AXM_STORE_KEY, ".axm"))
        return false;
    for (i = 0; i < 2 * AXM_STORE_KEY; i++)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f')))
            return false;
    return true;
}

/* May the store be kept in this directory, and may this file of it be believed? Only what is this user's own and
 * nobody else can write. And a process of root's keeps no store (euid 0: never). */
static inline bool axm_store_dir_ok(int is_dir, unsigned int owner, unsigned int mode, unsigned int euid)
{
    return euid != 0 && is_dir && owner == euid && !(mode & 022);
}

static inline bool axm_store_file_ok(int is_regular, unsigned int owner, unsigned int mode, unsigned int euid)
{
    return euid != 0 && is_regular && owner == euid && !(mode & 022);
}

/*
 * Which folder the store goes under. The places are tried in order: the user's own cache folder
 * (~/Library/Caches, or a sandboxed program's container's), then the cache folder the system gives every user.
 * The first is taken as it always was: there, a directory, this user's (the store's own folder inside it is
 * made 0700). The second only if nobody else can write it either: nothing was ever promised about it before.
 * -1: no place, no store. Root has none.
 */
struct axm_store_place {
    int exists, is_dir;             /* lstat succeeded; it is a directory (a link is not) */
    unsigned int owner, mode;
};

enum { AXM_STORE_PLACE_HOME = 0, AXM_STORE_PLACE_SYSTEM = 1, AXM_STORE_PLACES = 2 };

static inline int axm_store_pick(const struct axm_store_place p[AXM_STORE_PLACES], unsigned int euid)
{
    if (euid == 0)
        return -1;
    if (p[AXM_STORE_PLACE_HOME].exists && p[AXM_STORE_PLACE_HOME].is_dir && p[AXM_STORE_PLACE_HOME].owner == euid)
        return AXM_STORE_PLACE_HOME;
    if (p[AXM_STORE_PLACE_SYSTEM].exists && axm_store_dir_ok(p[AXM_STORE_PLACE_SYSTEM].is_dir, p[AXM_STORE_PLACE_SYSTEM].owner,
                                                             p[AXM_STORE_PLACE_SYSTEM].mode, euid))
        return AXM_STORE_PLACE_SYSTEM;
    return -1;
}

/* The name of a build's folder: the first eight bytes of a digest, as sixteen hexadecimal digits (out: 17 bytes). */
static inline void axm_store_build_name(const uint8_t digest[8], char *out)
{
    static const char hex[] = "0123456789abcdef";
    int i;

    for (i = 0; i < 8; i++) {
        out[2 * i] = hex[digest[i] >> 4];
        out[2 * i + 1] = hex[digest[i] & 15];
    }
    out[16] = 0;
}

/* Is this name a build's folder (and nothing that leads elsewhere)? */
static inline bool axm_store_build_name_ok(const char *name)
{
    return name && strlen(name) == 16 && strspn(name, "0123456789abcdef") == 16;
}

#endif
