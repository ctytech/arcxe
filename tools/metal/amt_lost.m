/* SPDX-License-Identifier: MIT */
/*
 * Part "lost" of tools/arcxe-metal (amt.h): a kernel that never ends, and what a Metal program sees of it.
 *
 * NEVER on a device of Apple's: the kernel would hang that Mac's GPU until macOS resets it. So this part cannot be
 * compared with Apple's device; what it checks is what Metal's interface says in words (MTLCommandBuffer.h):
 *
 *   - a command buffer always ends: waitUntilCompleted returns, the completed handlers are called once each,
 *     and the status is Completed or Error;
 *   - one that ends with status Error has an error in MTLCommandBufferErrorDomain;
 *   - MTLCommandBufferErrorTimeout: "execution of this command buffer took too long, execution of this command was
 *     interrupted and aborted";
 *   - MTLCommandBufferErrorAccessRevoked: "access to this device has been revoked because this client has been
 *     responsible for too many timeouts or hangs".
 *
 * On ArcXe the kext's timer takes a context away when a job of it does not end (five seconds for a process's
 * job), Mesa then reports its device lost, and the Metal driver tells the program: the command buffer that hung
 * ends with Timeout, and everything after it in this process with AccessRevoked. The process itself goes on,
 * and its memory can still be read.
 */
#import "amt.h"

static NSString *const g_lost_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     /* Waits for a word of its buffer that nobody writes, as tools/arcxe-vk-shaders/spin.comp does. The read is an
      * atomic one, so that it stays in the loop, and the loop counts, so that it is not taken for one that does
      * nothing: a compiler may drop a loop without effect, never-ending or not (Mesa's did, with the first version
      * of this kernel). */
     "kernel void never(device atomic_uint *word [[buffer(0)]])\n"
     "{\n"
     "    uint n = 0u;\n"
     "    while (atomic_load_explicit(&word[0], memory_order_relaxed) != 0x600df00du)\n"
     "        n++;\n"
     "    atomic_store_explicit(&word[1], n | 0x80000000u, memory_order_relaxed);\n"
     "}\n"
     "kernel void fill(device uint *out [[buffer(0)]], uint gid [[thread_position_in_grid]])\n"
     "{\n"
     "    out[gid] = gid * 3u + 1u;\n"
     "}\n";

struct ended {
    int calls;
    MTLCommandBufferStatus status;
    NSInteger code;
};

/* Commits with a completed handler that notes what it saw, and waits for it for at most `seconds`. */
static bool commit_and_wait(id<MTLCommandBuffer> cb, struct ended *e, dispatch_semaphore_t done, int seconds)
{
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
        e->calls++;
        e->status = b.status;
        e->code = b.error ? b.error.code : -1;
        dispatch_semaphore_signal(done);
    }];
    [cb commit];
    return dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)seconds * NSEC_PER_SEC)) == 0;
}

static void say_error(const char *what, id<MTLCommandBuffer> cb)
{
    NSError *e = cb.error;

    printf("       %s: status %lu, error %s code %ld: %s\n", what, (unsigned long)cb.status, e ? e.domain.UTF8String : "none",
           e ? (long)e.code : 0, e ? e.localizedDescription.UTF8String : "");
}

bool amt_part_lost(struct amt *t)
{
    enum { N = 4096 };
    id<MTLLibrary> lib = amt_library(t, g_lost_source, "lost");
    id<MTLComputePipelineState> never = amt_compute_pipeline(t, lib, @"never", "lost");
    id<MTLComputePipelineState> fill = amt_compute_pipeline(t, lib, @"fill", "lost");
    id<MTLBuffer> word = [t->dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [t->dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> copy = [t->dev newBufferWithLength:N * 4 options:MTLResourceStorageModeShared];
    dispatch_semaphore_t done1 = dispatch_semaphore_create(0), done2 = dispatch_semaphore_create(0), done3 = dispatch_semaphore_create(0);
    __block struct ended e0 = { 0 }, e1 = { 0 }, e2 = { 0 }, e3 = { 0 };
    struct ended *p0 = &e0, *p1 = &e1, *p2 = &e2, *p3 = &e3;
    int wrong = 0;

    NEED(never && fill && word && out && copy, "lost: two compute pipeline states and three buffers");

    /* before: the device works */
    id<MTLCommandBuffer> cb0 = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> c0 = [cb0 computeCommandEncoder];
    NEED(c0, "lost: a compute encoder");
    [c0 setComputePipelineState:fill];
    [c0 setBuffer:out offset:0 atIndex:0];
    [c0 dispatchThreadgroups:MTLSizeMake(N / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [c0 endEncoding];
    dispatch_semaphore_t done0 = dispatch_semaphore_create(0);
    NEED(commit_and_wait(cb0, p0, done0, 20), "lost: before the hang, a kernel's command buffer ends");
    for (uint32_t i = 0; i < N; i++)
        wrong += ((const uint32_t *)out.contents)[i] != i * 3 + 1;
    CHECK(cb0.status == MTLCommandBufferStatusCompleted && !cb0.error && !wrong,
          "lost: before the hang the device works: a kernel wrote %d values (status %lu, %d wrong)", N, (unsigned long)cb0.status, wrong);

    /* the kernel that never ends, and behind it a command buffer that only copies a buffer */
    id<MTLCommandBuffer> cb1 = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> c1 = [cb1 computeCommandEncoder];
    NEED(c1, "lost: a compute encoder for the kernel that never ends");
    [c1 setComputePipelineState:never];
    [c1 setBuffer:word offset:0 atIndex:0];
    [c1 dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [c1 endEncoding];
    id<MTLCommandBuffer> cb2 = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> b2 = [cb2 blitCommandEncoder];
    NEED(b2, "lost: a blit encoder");
    [b2 copyFromBuffer:out sourceOffset:0 toBuffer:copy destinationOffset:0 size:N * 4];
    [b2 endEncoding];
    [cb2 addCompletedHandler:^(id<MTLCommandBuffer> b) {
        p2->calls++;
        p2->status = b.status;
        p2->code = b.error ? b.error.code : -1;
        dispatch_semaphore_signal(done2);
    }];

    const double t0 = amt_ms();
    printf("       lost: a kernel that never ends is committed; the driver's timer takes it away after its limit\n");
    fflush(stdout);
    __block double took = 0;
    [cb1 addCompletedHandler:^(id<MTLCommandBuffer> b) {
        took = amt_ms() - t0;
        p1->calls++;
        p1->status = b.status;
        p1->code = b.error ? b.error.code : -1;
        dispatch_semaphore_signal(done1);
    }];
    /* both are committed before either has ended: the second is in the queue behind the kernel that never ends */
    [cb1 commit];
    [cb2 commit];
    const bool ended1 = dispatch_semaphore_wait(done1, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC)) == 0;
    const bool ended2 = dispatch_semaphore_wait(done2, dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC)) == 0;

    NEED(ended1, "lost: the command buffer of a kernel that never ends does end (its completed handler was called within 60 s)");
    [cb1 waitUntilCompleted];
    say_error("the kernel that never ends", cb1);
    /* (by itself the card's driver ends it after its limit for a job, five seconds; when another process has work
     * waiting for the engine, the card's own firmware gives a job that will not make way 640 ms and resets the engine) */
    CHECK(took >= 300 && took <= 30000, "lost: it ended %.0f ms after it was committed: not at once, and within the driver's limit for a job", took);
    CHECK(e1.calls == 1 && e1.status == MTLCommandBufferStatusError, "lost: its completed handler was called once and saw status Error (%d call(s), status %lu)",
          e1.calls, (unsigned long)e1.status);
    CHECK(cb1.status == MTLCommandBufferStatusError && cb1.error && [cb1.error.domain isEqualToString:MTLCommandBufferErrorDomain],
          "lost: its status is Error and its error is of MTLCommandBufferErrorDomain");
    CHECK(cb1.error.code == MTLCommandBufferErrorTimeout, "lost: the error is MTLCommandBufferErrorTimeout: execution took too long and was aborted (code %ld)",
          (long)cb1.error.code);
    CHECK(cb1.error.localizedDescription.length > 0, "lost: the error says what happened: %s", cb1.error.localizedDescription.UTF8String);
    CHECK(((const uint32_t *)word.contents)[1] == 0, "lost: the kernel did not get past its wait (the word behind it reads %u)",
          ((const uint32_t *)word.contents)[1]);

    /* the one committed behind it */
    NEED(ended2, "lost: the command buffer committed behind it ends too");
    [cb2 waitUntilCompleted];
    say_error("the command buffer behind it", cb2);
    CHECK(e2.calls == 1 && (cb2.status == MTLCommandBufferStatusCompleted || cb2.status == MTLCommandBufferStatusError),
          "lost: its handler was called once and its status is Completed or Error (%d call(s), status %lu)", e2.calls, (unsigned long)cb2.status);
    if (cb2.status == MTLCommandBufferStatusError)
        CHECK(cb2.error && [cb2.error.domain isEqualToString:MTLCommandBufferErrorDomain] &&
              cb2.error.code == MTLCommandBufferErrorAccessRevoked,
              "lost: it was not run, and says why: MTLCommandBufferErrorAccessRevoked (code %ld)", (long)cb2.error.code);
    else
        CHECK(!memcmp(out.contents, copy.contents, N * 4), "lost: it completed, and the copy it made is right");

    /* afterwards: a new command buffer is refused at once and says so; nothing hangs, nothing crashes */
    id<MTLCommandBuffer> cb3 = [t->queue commandBuffer];
    CHECK(cb3 != nil, "lost: afterwards the queue still hands out a command buffer");
    if (cb3) {
        id<MTLBlitCommandEncoder> b3 = [cb3 blitCommandEncoder];
        const double t3 = amt_ms();

        if (b3) {
            [b3 copyFromBuffer:out sourceOffset:0 toBuffer:copy destinationOffset:0 size:N * 4];
            [b3 endEncoding];
        }
        const bool ended3 = commit_and_wait(cb3, p3, done3, 30);
        NEED(ended3, "lost: a command buffer committed after the device was lost ends");
        [cb3 waitUntilCompleted];
        say_error("a command buffer committed afterwards", cb3);
        CHECK(e3.calls == 1 && cb3.status == MTLCommandBufferStatusError && cb3.error &&
              [cb3.error.domain isEqualToString:MTLCommandBufferErrorDomain] && cb3.error.code == MTLCommandBufferErrorAccessRevoked,
              "lost: it ends with status Error and MTLCommandBufferErrorAccessRevoked, its handler called once (status %lu, code %ld, %d call(s))",
              (unsigned long)cb3.status, cb3.error ? (long)cb3.error.code : -1, e3.calls);
        CHECK(amt_ms() - t3 < 2000, "lost: and at once (%.0f ms), not after another wait for the card", amt_ms() - t3);
    }
    /* what the program has in memory is still there */
    wrong = 0;
    for (uint32_t i = 0; i < N; i++)
        wrong += ((const uint32_t *)out.contents)[i] != i * 3 + 1;
    CHECK(!wrong, "lost: a buffer's contents can still be read, and are what they were (%d wrong)", wrong);
    /* making new things on the device is refused or works; it must not crash or hang */
    const double t4 = amt_ms();
    id<MTLBuffer> later = [t->dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLTexture> ltex = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead);
    CHECK(amt_ms() - t4 < 5000, "lost: asking for a new buffer and a new texture returns (%s, %s; %.0f ms)", later ? "a buffer" : "no buffer",
          ltex ? "a texture" : "no texture", amt_ms() - t4);
    return true;
}
