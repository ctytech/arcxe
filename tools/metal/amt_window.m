/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal --window: a window of the test program's own with Metal content drawn by the device, on a screen.
 * This is the only part of the program that shows anything, and it must be started inside a login session (it
 * needs WindowServer). It closes itself after --seconds.
 *
 *   --view layer     (default) a view on a CAMetalLayer; the program takes each drawable, draws and presents
 *   --view mtkview   an MTKView that calls the program for each frame
 *   --view skview    a SpriteKit view with a scene (SpriteKit takes the device Metal gives by default)
 *   --view scnview   a SceneKit view with a scene, on the device
 *
 * What is drawn (layer, mtkview), so that a person sees at a glance that it is right: a dark blue ground, an orange
 * triangle that turns two degrees a frame, and along the top a line of text with the device's name, the number of
 * the frame and the size. Triangle and text are drawn by the device (the text is rendered by Core Text into a
 * texture that a fragment function reads).
 *
 * The evidence does not depend on someone looking, and needs no picture of the screen:
 *   - each frame, when its command buffer has completed (the frame is presented then), the program reads the
 *     drawable's IOSurface, which is what WindowServer is handed, and checks it by pixel: the text's bitmap along
 *     the top, the triangle where its three corners put it, the ground elsewhere;
 *   - each drawable's presented handler, and the time it reports;
 *   - for skview and scnview, where the framework holds the drawables: with the card's driver, its own record of
 *     every frame it wrote into a drawable's surface (ARCXE_METAL_PRESENT_LOG), read back here: how many, how
 *     they changed, and who presented them.
 * --capture <file> adds a picture of the program's own window, only if the process already may record the
 * screen (CGPreflightScreenCaptureAccess, which asks nobody); it never asks for that permission.
 *
 * --script <step,...> does things to the window while it draws (layer and mtkview): resize, move, cover (a second
 * window of the program's own in front of it for two seconds), minimize (for two seconds).
 */
#import "amt.h"
#import "amt_window.h"

#import <AppKit/AppKit.h>
#import <CoreText/CoreText.h>
#import <IOSurface/IOSurface.h>
#import <MetalKit/MetalKit.h>
#import <QuartzCore/QuartzCore.h>
#import <SceneKit/SceneKit.h>
#import <SpriteKit/SpriteKit.h>

#include <dlfcn.h>
#include <stdatomic.h>

enum { BAND = 40, TEXT_W = 512 };       /* the line of text: its height, and the most of its width, in pixels */

static NSString *const g_window_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct WOut { float4 pos [[position]]; };\n"
     "vertex WOut win_vs(uint vid [[vertex_id]], constant float4 *v [[buffer(0)]])\n"
     "{\n"
     "    WOut o;\n"
     "    o.pos = float4(v[vid].xy, 0.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "fragment float4 win_fill(WOut in [[stage_in]], constant float4 &tint [[buffer(0)]])\n"
     "{\n"
     "    return tint;\n"
     "}\n"
     "fragment float4 win_text(WOut in [[stage_in]], texture2d<float> tex [[texture(0)]])\n"
     "{\n"
     "    return tex.read(uint2(in.pos.xy));\n"
     "}\n";

/* A frame of the scene: what was drawn, kept until its surface has been checked. */
@interface AMTFrame : NSObject {
@public
    unsigned _index, _w, _h, _tw;
    float _clear[4], _tint[4];
    float _corners[3][2];               /* the triangle, in pixels */
    NSData *_text;                      /* the line of text: _tw x BAND pixels, BGRA */
}
@end
@implementation AMTFrame
@end

@interface AMTScene : NSObject {
@public
    struct amt *_t;
    id<MTLRenderPipelineState> _fill, _textPipe;
    id<MTLTexture> _textTex;
    NSString *_name;
    bool _readable;                     /* the surfaces can be read by the CPU (not a framebuffer-only one of Apple's GPUs) */
    _Atomic unsigned _drawn, _checked, _wrong, _unreadable, _presented, _timed, _failed, _busy;
    _Atomic unsigned long _worst;
    NSMutableArray<NSNumber *> *_times; /* presentedTime of each drawable that reported one */
    NSMutableSet<NSNumber *> *_surfaces;
    NSData *_keep;                      /* the surface's pixels below the text, of frame 30: for the record */
    unsigned _keepW, _keepH;
    /* whether someone else has the surface once it is presented: looked at when the next frame is done */
    IOSurfaceRef _last;                 /* the surface presented one frame ago */
    _Atomic unsigned _looked, _inUse;
    _Atomic unsigned _handlerInPresent; /* presented handlers that were called before the command buffer's completed handler */
    _Atomic unsigned long _lateMicros;  /* the sum, over the others, of how long after it they were called */
}
@end

static void scene_pixel(const float c[4], uint8_t out[4])
{
    out[0] = (uint8_t)lrintf(c[2] * 255.0f);
    out[1] = (uint8_t)lrintf(c[1] * 255.0f);
    out[2] = (uint8_t)lrintf(c[0] * 255.0f);
    out[3] = (uint8_t)lrintf(c[3] * 255.0f);
}

@implementation AMTScene
- (instancetype)initWith:(struct amt *)t format:(MTLPixelFormat)format
{
    if (!(self = [super init]))
        return nil;
    _t = t;
    _name = t->dev.name;
    _times = [NSMutableArray new];
    _surfaces = [NSMutableSet new];
    id<MTLLibrary> lib = amt_library(t, g_window_source, "window");
    _fill = amt_pipeline(t, lib, @"win_vs", @"win_fill", format, nil, "window");
    _textPipe = amt_pipeline(t, lib, @"win_vs", @"win_text", format, nil, "window");
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:TEXT_W height:BAND mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    _textTex = [t->dev newTextureWithDescriptor:td];
    return _fill && _textPipe && _textTex ? self : nil;
}

/* The line of text for a frame, rendered by Core Text: TEXT_W x BAND pixels, BGRA, opaque. */
- (NSData *)textFor:(unsigned)index width:(unsigned)w height:(unsigned)h
{
    NSMutableData *px = [NSMutableData dataWithLength:TEXT_W * BAND * 4];
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(px.mutableBytes, TEXT_W, BAND, 8, TEXT_W * 4, space,
                                             kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    NSString *line = [NSString stringWithFormat:@"%@   frame %04u   %u x %u", _name, index, w, h];
    CTFontRef font = CTFontCreateWithName(CFSTR("Menlo-Bold"), 15, NULL);
    NSDictionary *attrs = @{ (id)kCTFontAttributeName: (__bridge id)font,
                             (id)kCTForegroundColorAttributeName: (__bridge id)CGColorGetConstantColor(kCGColorWhite) };
    NSAttributedString *as = [[NSAttributedString alloc] initWithString:line attributes:attrs];
    CTLineRef ct = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)as);

    CGContextSetRGBFillColor(ctx, 0.10, 0.10, 0.10, 1.0);
    CGContextFillRect(ctx, CGRectMake(0, 0, TEXT_W, BAND));
    CGContextSetTextPosition(ctx, 8, 13);
    CTLineDraw(ct, ctx);
    CFRelease(ct);
    CFRelease(font);
    CGContextRelease(ctx);
    CGColorSpaceRelease(space);
    return px;
}

/* Frame `index` into `target` (w x h pixels), in a pass that clears; nil if it could not be encoded. */
- (AMTFrame *)encode:(unsigned)index into:(id<MTLTexture>)target pass:(MTLRenderPassDescriptor *)pass commandBuffer:(id<MTLCommandBuffer>)cb
{
    AMTFrame *f = [AMTFrame new];
    const unsigned w = (unsigned)target.width, h = (unsigned)target.height;
    const double cx = w / 2.0, cy = BAND + (h > BAND ? (h - BAND) / 2.0 : 0), r = 0.42 * MIN((double)w, h > BAND ? (double)(h - BAND) : 1.0);
    float tri[3][4], quad[4][4];

    f->_index = index;
    f->_w = w;
    f->_h = h;
    f->_tw = MIN(w, (unsigned)TEXT_W);
    f->_clear[0] = 0.05f, f->_clear[1] = 0.10f, f->_clear[2] = 0.30f, f->_clear[3] = 1.0f;
    f->_tint[0] = 1.0f, f->_tint[1] = 0.55f - 0.25f * ((index / 30) % 2), f->_tint[2] = 0.05f, f->_tint[3] = 1.0f;
    for (int i = 0; i < 3; i++) {
        const double a = (index * 2.0 + i * 120.0) * M_PI / 180.0;

        tri[i][0] = (float)((cx + r * sin(a)) / w * 2.0 - 1.0);
        tri[i][1] = (float)(1.0 - (cy - r * cos(a)) / h * 2.0);
        tri[i][2] = tri[i][3] = 0;
        /* (the corners as the device is given them, back in pixels: what the check goes by) */
        f->_corners[i][0] = (float)((tri[i][0] * 0.5 + 0.5) * w);
        f->_corners[i][1] = (float)((0.5 - tri[i][1] * 0.5) * h);
    }
    f->_text = [self textFor:index width:w height:h];
    [_textTex replaceRegion:MTLRegionMake2D(0, 0, TEXT_W, BAND) mipmapLevel:0 withBytes:f->_text.bytes bytesPerRow:TEXT_W * 4];
    const float x1 = (float)(f->_tw / (double)w * 2.0 - 1.0), y1 = (float)(1.0 - MIN(h, (unsigned)BAND) / (double)h * 2.0);
    const float corners[4][2] = { { -1, 1 }, { x1, 1 }, { -1, y1 }, { x1, y1 } };
    for (int i = 0; i < 4; i++)
        quad[i][0] = corners[i][0], quad[i][1] = corners[i][1], quad[i][2] = quad[i][3] = 0;

    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(f->_clear[0], f->_clear[1], f->_clear[2], f->_clear[3]);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    if (!enc)
        return nil;
    [enc setRenderPipelineState:_fill];
    [enc setVertexBytes:tri length:sizeof(tri) atIndex:0];
    [enc setFragmentBytes:f->_tint length:sizeof(f->_tint) atIndex:0];
    /* (the triangle is kept out of the line of text) */
    if (h > BAND) {
        [enc setScissorRect:(MTLScissorRect){ 0, BAND, w, h - BAND }];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc setScissorRect:(MTLScissorRect){ 0, 0, w, h }];
    }
    [enc setRenderPipelineState:_textPipe];
    [enc setVertexBytes:quad length:sizeof(quad) atIndex:0];
    [enc setFragmentTexture:_textTex atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];
    return f;
}

/* How many pixels of the surface are not what the frame must be (pixels within half a pixel of the triangle's
 * edges may be triangle or ground); (size_t)-1 if the surface cannot be read as BGRA. */
- (size_t)wrongIn:(IOSurfaceRef)surface frame:(AMTFrame *)f
{
    const unsigned w = f->_w, h = f->_h;
    uint8_t clear[4], tint[4];
    size_t wrong = 0;
    double px[3], py[3], ex[3], ey[3], len[3];

    if (!surface || IOSurfaceGetWidth(surface) != w || IOSurfaceGetHeight(surface) != h || IOSurfaceGetBytesPerElement(surface) != 4 ||
        IOSurfaceGetPixelFormat(surface) != 'BGRA' || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess)
        return (size_t)-1;
    const uint8_t *base = IOSurfaceGetBaseAddress(surface), *text = f->_text.bytes;
    const size_t row = IOSurfaceGetBytesPerRow(surface);

    scene_pixel(f->_clear, clear);
    scene_pixel(f->_tint, tint);
    for (int i = 0; i < 3; i++) {
        const int j = (i + 1) % 3;

        px[i] = f->_corners[i][0], py[i] = f->_corners[i][1];
        ex[i] = f->_corners[j][0] - px[i], ey[i] = f->_corners[j][1] - py[i];
        len[i] = sqrt(ex[i] * ex[i] + ey[i] * ey[i]);
    }
    for (unsigned y = 0; y < h; y++) {
        const uint8_t *p = base + y * row;

        for (unsigned x = 0; x < w; x++, p += 4) {
            const uint8_t *want = clear;
            bool either = false;

            if (y < BAND) {
                if (x < f->_tw)
                    want = text + 4 * (y * TEXT_W + x);
            } else {
                double d[3], edge;

                for (int i = 0; i < 3; i++)
                    d[i] = ((x + 0.5 - px[i]) * ey[i] - (y + 0.5 - py[i]) * ex[i]) / len[i];
                edge = MIN(fabs(d[0]), MIN(fabs(d[1]), fabs(d[2])));
                if ((d[0] >= 0 && d[1] >= 0 && d[2] >= 0) || (d[0] <= 0 && d[1] <= 0 && d[2] <= 0))
                    want = tint;
                either = edge < 0.5;
            }
            if (either)
                wrong += amt_diff_u8(p, clear, 4, 1, NULL) && amt_diff_u8(p, tint, 4, 1, NULL);
            else
                wrong += amt_diff_u8(p, want, 4, 1, NULL) != 0;
        }
    }
    if (f->_index == 30 && h > BAND) {
        NSMutableData *keep = [NSMutableData dataWithLength:(size_t)w * (h - BAND) * 4];

        for (unsigned y = BAND; y < h; y++)
            memcpy((uint8_t *)keep.mutableBytes + (size_t)(y - BAND) * w * 4, base + y * row, (size_t)w * 4);
        @synchronized(self) {
            _keep = keep;
            _keepW = w;
            _keepH = h - BAND;
        }
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    return wrong;
}

/* A frame through a drawable: encoded, presented by the command buffer, and checked when it has completed. */
- (bool)frame:(unsigned)index drawable:(id<CAMetalDrawable>)drawable pass:(MTLRenderPassDescriptor *)pass
{
    id<MTLCommandBuffer> cb = [_t->queue commandBuffer];
    AMTFrame *f = [self encode:index into:drawable.texture pass:pass commandBuffer:cb];

    if (!f) {
        atomic_fetch_add(&_failed, 1);
        return false;
    }
    atomic_fetch_add(&_busy, 1);
    __block _Atomic double done_at = 0;
    [drawable addPresentedHandler:^(id<MTLDrawable> d) {
        const CFTimeInterval at = d.presentedTime, now = CACurrentMediaTime(), done = atomic_load(&done_at);

        /* (a drawable that no display takes is told so inside present, before the completed handler; one that is
         * shown is told afterwards) */
        if (done == 0)
            atomic_fetch_add(&self->_handlerInPresent, 1);
        else
            atomic_fetch_add(&self->_lateMicros, (unsigned long)((now - done) * 1e6));
        atomic_fetch_add(&self->_presented, 1);
        if (at > 0) {
            atomic_fetch_add(&self->_timed, 1);
            @synchronized(self) {
                [self->_times addObject:@(at)];
            }
        }
    }];
    [cb presentDrawable:drawable];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
        atomic_store(&done_at, CACurrentMediaTime());
        if (b.status != MTLCommandBufferStatusCompleted) {
            atomic_fetch_add(&self->_failed, 1);
        } else {
            IOSurfaceRef surface = drawable.texture.iosurface;
            const size_t wrong = [self wrongIn:surface frame:f];

            if (wrong == (size_t)-1) {
                atomic_fetch_add(&self->_unreadable, 1);
            } else {
                atomic_fetch_add(&self->_checked, 1);
                if (wrong) {
                    atomic_fetch_add(&self->_wrong, 1);
                    if (wrong > atomic_load(&self->_worst))
                        atomic_store(&self->_worst, wrong);
                }
            }
            if (surface) {
                @synchronized(self) {
                    [self->_surfaces addObject:@(IOSurfaceGetID(surface))];
                    /* the frame before this one was presented a frame ago: has someone else taken its surface? */
                    if (self->_last) {
                        atomic_fetch_add(&self->_looked, 1);
                        if (IOSurfaceIsInUse(self->_last))
                            atomic_fetch_add(&self->_inUse, 1);
                        CFRelease(self->_last);
                    }
                    self->_last = (IOSurfaceRef)CFRetain(surface);
                }
            }
        }
        atomic_fetch_sub(&self->_busy, 1);
    }];
    [cb commit];
    atomic_fetch_add(&_drawn, 1);
    return true;
}
@end

/* The window's scene without a window: so many frames through a layer that is in no window, each surface checked
 * as the window's are (part "layer", test "scene"). The drawing and the check are then known to be right before
 * anything is put on a screen. */
bool amt_window_scene_unseen(struct amt *t, unsigned frames, unsigned w, unsigned h, bool record)
{
    CAMetalLayer *layer = [CAMetalLayer layer];
    AMTScene *scene = [[AMTScene alloc] initWith:t format:MTLPixelFormatBGRA8Unorm];

    NEED(scene != nil, "scene: the scene's pipeline states and its texture for the text");
    layer.device = t->dev;
    layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    layer.framebufferOnly = NO;
    layer.drawableSize = CGSizeMake(w, h);
    for (unsigned k = 0; k < frames; k++) {
        @autoreleasepool {
            id<CAMetalDrawable> d = [layer nextDrawable];

            NEED(d != nil, "scene: a drawable for frame %u", k);
            [scene frame:k drawable:d pass:[MTLRenderPassDescriptor renderPassDescriptor]];
            for (int n = 0; atomic_load(&scene->_busy) && n < 5000; n++)
                usleep(1000);
        }
    }
    const unsigned drawn = atomic_load(&scene->_drawn), checked = atomic_load(&scene->_checked), wrong = atomic_load(&scene->_wrong);
    CHECK(drawn == frames && checked == frames && !atomic_load(&scene->_failed), "scene: %u frames of the window's scene, %u x %u, through a "
          "layer that is in no window: each command buffer completed and each surface was read back (%u drawn, %u read)", frames, w, h,
          drawn, checked);
    CHECK(!wrong, "scene: every surface held its frame: the text's bitmap along the top, the triangle where its corners put it, the ground "
          "elsewhere (%u of %u wrong, the worst by %lu pixels)", wrong, checked, atomic_load(&scene->_worst));
    CHECK(atomic_load(&scene->_presented) == frames, "scene: every drawable's presented handler was called (%u of %u)",
          atomic_load(&scene->_presented), frames);
    if (record) {
        @synchronized(scene) {
            if (scene->_keep)
                amt_record("layer.scene.frame30.below_the_text", 'U', 1, scene->_keep.bytes, scene->_keep.length);
        }
    }
    return true;
}

/* --- the views ------------------------------------------------------------------------------------------------- */

@interface AMTLayerView : NSView
@end
@implementation AMTLayerView
- (CALayer *)makeBackingLayer { return [CAMetalLayer layer]; }
- (BOOL)wantsUpdateLayer { return YES; }
- (void)axmFit
{
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    const CGFloat scale = self.window ? self.window.backingScaleFactor : 1;
    const CGSize size = CGSizeMake(floor(self.bounds.size.width * scale), floor(self.bounds.size.height * scale));

    if (size.width >= 1 && size.height >= 1 && !CGSizeEqualToSize(layer.drawableSize, size)) {
        layer.contentsScale = scale;
        layer.drawableSize = size;
    }
}
- (void)setFrameSize:(NSSize)size { [super setFrameSize:size]; [self axmFit]; }
- (void)viewDidMoveToWindow { [super viewDidMoveToWindow]; [self axmFit]; }
- (void)viewDidChangeBackingProperties { [super viewDidChangeBackingProperties]; [self axmFit]; }
@end

@interface AMTKitDelegate : NSObject <MTKViewDelegate> {
@public
    AMTScene *_scene;
    unsigned _index;
}
@end
@implementation AMTKitDelegate
- (void)mtkView:(MTKView *)view drawableSizeWillChange:(CGSize)size { }
- (void)drawInMTKView:(MTKView *)view
{
    /* (one frame at a time: the next is not begun before the last was checked) */
    if (atomic_load(&_scene->_busy))
        return;
    id<CAMetalDrawable> drawable = view.currentDrawable;
    MTLRenderPassDescriptor *pass = view.currentRenderPassDescriptor;

    if (drawable && pass)
        [_scene frame:_index++ drawable:drawable pass:pass];
}
@end

/* --- the run --------------------------------------------------------------------------------------------------- */

static bool g_closed;       /* whoever sits at the screen closed the window: the run ends early */

static void pump(double seconds)
{
    const CFTimeInterval until = CACurrentMediaTime() + seconds;

    if (g_closed)
        return;

    do {
        @autoreleasepool {
            NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:0.004]
                                               inMode:NSDefaultRunLoopMode dequeue:YES];
            if (e)
                [NSApp sendEvent:e];
        }
    } while (CACurrentMediaTime() < until && !g_closed);
}

static void capture(NSWindow *window, const char *path)
{
    /* (asks nobody: only whether this process already may) */
    if (!CGPreflightScreenCaptureAccess()) {
        printf("  capture: none. This process has no permission to record the screen, and none is asked for.\n");
        return;
    }
    CGImageRef (*list_image)(CGRect, uint32_t, uint32_t, uint32_t) = dlsym(RTLD_DEFAULT, "CGWindowListCreateImage");
    CGImageRef image = list_image ? list_image(CGRectNull, 1u << 3 /* including the window */, (uint32_t)window.windowNumber,
                                               1u << 0 /* bounds ignore framing */) : NULL;

    if (!image) {
        printf("  capture: the system gave no picture of the window\n");
        return;
    }
    NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:image];
    NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    const bool wrote = [png writeToFile:@(path) atomically:YES];

    printf("  capture: the program's own window, %zu x %zu pixels, %s %s\n", CGImageGetWidth(image), CGImageGetHeight(image),
           wrote ? "written to" : "could not be written to", path);
    CGImageRelease(image);
}

/* What the card's driver wrote of the surfaces it presented (ARCXE_METAL_PRESENT_LOG): how many, how many
 * different pictures, and the middle pixels seen. */
static void present_log(const char *path, unsigned *lines, unsigned *pictures, unsigned *shared, unsigned *by_cb,
                        NSMutableSet<NSString *> *middles)
{
    NSString *text = [NSString stringWithContentsOfFile:@(path) encoding:NSUTF8StringEncoding error:NULL];
    NSMutableSet<NSString *> *sums = [NSMutableSet set];

    *lines = *pictures = *shared = *by_cb = 0;
    for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *w = [line componentsSeparatedByString:@" "];

        /* frame <n> time <t> surface <id> <w> x <h> shared <0|1> sum <hex> middle <hex> corner <hex> presented <0|1> */
        if (w.count < 19 || ![w[0] isEqual:@"frame"] || ![w[9] isEqual:@"shared"] || ![w[11] isEqual:@"sum"] || ![w[13] isEqual:@"middle"])
            continue;
        (*lines)++;
        *by_cb += [w[18] isEqual:@"1"];
        *shared += [w[10] isEqual:@"1"];
        [sums addObject:w[12]];
        [middles addObject:w[14]];
    }
    *pictures = (unsigned)sums.count;
}

bool amt_window(struct amt *t, const struct amt_window_options *o)
{
    const bool layer_mode = !strcmp(o->view, "layer"), kit_mode = !strcmp(o->view, "mtkview");
    const bool sk_mode = !strcmp(o->view, "skview"), scn_mode = !strcmp(o->view, "scnview");
    const double seconds = o->seconds > 0 ? o->seconds : 20;
    char log_path[128] = "";

    NEED(layer_mode || kit_mode || sk_mode || scn_mode, "--view is layer, mtkview, skview or scnview");
    if ((sk_mode || scn_mode) && !t->ref) {
        snprintf(log_path, sizeof(log_path), "/tmp/arcxe-metal-present.%d.log", getpid());
        unlink(log_path);
        setenv("ARCXE_METAL_PRESENT_LOG", log_path, 1);
    }
    [NSApplication sharedApplication];
    /* no Dock icon, no menu bar of its own; the window is put in front without the program becoming the active one */
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    NSScreen *screen = NSScreen.mainScreen;
    NEED(screen != nil, "window: a screen (the program must run inside a login session)");
    const NSRect visible = screen.visibleFrame;
    const CGFloat w = o->w ? o->w : 640, h = o->h ? o->h : 480;
    const NSRect frame = NSMakeRect(NSMinX(visible) + 80, NSMaxY(visible) - h - 100, w, h);
    NSWindow *window = [[NSWindow alloc] initWithContentRect:frame
                                                   styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable |
                                                             NSWindowStyleMaskMiniaturizable
                                                     backing:NSBackingStoreBuffered defer:NO];
    window.title = [NSString stringWithFormat:@"arcxe-metal --window (%s): %@", o->view, t->dev.name];
    window.releasedWhenClosed = NO;

    AMTScene *scene = nil;
    AMTKitDelegate *delegate = nil;
    NSView *view = nil;
    if (layer_mode) {
        AMTLayerView *v = [[AMTLayerView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
        v.wantsLayer = YES;
        CAMetalLayer *layer = (CAMetalLayer *)v.layer;
        layer.device = t->dev;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = o->fbonly;
        view = v;
    } else if (kit_mode) {
        MTKView *v = [[MTKView alloc] initWithFrame:NSMakeRect(0, 0, w, h) device:t->dev];
        v.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
        v.framebufferOnly = o->fbonly;
        v.preferredFramesPerSecond = 60;
        view = v;
    } else if (sk_mode) {
        SKView *v = [[SKView alloc] initWithFrame:NSMakeRect(0, 0, w, h)];
        SKScene *s = [SKScene sceneWithSize:CGSizeMake(w, h)];
        SKSpriteNode *middle = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:1 green:0.5 blue:0 alpha:1] size:CGSizeMake(200, 200)];
        SKSpriteNode *turning = [SKSpriteNode spriteNodeWithColor:[NSColor colorWithSRGBRed:0.2 green:0.8 blue:0.3 alpha:1] size:CGSizeMake(260, 24)];
        SKLabelNode *label = [SKLabelNode labelNodeWithText:[NSString stringWithFormat:@"SpriteKit on %@", t->dev.name]];

        s.backgroundColor = [NSColor colorWithSRGBRed:0.05 green:0.10 blue:0.30 alpha:1];
        middle.position = CGPointMake(w / 2, h / 2);
        turning.position = CGPointMake(w / 2, h / 2 - 150);
        [turning runAction:[SKAction repeatActionForever:[SKAction rotateByAngle:M_PI duration:2]]];
        label.fontName = @"Menlo-Bold";
        label.fontSize = 15;
        label.position = CGPointMake(w / 2, h - 30);
        [s addChild:middle];
        [s addChild:turning];
        [s addChild:label];
        v.preferredFramesPerSecond = 60;
        [v presentScene:s];
        view = v;
    } else {
        SCNView *v = [[SCNView alloc] initWithFrame:NSMakeRect(0, 0, w, h)
                                            options:@{ SCNPreferredDeviceKey: t->dev, SCNPreferredRenderingAPIKey: @(SCNRenderingAPIMetal) }];
        SCNScene *s = [SCNScene scene];
        SCNNode *box = [SCNNode nodeWithGeometry:[SCNBox boxWithWidth:2 height:2 length:2 chamferRadius:0]], *eye = [SCNNode node],
                *light = [SCNNode node];

        box.geometry.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:1 green:0.5 blue:0 alpha:1];
        box.geometry.firstMaterial.lightingModelName = SCNLightingModelConstant;
        [box runAction:[SCNAction repeatActionForever:[SCNAction rotateByX:0 y:M_PI z:0 duration:3]]];
        eye.camera = [SCNCamera camera];
        eye.position = SCNVector3Make(0, 0, 6);
        light.light = [SCNLight light];
        light.position = SCNVector3Make(3, 4, 6);
        [s.rootNode addChildNode:box];
        [s.rootNode addChildNode:eye];
        [s.rootNode addChildNode:light];
        s.background.contents = [NSColor colorWithSRGBRed:0.05 green:0.10 blue:0.30 alpha:1];
        v.scene = s;
        v.pointOfView = eye;
        v.rendersContinuously = YES;
        v.preferredFramesPerSecond = 60;
        view = v;
    }
    NEED(view != nil, "window: a view (%s)", o->view);
    if (layer_mode || kit_mode) {
        scene = [[AMTScene alloc] initWith:t format:MTLPixelFormatBGRA8Unorm];
        NEED(scene != nil, "window: the scene's pipeline states and its texture for the text");
    }
    if (kit_mode) {
        delegate = [AMTKitDelegate new];
        delegate->_scene = scene;
        ((MTKView *)view).delegate = delegate;
    }
    window.contentView = view;
    id closing = [NSNotificationCenter.defaultCenter addObserverForName:NSWindowWillCloseNotification object:window queue:nil
                                                             usingBlock:^(NSNotification *n) { g_closed = true; }];
    [window orderFrontRegardless];
    pump(0.3);
    const CGFloat scale = window.backingScaleFactor;
    printf("window: number %ld on a screen of %.0f x %.0f points (scale %.0f), at %.0f, %.0f, content %.0f x %.0f points; visible %d, "
           "on the active space %d, occlusion state %#lx\n", (long)window.windowNumber, screen.frame.size.width, screen.frame.size.height, scale,
           window.frame.origin.x, window.frame.origin.y, w, h, window.isVisible, window.isOnActiveSpace, (unsigned long)window.occlusionState);
    CHECK(window.isVisible && window.screen != nil, "window: the window is on a screen");

    /* the frames: a timer on the main thread for the layer; the view's own display link for the others */
    __block unsigned index = 0, none = 0;
    dispatch_source_t timer = nil;
    if (layer_mode) {
        CAMetalLayer *layer = (CAMetalLayer *)view.layer;

        timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
        dispatch_source_set_timer(timer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 60, NSEC_PER_MSEC);
        dispatch_source_set_event_handler(timer, ^{
            if (atomic_load(&scene->_busy))
                return;                 /* (the last frame is not checked yet) */
            @autoreleasepool {
                id<CAMetalDrawable> d = [layer nextDrawable];

                if (!d) {
                    none++;
                    return;
                }
                [scene frame:index++ drawable:d pass:[MTLRenderPassDescriptor renderPassDescriptor]];
            }
        });
        dispatch_resume(timer);
    }

    /* the script: what is done to the window while it draws, each step at its share of the time */
    NSArray<NSString *> *steps = o->script ? [@(o->script) componentsSeparatedByString:@","] : @[];
    const CFTimeInterval began = CACurrentMediaTime();
    const double slice = seconds / (steps.count + 1.0);
    unsigned visible_changes = 0;
    for (NSUInteger s = 0; s <= steps.count; s++) {
        const unsigned before = scene ? atomic_load(&scene->_drawn) : 0, wrong_before = scene ? atomic_load(&scene->_wrong) : 0;
        NSString *step = s < steps.count ? steps[s] : nil;
        const double share = MAX(0.5, began + (s + 1) * slice - CACurrentMediaTime());

        if (!step) {
            pump(share);
        } else if ([step isEqual:@"resize"]) {
            const NSRect was = window.frame;
            [window setFrame:NSMakeRect(was.origin.x, was.origin.y - 120, was.size.width + 160, was.size.height + 120) display:YES];
            pump(share / 2);
            [window setFrame:NSMakeRect(was.origin.x, was.origin.y + 60, was.size.width - 200, was.size.height - 60) display:YES];
            pump(share / 2);
            [window setFrame:was display:YES];
        } else if ([step isEqual:@"move"]) {
            const NSPoint was = window.frame.origin;
            for (int k = 1; k <= 20; k++) {
                [window setFrameOrigin:NSMakePoint(was.x + 15 * k, was.y - 8 * k)];
                pump(share / 40);
            }
            pump(share / 2);
            [window setFrameOrigin:was];
        } else if ([step isEqual:@"cover"]) {
            NSWindow *cover = [[NSWindow alloc] initWithContentRect:window.frame styleMask:NSWindowStyleMaskTitled
                                                            backing:NSBackingStoreBuffered defer:NO];
            cover.title = @"arcxe-metal: a second window of the program's own, in front of the first for two seconds";
            cover.backgroundColor = NSColor.grayColor;
            cover.releasedWhenClosed = NO;
            [cover orderFrontRegardless];
            pump(MIN(2.0, share * 0.8));
            printf("  cover: while covered the window's occlusion state is %#lx (bit 1 set: visible)\n", (unsigned long)window.occlusionState);
            [cover close];
            pump(MAX(0.1, share - MIN(2.0, share * 0.8)));
        } else if ([step isEqual:@"minimize"]) {
            [window miniaturize:nil];
            pump(MIN(2.0, share * 0.8));
            printf("  minimize: while minimized: miniaturized %d, occlusion state %#lx\n", window.isMiniaturized, (unsigned long)window.occlusionState);
            [window deminiaturize:nil];
            pump(MAX(0.1, share - MIN(2.0, share * 0.8)));
        } else {
            printf("  (a step the script does not know: %s)\n", step.UTF8String);
            pump(share);
        }
        if (scene)
            printf("  %s: %u frames, %u of them wrong (drawable now %.0f x %.0f)\n", step ? step.UTF8String : "drawing",
                   atomic_load(&scene->_drawn) - before, atomic_load(&scene->_wrong) - wrong_before,
                   layer_mode ? ((CAMetalLayer *)view.layer).drawableSize.width : ((MTKView *)view).drawableSize.width,
                   layer_mode ? ((CAMetalLayer *)view.layer).drawableSize.height : ((MTKView *)view).drawableSize.height);
        visible_changes += (window.occlusionState & NSWindowOcclusionStateVisible) != 0;
    }
    const double ran = CACurrentMediaTime() - began;
    const bool by_hand = g_closed;

    [NSNotificationCenter.defaultCenter removeObserver:closing];
    if (by_hand)
        printf("window: it was closed by hand after %.1f s\n", ran);

    if (timer)
        dispatch_source_cancel(timer);
    if (kit_mode)
        ((MTKView *)view).paused = YES;
    /* the frames that are still under way, and the last drawables' presented handlers (a display tells of a frame
     * when it has shown it, which is a refresh or two after the frame was handed over) */
    for (int k = 0; scene && atomic_load(&scene->_busy) && k < 200; k++)
        pump(0.01);
    for (int k = 0; scene && atomic_load(&scene->_presented) < atomic_load(&scene->_drawn) && k < 100; k++)
        pump(0.01);
    if (o->capture)
        capture(window, o->capture);
    const bool was_visible = by_hand || (window.occlusionState & NSWindowOcclusionStateVisible) != 0;
    printf("window: at the end: visible %d, occlusion state %#lx (bit 1: visible to the user)\n", window.isVisible,
           (unsigned long)window.occlusionState);

    if (scene) {
        const unsigned drawn = atomic_load(&scene->_drawn), checked = atomic_load(&scene->_checked), wrong = atomic_load(&scene->_wrong);
        const unsigned presented = atomic_load(&scene->_presented), timed = atomic_load(&scene->_timed);
        NSArray<NSNumber *> *times;
        @synchronized(scene) {
            times = [scene->_times sortedArrayUsingSelector:@selector(compare:)];
        }
        double first = 0, last = 0, median = 0, shortest = 0, longest = 0;
        if (times.count > 1) {
            NSMutableArray<NSNumber *> *gaps = [NSMutableArray array];

            first = times.firstObject.doubleValue, last = times.lastObject.doubleValue;
            for (NSUInteger i = 1; i < times.count; i++)
                [gaps addObject:@((times[i].doubleValue - times[i - 1].doubleValue) * 1000)];
            [gaps sortUsingSelector:@selector(compare:)];
            median = gaps[gaps.count / 2].doubleValue, shortest = gaps.firstObject.doubleValue, longest = gaps.lastObject.doubleValue;
        }
        printf("window: %u frames in %.1f s (%.1f a second); %u surfaces read back and checked, %u wrong (the worst by %lu pixels), %u "
               "could not be read; %u command buffers failed; nextDrawable gave none %u times; %lu surface(s) in turn\n", drawn, ran,
               drawn / ran, checked, wrong, atomic_load(&scene->_worst), atomic_load(&scene->_unreadable), atomic_load(&scene->_failed), none,
               (unsigned long)scene->_surfaces.count);
        printf("window: %u presented handlers were called; %u reported a time: from %.3f to %.3f s after the first frame, %.2f ms apart in "
               "the middle (%.2f to %.2f)\n", presented, timed, times.count ? first - began : 0.0, times.count ? last - began : 0.0, median,
               shortest, longest);
        CHECK(drawn >= (unsigned)(ran * 10), "window: at least ten frames a second were drawn and presented (%u in %.1f s)", drawn, ran);
        CHECK(checked + atomic_load(&scene->_unreadable) == drawn && !atomic_load(&scene->_failed), "window: every frame's command buffer "
              "completed and its surface was looked at (%u of %u)", checked + atomic_load(&scene->_unreadable), drawn);
        CHECK(checked > 0 && !wrong, "window: every surface that was presented held its frame: the text's bitmap along the top, the "
              "triangle where its corners put it, the ground elsewhere (%u of %u read back; %u wrong)", checked, drawn, wrong);
        CHECK(presented == drawn, "window: every drawable's presented handler was called (%u of %u)", presented, drawn);
        const unsigned in_present = atomic_load(&scene->_handlerInPresent), looked = atomic_load(&scene->_looked);
        printf("window: of the presented handlers %u were called inside present and %u afterwards (on average %.2f ms after the command "
               "buffer completed); a frame after it was presented, %u of %u surfaces were in use by another process (the compositor)\n",
               in_present, presented - in_present,
               presented > in_present ? atomic_load(&scene->_lateMicros) / 1000.0 / (presented - in_present) : 0.0,
               atomic_load(&scene->_inUse), looked);
        @synchronized(scene) {
            if (scene->_keep)
                amt_record("window.frame30.below_the_text", 'U', 1, scene->_keep.bytes, scene->_keep.length);
        }
    } else {
        /* a framework's own view: it ran for the time; with the card's driver, what the driver presented */
        if (scn_mode) {
            id<MTLDevice> used = ((SCNView *)view).device;
            CHECK(used == t->dev, "window: the SCNView says it renders on the device (%s)", used ? used.name.UTF8String : "none");
        }
        if (log_path[0]) {
            unsigned lines = 0, pictures = 0, shared = 0, by_cb = 0;
            NSMutableSet<NSString *> *middles = [NSMutableSet set];

            present_log(log_path, &lines, &pictures, &shared, &by_cb, middles);
            printf("window: the card drew %u frames into the view's drawables in %.1f s (%.1f a second), %u different pictures among them, "
                   "%u through pages the card has; %u were presented by their command buffer (presentDrawable:), the others by the "
                   "framework itself; the pixel in the middle was %s\n", lines, ran, lines / ran, pictures, shared, by_cb,
                   [[middles.allObjects sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@", "].UTF8String);
            CHECK(lines >= (unsigned)(ran * 10), "window: the view drew and presented at least ten frames a second through the driver (%u in "
                  "%.1f s)", lines, ran);
            CHECK(pictures > 1, "window: the pictures changed from frame to frame, as the scene turns (%u different ones)", pictures);
            /* (the square in the middle of both scenes is sRGB 1, 0.5, 0: in a BGRA surface 0xffff8000, give or take the curve) */
            bool orange = false;
            for (NSString *m in middles) {
                const unsigned long v = strtoul(m.UTF8String, NULL, 16);
                orange |= (v >> 16 & 0xff) > 0xf0 && (v >> 8 & 0xff) > 0x60 && (v >> 8 & 0xff) < 0xa0 && (v & 0xff) < 0x20;
            }
            CHECK(orange, "window: the pixel in the middle of a presented surface is the orange of the scene's square");
            unlink(log_path);
        } else {
            printf("window: the view ran for %.1f s (on a device of Apple's there is no record of what was presented)\n", ran);
        }
    }
    CHECK(was_visible || visible_changes > 0, "window: the system said the window was visible to the user");
    [window close];
    pump(0.2);
    return true;
}
