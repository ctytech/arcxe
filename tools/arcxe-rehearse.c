/* SPDX-License-Identifier: MIT */
/*
 * arcxe-rehearse: plays WindowServer's part in a rehearsal of the one-shot boot session (kexts/ArcXe/arcxe_boot.h),
 * so that what the kernel does when that process closes a connection, reconnects, is killed or exits can be run on
 * the card without WindowServer. The kernel binds a rehearsal session (config boot-rehearsal=1 with metal=1 and
 * pipe=1, after a bring-up by hand) to a process of exactly this name, and never to WindowServer then.
 *
 * Nothing it does puts a pixel anywhere: its one transaction carries an empty plane, which the pipe completes
 * without a copy.
 *
 * Steps, done in order, each printing one line:
 *   grant     open the accelerator's device client (type "AXE2") and take the session's grant on it; the
 *             connection is kept, as the bundle keeps WindowServer's (g_windowserver_grant)
 *   again     ask for the grant again on that connection (the answer says the connection still works)
 *   device    open another device client on the accelerator and close it (what ANV does when it reconnects)
 *   pipe      open the display pipe's client (type 4): index, capabilities, a port for messages
 *   txn       one transaction with an empty plane and a token; wait for its message
 *   agdc      open the AGDC object's client (type 2), as IOPresentment does
 *   spin N    call the grant's connection over and over for N seconds (calls in flight during a withdrawal)
 *   waitloop N  wait (selector 9, 1000 ms each) for the last transaction to be "complete", which it never is
 *             without a later one, for N seconds: long calls in flight during a withdrawal
 *   hold N    sleep N seconds (0: until killed)
 *   close     close every connection, last first
 *   exit      exit without closing anything (the ports go with the process)
 *   crash     abort()
 *
 * Build (on the test machine): cc -O1 -Wall tools/arcxe-rehearse.c -framework IOKit -framework CoreFoundation
 *                              -o out/arcxe-rehearse
 */
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../kexts/ArcXe/arcxe_metal.h"  /* ARCXE_ACCEL_CLIENT_TYPE, ARCXE_DOOR_WS_ONCE: the project's own */

/* Apple's pipe client, the numbers IOPresentment calls it with: written out, as that code has them, rather than taken
 * from the kext's header (arcxe_pipe.h has them too) */
#define PIPE_TYPE           4u
#define SEL_INDEX           0u
#define SEL_CAPS            2u
#define SEL_NOTIFY          3u
#define SEL_BEGIN           4u
#define SEL_END             8u
#define BLOCK_BYTES         0x118u

static io_connect_t g_grant, g_pipe;
static IONotificationPortRef g_port;
static dispatch_semaphore_t g_arrived;
static uint64_t g_words[16];
static uint32_t g_last_id;
static uint32_t g_count;

static void wr32(uint8_t *p, size_t off, uint32_t v) { memcpy(p + off, &v, 4); }
static void wr64(uint8_t *p, size_t off, uint64_t v) { memcpy(p + off, &v, 8); }

static io_service_t service(const char *cls)
{
    return IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(cls));
}

static void message(void *refcon, IOReturn result, void **args, uint32_t count)
{
    (void)refcon;
    (void)result;
    g_count = count;
    for (uint32_t i = 0; i < count && i < 16; i++)
        g_words[i] = (uint64_t)(uintptr_t)args[i];
    dispatch_semaphore_signal(g_arrived);
}

static int ask_grant(io_connect_t c, const char *what)
{
    uint64_t answer = 0;
    uint32_t count = 1;
    const kern_return_t kr = IOConnectCallScalarMethod(c, ARCXE_DOOR_WS_ONCE, NULL, 0, &answer, &count);

    printf("%s: call %#x, answer %llu (0: granted; 1 EPERM another process; 2 ENOENT over or given; 6 ENXIO no boot "
           "service; 35 EAGAIN pipe not ready)\n", what, kr, (unsigned long long)answer);
    return kr == KERN_SUCCESS && answer == 0 ? 0 : 1;
}

static int step(int argc, char **argv, int *i)
{
    const char *s = argv[*i];

    if (!strcmp(s, "grant")) {
        io_service_t a = service("ArcXeAccelerator");
        kern_return_t kr = a ? IOServiceOpen(a, mach_task_self(), ARCXE_ACCEL_CLIENT_TYPE, &g_grant) : kIOReturnNotFound;

        if (a)
            IOObjectRelease(a);
        printf("grant: open %#x\n", kr);
        return kr == KERN_SUCCESS ? ask_grant(g_grant, "grant") : 1;
    }
    if (!strcmp(s, "again"))
        return g_grant ? (ask_grant(g_grant, "again"), 0) : 1;
    if (!strcmp(s, "device")) {
        io_service_t a = service("ArcXeAccelerator");
        io_connect_t c = IO_OBJECT_NULL;
        kern_return_t kr = a ? IOServiceOpen(a, mach_task_self(), ARCXE_ACCEL_CLIENT_TYPE, &c) : kIOReturnNotFound;

        if (a)
            IOObjectRelease(a);
        printf("device: open %#x, close %#x\n", kr, kr == KERN_SUCCESS ? IOServiceClose(c) : 0);
        return kr == KERN_SUCCESS ? 0 : 1;
    }
    if (!strcmp(s, "pipe")) {
        io_service_t a = service("ArcXeAccelerator");
        uint64_t index = 0, id = 77, ref[kOSAsyncRef64Count] = { 0 };
        uint32_t outs = 1;
        uint8_t in[0x18];
        char caps[0x4000];
        size_t capsLen = sizeof(caps);
        kern_return_t kr = a ? IOServiceOpen(a, mach_task_self(), PIPE_TYPE, &g_pipe) : kIOReturnNotFound;

        if (a)
            IOObjectRelease(a);
        printf("pipe: open %#x\n", kr);
        if (kr != KERN_SUCCESS)
            return 1;
        kr = IOConnectCallScalarMethod(g_pipe, SEL_INDEX, &index, 1, &id, &outs);
        printf("pipe: index %#x, id %llu\n", kr, (unsigned long long)id);
        memset(caps, 0, sizeof(caps));
        kr = IOConnectCallStructMethod(g_pipe, SEL_CAPS, NULL, 0, caps, &capsLen);
        printf("pipe: capabilities %#x, %zu bytes: %.200s\n", kr, capsLen, caps);
        memset(in, 0xee, sizeof(in));
        wr32(in, 0x10, 1);
        g_arrived = dispatch_semaphore_create(0);
        g_port = IONotificationPortCreate(kIOMainPortDefault);
        IONotificationPortSetDispatchQueue(g_port, dispatch_queue_create("arcxe.rehearse", DISPATCH_QUEUE_SERIAL));
        ref[kIOAsyncCalloutFuncIndex] = (uint64_t)(uintptr_t)&message;
        kr = IOConnectCallAsyncMethod(g_pipe, SEL_NOTIFY, IONotificationPortGetMachPort(g_port), ref, 3, NULL, 0, in,
                                      sizeof(in), NULL, NULL, NULL, NULL);
        printf("pipe: notify %#x\n", kr);
        return kr == KERN_SUCCESS ? 0 : 1;
    }
    if (!strcmp(s, "txn")) {
        uint8_t blk[BLOCK_BYTES];
        uint64_t id = 0;
        uint32_t outs = 1;
        kern_return_t kr = g_pipe ? IOConnectCallScalarMethod(g_pipe, SEL_BEGIN, NULL, 0, &id, &outs) : kIOReturnNotOpen;

        if (kr != KERN_SUCCESS) {
            printf("txn: begin %#x\n", kr);
            return 1;
        }
        memset(blk, 0, sizeof(blk));
        wr64(blk, 0x00, 0x101);                 /* plane 0 and the time: a plain frame's mask */
        wr64(blk, 0x08, mach_absolute_time());
        wr32(blk, 0x10, (uint32_t)id);
        wr32(blk, 0x14, 1);
        wr32(blk, 0x18, 0);                     /* plane 0 empty: nothing is copied */
        wr64(blk, 0x100, 0x5eed);
        kr = IOConnectCallStructMethod(g_pipe, SEL_END, blk, sizeof(blk), NULL, NULL);
        if (kr == KERN_SUCCESS)
            g_last_id = (uint32_t)id;
        const long waited = dispatch_semaphore_wait(g_arrived, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
        printf("txn: id %llu, end %#x, message %s: %u words, token %#llx, word1 %#llx, type %llu\n",
               (unsigned long long)id, kr, waited ? "NOT received" : "received", g_count,
               (unsigned long long)g_words[0], (unsigned long long)g_words[1], (unsigned long long)g_words[8]);
        return kr == KERN_SUCCESS && !waited && g_words[0] == 0x5eed && g_words[8] == 1 ? 0 : 1;
    }
    if (!strcmp(s, "spin")) {
        const int seconds = *i + 1 < argc ? atoi(argv[++*i]) : 1;
        const uint64_t end = mach_absolute_time() + (uint64_t)seconds * 1000000000ull;  /* (ticks are ns here) */
        uint64_t calls = 0, failures = 0;
        kern_return_t first = KERN_SUCCESS;

        while (g_grant && mach_absolute_time() < end) {
            uint64_t answer = 0;
            uint32_t count = 1;
            const kern_return_t kr = IOConnectCallScalarMethod(g_grant, ARCXE_DOOR_WS_ONCE, NULL, 0, &answer, &count);

            calls++;
            if (kr != KERN_SUCCESS) {
                if (!failures++)
                    first = kr;
                usleep(1000);
            }
        }
        printf("spin: %llu calls, %llu failed (first %#x)\n", (unsigned long long)calls, (unsigned long long)failures, first);
        return 0;
    }
    if (!strcmp(s, "waitloop")) {
        const int seconds = *i + 1 < argc ? atoi(argv[++*i]) : 1;
        const uint64_t end = mach_absolute_time() + (uint64_t)seconds * 1000000000ull;
        uint64_t calls = 0;
        kern_return_t last = KERN_SUCCESS;

        while (g_pipe && g_last_id && mach_absolute_time() < end) {
            uint8_t in[0xc];

            wr32(in, 0, g_last_id);
            wr32(in, 4, 2);                     /* level "complete", may wait */
            wr32(in, 8, 1000);
            last = IOConnectCallStructMethod(g_pipe, 9, in, sizeof(in), NULL, NULL);
            calls++;
            if (last != KERN_SUCCESS && last != kIOReturnTimeout)
                break;                          /* anything but "not yet": the pipe has gone */
        }
        printf("waitloop: %llu calls, last %#x\n", (unsigned long long)calls, last);
        return 0;
    }
    if (!strcmp(s, "agdc")) {
        io_service_t d = service("ArcXeGraphicsDeviceControl");
        io_connect_t c = IO_OBJECT_NULL;
        kern_return_t kr = d ? IOServiceOpen(d, mach_task_self(), 2, &c) : kIOReturnNotFound;

        if (d)
            IOObjectRelease(d);
        printf("agdc: open type 2 %#x (0xe00002e2: refused)\n", kr);
        if (kr == KERN_SUCCESS)
            IOServiceClose(c);
        return 0;
    }
    if (!strcmp(s, "hold")) {
        const int seconds = *i + 1 < argc ? atoi(argv[++*i]) : 0;

        printf("hold: %d s (pid %d)\n", seconds, getpid());
        fflush(stdout);
        if (seconds > 0)
            sleep((unsigned)seconds);
        else
            for (;;)
                pause();
        return 0;
    }
    if (!strcmp(s, "close")) {
        printf("close: pipe %#x, grant %#x\n", g_pipe ? IOServiceClose(g_pipe) : 0, g_grant ? IOServiceClose(g_grant) : 0);
        g_pipe = g_grant = IO_OBJECT_NULL;
        return 0;
    }
    if (!strcmp(s, "exit")) {
        printf("exit: without closing\n");
        fflush(stdout);
        _exit(0);
    }
    if (!strcmp(s, "crash")) {
        printf("crash\n");
        fflush(stdout);
        abort();
    }
    fprintf(stderr, "unknown step %s\n", s);
    return 2;
}

int main(int argc, char **argv)
{
    int failed = 0;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (strcmp(getprogname(), "arcxe-rehearse"))
        fprintf(stderr, "note: the kernel binds a rehearsal to a process named arcxe-rehearse, this is %s\n", getprogname());
    for (int i = 1; i < argc; i++) {
        const int r = step(argc, argv, &i);

        if (r == 2)
            return 2;
        failed += r;
    }
    printf("done: %d step(s) not as hoped\n", failed);
    return failed ? 1 : 0;
}
