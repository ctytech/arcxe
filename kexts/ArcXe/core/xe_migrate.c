// SPDX-License-Identifier: MIT
/*
 * The copy engine's own context: what the driver uses to clear a buffer and to copy one buffer to another, without
 * the CPU having to reach either. On a card whose BAR 2 is smaller than its video memory there is no other way to
 * do it, and a buffer that goes to a process must be cleared before the process sees it.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_migrate.c: xe_migrate_vm_addr, xe_migrate_vram_ofs,
 * xe_migrate_program_identity, xe_migrate_prepare_vm, xe_migrate_needs_ccs_emit, xe_migrate_init, xe_migrate_fini,
 * max_mem_transfer_per_pass, xe_migrate_res_sizes, xe_migrate_allow_identity, pte_update_size, emit_pte,
 * emit_copy_ccs, emit_copy, xe_migrate_ccs_copy, xe_migrate_copy, emit_clear_main_copy, has_service_copy_support,
 * emit_clear_cmd_len, emit_clear, xe_migrate_clear; from xe_bb.c: bb_prefetch, xe_bb_new,
 * xe_bb_create_migration_job; from xe_device.c: xe_device_ccs_bytes. Copyright (c) 2020-2022 Intel Corporation.
 *
 * The context's address space is laid out by hand, as in Linux, in one buffer of 32 pages of video memory (the
 * numbers are for a card with four levels of tables that must see video memory in 64 KiB units, which a DG2 is):
 *
 *   pages  0..26   lowest-level tables whose entries the copy engine writes itself, with commands in its batch
 *                  (slots 0..3: the source of a pass, 4..7: its destination; Linux keeps the rest for binds done
 *                  through this context, which this driver does with the CPU)
 *   page   27      a lowest-level table in the compact layout (32 entries of 64 KiB): maps the 32 pages themselves
 *   page   28      the directory over them: entry 0 -> page 27 (flagged compact), entries 1..27 -> pages 0..26
 *   page   29      the 1 GiB level: entry 0 -> page 28; entry 255: 1 GiB that maps nothing and reads as zero;
 *                  entries 256 and up: all of video memory, 1 GiB per entry, the last GiB through page 30
 *   page   30      2 MiB entries for the last GiB of video memory (which holds the card's reserved areas, and
 *                  those may not share one large entry with ordinary memory)
 *   page   31      unused before graphics version 20
 *   and the root table (xe_vm.c's), entry 0 -> page 29.
 *
 * So in this address space: [0, 128 KiB) is the tables themselves; (slot + 1) * 2 MiB is what slot's table maps;
 * 255 GiB reads as zero; 256 GiB + x is byte x of video memory (the identity map). Video memory that is one piece
 * is reached through the identity map; system memory, page by page, through entries written into the slots by the
 * job that uses them.
 *
 * A job is two batches (xe_ring_ops_emit_migration_job): the entries are written, the engine is made to forget
 * its translations, then the blit runs. Up to 8 MiB are moved per job. On a DG2 the commands are XY_FAST_COLOR_BLT
 * to clear, XY_FAST_COPY_BLT to copy, and XY_CTRL_SURF_COPY_BLT for the compression metadata (flat CCS: one byte
 * per 256 bytes of video memory, kept by the card where the driver cannot map it), which is cleared with every
 * buffer and whenever system memory is copied over video memory.
 *
 * Differences from Linux:
 *   - A buffer has one place here, so the "resources" Linux passes are the buffers themselves: clear takes a
 *     buffer in video memory, copy takes two buffers of the same size. Linux's copy is mostly called for one buffer
 *     moving between places, and then also saves or restores that buffer's CCS data to pages it keeps for the
 *     purpose (copy_system_ccs, copy_only_ccs); no buffer has such pages yet, because nothing is evicted.
 *   - Each job is submitted and waited for, where Linux queues it and hands back a fence. If one does not
 *     complete, nothing more is run in this context.
 *   - One job at a time means one batch at a time: the batch pool is a buffer used from its start, not a
 *     suballocator, and the batch is written straight through BAR 2 (Linux writes a copy in system memory first).
 *   - The tables are zeroed when they are made (video memory holds whatever was there).
 *   - Page-table updates for other address spaces through this context (xe_migrate_update_pgtables) and the
 *     MEM_SET / MEM_COPY commands of later hardware are not ported.
 *   - xe_migrate_probe is this driver's own: the first job the context is given on a card, with no blit in it.
 */
#include <string.h>

#include "xe_core.h"
#include "instructions/xe_mi_commands.h"
#include "instructions/xe_gpu_commands.h"

#define MAX_PREEMPTDISABLE_TRANSFER     SZ_8M       /* around 1 ms */
#define NUM_KERNEL_PDE                  15
#define NUM_PT_SLOTS                    32
#define LEVEL0_PAGE_TABLE_ENCODE_SIZE   SZ_2M
#define MAX_NUM_PTE                     512
#define IDENTITY_OFFSET                 256ull

/*
 * MI_STORE_DATA_IMM's length field is 10 bits and 0x3FE is the largest legal value: 0x400 dwords in all, less the
 * header and the address leaves 0x3FD dwords, 0x1FE qwords, for entries.
 */
#define MAX_PTE_PER_SDI                 0x1FE

#define XE_MIGRATE_BB_SIZE              SZ_64K      /* Linux's pool is 1 MiB, for many batches at once */
#define BB_PREFETCH                     SZ_1K       /* what the engine reads beyond a batch's end (bb_prefetch) */
#define MIGRATE_JOB_TIMEOUT_MS          2000

#define EMIT_COPY_CCS_DW                5
#define EMIT_COPY_DW                    10

static u64 xe_pt_shift(unsigned int level)
{
    return 12 + 9 * level;
}

/* Where in the address space the table in a slot maps to. The first 2 MiB map the tables themselves. */
static u64 xe_migrate_vm_addr(u64 slot, u32 level)
{
    return (slot + 1ull) << xe_pt_shift(level + 1);
}

/* Where in the address space a piece of video memory is, by the card's address for it: the identity map. */
static u64 xe_migrate_vram_ofs(const struct xe_device *xe, u64 addr)
{
    addr -= xe->vram.tile_offset;
    return addr + (IDENTITY_OFFSET << xe_pt_shift(2));
}

u32 xe_device_ccs_bytes(const struct xe_device *xe, u64 size)
{
    (void)xe;                                   /* every DG2 has flat CCS; NUM_BYTES_PER_CCS_BYTE is 256 for it */
    return (u32)DIV_ROUND_UP(size, (u64)256);
}

static bool xe_migrate_needs_ccs_emit(const struct xe_device *xe)
{
    return !xe->opt.mig_no_ccs;                 /* has_flat_ccs, and not graphics version 20 on a discrete card */
}

/* --- the address space -------------------------------------------------------------------------------------- */

static void pt_wr(struct xe_migrate *m, u64 ofs, u64 value)
{
    ((volatile u64 *)m->pt_cpu)[ofs / sizeof(u64)] = value;
}

static u64 pt_rd(const struct xe_migrate *m, u64 ofs)
{
    return ((const volatile u64 *)m->pt_cpu)[ofs / sizeof(u64)];
}

static u64 pde_encode_bo(const struct xe_device *xe, const struct xe_bo *bo, u64 bo_offset)
{
    return xe_pde_encode_addr(xe_bo_addr(xe, bo, bo_offset), XE_PAT_INDEX_WB);
}

static void xe_migrate_program_identity(struct xe_device *xe, struct xe_migrate *m, u64 map_ofs, u64 vram_offset,
                                        u64 pt_2m_ofs)
{
    const struct xe_bo *bo = m->pt_bo;
    const u64 vram_limit = xe->vram.actual_size + xe->vram.tile_offset;
    u32 level = 2;
    u64 pos, ofs, flags;

    ofs = map_ofs + XE_PAGE_SIZE * level + vram_offset * 8;
    flags = xe_pte_encode_addr(0, XE_PAT_INDEX_WB, level, true, 0);

    /*
     * 1 GiB entries where possible. The last piece always gets 2 MiB entries: mixing reserved memory (stolen,
     * WOPCM) with other memory under one mapping is not allowed on some platforms.
     */
    for (pos = xe->vram.tile_offset; pos < vram_limit; pos += SZ_1G, ofs += 8) {
        if (pos + SZ_1G >= vram_limit) {
            pt_wr(m, ofs, pde_encode_bo(xe, bo, pt_2m_ofs));

            flags = xe_pte_encode_addr(0, XE_PAT_INDEX_WB, level - 1, true, 0);
            for (ofs = pt_2m_ofs; pos < vram_limit; pos += SZ_2M, ofs += 8)
                pt_wr(m, ofs, pos | flags);
            break;
        }
        pt_wr(m, ofs, pos | flags);
    }
}

static int xe_migrate_prepare_vm(struct xe_device *xe, struct xe_migrate *m)
{
    const u32 num_entries = NUM_PT_SLOTS, num_level = XE_VM_MAX_LEVEL;
    const u32 num_setup = num_level + 2;        /* the tables of the self-map, and two for the identity map */
    const u32 map_ofs = (num_entries - num_setup) * XE_PAGE_SIZE;
    struct xe_bo *bo;
    void *cpu = NULL;
    u64 entry, pt29_ofs, pt30_ofs;
    u32 level, i;
    int ret;

    BUILD_BUG_ON(NUM_PT_SLOTS > SZ_2M / XE_PAGE_SIZE);
    /* a multiple of 64 KiB, for a card that must see video memory in such units */
    BUILD_BUG_ON(NUM_PT_SLOTS * XE_PAGE_SIZE % SZ_64K);
    BUILD_BUG_ON(!(NUM_KERNEL_PDE & 1));

    if (!IS_ALIGNED(xe->vram.usable_size, (u64)SZ_2M) ||
        xe->vram.actual_size > (MAX_NUM_PTE - IDENTITY_OFFSET) * (u64)SZ_1G)
        return -XE_EINVAL;

    ret = xe_bo_create(xe, (u64)num_entries * XE_PAGE_SIZE, XE_BO_FLAG_VRAM | XE_BO_FLAG_NEEDS_CPU_ACCESS, &m->pt_bo);
    if (ret)
        return ret;
    bo = m->pt_bo;
    xe_os_checkpoint(xe->os, "migrate: map its page tables through BAR 2, write them");
    ret = xe_bo_vmap(xe, bo, &cpu);
    if (ret) {
        xe_err(xe, "could not map the copy engine's page tables (video memory at %#llx) through BAR 2",
               (unsigned long long)bo->vram_offset);
        return ret;
    }
    m->pt_cpu = cpu;

    /* video memory holds whatever was there before */
    for (i = 0; i < num_entries * XE_PAGE_SIZE; i += 8)
        pt_wr(m, i, 0);

    /* the last two pages are for the 2 MiB entries of the identity map */
    pt29_ofs = bo->size - 3 * XE_PAGE_SIZE;
    pt30_ofs = bo->size - 2 * XE_PAGE_SIZE;
    entry = pde_encode_bo(xe, bo, pt29_ofs);
    ((volatile u64 *)m->vm->root->cpu)[0] = entry;

    /* Map the whole buffer in the lowest-level table at map_ofs: 64 KiB per entry, the compact layout. */
    for (i = 0, level = 0; i < num_entries; level++) {
        entry = xe_pte_encode_addr(xe_bo_addr(xe, bo, (u64)i * XE_PAGE_SIZE), XE_PAT_INDEX_WB, 0, true, 0);
        pt_wr(m, map_ofs + level * 8, entry);
        i += 16;
    }

    /* On a discrete card batches are in video memory, reached through the identity map. */
    m->batch_base_ofs = xe_migrate_vram_ofs(xe, xe_bo_addr(xe, m->bb_bo, 0));

    for (level = 1; level < num_level; level++) {
        const u64 flags = level == 1 ? XE_PDE_64K : 0;

        entry = pde_encode_bo(xe, bo, map_ofs + (u64)(level - 1) * XE_PAGE_SIZE);
        pt_wr(m, map_ofs + XE_PAGE_SIZE * level, entry | flags);
    }

    /* The directory entries that point at the slots. */
    for (i = 0; i < map_ofs / XE_PAGE_SIZE; i++) {
        entry = pde_encode_bo(xe, bo, (u64)i * XE_PAGE_SIZE);
        pt_wr(m, map_ofs + XE_PAGE_SIZE + (i + 1) * 8, entry);
    }

    /* 1 GiB that maps nothing, at 255 GiB: the source of zeroes. */
    level = 2;
    pt_wr(m, map_ofs + XE_PAGE_SIZE * level + 255 * 8,
          xe_pte_encode_addr(0, XE_PAT_INDEX_WB, level, true, 0) | XE_PTE_NULL);
    m->cleared_mem_ofs = 255ull << xe_pt_shift(level);

    /* All of video memory, from 256 GiB. */
    xe_migrate_program_identity(xe, m, map_ofs, IDENTITY_OFFSET, pt30_ofs);

    /* through BAR 2: are they there? */
    if (pt_rd(m, map_ofs) != xe_pte_encode_addr(xe_bo_addr(xe, bo, 0), XE_PAT_INDEX_WB, 0, true, 0) ||
        pt_rd(m, map_ofs + XE_PAGE_SIZE * 2 + 255 * 8) !=
            (xe_pte_encode_addr(0, XE_PAT_INDEX_WB, 2, true, 0) | XE_PTE_NULL) ||
        ((const volatile u64 *)m->vm->root->cpu)[0] != pde_encode_bo(xe, bo, pt29_ofs)) {
        xe_err(xe, "the copy engine's page tables did not read back from video memory as written");
        return -XE_EIO;
    }
    return 0;
}

/* --- the context -------------------------------------------------------------------------------------------- */

static void migrate_free(struct xe_device *xe, struct xe_migrate *m)
{
    xe_exec_queue_destroy(xe, m->q);
    if (m->pt_cpu)
        xe_bo_vunmap(xe, m->pt_bo);
    if (m->bb_cpu)
        xe_bo_vunmap(xe, m->bb_bo);
    xe_bo_put(xe, m->pt_bo);
    xe_bo_put(xe, m->bb_bo);
    xe_vm_destroy(xe, m->vm);
    xe_os_free(xe->os, m, sizeof(*m));
}

/*
 * Makes the context: its address space, its batch pool, and a kernel queue on the copy engine. The engine must
 * have been set up. Nothing is sent to the GuC yet: the context is registered when it is given its first job.
 */
int xe_migrate_init(struct xe_device *xe)
{
    const struct xe_hw_engine *bcs = &xe->gt.hw_engines[XE_HW_ENGINE_BCS0];
    struct xe_migrate *m;
    void *cpu = NULL;
    int ret;

    if (xe->migrate)
        return -XE_EBUSY;
    if (!bcs->name || !bcs->ring_enabled) {
        xe_err(xe, "the copy engine is not set up: there can be no context on it");
        return -XE_ENODEV;
    }

    m = xe_os_alloc(xe->os, sizeof(*m));
    if (!m) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }

    /* its own layout, written below */
    ret = xe_vm_create(xe, XE_VM_FLAG_MIGRATION, &m->vm);
    if (ret)
        goto err;

    ret = xe_bo_create(xe, XE_MIGRATE_BB_SIZE, XE_BO_FLAG_VRAM | XE_BO_FLAG_NEEDS_CPU_ACCESS, &m->bb_bo);
    if (ret)
        goto err;
    ret = xe_bo_vmap(xe, m->bb_bo, &cpu);
    if (ret) {
        xe_err(xe, "could not map the copy engine's batch pool (video memory at %#llx) through BAR 2",
               (unsigned long long)m->bb_bo->vram_offset);
        goto err;
    }
    m->bb_cpu = cpu;

    ret = xe_migrate_prepare_vm(xe, m);
    if (ret)
        goto err;

    ret = xe_exec_queue_create_class(xe, m->vm, XE_ENGINE_CLASS_COPY,
                                     EXEC_QUEUE_FLAG_KERNEL | EXEC_QUEUE_FLAG_PERMANENT, &m->q);
    if (ret)
        goto err;

    /*
     * Video memory is blitted in chunks whose compression metadata is whole pages: 4 KiB of it stands for 1 MiB.
     * Without the metadata the choice is somewhat arbitrary, to avoid a huge number of blits.
     */
    if (xe_migrate_needs_ccs_emit(xe))
        m->min_chunk_size = (u64)SZ_4K * SZ_64K / xe_device_ccs_bytes(xe, SZ_64K);
    else
        m->min_chunk_size = SZ_64K;
    /* (a power of two already: roundup_pow_of_two) */

    xe->migrate = m;
    return 0;

err:
    migrate_free(xe, m);
    return ret;
}

/*
 * Takes the context back from the GuC (or resets the GT, if the GuC does not confirm) and frees everything. No
 * buffer for a process can be made afterwards.
 */
void xe_migrate_fini(struct xe_device *xe)
{
    struct xe_migrate *m = xe->migrate;

    if (!m)
        return;
    xe->migrate = NULL;
    xe_gt_exec_queue_release(xe, m->q);
    m->q = NULL;
    migrate_free(xe, m);
}

/* --- a batch ------------------------------------------------------------------------------------------------ */

struct xe_bb {
    u32 *cs;
    u32 len, max;
    u32 first;
    bool overflow;
};

/* xe_bb_new: room for the dwords asked for, the end command, and what the engine reads ahead. */
static int bb_new(struct xe_migrate *m, u32 dwords, struct xe_bb *bb)
{
    if (4 * ((u64)dwords + 1) + BB_PREFETCH > m->bb_bo->size)
        return -XE_ENOSPC;
    bb->cs = m->bb_cpu;
    bb->len = 0;
    bb->max = dwords + 1;
    bb->first = 0;
    bb->overflow = false;
    return 0;
}

static void bb_emit(struct xe_bb *bb, u32 value)
{
    if (bb->len >= bb->max) {
        bb->overflow = true;        /* more than was counted: Linux asserts */
        return;
    }
    if (!bb->len)
        bb->first = value;
    ((volatile u32 *)bb->cs)[bb->len++] = value;
}

static u32 bb_peek(const struct xe_bb *bb, u32 index)
{
    return ((const volatile u32 *)bb->cs)[index];
}

/* Later passes of a long operation are not all written to the trace: each costs a write to the disk. */
static bool pass_checkpointed(u32 pass)
{
    return pass < 8 || !(pass % 32);
}

/*
 * xe_bb_create_migration_job, and what Linux leaves to its scheduler: the batch, whose second part starts at
 * dword update_idx, becomes a job in the context's ring, the GuC is told, and the job is waited for. The caller
 * holds the GT's and the engine's force wake.
 */
static int migrate_job(struct xe_device *xe, struct xe_migrate *m, struct xe_bb *bb, u32 update_idx, u32 flush_flags,
                       const char *checkpoint)
{
    struct xe_exec_queue *q = m->q;
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : MIGRATE_JOB_TIMEOUT_MS;
    const u32 failures_before = xe->guc.ct.fast_req_failures;
    u32 seqno;
    u64 start;
    int ret;

    if (bb->len == 0 || bb_peek(bb, bb->len - 1) != MI_BATCH_BUFFER_END)
        bb_emit(bb, MI_BATCH_BUFFER_END);
    if (bb->overflow || update_idx > bb->len) {
        xe_err(xe, "a batch for the copy engine came out longer than was counted for it");
        return -XE_E2BIG;
    }
    if (bb_peek(bb, 0) != bb->first || bb_peek(bb, bb->len - 1) != MI_BATCH_BUFFER_END) {
        xe_err(xe, "a batch for the copy engine did not read back from video memory as written");
        return -XE_EIO;
    }

    if (!(q->state & EXEC_QUEUE_STATE_REGISTERED)) {
        xe_os_checkpoint(xe->os, "migrate: register the context with the GuC");
        ret = xe_guc_submit_register(xe, q);
        if (ret)
            goto fail;
    }
    seqno = q->lrc.next_seqno++;
    xe_ring_ops_emit_migration_job(xe, q, m->batch_base_ofs, m->batch_base_ofs + 4ull * update_idx, flush_flags,
                                   seqno);

    if (checkpoint)
        xe_os_checkpoint(xe->os, checkpoint);
    start = xe_os_time_us();
    ret = xe_guc_submit_exec_queue(xe, q);
    if (!ret)
        ret = xe_guc_submit_job_wait(xe, q, seqno, failures_before, timeout_ms);
    m->last_exec_us = (u32)(xe_os_time_us() - start);
    if (ret)
        goto fail;
    m->jobs++;
    return 0;

fail:
    if (ret == -XE_EPROTO)
        xe_err(xe, "copy engine job %u: the GuC refused a request (error %#x hint %#x)", q->lrc.next_seqno - 1,
               xe->guc.ct.last_error, xe->guc.ct.last_hint);
    else if (ret == -XE_EIO)
        xe_err(xe, "copy engine job %u: the context was reset instead of completing (a fault in its address space, "
               "or a command the engine does not take)", q->lrc.next_seqno - 1);
    else if (ret == -XE_ETIMEDOUT)
        xe_err(xe, "copy engine job %u did not complete within %u ms (started: %u, finished: %u)",
               q->lrc.next_seqno - 1, timeout_ms, xe_lrc_start_seqno(&q->lrc), xe_lrc_seqno(&q->lrc));
    else
        xe_err(xe, "copy engine job could not be submitted (error %d)", -ret);
    xe_gt_job_log_state(xe, q, "copy engine job did not complete");
    /* what the context holds now is unknown: it is not used again */
    m->failed = true;
    return ret;
}

/* --- where a buffer's memory is: what Linux's xe_res_cursor walks ------------------------------------------- */

struct mig_cursor {
    const struct xe_bo *bo;
    u64 offset;
    u64 remaining;
};

static void cur_first(struct mig_cursor *cur, const struct xe_bo *bo)
{
    cur->bo = bo;
    cur->offset = 0;
    cur->remaining = bo->size;
}

/* how much from here on is one piece */
static u64 cur_size(const struct mig_cursor *cur)
{
    const u64 run = xe_bo_contig(cur->bo, cur->offset);

    return run < cur->remaining ? run : cur->remaining;
}

static void cur_next(struct mig_cursor *cur, u64 size)
{
    if (size > cur->remaining)
        size = cur->remaining;
    cur->offset += size;
    cur->remaining -= size;
}

static u64 xe_migrate_res_sizes(const struct xe_migrate *m, const struct mig_cursor *cur)
{
    u64 size = cur->remaining < MAX_PREEMPTDISABLE_TRANSFER ? cur->remaining : MAX_PREEMPTDISABLE_TRANSFER;

    if (xe_bo_is_vram(cur->bo)) {
        /*
         * Video memory is blitted in multiples of min_chunk_size, so that the place of its metadata is a whole
         * page; the last chunk may be smaller. And no blit goes beyond the piece of memory it starts in, unless
         * that piece is smaller than min_chunk_size.
         */
        const u64 piece = cur_size(cur);
        const u64 chunk = piece > m->min_chunk_size ? piece : m->min_chunk_size;

        if (size > chunk)
            size = chunk;
        if (size > m->min_chunk_size)
            size = ALIGN_DOWN(size, m->min_chunk_size);
    }
    return size;
}

/* Video memory that is one piece is reached through the identity map. */
static bool xe_migrate_allow_identity(const struct xe_device *xe, u64 size, const struct mig_cursor *cur)
{
    if (xe->opt.mig_no_identity)
        return false;
    return cur_size(cur) >= size;
}

/*
 * How one side of a pass is reached, and how many dwords of batch that takes: through the identity map (nothing
 * but the command itself), or through entries in the slots from pt_ofs on, which clips the pass to what
 * avail_pts tables map. cmd_size: the dwords of the command that uses the address.
 */
static u32 pte_update_size(const struct xe_device *xe, const struct mig_cursor *cur, u64 *L0, u64 *L0_ofs,
                           u32 *L0_pt, u32 cmd_size, u32 pt_ofs, u32 avail_pts)
{
    const bool is_vram = xe_bo_is_vram(cur->bo);
    u32 cmds = 0;

    *L0_pt = pt_ofs;
    if (is_vram && xe_migrate_allow_identity(xe, *L0, cur)) {
        *L0_ofs = xe_migrate_vram_ofs(xe, xe_bo_addr(xe, cur->bo, cur->offset));
        cmds += cmd_size;
    } else {
        /* clip to what the tables can map */
        const u64 size = *L0 < (u64)avail_pts * SZ_2M ? *L0 : (u64)avail_pts * SZ_2M;
        const u32 num_4k_pages = (u32)((size + XE_PAGE_SIZE - 1) >> XE_PAGE_SHIFT);

        *L0 = size;
        *L0_ofs = xe_migrate_vm_addr(pt_ofs, 0);

        /* MI_STORE_DATA_IMM */
        cmds += 3 * DIV_ROUND_UP(num_4k_pages, (u32)MAX_PTE_PER_SDI);
        /* the entries */
        cmds += num_4k_pages * 2;
        /* each chunk has a single blit command */
        cmds += cmd_size;
    }
    return cmds;
}

/*
 * Commands that write the entries for size bytes of the cursor's buffer into the tables from slot at_pt on. They
 * are stores to the low addresses of the address space, where the tables themselves are mapped.
 */
static void emit_pte(struct xe_device *xe, struct xe_migrate *m, struct xe_bb *bb, u32 at_pt, struct mig_cursor *cur,
                     u64 size)
{
    const bool is_vram = xe_bo_is_vram(cur->bo);
    u32 ptes = (u32)DIV_ROUND_UP(size, (u64)XE_PAGE_SIZE);
    u64 ofs = (u64)at_pt * XE_PAGE_SIZE;
    u64 cur_ofs;

    while (ptes) {
        u32 chunk = ptes < MAX_PTE_PER_SDI ? ptes : MAX_PTE_PER_SDI;

        bb_emit(bb, MI_STORE_DATA_IMM | MI_SDI_NUM_QW(chunk));
        bb_emit(bb, lower_32_bits(ofs));
        bb_emit(bb, 0);

        cur_ofs = ofs;
        ofs += chunk * 8;
        ptes -= chunk;

        while (chunk--) {
            u64 addr = xe_bo_addr(xe, cur->bo, cur->offset) & ~((u64)XE_PAGE_SIZE - 1);
            u64 flags = 0;
            bool devmem = false;

            if (is_vram) {
                /*
                 * A card that needs 64 KiB units: the address and the memory must sit at the same place within
                 * one, and every entry of the unit carries the hint. (Linux asserts the first.)
                 */
                const u64 va = cur_ofs * XE_PAGE_SIZE / 8;

                if ((va & (SZ_64K - 1)) != (addr & (SZ_64K - 1)))
                    bb->overflow = true;
                flags |= XE_PTE_PS64;
                devmem = true;
            }
            addr = xe_pte_encode_addr(addr, XE_PAT_INDEX_WB, 0, devmem, flags);
            bb_emit(bb, lower_32_bits(addr));
            bb_emit(bb, upper_32_bits(addr));
            m->ptes_emitted++;

            cur_next(cur, XE_PAGE_SIZE);
            cur_ofs += 8;
        }
    }
}

/*
 * XY_CTRL_SURF_COPY_BLT: copies compression metadata. An "indirect" address is that of the memory the metadata
 * belongs to (the card finds the metadata itself); a direct one is of memory that holds metadata as data.
 */
static void emit_copy_ccs(struct xe_device *xe, struct xe_migrate *m, struct xe_bb *bb, u64 dst_ofs,
                          bool dst_is_indirect, u64 src_ofs, bool src_is_indirect, u64 size)
{
    const u32 num_ccs_blks = DIV_ROUND_UP(xe_device_ccs_bytes(xe, size), (u32)NUM_CCS_BYTES_PER_BLOCK);
    const u32 ccs_copy_size = REG_FIELD_PREP(CCS_SIZE_MASK, num_ccs_blks - 1);
    const u32 mocs = FIELD_PREP(XY_CTRL_SURF_MOCS_MASK, XE_DG2_MOCS_UC_INDEX);

    bb_emit(bb, XY_CTRL_SURF_COPY_BLT |
                (src_is_indirect ? 0x0u : 0x1u) << SRC_ACCESS_TYPE_SHIFT |
                (dst_is_indirect ? 0x0u : 0x1u) << DST_ACCESS_TYPE_SHIFT |
                ccs_copy_size);
    bb_emit(bb, lower_32_bits(src_ofs));
    bb_emit(bb, upper_32_bits(src_ofs) | mocs);
    bb_emit(bb, lower_32_bits(dst_ofs));
    bb_emit(bb, upper_32_bits(dst_ofs) | mocs);
    m->ccs_blits++;
}

/* XY_FAST_COPY_BLT: size bytes as a picture of 32-bit pixels, pitch bytes wide. */
static void emit_copy(struct xe_bb *bb, u64 src_ofs, u64 dst_ofs, u64 size, u32 pitch)
{
    /* graphics 12.50 and later (and no MOCS field before version 20: BLIT_CCTL decides) */
    const u32 tile_y = XY_FAST_COPY_BLT_D1_SRC_TILE4 | XY_FAST_COPY_BLT_D1_DST_TILE4;

    bb_emit(bb, XY_FAST_COPY_BLT_CMD | (10 - 2));
    bb_emit(bb, XY_FAST_COPY_BLT_DEPTH_32 | pitch | tile_y);
    bb_emit(bb, 0);
    bb_emit(bb, (u32)(size / pitch) << 16 | pitch / 4);
    bb_emit(bb, lower_32_bits(dst_ofs));
    bb_emit(bb, upper_32_bits(dst_ofs));
    bb_emit(bb, 0);
    bb_emit(bb, pitch);
    bb_emit(bb, lower_32_bits(src_ofs));
    bb_emit(bb, upper_32_bits(src_ofs));
}

/*
 * The metadata that goes with a copy. No buffer here keeps CCS data of its own outside video memory (copy_ccs in
 * Linux), which leaves: when the destination is video memory, its metadata is copied as it is from a source in
 * video memory, and cleared for any other source.
 */
static u32 xe_migrate_ccs_copy(struct xe_device *xe, struct xe_migrate *m, struct xe_bb *bb, u64 src_ofs,
                               bool src_is_indirect, u64 dst_ofs, bool dst_is_indirect, u64 dst_size)
{
    if (dst_is_indirect) {
        const u64 ccs_src_ofs = src_is_indirect ? src_ofs : m->cleared_mem_ofs;

        emit_copy_ccs(xe, m, bb, dst_ofs, true, ccs_src_ofs, src_is_indirect, dst_size);
        return MI_FLUSH_DW_CCS;
    }
    return 0;
}

/* XY_FAST_COLOR_BLT: fills size bytes, as a picture of 32-bit pixels pitch bytes wide, with zero. */
static void emit_clear_main_copy(struct xe_bb *bb, u64 src_ofs, u64 size, u32 pitch, bool is_vram)
{
    const u32 len = XY_FAST_COLOR_BLT_DW;       /* graphics 12.50 and later */
    u32 i;

    bb_emit(bb, XY_FAST_COLOR_BLT_CMD | XY_FAST_COLOR_BLT_DEPTH_32 | (len - 2));
    bb_emit(bb, FIELD_PREP(XY_FAST_COLOR_BLT_MOCS_MASK, XE_DG2_MOCS_UC_INDEX) | (pitch - 1));
    bb_emit(bb, 0);
    bb_emit(bb, (u32)(size / pitch) << 16 | pitch / 4);
    bb_emit(bb, lower_32_bits(src_ofs));
    bb_emit(bb, upper_32_bits(src_ofs));
    bb_emit(bb, (is_vram ? 0x0u : 0x1u) << XY_FAST_COLOR_BLT_MEM_TYPE_SHIFT);
    for (i = 7; i < len; i++)
        bb_emit(bb, 0);
}

/*
 * has_service_copy_support: the MEM_SET command exists where the platform was designed with service copy engines
 * (BCS1 to BCS8). A DG2 has BCS0 alone.
 */
static u32 emit_clear_cmd_len(void)
{
    return XY_FAST_COLOR_BLT_DW;
}

/* --- clear -------------------------------------------------------------------------------------------------- */

/*
 * Clears a buffer in video memory: its contents with XE_MIGRATE_CLEAR_FLAG_BO_DATA, and its compression metadata
 * (which the card clears along with any blit of this kind; XE_MIGRATE_CLEAR_FLAG_CCS_DATA records that it was
 * asked for). Returns when the last pass has completed.
 *
 * System memory is not cleared here: it comes zeroed from the OS, and on a discrete card Linux never gets here
 * with it either.
 */
int xe_migrate_clear(struct xe_device *xe, struct xe_bo *bo, u32 clear_flags)
{
    struct xe_migrate *m = xe->migrate;
    const bool clear_bo_data = clear_flags & XE_MIGRATE_CLEAR_FLAG_BO_DATA;
    const bool clear_ccs = clear_flags & XE_MIGRATE_CLEAR_FLAG_CCS_DATA;
    const u32 avail_pts = MAX_PREEMPTDISABLE_TRANSFER / LEVEL0_PAGE_TABLE_ENCODE_SIZE;
    struct mig_cursor src_it;
    u64 size;
    u32 pass = 0;
    int ret;

    if (!m)
        return -XE_ENODEV;
    if (m->failed)
        return -XE_ECANCELED;
    if (!bo || (clear_flags & ~XE_MIGRATE_CLEAR_FLAG_FULL) || (!clear_bo_data && !clear_ccs) || !xe_bo_is_vram(bo))
        return -XE_EINVAL;

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;

    size = bo->size;
    cur_first(&src_it, bo);

    while (size) {
        u64 clear_L0_ofs, clear_L0;
        u32 clear_L0_pt, batch_size, update_idx, flush_flags = 0;
        struct xe_bb bb;

        clear_L0 = xe_migrate_res_sizes(m, &src_it);

        /* the final sizes, and the size of the batch */
        batch_size = 2 + pte_update_size(xe, &src_it, &clear_L0, &clear_L0_ofs, &clear_L0_pt,
                                         clear_bo_data ? emit_clear_cmd_len() : 0, 0, avail_pts);
        if (xe_migrate_needs_ccs_emit(xe))
            batch_size += EMIT_COPY_CCS_DW;

        /* a pass must move something, and no more than is left (Linux warns about the first) */
        if (!clear_L0 || clear_L0 > size) {
            ret = -XE_EINVAL;
            break;
        }
        ret = bb_new(m, batch_size, &bb);
        if (ret)
            break;

        size -= clear_L0;
        if (xe_migrate_allow_identity(xe, clear_L0, &src_it))
            cur_next(&src_it, clear_L0);
        else
            emit_pte(xe, m, &bb, clear_L0_pt, &src_it, clear_L0);

        bb_emit(&bb, MI_BATCH_BUFFER_END);
        update_idx = bb.len;

        if (clear_bo_data)
            emit_clear_main_copy(&bb, clear_L0_ofs, clear_L0, XE_PAGE_SIZE, true);

        if (xe_migrate_needs_ccs_emit(xe)) {
            emit_copy_ccs(xe, m, &bb, clear_L0_ofs, true, m->cleared_mem_ofs, false, clear_L0);
            flush_flags = MI_FLUSH_DW_CCS;
        }

        ret = migrate_job(xe, m, &bb, update_idx, flush_flags,
                          pass_checkpointed(pass) ? "migrate: clear, a pass of the copy engine" : NULL);
        if (ret)
            break;
        if (clear_bo_data)
            m->bytes_cleared += clear_L0;
        pass++;
    }

    xe_gt_fw_put(xe);
    if (ret)
        return ret;
    if (clear_ccs && xe_migrate_needs_ccs_emit(xe))
        bo->ccs_cleared = true;
    m->clears++;
    return 0;
}

/* --- copy --------------------------------------------------------------------------------------------------- */

/*
 * Copies the contents of src_bo to dst_bo, which must be of the same size; either may be system or video memory.
 * When the destination is video memory its compression metadata follows: copied from a source in video memory,
 * cleared otherwise. Returns when the last pass has completed; if a pass fails, what was copied before it stays.
 */
int xe_migrate_copy(struct xe_device *xe, struct xe_bo *src_bo, struct xe_bo *dst_bo)
{
    struct xe_migrate *m = xe->migrate;
    const u32 avail_pts = MAX_PREEMPTDISABLE_TRANSFER / LEVEL0_PAGE_TABLE_ENCODE_SIZE;
    struct mig_cursor src_it, dst_it;
    bool src_is_vram, dst_is_vram;
    u64 size;
    u32 pass = 0;
    int ret;

    if (!m)
        return -XE_ENODEV;
    if (m->failed)
        return -XE_ECANCELED;
    if (!src_bo || !dst_bo || src_bo == dst_bo || src_bo->size != dst_bo->size)
        return -XE_EINVAL;
    src_is_vram = xe_bo_is_vram(src_bo);
    dst_is_vram = xe_bo_is_vram(dst_bo);

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;

    size = src_bo->size;
    cur_first(&src_it, src_bo);
    cur_first(&dst_it, dst_bo);

    while (size) {
        u32 batch_size = 2;     /* the two end commands */
        u64 src_L0_ofs, dst_L0_ofs, src_L0, dst_L0;
        u32 src_L0_pt, dst_L0_pt, update_idx, flush_flags = 0;
        struct xe_bb bb;

        src_L0 = xe_migrate_res_sizes(m, &src_it);
        dst_L0 = xe_migrate_res_sizes(m, &dst_it);
        if (dst_L0 < src_L0)
            src_L0 = dst_L0;

        batch_size += pte_update_size(xe, &src_it, &src_L0, &src_L0_ofs, &src_L0_pt, 0, 0, avail_pts);
        batch_size += pte_update_size(xe, &dst_it, &src_L0, &dst_L0_ofs, &dst_L0_pt, 0, avail_pts, avail_pts);
        batch_size += EMIT_COPY_DW + (xe_migrate_needs_ccs_emit(xe) ? EMIT_COPY_CCS_DW : 0);

        if (!src_L0 || src_L0 > size) {
            ret = -XE_EINVAL;
            break;
        }
        ret = bb_new(m, batch_size, &bb);
        if (ret)
            break;

        if (src_is_vram && xe_migrate_allow_identity(xe, src_L0, &src_it))
            cur_next(&src_it, src_L0);
        else
            emit_pte(xe, m, &bb, src_L0_pt, &src_it, src_L0);

        if (dst_is_vram && xe_migrate_allow_identity(xe, src_L0, &dst_it))
            cur_next(&dst_it, src_L0);
        else
            emit_pte(xe, m, &bb, dst_L0_pt, &dst_it, src_L0);

        bb_emit(&bb, MI_BATCH_BUFFER_END);
        update_idx = bb.len;

        emit_copy(&bb, src_L0_ofs, dst_L0_ofs, src_L0, XE_PAGE_SIZE);

        if (xe_migrate_needs_ccs_emit(xe))
            flush_flags = xe_migrate_ccs_copy(xe, m, &bb, src_L0_ofs, src_is_vram, dst_L0_ofs, dst_is_vram, src_L0);

        ret = migrate_job(xe, m, &bb, update_idx, flush_flags,
                          pass_checkpointed(pass) ? "migrate: copy, a pass of the copy engine" : NULL);
        if (ret)
            break;
        m->bytes_copied += src_L0;
        size -= src_L0;
        pass++;
    }

    xe_gt_fw_put(xe);
    if (ret)
        return ret;
    m->copies++;
    return 0;
}

/* --- video memory kept over a sleep ------------------------------------------------------------------------- */

static void cur_at(struct mig_cursor *cur, const struct xe_bo *bo, u64 offset, u64 size)
{
    cur->bo = bo;
    cur->offset = offset;
    cur->remaining = size;
}

/*
 * size bytes of video memory at vram_offset, to system memory (save) or back from it (restore): the contents to or
 * from sys at sys_offset, the compression metadata (flat CCS: size / 256 bytes) to or from ccs at ccs_offset. NULL
 * ccs, or a card without the metadata: the contents alone, and a restore leaves the metadata as it finds it.
 *
 * Linux: xe_migrate_copy with copy_system_ccs, which is how a buffer in video memory is evicted to system memory and
 * brought back on a card with flat CCS: the contents are blitted as they are (compressed data stays compressed), and
 * XY_CTRL_SURF_COPY_BLT takes the metadata from the memory it belongs to ("indirect") to plain memory ("direct"),
 * or back. Video memory is reached through the identity map, system memory through the slots: the contents through
 * the source's or destination's, the metadata through the third set (Linux's ccs_it at 2 * avail_pts).
 *
 * vram_offset and size are whole 64 KiB; sys_offset and ccs_offset whole pages. Every pass but the last is a
 * multiple of min_chunk_size, so that the metadata of each pass starts on a page.
 */
int xe_migrate_vram_transfer(struct xe_device *xe, u64 vram_offset, u64 size, struct xe_bo *sys, u64 sys_offset,
                             struct xe_bo *ccs, u64 ccs_offset, bool restore)
{
    struct xe_migrate *m = xe->migrate;
    const u32 avail_pts = MAX_PREEMPTDISABLE_TRANSFER / LEVEL0_PAGE_TABLE_ENCODE_SIZE;
    const bool with_ccs = ccs && xe_migrate_needs_ccs_emit(xe);
    struct xe_bo vram;
    struct mig_cursor vram_it, sys_it, ccs_it;
    u32 pass = 0;
    int ret;

    if (!m)
        return -XE_ENODEV;
    if (m->failed)
        return -XE_ECANCELED;
    if (!size || !sys || xe_bo_is_vram(sys) || (ccs && xe_bo_is_vram(ccs)) ||
        !IS_ALIGNED(vram_offset | size, (u64)SZ_64K) || !IS_ALIGNED(sys_offset | ccs_offset, (u64)XE_PAGE_SIZE) ||
        sys_offset > sys->size || size > sys->size - sys_offset ||
        (with_ccs && (ccs_offset > ccs->size || xe_device_ccs_bytes(xe, size) > ccs->size - ccs_offset)) ||
        vram_offset + size > xe->vram.usable_size)
        return -XE_EINVAL;

    /* (a stand-in for the range: what the cursors and the identity map need of a buffer in video memory) */
    memset(&vram, 0, sizeof(vram));
    vram.size = size;
    vram.flags = XE_BO_FLAG_VRAM;
    vram.vram_offset = vram_offset;
    vram.refs = 1;

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;

    cur_first(&vram_it, &vram);
    cur_at(&sys_it, sys, sys_offset, size);
    if (with_ccs)
        cur_at(&ccs_it, ccs, ccs_offset, xe_device_ccs_bytes(xe, size));

    while (size) {
        u64 L0, sys_L0, vram_L0_ofs, sys_L0_ofs, ccs_size = 0, ccs_L0_ofs = 0;
        u32 vram_L0_pt, sys_L0_pt, ccs_L0_pt = 0, batch_size = 2, update_idx, flush_flags = 0;
        bool vram_identity;
        struct xe_bb bb;

        L0 = xe_migrate_res_sizes(m, &vram_it);
        sys_L0 = xe_migrate_res_sizes(m, &sys_it);
        if (sys_L0 < L0)
            L0 = sys_L0;

        batch_size += pte_update_size(xe, &vram_it, &L0, &vram_L0_ofs, &vram_L0_pt, 0, 0, avail_pts);
        batch_size += pte_update_size(xe, &sys_it, &L0, &sys_L0_ofs, &sys_L0_pt, 0, avail_pts, avail_pts);
        if (with_ccs) {
            ccs_size = xe_device_ccs_bytes(xe, L0);
            batch_size += pte_update_size(xe, &ccs_it, &ccs_size, &ccs_L0_ofs, &ccs_L0_pt, 0, 2 * avail_pts,
                                          avail_pts);
            batch_size += EMIT_COPY_CCS_DW;
        }
        batch_size += EMIT_COPY_DW;

        if (!L0 || L0 > size || (with_ccs && ccs_size != xe_device_ccs_bytes(xe, L0))) {
            ret = -XE_EINVAL;
            break;
        }
        ret = bb_new(m, batch_size, &bb);
        if (ret)
            break;

        vram_identity = xe_migrate_allow_identity(xe, L0, &vram_it);
        if (vram_identity)
            cur_next(&vram_it, L0);
        else
            emit_pte(xe, m, &bb, vram_L0_pt, &vram_it, L0);
        emit_pte(xe, m, &bb, sys_L0_pt, &sys_it, L0);
        if (with_ccs)
            emit_pte(xe, m, &bb, ccs_L0_pt, &ccs_it, ccs_size);

        bb_emit(&bb, MI_BATCH_BUFFER_END);
        update_idx = bb.len;

        if (restore) {
            emit_copy(&bb, sys_L0_ofs, vram_L0_ofs, L0, XE_PAGE_SIZE);
            if (with_ccs) {
                emit_copy_ccs(xe, m, &bb, vram_L0_ofs, true, ccs_L0_ofs, false, L0);
                flush_flags = MI_FLUSH_DW_CCS;
            }
        } else {
            emit_copy(&bb, vram_L0_ofs, sys_L0_ofs, L0, XE_PAGE_SIZE);
            if (with_ccs)
                emit_copy_ccs(xe, m, &bb, ccs_L0_ofs, false, vram_L0_ofs, true, L0);
        }

        ret = migrate_job(xe, m, &bb, update_idx, flush_flags,
                          pass_checkpointed(pass) ? (restore ? "migrate: video memory back after a sleep, a pass" :
                                                               "migrate: video memory saved for a sleep, a pass") :
                                                    NULL);
        if (ret)
            break;
        m->bytes_copied += L0;
        size -= L0;
        pass++;
    }

    xe_gt_fw_put(xe);
    if (ret)
        return ret;
    m->copies++;
    return 0;
}

/* --- the first job on a card -------------------------------------------------------------------------------- */

/*
 * Not in Linux. A job with no blit in it, so that a card on which the next step fails says which half is at
 * fault: the first batch writes one entry, for the first page of a buffer in system memory, into slot 0; the
 * second stores value at byte 64 of that page, through the entry. For the value to arrive, the batch must have been
 * found through the identity map, the tables must be writable through their own mapping (the compact layout), and
 * the engine must have picked up the new entry.
 */
int xe_migrate_probe(struct xe_device *xe, struct xe_bo *page, u32 value)
{
    struct xe_migrate *m = xe->migrate;
    const u64 addr = xe_migrate_vm_addr(0, 0) + 64;
    struct mig_cursor cur;
    struct xe_bb bb;
    u32 update_idx;
    int ret;

    if (!m)
        return -XE_ENODEV;
    if (m->failed)
        return -XE_ECANCELED;
    if (!page || xe_bo_is_vram(page))
        return -XE_EINVAL;

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;
    ret = bb_new(m, 3 + 2 + 1 + 4 + 1, &bb);
    if (!ret) {
        cur_first(&cur, page);
        emit_pte(xe, m, &bb, 0, &cur, XE_PAGE_SIZE);
        bb_emit(&bb, MI_BATCH_BUFFER_END);
        update_idx = bb.len;
        bb_emit(&bb, MI_STORE_DATA_IMM | MI_SDI_NUM_DW(1));
        bb_emit(&bb, lower_32_bits(addr));
        bb_emit(&bb, upper_32_bits(addr));
        bb_emit(&bb, value);
        ret = migrate_job(xe, m, &bb, update_idx, 0,
                          "migrate: first job (writes a page-table entry, then stores through it)");
    }
    xe_gt_fw_put(xe);
    return ret;
}
