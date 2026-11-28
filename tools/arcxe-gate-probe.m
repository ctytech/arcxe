/* SPDX-License-Identifier: MIT */
/*
 * arcxe-gate-probe: what a process sees of ArcXeMTLDriver.bundle when it is NOT to have a device, without the
 * accelerator service being published (docs/HOW-IT-WORKS.md section 9, "The bundle inside Apple's processes").
 *
 * It does to the bundle what Metal's loader does once it has found the service (read from Metal of macOS
 * 26.6.1: getMetalPluginClassForService, -[MTLIOAccelService initWithAcceleratorPort:deviceClass:]): the bundle
 * by its path, the class by its name, "is it a subclass of _MTLDevice", alloc, initWithAcceleratorPort:. The
 * port it hands over is no port: a process that is refused never looks at it, and this probe is for refusals
 * only (with ARCXE_METAL=1 in the environment it does not ask at all).
 *
 * Two forms, one source:
 *   arcxe-gate-probe <ArcXeMTLDriver.bundle> [count]
 *       a program of its own (copy it under another name to be another process); asks count times (default 1);
 *       exit status 0 when every answer was "no device", 1 when a device came, 2 when the bundle did not load or
 *       has no such class
 *   libarcxe-gate-probe.dylib, with ARCXE_GATE_PROBE=<bundle> in the environment
 *       the same from a constructor, for DYLD_INSERT_LIBRARIES into a program that is not ours (one of Apple's
 *       command-line programs, run by hand); it prints one line to stderr and lets the program go on. Without
 *       the variable it does nothing.
 *
 * Build: build/build_metal_tests.sh
 */
#import <Foundation/Foundation.h>
#import <mach/mach.h>
#import <objc/runtime.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

@interface NSObject (ArcXeGateProbe)
- (id)initWithAcceleratorPort:(mach_port_t)port;
@end

static double probe_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

/* 0: every answer was nil. 1: a device came. 2: no bundle or no class. */
static int probe(const char *bundle_path, int count, char *line, size_t cap)
{
    const char *env = getenv("ARCXE_METAL");
    double t0 = probe_ms(), t1, t2;
    int devices = 0;

    if (env && !strcmp(env, "1")) {
        snprintf(line, cap, "not asked: ARCXE_METAL=1 is set, and this probe is for refusals");
        return 2;
    }
    @autoreleasepool {
        NSString *path = [[NSURL fileURLWithPath:@(bundle_path)] URLByStandardizingPath].path;
        NSBundle *bundle = [NSBundle bundleWithPath:path];
        Class cls = [bundle classNamed:@"ArcXeMTLDevice"] ?: [bundle principalClass];
        Class base = objc_getClass("_MTLDevice");

        t1 = probe_ms();
        if (!bundle || !cls) {
            snprintf(line, cap, "the bundle at %s %s", path.UTF8String, bundle ? "has no class ArcXeMTLDevice (it did not load)" : "is not there");
            return 2;
        }
        if (!base || ![cls isSubclassOfClass:base]) {
            snprintf(line, cap, "the class is not a subclass of _MTLDevice");
            return 2;
        }
        for (int i = 0; i < count; i++) {
            id device = [[cls alloc] initWithAcceleratorPort:MACH_PORT_NULL];

            if (device)
                devices++;
        }
        t2 = probe_ms();
    }
    snprintf(line, cap, "bundle loaded in %.2f ms, class ArcXeMTLDevice is a _MTLDevice, asked %d time(s) in %.3f ms: %s",
             t1 - t0, count, t2 - t1, devices ? "A DEVICE CAME" : "no device");
    return devices ? 1 : 0;
}

#ifdef ARCXE_GATE_PROBE_DYLIB
__attribute__((constructor)) static void probe_at_load(void)
{
    const char *bundle = getenv("ARCXE_GATE_PROBE");
    char line[1024];

    if (!bundle || !bundle[0])
        return;
    const int r = probe(bundle, 1, line, sizeof(line));
    fprintf(stderr, "gate-probe: %s (%d): %s [%d]\n", getprogname(), getpid(), line, r);
}
#else
int main(int argc, char **argv)
{
    char line[1024];
    int r;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <ArcXeMTLDriver.bundle> [count]\n", argv[0]);
        return 2;
    }
    r = probe(argv[1], argc > 2 ? atoi(argv[2]) : 1, line, sizeof(line));
    printf("gate-probe: %s (%d): %s [%d]\n", getprogname(), getpid(), line, r);
    return r;
}
#endif
