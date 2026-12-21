// SPDX-License-Identifier: MIT
/*
 * Logical ring context (LRC): everything the hardware needs to run one context on an engine, in one buffer:
 *   - the ring, a circular buffer of commands the engine executes from head to tail;
 *   - the per-process hardware status page (the driver keeps its sequence numbers in its free part);
 *   - the context image: the engine's registers as a list of "load register" commands, which the hardware
 *     executes to restore the context and rewrites to save it.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_lrc.c: xe_gt_lrc_size, set_offsets, dg2_rcs_offsets,
 * gen12_xcs_offsets, dg2_xcs_offsets, reg_offsets,
 * set_context_control, lrc_ring_mi_mode, reset_stop_ring, lrc_reg_size, xe_lrc_skip_size, the offset helpers,
 * xe_lrc_read_ctx_reg, xe_lrc_write_ctx_reg, empty_lrc_data, xe_lrc_set_ppgtt, xe_lrc_init, xe_lrc_set_ring_tail,
 * xe_lrc_write_ring, xe_lrc_descriptor, xe_lrc_seqno, xe_lrc_start_seqno, xe_hpg_svg_state,
 * xe_lrc_emit_hwe_state_instructions. Copyright (c) 2021 Intel Corporation.
 *
 * Differences from Linux: the buffer is system memory mapped in the global GTT (Linux puts it in video memory on
 * a discrete card; both work through the GTT). Until the class's default image has been recorded
 * (xe_gt_record_default_lrcs, level 6) a context starts from the "empty" image, the one Linux uses for the first
 * context on each engine class: only the register offsets are filled in and the hardware is told not to restore
 * the engine state, so the context starts from whatever state the engine is in. Afterwards a context starts from
 * a copy of the default image, and the engine restores its state from that. The layouts here are the
 * render engine's, the copy engine's (which on a DG2 is gen12_xcs_offsets in Linux) and the video engines' (the DG2
 * list, dg2_xcs_offsets, which Linux also gives the compute engines; nothing sets those up here).
 */
#include <string.h>

#include "xe_core.h"
#include "regs/xe_engine_regs.h"
#include "instructions/xe_mi_commands.h"
#include "instructions/xe_gfxpipe_commands.h"

#define LRC_VALID                   BIT_ULL(0)
#define LRC_PRIVILEGE               BIT_ULL(8)
#define LRC_ADDRESSING_MODE         GENMASK_ULL(4, 3)
#define LRC_LEGACY_64B_CONTEXT      3

#define XE_FENCE_INITIAL_SEQNO      1

_Static_assert(RING_CTL_SIZE(SZ_16K) == SZ_16K - SZ_4K, "RING_CTL_SIZE counts in 4 KiB pages");

size_t xe_gt_lrc_size(enum xe_engine_class class)
{
    switch (class) {
    case XE_ENGINE_CLASS_RENDER:
    case XE_ENGINE_CLASS_COMPUTE:
        return 14 * SZ_4K;      /* graphics versions before 20 */
    default:
        return 2 * SZ_4K;
    }
}

static size_t lrc_reg_size(void)
{
    return 96 * sizeof(u32);    /* graphics 12.50 and later */
}

/* What comes before the engine state in a context image: the status page and the ring-context registers. */
size_t xe_lrc_skip_size(void)
{
    return LRC_PPHWSP_SIZE + lrc_reg_size();
}

/*
 * The per-platform tables are byte-encoded. A byte with bit 7 set skips that many dwords. Otherwise it starts a
 * "load register immediate" command: bits 5:0 are the number of registers and bit 6 asks for the forced-posted
 * flag; the registers' offsets from the engine's base follow, 7 bits per byte, more significant first, bit 7
 * meaning another byte follows. Only the commands and offsets are written; the values are not.
 */
#define NOP(x)      (BIT(7) | (x))
#define LRI(count, flags) ((flags) << 6 | (count) | BUILD_BUG_ON_ZERO(count >= BIT(6)))
#define POSTED      BIT(0)
#define REG(x)      (((x) >> 2) | BUILD_BUG_ON_ZERO(x >= 0x200))
#define REG16(x) \
    (((x) >> 9) | BIT(7) | BUILD_BUG_ON_ZERO(x >= 0x10000)), \
    (((x) >> 2) & 0x7f)

static void set_offsets(u32 *regs, const u8 *data, u32 base)
{
    while (*data) {
        u8 count, flags;

        if (*data & BIT(7)) { /* skip */
            count = *data++ & ~BIT(7);
            regs += count;
            continue;
        }

        count = *data & 0x3f;
        flags = *data >> 6;
        data++;

        *regs = MI_LOAD_REGISTER_IMM | MI_LRI_NUM_REGS(count);
        if (flags & POSTED)
            *regs |= MI_LRI_FORCE_POSTED;
        *regs |= MI_LRI_LRM_CS_MMIO;
        regs++;

        do {
            u32 offset = 0;
            u8 v;

            do {
                v = *data++;
                offset <<= 7;
                offset |= v & ~BIT(7);
            } while (v & BIT(7));

            regs[0] = base + (offset << 2);
            regs += 2;
        } while (--count);
    }

    *regs = MI_BATCH_BUFFER_END | BIT(0);
}

static const u8 dg2_xcs_offsets[] = {
    NOP(1),
    LRI(15, POSTED),
    REG16(0x244),
    REG(0x034),
    REG(0x030),
    REG(0x038),
    REG(0x03c),
    REG(0x168),
    REG(0x140),
    REG(0x110),
    REG(0x1c0),
    REG(0x1c4),
    REG(0x1c8),
    REG(0x180),
    REG16(0x2b4),
    REG(0x120),
    REG(0x124),

    NOP(1),
    LRI(9, POSTED),
    REG16(0x3a8),
    REG16(0x28c),
    REG16(0x288),
    REG16(0x284),
    REG16(0x280),
    REG16(0x27c),
    REG16(0x278),
    REG16(0x274),
    REG16(0x270),

    0
};

static const u8 dg2_rcs_offsets[] = {
    NOP(1),
    LRI(15, POSTED),
    REG16(0x244),
    REG(0x034),
    REG(0x030),
    REG(0x038),
    REG(0x03c),
    REG(0x168),
    REG(0x140),
    REG(0x110),
    REG(0x1c0),
    REG(0x1c4),
    REG(0x1c8),
    REG(0x180),
    REG16(0x2b4),
    REG(0x120),
    REG(0x124),

    NOP(1),
    LRI(9, POSTED),
    REG16(0x3a8),
    REG16(0x28c),
    REG16(0x288),
    REG16(0x284),
    REG16(0x280),
    REG16(0x27c),
    REG16(0x278),
    REG16(0x274),
    REG16(0x270),

    LRI(3, POSTED),
    REG(0x1b0),
    REG16(0x5a8),
    REG16(0x5ac),

    NOP(6),
    LRI(1, 0),
    REG(0x0c8),

    0
};

static const u8 gen12_xcs_offsets[] = {
    NOP(1),
    LRI(13, POSTED),
    REG16(0x244),
    REG(0x034),
    REG(0x030),
    REG(0x038),
    REG(0x03c),
    REG(0x168),
    REG(0x140),
    REG(0x110),
    REG(0x1c0),
    REG(0x1c4),
    REG(0x1c8),
    REG(0x180),
    REG16(0x2b4),

    NOP(5),
    LRI(9, POSTED),
    REG16(0x3a8),
    REG16(0x28c),
    REG16(0x288),
    REG16(0x284),
    REG16(0x280),
    REG16(0x27c),
    REG16(0x278),
    REG16(0x274),
    REG16(0x270),

    0
};

#undef REG16
#undef REG
#undef LRI
#undef NOP

static const u8 *reg_offsets(enum xe_engine_class class)
{
    switch (class) {
    case XE_ENGINE_CLASS_RENDER:
        return dg2_rcs_offsets;         /* graphics 12.55 to 12.69 */
    case XE_ENGINE_CLASS_COMPUTE:
        return dg2_xcs_offsets;         /* graphics 12.55 and later, before 20 */
    case XE_ENGINE_CLASS_COPY:
        return gen12_xcs_offsets;       /* every graphics version before 20 */
    case XE_ENGINE_CLASS_VIDEO_DECODE:
    case XE_ENGINE_CLASS_VIDEO_ENHANCE:
        return dg2_xcs_offsets;         /* graphics 12.55 and later, before 20 */
    default:
        return NULL;
    }
}

static void set_context_control(u32 *regs)
{
    regs[CTX_CONTEXT_CONTROL] = _MASKED_BIT_ENABLE(CTX_CTRL_INHIBIT_SYN_CTX_SWITCH |
                                                   CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT);
}

static int lrc_ring_mi_mode(void)
{
    return 0x70;                /* graphics 12.50 and later */
}

static void reset_stop_ring(u32 *regs)
{
    const int x = lrc_ring_mi_mode();

    regs[x + 1] &= ~STOP_RING;
    regs[x + 1] |= STOP_RING << 16;
}

static u32 *lrc_regs(const struct xe_lrc *lrc)
{
    return (u32 *)((u8 *)lrc->bo.cpu + xe_lrc_regs_offset(lrc));
}

static u32 *lrc_pphwsp(const struct xe_lrc *lrc)
{
    return (u32 *)((u8 *)lrc->bo.cpu + xe_lrc_pphwsp_offset(lrc));
}

u32 xe_lrc_read_ctx_reg(const struct xe_lrc *lrc, int reg_nr)
{
    return lrc_regs(lrc)[reg_nr];
}

void xe_lrc_write_ctx_reg(struct xe_lrc *lrc, int reg_nr, u32 val)
{
    lrc_regs(lrc)[reg_nr] = val;
}

/* empty_lrc_data: the first page stays zero (status page); the image gets its offsets and the control bits. */
static void empty_lrc_data(struct xe_lrc *lrc, const struct xe_hw_engine *hwe)
{
    u32 *regs = lrc_regs(lrc);

    set_offsets(regs, reg_offsets(hwe->class), hwe->mmio_base);
    set_context_control(regs);
    reset_stop_ring(regs);
}

static void xe_lrc_set_ppgtt(struct xe_lrc *lrc, const struct xe_vm *vm)
{
    const u64 desc = xe_vm_pdp4_descriptor(vm);

    xe_lrc_write_ctx_reg(lrc, CTX_PDP0_UDW, upper_32_bits(desc));
    xe_lrc_write_ctx_reg(lrc, CTX_PDP0_LDW, lower_32_bits(desc));
}

/* vm NULL: the context addresses the global GTT instead of page tables of its own. */
int xe_lrc_init(struct xe_device *xe, struct xe_lrc *lrc, const struct xe_hw_engine *hwe, const struct xe_vm *vm,
                u32 ring_size)
{
    const u32 arb_enable = MI_ARB_ON_OFF | MI_ARB_ENABLE;
    int ret;

    memset(lrc, 0, sizeof(*lrc));
    if (!reg_offsets(hwe->class) || !ring_size || (ring_size & (ring_size - 1)) || ring_size < SZ_4K)
        return -XE_EINVAL;

    lrc->size = ring_size + (u32)xe_gt_lrc_size(hwe->class);
    ret = xe_ggtt_buf_alloc(xe, lrc->size, &lrc->bo, &lrc->ggtt);
    if (ret)
        return ret;
    lrc->ring.size = ring_size;
    lrc->ring.tail = 0;
    lrc->next_seqno = XE_FENCE_INITIAL_SEQNO;

    if (xe->gt.default_lrc[hwe->class] && !xe->opt.client_empty_lrc) {
        /* the status page stays zero; the context registers and the engine state are the recorded ones */
        memcpy((u8 *)lrc_pphwsp(lrc) + LRC_PPHWSP_SIZE, (const u8 *)xe->gt.default_lrc[hwe->class] + LRC_PPHWSP_SIZE,
               xe_gt_lrc_size(hwe->class) - LRC_PPHWSP_SIZE);
        lrc->from_default = true;
        /*
         * Linux leaves the context control as the hardware saved it. Should the saved value still say "do not
         * restore", the new context is told to restore, the way i915 writes it (init_ctx_control).
         */
        if (lrc_regs(lrc)[CTX_CONTEXT_CONTROL] & CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT)
            lrc_regs(lrc)[CTX_CONTEXT_CONTROL] = _MASKED_BIT_ENABLE(CTX_CTRL_INHIBIT_SYN_CTX_SWITCH) |
                                                  _MASKED_BIT_DISABLE(CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT);
    } else {
        empty_lrc_data(lrc, hwe);
    }
    if (vm)
        xe_lrc_set_ppgtt(lrc, vm);

    xe_lrc_write_ctx_reg(lrc, CTX_RING_START, xe_lrc_ring_ggtt_addr(lrc));
    xe_lrc_write_ctx_reg(lrc, CTX_RING_HEAD, 0);
    xe_lrc_write_ctx_reg(lrc, CTX_RING_TAIL, lrc->ring.tail);
    xe_lrc_write_ctx_reg(lrc, CTX_RING_CTL, RING_CTL_SIZE(lrc->ring.size) | RING_VALID);
    xe_lrc_write_ctx_reg(lrc, CTX_TIMESTAMP, 0);

    lrc->desc = LRC_VALID;
    lrc->desc |= FIELD_PREP(LRC_ADDRESSING_MODE, LRC_LEGACY_64B_CONTEXT);
    /* Named after privileged batches, but what it selects is the context's own page tables. */
    if (vm)
        lrc->desc |= LRC_PRIVILEGE;
    /* (the engine class and instance are in the descriptor only before graphics 12.50) */

    xe_lrc_write_ring(lrc, &arb_enable, sizeof(arb_enable));

    lrc_pphwsp(lrc)[LRC_SEQNO_PPHWSP_OFFSET / sizeof(u32)] = lrc->next_seqno - 1;
    lrc_pphwsp(lrc)[LRC_START_SEQNO_PPHWSP_OFFSET / sizeof(u32)] = lrc->next_seqno - 1;
    return 0;
}

void xe_lrc_finish(struct xe_device *xe, struct xe_lrc *lrc)
{
    xe_ggtt_buf_free(xe, &lrc->bo, &lrc->ggtt);
}

/* The tail the hardware loads when it restores the context: where the commands written so far end. */
void xe_lrc_set_ring_tail(struct xe_lrc *lrc, u32 tail)
{
    xe_lrc_write_ctx_reg(lrc, CTX_RING_TAIL, tail);
}

static void __xe_lrc_write_ring(struct xe_lrc *lrc, const void *data, size_t size)
{
    memcpy((u8 *)lrc->bo.cpu + lrc->ring.tail, data, size);
    lrc->ring.tail = (lrc->ring.tail + (u32)size) & (lrc->ring.size - 1);
}

/* Appends whole dwords to the ring, wrapping, and pads to the 8 bytes the tail register counts in. */
void xe_lrc_write_ring(struct xe_lrc *lrc, const void *data, size_t size)
{
    const size_t aligned_size = ALIGN(size, (size_t)8);
    const u32 rhs = lrc->ring.size - lrc->ring.tail;

    if (size > rhs) {
        __xe_lrc_write_ring(lrc, data, rhs);
        __xe_lrc_write_ring(lrc, (const u8 *)data + rhs, size - rhs);
    } else {
        __xe_lrc_write_ring(lrc, data, size);
    }

    if (aligned_size > size) {
        const u32 noop = MI_NOOP;

        __xe_lrc_write_ring(lrc, &noop, sizeof(noop));
    }
}

u64 xe_lrc_descriptor(const struct xe_lrc *lrc)
{
    return lrc->desc | xe_lrc_ggtt_addr(lrc);
}

/* The context image with its status page in front: what a default image is a copy of. */
const void *xe_lrc_image(const struct xe_lrc *lrc)
{
    return lrc_pphwsp(lrc);
}

/* Written by the context's commands: the job that last finished, and the one that last started. */
u32 xe_lrc_seqno(const struct xe_lrc *lrc)
{
    return ((const volatile u32 *)lrc_pphwsp(lrc))[LRC_SEQNO_PPHWSP_OFFSET / sizeof(u32)];
}

u32 xe_lrc_start_seqno(const struct xe_lrc *lrc)
{
    return ((const volatile u32 *)lrc_pphwsp(lrc))[LRC_START_SEQNO_PPHWSP_OFFSET / sizeof(u32)];
}

/* --- state that is not a register (level 8) ------------------------------------------------------------------ */

struct instr_state {
    u32 instr;
    u16 num_dw;
};

/* The render engine's "SVG" state on a DG2: geometry, tessellation, mesh, clip, rasteriser set-up. */
static const struct instr_state xe_hpg_svg_state[] = {
    { .instr = CMD_3DSTATE_CONSTANT_VS, .num_dw = 11 },
    { .instr = CMD_3DSTATE_CONSTANT_HS, .num_dw = 11 },
    { .instr = CMD_3DSTATE_CONSTANT_DS, .num_dw = 11 },
    { .instr = CMD_3DSTATE_CONSTANT_GS, .num_dw = 11 },
    { .instr = CMD_3DSTATE_VERTEX_ELEMENTS, .num_dw = 69 },
    { .instr = CMD_3DSTATE_VF_COMPONENT_PACKING, .num_dw = 5 },
    { .instr = CMD_3DSTATE_VF_SGVS, .num_dw = 2 },
    { .instr = CMD_3DSTATE_VF_SGVS_2, .num_dw = 3 },
    { .instr = CMD_3DSTATE_VS, .num_dw = 9 },
    { .instr = CMD_3DSTATE_BINDING_TABLE_POINTERS_VS, .num_dw = 2 },
    { .instr = CMD_3DSTATE_SAMPLER_STATE_POINTERS_VS, .num_dw = 2 },
    { .instr = CMD_3DSTATE_URB_ALLOC_VS, .num_dw = 3 },
    { .instr = CMD_3DSTATE_STREAMOUT, .num_dw = 5 },
    { .instr = CMD_3DSTATE_SO_BUFFER_INDEX_0, .num_dw = 8 },
    { .instr = CMD_3DSTATE_SO_BUFFER_INDEX_1, .num_dw = 8 },
    { .instr = CMD_3DSTATE_SO_BUFFER_INDEX_2, .num_dw = 8 },
    { .instr = CMD_3DSTATE_SO_BUFFER_INDEX_3, .num_dw = 8 },
    { .instr = CMD_3DSTATE_CLIP, .num_dw = 4 },
    { .instr = CMD_3DSTATE_PRIMITIVE_REPLICATION, .num_dw = 6 },
    { .instr = CMD_3DSTATE_CLIP_MESH, .num_dw = 2 },
    { .instr = CMD_3DSTATE_SF, .num_dw = 4 },
    { .instr = CMD_3DSTATE_SCISSOR_STATE_POINTERS, .num_dw = 2 },
    { .instr = CMD_3DSTATE_VIEWPORT_STATE_POINTERS_SF_CLIP, .num_dw = 2 },
    { .instr = CMD_3DSTATE_RASTER, .num_dw = 5 },
    { .instr = CMD_3DSTATE_TBIMR_TILE_PASS_INFO, .num_dw = 4 },
    { .instr = CMD_3DSTATE_WM_HZ_OP, .num_dw = 6 },
    { .instr = CMD_3DSTATE_MULTISAMPLE, .num_dw = 2 },
    { .instr = CMD_3DSTATE_HS, .num_dw = 9 },
    { .instr = CMD_3DSTATE_BINDING_TABLE_POINTERS_HS, .num_dw = 2 },
    { .instr = CMD_3DSTATE_SAMPLER_STATE_POINTERS_HS, .num_dw = 2 },
    { .instr = CMD_3DSTATE_URB_ALLOC_HS, .num_dw = 3 },
    { .instr = CMD_3DSTATE_TASK_CONTROL, .num_dw = 3 },
    { .instr = CMD_3DSTATE_TASK_SHADER, .num_dw = 7 },
    { .instr = CMD_3DSTATE_TASK_SHADER_DATA, .num_dw = 10 },
    { .instr = CMD_3DSTATE_URB_ALLOC_TASK, .num_dw = 3 },
    { .instr = CMD_3DSTATE_TE, .num_dw = 5 },
    { .instr = CMD_3DSTATE_TASK_REDISTRIB, .num_dw = 2 },
    { .instr = CMD_3DSTATE_DS, .num_dw = 11 },
    { .instr = CMD_3DSTATE_BINDING_TABLE_POINTERS_DS, .num_dw = 2 },
    { .instr = CMD_3DSTATE_SAMPLER_STATE_POINTERS_DS, .num_dw = 2 },
    { .instr = CMD_3DSTATE_URB_ALLOC_DS, .num_dw = 3 },
    { .instr = CMD_3DSTATE_GS, .num_dw = 10 },
    { .instr = CMD_3DSTATE_BINDING_TABLE_POINTERS_GS, .num_dw = 2 },
    { .instr = CMD_3DSTATE_SAMPLER_STATE_POINTERS_GS, .num_dw = 2 },
    { .instr = CMD_3DSTATE_URB_ALLOC_GS, .num_dw = 3 },
    { .instr = CMD_3DSTATE_MESH_CONTROL, .num_dw = 3 },
    { .instr = CMD_3DSTATE_MESH_SHADER_DATA, .num_dw = 10 },
    { .instr = CMD_3DSTATE_URB_ALLOC_MESH, .num_dw = 3 },
    { .instr = CMD_3DSTATE_MESH_SHADER, .num_dw = 8 },
    { .instr = CMD_3DSTATE_DRAWING_RECTANGLE, .num_dw = 4 },
};

/* An instruction's first dword as it is emitted: the opcode, and for all but the one-dword kind its length. */
static u32 instr_header(const struct instr_state *state)
{
    const bool is_single_dw = (state->instr & GFXPIPE_PIPELINE) == PIPELINE_SINGLE_DW;

    return is_single_dw ? state->instr : state->instr | (u32)(state->num_dw - 2);
}

/*
 * xe_lrc_emit_hwe_state_instructions: the state instructions an engine's default context image must hold, each
 * with nothing but its header (every setting zero), written at cs, which the caller has zeroed. Returns how many
 * dwords they take.
 *
 * Wa_14019789679: if the driver does not emit the SVG instructions while it sets up the default image, the
 * context switch writes zeroes (no-ops) into the image where the instruction headers belong. Contexts start as a
 * copy of that image, and one that does not set some SVG state itself would then, when it is restored, inherit
 * whatever the context before it had programmed, since nothing in its image resets that state. The workaround
 * asks for 3DSTATE_MESH_CONTROL only (inherited, it can hang the GPU); like Linux, all of it is emitted, so that
 * none of it leaks from one context to the next.
 */
u32 xe_lrc_emit_hwe_state_instructions(const struct xe_device *xe, const struct xe_hw_engine *hwe, u32 *cs)
{
    const struct instr_state *state_table = NULL;
    unsigned int state_table_size = 0, i;
    u32 len = 0;

    if (XE_WA(xe, 14019789679) && hwe->class == XE_ENGINE_CLASS_RENDER) {
        state_table = xe_hpg_svg_state;
        state_table_size = ARRAY_SIZE(xe_hpg_svg_state);
    }

    if (!state_table)
        return 0;       /* no state that is not a register for this engine */

    for (i = 0; i < state_table_size; i++) {
        if (cs)
            cs[len] = instr_header(&state_table[i]);
        len += state_table[i].num_dw;
    }
    return len;
}

/*
 * How many of those instructions an image holds: for each, whether its header is anywhere in the image's engine
 * state. *total is how many there are to find. This driver's own, for level 8's self-test.
 */
u32 xe_lrc_count_state_instructions(const void *image, size_t size, u32 *total)
{
    const u32 *dw = image;
    const size_t first = xe_lrc_skip_size() / sizeof(u32), ndw = size / sizeof(u32);
    unsigned int i;
    u32 found = 0;
    size_t k;

    if (total)
        *total = ARRAY_SIZE(xe_hpg_svg_state);
    if (!image)
        return 0;
    for (i = 0; i < ARRAY_SIZE(xe_hpg_svg_state); i++) {
        const u32 header = instr_header(&xe_hpg_svg_state[i]);

        for (k = first; k < ndw; k++) {
            if (dw[k] == header) {
                found++;
                break;
            }
        }
    }
    return found;
}

/*
 * Looks for a register in an image: the image keeps the context's registers as "load register" commands, each
 * followed by pairs of register and value. True, and the value, if one of those pairs names the register. The
 * image's own layout beyond its first 96 dwords is the hardware's; nothing else is assumed about it.
 */
bool xe_lrc_image_find_reg(const void *image, size_t size, u32 reg, u32 *value)
{
    const u32 *dw = image;
    const size_t ndw = size / sizeof(u32);
    size_t k = LRC_PPHWSP_SIZE / sizeof(u32);

    if (!image)
        return false;
    while (k < ndw) {
        u32 count, n;

        if ((dw[k] & 0xff800000u) != MI_LOAD_REGISTER_IMM) {
            k++;
            continue;
        }
        count = ((dw[k] & 0xff) + 1) / 2;
        if (!count || count > 64 || k + 1 + 2 * (size_t)count > ndw) {
            k++;
            continue;
        }
        for (n = 0; n < count; n++) {
            if (dw[k + 1 + 2 * n] == reg) {
                if (value)
                    *value = dw[k + 2 + 2 * n];
                return true;
            }
        }
        k += 1 + 2 * (size_t)count;
    }
    return false;
}
