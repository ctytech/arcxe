/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal, part "server", the cases "skylight", "blur", "coredisplay" and "mps": the pipelines WindowServer's
 * compositor builds for itself, built here from Apple's own shader libraries, loaded where they lie on the machine
 * the test runs on, and drawn with (docs/HOW-IT-WORKS.md section 9).
 *
 * Why: SkyLight asks a library for a function and, for most of its functions, hands what it gets to the next call
 * unchecked: a function that does not come out of the library is a fault in WindowServer, and a pipeline that does
 * not build is an abort. So before WindowServer is ever given a device, every pair of functions it uses has to
 * come out of the device and build, with the constants it sets and for the formats it draws into. Which pairs,
 * constants, formats, vertex layouts and bindings was read from SkyLight and CoreDisplay of macOS 26.6.1 (the
 * table below is that reading's, by name and number; nothing of Apple's code or shader text is in this file).
 *
 *   skylight      the 18 pairs of SkyLightShaders.air64.metallib: each function taken by name, with its constants
 *                 set by index as SkyLight sets them (a sample of the option words); a pipeline for each format
 *                 and blend setting SkyLight asks for, made of a descriptor with exactly what SkyLight sets; a draw
 *                 with each, its arguments bound by what the pipeline says of them
 *   blur          the two background-blur shaders SkyLight compiles from source when it runs: the templates are
 *                 found in the loaded SkyLight image, filled with a body of the shape SkyLight generates, compiled
 *                 without options as SkyLight does, and the four passes of a blurred layer are drawn
 *   coredisplay   CoreDisplay's four functions: the pipeline it builds the moment it adopts a device (format
 *                 BGR10A2), the others, a colour fill and a texture copy on IOSurfaces, checked by pixel, and the
 *                 lookup table it fills by three blits whose image length is the whole buffer's
 *   mps           the two kernels of Metal Performance Shaders that SkyLight encodes (the integral image of the
 *                 wallpaper; screen telemetry, a class that is not public)
 *
 * What is checked: that every function and pipeline is there (a nil is named with the error Metal gives, which
 * says whose it is: the library's, the translator's, the card's driver's); that every draw's command buffer
 * completes; that a draw repeated gives the same bytes; and by pixel where what a function does is beyond doubt
 * (a constant colour, a texture copied). The pictures are recorded, but the two machines' libraries are two builds
 * of SkyLight (macOS 26 and 27), so a difference between their records proves nothing by itself.
 */
#import "amt.h"

#import <IOSurface/IOSurface.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>

#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>

#define NEEDV(cond, ...)    do { int ok_ = !!(cond); amt_check(ok_, __VA_ARGS__); if (!ok_) return; } while (0)

@interface NSObject (AMTSkyLightNotPublic)
- (void)textureBarrier;
- (BOOL)supportsMemorylessRenderTargets;
- (BOOL)supportsYCBCRFormats12;
- (void)setCompletionQueue:(dispatch_queue_t)queue;
- (void)setSubmissionQueue:(dispatch_queue_t)queue;
- (void)setGPUPriority:(NSUInteger)priority;
/* MPSImageScreenTelemetry (MPSImage.framework, not public) */
- (void)setZoneWidth:(NSUInteger)w;
- (void)setZoneHeight:(NSUInteger)h;
- (void)setNumberOfZonesInX:(NSUInteger)n;
- (void)setNumberOfZonesInY:(NSUInteger)n;
- (void)encodeToCommandBuffer:(id<MTLCommandBuffer>)cb sourceTexture:(id<MTLTexture>)src destinationBuffer:(id<MTLBuffer>)dst
            destinationOffset:(NSUInteger)offset;
@end

#define SKYLIGHT_DIR    "/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources"
#define SKYLIGHT_LIB    SKYLIGHT_DIR "/SkyLightShaders.air64.metallib"
#define COREDISPLAY_LIB "/System/Library/Frameworks/CoreDisplay.framework/Versions/A/Resources/default.metallib"

enum { TW = 64, TH = 64 };                      /* the targets' size */

/* --- what SkyLight builds (the reading's table) ------------------------------------------------------------------ */

enum sl_layout { L_BASIC, L_COLOUR, L_UBER };
enum sl_constants { K_NONE, K_UBER18, K_SHADOW4, K_BLUR57, K_LANCZOS18 };

struct sl_row {
    int row;                                    /* its number in the reading's table */
    const char *vertex, *fragment;
    enum sl_constants constants;
    enum sl_layout layout;
    MTLPixelFormat formats[4];                  /* attachment 0, in each of these (0 ends the list) */
    MTLPixelFormat second;                      /* a second attachment (the two planes of a YCbCr surface), or 0 */
    bool blend_off, blend_on, blend_default;    /* which of CopyPipelineState's blend settings its callers ask for */
    const char *what;
};

#define F80  MTLPixelFormatBGRA8Unorm
#define F94  MTLPixelFormatBGR10A2Unorm
#define F115 MTLPixelFormatRGBA16Float
#define F70  MTLPixelFormatRGBA8Unorm
#define F10  MTLPixelFormatR8Unorm
#define F30  MTLPixelFormatRG8Unorm

static const struct sl_row g_rows[] = {
    {  1, "UberCompositeVertex", "UberCompositeFragment", K_UBER18, L_UBER, { F80, F94, F115 }, 0, true, true, false, "a window's content" },
    {  2, "SimpleColorVertex", "SimpleColorFragment", K_NONE, L_COLOUR, { F80, F94, F115 }, 0, true, true, false, "clears and constant colours" },
    {  3, "SimpleColorVertex", "ColorFillYCbCr", K_NONE, L_COLOUR, { F10 }, 0, true, false, false, "the luma plane of a display stream" },
    {  4, "SimpleColorVertex", "ColorFillYCbCr_ChromaOnly", K_NONE, L_COLOUR, { F30 }, 0, true, false, false, "its chroma plane" },
    {  5, "SimpleVertex", "SimpleTextureFragment", K_NONE, L_BASIC, { F80, F70, F94 }, 0, true, false, false, "a texture copied" },
    {  6, "SimpleVertex", "SimpleTextureTintFragment", K_NONE, L_BASIC, { F80, F94 }, 0, true, true, false, "transitions" },
    {  7, "SimpleTextureLightingVertex", "SimpleTextureLightingFragment", K_NONE, L_BASIC, { F80, F94 }, 0, false, true, false, "transitions with lighting" },
    {  8, "SimpleVertex", "SimpleTextureFragmentUV", K_NONE, L_BASIC, { F30 }, 0, true, false, false, "4:2:0 chroma" },
    {  9, "SimpleVertex", "AlphaTextureFragment", K_NONE, L_BASIC, { F70 }, 0, true, false, false, "a window's corner mask" },
    { 10, "SimpleVertex", "GroupFadeTextureFragment", K_NONE, L_BASIC, { F80, F94 }, 0, false, true, false, "a group that fades" },
    { 11, "SimpleVertex", "SimpleGrayscale", K_NONE, L_BASIC, { F80, F94 }, 0, true, false, false, "grayscale, of the target itself" },
    { 12, "SimpleVertex", "RippleFragment", K_NONE, L_BASIC, { F80, F94 }, 0, false, true, false, "the ripple effect" },
    { 13, "SimpleVertex", "ShadowCompositeFragment", K_SHADOW4, L_BASIC, { F80, F94 }, 0, false, true, false, "a window's shadow" },
    { 14, "SimpleVertexShadow", "ShadowHorizontalBlurFragment", K_BLUR57, L_BASIC, { F70 }, 0, false, false, true, "making a shadow, pass 1" },
    { 15, "SimpleVertexShadow", "ShadowVerticalBlurFragment", K_BLUR57, L_BASIC, { F10 }, 0, true, false, false, "making a shadow, pass 2" },
    { 16, "SimpleVertexShadow", "ShadowVerticalBlurRGBAFragment", K_BLUR57, L_BASIC, { F80 }, 0, true, false, false, "making a shadow with a rim, pass 2" },
    { 17, "SimpleVertex", "UberResampleLanczosFragmentBGRA", K_LANCZOS18, L_BASIC, { F80, F94, F115 }, 0, true, false, false, "a scaled copy" },
    { 18, "SimpleVertex", "UberResampleLanczosFragmentYCbCr", K_LANCZOS18, L_BASIC, { F10 }, F30, true, false, false, "a scaled copy into two planes" },
};

/* The option words of a kind of constants that the test builds: a sample of what SkyLight can make. */
static unsigned sl_words(enum sl_constants k, uint64_t *w, unsigned cap)
{
    unsigned n = 0;
#define W(x) do { if (n < cap) w[n++] = (x); } while (0)

    switch (k) {
    case K_NONE:
        W(0);
        break;
    case K_UBER18:
        /* bits 0-5 and 8-10 in any combination, with at most one of 6 and 7: each bit alone, what a plain desktop
         * makes (opaque, with alpha, fading, colour-matched, dithered, rotated-box), and the most at once */
        W(0x0); W(0x4); W(0x2); W(0x6);
        for (int b = 0; b <= 10; b++)
            if (b != 1 && b != 2)               /* (those two alone are in the line above: no word twice) */
                W(1ull << b);
        W(0x3); W(0x5);
        W(0x44); W(0x84); W(0x24); W(0x204); W(0x404); W(0x46); W(0x86); W(0x64); W(0xa4);
        W(0x77f); W(0x7bf);
        break;
    case K_SHADOW4:
        for (uint64_t x = 0; x < 16; x++)
            W(x);
        break;
    case K_BLUR57: {
        /* bit 0: the horizontal pass; bits 1-4: one rim state; bits 5-15: the radius is one of eleven; bits 16-45: a
         * thermometer over thirty more radii; bits 46-51: the rim's radius; bits 52-56: the inner rim's radius */
        static const int eq[] = { 5, 6, 8, 10, 15 };
        static const int ge[] = { 0, 3, 11, 29 };
        for (unsigned h = 0; h < 2; h++) {
            for (unsigned i = 0; i < 5; i++)
                W(h | 1ull << (1 + i % 4) | 1ull << eq[i] | 1ull << (46 + i % 6) | 1ull << (52 + i % 5));
            for (unsigned i = 0; i < 4; i++)
                W(h | 1ull << (1 + i) | ((1ull << (ge[i] + 1)) - 1) << 16 | 1ull << (46 + (i + 2) % 6) | 1ull << 52);
        }
        break;
    }
    case K_LANCZOS18:
        W(0x0); W(0x40);
        for (int b = 12; b <= 15; b++) {
            W(1ull << b);
            W(1ull << b | 0x40);
        }
        break;
    }
#undef W
    return n;
}

static unsigned sl_bits(enum sl_constants k)
{
    return k == K_UBER18 || k == K_LANCZOS18 ? 18 : k == K_SHADOW4 ? 4 : k == K_BLUR57 ? 57 : 0;
}

static MTLVertexDescriptor *sl_layout(enum sl_layout l)
{
    MTLVertexDescriptor *d = [MTLVertexDescriptor vertexDescriptor];

    if (l == L_COLOUR) {
        d.attributes[0].format = MTLVertexFormatFloat4;
        d.attributes[0].offset = 0;
        d.attributes[1].format = MTLVertexFormatFloat2;
        d.attributes[1].offset = 16;
        d.layouts[0].stride = 32;
    } else {
        d.attributes[0].format = MTLVertexFormatFloat2;
        d.attributes[0].offset = 0;
        d.attributes[1].format = MTLVertexFormatFloat2;
        d.attributes[1].offset = 8;
        d.layouts[0].stride = 16;
        if (l == L_UBER) {
            d.attributes[2].format = MTLVertexFormatFloat;
            d.attributes[2].offset = 16;
            d.layouts[0].stride = 24;
        }
    }
    d.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;
    return d;
}

/* A function with the bits of `word` as bool constants at indices 0 to bits - 1, as SkyLight sets them. */
static id<MTLFunction> sl_function(id<MTLLibrary> lib, const char *name, unsigned bits, uint64_t word, NSError **error)
{
    if (!bits)
        return [lib newFunctionWithName:@(name)];
    MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
    for (unsigned i = 0; i < bits; i++) {
        const bool on = (word >> i) & 1;

        [values setConstantValue:&on type:MTLDataTypeBool atIndex:i];
    }
    return [lib newFunctionWithName:@(name) constantValues:values error:error];
}

/* The descriptor SkyLight's CopyPipelineState makes, and nothing more: the two functions, the vertex descriptor,
 * attachment 0's format and blending, and its two destination factors unless the default factors are kept. */
static MTLRenderPipelineDescriptor *sl_descriptor(id<MTLFunction> vf, id<MTLFunction> ff, MTLVertexDescriptor *vd, MTLPixelFormat format,
                                                  MTLPixelFormat second, bool blend, bool keep_default)
{
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];

    d.vertexFunction = vf;
    d.fragmentFunction = ff;
    d.vertexDescriptor = vd;
    for (int a = 0; a < (second ? 2 : 1); a++) {
        d.colorAttachments[a].pixelFormat = a ? second : format;
        d.colorAttachments[a].blendingEnabled = blend;
        if (!keep_default) {
            d.colorAttachments[a].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
            d.colorAttachments[a].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        }
    }
    return d;
}

/* --- drawing with a pipeline, its arguments bound by what it says of them ---------------------------------------- */

struct sl_ctx {
    struct amt *t;
    id<MTLBuffer> pool;                 /* vertex data, as SkyLight's pool holds it: one buffer, a running offset */
    NSUInteger pool_used;
    id<MTLTexture> tex2d, tex1d, tex1d_array, tex2d_r8;
    id<MTLSamplerState> linear, nearest, linear_pixel, nearest_pixel, trilinear;
    bool transposed;                    /* the matrix is given by rows (found by drawing a colour) */
    bool matrix_known;
};

static void sl_matrix(const struct sl_ctx *c, float w, float h, float m[16])
{
    /* pixels, origin top left, to clip space */
    const float cols[16] = { 2 / w, 0, 0, 0,   0, -2 / h, 0, 0,   0, 0, 1, 0,   -1, 1, 0, 1 };

    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            m[4 * i + j] = c->transposed ? cols[4 * j + i] : cols[4 * i + j];
}

/* Six vertices of a rectangle in the pool, in SkyLight's order; where they begin. */
static NSUInteger sl_rect(struct sl_ctx *c, enum sl_layout l, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                          const float colour[4])
{
    const float px[6] = { x0, x0, x1, x1, x0, x1 }, py[6] = { y0, y1, y0, y0, y1, y1 };
    const float pu[6] = { u0, u0, u1, u1, u0, u1 }, pv[6] = { v0, v1, v0, v0, v1, v1 };
    const NSUInteger stride = l == L_COLOUR ? 32 : l == L_UBER ? 24 : 16, at = c->pool_used;
    float *p = (float *)((uint8_t *)c->pool.contents + at);

    for (int i = 0; i < 6; i++) {
        if (l == L_COLOUR) {
            memcpy(p, colour, 16);
            p[4] = px[i];
            p[5] = py[i];
            p[6] = p[7] = 0;
            p += 8;
        } else {
            p[0] = px[i];
            p[1] = py[i];
            p[2] = pu[i];
            p[3] = pv[i];
            if (l == L_UBER) {
                p[4] = 1.0f;
                p[5] = 0;
                p += 6;
            } else {
                p += 4;
            }
        }
    }
    [c->pool didModifyRange:NSMakeRange(at, 6 * stride)];
    c->pool_used += 6 * stride;
    return at;
}

/* Bytes for a buffer argument of `size` bytes: by its struct's members where the pipeline tells them (floats that
 * are not 0 or 1, integers 1, bools 0), else floats; at least `least` bytes of them. */
static NSMutableData *sl_bytes(id<MTLBufferBinding> b, NSUInteger fallback, NSUInteger least)
{
    static const float f[4] = { 0.75f, 0.5f, 0.25f, 1.0f };
    const NSUInteger size = b && b.bufferDataSize ? b.bufferDataSize : fallback;
    NSMutableData *d = [NSMutableData dataWithLength:MAX(MAX(size, least), (NSUInteger)4)];
    float *p = d.mutableBytes;

    for (NSUInteger i = 0; i + 4 <= d.length; i += 4)
        p[i / 4] = f[(i / 4) & 3];
    for (MTLStructMember *m in b.bufferStructType.members) {
        const MTLDataType type = m.dataType;
        const NSUInteger at = m.offset;

        if ((type >= MTLDataTypeInt && type <= MTLDataTypeUInt4) && at + 4 <= d.length)
            *(uint32_t *)((uint8_t *)d.mutableBytes + at) = 1;
        else if ((type >= MTLDataTypeBool && type <= MTLDataTypeBool4) && at + 1 <= d.length)
            memset((uint8_t *)d.mutableBytes + at, 0, MIN((NSUInteger)4, d.length - at));
    }
    return d;
}

static bool sl_resources(struct sl_ctx *c)
{
    struct amt *t = c->t;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:TW height:TH mipmapped:NO];
    uint8_t px[TW * TH * 4];
    uint16_t halves[1024];
    MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];

    /* (managed storage, as SkyLight's pool asks for: 0x10) */
    c->pool = [t->dev newBufferWithLength:0x40000 options:MTLResourceStorageModeManaged];
    c->pool_used = 96;                  /* (not at the buffer's start: the pool hands out running offsets) */
    d.usage = MTLTextureUsageShaderRead;
    c->tex2d = [t->dev newTextureWithDescriptor:d];
    for (unsigned y = 0; y < TH; y++)
        for (unsigned x = 0; x < TW; x++) {
            uint8_t *q = px + 4 * (y * TW + x);

            q[0] = (uint8_t)(x * 4);
            q[1] = (uint8_t)(y * 4);
            q[2] = (uint8_t)((x + y) * 2);
            q[3] = 255;
        }
    [c->tex2d replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0 withBytes:px bytesPerRow:TW * 4];
    d.pixelFormat = MTLPixelFormatR8Unorm;
    c->tex2d_r8 = [t->dev newTextureWithDescriptor:d];
    for (unsigned i = 0; i < TW * TH; i++)
        px[i] = (uint8_t)(i * 3);
    [c->tex2d_r8 replaceRegion:MTLRegionMake2D(0, 0, TW, TH) mipmapLevel:0 withBytes:px bytesPerRow:TW];
    /* a one-dimensional texture of bytes, as the ripple's wave is: 200 wide, format R8, filled by a blit from a buffer */
    MTLTextureDescriptor *d1 = [MTLTextureDescriptor new];
    d1.textureType = MTLTextureType1D;
    d1.pixelFormat = MTLPixelFormatR8Unorm;
    d1.width = 200;
    d1.usage = MTLTextureUsageShaderRead;
    d1.storageMode = MTLStorageModeManaged;
    c->tex1d = [t->dev newTextureWithDescriptor:d1];
    uint8_t wave[200];
    for (unsigned i = 0; i < 200; i++)
        wave[i] = (uint8_t)(128 + 100 * sin(i * 0.1));
    id<MTLBuffer> wb = [t->dev newBufferWithBytes:wave length:200 options:0];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    if (c->tex1d && wb)
        [blit copyFromBuffer:wb sourceOffset:0 sourceBytesPerRow:200 sourceBytesPerImage:200 sourceSize:MTLSizeMake(200, 1, 1) toTexture:c->tex1d
            destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    amt_commit_wait(cb, "skylight: the wave texture, filled by a blit");
    /* the colour converter's lookup: a one-dimensional array of six, 1024 wide, 16-bit floats, a slice at a time */
    MTLTextureDescriptor *da = [MTLTextureDescriptor new];
    da.textureType = MTLTextureType1DArray;
    da.pixelFormat = MTLPixelFormatR16Float;
    da.width = 1024;
    da.arrayLength = 6;
    da.usage = MTLTextureUsageShaderRead;
    c->tex1d_array = [t->dev newTextureWithDescriptor:da];
    for (unsigned k = 0; k < 6; k++) {
        for (unsigned i = 0; i < 1024; i++)
            halves[i] = (uint16_t)(0x3800 + ((i * (k + 1)) & 0x3ff));     /* halves between 0.5 and 1 */
        [c->tex1d_array replaceRegion:MTLRegionMake1D(0, 1024) mipmapLevel:0 slice:k withBytes:halves bytesPerRow:2048 bytesPerImage:2048];
    }
    /* the five samplers of SkyLight's compositor, made of one descriptor changed step by step */
    c->nearest = [t->dev newSamplerStateWithDescriptor:s];
    s.normalizedCoordinates = NO;
    c->nearest_pixel = [t->dev newSamplerStateWithDescriptor:s];
    s.minFilter = MTLSamplerMinMagFilterLinear;
    s.magFilter = MTLSamplerMinMagFilterLinear;
    c->linear_pixel = [t->dev newSamplerStateWithDescriptor:s];
    s.normalizedCoordinates = YES;
    c->linear = [t->dev newSamplerStateWithDescriptor:s];
    s.mipFilter = MTLSamplerMipFilterLinear;
    s.maxAnisotropy = 8;
    c->trilinear = [t->dev newSamplerStateWithDescriptor:s];
    CHECK(c->pool && c->tex2d && c->tex2d_r8 && c->tex1d && c->tex1d_array, "skylight: a managed buffer for vertices, and the textures "
          "SkyLight makes: 2D, one-dimensional (R8, filled by a blit), a one-dimensional array of 16-bit floats (filled a slice at a time)");
    CHECK(c->nearest && c->nearest_pixel && c->linear_pixel && c->linear && c->trilinear, "skylight: the compositor's five samplers: "
          "nearest, nearest in pixels, linear in pixels, linear, trilinear with anisotropy 8");
    id<MTLDepthStencilState> ds = [t->dev newDepthStencilStateWithDescriptor:[MTLDepthStencilDescriptor new]];
    CHECK(ds != nil, "skylight: its depth-stencil state, of a default descriptor");
    return c->pool && c->tex2d && c->tex2d_r8 && c->tex1d && c->tex1d_array && c->linear && c->nearest;
}

/*
 * One draw with a pipeline into a target of its formats: a rectangle from 8,8 to 56,56 of six vertices from the
 * pool, the matrix at vertex buffer 1, and every other argument the pipeline names: buffers by setFragmentBytes: /
 * setVertexBytes:, textures of the kind each is, a sampler for each sampler. Returns the target's bytes, or nil
 * with the reason.
 */
static void sl_bind_buffer(struct sl_ctx *c, id<MTLRenderCommandEncoder> enc, id<MTLBufferBinding> b, bool vertex);

static NSData *sl_draw(struct sl_ctx *c, id<MTLRenderPipelineState> pso, MTLRenderPipelineReflection *refl, enum sl_layout layout,
                       MTLPixelFormat format, MTLPixelFormat second, const float colour[4], id<MTLTexture> source, bool pixel_coords,
                       NSString **why)
{
    struct amt *t = c->t;
    id<MTLTexture> target = amt_texture2d(t, format, TW, TH, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> target2 = second ? amt_texture2d(t, second, TW, TH, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead) : nil;
    MTLRenderPassDescriptor *pass = amt_pass(target, 0, 0, 0, 0);
    float m[16];
    bool sampler_bound = false;

    if (!target || (second && !target2)) {
        *why = @"no target texture";
        return nil;
    }
    if (target2) {
        pass.colorAttachments[1].texture = target2;
        pass.colorAttachments[1].loadAction = MTLLoadActionClear;
        pass.colorAttachments[1].storeAction = MTLStoreActionStore;
    }
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    if (!enc) {
        *why = @"no render encoder";
        return nil;
    }
    [enc setRenderPipelineState:pso];
    [enc setViewport:(MTLViewport){ 0, 0, TW, TH, 0, 1 }];
    [enc setScissorRect:(MTLScissorRect){ 0, 0, TW, TH }];
    sl_matrix(c, TW, TH, m);
    /* the matrix at vertex buffer 1, by bytes; where a vertex function takes more there than a matrix (the lighting
     * of a transition: a struct that begins with one), all of it is given, the matrix first */
    NSMutableData *at1 = [NSMutableData dataWithBytes:m length:64];
    for (id<MTLBinding> b in refl.vertexBindings) {
        if (b.type != MTLBindingTypeBuffer || b.index == 0 || b.index >= 30)
            continue;
        if (b.index != 1) {
            sl_bind_buffer(c, enc, (id<MTLBufferBinding>)b, true);
        } else if (((id<MTLBufferBinding>)b).bufferDataSize > 64) {
            at1 = sl_bytes((id<MTLBufferBinding>)b, 64, 0);
            memcpy(at1.mutableBytes, m, 64);
        }
    }
    for (id<MTLBinding> b in refl.fragmentBindings) {
        if (b.type == MTLBindingTypeBuffer) {
            sl_bind_buffer(c, enc, (id<MTLBufferBinding>)b, false);
        } else if (b.type == MTLBindingTypeTexture) {
            const MTLTextureType type = ((id<MTLTextureBinding>)b).textureType;

            [enc setFragmentTexture:type == MTLTextureType1D ? c->tex1d : type == MTLTextureType1DArray ? c->tex1d_array :
                                    (b.index == 0 && source) ? source : c->tex2d atIndex:b.index];
        } else if (b.type == MTLBindingTypeSampler) {
            [enc setFragmentSamplerState:pixel_coords ? c->linear_pixel : c->linear atIndex:b.index];
            sampler_bound = true;
        }
    }
    /* texture coordinates: 0 to 1 for a sampler the caller binds; pixels for a function that brings its own */
    const bool pixels = pixel_coords || !sampler_bound;
    const NSUInteger at = sl_rect(c, layout, 8, 8, 56, 56, pixels ? 8 : 0.125f, pixels ? 8 : 0.125f, pixels ? 56 : 0.875f, pixels ? 56 : 0.875f, colour);
    [enc setVertexBuffer:c->pool offset:at atIndex:0];
    [enc setVertexBytes:at1.bytes length:at1.length atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
        *why = [NSString stringWithFormat:@"the command buffer did not complete (status %lu%s%@)", (unsigned long)cb.status, cb.error ? ": " : "",
                cb.error ? cb.error.localizedDescription : @""];
        return nil;
    }
    const NSUInteger bpp = format == MTLPixelFormatRGBA16Float ? 8 : format == MTLPixelFormatR8Unorm ? 1 : format == MTLPixelFormatRG8Unorm ? 2 : 4;
    NSData *bytes = amt_read(t, target, 0, 0, bpp, "skylight: the target");
    if (!bytes)
        *why = @"the target could not be read back";
    return bytes;
}

/*
 * A buffer argument of a stage, bound. An argument that is a struct is given as SkyLight gives its argument
 * structs, by bytes of the struct's size. An argument that is an array of plain values (the weights of a shadow's
 * blur) has no length the pipeline could tell: its "size" is one element's, and the function reads as many as its
 * radius needs. Bound with one element, the function reads beyond what was bound, which Metal leaves undefined:
 * the two machines' pictures differed in exactly the channel the weights feed, for exactly the constants that
 * bring a weights argument. So such an argument gets a buffer of 64 KiB.
 */
enum { SL_ARRAY_BYTES = 65536 };
static void sl_bind_buffer(struct sl_ctx *c, id<MTLRenderCommandEncoder> enc, id<MTLBufferBinding> b, bool vertex)
{
    if (b.bufferStructType) {
        NSData *bytes = sl_bytes(b, 256, 0);

        if (vertex)
            [enc setVertexBytes:bytes.bytes length:bytes.length atIndex:b.index];
        else
            [enc setFragmentBytes:bytes.bytes length:bytes.length atIndex:b.index];
    } else {
        NSData *bytes = sl_bytes(b, 256, SL_ARRAY_BYTES);
        id<MTLBuffer> buffer = [c->t->dev newBufferWithBytes:bytes.bytes length:bytes.length options:0];

        if (vertex)
            [enc setVertexBuffer:buffer offset:0 atIndex:b.index];
        else
            [enc setFragmentBuffer:buffer offset:0 atIndex:b.index];
    }
}

/* --- the case "skylight" ------------------------------------------------------------------------------------------- */

static void case_skylight(struct amt *t)
{
    struct sl_ctx c = { .t = t };
    NSError *error = nil;
    NSString *path = @SKYLIGHT_LIB;

    if (![[NSFileManager defaultManager] fileExistsAtPath:path]) {
        amt_skip("skylight: this system has no %s", SKYLIGHT_LIB);
        return;
    }
    /* as SkyLight asks for it: by a file URL */
    id<MTLLibrary> lib = [t->dev newLibraryWithURL:[NSURL fileURLWithPath:path isDirectory:NO] error:&error];
    NEEDV(lib != nil, "skylight: newLibraryWithURL: gives SkyLight's own shader library (%s)", error ? error.localizedDescription.UTF8String : "ok");
    NSArray<NSString *> *names = lib.functionNames;
    amt_note("skylight: %lu functions in %s", (unsigned long)names.count, path.lastPathComponent.UTF8String);
    /* what SkyLight decides by, of this device */
    const bool memoryless = [(id)t->dev respondsToSelector:@selector(supportsMemorylessRenderTargets)] && [(id)t->dev supportsMemorylessRenderTargets];
    const bool ycbcr = [(id)t->dev respondsToSelector:@selector(supportsYCBCRFormats12)] && [(id)t->dev supportsYCBCRFormats12];
    amt_note("skylight: the device says: memoryless render targets %d, YCbCr formats %d (a yes to the first gives every pass a second, "
             "memoryless attachment; a yes to the second makes YCbCr surfaces single textures of formats that are not public)", memoryless, ycbcr);
    if (!t->ref)
        CHECK(!memoryless && !ycbcr, "skylight: the card's driver says no to both, so SkyLight draws into one attachment and keeps YCbCr "
              "surfaces as two planes of public formats");
    if (!sl_resources(&c))
        return;

    unsigned rows = 0, rows_here = 0, functions = 0, functions_nil = 0, pipelines = 0, pipelines_nil = 0, draws = 0, draws_bad = 0, same = 0,
             repeated = 0;
    double slowest_ms = 0, build_ms = 0;
    for (unsigned r = 0; r < sizeof(g_rows) / sizeof(g_rows[0]); r++) {
        const struct sl_row *row = &g_rows[r];
        uint64_t words[64];
        const unsigned nwords = sl_words(row->constants, words, 64), bits = sl_bits(row->constants);
        MTLVertexDescriptor *vd = sl_layout(row->layout);

        rows++;
        if (![names containsObject:@(row->vertex)] || ![names containsObject:@(row->fragment)]) {
            /* (another build of SkyLight than the one the table was read from) */
            if (t->ref)
                amt_skip("skylight: row %d: this system's library has no %s or no %s", row->row, row->vertex, row->fragment);
            else
                amt_check(0, "skylight: row %d: the library has %s and %s", row->row, row->vertex, row->fragment);
            continue;
        }
        rows_here++;
        double row_ms = 0, row_worst = 0;
        uint64_t row_worst_word = 0;
        unsigned row_pipelines = 0;
        for (unsigned w = 0; w < nwords; w++) {
            NSError *ve = nil, *fe = nil;
            id<MTLFunction> vf = sl_function(lib, row->vertex, bits, words[w], &ve), ff = sl_function(lib, row->fragment, bits, words[w], &fe);

            functions += 2;
            if (!vf || !ff) {
                functions_nil += !vf + !ff;
                amt_check(0, "skylight: row %d (%s), constants %#llx: %s%s%s is nil: WindowServer would fault here (%s)", row->row, row->what,
                          words[w], !vf ? row->vertex : "", !vf && !ff ? " and " : "", !ff ? row->fragment : "",
                          (ve ?: fe) ? (ve ?: fe).localizedDescription.UTF8String : "no error given");
                continue;
            }
            for (unsigned f = 0; f < 4 && row->formats[f]; f++) {
                for (int mode = 0; mode < 3; mode++) {
                    const bool blend = mode != 0, keep = mode == 2;
                    NSString *why = nil;
                    MTLRenderPipelineReflection *refl = nil;
                    NSError *pe = nil;

                    if ((mode == 0 && !row->blend_off) || (mode == 1 && !row->blend_on) || (mode == 2 && !row->blend_default))
                        continue;
                    const double t0 = amt_ms();
                    id<MTLRenderPipelineState> pso = [t->dev newRenderPipelineStateWithDescriptor:sl_descriptor(vf, ff, vd, row->formats[f], row->second, blend, keep)
                                                                                           options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo
                                                                                        reflection:&refl error:&pe];
                    build_ms += amt_ms() - t0;
                    row_ms += amt_ms() - t0;
                    row_pipelines++;
                    /* (AMT_SKYLIGHT_TIMES=1: every pipeline that took a tenth of a second or more) */
                    if (amt_ms() - t0 >= 100 && getenv("AMT_SKYLIGHT_TIMES"))
                        printf("  time skylight: row %d constants %#llx format %lu: %.0f ms\n", row->row, (unsigned long long)words[w],
                               (unsigned long)row->formats[f], amt_ms() - t0);
                    if (amt_ms() - t0 > row_worst) {
                        row_worst = amt_ms() - t0;
                        row_worst_word = words[w];
                    }
                    pipelines++;
                    if (!pso) {
                        pipelines_nil++;
                        amt_check(0, "skylight: row %d (%s), constants %#llx, format %lu, blend %d: no pipeline: WindowServer would abort here (%s)",
                                  row->row, row->what, words[w], (unsigned long)row->formats[f], mode,
                                  pe ? pe.localizedDescription.UTF8String : "no error given");
                        continue;
                    }
                    /* one draw for each pair of functions and format (the blend settings share the functions) */
                    if (mode != (row->blend_off ? 0 : row->blend_on ? 1 : 2))
                        continue;
                    static const float colour[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
                    /* AMT_SKYLIGHT_ARGS=1: what the pipeline says the fragment function takes, to hold against the reading */
                    if (f == 0 && getenv("AMT_SKYLIGHT_ARGS")) {
                        NSMutableString *a = [NSMutableString string];

                        for (id<MTLBinding> b in refl.fragmentBindings) {
                            if (b.type == MTLBindingTypeBuffer)
                                [a appendFormat:@" buffer %lu (%@, %lu bytes)", (unsigned long)b.index, b.name,
                                                (unsigned long)((id<MTLBufferBinding>)b).bufferDataSize];
                            else if (b.type == MTLBindingTypeTexture)
                                [a appendFormat:@" texture %lu (%@, type %lu)", (unsigned long)b.index, b.name,
                                                (unsigned long)((id<MTLTextureBinding>)b).textureType];
                            else
                                [a appendFormat:@" %s %lu (%@)", b.type == MTLBindingTypeSampler ? "sampler" : "argument", (unsigned long)b.index, b.name];
                        }
                        [a appendString:@"; the vertex function:"];
                        for (MTLVertexAttribute *va in vf.vertexAttributes)
                            [a appendFormat:@" attribute %lu (%@, type %lu%s)", (unsigned long)va.attributeIndex, va.name,
                                            (unsigned long)va.attributeType, va.active ? "" : ", not used"];
                        for (id<MTLBinding> b in refl.vertexBindings)
                            if (b.type == MTLBindingTypeBuffer)
                                [a appendFormat:@" buffer %lu (%@, %lu bytes)", (unsigned long)b.index, b.name,
                                                (unsigned long)((id<MTLBufferBinding>)b).bufferDataSize];
                        printf("  args skylight: row %d, constants %#llx:%s\n", row->row, words[w], a.UTF8String);
                    }
                    const double d0 = amt_ms();
                    NSData *first = sl_draw(&c, pso, refl, row->layout, row->formats[f], row->second, colour, nil, false, &why);
                    slowest_ms = MAX(slowest_ms, amt_ms() - d0);
                    draws++;
                    if (!first) {
                        draws_bad++;
                        amt_check(0, "skylight: row %d (%s), constants %#llx, format %lu: the draw: %s", row->row, row->what, words[w],
                                  (unsigned long)row->formats[f], why.UTF8String);
                        continue;
                    }
                    /* the same draw again gives the same bytes (of the first format and the first constants: enough to say so) */
                    if (f == 0 && w < 4) {
                        NSData *again = sl_draw(&c, pso, refl, row->layout, row->formats[f], row->second, colour, nil, false, &why);

                        repeated++;
                        same += again && [again isEqualToData:first];
                    }
                    if (f == 0 && row->formats[0] == F80) {
                        char name[96];

                        snprintf(name, sizeof(name), "server.skylight.row%d.%llx", row->row, words[w]);
                        amt_record(name, 'U', 2, first.bytes, first.length);
                    }
                    /* by pixel, where there is no doubt: a constant colour is that colour inside the rectangle and
                     * nothing outside it (row 2 also settles which way round the matrix is given) */
                    if (row->row == 2 && f == 0 && mode == 0) {
                        const uint8_t *p = first.bytes;
                        const uint8_t *mid = p + 4 * (32 * TW + 32), *out = p + 4 * (2 * TW + 2);
                        bool ok = abs(mid[2] - 64) <= 1 && abs(mid[1] - 128) <= 1 && abs(mid[0] - 191) <= 1 && mid[3] == 255 && !out[0] && !out[3];

                        if (!ok && !c.matrix_known) {
                            c.transposed = true;
                            first = sl_draw(&c, pso, refl, row->layout, row->formats[f], row->second, colour, nil, false, &why);
                            p = first.bytes;
                            mid = p + 4 * (32 * TW + 32);
                            out = p + 4 * (2 * TW + 2);
                            ok = first && abs(mid[2] - 64) <= 1 && abs(mid[1] - 128) <= 1 && abs(mid[0] - 191) <= 1 && mid[3] == 255 && !out[0] && !out[3];
                        }
                        c.matrix_known = true;
                        CHECK(ok, "skylight: a constant colour (SimpleColor), six vertices from the pool and the matrix at vertex buffer 1: the "
                              "rectangle is that colour, and nothing is drawn outside it (inside %u,%u,%u,%u; outside %u,%u,%u,%u)%s", mid[2], mid[1],
                              mid[0], mid[3], out[2], out[1], out[0], out[3], c.transposed ? " (the matrix by rows)" : "");
                    }
                    if (row->row == 5 && f == 0) {
                        /* SimpleTexture with the linear sampler and coordinates 0.125 to 0.875: pixel x, y reads texel x, y */
                        const uint8_t *p = first.bytes, *mid = p + 4 * (30 * TW + 20);
                        const bool ok = abs(mid[2] - 20 * 4) <= 2 && abs(mid[1] - 30 * 4) <= 2 && abs(mid[0] - 50 * 2) <= 2;

                        CHECK(ok, "skylight: a texture copied (SimpleTexture): pixel 20,30 is the texture's texel 20,30 (%u,%u,%u, wanted 80,120,100)",
                              mid[2], mid[1], mid[0]);
                    }
                }
            }
        }
        /* (how long a pair's pipelines took to make: a compositor waits that long the first time it draws with one) */
        if (row_ms >= 100 || g_verbose)
            printf("  time skylight: row %d (%s + %s): %u pipelines in %.0f ms, the slowest %.0f ms (constants %#llx)\n", row->row, row->vertex,
                   row->fragment, row_pipelines, row_ms, row_worst, (unsigned long long)row_worst_word);
    }
    CHECK(rows_here == rows || t->ref, "skylight: the library has the functions of all %u pairs SkyLight uses (%u)", rows, rows_here);
    CHECK(!functions_nil, "skylight: every function comes out of the library, with its constants set by index as SkyLight sets them: %u "
          "functions asked for, %u nil", functions, functions_nil);
    CHECK(!pipelines_nil, "skylight: every pipeline builds, of a descriptor with exactly what SkyLight sets: %u pipelines, %u nil", pipelines,
          pipelines_nil);
    CHECK(!draws_bad, "skylight: a draw with each: %u draws, %u did not complete or could not be read back", draws, draws_bad);
    CHECK(same == repeated, "skylight: a draw repeated gives the same bytes (%u of %u)", same, repeated);
    printf("  time skylight: %u pipelines made in %.0f ms; the slowest first draw with one %.0f ms\n", pipelines, build_ms, slowest_ms);

    /* Row 11: the grayscale pass samples the target it draws into, after textureBarrier (the card only: an Apple
     * GPU has no barrier for render targets, and reads its target another way). */
    if (!t->ref && [names containsObject:@"SimpleGrayscale"]) {
        id<MTLFunction> vf = [lib newFunctionWithName:@"SimpleVertex"], ff = [lib newFunctionWithName:@"SimpleGrayscale"], cf =
            [lib newFunctionWithName:@"SimpleColorFragment"], cv = [lib newFunctionWithName:@"SimpleColorVertex"];
        id<MTLRenderPipelineState> gray = [t->dev newRenderPipelineStateWithDescriptor:sl_descriptor(vf, ff, sl_layout(L_BASIC), F80, 0, false, false) error:&error];
        id<MTLRenderPipelineState> fill = [t->dev newRenderPipelineStateWithDescriptor:sl_descriptor(cv, cf, sl_layout(L_COLOUR), F80, 0, false, false) error:&error];
        id<MTLTexture> target = amt_texture2d(t, F80, TW, TH, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        static const float colour[4] = { 1.0f, 0.5f, 0.0f, 1.0f };
        float m[16];

        if (gray && fill && target) {
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 1)];
            sl_matrix(&c, TW, TH, m);
            [enc setViewport:(MTLViewport){ 0, 0, TW, TH, 0, 1 }];
            [enc setRenderPipelineState:fill];
            [enc setVertexBuffer:c.pool offset:sl_rect(&c, L_COLOUR, 0, 0, TW, TH, 0, 0, 0, 0, colour) atIndex:0];
            [enc setVertexBytes:m length:64 atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            /* as CompositorMetal::composite does: the barrier, then the target itself at fragment texture 1 */
            [(id)enc textureBarrier];
            [enc setRenderPipelineState:gray];
            [enc setVertexBuffer:c.pool offset:sl_rect(&c, L_BASIC, 0, 0, TW, TH, 0, 0, TW, TH, colour) atIndex:0];
            [enc setVertexBytes:m length:64 atIndex:1];
            [enc setFragmentTexture:target atIndex:1];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            if (amt_commit_wait(cb, "skylight: the grayscale pass over its own target")) {
                NSData *bytes = amt_read(t, target, 0, 0, 4, "skylight: the grayscale target");
                const uint8_t *p = (const uint8_t *)bytes.bytes + 4 * (32 * TW + 32);

                /* a gray of an orange: three equal channels, and not the orange's */
                CHECK(bytes && abs(p[0] - p[1]) <= 1 && abs(p[1] - p[2]) <= 1 && p[1] > 40 && p[1] < 230, "skylight: the grayscale pass, which "
                      "samples the target it draws into after textureBarrier: the orange it found there is gray now (%u,%u,%u)", p[2], p[1], p[0]);
            }
        } else {
            amt_check(0, "skylight: the grayscale pass's pipelines (%s)", error ? error.localizedDescription.UTF8String : "no target");
        }
    }
}

/* --- the case "blur": the shaders SkyLight compiles from source --------------------------------------------------- */

/* A C string of SkyLight's own text section that contains `marker`, or NULL: the loaded image's __TEXT,__cstring is
 * searched (the string is read where it lies; nothing of it is kept beyond this run). */
static const char *skylight_string(const char *marker)
{
    for (uint32_t i = 0; i < _dyld_image_count(); i++) {
        const char *name = _dyld_get_image_name(i);
        unsigned long size = 0;

        if (!name || !strstr(name, "/SkyLight.framework/"))
            continue;
        const struct mach_header_64 *mh = (const struct mach_header_64 *)_dyld_get_image_header(i);
        const char *text = (const char *)getsectiondata(mh, "__TEXT", "__cstring", &size);
        if (!text || !size)
            continue;
        const char *hit = memmem(text, size, marker, strlen(marker));
        if (!hit)
            continue;
        while (hit > text && hit[-1])
            hit--;
        return hit;
    }
    return NULL;
}

/* A body of the shape SkyLight generates for a blur of `radius`: one statement per tap, each a weight times a
 * sample of the template's texture at a constant offset, added to the template's accumulator. The weights are a
 * triangle here (SkyLight's are a Gaussian's): the shape is the same. */
static NSString *blur_body(int radius, bool horizontal, const char *accumulator, const char *coordinate)
{
    NSMutableString *s = [NSMutableString stringWithFormat:@"// radius %d\n", radius];
    double total = 0;

    for (int k = -radius; k <= radius; k++)
        total += radius + 1 - abs(k);
    for (int k = -radius; k <= radius; k++) {
        const double w = (radius + 1 - abs(k)) / total;

        [s appendFormat:@"    %s += %.9f * tex2D.sample(s, %s + float2(%.1f, %.1f));\n", accumulator, w, coordinate, horizontal ? (double)k : 0.0,
            horizontal ? 0.0 : (double)k];
    }
    return s;
}

static void case_blur(struct amt *t)
{
    struct sl_ctx c = { .t = t };
    static const int radii[] = { 0, 4, 7, 40 };
    /* (AppKit brings SkyLight into every program that has a window server connection; asked for by name in case) */
    dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
    const char *horizontal = skylight_string("HorizontalBackgroundBlur.template"), *vertical = skylight_string("VerticalBackgroundBlurComposite.template");

    if (!horizontal || !vertical) {
        if (t->ref)
            amt_skip("blur: this system's SkyLight has not the two templates under these names");
        else
            amt_check(0, "blur: the two background-blur templates are in the loaded SkyLight image");
        return;
    }
    amt_note("blur: the templates: %zu and %zu bytes", strlen(horizontal), strlen(vertical));
    if (!sl_resources(&c))
        return;
    /* settle which way round the matrix is given, with a function of the template's own library later; SimpleVertex
     * of the templates is the precompiled one's twin, so what the case "skylight" finds holds: ask it of the library */
    NSError *error = nil;
    id<MTLLibrary> pre = [t->dev newLibraryWithURL:[NSURL fileURLWithPath:@SKYLIGHT_LIB isDirectory:NO] error:&error];
    id<MTLFunction> cv = [pre newFunctionWithName:@"SimpleColorVertex"], cf = [pre newFunctionWithName:@"SimpleColorFragment"],
                    sv = [pre newFunctionWithName:@"SimpleVertex"], sf = [pre newFunctionWithName:@"SimpleTextureFragment"];
    id<MTLRenderPipelineState> fill = cv && cf ? [t->dev newRenderPipelineStateWithDescriptor:sl_descriptor(cv, cf, sl_layout(L_COLOUR), F80, 0, false, false)
                                                                                         error:&error] : nil;
    MTLRenderPipelineReflection *copy_refl = nil;
    id<MTLRenderPipelineState> copy = sv && sf ? [t->dev newRenderPipelineStateWithDescriptor:sl_descriptor(sv, sf, sl_layout(L_BASIC), F80, 0, false, false)
                                                                                       options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo
                                                                                    reflection:&copy_refl error:&error] : nil;
    NEEDV(fill && copy, "blur: the two precompiled pipelines the blur's passes use beside its own (%s)", error ? error.localizedDescription.UTF8String : "ok");
    {
        static const float colour[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
        NSString *why = nil;
        NSData *first = sl_draw(&c, fill, nil, L_COLOUR, F80, 0, colour, nil, false, &why);
        const uint8_t *mid = (const uint8_t *)first.bytes + 4 * (32 * TW + 32);

        if (first && !(abs(mid[2] - 64) <= 1 && mid[3] == 255))
            c.transposed = true;
    }
    unsigned built = 0, drawn = 0, blurred = 0;
    for (unsigned k = 0; k < sizeof(radii) / sizeof(radii[0]); k++) {
        const int radius = radii[k];
        char *hs = NULL, *vs = NULL;

        /* as SkyLight does: the template is a format with one place for the body; no compile options at all */
        asprintf(&hs, horizontal, blur_body(radius, true, "color", "in_frag.tex_coord").UTF8String);
        asprintf(&vs, vertical, blur_body(radius, false, "back", "blurTexCoord").UTF8String);
        if (!hs || !vs) {
            free(hs);
            free(vs);
            continue;
        }
        NSError *he = nil, *ve = nil;
        id<MTLLibrary> hl = [t->dev newLibraryWithSource:@(hs) options:nil error:&he], vl = [t->dev newLibraryWithSource:@(vs) options:nil error:&ve];
        free(hs);
        free(vs);
        if (!hl || !vl) {
            amt_check(0, "blur: radius %d: the two libraries compile from the templates (%s)", radius,
                      (he ?: ve) ? (he ?: ve).localizedDescription.UTF8String : "no error given");
            continue;
        }
        id<MTLFunction> hv = [hl newFunctionWithName:@"SimpleVertex"], hf = [hl newFunctionWithName:@"HorizontalBackgroundBlur"],
                        vv = [vl newFunctionWithName:@"SimpleVertex"], vf = [vl newFunctionWithName:@"VerticalBackgroundBlurComposite"];
        MTLRenderPipelineReflection *hr = nil, *vr = nil;
        id<MTLRenderPipelineState> hp = hv && hf ? [t->dev newRenderPipelineStateWithDescriptor:sl_descriptor(hv, hf, sl_layout(L_BASIC), F80, 0, false, false)
                                                                                         options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo
                                                                                      reflection:&hr error:&he] : nil;
        id<MTLRenderPipelineState> vp = vv && vf ? [t->dev newRenderPipelineStateWithDescriptor:sl_descriptor(vv, vf, sl_layout(L_BASIC), F80, 0, true, false)
                                                                                         options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo
                                                                                      reflection:&vr error:&ve] : nil;
        if (!hp || !vp) {
            amt_check(0, "blur: radius %d: the two pipelines build (%s)", radius, (he ?: ve) ? (he ?: ve).localizedDescription.UTF8String : "a function is nil");
            continue;
        }
        built++;
        /* The four passes. The backdrop is the test's picture; the layer is a translucent colour. */
        id<MTLTexture> a = amt_texture2d(t, F80, TW, TH, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> b = amt_texture2d(t, F80, TW, TH, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLTexture> dest = amt_texture2d(t, F80, TW, TH, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        static const float layer[4] = { 0.1f, 0.1f, 0.1f, 0.2f };
        float m[16];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> enc;

        sl_matrix(&c, TW, TH, m);
#define BEGIN(target, load) enc = [cb renderCommandEncoderWithDescriptor:({ MTLRenderPassDescriptor *p_ = amt_pass(target, 0, 0, 0, 0); \
                                                                         p_.colorAttachments[0].loadAction = (load); p_; })]; \
                            [enc setViewport:(MTLViewport){ 0, 0, TW, TH, 0, 1 }]; [enc setVertexBytes:m length:64 atIndex:1]
#define ARGS(refl) for (id<MTLBinding> bd in (refl).fragmentBindings) \
                       if (bd.type == MTLBindingTypeBuffer) { NSData *by = sl_bytes((id<MTLBufferBinding>)bd, 64, 0); \
                                                              [enc setFragmentBytes:by.bytes length:by.length atIndex:bd.index]; }
        /* the destination holds the backdrop: the picture, copied with the precompiled pair and a sampler in pixels */
        BEGIN(dest, MTLLoadActionClear);
        [enc setRenderPipelineState:copy];
        [enc setFragmentTexture:c.tex2d atIndex:0];
        [enc setFragmentSamplerState:c.linear_pixel atIndex:0];
        [enc setVertexBuffer:c.pool offset:sl_rect(&c, L_BASIC, 0, 0, TW, TH, 0, 0, TW, TH, layer) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        /* 1: the backdrop into A */
        BEGIN(a, MTLLoadActionDontCare);
        [enc setRenderPipelineState:copy];
        [enc setFragmentTexture:dest atIndex:0];
        [enc setFragmentSamplerState:c.linear_pixel atIndex:0];
        [enc setVertexBuffer:c.pool offset:sl_rect(&c, L_BASIC, 0, 0, TW, TH, 0, 0, TW, TH, layer) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        /* 2: A blurred horizontally into B (the shader brings its own sampler, in pixels) */
        BEGIN(b, MTLLoadActionDontCare);
        [enc setRenderPipelineState:hp];
        ARGS(hr);
        [enc setFragmentTexture:a atIndex:0];
        [enc setVertexBuffer:c.pool offset:sl_rect(&c, L_BASIC, 0, 0, TW, TH, 0, 0, TW, TH, layer) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        /* 3: A cleared, and the layer itself drawn into it */
        BEGIN(a, MTLLoadActionClear);
        [enc setRenderPipelineState:fill];
        [enc setVertexBuffer:c.pool offset:sl_rect(&c, L_COLOUR, 16, 16, 48, 48, 0, 0, 0, 0, layer) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        /* 4: on the destination: the layer over the vertically blurred B, blended */
        BEGIN(dest, MTLLoadActionLoad);
        [enc setRenderPipelineState:vp];
        ARGS(vr);
        [enc setFragmentTexture:a atIndex:0];
        [enc setFragmentTexture:b atIndex:1];
        [enc setVertexBuffer:c.pool offset:sl_rect(&c, L_BASIC, 16, 16, 48, 48, 16, 16, 48, 48, layer) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
#undef BEGIN
#undef ARGS
        if (!amt_commit_wait(cb, "blur: the four passes"))
            continue;
        drawn++;
        NSData *out = amt_read(t, dest, 0, 0, 4, "blur: the destination");
        if (!out)
            continue;
        /* outside the layer the backdrop is untouched; inside, with a radius, it is no longer the backdrop's own
         * texel (the picture is a ramp along x and y, so a blur moves nothing in the middle of a ramp: the corner of
         * the layer, next to where the ramp's blue wraps, is where a blur shows) */
        const uint8_t *p = out.bytes, *outside = p + 4 * (4 * TW + 4);
        const bool untouched = abs(outside[2] - 16) <= 2 && abs(outside[1] - 16) <= 2;
        size_t differ = 0;
        for (unsigned y = 16; y < 48; y++)
            for (unsigned x = 16; x < 48; x++) {
                const uint8_t *q = p + 4 * (y * TW + x);

                differ += abs(q[2] - (int)(x * 4)) > 3 || abs(q[1] - (int)(y * 4)) > 3;
            }
        blurred += untouched && differ > 0;
        amt_note("blur: radius %d: outside the layer %u,%u,%u (the backdrop: 16,16,16); inside it %zu of 1024 pixels are not the backdrop's own",
                 radius, outside[2], outside[1], outside[0], differ);
        char name[64];
        snprintf(name, sizeof(name), "server.blur.radius%d", radius);
        amt_record(name, 'U', 3, out.bytes, out.length);
    }
    const unsigned n = sizeof(radii) / sizeof(radii[0]);
    CHECK(built == n, "blur: for each of %u radii (0, 4, 7 and 40 taps a side) the two shaders compile from SkyLight's templates, without "
          "compile options, and their pipelines build (%u)", n, built);
    CHECK(drawn == n, "blur: the four passes of a blurred layer draw with them: backdrop copied, blurred along x, the layer, blurred "
          "along y and composited (%u of %u)", drawn, n);
    CHECK(blurred == n, "blur: each time the backdrop outside the layer is untouched and the layer's inside is changed (%u of %u)", blurred, n);
}

/* --- the case "coredisplay" --------------------------------------------------------------------------------------- */

static IOSurfaceRef cd_surface(uint32_t fourcc, unsigned w, unsigned h)
{
    NSDictionary *props = @{ (id)kIOSurfaceWidth : @(w), (id)kIOSurfaceHeight : @(h), (id)kIOSurfaceBytesPerElement : @4,
                             (id)kIOSurfacePixelFormat : @(fourcc) };

    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static void case_coredisplay(struct amt *t)
{
    NSError *error = nil;

    if (![[NSFileManager defaultManager] fileExistsAtPath:@COREDISPLAY_LIB]) {
        amt_skip("coredisplay: this system has no %s", COREDISPLAY_LIB);
        return;
    }
    /* what CoreDisplay does the moment it adopts a device: the compiler's priority, its library by a file name,
     * three functions, and one pipeline for the 10-bit format */
    if ([(id)t->dev respondsToSelector:@selector(compilerPropagatesThreadPriority:)])
        [(id)t->dev performSelector:@selector(compilerPropagatesThreadPriority:) withObject:(id)kCFBooleanTrue];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"    /* (the call CoreDisplay makes) */
    id<MTLLibrary> lib = [t->dev newLibraryWithFile:@COREDISPLAY_LIB error:&error];
#pragma clang diagnostic pop
    NEEDV(lib != nil, "coredisplay: newLibraryWithFile: gives CoreDisplay's own library (%s)", error ? error.localizedDescription.UTF8String : "ok");
    id<MTLFunction> vertex = [lib newFunctionWithName:@"ViewportToNDC"], copy = [lib newFunctionWithName:@"TextureCopy"],
                    fill = [lib newFunctionWithName:@"ColorFill"];
    if (!vertex || !copy || !fill) {
        if (t->ref)
            amt_skip("coredisplay: this system's library has not the three functions under these names");
        else
            amt_check(0, "coredisplay: ViewportToNDC, TextureCopy and ColorFill come out of the library (%d %d %d)", vertex != nil, copy != nil, fill != nil);
        return;
    }
    CHECK(1, "coredisplay: ViewportToNDC, TextureCopy and ColorFill come out of the library");
    /* GPUPass with its two unsigned constants: all bits set (the generic one, built at adoption), and each feature mask */
    unsigned passes = 0, passes_nil = 0, pipelines = 0, pipelines_nil = 0;
    static const MTLPixelFormat formats[] = { MTLPixelFormatBGR10A2Unorm, MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGB10A2Unorm, MTLPixelFormatRGBA16Float };
    id<MTLRenderPipelineState> generic = nil;
    for (int k = -1; k < 16; k++) {
        const uint32_t a = k < 0 ? 0xffffffffu : (uint32_t)k, b = k < 0 ? 0xffffffffu : 0;
        MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
        NSError *fe = nil;

        [values setConstantValue:&a type:MTLDataTypeUInt atIndex:0];
        [values setConstantValue:&b type:MTLDataTypeUInt atIndex:1];
        id<MTLFunction> pass = [lib newFunctionWithName:@"GPUPass" constantValues:values error:&fe];
        passes++;
        if (!pass) {
            passes_nil++;
            amt_check(0, "coredisplay: GPUPass with constants %#x, %#x (%s)", a, b, fe ? fe.localizedDescription.UTF8String : "no error given");
            continue;
        }
        for (unsigned f = 0; f < (k < 0 ? 4u : 2u); f++) {
            /* a descriptor with what CoreDisplay sets: the two functions and the format */
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            NSError *pe = nil;

            d.vertexFunction = vertex;
            d.fragmentFunction = pass;
            d.colorAttachments[0].pixelFormat = formats[f];
            id<MTLRenderPipelineState> pso = [t->dev newRenderPipelineStateWithDescriptor:d error:&pe];
            pipelines++;
            if (!pso) {
                pipelines_nil++;
                amt_check(0, "coredisplay: the GPUPass pipeline, constants %#x, %#x, format %lu (%s)", a, b, (unsigned long)formats[f],
                          pe ? pe.localizedDescription.UTF8String : "no error given");
            } else if (k < 0 && f == 0) {
                generic = pso;
            }
        }
    }
    CHECK(!passes_nil && !pipelines_nil, "coredisplay: GPUPass with all bits set and with each of its sixteen feature masks, and a pipeline of "
          "each: for the 10-bit format first, as at adoption (%u functions, %u nil; %u pipelines, %u nil)", passes, passes_nil, pipelines, pipelines_nil);

    /* A command queue as CoreDisplay makes it: a label, two dispatch queues, a priority; all sent without asking. */
    id<MTLCommandQueue> queue = [t->dev newCommandQueue];
    queue.label = @"com.apple.CoreDisplay.root_queue";
    if ([(id)queue respondsToSelector:@selector(setCompletionQueue:)])
        [(id)queue setCompletionQueue:dispatch_queue_create("com.apple.CoreDisplay.metal_completion", DISPATCH_QUEUE_SERIAL)];
    if ([(id)queue respondsToSelector:@selector(setSubmissionQueue:)])
        [(id)queue setSubmissionQueue:dispatch_queue_create("com.apple.CoreDisplay.metal_submit", DISPATCH_QUEUE_SERIAL)];
    if ([(id)queue respondsToSelector:@selector(setGPUPriority:)])
        [(id)queue setGPUPriority:0];
    NEEDV(queue != nil, "coredisplay: a command queue as CoreDisplay makes it");

    /* The colour fill and the texture copy, on display surfaces as CoreDisplay holds them: IOSurfaces of 'BGRA' and
     * of the 10-bit 'l10r', a texture on each with usage read and render target. */
    static const struct { uint32_t fourcc; MTLPixelFormat format; const char *name; } kinds[] = {
        { 'BGRA', MTLPixelFormatBGRA8Unorm, "BGRA" }, { 'l10r', MTLPixelFormatBGR10A2Unorm, "l10r (10 bits)" },
    };
    for (unsigned k = 0; k < 2; k++) {
        IOSurfaceRef previous = cd_surface(kinds[k].fourcc, 96, 64), next = cd_surface(kinds[k].fourcc, 96, 64);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:kinds[k].format width:96 height:64 mipmapped:NO];
        NSError *pe = nil;

        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> pt = previous ? [t->dev newTextureWithDescriptor:td iosurface:previous plane:0] : nil;
        id<MTLTexture> nt = next ? [t->dev newTextureWithDescriptor:td iosurface:next plane:0] : nil;
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = vertex;
        d.fragmentFunction = fill;
        d.colorAttachments[0].pixelFormat = kinds[k].format;
        id<MTLRenderPipelineState> fill_pso = [t->dev newRenderPipelineStateWithDescriptor:d error:&pe];
        d.fragmentFunction = copy;
        id<MTLRenderPipelineState> copy_pso = [t->dev newRenderPipelineStateWithDescriptor:d error:&pe];
        if (!pt || !nt || !fill_pso || !copy_pso) {
            amt_check(0, "coredisplay: %s: textures on two display surfaces, and the ColorFill and TextureCopy pipelines (%s)", kinds[k].name,
                      pe ? pe.localizedDescription.UTF8String : "a texture is nil");
            if (previous)
                CFRelease(previous);
            if (next)
                CFRelease(next);
            continue;
        }
        /* positions at vertex buffer 0, texture coordinates at 1 (six float2 each), a 64-byte matrix at 2 */
        const float w = 96, h = 64;
        const float all[12] = { 0, 0, 0, h, w, 0, w, 0, 0, h, w, h }, part[12] = { 16, 8, 16, 40, 80, 8, 80, 8, 16, 40, 80, 40 };
        const float ortho[16] = { 2 / w, 0, 0, 0,   0, -2 / h, 0, 0,   0, 0, 1, 0,   -1, 1, 0, 1 };
        const float colour[4] = { 0.5f, 0.25f, 1.0f, 1.0f };    /* r, g, b, a */
        /* 1. SurfaceColorFill on the previous surface: a pass that loads nothing, the colour as 16 bytes at fragment
         * index 0, commitAndWaitUntilSubmitted */
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *p = amt_pass(pt, 0, 0, 0, 0);
        p.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:p];
        [enc setRenderPipelineState:fill_pso];
        [enc setVertexBytes:all length:sizeof(all) atIndex:0];
        [enc setVertexBytes:all length:sizeof(all) atIndex:1];
        [enc setVertexBytes:ortho length:64 atIndex:2];
        [enc setFragmentBytes:colour length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        if ([(id)cb respondsToSelector:@selector(commitAndWaitUntilSubmitted)])
            [(id)cb performSelector:@selector(commitAndWaitUntilSubmitted)];
        else
            [cb commit];
        [cb waitUntilCompleted];
        /* 2. AccessComplete: a rectangle of the previous surface copied into the next one, which is first filled black */
        cb = [queue commandBuffer];
        p = amt_pass(nt, 0, 0, 0, 1);
        enc = [cb renderCommandEncoderWithDescriptor:p];
        [enc setRenderPipelineState:copy_pso];
        [enc setVertexBytes:part length:sizeof(part) atIndex:0];
        [enc setVertexBytes:part length:sizeof(part) atIndex:1];
        [enc setVertexBytes:ortho length:64 atIndex:2];
        [enc setFragmentTexture:pt atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "coredisplay: %s: the fill and the copy complete", kinds[k].name);
        /* what the surfaces' own bytes hold: the colour all over the first, and in the rectangle of the second */
        uint32_t want = 0;
        if (kinds[k].fourcc == 'BGRA')
            want = 0xff000000u | 128u << 16 | 64u << 8 | 255u;                  /* b g r a in memory: 0xAARRGGBB */
        else
            want = 3u << 30 | 512u << 20 | 256u << 10 | 1023u;                  /* a2 r10 g10 b10 */
        size_t wrong_fill = 0, wrong_copy = 0, wrong_rest = 0;
        bool near_miss = false;
        for (int s = 0; s < 2; s++) {
            IOSurfaceRef surface = s ? next : previous;

            if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess)
                continue;
            const uint8_t *base = IOSurfaceGetBaseAddress(surface);
            const size_t row = IOSurfaceGetBytesPerRow(surface);
            for (unsigned y = 0; y < 64; y++)
                for (unsigned x = 0; x < 96; x++) {
                    uint32_t v;

                    memcpy(&v, base + y * row + 4 * x, 4);
                    /* (a half is 127.5 or 511.5: either neighbour is right) */
                    bool is = false;
                    if (kinds[k].fourcc == 'BGRA')
                        is = (v >> 24) == 255 && abs((int)((v >> 16) & 255) - 128) <= 1 && abs((int)((v >> 8) & 255) - 64) <= 1 && (v & 255) == 255;
                    else
                        is = (v >> 30) == 3 && abs((int)((v >> 20) & 1023) - 512) <= 1 && abs((int)((v >> 10) & 1023) - 256) <= 1 && (v & 1023) == 1023;
                    near_miss |= is && v != want;
                    const bool inside = x >= 16 && x < 80 && y >= 8 && y < 40;
                    if (!s)
                        wrong_fill += !is;
                    else if (inside)
                        wrong_copy += !is;
                    else
                        wrong_rest += kinds[k].fourcc == 'BGRA' ? v != 0xff000000u : v != 3u << 30;
                }
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
        }
        (void)near_miss;
        CHECK(!wrong_fill, "coredisplay: %s: ColorFill: every pixel of the surface's own memory is the colour (%zu are not)", kinds[k].name, wrong_fill);
        CHECK(!wrong_copy && !wrong_rest, "coredisplay: %s: TextureCopy: the rectangle of the next surface holds the previous surface's "
              "pixels, and the rest is the black it was cleared to (%zu and %zu are not)", kinds[k].name, wrong_copy, wrong_rest);
        /* 3. the generic GPUPass, drawn as the display pipe draws it when the specialised one is not there: the
         * feature mask as four bytes at fragment index 0, the source at texture 0, a sampler in pixels that clamps
         * to zero. With no feature asked for it is a copy. */
        if (generic && k == 1) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            const uint32_t mask = 0;

            sd.normalizedCoordinates = NO;
            sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToZero;
            sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
            id<MTLSamplerState> sampler = [t->dev newSamplerStateWithDescriptor:sd];
            cb = [queue commandBuffer];
            p = amt_pass(nt, 0, 0, 0, 1);
            enc = [cb renderCommandEncoderWithDescriptor:p];
            [enc setRenderPipelineState:generic];
            [enc setVertexBytes:all length:sizeof(all) atIndex:0];
            [enc setVertexBytes:all length:sizeof(all) atIndex:1];
            [enc setVertexBytes:ortho length:64 atIndex:2];
            [enc setFragmentBytes:&mask length:4 atIndex:0];
            [enc setFragmentTexture:pt atIndex:0];
            [enc setFragmentSamplerState:sampler atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            CHECK(sampler && cb.status == MTLCommandBufferStatusCompleted && !cb.error, "coredisplay: the generic GPUPass draws, with a sampler "
                  "in pixels that clamps to zero and the feature mask as bytes (status %lu%s%s)", (unsigned long)cb.status, cb.error ? ": " : "",
                  cb.error ? cb.error.localizedDescription.UTF8String : "");
        }
        CFRelease(previous);
        CFRelease(next);
    }

    /* The lookup table of the display pipe: a one-dimensional array of three, 32-bit floats, filled from one buffer of
     * three rows by three blits, each of which says the image is the whole buffer long. */
    {
        const NSUInteger w = MIN((NSUInteger)4096, MAX((NSUInteger)256, (NSUInteger)1024));
        MTLTextureDescriptor *d = [MTLTextureDescriptor new];
        d.textureType = MTLTextureType1DArray;
        d.pixelFormat = MTLPixelFormatR32Float;
        d.width = w;
        d.arrayLength = 3;
        d.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> lut = [t->dev newTextureWithDescriptor:d];
        id<MTLBuffer> rows = [t->dev newBufferWithLength:w * 12 options:0];
        NEEDV(lut && rows, "coredisplay: the lookup texture (a one-dimensional array of three, 32-bit floats) and its buffer");
        float *v = rows.contents;
        for (NSUInteger i = 0; i < 3 * w; i++)
            v[i] = (float)(i / w) + (float)(i % w) / (float)w;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        for (NSUInteger s = 0; s < 3; s++)
            [blit copyFromBuffer:rows sourceOffset:4 * w * s sourceBytesPerRow:4 * w sourceBytesPerImage:12 * w sourceSize:MTLSizeMake(w, 1, 1)
                       toTexture:lut destinationSlice:s destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "coredisplay: three blits fill the lookup texture's slices");
        /* each slice read back: it must hold its own row of the buffer */
        size_t wrong = 0;
        for (NSUInteger s = 0; s < 3; s++) {
            NSData *got = amt_read(t, lut, 0, s, 4, "coredisplay: a slice of the lookup texture");
            const float *g = got.bytes;

            for (NSUInteger i = 0; got && i < w; i++)
                wrong += g[i] != v[s * w + i];
            wrong += !got;
        }
        CHECK(!wrong, "coredisplay: each slice holds its row of the buffer, though every blit said its image is all three rows long (%zu "
              "values are not)", wrong);
    }
}

/* --- the case "mps" ----------------------------------------------------------------------------------------------- */

static void case_mps(struct amt *t)
{
    /* SkyLight asks this once, and encodes nothing of MPS's if the answer is no */
    const bool supported = MPSSupportsMTLDevice(t->dev);
    CHECK(supported, "mps: MPSSupportsMTLDevice says yes for the device");
    if (!supported)
        return;
    /* 1. The wallpaper's integral image: a picture of 8-bit RGBA, an eighth of the window, into a texture of 32-bit
     * floats that is only written, with a clip rectangle; then a blit into a buffer on the program's own pages. */
    const NSUInteger w = 320, h = 180;
    MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
    sd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    sd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> src = [t->dev newTextureWithDescriptor:sd];
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:w height:h mipmapped:NO];
    dd.usage = MTLTextureUsageShaderWrite;
    dd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dst = [t->dev newTextureWithDescriptor:dd];
    const size_t bytes = (w * h * 16 + 4095) & ~(size_t)4095;
    void *pages = NULL;
    NEEDV(src && dst && !posix_memalign(&pages, 4096, bytes), "mps: the two textures of the integral image, and pages of the program's own");
    memset(pages, 0, bytes);
    id<MTLBuffer> out = [t->dev newBufferWithBytesNoCopy:pages length:bytes options:0 deallocator:nil];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    /* the source: one colour (so that the integral is known: at x, y it is (x + 1)(y + 1) times the colour) */
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(src, 0.5, 0.25, 1.0, 1.0)];
    [enc endEncoding];
    MPSImageIntegral *integral = [[MPSImageIntegral alloc] initWithDevice:t->dev];
    integral.clipRect = (MTLRegion){ { 0, 0, 0 }, { w, h, 1 } };
    [integral encodeToCommandBuffer:cb sourceTexture:src destinationTexture:dst];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    if (out)
        [blit copyFromTexture:dst sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:out
            destinationOffset:0 destinationBytesPerRow:w * 16 destinationBytesPerImage:w * h * 16];
    [blit endEncoding];
    if (out && amt_commit_wait(cb, "mps: the integral image and its copy into the buffer")) {
        const float *f = pages;
        size_t wrong = 0;
        for (NSUInteger y = 0; y < h; y += 7)
            for (NSUInteger x = 0; x < w; x += 11) {
                const double n = (double)(x + 1) * (double)(y + 1);
                const float *q = f + 4 * (y * w + x);

                wrong += fabs(q[0] - n * (128 / 255.0)) > n * 0.004 + 0.01 || fabs(q[1] - n * (64 / 255.0)) > n * 0.004 + 0.01 ||
                         fabs(q[2] - n) > n * 0.004 + 0.01;
            }
        CHECK(!wrong, "mps: MPSImageIntegral of one colour, read from the program's own pages: at x, y it is (x + 1)(y + 1) times the colour "
              "(%zu of the sampled values are not; the last reads %.1f, %.1f, %.1f)", wrong, f[4 * (w * h - 1)], f[4 * (w * h - 1) + 1],
              f[4 * (w * h - 1) + 2]);
        amt_record("server.mps.integral", 'F', 2.0, pages, MIN(bytes, (size_t)w * 16 * 8));
    } else {
        amt_check(0, "mps: a buffer on the program's own pages, and the integral's command buffer");
    }
    out = nil;
    /* 2. Screen telemetry: a class of MPS that is not public; encoded only when something asks WindowServer for it. */
    Class telemetry = NSClassFromString(@"MPSImageScreenTelemetry");
    if (!telemetry || ![telemetry instancesRespondToSelector:@selector(encodeToCommandBuffer:sourceTexture:destinationBuffer:destinationOffset:)]) {
        amt_note("mps: this system has no MPSImageScreenTelemetry with the calls SkyLight makes: not tried");
    } else {
        const NSUInteger zx = 4, zy = 3;
        id kernel = [[telemetry alloc] initWithDevice:t->dev];
        id<MTLBuffer> zones = [t->dev newBufferWithLength:zx * zy * 16 + 16 options:0];
        MTLTextureDescriptor *fd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
        fd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> frame = [t->dev newTextureWithDescriptor:fd];

        if (kernel && zones && frame) {
            [kernel setZoneWidth:w / zx];
            [kernel setZoneHeight:h / zy];
            [kernel setNumberOfZonesInX:zx];
            [kernel setNumberOfZonesInY:zy];
            cb = [t->queue commandBuffer];
            enc = [cb renderCommandEncoderWithDescriptor:amt_pass(frame, 0.5, 0.25, 1.0, 1.0)];
            [enc endEncoding];
            [kernel encodeToCommandBuffer:cb sourceTexture:frame destinationBuffer:zones destinationOffset:0];
            [cb commit];
            [cb waitUntilCompleted];
            /* thirteen records of four floats: the whole frame (of a frame of one colour: that colour, and how many
             * pixels), then the zones, which of such a frame are all the same. What a zone's numbers mean was not
             * read; the two machines' records are compared. */
            const float *z = zones.contents;
            const bool colour = fabsf(z[0] - 128 / 255.0f) < 0.01f && fabsf(z[1] - 64 / 255.0f) < 0.01f && fabsf(z[2] - 1.0f) < 0.01f &&
                                z[3] == (float)(w * h);
            bool same = z[7] == (float)((w / zx) * (h / zy));
            for (NSUInteger i = 2; i <= zx * zy; i++)
                same &= !memcmp(z + 4, z + 4 * i, 16);
            CHECK(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "mps: MPSImageScreenTelemetry encodes and completes (status %lu%s%s)",
                  (unsigned long)cb.status, cb.error ? ": " : "", cb.error ? cb.error.localizedDescription.UTF8String : "");
            CHECK(colour && same, "mps: of a frame of one colour, the record of the whole frame holds that colour and the frame's pixel count, "
                  "and the twelve zones' records are all the same, each with a zone's pixel count (the frame: %.4f %.4f %.4f %.1f; a zone: %.4f "
                  "%.4f %.4f %.1f)", z[0], z[1], z[2], z[3], z[4], z[5], z[6], z[7]);
            amt_record("server.mps.telemetry", 'F', 0.02, zones.contents, (zx * zy + 1) * 16);
        } else {
            amt_check(0, "mps: an MPSImageScreenTelemetry, its buffer and a frame");
        }
    }
    free(pages);
}

/* --- for the part ------------------------------------------------------------------------------------------------- */

void amt_server_skylight(struct amt *t);

void amt_server_skylight(struct amt *t)
{
    if (amt_want("server.skylight")) {
        @autoreleasepool {
            case_skylight(t);
        }
    }
    if (amt_want("server.blur")) {
        @autoreleasepool {
            case_blur(t);
        }
    }
    if (amt_want("server.coredisplay")) {
        @autoreleasepool {
            case_coredisplay(t);
        }
    }
    if (amt_want("server.mps")) {
        @autoreleasepool {
            case_mps(t);
        }
    }
}
