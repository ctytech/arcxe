/* SPDX-License-Identifier: MIT */
/*
 * Part "bind" of tools/arcxe-metal (amt.h): buffers as arguments of shaders, vertex data with several attributes
 * and layouts, indexed, instanced and indirect draws.
 *
 * Every test draws rectangles whose edges lie on pixel boundaries into a 64 x 64 RGBA8 texture, each in one flat
 * colour that is a whole number of 255ths, so the picture is defined exactly: which pixels are covered (a pixel is
 * covered when its centre is inside) and what they hold. The expected picture is painted on the CPU from the same
 * rectangles and compared byte for byte.
 */
#import "amt.h"

#define W 64
#define H 64

struct rect {
    int x0, y0, x1, y1;         /* pixels: [x0, x1) x [y0, y1) */
    uint8_t rgba[4];
};

/* The picture of rectangles painted in order over a clear colour. */
static void paint(uint8_t *px, const uint8_t clear[4], const struct rect *r, int n)
{
    for (int i = 0; i < W * H; i++)
        memcpy(px + 4 * i, clear, 4);
    for (int k = 0; k < n; k++)
        for (int y = r[k].y0; y < r[k].y1; y++)
            for (int x = r[k].x0; x < r[k].x1; x++)
                if (x >= 0 && x < W && y >= 0 && y < H)
                    memcpy(px + 4 * (y * W + x), r[k].rgba, 4);
}

static const uint8_t g_clear[4] = { 10, 20, 30, 255 };

/* Reads the target back and compares it with the rectangles; records it under the test's name. */
static bool expect(struct amt *t, id<MTLTexture> target, const char *name, const struct rect *r, int n)
{
    static uint8_t want[W * H * 4];
    NSData *got = amt_read(t, target, 0, 0, 4, name);
    int wrong = 0, first = -1;

    if (!got)
        return false;
    paint(want, g_clear, r, n);
    const uint8_t *g = got.bytes;
    for (int i = 0; i < W * H; i++) {
        if (memcmp(g + 4 * i, want + 4 * i, 4)) {
            if (first < 0)
                first = i;
            wrong++;
        }
    }
    amt_record(name, 'B', 0, g, W * H * 4);
    if (first < 0)
        first = 0;
    CHECK(!wrong, "%s: the picture is the %d rectangle(s) drawn, pixel for pixel (%d of %d pixels differ; first at %d,%d: %u,%u,%u,%u, expected %u,%u,%u,%u)",
          name, n, wrong, W * H, first % W, first / W, g[4 * first], g[4 * first + 1], g[4 * first + 2], g[4 * first + 3],
          want[4 * first], want[4 * first + 1], want[4 * first + 2], want[4 * first + 3]);
    return !wrong;
}

static id<MTLTexture> target(struct amt *t)
{
    return amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
}

static MTLRenderPassDescriptor *pass(id<MTLTexture> tex)
{
    return amt_pass(tex, g_clear[0] / 255.0, g_clear[1] / 255.0, g_clear[2] / 255.0, g_clear[3] / 255.0);
}

/* Clip-space x and y of a pixel boundary (Metal: y up in clip space, the picture's origin at the top left). */
static float ndc_x(int x) { return 2.0f * x / W - 1.0f; }
static float ndc_y(int y) { return 1.0f - 2.0f * y / H; }

/* The two triangles of the unit square: (0,0) (1,0) (0,1), (1,0) (1,1) (0,1). */
static const float g_unit[12] = { 0, 0, 1, 0, 0, 1, 1, 0, 1, 1, 0, 1 };

/* What places the unit square on a rectangle of pixels: position = unit * scale + offset. */
struct place {
    float scale[2], offset[2];
};
static struct place place_of(const struct rect *r)
{
    const struct place p = { { ndc_x(r->x1) - ndc_x(r->x0), ndc_y(r->y1) - ndc_y(r->y0) }, { ndc_x(r->x0), ndc_y(r->y0) } };

    return p;
}

static void color_of(const struct rect *r, float out[4])
{
    for (int i = 0; i < 4; i++)
        out[i] = r->rgba[i] / 255.0f;
}

/* --- uniform data in both stages ------------------------------------------------------------------------------ */

static NSString *const g_uniform_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VIn { float2 pos [[attribute(0)]]; };\n"
     "struct VOut { float4 pos [[position]]; float4 tint; };\n"
     "struct VU { float2 scale; float2 offset; float4 tint; };\n"
     "struct FU { float4 color; };\n"
     "vertex VOut uni_v(VIn in [[stage_in]], constant VU &u [[buffer(1)]])\n"
     "{\n"
     "    VOut o;\n"
     "    o.pos = float4(in.pos * u.scale + u.offset, 0.0, 1.0);\n"
     "    o.tint = u.tint;\n"
     "    return o;\n"
     "}\n"
     /* buffer 0 and buffer 1 of the fragment stage are other buffers than buffer 0 and 1 of the vertex stage;
      * buffer 3 is an argument the function never reads, and the program never sets */
     "fragment float4 uni_f(VOut in [[stage_in]], constant FU &u [[buffer(0)]], constant FU &v [[buffer(1)]],\n"
     "                      constant FU &unused [[buffer(3)]])\n"
     "{\n"
     "    return in.tint * u.color + v.color;\n"
     "}\n";

struct vu {
    float scale[2], offset[2], tint[4];
};

static MTLVertexDescriptor *unit_descriptor(void)
{
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];

    vd.attributes[0].format = MTLVertexFormatFloat2;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.layouts[0].stride = 8;
    return vd;
}

/*
 * Three rectangles in one pass, each with other uniform data. The vertex stage reads its placement from buffer 1:
 * three structures in one buffer, chosen by the offset (given with the buffer, then changed alone), and the third
 * as bytes handed over with the call. The fragment stage reads a colour from its buffer 0 and one from its buffer
 * 1, given the same three ways. The result is tint * colour0 + colour1, with values that make it exact.
 */
static bool bind_uniform(struct amt *t)
{
    /* tint is 0 or 1 per channel, so tint * colour is exact; colour1 adds to channels that are 0 */
    static const struct rect rects[3] = {
        { 4, 4, 28, 20, { 200, 100, 0, 255 } },       /* tint 1,1,0,1 x 200,100,77,255 + 0 */
        { 32, 8, 60, 40, { 0, 60, 250, 255 } },        /* tint 0,0,1,1 x 9,9,250,255 + 0,60,0,0 */
        { 10, 30, 50, 62, { 255, 255, 255, 128 } },    /* tint 1,1,1,1 x 255,255,255,128 + 0 */
    };
    static const float tints[3][4] = { { 1, 1, 0, 1 }, { 0, 0, 1, 1 }, { 1, 1, 1, 1 } };
    static const uint8_t c0[3][4] = { { 200, 100, 77, 255 }, { 9, 9, 250, 255 }, { 255, 255, 255, 128 } };
    static const uint8_t c1[3][4] = { { 0, 0, 0, 0 }, { 0, 60, 0, 0 }, { 0, 0, 0, 0 } };
    id<MTLLibrary> lib = amt_library(t, g_uniform_source, "bind.uniform");
    id<MTLRenderPipelineState> state = amt_pipeline(t, lib, @"uni_v", @"uni_f", MTLPixelFormatRGBA8Unorm, unit_descriptor(), "bind.uniform");
    id<MTLTexture> tex = target(t);
    id<MTLBuffer> quad = [t->dev newBufferWithBytes:g_unit length:sizeof(g_unit) options:MTLResourceStorageModeShared];
    id<MTLBuffer> vu = [t->dev newBufferWithLength:2 * 256 options:MTLResourceStorageModeShared];
    id<MTLBuffer> fu = [t->dev newBufferWithLength:4 * 256 options:MTLResourceStorageModeShared];
    struct vu third;

    NEED(state && tex && quad && vu && fu, "bind.uniform: a pipeline state, a target and three buffers");
    for (int i = 0; i < 3; i++) {
        const struct place p = place_of(&rects[i]);
        struct vu u;
        float f0[4], f1[4];

        memcpy(u.scale, p.scale, sizeof(u.scale));
        memcpy(u.offset, p.offset, sizeof(u.offset));
        memcpy(u.tint, tints[i], sizeof(u.tint));
        if (i < 2)
            memcpy((uint8_t *)vu.contents + 256 * i, &u, sizeof(u));
        else
            third = u;
        for (int ch = 0; ch < 4; ch++) {
            f0[ch] = c0[i][ch] / 255.0f;
            f1[ch] = c1[i][ch] / 255.0f;
        }
        memcpy((uint8_t *)fu.contents + 256 * i, f0, sizeof(f0));
        if (i < 2)
            memcpy((uint8_t *)fu.contents + 768 + 16 * i, f1, sizeof(f1));
    }
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(tex)];
    static const float none[4] = { 0, 0, 0, 0 };

    NEED(enc, "bind.uniform: a render encoder");
    [enc setRenderPipelineState:state];
    [enc setVertexBuffer:quad offset:0 atIndex:0];
    /* first: everything given with its buffer */
    [enc setVertexBuffer:vu offset:0 atIndex:1];
    [enc setFragmentBuffer:fu offset:0 atIndex:0];
    [enc setFragmentBuffer:fu offset:768 atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    /* second: only the offsets change */
    [enc setVertexBufferOffset:256 atIndex:1];
    [enc setFragmentBufferOffset:256 atIndex:0];
    [enc setFragmentBufferOffset:784 atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    /* third: bytes handed over with the call, and a buffer at an offset again */
    [enc setVertexBytes:&third length:sizeof(third) atIndex:1];
    [enc setFragmentBuffer:fu offset:512 atIndex:0];
    [enc setFragmentBytes:none length:sizeof(none) atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "bind.uniform"))
        return false;
    return expect(t, tex, "bind.uniform", rects, 3);
}

/* --- buffers read by index: no vertex descriptor, vertex_id and instance_id ----------------------------------- */

static NSString *const g_pull_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Inst { float2 offset; float2 scale; float4 color; };\n"
     "struct POut { float4 pos [[position]]; float4 color [[flat]]; };\n"
     "vertex POut pull_v(uint vid [[vertex_id]], uint iid [[instance_id]], const device float2 *corners [[buffer(0)]],\n"
     "                   const device Inst *inst [[buffer(2)]])\n"
     "{\n"
     "    Inst i = inst[iid];\n"
     "    POut o;\n"
     "    o.pos = float4(corners[vid] * i.scale + i.offset, 0.0, 1.0);\n"
     "    o.color = i.color;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 pull_f(POut in [[stage_in]]) { return in.color; }\n";

struct inst {
    float offset[2], scale[2], color[4];
};

/*
 * A vertex function without a vertex descriptor: it reads its corners from one buffer by vertex_id and its
 * instance from another by instance_id. Two draws: four instances from the first vertex; then two instances with a
 * first vertex of 6 and a first instance of 2, for which vertex_id starts at 6 (the corners there are the left
 * half of the square) and instance_id at 2.
 */
static bool bind_pull(struct amt *t)
{
    static const struct rect whole[4] = {
        { 2, 2, 14, 14, { 255, 0, 0, 255 } },   { 18, 2, 30, 14, { 0, 255, 0, 255 } },
        { 34, 2, 62, 14, { 0, 0, 255, 255 } },  { 2, 20, 62, 44, { 90, 80, 70, 255 } },
    };
    /* the second draw paints the left halves of instances 2 and 3 again, shifted down by 16 pixels, in other colours */
    static const struct rect again[2] = {
        { 34, 48, 48, 60, { 255, 255, 0, 255 } },   { 2, 46, 32, 62, { 0, 255, 255, 255 } },
    };
    struct rect all[6];
    float corners[24];
    struct inst inst[6];
    id<MTLLibrary> lib = amt_library(t, g_pull_source, "bind.pull");
    id<MTLRenderPipelineState> state = amt_pipeline(t, lib, @"pull_v", @"pull_f", MTLPixelFormatRGBA8Unorm, nil, "bind.pull");
    id<MTLTexture> tex = target(t);

    NEED(state && tex, "bind.pull: a pipeline state without a vertex descriptor, and a target");
    memcpy(corners, g_unit, sizeof(g_unit));
    for (int i = 0; i < 6; i++) {               /* corners 6 to 11: the left half of the unit square */
        corners[12 + 2 * i] = g_unit[2 * i] * 0.5f;
        corners[12 + 2 * i + 1] = g_unit[2 * i + 1];
    }
    for (int i = 0; i < 4; i++) {
        const struct place p = place_of(&whole[i]);

        memcpy(inst[i].offset, p.offset, 8);
        memcpy(inst[i].scale, p.scale, 8);
        color_of(&whole[i], inst[i].color);
        all[i] = whole[i];
    }
    /* instances 4 and 5 are what the second draw reads as instance 2 and 3 of a buffer bound 2 structures further on */
    for (int i = 0; i < 2; i++) {
        struct rect full = again[i];            /* (the instance places the whole square; the corners halve it) */

        full.x1 = full.x0 + 2 * (again[i].x1 - again[i].x0);
        const struct place p = place_of(&full);
        memcpy(inst[4 + i].offset, p.offset, 8);
        memcpy(inst[4 + i].scale, p.scale, 8);
        color_of(&again[i], inst[4 + i].color);
        all[4 + i] = again[i];
    }
    id<MTLBuffer> cbuf = [t->dev newBufferWithBytes:corners length:sizeof(corners) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ibuf = [t->dev newBufferWithBytes:inst length:sizeof(inst) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(tex)];

    NEED(cbuf && ibuf && enc, "bind.pull: two buffers and a render encoder");
    [enc setRenderPipelineState:state];
    [enc setVertexBuffer:cbuf offset:0 atIndex:0];
    [enc setVertexBuffer:ibuf offset:0 atIndex:2];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
    [enc setVertexBufferOffset:2 * sizeof(struct inst) atIndex:2];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:6 instanceCount:2 baseInstance:2];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "bind.pull"))
        return false;
    return expect(t, tex, "bind.pull", all, 6);
}

/* --- vertex data: several attributes, formats and layouts ----------------------------------------------------- */

static NSString *const g_layout_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct LIn {\n"
     "    float2 pos [[attribute(0)]];\n"
     "    float4 color [[attribute(1)]];\n"
     "    float2 shift [[attribute(2)]];\n"
     "    uint2 sel [[attribute(3)]];\n"
     "    float3 gain [[attribute(5)]];\n"
     "    float4 base [[attribute(9)]];\n"
     "};\n"
     "struct LOut { float4 pos [[position]]; float4 color; };\n"
     "vertex LOut lay_v(LIn in [[stage_in]])\n"
     "{\n"
     "    LOut o;\n"
     "    o.pos = float4(in.pos + in.shift, 0.0, 1.0);\n"
     "    o.color = in.color * float4(in.gain, 1.0) + in.base;\n"
     "    if (in.sel.x == 7 && in.sel.y == 65535)\n"
     "        o.color.b += 50.0 / 255.0;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 lay_f(LOut in [[stage_in]]) { return in.color; }\n";

struct lay_a {              /* buffer 0, 24 bytes a vertex: 4 unused, the position, the gain */
    float unused;
    float pos[2];
    float gain[3];
};
struct lay_b {              /* buffer 30, 8 bytes a vertex: the colour in bytes, two 16-bit numbers */
    uint8_t color[4];
    uint16_t sel[2];
};

static id<MTLRenderPipelineState> layout_pipeline(struct amt *t, id<MTLLibrary> lib, NSUInteger rate, const char *what)
{
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];

    vd.attributes[0].format = MTLVertexFormatFloat2;                vd.attributes[0].offset = 4;    vd.attributes[0].bufferIndex = 0;
    vd.attributes[5].format = MTLVertexFormatFloat3;                vd.attributes[5].offset = 12;   vd.attributes[5].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatUChar4Normalized;      vd.attributes[1].offset = 0;    vd.attributes[1].bufferIndex = 30;
    vd.attributes[3].format = MTLVertexFormatUShort2;               vd.attributes[3].offset = 4;    vd.attributes[3].bufferIndex = 30;
    vd.attributes[2].format = MTLVertexFormatFloat2;                vd.attributes[2].offset = 0;    vd.attributes[2].bufferIndex = 7;
    vd.attributes[9].format = MTLVertexFormatUShort4Normalized;     vd.attributes[9].offset = 8;    vd.attributes[9].bufferIndex = 12;
    vd.layouts[0].stride = sizeof(struct lay_a);
    vd.layouts[30].stride = sizeof(struct lay_b);
    vd.layouts[7].stride = 8;
    vd.layouts[7].stepFunction = MTLVertexStepFunctionPerInstance;
    vd.layouts[7].stepRate = rate;
    vd.layouts[12].stride = 16;
    vd.layouts[12].stepFunction = MTLVertexStepFunctionConstant;   /* every vertex of every instance reads the same */
    vd.layouts[12].stepRate = 0;
    return amt_pipeline(t, lib, @"lay_v", @"lay_f", MTLPixelFormatRGBA8Unorm, vd, what);
}

/*
 * Six attributes from four buffers: positions and a float3 from buffer 0 (24 bytes a vertex, bound at an offset
 * of 16), a colour in normalized bytes and two unsigned 16-bit numbers from buffer 30 (Metal's last slot), a
 * shift that steps per instance from buffer 7, and a base colour in normalized 16-bit numbers from buffer 12 that
 * every vertex reads alike (a constant step). Three instances with a step rate of 1; then, with a second pipeline
 * state whose step rate is 2, four instances, of which two and two share a shift.
 */
static bool bind_layouts(struct amt *t)
{
    static const struct rect first = { 4, 4, 16, 16, { 200, 100, 50, 255 } };   /* 200,100,99 x gain 1,1,0 + blue 50 */
    static const int shift_px[3][2] = { { 0, 0 }, { 20, 0 }, { 40, 8 } };       /* rate 1: three instances */
    static const int shift2_px[2][2] = { { 0, 30 }, { 24, 40 } };               /* rate 2: instances 0,1 and 2,3 */
    struct rect all[5];
    uint8_t abuf[16 + 6 * sizeof(struct lay_a)];
    struct lay_b b[6];
    float shifts[3][2], shifts2[2][2];
    uint16_t base[16] = { 0 };
    id<MTLLibrary> lib = amt_library(t, g_layout_source, "bind.layouts");
    id<MTLRenderPipelineState> rate1 = layout_pipeline(t, lib, 1, "bind.layouts (step rate 1)");
    id<MTLRenderPipelineState> rate2 = layout_pipeline(t, lib, 2, "bind.layouts (step rate 2)");
    id<MTLTexture> tex = target(t);

    NEED(rate1 && rate2 && tex, "bind.layouts: two pipeline states and a target");
    memset(abuf, 0xee, sizeof(abuf));
    for (int i = 0; i < 6; i++) {
        struct lay_a a = { 123.0f, { ndc_x(first.x0) + g_unit[2 * i] * (ndc_x(first.x1) - ndc_x(first.x0)),
                                     ndc_y(first.y0) + g_unit[2 * i + 1] * (ndc_y(first.y1) - ndc_y(first.y0)) },
                           { 1.0f, 1.0f, 0.0f } };

        memcpy(abuf + 16 + i * sizeof(a), &a, sizeof(a));
        b[i] = (struct lay_b){ { 200, 100, 99, 255 }, { 7, 65535 } };
    }
    for (int i = 0; i < 3; i++) {
        shifts[i][0] = 2.0f * shift_px[i][0] / W;
        shifts[i][1] = -2.0f * shift_px[i][1] / H;
        all[i] = first;
        all[i].x0 += shift_px[i][0]; all[i].x1 += shift_px[i][0];
        all[i].y0 += shift_px[i][1]; all[i].y1 += shift_px[i][1];
    }
    for (int i = 0; i < 2; i++) {
        shifts2[i][0] = 2.0f * shift2_px[i][0] / W;
        shifts2[i][1] = -2.0f * shift2_px[i][1] / H;
        all[3 + i] = first;
        all[3 + i].x0 += shift2_px[i][0]; all[3 + i].x1 += shift2_px[i][0];
        all[3 + i].y0 += shift2_px[i][1]; all[3 + i].y1 += shift2_px[i][1];
        /* the second draw's base colour adds 20/255 of red: 65535 * 20 / 255 = 5140 exactly */
        all[3 + i].rgba[0] = 220;
    }
    base[8 + 4] = 5140;         /* the second element (offset 16): at offset 8 in it, red */
    id<MTLBuffer> va = [t->dev newBufferWithBytes:abuf length:sizeof(abuf) options:MTLResourceStorageModeShared];
    id<MTLBuffer> vb = [t->dev newBufferWithBytes:b length:sizeof(b) options:MTLResourceStorageModeShared];
    id<MTLBuffer> vs1 = [t->dev newBufferWithBytes:shifts length:sizeof(shifts) options:MTLResourceStorageModeShared];
    id<MTLBuffer> vs2 = [t->dev newBufferWithBytes:shifts2 length:sizeof(shifts2) options:MTLResourceStorageModeShared];
    id<MTLBuffer> vc = [t->dev newBufferWithBytes:base length:sizeof(base) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(tex)];

    NEED(va && vb && vs1 && vs2 && vc && enc, "bind.layouts: five buffers and a render encoder");
    [enc setRenderPipelineState:rate1];
    [enc setVertexBuffer:va offset:16 atIndex:0];
    [enc setVertexBuffer:vb offset:0 atIndex:30];
    [enc setVertexBuffer:vs1 offset:0 atIndex:7];
    [enc setVertexBuffer:vc offset:0 atIndex:12];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:3];
    [enc setRenderPipelineState:rate2];
    [enc setVertexBuffer:vs2 offset:0 atIndex:7];
    [enc setVertexBufferOffset:16 atIndex:12];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:4];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "bind.layouts"))
        return false;
    return expect(t, tex, "bind.layouts", all, 5);
}

/* --- indexed and indirect draws -------------------------------------------------------------------------------- */

static NSString *const g_index_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct IIn { float2 pos [[attribute(0)]]; float4 color [[attribute(1)]]; };\n"
     "struct IOut { float4 pos [[position]]; float4 color; };\n"
     "struct Step { float2 step; };\n"
     "vertex IOut idx_v(IIn in [[stage_in]], uint iid [[instance_id]], constant Step &s [[buffer(1)]])\n"
     "{\n"
     "    IOut o;\n"
     "    o.pos = float4(in.pos + s.step * float(iid), 0.0, 1.0);\n"
     "    o.color = in.color;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 idx_f(IOut in [[stage_in]]) { return in.color; }\n";

struct ivertex {
    float pos[2];
    uint8_t color[4];
};

/* Three squares of four corners each: A, B and C. */
static const struct rect g_squares[3] = {
    { 2, 2, 12, 12, { 255, 0, 0, 255 } }, { 2, 16, 12, 26, { 0, 255, 0, 255 } }, { 2, 30, 12, 40, { 0, 0, 255, 255 } },
};

struct index_scene {
    id<MTLRenderPipelineState> state;
    id<MTLTexture> tex;
    id<MTLBuffer> vertices, i16, i32, step;
};

static bool index_scene(struct amt *t, struct index_scene *s, const char *what)
{
    /* the corners of a square in the order 0 1 2 / 2 1 3 */
    static const uint16_t i16[12] = { 0, 1, 2, 2, 1, 3, 4, 5, 6, 6, 5, 7 };
    static const uint32_t i32[6] = { 0, 1, 2, 2, 1, 3 };
    static const float step[2] = { 2.0f * 14 / W, 0.0f };       /* an instance lies 14 pixels to the right of the one before */
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    struct ivertex v[12];
    id<MTLLibrary> lib = amt_library(t, g_index_source, what);

    for (int q = 0; q < 3; q++) {
        const struct rect *r = &g_squares[q];
        const int cx[4] = { r->x0, r->x1, r->x0, r->x1 }, cy[4] = { r->y0, r->y0, r->y1, r->y1 };

        for (int c = 0; c < 4; c++) {
            v[4 * q + c].pos[0] = ndc_x(cx[c]);
            v[4 * q + c].pos[1] = ndc_y(cy[c]);
            memcpy(v[4 * q + c].color, r->rgba, 4);
        }
    }
    vd.attributes[0].format = MTLVertexFormatFloat2;
    vd.attributes[0].offset = 0;
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatUChar4Normalized;
    vd.attributes[1].offset = 8;
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(struct ivertex);
    s->state = amt_pipeline(t, lib, @"idx_v", @"idx_f", MTLPixelFormatRGBA8Unorm, vd, what);
    s->tex = target(t);
    s->vertices = [t->dev newBufferWithBytes:v length:sizeof(v) options:MTLResourceStorageModeShared];
    s->i16 = [t->dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
    s->i32 = [t->dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
    s->step = [t->dev newBufferWithBytes:step length:sizeof(step) options:MTLResourceStorageModeShared];
    NEED(s->state && s->tex && s->vertices && s->i16 && s->i32 && s->step, "%s: a pipeline state, a target and four buffers", what);
    return true;
}

static struct rect shifted(const struct rect *r, int instances_right)
{
    struct rect s = *r;

    s.x0 += 14 * instances_right;
    s.x1 += 14 * instances_right;
    return s;
}

/*
 * Square A with 16-bit indices; square B with 16-bit indices from an offset in the index buffer; square C with
 * 32-bit indices 0 to 3 and a base vertex of 8; and square A again as two instances with a base instance of 1,
 * which instance_id shows (the vertex function moves an instance to the right by its number).
 */
static bool bind_indexed(struct amt *t)
{
    struct index_scene s;
    struct rect all[5];

    if (!index_scene(t, &s, "bind.indexed"))
        return false;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(s.tex)];

    NEED(enc, "bind.indexed: a render encoder");
    [enc setRenderPipelineState:s.state];
    [enc setVertexBuffer:s.vertices offset:0 atIndex:0];
    [enc setVertexBuffer:s.step offset:0 atIndex:1];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:s.i16 indexBufferOffset:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:s.i16 indexBufferOffset:12];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt32 indexBuffer:s.i32 indexBufferOffset:0
                 instanceCount:1 baseVertex:8 baseInstance:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:6 indexType:MTLIndexTypeUInt16 indexBuffer:s.i16 indexBufferOffset:0
                 instanceCount:2 baseVertex:0 baseInstance:1];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "bind.indexed"))
        return false;
    all[0] = g_squares[0];
    all[1] = g_squares[1];
    all[2] = g_squares[2];
    all[3] = shifted(&g_squares[0], 1);
    all[4] = shifted(&g_squares[0], 2);
    return expect(t, s.tex, "bind.indexed", all, 5);
}

/* The same draws with their arguments in a buffer: two instances of square B from instance 2 on, not indexed
 * (as two triangles from six corners of their own), and square C indexed with a base vertex of 8. */
static bool bind_indirect(struct amt *t)
{
    struct index_scene s;
    struct rect all[3];
    struct ivertex six[6];
    MTLDrawPrimitivesIndirectArguments plain = { .vertexCount = 6, .instanceCount = 2, .vertexStart = 0, .baseInstance = 2 };
    MTLDrawIndexedPrimitivesIndirectArguments indexed = { .indexCount = 6, .instanceCount = 1, .indexStart = 0, .baseVertex = 8,
                                                          .baseInstance = 0 };
    uint8_t args[64];

    if (!index_scene(t, &s, "bind.indirect"))
        return false;
    /* square B as six corners */
    {
        static const int order[6] = { 0, 1, 2, 2, 1, 3 };
        const struct ivertex *v = (const struct ivertex *)s.vertices.contents + 4;

        for (int i = 0; i < 6; i++)
            six[i] = v[order[i]];
    }
    memset(args, 0, sizeof(args));
    memcpy(args + 8, &plain, sizeof(plain));
    memcpy(args + 40, &indexed, sizeof(indexed));
    id<MTLBuffer> sixbuf = [t->dev newBufferWithBytes:six length:sizeof(six) options:MTLResourceStorageModeShared];
    id<MTLBuffer> argbuf = [t->dev newBufferWithBytes:args length:sizeof(args) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(s.tex)];

    NEED(sixbuf && argbuf && enc, "bind.indirect: two buffers and a render encoder");
    [enc setRenderPipelineState:s.state];
    [enc setVertexBuffer:sixbuf offset:0 atIndex:0];
    [enc setVertexBuffer:s.step offset:0 atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:argbuf indirectBufferOffset:8];
    [enc setVertexBuffer:s.vertices offset:0 atIndex:0];
    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexType:MTLIndexTypeUInt32 indexBuffer:s.i32 indexBufferOffset:0
                indirectBuffer:argbuf indirectBufferOffset:40];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "bind.indirect"))
        return false;
    all[0] = shifted(&g_squares[1], 2);
    all[1] = shifted(&g_squares[1], 3);
    all[2] = g_squares[2];
    return expect(t, s.tex, "bind.indirect", all, 3);
}

/* --- every buffer slot of a stage ------------------------------------------------------------------------------ */

/*
 * A fragment function with 31 buffers, Metal's whole number for a stage, each a float4 of its own; the colour is
 * their sum. Buffer n holds (n + 1) / 255 in channel n % 4, so every channel is a sum of 7 or 8 distinct values
 * and a buffer that is missing, doubled or exchanged for another shows. The vertex function reads its corners
 * from its buffer 30 and its placement from its buffer 29.
 */
static bool bind_many(struct amt *t)
{
    static const struct rect r = { 8, 8, 56, 56, { 0, 0, 0, 0 } };
    struct rect want = r;
    NSMutableString *src = [NSMutableString stringWithString:
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct Place { float2 scale; float2 offset; };\n"
         "struct MOut { float4 pos [[position]]; };\n"
         "vertex MOut many_v(uint vid [[vertex_id]], const device float2 *corners [[buffer(30)]], constant Place &p [[buffer(29)]])\n"
         "{\n"
         "    MOut o;\n"
         "    o.pos = float4(corners[vid] * p.scale + p.offset, 0.0, 1.0);\n"
         "    return o;\n"
         "}\n"
         "fragment float4 many_f(MOut in [[stage_in]]"];
    float values[31][4];
    int sum[4] = { 0, 0, 0, 0 };

    for (int n = 0; n < 31; n++)
        [src appendFormat:@",\n    constant float4 &b%d [[buffer(%d)]]", n, n];
    [src appendString:@")\n{\n    return b0"];
    for (int n = 1; n < 31; n++)
        [src appendFormat:@" + b%d", n];
    [src appendString:@";\n}\n"];
    memset(values, 0, sizeof(values));
    for (int n = 0; n < 31; n++) {
        values[n][n % 4] = (n + 1) / 255.0f;
        sum[n % 4] += n + 1;
    }
    for (int ch = 0; ch < 4; ch++)
        want.rgba[ch] = (uint8_t)sum[ch];        /* 120, 128, 136, 112 */
    id<MTLLibrary> lib = amt_library(t, src, "bind.many");
    id<MTLRenderPipelineState> state = amt_pipeline(t, lib, @"many_v", @"many_f", MTLPixelFormatRGBA8Unorm, nil, "bind.many");
    id<MTLTexture> tex = target(t);
    const struct place p = place_of(&r);
    id<MTLBuffer> corners = [t->dev newBufferWithBytes:g_unit length:sizeof(g_unit) options:MTLResourceStorageModeShared];
    id<MTLBuffer> place = [t->dev newBufferWithBytes:&p length:sizeof(p) options:MTLResourceStorageModeShared];
    /* the 31 values lie 256 bytes apart in one buffer, in reverse order, so that slot and place in the buffer differ */
    id<MTLBuffer> all = [t->dev newBufferWithLength:31 * 256 options:MTLResourceStorageModeShared];

    NEED(state && tex && corners && place && all, "bind.many: a pipeline state of a fragment function with 31 buffers, a target, three buffers");
    for (int n = 0; n < 31; n++)
        memcpy((uint8_t *)all.contents + 256 * (30 - n), values[n], sizeof(values[n]));
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(tex)];

    NEED(enc, "bind.many: a render encoder");
    [enc setRenderPipelineState:state];
    [enc setVertexBuffer:corners offset:0 atIndex:30];
    [enc setVertexBuffer:place offset:0 atIndex:29];
    for (int n = 0; n < 31; n++)
        [enc setFragmentBuffer:all offset:256 * (30 - n) atIndex:n];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "bind.many"))
        return false;
    return expect(t, tex, "bind.many", &want, 1);
}

/* --- two pipeline states taken in turn ------------------------------------------------------------------------- */

/*
 * Two pipeline states whose functions have other arguments (the uniform pair and the pull pair above), taken in
 * turn for eight draws in one pass, each draw with data of its own: what one state's functions are given must
 * still be there, or be given again, when its turn comes round.
 */
static bool bind_switch(struct amt *t)
{
    id<MTLLibrary> ulib = amt_library(t, g_uniform_source, "bind.switch"), plib = amt_library(t, g_pull_source, "bind.switch");
    id<MTLRenderPipelineState> uni = amt_pipeline(t, ulib, @"uni_v", @"uni_f", MTLPixelFormatRGBA8Unorm, unit_descriptor(), "bind.switch");
    id<MTLRenderPipelineState> pull = amt_pipeline(t, plib, @"pull_v", @"pull_f", MTLPixelFormatRGBA8Unorm, nil, "bind.switch");
    id<MTLTexture> tex = target(t);
    id<MTLBuffer> quad = [t->dev newBufferWithBytes:g_unit length:sizeof(g_unit) options:MTLResourceStorageModeShared];
    struct rect all[8];
    static const float one[4] = { 1, 1, 1, 1 }, none[4] = { 0, 0, 0, 0 };

    NEED(uni && pull && tex && quad, "bind.switch: two pipeline states, a target and a buffer");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass(tex)];
    NEED(enc, "bind.switch: a render encoder");
    /* buffer 0 of the vertex stage is the same six corners for both: vertex data for the one, an argument for the other */
    [enc setVertexBuffer:quad offset:0 atIndex:0];
    [enc setFragmentBytes:none length:sizeof(none) atIndex:1];
    for (int i = 0; i < 8; i++) {
        struct rect r = { 2 + 7 * i, 4 + 6 * i, 2 + 7 * i + 10, 4 + 6 * i + 12, { (uint8_t)(30 * i + 15), (uint8_t)(255 - 30 * i), (uint8_t)(17 * i), 255 } };
        const struct place p = place_of(&r);
        float color[4];

        color_of(&r, color);
        all[i] = r;
        if (i & 1) {
            struct inst in;

            memcpy(in.offset, p.offset, 8);
            memcpy(in.scale, p.scale, 8);
            memcpy(in.color, color, 16);
            [enc setRenderPipelineState:pull];
            [enc setVertexBytes:&in length:sizeof(in) atIndex:2];
        } else {
            struct vu u;

            memcpy(u.scale, p.scale, 8);
            memcpy(u.offset, p.offset, 8);
            memcpy(u.tint, one, 16);
            [enc setRenderPipelineState:uni];
            [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
            [enc setFragmentBytes:color length:sizeof(color) atIndex:0];
        }
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "bind.switch"))
        return false;
    return expect(t, tex, "bind.switch", all, 8);
}

bool amt_part_bind(struct amt *t)
{
    if (amt_want("bind.uniform"))
        bind_uniform(t);
    if (amt_want("bind.pull"))
        bind_pull(t);
    if (amt_want("bind.layouts"))
        bind_layouts(t);
    if (amt_want("bind.indexed"))
        bind_indexed(t);
    if (amt_want("bind.indirect"))
        bind_indirect(t);
    if (amt_want("bind.many"))
        bind_many(t);
    if (amt_want("bind.switch"))
        bind_switch(t);
    return true;
}
