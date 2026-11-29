/* SPDX-License-Identifier: MIT */
/*
 * The part "family" of tools/arcxe-metal: what the GPU families above Common1 add (Common2, Common3, Mac2), each
 * row a test of its own. The driver says yes to those families since a browser's GPU process asks Mac2 before it
 * does anything else (metal/driver/AXMDevice.m, supportsFamily:), so what the families name has to be shown the
 * way Common1's rows were: the same program on the card and on a device of Apple's (arcxe-metal --ref).
 *
 *   family.viewports        several viewports and scissors in one pass, chosen by the vertex function
 *   family.lod_clamp_bind   the two LOD clamps given with the call that binds a sampler
 *   family.layered          a pass that draws into the slices of an array, the faces of a cube and the planes of
 *                           a 3D texture at once, the vertex function choosing the layer
 *   family.stencil_feedback a fragment function that gives the stencil reference of its own fragment
 *   family.raster_order     a fragment function that reads and writes a texture inside a raster order group
 *                           (and the same with a barrier before and after the write, as ANGLE writes WebGL's
 *                           pixel local storage; found by WebGL 2's conformance tests in a browser)
 *   family.icb              indirect command buffers filled by the processor: draws and dispatches that an
 *                           encoder executes by range, with a pipeline state and buffers of each entry's own
 *   family.int_attributes   bytes and shorts in a vertex buffer that the function reads as floats (not a family's
 *                           row: every device converts them; found by WebGL's conformance tests in a browser)
 *   family.sampler_index    a member of an array of samplers picked when the function runs (likewise found there)
 *   family.tessellation     NOT THERE: the one row of the families that is missing. On the card the test says
 *                           so and checks that such a pipeline is refused with that reason (and not handed to the
 *                           card's compiler as a vertex stage); on a device of Apple's it is passed over
 *
 * What the families name and is not here yet says so itself when it is asked for, and is listed in
 * docs/HOW-IT-WORKS.md, section 8, "What the device says of itself".
 */
#import "amt.h"

static const uint8_t k_colors[6][4] = { { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 },
                                        { 255, 255, 0, 255 }, { 255, 0, 255, 255 }, { 0, 255, 255, 255 } };

/* The functions every case here draws with: a quad per instance, coloured by the instance, sent where the case says. */
static NSString *const k_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "constant float4 colors[6] = { float4(1, 0, 0, 1), float4(0, 1, 0, 1), float4(0, 0, 1, 1),\n"
     "                              float4(1, 1, 0, 1), float4(1, 0, 1, 1), float4(0, 1, 1, 1) };\n"
     "static float4 corner(uint vid) { return float4((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0, 0.0, 1.0); }\n"
     "struct ToViewport { float4 pos [[position]]; uint vp [[viewport_array_index]]; float4 color; };\n"
     "vertex ToViewport vs_viewport(uint vid [[vertex_id]], uint iid [[instance_id]])\n"
     "{\n"
     "    ToViewport o;\n"
     "    o.pos = corner(vid);\n"
     "    o.vp = iid;\n"
     "    o.color = colors[iid % 6];\n"
     "    return o;\n"
     "}\n"
     "fragment float4 fs_viewport(ToViewport in [[stage_in]]) { return in.color; }\n"
     "struct ToLayer { float4 pos [[position]]; uint layer [[render_target_array_index]]; float4 color; };\n"
     "vertex ToLayer vs_layer(uint vid [[vertex_id]], uint iid [[instance_id]])\n"
     "{\n"
     "    ToLayer o;\n"
     "    o.pos = corner(vid);\n"
     "    o.layer = iid;\n"
     "    o.color = colors[iid % 6];\n"
     "    return o;\n"
     "}\n"
     "fragment float4 fs_layer(ToLayer in [[stage_in]]) { return in.color; }\n"
     "struct Plain { float4 pos [[position]]; float2 uv; };\n"
     "vertex Plain vs_plain(uint vid [[vertex_id]])\n"
     "{\n"
     "    Plain o;\n"
     "    o.pos = corner(vid);\n"
     "    o.uv = o.pos.xy * 0.5 + 0.5;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 fs_sample(Plain in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]])\n"
     "{\n"
     "    return tex.sample(s, in.uv);\n"
     "}\n"
     "fragment float4 fs_sample_level(Plain in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler s [[sampler(0)]])\n"
     "{\n"
     "    return tex.sample(s, in.uv, level(0.0));\n"
     "}\n"
     "struct Stenciled { float4 color [[color(0)]]; uint ref [[stencil]]; };\n"
     "fragment Stenciled fs_stencil(Plain in [[stage_in]])\n"
     "{\n"
     "    Stenciled o;\n"
     "    o.color = float4(0, 0, 0, 1);\n"
     "    o.ref = in.pos.x < 8.0 ? 5 : uint(in.pos.y) + 16;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 fs_green(Plain in [[stage_in]]) { return float4(0, 1, 0, 1); }\n"
     "struct Stacked { float4 pos [[position]]; };\n"
     "vertex Stacked vs_stacked(uint vid [[vertex_id]])\n"
     "{\n"
     "    Stacked o;\n"
     "    o.pos = corner(vid % 4);\n"       /* (every four vertices one more quad over the whole target) */
     "    return o;\n"
     "}\n"
     "fragment void fs_count(Stacked in [[stage_in]],\n"
     "                       texture2d<uint, access::read_write> counts [[texture(0), raster_order_group(0)]])\n"
     "{\n"
     "    const uint2 at = uint2(in.pos.xy);\n"
     "    const uint n = counts.read(at).x;\n"
     "    counts.write(uint4(n * 3 + 1, 0, 0, 0), at);\n"
     "}\n"
     /* (the same with a barrier before and after the write, as ANGLE writes WebGL's pixel local storage: in a
      * fragment function a statement about memory, which the translator makes a memory barrier of) */
     "fragment void fs_count_barrier(Stacked in [[stage_in]],\n"
     "                               texture2d<uint, access::read_write> counts [[texture(0), raster_order_group(0)]])\n"
     "{\n"
     "    const uint2 at = uint2(in.pos.xy);\n"
     "    const uint n = counts.read(at).x;\n"
     "    simdgroup_barrier(mem_flags::mem_texture);\n"
     "    counts.write(uint4(n * 3 + 1, 0, 0, 0), at);\n"
     "    simdgroup_barrier(mem_flags::mem_texture);\n"
     "}\n"
     "struct Quad { float4 rect; float4 color; };\n"
     "struct QuadOut { float4 pos [[position]]; float4 color; };\n"
     "vertex QuadOut vs_quad(uint vid [[vertex_id]], const device Quad &q [[buffer(0)]])\n"
     "{\n"
     "    QuadOut o;\n"
     "    o.pos = float4((vid & 1) ? q.rect.z : q.rect.x, (vid & 2) ? q.rect.w : q.rect.y, 0.0, 1.0);\n"
     "    o.color = q.color;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 fs_quad(QuadOut in [[stage_in]], constant float4 &tint [[buffer(0)]]) { return in.color * tint; }\n"
     "kernel void k_fill(device uint *out [[buffer(0)]], constant uint &first [[buffer(1)]], uint gid [[thread_position_in_grid]])\n"
     "{\n"
     "    out[gid] = first + gid * 3;\n"
     "}\n"
     "struct IntIn { float4 a [[attribute(0)]]; float4 b [[attribute(1)]]; float2 c [[attribute(2)]]; float2 d [[attribute(3)]]; };\n"
     "struct IntOut { float4 pos [[position]]; float4 color; };\n"
     "vertex IntOut vs_ints(IntIn in [[stage_in]], uint vid [[vertex_id]], uint iid [[instance_id]])\n"
     "{\n"
     "    IntOut o;\n"
     "    o.pos = corner(vid);\n"
     /* (each instance shows one attribute: what the function was given, as a colour that is exact in eight bits) */
     "    float4 v = iid == 0 ? in.a : iid == 1 ? in.b + float4(128.0) : iid == 2 ? float4(in.c / 257.0, 0.0, 255.0) : float4(in.d + float2(128.0), 0.0, 255.0);\n"
     "    o.color = v / 255.0;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 fs_ints(IntOut in [[stage_in]]) { return in.color; }\n"
     "fragment float4 fs_pick(Plain in [[stage_in]], array<texture2d<float>, 2> texs [[texture(0)]],\n"
     "                        array<sampler, 2> samps [[sampler(0)]], constant uint &pick [[buffer(0)]])\n"
     "{\n"
     "    float4 c = float4(0.0);\n"
     "    for (uint i = 0; i < 2; i++) {\n"
     "        if (c.a > 1.5)\n"                    /* (never: it keeps the compiler from unrolling the loop) */
     "            break;\n"
     "        const uint m = (i + pick) & 1;\n"
     "        c += texs[m].sample(samps[m], float2(0.75, 0.25)) * (i == 0 ? 1.0 : 0.0);\n"
     "    }\n"
     "    return c;\n"
     "}\n"
     "struct PatchPoint { float4 position [[attribute(0)]]; };\n"
     "struct PatchIn { patch_control_point<PatchPoint> points; };\n"
     "[[patch(quad, 4)]]\n"
     "vertex Plain vs_patch(PatchIn in [[stage_in]], float2 uv [[position_in_patch]])\n"
     "{\n"
     "    Plain o;\n"
     "    o.pos = mix(mix(in.points[0].position, in.points[1].position, uv.x), mix(in.points[3].position, in.points[2].position, uv.x), uv.y);\n"
     "    o.uv = uv;\n"
     "    return o;\n"
     "}\n"
     "kernel void k_sample(texture2d<float> tex [[texture(0)]], texture2d<float, access::write> out [[texture(1)]],\n"
     "                     sampler s [[sampler(0)]], uint2 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    out.write(tex.sample(s, float2(0.5, 0.5), level(0.0)), gid);\n"
     "}\n";

static id<MTLRenderPipelineState> family_pipeline(struct amt *t, id<MTLLibrary> lib, NSString *vs, NSString *fs, bool layered, const char *what)
{
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    NSError *error = nil;

    d.vertexFunction = [lib newFunctionWithName:vs];
    d.fragmentFunction = [lib newFunctionWithName:fs];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (layered)
        d.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;   /* (Metal wants it said for a layered pass) */
    id<MTLRenderPipelineState> p = d.vertexFunction && d.fragmentFunction ? [t->dev newRenderPipelineStateWithDescriptor:d error:&error] : nil;
    amt_check(p != nil, "%s: a render pipeline state of %s and %s%s%s", what, vs.UTF8String, fs.UTF8String, error ? ": " : "",
              error ? error.localizedDescription.UTF8String : "");
    return p;
}

/* How many pixels of a w x h RGBA8 picture are not what `want` says they are (want: the colour of pixel x, y). */
static size_t family_wrong(NSData *got, uint32_t w, uint32_t h, const uint8_t *(^want)(uint32_t x, uint32_t y))
{
    const uint8_t *p = got.bytes;
    size_t wrong = 0;

    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            wrong += memcmp(p + 4 * ((size_t)y * w + x), want(x, y), 4) != 0;
    return wrong;
}

/* --- several viewports and scissors ------------------------------------------------------------------------------ */

/*
 * A 32 x 32 target and four viewports, its quarters. Four instances of a quad that fills its viewport, each sent to
 * the viewport of its number: every quarter has its instance's colour, exactly. Then the same with a scissor for
 * each viewport, the middle 8 x 8 of it: only those pixels are drawn, the rest keeps the clear colour. And with one
 * viewport after several: the pass is back to one.
 */
static bool family_viewports(struct amt *t)
{
    enum { W = 32, H = 32 };
    static const uint8_t clear[4] = { 0, 0, 0, 255 };

    if (!amt_announced(t, [t->dev supportsFamily:MTLGPUFamilyCommon3], "several viewports (GPU family Common3)"))
        return true;
    id<MTLLibrary> lib = amt_library(t, k_source, "viewports");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pipeline = family_pipeline(t, lib, @"vs_viewport", @"fs_viewport", false, "viewports");
    if (!pipeline)
        return false;
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget);
    NEED(target, "viewports: a %d x %d RGBA8Unorm texture", W, H);
    MTLViewport viewports[4];
    MTLScissorRect scissors[4];
    for (int i = 0; i < 4; i++) {
        viewports[i] = (MTLViewport){ (i & 1) * 16, (i >> 1) * 16, 16, 16, 0, 1 };
        scissors[i] = (MTLScissorRect){ (i & 1) * 16 + 4, (i >> 1) * 16 + 4, 8, 8 };
    }

    for (int pass = 0; pass < 3; pass++) {
        static const char *const names[3] = { "four viewports", "four viewports, a scissor each", "one viewport after four" };
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 1)];

        NEED(e, "viewports: a render encoder (%s)", names[pass]);
        [e setRenderPipelineState:pipeline];
        [e setViewports:viewports count:4];
        if (pass == 1)
            [e setScissorRects:scissors count:4];
        if (pass == 2) {
            /* (back to one: instance 0 alone can be drawn, and it fills what the one viewport covers) */
            [e setViewport:(MTLViewport){ 8, 8, 16, 16, 0, 1 }];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1];
        } else {
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:4];
        }
        [e endEncoding];
        if (!amt_commit_wait(cb, names[pass]))
            return false;
        NSData *got = amt_read(t, target, 0, 0, 4, names[pass]);
        if (!got)
            return false;
        const size_t wrong = family_wrong(got, W, H, ^const uint8_t *(uint32_t x, uint32_t y) {
            const uint32_t q = (x / 16) | (y / 16) << 1, lx = x % 16, ly = y % 16;

            if (pass == 2)
                return x >= 8 && x < 24 && y >= 8 && y < 24 ? k_colors[0] : clear;
            if (pass == 1 && (lx < 4 || lx >= 12 || ly < 4 || ly >= 12))
                return clear;
            return k_colors[q];
        });
        CHECK(!wrong, "viewports: %s: every pixel has the colour of the instance that was sent to its viewport, or the clear colour "
              "(%zu of %d are wrong)", names[pass], wrong, W * H);
        char record[64];
        snprintf(record, sizeof(record), "family.viewports.%d", pass);
        amt_record(record, 'B', 0, got.bytes, got.length);
    }
    return true;
}

/* --- the LOD clamps given with the call that binds a sampler ----------------------------------------------------- */

/*
 * A 16 x 16 texture with five levels, each of one colour. A quad over a 16 x 16 target samples it one texel to a
 * pixel, so by itself it reads level 0. The clamps that come with the call that binds the sampler say otherwise:
 * a least level of 2 reads level 2, of 1 and at most 1 level 1, of 4 the last. The sampler's own clamps (none) are
 * as they were in the pass after. The same from a fragment function that names level 0 itself, and from a kernel.
 */
static bool family_lod_clamp_bind(struct amt *t)
{
    enum { S = 16, LEVELS = 5 };
    id<MTLLibrary> lib = amt_library(t, k_source, "lod_clamp_bind");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> implicit = family_pipeline(t, lib, @"vs_plain", @"fs_sample", false, "lod_clamp_bind");
    id<MTLRenderPipelineState> explicit = family_pipeline(t, lib, @"vs_plain", @"fs_sample_level", false, "lod_clamp_bind (level 0 named)");
    id<MTLComputePipelineState> kernel = amt_compute_pipeline(t, lib, @"k_sample", "lod_clamp_bind (kernel)");
    if (!implicit || !explicit || !kernel)
        return false;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:S height:S mipmapped:YES];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td];
    NEED(tex && tex.mipmapLevelCount == LEVELS, "lod_clamp_bind: a %d x %d texture with %d levels", S, S, LEVELS);
    for (NSUInteger level = 0; level < LEVELS; level++) {
        const NSUInteger n = S >> level;
        uint8_t texels[S * S * 4];

        for (NSUInteger i = 0; i < n * n; i++)
            memcpy(texels + 4 * i, k_colors[level], 4);
        [tex replaceRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:level withBytes:texels bytesPerRow:4 * n];
    }
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.mipFilter = MTLSamplerMipFilterNearest;
    id<MTLSamplerState> sampler = [t->dev newSamplerStateWithDescriptor:sd];
    NEED(sampler, "lod_clamp_bind: a sampler state with a mip filter and no clamps of its own");
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite);
    NEED(target, "lod_clamp_bind: a %d x %d target", S, S);

    static const struct { float lo, hi; int level; const char *what; } clamps[] = {
        { 2, FLT_MAX, 2, "at least 2" }, { 1, 1, 1, "1 to 1" }, { 4, FLT_MAX, 4, "at least 4" }, { 0, FLT_MAX, 0, "none (bound without)" },
        { 3, 3, 3, "3 to 3" }, { 0, 0, 0, "0 to 0" },
    };
    for (unsigned how = 0; how < 3; how++) {
        static const char *const hows[3] = { "a fragment function", "a fragment function that names level 0", "a kernel" };

        for (unsigned c = 0; c < sizeof(clamps) / sizeof(clamps[0]); c++) {
            /* (a function that names level 0 reads the least level the clamps allow; one that does not, the same
             * here, because one texel to a pixel is level 0 by itself) */
            const bool plain = c == 3;
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            char what[128];

            snprintf(what, sizeof(what), "lod_clamp_bind: %s, clamps %s", hows[how], clamps[c].what);
            if (how < 2) {
                id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 0)];

                NEED(e, "%s: a render encoder", what);
                [e setRenderPipelineState:how ? explicit : implicit];
                [e setFragmentTexture:tex atIndex:0];
                if (plain)
                    [e setFragmentSamplerState:sampler atIndex:0];
                else
                    [e setFragmentSamplerState:sampler lodMinClamp:clamps[c].lo lodMaxClamp:clamps[c].hi atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                [e endEncoding];
            } else {
                id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];

                NEED(e, "%s: a compute encoder", what);
                [e setComputePipelineState:kernel];
                [e setTexture:tex atIndex:0];
                [e setTexture:target atIndex:1];
                if (plain)
                    [e setSamplerState:sampler atIndex:0];
                else
                    [e setSamplerState:sampler lodMinClamp:clamps[c].lo lodMaxClamp:clamps[c].hi atIndex:0];
                [e dispatchThreadgroups:MTLSizeMake(S, S, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
                [e endEncoding];
            }
            if (!amt_commit_wait(cb, what))
                return false;
            NSData *got = amt_read(t, target, 0, 0, 4, what);
            if (!got)
                return false;
            const uint8_t *want = k_colors[clamps[c].level];
            const size_t wrong = family_wrong(got, S, S, ^const uint8_t *(uint32_t x, uint32_t y) { return want; });
            const uint8_t *first = got.bytes;
            CHECK(!wrong, "%s: every pixel is level %d's colour (%zu of %d are not; the first is %u %u %u %u)", what, clamps[c].level,
                  wrong, S * S, first[0], first[1], first[2], first[3]);
        }
    }
    return true;
}

/* --- layered rendering ------------------------------------------------------------------------------------------- */

/*
 * One pass over all the layers of a texture: four slices of an array, the six faces of a cube, four planes of a
 * 3D texture. As many instances of a quad as there are layers, each sent to the layer of its number: every layer
 * has its instance's colour, exactly. Then a pass over two of an array's four slices from the second on: those two
 * are drawn (by instances 0 and 1), the others keep what they had.
 */
static bool family_layered(struct amt *t)
{
    enum { S = 16 };
    static const struct { MTLTextureType type; NSUInteger layers; const char *name; } kinds[3] = {
        { MTLTextureType2DArray, 4, "a 2D array of four slices" }, { MTLTextureTypeCube, 6, "a cube" }, { MTLTextureType3D, 4, "a 3D texture of four planes" },
    };

    if (!amt_announced(t, [t->dev supportsFamily:MTLGPUFamilyCommon3], "layered rendering (GPU family Common3)"))
        return true;
    id<MTLLibrary> lib = amt_library(t, k_source, "layered");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pipeline = family_pipeline(t, lib, @"vs_layer", @"fs_layer", true, "layered");
    if (!pipeline)
        return false;

    for (unsigned k = 0; k < 3; k++) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        const NSUInteger layers = kinds[k].layers;

        td.textureType = kinds[k].type;
        td.pixelFormat = MTLPixelFormatRGBA8Unorm;
        td.width = td.height = S;
        td.depth = kinds[k].type == MTLTextureType3D ? layers : 1;
        td.arrayLength = kinds[k].type == MTLTextureType2DArray ? layers : 1;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [t->dev newTextureWithDescriptor:td];
        NEED(target, "layered: %s, %d x %d, to draw into", kinds[k].name, S, S);

        for (int pass = 0; pass < (kinds[k].type == MTLTextureType2DArray ? 2 : 1); pass++) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor new];
            const NSUInteger first = pass ? 1 : 0, count = pass ? 2 : layers;
            char what[128];

            snprintf(what, sizeof(what), "layered: %s%s", kinds[k].name, pass ? ", two slices from the second on" : "");
            rp.colorAttachments[0].texture = target;
            rp.colorAttachments[0].loadAction = pass ? MTLLoadActionLoad : MTLLoadActionClear;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].slice = first;
            rp.renderTargetArrayLength = count;
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
            NEED(e, "%s: a render encoder", what);
            [e setRenderPipelineState:pipeline];
            /* (the second pass draws with the colours of instances 4 and 5, so that what it drew is told from the first's) */
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:count baseInstance:0];
            [e endEncoding];
            if (!amt_commit_wait(cb, what))
                return false;
            size_t wrong = 0;
            for (NSUInteger layer = 0; layer < layers; layer++) {
                NSData *got;

                if (kinds[k].type == MTLTextureType3D) {
                    /* (a plane of a 3D texture: read as the whole level, S x S x layers, and the plane taken out) */
                    NSData *all = amt_read(t, target, 0, 0, 4, what);

                    got = all.length == (size_t)S * S * layers * 4 ? [all subdataWithRange:NSMakeRange((size_t)S * S * 4 * layer, (size_t)S * S * 4)] : nil;
                } else {
                    got = amt_read(t, target, 0, layer, 4, what);
                }
                if (!got)
                    return false;
                /* the first pass: layer n has instance n's colour. The second: slices 1 and 2 have instance 0's
                 * and 1's, slices 0 and 3 what the first pass left */
                const uint8_t *want = !pass ? k_colors[layer] : layer == 1 ? k_colors[0] : layer == 2 ? k_colors[1] : k_colors[layer];
                wrong += family_wrong(got, S, S, ^const uint8_t *(uint32_t x, uint32_t y) { return want; });
                char record[64];
                snprintf(record, sizeof(record), "family.layered.%u.%d.%lu", k, pass, (unsigned long)layer);
                amt_record(record, 'B', 0, got.bytes, got.length);
            }
            CHECK(!wrong, "%s: every layer has the colour of the instance that was sent to it (%zu pixels are wrong)", what, wrong);
        }
    }
    return true;
}

/* --- stencil feedback -------------------------------------------------------------------------------------------- */

/*
 * A fragment function that gives its fragment's stencil reference ([[stencil]]): 5 in the left half of a 16 x 16
 * target, the row's number plus 16 in the right half, with a state that replaces the stencil by the reference.
 * What the stencil then holds is shown by passes that draw green where it equals a value: with 5 the left half,
 * with 16 + 3 the right half of row 3, with 9 (the reference the encoder was given, which the function's own
 * stood in place of) nothing.
 */
static bool family_stencil_feedback(struct amt *t)
{
    enum { S = 16 };
    static const uint8_t black[4] = { 0, 0, 0, 255 }, green[4] = { 0, 255, 0, 255 };

    if (!amt_announced(t, [t->dev supportsFamily:MTLGPUFamilyCommon3], "stencil feedback (GPU family Common3)"))
        return true;
    id<MTLLibrary> lib = amt_library(t, k_source, "stencil_feedback");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pipes[2];
    for (int i = 0; i < 2; i++) {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        NSError *error = nil;

        d.vertexFunction = [lib newFunctionWithName:@"vs_plain"];
        d.fragmentFunction = [lib newFunctionWithName:i ? @"fs_green" : @"fs_stencil"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        pipes[i] = [t->dev newRenderPipelineStateWithDescriptor:d error:&error];
        NEED(pipes[i], "stencil_feedback: a render pipeline state of %s with a stencil attachment%s%s", i ? "fs_green" : "fs_stencil",
             error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    }
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
    sd.stencilCompareFunction = MTLCompareFunctionAlways;
    sd.depthStencilPassOperation = MTLStencilOperationReplace;
    dd.frontFaceStencil = dd.backFaceStencil = sd;
    id<MTLDepthStencilState> replace = [t->dev newDepthStencilStateWithDescriptor:dd];
    sd.stencilCompareFunction = MTLCompareFunctionEqual;
    sd.depthStencilPassOperation = MTLStencilOperationKeep;
    dd.frontFaceStencil = dd.backFaceStencil = sd;
    id<MTLDepthStencilState> equal = [t->dev newDepthStencilStateWithDescriptor:dd];
    NEED(replace && equal, "stencil_feedback: two depth-stencil states");
    id<MTLTexture> color = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget);
    id<MTLTexture> stencil = amt_texture2d(t, MTLPixelFormatStencil8, S, S, MTLTextureUsageRenderTarget);
    NEED(color && stencil, "stencil_feedback: a colour and a stencil texture");

    static const struct { uint32_t ref; const char *what; } looks[3] = { { 5, "5" }, { 19, "19 (row 3 of the right half)" }, { 9, "9 (the encoder's own)" } };
    for (unsigned l = 0; l < 3; l++) {
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        MTLRenderPassDescriptor *rp = amt_pass(color, 0, 0, 0, 1);

        rp.stencilAttachment.texture = stencil;
        rp.stencilAttachment.loadAction = MTLLoadActionClear;
        rp.stencilAttachment.clearStencil = 0;
        rp.stencilAttachment.storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
        NEED(e, "stencil_feedback: a render encoder");
        [e setRenderPipelineState:pipes[0]];
        [e setDepthStencilState:replace];
        [e setStencilReferenceValue:9];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e setRenderPipelineState:pipes[1]];
        [e setDepthStencilState:equal];
        [e setStencilReferenceValue:looks[l].ref];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
        if (!amt_commit_wait(cb, "stencil_feedback"))
            return false;
        NSData *got = amt_read(t, color, 0, 0, 4, "stencil_feedback");
        if (!got)
            return false;
        const size_t wrong = family_wrong(got, S, S, ^const uint8_t *(uint32_t x, uint32_t y) {
            const uint32_t held = x < 8 ? 5 : y + 16;

            return held == looks[l].ref ? green : black;
        });
        CHECK(!wrong, "stencil_feedback: green where the stencil the function gave equals %s, and nowhere else (%zu of %d pixels are wrong)",
              looks[l].what, wrong, S * S);
    }
    return true;
}

/* --- raster order groups ----------------------------------------------------------------------------------------- */

/*
 * Twelve quads over the whole of a 32 x 32 target in one draw, and a fragment function that reads a texel of a
 * read-write texture, computes 3 n + 1 of it and writes it back, inside a raster order group: the fragments of a
 * pixel then go through that one after the other, in the order of their quads, and after twelve of them every
 * texel holds (3^12 - 1) / 2 = 265720. Without the order a fragment reads what another has not yet written and the
 * number comes out smaller somewhere.
 */
static bool family_raster_order(struct amt *t)
{
    enum { S = 32, QUADS = 12 };

    if (![t->dev areRasterOrderGroupsSupported]) {
        amt_skip("raster_order: the device says it has no raster order groups");
        return true;
    }
    id<MTLLibrary> lib = amt_library(t, k_source, "raster_order");
    if (!lib)
        return false;
    id<MTLTexture> color = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget);
    id<MTLTexture> counts = amt_texture2d(t, MTLPixelFormatR32Uint, S, S, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    NEED(color && counts, "raster_order: a target and an R32Uint texture to count in");

    /* (three rounds with the plain function, then two with the one that has barriers around its write) */
    id<MTLRenderPipelineState> plain = nil, fenced = nil;
    for (int f = 0; f < 2; f++) {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        NSError *error = nil;
        d.vertexFunction = [lib newFunctionWithName:@"vs_stacked"];
        d.fragmentFunction = [lib newFunctionWithName:f ? @"fs_count_barrier" : @"fs_count"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> made = [t->dev newRenderPipelineStateWithDescriptor:d error:&error];
        NEED(made, "raster_order: a render pipeline state whose fragment function has a raster order group%s%s%s",
             f ? " and barriers around its write" : "", error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
        if (f)
            fenced = made;
        else
            plain = made;
    }

    for (int round = 0; round < 5; round++) {
        id<MTLRenderPipelineState> pipeline = round < 3 ? plain : fenced;
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        id<MTLBuffer> zero = [t->dev newBufferWithLength:S * S * 4 options:MTLResourceStorageModeShared];

        NEED(blit && zero, "raster_order: a blit encoder and a buffer of zeroes");
        [blit copyFromBuffer:zero sourceOffset:0 sourceBytesPerRow:S * 4 sourceBytesPerImage:S * S * 4 sourceSize:MTLSizeMake(S, S, 1)
                   toTexture:counts destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(color, 0, 0, 0, 1)];
        NEED(e, "raster_order: a render encoder");
        [e setRenderPipelineState:pipeline];
        [e setFragmentTexture:counts atIndex:0];
        /* (a list of triangles: two to a quad, the four corners named 0 1 2, 2 1 3 by the index buffer) */
        uint16_t indices[QUADS * 6];
        for (int q = 0; q < QUADS; q++) {
            static const uint16_t corners[6] = { 0, 1, 2, 2, 1, 3 };

            for (int i = 0; i < 6; i++)
                indices[q * 6 + i] = (uint16_t)(q * 4 + corners[i]);
        }
        id<MTLBuffer> ib = [t->dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
        [e drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:QUADS * 6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0];
        [e endEncoding];
        if (!amt_commit_wait(cb, "raster_order"))
            return false;
        NSData *got = amt_read(t, counts, 0, 0, 4, "raster_order");
        if (!got)
            return false;
        const uint32_t *n = got.bytes, want = 265720;
        size_t wrong = 0;
        uint32_t first = want;
        for (size_t i = 0; i < (size_t)S * S; i++)
            if (n[i] != want) {
                if (!wrong)
                    first = n[i];
                wrong++;
            }
        CHECK(!wrong, "raster_order: round %d%s: every texel went through 3 n + 1 twelve times in order and holds %u (%zu of %d do not; "
              "the first holds %u)", round, round < 3 ? "" : " (with barriers)", want, wrong, S * S, first);
    }
    return true;
}

/* --- indirect command buffers ------------------------------------------------------------------------------------ */

/*
 * Four entries, one for each quarter of a 32 x 32 target: three draws of a strip and one indexed draw, each with
 * the pipeline state, the vertex buffer (its quad and colour, by an offset of its own) and the fragment buffer it
 * names itself. Executed whole: four quarters, four colours. With the second entry reset: its quarter keeps the
 * clear colour. By a range read from a buffer (two entries from the third on): the lower two quarters. And two
 * entries copied into another indirect command buffer by a blit encoder and executed from there.
 * Then dispatches: two entries, each a kernel that fills its own part of a buffer with numbers that begin where
 * the entry's own buffer says.
 */
static bool family_icb(struct amt *t)
{
    enum { S = 32 };
    static const uint8_t clear[4] = { 0, 0, 0, 255 };
    struct quad { float rect[4], color[4]; } quads[4];

    if (!amt_announced(t, [t->dev supportsFamily:MTLGPUFamilyCommon2], "indirect command buffers (GPU family Common2)"))
        return true;
    id<MTLLibrary> lib = amt_library(t, k_source, "icb");
    if (!lib)
        return false;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    NSError *error = nil;
    d.vertexFunction = [lib newFunctionWithName:@"vs_quad"];
    d.fragmentFunction = [lib newFunctionWithName:@"fs_quad"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.supportIndirectCommandBuffers = YES;
    id<MTLRenderPipelineState> pipeline = [t->dev newRenderPipelineStateWithDescriptor:d error:&error];
    NEED(pipeline, "icb: a render pipeline state that says it supports indirect command buffers%s%s", error ? ": " : "",
         error ? error.localizedDescription.UTF8String : "");
    CHECK(pipeline.supportIndirectCommandBuffers, "icb: the pipeline state says it supports indirect command buffers, as its descriptor did");

    /* quarter q of the target in clip space (y up): 0 top left, 1 top right, 2 bottom left, 3 bottom right */
    for (int q = 0; q < 4; q++) {
        const float x0 = (q & 1) ? 0 : -1, y1 = (q & 2) ? 0 : 1;

        quads[q] = (struct quad){ { x0, y1 - 1, x0 + 1, y1 }, { k_colors[q][0] / 255.0f, k_colors[q][1] / 255.0f, k_colors[q][2] / 255.0f, 1 } };
    }
    static const float tint[4] = { 1, 1, 1, 1 };
    static const uint16_t indices[6] = { 0, 1, 2, 2, 1, 3 };
    id<MTLBuffer> qb = [t->dev newBufferWithBytes:quads length:sizeof(quads) options:MTLResourceStorageModeShared];
    id<MTLBuffer> tb = [t->dev newBufferWithBytes:tint length:sizeof(tint) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ib = [t->dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget);
    NEED(qb && tb && ib && target, "icb: three buffers and a target");

    MTLIndirectCommandBufferDescriptor *id_ = [MTLIndirectCommandBufferDescriptor new];
    id_.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed;
    id_.inheritBuffers = NO;
    id_.inheritPipelineState = NO;
    id_.maxVertexBufferBindCount = 1;
    id_.maxFragmentBufferBindCount = 1;
    id<MTLIndirectCommandBuffer> icb = [t->dev newIndirectCommandBufferWithDescriptor:id_ maxCommandCount:4 options:0];
    id<MTLIndirectCommandBuffer> other = [t->dev newIndirectCommandBufferWithDescriptor:id_ maxCommandCount:2 options:0];
    NEED(icb && other, "icb: two indirect command buffers of draws");
    CHECK(icb.size == 4 && other.size == 2, "icb: they say they hold 4 and 2 commands (%lu, %lu)", (unsigned long)icb.size, (unsigned long)other.size);
    for (NSUInteger q = 0; q < 4; q++) {
        id<MTLIndirectRenderCommand> c = [icb indirectRenderCommandAtIndex:q];

        NEED(c, "icb: entry %lu", (unsigned long)q);
        [c setRenderPipelineState:pipeline];
        [c setVertexBuffer:qb offset:q * sizeof(struct quad) atIndex:0];
        [c setFragmentBuffer:tb offset:0 atIndex:0];
        if (q < 3)
            [c drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:0];
        else
            [c drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:ib indexBufferOffset:0
                       instanceCount:1 baseVertex:0 baseInstance:0];
    }
    const uint32_t range_words[2] = { 2, 2 };
    id<MTLBuffer> rb = [t->dev newBufferWithBytes:range_words length:sizeof(range_words) options:MTLResourceStorageModeShared];

    for (int pass = 0; pass < 4; pass++) {
        static const char *const names[4] = { "all four entries", "the second entry reset", "a range read from a buffer (two from the third on)",
                                              "two entries copied into another buffer by a blit encoder" };
        const unsigned drawn = pass == 0 ? 0xf : pass == 1 ? 0xd : 0xc;
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        if (pass == 1)
            [icb resetWithRange:NSMakeRange(1, 1)];
        if (pass == 3) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

            [blit copyIndirectCommandBuffer:icb sourceRange:NSMakeRange(2, 2) destination:other destinationIndex:0];
            [blit endEncoding];
        }
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 1)];
        NEED(e, "icb: a render encoder (%s)", names[pass]);
        /* (what the entries name is not followed by the encoder on Apple's device: the program says what is used) */
        [e useResource:qb usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:tb usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e useResource:ib usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        if (pass == 2)
            [e executeCommandsInBuffer:icb indirectBuffer:rb indirectBufferOffset:0];
        else if (pass == 3)
            [e executeCommandsInBuffer:other withRange:NSMakeRange(0, 2)];
        else
            [e executeCommandsInBuffer:icb withRange:NSMakeRange(0, 4)];
        [e endEncoding];
        if (!amt_commit_wait(cb, names[pass]))
            return false;
        NSData *got = amt_read(t, target, 0, 0, 4, names[pass]);
        if (!got)
            return false;
        const size_t wrong = family_wrong(got, S, S, ^const uint8_t *(uint32_t x, uint32_t y) {
            const uint32_t q = (x / 16) | (y / 16) << 1;

            return (drawn >> q) & 1 ? k_colors[q] : clear;
        });
        CHECK(!wrong, "icb: %s: the quarters of the entries that were executed have their colours, the others the clear colour "
              "(%zu of %d pixels are wrong)", names[pass], wrong, S * S);
    }

    /* dispatches */
    enum { N = 256 };
    MTLComputePipelineDescriptor *cd = [MTLComputePipelineDescriptor new];
    cd.computeFunction = [lib newFunctionWithName:@"k_fill"];
    cd.supportIndirectCommandBuffers = YES;
    id<MTLComputePipelineState> kernel = cd.computeFunction ? [t->dev newComputePipelineStateWithDescriptor:cd options:0 reflection:nil error:&error] : nil;
    NEED(kernel, "icb: a compute pipeline state that says it supports indirect command buffers%s%s", error ? ": " : "",
         error ? error.localizedDescription.UTF8String : "");
    MTLIndirectCommandBufferDescriptor *kd = [MTLIndirectCommandBufferDescriptor new];
    kd.commandTypes = MTLIndirectCommandTypeConcurrentDispatch;
    kd.inheritBuffers = NO;
    kd.inheritPipelineState = NO;
    kd.maxKernelBufferBindCount = 2;
    id<MTLIndirectCommandBuffer> kicb = [t->dev newIndirectCommandBufferWithDescriptor:kd maxCommandCount:2 options:0];
    NEED(kicb, "icb: an indirect command buffer of dispatches");
    static const uint32_t firsts[2] = { 1000, 500000 };
    id<MTLBuffer> out = [t->dev newBufferWithLength:2 * N * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> fbuf = [t->dev newBufferWithBytes:firsts length:sizeof(firsts) options:MTLResourceStorageModeShared];
    NEED(out && fbuf, "icb: two buffers for the kernels");
    for (NSUInteger i = 0; i < 2; i++) {
        id<MTLIndirectComputeCommand> c = [kicb indirectComputeCommandAtIndex:i];

        NEED(c, "icb: dispatch entry %lu", (unsigned long)i);
        [c setComputePipelineState:kernel];
        [c setKernelBuffer:out offset:i * N * 4 atIndex:0];
        [c setKernelBuffer:fbuf offset:i * 4 atIndex:1];
        [c concurrentDispatchThreadgroups:MTLSizeMake(N / 16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
    }
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    NEED(ce, "icb: a compute encoder");
    [ce useResource:out usage:MTLResourceUsageWrite];
    [ce useResource:fbuf usage:MTLResourceUsageRead];
    [ce executeCommandsInBuffer:kicb withRange:NSMakeRange(0, 2)];
    [ce endEncoding];
    if (!amt_commit_wait(cb, "icb: two dispatches"))
        return false;
    const uint32_t *v = out.contents;
    size_t wrong = 0;
    for (uint32_t i = 0; i < 2 * N; i++)
        wrong += v[i] != firsts[i / N] + (i % N) * 3;
    CHECK(!wrong, "icb: two dispatch entries filled their parts of a buffer, each from its own first number (%zu of %d values are wrong; "
          "the first two parts begin %u, %u)", wrong, 2 * N, v[0], v[N]);
    return true;
}

/* --- integers in a vertex buffer, read as floats ----------------------------------------------------------------- */

/*
 * One vertex's worth of data for every vertex (a constant step): four unsigned bytes, four signed bytes, two
 * unsigned shorts and two signed shorts, described as UChar4, Char4, UShort2 and Short2, and a vertex function
 * that reads all four as floats. Metal converts: 200 is 200.0, -3 is -3.0. Each of four instances colours the
 * whole 8 x 8 target with one attribute, scaled into a colour that eight bits hold exactly.
 */
static bool family_int_attributes(struct amt *t)
{
    enum { S = 8 };
    struct { uint8_t a[4]; int8_t b[4]; uint16_t c[2]; int16_t d[2]; } data = { { 10, 20, 200, 255 }, { -100, -3, 7, 100 }, { 257 * 40, 257 * 250 }, { -90, 60 } };
    static const uint8_t want[4][4] = { { 10, 20, 200, 255 }, { 28, 125, 135, 228 }, { 40, 250, 0, 255 }, { 38, 188, 0, 255 } };
    id<MTLLibrary> lib = amt_library(t, k_source, "int_attributes");
    if (!lib)
        return false;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor new];
    static const MTLVertexFormat formats[4] = { MTLVertexFormatUChar4, MTLVertexFormatChar4, MTLVertexFormatUShort2, MTLVertexFormatShort2 };
    static const NSUInteger offsets[4] = { 0, 4, 8, 12 };
    for (int i = 0; i < 4; i++) {
        vd.attributes[i].format = formats[i];
        vd.attributes[i].offset = offsets[i];
        vd.attributes[i].bufferIndex = 0;
    }
    vd.layouts[0].stride = sizeof(data);
    vd.layouts[0].stepFunction = MTLVertexStepFunctionConstant;
    vd.layouts[0].stepRate = 0;
    id<MTLRenderPipelineState> pipeline = amt_pipeline(t, lib, @"vs_ints", @"fs_ints", MTLPixelFormatRGBA8Unorm, vd, "int_attributes");
    if (!pipeline)
        return false;
    id<MTLBuffer> vb = [t->dev newBufferWithBytes:&data length:sizeof(data) options:MTLResourceStorageModeShared];
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget);
    NEED(vb && target, "int_attributes: a vertex buffer and a target");
    for (NSUInteger i = 0; i < 4; i++) {
        static const char *const names[4] = { "UChar4", "Char4", "UShort2", "Short2" };
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 0)];

        NEED(e, "int_attributes: a render encoder");
        [e setRenderPipelineState:pipeline];
        [e setVertexBuffer:vb offset:0 atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:i];
        [e endEncoding];
        if (!amt_commit_wait(cb, names[i]))
            return false;
        NSData *got = amt_read(t, target, 0, 0, 4, names[i]);
        if (!got)
            return false;
        const uint8_t *w = want[i], *first = got.bytes;
        const size_t wrong = family_wrong(got, S, S, ^const uint8_t *(uint32_t x, uint32_t y) { return w; });
        CHECK(!wrong, "int_attributes: %s read as floats: the numbers themselves, not their bits and not normalized (wanted %u %u %u %u, "
              "the first pixel is %u %u %u %u; %zu of %d pixels are wrong)", names[i], w[0], w[1], w[2], w[3], first[0], first[1], first[2], first[3],
              wrong, S * S);
    }
    return true;
}

/* --- a sampler picked from an array when the function runs -------------------------------------------------------- */

/*
 * Two 2 x 2 textures with two levels each, every level of one colour (four colours in all), and two samplers that
 * differ in the one level they are clamped to: the first reads level 0, the second level 1. A fragment function
 * picks member m of both arrays by a number from a buffer, inside a loop the compiler cannot unroll. With 0 the
 * colour is texture 0's level 0, with 1 texture 1's level 1: the wrong texture or the wrong sampler is another
 * of the four colours.
 */
static bool family_sampler_index(struct amt *t)
{
    enum { S = 8 };
    id<MTLLibrary> lib = amt_library(t, k_source, "sampler_index");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pipeline = family_pipeline(t, lib, @"vs_plain", @"fs_pick", false, "sampler_index");
    if (!pipeline)
        return false;
    id<MTLTexture> texs[2];
    id<MTLSamplerState> samps[2];
    /* texture m: level 0 is colour 2 m, level 1 colour 2 m + 1 */
    for (NSUInteger m = 0; m < 2; m++) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:YES];
        uint8_t texels[16];

        td.usage = MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeManaged;
        texs[m] = [t->dev newTextureWithDescriptor:td];
        NEED(texs[m] && texs[m].mipmapLevelCount == 2, "sampler_index: a 2 x 2 texture with two levels");
        for (NSUInteger level = 0; level < 2; level++) {
            const NSUInteger n = 2 >> level;

            for (NSUInteger i = 0; i < n * n; i++)
                memcpy(texels + 4 * i, k_colors[2 * m + level], 4);
            [texs[m] replaceRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:level withBytes:texels bytesPerRow:4 * n];
        }
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
        sd.mipFilter = MTLSamplerMipFilterNearest;
        sd.lodMinClamp = m;             /* sampler 0 reads level 0, sampler 1 level 1 */
        sd.lodMaxClamp = m;
        samps[m] = [t->dev newSamplerStateWithDescriptor:sd];
        NEED(samps[m], "sampler_index: a sampler state clamped to level %lu", (unsigned long)m);
    }
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget);
    NEED(target, "sampler_index: a target");
    for (uint32_t pick = 0; pick < 2; pick++) {
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 0)];

        NEED(e, "sampler_index: a render encoder");
        [e setRenderPipelineState:pipeline];
        [e setFragmentTextures:texs withRange:NSMakeRange(0, 2)];
        [e setFragmentSamplerStates:samps withRange:NSMakeRange(0, 2)];
        [e setFragmentBytes:&pick length:sizeof(pick) atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
        if (!amt_commit_wait(cb, "sampler_index"))
            return false;
        NSData *got = amt_read(t, target, 0, 0, 4, "sampler_index");
        if (!got)
            return false;
        /* member `pick` of both: texture pick's level pick */
        const uint8_t *want = k_colors[2 * pick + pick], *first = got.bytes;
        const size_t wrong = family_wrong(got, S, S, ^const uint8_t *(uint32_t x, uint32_t y) { return want; });
        CHECK(!wrong, "sampler_index: member %u of an array of textures through member %u of an array of samplers, picked when the "
              "function runs: texture %u's level %u (wanted %u %u %u %u, the first pixel is %u %u %u %u; %zu of %d pixels are wrong)",
              pick, pick, pick, pick, want[0], want[1], want[2], want[3], first[0], first[1], first[2], first[3], wrong, S * S);
    }
    return true;
}

/* --- tessellation: not there ------------------------------------------------------------------------------------- */

/*
 * The card's driver has no tessellation yet. What it must do with a pipeline descriptor whose vertex function is
 * a post-tessellation one: refuse it, and say that tessellation is why. (The translator makes a tessellation
 * evaluation stage of such a function; drawn with as a vertex stage it would be the card's compiler's to trip
 * over.) When tessellation is there this test is its first: the pipeline state is made, and patches are drawn.
 */
static bool family_tessellation(struct amt *t)
{
    if (t->ref) {
        amt_skip("tessellation: a test of what the card's driver answers while it has none");
        return true;
    }
    id<MTLLibrary> lib = amt_library(t, k_source, "tessellation");
    if (!lib)
        return false;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    NSError *error = nil;
    d.vertexFunction = [lib newFunctionWithName:@"vs_patch"];
    d.fragmentFunction = [lib newFunctionWithName:@"fs_green"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NEED(d.vertexFunction && d.fragmentFunction, "tessellation: a post-tessellation vertex function compiles and is a function of the library");
    id<MTLRenderPipelineState> pipeline = [t->dev newRenderPipelineStateWithDescriptor:d error:&error];
    printf("  NOT THERE: tessellation (GPU family Common2). A pipeline of a post-tessellation vertex function: %s\n",
           pipeline ? "made" : error.localizedDescription.UTF8String);
    CHECK(!pipeline && error && [error.localizedDescription rangeOfString:@"tessellation"].location != NSNotFound,
          "tessellation: a pipeline state of a post-tessellation vertex function is refused, and tessellation is the reason given (%s)",
          pipeline ? "it was made" : error ? error.localizedDescription.UTF8String : "no error");
    return true;
}

bool amt_part_family(struct amt *t)
{
    if (amt_want("family.viewports")) family_viewports(t);
    if (amt_want("family.lod_clamp_bind")) family_lod_clamp_bind(t);
    if (amt_want("family.layered")) family_layered(t);
    if (amt_want("family.stencil_feedback")) family_stencil_feedback(t);
    if (amt_want("family.raster_order")) family_raster_order(t);
    if (amt_want("family.icb")) family_icb(t);
    if (amt_want("family.int_attributes")) family_int_attributes(t);
    if (amt_want("family.sampler_index")) family_sampler_index(t);
    if (amt_want("family.tessellation")) family_tessellation(t);
    return true;
}
