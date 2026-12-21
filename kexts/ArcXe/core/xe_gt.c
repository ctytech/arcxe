// SPDX-License-Identifier: MIT
/*
 * The GT (the graphics part of the card: engines, GuC, their registers) from "GuC answers" to "the GPU executed a
 * batch". Each function here is one stage of xe_device_probe.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_gt.c: the tail of xe_gt_init_hwconfig (xe_gt_topology_init,
 * xe_gt_mcr_init), gt_fw_domain_init (xe_hw_engines_init_early), all_fw_domain_init
 * (xe_gt_mcr_set_implicit_defaults, xe_hw_engines_init, xe_uc_init_post_hwconfig, xe_uc_init_hw),
 * xe_gt_record_default_lrcs with emit_nop_job (the first job on an engine and the wait for it), and do_gt_reset.
 * Copyright (c) 2022 Intel Corporation.
 *
 * Differences from Linux: xe_pat_init runs here rather than before the first GuC load (levels 1 and 2 write no
 * such register; the GuC is reloaded afterwards, so the order relative to it is Linux's). The first job is this
 * driver's self-test batch rather than Linux's workaround batch, runs in a context with its own page tables rather
 * than in the global GTT (config ggtt-batch=1 selects Linux's way), and is waited for by polling: the card's
 * interrupt is only taken at level 7 (xe_irq.c), after everything here. The GT-wide workarounds and tunings, the
 * context workarounds and the MOCS table are level 8's (xe_state_test.c), likewise after everything here: Linux
 * applies them before its first job.
 *
 * The second part of the file is the memory self-test of level 4, which has no counterpart in Linux's driver (its
 * tests of the same things are in IGT): buffers in video memory, an address space with every entry size, a batch
 * that writes and reads them, and a mapping replaced under a running batch.
 *
 * The third part is level 5: the copy engine set up as the render engine was, two contexts handed to the GuC at
 * once, and the tests of the copy engine's own context (xe_migrate.c): a buffer the render engine wrote into is
 * cleared, system memory is copied into video memory and back, and a new buffer for a process reads as zero. They
 * have no counterpart in Linux's driver either (its migrate tests are in tests/xe_migrate.c, for KUnit).
 */
#include <string.h>

#include "xe_core.h"
#include "regs/xe_engine_regs.h"
#include "instructions/xe_mi_commands.h"

#define SELFTEST_VALUE_MAGIC    0xA7C00000u
#define BATCH_TIMEOUT_MS        2000
/* the self-tests' contexts are kernel queues at the kernel's priority, as they were when there was one context */
#define SELFTEST_QUEUE_FLAGS    (EXEC_QUEUE_FLAG_KERNEL | EXEC_QUEUE_FLAG_HIGH_PRIORITY)

/*
 * Where the hardware records a failed address translation. Read only, for the report when a batch does not
 * complete. Linux's xe has no use for them in v6.12; the names and offsets are i915's (gt/intel_gt_regs.h:
 * XEHP_RING_FAULT_REG, XEHP_FAULT_TLB_DATA0/1), in a range that needs no steering on a DG2.
 */
#define RING_FAULT_REG          XE_REG(0xcec4)
#define FAULT_TLB_DATA0         XE_REG(0xceb8)
#define FAULT_TLB_DATA1         XE_REG(0xcebc)

static struct xe_hw_engine *rcs0(struct xe_device *xe)
{
    return &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
}

static struct xe_hw_engine *bcs0(struct xe_device *xe)
{
    return &xe->gt.hw_engines[XE_HW_ENGINE_BCS0];
}

/*
 * Both wells an engine job touches: the GT's, and the one the render and copy engines are in. Linux holds every
 * domain for all of this.
 */
int xe_gt_fw_get(struct xe_device *xe)
{
    int ret = xe_force_wake_get(xe, XE_FW_GT);

    if (ret)
        return ret;
    ret = xe_force_wake_get(xe, XE_FW_RENDER);
    if (ret)
        xe_force_wake_put(xe, XE_FW_GT);
    return ret;
}

void xe_gt_fw_put(struct xe_device *xe)
{
    xe_force_wake_put(xe, XE_FW_RENDER);
    xe_force_wake_put(xe, XE_FW_GT);
}

/* --- stage gt-init ------------------------------------------------------------------------------------------ */

int xe_gt_init_engines(struct xe_device *xe)
{
    struct xe_hw_engine *hwe;
    unsigned int id, count = 0;
    char names[160];
    size_t used = 0;
    int ret;

    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return ret;

    /*
     * Nothing in levels 3 to 6 enables an interrupt (level 7 does, once it has a handler). What the firmware left
     * enabled is recorded so a surprise can be explained.
     */
    xe_os_checkpoint(xe->os, "gt: read the interrupt enables");
    xe->gt.irq_master = xe_mmio_read32(xe, GFX_MSTR_IRQ);
    xe->gt.irq_render_enable = xe_mmio_read32(xe, RENDER_COPY_INTR_ENABLE);
    xe->gt.irq_guc_enable = xe_mmio_read32(xe, GUC_SG_INTR_ENABLE);

    xe_os_checkpoint(xe->os, "gt: program PAT");
    xe_pat_init(xe);

    xe_os_checkpoint(xe->os, "gt: read the DSS fuses, choose register steering");
    xe_gt_topology_init(xe);
    xe_gt_mcr_init(xe);

    xe_os_checkpoint(xe->os, "gt: engines from the fuses");
    ret = xe_hw_engines_init_early(xe);
    if (ret)
        goto out;

    xe_os_checkpoint(xe->os, "gt: default steering for the implicitly steered ranges");
    xe_gt_mcr_set_implicit_defaults(xe);

    names[0] = 0;
    for_each_hw_engine(hwe, xe, id) {
        const size_t n = strlen(hwe->name);

        if (used + n + 2 < sizeof(names)) {
            if (used)
                names[used++] = ' ';
            memcpy(names + used, hwe->name, n + 1);
            used += n;
        }
        count++;
    }
    xe_info(xe, "%u engines: %s%s", count, names, xe->opt.only_rcs ? " (only-rcs: the others are left out)" : "");
    {
        const struct xe_reg_sr *sr = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0].reg_sr;
        char list[200];
        size_t n = 0;
        u32 i;

        list[0] = 0;
        for (i = 0; i < sr->count && n + 12 < sizeof(list); i++) {
            static const char hex[] = "0123456789abcdef";
            u32 addr = sr->entry[i].reg.addr;
            int shift;

            list[n++] = ' ';
            for (shift = 16; shift >= 0; shift -= 4)
                if (shift <= 12 || (addr >> shift))
                    list[n++] = hex[(addr >> shift) & 0xf];
            list[n] = 0;
        }
        xe_info(xe, "rcs0 register list (%u):%s", sr->count, list);
    }
    xe_info(xe, "DSS fuses: geometry %#x, compute %#x; steering: L3 bank %u/%u, mslice %u, LNCF %u, DSS %u/%u "
            "(%u per group)", xe->gt.g_dss_mask, xe->gt.c_dss_mask, xe->gt.steering[XE_STEER_L3BANK].group,
            xe->gt.steering[XE_STEER_L3BANK].instance, xe->gt.steering[XE_STEER_MSLICE].group,
            xe->gt.steering[XE_STEER_LNCF].group, xe->gt.steering[XE_STEER_DSS].group,
            xe->gt.steering[XE_STEER_DSS].instance, xe->gt.dss_per_grp);
    xe_info(xe, "interrupts as found: master %#x, render/copy enable %#x, GuC enable %#x (none is enabled before "
            "level 7)", xe->gt.irq_master, xe->gt.irq_render_enable, xe->gt.irq_guc_enable);
    /* how the GT is let sleep, how long it has slept, and how fast it runs: read only, for the report */
    xe_info(xe, "power as found: RC control %#x, RC state %#x, RC idle hysteresis %#x, power gating %#x, RC6 residency "
            "counter %u, GT core status %#x, frequency %u MHz", xe_mmio_read32(xe, RC_CONTROL),
            xe_mmio_read32(xe, RC_STATE), xe_mmio_read32(xe, RC_IDLE_HYSTERSIS), xe_mmio_read32(xe, POWERGATE_ENABLE),
            xe_mmio_read32(xe, GT_GFX_RC6), xe_mmio_read32(xe, GT_CORE_STATUS), xe_guc_pc_get_act_freq(xe));
out:
    xe_force_wake_put(xe, XE_FW_GT);
    return ret;
}

/* --- stage guc-ct ------------------------------------------------------------------------------------------- */

int xe_gt_ct_probe(struct xe_device *xe)
{
    int ret;

    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return ret;

    ret = xe_guc_enable_communication(xe);
    if (ret)
        goto out;

    if (!xe->opt.skip_ct_probe) {
        /* The first message through the rings, and the first one back: the GuC flushes its GTT cache. */
        xe_os_checkpoint(xe->os, "guc-ct: first request over the buffer channel, wait for its reply");
        ret = xe_gt_tlb_invalidation_guc(xe);
        if (ret) {
            xe_guc_ct_log_state(xe, "first request failed");
            goto out;
        }
    }
    xe_info(xe, "GuC buffer channel is up: %u message(s) sent, %u received", xe->guc.ct.h2g_sent,
            xe->guc.ct.g2h_received);
out:
    xe_force_wake_put(xe, XE_FW_GT);
    return ret;
}

/* --- stage engine-rcs0 -------------------------------------------------------------------------------------- */

int xe_gt_engine_setup(struct xe_device *xe)
{
    struct xe_hw_engine *hwe = rcs0(xe);
    int ret;

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;
    ret = xe_hw_engine_init(xe, hwe);
    if (!ret)
        xe_hw_engine_log_state(xe, hwe, "set up");
    xe_gt_fw_put(xe);
    return ret;
}

/* --- stage context ------------------------------------------------------------------------------------------ */

static void selftest_free(struct xe_device *xe)
{
    struct xe_selftest *s = &xe->selftest;

    xe_bo_put(xe, s->batch);
    xe_bo_put(xe, s->target);
    s->batch = NULL;
    s->target = NULL;
}

/*
 * The batch and the page it writes to (system memory), where the GPU will find them (a VM of their own, or the
 * global GTT), and the context that will run the batch. Nothing here touches a register; the global GTT and, for
 * a VM, video memory (its page tables) are written.
 */
int xe_gt_context_setup(struct xe_device *xe)
{
    struct xe_selftest *s = &xe->selftest;
    const bool ggtt = xe->opt.ggtt_batch != 0;
    const u32 bo_flags = XE_BO_FLAG_SYSTEM | (ggtt ? XE_BO_FLAG_GGTT : 0);
    struct xe_vm *vm = NULL;
    u32 *cs;
    int ret;

    memset(s, 0, sizeof(*s));

    if (!ggtt) {
        xe_os_checkpoint(xe->os, "context: page tables in video memory");
        ret = xe_vm_create(xe, 0, &xe->vm);
        if (ret)
            goto err;
        vm = xe->vm;
    }
    xe_os_checkpoint(xe->os, ggtt ? "context: batch and target pages in the global GTT" :
                                    "context: batch and target pages");
    ret = xe_bo_create(xe, SZ_4K, bo_flags, &s->batch);
    if (!ret)
        ret = xe_bo_create(xe, SZ_4K, bo_flags, &s->target);
    if (ret)
        goto err;

    if (ggtt) {
        s->batch_addr = s->batch->ggtt;
        s->target_addr = s->target->ggtt;
    } else {
        s->batch_addr = XE_VM_SELFTEST_BASE + 4 * (u64)XE_PAGE_SIZE;
        s->target_addr = XE_VM_SELFTEST_BASE + 5 * (u64)XE_PAGE_SIZE;
        xe_os_checkpoint(xe->os, "context: map the batch and its target page");
        ret = xe_vm_bind(xe, vm, s->batch_addr, s->batch, 0, SZ_4K, 0);
        if (!ret)
            ret = xe_vm_bind(xe, vm, s->target_addr, s->target, 0, SZ_4K, 0);
        if (ret)
            goto err;
    }

    /* A value no earlier run stored: the target page is new and zeroed, and the low bits change every run. */
    s->value = SELFTEST_VALUE_MAGIC | ((u32)xe_os_time_us() & 0x000fffffu);

    cs = s->batch->vaddr;
    *cs++ = MI_STORE_DATA_IMM | (ggtt ? MI_SDI_GGTT : 0) | MI_SDI_NUM_DW(1);
    *cs++ = lower_32_bits(s->target_addr);
    *cs++ = upper_32_bits(s->target_addr);
    *cs++ = s->value;
    *cs++ = MI_BATCH_BUFFER_END;

    xe_os_checkpoint(xe->os, "context: context image and ring in the global GTT");
    ret = xe_exec_queue_create(xe, rcs0(xe), vm, SELFTEST_QUEUE_FLAGS, &xe->q);
    if (ret)
        goto err;

    if (ggtt)
        xe_info(xe, "context for %s in the global GTT: image at %#x, batch at %#x, target page at %#x",
                xe->q->hwe->name, xe_lrc_ggtt_addr(&xe->q->lrc), s->batch->ggtt, s->target->ggtt);
    else
        xe_info(xe, "context for %s: image at GTT %#x, page tables in video memory at %#llx (root), batch at %#llx, "
                "target page at %#llx, both system memory", xe->q->hwe->name, xe_lrc_ggtt_addr(&xe->q->lrc),
                (unsigned long long)vm->root->dpa, (unsigned long long)s->batch_addr,
                (unsigned long long)s->target_addr);
    return 0;

err:
    selftest_free(xe);
    xe_vm_destroy(xe, xe->vm);
    xe->vm = NULL;
    return ret;
}

/* --- reset, release ----------------------------------------------------------------------------------------- */

/*
 * do_gt_reset: every engine and the GuC, at once. For when the hardware may still be using a context whose memory
 * is about to be freed and cannot be asked to let go. The display is not part of the GT and is not affected, and
 * the global GTT keeps its entries.
 */
int xe_gt_reset_hw(struct xe_device *xe)
{
    u32 gdrst = 0;
    int ret;

    xe_guc_sanitize(xe);
    xe_mmio_write32(xe, GDRST, GRDOM_FULL);
    ret = xe_mmio_wait32(xe, GDRST, GRDOM_FULL, 0, 5000, &gdrst, false);
    if (ret)
        xe_err(xe, "GT reset did not complete, GDRST = %#x", gdrst);
    /*
     * No engine holds a context any more and the GuC that knew them is gone (xe_guc_sanitize told every queue).
     * That goes for the copy engine's own context too: nothing can be asked of it until it is made again.
     */
    if (xe->migrate)
        xe->migrate->failed = true;
    return ret;
}

/*
 * Takes a context away from the hardware (xe_gt_exec_queue_kill), and frees it (xe_gt_exec_queue_release). The GuC
 * is asked first (scheduling off, deregister); if it does not confirm, the GT is reset, so that in either case
 * nothing on the card refers to the context's memory when it goes back to the system. The reset takes every other
 * context off the card too: the device is then wedged, and whoever has clients learns of it that way.
 */
int xe_gt_exec_queue_kill(struct xe_device *xe, struct xe_exec_queue *q)
{
    int ret = 0;

    if (!q || !(q->state & (EXEC_QUEUE_STATE_REGISTERED | EXEC_QUEUE_STATE_SUBMITTED)))
        return 0;
    ret = xe_gt_fw_get(xe);
    if (!ret) {
        /* a client's contexts come and go by the thousand: only the driver's own are worth a line on disk */
        if (!q->xef)
            xe_os_checkpoint(xe->os, "context: take it back from the GuC (scheduling off, deregister)");
        ret = xe_guc_submit_teardown(xe, q);
        if (ret) {
            xe_err(xe, "the GuC did not release the context (error %d): resetting the GT before its "
                   "memory is freed", -ret);
            xe_os_checkpoint(xe->os, "context: GT reset");
            xe_gt_reset_hw(xe);
        }
        xe_gt_fw_put(xe);
    }
    if (ret)
        xe_device_declare_wedged(xe, "a context could not be taken back from the GuC");
    return ret;
}

void xe_gt_exec_queue_release(struct xe_device *xe, struct xe_exec_queue *q)
{
    if (!q)
        return;
    xe_gt_exec_queue_kill(xe, q);
    xe_exec_queue_destroy(xe, q);
}

static void memtest_free(struct xe_device *xe);
static void migtest_free(struct xe_device *xe);

/*
 * The self-tests' render-engine context, and everything built for it. The copy engine's own context is not one of
 * the tests', and the two contexts of stage copy-batch never outlive that stage.
 */
static void gt_context_release(struct xe_device *xe)
{
    xe_gt_exec_queue_release(xe, xe->q);
    xe->q = NULL;
    selftest_free(xe);
    memtest_free(xe);
    migtest_free(xe);
    xe_vm_destroy(xe, xe->vm);
    xe->vm = NULL;
}

/* --- stage first-batch -------------------------------------------------------------------------------------- */

static bool batch_done(struct xe_device *xe, void *arg)
{
    struct xe_selftest *s = &xe->selftest;

    (void)arg;
    s->result = *(const volatile u32 *)s->target->vaddr;
    if ((xe->q->state & EXEC_QUEUE_STATE_RESET) || xe->guc.ct.fast_req_failures)
        return true;
    /* the batch's write, the job's end marker, and the GuC's word that it enabled scheduling for the context */
    return s->result == s->value && xe_lrc_seqno(&xe->q->lrc) == s->seqno &&
           !(xe->q->state & EXEC_QUEUE_STATE_PENDING_ENABLE);
}

/* What the context, the engine, the channel and the fault registers say when a job did not complete. */
void xe_gt_job_log_state(struct xe_device *xe, const struct xe_exec_queue *q, const char *why)
{
    const struct xe_lrc *lrc = &q->lrc;

    xe_info(xe, "context image: CTX_CONTROL %#x RING_HEAD %#x RING_TAIL %#x RING_START %#x RING_CTL %#x PDP0 %#x:%08x "
            "(ring tail written: %#x)", xe_lrc_read_ctx_reg(lrc, CTX_CONTEXT_CONTROL),
            xe_lrc_read_ctx_reg(lrc, CTX_RING_HEAD), xe_lrc_read_ctx_reg(lrc, CTX_RING_TAIL),
            xe_lrc_read_ctx_reg(lrc, CTX_RING_START), xe_lrc_read_ctx_reg(lrc, CTX_RING_CTL),
            xe_lrc_read_ctx_reg(lrc, CTX_PDP0_UDW), xe_lrc_read_ctx_reg(lrc, CTX_PDP0_LDW), lrc->ring.tail);
    {
        /* a video engine's registers are in a well of its own, which the callers' wells do not include */
        const bool own_well = xe_hw_engine_is_media(q->hwe);

        if (!own_well || !xe_force_wake_get(xe, q->hwe->domain)) {
            xe_hw_engine_log_state(xe, q->hwe, why);
            if (own_well)
                xe_force_wake_put(xe, q->hwe->domain);
        }
    }
    xe_guc_ct_log_state(xe, why);
    xe_info(xe, "GuC status %#x, scratch 15 %#x; fault register %#x, fault address data %#x %#x; RC control %#x, "
            "RC state %#x, power gating %#x, GT core status %#x", xe_mmio_read32(xe, GUC_STATUS),
            xe_mmio_read32(xe, SOFT_SCRATCH(15)), xe_mmio_read32(xe, RING_FAULT_REG),
            xe_mmio_read32(xe, FAULT_TLB_DATA0), xe_mmio_read32(xe, FAULT_TLB_DATA1), xe_mmio_read32(xe, RC_CONTROL),
            xe_mmio_read32(xe, RC_STATE), xe_mmio_read32(xe, POWERGATE_ENABLE), xe_mmio_read32(xe, GT_CORE_STATUS));
}

static void batch_log_failure(struct xe_device *xe)
{
    const struct xe_selftest *s = &xe->selftest;
    const struct xe_lrc *lrc = &xe->q->lrc;

    xe_err(xe, "target page holds %#x (the batch stores %#x); job %u: started %u, finished %u; context state %#x",
           s->result, s->value, s->seqno, xe_lrc_start_seqno(lrc), xe_lrc_seqno(lrc), xe->q->state);
    xe_gt_job_log_state(xe, xe->q, "batch did not complete");
}

/*
 * Registers the context with the GuC, puts one job (the batch) in its ring, has the GuC schedule it, and waits for
 * the batch's write to appear in host memory and for the job's sequence number in the context's status page.
 */
int xe_gt_first_batch(struct xe_device *xe)
{
    struct xe_selftest *s = &xe->selftest;
    struct xe_exec_queue *q = xe->q;
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : BATCH_TIMEOUT_MS;
    u64 start;
    int ret;

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;

    xe_os_checkpoint(xe->os, "batch: register the context with the GuC");
    ret = xe_guc_submit_register(xe, q);
    if (ret)
        goto out;

    s->seqno = q->lrc.next_seqno++;
    xe_ring_ops_emit_job(xe, q, s->batch_addr, s->seqno);

    xe_os_checkpoint(xe->os, "batch: enable scheduling for the context (the GuC runs it), wait for the GPU's write");
    start = xe_os_time_us();
    ret = xe_guc_submit_exec_queue(xe, q);
    if (ret) {
        batch_log_failure(xe);
        goto out;
    }

    ret = xe_guc_ct_wait(xe, batch_done, NULL, timeout_ms * 1000, XE_WAIT_G2H | XE_WAIT_JOB);
    s->exec_us = (u32)(xe_os_time_us() - start);
    s->result = *(const volatile u32 *)s->target->vaddr;

    if (xe->guc.ct.fast_req_failures) {
        xe_err(xe, "the GuC refused the context (error %#x hint %#x)", xe->guc.ct.last_error, xe->guc.ct.last_hint);
        ret = -XE_EPROTO;
    } else if (q->state & EXEC_QUEUE_STATE_RESET) {
        xe_err(xe, "the context was reset instead of completing");
        ret = -XE_EIO;
    } else if (ret == -XE_ETIMEDOUT) {
        if (s->result == s->value && xe_lrc_seqno(&q->lrc) == s->seqno)
            xe_err(xe, "the batch ran, but the GuC did not confirm enabling scheduling within %u ms", timeout_ms);
        else if (s->result == s->value)
            xe_err(xe, "the batch's write is there, but the job's end marker was not written within %u ms", timeout_ms);
        else
            xe_err(xe, "the batch did not complete within %u ms", timeout_ms);
    }
    if (ret) {
        batch_log_failure(xe);
        goto out;
    }

    s->passed = true;
    xe_info(xe, "the GPU executed the batch: %#x written to host memory through %s, job %u finished, %u us after "
            "submission", s->result, q->vm ? "the context's page tables" : "the global GTT", xe_lrc_seqno(&q->lrc),
            s->exec_us);

    /* From here the GuC is in normal service (xe_guc_post_load_init). */
    xe_guc_post_load_init(xe);

out:
    xe_gt_fw_put(xe);
    /* The self-test's context has done its work, or failed: either way it is not left on the card. */
    if (ret || !xe->opt.keep_context)
        gt_context_release(xe);
    return ret;
}

/* --- level 4: memory ---------------------------------------------------------------------------------------- */

/*
 * MI_SEMAPHORE_WAIT: the engine waits until a dword in memory compares as asked with the one in the command.
 * Linux's xe has no use for it in v6.12; the encoding is i915's (gt/intel_gpu_commands.h). The four-dword form,
 * polling, with an address in the context's own space, is the one a batch that is not privileged may use (in such
 * a batch the "global GTT" bits of this and of the store and copy commands are ignored).
 */
#define MI_SEMAPHORE_WAIT           (__MI_INSTR(0x1c) | XE_INSTR_NUM_DW(4))
#define   MI_SEMAPHORE_POLL         REG_BIT(15)
#define   MI_SEMAPHORE_SAD_EQ_SDD   (4u << 12)

/* Where the test's buffers go in its address space: a non-zero index at every level, tables shared and not. */
#define MEM_BASE            ((3ull << 39) | (5ull << 30))
#define MEM_BATCH_ADDR      (MEM_BASE + 0x010000)
#define MEM_VIS_ADDR        (MEM_BASE + 0x020000)
#define MEM_SYS_ADDR        (MEM_BASE + 0x100000)
#define MEM_SYNC_ADDR       (MEM_BASE + 0x110000)
#define MEM_HOLE_ADDR       (MEM_BASE + 0x180000)       /* nothing mapped, in a table that maps other things */
#define MEM_HUGE_ADDR       (MEM_BASE + 4 * (u64)SZ_2M)
#define MEM_HIDDEN_ADDR     (MEM_BASE + 8 * (u64)SZ_2M)
#define MEM_BIG_ADDR        ((3ull << 39) | (8ull << 30))
#define MEM_FAR_HOLE_ADDR   ((7ull << 39) | 0x1000)     /* nothing mapped, and no table anywhere near */

#define MEM_BATCH_SIZE      SZ_64K
#define MEM_VIS_SIZE        SZ_64K
#define MEM_HUGE_SIZE       SZ_2M
#define MEM_HIDDEN_SIZE     (SZ_2M + 2 * SZ_64K)
#define MEM_SYS_SIZE        SZ_16K

/* the three batches share the batch buffer */
#define MEM_BATCH1_OFFSET   0x0000
#define MEM_BATCH2_OFFSET   0x1000
#define MEM_BATCH3_OFFSET   0x2000

/* What the test stores, and where each value is looked for afterwards. */
enum {
    MV_VIS_FIRST,           /* first dword of vis: read by the CPU through BAR 2 */
    MV_VIS_LAST,            /* last dword of vis */
    MV_HUGE_FIRST,          /* first dword of huge */
    MV_HUGE_LAST,           /* a dword in the last page of huge */
    MV_HIDDEN_FIRST,        /* in hidden's 2 MiB entry: copied by the GPU into sys */
    MV_HIDDEN_HUGE_LAST,    /* in the last page that entry maps */
    MV_HIDDEN_TAIL_FIRST,   /* the first of hidden's 64 KiB units */
    MV_HIDDEN_TAIL_SECOND,  /* the same place in the second: two units mapped to one piece of memory would show */
    MV_HIDDEN_LAST,         /* the last dword of hidden: the sixteenth entry of its last unit */
    MV_VIS_COPY,            /* vis's first dword as the GPU reads it back */
    MV_BIG_FIRST,
    MV_BIG_LAST,
    MV_SCRATCH_DONE,
    MV_REBIND_BEFORE,
    MV_REBIND_AFTER,
    MV_REBIND_HOLE,         /* stored at an address that had nothing mapped when the batch started */
    MV_COUNT
};

/* where in sys the GPU's copies land (each of its four pages gets at least one) */
#define SYS_HIDDEN_FIRST        0x0000
#define SYS_HIDDEN_HUGE_LAST    0x0004
#define SYS_BIG_FIRST           0x0008
#define SYS_BIG_LAST            0x000c
#define SYS_HOLE                0x0010
#define SYS_FAR_HOLE            0x0014
#define SYS_SCRATCH_DONE        0x0018
#define SYS_REBIND_HOLE         0x001c
#define SYS_HIDDEN_TAIL_FIRST   0x1000
#define SYS_HIDDEN_TAIL_SECOND  0x1004
#define SYS_HIDDEN_LAST         0x2ffc
#define SYS_VIS_COPY            0x3000

#define MEM_VIS_REBIND_OFFSET   0x100
#define MEM_HOLE_REBIND_OFFSET  0x200

static u32 mem_value(const struct xe_memtest *m, unsigned int which)
{
    return (m->seed << 8) | (which + 1);
}

static u32 mem_rd32(const void *cpu, u64 offset)
{
    return *(const volatile u32 *)(const void *)((const u8 *)cpu + offset);
}

static void mem_wr32(void *cpu, u64 offset, u32 value)
{
    *(volatile u32 *)(void *)((u8 *)cpu + offset) = value;
}

static void memtest_free(struct xe_device *xe)
{
    struct xe_memtest *m = &xe->memtest;
    struct xe_bo **bos[] = { &m->batch, &m->vis, &m->huge, &m->hidden, &m->big, &m->sys, &m->spare, &m->sync };
    unsigned int i;

    if (m->batch_cpu)
        xe_bo_vunmap(xe, m->batch);
    if (m->vis_cpu)
        xe_bo_vunmap(xe, m->vis);
    if (m->huge_cpu)
        xe_bo_vunmap(xe, m->huge);
    if (m->spare_cpu)
        xe_bo_vunmap(xe, m->spare);
    m->batch_cpu = NULL;
    m->vis_cpu = m->huge_cpu = m->spare_cpu = NULL;
    for (i = 0; i < ARRAY_SIZE(bos); i++) {
        xe_bo_put(xe, *bos[i]);
        *bos[i] = NULL;
    }
}

/* Three qwords of a buffer, written through BAR 2 and read back once all three are written; then zeroed. */
static int mem_bar_test(struct xe_device *xe, const char *name, void *cpu, u64 size)
{
    struct xe_memtest *m = &xe->memtest;
    volatile u64 *p = cpu;
    const u64 at[3] = { 0, size / 16, size / 8 - 1 };
    unsigned int i;

    for (i = 0; i < 3; i++)
        p[at[i]] = 0xa5c3000000000000ull ^ ((u64)m->seed << 20) ^ (at[i] * 8 + i);
    for (i = 0; i < 3; i++) {
        const u64 want = 0xa5c3000000000000ull ^ ((u64)m->seed << 20) ^ (at[i] * 8 + i);
        const u64 got = p[at[i]];

        if (got != want) {
            xe_err(xe, "BAR 2: %s at offset %#llx reads %#llx after %#llx was written", name,
                   (unsigned long long)(at[i] * 8), (unsigned long long)got, (unsigned long long)want);
            return -XE_EIO;
        }
        m->bar_checks++;
    }
    for (i = 0; i < 3; i++)
        p[at[i]] = 0;
    return 0;
}

static void mem_zero(void *cpu, u64 offset, u64 size)
{
    volatile u64 *p = (volatile u64 *)(void *)((u8 *)cpu + offset);
    u64 i;

    for (i = 0; i < size / sizeof(u64); i++)
        p[i] = 0;
}

/* --- stage memory-objects ----------------------------------------------------------------------------------- */

int xe_gt_mem_objects(struct xe_device *xe)
{
    struct xe_memtest *m = &xe->memtest;
    const u32 reachable = XE_BO_FLAG_VRAM | XE_BO_FLAG_NEEDS_CPU_ACCESS;
    void *cpu = NULL;
    int ret;

    /* level 3 may have been told to leave its context in place; this level builds its own */
    gt_context_release(xe);
    memset(m, 0, sizeof(*m));
    m->seed = ((u32)xe_os_time_us() & 0x00ffffffu) | 1;
    m->scratch = !xe->opt.mem_no_scratch;

    xe_os_checkpoint(xe->os, "memory: video memory manager");
    ret = xe_ttm_vram_mgr_init(xe);
    if (ret)
        goto err;

    xe_os_checkpoint(xe->os, "memory: buffers in video memory and in system memory");
    ret = xe_bo_create(xe, MEM_BATCH_SIZE, reachable, &m->batch);
    if (!ret)
        ret = xe_bo_create(xe, MEM_VIS_SIZE, reachable, &m->vis);
    if (!ret)
        ret = xe_bo_create(xe, MEM_VIS_SIZE, reachable, &m->spare);
    if (!ret)
        ret = xe_bo_create(xe, MEM_HUGE_SIZE, reachable, &m->huge);
    if (!ret)
        ret = xe_bo_create(xe, MEM_HIDDEN_SIZE, XE_BO_FLAG_VRAM, &m->hidden);
    if (!ret && xe->opt.mem_big_mb)
        ret = xe_bo_create(xe, (u64)xe->opt.mem_big_mb << 20, XE_BO_FLAG_VRAM, &m->big);
    if (!ret)
        ret = xe_bo_create(xe, MEM_SYS_SIZE, XE_BO_FLAG_SYSTEM, &m->sys);
    if (!ret)
        ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM, &m->sync);
    if (ret) {
        xe_err(xe, "could not create the memory test's buffers (error %d)", -ret);
        goto err;
    }
    m->hidden_beyond_bar = m->hidden->vram_offset >= xe->vram.cpu_visible;

    xe_os_checkpoint(xe->os, "memory: map the reachable buffers through BAR 2, write and read back");
    ret = xe_bo_vmap(xe, m->batch, &cpu);
    m->batch_cpu = cpu;
    if (!ret) {
        ret = xe_bo_vmap(xe, m->vis, &cpu);
        m->vis_cpu = cpu;
    }
    if (!ret) {
        ret = xe_bo_vmap(xe, m->spare, &cpu);
        m->spare_cpu = cpu;
    }
    if (!ret) {
        ret = xe_bo_vmap(xe, m->huge, &cpu);
        m->huge_cpu = cpu;
    }
    if (ret) {
        xe_err(xe, "could not map a buffer in video memory through BAR 2 (error %d)", -ret);
        goto err;
    }
    ret = mem_bar_test(xe, "the batch buffer", m->batch_cpu, m->batch->size);
    if (!ret)
        ret = mem_bar_test(xe, "a 64 KiB buffer", m->vis_cpu, m->vis->size);
    if (!ret)
        ret = mem_bar_test(xe, "the spare 64 KiB buffer", m->spare_cpu, m->spare->size);
    if (!ret)
        ret = mem_bar_test(xe, "the 2 MiB buffer", m->huge_cpu, m->huge->size);
    if (ret)
        goto err;

    /* video memory holds whatever was there: what the test reads later starts out as zero */
    mem_zero(m->batch_cpu, 0, m->batch->size);
    mem_zero(m->vis_cpu, 0, m->vis->size);
    mem_zero(m->spare_cpu, 0, m->spare->size);
    mem_zero(m->huge_cpu, 0, SZ_4K);
    mem_zero(m->huge_cpu, m->huge->size - SZ_4K, SZ_4K);

    m->objects_ok = true;
    xe_info(xe, "memory test buffers, by offset in video memory: batch %#llx, 64 KiB %#llx and %#llx, 2 MiB %#llx "
            "(all reachable through BAR 2: %u qwords written and read back); %llu KiB at %#llx, %s",
            (unsigned long long)m->batch->vram_offset, (unsigned long long)m->vis->vram_offset,
            (unsigned long long)m->spare->vram_offset, (unsigned long long)m->huge->vram_offset, m->bar_checks,
            (unsigned long long)(m->hidden->size >> 10), (unsigned long long)m->hidden->vram_offset,
            m->hidden_beyond_bar ? "beyond what BAR 2 reaches" : "which BAR 2 reaches too (the BAR covers all of it)");
    if (m->big)
        xe_info(xe, "memory test: also %llu MiB at %#llx", (unsigned long long)(m->big->size >> 20),
                (unsigned long long)m->big->vram_offset);
    return 0;

err:
    memtest_free(xe);
    return ret;
}

/* --- stage memory-bind -------------------------------------------------------------------------------------- */

/* Does the entry the driver's tables hold for addr sit at the level, and carry the bits, the test means it to? */
static bool mem_entry_is(struct xe_device *xe, const char *what, u64 addr, unsigned int want_level, u64 set, u64 clear)
{
    unsigned int level = 0;
    const u64 entry = xe_pt_lookup(xe->vm, addr, &level);

    if (level == want_level && (entry & set) == set && !(entry & clear))
        return true;
    xe_err(xe, "the page tables map %s (%#llx) with entry %#llx at level %u; level %u with bits %#llx set and %#llx "
           "clear was intended", what, (unsigned long long)addr, (unsigned long long)entry, level, want_level,
           (unsigned long long)set, (unsigned long long)clear);
    return false;
}

int xe_gt_mem_bind(struct xe_device *xe)
{
    struct xe_memtest *m = &xe->memtest;
    struct xe_vm *vm;
    const u64 present = XE_PAGE_PRESENT, dm = XE_PPGTT_PTE_DM, ps = XE_PDE_PS_2M;
    bool ok = true;
    int ret;

    m->batch_addr = MEM_BATCH_ADDR;
    m->vis_addr = MEM_VIS_ADDR;
    m->huge_addr = MEM_HUGE_ADDR;
    m->hidden_addr = MEM_HIDDEN_ADDR;
    m->big_addr = MEM_BIG_ADDR;
    m->sys_addr = MEM_SYS_ADDR;
    m->sync_addr = MEM_SYNC_ADDR;
    m->hole_addr = MEM_HOLE_ADDR;
    m->far_hole_addr = MEM_FAR_HOLE_ADDR;

    xe_os_checkpoint(xe->os, m->scratch ? "memory: address space with scratch (root and scratch tables)" :
                                          "memory: address space (root table)");
    ret = xe_vm_create(xe, m->scratch ? XE_VM_FLAG_SCRATCH_PAGE : 0, &xe->vm);
    if (ret)
        goto err;
    vm = xe->vm;

    xe_os_checkpoint(xe->os, "memory: map the buffers with 4 KiB, 64 KiB and 2 MiB entries");
    /*
     * Read-write, although a batch is only read: i915 keeps read-only entries off on this hardware generation
     * (gen8_ppgtt_create: "Gen12 has inherited the same read-only fault issue from gen11").
     */
    ret = xe_vm_bind(xe, vm, m->batch_addr, m->batch, 0, m->batch->size,
                     xe->opt.mem_ro_batch ? XE_VMA_READ_ONLY : 0);
    if (!ret)
        ret = xe_vm_bind(xe, vm, m->vis_addr, m->vis, 0, m->vis->size, 0);
    if (!ret)
        ret = xe_vm_bind(xe, vm, m->sys_addr, m->sys, 0, m->sys->size, 0);
    if (!ret)
        ret = xe_vm_bind(xe, vm, m->sync_addr, m->sync, 0, m->sync->size, 0);
    if (!ret)
        ret = xe_vm_bind(xe, vm, m->huge_addr, m->huge, 0, m->huge->size, 0);
    if (!ret)
        ret = xe_vm_bind(xe, vm, m->hidden_addr, m->hidden, 0, m->hidden->size, 0);
    if (!ret && m->big)
        ret = xe_vm_bind(xe, vm, m->big_addr, m->big, 0, m->big->size, 0);
    if (ret) {
        xe_err(xe, "could not map the memory test's buffers (error %d)", -ret);
        goto err;
    }

    /* the tables as written, before the card is asked to walk them */
    ok &= mem_entry_is(xe, "the batch", m->batch_addr, 0,
                       present | dm | XE_PTE_PS64 | (xe->opt.mem_ro_batch ? 0 : XE_PAGE_RW),
                       XE_PTE_NULL | (xe->opt.mem_ro_batch ? XE_PAGE_RW : 0));
    ok &= mem_entry_is(xe, "the 64 KiB buffer", m->vis_addr + 0xf000, 0, present | dm | XE_PTE_PS64 | XE_PAGE_RW,
                       XE_PTE_NULL);
    ok &= mem_entry_is(xe, "system memory", m->sys_addr + 0x3000, 0, present | XE_PAGE_RW, dm | XE_PTE_NULL);
    ok &= mem_entry_is(xe, "the 2 MiB buffer", m->huge_addr + 0x1ff000, 1, present | dm | ps | XE_PAGE_RW,
                       XE_PTE_NULL);
    ok &= mem_entry_is(xe, "the hidden buffer", m->hidden_addr, 1, present | dm | ps | XE_PAGE_RW, XE_PTE_NULL);
    ok &= mem_entry_is(xe, "the hidden buffer's tail", m->hidden_addr + SZ_2M + 0x1f000, 0,
                       present | dm | XE_PTE_PS64 | XE_PAGE_RW, XE_PTE_NULL);
    if (m->big && m->big->size >= SZ_1G)
        ok &= mem_entry_is(xe, "the large buffer", m->big_addr, 2, present | dm | XE_PDPE_PS_1G | XE_PAGE_RW,
                           XE_PTE_NULL);
    if (m->scratch) {
        ok &= mem_entry_is(xe, "an unmapped address", m->hole_addr, 0, present | XE_PTE_NULL, 0);
        ok &= mem_entry_is(xe, "a far unmapped address", m->far_hole_addr, XE_VM_MAX_LEVEL, present, XE_PTE_NULL);
    } else {
        ok &= mem_entry_is(xe, "an unmapped address", m->hole_addr, 0, 0, present);
        ok &= mem_entry_is(xe, "a far unmapped address", m->far_hole_addr, XE_VM_MAX_LEVEL, 0, present);
    }
    if (!ok) {
        ret = -XE_EIO;
        goto err;
    }

    xe_os_checkpoint(xe->os, "memory: context on the address space");
    ret = xe_exec_queue_create(xe, rcs0(xe), vm, SELFTEST_QUEUE_FLAGS, &xe->q);
    if (ret)
        goto err;

    m->bind_ok = true;
    m->invalidations = vm->invalidations;
    xe_info(xe, "address space%s: %u page tables in video memory (root at %#llx), %u mappings; entries: %u of 4 KiB, "
            "%u units of 64 KiB, %u of 2 MiB, %u of 1 GiB; %u range invalidation(s) acknowledged by the GuC",
            m->scratch ? " with scratch" : "", vm->tables, (unsigned long long)vm->root->dpa, vm->nvmas,
            vm->ptes_4k, vm->ptes_64k, vm->ptes_2m, vm->ptes_1g, vm->invalidations);
    return 0;

err:
    gt_context_release(xe);
    return ret;
}

/* --- jobs --------------------------------------------------------------------------------------------------- */

static bool mem_job_done(struct xe_device *xe, void *arg)
{
    const struct xe_exec_queue *q = xe->q;

    (void)arg;
    if ((q->state & EXEC_QUEUE_STATE_RESET) || xe->guc.ct.fast_req_failures)
        return true;
    return xe_lrc_seqno(&q->lrc) == q->wait_seqno && !(q->state & EXEC_QUEUE_STATE_PENDING_ENABLE);
}

/* Puts one job that runs the batch at batch_addr into the context's ring and has the GuC schedule it. */
static int mem_job_start(struct xe_device *xe, u64 batch_addr, const char *checkpoint)
{
    struct xe_memtest *m = &xe->memtest;
    struct xe_exec_queue *q = xe->q;
    int ret;

    if (!(q->state & EXEC_QUEUE_STATE_REGISTERED)) {
        xe_os_checkpoint(xe->os, "memory: register the context with the GuC");
        ret = xe_guc_submit_register(xe, q);
        if (ret)
            return ret;
    }
    q->wait_seqno = q->lrc.next_seqno++;
    xe_ring_ops_emit_job(xe, q, batch_addr, q->wait_seqno);

    xe_os_checkpoint(xe->os, checkpoint);
    m->job_start_us = xe_os_time_us();
    ret = xe_guc_submit_exec_queue(xe, q);
    if (ret)
        xe_gt_job_log_state(xe, q, "could not submit");
    return ret;
}

static int mem_job_finish(struct xe_device *xe, const char *what, u32 *exec_us)
{
    struct xe_memtest *m = &xe->memtest;
    struct xe_exec_queue *q = xe->q;
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : BATCH_TIMEOUT_MS;
    int ret;

    ret = xe_guc_ct_wait(xe, mem_job_done, NULL, timeout_ms * 1000, XE_WAIT_G2H | XE_WAIT_JOB);
    *exec_us = (u32)(xe_os_time_us() - m->job_start_us);

    if (xe->guc.ct.fast_req_failures) {
        xe_err(xe, "%s: the GuC refused a request (error %#x hint %#x)", what, xe->guc.ct.last_error,
               xe->guc.ct.last_hint);
        ret = -XE_EPROTO;
    } else if (q->state & EXEC_QUEUE_STATE_RESET) {
        xe_err(xe, "%s: the context was reset instead of completing (a fault in its address space, or a command "
               "the engine does not take)", what);
        ret = -XE_EIO;
    } else if (ret == -XE_ETIMEDOUT) {
        xe_err(xe, "%s: job %u did not complete within %u ms (started: %u, finished: %u)", what, q->wait_seqno,
               timeout_ms, xe_lrc_start_seqno(&q->lrc), xe_lrc_seqno(&q->lrc));
    }
    if (ret)
        xe_gt_job_log_state(xe, q, what);
    else
        m->jobs++;
    return ret;
}

static void mem_check(struct xe_device *xe, unsigned int which, u32 want, u32 got, const char *where)
{
    struct xe_memtest *m = &xe->memtest;

    m->expect[which] = want;
    m->got[which] = got;
    m->checks++;
    if (got == want)
        return;
    m->mismatches++;
    xe_err(xe, "memory test: %s holds %#x, the batch stored %#x", where, got, want);
}

static u32 *emit_sdi(u32 *cs, u64 addr, u32 value)
{
    *cs++ = MI_STORE_DATA_IMM | MI_SDI_NUM_DW(1);
    *cs++ = lower_32_bits(addr);
    *cs++ = upper_32_bits(addr);
    *cs++ = value;
    return cs;
}

static u32 *emit_copy(u32 *cs, u64 dst, u64 src)
{
    *cs++ = MI_COPY_MEM_MEM;
    *cs++ = lower_32_bits(dst);
    *cs++ = upper_32_bits(dst);
    *cs++ = lower_32_bits(src);
    *cs++ = upper_32_bits(src);
    return cs;
}

/* Writes a batch into the batch buffer (video memory, through BAR 2) and checks that it is there. */
static int mem_batch_write(struct xe_device *xe, u32 offset, const u32 *dw, u32 count)
{
    struct xe_memtest *m = &xe->memtest;
    volatile u32 *out = (volatile u32 *)(void *)((u8 *)(void *)m->batch_cpu + offset);
    u32 i;

    for (i = 0; i < count; i++)
        out[i] = dw[i];
    for (i = 0; i < count; i++) {
        if (out[i] != dw[i]) {
            xe_err(xe, "the batch did not read back from video memory as written (dword %u)", i);
            return -XE_EIO;
        }
    }
    return 0;
}

/* --- stage memory-batch ------------------------------------------------------------------------------------- */

int xe_gt_mem_batch(struct xe_device *xe)
{
    struct xe_memtest *m = &xe->memtest;
    const u64 hidden = m->hidden_addr, sys = m->sys_addr;
    u32 dw[96], *cs = dw;
    const void *sys_cpu = m->sys->vaddr;
    int ret;

    cs = emit_sdi(cs, m->vis_addr, mem_value(m, MV_VIS_FIRST));
    cs = emit_sdi(cs, m->vis_addr + MEM_VIS_SIZE - 4, mem_value(m, MV_VIS_LAST));
    cs = emit_sdi(cs, m->huge_addr, mem_value(m, MV_HUGE_FIRST));
    cs = emit_sdi(cs, m->huge_addr + MEM_HUGE_SIZE - SZ_4K + 8, mem_value(m, MV_HUGE_LAST));
    cs = emit_sdi(cs, hidden + 8, mem_value(m, MV_HIDDEN_FIRST));
    cs = emit_sdi(cs, hidden + SZ_2M - SZ_4K + 16, mem_value(m, MV_HIDDEN_HUGE_LAST));
    cs = emit_sdi(cs, hidden + SZ_2M, mem_value(m, MV_HIDDEN_TAIL_FIRST));
    cs = emit_sdi(cs, hidden + SZ_2M + SZ_64K, mem_value(m, MV_HIDDEN_TAIL_SECOND));
    cs = emit_sdi(cs, hidden + MEM_HIDDEN_SIZE - 4, mem_value(m, MV_HIDDEN_LAST));
    if (m->big) {
        cs = emit_sdi(cs, m->big_addr, mem_value(m, MV_BIG_FIRST));
        cs = emit_sdi(cs, m->big_addr + m->big->size - SZ_4K, mem_value(m, MV_BIG_LAST));
    }
    /* what the CPU cannot see is copied, by the GPU, to where it can */
    cs = emit_copy(cs, sys + SYS_HIDDEN_FIRST, hidden + 8);
    cs = emit_copy(cs, sys + SYS_HIDDEN_HUGE_LAST, hidden + SZ_2M - SZ_4K + 16);
    cs = emit_copy(cs, sys + SYS_HIDDEN_TAIL_FIRST, hidden + SZ_2M);
    cs = emit_copy(cs, sys + SYS_HIDDEN_TAIL_SECOND, hidden + SZ_2M + SZ_64K);
    cs = emit_copy(cs, sys + SYS_HIDDEN_LAST, hidden + MEM_HIDDEN_SIZE - 4);
    cs = emit_copy(cs, sys + SYS_VIS_COPY, m->vis_addr);
    if (m->big) {
        cs = emit_copy(cs, sys + SYS_BIG_FIRST, m->big_addr);
        cs = emit_copy(cs, sys + SYS_BIG_LAST, m->big_addr + m->big->size - SZ_4K);
    }
    *cs++ = MI_BATCH_BUFFER_END;

    ret = mem_batch_write(xe, MEM_BATCH1_OFFSET, dw, (u32)(cs - dw));
    if (ret)
        goto err;

    ret = xe_gt_fw_get(xe);
    if (ret)
        goto err;
    ret = mem_job_start(xe, m->batch_addr + MEM_BATCH1_OFFSET,
                        "memory: run the batch from video memory, wait for it");
    if (!ret)
        ret = mem_job_finish(xe, "memory batch", &m->exec_us[0]);
    xe_gt_fw_put(xe);
    if (ret)
        goto err;

    mem_check(xe, MV_VIS_FIRST, mem_value(m, MV_VIS_FIRST), mem_rd32(m->vis_cpu, 0),
              "the 64 KiB buffer's first dword (read through BAR 2)");
    mem_check(xe, MV_VIS_LAST, mem_value(m, MV_VIS_LAST), mem_rd32(m->vis_cpu, MEM_VIS_SIZE - 4),
              "the 64 KiB buffer's last dword (read through BAR 2)");
    mem_check(xe, MV_HUGE_FIRST, mem_value(m, MV_HUGE_FIRST), mem_rd32(m->huge_cpu, 0),
              "the 2 MiB buffer's first dword (read through BAR 2)");
    mem_check(xe, MV_HUGE_LAST, mem_value(m, MV_HUGE_LAST), mem_rd32(m->huge_cpu, MEM_HUGE_SIZE - SZ_4K + 8),
              "the 2 MiB buffer's last page (read through BAR 2)");
    mem_check(xe, MV_HIDDEN_FIRST, mem_value(m, MV_HIDDEN_FIRST), mem_rd32(sys_cpu, SYS_HIDDEN_FIRST),
              "the hidden buffer's first page (copied by the GPU)");
    mem_check(xe, MV_HIDDEN_HUGE_LAST, mem_value(m, MV_HIDDEN_HUGE_LAST), mem_rd32(sys_cpu, SYS_HIDDEN_HUGE_LAST),
              "the last page of the hidden buffer's 2 MiB entry (copied by the GPU)");
    mem_check(xe, MV_HIDDEN_TAIL_FIRST, mem_value(m, MV_HIDDEN_TAIL_FIRST), mem_rd32(sys_cpu, SYS_HIDDEN_TAIL_FIRST),
              "the hidden buffer's first 64 KiB unit (copied by the GPU)");
    mem_check(xe, MV_HIDDEN_TAIL_SECOND, mem_value(m, MV_HIDDEN_TAIL_SECOND),
              mem_rd32(sys_cpu, SYS_HIDDEN_TAIL_SECOND), "the hidden buffer's second 64 KiB unit (copied by the GPU)");
    mem_check(xe, MV_HIDDEN_LAST, mem_value(m, MV_HIDDEN_LAST), mem_rd32(sys_cpu, SYS_HIDDEN_LAST),
              "the hidden buffer's last dword (copied by the GPU)");
    mem_check(xe, MV_VIS_COPY, mem_value(m, MV_VIS_FIRST), mem_rd32(sys_cpu, SYS_VIS_COPY),
              "the 64 KiB buffer's first dword as the GPU read it");
    if (m->big) {
        mem_check(xe, MV_BIG_FIRST, mem_value(m, MV_BIG_FIRST), mem_rd32(sys_cpu, SYS_BIG_FIRST),
                  "the large buffer's first page (copied by the GPU)");
        mem_check(xe, MV_BIG_LAST, mem_value(m, MV_BIG_LAST), mem_rd32(sys_cpu, SYS_BIG_LAST),
                  "the large buffer's last page (copied by the GPU)");
    }
    if (m->mismatches) {
        ret = -XE_EIO;
        goto err;
    }

    m->batch_ok = true;
    xe_info(xe, "the GPU ran a batch from video memory and wrote and read every buffer: %u values correct (64 KiB and "
            "2 MiB entries%s, video memory %s, system memory), %u us after submission", m->checks,
            m->big && m->big->size >= SZ_1G ? ", 1 GiB entries" : "",
            m->hidden_beyond_bar ? "within and beyond BAR 2" : "within BAR 2", m->exec_us[0]);
    return 0;

err:
    gt_context_release(xe);
    return ret;
}

/* --- stage memory-scratch ----------------------------------------------------------------------------------- */

/*
 * In an address space with scratch, an address nothing is mapped at must swallow a write and read as zero, both
 * where a table exists around it and where none does.
 */
int xe_gt_mem_scratch(struct xe_device *xe)
{
    struct xe_memtest *m = &xe->memtest;
    const u64 sys = m->sys_addr;
    const u32 before = m->mismatches;
    u32 dw[32], *cs = dw;
    void *sys_cpu = m->sys->vaddr;
    int ret;

    if (!m->scratch) {
        xe_info(xe, "scratch not tested: the address space was made without it (mem-no-scratch)");
        return 0;
    }

    /* something that is not zero where the GPU is to put the zeroes it reads */
    mem_wr32(sys_cpu, SYS_HOLE, 0x5c5c5c5c);
    mem_wr32(sys_cpu, SYS_FAR_HOLE, 0x5c5c5c5c);

    cs = emit_sdi(cs, m->hole_addr, 0xbad0bad0);
    cs = emit_sdi(cs, m->far_hole_addr, 0xbad0bad1);
    cs = emit_copy(cs, sys + SYS_HOLE, m->hole_addr);
    cs = emit_copy(cs, sys + SYS_FAR_HOLE, m->far_hole_addr);
    cs = emit_sdi(cs, sys + SYS_SCRATCH_DONE, mem_value(m, MV_SCRATCH_DONE));
    *cs++ = MI_BATCH_BUFFER_END;

    ret = mem_batch_write(xe, MEM_BATCH2_OFFSET, dw, (u32)(cs - dw));
    if (ret)
        goto err;
    ret = xe_gt_fw_get(xe);
    if (ret)
        goto err;
    ret = mem_job_start(xe, m->batch_addr + MEM_BATCH2_OFFSET,
                        "memory: run a batch that writes and reads unmapped addresses, wait for it");
    if (!ret)
        ret = mem_job_finish(xe, "scratch batch", &m->exec_us[1]);
    xe_gt_fw_put(xe);
    if (ret)
        goto err;

    mem_check(xe, MV_SCRATCH_DONE, mem_value(m, MV_SCRATCH_DONE), mem_rd32(sys_cpu, SYS_SCRATCH_DONE),
              "the marker after the unmapped accesses");
    m->checks += 2;
    if (mem_rd32(sys_cpu, SYS_HOLE)) {
        m->mismatches++;
        xe_err(xe, "memory test: an unmapped address read as %#x after a write to it; zero was expected",
               mem_rd32(sys_cpu, SYS_HOLE));
    }
    if (mem_rd32(sys_cpu, SYS_FAR_HOLE)) {
        m->mismatches++;
        xe_err(xe, "memory test: a far unmapped address read as %#x after a write to it; zero was expected",
               mem_rd32(sys_cpu, SYS_FAR_HOLE));
    }
    if (m->mismatches != before) {
        ret = -XE_EIO;
        goto err;
    }
    m->scratch_ok = true;
    xe_info(xe, "unmapped addresses swallow writes and read as zero, %u us after submission", m->exec_us[1]);
    return 0;

err:
    gt_context_release(xe);
    return ret;
}

/* --- stage memory-rebind ------------------------------------------------------------------------------------ */

static bool mem_batch_at_wait(struct xe_device *xe, void *arg)
{
    const struct xe_exec_queue *q = xe->q;

    (void)arg;
    if ((q->state & EXEC_QUEUE_STATE_RESET) || xe->guc.ct.fast_req_failures)
        return true;
    return mem_rd32(xe->memtest.sync->vaddr, 0) == 1;
}

/*
 * A batch stores through an address, tells the CPU and waits; the CPU replaces what is mapped at that address
 * (unmap, range invalidation through the GuC, map another buffer) and lets the batch go on; the batch stores
 * through the same address again. The second store must land in the new buffer: the engine had the old translation
 * cached and in use, and only the invalidation takes it away.
 *
 * With scratch the batch also reads an unmapped address before it waits, so that the engine has cached that
 * nothing is there; the CPU maps a buffer at it meanwhile, and the batch's store after the wait must land in that
 * buffer.
 */
int xe_gt_mem_rebind(struct xe_device *xe)
{
    struct xe_memtest *m = &xe->memtest;
    struct xe_vm *vm = xe->vm;
    const u64 target = m->vis_addr + MEM_VIS_REBIND_OFFSET, hole = m->hole_addr + MEM_HOLE_REBIND_OFFSET;
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : BATCH_TIMEOUT_MS;
    const u32 before = mem_value(m, MV_REBIND_BEFORE), after = mem_value(m, MV_REBIND_AFTER);
    const u32 at_hole = mem_value(m, MV_REBIND_HOLE);
    const u32 mismatches = m->mismatches, invalidations = vm->invalidations;
    u32 dw[40], *cs = dw;
    void *sync = m->sync->vaddr;
    int ret, ret2;

    BUILD_BUG_ON(MV_COUNT > XE_MEMTEST_VALUES);
    mem_wr32(sync, 0, 0);
    mem_wr32(sync, 4, 0);

    cs = emit_sdi(cs, target, before);
    if (m->scratch)
        cs = emit_copy(cs, m->sys_addr + SYS_REBIND_HOLE, hole);    /* the engine learns: nothing is mapped here */
    cs = emit_sdi(cs, m->sync_addr, 1);                 /* "I am at the wait" */
    *cs++ = MI_SEMAPHORE_WAIT | MI_SEMAPHORE_POLL | MI_SEMAPHORE_SAD_EQ_SDD;
    *cs++ = 1;                                          /* go on when the dword below holds this */
    *cs++ = lower_32_bits(m->sync_addr + 4);
    *cs++ = upper_32_bits(m->sync_addr + 4);
    cs = emit_sdi(cs, target, after);
    if (m->scratch)
        cs = emit_sdi(cs, hole, at_hole);
    *cs++ = MI_BATCH_BUFFER_END;

    ret = mem_batch_write(xe, MEM_BATCH3_OFFSET, dw, (u32)(cs - dw));
    if (ret)
        goto err;
    ret = xe_gt_fw_get(xe);
    if (ret)
        goto err;

    ret = mem_job_start(xe, m->batch_addr + MEM_BATCH3_OFFSET,
                        "memory: run a batch that stores, then waits for the CPU");
    if (ret)
        goto err_fw;
    /* a batch reaching its semaphore raises no interrupt: this wait polls at every level */
    ret = xe_guc_ct_wait(xe, mem_batch_at_wait, NULL, timeout_ms * 1000, XE_WAIT_POLL);
    if (ret || mem_rd32(sync, 0) != 1) {
        xe_err(xe, "rebind: the batch did not reach its wait within %u ms", timeout_ms);
        xe_gt_job_log_state(xe, xe->q, "batch did not reach its wait");
        ret = ret ? ret : -XE_EIO;
        goto err_fw;
    }
    mem_check(xe, MV_REBIND_BEFORE, before, mem_rd32(m->vis_cpu, MEM_VIS_REBIND_OFFSET),
              "the 64 KiB buffer, before its address is given to another buffer");

    xe_os_checkpoint(xe->os, xe->opt.mem_no_inval ?
                     "memory: replace the mapping under the waiting batch WITHOUT invalidation (mem-no-inval)" :
                     "memory: replace the mapping under the waiting batch (unmap, invalidate, map)");
    ret = xe_vm_unbind(xe, vm, m->vis_addr, m->vis->size);
    if (!ret)
        ret = xe_vm_bind(xe, vm, m->vis_addr, m->spare, 0, m->spare->size, 0);
    /* and the buffer that was just unmapped goes where nothing was */
    if (!ret && m->scratch)
        ret = xe_vm_bind(xe, vm, m->hole_addr, m->vis, 0, m->vis->size, 0);
    if (ret)
        xe_err(xe, "rebind: could not replace the mapping (error %d)", -ret);

    /* the batch is let go whatever happened, so that it does not sit on the engine */
    xe_os_checkpoint(xe->os, "memory: let the batch go on, wait for it");
    mem_wr32(sync, 4, 1);
    ret2 = mem_job_finish(xe, "rebind batch", &m->exec_us[2]);
    if (!ret)
        ret = ret2;
    if (ret)
        goto err_fw;
    xe_gt_fw_put(xe);

    mem_check(xe, MV_REBIND_AFTER, after, mem_rd32(m->spare_cpu, MEM_VIS_REBIND_OFFSET),
              "the buffer newly mapped at the address");
    m->checks++;
    if (mem_rd32(m->vis_cpu, MEM_VIS_REBIND_OFFSET) != before) {
        m->mismatches++;
        xe_err(xe, "memory test: the buffer that was unmapped holds %#x: the GPU wrote through a mapping that was "
               "no longer there (a stale translation)", mem_rd32(m->vis_cpu, MEM_VIS_REBIND_OFFSET));
    }
    if (m->scratch)
        mem_check(xe, MV_REBIND_HOLE, at_hole, mem_rd32(m->vis_cpu, MEM_HOLE_REBIND_OFFSET),
                  "the buffer mapped where nothing was when the batch started");
    if (m->mismatches != mismatches) {
        ret = -XE_EIO;
        goto err;
    }

    m->rebind_ok = true;
    m->invalidations = vm->invalidations;
    xe_info(xe, "a mapping was replaced%s under a running batch and the GPU followed: %u range invalidation(s) "
            "acknowledged by the GuC, the old buffer untouched, the new one written; memory test done, %u values "
            "correct in %u jobs", m->scratch ? ", and one made where there was none," : "",
            vm->invalidations - invalidations, m->checks, m->jobs);
    if (!xe->opt.mem_keep)
        gt_context_release(xe);
    return 0;

err_fw:
    xe_gt_fw_put(xe);
err:
    gt_context_release(xe);
    return ret;
}

/* --- level 5: the copy engine ------------------------------------------------------------------------------- */

/* --- stage engine-bcs0 -------------------------------------------------------------------------------------- */

int xe_gt_copy_engine_setup(struct xe_device *xe)
{
    struct xe_hw_engine *hwe = bcs0(xe);
    int ret;

    /* level 4 may have been told to leave its test in place; this level builds its own */
    gt_context_release(xe);

    if (!hwe->name) {
        xe_err(xe, "this card has no copy engine%s", xe->opt.only_rcs ? " (only-rcs leaves it out)" : "");
        return -XE_ENODEV;
    }
    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;
    ret = xe_hw_engine_init(xe, hwe);
    if (!ret)
        xe_hw_engine_log_state(xe, hwe, "set up");
    xe_gt_fw_put(xe);
    return ret;
}

/* --- stage copy-batch --------------------------------------------------------------------------------------- */

static void copytest_free(struct xe_device *xe)
{
    struct xe_copytest *c = &xe->copytest;
    unsigned int i;

    for (i = 0; i < 2; i++) {
        xe_gt_exec_queue_release(xe, c->q[i]);
        c->q[i] = NULL;
        xe_bo_put(xe, c->batch[i]);
        xe_bo_put(xe, c->target[i]);
        c->batch[i] = c->target[i] = NULL;
    }
}

/*
 * Two contexts handed to the GuC at once, one on the render engine and one on the copy engine, both in the global
 * GTT (the way Linux runs its own first jobs on every engine). Each runs a batch that stores a value into a host
 * page. The copy engine's ring holds Linux's commands for an engine without a 3D pipeline. What the GuC then says
 * about each context must be matched to the right one by its ID.
 */
int xe_gt_copy_batch(struct xe_device *xe)
{
    struct xe_copytest *c = &xe->copytest;
    struct xe_hw_engine *const engines[2] = { rcs0(xe), bcs0(xe) };
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : BATCH_TIMEOUT_MS;
    const u32 failures_before = xe->guc.ct.fast_req_failures;
    unsigned int i;
    u64 start;
    int ret;

    memset(c, 0, sizeof(*c));

    xe_os_checkpoint(xe->os, "copy-batch: two contexts in the global GTT, one per engine");
    for (i = 0; i < 2; i++) {
        u32 *cs;

        ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &c->batch[i]);
        if (!ret)
            ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &c->target[i]);
        if (!ret)
            ret = xe_exec_queue_create(xe, engines[i], NULL, SELFTEST_QUEUE_FLAGS, &c->q[i]);
        if (ret)
            goto err;

        c->value[i] = (0xC0B00000u + (i << 20)) | ((u32)xe_os_time_us() & 0x000fffffu);
        cs = c->batch[i]->vaddr;
        *cs++ = MI_STORE_DATA_IMM | MI_SDI_GGTT | MI_SDI_NUM_DW(1);
        *cs++ = c->target[i]->ggtt;
        *cs++ = 0;
        *cs++ = c->value[i];
        *cs++ = MI_BATCH_BUFFER_END;
    }

    ret = xe_gt_fw_get(xe);
    if (ret)
        goto err;

    xe_os_checkpoint(xe->os, "copy-batch: register both contexts with the GuC");
    for (i = 0; i < 2 && !ret; i++)
        ret = xe_guc_submit_register(xe, c->q[i]);
    if (ret)
        goto err_fw;

    for (i = 0; i < 2; i++) {
        c->seqno[i] = c->q[i]->lrc.next_seqno++;
        xe_ring_ops_emit_job(xe, c->q[i], c->batch[i]->ggtt, c->seqno[i]);
    }

    xe_os_checkpoint(xe->os, "copy-batch: enable scheduling for both (the GuC runs them), wait for the two writes");
    start = xe_os_time_us();
    for (i = 0; i < 2 && !ret; i++)
        ret = xe_guc_submit_exec_queue(xe, c->q[i]);
    for (i = 0; i < 2 && !ret; i++) {
        ret = xe_guc_submit_job_wait(xe, c->q[i], c->seqno[i], failures_before, timeout_ms);
        c->result[i] = mem_rd32(c->target[i]->vaddr, 0);
        if (!ret && c->result[i] != c->value[i])
            ret = -XE_EIO;
        if (ret) {
            xe_err(xe, "%s: its target page holds %#x (the batch stores %#x); job %u: started %u, finished %u; "
                   "context %u in state %#x (error %d)", engines[i]->name, c->result[i], c->value[i], c->seqno[i],
                   xe_lrc_start_seqno(&c->q[i]->lrc), xe_lrc_seqno(&c->q[i]->lrc), c->q[i]->guc_id, c->q[i]->state,
                   -ret);
            xe_gt_job_log_state(xe, c->q[i], "batch did not complete");
        }
    }
    c->exec_us = (u32)(xe_os_time_us() - start);
    if (ret)
        goto err_fw;
    xe_gt_fw_put(xe);

    c->passed = true;
    xe_info(xe, "two contexts at once, GuC IDs %u (%s) and %u (%s): each engine executed its batch, %#x and %#x "
            "written to host memory, %u us after submission", c->q[0]->guc_id, engines[0]->name, c->q[1]->guc_id,
            engines[1]->name, c->result[0], c->result[1], c->exec_us);

    /* both are given back: the GuC confirms each by its ID */
    copytest_free(xe);
    return 0;

err_fw:
    xe_gt_fw_put(xe);
err:
    copytest_free(xe);
    return ret;
}

/* --- the migrate tests -------------------------------------------------------------------------------------- */

#define MIG_DEFAULT_SIZE_KB     10304u      /* 10 MiB + 64 KiB: passes of 8 MiB, 2 MiB and 64 KiB */
#define MIG_BATCH_SIZE          SZ_64K

/* where the test's buffers go in the render engine's address space */
#define MIG_BASE                ((5ull << 39) | (3ull << 30))
#define MIG_BATCH_ADDR          (MIG_BASE + 0x010000)
#define MIG_RES_ADDR            (MIG_BASE + 0x100000)
#define MIG_DIRTY_ADDR          ((5ull << 39) | (8ull << 30))
#define MIG_MID_ADDR            ((5ull << 39) | (16ull << 30))

static void migtest_free(struct xe_device *xe)
{
    struct xe_migtest *t = &xe->migtest;
    struct xe_bo **bos[] = { &t->probe, &t->batch, &t->res, &t->dirty, &t->src, &t->mid, &t->back, &t->fresh };
    unsigned int i;

    if (t->batch_cpu)
        xe_bo_vunmap(xe, t->batch);
    t->batch_cpu = NULL;
    for (i = 0; i < ARRAY_SIZE(bos); i++) {
        xe_bo_put(xe, *bos[i]);
        *bos[i] = NULL;
    }
}

/*
 * The dwords of a buffer the render engine writes and reads: three in each 64 KiB unit (its first, its last, and
 * one in a page between), for every unit of a buffer of up to 16 MiB and for evenly spaced ones, the last
 * included, of a larger one.
 */
static u32 mig_sample_count(u64 size)
{
    const u64 units = size / SZ_64K;

    return (u32)(units < XE_MIGTEST_MAX_SAMPLES / 3 ? units : XE_MIGTEST_MAX_SAMPLES / 3) * 3;
}

static u64 mig_sample_offset(const struct xe_migtest *t, u32 i)
{
    const u64 units = t->size / SZ_64K, groups = t->samples / 3, group = i / 3;
    const u64 unit = group + 1 == groups ? units - 1 : group * (units / groups);
    const u64 base = unit * SZ_64K;

    switch (i % 3) {
    case 0:
        return base;
    case 1:
        return base + SZ_64K - 4;
    default:
        return base + (1 + (t->seed + unit * 7) % 14) * SZ_4K + (((t->seed >> 4) + unit * 13) % 1024) * 4;
    }
}

static u32 mig_sample_value(const struct xe_migtest *t, u32 i)
{
    return (t->seed << 12) | (i + 1);
}

/* what the CPU fills system memory with: no dword of it is zero */
static u32 mig_pattern(const struct xe_migtest *t, u64 dword)
{
    return ((t->seed << 8) ^ ((u32)dword * 0x9e3779b1u)) | 1;
}

/* A batch for the render engine, written straight into video memory through BAR 2 and summed as it goes. */
struct test_bb {
    volatile u32 *cs;
    u32 len, max;
    u32 sum;
};

static void tbb_emit(struct test_bb *bb, u32 value)
{
    if (bb->len >= bb->max)
        return;
    bb->cs[bb->len++] = value;
    bb->sum = bb->sum * 31 + value;
}

static void tbb_sdi(struct test_bb *bb, u64 addr, u32 value)
{
    tbb_emit(bb, MI_STORE_DATA_IMM | MI_SDI_NUM_DW(1));
    tbb_emit(bb, lower_32_bits(addr));
    tbb_emit(bb, upper_32_bits(addr));
    tbb_emit(bb, value);
}

static void tbb_copy(struct test_bb *bb, u64 dst, u64 src)
{
    tbb_emit(bb, MI_COPY_MEM_MEM);
    tbb_emit(bb, lower_32_bits(dst));
    tbb_emit(bb, upper_32_bits(dst));
    tbb_emit(bb, lower_32_bits(src));
    tbb_emit(bb, upper_32_bits(src));
}

/* Did the batch arrive in video memory as written? */
static int tbb_finish(struct xe_device *xe, struct test_bb *bb)
{
    u32 sum = 0, i;

    tbb_emit(bb, MI_BATCH_BUFFER_END);
    if (bb->len >= bb->max)
        return -XE_E2BIG;
    for (i = 0; i < bb->len; i++)
        sum = sum * 31 + bb->cs[i];
    if (sum != bb->sum) {
        xe_err(xe, "a batch of %u dwords did not read back from video memory as written", bb->len);
        return -XE_EIO;
    }
    return 0;
}

/* Runs one batch in the test's render-engine context and waits for it. */
static int mig_render_job(struct xe_device *xe, const char *checkpoint, const char *what)
{
    struct xe_migtest *t = &xe->migtest;
    struct xe_exec_queue *q = xe->q;
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : BATCH_TIMEOUT_MS;
    const u32 failures_before = xe->guc.ct.fast_req_failures;
    int ret;

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;
    if (!(q->state & EXEC_QUEUE_STATE_REGISTERED)) {
        xe_os_checkpoint(xe->os, "migrate test: register the render engine's context with the GuC");
        ret = xe_guc_submit_register(xe, q);
    }
    if (!ret) {
        q->wait_seqno = q->lrc.next_seqno++;
        xe_ring_ops_emit_job(xe, q, t->batch_addr, q->wait_seqno);
        xe_os_checkpoint(xe->os, checkpoint);
        ret = xe_guc_submit_exec_queue(xe, q);
    }
    if (!ret)
        ret = xe_guc_submit_job_wait(xe, q, q->wait_seqno, failures_before, timeout_ms);
    if (ret) {
        xe_err(xe, "%s: the render engine's job %u did not complete (error %d; started: %u, finished: %u; context "
               "state %#x)", what, q->wait_seqno, -ret, xe_lrc_start_seqno(&q->lrc), xe_lrc_seqno(&q->lrc),
               q->state);
        xe_gt_job_log_state(xe, q, what);
    } else {
        t->jobs++;
    }
    xe_gt_fw_put(xe);
    return ret;
}

/*
 * Has the render engine copy every sample of the buffer mapped at addr into the results page, and compares each
 * with what it should be: its own value (zero == false), or zero. Returns the number that differ, or an error.
 */
static int mig_read_samples(struct xe_device *xe, u64 addr, bool zero, bool pattern, const char *checkpoint,
                            const char *what)
{
    struct xe_migtest *t = &xe->migtest;
    struct test_bb bb = { .cs = t->batch_cpu, .max = MIG_BATCH_SIZE / 4 };
    void *res = t->res->vaddr;
    int ret, wrong = 0;
    u32 i;

    /* something that is neither zero nor any sample where the GPU is to put what it reads */
    for (i = 0; i < t->samples; i++)
        mem_wr32(res, 4ull * i, 0x5c5c5c5c);
    for (i = 0; i < t->samples; i++)
        tbb_copy(&bb, t->res_addr + 4ull * i, addr + mig_sample_offset(t, i));
    ret = tbb_finish(xe, &bb);
    if (!ret)
        ret = mig_render_job(xe, checkpoint, what);
    if (ret)
        return ret;

    for (i = 0; i < t->samples; i++) {
        const u64 offset = mig_sample_offset(t, i);
        const u32 want = zero ? 0 : pattern ? mig_pattern(t, offset / 4) : mig_sample_value(t, i);
        const u32 got = mem_rd32(res, 4ull * i);

        t->checks++;
        if (got == want)
            continue;
        if (!wrong)
            xe_err(xe, "%s: offset %#llx of the buffer holds %#x, not %#x", what, (unsigned long long)offset, got,
                   want);
        wrong++;
    }
    t->mismatches += (u32)wrong;
    return wrong;
}

/* --- stage migrate-init ------------------------------------------------------------------------------------- */

/*
 * The copy engine's own context, and its first job: no blit yet, only a page-table entry written by the engine and
 * a store through it into a page of system memory (xe_migrate_probe).
 */
int xe_gt_migrate_setup(struct xe_device *xe)
{
    struct xe_migtest *t = &xe->migtest;
    const struct xe_migrate *m;
    int ret;

    memset(t, 0, sizeof(*t));
    t->seed = ((u32)xe_os_time_us() & 0x000fffffu) | 1;

    xe_os_checkpoint(xe->os, "migrate: the copy engine's address space, batch pool and context");
    ret = xe_migrate_init(xe);
    if (ret) {
        xe_err(xe, "could not make the copy engine's context (error %d)", -ret);
        return ret;
    }
    m = xe->migrate;

    ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM, &t->probe);
    if (ret)
        goto err;
    t->probe_value = 0x5eed0000u | (t->seed & 0xffff);
    ret = xe_migrate_probe(xe, t->probe, t->probe_value);
    t->probe_result = mem_rd32(t->probe->vaddr, 64);
    if (!ret && t->probe_result != t->probe_value) {
        xe_err(xe, "the copy engine's first job finished, but the page it was to store %#x into holds %#x: the "
               "entry it wrote into its own page tables was not used", t->probe_value, t->probe_result);
        ret = -XE_EIO;
    }
    if (ret)
        goto err;
    xe_bo_put(xe, t->probe);
    t->probe = NULL;

    t->probe_ok = true;
    xe_info(xe, "copy engine context (GuC ID %u): page tables in video memory at %#llx (root %#llx), batches at "
            "%#llx, video memory mapped from %#llx; its first job wrote a page-table entry and stored %#x through "
            "it, %u us after submission", m->q->guc_id, (unsigned long long)m->pt_bo->vram_offset,
            (unsigned long long)m->vm->root->dpa, (unsigned long long)m->bb_bo->vram_offset,
            (unsigned long long)(m->batch_base_ofs - m->bb_bo->vram_offset), t->probe_result, m->last_exec_us);
    return 0;

err:
    migtest_free(xe);
    /* a context whose first job did not work is not left on the card */
    xe_migrate_fini(xe);
    return ret;
}

/* --- stage migrate-clear ------------------------------------------------------------------------------------ */

/*
 * A buffer in video memory, beyond BAR 2 where the BAR is small, that the driver made for itself (so it holds
 * whatever was there). The render engine writes samples all over it and reads them back; the copy engine clears
 * it; the render engine reads the samples again: all must be zero.
 */
int xe_gt_migrate_clear(struct xe_device *xe)
{
    struct xe_migtest *t = &xe->migtest;
    const u64 size = ALIGN((u64)(xe->opt.mig_size_kb ? xe->opt.mig_size_kb : MIG_DEFAULT_SIZE_KB) << 10, (u64)SZ_64K);
    struct test_bb bb;
    void *cpu = NULL;
    u32 jobs_before, i;
    u64 start;
    int ret;

    t->size = size;
    t->samples = mig_sample_count(size);
    t->batch_addr = MIG_BATCH_ADDR;
    t->res_addr = MIG_RES_ADDR;
    t->dirty_addr = MIG_DIRTY_ADDR;
    t->mid_addr = MIG_MID_ADDR;

    xe_os_checkpoint(xe->os, "migrate test: buffers, and an address space and context for the render engine");
    ret = xe_bo_create(xe, MIG_BATCH_SIZE, XE_BO_FLAG_VRAM | XE_BO_FLAG_NEEDS_CPU_ACCESS, &t->batch);
    if (!ret)
        ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM, &t->res);
    if (!ret)
        ret = xe_bo_create(xe, size, XE_BO_FLAG_VRAM, &t->dirty);
    if (!ret) {
        ret = xe_bo_vmap(xe, t->batch, &cpu);
        t->batch_cpu = cpu;
    }
    if (!ret)
        ret = xe_vm_create(xe, 0, &xe->vm);
    if (!ret)
        ret = xe_vm_bind(xe, xe->vm, t->batch_addr, t->batch, 0, t->batch->size, 0);
    if (!ret)
        ret = xe_vm_bind(xe, xe->vm, t->res_addr, t->res, 0, t->res->size, 0);
    if (!ret)
        ret = xe_vm_bind(xe, xe->vm, t->dirty_addr, t->dirty, 0, t->dirty->size, 0);
    if (!ret)
        ret = xe_exec_queue_create(xe, rcs0(xe), xe->vm, SELFTEST_QUEUE_FLAGS, &xe->q);
    if (ret) {
        xe_err(xe, "could not set up the migrate test (error %d)", -ret);
        goto err;
    }
    t->dirty_beyond_bar = t->dirty->vram_offset >= xe->vram.cpu_visible;

    /* the render engine writes the samples, and reads back what it wrote */
    bb = (struct test_bb){ .cs = t->batch_cpu, .max = MIG_BATCH_SIZE / 4 };
    for (i = 0; i < t->samples; i++)
        tbb_sdi(&bb, t->dirty_addr + mig_sample_offset(t, i), mig_sample_value(t, i));
    ret = tbb_finish(xe, &bb);
    if (!ret)
        ret = mig_render_job(xe, "migrate test: the render engine writes samples into the buffer", "fill");
    if (ret)
        goto err;
    ret = mig_read_samples(xe, t->dirty_addr, false, false,
                           "migrate test: the render engine reads the samples back", "before the clear");
    if (ret) {
        ret = ret < 0 ? ret : -XE_EIO;
        goto err;
    }

    xe_os_checkpoint(xe->os, "migrate test: clear the buffer with the copy engine");
    jobs_before = xe->migrate->jobs;
    start = xe_os_time_us();
    ret = xe_migrate_clear(xe, t->dirty, XE_MIGRATE_CLEAR_FLAG_FULL);
    t->clear_us = (u32)(xe_os_time_us() - start);
    t->passes[0] = xe->migrate->jobs - jobs_before;
    if (ret) {
        xe_err(xe, "the copy engine could not clear the buffer (error %d)", -ret);
        goto err;
    }

    ret = mig_read_samples(xe, t->dirty_addr, true, false,
                           "migrate test: the render engine reads the samples of the cleared buffer",
                           "after the clear");
    if (ret) {
        if (ret > 0)
            xe_err(xe, "%d of %u samples of the cleared buffer are not zero", ret, t->samples);
        ret = ret < 0 ? ret : -XE_EIO;
        goto err;
    }

    t->clear_ok = true;
    xe_info(xe, "the copy engine cleared %llu KiB of video memory at %#llx (%s) in %u pass(es), %u us: %u samples "
            "the render engine wrote there read back as written before and as zero after%s",
            (unsigned long long)(size >> 10), (unsigned long long)t->dirty->vram_offset,
            t->dirty_beyond_bar ? "beyond what BAR 2 reaches" : "within BAR 2", t->passes[0], t->clear_us,
            t->samples, xe->opt.mig_no_ccs ? "; compression metadata left alone (mig-no-ccs)" : "");
    return 0;

err:
    gt_context_release(xe);
    return ret;
}

/* --- stage migrate-copy ------------------------------------------------------------------------------------- */

/*
 * System memory the CPU filled is copied into video memory and from there into other system memory, which the CPU
 * compares with the first. In between, the render engine reads samples of the copy in video memory through its
 * own page tables: a copy that went to the wrong place and came back from the same wrong place would otherwise
 * pass.
 */
int xe_gt_migrate_copy(struct xe_device *xe)
{
    struct xe_migtest *t = &xe->migtest;
    const u64 size = t->size, dwords = size / 4;
    u32 jobs_before, wrong = 0;
    u64 start, i;
    int ret;

    xe_os_checkpoint(xe->os, "migrate test: buffers in system memory and in video memory");
    ret = xe_bo_create(xe, size, XE_BO_FLAG_SYSTEM, &t->src);
    if (!ret)
        ret = xe_bo_create(xe, size, XE_BO_FLAG_SYSTEM, &t->back);
    if (!ret)
        ret = xe_bo_create(xe, size, XE_BO_FLAG_VRAM, &t->mid);
    if (!ret)
        ret = xe_vm_bind(xe, xe->vm, t->mid_addr, t->mid, 0, t->mid->size, 0);
    if (ret) {
        xe_err(xe, "could not set up the copy test (error %d)", -ret);
        goto err;
    }
    t->mid_beyond_bar = t->mid->vram_offset >= xe->vram.cpu_visible;
    for (i = 0; i < dwords; i++)
        ((u32 *)t->src->vaddr)[i] = mig_pattern(t, i);

    xe_os_checkpoint(xe->os, "migrate test: copy system memory to video memory");
    jobs_before = xe->migrate->jobs;
    start = xe_os_time_us();
    ret = xe_migrate_copy(xe, t->src, t->mid);
    t->copy_us[0] = (u32)(xe_os_time_us() - start);
    t->passes[1] = xe->migrate->jobs - jobs_before;
    if (ret) {
        xe_err(xe, "the copy engine could not copy system memory to video memory (error %d)", -ret);
        goto err;
    }

    ret = mig_read_samples(xe, t->mid_addr, false, true,
                           "migrate test: the render engine reads samples of the copy in video memory",
                           "the copy in video memory");
    if (ret) {
        if (ret > 0)
            xe_err(xe, "%d of %u samples of the copy in video memory are not what was copied", ret, t->samples);
        ret = ret < 0 ? ret : -XE_EIO;
        goto err;
    }

    xe_os_checkpoint(xe->os, "migrate test: copy video memory back to system memory");
    jobs_before = xe->migrate->jobs;
    start = xe_os_time_us();
    ret = xe_migrate_copy(xe, t->mid, t->back);
    t->copy_us[1] = (u32)(xe_os_time_us() - start);
    t->passes[2] = xe->migrate->jobs - jobs_before;
    if (ret) {
        xe_err(xe, "the copy engine could not copy video memory to system memory (error %d)", -ret);
        goto err;
    }

    for (i = 0; i < dwords; i++) {
        const u32 want = mig_pattern(t, i), got = ((const volatile u32 *)t->back->vaddr)[i];

        if (got == want)
            continue;
        if (!wrong)
            xe_err(xe, "after the round trip, offset %#llx holds %#x, not %#x", (unsigned long long)(i * 4), got,
                   want);
        wrong++;
    }
    t->checks += (u32)dwords;
    t->mismatches += wrong;
    if (wrong) {
        xe_err(xe, "%u of %llu dwords differ after system memory -> video memory -> system memory", wrong,
               (unsigned long long)dwords);
        ret = -XE_EIO;
        goto err;
    }

    t->copy_ok = true;
    xe_info(xe, "the copy engine copied %llu KiB of system memory to video memory at %#llx (%s) in %u pass(es), "
            "%u us, and back in %u pass(es), %u us: all %llu dwords as they were, and %u samples of the copy read "
            "by the render engine", (unsigned long long)(size >> 10), (unsigned long long)t->mid->vram_offset,
            t->mid_beyond_bar ? "beyond what BAR 2 reaches" : "within BAR 2", t->passes[1], t->copy_us[0],
            t->passes[2], t->copy_us[1], (unsigned long long)dwords, t->samples);
    return 0;

err:
    gt_context_release(xe);
    return ret;
}

/* --- stage migrate-fresh ------------------------------------------------------------------------------------ */

/*
 * The buffer in video memory that holds the copied data is freed, and a buffer for a process is created: it gets
 * the same memory. xe_bo_create must have cleared it. The render engine reads its samples, and the copy engine
 * copies all of it into system memory, where the CPU looks at every dword.
 */
int xe_gt_migrate_fresh(struct xe_device *xe)
{
    struct xe_migtest *t = &xe->migtest;
    const u64 size = t->size, dwords = size / 4;
    u32 jobs_before, wrong = 0;
    u64 start, i;
    int ret, samples_wrong;

    t->mid_offset = t->mid->vram_offset;
    xe_os_checkpoint(xe->os, "migrate test: free the buffer that holds the data");
    ret = xe_vm_unbind(xe, xe->vm, t->mid_addr, t->mid->size);
    if (ret) {
        xe_err(xe, "could not unmap the buffer that holds the data (error %d)", -ret);
        goto err;
    }
    xe_bo_put(xe, t->mid);
    t->mid = NULL;

    xe_os_checkpoint(xe->os, "migrate test: a new buffer for a process, where that data was");
    jobs_before = xe->migrate->jobs;
    start = xe_os_time_us();
    ret = xe_bo_create(xe, size, XE_BO_FLAG_VRAM | XE_BO_FLAG_USER, &t->fresh);
    t->fresh_us = (u32)(xe_os_time_us() - start);
    t->passes[3] = xe->migrate->jobs - jobs_before;
    if (ret) {
        xe_err(xe, "could not create a buffer for a process (error %d)", -ret);
        goto err;
    }
    t->fresh_same_place = t->fresh->vram_offset == t->mid_offset;
    if (!t->fresh_same_place) {
        xe_err(xe, "the new buffer is at %#llx, not where the data was (%#llx): reading it would prove nothing",
               (unsigned long long)t->fresh->vram_offset, (unsigned long long)t->mid_offset);
        ret = -XE_EIO;
        goto err;
    }
    ret = xe_vm_bind(xe, xe->vm, t->mid_addr, t->fresh, 0, t->fresh->size, 0);
    if (ret)
        goto err;

    samples_wrong = mig_read_samples(xe, t->mid_addr, true, false,
                                     "migrate test: the render engine reads samples of the new buffer",
                                     "the new buffer");
    if (samples_wrong < 0) {
        ret = samples_wrong;
        goto err;
    }

    xe_os_checkpoint(xe->os, "migrate test: copy the new buffer to system memory");
    ret = xe_migrate_copy(xe, t->fresh, t->back);
    if (ret) {
        xe_err(xe, "the copy engine could not copy the new buffer to system memory (error %d)", -ret);
        goto err;
    }
    for (i = 0; i < dwords; i++) {
        const u32 got = ((const volatile u32 *)t->back->vaddr)[i];

        if (!got)
            continue;
        if (!wrong)
            xe_err(xe, "offset %#llx of the new buffer holds %#x%s", (unsigned long long)(i * 4), got,
                   got == mig_pattern(t, i) ? ": the data of the buffer that was there before" : "");
        wrong++;
    }
    t->checks += (u32)dwords;
    t->mismatches += wrong;
    if (wrong || samples_wrong) {
        xe_err(xe, "a new buffer for a process does not read as zero: %u of %llu dwords, %d of %u samples%s", wrong,
               (unsigned long long)dwords, samples_wrong, t->samples,
               xe->opt.mig_no_clear ? " (mig-no-clear: it was not cleared, as the config asks)" : "");
        ret = -XE_EIO;
        goto err;
    }

    t->fresh_ok = true;
    xe_info(xe, "a new buffer for a process (%llu KiB at %#llx, where the copied data was) reads as zero: all %llu "
            "dwords and %u samples; creating it took %u us in %u pass(es) of the copy engine; migrate tests done, "
            "%u values checked, the copy engine ran %u jobs, cleared %llu KiB and copied %llu KiB",
            (unsigned long long)(size >> 10), (unsigned long long)t->fresh->vram_offset, (unsigned long long)dwords,
            t->samples, t->fresh_us, t->passes[3], t->checks, xe->migrate->jobs,
            (unsigned long long)(xe->migrate->bytes_cleared >> 10), (unsigned long long)(xe->migrate->bytes_copied >> 10));
    /* the tests' buffers and the render engine's context go; the copy engine's context stays */
    gt_context_release(xe);
    return 0;

err:
    gt_context_release(xe);
    return ret;
}

/* --- stage default-lrc -------------------------------------------------------------------------------------- */

struct lrc_saved_wait {
    const struct xe_exec_queue *q;
};

/* Has the hardware saved the context since its last job? Then the head in its image is where the ring ends. */
static bool lrc_saved(struct xe_device *xe, void *arg)
{
    const struct lrc_saved_wait *w = arg;

    (void)xe;
    return (xe_lrc_read_ctx_reg(&w->q->lrc, CTX_RING_HEAD) & (w->q->lrc.ring.size - 1)) == w->q->lrc.ring.tail;
}

/*
 * xe_gt_lrc_wait_saved: waits until the hardware has written the context's image since its last job (it does so
 * when the context leaves the engine). XE_ETIMEDOUT when it has not within the time: the context is still loaded.
 */
int xe_gt_lrc_wait_saved(struct xe_device *xe, const struct xe_exec_queue *q, u32 timeout_us)
{
    struct lrc_saved_wait w = { .q = q };

    return xe_guc_ct_wait(xe, lrc_saved, &w, timeout_us, XE_WAIT_POLL);
}

/* One job that runs the (empty) batch at a global GTT address, waited for. */
static int lrc_job(struct xe_device *xe, struct xe_exec_queue *q, u32 batch_ggtt, const char *what)
{
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : BATCH_TIMEOUT_MS;
    const u32 failures_before = xe->guc.ct.fast_req_failures;
    u32 seqno = 0;
    int ret = 0;

    if (!(q->state & EXEC_QUEUE_STATE_REGISTERED))
        ret = xe_guc_submit_register(xe, q);
    if (!ret) {
        seqno = q->lrc.next_seqno++;
        xe_ring_ops_emit_job(xe, q, batch_ggtt, seqno);
        ret = xe_guc_submit_exec_queue(xe, q);
    }
    if (!ret)
        ret = xe_guc_submit_job_wait(xe, q, seqno, failures_before, timeout_ms);
    if (ret) {
        xe_err(xe, "default context image, %s on %s: job %u did not complete (error %d; started: %u, finished: %u)",
               what, q->hwe->name, seqno, -ret, xe_lrc_start_seqno(&q->lrc), xe_lrc_seqno(&q->lrc));
        xe_gt_job_log_state(xe, q, what);
    }
    return ret;
}

/*
 * xe_gt_record_default_lrcs, for one engine: a first context is given the engine's context registers and a job
 * (it starts from the empty image, so its state is whatever the engine has after reset plus those registers); a
 * second context takes the engine, which makes the hardware save the first; the first runs once more, so that what
 * is recorded is a state the hardware has both saved and restored. Its image is the class's default from then on.
 */
static int record_default_lrc(struct xe_device *xe, struct xe_hw_engine *hwe, u32 batch_ggtt, u32 wa_batch_ggtt)
{
    const size_t size = xe_gt_lrc_size(hwe->class);
    struct xe_exec_queue *q = NULL, *nop_q = NULL;
    struct lrc_saved_wait w;
    bool forced = false;
    void *image;
    u32 ctl, first;
    int ret;

    image = xe_os_alloc(xe->os, size);
    if (!image) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    ret = xe_exec_queue_create(xe, hwe, NULL, EXEC_QUEUE_FLAG_KERNEL, &q);
    if (!ret)
        ret = xe_exec_queue_create(xe, hwe, NULL, EXEC_QUEUE_FLAG_KERNEL, &nop_q);
    if (ret)
        goto out;
    if (wa_batch_ggtt) {
        /* Linux's way (level 8): the registers come from the workaround batch, and no context loads any itself */
        q->lrc_regs_emitted = true;
        nop_q->lrc_regs_emitted = true;
    }

    xe_os_checkpoint(xe->os, hwe->class == XE_ENGINE_CLASS_RENDER ?
                     (wa_batch_ggtt ? "default-lrc: render engine, first context: the workaround batch" :
                                      "default-lrc: render engine, first context: its registers and a job") :
                     hwe->class == XE_ENGINE_CLASS_COPY ?
                     (wa_batch_ggtt ? "default-lrc: copy engine, first context: the workaround batch" :
                                      "default-lrc: copy engine, first context: its registers and a job") :
                     hwe->class == XE_ENGINE_CLASS_VIDEO_DECODE ?
                         "default-lrc: a video decoder, first context: the workaround batch" :
                         "default-lrc: a video enhancer, first context: the workaround batch");
    ret = lrc_job(xe, q, wa_batch_ggtt ? wa_batch_ggtt : batch_ggtt, "the first context");
    if (ret)
        goto out;
    xe_os_checkpoint(xe->os, "default-lrc: a second context takes the engine");
    ret = lrc_job(xe, nop_q, batch_ggtt, "the second context");
    if (ret)
        goto out;
    xe_os_checkpoint(xe->os, "default-lrc: the first context again, restored from what was saved");
    ret = lrc_job(xe, q, batch_ggtt, "the first context, restored");
    if (ret)
        goto out;

    /* Linux copies the image now. Here it is first made sure that the hardware has written it since that job. */
    w.q = q;
    if (xe_guc_ct_wait(xe, lrc_saved, &w, 20 * 1000, XE_WAIT_POLL)) {
        forced = true;
        xe_os_checkpoint(xe->os, "default-lrc: the context is still loaded; the second one takes the engine again");
        ret = lrc_job(xe, nop_q, batch_ggtt, "the second context, to have the first saved");
        if (!ret && xe_guc_ct_wait(xe, lrc_saved, &w, 100 * 1000, XE_WAIT_POLL)) {
            xe_err(xe, "the engine %s did not save a context that another one replaced: the head in its image is "
                   "%#x, its ring ends at %#x", hwe->name, xe_lrc_read_ctx_reg(&q->lrc, CTX_RING_HEAD),
                   q->lrc.ring.tail);
            ret = -XE_EIO;
        }
        if (ret)
            goto out;
    }

    memcpy(image, xe_lrc_image(&q->lrc), size);
    first = ((const u32 *)image)[LRC_PPHWSP_SIZE / sizeof(u32) + 1];
    ctl = ((const u32 *)image)[LRC_PPHWSP_SIZE / sizeof(u32) + CTX_CONTEXT_CONTROL];
    if ((first & 0xff800000u) != MI_LOAD_REGISTER_IMM) {
        xe_err(xe, "the image the engine %s saved does not begin with a register load (it begins with %#x): it "
               "cannot be what later contexts start from", hwe->name, first);
        ret = -XE_EIO;
        goto out;
    }
    xe->gt.default_lrc[hwe->class] = image;
    image = NULL;
    xe_info(xe, "default context image of %s: %u KiB, recorded from GuC ID %u after 3 jobs and a switch to GuC ID "
            "%u and back; the hardware saved it %s; context control in it %#x%s", hwe->name, (u32)(size >> 10),
            q->guc_id, nop_q->guc_id, forced ? "when another context took the engine" : "as soon as it was idle",
            ctl, (ctl & CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT) ?
            " (restore still inhibited: new contexts are given the control value themselves)" : "");

out:
    xe_gt_exec_queue_release(xe, nop_q);
    xe_gt_exec_queue_release(xe, q);
    if (image)
        xe_os_free(xe->os, image, size);
    return ret;
}

/*
 * Records the default context image of the render and of the copy engine and hands both to the GuC, which
 * restores an engine's state from them after it had to reset the engine. From here on a new context starts from
 * its class's image, not from whatever the context before it left in the engine's registers.
 */
int xe_gt_record_default_lrcs(struct xe_device *xe)
{
    static const enum xe_hw_engine_id ids[] = { XE_HW_ENGINE_RCS0, XE_HW_ENGINE_BCS0 };
    struct xe_bo *batch = NULL;
    unsigned int i;
    int ret;

    if (!xe->migrate) {
        xe_err(xe, "the copy engine's context does not exist: the device cannot serve clients");
        return -XE_ENODEV;
    }
    ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &batch);
    if (ret)
        return ret;
    *(u32 *)batch->vaddr = MI_BATCH_BUFFER_END;

    ret = xe_gt_fw_get(xe);
    if (ret)
        goto out;
    for (i = 0; i < ARRAY_SIZE(ids) && !ret; i++) {
        struct xe_hw_engine *hwe = &xe->gt.hw_engines[ids[i]];

        if (!hwe->name || !hwe->ring_enabled) {
            xe_err(xe, "an engine the clients need is not set up");
            ret = -XE_ENODEV;
        } else if (!xe->gt.default_lrc[hwe->class]) {
            ret = record_default_lrc(xe, hwe, batch->ggtt, 0);
        }
    }
    if (!ret) {
        xe_os_checkpoint(xe->os, "default-lrc: the images go into the GuC's golden contexts");
        xe_guc_ads_populate_post_load(xe);
        xe_gt_user_info_init(xe);
    }
    xe_gt_fw_put(xe);

out:
    xe_bo_put(xe, batch);
    if (ret)
        xe_gt_default_lrcs_fini(xe);
    return ret;
}

/*
 * emit_wa_job's batch: the registers of the engine's context list, loaded with one command, then the state
 * instructions the default image must hold (xe_lrc_emit_hwe_state_instructions). A register of which only some
 * bits are set is read first, from the engine as it is now. The caller holds the force wake and has zeroed cs.
 */
static u32 wa_batch_fill(struct xe_device *xe, struct xe_hw_engine *hwe, u32 *cs)
{
    const struct xe_reg_sr *sr = &hwe->reg_lrc;
    u32 len = 0, i;

    /* the control: the batch loads nothing and emits nothing, and the stage that looks for both must fail */
    if (xe->opt.wa_no_lrc) {
        cs[len++] = MI_BATCH_BUFFER_END;
        return len;
    }
    if (sr->count) {
        cs[len++] = MI_LOAD_REGISTER_IMM | MI_LRI_NUM_REGS(sr->count);
        for (i = 0; i < sr->count; i++) {
            const struct xe_reg_sr_entry *entry = &sr->entry[i];

            cs[len++] = entry->reg.addr;
            cs[len++] = xe_reg_sr_entry_value(xe, entry);
        }
    }
    len += xe_lrc_emit_hwe_state_instructions(xe, hwe, cs + len);
    cs[len++] = MI_BATCH_BUFFER_END;
    return len;
}

/*
 * Level 8: the default images are recorded again, this time as Linux records them (xe_gt_record_default_lrcs with
 * emit_wa_job): the first context of each class starts from the empty image and runs a batch that loads the
 * class's context registers, the context workarounds and tunings among them now, and emits the state
 * instructions. The images level 6 recorded are handed back in old[] (the caller frees them); if anything fails
 * they are put back and nothing has changed.
 */
int xe_gt_rerecord_default_lrcs(struct xe_device *xe, void *old[XE_ENGINE_CLASS_MAX])
{
    static const enum xe_hw_engine_id ids[] = { XE_HW_ENGINE_RCS0, XE_HW_ENGINE_BCS0 };
    const size_t wa_size = xe_gt_lrc_size(XE_ENGINE_CLASS_RENDER);  /* big enough for all of a context's state */
    struct xe_bo *batch = NULL, *wa = NULL;
    unsigned int i, class;
    int ret;

    for (class = 0; class < XE_ENGINE_CLASS_MAX; class++) {
        old[class] = xe->gt.default_lrc[class];
        xe->gt.default_lrc[class] = NULL;
    }
    xe->gt.lrc_was_recorded = false;

    ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &batch);
    if (!ret)
        ret = xe_bo_create(xe, wa_size, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &wa);
    if (ret)
        goto out;
    *(u32 *)batch->vaddr = MI_BATCH_BUFFER_END;

    ret = xe_gt_fw_get(xe);
    if (ret)
        goto out;
    for (i = 0; i < ARRAY_SIZE(ids) && !ret; i++) {
        struct xe_hw_engine *hwe = &xe->gt.hw_engines[ids[i]];
        u32 len;

        if (!hwe->name || !hwe->ring_enabled) {
            xe_err(xe, "an engine the clients need is not set up");
            ret = -XE_ENODEV;
            break;
        }
        memset(wa->vaddr, 0, wa_size);
        len = wa_batch_fill(xe, hwe, wa->vaddr);
        xe_info(xe, "%s: the workaround batch loads %u register(s) and is %u dwords long", hwe->name,
                hwe->reg_lrc.count, len);
        ret = record_default_lrc(xe, hwe, batch->ggtt, wa->ggtt);
    }
    if (!ret) {
        xe_os_checkpoint(xe->os, "default-lrc: the new images go into the GuC's golden contexts");
        xe_guc_ads_populate_post_load(xe);
        xe->gt.lrc_was_recorded = true;
    }
    xe_gt_fw_put(xe);

out:
    xe_bo_put(xe, wa);
    xe_bo_put(xe, batch);
    if (ret) {
        /* as it was: the images level 6 recorded */
        xe_gt_default_lrcs_fini(xe);
        for (class = 0; class < XE_ENGINE_CLASS_MAX; class++) {
            xe->gt.default_lrc[class] = old[class];
            old[class] = NULL;
        }
        if (xe->guc.full_load && !xe->wedged)
            xe_guc_ads_populate_post_load(xe);
    }
    return ret;
}

/*
 * The default image of one more class, recorded the way level 8 records the render and the copy engine's (Linux:
 * xe_gt_record_default_lrcs with emit_wa_job, which does this for every class the card has): on hwe, an engine of the
 * class that is set up, from a context whose first job is the batch that loads the class's context registers. The
 * image goes into the GuC's golden contexts. The caller holds the GT's wells and the engine's own. For the video
 * classes (xe_media.c).
 */
int xe_gt_record_class_lrc(struct xe_device *xe, struct xe_hw_engine *hwe)
{
    const size_t wa_size = SZ_4K;
    struct xe_bo *batch = NULL, *wa = NULL;
    u32 len;
    int ret;

    if (!hwe->name || !hwe->ring_enabled || xe->gt.default_lrc[hwe->class])
        return -XE_EINVAL;
    /* a list that would not fit the page: the video classes' are a handful of registers and no state instructions */
    if (1 + 2 * (size_t)hwe->reg_lrc.count + 1 > wa_size / sizeof(u32) || hwe->class == XE_ENGINE_CLASS_RENDER)
        return -XE_E2BIG;

    ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &batch);
    if (!ret)
        ret = xe_bo_create(xe, wa_size, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &wa);
    if (ret)
        goto out;
    *(u32 *)batch->vaddr = MI_BATCH_BUFFER_END;
    memset(wa->vaddr, 0, wa_size);
    len = wa_batch_fill(xe, hwe, wa->vaddr);
    xe_info(xe, "%s: the workaround batch loads %u register(s) and is %u dwords long", hwe->name, hwe->reg_lrc.count,
            len);
    ret = record_default_lrc(xe, hwe, batch->ggtt, wa->ggtt);
    if (!ret) {
        xe_os_checkpoint(xe->os, "default-lrc: the image goes into the GuC's golden contexts");
        xe_guc_ads_populate_post_load(xe);
    }
out:
    xe_bo_put(xe, wa);
    xe_bo_put(xe, batch);
    return ret;
}

void xe_gt_default_lrcs_fini(struct xe_device *xe)
{
    unsigned int class;

    for (class = 0; class < XE_ENGINE_CLASS_MAX; class++) {
        if (xe->gt.default_lrc[class])
            xe_os_free(xe->os, xe->gt.default_lrc[class], xe_gt_lrc_size((enum xe_engine_class)class));
        xe->gt.default_lrc[class] = NULL;
    }
    xe->gt.lrc_was_recorded = false;
}

/*
 * What Linux reads at start-up only to tell user space (xe_gt_topology.c load_eu_mask and load_l3_bank_mask,
 * xe_gt_clock.c xe_gt_clock_init), for a DG2. The caller holds the GT's force wake.
 */
void xe_gt_user_info_init(struct xe_device *xe)
{
    const u32 eu = xe_mmio_read32(xe, XELP_EU_ENABLE);
    const u32 meml3 = REG_FIELD_GET(MEML3_EN_MASK, xe->mirror_fuse3);
    const u32 ctc = xe_mmio_read32(xe, CTC_MODE);
    u32 val = 0, freq, i;
    u64 l3 = 0;

    /* SIMD8 EUs: one fuse bit stands for two of them */
    for (i = 0; i < 16; i++)
        if (eu & BIT(i))
            val |= 0x3u << (2 * i);
    xe->gt.eu_mask_per_dss = val;

    /* eight banks for each enabled node (XE_DG2 in load_l3_bank_mask) */
    for (i = 0; i < 4; i++)
        if (meml3 & BIT(i))
            l3 |= 0xffull << (8 * i);
    xe->gt.l3_bank_mask = l3;

    if (ctc & CTC_SOURCE_DIVIDE_LOGIC) {
        const u32 ts = xe_mmio_read32(xe, TIMESTAMP_OVERRIDE);

        freq = (REG_FIELD_GET(TIMESTAMP_OVERRIDE_US_COUNTER_DIVIDER_MASK, ts) + 1) * 1000000u;
        freq += 1000000u / (REG_FIELD_GET(TIMESTAMP_OVERRIDE_US_COUNTER_DENOMINATOR_MASK, ts) + 1);
    } else {
        const u32 c0 = xe_mmio_read32(xe, RPM_CONFIG0);

        switch (REG_FIELD_GET(RPM_CONFIG0_CRYSTAL_CLOCK_FREQ_MASK, c0)) {
        case RPM_CONFIG0_CRYSTAL_CLOCK_FREQ_24_MHZ:     freq = 24000000; break;
        case RPM_CONFIG0_CRYSTAL_CLOCK_FREQ_19_2_MHZ:   freq = 19200000; break;
        case RPM_CONFIG0_CRYSTAL_CLOCK_FREQ_38_4_MHZ:   freq = 38400000; break;
        case RPM_CONFIG0_CRYSTAL_CLOCK_FREQ_25_MHZ:     freq = 25000000; break;
        default:                                        freq = 0; break;
        }
        /* the command streamer's timestamp counts only every few cycles of that clock */
        freq >>= 3 - REG_FIELD_GET(RPM_CONFIG0_CTC_SHIFT_PARAMETER_MASK, c0);
    }
    xe->gt.reference_clock = freq;
    xe->gt.user_info_ready = true;
    xe_info(xe, "for clients: EUs per DSS %#x, L3 banks %#llx, timestamps count at %u Hz", val,
            (unsigned long long)l3, freq);
}

/*
 * Bring up CCS0 in mode 1 (all present compute slices assigned to CCS0) after level 8.
 * Mirrors xe_media.c: on failure, tears down cleanly and returns the error without failing device bring-up.
 */
int xe_gt_compute_init(struct xe_device *xe)
{
    struct xe_hw_engine *ccs0 = &xe->gt.hw_engines[XE_HW_ENGINE_CCS0];
    struct xe_bo *batch = NULL, *target = NULL;
    struct xe_exec_queue *q = NULL;
    const u32 magic = 0xc05e0001u ^ ((u32)xe_os_time_us() & 0xffffu);
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : BATCH_TIMEOUT_MS;
    const u32 failures_before = xe->guc.ct.fast_req_failures;
    const u32 irq_before = ccs0->irq_user;
    u32 checked = 0, mismatches = 0, seqno = 0, *cs;
    bool fw_held = false;
    int ret = 0;

    xe->gt.ccs_offered = false;
    if (!xe->serving || !xe_irq_armed(xe) || xe->opt.only_rcs || !ccs0->name)
        return 0;

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;
    fw_held = true;

    xe_gt_ccs_mode_apply(xe);
    ret = xe_hw_engine_init(xe, ccs0);
    if (ret) {
        xe_err(xe, "compute: ccs0 init failed (error %d)", -ret);
        goto fail;
    }
    mismatches = xe_reg_sr_verify(xe, &ccs0->reg_sr, ccs0->name, &checked);
    if (mismatches)
        xe_info(xe, "compute: ccs0 register check reported %u/%u mismatch(es)", mismatches, checked);
    xe_reg_sr_apply_whitelist(xe, ccs0);
    xe_irq_enable_hwe(xe);
    xe_wa_process_lrc(ccs0);
    xe_tuning_process_lrc(ccs0);
    ret = xe_gt_record_class_lrc(xe, ccs0);
    if (ret) {
        xe_err(xe, "compute: ccs0 default context image recording failed (error %d)", -ret);
        goto fail;
    }
    xe_gt_fw_put(xe);
    fw_held = false;

    /* Self-test batch via global GTT: MI_STORE_DATA_IMM + MI_BATCH_BUFFER_END, verify result and user IRQ. */
    ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &batch);
    if (!ret)
        ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &target);
    if (ret)
        goto fail;
    cs = batch->vaddr;
    *cs++ = MI_STORE_DATA_IMM | MI_SDI_GGTT | MI_SDI_NUM_DW(1);
    *cs++ = target->ggtt;
    *cs++ = 0;
    *cs++ = magic;
    *cs++ = MI_BATCH_BUFFER_END;

    ret = xe_exec_queue_create(xe, ccs0, NULL, EXEC_QUEUE_FLAG_KERNEL, &q);
    if (ret)
        goto fail;
    ret = xe_gt_fw_get(xe);
    if (ret)
        goto fail;
    fw_held = true;
    ret = xe_guc_submit_register(xe, q);
    if (!ret) {
        seqno = q->lrc.next_seqno++;
        xe_ring_ops_emit_job(xe, q, batch->ggtt, seqno);
        ret = xe_guc_submit_exec_queue(xe, q);
    }
    if (!ret)
        ret = xe_guc_submit_job_wait(xe, q, seqno, failures_before, timeout_ms);
    xe_gt_fw_put(xe);
    fw_held = false;

    if (!ret && *(const volatile u32 *)target->vaddr != magic) {
        xe_err(xe, "compute: ccs0 self-test wrote %#x, expected %#x", *(const volatile u32 *)target->vaddr, magic);
        ret = -XE_EIO;
    }
    if (!ret && ccs0->irq_user == irq_before) {
        xe_err(xe, "compute: ccs0 self-test finished without a user interrupt");
        ret = -XE_EIO;
    }
    if (ret)
        goto fail;

    xe_gt_exec_queue_release(xe, q);
    xe_bo_put(xe, target);
    xe_bo_put(xe, batch);
    xe->gt.ccs_offered = true;
    xe_info(xe, "compute: ccs0 ready in mode 1 (all compute slices assigned to ccs0; %u checked, %u mismatch)",
            checked, mismatches);
    return 0;

fail:
    if (fw_held)
        xe_gt_fw_put(xe);
    if (q)
        xe_gt_exec_queue_release(xe, q);
    xe_bo_put(xe, target);
    xe_bo_put(xe, batch);
    if (xe->gt.default_lrc[XE_ENGINE_CLASS_COMPUTE]) {
        xe_os_free(xe->os, xe->gt.default_lrc[XE_ENGINE_CLASS_COMPUTE], xe_gt_lrc_size(XE_ENGINE_CLASS_COMPUTE));
        xe->gt.default_lrc[XE_ENGINE_CLASS_COMPUTE] = NULL;
    }
    if (ccs0->ring_enabled)
        xe_hw_engine_fini(xe, ccs0);
    if (!xe->wedged && !xe_gt_fw_get(xe)) {
        xe_irq_enable_hwe(xe);
        xe_mmio_write32(xe, CCS_RSVD_INTR_ENABLE, 0);
        xe_mmio_write32(xe, CCS0_CCS1_INTR_MASK, ~0u);
        xe_gt_fw_put(xe);
    }
    return ret;
}

/*
 * Everything this file set up, in reverse: the contexts while the GuC can still be asked to give them back, then
 * the GuC is stopped, and only then do the engines lose their status pages. The GuC's own memory is freed by
 * xe_guc_fini, after this.
 */
void xe_gt_fini(struct xe_device *xe)
{
    /* clients first: closing them takes their contexts back from the GuC */
    xe_client_test_abort(xe);
    xe_state_test_abort(xe);
    xe_media_test_abort(xe);
    while (xe->files)
        xe_file_close(xe, xe->files);
    xe->serving = false;
    xe->media.offered = false;
    xe->media.irq = false;
    gt_context_release(xe);
    xe_migrate_fini(xe);
    xe_guc_pc_fini(xe);
    xe_guc_stop(xe);
    xe_guc_submit_fini(xe);
    {
        /* every engine that was set up: the two of the levels, and the video engines of the media stages */
        struct xe_hw_engine *hwe;
        unsigned int id;

        for_each_hw_engine(hwe, xe, id)
            xe_hw_engine_fini(xe, hwe);
    }
    xe_gt_default_lrcs_fini(xe);
    xe_sync_fini(xe);
}
