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

#include <float.h>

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

/* --- apps.texels ---------------------------------------------------------------------------------------------- */

/*
 * A texture buffer (MTLTextureTypeTextureBuffer): a row of texels that are a buffer's bytes, fetched by index.
 * Vulkan's texel buffers come to Metal as these (MoltenVK), and a game's terrain was drawn by a vertex function
 * that read one. Read in a vertex function and in a fragment function, written by a kernel, and what the CPU
 * writes into the buffer is what the next draw reads, with no texture made anew.
 */
static NSString *const kTexelsSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 pos [[position]]; int k [[flat]]; };\n"
     "vertex V tv(uint vid [[vertex_id]], texture_buffer<int> steps [[texture(0)]])\n"
     "{\n"
     "    V o;\n"
     "    o.pos = float4(float((vid << 1) & 2) * 2.0 - 1.0, float(vid & 2) * 2.0 - 1.0, 0.0, 1.0);\n"
     "    o.k = steps.read(uint(3)).x + int(steps.get_width()) - 48;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 tf(V in [[stage_in]], texture_buffer<float> colors [[texture(0)]])\n"
     "{\n"
     "    return colors.read(uint(in.pos.x) + uint(in.k));\n"
     "}\n"
     "kernel void tk(texture_buffer<uint, access::write> to [[texture(0)]], uint tid [[thread_position_in_grid]])\n"
     "{\n"
     "    to.write(uint4(tid * 3 + 1, 0, 0, 0), tid);\n"
     "}\n";

static bool apps_texels(struct amt *t)
{
    enum { W = 8, STEPS = 48, FIRST = 16, COLORS = 16, WRITTEN = 32 };
    const NSUInteger align = [t->dev minimumTextureBufferAlignmentForPixelFormat:MTLPixelFormatR32Sint];
    CHECK(align && FIRST * 4 % align == 0, "texels: a texture buffer of 32-bit texels may begin at a multiple of %lu bytes", (unsigned long)align);
    id<MTLLibrary> lib = amt_library(t, kTexelsSource, "texels");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pipeline = amt_pipeline(t, lib, @"tv", @"tf", MTLPixelFormatRGBA8Unorm, nil, "texels");
    id<MTLComputePipelineState> kernel = amt_compute_pipeline(t, lib, @"tk", "texels");
    if (!pipeline || !kernel)
        return false;

    /* the row the vertex function reads: 48 integers that begin 16 integers into a buffer */
    id<MTLBuffer> ints = [t->dev newBufferWithLength:(FIRST + STEPS) * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> bytes = [t->dev newBufferWithLength:COLORS * 4 options:MTLResourceStorageModeShared];
    NEED(ints && bytes, "texels: two buffers");
    int32_t *step = ints.contents;
    uint8_t *color = bytes.contents;
    for (int i = 0; i < FIRST + STEPS; i++)
        step[i] = -1000 - i;
    step[FIRST + 3] = 2;
    for (int i = 0; i < COLORS * 4; i++)
        color[i] = (uint8_t)(i * 13 + 5);
    MTLTextureDescriptor *sd = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Sint width:STEPS
                                                                           resourceOptions:MTLResourceStorageModeShared
                                                                                     usage:MTLTextureUsageShaderRead];
    MTLTextureDescriptor *cd = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:COLORS
                                                                           resourceOptions:MTLResourceStorageModeShared
                                                                                     usage:MTLTextureUsageShaderRead];
    id<MTLTexture> steps = [ints newTextureWithDescriptor:sd offset:FIRST * 4 bytesPerRow:STEPS * 4];
    id<MTLTexture> colors = [bytes newTextureWithDescriptor:cd offset:0 bytesPerRow:COLORS * 4];
    NEED(steps && colors, "texels: a texture buffer on each buffer's memory");
    CHECK(steps.textureType == MTLTextureTypeTextureBuffer && steps.width == STEPS && steps.height == 1 && steps.depth == 1 &&
          steps.mipmapLevelCount == 1 && steps.pixelFormat == MTLPixelFormatR32Sint,
          "texels: it is a texture buffer of %lu texels (type %lu, %lu x %lu, format %lu)", (unsigned long)steps.width,
          (unsigned long)steps.textureType, (unsigned long)steps.height, (unsigned long)steps.depth, (unsigned long)steps.pixelFormat);
    CHECK(steps.buffer == ints && steps.bufferOffset == FIRST * 4 && steps.bufferBytesPerRow == STEPS * 4,
          "texels: it names its buffer, its offset (%lu) and its row (%lu)", (unsigned long)steps.bufferOffset, (unsigned long)steps.bufferBytesPerRow);

    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, 1, MTLTextureUsageRenderTarget);
    NEED(target, "texels: a target");
    for (int round = 0; round < 2; round++) {
        /* the second round: the CPU has written another step into the buffer, and nothing else was touched */
        const int k = round ? 5 : 2;
        char name[64];

        step[FIRST + 3] = k;
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 1, 0, 1, 0)];
        NEED(e, "texels: a render encoder");
        [e setRenderPipelineState:pipeline];
        [e setVertexTexture:steps atIndex:0];
        [e setFragmentTexture:colors atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
        if (!amt_commit_wait(cb, "texels"))
            return false;
        NSData *read = amt_read(t, target, 0, 0, 4, "texels");
        if (!read || read.length < W * 4)
            return false;
        const uint8_t *px = read.bytes;
        int wrong = 0;
        for (int i = 0; i < W * 4; i++)
            wrong += px[i] != color[k * 4 + i];
        CHECK(!wrong, "texels: %s the vertex function reads step %d from its texture buffer and the fragment function the colours from "
              "that texel on (pixel 0: %u %u %u %u, wanted %u %u %u %u; %d of %d bytes wrong)", round ? "after the CPU wrote the buffer" : "drawn,",
              k, px[0], px[1], px[2], px[3], color[k * 4], color[k * 4 + 1], color[k * 4 + 2], color[k * 4 + 3], wrong, W * 4);
        snprintf(name, sizeof(name), "apps.texels.draw%d", round);
        amt_record(name, 'B', 0, px, W * 4);
    }

    /* a texture buffer a kernel writes: the buffer's bytes are what it wrote, and only where the row lies */
    id<MTLBuffer> words = [t->dev newBufferWithLength:(FIRST + WRITTEN + 4) * 4 options:MTLResourceStorageModeShared];
    NEED(words, "texels: a buffer for the kernel");
    uint32_t *word = words.contents;
    for (int i = 0; i < FIRST + WRITTEN + 4; i++)
        word[i] = 0xa5a50000u + (uint32_t)i;
    MTLTextureDescriptor *wd = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:WRITTEN
                                                                           resourceOptions:MTLResourceStorageModeShared
                                                                                     usage:MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite];
    id<MTLTexture> written = [words newTextureWithDescriptor:wd offset:FIRST * 4 bytesPerRow:WRITTEN * 4];
    NEED(written, "texels: a texture buffer a function may write");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
    NEED(ce, "texels: a compute encoder");
    [ce setComputePipelineState:kernel];
    [ce setTexture:written atIndex:0];
    [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(WRITTEN, 1, 1)];
    [ce endEncoding];
    if (!amt_commit_wait(cb, "texels (kernel)"))
        return false;
    int wrong = 0, beside = 0;
    for (int i = 0; i < WRITTEN; i++)
        wrong += word[FIRST + i] != (uint32_t)i * 3 + 1;
    for (int i = 0; i < FIRST + WRITTEN + 4; i++)
        if (i < FIRST || i >= FIRST + WRITTEN)
            beside += word[i] != 0xa5a50000u + (uint32_t)i;
    CHECK(!wrong, "texels: a kernel writes 3 n + 1 into texel n, and the buffer holds it (texel 5: %u; %d of %d wrong)", word[FIRST + 5], wrong,
          WRITTEN);
    CHECK(!beside, "texels: the buffer's bytes beside the row are as they were (%d changed)", beside);
    amt_record("apps.texels.kernel", 'B', 0, word, (FIRST + WRITTEN + 4) * 4);

    /* one the device makes, with no buffer named: written and read from the CPU, and read by a function */
    MTLTextureDescriptor *od = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:COLORS
                                                                           resourceOptions:MTLResourceStorageModeShared
                                                                                     usage:MTLTextureUsageShaderRead];
    id<MTLTexture> own = [t->dev newTextureWithDescriptor:od];
    NEED(own, "texels: a texture buffer made by the device");
    CHECK(own.textureType == MTLTextureTypeTextureBuffer && own.width == COLORS, "texels: it is a texture buffer of %lu texels", (unsigned long)own.width);
    uint8_t back[COLORS * 4];
    memset(back, 0xee, sizeof(back));
    [own replaceRegion:MTLRegionMake1D(0, COLORS) mipmapLevel:0 withBytes:color bytesPerRow:COLORS * 4];
    [own getBytes:back bytesPerRow:COLORS * 4 fromRegion:MTLRegionMake1D(0, COLORS) mipmapLevel:0];
    CHECK(!memcmp(back, color, sizeof(back)), "texels: what the CPU writes into it, the CPU reads from it");
    step[FIRST + 3] = 1;
    cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 1, 0, 1, 0)];
    NEED(e, "texels: a render encoder");
    [e setRenderPipelineState:pipeline];
    [e setVertexTexture:steps atIndex:0];
    [e setFragmentTexture:own atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
    if (!amt_commit_wait(cb, "texels (the device's own)"))
        return false;
    NSData *read = amt_read(t, target, 0, 0, 4, "texels");
    if (!read || read.length < W * 4)
        return false;
    CHECK(!memcmp(read.bytes, color + 4, W * 4), "texels: and a fragment function reads the same from it");
    amt_record("apps.texels.own", 'B', 0, read.bytes, W * 4);
    return true;
}

/* --- apps.grad ------------------------------------------------------------------------------------------------ */

/*
 * A mipmapped texture sampled with the derivatives the function gives (gradient2d) while it is magnified, the way
 * a game's terrain shader does it: the coordinate is moved to the middle of its texel, with a pixel's width of
 * blend at the texel's edges, and sampled with the coordinate's own derivatives. Sixteen pixels a texel: the level
 * of detail is -4, and every pixel away from a texel's edge is that texel of the first level, whatever the
 * sampler's filters are.
 */
static NSString *const kGradSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 pos [[position]]; float2 uv; };\n"
     "struct G { float2 texel; float2 span; };\n"
     "vertex V gv(uint vid [[vertex_id]], constant G &g [[buffer(0)]])\n"
     "{\n"
     "    V o;\n"
     "    float2 p = float2(float(vid & 1), float((vid >> 1) & 1));\n"
     "    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
     "    o.uv = p * g.span;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 gf(V in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]], constant G &g [[buffer(0)]])\n"
     "{\n"
     "    float2 du = dfdx(in.uv), dv = dfdy(in.uv);\n"
     "    float2 screen = sqrt(du * du + dv * dv);\n"
     "    float2 at = in.uv / g.texel;\n"
     "    float2 center = round(at) - 0.5;\n"
     "    float2 off = clamp((at - 0.5 - center) * g.texel / screen + 0.5, 0.0, 1.0);\n"
     "    return tex.sample(smp, (center + off) * g.texel, gradient2d(du, dv));\n"
     "}\n"
     "fragment float4 gp(V in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]], constant G &g [[buffer(0)]])\n"
     "{\n"
     "    return tex.sample(smp, in.uv, gradient2d(dfdx(in.uv), dfdy(in.uv)));\n"
     "}\n"
     "fragment float4 gi(V in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]], constant G &g [[buffer(0)]])\n"
     "{\n"
     "    return tex.sample(smp, in.uv);\n"
     "}\n";

static bool apps_grad(struct amt *t)
{
    enum { N = 64, LEVELS = 3, W = 256, PER = 16 };
    static const struct { MTLSamplerMinMagFilter min, mag; MTLSamplerMipFilter mip; float lod_max; NSUInteger aniso; const char *name; } smp[] = {
        { MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest, FLT_MAX, 1, "nearest, mip nearest" },
        { MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, FLT_MAX, 1, "nearest, mip linear" },
        { MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, FLT_MAX, 1, "linear, mip linear" },
        { MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, FLT_MAX, 1, "min linear, mag nearest, mip linear" },
        { MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, 2.0f, 1, "linear, mip linear, levels to 2" },
        { MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear, FLT_MAX, 4, "linear, mip linear, anisotropy 4" },
        { MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear, FLT_MAX, 4, "nearest, mip linear, anisotropy 4" },
        { MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, FLT_MAX, 1, "linear, not mipmapped" },
    };
    static NSString *const fns[3] = { @"gf", @"gp", @"gi" };
    static const char *const fn_names[3] = { "moved to the texel's middle, its own derivatives", "its own derivatives", "no derivatives given" };
    id<MTLLibrary> lib = amt_library(t, kGradSource, "grad");
    if (!lib)
        return false;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:N height:N mipmapped:NO];
    td.mipmapLevelCount = LEVELS;
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td];
    NEED(tex, "grad: a texture of %d levels", LEVELS);
    /* the first level: every texel its own colour; the others: one colour each, far from all of those */
    static uint8_t px[N * N * 4];
    for (int level = 0; level < LEVELS; level++) {
        const int n = N >> level;
        for (int y = 0; y < n; y++)
            for (int x = 0; x < n; x++) {
                uint8_t *p = &px[(y * n + x) * 4];
                p[0] = level ? 0 : (uint8_t)(x * 4);
                p[1] = level ? 0 : (uint8_t)(y * 4);
                p[2] = level ? (uint8_t)(100 + 50 * level) : 0;
                p[3] = 255;
            }
        [tex replaceRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:level withBytes:px bytesPerRow:n * 4];
    }
    const struct { float texel[2], span[2]; } g = { { 1.0f / N, 1.0f / N }, { (float)(W / PER) / N, (float)(W / PER) / N } };
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, W, MTLTextureUsageRenderTarget);
    NEED(target, "grad: a target");
    for (unsigned int f = 0; f < 3; f++) {
        id<MTLRenderPipelineState> pipeline = amt_pipeline(t, lib, @"gv", fns[f], MTLPixelFormatRGBA8Unorm, nil, "grad");
        if (!pipeline)
            return false;
        for (unsigned int i = 0; i < sizeof(smp) / sizeof(smp[0]); i++) {
            MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
            char name[64];

            sd.minFilter = smp[i].min;
            sd.magFilter = smp[i].mag;
            sd.mipFilter = smp[i].mip;
            sd.lodMaxClamp = smp[i].lod_max;
            sd.maxAnisotropy = smp[i].aniso;
            id<MTLSamplerState> state = [t->dev newSamplerStateWithDescriptor:sd];
            NEED(state, "grad: a sampler state (%s)", smp[i].name);
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 1, 1, 1, 1)];
            NEED(e, "grad: a render encoder");
            [e setRenderPipelineState:pipeline];
            [e setVertexBytes:&g length:sizeof(g) atIndex:0];
            [e setFragmentBytes:&g length:sizeof(g) atIndex:0];
            [e setFragmentTexture:tex atIndex:0];
            [e setFragmentSamplerState:state atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [e endEncoding];
            if (!amt_commit_wait(cb, "grad"))
                return false;
            NSData *read = amt_read(t, target, 0, 0, 4, "grad");
            if (!read || read.length < W * W * 4)
                return false;
            const uint8_t *got = read.bytes;
            int wrong = 0, coarse = 0, first = -1;
            /* the pixels in the middle half of each texel */
            for (int y = 0; y < W; y++)
                for (int x = 0; x < W; x++) {
                    if (x % PER < PER / 4 || x % PER >= PER * 3 / 4 || y % PER < PER / 4 || y % PER >= PER * 3 / 4)
                        continue;
                    const uint8_t *p = &got[(y * W + x) * 4];
                    const bool ok = abs((int)p[0] - x / PER * 4) <= 1 && abs((int)p[1] - y / PER * 4) <= 1 && p[2] <= 1;
                    if (!ok && first < 0)
                        first = y * W + x;
                    wrong += !ok;
                    coarse += p[2] > 50;
                }
            const uint8_t *p = &got[(first < 0 ? 0 : first) * 4];
            CHECK(!wrong, "grad: magnified 16 times, %s, sampler %s: every pixel inside a texel is that texel of the first level "
                  "(%d wrong, %d of them from a coarser level; the first at %d, %d: %u %u %u)", fn_names[f], smp[i].name, wrong, coarse,
                  first < 0 ? 0 : first % W, first < 0 ? 0 : first / W, p[0], p[1], p[2]);
            snprintf(name, sizeof(name), "apps.grad.%u.%u", f, i);
            amt_record(name, 'U', 1, got, 64);
        }
    }
    return true;
}

/* --- apps.varyings -------------------------------------------------------------------------------------------- */

/*
 * What a vertex function hands on is joined to what a fragment function takes by name, not by order: a fragment
 * function may take one of three, or take them in another order. (Shaders that come from SPIR-V are written so:
 * an input the fragment shader does not read is left out of its Metal function.)
 */
static NSString *const kVaryingsSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VO { float4 pos [[position]]; float a [[user(alpha)]]; float2 b [[user(beta)]]; float4 c [[user(gamma)]]; };\n"
     "vertex VO vv(uint vid [[vertex_id]])\n"
     "{\n"
     "    VO o;\n"
     "    o.pos = float4(float(vid & 1) * 2.0 - 1.0, float((vid >> 1) & 1) * 2.0 - 1.0, 0.0, 1.0);\n"
     "    o.a = 0.2;\n"
     "    o.b = float2(0.4, 0.6);\n"
     "    o.c = float4(0.8, 1.0, 0.0, 0.2);\n"
     "    return o;\n"
     "}\n"
     "struct FAll { float a [[user(alpha)]]; float2 b [[user(beta)]]; float4 c [[user(gamma)]]; };\n"
     "fragment float4 f_all(FAll in [[stage_in]]) { return float4(in.a, in.b.y, in.c.x, in.c.y); }\n"
     "struct FOne { float2 b [[user(beta)]]; };\n"
     "fragment float4 f_one(FOne in [[stage_in]]) { return float4(in.b, 0.0, 1.0); }\n"
     "struct FLast { float4 c [[user(gamma)]]; };\n"
     "fragment float4 f_last(FLast in [[stage_in]]) { return in.c; }\n"
     "struct FTurned { float4 c [[user(gamma)]]; float2 b [[user(beta)]]; float a [[user(alpha)]]; };\n"
     "fragment float4 f_turned(FTurned in [[stage_in]]) { return float4(in.b.x, in.a, in.c.x, in.c.y); }\n"
     "struct FTwo { float4 c [[user(gamma)]]; float a [[user(alpha)]]; };\n"
     "fragment float4 f_two(FTwo in [[stage_in]]) { return float4(in.c.x, in.a, in.c.z, in.c.y); }\n";

static bool apps_varyings(struct amt *t)
{
    enum { S = 8 };
    static const struct { const char *fn; uint8_t want[4]; const char *what; } cases[] = {
        { "f_all", { 51, 153, 204, 255 }, "all three, in the vertex function's order" },
        { "f_one", { 102, 153, 0, 255 }, "the second of three alone" },
        { "f_last", { 204, 255, 0, 51 }, "the third of three alone" },
        { "f_turned", { 102, 51, 204, 255 }, "all three, in the opposite order" },
        { "f_two", { 204, 51, 0, 255 }, "the third and then the first" },
    };
    id<MTLLibrary> lib = amt_library(t, kVaryingsSource, "varyings");
    if (!lib)
        return false;
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, S, S, MTLTextureUsageRenderTarget);
    NEED(target, "varyings: a target");
    for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        id<MTLRenderPipelineState> pipeline = amt_pipeline(t, lib, @"vv", @(cases[i].fn), MTLPixelFormatRGBA8Unorm, nil, "varyings");
        char name[64];

        if (!pipeline)
            continue;
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 1, 0)];
        NEED(e, "varyings: a render encoder");
        [e setRenderPipelineState:pipeline];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
        if (!amt_commit_wait(cb, "varyings"))
            return false;
        NSData *read = amt_read(t, target, 0, 0, 4, "varyings");
        if (!read || read.length < S * S * 4)
            return false;
        const uint8_t *px = read.bytes;
        int wrong = 0;
        for (int k = 0; k < S * S * 4; k++)
            wrong += abs((int)px[k] - cases[i].want[k % 4]) > 1;
        CHECK(!wrong, "varyings: a fragment function that takes %s reads each by its name (a pixel: %u %u %u %u, wanted %u %u %u %u; "
              "%d of %d bytes wrong)", cases[i].what, px[0], px[1], px[2], px[3], cases[i].want[0], cases[i].want[1], cases[i].want[2],
              cases[i].want[3], wrong, S * S * 4);
        snprintf(name, sizeof(name), "apps.varyings.%s", cases[i].fn);
        amt_record(name, 'U', 1, px, S * S * 4);
    }
    return true;
}

bool amt_part_apps(struct amt *t)
{
    if (amt_want("apps.cursor")) apps_cursor(t);
    if (amt_want("apps.linked")) apps_linked(t);
    if (amt_want("apps.srgb_usage")) apps_srgb_usage(t);
    if (amt_want("apps.fence")) apps_fence(t);
    if (amt_want("apps.texels")) apps_texels(t);
    if (amt_want("apps.grad")) apps_grad(t);
    if (amt_want("apps.varyings")) apps_varyings(t);
    return true;
}
