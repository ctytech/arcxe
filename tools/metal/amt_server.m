/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal, part "server": what a compositor asks of a device beyond what Core Animation's renderer asked in
 * the part "compositor" (docs/HOW-IT-WORKS.md section 9). WindowServer's compositor is SkyLight with CoreDisplay
 * under it and Core Animation's renderer inside it; what the three send a device was read from them, and each
 * thing here is one of those, asked the way they ask it, in a process of the test program's own. No window, no
 * login session, nothing of WindowServer's.
 *
 *   small           the small answers: supportPriorityBand, compilerPropagatesThreadPriority:, the two GPU
 *                   priorities of a queue, vendorName
 *   queues          the dispatch queues a compositor gives a command queue (setCompletionQueue:,
 *                   setSubmissionQueue:): on which queue handlers are called, in which order, and that none is
 *                   called on the thread that commits
 *   event.cpu       a shared event: its value, a listener, a handle and a port to a second object of the same event
 *   event.signal    a command buffer signals an event when the card has done what stands before the signal; a
 *                   signal never lowers an event
 *   event.wait      a command buffer waits for an event: what stands before the wait is done, what stands behind
 *                   it is not, and neither is the queue's next command buffer, until the event is there
 *   event.queues    a command buffer of one queue lets a command buffer of another go on
 *   event.chain     eight signals and eight waits in one command buffer, each wait let go by a listener of the
 *                   signal before it
 *   event.plain     the same between two queues with an event that is not shared (newEvent)
 *   event.process   ANOTHER PROCESS: a window's owner draws frames into a shared IOSurface and signals an event
 *                   for each; the compositor finds the event on the surface, as Core Animation does, waits for it
 *                   in its command buffer and reads the surface behind the wait: it must read the frame the
 *                   owner had not yet drawn when the compositor's command buffer was committed
 *   surface.seed    a texture on an IOSurface: read again and again while the surface does not change, then
 *                   after the CPU changed it, then after the device itself drew into it: right every time
 *                   (and on the card: copied only when it changed)
 *   headless        the device says it is headless; the card's driver says otherwise to a process of this
 *                   program that asks for it (ARCXE_METAL_HEADLESS=0), and to no other (the card only)
 *   ca_queue        Core Animation's renderer on a queue it makes and sets up for itself (the part "compositor"
 *                   hands it one, as SkyLight does inside WindowServer): a layer tree drawn, and what it asked of
 *                   its queue
 *   skylight, blur, coredisplay, mps    SkyLight's and CoreDisplay's own pipelines, built from their own shader
 *                   libraries and drawn with (amt_skylight.m)
 *   store           the card's driver keeps translated shaders on disk (the card only): a second process
 *                   translates nothing and draws the same; entries that are cut short, changed, not entries at
 *                   all, writable by others or links are not used and are written anew; a switch of the
 *                   translator's in the environment is another key; ARCXE_METAL_SHADER_STORE=0 keeps none
 *
 * The rule of every part holds: the same checks pass on Apple's own device (--ref), except where a line says "the
 * card only". Several of the calls are not public; each is asked for with respondsToSelector first, and a device
 * that has not got one fails the check that says so. Asked for by name (--only server [--sub <case>]): not part
 * of --all.
 */
#import "amt.h"

#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define NEEDV(cond, ...)    do { int ok_ = !!(cond); amt_check(ok_, __VA_ARGS__); if (!ok_) return; } while (0)
#define RUN(name, call)     do { if (amt_want("server." name)) { @autoreleasepool { call; } } } while (0)
#define SECONDS(s)          dispatch_time(DISPATCH_TIME_NOW, (int64_t)((s) * NSEC_PER_SEC))

/* What is asked that is not public (each only after respondsToSelector). */
@interface NSObject (AMTServerNotPublic)
- (BOOL)supportPriorityBand;
- (void)compilerPropagatesThreadPriority:(BOOL)on;
- (NSString *)vendorName;
- (void)setCompletionQueue:(dispatch_queue_t)queue;
- (void)setSubmissionQueue:(dispatch_queue_t)queue;
- (void)setGPUPriority:(NSUInteger)priority;
- (void)setBackgroundGPUPriority:(NSUInteger)priority;
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)port;
- (mach_port_t)eventPort;
/* IOSurface's transactions: how a shared event travels with a surface (IOSurfaceTransaction, the list) */
- (instancetype)initWithSharedEvent:(id)event waitValue:(uint64_t)value isWrite:(BOOL)write;
- (id)transactionAtIndex:(NSUInteger)index;
- (mach_port_t)eventPortAtIndex:(NSUInteger)index;
- (id)event;
- (uint64_t)waitValue;
- (BOOL)isWrite;
/* the card's driver only: its counts (metal/driver/AXMDriver.h, enum axm_stat) */
- (NSDictionary<NSString *, NSNumber *> *)axmStatistics;
@end

enum { BUF = 4096 };

static id<MTLBuffer> buffer_of(struct amt *t, uint8_t value)
{
    id<MTLBuffer> b = [t->dev newBufferWithLength:BUF options:MTLResourceStorageModeShared];

    if (b)
        memset(b.contents, value, BUF);
    return b;
}

/* the buffer holds `value` from end to end */
static bool holds(id<MTLBuffer> b, uint8_t value)
{
    const uint8_t *p = b.contents;

    for (unsigned i = 0; i < BUF; i++)
        if (p[i] != value)
            return false;
    return true;
}

static void fill(id<MTLCommandBuffer> cb, id<MTLBuffer> b, uint8_t value)
{
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];

    [e fillBuffer:b range:NSMakeRange(0, BUF) value:value];
    [e endEncoding];
}

static void copy(id<MTLCommandBuffer> cb, id<MTLBuffer> from, id<MTLBuffer> to)
{
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];

    [e copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:0 size:BUF];
    [e endEncoding];
}

/* waits until the command buffer has completed, at most so long; false if it has not */
static bool completes(id<MTLCommandBuffer> cb, double seconds)
{
    const double until = amt_ms() + seconds * 1000;

    while (cb.status < MTLCommandBufferStatusCompleted && amt_ms() < until)
        usleep(2000);
    if (cb.status >= MTLCommandBufferStatusCompleted)
        [cb waitUntilCompleted];        /* (its handlers too) */
    return cb.status == MTLCommandBufferStatusCompleted;
}

/* --- the small answers ------------------------------------------------------------------------------------------ */

static void case_small(struct amt *t)
{
    const id dev = t->dev;

    /* SkyLight's compositor asks the device it composites on; Apple's drivers answer from the kernel's configuration */
    CHECK([dev respondsToSelector:@selector(supportPriorityBand)], "small: the device answers supportPriorityBand");
    if ([dev respondsToSelector:@selector(supportPriorityBand)])
        amt_note("small: supportPriorityBand: %d", [dev supportPriorityBand]);
    /* SkyLight and CoreDisplay tell the device's compiler to carry the thread's priority */
    CHECK([dev respondsToSelector:@selector(compilerPropagatesThreadPriority:)], "small: the device takes compilerPropagatesThreadPriority:");
    if ([dev respondsToSelector:@selector(compilerPropagatesThreadPriority:)])
        [dev compilerPropagatesThreadPriority:YES];
    CHECK([dev respondsToSelector:@selector(vendorName)] && [dev vendorName].length, "small: vendorName is a name (%s)",
          [dev respondsToSelector:@selector(vendorName)] ? [dev vendorName].UTF8String : "not answered");
    if (!t->ref)
        CHECK([[dev vendorName] isEqualToString:@"Intel"], "small: the card's vendor is Intel (%s)", [dev vendorName].UTF8String);
    /* a queue of the compositor's own, as it makes one: a label and two priorities */
    id<MTLCommandQueue> q = [t->dev newCommandQueue];
    NEEDV(q, "small: a command queue");
    q.label = @"com.apple.SkyLight";
    CHECK([q.label isEqualToString:@"com.apple.SkyLight"], "small: the queue keeps its label");
    CHECK([(id)q respondsToSelector:@selector(setGPUPriority:)] && [(id)q respondsToSelector:@selector(setBackgroundGPUPriority:)],
          "small: the queue takes setGPUPriority: and setBackgroundGPUPriority:");
    if ([(id)q respondsToSelector:@selector(setGPUPriority:)])
        [(id)q setGPUPriority:1];
    if ([(id)q respondsToSelector:@selector(setBackgroundGPUPriority:)])
        [(id)q setBackgroundGPUPriority:1];
    /* and it still runs a command buffer */
    id<MTLBuffer> b = buffer_of(t, 0);
    id<MTLCommandBuffer> cb = [q commandBuffer];
    fill(cb, b, 0x5c);
    CHECK(amt_commit_wait(cb, "small: a command buffer on that queue") && holds(b, 0x5c), "small: a command buffer on a queue with "
          "priorities set does its work");
}

/* --- the queues handlers are called on ------------------------------------------------------------------------ */

static char g_mark_completion, g_mark_submission;

static void case_queues(struct amt *t)
{
    /* 1. A queue as it is made: no handler is called on the thread that commits. The committing thread holds a
     * lock across commit that both handlers take: they must get it afterwards, on another thread. */
    {
        id<MTLCommandQueue> q = [t->dev newCommandQueue];
        id<MTLBuffer> b = buffer_of(t, 0);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        NSLock *lock = [NSLock new];
        const pthread_t me = pthread_self();
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block int scheduled = 0, completed = 0, refused = 0, same_thread = 0;

        NEEDV(q && b && cb, "queues: a queue, a buffer, a command buffer");
        fill(cb, b, 0x61);
        [cb addScheduledHandler:^(id<MTLCommandBuffer> c) {
            if ([lock lockBeforeDate:[NSDate dateWithTimeIntervalSinceNow:3]]) {
                scheduled++;
                same_thread += pthread_equal(pthread_self(), me) != 0;
                [lock unlock];
            } else {
                refused++;
            }
        }];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
            if ([lock lockBeforeDate:[NSDate dateWithTimeIntervalSinceNow:3]]) {
                completed++;
                same_thread += pthread_equal(pthread_self(), me) != 0;
                [lock unlock];
            } else {
                refused++;
            }
            dispatch_semaphore_signal(done);
        }];
        [lock lock];
        [cb commit];
        usleep(50000);
        const int early = scheduled + completed + refused;
        [lock unlock];
        const bool in_time = !dispatch_semaphore_wait(done, SECONDS(8));
        [lock lock];
        CHECK(early == 0, "queues: while the committing thread held its lock across commit, no handler had run or given up (%d)", early);
        CHECK(in_time && scheduled == 1 && completed == 1 && refused == 0, "queues: both handlers got the lock afterwards: scheduled %d, "
              "completed %d, gave up %d", scheduled, completed, refused);
        CHECK(same_thread == 0, "queues: neither handler was called on the thread that committed");
        [lock unlock];
    }

    /* 2. A queue that is given two dispatch queues, as SkyLight, CoreDisplay and Core Animation give theirs. On
     * Apple's device both kinds of handler are then called on the completion queue. */
    {
        id<MTLCommandQueue> q = [t->dev newCommandQueue];
        dispatch_queue_t completion = dispatch_queue_create("arcxe-metal.server.completion", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_t submission = dispatch_queue_create("arcxe-metal.server.submission", DISPATCH_QUEUE_SERIAL);
        enum { N = 24 };
        id<MTLBuffer> b = buffer_of(t, 0);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        NSLock *lock = [NSLock new];
        __block int order[2 * N], count = 0, on_completion = 0, on_submission = 0;
        __block int *slots = order;

        NEEDV(q && b, "queues: a second queue");
        CHECK([(id)q respondsToSelector:@selector(setCompletionQueue:)] && [(id)q respondsToSelector:@selector(setSubmissionQueue:)],
              "queues: the queue takes setCompletionQueue: and setSubmissionQueue:");
        if (![(id)q respondsToSelector:@selector(setCompletionQueue:)] || ![(id)q respondsToSelector:@selector(setSubmissionQueue:)])
            return;
        dispatch_queue_set_specific(completion, &g_mark_completion, (void *)1, NULL);
        dispatch_queue_set_specific(submission, &g_mark_submission, (void *)1, NULL);
        [(id)q setCompletionQueue:completion];
        [(id)q setSubmissionQueue:submission];
        for (int i = 0; i < N; i++) {
            id<MTLCommandBuffer> cb = [q commandBuffer];

            fill(cb, b, (uint8_t)(i + 1));
            [cb addScheduledHandler:^(id<MTLCommandBuffer> c) {
                [lock lock];
                if (count < 2 * N)
                    slots[count++] = 2 * i;
                on_completion += dispatch_get_specific(&g_mark_completion) != NULL;
                on_submission += dispatch_get_specific(&g_mark_submission) != NULL;
                [lock unlock];
            }];
            [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
                [lock lock];
                if (count < 2 * N)
                    slots[count++] = 2 * i + 1;
                on_completion += dispatch_get_specific(&g_mark_completion) != NULL;
                on_submission += dispatch_get_specific(&g_mark_submission) != NULL;
                [lock unlock];
                if (i == N - 1)
                    dispatch_semaphore_signal(done);
            }];
            [cb commit];
        }
        const bool in_time = !dispatch_semaphore_wait(done, SECONDS(10));
        usleep(20000);
        [lock lock];
        bool each_in_order = count == 2 * N, completed_in_order = true;
        int last_completed = -1, seen_scheduled[N] = { 0 };
        for (int k = 0; k < count; k++) {
            const int i = order[k] / 2;

            if (order[k] & 1) {
                each_in_order &= seen_scheduled[i] == 1;        /* its scheduled handler came first */
                completed_in_order &= i == last_completed + 1;
                last_completed = i;
            } else {
                seen_scheduled[i]++;
            }
        }
        CHECK(in_time && count == 2 * N, "queues: %d command buffers on a queue with dispatch queues of the program's: %d handlers called", N, count);
        CHECK(each_in_order, "queues: each command buffer's scheduled handler is called before its completed handler");
        CHECK(completed_in_order, "queues: the completed handlers are called in the order of the commits");
        CHECK(on_completion == 2 * N, "queues: every handler, scheduled and completed, is called on the completion queue the program gave "
              "(%d of %d)", on_completion, 2 * N);
        CHECK(on_submission == 0, "queues: none is called on the submission queue (%d)", on_submission);
        [lock unlock];
        CHECK(holds(b, N), "queues: and the work was done in order (the buffer holds the last fill)");
    }
}

/* --- shared events ---------------------------------------------------------------------------------------------- */

static void case_event_cpu(struct amt *t)
{
    id<MTLSharedEvent> e = [t->dev newSharedEvent];
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_queue_create("arcxe-metal.server.listener", DISPATCH_QUEUE_SERIAL)];
    dispatch_semaphore_t told = dispatch_semaphore_create(0);
    __block uint64_t told_value = 0, read_value = 0;
    __block int calls = 0;

    NEEDV(e != nil, "event.cpu: newSharedEvent gives an event");
    CHECK(e.signaledValue == 0, "event.cpu: a new event is at 0 (%llu)", e.signaledValue);
    e.signaledValue = 7;
    CHECK(e.signaledValue == 7, "event.cpu: set to 7, it reads 7 (%llu)", e.signaledValue);
    [e notifyListener:listener atValue:9 block:^(id<MTLSharedEvent> ev, uint64_t value) {
        calls++;
        told_value = value;
        read_value = ev.signaledValue;
        dispatch_semaphore_signal(told);
    }];
    usleep(30000);
    CHECK(calls == 0, "event.cpu: a listener for 9 is not told while the event is at 7");
    e.signaledValue = 9;
    CHECK(!dispatch_semaphore_wait(told, SECONDS(3)) && calls == 1 && told_value == 9 && read_value >= 9, "event.cpu: set to 9, the "
          "listener is told once, with 9 (calls %d, value %llu, the event read %llu)", calls, told_value, read_value);
    /* a second object of the same event, the two ways a compositor gets one: by a handle, and by the event's port */
    MTLSharedEventHandle *handle = [e newSharedEventHandle];
    id<MTLSharedEvent> second = handle ? [t->dev newSharedEventWithHandle:handle] : nil;
    CHECK(handle && second && second.signaledValue == 9, "event.cpu: an event made of the first one's handle reads its value (%llu)",
          second ? second.signaledValue : 0);
    second.signaledValue = 12;
    CHECK(e.signaledValue == 12, "event.cpu: set through the second object, the first reads it (%llu)", e.signaledValue);
    CHECK([(id)handle respondsToSelector:@selector(eventPort)] && [(id)t->dev respondsToSelector:@selector(newSharedEventWithMachPort:)],
          "event.cpu: the handle has the event's port, and the device makes an event of a port");
    if ([(id)handle respondsToSelector:@selector(eventPort)] && [(id)t->dev respondsToSelector:@selector(newSharedEventWithMachPort:)]) {
        id<MTLSharedEvent> third = [(id)t->dev newSharedEventWithMachPort:[(id)handle eventPort]];

        CHECK(third && third.signaledValue == 12, "event.cpu: an event made of that port reads the value (%llu)", third ? third.signaledValue : 0);
        e.signaledValue = 13;
        CHECK(third.signaledValue == 13, "event.cpu: ... and follows it");
    }
    CHECK([e waitUntilSignaledValue:13 timeoutMS:100], "event.cpu: waiting for a value that is there returns at once, with yes");
    const double t0 = amt_ms();
    CHECK(![e waitUntilSignaledValue:99 timeoutMS:60] && amt_ms() - t0 >= 40, "event.cpu: waiting for one that is not returns no after "
          "the time (%.0f ms)", amt_ms() - t0);
}

static void case_event_signal(struct amt *t)
{
    id<MTLSharedEvent> e = [t->dev newSharedEvent];
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_queue_create("arcxe-metal.server.listener", DISPATCH_QUEUE_SERIAL)];
    id<MTLBuffer> a = buffer_of(t, 0);
    dispatch_semaphore_t told = dispatch_semaphore_create(0);
    __block bool filled_when_told = false;
    __block uint64_t told_value = 0;

    NEEDV(e && a, "event.signal: an event and a buffer");
    [e notifyListener:listener atValue:5 block:^(id<MTLSharedEvent> ev, uint64_t value) {
        filled_when_told = holds(a, 0x44);
        told_value = value;
        dispatch_semaphore_signal(told);
    }];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    fill(cb, a, 0x44);
    [cb encodeSignalEvent:e value:5];
    CHECK(e.signaledValue == 0, "event.signal: encoding the signal does not give it");
    [cb commit];
    const bool in_time = !dispatch_semaphore_wait(told, SECONDS(5));
    CHECK(in_time && told_value == 5, "event.signal: the listener is told of 5 (%llu)", told_value);
    CHECK(filled_when_told, "event.signal: when it is told, the work that stands before the signal is done (the buffer is filled)");
    CHECK(completes(cb, 5) && e.signaledValue == 5, "event.signal: the command buffer completes, and the event is at 5 (%llu)", e.signaledValue);
    /* a signal with a lower value leaves the event where it is */
    id<MTLCommandBuffer> lower = [t->queue commandBuffer];
    [lower encodeSignalEvent:e value:3];
    [lower commit];
    CHECK(completes(lower, 5), "event.signal: a command buffer of a signal alone completes");
    usleep(20000);
    CHECK(e.signaledValue == 5, "event.signal: a later signal with 3 does not lower an event that is at 5 (%llu)", e.signaledValue);
    /* two signals in one command buffer, work between them: both given, in order */
    id<MTLBuffer> b = buffer_of(t, 0);
    id<MTLCommandBuffer> two = [t->queue commandBuffer];
    [two encodeSignalEvent:e value:6];
    fill(two, b, 0x45);
    [two encodeSignalEvent:e value:8];
    [two commit];
    CHECK(completes(two, 5) && e.signaledValue == 8 && holds(b, 0x45), "event.signal: two signals and a fill between them: the event is "
          "at 8, the buffer filled (%llu)", e.signaledValue);
}

static void case_event_wait(struct amt *t)
{
    id<MTLSharedEvent> e = [t->dev newSharedEvent];
    id<MTLBuffer> a = buffer_of(t, 0), b = buffer_of(t, 0), c = buffer_of(t, 0);
    id<MTLCommandQueue> q = [t->dev newCommandQueue];

    NEEDV(e && a && b && c && q, "event.wait: an event, three buffers, a queue");
    id<MTLCommandBuffer> waiting = [q commandBuffer];
    fill(waiting, a, 0x11);
    [waiting encodeWaitForEvent:e value:1];
    fill(waiting, b, 0x22);
    __block int scheduled = 0, completed = 0;
    [waiting addScheduledHandler:^(id<MTLCommandBuffer> x) { scheduled++; }];
    [waiting addCompletedHandler:^(id<MTLCommandBuffer> x) { completed++; }];
    [waiting commit];
    id<MTLCommandBuffer> next = [q commandBuffer];
    fill(next, c, 0x33);
    [next commit];
    /* the part before the wait is done although the event has not come */
    const double until = amt_ms() + 3000;
    while (!holds(a, 0x11) && amt_ms() < until)
        usleep(2000);
    CHECK(holds(a, 0x11), "event.wait: what stands before the wait is done while the command buffer waits");
    usleep(250000);
    CHECK(holds(b, 0), "event.wait: what stands behind the wait is not done before the event is there");
    CHECK(holds(c, 0), "event.wait: neither is the next command buffer of the same queue");
    CHECK(waiting.status == MTLCommandBufferStatusCommitted && next.status == MTLCommandBufferStatusCommitted, "event.wait: both say "
          "\"committed\" meanwhile (%lu, %lu)", (unsigned long)waiting.status, (unsigned long)next.status);
    CHECK(completed == 0, "event.wait: no completed handler was called meanwhile");
    /* a command buffer of another queue is not held */
    id<MTLBuffer> d = buffer_of(t, 0);
    id<MTLCommandBuffer> other = [t->queue commandBuffer];
    fill(other, d, 0x77);
    [other commit];
    CHECK(completes(other, 5) && holds(d, 0x77), "event.wait: a command buffer of another queue runs meanwhile");
    /* the event comes from the CPU: everything goes on */
    e.signaledValue = 1;
    CHECK(completes(waiting, 5) && completes(next, 5), "event.wait: with the event set to 1 both command buffers complete");
    CHECK(holds(a, 0x11) && holds(b, 0x22) && holds(c, 0x33), "event.wait: and all three buffers are filled");
    CHECK(scheduled == 1 && completed == 1, "event.wait: the waiting command buffer's handlers were each called once (%d, %d)", scheduled,
          completed);
    /* an event that is there already holds nothing; a value above what is waited for counts */
    e.signaledValue = 10;
    id<MTLBuffer> f = buffer_of(t, 0);
    id<MTLCommandBuffer> open = [q commandBuffer];
    [open encodeWaitForEvent:e value:4];
    fill(open, f, 0x66);
    [open commit];
    CHECK(completes(open, 5) && holds(f, 0x66), "event.wait: a wait for 4 on an event that is at 10 does not hold the command buffer");
}

static void case_event_queues(struct amt *t)
{
    id<MTLSharedEvent> e = [t->dev newSharedEvent];
    id<MTLBuffer> a = buffer_of(t, 0), b = buffer_of(t, 0);
    id<MTLCommandQueue> q1 = [t->dev newCommandQueue], q2 = [t->dev newCommandQueue];

    NEEDV(e && a && b && q1 && q2, "event.queues: an event, two buffers, two queues");
    /* queue 1: wait, then copy a to b. queue 2: fill a, then signal. b holds the fill only if the copy ran after it. */
    id<MTLCommandBuffer> reader = [q1 commandBuffer];
    [reader encodeWaitForEvent:e value:2];
    copy(reader, a, b);
    [reader commit];
    usleep(100000);
    CHECK(holds(b, 0) && reader.status < MTLCommandBufferStatusCompleted, "event.queues: the reader waits");
    id<MTLCommandBuffer> writer = [q2 commandBuffer];
    fill(writer, a, 0x55);
    [writer encodeSignalEvent:e value:2];
    [writer commit];
    CHECK(completes(writer, 5) && completes(reader, 5), "event.queues: the writer's signal lets the reader go on, and both complete");
    CHECK(holds(a, 0x55) && holds(b, 0x55), "event.queues: the reader copied what the writer had written before its signal");
}

static void case_event_chain(struct amt *t)
{
    enum { ROUNDS = 8 };
    id<MTLSharedEvent> forth = [t->dev newSharedEvent], back = [t->dev newSharedEvent];
    MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:dispatch_queue_create("arcxe-metal.server.listener", DISPATCH_QUEUE_SERIAL)];
    id<MTLBuffer> bufs[ROUNDS];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    __block int told = 0, in_order = 1;
    __block id<MTLBuffer> __strong *seen = bufs;

    NEEDV(forth && back && cb, "event.chain: two events");
    /* round i: fill buffer i, signal "forth" with i + 1, wait for "back" at i + 1. A listener of "forth" answers
     * each signal by setting "back": so each signal must be given while the command buffer is still on its way. */
    for (int i = 0; i < ROUNDS; i++) {
        bufs[i] = buffer_of(t, 0);
        NEEDV(bufs[i], "event.chain: a buffer");
        [forth notifyListener:listener atValue:(uint64_t)i + 1 block:^(id<MTLSharedEvent> ev, uint64_t value) {
            told++;
            /* the buffers up to this round are filled, the next one is not yet */
            in_order &= holds(seen[i], (uint8_t)(0x80 + i)) && (i + 1 == ROUNDS || holds(seen[i + 1], 0));
            back.signaledValue = (uint64_t)i + 1;
        }];
        fill(cb, bufs[i], (uint8_t)(0x80 + i));
        [cb encodeSignalEvent:forth value:(uint64_t)i + 1];
        [cb encodeWaitForEvent:back value:(uint64_t)i + 1];
    }
    [cb commit];
    CHECK(completes(cb, 10), "event.chain: a command buffer of %d fills, %d signals and %d waits completes (status %lu)", ROUNDS, ROUNDS,
          ROUNDS, (unsigned long)cb.status);
    CHECK(told == ROUNDS && in_order, "event.chain: each signal was given when the fill before it was done and before the fill behind "
          "its wait (%d told, in order %d)", told, in_order);
    CHECK(forth.signaledValue == ROUNDS && back.signaledValue == ROUNDS, "event.chain: both events are at %d (%llu, %llu)", ROUNDS,
          forth.signaledValue, back.signaledValue);
    if (cb.status != MTLCommandBufferStatusCompleted)
        back.signaledValue = 1000;      /* (let a command buffer go that will never be let go otherwise) */
}

static void case_event_plain(struct amt *t)
{
    id<MTLEvent> e = [t->dev newEvent];
    id<MTLBuffer> a = buffer_of(t, 0), b = buffer_of(t, 0);
    id<MTLCommandQueue> q1 = [t->dev newCommandQueue], q2 = [t->dev newCommandQueue];

    NEEDV(e && a && b && q1 && q2, "event.plain: newEvent gives an event");
    id<MTLCommandBuffer> reader = [q1 commandBuffer];
    [reader encodeWaitForEvent:e value:2];
    copy(reader, a, b);
    [reader commit];
    usleep(100000);
    CHECK(holds(b, 0) && reader.status < MTLCommandBufferStatusCompleted, "event.plain: the reader waits");
    id<MTLCommandBuffer> writer = [q2 commandBuffer];
    fill(writer, a, 0x56);
    [writer encodeSignalEvent:e value:2];
    [writer commit];
    CHECK(completes(writer, 5) && completes(reader, 5), "event.plain: an event that is not shared, signalled on one queue, lets a command "
          "buffer of another go on");
    CHECK(holds(b, 0x56), "event.plain: which copied what was written before the signal");
}

/* --- an event that crosses to another process, with a surface --------------------------------------------------- */

enum { OWNER_W = 256, OWNER_H = 256, OWNER_FRAMES = 12 };

/* IOSurface's own way of carrying events with a surface (not public; Core Animation's CASurfaceAppendSharedEvent
 * and CASurfaceQuerySharedEvent call these two, read from QuartzCore of macOS 26.6.1). */
typedef void (*append_fn)(IOSurfaceRef surface, id transaction);
typedef id (*query_fn)(IOSurfaceRef surface, uint64_t most, uint32_t a, uint32_t b) NS_RETURNS_RETAINED;

static bool transactions(append_fn *append, query_fn *query, Class *transaction)
{
    *append = (append_fn)dlsym(RTLD_DEFAULT, "IOSurfaceAppendTransaction");
    *query = (query_fn)dlsym(RTLD_DEFAULT, "IOSurfaceQueryTransactionList");
    *transaction = NSClassFromString(@"IOSurfaceTransaction");
    return *append && *query && *transaction && [*transaction instancesRespondToSelector:@selector(initWithSharedEvent:waitValue:isWrite:)];
}

/* the colour of the owner's frame n, as the bytes of a BGRA pixel */
static void owner_colour(unsigned n, uint8_t bgra[4])
{
    bgra[0] = (uint8_t)(40 + 17 * n);
    bgra[1] = (uint8_t)(250 - 13 * n);
    bgra[2] = (uint8_t)(10 + 19 * n);
    bgra[3] = 255;
}

static IOSurfaceRef owner_surface(void)
{
    NSDictionary *props = @{ (id)kIOSurfaceWidth : @(OWNER_W), (id)kIOSurfaceHeight : @(OWNER_H), (id)kIOSurfaceBytesPerElement : @4,
                             (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'), @"IOSurfaceIsGlobal" : @YES };

    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static id<MTLTexture> surface_texture(struct amt *t, IOSurfaceRef surface, MTLTextureUsage usage)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:IOSurfaceGetWidth(surface)
                                                                                 height:IOSurfaceGetHeight(surface) mipmapped:NO];

    d.usage = usage;
    return [t->dev newTextureWithDescriptor:d iosurface:surface plane:0];
}

/*
 * The owner (AMT_SERVER_OWNER=<surface ID> in its environment): for every byte it reads from its standard input
 * it makes frame n: says on the surface that an event will reach n when the frame is written ("appended n"),
 * waits a fifth of a second, so that the compositor's command buffer is committed first, and then draws the frame
 * with a command buffer that ends with the signal ("drawn n").
 */
static bool server_owner(struct amt *t, const char *id_text)
{
    IOSurfaceRef surface = IOSurfaceLookup((IOSurfaceID)strtoul(id_text, NULL, 10));
    append_fn append;
    query_fn query;
    Class transaction;
    char byte;
    unsigned n = 0;

    if (!surface || !transactions(&append, &query, &transaction)) {
        printf("owner: no surface, or no transactions\n");
        fflush(stdout);
        return false;
    }
    id<MTLTexture> tex = surface_texture(t, surface, MTLTextureUsageRenderTarget);
    id<MTLSharedEvent> event = [t->dev newSharedEvent];
    if (!tex || !event) {
        printf("owner: no texture on the surface, or no event\n");
        fflush(stdout);
        return false;
    }
    printf("ready\n");
    fflush(stdout);
    while (read(STDIN_FILENO, &byte, 1) == 1) {
        uint8_t c[4];

        n++;
        append(surface, [[transaction alloc] initWithSharedEvent:event waitValue:n isWrite:YES]);
        printf("appended %u\n", n);
        fflush(stdout);
        usleep(200000);
        owner_colour(n, c);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(tex, c[2] / 255.0, c[1] / 255.0, c[0] / 255.0, 1)];
        [enc endEncoding];
        [cb encodeSignalEvent:event value:n];
        [cb commit];
        [cb waitUntilCompleted];
        printf("%s %u\n", cb.status == MTLCommandBufferStatusCompleted ? "drawn" : "failed", n);
        fflush(stdout);
    }
    CFRelease(surface);
    return true;
}

static void case_event_process(struct amt *t)
{
    append_fn append;
    query_fn query;
    Class transaction;
    IOSurfaceRef surface = owner_surface();
    int to_child[2], from_child[2];
    char path[1024], id_text[64], line[128];
    uint32_t size = sizeof(path);
    pid_t pid = 0;
    posix_spawn_file_actions_t actions;

    NEEDV(transactions(&append, &query, &transaction), "event.process: IOSurface carries events with a surface on this system");
    NEEDV(surface, "event.process: a surface another process can look up");
    NEEDV(g_amt_argv && !_NSGetExecutablePath(path, &size) && !pipe(to_child) && !pipe(from_child), "event.process: pipes and the program's own path");
    static char *child_argv[64];
    int argc = 0;
    for (char **a = g_amt_argv; *a && argc < 62; a++) {
        if ((!strcmp(*a, "--record") || !strcmp(*a, "--loop") || !strcmp(*a, "--sub")) && a[1]) {
            a++;
            continue;
        }
        child_argv[argc++] = *a;
    }
    child_argv[argc] = NULL;
    signal(SIGPIPE, SIG_IGN);
    snprintf(id_text, sizeof(id_text), "%u", IOSurfaceGetID(surface));
    setenv("AMT_SERVER_OWNER", id_text, 1);
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, to_child[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, from_child[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, to_child[1]);
    posix_spawn_file_actions_addclose(&actions, from_child[0]);
    const int err = posix_spawn(&pid, path, &actions, NULL, child_argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    unsetenv("AMT_SERVER_OWNER");
    close(to_child[0]);
    close(from_child[1]);
    FILE *in = fdopen(from_child[0], "r");
    bool ready = false;
    if (!err && in) {
        while (fgets(line, sizeof(line), in)) {
            if (!strncmp(line, "ready", 5))
                ready = true;
            if (ready || !strncmp(line, "owner:", 6))
                break;
        }
    }
    CHECK(!err && ready, "event.process: a second process of this program has a device, the surface and an event (%s)",
          err ? strerror(err) : ready ? "ready" : "it had not");
    if (!err && ready) {
        id<MTLTexture> tex = surface_texture(t, surface, MTLTextureUsageShaderRead);
        id<MTLBuffer> out = [t->dev newBufferWithLength:OWNER_W * OWNER_H * 4 options:MTLResourceStorageModeShared];
        unsigned found = 0, early = 0, right = 0, drawn = 0, waited = 0;
        double sum_ms = 0;

        for (unsigned n = 1; tex && out && n <= OWNER_FRAMES; n++) {
            unsigned got = 0;
            uint8_t want[4];

            if (write(to_child[1], "f", 1) != 1 || !fgets(line, sizeof(line), in) || sscanf(line, "appended %u", &got) != 1 || got != n)
                break;
            /* the event the owner put on the surface for frame n, as Core Animation looks for it */
            id list = query(surface, 30, 0, 1);
            id<MTLSharedEvent> event = nil;
            const NSUInteger count = [list respondsToSelector:@selector(length)] ? [(NSData *)list length] : 0;
            for (NSUInteger i = 0; i < count; i++) {
                id txn = [list transactionAtIndex:i];

                if ([txn isWrite] && [txn waitValue] == n)
                    event = [(id)t->dev newSharedEventWithMachPort:[list eventPortAtIndex:i]];
            }
            if (!event)
                break;
            found++;
            early += event.signaledValue < n;       /* the frame is not drawn yet */
            /* the compositor's command buffer: wait for the owner's event, then read the surface */
            const double t0 = amt_ms();
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            [cb encodeWaitForEvent:event value:n];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(OWNER_W, OWNER_H, 1)
                         toBuffer:out destinationOffset:0 destinationBytesPerRow:OWNER_W * 4 destinationBytesPerImage:OWNER_W * OWNER_H * 4];
            [blit endEncoding];
            memset(out.contents, 0, out.length);
            [cb commit];
            usleep(50000);
            waited += cb.status < MTLCommandBufferStatusCompleted;      /* it waits: the owner draws 150 ms from now */
            const bool done = completes(cb, 8);
            sum_ms += amt_ms() - t0;
            if (!done) {
                event.signaledValue = 1000;
                break;
            }
            owner_colour(n, want);
            const uint8_t *p = out.contents;
            size_t wrong = 0;
            for (size_t i = 0; i < (size_t)OWNER_W * OWNER_H; i++)
                wrong += memcmp(p + 4 * i, want, 4) != 0;
            right += !wrong;
            if (wrong && right + 1 == n)
                amt_note("event.process: frame %u: %zu pixels are not the owner's frame (the first reads %u,%u,%u,%u, wanted %u,%u,%u,%u)", n,
                         wrong, p[0], p[1], p[2], p[3], want[0], want[1], want[2], want[3]);
            if (fgets(line, sizeof(line), in) && sscanf(line, "drawn %u", &got) == 1 && got == n)
                drawn++;
        }
        CHECK(found == OWNER_FRAMES, "event.process: for each of %u frames the owner's event is found on the surface, by its port (%u)",
              OWNER_FRAMES, found);
        CHECK(early == OWNER_FRAMES && waited == OWNER_FRAMES, "event.process: each time the frame was not drawn yet when the compositor "
              "committed, and its command buffer waited (%u, %u)", early, waited);
        CHECK(right == OWNER_FRAMES, "event.process: what the compositor read behind its wait is the frame the owner drew after that, "
              "every pixel (%u of %u)", right, found);
        CHECK(drawn == OWNER_FRAMES, "event.process: the owner drew %u frames and signalled each (%u)", OWNER_FRAMES, drawn);
        if (found)
            printf("  time event.process: %.1f ms a frame from the compositor's commit to its completion, of which the owner sleeps 200\n",
                   sum_ms / found);
    }
    close(to_child[1]);
    if (in) {
        while (fgets(line, sizeof(line), in))
            ;
        fclose(in);
    }
    if (!err) {
        int status = 0;

        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status), "event.process: the other process ended by itself (status %#x)", status);
    }
    CFRelease(surface);
}

/* --- a surface that has not changed ------------------------------------------------------------------------------ */

static uint64_t stat_of(struct amt *t, NSString *name)
{
    return [(id)t->dev respondsToSelector:@selector(axmStatistics)] ? [[(id)t->dev axmStatistics][name] unsignedLongLongValue] : 0;
}

/* reads the texture on the surface into `out`; true if every pixel is `want` */
static bool surface_reads(struct amt *t, id<MTLTexture> tex, id<MTLBuffer> out, const uint8_t want[4], const char *what)
{
    const size_t w = tex.width, h = tex.height;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

    memset(out.contents, 0x5a, out.length);
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:out
        destinationOffset:0 destinationBytesPerRow:w * 4 destinationBytesPerImage:w * h * 4];
    [blit endEncoding];
    if (!amt_commit_wait(cb, what))
        return false;
    const uint8_t *p = out.contents;
    for (size_t i = 0; i < w * h; i++)
        if (memcmp(p + 4 * i, want, 4))
            return false;
    return true;
}

static void surface_fill(IOSurfaceRef s, const uint8_t bgra[4])
{
    if (IOSurfaceLock(s, 0, NULL) != kIOReturnSuccess)
        return;
    uint8_t *base = IOSurfaceGetBaseAddress(s);
    const size_t row = IOSurfaceGetBytesPerRow(s), w = IOSurfaceGetWidth(s), h = IOSurfaceGetHeight(s);
    for (size_t y = 0; y < h; y++)
        for (size_t x = 0; x < w; x++)
            memcpy(base + y * row + 4 * x, bgra, 4);
    IOSurfaceUnlock(s, 0, NULL);
}

static void case_surface_seed(struct amt *t)
{
    /* two surfaces: one of whole pages, one that ends inside its last page (as a plain IOSurfaceCreate makes it) */
    static const struct { unsigned w, h; const char *what; } sizes[] = { { 256, 256, "256 x 256 (whole pages)" }, { 300, 200, "300 x 200" } };

    for (unsigned k = 0; k < 2; k++) {
        NSDictionary *props = @{ (id)kIOSurfaceWidth : @(sizes[k].w), (id)kIOSurfaceHeight : @(sizes[k].h), (id)kIOSurfaceBytesPerElement : @4,
                                 (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA') };
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        const uint8_t one[4] = { 10, 200, 30, 255 }, two[4] = { 220, 40, 90, 255 }, three[4] = { 51, 102, 153, 255 };
        const char *what = sizes[k].what;

        NEEDV(s, "surface.seed: a surface of %s", what);
        surface_fill(s, one);
        id<MTLTexture> tex = surface_texture(t, s, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
        id<MTLBuffer> out = [t->dev newBufferWithLength:sizes[k].w * sizes[k].h * 4 options:MTLResourceStorageModeShared];
        if (!tex || !out) {
            amt_check(0, "surface.seed: a texture on a surface of %s, and a buffer", what);
            CFRelease(s);
            continue;
        }
        amt_note("surface.seed: %s: %zu bytes a row, %zu bytes in all", what, IOSurfaceGetBytesPerRow(s), IOSurfaceGetAllocSize(s));
        /* read five times while nothing changes */
        const uint64_t in0 = stat_of(t, @"surface-in"), cpu0 = stat_of(t, @"surface-in-cpu");
        unsigned right = 0;
        for (int i = 0; i < 5; i++)
            right += surface_reads(t, tex, out, one, "surface.seed: reading the texture");
        CHECK(right == 5, "surface.seed: %s: read five times, the texture is the surface's contents each time (%u)", what, right);
        if (!t->ref) {
            CHECK(stat_of(t, @"surface-in") - in0 == 1, "surface.seed: %s: the surface was copied to the card once for the five reads "
                  "(%llu times)", what, stat_of(t, @"surface-in") - in0);
            CHECK(stat_of(t, @"surface-in-cpu") == cpu0, "surface.seed: %s: and by the card itself, from the surface's own pages (not "
                  "through the CPU: %llu)", what, stat_of(t, @"surface-in-cpu") - cpu0);
        }
        /* the CPU changes the surface: the next read has the new contents, the ones after it copy nothing */
        const uint64_t in1 = stat_of(t, @"surface-in");
        surface_fill(s, two);
        right = 0;
        for (int i = 0; i < 3; i++)
            right += surface_reads(t, tex, out, two, "surface.seed: reading after the CPU wrote the surface");
        CHECK(right == 3, "surface.seed: %s: after the CPU wrote the surface, three reads have the new contents (%u)", what, right);
        if (!t->ref)
            CHECK(stat_of(t, @"surface-in") - in1 == 1, "surface.seed: %s: copied once more, not three times (%llu)", what,
                  stat_of(t, @"surface-in") - in1);
        /* the device draws into the surface through a second texture on it: the first texture reads the frame, the
         * surface's own bytes hold it, and its seed has moved */
        const uint32_t seed0 = IOSurfaceGetSeed(s);
        id<MTLTexture> target = surface_texture(t, s, MTLTextureUsageRenderTarget);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(target, three[2] / 255.0, three[1] / 255.0, three[0] / 255.0, 1)];
        [enc endEncoding];
        if (amt_commit_wait(cb, "surface.seed: the device draws into the surface")) {
            right = 0;
            for (int i = 0; i < 3; i++)
                right += surface_reads(t, tex, out, three, "surface.seed: reading after the device drew");
            CHECK(right == 3, "surface.seed: %s: after the device drew into the surface, three reads have the frame (%u)", what, right);
            bool in_bytes = IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess;
            if (in_bytes) {
                const uint8_t *base = IOSurfaceGetBaseAddress(s);
                const size_t row = IOSurfaceGetBytesPerRow(s);

                for (size_t y = 0; y < sizes[k].h && in_bytes; y++)
                    for (size_t x = 0; x < sizes[k].w; x++)
                        if (memcmp(base + y * row + 4 * x, three, 4)) {
                            in_bytes = false;
                            break;
                        }
                IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
            }
            CHECK(in_bytes, "surface.seed: %s: and the surface's own bytes hold it", what);
            /* (Apple's device writes the surface's memory itself and does not move the seed: the card only) */
            if (!t->ref)
                CHECK(IOSurfaceGetSeed(s) != seed0, "surface.seed: %s: the surface's seed moved when the card had written it (%u, was %u)",
                      what, IOSurfaceGetSeed(s), seed0);
        }
        /* and the CPU once more, behind the device's frame */
        surface_fill(s, one);
        CHECK(surface_reads(t, tex, out, one, "surface.seed: reading after the CPU wrote again"), "surface.seed: %s: the CPU writes again, "
              "and the texture reads that", what);
        CFRelease(s);
    }
}

/* --- headless ----------------------------------------------------------------------------------------------------- */

/* the child's part (AMT_SERVER_HEADLESS=<name>): says what its device answers */
static bool server_headless_child(struct amt *t)
{
    printf("headless %d\n", t->dev.isHeadless);
    fflush(stdout);
    return true;
}

/* Starts this program (or a copy of it under another name) as another process with the given environment words,
 * and returns what its device said to isHeadless: 1, 0, or -1 if it said nothing. */
static int headless_of(const char *program, const char *const *env_words)
{
    static char *child_argv[64];
    static char *child_env[256];
    int from_child[2], argc = 0, envc = 0, answer = -1, status = 0;
    char line[160];
    pid_t pid = 0;
    posix_spawn_file_actions_t actions;

    if (!g_amt_argv || pipe(from_child))
        return -1;
    child_argv[argc++] = (char *)program;
    for (char **a = g_amt_argv + 1; *a && argc < 62; a++) {
        if ((!strcmp(*a, "--record") || !strcmp(*a, "--loop") || !strcmp(*a, "--sub")) && a[1]) {
            a++;
            continue;
        }
        child_argv[argc++] = *a;
    }
    child_argv[argc] = NULL;
    for (char **e = environ; *e && envc < 240; e++)
        if (strncmp(*e, "ARCXE_METAL_HEADLESS=", 21) && strncmp(*e, "AMT_SERVER_", 11))
            child_env[envc++] = *e;
    child_env[envc++] = "AMT_SERVER_HEADLESS=1";
    for (const char *const *w = env_words; w && *w && envc < 254; w++)
        child_env[envc++] = (char *)*w;
    child_env[envc] = NULL;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, from_child[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, from_child[0]);
    const int err = posix_spawn(&pid, program, &actions, NULL, child_argv, child_env);
    posix_spawn_file_actions_destroy(&actions);
    close(from_child[1]);
    FILE *in = fdopen(from_child[0], "r");
    if (!err && in)
        while (fgets(line, sizeof(line), in))
            if (sscanf(line, "headless %d", &answer) == 1)
                break;
    if (in) {
        while (fgets(line, sizeof(line), in))
            ;
        fclose(in);
    }
    if (!err)
        waitpid(pid, &status, 0);
    return answer;
}

static void case_headless(struct amt *t)
{
    char path[1024], other[1100];
    uint32_t size = sizeof(path);
    static const char *const asks[] = { "ARCXE_METAL_HEADLESS=0", NULL };
    static const char *const asks_and_allowed[] = { "ARCXE_METAL_HEADLESS=0", "ARCXE_METAL=1", NULL };
    static const char *const says_one[] = { "ARCXE_METAL_HEADLESS=1", NULL };

    if (t->ref) {
        /* Apple's device drives this Mac's display, or does not: it says which, and nothing here changes it */
        amt_note("headless: Apple's device says isHeadless %d", t->dev.isHeadless);
        return;
    }
    CHECK(t->dev.isHeadless, "headless: the device says it is headless");
    NEEDV(!_NSGetExecutablePath(path, &size), "headless: the program's own path");
    if (strcmp(getprogname(), "arcxe-metal")) {
        amt_skip("headless: this program is not named arcxe-metal (%s): what the driver answers the test program is not asked", getprogname());
        return;
    }
    CHECK(headless_of(path, NULL) == 1, "headless: another process of this program is told the same");
    CHECK(headless_of(path, says_one) == 1, "headless: also with ARCXE_METAL_HEADLESS=1");
    CHECK(headless_of(path, asks) == 0, "headless: one that asks for it (ARCXE_METAL_HEADLESS=0) is told the device is not headless");
    /* the same program under another name gets a device only with ARCXE_METAL=1, and is told "headless" whatever it asks */
    snprintf(other, sizeof(other), "%sarcxe-metal-other-%d", NSTemporaryDirectory().UTF8String, getpid());
    NSError *error = nil;
    [[NSFileManager defaultManager] removeItemAtPath:@(other) error:NULL];
    if ([[NSFileManager defaultManager] copyItemAtPath:@(path) toPath:@(other) error:&error]) {
        CHECK(headless_of(other, asks_and_allowed) == 1, "headless: a program of another name that asks the same is still told \"headless\"");
        [[NSFileManager defaultManager] removeItemAtPath:@(other) error:NULL];
    } else {
        amt_check(0, "headless: a copy of the program under another name (%s)", error.localizedDescription.UTF8String);
    }
}

/* --- the store of translated shaders ---------------------------------------------------------------------------- */

enum { STORE_FRAGMENTS = 6, STORE_KERNELS = 2, STORE_ENTRIES = 1 + 2 * STORE_FRAGMENTS + STORE_KERNELS };

static NSString *const g_store_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct SOut { float4 pos [[position]]; float2 uv; };\n"
     "vertex SOut store_vs(uint vid [[vertex_id]])\n"
     "{\n"
     "    SOut o;\n"
     "    float2 p = float2((vid << 1) & 2, vid & 2);\n"
     "    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
     "    o.uv = p;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 store_f0(SOut in [[stage_in]]) { return float4(in.uv.x, in.uv.y, 0.25, 1.0); }\n"
     "fragment float4 store_f1(SOut in [[stage_in]]) { return float4(in.uv.y, 0.5, in.uv.x, 1.0); }\n"
     "fragment float4 store_f2(SOut in [[stage_in]]) { return float4(step(0.5, in.uv.x), step(0.5, in.uv.y), 0.75, 1.0); }\n"
     "fragment float4 store_f3(SOut in [[stage_in]]) { return float4(fract(in.uv * 4.0), 0.0, 1.0); }\n"
     "fragment float4 store_f4(SOut in [[stage_in]], constant float4 &tint [[buffer(0)]]) { return float4(in.uv, 0.0, 1.0) * tint; }\n"
     "fragment float4 store_f5(SOut in [[stage_in]]) { return float4(1.0 - in.uv.x, 1.0 - in.uv.y, in.uv.x * in.uv.y, 1.0); }\n"
     "kernel void store_k0(device uint *out [[buffer(0)]], uint3 tid [[thread_position_in_grid]]) { out[tid.x] = tid.x * 2654435761u; }\n"
     "kernel void store_k1(device uint *out [[buffer(0)]], uint3 tid [[thread_position_in_grid]]) { out[tid.x] = (tid.x ^ 0x5bd1e995u) + 7u; }\n";

/*
 * The child's part (AMT_SERVER_STORE=1): makes a pipeline of each of the functions above, draws or dispatches with
 * each, and says what came out (a sum over every byte) and what the driver's counts are.
 */
static bool server_store_child(struct amt *t)
{
    id<MTLLibrary> lib = amt_library(t, g_store_source, "store: the functions");
    uint64_t sum = 0xcbf29ce484222325ull;
    const float tint[4] = { 0.5f, 0.25f, 1.0f, 1.0f };

    if (!lib)
        return false;
    for (int i = 0; i < STORE_FRAGMENTS; i++) {
        id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"store_vs", [NSString stringWithFormat:@"store_f%d", i], MTLPixelFormatRGBA8Unorm, nil,
                                                       "store: a render pipeline");
        id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = pso && target ? [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 1)] : nil;

        if (!enc)
            return false;
        [enc setRenderPipelineState:pso];
        [enc setFragmentBytes:tint length:sizeof(tint) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "store: a draw"))
            return false;
        NSData *pixels = amt_read(t, target, 0, 0, 4, "store: the picture");
        const uint8_t *p = pixels.bytes;
        for (NSUInteger k = 0; k < pixels.length; k++)
            sum = (sum ^ p[k]) * 0x100000001b3ull;
    }
    for (int i = 0; i < STORE_KERNELS; i++) {
        id<MTLComputePipelineState> pso = amt_compute_pipeline(t, lib, [NSString stringWithFormat:@"store_k%d", i], "store: a compute pipeline");
        id<MTLBuffer> out = [t->dev newBufferWithLength:256 * 4 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = pso && out ? [cb computeCommandEncoder] : nil;

        if (!enc)
            return false;
        [enc setComputePipelineState:pso];
        [enc setBuffer:out offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(256, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "store: a dispatch"))
            return false;
        const uint8_t *p = out.contents;
        for (NSUInteger k = 0; k < out.length; k++)
            sum = (sum ^ p[k]) * 0x100000001b3ull;
    }
    printf("store sum %016llx hit %llu miss %llu bad %llu written %llu translated %llu\n", (unsigned long long)sum, stat_of(t, @"store-hit"),
           stat_of(t, @"store-miss"), stat_of(t, @"store-bad"), stat_of(t, @"store-written"), stat_of(t, @"translated"));
    fflush(stdout);
    return true;
}

struct store_run {
    bool ran;
    unsigned long long sum, hit, miss, bad, written, translated;
};

/* Starts this program as another process with the store in `dir` (or with the store's variable set to `value`),
 * and one more word of environment if `extra` is not NULL. */
static struct store_run store_child(const char *value, const char *extra)
{
    static char *child_argv[64];
    static char *child_env[256];
    static char store_word[1200];
    struct store_run r = { 0 };
    char path[1024], line[400];
    uint32_t size = sizeof(path);
    int from_child[2], argc = 0, envc = 0, status = 0;
    pid_t pid = 0;
    posix_spawn_file_actions_t actions;

    if (!g_amt_argv || _NSGetExecutablePath(path, &size) || pipe(from_child))
        return r;
    for (char **a = g_amt_argv; *a && argc < 62; a++) {
        if ((!strcmp(*a, "--record") || !strcmp(*a, "--loop") || !strcmp(*a, "--sub")) && a[1]) {
            a++;
            continue;
        }
        child_argv[argc++] = *a;
    }
    child_argv[argc] = NULL;
    for (char **e = environ; *e && envc < 240; e++)
        if (strncmp(*e, "ARCXE_METAL_SHADER_STORE=", 25) && strncmp(*e, "AMT_SERVER_", 11) && strncmp(*e, "NVMTL_AMT_", 10))
            child_env[envc++] = *e;
    snprintf(store_word, sizeof(store_word), "ARCXE_METAL_SHADER_STORE=%s", value);
    child_env[envc++] = store_word;
    child_env[envc++] = "AMT_SERVER_STORE=1";
    if (extra)
        child_env[envc++] = (char *)extra;
    child_env[envc] = NULL;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, from_child[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, from_child[0]);
    const int err = posix_spawn(&pid, path, &actions, NULL, child_argv, child_env);
    posix_spawn_file_actions_destroy(&actions);
    close(from_child[1]);
    FILE *in = fdopen(from_child[0], "r");
    if (!err && in)
        while (fgets(line, sizeof(line), in))
            if (sscanf(line, "store sum %llx hit %llu miss %llu bad %llu written %llu translated %llu", &r.sum, &r.hit, &r.miss, &r.bad,
                       &r.written, &r.translated) == 6)
                r.ran = true;
    if (in)
        fclose(in);
    if (!err)
        waitpid(pid, &status, 0);
    return r;
}

/* the entries of the store under `dir` (it has one directory per pair of builds), sorted */
static NSArray<NSString *> *store_entries(NSString *dir)
{
    NSMutableArray *all = [NSMutableArray new];

    for (NSString *sub in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:NULL] ?: @[])
        for (NSString *f in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:[dir stringByAppendingPathComponent:sub] error:NULL] ?: @[])
            if ([f hasSuffix:@".axm"])
                [all addObject:[[dir stringByAppendingPathComponent:sub] stringByAppendingPathComponent:f]];
    return [all sortedArrayUsingSelector:@selector(compare:)];
}

static void case_store(struct amt *t)
{
    if (t->ref) {
        amt_note("store: Apple's device has its own; nothing of this driver's to try");
        return;
    }
    if (geteuid() == 0) {
        amt_skip("store: a process of root's keeps no store, and this one is root's");
        return;
    }
    NSString *dir = [NSString stringWithFormat:@"%@arcxe-metal-store-%d", NSTemporaryDirectory(), getpid()];
    NSFileManager *fm = [NSFileManager defaultManager];

    [fm removeItemAtPath:dir error:NULL];
    NEEDV(!mkdir(dir.fileSystemRepresentation, 0700), "store: a directory of this user's own for the store");
    /* 1. an empty store: everything is translated and kept */
    const struct store_run first = store_child(dir.fileSystemRepresentation, NULL);
    CHECK(first.ran && first.hit == 0 && first.translated == 1 + STORE_FRAGMENTS + STORE_KERNELS && first.written == STORE_ENTRIES,
          "store: with an empty store a process translates its %d functions and keeps %d entries (ran %d: %llu translated, %llu kept, %llu "
          "found)", 1 + STORE_FRAGMENTS + STORE_KERNELS, STORE_ENTRIES, first.ran, first.translated, first.written, first.hit);
    NSArray<NSString *> *entries = store_entries(dir);
    CHECK(entries.count == STORE_ENTRIES, "store: %d files are in the store (%lu)", STORE_ENTRIES, (unsigned long)entries.count);
    bool private_files = entries.count > 0;
    for (NSString *e in entries) {
        struct stat st;

        private_files &= !lstat(e.fileSystemRepresentation, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() && (st.st_mode & 0777) == 0600;
    }
    CHECK(private_files, "store: each is a regular file of this user's that nobody else can read or write");
    /* 2. a second process: nothing is translated, and what it draws is the same */
    const struct store_run second = store_child(dir.fileSystemRepresentation, NULL);
    CHECK(second.ran && second.translated == 0 && second.hit == STORE_ENTRIES && second.written == 0 && second.bad == 0,
          "store: a second process translates nothing: %llu entries found, %llu translated, %llu written, %llu refused", second.hit,
          second.translated, second.written, second.bad);
    CHECK(second.ran && second.sum == first.sum, "store: and draws and computes the same, byte for byte (%016llx, %016llx)", second.sum, first.sum);
    /* 3. entries that are no entries: cut short, a byte changed, something else altogether, writable by the group,
     * and a link to a good entry. None is used; each is replaced by a good one. */
    if (entries.count == STORE_ENTRIES) {
        NSMutableData *d;
        const char *e0 = entries[0].fileSystemRepresentation, *e1 = entries[1].fileSystemRepresentation, *e2 = entries[2].fileSystemRepresentation,
                   *e3 = entries[3].fileSystemRepresentation, *e4 = entries[4].fileSystemRepresentation;

        d = [NSMutableData dataWithContentsOfFile:entries[0]];
        bool damaged = d.length >= 65 && [[d subdataWithRange:NSMakeRange(0, d.length - 1)] writeToFile:entries[0] atomically:NO];
        /* (the last byte: of a translation's reflection or SPIR-V, or the one byte of a function's facts) */
        d = [NSMutableData dataWithContentsOfFile:entries[1]];
        damaged &= d.length >= 65;
        if (d.length >= 65) {
            ((uint8_t *)d.mutableBytes)[d.length - 1] ^= 0x10;
            damaged &= [d writeToFile:entries[1] atomically:NO];
        }
        damaged &= [[NSMutableData dataWithLength:100] writeToFile:entries[2] atomically:NO];
        damaged &= !chmod(e0, 0600) && !chmod(e1, 0600) && !chmod(e2, 0600) && !chmod(e3, 0664);
        damaged &= !unlink(e4) && !symlink(entries[5].fileSystemRepresentation, e4);
        CHECK(damaged, "store: (five entries damaged for the next run)");
        const struct store_run third = store_child(dir.fileSystemRepresentation, NULL);
        CHECK(third.ran && third.bad == 4 && third.miss == 1 && third.hit == STORE_ENTRIES - 5 && third.written == 5,
              "store: an entry cut short, one with a byte changed, one that is none, one the group may write: refused (%llu); a link: "
              "not followed (%llu not found); the other %d used (%llu); five written anew (%llu)", third.bad, third.miss,
              STORE_ENTRIES - 5, third.hit, third.written);
        CHECK(third.ran && third.sum == first.sum, "store: and the process draws and computes the same (%016llx)", third.sum);
        struct stat st;
        CHECK(!lstat(e4, &st) && S_ISREG(st.st_mode) && !lstat(e3, &st) && (st.st_mode & 0777) == 0600, "store: the link was replaced by a "
              "file, and the file the group could write by one it cannot");
        const struct store_run fourth = store_child(dir.fileSystemRepresentation, NULL);
        CHECK(fourth.ran && fourth.hit == STORE_ENTRIES && fourth.translated == 0 && fourth.bad == 0 && fourth.sum == first.sum,
              "store: the process after that finds all %d again and translates nothing (%llu found, %llu translated)", STORE_ENTRIES,
              fourth.hit, fourth.translated);
    }
    /* 4. a switch of the translator's in the environment is part of the key: nothing kept without it is used with it */
    const struct store_run other = store_child(dir.fileSystemRepresentation, "NVMTL_AMT_STORE_KEY=1");
    CHECK(other.ran && other.hit == 0 && other.translated == 1 + STORE_FRAGMENTS + STORE_KERNELS && other.written == STORE_ENTRIES,
          "store: with another switch of the translator's in the environment nothing of the store is used (%llu found, %llu translated, "
          "%llu kept)", other.hit, other.translated, other.written);
    CHECK(store_entries(dir).count == 2 * STORE_ENTRIES, "store: and the store holds both sets (%lu files)", (unsigned long)store_entries(dir).count);
    /* 5. a directory others can write is not used; neither is one that is a link; switched off, nothing is kept */
    NSString *open_dir = [dir stringByAppendingString:@"-open"], *link_dir = [dir stringByAppendingString:@"-link"];
    [fm removeItemAtPath:open_dir error:NULL];
    [fm removeItemAtPath:link_dir error:NULL];
    if (!mkdir(open_dir.fileSystemRepresentation, 0700) && !chmod(open_dir.fileSystemRepresentation, 0777) &&
        !symlink(dir.fileSystemRepresentation, link_dir.fileSystemRepresentation)) {
        const struct store_run open_run = store_child(open_dir.fileSystemRepresentation, NULL);
        const struct store_run link_run = store_child(link_dir.fileSystemRepresentation, NULL);

        CHECK(open_run.ran && open_run.written == 0 && open_run.hit == 0 && open_run.translated == 1 + STORE_FRAGMENTS + STORE_KERNELS &&
              open_run.sum == first.sum && store_entries(open_dir).count == 0, "store: a directory that others can write is not used: "
              "nothing kept, everything translated, the same drawn");
        CHECK(link_run.ran && link_run.written == 0 && link_run.hit == 0 && link_run.sum == first.sum, "store: neither is a link to a "
              "directory, though a good store is behind it");
    }
    const struct store_run off = store_child("0", NULL);
    CHECK(off.ran && off.written == 0 && off.hit == 0 && off.miss == 0 && off.translated == 1 + STORE_FRAGMENTS + STORE_KERNELS && off.sum == first.sum,
          "store: with ARCXE_METAL_SHADER_STORE=0 there is no store: everything translated, nothing kept or looked for, the same drawn");
    [fm removeItemAtPath:dir error:NULL];
    [fm removeItemAtPath:open_dir error:NULL];
    [fm removeItemAtPath:link_dir error:NULL];
}

/* --- Core Animation on a queue of its own ------------------------------------------------------------------------ */

static void case_ca_queue(struct amt *t)
{
    enum { W = 640, H = 480 };
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatBGRA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    char absent[256];

    NEEDV(target && srgb, "ca_queue: a target texture");
    snprintf(absent, sizeof(absent), "%sarcxe-metal-absent-%d-caqueue.txt", NSTemporaryDirectory().UTF8String, getpid());
    unlink(absent);
    setenv("ARCXE_METAL_ABSENT", absent, 1);
    /* no kCARendererMetalCommandQueue: the renderer makes its own queue on the texture's device, gives it two
     * dispatch queues and a priority, and commits to it by itself */
    CARenderer *r = [CARenderer rendererWithMTLTexture:target options:@{ kCARendererColorSpace : (__bridge id)srgb }];
    NEEDV(r != nil, "ca_queue: a CARenderer on a texture of the device, with no queue handed to it");
    const CGFloat ground[4] = { 200 / 255.0, 30 / 255.0, 60 / 255.0, 1 }, middle[4] = { 20 / 255.0, 120 / 255.0, 240 / 255.0, 1 };
    CGColorRef gc = CGColorCreate(srgb, ground), mc = CGColorCreate(srgb, middle);
    CALayer *root = [CALayer layer], *inner = [CALayer layer];
    root.frame = CGRectMake(0, 0, W, H);
    root.backgroundColor = gc;
    inner.frame = CGRectMake(W / 4, H / 4, W / 2, H / 2);
    inner.backgroundColor = mc;
    inner.cornerRadius = 24;
    [root addSublayer:inner];
    r.layer = root;
    r.bounds = CGRectMake(0, 0, W, H);
    [CATransaction flush];
    bool right = false;
    double took = 0;
    uint8_t corner[4] = { 0 }, centre[4] = { 0 };
    for (int frame = 0; frame < 3 && !right; frame++) {
        const double t0 = amt_ms();

        [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
        [r addUpdateRect:r.bounds];
        [r render];
        [r endFrame];
        /* the renderer's command buffers are on a queue this program does not hold: the picture is looked for
         * until it is there (a second, at most, a frame) */
        for (int look = 0; look < 100 && !right; look++) {
            NSData *bytes = amt_read(t, target, 0, 0, 4, "ca_queue: the target");
            const uint8_t *p = bytes.bytes;

            if (!bytes)
                break;
            memcpy(corner, p + 4 * (10 * W + 10), 4);
            memcpy(centre, p + 4 * ((H / 2) * W + W / 2), 4);
            right = abs(corner[2] - 200) <= 1 && abs(corner[1] - 30) <= 1 && abs(corner[0] - 60) <= 1 && abs(centre[2] - 20) <= 1 &&
                    abs(centre[1] - 120) <= 1 && abs(centre[0] - 240) <= 1;
            if (!right)
                usleep(10000);
        }
        took = amt_ms() - t0;
    }
    CHECK(right, "ca_queue: Core Animation drew the tree with a queue of its own: the ground and the layer in the middle are their colours "
          "(the corner reads %u,%u,%u, the centre %u,%u,%u)", corner[2], corner[1], corner[0], centre[2], centre[1], centre[0]);
    amt_note("ca_queue: the frame that showed it took %.0f ms with the looks", took);
    r.layer = nil;
    [CATransaction flush];
    r = nil;
    CGColorRelease(gc);
    CGColorRelease(mc);
    CGColorSpaceRelease(srgb);
    NSString *text = [NSString stringWithContentsOfFile:@(absent) encoding:NSUTF8StringEncoding error:NULL];
    unsigned n = 0;
    for (NSString *l in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]])
        n += l.length != 0;
    if (!t->ref) {
        CHECK(n == 0, "ca_queue: Core Animation asked the driver for nothing it has not, of its own queue or otherwise (%u method(s))", n);
        for (NSString *l in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]])
            if (l.length)
                printf("         %s\n", l.UTF8String);
    }
    unlink(absent);
    unsetenv("ARCXE_METAL_ABSENT");
}

/* --- the part ---------------------------------------------------------------------------------------------------- */

void amt_server_skylight(struct amt *t);        /* amt_skylight.m: the cases skylight, blur, coredisplay, mps */

bool amt_part_server(struct amt *t)
{
    const char *owner = getenv("AMT_SERVER_OWNER"), *headless = getenv("AMT_SERVER_HEADLESS"), *store = getenv("AMT_SERVER_STORE");

    if (owner && owner[0])
        return server_owner(t, owner);
    if (headless && headless[0])
        return server_headless_child(t);
    if (store && store[0])
        return server_store_child(t);
    RUN("small", case_small(t));
    RUN("queues", case_queues(t));
    RUN("event.cpu", case_event_cpu(t));
    RUN("event.signal", case_event_signal(t));
    RUN("event.wait", case_event_wait(t));
    RUN("event.queues", case_event_queues(t));
    RUN("event.chain", case_event_chain(t));
    RUN("event.plain", case_event_plain(t));
    RUN("event.process", case_event_process(t));
    RUN("surface.seed", case_surface_seed(t));
    RUN("headless", case_headless(t));
    RUN("store", case_store(t));
    RUN("ca_queue", case_ca_queue(t));
    amt_server_skylight(t);
    return true;
}
