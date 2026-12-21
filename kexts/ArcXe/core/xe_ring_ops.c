// SPDX-License-Identifier: MIT
/*
 * What goes into a context's ring to run one batch. On the render engine: flush and invalidate, note the job as
 * started, jump to the batch, flush what it rendered, note the job as finished. On the copy engine, which has no 3D
 * pipeline, the flushes are MI_FLUSH_DW. A job of the copy engine's own context (xe_migrate.c) is two batches: one
 * that writes page-table entries, and after a flush that makes the engine forget its translations, one that blits
 * through them.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_ring_ops.c: preparser_disable, emit_user_interrupt,
 * emit_store_imm_ggtt, emit_flush_imm_ggtt, emit_flush_invalidate, emit_bb_start, emit_pipe_control,
 * emit_pipe_invalidate, emit_render_cache_flush, emit_pipe_imm_ggtt, emit_copy_timestamp, __emit_job_gen12_simple,
 * __emit_job_gen12_render_compute, emit_migration_job_gen12, emit_job_gen12_copy; and from xe_gt.c the register
 * list of emit_wa_job. Copyright (c) 2022 Intel Corporation. The workarounds the render function tests for
 * (Wa_1409600907, Wa_16020292621) and the auxiliary-table invalidation are for other hardware than DG2. User
 * fences are not ported (there is no user yet). The video engines' variant (__emit_job_gen12_video) is, on a card
 * without an auxiliary table, the one for engines that need nothing special, which is what they are given here
 * (xe_media.c), with one bit more in a decoder's first flush (MI_INVALIDATE_BSD below).
 *
 * One thing is done differently. Registers that are part of a context (the engine's reg_lrc list: on the copy
 * engine BLIT_CCTL, the cache setting of blits that carry none) reach a context in Linux through the default
 * context image, which is recorded once per engine class after a batch has loaded them (emit_wa_job). This driver
 * records no default images yet, so every context starts from the empty image and loads the list itself, with the
 * same command, ahead of its first job; the engine saves them with the context from then on. (Level 6 records
 * default images, of contexts that loaded the list this way. Level 8 records them again the way Linux does, from a
 * context whose first job is the workaround batch; contexts made after that load nothing in their ring.)
 */
#include "xe_core.h"
#include "regs/xe_engine_regs.h"
#include "instructions/xe_mi_commands.h"
#include "instructions/xe_gpu_commands.h"

/*
 * MI_FLUSH_DW, bit 7: the video decoder's bitstream unit forgets the translations it has cached. i915 sets it with
 * MI_INVALIDATE_TLB on every engine of the video decode class (gen8_engine_cs.c, gen12_emit_flush_xcs); Linux xe
 * v6.12 does not. This driver follows i915: a process's new mapping is not announced to the card (XE_VMA_LAZY,
 * xe_core.h), so the flush ahead of a job's batch is all that makes an engine see it, and a decoder reads its
 * bitstream through that unit. Whether an A750 needs the bit was not shown: decodes came out the same with and
 * without it.
 */
#define MI_INVALIDATE_BSD       REG_BIT(7)

static u32 preparser_disable(bool state)
{
    return MI_ARB_CHECK | BIT(8) | state;
}

static u32 emit_user_interrupt(u32 *dw, u32 i)
{
    dw[i++] = MI_USER_INTERRUPT;
    dw[i++] = MI_ARB_ON_OFF | MI_ARB_ENABLE;
    dw[i++] = MI_ARB_CHECK;
    return i;
}

static u32 emit_store_imm_ggtt(u32 addr, u32 value, u32 *dw, u32 i)
{
    dw[i++] = MI_STORE_DATA_IMM | MI_SDI_GGTT | MI_SDI_NUM_DW(1);
    dw[i++] = addr;
    dw[i++] = 0;
    dw[i++] = value;
    return i;
}

static u32 emit_flush_imm_ggtt(u32 addr, u32 value, u32 invalidate, u32 *dw, u32 i)
{
    dw[i++] = MI_FLUSH_DW | MI_FLUSH_DW_OP_STOREDW | MI_FLUSH_IMM_DW | invalidate;
    dw[i++] = addr | MI_FLUSH_DW_USE_GTT;
    dw[i++] = 0;
    dw[i++] = value;
    return i;
}

static u32 emit_flush_invalidate(u32 flag, u32 *dw, u32 i)
{
    dw[i] = MI_FLUSH_DW;
    dw[i] |= flag;
    dw[i++] |= MI_INVALIDATE_TLB | MI_FLUSH_DW_OP_STOREDW | MI_FLUSH_IMM_DW | MI_FLUSH_DW_STORE_INDEX;
    dw[i++] = LRC_PPHWSP_SCRATCH_ADDR | MI_FLUSH_DW_USE_GTT;
    dw[i++] = 0;
    dw[i++] = ~0u;
    return i;
}

static u32 emit_bb_start(u64 batch_addr, u32 ppgtt_flag, u32 *dw, u32 i)
{
    dw[i++] = MI_BATCH_BUFFER_START | ppgtt_flag | XE_INSTR_NUM_DW(3);
    dw[i++] = lower_32_bits(batch_addr);
    dw[i++] = upper_32_bits(batch_addr);
    return i;
}

static u32 emit_pipe_control(u32 *dw, u32 i, u32 bit_group_0, u32 bit_group_1, u32 offset, u32 value)
{
    dw[i++] = GFX_OP_PIPE_CONTROL(6) | bit_group_0;
    dw[i++] = bit_group_1;
    dw[i++] = offset;
    dw[i++] = 0;
    dw[i++] = value;
    dw[i++] = 0;
    return i;
}

static u32 emit_pipe_invalidate(bool invalidate_tlb, bool compute, u32 *dw, u32 i)
{
    u32 flags = PIPE_CONTROL_CS_STALL |
                PIPE_CONTROL_COMMAND_CACHE_INVALIDATE |
                PIPE_CONTROL_INSTRUCTION_CACHE_INVALIDATE |
                PIPE_CONTROL_TEXTURE_CACHE_INVALIDATE |
                (compute ? 0 : PIPE_CONTROL_VF_CACHE_INVALIDATE) |
                PIPE_CONTROL_CONST_CACHE_INVALIDATE |
                PIPE_CONTROL_STATE_CACHE_INVALIDATE |
                PIPE_CONTROL_QW_WRITE |
                PIPE_CONTROL_STORE_DATA_INDEX;

    if (invalidate_tlb)
        flags |= PIPE_CONTROL_TLB_INVALIDATE;
    return emit_pipe_control(dw, i, 0, flags, LRC_PPHWSP_SCRATCH_ADDR, 0);
}

static u32 emit_render_cache_flush(bool compute, u32 *dw, u32 i)
{
    const u32 flags = PIPE_CONTROL_CS_STALL |
                      (compute ? 0 : (PIPE_CONTROL_TILE_CACHE_FLUSH |
                                      PIPE_CONTROL_RENDER_TARGET_CACHE_FLUSH |
                                      PIPE_CONTROL_DEPTH_CACHE_FLUSH)) |
                      PIPE_CONTROL_DC_FLUSH_ENABLE |
                      PIPE_CONTROL_FLUSH_ENABLE;

    return emit_pipe_control(dw, i, PIPE_CONTROL0_HDC_PIPELINE_FLUSH, flags, 0, 0);
}

static u32 emit_pipe_imm_ggtt(u32 addr, u32 value, u32 *dw, u32 i)
{
    const u32 flags = PIPE_CONTROL_CS_STALL | PIPE_CONTROL_GLOBAL_GTT_IVB | PIPE_CONTROL_QW_WRITE |
                      PIPE_CONTROL_FLUSH_ENABLE;

    return emit_pipe_control(dw, i, 0, flags, addr, value);
}

static u32 emit_copy_timestamp(const struct xe_lrc *lrc, u32 *dw, u32 i)
{
    dw[i++] = MI_COPY_MEM_MEM | MI_COPY_MEM_MEM_SRC_GGTT | MI_COPY_MEM_MEM_DST_GGTT;
    dw[i++] = xe_lrc_ctx_job_timestamp_ggtt_addr(lrc);
    dw[i++] = 0;
    dw[i++] = xe_lrc_ctx_timestamp_ggtt_addr(lrc);
    dw[i++] = 0;
    dw[i++] = MI_NOOP;
    return i;
}

/*
 * The engine's context registers, once per context: the commands of emit_wa_job's batch, in the ring (which, unlike
 * a batch run through page tables, may always load registers). The caller holds the engine's force wake: a
 * register of which only some bits are set is read first.
 */
static void emit_lrc_regs(struct xe_device *xe, struct xe_exec_queue *q)
{
    const struct xe_reg_sr *sr = &q->hwe->reg_lrc;
    u32 dw[1 + 2 * XE_REG_SR_MAX], i = 0, n;

    if (q->lrc_regs_emitted)
        return;
    q->lrc_regs_emitted = true;
    if (!sr->count || xe->opt.mig_no_lrc_regs)
        return;

    dw[i++] = MI_LOAD_REGISTER_IMM | MI_LRI_NUM_REGS(sr->count);
    for (n = 0; n < sr->count; n++) {
        const struct xe_reg_sr_entry *entry = &sr->entry[n];
        const struct xe_reg reg = entry->reg;

        dw[i++] = reg.addr;
        dw[i++] = xe_reg_sr_entry_value(xe, entry);
    }
    xe_lrc_write_ring(&q->lrc, dw, i * sizeof(*dw));
}

/*
 * __emit_job_gen12_simple: for engines that need nothing special (no 3D pipeline, no auxiliary table). With page
 * tables of its own the context's translations are invalidated when new mappings were bound since its last job
 * (Linux: job->ring_ops_flush_tlb).
 */
static void emit_job_simple(struct xe_exec_queue *q, u64 batch_addr, u32 seqno, bool flush_tlb)
{
    struct xe_lrc *lrc = &q->lrc;
    const u32 ppgtt_flag = q->vm ? BIT(8) : 0;
    /* what the engine is to forget before the batch: its translations, and a decoder its bitstream unit's too */
    const u32 invalidate = MI_INVALIDATE_TLB |
                           (q->hwe->class == XE_ENGINE_CLASS_VIDEO_DECODE ? MI_INVALIDATE_BSD : 0);
    u32 dw[MAX_JOB_SIZE_DW], i = 0;

    i = emit_copy_timestamp(lrc, dw, i);

    if (q->vm && flush_tlb) {
        dw[i++] = preparser_disable(true);
        i = emit_flush_imm_ggtt(xe_lrc_start_seqno_ggtt_addr(lrc), seqno, invalidate, dw, i);
        dw[i++] = preparser_disable(false);
    } else {
        i = emit_store_imm_ggtt(xe_lrc_start_seqno_ggtt_addr(lrc), seqno, dw, i);
    }

    i = emit_bb_start(batch_addr, ppgtt_flag, dw, i);

    i = emit_flush_imm_ggtt(xe_lrc_seqno_ggtt_addr(lrc), seqno, 0, dw, i);

    i = emit_user_interrupt(dw, i);

    BUILD_BUG_ON(6 + 1 + 4 + 1 + 3 + 4 + 3 > MAX_JOB_SIZE_DW);
    xe_lrc_write_ring(lrc, dw, i * sizeof(*dw));
}

/*
 * emit_migration_job_gen12: a job of the copy engine's own context. batch_addr0 is the batch that writes page-table
 * entries, batch_addr1 the one that uses them; in between the engine is made to forget what it had translated.
 * migrate_flush_flags: MI_FLUSH_DW_CCS when the second batch wrote compression metadata.
 */
void xe_ring_ops_emit_migration_job(struct xe_device *xe, struct xe_exec_queue *q, u64 batch_addr0, u64 batch_addr1,
                                    u32 migrate_flush_flags, u32 seqno)
{
    struct xe_lrc *lrc = &q->lrc;
    u32 dw[MAX_JOB_SIZE_DW], i = 0;

    emit_lrc_regs(xe, q);

    i = emit_copy_timestamp(lrc, dw, i);

    i = emit_store_imm_ggtt(xe_lrc_start_seqno_ggtt_addr(lrc), seqno, dw, i);

    dw[i++] = MI_ARB_ON_OFF | MI_ARB_DISABLE;       /* enabled again below */

    i = emit_bb_start(batch_addr0, BIT(8), dw, i);

    dw[i++] = preparser_disable(true);
    i = emit_flush_invalidate(0, dw, i);
    dw[i++] = preparser_disable(false);

    i = emit_bb_start(batch_addr1, BIT(8), dw, i);

    dw[i++] = MI_FLUSH_DW | MI_INVALIDATE_TLB | migrate_flush_flags | MI_FLUSH_DW_OP_STOREDW | MI_FLUSH_IMM_DW;
    dw[i++] = xe_lrc_seqno_ggtt_addr(lrc) | MI_FLUSH_DW_USE_GTT;
    dw[i++] = 0;
    dw[i++] = seqno;

    i = emit_user_interrupt(dw, i);

    BUILD_BUG_ON(6 + 4 + 1 + 3 + 6 + 3 + 4 + 3 > MAX_JOB_SIZE_DW);
    xe_lrc_write_ring(lrc, dw, i * sizeof(*dw));
}

/*
 * Appends one job to the context's ring. The batch is addressed through the context's own page tables when it has
 * a VM and through the global GTT when it has none. The context's translations are invalidated first: its page
 * tables were written since the engine last ran anything.
 */
void xe_ring_ops_emit_job(struct xe_device *xe, struct xe_exec_queue *q, u64 batch_addr, u32 seqno)
{
    struct xe_lrc *lrc = &q->lrc;
    const u32 ppgtt_flag = q->vm ? BIT(8) : 0;
    const bool flush_tlb = !q->vm || q->last_bind_gen != q->vm->bind_gen;
    u32 dw[MAX_JOB_SIZE_DW], i = 0;

    if (q->vm)
        q->last_bind_gen = q->vm->bind_gen;

    emit_lrc_regs(xe, q);

    /* emit_job_gen12_copy; CCS shares the render pipeline's PIPE_CONTROL path (__emit_job_gen12_render_compute). */
    if (q->hwe->class != XE_ENGINE_CLASS_RENDER && q->hwe->class != XE_ENGINE_CLASS_COMPUTE) {
        emit_job_simple(q, batch_addr, seqno, flush_tlb);
        return;
    }

    if (xe->opt.simple_ring) {
        /*
         * An experiment for a card that does not complete the job below: nothing but the two markers around the
         * batch, written with plain stores (what Linux's __emit_job_gen12_simple does on engines without a 3D
         * pipeline, minus the flush command the render engine does not have).
         */
        i = emit_store_imm_ggtt(xe_lrc_start_seqno_ggtt_addr(lrc), seqno, dw, i);
        i = emit_bb_start(batch_addr, ppgtt_flag, dw, i);
        i = emit_store_imm_ggtt(xe_lrc_seqno_ggtt_addr(lrc), seqno, dw, i);
        i = emit_user_interrupt(dw, i);
        xe_lrc_write_ring(lrc, dw, i * sizeof(*dw));
        return;
    }

    const bool compute = q->hwe->class == XE_ENGINE_CLASS_COMPUTE;

    i = emit_copy_timestamp(lrc, dw, i);

    if (flush_tlb) {
        dw[i++] = preparser_disable(true);
        i = emit_pipe_invalidate(true, compute, dw, i);
        dw[i++] = preparser_disable(false);
    } else {
        i = emit_pipe_invalidate(false, compute, dw, i);
    }

    i = emit_store_imm_ggtt(xe_lrc_start_seqno_ggtt_addr(lrc), seqno, dw, i);

    i = emit_bb_start(batch_addr, ppgtt_flag, dw, i);

    i = emit_render_cache_flush(compute, dw, i);

    i = emit_pipe_imm_ggtt(xe_lrc_seqno_ggtt_addr(lrc), seqno, dw, i);

    i = emit_user_interrupt(dw, i);

    BUILD_BUG_ON(6 + 1 + 6 + 1 + 4 + 3 + 6 + 6 + 3 > MAX_JOB_SIZE_DW);
    xe_lrc_write_ring(lrc, dw, i * sizeof(*dw));
}
