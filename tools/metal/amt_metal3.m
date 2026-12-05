/* SPDX-License-Identifier: MIT */
/*
 * The part "metal3" of tools/arcxe-metal: what a device of GPU family Metal3 has beyond the families below it
 * (docs/HOW-IT-WORKS.md, section 8, "Metal 3"), each row a test of its own, the same program on the card and on a
 * device of Apple's (arcxe-metal --ref).
 *
 *   metal3.tess.quad          a quad patch whose edges are curves: how much of the target it covers says how many
 *                             segments each edge was cut into, so which factor went to which edge
 *   metal3.tess.inside        the two inside factors, read off the colour in the patch's middle
 *   metal3.tess.partition     the partition modes (pow2, integer, the two fractional ones at whole factors), the
 *                             pipeline's highest factor, and the encoder's scale
 *   metal3.tess.triangle      a triangle patch, each edge in turn cut into four
 *   metal3.tess.steps         the factors' step functions: constant, per patch, per instance, per patch and instance
 *   metal3.tess.data          data per patch and per instance, the patch's number, a first patch that is not 0
 *   metal3.tess.indexed       control points named by an index buffer of 16 and of 32 bits
 *   metal3.tess.patch_index   patches named by a patch index buffer: what follows it and what does not
 *   metal3.tess.winding       the winding the tessellator gives its triangles, seen by culling
 *   metal3.mesh.cells         a mesh function alone: threadgroups that each give a quad, or nothing
 *   metal3.mesh.indirect      the same with the grid of threadgroups read from a buffer
 *   metal3.mesh.object        a mesh function behind an object function, which says how many mesh threadgroups
 *                             there are and hands them a payload
 *   metal3.ray.primitive      a kernel that sends rays into an acceleration structure of triangles (intersector)
 *   metal3.ray.query          the same with an intersection query
 *   metal3.ray.instances      an acceleration structure of instances: matrices, masks, user IDs
 *   metal3.ray.fragment       a fragment function that sends a ray for its pixel
 *   metal3.ray.refit          a structure refitted to vertices that moved
 *   metal3.ray.compact        the size of a compacted copy, the copy, and rays into it
 *   metal3.functions.compute  a kernel that calls through a table of functions the program fills, and fills anew
 *   metal3.functions.render   a fragment function that does
 *   metal3.io                 fast resource loading: an I/O command buffer that loads parts of a file into buffers,
 *                             into a texture and into the program's memory
 *   metal3.archive            a binary archive: pipelines added, asked for with "fail if not in the archive",
 *                             written to a file and read again
 *   metal3.primitive_id       a fragment function that reads the number of its primitive
 *   metal3.query_lod          a fragment function that asks which level a sample would read
 */
#import "amt.h"

/* How many pixels of a w x h RGBA8 picture, within the rows y0 to y1 and columns x0 to x1, have a blue of 255. */
static size_t m3_covered(NSData *got, uint32_t w, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1)
{
    const uint8_t *p = got.bytes;
    size_t n = 0;

    for (uint32_t y = y0; y < y1; y++)
        for (uint32_t x = x0; x < x1; x++)
            n += p[4 * ((size_t)y * w + x) + 2] == 255;
    return n;
}

static uint16_t m3_half(float f)
{
    union { float f; uint32_t u; } v = { f };
    const uint32_t sign = (v.u >> 16) & 0x8000, mant = v.u & 0x7fffff;
    const int exp = (int)((v.u >> 23) & 0xff) - 127 + 15;

    if (f == 0)
        return (uint16_t)sign;
    if (exp >= 31)
        return (uint16_t)(sign | 0x7c00 | (((v.u >> 23) & 0xff) == 0xff && mant ? 0x200 : 0));
    if (exp <= 0)
        return (uint16_t)sign;          /* (no factor of these tests is that small) */
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

/* --- tessellation ------------------------------------------------------------------------------------------------ */

/*
 * The functions. A quad patch of four control points that are the corners of where it lies; mode 0 pulls the top
 * and the bottom edge towards the middle by a curve along u (the edges v = 0 and v = 1 become arcs), mode 1 the
 * left and the right edge by a curve along v, mode 2 leaves the patch a rectangle. The colour is (2u-1)^2,
 * (2v-1)^2, 1: not linear, so that what a pixel in the middle shows is the value at the vertices around it.
 */
static NSString *const k_tess_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct CP { float2 p [[attribute(0)]]; };\n"
     "struct PIn { patch_control_point<CP> cp; };\n"
     "struct POut { float4 pos [[position]]; float4 color; };\n"
     "struct Params { uint mode; float k; };\n"
     "static float gcurve(float u) { float s = 2.0 * u - 1.0; return 0.4 + 0.5 * (1.0 - s * s); }\n"
     "static POut quad_point(float2 c0, float2 c1, float2 c2, float2 c3, float2 uv, uint mode)\n"
     "{\n"
     "    POut o;\n"
     "    float2 lo = mix(c0, c1, uv.x), hi = mix(c3, c2, uv.x);\n"
     "    float2 mid = 0.25 * (c0 + c1 + c2 + c3);\n"
     "    float2 p = mix(lo, hi, uv.y) - mid;\n"
     "    if (mode == 0) p.y *= gcurve(uv.x);\n"
     "    if (mode == 1) p.x *= gcurve(uv.y);\n"
     "    o.pos = float4(p + mid, 0.0, 1.0);\n"
     "    float su = 2.0 * uv.x - 1.0, sv = 2.0 * uv.y - 1.0;\n"
     "    o.color = float4(su * su, sv * sv, 1.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "[[patch(quad, 4)]]\n"
     "vertex POut tq(PIn in [[stage_in]], float2 uv [[position_in_patch]], constant Params &pr [[buffer(1)]])\n"
     "{\n"
     "    return quad_point(in.cp[0].p, in.cp[1].p, in.cp[2].p, in.cp[3].p, uv, pr.mode);\n"
     "}\n"
     "[[patch(triangle, 3)]]\n"
     "vertex POut tt(PIn in [[stage_in]], float3 b [[position_in_patch]], constant Params &pr [[buffer(1)]])\n"
     "{\n"
     "    POut o;\n"
     "    float2 p0 = in.cp[0].p, p1 = in.cp[1].p, p2 = in.cp[2].p, c = (p0 + p1 + p2) / 3.0;\n"
     "    float2 n0 = normalize(0.5 * (p1 + p2) - c), n1 = normalize(0.5 * (p0 + p2) - c), n2 = normalize(0.5 * (p0 + p1) - c);\n"
     "    float2 p = b.x * p0 + b.y * p1 + b.z * p2;\n"
     "    p += pr.k * 4.0 * (b.y * b.z * n0 + b.x * b.z * n1 + b.x * b.y * n2);\n"
     "    o.pos = float4(p, 0.0, 1.0);\n"
     "    o.color = float4(b.x, b.y, 1.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "struct DIn { patch_control_point<CP> cp; float4 tint [[attribute(1)]]; float2 place [[attribute(2)]]; };\n"
     "[[patch(quad, 4)]]\n"
     "vertex POut tq_data(DIn in [[stage_in]], float2 uv [[position_in_patch]], uint pid [[patch_id]], constant Params &pr [[buffer(1)]])\n"
     "{\n"
     "    POut o = quad_point(in.cp[0].p, in.cp[1].p, in.cp[2].p, in.cp[3].p, uv, pr.mode);\n"
     "    o.pos.y = o.pos.y * in.place.x + in.place.y;\n"
     "    o.color = float4(in.tint.xy, pr.mode == 3 ? float(pid) / 5.0 : 1.0, 1.0);\n"
     "    return o;\n"
     "}\n"
     "fragment float4 tf(POut in [[stage_in]]) { return in.color; }\n";

struct m3_params { uint32_t mode; float k; };

/* The area, in units of the patch's own half (the pixels of half a 64 x 64 target that a patch over all of it
 * covers are 1024 times this), between the middle line and an arc of gcurve cut into n segments. */
static double m3_arc(int n)
{
    double area = 0;

    for (int k = 0; k < n; k++) {
        const double u0 = (double)k / n, u1 = (double)(k + 1) / n, s0 = 2 * u0 - 1, s1 = 2 * u1 - 1;

        area += (2.0 / n) * ((0.4 + 0.5 * (1 - s0 * s0)) + (0.4 + 0.5 * (1 - s1 * s1))) / 2;
    }
    return area;
}

struct m3_tess {
    id<MTLLibrary> lib;
    id<MTLTexture> target;
    id<MTLBuffer> corners;              /* one patch over the whole target: four control points */
};

static MTLVertexDescriptor *m3_tess_vd(bool data)
{
    MTLVertexDescriptor *vd = [MTLVertexDescriptor new];

    vd.attributes[0].format = MTLVertexFormatFloat2;
    vd.attributes[0].bufferIndex = 0;
    vd.layouts[0].stride = 8;
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
    if (data) {
        vd.attributes[1].format = MTLVertexFormatFloat4;
        vd.attributes[1].bufferIndex = 2;
        vd.layouts[2].stride = 16;
        vd.layouts[2].stepFunction = MTLVertexStepFunctionPerPatch;
        vd.attributes[2].format = MTLVertexFormatFloat2;
        vd.attributes[2].bufferIndex = 3;
        vd.layouts[3].stride = 8;
        vd.layouts[3].stepFunction = MTLVertexStepFunctionPerInstance;
    }
    return vd;
}

static MTLRenderPipelineDescriptor *m3_tess_desc(struct m3_tess *s, NSString *fn, bool data)
{
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];

    d.vertexFunction = [s->lib newFunctionWithName:fn];
    d.fragmentFunction = [s->lib newFunctionWithName:@"tf"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.vertexDescriptor = m3_tess_vd(data);
    d.maxTessellationFactor = 16;
    d.tessellationPartitionMode = MTLTessellationPartitionModeInteger;      /* (Metal's own default is pow2) */
    d.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatch;
    return d;
}

static bool m3_tess_begin(struct amt *t, struct m3_tess *s)
{
    static const float corners[8] = { -1, -1, 1, -1, 1, 1, -1, 1 };

    s->lib = amt_library(t, k_tess_source, "tess");
    if (!s->lib)
        return false;
    s->target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget);
    s->corners = [t->dev newBufferWithBytes:corners length:sizeof(corners) options:MTLResourceStorageModeShared];
    NEED(s->target && s->corners, "tess: a target and a buffer of control points");
    return true;
}

/* Draws with `state`: one call of `draw` inside a pass that clears the target to black, and gives what was drawn. */
static NSData *m3_tess_draw(struct amt *t, struct m3_tess *s, id<MTLRenderPipelineState> state, uint32_t mode, float k, const char *what,
                            void (^draw)(id<MTLRenderCommandEncoder> e))
{
    const struct m3_params params = { mode, k };
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(s->target, 0, 0, 0, 1)];

    if (!e) {
        CHECK(0, "%s: a render encoder", what);
        return nil;
    }
    [e setRenderPipelineState:state];
    [e setVertexBuffer:s->corners offset:0 atIndex:0];
    [e setVertexBytes:&params length:sizeof(params) atIndex:1];
    draw(e);
    [e endEncoding];
    if (!amt_commit_wait(cb, what))
        return nil;
    return amt_read(t, s->target, 0, 0, 4, what);
}

static id<MTLBuffer> m3_quad_factors(struct amt *t, const float *six, unsigned int patches)
{
    uint16_t h[6 * 16];

    for (unsigned int i = 0; i < 6 * patches && i < 6 * 16; i++)
        h[i] = m3_half(six[i]);
    return [t->dev newBufferWithBytes:h length:12 * patches options:MTLResourceStorageModeShared];
}

static id<MTLRenderPipelineState> m3_state(struct amt *t, MTLRenderPipelineDescriptor *d, const char *what)
{
    NSError *error = nil;
    id<MTLRenderPipelineState> s = [t->dev newRenderPipelineStateWithDescriptor:d error:&error];

    CHECK(s != nil, "%s: a render pipeline state of a post-tessellation vertex function%s%s", what, error ? ": " : "",
          error ? error.localizedDescription.UTF8String : "");
    return s;
}

/* One patch over the whole target, mode 0 or 1, drawn with these six factors: the two halves' covered pixels. */
static bool m3_quad_halves(struct amt *t, struct m3_tess *s, id<MTLRenderPipelineState> state, uint32_t mode, const float *six, float scale,
                           const char *what, size_t halves[2], const char *record)
{
    id<MTLBuffer> factors = m3_quad_factors(t, six, 1);
    NSData *got = m3_tess_draw(t, s, state, mode, 0, what, ^(id<MTLRenderCommandEncoder> e) {
        [e setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        if (scale != 0)
            [e setTessellationFactorScale:scale];
        [e drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
    });

    if (!got)
        return false;
    /* (mode 0: the rows above the middle are v > 0.5, the edge v = 1; mode 1: the columns left of it are u < 0.5) */
    halves[0] = mode == 0 ? m3_covered(got, 64, 0, 64, 32, 64) : m3_covered(got, 64, 0, 32, 0, 64);
    halves[1] = mode == 0 ? m3_covered(got, 64, 0, 64, 0, 32) : m3_covered(got, 64, 32, 64, 0, 64);
    if (record)
        amt_record(record, 'P', 2, got.bytes, got.length);
    return true;
}

#define M3_AREA_TOL 30
static bool m3_near(size_t got, double want) { return fabs((double)got - want) <= M3_AREA_TOL; }

static bool m3_tess_quad(struct amt *t, struct m3_tess *s)
{
    id<MTLRenderPipelineState> state = m3_state(t, m3_tess_desc(s, @"tq", false), "tess.quad");
    size_t h[2];

    if (!state)
        return false;
    /* edge factors: [0] the edge u = 0, [1] v = 0, [2] u = 1, [3] v = 1 */
    static const float tb[6] = { 1, 2, 1, 4, 4, 4 }, lr[6] = { 3, 1, 2, 1, 4, 4 };
    if (m3_quad_halves(t, s, state, 0, tb, 0, "tess.quad (top and bottom)", h, "metal3.tess.quad.tb"))
        CHECK(m3_near(h[0], 1024 * m3_arc(2)) && m3_near(h[1], 1024 * m3_arc(4)),
              "tess.quad: the edge v = 0 is cut into 2 and the edge v = 1 into 4 (covered: %zu and %zu pixels, expected %.0f and %.0f)",
              h[0], h[1], 1024 * m3_arc(2), 1024 * m3_arc(4));
    if (m3_quad_halves(t, s, state, 1, lr, 0, "tess.quad (left and right)", h, "metal3.tess.quad.lr"))
        CHECK(m3_near(h[0], 1024 * m3_arc(3)) && m3_near(h[1], 1024 * m3_arc(2)),
              "tess.quad: the edge u = 0 is cut into 3 and the edge u = 1 into 2 (covered: %zu and %zu pixels, expected %.0f and %.0f)",
              h[0], h[1], 1024 * m3_arc(3), 1024 * m3_arc(2));
    return true;
}

/* What the colour (2x-1)^2 is at 0.5078 (the middle pixel's centre) when it is linear between n + 1 vertices. */
static double m3_inside_value(int n)
{
    const double x = 32.5 / 64;
    const int k = (int)(x * n);
    const double x0 = (double)k / n, x1 = (double)(k + 1) / n, h0 = (2 * x0 - 1) * (2 * x0 - 1), h1 = (2 * x1 - 1) * (2 * x1 - 1);

    return h0 + (h1 - h0) * (x - x0) / (x1 - x0);
}

static bool m3_tess_inside(struct amt *t, struct m3_tess *s)
{
    id<MTLRenderPipelineState> state = m3_state(t, m3_tess_desc(s, @"tq", false), "tess.inside");
    static const int pairs[3][2] = { { 3, 5 }, { 5, 3 }, { 4, 4 } };

    if (!state)
        return false;
    for (unsigned int i = 0; i < 3; i++) {
        const float six[6] = { 4, 4, 4, 4, (float)pairs[i][0], (float)pairs[i][1] };
        id<MTLBuffer> factors = m3_quad_factors(t, six, 1);
        NSData *got = m3_tess_draw(t, s, state, 2, 0, "tess.inside", ^(id<MTLRenderCommandEncoder> e) {
            [e setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            [e drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        });
        if (!got)
            return false;
        const uint8_t *p = (const uint8_t *)got.bytes + 4 * (32 * 64 + 32);
        const double r = 255 * m3_inside_value(pairs[i][0]), g = 255 * m3_inside_value(pairs[i][1]);
        CHECK(fabs(p[0] - r) <= 4 && fabs(p[1] - g) <= 4 && m3_covered(got, 64, 0, 64, 0, 64) == 64 * 64,
              "tess.inside: inside factors %d and %d: the middle pixel is %.0f, %.0f (it is %u, %u), and the patch covers the target",
              pairs[i][0], pairs[i][1], r, g, p[0], p[1]);
        char record[64];
        snprintf(record, sizeof(record), "metal3.tess.inside.%u", i);
        amt_record(record, 'P', 4, got.bytes, got.length);
    }
    return true;
}

static bool m3_tess_partition(struct amt *t, struct m3_tess *s)
{
    static const struct { MTLTessellationPartitionMode mode; float factor; NSUInteger max; float scale; int cuts; const char *what; } cases[] = {
        { MTLTessellationPartitionModePow2, 3, 16, 0, 4, "pow2 with a factor of 3" },
        { MTLTessellationPartitionModeInteger, 2.5f, 16, 0, 3, "integer with a factor of 2.5" },
        { MTLTessellationPartitionModeFractionalEven, 4, 16, 0, 4, "fractional even with a factor of 4" },
        { MTLTessellationPartitionModeFractionalOdd, 3, 16, 0, 3, "fractional odd with a factor of 3" },
        { MTLTessellationPartitionModeInteger, 4, 2, 0, 2, "integer with a factor of 4 in a pipeline whose highest is 2" },
        { MTLTessellationPartitionModeInteger, 2, 16, 2, 4, "integer with a factor of 2 and a scale of 2" },
        { MTLTessellationPartitionModeInteger, 3, 16, 1, 3, "integer with a factor of 3 and a scale of 1" },
    };

    for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        MTLRenderPipelineDescriptor *d = m3_tess_desc(s, @"tq", false);
        const float six[6] = { 1, cases[i].factor, 1, cases[i].factor, cases[i].factor, cases[i].factor };
        size_t h[2];
        char what[160], record[64];

        d.tessellationPartitionMode = cases[i].mode;
        d.maxTessellationFactor = cases[i].max;
        d.tessellationFactorScaleEnabled = cases[i].scale != 0;
        snprintf(what, sizeof(what), "tess.partition (%s)", cases[i].what);
        snprintf(record, sizeof(record), "metal3.tess.partition.%u", i);
        id<MTLRenderPipelineState> state = m3_state(t, d, what);
        if (!state || !m3_quad_halves(t, s, state, 0, six, cases[i].scale, what, h, record))
            continue;
        CHECK(m3_near(h[0], 1024 * m3_arc(cases[i].cuts)) && m3_near(h[1], 1024 * m3_arc(cases[i].cuts)),
              "tess.partition: %s cuts an edge into %d (covered: %zu and %zu pixels, expected %.0f)", cases[i].what, cases[i].cuts,
              h[0], h[1], 1024 * m3_arc(cases[i].cuts));
    }
    return true;
}

/* The area of a triangle patch as the function tt places it, in pixels of a 64 x 64 target: the polygon of the
 * points on its three edges, edge e (opposite control point e) cut into n[e] segments. */
static double m3_triangle_area(const float p[3][2], const int n[3], float k)
{
    double pts[3 * 64][2], area = 0;
    const double c[2] = { (p[0][0] + p[1][0] + p[2][0]) / 3.0, (p[0][1] + p[1][1] + p[2][1]) / 3.0 };
    int count = 0;

    /* around the triangle: from control point 0 to 1 (the edge opposite 2), 1 to 2 (opposite 0), 2 to 0 (opposite 1) */
    static const int from[3] = { 0, 1, 2 }, to[3] = { 1, 2, 0 }, edge[3] = { 2, 0, 1 };
    for (int s = 0; s < 3; s++) {
        const float *a = p[from[s]], *b = p[to[s]];
        double nx = 0.5 * (a[0] + b[0]) - c[0], ny = 0.5 * (a[1] + b[1]) - c[1];
        const double len = sqrt(nx * nx + ny * ny);

        nx /= len;
        ny /= len;
        for (int i = 0; i < n[edge[s]]; i++) {
            const double w = (double)i / n[edge[s]], bulge = k * 4.0 * w * (1 - w);

            pts[count][0] = a[0] + (b[0] - a[0]) * w + bulge * nx;
            pts[count++][1] = a[1] + (b[1] - a[1]) * w + bulge * ny;
        }
    }
    for (int i = 0; i < count; i++) {
        const int j = (i + 1) % count;

        area += pts[i][0] * pts[j][1] - pts[j][0] * pts[i][1];
    }
    return fabs(area) / 2 * 1024;
}

static bool m3_tess_triangle(struct amt *t, struct m3_tess *s)
{
    static const float p[3][2] = { { -0.7f, -0.6f }, { 0.75f, -0.35f }, { -0.1f, 0.7f } };
    const float k = 0.22f;
    id<MTLBuffer> points = [t->dev newBufferWithBytes:p length:sizeof(p) options:MTLResourceStorageModeShared];
    id<MTLRenderPipelineState> state = m3_state(t, m3_tess_desc(s, @"tt", false), "tess.triangle");

    NEED(points, "tess.triangle: a buffer of control points");
    if (!state)
        return false;
    for (int which = 0; which < 4; which++) {
        /* (the inside factor is 2: with 1 the tessellators differ in what they make of the middle) */
        const int n[3] = { which == 0 ? 4 : 1, which == 1 ? 4 : 1, which == 2 ? 4 : 1 };
        const uint16_t h[4] = { m3_half((float)n[0]), m3_half((float)n[1]), m3_half((float)n[2]), m3_half(which == 3 ? 3 : 2) };
        id<MTLBuffer> factors = [t->dev newBufferWithBytes:h length:sizeof(h) options:MTLResourceStorageModeShared];
        NSData *got = m3_tess_draw(t, s, state, 0, k, "tess.triangle", ^(id<MTLRenderCommandEncoder> e) {
            [e setVertexBuffer:points offset:0 atIndex:0];
            [e setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            [e drawPatches:3 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
        });
        if (!got)
            return false;
        const size_t covered = m3_covered(got, 64, 0, 64, 0, 64);
        const double want = m3_triangle_area(p, n, k);
        CHECK(m3_near(covered, want), "tess.triangle: edge factors %d, %d, %d: each edge is the one opposite the control point of its "
              "number (covered: %zu pixels, expected %.0f)", n[0], n[1], n[2], covered, want);
        amt_note("tess.triangle: factors %d %d %d: %zu pixels; expected %.0f", n[0], n[1], n[2], covered, want);
        char record[64];
        snprintf(record, sizeof(record), "metal3.tess.triangle.%d", which);
        amt_record(record, 'P', 2, got.bytes, got.length);
    }
    return true;
}

/*
 * Two patches side by side (the left and the right half of the target), drawn by two instances: the first in the
 * upper half of the target, the second in the lower. Mode 0, so each patch's covered pixels say how its top and
 * bottom edge were cut. The factors are 2 or 4 by what the step function makes them follow.
 */
struct m3_tess_data {
    id<MTLBuffer> points;               /* three patches: the first lies outside the target */
    id<MTLBuffer> tints;                /* per patch */
    id<MTLBuffer> places;               /* per instance */
};

static bool m3_tess_data_begin(struct amt *t, struct m3_tess_data *d)
{
    static const float points[3][8] = {
        { 3, 3, 4, 3, 4, 4, 3, 4 }, { -1, -1, 0, -1, 0, 1, -1, 1 }, { 0, -1, 1, -1, 1, 1, 0, 1 },
    };
    static const float tints[3][4] = { { 1, 1, 0, 0 }, { 1, 0, 0, 0 }, { 0, 1, 0, 0 } };
    /* (y is scaled by the first and moved by the second: instance 0 over y in 0..1, instance 1 over -1..0) */
    static const float places[3][2] = { { 9, 9 }, { 0.5f, 0.5f }, { 0.5f, -0.5f } };

    d->points = [t->dev newBufferWithBytes:points length:sizeof(points) options:MTLResourceStorageModeShared];
    d->tints = [t->dev newBufferWithBytes:tints length:sizeof(tints) options:MTLResourceStorageModeShared];
    d->places = [t->dev newBufferWithBytes:places length:sizeof(places) options:MTLResourceStorageModeShared];
    NEED(d->points && d->tints && d->places, "tess: buffers of control points, of data per patch and of data per instance");
    return true;
}

/* The covered pixels of the four quarters: [instance][patch]. (Instance 0 is the upper half: rows 0 to 31.) */
static void m3_quarters(NSData *got, size_t q[2][2])
{
    for (int i = 0; i < 2; i++)
        for (int p = 0; p < 2; p++)
            q[i][p] = m3_covered(got, 64, p ? 32 : 0, p ? 64 : 32, i ? 32 : 0, i ? 64 : 32);
}

static bool m3_tess_steps(struct amt *t, struct m3_tess *s)
{
    struct m3_tess_data data;
    static const struct { MTLTessellationFactorStepFunction step; int cuts[2][2]; const char *what; } cases[] = {
        { MTLTessellationFactorStepFunctionConstant, { { 2, 2 }, { 2, 2 } }, "constant" },
        { MTLTessellationFactorStepFunctionPerPatch, { { 2, 4 }, { 2, 4 } }, "per patch" },
        { MTLTessellationFactorStepFunctionPerInstance, { { 2, 2 }, { 4, 4 } }, "per instance" },
        { MTLTessellationFactorStepFunctionPerPatchAndPerInstance, { { 2, 4 }, { 4, 2 } }, "per patch and per instance" },
    };

    if (!m3_tess_data_begin(t, &data))
        return false;
    /*
     * The factor buffer: 12 bytes of something else first (the offset), then the factors of patch 0 (never drawn:
     * the draw begins at patch 1) and so on. "constant" reads the first set whatever the patch; "per instance"
     * the set at the instance's stride; "per patch and per instance" the patch's set after the instance's stride.
     */
    for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        MTLRenderPipelineDescriptor *d = m3_tess_desc(s, @"tq_data", true);
        const MTLTessellationFactorStepFunction step = cases[i].step;
        float sets[8][6];
        uint16_t h[6 + 8 * 6];
        NSUInteger stride = 0;
        unsigned int nsets = 0;
        char what[96], record[64];

        if (step == MTLTessellationFactorStepFunctionConstant) {
            nsets = 1;
            for (int j = 0; j < 6; j++) sets[0][j] = j == 0 || j == 2 ? 1 : 2;
        } else if (step == MTLTessellationFactorStepFunctionPerPatch) {
            /* patches 0, 1, 2 */
            nsets = 3;
            for (unsigned int p = 0; p < 3; p++)
                for (int j = 0; j < 6; j++) sets[p][j] = j == 0 || j == 2 ? 1 : p == 0 ? 7 : p == 1 ? 2 : 4;
        } else if (step == MTLTessellationFactorStepFunctionPerInstance) {
            /* instances 0, 1, 2 (the draw begins at instance 1), a set each: the stride is one set */
            nsets = 3;
            stride = 12;
            for (unsigned int p = 0; p < 3; p++)
                for (int j = 0; j < 6; j++) sets[p][j] = j == 0 || j == 2 ? 1 : p == 0 ? 7 : p == 1 ? 2 : 4;
        } else {
            /* instances 0, 1, 2, three patches' sets each: the stride is three sets */
            nsets = 9 > 8 ? 8 : 9;
            stride = 36;
            memset(sets, 0, sizeof(sets));
        }
        snprintf(what, sizeof(what), "tess.steps (%s)", cases[i].what);
        snprintf(record, sizeof(record), "metal3.tess.steps.%u", i);
        d.tessellationFactorStepFunction = step;
        id<MTLRenderPipelineState> state = m3_state(t, d, what);
        id<MTLBuffer> factors;
        if (step == MTLTessellationFactorStepFunctionPerPatchAndPerInstance) {
            uint16_t all[6 + 9 * 6];

            for (unsigned int inst = 0; inst < 3; inst++)
                for (unsigned int p = 0; p < 3; p++) {
                    /* instance 1: patch 1 cut into 2, patch 2 into 4; instance 2: the other way round */
                    const float f = inst == 0 || p == 0 ? 7 : (inst == 1) == (p == 1) ? 2 : 4;

                    for (int j = 0; j < 6; j++)
                        all[6 + (inst * 3 + p) * 6 + j] = m3_half(j == 0 || j == 2 ? 1 : f);
                }
            memset(all, 0xff, 12);
            factors = [t->dev newBufferWithBytes:all length:sizeof(all) options:MTLResourceStorageModeShared];
        } else {
            memset(h, 0xff, 12);
            for (unsigned int p = 0; p < nsets; p++)
                for (int j = 0; j < 6; j++)
                    h[6 + p * 6 + j] = m3_half(sets[p][j]);
            factors = [t->dev newBufferWithBytes:h length:12 + 12 * nsets options:MTLResourceStorageModeShared];
        }
        if (!state || !factors)
            continue;
        NSData *got = m3_tess_draw(t, s, state, 0, 0, what, ^(id<MTLRenderCommandEncoder> e) {
            [e setVertexBuffer:data.points offset:0 atIndex:0];
            [e setVertexBuffer:data.tints offset:0 atIndex:2];
            [e setVertexBuffer:data.places offset:0 atIndex:3];
            [e setTessellationFactorBuffer:factors offset:12 instanceStride:stride];
            [e drawPatches:4 patchStart:1 patchCount:2 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:2 baseInstance:1];
        });
        if (!got)
            continue;
        size_t q[2][2];
        bool ok = true;
        m3_quarters(got, q);
        for (int inst = 0; inst < 2; inst++)
            for (int p = 0; p < 2; p++)
                ok = ok && fabs((double)q[inst][p] - 512 * m3_arc(cases[i].cuts[inst][p])) <= M3_AREA_TOL;
        CHECK(ok, "tess.steps: factors %s: the two patches of the first instance are cut into %d and %d, those of the second into %d and %d "
              "(covered: %zu %zu, %zu %zu; a patch cut into 2 covers %.0f pixels, into 4 %.0f, into 7 %.0f)", cases[i].what,
              cases[i].cuts[0][0], cases[i].cuts[0][1], cases[i].cuts[1][0], cases[i].cuts[1][1], q[0][0], q[0][1], q[1][0], q[1][1],
              512 * m3_arc(2), 512 * m3_arc(4), 512 * m3_arc(7));
        amt_record(record, 'P', 2, got.bytes, got.length);
    }
    return true;
}

/* Data per patch (a tint), data per instance (where the instance lies), the patch's number, a first patch and a
 * first instance that are not 0: every pixel's colour is known exactly. */
static bool m3_tess_data(struct amt *t, struct m3_tess *s)
{
    struct m3_tess_data data;
    MTLRenderPipelineDescriptor *d = m3_tess_desc(s, @"tq_data", true);
    static const float six[18] = { 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2 };

    if (!m3_tess_data_begin(t, &data))
        return false;
    id<MTLRenderPipelineState> state = m3_state(t, d, "tess.data");
    id<MTLBuffer> factors = m3_quad_factors(t, six, 3);
    if (!state || !factors)
        return false;
    NSData *got = m3_tess_draw(t, s, state, 3, 0, "tess.data", ^(id<MTLRenderCommandEncoder> e) {
        [e setVertexBuffer:data.points offset:0 atIndex:0];
        [e setVertexBuffer:data.tints offset:0 atIndex:2];
        [e setVertexBuffer:data.places offset:0 atIndex:3];
        [e setTessellationFactorBuffer:factors offset:0 instanceStride:0];
        [e drawPatches:4 patchStart:1 patchCount:2 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:2 baseInstance:1];
    });
    if (!got)
        return false;
    const uint8_t *p = got.bytes;
    size_t wrong = 0;
    for (uint32_t y = 0; y < 64; y++)
        for (uint32_t x = 0; x < 64; x++) {
            const uint8_t *px = p + 4 * (y * 64 + x);
            /* the left patch is patch 1 (red, number 1), the right one patch 2 (green, number 2) */
            const uint8_t want[4] = { x < 32 ? 255 : 0, x < 32 ? 0 : 255, x < 32 ? 51 : 102, 255 };

            wrong += memcmp(px, want, 4) != 0;
        }
    CHECK(!wrong, "tess.data: each patch has its own tint and its number (counted from the buffer's first patch), each instance its own "
          "place (%zu of 4096 pixels are wrong; the first is %u %u %u, the last %u %u %u)", wrong, p[0], p[1], p[2],
          p[4 * 4095], p[4 * 4095 + 1], p[4 * 4095 + 2]);
    amt_record("metal3.tess.data", 'B', 0, got.bytes, got.length);
    return true;
}

/* Control points named by an index buffer (two patches that share an edge: six points, eight indices), with indices
 * of 16 and of 32 bits. */
static bool m3_tess_indexed(struct amt *t, struct m3_tess *s)
{
    static const float points[7][2] = { { 9, 9 }, { -1, -1 }, { 0, -1 }, { 1, -1 }, { 1, 1 }, { 0, 1 }, { -1, 1 } };
    /* (four indices of something else first: the offset and the first patch) */
    static const uint16_t i16[14] = { 0, 0, 0, 0, 0, 0, 1, 2, 5, 6, 2, 3, 4, 5 };
    static const uint32_t i32[14] = { 0, 0, 0, 0, 0, 0, 1, 2, 5, 6, 2, 3, 4, 5 };
    static const float tints[3][4] = { { 1, 1, 0, 0 }, { 1, 0, 0, 0 }, { 0, 1, 0, 0 } };
    static const float places[1][2] = { { 1, 0 } };
    /* patch 1's top and bottom are cut into 2, patch 2's into 4 */
    static const float six[18] = { 7, 7, 7, 7, 7, 7, 1, 2, 1, 2, 2, 2, 1, 4, 1, 4, 4, 4 };
    id<MTLBuffer> pb = [t->dev newBufferWithBytes:points length:sizeof(points) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b16 = [t->dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b32 = [t->dev newBufferWithBytes:i32 length:sizeof(i32) options:MTLResourceStorageModeShared];
    id<MTLBuffer> tb = [t->dev newBufferWithBytes:tints length:sizeof(tints) options:MTLResourceStorageModeShared];
    id<MTLBuffer> plb = [t->dev newBufferWithBytes:places length:sizeof(places) options:MTLResourceStorageModeShared];
    id<MTLBuffer> factors = m3_quad_factors(t, six, 3);

    NEED(pb && b16 && b32 && tb && plb && factors, "tess.indexed: its buffers");
    for (int pass = 0; pass < 2; pass++) {
        MTLRenderPipelineDescriptor *d = m3_tess_desc(s, @"tq_data", true);
        const bool wide = pass == 1;
        const char *what = pass == 0 ? "tess.indexed (16-bit indices)" : "tess.indexed (32-bit indices)";

        d.tessellationControlPointIndexType = wide ? MTLTessellationControlPointIndexTypeUInt32 : MTLTessellationControlPointIndexTypeUInt16;
        id<MTLRenderPipelineState> state = m3_state(t, d, what);
        if (!state)
            continue;
        NSData *got = m3_tess_draw(t, s, state, 0, 0, what, ^(id<MTLRenderCommandEncoder> e) {
            [e setVertexBuffer:pb offset:0 atIndex:0];
            [e setVertexBuffer:tb offset:0 atIndex:2];
            [e setVertexBuffer:plb offset:0 atIndex:3];
            [e setTessellationFactorBuffer:factors offset:0 instanceStride:0];
            [e drawIndexedPatches:4 patchStart:1 patchCount:2 patchIndexBuffer:nil patchIndexBufferOffset:0
          controlPointIndexBuffer:wide ? b32 : b16 controlPointIndexBufferOffset:wide ? 8 : 4 instanceCount:1 baseInstance:0];
        });
        if (!got)
            continue;
        const uint8_t *p = got.bytes;
        const size_t left = m3_covered(got, 64, 0, 32, 0, 64), right = m3_covered(got, 64, 32, 64, 0, 64);
        const uint8_t *lp = p + 4 * (32 * 64 + 16), *rp = p + 4 * (32 * 64 + 48);
        CHECK(lp[0] == 255 && lp[1] == 0 && rp[0] == 0 && rp[1] == 255 && m3_near(left, 1024 * m3_arc(2)) && m3_near(right, 1024 * m3_arc(4)),
              "%s: the left patch is red and cut into 2, the right one green and cut into 4 (left %u %u, %zu pixels; right %u %u, %zu pixels; "
              "cut into 2: %.0f, into 4: %.0f)", what, lp[0], lp[1], left, rp[0], rp[1], right, 1024 * m3_arc(2), 1024 * m3_arc(4));
        char record[64];
        snprintf(record, sizeof(record), "metal3.tess.indexed.%d", pass);
        amt_record(record, 'P', 2, got.bytes, got.length);
    }
    return true;
}

/*
 * A patch index buffer. What it names, as a device of Apple's does it: the patch whose control points are drawn
 * (without control point indices: the points at N times the number; with them: the indices at N times the number),
 * the patch whose data per patch is read, and the number the function is given. The factors are not named by it:
 * they are read in the order of the draw, from the first patch on.
 */
static bool m3_tess_patch_index(struct amt *t, struct m3_tess *s)
{
    struct m3_tess_data data;
    /* patch 1's top and bottom are cut into 2, patch 2's into 4 */
    static const float six[18] = { 7, 7, 7, 7, 7, 7, 1, 2, 1, 2, 2, 2, 1, 4, 1, 4, 4, 4 };
    static const uint32_t idx[2][4] = { { 0, 0, 2, 2 }, { 0, 0, 2, 1 } };
    static const float places[1][2] = { { 1, 0 } };
    static const uint16_t i16[14] = { 0, 0, 0, 0, 0, 0, 4, 5, 6, 7, 8, 9, 10, 11 };
    id<MTLBuffer> plb = [t->dev newBufferWithBytes:places length:sizeof(places) options:MTLResourceStorageModeShared];
    id<MTLBuffer> b16 = [t->dev newBufferWithBytes:i16 length:sizeof(i16) options:MTLResourceStorageModeShared];
    id<MTLBuffer> factors = m3_quad_factors(t, six, 3);

    if (!m3_tess_data_begin(t, &data))
        return false;
    NEED(plb && b16 && factors, "tess.patch_index: its buffers");
    for (int indexed = 0; indexed < 2; indexed++)
        for (int k = 0; k < 2; k++)
            for (uint32_t mode = 0; mode <= 3; mode += 3) {
                MTLRenderPipelineDescriptor *d = m3_tess_desc(s, @"tq_data", true);
                id<MTLBuffer> ib = [t->dev newBufferWithBytes:idx[k] length:16 options:MTLResourceStorageModeShared];
                char what[96], record[64];

                snprintf(what, sizeof(what), "tess.patch_index (%s control point indices, patches %u and %u%s)", indexed ? "with" : "without",
                         idx[k][2], idx[k][3], mode ? ", their numbers" : "");
                snprintf(record, sizeof(record), "metal3.tess.patch_index.%d.%d.%u", indexed, k, mode);
                if (indexed)
                    d.tessellationControlPointIndexType = MTLTessellationControlPointIndexTypeUInt16;
                id<MTLRenderPipelineState> state = m3_state(t, d, what);
                if (!state || !ib)
                    continue;
                NSData *got = m3_tess_draw(t, s, state, mode, 0, what, ^(id<MTLRenderCommandEncoder> e) {
                    [e setVertexBuffer:data.points offset:0 atIndex:0];
                    [e setVertexBuffer:data.tints offset:0 atIndex:2];
                    [e setVertexBuffer:plb offset:0 atIndex:3];
                    [e setTessellationFactorBuffer:factors offset:0 instanceStride:0];
                    if (indexed)
                        [e drawIndexedPatches:4 patchStart:1 patchCount:2 patchIndexBuffer:ib patchIndexBufferOffset:4
                      controlPointIndexBuffer:b16 controlPointIndexBufferOffset:4 instanceCount:1 baseInstance:0];
                    else
                        [e drawPatches:4 patchStart:1 patchCount:2 patchIndexBuffer:ib patchIndexBufferOffset:4 instanceCount:1 baseInstance:0];
                });
                if (!got)
                    continue;
                const uint8_t *p = got.bytes, *lp = p + 4 * (32 * 64 + 16), *rp = p + 4 * (32 * 64 + 48);
                if (mode == 3) {
                    /* (a rectangle: the patch's own colour everywhere, its number in the blue) */
                    const bool right = rp[0] == 0 && rp[1] == 255 && rp[2] == 102;
                    const bool left = k == 0 ? lp[0] == 0 && lp[1] == 0 && lp[2] == 0 : lp[0] == 255 && lp[1] == 0 && lp[2] == 51;

                    CHECK(left && right, "%s: the right half is patch 2 (green, number 2), the left half %s (left %u %u %u, right %u %u %u)",
                          what, k == 0 ? "is not drawn" : "patch 1 (red, number 1)", lp[0], lp[1], lp[2], rp[0], rp[1], rp[2]);
                    amt_record(record, 'B', 0, got.bytes, got.length);
                    continue;
                }
                /* patches 2 and 2: the right half twice, cut into 2 and then into 4; patches 2 and 1: the right half
                 * with the first factors of the draw (2), the left half with the second (4) */
                const size_t left = m3_covered(got, 64, 0, 32, 0, 64), right = m3_covered(got, 64, 32, 64, 0, 64);
                const double want_left = k == 0 ? 0 : 1024 * m3_arc(4), want_right = k == 0 ? 1024 * m3_arc(4) : 1024 * m3_arc(2);
                CHECK(m3_near(left, want_left) && m3_near(right, want_right) && rp[0] == 0 && rp[1] == 255 && (k == 0 || (lp[0] == 255 && lp[1] == 0)),
                      "%s: the control points and the tint are those of the patches named, the factors those of the draw's first and second "
                      "patch (left: %u %u, %zu pixels, expected %.0f; right: %u %u, %zu pixels, expected %.0f)", what, lp[0], lp[1], left,
                      want_left, rp[0], rp[1], right, want_right);
                amt_record(record, 'P', 2, got.bytes, got.length);
            }
    return true;
}

/* The winding of the tessellator's triangles is the pipeline's to say; the encoder culls by it. */
static bool m3_tess_winding(struct amt *t, struct m3_tess *s)
{
    static const float six[6] = { 3, 3, 3, 3, 3, 3 };
    id<MTLBuffer> factors = m3_quad_factors(t, six, 1);
    size_t covered[2][2];

    NEED(factors, "tess.winding: a factor buffer");
    for (int w = 0; w < 2; w++) {
        MTLRenderPipelineDescriptor *d = m3_tess_desc(s, @"tq", false);

        d.tessellationOutputWindingOrder = w ? MTLWindingCounterClockwise : MTLWindingClockwise;
        id<MTLRenderPipelineState> state = m3_state(t, d, "tess.winding");
        if (!state)
            return false;
        for (int c = 0; c < 2; c++) {
            NSData *got = m3_tess_draw(t, s, state, 2, 0, "tess.winding", ^(id<MTLRenderCommandEncoder> e) {
                [e setFrontFacingWinding:MTLWindingClockwise];
                [e setCullMode:c ? MTLCullModeFront : MTLCullModeBack];
                [e setTessellationFactorBuffer:factors offset:0 instanceStride:0];
                [e drawPatches:4 patchStart:0 patchCount:1 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:1 baseInstance:0];
            });
            if (!got)
                return false;
            covered[w][c] = m3_covered(got, 64, 0, 64, 0, 64);
        }
    }
    /* (the patch's u runs to the right and its v upwards on the screen; front faces are the clockwise ones here) */
    CHECK(covered[0][0] == 4096 && covered[0][1] == 0 && covered[1][0] == 0 && covered[1][1] == 4096,
          "tess.winding: with the output winding clockwise the triangles of this patch are front faces (drawn when back faces are culled: "
          "%zu pixels, when front faces are: %zu), with counter-clockwise they are back faces (%zu and %zu)", covered[0][0], covered[0][1],
          covered[1][0], covered[1][1]);
    return true;
}

static bool m3_tessellation(struct amt *t)
{
    struct m3_tess s;

    if (!m3_tess_begin(t, &s))
        return false;
    if (amt_want("metal3.tess.quad")) m3_tess_quad(t, &s);
    if (amt_want("metal3.tess.inside")) m3_tess_inside(t, &s);
    if (amt_want("metal3.tess.partition")) m3_tess_partition(t, &s);
    if (amt_want("metal3.tess.triangle")) m3_tess_triangle(t, &s);
    if (amt_want("metal3.tess.steps")) m3_tess_steps(t, &s);
    if (amt_want("metal3.tess.data")) m3_tess_data(t, &s);
    if (amt_want("metal3.tess.indexed")) m3_tess_indexed(t, &s);
    if (amt_want("metal3.tess.winding")) m3_tess_winding(t, &s);
    if (amt_want("metal3.tess.patch_index")) m3_tess_patch_index(t, &s);
    return true;
}

/* --- mesh shaders ------------------------------------------------------------------------------------------------ */

/*
 * A 64 x 64 target as four by four cells. A mesh threadgroup draws one cell as a quad of two triangles: each of its
 * four threads gives one vertex, the first also the count, the indices and what the primitives have. The red is
 * the cell's column (what a vertex has), the green its row (what a primitive has), the blue a number from a buffer.
 */
static NSString *const k_mesh_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct MV { float4 pos [[position]]; float4 color; };\n"
     "struct MP { float4 tint [[flat]]; };\n"
     "using QuadMesh = mesh<MV, MP, 4, 2, topology::triangle>;\n"
     "struct Params { float blue; };\n"
     "static void cell_quad(QuadMesh out, uint tid, float2 cell, float red, float green, float blue)\n"
     "{\n"
     "    MV v;\n"
     "    v.pos = float4(cell * 0.5 - 1.0 + 0.5 * float2(float(tid & 1), float(tid >> 1)), 0.0, 1.0);\n"
     "    v.color = float4(red, 0.0, blue, 1.0);\n"
     "    out.set_vertex(tid, v);\n"
     "    if (tid == 0) {\n"
     "        out.set_primitive_count(2);\n"
     "        out.set_index(0, 0); out.set_index(1, 1); out.set_index(2, 2);\n"
     "        out.set_index(3, 2); out.set_index(4, 1); out.set_index(5, 3);\n"
     "        MP p; p.tint = float4(0.0, green, 0.0, 0.0);\n"
     "        out.set_primitive(0, p); out.set_primitive(1, p);\n"
     "    }\n"
     "}\n"
     /* a mesh function alone: every cell but the last, which gives no primitive */
     "[[mesh]] void mesh_cells(QuadMesh out, uint tid [[thread_index_in_threadgroup]], uint3 gid [[threadgroup_position_in_grid]],\n"
     "                         constant Params &mp [[buffer(0)]])\n"
     "{\n"
     "    if (gid.x == 3 && gid.y == 3) { if (tid == 0) out.set_primitive_count(0); return; }\n"
     "    cell_quad(out, tid, float2(gid.xy), float(gid.x) / 3.0, float(gid.y) / 3.0, mp.blue);\n"
     "}\n"
     /* behind an object function: object n is row n and asks for n + 1 mesh threadgroups, the row's first cells */
     "struct Payload { float shade; uint row; };\n"
     "[[object]] void object_rows(object_data Payload &p [[payload]], mesh_grid_properties grid, uint3 oid [[threadgroup_position_in_grid]],\n"
     "                            constant Params &op [[buffer(1)]])\n"
     "{\n"
     "    p.shade = op.blue;\n"
     "    p.row = oid.x;\n"
     "    grid.set_threadgroups_per_grid(uint3(oid.x + 1, 1, 1));\n"
     "}\n"
     "[[mesh]] void mesh_rows(QuadMesh out, const object_data Payload &p [[payload]], uint tid [[thread_index_in_threadgroup]],\n"
     "                        uint3 gid [[threadgroup_position_in_grid]])\n"
     "{\n"
     "    cell_quad(out, tid, float2(float(gid.x), float(p.row)), float(gid.x) / 3.0, float(p.row) / 3.0, p.shade);\n"
     "}\n"
     "struct MF { float4 color; float4 tint [[flat]]; };\n"
     "fragment float4 mesh_fs(MF in [[stage_in]]) { return float4(in.color.r, in.tint.g, in.color.b, 1.0); }\n";

struct m3_params_blue { float blue; };

static id<MTLRenderPipelineState> m3_mesh_state(struct amt *t, id<MTLLibrary> lib, NSString *object, NSString *mesh, const char *what,
                                                MTLRenderPipelineReflection **reflection)
{
    MTLMeshRenderPipelineDescriptor *d = [MTLMeshRenderPipelineDescriptor new];
    NSError *error = nil;

    d.objectFunction = object ? [lib newFunctionWithName:object] : nil;
    d.meshFunction = [lib newFunctionWithName:mesh];
    d.fragmentFunction = [lib newFunctionWithName:@"mesh_fs"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.payloadMemoryLength = object ? 16 : 0;
    d.maxTotalThreadgroupsPerMeshGrid = 4;
    d.maxTotalThreadsPerMeshThreadgroup = 4;
    d.maxTotalThreadsPerObjectThreadgroup = object ? 1 : 0;
    CHECK(d.meshFunction != nil && (!object || d.objectFunction != nil), "%s: the library has the functions", what);
    id<MTLRenderPipelineState> s = [t->dev newRenderPipelineStateWithMeshDescriptor:d options:reflection ? MTLPipelineOptionBindingInfo : MTLPipelineOptionNone
                                                                         reflection:reflection error:&error];
    CHECK(s != nil, "%s: a render pipeline state of a mesh function%s%s%s", what, object ? " behind an object function" : "", error ? ": " : "",
          error ? error.localizedDescription.UTF8String : "");
    return s;
}

/* How many pixels of the picture are not what the cells should be: drawn(cx, cy) says whether a cell is drawn. */
static size_t m3_mesh_wrong(NSData *got, uint8_t blue, bool (^drawn)(uint32_t cx, uint32_t cy), const uint8_t **first)
{
    const uint8_t *p = got.bytes;
    size_t wrong = 0;

    for (uint32_t y = 0; y < 64; y++)
        for (uint32_t x = 0; x < 64; x++) {
            const uint32_t cx = x / 16, cy = 3 - y / 16;
            const uint8_t want[4] = { drawn(cx, cy) ? (uint8_t)(cx * 85) : 0, drawn(cx, cy) ? (uint8_t)(cy * 85) : 0, drawn(cx, cy) ? blue : 0, 255 };

            if (memcmp(p + 4 * (y * 64 + x), want, 4)) {
                if (!wrong && first)
                    *first = p + 4 * (y * 64 + x);
                wrong++;
            }
        }
    return wrong;
}

static bool m3_mesh(struct amt *t)
{
    if (!amt_announced(t, [t->dev supportsFamily:MTLGPUFamilyMetal3], "mesh shaders (GPU family Metal3)"))
        return true;
    id<MTLLibrary> lib = amt_library(t, k_mesh_source, "mesh");
    if (!lib)
        return false;
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, 64, 64, MTLTextureUsageRenderTarget);
    const struct m3_params_blue mesh_params = { 0.2f }, object_params = { 0.4f };
    static const uint32_t in_buffer[4] = { 9, 4, 4, 1 };
    id<MTLBuffer> grid_buffer = [t->dev newBufferWithBytes:in_buffer length:sizeof(in_buffer) options:MTLResourceStorageModeShared];
    NEED(target && grid_buffer, "mesh: a target and a buffer");

    if (amt_want("metal3.mesh.cells") || amt_want("metal3.mesh.indirect")) {
        MTLRenderPipelineReflection *reflection = nil;
        id<MTLRenderPipelineState> state = m3_mesh_state(t, lib, nil, @"mesh_cells", "mesh.cells", &reflection);

        if (state)
            CHECK(reflection && reflection.meshBindings.count == 1 && reflection.meshBindings[0].index == 0 && reflection.objectBindings.count == 0,
                  "mesh.cells: the pipeline's reflection names the mesh function's one buffer (%lu bindings of the mesh function, %lu of an "
                  "object function)", (unsigned long)reflection.meshBindings.count, (unsigned long)reflection.objectBindings.count);
        for (int indirect = 0; state && indirect < 2; indirect++) {
            const char *what = indirect ? "mesh.indirect" : "mesh.cells";
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 1)];

            NEED(e, "%s: a render encoder", what);
            [e setRenderPipelineState:state];
            [e setMeshBytes:&mesh_params length:sizeof(mesh_params) atIndex:0];
            if (indirect)
                [e drawMeshThreadgroupsWithIndirectBuffer:grid_buffer indirectBufferOffset:4 threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
                                threadsPerMeshThreadgroup:MTLSizeMake(4, 1, 1)];
            else
                [e drawMeshThreadgroups:MTLSizeMake(4, 4, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(4, 1, 1)];
            [e endEncoding];
            if (!amt_commit_wait(cb, what))
                continue;
            NSData *got = amt_read(t, target, 0, 0, 4, what);
            if (!got)
                continue;
            const uint8_t *first = NULL;
            const size_t wrong = m3_mesh_wrong(got, 51, ^bool(uint32_t cx, uint32_t cy) { return !(cx == 3 && cy == 3); }, &first);
            CHECK(!wrong, "%s: sixteen mesh threadgroups%s, fifteen of which give a quad: every cell has its column in the red (a vertex's), its "
                  "row in the green (a primitive's) and the buffer's number in the blue, the last cell nothing (%zu of 4096 pixels are wrong%s)",
                  what, indirect ? " whose grid is read from a buffer" : "", wrong, first ? "" : "");
            if (first)
                amt_note("%s: the first wrong pixel is %u %u %u %u", what, first[0], first[1], first[2], first[3]);
            amt_record(indirect ? "metal3.mesh.indirect" : "metal3.mesh.cells", 'B', 0, got.bytes, got.length);
        }
    }
    if (amt_want("metal3.mesh.object")) {
        MTLRenderPipelineReflection *reflection = nil;
        id<MTLRenderPipelineState> state = m3_mesh_state(t, lib, @"object_rows", @"mesh_rows", "mesh.object", &reflection);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 1)];

        NEED(e, "mesh.object: a render encoder");
        if (state) {
            CHECK(reflection && reflection.objectBindings.count >= 1, "mesh.object: the pipeline's reflection names the object function's buffer");
            [e setRenderPipelineState:state];
            [e setObjectBytes:&object_params length:sizeof(object_params) atIndex:1];
            [e drawMeshThreadgroups:MTLSizeMake(4, 1, 1) threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1) threadsPerMeshThreadgroup:MTLSizeMake(4, 1, 1)];
        }
        [e endEncoding];
        if (amt_commit_wait(cb, "mesh.object") && state) {
            NSData *got = amt_read(t, target, 0, 0, 4, "mesh.object");
            const uint8_t *first = NULL;
            const size_t wrong = got ? m3_mesh_wrong(got, 102, ^bool(uint32_t cx, uint32_t cy) { return cx <= cy; }, &first) : 1;

            CHECK(got && !wrong, "mesh.object: four object threadgroups, the n-th asking for n + 1 mesh threadgroups and handing them its row and "
                  "a number from its buffer: row n has its first n + 1 cells, each with the payload's row and number (%zu of 4096 pixels are wrong)",
                  wrong);
            if (first)
                amt_note("mesh.object: the first wrong pixel is %u %u %u %u", first[0], first[1], first[2], first[3]);
            if (got)
                amt_record("metal3.mesh.object", 'B', 0, got.bytes, got.length);
        }
    }
    return true;
}

/* --- what a fragment function may ask ---------------------------------------------------------------------------- */

static NSString *const k_frag_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 pos [[position]]; float2 uv; };\n"
     /* four triangles, one to a quarter of the target (each the quarter's lower left half) */
     "vertex V vs_quarters(uint vid [[vertex_id]])\n"
     "{\n"
     "    uint tri = vid / 3, c = vid % 3;\n"
     "    float2 o = float2((tri & 1) ? 0.0 : -1.0, (tri & 2) ? 0.0 : -1.0);\n"
     "    float2 p = o + float2(c == 1 ? 1.0 : 0.0, c == 2 ? 1.0 : 0.0);\n"
     "    V v; v.pos = float4(p, 0.0, 1.0); v.uv = p; return v;\n"
     "}\n"
     "fragment float4 fs_primitive(V in [[stage_in]], uint prim [[primitive_id]]) { return float4(float(prim + 1) * 60.0 / 255.0, 0.0, 0.0, 1.0); }\n"
     "vertex V vs_whole(uint vid [[vertex_id]])\n"
     "{\n"
     "    V v; v.pos = float4((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0, 0.0, 1.0);\n"
     "    v.uv = float2((vid & 1) ? 1.0 : 0.0, (vid & 2) ? 0.0 : 1.0); return v;\n"
     "}\n"
     "fragment float4 fs_lod(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]])\n"
     "{\n"
     "    return float4(t.calculate_unclamped_lod(s, in.uv), t.calculate_clamped_lod(s, in.uv), 0.0, 1.0);\n"
     "}\n";

static bool m3_primitive_id(struct amt *t)
{
    id<MTLLibrary> lib = amt_library(t, k_frag_source, "primitive_id");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> state = amt_pipeline(t, lib, @"vs_quarters", @"fs_primitive", MTLPixelFormatRGBA8Unorm, nil, "primitive_id");
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageRenderTarget);
    if (!state || !target)
        return false;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 1)];
    NEED(e, "primitive_id: a render encoder");
    [e setRenderPipelineState:state];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:12];
    [e endEncoding];
    if (!amt_commit_wait(cb, "primitive_id"))
        return false;
    NSData *got = amt_read(t, target, 0, 0, 4, "primitive_id");
    if (!got)
        return false;
    /* a pixel well inside each triangle: triangle 0 is the lower left quarter (y up), so the picture's rows 8 to 15 */
    const uint8_t *p = got.bytes;
    const uint8_t at[4] = { p[4 * (13 * 16 + 2)], p[4 * (13 * 16 + 10)], p[4 * (5 * 16 + 2)], p[4 * (5 * 16 + 10)] };
    CHECK(at[0] == 60 && at[1] == 120 && at[2] == 180 && at[3] == 240,
          "primitive_id: each of four triangles is drawn with its own number (%u %u %u %u, expected 60 120 180 240)", at[0], at[1], at[2], at[3]);
    amt_record("metal3.primitive_id", 'B', 0, got.bytes, got.length);
    return true;
}

static bool m3_query_lod(struct amt *t)
{
    if (![t->dev supportsQueryTextureLOD]) {
        amt_skip("metal3.query_lod: the device says it has no texture LOD queries");
        return true;
    }
    id<MTLLibrary> lib = amt_library(t, k_frag_source, "query_lod");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> state = amt_pipeline(t, lib, @"vs_whole", @"fs_lod", MTLPixelFormatRGBA32Float, nil, "query_lod");
    id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA32Float, 16, 16, MTLTextureUsageRenderTarget);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:YES];
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.mipFilter = MTLSamplerMipFilterLinear;
    sd.lodMaxClamp = 1.5f;
    id<MTLSamplerState> sampler = [t->dev newSamplerStateWithDescriptor:sd];
    if (!state || !target)
        return false;
    NEED(tex && sampler, "query_lod: a texture of seven levels and a sampler that stops at level 1.5");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 1)];
    NEED(e, "query_lod: a render encoder");
    [e setRenderPipelineState:state];
    [e setFragmentTexture:tex atIndex:0];
    [e setFragmentSamplerState:sampler atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
    if (!amt_commit_wait(cb, "query_lod"))
        return false;
    NSData *got = amt_read(t, target, 0, 0, 16, "query_lod");
    if (!got)
        return false;
    /* 64 texels over 16 pixels: level 2 */
    const float *f = (const float *)got.bytes + 4 * (8 * 16 + 8);
    CHECK(fabsf(f[0] - 2.0f) <= 0.05f && fabsf(f[1] - 1.5f) <= 0.05f,
          "query_lod: a texture of 64 texels over 16 pixels would be read at level 2, and at 1.5 with the sampler's clamp (%.3f and %.3f)",
          f[0], f[1]);
    amt_record("metal3.query_lod", 'F', 0.05, got.bytes, got.length);
    return true;
}

/* --- ray tracing ------------------------------------------------------------------------------------------------- */

/*
 * Two triangles that together cover the square from -1 to 1: number 0 its lower left half at z = 1, number 1 its
 * upper right half at z = 2. Sixty-four rays go up the z axis from an 8 x 8 grid of places in the square, none of
 * them on the line between the two; the rays of the last column end at 1.5, so those over triangle 1 hit nothing.
 * For each ray the function writes what it hit: whether, how far, which triangle, where in it.
 */
static NSString *const k_ray_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "using namespace raytracing;\n"
     "struct RayParams { float shift; uint mask; uint commit; };\n"
     "static ray grid_ray(uint tid, float shift)\n"
     "{\n"
     "    ray r; uint i = tid & 7, j = tid >> 3;\n"
     "    r.origin = float3(-0.9 + 0.25 * float(i) + shift, -0.8 + 0.25 * float(j), 0.0);\n"
     "    r.direction = float3(0.0, 0.0, 1.0);\n"
     "    r.min_distance = 0.0;\n"
     "    r.max_distance = i == 7 ? 1.5 : 10.0;\n"
     "    return r;\n"
     "}\n"
     "kernel void k_prim(device float4 *out [[buffer(0)]], primitive_acceleration_structure as [[buffer(1)]], constant RayParams &p [[buffer(2)]],\n"
     "                   uint tid [[thread_position_in_grid]])\n"
     "{\n"
     "    intersector<triangle_data> isect;\n"
     "    intersection_result<triangle_data> res = isect.intersect(grid_ray(tid, p.shift), as);\n"
     "    bool hit = res.type == intersection_type::triangle;\n"
     "    out[2 * tid] = hit ? float4(1.0, res.distance, float(res.primitive_id), float(res.geometry_id)) : float4(0.0, -1.0, -1.0, -1.0);\n"
     "    out[2 * tid + 1] = hit ? float4(res.triangle_barycentric_coord, 0.0, 0.0) : float4(-1.0);\n"
     "}\n"
     "kernel void k_query(device float4 *out [[buffer(0)]], primitive_acceleration_structure as [[buffer(1)]], constant RayParams &p [[buffer(2)]],\n"
     "                    uint tid [[thread_position_in_grid]])\n"
     "{\n"
     "    intersection_query<triangle_data> q(grid_ray(tid, p.shift), as);\n"
     /* (a triangle that is not opaque is a candidate the function has to take; an opaque one is taken without asking) */
     "    while (q.next()) { if (p.commit != 0 && q.get_candidate_intersection_type() == intersection_type::triangle) q.commit_triangle_intersection(); }\n"
     "    bool hit = q.get_committed_intersection_type() == intersection_type::triangle;\n"
     "    out[2 * tid] = hit ? float4(1.0, q.get_committed_distance(), float(q.get_committed_primitive_id()), float(q.get_committed_geometry_id()))\n"
     "                       : float4(0.0, -1.0, -1.0, -1.0);\n"
     "    out[2 * tid + 1] = hit ? float4(q.get_committed_triangle_barycentric_coord(), 0.0, 0.0) : float4(-1.0);\n"
     "}\n"
     "kernel void k_inst(device float4 *out [[buffer(0)]], instance_acceleration_structure as [[buffer(1)]], constant RayParams &p [[buffer(2)]],\n"
     "                   uint tid [[thread_position_in_grid]])\n"
     "{\n"
     "    intersector<triangle_data, instancing> isect;\n"
     "    intersection_result<triangle_data, instancing> res = isect.intersect(grid_ray(tid, p.shift), as, p.mask);\n"
     "    bool hit = res.type == intersection_type::triangle;\n"
     "    out[2 * tid] = hit ? float4(1.0, res.distance, float(res.primitive_id), float(res.geometry_id)) : float4(0.0, -1.0, -1.0, -1.0);\n"
     "    out[2 * tid + 1] = hit ? float4(res.triangle_barycentric_coord, float(res.instance_id), float(res.user_instance_id)) : float4(-1.0);\n"
     "}\n"
     "struct RV { float4 pos [[position]]; float2 p; };\n"
     "vertex RV rv(uint vid [[vertex_id]])\n"
     "{\n"
     "    RV v; v.p = float2((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0); v.pos = float4(v.p, 0.0, 1.0); return v;\n"
     "}\n"
     "fragment float4 rf(RV in [[stage_in]], primitive_acceleration_structure as [[buffer(0)]])\n"
     "{\n"
     "    ray r; r.origin = float3(in.p.x * 0.8 + 0.05, in.p.y * 0.8, 0.0); r.direction = float3(0.0, 0.0, 1.0);\n"
     "    r.min_distance = 0.0; r.max_distance = 10.0;\n"
     "    intersector<triangle_data> isect;\n"
     "    intersection_result<triangle_data> res = isect.intersect(r, as);\n"
     "    if (res.type != intersection_type::triangle) return float4(0.0, 0.0, 1.0, 1.0);\n"
     "    return res.primitive_id == 0 ? float4(1.0, 0.0, 0.0, 1.0) : float4(0.0, 1.0, 0.0, 1.0);\n"
     "}\n";

struct m3_ray_params { float shift; uint32_t mask; uint32_t commit; };
struct m3_ray {
    id<MTLLibrary> lib;
    id<MTLBuffer> vertices, out;
    id<MTLAccelerationStructure> primitive;
    MTLPrimitiveAccelerationStructureDescriptor *descriptor;
};

/* A structure of `d`, built; nil and a failed check if there is none. */
static id<MTLAccelerationStructure> m3_ray_build(struct amt *t, MTLAccelerationStructureDescriptor *d, const char *what)
{
    const MTLAccelerationStructureSizes sizes = [t->dev accelerationStructureSizesWithDescriptor:d];
    id<MTLAccelerationStructure> as = sizes.accelerationStructureSize ? [t->dev newAccelerationStructureWithSize:sizes.accelerationStructureSize] : nil;
    id<MTLBuffer> scratch = sizes.buildScratchBufferSize ? [t->dev newBufferWithLength:sizes.buildScratchBufferSize options:MTLResourceStorageModePrivate] : nil;

    CHECK(as != nil && scratch != nil, "%s: the device says how large the structure and its scratch memory are (%lu and %lu bytes), and makes them",
          what, (unsigned long)sizes.accelerationStructureSize, (unsigned long)sizes.buildScratchBufferSize);
    if (!as || !scratch)
        return nil;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
    CHECK(e != nil, "%s: an acceleration structure encoder", what);
    if (!e)
        return nil;
    [e buildAccelerationStructure:as descriptor:d scratchBuffer:scratch scratchBufferOffset:0];
    [e endEncoding];
    return amt_commit_wait(cb, what) ? as : nil;
}

/* What ray `i` of the grid must have written: the distance of the triangle over its place, if its reach gets there. */
static void m3_ray_expect(unsigned int i, float z0, float z1, float want[8])
{
    const float x = -0.9f + 0.25f * (i & 7), y = -0.8f + 0.25f * (i >> 3), reach = (i & 7) == 7 ? 1.5f : 10.0f;
    const int tri = x + y < 0 ? 0 : 1;
    const float z = tri ? z1 : z0;
    /* (triangle 0: corners (-1,-1), (1,-1), (-1,1); triangle 1: (1,1), (-1,1), (1,-1). The two numbers are the
     * weights of a triangle's second and third corner.) */
    const float u = tri ? (1 - x) / 2 : (x + 1) / 2, v = tri ? (1 - y) / 2 : (y + 1) / 2;

    if (z > reach) {
        want[0] = 0; want[1] = want[2] = want[3] = -1; want[4] = want[5] = want[6] = want[7] = -1;
        return;
    }
    want[0] = 1; want[1] = z; want[2] = (float)tri; want[3] = 0;
    want[4] = u; want[5] = v; want[6] = 0; want[7] = 0;
}

/* Sends the 64 rays with a kernel and counts the rays whose eight numbers are not `expect`'s. */
static size_t m3_ray_run(struct amt *t, struct m3_ray *s, NSString *kernel, id<MTLAccelerationStructure> as, struct m3_ray_params params,
                         const char *what, void (^expect)(unsigned int i, float want[8]), const char *record)
{
    id<MTLComputePipelineState> state = amt_compute_pipeline(t, s->lib, kernel, what);
    size_t wrong = 0;

    if (!state)
        return 64;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
    memset(s->out.contents, 0, 64 * 32);
    [e setComputePipelineState:state];
    [e setBuffer:s->out offset:0 atIndex:0];
    [e setAccelerationStructure:as atBufferIndex:1];
    [e setBytes:&params length:sizeof(params) atIndex:2];
    [e dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
    [e endEncoding];
    if (!amt_commit_wait(cb, what))
        return 64;
    const float *f = s->out.contents;
    int first = -1;
    for (unsigned int i = 0; i < 64; i++) {
        float want[8];
        bool ok = true;

        expect(i, want);
        for (int k = 0; k < 8; k++)
            ok = ok && fabsf(f[8 * i + k] - want[k]) <= 1e-4f;
        if (!ok && first < 0)
            first = (int)i;
        wrong += !ok;
    }
    if (first >= 0) {
        float want[8];

        expect((unsigned int)first, want);
        amt_note("%s: ray %d wrote %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f, expected %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f", what, first,
                 f[8 * first], f[8 * first + 1], f[8 * first + 2], f[8 * first + 3], f[8 * first + 4], f[8 * first + 5], f[8 * first + 6],
                 f[8 * first + 7], want[0], want[1], want[2], want[3], want[4], want[5], want[6], want[7]);
    }
    if (record)
        amt_record(record, 'F', 1e-4, f, 64 * 32);
    return wrong;
}

static bool m3_ray(struct amt *t)
{
    /* (triangle 0 at z = 1, triangle 1 at z = 2) */
    static const float vertices[6][3] = { { -1, -1, 1 }, { 1, -1, 1 }, { -1, 1, 1 }, { 1, 1, 2 }, { -1, 1, 2 }, { 1, -1, 2 } };
    struct m3_ray s;

    if (![t->dev supportsRaytracing]) {
        amt_skip("metal3.ray: the device says it has no ray tracing");
        return true;
    }
    s.lib = amt_library(t, k_ray_source, "ray");
    if (!s.lib)
        return false;
    s.vertices = [t->dev newBufferWithBytes:vertices length:sizeof(vertices) options:MTLResourceStorageModeShared];
    s.out = [t->dev newBufferWithLength:64 * 32 options:MTLResourceStorageModeShared];
    NEED(s.vertices && s.out, "ray: buffers of vertices and of results");
    MTLAccelerationStructureTriangleGeometryDescriptor *g = [MTLAccelerationStructureTriangleGeometryDescriptor descriptor];
    g.vertexBuffer = s.vertices;
    g.vertexStride = 12;
    g.triangleCount = 2;
    g.opaque = YES;
    s.descriptor = [MTLPrimitiveAccelerationStructureDescriptor descriptor];
    s.descriptor.geometryDescriptors = @[ g ];
    s.descriptor.usage = MTLAccelerationStructureUsageRefit;
    s.primitive = m3_ray_build(t, s.descriptor, "ray.primitive");
    if (!s.primitive)
        return false;
    void (^plain)(unsigned int, float [8]) = ^(unsigned int i, float want[8]) { m3_ray_expect(i, 1, 2, want); };

    if (amt_want("metal3.ray.primitive")) {
        const size_t wrong = m3_ray_run(t, &s, @"k_prim", s.primitive, (struct m3_ray_params){ 0, 0xff, 0 }, "ray.primitive", plain, "metal3.ray.primitive");

        CHECK(!wrong, "ray.primitive: a kernel's intersector finds for each of 64 rays the triangle over it, how far it is and where in it the ray "
              "meets it, and nothing for a ray that ends before it (%zu rays are wrong)", wrong);
    }
    if (amt_want("metal3.ray.query")) {
        size_t wrong = m3_ray_run(t, &s, @"k_query", s.primitive, (struct m3_ray_params){ 0, 0xff, 0 }, "ray.query", plain, "metal3.ray.query");

        CHECK(!wrong, "ray.query: an intersection query finds the same in opaque triangles, which it takes without being told to "
              "(%zu rays are wrong)", wrong);
        /* the same triangles, not opaque: candidates that the function takes, or leaves */
        g.opaque = NO;
        id<MTLAccelerationStructure> clear = m3_ray_build(t, s.descriptor, "ray.query (triangles that are not opaque)");
        g.opaque = YES;
        if (clear) {
            wrong = m3_ray_run(t, &s, @"k_query", clear, (struct m3_ray_params){ 0, 0xff, 1 }, "ray.query (candidates taken)", plain,
                               "metal3.ray.query.taken");
            CHECK(!wrong, "ray.query: in triangles that are not opaque it finds the same when the function takes each candidate (%zu rays are wrong)",
                  wrong);
            wrong = m3_ray_run(t, &s, @"k_query", clear, (struct m3_ray_params){ 0, 0xff, 0 }, "ray.query (candidates left)",
                               ^(unsigned int i, float want[8]) {
                want[0] = 0; want[1] = want[2] = want[3] = -1; want[4] = want[5] = want[6] = want[7] = -1;
            }, "metal3.ray.query.left");
            CHECK(!wrong, "ray.query: and nothing when the function takes none (%zu rays are wrong)", wrong);
            wrong = m3_ray_run(t, &s, @"k_prim", clear, (struct m3_ray_params){ 0, 0xff, 0 }, "ray.query (an intersector)", plain,
                               "metal3.ray.query.intersector");
            CHECK(!wrong, "ray.query: an intersector, which has no function to ask, takes them (%zu rays are wrong)", wrong);
        }
    }
    if (amt_want("metal3.ray.instances")) {
        /* two instances of the structure: number 0 where it is (mask 1, user ID 100), number 1 four to the right
         * and one further away (mask 2, user ID 200) */
        MTLAccelerationStructureUserIDInstanceDescriptor instances[2];
        memset(instances, 0, sizeof(instances));
        for (int i = 0; i < 2; i++) {
            instances[i].transformationMatrix.columns[0] = (MTLPackedFloat3){ .elements = { 1, 0, 0 } };
            instances[i].transformationMatrix.columns[1] = (MTLPackedFloat3){ .elements = { 0, 1, 0 } };
            instances[i].transformationMatrix.columns[2] = (MTLPackedFloat3){ .elements = { 0, 0, 1 } };
            instances[i].transformationMatrix.columns[3] = (MTLPackedFloat3){ .elements = { i ? 4.0f : 0.0f, 0, i ? 1.0f : 0.0f } };
            instances[i].mask = i ? 2 : 1;
            instances[i].userID = i ? 200 : 100;
            instances[i].accelerationStructureIndex = 0;
        }
        id<MTLBuffer> ib = [t->dev newBufferWithBytes:instances length:sizeof(instances) options:MTLResourceStorageModeShared];
        MTLInstanceAccelerationStructureDescriptor *id_ = [MTLInstanceAccelerationStructureDescriptor descriptor];
        id_.instanceDescriptorBuffer = ib;
        id_.instanceDescriptorType = MTLAccelerationStructureInstanceDescriptorTypeUserID;
        id_.instanceDescriptorStride = sizeof(instances[0]);
        id_.instanceCount = 2;
        id_.instancedAccelerationStructures = @[ s.primitive ];
        id<MTLAccelerationStructure> top = ib ? m3_ray_build(t, id_, "ray.instances") : nil;
        static const struct { float shift; uint32_t mask; int instance; const char *what; } cases[] = {
            { 0, 0xff, 0, "rays over the first instance" }, { 4, 0xff, 1, "rays over the second instance, which is moved" },
            { 0, 2, -1, "rays over the first instance that take only the second's mask" }, { 4, 2, 1, "rays over the second instance with its mask" },
        };
        for (unsigned int c = 0; top && c < sizeof(cases) / sizeof(cases[0]); c++) {
            const int instance = cases[c].instance;
            char what[96], record[64];

            snprintf(what, sizeof(what), "ray.instances (%s)", cases[c].what);
            snprintf(record, sizeof(record), "metal3.ray.instances.%u", c);
            const size_t wrong = m3_ray_run(t, &s, @"k_inst", top, (struct m3_ray_params){ cases[c].shift, cases[c].mask, 0 }, what,
                                            ^(unsigned int i, float want[8]) {
                /* (the second instance is one further away: its triangles are at 2 and 3) */
                m3_ray_expect(i, instance == 1 ? 2 : 1, instance == 1 ? 3 : 2, want);
                if (instance < 0) {
                    want[0] = 0; want[1] = want[2] = want[3] = -1; want[4] = want[5] = want[6] = want[7] = -1;
                } else if (want[0] == 1) {
                    want[6] = (float)instance;
                    want[7] = instance ? 200 : 100;
                }
            }, record);
            CHECK(!wrong, "%s: each hit names its instance by number and by user ID, at the place the instance's matrix puts it; a ray whose mask "
                  "an instance has not passes through it (%zu rays are wrong)", what, wrong);
        }
    }
    if (amt_want("metal3.ray.fragment")) {
        if (![t->dev supportsRaytracingFromRender]) {
            amt_skip("metal3.ray.fragment: the device says it has no ray tracing in render pipelines");
        } else {
            id<MTLRenderPipelineState> state = amt_pipeline(t, s.lib, @"rv", @"rf", MTLPixelFormatRGBA8Unorm, nil, "ray.fragment");
            id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageRenderTarget);
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            id<MTLRenderCommandEncoder> e = state && target ? [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 1)] : nil;

            if (e) {
                [e setRenderPipelineState:state];
                [e setFragmentAccelerationStructure:s.primitive atBufferIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                [e endEncoding];
                if (amt_commit_wait(cb, "ray.fragment")) {
                    NSData *got = amt_read(t, target, 0, 0, 4, "ray.fragment");
                    const uint8_t *p = got.bytes;
                    size_t wrong = 0;

                    for (int y = 0; got && y < 16; y++)
                        for (int x = 0; x < 16; x++) {
                            const float px = (-0.9375f + 0.125f * x) * 0.8f + 0.05f, py = (0.9375f - 0.125f * y) * 0.8f;
                            const uint8_t want[4] = { px + py < 0 ? 255 : 0, px + py < 0 ? 0 : 255, 0, 255 };

                            wrong += memcmp(p + 4 * (y * 16 + x), want, 4) != 0;
                        }
                    CHECK(got && !wrong, "ray.fragment: a fragment function sends a ray for its pixel and colours it by the triangle the ray hits "
                          "(%zu of 256 pixels are wrong)", wrong);
                    if (got)
                        amt_record("metal3.ray.fragment", 'B', 0, got.bytes, got.length);
                }
            }
        }
    }
    if (amt_want("metal3.ray.refit")) {
        /* triangle 0 moved from z = 1 to z = 3 in the buffer, and the structure refitted in place */
        float (*v)[3] = s.vertices.contents;
        const MTLAccelerationStructureSizes sizes = [t->dev accelerationStructureSizesWithDescriptor:s.descriptor];
        id<MTLBuffer> scratch = [t->dev newBufferWithLength:MAX(sizes.refitScratchBufferSize, 64u) options:MTLResourceStorageModePrivate];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];

        v[0][2] = v[1][2] = v[2][2] = 3;
        [s.vertices didModifyRange:NSMakeRange(0, sizeof(vertices))];
        [e refitAccelerationStructure:s.primitive descriptor:s.descriptor destination:nil scratchBuffer:scratch scratchBufferOffset:0];
        [e endEncoding];
        if (amt_commit_wait(cb, "ray.refit")) {
            const size_t wrong = m3_ray_run(t, &s, @"k_prim", s.primitive, (struct m3_ray_params){ 0, 0xff, 0 }, "ray.refit",
                                            ^(unsigned int i, float want[8]) { m3_ray_expect(i, 3, 2, want); }, "metal3.ray.refit");

            CHECK(!wrong, "ray.refit: after a refit the rays find the first triangle where its vertices now are (%zu rays are wrong)", wrong);
        }
    }
    if (amt_want("metal3.ray.compact")) {
        /* how large a compacted copy would be, the copy, and rays into the copy (the structure is as ray.refit left
         * it if that ran: triangle 0 at 3; else at 1) */
        id<MTLBuffer> size = [t->dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLAccelerationStructureCommandEncoder> e = [cb accelerationStructureCommandEncoder];
        const float z0 = ((const float (*)[3])s.vertices.contents)[0][2];

        memset(size.contents, 0, 16);
        [e writeCompactedAccelerationStructureSize:s.primitive toBuffer:size offset:4];
        [e endEncoding];
        if (amt_commit_wait(cb, "ray.compact")) {
            const uint32_t bytes = ((const uint32_t *)size.contents)[1];

            CHECK(bytes > 0 && bytes <= s.primitive.size, "ray.compact: the device says how large a compacted copy would be: more than nothing and "
                  "no more than the structure (%u of %lu bytes)", bytes, (unsigned long)s.primitive.size);
            id<MTLAccelerationStructure> small = bytes ? [t->dev newAccelerationStructureWithSize:bytes] : nil;
            if (small) {
                cb = [t->queue commandBuffer];
                e = [cb accelerationStructureCommandEncoder];
                [e copyAndCompactAccelerationStructure:s.primitive toAccelerationStructure:small];
                [e endEncoding];
                if (amt_commit_wait(cb, "ray.compact")) {
                    const size_t wrong = m3_ray_run(t, &s, @"k_prim", small, (struct m3_ray_params){ 0, 0xff, 0 }, "ray.compact",
                                                    ^(unsigned int i, float want[8]) { m3_ray_expect(i, z0, 2, want); }, "metal3.ray.compact");

                    CHECK(!wrong, "ray.compact: rays into the compacted copy find what they find in the structure (%zu rays are wrong)", wrong);
                }
            }
        }
    }
    return true;
}

/* --- function tables --------------------------------------------------------------------------------------------- */

static NSString *const k_functions_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "[[visible]] float op_add(float a, float b) { return a + b; }\n"
     "[[visible]] float op_mul(float a, float b) { return a * b; }\n"
     "[[visible]] float op_sub(float a, float b) { return a - b; }\n"
     "kernel void k_table(device float *out [[buffer(0)]], visible_function_table<float(float, float)> table [[buffer(1)]],\n"
     "                    uint tid [[thread_position_in_grid]])\n"
     "{\n"
     "    out[tid] = table[tid % 3](float(tid), 3.0);\n"
     "}\n"
     "struct V { float4 pos [[position]]; };\n"
     "vertex V fv(uint vid [[vertex_id]]) { V v; v.pos = float4((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0, 0.0, 1.0); return v; }\n"
     /* (the left half of the target through the table's first entry, the right half through its second) */
     "fragment float4 ff(V in [[stage_in]], visible_function_table<float(float, float)> table [[buffer(2)]])\n"
     "{\n"
     "    uint which = in.pos.x < 8.0 ? 0 : 1;\n"
     "    return float4(table[which](0.25, 0.5), 0.0, 0.0, 1.0);\n"
     "}\n";

/*
 * A kernel that calls through a table of three functions, entry tid % 3 with (tid, 3): the table is filled with
 * the pipeline's linked functions in one order, then in another, and each time every thread's result is that of
 * the function its entry names. And a fragment function that does the same in a render pipeline.
 */
static bool m3_functions(struct amt *t)
{
    static NSString *const names[3] = { @"op_add", @"op_mul", @"op_sub" };
    id<MTLFunction> ops[3];

    if (![t->dev supportsFunctionPointers]) {
        amt_skip("metal3.functions: the device says it has no function pointers");
        return true;
    }
    id<MTLLibrary> lib = amt_library(t, k_functions_source, "functions");
    if (!lib)
        return false;
    for (int i = 0; i < 3; i++)
        NEED((ops[i] = [lib newFunctionWithName:names[i]]) != nil, "functions: the library has the visible function %s", names[i].UTF8String);
    if (amt_want("metal3.functions.compute")) {
        MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];
        MTLLinkedFunctions *linked = [MTLLinkedFunctions new];
        NSError *error = nil;

        linked.functions = @[ ops[0], ops[1], ops[2] ];
        d.computeFunction = [lib newFunctionWithName:@"k_table"];
        d.linkedFunctions = linked;
        id<MTLComputePipelineState> state = [t->dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:NULL error:&error];
        CHECK(state != nil, "functions.compute: a compute pipeline state of a kernel that reads a function table, with three functions linked%s%s",
              error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
        MTLVisibleFunctionTableDescriptor *td = [MTLVisibleFunctionTableDescriptor new];
        td.functionCount = 3;
        id<MTLVisibleFunctionTable> table = state ? [state newVisibleFunctionTableWithDescriptor:td] : nil;
        id<MTLBuffer> out = [t->dev newBufferWithLength:64 * sizeof(float) options:MTLResourceStorageModeShared];
        if (state)
            CHECK(table != nil && out != nil, "functions.compute: a function table of three entries from the pipeline state");
        /* the entries in two orders: 0 add, 1 mul, 2 sub; then 0 sub, 1 add, 2 mul */
        static const int orders[2][3] = { { 0, 1, 2 }, { 2, 0, 1 } };
        for (int o = 0; state && table && out && o < 2; o++) {
            for (int e = 0; e < 3; e++) {
                id<MTLFunctionHandle> handle = [state functionHandleWithFunction:ops[orders[o][e]]];

                CHECK(handle != nil, "functions.compute: a handle of %s from the pipeline state", names[orders[o][e]].UTF8String);
                [table setFunction:handle atIndex:e];
            }
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            id<MTLComputeCommandEncoder> e = [cb computeCommandEncoder];
            [e setComputePipelineState:state];
            [e setBuffer:out offset:0 atIndex:0];
            [e setVisibleFunctionTable:table atBufferIndex:1];
            [e dispatchThreads:MTLSizeMake(64, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [e endEncoding];
            if (!amt_commit_wait(cb, "functions.compute"))
                break;
            const float *f = out.contents;
            size_t wrong = 0;
            for (int i = 0; i < 64; i++) {
                const int op = orders[o][i % 3];
                const float want = op == 0 ? i + 3.0f : op == 1 ? i * 3.0f : i - 3.0f;

                wrong += f[i] != want;
            }
            CHECK(!wrong, "functions.compute: every thread's result is that of the function its entry of the table names, with the entries %s "
                  "(%zu of 64 are wrong; the first four are %.1f %.1f %.1f %.1f)", o ? "set anew in another order" : "as first set", wrong,
                  f[0], f[1], f[2], f[3]);
            char record[64];
            snprintf(record, sizeof(record), "metal3.functions.compute.%d", o);
            amt_record(record, 'B', 0, f, 64 * sizeof(float));
        }
    }
    if (amt_want("metal3.functions.render")) {
        if (![t->dev supportsFunctionPointersFromRender]) {
            amt_skip("metal3.functions.render: the device says it has no function pointers in render pipelines");
            return true;
        }
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        MTLLinkedFunctions *linked = [MTLLinkedFunctions new];
        NSError *error = nil;

        linked.functions = @[ ops[0], ops[1], ops[2] ];
        d.vertexFunction = [lib newFunctionWithName:@"fv"];
        d.fragmentFunction = [lib newFunctionWithName:@"ff"];
        d.fragmentLinkedFunctions = linked;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> state = [t->dev newRenderPipelineStateWithDescriptor:d error:&error];
        CHECK(state != nil, "functions.render: a render pipeline state whose fragment function reads a function table%s%s", error ? ": " : "",
              error ? error.localizedDescription.UTF8String : "");
        MTLVisibleFunctionTableDescriptor *td = [MTLVisibleFunctionTableDescriptor new];
        td.functionCount = 2;
        id<MTLVisibleFunctionTable> table = state ? [state newVisibleFunctionTableWithDescriptor:td stage:MTLRenderStageFragment] : nil;
        id<MTLTexture> target = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageRenderTarget);
        if (state && table && target) {
            /* entry 0: add (0.25 + 0.5 = 0.75), entry 1: mul (0.125) */
            [table setFunction:[state functionHandleWithFunction:ops[0] stage:MTLRenderStageFragment] atIndex:0];
            [table setFunction:[state functionHandleWithFunction:ops[1] stage:MTLRenderStageFragment] atIndex:1];
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 1)];
            [e setRenderPipelineState:state];
            [e setFragmentVisibleFunctionTable:table atBufferIndex:2];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            [e endEncoding];
            if (amt_commit_wait(cb, "functions.render")) {
                NSData *got = amt_read(t, target, 0, 0, 4, "functions.render");
                const uint8_t *p = got.bytes;

                if (got) {
                    CHECK(abs(p[4 * (8 * 16 + 3)] - 191) <= 1 && abs(p[4 * (8 * 16 + 12)] - 32) <= 1,
                          "functions.render: the left half is drawn through the table's first entry (0.25 + 0.5) and the right half through "
                          "its second (0.25 * 0.5): %u and %u", p[4 * (8 * 16 + 3)], p[4 * (8 * 16 + 12)]);
                    amt_record("metal3.functions.render", 'U', 1, got.bytes, got.length);
                }
            }
        } else if (state) {
            CHECK(table != nil && target != nil, "functions.render: a function table for the fragment stage, and a target");
        }
    }
    return true;
}

/* --- fast resource loading --------------------------------------------------------------------------------------- */

/*
 * A file of 64 KiB whose byte at n is a function of n. An I/O command buffer loads a part of it into a shared
 * buffer, another into a private buffer, another into the program's own memory, and rows of it into a texture;
 * each is then what the file holds there.
 */
static uint8_t m3_file_byte(size_t n) { return (uint8_t)((n * 7 + (n >> 8) * 13) & 0xff); }

static bool m3_io(struct amt *t)
{
    enum { FILE_BYTES = 65536 };
    NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"arcxe-metal-io-%d.bin", getpid()]];
    NSMutableData *file = [NSMutableData dataWithLength:FILE_BYTES];
    NSError *error = nil;

    for (size_t i = 0; i < FILE_BYTES; i++)
        ((uint8_t *)file.mutableBytes)[i] = m3_file_byte(i);
    NEED([file writeToFile:path atomically:YES], "io: a file of 64 KiB in the temporary folder");
    id<MTLIOFileHandle> handle = [t->dev newIOFileHandleWithURL:[NSURL fileURLWithPath:path] error:&error];
    CHECK(handle != nil, "io: a file handle of the device%s%s", error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    error = nil;
    id<MTLIOCommandQueue> queue = [t->dev newIOCommandQueueWithDescriptor:[MTLIOCommandQueueDescriptor new] error:&error];
    CHECK(queue != nil, "io: an I/O command queue%s%s", error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    id<MTLBuffer> shared = [t->dev newBufferWithLength:8192 options:MTLResourceStorageModeShared];
    id<MTLBuffer> private = [t->dev newBufferWithLength:8192 options:MTLResourceStorageModePrivate];
    id<MTLBuffer> copy = [t->dev newBufferWithLength:8192 options:MTLResourceStorageModeShared];
    id<MTLTexture> tex = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, 16, 16, MTLTextureUsageShaderRead);
    uint8_t own[512];
    bool ok = false;

    memset(own, 0xee, sizeof(own));
    if (handle && queue && shared && private && copy && tex) {
        id<MTLIOCommandBuffer> cb = [queue commandBuffer];

        memset(shared.contents, 0xee, 8192);
        [cb loadBuffer:shared offset:16 size:4096 sourceHandle:handle sourceHandleOffset:100];
        [cb loadBuffer:private offset:256 size:2048 sourceHandle:handle sourceHandleOffset:30000];
        [cb loadBytes:own size:300 sourceHandle:handle sourceHandleOffset:777];
        /* (16 rows of 16 texels from rows of 80 bytes: the rows' other bytes are passed over) */
        [cb loadTexture:tex slice:0 level:0 size:MTLSizeMake(16, 16, 1) sourceBytesPerRow:80 sourceBytesPerImage:80 * 16
      destinationOrigin:MTLOriginMake(0, 0, 0) sourceHandle:handle sourceHandleOffset:8192];
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLIOStatusComplete, "io: the I/O command buffer completed (status %ld%s%s)", (long)cb.status, cb.error ? ": " : "",
              cb.error ? cb.error.localizedDescription.UTF8String : "");
        if (cb.status == MTLIOStatusComplete) {
            const uint8_t *s = shared.contents;
            size_t wrong = 0;

            for (size_t i = 0; i < 8192; i++)
                wrong += s[i] != (i >= 16 && i < 16 + 4096 ? m3_file_byte(100 + i - 16) : 0xee);
            CHECK(!wrong, "io: a shared buffer holds the file's bytes where they were loaded, and what it held elsewhere (%zu bytes are wrong)", wrong);
            wrong = 0;
            for (size_t i = 0; i < sizeof(own); i++)
                wrong += own[i] != (i < 300 ? m3_file_byte(777 + i) : 0xee);
            CHECK(!wrong, "io: the program's own memory holds the file's bytes (%zu bytes are wrong)", wrong);
            /* the private buffer, copied out by the card */
            id<MTLCommandBuffer> gpu = [t->queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [gpu blitCommandEncoder];
            [blit copyFromBuffer:private sourceOffset:0 toBuffer:copy destinationOffset:0 size:8192];
            [blit endEncoding];
            if (amt_commit_wait(gpu, "io")) {
                const uint8_t *c = copy.contents;

                wrong = 0;
                for (size_t i = 256; i < 256 + 2048; i++)
                    wrong += c[i] != m3_file_byte(30000 + i - 256);
                CHECK(!wrong, "io: a private buffer holds the file's bytes where they were loaded (%zu of 2048 bytes are wrong)", wrong);
            }
            NSData *got = amt_read(t, tex, 0, 0, 4, "io");
            if (got) {
                const uint8_t *p = got.bytes;

                wrong = 0;
                for (size_t y = 0; y < 16; y++)
                    for (size_t x = 0; x < 64; x++)
                        wrong += p[y * 64 + x] != m3_file_byte(8192 + y * 80 + x);
                CHECK(!wrong, "io: a texture holds the file's rows (%zu of 1024 bytes are wrong)", wrong);
                ok = !wrong;
            }
        }
    }
    [[NSFileManager defaultManager] removeItemAtPath:path error:NULL];
    /* a file that is not there */
    error = nil;
    id<MTLIOFileHandle> none = [t->dev newIOFileHandleWithURL:[NSURL fileURLWithPath:[path stringByAppendingString:@".not-there"]] error:&error];
    CHECK(none == nil && error != nil, "io: no file handle for a file that is not there, and an error instead");
    return ok;
}

/* --- binary archives --------------------------------------------------------------------------------------------- */

static NSString *const k_archive_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 pos [[position]]; };\n"
     "vertex V av(uint vid [[vertex_id]]) { V v; v.pos = float4((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0, 0.0, 1.0); return v; }\n"
     "fragment float4 af_red(V in [[stage_in]]) { return float4(1.0, 0.0, 0.0, 1.0); }\n"
     "fragment float4 af_green(V in [[stage_in]]) { return float4(0.0, 1.0, 0.0, 1.0); }\n"
     "kernel void ak(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) { out[tid] = tid * 3; }\n"
     "kernel void ak_other(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]]) { out[tid] = tid * 5; }\n";

/*
 * An archive that a render pipeline and a compute pipeline are added to. A pipeline state that is asked for with
 * the archive and "fail if it is not in the archive" is made if its functions were added, and refused if not; the
 * archive written to a file and read again answers the same.
 */
static bool m3_archive(struct amt *t)
{
    id<MTLLibrary> lib = amt_library(t, k_archive_source, "archive");
    NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"arcxe-metal-archive-%d.bin", getpid()]];
    NSURL *url = [NSURL fileURLWithPath:path];
    NSError *error = nil;

    if (!lib)
        return false;
    id<MTLBinaryArchive> archive = [t->dev newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&error];
    NEED(archive != nil, "archive: a new binary archive%s%s", error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    MTLRenderPipelineDescriptor *(^render)(NSString *) = ^(NSString *fs) {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];

        d.vertexFunction = [lib newFunctionWithName:@"av"];
        d.fragmentFunction = [lib newFunctionWithName:fs];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        return d;
    };
    MTLComputePipelineDescriptor *(^compute)(NSString *) = ^(NSString *k) {
        MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new];

        d.computeFunction = [lib newFunctionWithName:k];
        return d;
    };
    error = nil;
    CHECK([archive addRenderPipelineFunctionsWithDescriptor:render(@"af_red") error:&error], "archive: a render pipeline's functions are added%s%s",
          error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    error = nil;
    CHECK([archive addComputePipelineFunctionsWithDescriptor:compute(@"ak") error:&error], "archive: a compute pipeline's functions are added%s%s",
          error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    for (int pass = 0; pass < 2; pass++) {
        const char *which = pass ? "the archive read from its file" : "the archive";

        if (pass) {
            MTLBinaryArchiveDescriptor *ad = [MTLBinaryArchiveDescriptor new];

            error = nil;
            CHECK([archive serializeToURL:url error:&error] && [[NSFileManager defaultManager] fileExistsAtPath:path],
                  "archive: the archive is written to a file%s%s", error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
            ad.url = url;
            error = nil;
            archive = [t->dev newBinaryArchiveWithDescriptor:ad error:&error];
            CHECK(archive != nil, "archive: an archive from that file%s%s", error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
            if (!archive)
                break;
        }
        for (int other = 0; other < 2; other++) {
            MTLRenderPipelineDescriptor *rd = render(other ? @"af_green" : @"af_red");
            MTLComputePipelineDescriptor *cd = compute(other ? @"ak_other" : @"ak");

            rd.binaryArchives = @[ archive ];
            cd.binaryArchives = @[ archive ];
            error = nil;
            id<MTLRenderPipelineState> rs = [t->dev newRenderPipelineStateWithDescriptor:rd options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                              reflection:NULL error:&error];
            CHECK(other ? rs == nil && error != nil : rs != nil, "archive: a render pipeline state whose functions %s is %s when it must be in %s%s%s",
                  other ? "were not added" : "were added", other ? "refused with an error" : "made", which, !other && error ? ": " : "",
                  !other && error ? error.localizedDescription.UTF8String : "");
            error = nil;
            id<MTLComputePipelineState> cs = [t->dev newComputePipelineStateWithDescriptor:cd options:MTLPipelineOptionFailOnBinaryArchiveMiss
                                                                                reflection:NULL error:&error];
            CHECK(other ? cs == nil && error != nil : cs != nil, "archive: a compute pipeline state whose function %s is %s when it must be in %s%s%s",
                  other ? "was not added" : "was added", other ? "refused with an error" : "made", which, !other && error ? ": " : "",
                  !other && error ? error.localizedDescription.UTF8String : "");
        }
    }
    [[NSFileManager defaultManager] removeItemAtPath:path error:NULL];
    /* an archive from a file that is not there */
    MTLBinaryArchiveDescriptor *ad = [MTLBinaryArchiveDescriptor new];
    ad.url = [NSURL fileURLWithPath:[path stringByAppendingString:@".not-there"]];
    error = nil;
    id<MTLBinaryArchive> none = [t->dev newBinaryArchiveWithDescriptor:ad error:&error];
    CHECK(none == nil && error != nil, "archive: no archive from a file that is not there, and an error instead");
    return true;
}

/* Whether any test of a group is wanted: the filter names the group, or a test in it. */
static bool m3_group(const char *prefix)
{
    return !g_amt_filter || strstr(prefix, g_amt_filter) || strstr(g_amt_filter, prefix);
}

bool amt_part_metal3(struct amt *t)
{
    if (m3_group("metal3.tess")) m3_tessellation(t);
    if (m3_group("metal3.mesh")) m3_mesh(t);
    if (m3_group("metal3.ray")) m3_ray(t);
    if (m3_group("metal3.functions")) m3_functions(t);
    if (amt_want("metal3.io")) m3_io(t);
    if (amt_want("metal3.archive")) m3_archive(t);
    if (amt_want("metal3.primitive_id")) m3_primitive_id(t);
    if (amt_want("metal3.query_lod")) m3_query_lod(t);
    return true;
}
