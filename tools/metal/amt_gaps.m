/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal, part "gaps": what the driver had and could not do, or had and had never run.
 *
 *   The three limits the parts before this one knew of:
 *     sampler_pixel.*   a sampler state with normalizedCoordinates NO, nearest and linear, in a fragment function
 *                       and in a kernel, and taken in turn with an ordinary sampler in one encoder
 *     indirect_gpu      two dispatches whose numbers of threadgroups the card itself wrote, in the same command
 *                       buffer: what a kernel is told of the size of the grid
 *     handler_waits     a completed handler that waits for a later command buffer of the same queue (the card's
 *                       driver only: Apple's device waits for ever there)
 *     simd_groups       the threads the device calls a SIMD group run in step: what one hands another through
 *                       threadgroup memory across a simdgroup_barrier arrives
 *     new_texture_zero  a new texture reads as zeroes, also one made on memory the process just let go of (the
 *                       card's driver only: Metal does not say, and Apple's device does not always)
 *     target_read       a pass that reads its own colour attachment through a texture after a memory barrier for
 *                       render targets (what Core Animation's renderer does on a GPU without framebuffer fetch)
 *   What was written and had never run:
 *     row_bytes_product (a kernel the translator must build on device addresses),
 *     tex1d, tex1d_array, cube_array, swizzle, resolve_depth (sample 0, minimum, maximum), resolve_stencil (and the
 *     stencil of the sample the depth filter chose),
 *     alpha_to_one, metallib (a library from the bytes of a .metallib and from a file),
 *     format.BGR10A2Unorm, format.BC4_RSnorm, format.BC5_RGSnorm, format.BC6H_RGBUfloat, format.BC6H_RGBFloat
 *
 * Every test computes what it expects on the CPU and must pass on Apple's own device (--ref).
 */
#import "amt.h"
#import "amt_more.h"
#import "amt_metallib.h"

#include <dispatch/dispatch.h>

/* --- what the tests share -------------------------------------------------------------------------------------- */

id<MTLTexture> gaps_texture(struct amt *t, MTLTextureType type, MTLPixelFormat format, NSUInteger w, NSUInteger h, NSUInteger slices,
                                   NSUInteger samples, MTLTextureUsage usage, MTLStorageMode mode)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];

    td.textureType = type;
    td.pixelFormat = format;
    td.width = w;
    td.height = h;
    td.arrayLength = slices;
    td.sampleCount = samples;
    td.usage = usage;
    td.storageMode = mode;
    return [t->dev newTextureWithDescriptor:td];
}

id<MTLSamplerState> gaps_sampler(struct amt *t, MTLSamplerMinMagFilter filter, bool pixels)
{
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];

    sd.minFilter = sd.magFilter = filter;
    sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = sd.tAddressMode = sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.normalizedCoordinates = !pixels;
    return [t->dev newSamplerStateWithDescriptor:sd];
}

/* One triangle over the whole of `target` (cleared to nothing first), then the target's bytes. */
NSData *gaps_draw(struct amt *t, id<MTLRenderPipelineState> pso, id<MTLTexture> target, NSUInteger bpp,
                         void (^bind)(id<MTLRenderCommandEncoder> enc), const char *what)
{
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = pso && target ? [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 0)] : nil;

    if (!enc) {
        amt_check(0, "%s: a pipeline state, a target and a render encoder", what);
        return nil;
    }
    [enc setRenderPipelineState:pso];
    if (bind)
        bind(enc);
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (!amt_commit_wait(cb, what))
        return nil;
    return amt_read(t, target, 0, 0, bpp, what);
}

void gaps_same_u8(NSData *got, const uint8_t *want, size_t n, int tol, const char *record, const char *fmt, ...)
{
    char text[400];
    va_list ap;
    int worst = 0;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (!got || got.length != n) {
        amt_check(0, "%s (%lu bytes read back, %zu expected)", text, (unsigned long)got.length, n);
        return;
    }
    const size_t bad = amt_diff_u8(got.bytes, want, n, tol, &worst);
    amt_check(!bad, "%s (%zu of %zu bytes differ by more than %d, the worst by %d)", text, bad, n, tol, worst);
    if (bad && g_verbose) {
        const uint8_t *g = got.bytes;

        /* (with -v: the first bytes that differ, as read and as expected) */
        for (size_t i = 0, shown = 0; i < n && shown < 12; i++)
            if (abs((int)g[i] - (int)want[i]) > tol && ++shown)
                printf("       byte %zu: %u, expected %u\n", i, g[i], want[i]);
    }
    amt_record(record, tol ? 'U' : 'B', tol, got.bytes, n);
}

void gaps_same_f32(NSData *got, const float *want, size_t n, float tol, const char *record, const char *fmt, ...)
{
    char text[400];
    va_list ap;
    float worst = 0;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (!got || got.length != n * sizeof(float)) {
        amt_check(0, "%s (%lu bytes read back, %zu expected)", text, (unsigned long)got.length, n * sizeof(float));
        return;
    }
    const size_t bad = amt_diff_f32(got.bytes, want, n, tol, &worst);
    amt_check(!bad, "%s (%zu of %zu values differ by more than %g, the worst by %g)", text, bad, n, (double)tol, (double)worst);
    amt_record(record, 'F', tol, got.bytes, n * sizeof(float));
}

/* A texel of the pattern the sampling tests read: another value in every texel and channel. */
static void gaps_texel(unsigned x, unsigned y, uint8_t out[4])
{
    out[0] = (uint8_t)(x * 30 + 10);
    out[1] = (uint8_t)(y * 30 + 5);
    out[2] = (uint8_t)(((x ^ y) & 7) * 20 + 3);
    out[3] = (uint8_t)(255 - x * 9 - y);
}

static id<MTLTexture> gaps_pattern(struct amt *t, unsigned n, uint8_t *texels)
{
    id<MTLTexture> tex = gaps_texture(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, n, n, 1, 1, MTLTextureUsageShaderRead,
                                      MTLStorageModeManaged);

    for (unsigned y = 0; y < n; y++)
        for (unsigned x = 0; x < n; x++)
            gaps_texel(x, y, texels + 4 * (y * n + x));
    [tex replaceRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:0 withBytes:texels bytesPerRow:4 * n];
    return tex;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* What a sampler with coordinates in texels reads at (cx, cy): the texel it is in, or the four around it weighted. */
static void gaps_sample_pixel(const uint8_t *texels, int n, double cx, double cy, bool linear, uint8_t out[4])
{
    if (!linear) {
        memcpy(out, texels + 4 * (clampi((int)floor(cy), 0, n - 1) * n + clampi((int)floor(cx), 0, n - 1)), 4);
        return;
    }
    const double u = cx - 0.5, v = cy - 0.5;
    const int x0 = (int)floor(u), y0 = (int)floor(v);
    const double fx = u - x0, fy = v - y0;

    for (int ch = 0; ch < 4; ch++) {
        const double a = texels[4 * (clampi(y0, 0, n - 1) * n + clampi(x0, 0, n - 1)) + ch],
                     b = texels[4 * (clampi(y0, 0, n - 1) * n + clampi(x0 + 1, 0, n - 1)) + ch],
                     c = texels[4 * (clampi(y0 + 1, 0, n - 1) * n + clampi(x0, 0, n - 1)) + ch],
                     d = texels[4 * (clampi(y0 + 1, 0, n - 1) * n + clampi(x0 + 1, 0, n - 1)) + ch];

        out[ch] = (uint8_t)lround((a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy);
    }
}

/* --- a sampler state with coordinates in pixels ---------------------------------------------------------------- */

#define GAPS_FS_PIXEL \
    "fragment float4 fs_pixel(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n" \
    "                         constant float4 &par [[buffer(0)]])\n" \
    "{\n" \
    "    return tex.sample(smp, in.position.xy * par.xy + par.zw);\n" \
    "}\n" \
    "kernel void k_pixel(texture2d<float> tex [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]],\n" \
    "                    sampler smp [[sampler(0)]], constant float4 &par [[buffer(0)]], uint2 gid [[thread_position_in_grid]])\n" \
    "{\n" \
    "    dst.write(tex.sample(smp, (float2(gid) + 0.5) * par.xy + par.zw, level(0.0)), gid);\n" \
    "}\n"

enum { PIX_N = 8, PIX_W = 12 };

/* The coordinate of a pixel is its centre scaled and moved: in texels, from before the texture to behind it. */
static bool gaps_sampler_pixel_render(struct amt *t)
{
    static const struct { const char *name; bool linear; float par[4]; int tol; } cases[] = {
        { "nearest", false, { 1, 1, -2, -2 }, 0 },                 /* pixel x reads texel x - 2 */
        { "nearest_scaled", false, { 0.75f, 0.5f, -0.25f, 1.25f }, 0 },
        { "linear_centres", true, { 1, 1, -2, -2 }, 1 },           /* at texel centres: the texel itself */
        { "linear_between", true, { 0.5f, 0.75f, 0.25f, -1.0f }, 2 },
    };
    static uint8_t texels[PIX_N * PIX_N * 4], want[PIX_W * PIX_W * 4];
    id<MTLLibrary> lib = amt_library(t, @GAPS_VS GAPS_FS_PIXEL, "sampler_pixel");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"fs_pixel", MTLPixelFormatRGBA8Unorm, nil, "sampler_pixel");
    id<MTLTexture> tex = gaps_pattern(t, PIX_N, texels);
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, PIX_W, PIX_W, MTLTextureUsageRenderTarget);

    NEED(pso && tex && target, "sampler_pixel: a pipeline state, a texture of %d x %d and a target of %d x %d", PIX_N, PIX_N, PIX_W, PIX_W);
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        id<MTLSamplerState> smp = gaps_sampler(t, cases[i].linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest, true);
        const float *par = cases[i].par;
        char record[96];

        CHECK(smp != nil, "sampler_pixel.%s: a sampler state with normalizedCoordinates NO (%s, clamp to edge, not mipmapped)",
              cases[i].name, cases[i].linear ? "linear" : "nearest");
        if (!smp)
            continue;
        NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> enc) {
            [enc setFragmentTexture:tex atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
            [enc setFragmentBytes:par length:16 atIndex:0];
        }, "sampler_pixel");
        for (int y = 0; y < PIX_W; y++)
            for (int x = 0; x < PIX_W; x++)
                gaps_sample_pixel(texels, PIX_N, (x + 0.5) * (double)par[0] + (double)par[2], (y + 0.5) * (double)par[1] + (double)par[3],
                                  cases[i].linear, want + 4 * (y * PIX_W + x));
        snprintf(record, sizeof(record), "gaps.sampler_pixel.%s", cases[i].name);
        gaps_same_u8(got, want, sizeof(want), cases[i].tol, record,
                     "sampler_pixel.%s: a coordinate in texels reads %s, from before the texture to behind it", cases[i].name,
                     cases[i].linear ? "the four texels around it, weighted" : "the texel it is in");
    }
    return true;
}

/* One encoder, one pipeline state, three draws: a sampler with coordinates from 0 to 1, one with coordinates in
 * texels, and the first again; each into a strip of its own. */
static bool gaps_sampler_pixel_turns(struct amt *t)
{
    static uint8_t texels[PIX_N * PIX_N * 4], want[PIX_W * PIX_W * 4];
    static const float normal[4] = { 1.0f / PIX_W, 1.0f / PIX_W, 0, 0 }, pixel[4] = { 1, 1, -2, -2 };
    id<MTLLibrary> lib = amt_library(t, @GAPS_VS GAPS_FS_PIXEL, "sampler_pixel.turns");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"fs_pixel", MTLPixelFormatRGBA8Unorm, nil, "sampler_pixel.turns");
    id<MTLTexture> tex = gaps_pattern(t, PIX_N, texels);
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, PIX_W, PIX_W, MTLTextureUsageRenderTarget);
    id<MTLSamplerState> by_one = gaps_sampler(t, MTLSamplerMinMagFilterNearest, false), by_texel = gaps_sampler(t, MTLSamplerMinMagFilterNearest, true);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];

    NEED(pso && tex && target && by_one && by_texel, "sampler_pixel.turns: a pipeline state, a texture, a target and the two sampler states");
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 0)];
    [enc setRenderPipelineState:pso];
    [enc setFragmentTexture:tex atIndex:0];
    for (int strip = 0; strip < 3; strip++) {
        [enc setScissorRect:(MTLScissorRect){ 0, (NSUInteger)strip * 4, PIX_W, 4 }];
        [enc setFragmentSamplerState:strip == 1 ? by_texel : by_one atIndex:0];
        [enc setFragmentBytes:strip == 1 ? pixel : normal length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "sampler_pixel.turns"))
        return false;
    for (int y = 0; y < PIX_W; y++) {
        for (int x = 0; x < PIX_W; x++) {
            if (y / 4 == 1)
                gaps_sample_pixel(texels, PIX_N, x + 0.5 - 2, y + 0.5 - 2, false, want + 4 * (y * PIX_W + x));
            else        /* (x + 0.5) / 12 of the way across 8 texels */
                gaps_sample_pixel(texels, PIX_N, (x + 0.5) * PIX_N / PIX_W, (y + 0.5) * PIX_N / PIX_W, false, want + 4 * (y * PIX_W + x));
        }
    }
    gaps_same_u8(amt_read(t, target, 0, 0, 4, "sampler_pixel.turns"), want, sizeof(want), 0, "gaps.sampler_pixel.turns",
                 "sampler_pixel.turns: one pipeline state drawn with a sampler from 0 to 1, one in texels and the first again, in one encoder");
    return true;
}

static bool gaps_sampler_pixel_kernel(struct amt *t)
{
    static uint8_t texels[PIX_N * PIX_N * 4], want[PIX_W * PIX_W * 4];
    static const float par[4] = { 1, 1, -2, -2 };
    id<MTLLibrary> lib = amt_library(t, @GAPS_VS GAPS_FS_PIXEL, "sampler_pixel.kernel");
    id<MTLComputePipelineState> pso = amt_compute_pipeline(t, lib, @"k_pixel", "sampler_pixel.kernel");
    id<MTLTexture> tex = gaps_pattern(t, PIX_N, texels);
    id<MTLTexture> dst = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, PIX_W, PIX_W, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);

    NEED(pso && tex && dst, "sampler_pixel.kernel: a pipeline state and the two textures");
    for (int linear = 0; linear < 2; linear++) {
        id<MTLSamplerState> smp = gaps_sampler(t, linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest, true);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];

        NEED(smp && enc, "sampler_pixel.kernel: a sampler state with normalizedCoordinates NO and a compute encoder");
        [enc setComputePipelineState:pso];
        [enc setTexture:tex atIndex:0];
        [enc setTexture:dst atIndex:1];
        [enc setSamplerState:smp atIndex:0];
        [enc setBytes:par length:16 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(PIX_W / 4, PIX_W / 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "sampler_pixel.kernel"))
            return false;
        for (int y = 0; y < PIX_W; y++)
            for (int x = 0; x < PIX_W; x++)
                gaps_sample_pixel(texels, PIX_N, x + 0.5 - 2, y + 0.5 - 2, linear, want + 4 * (y * PIX_W + x));
        gaps_same_u8(amt_read(t, dst, 0, 0, 4, "sampler_pixel.kernel"), want, sizeof(want), linear ? 1 : 0,
                     linear ? "gaps.sampler_pixel.kernel.linear" : "gaps.sampler_pixel.kernel.nearest",
                     "sampler_pixel.kernel: a kernel samples through a %s sampler with coordinates in texels", linear ? "linear" : "nearest");
    }
    return true;
}

/* --- threadgroup counts the card wrote -------------------------------------------------------------------------- */

static NSString *const g_indirect_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void write_counts(device uint *counts [[buffer(0)]])\n"
     "{\n"
     "    counts[0] = 3; counts[1] = 2; counts[2] = 1;\n"
     "    counts[4] = 2; counts[5] = 5; counts[6] = 2;\n"
     "}\n"
     "kernel void tell_grid(device uint *out [[buffer(0)]], constant uint &base [[buffer(1)]], uint3 tpg [[threads_per_grid]],\n"
     "                      uint3 gpg [[threadgroups_per_grid]], uint3 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    uint i = base + 2 * (gid.x + 8 * (gid.y + 16 * gid.z));\n"
     "    out[i] = tpg.x | tpg.y << 10 | tpg.z << 20;\n"
     "    out[i + 1] = gpg.x | gpg.y << 10 | gpg.z << 20;\n"
     "}\n";

/*
 * One command buffer, one encoder: a kernel writes two sets of counts into a buffer that held other ones, and two
 * dispatches take their numbers of threadgroups from it. Every thread writes down what it is told of the grid.
 */
static bool gaps_indirect_gpu(struct amt *t)
{
    enum { WORDS = 2 * 8 * 16 * 4 };
    static const uint32_t stale[8] = { 1, 1, 1, 0, 1, 1, 1, 0 };
    static const struct { uint32_t groups[3], local[3], base; } d[2] = { { { 3, 2, 1 }, { 2, 2, 1 }, 0 }, { { 2, 5, 2 }, { 1, 2, 2 }, WORDS } };
    static uint32_t want[2 * WORDS];
    id<MTLLibrary> lib = amt_library(t, g_indirect_source, "indirect_gpu");
    id<MTLComputePipelineState> writer = amt_compute_pipeline(t, lib, @"write_counts", "indirect_gpu"),
                                teller = amt_compute_pipeline(t, lib, @"tell_grid", "indirect_gpu");
    id<MTLBuffer> counts = [t->dev newBufferWithBytes:stale length:sizeof(stale) options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [t->dev newBufferWithLength:sizeof(want) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];

    NEED(writer && teller && counts && out && enc, "indirect_gpu: the two pipeline states, the two buffers and an encoder");
    memset(out.contents, 0xee, sizeof(want));
    [enc setComputePipelineState:writer];
    [enc setBuffer:counts offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc setComputePipelineState:teller];
    [enc setBuffer:out offset:0 atIndex:0];
    for (int k = 0; k < 2; k++) {
        [enc setBytes:&d[k].base length:4 atIndex:1];
        [enc dispatchThreadgroupsWithIndirectBuffer:counts indirectBufferOffset:(NSUInteger)k * 16
                              threadsPerThreadgroup:MTLSizeMake(d[k].local[0], d[k].local[1], d[k].local[2])];
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "indirect_gpu"))
        return false;
    memset(want, 0xee, sizeof(want));
    for (int k = 0; k < 2; k++) {
        const uint32_t tx = d[k].groups[0] * d[k].local[0], ty = d[k].groups[1] * d[k].local[1], tz = d[k].groups[2] * d[k].local[2];

        for (uint32_t z = 0; z < tz; z++) {
            for (uint32_t y = 0; y < ty; y++) {
                for (uint32_t x = 0; x < tx; x++) {
                    const uint32_t i = d[k].base + 2 * (x + 8 * (y + 16 * z));

                    want[i] = tx | ty << 10 | tz << 20;
                    want[i + 1] = d[k].groups[0] | d[k].groups[1] << 10 | d[k].groups[2] << 20;
                }
            }
        }
    }
    const uint32_t *got = out.contents;
    size_t bad = 0, first = 0;
    for (size_t i = 0; i < 2 * WORDS; i++)
        if (got[i] != want[i] && !bad++)
            first = i;
    CHECK(!memcmp(counts.contents, (const uint32_t[]){ 3, 2, 1, 0, 2, 5, 2, 0 }, 32), "indirect_gpu: the kernel wrote the two sets of counts");
    CHECK(!bad, "indirect_gpu: every thread of both dispatches is told threads_per_grid and threadgroups_per_grid of the counts the "
          "card wrote (6 x 4 x 1 in 3 x 2 x 1 groups, 2 x 10 x 4 in 2 x 5 x 2): %zu of %d words wrong, the first at %zu: %#x for %#x",
          bad, 2 * WORDS, first, got[first], want[first]);
    amt_record("gaps.indirect_gpu", 'B', 0, got, sizeof(want));
    return true;
}

/* --- matrices addressed by the bytes a row takes ---------------------------------------------------------------- */

/*
 * c = alpha * a * b, written the way Metal Performance Shaders' matrix multiplication is: the matrices are plain
 * float buffers, a row is found by stepping a pointer by the row's bytes, four floats are read at a time through a
 * float4 pointer, and the pointers go around two loops. The translator's ordinary model lost such pointers and
 * emitted the float4 reads as zeroes, in a valid module (MPSMatrixMultiplication's product had a block of
 * zeroes on the card); it builds such a kernel on device addresses now. The same source is the translator's own
 * test (translator/translator/src/testdata/arcxe_product_by_row_bytes4.metal).
 */
static NSString *const g_row_bytes_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Shape { uint rows; uint cols; uint inner; uint a_row_bytes; uint b_row_bytes; uint c_row_bytes; float alpha; };\n"
     "kernel void product_by_row_bytes4(const device float *a, const device float *b, device float *c,\n"
     "                                  constant Shape &s, uint2 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    uint col0 = gid.x * 4, row0 = gid.y * 8;\n"
     "    if (col0 + 3 >= s.cols || row0 + 7 >= s.rows) return;\n"
     "    float4 acc[8];\n"
     "    for (uint r = 0; r < 8; r++) acc[r] = float4(0);\n"
     "    const device float *bp = b + col0;\n"
     "    const device float *ap = (const device float *)((const device uchar *)a + row0 * s.a_row_bytes);\n"
     "    uint k = 0;\n"
     "    for (; k + 4 <= s.inner; k += 4) {\n"
     "        const device uchar *bb = (const device uchar *)bp;\n"
     "        float4 b0 = *(const device float4 *)bb;\n"
     "        float4 b1 = *(const device float4 *)(bb + s.b_row_bytes);\n"
     "        float4 b2 = *(const device float4 *)(bb + 2 * s.b_row_bytes);\n"
     "        float4 b3 = *(const device float4 *)(bb + 3 * s.b_row_bytes);\n"
     "        for (uint r = 0; r < 8; r++) {\n"
     "            float4 av = *(const device float4 *)((const device uchar *)ap + r * s.a_row_bytes);\n"
     "            acc[r] += av.x * b0 + av.y * b1 + av.z * b2 + av.w * b3;\n"
     "        }\n"
     "        bp = (const device float *)(bb + 4 * s.b_row_bytes);\n"
     "        ap += 4;\n"
     "    }\n"
     "    for (; k < s.inner; k++) {\n"
     "        float4 bv = *(const device float4 *)bp;\n"
     "        for (uint r = 0; r < 8; r++)\n"
     "            acc[r] += *(const device float *)((const device uchar *)ap + r * s.a_row_bytes) * bv;\n"
     "        bp = (const device float *)((const device uchar *)bp + s.b_row_bytes);\n"
     "        ap += 1;\n"
     "    }\n"
     "    device uchar *cp = (device uchar *)(c + col0) + row0 * s.c_row_bytes;\n"
     "    for (uint r = 0; r < 8; r++) {\n"
     "        *(device float4 *)cp = acc[r] * s.alpha;\n"
     "        cp += s.c_row_bytes;\n"
     "    }\n"
     "}\n";

static bool gaps_row_bytes_product(struct amt *t)
{
    /* 16 rows of 11 floats times 11 rows of 8 floats: the loop by fours runs twice and the remainder three times.
     * A row of each matrix is longer than its floats (16, 12 and 12), and the floats behind a row's end are not
     * the matrix's. Whole numbers, so that the sums are exact whatever order they are made in. */
    enum { ROWS = 16, COLS = 8, INNER = 11, A_ROW = 16, B_ROW = 12, C_ROW = 12 };
    struct { uint32_t rows, cols, inner, a_row_bytes, b_row_bytes, c_row_bytes; float alpha; } shape =
        { ROWS, COLS, INNER, A_ROW * 4, B_ROW * 4, C_ROW * 4, 0.5f };
    static float a[ROWS * A_ROW], b[INNER * B_ROW], want[ROWS * C_ROW];
    id<MTLLibrary> lib = amt_library(t, g_row_bytes_source, "row_bytes_product");
    id<MTLComputePipelineState> pso = amt_compute_pipeline(t, lib, @"product_by_row_bytes4", "row_bytes_product");

    if (!pso)
        return false;
    for (int i = 0; i < ROWS; i++)
        for (int k = 0; k < A_ROW; k++)
            a[i * A_ROW + k] = k < INNER ? (float)((i * 7 + k * 3) % 11 - 5) : 1000.0f;
    for (int k = 0; k < INNER; k++)
        for (int j = 0; j < B_ROW; j++)
            b[k * B_ROW + j] = j < COLS ? (float)((k * 5 + j) % 7 - 3) : -1000.0f;
    for (int i = 0; i < ROWS; i++) {
        for (int j = 0; j < C_ROW; j++) {
            float sum = 0;

            for (int k = 0; k < INNER; k++)
                sum += a[i * A_ROW + k] * b[k * B_ROW + j];
            want[i * C_ROW + j] = j < COLS ? sum * shape.alpha : -99.0f;
        }
    }
    id<MTLBuffer> ab = [t->dev newBufferWithBytes:a length:sizeof(a) options:MTLResourceStorageModeShared],
                  bb = [t->dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared],
                  cbuf = [t->dev newBufferWithLength:sizeof(want) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];

    NEED(ab && bb && cbuf && enc, "row_bytes_product: three buffers and an encoder");
    for (size_t i = 0; i < ROWS * C_ROW; i++)
        ((float *)cbuf.contents)[i] = -99.0f;
    [enc setComputePipelineState:pso];
    [enc setBuffer:ab offset:0 atIndex:0];
    [enc setBuffer:bb offset:0 atIndex:1];
    [enc setBuffer:cbuf offset:0 atIndex:2];
    [enc setBytes:&shape length:sizeof(shape) atIndex:3];
    [enc dispatchThreadgroups:MTLSizeMake(COLS / 4, ROWS / 8, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "row_bytes_product"))
        return false;
    gaps_same_f32([NSData dataWithBytes:cbuf.contents length:sizeof(want)], want, ROWS * C_ROW, 0, "gaps.row_bytes_product",
                  "row_bytes_product: a kernel that walks its matrices by the bytes of a row, four floats at a time through float4 "
                  "pointers that go around two loops, gives the product (%d x %d times %d x %d, rows of %d, %d and %d floats; what "
                  "lies behind a row's end is left alone)", ROWS, INNER, INNER, COLS, A_ROW, B_ROW, C_ROW);
    return true;
}

/* --- the threads of a SIMD group --------------------------------------------------------------------------------- */

/*
 * A pipeline state says how many threads a SIMD group has (threadExecutionWidth), and Metal's language has a
 * barrier for the threads of one SIMD group (simdgroup_barrier). A kernel may hand a value from one thread of a
 * SIMD group to another through threadgroup memory with only that barrier between the write and the read; Metal
 * Performance Shaders' kernels do. So the threads a device calls a SIMD group must run in step.
 * Threadgroups of exactly threadExecutionWidth threads. Each thread writes its number into its slot of threadgroup
 * memory, then the barrier, then it reads the slots of its two neighbours. The threads of one half of each group
 * count a thousand steps before they write, in one run the upper half and in the next the lower: if the two
 * halves were two hardware threads, as on the card when its compiler is left to choose, the half that is not
 * late would read before the other has written.
 */
static NSString *const g_simd_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct SimdPar { uint width; uint late; };\n"
     "kernel void simd_neighbours(device uint *out [[buffer(0)]], constant SimdPar &p [[buffer(1)]],\n"
     "                            threadgroup uint *slots [[threadgroup(0)]],\n"
     "                            uint gid [[thread_position_in_grid]], uint tid [[thread_index_in_threadgroup]])\n"
     "{\n"
     "    const uint width = p.width;\n"
     "    uint x = gid * 2654435761u + 1u;\n"
     "    uint steps = (tid >= width / 2) == (p.late != 0u) ? 1000u : 0u;\n"
     "    for (uint i = 0; i < steps; i++)\n"
     "        x = x * 1664525u + 1013904223u;\n"
     "    slots[tid] = gid + 100u + (x & 7u);\n"
     "    simdgroup_barrier(mem_flags::mem_threadgroup);\n"
     "    out[gid] = slots[(tid + width - 1u) % width] * 3u + slots[(tid + 1u) % width];\n"
     "}\n";

static bool gaps_simd_groups(struct amt *t)
{
    enum { GROUPS = 512 };
    id<MTLLibrary> lib = amt_library(t, g_simd_source, "simd_groups");
    id<MTLComputePipelineState> pso = amt_compute_pipeline(t, lib, @"simd_neighbours", "simd_groups");

    if (!pso)
        return false;
    const uint32_t width = (uint32_t)pso.threadExecutionWidth;
    NEED(width >= 2 && width <= 1024 && width <= pso.maxTotalThreadsPerThreadgroup, "simd_groups: the pipeline state says how many "
         "threads a SIMD group has (%u)", width);
    const size_t n = (size_t)GROUPS * width;
    id<MTLBuffer> out = [t->dev newBufferWithLength:n * 4 options:MTLResourceStorageModeShared];
    uint32_t *want = malloc(n * 4);
    unsigned bad_runs = 0;
    size_t worst = 0;

    NEED(out && want, "simd_groups: a buffer of %zu words", n);
    /* what each thread writes into its slot (the counting is part of the value, so that no compiler leaves it out),
     * and from that what each must read */
    uint32_t *slot = malloc(n * 4);
    NEED(slot != NULL, "simd_groups: memory");
    /* ten times, the late half the upper and the lower in turn: what is wrong here is wrong by a hardware thread's
     * timing */
    for (int run = 0; run < 10; run++) {
        const struct { uint32_t width, late; } par = { width, (uint32_t)(run & 1) };
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        size_t bad = 0;

        for (size_t g = 0; g < n; g++) {
            uint32_t x = (uint32_t)g * 2654435761u + 1u;

            for (uint32_t i = 0; i < ((g % width >= width / 2) == (par.late != 0) ? 1000u : 0u); i++)
                x = x * 1664525u + 1013904223u;
            slot[g] = (uint32_t)g + 100u + (x & 7u);
        }
        for (size_t g = 0; g < n; g++) {
            const uint32_t tid = (uint32_t)(g % width);
            const size_t base = g - tid;

            want[g] = slot[base + (tid + width - 1) % width] * 3 + slot[base + (tid + 1) % width];
        }
        memset(out.contents, 0xee, n * 4);
        [enc setComputePipelineState:pso];
        [enc setBuffer:out offset:0 atIndex:0];
        [enc setBytes:&par length:sizeof(par) atIndex:1];
        [enc setThreadgroupMemoryLength:(width * 4 + 15) & ~15u atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(GROUPS, 1, 1) threadsPerThreadgroup:MTLSizeMake(width, 1, 1)];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "simd_groups")) {
            free(want);
            return false;
        }
        for (size_t g = 0; g < n; g++)
            bad += ((const uint32_t *)out.contents)[g] != want[g];
        bad_runs += bad != 0;
        worst = MAX(worst, bad);
        if (run < 2)
            amt_record(run ? "gaps.simd_groups.lower_half_late" : "gaps.simd_groups.upper_half_late", 'B', 0, out.contents, n * 4);
    }
    free(slot);
    CHECK(!bad_runs, "simd_groups: %d threadgroups of %u threads, the device's SIMD group: every thread read from threadgroup memory what "
          "its two neighbours had written before a simdgroup_barrier, one half of each group a thousand steps late (the upper and "
          "the lower half in turn), ten times over (%u of 10 runs wrong, the worst in %zu of %zu threads)", GROUPS, width, bad_runs, worst, n);
    free(want);
    return true;
}

/* --- what a new texture holds ------------------------------------------------------------------------------------ */

/*
 * Metal does not say what a new texture holds, and this is no check of Metal: on Apple's own device a texture made
 * right after one of its size was let go of reads that one's contents (seen on an M4), so it is not run there.
 * It is a check of this driver, which clears every new texture to zeroes: Apple's device hands out zeroes unless
 * the process itself just freed the memory, Apple's own frameworks read texels they never wrote and count on
 * that (Metal Performance Shaders), and the card's driver hands a process its freed memory as it was.
 * Each kind: a texture is filled with something, read back, let go of; then eight more of the same kind are made
 * and each must read as zeroes.
 */
static bool gaps_new_texture_zero(struct amt *t)
{
    static const struct { const char *name; MTLPixelFormat format; unsigned w, h, bpp; MTLTextureUsage usage; } kinds[] = {
        { "RGBA8Unorm_64x64", MTLPixelFormatRGBA8Unorm, 64, 64, 4, MTLTextureUsageShaderRead },
        { "RGBA16Float_16x16_target", MTLPixelFormatRGBA16Float, 16, 16, 8, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget },
        { "RGBA32Float_33x7_written", MTLPixelFormatRGBA32Float, 33, 7, 16, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite },
        { "R8Unorm_300x200", MTLPixelFormatR8Unorm, 300, 200, 1, MTLTextureUsageShaderRead },
        { "Depth32Float_64x64", MTLPixelFormatDepth32Float, 64, 64, 4, MTLTextureUsageRenderTarget },
    };

    if (t->ref) {
        amt_skip("new_texture_zero: not run on a device of Apple's (a new texture there may hold what one just let go of held)");
        return true;
    }
    for (unsigned k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        const size_t bytes = (size_t)kinds[k].w * kinds[k].h * kinds[k].bpp;
        const bool depth = kinds[k].format == MTLPixelFormatDepth32Float;
        uint8_t *fill = malloc(bytes);
        unsigned dirty = 0, made = 0;

        memset(fill, 0xab, bytes);
        @autoreleasepool {
            id<MTLTexture> first = gaps_texture(t, MTLTextureType2D, kinds[k].format, kinds[k].w, kinds[k].h, 1, 1, kinds[k].usage,
                                                MTLStorageModePrivate);
            NEED(first != nil, "new_texture_zero.%s: a texture", kinds[k].name);
            if (depth) {
                /* (a depth texture is filled by a pass that clears it to something) */
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                id<MTLCommandBuffer> cb = [t->queue commandBuffer];

                pass.depthAttachment.texture = first;
                pass.depthAttachment.loadAction = MTLLoadActionClear;
                pass.depthAttachment.storeAction = MTLStoreActionStore;
                pass.depthAttachment.clearDepth = 0.75;
                [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
                amt_commit_wait(cb, "new_texture_zero");
            } else {
                id<MTLBuffer> src = [t->dev newBufferWithBytes:fill length:bytes options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [t->queue commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

                [blit copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:kinds[k].w * kinds[k].bpp sourceBytesPerImage:bytes
                          sourceSize:MTLSizeMake(kinds[k].w, kinds[k].h, 1) toTexture:first destinationSlice:0 destinationLevel:0
                   destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                amt_commit_wait(cb, "new_texture_zero");
            }
            NSData *was = amt_read(t, first, 0, 0, kinds[k].bpp, "new_texture_zero");
            unsigned filled = 0;
            for (size_t i = 0; was && i < was.length; i++)
                filled += ((const uint8_t *)was.bytes)[i] != 0;
            CHECK(was && filled > was.length / 4, "new_texture_zero.%s: the first texture was filled with something (%u of %zu bytes are "
                  "not zero)", kinds[k].name, filled, (size_t)was.length);
        }
        for (unsigned n = 0; n < 8; n++) {
            @autoreleasepool {
                id<MTLTexture> tex = gaps_texture(t, MTLTextureType2D, kinds[k].format, kinds[k].w, kinds[k].h, 1, 1, kinds[k].usage,
                                                  MTLStorageModePrivate);
                NSData *got = tex ? amt_read(t, tex, 0, 0, kinds[k].bpp, "new_texture_zero") : nil;

                if (!got)
                    continue;
                made++;
                for (size_t i = 0; i < got.length; i++)
                    if (((const uint8_t *)got.bytes)[i]) {
                        dirty++;
                        break;
                    }
            }
        }
        CHECK(made == 8 && !dirty, "new_texture_zero.%s: eight textures made after one of their kind was filled and let go of each read as "
              "zeroes (%u made, %u not zeroes)", kinds[k].name, made, dirty);
        free(fill);
    }
    /* The same in a heap, which is where a new texture lies on what another left for certain: a heap gives a new
     * texture the lowest place that is free, and that is the place of the one just let go of. (Metal Performance
     * Shaders keeps its pictures in heaps.) */
    {
        enum { W = 32, H = 32 };
        static uint8_t fill[W * H * 4];
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        unsigned dirty = 0, made = 0;

        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        hd.storageMode = MTLStorageModePrivate;
        hd.type = MTLHeapTypeAutomatic;
        hd.size = 16 * [t->dev heapTextureSizeAndAlignWithDescriptor:td].size;
        id<MTLHeap> heap = [t->dev newHeapWithDescriptor:hd];
        NEED(heap != nil, "new_texture_zero.heap: a heap");
        memset(fill, 0xcd, sizeof(fill));
        for (unsigned n = 0; n < 9; n++) {
            @autoreleasepool {
                id<MTLTexture> tex = [heap newTextureWithDescriptor:td];
                NSData *got = tex ? amt_read(t, tex, 0, 0, 4, "new_texture_zero") : nil;

                if (!got)
                    continue;
                made++;
                for (size_t i = 0; i < got.length; i++)
                    if (((const uint8_t *)got.bytes)[i]) {
                        dirty++;
                        break;
                    }
                /* each is filled before it is let go of, so the next finds it where it lies */
                id<MTLBuffer> src = [t->dev newBufferWithBytes:fill length:sizeof(fill) options:MTLResourceStorageModeShared];
                id<MTLCommandBuffer> cb = [t->queue commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

                [blit copyFromBuffer:src sourceOffset:0 sourceBytesPerRow:W * 4 sourceBytesPerImage:sizeof(fill) sourceSize:MTLSizeMake(W, H, 1)
                           toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                amt_commit_wait(cb, "new_texture_zero");
            }
        }
        CHECK(made == 9 && !dirty, "new_texture_zero.heap: nine textures of a heap, each made where the one before it lay, which was filled "
              "before it was let go of: each reads as zeroes when it is new (%u made, %u not zeroes)", made, dirty);
    }
    return true;
}

/* --- a handler that waits ---------------------------------------------------------------------------------------- */

/*
 * Metal does not say that this returns, and on Apple's own device it does not: on an Apple M4 (macOS 27.0.1) the
 * handler waits for ever, because the later command buffer's completion is told on the queue the handler is
 * holding. So it is not run there (--ref), and is no check of Metal: it is a check of this driver, which tells
 * how command buffers ended on one queue and calls their handlers on another, and so returns.
 * A queue of its own: if the wait never returned, the queue would be of no more use to the tests after this one.
 */
static bool gaps_handler_waits(struct amt *t)
{
    if (t->ref) {
        amt_skip("handler_waits: not on a device of Apple's, where a completed handler that waits for a later command buffer of "
                 "its queue waits for ever (Metal does not promise that it returns; the card's driver does return)");
        return true;
    }
    id<MTLCommandQueue> queue = [t->dev newCommandQueue];
    id<MTLBuffer> a = [t->dev newBufferWithLength:4096 options:MTLResourceStorageModeShared],
                  b = [t->dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> first = [queue commandBuffer], second = [queue commandBuffer];
    dispatch_semaphore_t returned = dispatch_semaphore_create(0), second_called = dispatch_semaphore_create(0);
    __block MTLCommandBufferStatus own = MTLCommandBufferStatusNotEnqueued, later = MTLCommandBufferStatusNotEnqueued;

    NEED(queue && a && b && first && second, "handler_waits: a queue, two buffers and two command buffers");
    for (int k = 0; k < 2; k++) {
        id<MTLBlitCommandEncoder> blit = [k ? second : first blitCommandEncoder];

        [blit fillBuffer:k ? b : a range:NSMakeRange(0, 4096) value:k ? 0x22 : 0x11];
        [blit endEncoding];
    }
    [first addCompletedHandler:^(id<MTLCommandBuffer> cb) {
        own = cb.status;
        [second waitUntilCompleted];
        later = second.status;
        dispatch_semaphore_signal(returned);
    }];
    [second addCompletedHandler:^(id<MTLCommandBuffer> cb) { dispatch_semaphore_signal(second_called); }];
    [first commit];
    [second commit];
    const bool came_back = !dispatch_semaphore_wait(returned, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    CHECK(came_back, "handler_waits: a completed handler that waits for a later command buffer of the same queue returns (within 10 s)");
    if (!came_back)
        return false;
    CHECK(own == MTLCommandBufferStatusCompleted, "handler_waits: in its completed handler a command buffer's status is Completed (%lu)",
          (unsigned long)own);
    CHECK(later == MTLCommandBufferStatusCompleted, "handler_waits: when the wait returns the later command buffer's status is Completed (%lu)",
          (unsigned long)later);
    CHECK(!dispatch_semaphore_wait(second_called, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)),
          "handler_waits: the later command buffer's own completed handler is called as well");
    CHECK(((const uint8_t *)a.contents)[4095] == 0x11 && ((const uint8_t *)b.contents)[4095] == 0x22, "handler_waits: both did their work");
    return true;
}

/* --- textures of one dimension, cube arrays, swizzle ----------------------------------------------------------- */

static NSString *const g_shape_source =
    @GAPS_VS
     "fragment float4 fs_1d(VOut in [[stage_in]], texture1d<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
     "{\n"
     "    return tex.sample(smp, in.uv.x);\n"
     "}\n"
     "fragment float4 fs_1d_array(VOut in [[stage_in]], texture1d_array<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
     "{\n"
     "    return tex.sample(smp, in.uv.x, uint(in.position.y));\n"
     "}\n"
     "fragment float4 fs_cube_array(VOut in [[stage_in]], texturecube_array<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
     "{\n"
     "    const float3 toward[6] = { float3(1, 0, 0), float3(-1, 0, 0), float3(0, 1, 0), float3(0, -1, 0), float3(0, 0, 1), float3(0, 0, -1) };\n"
     "    return tex.sample(smp, toward[uint(in.position.x)], uint(in.position.y));\n"
     "}\n"
     "fragment float4 fs_2d(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
     "{\n"
     "    return tex.sample(smp, in.uv);\n"
     "}\n"
     "kernel void k_1d(texture1d<float> tex [[texture(0)]], device float4 *out [[buffer(0)]], uint gid [[thread_position_in_grid]])\n"
     "{\n"
     "    out[gid] = tex.read(gid);\n"
     "}\n";

static bool gaps_tex1d(struct amt *t)
{
    enum { W = 16 };
    static uint8_t texels[W * 4], want[W * 2 * 4], back[W * 4];
    static float wantf[W * 4];
    id<MTLLibrary> lib = amt_library(t, g_shape_source, "tex1d");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"fs_1d", MTLPixelFormatRGBA8Unorm, nil, "tex1d");
    id<MTLComputePipelineState> reader = amt_compute_pipeline(t, lib, @"k_1d", "tex1d");
    id<MTLTexture> tex = gaps_texture(t, MTLTextureType1D, MTLPixelFormatRGBA8Unorm, W, 1, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, 2, MTLTextureUsageRenderTarget);
    id<MTLSamplerState> smp = gaps_sampler(t, MTLSamplerMinMagFilterNearest, false);
    id<MTLBuffer> out = [t->dev newBufferWithLength:sizeof(wantf) options:MTLResourceStorageModeShared];

    NEED(tex, "tex1d: a texture of type 1D, %d texels of RGBA8Unorm", W);
    NEED(pso && reader && target && smp && out, "tex1d: the pipeline states, a target, a sampler state and a buffer");
    CHECK(tex.textureType == MTLTextureType1D && tex.width == W && tex.height == 1 && tex.depth == 1, "tex1d: it says it is 1D, %d x 1 x 1", W);
    for (unsigned x = 0; x < W; x++)
        gaps_texel(x, x / 3, texels + 4 * x);
    [tex replaceRegion:MTLRegionMake1D(0, W) mipmapLevel:0 withBytes:texels bytesPerRow:4 * W];
    memset(back, 0x5a, sizeof(back));
    [tex getBytes:back bytesPerRow:4 * W fromRegion:MTLRegionMake1D(0, W) mipmapLevel:0];
    CHECK(!memcmp(back, texels, sizeof(back)), "tex1d: getBytes returns what replaceRegion wrote");
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> enc) {
        [enc setFragmentTexture:tex atIndex:0];
        [enc setFragmentSamplerState:smp atIndex:0];
    }, "tex1d");
    for (unsigned y = 0; y < 2; y++)
        memcpy(want + y * W * 4, texels, W * 4);
    gaps_same_u8(got, want, sizeof(want), 0, "gaps.tex1d.sampled", "tex1d: a fragment function samples texel x at pixel x");
    /* a kernel reads it texel by texel */
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:reader];
    [enc setTexture:tex atIndex:0];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(W / 4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [enc endEncoding];
    if (amt_commit_wait(cb, "tex1d")) {
        for (unsigned i = 0; i < W * 4; i++)
            wantf[i] = texels[i] / 255.0f;
        gaps_same_f32([NSData dataWithBytes:out.contents length:sizeof(wantf)], wantf, W * 4, 1e-6f, "gaps.tex1d.read",
                      "tex1d: a kernel reads every texel");
    }
    return true;
}

static bool gaps_tex1d_array(struct amt *t)
{
    enum { W = 8, SLICES = 3 };
    static uint8_t texels[SLICES][W * 4], want[SLICES * W * 4];
    id<MTLLibrary> lib = amt_library(t, g_shape_source, "tex1d_array");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"fs_1d_array", MTLPixelFormatRGBA8Unorm, nil, "tex1d_array");
    id<MTLTexture> tex = gaps_texture(t, MTLTextureType1DArray, MTLPixelFormatRGBA8Unorm, W, 1, SLICES, 1, MTLTextureUsageShaderRead,
                                      MTLStorageModeManaged);
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, SLICES, MTLTextureUsageRenderTarget);
    id<MTLSamplerState> smp = gaps_sampler(t, MTLSamplerMinMagFilterNearest, false);

    NEED(tex, "tex1d_array: a texture of type 1D array, %d texels in %d slices", W, SLICES);
    NEED(pso && target && smp, "tex1d_array: a pipeline state, a target and a sampler state");
    CHECK(tex.textureType == MTLTextureType1DArray && tex.arrayLength == SLICES, "tex1d_array: it says it is a 1D array of %d", SLICES);
    for (unsigned s = 0; s < SLICES; s++) {
        for (unsigned x = 0; x < W; x++)
            gaps_texel(x, s + 2, texels[s] + 4 * x);
        [tex replaceRegion:MTLRegionMake1D(0, W) mipmapLevel:0 slice:s withBytes:texels[s] bytesPerRow:4 * W bytesPerImage:0];
        memcpy(want + s * W * 4, texels[s], W * 4);
    }
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> enc) {
        [enc setFragmentTexture:tex atIndex:0];
        [enc setFragmentSamplerState:smp atIndex:0];
    }, "tex1d_array");
    gaps_same_u8(got, want, sizeof(want), 0, "gaps.tex1d_array", "tex1d_array: row y of the picture is slice y");
    return true;
}

static bool gaps_cube_array(struct amt *t)
{
    enum { N = 4, CUBES = 2 };
    static uint8_t face[N * N * 4], want[CUBES * 6 * 4];
    id<MTLLibrary> lib = amt_library(t, g_shape_source, "cube_array");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"fs_cube_array", MTLPixelFormatRGBA8Unorm, nil, "cube_array");
    id<MTLTexture> tex = gaps_texture(t, MTLTextureTypeCubeArray, MTLPixelFormatRGBA8Unorm, N, N, CUBES, 1, MTLTextureUsageShaderRead,
                                      MTLStorageModeManaged);
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, 6, CUBES, MTLTextureUsageRenderTarget);
    id<MTLSamplerState> smp = gaps_sampler(t, MTLSamplerMinMagFilterNearest, false);

    NEED(tex, "cube_array: a texture of type cube array, %d cubes of %d x %d", CUBES, N, N);
    NEED(pso && target && smp, "cube_array: a pipeline state, a target and a sampler state");
    CHECK(tex.textureType == MTLTextureTypeCubeArray && tex.arrayLength == CUBES, "cube_array: it says it is an array of %d cubes", CUBES);
    for (unsigned c = 0; c < CUBES; c++) {
        for (unsigned f = 0; f < 6; f++) {
            const uint8_t color[4] = { (uint8_t)(f * 40 + 20), (uint8_t)(c * 100 + 50), (uint8_t)(7 + f + c * 6), 255 };

            for (unsigned i = 0; i < N * N; i++)
                memcpy(face + 4 * i, color, 4);
            [tex replaceRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0 slice:c * 6 + f withBytes:face bytesPerRow:4 * N bytesPerImage:0];
            memcpy(want + 4 * (c * 6 + f), color, 4);
        }
    }
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> enc) {
        [enc setFragmentTexture:tex atIndex:0];
        [enc setFragmentSamplerState:smp atIndex:0];
    }, "cube_array");
    gaps_same_u8(got, want, sizeof(want), 0, "gaps.cube_array", "cube_array: pixel (f, c) samples face f of cube c along the face's axis");
    return true;
}

static uint8_t swizzled(MTLTextureSwizzle s, const uint8_t *texel)
{
    return s == MTLTextureSwizzleZero ? 0 : s == MTLTextureSwizzleOne ? 255 : s == MTLTextureSwizzleRed ? texel[0] :
           s == MTLTextureSwizzleGreen ? texel[1] : s == MTLTextureSwizzleBlue ? texel[2] : texel[3];
}

static bool gaps_swizzle(struct amt *t)
{
    enum { N = 4 };
    static uint8_t texels[N * N * 4], want[N * N * 4];
    static const struct { const char *name; MTLTextureSwizzleChannels s; } cases[] = {
        { "view", { MTLTextureSwizzleBlue, MTLTextureSwizzleZero, MTLTextureSwizzleRed, MTLTextureSwizzleOne } },
        { "descriptor", { MTLTextureSwizzleAlpha, MTLTextureSwizzleRed, MTLTextureSwizzleOne, MTLTextureSwizzleGreen } },
    };
    id<MTLLibrary> lib = amt_library(t, g_shape_source, "swizzle");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"fs_2d", MTLPixelFormatRGBA8Unorm, nil, "swizzle");
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, N, N, MTLTextureUsageRenderTarget);
    id<MTLSamplerState> smp = gaps_sampler(t, MTLSamplerMinMagFilterNearest, false);

    NEED(pso && target && smp, "swizzle: a pipeline state, a target and a sampler state");
    for (unsigned y = 0; y < N; y++)
        for (unsigned x = 0; x < N; x++)
            gaps_texel(x + 1, y + 2, texels + 4 * (y * N + x));
    for (unsigned k = 0; k < 2; k++) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:N height:N mipmapped:NO];
        id<MTLTexture> made, seen;
        char record[64];

        td.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        td.storageMode = MTLStorageModeManaged;
        if (k)
            td.swizzle = cases[k].s;
        made = [t->dev newTextureWithDescriptor:td];
        seen = k ? made : [made newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(0, 1)
                                                        slices:NSMakeRange(0, 1) swizzle:cases[k].s];
        NEED(made && seen, "swizzle.%s: a texture with its channels swizzled", cases[k].name);
        const MTLTextureSwizzleChannels says = seen.swizzle;
        CHECK(says.red == cases[k].s.red && says.green == cases[k].s.green && says.blue == cases[k].s.blue && says.alpha == cases[k].s.alpha,
              "swizzle.%s: the texture says the swizzle it was given", cases[k].name);
        [made replaceRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0 withBytes:texels bytesPerRow:4 * N];
        NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> enc) {
            [enc setFragmentTexture:seen atIndex:0];
            [enc setFragmentSamplerState:smp atIndex:0];
        }, "swizzle");
        for (unsigned i = 0; i < N * N; i++) {
            want[4 * i] = swizzled(cases[k].s.red, texels + 4 * i);
            want[4 * i + 1] = swizzled(cases[k].s.green, texels + 4 * i);
            want[4 * i + 2] = swizzled(cases[k].s.blue, texels + 4 * i);
            want[4 * i + 3] = swizzled(cases[k].s.alpha, texels + 4 * i);
        }
        snprintf(record, sizeof(record), "gaps.swizzle.%s", cases[k].name);
        gaps_same_u8(got, want, sizeof(want), 0, record, "swizzle.%s: a shader reads each channel from the one the swizzle names",
                     cases[k].name);
    }
    return true;
}

/* --- the resolve of depth and stencil -------------------------------------------------------------------------- */

static NSString *const g_resolve_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "vertex float4 edge_vs(uint vid [[vertex_id]], constant float4 *corners [[buffer(0)]])\n"
     "{\n"
     "    return corners[vid];\n"
     "}\n";

enum { RES_W = 8, RES_H = 4, RES_SAMPLES = 4 };
#define RES_EDGE 5.5        /* the quad's right edge, in pixels: it cuts column 5 between its samples */

/* A quad at depth 0.25 over the left of a multisampled depth (and stencil) texture that was cleared to 1 (and 2):
 * the samples left of the edge are drawn (depth 0.25, stencil 7), the others are as cleared. */
static id<MTLCommandBuffer> resolve_pass(struct amt *t, id<MTLRenderPipelineState> pso, id<MTLDepthStencilState> dss, id<MTLTexture> ms,
                                         id<MTLTexture> resolved, MTLMultisampleDepthResolveFilter filter, bool stencil,
                                         MTLMultisampleStencilResolveFilter stencil_filter)
{
    static const float corners[4][4] = { { -1, -1, 0.25f, 1 }, { (float)(RES_EDGE / RES_W * 2 - 1), -1, 0.25f, 1 },
                                         { -1, 1, 0.25f, 1 }, { (float)(RES_EDGE / RES_W * 2 - 1), 1, 0.25f, 1 } };
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];

    pass.depthAttachment.texture = ms;
    pass.depthAttachment.resolveTexture = resolved;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionMultisampleResolve;
    pass.depthAttachment.clearDepth = 1.0;
    pass.depthAttachment.depthResolveFilter = filter;
    if (stencil) {
        pass.stencilAttachment.texture = ms;
        pass.stencilAttachment.resolveTexture = resolved;
        pass.stencilAttachment.loadAction = MTLLoadActionClear;
        pass.stencilAttachment.storeAction = MTLStoreActionMultisampleResolve;
        pass.stencilAttachment.clearStencil = 2;
        pass.stencilAttachment.stencilResolveFilter = stencil_filter;
    }
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    if (!enc)
        return nil;
    [enc setRenderPipelineState:pso];
    [enc setDepthStencilState:dss];
    [enc setStencilReferenceValue:7];
    [enc setVertexBytes:corners length:sizeof(corners) atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [enc endEncoding];
    return cb;
}

static bool gaps_resolve(struct amt *t, bool stencil)
{
    const char *test = stencil ? "resolve_stencil" : "resolve_depth";
    const MTLPixelFormat format = stencil ? MTLPixelFormatDepth32Float_Stencil8 : MTLPixelFormatDepth32Float;
    static const struct { const char *name; MTLMultisampleDepthResolveFilter filter; } filters[] = {
        { "sample0", MTLMultisampleDepthResolveFilterSample0 }, { "min", MTLMultisampleDepthResolveFilterMin },
        { "max", MTLMultisampleDepthResolveFilterMax },
    };
    MTLSamplePosition where[RES_SAMPLES];
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
    id<MTLLibrary> lib = amt_library(t, g_resolve_source, test);
    NSError *error = nil;

    if (!lib)
        return false;
    if (![t->dev supportsTextureSampleCount:RES_SAMPLES]) {
        amt_skip("%s: the device has no textures of %d samples", test, RES_SAMPLES);
        return true;
    }
    pd.vertexFunction = [lib newFunctionWithName:@"edge_vs"];
    pd.depthAttachmentPixelFormat = format;
    if (stencil)
        pd.stencilAttachmentPixelFormat = format;
    pd.rasterSampleCount = RES_SAMPLES;
    id<MTLRenderPipelineState> pso = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
    dd.depthCompareFunction = MTLCompareFunctionAlways;
    dd.depthWriteEnabled = YES;
    if (stencil) {
        sd.stencilCompareFunction = MTLCompareFunctionAlways;
        sd.depthStencilPassOperation = MTLStencilOperationReplace;
        dd.frontFaceStencil = dd.backFaceStencil = sd;
    }
    id<MTLDepthStencilState> dss = [t->dev newDepthStencilStateWithDescriptor:dd];
    id<MTLTexture> ms = gaps_texture(t, MTLTextureType2DMultisample, format, RES_W, RES_H, 1, RES_SAMPLES, MTLTextureUsageRenderTarget,
                                     MTLStorageModePrivate);
    id<MTLTexture> resolved = gaps_texture(t, MTLTextureType2D, format, RES_W, RES_H, 1, 1, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead,
                                           MTLStorageModePrivate);
    NEED(pso && dss && ms && resolved, "%s: a pipeline state of a vertex function alone, a depth-stencil state, a texture of %d samples "
         "and one to resolve to%s%s", test, RES_SAMPLES, error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    [t->dev getDefaultSamplePositions:where count:RES_SAMPLES];

    /* depth alone: its three filters. With stencil: the first sample's stencil; then the stencil of the sample the
     * depth filter chose, for each depth filter (with "first sample" that is the first sample again). */
    for (unsigned k = 0; k < (stencil ? 4u : 3u); k++) {
        const unsigned f = stencil ? (k ? k - 1 : 0) : k;
        const bool chosen = stencil && k > 0;
        static float want_depth[RES_W * RES_H];
        static uint8_t want_stencil[RES_W * RES_H];
        id<MTLBuffer> depth = [t->dev newBufferWithLength:sizeof(want_depth) options:MTLResourceStorageModeShared],
                      sten = [t->dev newBufferWithLength:sizeof(want_stencil) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = resolve_pass(t, pso, dss, ms, resolved, filters[f].filter, stencil,
                                               chosen ? MTLMultisampleStencilResolveFilterDepthResolvedSample :
                                                        MTLMultisampleStencilResolveFilterSample0);
        char record[64];

        NEED(cb && depth && sten, "%s: a render encoder and buffers to read the resolved texture into", test);
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit copyFromTexture:resolved sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(RES_W, RES_H, 1)
                     toBuffer:depth destinationOffset:0 destinationBytesPerRow:RES_W * 4 destinationBytesPerImage:RES_W * RES_H * 4
                      options:stencil ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone];
        if (stencil)
            [blit copyFromTexture:resolved sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(RES_W, RES_H, 1)
                         toBuffer:sten destinationOffset:0 destinationBytesPerRow:RES_W destinationBytesPerImage:RES_W * RES_H
                          options:MTLBlitOptionStencilFromDepthStencil];
        [blit endEncoding];
        if (!amt_commit_wait(cb, test))
            continue;
        for (unsigned y = 0; y < RES_H; y++) {
            for (unsigned x = 0; x < RES_W; x++) {
                float lo = 1, hi = 0, first = 1;

                for (unsigned s = 0; s < RES_SAMPLES; s++) {
                    const float d = x + (double)where[s].x < RES_EDGE ? 0.25f : 1.0f;

                    lo = fminf(lo, d), hi = fmaxf(hi, d);
                    if (!s)
                        first = d;
                }
                const float took = filters[f].filter == MTLMultisampleDepthResolveFilterMin ? lo :
                                   filters[f].filter == MTLMultisampleDepthResolveFilterMax ? hi : first;

                want_depth[y * RES_W + x] = took;
                /* (a sample's stencil goes with its depth here: 7 where the quad was drawn, 2 where it was not) */
                want_stencil[y * RES_W + x] = (chosen ? took : first) == 0.25f ? 7 : 2;
            }
        }
        snprintf(record, sizeof(record), "gaps.%s.%s%s", test, chosen ? "chosen_" : "", filters[f].name);
        gaps_same_f32([NSData dataWithBytes:depth.contents length:sizeof(want_depth)], want_depth, RES_W * RES_H, 1e-6f, record,
                      "%s.%s: each pixel's depth is %s of its %d samples (the quad's edge cuts column 5 between them)", test, filters[f].name,
                      f == 1 ? "the smallest" : f == 2 ? "the largest" : "the first", RES_SAMPLES);
        if (!stencil)
            continue;
        snprintf(record, sizeof(record), "gaps.resolve_stencil.stencil%s%s", chosen ? "_chosen_" : "", chosen ? filters[f].name : "");
        if (chosen)
            gaps_same_u8([NSData dataWithBytes:sten.contents length:sizeof(want_stencil)], want_stencil, sizeof(want_stencil), 0, record,
                         "resolve_stencil: with the filter \"depth resolved sample\" and the depth filter \"%s\", each pixel's stencil "
                         "value is that of the sample whose depth was taken (in column 5: %s)", filters[f].name,
                         f == 1 ? "the drawn samples', 7" : f == 2 ? "the cleared samples', 2" : "the first sample's");
        else
            gaps_same_u8([NSData dataWithBytes:sten.contents length:sizeof(want_stencil)], want_stencil, sizeof(want_stencil), 0, record,
                         "resolve_stencil: each pixel's stencil value is its first sample's");
    }
    return true;
}

/* --- alpha to one ----------------------------------------------------------------------------------------------- */

static NSString *const g_alpha_source =
    @GAPS_VS
     "fragment float4 fs_quarter(VOut in [[stage_in]])\n"
     "{\n"
     "    return float4(0.5, 0.25, 0.75, 0.25);\n"
     "}\n";

/* With alpha to one the alpha a fragment function returns is replaced by 1 before it is written or blended. */
static bool gaps_alpha_to_one(struct amt *t)
{
    enum { N = 4 };
    static uint8_t want[N * N * 4];
    id<MTLLibrary> lib = amt_library(t, g_alpha_source, "alpha_to_one");

    if (!lib)
        return false;
    for (int samples = 1; samples <= 4; samples += 3) {
        for (int blend = 0; blend < 2; blend++) {
            MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            NSError *error = nil;
            char record[64];

            if (![t->dev supportsTextureSampleCount:(NSUInteger)samples])
                continue;
            pd.vertexFunction = [lib newFunctionWithName:@"gaps_vs"];
            pd.fragmentFunction = [lib newFunctionWithName:@"fs_quarter"];
            pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
            pd.rasterSampleCount = (NSUInteger)samples;
            pd.alphaToOneEnabled = YES;
            if (blend) {
                pd.colorAttachments[0].blendingEnabled = YES;
                pd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorSourceAlpha;
                pd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
                pd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorZero;
                pd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
            }
            id<MTLRenderPipelineState> pso = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
            id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, N, N, MTLTextureUsageRenderTarget);
            id<MTLTexture> ms = samples > 1 ? gaps_texture(t, MTLTextureType2DMultisample, MTLPixelFormatRGBA8Unorm, N, N, 1, (NSUInteger)samples,
                                                           MTLTextureUsageRenderTarget, MTLStorageModePrivate) : nil;
            NEED(pso && target && (samples == 1 || ms), "alpha_to_one: a pipeline state with alphaToOneEnabled for %d sample(s)%s%s", samples,
                 error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
            pass.colorAttachments[0].texture = ms ?: target;
            pass.colorAttachments[0].resolveTexture = ms ? target : nil;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = ms ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 1, 1, 0.5);
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:pso];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            if (!amt_commit_wait(cb, "alpha_to_one"))
                continue;
            /* not blended: the colour and an alpha of 1. Blended by the source's alpha, which is 1: the colour
             * alone, and the alpha that was there (0.5, as the blend keeps the destination's). */
            for (unsigned i = 0; i < N * N; i++) {
                want[4 * i] = 128, want[4 * i + 1] = 64, want[4 * i + 2] = 191;
                want[4 * i + 3] = blend ? 128 : 255;
            }
            snprintf(record, sizeof(record), "gaps.alpha_to_one.%dx.%s", samples, blend ? "blended" : "plain");
            gaps_same_u8(amt_read(t, target, 0, 0, 4, "alpha_to_one"), want, sizeof(want), 1, record,
                         "alpha_to_one: %d sample(s), %s: the alpha of 0.25 the function returns counts as 1", samples,
                         blend ? "blended by the source's alpha" : "not blended");
        }
    }
    return true;
}

/* --- a library from a .metallib --------------------------------------------------------------------------------- */

/*
 * amt_metallib.h holds a library that Apple's compiler made (tools/metal/amt_metallib.sh says how, and of what
 * source): a vertex function that covers the target, a fragment function that returns a colour given with the
 * draw, and a kernel that writes a value per thread. From its bytes, and from a file with those bytes.
 */
static bool gaps_metallib_use(struct amt *t, id<MTLLibrary> lib, const char *how)
{
    enum { N = 4, COUNT = 16 };
    static const float color[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    static uint8_t want[N * N * 4];
    static uint32_t want_k[COUNT];
    char record[64];
    NSArray<NSString *> *names = lib.functionNames;
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"mlib_vs", @"mlib_fs", MTLPixelFormatRGBA8Unorm, nil, "metallib");
    id<MTLComputePipelineState> kernel = amt_compute_pipeline(t, lib, @"mlib_kernel", "metallib");
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, N, N, MTLTextureUsageRenderTarget);
    id<MTLBuffer> out = [t->dev newBufferWithLength:sizeof(want_k) options:MTLResourceStorageModeShared];

    CHECK(names.count == 3 && [names containsObject:@"mlib_vs"] && [names containsObject:@"mlib_fs"] && [names containsObject:@"mlib_kernel"],
          "metallib.%s: the library names its three functions (%lu named)", how, (unsigned long)names.count);
    NEED(pso && kernel && target && out, "metallib.%s: pipeline states of its functions, a target and a buffer", how);
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> enc) {
        [enc setFragmentBytes:color length:sizeof(color) atIndex:0];
    }, "metallib");
    for (unsigned i = 0; i < N * N; i++)
        memcpy(want + 4 * i, (const uint8_t[]){ 64, 128, 191, 255 }, 4);
    snprintf(record, sizeof(record), "gaps.metallib.%s.drawn", how);
    gaps_same_u8(got, want, sizeof(want), 1, record, "metallib.%s: its vertex and fragment functions draw the colour given with the draw", how);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:kernel];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(COUNT / 4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "metallib"))
        return false;
    for (uint32_t i = 0; i < COUNT; i++)
        want_k[i] = i * 2654435761u + 7;
    CHECK(!memcmp(out.contents, want_k, sizeof(want_k)), "metallib.%s: its kernel writes every thread's value", how);
    snprintf(record, sizeof(record), "gaps.metallib.%s.kernel", how);
    amt_record(record, 'B', 0, out.contents, sizeof(want_k));
    return true;
}

static bool gaps_metallib(struct amt *t)
{
    NSError *error = nil;
    dispatch_data_t data = dispatch_data_create(amt_metallib, sizeof(amt_metallib), NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id<MTLLibrary> lib = [t->dev newLibraryWithData:data error:&error];

    CHECK(lib != nil, "metallib.data: newLibraryWithData: makes a library of the %zu bytes of a .metallib%s%s", sizeof(amt_metallib),
          error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    if (lib)
        gaps_metallib_use(t, lib, "data");
    NSURL *url = [[NSURL fileURLWithPath:NSTemporaryDirectory()]
                  URLByAppendingPathComponent:[NSString stringWithFormat:@"arcxe-metal-%d.metallib", getpid()]];
    if (![[NSData dataWithBytes:amt_metallib length:sizeof(amt_metallib)] writeToURL:url atomically:YES]) {
        amt_skip("metallib.url: no file could be written into %s", NSTemporaryDirectory().UTF8String);
        return true;
    }
    error = nil;
    lib = [t->dev newLibraryWithURL:url error:&error];
    CHECK(lib != nil, "metallib.url: newLibraryWithURL: makes a library of the file%s%s", error ? ": " : "",
          error ? error.localizedDescription.UTF8String : "");
    if (lib)
        gaps_metallib_use(t, lib, "url");
    [[NSFileManager defaultManager] removeItemAtURL:url error:NULL];
    /* bytes that are no library */
    error = nil;
    const char junk[64] = "this is not a Metal library";
    id<MTLLibrary> none = [t->dev newLibraryWithData:dispatch_data_create(junk, sizeof(junk), NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&error];
    CHECK(!none && error, "metallib.junk: bytes that are no library give nil and an error");
    return true;
}

/* --- pixel formats that had not run ------------------------------------------------------------------------------ */

static NSString *const g_format_source =
    @GAPS_VS
     "fragment float4 fs_fetch(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]])\n"
     "{\n"
     "    return tex.read(uint2(in.position.xy));\n"
     "}\n";

static float half_to_float(uint16_t h)
{
    const uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023;
    uint32_t bits;
    float f;

    if (!e)
        bits = s;                       /* (the tests make no denormals: zero) */
    else if (e == 31)
        bits = s | 0x7f800000u | m << 13;
    else
        bits = s | (e + 112) << 23 | m << 13;
    if (!e && m) {
        f = ldexpf((float)m, -24);
        return s ? -f : f;
    }
    memcpy(&f, &bits, 4);
    return f;
}

static void put_bits(uint8_t *out, unsigned *at, uint32_t value, unsigned n)
{
    for (unsigned k = 0; k < n; k++, (*at)++)
        if (value >> k & 1)
            out[*at >> 3] |= (uint8_t)(1u << (*at & 7));
}

/*
 * A BC6H block of mode 11 (the five mode bits 00011): one pair of RGB endpoints of 10 bits each, not transformed,
 * and 16 indices of 4 bits (the first has 3). BC6H is defined to the bit: an endpoint is unquantized to 16 bits
 * (17 with its sign), a texel is ((64 - w) * e0 + w * e1 + 32) >> 6 of the two, and that is scaled by 31/64 (31/32
 * for the signed format) into the bits of a half float.
 */
static void bc6h_block(uint8_t out[16], bool is_signed, const int end[2][3], const uint8_t index[16], float decoded[16][3])
{
    static const int weight[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };
    unsigned at = 0;
    int unq[2][3];

    memset(out, 0, 16);
    put_bits(out, &at, 3, 5);
    for (int e = 0; e < 2; e++)
        for (int ch = 0; ch < 3; ch++)
            put_bits(out, &at, (uint32_t)end[e][ch] & 1023, 10);
    put_bits(out, &at, index[0], 3);
    for (unsigned i = 1; i < 16; i++)
        put_bits(out, &at, index[i], 4);
    for (int e = 0; e < 2; e++) {
        for (int ch = 0; ch < 3; ch++) {
            const int x = end[e][ch];

            if (!is_signed) {
                unq[e][ch] = x == 0 ? 0 : x == 1023 ? 0xffff : ((x << 15) + 0x4000) >> 9;
            } else {
                const int a = abs(x), u = a == 0 ? 0 : a >= 511 ? 0x7fff : ((a << 15) + 0x4000) >> 9;

                unq[e][ch] = x < 0 ? -u : u;
            }
        }
    }
    for (unsigned i = 0; i < 16; i++) {
        for (int ch = 0; ch < 3; ch++) {
            const int w = weight[index[i]], v = (unq[0][ch] * (64 - w) + unq[1][ch] * w + 32) >> 6;

            if (!is_signed)
                decoded[i][ch] = half_to_float((uint16_t)((v * 31) >> 6));
            else
                decoded[i][ch] = v < 0 ? -half_to_float((uint16_t)((-v * 31) >> 5)) : half_to_float((uint16_t)((v * 31) >> 5));
        }
    }
}

/* A BC4 block of signed values: two ends and 16 indices of 3 bits; a texel is its value over 127, not below -1. */
static void bc4s_block(uint8_t out[8], int a0, int a1, const uint8_t index[16], float decoded[16])
{
    unsigned at = 16;

    memset(out, 0, 8);
    out[0] = (uint8_t)(int8_t)a0, out[1] = (uint8_t)(int8_t)a1;
    for (unsigned i = 0; i < 16; i++)
        put_bits(out, &at, index[i], 3);
    /* (-128 is the same as -127) */
    const double e0 = a0 < -127 ? -127 : a0, e1 = a1 < -127 ? -127 : a1;
    for (unsigned i = 0; i < 16; i++) {
        const unsigned k = index[i];
        const double v = k == 0 ? e0 : k == 1 ? e1 : a0 > a1 ? ((8 - k) * e0 + (k - 1) * e1) / 7 :
                         k < 6 ? ((6 - k) * e0 + (k - 1) * e1) / 5 : k == 6 ? -127 : 127;

        decoded[i] = (float)(v / 127);
    }
}

/* The texture uploaded, read back from the CPU, and read texel by texel into a float target. */
static bool gaps_format_run(struct amt *t, MTLPixelFormat format, const char *name, NSUInteger w, NSUInteger h, const void *bytes,
                            NSUInteger row_bytes, NSUInteger total, const float *want, float tol, const char *why_tol)
{
    id<MTLLibrary> lib = amt_library(t, g_format_source, name);
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"fs_fetch", MTLPixelFormatRGBA32Float, nil, name);
    id<MTLTexture> tex = gaps_texture(t, MTLTextureType2D, format, w, h, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA32Float, w, h, MTLTextureUsageRenderTarget);
    uint8_t *back = calloc(1, total);
    char record[96];

    NEED(tex, "format.%s: a texture of %lu x %lu", name, (unsigned long)w, (unsigned long)h);
    NEED(pso && target && back, "format.%s: a pipeline state and a float target", name);
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:bytes bytesPerRow:row_bytes];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit synchronizeResource:tex];
    [blit endEncoding];
    amt_commit_wait(cb, name);
    [tex getBytes:back bytesPerRow:row_bytes fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    CHECK(!memcmp(back, bytes, total), "format.%s: getBytes returns the %lu bytes replaceRegion wrote", name, (unsigned long)total);
    snprintf(record, sizeof(record), "gaps.format.%s.bytes", name);
    amt_record(record, 'B', 0, back, total);
    free(back);
    NSData *got = gaps_draw(t, pso, target, 16, ^(id<MTLRenderCommandEncoder> enc) { [enc setFragmentTexture:tex atIndex:0]; }, name);
    snprintf(record, sizeof(record), "gaps.format.%s.read", name);
    gaps_same_f32(got, want, w * h * 4, tol, record, "format.%s: a shader reads every texel's value (%s)", name, why_tol);
    return true;
}

static bool gaps_formats(struct amt *t)
{
    enum { N = 8 };
    static float want[N * N * 4];
    const bool bc = t->dev.supportsBCTextureCompression;

    if (amt_want("format.BGR10A2Unorm")) {
        static uint32_t texels[N * N];

        for (unsigned i = 0; i < N * N; i++) {
            const uint32_t b = (i * 37 + 5) & 1023, g = (i * 101 + 300) & 1023, r = (1023 - i * 16) & 1023, a = i & 3;

            texels[i] = b | g << 10 | r << 20 | a << 30;
            want[4 * i] = r / 1023.0f, want[4 * i + 1] = g / 1023.0f, want[4 * i + 2] = b / 1023.0f, want[4 * i + 3] = a / 3.0f;
        }
        gaps_format_run(t, MTLPixelFormatBGR10A2Unorm, "BGR10A2Unorm", N, N, texels, N * 4, sizeof(texels), want, 1e-6f,
                        "blue in the low 10 bits, then green, red, and alpha in the top 2");
    }
    if (!bc) {
        amt_skip("format.BC*: the device has no BC compression (supportsBCTextureCompression)");
        return true;
    }
    for (int two = 0; two < 2; two++) {
        static const int ends[4][2] = { { 100, -50 }, { -90, 127 }, { -128, 64 }, { 33, 33 } };
        const char *name = two ? "BC5_RGSnorm" : "BC4_RSnorm";
        static uint8_t blocks[4][16];

        if (!amt_want(two ? "format.BC5_RGSnorm" : "format.BC4_RSnorm"))
            continue;
        for (unsigned i = 0; i < N * N * 4; i++)
            want[i] = (i & 3) == 3 ? 1.0f : 0.0f;
        for (unsigned n = 0; n < 4; n++) {
            uint8_t index[16], index2[16];
            float d[16], d2[16];

            for (unsigned i = 0; i < 16; i++)
                index[i] = (uint8_t)((i + 3 * n) & 7), index2[i] = (uint8_t)((i * 3 + n) & 7);
            bc4s_block(blocks[n], ends[n][0], ends[n][1], index, d);
            bc4s_block(blocks[n] + 8, ends[3 - n][0], ends[3 - n][1], index2, d2);
            for (unsigned i = 0; i < 16; i++) {
                const unsigned x = (n & 1) * 4 + (i & 3), y = (n >> 1) * 4 + (i >> 2);

                want[4 * (y * N + x)] = d[i];
                if (two)
                    want[4 * (y * N + x) + 1] = d2[i];
            }
        }
        if (two) {
            gaps_format_run(t, MTLPixelFormatBC5_RGSnorm, name, N, N, blocks, 2 * 16, 4 * 16, want, 2.0f / 127,
                            "within 2 of 127: the values between a block's ends are thirds and sevenths, which cards round differently");
        } else {
            static uint8_t one[4][8];

            for (unsigned n = 0; n < 4; n++)
                memcpy(one[n], blocks[n], 8);
            gaps_format_run(t, MTLPixelFormatBC4_RSnorm, name, N, N, one, 2 * 8, 4 * 8, want, 2.0f / 127,
                            "within 2 of 127: the values between a block's ends are fifths and sevenths, which cards round differently");
        }
    }
    for (int is_signed = 0; is_signed < 2; is_signed++) {
        static const int uends[4][2][3] = { { { 0, 100, 1023 }, { 1023, 900, 0 } }, { { 512, 1, 77 }, { 3, 640, 1000 } },
                                            { { 1000, 1000, 1000 }, { 10, 20, 30 } }, { { 200, 300, 400 }, { 200, 300, 400 } } };
        static const int sends[4][2][3] = { { { 0, 100, 511 }, { -511, -300, 0 } }, { { -512, 1, 77 }, { 3, -200, 400 } },
                                            { { 500, -500, 250 }, { -10, 20, -30 } }, { { -100, 150, -200 }, { -100, 150, -200 } } };
        const char *name = is_signed ? "BC6H_RGBFloat" : "BC6H_RGBUfloat";
        static uint8_t blocks[4][16];

        if (!amt_want(is_signed ? "format.BC6H_RGBFloat" : "format.BC6H_RGBUfloat"))
            continue;
        for (unsigned n = 0; n < 4; n++) {
            uint8_t index[16];
            float d[16][3];

            for (unsigned i = 0; i < 16; i++)
                index[i] = (uint8_t)((i * 5 + n * 3) & 15);
            index[0] &= 7;
            bc6h_block(blocks[n], is_signed, is_signed ? sends[n] : uends[n], index, d);
            for (unsigned i = 0; i < 16; i++) {
                const unsigned x = (n & 1) * 4 + (i & 3), y = (n >> 1) * 4 + (i >> 2);

                memcpy(&want[4 * (y * N + x)], d[i], 3 * sizeof(float));
                want[4 * (y * N + x) + 3] = 1.0f;
            }
        }
        gaps_format_run(t, is_signed ? MTLPixelFormatBC6H_RGBFloat : MTLPixelFormatBC6H_RGBUfloat, name, N, N, blocks, 2 * 16, 4 * 16, want,
                        0, "to the bit: BC6H defines every step in whole numbers");
    }
    return true;
}

/* --- the part ---------------------------------------------------------------------------------------------------- */

/*
 * target_read: a pass that reads its own colour attachment. The pass's target is bound as a texture of the fragment
 * function, the encoder is told memoryBarrierWithScope:MTLBarrierScopeRenderTargets, and each fragment of the next
 * draw reads the pixel it is about to write. Core Animation's renderer draws that way on a Mac whose GPU has no
 * framebuffer fetch (rounded corners that clip, blend modes, backdrops): what it reads must be what the draws
 * before the barrier wrote, however often it is done in a pass.
 */
static NSString *const g_target_read_source =
    @GAPS_VS
     "struct TPar { float4 colour; };\n"
     "fragment float4 fs_plain(VOut in [[stage_in]], constant TPar &p [[buffer(0)]])\n"
     "{\n"
     "    return p.colour;\n"
     "}\n"
     "fragment float4 fs_invert(VOut in [[stage_in]], texture2d<float> target [[texture(0)]])\n"
     "{\n"
     "    float4 c = target.read(uint2(in.position.xy));\n"
     "    return float4(1.0 - c.rgb, c.a);\n"
     "}\n";

static void target_read_invert(uint8_t *want, unsigned w, unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
    for (unsigned y = y0; y < y1; y++)
        for (unsigned x = x0; x < x1; x++)
            for (int c = 0; c < 3; c++)
                want[4 * (y * w + x) + c] = (uint8_t)(255 - want[4 * (y * w + x) + c]);
}

/* `older`: with textureBarrier, the barrier's older name, which SkyLight's compositor sends. */
static bool gaps_target_read(struct amt *t, bool older)
{
    enum { W = 256, H = 192 };
    static uint8_t want[W * H * 4];
    id<MTLLibrary> lib = amt_library(t, g_target_read_source, "target_read");
    id<MTLRenderPipelineState> plain = lib ? amt_pipeline(t, lib, @"gaps_vs", @"fs_plain", MTLPixelFormatRGBA8Unorm, nil, "target_read: plain") : nil;
    id<MTLRenderPipelineState> invert = lib ? amt_pipeline(t, lib, @"gaps_vs", @"fs_invert", MTLPixelFormatRGBA8Unorm, nil, "target_read: invert") : nil;
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    const float left[4] = { 204 / 255.0f, 51 / 255.0f, 0, 1 };
    unsigned barriers = 0;

    /* (AMT_TARGET_READ_ANYWAY=1 tries it there: an Apple M4 fails it, the texture reads as nothing) */
    if (t->dev.hasUnifiedMemory && t->ref && !getenv("AMT_TARGET_READ_ANYWAY")) {
        amt_skip("target_read: not on a GPU of Apple's own design, which reads its target in the fragment function itself "
                 "([[color(0)]]) and has no barrier for render targets");
        return true;
    }
    NEED(plain && invert && target, "target_read: two pipeline states and a target");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 51 / 255.0, 102 / 255.0, 153 / 255.0, 1)];
    NEED(enc, "target_read: a render encoder");
    /* the ground, and another colour over its left half */
    for (unsigned i = 0; i < W * H; i++)
        memcpy(want + 4 * i, (const uint8_t[]){ 51, 102, 153, 255 }, 4);
    [enc setRenderPipelineState:plain];
    [enc setFragmentBytes:left length:sizeof(left) atIndex:0];
    [enc setScissorRect:(MTLScissorRect){ 0, 0, W / 2, H }];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    for (unsigned y = 0; y < H; y++)
        for (unsigned x = 0; x < W / 2; x++)
            memcpy(want + 4 * (y * W + x), (const uint8_t[]){ 204, 51, 0, 255 }, 4);
    /* every pixel replaced by what it holds, inverted; then the top half once more; then 21 small squares, each over
     * the one before it by half, so that a fragment reads what the draw just before it wrote */
    [enc setRenderPipelineState:invert];
    [enc setFragmentTexture:target atIndex:0];
    static const struct { unsigned x, y, w, h; } first[2] = { { 0, 0, W, H }, { 0, 0, W, H / 2 } };
    for (unsigned i = 0; i < 2 + 21; i++) {
        const MTLScissorRect r = i < 2 ? (MTLScissorRect){ first[i].x, first[i].y, first[i].w, first[i].h }
                                       : (MTLScissorRect){ 8 + (i - 2) * 11, 100 + (i - 2) * 3, 22, 22 };

        if (older) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            [enc textureBarrier];
#pragma clang diagnostic pop
        } else
            [enc memoryBarrierWithScope:MTLBarrierScopeRenderTargets afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment];
        barriers++;
        [enc setScissorRect:r];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        target_read_invert(want, W, (unsigned)r.x, (unsigned)r.y, (unsigned)(r.x + r.width), (unsigned)(r.y + r.height));
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "target_read"))
        return false;
    NSData *got = amt_read(t, target, 0, 0, 4, "target_read");
    gaps_same_u8(got, want, sizeof(want), 0, older ? "gaps.target_read.texture_barrier" : "gaps.target_read",
                 "target_read: a pass that reads its own target through a texture, after %s each time (%u barriers): every pixel is what the "
                 "draws before it left, inverted", older ? "textureBarrier" : "a memory barrier for render targets", barriers);
    return true;
}

bool amt_part_gaps(struct amt *t)
{
    RUN("sampler_pixel.render", gaps_sampler_pixel_render(t));
    RUN("sampler_pixel.turns", gaps_sampler_pixel_turns(t));
    RUN("sampler_pixel.kernel", gaps_sampler_pixel_kernel(t));
    RUN("indirect_gpu", gaps_indirect_gpu(t));
    RUN("row_bytes_product", gaps_row_bytes_product(t));
    RUN("simd_groups", gaps_simd_groups(t));
    RUN("new_texture_zero", gaps_new_texture_zero(t));
    RUN("target_read", gaps_target_read(t, false));
    RUN("target_read", gaps_target_read(t, true));
    RUN("handler_waits", gaps_handler_waits(t));
    RUN("tex1d", gaps_tex1d(t));
    RUN("tex1d_array", gaps_tex1d_array(t));
    RUN("cube_array", gaps_cube_array(t));
    RUN("swizzle", gaps_swizzle(t));
    RUN("resolve_depth", gaps_resolve(t, false));
    RUN("resolve_stencil", gaps_resolve(t, true));
    RUN("alpha_to_one", gaps_alpha_to_one(t));
    RUN("metallib", gaps_metallib(t));
    RUN("format", gaps_formats(t));
    return true;
}
