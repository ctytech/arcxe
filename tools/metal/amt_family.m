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
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    NSError *error = nil;
    d.vertexFunction = [lib newFunctionWithName:@"vs_stacked"];
    d.fragmentFunction = [lib newFunctionWithName:@"fs_count"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pipeline = [t->dev newRenderPipelineStateWithDescriptor:d error:&error];
    NEED(pipeline, "raster_order: a render pipeline state whose fragment function has a raster order group%s%s", error ? ": " : "",
         error ? error.localizedDescription.UTF8String : "");
    id<MTLTexture> color = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget);
    id<MTLTexture> counts = amt_texture2d(t, MTLPixelFormatR32Uint, S, S, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
    NEED(color && counts, "raster_order: a target and an R32Uint texture to count in");

    for (int round = 0; round < 3; round++) {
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
        CHECK(!wrong, "raster_order: round %d: every texel went through 3 n + 1 twelve times in order and holds %u (%zu of %d do not; "
              "the first holds %u)", round, want, wrong, S * S, first);
    }
    return true;
}

bool amt_part_family(struct amt *t)
{
    if (amt_want("family.viewports")) family_viewports(t);
    if (amt_want("family.lod_clamp_bind")) family_lod_clamp_bind(t);
    if (amt_want("family.layered")) family_layered(t);
    if (amt_want("family.stencil_feedback")) family_stencil_feedback(t);
    if (amt_want("family.raster_order")) family_raster_order(t);
    return true;
}
