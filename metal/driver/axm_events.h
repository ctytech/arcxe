/* SPDX-License-Identifier: MIT */
/*
 * Events in a command buffer (encodeSignalEvent:value:, encodeWaitForEvent:value:), in plain C so that the host
 * tests run it (tests/host/test_metal6.h).
 *
 * What an event is to this driver (docs/HOW-IT-WORKS.md section 9). A shared event is not the driver's object:
 * Metal's _MTLSharedEvent is a subclass of IOSurface's IOSurfaceSharedEvent, a number kept by the IOSurface kext
 * that any process holding its port can read, set and be told of. It needs no accelerator. What a GPU driver adds
 * is two commands of a command buffer: "set the event to this value when the card has come this far" and "do not
 * go on before the event has reached this value". Apple's drivers put both into the kernel's command stream. This
 * driver cuts the command buffer where such a command stands:
 *
 *     commands | signal | commands | wait | commands        (the last commands are the command buffer's tail)
 *
 * and goes through the parts in their order, on the queue's thread that waits for the card: a run of commands is
 * handed to the card and waited for, a signal is given when everything before it is done, a wait holds everything
 * behind it. So a signal never comes before the work it stands behind, and what stands behind a wait never starts
 * before the event is there. While a command buffer with events is on its way, the command buffers committed after
 * it on the same queue go the same way behind it (axm_queue_ordered): a queue runs its command buffers in order.
 *
 * After a run of commands has failed (the device is lost), no further commands are run and no wait is waited
 * for, but every signal that is left is still given: whoever waits for a failed command buffer's event, in this
 * process or another, is let go rather than left for ever.
 */
#ifndef AXM_EVENTS_H
#define AXM_EVENTS_H

#include <stdint.h>

enum axm_part_kind {
    AXM_PART_COMMANDS = 0,          /* a run of commands: index says which */
    AXM_PART_SIGNAL,                /* event index is set to value */
    AXM_PART_WAIT,                  /* nothing behind it before event index has reached value (timeout_ms: 0 for ever) */
};

struct axm_part {
    enum axm_part_kind kind;
    uint32_t index;
    uint64_t value;
    uint32_t timeout_ms;
};

struct axm_plan_ops {
    /* hands the commands to the card and waits until it is done with them: 0, or what went wrong */
    int (*run)(void *ctx, uint32_t index);
    void (*signal)(void *ctx, uint32_t index, uint64_t value);
    /* returns when the event has reached the value, or after timeout_ms if that is not 0 */
    void (*wait)(void *ctx, uint32_t index, uint64_t value, uint32_t timeout_ms);
};

/* An event has reached a value when it is at least that value. */
static inline int axm_event_reached(uint64_t have, uint64_t want)
{
    return have >= want;
}

/* What an event at `have` is after a command buffer's signal with `value`: a signal raises it and never lowers it. */
static inline uint64_t axm_event_signalled(uint64_t have, uint64_t value)
{
    return value > have ? value : have;
}

/*
 * Does a command buffer go through the parts on the waiting thread, behind the ones before it? Yes if it has an
 * event itself, and yes if one before it on its queue is still on that way (pending: how many).
 */
static inline int axm_queue_ordered(uint32_t events, uint32_t pending)
{
    return events > 0 || pending > 0;
}

/* The parts in their order. Returns 0, or what the first run of commands that failed returned. */
static inline int axm_plan_run(const struct axm_part *parts, uint32_t n, const struct axm_plan_ops *ops, void *ctx)
{
    int failed = 0;
    uint32_t i;

    for (i = 0; i < n; i++) {
        switch (parts[i].kind) {
        case AXM_PART_COMMANDS:
            if (!failed)
                failed = ops->run(ctx, parts[i].index);
            break;
        case AXM_PART_SIGNAL:
            ops->signal(ctx, parts[i].index, parts[i].value);
            break;
        case AXM_PART_WAIT:
            if (!failed)
                ops->wait(ctx, parts[i].index, parts[i].value, parts[i].timeout_ms);
            break;
        }
    }
    return failed;
}

/*
 * A command buffer's list of parts as it grows. cap parts at most (AXM_PARTS_MAX): a command buffer with more
 * events than that is refused the further ones (the caller says so). Returns the part's place, or -1.
 */
#define AXM_PARTS_MAX 256

static inline int axm_parts_add(struct axm_part *parts, uint32_t *n, enum axm_part_kind kind, uint32_t index, uint64_t value,
                                uint32_t timeout_ms)
{
    if (*n >= AXM_PARTS_MAX)
        return -1;
    parts[*n].kind = kind;
    parts[*n].index = index;
    parts[*n].value = value;
    parts[*n].timeout_ms = timeout_ms;
    return (int)(*n)++;
}

/* How many of the parts are events (signals and waits). */
static inline uint32_t axm_parts_events(const struct axm_part *parts, uint32_t n)
{
    uint32_t i, events = 0;

    for (i = 0; i < n; i++)
        events += parts[i].kind != AXM_PART_COMMANDS;
    return events;
}

#endif
