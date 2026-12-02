/*
 * arcxe-displays: how WindowServer has arranged the online displays (main, bounds, mirror sets), and, asked to,
 * takes one display out of its mirror set. Run as the logged-in user (over SSH works: it only talks to WindowServer).
 *
 *   arcxe-displays                 list
 *   arcxe-displays unmirror <n>    display n (as listed) no longer mirrors anything: an extended desktop
 *   arcxe-displays main <n>        display n becomes the main display (all moved alike: the order is kept)
 *
 * Build: clang -O2 -o arcxe-displays tools/arcxe-displays.c -framework CoreGraphics
 */
#include <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    CGDirectDisplayID ids[16];
    uint32_t n = 0, i;

    if (CGGetOnlineDisplayList(16, ids, &n) != kCGErrorSuccess) {
        fprintf(stderr, "arcxe-displays: no display list\n");
        return 1;
    }
    if (argc == 3 && !strcmp(argv[1], "unmirror")) {
        const uint32_t k = (uint32_t)atoi(argv[2]);
        CGDisplayConfigRef cfg;

        if (k >= n) {
            fprintf(stderr, "arcxe-displays: no display %u\n", k);
            return 1;
        }
        if (CGBeginDisplayConfiguration(&cfg) != kCGErrorSuccess)
            return 1;
        CGConfigureDisplayMirrorOfDisplay(cfg, ids[k], kCGNullDirectDisplay);
        if (CGCompleteDisplayConfiguration(cfg, kCGConfigurePermanently) != kCGErrorSuccess) {
            fprintf(stderr, "arcxe-displays: the configuration was not taken\n");
            return 1;
        }
        printf("display %u (id %#x) mirrors nothing now\n", k, ids[k]);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "main")) {
        /* display k becomes the main one: every display moved by the same amount, so that k is at 0,0 and the
         * arrangement is otherwise as it was */
        const uint32_t k = (uint32_t)atoi(argv[2]);
        CGDisplayConfigRef cfg;
        CGRect m;

        if (k >= n) {
            fprintf(stderr, "arcxe-displays: no display %u\n", k);
            return 1;
        }
        m = CGDisplayBounds(ids[k]);
        if (CGBeginDisplayConfiguration(&cfg) != kCGErrorSuccess)
            return 1;
        for (i = 0; i < n; i++) {
            const CGRect b = CGDisplayBounds(ids[i]);

            if (CGDisplayIsInMirrorSet(ids[i]) && CGDisplayMirrorsDisplay(ids[i]))
                continue;
            CGConfigureDisplayOrigin(cfg, ids[i], (int32_t)(b.origin.x - m.origin.x), (int32_t)(b.origin.y - m.origin.y));
        }
        if (CGCompleteDisplayConfiguration(cfg, kCGConfigurePermanently) != kCGErrorSuccess) {
            fprintf(stderr, "arcxe-displays: the configuration was not taken\n");
            return 1;
        }
        printf("display %u (id %#x) is the main display now\n", k, ids[k]);
        return 0;
    }
    for (i = 0; i < n; i++) {
        const CGRect b = CGDisplayBounds(ids[i]);

        printf("display %u: id %#x vendor %#x model %#x%s%s, bounds %.0f,%.0f %.0fx%.0f, %zux%zu px, mirror set: %s, "
               "mirrors %#x, primary of its set %#x, active %d, asleep %d\n", i, ids[i], CGDisplayVendorNumber(ids[i]),
               CGDisplayModelNumber(ids[i]), CGDisplayIsMain(ids[i]) ? ", main" : "",
               CGDisplayIsBuiltin(ids[i]) ? ", built in" : "", b.origin.x, b.origin.y, b.size.width, b.size.height,
               CGDisplayPixelsWide(ids[i]), CGDisplayPixelsHigh(ids[i]), CGDisplayIsInMirrorSet(ids[i]) ? "yes" : "no",
               CGDisplayMirrorsDisplay(ids[i]), CGDisplayPrimaryDisplay(ids[i]), CGDisplayIsActive(ids[i]),
               CGDisplayIsAsleep(ids[i]));
    }
    return 0;
}
