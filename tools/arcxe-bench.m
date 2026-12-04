/* SPDX-License-Identifier: MIT */
/*
 * arcxe-bench: how fast the card does a few plain things through Metal's public interface, each timed.
 *
 * It checks nothing (tools/arcxe-metal does); it prints numbers, so that two builds of the driver, or the card and
 * another device, can be compared. Each test prints one line:
 *
 *   <name>  <figure> <unit>   (ms per frame: median, best; processor time in this process: user and system)
 *
 *   draws     one pass of 10,000 small textured quads at 1920x1080: a buffer offset each draw, a texture every
 *             16 draws. The time to encode, and the time from commit to completed.
 *   state     the same with a pipeline state, a buffer and a texture set anew at every draw
 *   fill      64 blended, textured full-screen layers at 2560x1440: what the card fills
 *   depth     the same 64 layers front to back with a depth test: all but the first are rejected
 *   geometry  20 draws of a 500,000-triangle indexed mesh
 *   compute   a kernel with a loop of 64 steps over every pixel of a 2048x2048 texture
 *   submit    tiny command buffers, each committed and waited for (microseconds a round trip), and the same
 *             committed all at once and the last one waited for
 *   upload    replaceRegion of a 1024x1024 texture, and a shared buffer written and blitted to a private one
 *   readback  getBytes of a 1024x1024 texture
 *   alloc     buffers of 64 KiB and textures of 512x512 made and released
 *   frame     what a small program's frame is: a pass of 200 draws, committed, and the frame before waited for
 *
 * Usage: arcxe-bench [--ref] [--bundle <ArcXeMTLDriver.bundle>] [--only <name>[,<name>...]] [--frames <n>]
 *   --ref      this Mac's own device (any Mac), for a look at the program itself
 *   --bundle   FOR DEVELOPMENT: the class of this bundle, asked directly (run with ARCXE_METAL=0 where the
 *              installed bundle is loaded into every process), as tools/arcxe-metal does
 *   --frames   frames timed per test (default 30), after 3 that are not
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#include <dlfcn.h>
#include <mach/mach_time.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>

@interface NSObject (ArcXeMetalDriverClass)
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

static id<MTLDevice> g_dev;
static id<MTLCommandQueue> g_queue;
static int g_frames = 30;
static const char *g_only;

static double now_ms(void)
{
    static mach_timebase_info_data_t tb;

    if (!tb.denom)
        mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static void cpu_ms(double *user, double *sys)
{
    struct rusage ru;

    getrusage(RUSAGE_SELF, &ru);
    *user = ru.ru_utime.tv_sec * 1e3 + ru.ru_utime.tv_usec / 1e3;
    *sys = ru.ru_stime.tv_sec * 1e3 + ru.ru_stime.tv_usec / 1e3;
}

static int cmp_double(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

struct series {
    double v[1024];
    int n;
    double user0, sys0, user, sys;
};

static void series_begin(struct series *s)
{
    s->n = 0;
    cpu_ms(&s->user0, &s->sys0);
}

static void series_add(struct series *s, double v)
{
    if (s->n < 1024)
        s->v[s->n++] = v;
}

static void series_end(struct series *s)
{
    double u, k;

    cpu_ms(&u, &k);
    s->user = (u - s->user0) / (s->n ? s->n : 1);
    s->sys = (k - s->sys0) / (s->n ? s->n : 1);
    qsort(s->v, (size_t)s->n, sizeof(s->v[0]), cmp_double);
}

static double series_median(const struct series *s) { return s->n ? s->v[s->n / 2] : 0; }
static double series_best(const struct series *s) { return s->n ? s->v[0] : 0; }

static bool want(const char *name)
{
    if (!g_only)
        return true;
    const size_t len = strlen(name);
    for (const char *p = g_only; *p;) {
        const char *e = strchr(p, ',');
        const size_t n = e ? (size_t)(e - p) : strlen(p);

        if (n == len && !strncmp(p, name, n))
            return true;
        p += n + (e ? 1 : 0);
    }
    return false;
}

static NSString *const kSource = @
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct PerDraw { float4 rect; float4 color; };\n"
    "struct V { float4 pos [[position]]; float2 uv; float4 color; };\n"
    "vertex V quad_vs(uint vid [[vertex_id]], const device PerDraw *d [[buffer(1)]]) {\n"
    "    float2 c = float2(vid & 1, (vid >> 1) & 1);\n"
    "    V o; o.pos = float4(d->rect.xy + c * d->rect.zw, 0.5, 1.0); o.uv = c; o.color = d->color; return o;\n"
    "}\n"
    "fragment float4 quad_fs(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "    return t.sample(s, in.uv) * in.color;\n"
    "}\n"
    "struct Layer { float4 depth_alpha; };\n"
    "vertex V layer_vs(uint vid [[vertex_id]], const device Layer *l [[buffer(1)]]) {\n"
    "    float2 c = float2((vid << 1) & 2, vid & 2);\n"
    "    V o; o.pos = float4(c * 2.0 - 1.0, l->depth_alpha.x, 1.0); o.uv = c * 4.0;\n"
    "    o.color = float4(1.0, 1.0, 1.0, l->depth_alpha.y); return o;\n"
    "}\n"
    "struct MV { float4 pos [[position]]; float3 n; };\n"
    "vertex MV mesh_vs(uint vid [[vertex_id]], const device packed_float3 *p [[buffer(0)]],\n"
    "                  const device float4x4 *m [[buffer(1)]]) {\n"
    "    MV o; float3 v = float3(p[vid]); o.pos = m[0] * float4(v, 1.0); o.n = normalize(v); return o;\n"
    "}\n"
    "fragment float4 mesh_fs(MV in [[stage_in]]) { return float4(in.n * 0.5 + 0.5, 1.0); }\n"
    "kernel void loop_k(texture2d<float, access::write> out [[texture(0)]], uint2 id [[thread_position_in_grid]]) {\n"
    "    float2 z = float2(0.0), c = (float2(id) / 2048.0 - 0.5) * 3.0; float n = 0.0;\n"
    "    for (int i = 0; i < 64; i++) { z = float2(z.x * z.x - z.y * z.y, 2.0 * z.x * z.y) + c; n += dot(z, z) < 4.0 ? 1.0 : 0.0; }\n"
    "    out.write(float4(n / 64.0, z.x, z.y, 1.0), id);\n"
    "}\n";

static id<MTLLibrary> g_lib;

static id<MTLRenderPipelineState> pipeline(NSString *vs, NSString *fs, MTLPixelFormat color, MTLPixelFormat depth, bool blend)
{
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    NSError *error = nil;

    d.vertexFunction = [g_lib newFunctionWithName:vs];
    d.fragmentFunction = [g_lib newFunctionWithName:fs];
    d.colorAttachments[0].pixelFormat = color;
    d.depthAttachmentPixelFormat = depth;
    if (blend) {
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
    }
    id<MTLRenderPipelineState> p = [g_dev newRenderPipelineStateWithDescriptor:d error:&error];
    if (!p) {
        fprintf(stderr, "no pipeline %s/%s: %s\n", vs.UTF8String, fs.UTF8String, error.localizedDescription.UTF8String);
        exit(1);
    }
    return p;
}

/* the storage a device gives a texture unasked: the one replaceRegion and getBytes work on, on every device */
static const MTLStorageMode kStorageDefault = (MTLStorageMode)99;

static id<MTLTexture> texture(MTLPixelFormat f, NSUInteger w, NSUInteger h, MTLTextureUsage usage, MTLStorageMode mode)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:w height:h mipmapped:NO];

    d.usage = usage;
    if (mode != kStorageDefault)
        d.storageMode = mode;
    id<MTLTexture> t = [g_dev newTextureWithDescriptor:d];
    if (!t) {
        fprintf(stderr, "no texture %lux%lu\n", (unsigned long)w, (unsigned long)h);
        exit(1);
    }
    return t;
}

/* A texture with something in it: a checker of two greys, written with replaceRegion. */
static id<MTLTexture> checker(NSUInteger size, uint8_t a, uint8_t b)
{
    id<MTLTexture> t = texture(MTLPixelFormatRGBA8Unorm, size, size, MTLTextureUsageShaderRead, kStorageDefault);
    uint8_t *px = malloc(size * size * 4);

    for (NSUInteger y = 0; y < size; y++)
        for (NSUInteger x = 0; x < size; x++) {
            const uint8_t v = ((x >> 4) ^ (y >> 4)) & 1 ? a : b;
            uint8_t *p = px + (y * size + x) * 4;
            p[0] = v; p[1] = (uint8_t)(v ^ 0x55); p[2] = (uint8_t)(255 - v); p[3] = 255;
        }
    [t replaceRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:0 withBytes:px bytesPerRow:size * 4];
    free(px);
    return t;
}

static id<MTLSamplerState> sampler(void)
{
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];

    d.minFilter = d.magFilter = MTLSamplerMinMagFilterLinear;
    d.sAddressMode = d.tAddressMode = MTLSamplerAddressModeRepeat;
    return [g_dev newSamplerStateWithDescriptor:d];
}

static MTLRenderPassDescriptor *pass(id<MTLTexture> color, id<MTLTexture> depth)
{
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];

    p.colorAttachments[0].texture = color;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].clearColor = MTLClearColorMake(0.1, 0.2, 0.3, 1.0);
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    if (depth) {
        p.depthAttachment.texture = depth;
        p.depthAttachment.loadAction = MTLLoadActionClear;
        p.depthAttachment.clearDepth = 1.0;
        p.depthAttachment.storeAction = MTLStoreActionDontCare;
    }
    return p;
}

static void line(const char *name, double figure, const char *unit, const struct series *s, const char *more)
{
    printf("%-9s %12.1f %-12s frame %8.3f ms median, %8.3f best; cpu %7.3f user %7.3f sys%s%s\n", name, figure, unit,
           series_median(s), series_best(s), s->user, s->sys, more && more[0] ? "; " : "", more ? more : "");
    fflush(stdout);
}

/* draws / state: 10,000 quads in one pass */
static void bench_draws(bool heavy)
{
    enum { N = 10000 };
    struct PerDraw { float rect[4], color[4]; };
    id<MTLTexture> target = texture(MTLPixelFormatBGRA8Unorm, 1920, 1080, MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    id<MTLTexture> depth = texture(MTLPixelFormatDepth32Float, 1920, 1080, MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    id<MTLRenderPipelineState> p[2] = { pipeline(@"quad_vs", @"quad_fs", MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float, false),
                                        pipeline(@"quad_vs", @"quad_fs", MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float, true) };
    id<MTLTexture> tex[4] = { checker(64, 255, 64), checker(64, 200, 0), checker(64, 128, 255), checker(64, 32, 220) };
    id<MTLSamplerState> smp = sampler();
    id<MTLBuffer> per[2] = { [g_dev newBufferWithLength:N * sizeof(struct PerDraw) options:MTLResourceStorageModeShared],
                             [g_dev newBufferWithLength:N * sizeof(struct PerDraw) options:MTLResourceStorageModeShared] };
    struct series total, encode;

    for (int b = 0; b < 2; b++) {
        struct PerDraw *d = per[b].contents;
        for (int i = 0; i < N; i++) {
            const float x = (float)(i % 100) / 50.0f - 1.0f, y = (float)(i / 100) / 50.0f - 1.0f;
            d[i] = (struct PerDraw){ { x, y, 0.018f, 0.018f }, { 1.0f, (float)(i & 7) / 7.0f, b ? 0.5f : 1.0f, 0.8f } };
        }
    }
    for (int f = -3; f < g_frames; f++) {
        if (f == 0) {
            series_begin(&total);
            encode.n = 0;
        }
        @autoreleasepool {
            const double t0 = now_ms();
            id<MTLCommandBuffer> cb = [g_queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(target, depth)];

            [e setRenderPipelineState:p[0]];
            [e setFragmentSamplerState:smp atIndex:0];
            [e setVertexBuffer:per[0] offset:0 atIndex:1];
            [e setFragmentTexture:tex[0] atIndex:0];
            for (int i = 0; i < N; i++) {
                if (heavy) {
                    [e setRenderPipelineState:p[i & 1]];
                    [e setVertexBuffer:per[i & 1] offset:(NSUInteger)i * sizeof(struct PerDraw) atIndex:1];
                    [e setFragmentTexture:tex[i & 3] atIndex:0];
                } else {
                    if (!(i & 15))
                        [e setFragmentTexture:tex[(i >> 4) & 3] atIndex:0];
                    [e setVertexBufferOffset:(NSUInteger)i * sizeof(struct PerDraw) atIndex:1];
                }
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            }
            [e endEncoding];
            const double t1 = now_ms();
            [cb commit];
            [cb waitUntilCompleted];
            const double t2 = now_ms();
            if (f >= 0) {
                series_add(&total, t2 - t0);
                series_add(&encode, t1 - t0);
            }
        }
    }
    series_end(&total);
    qsort(encode.v, (size_t)encode.n, sizeof(encode.v[0]), cmp_double);
    char more[128];
    snprintf(more, sizeof(more), "encode %.3f ms median (%.0f ns a draw), commit to completed %.3f ms",
             series_median(&encode), series_median(&encode) * 1e6 / N, series_median(&total) - series_median(&encode));
    line(heavy ? "state" : "draws", N / series_median(&total), "kdraws/s", &total, more);
}

/* fill / depth: 64 full-screen layers at 2560x1440 */
static void bench_fill(bool with_depth)
{
    enum { LAYERS = 64, W = 2560, H = 1440 };
    id<MTLTexture> target = texture(MTLPixelFormatBGRA8Unorm, W, H, MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    id<MTLTexture> depth = with_depth ? texture(MTLPixelFormatDepth32Float, W, H, MTLTextureUsageRenderTarget, MTLStorageModePrivate) : nil;
    id<MTLRenderPipelineState> p = pipeline(@"layer_vs", @"quad_fs", MTLPixelFormatBGRA8Unorm,
                                            with_depth ? MTLPixelFormatDepth32Float : MTLPixelFormatInvalid, !with_depth);
    id<MTLTexture> tex = checker(1024, 255, 96);
    id<MTLSamplerState> smp = sampler();
    id<MTLBuffer> layers = [g_dev newBufferWithLength:LAYERS * 16 options:MTLResourceStorageModeShared];
    id<MTLDepthStencilState> ds = nil;
    struct series s;

    for (int i = 0; i < LAYERS; i++) {
        float *l = (float *)layers.contents + i * 4;
        l[0] = with_depth ? 0.1f + 0.8f * (float)i / LAYERS : 0.5f;      /* front to back */
        l[1] = 0.5f;
    }
    if (with_depth) {
        MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
        d.depthCompareFunction = MTLCompareFunctionLess;
        d.depthWriteEnabled = YES;
        ds = [g_dev newDepthStencilStateWithDescriptor:d];
    }
    for (int f = -3; f < g_frames; f++) {
        if (f == 0)
            series_begin(&s);
        @autoreleasepool {
            const double t0 = now_ms();
            id<MTLCommandBuffer> cb = [g_queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(target, depth)];

            [e setRenderPipelineState:p];
            if (ds)
                [e setDepthStencilState:ds];
            [e setFragmentSamplerState:smp atIndex:0];
            [e setFragmentTexture:tex atIndex:0];
            [e setVertexBuffer:layers offset:0 atIndex:1];
            for (int i = 0; i < LAYERS; i++) {
                [e setVertexBufferOffset:(NSUInteger)i * 16 atIndex:1];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (f >= 0)
                series_add(&s, now_ms() - t0);
        }
    }
    series_end(&s);
    line(with_depth ? "depth" : "fill", (double)LAYERS * W * H / 1e6 / series_median(&s), "Gpixel/s", &s, NULL);
}

static void bench_geometry(void)
{
    enum { GRID = 500, DRAWS = 20 };       /* 500 x 500 quads = 500,000 triangles */
    const NSUInteger nv = (GRID + 1) * (GRID + 1), ni = GRID * GRID * 6;
    id<MTLTexture> target = texture(MTLPixelFormatBGRA8Unorm, 1920, 1080, MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    id<MTLTexture> depth = texture(MTLPixelFormatDepth32Float, 1920, 1080, MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    id<MTLRenderPipelineState> p = pipeline(@"mesh_vs", @"mesh_fs", MTLPixelFormatBGRA8Unorm, MTLPixelFormatDepth32Float, false);
    id<MTLBuffer> vb = [g_dev newBufferWithLength:nv * 12 options:MTLResourceStorageModeShared];
    id<MTLBuffer> ib = [g_dev newBufferWithLength:ni * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> mb = [g_dev newBufferWithLength:DRAWS * 64 options:MTLResourceStorageModeShared];
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    struct series s;

    dd.depthCompareFunction = MTLCompareFunctionLess;
    dd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> ds = [g_dev newDepthStencilStateWithDescriptor:dd];
    float *v = vb.contents;
    uint32_t *ix = ib.contents;
    for (int y = 0; y <= GRID; y++)
        for (int x = 0; x <= GRID; x++) {
            *v++ = (float)x / GRID * 2.0f - 1.0f;
            *v++ = (float)y / GRID * 2.0f - 1.0f;
            *v++ = 0.3f * sinf((float)x * 0.05f) * cosf((float)y * 0.05f);
        }
    for (int y = 0; y < GRID; y++)
        for (int x = 0; x < GRID; x++) {
            const uint32_t a = (uint32_t)(y * (GRID + 1) + x), b = a + 1, c = a + GRID + 1, d = c + 1;
            *ix++ = a; *ix++ = b; *ix++ = c; *ix++ = b; *ix++ = d; *ix++ = c;
        }
    for (int i = 0; i < DRAWS; i++) {
        float *m = (float *)mb.contents + i * 16;
        const float sc = 0.2f + 0.03f * (float)i;
        memset(m, 0, 64);
        m[0] = sc; m[5] = sc; m[10] = 0.5f; m[14] = 0.5f; m[15] = 1.0f;
    }
    for (int f = -3; f < g_frames; f++) {
        if (f == 0)
            series_begin(&s);
        @autoreleasepool {
            const double t0 = now_ms();
            id<MTLCommandBuffer> cb = [g_queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(target, depth)];

            [e setRenderPipelineState:p];
            [e setDepthStencilState:ds];
            [e setVertexBuffer:vb offset:0 atIndex:0];
            [e setVertexBuffer:mb offset:0 atIndex:1];
            for (int i = 0; i < DRAWS; i++) {
                [e setVertexBufferOffset:(NSUInteger)i * 64 atIndex:1];
                [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:ni indexType:MTLIndexTypeUInt32 indexBuffer:ib indexBufferOffset:0];
            }
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (f >= 0)
                series_add(&s, now_ms() - t0);
        }
    }
    series_end(&s);
    line("geometry", (double)DRAWS * GRID * GRID * 2 / 1e3 / series_median(&s), "Mtriangles/s", &s, NULL);
}

static void bench_compute(void)
{
    enum { SIZE = 2048 };
    NSError *error = nil;
    id<MTLComputePipelineState> p = [g_dev newComputePipelineStateWithFunction:[g_lib newFunctionWithName:@"loop_k"] error:&error];
    id<MTLTexture> out = texture(MTLPixelFormatRGBA32Float, SIZE, SIZE, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead, MTLStorageModePrivate);
    struct series s;

    if (!p) {
        fprintf(stderr, "no compute pipeline: %s\n", error.localizedDescription.UTF8String);
        return;
    }
    for (int f = -3; f < g_frames; f++) {
        if (f == 0)
            series_begin(&s);
        @autoreleasepool {
            const double t0 = now_ms();
            id<MTLCommandBuffer> cb = [g_queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];

            [e setComputePipelineState:p];
            [e setTexture:out atIndex:0];
            [e dispatchThreadgroups:MTLSizeMake(SIZE / 8, SIZE / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (f >= 0)
                series_add(&s, now_ms() - t0);
        }
    }
    series_end(&s);
    line("compute", (double)SIZE * SIZE * 64 / 1e6 / series_median(&s), "Gsteps/s", &s, NULL);
}

static void bench_submit(void)
{
    enum { N = 500 };
    id<MTLBuffer> a = [g_dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [g_dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    struct series s;

    for (int f = -1; f < (g_frames + 9) / 10; f++) {
        if (f == 0)
            series_begin(&s);
        for (int i = 0; i < N; i++) {
            @autoreleasepool {
                const double t0 = now_ms();
                id<MTLCommandBuffer> cb = [g_queue commandBuffer];
                id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];

                [e copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:64];
                [e endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (f >= 0)
                    series_add(&s, now_ms() - t0);
            }
        }
    }
    series_end(&s);
    line("submit", series_median(&s) * 1e3, "us/roundtrip", &s, NULL);

    for (int f = -1; f < (g_frames + 9) / 10; f++) {
        if (f == 0)
            series_begin(&s);
        @autoreleasepool {
            const double t0 = now_ms();
            id<MTLCommandBuffer> last = nil;

            for (int i = 0; i < N; i++) {
                id<MTLCommandBuffer> cb = [g_queue commandBuffer];
                id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];

                [e copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:64];
                [e endEncoding];
                [cb commit];
                last = cb;
            }
            [last waitUntilCompleted];
            if (f >= 0)
                series_add(&s, (now_ms() - t0) / N);
        }
    }
    series_end(&s);
    s.user /= N;
    s.sys /= N;
    line("submit-q", series_median(&s) * 1e3, "us/commit", &s, "500 committed, the last waited for");
}

static void bench_upload(void)
{
    enum { SIZE = 1024, N = 20 };
    id<MTLTexture> t = texture(MTLPixelFormatBGRA8Unorm, SIZE, SIZE, MTLTextureUsageShaderRead, kStorageDefault);
    uint8_t *px = malloc(SIZE * SIZE * 4);
    struct series s;

    memset(px, 0x5a, SIZE * SIZE * 4);
    for (int f = -3; f < g_frames; f++) {
        if (f == 0)
            series_begin(&s);
        const double t0 = now_ms();
        @autoreleasepool {
            for (int i = 0; i < N; i++)
                [t replaceRegion:MTLRegionMake2D(0, 0, SIZE, SIZE) mipmapLevel:0 withBytes:px bytesPerRow:SIZE * 4];
        }
        if (f >= 0)
            series_add(&s, (now_ms() - t0) / N);
    }
    series_end(&s);
    s.user /= N;
    s.sys /= N;
    line("upload", 4.0 / series_median(&s) * 1e3, "MiB/s", &s, "replaceRegion 1024x1024");

    /* a shared buffer written by the processor and blitted to a private one: what a streamed vertex buffer costs */
    const NSUInteger len = 16u << 20;
    id<MTLBuffer> shared = [g_dev newBufferWithLength:len options:MTLResourceStorageModeShared];
    id<MTLBuffer> priv = [g_dev newBufferWithLength:len options:MTLResourceStorageModePrivate];
    uint8_t *src = malloc(len);
    memset(src, 0xa5, len);
    struct series w;
    for (int f = -3; f < g_frames; f++) {
        if (f == 0) {
            series_begin(&s);
            w.n = 0;
        }
        @autoreleasepool {
            const double t0 = now_ms();
            memcpy(shared.contents, src, len);
            const double t1 = now_ms();
            id<MTLCommandBuffer> cb = [g_queue commandBuffer];
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];

            [e copyFromBuffer:shared sourceOffset:0 toBuffer:priv destinationOffset:0 size:len];
            [e endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (f >= 0) {
                series_add(&s, now_ms() - t0);
                series_add(&w, t1 - t0);
            }
        }
    }
    series_end(&s);
    qsort(w.v, (size_t)w.n, sizeof(w.v[0]), cmp_double);
    char more[128];
    snprintf(more, sizeof(more), "16 MiB written to a shared buffer at %.0f MiB/s, then blitted", 16.0 / series_median(&w) * 1e3);
    line("stream", 16.0 / series_median(&s) * 1e3, "MiB/s", &s, more);
    free(src);
    free(px);
}

static void bench_readback(void)
{
    enum { SIZE = 1024, N = 10 };
    id<MTLTexture> t = texture(MTLPixelFormatBGRA8Unorm, SIZE, SIZE, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, kStorageDefault);
    uint8_t *px = malloc(SIZE * SIZE * 4);
    struct series s;

    memset(px, 0x33, SIZE * SIZE * 4);
    [t replaceRegion:MTLRegionMake2D(0, 0, SIZE, SIZE) mipmapLevel:0 withBytes:px bytesPerRow:SIZE * 4];
    for (int f = -3; f < g_frames; f++) {
        if (f == 0)
            series_begin(&s);
        const double t0 = now_ms();
        @autoreleasepool {
            for (int i = 0; i < N; i++)
                [t getBytes:px bytesPerRow:SIZE * 4 fromRegion:MTLRegionMake2D(0, 0, SIZE, SIZE) mipmapLevel:0];
        }
        if (f >= 0)
            series_add(&s, (now_ms() - t0) / N);
    }
    series_end(&s);
    s.user /= N;
    s.sys /= N;
    line("readback", 4.0 / series_median(&s) * 1e3, "MiB/s", &s, "getBytes 1024x1024");
    free(px);
}

static void bench_alloc(void)
{
    enum { N = 500 };
    struct series s;

    for (int f = -1; f < (g_frames + 9) / 10; f++) {
        if (f == 0)
            series_begin(&s);
        @autoreleasepool {
            const double t0 = now_ms();
            for (int i = 0; i < N; i++) {
                id<MTLBuffer> b = [g_dev newBufferWithLength:65536 options:MTLResourceStorageModeShared];
                ((volatile uint8_t *)b.contents)[0] = 1;
            }
            if (f >= 0)
                series_add(&s, (now_ms() - t0) / N);
        }
    }
    series_end(&s);
    s.user /= N;
    s.sys /= N;
    line("alloc-buf", series_median(&s) * 1e3, "us/buffer", &s, "64 KiB shared, made, touched and released");
    for (int f = -1; f < (g_frames + 9) / 10; f++) {
        if (f == 0)
            series_begin(&s);
        @autoreleasepool {
            const double t0 = now_ms();
            for (int i = 0; i < N / 5; i++)
                (void)texture(MTLPixelFormatBGRA8Unorm, 512, 512, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, MTLStorageModePrivate);
            if (f >= 0)
                series_add(&s, (now_ms() - t0) / (N / 5));
        }
    }
    series_end(&s);
    s.user /= N / 5;
    s.sys /= N / 5;
    line("alloc-tex", series_median(&s) * 1e3, "us/texture", &s, "512x512 private, made and released");
}

/* frame: a small program's frame, never waiting for the frame it has just committed */
static void bench_frame(void)
{
    enum { N = 200 };
    struct PerDraw { float rect[4], color[4]; };
    id<MTLTexture> target[2] = { texture(MTLPixelFormatBGRA8Unorm, 1920, 1080, MTLTextureUsageRenderTarget, MTLStorageModePrivate),
                                 texture(MTLPixelFormatBGRA8Unorm, 1920, 1080, MTLTextureUsageRenderTarget, MTLStorageModePrivate) };
    id<MTLRenderPipelineState> p = pipeline(@"quad_vs", @"quad_fs", MTLPixelFormatBGRA8Unorm, MTLPixelFormatInvalid, true);
    id<MTLTexture> tex = checker(256, 255, 64);
    id<MTLSamplerState> smp = sampler();
    id<MTLBuffer> per = [g_dev newBufferWithLength:N * sizeof(struct PerDraw) options:MTLResourceStorageModeShared];
    struct PerDraw *d = per.contents;
    id<MTLCommandBuffer> before = nil;
    struct series s;
    const int frames = g_frames * 20;

    for (int i = 0; i < N; i++)
        d[i] = (struct PerDraw){ { (float)(i % 20) / 10.0f - 1.0f, (float)(i / 20) / 5.0f - 1.0f, 0.09f, 0.18f }, { 1, 1, 1, 0.7f } };
    for (int f = -20; f < frames; f++) {
        if (f == 0)
            series_begin(&s);
        @autoreleasepool {
            const double t0 = now_ms();
            id<MTLCommandBuffer> cb = [g_queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass(target[f & 1], nil)];

            [e setRenderPipelineState:p];
            [e setFragmentSamplerState:smp atIndex:0];
            [e setFragmentTexture:tex atIndex:0];
            [e setVertexBuffer:per offset:0 atIndex:1];
            for (int i = 0; i < N; i++) {
                [e setVertexBufferOffset:(NSUInteger)i * sizeof(struct PerDraw) atIndex:1];
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            }
            [e endEncoding];
            [cb commit];
            [before waitUntilCompleted];
            before = cb;
            if (f >= 0 && s.n < 1024)
                series_add(&s, now_ms() - t0);
        }
    }
    [before waitUntilCompleted];
    series_end(&s);
    s.user = s.user * s.n / frames;
    s.sys = s.sys * s.n / frames;
    line("frame", 1e3 / series_median(&s), "frames/s", &s, "200 draws a frame, one frame in flight");
}

static id<MTLDevice> device_from_bundle(const char *dir)
{
    NSString *path = [[NSURL fileURLWithPath:@(dir)] URLByStandardizingPath].path;
    NSBundle *bundle = [NSBundle bundleWithPath:path];
    NSError *error = nil;

    if (![bundle loadAndReturnError:&error]) {
        fprintf(stderr, "the bundle at %s does not load: %s\n", path.UTF8String, error ? error.localizedDescription.UTF8String : "no bundle there");
        return nil;
    }
    Class cls = [bundle classNamed:@"ArcXeMTLDevice"];
    const char *env = getenv("ARCXE_METAL");

    /* as in tools/arcxe-metal.m: where the installed bundle is in this process too, take this bundle's own class */
    if (env && env[0] == '0' && !env[1]) {
        void *image = dlopen(bundle.executablePath.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
        void *own = image ? dlsym(image, "OBJC_CLASS_$_ArcXeMTLDevice") : NULL;

        if (own) {
            cls = (__bridge Class)own;
            setenv("ARCXE_METAL", "1", 1);
        }
    }
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ArcXeAccelerator"));

    if (!service)
        service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ArcXe"));
    return cls ? [[cls alloc] initWithAcceleratorPort:service] : nil;
}

int main(int argc, char **argv)
{
    bool ref = false;
    const char *bundle = NULL;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--ref"))
            ref = true;
        else if (!strcmp(argv[i], "--bundle") && i + 1 < argc)
            bundle = argv[++i];
        else if (!strcmp(argv[i], "--only") && i + 1 < argc)
            g_only = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            g_frames = atoi(argv[++i]);
        else {
            fprintf(stderr, "usage: arcxe-bench [--ref] [--bundle <ArcXeMTLDriver.bundle>] [--only <name>[,<name>...]] [--frames <n>]\n"
                            "  names: draws state fill depth geometry compute submit upload readback alloc frame\n");
            return 2;
        }
    }
    if (g_frames < 1 || g_frames > 1000)
        g_frames = 30;
    @autoreleasepool {
        if (ref)
            g_dev = MTLCreateSystemDefaultDevice();
        else if (bundle)
            g_dev = device_from_bundle(bundle);
        else
            for (id<MTLDevice> d in MTLCopyAllDevices())
                if ([d.name containsString:@"Arc"] && !g_dev)
                    g_dev = d;
        if (!g_dev) {
            fprintf(stderr, "no device\n");
            return 1;
        }
        printf("arcxe-bench on %s, %d frames a test\n", g_dev.name.UTF8String, g_frames);
        g_queue = [g_dev newCommandQueue];
        NSError *error = nil;
        const double t0 = now_ms();
        g_lib = [g_dev newLibraryWithSource:kSource options:nil error:&error];
        if (!g_lib) {
            fprintf(stderr, "the library does not compile: %s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        printf("library compiled in %.1f ms\n", now_ms() - t0);
        if (want("draws")) bench_draws(false);
        if (want("state")) bench_draws(true);
        if (want("fill")) bench_fill(false);
        if (want("depth")) bench_fill(true);
        if (want("geometry")) bench_geometry();
        if (want("compute")) bench_compute();
        if (want("submit")) bench_submit();
        if (want("upload")) bench_upload();
        if (want("readback")) bench_readback();
        if (want("alloc")) bench_alloc();
        if (want("frame")) bench_frame();
    }
    return 0;
}
