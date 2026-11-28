// SPDX-License-Identifier: MIT
/*
 * Level 8: the register state a 3D job relies on, set up one stage at a time, each stage checking itself.
 *
 *   wa-gt         the GT's workarounds and tunings (xe_wa.c, xe_tuning.c) are written, with every power well the
 *                 card has awake, and each is read back.
 *   wa-engine     the workarounds of the render and of the copy engine, written when each engine was set up
 *                 (levels 3 and 5), are read back.
 *   wa-whitelist  the two engines' whitelists (xe_reg_whitelist.c) go into their RING_FORCE_TO_NONPRIV slots; the
 *                 slots are read back, and a client's batch, which is not privileged, reads registers through them.
 *   wa-context    the context workarounds and tunings join the engines' context registers, and the default context
 *                 images are recorded again, as Linux records them (a workaround batch). The render engine's new
 *                 image is looked through for the registers and the state instructions; one context of the
 *                 driver's own changes every register, and a new one must then read each as the image has it; a
 *                 client's batch reads those it is allowed to.
 *   mocs          the MOCS table (xe_mocs.c) is programmed and read back.
 *   guc-pc        the GuC's frequency control is started (xe_guc_pc.c), its limits are read and brought inside what
 *                 the card can do, and the frequency is read with the GT idle and with a job on the render engine.
 *   job-timer     a client's job that never ends, with nobody waiting for it: the timer (xe_exec.c) must take its
 *                 context away. If that cost an engine reset, the engine's workarounds, its whitelist slots and
 *                 the MOCS table are read once more: the GuC has to have put them back.
 *
 * Each stage has a switch in the config that leaves its subject out, so that a run can show the stage's check to
 * be a real one: the stage must then fail. A stage that fails leaves the device as level 7 left it, except that it
 * does not serve processes. Only the last stage lets processes in.
 *
 * Where this differs from Linux: Linux does all of it before its first job (xe_gt_init_early, all_fw_domain_init,
 * xe_hw_engines_init, xe_gt_record_default_lrcs, xe_uc_init_hw). Here it comes last, so that the levels below run
 * exactly what was proven on the card, and so that each step can be taken alone (stop-after) on a card whose
 * display is in use. The checks have no counterpart in Linux's driver.
 */
#include <string.h>

#include "xe_core.h"
#include "regs/xe_engine_regs.h"
#include "regs/xe_oa_regs.h"
#include "abi/guc_actions_slpc_abi.h"
#include "xe_client_test.h"

#define ST_TIMEOUT_MS           2000u
#define ST_QUEUE_FLAGS          (EXEC_QUEUE_FLAG_KERNEL | EXEC_QUEUE_FLAG_HIGH_PRIORITY)
#define ST_MARKER(k_)           (0x5eed0000u | (k_))    /* what a result holds until the GPU stores over it */
#define ST_SRM_GGTT             (MI_STORE_REGISTER_MEM | REG_BIT(22))
#define ST_BB_START_PPGTT       (MI_BATCH_BUFFER_START | REG_BIT(8) | XE_INSTR_NUM_DW(3))
#define ST_FREQ_TOLERANCE       17u         /* MHz: one step of the frequency registers, rounded up */
#define ST_LOAD_US              (100u * 1000)
#define ST_LOAD_SAMPLE_US       2000u
#define ST_TIMER_JOB_MS         500u        /* the limit of the job that never ends */
#define ST_TIMER_GUC_MS         3000u       /* how long the GuC may take to give the context up afterwards */

static const enum xe_hw_engine_id st_engines[2] = { XE_HW_ENGINE_RCS0, XE_HW_ENGINE_BCS0 };

void xe_state_test_abort(struct xe_device *xe)
{
    struct xe_statetest *t = &xe->statetest;

    xe_file_close(xe, t->xef);
    t->xef = NULL;
}

static int st_fail(struct xe_device *xe, int ret)
{
    xe_state_test_abort(xe);
    return ret ? ret : -XE_EIO;
}

/*
 * What the card has kept of the GT's list, looked at without failing on it: every power well is woken, the
 * registers are read, and nothing is logged for one that has lost its bits. *unset stays ~0 when the wells did
 * not wake.
 */
static void st_gt_kept(struct xe_device *xe, u32 *unset, u32 *first)
{
    *unset = ~0u;
    *first = ~0u;
    if (xe_force_wake_get_all(xe, NULL))
        return;
    *unset = xe_reg_sr_count_unset(xe, &xe->gt.reg_sr, first);
    xe_force_wake_put_all(xe);
}

/* A stage builds on the one before it. With st-go-on it is tried all the same (xe_device_probe). */
static bool st_may_run(const struct xe_device *xe, bool before_ok)
{
    return before_ok || xe->opt.state_go_on;
}

static u32 st_popcount(unsigned long v)
{
    return (u32)__builtin_popcountl(v);
}

/* --- a client inside the driver ----------------------------------------------------------------------------- */

struct st_client {
    struct xe_file *xef;
    u32 vm, q, h_batch, h_data, sync[2];
    volatile u32 *batch, *data;
};

/* A client with an address space, a 64 KiB batch buffer in video memory, a page for results, and one context. */
static int st_client_open(struct xe_device *xe, struct st_client *c, u16 engine_class)
{
    struct xe_statetest *t = &xe->statetest;
    struct drm_xe_vm_bind_op ops[2];
    struct drm_xe_vm_bind bind;
    unsigned int k;
    int ret;

    memset(c, 0, sizeof(*c));
    ret = xe_file_open(xe, NULL, false, &c->xef);
    if (ret)
        return ret;
    t->xef = c->xef;
    ret = ct_vm_and_queue(xe, c->xef, false, &c->vm, NULL);
    if (!ret)
        ret = ct_gem(xe, c->xef, SZ_64K, true, true, &c->h_batch);
    if (!ret)
        ret = ct_gem(xe, c->xef, SZ_4K, false, false, &c->h_data);
    for (k = 0; k < 2 && !ret; k++)
        ret = ct_syncobj(xe, c->xef, &c->sync[k]);
    if (!ret) {
        ct_bind_op(&ops[0], c->h_batch, CT_BATCH_ADDR, SZ_64K);
        ct_bind_op(&ops[1], c->h_data, CT_RESULT_ADDR, SZ_4K);
        memset(&bind, 0, sizeof(bind));
        bind.vm_id = c->vm;
        bind.num_binds = 2;
        bind.vector_of_binds = UPTR(ops);
        ret = CALL(c->xef, DRM_IOCTL_XE_VM_BIND, bind);
    }
    if (!ret)
        ret = ct_queue_class(xe, c->xef, c->vm, engine_class, &c->q);
    if (!ret) {
        c->batch = ct_bo_cpu(xe, c->xef, c->h_batch);
        c->data = ct_bo_cpu(xe, c->xef, c->h_data);
        if (!c->batch || !c->data)
            ret = -XE_ENOMEM;
    }
    if (ret)
        xe_err(xe, "the stage's client could not set itself up (error %d)", -ret);
    return ret;
}

static void st_client_close(struct xe_device *xe, struct st_client *c)
{
    xe_file_close(xe, c->xef);
    c->xef = NULL;
    xe->statetest.xef = NULL;
}

/* What the device held before a stage's client: closing the client must give all of it back. */
struct st_base {
    u32 bos, ids, tables, allocs;
    u64 avail;
};

static void st_base_take(const struct xe_device *xe, struct st_base *b)
{
    b->bos = xe->bos_live;
    b->ids = xe->guc.submission_state.queues;
    b->tables = xe->pt_pool.tables;
    b->allocs = xe->vram_mgr.live;
    b->avail = xe->vram_mgr.avail;
}

static bool st_base_same(struct xe_device *xe, const struct st_base *b, const char *stage)
{
    if (!xe->wedged && !xe->nfiles && !xe->user_queues && xe->bos_live == b->bos &&
        xe->guc.submission_state.queues == b->ids && xe->pt_pool.tables == b->tables &&
        xe->vram_mgr.live == b->allocs && xe->vram_mgr.avail == b->avail &&
        !xe->gt.hw_engines[XE_HW_ENGINE_RCS0].irq_queues && !xe->gt.hw_engines[XE_HW_ENGINE_BCS0].irq_queues)
        return true;
    xe_err(xe, "%s: closing its client did not give everything back: %u clients, %u contexts, %u buffers (%u before), "
           "%u GuC IDs (%u), %u page tables (%u)%s", stage, xe->nfiles, xe->user_queues, xe->bos_live, b->bos,
           xe->guc.submission_state.queues, b->ids, xe->pt_pool.tables, b->tables,
           xe->wedged ? "; the device is wedged" : "");
    return false;
}

/* One job of a context of the driver's own, its batch in the global GTT, waited for. The caller holds the wells. */
static int st_kernel_job(struct xe_device *xe, struct xe_exec_queue *q, u32 batch_ggtt, const char *what)
{
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : ST_TIMEOUT_MS;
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
        xe_err(xe, "%s on %s: job %u did not complete (error %d; started: %u, finished: %u)", what, q->hwe->name,
               seqno, -ret, xe_lrc_start_seqno(&q->lrc), xe_lrc_seqno(&q->lrc));
        xe_gt_job_log_state(xe, q, what);
    }
    return ret;
}

/* --- stage wa-gt -------------------------------------------------------------------------------------------- */

int xe_gt_state_wa_gt(struct xe_device *xe)
{
    struct xe_statetest *t = &xe->statetest;
    struct xe_gt *gt = &xe->gt;
    u32 tile_bad = 0;
    int ret;

    memset(t, 0, sizeof(*t));
    if (!xe_irq_armed(xe))
        return -XE_ENODEV;

    if (!gt->state_lists_ready) {
        u32 n;

        xe_wa_process_gt(xe);
        n = gt->reg_sr.count;
        xe_tuning_process_gt(xe);
        t->gt_tunings = gt->reg_sr.count - n;
        gt->state_lists_ready = true;
    }
    t->gt_was = st_popcount(gt->wa_active.gt);
    t->gt_entries = gt->reg_sr.count;
    if (gt->reg_sr.errors) {
        xe_err(xe, "%u entr%s of the GT's workaround and tuning tables could not be kept", gt->reg_sr.errors,
               gt->reg_sr.errors == 1 ? "y" : "ies");
        return -XE_EINVAL;
    }
    xe_wa_dump(xe);

    xe_os_checkpoint(xe->os, "wa-gt: wake every power well the card has (the media engines' too)");
    ret = xe_force_wake_get_all(xe, &t->media_wells);
    if (ret) {
        xe_err(xe, "not every power well woke (error %d): the GT's workarounds are not written", -ret);
        return ret;
    }

    /* what the run before this one left of them (a card that was just powered up holds none) */
    t->gt_unset_found = xe_reg_sr_count_unset(xe, &gt->reg_sr, &t->gt_unset_found_first);

    if (!xe->opt.wa_no_gt) {
        xe_os_checkpoint(xe->os, "wa-gt: write the GT's workarounds and tunings");
        xe_wa_apply_tile_workarounds(xe);
        xe_reg_sr_apply_mmio(xe, &gt->reg_sr);
    } else {
        xe_info(xe, "wa-no-gt: the GT's workarounds and tunings are not written, as the config asks; this stage "
                "must fail");
    }

    xe_os_checkpoint(xe->os, "wa-gt: read them back");
    t->gt_mismatches = xe_reg_sr_verify(xe, &gt->reg_sr, "GT", &t->gt_checked);
    t->tile_wa = xe_mmio_read32(xe, XEHP_CLOCK_GATE_DIS);
    if (XE_WA(xe, 22010954014) && !(t->tile_wa & SGSI_SIDECLK_DIS)) {
        tile_bad = 1;
        xe_err(xe, "Wa_22010954014: XEHP_CLOCK_GATE_DIS reads %#x, without bit %#x", t->tile_wa, SGSI_SIDECLK_DIS);
    }
    xe_force_wake_put_all(xe);

    if (t->gt_mismatches || tile_bad) {
        xe_err(xe, "%u of the GT's %u register(s) do not hold their workaround or tuning%s", t->gt_mismatches,
               t->gt_checked, tile_bad ? ", and the card's own clock gating register does not either" : "");
        return -XE_EIO;
    }
    t->gt_ok = true;
    xe_info(xe, "the GT's workarounds and tunings are set: %u register(s) written with %u power well(s) of the media "
            "engines awake, %u read back as set (%u cannot be read back); XEHP_CLOCK_GATE_DIS %#x. Before they "
            "were written %u of them did not hold their bits (the first: register %#x)", t->gt_entries,
            t->media_wells, t->gt_checked, t->gt_entries - t->gt_checked, t->tile_wa, t->gt_unset_found,
            t->gt_unset_found_first);
    return 0;
}

/* --- stage wa-engine ---------------------------------------------------------------------------------------- */

int xe_gt_state_wa_engine(struct xe_device *xe)
{
    struct xe_statetest *t = &xe->statetest;
    unsigned int i;
    u32 bad = 0;
    int ret;

    if (!st_may_run(xe, t->gt_ok))
        return -XE_ENODEV;
    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;
    xe_os_checkpoint(xe->os, "wa-engine: read the render and the copy engine's workarounds back");
    for (i = 0; i < 2; i++) {
        struct xe_hw_engine *hwe = &xe->gt.hw_engines[st_engines[i]];

        if (!hwe->name || !hwe->ring_enabled) {
            xe_err(xe, "an engine whose workarounds are to be read back is not set up");
            xe_gt_fw_put(xe);
            return -XE_ENODEV;
        }
        t->engine_entries[i] = hwe->reg_sr.count;
        t->engine_mismatches[i] = xe_reg_sr_verify(xe, &hwe->reg_sr, hwe->name, &t->engine_checked[i]);
        bad += t->engine_mismatches[i] + hwe->reg_sr.errors;
    }
    xe_gt_fw_put(xe);

    if (bad) {
        xe_err(xe, "the engines' workarounds are not all set: %u of rcs0's %u and %u of bcs0's %u register(s) differ%s",
               t->engine_mismatches[0], t->engine_checked[0], t->engine_mismatches[1], t->engine_checked[1],
               xe->opt.skip_reg_sr ? " (skip-reg-sr: they were not written, as the config asks)" : "");
        return -XE_EIO;
    }
    t->engine_ok = true;
    xe_info(xe, "the engines' workarounds are set: rcs0 %u register(s), %u read back as set; bcs0 %u, %u read back",
            t->engine_entries[0], t->engine_checked[0], t->engine_entries[1], t->engine_checked[1]);
    return 0;
}

/* --- stage wa-whitelist ------------------------------------------------------------------------------------- */

#define ST_WL_TEST_RESULT   5u          /* where the test entry's register is stored in the result page */

/*
 * What a whitelist slot does, seen from a batch. Of the registers Linux lists for the render and the copy engine,
 * an A750 gives every one to any batch or stores it as zero either way, so the lists themselves show nothing
 * there. This takes a register that is on no list, that the card refuses a batch (it stores zero) and that is
 * known to hold a value: the render engine's RING_CMD_CCTL, which the engine's set-up writes. A client's batch
 * stores it three times: as things are; with an entry for it, to read only, in the first slot the engine's list
 * leaves free; and with the slot emptied again. The slots must read back as the list afterwards; what the three
 * stores gave is reported, and is not a reason for the stage to fail.
 */
static int st_whitelist_test_entry(struct xe_device *xe, struct st_client *c)
{
    struct xe_statetest *t = &xe->statetest;
    struct xe_hw_engine *hwe = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
    const struct xe_reg reg = RING_CMD_CCTL(hwe->mmio_base);
    const u32 slot = hwe->reg_whitelist.count;
    u32 *got[3] = { &t->wl_test_before, &t->wl_test_with, &t->wl_test_after };
    struct ct_bb bb;
    unsigned int step;
    u32 bad;
    int ret;

    t->wl_test_reg = reg.addr;
    t->wl_test_slot = slot;
    if (slot >= RING_MAX_NONPRIV_SLOTS)
        return 0;                       /* the list fills every slot: none to spare */
    bb.cs = c->batch + 0x200;
    bb.len = 0;
    ct_srm(&bb, reg.addr, CT_RESULT_ADDR + ST_WL_TEST_RESULT * 4);
    ct_emit(&bb, MI_BATCH_BUFFER_END);

    for (step = 0; step < 3; step++) {
        if (step) {
            ret = xe_gt_fw_get(xe);
            if (ret)
                return ret;
            if (step == 1) {
                xe_os_checkpoint(xe->os, "wa-whitelist: a test entry in a spare slot of rcs0");
                t->wl_test_mmio = xe_mmio_read32(xe, reg);
                xe_mmio_write32(xe, RING_FORCE_TO_NONPRIV(hwe->mmio_base, slot),
                                reg.addr | RING_FORCE_TO_NONPRIV_ACCESS_RD);
            } else {
                xe_os_checkpoint(xe->os, "wa-whitelist: the test entry out of its slot again");
                xe_mmio_write32(xe, RING_FORCE_TO_NONPRIV(hwe->mmio_base, slot), RING_NOPID(hwe->mmio_base).addr);
            }
            xe_gt_fw_put(xe);
        }
        c->data[ST_WL_TEST_RESULT] = ST_MARKER(ST_WL_TEST_RESULT);
        ret = ct_run(xe, c->xef, c->q, CT_BATCH_ADDR + 0x800, 0, c->sync[0],
                     "the batch that stores the test entry's register", NULL);
        if (ret) {
            /* whatever happened, the entry does not stay */
            if (step == 1 && !xe_gt_fw_get(xe)) {
                xe_mmio_write32(xe, RING_FORCE_TO_NONPRIV(hwe->mmio_base, slot), RING_NOPID(hwe->mmio_base).addr);
                xe_gt_fw_put(xe);
            }
            return ret;
        }
        *got[step] = c->data[ST_WL_TEST_RESULT];
    }

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;
    bad = xe_reg_sr_verify_whitelist(xe, hwe, NULL);
    xe_gt_fw_put(xe);
    if (bad) {
        xe_err(xe, "after the test entry was taken out, %u of rcs0's whitelist slots do not hold the list", bad);
        return -XE_EIO;
    }
    t->wl_test_ran = true;
    t->wl_test_shown = t->wl_test_mmio &&
                       (t->wl_test_before == ST_MARKER(ST_WL_TEST_RESULT) || !t->wl_test_before) &&
                       t->wl_test_with == t->wl_test_mmio &&
                       (t->wl_test_after == ST_MARKER(ST_WL_TEST_RESULT) || !t->wl_test_after);
    return 0;
}

int xe_gt_state_wa_whitelist(struct xe_device *xe)
{
    struct xe_statetest *t = &xe->statetest;
    const u32 bcs_base = xe->gt.hw_engines[XE_HW_ENGINE_BCS0].mmio_base;
    const u32 rcs_base = xe->gt.hw_engines[XE_HW_ENGINE_RCS0].mmio_base;
    /* the first three are on a list; the other two are reported */
    const u32 regs[5] = { OAG_OASTATUS.addr, OAG_OAHEADPTR.addr, RING_CTX_TIMESTAMP(bcs_base).addr,
                          OAG_OATAILPTR.addr, RING_MI_MODE(rcs_base).addr };
    struct st_base base;
    struct st_client c;
    struct ct_bb bb;
    unsigned int i, k, pass;
    u32 bad = 0, q_bcs = 0;
    int ret;

    if (!st_may_run(xe, t->engine_ok))
        return -XE_ENODEV;

    /*
     * The slots keep what was written into them from one bring-up to the next, and a batch that is refused a
     * register is not told: on an A750 its store puts zero where the value should go. So the slots are emptied
     * first, a client's batches store the listed registers once with the slots empty and once with the lists in
     * them, and the two are compared.
     */
    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;
    xe_os_checkpoint(xe->os, "wa-whitelist: empty the two engines' whitelist slots");
    for (i = 0; i < 2; i++)
        xe_reg_sr_clear_whitelist(xe, &xe->gt.hw_engines[st_engines[i]]);
    xe_gt_fw_put(xe);

    st_base_take(xe, &base);
    ret = st_client_open(xe, &c, DRM_XE_ENGINE_CLASS_RENDER);
    if (!ret)
        ret = ct_queue_class(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_COPY, &q_bcs);
    if (ret)
        return st_fail(xe, ret);
    /* a client's batch is not privileged: the render engine's stores, then the copy engine's */
    bb.cs = c.batch;
    bb.len = 0;
    ct_srm(&bb, regs[0], CT_RESULT_ADDR + 0);
    ct_srm(&bb, regs[1], CT_RESULT_ADDR + 4);
    ct_srm(&bb, regs[3], CT_RESULT_ADDR + 12);
    ct_srm(&bb, regs[4], CT_RESULT_ADDR + 16);
    ct_emit(&bb, MI_BATCH_BUFFER_END);
    bb.cs = c.batch + 0x100;
    bb.len = 0;
    ct_srm(&bb, regs[2], CT_RESULT_ADDR + 8);
    ct_emit(&bb, MI_BATCH_BUFFER_END);

    for (pass = 0; pass < 2; pass++) {
        if (pass) {
            ret = xe_gt_fw_get(xe);
            if (ret)
                return st_fail(xe, ret);
            xe_os_checkpoint(xe->os, "wa-whitelist: write the two engines' whitelist slots, read them back");
            for (i = 0; i < 2; i++) {
                struct xe_hw_engine *hwe = &xe->gt.hw_engines[st_engines[i]];

                t->wl_entries[i] = hwe->reg_whitelist.count;
                if (!xe->opt.wa_no_whitelist)
                    xe_reg_sr_apply_whitelist(xe, hwe);
                t->wl_slots_bad[i] = xe_reg_sr_verify_whitelist(xe, hwe, &t->wl_slots_ok[i]);
                bad += t->wl_slots_bad[i] + hwe->reg_whitelist.errors;
            }
            xe_gt_fw_put(xe);
            if (xe->opt.wa_no_whitelist)
                xe_info(xe, "wa-no-whitelist: the lists are not written into the slots, as the config asks; this "
                        "stage must fail");
            if (bad || !t->wl_entries[0] || !t->wl_entries[1]) {
                xe_err(xe, "the whitelist slots do not hold the lists: rcs0 %u entr%s, %u slot(s) wrong; bcs0 %u, "
                       "%u wrong", t->wl_entries[0], t->wl_entries[0] == 1 ? "y" : "ies", t->wl_slots_bad[0],
                       t->wl_entries[1], t->wl_slots_bad[1]);
                return st_fail(xe, -XE_EIO);
            }
        }
        xe_os_checkpoint(xe->os, pass ? "wa-whitelist: a client's batches store the listed registers again" :
                                        "wa-whitelist: a client's batches store the listed registers, slots empty");
        for (k = 0; k < 5; k++)
            c.data[k] = ST_MARKER(k);
        ret = ct_run(xe, c.xef, c.q, CT_BATCH_ADDR, 0, c.sync[0], "the batch that stores registers on rcs0", NULL);
        if (!ret)
            ret = ct_run(xe, c.xef, q_bcs, CT_BATCH_ADDR + 0x400, 0, c.sync[1],
                         "the batch that stores a register on bcs0", NULL);
        if (ret)
            return st_fail(xe, ret);
        for (k = 0; k < 5; k++)
            (pass ? t->wl_after : t->wl_before)[k] = c.data[k];
    }

    for (k = 0; k < 3; k++) {
        /* refused: nothing was stored (the marker is still there), or zero was */
        const bool refused_before = t->wl_before[k] == ST_MARKER(k) || !t->wl_before[k];

        t->wl_refused_before += refused_before ? 1 : 0;
        if (t->wl_after[k] == ST_MARKER(k)) {
            t->wl_read_dropped++;
            xe_err(xe, "register %#x is on %s's whitelist, its slot reads back, and a batch's store of it was "
                   "dropped", regs[k], k == 2 ? "bcs0" : "rcs0");
            continue;
        }
        t->wl_read_allowed++;
        if (refused_before && t->wl_after[k])
            t->wl_proven++;
    }
    /* a context that has run has a timestamp: zero is not its value */
    if (!t->wl_after[2]) {
        bad++;
        xe_err(xe, "bcs0's context timestamp is on its whitelist, the slot reads back, and a batch's store of it "
               "gave zero: the card did not let the batch read it");
    }
    t->wl_value[0] = t->wl_after[0];
    t->wl_value[1] = t->wl_after[2];
    t->wl_other_read = (t->wl_after[3] != ST_MARKER(3) && t->wl_after[3] ? 1u : 0) |
                       (t->wl_after[4] != ST_MARKER(4) && t->wl_after[4] ? 2u : 0);
    if (!t->wl_read_dropped && !bad) {
        ret = st_whitelist_test_entry(xe, &c);
        if (ret)
            return st_fail(xe, ret);
    }
    st_client_close(xe, &c);
    if (!st_base_same(xe, &base, "wa-whitelist") || t->wl_read_dropped || bad)
        return -XE_EIO;

    t->whitelist_ok = true;
    if (t->wl_test_ran)
        xe_info(xe, "a slot at work: register %#x (RING_CMD_CCTL of rcs0, on no list) holds %#x; a client's batch "
                "stored it as %#x, then as %#x with a read-only entry for it in slot %u, then as %#x with the slot "
                "emptied again: %s", t->wl_test_reg, t->wl_test_mmio, t->wl_test_before, t->wl_test_with,
                t->wl_test_slot, t->wl_test_after,
                t->wl_test_shown ? "the entry, and nothing else, is what gave the batch the register" :
                "that does not show what a slot does on this card");
    xe_info(xe, "the whitelists are in place: rcs0 %u entr%s, bcs0 %u, all %u slots of each read back. A client's "
            "batches stored OAG_OASTATUS, OAG_OAHEADPTR and bcs0's context timestamp as %#x, %#x, %#x with the "
            "slots empty and as %#x, %#x, %#x with the lists in them: %u of the three the card refused before, and "
            "%u of those it gave afterwards%s. OAG_OATAILPTR, beside a listed register, was stored as %#x and "
            "RING_MI_MODE, on no list, as %#x", t->wl_entries[0], t->wl_entries[0] == 1 ? "y" : "ies",
            t->wl_entries[1], t->wl_slots_ok[0], t->wl_before[0], t->wl_before[1], t->wl_before[2], t->wl_after[0],
            t->wl_after[1], t->wl_after[2], t->wl_refused_before, t->wl_proven,
            t->wl_proven ? "" : " (the card gives them to any batch: what the slots do cannot be seen from one)",
            t->wl_after[3], t->wl_after[4]);
    return 0;
}

/* --- stage wa-context --------------------------------------------------------------------------------------- */

/* where the results of the stage's own contexts go in their page */
#define ST_RES_CHANGED      32u         /* the registers as the context that changed them read them back */
#define ST_RES_BCS          1023u       /* the copy engine's BLIT_CCTL as the new context reads it */
#define ST_RES_BCS_CHANGED  1022u

/*
 * What a context loads into a context register to make it differ from what the list asks for: the list's bits
 * turned round, the register's other bits as they are. For a masked register only those bits are named.
 */
static u32 st_changed_value(struct xe_device *xe, const struct xe_reg_sr_entry *e)
{
    const u32 flipped = ~e->set_bits & e->read_mask;

    if (e->reg.masked)
        return (e->read_mask << 16) | flipped;
    return (xe_reg_sr_entry_value(xe, e) & ~e->read_mask) | flipped;
}

int xe_gt_state_wa_lrc(struct xe_device *xe)
{
    struct xe_statetest *t = &xe->statetest;
    struct xe_hw_engine *rcs = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
    struct xe_hw_engine *bcs = &xe->gt.hw_engines[XE_HW_ENGINE_BCS0];
    const size_t rcs_size = xe_gt_lrc_size(XE_ENGINE_CLASS_RENDER);
    void *old[XE_ENGINE_CLASS_MAX] = { NULL };
    struct xe_exec_queue *q[4] = { NULL, NULL, NULL, NULL };
    struct xe_bo *batch = NULL, *result = NULL;
    const struct xe_reg_sr *sr = &rcs->reg_lrc;
    const struct xe_reg_sr_entry *blit = NULL;
    u32 svg_total = 0, n, bad = 0, dirty, in_image = 0, *cs;
    bool blit_in_image;
    const volatile u32 *res;
    struct st_base base;
    struct st_client c;
    struct ct_bb bb;
    unsigned int i, class;
    bool fw = false;
    int ret;

    if (!st_may_run(xe, t->whitelist_ok))
        return -XE_ENODEV;
    if (!xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER] || !xe->gt.default_lrc[XE_ENGINE_CLASS_COPY])
        return -XE_ENODEV;

    /* xe_gt_record_default_lrcs: xe_wa_process_lrc, xe_hw_engine_setup_default_lrc_state (done), xe_tuning_process_lrc */
    for (i = 0; i < 2; i++) {
        struct xe_hw_engine *hwe = &xe->gt.hw_engines[st_engines[i]];

        xe_wa_process_lrc(hwe);
        xe_tuning_process_lrc(hwe);
    }
    if (xe->opt.wa_no_lrc)
        xe_info(xe, "wa-no-lrc: the workaround batch loads no register and emits no state instruction, as the config "
                "asks; this stage must fail");
    t->lrc_entries[0] = rcs->reg_lrc.count;
    t->lrc_entries[1] = bcs->reg_lrc.count;
    if (rcs->reg_lrc.errors || bcs->reg_lrc.errors) {
        xe_err(xe, "entries of the context workaround and tuning tables could not be kept");
        return -XE_EINVAL;
    }
    t->svg_in_old = xe_lrc_count_state_instructions(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER], rcs_size, &svg_total);

    xe_os_checkpoint(xe->os, "wa-context: record the default context images again, from a workaround batch");
    ret = xe_gt_rerecord_default_lrcs(xe, old);
    if (ret)
        return ret;
    for (class = 0; class < XE_ENGINE_CLASS_MAX; class++)
        if (old[class])
            xe_os_free(xe->os, old[class], xe_gt_lrc_size((enum xe_engine_class)class));

    /* 1. the image the render engine saved: the registers it lists, and the state instructions */
    t->svg_in_new = xe_lrc_count_state_instructions(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER], rcs_size, NULL);
    for (n = 0; n < sr->count; n++) {
        const struct xe_reg_sr_entry *e = &sr->entry[n];
        u32 v = 0;

        if (!xe_lrc_image_find_reg(xe->gt.default_lrc[XE_ENGINE_CLASS_RENDER], rcs_size, e->reg.addr, &v))
            continue;
        in_image |= BIT(n);
        t->lrc_in_image++;
        if (!e->read_mask || (v & e->read_mask) == (e->set_bits & e->read_mask)) {
            t->lrc_image_ok++;
        } else {
            bad++;
            xe_err(xe, "the recorded image of rcs0 holds %#x for register %#x; of its bits %#x, %#x should be set",
                   v, e->reg.addr, e->read_mask, e->set_bits & e->read_mask);
        }
    }
    if (t->svg_in_new < t->svg_in_old) {
        bad++;
        xe_err(xe, "the image recorded from the workaround batch holds %u of the %u state instructions, the one "
               "before held %u", t->svg_in_new, svg_total, t->svg_in_old);
    }

    /*
     * 2. On each engine a context of the driver's own first changes the registers (a register that simply kept its
     * value in the engine would otherwise pass for one that was restored), reads them back, and leaves the engine;
     * then a new context, started from the new image, reads them: it must find what the image holds. Only a
     * register the image was found to hold is changed: one the image does not hold is not part of a context on
     * this card, nothing would put it back, and all that can be asked of it is that it has its value.
     */
    ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &batch);
    if (!ret)
        ret = xe_bo_create(xe, SZ_4K, XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT, &result);
    for (i = 0; i < 4 && !ret; i++)
        ret = xe_exec_queue_create(xe, &xe->gt.hw_engines[st_engines[i & 1]], NULL, ST_QUEUE_FLAGS, &q[i]);
    if (!ret) {
        ret = xe_gt_fw_get(xe);
        fw = !ret;
    }
    if (ret)
        goto out;
    xe_os_checkpoint(xe->os, "wa-context: a context changes the context registers; a new one must find them as recorded");
    res = result->vaddr;
    /* the render engine: the batch that changes and reads back, and (at dword 256) the batch that only reads */
    cs = batch->vaddr;
    for (n = 0, dirty = 0; n < sr->count; n++)
        dirty += (sr->entry[n].read_mask && (in_image & BIT(n))) ? 1 : 0;
    if (dirty) {
        *cs++ = MI_LOAD_REGISTER_IMM | MI_LRI_NUM_REGS(dirty);
        for (n = 0; n < sr->count; n++) {
            const struct xe_reg_sr_entry *e = &sr->entry[n];

            if (!e->read_mask || !(in_image & BIT(n)))
                continue;
            *cs++ = e->reg.addr;
            *cs++ = st_changed_value(xe, e);
        }
    }
    for (n = 0; n < sr->count; n++) {
        ((u32 *)result->vaddr)[ST_RES_CHANGED + n] = ST_MARKER(0x100 + n);
        *cs++ = ST_SRM_GGTT;
        *cs++ = sr->entry[n].reg.addr;
        *cs++ = result->ggtt + 4 * (ST_RES_CHANGED + n);
        *cs++ = 0;
    }
    *cs++ = MI_BATCH_BUFFER_END;
    cs = (u32 *)batch->vaddr + 256;
    for (n = 0; n < sr->count; n++) {
        ((u32 *)result->vaddr)[n] = ST_MARKER(n);
        *cs++ = ST_SRM_GGTT;
        *cs++ = sr->entry[n].reg.addr;
        *cs++ = result->ggtt + 4 * n;
        *cs++ = 0;
    }
    *cs++ = MI_BATCH_BUFFER_END;
    /* the copy engine's own context register (BLIT_CCTL): the same two batches, at dwords 512 and 640 */
    for (n = 0; n < bcs->reg_lrc.count; n++)
        if (bcs->reg_lrc.entry[n].reg.addr == BLIT_CCTL(bcs->mmio_base).addr)
            blit = &bcs->reg_lrc.entry[n];
    blit_in_image = blit && xe_lrc_image_find_reg(xe->gt.default_lrc[XE_ENGINE_CLASS_COPY],
                                                  xe_gt_lrc_size(XE_ENGINE_CLASS_COPY), blit->reg.addr, NULL);
    if (blit_in_image)
        t->lrc_in_image++;
    ((u32 *)result->vaddr)[ST_RES_BCS] = ST_MARKER(ST_RES_BCS);
    ((u32 *)result->vaddr)[ST_RES_BCS_CHANGED] = ST_MARKER(ST_RES_BCS_CHANGED);
    cs = (u32 *)batch->vaddr + 512;
    if (blit_in_image) {
        *cs++ = MI_LOAD_REGISTER_IMM | MI_LRI_NUM_REGS(1);
        *cs++ = blit->reg.addr;
        *cs++ = st_changed_value(xe, blit);
    }
    *cs++ = ST_SRM_GGTT;
    *cs++ = BLIT_CCTL(bcs->mmio_base).addr;
    *cs++ = result->ggtt + 4 * ST_RES_BCS_CHANGED;
    *cs++ = 0;
    *cs++ = MI_BATCH_BUFFER_END;
    cs = (u32 *)batch->vaddr + 640;
    *cs++ = ST_SRM_GGTT;
    *cs++ = BLIT_CCTL(bcs->mmio_base).addr;
    *cs++ = result->ggtt + 4 * ST_RES_BCS;
    *cs++ = 0;
    *cs++ = MI_BATCH_BUFFER_END;

    for (i = 0; i < 4; i++) {
        if (!q[i]->lrc.from_default) {
            xe_err(xe, "a new context did not start from the recorded default image%s",
                   xe->opt.client_empty_lrc ? " (client-empty-lrc: as the config asks)" : "");
            ret = -XE_EIO;
            goto out;
        }
    }
    ret = st_kernel_job(xe, q[0], batch->ggtt, "the context that changes the context registers");
    if (!ret)
        ret = st_kernel_job(xe, q[1], batch->ggtt + 512 * 4, "the context that changes the context registers");
    if (!ret)
        ret = st_kernel_job(xe, q[2], batch->ggtt + 256 * 4, "the new context's register read");
    if (!ret)
        ret = st_kernel_job(xe, q[3], batch->ggtt + 640 * 4, "the new context's register read");
    if (ret)
        goto out;
    for (n = 0; n < sr->count; n++) {
        const struct xe_reg_sr_entry *e = &sr->entry[n];

        t->lrc_reg[n] = e->reg.addr;
        t->lrc_want[n] = e->set_bits & e->read_mask;
        t->lrc_got[n] = res[n];
        if (!e->read_mask)
            continue;
        if ((in_image & BIT(n)) && (res[ST_RES_CHANGED + n] & e->read_mask) == (~e->set_bits & e->read_mask))
            t->lrc_dirtied++;
        t->lrc_ctx_checked++;
        if (res[n] != ST_MARKER(n) && (res[n] & e->read_mask) == (e->set_bits & e->read_mask)) {
            t->lrc_ctx_ok++;
        } else {
            bad++;
            xe_err(xe, "a new context on rcs0 reads %#x from register %#x (the context before it had made it %#x); of "
                   "its bits %#x, %#x should be set", res[n], e->reg.addr, res[ST_RES_CHANGED + n], e->read_mask,
                   e->set_bits & e->read_mask);
        }
    }
    if (blit) {
        if (blit_in_image && (res[ST_RES_BCS_CHANGED] & blit->read_mask) == (~blit->set_bits & blit->read_mask))
            t->lrc_dirtied++;
        t->lrc_ctx_checked++;
        if ((res[ST_RES_BCS] & blit->read_mask) == (blit->set_bits & blit->read_mask) &&
            res[ST_RES_BCS] != ST_MARKER(ST_RES_BCS)) {
            t->lrc_ctx_ok++;
        } else {
            bad++;
            xe_err(xe, "a new context on bcs0 reads %#x from BLIT_CCTL (the context before it had made it %#x); of its "
                   "bits %#x, %#x should be set", res[ST_RES_BCS], res[ST_RES_BCS_CHANGED], blit->read_mask,
                   blit->set_bits & blit->read_mask);
        }
    }

out:
    if (fw)
        xe_gt_fw_put(xe);
    for (i = 0; i < 4; i++)
        xe_gt_exec_queue_release(xe, q[i]);
    xe_bo_put(xe, result);
    xe_bo_put(xe, batch);
    if (ret)
        return ret;
    if (xe->wedged)
        return -XE_EIO;

    /*
     * 3. a client's new context. Its batch is not privileged and is given only some of these registers (for the
     * others an A750 stores zero), so what it stores is compared where it is a value, and the context itself is
     * looked at afterwards: the image the hardware saves when the context leaves the engine holds the registers
     * the context ran with.
     */
    st_base_take(xe, &base);
    xe_os_checkpoint(xe->os, "wa-context: a client's new context stores what a batch may read of them");
    ret = st_client_open(xe, &c, DRM_XE_ENGINE_CLASS_RENDER);
    if (ret)
        return st_fail(xe, ret);
    bb.cs = c.batch;
    bb.len = 0;
    for (n = 0; n < sr->count; n++) {
        c.data[n] = ST_MARKER(n);
        ct_srm(&bb, sr->entry[n].reg.addr, CT_RESULT_ADDR + 4 * n);
    }
    ct_emit(&bb, MI_BATCH_BUFFER_END);
    bb.cs = c.batch + 0x100;
    bb.len = 0;
    ct_emit(&bb, MI_BATCH_BUFFER_END);
    ret = ct_run(xe, c.xef, c.q, CT_BATCH_ADDR, 0, c.sync[0], "the client's batch that stores context registers", NULL);
    if (ret)
        return st_fail(xe, ret);
    for (n = 0; n < sr->count; n++) {
        const struct xe_reg_sr_entry *e = &sr->entry[n];
        const u32 want = e->set_bits & e->read_mask;

        if (c.data[n] == ST_MARKER(n) || (!c.data[n] && want)) {
            t->lrc_user_refused++;      /* nothing stored, or zero: not a register a batch is given */
            continue;
        }
        t->lrc_user_read++;
        if (!e->read_mask || (c.data[n] & e->read_mask) == want) {
            t->lrc_user_ok++;
        } else {
            bad++;
            xe_err(xe, "a client's new context reads %#x from register %#x; of its bits %#x, %#x should be set",
                   c.data[n], e->reg.addr, e->read_mask, want);
        }
    }
    {
        const struct xe_exec_queue *uq = xe_handle_lookup(&c.xef->queues, c.q);
        u32 q_other = 0;

        if (!uq)
            return st_fail(xe, -XE_ENOENT);
        xe_os_checkpoint(xe->os, "wa-context: the client's context as the hardware saved it");
        if (xe_gt_lrc_wait_saved(xe, uq, 20 * 1000)) {
            /* still loaded: another context of the client's takes the engine */
            t->lrc_user_forced = true;
            ret = ct_queue_class(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_RENDER, &q_other);
            if (!ret)
                ret = ct_run(xe, c.xef, q_other, CT_BATCH_ADDR + 0x400, 0, c.sync[1],
                             "the job that is to have the client's context saved", NULL);
            if (!ret && xe_gt_lrc_wait_saved(xe, uq, 100 * 1000)) {
                xe_err(xe, "the render engine did not save a client's context that another one replaced");
                ret = -XE_EIO;
            }
            if (ret)
                return st_fail(xe, ret);
        }
        for (n = 0; n < sr->count; n++) {
            const struct xe_reg_sr_entry *e = &sr->entry[n];
            u32 v = 0;

            if (!xe_lrc_image_find_reg(xe_lrc_image(&uq->lrc), rcs_size, e->reg.addr, &v))
                continue;
            t->lrc_user_in_image++;
            if (!e->read_mask || (v & e->read_mask) == (e->set_bits & e->read_mask)) {
                t->lrc_user_image_ok++;
            } else {
                bad++;
                xe_err(xe, "a client's context, saved after its job, holds %#x for register %#x; of its bits %#x, "
                       "%#x should be set", v, e->reg.addr, e->read_mask, e->set_bits & e->read_mask);
            }
        }
        if (t->lrc_user_in_image < (u32)st_popcount(in_image)) {
            bad++;
            xe_err(xe, "a client's context, saved after its job, holds %u of the %u context registers that the "
                   "default image holds", t->lrc_user_in_image, st_popcount(in_image));
        }
    }
    st_client_close(xe, &c);
    if (!st_base_same(xe, &base, "wa-context"))
        return -XE_EIO;

    if (bad || !t->lrc_ctx_checked) {
        xe_err(xe, "the default context images do not carry the context workarounds: %u check(s) failed (%u "
               "register(s) on rcs0's list, %u on bcs0's)", bad, t->lrc_entries[0], t->lrc_entries[1]);
        return -XE_EIO;
    }
    t->lrc_ok = true;
    xe_info(xe, "the default context images carry the context workarounds: rcs0's batch loaded %u register(s) and "
            "bcs0's %u; in the recorded images %u of them were found, %u with their value, and in rcs0's %u of %u "
            "state instructions (%u before); after another context had changed those the images hold (%u read back "
            "as changed) a new context of the driver's read %u of %u as set; a client's batch was given %u of them, "
            "%u as set, and refused %u; the client's context, as the hardware saved it %s, holds %u of them, %u as "
            "set",
            t->lrc_entries[0], t->lrc_entries[1], t->lrc_in_image, t->lrc_image_ok, t->svg_in_new, svg_total,
            t->svg_in_old, t->lrc_dirtied, t->lrc_ctx_ok, t->lrc_ctx_checked, t->lrc_user_read, t->lrc_user_ok,
            t->lrc_user_refused, t->lrc_user_forced ? "when another context took the engine" : "as soon as it was idle",
            t->lrc_user_in_image, t->lrc_user_image_ok);
    return 0;
}

/* --- stage mocs --------------------------------------------------------------------------------------------- */

int xe_gt_state_mocs(struct xe_device *xe)
{
    struct xe_statetest *t = &xe->statetest;
    u32 bad, first_bad = 0;
    int ret;

    if (!st_may_run(xe, t->lrc_ok))
        return -XE_ENODEV;
    /*
     * An observation, not a check: the GT's list once more. Since stage wa-gt wrote it nobody has held the GT
     * awake for long, so the GT has slept many times; the GuC has not been started again.
     */
    st_gt_kept(xe, &t->gt_unset_slept, &t->gt_unset_slept_first);
    if (t->gt_unset_slept)
        xe_info(xe, "the GT's workarounds and tunings, read again after the GT has slept: %u of %u do not hold their "
                "bits (the first: register %#x)", t->gt_unset_slept, t->gt_entries, t->gt_unset_slept_first);
    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return ret;
    t->mocs_before0 = xe_gt_mcr_unicast_read_any(xe, XEHP_LNCFCMOCS(0));
    if (!xe->opt.no_mocs) {
        xe_os_checkpoint(xe->os, "mocs: program the table");
        xe_mocs_init(xe);
    } else {
        xe_info(xe, "no-mocs: the table is not programmed, as the config asks; this stage must fail");
    }
    xe_os_checkpoint(xe->os, "mocs: read it back");
    bad = xe_mocs_verify(xe, &t->mocs_regs, &first_bad);
    t->mocs_ok_regs = t->mocs_regs - bad;
    t->mocs_first_bad = first_bad;
    if (bad)
        xe_err(xe, "%u of the %u MOCS registers do not hold the table; the first is LNCFCMOCS %u, which reads %#x", bad,
               t->mocs_regs, first_bad, xe_gt_mcr_unicast_read_any(xe, XEHP_LNCFCMOCS(first_bad)));
    xe_force_wake_put(xe, XE_FW_GT);
    if (bad || !t->mocs_regs)
        return -XE_EIO;

    t->mocs_ok = true;
    xe_info(xe, "the MOCS table is programmed: %u registers (two entries each) read back; the first held %#x before",
            t->mocs_regs, t->mocs_before0);
    return 0;
}

/* --- stage guc-pc ------------------------------------------------------------------------------------------- */

struct st_word_wait {
    const volatile u32 *word;
    u32 value;
};

static bool st_word_is(struct xe_device *xe, void *arg)
{
    const struct st_word_wait *w = arg;

    (void)xe;
    return *w->word == w->value;
}

int xe_gt_state_guc_pc(struct xe_device *xe)
{
    struct xe_statetest *t = &xe->statetest;
    struct xe_guc_pc *pc = &xe->guc.pc;
    const u32 timeout_ms = xe->opt.batch_timeout_ms ? xe->opt.batch_timeout_ms : ST_TIMEOUT_MS;
    const u32 failures0 = xe->guc.ct.fast_req_failures;
    struct st_word_wait at_wait;
    struct st_base base;
    struct st_client c;
    struct ct_bb bb;
    u64 start;
    int ret;

    if (!st_may_run(xe, t->mocs_ok))
        return -XE_ENODEV;
    if (xe->opt.no_slpc) {
        /* the switch that leaves frequency control off: the GuC was not even told it would be given it */
        t->pc_ok = true;
        xe_info(xe, "no-slpc: the GuC's frequency control is left off, as the config asks; the GT runs at the "
                "frequency the load of the firmware asked for");
        return 0;
    }

    xe_os_checkpoint(xe->os, "guc-pc: the pages shared with the GuC; the card's frequency range");
    ret = xe_guc_pc_init(xe);
    if (ret)
        return ret;
    xe_os_checkpoint(xe->os, "guc-pc: start the GuC's frequency control, bring its limits inside the card's");
    start = xe_os_time_us();
    ret = xe_guc_pc_start(xe);
    t->pc_start_us = (u32)(xe_os_time_us() - start);
    t->pc_state = xe_guc_pc_global_state(xe);
    if (ret) {
        xe_err(xe, "the GuC's frequency control could not be started (error %d); its state reads %u", -ret,
               t->pc_state);
        return ret;
    }
    if (xe->guc.ct.fast_req_failures != failures0) {
        xe_err(xe, "the GuC refused a frequency control request (error %#x hint %#x)", xe->guc.ct.last_error,
               xe->guc.ct.last_hint);
        return -XE_EPROTO;
    }

    ret = xe_guc_pc_get_min_freq(xe, &t->pc_min);
    if (!ret)
        ret = xe_guc_pc_get_max_freq(xe, &t->pc_max);
    if (ret) {
        xe_err(xe, "the GuC's frequency limits could not be read (error %d)", -ret);
        return ret;
    }
    if (!pc->rp0_freq || pc->rpn_freq > pc->rp0_freq || t->pc_max > pc->rp0_freq || t->pc_min > t->pc_max ||
        t->pc_min < pc->rpn_freq) {
        xe_err(xe, "the GuC's frequency limits are %u to %u MHz; the card's range is %u to %u MHz", t->pc_min,
               t->pc_max, pc->rpn_freq, pc->rp0_freq);
        return -XE_EIO;
    }

    /* idle: no context is on an engine; the wells are held awake so that the reading is not that of RC6 */
    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;
    t->pc_freq_idle = xe_guc_pc_get_act_freq(xe);
    xe_gt_fw_put(xe);
    xe_guc_pc_get_cur_freq(xe, &t->pc_req_idle);

    /* load: a client's job that stays on the render engine until the driver lets it go */
    st_base_take(xe, &base);
    xe_os_checkpoint(xe->os, "guc-pc: a job keeps the render engine busy; read the frequency meanwhile");
    ret = st_client_open(xe, &c, DRM_XE_ENGINE_CLASS_RENDER);
    if (ret)
        return st_fail(xe, ret);
    c.data[0] = 0;
    c.data[CT_SEMA_OFS / 4] = 0;
    bb.cs = c.batch;
    bb.len = 0;
    ct_sdi(&bb, CT_RESULT_ADDR, ST_MARKER(0x10ad));
    ct_emit(&bb, CT_SEMAPHORE_WAIT);
    ct_emit(&bb, CT_SEMA_GO);
    ct_emit(&bb, lower_32_bits(CT_RESULT_ADDR + CT_SEMA_OFS));
    ct_emit(&bb, upper_32_bits(CT_RESULT_ADDR + CT_SEMA_OFS));
    ct_emit(&bb, MI_BATCH_BUFFER_END);
    ret = ct_exec_once(xe, c.xef, c.q, CT_BATCH_ADDR, 0, c.sync[0]);
    if (!ret) {
        at_wait.word = &c.data[0];
        at_wait.value = ST_MARKER(0x10ad);
        ret = xe_guc_ct_wait(xe, st_word_is, &at_wait, timeout_ms * 1000, XE_WAIT_POLL);
    }
    if (ret) {
        xe_err(xe, "the job that is to keep the render engine busy did not start (error %d)", -ret);
        return st_fail(xe, ret);
    }
    start = xe_os_time_us();
    t->pc_freq_load_min = ~0u;
    for (;;) {
        const u32 f = xe_guc_pc_get_act_freq(xe);

        if (f < t->pc_freq_load_min)
            t->pc_freq_load_min = f;
        if (f > t->pc_freq_load_max)
            t->pc_freq_load_max = f;
        t->pc_load_passes++;
        if (xe_os_time_us() - start >= ST_LOAD_US)
            break;
        xe_os_usleep(ST_LOAD_SAMPLE_US);
    }
    xe_guc_pc_get_cur_freq(xe, &t->pc_req_load);
    t->pc_load_us = (u32)(xe_os_time_us() - start);
    c.data[CT_SEMA_OFS / 4] = CT_SEMA_GO;           /* the job goes on, and ends */
    ret = ct_wait(xe, c.xef, c.sync[0], NULL);
    if (ret) {
        xe_err(xe, "the job that kept the render engine busy did not end when it was let go (error %d)", -ret);
        return st_fail(xe, ret);
    }
    st_client_close(xe, &c);
    if (!st_base_same(xe, &base, "guc-pc"))
        return -XE_EIO;

    /* under load the GT is not asleep, and runs inside the limits; or at least differently from idle */
    if (!(t->pc_freq_load_max != t->pc_freq_idle ||
          (t->pc_freq_load_max && t->pc_freq_load_max + ST_FREQ_TOLERANCE >= t->pc_min &&
           t->pc_freq_load_max <= t->pc_max + ST_FREQ_TOLERANCE))) {
        xe_err(xe, "with a job on the render engine the GT ran at %u to %u MHz, as when idle (%u MHz), and that is "
               "outside the limits of %u to %u MHz", t->pc_freq_load_min, t->pc_freq_load_max, t->pc_freq_idle,
               t->pc_min, t->pc_max);
        return -XE_EIO;
    }
    if (t->pc_freq_load_max > pc->rp0_freq + ST_FREQ_TOLERANCE) {
        xe_err(xe, "with a job on the render engine the GT ran at up to %u MHz; the card's highest is %u MHz",
               t->pc_freq_load_max, pc->rp0_freq);
        return -XE_EIO;
    }

    t->pc_ok = true;
    xe_info(xe, "the GuC's frequency control runs: it reported itself running %u us after the start request; the "
            "card's range is %u to %u MHz (efficient: %u), the GuC's limits %u to %u MHz; idle the GT ran at %u MHz "
            "(%u asked for), with a job on the render engine at %u to %u MHz over %u readings in %u us (%u asked "
            "for); RC6 %s", t->pc_start_us, pc->rpn_freq, pc->rp0_freq, pc->rpe_freq, t->pc_min, t->pc_max,
            t->pc_freq_idle, t->pc_req_idle, t->pc_freq_load_min, t->pc_freq_load_max, t->pc_load_passes,
            t->pc_load_us, t->pc_req_load, pc->gucrc ? "is the GuC's now (pc-gucrc)" : "is left as it was found");
    return 0;
}

/* --- stage job-timer ---------------------------------------------------------------------------------------- */

int xe_gt_state_job_timer(struct xe_device *xe)
{
    struct xe_statetest *t = &xe->statetest;
    struct xe_job_timer *timer = &xe->job_timer;
    struct xe_hw_engine *rcs = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
    const u32 resets0 = xe->guc.resets_seen, bans0 = timer->bans, fired0 = timer->fired;
    const struct xe_syncobj *so;
    struct xe_exec_queue *q;
    struct st_base base;
    struct st_client c;
    struct ct_bb bb;
    u32 q_after = 0, checked = 0, slots_ok = 0, first_bad = 0;
    u64 start;
    int ret;

    if (!st_may_run(xe, t->pc_ok))
        return -XE_ENODEV;

    xe_os_checkpoint(xe->os, "job-timer: name the timer's function to the system");
    ret = xe_job_timer_install(xe);
    if (ret) {
        xe_err(xe, "the system gave no timer (error %d)", -ret);
        return ret;
    }
    if (xe->opt.no_job_timer)
        xe_info(xe, "no-job-timer: the timer is never set, as the config asks; this stage must fail");

    st_base_take(xe, &base);
    xe_os_checkpoint(xe->os, "job-timer: a client's job that never ends, and nobody waits for it");
    ret = st_client_open(xe, &c, DRM_XE_ENGINE_CLASS_RENDER);
    if (ret)
        return st_fail(xe, ret);
    q = xe_handle_lookup(&c.xef->queues, c.q);
    so = xe_handle_lookup(&c.xef->syncobjs, c.sync[0]);
    if (!q || !so)
        return st_fail(xe, -XE_ENOENT);
    q->job_timeout_ms = ST_TIMER_JOB_MS;
    q->selftest_hang = true;
    t->timer_timeout_ms = ST_TIMER_JOB_MS;

    /* the batch jumps to itself; a second one, further on, stores a value: for the job after it */
    bb.cs = c.batch;
    bb.len = 0;
    ct_emit(&bb, ST_BB_START_PPGTT);
    ct_emit(&bb, lower_32_bits(CT_BATCH_ADDR));
    ct_emit(&bb, upper_32_bits(CT_BATCH_ADDR));
    bb.cs = c.batch + 0x100;
    bb.len = 0;
    ct_sdi(&bb, CT_RESULT_ADDR, ST_MARKER(0xaf7e));
    ct_emit(&bb, MI_BATCH_BUFFER_END);
    c.data[0] = 0;

    start = xe_os_time_us();
    ret = ct_exec_once(xe, c.xef, c.q, CT_BATCH_ADDR, 0, c.sync[0]);
    if (ret) {
        xe_err(xe, "the job that never ends was not taken (error %d)", -ret);
        return st_fail(xe, ret);
    }
    /*
     * From here nothing looks at the context: no call of its client's is made, which is how a job's time limit was
     * kept until now. The driver only sleeps, as a thread with nothing to do would.
     */
    while (!(q->state & EXEC_QUEUE_STATE_BANNED) && xe_os_time_us() - start < 4ull * ST_TIMER_JOB_MS * 1000)
        xe_os_irq_wait(xe->os, 10 * 1000);
    t->timer_ban_us = (u32)(xe_os_time_us() - start);
    t->timer_fired = timer->fired - fired0;
    t->timer_bans = timer->bans - bans0;
    if (!(q->state & EXEC_QUEUE_STATE_BANNED) || !q->timer_banned || !t->timer_bans) {
        xe_err(xe, "the job has run for %u ms, its limit is %u ms, nobody waits for it, and its context is still "
               "there: the timer ran %u time(s) and took nothing away", t->timer_ban_us / 1000, ST_TIMER_JOB_MS,
               t->timer_fired);
        return st_fail(xe, -XE_ETIME);
    }
    if (!so->fence || !so->fence->signaled || so->fence->error != -XE_ETIME) {
        xe_err(xe, "the timer took the context away, but its job's fence does not say that the job ran out of time");
        return st_fail(xe, -XE_EIO);
    }

    /* the GuC takes the context off the engine now, by a reset if it must, and confirms; nobody polls for that */
    xe_os_checkpoint(xe->os, "job-timer: the timer took the context away; wait for the GuC to let go of it");
    start = xe_os_time_us();
    while ((q->state & EXEC_QUEUE_STATE_REGISTERED) && !xe->wedged &&
           xe_os_time_us() - start < (u64)ST_TIMER_GUC_MS * 1000)
        xe_os_irq_wait(xe->os, 10 * 1000);
    if (q->state & EXEC_QUEUE_STATE_REGISTERED) {
        xe_err(xe, "%u ms after the timer asked for it the GuC has not given the context up (state %#x)",
               (u32)((xe_os_time_us() - start) / 1000), q->state);
        return st_fail(xe, -XE_ETIMEDOUT);
    }
    t->timer_resets = xe->guc.resets_seen - resets0;

    /* the engine works again: a job on a new context of the same client */
    xe_os_checkpoint(xe->os, "job-timer: a job on a new context");
    ret = ct_queue_class(xe, c.xef, c.vm, DRM_XE_ENGINE_CLASS_RENDER, &q_after);
    if (!ret)
        ret = ct_run(xe, c.xef, q_after, CT_BATCH_ADDR + 0x400, 0, c.sync[1], "the job after the one that never ended",
                     NULL);
    if (!ret && c.data[0] != ST_MARKER(0xaf7e)) {
        xe_err(xe, "the job after the one that never ended stored %#x, and %#x was found", ST_MARKER(0xaf7e),
               c.data[0]);
        ret = -XE_EIO;
    }
    if (ret)
        return st_fail(xe, ret);
    t->timer_after_ok = 1;

    /* what the engine reset cost: the GuC restores what is on its list, and nothing else comes back by itself */
    ret = xe_gt_fw_get(xe);
    if (ret)
        return st_fail(xe, ret);
    t->reset_engine_mismatches = xe_reg_sr_verify(xe, &rcs->reg_sr, "rcs0, after the engine reset", &checked);
    t->reset_slots_bad = xe_reg_sr_verify_whitelist(xe, rcs, &slots_ok);
    t->reset_mocs_bad = xe_mocs_verify(xe, NULL, &first_bad);
    xe_gt_fw_put(xe);
    /* an observation: the GT's own list is on nobody's list of registers to restore */
    st_gt_kept(xe, &t->gt_unset_reset, &t->gt_unset_reset_first);

    st_client_close(xe, &c);
    if (!st_base_same(xe, &base, "job-timer"))
        return -XE_EIO;
    if (t->reset_engine_mismatches || t->reset_slots_bad || t->reset_mocs_bad) {
        xe_err(xe, "after the context was taken away (%u engine reset(s) reported), %u of rcs0's workaround "
               "register(s), %u of its whitelist slot(s) and %u MOCS register(s) no longer hold their values%s",
               t->timer_resets, t->reset_engine_mismatches, t->reset_slots_bad, t->reset_mocs_bad,
               xe->opt.guc_regset_linux ? " (guc-regset-linux: the GuC was not given the slots and the MOCS registers "
               "to restore, nor which copy of a replicated register)" : "");
        return -XE_EIO;
    }

    t->timer_ok = true;
    xe->serving = true;
    xe_info(xe, "the timer works: a job that never ends, with a limit of %u ms and nobody waiting, lost its context "
            "%u ms after it was submitted (the timer ran %u time(s)); the GuC reported %u engine reset(s) and gave "
            "the context up; a job on a new context ran; rcs0's %u workaround register(s), its %u whitelist slots "
            "and the MOCS table still hold their values; of the GT's %u, %u do not hold their bits (the first: "
            "register %#x). The device now serves processes", ST_TIMER_JOB_MS, t->timer_ban_us / 1000,
            t->timer_fired, t->timer_resets, checked, slots_ok, t->gt_entries, t->gt_unset_reset,
            t->gt_unset_reset_first);
    return 0;
}
