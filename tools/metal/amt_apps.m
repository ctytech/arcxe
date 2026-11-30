/* SPDX-License-Identifier: MIT */
/*
 * The part "apps" of tools/arcxe-metal: what programs nobody here wrote asked of the driver once every program
 * was given a device (2026-11-30: some thirty of macOS's own programs started on the card, docs/HANDOFF.md).
 * Each case is what one of them did, written against the public interface, so that the same program runs on a
 * device of Apple's (arcxe-metal --ref) and on the card.
 *
 *   apps.cursor        a fragment function that looks an element up in a buffer by bisection, keeping the place it has
 *                      reached as a pointer that a loop moves, and one that reads through one of two pointers:
 *                      SwiftUI's renderer draws every path so (RenderBox, path_*_vertex), and its gradients walk a
 *                      buffer of bytes the same way, through casts. The translator makes the pointer an index,
 *                      or a number of bytes (translator/.../native/buffer_cursor.rs)
 *   apps.linked        a fragment function that calls a [[visible]] function by name, the pipeline's descriptor
 *                      linking the function that answers (privateFunctions), caller and callee each with a
 *                      sampler of their own; and the callee made under the caller's name from another one
 *                      (specializedName). SwiftUI's custom effects (custom_effect_fragment, custom_fn)
 *   apps.srgb_usage    an sRGB texture made for all three usages, which no card that is not Apple's writes from
 *                      a function and programs name all the same (AvatarKit's snapshot of a Memoji)
 *   apps.fence         a fence from the device, handed to an encoder, and what a queue says of its priority
 */
#import "amt.h"

/* --- apps.cursor ---------------------------------------------------------------------------------------------- */

struct seg {
    int32_t end;
    float scale;
    float a[2], b[2], c[2];
};

static NSString *const k_cursor =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     /* (fragment functions, as SwiftUI's are: a kernel with such pointers is built another way, on its buffers'
      * addresses, and has been since Metal Performance Shaders' kernels were tried. Fragment x of a strip one
      * pixel high does what thread x of a kernel would.) */
     "struct Strip { float4 pos [[position]]; };\n"
     "vertex Strip vs_strip(uint vid [[vertex_id]])\n"
     "{\n"
     "    Strip o;\n"
     "    o.pos = float4((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0, 0.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "struct Seg { int end; float scale; packed_float2 a; packed_float2 b; packed_float2 c; };\n"
     /* the first element is a header: its `end` is the number of segments behind it. Segment i begins at `end`. */
     "fragment float4 fs_bisect(Strip in [[stage_in]], const device Seg *segs [[buffer(0)]])\n"
     "{\n"
     "    int index = int(in.pos.x);\n"
     "    int n = segs[0].end;\n"
     "    const device Seg *p = segs + 1;\n"
     "    while (n > 1) {\n"
     "        int step = n >> 1;\n"
     "        const device Seg *mid = p + step;\n"
     "        if (mid->end > index) {\n"
     "            n = step;\n"
     "        } else {\n"
     "            p = mid;\n"
     "            n -= step;\n"
     "        }\n"
     "    }\n"
     "    return float4(float(p->end), p->scale * float(index - p->end), p->a.x + p->c.y, p[-1].b.x);\n"
     "}\n"
     /* the same over a buffer the function knows as bytes: records of `stride` bytes that begin with a stop, as
      * SwiftUI's renderer keeps a gradient's (RenderBox, sample_stops_binary) */
     "struct Stop { half x; half y; };\n"
     "struct Walk { uint count; uint stride; };\n"
     "fragment float4 fs_stops(Strip in [[stage_in]], const device void *stops [[buffer(0)]], constant Walk &walk [[buffer(2)]])\n"
     "{\n"
     "    const device Stop *p = (const device Stop *)stops;\n"
     "    int n = int(walk.count);\n"
     "    half t = half(floor(in.pos.x));\n"
     "    while (n > 1) {\n"
     "        int step = n >> 1;\n"
     "        const device Stop *mid = (const device Stop *)((const device char *)p + step * walk.stride);\n"
     "        if (t >= mid->x) {\n"
     "            p = mid;\n"
     "            n -= step;\n"
     "        } else {\n"
     "            n = step;\n"
     "        }\n"
     "    }\n"
     "    return float4(float(p->x), float(p->y), float(p[1].x), float(p[2].y));\n"
     "}\n"
     /* ... and over the stops of a union in a constant buffer (RenderBox, Gradient::color) */
     "union Small { Stop stops[24]; float4 pad[6]; };\n"
     "fragment float4 fs_small(Strip in [[stage_in]], constant Small &small [[buffer(0)]], constant Walk &walk [[buffer(2)]])\n"
     "{\n"
     "    const constant Stop *p = &small.stops[0];\n"
     "    int n = int(walk.count);\n"
     "    half t = half(floor(in.pos.x));\n"
     "    while (n > 1) {\n"
     "        int step = n >> 1;\n"
     "        const constant Stop *mid = (const constant Stop *)((const constant char *)p + step * walk.stride);\n"
     "        if (t >= mid->x) {\n"
     "            p = mid;\n"
     "            n -= step;\n"
     "        } else {\n"
     "            n = step;\n"
     "        }\n"
     "    }\n"
     "    return float4(float(p->x), float(p->y), float(p[1].x), float(n));\n"
     "}\n"
     "struct Pick { uint which; uint i; uint j; uint pad; };\n"
     "fragment float4 fs_either(Strip in [[stage_in]], const device Seg *segs [[buffer(0)]], constant Pick &pick [[buffer(2)]])\n"
     "{\n"
     "    uint x = uint(in.pos.x);\n"
     "    const device Seg *p = ((x ^ pick.which) & 1) ? segs + pick.i + x : segs + pick.j;\n"
     "    return float4(float(p->end), p->scale, p->b.y, p->c.x);\n"
     "}\n";

/* Draws a strip `width` pixels wide and one high with the fragment function and what it reads at buffer indices
 * 0 and 2, into a target of four floats a pixel; `got` gets width * 4 floats. */
static bool apps_strip(struct amt *t, id<MTLRenderPipelineState> pipeline, id<MTLBuffer> first, const void *bytes, NSUInteger length,
                       int width, float *got, const char *what)
{
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA32Float, (NSUInteger)width, 1, MTLTextureUsageRenderTarget);
    NEED(target, "%s: a target of four floats a pixel", what);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, -5, -5, -5, -5)];
    NEED(e, "%s: a render encoder", what);
    [e setRenderPipelineState:pipeline];
    [e setFragmentBuffer:first offset:0 atIndex:0];
    if (bytes)
        [e setFragmentBytes:bytes length:length atIndex:2];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
    if (!amt_commit_wait(cb, what))
        return false;
    NSData *read = amt_read(t, target, 0, 0, 16, what);
    if (!read || read.length < (NSUInteger)width * 16)
        return false;
    memcpy(got, read.bytes, (size_t)width * 16);
    return true;
}

static bool apps_cursor(struct amt *t)
{
    enum { SEGS = 37, THREADS = 64 };
    id<MTLLibrary> lib = amt_library(t, k_cursor, "cursor");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> bisect = amt_pipeline(t, lib, @"vs_strip", @"fs_bisect", MTLPixelFormatRGBA32Float, nil, "cursor.bisect");
    id<MTLRenderPipelineState> either = amt_pipeline(t, lib, @"vs_strip", @"fs_either", MTLPixelFormatRGBA32Float, nil, "cursor.either");
    id<MTLRenderPipelineState> by_bytes = amt_pipeline(t, lib, @"vs_strip", @"fs_stops", MTLPixelFormatRGBA32Float, nil, "cursor.bytes");
    id<MTLRenderPipelineState> in_union = amt_pipeline(t, lib, @"vs_strip", @"fs_small", MTLPixelFormatRGBA32Float, nil, "cursor.union");
    if (!bisect || !either || !by_bytes || !in_union)
        return false;
    id<MTLBuffer> segs = [t->dev newBufferWithLength:(SEGS + 1) * sizeof(struct seg) options:MTLResourceStorageModeShared];
    NEED(segs, "cursor: a buffer");
    static float got[THREADS * 4];
    struct seg *s = segs.contents;
    memset(s, 0, (SEGS + 1) * sizeof(*s));
    s[0].end = SEGS;
    s[0].b[0] = -7.0f;
    /* segment k (element k + 1) begins at an index that grows unevenly: 0, 1, 3, 4, 6, 9, ... */
    for (int k = 0, at = 0; k < SEGS; k++) {
        struct seg *e = &s[k + 1];

        e->end = at;
        e->scale = 0.25f + (float)k;
        e->a[0] = 100.0f + (float)k;    e->a[1] = -1.0f;
        e->b[0] = 200.0f + (float)k;    e->b[1] = 0.5f * (float)k;
        e->c[0] = 300.0f + (float)k;    e->c[1] = 1000.0f * (float)k;
        at += 1 + (k % 3);
    }
    /* the bisection: every fragment finds the last segment that begins at or before its index */
    {
        if (!apps_strip(t, bisect, segs, NULL, 0, THREADS, got, "cursor.bisect"))
            return false;
        float want[THREADS * 4];
        int wrong = 0, first = -1;
        for (int i = 0; i < THREADS; i++) {
            int n = s[0].end;
            const struct seg *p = s + 1;

            while (n > 1) {
                const int step = n >> 1;
                const struct seg *mid = p + step;

                if (mid->end > i) {
                    n = step;
                } else {
                    p = mid;
                    n -= step;
                }
            }
            want[4 * i] = (float)p->end;
            want[4 * i + 1] = p->scale * (float)(i - p->end);
            want[4 * i + 2] = p->a[0] + p->c[1];
            want[4 * i + 3] = p[-1].b[0];
            if (memcmp(&want[4 * i], &got[4 * i], 16)) {
                wrong++;
                if (first < 0)
                    first = i;
            }
        }
        CHECK(!wrong, "cursor.bisect: %d fragments each find their segment among %d by bisection with a pointer the loop moves, and read "
              "its fields and its neighbour's (%d wrong; the first, fragment %d: wanted %g %g %g %g, got %g %g %g %g)", THREADS, SEGS, wrong,
              first, first < 0 ? 0 : want[4 * first], first < 0 ? 0 : want[4 * first + 1], first < 0 ? 0 : want[4 * first + 2],
              first < 0 ? 0 : want[4 * first + 3], first < 0 ? 0 : got[4 * first], first < 0 ? 0 : got[4 * first + 1],
              first < 0 ? 0 : got[4 * first + 2], first < 0 ? 0 : got[4 * first + 3]);
        amt_record("apps.cursor.bisect", 'B', 0, got, THREADS * 16);
    }
    /* the walk by bytes: records of 8 and of 12 bytes in a buffer of bytes, and the stops of a union in a constant buffer */
    for (uint32_t turn = 0; turn < 3; turn++) {
        enum { RECORDS = 21, N = 48 };
        /* turn 0: 8 bytes a record; turn 1: 12; turn 2: the union, whose stops are 4 bytes each */
        const struct { uint32_t count, stride; } walk = { turn == 2 ? 24 : RECORDS, turn == 0 ? 8 : turn == 1 ? 12 : 4 };
        id<MTLBuffer> stops = [t->dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
        NEED(stops, "cursor.bytes: a buffer");
        float xs[64], ys[64];
        memset(stops.contents, 0, 4096);
        /* record k begins with x = 2 k + (k odd), y = 100 - k; what lies between the stops is other numbers */
        for (uint32_t k = 0; k < walk.count + 3; k++) {
            _Float16 *r = (_Float16 *)((uint8_t *)stops.contents + k * walk.stride);

            xs[k] = (float)(2 * k + (k & 1));
            ys[k] = 100.0f - (float)k;
            r[0] = (_Float16)xs[k];
            r[1] = (_Float16)ys[k];
            for (uint32_t pad = 2; pad < walk.stride / 2; pad++)
                r[pad] = (_Float16)(1000.0f + (float)(k * 8 + pad));
        }
        if (!apps_strip(t, turn == 2 ? in_union : by_bytes, stops, &walk, sizeof(walk), N, got, "cursor.bytes"))
            return false;
        int wrong = 0, first = -1;
        float want_first[4] = { 0 };
        for (int i = 0; i < N; i++) {
            int n = (int)walk.count, at = 0;
            float want[4];

            while (n > 1) {
                const int step = n >> 1;

                if ((float)i >= xs[at + step]) {
                    at += step;
                    n -= step;
                } else {
                    n = step;
                }
            }
            want[0] = xs[at];
            want[1] = ys[at];
            if (turn == 2) {
                want[2] = xs[at + 1];
                want[3] = (float)n;
            } else {
                /* p[1] and p[2] are the next STOPS, 4 and 8 bytes on, not the next records */
                const _Float16 *r = (const _Float16 *)((const uint8_t *)stops.contents + (uint32_t)at * walk.stride);

                want[2] = (float)r[2];
                want[3] = (float)r[5];
            }
            if (memcmp(want, &got[4 * i], 16)) {
                wrong++;
                if (first < 0) {
                    first = i;
                    memcpy(want_first, want, 16);
                }
            }
        }
        CHECK(!wrong, "cursor.bytes: %d fragments each find their stop among %u by bisection with a pointer that a loop moves by bytes, "
              "%s (%d wrong; the first, fragment %d: wanted %g %g %g %g, got %g %g %g %g)", N, walk.count,
              turn == 0 ? "8 bytes a record in a buffer of bytes" : turn == 1 ? "12 bytes a record in a buffer of bytes" :
              "over the stops of a union in a constant buffer", wrong, first, want_first[0], want_first[1], want_first[2], want_first[3],
              first < 0 ? 0 : got[4 * first], first < 0 ? 0 : got[4 * first + 1], first < 0 ? 0 : got[4 * first + 2],
              first < 0 ? 0 : got[4 * first + 3]);
        amt_record(turn == 0 ? "apps.cursor.bytes8" : turn == 1 ? "apps.cursor.bytes12" : "apps.cursor.union", 'B', 0, got, N * 16);
    }
    /* one of two pointers */
    for (uint32_t which = 0; which < 2; which++) {
        const struct { uint32_t which, i, j, pad; } pick = { which, 2, 30, 0 };
        enum { N = 16 };

        if (!apps_strip(t, either, segs, &pick, sizeof(pick), N, got, "cursor.either"))
            return false;
        int wrong = 0;
        for (uint32_t i = 0; i < N; i++) {
            const struct seg *p = ((i ^ which) & 1) ? s + pick.i + i : s + pick.j;
            const float want[4] = { (float)p->end, p->scale, p->b[1], p->c[0] };

            wrong += memcmp(want, &got[4 * i], 16) != 0;
        }
        CHECK(!wrong, "cursor.either: %d fragments read through one of two pointers into a buffer, the odd ones the one, the even ones the "
              "other (turn %u; %d wrong)", N, which, wrong);
        amt_record(which ? "apps.cursor.either1" : "apps.cursor.either0", 'B', 0, got, N * 16);
    }
    return true;
}

/* --- apps.linked ---------------------------------------------------------------------------------------------- */

static NSString *const k_caller =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Plain { float4 pos [[position]]; float2 uv; };\n"
     "vertex Plain vs_plain(uint vid [[vertex_id]])\n"
     "{\n"
     "    Plain o;\n"
     "    o.pos = float4((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0, 0.0, 1.0);\n"
     "    o.uv = float2((vid & 1) ? 1.0 : 0.0, (vid & 2) ? 0.0 : 1.0);\n"
     "    return o;\n"
     "}\n"
     /* what the pipeline links: declared here, defined in another library */
     "[[visible]] float4 custom_fn(float2 uv, float4 base, texture2d<float> second);\n"
     "fragment float4 fs_effect(Plain in [[stage_in]], texture2d<float> first [[texture(0)]], texture2d<float> second [[texture(1)]])\n"
     "{\n"
     "    constexpr sampler nearest(filter::nearest, address::clamp_to_edge);\n"
     "    return custom_fn(in.uv, first.sample(nearest, in.uv), second);\n"
     "}\n";

static NSString *const k_callee =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     /* samples the second texture mirrored, with a sampler of its own, and adds the two */
     "[[visible]] float4 custom_fn(float2 uv, float4 base, texture2d<float> second)\n"
     "{\n"
     "    constexpr sampler mirrored(filter::nearest, address::repeat);\n"
     "    return float4(base.rgb * 0.5 + second.sample(mirrored, float2(1.25 - uv.x, uv.y)).rgb * 0.5, 1.0);\n"
     "}\n"
     /* another effect, under a name of its own: swaps red and blue of the first texture and ignores the second */
     "[[visible]] float4 effect_swap(float2 uv, float4 base, texture2d<float> second)\n"
     "{\n"
     "    return base.bgra;\n"
     "}\n";

static id<MTLTexture> apps_quarters(struct amt *t, const uint8_t colors[4][4])
{
    enum { S = 8 };
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:S height:S mipmapped:NO];
    uint8_t texels[S * S * 4];

    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td];
    if (!tex)
        return nil;
    for (int y = 0; y < S; y++)
        for (int x = 0; x < S; x++)
            memcpy(&texels[4 * (y * S + x)], colors[(y >= S / 2 ? 2 : 0) + (x >= S / 2 ? 1 : 0)], 4);
    [tex replaceRegion:MTLRegionMake2D(0, 0, S, S) mipmapLevel:0 withBytes:texels bytesPerRow:4 * S];
    return tex;
}

static bool apps_linked(struct amt *t)
{
    enum { S = 8 };
    static const uint8_t k_first[4][4] = { { 200, 0, 0, 255 }, { 0, 200, 0, 255 }, { 0, 0, 200, 255 }, { 200, 200, 0, 255 } };
    static const uint8_t k_second[4][4] = { { 0, 0, 100, 255 }, { 100, 0, 0, 255 }, { 0, 100, 0, 255 }, { 100, 100, 100, 255 } };
    id<MTLLibrary> caller = amt_library(t, k_caller, "linked (the caller)");
    id<MTLLibrary> callee = amt_library(t, k_callee, "linked (the callee)");
    if (!caller || !callee)
        return false;
    id<MTLTexture> first = apps_quarters(t, k_first), second = apps_quarters(t, k_second);
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget);
    NEED(first && second && target, "linked: two textures and a target");

    for (int turn = 0; turn < 2; turn++) {
        id<MTLFunction> answer = nil;
        NSError *error = nil;

        if (turn == 0) {
            answer = [callee newFunctionWithName:@"custom_fn"];
        } else {
            /* the callee under the caller's name, made of a function with another */
            MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];

            fd.name = @"effect_swap";
            fd.specializedName = @"custom_fn";
            answer = [callee newFunctionWithDescriptor:fd error:&error];
        }
        NEED(answer, "linked: the visible function %s of the callee's library (%s)", turn ? "effect_swap as custom_fn" : "custom_fn",
             error.localizedDescription.UTF8String ?: "");
        CHECK(answer.functionType == MTLFunctionTypeVisible && [answer.name isEqualToString:@"custom_fn"],
              "linked: it is a visible function named %s", answer.name.UTF8String);
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        MTLLinkedFunctions *linked = [MTLLinkedFunctions linkedFunctions];

        linked.privateFunctions = @[ answer ];
        d.label = turn ? @"apps.linked.renamed" : @"apps.linked";
        d.vertexFunction = [caller newFunctionWithName:@"vs_plain"];
        d.fragmentFunction = [caller newFunctionWithName:@"fs_effect"];
        d.fragmentLinkedFunctions = linked;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pipeline = [t->dev newRenderPipelineStateWithDescriptor:d error:&error];
        NEED(pipeline, "linked: a pipeline state of a fragment function that calls a visible function the descriptor links (%s)",
             error.localizedDescription.UTF8String ?: "");
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 0)];

        NEED(e, "linked: a render encoder");
        [e setRenderPipelineState:pipeline];
        [e setFragmentTexture:first atIndex:0];
        [e setFragmentTexture:second atIndex:1];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
        if (!amt_commit_wait(cb, "linked"))
            return false;
        NSData *got = amt_read(t, target, 0, 0, 4, "linked");
        if (!got)
            return false;
        const uint8_t *px = got.bytes;
        int wrong = 0, worst = 0, at = -1;
        uint8_t want_at[4] = { 0 };
        for (int y = 0; y < S; y++) {
            for (int x = 0; x < S; x++) {
                const uint8_t *a = k_first[(y >= S / 2 ? 2 : 0) + (x >= S / 2 ? 1 : 0)];
                uint8_t want[4] = { 0, 0, 0, 255 };

                if (turn == 0) {
                    /* the second texture at u = 1.25 - (x + 0.5) / 8, repeated: texel (9 - x) mod 8 */
                    const int sx = (9 - x) % S;
                    const uint8_t *b = k_second[(y >= S / 2 ? 2 : 0) + (sx >= S / 2 ? 1 : 0)];

                    for (int c = 0; c < 3; c++)
                        want[c] = (uint8_t)((a[c] + b[c] + 1) / 2);
                } else {
                    want[0] = a[2];
                    want[1] = a[1];
                    want[2] = a[0];
                }
                for (int c = 0; c < 4; c++) {
                    const int d1 = abs((int)px[4 * (y * S + x) + c] - (int)want[c]);

                    if (d1 > 1) {
                        if (at < 0) {
                            at = y * S + x;
                            memcpy(want_at, want, 4);
                        }
                        wrong++;
                        if (d1 > worst)
                            worst = d1;
                        break;
                    }
                }
            }
        }
        CHECK(!wrong, "linked: %s: every pixel is what the linked function makes of the two textures (%d of %d wrong, by up to %d; the "
              "first, pixel %d: wanted %u %u %u %u, got %u %u %u %u)", turn ? "another function made under the caller's name" :
              "a visible function with a sampler of its own, called by a function with one", wrong, S * S, worst, at, want_at[0], want_at[1],
              want_at[2], want_at[3], at < 0 ? 0 : px[4 * at], at < 0 ? 0 : px[4 * at + 1], at < 0 ? 0 : px[4 * at + 2], at < 0 ? 0 : px[4 * at + 3]);
        amt_record(turn ? "apps.linked.renamed" : "apps.linked", 'U', 1, px, S * S * 4);
    }
    return true;
}

/* --- apps.srgb_usage ------------------------------------------------------------------------------------------ */

static bool apps_srgb_usage(struct amt *t)
{
    enum { S = 16 };
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB width:S height:S mipmapped:NO];

    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td];
    NEED(tex, "srgb_usage: an RGBA8Unorm_sRGB texture made for reading, writing and drawing into (a program that names all three)");
    CHECK(tex.width == S && tex.height == S && tex.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB, "srgb_usage: it is %lu x %lu, sRGB",
          (unsigned long)tex.width, (unsigned long)tex.height);
    /* drawn into: cleared to linear 0.5, which sRGB stores as 188 */
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(tex, 0.5, 0.0, 1.0, 1.0)];
    NEED(e, "srgb_usage: a render encoder");
    [e endEncoding];
    if (!amt_commit_wait(cb, "srgb_usage"))
        return false;
    NSData *got = amt_read(t, tex, 0, 0, 4, "srgb_usage");
    if (!got)
        return false;
    const uint8_t *px = got.bytes;
    int wrong = 0;
    for (int i = 0; i < S * S; i++)
        wrong += abs((int)px[4 * i] - 188) > 1 || px[4 * i + 1] != 0 || px[4 * i + 2] != 255 || px[4 * i + 3] != 255;
    CHECK(!wrong, "srgb_usage: cleared to linear 0.5, 0, 1 it holds 188, 0, 255 (the first pixel: %u %u %u %u; %d of %d wrong)", px[0], px[1],
          px[2], px[3], wrong, S * S);
    amt_record("apps.srgb_usage", 'U', 1, px, S * S * 4);
    return true;
}

/* --- apps.fence ----------------------------------------------------------------------------------------------- */

static bool apps_fence(struct amt *t)
{
    id<MTLFence> fence = [t->dev newFence];
    NEED(fence, "fence: the device makes a fence");
    CHECK(fence.device == t->dev, "fence: it names its device");
    fence.label = @"apps.fence";
    CHECK([fence.label isEqualToString:@"apps.fence"], "fence: it keeps its label");
    id<MTLBuffer> a = [t->dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> b = [t->dev newBufferWithLength:256 options:MTLResourceStorageModeShared];
    NEED(a && b, "fence: two buffers");
    for (int i = 0; i < 256; i++)
        ((uint8_t *)a.contents)[i] = (uint8_t)(i * 7 + 3);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> first = [cb blitCommandEncoder];
    [first copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:256];
    [first updateFence:fence];
    [first endEncoding];
    id<MTLBlitCommandEncoder> then = [cb blitCommandEncoder];
    [then waitForFence:fence];
    [then copyFromBuffer:b sourceOffset:0 toBuffer:a destinationOffset:128 size:128];
    [then endEncoding];
    if (!amt_commit_wait(cb, "fence"))
        return false;
    const uint8_t *got = a.contents;
    int wrong = 0;
    for (int i = 0; i < 128; i++)
        wrong += got[128 + i] != (uint8_t)(i * 7 + 3);
    CHECK(!wrong, "fence: an encoder that waits for the fence of the one before it copies what that one copied (%d of 128 bytes wrong)", wrong);
    return true;
}

bool amt_part_apps(struct amt *t)
{
    if (amt_want("apps.cursor")) apps_cursor(t);
    if (amt_want("apps.linked")) apps_linked(t);
    if (amt_want("apps.srgb_usage")) apps_srgb_usage(t);
    if (amt_want("apps.fence")) apps_fence(t);
    return true;
}
