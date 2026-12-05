/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal, part "compositor": the compositor's part, played by this program. Core Animation's renderer
 * (CARenderer on a Metal texture) is the code WindowServer composites a desktop with (CA::OGL::Renderer; in
 * WindowServer on a machine without a GPU driver it runs on Core Animation's software context, with a GPU driver
 * on its Metal context, which is what CARenderer makes). Here it is handed a texture of the device and layer trees
 * of the kind a desktop has, each drawn offscreen at the size of the test machine's screen, 2560 x 1440:
 *
 *   orientation   where a layer lands in the texture (the trees below are laid out for it)
 *   opaque        opaque layers over each other, in the order of the tree and of zPosition
 *   translucent   colours with alpha, layers with opacity, a group with opacity
 *   corners       rounded corners, with and without clipping of sublayers, borders, continuous corners, some corners
 *   shadows       shadows of plain, rounded and clipped layers, with a path, of a layer's contents
 *   masks         a shape, a gradient and a picture as a layer's mask, a mask in a mask
 *   gradients     axial, radial and conic gradient layers
 *   shapes        shape layers: filled and stroked paths, dashes
 *   text          text layers: sizes, a wrapped paragraph, two fonts
 *   transforms    rotated and scaled layers, a perspective, zPosition, double-sided or not
 *   images        a picture as contents: gravity, a part of it, nine parts, scaled down with mipmaps, scaled up
 *   iosurface     IOSurfaces as contents, as a window's contents reach a compositor: filled by the CPU, and drawn
 *                 by the device through a texture on the surface
 *   video         a two-plane 4:2:0 surface (what a video frame is) as contents, checked against the frame's values
 *   video709      the same tagged with BT.709's transfer function: which curve Core Animation undoes is the system's
 *   filters       Core Animation's filters on a layer (blur, saturation, colour matrix, ...) and blend modes
 *   variable_blur a blur whose radius a mask gives per pixel
 *   backdrop      a backdrop layer: what is behind it, blurred and saturated (a menu bar, a sidebar)
 *   rasterize     layers flattened first (shouldRasterize), a group with and without group opacity
 *   many          2,400 small layers
 *   desktop       all of it as one tree: a wallpaper, a menu bar and a dock that blur what is behind them, four
 *                 windows with shadows, title bars, text, a surface the device drew, a sidebar, a menu
 *   motion        the desktop with one window moved a little each frame, Core Animation choosing what to redraw
 *   deep          the desktop in a 16-bit float texture and in a 10-bit one
 *   client        another process draws into a shared IOSurface with a device of its own, frame after frame, and
 *                 this one composites each: what a window's owner and the compositor are to each other
 *
 * Nothing is computed here but a few pixels whose value Core Animation defines beyond doubt (an opaque colour, one
 * colour over another). What a tree must give is what the same tree gives on Apple's own device (--ref): every
 * case records its last frame, 2560 x 1440 x 4 bytes, as a picture (kind 'P': each byte within the case's stated
 * tolerance of its counterpart but for at most 1 in 100, tests/metal/compare.py), and
 * tests/metal/compare_compositor.py compares the two machines' records and says where they differ. Every case
 * also draws its tree several times and says how long a frame took, from beginFrameAtTime: to the completion of
 * what the renderer committed (a line "time ..."; no check: a time is reported, not judged).
 *
 * The filters and the backdrop layer are classes of Core Animation that are not public (CAFilter,
 * CABackdropLayer), reached by name; a system that has not got them skips those cases. AppKit builds a window's
 * blurred materials of exactly these, so a desktop cannot be had without them.
 *
 * Asked for by name (--only compositor [--sub <case>]): not part of --all. No window, no login session, no
 * WindowServer: a layer tree in a renderer of the process's own.
 *   AMT_COMPOSITOR_PNG=<dir>      write each case's last frame as <dir>/<case>.png, for looking
 *   AMT_COMPOSITOR_FRAMES=<n>     frames per case (default 12)
 *   AMT_COMPOSITOR_SETTLE=<s>     wait so long after the renderer is made, before the first frame: Core Animation
 *                                 makes its shaders ready on a thread of its own meanwhile (for timing the frames)
 *   AMT_COMPOSITOR_AGAIN=<dir>, AMT_COMPOSITOR_EVERY=1, AMT_COMPOSITOR_MARK=1: for finding out why two frames of a
 *                                 tree differ (comp_again_note)
 *   AMT_COMPOSITOR_SETTLE_FRAMES=0  on the card, compare and time frames without waiting until Core Animation has
 *                                 made its pipelines (comp_settle says why it waits)
 *   AMT_COMPOSITOR_SCOUT=0        on the card, do not draw each case's tree once before (g_scout says why it is)
 */
#import "amt.h"
#import "amt_more.h"

#import <CoreGraphics/CoreGraphics.h>
#import <CoreText/CoreText.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>

#include <mach-o/dyld.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#import <objc/message.h>

extern char **environ;

enum { CW = 2560, CH = 1440 };

#define COUNT_OF(a) (sizeof(a) / sizeof((a)[0]))
/* NEED for a function that returns nothing */
#define NEEDV(cond, ...)    do { int ok_ = !!(cond); amt_check(ok_, __VA_ARGS__); if (!ok_) return; } while (0)

/* the classes of Core Animation that are not public, as this file uses them */
@interface NSObject (AMTCompositorPrivate)
+ (id)filterWithType:(NSString *)type;
- (void)setContentsChanged;
/* the card's driver only: its counts (metal/driver/AXMDriver.h, enum axm_stat) */
- (NSDictionary<NSString *, NSNumber *> *)axmStatistics;
@end

static NSMutableArray *g_keep;      /* the colours, pictures and surfaces of the trees: kept until the part ends */
static int g_comp_frames = 12;
static id<MTLRenderPipelineState> g_client_pso;

/* --- colours, pictures, surfaces --------------------------------------------------------------------------------- */

static CGColorSpaceRef comp_srgb(void)
{
    static CGColorSpaceRef cs;

    if (!cs)
        cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return cs;
}

/* an sRGB colour from bytes (so that what an opaque layer must read back is the bytes themselves) */
static CGColorRef C(unsigned r, unsigned g, unsigned b, unsigned a)
{
    const CGFloat v[4] = { r / 255.0, g / 255.0, b / 255.0, a / 255.0 };
    CGColorRef c = CGColorCreate(comp_srgb(), v);

    [g_keep addObject:(__bridge_transfer id)c];
    return c;
}

/* A number that depends on x, y and a seed, in integers only: the same on every machine. */
static inline uint32_t comp_hash(uint32_t x, uint32_t y, uint32_t seed)
{
    uint32_t h = x * 0x9e3779b1u ^ (y + seed) * 0x85ebca6bu ^ seed * 0xc2b2ae35u;

    h ^= h >> 15;
    h *= 0x2c1b3c6du;
    h ^= h >> 12;
    return h;
}

/*
 * The bytes of a test picture, BGRA, premultiplied, w x h with rows of `row` bytes. `kind`:
 *   0  a wallpaper: smooth ramps in three directions with broad stripes (what a blur and a scale act on)
 *   1  a checkerboard of 8-pixel squares in two colours, with a frame (what gravity and nine parts act on)
 *   2  noise with alpha (a contents with holes: what a shadow of contents and a mask act on)
 *   3  an icon: a disc on nothing, shaded
 */
static void comp_fill(uint8_t *p, size_t w, size_t h, size_t row, int kind, uint32_t seed)
{
    for (size_t y = 0; y < h; y++) {
        for (size_t x = 0; x < w; x++) {
            uint8_t *q = p + y * row + 4 * x;
            unsigned r, g, b, a = 255;

            switch (kind) {
            case 0:
                r = (unsigned)(40 + 180 * x / w);
                g = (unsigned)(60 + 150 * y / h);
                b = (unsigned)(200 - 120 * (x + y) / (w + h));
                if (((x + 2 * y) / 96) % 3 == 0)
                    r = r * 3 / 4, g = g * 3 / 4 + 40, b = b / 2 + 90;
                if ((x / 64 + y / 64 + seed) % 11 == 0)
                    r = 255 - r, g = 255 - g;
                break;
            case 1: {
                const bool frame = x < 4 || y < 4 || x >= w - 4 || y >= h - 4;
                const bool odd = ((x / 8) + (y / 8)) & 1;

                r = frame ? 250 : odd ? 30 + seed % 100 : 230;
                g = frame ? 40 : odd ? 90 : 220 - seed % 60;
                b = frame ? 40 : odd ? 200 : 60;
                break;
            }
            case 2: {
                const uint32_t n = comp_hash((uint32_t)x / 6, (uint32_t)y / 6, seed);

                r = n & 255;
                g = (n >> 8) & 255;
                b = (n >> 16) & 255;
                a = (n >> 24) > 96 ? 255 : 0;
                break;
            }
            default: {
                const long dx = 2 * (long)x - (long)w + 1, dy = 2 * (long)y - (long)h + 1;
                const long d2 = dx * dx + dy * dy, r2 = (long)w * (long)w;

                a = d2 <= r2 ? 255 : 0;
                r = (unsigned)(60 + (seed * 53) % 180);
                g = (unsigned)(60 + (seed * 97) % 180);
                b = (unsigned)(255 - (unsigned long)(200 * y / h));
                break;
            }
            }
            q[0] = (uint8_t)(b * a / 255);
            q[1] = (uint8_t)(g * a / 255);
            q[2] = (uint8_t)(r * a / 255);
            q[3] = (uint8_t)a;
        }
    }
}

static CGImageRef comp_image(size_t w, size_t h, int kind, uint32_t seed)
{
    NSMutableData *data = [NSMutableData dataWithLength:w * h * 4];

    comp_fill(data.mutableBytes, w, h, w * 4, kind, seed);
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
    CGImageRef image = CGImageCreate(w, h, 8, 32, w * 4, comp_srgb(), kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little, provider,
                                     NULL, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    if (image)
        [g_keep addObject:(__bridge_transfer id)image];
    return image;
}

/* A BGRA IOSurface of w x h; `global`: one another process can look up by its ID. */
static IOSurfaceRef comp_surface(size_t w, size_t h, bool global)
{
    NSMutableDictionary *props = [@{ (id)kIOSurfaceWidth : @(w), (id)kIOSurfaceHeight : @(h), (id)kIOSurfaceBytesPerElement : @4,
                                     (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA') } mutableCopy];
    /* (deprecated since surfaces travel as ports; it is still how a surface is found by its ID from another process) */
    if (global)
        props[@"IOSurfaceIsGlobal"] = @YES;
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)props);

    if (!s)
        return NULL;
    IOSurfaceSetValue(s, kIOSurfaceColorSpace, kCGColorSpaceSRGB);
    [g_keep addObject:(__bridge_transfer id)s];
    return s;
}

static IOSurfaceRef comp_surface_filled(size_t w, size_t h, int kind, uint32_t seed)
{
    IOSurfaceRef s = comp_surface(w, h, false);

    if (!s || IOSurfaceLock(s, 0, NULL) != kIOReturnSuccess)
        return NULL;
    comp_fill(IOSurfaceGetBaseAddress(s), w, h, IOSurfaceGetBytesPerRow(s), kind, seed);
    IOSurfaceUnlock(s, 0, NULL);
    return s;
}

/* --- a window's owner: the device draws into a surface --------------------------------------------------------- */

static NSString *const g_client_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct COut { float4 pos [[position]]; float2 uv; };\n"
     "struct CPar { float4 a; float4 b; float4 tri; };\n"
     "vertex COut client_vs(uint vid [[vertex_id]], constant float4 *corners [[buffer(0)]])\n"
     "{\n"
     "    COut out;\n"
     "    out.pos = float4(corners[vid].xy, 0.0, 1.0);\n"
     "    out.uv = corners[vid].zw;\n"
     "    return out;\n"
     "}\n"
     "fragment float4 client_fs(COut in [[stage_in]], constant CPar &p [[buffer(0)]])\n"
     "{\n"
     "    return p.tri;\n"
     "}\n";

/* The client's triangle in clip space; its corners lie on no pixel's centre for the sizes used. */
static const float g_client_tri[3][4] = { { -0.71f, -0.63f, 0, 0 }, { 0.77f, -0.52f, 1, 0 }, { 0.03f, 0.81f, 0, 1 } };

/* Whether pixel x, y of a w x h picture (y down) is inside the client's triangle, and how far from an edge. */
static bool client_inside(unsigned x, unsigned y, unsigned w, unsigned h, double *edge)
{
    double px[3], py[3], d[3];
    const double cx = x + 0.5, cy = y + 0.5;

    for (int i = 0; i < 3; i++) {
        px[i] = (g_client_tri[i][0] * 0.5 + 0.5) * w;
        py[i] = (0.5 - g_client_tri[i][1] * 0.5) * h;
    }
    for (int i = 0; i < 3; i++) {
        const int j = (i + 1) % 3;
        const double ex = px[j] - px[i], ey = py[j] - py[i];

        d[i] = ((cx - px[i]) * ey - (cy - py[i]) * ex) / sqrt(ex * ex + ey * ey);
    }
    *edge = MIN(fabs(d[0]), MIN(fabs(d[1]), fabs(d[2])));
    return (d[0] >= 0 && d[1] >= 0 && d[2] >= 0) || (d[0] <= 0 && d[1] <= 0 && d[2] <= 0);
}

/* The colours of the client's frame n: the ground and the triangle, as bytes (r, g, b), both opaque. */
static void client_colours(unsigned n, uint8_t ground[3], uint8_t tri[3])
{
    ground[0] = (uint8_t)(20 + (n * 37) % 200);
    ground[1] = (uint8_t)(30 + (n * 61) % 180);
    ground[2] = (uint8_t)(40 + (n * 13) % 160);
    tri[0] = (uint8_t)(255 - ground[0]);
    tri[1] = (uint8_t)(250 - ground[1]);
    tri[2] = (uint8_t)(245 - ground[2]);
}

/* Draws frame n into the surface with the device, through a texture on it, and waits for the card. */
static bool client_draw(struct amt *t, IOSurfaceRef surface, unsigned n, const char *what)
{
    const size_t w = IOSurfaceGetWidth(surface), h = IOSurfaceGetHeight(surface);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    uint8_t ground[3], tri[3];

    if (!g_client_pso) {
        id<MTLLibrary> lib = amt_library(t, g_client_source, "compositor: the client's shaders");

        g_client_pso = lib ? amt_pipeline(t, lib, @"client_vs", @"client_fs", MTLPixelFormatBGRA8Unorm, nil, "compositor: the client's pipeline") : nil;
    }
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td iosurface:surface plane:0];
    NEED(g_client_pso && tex, "%s: a pipeline and a texture on the client's surface", what);
    client_colours(n, ground, tri);
    const struct { float a[4], b[4], tri[4]; } par = { { 0 }, { 0 }, { tri[0] / 255.0f, tri[1] / 255.0f, tri[2] / 255.0f, 1 } };
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(tex, ground[0] / 255.0, ground[1] / 255.0, ground[2] / 255.0, 1)];

    NEED(enc, "%s: a render encoder on the client's surface", what);
    [enc setRenderPipelineState:g_client_pso];
    [enc setVertexBytes:g_client_tri length:sizeof(g_client_tri) atIndex:0];
    [enc setFragmentBytes:&par length:sizeof(par) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    return amt_commit_wait(cb, what);
}

/* --- layers ------------------------------------------------------------------------------------------------------- */

static CALayer *comp_root(CGColorRef background)
{
    CALayer *root = [CALayer layer];

    root.frame = CGRectMake(0, 0, CW, CH);
    root.geometryFlipped = YES;          /* y down, as the texture's rows and a screen's */
    root.backgroundColor = background;
    return root;
}

static CALayer *L(CALayer *parent, CGFloat x, CGFloat y, CGFloat w, CGFloat h, CGColorRef background)
{
    CALayer *l = [CALayer layer];

    l.frame = CGRectMake(x, y, w, h);
    if (background)
        l.backgroundColor = background;
    [parent addSublayer:l];
    return l;
}

static CALayer *comp_picture(CALayer *parent, CGFloat x, CGFloat y, CGFloat w, CGFloat h, id contents)
{
    CALayer *l = L(parent, x, y, w, h, NULL);

    l.contents = contents;
    l.contentsGravity = kCAGravityResize;
    return l;
}

static CATextLayer *comp_text(CALayer *parent, CGFloat x, CGFloat y, CGFloat w, CGFloat h, NSString *string, NSString *font, CGFloat size,
                              CGColorRef colour)
{
    CATextLayer *l = [CATextLayer layer];

    l.frame = CGRectMake(x, y, w, h);
    l.string = string;
    l.font = (__bridge CFTypeRef)font;
    l.fontSize = size;
    l.foregroundColor = colour;
    l.contentsScale = 1;
    l.wrapped = YES;
    [parent addSublayer:l];
    return l;
}

/* A filter of Core Animation's own by its type name, with values; nil where the class is not there. */
static id comp_filter(NSString *type, NSDictionary<NSString *, id> *values)
{
    Class cls = NSClassFromString(@"CAFilter");

    if (!cls || ![cls respondsToSelector:@selector(filterWithType:)])
        return nil;
    id f = [cls filterWithType:type];
    for (NSString *key in values)
        [f setValue:values[key] forKey:key];
    return f;
}

/* A backdrop layer: what lies behind it in the tree, through the filters. nil where the class is not there. */
static CALayer *comp_backdrop(CALayer *parent, CGFloat x, CGFloat y, CGFloat w, CGFloat h, double radius, double saturation)
{
    Class cls = NSClassFromString(@"CABackdropLayer");
    id blur = comp_filter(@"gaussianBlur", @{ @"inputRadius" : @(radius) });
    id sat = comp_filter(@"colorSaturate", @{ @"inputAmount" : @(saturation) });

    if (!cls || !blur || !sat)
        return nil;
    CALayer *l = [cls layer];
    l.frame = CGRectMake(x, y, w, h);
    l.filters = @[ blur, sat ];
    [parent addSublayer:l];
    return l;
}

/* --- drawing a tree ---------------------------------------------------------------------------------------------- */

struct comp_out {
    NSData *bytes;              /* the last frame: BGRA, rows of 4 * CW (of 8 * CW for a 16-bit float target), top row first */
    double first_ms, median_ms, worst_ms;
    int frames;
    size_t again_apart;         /* how many bytes of the second frame and of the last differ (a tree that does not change), */
    int again_worst;            /* and the largest difference */
    bool again;                 /* (there is a second frame to compare with) */
};

/*
 * The renderer's picture, top row first. Core Animation's renderer takes the texture's first row for the bottom of
 * the picture (y up, as its layers' coordinates are); the trees here are laid out y down in a flipped root, so
 * the rows are turned round once they are read, and what is checked, recorded and looked at is the desktop as a
 * screen would show it.
 */
static NSData *comp_read(struct amt *t, id<MTLTexture> target, NSUInteger bpp, const char *what)
{
    NSData *raw = amt_read(t, target, 0, 0, bpp, what);
    const size_t row = (size_t)CW * bpp;

    if (raw.length != row * CH)
        return nil;
    NSMutableData *up = [NSMutableData dataWithLength:raw.length];
    for (size_t y = 0; y < CH; y++)
        memcpy((uint8_t *)up.mutableBytes + y * row, (const uint8_t *)raw.bytes + (CH - 1 - y) * row, row);
    return up;
}

static int comp_cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

static void comp_png(const char *name, NSData *bytes, MTLPixelFormat format)
{
    const char *dir = getenv("AMT_COMPOSITOR_PNG");

    if (!dir || !dir[0] || format != MTLPixelFormatBGRA8Unorm)
        return;
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)bytes);
    CGImageRef image = CGImageCreate(CW, CH, 8, 32, CW * 4, comp_srgb(), kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little, provider, NULL,
                                     false, kCGRenderingIntentDefault);
    NSURL *url = [NSURL fileURLWithPath:[NSString stringWithFormat:@"%s/%s.png", dir, name]];
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL((__bridge CFURLRef)url, CFSTR("public.png"), 1, NULL);

    if (dest && image) {
        CGImageDestinationAddImage(dest, image, NULL);
        CGImageDestinationFinalize(dest);
    }
    if (dest)
        CFRelease(dest);
    CGImageRelease(image);
    CGDataProviderRelease(provider);
}

/*
 * One renderer for the whole part, as a compositor has one for as long as it runs: making it is where Core
 * Animation has its shaders made ready, which on the card is their translation (seconds; said once, as "time
 * renderer"). A case whose target has another pixel format hands the renderer another texture (setDestination:).
 */
static CARenderer *g_renderer;
static id<MTLTexture> g_renderer_target;        /* the texture it draws into now */
static id<MTLTexture> g_targets[4];             /* one per pixel format that was asked for */

static CARenderer *comp_renderer(struct amt *t, MTLPixelFormat format, id<MTLTexture> *target_out, const char *name)
{
    id<MTLTexture> target = nil;

    for (unsigned i = 0; i < COUNT_OF(g_targets) && !target; i++) {
        if (g_targets[i] && g_targets[i].pixelFormat == format)
            target = g_targets[i];
        else if (!g_targets[i])
            target = g_targets[i] = amt_texture2d(t, format, CW, CH, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    }
    if (!target) {
        amt_check(0, "%s: a %d x %d target texture of format %lu", name, CW, CH, (unsigned long)format);
        return nil;
    }
    if (!g_renderer) {
        const double t0 = amt_ms();

        g_renderer = [CARenderer rendererWithMTLTexture:target options:@{ kCARendererColorSpace : (__bridge id)comp_srgb(),
                                                                         kCARendererMetalCommandQueue : t->queue }];
        g_renderer_target = target;
        CHECK(g_renderer != nil, "%s: a CARenderer on a %d x %d texture of the device", name, CW, CH);
        printf("  time renderer: made in %.0f ms\n", amt_ms() - t0);
        /*
         * Core Animation goes on making its shaders ready on a thread of its own after this (on the card: their
         * translation, some 19 s of one processor), and a frame that needs one that is not ready yet waits for
         * that one. AMT_COMPOSITOR_SETTLE=<seconds> waits here, so that the frames are timed without it.
         */
        const char *settle = getenv("AMT_COMPOSITOR_SETTLE");
        if (settle && atof(settle) > 0) {
            printf("  time renderer: waiting %.0f s before the first frame (AMT_COMPOSITOR_SETTLE)\n", atof(settle));
            usleep((useconds_t)(MIN(atof(settle), 120.0) * 1e6));
        }
    } else if (g_renderer_target != target) {
        [g_renderer setDestination:target];
        g_renderer_target = target;
    }
    *target_out = target;
    return g_renderer;
}

/*
 * For finding out why two frames of a tree that does not change differ (no check; off unless asked):
 *   AMT_COMPOSITOR_AGAIN=<dir>   when the second frame and the last differ, both are written to <dir> as raw rows
 *                                (<case>.f1.raw, <case>.last.raw, top row first) and where they differ is said
 *   AMT_COMPOSITOR_EVERY=1       every frame is read back and compared with the one before (this changes the
 *                                frames' timing: each read waits for the card)
 *   AMT_COMPOSITOR_MARK=1        a line on stderr before and after each frame, among the driver's trace lines
 */
static void comp_again_note(const char *name, NSData *a, NSData *b, NSUInteger bpp, const char *what)
{
    const char *dir = getenv("AMT_COMPOSITOR_AGAIN");
    const uint8_t *p = a.bytes, *q = b.bytes;
    size_t n = 0, higher = 0;
    int worst = 0, x0 = CW, y0 = CH, x1 = -1, y1 = -1;
    char file[512], base[96];

    if (!a || !b || a.length != b.length)
        return;
    for (size_t i = 0; i < a.length; i++) {
        if (p[i] == q[i])
            continue;
        const int d = abs((int)p[i] - (int)q[i]), x = (int)((i / bpp) % CW), y = (int)((i / bpp) / CW);

        n++;
        higher += q[i] > p[i];
        worst = MAX(worst, d);
        x0 = MIN(x0, x), x1 = MAX(x1, x), y0 = MIN(y0, y), y1 = MAX(y1, y);
    }
    if (!n)
        return;
    printf("  again %s: %s: %zu bytes differ (by up to %d; the later one higher in %zu), from %d,%d to %d,%d\n", name, what, n, worst,
           higher, x0, y0, x1, y1);
    if (!dir || !dir[0])
        return;
    size_t k = 0;
    for (const char *s = name; *s && k + 1 < sizeof(base); s++)
        base[k++] = (isalnum((unsigned char)*s) ? *s : '_');
    base[k] = 0;
    snprintf(file, sizeof(file), "%s/%s.f1.raw", dir, base);
    [a writeToFile:@(file) atomically:NO];
    snprintf(file, sizeof(file), "%s/%s.last.raw", dir, base);
    [b writeToFile:@(file) atomically:NO];
}

/* One frame of the whole picture, waited for. false, with a failed check, if the queue's command buffers failed. */
static bool comp_frame(struct amt *t, CARenderer *r, const char *name, const char *what)
{
    [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
    [r addUpdateRect:r.bounds];
    [r render];
    [r endFrame];
    id<MTLCommandBuffer> mark = [t->queue commandBuffer];
    [mark commit];
    [mark waitUntilCompleted];
    if (mark.status != MTLCommandBufferStatusCompleted || mark.error) {
        amt_check(0, "%s: %s: the queue's command buffers completed (status %lu%s%s)", name, what, (unsigned long)mark.status, mark.error ? ", " : "",
                  mark.error ? mark.error.localizedDescription.UTF8String : "");
        return false;
    }
    return true;
}

static uint64_t comp_stat(NSDictionary<NSString *, NSNumber *> *s, NSString *key)
{
    return [s[key] unsignedLongLongValue];
}

/*
 * Core Animation makes the pipeline a layer needs on a thread of its own the first time the layer is drawn, and
 * until it is there draws the layer with a generic shader of its own (VfxXgb/Xgc in the driver's trace: the target
 * read in the shader after a barrier, the blend done there) where later frames have the layer's own functions and the
 * card's blender. Metal leaves the rounding of a blend to the device: on the card the two ways differ by 1 of 255
 * (rarely 2) where a layer blends, on Apple's device they do not. Which frames are drawn the first way depends on how
 * long the pipelines take to be made, and so on what Mesa's cache on disk holds (HOW-IT-WORKS section 9, "Core
 * Animation's own pipelines").
 *
 * So the frames that are compared, timed and recorded are drawn once Core Animation has every pipeline the tree
 * needs: after the first frame the whole picture is drawn again, each time once no pipeline is being made, until two
 * frames in a row asked for none (the driver's counts of pipeline states asked for and answered). On a device
 * without those counts (Apple's) nothing is drawn here. Returns how many frames were drawn, and in *made how many
 * pipeline states Core Animation was still making after the first frame (those under way then, and those asked
 * for since); -1 if it was still making them after a minute or 200 frames (a failed check), or if a frame failed.
 */
static int comp_settle(struct amt *t, CARenderer *r, const char *name, bool marks, uint64_t *made)
{
    if (![(id)t->dev respondsToSelector:@selector(axmStatistics)])
        return 0;
    const double until = amt_ms() + 60000;
    int frames = 0, quiet = 0;
    uint64_t first = 0;
    NSDictionary<NSString *, NSNumber *> *s = [(id)t->dev axmStatistics];

    /* (a driver older than the counts would let this wait end at once, and say nothing) */
    if (!s[@"pipelines-begun"] || !s[@"pipelines-done"]) {
        amt_check(0, "%s: the card's driver counts the pipeline states it makes (pipelines-begun, pipelines-done)", name);
        return -1;
    }
    first = comp_stat(s, @"pipelines-begun");
    const uint64_t under_way = first - MIN(first, comp_stat(s, @"pipelines-done"));
    while (quiet < 2 && frames < 200 && amt_ms() < until) {
        while (comp_stat(s, @"pipelines-begun") != comp_stat(s, @"pipelines-done") && amt_ms() < until) {
            usleep(1000);
            s = [(id)t->dev axmStatistics];
        }
        const uint64_t before = comp_stat(s, @"pipelines-begun");
        if (marks)
            fprintf(stderr, "amt-mark: %s: settle frame %d begins\n", name, frames);
        if (!comp_frame(t, r, name, "a frame drawn while Core Animation makes its pipelines"))
            return -1;
        frames++;
        s = [(id)t->dev axmStatistics];
        quiet = comp_stat(s, @"pipelines-begun") == before ? quiet + 1 : 0;
    }
    *made = under_way + comp_stat(s, @"pipelines-begun") - first;
    amt_check(quiet >= 2, "%s: Core Animation has every pipeline the tree needs before the frames that are compared (%d frames drawn, "
              "%llu pipeline states asked for meanwhile)", name, frames, (unsigned long long)*made);
    return quiet >= 2 ? frames : -1;
}

/*
 * The card only (and AMT_COMPOSITOR_SCOUT=0 leaves it out): each case's tree is drawn once before the case runs with
 * a tree of its own, its first frame and until Core Animation has made its pipelines (comp_settle), and nothing of it
 * is checked, timed or recorded but its first frame and how long Core Animation took. Waiting after the first frame
 * of the checked tree is not enough: Core Animation draws some textures once and keeps them (a 128 x 128 picture of
 * 16-bit channels in the desktop's blurred panes, for one), and one drawn in the first frame with its generic shader
 * stays so in every later frame. With a tree that is new and pipelines that are there, every frame is drawn the
 * final way (HOW-IT-WORKS section 9, "Core Animation's own pipelines").
 */
static bool g_scout;
static NSMutableDictionary<NSString *, NSArray<NSNumber *> *> *g_scouted;     /* name: first frame ms, frames, pipelines */

/*
 * Draws `root` with Core Animation's renderer into a texture of `format` on the device, g_comp_frames times.
 * `step` (may be nil) changes the tree before each frame after the first; without it every frame redraws the
 * whole picture, with it Core Animation redraws what it finds changed. false, with a failed check, if the tree
 * could not be drawn or read back. After the first frame, comp_settle draws until Core Animation has made its
 * pipelines (AMT_COMPOSITOR_SETTLE_FRAMES=0: not, to see what it changes). With g_scout set it draws the first
 * frame and settles, keeps what g_scouted says, and returns false.
 */
static bool comp_draw(struct amt *t, const char *name, MTLPixelFormat format, CALayer *root, void (^step)(int frame), struct comp_out *out)
{
    *out = (struct comp_out){ 0 };
    if (g_scout) {
        id<MTLTexture> target = nil;
        uint64_t made = 0;
        int frames = -1;
        CARenderer *r = comp_renderer(t, format, &target, name);

        if (!r)
            return false;
        r.layer = root;
        r.bounds = CGRectMake(0, 0, CW, CH);
        [CATransaction flush];
        const double t0 = amt_ms();
        if (comp_frame(t, r, name, "the first frame of the tree drawn once before")) {
            const double first = amt_ms() - t0;

            frames = comp_settle(t, r, name, false, &made);
            if (!g_scouted)
                g_scouted = [NSMutableDictionary new];
            g_scouted[@(name)] = @[ @(first), @(frames), @(made) ];
        }
        r.layer = nil;
        [CATransaction flush];
        return false;
    }
    const char *every_env = getenv("AMT_COMPOSITOR_EVERY"), *mark_env = getenv("AMT_COMPOSITOR_MARK");
    const char *settle_env = getenv("AMT_COMPOSITOR_SETTLE_FRAMES");
    const bool every = every_env && every_env[0] == '1', marks = mark_env && mark_env[0] == '1';
    const bool settle = !(settle_env && settle_env[0] == '0' && !settle_env[1]);
    NSData *previous = nil;
    const NSUInteger bpp = format == MTLPixelFormatRGBA16Float ? 8 : 4;
    id<MTLTexture> target = nil;
    static double times[4096];
    double encode_ms = 0;
    NSData *second = nil;
    const int frames = MIN(MAX(g_comp_frames, 3), 4096);    /* (many frames: for looking at where a frame's time goes) */
    NSDictionary<NSString *, NSNumber *> *stats0 = nil;

    *out = (struct comp_out){ 0 };
    CARenderer *r = comp_renderer(t, format, &target, name);
    if (!r)
        return false;
    r.layer = root;
    r.bounds = CGRectMake(0, 0, CW, CH);
    [CATransaction flush];
    for (int f = 0; f < frames; f++) {
        if (f && step) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            step(f);
            [CATransaction commit];
            [CATransaction flush];
        }
        /* (the card's driver counts what it does: taken from the second frame on, when the pipelines are there) */
        if (f == 1 && [(id)t->dev respondsToSelector:@selector(axmStatistics)])
            stats0 = [(id)t->dev axmStatistics];
        if (marks)
            fprintf(stderr, "amt-mark: %s: frame %d begins\n", name, f);
        const double t0 = amt_ms();
        [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
        if (!f || !step)
            [r addUpdateRect:r.bounds];
        [r render];
        [r endFrame];
        if (f)
            encode_ms += amt_ms() - t0;
        if (marks)
            fprintf(stderr, "amt-mark: %s: frame %d encoded\n", name, f);
        /* (the renderer commits to the queue it was given: a command buffer behind its own ends when they have) */
        id<MTLCommandBuffer> mark = [t->queue commandBuffer];
        [mark commit];
        [mark waitUntilCompleted];
        times[f] = amt_ms() - t0;
        if (mark.status != MTLCommandBufferStatusCompleted || mark.error) {
            amt_check(0, "%s: frame %d: the queue's command buffers completed (status %lu%s%s)", name, f, (unsigned long)mark.status,
                      mark.error ? ", " : "", mark.error ? mark.error.localizedDescription.UTF8String : "");
            r.layer = nil;
            return false;
        }
        if (f == 0 && settle) {
            uint64_t made = 0;
            const int n = comp_settle(t, r, name, marks, &made);

            if (n < 0) {
                r.layer = nil;
                return false;
            }
            /* (two frames are the least: the ones that show it is done; after the tree drawn once before, none is
             * asked for here, and if one is, it is said) */
            NSArray<NSNumber *> *scouted = g_scouted[@(name)];
            if (scouted && scouted[2].unsignedLongLongValue)
                printf("  settle %s: Core Animation was still making %llu pipeline state(s) after the first frame of the tree drawn once "
                       "before; %d frames were drawn until it had them\n", name, scouted[2].unsignedLongLongValue, scouted[1].intValue);
            if (made)
                printf("  settle %s: Core Animation was still making %llu pipeline state(s) after the first frame; %d frames were drawn until "
                       "it had them%s\n", name, (unsigned long long)made, n, scouted ? " (after the tree had been drawn once before)" : "");
        }
        /* (AMT_COMPOSITOR_THRASH=<MiB>: the processor writes that much memory of its own after each frame, which
         * takes everything else out of its caches, and nothing more is done) */
        {
            static uint8_t *thrash;
            static size_t thrash_len;
            const char *e = getenv("AMT_COMPOSITOR_THRASH");

            if (e && atoi(e) > 0) {
                if (!thrash) {
                    thrash_len = (size_t)atoi(e) << 20;
                    thrash = malloc(thrash_len);
                }
                if (thrash)
                    memset(thrash, f + 1, thrash_len);
            }
        }
        if (f == 1 && !step)
            second = comp_read(t, target, bpp, name);
        if (every && !step && bpp == 4) {
            NSData *now = f == 1 ? second : comp_read(t, target, bpp, name);
            char what[64];

            snprintf(what, sizeof(what), "frame %d against frame %d", f, f - 1);
            if (previous)
                comp_again_note(name, previous, now, bpp, what);
            previous = now;
        }
    }
    out->bytes = comp_read(t, target, bpp, name);
    r.layer = nil;
    [CATransaction flush];
    if (!out->bytes)
        return false;
    out->frames = frames;
    /* (the first frame of a tree that is new to Core Animation: the one drawn once before, when there was one) */
    out->first_ms = g_scouted[@(name)] ? g_scouted[@(name)][0].doubleValue : times[0];
    [g_scouted removeObjectForKey:@(name)];
    qsort(times + 1, frames - 1, sizeof(double), comp_cmp_double);
    out->median_ms = times[1 + (frames - 1) / 2];
    out->worst_ms = times[frames - 1];
    out->again = second != nil;
    if (second && bpp == 4)
        out->again_apart = amt_diff_u8(second.bytes, out->bytes.bytes, second.length, 0, &out->again_worst);
    else if (second)
        out->again_apart = ![second isEqualToData:out->bytes];
    if (second && out->again_apart && getenv("AMT_COMPOSITOR_AGAIN"))
        comp_again_note(name, second, out->bytes, bpp, "the second frame against the last");
    printf("  time %s: first frame %.1f ms, then %.2f ms a frame (median of %d; the slowest %.2f), %d x %d\n", name, out->first_ms,
           out->median_ms, frames - 1, out->worst_ms, CW, CH);
    /* where a frame's time goes: recording it (Core Animation, the driver, Mesa, on this thread), and the rest,
     * which is the card and the wait for it; and on the card's driver, what a frame was made of */
    printf("  cost %s: %.2f ms a frame until the renderer has committed (mean of %d)", name, encode_ms / (frames - 1), frames - 1);
    if (stats0) {
        NSDictionary<NSString *, NSNumber *> *s1 = [(id)t->dev axmStatistics];
        const double n = frames - 1;
#define PER(key) (([s1[key] unsignedLongLongValue] - [stats0[key] unsignedLongLongValue]) / n)

        printf("; a frame: %.0f draws, %.0f sets, %.1f command buffers, %.1f surfaces copied in (%.1f not: unchanged)", PER(@"draws"),
               PER(@"sets"), PER(@"command-buffers"), PER(@"surface-in"), PER(@"surface-in-skipped"));
        /* (the driver reads the clock around its draws only with ARCXE_METAL_TIMES=1: the readings cost a frame time) */
        if (PER(@"ns-draw") > 0)
            printf("; the driver: %.2f ms in draws (of it %.2f in sets), %.2f in commits", PER(@"ns-draw") / 1e6, PER(@"ns-sets") / 1e6,
                   PER(@"ns-commit") / 1e6);
#undef PER
    }
    printf("\n");
    comp_png(name, out->bytes, format);
    return true;
}

/* How far pixel x, y of the frame is from an opaque r, g, b (the worst channel). */
static int comp_far(const struct comp_out *o, unsigned x, unsigned y, unsigned r, unsigned g, unsigned b)
{
    const uint8_t *p = (const uint8_t *)o->bytes.bytes + 4 * ((size_t)y * CW + x);

    return MAX(MAX(abs((int)p[2] - (int)r), abs((int)p[1] - (int)g)), MAX(abs((int)p[0] - (int)b), abs((int)p[3] - 255)));
}

#define PIXEL(o, x, y, r, g, b, tol, what) \
    CHECK(comp_far(o, x, y, r, g, b) <= (tol), "%s: pixel %d,%d is %d,%d,%d within %d (it reads %u,%u,%u,%u)", what, x, y, r, g, b, tol, \
          ((const uint8_t *)(o)->bytes.bytes)[4 * ((size_t)(y) * CW + (x)) + 2], ((const uint8_t *)(o)->bytes.bytes)[4 * ((size_t)(y) * CW + (x)) + 1], \
          ((const uint8_t *)(o)->bytes.bytes)[4 * ((size_t)(y) * CW + (x))], ((const uint8_t *)(o)->bytes.bytes)[4 * ((size_t)(y) * CW + (x)) + 3])

/* How many pixels of the frame are not the opaque colour r, g, b. */
static size_t comp_not(const struct comp_out *o, unsigned r, unsigned g, unsigned b)
{
    const uint8_t *p = o->bytes.bytes;
    size_t n = 0;

    for (size_t i = 0; i < (size_t)CW * CH; i++)
        n += p[4 * i] != b || p[4 * i + 1] != g || p[4 * i + 2] != r;
    return n;
}

/* What every case of a tree that does not change checks and records. `tol`: the tolerance of its record. */
static bool comp_case(struct amt *t, const char *name, CALayer *root, double tol, struct comp_out *o)
{
    char record[96];

    if (!comp_draw(t, name, MTLPixelFormatBGRA8Unorm, root, nil, o))
        return false;
    CHECK(o->bytes.length == (size_t)CW * CH * 4, "%s: Core Animation drew the tree into the texture, %d frames, and it was read back", name,
          o->frames);
    CHECK(o->again && !o->again_apart, "%s: the tree drawn again gives the same %d bytes (%zu differ, by up to %d)", name, CW * CH * 4,
          o->again_apart, o->again_worst);
    snprintf(record, sizeof(record), "compositor.%s", name);
    amt_record(record, 'P', tol, o->bytes.bytes, o->bytes.length);
    return true;
}

/* --- the trees --------------------------------------------------------------------------------------------------- */

static void case_orientation(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(10, 20, 30, 255));

    L(root, 100, 50, 400, 200, C(200, 100, 50, 255));
    L(root, 2000, 1200, 300, 100, C(50, 150, 250, 255));
    if (!comp_case(t, "orientation", root, 0, &o))
        return;
    PIXEL(&o, 300, 150, 200, 100, 50, 0, "orientation: a layer at 100,50 of a flipped root is at the texture's top left");
    PIXEL(&o, 2150, 1250, 50, 150, 250, 0, "orientation: a layer at 2000,1200 is at the bottom right");
    PIXEL(&o, 300, 1290, 10, 20, 30, 0, "orientation: the bottom left is the root's colour");
    PIXEL(&o, 99, 150, 10, 20, 30, 0, "orientation: the pixel left of the layer's edge is the root's");
    PIXEL(&o, 100, 50, 200, 100, 50, 0, "orientation: the layer's first pixel");
    PIXEL(&o, 499, 249, 200, 100, 50, 0, "orientation: the layer's last pixel");
    PIXEL(&o, 500, 250, 10, 20, 30, 0, "orientation: the pixel after the layer's last");
}

static void case_opaque(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(32, 32, 32, 255));

    /* 15 x 8 opaque layers, each over its neighbours to the right and below */
    for (unsigned j = 0; j < 8; j++)
        for (unsigned i = 0; i < 15; i++) {
            CALayer *l = L(root, 40 + i * 165, 30 + j * 172, 220, 230, C(20 + i * 15, 30 + j * 25, 250 - i * 8 - j * 9, 255));

            l.opaque = YES;
        }
    /* three that zPosition puts in another order than the tree */
    L(root, 600, 500, 500, 400, C(250, 250, 0, 255)).zPosition = 3;
    L(root, 800, 600, 500, 400, C(0, 250, 250, 255)).zPosition = 1;
    L(root, 1000, 700, 500, 400, C(250, 0, 250, 255)).zPosition = 2;
    if (!comp_case(t, "opaque", root, 0, &o))
        return;
    PIXEL(&o, 50, 40, 20, 30, 250, 0, "opaque: the first layer where nothing is over it");
    PIXEL(&o, 40 + 165 + 10, 40, 35, 30, 242, 0, "opaque: the second layer over the first");
    PIXEL(&o, 40 + 14 * 165 + 200, 30 + 7 * 172 + 200, 230, 205, 75, 0, "opaque: the last layer");
    PIXEL(&o, 700, 550, 250, 250, 0, 0, "opaque: zPosition 3 alone");
    PIXEL(&o, 900, 650, 250, 250, 0, 0, "opaque: zPosition 3 over zPosition 1, which is later in the tree");
    PIXEL(&o, 1050, 750, 250, 250, 0, 0, "opaque: zPosition 3 over 2 and 1");
    PIXEL(&o, 1200, 950, 250, 0, 250, 0, "opaque: zPosition 2 over 1");
    PIXEL(&o, 850, 950, 0, 250, 250, 0, "opaque: zPosition 1 over the grid");
}

static void case_translucent(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(255, 255, 255, 255));

    L(root, 0, 0, CW, CH / 2, C(0, 0, 0, 255));
    /* colours with alpha over black and over white */
    for (unsigned i = 0; i < 12; i++)
        L(root, 60 + i * 205, 200, 180, 1040, C(i & 1 ? 255 : 0, i & 2 ? 255 : 0, i & 4 ? 255 : 60, 20 + i * 20));
    /* layers with opacity, over each other */
    for (unsigned i = 0; i < 10; i++)
        L(root, 200 + i * 190, 500 + i * 30, 420, 300, C(230 - i * 20, 40 + i * 20, 90, 255)).opacity = 0.25f + 0.07f * i;
    /* a group: two opaque layers over each other in a parent with opacity (drawn as one, then faded) */
    CALayer *group = L(root, 300, 950, 900, 380, NULL);
    group.opacity = 0.5f;
    L(group, 0, 0, 500, 300, C(255, 0, 0, 255));
    L(group, 300, 80, 500, 300, C(0, 0, 255, 255));
    if (!comp_case(t, "translucent", root, 1, &o))
        return;
    /* a colour of alpha a over a ground: colour * a + ground * (1 - a), in the bytes as they are (no linear light) */
    PIXEL(&o, 30, 100, 0, 0, 0, 0, "translucent: black where nothing is over it");
    PIXEL(&o, 30, 1400, 255, 255, 255, 0, "translucent: white where nothing is over it");
    PIXEL(&o, 60 + 5 * 205 + 90, 300, 120, 0, 120, 2, "translucent: magenta of alpha 120 of 255 over black");
    PIXEL(&o, 60 + 11 * 205 + 90, 1200, 255, 255, 71, 2, "translucent: yellow (255, 255, 60) of alpha 240 of 255 over white");
    PIXEL(&o, 900, 1300, 128, 128, 255, 2, "translucent: blue in a group of opacity 0.5 over white");
}

static void case_corners(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(40, 44, 52, 255));

    for (unsigned j = 0; j < 4; j++)
        for (unsigned i = 0; i < 8; i++) {
            CALayer *l = L(root, 60 + i * 310, 50 + j * 345, 270, 300, C(60 + i * 24, 200 - j * 30, 120 + j * 30, j == 3 ? 160 : 255));

            l.cornerRadius = 4 + i * 18 + j * 3;
            if (j == 1) {
                /* a border, and a sublayer that the corners clip */
                l.borderWidth = 1 + i;
                l.borderColor = C(250, 250, 250, 255 - i * 20);
                l.masksToBounds = YES;
                L(l, -30, -30, 160, 160, C(250, 80, 40, 255));
                L(l, 180, 220, 160, 160, C(40, 80, 250, 200));
            } else if (j == 2) {
                l.cornerCurve = kCACornerCurveContinuous;
                l.maskedCorners = (CACornerMask)((i % 15) + 1);
                l.masksToBounds = YES;
                comp_picture(l, 0, 0, 270, 300, (__bridge id)comp_image(135, 150, 1, i));
            } else if (j == 3) {
                /* a sublayer that is not clipped */
                L(l, 200, 240, 100, 90, C(250, 220, 40, 255)).cornerRadius = 45;
            }
        }
    if (!comp_case(t, "corners", root, 2, &o))
        return;
    PIXEL(&o, 60 + 135, 50 + 150, 60, 200, 120, 0, "corners: the middle of the first rounded layer");
    PIXEL(&o, 60, 50, 40, 44, 52, 0, "corners: its corner pixel is cut away");
    PIXEL(&o, 61 + 7 * 310, 51, 40, 44, 52, 0, "corners: so is the one of radius 130");
}

static void case_shadows(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(236, 236, 240, 255));

    for (unsigned j = 0; j < 3; j++)
        for (unsigned i = 0; i < 6; i++) {
            CALayer *l = L(root, 110 + i * 410, 90 + j * 460, 280, 300, C(250, 250, 250, 255));

            l.shadowColor = C(j == 2 ? 200 : 0, 0, j == 2 ? 60 : 0, 255);
            l.shadowOpacity = 0.3f + 0.1f * i;
            l.shadowRadius = 2 + i * 9;
            l.shadowOffset = CGSizeMake(i * 3.0, 4 + i * 6.0);
            if (j >= 1)
                l.cornerRadius = 12 + i * 6;
            if (j == 1 && (i & 1)) {
                CGPathRef path = CGPathCreateWithEllipseInRect(CGRectMake(-20, 260, 320, 60), NULL);

                l.shadowPath = path;
                CGPathRelease(path);
            }
            if (j == 2 && i >= 3) {
                /* no colour of its own: the shadow is the shadow of what the layer holds */
                l.backgroundColor = NULL;
                l.contents = (__bridge id)comp_image(140, 150, i == 3 ? 3 : 2, i);
            }
        }
    if (!comp_case(t, "shadows", root, 2, &o))
        return;
    PIXEL(&o, 110 + 140, 90 + 150, 250, 250, 250, 0, "shadows: a layer over its own shadow");
    PIXEL(&o, 20, 20, 236, 236, 240, 0, "shadows: far from any shadow, the ground");
    CHECK(comp_far(&o, 110 + 5 * 410 + 140, 90 + 300 + 40, 236, 236, 240) > 20, "shadows: under the last layer of the first row the ground is darker "
          "(%d from the ground's colour)", comp_far(&o, 110 + 5 * 410 + 140, 90 + 300 + 40, 236, 236, 240));
}

static void case_masks(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(24, 28, 36, 255));

    for (unsigned i = 0; i < 8; i++) {
        CALayer *l = comp_picture(root, 60 + (i % 4) * 630, 50 + (i / 4) * 700, 570, 640, (__bridge id)comp_image(285, 320, i & 1 ? 1 : 0, i));

        if (i < 3) {
            CAShapeLayer *m = [CAShapeLayer layer];
            CGMutablePathRef path = CGPathCreateMutable();

            m.frame = l.bounds;
            if (i == 0)
                CGPathAddEllipseInRect(path, NULL, CGRectMake(30, 60, 510, 520));
            else if (i == 1)
                CGPathAddRoundedRect(path, NULL, CGRectMake(40, 40, 490, 560), 90, 120);
            else {
                CGPathMoveToPoint(path, NULL, 285, 20);
                CGPathAddLineToPoint(path, NULL, 550, 620);
                CGPathAddLineToPoint(path, NULL, 20, 240);
                CGPathAddLineToPoint(path, NULL, 550, 240);
                CGPathAddLineToPoint(path, NULL, 20, 620);
                CGPathCloseSubpath(path);
            }
            m.path = path;
            m.fillColor = C(0, 0, 0, 255);
            CGPathRelease(path);
            l.mask = m;
        } else if (i < 6) {
            CAGradientLayer *m = [CAGradientLayer layer];

            m.frame = l.bounds;
            m.colors = @[ (__bridge id)C(0, 0, 0, 255), (__bridge id)C(0, 0, 0, 0), (__bridge id)C(0, 0, 0, 200) ];
            m.startPoint = CGPointMake(0, i == 4 ? 0.5 : 0);
            m.endPoint = CGPointMake(1, i == 4 ? 0.5 : 1);
            if (i == 5)
                m.type = kCAGradientLayerRadial, m.startPoint = CGPointMake(0.5, 0.5), m.endPoint = CGPointMake(1, 1);
            l.mask = m;
        } else if (i == 6) {
            CALayer *m = [CALayer layer];

            m.frame = l.bounds;
            m.contents = (__bridge id)comp_image(95, 107, 2, 77);
            m.magnificationFilter = kCAFilterNearest;
            l.mask = m;
        } else {
            /* a mask whose own mask cuts it */
            CALayer *m = [CALayer layer], *mm = [CALayer layer];

            m.frame = l.bounds;
            m.backgroundColor = C(0, 0, 0, 255);
            m.cornerRadius = 80;
            mm.frame = CGRectMake(0, 0, 400, 640);
            mm.backgroundColor = C(0, 0, 0, 255);
            m.mask = mm;
            l.mask = m;
        }
    }
    if (!comp_case(t, "masks", root, 2, &o))
        return;
    PIXEL(&o, 62, 52, 24, 28, 36, 0, "masks: outside the ellipse the ground shows");
    CHECK(comp_far(&o, 60 + 285, 50 + 320, 24, 28, 36) > 20, "masks: inside the ellipse the picture shows");
    PIXEL(&o, 60 + 3 * 630 + 500, 50 + 700 + 320, 24, 28, 36, 0, "masks: the part a mask's own mask cuts away");
}

static void case_gradients(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(0, 0, 0, 255));

    for (unsigned i = 0; i < 8; i++) {
        CAGradientLayer *g = [CAGradientLayer layer];

        g.frame = CGRectMake(40 + (i % 4) * 630, 40 + (i / 4) * 700, 590, 660);
        g.colors = @[ (__bridge id)C(250, 40, 40, 255), (__bridge id)C(250, 230, 40, i == 3 ? 0 : 255), (__bridge id)C(40, 200, 80, 255),
                      (__bridge id)C(40, 60, 240, 255) ];
        if (i & 1)
            g.locations = @[ @0, @0.2, @0.7, @1 ];
        g.startPoint = CGPointMake(i == 2 ? 0 : 0.5, i == 2 ? 0.5 : 0);
        g.endPoint = CGPointMake(i == 2 ? 1 : i == 1 ? 1 : 0.5, i == 2 ? 0.5 : 1);
        if (i == 4 || i == 5) {
            g.type = kCAGradientLayerRadial;
            g.startPoint = CGPointMake(0.5, 0.5);
            g.endPoint = CGPointMake(i == 4 ? 1 : 0.9, i == 4 ? 1 : 0.7);
        } else if (i >= 6) {
            g.type = kCAGradientLayerConic;
            g.startPoint = CGPointMake(0.5, 0.5);
            g.endPoint = CGPointMake(0.5, 0);
            if (i == 7)
                g.cornerRadius = 295;
        }
        [root addSublayer:g];
    }
    if (!comp_case(t, "gradients", root, 2, &o))
        return;
    PIXEL(&o, 40 + 295, 41, 250, 40, 40, 3, "gradients: an axial gradient begins with its first colour");
    PIXEL(&o, 40 + 295, 40 + 658, 40, 60, 240, 3, "gradients: and ends with its last");
    PIXEL(&o, 10, 10, 0, 0, 0, 0, "gradients: the ground");
}

static void case_shapes(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(250, 250, 250, 255));

    for (unsigned i = 0; i < 12; i++) {
        CAShapeLayer *s = [CAShapeLayer layer];
        CGMutablePathRef path = CGPathCreateMutable();
        const CGFloat w = 580, h = 430;

        s.frame = CGRectMake(40 + (i % 4) * 630, 30 + (i / 4) * 470, w, h);
        switch (i % 4) {
        case 0:
            CGPathAddEllipseInRect(path, NULL, CGRectMake(20, 20, w - 40, h - 40));
            break;
        case 1:
            CGPathAddRoundedRect(path, NULL, CGRectMake(20, 20, w - 40, h - 40), 30 + i * 5, 30 + i * 5);
            break;
        case 2:
            CGPathMoveToPoint(path, NULL, 20, h - 20);
            CGPathAddCurveToPoint(path, NULL, w / 3, -80, 2 * w / 3, h + 80, w - 20, 20);
            CGPathAddLineToPoint(path, NULL, w - 20, h - 20);
            CGPathCloseSubpath(path);
            break;
        default:
            for (int k = 0; k < 7; k++) {
                const CGFloat x = 30 + k * (w - 60) / 6;

                if (!k)
                    CGPathMoveToPoint(path, NULL, x, k & 1 ? 30 : h - 30);
                else
                    CGPathAddLineToPoint(path, NULL, x, k & 1 ? 30 : h - 30);
            }
            break;
        }
        s.path = path;
        CGPathRelease(path);
        s.fillColor = i % 4 == 3 ? NULL : C(40 + i * 15, 120, 220 - i * 12, i >= 8 ? 140 : 255);
        s.strokeColor = C(20, 20, 20, 255);
        s.lineWidth = 1 + (i / 4) * 5 + (i % 4 == 3 ? 6 : 0);
        s.lineJoin = i & 1 ? kCALineJoinRound : kCALineJoinMiter;
        s.lineCap = i & 2 ? kCALineCapRound : kCALineCapButt;
        if (i >= 4 && i < 8)
            s.lineDashPattern = @[ @(18 + i), @9 ];
        if (i >= 8)
            s.fillRule = kCAFillRuleEvenOdd;
        [root addSublayer:s];
    }
    if (!comp_case(t, "shapes", root, 2, &o))
        return;
    PIXEL(&o, 40 + 290, 30 + 215, 40, 120, 220, 0, "shapes: the middle of a filled ellipse");
    PIXEL(&o, 5, 5, 250, 250, 250, 0, "shapes: the ground");
}

static NSString *const g_paragraph =
    @"The quick brown fox jumps over the lazy dog. Pack my box with five dozen liquor jugs. How vexingly quick daft zebras "
     "jump! Sphinx of black quartz, judge my vow. 0123456789 (){}[]<>+-*/=.,;:!? The five boxing wizards jump quickly.";

static void case_text(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(255, 255, 255, 255));

    L(root, CW / 2, 0, CW / 2, CH, C(30, 30, 34, 255));
    for (unsigned i = 0; i < 12; i++) {
        const CGFloat size = 9 + i * 3;

        comp_text(root, 30, 20 + i * (20 + i * 4.2), CW / 2 - 60, size * 1.4, g_paragraph, @"Helvetica", size, C(0, 0, 0, 255));
        comp_text(root, CW / 2 + 30, 20 + i * (20 + i * 4.2), CW / 2 - 60, size * 1.4, g_paragraph, @"Menlo-Regular", size,
                  C(255, 255, 255, 255 - i * 12));
    }
    comp_text(root, 30, 700, 900, 700, [NSString stringWithFormat:@"%@ %@ %@ %@", g_paragraph, g_paragraph, g_paragraph, g_paragraph], @"Helvetica",
              22, C(20, 40, 160, 255));
    CATextLayer *centred = comp_text(root, CW / 2 + 30, 700, 900, 700, [NSString stringWithFormat:@"%@ %@", g_paragraph, g_paragraph], @"Times-Roman",
                                     34, C(255, 220, 120, 255));
    centred.alignmentMode = kCAAlignmentCenter;
    centred.transform = CATransform3DMakeRotation(-0.05, 0, 0, 1);
    if (!comp_case(t, "text", root, 2, &o))
        return;
    size_t dark = 0;
    for (unsigned y = 0; y < CH; y++)
        for (unsigned x = 0; x < CW / 2; x++)
            dark += comp_far(&o, x, y, 255, 255, 255) != 0;
    CHECK(dark > 20000, "text: the white half holds text (%zu pixels that are not white)", dark);
    PIXEL(&o, 5, 5, 255, 255, 255, 0, "text: the margin is white");
}

static void case_transforms(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(20, 24, 28, 255));
    CGImageRef picture = comp_image(160, 120, 1, 9);

    for (unsigned i = 0; i < 10; i++) {
        CALayer *l = comp_picture(root, 80 + (i % 5) * 500, 60 + (i / 5) * 330, 320, 240, (__bridge id)picture);

        l.transform = i < 5 ? CATransform3DMakeRotation(0.13 * (i + 1), 0, 0, 1)
                            : CATransform3DScale(CATransform3DMakeRotation(-0.2 * (i - 4), 0, 0, 1), 0.5 + 0.2 * (i - 5), 1.3 - 0.15 * (i - 5), 1);
        l.allowsEdgeAntialiasing = (i & 1) != 0;
        l.borderWidth = 2;
        l.borderColor = C(250, 250, 250, 255);
    }
    /* a perspective: layers turned about x and y in a parent that gives depth; zPosition decides who is in front */
    CALayer *stage = L(root, 0, 720, CW, 720, C(36, 40, 48, 255));
    CATransform3D depth = CATransform3DIdentity;
    depth.m34 = -1.0 / 900;
    stage.sublayerTransform = depth;
    for (unsigned i = 0; i < 8; i++) {
        CALayer *l = comp_picture(stage, 100 + i * 300, 200, 360, 320, (__bridge id)picture);

        l.transform = CATransform3DMakeRotation(0.2 + 0.17 * i, i & 1, !(i & 1), 0);
        l.zPosition = (i * 5) % 8 * 20.0;
        l.doubleSided = i != 6;
        l.backgroundColor = C(200, 60, 60, 255);
        l.allowsEdgeAntialiasing = YES;
    }
    if (!comp_case(t, "transforms", root, 2, &o))
        return;
    PIXEL(&o, 10, 10, 20, 24, 28, 0, "transforms: the ground");
    PIXEL(&o, 10, 1430, 36, 40, 48, 0, "transforms: the stage");
}

static void case_images(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(90, 90, 96, 255));
    CGImageRef small = comp_image(96, 64, 1, 3), big = comp_image(1024, 768, 0, 5), holes = comp_image(200, 200, 2, 11);
    NSArray<NSString *> *gravities = @[ kCAGravityCenter, kCAGravityTop, kCAGravityBottomLeft, kCAGravityResize, kCAGravityResizeAspect,
                                        kCAGravityResizeAspectFill, kCAGravityRight, kCAGravityTopRight ];

    for (unsigned i = 0; i < 8; i++) {
        CALayer *l = comp_picture(root, 40 + i * 315, 30, 290, 220, (__bridge id)small);

        l.contentsGravity = gravities[i];
        l.backgroundColor = C(30, 30, 30, 255);
        l.masksToBounds = (i & 1) != 0;
        l.magnificationFilter = i >= 4 ? kCAFilterNearest : kCAFilterLinear;
    }
    for (unsigned i = 0; i < 6; i++) {
        /* a part of the picture, and nine parts: the corners as they are, the sides stretched */
        CALayer *l = comp_picture(root, 40 + i * 420, 290, 390, 300, (__bridge id)small);

        if (i < 3)
            l.contentsRect = CGRectMake(0.1 * i, 0.2, 0.5, 0.3 + 0.2 * i);
        else
            l.contentsCenter = CGRectMake(0.25, 0.25, 0.5, 0.25 * (i - 2));
        l.magnificationFilter = i & 1 ? kCAFilterNearest : kCAFilterLinear;
    }
    for (unsigned i = 0; i < 9; i++) {
        /* scaled down, further and further: with the three minification filters */
        const CGFloat w = 600 / (1 + i * 0.9), h = 450 / (1 + i * 0.9);
        CALayer *l = comp_picture(root, 40 + i * 270, 640, w, h, (__bridge id)big);

        l.minificationFilter = i % 3 == 0 ? kCAFilterLinear : i % 3 == 1 ? kCAFilterTrilinear : kCAFilterNearest;
        l.minificationFilterBias = i == 7 ? 0.5f : 0;
    }
    for (unsigned i = 0; i < 5; i++) {
        CALayer *l = comp_picture(root, 60 + i * 500, 1120, 440, 290, (__bridge id)holes);

        l.opacity = 1.0f - 0.15f * i;
        l.backgroundColor = i & 1 ? C(250, 250, 250, 255) : NULL;
        l.contentsScale = 1 + i;
        l.contentsGravity = i >= 3 ? kCAGravityCenter : kCAGravityResize;
    }
    if (!comp_case(t, "images", root, 2, &o))
        return;
    PIXEL(&o, 5, 5, 90, 90, 96, 0, "images: the ground");
    PIXEL(&o, 40 + 145, 30 + 110, 230, 217, 60, 2, "images: the middle of the picture laid in the middle of a layer (a light square)");
}

static void case_iosurface(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(18, 18, 22, 255));
    uint8_t ground[3], tri[3];
    double edge;

    /* six surfaces the CPU filled, of sizes whose rows the surface pads, shown at their size and scaled */
    static const struct { unsigned w, h; } sizes[6] = { { 640, 480 }, { 641, 333 }, { 1, 1 }, { 100, 100 }, { 1280, 720 }, { 333, 211 } };
    for (unsigned i = 0; i < 6; i++) {
        IOSurfaceRef s = comp_surface_filled(sizes[i].w, sizes[i].h, i & 1, i);
        CALayer *l;

        NEEDV(s, "iosurface: a surface of %u x %u, filled", sizes[i].w, sizes[i].h);
        l = comp_picture(root, 30 + (i % 3) * 850, 20 + (i / 3) * 500, i == 4 ? 640 : MAX(sizes[i].w, 60u), i == 4 ? 360 : MAX(sizes[i].h, 60u),
                         (__bridge id)s);
        l.magnificationFilter = kCAFilterNearest;
    }
    /* three the device drew, as a window's owner draws its window */
    for (unsigned i = 0; i < 3; i++) {
        IOSurfaceRef s = comp_surface(600 + i * 111, 360, false);

        NEEDV(s && client_draw(t, s, 40 + i, "iosurface: the device draws into a surface"), "iosurface: a surface the device drew");
        comp_picture(root, 40 + i * 840, 1040, 600 + i * 111, 360, (__bridge id)s);
    }
    if (!comp_case(t, "iosurface", root, 1, &o))
        return;
    /* surface 0 is the wallpaper pattern at its own size: its pixels are the pattern's bytes */
    {
        static uint8_t want[4 * 640 * 480];
        size_t bad = 0;

        comp_fill(want, 640, 480, 4 * 640, 0, 0);
        for (unsigned y = 0; y < 480; y++) {
            const uint8_t *got = (const uint8_t *)o.bytes.bytes + 4 * ((size_t)(20 + y) * CW + 30), *row = want + (size_t)y * 4 * 640;

            for (unsigned x = 0; x < 640; x++)
                bad += abs(got[4 * x] - row[4 * x]) > 1 || abs(got[4 * x + 1] - row[4 * x + 1]) > 1 || abs(got[4 * x + 2] - row[4 * x + 2]) > 1;
        }
        CHECK(!bad, "iosurface: a surface the CPU filled, shown at its size, is the surface's bytes within 1 (%zu of 307200 pixels are not)", bad);
    }
    client_colours(40, ground, tri);
    CHECK(!client_inside(5, 5, 600, 360, &edge) && client_inside(300, 200, 600, 360, &edge), "iosurface: (the test's own triangle)");
    PIXEL(&o, 40 + 5, 1040 + 5, ground[0], ground[1], ground[2], 1, "iosurface: the ground of a surface the device drew");
    PIXEL(&o, 40 + 300, 1040 + 200, tri[0], tri[1], tri[2], 1, "iosurface: the triangle the device drew into it");
    client_colours(42, ground, tri);
    PIXEL(&o, 40 + 2 * 840 + 400, 1040 + 200, tri[0], tri[1], tri[2], 1, "iosurface: the triangle in the third such surface");
}

/* The luma and the two chroma values of the test frame at x, y of w x h (video range). */
static void video_ycbcr(size_t x, size_t y, size_t w, size_t h, int out[3])
{
    out[0] = (int)(16 + 219 * x / w) - ((((x / 32) + (y / 32)) & 1) ? 12 : 0);
    out[1] = (int)(16 + 224 * (2 * (y / 2)) / h);
    out[2] = (int)(240 - 224 * (2 * (x / 2)) / w);
}

/* The same as red, green and blue by BT.709's matrix, each 0 to 1, still in the frame's own transfer curve. */
static void video_rgb(size_t x, size_t y, size_t w, size_t h, double rgb[3])
{
    int v[3];

    video_ycbcr(x, y, w, h, v);
    const double l = 1.16438 * (v[0] - 16), cb = v[1] - 128, cr = v[2] - 128;
    rgb[0] = MIN(MAX((l + 1.79274 * cr) / 255, 0.0), 1.0);
    rgb[1] = MIN(MAX((l - 0.21325 * cb - 0.53291 * cr) / 255, 0.0), 1.0);
    rgb[2] = MIN(MAX((l + 2.11240 * cb) / 255, 0.0), 1.0);
}

/*
 * A two-plane 4:2:0 surface, video range, BT.709's matrix and primaries: luma a ramp across, chroma a ramp each
 * way. `bt709_curve`: tagged with BT.709's transfer function, as a video frame is; else with sRGB's, which is the
 * target's, so that the picture is the matrix alone and no system's choice of a curve for BT.709 is in it.
 */
static IOSurfaceRef comp_video_surface(size_t w, size_t h, bool bt709_curve)
{
    CVPixelBufferRef pb = NULL;
    NSDictionary *attrs = @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{} };

    if (CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, (__bridge CFDictionaryRef)attrs, &pb) != kCVReturnSuccess)
        return NULL;
    CVBufferSetAttachment(pb, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey,
                          bt709_curve ? kCVImageBufferTransferFunction_ITU_R_709_2 : kCVImageBufferTransferFunction_sRGB,
                          kCVAttachmentMode_ShouldPropagate);
    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *chroma = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    const size_t lrow = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), crow = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    int v[3];
    for (size_t y = 0; y < h; y++)
        for (size_t x = 0; x < w; x++) {
            video_ycbcr(x, y, w, h, v);
            luma[y * lrow + x] = (uint8_t)v[0];
            if (!(x & 1) && !(y & 1) && x / 2 < w / 2 && y / 2 < h / 2) {
                chroma[(y / 2) * crow + x] = (uint8_t)v[1];
                chroma[(y / 2) * crow + x + 1] = (uint8_t)v[2];
            }
        }
    CVPixelBufferUnlockBaseAddress(pb, 0);
    IOSurfaceRef s = CVPixelBufferGetIOSurface(pb);
    if (s)
        [g_keep addObject:(__bridge id)s];
    [g_keep addObject:(__bridge_transfer id)pb];
    return s;
}

static double comp_srgb_encode(double l)
{
    return l <= 0.0031308 ? 12.92 * l : 1.055 * pow(l, 1 / 2.4) - 0.055;
}

/*
 * How many of a grid of pixels of the 1920 x 1080 frame shown at 320, 20 are further than `tol` from what the
 * frame's values give through `curve`: 0 the values as they are (a frame tagged sRGB on an sRGB target), 1 BT.709's
 * own curve undone and sRGB's applied, 2 a power of 2.4 undone and sRGB's applied.
 */
static unsigned video_apart(const struct comp_out *o, int curve, int tol, int *worst)
{
    unsigned bad = 0;

    *worst = 0;
    for (unsigned y = 40; y < 1080 - 40; y += 40)
        for (unsigned x = 40; x < 1920 - 40; x += 40) {
            /* (the middle of a block of 2 x 2 that shares its chroma, away from the squares' edges) */
            const unsigned sx = x + 9, sy = y + 9;
            const uint8_t *p = (const uint8_t *)o->bytes.bytes + 4 * ((size_t)(20 + sy) * CW + 320 + sx);
            double rgb[3];
            int far = 0;

            video_rgb(sx, sy, 1920, 1080, rgb);
            for (int c = 0; c < 3; c++) {
                double v = rgb[c];

                if (curve == 1)
                    v = comp_srgb_encode(v < 0.081 ? v / 4.5 : pow((v + 0.099) / 1.099, 1 / 0.45));
                else if (curve == 2)
                    v = comp_srgb_encode(pow(v, 2.4));
                /* (a value the matrix puts outside 0 to 1 is cut off there, and how is the system's: not judged) */
                if (rgb[c] <= 0.004 || rgb[c] >= 0.996)
                    continue;
                far = MAX(far, abs((int)p[2 - c] - (int)lround(v * 255)));
            }
            *worst = MAX(*worst, far);
            bad += far > tol;
        }
    return bad;
}

static void case_video(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(0, 0, 0, 255));
    IOSurfaceRef a = comp_video_surface(1920, 1080, false), b = comp_video_surface(640, 360, false);
    int worst = 0;

    NEEDV(a && b, "video: two 4:2:0 surfaces");
    comp_picture(root, 320, 20, 1920, 1080, (__bridge id)a);
    comp_picture(root, 40, 1120, 480, 270, (__bridge id)b);
    comp_picture(root, 600, 1120, 1280, 300, (__bridge id)b).cornerRadius = 40;
    root.sublayers.lastObject.masksToBounds = YES;
    if (!comp_case(t, "video", root, 3, &o))
        return;
    PIXEL(&o, 5, 5, 0, 0, 0, 0, "video: the ground");
    const unsigned bad = video_apart(&o, 0, 3, &worst);
    CHECK(!bad, "video: a 4:2:0 frame (two planes, video range, BT.709's matrix, sRGB's curve) shown at its size is its values through "
          "the matrix, within 3 at 1,150 places (%u are not, the furthest by %d)", bad, worst);
}

/*
 * The same frame tagged with BT.709's transfer function, as video is. Core Animation then converts to the target's
 * sRGB curve, and with which curve it undoes BT.709's is the system's choice, made on the CPU: macOS 26's takes
 * BT.709's own, macOS 27's a power of 2.4 (seen on the two test machines). The check takes either; the record is
 * compared as a difference that is known and is not the device's.
 */
static void case_video709(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(0, 0, 0, 255));
    IOSurfaceRef a = comp_video_surface(1920, 1080, true);
    int worst_own = 0, worst_power = 0;

    NEEDV(a, "video709: a 4:2:0 surface");
    comp_picture(root, 320, 20, 1920, 1080, (__bridge id)a);
    if (!comp_case(t, "video709", root, 3, &o))
        return;
    const unsigned own = video_apart(&o, 1, 4, &worst_own), power = video_apart(&o, 2, 4, &worst_power);
    CHECK(!own || !power, "video709: a frame tagged BT.709 is its values through the matrix and one of two curves, within 4 at 1,150 places "
          "(BT.709's own curve undone: %u are not, the furthest by %d; a power of 2.4 undone: %u, by %d)", own, worst_own, power, worst_power);
    amt_note("video709: this system's Core Animation undoes %s", !own ? "BT.709's own curve" : "a power of 2.4");
}

static void case_filters(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(128, 128, 128, 255));
    CGImageRef picture = comp_image(280, 200, 0, 2);
    const float matrix[20] = { 0.3f, 0.6f, 0.1f, 0, 0,  0.2f, 0.2f, 0.6f, 0, 0.05f,  0.9f, 0, 0.1f, 0, 0,  0, 0, 0, 1, 0 };
    NSArray *filters = @[
        @[ @"gaussianBlur", @{ @"inputRadius" : @4 } ],
        @[ @"gaussianBlur", @{ @"inputRadius" : @30 } ],
        @[ @"gaussianBlur", @{ @"inputRadius" : @12, @"inputNormalizeEdges" : @YES } ],
        @[ @"colorSaturate", @{ @"inputAmount" : @2.5 } ],
        @[ @"colorSaturate", @{ @"inputAmount" : @0 } ],
        @[ @"colorBrightness", @{ @"inputAmount" : @0.3 } ],
        @[ @"colorContrast", @{ @"inputAmount" : @1.8 } ],
        @[ @"colorInvert", @{} ],
        @[ @"colorMonochrome", @{ @"inputAmount" : @1, @"inputBias" : @0.1 } ],
        @[ @"colorHueRotate", @{ @"inputAngle" : @2.0 } ],
        @[ @"colorMatrix", @{ @"inputColorMatrix" : [NSValue valueWithBytes:matrix objCType:"{CAColorMatrix=ffffffffffffffffffff}"] } ],
        @[ @"multiplyColor", @{ @"inputColor" : (__bridge id)C(255, 160, 80, 255) } ],
        @[ @"luminanceToAlpha", @{} ],
        @[ @"vibrantDark", @{} ],
        @[ @"vibrantLight", @{} ],
        @[ @"bias", @{ @"inputAmount" : @0.3 } ],
    ];
    NSArray<NSString *> *blends = @[ @"multiplyBlendMode", @"screenBlendMode", @"overlayBlendMode", @"darkenBlendMode", @"lightenBlendMode",
                                     @"colorDodgeBlendMode", @"colorBurnBlendMode", @"softLightBlendMode", @"hardLightBlendMode",
                                     @"differenceBlendMode", @"exclusionBlendMode", @"plusD", @"plusL", @"destOut", @"sourceAtop", @"xor" ];
    unsigned made = 0;

    for (unsigned i = 0; i < filters.count; i++) {
        id f = comp_filter(filters[i][0], filters[i][1]);
        CALayer *l = comp_picture(root, 30 + (i % 8) * 316, 20 + (i / 8) * 240, 280, 200, (__bridge id)picture);

        if (f) {
            l.filters = @[ f ];
            made++;
        }
    }
    if (!made) {
        amt_skip("filters: this system's Core Animation has no CAFilter");
        return;
    }
    /*
     * Blend modes: a picture laid over stripes, each with one mode. The first eight on the renderer's own target;
     * the other eight in a group that is flattened first (the last three leave pixels that are not opaque, which a
     * group may hold and a screen may not: on its own target Apple's device shows such a pixel magenta, the card
     * empty, and no desktop has one).
     */
    CALayer *group_of_blends = L(root, 0, 760, CW, 240, NULL);
    group_of_blends.shouldRasterize = YES;
    for (unsigned i = 0; i < 12; i++) {
        L(i < 6 ? root : group_of_blends, 0, i < 6 ? 520 + i * 40 : (i - 6) * 40, CW, 20, C(i * 20, 255 - i * 20, 128, 255));
    }
    for (unsigned i = 0; i < blends.count; i++) {
        CALayer *l = comp_picture(i < 8 ? root : group_of_blends, 30 + (i % 8) * 316, i < 8 ? 530 : 10, 280, 200, (__bridge id)picture);

        l.compositingFilter = blends[i];
    }
    /* two filters in a row on a layer with sublayers, and a filter on a layer under a mask */
    CALayer *group = L(root, 60, 1040, 900, 360, C(30, 60, 120, 255));
    comp_picture(group, 40, 40, 400, 280, (__bridge id)picture);
    L(group, 300, 100, 500, 200, C(250, 200, 40, 200)).cornerRadius = 30;
    group.filters = @[ comp_filter(@"gaussianBlur", @{ @"inputRadius" : @6 }), comp_filter(@"colorSaturate", @{ @"inputAmount" : @1.6 }) ];
    CALayer *masked = comp_picture(root, 1100, 1040, 900, 360, (__bridge id)picture);
    masked.filters = @[ comp_filter(@"gaussianBlur", @{ @"inputRadius" : @10 }) ];
    masked.cornerRadius = 100;
    masked.masksToBounds = YES;
    if (!comp_case(t, "filters", root, 3, &o))
        return;
    PIXEL(&o, 2540, 1420, 128, 128, 128, 0, "filters: the ground");
}

/*
 * A blur whose radius a mask picture gives per pixel (what a toolbar that fades into its content is made of). Core
 * Animation has a way of its own for it on a GPU of Apple's (a kernel over a tile's imageblocks); elsewhere it must
 * take another, or the process ends where the kernel's pipeline is asked for.
 */
static void case_variable_blur(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(0, 0, 0, 255));
    CGImageRef picture = comp_image(640, 360, 0, 6);
    /* the mask: opaque black whose alpha falls from one edge to the other */
    NSMutableData *ramp = [NSMutableData dataWithLength:256 * 4];
    uint8_t *r = ramp.mutableBytes;
    for (unsigned i = 0; i < 256; i++)
        r[4 * i + 3] = (uint8_t)i;
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)ramp);
    CGImageRef mask = CGImageCreate(256, 1, 8, 32, 256 * 4, comp_srgb(), kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little, provider, NULL,
                                    true, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
    [g_keep addObject:(__bridge_transfer id)mask];
    unsigned made = 0;

    for (unsigned i = 0; i < 4; i++) {
        id f = comp_filter(@"variableBlur", @{ @"inputRadius" : @(8 + 12 * i), @"inputMaskImage" : (__bridge id)mask,
                                                @"inputNormalizeEdges" : @(i & 1) });
        CALayer *l = comp_picture(root, 40 + (i % 2) * 1260, 30 + (i / 2) * 700, 1220, 660, (__bridge id)picture);

        if (f) {
            l.filters = @[ f ];
            made++;
        }
    }
    if (!made) {
        amt_skip("variable_blur: this system's Core Animation has no CAFilter");
        return;
    }
    if (!comp_case(t, "variable_blur", root, 3, &o))
        return;
    PIXEL(&o, 5, 5, 0, 0, 0, 0, "variable_blur: the ground");
    CHECK(comp_not(&o, 0, 0, 0) > (size_t)CW * CH / 2, "variable_blur: the four pictures are there");
}

static void case_backdrop(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(0, 0, 0, 255));

    comp_picture(root, 0, 0, CW, CH, (__bridge id)comp_image(CW / 2, CH / 2, 0, 1));
    for (unsigned i = 0; i < 14; i++)
        L(root, 100 + i * 170, 100 + (i * 331) % 1100, 220, 220, C(250 - i * 15, 40 + i * 14, (i * 77) % 255, 255)).cornerRadius = i * 8;
    static const struct { double x, y, w, h, radius, sat, corner; } panes[] = {
        { 0, 0, CW, 50, 30, 1.8, 0 },                   /* a menu bar */
        { 200, 300, 500, 900, 20, 1.5, 0 },             /* a sidebar */
        { 900, 200, 700, 500, 6, 1.0, 24 },
        { 1700, 150, 700, 400, 60, 2.2, 40 },
        { 760, 1250, 1040, 150, 40, 1.8, 40 },          /* a dock */
        { 1500, 700, 800, 500, 12, 0.0, 0 },            /* blurred and without colour */
    };
    for (unsigned i = 0; i < COUNT_OF(panes); i++) {
        CALayer *b = comp_backdrop(root, panes[i].x, panes[i].y, panes[i].w, panes[i].h, panes[i].radius, panes[i].sat);

        if (!b) {
            amt_skip("backdrop: this system's Core Animation has no CABackdropLayer");
            return;
        }
        b.cornerRadius = panes[i].corner;
        b.masksToBounds = YES;
        /* the tint a material lays over what it blurred, and something on the pane */
        L(b, 0, 0, panes[i].w, panes[i].h, C(246, 246, 246, i & 1 ? 150 : 90));
        comp_text(b, 20, 12, panes[i].w - 40, 30, @"File  Edit  View  Go  Window  Help", @"Helvetica", 20, C(0, 0, 0, 220));
    }
    if (!comp_case(t, "backdrop", root, 3, &o))
        return;
    CHECK(comp_not(&o, 0, 0, 0) > (size_t)CW * CH * 9 / 10, "backdrop: the picture fills the frame");
}

static void case_rasterize(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(210, 214, 220, 255));
    CGImageRef picture = comp_image(200, 150, 1, 4);

    for (unsigned i = 0; i < 8; i++) {
        CALayer *g = L(root, 60 + (i % 4) * 630, 60 + (i / 4) * 680, 560, 600, C(250, 250, 250, 255));

        g.cornerRadius = 30;
        g.borderWidth = 3;
        g.borderColor = C(60, 60, 60, 255);
        comp_picture(g, 40, 40, 300, 225, (__bridge id)picture);
        L(g, 200, 180, 300, 300, C(220, 40, 60, 255)).cornerRadius = 150;
        comp_text(g, 30, 500, 500, 80, @"Rasterized or not, the same picture", @"Helvetica", 26, C(0, 0, 0, 255));
        g.shadowOpacity = 0.5f;
        g.shadowRadius = 14;
        g.shadowOffset = CGSizeMake(0, 8);
        g.shouldRasterize = (i & 1) != 0;
        g.rasterizationScale = i == 3 ? 0.5 : 1;
        g.opacity = i >= 4 ? 0.6f : 1;
        g.allowsGroupOpacity = i < 6;
        if (i == 7)
            g.transform = CATransform3DMakeRotation(0.1, 0, 0, 1);
    }
    if (!comp_case(t, "rasterize", root, 2, &o))
        return;
    PIXEL(&o, 5, 5, 210, 214, 220, 0, "rasterize: the ground");
    PIXEL(&o, 60 + 520, 60 + 300, 250, 250, 250, 0, "rasterize: a group's own colour");
}

static void case_many(struct amt *t)
{
    struct comp_out o;
    CALayer *root = comp_root(C(12, 12, 16, 255));
    CGImageRef icon = comp_image(32, 32, 3, 5);

    for (unsigned j = 0; j < 40; j++)
        for (unsigned i = 0; i < 60; i++) {
            const uint32_t n = comp_hash(i, j, 7);
            CALayer *l = L(root, 8 + i * 42.5, 6 + j * 35.8, 38, 32, C(n & 255, (n >> 8) & 255, (n >> 16) & 255, (n >> 24) % 3 ? 255 : 150));

            switch (n % 5) {
            case 0: l.cornerRadius = 8; break;
            case 1: l.borderWidth = 2; l.borderColor = C(255, 255, 255, 255); break;
            case 2: l.contents = (__bridge id)icon; break;
            case 3: l.opacity = 0.7f; l.cornerRadius = 16; break;
            default: break;
            }
        }
    if (!comp_case(t, "many", root, 2, &o))
        return;
    PIXEL(&o, 2, 2, 12, 12, 16, 0, "many: the ground");
    CHECK(root.sublayers.count == 2400, "many: 2,400 layers in the tree");
}

/*
 * A desktop. `moving` (if not NULL) is given the window that case "motion" moves.
 * What is in it: a wallpaper; a menu bar and a dock that blur it; four windows, each with a shadow, rounded
 * corners, a title bar with its three buttons and a title; in them a surface the device drew, a page of text, a
 * sidebar that blurs what is behind the window, a grid of pictures; a menu over one of them; a pointer.
 */
static CALayer *comp_desktop(struct amt *t, CALayer **moving)
{
    CALayer *root = comp_root(C(0, 0, 0, 255));
    CGImageRef wallpaper = comp_image(CW, CH, 0, 3);
    static const struct { double x, y, w, h; const char *title; } wins[4] = {
        { 140, 110, 1100, 760, "A surface the device drew" }, { 900, 420, 1000, 700, "Text" },
        { 1500, 90, 920, 640, "Pictures" }, { 300, 760, 760, 520, "Sidebar" } };

    comp_picture(root, 0, 0, CW, CH, (__bridge id)wallpaper);
    for (unsigned i = 0; i < 4; i++) {
        /* the window: a shadow around a rounded, clipped frame */
        CALayer *shadow = L(root, wins[i].x, wins[i].y, wins[i].w, wins[i].h, C(255, 255, 255, 255));
        shadow.cornerRadius = 12;
        shadow.shadowOpacity = i == 1 ? 0.55f : 0.35f;
        shadow.shadowRadius = i == 1 ? 34 : 18;
        shadow.shadowOffset = CGSizeMake(0, i == 1 ? 22 : 10);
        CALayer *win = L(shadow, 0, 0, wins[i].w, wins[i].h, C(246, 246, 246, 255));
        win.cornerRadius = 12;
        win.masksToBounds = YES;
        win.borderWidth = 1;
        win.borderColor = C(0, 0, 0, 50);
        /* the title bar */
        CAGradientLayer *bar = [CAGradientLayer layer];
        bar.frame = CGRectMake(0, 0, wins[i].w, 52);
        bar.colors = @[ (__bridge id)C(236, 236, 236, 255), (__bridge id)C(212, 212, 212, 255) ];
        [win addSublayer:bar];
        for (unsigned k = 0; k < 3; k++)
            L(bar, 20 + k * 26, 18, 16, 16, k == 0 ? C(255, 95, 87, 255) : k == 1 ? C(254, 188, 46, 255) : C(40, 200, 64, 255)).cornerRadius = 8;
        CATextLayer *title = comp_text(bar, 0, 14, wins[i].w, 26, @(wins[i].title), @"Helvetica-Bold", 20, C(60, 60, 60, 255));
        title.alignmentMode = kCAAlignmentCenter;
        L(win, 0, 52, wins[i].w, 1, C(0, 0, 0, 40));
        CALayer *body = L(win, 0, 53, wins[i].w, wins[i].h - 53, NULL);
        body.masksToBounds = YES;
        if (i == 0) {
            IOSurfaceRef s = comp_surface(1100, 707, false);

            if (s && client_draw(t, s, 7, "desktop: the device draws a window's contents"))
                comp_picture(body, 0, 0, 1100, 707, (__bridge id)s);
        } else if (i == 1) {
            body.backgroundColor = C(255, 255, 255, 255);
            comp_text(body, 30, 24, wins[i].w - 60, wins[i].h - 100, [NSString stringWithFormat:@"%@\n\n%@\n\n%@", g_paragraph, g_paragraph, g_paragraph],
                      @"Helvetica", 24, C(20, 20, 20, 255));
            /* a selection, and a scroller */
            L(body, 30, 110, 420, 30, C(60, 130, 250, 90));
            L(body, wins[i].w - 14, 60, 8, 220, C(0, 0, 0, 90)).cornerRadius = 4;
        } else if (i == 2) {
            body.backgroundColor = C(30, 30, 32, 255);
            for (unsigned k = 0; k < 15; k++) {
                CALayer *p = comp_picture(body, 24 + (k % 5) * 178, 24 + (k / 5) * 190, 160, 120, (__bridge id)comp_image(160, 120, k % 3 == 2 ? 0 : 1, k));

                p.cornerRadius = 8;
                p.masksToBounds = YES;
                comp_text(body, 24 + (k % 5) * 178, 150 + (k / 5) * 190, 160, 22, [NSString stringWithFormat:@"picture-%u.png", k], @"Helvetica", 15,
                          C(230, 230, 230, 255)).alignmentMode = kCAAlignmentCenter;
            }
        } else {
            /* a sidebar that shows the desktop behind the window, blurred; the window's frame is not opaque there */
            win.backgroundColor = NULL;
            shadow.backgroundColor = NULL;
            CGPathRef frame = CGPathCreateWithRoundedRect(CGRectMake(0, 0, wins[i].w, wins[i].h), 12, 12, NULL);
            shadow.shadowPath = frame;
            CGPathRelease(frame);
            CALayer *side = comp_backdrop(body, 0, 0, 240, wins[i].h - 53, 30, 1.8);
            if (side) {
                L(side, 0, 0, 240, wins[i].h - 53, C(236, 236, 240, 150));
                for (unsigned k = 0; k < 9; k++) {
                    if (k == 2)
                        L(side, 10, 16 + k * 40, 220, 34, C(0, 0, 0, 30)).cornerRadius = 8;
                    L(side, 22, 24 + k * 40, 18, 18, C(40, 120, 250, 255)).cornerRadius = 4;
                    comp_text(side, 52, 22 + k * 40, 170, 24, [NSString stringWithFormat:@"Folder %u", k + 1], @"Helvetica", 17, C(30, 30, 30, 255));
                }
            }
            L(body, 240, 0, wins[i].w - 240, wins[i].h - 53, C(255, 255, 255, 255));
            for (unsigned k = 0; k < 10; k++) {
                if (k & 1)
                    L(body, 240, k * 44, wins[i].w - 240, 44, C(244, 245, 247, 255));
                comp_text(body, 262, 10 + k * 44, 400, 24, [NSString stringWithFormat:@"Document %u.txt", k + 1], @"Helvetica", 18, C(20, 20, 20, 255));
            }
        }
        if (i == 1 && moving)
            *moving = shadow;
    }
    /* a menu bar and a dock */
    CALayer *menubar = comp_backdrop(root, 0, 0, CW, 48, 30, 1.8);
    if (menubar) {
        L(menubar, 0, 0, CW, 48, C(255, 255, 255, 110));
        comp_text(menubar, 28, 11, 1200, 28, @"ArcXe   File   Edit   View   Go   Window   Help", @"Helvetica-Bold", 21, C(0, 0, 0, 230));
        comp_text(menubar, CW - 320, 11, 300, 28, @"Mon 16 Nov  9:41", @"Helvetica", 21, C(0, 0, 0, 230)).alignmentMode = kCAAlignmentRight;
    }
    CALayer *dock = comp_backdrop(root, 640, CH - 150, 1280, 130, 40, 1.8);
    if (dock) {
        dock.cornerRadius = 36;
        dock.masksToBounds = YES;
        dock.borderWidth = 1;
        dock.borderColor = C(255, 255, 255, 80);
        L(dock, 0, 0, 1280, 130, C(246, 246, 246, 90));
        for (unsigned k = 0; k < 11; k++) {
            CALayer *icon = comp_picture(dock, 26 + k * 113, 17, 96, 96, (__bridge id)comp_image(96, 96, 3, k));

            icon.shadowOpacity = 0.4f;
            icon.shadowRadius = 5;
            icon.shadowOffset = CGSizeMake(0, 3);
        }
    }
    /* a menu, open over a window: a blurred pane with a shadow, a highlighted item */
    CALayer *menu_shadow = L(root, 300, 48, 360, 420, NULL);
    CGPathRef menu_path = CGPathCreateWithRoundedRect(CGRectMake(0, 0, 360, 420), 10, 10, NULL);
    menu_shadow.shadowPath = menu_path;
    CGPathRelease(menu_path);
    menu_shadow.shadowOpacity = 0.4f;
    menu_shadow.shadowRadius = 20;
    menu_shadow.shadowOffset = CGSizeMake(0, 10);
    CALayer *menu = comp_backdrop(menu_shadow, 0, 0, 360, 420, 24, 1.6);
    if (menu) {
        menu.cornerRadius = 10;
        menu.masksToBounds = YES;
        L(menu, 0, 0, 360, 420, C(246, 246, 246, 170));
        L(menu, 8, 92, 344, 36, C(40, 110, 250, 255)).cornerRadius = 6;
        for (unsigned k = 0; k < 9; k++)
            comp_text(menu, 24, 14 + k * 43, 300, 28, [NSString stringWithFormat:@"Menu item number %u", k + 1], @"Helvetica", 20,
                      k == 2 ? C(255, 255, 255, 255) : C(20, 20, 20, 255));
    }
    /* a pointer */
    CAShapeLayer *pointer = [CAShapeLayer layer];
    CGMutablePathRef arrow = CGPathCreateMutable();
    CGPathMoveToPoint(arrow, NULL, 0, 0);
    CGPathAddLineToPoint(arrow, NULL, 0, 30);
    CGPathAddLineToPoint(arrow, NULL, 8, 23);
    CGPathAddLineToPoint(arrow, NULL, 14, 36);
    CGPathAddLineToPoint(arrow, NULL, 19, 34);
    CGPathAddLineToPoint(arrow, NULL, 13, 21);
    CGPathAddLineToPoint(arrow, NULL, 22, 21);
    CGPathCloseSubpath(arrow);
    pointer.frame = CGRectMake(1322, 803, 24, 38);
    pointer.path = arrow;
    CGPathRelease(arrow);
    pointer.fillColor = C(0, 0, 0, 255);
    pointer.strokeColor = C(255, 255, 255, 255);
    pointer.lineWidth = 2;
    pointer.zPosition = 100;
    [root addSublayer:pointer];
    return root;
}

static void case_desktop(struct amt *t)
{
    struct comp_out o;
    uint8_t ground[3], tri[3];

    if (!comp_case(t, "desktop", comp_desktop(t, NULL), 3, &o))
        return;
    client_colours(7, ground, tri);
    PIXEL(&o, 140 + 20, 110 + 53 + 20, ground[0], ground[1], ground[2], 1, "desktop: the ground of the window the device drew");
    double edge;
    CHECK(client_inside(600, 400, 1100, 707, &edge) && !client_inside(20, 20, 1100, 707, &edge), "desktop: (the test's own triangle)");
    PIXEL(&o, 140 + 600, 110 + 53 + 400, tri[0], tri[1], tri[2], 1, "desktop: its triangle");
    PIXEL(&o, 1500 + 500, 90 + 53 + 580, 30, 30, 32, 0, "desktop: the dark window's body");
    PIXEL(&o, 300 + 700, 760 + 53 + 20, 255, 255, 255, 0, "desktop: a white row of the list");
}

static void case_motion(struct amt *t)
{
    struct comp_out o;
    __block CALayer *window = nil;
    CALayer *moving = nil;
    CALayer *root = comp_desktop(t, &moving);

    window = moving;
    NEEDV(window, "motion: the desktop's second window");
    /* frame f: the window 6 pixels further right and 2 down; the last frame is what is recorded */
    if (!comp_draw(t, "motion", MTLPixelFormatBGRA8Unorm, root, ^(int frame) {
            window.position = CGPointMake(window.position.x + 6, window.position.y + 2);
        }, &o))
        return;
    CHECK(o.bytes.length == (size_t)CW * CH * 4, "motion: %d frames of a desktop with a window that moves", o.frames);
    amt_record("compositor.motion", 'P', 3, o.bytes.bytes, o.bytes.length);
    /* the same tree drawn once, whole, at the last position: what the frames redrawn in parts must have arrived at */
    struct comp_out whole;
    const int frames = g_comp_frames;
    g_comp_frames = 3;
    const bool ok = comp_draw(t, "motion (the last frame, drawn whole)", MTLPixelFormatBGRA8Unorm, root, nil, &whole);
    g_comp_frames = frames;
    if (ok) {
        int worst = 0;
        const size_t bad = amt_diff_u8(o.bytes.bytes, whole.bytes.bytes, o.bytes.length, 1, &worst);

        CHECK(bad <= o.bytes.length / 1000, "motion: redrawn in parts over %d frames, the picture is the one drawn whole within 1 "
              "(%zu of %zu bytes are not, the furthest by %d)", o.frames, bad, o.bytes.length, worst);
    }
}

/* a 16-bit float as a float */
static float comp_half(uint16_t h)
{
    const uint32_t sign = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 31;
    uint32_t m = h & 1023, bits;
    float f;

    if (e == 0) {
        if (!m)
            bits = sign;
        else {
            uint32_t shift = 0;

            while (!(m & 1024))
                m <<= 1, shift++;
            bits = sign | ((113 - shift) << 23) | ((m & 1023) << 13);
        }
    } else if (e == 31)
        bits = sign | 0x7f800000u | (m << 13);
    else
        bits = sign | ((e + 112) << 23) | (m << 13);
    memcpy(&f, &bits, 4);
    return f;
}

static void case_deep(struct amt *t)
{
    static const struct { MTLPixelFormat format; const char *name, *record; } deep[2] = {
        { MTLPixelFormatRGBA16Float, "deep (RGBA16Float)", "compositor.deep.rgba16float" },
        { MTLPixelFormatBGR10A2Unorm, "deep (BGR10A2Unorm)", "compositor.deep.bgr10a2" } };

    for (unsigned i = 0; i < 2; i++) {
        struct comp_out o;

        if (!comp_draw(t, deep[i].name, deep[i].format, comp_desktop(t, NULL), nil, &o))
            continue;
        CHECK(o.again && !o.again_apart, "%s: the tree drawn again gives the same bytes", deep[i].name);
        if (deep[i].format == MTLPixelFormatRGBA16Float) {
            /* halves as floats, so that the comparison has a tolerance in the picture's own unit */
            /* halves; recorded as bytes (0 to 1 as 0 to 255), a picture like the others */
            const uint16_t *h = o.bytes.bytes;
            const size_t n = o.bytes.length / 2;
            NSMutableData *b = [NSMutableData dataWithLength:n];
            uint8_t *out = b.mutableBytes;
            float most = 0;

            for (size_t k = 0; k < n; k++) {
                const float v = comp_half(h[k]);

                most = MAX(most, v);
                out[k] = (uint8_t)lroundf(MIN(MAX(v, 0.0f), 1.0f) * 255);
            }
            /* (Apple's device has values a little beyond 1 in it, 1.02: they are recorded as 1) */
            CHECK(comp_half(h[3]) == 1.0f, "%s: the first pixel is opaque (alpha %g)", deep[i].name, comp_half(h[3]));
            amt_note("%s: the largest value in the picture is %g", deep[i].name, most);
            amt_record(deep[i].record, 'P', 3, out, n);
        } else {
            /* 10 bits a channel: recorded as the top 8 of each, as bytes */
            const uint32_t *p = o.bytes.bytes;
            const size_t n = o.bytes.length / 4;
            NSMutableData *b = [NSMutableData dataWithLength:n * 3];
            uint8_t *out = b.mutableBytes;

            for (size_t k = 0; k < n; k++) {
                out[3 * k] = (uint8_t)((p[k] >> 22) & 255);
                out[3 * k + 1] = (uint8_t)((p[k] >> 12) & 255);
                out[3 * k + 2] = (uint8_t)((p[k] >> 2) & 255);
            }
            amt_record(deep[i].record, 'P', 3, out, n * 3);
        }
    }
}

/* --- another process as a window's owner ----------------------------------------------------------------------- */

enum { CLIENT_W = 800, CLIENT_H = 600, CLIENT_FRAMES = 30 };

/*
 * The child's part (AMT_COMPOSITOR_CLIENT=<surface ID> in its environment): for every byte it reads from its
 * standard input it draws the next frame into the surface with its own device and answers "drawn <n>".
 */
static bool comp_client_child(struct amt *t, const char *id_text)
{
    const IOSurfaceID sid = (IOSurfaceID)strtoul(id_text, NULL, 10);
    IOSurfaceRef surface = IOSurfaceLookup(sid);
    char byte;
    unsigned n = 0;

    if (!surface) {
        printf("client: no surface %u\n", sid);
        fflush(stdout);
        return false;
    }
    printf("ready %zu x %zu\n", IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface));
    fflush(stdout);
    while (read(STDIN_FILENO, &byte, 1) == 1) {
        const bool ok = client_draw(t, surface, n, "client");

        printf("%s %u\n", ok ? "drawn" : "failed", n++);
        fflush(stdout);
        if (!ok)
            break;
    }
    CFRelease(surface);
    return true;
}

char **g_amt_argv;      /* (tools/arcxe-metal.m: how this program was started, for starting it once more) */

static void case_client(struct amt *t)
{
    IOSurfaceRef surface = comp_surface(CLIENT_W, CLIENT_H, true);
    int to_child[2], from_child[2];
    char path[1024], id_text[64], line[128];
    uint32_t size = sizeof(path);
    pid_t pid = 0;
    posix_spawn_file_actions_t actions;

    NEEDV(surface, "client: a surface another process can look up");
    NEEDV(g_amt_argv && !_NSGetExecutablePath(path, &size) && !pipe(to_child) && !pipe(from_child), "client: pipes and the program's own path");
    /* the child is this program started the same way, but for what would make it write this run's record */
    static char *child_argv[64];
    int argc = 0;
    for (char **a = g_amt_argv; *a && argc < 62; a++) {
        if ((!strcmp(*a, "--record") || !strcmp(*a, "--loop")) && a[1]) {
            a++;
            continue;
        }
        child_argv[argc++] = *a;
    }
    child_argv[argc] = NULL;
    signal(SIGPIPE, SIG_IGN);
    snprintf(id_text, sizeof(id_text), "%u", IOSurfaceGetID(surface));
    setenv("AMT_COMPOSITOR_CLIENT", id_text, 1);
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, to_child[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, from_child[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, to_child[1]);
    posix_spawn_file_actions_addclose(&actions, from_child[0]);
    const int err = posix_spawn(&pid, path, &actions, NULL, child_argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    unsetenv("AMT_COMPOSITOR_CLIENT");
    close(to_child[0]);
    close(from_child[1]);
    FILE *in = fdopen(from_child[0], "r");
    bool ready = false;
    if (!err && in) {
        /* (the child prints what every run prints before its part begins: the line that counts begins with "ready") */
        while (fgets(line, sizeof(line), in))
            if (!strncmp(line, "ready ", 6)) {
                ready = true;
                break;
            } else if (!strncmp(line, "client: no surface", 18))
                break;
    }
    CHECK(!err && ready, "client: a second process of this program has a device and the surface (%s)", err ? strerror(err) : ready ? "ready" :
          "it did not find the surface, or had no device");
    if (!err && ready) {
        CALayer *root = comp_root(C(16, 16, 20, 255));
        CALayer *window = comp_picture(root, 880, 420, CLIENT_W, CLIENT_H, (__bridge id)surface);
        id<MTLTexture> target = nil;
        CARenderer *r = comp_renderer(t, MTLPixelFormatBGRA8Unorm, &target, "client");
        unsigned right = 0, drawn = 0;
        double worst_ms = 0, sum_ms = 0;
        NSData *last = nil;

        L(root, 860, 400, CLIENT_W + 40, 20, C(200, 200, 200, 255));
        r.layer = root;
        r.bounds = CGRectMake(0, 0, CW, CH);
        [CATransaction flush];
        for (unsigned n = 0; r && n < CLIENT_FRAMES; n++) {
            unsigned got = ~0u;
            uint8_t ground[3], tri[3];

            if (write(to_child[1], "f", 1) != 1 || !fgets(line, sizeof(line), in) || sscanf(line, "drawn %u", &got) != 1 || got != n)
                break;
            drawn++;
            /* the owner has drawn: the compositor is told that the surface's contents changed, and draws */
            const double t0 = amt_ms();
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            if ([window respondsToSelector:@selector(setContentsChanged)])
                [window setContentsChanged];
            else {
                window.contents = nil;
                window.contents = (__bridge id)surface;
            }
            [CATransaction commit];
            [CATransaction flush];
            [r beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
            [r addUpdateRect:r.bounds];
            [r render];
            [r endFrame];
            id<MTLCommandBuffer> mark = [t->queue commandBuffer];
            [mark commit];
            [mark waitUntilCompleted];
            const double ms = amt_ms() - t0;
            sum_ms += ms;
            worst_ms = MAX(worst_ms, ms);
            /* the compositor's picture must hold the owner's frame n: its ground and its triangle, by pixel */
            NSData *frame = comp_read(t, target, 4, "client");
            if (!frame)
                break;
            client_colours(n, ground, tri);
            const uint8_t *p = frame.bytes;
            size_t wrong = 0;
            for (unsigned y = 0; y < CLIENT_H; y += 3)
                for (unsigned x = 0; x < CLIENT_W; x += 3) {
                    const uint8_t *q = p + 4 * ((size_t)(420 + y) * CW + 880 + x);
                    double edge;
                    const uint8_t *want = client_inside(x, y, CLIENT_W, CLIENT_H, &edge) ? tri : ground;

                    if (edge < 1.0)
                        continue;
                    wrong += abs(q[2] - want[0]) > 1 || abs(q[1] - want[1]) > 1 || abs(q[0] - want[2]) > 1;
                }
            if (!wrong)
                right++;
            else if (right + 1 == drawn)
                amt_note("client: frame %u: %zu of the sampled pixels are not the owner's frame", n, wrong);
            last = frame;
        }
        r.layer = nil;
        [CATransaction flush];
        CHECK(drawn == CLIENT_FRAMES, "client: the other process drew %u frames into the surface, one at a time (%u)", CLIENT_FRAMES, drawn);
        CHECK(right == CLIENT_FRAMES, "client: every one of them is in the compositor's picture, composited after it was drawn (%u of %u)", right,
              drawn);
        if (drawn)
            printf("  time client: %.2f ms a frame from \"the contents changed\" to the completed picture (the slowest %.2f), %d x %d with a "
                   "window of %d x %d\n", sum_ms / drawn, worst_ms, CW, CH, CLIENT_W, CLIENT_H);
        if (last)
            amt_record("compositor.client", 'P', 1, last.bytes, last.length);
    }
    close(to_child[1]);
    if (in) {
        /* (what the child still says as it ends) */
        while (fgets(line, sizeof(line), in))
            ;
        fclose(in);
    }
    if (!err) {
        int status = 0;

        waitpid(pid, &status, 0);
        CHECK(WIFEXITED(status), "client: the other process ended by itself (status %#x)", status);
    }
}

/* --- the part ---------------------------------------------------------------------------------------------------- */

/* On the card each case's tree is drawn once before, its first frame and until Core Animation has its pipelines, and
 * nothing of it is checked or recorded; then the case runs with a tree of its own (g_scout says why). */
/*
 * What the device says to a compositor, on the card (a device of Apple's is of Apple's families). WindowServer's
 * device answers as every program's does since 2026-12-05 (metal/driver/AXMDevice.m, axm_family_claim), and this
 * part plays WindowServer's: with no family named in the environment that is Metal3; ARCXE_METAL_FAMILY=common1 is
 * the answer of before, which desktop-family=1 in the kext's config gives WindowServer. Core Animation's renderer
 * decides by the answer, by the vendor's name and by a property that is not public (CA::OGL::new_metal_context and
 * CA::OGL::MetalContext::copy_image_to_texture, read in QuartzCore of macOS 26.7.3):
 *   - a vendor "intel" and GPU family Mac2: a layer's values are halves (its functions ...Xh...), else floats
 *     (...Xc...); every case below is then drawn with the one set or the other;
 *   - supportsBufferlessClientStorageTexture: with a yes, a texture on a picture's own memory is asked for for
 *     every picture. The driver has none and says no; Metal's base class would say yes for a device of Mac2.
 */
static void case_says(struct amt *t)
{
    const char *family = getenv("ARCXE_METAL_FAMILY");
    const SEL client_storage = NSSelectorFromString(@"supportsBufferlessClientStorageTexture");
    id<MTLDevice> d = t->dev;

    if (t->ref)
        return;
    if (!family && !getenv("ARCXE_METAL_NO_FAMILY"))
        CHECK([d supportsFamily:MTLGPUFamilyMetal3] && [d supportsFamily:MTLGPUFamilyMac2],
              "says: a compositor's device is of GPU family Metal3 when the environment names no family");
    else if (family && !strcmp(family, "common1"))
        CHECK([d supportsFamily:MTLGPUFamilyCommon1] && ![d supportsFamily:MTLGPUFamilyMac2] && ![d supportsFamily:MTLGPUFamilyMetal3],
              "says: with ARCXE_METAL_FAMILY=common1 a compositor's device is of Common1 alone");
    CHECK([(id)d respondsToSelector:client_storage] && !((BOOL (*)(id, SEL))objc_msgSend)(d, client_storage),
          "says: the device has no texture on a program's own memory, whatever family it says (supportsBufferlessClientStorageTexture)");
}

#define CASE(name, call) \
    do { \
        if (scout && amt_want(name)) { \
            g_scout = true; \
            RUN(name, call); \
            g_scout = false; \
        } \
        RUN(name, call); \
    } while (0)

bool amt_part_compositor(struct amt *t)
{
    const char *client = getenv("AMT_COMPOSITOR_CLIENT"), *frames = getenv("AMT_COMPOSITOR_FRAMES");
    char absent[256];

    const char *scout_env = getenv("AMT_COMPOSITOR_SCOUT");
    const bool scout = !(scout_env && scout_env[0] == '0' && !scout_env[1]) && [(id)t->dev respondsToSelector:@selector(axmStatistics)];

    g_keep = [NSMutableArray array];
    if (client && client[0])
        return comp_client_child(t, client);
    if (frames && atoi(frames) >= 3)
        g_comp_frames = atoi(frames);
    snprintf(absent, sizeof(absent), "%sarcxe-metal-absent-%d-compositor.txt", NSTemporaryDirectory().UTF8String, getpid());
    unlink(absent);
    setenv("ARCXE_METAL_ABSENT", absent, 1);

    RUN("says", case_says(t));
    CASE("orientation", case_orientation(t));
    CASE("opaque", case_opaque(t));
    CASE("translucent", case_translucent(t));
    CASE("corners", case_corners(t));
    CASE("shadows", case_shadows(t));
    CASE("masks", case_masks(t));
    CASE("gradients", case_gradients(t));
    CASE("shapes", case_shapes(t));
    CASE("text", case_text(t));
    CASE("transforms", case_transforms(t));
    CASE("images", case_images(t));
    CASE("iosurface", case_iosurface(t));
    CASE("video", case_video(t));
    CASE("video709", case_video709(t));
    CASE("filters", case_filters(t));
    CASE("variable_blur", case_variable_blur(t));
    CASE("backdrop", case_backdrop(t));
    CASE("rasterize", case_rasterize(t));
    CASE("many", case_many(t));
    CASE("desktop", case_desktop(t));
    CASE("motion", case_motion(t));
    CASE("deep", case_deep(t));
    RUN("client", case_client(t));

    /* what Core Animation asked the driver for that it has not (nothing on a device of Apple's) */
    NSString *text = [NSString stringWithContentsOfFile:@(absent) encoding:NSUTF8StringEncoding error:NULL];
    unsigned n = 0;
    for (NSString *l in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]])
        n += l.length != 0;
    if (!t->ref)
        printf("       Core Animation asked the driver for %u method(s) it has not%s\n", n, n ? ":" : "");
    for (NSString *l in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]])
        if (l.length)
            printf("         %s\n", l.UTF8String);
    unlink(absent);
    unsetenv("ARCXE_METAL_ABSENT");
    g_renderer = nil;
    g_renderer_target = nil;
    for (unsigned i = 0; i < COUNT_OF(g_targets); i++)
        g_targets[i] = nil;
    g_client_pso = nil;
    g_scouted = nil;
    g_keep = nil;
    return true;
}
