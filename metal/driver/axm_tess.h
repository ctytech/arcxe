/* SPDX-License-Identifier: MIT */
/*
 * Tessellation. Metal has one function for it, the post-tessellation vertex function ([[patch(quad, 4)]]), and
 * says everything else with the pipeline descriptor, the vertex descriptor, the encoder and the draw: the factors
 * lie in a buffer of the program's, the control points and the data per patch in vertex buffers. Vulkan has three
 * stages: a vertex stage that runs for each control point, a control stage that runs for each patch and gives the
 * factors, and an evaluation stage. The translator makes the evaluation stage of Metal's function. This file
 * makes the two before it, as SPIR-V, for one pipeline state:
 *
 *   the vertex stage     hands on what it reads: the attributes of the control points, and those attributes "per
 *                        patch" of the function that step per instance or not at all (the card reads them as it
 *                        reads any vertex data); and the instance's number
 *   the control stage    hands the control points on; reads the patch's factors from the program's factor buffer
 *                        (halves; by the pipeline's step function; scaled, held to the pipeline's highest factor,
 *                        made a power of two where the partition mode says so); reads the data that steps per
 *                        patch from the program's buffers; and gives the patch's number
 *
 * and fits the evaluation stage to the pipeline: its spacing and winding, and the patch's number, which it reads
 * from the control stage instead of counting patches itself (a draw's first patch need not be 0, and a patch index
 * buffer names patches in any order).
 *
 * Which patch is which, as a device of Apple's has it (tools/metal/amt_metal3.m, metal3.tess.patch_index): the
 * i-th patch of a draw reads the factors of patch start + i; its number is start + i, or what the patch index
 * buffer holds there; its control points and its data per patch are those of its number.
 *
 * Plain C: the host tests make the stages for a few plans and read them back with the driver's own scan of a
 * module (tests/host/test_metal7.h); tools/arcxe-xlate.m writes them out, for spirv-val to be asked by hand.
 */
#ifndef AXM_TESS_H
#define AXM_TESS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AXM_TESS_SET            3       /* the control stage's own set: after the two functions' sets and the heap's */
#define AXM_TESS_DATA_MAX       4       /* buffers of data per patch a pipeline may read */
#define AXM_TESS_BIND_FACTORS   0
#define AXM_TESS_BIND_PATCHES   1       /* the patch index buffer */
#define AXM_TESS_BIND_DATA      2       /* and the AXM_TESS_DATA_MAX after it */
#define AXM_TESS_BINDINGS       (AXM_TESS_BIND_DATA + AXM_TESS_DATA_MAX)
#define AXM_TESS_LOCATION       31      /* the instance's number between the first two stages, the patch's between the last two */
#define AXM_TESS_ATTRS          31
#define AXM_TESS_MAX_POINTS     32

enum { AXM_TESS_TRIANGLE = 1, AXM_TESS_QUAD = 2 };      /* (MTLPatchType's values) */
enum { AXM_TESS_POW2 = 0, AXM_TESS_INTEGER = 1, AXM_TESS_FRACTIONAL_ODD = 2, AXM_TESS_FRACTIONAL_EVEN = 3 };   /* (MTLTessellationPartitionMode's) */
enum { AXM_TESS_STEP_CONSTANT = 0, AXM_TESS_STEP_PATCH = 1, AXM_TESS_STEP_INSTANCE = 2, AXM_TESS_STEP_BOTH = 3 };  /* (MTLTessellationFactorStepFunction's) */
enum { AXM_TESS_FLOAT = 0, AXM_TESS_SINT = 1, AXM_TESS_UINT = 2 };     /* (axm_spirv.h's AXM_COMP_*) */

/* What the control stage is told with each draw: its push constants. */
struct axm_tess_push {
    uint32_t patch_start;       /* the draw's first patch */
    uint32_t factor_half;       /* where the factors begin in the factor buffer, in halves (16 bits) */
    uint32_t instance_halves;   /* the factors' stride from instance to instance, in halves */
    uint32_t flags;             /* bit 0: there is a patch index buffer */
    float scale;                /* the encoder's factor scale (1 where the pipeline has none) */
    uint32_t patches_word;      /* where the patch index buffer's entries begin, in words (32 bits) */
    uint32_t data_word[AXM_TESS_DATA_MAX];  /* where each buffer of data per patch begins, in words */
};

struct axm_tess_attr {          /* an input of the evaluation stage */
    uint8_t location;           /* Metal's attribute index */
    bool patch;                 /* one for the patch (else one for each control point) */
    uint8_t comp;               /* AXM_TESS_FLOAT, _SINT, _UINT */
    uint8_t n;                  /* components, 1 to 4 */
};

struct axm_tess_iface {
    uint32_t nattrs;
    struct axm_tess_attr attr[AXM_TESS_ATTRS];
    bool reads_patch;           /* the stage reads the patch's number (SPIR-V's PrimitiveId) */
    bool patch_signed;          /* ... as a signed integer */
    uint32_t points;            /* how long its arrays of control points are; 0: it reads none */
};

struct axm_tess_plan {
    struct axm_tess_iface iface;
    uint32_t points;            /* control points to a patch */
    uint8_t domain;             /* AXM_TESS_TRIANGLE, AXM_TESS_QUAD */
    uint8_t partition;          /* AXM_TESS_POW2, ... */
    uint8_t step;               /* AXM_TESS_STEP_* */
    bool scaled;                /* the encoder's scale applies */
    bool clockwise;             /* the winding of the triangles the tessellator makes */
    uint32_t max_factor;
    uint32_t forwarded;         /* the locations the vertex stage reads and hands on, a bit each */
    uint32_t ndata;             /* the attributes per patch that the control stage reads from buffers */
    struct { uint8_t location, format, buffer; uint32_t offset; } data[AXM_TESS_ATTRS];     /* format: MTLVertexFormat; buffer: of buffer[] */
    uint32_t nbuffers;
    struct { uint8_t slot; uint32_t stride; } buffer[AXM_TESS_DATA_MAX];    /* slot: Metal's vertex buffer index */
};

/* --- what the evaluation stage reads ------------------------------------------------------------------------- */

static inline int axm_tess_fail_(char *err, size_t errlen, const char *what)
{
    if (err && errlen)
        snprintf(err, errlen, "%s", what);
    return -1;
}

/*
 * The inputs of the translator's evaluation stage: every input with a location (an array of something for each
 * control point, or something for the patch), and whether it reads the patch's number. 0, or -1 with the reason
 * (a module that does not parse, or an input that is a matrix, a struct or not of 32 bits).
 */
static inline int axm_tess_scan(const uint32_t *w, size_t bytes, struct axm_tess_iface *out, char *err, size_t errlen)
{
    struct tid { uint8_t kind; uint8_t comp, n; uint32_t a, b; };  /* kind: 1 scalar, 2 vector, 3 array (a: element, b: length id), 4 pointer (a: pointee, b: class) */
    const size_t words = bytes / 4;
    struct tid *ids;
    uint32_t *location, *constant;
    uint8_t *flags;                     /* 1: Patch, 2: has a location, 4: PrimitiveId */
    int result = -1;

    memset(out, 0, sizeof(*out));
    if (bytes < 20 || (bytes & 3) || w[0] != 0x07230203u || w[3] == 0 || w[3] > (1u << 20))
        return axm_tess_fail_(err, errlen, "the evaluation stage's module does not parse");
    const uint32_t bound = w[3];
    ids = calloc(bound, sizeof(*ids));
    location = calloc(bound, sizeof(*location));
    constant = calloc(bound, sizeof(*constant));
    flags = calloc(bound, 1);
    if (!ids || !location || !constant || !flags) {
        axm_tess_fail_(err, errlen, "no memory");
        goto done;
    }
    for (size_t at = 5; at < words;) {
        const uint32_t op = w[at] & 0xffff, len = w[at] >> 16;
        const uint32_t *o = w + at;

        if (!len || at + len > words) {
            axm_tess_fail_(err, errlen, "the evaluation stage's module does not parse");
            goto done;
        }
        at += len;
#define AXM_TESS_ID(x) ((x) < bound)
        if (op == 71 && len >= 3 && AXM_TESS_ID(o[1])) {            /* OpDecorate */
            if (o[2] == 30 && len >= 4) {
                location[o[1]] = o[3];
                flags[o[1]] |= 2;
            } else if (o[2] == 15) {
                flags[o[1]] |= 1;
            } else if (o[2] == 11 && len >= 4 && o[3] == 7) {
                flags[o[1]] |= 4;
            }
        } else if (op == 21 && len >= 4 && AXM_TESS_ID(o[1])) {     /* OpTypeInt */
            ids[o[1]] = (struct tid){ .kind = o[2] == 32 ? 1 : 0, .comp = o[3] ? AXM_TESS_SINT : AXM_TESS_UINT, .n = 1 };
        } else if (op == 22 && len >= 3 && AXM_TESS_ID(o[1])) {     /* OpTypeFloat */
            ids[o[1]] = (struct tid){ .kind = o[2] == 32 ? 1 : 0, .comp = AXM_TESS_FLOAT, .n = 1 };
        } else if (op == 23 && len >= 4 && AXM_TESS_ID(o[1]) && AXM_TESS_ID(o[2])) {   /* OpTypeVector */
            if (ids[o[2]].kind == 1 && o[3] >= 2 && o[3] <= 4)
                ids[o[1]] = (struct tid){ .kind = 2, .comp = ids[o[2]].comp, .n = (uint8_t)o[3] };
        } else if (op == 28 && len >= 4 && AXM_TESS_ID(o[1]) && AXM_TESS_ID(o[2]) && AXM_TESS_ID(o[3])) {  /* OpTypeArray */
            ids[o[1]] = (struct tid){ .kind = 3, .a = o[2], .b = o[3] };
        } else if (op == 32 && len >= 4 && AXM_TESS_ID(o[1]) && AXM_TESS_ID(o[3])) {   /* OpTypePointer */
            ids[o[1]] = (struct tid){ .kind = 4, .a = o[3], .b = o[2] };
        } else if (op == 43 && len >= 4 && AXM_TESS_ID(o[2])) {     /* OpConstant */
            constant[o[2]] = o[3];
        } else if (op == 59 && len >= 4 && AXM_TESS_ID(o[1]) && AXM_TESS_ID(o[2]) && o[3] == 1) {      /* OpVariable, Input */
            const uint32_t var = o[2];
            const struct tid *p = &ids[o[1]];

            if (p->kind != 4)
                continue;
            const struct tid *t = &ids[p->a];
            if (flags[var] & 4) {
                out->reads_patch = true;
                out->patch_signed = t->kind == 1 && t->comp == AXM_TESS_SINT;
                continue;
            }
            if (!(flags[var] & 2))
                continue;               /* (the other built-in inputs: the place in the patch) */
            if (location[var] >= AXM_TESS_ATTRS || out->nattrs == AXM_TESS_ATTRS) {
                axm_tess_fail_(err, errlen, "the evaluation stage reads an attribute beyond the 31 Metal has");
                goto done;
            }
            struct axm_tess_attr *a = &out->attr[out->nattrs];
            a->location = (uint8_t)location[var];
            a->patch = (flags[var] & 1) != 0;
            if (!a->patch) {
                const uint32_t n = t->kind == 3 ? constant[t->b] : 0;

                if (!n || n > AXM_TESS_MAX_POINTS || (out->points && out->points != n)) {
                    axm_tess_fail_(err, errlen, "the evaluation stage reads control points in a way this driver does not hand them on");
                    goto done;
                }
                out->points = n;
                t = &ids[t->a];
            }
            if (t->kind != 1 && t->kind != 2) {
                axm_tess_fail_(err, errlen, "the evaluation stage reads an attribute that is neither a number nor a vector of 32-bit numbers");
                goto done;
            }
            a->comp = t->comp;
            a->n = t->n;
            out->nattrs++;
        }
#undef AXM_TESS_ID
    }
    result = 0;
done:
    free(ids);
    free(location);
    free(constant);
    free(flags);
    return result;
}

/* --- a module being written ---------------------------------------------------------------------------------- */

enum { AXM_SB_HEAD = 0, AXM_SB_ENTRY, AXM_SB_DECO, AXM_SB_TYPES, AXM_SB_CODE, AXM_SB_SECTIONS };

struct axm_sb {
    uint32_t *w[AXM_SB_SECTIONS];
    uint32_t n[AXM_SB_SECTIONS], cap[AXM_SB_SECTIONS];
    uint32_t next;              /* the next id */
    bool bad;                   /* no memory */
    struct { uint32_t op, n, a[4], id; } memo[512];     /* the types and constants there are: each once */
    uint32_t nmemo;
};

static inline void axm_sb_put(struct axm_sb *b, int sec, uint32_t op, const uint32_t *a, uint32_t n)
{
    if (b->n[sec] + n + 1 > b->cap[sec]) {
        const uint32_t cap = (b->cap[sec] ? b->cap[sec] * 2 : 256) + n + 1;
        uint32_t *w = realloc(b->w[sec], cap * sizeof(uint32_t));

        if (!w) {
            b->bad = true;
            return;
        }
        b->w[sec] = w;
        b->cap[sec] = cap;
    }
    b->w[sec][b->n[sec]++] = ((n + 1) << 16) | op;
    for (uint32_t i = 0; i < n; i++)
        b->w[sec][b->n[sec]++] = a[i];
}
#define AXM_SB(b, sec, op, ...) \
    axm_sb_put((b), (sec), (op), (const uint32_t[]){ __VA_ARGS__ }, (uint32_t)(sizeof((const uint32_t[]){ __VA_ARGS__ }) / sizeof(uint32_t)))

/* A type (`constant` false: the result is the first word) or a constant (the result is the second): the one there is, or a new one. */
static inline uint32_t axm_sb_once(struct axm_sb *b, uint32_t op, const uint32_t *a, uint32_t n, bool constant)
{
    uint32_t words[5];

    for (uint32_t i = 0; i < b->nmemo; i++)
        if (b->memo[i].op == op && b->memo[i].n == n && !memcmp(b->memo[i].a, a, n * sizeof(uint32_t)))
            return b->memo[i].id;
    const uint32_t id = b->next++;
    if (n > 4 || b->nmemo == sizeof(b->memo) / sizeof(b->memo[0])) {
        b->bad = true;
        return id;
    }
    if (constant) {
        words[0] = a[0];
        words[1] = id;
        memcpy(words + 2, a + 1, (n - 1) * sizeof(uint32_t));
    } else {
        words[0] = id;
        memcpy(words + 1, a, n * sizeof(uint32_t));
    }
    axm_sb_put(b, AXM_SB_TYPES, op, words, n + 1);
    b->memo[b->nmemo].op = op;
    b->memo[b->nmemo].n = n;
    memcpy(b->memo[b->nmemo].a, a, n * sizeof(uint32_t));
    b->memo[b->nmemo++].id = id;
    return id;
}
#define AXM_SB_ONCE(b, op, constant, ...) \
    axm_sb_once((b), (op), (const uint32_t[]){ __VA_ARGS__ }, (uint32_t)(sizeof((const uint32_t[]){ __VA_ARGS__ }) / sizeof(uint32_t)), (constant))

static inline uint32_t axm_sb_void(struct axm_sb *b)  { static const uint32_t none[1]; return axm_sb_once(b, 19, none, 0, false); }
static inline uint32_t axm_sb_bool(struct axm_sb *b)  { static const uint32_t none[1]; return axm_sb_once(b, 20, none, 0, false); }
static inline uint32_t axm_sb_uint(struct axm_sb *b)  { return AXM_SB_ONCE(b, 21, false, 32, 0); }
static inline uint32_t axm_sb_int(struct axm_sb *b)   { return AXM_SB_ONCE(b, 21, false, 32, 1); }
static inline uint32_t axm_sb_float(struct axm_sb *b) { return AXM_SB_ONCE(b, 22, false, 32); }
static inline uint32_t axm_sb_scalar(struct axm_sb *b, uint8_t comp)
{
    return comp == AXM_TESS_FLOAT ? axm_sb_float(b) : comp == AXM_TESS_SINT ? axm_sb_int(b) : axm_sb_uint(b);
}
static inline uint32_t axm_sb_vec(struct axm_sb *b, uint8_t comp, uint32_t n)
{
    const uint32_t s = axm_sb_scalar(b, comp);

    return n <= 1 ? s : AXM_SB_ONCE(b, 23, false, s, n);
}
static inline uint32_t axm_sb_cu(struct axm_sb *b, uint32_t v) { return AXM_SB_ONCE(b, 43, true, axm_sb_uint(b), v); }
static inline uint32_t axm_sb_ci(struct axm_sb *b, int32_t v)  { return AXM_SB_ONCE(b, 43, true, axm_sb_int(b), (uint32_t)v); }
static inline uint32_t axm_sb_cf(struct axm_sb *b, float f)
{
    uint32_t bits;

    memcpy(&bits, &f, 4);
    return AXM_SB_ONCE(b, 43, true, axm_sb_float(b), bits);
}
static inline uint32_t axm_sb_array(struct axm_sb *b, uint32_t element, uint32_t n) { return AXM_SB_ONCE(b, 28, false, element, axm_sb_cu(b, n)); }
static inline uint32_t axm_sb_ptr(struct axm_sb *b, uint32_t sclass, uint32_t type) { return AXM_SB_ONCE(b, 32, false, sclass, type); }
static inline uint32_t axm_sb_var(struct axm_sb *b, uint32_t sclass, uint32_t type)
{
    const uint32_t id = b->next++;

    AXM_SB(b, AXM_SB_TYPES, 59, axm_sb_ptr(b, sclass, type), id, sclass);
    return id;
}
/* An instruction with a result of a type: the result. */
static inline uint32_t axm_sb_x(struct axm_sb *b, uint32_t op, uint32_t type, const uint32_t *a, uint32_t n)
{
    uint32_t words[8];
    const uint32_t id = b->next++;

    if (n > 6) {
        b->bad = true;
        return id;
    }
    words[0] = type;
    words[1] = id;
    memcpy(words + 2, a, n * sizeof(uint32_t));
    axm_sb_put(b, AXM_SB_CODE, op, words, n + 2);
    return id;
}
#define AXM_SB_X(b, op, type, ...) \
    axm_sb_x((b), (op), (type), (const uint32_t[]){ __VA_ARGS__ }, (uint32_t)(sizeof((const uint32_t[]){ __VA_ARGS__ }) / sizeof(uint32_t)))

/* The module's beginning: what it may use, and its entry point "main" of a model with these variables in its interface. */
static inline void axm_sb_begin(struct axm_sb *b, bool tessellation, uint32_t *glsl)
{
    memset(b, 0, sizeof(*b));
    b->next = 1;
    AXM_SB(b, AXM_SB_HEAD, 17, 1);                                  /* OpCapability Shader */
    if (tessellation)
        AXM_SB(b, AXM_SB_HEAD, 17, 3);                              /* OpCapability Tessellation */
    *glsl = b->next++;
    AXM_SB(b, AXM_SB_HEAD, 11, *glsl, 0x4c534c47, 0x6474732e, 0x3035342e, 0);  /* OpExtInstImport "GLSL.std.450" */
    AXM_SB(b, AXM_SB_HEAD, 14, 0, 1);                               /* OpMemoryModel Logical GLSL450 */
}

/* The whole module (SPIR-V 1.3), for the caller to free(); NULL if memory ran out on the way. */
static inline uint32_t *axm_sb_end(struct axm_sb *b, size_t *bytes)
{
    uint32_t total = 5, at = 5;
    uint32_t *out = NULL;

    for (int s = 0; s < AXM_SB_SECTIONS; s++)
        total += b->n[s];
    if (!b->bad && (out = malloc(total * sizeof(uint32_t)))) {
        out[0] = 0x07230203u;
        out[1] = 0x00010300u;
        out[2] = 0;
        out[3] = b->next;
        out[4] = 0;
        for (int s = 0; s < AXM_SB_SECTIONS; s++) {
            memcpy(out + at, b->w[s], b->n[s] * sizeof(uint32_t));
            at += b->n[s];
        }
        *bytes = total * sizeof(uint32_t);
    }
    for (int s = 0; s < AXM_SB_SECTIONS; s++)
        free(b->w[s]);
    return out;
}

/* OpEntryPoint of `model` named "main" with these interface variables. */
static inline void axm_sb_entry(struct axm_sb *b, uint32_t model, uint32_t fn, const uint32_t *vars, uint32_t n)
{
    uint32_t words[4 + 80];

    if (n > 80) {
        b->bad = true;
        return;
    }
    words[0] = model;
    words[1] = fn;
    words[2] = 0x6e69616d;      /* "main" */
    words[3] = 0;
    memcpy(words + 4, vars, n * sizeof(uint32_t));
    axm_sb_put(b, AXM_SB_ENTRY, 15, words, n + 4);
}

/* --- the vertex stage ---------------------------------------------------------------------------------------- */

/*
 * Reads every attribute of plan->forwarded as the evaluation stage declares it and writes it at the same location;
 * writes the instance's number (as Vulkan counts it: the draw's first instance included) at AXM_TESS_LOCATION.
 */
static inline uint32_t *axm_tess_vertex_spv(const struct axm_tess_plan *plan, size_t *bytes)
{
    struct axm_sb sb, *b = &sb;
    uint32_t glsl, vars[2 * AXM_TESS_ATTRS + 2], nvars = 0;
    uint32_t in[AXM_TESS_ATTRS], out[AXM_TESS_ATTRS], type[AXM_TESS_ATTRS], n = 0;

    axm_sb_begin(b, false, &glsl);
    for (uint32_t i = 0; i < plan->iface.nattrs; i++) {
        const struct axm_tess_attr *a = &plan->iface.attr[i];

        if (!(plan->forwarded & (1u << a->location)))
            continue;
        type[n] = axm_sb_vec(b, a->comp, a->n);
        in[n] = axm_sb_var(b, 1, type[n]);
        out[n] = axm_sb_var(b, 3, type[n]);
        AXM_SB(b, AXM_SB_DECO, 71, in[n], 30, a->location);
        AXM_SB(b, AXM_SB_DECO, 71, out[n], 30, a->location);
        vars[nvars++] = in[n];
        vars[nvars++] = out[n];
        n++;
    }
    const uint32_t instance = axm_sb_var(b, 1, axm_sb_int(b)), instance_out = axm_sb_var(b, 3, axm_sb_uint(b));
    AXM_SB(b, AXM_SB_DECO, 71, instance, 11, 43);                   /* BuiltIn InstanceIndex */
    AXM_SB(b, AXM_SB_DECO, 71, instance_out, 30, AXM_TESS_LOCATION);
    vars[nvars++] = instance;
    vars[nvars++] = instance_out;

    const uint32_t fn_type = AXM_SB_ONCE(b, 33, false, axm_sb_void(b)), fn = b->next++, label = b->next++;
    AXM_SB(b, AXM_SB_CODE, 54, axm_sb_void(b), fn, 0, fn_type);
    AXM_SB(b, AXM_SB_CODE, 248, label);
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t v = AXM_SB_X(b, 61, type[i], in[i]);

        AXM_SB(b, AXM_SB_CODE, 62, out[i], v);
    }
    const uint32_t signed_instance = AXM_SB_X(b, 61, axm_sb_int(b), instance);
    AXM_SB(b, AXM_SB_CODE, 62, instance_out, AXM_SB_X(b, 124, axm_sb_uint(b), signed_instance));
    axm_sb_put(b, AXM_SB_CODE, 253, NULL, 0);
    axm_sb_put(b, AXM_SB_CODE, 56, NULL, 0);
    axm_sb_entry(b, 0, fn, vars, nvars);
    return axm_sb_end(b, bytes);
}

/* --- the control stage --------------------------------------------------------------------------------------- */

/* A vertex format the control stage can read from a buffer: how many components, each of how many bytes, and of
 * what kind (0 float, 1 signed, 2 unsigned). false for one it cannot. */
static inline bool axm_tess_format(uint8_t format, uint8_t *n, uint8_t *size, uint8_t *kind)
{
    if (format >= 28 && format <= 31) { *n = (uint8_t)(format - 27); *size = 4; *kind = AXM_TESS_FLOAT; return true; }    /* Float..Float4 */
    if (format >= 32 && format <= 35) { *n = (uint8_t)(format - 31); *size = 4; *kind = AXM_TESS_SINT; return true; }     /* Int..Int4 */
    if (format >= 36 && format <= 39) { *n = (uint8_t)(format - 35); *size = 4; *kind = AXM_TESS_UINT; return true; }     /* UInt..UInt4 */
    if (format >= 25 && format <= 27) { *n = (uint8_t)(format - 23); *size = 2; *kind = AXM_TESS_FLOAT; return true; }    /* Half2..Half4 */
    if (format == 53) { *n = 1; *size = 2; *kind = AXM_TESS_FLOAT; return true; }                                         /* Half */
    return false;
}

/* 0 if the control stage can be made for the plan, else -1 with the reason. */
static inline int axm_tess_check(const struct axm_tess_plan *plan, char *err, size_t errlen)
{
    if (plan->domain != AXM_TESS_TRIANGLE && plan->domain != AXM_TESS_QUAD)
        return axm_tess_fail_(err, errlen, "a patch that is neither a triangle nor a quad");
    if (!plan->points || plan->points > AXM_TESS_MAX_POINTS)
        return axm_tess_fail_(err, errlen, "a patch of no control points, or of more than 32");
    if (plan->iface.points && plan->iface.points != plan->points)
        return axm_tess_fail_(err, errlen, "the function reads another number of control points than its patch has");
    if (plan->nbuffers > AXM_TESS_DATA_MAX)
        return axm_tess_fail_(err, errlen, "data per patch from more buffers than this driver reads it from (4)");
    for (uint32_t i = 0; i < plan->ndata; i++) {
        uint8_t n, size, kind;

        if (!axm_tess_format(plan->data[i].format, &n, &size, &kind)) {
            snprintf(err, errlen, "attribute %u steps per patch and has a vertex format that this driver reads only per control point or per "
                     "instance (%u; per patch: floats, halves and 32-bit integers)", plan->data[i].location, plan->data[i].format);
            return -1;
        }
        if ((plan->data[i].offset & 3) || plan->data[i].buffer >= plan->nbuffers || (plan->buffer[plan->data[i].buffer].stride & 3)) {
            snprintf(err, errlen, "attribute %u steps per patch at an offset or with a stride that is not a multiple of 4", plan->data[i].location);
            return -1;
        }
    }
    return 0;
}

/* A storage buffer of words, read only, at a binding of the control stage's set: the variable, and into *ptr the type of a pointer to a word. */
static inline uint32_t axm_tess_words_(struct axm_sb *b, uint32_t binding, uint32_t *block_type)
{
    if (!*block_type) {
        const uint32_t array = b->next++;

        AXM_SB(b, AXM_SB_TYPES, 29, array, axm_sb_uint(b));         /* OpTypeRuntimeArray */
        AXM_SB(b, AXM_SB_DECO, 71, array, 6, 4);                    /* ArrayStride 4 */
        *block_type = b->next++;
        AXM_SB(b, AXM_SB_TYPES, 30, *block_type, array);            /* OpTypeStruct */
        AXM_SB(b, AXM_SB_DECO, 71, *block_type, 2);                 /* Block */
        AXM_SB(b, AXM_SB_DECO, 72, *block_type, 0, 35, 0);          /* member 0: Offset 0 */
        AXM_SB(b, AXM_SB_DECO, 72, *block_type, 0, 24);             /* NonWritable */
    }
    const uint32_t var = axm_sb_var(b, 12, *block_type);

    AXM_SB(b, AXM_SB_DECO, 71, var, 34, AXM_TESS_SET);
    AXM_SB(b, AXM_SB_DECO, 71, var, 33, binding);
    return var;
}

static inline uint32_t axm_tess_word_(struct axm_sb *b, uint32_t buffer, uint32_t index)
{
    const uint32_t p = AXM_SB_X(b, 65, axm_sb_ptr(b, 12, axm_sb_uint(b)), buffer, axm_sb_cu(b, 0), index);

    return AXM_SB_X(b, 61, axm_sb_uint(b), p);
}

/* One factor: the half at index `half` of the factor buffer, scaled, held to the highest, a power of two if asked. */
static inline uint32_t axm_tess_factor_(struct axm_sb *b, const struct axm_tess_plan *plan, uint32_t glsl, uint32_t factors, uint32_t half,
                                        uint32_t scale)
{
    const uint32_t tu = axm_sb_uint(b), tf = axm_sb_float(b), tb = axm_sb_bool(b);
    const uint32_t word = axm_tess_word_(b, factors, AXM_SB_X(b, 194, tu, half, axm_sb_cu(b, 1)));
    const uint32_t shift = AXM_SB_X(b, 196, tu, AXM_SB_X(b, 199, tu, half, axm_sb_cu(b, 1)), axm_sb_cu(b, 4));
    const uint32_t bits = AXM_SB_X(b, 199, tu, AXM_SB_X(b, 194, tu, word, shift), axm_sb_cu(b, 0xffff));
    const uint32_t two = AXM_SB_X(b, 12, axm_sb_vec(b, AXM_TESS_FLOAT, 2), glsl, 62, bits);    /* UnpackHalf2x16 */
    uint32_t f = AXM_SB_X(b, 81, tf, two, 0);
    const uint32_t max = axm_sb_cf(b, (float)plan->max_factor);

    if (plan->scaled)
        f = AXM_SB_X(b, 133, tf, f, scale);
    /* (a factor that is not a number stays what it is: the tessellator drops the patch, as Metal does) */
    f = AXM_SB_X(b, 169, tf, AXM_SB_X(b, 186, tb, f, max), max, f);
    if (plan->partition == AXM_TESS_POW2) {
        const uint32_t positive = AXM_SB_X(b, 186, tb, f, axm_sb_cf(b, 0));
        const uint32_t whole = AXM_SB_X(b, 109, tu, AXM_SB_X(b, 12, tf, glsl, 9, AXM_SB_X(b, 169, tf, positive, f, axm_sb_cf(b, 1))));
        const uint32_t msb = AXM_SB_X(b, 12, tu, glsl, 75, AXM_SB_X(b, 130, tu, whole, axm_sb_cu(b, 1)));  /* FindUMsb: -1 for 0 */
        const uint32_t power = AXM_SB_X(b, 196, tu, axm_sb_cu(b, 1), AXM_SB_X(b, 128, tu, msb, axm_sb_cu(b, 1)));

        f = AXM_SB_X(b, 169, tf, positive, AXM_SB_X(b, 112, tf, power), f);
    }
    return f;
}

static inline uint32_t *axm_tess_control_spv(const struct axm_tess_plan *plan, size_t *bytes)
{
    struct axm_sb sb, *b = &sb;
    uint32_t glsl, vars[3 * AXM_TESS_ATTRS + 8], nvars = 0, block = 0;
    uint32_t in[AXM_TESS_ATTRS] = { 0 }, out[AXM_TESS_ATTRS] = { 0 }, type[AXM_TESS_ATTRS] = { 0 };
    const uint32_t quad = plan->domain == AXM_TESS_QUAD, per_patch = quad ? 6 : 4;

    axm_sb_begin(b, true, &glsl);
    const uint32_t tu = axm_sb_uint(b), ti = axm_sb_int(b), tf = axm_sb_float(b), tb = axm_sb_bool(b);

    /* what comes from the vertex stage and what goes to the evaluation stage */
    for (uint32_t i = 0; i < plan->iface.nattrs; i++) {
        const struct axm_tess_attr *a = &plan->iface.attr[i];
        const bool forwarded = (plan->forwarded & (1u << a->location)) != 0;

        type[i] = axm_sb_vec(b, a->comp, a->n);
        if (forwarded) {
            in[i] = axm_sb_var(b, 1, axm_sb_array(b, type[i], AXM_TESS_MAX_POINTS));
            AXM_SB(b, AXM_SB_DECO, 71, in[i], 30, a->location);
            vars[nvars++] = in[i];
        }
        out[i] = axm_sb_var(b, 3, a->patch ? type[i] : axm_sb_array(b, type[i], plan->points));
        AXM_SB(b, AXM_SB_DECO, 71, out[i], 30, a->location);
        if (a->patch)
            AXM_SB(b, AXM_SB_DECO, 71, out[i], 15);                 /* Patch */
        vars[nvars++] = out[i];
    }
    const uint32_t instance_in = axm_sb_var(b, 1, axm_sb_array(b, tu, AXM_TESS_MAX_POINTS));
    AXM_SB(b, AXM_SB_DECO, 71, instance_in, 30, AXM_TESS_LOCATION);
    vars[nvars++] = instance_in;
    const uint32_t patch_type = plan->iface.patch_signed ? ti : tu;
    const uint32_t patch_out = plan->iface.reads_patch ? axm_sb_var(b, 3, patch_type) : 0;
    if (patch_out) {
        AXM_SB(b, AXM_SB_DECO, 71, patch_out, 30, AXM_TESS_LOCATION);
        AXM_SB(b, AXM_SB_DECO, 71, patch_out, 15);
        vars[nvars++] = patch_out;
    }
    const uint32_t invocation = axm_sb_var(b, 1, ti), primitive = axm_sb_var(b, 1, ti);
    const uint32_t outer = axm_sb_var(b, 3, axm_sb_array(b, tf, 4)), inner = axm_sb_var(b, 3, axm_sb_array(b, tf, 2));
    AXM_SB(b, AXM_SB_DECO, 71, invocation, 11, 8);                  /* BuiltIn InvocationId */
    AXM_SB(b, AXM_SB_DECO, 71, primitive, 11, 7);                   /* BuiltIn PrimitiveId */
    AXM_SB(b, AXM_SB_DECO, 71, outer, 11, 11);                      /* BuiltIn TessLevelOuter */
    AXM_SB(b, AXM_SB_DECO, 71, outer, 15);
    AXM_SB(b, AXM_SB_DECO, 71, inner, 11, 12);                      /* BuiltIn TessLevelInner */
    AXM_SB(b, AXM_SB_DECO, 71, inner, 15);
    vars[nvars++] = invocation;
    vars[nvars++] = primitive;
    vars[nvars++] = outer;
    vars[nvars++] = inner;

    /* the push constants (struct axm_tess_push) and the buffers */
    /* (the array is a type of its own: it has a stride, which an array of the stage's interface must not have) */
    const uint32_t data_words = b->next++, push_type = b->next++;
    AXM_SB(b, AXM_SB_TYPES, 28, data_words, tu, axm_sb_cu(b, AXM_TESS_DATA_MAX));
    AXM_SB(b, AXM_SB_DECO, 71, data_words, 6, 4);
    AXM_SB(b, AXM_SB_TYPES, 30, push_type, tu, tu, tu, tu, tf, tu, data_words);
    AXM_SB(b, AXM_SB_DECO, 71, push_type, 2);
    for (uint32_t m = 0; m < 7; m++)
        AXM_SB(b, AXM_SB_DECO, 72, push_type, m, 35, 4 * m);
    const uint32_t push = axm_sb_var(b, 9, push_type);
    const uint32_t factors = axm_tess_words_(b, AXM_TESS_BIND_FACTORS, &block);
    const uint32_t patches = axm_tess_words_(b, AXM_TESS_BIND_PATCHES, &block);
    uint32_t data[AXM_TESS_DATA_MAX] = { 0 };
    for (uint32_t i = 0; i < plan->nbuffers && i < AXM_TESS_DATA_MAX; i++)
        data[i] = axm_tess_words_(b, AXM_TESS_BIND_DATA + i, &block);

    const uint32_t fn_type = AXM_SB_ONCE(b, 33, false, axm_sb_void(b)), fn = b->next++;
    const uint32_t l_entry = b->next++, l_patch = b->next++, l_end = b->next++;
    AXM_SB(b, AXM_SB_CODE, 54, axm_sb_void(b), fn, 0, fn_type);
    AXM_SB(b, AXM_SB_CODE, 248, l_entry);
    const uint32_t inv = AXM_SB_X(b, 61, ti, invocation);
    /* each control point's attributes, handed on */
    for (uint32_t i = 0; i < plan->iface.nattrs; i++) {
        if (plan->iface.attr[i].patch || !in[i])
            continue;
        const uint32_t from = AXM_SB_X(b, 65, axm_sb_ptr(b, 1, type[i]), in[i], inv);
        const uint32_t to = AXM_SB_X(b, 65, axm_sb_ptr(b, 3, type[i]), out[i], inv);

        AXM_SB(b, AXM_SB_CODE, 62, to, AXM_SB_X(b, 61, type[i], from));
    }
    /* what there is one of to a patch: by the first control point's run of the stage */
    const uint32_t first = AXM_SB_X(b, 170, tb, inv, axm_sb_ci(b, 0));
    AXM_SB(b, AXM_SB_CODE, 247, l_end, 0);                          /* OpSelectionMerge */
    AXM_SB(b, AXM_SB_CODE, 250, first, l_patch, l_end);
    AXM_SB(b, AXM_SB_CODE, 248, l_patch);
#define AXM_TESS_PUSH(member, t) AXM_SB_X(b, 61, (t), AXM_SB_X(b, 65, axm_sb_ptr(b, 9, (t)), push, axm_sb_ci(b, (member))))
    const uint32_t zero = axm_sb_ci(b, 0);
    const uint32_t order = AXM_SB_X(b, 128, tu, AXM_TESS_PUSH(0, tu), AXM_SB_X(b, 124, tu, AXM_SB_X(b, 61, ti, primitive)));
    const uint32_t named = AXM_SB_X(b, 171, tb, AXM_SB_X(b, 199, tu, AXM_TESS_PUSH(3, tu), axm_sb_cu(b, 1)), axm_sb_cu(b, 0));
    /* (without a patch index buffer the first word of whatever is bound there is read, and not used) */
    const uint32_t entry = AXM_SB_X(b, 169, tu, named, AXM_SB_X(b, 128, tu, AXM_TESS_PUSH(5, tu), order), axm_sb_cu(b, 0));
    const uint32_t patch = AXM_SB_X(b, 169, tu, named, axm_tess_word_(b, patches, entry), order);
    if (patch_out)
        AXM_SB(b, AXM_SB_CODE, 62, patch_out, plan->iface.patch_signed ? AXM_SB_X(b, 124, ti, patch) : patch);
    const uint32_t instance = AXM_SB_X(b, 61, tu, AXM_SB_X(b, 65, axm_sb_ptr(b, 1, tu), instance_in, zero));

    /* the factors */
    uint32_t half = AXM_TESS_PUSH(1, tu);
    if (plan->step == AXM_TESS_STEP_INSTANCE || plan->step == AXM_TESS_STEP_BOTH)
        half = AXM_SB_X(b, 128, tu, half, AXM_SB_X(b, 132, tu, instance, AXM_TESS_PUSH(2, tu)));
    if (plan->step == AXM_TESS_STEP_PATCH || plan->step == AXM_TESS_STEP_BOTH)
        half = AXM_SB_X(b, 128, tu, half, AXM_SB_X(b, 132, tu, order, axm_sb_cu(b, per_patch)));
    const uint32_t scale = plan->scaled ? AXM_TESS_PUSH(4, tf) : 0;
    for (uint32_t k = 0; k < per_patch; k++) {
        const uint32_t f = axm_tess_factor_(b, plan, glsl, factors, AXM_SB_X(b, 128, tu, half, axm_sb_cu(b, k)), scale);
        const uint32_t edges = quad ? 4 : 3;
        const uint32_t to = AXM_SB_X(b, 65, axm_sb_ptr(b, 3, tf), k < edges ? outer : inner, axm_sb_ci(b, (int32_t)(k < edges ? k : k - edges)));

        AXM_SB(b, AXM_SB_CODE, 62, to, f);
    }

    /* the attributes per patch */
    for (uint32_t i = 0; i < plan->iface.nattrs; i++) {
        const struct axm_tess_attr *a = &plan->iface.attr[i];
        uint32_t value = 0;

        if (!a->patch)
            continue;
        if (in[i]) {
            /* (it steps per instance or not at all: every control point of the patch read the same) */
            value = AXM_SB_X(b, 61, type[i], AXM_SB_X(b, 65, axm_sb_ptr(b, 1, type[i]), in[i], zero));
        } else {
            uint32_t parts[4];
            uint8_t n = 0, size = 4, kind = AXM_TESS_FLOAT;
            const uint32_t scalar = axm_sb_scalar(b, a->comp);

            for (uint32_t d = 0; d < plan->ndata; d++) {
                if (plan->data[d].location != a->location || !axm_tess_format(plan->data[d].format, &n, &size, &kind))
                    continue;
                const uint32_t buf = plan->data[d].buffer;
                /* the first word of the patch's element, and of the attribute in it */
                const uint32_t word0 = AXM_SB_X(b, 128, tu,
                    AXM_SB_X(b, 61, tu, AXM_SB_X(b, 65, axm_sb_ptr(b, 9, tu), push, axm_sb_ci(b, 6), axm_sb_ci(b, (int32_t)buf))),
                    AXM_SB_X(b, 128, tu, AXM_SB_X(b, 132, tu, patch, axm_sb_cu(b, plan->buffer[buf].stride / 4)), axm_sb_cu(b, plan->data[d].offset / 4)));

                for (uint32_t c = 0; c < a->n; c++) {
                    if (c >= n) {
                        /* what the buffer has not: 0, and 1 for the fourth */
                        parts[c] = a->comp == AXM_TESS_FLOAT ? axm_sb_cf(b, c == 3 ? 1.0f : 0.0f) :
                                   a->comp == AXM_TESS_SINT ? axm_sb_ci(b, c == 3) : axm_sb_cu(b, c == 3);
                        continue;
                    }
                    const uint32_t byte = c * size;
                    uint32_t raw = axm_tess_word_(b, data[buf], AXM_SB_X(b, 128, tu, word0, axm_sb_cu(b, byte / 4)));

                    if (size == 2) {
                        raw = AXM_SB_X(b, 199, tu, AXM_SB_X(b, 194, tu, raw, axm_sb_cu(b, (byte & 3) * 8)), axm_sb_cu(b, 0xffff));
                        raw = AXM_SB_X(b, 81, tf, AXM_SB_X(b, 12, axm_sb_vec(b, AXM_TESS_FLOAT, 2), glsl, 62, raw), 0);
                        parts[c] = a->comp == AXM_TESS_FLOAT ? raw : AXM_SB_X(b, a->comp == AXM_TESS_SINT ? 110 : 109, scalar, raw);
                    } else if (kind == a->comp) {
                        parts[c] = kind == AXM_TESS_UINT ? raw : AXM_SB_X(b, 124, scalar, raw);
                    } else if (kind == AXM_TESS_FLOAT) {
                        /* (floats in the buffer read as integers: converted) */
                        parts[c] = AXM_SB_X(b, a->comp == AXM_TESS_SINT ? 110 : 109, scalar, AXM_SB_X(b, 124, tf, raw));
                    } else if (a->comp == AXM_TESS_FLOAT) {
                        /* (integers in the buffer read as floats: converted, 1 is 1.0) */
                        parts[c] = kind == AXM_TESS_SINT ? AXM_SB_X(b, 111, tf, AXM_SB_X(b, 124, ti, raw)) : AXM_SB_X(b, 112, tf, raw);
                    } else {
                        parts[c] = AXM_SB_X(b, 124, scalar, raw);
                    }
                }
                value = a->n == 1 ? parts[0] : axm_sb_x(b, 80, type[i], parts, a->n);
                break;
            }
        }
        if (value)
            AXM_SB(b, AXM_SB_CODE, 62, out[i], value);
    }
#undef AXM_TESS_PUSH
    AXM_SB(b, AXM_SB_CODE, 249, l_end);
    AXM_SB(b, AXM_SB_CODE, 248, l_end);
    axm_sb_put(b, AXM_SB_CODE, 253, NULL, 0);
    axm_sb_put(b, AXM_SB_CODE, 56, NULL, 0);
    axm_sb_entry(b, 1, fn, vars, nvars);
    AXM_SB(b, AXM_SB_ENTRY, 16, fn, 26, plan->points);              /* OpExecutionMode OutputVertices */
    return axm_sb_end(b, bytes);
}

/* --- the evaluation stage, fitted ---------------------------------------------------------------------------- */

/*
 * A copy of the translator's module with the pipeline's spacing and winding, and with the patch's number read from
 * the control stage (a patch input at AXM_TESS_LOCATION) instead of SPIR-V's PrimitiveId. For the caller to free();
 * NULL if the module does not parse or memory ran out.
 */
static inline uint32_t *axm_tess_fit(const uint32_t *w, size_t bytes, const struct axm_tess_plan *plan, size_t *out_bytes)
{
    const size_t words = bytes / 4;
    const uint32_t spacing = plan->partition == AXM_TESS_FRACTIONAL_ODD ? 3 : plan->partition == AXM_TESS_FRACTIONAL_EVEN ? 2 : 1;
    uint32_t *out;
    size_t n = 5;

    if (bytes < 20 || (bytes & 3) || w[0] != 0x07230203u || !(out = malloc((words + 8) * sizeof(uint32_t))))
        return NULL;
    memcpy(out, w, 5 * sizeof(uint32_t));
    for (size_t at = 5; at < words;) {
        const uint32_t op = w[at] & 0xffff, len = w[at] >> 16;

        if (!len || at + len > words) {
            free(out);
            return NULL;
        }
        if (op == 71 && len == 4 && w[at + 2] == 11 && w[at + 3] == 7) {       /* OpDecorate <id> BuiltIn PrimitiveId */
            if (n + 7 > words + 8) {    /* (a module has one such variable) */
                free(out);
                return NULL;
            }
            out[n++] = (4u << 16) | 71;
            out[n++] = w[at + 1];
            out[n++] = 30;
            out[n++] = AXM_TESS_LOCATION;
            out[n++] = (3u << 16) | 71;
            out[n++] = w[at + 1];
            out[n++] = 15;
        } else {
            memcpy(out + n, w + at, len * sizeof(uint32_t));
            if (op == 16 && len == 3) {                             /* OpExecutionMode */
                if (w[at + 2] >= 1 && w[at + 2] <= 3)
                    out[n + 2] = spacing;
                else if (w[at + 2] == 4 || w[at + 2] == 5)
                    /* (the other way round: this driver draws into a viewport that is turned over, and the
                     * tessellator's winding is said before that) */
                    out[n + 2] = plan->clockwise ? 5 : 4;
            }
            n += len;
        }
        at += len;
    }
    *out_bytes = n * sizeof(uint32_t);
    return out;
}

#endif
