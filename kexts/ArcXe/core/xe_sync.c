// SPDX-License-Identifier: MIT
/*
 * Fences and sync objects: how a client learns that a job has finished, and how it makes one job wait for another.
 *
 * Follows Linux v6.12 drivers/gpu/drm/xe/xe_sync.c (xe_sync_entry_parse, xe_sync_entry_signal,
 * xe_sync_entry_cleanup) and drivers/gpu/drm/drm_syncobj.c (drm_syncobj_create_ioctl, drm_syncobj_destroy_ioctl,
 * drm_syncobj_wait_ioctl and drm_syncobj_timeline_wait_ioctl with drm_syncobj_array_wait_timeout,
 * drm_syncobj_reset_ioctl, drm_syncobj_signal_ioctl, drm_syncobj_timeline_signal_ioctl, drm_syncobj_query_ioctl,
 * drm_syncobj_transfer_ioctl with drm_syncobj_find_fence, drm_syncobj_add_point). Copyright (c) 2021 Intel
 * Corporation; (c) 2017 Red Hat.
 *
 * The points of a timeline are not ported from anywhere. Linux keeps them as a dma_fence_chain, whose file
 * (drivers/dma-buf/dma-fence-chain.c) is GPL-2.0-only; what is here was written for this driver from what the
 * callers above need of it: a point stands for its fence and for everything before it, a value is looked for
 * along a run of ascending points, a point that is not later than the newest begins a new run, and what has
 * finished is forgotten.
 *
 * Differences from Linux: a wait does not sleep in this file. A fence is found finished when somebody looks (the
 * job's sequence number is compared with what its context wrote into its status page): the call itself, or the
 * interrupt handler at the job's user interrupt. A wait that finds nothing finished answers XE_EAGAIN ("not yet"),
 * and it is the OS layer that waits, without holding the driver's lock: with interrupts (level 7) its thread
 * sleeps until one has been handled, without them it pauses, and then it makes the call again. Every such call
 * looks at the sync objects afresh, so a sync object that is reset while somebody waits for it ends that wait
 * with XE_EINVAL, where Linux goes on waiting for the fence it found first. Sync files and file descriptors for
 * sync objects (DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, _FD_TO_HANDLE, _EVENTFD) cannot exist on a connection that is
 * not a file. A transfer that would have to wait for a fence to appear
 * (DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) is not ported. An absolute time is on the driver's clock
 * (xe_os_time_us), which DRM_IOCTL_ARCXE_INFO returns.
 */
#include <string.h>

#include "xe_core.h"
#include "arcxe_uapi.h"

/* --- fences -------------------------------------------------------------------------------------------------- */

/* A fence for job seqno of q. The caller owns the one reference. */
struct xe_fence *xe_fence_create(struct xe_device *xe, struct xe_exec_queue *q, u32 seqno)
{
    struct xe_fence *f = xe_os_alloc(xe->os, sizeof(*f));

    if (!f) {
        xe->heap_fail++;
        return NULL;
    }
    f->refs = 1;
    f->q = q;
    f->seqno = seqno;
    f->submit_us = xe_os_time_us();
    if (!q)
        f->signaled = true;
    return f;
}

struct xe_fence *xe_fence_get(struct xe_fence *f)
{
    if (f)
        f->refs++;
    return f;
}

void xe_fence_put(struct xe_device *xe, struct xe_fence *f)
{
    while (f) {
        struct xe_fence *prev;

        if (!f->refs) {
            xe_err(xe, "a fence was released more often than it was taken");
            return;
        }
        if (--f->refs)
            return;
        /*
         * A point lets go of what it stood for: its own fence (never a point itself, so this call goes one deep),
         * and what came before it. The latter in this loop and not by a call, because a timeline can be long and
         * the kernel's stack is not.
         */
        prev = f->is_point ? f->prev : NULL;
        if (f->is_point)
            xe_fence_put(xe, f->inner);
        if (f->set) {
            u32 i;

            for (i = 0; i < f->nset; i++)
                xe_fence_put(xe, f->set[i]);
            xe_os_free(xe->os, f->set, (size_t)f->nset * sizeof(*f->set));
        }
        xe_os_free(xe->os, f, sizeof(*f));
        f = prev;
    }
}

/* The job is over, one way or the other: nobody waits for it any more, and it no longer refers to its queue. */
void xe_fence_signal(struct xe_fence *f, int error)
{
    if (f->signaled)
        return;
    f->signaled = true;
    f->error = error;
    f->q = NULL;
}

/* The fence of something that is already done: what a signalled sync object holds (dma_fence_get_stub). */
struct xe_fence *xe_fence_stub(struct xe_device *xe)
{
    if (!xe->stub_fence)
        xe->stub_fence = xe_fence_create(xe, NULL, 0);
    return xe->stub_fence;
}

void xe_sync_fini(struct xe_device *xe)
{
    xe_fence_put(xe, xe->stub_fence);
    xe->stub_fence = NULL;
}

/*
 * Has a fence that is not a timeline point finished: a job's, looking at its queue if nobody has seen it finish
 * yet; the stub; or a set of jobs' fences, when each has.
 */
static bool fence_leaf_done(struct xe_device *xe, struct xe_fence *f)
{
    u32 i;

    if (f->set) {
        for (i = 0; i < f->nset; i++)
            if (!fence_leaf_done(xe, f->set[i]))
                return false;
        return true;
    }
    if (!f->signaled && f->q)
        xe_exec_queue_poll(xe, f->q);
    return f->signaled;
}

/* Has a fence finished? A timeline point has when its own fence and everything before it have. */
static bool fence_done(struct xe_device *xe, struct xe_fence *f)
{
    for (; f; f = f->prev) {
        if (!f->is_point)
            return fence_leaf_done(xe, f);
        if (!fence_leaf_done(xe, f->inner))
            return false;
    }
    return true;
}

/* The same without looking at anything: has it been seen to finish? */
static bool fence_leaf_signaled(const struct xe_fence *f)
{
    u32 i;

    if (!f->set)
        return f->signaled;
    for (i = 0; i < f->nset; i++)
        if (!f->set[i]->signaled)
            return false;
    return true;
}

/* --- timelines ----------------------------------------------------------------------------------------------- */

/* A timeline point that is on no timeline yet: made ahead of time, because putting a fence there must not fail. */
struct xe_fence *xe_fence_point_alloc(struct xe_device *xe)
{
    struct xe_fence *f = xe_os_alloc(xe->os, sizeof(*f));

    if (!f) {
        xe->heap_fail++;
        return NULL;
    }
    f->refs = 1;
    f->is_point = true;
    return f;
}

/*
 * Forgets the part of a timeline that can no longer matter: everything older than its oldest unfinished fence, or,
 * when nothing is unfinished, everything but its newest point. A point keeps the value of the one before it
 * (prev_point), so a value can still be looked for. Only what has been seen to finish counts; nothing is looked
 * at here.
 */
static void timeline_collect(struct xe_device *xe, struct xe_fence *head)
{
    struct xe_fence *keep = head, *n;

    for (n = head; n; n = n->prev) {
        if (!n->is_point) {
            /* what the sync object held before it became a timeline: the oldest there is */
            if (!fence_leaf_signaled(n))
                keep = NULL;
            break;
        }
        if (!fence_leaf_signaled(n->inner))
            keep = n;
    }
    if (keep && keep->prev) {
        xe_fence_put(xe, keep->prev);
        keep->prev = NULL;
    }
}

/*
 * The fence to wait for when waiting for `point` of what a sync object holds, *pf. Returns 0 with *pf that fence,
 * or NULL when the point and all before it finished so long ago that they are forgotten. Point 0 means the fence
 * as it is. XE_EINVAL: what the object holds is not a timeline that has got as far as that point.
 *
 * The reference is the sync object's: whoever keeps the fence takes one.
 */
static int fence_find_point(struct xe_fence **pf, u64 point)
{
    const struct xe_fence *head = *pf;
    struct xe_fence *f = *pf;

    if (!point)
        return 0;
    if (!head->is_point || head->point < point)
        return -XE_EINVAL;
    /*
     * Back along the newest run, to the oldest of its points that still covers the value. (The first point of a
     * run has no value before it, and neither has a fence that is not a point, so this stops by itself where the
     * run begins.)
     */
    while (f->prev_point >= point) {
        f = f->prev;
        if (!f)
            break;
    }
    *pf = f;
    return 0;
}

/*
 * drm_syncobj_add_point: `node` (from xe_fence_point_alloc) becomes the newest point of the timeline, standing for
 * `f` at `point`. What the sync object held until now, a timeline, a single fence or nothing, comes before it. A
 * point that is later than the newest continues its run. One that is not begins a new run, in which the values
 * before it cannot be found any more, and the timeline's value does not go back.
 */
void xe_syncobj_add_point(struct xe_device *xe, struct xe_syncobj *so, struct xe_fence *node, struct xe_fence *f,
                          u64 point)
{
    struct xe_fence *prev = so->fence;      /* the sync object's reference to it becomes the point's */

    node->inner = xe_fence_get(f);
    node->prev = prev;
    node->prev_point = 0;
    if (prev && prev->is_point && point > prev->point) {
        node->run = prev->run;
        node->prev_point = prev->point;
    } else {
        node->run = ++xe->timeline_runs;
        if (prev && prev->is_point && prev->point > point)
            point = prev->point;
    }
    node->point = point;
    so->fence = node;
    timeline_collect(xe, node);
    /* a thread that sleeps over this sync object is not told by any interrupt that it has a new point */
    if (xe_irq_armed(xe))
        xe_irq_wake(xe);
}

/*
 * What DRM_IOCTL_SYNCOBJ_QUERY reports for a sync object: 0 unless it is a timeline; the value of its newest point
 * when the last one submitted is asked for; else the value the timeline has reached: the newest point if all of
 * it has finished, otherwise the value before the oldest unfinished point of the newest run.
 */
static u64 timeline_query(struct xe_device *xe, struct xe_fence *head, bool last_submitted)
{
    struct xe_fence *last = head, *n;

    if (!head || !head->is_point)
        return 0;
    if (last_submitted)
        return head->point;
    for (n = head->prev; n && n->is_point; n = n->prev) {
        if (fence_leaf_done(xe, n->inner))
            continue;                   /* (Linux takes such a point out of the chain as it passes) */
        if (n->run != head->run)
            break;                      /* points were added out of order: what is before that is not counted */
        last = n;
    }
    return fence_done(xe, last) ? last->point : last->prev_point;
}

/* --- sync objects -------------------------------------------------------------------------------------------- */

void xe_syncobj_replace_fence(struct xe_device *xe, struct xe_syncobj *so, struct xe_fence *f)
{
    struct xe_fence *old = so->fence;

    so->fence = xe_fence_get(f);
    xe_fence_put(xe, old);
    /* a thread that sleeps over this sync object is not told by any interrupt that it changed hands */
    if (xe_irq_armed(xe))
        xe_irq_wake(xe);
}

void xe_syncobj_free(struct xe_device *xe, struct xe_syncobj *so)
{
    if (!so)
        return;
    xe_fence_put(xe, so->fence);
    xe_os_free(xe->os, so, sizeof(*so));
}

int xe_syncobj_create_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_syncobj_create *args = arg;
    struct xe_syncobj *so;
    u32 handle;
    int ret;

    if (args->flags & ~(u32)DRM_SYNCOBJ_CREATE_SIGNALED)
        return -XE_EINVAL;
    so = xe_os_alloc(xe->os, sizeof(*so));
    if (!so) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    if (args->flags & DRM_SYNCOBJ_CREATE_SIGNALED)
        so->fence = xe_fence_get(xe_fence_stub(xe));
    ret = xe_handle_alloc(xe, &xef->syncobjs, so, &handle);
    if (ret) {
        xe_syncobj_free(xe, so);
        return ret;
    }
    args->handle = handle;
    return 0;
}

int xe_syncobj_destroy_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    const struct drm_syncobj_destroy *args = arg;
    struct xe_syncobj *so;

    if (args->pad)
        return -XE_EINVAL;
    so = xe_handle_remove(xe, &xef->syncobjs, args->handle);
    if (!so)
        return -XE_EINVAL;
    xe_syncobj_free(xe, so);
    return 0;
}

/* The handles of a call, copied in and looked up (drm_syncobj_array_find). The caller frees *out. */
static int syncobj_array_find(struct xe_device *xe, struct xe_file *xef, u64 user_handles, u32 count,
                              struct xe_syncobj ***out)
{
    struct xe_syncobj **objs;
    u32 *handles;
    u32 i;
    int ret;

    *out = NULL;
    if (!count)
        return -XE_EINVAL;
    if (count > XE_FILE_MAX_SYNCOBJ_ARRAY)
        return -XE_ENOMEM;
    handles = xe_os_alloc(xe->os, (size_t)count * sizeof(*handles));
    objs = xe_os_alloc(xe->os, (size_t)count * sizeof(*objs));
    if (!handles || !objs) {
        xe->heap_fail++;
        ret = -XE_ENOMEM;
        goto err;
    }
    ret = xe_os_copy_from_user(xe->os, xef->task, user_handles, handles, (size_t)count * sizeof(*handles));
    if (ret)
        goto err;
    for (i = 0; i < count; i++) {
        objs[i] = xe_handle_lookup(&xef->syncobjs, handles[i]);
        if (!objs[i]) {
            ret = -XE_ENOENT;
            goto err;
        }
    }
    xe_os_free(xe->os, handles, (size_t)count * sizeof(*handles));
    *out = objs;
    return 0;

err:
    if (handles)
        xe_os_free(xe->os, handles, (size_t)count * sizeof(*handles));
    if (objs)
        xe_os_free(xe->os, objs, (size_t)count * sizeof(*objs));
    return ret;
}

/* The points that go with the handles of a call: copied in, or all zero when the call gives none. */
static int syncobj_points_get(struct xe_device *xe, struct xe_file *xef, u64 user_points, u32 count, u64 **out)
{
    u64 *points = xe_os_alloc(xe->os, (size_t)count * sizeof(*points));
    int ret;

    *out = NULL;
    if (!points) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    if (user_points) {
        ret = xe_os_copy_from_user(xe->os, xef->task, user_points, points, (size_t)count * sizeof(*points));
        if (ret) {
            xe_os_free(xe->os, points, (size_t)count * sizeof(*points));
            return ret;
        }
    }
    *out = points;
    return 0;
}

/*
 * drm_syncobj_array_wait_timeout, one look: until one of the sync objects (or, with WAIT_ALL, each of them) holds
 * a finished fence at its point; with WAIT_AVAILABLE, until it holds a fence for the point at all. Answers 0,
 * XE_ETIME once timeout_nsec (absolute, on the driver's clock) has passed, or XE_EAGAIN: not yet.
 */
static int syncobj_array_wait(struct xe_device *xe, struct xe_file *xef, u64 user_handles, u64 user_points,
                              u32 count, u32 flags, s64 timeout_nsec, u32 *first_signaled)
{
    u32 handles_s[XE_SYNC_STACK_MAX];
    struct xe_syncobj *objs_s[XE_SYNC_STACK_MAX];
    u64 points_s[XE_SYNC_STACK_MAX];
    u32 *handles = NULL;
    struct xe_syncobj **objs = NULL;
    u64 *points = NULL;
    u32 i, done = 0, first = ~0u;
    int ret;

    if (!count)
        return -XE_EINVAL;
    if (count > XE_FILE_MAX_SYNCOBJ_ARRAY)
        return -XE_ENOMEM;
    if (count <= XE_SYNC_STACK_MAX) {
        handles = handles_s;
        objs = objs_s;
    } else {
        handles = xe_os_alloc(xe->os, (size_t)count * sizeof(*handles));
        objs = xe_os_alloc(xe->os, (size_t)count * sizeof(*objs));
        if (!handles || !objs) {
            xe->heap_fail++;
            ret = -XE_ENOMEM;
            goto out;
        }
    }
    ret = xe_os_copy_from_user(xe->os, xef->task, user_handles, handles, (size_t)count * sizeof(*handles));
    if (ret)
        goto out;
    for (i = 0; i < count; i++) {
        objs[i] = xe_handle_lookup(&xef->syncobjs, handles[i]);
        if (!objs[i]) {
            ret = -XE_ENOENT;
            goto out;
        }
    }
    if (handles != handles_s) {
        xe_os_free(xe->os, handles, (size_t)count * sizeof(*handles));
        handles = NULL;
    }
    if (user_points) {
        if (count <= XE_SYNC_STACK_MAX) {
            points = points_s;
        } else {
            points = xe_os_alloc(xe->os, (size_t)count * sizeof(*points));
            if (!points) {
                xe->heap_fail++;
                ret = -XE_ENOMEM;
                goto out;
            }
        }
        ret = xe_os_copy_from_user(xe->os, xef->task, user_points, points, (size_t)count * sizeof(*points));
        if (ret)
            goto out;
    }

    for (i = 0; i < count; i++) {
        struct xe_fence *f = objs[i]->fence;
        const u64 pt = points ? points[i] : 0;

        if (!f || fence_find_point(&f, pt)) {
            /* nothing was put there yet: an error, unless the caller said it will wait for that too */
            if (flags & (DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE))
                continue;
            ret = -XE_EINVAL;
            goto out;
        }
        /* (no fence left for the point: it finished long ago) */
        if ((flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) || !f || fence_done(xe, f)) {
            if (!done++)
                first = i;
        }
    }
    if (done == count || (done && !(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL))) {
        *first_signaled = first;
        ret = 0;
    } else if (timeout_nsec <= 0 || (u64)timeout_nsec <= xe_os_time_us() * 1000ull) {
        ret = -XE_ETIME;
    } else {
        ret = -XE_EAGAIN;
        xe_again_at(xe, ((u64)timeout_nsec + 999) / 1000);
    }

out:
    if (handles && handles != handles_s)
        xe_os_free(xe->os, handles, (size_t)count * sizeof(*handles));
    if (points && points != points_s)
        xe_os_free(xe->os, points, (size_t)count * sizeof(*points));
    if (objs && objs != objs_s)
        xe_os_free(xe->os, objs, (size_t)count * sizeof(*objs));
    return ret;
}

/* DRM_IOCTL_SYNCOBJ_WAIT: sync objects as single fences. */
int xe_syncobj_wait_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_syncobj_wait *args = arg;

    if (args->flags & ~(u32)(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                             DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE))
        return -XE_EINVAL;
    if (!args->count_handles)
        return 0;
    return syncobj_array_wait(xe, xef, args->handles, 0, args->count_handles, args->flags, args->timeout_nsec,
                              &args->first_signaled);
}

/* DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT: each sync object at a point of its own. */
int xe_syncobj_timeline_wait_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    struct drm_syncobj_timeline_wait *args = arg;

    if (args->flags & ~(u32)(DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT |
                             DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE))
        return -XE_EINVAL;
    if (!args->count_handles)
        return 0;
    return syncobj_array_wait(xe, xef, args->handles, args->points, args->count_handles, args->flags,
                              args->timeout_nsec, &args->first_signaled);
}

static int syncobj_array_set(struct xe_device *xe, struct xe_file *xef, const struct drm_syncobj_array *args,
                             struct xe_fence *f)
{
    struct xe_syncobj **objs;
    u32 i;
    int ret;

    if (args->pad)
        return -XE_EINVAL;
    ret = syncobj_array_find(xe, xef, args->handles, args->count_handles, &objs);
    if (ret)
        return ret;
    for (i = 0; i < args->count_handles; i++)
        xe_syncobj_replace_fence(xe, objs[i], f);
    xe_os_free(xe->os, objs, (size_t)args->count_handles * sizeof(*objs));
    return 0;
}

int xe_syncobj_reset_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    return syncobj_array_set(xe, xef, arg, NULL);
}

int xe_syncobj_signal_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    return syncobj_array_set(xe, xef, arg, xe_fence_stub(xe));
}

/* DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL: a point that has finished already is added to each timeline. */
int xe_syncobj_timeline_signal_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    const struct drm_syncobj_timeline_array *args = arg;
    const u32 count = args->count_handles;
    struct xe_syncobj **objs;
    struct xe_fence **nodes = NULL;
    u64 *points = NULL;
    u32 i;
    int ret;

    if (args->flags)
        return -XE_EINVAL;
    ret = syncobj_array_find(xe, xef, args->handles, count, &objs);
    if (ret)
        return ret;
    ret = syncobj_points_get(xe, xef, args->points, count, &points);
    if (ret)
        goto out;
    /* every point is made before the first is added: the call does all of it or nothing */
    nodes = xe_os_alloc(xe->os, (size_t)count * sizeof(*nodes));
    if (!nodes) {
        xe->heap_fail++;
        ret = -XE_ENOMEM;
        goto out;
    }
    for (i = 0; i < count && !ret; i++) {
        nodes[i] = xe_fence_point_alloc(xe);
        if (!nodes[i])
            ret = -XE_ENOMEM;
    }
    for (i = 0; i < count; i++) {
        if (ret)
            xe_fence_put(xe, nodes[i]);
        else
            xe_syncobj_add_point(xe, objs[i], nodes[i], xe_fence_stub(xe), points[i]);
    }

out:
    if (nodes)
        xe_os_free(xe->os, nodes, (size_t)count * sizeof(*nodes));
    if (points)
        xe_os_free(xe->os, points, (size_t)count * sizeof(*points));
    xe_os_free(xe->os, objs, (size_t)count * sizeof(*objs));
    return ret;
}

/* DRM_IOCTL_SYNCOBJ_QUERY: the value each timeline has reached, or the newest point given to it. */
int xe_syncobj_query_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    const struct drm_syncobj_timeline_array *args = arg;
    struct xe_syncobj **objs;
    u32 i;
    int ret;

    if (args->flags & ~(u32)DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED)
        return -XE_EINVAL;
    ret = syncobj_array_find(xe, xef, args->handles, args->count_handles, &objs);
    if (ret)
        return ret;
    for (i = 0; i < args->count_handles && !ret; i++) {
        const u64 point = timeline_query(xe, objs[i]->fence, args->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED);

        ret = xe_os_copy_to_user(xe->os, xef->task, args->points + (u64)i * sizeof(point), &point, sizeof(point));
    }
    xe_os_free(xe->os, objs, (size_t)args->count_handles * sizeof(*objs));
    return ret;
}

/*
 * Adds a job's unfinished fence to a list, a queue's newest job only: the older ones finish before it. (An
 * unfinished job's fence names its queue, so a fence that is there already is found by its queue as well.)
 */
static u32 flatten_add(struct xe_fence **list, u32 n, struct xe_fence *f)
{
    u32 i;

    if (f->signaled)
        return n;
    for (i = 0; i < n; i++) {
        if (list[i]->q == f->q) {
            if (xe_seqno_passed(f->seqno, list[i]->seqno))
                list[i] = f;
            return n;
        }
    }
    list[n] = f;
    return n + 1;
}

/* What `f` stands for, a job's fence at a time: to count them (list NULL), or to collect the unfinished ones. */
static u32 flatten_walk(struct xe_fence *f, struct xe_fence **list)
{
    u32 n = 0, i;

    for (; f; f = f->prev) {
        struct xe_fence *leaf = f->is_point ? f->inner : f;

        if (leaf->set) {
            for (i = 0; i < leaf->nset; i++)
                n = list ? flatten_add(list, n, leaf->set[i]) : n + 1;
        } else {
            n = list ? flatten_add(list, n, leaf) : n + 1;
        }
        if (!f->is_point)
            break;
    }
    return n;
}

/*
 * One fence that finishes when everything `f` stands for has (Linux: dma_fence_unwrap_merge): the stub when all of
 * it has been seen to finish, the one unfinished job's fence when there is one, else a new set of them. A point
 * of a timeline goes in and what comes out is never a point, so timelines do not come to hang on each other.
 * Returns a reference, or NULL when there is no memory.
 */
static struct xe_fence *fence_flatten(struct xe_device *xe, struct xe_fence *f)
{
    const u32 max = flatten_walk(f, NULL);
    struct xe_fence **list, *out;
    u32 n, i;

    list = xe_os_alloc(xe->os, (size_t)max * sizeof(*list));
    if (!list) {
        xe->heap_fail++;
        return NULL;
    }
    n = flatten_walk(f, list);
    if (n <= 1) {
        out = xe_fence_get(n ? list[0] : xe_fence_stub(xe));
        xe_os_free(xe->os, list, (size_t)max * sizeof(*list));
        return out;
    }
    out = xe_os_alloc(xe->os, sizeof(*out));
    if (out)
        out->set = xe_os_alloc(xe->os, (size_t)n * sizeof(*out->set));
    if (!out || !out->set) {
        xe->heap_fail++;
        if (out)
            xe_os_free(xe->os, out, sizeof(*out));
        xe_os_free(xe->os, list, (size_t)max * sizeof(*list));
        return NULL;
    }
    out->refs = 1;
    out->nset = n;
    for (i = 0; i < n; i++)
        out->set[i] = xe_fence_get(list[i]);
    xe_os_free(xe->os, list, (size_t)max * sizeof(*list));
    return out;
}

/*
 * DRM_IOCTL_SYNCOBJ_TRANSFER: what one sync object holds at src_point is put into another: at dst_point of its
 * timeline, or, with dst_point 0, as its one fence. Linux can wait here, for five seconds at most, for a fence to
 * appear (DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT); that is not ported (XE_EOPNOTSUPP), and Mesa does not ask for
 * it.
 */
int xe_syncobj_transfer_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg)
{
    const struct drm_syncobj_transfer *args = arg;
    struct xe_syncobj *dst, *src;
    struct xe_fence *f, *flat, *node;

    if (args->pad)
        return -XE_EINVAL;
    dst = xe_handle_lookup(&xef->syncobjs, args->dst_handle);
    if (!dst)
        return -XE_ENOENT;
    /* drm_syncobj_find_fence */
    if (args->flags & ~(u32)DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT)
        return -XE_EINVAL;
    src = xe_handle_lookup(&xef->syncobjs, args->src_handle);
    if (!src)
        return -XE_ENOENT;
    f = src->fence;
    if (!f || fence_find_point(&f, args->src_point))
        return (args->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) ? -XE_EOPNOTSUPP : -XE_EINVAL;
    /* a point that finished long ago: a fence that has finished stands for it */
    if (!f)
        f = xe_fence_stub(xe);

    if (!args->dst_point) {
        /* drm_syncobj_transfer_to_binary: the fence as it is, a point of the other's timeline included */
        xe_syncobj_replace_fence(xe, dst, f);
        return 0;
    }
    /* drm_syncobj_transfer_to_timeline */
    flat = fence_flatten(xe, f);
    if (!flat)
        return -XE_ENOMEM;
    node = xe_fence_point_alloc(xe);
    if (!node) {
        xe_fence_put(xe, flat);
        return -XE_ENOMEM;
    }
    xe_syncobj_add_point(xe, dst, node, flat, args->dst_point);
    xe_fence_put(xe, flat);
    return 0;
}

/* --- the sync list of an exec or a bind ---------------------------------------------------------------------- */

void xe_sync_free_buf(struct xe_device *xe, struct xe_sync_entry *syncs, u32 count, struct xe_sync_entry *stack_buf)
{
    u32 i;

    if (!syncs)
        return;
    for (i = 0; i < count; i++) {
        xe_fence_put(xe, syncs[i].fence);
        xe_fence_put(xe, syncs[i].chain);
    }
    if (syncs != stack_buf)
        xe_os_free(xe->os, syncs, (size_t)count * sizeof(*syncs));
}

void xe_sync_free(struct xe_device *xe, struct xe_sync_entry *syncs, u32 count)
{
    xe_sync_free_buf(xe, syncs, count, NULL);
}

/*
 * Copies the call's list of struct drm_xe_sync in and looks each one up (xe_sync_entry_parse). An entry without
 * DRM_XE_SYNC_FLAG_SIGNAL names something to wait for: a sync object, which must hold a fence already, or a point
 * of a timeline, which the timeline must have reached. An entry with it names where the call's own fence goes: a
 * sync object, or a new point of a timeline. The entries are good for this call only.
 */
int xe_sync_parse_buf(struct xe_device *xe, struct xe_file *xef, u64 user_syncs, u32 count,
                      struct xe_sync_entry *stack_buf, u32 stack_cap, struct xe_sync_entry **out)
{
    struct drm_xe_sync in_s[XE_SYNC_STACK_MAX];
    struct xe_sync_entry *syncs;
    bool batched = false;
    u32 i;
    int ret = 0;

    *out = NULL;
    if (!count)
        return 0;
    if (count > XE_FILE_MAX_SYNCS)
        return -XE_EINVAL;
    if (stack_buf && count <= stack_cap) {
        syncs = stack_buf;
        memset(syncs, 0, (size_t)count * sizeof(*syncs));
    } else {
        syncs = xe_os_alloc(xe->os, (size_t)count * sizeof(*syncs));
        if (!syncs) {
            xe->heap_fail++;
            return -XE_ENOMEM;
        }
    }
    if (count <= XE_SYNC_STACK_MAX) {
        ret = xe_os_copy_from_user(xe->os, xef->task, user_syncs, in_s, (size_t)count * sizeof(in_s[0]));
        if (ret) {
            xe_sync_free_buf(xe, syncs, count, stack_buf);
            return ret;
        }
        batched = true;
    }
    for (i = 0; i < count && !ret; i++) {
        struct xe_sync_entry *e = &syncs[i];
        struct drm_xe_sync in;
        struct xe_fence *f;

        if (batched) {
            in = in_s[i];
        } else {
            ret = xe_os_copy_from_user(xe->os, xef->task, user_syncs + (u64)i * sizeof(in), &in, sizeof(in));
            if (ret)
                break;
        }
        if ((in.flags & ~(u32)DRM_XE_SYNC_FLAG_SIGNAL) || in.reserved[0] || in.reserved[1]) {
            ret = -XE_EINVAL;
            break;
        }
        e->signal = in.flags & DRM_XE_SYNC_FLAG_SIGNAL;
        e->type = in.type;
        e->timeline_value = in.timeline_value;
        switch (in.type) {
        case DRM_XE_SYNC_TYPE_SYNCOBJ:
        case DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ:
            /* the handle shares its place with a user fence's address: nothing may be in the upper half */
            if (upper_32_bits(in.addr) ||
                (in.type == DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ && !in.timeline_value)) {
                ret = -XE_EINVAL;
                break;
            }
            e->syncobj = xe_handle_lookup(&xef->syncobjs, in.handle);
            if (!e->syncobj) {
                ret = -XE_ENOENT;
                break;
            }
            if (e->signal) {
                if (in.type == DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ) {
                    e->chain = xe_fence_point_alloc(xe);
                    if (!e->chain)
                        ret = -XE_ENOMEM;
                }
                break;
            }
            f = e->syncobj->fence;
            if (!f) {
                ret = -XE_EINVAL;
                break;
            }
            if (in.type == DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ)
                ret = fence_find_point(&f, in.timeline_value);
            if (!ret)
                e->fence = xe_fence_get(f);
            break;
        case DRM_XE_SYNC_TYPE_USER_FENCE:
            ret = -XE_EOPNOTSUPP;
            break;
        default:
            ret = -XE_EINVAL;
        }
    }
    if (ret) {
        xe_sync_free_buf(xe, syncs, count, stack_buf);
        return ret;
    }
    *out = syncs;
    return 0;
}

int xe_sync_parse(struct xe_device *xe, struct xe_file *xef, u64 user_syncs, u32 count, struct xe_sync_entry **out)
{
    return xe_sync_parse_buf(xe, xef, user_syncs, count, NULL, 0, out);
}

/* Is there something on the list the call must wait for that has not finished? */
bool xe_sync_in_pending(struct xe_device *xe, const struct xe_sync_entry *syncs, u32 count)
{
    u32 i;

    for (i = 0; i < count; i++)
        if (!syncs[i].signal && syncs[i].fence && !fence_done(xe, syncs[i].fence))
            return true;
    return false;
}

/* Puts the call's fence where it was asked to: into a sync object, or onto a timeline at the point named. */
void xe_sync_signal_out(struct xe_device *xe, struct xe_sync_entry *syncs, u32 count, struct xe_fence *f)
{
    u32 i;

    for (i = 0; i < count; i++) {
        if (!syncs[i].signal)
            continue;
        if (syncs[i].chain) {
            /* the point is the timeline's from here on */
            xe_syncobj_add_point(xe, syncs[i].syncobj, syncs[i].chain, f, syncs[i].timeline_value);
            syncs[i].chain = NULL;
        } else {
            xe_syncobj_replace_fence(xe, syncs[i].syncobj, f);
        }
    }
}
