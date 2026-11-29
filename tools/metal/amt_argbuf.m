/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal, part "argbuf": argument buffers. A function takes a struct of textures, samplers, pointers to
 * buffers and plain values as one buffer argument; a program fills such a buffer with an MTLArgumentEncoder, or
 * writes the textures' and samplers' gpuResourceID and the buffers' gpuAddress into it itself, and hands the
 * buffer to its draws and dispatches.
 *
 * Like every part: only the public Metal interface, the same program on Apple's own device (--ref) and on the
 * card, results computed on the CPU and recorded. The pictures are made of textures of one colour each, read with
 * a nearest sampler or fetched, so that what a pixel must be is exact.
 *
 *   layout       where an encoder puts each member (found by letting it write and looking where the bytes changed),
 *                against what the function's reflection says of the struct, and what it writes there against
 *                gpuResourceID and gpuAddress; the same for an encoder made from a list of descriptors
 *   render       a fragment function with an argument buffer: four of them in one buffer, a strip each
 *   vertex       a vertex function that takes its positions through a pointer in an argument buffer
 *   compute      a kernel that reads a texture and a buffer and writes a texture and a buffer, all named in one
 *   direct       the same picture as "render" without an encoder: the numbers written straight into the buffer
 *   kinds        a cube, an array, a 3D, a depth, an integer and a multisampled texture in one argument buffer
 *   arrays       an array of textures and an array of samplers as members, the member chosen per fragment
 *   wrapped      an array of buffers that is a metal::array, which Metal describes as a struct (as ANGLE passes
 *                an array of uniform blocks; found by WebGL 2's conformance tests in a browser)
 *   null         a member that names no texture
 *   heap         textures of an MTLHeap named in an argument buffer (useHeap:)
 *   late         an argument buffer that gets its bytes after the draw was encoded: from the CPU before the
 *                commit, and from a copy that the card makes earlier in the same command buffer
 *   and, for a device that says it has tier 2 (or with --unannounced):
 *   nested       an argument buffer that points to another
 *   indexed      an array of argument buffers behind one pointer, the element chosen per fragment; and with
 *                textures by the hundred
 *   written      a written texture and an array of textures in an element of such an array
 */
#import "amt_more.h"

#define AB_VS \
    GAPS_VS

static NSString *const g_source =
    @AB_VS
     "struct Mat {\n"
     "    texture2d<float> tex [[id(0)]];\n"
     "    sampler smp [[id(1)]];\n"
     "    const device float4 *tints [[id(2)]];\n"
     "    float gain [[id(3)]];\n"
     "    uint which [[id(4)]];\n"
     "};\n"
     "fragment float4 ab_fs(VOut in [[stage_in]], const device Mat &m [[buffer(1)]])\n"
     "{\n"
     "    return m.tex.sample(m.smp, in.uv) * m.gain + m.tints[m.which];\n"
     "}\n"
     /* (every kind of member, for the layout) */
     "struct Wide {\n"
     "    texture2d<float> a [[id(0)]];\n"
     "    sampler s [[id(1)]];\n"
     "    const device float4 *p [[id(2)]];\n"
     "    float f [[id(3)]];\n"
     "    array<texture2d<float>, 3> texs [[id(4)]];\n"
     "    array<sampler, 2> smps [[id(7)]];\n"
     "    float4 v [[id(9)]];\n"
     "    device uint *q [[id(10)]];\n"
     "    uchar c [[id(11)]];\n"
     "    float3 n [[id(12)]];\n"
     "};\n"
     "fragment float4 ab_wide(VOut in [[stage_in]], const device Wide &w [[buffer(0)]])\n"
     "{\n"
     "    float4 c = w.a.sample(w.s, in.uv) * w.f + w.p[0] + w.v + float4(w.n, float(w.c));\n"
     "    c += w.texs[1].sample(w.smps[1], in.uv) + float4(w.q[0]);\n"
     "    return c;\n"
     "}\n"
     "struct Geo {\n"
     "    const device float2 *positions [[id(0)]];\n"
     "    texture2d<float> shift [[id(1)]];\n"
     "    float4 color [[id(2)]];\n"
     "};\n"
     "struct GOut { float4 position [[position]]; float4 color; };\n"
     "vertex GOut ab_vs(uint vid [[vertex_id]], const device Geo &g [[buffer(3)]])\n"
     "{\n"
     "    GOut o;\n"
     "    o.position = float4(g.positions[vid] + g.shift.read(uint2(0)).xy, 0.0, 1.0);\n"
     "    o.color = g.color;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 ab_flat(GOut in [[stage_in]]) { return in.color; }\n"
     "struct Work {\n"
     "    texture2d<float> src [[id(0)]];\n"
     "    texture2d<float, access::write> dst [[id(1)]];\n"
     "    const device float4 *add [[id(2)]];\n"
     "    device uint *count [[id(3)]];\n"
     "    uint width [[id(4)]];\n"
     "};\n"
     "kernel void ab_kernel(const device Work &w [[buffer(0)]], uint2 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    float4 c = w.src.read(gid) + w.add[gid.y];\n"
     "    w.dst.write(c, gid);\n"
     "    w.count[gid.y * w.width + gid.x] = gid.x + 100 * gid.y + 7;\n"
     "}\n"
     "struct Kinds {\n"
     "    texturecube<float> cube [[id(0)]];\n"
     "    texture2d_array<float> layers [[id(1)]];\n"
     "    texture3d<float> volume [[id(2)]];\n"
     "    depth2d<float> depth [[id(3)]];\n"
     "    texture2d<uint> counts [[id(4)]];\n"
     "    texture2d_ms<float> samples [[id(5)]];\n"
     "    sampler smp [[id(6)]];\n"
     "    sampler less [[id(7)]];\n"
     "};\n"
     "fragment float4 ab_kinds(VOut in [[stage_in]], const device Kinds &k [[buffer(0)]])\n"
     "{\n"
     "    uint column = uint(in.position.x) / 2;\n"
     "    if (column == 0) return k.cube.sample(k.smp, float3(-1.0, 0.1, 0.2));\n"      /* the face -x */
     "    if (column == 1) return k.layers.sample(k.smp, in.uv, 2);\n"
     "    if (column == 2) return k.volume.sample(k.smp, float3(in.uv, 0.75));\n"       /* the second of two planes */
     "    if (column == 3) return float4(k.depth.sample_compare(k.less, in.uv, 0.25), k.depth.sample_compare(k.less, in.uv, 0.75), 0.0, 1.0);\n"
     "    if (column == 4) return float4(k.counts.read(uint2(1, 0))) / 255.0;\n"
     "    return k.samples.read(uint2(0, 0), 1);\n"
     "}\n"
     "struct Lists {\n"
     "    array<texture2d<float>, 4> texs [[id(0)]];\n"
     "    array<sampler, 2> smps [[id(4)]];\n"
     "};\n"
     "fragment float4 ab_lists(VOut in [[stage_in]], const device Lists &l [[buffer(0)]])\n"
     "{\n"
     "    uint x = uint(in.position.x), y = uint(in.position.y);\n"
     /* (the texture by the column, the sampler by the row: the first reads a texel as it is, the second, with a
      * border, reads the border outside the texture) */
     "    return l.texs[x / 2 % 4].sample(l.smps[y / 4 % 2], y % 2 == 0 ? float2(0.25, 0.25) : float2(1.5, 0.25));\n"
     "}\n"
     /* (an array of buffers as metal::array: to Metal a struct with one member, "__elems", which is the array.
      * ANGLE passes an array of uniform blocks so) */
     "struct Blk { float4 color; };\n"
     "struct Wrapped { array<constant Blk *, 2> blks [[id(0)]]; float4 tint [[id(2)]]; };\n"
     /* (the argument buffer is "constant" as the blocks are, as ANGLE writes it: the translator does not follow
      * a "constant" pointer that it loads from a "device" argument buffer) */
     "fragment float4 ab_wrapped(VOut in [[stage_in]], constant Wrapped &w [[buffer(0)]])\n"
     "{\n"
     /* (each member named by a constant, as a GLSL shader names uniform blocks; a member picked by a value is a
      * pointer picked at run time, which the translator does not follow) */
     "    float4 first = w.blks[0]->color, second = w.blks[1]->color;\n"
     "    float4 c = uint(in.position.x) / 2 % 2 == 0 ? first : second;\n"
     "    c.b = w.tint.b;\n"
     "    return c;\n"
     "}\n"
     "struct Maybe { texture2d<float> tex [[id(0)]]; texture2d<float> other [[id(1)]]; };\n"
     "fragment float4 ab_null(VOut in [[stage_in]], const device Maybe &m [[buffer(0)]])\n"
     "{\n"
     "    float4 c = float4(0.0, 0.0, 0.0, 1.0);\n"
     "    if (is_null_texture(m.tex)) c.r = 1.0; else c.g = m.tex.read(uint2(0)).g;\n"
     "    if (is_null_texture(m.other)) c.b = 1.0; else c.g = m.other.read(uint2(0)).g;\n"
     "    return c;\n"
     "}\n"
     "struct Inner { texture2d<float> tex [[id(0)]]; float4 tint [[id(1)]]; };\n"
     "struct Outer {\n"
     "    const device Inner *inner [[id(0)]];\n"
     "    sampler smp [[id(1)]];\n"
     "    texture2d<float> own [[id(2)]];\n"
     "};\n"
     "fragment float4 ab_nested(VOut in [[stage_in]], const device Outer &o [[buffer(0)]])\n"
     "{\n"
     "    return uint(in.position.x) < 4 ? o.inner->tex.sample(o.smp, in.uv) + o.inner->tint : o.own.sample(o.smp, in.uv);\n"
     "}\n"
     "struct Item { texture2d<float> tex [[id(0)]]; sampler smp [[id(1)]]; float4 tint [[id(2)]]; };\n"
     "fragment float4 ab_indexed(VOut in [[stage_in]], const device Item *items [[buffer(0)]], constant uint &per_row [[buffer(1)]])\n"
     "{\n"
     "    uint i = uint(in.position.y) * per_row + uint(in.position.x);\n"
     "    return items[i].tex.sample(items[i].smp, float2(0.5)) + items[i].tint;\n"
     "}\n"
     "struct Slot { texture2d<float, access::write> dst [[id(0)]]; array<texture2d<float>, 2> src [[id(1)]]; };\n"
     "kernel void ab_written(const device Slot *slots [[buffer(0)]], uint2 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    uint i = gid.x / 4;\n"
     "    slots[i].dst.write(slots[i].src[gid.y / 4 % 2].read(uint2(0)), gid);\n"
     "}\n"
     "struct Tail { array<texture2d<float>, 3> texs [[id(0)]]; texture2d<float, access::write> dst [[id(3)]]; sampler smp [[id(4)]]; };\n"
     "kernel void ab_tail(const device Tail &a [[buffer(0)]], uint2 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    a.dst.write(a.texs[gid.x % 3].sample(a.smp, float2(0.5), level(0)), gid);\n"
     "}\n";

/* --- what the tests share ---------------------------------------------------------------------------------------- */

static id<MTLTexture> ab_solid(struct amt *t, const uint8_t rgba[4])
{
    id<MTLTexture> tex = gaps_texture(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 2, 2, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    uint8_t texels[16];

    for (int i = 0; i < 4; i++)
        memcpy(texels + 4 * i, rgba, 4);
    [tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texels bytesPerRow:8];
    return tex;
}

/* A sampler that may be named in an argument buffer (Metal wants that said when the sampler is made): nearest or
 * linear, clamp to edge, or what `more` makes of the descriptor. */
static id<MTLSamplerState> ab_sampler(struct amt *t, MTLSamplerMinMagFilter filter, void (^more)(MTLSamplerDescriptor *sd))
{
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];

    sd.minFilter = sd.magFilter = filter;
    sd.supportArgumentBuffers = YES;
    if (more)
        more(sd);
    return [t->dev newSamplerStateWithDescriptor:sd];
}

static id<MTLFunction> ab_function(id<MTLLibrary> lib, NSString *name)
{
    return [lib newFunctionWithName:name];
}

/* Whether the device has what Metal calls tier 2 (pointers to argument buffers, arrays of them indexed by a value),
 * or the run tries it all the same. */
static bool ab_tier2(struct amt *t, const char *what)
{
    return amt_announced(t, t->dev.argumentBuffersSupport == MTLArgumentBuffersTier2, what);
}

static uint8_t u8(float v)
{
    return (uint8_t)lrintf(fminf(fmaxf(v, 0.0f), 1.0f) * 255.0f);
}

/* --- layout ------------------------------------------------------------------------------------------------------ */

/* The eight bytes of `buf` that a call changed: where they begin, or -1 if nothing changed. */
static long ab_changed(id<MTLBuffer> buf, void (^call)(void))
{
    const size_t n = buf.length;
    uint8_t *before = malloc(n);
    const uint8_t *now = buf.contents;
    long at = -1;

    memcpy(before, now, n);
    call();
    for (size_t i = 0; i < n; i++) {
        if (before[i] != now[i]) {
            at = (long)(i & ~(size_t)7);
            break;
        }
    }
    free(before);
    return at;
}

static uint64_t ab_u64(id<MTLBuffer> buf, long at)
{
    uint64_t v = 0;

    if (at >= 0 && (size_t)at + 8 <= buf.length)
        memcpy(&v, (const uint8_t *)buf.contents + at, 8);
    return v;
}

/* The members of struct Wide by argument index: where each lies, measured through an encoder. */
enum { WIDE_MEMBERS = 13 };

static bool ab_measure(struct amt *t, id<MTLArgumentEncoder> enc, const char *what, uint32_t out[WIDE_MEMBERS + 2])
{
    static const uint8_t red[4] = { 255, 0, 0, 255 };
    id<MTLBuffer> buf = [t->dev newBufferWithLength:MAX(enc.encodedLength, 8u) options:MTLResourceStorageModeShared];
    id<MTLBuffer> data = [t->dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    id<MTLTexture> tex = ab_solid(t, red);
    id<MTLSamplerState> smp = ab_sampler(t, MTLSamplerMinMagFilterLinear, nil);
    long at[WIDE_MEMBERS];
    uint64_t wrote;

    NEED(buf && data && tex && smp, "%s: a buffer of the encoder's length (%lu bytes), a texture and a sampler", what, (unsigned long)enc.encodedLength);
    [enc setArgumentBuffer:buf offset:0];
    /* textures: 0, 4, 5, 6 */
    at[0] = ab_changed(buf, ^{ [enc setTexture:tex atIndex:0]; });
    wrote = ab_u64(buf, at[0]);
    CHECK(at[0] >= 0 && wrote == tex.gpuResourceID._impl, "%s: setTexture: writes the texture's gpuResourceID (%#llx; the texture says %#llx)",
          what, (unsigned long long)wrote, (unsigned long long)tex.gpuResourceID._impl);
    for (int i = 0; i < 3; i++)
        at[4 + i] = ab_changed(buf, ^{ [enc setTexture:tex atIndex:4 + i]; });
    /* samplers: 1, 7, 8 */
    at[1] = ab_changed(buf, ^{ [enc setSamplerState:smp atIndex:1]; });
    wrote = ab_u64(buf, at[1]);
    CHECK(at[1] >= 0 && wrote == smp.gpuResourceID._impl, "%s: setSamplerState: writes the sampler's gpuResourceID (%#llx; the sampler says %#llx)",
          what, (unsigned long long)wrote, (unsigned long long)smp.gpuResourceID._impl);
    for (int i = 0; i < 2; i++)
        at[7 + i] = ab_changed(buf, ^{ [enc setSamplerState:smp atIndex:7 + i]; });
    /* pointers: 2, 10 */
    at[2] = ab_changed(buf, ^{ [enc setBuffer:data offset:256 atIndex:2]; });
    wrote = ab_u64(buf, at[2]);
    CHECK(at[2] >= 0 && wrote == data.gpuAddress + 256, "%s: setBuffer:offset: writes the buffer's gpuAddress and the offset (%#llx; the buffer "
          "says %#llx + 256)", what, (unsigned long long)wrote, (unsigned long long)data.gpuAddress);
    at[10] = ab_changed(buf, ^{ [enc setBuffer:data offset:0 atIndex:10]; });
    /* plain values: 3, 9, 11, 12 */
    for (int i = 0; i < 4; i++) {
        static const int index[4] = { 3, 9, 11, 12 };
        const uint8_t *p = [enc constantDataAtIndex:index[i]];

        at[index[i]] = p ? (long)(p - (const uint8_t *)buf.contents) : -1;
    }
    size_t missing = 0;
    for (int i = 0; i < WIDE_MEMBERS; i++) {
        missing += at[i] < 0 || (NSUInteger)at[i] >= enc.encodedLength;
        out[2 + i] = (uint32_t)at[i];
    }
    out[0] = (uint32_t)enc.encodedLength;
    out[1] = (uint32_t)enc.alignment;
    CHECK(!missing, "%s: every member of the struct has a place inside the encoder's %lu bytes (%zu have none)", what,
          (unsigned long)enc.encodedLength, missing);
    /* no two members on the same bytes */
    size_t same = 0;
    for (int i = 0; i < WIDE_MEMBERS; i++)
        for (int k = i + 1; k < WIDE_MEMBERS; k++)
            same += at[i] >= 0 && at[i] == at[k];
    CHECK(!same, "%s: no two members lie at the same place (%zu pairs do)", what, same);
    CHECK(enc.alignment && !(enc.alignment & (enc.alignment - 1)) && enc.encodedLength % enc.alignment == 0,
          "%s: the encoder's length (%lu) is a multiple of its alignment (%lu)", what, (unsigned long)enc.encodedLength, (unsigned long)enc.alignment);
    if (g_verbose) {
        printf("       %s: length %u, alignment %u, members at", what, out[0], out[1]);
        for (int i = 0; i < WIDE_MEMBERS; i++)
            printf(" %d", (int)out[2 + i]);
        printf("\n");
    }
    return !missing;
}

static bool ab_layout(struct amt *t, id<MTLLibrary> lib)
{
    /* what the function's own account says: the offset of each member of struct Wide, by argument index */
    id<MTLFunction> fn = ab_function(lib, @"ab_wide");
    uint32_t by_function[WIDE_MEMBERS + 2] = { 0 }, by_list[WIDE_MEMBERS + 2] = { 0 }, said[WIDE_MEMBERS];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"    /* (the older way to an encoder and its reflection; still there) */
    MTLAutoreleasedArgument argument = nil;

    NEED(fn, "layout: the function");
    id<MTLArgumentEncoder> enc = [fn newArgumentEncoderWithBufferIndex:0 reflection:&argument];
#pragma clang diagnostic pop
    NEED(enc, "layout: -[MTLFunction newArgumentEncoderWithBufferIndex:reflection:] gives an encoder");
    CHECK(enc.device == t->dev, "layout: the encoder is the device's");
    enc.label = @"wide";
    CHECK([enc.label isEqualToString:@"wide"], "layout: the encoder keeps its label");
    if (!ab_measure(t, enc, "layout (from the function)", by_function))
        return true;
    amt_record("argbuf.layout.function", 'B', 0, by_function, sizeof(by_function));
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    MTLStructType *st = argument.bufferStructType;
#pragma clang diagnostic pop
    CHECK(st && st.members.count == 10, "layout: the encoder's reflection is the struct, ten members (%lu)", (unsigned long)st.members.count);
    memset(said, 0xff, sizeof(said));
    for (MTLStructMember *m in st.members)
        if (m.argumentIndex < WIDE_MEMBERS)
            said[m.argumentIndex] = (uint32_t)m.offset;
    size_t off = 0;
    for (int i = 0; i < WIDE_MEMBERS; i++)
        off += said[i] != UINT32_MAX && said[i] != by_function[2 + i];
    CHECK(!off, "layout: every member lies where the function's reflection says it does (%zu do not)", off);
    /* the arrays: element after element, eight bytes each */
    CHECK(by_function[2 + 5] == by_function[2 + 4] + 8 && by_function[2 + 6] == by_function[2 + 4] + 16 && by_function[2 + 8] == by_function[2 + 7] + 8,
          "layout: the elements of an array of textures and of an array of samplers follow each other, eight bytes each");
    /* the same encoder without the reflection, and from the pipeline's account of the buffer */
    id<MTLArgumentEncoder> plain = [fn newArgumentEncoderWithBufferIndex:0];
    CHECK(plain && plain.encodedLength == enc.encodedLength && plain.alignment == enc.alignment,
          "layout: newArgumentEncoderWithBufferIndex: gives an encoder of the same length and alignment");

    /* from a list of descriptors that says the same as the struct */
    static const struct { MTLDataType type; int index, length; } list[] = {
        { MTLDataTypeTexture, 0, 0 }, { MTLDataTypeSampler, 1, 0 }, { MTLDataTypePointer, 2, 0 }, { MTLDataTypeFloat, 3, 0 },
        { MTLDataTypeTexture, 4, 3 }, { MTLDataTypeSampler, 7, 2 }, { MTLDataTypeFloat4, 9, 0 }, { MTLDataTypePointer, 10, 0 },
        { MTLDataTypeUChar, 11, 0 }, { MTLDataTypeFloat3, 12, 0 },
    };
    NSMutableArray<MTLArgumentDescriptor *> *descriptors = [NSMutableArray new];
    for (unsigned int i = 0; i < sizeof(list) / sizeof(list[0]); i++) {
        MTLArgumentDescriptor *d = [MTLArgumentDescriptor argumentDescriptor];

        d.dataType = list[i].type;
        d.index = list[i].index;
        d.arrayLength = list[i].length;
        d.access = list[i].index == 10 ? MTLBindingAccessReadWrite : MTLBindingAccessReadOnly;
        if (list[i].type == MTLDataTypeTexture)
            d.textureType = MTLTextureType2D;
        [descriptors addObject:d];
    }
    id<MTLArgumentEncoder> listed = [t->dev newArgumentEncoderWithArguments:descriptors];
    NEED(listed, "layout: -[MTLDevice newArgumentEncoderWithArguments:] gives an encoder");
    if (ab_measure(t, listed, "layout (from descriptors)", by_list)) {
        amt_record("argbuf.layout.descriptors", 'B', 0, by_list, sizeof(by_list));
        CHECK(!memcmp(by_list, by_function, sizeof(by_list)), "layout: an encoder made from descriptors that say what the struct says lays "
              "the members out as the function's does");
    }
    return true;
}

/* --- render ------------------------------------------------------------------------------------------------------ */

enum { RN = 8 };        /* the pictures are RN x RN */

static const uint8_t g_colors[4][4] = { { 200, 10, 20, 255 }, { 30, 180, 40, 255 }, { 50, 60, 170, 255 }, { 90, 80, 70, 128 } };
static const float g_tints[4][4] = { { 0, 0, 0, 0 }, { 40 / 255.0f, 0, 0, 0 }, { 0, 20 / 255.0f, 0, 0 }, { 0, 0, 60 / 255.0f, 0 } };

/* what ab_fs gives for strip k: texture k, tint (k + 1) % 4 */
static void ab_strip_color(unsigned k, uint8_t out[4])
{
    for (int c = 0; c < 4; c++)
        out[c] = u8(g_colors[k][c] / 255.0f + g_tints[(k + 1) % 4][c]);
}

/*
 * Four argument buffers of struct Mat in one buffer, a strip of the picture each. `fill` writes argument buffer k
 * at its place; `when`: 0 before anything is encoded, 1 after the draws are encoded and before the commit, 2 into a
 * second buffer that an earlier blit pass of the same command buffer copies into the one the draws name.
 */
static bool ab_strips(struct amt *t, id<MTLRenderPipelineState> pso, NSUInteger stride, int when, const char *record, const char *what,
                      void (^fill)(id<MTLBuffer> buf, NSUInteger offset, unsigned k, id<MTLTexture> tex, id<MTLSamplerState> smp, id<MTLBuffer> tints),
                      void (^use)(id<MTLRenderCommandEncoder> enc))
{
    static uint8_t want[RN * RN * 4];
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, RN, RN, MTLTextureUsageRenderTarget);
    id<MTLSamplerState> smp = ab_sampler(t, MTLSamplerMinMagFilterNearest, nil);
    id<MTLBuffer> tints = [t->dev newBufferWithBytes:g_tints length:sizeof(g_tints) options:MTLResourceStorageModeShared];
    id<MTLBuffer> args = [t->dev newBufferWithLength:4 * stride options:MTLResourceStorageModeShared];
    id<MTLBuffer> staged = when == 2 ? [t->dev newBufferWithLength:4 * stride options:MTLResourceStorageModeShared] : nil;
    id<MTLTexture> texs[4];

    NEED(pso && target && smp && tints && args && (when != 2 || staged), "%s: a pipeline state, a target and the buffers", what);
    for (int k = 0; k < 4; k++)
        NEED((texs[k] = ab_solid(t, g_colors[k])), "%s: a texture", what);
    id<MTLTexture> __strong *const tex = texs;      /* (a block does not take an array) */
    void (^fill_all)(id<MTLBuffer>) = ^(id<MTLBuffer> buf) {
        for (unsigned k = 0; k < 4; k++)
            fill(buf, k * stride, k, tex[k], smp, tints);
    };
    if (when == 0)
        fill_all(args);
    else if (when == 2)
        fill_all(staged);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    if (when == 2) {
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

        [blit copyFromBuffer:staged sourceOffset:0 toBuffer:args destinationOffset:0 size:4 * stride];
        [blit endEncoding];
    }
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 0)];
    [enc setRenderPipelineState:pso];
    for (int k = 0; k < 4; k++)
        [enc useResource:texs[k] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [enc useResource:tints usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    if (use)
        use(enc);
    for (unsigned k = 0; k < 4; k++) {
        [enc setScissorRect:(MTLScissorRect){ 0, k * 2, RN, 2 }];
        if (k == 0)
            [enc setFragmentBuffer:args offset:0 atIndex:1];
        else
            [enc setFragmentBufferOffset:k * stride atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [enc endEncoding];
    if (when == 1)
        fill_all(args);
    if (!amt_commit_wait(cb, what))
        return true;
    for (unsigned y = 0; y < RN; y++)
        for (unsigned x = 0; x < RN; x++)
            ab_strip_color(y / 2, want + 4 * (y * RN + x));
    gaps_same_u8(amt_read(t, target, 0, 0, 4, what), want, sizeof(want), 1, record, "%s", what);
    return true;
}

static NSUInteger ab_round(NSUInteger n, NSUInteger to)
{
    return (n + to - 1) / to * to;
}

static bool ab_render(struct amt *t, id<MTLLibrary> lib)
{
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"ab_fs", MTLPixelFormatRGBA8Unorm, nil, "render");
    id<MTLArgumentEncoder> enc = [ab_function(lib, @"ab_fs") newArgumentEncoderWithBufferIndex:1];

    NEED(pso && enc, "render: a pipeline state of a fragment function with an argument buffer, and an encoder for it");
    /* (each argument buffer at a multiple of 256 bytes, which is an offset every device takes) */
    const NSUInteger stride = ab_round(enc.encodedLength, 256);
    return ab_strips(t, pso, stride, 0, "argbuf.render",
                     "render: a fragment function samples the texture, with the sampler, and adds the value behind the pointer that its "
                     "argument buffer names: four argument buffers, a strip each",
                     ^(id<MTLBuffer> buf, NSUInteger offset, unsigned k, id<MTLTexture> tex, id<MTLSamplerState> smp, id<MTLBuffer> tints) {
        [enc setArgumentBuffer:buf offset:offset];
        [enc setTexture:tex atIndex:0];
        [enc setSamplerState:smp atIndex:1];
        [enc setBuffer:tints offset:0 atIndex:2];
        *(float *)[enc constantDataAtIndex:3] = 1.0f;
        *(uint32_t *)[enc constantDataAtIndex:4] = (k + 1) % 4;
    }, nil);
}

/* The struct as a program that writes it itself declares it (what Metal 3 calls the layout of an argument buffer:
 * eight bytes for every texture, sampler and pointer, the plain values as in C). */
struct ab_mat {
    MTLResourceID tex;
    MTLResourceID smp;
    uint64_t tints;
    float gain;
    uint32_t which;
};

static bool ab_direct(struct amt *t, id<MTLLibrary> lib)
{
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"ab_fs", MTLPixelFormatRGBA8Unorm, nil, "direct");
    id<MTLArgumentEncoder> enc = [ab_function(lib, @"ab_fs") newArgumentEncoderWithBufferIndex:1];

    NEED(pso, "direct: the pipeline state");
    CHECK(enc.encodedLength == sizeof(struct ab_mat), "direct: the struct a program writes itself is as long as the encoder's (%zu and %lu bytes)",
          sizeof(struct ab_mat), (unsigned long)enc.encodedLength);
    return ab_strips(t, pso, 256, 0, "argbuf.direct",
                     "direct: the same picture from argument buffers that the program wrote itself: gpuResourceID for the texture and the "
                     "sampler, gpuAddress for the buffer",
                     ^(id<MTLBuffer> buf, NSUInteger offset, unsigned k, id<MTLTexture> tex, id<MTLSamplerState> smp, id<MTLBuffer> tints) {
        const struct ab_mat m = { tex.gpuResourceID, smp.gpuResourceID, tints.gpuAddress, 1.0f, (k + 1) % 4 };

        memcpy((uint8_t *)buf.contents + offset, &m, sizeof(m));
    }, nil);
}

/* --- late -------------------------------------------------------------------------------------------------------- */

static bool ab_late(struct amt *t, id<MTLLibrary> lib)
{
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"ab_fs", MTLPixelFormatRGBA8Unorm, nil, "late");
    void (^fill)(id<MTLBuffer>, NSUInteger, unsigned, id<MTLTexture>, id<MTLSamplerState>, id<MTLBuffer>) =
        ^(id<MTLBuffer> buf, NSUInteger offset, unsigned k, id<MTLTexture> tex, id<MTLSamplerState> smp, id<MTLBuffer> tints) {
        const struct ab_mat m = { tex.gpuResourceID, smp.gpuResourceID, tints.gpuAddress, 1.0f, (k + 1) % 4 };

        memcpy((uint8_t *)buf.contents + offset, &m, sizeof(m));
    };

    NEED(pso, "late: the pipeline state");
    ab_strips(t, pso, 256, 1, "argbuf.late.cpu", "late: an argument buffer that the program fills after the draws are encoded and before the "
              "commit is read as it is when the card runs the draws", fill, nil);
    ab_strips(t, pso, 256, 2, "argbuf.late.card", "late: an argument buffer whose bytes a copy earlier in the same command buffer brings is "
              "read as the copy left it", fill, nil);
    return true;
}

/* --- vertex ------------------------------------------------------------------------------------------------------ */

static bool ab_vertex(struct amt *t, id<MTLLibrary> lib)
{
    /* a triangle over the left half of the picture, moved right by half the picture through a texture */
    static const float positions[3][2] = { { -2.0f, -1.0f }, { -2.0f, 3.0f }, { -1.0f, -1.0f } };
    static const float shift[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
    static uint8_t want[RN * RN * 4];
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"ab_vs", @"ab_flat", MTLPixelFormatRGBA8Unorm, nil, "vertex");
    id<MTLArgumentEncoder> enc = [ab_function(lib, @"ab_vs") newArgumentEncoderWithBufferIndex:3];
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, RN, RN, MTLTextureUsageRenderTarget);
    id<MTLTexture> moved = gaps_texture(t, MTLTextureType2D, MTLPixelFormatRGBA32Float, 1, 1, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    id<MTLBuffer> pos = [t->dev newBufferWithBytes:positions length:sizeof(positions) options:MTLResourceStorageModeShared];

    NEED(pso && enc && target && moved && pos, "vertex: a pipeline state of a vertex function with an argument buffer, and an encoder for it");
    [moved replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:shift bytesPerRow:16];
    id<MTLBuffer> args = [t->dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
    [enc setArgumentBuffer:args offset:0];
    [enc setBuffer:pos offset:0 atIndex:0];
    [enc setTexture:moved atIndex:1];
    memcpy([enc constantDataAtIndex:2], (const float[4]){ 0.25f, 0.5f, 0.75f, 1.0f }, 16);
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> e) {
        [e useResource:pos usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e useResource:moved usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [e setVertexBuffer:args offset:0 atIndex:3];
    }, "vertex");
    /* the triangle covers x from -1 to 0 after the shift at the bottom, narrowing to nothing at four times the
     * picture's height: within the picture, the pixels whose centre lies left of the edge from (0, -1) to (-1, 3) */
    for (unsigned y = 0; y < RN; y++) {
        for (unsigned x = 0; x < RN; x++) {
            const float cx = (x + 0.5f) / RN * 2.0f - 1.0f, cy = 1.0f - (y + 0.5f) / RN * 2.0f;
            const bool in = cx < -(cy + 1.0f) / 4.0f;

            memcpy(want + 4 * (y * RN + x), in ? (const uint8_t[]){ 64, 128, 191, 255 } : (const uint8_t[]){ 0, 0, 0, 0 }, 4);
        }
    }
    gaps_same_u8(got, want, sizeof(want), 1, "argbuf.vertex", "vertex: a vertex function takes its positions through a pointer, a shift from a "
                 "texture and its colour from a value, all in its argument buffer");
    return true;
}

/* --- compute ----------------------------------------------------------------------------------------------------- */

static bool ab_compute(struct amt *t, id<MTLLibrary> lib)
{
    enum { KN = 8 };
    static const uint8_t base[4] = { 20, 40, 60, 80 };
    static uint8_t want[KN * KN * 4];
    float add[KN][4];
    id<MTLComputePipelineState> pso = amt_compute_pipeline(t, lib, @"ab_kernel", "compute");
    id<MTLArgumentEncoder> enc = [ab_function(lib, @"ab_kernel") newArgumentEncoderWithBufferIndex:0];
    id<MTLTexture> src = gaps_texture(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, KN, KN, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    id<MTLTexture> dst = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, KN, KN, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
    id<MTLBuffer> count = [t->dev newBufferWithLength:KN * KN * 4 options:MTLResourceStorageModeShared];
    uint8_t texels[KN * KN * 4];

    NEED(pso && enc && src && dst && count, "compute: a pipeline state of a kernel with an argument buffer, and an encoder for it");
    for (unsigned i = 0; i < KN * KN; i++)
        memcpy(texels + 4 * i, base, 4);
    [src replaceRegion:MTLRegionMake2D(0, 0, KN, KN) mipmapLevel:0 withBytes:texels bytesPerRow:KN * 4];
    for (unsigned y = 0; y < KN; y++)
        for (int c = 0; c < 4; c++)
            add[y][c] = (c == 0 ? 10.0f * y : c == 3 ? 100.0f : 0.0f) / 255.0f;
    id<MTLBuffer> adds = [t->dev newBufferWithBytes:add length:sizeof(add) options:MTLResourceStorageModeShared];
    id<MTLBuffer> args = [t->dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
    [enc setArgumentBuffer:args offset:0];
    [enc setTexture:src atIndex:0];
    [enc setTexture:dst atIndex:1];
    [enc setBuffers:(const id<MTLBuffer>[]){ adds, count } offsets:(const NSUInteger[]){ 0, 0 } withRange:NSMakeRange(2, 2)];
    *(uint32_t *)[enc constantDataAtIndex:4] = KN;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:pso];
    [ce useResource:src usage:MTLResourceUsageRead];
    [ce useResource:dst usage:MTLResourceUsageWrite];
    [ce useResources:(const id<MTLResource>[]){ adds, count } count:2 usage:MTLResourceUsageRead | MTLResourceUsageWrite];
    [ce setBuffer:args offset:0 atIndex:0];
    [ce dispatchThreadgroups:MTLSizeMake(KN / 4, KN / 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
    [ce endEncoding];
    if (!amt_commit_wait(cb, "compute"))
        return true;
    size_t off = 0;
    for (uint32_t i = 0; i < KN * KN; i++)
        off += ((const uint32_t *)count.contents)[i] != i % KN + 100 * (i / KN) + 7;
    CHECK(!off, "compute: a kernel writes the buffer that its argument buffer points to, each thread its own word (%zu of %d wrong)", off, KN * KN);
    amt_record("argbuf.compute.buffer", 'B', 0, count.contents, KN * KN * 4);
    for (unsigned y = 0; y < KN; y++)
        for (unsigned x = 0; x < KN; x++)
            for (int c = 0; c < 4; c++)
                want[4 * (y * KN + x) + c] = u8(base[c] / 255.0f + add[y][c]);
    gaps_same_u8(amt_read(t, dst, 0, 0, 4, "compute"), want, sizeof(want), 1, "argbuf.compute.texture", "compute: a kernel reads the texture and "
                 "the buffer its argument buffer names and writes the texture it names");
    return true;
}

/* --- kinds ------------------------------------------------------------------------------------------------------- */

static bool ab_kinds(struct amt *t, id<MTLLibrary> lib)
{
    enum { W = 12, H = 2 };
    static const uint8_t cube_x[4] = { 10, 200, 30, 255 }, layer2[4] = { 40, 50, 220, 255 }, plane1[4] = { 230, 60, 70, 255 },
                         sample1[4] = { 15, 25, 35, 255 }, other[4] = { 1, 2, 3, 4 };
    static uint8_t want[W * H * 4];
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"ab_kinds", MTLPixelFormatRGBA8Unorm, nil, "kinds");
    id<MTLArgumentEncoder> enc = [ab_function(lib, @"ab_kinds") newArgumentEncoderWithBufferIndex:0];
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget);
    id<MTLTexture> cube = gaps_texture(t, MTLTextureTypeCube, MTLPixelFormatRGBA8Unorm, 2, 2, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    id<MTLTexture> layers = gaps_texture(t, MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 2, 2, 3, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    id<MTLTexture> depth = gaps_texture(t, MTLTextureType2D, MTLPixelFormatDepth32Float, 2, 2, 1, 1, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget,
                                        MTLStorageModePrivate);
    id<MTLTexture> counts = gaps_texture(t, MTLTextureType2D, MTLPixelFormatRGBA8Uint, 2, 2, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    id<MTLTexture> ms = gaps_texture(t, MTLTextureType2DMultisample, MTLPixelFormatRGBA8Unorm, 2, 2, 1, 4, MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget,
                                     MTLStorageModePrivate);
    MTLTextureDescriptor *vd = [MTLTextureDescriptor new];
    uint8_t texels[16];

    vd.textureType = MTLTextureType3D;
    vd.pixelFormat = MTLPixelFormatRGBA8Unorm;
    vd.width = vd.height = vd.depth = 2;
    vd.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> volume = [t->dev newTextureWithDescriptor:vd];
    id<MTLSamplerState> less = ab_sampler(t, MTLSamplerMinMagFilterNearest, ^(MTLSamplerDescriptor *d) { d.compareFunction = MTLCompareFunctionLess; });
    id<MTLSamplerState> smp = ab_sampler(t, MTLSamplerMinMagFilterNearest, nil);
    NEED(pso && enc && target && cube && layers && volume && depth && counts && ms && less && smp, "kinds: a pipeline state, an encoder and a "
         "texture of every kind");
    /* each texture: the colour that is to be read where it is to be read, another one elsewhere */
    for (NSUInteger face = 0; face < 6; face++) {
        for (int i = 0; i < 4; i++)
            memcpy(texels + 4 * i, face == 1 ? cube_x : other, 4);
        [cube replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 slice:face withBytes:texels bytesPerRow:8 bytesPerImage:16];
    }
    for (NSUInteger layer = 0; layer < 3; layer++) {
        for (int i = 0; i < 4; i++)
            memcpy(texels + 4 * i, layer == 2 ? layer2 : other, 4);
        [layers replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 slice:layer withBytes:texels bytesPerRow:8 bytesPerImage:16];
    }
    for (NSUInteger z = 0; z < 2; z++) {
        for (int i = 0; i < 4; i++)
            memcpy(texels + 4 * i, z == 1 ? plane1 : other, 4);
        [volume replaceRegion:MTLRegionMake3D(0, 0, z, 2, 2, 1) mipmapLevel:0 slice:0 withBytes:texels bytesPerRow:8 bytesPerImage:16];
    }
    for (int i = 0; i < 4; i++)
        memcpy(texels + 4 * i, i == 1 ? (const uint8_t[]){ 11, 22, 33, 44 } : other, 4);
    [counts replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texels bytesPerRow:8];
    /* the depth texture cleared to 0.5, the multisampled one to a colour: by passes */
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MTLRenderPassDescriptor *dp = [MTLRenderPassDescriptor renderPassDescriptor];
    dp.depthAttachment.texture = depth;
    dp.depthAttachment.loadAction = MTLLoadActionClear;
    dp.depthAttachment.storeAction = MTLStoreActionStore;
    dp.depthAttachment.clearDepth = 0.5;
    [[cb renderCommandEncoderWithDescriptor:dp] endEncoding];
    [[cb renderCommandEncoderWithDescriptor:amt_pass(ms, sample1[0] / 255.0, sample1[1] / 255.0, sample1[2] / 255.0, 1.0)] endEncoding];
    NEED(amt_commit_wait(cb, "kinds"), "kinds: the depth and the multisampled texture are cleared");

    id<MTLBuffer> args = [t->dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
    [enc setArgumentBuffer:args offset:0];
    [enc setTextures:(const id<MTLTexture>[]){ cube, layers, volume, depth, counts, ms } withRange:NSMakeRange(0, 6)];
    [enc setSamplerStates:(const id<MTLSamplerState>[]){ smp, less } withRange:NSMakeRange(6, 2)];
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> e) {
        [e useResources:(const id<MTLResource>[]){ cube, layers, volume, depth, counts, ms } count:6 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:args offset:0 atIndex:0];
    }, "kinds");
    for (unsigned y = 0; y < H; y++) {
        for (unsigned x = 0; x < W; x++) {
            /* (the comparison is "the value given is less than the texel": 0.25 is less than the 0.5 there, 0.75 is not) */
            static const uint8_t compared[4] = { 255, 0, 0, 255 }, counted[4] = { 11, 22, 33, 44 };
            const uint8_t *c = x / 2 == 0 ? cube_x : x / 2 == 1 ? layer2 : x / 2 == 2 ? plane1 : x / 2 == 3 ? compared : x / 2 == 4 ? counted : sample1;

            memcpy(want + 4 * (y * W + x), c, 4);
        }
    }
    gaps_same_u8(got, want, sizeof(want), 1, "argbuf.kinds", "kinds: a cube, an array, a 3D, a depth (with a comparing sampler), an integer and a "
                 "multisampled texture, all members of one argument buffer, a column each");
    return true;
}

/* --- arrays ------------------------------------------------------------------------------------------------------ */

static bool ab_arrays(struct amt *t, id<MTLLibrary> lib)
{
    static uint8_t want[RN * RN * 4];
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"ab_lists", MTLPixelFormatRGBA8Unorm, nil, "arrays");
    id<MTLArgumentEncoder> enc = [ab_function(lib, @"ab_lists") newArgumentEncoderWithBufferIndex:0];
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, RN, RN, MTLTextureUsageRenderTarget);
    id<MTLTexture> texs[4];
    id<MTLSamplerState> smps[2];

    NEED(pso && enc && target, "arrays: a pipeline state of a function whose argument buffer has an array of textures and an array of samplers");
    for (int k = 0; k < 4; k++)
        NEED((texs[k] = ab_solid(t, g_colors[k])), "arrays: a texture");
    smps[0] = ab_sampler(t, MTLSamplerMinMagFilterNearest, nil);
    smps[1] = ab_sampler(t, MTLSamplerMinMagFilterNearest, ^(MTLSamplerDescriptor *d) {
        d.sAddressMode = d.tAddressMode = MTLSamplerAddressModeClampToBorderColor;
        d.borderColor = MTLSamplerBorderColorOpaqueWhite;
    });
    NEED(smps[0] && smps[1], "arrays: two samplers");
    id<MTLBuffer> args = [t->dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
    [enc setArgumentBuffer:args offset:0];
    [enc setTextures:texs withRange:NSMakeRange(0, 4)];
    [enc setSamplerStates:smps withRange:NSMakeRange(4, 2)];
    id<MTLTexture> __strong *const tex = texs;      /* (a block does not take an array) */
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> e) {
        [e useResources:(const id<MTLResource>[]){ tex[0], tex[1], tex[2], tex[3] } count:4 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:args offset:0 atIndex:0];
    }, "arrays");
    for (unsigned y = 0; y < RN; y++) {
        for (unsigned x = 0; x < RN; x++) {
            static const uint8_t white[4] = { 255, 255, 255, 255 };
            /* outside the texture: its edge with the first sampler, the border with the second */
            const bool border = y % 2 == 1 && y / 4 % 2 == 1;

            memcpy(want + 4 * (y * RN + x), border ? white : g_colors[x / 2 % 4], 4);
        }
    }
    gaps_same_u8(got, want, sizeof(want), 0, "argbuf.arrays", "arrays: every fragment picks its member of an array of four textures and of an "
                 "array of two samplers in the argument buffer");
    return true;
}

/* --- an array of buffers in metal::array ---------------------------------------------------------------------------- */

static bool ab_wrapped(struct amt *t, id<MTLLibrary> lib)
{
    static uint8_t want[RN * RN * 4];
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"ab_wrapped", MTLPixelFormatRGBA8Unorm, nil, "wrapped");
    id<MTLArgumentEncoder> enc = [ab_function(lib, @"ab_wrapped") newArgumentEncoderWithBufferIndex:0];
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, RN, RN, MTLTextureUsageRenderTarget);
    id<MTLBuffer> blocks = [t->dev newBufferWithLength:512 options:MTLResourceStorageModeShared];

    NEED(pso && enc && target && blocks, "wrapped: a pipeline state of a function whose argument buffer has a metal::array of two buffers");
    CHECK(enc.encodedLength >= 32, "wrapped: the encoder's length holds two pointers and a float4 (%lu)", (unsigned long)enc.encodedLength);
    /* (the two blocks in one buffer, the second 256 bytes in, as a browser binds two ranges of a uniform buffer) */
    memset(blocks.contents, 0, blocks.length);
    for (int k = 0; k < 2; k++)
        for (int c = 0; c < 4; c++)
            ((float *)((uint8_t *)blocks.contents + 256 * k))[c] = g_colors[k][c] / 255.0f;
    id<MTLBuffer> args = [t->dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
    memset(args.contents, 0xee, args.length);
    [enc setArgumentBuffer:args offset:0];
    [enc setBuffer:blocks offset:0 atIndex:0];
    [enc setBuffer:blocks offset:256 atIndex:1];
    float *tint = [enc constantDataAtIndex:2];
    NEED(tint, "wrapped: the member behind the array has a place (constantDataAtIndex:)");
    CHECK((uint8_t *)tint - (uint8_t *)args.contents == 16, "wrapped: the member behind the array of two pointers is 16 bytes in (%td)",
          (uint8_t *)tint - (uint8_t *)args.contents);
    tint[0] = tint[1] = tint[3] = 0.0f;
    tint[2] = 77 / 255.0f;
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> e) {
        [e useResource:blocks usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:args offset:0 atIndex:0];
    }, "wrapped");
    for (unsigned y = 0; y < RN; y++) {
        for (unsigned x = 0; x < RN; x++) {
            uint8_t *w = want + 4 * (y * RN + x);

            memcpy(w, g_colors[x / 2 % 2], 4);
            w[2] = 77;
        }
    }
    gaps_same_u8(got, want, sizeof(want), 1, "argbuf.wrapped", "wrapped: every fragment reads its block through an array of two buffers "
                 "that is a metal::array in the argument buffer, and the member behind it");
    return true;
}

/* --- null -------------------------------------------------------------------------------------------------------- */

static bool ab_null(struct amt *t, id<MTLLibrary> lib)
{
    static const uint8_t color[4] = { 9, 150, 9, 255 };
    static uint8_t want[RN * RN * 4];
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"ab_null", MTLPixelFormatRGBA8Unorm, nil, "null");
    id<MTLArgumentEncoder> enc = [ab_function(lib, @"ab_null") newArgumentEncoderWithBufferIndex:0];
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, RN, RN, MTLTextureUsageRenderTarget);
    id<MTLTexture> tex = ab_solid(t, color);

    NEED(pso && enc && target && tex, "null: a pipeline state and an encoder");
    id<MTLBuffer> args = [t->dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
    memset(args.contents, 0xee, args.length);
    [enc setArgumentBuffer:args offset:0];
    [enc setTexture:tex atIndex:0];
    [enc setTexture:nil atIndex:1];
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> e) {
        [e useResource:tex usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:args offset:0 atIndex:0];
    }, "null");
    for (unsigned i = 0; i < RN * RN; i++)
        memcpy(want + 4 * i, (const uint8_t[]){ 0, 150, 255, 255 }, 4);
    gaps_same_u8(got, want, sizeof(want), 0, "argbuf.null", "null: a member that was set to no texture is null to the function "
                 "(is_null_texture), and the one beside it is not");
    return true;
}

/* --- heap -------------------------------------------------------------------------------------------------------- */

static bool ab_heap(struct amt *t, id<MTLLibrary> lib)
{
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"ab_fs", MTLPixelFormatRGBA8Unorm, nil, "heap");
    id<MTLArgumentEncoder> enc = [ab_function(lib, @"ab_fs") newArgumentEncoderWithBufferIndex:1];
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2 height:2 mipmapped:NO];
    id<MTLTexture> staging[4], inheap[4];

    NEED(pso && enc, "heap: the pipeline state and an encoder");
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead;
    const MTLSizeAndAlign need = [t->dev heapTextureSizeAndAlignWithDescriptor:td];
    hd.storageMode = MTLStorageModePrivate;
    hd.size = 4 * ab_round(need.size, need.align) + need.align;
    id<MTLHeap> heap = [t->dev newHeapWithDescriptor:hd];
    NEED(heap, "heap: a heap for four textures");
    /* the heap's textures are private: filled by copies */
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (int k = 0; k < 4; k++) {
        staging[k] = ab_solid(t, g_colors[k]);
        inheap[k] = [heap newTextureWithDescriptor:td];
        NEED(staging[k] && inheap[k], "heap: a texture of the heap");
        [blit copyFromTexture:staging[k] toTexture:inheap[k]];
    }
    [blit endEncoding];
    NEED(amt_commit_wait(cb, "heap"), "heap: the heap's textures are filled");
    const NSUInteger stride = ab_round(enc.encodedLength, 256);
    id<MTLTexture> __strong *const mine = inheap;   /* (a block does not take an array) */
    return ab_strips(t, pso, stride, 0, "argbuf.heap", "heap: textures of an MTLHeap named in argument buffers, the heap given to the pass with "
                     "useHeap:",
                     ^(id<MTLBuffer> buf, NSUInteger offset, unsigned k, id<MTLTexture> tex, id<MTLSamplerState> smp, id<MTLBuffer> tints) {
        [enc setArgumentBuffer:buf startOffset:0 arrayElement:0];
        [enc setArgumentBuffer:buf offset:offset];
        [enc setTexture:mine[k] atIndex:0];
        [enc setSamplerState:smp atIndex:1];
        [enc setBuffer:tints offset:0 atIndex:2];
        *(float *)[enc constantDataAtIndex:3] = 1.0f;
        *(uint32_t *)[enc constantDataAtIndex:4] = (k + 1) % 4;
    }, ^(id<MTLRenderCommandEncoder> e) {
        [e useHeap:heap stages:MTLRenderStageFragment];
    });
}

/* --- nested ------------------------------------------------------------------------------------------------------ */

static bool ab_nested(struct amt *t, id<MTLLibrary> lib)
{
    static const uint8_t in_color[4] = { 100, 20, 30, 200 }, own_color[4] = { 5, 240, 15, 255 };
    static uint8_t want[RN * RN * 4];
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"ab_nested", MTLPixelFormatRGBA8Unorm, nil, "nested");
    id<MTLArgumentEncoder> outer = [ab_function(lib, @"ab_nested") newArgumentEncoderWithBufferIndex:0];
    id<MTLArgumentEncoder> inner = [outer newArgumentEncoderForBufferAtIndex:0];
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, RN, RN, MTLTextureUsageRenderTarget);
    id<MTLTexture> a = ab_solid(t, in_color), b = ab_solid(t, own_color);
    id<MTLSamplerState> smp = ab_sampler(t, MTLSamplerMinMagFilterNearest, nil);

    NEED(pso && outer && target && a && b && smp, "nested: a pipeline state of a function whose argument buffer points to another");
    NEED(inner, "nested: newArgumentEncoderForBufferAtIndex: gives the encoder of the argument buffer that is pointed to");
    id<MTLBuffer> outer_buf = [t->dev newBufferWithLength:outer.encodedLength options:MTLResourceStorageModeShared];
    id<MTLBuffer> inner_buf = [t->dev newBufferWithLength:256 + inner.encodedLength options:MTLResourceStorageModeShared];
    [inner setArgumentBuffer:inner_buf offset:256];
    [inner setTexture:a atIndex:0];
    memcpy([inner constantDataAtIndex:1], (const float[4]){ 0.0f, 50 / 255.0f, 0.0f, 0.0f }, 16);
    [outer setArgumentBuffer:outer_buf offset:0];
    [outer setBuffer:inner_buf offset:256 atIndex:0];
    [outer setSamplerState:smp atIndex:1];
    [outer setTexture:b atIndex:2];
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> e) {
        [e useResources:(const id<MTLResource>[]){ a, b, inner_buf } count:3 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:outer_buf offset:0 atIndex:0];
    }, "nested");
    for (unsigned i = 0; i < RN * RN; i++)
        memcpy(want + 4 * i, i % RN < 4 ? (const uint8_t[]){ 100, 70, 30, 200 } : own_color, 4);
    gaps_same_u8(got, want, sizeof(want), 1, "argbuf.nested", "nested: the left half from the texture and the value of an argument buffer that "
                 "the function's own points to, the right half from the function's own");
    return true;
}

/* --- indexed ----------------------------------------------------------------------------------------------------- */

struct ab_item {
    MTLResourceID tex;
    MTLResourceID smp;
    float tint[4];
};

/* An array of `count` argument buffers behind one pointer, a pixel each: the picture is per_row wide. */
static bool ab_indexed_run(struct amt *t, id<MTLRenderPipelineState> pso, uint32_t per_row, uint32_t rows, const char *record, const char *what)
{
    const uint32_t count = per_row * rows;
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, per_row, rows, MTLTextureUsageRenderTarget);
    id<MTLSamplerState> smp = ab_sampler(t, MTLSamplerMinMagFilterNearest, nil);
    id<MTLBuffer> items = [t->dev newBufferWithLength:count * sizeof(struct ab_item) options:MTLResourceStorageModeShared];
    NSMutableArray<id<MTLTexture>> *texs = [NSMutableArray new];
    uint8_t *want = malloc(count * 4);
    struct ab_item *item = items.contents;

    NEED(pso && target && smp && items && want, "%s: a pipeline state, a target and a buffer for %u argument buffers", what, count);
    for (uint32_t i = 0; i < count; i++) {
        /* a colour of its own for every one */
        const uint8_t color[4] = { (uint8_t)(i * 7), (uint8_t)(i * 13 >> 2), (uint8_t)(255 - i % 251), 255 };
        id<MTLTexture> tex = ab_solid(t, color);

        if (!tex) {
            free(want);
            NEED(tex, "%s: texture %u of %u", what, i, count);
        }
        [texs addObject:tex];
        item[i].tex = tex.gpuResourceID;
        item[i].smp = smp.gpuResourceID;
        item[i].tint[0] = item[i].tint[1] = item[i].tint[2] = item[i].tint[3] = 0.0f;
        item[i].tint[1] = (i & 1) ? 16 / 255.0f : 0.0f;
        memcpy(want + 4 * i, color, 4);
        want[4 * i + 1] = u8(color[1] / 255.0f + item[i].tint[1]);
    }
    NSData *got = gaps_draw(t, pso, target, 4, ^(id<MTLRenderCommandEncoder> e) {
        for (id<MTLTexture> tex in texs)
            [e useResource:tex usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        [e setFragmentBuffer:items offset:0 atIndex:0];
        [e setFragmentBytes:&per_row length:4 atIndex:1];
    }, what);
    gaps_same_u8(got, want, count * 4, 1, record, "%s", what);
    free(want);
    return true;
}

static bool ab_indexed(struct amt *t, id<MTLLibrary> lib)
{
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"gaps_vs", @"ab_indexed", MTLPixelFormatRGBA8Unorm, nil, "indexed");

    ab_indexed_run(t, pso, 4, 4, "argbuf.indexed", "indexed: sixteen argument buffers behind one pointer, each fragment reads the texture, the "
                   "sampler and the value of its own");
    ab_indexed_run(t, pso, 40, 25, "argbuf.indexed.many", "indexed: a thousand argument buffers that name a thousand textures, a pixel each");
    return true;
}

/* --- written ----------------------------------------------------------------------------------------------------- */

struct ab_slot {
    MTLResourceID dst;
    MTLResourceID src[2];
};

static bool ab_written(struct amt *t, id<MTLLibrary> lib)
{
    enum { KW = 8, KH = 8 };
    static uint8_t want[KW * KH * 4];
    id<MTLComputePipelineState> pso = amt_compute_pipeline(t, lib, @"ab_written", "written");
    id<MTLBuffer> slots = [t->dev newBufferWithLength:2 * sizeof(struct ab_slot) options:MTLResourceStorageModeShared];
    id<MTLTexture> dst[2], src[4];
    struct ab_slot *slot = slots.contents;

    NEED(pso && slots, "written: a pipeline state of a kernel that writes a texture named in an element of an array of argument buffers");
    for (int i = 0; i < 2; i++)
        NEED((dst[i] = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, KW, KH, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget)),
             "written: a texture to write");
    for (int i = 0; i < 4; i++)
        NEED((src[i] = ab_solid(t, g_colors[i])), "written: a texture to read");
    for (int i = 0; i < 2; i++) {
        slot[i].dst = dst[i].gpuResourceID;
        slot[i].src[0] = src[2 * i].gpuResourceID;
        slot[i].src[1] = src[2 * i + 1].gpuResourceID;
    }
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    for (int i = 0; i < 2; i++)
        [[cb renderCommandEncoderWithDescriptor:amt_pass(dst[i], 0, 0, 0, 0)] endEncoding];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    [ce setComputePipelineState:pso];
    [ce useResources:(const id<MTLResource>[]){ dst[0], dst[1] } count:2 usage:MTLResourceUsageWrite];
    [ce useResources:(const id<MTLResource>[]){ src[0], src[1], src[2], src[3] } count:4 usage:MTLResourceUsageRead];
    [ce setBuffer:slots offset:0 atIndex:0];
    [ce dispatchThreadgroups:MTLSizeMake(KW / 4, KH / 4, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
    [ce endEncoding];
    if (!amt_commit_wait(cb, "written"))
        return true;
    for (unsigned i = 0; i < 2; i++) {
        char record[48];

        /* element i writes its texture in the columns 4 i to 4 i + 3, from its first source in the upper half
         * and its second in the lower; the rest stays cleared */
        for (unsigned y = 0; y < KH; y++)
            for (unsigned x = 0; x < KW; x++)
                memcpy(want + 4 * (y * KW + x), x / 4 == i ? g_colors[2 * i + y / 4 % 2] : (const uint8_t[]){ 0, 0, 0, 0 }, 4);
        snprintf(record, sizeof(record), "argbuf.written.%u", i);
        gaps_same_u8(amt_read(t, dst[i], 0, 0, 4, "written"), want, sizeof(want), 0, record, "written: element %u of an array of argument buffers "
                     "names a texture that the kernel writes and an array of two that it reads", i);
    }
    return true;
}

/* --- tail: an array of textures and a written texture in an argument buffer that is given directly -------------- */

static bool ab_tail(struct amt *t, id<MTLLibrary> lib)
{
    enum { KW = 6, KH = 4 };
    static uint8_t want[KW * KH * 4];
    id<MTLComputePipelineState> pso = amt_compute_pipeline(t, lib, @"ab_tail", "tail");
    id<MTLArgumentEncoder> enc = [ab_function(lib, @"ab_tail") newArgumentEncoderWithBufferIndex:0];
    id<MTLSamplerState> smp = ab_sampler(t, MTLSamplerMinMagFilterNearest, nil);
    id<MTLTexture> src[3];

    NEED(pso && enc && smp, "tail: a pipeline state of a kernel whose argument buffer has an array of textures and a written texture");
    for (int i = 0; i < 3; i++)
        NEED((src[i] = ab_solid(t, g_colors[i])), "tail: a texture to read");
    for (unsigned y = 0; y < KH; y++)
        for (unsigned x = 0; x < KW; x++)
            memcpy(want + 4 * (y * KW + x), g_colors[x % 3], 4);
    /* twice: the argument buffer filled before the dispatch is encoded, and filled by a copy that the card makes
     * earlier in the command buffer (what the buffer holds while the dispatch is encoded names nothing) */
    for (int late = 0; late < 2; late++) {
        id<MTLBuffer> args = [t->dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
        id<MTLBuffer> staged = [t->dev newBufferWithLength:enc.encodedLength options:MTLResourceStorageModeShared];
        id<MTLTexture> dst = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, KW, KH, MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        NEED(args && staged && dst, "tail: the buffers and a texture to write");
        [enc setArgumentBuffer:late ? staged : args offset:0];
        [enc setTextures:src withRange:NSMakeRange(0, 3)];
        [enc setTexture:dst atIndex:3];
        [enc setSamplerState:smp atIndex:4];
        if (late) {
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

            [blit copyFromBuffer:staged sourceOffset:0 toBuffer:args destinationOffset:0 size:enc.encodedLength];
            [blit endEncoding];
        }
        id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
        [ce setComputePipelineState:pso];
        [ce useResources:(const id<MTLResource>[]){ src[0], src[1], src[2] } count:3 usage:MTLResourceUsageRead];
        [ce useResource:dst usage:MTLResourceUsageWrite];
        [ce setBuffer:args offset:0 atIndex:0];
        [ce dispatchThreadgroups:MTLSizeMake(KW / 2, KH / 2, 1) threadsPerThreadgroup:MTLSizeMake(2, 2, 1)];
        [ce endEncoding];
        if (!amt_commit_wait(cb, "tail"))
            return true;
        gaps_same_u8(amt_read(t, dst, 0, 0, 4, "tail"), want, sizeof(want), 0, late ? "argbuf.tail.late" : "argbuf.tail",
                     late ? "tail: the same from an argument buffer whose bytes a copy earlier in the command buffer brings" :
                            "tail: a kernel samples the member of an array of three textures that its column names and writes the texture "
                            "that the same argument buffer names");
    }
    return true;
}

/* --- the part ---------------------------------------------------------------------------------------------------- */

bool amt_part_argbuf(struct amt *t)
{
    id<MTLLibrary> lib = amt_library(t, g_source, "argbuf");

    NEED(lib, "argbuf: the library of functions with argument buffers");
    amt_note("argumentBuffersSupport: tier %lu; maxArgumentBufferSamplerCount: %lu", (unsigned long)t->dev.argumentBuffersSupport + 1,
             (unsigned long)t->dev.maxArgumentBufferSamplerCount);
    CHECK(t->dev.maxArgumentBufferSamplerCount >= 16, "argbuf: the device takes at least sixteen different samplers in argument buffers (%lu)",
          (unsigned long)t->dev.maxArgumentBufferSamplerCount);
    RUN("layout", ab_layout(t, lib));
    RUN("render", ab_render(t, lib));
    RUN("vertex", ab_vertex(t, lib));
    RUN("compute", ab_compute(t, lib));
    RUN("direct", ab_direct(t, lib));
    RUN("kinds", ab_kinds(t, lib));
    RUN("arrays", ab_arrays(t, lib));
    RUN("wrapped", ab_wrapped(t, lib));
    RUN("null", ab_null(t, lib));
    RUN("heap", ab_heap(t, lib));
    RUN("late", ab_late(t, lib));
    RUN("tail", ab_tail(t, lib));
    if (amt_want("nested") && ab_tier2(t, "nested: an argument buffer that points to another (tier 2)"))
        RUN("nested", ab_nested(t, lib));
    if (amt_want("indexed") && ab_tier2(t, "indexed: an array of argument buffers indexed by a value (tier 2)"))
        RUN("indexed", ab_indexed(t, lib));
    if (amt_want("written") && ab_tier2(t, "written: a written texture in an element of an array of argument buffers (tier 2)"))
        RUN("written", ab_written(t, lib));
    return true;
}
