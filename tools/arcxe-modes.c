// SPDX-License-Identifier: MIT
//
// arcxe-modes: what display modes macOS has for each display, and setting one, from a shell. For testing mode
// setting through the framebuffer without System Settings: it asks WindowServer, as System Settings does, so a
// mode set here goes WindowServer -> IOFramebuffer -> ArcXeFB -> ArcXe.
//
//   arcxe-modes                      list the displays and their modes (the current one marked)
//   arcxe-modes set <w> <h> [<hz>]   set the first display's mode of that size (and refresh rate), for this
//                                    login session only
//   arcxe-modes id <mode id> [hidpi] set the mode with that IOKit display mode number (as listed); with "hidpi" the
//                                    one of that number that is drawn at twice its size in points
//   arcxe-modes -d <n> ...           the n-th display instead of the first (from 0)
//
// Build (on any Mac, for the Intel machine):
//   clang -arch x86_64 -mmacosx-version-min=15.0 -O1 -Wall tools/arcxe-modes.c -framework CoreGraphics \
//         -framework CoreFoundation -o out/tools/arcxe-modes
// It must run as the user who is logged in at the screen (WindowServer answers nobody else).
#include <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

static CFArrayRef copy_modes(CGDirectDisplayID d)
{
    const void *keys[1] = { kCGDisplayShowDuplicateLowResolutionModes };
    const void *values[1] = { kCFBooleanTrue };
    CFDictionaryRef opts = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, opts);

    CFRelease(opts);
    return modes;
}

static void list(CGDirectDisplayID d, unsigned n)
{
    CGDisplayModeRef now = CGDisplayCopyDisplayMode(d);
    CFArrayRef modes = copy_modes(d);
    const CFIndex count = modes ? CFArrayGetCount(modes) : 0;
    const CGSize mm = CGDisplayScreenSize(d);

    printf("display %u: id %#x, vendor %#x model %#x serial %#x, %s%s%.0f x %.0f mm, %zu x %zu now, %ld modes\n", n, d,
           CGDisplayVendorNumber(d), CGDisplayModelNumber(d), CGDisplaySerialNumber(d), CGDisplayIsMain(d) ? "main, " : "",
           CGDisplayIsBuiltin(d) ? "built in, " : "", mm.width, mm.height, CGDisplayPixelsWide(d), CGDisplayPixelsHigh(d),
           (long)count);
    for (CFIndex i = 0; i < count; i++) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        const int current = now && CGDisplayModeGetIODisplayModeID(m) == CGDisplayModeGetIODisplayModeID(now) &&
                            CGDisplayModeGetPixelWidth(m) == CGDisplayModeGetPixelWidth(now) &&
                            CGDisplayModeGetWidth(m) == CGDisplayModeGetWidth(now);

        printf("  %c mode id %#7x: %4zu x %4zu points, %4zu x %4zu pixels, %7.3f Hz, flags %#x%s\n", current ? '*' : ' ',
               CGDisplayModeGetIODisplayModeID(m), CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m),
               CGDisplayModeGetPixelWidth(m), CGDisplayModeGetPixelHeight(m), CGDisplayModeGetRefreshRate(m),
               CGDisplayModeGetIOFlags(m), CGDisplayModeIsUsableForDesktopGUI(m) ? "" : " (not for the desktop)");
    }
    if (modes) CFRelease(modes);
    if (now) CGDisplayModeRelease(now);
}

static int set_mode(CGDirectDisplayID d, CGDisplayModeRef m)
{
    CGDisplayConfigRef cfg = NULL;
    CGError err = CGBeginDisplayConfiguration(&cfg);

    if (err == kCGErrorSuccess) err = CGConfigureDisplayWithDisplayMode(cfg, d, m, NULL);
    if (err == kCGErrorSuccess) err = CGCompleteDisplayConfiguration(cfg, kCGConfigureForSession);
    else if (cfg) CGCancelDisplayConfiguration(cfg);
    printf("set mode id %#x (%zu x %zu, %.3f Hz): %s (%d)\n", CGDisplayModeGetIODisplayModeID(m), CGDisplayModeGetPixelWidth(m),
           CGDisplayModeGetPixelHeight(m), CGDisplayModeGetRefreshRate(m), err == kCGErrorSuccess ? "done" : "FAILED", err);
    return err == kCGErrorSuccess ? 0 : 1;
}

int main(int argc, char **argv)
{
    CGDirectDisplayID displays[16];
    uint32_t count = 0;
    unsigned which = 0;
    int a = 1;

    if (CGGetOnlineDisplayList(16, displays, &count) != kCGErrorSuccess || !count) {
        fprintf(stderr, "no display list from WindowServer (run this as the user logged in at the screen)\n");
        return 2;
    }
    if (a + 1 < argc && !strcmp(argv[a], "-d")) {
        which = (unsigned)strtoul(argv[a + 1], NULL, 0);
        a += 2;
    }
    if (a >= argc) {
        for (uint32_t i = 0; i < count; i++) list(displays[i], i);
        return 0;
    }
    if (which >= count) {
        fprintf(stderr, "there are %u displays\n", count);
        return 2;
    }
    const CGDirectDisplayID d = displays[which];
    CFArrayRef modes = copy_modes(d);
    const CFIndex n = modes ? CFArrayGetCount(modes) : 0;
    CGDisplayModeRef pick = NULL;

    if (!strcmp(argv[a], "id") && a + 1 < argc) {
        // (a number from 0x80000000 on is a scaled mode macOS installed; "hidpi": the mode of that number that is
        // drawn at twice its size in points, where macOS has one)
        const uint32_t id = (uint32_t)strtoul(argv[a + 1], NULL, 0);
        const int hidpi = a + 2 < argc && !strcmp(argv[a + 2], "hidpi");

        for (CFIndex i = 0; i < n && !pick; i++) {
            CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);

            if ((uint32_t)CGDisplayModeGetIODisplayModeID(m) == id &&
                (CGDisplayModeGetPixelWidth(m) != CGDisplayModeGetWidth(m)) == (hidpi != 0)) pick = m;
        }
    } else if (!strcmp(argv[a], "set") && a + 2 < argc) {
        const size_t w = strtoul(argv[a + 1], NULL, 0), h = strtoul(argv[a + 2], NULL, 0);
        const double hz = a + 3 < argc ? strtod(argv[a + 3], NULL) : 0;

        // of that size in pixels, not scaled; with a rate, the nearest to it (within 1 Hz); without, the first
        for (CFIndex i = 0; i < n; i++) {
            CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);

            if (CGDisplayModeGetPixelWidth(m) != w || CGDisplayModeGetPixelHeight(m) != h || CGDisplayModeGetWidth(m) != w)
                continue;
            if (hz == 0) { pick = m; break; }
            if (fabs(CGDisplayModeGetRefreshRate(m) - hz) < 1.0 &&
                (!pick || fabs(CGDisplayModeGetRefreshRate(m) - hz) < fabs(CGDisplayModeGetRefreshRate(pick) - hz)))
                pick = m;
        }
    } else {
        fprintf(stderr, "usage: arcxe-modes [-d <display>] [set <w> <h> [<hz>] | id <mode id>]\n");
        return 2;
    }
    if (!pick) {
        fprintf(stderr, "display %u has no such mode\n", which);
        return 1;
    }
    const int r = set_mode(d, pick);
    if (modes) CFRelease(modes);
    return r;
}
