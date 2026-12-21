/* SPDX-License-Identifier: MIT */
/*
 * The tables between Metal's way of naming a shader's arguments and Vulkan's.
 *
 *   Metal: an encoder has, per stage, 31 buffer slots, 128 texture slots and 16 sampler slots, and a function says
 *          [[buffer(n)]], [[texture(n)]], [[sampler(n)]]. Vertex data comes from the same buffer slots, through the
 *          pipeline's vertex descriptor. A kernel's threadgroup size is given with each dispatch.
 *   Vulkan: a stage's arguments are the bindings of a descriptor set; vertex data comes from numbered vertex
 *          buffer bindings, of which a card has fewer than 31; a kernel's group size is part of the pipeline.
 *
 * Three tables, each built once per pipeline state and used at every draw or dispatch:
 *   axm_bind_build     which Metal slot (or which sampler of the shader's own) each binding of a stage's set takes.
 *                      Built from the translator's reflection (which Metal argument is which binding) and from the
 *                      module itself (what it really declares, axm_spirv.h); a module the two do not agree on, or
 *                      one with something this driver cannot bind, is refused with the reason.
 *   axm_vertex_build   the vertex descriptor as Vulkan vertex bindings numbered from 0, and which Metal buffer
 *                      slot feeds each.
 *   axm_dispatch_plan  a grid of threads and a threadgroup size as the dispatches the translator's kernels expect:
 *                      whole groups in one, and where the grid is not a multiple of the group, the remainders in
 *                      up to seven more with smaller groups (the translator's contract, translator/translator/
 *                      docs/REFLECTION.md: "kernel_dispatch"; 12 words of push constants say where a dispatch lies).
 *
 * Plain C, no Metal and no Vulkan in it, so the host tests run it (tests/host/test_metal.h).
 */
#ifndef AXM_BIND_H
#define AXM_BIND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "axm_spirv.h"

#define AXM_SLOTS_BUFFER        31
#define AXM_SLOTS_TEXTURE       128
#define AXM_SLOTS_SAMPLER       16
#define AXM_MAX_STATIC_SAMPLERS 16
#define AXM_BIND_MAX            (AXM_SLOTS_BUFFER + 2 * AXM_SLOTS_TEXTURE + AXM_SLOTS_SAMPLER + AXM_MAX_STATIC_SAMPLERS + 2)
/* The set the translator's shaders reach the heap of all textures and samplers through (axm_vk.h's AXM_HEAP_SET:
 * binding 0 the sampled textures, 1 the samplers, 2 the written textures, each an array without a length). */
#define AXM_BIND_HEAP_SET       2
/* How long an array of textures inside an argument buffer may be where the translator leaves it in the function's
 * own set: the driver then writes as many descriptors with every draw. */
#define AXM_EMBEDDED_MAX        1024

/* What a binding is fed from. */
enum axm_res {
    AXM_RES_NONE = 0,
    AXM_RES_BUFFER,             /* the stage's buffer slot `slot` */
    AXM_RES_TEXTURE,            /* the stage's texture slot `slot`, sampled or fetched */
    AXM_RES_STORAGE_TEXTURE,    /* the stage's texture slot `slot`, read and written as storage */
    AXM_RES_SAMPLER,            /* the stage's sampler slot `slot` */
    AXM_RES_STATIC_SAMPLER,     /* a sampler the shader itself declares (constexpr sampler): the table's statics[slot] */
    AXM_RES_DISPATCH,           /* a kernel's 48 bytes that place a dispatch, read from a buffer of the driver's own
                                 * (axm_spv_push_to_uniform): the binding AXM_BINDING_DISPATCH, a uniform buffer */
    /* What an argument buffer brings. Most of it the shader reaches by itself (the heap, addresses); these are
     * what the translator leaves as bindings of the function's own set: */
    AXM_RES_ADDRESS_TABLE,      /* a table of the stage's buffer slots' addresses on the card, 64 bits each, made by
                                 * the driver for the draw: entry n and entry 32 + n are slot n's */
    AXM_RES_EMBEDDED_TEXTURE,   /* a texture (or an array of them) that is a member of the argument buffer in buffer
                                 * slot `slot`: its number is the eight bytes at `field_offset` (+ 8 for each further
                                 * one), read from the buffer when the draw is encoded */
    AXM_RES_EMBEDDED_STORAGE_TEXTURE,   /* the same, written as storage */
    AXM_RES_EMBEDDED_SAMPLER,   /* the same for a sampler */
    /* Metal's texture buffer: a texture whose texels are a buffer's bytes, read by index. It is set in a texture
     * slot like any texture, and is another kind of thing to the card (a view of a buffer, not of an image): */
    AXM_RES_TEXEL_BUFFER,       /* the stage's texture slot `slot`, which must hold a texture buffer; fetched */
    AXM_RES_STORAGE_TEXEL_BUFFER,   /* the same, read and written as storage */
    /* Ray tracing (AXMAccel.m): */
    AXM_RES_ACCELERATION,       /* the acceleration structure set at the stage's buffer index `slot` */
    AXM_RES_INSTANCE_IDS,       /* what the translator's functions read an instance's user ID from: a buffer of the
                                 * driver's own with a number of 32 bits for each instance of the instance
                                 * acceleration structure the stage has set; the binding AXM_BINDING_INSTANCE_IDS */
};

/* (the translator's: the stage's buffer bindings are 0 to 30 for Metal's slots, and it keeps the next for this) */
#define AXM_BINDING_INSTANCE_IDS    31

/* Where the driver puts that buffer: a binding of the stage's set that the translator's layout leaves free
 * (its written textures end at 607, what it makes up itself begins at 640). */
#define AXM_BINDING_DISPATCH    639

/* --- the translator's reflection, as far as this driver reads it (axm_reflect.m fills it from the JSON) ------ */

enum { AXM_FILTER_NEAREST = 0, AXM_FILTER_LINEAR = 1 };
enum { AXM_MIP_NONE = 0, AXM_MIP_NEAREST = 1, AXM_MIP_LINEAR = 2 };
enum { AXM_ADDRESS_CLAMP_TO_EDGE = 0, AXM_ADDRESS_MIRROR_CLAMP_TO_EDGE, AXM_ADDRESS_REPEAT, AXM_ADDRESS_MIRROR_REPEAT,
       AXM_ADDRESS_CLAMP_TO_ZERO, AXM_ADDRESS_CLAMP_TO_BORDER };
enum { AXM_COMPARE_NEVER = 0, AXM_COMPARE_LESS, AXM_COMPARE_EQUAL, AXM_COMPARE_LESS_EQUAL, AXM_COMPARE_GREATER,
       AXM_COMPARE_NOT_EQUAL, AXM_COMPARE_GREATER_EQUAL, AXM_COMPARE_ALWAYS };      /* (MTLCompareFunction's values) */
enum { AXM_BORDER_TRANSPARENT_BLACK = 0, AXM_BORDER_OPAQUE_BLACK, AXM_BORDER_OPAQUE_WHITE };

struct axm_sampler_state {
    uint8_t min_filter, mag_filter, mip_filter;
    uint8_t address[3];
    uint8_t compare;            /* AXM_COMPARE_*; a comparison is made only if compare_on */
    bool compare_on;
    bool pixel_coordinates;     /* not normalized: only for a sampler a shader declares, where the translator does the work */
    uint8_t border;
    uint16_t max_anisotropy;
    float lod_min, lod_max, lod_bias;
};

/*
 * The anisotropy a sampler state is given on the card: 1 is none. Metal lets a state name any number with any
 * filters and does not say what the two mean together. Apple's device takes each of the anisotropic filter's taps
 * with the state's own filter, so a state with nearest filters still reads texels, and reads exactly the nearest
 * one wherever the footprint is close to round. The card's anisotropic filter is a mode of its sampler that stands
 * in for the minification and the magnification filter alike and takes linear taps: it is switched on only for a
 * state whose two filters are linear. (SceneKit gives every material's sampler the largest anisotropy; a material
 * with a nearest filter was blurred along every texel's edge.) card_max: the most the card takes, 0 if it has
 * no anisotropic filter.
 */
static inline uint32_t axm_sampler_anisotropy(const struct axm_sampler_state *s, uint32_t card_max)
{
    if (s->max_anisotropy <= 1 || card_max <= 1)
        return 1;
    if (s->min_filter != AXM_FILTER_LINEAR || s->mag_filter != AXM_FILTER_LINEAR)
        return 1;
    return s->max_anisotropy < card_max ? s->max_anisotropy : card_max;
}

struct axm_refl_binding {
    uint8_t res;                /* enum axm_res; AXM_RES_NONE for a kind this driver does not bind */
    bool described;             /* it has a descriptor (set, binding, count) */
    uint32_t metal_index;
    uint32_t set, binding, count;
    struct axm_sampler_state sampler;   /* AXM_RES_STATIC_SAMPLER */
    uint32_t buffer_index, field_offset;    /* AXM_RES_EMBEDDED_*: the buffer slot of the argument buffer, and where in it */
};

#define AXM_REFL_MAX 256
enum { AXM_DISPATCH_NONE = 0, AXM_DISPATCH_WORKGROUPS, AXM_DISPATCH_THREADS_FIXED, AXM_DISPATCH_THREADS_DYNAMIC };

/*
 * What a vertex function hands on and a fragment function takes ("varyings"). Metal joins the two by the name
 * each has in the function (its attribute: [[user(name)]], or the member's own name), not by order: a fragment
 * function may take fewer than the vertex function writes, and in any order. The translator numbers each
 * function's own in the order they stand there and says each one's name; the two numberings agree only if the
 * fragment function takes all of them in the vertex function's order.
 */
#define AXM_VARYINGS_MAX 32
struct axm_varying {
    uint32_t location;          /* in the function's module */
    uint64_t name;              /* axm_varying_name of its name; 0: it has none, and is known by its location alone */
};

struct axm_reflection {
    uint32_t n;
    struct axm_refl_binding b[AXM_REFL_MAX];
    /* a kernel: */
    uint8_t dispatch;           /* AXM_DISPATCH_* */
    uint32_t push_offset;       /* where the 48 bytes that place a dispatch lie in the push constants */
    uint32_t local_size[3];     /* the group size the module has without specialization */
    uint32_t threadgroup_buffers;   /* buffer slots that are threadgroup memory (no descriptor), a bit each */
    /* a vertex function: what it hands on; a fragment function: what it takes */
    uint32_t nvaryings;
    struct axm_varying varyings[AXM_VARYINGS_MAX];
};

/* A name as struct axm_varying keeps it: 64 bits of it (FNV-1a), never 0. */
static inline uint64_t axm_varying_name(const char *name)
{
    uint64_t h = 0xcbf29ce484222325ull;

    if (!name)
        return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        h = (h ^ *p) * 0x100000001b3ull;
    return h ? h : 1;
}

/*
 * Where a fragment module's inputs must be for a vertex module's outputs: map[l], for an input at location l of
 * the fragment module, is the location the vertex function writes the varying of the same name to. An input the
 * vertex function does not write (Metal makes no pipeline of such a pair; a program may still ask) is given a
 * location the vertex function writes nothing to, so that it reads nothing rather than another varying. Every
 * other entry of map[] is its own index. Returns whether any input has to move.
 */
static inline bool axm_varying_map(const struct axm_reflection *vs, const struct axm_reflection *fs, uint8_t map[32])
{
    uint32_t written = 0, taken = 0;
    bool unmatched[AXM_VARYINGS_MAX] = { false };
    bool moves = false;

    for (uint32_t l = 0; l < 32; l++)
        map[l] = (uint8_t)l;
    for (uint32_t i = 0; i < vs->nvaryings && i < AXM_VARYINGS_MAX; i++)
        if (vs->varyings[i].location < 32)
            written |= 1u << vs->varyings[i].location;
    for (uint32_t i = 0; i < fs->nvaryings && i < AXM_VARYINGS_MAX; i++) {
        const struct axm_varying *f = &fs->varyings[i];
        const struct axm_varying *from = NULL;

        if (f->location >= 32)
            continue;
        for (uint32_t k = 0; k < vs->nvaryings && k < AXM_VARYINGS_MAX && !from; k++) {
            const struct axm_varying *v = &vs->varyings[k];

            /* (two without a name are the same if they are at the same place) */
            if (v->location < 32 && v->name == f->name && (f->name || v->location == f->location))
                from = v;
        }
        if (from) {
            map[f->location] = (uint8_t)from->location;
            taken |= 1u << from->location;
        } else {
            unmatched[i] = true;
        }
    }
    for (uint32_t i = 0; i < fs->nvaryings && i < AXM_VARYINGS_MAX; i++) {
        const struct axm_varying *f = &fs->varyings[i];

        if (!unmatched[i])
            continue;
        /* its own place if nothing is written there and no other input was moved there; else the highest free one */
        uint32_t to = f->location;
        if ((written | taken) & (1u << to)) {
            for (to = 31; to > 0 && ((written | taken) & (1u << to)); to--)
                ;
            if ((written | taken) & (1u << to))
                to = f->location;       /* (none is free: 32 varyings written and all of them taken) */
        }
        map[f->location] = (uint8_t)to;
        taken |= 1u << to;
    }
    for (uint32_t l = 0; l < 32; l++)
        moves |= map[l] != l;
    return moves;
}

/* --- a stage's set ------------------------------------------------------------------------------------------- */

struct axm_bind_entry {
    uint32_t binding;
    uint8_t res;                /* enum axm_res */
    uint8_t slot;               /* (AXM_RES_EMBEDDED_*: the buffer slot of the argument buffer) */
    uint8_t dim;                /* textures: AXM_DIM_* as the module declares it */
    uint8_t comp;               /* textures and texture buffers: AXM_COMP_*, what the module reads of it */
    bool arrayed, multisampled;
    uint16_t count;             /* 1; an array of textures as one argument: how many, fed from slot, slot + 1, ...
                                 * (AXM_RES_EMBEDDED_*: from the eight bytes at field_offset, field_offset + 8, ...) */
    uint32_t field_offset;      /* AXM_RES_EMBEDDED_* */
};

struct axm_bind_table {
    uint32_t n;
    struct axm_bind_entry e[AXM_BIND_MAX];
    uint32_t nstatic;
    struct axm_sampler_state statics[AXM_MAX_STATIC_SAMPLERS];
    uint32_t buffers;           /* the buffer slots that are arguments of the stage, a bit each */
    uint32_t images;            /* how many textures the set holds in all, arrays counted member by member */
    bool heap;                  /* the module reaches textures or samplers through the heap (set AXM_BIND_HEAP_SET) */
    bool embedded;              /* the set has members of an argument buffer (AXM_RES_EMBEDDED_*): it depends on the
                                 * buffer's bytes, so it is written anew for every draw */
    bool addresses;             /* it has the table of addresses (AXM_RES_ADDRESS_TABLE) */
};

static inline int axm_bind_fail_(char *err, size_t errlen, const char *what, uint32_t set, uint32_t binding)
{
    snprintf(err, errlen, "%s (set %u, binding %u)", what, set, binding);
    return -1;
}

/*
 * The table of the one set a stage's module uses. Every bound variable of the module must be in `set`, must be
 * known to the reflection as one Metal argument (or one sampler of the shader's own, or one member of an argument
 * buffer) of a matching kind, and must be a single thing or an array of textures with a length. The one exception
 * is the heap of all textures and samplers, which is a set of its own that the driver keeps (t->heap says that
 * the module uses it).
 */
static inline int axm_bind_build(const struct axm_spv_info *spv, uint32_t set, const struct axm_reflection *refl,
                                 struct axm_bind_table *t, char *err, size_t errlen)
{
    memset(t, 0, sizeof(*t));
    for (uint32_t v = 0; v < spv->nvars; v++) {
        const struct axm_spv_var *var = &spv->vars[v];
        const struct axm_refl_binding *r = NULL;
        struct axm_bind_entry *e = NULL;
        uint8_t res = AXM_RES_NONE;
        uint32_t limit = 0, member = 0;    /* member: which one of an array of samplers the binding is */
        bool embedded;

        /* The heap of all textures and samplers: the shader indexes it with the numbers it reads from an argument
         * buffer. Nothing of it is in the stage's set; the three arrays are what the driver keeps there. */
        if (var->set == AXM_BIND_HEAP_SET && set != AXM_BIND_HEAP_SET) {
            if (var->count || !((var->binding == 0 && var->kind == AXM_SPV_SAMPLED_IMAGE) || (var->binding == 1 && var->kind == AXM_SPV_SAMPLER) ||
                                (var->binding == 2 && var->kind == AXM_SPV_STORAGE_IMAGE)))
                return axm_bind_fail_(err, errlen, "the shader reaches something through the heap of all textures that this driver "
                                      "does not keep there (a texture buffer, or not an array without a length)", var->set, var->binding);
            t->heap = true;
            continue;
        }
        if (var->set != set)
            return axm_bind_fail_(err, errlen, "the shader has an argument in a set this driver does not fill", var->set, var->binding);
        /* An array as one argument: of textures it is taken (the binding is then an array of as many, fed from
         * as many texture slots in a row); of samplers or buffers, or one without a length, it is not. */
        if (var->count != 1 && (!var->count || (var->kind != AXM_SPV_SAMPLED_IMAGE && var->kind != AXM_SPV_STORAGE_IMAGE)))
            return axm_bind_fail_(err, errlen, "an array of samplers, buffers or texture buffers as one argument, or an array "
                                  "without a length, is not in this driver yet", var->set, var->binding);
        /* the driver's own: not an argument of the Metal function, so the reflection does not know it */
        if (var->binding == AXM_BINDING_DISPATCH) {
            if (var->kind != AXM_SPV_UNIFORM_BUFFER)
                return axm_bind_fail_(err, errlen, "the shader has an argument at the binding this driver keeps for itself",
                                      var->set, var->binding);
            for (uint32_t i = 0; i < t->n; i++)
                if (t->e[i].binding == var->binding)
                    return axm_bind_fail_(err, errlen, "the shader uses one binding as two kinds of argument", var->set, var->binding);
            if (t->n == AXM_BIND_MAX)
                return axm_bind_fail_(err, errlen, "more arguments than a Metal function can have", var->set, var->binding);
            t->e[t->n].binding = var->binding;
            t->e[t->n].res = AXM_RES_DISPATCH;
            t->e[t->n].count = 1;
            t->n++;
            continue;
        }
        /* (the reflection's own set is 0 for every stage; the binding numbers are what both share) */
        if (var->binding == AXM_BINDING_INSTANCE_IDS && var->kind == AXM_SPV_STORAGE_BUFFER) {
            bool named = false;

            for (uint32_t i = 0; i < refl->n; i++)
                named |= refl->b[i].described && refl->b[i].binding == var->binding;
            if (!named) {
                /* the translator's own, as the dispatch block above: not an argument of the Metal function */
                for (uint32_t i = 0; i < t->n; i++)
                    if (t->e[i].binding == var->binding)
                        e = &t->e[i];
                if (e)
                    continue;
                if (t->n == AXM_BIND_MAX)
                    return axm_bind_fail_(err, errlen, "more arguments than a Metal function can have", var->set, var->binding);
                t->e[t->n].binding = var->binding;
                t->e[t->n].res = AXM_RES_INSTANCE_IDS;
                t->e[t->n].count = 1;
                t->n++;
                continue;
            }
        }
        for (uint32_t i = 0; i < refl->n; i++) {
            const struct axm_refl_binding *c = &refl->b[i];

            if (!c->described || c->binding != var->binding)
                continue;
            if (r && (r->res != c->res || r->metal_index != c->metal_index))
                return axm_bind_fail_(err, errlen, "the translator's reflection names two different arguments for one binding",
                                      var->set, var->binding);
            r = c;
        }
        /* An array of samplers as an argument of the function itself: the reflection names it once, with its
         * first binding and its length, and the module declares a sampler for each member at the bindings that
         * follow one another (the translator names every member by a constant: translator/, sampler_index). So a
         * sampler at a binding nothing names is member (binding - first) of such an array, and is fed from the
         * sampler slot that many behind the array's first. */
        if (!r && var->kind == AXM_SPV_SAMPLER && var->count == 1) {
            for (uint32_t i = 0; i < refl->n; i++) {
                const struct axm_refl_binding *c = &refl->b[i];

                if (c->described && c->res == AXM_RES_SAMPLER && c->count > 1 && var->binding > c->binding &&
                    var->binding - c->binding < c->count) {
                    r = c;
                    member = var->binding - c->binding;
                    break;
                }
            }
        }
        if (!r)
            return axm_bind_fail_(err, errlen, "the shader's module declares an argument the translator's reflection does not name",
                                  var->set, var->binding);
        switch (var->kind) {
        case AXM_SPV_STORAGE_BUFFER:    /* (every buffer of the translator's is one; a uniform block is not taken) */
            res = r->res == AXM_RES_BUFFER ? AXM_RES_BUFFER : r->res == AXM_RES_ADDRESS_TABLE ? AXM_RES_ADDRESS_TABLE : AXM_RES_NONE;
            limit = AXM_SLOTS_BUFFER;
            break;
        case AXM_SPV_SAMPLED_IMAGE:
            res = r->res == AXM_RES_TEXTURE ? AXM_RES_TEXTURE : r->res == AXM_RES_EMBEDDED_TEXTURE ? AXM_RES_EMBEDDED_TEXTURE : AXM_RES_NONE;
            limit = AXM_SLOTS_TEXTURE;
            break;
        case AXM_SPV_STORAGE_IMAGE:
            res = r->res == AXM_RES_STORAGE_TEXTURE ? AXM_RES_STORAGE_TEXTURE :
                  r->res == AXM_RES_EMBEDDED_STORAGE_TEXTURE ? AXM_RES_EMBEDDED_STORAGE_TEXTURE : AXM_RES_NONE;
            limit = AXM_SLOTS_TEXTURE;
            break;
        case AXM_SPV_TEXEL_BUFFER:      /* (the reflection names a texture buffer as it names any texture) */
            res = r->res == AXM_RES_TEXTURE ? AXM_RES_TEXEL_BUFFER : AXM_RES_NONE;
            limit = AXM_SLOTS_TEXTURE;
            break;
        case AXM_SPV_STORAGE_TEXEL_BUFFER:
            res = r->res == AXM_RES_STORAGE_TEXTURE ? AXM_RES_STORAGE_TEXEL_BUFFER : AXM_RES_NONE;
            limit = AXM_SLOTS_TEXTURE;
            break;
        case AXM_SPV_ACCELERATION:
            res = r->res == AXM_RES_ACCELERATION ? AXM_RES_ACCELERATION : AXM_RES_NONE;
            limit = AXM_SLOTS_BUFFER;
            break;
        case AXM_SPV_SAMPLER:
            if (r->res == AXM_RES_SAMPLER) {
                res = AXM_RES_SAMPLER;
                limit = AXM_SLOTS_SAMPLER;
            } else if (r->res == AXM_RES_STATIC_SAMPLER) {
                res = AXM_RES_STATIC_SAMPLER;
            } else if (r->res == AXM_RES_EMBEDDED_SAMPLER) {
                res = AXM_RES_EMBEDDED_SAMPLER;
            }
            break;
        default:
            return axm_bind_fail_(err, errlen, "the shader has an argument of a kind this driver cannot bind", var->set, var->binding);
        }
        if (res == AXM_RES_NONE)
            return axm_bind_fail_(err, errlen, "the shader's module and the translator's reflection disagree on what an argument is",
                                  var->set, var->binding);
        embedded = res == AXM_RES_EMBEDDED_TEXTURE || res == AXM_RES_EMBEDDED_STORAGE_TEXTURE || res == AXM_RES_EMBEDDED_SAMPLER;
        if (embedded) {
            /* a member of an argument buffer: the buffer's slot, and the member's eight bytes for each of the array */
            if (r->buffer_index >= AXM_SLOTS_BUFFER || var->count > AXM_EMBEDDED_MAX || r->field_offset > UINT32_MAX - 8 * var->count)
                return axm_bind_fail_(err, errlen, "a member of an argument buffer in a buffer Metal has not, or an array of them longer "
                                      "than this driver takes", var->set, var->binding);
        } else if (res != AXM_RES_STATIC_SAMPLER && res != AXM_RES_ADDRESS_TABLE &&
                   (r->metal_index >= limit || member >= limit - r->metal_index || var->count > limit - r->metal_index - member)) {
            return axm_bind_fail_(err, errlen, "an argument index beyond what Metal has", var->set, var->binding);
        }
        if (member && res != AXM_RES_SAMPLER)
            return axm_bind_fail_(err, errlen, "the shader's module and the translator's reflection disagree on what an argument is",
                                  var->set, var->binding);
        if (var->count != 1 && r->count != var->count)
            return axm_bind_fail_(err, errlen, "the shader's module and the translator's reflection disagree on how long an array of "
                                  "textures is", var->set, var->binding);
        /* a module may declare one binding twice (two views of one buffer): one entry */
        for (uint32_t i = 0; i < t->n; i++)
            if (t->e[i].binding == var->binding)
                e = &t->e[i];
        if (e) {
            /* (of another length it cannot be: the reflection has one length for the binding, and both were held to it) */
            if (e->res != res)
                return axm_bind_fail_(err, errlen, "the shader uses one binding as two kinds of argument", var->set, var->binding);
            continue;
        }
        if (t->n == AXM_BIND_MAX)
            return axm_bind_fail_(err, errlen, "more arguments than a Metal function can have", var->set, var->binding);
        e = &t->e[t->n];
        e->binding = var->binding;
        e->res = res;
        e->dim = var->dim;
        e->comp = var->comp;
        e->arrayed = var->arrayed;
        e->multisampled = var->multisampled;
        e->count = (uint16_t)var->count;
        if (var->kind == AXM_SPV_SAMPLED_IMAGE || var->kind == AXM_SPV_STORAGE_IMAGE)
            t->images += var->count;
        if (embedded) {
            e->slot = (uint8_t)r->buffer_index;
            e->field_offset = r->field_offset;
            t->embedded = true;
        } else if (res == AXM_RES_ADDRESS_TABLE) {
            t->addresses = true;
        } else if (res == AXM_RES_STATIC_SAMPLER) {
            /* (one with coordinates in pixels is no different here: the translator turns what is sampled through
             * it into fetches of texels and filters them in the shader, and the sampler is bound and not asked) */
            if (t->nstatic == AXM_MAX_STATIC_SAMPLERS)
                return axm_bind_fail_(err, errlen, "more samplers of the shader's own than this driver takes", var->set, var->binding);
            e->slot = (uint8_t)t->nstatic;
            t->statics[t->nstatic++] = r->sampler;
        } else {
            e->slot = (uint8_t)(r->metal_index + member);
            if (res == AXM_RES_BUFFER)
                t->buffers |= 1u << r->metal_index;
        }
        t->n++;
    }
    return 0;
}

/* --- vertex data --------------------------------------------------------------------------------------------- */

#define AXM_VERTEX_SLOTS 31     /* Metal's attributes, and its buffer slots */
enum { AXM_STEP_CONSTANT = 0, AXM_STEP_PER_VERTEX = 1, AXM_STEP_PER_INSTANCE = 2 };    /* (MTLVertexStepFunction's values) */

struct axm_vertex_in {          /* a Metal vertex descriptor */
    struct { uint8_t format; uint8_t buffer; uint32_t offset; } attr[AXM_VERTEX_SLOTS];     /* format 0: not used */
    struct { uint32_t stride; uint8_t step; bool dynamic; uint32_t rate; } layout[AXM_VERTEX_SLOTS];
};

struct axm_vertex_table {
    uint32_t nattrs;
    struct { uint8_t location, binding, format; uint32_t offset; } attr[AXM_VERTEX_SLOTS];  /* format: MTLVertexFormat */
    uint32_t nbindings;
    struct { uint8_t buffer; bool per_instance; uint32_t stride, divisor; } binding[AXM_VERTEX_SLOTS];
    uint32_t buffers;           /* the buffer slots vertex data comes from, a bit each */
};

/*
 * `reads`: the attribute locations the vertex function reads (a bit each). Each must be described; attributes the
 * function does not read are left out. The buffer slots in use are numbered from 0 in rising order.
 */
static inline int axm_vertex_build(const struct axm_vertex_in *in, uint32_t reads, uint32_t max_bindings, uint32_t max_stride,
                                   bool zero_divisor, struct axm_vertex_table *t, char *err, size_t errlen)
{
    uint8_t binding_of[AXM_VERTEX_SLOTS];

    memset(t, 0, sizeof(*t));
    memset(binding_of, 0xff, sizeof(binding_of));
    for (uint32_t i = 0; i < AXM_VERTEX_SLOTS; i++) {
        if (!(reads & (1u << i)))
            continue;
        if (!in || !in->attr[i].format) {
            snprintf(err, errlen, "the vertex function reads attribute %u, which the vertex descriptor does not describe", i);
            return -1;
        }
        if (in->attr[i].buffer >= AXM_VERTEX_SLOTS) {
            snprintf(err, errlen, "attribute %u is in buffer %u: Metal has 31 buffer slots", i, in->attr[i].buffer);
            return -1;
        }
        t->buffers |= 1u << in->attr[i].buffer;
    }
    if (reads >> AXM_VERTEX_SLOTS) {
        snprintf(err, errlen, "the vertex function reads an attribute beyond the 31 Metal has");
        return -1;
    }
    for (uint32_t b = 0; b < AXM_VERTEX_SLOTS; b++) {
        if (!(t->buffers & (1u << b)))
            continue;
        const uint32_t k = t->nbindings;

        if (k >= max_bindings) {
            snprintf(err, errlen, "vertex data from more buffers than the card takes (%u)", max_bindings);
            return -1;
        }
        t->binding[k].buffer = (uint8_t)b;
        switch (in->layout[b].step) {
        case AXM_STEP_CONSTANT:         /* every vertex reads the same element: a stride of nothing */
            t->binding[k].stride = 0;
            break;
        case AXM_STEP_PER_VERTEX:
            t->binding[k].stride = in->layout[b].stride;
            break;
        case AXM_STEP_PER_INSTANCE:
            t->binding[k].stride = in->layout[b].stride;
            t->binding[k].per_instance = true;
            t->binding[k].divisor = in->layout[b].rate;
            if (!in->layout[b].rate && !zero_divisor) {
                snprintf(err, errlen, "buffer %u steps per instance with a rate of 0, which the card does not have", b);
                return -1;
            }
            break;
        default:
            snprintf(err, errlen, "buffer %u has a step function that is not in this driver (tessellation's)", b);
            return -1;
        }
        if (in->layout[b].step != AXM_STEP_CONSTANT && !in->layout[b].stride && !in->layout[b].dynamic) {
            snprintf(err, errlen, "buffer %u has vertex data and no stride", b);
            return -1;
        }
        if (t->binding[k].stride > max_stride) {
            snprintf(err, errlen, "buffer %u has a stride of %u, more than the card takes (%u)", b, t->binding[k].stride, max_stride);
            return -1;
        }
        binding_of[b] = (uint8_t)k;
        t->nbindings++;
    }
    for (uint32_t i = 0; i < AXM_VERTEX_SLOTS; i++) {
        if (!(reads & (1u << i)))
            continue;
        t->attr[t->nattrs].location = (uint8_t)i;
        t->attr[t->nattrs].binding = binding_of[in->attr[i].buffer];
        t->attr[t->nattrs].format = in->attr[i].format;
        t->attr[t->nattrs].offset = in->attr[i].offset;
        t->nattrs++;
    }
    return 0;
}

/* --- a kernel's dispatches ----------------------------------------------------------------------------------- */

struct axm_dispatch_region {
    uint32_t local[3];          /* the group size of this dispatch */
    uint32_t groups[3];         /* how many groups it runs */
    uint32_t thread_base[3];    /* the grid position of its first thread */
    uint32_t group_base[3];     /* the grid position of its first group */
};

/*
 * A grid of threads[] threads in groups of local[]: in each dimension the whole groups, and then the remainder as
 * one smaller group. The regions are every combination of the two that is not empty: one if the grid is a
 * multiple of the group in every dimension, eight at most. Returns their number; 0 if a size is 0 or a product
 * does not fit.
 */
static inline unsigned int axm_dispatch_plan(const uint32_t threads[3], const uint32_t local[3], struct axm_dispatch_region out[8])
{
    uint32_t whole[3], rest[3];
    unsigned int n = 0;

    for (int d = 0; d < 3; d++) {
        if (!threads[d] || !local[d])
            return 0;
        whole[d] = threads[d] / local[d];
        rest[d] = threads[d] % local[d];
    }
    /* part[d]: 0 the whole groups of dimension d, 1 its remainder */
    for (int pz = 0; pz < 2; pz++) {
        for (int py = 0; py < 2; py++) {
            for (int px = 0; px < 2; px++) {
                const int part[3] = { px, py, pz };
                struct axm_dispatch_region *r = &out[n];
                bool empty = false;

                for (int d = 0; d < 3; d++) {
                    if (part[d]) {
                        r->local[d] = rest[d];
                        r->groups[d] = rest[d] ? 1 : 0;
                        r->thread_base[d] = whole[d] * local[d];
                        r->group_base[d] = whole[d];
                    } else {
                        r->local[d] = local[d];
                        r->groups[d] = whole[d];
                        r->thread_base[d] = 0;
                        r->group_base[d] = 0;
                    }
                    empty |= !r->groups[d];
                }
                if (!empty)
                    n++;
            }
        }
    }
    return n;
}

/* The 12 words of push constants a kernel of the translator's reads for one region: the grid in threads, where
 * the region's first thread and first group lie, and the grid in groups. */
static inline void axm_dispatch_words(const uint32_t threads[3], const uint32_t local[3], const struct axm_dispatch_region *r,
                                      uint32_t words[12])
{
    for (int d = 0; d < 3; d++) {
        words[d] = threads[d];
        words[3 + d] = r->thread_base[d];
        words[6 + d] = r->group_base[d];
        words[9 + d] = local[d] ? threads[d] / local[d] + (threads[d] % local[d] ? 1 : 0) : 0;
    }
}

#endif
