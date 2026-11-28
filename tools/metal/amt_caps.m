/* SPDX-License-Identifier: MIT */
/*
 * Part "caps" of tools/arcxe-metal (amt.h): what the device says of itself, against what it does.
 *
 * Metal has no test of its own for a claim: a program asks (supportsFamily:, supportsTextureSampleCount:, the
 * feature properties, the limits of a GPU family) and believes the answer. So each test here takes one thing the
 * device says, or one limit every Metal device has in Apple's tables (Metal Feature Set Tables, 23 October 2026:
 * the Apple2 column, the smallest there is), and uses it to the full: a function with 16 samplers, one with 31
 * textures, a vertex function with 31 attributes, the largest threadgroup the device names, every sample count
 * it announces. What the device says is printed, so that a run records it.
 */
#import "amt.h"

#define W 16
#define H 16

static NSData *draw_quad(struct amt *t, id<MTLRenderPipelineState> state, void (^bind)(id<MTLRenderCommandEncoder> enc), const char *what)
{
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLCommandBuffer> cb = target ? [t->queue commandBuffer] : nil;
    id<MTLRenderCommandEncoder> enc = cb ? [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 0)] : nil;

    if (!enc) {
        amt_check(0, "%s: a target and a render encoder", what);
        return nil;
    }
    [enc setRenderPipelineState:state];
    bind(enc);
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (!amt_commit_wait(cb, what))
        return nil;
    return amt_read(t, target, 0, 0, 4, what);
}

/* One triangle that covers the whole target, from the vertex number alone. */
static NSString *const g_full_vertex =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct FOut { float4 pos [[position]]; };\n"
     "vertex FOut full_v(uint vid [[vertex_id]])\n"
     "{\n"
     "    FOut o;\n"
     "    o.pos = float4(vid == 1 ? 3.0 : -1.0, vid == 2 ? -3.0 : 1.0, 0.0, 1.0);\n"
     "    return o;\n"
     "}\n";

static bool all_pixels(NSData *got, const uint8_t want[4], int tol, int *worst)
{
    const uint8_t *p = got.bytes;
    bool ok = got.length == W * H * 4;

    *worst = 0;
    for (int i = 0; ok && i < W * H * 4; i++) {
        const int d = abs(p[i] - want[i % 4]);

        if (d > *worst)
            *worst = d;
    }
    return ok && *worst <= tol;
}

/* --- what it says ---------------------------------------------------------------------------------------------- */

static bool caps_says(struct amt *t)
{
    id<MTLDevice> d = t->dev;
    static const struct { MTLGPUFamily f; const char *name; } fam[] = {
        { MTLGPUFamilyCommon1, "Common1" }, { MTLGPUFamilyCommon2, "Common2" }, { MTLGPUFamilyCommon3, "Common3" },
        { MTLGPUFamilyMac2, "Mac2" },       { MTLGPUFamilyMetal3, "Metal3" },   { MTLGPUFamilyApple1, "Apple1" },
        { MTLGPUFamilyApple7, "Apple7" },
    };
    char line[256] = "";
    const MTLSize tg = d.maxThreadsPerThreadgroup;

    for (unsigned int i = 0; i < sizeof(fam) / sizeof(fam[0]); i++)
        snprintf(line + strlen(line), sizeof(line) - strlen(line), " %s %s", fam[i].name, [d supportsFamily:fam[i].f] ? "yes" : "no");
    printf("       caps: %s says: families:%s\n", d.name.UTF8String, line);
    printf("       caps: sample counts:%s%s%s%s%s; depth24+stencil8 %d, BC %d, 32-bit float filtering %d, 32-bit MSAA %d\n",
           [d supportsTextureSampleCount:1] ? " 1" : "", [d supportsTextureSampleCount:2] ? " 2" : "",
           [d supportsTextureSampleCount:4] ? " 4" : "", [d supportsTextureSampleCount:8] ? " 8" : "",
           [d supportsTextureSampleCount:16] ? " 16" : "", d.isDepth24Stencil8PixelFormatSupported, d.supportsBCTextureCompression,
           d.supports32BitFloatFiltering, d.supports32BitMSAA);
    printf("       caps: read-write textures tier %lu, argument buffers tier %lu, threads per threadgroup %lu x %lu x %lu, largest buffer %lu MiB\n",
           /* (MTLArgumentBuffersTier1 is 0 and Tier2 is 1: the tier's own number is printed) */
           (unsigned long)d.readWriteTextureSupport, (unsigned long)d.argumentBuffersSupport + 1, (unsigned long)tg.width,
           (unsigned long)tg.height, (unsigned long)tg.depth, (unsigned long)(d.maxBufferLength >> 20));
    printf("       caps: ray tracing %d, function pointers %d, dynamic libraries %d, query texture LOD %d, barycentric coordinates %d, "
           "pull-model interpolation %d, programmable sample positions %d, raster order groups %d\n", d.supportsRaytracing,
           d.supportsFunctionPointers, d.supportsDynamicLibraries, d.supportsQueryTextureLOD, d.supportsShaderBarycentricCoordinates,
           d.supportsPullModelInterpolation, d.areProgrammableSamplePositionsSupported, d.areRasterOrderGroupsSupported);
    CHECK([d supportsTextureSampleCount:1], "caps.says: textures of one sample");
    CHECK(tg.width >= 1 && tg.height >= 1 && tg.depth >= 1, "caps.says: a threadgroup of at least one thread each way");
    CHECK(d.maxBufferLength >= (64u << 20), "caps.says: buffers of 64 MiB at least (%lu MiB)", (unsigned long)(d.maxBufferLength >> 20));
    /* a family implies those below it */
    CHECK(![d supportsFamily:MTLGPUFamilyCommon2] || [d supportsFamily:MTLGPUFamilyCommon1], "caps.says: Common2 only with Common1");
    CHECK(![d supportsFamily:MTLGPUFamilyCommon3] || [d supportsFamily:MTLGPUFamilyCommon2], "caps.says: Common3 only with Common2");
    /* what Apple's tables give the lowest family and Metal has a property for: programmable sample positions
     * (the edition of 2020-10-21 has the row for Common1; the edition of October 2026 gives it every device) */
    CHECK(![d supportsFamily:MTLGPUFamilyCommon1] || d.areProgrammableSamplePositionsSupported,
          "caps.says: a device of Common1 has programmable sample positions");
    return true;
}

/* --- every sample count it announces --------------------------------------------------------------------------- */

static NSString *const g_flat_fragment =
    @"fragment float4 flat_f(FOut in [[stage_in]], constant float4 &color [[buffer(0)]]) { return color; }\n";

/* A texture of every announced sample count is made, drawn into and resolved; one that is not announced is not asked for. */
static bool caps_samples(struct amt *t)
{
    static const float color[4] = { 0.2f, 0.4f, 0.6f, 1.0f };
    static const uint8_t want[4] = { 51, 102, 153, 255 };
    id<MTLLibrary> lib = amt_library(t, [g_full_vertex stringByAppendingString:g_flat_fragment], "caps.samples");

    if (!lib)
        return false;
    for (NSUInteger n = 2; n <= 16; n *= 2) {
        if (![t->dev supportsTextureSampleCount:n]) {
            amt_note("caps.samples: %lu samples are not announced", (unsigned long)n);
            continue;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];
        td.textureType = MTLTextureType2DMultisample;
        td.sampleCount = n;
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ms = [t->dev newTextureWithDescriptor:td];
        id<MTLTexture> resolved = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        NSError *error = nil;

        pd.vertexFunction = [lib newFunctionWithName:@"full_v"];
        pd.fragmentFunction = [lib newFunctionWithName:@"flat_f"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = n;
        id<MTLRenderPipelineState> state = pd.vertexFunction && pd.fragmentFunction ? [t->dev newRenderPipelineStateWithDescriptor:pd error:&error] : nil;
        CHECK(ms && resolved && state, "caps.samples: %lu samples are announced: a texture and a pipeline state of %lu samples%s%s",
              (unsigned long)n, (unsigned long)n, error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
        if (!ms || !resolved || !state)
            continue;
        MTLRenderPassDescriptor *pass = amt_pass(ms, 0, 0, 0, 0);
        pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        pass.colorAttachments[0].resolveTexture = resolved;
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        CHECK(enc != nil, "caps.samples: a render encoder for %lu samples", (unsigned long)n);
        if (!enc)
            continue;
        [enc setRenderPipelineState:state];
        [enc setFragmentBytes:color length:sizeof(color) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "caps.samples"))
            continue;
        NSData *got = amt_read(t, resolved, 0, 0, 4, "caps.samples");
        int worst = 0;
        CHECK(got && all_pixels(got, want, 0, &worst), "caps.samples: %lu samples drawn and resolved: every pixel is the colour drawn (worst difference %d)",
              (unsigned long)n, worst);
    }
    return true;
}

/* --- a stage's argument tables, full --------------------------------------------------------------------------- */

/*
 * 16 samplers in one fragment function: Metal's whole sampler table. Each samples a 2 x 2 texture at a coordinate
 * of 1.25, where a sampler that repeats reads the first column and one that clamps reads the last; samplers with
 * even numbers repeat. The texture's two columns hold (1, 0) and (0, 1) in red and green, so the sum of the 16
 * samples is 8 of each exactly: a sampler that is missing, or bound in another's place, shows.
 */
static bool caps_samplers16(struct amt *t)
{
    static const uint8_t texels[16] = { 255, 0, 0, 255, 0, 255, 0, 255, 255, 0, 0, 255, 0, 255, 0, 255 };
    static const uint8_t want[4] = { 128, 128, 0, 255 };
    NSMutableString *src = [NSMutableString stringWithString:g_full_vertex];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:NO];
    id<MTLSamplerState> s[16];
    NSMutableArray *keep = [NSMutableArray new];

    [src appendString:@"fragment float4 smp_f(FOut in [[stage_in]], texture2d<float> tex [[texture(0)]]"];
    for (int i = 0; i < 16; i++)
        [src appendFormat:@",\n    sampler s%d [[sampler(%d)]]", i, i];
    [src appendString:@")\n{\n    float4 sum = float4(0.0);\n"];
    for (int i = 0; i < 16; i++)
        [src appendFormat:@"    sum += tex.sample(s%d, float2(1.25, 0.25));\n", i];
    [src appendString:@"    return float4(sum.rg / 16.0, 0.0, 1.0);\n}\n"];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td];
    id<MTLLibrary> lib = amt_library(t, src, "caps.samplers16");
    id<MTLRenderPipelineState> state = amt_pipeline(t, lib, @"full_v", @"smp_f", MTLPixelFormatRGBA8Unorm, nil, "caps.samplers16");
    NEED(tex && state, "caps.samplers16: a texture and a pipeline state of a fragment function with 16 samplers");
    [tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texels bytesPerRow:8];
    for (int i = 0; i < 16; i++) {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];

        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.sAddressMode = (i & 1) ? MTLSamplerAddressModeClampToEdge : MTLSamplerAddressModeRepeat;
        sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
        sd.lodMaxClamp = (float)i;          /* (sixteen different sampler states, not one sixteen times) */
        s[i] = [t->dev newSamplerStateWithDescriptor:sd];
        NEED(s[i], "caps.samplers16: sampler state %d", i);
        [keep addObject:s[i]];
    }
    NSData *got = draw_quad(t, state, ^(id<MTLRenderCommandEncoder> enc) {
        [enc setFragmentTexture:tex atIndex:0];
        for (int i = 0; i < 16; i++)
            [enc setFragmentSamplerState:keep[(NSUInteger)i] atIndex:(NSUInteger)i];
    }, "caps.samplers16");
    int worst = 0;
    CHECK(got && all_pixels(got, want, 0, &worst), "caps.samplers16: 16 samplers in one function, 8 that repeat and 8 that clamp: red and green are 128 "
          "each (worst difference %d; pixel 0 reads %u,%u,%u,%u)", worst, got ? ((const uint8_t *)got.bytes)[0] : 0,
          got ? ((const uint8_t *)got.bytes)[1] : 0, got ? ((const uint8_t *)got.bytes)[2] : 0, got ? ((const uint8_t *)got.bytes)[3] : 0);
    if (got)
        amt_record("caps.samplers16", 'B', 0, got.bytes, got.length);
    return true;
}

/*
 * 31 textures in one fragment function (the texture table of Apple's smallest GPU family; newer ones have more).
 * Texture n is one texel whose red is n + 1 in 255ths for even n and whose green is n + 1 for odd n; the function
 * adds them all up: red 256/255 clamps... so the sums are kept below one: red = sum of the even n + 1 = 256 would
 * be too much, hence each value is halved in the shader: red 128, green 120.
 */
static bool caps_textures31(struct amt *t)
{
    static const uint8_t want[4] = { 128, 120, 0, 255 };
    NSMutableString *src = [NSMutableString stringWithString:g_full_vertex];
    NSMutableArray *textures = [NSMutableArray new];

    [src appendString:@"fragment float4 tex_f(FOut in [[stage_in]]"];
    for (int i = 0; i < 31; i++)
        [src appendFormat:@",\n    texture2d<float> t%d [[texture(%d)]]", i, i];
    [src appendString:@")\n{\n    float4 sum = float4(0.0);\n"];
    for (int i = 0; i < 31; i++)
        [src appendFormat:@"    sum += t%d.read(uint2(0, 0));\n", i];
    [src appendString:@"    return float4(sum.rg * 0.5, 0.0, 1.0);\n}\n"];
    id<MTLLibrary> lib = amt_library(t, src, "caps.textures31");
    id<MTLRenderPipelineState> state = amt_pipeline(t, lib, @"full_v", @"tex_f", MTLPixelFormatRGBA8Unorm, nil, "caps.textures31");
    NEED(state, "caps.textures31: a pipeline state of a fragment function with 31 textures");
    for (int i = 0; i < 31; i++) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
        const uint8_t texel[4] = { (uint8_t)((i & 1) ? 0 : i + 1), (uint8_t)((i & 1) ? i + 1 : 0), 0, 255 };

        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeManaged;
        id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td];
        NEED(tex, "caps.textures31: texture %d", i);
        [tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:texel bytesPerRow:4];
        [textures addObject:tex];
    }
    NSData *got = draw_quad(t, state, ^(id<MTLRenderCommandEncoder> enc) {
        for (int i = 0; i < 31; i++)
            [enc setFragmentTexture:textures[(NSUInteger)i] atIndex:(NSUInteger)i];
    }, "caps.textures31");
    int worst = 0;
    /* (a sum of 16 values of 255ths, halved: exact but for the last rounding) */
    CHECK(got && all_pixels(got, want, 1, &worst), "caps.textures31: 31 textures in one function, each read: red is 128 and green 120, within 1 "
          "(worst difference %d; pixel 0 reads %u,%u,%u,%u)", worst, got ? ((const uint8_t *)got.bytes)[0] : 0,
          got ? ((const uint8_t *)got.bytes)[1] : 0, got ? ((const uint8_t *)got.bytes)[2] : 0, got ? ((const uint8_t *)got.bytes)[3] : 0);
    if (got)
        amt_record("caps.textures31", 'U', 1, got.bytes, got.length);
    return true;
}

/*
 * 31 vertex attributes in one vertex descriptor, Metal's whole number: attribute 0 is the position, the other 30
 * are one float each, from a second buffer; the colour is built from their sum, which is 30 times 1/60 = 0.5 only
 * if every one of them arrives.
 */
static bool caps_attributes31(struct amt *t)
{
    static const uint8_t want[4] = { 128, 0, 0, 255 };
    static const float pos[6] = { -1, 1, 3, 1, -1, -3 };
    NSMutableString *src = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\nstruct AIn {\n    float2 pos [[attribute(0)]];\n"];
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    float values[3][30];

    for (int i = 1; i < 31; i++)
        [src appendFormat:@"    float a%d [[attribute(%d)]];\n", i, i];
    [src appendString:@"};\nstruct AOut { float4 pos [[position]]; float sum; };\nvertex AOut attr_v(AIn in [[stage_in]])\n{\n    AOut o;\n"
                       "    o.pos = float4(in.pos, 0.0, 1.0);\n    o.sum = 0.0"];
    for (int i = 1; i < 31; i++)
        [src appendFormat:@" + in.a%d", i];
    [src appendString:@";\n    return o;\n}\nfragment float4 attr_f(AOut in [[stage_in]]) { return float4(in.sum, 0.0, 0.0, 1.0); }\n"];
    vd.attributes[0].format = MTLVertexFormatFloat2;
    vd.attributes[0].bufferIndex = 0;
    vd.layouts[0].stride = 8;
    for (int i = 1; i < 31; i++) {
        vd.attributes[i].format = MTLVertexFormatFloat;
        vd.attributes[i].offset = 4 * (i - 1);
        vd.attributes[i].bufferIndex = 1;
    }
    vd.layouts[1].stride = 120;
    for (int v = 0; v < 3; v++)
        for (int i = 0; i < 30; i++)
            values[v][i] = 1.0f / 60.0f;
    id<MTLLibrary> lib = amt_library(t, src, "caps.attributes31");
    id<MTLRenderPipelineState> state = amt_pipeline(t, lib, @"attr_v", @"attr_f", MTLPixelFormatRGBA8Unorm, vd, "caps.attributes31");
    id<MTLBuffer> pbuf = [t->dev newBufferWithBytes:pos length:sizeof(pos) options:MTLResourceStorageModeShared];
    id<MTLBuffer> vbuf = [t->dev newBufferWithBytes:values length:sizeof(values) options:MTLResourceStorageModeShared];
    NEED(state && pbuf && vbuf, "caps.attributes31: a pipeline state of a vertex function with 31 attributes, and two buffers");
    NSData *got = draw_quad(t, state, ^(id<MTLRenderCommandEncoder> enc) {
        [enc setVertexBuffer:pbuf offset:0 atIndex:0];
        [enc setVertexBuffer:vbuf offset:0 atIndex:1];
    }, "caps.attributes31");
    int worst = 0;
    /* (30 times a sixtieth is a half but for the rounding of the sum and of the interpolation: within 1) */
    CHECK(got && all_pixels(got, want, 1, &worst), "caps.attributes31: 31 vertex attributes, 30 of them added up: red is 128, within 1 "
          "(worst difference %d; pixel 0 reads %u)", worst, got ? ((const uint8_t *)got.bytes)[0] : 0);
    if (got)
        amt_record("caps.attributes31", 'U', 1, got.bytes, got.length);
    return true;
}

/* --- the largest threadgroup it names -------------------------------------------------------------------------- */

/*
 * A dispatch of four threadgroups of as many threads as the pipeline state says a threadgroup may have, laid out
 * as its thread execution width times the rest: every thread writes its own number.
 */
static bool caps_threadgroup(struct amt *t)
{
    static NSString *const src =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct P { uint width; };\n"
         "kernel void big(device uint *out [[buffer(0)]], constant P &p [[buffer(1)]], uint2 gid [[thread_position_in_grid]])\n"
         "{\n"
         "    out[gid.y * p.width + gid.x] = gid.y * p.width + gid.x + 1u;\n"
         "}\n";
    id<MTLLibrary> lib = amt_library(t, src, "caps.threadgroup");
    id<MTLComputePipelineState> state = amt_compute_pipeline(t, lib, @"big", "caps.threadgroup");

    NEED(state, "caps.threadgroup: a compute pipeline state");
    const NSUInteger w = state.threadExecutionWidth, total = state.maxTotalThreadsPerThreadgroup;
    const MTLSize most = t->dev.maxThreadsPerThreadgroup;
    NEED(w >= 1 && total >= w, "caps.threadgroup: an execution width of %lu and at most %lu threads in a group", (unsigned long)w, (unsigned long)total);
    const NSUInteger h = total / w;
    CHECK(w <= most.width && h <= most.height, "caps.threadgroup: a group of %lu x %lu threads is within what the device says (%lu x %lu x %lu)",
          (unsigned long)w, (unsigned long)h, (unsigned long)most.width, (unsigned long)most.height, (unsigned long)most.depth);
    const uint32_t width = (uint32_t)(2 * w), height = (uint32_t)(2 * h);
    id<MTLBuffer> out = [t->dev newBufferWithLength:(NSUInteger)width * height * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = out ? [cb computeCommandEncoder] : nil;
    NEED(enc, "caps.threadgroup: a buffer and a compute encoder");
    [enc setComputePipelineState:state];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc setBytes:&width length:sizeof(width) atIndex:1];
    [enc dispatchThreadgroups:MTLSizeMake(2, 2, 1) threadsPerThreadgroup:MTLSizeMake(w, h, 1)];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "caps.threadgroup"))
        return false;
    uint32_t wrong = 0;
    for (uint32_t i = 0; i < width * height; i++)
        wrong += ((const uint32_t *)out.contents)[i] != i + 1;
    CHECK(!wrong, "caps.threadgroup: four threadgroups of %lu x %lu threads, the most the pipeline state allows: every one of %u threads wrote "
          "its number (%u wrong)", (unsigned long)w, (unsigned long)h, width * height, wrong);
    return true;
}

/* --- a large buffer -------------------------------------------------------------------------------------------- */

/* 64 MiB, which every device says it has: made, filled by the card, and read at both ends and in the middle. */
static bool caps_buffer(struct amt *t)
{
    const NSUInteger bytes = 64u << 20;
    id<MTLBuffer> b = [t->dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = b ? [t->queue commandBuffer] : nil;
    id<MTLBlitCommandEncoder> blit = cb ? [cb blitCommandEncoder] : nil;

    NEED(blit, "caps.buffer: a buffer of 64 MiB and a blit encoder");
    const uint8_t *p = b.contents;
    CHECK(p[0] == 0 && p[bytes / 2] == 0 && p[bytes - 1] == 0, "caps.buffer: it reads as zeroes at both ends and in the middle");
    [blit fillBuffer:b range:NSMakeRange(4096, bytes - 8192) value:0xa7];
    [blit endEncoding];
    if (!amt_commit_wait(cb, "caps.buffer"))
        return false;
    CHECK(p[0] == 0 && p[4095] == 0 && p[4096] == 0xa7 && p[bytes / 2] == 0xa7 && p[bytes - 4097] == 0xa7 && p[bytes - 4096] == 0 && p[bytes - 1] == 0,
          "caps.buffer: filled by the card from 4096 to 4096 before its end, and nowhere else");
    return true;
}

bool amt_part_caps(struct amt *t)
{
    if (amt_want("caps.says"))
        caps_says(t);
    if (amt_want("caps.samples"))
        caps_samples(t);
    if (amt_want("caps.samplers16"))
        caps_samplers16(t);
    if (amt_want("caps.textures31"))
        caps_textures31(t);
    if (amt_want("caps.attributes31"))
        caps_attributes31(t);
    if (amt_want("caps.threadgroup"))
        caps_threadgroup(t);
    if (amt_want("caps.buffer"))
        caps_buffer(t);
    return true;
}
