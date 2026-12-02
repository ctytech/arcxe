/* SPDX-License-Identifier: MIT */
/*
 * arcxe-webkit: WebKit's own GPU process on the card. A WKWebView, in a window of this program's own, runs the
 * checks of tests/browser/ (canvas2d.js, webgl.js, webgpu.js: each draws and reads back what it drew) and this
 * program judges what they return. Safari is not touched: the web view's data store is one that is not kept.
 *
 * WebKit draws a page's canvases, WebGL and WebGPU in com.apple.WebKit.GPU, a process with a sandbox of its own
 * (docs/HOW-IT-WORKS.md, "WebKit's GPU process"). Whether that process had a device of the card is in the driver's
 * log ("ArcXeMTL gate: com.apple.WebKit.GPU (<pid>): a device"), which tests/webkit/webkit.sh prints after a run;
 * a check that passes says only that WebKit drew it right, on whatever device it had.
 *
 *   arcxe-webkit [--show] [--seconds n] [--url URL] [<script.js>...]
 *     <script.js>    a check of tests/browser/: an expression whose value, or promised value, is a JSON text
 *     --url URL      load this page (after the checks) and keep it for --seconds: to look at it, with --show
 *     --show         the window on the screen, 800 x 600 at its top left (default: off every screen)
 *     --seconds n    how long to keep the last page before the program ends (default 0)
 *
 * Must run in the session of the user who is logged in (launchctl asuser), as that user.
 * Build: build/build_metal_tests.sh (x86_64, beside arcxe-metal).
 */
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks, g_failed;

static void check(bool ok, NSString *what)
{
    g_checks++;
    if (!ok)
        g_failed++;
    printf("  %s %s\n", ok ? "ok  " : "FAIL", what.UTF8String);
}

/* [r, g, b, a] of a JSON array, or nil */
static NSArray<NSNumber *> *rgba(id value)
{
    return [value isKindOfClass:[NSArray class]] && [value count] == 4 ? value : nil;
}

static bool rgba_is(id value, int r, int g, int b, int a, int tolerance)
{
    NSArray<NSNumber *> *p = rgba(value);
    const int want[4] = { r, g, b, a };

    if (!p)
        return false;
    for (int i = 0; i < 4; i++)
        if (abs(p[i].intValue - want[i]) > tolerance)
            return false;
    return true;
}

static NSString *text_of(id value)
{
    if (!value)
        return @"(none)";
    if ([value isKindOfClass:[NSArray class]])
        return [NSString stringWithFormat:@"[%@]", [value componentsJoinedByString:@" "]];
    return [value description];
}

/* A triangle with a red, a green and a blue corner on a clear colour of (64 128 191) in 64 x 64 pixels covers
 * about half of them: 2,048 and the pixels its edges take or leave. */
static bool covers_half(id covered)
{
    return [covered isKindOfClass:[NSNumber class]] && [covered intValue] > 1900 && [covered intValue] < 2200;
}

static void judge_webgl(NSDictionary *all)
{
    for (NSString *kind in @[ @"webgl", @"webgl2" ]) {
        id r = all[kind];

        if (![r isKindOfClass:[NSDictionary class]]) {
            check(false, [NSString stringWithFormat:@"%@: a context (%@)", kind, text_of(r)]);
            continue;
        }
        printf("  %s: %s, %s, %d extensions\n", kind.UTF8String, [r[@"renderer"] description].UTF8String,
               [r[@"version"] description].UTF8String, [r[@"exts"] intValue]);
        check([r[@"err"] intValue] == 0, [NSString stringWithFormat:@"%@: no error (%@)", kind, r[@"err"]]);
        check(rgba_is(r[@"corner"], 64, 128, 191, 255, 1), [NSString stringWithFormat:@"%@: the clear colour in a corner %@", kind, text_of(r[@"corner"])]);
        check(covers_half(r[@"covered"]), [NSString stringWithFormat:@"%@: the triangle covers about half (%@ of 4096)", kind, r[@"covered"]]);
        NSArray<NSNumber *> *bl = rgba(r[@"bottomleft"]), *br = rgba(r[@"bottomright"]);
        check(bl && bl[0].intValue > 200 && bl[1].intValue < 60 && bl[2].intValue < 60,
              [NSString stringWithFormat:@"%@: red at the bottom left %@", kind, text_of(bl)]);
        check(br && br[1].intValue > 200 && br[0].intValue < 60 && br[2].intValue < 60,
              [NSString stringWithFormat:@"%@: green at the bottom right %@", kind, text_of(br)]);
    }
}

static void judge_webgpu(id r)
{
    if (![r isKindOfClass:[NSDictionary class]]) {
        check(false, [NSString stringWithFormat:@"webgpu: an adapter and a device (%@)", text_of(r)]);
        return;
    }
    printf("  webgpu: vendor \"%s\", architecture \"%s\", device \"%s\", %d features, largest texture %d\n",
           [r[@"vendor"] description].UTF8String, [r[@"architecture"] description].UTF8String,
           [r[@"device"] description].UTF8String, [r[@"features"] intValue], [r[@"maxTex"] intValue]);
    check([r[@"errors"] isKindOfClass:[NSArray class]] && [r[@"errors"] count] == 0,
          [NSString stringWithFormat:@"webgpu: no error %@", text_of(r[@"errors"])]);
    check(rgba_is(r[@"corner"], 64, 128, 191, 255, 1), [NSString stringWithFormat:@"webgpu: the clear colour in a corner %@", text_of(r[@"corner"])]);
    check(covers_half(r[@"covered"]), [NSString stringWithFormat:@"webgpu: the triangle covers about half (%@ of 4096)", r[@"covered"]]);
    check([r[@"computeWrong"] isKindOfClass:[NSNumber class]] && [r[@"computeWrong"] intValue] == 0,
          [NSString stringWithFormat:@"webgpu: a kernel wrote 1,024 values, wrong: %@", r[@"computeWrong"]]);
}

static void judge_canvas(id r)
{
    if (![r isKindOfClass:[NSDictionary class]]) {
        check(false, [NSString stringWithFormat:@"canvas2d: read back (%@)", text_of(r)]);
        return;
    }
    check(rgba_is(r[@"corner"], 0x20, 0x40, 0x80, 255, 1), [NSString stringWithFormat:@"canvas2d: the fill in a corner %@", text_of(r[@"corner"])]);
    check(rgba_is(r[@"centre"], 255, 128, 0, 255, 1), [NSString stringWithFormat:@"canvas2d: the circle at the centre %@", text_of(r[@"centre"])]);
    NSArray<NSNumber *> *l = rgba(r[@"gradLeft"]), *m = rgba(r[@"gradMid"]), *rt = rgba(r[@"gradRight"]);
    check(l && l[0].intValue > 240 && l[2].intValue < 15, [NSString stringWithFormat:@"canvas2d: the gradient's red end %@", text_of(l)]);
    check(rt && rt[2].intValue > 240 && rt[0].intValue < 15, [NSString stringWithFormat:@"canvas2d: the gradient's blue end %@", text_of(rt)]);
    check(m && abs(m[0].intValue - 128) < 12 && abs(m[2].intValue - 128) < 12, [NSString stringWithFormat:@"canvas2d: the gradient's middle %@", text_of(m)]);
}

@interface Runner : NSObject <WKNavigationDelegate>
@property(nonatomic, strong) WKWebView *view;
@property(nonatomic, strong) NSWindow *window;
@property(nonatomic, strong) NSMutableArray<NSString *> *scripts;
@property(nonatomic, copy) NSString *url;
@property(nonatomic) double seconds;
@property(nonatomic) bool loadedBlank, loadingURL;
@end

@implementation Runner

- (void)finish
{
    printf("%d checks, %d failed\n", g_checks, g_failed);
    fflush(stdout);
    exit(g_failed ? 1 : 0);
}

- (void)keepThenFinish
{
    if (self.seconds > 0)
        [self performSelector:@selector(finish) withObject:nil afterDelay:self.seconds];
    else
        [self finish];
}

- (void)next
{
    if (!self.scripts.count) {
        if (self.url) {
            printf("page: %s, kept %.0f s\n", self.url.UTF8String, self.seconds);
            fflush(stdout);
            self.loadingURL = true;
            [self.view loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:self.url]]];
            return;
        }
        [self keepThenFinish];
        return;
    }
    NSString *path = self.scripts.firstObject;
    [self.scripts removeObjectAtIndex:0];
    NSError *error = nil;
    NSString *source = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:&error];
    NSString *name = path.lastPathComponent;

    printf("%s\n", name.UTF8String);
    if (!source) {
        check(false, [NSString stringWithFormat:@"%@ can be read: %@", name, error.localizedDescription]);
        [self next];
        return;
    }
    /* (each script is an expression; its value may be a promise) */
    NSString *body = [NSString stringWithFormat:@"return await (\n%@\n);", source];
    const double t0 = CFAbsoluteTimeGetCurrent();
    [self.view callAsyncJavaScript:body arguments:@{} inFrame:nil inContentWorld:WKContentWorld.pageWorld
                 completionHandler:^(id result, NSError *jsError) {
        const double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000;
        if (jsError) {
            check(false, [NSString stringWithFormat:@"%@ ran (%@)", name,
                          jsError.userInfo[@"WKJavaScriptExceptionMessage"] ?: jsError.localizedDescription]);
        } else {
            id parsed = nil;
            if ([result isKindOfClass:[NSString class]])
                parsed = [NSJSONSerialization JSONObjectWithData:[result dataUsingEncoding:NSUTF8StringEncoding]
                                                         options:NSJSONReadingFragmentsAllowed error:nil];
            printf("  (%.0f ms) %s\n", ms, [[result description] stringByReplacingOccurrencesOfString:@"\n" withString:@""].UTF8String);
            if ([name isEqualToString:@"webgl.js"])
                judge_webgl([parsed isKindOfClass:[NSDictionary class]] ? parsed : @{});
            else if ([name isEqualToString:@"webgpu.js"])
                judge_webgpu(parsed ?: result);
            else if ([name isEqualToString:@"canvas2d.js"])
                judge_canvas(parsed ?: result);
        }
        fflush(stdout);
        [self next];
    }];
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation
{
    if (self.loadingURL) {
        self.loadingURL = false;
        [self keepThenFinish];
        return;
    }
    if (self.loadedBlank)
        return;
    self.loadedBlank = true;
    [self next];
}

- (void)webView:(WKWebView *)webView didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error
{
    check(false, [NSString stringWithFormat:@"the page loads: %@", error.localizedDescription]);
    [self finish];
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView
{
    check(false, @"the page's web content process stayed up");
    [self finish];
}

@end

int main(int argc, char **argv)
{
    @autoreleasepool {
        Runner *runner = [Runner new];
        bool show = false;

        setvbuf(stdout, NULL, _IOLBF, 0);
        runner.scripts = [NSMutableArray array];
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--show"))
                show = true;
            else if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
                runner.seconds = atof(argv[++i]);
            else if (!strcmp(argv[i], "--url") && i + 1 < argc)
                runner.url = @(argv[++i]);
            else if (argv[i][0] != '-')
                [runner.scripts addObject:@(argv[i])];
            else {
                fprintf(stderr, "usage: arcxe-webkit [--show] [--seconds n] [--url URL] [<script.js>...]\n");
                return 2;
            }
        }
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:show ? NSApplicationActivationPolicyRegular : NSApplicationActivationPolicyAccessory];

        WKWebViewConfiguration *config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        const NSRect frame = NSMakeRect(0, 0, 800, 600);
        runner.view = [[WKWebView alloc] initWithFrame:frame configuration:config];
        runner.view.navigationDelegate = runner;
        /* Off every screen unless asked: a borderless window may lie where no display is, and WebKit still runs
         * the page's scripts, canvases and GPU work there. */
        runner.window = [[NSWindow alloc] initWithContentRect:frame
                                                    styleMask:show ? NSWindowStyleMaskTitled : NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered defer:NO];
        runner.window.contentView = runner.view;
        runner.window.title = @"arcxe-webkit";
        if (show) {
            NSRect screen = NSScreen.mainScreen.visibleFrame;
            [runner.window setFrameTopLeftPoint:NSMakePoint(NSMinX(screen), NSMaxY(screen))];
            [NSApp activateIgnoringOtherApps:YES];
        } else {
            [runner.window setFrameOrigin:NSMakePoint(-20000, -20000)];
        }
        [runner.window orderFront:nil];
        /* (an https origin of no server: WebGPU is offered to a secure context only; nothing is fetched from it) */
        [runner.view loadHTMLString:@"<!doctype html><html><head><meta charset=utf-8><title>arcxe-webkit</title></head>"
                                     "<body style='margin:0;background:#fff'></body></html>"
                            baseURL:[NSURL URLWithString:@"https://arcxe-webkit.invalid/"]];
        [NSApp run];
    }
    return 0;
}
