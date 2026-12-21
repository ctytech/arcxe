// SPDX-License-Identifier: MIT
/*
 * Handing a context to the GuC: register it, give it its scheduling policy, enable scheduling (which runs whatever
 * its ring holds), and later disable and deregister it again. The GuC reports each transition with an event on the
 * buffer channel.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_guc_submit.c: xe_guc_submit_init, guc_submit_fini, alloc_guc_id,
 * __release_guc_id, release_guc_id, the exec_queue_* state helpers, __guc_exec_queue_policy_*, init_policies,
 * set_min_preemption_timeout, __register_exec_queue, register_exec_queue, submit_exec_queue,
 * disable_scheduling_deregister, deregister_exec_queue, g2h_exec_queue_lookup, handle_sched_done,
 * xe_guc_sched_done_handler, handle_deregister_done, xe_guc_deregister_done_handler,
 * xe_guc_exec_queue_reset_handler, xe_guc_exec_queue_reset_failure_handler,
 * xe_guc_exec_queue_memory_cat_error_handler. Copyright (c) 2022 Intel Corporation.
 *
 * Any number of contexts, each with an ID from xe_guc_id_mgr.c and found again by it when the GuC reports on one.
 * Still missing: a scheduler in front (Linux's drm_sched: a job is submitted and waited for here), parallel
 * (multi-LRC) queues and suspend/resume. A job's time limit is kept by xe_exec.c. The lookup is a table in leaves where
 * Linux has an xarray; like it, storing into it can fail for want of memory.
 */
#include <string.h>

#include "xe_core.h"
#include "abi/guc_actions_abi.h"

#define SCHED_TRANSITION_TIMEOUT_US     (5u * 1000 * 1000)  /* Linux waits HZ * 5 for a pending enable */

static bool exec_queue_registered(const struct xe_exec_queue *q)      { return q->state & EXEC_QUEUE_STATE_REGISTERED; }
static bool exec_queue_enabled(const struct xe_exec_queue *q)         { return q->state & EXEC_QUEUE_STATE_ENABLED; }
static bool exec_queue_pending_enable(const struct xe_exec_queue *q)  { return q->state & EXEC_QUEUE_STATE_PENDING_ENABLE; }
static bool exec_queue_pending_disable(const struct xe_exec_queue *q) { return q->state & EXEC_QUEUE_STATE_PENDING_DISABLE; }
static bool exec_queue_destroyed(const struct xe_exec_queue *q)       { return q->state & EXEC_QUEUE_STATE_DESTROYED; }

/* --- context IDs, and finding a context by its ID ----------------------------------------------------------- */

int xe_guc_submit_init(struct xe_device *xe)
{
    struct xe_guc_submission_state *st = &xe->guc.submission_state;

    if (st->idm.bitmap)
        return 0;
    return xe_guc_id_mgr_init(xe, &st->idm, ~0u);
}

/* guc_submit_fini: every context must be gone by now. */
void xe_guc_submit_fini(struct xe_device *xe)
{
    struct xe_guc_submission_state *st = &xe->guc.submission_state;
    unsigned int leaf;

    if (st->queues)
        xe_err(xe, "%u context(s) still had a GuC ID when submission was shut down", st->queues);
    for (leaf = 0; leaf < XE_GUC_LOOKUP_LEAVES; leaf++) {
        if (!st->lookup[leaf])
            continue;
        xe_os_free(xe->os, st->lookup[leaf], XE_GUC_LOOKUP_LEAF * sizeof(st->lookup[leaf][0]));
        st->lookup[leaf] = NULL;
        st->leaf_used[leaf] = 0;
    }
    st->queues = 0;
    xe_guc_id_mgr_fini(xe, &st->idm);
}

/* The context the GuC calls guc_id, or NULL. */
struct xe_exec_queue *xe_guc_exec_queue_lookup(const struct xe_device *xe, u32 guc_id)
{
    const struct xe_guc_submission_state *st = &xe->guc.submission_state;

    if (guc_id >= GUC_ID_MAX || !st->lookup[guc_id / XE_GUC_LOOKUP_LEAF])
        return NULL;
    return st->lookup[guc_id / XE_GUC_LOOKUP_LEAF][guc_id % XE_GUC_LOOKUP_LEAF];
}

/* alloc_guc_id, as guc_exec_queue_init calls it: an ID for the context, and the way back from the ID. */
int xe_guc_exec_queue_init(struct xe_device *xe, struct xe_exec_queue *q)
{
    struct xe_guc_submission_state *st = &xe->guc.submission_state;
    unsigned int leaf;
    int id;

    id = xe_guc_id_mgr_reserve(&st->idm, 1);
    if (id < 0)
        return id;
    leaf = (unsigned int)id / XE_GUC_LOOKUP_LEAF;
    if (!st->lookup[leaf]) {
        st->lookup[leaf] = xe_os_alloc(xe->os, XE_GUC_LOOKUP_LEAF * sizeof(st->lookup[leaf][0]));
        if (!st->lookup[leaf]) {
            xe->heap_fail++;
            xe_guc_id_mgr_release(&st->idm, (unsigned int)id, 1);
            return -XE_ENOMEM;
        }
    }
    st->lookup[leaf][(unsigned int)id % XE_GUC_LOOKUP_LEAF] = q;
    st->leaf_used[leaf]++;
    st->queues++;
    q->guc_id = (u32)id;
    return 0;
}

/* release_guc_id. The GuC must have confirmed it forgot the context, or be stopped. */
void xe_guc_exec_queue_fini(struct xe_device *xe, struct xe_exec_queue *q)
{
    struct xe_guc_submission_state *st = &xe->guc.submission_state;
    const unsigned int leaf = q->guc_id / XE_GUC_LOOKUP_LEAF, slot = q->guc_id % XE_GUC_LOOKUP_LEAF;

    if (xe_guc_exec_queue_lookup(xe, q->guc_id) != q)
        return;
    st->lookup[leaf][slot] = NULL;
    if (!--st->leaf_used[leaf]) {
        xe_os_free(xe->os, st->lookup[leaf], XE_GUC_LOOKUP_LEAF * sizeof(st->lookup[leaf][0]));
        st->lookup[leaf] = NULL;
    }
    st->queues--;
    xe_guc_id_mgr_release(&st->idm, q->guc_id, 1);
}

/* The GuC is being reset: it will not remember any context. */
void xe_guc_submit_reset(struct xe_device *xe)
{
    struct xe_guc_submission_state *st = &xe->guc.submission_state;
    unsigned int leaf, slot;

    for (leaf = 0; leaf < XE_GUC_LOOKUP_LEAVES; leaf++) {
        if (!st->lookup[leaf])
            continue;
        for (slot = 0; slot < XE_GUC_LOOKUP_LEAF; slot++) {
            struct xe_exec_queue *q = st->lookup[leaf][slot];

            if (!q)
                continue;
            q->state &= ~(EXEC_QUEUE_STATE_REGISTERED | EXEC_QUEUE_STATE_ENABLED |
                          EXEC_QUEUE_STATE_PENDING_ENABLE | EXEC_QUEUE_STATE_PENDING_DISABLE |
                          EXEC_QUEUE_STATE_DESTROYED);
        }
    }
}

/*
 * After a sleep, before a context is registered with the new GuC (xe_pm.c): each context's ring is taken as executed
 * up to where it was written. The image in memory holds the head of the last time the context was switched out,
 * which may be before jobs that finished since; left so, the context would run them again when it is next
 * registered. Linux: guc_exec_queue_start, xe_lrc_set_ring_head(lrc, lrc->ring.tail).
 */
void xe_guc_submit_resume_rings(struct xe_device *xe)
{
    struct xe_guc_submission_state *st = &xe->guc.submission_state;
    unsigned int leaf, slot;

    for (leaf = 0; leaf < XE_GUC_LOOKUP_LEAVES; leaf++) {
        if (!st->lookup[leaf])
            continue;
        for (slot = 0; slot < XE_GUC_LOOKUP_LEAF; slot++) {
            struct xe_exec_queue *q = st->lookup[leaf][slot];

            if (!q || !q->lrc.bo.cpu)
                continue;
            xe_lrc_write_ctx_reg(&q->lrc, CTX_RING_HEAD, q->lrc.ring.tail);
            xe_lrc_set_ring_tail(&q->lrc, q->lrc.ring.tail);
            q->last_bind_gen = 0;
            q->state &= ~EXEC_QUEUE_STATE_SUBMITTED;
        }
    }
}

/* --- scheduling policy: a list of key/length/value entries -------------------------------------------------- */

struct exec_queue_policy {
    u32 count;
    struct guc_update_exec_queue_policy h2g;
};

static u32 __guc_exec_queue_policy_action_size(const struct exec_queue_policy *policy)
{
    return (u32)((sizeof(policy->h2g.header) + sizeof(policy->h2g.klv[0]) * policy->count) / sizeof(u32));
}

static void __guc_exec_queue_policy_start_klv(struct exec_queue_policy *policy, u32 guc_id)
{
    memset(policy, 0, sizeof(*policy));
    policy->h2g.header.action = XE_GUC_ACTION_HOST2GUC_UPDATE_CONTEXT_POLICIES;
    policy->h2g.header.guc_id = guc_id;
    policy->count = 0;
}

static void __guc_exec_queue_policy_add(struct exec_queue_policy *policy, u32 id, u32 data)
{
    if (policy->count >= GUC_CONTEXT_POLICIES_KLV_NUM_IDS)
        return;
    policy->h2g.klv[policy->count].kl = FIELD_PREP(GUC_KLV_0_KEY, id) | FIELD_PREP(GUC_KLV_0_LEN, 1);
    policy->h2g.klv[policy->count].value = data;
    policy->count++;
}

static int init_policies(struct xe_device *xe, struct xe_exec_queue *q)
{
    struct exec_queue_policy policy;
    u32 action[sizeof(policy.h2g) / sizeof(u32)];

    __guc_exec_queue_policy_start_klv(&policy, q->guc_id);
    __guc_exec_queue_policy_add(&policy, GUC_CONTEXT_POLICIES_KLV_ID_SCHEDULING_PRIORITY, q->sched_props.priority);
    __guc_exec_queue_policy_add(&policy, GUC_CONTEXT_POLICIES_KLV_ID_EXECUTION_QUANTUM, q->sched_props.timeslice_us);
    /* (Linux after v6.12 gives every queue this entry, zero for one without the hint. Here only a queue with the
     * hint has it: for every other queue the GuC is told what it was told before there was a hint.) */
    if (q->flags & EXEC_QUEUE_FLAG_LOW_LATENCY)
        __guc_exec_queue_policy_add(&policy, GUC_CONTEXT_POLICIES_KLV_ID_SLPM_GT_FREQUENCY, SLPC_CTX_FREQ_REQ_IS_COMPUTE);
    __guc_exec_queue_policy_add(&policy, GUC_CONTEXT_POLICIES_KLV_ID_PREEMPTION_TIMEOUT,
                                q->sched_props.preempt_timeout_us);

    memcpy(action, &policy.h2g, sizeof(policy.h2g));
    return xe_guc_ct_send(xe, action, __guc_exec_queue_policy_action_size(&policy), 0, 0);
}

static int set_min_preemption_timeout(struct xe_device *xe, struct xe_exec_queue *q)
{
    struct exec_queue_policy policy;
    u32 action[sizeof(policy.h2g) / sizeof(u32)];

    __guc_exec_queue_policy_start_klv(&policy, q->guc_id);
    __guc_exec_queue_policy_add(&policy, GUC_CONTEXT_POLICIES_KLV_ID_PREEMPTION_TIMEOUT, 1);

    memcpy(action, &policy.h2g, sizeof(policy.h2g));
    return xe_guc_ct_send(xe, action, __guc_exec_queue_policy_action_size(&policy), 0, 0);
}

/* --- register, submit --------------------------------------------------------------------------------------- */

static int __register_exec_queue(struct xe_device *xe, const struct guc_ctxt_registration_info *info)
{
    const u32 action[] = {
        XE_GUC_ACTION_REGISTER_CONTEXT,
        info->flags,
        info->context_idx,
        info->engine_class,
        info->engine_submit_mask,
        info->wq_desc_lo,
        info->wq_desc_hi,
        info->wq_base_lo,
        info->wq_base_hi,
        info->wq_size,
        info->hwlrca_lo,
        info->hwlrca_hi,
    };

    return xe_guc_ct_send(xe, action, ARRAY_SIZE(action), 0, 0);
}

/*
 * Tells the GuC about the context: its ID, the engines it may run on, and where its image is. The GuC does not
 * answer a registration it accepts; a refusal arrives as a failure message and is counted by the channel.
 */
int xe_guc_submit_register(struct xe_device *xe, struct xe_exec_queue *q)
{
    struct guc_ctxt_registration_info info;
    const u64 desc = xe_lrc_descriptor(&q->lrc);
    int ret;

    memset(&info, 0, sizeof(info));
    info.context_idx = q->guc_id;
    info.engine_class = xe_engine_class_to_guc_class(q->hwe->class);
    info.engine_submit_mask = q->logical_mask;
    info.hwlrca_lo = lower_32_bits(desc);
    info.hwlrca_hi = upper_32_bits(desc);
    info.flags = CONTEXT_REGISTRATION_FLAG_KMD;

    if (xe_guc_exec_queue_lookup(xe, q->guc_id) != q) {
        xe_err(xe, "a context without a GuC ID was to be registered");
        return -XE_EINVAL;
    }
    q->state |= EXEC_QUEUE_STATE_REGISTERED;
    ret = __register_exec_queue(xe, &info);
    if (!ret)
        ret = init_policies(xe, q);
    if (ret)
        xe_err(xe, "could not send the context's registration to the GuC (error %d)", -ret);
    return ret;
}

static bool queue_not_pending_enable(struct xe_device *xe, void *arg)
{
    const struct xe_exec_queue *q = arg;

    return !exec_queue_pending_enable(q) || (q->state & EXEC_QUEUE_STATE_RESET) || xe->guc.ct.fast_req_failures;
}

/*
 * Makes the ring's new tail visible in the context image and has the GuC schedule the context: the first time by
 * enabling scheduling for it (which the GuC confirms with an event, later), afterwards with a plain "schedule
 * this". Like Linux's, this returns once the message is in the ring.
 */
int xe_guc_submit_exec_queue(struct xe_device *xe, struct xe_exec_queue *q)
{
    u32 action[3];
    u32 g2h_len = 0, num_g2h = 0;
    u32 len = 0;
    int ret;

    if (!exec_queue_registered(q)) {
        xe_err(xe, "a context was submitted before it was registered with the GuC");
        return -XE_EINVAL;
    }

    xe_lrc_set_ring_tail(&q->lrc, q->lrc.ring.tail);

    if (!exec_queue_enabled(q)) {
        action[len++] = XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET;
        action[len++] = q->guc_id;
        action[len++] = GUC_CONTEXT_ENABLE;
        g2h_len = G2H_LEN_DW_SCHED_CONTEXT_MODE_SET;
        num_g2h = 1;
        q->state |= EXEC_QUEUE_STATE_PENDING_ENABLE | EXEC_QUEUE_STATE_ENABLED;
    } else {
        action[len++] = XE_GUC_ACTION_SCHED_CONTEXT;
        action[len++] = q->guc_id;
    }

    q->state |= EXEC_QUEUE_STATE_SUBMITTED;
    ret = xe_guc_ct_send(xe, action, len, g2h_len, num_g2h);
    if (ret)
        xe_err(xe, "could not send the context's submission to the GuC (error %d)", -ret);
    return ret;
}

/* --- waiting for a job -------------------------------------------------------------------------------------- */

struct job_wait {
    const struct xe_exec_queue *q;
    u32 seqno;
    u32 failures_before;
};

static bool job_done(struct xe_device *xe, void *arg)
{
    const struct job_wait *w = arg;

    if ((w->q->state & EXEC_QUEUE_STATE_RESET) || xe->guc.ct.fast_req_failures != w->failures_before)
        return true;
    /* the job's end marker, and the GuC's word that it enabled scheduling for the context */
    return xe_lrc_seqno(&w->q->lrc) == w->seqno && !exec_queue_pending_enable(w->q);
}

/*
 * Waits until the job with this sequence number has written its end marker. failures_before is what
 * ct.fast_req_failures held before the job was submitted. Returns 0, XE_EPROTO when the GuC refused a request
 * meanwhile, XE_EIO when it reset the engine under the context (a hang, a fault, a command the engine does not
 * take), XE_ETIMEDOUT, or what stopped the channel. Linux waits on the job's fence; here the wait sleeps until the
 * engine's user interrupt or a message from the GuC once both are unmasked, and polls before that.
 */
int xe_guc_submit_job_wait(struct xe_device *xe, struct xe_exec_queue *q, u32 seqno, u32 failures_before,
                           u32 timeout_ms)
{
    struct job_wait w = { .q = q, .seqno = seqno, .failures_before = failures_before };
    int ret;

    ret = xe_guc_ct_wait(xe, job_done, &w, timeout_ms * 1000, XE_WAIT_G2H | XE_WAIT_JOB);
    if (xe->guc.ct.fast_req_failures != failures_before)
        return -XE_EPROTO;
    if (q->state & EXEC_QUEUE_STATE_RESET)
        return -XE_EIO;
    return ret;
}

/* --- disable, deregister ------------------------------------------------------------------------------------ */

static bool queue_gone(struct xe_device *xe, void *arg)
{
    const struct xe_exec_queue *q = arg;

    return !exec_queue_registered(q) || xe->guc.ct.fast_req_failures;
}

/*
 * Takes the context away from the GuC: scheduling off (the GuC takes it off the engine first), then deregistered.
 * Returns 0 when the GuC confirmed both, so that nothing on the card refers to the context's memory any more.
 * Anything else means the caller must stop the hardware before freeing that memory.
 */
int xe_guc_submit_teardown(struct xe_device *xe, struct xe_exec_queue *q)
{
    const u32 action[] = {
        XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET,
        q->guc_id,
        GUC_CONTEXT_DISABLE,
    };
    const u32 failures_before = xe->guc.ct.fast_req_failures;
    int ret;

    if (!exec_queue_registered(q))
        return 0;
    if (!xe_guc_ct_enabled(xe))
        return -XE_ENODEV;

    if (exec_queue_destroyed(q)) {
        /* xe_guc_submit_teardown_start has asked already: only the GuC's confirmations are left to wait for */
        ret = 0;
    } else if (exec_queue_enabled(q)) {
        /* disable_scheduling_deregister: the deregistration is sent from the "scheduling done" handler */
        set_min_preemption_timeout(xe, q);
        ret = xe_guc_ct_wait(xe, queue_not_pending_enable, q, SCHED_TRANSITION_TIMEOUT_US, XE_WAIT_G2H);
        if (ret)
            return ret;
        q->state &= ~EXEC_QUEUE_STATE_ENABLED;
        q->state |= EXEC_QUEUE_STATE_PENDING_DISABLE | EXEC_QUEUE_STATE_DESTROYED;
        /* room for both events is reserved here: a handler may not reserve any */
        ret = xe_guc_ct_send(xe, action, ARRAY_SIZE(action),
                             G2H_LEN_DW_SCHED_CONTEXT_MODE_SET + G2H_LEN_DW_DEREGISTER_CONTEXT, 2);
    } else {
        /* registered but never enabled (__deregister_exec_queue) */
        const u32 dereg[] = { XE_GUC_ACTION_DEREGISTER_CONTEXT, q->guc_id };

        q->state |= EXEC_QUEUE_STATE_DESTROYED;
        ret = xe_guc_ct_send(xe, dereg, ARRAY_SIZE(dereg), G2H_LEN_DW_DEREGISTER_CONTEXT, 1);
    }
    if (ret)
        return ret;

    ret = xe_guc_ct_wait(xe, queue_gone, q, SCHED_TRANSITION_TIMEOUT_US, XE_WAIT_G2H);
    if (ret)
        return ret;
    if (xe->guc.ct.fast_req_failures != failures_before || exec_queue_registered(q))
        return -XE_EPROTO;
    q->state &= ~EXEC_QUEUE_STATE_SUBMITTED;
    return 0;
}

/*
 * The first half of xe_guc_submit_teardown, without any waiting: for the timer, which may not wait
 * (Linux: guc_exec_queue_timedout_job, which disables scheduling and lets the handlers do the rest). The GuC is
 * asked to take the context off its engine and forget it; its confirmations arrive like any message, and
 * xe_guc_submit_teardown, called later by whoever frees the context, waits only for what is still outstanding.
 * XE_EAGAIN: the GuC has not confirmed enabling the context yet, so it cannot be asked to disable it; try later.
 */
int xe_guc_submit_teardown_start(struct xe_device *xe, struct xe_exec_queue *q)
{
    const u32 action[] = {
        XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET,
        q->guc_id,
        GUC_CONTEXT_DISABLE,
    };

    if (!exec_queue_registered(q) || exec_queue_destroyed(q))
        return 0;
    if (!xe_guc_ct_enabled(xe))
        return -XE_ENODEV;

    if (exec_queue_enabled(q)) {
        if (exec_queue_pending_enable(q))
            return -XE_EAGAIN;
        set_min_preemption_timeout(xe, q);
        q->state &= ~EXEC_QUEUE_STATE_ENABLED;
        q->state |= EXEC_QUEUE_STATE_PENDING_DISABLE | EXEC_QUEUE_STATE_DESTROYED;
        return xe_guc_ct_send(xe, action, ARRAY_SIZE(action),
                              G2H_LEN_DW_SCHED_CONTEXT_MODE_SET + G2H_LEN_DW_DEREGISTER_CONTEXT, 2);
    } else {
        const u32 dereg[] = { XE_GUC_ACTION_DEREGISTER_CONTEXT, q->guc_id };

        q->state |= EXEC_QUEUE_STATE_DESTROYED;
        return xe_guc_ct_send(xe, dereg, ARRAY_SIZE(dereg), G2H_LEN_DW_DEREGISTER_CONTEXT, 1);
    }
}

/* --- what the GuC reports ----------------------------------------------------------------------------------- */

static struct xe_exec_queue *g2h_exec_queue_lookup(struct xe_device *xe, u32 guc_id)
{
    struct xe_exec_queue *q;

    if (guc_id >= GUC_ID_MAX) {
        xe_err(xe, "the GuC reports on context ID %u, which is not a valid one", guc_id);
        return NULL;
    }
    q = xe_guc_exec_queue_lookup(xe, guc_id);
    if (!q || !exec_queue_registered(q)) {
        xe_err(xe, "the GuC reports on context ID %u, which is not registered", guc_id);
        return NULL;
    }
    return q;
}

static void deregister_exec_queue(struct xe_device *xe, struct xe_exec_queue *q)
{
    const u32 action[] = {
        XE_GUC_ACTION_DEREGISTER_CONTEXT,
        q->guc_id,
    };

    /* sent from inside a handler: its reply's room was reserved with the request that led here */
    xe_guc_ct_send(xe, action, ARRAY_SIZE(action), 0, 0);
}

static void handle_sched_done(struct xe_device *xe, struct xe_exec_queue *q, u32 runnable_state)
{
    if (runnable_state == 1) {
        q->state &= ~EXEC_QUEUE_STATE_PENDING_ENABLE;
    } else {
        q->state &= ~EXEC_QUEUE_STATE_PENDING_DISABLE;
        deregister_exec_queue(xe, q);
    }
}

int xe_guc_sched_done_handler(struct xe_device *xe, const u32 *msg, u32 len)
{
    struct xe_exec_queue *q;
    u32 guc_id, runnable_state;

    if (len < 2)
        return -XE_EPROTO;
    guc_id = msg[0];
    runnable_state = msg[1];

    q = g2h_exec_queue_lookup(xe, guc_id);
    if (!q)
        return -XE_EPROTO;
    if (runnable_state > 1 ||
        (runnable_state == 1 && !exec_queue_pending_enable(q)) ||
        (runnable_state == 0 && !exec_queue_pending_disable(q))) {
        xe_err(xe, "the GuC confirms scheduling state %u for context %u, which is in state %#x", runnable_state,
               guc_id, q->state);
        return -XE_EPROTO;
    }
    handle_sched_done(xe, q, runnable_state);
    return 0;
}

int xe_guc_deregister_done_handler(struct xe_device *xe, const u32 *msg, u32 len)
{
    struct xe_exec_queue *q;

    if (len < 1)
        return -XE_EPROTO;
    q = g2h_exec_queue_lookup(xe, msg[0]);
    if (!q)
        return -XE_EPROTO;
    if (!exec_queue_destroyed(q) || exec_queue_pending_disable(q) || exec_queue_pending_enable(q) ||
        exec_queue_enabled(q)) {
        xe_err(xe, "the GuC confirms deregistering context %u, which is in state %#x", msg[0], q->state);
        return -XE_EPROTO;
    }
    q->state &= ~EXEC_QUEUE_STATE_REGISTERED;
    return 0;
}

/* The GuC reset the engine under the context: the context hung, or faulted. */
int xe_guc_exec_queue_reset_handler(struct xe_device *xe, const u32 *msg, u32 len)
{
    struct xe_exec_queue *q;

    if (len < 1)
        return -XE_EPROTO;
    q = g2h_exec_queue_lookup(xe, msg[0]);
    if (!q)
        return -XE_EPROTO;
    if (q->selftest_hang)
        xe_info(xe, "the GuC reset the engine under the self-test's context %u, as it had to", msg[0]);
    else
        xe_err(xe, "the GuC reset the engine under context %u (class %d, logical mask %#x)", msg[0], q->hwe->class,
               q->logical_mask);
    q->state |= EXEC_QUEUE_STATE_RESET;
    xe->guc.resets_seen++;
    return 0;
}

int xe_guc_exec_queue_reset_failure_handler(struct xe_device *xe, const u32 *msg, u32 len)
{
    if (len != 3)
        return -XE_EPROTO;
    xe_err(xe, "the GuC could not reset an engine: class %u, instance %u, reason %#x", msg[0], msg[1], msg[2]);
    xe->guc.resets_seen++;
    return 0;
}

/* The engine's page walk for this context failed: a page-table entry it needed is not valid. */
int xe_guc_exec_queue_memory_cat_error_handler(struct xe_device *xe, const u32 *msg, u32 len)
{
    struct xe_exec_queue *q;

    if (len < 1)
        return -XE_EPROTO;
    q = g2h_exec_queue_lookup(xe, msg[0]);
    if (!q)
        return -XE_EPROTO;
    xe_err(xe, "the GuC reports a memory fault (CAT error) in context %u: its page tables are wrong", msg[0]);
    q->state |= EXEC_QUEUE_STATE_RESET;
    xe->guc.cat_errors_seen++;
    return 0;
}
