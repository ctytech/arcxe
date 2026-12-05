/* SPDX-License-Identifier: MIT */
/*
 * Mesh shaders. Metal's mesh function gives vertices, primitives and indices to a mesh<> object, from any thread
 * of its threadgroup and in any order, and says how many primitives there are whenever it likes; its object
 * function, if the pipeline has one, fills a payload and says how many mesh threadgroups to start. The card has
 * both stages (Vulkan's mesh and task shaders), with one difference that decides everything here: a Vulkan mesh
 * shader must say how many vertices and primitives it gives before it writes the first.
 *
 * So the function's writes go into memory of the threadgroup's own first, and are copied out when every thread is
 * done. The translator lowers the two functions to kernels that write into "buffers" (translator/, mesh_lower.rs,
 * the link "Local"): the mesh kernel writes a block (the primitive count, then nv vertices, np primitives, their
 * indices) at the start of buffer 30 and reads its payload from buffer 29; the object kernel writes its grid at
 * AXM_MESH_RECORD of buffer 30 and the payload at AXM_MESH_PAYLOAD of buffer 29. This file makes stages of the
 * translated kernels, by changing their SPIR-V:
 *
 *   - the model: a kernel becomes a mesh or a task shader, which have a kernel's built-in values;
 *   - buffer 30 becomes memory the threads of a group share (Workgroup), buffer 29 the payload both stages name;
 *   - a new entry function around the kernel's: the first thread sets the count (or the grid) to nothing, all
 *     threads run the function and wait for each other, and then the first thread copies the block into the
 *     stage's outputs (as many vertices as the highest index names), or every thread ends with the grid and the
 *     payload (OpEmitMeshTasksEXT).
 *
 * Where the fragment function's inputs lie is taken from the vertex function the translator would draw the block
 * with (it numbers what a vertex has, then what a primitive has, in the block's order); what a primitive has is
 * marked so in the fragment function's module too (axm_mesh_fragment).
 *
 * Plain C: the host tests run it on modules the translator made (tests/host/test_metal7.h); tools/arcxe-xlate.m
 * writes the stages out (--mesh), for spirv-val to be asked by hand.
 */
#ifndef AXM_MESH_H
#define AXM_MESH_H

#include "axm_tess.h"       /* the module writer */

#define AXM_MESH_BUFFER         30      /* the translator's MESH_OUT_BUFFER */
#define AXM_MESH_PAYLOAD_BUFFER 29
#define AXM_MESH_RECORD         32      /* its LOCAL_RECORD: where an object kernel writes its grid, in bytes */
#define AXM_MESH_PAYLOAD        48      /* its LOCAL_PAYLOAD: where the payload begins in buffer 29 */
#define AXM_MESH_ATTRS          16

/* The nine numbers the lowering gives (axm_translate.h, axm_xlate_mesh): vertices and primitives at most, indices
 * to a primitive, the bytes of a vertex and of a primitive in the block, where the indices begin, the block's
 * length; tr is 0 here; payload: the object function's payload in bytes. */
struct axm_mesh_layout { uint32_t nv, np, k, vs, ps, idx_off, block, tr, payload; };

struct axm_mesh_attr { uint8_t location, comp, n; };    /* comp: AXM_TESS_FLOAT, _SINT, _UINT; n: components */

struct axm_mesh_plan {
    struct axm_mesh_layout layout;
    uint32_t nvattrs, npattrs;          /* what a vertex has beside its position, and what a primitive has */
    struct axm_mesh_attr vattr[AXM_MESH_ATTRS], pattr[AXM_MESH_ATTRS];  /* in the order of the block's slots */
    bool object;                        /* the pipeline has an object function */
};

/*
 * The outputs of the vertex function the translator would draw the block with: every output with a location, in
 * the order of the locations, split into what a vertex has and what a primitive has by the layout's sizes.
 * 0, or -1 with the reason.
 */
static inline int axm_mesh_outputs(const uint32_t *w, size_t bytes, struct axm_mesh_plan *plan, char *err, size_t errlen)
{
    struct kind { uint8_t kind, comp, n; uint32_t a; };     /* kind: 1 scalar, 2 vector, 4 pointer (a: pointee) */
    const size_t words = bytes / 4;
    struct axm_mesh_attr found[2 * AXM_MESH_ATTRS];
    uint32_t nfound = 0;
    int result = -1;

    plan->nvattrs = plan->layout.vs / 16 ? plan->layout.vs / 16 - 1 : 0;
    plan->npattrs = plan->layout.ps / 16;
    if (plan->nvattrs > AXM_MESH_ATTRS || plan->npattrs > AXM_MESH_ATTRS)
        return axm_tess_fail_(err, errlen, "a mesh whose vertices or primitives have more than 16 values");
    if (bytes < 20 || (bytes & 3) || w[0] != 0x07230203u || w[3] == 0 || w[3] > (1u << 20))
        return axm_tess_fail_(err, errlen, "the mesh's vertex module does not parse");
    const uint32_t bound = w[3];
    struct kind *ids = calloc(bound, sizeof(*ids));
    uint32_t *location = calloc(bound, sizeof(uint32_t));
    uint8_t *located = calloc(bound, 1);
    if (!ids || !location || !located) {
        axm_tess_fail_(err, errlen, "no memory");
        goto done;
    }
    for (size_t at = 5; at < words;) {
        const uint32_t op = w[at] & 0xffff, len = w[at] >> 16;
        const uint32_t *o = w + at;

        if (!len || at + len > words) {
            axm_tess_fail_(err, errlen, "the mesh's vertex module does not parse");
            goto done;
        }
        at += len;
        if (op == 71 && len >= 4 && o[1] < bound && o[2] == 30) {
            location[o[1]] = o[3];
            located[o[1]] = 1;
        } else if (op == 21 && len >= 4 && o[1] < bound) {
            ids[o[1]] = (struct kind){ .kind = o[2] == 32 ? 1 : 0, .comp = o[3] ? AXM_TESS_SINT : AXM_TESS_UINT, .n = 1 };
        } else if (op == 22 && len >= 3 && o[1] < bound) {
            ids[o[1]] = (struct kind){ .kind = o[2] == 32 ? 1 : 0, .comp = AXM_TESS_FLOAT, .n = 1 };
        } else if (op == 23 && len >= 4 && o[1] < bound && o[2] < bound) {
            if (ids[o[2]].kind == 1 && o[3] >= 2 && o[3] <= 4)
                ids[o[1]] = (struct kind){ .kind = 2, .comp = ids[o[2]].comp, .n = (uint8_t)o[3] };
        } else if (op == 32 && len >= 4 && o[1] < bound && o[3] < bound) {
            ids[o[1]] = (struct kind){ .kind = 4, .a = o[3] };
        } else if (op == 59 && len >= 4 && o[1] < bound && o[2] < bound && o[3] == 3 && located[o[2]]) {
            const struct kind *t = ids[o[1]].kind == 4 ? &ids[ids[o[1]].a] : NULL;

            if (!t || (t->kind != 1 && t->kind != 2) || location[o[2]] > 255 || nfound == 2 * AXM_MESH_ATTRS) {
                axm_tess_fail_(err, errlen, "a mesh vertex or primitive has a value that is neither a number nor a vector of 32-bit numbers "
                               "(halves, shorts and bytes are not in this driver's mesh stage)");
                goto done;
            }
            found[nfound++] = (struct axm_mesh_attr){ .location = (uint8_t)location[o[2]], .comp = t->comp, .n = t->n };
        }
    }
    if (nfound != plan->nvattrs + plan->npattrs) {
        axm_tess_fail_(err, errlen, "the mesh's vertex module gives another number of values than the mesh has");
        goto done;
    }
    /* by location: the translator numbers what a vertex has first, then what a primitive has, each in its order */
    for (uint32_t i = 1; i < nfound; i++)
        for (uint32_t j = i; j && found[j - 1].location > found[j].location; j--) {
            const struct axm_mesh_attr t = found[j];

            found[j] = found[j - 1];
            found[j - 1] = t;
        }
    memcpy(plan->vattr, found, plan->nvattrs * sizeof(found[0]));
    memcpy(plan->pattr, found + plan->nvattrs, plan->npattrs * sizeof(found[0]));
    result = 0;
done:
    free(ids);
    free(location);
    free(located);
    return result;
}

/* --- a kernel made a stage ----------------------------------------------------------------------------------- */

struct axm_mesh_loop_ { uint32_t counter, head, body, cont, merge, i; };

/* for (i = 0; i < count; i++): the body's block is open after this, and l->i is i in it */
static inline void axm_mesh_loop_(struct axm_sb *b, uint32_t counter, uint32_t count, struct axm_mesh_loop_ *l)
{
    const uint32_t tu = axm_sb_uint(b);

    l->counter = counter;
    l->head = b->next++;
    l->body = b->next++;
    l->cont = b->next++;
    l->merge = b->next++;
    AXM_SB(b, AXM_SB_CODE, 62, counter, axm_sb_cu(b, 0));
    AXM_SB(b, AXM_SB_CODE, 249, l->head);
    AXM_SB(b, AXM_SB_CODE, 248, l->head);
    l->i = AXM_SB_X(b, 61, tu, counter);
    const uint32_t more = AXM_SB_X(b, 176, axm_sb_bool(b), l->i, count);   /* OpULessThan */
    AXM_SB(b, AXM_SB_CODE, 246, l->merge, l->cont, 0);                     /* OpLoopMerge */
    AXM_SB(b, AXM_SB_CODE, 250, more, l->body, l->merge);
    AXM_SB(b, AXM_SB_CODE, 248, l->body);
}
static inline void axm_mesh_loop_end_(struct axm_sb *b, const struct axm_mesh_loop_ *l)
{
    AXM_SB(b, AXM_SB_CODE, 249, l->cont);
    AXM_SB(b, AXM_SB_CODE, 248, l->cont);
    AXM_SB(b, AXM_SB_CODE, 62, l->counter, AXM_SB_X(b, 128, axm_sb_uint(b), l->i, axm_sb_cu(b, 1)));
    AXM_SB(b, AXM_SB_CODE, 249, l->head);
    AXM_SB(b, AXM_SB_CODE, 248, l->merge);
}

/* A value of `a`'s type from the words at `first` on of the group's memory: what the function stored there. */
static inline uint32_t axm_mesh_value_(struct axm_sb *b, uint32_t scratch, uint32_t ptr, uint32_t first, uint8_t comp, uint8_t n)
{
    const uint32_t tu = axm_sb_uint(b), scalar = axm_sb_scalar(b, comp);
    uint32_t parts[4];

    for (uint32_t c = 0; c < n && c < 4; c++) {
        const uint32_t p = AXM_SB_X(b, 65, ptr, scratch, axm_sb_cu(b, 0), AXM_SB_X(b, 128, tu, first, axm_sb_cu(b, c)));
        const uint32_t raw = AXM_SB_X(b, 61, tu, p);

        parts[c] = comp == AXM_TESS_UINT ? raw : AXM_SB_X(b, 124, scalar, raw);
    }
    return n <= 1 ? parts[0] : axm_sb_x(b, 80, axm_sb_vec(b, comp, n), parts, n);
}

/*
 * The mesh stage (object false) or the task stage (object true) of a kernel the translator made of a function
 * lowered with the link "Local". push_offset: where the stage reads its kernel's twelve words of push constants
 * (the two stages of a pipeline each have their own: what a kernel is told of its grid differs between them).
 * For the caller to free(); NULL with the reason.
 */
static inline uint32_t *axm_mesh_fit(const uint32_t *w, size_t bytes, const struct axm_mesh_plan *plan, bool object, uint32_t push_offset,
                                     size_t *out_bytes, char *err, size_t errlen)
{
    uint32_t push_ptr[8], push_pointee[8], npush = 0, push_struct = 0;
    const size_t words = bytes / 4;
    const struct axm_mesh_layout *L = &plan->layout;
    struct axm_sb sb, *b = &sb;
    uint32_t *out = NULL;
    uint32_t main_fn = 0, var_block = 0, var_payload = 0, local_index = 0, uint_type = 0;
    size_t n = 0;

    memset(b, 0, sizeof(*b));
    if (bytes < 20 || (bytes & 3) || w[0] != 0x07230203u || w[3] == 0 || w[3] > (1u << 20)) {
        axm_tess_fail_(err, errlen, "the kernel's module does not parse");
        return NULL;
    }
    if (!object && (!L->nv || !L->np || L->k < 1 || L->k > 3 || (L->block & 3) || (L->idx_off & 3) || (L->vs & 15) || (L->ps & 15) ||
                    L->idx_off + 4 * L->np * L->k > L->block)) {
        axm_tess_fail_(err, errlen, "a layout of the mesh's block that cannot be");
        return NULL;
    }
    const uint32_t bound = w[3];
    uint32_t *binding = calloc(bound, sizeof(uint32_t));
    uint8_t *flags = calloc(bound, 1);              /* 1: has a binding; 2: BuiltIn LocalInvocationIndex; 4: a pointer to uint in a storage buffer */
    if (!binding || !flags) {
        axm_tess_fail_(err, errlen, "no memory");
        goto fail;
    }
    b->next = bound;
    /* what the module has: its entry point, the two buffers, and its types (each is there once: the new ones are those it has not) */
    for (size_t at = 5; at < words;) {
        const uint32_t op = w[at] & 0xffff, len = w[at] >> 16;
        const uint32_t *o = w + at;

        if (!len || at + len > words) {
            axm_tess_fail_(err, errlen, "the kernel's module does not parse");
            goto fail;
        }
        at += len;
        if (op == 15 && len >= 3 && o[1] == 5 && !main_fn) {
            main_fn = o[2];
        } else if (op == 71 && len >= 4 && o[1] < bound && o[2] == 33) {
            binding[o[1]] = o[3];
            flags[o[1]] |= 1;
        } else if (op == 71 && len >= 4 && o[1] < bound && o[2] == 11 && o[3] == 29) {
            flags[o[1]] |= 2;
        } else if (op == 59 && len >= 4 && o[2] < bound) {
            if (o[3] == 12 && (flags[o[2]] & 1) && binding[o[2]] == AXM_MESH_BUFFER)
                var_block = o[2];
            else if (o[3] == 12 && (flags[o[2]] & 1) && binding[o[2]] == AXM_MESH_PAYLOAD_BUFFER)
                var_payload = o[2];
            else if (o[3] == 1 && (flags[o[2]] & 2))
                local_index = o[2];
            else if (o[3] == 9)
                for (uint32_t i = 0; i < npush; i++)
                    if (push_ptr[i] == o[1])
                        push_struct = push_pointee[i];
        } else if (((op == 19 || op == 20) && len == 2) || (op == 21 && len == 4) || (op == 22 && len == 3) || (op == 23 && len == 4) ||
                   (op == 32 && len == 4) || (op == 33 && len == 3)) {
            if (b->nmemo == sizeof(b->memo) / sizeof(b->memo[0])) {
                axm_tess_fail_(err, errlen, "a kernel of more types than this driver takes");
                goto fail;
            }
            b->memo[b->nmemo].op = op;
            b->memo[b->nmemo].n = len - 2;
            b->memo[b->nmemo].id = o[1];
            memcpy(b->memo[b->nmemo++].a, o + 2, (len - 2) * sizeof(uint32_t));
            if (op == 21 && o[2] == 32 && o[3] == 0)
                uint_type = o[1];
            if (op == 32 && o[2] == 12 && o[3] == uint_type && uint_type && o[1] < bound)
                flags[o[1]] |= 4;
            if (op == 32 && o[2] == 9 && npush < 8) {
                push_ptr[npush] = o[1];
                push_pointee[npush++] = o[3];
            }
        }
    }
    if (!main_fn || !var_block) {
        axm_tess_fail_(err, errlen, "the kernel is not one the translator lowered a mesh or object function to");
        goto fail;
    }

    const uint32_t tu = axm_sb_uint(b), tb = axm_sb_bool(b), tv = axm_sb_void(b);
    const uint32_t zero = axm_sb_cu(b, 0);
    /* the group's own memory in place of buffer 30, and the payload in place of buffer 29 */
    const uint32_t block_words = object ? (AXM_MESH_RECORD + 16) / 4 : L->block / 4;
    const uint32_t block_type = b->next++, block_ptr = axm_sb_ptr(b, 4, tu);
    AXM_SB(b, AXM_SB_TYPES, 30, block_type, axm_sb_array(b, tu, block_words));
    const uint32_t block = axm_sb_var(b, 4, block_type);
    uint32_t payload = 0, payload_ptr = 0;
    if (var_payload) {
        const uint32_t payload_type = b->next++;

        AXM_SB(b, AXM_SB_TYPES, 30, payload_type, axm_sb_array(b, tu, (AXM_MESH_PAYLOAD + L->payload + 3) / 4));
        payload = axm_sb_var(b, 5402, payload_type);
        payload_ptr = axm_sb_ptr(b, 5402, tu);
    }
    uint32_t vars[8 + 2 * AXM_MESH_ATTRS], nvars = 0;
    vars[nvars++] = block;
    if (payload)
        vars[nvars++] = payload;
    if (!local_index) {
        /* (a variable of the kernel's own is in the entry point's list already; a new one goes into it) */
        local_index = axm_sb_var(b, 1, tu);
        AXM_SB(b, AXM_SB_DECO, 71, local_index, 11, 29);
        vars[nvars++] = local_index;
    }

    /* the mesh stage's outputs */
    uint32_t positions = 0, indices = 0, vout[AXM_MESH_ATTRS] = { 0 }, pout[AXM_MESH_ATTRS] = { 0 };
    const uint32_t v4 = axm_sb_vec(b, AXM_TESS_FLOAT, 4), index_type = axm_sb_vec(b, AXM_TESS_UINT, L->k);
    if (!object) {
        const uint32_t per_vertex = b->next++;

        AXM_SB(b, AXM_SB_TYPES, 30, per_vertex, v4);
        AXM_SB(b, AXM_SB_DECO, 71, per_vertex, 2);                  /* Block */
        AXM_SB(b, AXM_SB_DECO, 72, per_vertex, 0, 11, 0);           /* member 0: BuiltIn Position */
        positions = axm_sb_var(b, 3, axm_sb_array(b, per_vertex, L->nv));
        indices = axm_sb_var(b, 3, axm_sb_array(b, index_type, L->np));
        AXM_SB(b, AXM_SB_DECO, 71, indices, 11, L->k == 3 ? 5296 : L->k == 2 ? 5295 : 5294);
        AXM_SB(b, AXM_SB_DECO, 71, indices, 5271);                  /* PerPrimitiveEXT */
        vars[nvars++] = positions;
        vars[nvars++] = indices;
        for (uint32_t i = 0; i < plan->nvattrs; i++) {
            vout[i] = axm_sb_var(b, 3, axm_sb_array(b, axm_sb_vec(b, plan->vattr[i].comp, plan->vattr[i].n), L->nv));
            AXM_SB(b, AXM_SB_DECO, 71, vout[i], 30, plan->vattr[i].location);
            vars[nvars++] = vout[i];
        }
        for (uint32_t i = 0; i < plan->npattrs; i++) {
            pout[i] = axm_sb_var(b, 3, axm_sb_array(b, axm_sb_vec(b, plan->pattr[i].comp, plan->pattr[i].n), L->np));
            AXM_SB(b, AXM_SB_DECO, 71, pout[i], 30, plan->pattr[i].location);
            AXM_SB(b, AXM_SB_DECO, 71, pout[i], 5271);
            vars[nvars++] = pout[i];
        }
    }

    /* the entry function around the kernel's */
    const uint32_t fn_type = AXM_SB_ONCE(b, 33, false, tv), wrap = b->next++;
    const uint32_t l_entry = b->next++, l_clear = b->next++, l_run = b->next++, l_copy = b->next++, l_end = b->next++;
    const uint32_t l_count = b->next++, l_counted = b->next++;
    const uint32_t scope = axm_sb_cu(b, 2), semantics = axm_sb_cu(b, 0x108);    /* Workgroup; AcquireRelease | WorkgroupMemory */
    const uint32_t counter_type = axm_sb_ptr(b, 7, tu);
    uint32_t counter[3], highest = 0;
    AXM_SB(b, AXM_SB_CODE, 54, tv, wrap, 0, fn_type);
    AXM_SB(b, AXM_SB_CODE, 248, l_entry);
    for (int i = 0; i < 3; i++) {
        counter[i] = b->next++;
        AXM_SB(b, AXM_SB_CODE, 59, counter_type, counter[i], 7);
    }
    highest = b->next++;
    AXM_SB(b, AXM_SB_CODE, 59, counter_type, highest, 7);
    const uint32_t first = AXM_SB_X(b, 170, tb, AXM_SB_X(b, 61, tu, local_index), zero);
    AXM_SB(b, AXM_SB_CODE, 247, l_run, 0);
    AXM_SB(b, AXM_SB_CODE, 250, first, l_clear, l_run);
    AXM_SB(b, AXM_SB_CODE, 248, l_clear);
#define AXM_MESH_WORD(index) AXM_SB_X(b, 65, block_ptr, block, zero, (index))
    if (object) {
        for (uint32_t i = 0; i < 3; i++)
            AXM_SB(b, AXM_SB_CODE, 62, AXM_MESH_WORD(axm_sb_cu(b, AXM_MESH_RECORD / 4 + i)), zero);
    } else {
        AXM_SB(b, AXM_SB_CODE, 62, AXM_MESH_WORD(zero), zero);
    }
    AXM_SB(b, AXM_SB_CODE, 249, l_run);
    AXM_SB(b, AXM_SB_CODE, 248, l_run);
    AXM_SB(b, AXM_SB_CODE, 224, scope, scope, semantics);          /* OpControlBarrier */
    AXM_SB_X(b, 57, tv, main_fn);                                   /* OpFunctionCall */
    AXM_SB(b, AXM_SB_CODE, 224, scope, scope, semantics);
    if (object) {
        uint32_t grid[3];

        for (uint32_t i = 0; i < 3; i++)
            grid[i] = AXM_SB_X(b, 61, tu, AXM_MESH_WORD(axm_sb_cu(b, AXM_MESH_RECORD / 4 + i)));
        if (payload)
            AXM_SB(b, AXM_SB_CODE, 5294, grid[0], grid[1], grid[2], payload);       /* OpEmitMeshTasksEXT: ends the function */
        else
            AXM_SB(b, AXM_SB_CODE, 5294, grid[0], grid[1], grid[2]);
        (void)l_copy;
        (void)l_end;
        (void)l_count;
        (void)l_counted;
    } else {
        struct axm_mesh_loop_ loop;
        const uint32_t np = axm_sb_cu(b, L->np), nv = axm_sb_cu(b, L->nv);

        /*
         * How many primitives the function said, and from their indices how many vertices: worked out by the first
         * thread, which leaves the two numbers in the block's second and third word (the lowering leaves them
         * free); then every thread says them, as Vulkan wants it said: by all, alike.
         */
        AXM_SB(b, AXM_SB_CODE, 247, l_counted, 0);
        AXM_SB(b, AXM_SB_CODE, 250, first, l_count, l_counted);
        AXM_SB(b, AXM_SB_CODE, 248, l_count);
        {
            const uint32_t said = AXM_SB_X(b, 61, tu, AXM_MESH_WORD(zero));
            const uint32_t fits = AXM_SB_X(b, 169, tu, AXM_SB_X(b, 176, tb, said, np), said, np);

            AXM_SB(b, AXM_SB_CODE, 62, highest, zero);
            axm_mesh_loop_(b, counter[0], AXM_SB_X(b, 132, tu, fits, axm_sb_cu(b, L->k)), &loop);
            {
                const uint32_t index = AXM_SB_X(b, 61, tu, AXM_MESH_WORD(AXM_SB_X(b, 128, tu, loop.i, axm_sb_cu(b, L->idx_off / 4))));
                const uint32_t have = AXM_SB_X(b, 61, tu, highest);

                AXM_SB(b, AXM_SB_CODE, 62, highest, AXM_SB_X(b, 169, tu, AXM_SB_X(b, 176, tb, have, index), index, have));
            }
            axm_mesh_loop_end_(b, &loop);
            const uint32_t beyond = AXM_SB_X(b, 128, tu, AXM_SB_X(b, 61, tu, highest), axm_sb_cu(b, 1));
            const uint32_t held = AXM_SB_X(b, 169, tu, AXM_SB_X(b, 176, tb, beyond, nv), beyond, nv);

            AXM_SB(b, AXM_SB_CODE, 62, AXM_MESH_WORD(axm_sb_cu(b, 1)), fits);
            AXM_SB(b, AXM_SB_CODE, 62, AXM_MESH_WORD(axm_sb_cu(b, 2)), AXM_SB_X(b, 169, tu, AXM_SB_X(b, 170, tb, fits, zero), zero, held));
        }
        AXM_SB(b, AXM_SB_CODE, 249, l_counted);
        AXM_SB(b, AXM_SB_CODE, 248, l_counted);
        AXM_SB(b, AXM_SB_CODE, 224, scope, scope, semantics);
        const uint32_t count = AXM_SB_X(b, 61, tu, AXM_MESH_WORD(axm_sb_cu(b, 1)));
        const uint32_t vertices = AXM_SB_X(b, 61, tu, AXM_MESH_WORD(axm_sb_cu(b, 2)));
        AXM_SB(b, AXM_SB_CODE, 5295, vertices, count);              /* OpSetMeshOutputsEXT */
        /* and the first thread copies the block out */
        AXM_SB(b, AXM_SB_CODE, 247, l_end, 0);
        AXM_SB(b, AXM_SB_CODE, 250, first, l_copy, l_end);
        AXM_SB(b, AXM_SB_CODE, 248, l_copy);

        axm_mesh_loop_(b, counter[1], vertices, &loop);
        {
            /* the vertex's words: after the block's 16 bytes, vs bytes each; the position, then 16 bytes a value */
            const uint32_t at = AXM_SB_X(b, 128, tu, AXM_SB_X(b, 132, tu, loop.i, axm_sb_cu(b, L->vs / 4)), axm_sb_cu(b, 4));
            const uint32_t position = axm_mesh_value_(b, block, block_ptr, at, AXM_TESS_FLOAT, 4);

            AXM_SB(b, AXM_SB_CODE, 62, AXM_SB_X(b, 65, axm_sb_ptr(b, 3, v4), positions, loop.i, axm_sb_ci(b, 0)), position);
            for (uint32_t i = 0; i < plan->nvattrs; i++) {
                const uint32_t type = axm_sb_vec(b, plan->vattr[i].comp, plan->vattr[i].n);
                const uint32_t value = axm_mesh_value_(b, block, block_ptr, AXM_SB_X(b, 128, tu, at, axm_sb_cu(b, 4 * (1 + i))),
                                                       plan->vattr[i].comp, plan->vattr[i].n);

                AXM_SB(b, AXM_SB_CODE, 62, AXM_SB_X(b, 65, axm_sb_ptr(b, 3, type), vout[i], loop.i), value);
            }
        }
        axm_mesh_loop_end_(b, &loop);

        axm_mesh_loop_(b, counter[2], count, &loop);
        {
            const uint32_t at = AXM_SB_X(b, 128, tu, AXM_SB_X(b, 132, tu, loop.i, axm_sb_cu(b, L->k)), axm_sb_cu(b, L->idx_off / 4));
            const uint32_t last = AXM_SB_X(b, 130, tu, vertices, axm_sb_cu(b, 1));
            uint32_t corner[3];

            /* (an index beyond the vertices there are names the last of them: the card is never handed one that names nothing) */
            for (uint32_t j = 0; j < L->k; j++) {
                const uint32_t index = AXM_SB_X(b, 61, tu, AXM_MESH_WORD(AXM_SB_X(b, 128, tu, at, axm_sb_cu(b, j))));

                corner[j] = AXM_SB_X(b, 169, tu, AXM_SB_X(b, 176, tb, index, vertices), index, last);
            }
            const uint32_t primitive = L->k == 1 ? corner[0] : axm_sb_x(b, 80, index_type, corner, L->k);
            AXM_SB(b, AXM_SB_CODE, 62, AXM_SB_X(b, 65, axm_sb_ptr(b, 3, index_type), indices, loop.i), primitive);
            const uint32_t data = AXM_SB_X(b, 128, tu, AXM_SB_X(b, 132, tu, loop.i, axm_sb_cu(b, L->ps / 4)), axm_sb_cu(b, 4 + L->nv * (L->vs / 4)));
            for (uint32_t i = 0; i < plan->npattrs; i++) {
                const uint32_t type = axm_sb_vec(b, plan->pattr[i].comp, plan->pattr[i].n);
                const uint32_t value = axm_mesh_value_(b, block, block_ptr, AXM_SB_X(b, 128, tu, data, axm_sb_cu(b, 4 * i)),
                                                       plan->pattr[i].comp, plan->pattr[i].n);

                AXM_SB(b, AXM_SB_CODE, 62, AXM_SB_X(b, 65, axm_sb_ptr(b, 3, type), pout[i], loop.i), value);
            }
        }
        axm_mesh_loop_end_(b, &loop);
        AXM_SB(b, AXM_SB_CODE, 249, l_end);
        AXM_SB(b, AXM_SB_CODE, 248, l_end);
        axm_sb_put(b, AXM_SB_CODE, 253, NULL, 0);
    }
#undef AXM_MESH_WORD
    axm_sb_put(b, AXM_SB_CODE, 56, NULL, 0);
    if (b->bad) {
        axm_tess_fail_(err, errlen, "no memory, or a mesh of more than this driver's stage holds");
        goto fail;
    }

    /* the module again, with the new parts in their places */
    const size_t cap = words + b->n[AXM_SB_DECO] + b->n[AXM_SB_TYPES] + b->n[AXM_SB_CODE] + nvars + 64;
    if (!(out = malloc(cap * sizeof(uint32_t)))) {
        axm_tess_fail_(err, errlen, "no memory");
        goto fail;
    }
    memcpy(out, w, 5 * sizeof(uint32_t));
    n = 5;
    bool caps = false, deco = false, types = false;
    for (size_t at = 5; at < words;) {
        const uint32_t op = w[at] & 0xffff, len = w[at] >> 16;
        const uint32_t *o = w + at;

        at += len;
        if (!caps && op != 17) {
            /* OpCapability MeshShadingEXT, OpExtension "SPV_EXT_mesh_shader" */
            static const uint32_t use[] = { (2u << 16) | 17, 5283, (6u << 16) | 10, 0x5f565053, 0x5f545845, 0x6873656d, 0x6168735f, 0x00726564 };

            memcpy(out + n, use, sizeof(use));
            n += sizeof(use) / sizeof(use[0]);
            caps = true;
        }
        /* (what comes before the annotations: capabilities, extensions, imports, the memory model, entry points,
         * execution modes, and the instructions that name things) */
        const bool early = op == 17 || op == 10 || op == 11 || op == 14 || op == 15 || op == 16 || (op >= 2 && op <= 8) || op == 330 || op == 331;
        if (!deco && !early) {
            memcpy(out + n, b->w[AXM_SB_DECO], b->n[AXM_SB_DECO] * sizeof(uint32_t));
            n += b->n[AXM_SB_DECO];
            deco = true;
        }
        if (!types && op == 54) {
            memcpy(out + n, b->w[AXM_SB_TYPES], b->n[AXM_SB_TYPES] * sizeof(uint32_t));
            n += b->n[AXM_SB_TYPES];
            types = true;
        }
        if (op == 15 && len >= 3 && o[1] == 5 && o[2] == main_fn) {
            /* the entry point: the new function, as the stage; what it names without the two buffers, with the new variables */
            uint32_t name_words = 1;
            const size_t start = n;

            while (3 + name_words < len && (o[2 + name_words] >> 24) != 0)
                name_words++;
            out[n++] = 0;
            out[n++] = object ? 5364 : 5365;
            out[n++] = wrap;
            memcpy(out + n, o + 3, name_words * sizeof(uint32_t));
            n += name_words;
            for (uint32_t i = 3 + name_words; i < len; i++)
                if (o[i] != var_block && o[i] != var_payload)
                    out[n++] = o[i];
            memcpy(out + n, vars, nvars * sizeof(uint32_t));
            n += nvars;
            out[start] = ((uint32_t)(n - start) << 16) | 15;
            if (!object) {
                out[n++] = (4u << 16) | 16; out[n++] = wrap; out[n++] = 26; out[n++] = L->nv;         /* OutputVertices */
                out[n++] = (4u << 16) | 16; out[n++] = wrap; out[n++] = 5270; out[n++] = L->np;       /* OutputPrimitivesEXT */
                out[n++] = (3u << 16) | 16; out[n++] = wrap; out[n++] = L->k == 3 ? 5298 : L->k == 2 ? 5269 : 27;
            }
            continue;
        }
        if ((op == 5 || op == 71 || op == 72) && len >= 2 && (o[1] == var_block || (var_payload && o[1] == var_payload)))
            continue;
        if (op == 59 && len >= 4 && (o[2] == var_block || (var_payload && o[2] == var_payload)))
            continue;
        memcpy(out + n, o, len * sizeof(uint32_t));
        if (op == 72 && len == 5 && push_struct && o[1] == push_struct && o[3] == 35) {
            out[n + 4] = o[4] + push_offset;
        } else if ((op == 16 || op == 331) && len >= 3 && o[1] == main_fn) {
            out[n + 1] = wrap;
        } else if ((op == 65 || op == 66) && len >= 5 && (o[3] == var_block || (var_payload && o[3] == var_payload))) {
            /* a word of one of the two buffers: of the group's memory, or of the payload */
            if (o[1] >= bound || !(flags[o[1]] & 4)) {
                axm_tess_fail_(err, errlen, "the kernel reaches into the mesh's memory in a way this driver's stage does not follow");
                goto fail;
            }
            out[n] = (len << 16) | 65;
            out[n + 1] = o[3] == var_block ? block_ptr : payload_ptr;
            out[n + 3] = o[3] == var_block ? block : payload;
        } else if (op != 15 && op != 5 && op != 71 && op != 72) {
            /* (nothing else may name them: a buffer handed to a function, measured, or read whole) */
            for (uint32_t i = 1; i < len; i++)
                if ((op == 57 || op == 61 || op == 62 || op == 67 || op == 68 || op == 70 || op == 83) && i >= 1 &&
                    (o[i] == var_block || (var_payload && o[i] == var_payload))) {
                    axm_tess_fail_(err, errlen, "the kernel uses the mesh's memory in a way this driver's stage does not follow");
                    goto fail;
                }
        }
        n += len;
    }
    if (!caps || !deco || !types) {
        axm_tess_fail_(err, errlen, "the kernel's module has no function");
        goto fail;
    }
    memcpy(out + n, b->w[AXM_SB_CODE], b->n[AXM_SB_CODE] * sizeof(uint32_t));
    n += b->n[AXM_SB_CODE];
    out[3] = b->next;
    *out_bytes = n * sizeof(uint32_t);
    for (int s = 0; s < AXM_SB_SECTIONS; s++)
        free(b->w[s]);
    free(binding);
    free(flags);
    return out;
fail:
    for (int s = 0; s < AXM_SB_SECTIONS; s++)
        free(b->w[s]);
    free(binding);
    free(flags);
    free(out);
    return NULL;
}

/*
 * A fragment function's module for a mesh pipeline: its inputs at the locations of `per_primitive` (a bit each) are
 * marked as what a primitive has, as the mesh stage marks its outputs. For the caller to free(); NULL if the module
 * does not parse or memory ran out.
 */
static inline uint32_t *axm_mesh_fragment(const uint32_t *w, size_t bytes, uint32_t per_primitive, size_t *out_bytes)
{
    const size_t words = bytes / 4;
    uint32_t *out;
    size_t n = 5;

    if (bytes < 20 || (bytes & 3) || w[0] != 0x07230203u || w[3] == 0 || w[3] > (1u << 20) || !(out = malloc((words + 8 + 3 * 32) * sizeof(uint32_t))))
        return NULL;
    const uint32_t bound = w[3];
    uint8_t *input = calloc(bound, 1);
    uint32_t marked = 0;
    bool caps = false;

    if (!input) {
        free(out);
        return NULL;
    }
    for (size_t at = 5; at < words;) {
        const uint32_t op = w[at] & 0xffff, len = w[at] >> 16;

        if (!len || at + len > words) {
            free(out);
            free(input);
            return NULL;
        }
        if (op == 59 && len >= 4 && w[at + 2] < bound && w[at + 3] == 1)
            input[w[at + 2]] = 1;
        at += len;
    }
    memcpy(out, w, 5 * sizeof(uint32_t));
    for (size_t at = 5; at < words;) {
        const uint32_t op = w[at] & 0xffff, len = w[at] >> 16;

        if (!caps && op != 17) {
            static const uint32_t use[] = { (2u << 16) | 17, 5283, (6u << 16) | 10, 0x5f565053, 0x5f545845, 0x6873656d, 0x6168735f, 0x00726564 };

            if (per_primitive) {
                memcpy(out + n, use, sizeof(use));
                n += sizeof(use) / sizeof(use[0]);
            }
            caps = true;
        }
        memcpy(out + n, w + at, len * sizeof(uint32_t));
        n += len;
        if (op == 71 && len == 4 && w[at + 2] == 30 && w[at + 3] < 32 && (per_primitive & (1u << w[at + 3])) && w[at + 1] < bound &&
            input[w[at + 1]] && !(marked & (1u << w[at + 3]))) {
            out[n++] = (3u << 16) | 71;
            out[n++] = w[at + 1];
            out[n++] = 5271;
            marked |= 1u << w[at + 3];
        }
        at += len;
    }
    free(input);
    *out_bytes = n * sizeof(uint32_t);
    return out;
}

#endif
