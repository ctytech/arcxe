// SPDX-License-Identifier: MIT
/*
 * A client's contexts and the jobs it gives them.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_exec_queue.c (xe_exec_queue_create_ioctl with calc_validate_logical_mask
 * and the SET_PROPERTY extension, xe_exec_queue_destroy_ioctl, xe_exec_queue_get_property_ioctl), xe_exec.c
 * (xe_exec_ioctl) and what xe_guc_submit.c does around a job (guc_exec_queue_run_job, guc_exec_queue_timedout_job,
 * the handling of a context the GuC reset). Copyright (c) 2021-2022 Intel Corporation.
 *
 * Differences from Linux:
 *   - There is no scheduler in front of the GuC. An exec writes its job into the context's ring and tells the GuC
 *     at once. If the job must wait for something on its sync list, or the ring is full, the call answers
 *     XE_EAGAIN and is made again; Linux queues the job behind those and returns.
 *   - A job is found finished when somebody looks (xe_exec_queue_poll): a call of its client's, or, once the
 *     engines' interrupts are unmasked (level 7), the interrupt handler when the engine raises the job's user
 *     interrupt (xe_hw_fence_irq_run, Linux's of the same name in xe_hw_fence.c: the queues with unfinished jobs
 *     are on a list of their engine, as Linux's fences are on hwe->fence_irq). A job that never finishes is
 *     noticed when somebody waits for it, when its queue is destroyed, or, from level 8 on, by a timer
 *     (xe_job_timer_fn), and its context is taken away then.
 *   - A queue has one context on one engine (no parallel submission). A queue that names several engines of a class
 *     as its placements (Mesa names every decoder for a video queue) is put on one of them when it is made, the one
 *     with the fewest clients' contexts, and stays there; Linux hands the GuC all of them and the GuC chooses anew
 *     for every job.
 *   - A bind queue (DRM_XE_ENGINE_CLASS_VM_BIND) is a name and nothing more. Linux gives it a context on the copy
 *     engine, on which the page-table updates of the binds it is given run in order; here a bind is carried out by
 *     the CPU before its call returns (xe_vm.c), so there is nothing to run and nothing to order. The queue exists
 *     so that Mesa, which makes one for every Vulkan queue that can bind sparse memory, finds what it expects: it
 *     can be created, named in a bind, asked whether it is banned (never), and destroyed.
 *   - While any client has a context the GT is kept awake (Linux lets it sleep between jobs); client-no-fw=1
 *     switches that off.
 */
#include <string.h>

#include "xe_core.h"
#include "arcxe_uapi.h"

#define XE_HW_ENGINE_MAX_INSTANCE       9
#define MAX_USER_EXTENSIONS             16
#define XE_HW_ENGINE_TIMESLICE_MIN      1u
#define XE_HW_ENGINE_TIMESLICE_MAX      (10u * 1000 * 1000)
#define XE_JOB_TIMEOUT_MS               5000u

/* Linux's enum xe_exec_queue_priority, and xe_exec_queue_prio_to_guc */
#define XE_EXEC_QUEUE_PRIORITY_LOW      0u
#define XE_EXEC_QUEUE_PRIORITY_NORMAL   1u
#define XE_EXEC_QUEUE_PRIORITY_HIGH     2u

/* What a job takes in the ring at most: its commands, the context's registers before its first one, padding. */
#define JOB_RING_BYTES  ((MAX_JOB_SIZE_DW + 1 + 2 * XE_REG_SR_MAX) * 4u + 16u)

static u32 prio_to_guc(u32 prio)
{
    switch (prio) {
    case XE_EXEC_QUEUE_PRIORITY_LOW:    return GUC_CLIENT_PRIORITY_NORMAL;
    case XE_EXEC_QUEUE_PRIORITY_HIGH:   return GUC_CLIENT_PRIORITY_HIGH;
    default:                            return GUC_CLIENT_PRIORITY_KMD_NORMAL;
    }
}

/*
 * The engine a client names, if the driver has set it up: the render engine and the copy engine, instance 0, and
 * once the media stages have passed (xe_media.c) a video engine, named by its number among its class's engines in
 * order (Linux: the logical instance, which is what the engine query hands out).
 */
struct xe_hw_engine *xe_user_engine(struct xe_device *xe, const struct drm_xe_engine_class_instance *eci)
{
    struct xe_hw_engine *hwe = NULL, *e;
    enum xe_engine_class class;
    unsigned int id;

    if (eci->gt_id)
        return NULL;
    switch (eci->engine_class) {
    case DRM_XE_ENGINE_CLASS_RENDER:
        if (!eci->engine_instance)
            hwe = &xe->gt.hw_engines[XE_HW_ENGINE_RCS0];
        break;
    case DRM_XE_ENGINE_CLASS_COMPUTE:
        if (xe->gt.ccs_offered && !eci->engine_instance)
            hwe = &xe->gt.hw_engines[XE_HW_ENGINE_CCS0];
        break;
    case DRM_XE_ENGINE_CLASS_COPY:
        if (!eci->engine_instance)
            hwe = &xe->gt.hw_engines[XE_HW_ENGINE_BCS0];
        break;
    case DRM_XE_ENGINE_CLASS_VIDEO_DECODE:
    case DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE:
        if (!xe->media.offered)
            return NULL;
        class = eci->engine_class == DRM_XE_ENGINE_CLASS_VIDEO_DECODE ? XE_ENGINE_CLASS_VIDEO_DECODE :
                                                                         XE_ENGINE_CLASS_VIDEO_ENHANCE;
        for_each_hw_engine(e, xe, id)
            if (e->class == class && e->logical_instance == eci->engine_instance)
                hwe = e;
        break;
    default:
        break;
    }
    return hwe && hwe->name && hwe->ring_enabled ? hwe : NULL;
}

/* --- finishing, failing, taking away ------------------------------------------------------------------------ */

/* A queue with jobs not yet seen to finish is on its engine's list: that is where a user interrupt looks. */
static void queue_irq_link(struct xe_exec_queue *q)
{
    struct xe_hw_engine *hwe = q->hwe;

    if (q->irq_linked)
        return;
    q->irq_prev = NULL;
    q->irq_next = hwe->irq_queues;
    if (hwe->irq_queues)
        hwe->irq_queues->irq_prev = q;
    hwe->irq_queues = q;
    q->irq_linked = true;
}

static void queue_irq_unlink(struct xe_exec_queue *q)
{
    if (!q->irq_linked)
        return;
    if (q->irq_prev)
        q->irq_prev->irq_next = q->irq_next;
    else
        q->hwe->irq_queues = q->irq_next;
    if (q->irq_next)
        q->irq_next->irq_prev = q->irq_prev;
    q->irq_next = q->irq_prev = NULL;
    q->irq_linked = false;
}

static void queue_fail_pending(struct xe_device *xe, struct xe_exec_queue *q, int error)
{
    struct xe_fence *f;

    while ((f = q->pending)) {
        q->pending = f->next;
        f->next = NULL;
        xe_fence_signal(f, error);
        xe_fence_put(xe, f);
    }
    queue_irq_unlink(q);
}

static void queue_complete(struct xe_device *xe, struct xe_exec_queue *q)
{
    const u32 cur = xe_lrc_seqno(&q->lrc);
    struct xe_fence *f;

    while ((f = q->pending) && xe_seqno_passed(cur, f->seqno)) {
        q->pending = f->next;
        f->next = NULL;
        q->ring_done = f->ring_end;
        q->jobs_completed++;
        xe_fence_signal(f, 0);
        xe_fence_put(xe, f);
        /* the job behind it only has the engine from now on */
        if (q->pending)
            q->pending->submit_us = xe_os_time_us();
    }
    if (!q->pending)
        queue_irq_unlink(q);
}

/*
 * The engine raised a user interrupt: a job on it has ended. Every client's context on the engine that has
 * unfinished jobs is looked at, and the fences of those that have finished are signalled. Nothing here waits; a job
 * that should have finished and has not is left to whoever waits for it (xe_exec_queue_poll). Returns how many
 * jobs it found finished.
 */
u32 xe_hw_fence_irq_run(struct xe_device *xe, struct xe_hw_engine *hwe)
{
    struct xe_exec_queue *q, *next;
    u32 finished = 0;

    u32 walked = 0;

    for (q = hwe->irq_queues; q; q = next) {
        const u32 before = q->jobs_completed;

        /* this runs in the interrupt handler: it must end, whatever state the list is in */
        if (walked++ > xe->user_queues) {
            xe_err(xe, "%s: the list of contexts with unfinished jobs holds more than the %u contexts there are",
                   hwe->name, xe->user_queues);
            break;
        }
        next = q->irq_next;         /* q leaves the list when its last job has finished */
        queue_complete(xe, q);
        finished += q->jobs_completed - before;
    }
    return finished;
}

/*
 * The queue takes no more jobs, and the hardware is made to let go of its context: the GuC is asked to (which
 * resets the engine if the context does not yield), and if the GuC does not confirm, the GT is reset. Jobs that
 * had finished are finished; the rest fail with `error`. The queue stays, banned, until its client destroys it.
 */
void xe_exec_queue_ban(struct xe_device *xe, struct xe_exec_queue *q, int error, const char *why)
{
    if (q->state & EXEC_QUEUE_STATE_BANNED)
        return;
    q->state |= EXEC_QUEUE_STATE_BANNED;
    xe->client_bans++;
    xe_err(xe, "a client's context (GuC ID %u, on %s) is taken away: %s; %u of its %u jobs had finished", q->guc_id,
           q->hwe->name, why, q->jobs_completed, q->jobs_submitted);
    xe_gt_exec_queue_kill(xe, q);
    queue_complete(xe, q);
    queue_fail_pending(xe, q, error);
}

/* How long a job of this queue may run: the queue's own limit, the config's, or 5 s. */
u32 xe_exec_queue_job_timeout_ms(const struct xe_device *xe, const struct xe_exec_queue *q)
{
    if (q->job_timeout_ms)
        return q->job_timeout_ms;
    return xe->opt.client_job_timeout_ms ? xe->opt.client_job_timeout_ms : XE_JOB_TIMEOUT_MS;
}

/* --- the timer ---------------------------------------------------------------------------------------------- */

#define JOB_TIMER_RETRY_US      (10u * 1000)

static void job_timer_arm(struct xe_device *xe, u64 when_us)
{
    struct xe_job_timer *t = &xe->job_timer;

    if (!t->installed || xe->opt.no_job_timer)
        return;
    if (t->armed && t->deadline_us <= when_us)
        return;
    t->armed = true;
    t->deadline_us = when_us;
    t->arms++;
    xe_os_timer_arm(xe->os, when_us);
}

/*
 * xe_job_timer_fn: the time of the oldest unfinished job is up, as far as the timer knows. Every client's context
 * with unfinished jobs is looked at. One whose oldest job has run for longer than it may loses its context: the
 * queue takes no more jobs, its jobs fail, and the GuC is asked to take the context off the engine (which costs an
 * engine reset when the context does not yield). The same for a context the GuC has reset meanwhile and nobody has
 * looked at. Nothing here waits (os/xe_os.h): the GuC's confirmations are handled when they arrive, and the
 * context's memory is freed by its client, later. The timer is set again for the next job's time.
 *
 * Linux: the scheduler's timeout work calling guc_exec_queue_timedout_job, one per queue.
 */
void xe_job_timer_fn(void *arg)
{
    struct xe_device *xe = arg;
    struct xe_job_timer *t = &xe->job_timer;
    u64 now, next = 0;
    bool changed = false;
    unsigned int i;

    t->armed = false;
    t->fired++;
    if (!t->installed || xe->wedged)
        return;
    now = xe_os_time_us();

    for (i = 0; i < XE_NUM_HW_ENGINES; i++) {
        struct xe_hw_engine *hwe = &xe->gt.hw_engines[i];
        struct xe_exec_queue *q, *q_next;
        u32 walked = 0;

        for (q = hwe->irq_queues; q; q = q_next) {
            const u32 completed = q->jobs_completed;
            const char *why = NULL;
            int error = -XE_ETIME;
            u64 deadline;

            if (walked++ > xe->user_queues)
                break;
            q_next = q->irq_next;       /* q leaves the list when it has no job left */
            queue_complete(xe, q);
            changed |= q->jobs_completed != completed;
            if (!q->pending)
                continue;
            deadline = q->pending->submit_us + (u64)xe_exec_queue_job_timeout_ms(xe, q) * 1000;
            /*
             * A thread is taking it away this moment (xe_exec_queue_ban) and sleeps in its wait for the GuC: the
             * jobs are that thread's to fail, with the reason it found.
             */
            if (q->state & EXEC_QUEUE_STATE_BANNED)
                continue;
            if (q->state & EXEC_QUEUE_STATE_RESET) {
                why = "the GuC reset it (found by the timer)";
                error = -XE_ECANCELED;
            } else if (now >= deadline) {
                why = "a job did not finish in time (found by the timer)";
            }
            if (!why) {
                if (!next || deadline < next)
                    next = deadline;
                continue;
            }

            /* xe_exec_queue_ban, without the waiting */
            if (xe_gt_fw_get(xe)) {
                next = now + JOB_TIMER_RETRY_US;
                continue;
            }
            if (xe_guc_submit_teardown_start(xe, q) == -XE_EAGAIN) {
                /* the GuC has not confirmed enabling it yet: it cannot be told to disable it */
                xe_gt_fw_put(xe);
                t->retries++;
                next = now + JOB_TIMER_RETRY_US;
                continue;
            }
            xe_gt_fw_put(xe);
            q->state |= EXEC_QUEUE_STATE_BANNED;
            q->timer_banned = true;
            xe->client_bans++;
            t->bans++;
            if (error == -XE_ECANCELED)
                t->found_reset++;
            if (q->selftest_hang)
                xe_info(xe, "the self-test's context (GuC ID %u, on %s) is taken away by the timer: %s", q->guc_id,
                        q->hwe->name, why);
            else
                xe_err(xe, "a client's context (GuC ID %u, on %s) is taken away by the timer: %s; %u of its %u jobs "
                       "had finished", q->guc_id, q->hwe->name, why, q->jobs_completed, q->jobs_submitted);
            queue_complete(xe, q);
            queue_fail_pending(xe, q, error);
            changed = true;
        }
    }

    if (next)
        job_timer_arm(xe, next);
    /* fences have changed hands: whoever waits for one looks again */
    if (changed)
        xe_irq_wake(xe);
}

/* The timer's function is named to the OS layer. Nothing is armed before a client's job needs it. */
int xe_job_timer_install(struct xe_device *xe)
{
    struct xe_job_timer *t = &xe->job_timer;
    int ret;

    if (t->installed)
        return 0;
    ret = xe_os_timer_install(xe->os, xe_job_timer_fn, xe);
    if (ret)
        return ret;
    t->installed = true;
    t->armed = false;
    return 0;
}

void xe_job_timer_uninstall(struct xe_device *xe)
{
    struct xe_job_timer *t = &xe->job_timer;

    if (!t->installed)
        return;
    xe_os_timer_cancel(xe->os);
    xe_os_timer_uninstall(xe->os);
    t->installed = false;
    t->armed = false;
}

/*
 * Before a sleep (xe_pm.c): the jobs of clients' contexts that are on the card are let finish, for up to timeout_ms.
 * A context that still has one then is taken away, as the timer takes one whose job runs too long: it gets no more
 * jobs and its unfinished ones fail. Returns how many were. The caller is in the core and no client can submit.
 * (Linux: xe_pm_suspend evicts and suspends with the schedulers stopped; a job that is running is waited for.)
 */
u32 xe_exec_quiesce(struct xe_device *xe, u32 timeout_ms)
{
    const u64 deadline = xe_os_time_us() + (u64)timeout_ms * 1000;
    u32 banned = 0, rounds = 0;
    unsigned int i;

    for (;;) {
        struct xe_exec_queue *busy = NULL;

        for (i = 0; i < XE_NUM_HW_ENGINES && !busy; i++) {
            struct xe_exec_queue *q, *next;
            u32 walked = 0;

            for (q = xe->gt.hw_engines[i].irq_queues; q; q = next) {
                if (walked++ > xe->user_queues)
                    break;
                next = q->irq_next;         /* q leaves the list when it has no job left */
                queue_complete(xe, q);
                if (q->pending) {
                    busy = q;
                    break;
                }
            }
        }
        if (!busy)
            break;
        if (xe->wedged || (busy->state & EXEC_QUEUE_STATE_BANNED)) {
            queue_fail_pending(xe, busy, -XE_ECANCELED);
            continue;
        }
        if (xe_os_time_us() >= deadline) {
            /* one at a time: taking one away waits for the GuC, and the lists may change meanwhile */
            if (rounds++ > 2 * XE_FILE_MAX_QUEUES * 8u) {
                queue_fail_pending(xe, busy, -XE_ECANCELED);
                continue;
            }
            xe_exec_queue_ban(xe, busy, -XE_ECANCELED, "the system went to sleep before its job finished");
            if (busy->pending)
                queue_fail_pending(xe, busy, -XE_ECANCELED);
            banned++;
            continue;
        }
        (void)xe_irq_wait(xe, 1000);
    }
    return banned;
}

/* Looks at what the queue's context has got done, without waiting. */
void xe_exec_queue_poll(struct xe_device *xe, struct xe_exec_queue *q)
{
    const u32 timeout_ms = xe_exec_queue_job_timeout_ms(xe, q);

    if (!q->pending)
        return;
    if (xe->wedged) {
        queue_fail_pending(xe, q, -XE_ECANCELED);
        return;
    }
    queue_complete(xe, q);
    if (!q->pending)
        return;
    if (q->state & EXEC_QUEUE_STATE_BANNED) {
        queue_fail_pending(xe, q, -XE_ECANCELED);
    } else if (q->state & EXEC_QUEUE_STATE_RESET) {
        /* the GuC reset the engine under it, or its address space faulted */
        xe_exec_queue_ban(xe, q, -XE_ECANCELED, "the GuC reset it (a hang, a fault, or a command the engine does not take)");
    } else if (xe_os_time_us() - q->pending->submit_us > (u64)timeout_ms * 1000) {
        xe_exec_queue_ban(xe, q, -XE_ETIME, "a job did not finish in time");
    } else {
        /* whoever waits for this job looks again when its time is up, whether or not an interrupt comes */
        xe_again_at(xe, q->pending->submit_us + (u64)timeout_ms * 1000 + 1);
    }
}

/* Everything a client's queue holds, and the queue. The handle is gone already. */
void xe_exec_queue_user_destroy(struct xe_device *xe, struct xe_exec_queue *q)
{
    if (!q)
        return;
    if (q->flags & EXEC_QUEUE_FLAG_VM) {
        /* a bind queue: no context, no jobs, nothing on the card */
        xe_os_free(xe->os, q, sizeof(*q));
        return;
    }
    queue_complete(xe, q);
    xe_gt_exec_queue_kill(xe, q);
    queue_complete(xe, q);
    queue_fail_pending(xe, q, -XE_ECANCELED);
    /* no job is left, so it is on no list: the handler must never find a context that has been freed */
    if (q->irq_linked) {
        xe_err(xe, "a context without unfinished jobs was still on the list of %s", q->hwe->name);
        queue_irq_unlink(q);
    }
    xe_fence_put(xe, q->last);
    q->last = NULL;
    if (q->hwe->user_queues)
        q->hwe->user_queues--;
    xe_exec_queue_destroy(xe, q);

    if (xe->user_queues)
        xe->user_queues--;
    if (!xe->user_queues && xe->user_fw_held) {
        xe_gt_fw_put(xe);
        xe->user_fw_held = false;
    }
}

/* --- DRM_IOCTL_XE_EXEC_QUEUE_CREATE --------------------------------------------------------------------------- */

struct queue_props {
    u32 priority;
    u32 timeslice_us;
    bool set_timeslice;
};

/* A bind queue. Its extensions are read and checked as any queue's are; what they set has nothing to act on. */
static int bind_queue_create(struct xe_device *xe, struct xe_file *xef, struct drm_xe_exec_queue_create *args,
                             const struct drm_xe_engine_class_instance *eci);

static int exec_queue_user_extensions(struct xe_device *xe, const struct xe_file *xef, u64 extensions,
                                      struct queue_props *props)
{
    unsigned int depth;

    for (depth = 0; extensions; depth++) {
        struct drm_xe_ext_set_property ext;
        int ret;

        if (depth >= MAX_USER_EXTENSIONS)
            return -XE_E2BIG;
        ret = xe_os_copy_from_user(xe->os, xef->task, extensions, &ext.base, sizeof(ext.base));
        if (ret)
            return ret;
        if (ext.base.pad || ext.base.name != DRM_XE_EXEC_QUEUE_EXTENSION_SET_PROPERTY)
            return -XE_EINVAL;
        ret = xe_os_copy_from_user(xe->os, xef->task, extensions, &ext, sizeof(ext));
        if (ret)
            return ret;
        if (ext.pad || ext.reserved[0] || ext.reserved[1])
            return -XE_EINVAL;

        switch (ext.property) {
        case DRM_XE_EXEC_QUEUE_SET_PROPERTY_PRIORITY:
            if (ext.value > XE_EXEC_QUEUE_PRIORITY_HIGH)
                return -XE_EINVAL;
            /* xe_exec_queue_device_get_max_priority: above normal takes privilege */
            if (ext.value > (xef->admin ? XE_EXEC_QUEUE_PRIORITY_HIGH : XE_EXEC_QUEUE_PRIORITY_NORMAL))
                return -XE_EPERM;
            props->priority = (u32)ext.value;
            break;
        case DRM_XE_EXEC_QUEUE_SET_PROPERTY_TIMESLICE:
            if (ext.value < XE_HW_ENGINE_TIMESLICE_MIN || ext.value > XE_HW_ENGINE_TIMESLICE_MAX)
                return -XE_EINVAL;
            props->timeslice_us = (u32)ext.value;
            props->set_timeslice = true;
            break;
        default:
            return -XE_EINVAL;
        }
        extensions = ext.base.next_extension;
    }
    return 0;
}

int xe_exec_queue_create_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_xe_exec_queue_create *args = arg;
    struct drm_xe_engine_class_instance eci[XE_HW_ENGINE_MAX_INSTANCE];
    struct queue_props props = { .priority = XE_EXEC_QUEUE_PRIORITY_NORMAL };
    struct xe_hw_engine *hwe = NULL;
    struct xe_exec_queue *q;
    struct xe_vm *vm;
    u32 len, i, id = 0;
    int ret;

    if ((args->flags & ~(u32)DRM_XE_EXEC_QUEUE_LOW_LATENCY_HINT) || args->reserved[0] || args->reserved[1])
        return -XE_EINVAL;
    /* (a device that says it takes no hint is given none by Mesa; one that comes all the same is not an error) */
    len = (u32)args->width * args->num_placements;
    if (!len || len > XE_HW_ENGINE_MAX_INSTANCE)
        return -XE_EINVAL;
    ret = xe_os_copy_from_user(xe->os, xef->task, args->instances, eci, (size_t)len * sizeof(eci[0]));
    if (ret)
        return ret;
    if (eci[0].gt_id)
        return -XE_EINVAL;
    if (eci[0].engine_class == DRM_XE_ENGINE_CLASS_VM_BIND)
        return bind_queue_create(xe, xef, args, eci);
    /* one queue over several engines at once: not ported, and Mesa does not ask for one */
    if (args->width != 1)
        return -XE_EOPNOTSUPP;

    /*
     * calc_validate_logical_mask, for a queue of width 1: every placement an engine of one class. The queue goes
     * on the one of them that has the fewest clients' contexts, the first named among equals.
     */
    for (i = 0; i < len; i++) {
        struct xe_hw_engine *e = xe_user_engine(xe, &eci[i]);

        if (!e || (hwe && e->class != hwe->class))
            return -XE_EINVAL;
        if (!hwe || e->user_queues < hwe->user_queues)
            hwe = e;
    }

    vm = xe_handle_lookup(&xef->vms, args->vm_id);
    if (!vm)
        return -XE_ENOENT;
    ret = exec_queue_user_extensions(xe, xef, args->extensions, &props);
    if (ret)
        return ret;

    /* the GT stays awake while clients have contexts; taken before the first one exists */
    if (!xe->user_queues && !xe->opt.client_no_fw) {
        ret = xe_gt_fw_get(xe);
        if (ret)
            return ret;
        xe->user_fw_held = true;
    }
    ret = xe_exec_queue_create(xe, hwe, vm,
                               !xe->opt.no_low_latency &&
                               ((args->flags & DRM_XE_EXEC_QUEUE_LOW_LATENCY_HINT) || xe->opt.all_low_latency) ?
                               EXEC_QUEUE_FLAG_LOW_LATENCY : 0, &q);
    if (!ret) {
        q->xef = xef;
        q->sched_props.priority = prio_to_guc(props.priority);
        if (props.set_timeslice)
            q->sched_props.timeslice_us = props.timeslice_us;
        ret = xe_handle_alloc(xe, &xef->queues, q, &id);
        if (ret)
            xe_exec_queue_destroy(xe, q);
    }
    if (ret) {
        if (!xe->user_queues && xe->user_fw_held) {
            xe_gt_fw_put(xe);
            xe->user_fw_held = false;
        }
        return ret;
    }
    xe->user_queues++;
    hwe->user_queues++;
    args->exec_queue_id = id;
    return 0;
}

static int bind_queue_create(struct xe_device *xe, struct xe_file *xef, struct drm_xe_exec_queue_create *args,
                             const struct drm_xe_engine_class_instance *eci)
{
    struct queue_props props = { .priority = XE_EXEC_QUEUE_PRIORITY_NORMAL };
    struct xe_exec_queue *q;
    u32 id = 0;
    int ret;

    if (args->width != 1 || args->num_placements != 1 || eci[0].engine_instance)
        return -XE_EINVAL;
    ret = exec_queue_user_extensions(xe, xef, args->extensions, &props);
    if (ret)
        return ret;
    q = xe_os_alloc(xe->os, sizeof(*q));
    if (!q) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    q->flags = EXEC_QUEUE_FLAG_VM;
    q->xef = xef;
    ret = xe_handle_alloc(xe, &xef->queues, q, &id);
    if (ret) {
        xe_os_free(xe->os, q, sizeof(*q));
        return ret;
    }
    args->exec_queue_id = id;
    return 0;
}

int xe_exec_queue_destroy_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    const struct drm_xe_exec_queue_destroy *args = arg;
    struct xe_exec_queue *q;

    if (args->pad || args->reserved[0] || args->reserved[1])
        return -XE_EINVAL;
    q = xe_handle_remove(xe, &xef->queues, args->exec_queue_id);
    if (!q)
        return -XE_ENOENT;
    xe_exec_queue_user_destroy(xe, q);
    return 0;
}

int xe_exec_queue_get_property_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_xe_exec_queue_get_property *args = arg;
    struct xe_exec_queue *q;

    if (args->extensions || args->reserved[0] || args->reserved[1])
        return -XE_EINVAL;
    q = xe_handle_lookup(&xef->queues, args->exec_queue_id);
    if (!q)
        return -XE_ENOENT;
    if (args->property != DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN)
        return -XE_EINVAL;
    xe_exec_queue_poll(xe, q);          /* (a bind queue has no jobs to look at) */
    args->value = xe->wedged || (q->state & (EXEC_QUEUE_STATE_BANNED | EXEC_QUEUE_STATE_RESET)) ? 1 : 0;
    return 0;
}

/* --- DRM_IOCTL_XE_EXEC --------------------------------------------------------------------------------------- */

static u32 ring_free(const struct xe_exec_queue *q)
{
    const u32 used = (q->lrc.ring.tail - q->ring_done) & (q->lrc.ring.size - 1);

    return q->lrc.ring.size - used;
}

int xe_exec_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    const struct drm_xe_exec *args = arg;
    struct xe_sync_entry syncs_s[XE_SYNC_STACK_MAX];
    struct xe_sync_entry *syncs = NULL;
    struct xe_exec_queue *q;
    struct xe_fence *f;
    u32 seqno;
    int ret;

    if (args->extensions || args->pad[0] || args->pad[1] || args->pad[2] || args->reserved[0] || args->reserved[1])
        return -XE_EINVAL;
    q = xe_handle_lookup(&xef->queues, args->exec_queue_id);
    if (!q)
        return -XE_ENOENT;
    /* a bind queue takes binds, not batches */
    if (q->flags & EXEC_QUEUE_FLAG_VM)
        return -XE_EINVAL;
    if (args->num_batch_buffer > 1)
        return -XE_EINVAL;
    xe_exec_queue_poll(xe, q);
    if (q->state & (EXEC_QUEUE_STATE_BANNED | EXEC_QUEUE_STATE_RESET))
        return -XE_ECANCELED;

    ret = xe_sync_parse_buf(xe, xef, args->syncs, args->num_syncs, syncs_s, ARRAY_SIZE(syncs_s), &syncs);
    if (ret)
        return ret;
    /* what the job is to wait for has not finished: Linux queues the job behind it, here the call is made again */
    if (xe_sync_in_pending(xe, syncs, args->num_syncs)) {
        ret = -XE_EAGAIN;
        goto out;
    }

    if (!args->num_batch_buffer) {
        /* no job: the sync objects get the fence of the queue's last one */
        xe_sync_signal_out(xe, syncs, args->num_syncs, q->last ? q->last : xe_fence_stub(xe));
        goto out;
    }
    /* a batch is commands: whole dwords, at an address the context's 48 bits can express */
    if (!args->address || (args->address & 3) || (args->address >> 48)) {
        ret = -XE_EINVAL;
        goto out;
    }
    if (ring_free(q) <= JOB_RING_BYTES) {
        ret = -XE_EAGAIN;
        goto out;
    }

    f = xe_fence_create(xe, q, 0);
    if (!f) {
        ret = -XE_ENOMEM;
        goto out;
    }
    ret = xe_gt_fw_get(xe);
    if (ret) {
        f->q = NULL;
        xe_fence_put(xe, f);
        goto out;
    }
    if (!(q->state & EXEC_QUEUE_STATE_REGISTERED))
        ret = xe_guc_submit_register(xe, q);
    if (ret) {
        xe_gt_fw_put(xe);
        f->q = NULL;
        xe_fence_put(xe, f);
        xe_exec_queue_ban(xe, q, -XE_ECANCELED, "the GuC did not take its registration");
        goto out;
    }

    seqno = q->lrc.next_seqno++;
    xe_ring_ops_emit_job(xe, q, args->address, seqno);
    f->seqno = seqno;
    f->ring_end = q->lrc.ring.tail;
    f->submit_us = xe_os_time_us();
    /* onto the end of the queue's list, which owns the reference */
    if (!q->pending) {
        q->pending = f;
    } else {
        struct xe_fence *tail = q->pending;

        while (tail->next)
            tail = tail->next;
        tail->next = f;
    }
    queue_irq_link(q);
    xe_fence_put(xe, q->last);
    q->last = xe_fence_get(f);
    q->jobs_submitted++;
    xe->client_jobs++;

    ret = xe_guc_submit_exec_queue(xe, q);
    xe_gt_fw_put(xe);
    if (ret) {
        /* the job is in the ring but the GuC was not told: the context cannot be used any further */
        xe_exec_queue_ban(xe, q, -XE_ECANCELED, "its job could not be handed to the GuC");
        goto out;
    }
    /* its time runs from now, if it is the queue's oldest; the timer looks no later than when that is up */
    job_timer_arm(xe, q->pending->submit_us + (u64)xe_exec_queue_job_timeout_ms(xe, q) * 1000 + 1);
    xe_sync_signal_out(xe, syncs, args->num_syncs, f);

out:
    xe_sync_free_buf(xe, syncs, args->num_syncs, syncs_s);
    return ret;
}
