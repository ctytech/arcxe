/* SPDX-License-Identifier: MIT */
/*
 * What a SPIR-V module of the translator's declares, read from the module itself: the variables that are bound
 * through a descriptor set (set, binding, what kind of thing), the locations a stage reads and writes, whether it
 * has a block of push constants and the three specialization constants of a kernel's threadgroup size. And one
 * change to a module: the descriptor set its variables are in.
 *
 * The translator's reflection says which Metal argument is which binding; this says what the module that will
 * run really has, and the driver builds its tables from both and refuses a module where they disagree
 * (axm_bind.h). Plain C, every word checked against the length, so the host tests run it on modules that are cut
 * short or damaged (tests/host/test_metal.h).
 */
#ifndef AXM_SPIRV_H
#define AXM_SPIRV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AXM_SPV_MAGIC       0x07230203u
#define AXM_SPV_MAX_VARS    256

enum axm_spv_kind {
    AXM_SPV_STORAGE_BUFFER = 1,
    AXM_SPV_UNIFORM_BUFFER,
    AXM_SPV_SAMPLED_IMAGE,          /* an image that is sampled or fetched */
    AXM_SPV_STORAGE_IMAGE,          /* an image that is read and written as storage */
    AXM_SPV_SAMPLER,
    AXM_SPV_COMBINED,               /* image and sampler in one */
    AXM_SPV_OTHER,                  /* input attachments: not in this driver */
    AXM_SPV_TEXEL_BUFFER,           /* a buffer's bytes fetched as texels (Metal's texture_buffer) */
    AXM_SPV_STORAGE_TEXEL_BUFFER,   /* the same, read and written as storage */
    AXM_SPV_ACCELERATION,           /* an acceleration structure that rays are sent into */
};

/* (the values of SPIR-V's Dim) */
enum { AXM_DIM_1D = 0, AXM_DIM_2D = 1, AXM_DIM_3D = 2, AXM_DIM_CUBE = 3, AXM_DIM_RECT = 4, AXM_DIM_BUFFER = 5, AXM_DIM_SUBPASS = 6 };
/* (the values of SPIR-V's execution model) */
enum { AXM_MODEL_VERTEX = 0, AXM_MODEL_EVALUATION = 2, AXM_MODEL_FRAGMENT = 4, AXM_MODEL_COMPUTE = 5 };
/* what a function gets when it reads an image: floats, signed or unsigned integers (the values of axm_formats.h's AXM_K_*) */
enum { AXM_COMP_FLOAT = 0, AXM_COMP_SINT = 1, AXM_COMP_UINT = 2 };

struct axm_spv_var {
    uint32_t set, binding;
    uint8_t kind;                   /* enum axm_spv_kind */
    uint8_t dim;                    /* images: AXM_DIM_* */
    uint8_t comp;                   /* images and texel buffers: AXM_COMP_* */
    bool arrayed, multisampled;     /* images */
    uint32_t count;                 /* 1; more for an array of them; 0 for an array without a length */
};

struct axm_spv_info {
    uint32_t model;                 /* AXM_MODEL_*, of the first entry point */
    uint32_t nvars;
    struct axm_spv_var vars[AXM_SPV_MAX_VARS];
    uint32_t inputs, outputs;       /* locations below 32 that the module reads and writes, a bit each */
    uint32_t float_inputs;          /* of the inputs: those the module declares as floats (a scalar, a vector or a matrix of them) */
    bool push_constants;
    uint32_t spec_ids;              /* specialization constant IDs below 32, a bit each */
    bool frag_depth, frag_stencil, sample_mask;     /* built-in outputs of a fragment stage */
};

/* what the scan keeps of an ID */
struct axm_spv_id_ {
    uint8_t what;                   /* 1 image, 2 sampler, 3 sampled image, 4 struct, 5 array, 6 runtime array, 7 pointer, 8 constant, 9 variable,
                                     * 10 float, 11 vector or matrix (a: what it is made of), 12 integer (b: signed) */
    uint8_t sc;                     /* pointer, variable: the storage class (0xff: one this driver does not know) */
    uint8_t deco;                   /* 1 Block, 2 BufferBlock, 4 has a set, 8 has a binding, 16 has a location, 32 is a built-in */
    uint8_t dim, arrayed, ms, sampled;
    uint32_t a, b;                  /* pointer: what it points to; array: element and length constant; variable: its type;
                                     * constant: its value; sampled image: the image; image: what a read of it gives;
                                     * built-in: which */
    uint32_t set, binding, location;
};

static inline int axm_spv_fail_(char *err, size_t errlen, const char *what)
{
    snprintf(err, errlen, "SPIR-V: %s", what);
    return -1;
}

/* 0 and what the module declares, or -1. `bytes` is the module's length; nothing beyond it is read. */
static inline int axm_spv_scan(const uint32_t *w, size_t bytes, struct axm_spv_info *out, char *err, size_t errlen)
{
    const size_t n = bytes / 4;
    struct axm_spv_id_ *ids;
    uint32_t bound;
    size_t i;
    int ret = 0;

    memset(out, 0, sizeof(*out));
    out->model = UINT32_MAX;
    if ((bytes & 3) || n < 5 || w[0] != AXM_SPV_MAGIC)
        return axm_spv_fail_(err, errlen, "not a module");
    bound = w[3];
    /* (every ID is the result of an instruction of two words at least: more IDs than words cannot be) */
    if (!bound || bound > n)
        return axm_spv_fail_(err, errlen, "an ID bound the module cannot have");
    if (!(ids = calloc(bound, sizeof(*ids))))
        return axm_spv_fail_(err, errlen, "no memory");

#define ID(x) ((x) < bound ? &ids[(x)] : NULL)
    for (i = 5; i < n; ) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = &w[i];          /* a[1] .. a[len - 1] are the operands */
        struct axm_spv_id_ *id;

        if (!len || len > n - i) {
            ret = axm_spv_fail_(err, errlen, "an instruction that runs beyond the module");
            break;
        }
        switch (op) {
        case 15:    /* OpEntryPoint: model, function, name... */
            if (len >= 3 && out->model == UINT32_MAX)
                out->model = a[1];
            break;
        case 71:    /* OpDecorate: target, decoration, literals */
            if (len < 3 || !(id = ID(a[1])))
                break;
            switch (a[2]) {
            case 2: id->deco |= 1; break;                                           /* Block */
            case 3: id->deco |= 2; break;                                           /* BufferBlock */
            case 34: if (len >= 4) { id->deco |= 4; id->set = a[3]; } break;         /* DescriptorSet */
            case 33: if (len >= 4) { id->deco |= 8; id->binding = a[3]; } break;     /* Binding */
            case 30: if (len >= 4) { id->deco |= 16; id->location = a[3]; } break;   /* Location */
            case 11: if (len >= 4) { id->deco |= 32; id->b = a[3]; } break;          /* BuiltIn */
            case 1: if (len >= 4 && a[3] < 32) out->spec_ids |= 1u << a[3]; break;   /* SpecId */
            }
            break;
        case 21:    /* OpTypeInt: result, width, signedness */
            if (len >= 4 && (id = ID(a[1]))) {
                id->what = 12;
                id->b = a[3] != 0;
            }
            break;
        case 22:    /* OpTypeFloat: result, width */
            if (len >= 3 && (id = ID(a[1])))
                id->what = 10;
            break;
        case 23:    /* OpTypeVector: result, component type, count */
        case 24:    /* OpTypeMatrix: result, column type, count */
            if (len >= 4 && (id = ID(a[1]))) {
                id->what = 11;
                id->a = a[2];
            }
            break;
        case 25:    /* OpTypeImage: result, sampled type, dim, depth, arrayed, ms, sampled, format */
            if (len >= 9 && (id = ID(a[1]))) {
                id->what = 1;
                id->a = a[2];
                id->dim = (uint8_t)(a[3] < 7 ? a[3] : 0xff);
                id->arrayed = a[5] != 0;
                id->ms = a[6] != 0;
                id->sampled = (uint8_t)(a[7] < 3 ? a[7] : 0xff);
            }
            break;
        case 26:    /* OpTypeSampler */
            if (len >= 2 && (id = ID(a[1])))
                id->what = 2;
            break;
        case 5341:  /* OpTypeAccelerationStructureKHR */
            if (len >= 2 && (id = ID(a[1])))
                id->what = 13;
            break;
        case 27:    /* OpTypeSampledImage: result, image type */
            if (len >= 3 && (id = ID(a[1]))) {
                id->what = 3;
                id->a = a[2];
            }
            break;
        case 30:    /* OpTypeStruct */
            if (len >= 2 && (id = ID(a[1])))
                id->what = 4;
            break;
        case 28:    /* OpTypeArray: result, element type, length */
            if (len >= 4 && (id = ID(a[1]))) {
                id->what = 5;
                id->a = a[2];
                id->b = a[3];
            }
            break;
        case 29:    /* OpTypeRuntimeArray: result, element type */
            if (len >= 3 && (id = ID(a[1]))) {
                id->what = 6;
                id->a = a[2];
            }
            break;
        case 32:    /* OpTypePointer: result, storage class, type */
            if (len >= 4 && (id = ID(a[1]))) {
                id->what = 7;
                id->sc = (uint8_t)(a[2] < 0xff ? a[2] : 0xff);
                id->a = a[3];
            }
            break;
        case 43:    /* OpConstant: type, result, value */
            if (len >= 4 && (id = ID(a[2]))) {
                id->what = 8;
                id->a = a[3];
            }
            break;
        case 59:    /* OpVariable: type, result, storage class */
            if (len >= 4 && (id = ID(a[2]))) {
                id->what = 9;
                id->sc = (uint8_t)(a[3] < 0xff ? a[3] : 0xff);
                id->a = a[1];
            }
            break;
        }
        i += len;
    }

    for (uint32_t v = 0; !ret && v < bound; v++) {
        const struct axm_spv_id_ *var = &ids[v], *ptr, *type;
        struct axm_spv_var *o;
        uint32_t count = 1;

        if (var->what != 9)
            continue;
        if (var->sc == 9) {                 /* PushConstant */
            out->push_constants = true;
            continue;
        }
        if (var->sc == 1 || var->sc == 3) { /* Input, Output */
            if ((var->deco & 16) && var->location < 32)
                *(var->sc == 1 ? &out->inputs : &out->outputs) |= 1u << var->location;
            if (var->sc == 1 && (var->deco & 16) && var->location < 32) {
                /* what the input is made of: through the pointer, then through vectors and matrices and arrays of them */
                const struct axm_spv_id_ *t = ID(var->a);

                t = t && t->what == 7 ? ID(t->a) : NULL;
                for (int depth = 0; t && (t->what == 11 || t->what == 5) && depth < 4; depth++)
                    t = ID(t->a);
                if (t && t->what == 10)
                    out->float_inputs |= 1u << var->location;
            }
            if (var->sc == 3 && (var->deco & 32)) {
                out->frag_depth |= var->b == 22;        /* FragDepth */
                out->sample_mask |= var->b == 20;       /* SampleMask */
                out->frag_stencil |= var->b == 5014;    /* FragStencilRefEXT */
            }
            continue;
        }
        if ((var->deco & 12) != 12)
            continue;                       /* not bound through a set */
        ptr = ID(var->a);
        type = ptr && ptr->what == 7 ? ID(ptr->a) : NULL;
        /* an array of things, with a length or without */
        while (type && (type->what == 5 || type->what == 6)) {
            if (type->what == 6) {
                count = 0;
            } else {
                const struct axm_spv_id_ *len = ID(type->b);

                count = len && len->what == 8 && count && len->a && len->a <= 0x10000 / count ? count * len->a : 0;
            }
            type = ID(type->a);
        }
        if (!type) {
            ret = axm_spv_fail_(err, errlen, "a bound variable without a type");
            break;
        }
        if (out->nvars == AXM_SPV_MAX_VARS) {
            ret = axm_spv_fail_(err, errlen, "more bound variables than this driver takes");
            break;
        }
        o = &out->vars[out->nvars++];
        o->set = var->set;
        o->binding = var->binding;
        o->count = count;
        o->kind = AXM_SPV_OTHER;
        if (type->what == 4) {              /* a block: a buffer */
            if (var->sc == 12 || (var->sc == 2 && (type->deco & 2)))
                o->kind = AXM_SPV_STORAGE_BUFFER;
            else if (var->sc == 2)
                o->kind = AXM_SPV_UNIFORM_BUFFER;
        } else if (type->what == 2) {
            o->kind = AXM_SPV_SAMPLER;
        } else if (type->what == 13) {
            o->kind = AXM_SPV_ACCELERATION;
        } else if (type->what == 1 || type->what == 3) {
            const struct axm_spv_id_ *img = type->what == 3 ? ID(type->a) : type;

            const struct axm_spv_id_ *comp = img && img->what == 1 ? ID(img->a) : NULL;

            if (comp)
                o->comp = comp->what == 12 ? (comp->b ? AXM_COMP_SINT : AXM_COMP_UINT) : AXM_COMP_FLOAT;
            if (img && img->what == 1 && img->dim <= AXM_DIM_CUBE && img->sampled != 0xff) {
                o->dim = img->dim;
                o->arrayed = img->arrayed;
                o->multisampled = img->ms;
                if (type->what == 3)
                    o->kind = AXM_SPV_COMBINED;
                else
                    o->kind = img->sampled == 2 ? AXM_SPV_STORAGE_IMAGE : AXM_SPV_SAMPLED_IMAGE;
            } else if (img && img->what == 1 && img->dim == AXM_DIM_BUFFER && type->what == 1 && !img->arrayed && !img->ms &&
                       (img->sampled == 1 || img->sampled == 2)) {
                /* a buffer's bytes as texels: one row, no levels, never with a sampler */
                o->dim = img->dim;
                o->kind = img->sampled == 2 ? AXM_SPV_STORAGE_TEXEL_BUFFER : AXM_SPV_TEXEL_BUFFER;
            }
        }
    }
#undef ID
    free(ids);
    if (!ret && out->model == UINT32_MAX)
        ret = axm_spv_fail_(err, errlen, "a module without an entry point");
    return ret;
}

/*
 * Moves every variable of descriptor set `from` into set `to`, in place. The translator puts each stage's
 * arguments into set 0; a Metal vertex stage and fragment stage each have their own buffer 0, so the fragment
 * stage's are moved to a set of their own. Returns how many variables were moved, or -1 for a module that does
 * not parse.
 */
static inline int axm_spv_move_set(uint32_t *w, size_t bytes, uint32_t from, uint32_t to)
{
    const size_t n = bytes / 4;
    int moved = 0;

    if ((bytes & 3) || n < 5 || w[0] != AXM_SPV_MAGIC)
        return -1;
    for (size_t i = 5; i < n; ) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;

        if (!len || len > n - i)
            return -1;
        if (op == 71 && len >= 4 && w[i + 2] == 34 && w[i + 3] == from) {
            w[i + 3] = to;
            moved++;
        }
        i += len;
    }
    return moved;
}

/*
 * Gives every input of the module that has a location below 32 the location map[] names for it, in place: a
 * fragment module's inputs, moved to where the vertex function of its pipeline writes what they read
 * (axm_bind.h, axm_varying_map). Only variables of storage class Input are touched; a location of 32 or more,
 * and a map entry of 32 or more, are left as they are. Returns how many were given another location, or -1 for a
 * module that does not parse.
 */
static inline int axm_spv_move_inputs(uint32_t *w, size_t bytes, const uint8_t map[32])
{
    const size_t n = bytes / 4;
    uint32_t bound;
    uint8_t *input;
    int moved = 0;

    if ((bytes & 3) || n < 5 || w[0] != AXM_SPV_MAGIC)
        return -1;
    bound = w[3];
    if (!bound || bound > n || !(input = calloc(bound, 1)))
        return -1;
    /* which IDs are inputs (the decorations stand before the variables they decorate) */
    for (size_t i = 5; i < n; ) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;

        if (!len || len > n - i) {
            free(input);
            return -1;
        }
        if (op == 59 && len >= 4 && w[i + 2] < bound && w[i + 3] == 1)     /* OpVariable: type, result, Input */
            input[w[i + 2]] = 1;
        i += len;
    }
    for (size_t i = 5; i < n; ) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;

        /* OpDecorate: target, Location, the location */
        if (op == 71 && len >= 4 && w[i + 2] == 30 && w[i + 1] < bound && input[w[i + 1]] && w[i + 3] < 32 &&
            map[w[i + 3]] < 32 && map[w[i + 3]] != w[i + 3]) {
            w[i + 3] = map[w[i + 3]];
            moved++;
        }
        i += len;
    }
    free(input);
    return moved;
}

/*
 * A module that reads a block of push constants, made to read the same block from a uniform buffer at
 * (set, binding) instead: every pointer type and the one variable of storage class PushConstant become Uniform,
 * and the variable is given the two decorations. The block's layout (its Block decoration, its members' offsets)
 * is what it was, so the bytes that were pushed are the bytes the buffer must hold.
 *
 * What it is for: a kernel of the translator's reads where a dispatch lies in the grid from 48 bytes of push
 * constants, which are written when a command is recorded. With the number of threadgroups in a buffer that the
 * card itself fills, those bytes are not known then; a buffer can be filled by the card just before the dispatch.
 *
 * Returns the new module (for the caller to free()) and its length, or NULL: a module that does not parse, has no
 * push-constant variable or more than one, or no decoration to put the two beside.
 */
static inline uint32_t *axm_spv_push_to_uniform(const uint32_t *w, size_t bytes, uint32_t set, uint32_t binding, size_t *out_bytes)
{
    const size_t n = bytes / 4;
    size_t at = 0, o = 0;
    uint32_t var = 0, nvars = 0, *out;

    *out_bytes = 0;
    if ((bytes & 3) || n < 5 || w[0] != AXM_SPV_MAGIC)
        return NULL;
    for (size_t i = 5; i < n; ) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;

        if (!len || len > n - i)
            return NULL;
        if ((op == 71 || op == 72) && !at)
            at = i;                         /* the first decoration: the two new ones go before it */
        if (op == 59 && len >= 4 && w[i + 3] == 9) {
            var = w[i + 2];
            nvars++;
        }
        i += len;
    }
    if (nvars != 1 || !at || !(out = malloc((n + 8) * sizeof(*out))))
        return NULL;
    for (size_t i = 0; i < n; ) {
        const uint32_t op = i < 5 ? 0 : w[i] & 0xffff, len = i < 5 ? 5 : w[i] >> 16;

        if (i == at) {
            out[o++] = 4u << 16 | 71; out[o++] = var; out[o++] = 34; out[o++] = set;        /* DescriptorSet */
            out[o++] = 4u << 16 | 71; out[o++] = var; out[o++] = 33; out[o++] = binding;    /* Binding */
        }
        memcpy(&out[o], &w[i], len * sizeof(*out));
        if (op == 32 && len >= 4 && w[i + 2] == 9)
            out[o + 2] = 2;                 /* OpTypePointer: PushConstant -> Uniform */
        if (op == 59 && len >= 4 && w[i + 3] == 9)
            out[o + 3] = 2;                 /* OpVariable: the same */
        o += len;
        i += len;
    }
    *out_bytes = o * sizeof(*out);
    return out;
}

/*
 * A module that indexes an array of textures (an array of them as one argument) is made to say that the index
 * may differ from thread to thread: every access into such an array, what is loaded through it and what is made
 * of that is decorated NonUniform, and the module declares the capabilities for it.
 *
 * Why: Metal lets every thread or fragment pick its own member of such an array. Vulkan takes an index into an
 * array of bindings to be the same for all invocations that run together unless the access is decorated, and the
 * translator does not decorate it: on the card a group of threads then all used the member one of them had
 * picked. The decoration is a statement about the module that needs nothing but the module, so it is made here.
 *
 * Returns the new module (for the caller to free()) and its length; NULL with *out_bytes 0 if the module has no
 * such array (nothing to do), NULL with *out_bytes 1 if it does not parse or there is no memory.
 */
static inline uint32_t *axm_spv_nonuniform(const uint32_t *w, size_t bytes, size_t *out_bytes)
{
    static const char ext[28] = "SPV_EXT_descriptor_indexing";
    const size_t n = bytes / 4;
    uint8_t *kind;                      /* per ID: 1 image-like type, 2 array of such, 3 pointer to such an array,
                                         * 4 variable that is such an array, 5 a value or pointer to be decorated */
    uint32_t bound, marked = 0, *out = NULL;
    size_t caps_end = 5, deco_at = 0, o = 0, i;
    bool has_ext = false, has_cap[3] = { false, false, false };
    static const uint32_t caps[3] = { 5301, 5307, 5309 };   /* ShaderNonUniform, SampledImageArray..., StorageImageArrayNonUniformIndexing */

    *out_bytes = 1;
    if ((bytes & 3) || n < 5 || w[0] != AXM_SPV_MAGIC)
        return NULL;
    bound = w[3];
    if (!bound || bound > n)
        return NULL;
    kind = calloc(bound, sizeof(*kind));
    if (!kind)
        goto done;
#define K(x) ((x) < bound ? kind[(x)] : 0)
    for (i = 5; i < n; ) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;
        const uint32_t *a = &w[i];

        if (!len || len > n - i)
            goto done;
        if (!deco_at && ((op >= 71 && op <= 75) || (op >= 19 && op <= 59)))
            deco_at = i;                /* the first decoration, or the first type: the new decorations go before it */
        switch (op) {
        case 17:    /* OpCapability */
            caps_end = i + len;
            for (int c = 0; c < 3; c++)
                if (len >= 2 && a[1] == caps[c])
                    has_cap[c] = true;
            break;
        case 10:    /* OpExtension: a string */
            if (len == 1 + sizeof(ext) / 4 && !memcmp(&a[1], ext, sizeof(ext)))
                has_ext = true;
            break;
        case 25: case 26: case 27:      /* OpTypeImage, OpTypeSampler, OpTypeSampledImage */
            if (len >= 2 && a[1] < bound)
                kind[a[1]] = 1;
            break;
        case 28: case 29:   /* OpTypeArray, OpTypeRuntimeArray: result, element type */
            if (len >= 3 && a[1] < bound && K(a[2]) == 1)
                kind[a[1]] = 2;
            break;
        case 32:    /* OpTypePointer: result, storage class, type */
            if (len >= 4 && a[1] < bound && K(a[3]) == 2)
                kind[a[1]] = 3;
            break;
        case 59:    /* OpVariable: type, result, storage class */
            if (len >= 4 && a[2] < bound && K(a[1]) == 3)
                kind[a[2]] = 4;
            break;
        case 65: case 66:   /* OpAccessChain, OpInBoundsAccessChain: type, result, base, indexes */
            if (len >= 5 && a[2] < bound && K(a[3]) == 4) {
                kind[a[2]] = 5;
                marked++;
            }
            break;
        case 61:    /* OpLoad: type, result, pointer */
        case 86:    /* OpSampledImage: type, result, image, sampler */
        case 100:   /* OpImage: type, result, sampled image */
            if (len >= 4 && a[2] < bound && K(a[3]) == 5 && kind[a[2]] != 5) {
                kind[a[2]] = 5;
                marked++;
            }
            break;
        }
        i += len;
    }
#undef K
    if (!marked) {
        *out_bytes = 0;
        goto done;
    }
    if (!deco_at || deco_at < caps_end)
        goto done;
    /* at most: three capabilities, the extension, a decoration per marked ID */
    if (!(out = malloc((n + 6 + 1 + sizeof(ext) / 4 + 3 * (size_t)marked) * sizeof(*out))))
        goto done;
    memcpy(out, w, caps_end * sizeof(*out));
    o = caps_end;
    for (int c = 0; c < 3; c++) {
        if (!has_cap[c]) {
            out[o++] = 2u << 16 | 17;
            out[o++] = caps[c];
        }
    }
    /* (from SPIR-V 1.5 on the decoration needs no extension) */
    if (!has_ext && w[1] < 0x00010500) {
        out[o++] = (uint32_t)(1 + sizeof(ext) / 4) << 16 | 10;
        memcpy(&out[o], ext, sizeof(ext));
        o += sizeof(ext) / 4;
    }
    memcpy(&out[o], &w[caps_end], (deco_at - caps_end) * sizeof(*out));
    o += deco_at - caps_end;
    for (uint32_t id = 0; id < bound; id++) {
        if (kind[id] == 5) {
            out[o++] = 3u << 16 | 71;   /* OpDecorate id NonUniform */
            out[o++] = id;
            out[o++] = 5300;
        }
    }
    memcpy(&out[o], &w[deco_at], (n - deco_at) * sizeof(*out));
    o += n - deco_at;
    *out_bytes = o * sizeof(*out);
done:
    free(kind);
    return out;
}

/*
 * Does the module's function count on the threads of a SIMD group running in step? It does if it has a barrier
 * whose scope is the subgroup (Metal's simdgroup_barrier), or declares one of the capabilities for operations
 * across a subgroup (what Metal's simd_* and quad_* functions become).
 *
 * Why it is asked: Metal tells a program how many threads a SIMD group has (threadExecutionWidth: 32 here), and
 * a kernel may hand data from one thread of a SIMD group to another through threadgroup memory with nothing
 * between the write and the read but a simdgroup_barrier, which is right when the group's threads run in step.
 * The card's compiler runs a kernel 8, 16 or 32 threads to a hardware thread as it sees fit, usually 16; then
 * the two halves of a group of 32 are two hardware threads, and one read a slot before the other had written
 * it (Metal Performance Shaders' local contrast normalization: other numbers in a few pixels of the last row,
 * from run to run). For a kernel that asks this, the driver has the card run 32 threads to a hardware thread.
 *
 * 1 yes, 0 no, -1 a module that does not parse.
 */
#ifndef AXM_SIMD_GROUP_THREADS
#define AXM_SIMD_GROUP_THREADS 32
#endif
static inline int axm_spv_simd_groups(const uint32_t *w, size_t bytes)
{
    enum { OP_CAPABILITY = 17, OP_CONSTANT = 43, OP_CONTROL_BARRIER = 224, SCOPE_SUBGROUP = 3,
           CAP_GROUP_NON_UNIFORM = 61, CAP_GROUP_NON_UNIFORM_QUAD = 68 };
    const size_t n = bytes / 4;
    uint32_t bound;
    uint8_t *subgroup;                  /* per ID: 1 for an integer constant whose value is the subgroup's scope */
    int uses = 0;

    if ((bytes & 3) || n < 5 || w[0] != AXM_SPV_MAGIC)
        return -1;
    bound = w[3];
    if (!bound || bound > n)
        return -1;
    if (!(subgroup = calloc(bound, 1)))
        return -1;
    for (size_t i = 5; i < n; ) {
        const uint32_t op = w[i] & 0xffff, len = w[i] >> 16;

        if (!len || len > n - i) {
            free(subgroup);
            return -1;
        }
        if (op == OP_CAPABILITY && len >= 2 && w[i + 1] >= CAP_GROUP_NON_UNIFORM && w[i + 1] <= CAP_GROUP_NON_UNIFORM_QUAD)
            uses = 1;
        /* (a scope is the ID of a constant of 32 bits: OpConstant <type> <result> <value>) */
        if (op == OP_CONSTANT && len == 4 && w[i + 2] < bound && w[i + 3] == SCOPE_SUBGROUP)
            subgroup[w[i + 2]] = 1;
        /* OpControlBarrier <execution scope> <memory scope> <semantics> */
        if (op == OP_CONTROL_BARRIER && len == 4 && w[i + 1] < bound && subgroup[w[i + 1]])
            uses = 1;
        i += len;
    }
    free(subgroup);
    return uses;
}

#endif
