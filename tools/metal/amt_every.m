/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal, part "every": what Apple's tables give every Metal device (the family Common1 of the edition of
 * 2020-10-21, whose rows the edition of October 2026 gives the first family, Apple2), and a few things from the
 * families above it that programs use.
 *
 *   constants       function constants: what a function says of them, functions specialized by index, by name
 *                   and through a function descriptor, in a fragment function and in a kernel
 *   reflection      what a render and a compute pipeline state say of their functions' arguments: names, kinds,
 *                   indices, whether used, the layout of a buffer's struct, a texture's kind, threadgroup memory
 *   store_late      a store action given after the pass began: store, resolve, store and resolve, don't care, for
 *                   colour and depth
 *   language        extract_bits, insert_bits, reverse_bits, simdgroup_barrier, the uniform type, texture
 *                   coordinates of 16 bits
 *   msaa_blit       a copy from one multisampled texture to another
 *   visibility      visibility results (occlusion queries), boolean and counting
 *   heap            resource heaps: sizes and alignments, buffers and textures of a heap, what is used and left
 *   sample_positions  programmable sample positions
 *   linear_texture  a texture on a buffer's memory
 *   iosurface       a texture on an IOSurface: sampled after the CPU wrote the surface, and drawn into
 *   texture_array   an array of textures as one argument, read and written
 *                   (arrays of samplers and argument buffers have no test here: the driver has neither)
 *
 * Every test computes what it expects on the CPU and must pass on Apple's own device (--ref).
 */
#import "amt.h"
#import "amt_more.h"

#import <IOSurface/IOSurface.h>

/* --- function constants ---------------------------------------------------------------------------------------- */

static NSString *const g_const_source =
    @GAPS_VS
     "constant bool use_blue [[function_constant(0)]];\n"
     "constant float gain [[function_constant(1)]];\n"
     "constant int4 add [[function_constant(5)]];\n"
     "constant uint pick [[function_constant(7)]];\n"
     "fragment float4 fs_const(VOut in [[stage_in]])\n"
     "{\n"
     "    float4 c = float4(0.125 * gain, 0.125 + float(add.y) / 255.0, use_blue ? 0.75 : 0.0, 1.0);\n"
     "    if (is_function_constant_defined(pick))\n"
     "        c.a = float(pick) / 255.0;\n"
     "    return c;\n"
     "}\n"
     "kernel void k_const(device uint *out [[buffer(0)]], uint gid [[thread_position_in_grid]])\n"
     "{\n"
     "    out[gid] = gid * uint(add.x) + (use_blue ? 1000u : 0u) + uint(gain) + uint(add.w);\n"
     "}\n";

struct const_set {
    const char *name;
    bool use_blue;
    float gain;
    int add[4];
    int pick;                           /* -1: not given */
};

static MTLFunctionConstantValues *const_values(const struct const_set *c, bool by_name)
{
    MTLFunctionConstantValues *v = [MTLFunctionConstantValues new];
    const uint32_t pick = (uint32_t)c->pick;

    if (by_name) {
        [v setConstantValue:&c->use_blue type:MTLDataTypeBool withName:@"use_blue"];
        [v setConstantValue:&c->gain type:MTLDataTypeFloat withName:@"gain"];
        [v setConstantValue:c->add type:MTLDataTypeInt4 withName:@"add"];
        if (c->pick >= 0)
            [v setConstantValue:&pick type:MTLDataTypeUInt withName:@"pick"];
    } else {
        [v setConstantValue:&c->use_blue type:MTLDataTypeBool atIndex:0];
        [v setConstantValue:&c->gain type:MTLDataTypeFloat atIndex:1];
        [v setConstantValue:c->add type:MTLDataTypeInt4 atIndex:5];
        if (c->pick >= 0)
            [v setConstantValue:&pick type:MTLDataTypeUInt atIndex:7];
    }
    return v;
}

static bool every_constants(struct amt *t)
{
    enum { N = 4, COUNT = 16 };
    static const struct const_set sets[] = {
        { "a", true, 2.0f, { 3, 40, 0, 7 }, -1 },
        { "b", false, 6.0f, { 5, 100, 0, 1 }, 128 },
        { "c", true, 1.0f, { 1, 0, 0, 0 }, 51 },
    };
    static uint8_t want[N * N * 4];
    static uint32_t want_k[COUNT];
    id<MTLLibrary> lib = amt_library(t, g_const_source, "constants");
    id<MTLFunction> plain = [lib newFunctionWithName:@"fs_const"], vs = [lib newFunctionWithName:@"gaps_vs"];
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, N, N, MTLTextureUsageRenderTarget);
    id<MTLBuffer> out = [t->dev newBufferWithLength:sizeof(want_k) options:MTLResourceStorageModeShared];

    NEED(lib && plain && vs && target && out, "constants: a library, its functions, a target and a buffer");
    /* what the function says of its constants */
    NSDictionary<NSString *, MTLFunctionConstant *> *says = plain.functionConstantsDictionary;
    MTLFunctionConstant *blue = says[@"use_blue"], *gain = says[@"gain"], *add = says[@"add"], *pick = says[@"pick"];
    CHECK(says.count == 4 && blue && gain && add && pick, "constants: the function names its four constants (%lu named)",
          (unsigned long)says.count);
    CHECK(blue.type == MTLDataTypeBool && blue.index == 0 && gain.type == MTLDataTypeFloat && gain.index == 1 &&
          add.type == MTLDataTypeInt4 && add.index == 5 && pick.type == MTLDataTypeUInt && pick.index == 7,
          "constants: each with its type and index (bool 0, float 1, int4 5, uint 7)");
    CHECK(blue.required && gain.required && add.required && !pick.required,
          "constants: three are required, and the one the function asks about with is_function_constant_defined is not");
    CHECK(vs.functionConstantsDictionary.count == 0, "constants: a function without constants names none");

    for (unsigned i = 0; i < sizeof(sets) / sizeof(sets[0]); i++) {
        const struct const_set *c = &sets[i];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
        NSError *error = nil;
        char record[64];
        /* three ways to the same function: values by index, values by name, a function descriptor */
        id<MTLFunction> fs;

        if (i == 2) {
            fd.name = @"fs_const";
            fd.constantValues = const_values(c, false);
            fs = [lib newFunctionWithDescriptor:fd error:&error];
        } else {
            fs = [lib newFunctionWithName:@"fs_const" constantValues:const_values(c, i == 1) error:&error];
        }
        CHECK(fs != nil, "constants.%s: a function specialized with values given %s%s%s", c->name,
              i == 2 ? "through a function descriptor" : i == 1 ? "by name" : "by index", error ? ": " : "",
              error ? error.localizedDescription.UTF8String : "");
        if (!fs)
            continue;
        CHECK(fs.functionType == MTLFunctionTypeFragment && [fs.name isEqualToString:@"fs_const"],
              "constants.%s: it is a fragment function of the same name", c->name);
        pd.vertexFunction = vs;
        pd.fragmentFunction = fs;
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pso = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
        CHECK(pso != nil, "constants.%s: a render pipeline state of it%s%s", c->name, error ? ": " : "",
              error ? error.localizedDescription.UTF8String : "");
        if (!pso)
            continue;
        NSData *got = gaps_draw(t, pso, target, 4, nil, "constants");
        for (unsigned k = 0; k < N * N; k++) {
            want[4 * k] = (uint8_t)lround(0.125 * (double)c->gain * 255);
            want[4 * k + 1] = (uint8_t)lround(0.125 * 255 + c->add[1]);
            want[4 * k + 2] = c->use_blue ? 191 : 0;
            want[4 * k + 3] = c->pick >= 0 ? (uint8_t)c->pick : 255;
        }
        snprintf(record, sizeof(record), "every.constants.%s", c->name);
        gaps_same_u8(got, want, sizeof(want), 1, record, "constants.%s: the fragment function draws with its values (blue %d, gain %g, "
                     "add.y %d, pick %s)", c->name, c->use_blue, (double)c->gain, c->add[1], c->pick >= 0 ? "given" : "not given");

        /* the same values in a kernel */
        id<MTLFunction> kf = [lib newFunctionWithName:@"k_const" constantValues:const_values(c, i == 1) error:&error];
        id<MTLComputePipelineState> kernel = kf ? [t->dev newComputePipelineStateWithFunction:kf error:&error] : nil;
        CHECK(kernel != nil, "constants.%s: a compute pipeline state of the specialized kernel%s%s", c->name, error ? ": " : "",
              error ? error.localizedDescription.UTF8String : "");
        if (!kernel)
            continue;
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:kernel];
        [enc setBuffer:out offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(COUNT / 4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "constants"))
            continue;
        for (uint32_t k = 0; k < COUNT; k++)
            want_k[k] = k * (uint32_t)c->add[0] + (c->use_blue ? 1000u : 0u) + (uint32_t)c->gain + (uint32_t)c->add[3];
        CHECK(!memcmp(out.contents, want_k, sizeof(want_k)), "constants.%s: the kernel computes with its values", c->name);
        snprintf(record, sizeof(record), "every.constants.%s.kernel", c->name);
        amt_record(record, 'B', 0, out.contents, sizeof(want_k));
    }
    return true;
}

/* --- reflection ------------------------------------------------------------------------------------------------- */

static NSString *const g_refl_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Uniforms { float4x4 mvp; float3 tint; int count; float weights[4]; };\n"
     "struct VIn { float3 position [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
     "struct VOut { float4 position [[position]]; float2 uv; };\n"
     "vertex VOut refl_vs(VIn in [[stage_in]], constant Uniforms &u [[buffer(1)]], constant float4 *unused [[buffer(3)]])\n"
     "{\n"
     "    VOut o;\n"
     "    o.position = u.mvp * float4(in.position, 1.0);\n"
     "    o.uv = in.uv;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 refl_fs(VOut in [[stage_in]], constant Uniforms &u [[buffer(0)]], texture2d<float> tex [[texture(2)]],\n"
     "                        sampler smp [[sampler(1)]], depth2d<float> shadow [[texture(3)]], texture2d_array<uint> ids [[texture(5)]],\n"
     "                        texture2d<float> never [[texture(7)]])\n"
     "{\n"
     "    float4 c = tex.sample(smp, in.uv) * u.weights[1];\n"
     "    c.a += shadow.sample(smp, in.uv) + float(ids.read(uint2(0), 0).r);\n"
     "    return c;\n"
     "}\n"
     "kernel void refl_kernel(texture2d<float, access::write> dst [[texture(0)]], texturecube<float> env [[texture(1)]],\n"
     "                        device float *data [[buffer(0)]], constant Uniforms &u [[buffer(2)]], sampler smp [[sampler(0)]],\n"
     "                        threadgroup float *scratch [[threadgroup(0)]], uint2 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    scratch[0] = data[gid.x] + u.tint.x;\n"
     "    dst.write(env.sample(smp, float3(1.0), level(0.0)) + scratch[0], gid);\n"
     "}\n";

static const char *type_name(MTLBindingType type)
{
    return type == MTLBindingTypeBuffer ? "buffer" : type == MTLBindingTypeTexture ? "texture" : type == MTLBindingTypeSampler ? "sampler" :
           type == MTLBindingTypeThreadgroupMemory ? "threadgroup" : "other";
}

/* One line per argument, sorted, of what a program can learn of it. The buffers of the vertex descriptor
 * ("vertexBuffer.<n>"), which a device lists though they are no arguments of the function, are among them. */
static NSString *describe(NSArray<id<MTLBinding>> *bindings)
{
    NSMutableArray<NSString *> *lines = [NSMutableArray new];

    for (id<MTLBinding> b in bindings) {
        NSMutableString *s = [NSMutableString stringWithFormat:@"%@ %s index %lu used %d access %lu argument %d", b.name, type_name(b.type),
                              (unsigned long)b.index, b.isUsed, (unsigned long)b.access, b.isArgument];

        if (b.type == MTLBindingTypeBuffer) {
            id<MTLBufferBinding> bb = (id<MTLBufferBinding>)b;

            /* (not the alignment: a device may want more than the type's) */
            [s appendFormat:@" size %lu data %lu", (unsigned long)bb.bufferDataSize, (unsigned long)bb.bufferDataType];
            for (MTLStructMember *m in bb.bufferStructType.members) {
                [s appendFormat:@" {%@ at %lu type %lu", m.name, (unsigned long)m.offset, (unsigned long)m.dataType];
                if (m.arrayType)
                    [s appendFormat:@" array %lu of %lu stride %lu", (unsigned long)m.arrayType.arrayLength,
                     (unsigned long)m.arrayType.elementType, (unsigned long)m.arrayType.stride];
                [s appendString:@"}"];
            }
        } else if (b.type == MTLBindingTypeTexture) {
            id<MTLTextureBinding> tb = (id<MTLTextureBinding>)b;

            [s appendFormat:@" kind %lu data %lu depth %d array %lu", (unsigned long)tb.textureType, (unsigned long)tb.textureDataType,
             tb.isDepthTexture, (unsigned long)tb.arrayLength];
        } else if (b.type == MTLBindingTypeThreadgroupMemory) {
            id<MTLThreadgroupBinding> gb = (id<MTLThreadgroupBinding>)b;

            [s appendFormat:@" size %lu align %lu", (unsigned long)gb.threadgroupMemoryDataSize, (unsigned long)gb.threadgroupMemoryAlignment];
        }
        [lines addObject:s];
    }
    [lines sortUsingSelector:@selector(compare:)];
    return [lines componentsJoinedByString:@"\n"];
}

static id<MTLBinding> binding_named(NSArray<id<MTLBinding>> *bindings, NSString *name)
{
    for (id<MTLBinding> b in bindings)
        if ([b.name isEqualToString:name])
            return b;
    return nil;
}

static void refl_record(const char *name, NSString *text)
{
    NSData *d = [text dataUsingEncoding:NSUTF8StringEncoding];

    amt_record(name, 'B', 0, d.bytes, d.length);
    if (g_verbose)
        printf("   %s:\n      %s\n", name, [text stringByReplacingOccurrencesOfString:@"\n" withString:@"\n      "].UTF8String);
}

static bool every_reflection(struct amt *t)
{
    id<MTLLibrary> lib = amt_library(t, g_refl_source, "reflection");
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    MTLRenderPipelineReflection *rr = nil;
    MTLComputePipelineReflection *cr = nil;
    NSError *error = nil;

    if (!lib)
        return false;
    vd.attributes[0].format = MTLVertexFormatFloat3;
    vd.attributes[1].format = MTLVertexFormatFloat2;
    vd.attributes[1].offset = 12;
    vd.layouts[0].stride = 20;
    pd.vertexFunction = [lib newFunctionWithName:@"refl_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"refl_fs"];
    pd.vertexDescriptor = vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> pso = [t->dev newRenderPipelineStateWithDescriptor:pd options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo
                                                                        reflection:&rr error:&error];
    NEED(pso, "reflection: a render pipeline state%s%s", error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    NEED(rr != nil, "reflection: asked for with the pipeline state, a render pipeline reflection is given");

    /* the vertex function */
    id<MTLBufferBinding> u = (id<MTLBufferBinding>)binding_named(rr.vertexBindings, @"u");
    id<MTLBinding> unused = binding_named(rr.vertexBindings, @"unused");
    CHECK(u && u.type == MTLBindingTypeBuffer && u.index == 1 && u.isUsed, "reflection: the vertex function's buffer argument u, index 1, used");
    /* (the alignment is the struct's 16, or more if the device wants the offsets of its buffers aligned to more) */
    CHECK(u.bufferDataSize == 112 && u.bufferAlignment >= 16 && !(u.bufferAlignment & (u.bufferAlignment - 1)) &&
          u.bufferDataType == MTLDataTypeStruct, "reflection: it points to a struct of 112 bytes aligned to 16 or more (%lu, %lu)",
          (unsigned long)u.bufferDataSize, (unsigned long)u.bufferAlignment);
    MTLStructType *st = u.bufferStructType;
    MTLStructMember *mvp = [st memberByName:@"mvp"], *tint = [st memberByName:@"tint"], *count = [st memberByName:@"count"],
                    *weights = [st memberByName:@"weights"];
    CHECK(st.members.count == 4 && mvp && tint && count && weights, "reflection: the struct has its four members by name");
    CHECK(mvp.offset == 0 && mvp.dataType == MTLDataTypeFloat4x4 && tint.offset == 64 && tint.dataType == MTLDataTypeFloat3 &&
          count.offset == 80 && count.dataType == MTLDataTypeInt && weights.offset == 84 && weights.dataType == MTLDataTypeArray,
          "reflection: each at its offset and of its type (float4x4 at 0, float3 at 64, int at 80, an array at 84)");
    CHECK(weights.arrayType.arrayLength == 4 && weights.arrayType.elementType == MTLDataTypeFloat && weights.arrayType.stride == 4,
          "reflection: the array is 4 floats, 4 bytes apart");
    CHECK(unused && unused.index == 3 && !unused.isUsed, "reflection: a buffer argument the vertex function does not read is listed as not used");

    /* the fragment function */
    id<MTLTextureBinding> tex = (id<MTLTextureBinding>)binding_named(rr.fragmentBindings, @"tex"),
                          shadow = (id<MTLTextureBinding>)binding_named(rr.fragmentBindings, @"shadow"),
                          ids = (id<MTLTextureBinding>)binding_named(rr.fragmentBindings, @"ids"),
                          never = (id<MTLTextureBinding>)binding_named(rr.fragmentBindings, @"never");
    id<MTLBinding> smp = binding_named(rr.fragmentBindings, @"smp"), fu = binding_named(rr.fragmentBindings, @"u");
    CHECK(fu && fu.type == MTLBindingTypeBuffer && fu.index == 0 && fu.isUsed, "reflection: the fragment function's buffer argument u, index 0");
    CHECK(tex && tex.type == MTLBindingTypeTexture && tex.index == 2 && tex.textureType == MTLTextureType2D &&
          tex.textureDataType == MTLDataTypeFloat && !tex.isDepthTexture && tex.isUsed,
          "reflection: its texture argument tex: index 2, 2D, float, not a depth texture");
    CHECK(shadow && shadow.index == 3 && shadow.isDepthTexture && shadow.textureType == MTLTextureType2D,
          "reflection: its argument shadow: index 3, a 2D depth texture");
    CHECK(ids && ids.index == 5 && ids.textureType == MTLTextureType2DArray && ids.textureDataType == MTLDataTypeUInt,
          "reflection: its argument ids: index 5, a 2D array of unsigned integers");
    CHECK(never && never.index == 7 && !never.isUsed, "reflection: a texture argument it does not read is listed as not used");
    CHECK(smp && smp.type == MTLBindingTypeSampler && smp.index == 1 && smp.isUsed, "reflection: its sampler argument smp, index 1");
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    /* the older interface to the same */
    MTLArgument *old = nil;
    for (MTLArgument *a in rr.fragmentArguments)
        if ([a.name isEqualToString:@"u"])
            old = a;
    CHECK(old && old.type == MTLArgumentTypeBuffer && old.index == 0 && old.active && old.bufferDataSize == 112 &&
          old.bufferStructType.members.count == 4, "reflection: the older fragmentArguments say the same of u");
#pragma clang diagnostic pop
    refl_record("every.reflection.vertex", describe(rr.vertexBindings));
    refl_record("every.reflection.fragment", describe(rr.fragmentBindings));

    /* the buffers of the vertex descriptor: listed before the function's arguments, one for each buffer slot an
     * attribute names, numbered in the order of the slots */
    id<MTLBufferBinding> vb = (id<MTLBufferBinding>)binding_named(rr.vertexBindings, @"vertexBuffer.0");
    CHECK(vb && vb.type == MTLBindingTypeBuffer && vb.index == 0 && vb.isUsed && !vb.isArgument && vb.access == MTLBindingAccessReadOnly &&
          vb.bufferDataSize == 20 && rr.vertexBindings.firstObject == vb && !binding_named(rr.vertexBindings, @"vertexBuffer.1"),
          "reflection: the vertex descriptor's one buffer is listed first, as vertexBuffer.0: slot 0, used, no argument, as long as "
          "its stride (%lu bytes)", (unsigned long)vb.bufferDataSize);
    vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat3;
    vd.attributes[1].format = MTLVertexFormatFloat2;
    vd.attributes[1].bufferIndex = 30;
    vd.attributes[5].format = MTLVertexFormatFloat4;        /* (an attribute the function does not read) */
    vd.attributes[5].bufferIndex = 9;
    vd.layouts[0].stride = 12;
    vd.layouts[30].stride = 8;
    vd.layouts[30].stepFunction = MTLVertexStepFunctionPerInstance;
    vd.layouts[9].stride = 16;
    pd.vertexDescriptor = vd;
    rr = nil;
    pso = [t->dev newRenderPipelineStateWithDescriptor:pd options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo reflection:&rr
                                                 error:&error];
    NEED(pso && rr, "reflection: a pipeline state whose vertex descriptor names three buffers%s%s", error ? ": " : "",
         error ? error.localizedDescription.UTF8String : "");
    id<MTLBufferBinding> v0 = (id<MTLBufferBinding>)binding_named(rr.vertexBindings, @"vertexBuffer.0"),
                         v1 = (id<MTLBufferBinding>)binding_named(rr.vertexBindings, @"vertexBuffer.1"),
                         v2 = (id<MTLBufferBinding>)binding_named(rr.vertexBindings, @"vertexBuffer.2");
    CHECK(v0 && v0.index == 0 && v0.isUsed && v0.bufferDataSize == 12 && v1 && v1.index == 9 && !v1.isUsed && v1.bufferDataSize == 16 &&
          v2 && v2.index == 30 && v2.isUsed && v2.bufferDataSize == 8 && !binding_named(rr.vertexBindings, @"vertexBuffer.3"),
          "reflection: three buffers in the order of their slots (0, 9, 30), each as long as its stride, the one whose attribute the "
          "function does not read listed as not used");
    refl_record("every.reflection.vertex_buffers", describe(rr.vertexBindings));

    /* a kernel */
    id<MTLComputePipelineState> kernel = [t->dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"refl_kernel"]
                                                                              options:MTLPipelineOptionBindingInfo | MTLPipelineOptionBufferTypeInfo
                                                                           reflection:&cr error:&error];
    NEED(kernel && cr, "reflection: a compute pipeline state and its reflection%s%s", error ? ": " : "",
         error ? error.localizedDescription.UTF8String : "");
    id<MTLTextureBinding> dst = (id<MTLTextureBinding>)binding_named(cr.bindings, @"dst"),
                          env = (id<MTLTextureBinding>)binding_named(cr.bindings, @"env");
    id<MTLBufferBinding> data = (id<MTLBufferBinding>)binding_named(cr.bindings, @"data");
    id<MTLThreadgroupBinding> scratch = (id<MTLThreadgroupBinding>)binding_named(cr.bindings, @"scratch");
    CHECK(dst && dst.index == 0 && dst.access == MTLBindingAccessWriteOnly && dst.textureType == MTLTextureType2D,
          "reflection: the kernel's texture argument dst: index 0, 2D, written only");
    CHECK(env && env.index == 1 && env.textureType == MTLTextureTypeCube && env.access == MTLBindingAccessReadOnly,
          "reflection: its argument env: index 1, a cube, read only");
    CHECK(data && data.index == 0 && data.bufferDataType == MTLDataTypeFloat && data.bufferDataSize == 4 &&
          data.access == MTLBindingAccessReadWrite, "reflection: its buffer argument data: index 0, floats, read and written");
    CHECK(scratch && scratch.type == MTLBindingTypeThreadgroupMemory && scratch.index == 0 && scratch.threadgroupMemoryDataSize == 4 &&
          scratch.threadgroupMemoryAlignment == 4, "reflection: its threadgroup memory scratch: index 0, 4 bytes aligned to 4");
    refl_record("every.reflection.kernel", describe(cr.bindings));

    /* not asked for: none given, and the pipeline state all the same */
    error = nil;
    id<MTLRenderPipelineState> again = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
    CHECK(again != nil, "reflection: the same pipeline state without a reflection");
    return true;
}

/* --- a store action given late ---------------------------------------------------------------------------------- */

static NSString *const g_late_source =
    @GAPS_VS
     "fragment float4 fs_color(VOut in [[stage_in]], constant float4 &color [[buffer(0)]])\n"
     "{\n"
     "    return color;\n"
     "}\n";

enum { LATE_N = 8, LATE_SAMPLES = 4 };

static void late_expect(uint8_t *want, const uint8_t rgba[4])
{
    for (unsigned i = 0; i < LATE_N * LATE_N; i++)
        memcpy(want + 4 * i, rgba, 4);
}

/* A pass over `ms` (cleared to nothing) that draws `color`, whose store action is left unknown and given before
 * the encoder ends. */
static bool late_pass(struct amt *t, id<MTLRenderPipelineState> pso, id<MTLTexture> ms, id<MTLTexture> resolve, const float color[4],
                      MTLStoreAction action, const char *what)
{
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];

    pass.colorAttachments[0].texture = ms;
    pass.colorAttachments[0].resolveTexture = resolve;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionUnknown;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    if (!enc) {
        amt_check(0, "%s: a render encoder for a pass whose store action is not known yet", what);
        return false;
    }
    [enc setRenderPipelineState:pso];
    [enc setFragmentBytes:color length:16 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc setColorStoreAction:action atIndex:0];
    [enc endEncoding];
    return amt_commit_wait(cb, what);
}

/* What `ms` holds, by a pass that loads it and resolves into a texture of its own. */
static NSData *late_resolved(struct amt *t, id<MTLTexture> ms, const char *what)
{
    id<MTLTexture> into = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, LATE_N, LATE_N, MTLTextureUsageRenderTarget);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];

    pass.colorAttachments[0].texture = ms;
    pass.colorAttachments[0].resolveTexture = into;
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    return amt_commit_wait(cb, what) ? amt_read(t, into, 0, 0, 4, what) : nil;
}

static bool every_store_late(struct amt *t)
{
    static const float red[4] = { 1, 0, 0, 1 }, green[4] = { 0, 1, 0, 1 }, blue[4] = { 0, 0, 1, 1 };
    static const uint8_t red8[4] = { 255, 0, 0, 255 }, green8[4] = { 0, 255, 0, 255 }, blue8[4] = { 0, 0, 255, 255 };
    static uint8_t want[LATE_N * LATE_N * 4];
    id<MTLLibrary> lib = amt_library(t, g_late_source, "store_late");
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    NSError *error = nil;

    if (!lib)
        return false;
    if (![t->dev supportsTextureSampleCount:LATE_SAMPLES]) {
        amt_skip("store_late: the device has no textures of %d samples", LATE_SAMPLES);
        return true;
    }
    pd.vertexFunction = [lib newFunctionWithName:@"gaps_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_color"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    id<MTLRenderPipelineState> one = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
    pd.rasterSampleCount = LATE_SAMPLES;
    id<MTLRenderPipelineState> many = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
    id<MTLTexture> plain = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, LATE_N, LATE_N, MTLTextureUsageRenderTarget);
    id<MTLTexture> ms = gaps_texture(t, MTLTextureType2DMultisample, MTLPixelFormatRGBA8Unorm, LATE_N, LATE_N, 1, LATE_SAMPLES,
                                     MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    id<MTLTexture> resolve = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, LATE_N, LATE_N, MTLTextureUsageRenderTarget);
    NEED(one && many && plain && ms && resolve, "store_late: the two pipeline states and the three textures");

    /* a plain target: "store", given late */
    if (late_pass(t, one, plain, nil, red, MTLStoreActionStore, "store_late.store")) {
        late_expect(want, red8);
        gaps_same_u8(amt_read(t, plain, 0, 0, 4, "store_late.store"), want, sizeof(want), 0, "every.store_late.store",
                     "store_late.store: a pass whose store action is given as Store before the encoder ends keeps what was drawn");
    }
    /* multisampled: "resolve", given late */
    if (late_pass(t, many, ms, resolve, green, MTLStoreActionMultisampleResolve, "store_late.resolve")) {
        late_expect(want, green8);
        gaps_same_u8(amt_read(t, resolve, 0, 0, 4, "store_late.resolve"), want, sizeof(want), 0, "every.store_late.resolve",
                     "store_late.resolve: given as MultisampleResolve, the resolve texture has what was drawn");
    }
    /* "store and resolve", given late: the resolve texture has it, and so has the multisampled one */
    if (late_pass(t, many, ms, resolve, blue, MTLStoreActionStoreAndMultisampleResolve, "store_late.both")) {
        late_expect(want, blue8);
        gaps_same_u8(amt_read(t, resolve, 0, 0, 4, "store_late.both"), want, sizeof(want), 0, "every.store_late.both.resolved",
                     "store_late.both: given as StoreAndMultisampleResolve, the resolve texture has what was drawn");
        gaps_same_u8(late_resolved(t, ms, "store_late.both"), want, sizeof(want), 0, "every.store_late.both.stored",
                     "store_late.both: and the multisampled texture kept it");
    }
    /* (with a resolve texture named, Metal takes only the two resolving actions late: its validation says so) */

    /* depth: "store", given late; a second pass draws only where the depth it loads lets it */
    MTLRenderPipelineDescriptor *dp = [MTLRenderPipelineDescriptor new];
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    dp.vertexFunction = pd.vertexFunction;
    dp.fragmentFunction = pd.fragmentFunction;
    dp.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    dp.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> with_depth = [t->dev newRenderPipelineStateWithDescriptor:dp error:&error];
    id<MTLTexture> depth = amt_texture2d(t, MTLPixelFormatDepth32Float, LATE_N, LATE_N, MTLTextureUsageRenderTarget);
    dd.depthCompareFunction = MTLCompareFunctionAlways;
    dd.depthWriteEnabled = YES;
    id<MTLDepthStencilState> write = [t->dev newDepthStencilStateWithDescriptor:dd];
    dd.depthCompareFunction = MTLCompareFunctionEqual;
    dd.depthWriteEnabled = NO;
    id<MTLDepthStencilState> equal = [t->dev newDepthStencilStateWithDescriptor:dd];
    NEED(with_depth && depth && write && equal, "store_late.depth: a pipeline state with depth, a depth texture and two depth-stencil states");
    for (int second = 0; second < 2; second++) {
        MTLRenderPassDescriptor *pass = amt_pass(plain, 0, 0, 0, 0);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = second ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.depthAttachment.clearDepth = 1.0;
        pass.depthAttachment.storeAction = second ? MTLStoreActionDontCare : MTLStoreActionUnknown;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:with_depth];
        [enc setDepthStencilState:second ? equal : write];
        /* the first pass writes depth 0 (the triangle's) on the left half only; the second draws where depth is 0 */
        if (!second)
            [enc setScissorRect:(MTLScissorRect){ 0, 0, LATE_N / 2, LATE_N }];
        [enc setFragmentBytes:second ? green : red length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        if (!second)
            [enc setDepthStoreAction:MTLStoreActionStore];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "store_late.depth"))
            return true;
    }
    for (unsigned y = 0; y < LATE_N; y++)
        for (unsigned x = 0; x < LATE_N; x++)
            memcpy(want + 4 * (y * LATE_N + x), x < LATE_N / 2 ? green8 : (const uint8_t[]){ 0, 0, 0, 0 }, 4);
    gaps_same_u8(amt_read(t, plain, 0, 0, 4, "store_late.depth"), want, sizeof(want), 0, "every.store_late.depth",
                 "store_late.depth: a depth attachment's store action given as Store before the encoder ends: the next pass tests against it");
    return true;
}

/* --- what the shading language has in every family ------------------------------------------------------------- */

static NSString *const g_lang_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void k_lang(texture2d<float> tex [[texture(0)]], device uint *out [[buffer(0)]], uint2 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    uint i = gid.y * 8 + gid.x;\n"
     "    uint v = i * 2654435761u + 12345u;\n"
     "    int s = int(v);\n"
     "    ushort2 at = ushort2(gid);\n"
     "    float4 texel = tex.read(at);\n"
     "    simdgroup_barrier(mem_flags::mem_none);\n"
     "    out[i * 6] = reverse_bits(v);\n"
     "    out[i * 6 + 1] = extract_bits(v, 5u, 9u);\n"
     "    out[i * 6 + 2] = uint(extract_bits(s, 5u, 9u));\n"
     "    out[i * 6 + 3] = insert_bits(v, 0x155u, 7u, 9u);\n"
     "    out[i * 6 + 4] = uint(texel.r * 255.0 + 0.5) | uint(texel.g * 255.0 + 0.5) << 8 | uint(texel.b * 255.0 + 0.5) << 16;\n"
     "    uniform<uint> same = make_uniform(77u);\n"
     "    out[i * 6 + 5] = same + i;\n"
     "}\n";

static uint32_t reverse32(uint32_t v)
{
    uint32_t r = 0;

    for (int i = 0; i < 32; i++)
        r |= (v >> i & 1) << (31 - i);
    return r;
}

static bool every_language(struct amt *t)
{
    enum { N = 8 };
    static uint8_t texels[N * N * 4];
    static uint32_t want[N * N * 6];
    id<MTLLibrary> lib = amt_library(t, g_lang_source, "language");
    id<MTLComputePipelineState> pso = amt_compute_pipeline(t, lib, @"k_lang", "language");
    id<MTLTexture> tex = gaps_texture(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    id<MTLBuffer> out = [t->dev newBufferWithLength:sizeof(want) options:MTLResourceStorageModeShared];

    NEED(pso && tex && out, "language: a pipeline state, a texture and a buffer");
    for (unsigned i = 0; i < N * N; i++) {
        texels[4 * i] = (uint8_t)(i * 3 + 1), texels[4 * i + 1] = (uint8_t)(255 - i * 2), texels[4 * i + 2] = (uint8_t)(i ^ 0x55), texels[4 * i + 3] = 255;
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0 withBytes:texels bytesPerRow:4 * N];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setTexture:tex atIndex:0];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(N / 4, N / 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "language"))
        return false;
    for (uint32_t i = 0; i < N * N; i++) {
        const uint32_t v = i * 2654435761u + 12345u;

        want[i * 6] = reverse32(v);
        want[i * 6 + 1] = v >> 5 & 0x1ff;
        want[i * 6 + 2] = (uint32_t)((int32_t)(v << 18) >> 23);         /* 9 bits from bit 5, with their sign */
        want[i * 6 + 3] = (v & ~(0x1ffu << 7)) | (0x155u << 7);
        want[i * 6 + 4] = texels[4 * i] | (uint32_t)texels[4 * i + 1] << 8 | (uint32_t)texels[4 * i + 2] << 16;
        want[i * 6 + 5] = 77 + i;
    }
    const uint32_t *got = out.contents;
    static const char *const what[6] = { "reverse_bits", "extract_bits of an unsigned value", "extract_bits of a signed value", "insert_bits",
                                         "a texture read at coordinates of 16 bits (ushort2)", "a value of the uniform type" };
    for (int k = 0; k < 6; k++) {
        size_t bad = 0;

        for (uint32_t i = 0; i < N * N; i++)
            bad += got[i * 6 + (uint32_t)k] != want[i * 6 + (uint32_t)k];
        CHECK(!bad, "language: %s, in %d threads (%zu wrong)", what[k], N * N, bad);
    }
    amt_record("every.language", 'B', 0, got, sizeof(want));
    return true;
}

/* --- a copy between multisampled textures ----------------------------------------------------------------------- */

static bool every_msaa_blit(struct amt *t)
{
    static const float color[4] = { 0.25f, 0.5f, 0.75f, 1.0f };
    static uint8_t want[LATE_N * LATE_N * 4];
    id<MTLLibrary> lib = amt_library(t, g_late_source, "msaa_blit");
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    NSError *error = nil;

    if (!lib)
        return false;
    if (![t->dev supportsTextureSampleCount:LATE_SAMPLES]) {
        amt_skip("msaa_blit: the device has no textures of %d samples", LATE_SAMPLES);
        return true;
    }
    pd.vertexFunction = [lib newFunctionWithName:@"gaps_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_color"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pd.rasterSampleCount = LATE_SAMPLES;
    id<MTLRenderPipelineState> pso = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
    id<MTLTexture> a = gaps_texture(t, MTLTextureType2DMultisample, MTLPixelFormatRGBA8Unorm, LATE_N, LATE_N, 1, LATE_SAMPLES,
                                    MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    id<MTLTexture> b = gaps_texture(t, MTLTextureType2DMultisample, MTLPixelFormatRGBA8Unorm, LATE_N, LATE_N, 1, LATE_SAMPLES,
                                    MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    NEED(pso && a && b, "msaa_blit: a pipeline state and two textures of %d samples", LATE_SAMPLES);
    /* the left half of `a` is drawn, the right half stays cleared; then all of it is copied into `b` */
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    pass.colorAttachments[0].texture = a;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 1, 0, 1);
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pso];
    [enc setScissorRect:(MTLScissorRect){ 0, 0, LATE_N / 2, LATE_N }];
    [enc setFragmentBytes:color length:16 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    [blit copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(LATE_N, LATE_N, 1)
                toTexture:b destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    if (!amt_commit_wait(cb, "msaa_blit"))
        return false;
    for (unsigned y = 0; y < LATE_N; y++)
        for (unsigned x = 0; x < LATE_N; x++)
            memcpy(want + 4 * (y * LATE_N + x), x < LATE_N / 2 ? (const uint8_t[]){ 64, 128, 191, 255 } : (const uint8_t[]){ 255, 255, 0, 255 }, 4);
    gaps_same_u8(late_resolved(t, b, "msaa_blit"), want, sizeof(want), 1, "every.msaa_blit",
                 "msaa_blit: a multisampled texture copied into another holds the same picture");
    return true;
}

/* --- visibility results ------------------------------------------------------------------------------------------ */

static NSString *const g_vis_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "vertex float4 vis_vs(uint vid [[vertex_id]], constant float &z [[buffer(0)]])\n"
     "{\n"
     "    float2 p = float2(float((vid << 1) & 2), float(vid & 2));\n"
     "    return float4(p * 2.0 - 1.0, z, 1.0);\n"
     "}\n"
     "fragment float4 vis_fs()\n"
     "{\n"
     "    return float4(1.0);\n"
     "}\n";

/* Draws at several depths against a depth of 0.8 that is not written: counted, asked "any?", and not looked at. */
static bool every_visibility(struct amt *t)
{
    enum { N = 8 };
    static const float near = 0.5f, behind = 0.9f, nearer = 0.1f;
    id<MTLLibrary> lib = amt_library(t, g_vis_source, "visibility");
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
    NSError *error = nil;

    if (!lib)
        return false;
    pd.vertexFunction = [lib newFunctionWithName:@"vis_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"vis_fs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    id<MTLRenderPipelineState> pso = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
    dd.depthCompareFunction = MTLCompareFunctionLess;
    dd.depthWriteEnabled = NO;
    id<MTLDepthStencilState> dss = [t->dev newDepthStencilStateWithDescriptor:dd];
    id<MTLTexture> color = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, N, N, MTLTextureUsageRenderTarget);
    id<MTLTexture> depth = amt_texture2d(t, MTLPixelFormatDepth32Float, N, N, MTLTextureUsageRenderTarget);
    id<MTLBuffer> results = [t->dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    NEED(pso && dss && color && depth && results, "visibility: a pipeline state, a depth-stencil state, two targets and a buffer for the results");
    memset(results.contents, 0xaa, 64);

    MTLRenderPassDescriptor *pass = amt_pass(color, 0, 0, 0, 1);
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionDontCare;
    pass.depthAttachment.clearDepth = 0.8;
    pass.visibilityResultBuffer = results;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
    NEED(enc, "visibility: a render encoder for a pass with a visibility result buffer");
    [enc setRenderPipelineState:pso];
    [enc setDepthStencilState:dss];
    /* 0: counted, the whole target in front of what is there */
    [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
    [enc setVertexBytes:&near length:4 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    /* 8: "any?", behind what is there */
    [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:8];
    [enc setVertexBytes:&behind length:4 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    /* 16: counted, 3 x 2 pixels in front, twice */
    [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:16];
    [enc setScissorRect:(MTLScissorRect){ 2, 3, 3, 2 }];
    [enc setVertexBytes:&nearer length:4 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    /* 24: "any?", in front */
    [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:24];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    /* not looked at */
    [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    /* 40: counted, behind */
    [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:40];
    [enc setVertexBytes:&behind length:4 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "visibility"))
        return false;
    const uint64_t *r = results.contents;
    CHECK(r[0] == N * N, "visibility: a draw over the whole target in front of the depth that is there is counted as %d samples (%llu)",
          N * N, r[0]);
    CHECK(r[1] == 0, "visibility: asked whether any sample of a draw behind it passed: none (%llu)", r[1]);
    CHECK(r[2] == 12, "visibility: two draws of 3 x 2 pixels in front are counted as 12 samples (%llu)", r[2]);
    CHECK(r[3] != 0, "visibility: asked whether any sample of a draw in front passed: yes (%llu)", r[3]);
    CHECK(r[5] == 0, "visibility: a draw behind is counted as no sample (%llu)", r[5]);
    const uint64_t exact[4] = { r[0], r[1], r[2], r[5] };
    amt_record("every.visibility", 'B', 0, exact, sizeof(exact));
    return true;
}

/* --- heaps ------------------------------------------------------------------------------------------------------ */

static uint8_t heap_byte_of(struct amt *t, id<MTLBuffer> private_buffer, NSUInteger at)
{
    id<MTLBuffer> see = [t->dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

    [blit copyFromBuffer:private_buffer sourceOffset:at toBuffer:see destinationOffset:0 size:1];
    [blit endEncoding];
    return amt_commit_wait(cb, "heap") ? *(const uint8_t *)see.contents : 0;
}

static void heap_fill(struct amt *t, id<MTLBuffer> buffer, uint8_t value)
{
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

    [blit fillBuffer:buffer range:NSMakeRange(0, buffer.length) value:value];
    [blit endEncoding];
    amt_commit_wait(cb, "heap");
}

static bool every_heap(struct amt *t)
{
    enum { LEN = 20000, N = 16 };
    static uint8_t want[N * N * 4];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:N height:N mipmapped:NO];
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];

    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    const MTLSizeAndAlign bs = [t->dev heapBufferSizeAndAlignWithLength:LEN options:MTLResourceStorageModePrivate];
    const MTLSizeAndAlign ts = [t->dev heapTextureSizeAndAlignWithDescriptor:td];
    CHECK(bs.size >= LEN && bs.align && !(bs.align & (bs.align - 1)), "heap: a buffer of %d bytes needs %lu bytes of a heap, aligned to %lu",
          LEN, (unsigned long)bs.size, (unsigned long)bs.align);
    CHECK(ts.size >= N * N * 4 && ts.align && !(ts.align & (ts.align - 1)), "heap: a texture of %d x %d RGBA8 needs %lu bytes, aligned to %lu",
          N, N, (unsigned long)ts.size, (unsigned long)ts.align);
    if (!bs.size || !ts.size || !bs.align || !ts.align)
        return false;
    /* room for two buffers and two textures, each at its alignment */
    const NSUInteger align = MAX(bs.align, ts.align);
    const NSUInteger one_b = (bs.size + align - 1) / align * align, one_t = (ts.size + align - 1) / align * align;
    hd.size = 2 * one_b + 2 * one_t;
    hd.storageMode = MTLStorageModePrivate;
    hd.type = MTLHeapTypeAutomatic;
    id<MTLHeap> heap = [t->dev newHeapWithDescriptor:hd];
    NEED(heap, "heap: a heap of %lu bytes, private storage", (unsigned long)hd.size);
    CHECK(heap.size >= hd.size && heap.usedSize == 0 && heap.storageMode == MTLStorageModePrivate && heap.type == MTLHeapTypeAutomatic,
          "heap: it says its size (%lu), that nothing of it is used, its storage mode and its kind", (unsigned long)heap.size);
    CHECK([heap maxAvailableSizeWithAlignment:align] >= hd.size, "heap: all of it is available");

    id<MTLBuffer> a = [heap newBufferWithLength:LEN options:MTLResourceStorageModePrivate];
    id<MTLBuffer> b = [heap newBufferWithLength:LEN options:MTLResourceStorageModePrivate];
    NEED(a && b, "heap: two buffers of %d bytes from it", LEN);
    CHECK(a.heap == heap && b.heap == heap && a.length == LEN && a.storageMode == MTLStorageModePrivate, "heap: each says the heap it is of");
    CHECK(heap.usedSize >= 2 * LEN && heap.usedSize <= heap.size, "heap: %lu bytes of it are used now", (unsigned long)heap.usedSize);
    heap_fill(t, a, 0x3c);
    heap_fill(t, b, 0xc3);
    CHECK(heap_byte_of(t, a, 0) == 0x3c && heap_byte_of(t, a, LEN - 1) == 0x3c && heap_byte_of(t, b, 0) == 0xc3 &&
          heap_byte_of(t, b, LEN - 1) == 0xc3, "heap: each buffer holds what was written into it, from its first byte to its last");

    id<MTLTexture> tex = [heap newTextureWithDescriptor:td], tex2 = [heap newTextureWithDescriptor:td];
    NEED(tex && tex2, "heap: two textures from it");
    CHECK(tex.heap == heap && tex.width == N && tex.storageMode == MTLStorageModePrivate, "heap: a texture says the heap it is of");
    for (int k = 0; k < 2; k++) {
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [[cb renderCommandEncoderWithDescriptor:amt_pass(k ? tex2 : tex, k ? 0.2 : 0.8, 0.4, k ? 0.8 : 0.2, 1)] endEncoding];
        amt_commit_wait(cb, "heap");
    }
    for (unsigned i = 0; i < N * N; i++)
        memcpy(want + 4 * i, (const uint8_t[]){ 204, 102, 51, 255 }, 4);
    gaps_same_u8(amt_read(t, tex, 0, 0, 4, "heap"), want, sizeof(want), 0, "every.heap.texture", "heap: a texture of the heap holds what was drawn into it");
    for (unsigned i = 0; i < N * N; i++)
        memcpy(want + 4 * i, (const uint8_t[]){ 51, 102, 204, 255 }, 4);
    gaps_same_u8(amt_read(t, tex2, 0, 0, 4, "heap"), want, sizeof(want), 0, "every.heap.texture2", "heap: and the second its own");
    CHECK(heap_byte_of(t, a, 7) == 0x3c && heap_byte_of(t, b, LEN - 3) == 0xc3, "heap: the buffers are as they were (the textures lie elsewhere)");

    /* more than is left: nil; and what one resource gives back is there again */
    const NSUInteger used = heap.usedSize;
    id<MTLBuffer> too_much = [heap newBufferWithLength:hd.size options:MTLResourceStorageModePrivate];
    CHECK(!too_much, "heap: a buffer of the heap's whole size, with the heap in use, is nil");
    @autoreleasepool {
        a = nil;
    }
    CHECK(heap.usedSize < used, "heap: with a buffer gone, less of the heap is used (%lu, was %lu)", (unsigned long)heap.usedSize, (unsigned long)used);
    id<MTLBuffer> c = [heap newBufferWithLength:LEN options:MTLResourceStorageModePrivate];
    CHECK(c != nil, "heap: and a buffer of the same size fits again");

    /* a placement heap: the program says where each resource lies */
    hd.type = MTLHeapTypePlacement;
    id<MTLHeap> placed = [t->dev newHeapWithDescriptor:hd];
    CHECK(placed != nil && placed.type == MTLHeapTypePlacement, "heap.placement: a placement heap of the same size");
    if (placed) {
        id<MTLBuffer> p0 = [placed newBufferWithLength:LEN options:MTLResourceStorageModePrivate offset:0];
        id<MTLBuffer> p1 = [placed newBufferWithLength:LEN options:MTLResourceStorageModePrivate offset:one_b];
        id<MTLTexture> pt = [placed newTextureWithDescriptor:td offset:2 * one_b];

        NEED(p0 && p1 && pt, "heap.placement: two buffers and a texture at offsets 0, %lu and %lu", (unsigned long)one_b, (unsigned long)(2 * one_b));
        CHECK(p0.heapOffset == 0 && p1.heapOffset == one_b && pt.heapOffset == 2 * one_b && p1.heap == placed,
              "heap.placement: each says the offset it was placed at");
        heap_fill(t, p0, 0x5a);
        heap_fill(t, p1, 0xa5);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:amt_pass(pt, 1, 1, 0, 1)] endEncoding];
        amt_commit_wait(cb, "heap.placement");
        for (unsigned i = 0; i < N * N; i++)
            memcpy(want + 4 * i, (const uint8_t[]){ 255, 255, 0, 255 }, 4);
        gaps_same_u8(amt_read(t, pt, 0, 0, 4, "heap.placement"), want, sizeof(want), 0, "every.heap.placement.texture",
                     "heap.placement: the texture holds what was drawn into it");
        CHECK(heap_byte_of(t, p0, LEN - 1) == 0x5a && heap_byte_of(t, p1, 0) == 0xa5 && heap_byte_of(t, p1, LEN - 1) == 0xa5,
              "heap.placement: and each buffer what was written into it");
    }
    return true;
}

/* --- programmable sample positions ------------------------------------------------------------------------------ */

static NSString *const g_edge_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "vertex float4 corner_vs(uint vid [[vertex_id]], constant float4 *corners [[buffer(0)]])\n"
     "{\n"
     "    return corners[vid];\n"
     "}\n"
     "fragment float4 white_fs()\n"
     "{\n"
     "    return float4(1.0);\n"
     "}\n";

/* A white quad whose right edge cuts column 5 in the middle: how much of that column is white is how many of its
 * samples lie left of the middle. */
static bool every_sample_positions(struct amt *t)
{
    enum { W = 8, H = 4, SAMPLES = 4 };
    static const float corners[4][4] = { { -1, -1, 0, 1 }, { 0.375f, -1, 0, 1 }, { -1, 1, 0, 1 }, { 0.375f, 1, 0, 1 } };
    static const struct { const char *name; float x[SAMPLES]; int covered; } sets[] = {
        { "left", { 0.0625f, 0.25f, 0.375f, 0.4375f }, 4 },
        { "right", { 0.5625f, 0.625f, 0.75f, 0.9375f }, 0 },
        { "half", { 0.125f, 0.875f, 0.3125f, 0.6875f }, 2 },
        { "one", { 0.75f, 0.5625f, 0.25f, 0.9375f }, 1 },
    };
    static uint8_t want[W * H * 4];
    id<MTLLibrary> lib = amt_library(t, g_edge_source, "sample_positions");
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    NSError *error = nil;

    if (!lib)
        return false;
    if (!t->dev.areProgrammableSamplePositionsSupported || ![t->dev supportsTextureSampleCount:SAMPLES]) {
        amt_skip("sample_positions: the device says it has no programmable sample positions (areProgrammableSamplePositionsSupported)");
        return true;
    }
    pd.vertexFunction = [lib newFunctionWithName:@"corner_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"white_fs"];
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    pd.rasterSampleCount = SAMPLES;
    id<MTLRenderPipelineState> pso = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
    id<MTLTexture> ms = gaps_texture(t, MTLTextureType2DMultisample, MTLPixelFormatRGBA8Unorm, W, H, 1, SAMPLES, MTLTextureUsageRenderTarget,
                                     MTLStorageModePrivate);
    id<MTLTexture> resolved = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget);
    NEED(pso && ms && resolved, "sample_positions: a pipeline state, a texture of %d samples and one to resolve to", SAMPLES);
    for (unsigned k = 0; k < sizeof(sets) / sizeof(sets[0]); k++) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        MTLSamplePosition where[SAMPLES], back[SAMPLES];
        char record[64];

        for (int s = 0; s < SAMPLES; s++)
            where[s] = MTLSamplePositionMake(sets[k].x[s], 0.0625f + 0.25f * (float)s);
        pass.colorAttachments[0].texture = ms;
        pass.colorAttachments[0].resolveTexture = resolved;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        [pass setSamplePositions:where count:SAMPLES];
        memset(back, 0, sizeof(back));
        const NSUInteger n = [pass getSamplePositions:back count:SAMPLES];
        CHECK(n == SAMPLES && !memcmp(back, where, sizeof(where)), "sample_positions.%s: the pass gives back the positions it was given",
              sets[k].name);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pso];
        [enc setVertexBytes:corners length:sizeof(corners) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "sample_positions"))
            continue;
        for (unsigned y = 0; y < H; y++) {
            for (unsigned x = 0; x < W; x++) {
                const uint8_t v = x < 5 ? 255 : x > 5 ? 0 : (uint8_t)lround(255.0 * sets[k].covered / SAMPLES);

                memcpy(want + 4 * (y * W + x), (const uint8_t[]){ v, v, v, 255 }, 4);
            }
        }
        snprintf(record, sizeof(record), "every.sample_positions.%s", sets[k].name);
        gaps_same_u8(amt_read(t, resolved, 0, 0, 4, "sample_positions"), want, sizeof(want), 1, record,
                     "sample_positions.%s: with %d of its %d samples placed left of the edge, the column the edge cuts is %d/%d white",
                     sets[k].name, sets[k].covered, SAMPLES, sets[k].covered, SAMPLES);
    }
    return true;
}

/* --- a texture on a buffer's memory ------------------------------------------------------------------------------ */

static NSString *const g_plain_source =
    @GAPS_VS
     "fragment float4 fs_plain(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
     "{\n"
     "    return tex.sample(smp, in.uv);\n"
     "}\n"
     "fragment float4 fs_fill(VOut in [[stage_in]], constant float4 &color [[buffer(0)]])\n"
     "{\n"
     "    return color;\n"
     "}\n";

static bool every_linear_texture(struct amt *t)
{
    enum { W = 8, H = 4 };
    static const float color[4] = { 0.2f, 0.4f, 0.6f, 0.8f };
    static uint8_t want[W * H * 4];
    const NSUInteger align = [t->dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA8Unorm];
    id<MTLLibrary> lib = amt_library(t, g_plain_source, "linear_texture");
    id<MTLRenderPipelineState> sample = amt_pipeline(t, lib, @"gaps_vs", @"fs_plain", MTLPixelFormatRGBA8Unorm, nil, "linear_texture"),
                               fill = amt_pipeline(t, lib, @"gaps_vs", @"fs_fill", MTLPixelFormatRGBA8Unorm, nil, "linear_texture");
    id<MTLSamplerState> smp = gaps_sampler(t, MTLSamplerMinMagFilterNearest, false);
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:H mipmapped:NO];

    CHECK(align && !(align & (align - 1)), "linear_texture: the device names an alignment for a texture on a buffer's memory (%lu)",
          (unsigned long)align);
    NEED(sample && fill && smp && target && align, "linear_texture: the pipeline states, a sampler state and a target");
    /* rows longer than the texture's, and the texture not at the buffer's beginning */
    const NSUInteger row = (W * 4 + 8 + align - 1) / align * align, offset = 2 * align;
    id<MTLBuffer> buffer = [t->dev newBufferWithLength:offset + row * H + 64 options:MTLResourceStorageModeShared];
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    td.storageMode = buffer.storageMode;
    id<MTLTexture> tex = [buffer newTextureWithDescriptor:td offset:offset bytesPerRow:row];
    NEED(buffer && tex, "linear_texture: a texture of %d x %d on a buffer's memory, %lu bytes in, with rows of %lu bytes", W, H,
         (unsigned long)offset, (unsigned long)row);
    CHECK(tex.buffer == buffer && tex.bufferOffset == offset && tex.bufferBytesPerRow == row && tex.width == W && tex.height == H,
          "linear_texture: it says its buffer, its offset and its row length");
    /* the buffer's bytes are the texture's texels */
    uint8_t *bytes = buffer.contents;
    memset(bytes, 0x77, buffer.length);
    for (unsigned y = 0; y < H; y++) {
        for (unsigned x = 0; x < W; x++) {
            const uint8_t texel[4] = { (uint8_t)(x * 31 + 3), (uint8_t)(y * 60 + 9), (uint8_t)(x * y + 17), 255 };

            memcpy(bytes + offset + y * row + x * 4, texel, 4);
            memcpy(want + 4 * (y * W + x), texel, 4);
        }
    }
    NSData *got = gaps_draw(t, sample, target, 4, ^(id<MTLRenderCommandEncoder> enc) {
        [enc setFragmentTexture:tex atIndex:0];
        [enc setFragmentSamplerState:smp atIndex:0];
    }, "linear_texture");
    gaps_same_u8(got, want, sizeof(want), 0, "every.linear_texture.sampled", "linear_texture: a shader samples what the CPU wrote into the buffer");
    /* drawn into: the buffer's bytes are the picture, and the bytes between the rows are as they were */
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(tex, 0, 0, 0, 0)];
    [enc setRenderPipelineState:fill];
    [enc setFragmentBytes:color length:16 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "linear_texture"))
        return false;
    size_t bad = 0, touched = 0;
    for (unsigned y = 0; y < H; y++) {
        for (unsigned x = 0; x < W; x++)
            bad += amt_diff_u8(bytes + offset + y * row + x * 4, (const uint8_t[]){ 51, 102, 153, 204 }, 4, 1, NULL) != 0;
        for (NSUInteger i = W * 4; i < row && y + 1 < H; i++)
            touched += bytes[offset + y * row + i] != 0x77;
    }
    for (NSUInteger i = 0; i < offset; i++)
        touched += bytes[i] != 0x77;
    CHECK(!bad, "linear_texture: after a pass drew into the texture, the buffer's bytes are the picture (%zu of %d texels wrong)", bad, W * H);
    CHECK(!touched, "linear_texture: and the bytes before the texture and between its rows are as they were (%zu changed)", touched);
    return true;
}

/* --- a texture on an IOSurface ------------------------------------------------------------------------------------ */

static bool every_iosurface(struct amt *t)
{
    enum { W = 12, H = 6 };
    static const float color[4] = { 0.2f, 0.4f, 0.6f, 0.8f };
    static uint8_t want[W * H * 4];
    id<MTLLibrary> lib = amt_library(t, g_plain_source, "iosurface");
    id<MTLRenderPipelineState> sample = amt_pipeline(t, lib, @"gaps_vs", @"fs_plain", MTLPixelFormatRGBA8Unorm, nil, "iosurface"),
                               fill = amt_pipeline(t, lib, @"gaps_vs", @"fs_fill", MTLPixelFormatBGRA8Unorm, nil, "iosurface");
    id<MTLSamplerState> smp = gaps_sampler(t, MTLSamplerMinMagFilterNearest, false);
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    /* a surface of 32-bit BGRA whose rows are longer than its pixels */
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth : @(W), (id)kIOSurfaceHeight : @(H), (id)kIOSurfaceBytesPerElement : @4, (id)kIOSurfaceBytesPerRow : @(W * 4 + 16),
        (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA') });

    NEED(sample && fill && smp && target && surface, "iosurface: the pipeline states, a sampler state, a target and an IOSurface of %d x %d", W, H);
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td iosurface:surface plane:0];
    CHECK(tex != nil, "iosurface: a texture on the surface");
    if (!tex) {
        CFRelease(surface);
        return false;
    }
    CHECK(tex.iosurface == surface && tex.iosurfacePlane == 0 && tex.width == W && tex.height == H, "iosurface: it says its surface and plane");
    /* what the CPU writes into the surface, a shader samples (the surface is BGRA: the shader sees red where red is) */
    const size_t row = IOSurfaceGetBytesPerRow(surface);
    IOSurfaceLock(surface, 0, NULL);
    uint8_t *base = IOSurfaceGetBaseAddress(surface);
    for (unsigned y = 0; y < H; y++) {
        for (unsigned x = 0; x < W; x++) {
            const uint8_t rgba[4] = { (uint8_t)(x * 20 + 5), (uint8_t)(y * 40 + 7), (uint8_t)(x * y + 11), 255 };

            memcpy(base + y * row + x * 4, (const uint8_t[]){ rgba[2], rgba[1], rgba[0], rgba[3] }, 4);
            memcpy(want + 4 * (y * W + x), rgba, 4);
        }
    }
    IOSurfaceUnlock(surface, 0, NULL);
    NSData *got = gaps_draw(t, sample, target, 4, ^(id<MTLRenderCommandEncoder> enc) {
        [enc setFragmentTexture:tex atIndex:0];
        [enc setFragmentSamplerState:smp atIndex:0];
    }, "iosurface");
    gaps_same_u8(got, want, sizeof(want), 0, "every.iosurface.sampled", "iosurface: a shader samples what the CPU wrote into the surface");
    /* drawn into: when the command buffer has completed, the surface's bytes are the picture */
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(tex, 0, 0, 0, 0)];
    [enc setRenderPipelineState:fill];
    [enc setFragmentBytes:color length:16 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (amt_commit_wait(cb, "iosurface")) {
        size_t bad = 0;

        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
        base = IOSurfaceGetBaseAddress(surface);
        for (unsigned y = 0; y < H; y++)
            for (unsigned x = 0; x < W; x++)
                bad += amt_diff_u8(base + y * row + x * 4, (const uint8_t[]){ 153, 102, 51, 204 }, 4, 1, NULL) != 0;
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
        CHECK(!bad, "iosurface: after a pass drew into the texture and its command buffer completed, the surface's bytes are the picture "
              "(%zu of %d pixels wrong)", bad, W * H);
    }
    /* two textures on one surface are one picture: what a pass draws into the first, a copy later in the same
     * command buffer reads from the second (Core Image does this with its own surfaces) */
    {
        static uint8_t cleared[W * H * 4];
        MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        id<MTLTexture> copy = amt_texture2d(t, MTLPixelFormatBGRA8Unorm, W, H, MTLTextureUsageShaderRead);

        rd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> second = [t->dev newTextureWithDescriptor:rd iosurface:surface plane:0];
        CHECK(second != nil && copy != nil && second.iosurface == surface, "iosurface: a second texture on the same surface");
        if (second && copy) {
            id<MTLCommandBuffer> cb2 = [t->queue commandBuffer];
            id<MTLBlitCommandEncoder> blit;

            [[cb2 renderCommandEncoderWithDescriptor:amt_pass(tex, 1.0, 0.5, 0.25, 1.0)] endEncoding];
            blit = [cb2 blitCommandEncoder];
            [blit copyFromTexture:second sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                        toTexture:copy destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [blit endEncoding];
            if (amt_commit_wait(cb2, "iosurface")) {
                for (unsigned i = 0; i < W * H; i++)
                    cleared[4 * i] = 64, cleared[4 * i + 1] = 128, cleared[4 * i + 2] = 255, cleared[4 * i + 3] = 255;     /* (BGRA) */
                gaps_same_u8(amt_read(t, copy, 0, 0, 4, "iosurface"), cleared, sizeof(cleared), 1, "every.iosurface.second",
                             "iosurface: what a pass drew through the first texture, a copy in the same command buffer reads through the second");
            }
        }
    }
    CFRelease(surface);
    return true;
}

/* --- arrays of textures as one argument -------------------------------------------------------------------------- */

static NSString *const g_array_source =
    @GAPS_VS
     "fragment float4 fs_pick(VOut in [[stage_in]], array<texture2d<float>, 4> texs [[texture(2)]], sampler smp [[sampler(0)]],\n"
     "                        constant uint &pick [[buffer(0)]])\n"
     "{\n"
     "    return texs[pick].sample(smp, in.uv);\n"
     "}\n"
     "kernel void k_spread(array<texture2d<float, access::write>, 3> dst [[texture(4)]], array<texture2d<float>, 2> src [[texture(1)]],\n"
     "                     device uint *which [[buffer(0)]], uint2 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    which[gid.y * 6 + gid.x] = gid.x % 3 | (gid.y & 1) << 8;\n"
     "    dst[gid.x % 3].write(src[gid.y & 1].read(uint2(0)), gid);\n"
     "}\n";

static id<MTLTexture> solid(struct amt *t, const uint8_t rgba[4])
{
    id<MTLTexture> tex = gaps_texture(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 2, 2, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    uint8_t texels[16];

    for (int i = 0; i < 4; i++)
        memcpy(texels + 4 * i, rgba, 4);
    [tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texels bytesPerRow:8];
    return tex;
}

static bool every_texture_array(struct amt *t)
{
    enum { N = 8, KN = 6 };
    static const uint8_t colors[4][4] = { { 250, 10, 20, 255 }, { 30, 240, 40, 255 }, { 50, 60, 230, 255 }, { 200, 190, 70, 128 } };
    static uint8_t want[N * N * 4], want_k[KN * KN * 4];
    id<MTLLibrary> lib = amt_library(t, g_array_source, "texture_array");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"fs_pick", MTLPixelFormatRGBA8Unorm, nil, "texture_array");
    id<MTLComputePipelineState> kernel = amt_compute_pipeline(t, lib, @"k_spread", "texture_array");
    id<MTLSamplerState> smp = gaps_sampler(t, MTLSamplerMinMagFilterNearest, false);
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, N, N, MTLTextureUsageRenderTarget);
    id<MTLBuffer> which = [t->dev newBufferWithLength:KN * KN * 4 options:MTLResourceStorageModeShared];
    id<MTLTexture> texs[4], dst[3];

    NEED(pso && kernel && smp && target && which, "texture_array: pipeline states of functions with an array of textures as one argument");
    for (int i = 0; i < 4; i++)
        texs[i] = solid(t, colors[i]);
    for (int i = 0; i < 3; i++)
        dst[i] = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, KN, KN, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
    NEED(texs[0] && texs[3] && dst[0] && dst[2], "texture_array: the textures");
    /* four strips, each drawn with another member of the array */
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 0)];
    [enc setRenderPipelineState:pso];
    [enc setFragmentTextures:texs withRange:NSMakeRange(2, 4)];
    [enc setFragmentSamplerState:smp atIndex:0];
    for (uint32_t k = 0; k < 4; k++) {
        const uint32_t pick = 3 - k;

        [enc setScissorRect:(MTLScissorRect){ 0, k * 2, N, 2 }];
        [enc setFragmentBytes:&pick length:4 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [enc endEncoding];
    if (amt_commit_wait(cb, "texture_array")) {
        for (unsigned y = 0; y < N; y++)
            for (unsigned x = 0; x < N; x++)
                memcpy(want + 4 * (y * N + x), colors[3 - y / 2], 4);
        gaps_same_u8(amt_read(t, target, 0, 0, 4, "texture_array"), want, sizeof(want), 0, "every.texture_array.read",
                     "texture_array: a fragment function samples the member of its array of four textures that a value given with the draw names");
    }
    /* a kernel that reads one array and writes another */
    cb = [t->queue commandBuffer];
    for (int i = 0; i < 3; i++)
        [[cb renderCommandEncoderWithDescriptor:amt_pass(dst[i], 0, 0, 0, 0)] endEncoding];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:kernel];
    [ce setTextures:texs withRange:NSMakeRange(1, 2)];
    [ce setTextures:dst withRange:NSMakeRange(4, 3)];
    [ce setBuffer:which offset:0 atIndex:0];
    [ce dispatchThreadgroups:MTLSizeMake(KN / 2, KN / 2, 1) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
    [ce endEncoding];
    if (!amt_commit_wait(cb, "texture_array"))
        return true;
    size_t off = 0;
    for (uint32_t i = 0; i < KN * KN; i++)
        off += ((const uint32_t *)which.contents)[i] != (i % KN % 3 | (i / KN & 1) << 8);
    CHECK(!off, "texture_array: every thread of the kernel computes which members it is to read and write (%zu of %d wrong)", off, KN * KN);
    for (unsigned i = 0; i < 3; i++) {
        char record[64];

        for (unsigned y = 0; y < KN; y++)
            for (unsigned x = 0; x < KN; x++)
                memcpy(want_k + 4 * (y * KN + x), x % 3 == i ? colors[y & 1] : (const uint8_t[]){ 0, 0, 0, 0 }, 4);
        snprintf(record, sizeof(record), "every.texture_array.written.%u", i);
        gaps_same_u8(amt_read(t, dst[i], 0, 0, 4, "texture_array"), want_k, sizeof(want_k), 0, record,
                     "texture_array: a kernel writes member %u of an array of three textures in every third column, from an array of two", i);
    }
    return true;
}

/* --- how many samples a pixel has, asked by a fragment function ------------------------------------------------ */

static NSString *const g_samples_source =
    @GAPS_VS
     "fragment float4 fs_samples(VOut in [[stage_in]])\n"
     "{\n"
     "    return float4(float(get_num_samples()) * 20.0 / 255.0, 0.0, 0.0, 1.0);\n"
     "}\n";

static bool every_num_samples(struct amt *t)
{
    enum { N = 8 };
    static const NSUInteger counts[] = { 1, 2, 4, 8 };
    static uint8_t want[N * N * 4];
    id<MTLLibrary> lib = amt_library(t, g_samples_source, "num_samples");

    if (!lib)
        return false;
    for (unsigned int k = 0; k < sizeof(counts) / sizeof(counts[0]); k++) {
        const NSUInteger n = counts[k];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        NSError *error = nil;
        char record[48];

        if (![t->dev supportsTextureSampleCount:n]) {
            amt_skip("num_samples.%lu: the device has no textures of %lu samples", (unsigned long)n, (unsigned long)n);
            continue;
        }
        pd.vertexFunction = [lib newFunctionWithName:@"gaps_vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"fs_samples"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.rasterSampleCount = n;
        id<MTLRenderPipelineState> pso = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
        id<MTLTexture> resolved = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, N, N, MTLTextureUsageRenderTarget);
        id<MTLTexture> ms = n == 1 ? nil : gaps_texture(t, MTLTextureType2DMultisample, MTLPixelFormatRGBA8Unorm, N, N, 1, n,
                                                        MTLTextureUsageRenderTarget, MTLStorageModePrivate);
        NEED(pso && resolved && (ms || n == 1), "num_samples.%lu: a pipeline state for %lu samples and its targets%s%s", (unsigned long)n,
             (unsigned long)n, error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
        pass.colorAttachments[0].texture = ms ?: resolved;
        pass.colorAttachments[0].resolveTexture = ms ? resolved : nil;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = ms ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "num_samples"))
            continue;
        for (unsigned i = 0; i < N * N; i++)
            memcpy(want + 4 * i, (const uint8_t[]){ (uint8_t)(20 * n), 0, 0, 255 }, 4);
        snprintf(record, sizeof(record), "every.num_samples.%lu", (unsigned long)n);
        gaps_same_u8(amt_read(t, resolved, 0, 0, 4, "num_samples"), want, sizeof(want), 0, record,
                     "num_samples.%lu: a fragment function that asks how many samples a pixel has is told %lu", (unsigned long)n, (unsigned long)n);
    }
    return true;
}

/* --- the part ---------------------------------------------------------------------------------------------------- */

/* --- a kernel's stage input ---------------------------------------------------------------------------------- */

/*
 * A kernel may take, per thread, a struct whose members are read from buffers as the compute pipeline's descriptor
 * lays them out (stageInputDescriptor), like a vertex function's attributes: formats that are not the member's
 * type, strides with padding, two buffers, one of them the same for every thread. SceneKit moves its morphed and
 * skinned geometry with such kernels.
 */
static NSString *const g_stage_in_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct In {\n"
     "    float3 position [[attribute(0)]];\n"
     "    float2 uv [[attribute(1)]];\n"
     "    uint id [[attribute(2)]];\n"
     "    float4 colour [[attribute(3)]];\n"
     "    float3 same [[attribute(5)]];\n"
     "};\n"
     "struct Out { float4 a; float4 b; };\n"
     "kernel void stage_in_k(In in [[stage_in]], uint tid [[thread_position_in_grid]], device Out *out [[buffer(4)]])\n"
     "{\n"
     "    out[tid].a = float4(in.position.x + in.uv.y, in.position.y * 2.0, in.position.z + in.same.z, float(in.id));\n"
     "    out[tid].b = in.colour + float4(in.same.xy, in.uv.x, 0.0);\n"
     "}\n";

static bool every_stage_in(struct amt *t)
{
    enum { N = 96, STRIDE = 28 };       /* position 0, uv 12, colour 20 (four bytes), 4 bytes of nothing */
    static float want[N * 8];
    id<MTLLibrary> lib = amt_library(t, g_stage_in_source, "stage_in");
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
    MTLStageInputOutputDescriptor *in = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
    NSError *error = nil;

    if (!lib)
        return false;
    in.attributes[0].format = MTLAttributeFormatFloat3, in.attributes[0].offset = 0, in.attributes[0].bufferIndex = 0;
    in.attributes[1].format = MTLAttributeFormatFloat2, in.attributes[1].offset = 12, in.attributes[1].bufferIndex = 0;
    in.attributes[3].format = MTLAttributeFormatUChar4Normalized, in.attributes[3].offset = 20, in.attributes[3].bufferIndex = 0;
    in.attributes[2].format = MTLAttributeFormatUInt, in.attributes[2].offset = 4, in.attributes[2].bufferIndex = 1;
    in.attributes[5].format = MTLAttributeFormatFloat3, in.attributes[5].offset = 16, in.attributes[5].bufferIndex = 2;
    in.layouts[0].stride = STRIDE, in.layouts[0].stepFunction = MTLStepFunctionThreadPositionInGridX;
    in.layouts[1].stride = 8, in.layouts[1].stepFunction = MTLStepFunctionThreadPositionInGridX;
    in.layouts[2].stride = 32, in.layouts[2].stepFunction = MTLStepFunctionConstant, in.layouts[2].stepRate = 0;
    d.computeFunction = [lib newFunctionWithName:@"stage_in_k"];
    d.stageInputDescriptor = in;
    id<MTLComputePipelineState> pso = [t->dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:NULL error:&error];
    id<MTLBuffer> b0 = [t->dev newBufferWithLength:N * STRIDE options:MTLResourceStorageModeShared];
    id<MTLBuffer> b1 = [t->dev newBufferWithLength:N * 8 + 16 options:MTLResourceStorageModeShared];
    id<MTLBuffer> b2 = [t->dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [t->dev newBufferWithLength:sizeof(want) options:MTLResourceStorageModeShared];
    NEED(pso && b0 && b1 && b2 && out, "stage_in: a compute pipeline state of a kernel with a stage input, and its buffers%s%s", error ? ": " : "",
         error ? error.localizedDescription.UTF8String : "");
    static const float same[3] = { 0.5f, -0.25f, 8.0f };
    memset(b2.contents, 0, 64);
    memcpy((char *)b2.contents + 16, same, sizeof(same));
    memset(out.contents, 0, sizeof(want));
    for (unsigned i = 0; i < N; i++) {
        char *v = (char *)b0.contents + i * STRIDE;
        const float position[3] = { (float)i, (float)i * 0.5f - 3.0f, 100.0f - (float)i }, uv[2] = { (float)(i % 7), (float)(i % 5) * 0.25f };
        const uint8_t colour[4] = { (uint8_t)(i * 2), (uint8_t)(255 - i), 51, 255 };
        const uint32_t id = 1000 + i * 3;

        memcpy(v, position, 12), memcpy(v + 12, uv, 8), memcpy(v + 20, colour, 4), memset(v + 24, 0xee, 4);
        /* (the second buffer is bound 16 bytes in) */
        memcpy((char *)b1.contents + 16 + i * 8 + 4, &id, 4);
        want[8 * i] = position[0] + uv[1], want[8 * i + 1] = position[1] * 2, want[8 * i + 2] = position[2] + same[2], want[8 * i + 3] = (float)id;
        want[8 * i + 4] = (float)colour[0] / 255 + same[0], want[8 * i + 5] = (float)colour[1] / 255 + same[1];
        want[8 * i + 6] = (float)colour[2] / 255 + uv[0], want[8 * i + 7] = (float)colour[3] / 255;
    }
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    [enc setComputePipelineState:pso];
    [enc setBuffer:b0 offset:0 atIndex:0];
    [enc setBuffer:b1 offset:16 atIndex:1];
    [enc setBuffer:b2 offset:0 atIndex:2];
    [enc setBuffer:out offset:0 atIndex:4];
    [enc setStageInRegion:MTLRegionMake1D(0, N)];
    [enc dispatchThreadgroups:MTLSizeMake(N / 8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    [enc endEncoding];
    if (amt_commit_wait(cb, "stage_in"))
        gaps_same_f32([NSData dataWithBytes:out.contents length:sizeof(want)], want, N * 8, 1e-5f, "every.stage_in",
                      "stage_in: each thread's struct is read from three buffers as the descriptor lays them out (a stride with padding, "
                      "bytes as a float4, an offset where a buffer is bound, one buffer the same for every thread)");
    return true;
}


/* --- a texture that is not said to be for anything -------------------------------------------------------------- */

/*
 * MTLTextureUsageUnknown (0) leaves open what a texture is for: it can then be read, written, drawn into and seen
 * in another pixel format, and its own `usage` says all four. Core Image asks that before it makes a picture of a
 * texture, and SpriteKit makes the textures of its effect nodes this way.
 */
static bool every_usage_unknown(struct amt *t)
{
    enum { N = 16 };
    const MTLTextureUsage all = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:N height:N mipmapped:NO];
    MTLTextureDescriptor *z = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:N height:N
                                                                              mipmapped:NO];
    static uint8_t want[N * N * 4];

    d.usage = MTLTextureUsageUnknown;
    d.storageMode = MTLStorageModePrivate;
    z.usage = MTLTextureUsageUnknown;
    z.storageMode = MTLStorageModePrivate;
    id<MTLTexture> colour = [t->dev newTextureWithDescriptor:d], depth = [t->dev newTextureWithDescriptor:z];
    NEED(colour && depth, "usage_unknown: a colour texture and one of depth and stencil, made without a usage");
    CHECK(colour.usage == all, "usage_unknown: the colour texture says it can be read, written, drawn into and seen in another format "
          "(usage 0x%lx)", (unsigned long)colour.usage);
    CHECK(depth.usage == all, "usage_unknown: and so does the one of depth and stencil (usage 0x%lx)", (unsigned long)depth.usage);
    /* drawn into, with the other as its depth and stencil */
    MTLRenderPassDescriptor *pass = amt_pass(colour, 0.2, 0.4, 0.6, 1.0);
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionDontCare;
    pass.stencilAttachment.texture = depth;
    pass.stencilAttachment.loadAction = MTLLoadActionClear;
    pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    if (!amt_commit_wait(cb, "usage_unknown"))
        return false;
    for (unsigned i = 0; i < N * N; i++)
        want[4 * i] = 51, want[4 * i + 1] = 102, want[4 * i + 2] = 153, want[4 * i + 3] = 255;
    gaps_same_u8(amt_read(t, colour, 0, 0, 4, "usage_unknown"), want, sizeof(want), 1, "every.usage_unknown.drawn",
                 "usage_unknown: it is drawn into (a pass cleared it)");
    /* seen in another format: the same bytes, red and blue the other way round */
    id<MTLTexture> view = [colour newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
    CHECK(view != nil, "usage_unknown: it has a view in another pixel format");
    return true;
}

bool amt_part_every(struct amt *t)
{
    RUN("constants", every_constants(t));
    RUN("reflection", every_reflection(t));
    RUN("store_late", every_store_late(t));
    RUN("language", every_language(t));
    RUN("msaa_blit", every_msaa_blit(t));
    RUN("visibility", every_visibility(t));
    RUN("heap", every_heap(t));
    RUN("sample_positions", every_sample_positions(t));
    RUN("linear_texture", every_linear_texture(t));
    RUN("iosurface", every_iosurface(t));
    RUN("texture_array", every_texture_array(t));
    RUN("num_samples", every_num_samples(t));
    RUN("stage_in", every_stage_in(t));
    RUN("usage_unknown", every_usage_unknown(t));
    return true;
}
