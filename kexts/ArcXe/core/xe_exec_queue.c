// SPDX-License-Identifier: MIT
/*
 * An exec queue: one context on one engine, the thing jobs are submitted to.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_exec_queue.c (__xe_exec_queue_alloc, __xe_exec_queue_init,
 * xe_exec_queue_create, xe_exec_queue_create_class, xe_exec_queue_destroy / __xe_exec_queue_free) for a queue of
 * width 1, with the engine class's default scheduling properties from xe_hw_engine.c (hw_engine_init_early) and the
 * priority mapping of xe_guc_submit.c (xe_exec_queue_prio_to_guc). Copyright (c) 2021 Intel Corporation.
 *
 * A queue is an object of its own and gets its GuC context ID when it is made (guc_exec_queue_init). It is not
 * counted by reference as in Linux: whoever made it destroys it, after the GuC has let go of it.
 */
#include <string.h>

#include "xe_core.h"

#define XE_HW_ENGINE_TIMESLICE_US       (1 * 1000)
#define XE_HW_ENGINE_PREEMPT_TIMEOUT_US (640 * 1000)

int xe_exec_queue_create(struct xe_device *xe, struct xe_hw_engine *hwe, struct xe_vm *vm, u32 flags,
                         struct xe_exec_queue **out)
{
    struct xe_exec_queue *q;
    int ret;

    *out = NULL;
    if (!hwe || !hwe->name)
        return -XE_ENODEV;
    if (flags & ~(EXEC_QUEUE_FLAG_KERNEL | EXEC_QUEUE_FLAG_PERMANENT | EXEC_QUEUE_FLAG_HIGH_PRIORITY |
                  EXEC_QUEUE_FLAG_LOW_LATENCY))
        return -XE_EINVAL;
    /* only kernel queues can be permanent, or raise their own priority */
    if ((flags & (EXEC_QUEUE_FLAG_PERMANENT | EXEC_QUEUE_FLAG_HIGH_PRIORITY)) && !(flags & EXEC_QUEUE_FLAG_KERNEL))
        return -XE_EINVAL;

    q = xe_os_alloc(xe->os, sizeof(*q));
    if (!q) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    q->flags = flags;
    q->hwe = hwe;
    q->vm = vm;
    q->logical_mask = (u32)BIT(hwe->logical_instance);
    q->sched_props.timeslice_us = XE_HW_ENGINE_TIMESLICE_US;
    q->sched_props.preempt_timeout_us = XE_HW_ENGINE_PREEMPT_TIMEOUT_US;
    if ((flags & EXEC_QUEUE_FLAG_KERNEL) && (flags & EXEC_QUEUE_FLAG_HIGH_PRIORITY))
        q->sched_props.priority = GUC_CLIENT_PRIORITY_KMD_HIGH;     /* XE_EXEC_QUEUE_PRIORITY_KERNEL */
    else
        q->sched_props.priority = GUC_CLIENT_PRIORITY_KMD_NORMAL;   /* XE_EXEC_QUEUE_PRIORITY_NORMAL */

    ret = xe_lrc_init(xe, &q->lrc, hwe, vm, SZ_16K);
    if (ret)
        goto err_free;
    /* a context made from the default image has the engine's context registers in it already */
    q->lrc_regs_emitted = q->lrc.from_default;
    ret = xe_guc_exec_queue_init(xe, q);
    if (ret)
        goto err_lrc;
    if (vm)
        vm->queues++;
    *out = q;
    return 0;

err_lrc:
    xe_lrc_finish(xe, &q->lrc);
err_free:
    xe_os_free(xe->os, q, sizeof(*q));
    return ret;
}

/* A queue on the first engine of a class (on a DG2 no class the driver uses has more than one). */
int xe_exec_queue_create_class(struct xe_device *xe, struct xe_vm *vm, enum xe_engine_class class, u32 flags,
                               struct xe_exec_queue **out)
{
    struct xe_hw_engine *hwe, *hwe0 = NULL;
    unsigned int id;
    u32 logical_mask = 0;
    int ret;

    *out = NULL;
    for_each_hw_engine(hwe, xe, id) {
        if (hwe->class != class)
            continue;
        logical_mask |= (u32)BIT(hwe->logical_instance);
        if (!hwe0)
            hwe0 = hwe;
    }
    if (!logical_mask)
        return -XE_ENODEV;
    ret = xe_exec_queue_create(xe, hwe0, vm, flags, out);
    if (!ret)
        (*out)->logical_mask = logical_mask;
    return ret;
}

/* The caller has made sure neither the GuC nor the engine still refers to the context. */
void xe_exec_queue_destroy(struct xe_device *xe, struct xe_exec_queue *q)
{
    if (!q)
        return;
    xe_guc_exec_queue_fini(xe, q);
    xe_lrc_finish(xe, &q->lrc);
    if (q->vm && q->vm->queues)
        q->vm->queues--;
    xe_os_free(xe->os, q, sizeof(*q));
}
