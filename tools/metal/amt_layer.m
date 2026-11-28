/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal, part "layer": a CAMetalLayer on the device, without a window. The layer hands out drawables, a pass
 * draws into a drawable's texture, the command buffer presents it, and what is then in the drawable's IOSurface is
 * read back from the surface itself (not through Metal) and checked by pixel. No window is made and nothing is on
 * a screen: a layer that is in no window still makes its surfaces and takes what is presented.
 *
 * Asked for by name (--only layer); the same checks must pass on Apple's own device (--ref).
 *   basic       a drawable, its texture, a triangle, presentDrawable:, the handlers and what they say, the surface
 *   frames      many frames: every surface as drawn, the surfaces taken in turn
 *   formats     the pixel formats a layer takes
 *   readable    framebufferOnly = NO: the drawable's texture read back by a blit and sampled
 *   sizes       drawable sizes, and a size changed between frames
 *   count       maximumDrawableCount: that many surfaces, and none more while all are held
 *   colorspace  a colour space given to the layer is the surface's
 *   present     present by hand, at a time, after a minimum duration; a drawable that is never presented
 *   scene       the scene of --window (tools/metal/amt_window.m), 90 frames through a layer in no window, each
 *               surface checked as the window's are; scene_odd: the same at 333 x 211
 */
#import "amt.h"
#import "amt_more.h"
#import "amt_window.h"

#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static NSString *const g_layer_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct LOut { float4 pos [[position]]; float4 colour; };\n"
     "struct LPar { float4 tint; };\n"
     "vertex LOut layer_vs(uint vid [[vertex_id]], constant float4 *corners [[buffer(0)]])\n"
     "{\n"
     "    LOut out;\n"
     "    out.pos = float4(corners[vid].xy, 0.0, 1.0);\n"
     "    out.colour = float4(corners[vid].zw, 0.25, 1.0);\n"
     "    return out;\n"
     "}\n"
     "fragment float4 layer_fs(LOut in [[stage_in]], constant LPar &p [[buffer(0)]])\n"
     "{\n"
     "    return p.tint;\n"
     "}\n";

/* The triangle of every test here, in clip space: its corners lie on no pixel's centre for the sizes used. */
static const float g_corners[3][4] = { { -0.8f, -0.7f, 1, 0 }, { 0.85f, -0.6f, 0, 1 }, { 0.05f, 0.9f, 0, 0 } };

/* Whether the centre of pixel x, y (of a w x h picture, y down) lies inside the triangle, and how near an edge. */
static bool layer_inside(unsigned x, unsigned y, unsigned w, unsigned h, double *edge)
{
    double px[3], py[3], d[3];
    const double cx = x + 0.5, cy = y + 0.5;

    for (int i = 0; i < 3; i++) {
        px[i] = (g_corners[i][0] * 0.5 + 0.5) * w;
        py[i] = (0.5 - g_corners[i][1] * 0.5) * h;
    }
    for (int i = 0; i < 3; i++) {
        const int j = (i + 1) % 3;
        const double ex = px[j] - px[i], ey = py[j] - py[i];

        d[i] = ((cx - px[i]) * ey - (cy - py[i]) * ex) / sqrt(ex * ex + ey * ey);
    }
    const bool in = (d[0] >= 0 && d[1] >= 0 && d[2] >= 0) || (d[0] <= 0 && d[1] <= 0 && d[2] <= 0);
    *edge = MIN(fabs(d[0]), MIN(fabs(d[1]), fabs(d[2])));
    return in;
}

/* A float colour as the bytes of a pixel of `format` in an IOSurface; returns the bytes per pixel (0: not a format
 * of these tests). `srgb`: the format stores through the sRGB curve. */
static unsigned layer_pixel(MTLPixelFormat format, const float c[4], uint8_t out[8])
{
    switch (format) {
    case MTLPixelFormatBGRA8Unorm:
    case MTLPixelFormatBGRA8Unorm_sRGB:
        for (int i = 0; i < 4; i++) {
            float v = c[i];

            if (format == MTLPixelFormatBGRA8Unorm_sRGB && i < 3)
                v = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
            out[i == 0 ? 2 : i == 2 ? 0 : i] = (uint8_t)lrintf(v * 255.0f);
        }
        return 4;
    case MTLPixelFormatRGBA16Float:
        for (int i = 0; i < 4; i++) {
            const _Float16 half = (_Float16)c[i];

            memcpy(out + 2 * i, &half, 2);
        }
        return 8;
    case MTLPixelFormatRGB10A2Unorm:
    case MTLPixelFormatBGR10A2Unorm: {
        const uint32_t r = (uint32_t)lrintf(c[0] * 1023.0f), g = (uint32_t)lrintf(c[1] * 1023.0f), b = (uint32_t)lrintf(c[2] * 1023.0f),
                       a = (uint32_t)lrintf(c[3] * 3.0f);
        const uint32_t word = format == MTLPixelFormatRGB10A2Unorm ? (r | g << 10 | b << 20 | a << 30) : (b | g << 10 | r << 20 | a << 30);

        memcpy(out, &word, 4);
        return 4;
    }
    default:
        return 0;
    }
}

struct layer_frame {
    float clear[4], tint[4];
};

/* What a surface must hold after a frame: `clear` everywhere but in the triangle, `tint` there; pixels nearer than
 * half a pixel to an edge may be either. How many pixels are neither, and (if not NULL) how many lie on an edge. */
static size_t layer_surface_wrong(IOSurfaceRef surface, MTLPixelFormat format, const struct layer_frame *f, int tol, size_t *edges)
{
    const unsigned w = (unsigned)IOSurfaceGetWidth(surface), h = (unsigned)IOSurfaceGetHeight(surface);
    const size_t row = IOSurfaceGetBytesPerRow(surface);
    uint8_t clear[8], tint[8];
    const unsigned bpp = layer_pixel(format, f->clear, clear);
    size_t wrong = 0, on_edge = 0;

    layer_pixel(format, f->tint, tint);
    if (!bpp || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess)
        return (size_t)w * h;
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    for (unsigned y = 0; y < h; y++) {
        for (unsigned x = 0; x < w; x++) {
            const uint8_t *p = base + y * row + (size_t)x * bpp;
            double edge;
            const bool in = layer_inside(x, y, w, h, &edge);
            bool is_clear = true, is_tint = true;

            if (format == MTLPixelFormatRGBA16Float) {
                is_clear = !memcmp(p, clear, bpp);
                is_tint = !memcmp(p, tint, bpp);
            } else if (bpp == 4 && format != MTLPixelFormatRGB10A2Unorm && format != MTLPixelFormatBGR10A2Unorm) {
                for (unsigned c = 0; c < 4; c++) {
                    is_clear &= abs(p[c] - clear[c]) <= tol;
                    is_tint &= abs(p[c] - tint[c]) <= tol;
                }
            } else {
                uint32_t got, wc, wt;

                memcpy(&got, p, 4), memcpy(&wc, clear, 4), memcpy(&wt, tint, 4);
                for (unsigned c = 0; c < 3; c++) {
                    is_clear &= abs((int)(got >> (10 * c) & 1023) - (int)(wc >> (10 * c) & 1023)) <= tol;
                    is_tint &= abs((int)(got >> (10 * c) & 1023) - (int)(wt >> (10 * c) & 1023)) <= tol;
                }
                is_clear &= got >> 30 == wc >> 30;
                is_tint &= got >> 30 == wt >> 30;
            }
            if (edge < 0.5) {
                on_edge++;
                wrong += !is_clear && !is_tint;
            } else {
                wrong += in ? !is_tint : !is_clear;
            }
        }
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    if (edges)
        *edges = on_edge;
    return wrong;
}

static CAMetalLayer *layer_new(struct amt *t, MTLPixelFormat format, unsigned w, unsigned h)
{
    CAMetalLayer *layer = [CAMetalLayer layer];

    layer.device = t->dev;
    layer.pixelFormat = format;
    layer.drawableSize = CGSizeMake(w, h);
    return layer;
}

/* One frame into a drawable: clear, the triangle, and (present) presentDrawable:. The command buffer is returned
 * uncommitted. */
static id<MTLCommandBuffer> layer_draw(struct amt *t, id<MTLRenderPipelineState> pso, id<CAMetalDrawable> drawable,
                                       const struct layer_frame *f, bool present)
{
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MTLRenderPassDescriptor *pass = amt_pass(drawable.texture, f->clear[0], f->clear[1], f->clear[2], f->clear[3]);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];

    if (!enc)
        return nil;
    [enc setRenderPipelineState:pso];
    [enc setVertexBytes:g_corners length:sizeof(g_corners) atIndex:0];
    [enc setFragmentBytes:f->tint length:sizeof(f->tint) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (present)
        [cb presentDrawable:drawable];
    return cb;
}

/* Whether the CPU can read the surface as the pixels of `format`: Apple's own GPUs give a layer that is framebuffer
 * only a surface in a compressed layout of theirs ('&BGA' and the like), which only the GPU reads. */
static bool layer_surface_plain(IOSurfaceRef surface, MTLPixelFormat format)
{
    const OSType code = IOSurfaceGetPixelFormat(surface);
    uint8_t px[8];
    static const float c[4] = { 0, 0, 0, 1 };
    const unsigned bpp = layer_pixel(format, c, px);

    if (!bpp || IOSurfaceGetPlaneCount(surface) > 1 || IOSurfaceGetBytesPerElement(surface) != bpp)
        return false;
    return (code >> 24) != '&' && (code >> 24) != '-' && (code >> 24) != '|';
}

/* The surface's pixels, rows packed (for the record that two machines compare). */
static NSData *layer_surface_bytes(IOSurfaceRef surface, unsigned bpp)
{
    const size_t w = IOSurfaceGetWidth(surface), h = IOSurfaceGetHeight(surface), row = IOSurfaceGetBytesPerRow(surface);
    NSMutableData *out = [NSMutableData dataWithLength:w * h * bpp];

    if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess)
        return nil;
    for (size_t y = 0; y < h; y++)
        memcpy((uint8_t *)out.mutableBytes + y * w * bpp, (const uint8_t *)IOSurfaceGetBaseAddress(surface) + y * row, w * bpp);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    return out;
}

/* A frame through a drawable of the layer: nextDrawable, the pass, presentDrawable:, commit, wait. The drawable
 * (nil and a failed check if any step fails); *told: how often its presented handler was called within 2 s. */
static id<CAMetalDrawable> layer_frame(struct amt *t, CAMetalLayer *layer, id<MTLRenderPipelineState> pso, const struct layer_frame *f,
                                       const char *what, int *told)
{
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    __block int presented = 0;
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);

    if (!drawable || !drawable.texture) {
        amt_check(0, "%s: nextDrawable gives a drawable with a texture", what);
        return nil;
    }
    id<MTLCommandBuffer> cb = layer_draw(t, pso, drawable, f, true);
    if (!cb) {
        amt_check(0, "%s: a render encoder on the drawable's texture", what);
        return nil;
    }
    [drawable addPresentedHandler:^(id<MTLDrawable> d) {
        presented++;
        dispatch_semaphore_signal(sem);
    }];
    if (!amt_commit_wait(cb, what))
        return nil;
    dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    if (told)
        *told = presented;
    return drawable;
}

static bool layer_basic(struct amt *t)
{
    enum { W = 64, H = 48 };
    static const struct layer_frame f = { { 0.25f, 0.5f, 0.75f, 1.0f }, { 1.0f, 0.5f, 0.0f, 1.0f } };
    id<MTLLibrary> lib = amt_library(t, g_layer_source, "basic");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"layer_vs", @"layer_fs", MTLPixelFormatBGRA8Unorm, nil, "basic");
    CAMetalLayer *layer = layer_new(t, MTLPixelFormatBGRA8Unorm, W, H);

    NEED(pso && layer, "basic: a pipeline state and a CAMetalLayer");
    CHECK(layer.device == t->dev && layer.pixelFormat == MTLPixelFormatBGRA8Unorm && layer.drawableSize.width == W &&
          layer.drawableSize.height == H, "basic: the layer says the device, the pixel format and the size it was given");
    CHECK(layer.framebufferOnly && layer.maximumDrawableCount == 3, "basic: a new layer is framebufferOnly and has 3 drawables at most "
          "(it says %d and %lu)", layer.framebufferOnly, (unsigned long)layer.maximumDrawableCount);
    const double t0 = amt_ms();
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    NEED(drawable != nil, "basic: nextDrawable gives a drawable (%.1f ms)", amt_ms() - t0);
    id<MTLTexture> tex = drawable.texture;
    NEED(tex != nil, "basic: the drawable has a texture");
    CHECK(drawable.layer == layer, "basic: the drawable says its layer");
    CHECK(tex.width == W && tex.height == H && tex.pixelFormat == MTLPixelFormatBGRA8Unorm && tex.textureType == MTLTextureType2D &&
          tex.mipmapLevelCount == 1 && tex.sampleCount == 1, "basic: the texture is %d x %d BGRA8Unorm, 2D, one level, one sample "
          "(%lu x %lu, format %lu, type %lu)", W, H, (unsigned long)tex.width, (unsigned long)tex.height, (unsigned long)tex.pixelFormat,
          (unsigned long)tex.textureType);
    CHECK(tex.isFramebufferOnly, "basic: the texture of a framebufferOnly layer says it is framebuffer only");
    CHECK(tex.usage == MTLTextureUsageRenderTarget, "basic: its usage is render target and nothing else (usage %#lx)", (unsigned long)tex.usage);
    CHECK(drawable.texture == tex, "basic: asked again, the drawable gives the same texture");
    IOSurfaceRef surface = tex.iosurface;
    NEED(surface != NULL, "basic: the texture is on an IOSurface");
    CHECK(IOSurfaceGetWidth(surface) == W && IOSurfaceGetHeight(surface) == H, "basic: the surface is %d x %d (%zu x %zu)", W, H,
          IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface));
    const bool plain = layer_surface_plain(surface, MTLPixelFormatBGRA8Unorm);
    amt_note("basic: surface %#x: format %#x, %zu bytes a row, %zu bytes in all%s", IOSurfaceGetID(surface),
             (unsigned)IOSurfaceGetPixelFormat(surface), IOSurfaceGetBytesPerRow(surface), IOSurfaceGetAllocSize(surface),
             plain ? "" : " (a layout of the GPU's own, which the CPU cannot read)");

    __block int scheduled = 0, completed = 0, presented = 0, order = 0, at_scheduled = 0, at_completed = 0, at_presented = 0;
    __block CFTimeInterval presented_time = -1;
    __block id<MTLDrawable> presented_as = nil;
    id<MTLCommandBuffer> cb = layer_draw(t, pso, drawable, &f, true);
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);

    NEED(cb != nil, "basic: a render encoder on the drawable's texture");
    [cb addScheduledHandler:^(id<MTLCommandBuffer> b) { scheduled++; at_scheduled = ++order; }];
    [cb addCompletedHandler:^(id<MTLCommandBuffer> b) { completed++; at_completed = ++order; }];
    [drawable addPresentedHandler:^(id<MTLDrawable> d) {
        presented++;
        at_presented = ++order;
        presented_time = d.presentedTime;
        presented_as = d;
        dispatch_semaphore_signal(sem);
    }];
    const CFTimeInterval before = CACurrentMediaTime();
    [cb commit];
    [cb waitUntilCompleted];
    const CFTimeInterval after = CACurrentMediaTime();
    CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "basic: the command buffer that presents completed without an error "
          "(status %lu%s%s)", (unsigned long)cb.status, cb.error ? ": " : "", cb.error ? cb.error.localizedDescription.UTF8String : "");
    CHECK(cb.GPUStartTime >= before && cb.GPUEndTime >= cb.GPUStartTime && cb.GPUEndTime <= after + 0.001, "basic: its GPU start and "
          "end times lie between the commit and the end of the wait, in that order (start %.3f ms after the commit, end %.3f ms)",
          (cb.GPUStartTime - before) * 1000, (cb.GPUEndTime - before) * 1000);
    /* (a layer that no display shows gives the drawable up as soon as it is presented, and says so at once) */
    const bool told = !dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
    amt_note("basic: in order: scheduled handler %d, presented handler %d, completed handler %d; presentedTime %.6f", at_scheduled,
             at_presented, at_completed, presented_time);
    CHECK(scheduled == 1 && completed == 1 && at_scheduled < at_completed, "basic: the scheduled and the completed handler were each "
          "called once, in that order");
    CHECK(told && presented == 1 && presented_as == drawable, "basic: the drawable's presented handler was called once, with the drawable "
          "(%d time(s))", presented);
    CHECK(presented_time == 0.0, "basic: presentedTime of a drawable that no display showed is 0 (%.6f)", presented_time);
    if (plain) {
        size_t edges = 0;
        const size_t wrong = layer_surface_wrong(surface, MTLPixelFormatBGRA8Unorm, &f, 1, &edges);

        CHECK(!wrong, "basic: after the command buffer completed, the drawable's IOSurface holds the picture: the clear colour, and "
              "the triangle's colour inside it (%zu of %d pixels are neither; %zu lie on an edge and may be either)", wrong, W * H, edges);
        NSData *bytes = layer_surface_bytes(surface, 4);
        amt_record("layer.basic.surface", 'U', 1, bytes.bytes, bytes.length);
    } else {
        amt_skip("basic: the surface of a framebuffer-only layer cannot be read by the CPU on this device (format %#x)",
                 (unsigned)IOSurfaceGetPixelFormat(surface));
    }
    return true;
}

/* Sixty frames on a layer whose drawables can be read, each with colours of its own: after each command buffer the
 * surface is the frame. */
static bool layer_frames(struct amt *t)
{
    enum { W = 96, H = 64, FRAMES = 60 };
    id<MTLLibrary> lib = amt_library(t, g_layer_source, "frames");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"layer_vs", @"layer_fs", MTLPixelFormatBGRA8Unorm, nil, "frames");
    CAMetalLayer *layer = layer_new(t, MTLPixelFormatBGRA8Unorm, W, H);
    uint32_t ids[FRAMES];
    unsigned bad = 0, handlers = 0, distinct = 0;
    size_t worst = 0;
    const double t0 = amt_ms();

    NEED(pso && layer, "frames: a pipeline state and a CAMetalLayer");
    layer.framebufferOnly = NO;
    for (unsigned k = 0; k < FRAMES; k++) {
        const struct layer_frame f = { { (k % 5) / 4.0f, ((k / 5) % 4) / 3.0f, 0.2f, 1.0f }, { 1.0f - (k % 3) / 2.0f, 0.4f, (k % 7) / 6.0f, 1.0f } };
        int told = 0;

        @autoreleasepool {
            id<CAMetalDrawable> d = layer_frame(t, layer, pso, &f, "frames", &told);

            if (!d)
                return false;
            IOSurfaceRef surface = d.texture.iosurface;
            const size_t wrong = surface && layer_surface_plain(surface, MTLPixelFormatBGRA8Unorm) ?
                                 layer_surface_wrong(surface, MTLPixelFormatBGRA8Unorm, &f, 1, NULL) : (size_t)W * H;

            ids[k] = surface ? IOSurfaceGetID(surface) : 0;
            bad += wrong != 0;
            worst = MAX(worst, wrong);
            handlers += told == 1;
            if (k == FRAMES - 1 && surface) {
                NSData *bytes = layer_surface_bytes(surface, 4);
                amt_record("layer.frames.last", 'U', 1, bytes.bytes, bytes.length);
            }
        }
    }
    for (unsigned k = 0; k < FRAMES; k++) {
        bool seen = false;

        for (unsigned j = 0; j < k; j++)
            seen |= ids[j] == ids[k];
        distinct += !seen;
    }
    CHECK(!bad, "frames: %d frames, each with colours of its own: after each command buffer the drawable's surface is that frame (%u are "
          "not; the worst has %zu pixels wrong)", FRAMES, bad, worst);
    CHECK(handlers == FRAMES, "frames: every drawable's presented handler was called once (%u of %d)", handlers, FRAMES);
    CHECK(distinct >= 1 && distinct <= layer.maximumDrawableCount, "frames: the layer used no more surfaces than its maximumDrawableCount "
          "(%u, of %lu)", distinct, (unsigned long)layer.maximumDrawableCount);
    amt_note("frames: %d frames in %.0f ms, %.2f ms each; %u surface(s) in turn", FRAMES, amt_ms() - t0, (amt_ms() - t0) / FRAMES, distinct);
    return true;
}

/* The pixel formats a layer takes on a Mac. */
static bool layer_formats(struct amt *t)
{
    enum { W = 40, H = 24 };
    static const struct { const char *name; MTLPixelFormat format; int tol; } formats[] = {
        { "BGRA8Unorm", MTLPixelFormatBGRA8Unorm, 1 }, { "BGRA8Unorm_sRGB", MTLPixelFormatBGRA8Unorm_sRGB, 2 },
        { "RGBA16Float", MTLPixelFormatRGBA16Float, 0 }, { "RGB10A2Unorm", MTLPixelFormatRGB10A2Unorm, 2 },
        { "BGR10A2Unorm", MTLPixelFormatBGR10A2Unorm, 2 },
    };
    /* (values a half float holds exactly) */
    static const struct layer_frame f = { { 0.25f, 0.5f, 0.75f, 1.0f }, { 1.0f, 0.5f, 0.0f, 1.0f } };
    id<MTLLibrary> lib = amt_library(t, g_layer_source, "formats");

    if (!lib)
        return false;
    for (unsigned k = 0; k < COUNT(formats); k++) {
        char record[64];
        CAMetalLayer *layer = layer_new(t, formats[k].format, W, H);
        id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"layer_vs", @"layer_fs", formats[k].format, nil, formats[k].name);

        if (!pso)
            continue;
        layer.framebufferOnly = NO;
        CHECK(layer.pixelFormat == formats[k].format, "formats.%s: the layer takes the pixel format", formats[k].name);
        id<CAMetalDrawable> d = layer_frame(t, layer, pso, &f, formats[k].name, NULL);
        if (!d)
            continue;
        IOSurfaceRef surface = d.texture.iosurface;
        uint8_t px[8];
        const unsigned bpp = layer_pixel(formats[k].format, f.clear, px);

        CHECK(d.texture.pixelFormat == formats[k].format && surface != NULL, "formats.%s: the drawable's texture has the format and is on "
              "an IOSurface", formats[k].name);
        if (!surface)
            continue;
        amt_note("formats.%s: the surface is %#x ('%c%c%c%c'), %zu bytes a pixel, %zu a row", formats[k].name,
                 (unsigned)IOSurfaceGetPixelFormat(surface), (char)(IOSurfaceGetPixelFormat(surface) >> 24),
                 (char)(IOSurfaceGetPixelFormat(surface) >> 16), (char)(IOSurfaceGetPixelFormat(surface) >> 8),
                 (char)IOSurfaceGetPixelFormat(surface), IOSurfaceGetBytesPerElement(surface), IOSurfaceGetBytesPerRow(surface));
        if (!layer_surface_plain(surface, formats[k].format)) {
            amt_skip("formats.%s: the surface cannot be read by the CPU as this format on this device", formats[k].name);
            continue;
        }
        const size_t wrong = layer_surface_wrong(surface, formats[k].format, &f, formats[k].tol, NULL);
        CHECK(!wrong, "formats.%s: the surface holds the frame, in the bytes of the format (%zu of %d pixels wrong)", formats[k].name, wrong,
              W * H);
        snprintf(record, sizeof(record), "layer.formats.%s", formats[k].name);
        NSData *bytes = layer_surface_bytes(surface, bpp);
        /* (the two 10-bit formats are words, not bytes: compared exactly where they are equal, which is where a
         * machine rounds as the other does; the check above has the tolerance) */
        amt_record(record, formats[k].format == MTLPixelFormatRGBA16Float ? 'B' : 'U',
                   formats[k].format == MTLPixelFormatBGRA8Unorm || formats[k].format == MTLPixelFormatBGRA8Unorm_sRGB ? formats[k].tol : 255,
                   bytes.bytes, bytes.length);
    }
    return true;
}

static NSString *const g_layer_sample_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct SOut { float4 pos [[position]]; };\n"
     "vertex SOut sample_vs(uint vid [[vertex_id]])\n"
     "{\n"
     "    SOut out;\n"
     "    out.pos = float4(float((vid << 1) & 2) * 2.0 - 1.0, float(vid & 2) * 2.0 - 1.0, 0.0, 1.0);\n"
     "    return out;\n"
     "}\n"
     "fragment float4 sample_fs(SOut in [[stage_in]], texture2d<float> tex [[texture(0)]])\n"
     "{\n"
     "    return tex.read(uint2(in.pos.xy));\n"
     "}\n";

/* framebufferOnly = NO: the drawable's texture is one a program may read. */
static bool layer_readable(struct amt *t)
{
    enum { W = 48, H = 32 };
    static const struct layer_frame f = { { 0.0f, 0.25f, 0.5f, 1.0f }, { 0.75f, 1.0f, 0.25f, 1.0f } };
    id<MTLLibrary> lib = amt_library(t, g_layer_source, "readable"), slib = amt_library(t, g_layer_sample_source, "readable");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"layer_vs", @"layer_fs", MTLPixelFormatBGRA8Unorm, nil, "readable"),
                               sample = amt_pipeline(t, slib, @"sample_vs", @"sample_fs", MTLPixelFormatBGRA8Unorm, nil, "readable");
    CAMetalLayer *layer = layer_new(t, MTLPixelFormatBGRA8Unorm, W, H);
    static uint8_t want[W * H * 4];

    NEED(pso && sample && layer, "readable: two pipeline states and a CAMetalLayer");
    layer.framebufferOnly = NO;
    id<CAMetalDrawable> drawable = [layer nextDrawable];
    id<MTLTexture> tex = drawable.texture;
    NEED(tex != nil, "readable: a drawable with a texture");
    CHECK(!tex.isFramebufferOnly && (tex.usage & MTLTextureUsageShaderRead) && (tex.usage & MTLTextureUsageRenderTarget),
          "readable: the texture of a layer that is not framebufferOnly is not either, and is for rendering and for reading (usage %#lx)",
          (unsigned long)tex.usage);
    id<MTLTexture> copy = amt_texture2d(t, MTLPixelFormatBGRA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLCommandBuffer> cb = layer_draw(t, pso, drawable, &f, true);
    NEED(cb && copy, "readable: a render encoder on the drawable's texture, and a texture to draw it into");
    /* in the same command buffer: the drawable's texture read by a fragment function into another texture */
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(copy, 0, 0, 0, 0)];
    NEED(enc != nil, "readable: a second render encoder");
    [enc setRenderPipelineState:sample];
    [enc setFragmentTexture:tex atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "readable"))
        return false;
    uint8_t clear[8], tint[8];
    size_t on_edge = 0;
    layer_pixel(MTLPixelFormatBGRA8Unorm, f.clear, clear);
    layer_pixel(MTLPixelFormatBGRA8Unorm, f.tint, tint);
    NSData *blit = amt_read(t, tex, 0, 0, 4, "readable"), *sampled = amt_read(t, copy, 0, 0, 4, "readable");
    NEED(blit && sampled, "readable: the drawable's texture and the texture it was drawn into, read back by a blit");
    size_t bad_blit = 0, bad_sampled = 0;
    for (unsigned y = 0; y < H; y++) {
        for (unsigned x = 0; x < W; x++) {
            double edge;
            const bool in = layer_inside(x, y, W, H, &edge);
            const uint8_t *b = (const uint8_t *)blit.bytes + 4 * (y * W + x), *s = (const uint8_t *)sampled.bytes + 4 * (y * W + x);

            memcpy(want + 4 * (y * W + x), in ? tint : clear, 4);
            if (edge < 0.5) {
                on_edge++;
                memcpy(want + 4 * (y * W + x), b, 4);       /* (either; what was read stands) */
            }
            bad_blit += amt_diff_u8(b, want + 4 * (y * W + x), 4, 1, NULL) != 0;
            /* (what a function reads of the texture is what a blit reads, edge or not) */
            bad_sampled += amt_diff_u8(s, b, 4, 0, NULL) != 0;
        }
    }
    CHECK(!bad_blit, "readable: a blit reads the frame out of the drawable's texture (%zu of %d pixels wrong; %zu on an edge)", bad_blit,
          W * H, on_edge);
    CHECK(!bad_sampled, "readable: a fragment function of a later pass of the same command buffer reads the same out of it (%zu of %d "
          "pixels differ)", bad_sampled, W * H);
    IOSurfaceRef surface = tex.iosurface;
    if (surface && layer_surface_plain(surface, MTLPixelFormatBGRA8Unorm)) {
        NSData *bytes = layer_surface_bytes(surface, 4);

        CHECK(bytes.length == blit.length && !amt_diff_u8(bytes.bytes, blit.bytes, blit.length, 0, NULL), "readable: and the surface's "
              "bytes are what the blit read");
        amt_record("layer.readable.surface", 'U', 1, bytes.bytes, bytes.length);
    } else {
        CHECK(0, "readable: the surface of a readable layer is one the CPU can read");
    }
    return true;
}

/* Sizes, also ones whose rows the surface pads; and a size that changes between frames. */
static bool layer_sizes(struct amt *t)
{
    static const unsigned sizes[][2] = { { 1, 1 }, { 33, 17 }, { 100, 50 }, { 641, 479 }, { 1000, 700 } };
    static const struct layer_frame f = { { 0.5f, 0.25f, 1.0f, 1.0f }, { 0.0f, 1.0f, 0.5f, 1.0f } };
    id<MTLLibrary> lib = amt_library(t, g_layer_source, "sizes");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"layer_vs", @"layer_fs", MTLPixelFormatBGRA8Unorm, nil, "sizes");
    CAMetalLayer *layer = layer_new(t, MTLPixelFormatBGRA8Unorm, 8, 8);

    NEED(pso && layer, "sizes: a pipeline state and a CAMetalLayer");
    layer.framebufferOnly = NO;
    /* one layer, its size changed before each frame */
    for (unsigned k = 0; k < COUNT(sizes); k++) {
        const unsigned w = sizes[k][0], h = sizes[k][1];
        char record[64];

        layer.drawableSize = CGSizeMake(w, h);
        @autoreleasepool {
            id<CAMetalDrawable> d = layer_frame(t, layer, pso, &f, "sizes", NULL);
            if (!d)
                continue;
            IOSurfaceRef surface = d.texture.iosurface;

            CHECK(d.texture.width == w && d.texture.height == h && surface && IOSurfaceGetWidth(surface) == w && IOSurfaceGetHeight(surface) == h,
                  "sizes: after drawableSize was set to %u x %u the next drawable's texture and surface are that size (%lu x %lu)", w, h,
                  (unsigned long)d.texture.width, (unsigned long)d.texture.height);
            if (!surface || !layer_surface_plain(surface, MTLPixelFormatBGRA8Unorm)) {
                CHECK(0, "sizes: a surface the CPU can read");
                continue;
            }
            size_t edges = 0;
            const size_t wrong = layer_surface_wrong(surface, MTLPixelFormatBGRA8Unorm, &f, 1, &edges);
            CHECK(!wrong, "sizes: %u x %u (rows of %zu bytes in the surface): the surface holds the frame (%zu of %u pixels wrong; %zu on "
                  "an edge)", w, h, IOSurfaceGetBytesPerRow(surface), wrong, w * h, edges);
            snprintf(record, sizeof(record), "layer.sizes.%ux%u", w, h);
            NSData *bytes = layer_surface_bytes(surface, 4);
            amt_record(record, 'U', 1, bytes.bytes, bytes.length);
        }
    }
    return true;
}

/* maximumDrawableCount, and drawables taken several at a time. How many surfaces a layer keeps and when
 * nextDrawable waits is QuartzCore's affair, and for a layer that no display shows it is not what the property's
 * name says: on Apple's device as on the card, three drawables taken at once from a layer of two came on up to
 * four surfaces in all, the third after a wait of a second. So nothing of that is checked; it is noted (-v). What
 * is the device's: every one of those drawables has a texture, and its surface holds its frame. */
static bool layer_count(struct amt *t)
{
    enum { ROUNDS = 2 };
    static const struct layer_frame f = { { 0.0f, 0.0f, 0.0f, 1.0f }, { 1.0f, 1.0f, 1.0f, 1.0f } };
    id<MTLLibrary> lib = amt_library(t, g_layer_source, "count");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"layer_vs", @"layer_fs", MTLPixelFormatBGRA8Unorm, nil, "count");

    NEED(pso != nil, "count: a pipeline state");
    for (unsigned most = 2; most <= 3; most++) {
        CAMetalLayer *layer = layer_new(t, MTLPixelFormatBGRA8Unorm, 32, 32);
        uint32_t ids[ROUNDS * 3];
        unsigned n = 0, distinct = 0, wrong = 0;

        layer.framebufferOnly = NO;
        layer.maximumDrawableCount = most;
        CHECK(layer.maximumDrawableCount == most, "count: the layer takes a maximumDrawableCount of %u", most);
        for (unsigned round = 0; round < ROUNDS; round++) {
            @autoreleasepool {
                /* three drawables taken before any is drawn; then each drawn and presented */
                id<CAMetalDrawable> d[3] = { [layer nextDrawable], [layer nextDrawable], [layer nextDrawable] };

                for (unsigned k = 0; k < 3; k++) {
                    if (!d[k])
                        continue;
                    IOSurfaceRef surface = d[k].texture.iosurface;
                    id<MTLCommandBuffer> cb = layer_draw(t, pso, d[k], &f, true);

                    ids[n++] = surface ? IOSurfaceGetID(surface) : 0;
                    if (cb && amt_commit_wait(cb, "count") && surface && layer_surface_plain(surface, MTLPixelFormatBGRA8Unorm))
                        wrong += layer_surface_wrong(surface, MTLPixelFormatBGRA8Unorm, &f, 1, NULL) != 0;
                    else
                        wrong++;
                }
            }
        }
        for (unsigned k = 0; k < n; k++) {
            bool seen = false;

            for (unsigned j = 0; j < k; j++)
                seen |= ids[j] == ids[k];
            distinct += !seen;
        }
        amt_note("count: %u drawables taken three at a time from a layer with a maximumDrawableCount of %u came on %u surfaces", n, most,
                 distinct);
        CHECK(n == ROUNDS * 3 && !wrong, "count: with a maximumDrawableCount of %u, three drawables taken at a time, %d times: each came "
              "with a texture, and its surface held its frame when its command buffer had completed (%u drawables, %u wrong)", most, ROUNDS,
              n, wrong);
    }
    return true;
}

/* A colour space given to the layer is attached to its surfaces (the device is not asked: QuartzCore does it). */
static bool layer_colorspace(struct amt *t)
{
    static const struct layer_frame f = { { 1.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 1.0f, 0.0f, 1.0f } };
    static const struct { const char *name; const CFStringRef *space; } spaces[] = {
        { "sRGB", &kCGColorSpaceSRGB }, { "DisplayP3", &kCGColorSpaceDisplayP3 }, { "none", NULL },
    };
    id<MTLLibrary> lib = amt_library(t, g_layer_source, "colorspace");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"layer_vs", @"layer_fs", MTLPixelFormatBGRA8Unorm, nil, "colorspace");

    NEED(pso != nil, "colorspace: a pipeline state");
    for (unsigned k = 0; k < COUNT(spaces); k++) {
        CAMetalLayer *layer = layer_new(t, MTLPixelFormatBGRA8Unorm, 32, 24);
        CGColorSpaceRef space = spaces[k].space ? CGColorSpaceCreateWithName(*spaces[k].space) : NULL;

        layer.framebufferOnly = NO;
        layer.colorspace = space;
        id<CAMetalDrawable> d = layer_frame(t, layer, pso, &f, "colorspace", NULL);
        IOSurfaceRef surface = d.texture.iosurface;
        if (!surface) {
            CGColorSpaceRelease(space);
            continue;
        }
        CFTypeRef attached = IOSurfaceCopyValue(surface, kIOSurfaceColorSpace);
        CGColorSpaceRef back = attached ? CGColorSpaceCreateWithPropertyList(attached) : NULL;
        CFStringRef name = back ? CGColorSpaceCopyName(back) : NULL;
        char text[96] = "none";

        if (name)
            CFStringGetCString(name, text, sizeof(text), kCFStringEncodingUTF8);
        amt_note("colorspace.%s: the surface's colour space is %s", spaces[k].name, attached ? text : "not attached");
        if (space)
            CHECK(back && CFEqual(back, space), "colorspace.%s: the layer's colour space is the one attached to the drawable's surface (%s)",
                  spaces[k].name, text);
        const size_t wrong = layer_surface_plain(surface, MTLPixelFormatBGRA8Unorm) ?
                             layer_surface_wrong(surface, MTLPixelFormatBGRA8Unorm, &f, 1, NULL) : 1;
        CHECK(!wrong, "colorspace.%s: the bytes of the frame are what was drawn, whatever the colour space (%zu pixels wrong)", spaces[k].name,
              wrong);
        if (name)
            CFRelease(name);
        if (back)
            CGColorSpaceRelease(back);
        if (attached)
            CFRelease(attached);
        CGColorSpaceRelease(space);
    }
    return true;
}

/* The other ways to present, and a drawable that is not presented at all. */
static bool layer_present(struct amt *t)
{
    static const struct layer_frame f = { { 0.25f, 0.25f, 0.25f, 1.0f }, { 1.0f, 0.0f, 1.0f, 1.0f } };
    static const char *const ways[] = { "by_hand", "at_time", "after_duration", "by_hand_before_the_end" };
    id<MTLLibrary> lib = amt_library(t, g_layer_source, "present");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"layer_vs", @"layer_fs", MTLPixelFormatBGRA8Unorm, nil, "present");
    CAMetalLayer *layer = layer_new(t, MTLPixelFormatBGRA8Unorm, 32, 24);

    NEED(pso && layer, "present: a pipeline state and a CAMetalLayer");
    layer.framebufferOnly = NO;
    for (unsigned k = 0; k < COUNT(ways); k++) {
        @autoreleasepool {
            id<CAMetalDrawable> d = [layer nextDrawable];
            __block int presented = 0;
            dispatch_semaphore_t sem = dispatch_semaphore_create(0);
            NEED(d != nil, "present.%s: a drawable", ways[k]);
            id<MTLCommandBuffer> cb = layer_draw(t, pso, d, &f, false);
            NEED(cb != nil, "present.%s: a render encoder", ways[k]);
            [d addPresentedHandler:^(id<MTLDrawable> x) {
                presented++;
                dispatch_semaphore_signal(sem);
            }];
            const CFTimeInterval t0 = CACurrentMediaTime();
            if (k == 1)
                [cb presentDrawable:d atTime:t0 + 0.05];
            else if (k == 2)
                [cb presentDrawable:d afterMinimumDuration:1.0 / 60.0];
            [cb commit];
            if (k == 3) {
                /* (what a program does that presents by itself: as soon as the command buffer is scheduled; on the
                 * card's driver this wait returns when the card is done with a command buffer that draws into a
                 * drawable, so that what is presented is the frame) */
                [cb waitUntilScheduled];
                [d present];
            }
            [cb waitUntilCompleted];
            CHECK(cb.status == MTLCommandBufferStatusCompleted, "present.%s: the command buffer completed", ways[k]);
            if (k == 0)
                [d present];
            const bool told = !dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC));
            CHECK(told && presented == 1, "present.%s: the presented handler was called once (%d, %.1f ms after the commit)", ways[k], presented,
                  (CACurrentMediaTime() - t0) * 1000);
            IOSurfaceRef surface = d.texture.iosurface;
            const size_t wrong = surface && layer_surface_plain(surface, MTLPixelFormatBGRA8Unorm) ?
                                 layer_surface_wrong(surface, MTLPixelFormatBGRA8Unorm, &f, 1, NULL) : 1;
            CHECK(!wrong, "present.%s: the surface holds the frame (%zu pixels wrong)", ways[k], wrong);
        }
    }
    /* drawables that are drawn into and never presented: the layer has them back when they are let go of */
    for (int k = 0; k < 6; k++) {
        @autoreleasepool {
            id<CAMetalDrawable> d = [layer nextDrawable];
            NEED(d != nil, "present.never: drawable %d of six that are drawn into and never presented (each is let go of before the next)", k + 1);
            id<MTLCommandBuffer> cb = layer_draw(t, pso, d, &f, false);
            if (cb)
                amt_commit_wait(cb, "present.never");
        }
    }
    CHECK(1, "present.never: six drawables that were never presented, one after the other, on a layer of three");
    return true;
}

/* What a frame costs at a window's sizes: from the commit to the end of the wait, a frame of one clear and one
 * triangle, 40 of them (-v; the frame is checked once, the times are noted). */
static bool layer_cost(struct amt *t)
{
    static const unsigned sizes[][2] = { { 640, 480 }, { 1280, 720 }, { 2560, 1440 } };
    static const struct layer_frame f = { { 0.1f, 0.2f, 0.3f, 1.0f }, { 0.9f, 0.8f, 0.1f, 1.0f } };
    id<MTLLibrary> lib = amt_library(t, g_layer_source, "cost");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"layer_vs", @"layer_fs", MTLPixelFormatBGRA8Unorm, nil, "cost");

    NEED(pso != nil, "cost: a pipeline state");
    for (unsigned k = 0; k < COUNT(sizes); k++) {
        enum { FRAMES = 40 };
        CAMetalLayer *layer = layer_new(t, MTLPixelFormatBGRA8Unorm, sizes[k][0], sizes[k][1]);
        double total = 0, worst = 0, gpu = 0;
        size_t wrong = 0;

        for (unsigned n = 0; n < FRAMES + 4; n++) {
            @autoreleasepool {
                id<CAMetalDrawable> d = [layer nextDrawable];
                id<MTLCommandBuffer> cb = d ? layer_draw(t, pso, d, &f, true) : nil;
                NEED(cb != nil, "cost: a drawable and a render encoder");
                const double t0 = amt_ms();
                [cb commit];
                [cb waitUntilCompleted];
                const double ms = amt_ms() - t0;

                if (n >= 4) {           /* (the first frames make the surfaces) */
                    total += ms;
                    worst = MAX(worst, ms);
                    gpu += (cb.GPUEndTime - cb.GPUStartTime) * 1000;
                }
                if (n == FRAMES + 3 && layer_surface_plain(d.texture.iosurface, MTLPixelFormatBGRA8Unorm))
                    wrong = layer_surface_wrong(d.texture.iosurface, MTLPixelFormatBGRA8Unorm, &f, 1, NULL);
            }
        }
        CHECK(!wrong, "cost: %u x %u: the last frame's surface holds the frame (%zu pixels wrong)", sizes[k][0], sizes[k][1], wrong);
        amt_note("cost: %u x %u: %.2f ms a frame from commit to completed (the longest %.2f ms; %.2f ms of it between the GPU start and "
                 "end times), %.1f MiB a frame", sizes[k][0], sizes[k][1], total / FRAMES, worst, gpu / FRAMES,
                 sizes[k][0] * sizes[k][1] * 4 / 1048576.0);
    }
    return true;
}

/* What a layer's surfaces are, for the record of how this was built (-v; nothing is checked). */
static bool layer_probe(struct amt *t)
{
    static const unsigned sizes[][2] = { { 64, 48 }, { 1, 1 }, { 33, 17 }, { 100, 50 }, { 641, 479 }, { 1000, 700 }, { 2560, 1440 } };

    for (unsigned k = 0; k < 2 * COUNT(sizes); k++) {
        CAMetalLayer *layer = layer_new(t, MTLPixelFormatBGRA8Unorm, sizes[k / 2][0], sizes[k / 2][1]);

        layer.framebufferOnly = k % 2 == 0;
        id<CAMetalDrawable> d = [layer nextDrawable];
        id<MTLTexture> tex = d.texture;
        IOSurfaceRef s = tex.iosurface;
        amt_note("probe: %u x %u, framebufferOnly %d: texture usage %#lx, framebuffer only %d; surface format %#x, %zu bytes a row, %zu in "
                 "all, base %p, %zu planes", sizes[k / 2][0], sizes[k / 2][1], k % 2 == 0, (unsigned long)tex.usage, tex.isFramebufferOnly,
                 s ? (unsigned)IOSurfaceGetPixelFormat(s) : 0, s ? IOSurfaceGetBytesPerRow(s) : 0, s ? IOSurfaceGetAllocSize(s) : 0,
                 s ? IOSurfaceGetBaseAddress(s) : NULL, s ? IOSurfaceGetPlaneCount(s) : 0);
    }
    return true;
}

bool amt_part_layer(struct amt *t)
{
    RUN("basic", layer_basic(t));
    RUN("frames", layer_frames(t));
    RUN("formats", layer_formats(t));
    RUN("readable", layer_readable(t));
    RUN("sizes", layer_sizes(t));
    RUN("count", layer_count(t));
    RUN("colorspace", layer_colorspace(t));
    RUN("present", layer_present(t));
    RUN("scene", amt_window_scene_unseen(t, 90, 640, 480, true));
    RUN("scene_odd", amt_window_scene_unseen(t, 20, 333, 211, false));
    if (g_verbose) {
        RUN("cost", layer_cost(t));
        RUN("probe", layer_probe(t));
    }
    return true;
}
