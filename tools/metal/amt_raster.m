/* SPDX-License-Identifier: MIT */
/*
 * Part "raster" of tools/arcxe-metal (amt.h): what Metal does between the vertex shader and the picture. Depth and
 * stencil, blending, culling, viewports and scissors, several colour attachments, multisampling with its resolve, the
 * primitive types, depth bias and depth clipping, and the load and store actions of a render pass.
 *
 * Every test computes what the picture must be on the CPU, from the rules and not from what a device returned:
 *
 *   coverage   a pixel (or a sample) is drawn when its centre (its position) is inside the primitive; one that lies
 *              exactly on an edge belongs to the primitive whose top or left edge it is. The geometry is given in
 *              pixels and its edges lie on pixel boundaries (half a pixel from every centre), or the test says how far
 *              from the centres they pass, so the covered set is exact. A quad is two triangles; the pixels whose
 *              centres lie on the edge they share are drawn by one of the two and not by both.
 *   colour     a quad has one colour at all its corners, n/255 per channel for a normalized target: the value written
 *              is n, exactly (a conversion to a normalized integer is exact when the value is that close to one).
 *   depth      a quad at one z has that depth exactly; an interpolated depth is compared within 2^-20.
 *   stencil    the operations, masks and comparisons are integer arithmetic: exact.
 *   blending   the blend equation in real numbers; Metal does not define how the result is rounded, so 1 of 255 for an
 *              8-bit target and 1/512 (one unit of a 16-bit float below 4) for a 16-bit float target.
 *
 * Where Metal leaves a pixel open (the ends of a line, a joint of a line strip where the rules in use differ, the
 * outline of a triangle drawn as lines, the number of samples alpha-to-coverage turns on) the test says which pixels
 * it does not look at, and records the picture with those pixels masked, or what it derived from the picture, so that
 * the record is the same on every correct device.
 *
 * The shaders are plain: one vertex function that passes a position and a colour through (and one more that sets a
 * point size), fragment functions of a few lines. Every test makes its own library, pipelines, textures and buffers,
 * and gives up with a failed check where the device returns nil for one of them.
 */
#import "amt.h"

#include <stdarg.h>

/* --- geometry: given in pixels of the target, origin at the top left ----------------------------------------- */

struct vtx {
    float x, y, z, w;                   /* clip space */
    float r, g, b, a;
};

#define GEO_MAX 4096

@interface AMTRasterGeo : NSObject {
@public
    int n;
    double tw, th;                      /* the target's size, pixels */
    struct vtx v[GEO_MAX];
}
@end

@implementation AMTRasterGeo
@end

#define RGBA(r, g, b, a)    ((const float[4]){ (float)(r), (float)(g), (float)(b), (float)(a) })
#define RGBA8(r, g, b, a)   ((const float[4]){ (r) / 255.0f, (g) / 255.0f, (b) / 255.0f, (a) / 255.0f })
/* a scratch area that lives as long as the function that asks for it uses it */
#define SCRATCH(bytes)      ((void *)[NSMutableData dataWithLength:(bytes)].mutableBytes)

static AMTRasterGeo *geo_new(int w, int h)
{
    AMTRasterGeo *g = [AMTRasterGeo new];

    g->tw = w;
    g->th = h;
    return g;
}

/* One vertex at pixel coordinates (px, py); the index of it. */
static int geo_v(AMTRasterGeo *g, double px, double py, double z, const float c[4])
{
    if (g->n >= GEO_MAX)
        return GEO_MAX - 1;
    struct vtx *v = &g->v[g->n];

    v->x = (float)(2.0 * px / g->tw - 1.0);
    v->y = (float)(1.0 - 2.0 * py / g->th);
    v->z = (float)z;
    v->w = 1.0f;
    memcpy(&v->r, c, 4 * sizeof(float));
    return g->n++;
}

static int geo_tri(AMTRasterGeo *g, double x0, double y0, double x1, double y1, double x2, double y2, double z, const float c[4])
{
    const int first = geo_v(g, x0, y0, z, c);

    geo_v(g, x1, y1, z, c);
    geo_v(g, x2, y2, z, c);
    return first;
}

/* Two triangles, six vertices, both clockwise as the picture shows them (y down). */
static int geo_rect(AMTRasterGeo *g, double x0, double y0, double x1, double y1, double z, const float c[4])
{
    const int first = geo_tri(g, x0, y0, x1, y0, x0, y1, z, c);

    geo_tri(g, x1, y0, x1, y1, x0, y1, z, c);
    return first;
}

/* The same rectangle, both triangles counterclockwise. */
static int geo_rect_ccw(AMTRasterGeo *g, double x0, double y0, double x1, double y1, double z, const float c[4])
{
    const int first = geo_tri(g, x0, y0, x0, y1, x1, y0, z, c);

    geo_tri(g, x1, y0, x0, y1, x1, y1, z, c);
    return first;
}

/* A rectangle with a colour of its own at each corner (c00 top left, c10 top right, c01 bottom left, c11 bottom
 * right) and a depth at each corner. */
static int geo_rect4(AMTRasterGeo *g, double x0, double y0, double x1, double y1, const double z[4], const float c00[4],
                     const float c10[4], const float c01[4], const float c11[4])
{
    const int first = geo_v(g, x0, y0, z[0], c00);

    geo_v(g, x1, y0, z[1], c10);
    geo_v(g, x0, y1, z[2], c01);
    geo_v(g, x1, y0, z[1], c10);
    geo_v(g, x1, y1, z[3], c11);
    geo_v(g, x0, y1, z[2], c01);
    return first;
}

static id<MTLBuffer> geo_buffer(struct amt *t, AMTRasterGeo *g)
{
    return [t->dev newBufferWithBytes:g->v length:(NSUInteger)MAX(g->n, 1) * sizeof(struct vtx) options:MTLResourceStorageModeShared];
}

/* --- shaders, pipelines, states, passes ------------------------------------------------------------------------ */

static NSString *const g_prelude =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VIn {\n"
     "    float4 position [[attribute(0)]];\n"
     "    float4 color [[attribute(1)]];\n"
     "};\n"
     "struct VOut {\n"
     "    float4 position [[position]];\n"
     "    float4 color;\n"
     "};\n"
     "vertex VOut vs_main(VIn in [[stage_in]])\n"
     "{\n"
     "    VOut o;\n"
     "    o.position = in.position;\n"
     "    o.color = in.color;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 fs_color(VOut in [[stage_in]])\n"
     "{\n"
     "    return in.color;\n"
     "}\n";

/* The library of a test: vs_main and fs_color, and what the test adds. */
static id<MTLLibrary> rs_library(struct amt *t, NSString *more, const char *what)
{
    return amt_library(t, more ? [g_prelude stringByAppendingString:more] : g_prelude, what);
}

static MTLVertexDescriptor *rs_vertex_descriptor(void)
{
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];

    vd.attributes[0].format = MTLVertexFormatFloat4;
    vd.attributes[0].offset = offsetof(struct vtx, x);
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat4;
    vd.attributes[1].offset = offsetof(struct vtx, r);
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(struct vtx);
    return vd;
}

typedef void (^rs_pd_more)(MTLRenderPipelineDescriptor *pd);

/* A render pipeline state for struct vtx; nil and a failed check if there is none. */
static id<MTLRenderPipelineState> rs_pso(struct amt *t, id<MTLLibrary> lib, NSString *vs, NSString *fs, MTLPixelFormat color,
                                         MTLPixelFormat depth, MTLPixelFormat stencil, rs_pd_more more, const char *what)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    NSError *error = nil;

    if (!lib)
        return nil;
    pd.vertexFunction = [lib newFunctionWithName:vs];
    pd.fragmentFunction = [lib newFunctionWithName:fs];
    if (!pd.vertexFunction || !pd.fragmentFunction) {
        amt_check(0, "%s: the library has %s and %s", what, vs.UTF8String, fs.UTF8String);
        return nil;
    }
    pd.vertexDescriptor = rs_vertex_descriptor();
    pd.colorAttachments[0].pixelFormat = color;
    pd.depthAttachmentPixelFormat = depth;
    pd.stencilAttachmentPixelFormat = stencil;
    if (more)
        more(pd);
    id<MTLRenderPipelineState> state = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
    if (!state)
        amt_check(0, "%s: a render pipeline state of %s and %s: %s", what, vs.UTF8String, fs.UTF8String,
                  error ? error.localizedDescription.UTF8String : "no error given");
    return state;
}

/* One face's stencil state. */
struct sface {
    MTLCompareFunction f;
    MTLStencilOperation sfail, zfail, pass;
    uint32_t rmask, wmask;
};

static MTLStencilDescriptor *sface_descriptor(const struct sface *f)
{
    MTLStencilDescriptor *sd = [MTLStencilDescriptor new];

    sd.stencilCompareFunction = f->f;
    sd.stencilFailureOperation = f->sfail;
    sd.depthFailureOperation = f->zfail;
    sd.depthStencilPassOperation = f->pass;
    sd.readMask = f->rmask;
    sd.writeMask = f->wmask;
    return sd;
}

/* A depth stencil state; front and back may be NULL (no stencil test). nil and a failed check if there is none. */
static id<MTLDepthStencilState> rs_ds(struct amt *t, MTLCompareFunction f, bool write, const struct sface *front,
                                      const struct sface *back, const char *what)
{
    MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];

    dd.depthCompareFunction = f;
    dd.depthWriteEnabled = write;
    if (front)
        dd.frontFaceStencil = sface_descriptor(front);
    if (back)
        dd.backFaceStencil = sface_descriptor(back);
    id<MTLDepthStencilState> state = [t->dev newDepthStencilStateWithDescriptor:dd];
    if (!state)
        amt_check(0, "%s: a depth stencil state", what);
    return state;
}

static id<MTLTexture> rs_target(struct amt *t, MTLPixelFormat format, int w, int h)
{
    return amt_texture2d(t, format, (NSUInteger)w, (NSUInteger)h, MTLTextureUsageRenderTarget);
}

/* A pass that clears and stores what it is given: a colour texture (or nil), a depth texture (or nil) and a stencil
 * texture (or nil; the depth texture again for a format that has both). */
static MTLRenderPassDescriptor *rs_pass(id<MTLTexture> color, const float c[4], id<MTLTexture> depth, double clear_depth,
                                        id<MTLTexture> stencil, uint32_t clear_stencil)
{
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

    if (color) {
        pass.colorAttachments[0].texture = color;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]);
    }
    if (depth) {
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.depthAttachment.clearDepth = clear_depth;
    }
    if (stencil) {
        pass.stencilAttachment.texture = stencil;
        pass.stencilAttachment.loadAction = MTLLoadActionClear;
        pass.stencilAttachment.storeAction = MTLStoreActionStore;
        pass.stencilAttachment.clearStencil = clear_stencil;
    }
    return pass;
}

static void draw6(id<MTLRenderCommandEncoder> enc, int first)
{
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:(NSUInteger)first vertexCount:6];
}

/* Level 0 of a 2D texture read back by a blit with options (the depth or the stencil of a format that has both). */
static NSData *rs_read_opt(struct amt *t, id<MTLTexture> tex, NSUInteger bpp, MTLBlitOption options, const char *what)
{
    if (!tex) {
        amt_check(0, "%s: a texture to read back", what);
        return nil;
    }
    const NSUInteger w = tex.width, h = tex.height, bytes = w * h * bpp;
    id<MTLBuffer> buf = [t->dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

    if (!buf || !blit) {
        amt_check(0, "%s: a buffer of %lu bytes and a blit encoder to read the texture back", what, (unsigned long)bytes);
        return nil;
    }
    memset(buf.contents, 0x5a, bytes);
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                 toBuffer:buf destinationOffset:0 destinationBytesPerRow:w * bpp destinationBytesPerImage:bytes options:options];
    [blit endEncoding];
    if (!amt_commit_wait(cb, what))
        return nil;
    return [NSData dataWithBytes:buf.contents length:bytes];
}

/* --- what was read back against what was computed ------------------------------------------------------------- */

static void fill(void *img, int w, int bpp, int x0, int y0, int x1, int y1, const void *px)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            memcpy((uint8_t *)img + ((size_t)y * w + x) * bpp, px, (size_t)bpp);
}

static void fill_f(float *img, int w, int x0, int y0, int x1, int y1, float v)
{
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            img[y * w + x] = v;
}

static void hex(char *out, size_t size, const uint8_t *p, int n)
{
    size_t at = 0;

    out[0] = 0;
    for (int i = 0; i < n && i < 16 && at + 4 < size; i++)
        at += (size_t)snprintf(out + at, size - at, "%s%02x", i ? " " : "", p[i]);
}

/*
 * One check and one record: w x h pixels of bpp bytes as read back against the same as computed, byte for byte
 * (tol 0) or each byte within tol.
 */
static bool expect_bytes(const char *rec, NSData *got, const void *want, int w, int h, int bpp, int tol, const char *fmt, ...)
    __attribute__((format(printf, 8, 9)));

static bool expect_bytes(const char *rec, NSData *got, const void *want, int w, int h, int bpp, int tol, const char *fmt, ...)
{
    const size_t n = (size_t)w * h * bpp;
    char text[400], first[160] = "";
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (!got)
        return false;                   /* (the read has said why) */
    if (got.length != n) {
        amt_check(0, "%s: %lu bytes read back, %zu expected", text, (unsigned long)got.length, n);
        return false;
    }
    const uint8_t *g = got.bytes, *e = want;
    int bad = 0, worst = 0;

    for (int i = 0; i < w * h; i++) {
        bool differs = false;

        for (int b = 0; b < bpp; b++) {
            const int d = abs((int)g[i * bpp + b] - (int)e[i * bpp + b]);

            if (d > worst)
                worst = d;
            differs |= d > tol;
        }
        if (differs && !bad++) {
            char a[64], b[64];

            hex(a, sizeof(a), g + i * bpp, bpp);
            hex(b, sizeof(b), e + i * bpp, bpp);
            snprintf(first, sizeof(first), "; the first at %d,%d reads %s, computed %s", i % w, i / w, a, b);
        }
    }
    if (tol)
        amt_check(!bad, "%s: within %d of 255 (%d of %d pixels differ, the worst byte by %d%s)", text, tol, bad, w * h, worst, first);
    else
        amt_check(!bad, "%s: exactly (%d of %d pixels differ%s)", text, bad, w * h, first);
    amt_record(rec, tol ? 'U' : 'B', tol, g, n);
    return !bad;
}

/* The same for n floats in rows of `row` (ch floats a pixel): equal (tol 0) or within tol. */
static bool expect_floats(const char *rec, const float *got, const float *want, int row, int n, int ch, float tol, const char *fmt, ...)
    __attribute__((format(printf, 8, 9)));

static bool expect_floats(const char *rec, const float *got, const float *want, int row, int n, int ch, float tol, const char *fmt, ...)
{
    char text[400], first[160] = "";
    va_list ap;
    int bad = 0;
    float worst = 0;

    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    if (!got)
        return false;
    for (int i = 0; i < n; i++) {
        const float d = fabsf(got[i] - want[i]);
        const bool differs = isnan(got[i]) || isnan(want[i]) ? isnan(got[i]) != isnan(want[i]) : !(d <= tol);

        if (!isnan(d) && d > worst)
            worst = d;
        if (differs && !bad++)
            snprintf(first, sizeof(first), "; the first at %d,%d[%d] reads %.9g, computed %.9g", (i / ch) % row, (i / ch) / row,
                     i % ch, got[i], want[i]);
    }
    if (tol > 0)
        amt_check(!bad, "%s: within %g (%d of %d values differ, the worst by %g%s)", text, tol, bad, n, worst, first);
    else
        amt_check(!bad, "%s: exactly (%d of %d values differ%s)", text, bad, n, first);
    amt_record(rec, tol > 0 ? 'F' : 'B', tol, got, (size_t)n * sizeof(float));
    return !bad;
}

/* 16-bit floats */
static float half_to_float(uint16_t h)
{
    const int e = (h >> 10) & 31, m = h & 1023;
    float f;

    if (e == 0)
        f = ldexpf((float)m, -24);
    else if (e == 31)
        f = m ? NAN : INFINITY;
    else
        f = ldexpf((float)(m | 1024), e - 25);
    return (h & 0x8000) ? -f : f;
}

/* (of a value a 16-bit float holds exactly, not too small) */
static uint16_t float_to_half(float f)
{
    int e;

    if (f == 0)
        return signbit(f) ? 0x8000 : 0;
    const float m = frexpf(fabsf(f), &e);       /* |f| = m * 2^e, m in [0.5, 1) */
    const uint16_t h = (uint16_t)(((e + 14) << 10) | (int)lrintf((m * 2 - 1) * 1024));

    return f < 0 ? h | 0x8000 : h;
}

static float *halfs_to_floats(NSData *halfs, float *out)
{
    const uint16_t *h = halfs.bytes;

    if (!halfs)
        return NULL;
    for (size_t i = 0; i < halfs.length / 2; i++)
        out[i] = half_to_float(h[i]);
    return out;
}

/* Whether a new value passes against the one that is there. */
static bool cmp_pass(MTLCompareFunction f, double new, double there)
{
    switch (f) {
    case MTLCompareFunctionNever:           return false;
    case MTLCompareFunctionLess:            return new < there;
    case MTLCompareFunctionEqual:           return new == there;
    case MTLCompareFunctionLessEqual:       return new <= there;
    case MTLCompareFunctionGreater:         return new > there;
    case MTLCompareFunctionNotEqual:        return new != there;
    case MTLCompareFunctionGreaterEqual:    return new >= there;
    case MTLCompareFunctionAlways:          return true;
    }
    return false;
}

static const char *const g_cmp_name[8] = { "never", "less", "equal", "lessEqual", "greater", "notEqual", "greaterEqual", "always" };

/* --- 1. depth -------------------------------------------------------------------------------------------------- */

/*
 * Every compare function against a depth that is less than, equal to and greater than the one that is there. A grid of
 * 4 x 4 pixel cells, a column for each function, a row for each z; the attachment is cleared to 0.5, depth write is on.
 * Where the comparison passes the cell has the quad's colour and its z, where it fails the clear colour and 0.5.
 */
static bool depth_compare_run(struct amt *t, const char *name, MTLPixelFormat format, const double zs[3], double clear_z)
{
    enum { W = 32, H = 16, CS = 4 };
    const bool d16 = format == MTLPixelFormatDepth16Unorm;
    char rec[96];
    id<MTLLibrary> lib = rs_library(t, nil, name);

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, format,
                                            MTLPixelFormatInvalid, nil, name);
    if (!pso)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), depth = rs_target(t, format, W, H);
    NEED(color && depth, "%s: a %d x %d RGBA8Unorm texture and a %s one", name, W, H, d16 ? "Depth16Unorm" : "Depth32Float");

    AMTRasterGeo *g = geo_new(W, H);
    id<MTLDepthStencilState> ds[8];
    for (int f = 0; f < 8; f++) {
        ds[f] = rs_ds(t, (MTLCompareFunction)f, true, NULL, NULL, name);
        if (!ds[f])
            return false;
        for (int k = 0; k < 3; k++)
            geo_rect(g, f * CS, k * CS, (f + 1) * CS, (k + 1) * CS, zs[k], RGBA8(60 + 20 * f, 200 - 60 * k, 30 + 90 * k, 255));
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "%s: a vertex buffer", name);

    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(color, RGBA8(10, 20, 30, 255), depth, clear_z, nil, 0)];
    NEED(enc, "%s: a render encoder with a colour and a depth attachment", name);
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    for (int f = 0; f < 8; f++) {
        [enc setDepthStencilState:ds[f]];
        for (int k = 0; k < 3; k++)
            draw6(enc, (f * 3 + k) * 6);
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, name))
        return false;

    uint8_t want[W * H * 4];
    float want_z[W * H];
    uint16_t want_z16[W * H];
    const uint8_t clear[4] = { 10, 20, 30, 255 };
    int wrong_fn = -1;
    NSData *got = amt_read(t, color, 0, 0, 4, name);

    fill(want, W, 4, 0, 0, W, H, clear);
    for (int i = 0; i < W * H; i++) {
        want_z[i] = (float)clear_z;
        want_z16[i] = (uint16_t)lround((double)(float)clear_z * 65535.0);
    }
    for (int f = 0; f < 8; f++) {
        for (int k = 0; k < 3; k++) {
            /* (the comparison is of the values as the attachment holds them: for 16 bits, of the 16-bit values) */
            const double zn = d16 ? (double)lround((double)(float)zs[k] * 65535.0) : (double)(float)zs[k];
            const double zc = d16 ? (double)lround((double)(float)clear_z * 65535.0) : (double)(float)clear_z;
            const uint8_t c[4] = { (uint8_t)(60 + 20 * f), (uint8_t)(200 - 60 * k), (uint8_t)(30 + 90 * k), 255 };

            if (!cmp_pass((MTLCompareFunction)f, zn, zc))
                continue;
            fill(want, W, 4, f * CS, k * CS, (f + 1) * CS, (k + 1) * CS, c);
            fill_f(want_z, W, f * CS, k * CS, (f + 1) * CS, (k + 1) * CS, (float)zs[k]);
            for (int y = k * CS; y < (k + 1) * CS; y++)
                for (int x = f * CS; x < (f + 1) * CS; x++)
                    want_z16[y * W + x] = (uint16_t)zn;
        }
        if (got && got.length == sizeof(want) && wrong_fn < 0)
            for (int y = 0; y < 3 * CS; y++)
                if (memcmp((const uint8_t *)got.bytes + (y * W + f * CS) * 4, want + (y * W + f * CS) * 4, CS * 4))
                    wrong_fn = f;
    }
    snprintf(rec, sizeof(rec), "raster.%s.color", name);
    expect_bytes(rec, got, want, W, H, 4, 0, "%s: a quad at z %g, %g and %g against a depth of %g with each of the 8 compare functions "
                 "is drawn where the function passes%s%s", name, zs[0], zs[1], zs[2], clear_z, wrong_fn >= 0 ? "; wrong for " : "",
                 wrong_fn >= 0 ? g_cmp_name[wrong_fn] : "");
    snprintf(rec, sizeof(rec), "raster.%s.depth", name);
    if (d16) {
        expect_bytes(rec, amt_read(t, depth, 0, 0, 2, name), want_z16, W, H, 2, 0, "%s: the depth texture read back holds the quad's "
                     "z where it passed and the clear depth elsewhere, as 16-bit values", name);
    } else {
        NSData *z = amt_read(t, depth, 0, 0, 4, name);

        expect_floats(rec, z.bytes, want_z, W, W * H, 1, 0, "%s: the depth texture read back holds the quad's z where it passed and "
                      "the clear depth elsewhere", name);
    }
    return true;
}

static bool raster_depth_compare(struct amt *t)
{
    return depth_compare_run(t, "depth_compare", MTLPixelFormatDepth32Float, (const double[3]){ 0.25, 0.5, 0.75 }, 0.5);
}

/* The same with a 16-bit depth: 0.2, 0.6 and 0.8 are 13107, 39321 and 52428 of 65535, each to within 0.002 of a step,
 * so the value the attachment holds does not depend on how the conversion rounds. */
static bool raster_depth16(struct amt *t)
{
    return depth_compare_run(t, "depth16", MTLPixelFormatDepth16Unorm, (const double[3]){ 0.2, 0.6, 0.8 }, 0.6);
}

/*
 * Depth write on and off. Three columns, 4 pixels wide, of a 16 x 4 target, the depth cleared to 0.75:
 *   a  a quad at 0.25 written (always), then one at 0.5 with less: fails, the first one's colour and 0.25 stay
 *   b  a quad at 0.25 not written (always), then one at 0.5 with less, written: passes against 0.75; its colour, 0.5
 *   c  a quad at 0.25 not written: its colour, and the depth is still 0.75
 */
static bool raster_depth_write(struct amt *t)
{
    enum { W = 16, H = 4, CS = 4 };
    id<MTLLibrary> lib = rs_library(t, nil, "depth_write");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float,
                                            MTLPixelFormatInvalid, nil, "depth_write");
    id<MTLDepthStencilState> always_w = rs_ds(t, MTLCompareFunctionAlways, true, NULL, NULL, "depth_write");
    id<MTLDepthStencilState> always_n = rs_ds(t, MTLCompareFunctionAlways, false, NULL, NULL, "depth_write");
    id<MTLDepthStencilState> less_w = rs_ds(t, MTLCompareFunctionLess, true, NULL, NULL, "depth_write");
    if (!pso || !always_w || !always_n || !less_w)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), depth = rs_target(t, MTLPixelFormatDepth32Float, W, H);
    NEED(color && depth, "depth_write: a %d x %d RGBA8Unorm texture and a Depth32Float one", W, H);

    AMTRasterGeo *g = geo_new(W, H);
    for (int c = 0; c < 3; c++) {
        geo_rect(g, c * CS, 0, (c + 1) * CS, H, 0.25, RGBA8(200, 40 + 50 * c, 0, 255));
        geo_rect(g, c * CS, 0, (c + 1) * CS, H, 0.5, RGBA8(0, 40 + 50 * c, 200, 255));
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "depth_write: a vertex buffer");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(color, RGBA8(10, 20, 30, 255), depth, 0.75, nil, 0)];
    NEED(enc, "depth_write: a render encoder with a colour and a depth attachment");
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setDepthStencilState:always_w];
    draw6(enc, 0);
    [enc setDepthStencilState:less_w];
    draw6(enc, 6);
    [enc setDepthStencilState:always_n];
    draw6(enc, 12);
    [enc setDepthStencilState:less_w];
    draw6(enc, 18);
    [enc setDepthStencilState:always_n];
    draw6(enc, 24);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "depth_write"))
        return false;

    uint8_t want[W * H * 4];
    float want_z[W * H];
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 10, 20, 30, 255 });
    fill_f(want_z, W, 0, 0, W, H, 0.75f);
    fill(want, W, 4, 0, 0, CS, H, (const uint8_t[4]){ 200, 40, 0, 255 });
    fill_f(want_z, W, 0, 0, CS, H, 0.25f);
    fill(want, W, 4, CS, 0, 2 * CS, H, (const uint8_t[4]){ 0, 90, 200, 255 });
    fill_f(want_z, W, CS, 0, 2 * CS, H, 0.5f);
    fill(want, W, 4, 2 * CS, 0, 3 * CS, H, (const uint8_t[4]){ 200, 140, 0, 255 });
    expect_bytes("raster.depth_write.color", amt_read(t, color, 0, 0, 4, "depth_write"), want, W, H, 4, 0,
                 "depth_write: a quad drawn with depth write off is seen but does not hide a farther one drawn after it; one "
                 "drawn with depth write on does");
    NSData *z = amt_read(t, depth, 0, 0, 4, "depth_write");
    expect_floats("raster.depth_write.depth", z.bytes, want_z, W, W * H, 1, 0,
                  "depth_write: the depth texture holds 0.25 where it was written, 0.5 where the second quad wrote it, and the clear "
                  "depth 0.75 where depth write was off");
    return true;
}

/* The clear depth: four textures cleared to 0, 1, 0.3 and 0.75 by passes that draw nothing. */
static bool raster_depth_clear(struct amt *t)
{
    enum { W = 4, H = 4, N = 4 };
    static const double clears[N] = { 0.0, 1.0, 0.3, 0.75 };
    id<MTLTexture> tex[N];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    float got[N * W * H], want[N * W * H];

    for (int i = 0; i < N; i++) {
        tex[i] = rs_target(t, MTLPixelFormatDepth32Float, W, H);
        NEED(tex[i], "depth_clear: a %d x %d Depth32Float texture", W, H);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(nil, NULL, tex[i], clears[i], nil, 0)];
        NEED(enc, "depth_clear: a render encoder with a depth attachment only");
        [enc endEncoding];
    }
    if (!amt_commit_wait(cb, "depth_clear"))
        return false;
    for (int i = 0; i < N; i++) {
        NSData *z = amt_read(t, tex[i], 0, 0, 4, "depth_clear");

        if (!z || z.length != W * H * 4)
            return false;
        memcpy(got + i * W * H, z.bytes, W * H * 4);
        for (int k = 0; k < W * H; k++)
            want[i * W * H + k] = (float)clears[i];
    }
    expect_floats("raster.depth_clear", got, want, W * H, N * W * H, 1, 0,
                  "depth_clear: four Depth32Float textures cleared to 0, 1, 0.3 and 0.75 by a pass without a draw read back as those");
    return true;
}

/*
 * An interpolated depth: a quad over a 16 x 16 target whose z is 0 at the top left, 0.5 at the top right and the bottom
 * left and 1 at the bottom right, a plane: at the centre of pixel x,y it is (x + 0.5) / 32 + (y + 0.5) / 32. Within
 * 2^-20: the interpolation is not defined to the last bit (16 units of a float just below 1).
 */
#define DEPTH_TOLERANCE (1.0f / 1048576.0f)

static bool raster_depth_interp(struct amt *t)
{
    enum { W = 16, H = 16 };
    id<MTLLibrary> lib = rs_library(t, nil, "depth_interp");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float,
                                            MTLPixelFormatInvalid, nil, "depth_interp");
    id<MTLDepthStencilState> ds = rs_ds(t, MTLCompareFunctionLess, true, NULL, NULL, "depth_interp");
    if (!pso || !ds)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), depth = rs_target(t, MTLPixelFormatDepth32Float, W, H);
    NEED(color && depth, "depth_interp: a %d x %d RGBA8Unorm texture and a Depth32Float one", W, H);

    AMTRasterGeo *g = geo_new(W, H);
    const float *c = RGBA8(0, 255, 0, 255);
    /* the plane, then a quad at 0.5 with less: in front of the plane where the plane's z is more than 0.5 */
    geo_rect4(g, 0, 0, W, H, (const double[4]){ 0.0, 0.5, 0.5, 1.0 }, c, c, c, c);
    geo_rect(g, 0, 0, W, H, 0.5, RGBA8(255, 0, 0, 255));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "depth_interp: a vertex buffer");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(color, RGBA8(0, 0, 0, 255), depth, 1.0, nil, 0)];
    NEED(enc, "depth_interp: a render encoder with a colour and a depth attachment");
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setDepthStencilState:ds];
    draw6(enc, 0);
    draw6(enc, 6);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "depth_interp"))
        return false;

    /* The plane is 0.5 on the diagonal x + y = 15 exactly at the pixel centres: which of the two wins there depends on
     * the last bit of the interpolation, so those 16 pixels are not looked at (recorded as the plane's). */
    uint8_t want[W * H * 4];
    float want_z[W * H];
    NSData *got = amt_read(t, color, 0, 0, 4, "depth_interp"), *z = amt_read(t, depth, 0, 0, 4, "depth_interp");
    if (!got || !z || got.length != sizeof(want) || z.length != sizeof(want_z))
        return false;
    uint8_t *masked = SCRATCH(sizeof(want));
    float *masked_z = SCRATCH(sizeof(want_z));
    memcpy(masked, got.bytes, sizeof(want));
    memcpy(masked_z, z.bytes, sizeof(want_z));
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            const double plane = (x + 0.5) / 32 + (y + 0.5) / 32;
            const bool quad = plane > 0.5, open = x + y == 15;

            memcpy(want + (y * W + x) * 4, quad ? (const uint8_t[4]){ 255, 0, 0, 255 } : (const uint8_t[4]){ 0, 255, 0, 255 }, 4);
            want_z[y * W + x] = quad ? 0.5f : (float)plane;
            if (open) {
                memcpy(masked + (y * W + x) * 4, want + (y * W + x) * 4, 4);
                masked_z[y * W + x] = want_z[y * W + x];
            }
        }
    }
    expect_bytes("raster.depth_interp.color", [NSData dataWithBytes:masked length:sizeof(want)], want, W, H, 4, 0,
                 "depth_interp: a quad at 0.5 drawn with less over a plane from 0 to 1 hides it where the plane is farther (the 16 "
                 "pixels where the plane is 0.5 are not looked at)");
    expect_floats("raster.depth_interp.depth", masked_z, want_z, W, W * H, 1, DEPTH_TOLERANCE,
                  "depth_interp: the depth read back is the plane's (x + 0.5 + y + 0.5) / 32 at each pixel centre where it is nearer, "
                  "0.5 elsewhere");
    return true;
}

/*
 * A depth attachment carried from one pass to the next with load action Load. The first pass clears the depth to 1 and
 * draws a quad at 0.25 over the left half of a 16 x 8 target; the second loads it and draws a quad at 0.5 over all of
 * it with less, into a colour texture of its own: seen on the right half only.
 */
static bool raster_depth_load(struct amt *t)
{
    enum { W = 16, H = 8 };
    id<MTLLibrary> lib = rs_library(t, nil, "depth_load");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float,
                                            MTLPixelFormatInvalid, nil, "depth_load");
    id<MTLDepthStencilState> ds = rs_ds(t, MTLCompareFunctionLess, true, NULL, NULL, "depth_load");
    if (!pso || !ds)
        return false;
    id<MTLTexture> color1 = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), color2 = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    id<MTLTexture> depth = rs_target(t, MTLPixelFormatDepth32Float, W, H);
    NEED(color1 && color2 && depth, "depth_load: two %d x %d RGBA8Unorm textures and a Depth32Float one", W, H);

    AMTRasterGeo *g = geo_new(W, H);
    geo_rect(g, 0, 0, W / 2, H, 0.25, RGBA8(200, 100, 0, 255));
    geo_rect(g, 0, 0, W, H, 0.5, RGBA8(0, 100, 200, 255));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "depth_load: a vertex buffer");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(color1, RGBA8(0, 0, 0, 255), depth, 1.0, nil, 0)];
    NEED(enc, "depth_load: a render encoder for the first pass");
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setDepthStencilState:ds];
    draw6(enc, 0);
    [enc endEncoding];
    MTLRenderPassDescriptor *pass = rs_pass(color2, RGBA8(10, 20, 30, 255), depth, 0.0, nil, 0);
    pass.depthAttachment.loadAction = MTLLoadActionLoad;
    enc = [cb renderCommandEncoderWithDescriptor:pass];
    NEED(enc, "depth_load: a render encoder for the second pass, its depth attachment loaded");
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setDepthStencilState:ds];
    draw6(enc, 6);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "depth_load"))
        return false;

    uint8_t want[W * H * 4];
    float want_z[W * H];
    fill(want, W, 4, 0, 0, W / 2, H, (const uint8_t[4]){ 10, 20, 30, 255 });
    fill(want, W, 4, W / 2, 0, W, H, (const uint8_t[4]){ 0, 100, 200, 255 });
    fill_f(want_z, W, 0, 0, W / 2, H, 0.25f);
    fill_f(want_z, W, W / 2, 0, W, H, 0.5f);
    expect_bytes("raster.depth_load.color", amt_read(t, color2, 0, 0, 4, "depth_load"), want, W, H, 4, 0,
                 "depth_load: a second pass that loads the depth of the first is hidden by what the first drew");
    NSData *z = amt_read(t, depth, 0, 0, 4, "depth_load");
    expect_floats("raster.depth_load.depth", z.bytes, want_z, W, W * H, 1, 0,
                  "depth_load: the depth after both passes is the first pass's 0.25 on the left and the second's 0.5 on the right");
    return true;
}

/*
 * A fragment function that writes the depth. The depth it writes is a quarter that it takes from the colour's alpha
 * (rounded to a quarter in the shader, so that it is exact); the vertices say another depth. Depth cleared to 0.5, less:
 *   left   the vertices say 0.75, the shader 0.25: drawn, depth 0.25
 *   right  the vertices say 0.25, the shader 0.75: not drawn, depth 0.5
 */
static bool raster_depth_frag(struct amt *t)
{
    enum { W = 16, H = 8 };
    id<MTLLibrary> lib = rs_library(t,
        @"struct DOut {\n"
         "    float4 color [[color(0)]];\n"
         "    float depth [[depth(any)]];\n"
         "};\n"
         "fragment DOut fs_depth(VOut in [[stage_in]])\n"
         "{\n"
         "    DOut o;\n"
         "    o.color = float4(in.color.rgb, 1.0);\n"
         "    o.depth = round(in.color.a * 4.0) / 4.0;\n"
         "    return o;\n"
         "}\n", "depth_frag");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_depth", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float,
                                            MTLPixelFormatInvalid, nil, "depth_frag");
    id<MTLDepthStencilState> ds = rs_ds(t, MTLCompareFunctionLess, true, NULL, NULL, "depth_frag");
    if (!pso || !ds)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), depth = rs_target(t, MTLPixelFormatDepth32Float, W, H);
    NEED(color && depth, "depth_frag: a %d x %d RGBA8Unorm texture and a Depth32Float one", W, H);

    AMTRasterGeo *g = geo_new(W, H);
    geo_rect(g, 0, 0, W / 2, H, 0.75, RGBA(1.0, 0.4, 0.2, 0.25));
    geo_rect(g, W / 2, 0, W, H, 0.25, RGBA(0.2, 0.4, 1.0, 0.75));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "depth_frag: a vertex buffer");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(color, RGBA8(10, 20, 30, 255), depth, 0.5, nil, 0)];
    NEED(enc, "depth_frag: a render encoder with a colour and a depth attachment");
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setDepthStencilState:ds];
    draw6(enc, 0);
    draw6(enc, 6);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "depth_frag"))
        return false;

    uint8_t want[W * H * 4];
    float want_z[W * H];
    fill(want, W, 4, 0, 0, W / 2, H, (const uint8_t[4]){ 255, 102, 51, 255 });
    fill(want, W, 4, W / 2, 0, W, H, (const uint8_t[4]){ 10, 20, 30, 255 });
    fill_f(want_z, W, 0, 0, W / 2, H, 0.25f);
    fill_f(want_z, W, W / 2, 0, W, H, 0.5f);
    expect_bytes("raster.depth_frag.color", amt_read(t, color, 0, 0, 4, "depth_frag"), want, W, H, 4, 0,
                 "depth_frag: the depth test is of the depth the fragment function writes ([[depth(any)]]), not of the vertices'");
    NSData *z = amt_read(t, depth, 0, 0, 4, "depth_frag");
    expect_floats("raster.depth_frag.depth", z.bytes, want_z, W, W * H, 1, 0,
                  "depth_frag: the depth texture holds the 0.25 the fragment function wrote on the left, the clear depth on the right");
    return true;
}

/* --- 2. stencil ------------------------------------------------------------------------------------------------ */

static const char *const g_sop_name[8] = { "keep", "zero", "replace", "incrementClamp", "decrementClamp", "invert",
                                           "incrementWrap", "decrementWrap" };

static uint8_t stencil_op(MTLStencilOperation op, uint8_t s, uint8_t ref)
{
    switch (op) {
    case MTLStencilOperationKeep:           return s;
    case MTLStencilOperationZero:           return 0;
    case MTLStencilOperationReplace:        return ref;
    case MTLStencilOperationIncrementClamp: return s == 255 ? 255 : (uint8_t)(s + 1);
    case MTLStencilOperationDecrementClamp: return s == 0 ? 0 : (uint8_t)(s - 1);
    case MTLStencilOperationInvert:         return (uint8_t)~s;
    case MTLStencilOperationIncrementWrap:  return (uint8_t)(s + 1);
    case MTLStencilOperationDecrementWrap:  return (uint8_t)(s - 1);
    }
    return s;
}

/* What a fragment does to the stencil value that is there, and whether it is drawn. The comparison is of the
 * reference against the value, both under the read mask; the operation's result goes in under the write mask. */
static uint8_t stencil_model(const struct sface *f, uint8_t there, uint8_t ref, bool depth_passes, bool *drawn)
{
    const bool sp = cmp_pass(f->f, ref & f->rmask, there & f->rmask);
    const MTLStencilOperation op = !sp ? f->sfail : !depth_passes ? f->zfail : f->pass;
    const uint8_t new = stencil_op(op, there, ref);

    if (drawn)
        *drawn = sp && depth_passes;
    return (uint8_t)((there & ~f->wmask) | (new & f->wmask));
}

/*
 * Every stencil operation as the stencil-fail, the depth-fail and the pass operation, on Depth32Float_Stencil8. A grid
 * of 4 x 4 pixel cells: a column for each operation, a row for each of the three; in each cell the other two
 * operations are another one (invert, or zero where the one tested is invert), so that an operation taken from the
 * wrong place shows. Stencil fails: the function is never. Depth fails: the function is always and the quad is at 0.75
 * behind a depth of 0.5 (less). Pass: always, the quad at 0.25. Reference 0xa5. Three times, with the stencil cleared
 * to 0x00, 0x53 and 0xff, which is where the clamping and the wrapping operations differ.
 */
static bool raster_stencil_ops(struct amt *t)
{
    enum { W = 32, H = 16, CS = 4 };
    static const uint8_t clears[3] = { 0x00, 0x53, 0xff };
    static const char *const sit_name[3] = { "stencil-fail", "depth-fail", "pass" };
    const MTLPixelFormat fmt = MTLPixelFormatDepth32Float_Stencil8;
    const uint8_t ref = 0xa5;
    id<MTLLibrary> lib = rs_library(t, nil, "stencil_ops");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, fmt, fmt, nil, "stencil_ops");
    if (!pso)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), dst = rs_target(t, fmt, W, H);
    NEED(color && dst, "stencil_ops: a %d x %d RGBA8Unorm texture and a Depth32Float_Stencil8 one", W, H);

    AMTRasterGeo *g = geo_new(W, H);
    struct sface face[8][3];
    id<MTLDepthStencilState> ds[8][3];
    for (int op = 0; op < 8; op++) {
        const MTLStencilOperation other = op == MTLStencilOperationInvert ? MTLStencilOperationZero : MTLStencilOperationInvert;

        for (int s = 0; s < 3; s++) {
            face[op][s] = (struct sface){ s == 0 ? MTLCompareFunctionNever : MTLCompareFunctionAlways, s == 0 ? (MTLStencilOperation)op : other,
                                          s == 1 ? (MTLStencilOperation)op : other, s == 2 ? (MTLStencilOperation)op : other, 0xff, 0xff };
            ds[op][s] = rs_ds(t, MTLCompareFunctionLess, false, &face[op][s], &face[op][s], "stencil_ops");
            if (!ds[op][s])
                return false;
            geo_rect(g, op * CS, s * CS, (op + 1) * CS, (s + 1) * CS, s == 1 ? 0.75 : 0.25, RGBA8(250, 30 * op, 80 * s, 255));
        }
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "stencil_ops: a vertex buffer");

    for (int ci = 0; ci < 3; ci++) {
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(color, RGBA8(0, 0, 0, 255), dst, 0.5, dst, clears[ci])];
        NEED(enc, "stencil_ops: a render encoder with a colour, a depth and a stencil attachment");
        [enc setRenderPipelineState:pso];
        [enc setVertexBuffer:vb offset:0 atIndex:0];
        [enc setStencilReferenceValue:ref];
        for (int op = 0; op < 8; op++) {
            for (int s = 0; s < 3; s++) {
                [enc setDepthStencilState:ds[op][s]];
                draw6(enc, (op * 3 + s) * 6);
            }
        }
        [enc endEncoding];
        if (!amt_commit_wait(cb, "stencil_ops"))
            return false;

        uint8_t want[W * H * 4], want_s[W * H];
        char rec[64], wrong[64] = "";
        NSData *got_s = rs_read_opt(t, dst, 1, MTLBlitOptionStencilFromDepthStencil, "stencil_ops");

        fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 0, 0, 0, 255 });
        memset(want_s, clears[ci], sizeof(want_s));
        for (int op = 0; op < 8; op++) {
            for (int s = 0; s < 3; s++) {
                bool drawn;
                const uint8_t v = stencil_model(&face[op][s], clears[ci], ref, s != 1, &drawn);

                fill(want_s, W, 1, op * CS, s * CS, (op + 1) * CS, (s + 1) * CS, &v);
                if (drawn)
                    fill(want, W, 4, op * CS, s * CS, (op + 1) * CS, (s + 1) * CS, (const uint8_t[4]){ 250, (uint8_t)(30 * op), (uint8_t)(80 * s), 255 });
                if (got_s && got_s.length == sizeof(want_s) && !wrong[0] && ((const uint8_t *)got_s.bytes)[s * CS * W + op * CS] != v)
                    snprintf(wrong, sizeof(wrong), "; wrong for %s as %s", g_sop_name[op], sit_name[s]);
            }
        }
        snprintf(rec, sizeof(rec), "raster.stencil_ops.stencil_%02x", clears[ci]);
        expect_bytes(rec, got_s, want_s, W, H, 1, 0, "stencil_ops: each of the 8 operations as stencil-fail, depth-fail and pass "
                     "operation on a stencil of 0x%02x, reference 0x%02x%s", clears[ci], ref, wrong);
        if (ci == 0)
            expect_bytes("raster.stencil_ops.color", amt_read(t, color, 0, 0, 4, "stencil_ops"), want, W, H, 4, 0,
                         "stencil_ops: a fragment is drawn only where the stencil and the depth test both pass");
    }
    return true;
}

/*
 * Every stencil compare function, on a Stencil8 attachment alone (no depth). The stencil is cleared to 0x80; a column
 * for each function, a row for each of the references 0x40, 0x80 and 0xc0: the function compares the reference with
 * the value that is there. Where it passes the value is inverted (0x7f) and the quad is drawn; where it fails the
 * value is incremented (0x81) and nothing is drawn.
 */
static bool raster_stencil_compare(struct amt *t)
{
    enum { W = 32, H = 16, CS = 4 };
    static const uint8_t refs[3] = { 0x40, 0x80, 0xc0 };
    const MTLPixelFormat fmt = MTLPixelFormatStencil8;
    id<MTLLibrary> lib = rs_library(t, nil, "stencil_compare");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, fmt, nil,
                                            "stencil_compare");
    if (!pso)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), st = rs_target(t, fmt, W, H);
    NEED(color && st, "stencil_compare: a %d x %d RGBA8Unorm texture and a Stencil8 one", W, H);

    AMTRasterGeo *g = geo_new(W, H);
    struct sface face[8];
    id<MTLDepthStencilState> ds[8];
    for (int f = 0; f < 8; f++) {
        face[f] = (struct sface){ (MTLCompareFunction)f, MTLStencilOperationIncrementClamp, MTLStencilOperationKeep,
                                  MTLStencilOperationInvert, 0xff, 0xff };
        ds[f] = rs_ds(t, MTLCompareFunctionAlways, false, &face[f], &face[f], "stencil_compare");
        if (!ds[f])
            return false;
        for (int k = 0; k < 3; k++)
            geo_rect(g, f * CS, k * CS, (f + 1) * CS, (k + 1) * CS, 0.5, RGBA8(30 * f, 250, 80 * k, 255));
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "stencil_compare: a vertex buffer");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(color, RGBA8(0, 0, 0, 255), nil, 0, st, 0x80)];
    NEED(enc, "stencil_compare: a render encoder with a colour and a stencil attachment");
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    for (int f = 0; f < 8; f++) {
        [enc setDepthStencilState:ds[f]];
        for (int k = 0; k < 3; k++) {
            [enc setStencilReferenceValue:refs[k]];
            draw6(enc, (f * 3 + k) * 6);
        }
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "stencil_compare"))
        return false;

    uint8_t want[W * H * 4], want_s[W * H];
    const char *wrong = NULL;
    NSData *got_s = amt_read(t, st, 0, 0, 1, "stencil_compare");
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 0, 0, 0, 255 });
    memset(want_s, 0x80, sizeof(want_s));
    for (int f = 0; f < 8; f++) {
        for (int k = 0; k < 3; k++) {
            bool drawn;
            const uint8_t v = stencil_model(&face[f], 0x80, refs[k], true, &drawn);

            fill(want_s, W, 1, f * CS, k * CS, (f + 1) * CS, (k + 1) * CS, &v);
            if (drawn)
                fill(want, W, 4, f * CS, k * CS, (f + 1) * CS, (k + 1) * CS, (const uint8_t[4]){ (uint8_t)(30 * f), 250, (uint8_t)(80 * k), 255 });
            if (got_s && got_s.length == sizeof(want_s) && !wrong && ((const uint8_t *)got_s.bytes)[k * CS * W + f * CS] != v)
                wrong = g_cmp_name[f];
        }
    }
    expect_bytes("raster.stencil_compare.stencil", got_s, want_s, W, H, 1, 0, "stencil_compare: the references 0x40, 0x80 and 0xc0 "
                 "against a stencil of 0x80 with each of the 8 compare functions: inverted where it passes, incremented where "
                 "it fails%s%s", wrong ? "; wrong for " : "", wrong ? wrong : "");
    expect_bytes("raster.stencil_compare.color", amt_read(t, color, 0, 0, 4, "stencil_compare"), want, W, H, 4, 0,
                 "stencil_compare: the quad is drawn where the stencil function passes");
    return true;
}

/*
 * The read mask and the write mask, on Stencil8 cleared to 0xf0, a 4 x 4 pixel cell for each case. The read mask is
 * applied to both sides of the comparison; the write mask says which bits the operation's result replaces.
 */
static bool raster_stencil_masks(struct amt *t)
{
    enum { W = 32, H = 8, CS = 4, N = 12 };
    static const struct { struct sface f; uint8_t ref; } cases[N] = {
        /* read mask: 0x3c against 0xf0 is equal under 0x30, not under 0x0f, 0xff or 0x3c */
        { { MTLCompareFunctionEqual, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationZero, 0x30, 0xff }, 0x3c },
        { { MTLCompareFunctionEqual, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationZero, 0x0f, 0xff }, 0x3c },
        { { MTLCompareFunctionEqual, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationZero, 0xff, 0xff }, 0x3c },
        { { MTLCompareFunctionEqual, MTLStencilOperationInvert, MTLStencilOperationKeep, MTLStencilOperationZero, 0x3c, 0xff }, 0x3c },
        /* 0x1f is less than 0xf0, but under 0x0f it is 0x0f against 0x00: not less; under 0x00 nothing is less */
        { { MTLCompareFunctionLess, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationZero, 0xff, 0xff }, 0x1f },
        { { MTLCompareFunctionLess, MTLStencilOperationInvert, MTLStencilOperationKeep, MTLStencilOperationZero, 0x0f, 0xff }, 0x1f },
        { { MTLCompareFunctionLessEqual, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationReplace, 0x00, 0xff }, 0x1f },
        /* write mask */
        { { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationReplace, 0xff, 0x0f }, 0xa5 },
        { { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationZero, 0xff, 0x3c }, 0xa5 },
        { { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationInvert, 0xff, 0x55 }, 0xa5 },
        { { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationIncrementClamp, 0xff, 0x0f }, 0xa5 },
        { { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationReplace, 0xff, 0x00 }, 0xa5 },
    };
    const MTLPixelFormat fmt = MTLPixelFormatStencil8;
    id<MTLLibrary> lib = rs_library(t, nil, "stencil_masks");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, fmt, nil,
                                            "stencil_masks");
    if (!pso)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), st = rs_target(t, fmt, W, H);
    NEED(color && st, "stencil_masks: a %d x %d RGBA8Unorm texture and a Stencil8 one", W, H);

    AMTRasterGeo *g = geo_new(W, H);
    id<MTLDepthStencilState> ds[N];
    for (int i = 0; i < N; i++) {
        ds[i] = rs_ds(t, MTLCompareFunctionAlways, false, &cases[i].f, &cases[i].f, "stencil_masks");
        if (!ds[i])
            return false;
        geo_rect(g, (i % 8) * CS, (i / 8) * CS, (i % 8 + 1) * CS, (i / 8 + 1) * CS, 0.5, RGBA8(20 * i, 250, 100, 255));
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "stencil_masks: a vertex buffer");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(color, RGBA8(0, 0, 0, 255), nil, 0, st, 0xf0)];
    NEED(enc, "stencil_masks: a render encoder with a colour and a stencil attachment");
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    for (int i = 0; i < N; i++) {
        [enc setDepthStencilState:ds[i]];
        [enc setStencilReferenceValue:cases[i].ref];
        draw6(enc, i * 6);
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "stencil_masks"))
        return false;

    uint8_t want[W * H * 4], want_s[W * H];
    int wrong = -1;
    NSData *got_s = amt_read(t, st, 0, 0, 1, "stencil_masks");
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 0, 0, 0, 255 });
    memset(want_s, 0xf0, sizeof(want_s));
    for (int i = 0; i < N; i++) {
        const int x = (i % 8) * CS, y = (i / 8) * CS;
        bool drawn;
        const uint8_t v = stencil_model(&cases[i].f, 0xf0, cases[i].ref, true, &drawn);

        fill(want_s, W, 1, x, y, x + CS, y + CS, &v);
        if (drawn)
            fill(want, W, 4, x, y, x + CS, y + CS, (const uint8_t[4]){ (uint8_t)(20 * i), 250, 100, 255 });
        if (got_s && got_s.length == sizeof(want_s) && wrong < 0 && ((const uint8_t *)got_s.bytes)[y * W + x] != v)
            wrong = i;
    }
    char note[96] = "";
    if (wrong >= 0)
        snprintf(note, sizeof(note), "; wrong for case %d (%s, read mask 0x%02x, write mask 0x%02x, reference 0x%02x)", wrong,
                 g_cmp_name[cases[wrong].f.f], cases[wrong].f.rmask, cases[wrong].f.wmask, cases[wrong].ref);
    expect_bytes("raster.stencil_masks.stencil", got_s, want_s, W, H, 1, 0, "stencil_masks: the read mask applies to the reference "
                 "and to the value compared, the write mask to the bits written (%d cases on a stencil of 0xf0)%s", N, note);
    expect_bytes("raster.stencil_masks.color", amt_read(t, color, 0, 0, 4, "stencil_masks"), want, W, H, 4, 0,
                 "stencil_masks: the quad is drawn where the masked comparison passes");
    return true;
}

/*
 * The reference value for both faces and for each, and different state for the front and the back face, on Stencil8
 * cleared to 0x40. Each case draws a clockwise quad (a front face while the front-facing winding is clockwise, which
 * it is until case d) and a counterclockwise one beside it; nothing is culled.
 *   a  replace on both faces, references 0x11 for the front and 0x22 for the back
 *   b  the same state after setStencilReferenceValue:0x33: both 0x33
 *   c  front incrementClamp, back invert
 *   d  the same with the front-facing winding counterclockwise: the clockwise quad is now a back face
 *   e  front: equal to 0x40 passes, zero; back: notEqual to 0x40 fails, decrementWrap, not drawn
 *   f  replace with 0xff under a write mask of 0x0f on the front and 0xf0 on the back
 */
static bool raster_stencil_faces(struct amt *t)
{
    enum { W = 16, H = 16, CS = 4, N = 6 };
    static const struct { struct sface front, back; uint8_t fref, bref; bool ccw_is_front; } cases[N] = {
        { { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationReplace, 0xff, 0xff },
          { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationReplace, 0xff, 0xff },
          0x11, 0x22, false },
        { { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationReplace, 0xff, 0xff },
          { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationReplace, 0xff, 0xff },
          0x33, 0x33, false },
        { { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationIncrementClamp, 0xff, 0xff },
          { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationInvert, 0xff, 0xff },
          0x00, 0x00, false },
        { { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationIncrementClamp, 0xff, 0xff },
          { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationInvert, 0xff, 0xff },
          0x00, 0x00, true },
        { { MTLCompareFunctionEqual, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationZero, 0xff, 0xff },
          { MTLCompareFunctionNotEqual, MTLStencilOperationDecrementWrap, MTLStencilOperationKeep, MTLStencilOperationZero, 0xff, 0xff },
          0x40, 0x40, false },
        { { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationReplace, 0xff, 0x0f },
          { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep, MTLStencilOperationReplace, 0xff, 0xf0 },
          0xff, 0xff, false },
    };
    const MTLPixelFormat fmt = MTLPixelFormatStencil8;
    id<MTLLibrary> lib = rs_library(t, nil, "stencil_faces");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, fmt, nil,
                                            "stencil_faces");
    if (!pso)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), st = rs_target(t, fmt, W, H);
    NEED(color && st, "stencil_faces: a %d x %d RGBA8Unorm texture and a Stencil8 one", W, H);

    AMTRasterGeo *g = geo_new(W, H);
    id<MTLDepthStencilState> ds[N];
    for (int i = 0; i < N; i++) {
        const int x = (i % 2) * 2 * CS, y = (i / 2) * CS;

        ds[i] = rs_ds(t, MTLCompareFunctionAlways, false, &cases[i].front, &cases[i].back, "stencil_faces");
        if (!ds[i])
            return false;
        geo_rect(g, x, y, x + CS, y + CS, 0.5, RGBA8(40 * i, 250, 0, 255));
        geo_rect_ccw(g, x + CS, y, x + 2 * CS, y + CS, 0.5, RGBA8(40 * i, 0, 250, 255));
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "stencil_faces: a vertex buffer");
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(color, RGBA8(0, 0, 0, 255), nil, 0, st, 0x40)];
    NEED(enc, "stencil_faces: a render encoder with a colour and a stencil attachment");
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setCullMode:MTLCullModeNone];
    for (int i = 0; i < N; i++) {
        [enc setDepthStencilState:ds[i]];
        [enc setFrontFacingWinding:cases[i].ccw_is_front ? MTLWindingCounterClockwise : MTLWindingClockwise];
        if (cases[i].fref == cases[i].bref)
            [enc setStencilReferenceValue:cases[i].fref];
        else
            [enc setStencilFrontReferenceValue:cases[i].fref backReferenceValue:cases[i].bref];
        draw6(enc, i * 12);
        draw6(enc, i * 12 + 6);
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "stencil_faces"))
        return false;

    uint8_t want[W * H * 4], want_s[W * H];
    int wrong = -1;
    NSData *got_s = amt_read(t, st, 0, 0, 1, "stencil_faces");
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 0, 0, 0, 255 });
    memset(want_s, 0x40, sizeof(want_s));
    for (int i = 0; i < N; i++) {
        for (int ccw = 0; ccw < 2; ccw++) {
            const int x = (i % 2) * 2 * CS + ccw * CS, y = (i / 2) * CS;
            const bool front = (ccw != 0) == cases[i].ccw_is_front;
            bool drawn;
            const uint8_t v = stencil_model(front ? &cases[i].front : &cases[i].back, 0x40, front ? cases[i].fref : cases[i].bref, true, &drawn);

            fill(want_s, W, 1, x, y, x + CS, y + CS, &v);
            if (drawn)
                fill(want, W, 4, x, y, x + CS, y + CS, ccw ? (const uint8_t[4]){ (uint8_t)(40 * i), 0, 250, 255 }
                                                          : (const uint8_t[4]){ (uint8_t)(40 * i), 250, 0, 255 });
            if (got_s && got_s.length == sizeof(want_s) && wrong < 0 && ((const uint8_t *)got_s.bytes)[y * W + x] != v)
                wrong = i;
        }
    }
    char note[64] = "";
    if (wrong >= 0)
        snprintf(note, sizeof(note), "; wrong for case %c", 'a' + wrong);
    expect_bytes("raster.stencil_faces.stencil", got_s, want_s, W, H, 1, 0, "stencil_faces: a clockwise and a counterclockwise quad "
                 "take the front and the back face's state and reference value, by the front-facing winding (6 cases)%s", note);
    expect_bytes("raster.stencil_faces.color", amt_read(t, color, 0, 0, 4, "stencil_faces"), want, W, H, 4, 0,
                 "stencil_faces: each quad is drawn where its own face's stencil test passes");
    return true;
}

/*
 * A format with depth and stencil in one texture, both used and both read back. Depth cleared to 1, stencil to 0x10,
 * a 16 x 8 target:
 *   the left half at z 0.5 (less, written), stencil replaced by 0x77
 *   the top half at z 0.75 (less, written), stencil incrementWrap where it passes, decrementWrap where the depth fails
 * so depth: left 0.5, top right 0.75, bottom right 1; stencil: top left 0x76, bottom left 0x77, top right 0x11,
 * bottom right 0x10. The stencil is read by a blit with MTLBlitOptionStencilFromDepthStencil, the depth of
 * Depth32Float_Stencil8 with MTLBlitOptionDepthFromDepthStencil.
 */
static bool depth_stencil_run(struct amt *t, const char *name, MTLPixelFormat fmt, const char *fmt_name, bool read_depth)
{
    enum { W = 16, H = 8 };
    static const struct sface replace = { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationKeep,
                                          MTLStencilOperationReplace, 0xff, 0xff };
    static const struct sface count = { MTLCompareFunctionAlways, MTLStencilOperationKeep, MTLStencilOperationDecrementWrap,
                                        MTLStencilOperationIncrementWrap, 0xff, 0xff };
    char rec[96];
    id<MTLLibrary> lib = rs_library(t, nil, name);

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, fmt, fmt, nil, name);
    id<MTLDepthStencilState> ds1 = rs_ds(t, MTLCompareFunctionLess, true, &replace, &replace, name);
    id<MTLDepthStencilState> ds2 = rs_ds(t, MTLCompareFunctionLess, true, &count, &count, name);
    if (!pso || !ds1 || !ds2)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), dst = rs_target(t, fmt, W, H);
    NEED(color && dst, "%s: a %d x %d RGBA8Unorm texture and a %s one", name, W, H, fmt_name);

    AMTRasterGeo *g = geo_new(W, H);
    geo_rect(g, 0, 0, W / 2, H, 0.5, RGBA8(200, 100, 0, 255));
    geo_rect(g, 0, 0, W, H / 2, 0.75, RGBA8(0, 100, 200, 255));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "%s: a vertex buffer", name);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rs_pass(color, RGBA8(10, 20, 30, 255), dst, 1.0, dst, 0x10)];
    NEED(enc, "%s: a render encoder with the %s texture as depth and as stencil attachment", name, fmt_name);
    [enc setRenderPipelineState:pso];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    [enc setStencilReferenceValue:0x77];
    [enc setDepthStencilState:ds1];
    draw6(enc, 0);
    [enc setDepthStencilState:ds2];
    draw6(enc, 6);
    [enc endEncoding];
    if (!amt_commit_wait(cb, name))
        return false;

    uint8_t want[W * H * 4], want_s[W * H];
    float want_z[W * H];
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 10, 20, 30, 255 });
    fill(want, W, 4, 0, 0, W / 2, H, (const uint8_t[4]){ 200, 100, 0, 255 });
    fill(want, W, 4, W / 2, 0, W, H / 2, (const uint8_t[4]){ 0, 100, 200, 255 });
    fill_f(want_z, W, 0, 0, W, H, 1.0f);
    fill_f(want_z, W, 0, 0, W / 2, H, 0.5f);
    fill_f(want_z, W, W / 2, 0, W, H / 2, 0.75f);
    memset(want_s, 0x10, sizeof(want_s));
    fill(want_s, W, 1, 0, 0, W / 2, H / 2, (const uint8_t[1]){ 0x76 });
    fill(want_s, W, 1, 0, H / 2, W / 2, H, (const uint8_t[1]){ 0x77 });
    fill(want_s, W, 1, W / 2, 0, W, H / 2, (const uint8_t[1]){ 0x11 });
    snprintf(rec, sizeof(rec), "raster.%s.color", name);
    expect_bytes(rec, amt_read(t, color, 0, 0, 4, name), want, W, H, 4, 0, "%s: two quads tested against the depth of a %s texture",
                 name, fmt_name);
    snprintf(rec, sizeof(rec), "raster.%s.stencil", name);
    expect_bytes(rec, rs_read_opt(t, dst, 1, MTLBlitOptionStencilFromDepthStencil, name), want_s, W, H, 1, 0,
                 "%s: its stencil, read back by a blit of the stencil alone, was replaced, counted up where the depth test passed and "
                 "down where it failed", name);
    if (read_depth) {
        NSData *z = rs_read_opt(t, dst, 4, MTLBlitOptionDepthFromDepthStencil, name);

        snprintf(rec, sizeof(rec), "raster.%s.depth", name);
        expect_floats(rec, z.bytes, want_z, W, W * H, 1, 0, "%s: its depth, read back by a blit of the depth alone, is 0.5, 0.75 and "
                      "the clear depth 1", name);
    }
    return true;
}

static bool raster_depth_stencil_d32s8(struct amt *t)
{
    return depth_stencil_run(t, "depth_stencil_d32s8", MTLPixelFormatDepth32Float_Stencil8, "Depth32Float_Stencil8", true);
}

static bool raster_depth_stencil_d24s8(struct amt *t)
{
    if (!t->dev.isDepth24Stencil8PixelFormatSupported) {
        amt_skip("raster.depth_stencil_d24s8: the device says it has no Depth24Unorm_Stencil8 (depth24Stencil8PixelFormatSupported)");
        return true;
    }
    return depth_stencil_run(t, "depth_stencil_d24s8", MTLPixelFormatDepth24Unorm_Stencil8, "Depth24Unorm_Stencil8", false);
}

/* A command buffer and a render encoder for a pass, the pipeline and the vertex buffer set; nil and a failed check if
 * there is no encoder. */
static id<MTLRenderCommandEncoder> rs_begin(struct amt *t, MTLRenderPassDescriptor *pass, id<MTLRenderPipelineState> pso,
                                            id<MTLBuffer> vb, id<MTLCommandBuffer> __strong *cb, const char *what)
{
    if (!*cb)
        *cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [*cb renderCommandEncoderWithDescriptor:pass];

    if (!enc) {
        amt_check(0, "%s: a render encoder for the pass", what);
        return nil;
    }
    if (pso)
        [enc setRenderPipelineState:pso];
    if (vb)
        [enc setVertexBuffer:vb offset:0 atIndex:0];
    return enc;
}

/* --- 3. blending ----------------------------------------------------------------------------------------------- */

struct blend_cfg {
    MTLBlendFactor srgb, drgb;
    MTLBlendOperation orgb;
    MTLBlendFactor sa, da;
    MTLBlendOperation oa;
};

static const char *const g_factor_name[19] = {
    "zero", "one", "sourceColor", "oneMinusSourceColor", "sourceAlpha", "oneMinusSourceAlpha", "destinationColor",
    "oneMinusDestinationColor", "destinationAlpha", "oneMinusDestinationAlpha", "sourceAlphaSaturated", "blendColor",
    "oneMinusBlendColor", "blendAlpha", "oneMinusBlendAlpha", "source1Color", "oneMinusSource1Color", "source1Alpha",
    "oneMinusSource1Alpha",
};
static const char *const g_bop_name[5] = { "add", "subtract", "reverseSubtract", "min", "max" };

/* The factor for red, green and blue (out[0..2]) and for alpha (out[3]). s the source colour, s1 the second source
 * colour, d what is in the attachment, k the blend colour. */
static void blend_factor(MTLBlendFactor f, const double s[4], const double s1[4], const double d[4], const double k[4], double out[4])
{
    const double sat = fmin(s[3], 1.0 - d[3]);

    for (int i = 0; i < 4; i++) {
        switch (f) {
        case MTLBlendFactorZero:                        out[i] = 0; break;
        case MTLBlendFactorOne:                         out[i] = 1; break;
        case MTLBlendFactorSourceColor:                 out[i] = s[i]; break;
        case MTLBlendFactorOneMinusSourceColor:         out[i] = 1 - s[i]; break;
        case MTLBlendFactorSourceAlpha:                 out[i] = s[3]; break;
        case MTLBlendFactorOneMinusSourceAlpha:         out[i] = 1 - s[3]; break;
        case MTLBlendFactorDestinationColor:            out[i] = d[i]; break;
        case MTLBlendFactorOneMinusDestinationColor:    out[i] = 1 - d[i]; break;
        case MTLBlendFactorDestinationAlpha:            out[i] = d[3]; break;
        case MTLBlendFactorOneMinusDestinationAlpha:    out[i] = 1 - d[3]; break;
        case MTLBlendFactorSourceAlphaSaturated:        out[i] = i < 3 ? sat : 1; break;
        case MTLBlendFactorBlendColor:                  out[i] = k[i]; break;
        case MTLBlendFactorOneMinusBlendColor:          out[i] = 1 - k[i]; break;
        case MTLBlendFactorBlendAlpha:                  out[i] = k[3]; break;
        case MTLBlendFactorOneMinusBlendAlpha:          out[i] = 1 - k[3]; break;
        case MTLBlendFactorSource1Color:                out[i] = s1[i]; break;
        case MTLBlendFactorOneMinusSource1Color:        out[i] = 1 - s1[i]; break;
        case MTLBlendFactorSource1Alpha:                out[i] = s1[3]; break;
        case MTLBlendFactorOneMinusSource1Alpha:        out[i] = 1 - s1[3]; break;
        default:                                        out[i] = 0; break;
        }
    }
}

/* (min and max take the colours as they are: the factors are not used) */
static double blend_op(MTLBlendOperation op, double s, double fs, double d, double fd)
{
    switch (op) {
    case MTLBlendOperationAdd:              return s * fs + d * fd;
    case MTLBlendOperationSubtract:         return s * fs - d * fd;
    case MTLBlendOperationReverseSubtract:  return d * fd - s * fs;
    case MTLBlendOperationMin:              return fmin(s, d);
    case MTLBlendOperationMax:              return fmax(s, d);
    default:                                return 0;
    }
}

static void blend_model(const struct blend_cfg *c, const double s[4], const double s1[4], const double d[4], const double k[4],
                        double out[4])
{
    double fs[4], fd[4], fsa[4], fda[4];

    blend_factor(c->srgb, s, s1, d, k, fs);
    blend_factor(c->drgb, s, s1, d, k, fd);
    blend_factor(c->sa, s, s1, d, k, fsa);
    blend_factor(c->da, s, s1, d, k, fda);
    for (int i = 0; i < 3; i++)
        out[i] = blend_op(c->orgb, s[i], fs[i], d[i], fd[i]);
    out[3] = blend_op(c->oa, s[3], fsa[3], d[3], fda[3]);
}

static void blend_set(MTLRenderPipelineColorAttachmentDescriptor *a, const struct blend_cfg *c)
{
    a.blendingEnabled = YES;
    a.sourceRGBBlendFactor = c->srgb;
    a.destinationRGBBlendFactor = c->drgb;
    a.rgbBlendOperation = c->orgb;
    a.sourceAlphaBlendFactor = c->sa;
    a.destinationAlphaBlendFactor = c->da;
    a.alphaBlendOperation = c->oa;
}

/* The tolerances of a blended value: Metal does not say how the result of the blend equation is rounded. One step of
 * an 8-bit normalized target; one unit of a 16-bit float below 4 (2^-9), which is twice what rounding to it loses. */
#define BLEND_TOLERANCE_8       1
#define BLEND_TOLERANCE_F16     (1.0f / 512.0f)

/* The colours blended: four pairs of a source and a destination for each kind of target. The 8-bit ones are n/255;
 * they include a source alpha of 0 and destination alphas of 0 and 1. The float ones are held exactly by a 16-bit
 * float, go below 0 and above 1 in red, green and blue (a float target does not clamp), and keep alpha in [0, 1]. */
static const float g_blend_src8[4][4] = { { 51, 102, 153, 204 }, { 255, 0, 128, 64 }, { 10, 250, 77, 0 }, { 200, 60, 255, 128 } };
static const float g_blend_dst8[4][4] = { { 204, 153, 102, 51 }, { 30, 200, 90, 255 }, { 128, 128, 128, 128 }, { 0, 255, 13, 0 } };
static const float g_blend_srcf[4][4] = { { 0.5f, 0.25f, 0.75f, 0.5f }, { 1.25f, -0.5f, 0.125f, 1.0f }, { 0.0f, 1.0f, -0.25f, 0.25f },
                                          { 0.375f, 0.625f, 1.125f, 0.75f } };
static const float g_blend_dstf[4][4] = { { 0.25f, 0.5f, 1.0f, 0.75f }, { 0.75f, 1.25f, -0.25f, 0.25f }, { 1.0f, 1.0f, 1.0f, 1.0f },
                                          { -0.5f, 0.0f, 0.5f, 0.0f } };
static const double g_blend_color[4] = { 0.25, 0.5, 0.75, 0.625 };

static NSString *const g_dual_source =
    @"struct Dual {\n"
     "    float4 first [[color(0), index(0)]];\n"
     "    float4 second [[color(0), index(1)]];\n"
     "};\n"
     "fragment Dual fs_dual(VOut in [[stage_in]])\n"
     "{\n"
     "    Dual o;\n"
     "    o.first = in.color;\n"
     "    o.second = in.color.bgra * 0.5 + 0.25;\n"
     "    return o;\n"
     "}\n";

/*
 * A set of blend states, each with the four pairs of colours. A 64 x 32 target of 4 x 4 pixel cells: a row of four
 * cells for each state. Each cell is first filled with the destination colour by a quad drawn without blending, then
 * the source colour is drawn over it with the state. The value computed is the blend equation in real numbers of the
 * source as the shader returns it and the destination as the attachment holds it; for an 8-bit target the factors and
 * the result are in [0, 1].
 */
static bool blend_run(struct amt *t, const char *name, bool f16, bool dual, const struct blend_cfg *cfg, int ncfg, const char *what)
{
    enum { W = 64, H = 32, CS = 4, NC = 4, MAXCFG = 32 };
    const MTLPixelFormat fmt = f16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatRGBA8Unorm;
    char rec[96], note[200] = "";
    float src[NC][4], dst[NC][4];
    id<MTLRenderPipelineState> pso[MAXCFG];
    id<MTLLibrary> lib = rs_library(t, dual ? g_dual_source : nil, name);

    if (!lib || ncfg > MAXCFG)
        return false;
    id<MTLRenderPipelineState> plain = rs_pso(t, lib, @"vs_main", @"fs_color", fmt, MTLPixelFormatInvalid, MTLPixelFormatInvalid, nil, name);
    if (!plain)
        return false;
    for (int i = 0; i < ncfg; i++) {
        const struct blend_cfg c = cfg[i];

        pso[i] = rs_pso(t, lib, @"vs_main", dual ? @"fs_dual" : @"fs_color", fmt, MTLPixelFormatInvalid, MTLPixelFormatInvalid,
                        ^(MTLRenderPipelineDescriptor *pd) { blend_set(pd.colorAttachments[0], &c); }, name);
        if (!pso[i])
            return false;
    }
    id<MTLTexture> target = rs_target(t, fmt, W, H);
    NEED(target, "%s: a %d x %d %s texture", name, W, H, f16 ? "RGBA16Float" : "RGBA8Unorm");

    AMTRasterGeo *g = geo_new(W, H);
    for (int c = 0; c < NC; c++) {
        for (int j = 0; j < 4; j++) {
            src[c][j] = f16 ? g_blend_srcf[c][j] : g_blend_src8[c][j] / 255.0f;
            dst[c][j] = f16 ? g_blend_dstf[c][j] : g_blend_dst8[c][j] / 255.0f;
        }
    }
    for (int i = 0; i < ncfg; i++) {
        for (int c = 0; c < NC; c++) {
            const int x = (i / 8) * NC * CS + c * CS, y = (i % 8) * CS;

            geo_rect(g, x, y, x + CS, y + CS, 0.5, dst[c]);
            geo_rect(g, x, y, x + CS, y + CS, 0.5, src[c]);
        }
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "%s: a vertex buffer", name);
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA(0, 0, 0, 0), nil, 0, nil, 0), plain, vb, &cb, name);
    if (!enc)
        return false;
    [enc setBlendColorRed:(float)g_blend_color[0] green:(float)g_blend_color[1] blue:(float)g_blend_color[2] alpha:(float)g_blend_color[3]];
    for (int i = 0; i < ncfg * NC; i++)
        draw6(enc, i * 12);
    for (int i = 0; i < ncfg; i++) {
        [enc setRenderPipelineState:pso[i]];
        for (int c = 0; c < NC; c++)
            draw6(enc, (i * NC + c) * 12 + 6);
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, name))
        return false;

    NSData *got = amt_read(t, target, 0, 0, f16 ? 8 : 4, name);
    if (!got || got.length != (NSUInteger)(W * H * (f16 ? 8 : 4)))
        return false;
    uint8_t *want8 = SCRATCH(W * H * 4);
    float *wantf = SCRATCH(W * H * 4 * sizeof(float)), *gotf = SCRATCH(W * H * 4 * sizeof(float));
    if (f16)
        halfs_to_floats(got, gotf);
    for (int i = 0; i < ncfg; i++) {
        bool wrong = false;

        for (int c = 0; c < NC; c++) {
            const int x = (i / 8) * NC * CS + c * CS, y = (i % 8) * CS;
            double s[4], s1[4], d[4], out[4];
            uint8_t px[4];
            float pf[4];

            for (int j = 0; j < 4; j++) {
                s[j] = (double)src[c][j];
                d[j] = f16 ? (double)g_blend_dstf[c][j] : g_blend_dst8[c][j] / 255.0;
            }
            for (int j = 0; j < 4; j++)
                s1[j] = s[j == 0 ? 2 : j == 2 ? 0 : j] * 0.5 + 0.25;
            blend_model(&cfg[i], s, s1, d, g_blend_color, out);
            for (int j = 0; j < 4; j++) {
                px[j] = (uint8_t)lround(fmin(fmax(out[j], 0.0), 1.0) * 255.0);
                pf[j] = (float)out[j];
            }
            for (int yy = y; yy < y + CS; yy++) {
                for (int xx = x; xx < x + CS; xx++) {
                    memcpy(want8 + (yy * W + xx) * 4, px, 4);
                    memcpy(wantf + (yy * W + xx) * 4, pf, sizeof(pf));
                    for (int j = 0; j < 4; j++)
                        wrong |= f16 ? !(fabsf(gotf[(yy * W + xx) * 4 + j] - pf[j]) <= BLEND_TOLERANCE_F16)
                                     : abs((int)((const uint8_t *)got.bytes)[(yy * W + xx) * 4 + j] - px[j]) > BLEND_TOLERANCE_8;
                }
            }
        }
        if (wrong && !note[0])
            snprintf(note, sizeof(note), "; wrong for rgb %s, %s, %s; alpha %s, %s, %s", g_factor_name[cfg[i].srgb],
                     g_factor_name[cfg[i].drgb], g_bop_name[cfg[i].orgb], g_factor_name[cfg[i].sa], g_factor_name[cfg[i].da],
                     g_bop_name[cfg[i].oa]);
    }
    snprintf(rec, sizeof(rec), "raster.%s", name);
    if (f16)
        expect_floats(rec, gotf, wantf, W, W * H * 4, 4, BLEND_TOLERANCE_F16, "%s: %s into RGBA16Float, %d blend states with 4 pairs of "
                      "colours each, are the blend equation's result%s", name, what, ncfg, note);
    else
        expect_bytes(rec, got, want8, W, H, 4, BLEND_TOLERANCE_8, "%s: %s into RGBA8Unorm, %d blend states with 4 pairs of colours "
                     "each, are the blend equation's result%s", name, what, ncfg, note);
    return true;
}

#define SAME(f) { (f), (f), MTLBlendOperationAdd, (f), (f), MTLBlendOperationAdd }

/* Every factor that does not need a second source, as the source and the destination factor of colour and of alpha at
 * once (21 states: 15 with one factor in all four places, 6 with four different ones, so that a factor taken from
 * the wrong place shows). */
static const struct blend_cfg g_blend_factors[] = {
    SAME(MTLBlendFactorZero), SAME(MTLBlendFactorOne), SAME(MTLBlendFactorSourceColor), SAME(MTLBlendFactorOneMinusSourceColor),
    SAME(MTLBlendFactorSourceAlpha), SAME(MTLBlendFactorOneMinusSourceAlpha), SAME(MTLBlendFactorDestinationColor),
    SAME(MTLBlendFactorOneMinusDestinationColor), SAME(MTLBlendFactorDestinationAlpha), SAME(MTLBlendFactorOneMinusDestinationAlpha),
    SAME(MTLBlendFactorSourceAlphaSaturated), SAME(MTLBlendFactorBlendColor), SAME(MTLBlendFactorOneMinusBlendColor),
    SAME(MTLBlendFactorBlendAlpha), SAME(MTLBlendFactorOneMinusBlendAlpha),
    { MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendOperationAdd,
      MTLBlendFactorOne, MTLBlendFactorOneMinusSourceAlpha, MTLBlendOperationAdd },
    { MTLBlendFactorOne, MTLBlendFactorZero, MTLBlendOperationAdd, MTLBlendFactorZero, MTLBlendFactorOne, MTLBlendOperationAdd },
    { MTLBlendFactorDestinationColor, MTLBlendFactorSourceColor, MTLBlendOperationAdd,
      MTLBlendFactorOneMinusDestinationAlpha, MTLBlendFactorBlendAlpha, MTLBlendOperationAdd },
    { MTLBlendFactorBlendColor, MTLBlendFactorOneMinusDestinationColor, MTLBlendOperationAdd,
      MTLBlendFactorSourceAlphaSaturated, MTLBlendFactorDestinationAlpha, MTLBlendOperationAdd },
    { MTLBlendFactorSourceAlphaSaturated, MTLBlendFactorOne, MTLBlendOperationAdd,
      MTLBlendFactorSourceAlpha, MTLBlendFactorZero, MTLBlendOperationAdd },
    { MTLBlendFactorOneMinusBlendAlpha, MTLBlendFactorDestinationAlpha, MTLBlendOperationAdd,
      MTLBlendFactorOneMinusSourceColor, MTLBlendFactorBlendColor, MTLBlendOperationAdd },
};

/* Every operation, for colour with another one for alpha, with factors that are not one (10 states). */
#define OPS(rgb, alpha) { MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, (rgb), \
                          MTLBlendFactorOneMinusDestinationAlpha, MTLBlendFactorSourceAlpha, (alpha) }
#define OPS1(op)        { MTLBlendFactorOne, MTLBlendFactorOne, (op), MTLBlendFactorOne, MTLBlendFactorOne, (op) }
static const struct blend_cfg g_blend_ops[] = {
    OPS(MTLBlendOperationAdd, MTLBlendOperationReverseSubtract), OPS(MTLBlendOperationSubtract, MTLBlendOperationMin),
    OPS(MTLBlendOperationReverseSubtract, MTLBlendOperationMax), OPS(MTLBlendOperationMin, MTLBlendOperationAdd),
    OPS(MTLBlendOperationMax, MTLBlendOperationSubtract),
    OPS1(MTLBlendOperationAdd), OPS1(MTLBlendOperationSubtract), OPS1(MTLBlendOperationReverseSubtract), OPS1(MTLBlendOperationMin),
    OPS1(MTLBlendOperationMax),
};

/* The factors of the second source colour, which the fragment function returns as [[color(0), index(1)]]: here the
 * first one with red and blue exchanged, halved, plus a quarter. */
static const struct blend_cfg g_blend_source1[] = {
    SAME(MTLBlendFactorSource1Color), SAME(MTLBlendFactorOneMinusSource1Color), SAME(MTLBlendFactorSource1Alpha),
    SAME(MTLBlendFactorOneMinusSource1Alpha),
    { MTLBlendFactorSource1Color, MTLBlendFactorOneMinusSource1Color, MTLBlendOperationAdd,
      MTLBlendFactorSource1Alpha, MTLBlendFactorOneMinusSource1Alpha, MTLBlendOperationAdd },
    { MTLBlendFactorOne, MTLBlendFactorSource1Color, MTLBlendOperationAdd,
      MTLBlendFactorOneMinusSource1Alpha, MTLBlendFactorSource1Alpha, MTLBlendOperationSubtract },
};

#define COUNT(a) ((int)(sizeof(a) / sizeof((a)[0])))

static bool raster_blend_factors_rgba8(struct amt *t)
{
    return blend_run(t, "blend_factors_rgba8", false, false, g_blend_factors, COUNT(g_blend_factors), "the 15 blend factors of one source");
}

static bool raster_blend_factors_rgba16f(struct amt *t)
{
    return blend_run(t, "blend_factors_rgba16f", true, false, g_blend_factors, COUNT(g_blend_factors), "the 15 blend factors of one source");
}

static bool raster_blend_ops_rgba8(struct amt *t)
{
    return blend_run(t, "blend_ops_rgba8", false, false, g_blend_ops, COUNT(g_blend_ops), "the 5 blend operations, for colour and for alpha,");
}

static bool raster_blend_ops_rgba16f(struct amt *t)
{
    return blend_run(t, "blend_ops_rgba16f", true, false, g_blend_ops, COUNT(g_blend_ops), "the 5 blend operations, for colour and for alpha,");
}

static bool raster_blend_source1(struct amt *t)
{
    return blend_run(t, "blend_source1", false, true, g_blend_source1, COUNT(g_blend_source1), "the 4 blend factors of a second source colour");
}

static double srgb_encode(double l)
{
    return l <= 0.0031308 ? 12.92 * l : 1.055 * pow(l, 1.0 / 2.4) - 0.055;
}

static double srgb_decode(double e)
{
    return e <= 0.04045 ? e / 12.92 : pow((e + 0.055) / 1.055, 2.4);
}

/*
 * Blending into an sRGB target: the attachment holds encoded values, the blend is of linear ones. RGBA8Unorm_sRGB,
 * four 4 x 4 pixel cells; the clear colour is the linear value of the bytes 40, 128, 220 and an alpha of 51/255.
 *   0  nothing drawn: the clear colour, exactly those bytes
 *   1  the linear value of the bytes 10, 100, 250 drawn without blending: exactly those bytes
 *   2  1, 0, 0.5 with alpha 0.5 blended over the clear colour (sourceAlpha, oneMinusSourceAlpha)
 *   3  white with alpha 0.5 blended over black: half in linear terms, which is 188 encoded (128 if the blend were of
 *      the encoded values)
 * The blended cells within 1 of 255, the other two exactly: a value that is the decoding of a byte encodes to it.
 */
static bool raster_blend_srgb(struct amt *t)
{
    enum { W = 16, H = 4, CS = 4 };
    static const struct blend_cfg over = { MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendOperationAdd,
                                           MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendOperationAdd };
    const MTLPixelFormat fmt = MTLPixelFormatRGBA8Unorm_sRGB;
    const float clear[4] = { (float)srgb_decode(40 / 255.0), (float)srgb_decode(128 / 255.0), (float)srgb_decode(220 / 255.0), 51 / 255.0f };
    const float plain_c[4] = { (float)srgb_decode(10 / 255.0), (float)srgb_decode(100 / 255.0), (float)srgb_decode(250 / 255.0), 153 / 255.0f };
    id<MTLLibrary> lib = rs_library(t, nil, "blend_srgb");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> plain = rs_pso(t, lib, @"vs_main", @"fs_color", fmt, MTLPixelFormatInvalid, MTLPixelFormatInvalid, nil, "blend_srgb");
    id<MTLRenderPipelineState> blend = rs_pso(t, lib, @"vs_main", @"fs_color", fmt, MTLPixelFormatInvalid, MTLPixelFormatInvalid,
                                              ^(MTLRenderPipelineDescriptor *pd) { blend_set(pd.colorAttachments[0], &over); }, "blend_srgb");
    if (!plain || !blend)
        return false;
    id<MTLTexture> target = rs_target(t, fmt, W, H);
    NEED(target, "blend_srgb: a %d x %d RGBA8Unorm_sRGB texture", W, H);

    AMTRasterGeo *g = geo_new(W, H);
    geo_rect(g, CS, 0, 2 * CS, H, 0.5, plain_c);
    geo_rect(g, 3 * CS, 0, 4 * CS, H, 0.5, RGBA(0, 0, 0, 1));
    geo_rect(g, 2 * CS, 0, 3 * CS, H, 0.5, RGBA(1, 0, 0.5, 0.5));
    geo_rect(g, 3 * CS, 0, 4 * CS, H, 0.5, RGBA(1, 1, 1, 0.5));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "blend_srgb: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, clear, nil, 0, nil, 0), plain, vb, &cb, "blend_srgb");
    if (!enc)
        return false;
    draw6(enc, 0);
    draw6(enc, 6);
    [enc setRenderPipelineState:blend];
    draw6(enc, 12);
    draw6(enc, 18);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "blend_srgb"))
        return false;

    uint8_t want[W * H * 4];
    uint8_t c2[4], c3[4];
    for (int j = 0; j < 3; j++) {
        const double s2 = j == 0 ? 1.0 : j == 1 ? 0.0 : 0.5, d2 = srgb_decode((j == 0 ? 40 : j == 1 ? 128 : 220) / 255.0);

        c2[j] = (uint8_t)lround(srgb_encode(s2 * 0.5 + d2 * 0.5) * 255.0);
        c3[j] = (uint8_t)lround(srgb_encode(0.5) * 255.0);
    }
    c2[3] = (uint8_t)lround((0.5 * 0.5 + (51 / 255.0) * 0.5) * 255.0);
    c3[3] = (uint8_t)lround((0.5 * 0.5 + 1.0 * 0.5) * 255.0);
    fill(want, W, 4, 0, 0, CS, H, (const uint8_t[4]){ 40, 128, 220, 51 });
    fill(want, W, 4, CS, 0, 2 * CS, H, (const uint8_t[4]){ 10, 100, 250, 153 });
    fill(want, W, 4, 2 * CS, 0, 3 * CS, H, c2);
    fill(want, W, 4, 3 * CS, 0, 4 * CS, H, c3);
    NSData *got = amt_read(t, target, 0, 0, 4, "blend_srgb");
    if (!got || got.length != sizeof(want))
        return false;
    expect_bytes("raster.blend_srgb", got, want, W, H, 4, BLEND_TOLERANCE_8, "blend_srgb: a blend into RGBA8Unorm_sRGB is of the linear "
                 "values (white at alpha 0.5 over black reads %u, computed %u; a blend of the encoded values would give 128)",
                 ((const uint8_t *)got.bytes)[3 * CS * 4], c3[0]);
    /* the first two cells of each row, exactly */
    uint8_t got01[2 * CS * H * 4], want01[2 * CS * H * 4];
    for (int y = 0; y < H; y++) {
        memcpy(got01 + y * 2 * CS * 4, (const uint8_t *)got.bytes + y * W * 4, 2 * CS * 4);
        memcpy(want01 + y * 2 * CS * 4, want + y * W * 4, 2 * CS * 4);
    }
    expect_bytes("raster.blend_srgb.unblended", [NSData dataWithBytes:got01 length:sizeof(got01)], want01, 2 * CS, H, 4, 0,
                 "blend_srgb: a clear colour and a colour drawn without blending that are the linear values of bytes read back as "
                 "those bytes");
    return true;
}

/*
 * The colour write mask. RGBA8Unorm, cleared to 240, 30, 90, 60; a column of 4 x 4 pixel cells for each of 8 masks
 * (none, each channel, red and blue, green and alpha, all); 51, 102, 153, 204 is drawn in the top row without
 * blending (exact) and in the bottom row added to what is there (one, one; within 1 of 255): a channel the mask leaves
 * out keeps the clear colour. Then BGRA8Unorm with two masks: the mask is of the channels, not of the bytes.
 */
static bool raster_write_mask(struct amt *t)
{
    enum { W = 32, H = 8, CS = 4, N = 8 };
    static const MTLColorWriteMask masks[N] = {
        MTLColorWriteMaskNone, MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue, MTLColorWriteMaskAlpha,
        MTLColorWriteMaskRed | MTLColorWriteMaskBlue, MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha, MTLColorWriteMaskAll,
    };
    static const MTLColorWriteMask bit[4] = { MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue, MTLColorWriteMaskAlpha };
    static const struct blend_cfg add = { MTLBlendFactorOne, MTLBlendFactorOne, MTLBlendOperationAdd,
                                          MTLBlendFactorOne, MTLBlendFactorOne, MTLBlendOperationAdd };
    static const uint8_t s[4] = { 51, 102, 153, 204 }, d[4] = { 240, 30, 90, 60 };
    id<MTLRenderPipelineState> pso[2][N], bgra[2];
    id<MTLLibrary> lib = rs_library(t, nil, "write_mask");

    if (!lib)
        return false;
    for (int b = 0; b < 2; b++) {
        for (int i = 0; i < N; i++) {
            const MTLColorWriteMask m = masks[i];

            pso[b][i] = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid, MTLPixelFormatInvalid,
                               ^(MTLRenderPipelineDescriptor *pd) {
                                   if (b)
                                       blend_set(pd.colorAttachments[0], &add);
                                   pd.colorAttachments[0].writeMask = m;
                               }, "write_mask");
            if (!pso[b][i])
                return false;
        }
        const MTLColorWriteMask m = b ? MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha : MTLColorWriteMaskRed;

        bgra[b] = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatBGRA8Unorm, MTLPixelFormatInvalid, MTLPixelFormatInvalid,
                         ^(MTLRenderPipelineDescriptor *pd) { pd.colorAttachments[0].writeMask = m; }, "write_mask");
        if (!bgra[b])
            return false;
    }
    id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), target2 = rs_target(t, MTLPixelFormatBGRA8Unorm, 2 * CS, CS);
    NEED(target && target2, "write_mask: a %d x %d RGBA8Unorm texture and a %d x %d BGRA8Unorm one", W, H, 2 * CS, CS);

    AMTRasterGeo *g = geo_new(W, H), *g2 = geo_new(2 * CS, CS);
    for (int b = 0; b < 2; b++)
        for (int i = 0; i < N; i++)
            geo_rect(g, i * CS, b * CS, (i + 1) * CS, (b + 1) * CS, 0.5, RGBA8(s[0], s[1], s[2], s[3]));
    geo_rect(g2, 0, 0, CS, CS, 0.5, RGBA8(s[0], s[1], s[2], s[3]));
    geo_rect(g2, CS, 0, 2 * CS, CS, 0.5, RGBA8(s[0], s[1], s[2], s[3]));
    id<MTLBuffer> vb = geo_buffer(t, g), vb2 = geo_buffer(t, g2);
    NEED(vb && vb2, "write_mask: two vertex buffers");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA8(d[0], d[1], d[2], d[3]), nil, 0, nil, 0), nil, vb, &cb, "write_mask");
    if (!enc)
        return false;
    for (int b = 0; b < 2; b++) {
        for (int i = 0; i < N; i++) {
            [enc setRenderPipelineState:pso[b][i]];
            draw6(enc, (b * N + i) * 6);
        }
    }
    [enc endEncoding];
    enc = rs_begin(t, rs_pass(target2, RGBA8(d[0], d[1], d[2], d[3]), nil, 0, nil, 0), nil, vb2, &cb, "write_mask");
    if (!enc)
        return false;
    for (int b = 0; b < 2; b++) {
        [enc setRenderPipelineState:bgra[b]];
        draw6(enc, b * 6);
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "write_mask"))
        return false;

    uint8_t want[W * H * 4], want2[2 * CS * CS * 4];
    for (int b = 0; b < 2; b++) {
        for (int i = 0; i < N; i++) {
            uint8_t px[4];

            for (int j = 0; j < 4; j++)
                px[j] = !(masks[i] & bit[j]) ? d[j] : b ? (uint8_t)MIN(s[j] + d[j], 255) : s[j];
            fill(want, W, 4, i * CS, b * CS, (i + 1) * CS, (b + 1) * CS, px);
        }
    }
    /* BGRA8Unorm: the bytes are blue, green, red, alpha */
    fill(want2, 2 * CS, 4, 0, 0, CS, CS, (const uint8_t[4]){ d[2], d[1], s[0], d[3] });
    fill(want2, 2 * CS, 4, CS, 0, 2 * CS, CS, (const uint8_t[4]){ d[2], s[1], d[0], s[3] });
    NSData *got = amt_read(t, target, 0, 0, 4, "write_mask");
    if (!got || got.length != sizeof(want))
        return false;
    expect_bytes("raster.write_mask.plain", [got subdataWithRange:NSMakeRange(0, W * CS * 4)], want, W, CS, 4, 0,
                 "write_mask: a quad drawn with each of 8 colour write masks changes the channels of the mask and no other");
    expect_bytes("raster.write_mask.blended", [got subdataWithRange:NSMakeRange(W * CS * 4, W * CS * 4)], want + W * CS * 4, W, CS, 4,
                 BLEND_TOLERANCE_8, "write_mask: the same with blending (one, one, add)");
    expect_bytes("raster.write_mask.bgra", amt_read(t, target2, 0, 0, 4, "write_mask"), want2, 2 * CS, CS, 4, 0,
                 "write_mask: on BGRA8Unorm the mask red changes the third byte, and green with alpha the second and the fourth");
    return true;
}

/* --- 4. culling and winding ------------------------------------------------------------------------------------ */

/*
 * Every cull mode with both front-facing windings, for a quad whose triangles are clockwise and one whose triangles
 * are counterclockwise (as the picture shows them: y down, x to the right). A row of 4 x 4 pixel cells for each cull
 * mode; in it clockwise then counterclockwise quads with winding clockwise, then both with winding counterclockwise.
 * A triangle is a front face when its order is the front-facing winding; it is drawn unless its face is culled.
 */
static bool raster_cull(struct amt *t)
{
    enum { W = 16, H = 16, CS = 4 };
    static const char *const cull_name[3] = { "none", "front", "back" };
    id<MTLLibrary> lib = rs_library(t, nil, "cull");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "cull");
    if (!pso)
        return false;
    id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    NEED(target, "cull: a %d x %d RGBA8Unorm texture", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    for (int cull = 0; cull < 3; cull++) {
        for (int k = 0; k < 4; k++) {
            if (k & 1)
                geo_rect_ccw(g, k * CS, cull * CS, (k + 1) * CS, (cull + 1) * CS, 0.5, RGBA8(100 + 70 * cull, 60 * k, 255, 255));
            else
                geo_rect(g, k * CS, cull * CS, (k + 1) * CS, (cull + 1) * CS, 0.5, RGBA8(100 + 70 * cull, 60 * k, 255, 255));
        }
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "cull: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA8(10, 20, 30, 255), nil, 0, nil, 0), pso, vb, &cb, "cull");
    if (!enc)
        return false;
    for (int cull = 0; cull < 3; cull++) {
        [enc setCullMode:(MTLCullMode)cull];
        for (int k = 0; k < 4; k++) {
            [enc setFrontFacingWinding:(k & 2) ? MTLWindingCounterClockwise : MTLWindingClockwise];
            draw6(enc, (cull * 4 + k) * 6);
        }
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "cull"))
        return false;

    uint8_t want[W * H * 4];
    char note[96] = "";
    NSData *got = amt_read(t, target, 0, 0, 4, "cull");
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 10, 20, 30, 255 });
    for (int cull = 0; cull < 3; cull++) {
        for (int k = 0; k < 4; k++) {
            const bool ccw = k & 1, winding_ccw = k & 2, front = ccw == winding_ccw;
            const bool drawn = cull == MTLCullModeNone || (cull == MTLCullModeFront && !front) || (cull == MTLCullModeBack && front);

            if (drawn)
                fill(want, W, 4, k * CS, cull * CS, (k + 1) * CS, (cull + 1) * CS,
                     (const uint8_t[4]){ (uint8_t)(100 + 70 * cull), (uint8_t)(60 * k), 255, 255 });
            if (got && got.length == sizeof(want) && !note[0] &&
                memcmp((const uint8_t *)got.bytes + (cull * CS * W + k * CS) * 4, want + (cull * CS * W + k * CS) * 4, 4))
                snprintf(note, sizeof(note), "; wrong for cull %s, winding %s, a %s quad", cull_name[cull],
                         winding_ccw ? "counterclockwise" : "clockwise", ccw ? "counterclockwise" : "clockwise");
        }
    }
    expect_bytes("raster.cull", got, want, W, H, 4, 0, "cull: clockwise and counterclockwise quads with each of the 3 cull modes and "
                 "both front-facing windings are drawn unless their face is culled%s", note);
    return true;
}

/* [[front_facing]] in the fragment function: green for a front face, red for a back face, nothing culled; a
 * clockwise and a counterclockwise quad with each front-facing winding. */
static bool raster_front_facing(struct amt *t)
{
    enum { W = 16, H = 4, CS = 4 };
    id<MTLLibrary> lib = rs_library(t,
        @"fragment float4 fs_facing(VOut in [[stage_in]], bool front [[front_facing]])\n"
         "{\n"
         "    return front ? float4(0.0, 1.0, in.color.b, 1.0) : float4(1.0, 0.0, in.color.b, 1.0);\n"
         "}\n", "front_facing");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_facing", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "front_facing");
    if (!pso)
        return false;
    id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    NEED(target, "front_facing: a %d x %d RGBA8Unorm texture", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    for (int k = 0; k < 4; k++) {
        if (k & 1)
            geo_rect_ccw(g, k * CS, 0, (k + 1) * CS, CS, 0.5, RGBA8(0, 0, 50 * k, 255));
        else
            geo_rect(g, k * CS, 0, (k + 1) * CS, CS, 0.5, RGBA8(0, 0, 50 * k, 255));
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "front_facing: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA8(10, 20, 30, 255), nil, 0, nil, 0), pso, vb, &cb, "front_facing");
    if (!enc)
        return false;
    [enc setCullMode:MTLCullModeNone];
    for (int k = 0; k < 4; k++) {
        [enc setFrontFacingWinding:(k & 2) ? MTLWindingCounterClockwise : MTLWindingClockwise];
        draw6(enc, k * 6);
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "front_facing"))
        return false;
    uint8_t want[W * H * 4];
    for (int k = 0; k < 4; k++) {
        const bool front = !(k & 1) == !(k & 2);

        fill(want, W, 4, k * CS, 0, (k + 1) * CS, CS, front ? (const uint8_t[4]){ 0, 255, (uint8_t)(50 * k), 255 }
                                                             : (const uint8_t[4]){ 255, 0, (uint8_t)(50 * k), 255 });
    }
    expect_bytes("raster.front_facing", amt_read(t, target, 0, 0, 4, "front_facing"), want, W, H, 4, 0,
                 "front_facing: [[front_facing]] is true for a quad whose order is the front-facing winding and false for the other");
    return true;
}

static double segment_distance(double px, double py, double ax, double ay, double bx, double by)
{
    const double dx = bx - ax, dy = by - ay;
    const double u = fmin(fmax(((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy), 0.0), 1.0);

    return hypot(px - (ax + u * dx), py - (ay + u * dy));
}

/*
 * setTriangleFillMode: lines. A triangle with its corners at the centres of pixels 4,4, 27,8 and 10,27 of a 32 x 32
 * target. Which pixels a line touches is not looked at here; only that the outline is there and nothing else is:
 *   no pixel whose centre is more than 1.5 pixels from all three edges is drawn (the inside is not filled);
 *   at 9 points along each edge (a tenth to nine tenths of it) a pixel is drawn within one pixel of the point.
 * Recorded: how many far pixels were drawn and how many of the 27 points have nothing drawn near them (both 0).
 */
static bool raster_fill_lines(struct amt *t)
{
    enum { W = 32, H = 32 };
    static const double v[3][2] = { { 4.5, 4.5 }, { 27.5, 8.5 }, { 10.5, 27.5 } };
    id<MTLLibrary> lib = rs_library(t, nil, "fill_lines");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "fill_lines");
    if (!pso)
        return false;
    id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    NEED(target, "fill_lines: a %d x %d RGBA8Unorm texture", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    geo_tri(g, v[0][0], v[0][1], v[1][0], v[1][1], v[2][0], v[2][1], 0.5, RGBA8(255, 255, 255, 255));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "fill_lines: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA8(0, 0, 0, 255), nil, 0, nil, 0), pso, vb, &cb, "fill_lines");
    if (!enc)
        return false;
    [enc setTriangleFillMode:MTLTriangleFillModeLines];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "fill_lines"))
        return false;

    NSData *got = amt_read(t, target, 0, 0, 4, "fill_lines");
    if (!got || got.length != W * H * 4)
        return false;
    const uint8_t *p = got.bytes;
    int far_drawn = 0, inside_drawn = 0, missed = 0, other = 0, drawn = 0;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            const uint8_t *px = p + (y * W + x) * 4;
            const bool white = px[0] == 255 && px[1] == 255 && px[2] == 255 && px[3] == 255;
            const bool black = px[0] == 0 && px[1] == 0 && px[2] == 0 && px[3] == 255;
            double dist = 1e9, e[3];

            for (int k = 0; k < 3; k++) {
                const double *a = v[k], *b = v[(k + 1) % 3];

                dist = fmin(dist, segment_distance(x + 0.5, y + 0.5, a[0], a[1], b[0], b[1]));
                e[k] = (b[0] - a[0]) * (y + 0.5 - a[1]) - (b[1] - a[1]) * (x + 0.5 - a[0]);
            }
            other += !white && !black;
            drawn += white;
            if (dist > 1.5 && !black) {
                far_drawn++;
                inside_drawn += e[0] > 0 && e[1] > 0 && e[2] > 0;
            }
        }
    }
    for (int k = 0; k < 3; k++) {
        for (int i = 1; i < 10; i++) {
            const double qx = v[k][0] + (v[(k + 1) % 3][0] - v[k][0]) * i / 10.0, qy = v[k][1] + (v[(k + 1) % 3][1] - v[k][1]) * i / 10.0;
            bool near = false;

            for (int y = (int)floor(qy) - 1; y <= (int)floor(qy) + 1; y++)
                for (int x = (int)floor(qx) - 1; x <= (int)floor(qx) + 1; x++)
                    near |= x >= 0 && y >= 0 && x < W && y < H && p[(y * W + x) * 4] == 255 && hypot(x + 0.5 - qx, y + 0.5 - qy) <= 1.0;
            missed += !near;
        }
    }
    CHECK(!far_drawn && !other, "fill_lines: a triangle drawn with fill mode lines is not filled: no pixel farther than 1.5 pixels from "
          "its edges is drawn (%d are, %d of them inside it; %d pixels are neither the line's colour nor the clear colour)",
          far_drawn, inside_drawn, other);
    CHECK(!missed, "fill_lines: its outline is drawn: at each of 27 points along the three edges a pixel within one pixel is drawn "
          "(%d points have none; %d pixels drawn in all)", missed, drawn);
    amt_record("raster.fill_lines", 'B', 0, (const uint8_t[3]){ (uint8_t)MIN(far_drawn, 255), (uint8_t)MIN(other, 255), (uint8_t)missed }, 3);
    return true;
}

/* --- 5. viewports and scissors ------------------------------------------------------------------------------- */

/*
 * Viewports, on a 32 x 32 target; the quads are given in normalized device coordinates here.
 *   a  viewport 8,4 16 x 8, the quad -1..1: exactly the viewport's pixels
 *   b  viewport 0,16 16 x 16, the quad -0.5..0.5: the middle half of it each way, 4..12 by 20..28
 *   c  viewport 20,20 8 x 8, the quad -2..2: clipped to the clip volume, so the viewport's pixels and no more
 */
static bool raster_viewport(struct amt *t)
{
    enum { W = 32, H = 32 };
    id<MTLLibrary> lib = rs_library(t, nil, "viewport");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "viewport");
    if (!pso)
        return false;
    id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    NEED(target, "viewport: a %d x %d RGBA8Unorm texture", W, H);
    /* (a target of 2 x 2 "pixels" makes the pixel coordinates 0..2 the device coordinates -1..1) */
    AMTRasterGeo *g = geo_new(2, 2);
    geo_rect(g, 0, 0, 2, 2, 0.5, RGBA8(255, 0, 0, 255));
    geo_rect(g, 0.5, 0.5, 1.5, 1.5, 0.5, RGBA8(0, 255, 0, 255));
    geo_rect(g, -1, -1, 3, 3, 0.5, RGBA8(0, 0, 255, 255));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "viewport: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA8(10, 20, 30, 255), nil, 0, nil, 0), pso, vb, &cb, "viewport");
    if (!enc)
        return false;
    [enc setViewport:(MTLViewport){ 8, 4, 16, 8, 0, 1 }];
    draw6(enc, 0);
    [enc setViewport:(MTLViewport){ 0, 16, 16, 16, 0, 1 }];
    draw6(enc, 6);
    [enc setViewport:(MTLViewport){ 20, 20, 8, 8, 0, 1 }];
    draw6(enc, 12);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "viewport"))
        return false;
    uint8_t want[W * H * 4];
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 10, 20, 30, 255 });
    fill(want, W, 4, 8, 4, 24, 12, (const uint8_t[4]){ 255, 0, 0, 255 });
    fill(want, W, 4, 4, 20, 12, 28, (const uint8_t[4]){ 0, 255, 0, 255 });
    fill(want, W, 4, 20, 20, 28, 28, (const uint8_t[4]){ 0, 0, 255, 255 });
    expect_bytes("raster.viewport", amt_read(t, target, 0, 0, 4, "viewport"), want, W, H, 4, 0,
                 "viewport: three viewports that are parts of the target, changed between the draws of one pass: a quad of the whole "
                 "clip space covers the viewport, one of half of it the middle, and one larger than it no more than the viewport");
    return true;
}

/*
 * A viewport whose depth range is not 0 to 1: the depth written is znear + z * (zfar - znear). Four 4 x 4 pixel cells,
 * depth always and written: z 0.25, 0.5 and 0.75 with the range 0.25..0.75 (0.375, 0.5, 0.625) and z 0.5 with the
 * range 0.5..1 (0.75). All of these are exact in binary whichever way the sum is written.
 */
static bool raster_viewport_depth(struct amt *t)
{
    enum { W = 16, H = 4, CS = 4 };
    static const double z[4] = { 0.25, 0.5, 0.75, 0.5 }, zn[4] = { 0.25, 0.25, 0.25, 0.5 }, zf[4] = { 0.75, 0.75, 0.75, 1.0 };
    id<MTLLibrary> lib = rs_library(t, nil, "viewport_depth");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float,
                                            MTLPixelFormatInvalid, nil, "viewport_depth");
    id<MTLDepthStencilState> ds = rs_ds(t, MTLCompareFunctionAlways, true, NULL, NULL, "viewport_depth");
    if (!pso || !ds)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), depth = rs_target(t, MTLPixelFormatDepth32Float, W, H);
    NEED(color && depth, "viewport_depth: a %d x %d RGBA8Unorm texture and a Depth32Float one", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    for (int i = 0; i < 4; i++)
        geo_rect(g, i * CS, 0, (i + 1) * CS, H, z[i], RGBA8(60 * i, 255, 0, 255));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "viewport_depth: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(color, RGBA8(0, 0, 0, 255), depth, 1.0, nil, 0), pso, vb, &cb, "viewport_depth");
    if (!enc)
        return false;
    [enc setDepthStencilState:ds];
    for (int i = 0; i < 4; i++) {
        [enc setViewport:(MTLViewport){ 0, 0, W, H, zn[i], zf[i] }];
        draw6(enc, i * 6);
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "viewport_depth"))
        return false;
    float want_z[W * H];
    for (int i = 0; i < 4; i++)
        fill_f(want_z, W, i * CS, 0, (i + 1) * CS, H, (float)(zn[i] + z[i] * (zf[i] - zn[i])));
    NSData *zd = amt_read(t, depth, 0, 0, 4, "viewport_depth");
    expect_floats("raster.viewport_depth", zd.bytes, want_z, W, W * H, 1, 0, "viewport_depth: with a viewport whose depth range is "
                  "0.25..0.75 a z of 0.25, 0.5 and 0.75 is written as 0.375, 0.5 and 0.625, and with 0.5..1 a z of 0.5 as 0.75");
    return true;
}

/*
 * Scissor rectangles, on a 32 x 32 target, each cutting a quad that covers the whole target:
 *   a  5,3 7 x 9
 *   b  16,16 16 x 16, to the target's corner
 *   c  20,2 6 x 5 with the viewport 18,0 12 x 8: the quad covers the viewport, the scissor cuts that
 * then, the scissor and the viewport set back to the whole target, a quad over 1..4 by 26..30.
 */
static bool raster_scissor(struct amt *t)
{
    enum { W = 32, H = 32 };
    id<MTLLibrary> lib = rs_library(t, nil, "scissor");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "scissor");
    if (!pso)
        return false;
    id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    NEED(target, "scissor: a %d x %d RGBA8Unorm texture", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    geo_rect(g, 0, 0, W, H, 0.5, RGBA8(255, 0, 0, 255));
    geo_rect(g, 0, 0, W, H, 0.5, RGBA8(0, 255, 0, 255));
    geo_rect(g, 0, 0, W, H, 0.5, RGBA8(0, 0, 255, 255));
    geo_rect(g, 1, 26, 4, 30, 0.5, RGBA8(255, 255, 0, 255));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "scissor: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA8(10, 20, 30, 255), nil, 0, nil, 0), pso, vb, &cb, "scissor");
    if (!enc)
        return false;
    [enc setScissorRect:(MTLScissorRect){ 5, 3, 7, 9 }];
    draw6(enc, 0);
    [enc setScissorRect:(MTLScissorRect){ 16, 16, 16, 16 }];
    draw6(enc, 6);
    [enc setViewport:(MTLViewport){ 18, 0, 12, 8, 0, 1 }];
    [enc setScissorRect:(MTLScissorRect){ 20, 2, 6, 5 }];
    draw6(enc, 12);
    [enc setViewport:(MTLViewport){ 0, 0, W, H, 0, 1 }];
    [enc setScissorRect:(MTLScissorRect){ 0, 0, W, H }];
    draw6(enc, 18);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "scissor"))
        return false;
    uint8_t want[W * H * 4];
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 10, 20, 30, 255 });
    fill(want, W, 4, 5, 3, 12, 12, (const uint8_t[4]){ 255, 0, 0, 255 });
    fill(want, W, 4, 16, 16, 32, 32, (const uint8_t[4]){ 0, 255, 0, 255 });
    fill(want, W, 4, 20, 2, 26, 7, (const uint8_t[4]){ 0, 0, 255, 255 });
    fill(want, W, 4, 1, 26, 4, 30, (const uint8_t[4]){ 255, 255, 0, 255 });
    expect_bytes("raster.scissor", amt_read(t, target, 0, 0, 4, "scissor"), want, W, H, 4, 0,
                 "scissor: a quad over the whole target is cut to the scissor rectangle, three rectangles in one pass, one of them "
                 "with a viewport changed as well; then both set back to the whole target");
    return true;
}

/*
 * [[position]] in the fragment function: x and y are the pixel's centre in pixels from the top left of the target
 * (x + 0.5, y + 0.5), z the depth, w the reciprocal of the clip-space w. A quad over 2..14 by 3..12 of a 16 x 16
 * RGBA16Float target at z 0.25, given with w = 2 (so clip-space x, y and z are doubled): the fragment function returns
 * its position. All of x + 0.5, y + 0.5, 0.25 and 0.5 are held exactly by a 16-bit float.
 */
static bool raster_frag_position(struct amt *t)
{
    enum { W = 16, H = 16 };
    id<MTLLibrary> lib = rs_library(t,
        @"fragment float4 fs_position(VOut in [[stage_in]])\n"
         "{\n"
         "    return in.position;\n"
         "}\n", "frag_position");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_position", MTLPixelFormatRGBA16Float, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "frag_position");
    if (!pso)
        return false;
    id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA16Float, W, H);
    NEED(target, "frag_position: a %d x %d RGBA16Float texture", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    geo_rect(g, 2, 3, 14, 12, 0.25, RGBA(0, 0, 0, 0));
    for (int i = 0; i < g->n; i++) {
        g->v[i].x *= 2;
        g->v[i].y *= 2;
        g->v[i].z *= 2;
        g->v[i].w = 2;
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "frag_position: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA(0, 0, 0, 0), nil, 0, nil, 0), pso, vb, &cb, "frag_position");
    if (!enc)
        return false;
    draw6(enc, 0);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "frag_position"))
        return false;
    float want[W * H * 4], got[W * H * 4];
    NSData *data = amt_read(t, target, 0, 0, 8, "frag_position");
    if (!data || data.length != W * H * 8)
        return false;
    halfs_to_floats(data, got);
    memset(want, 0, sizeof(want));
    for (int y = 3; y < 12; y++)
        for (int x = 2; x < 14; x++)
            memcpy(want + (y * W + x) * 4, (const float[4]){ x + 0.5f, y + 0.5f, 0.25f, 0.5f }, 4 * sizeof(float));
    expect_floats("raster.frag_position", got, want, W, W * H * 4, 4, 0, "frag_position: [[position]] in the fragment function is the "
                  "pixel's centre from the top left (x + 0.5, y + 0.5), the depth, and 1/w");
    return true;
}

/* --- 6. several colour attachments ---------------------------------------------------------------------------- */

/* A pixel of a format from four numbers, as Metal converts a colour to it (a normalized value to the nearest step,
 * an integer or a float as it is): the bytes into out, and how many. 0 for a format this does not know. */
static int px_encode(MTLPixelFormat f, const double v[4], uint8_t out[16])
{
    int n = 0, ch = 4;
    enum { UNORM8, UNORM16, HALF, FLOAT, U8, U16, U32, S8, S16, S32 } kind;
    double c[4] = { v[0], v[1], v[2], v[3] };

    switch (f) {
    case MTLPixelFormatR8Unorm:         kind = UNORM8; ch = 1; break;
    case MTLPixelFormatRG8Unorm:        kind = UNORM8; ch = 2; break;
    case MTLPixelFormatRGBA8Unorm:      kind = UNORM8; break;
    case MTLPixelFormatBGRA8Unorm:      kind = UNORM8; c[0] = v[2]; c[2] = v[0]; break;
    case MTLPixelFormatRGBA8Unorm_sRGB:
        kind = UNORM8;
        for (int i = 0; i < 3; i++)
            c[i] = v[i] <= 0.0031308 ? 12.92 * v[i] : 1.055 * pow(v[i], 1.0 / 2.4) - 0.055;
        break;
    case MTLPixelFormatRGBA16Unorm:     kind = UNORM16; break;
    case MTLPixelFormatRG16Float:       kind = HALF; ch = 2; break;
    case MTLPixelFormatRGBA16Float:     kind = HALF; break;
    case MTLPixelFormatR32Float:        kind = FLOAT; ch = 1; break;
    case MTLPixelFormatRGBA32Float:     kind = FLOAT; break;
    case MTLPixelFormatRGBA8Uint:       kind = U8; break;
    case MTLPixelFormatR16Uint:         kind = U16; ch = 1; break;
    case MTLPixelFormatRGBA16Uint:      kind = U16; break;
    case MTLPixelFormatR32Uint:         kind = U32; ch = 1; break;
    case MTLPixelFormatRGBA32Uint:      kind = U32; break;
    case MTLPixelFormatRGBA8Sint:       kind = S8; break;
    case MTLPixelFormatRGBA16Sint:      kind = S16; break;
    case MTLPixelFormatRGBA32Sint:      kind = S32; break;
    default:                            return 0;
    }
    for (int i = 0; i < ch; i++) {
        switch (kind) {
        case UNORM8:    out[n++] = (uint8_t)lround(fmin(fmax(c[i], 0.0), 1.0) * 255.0); break;
        case UNORM16:   { const uint16_t x = (uint16_t)lround(fmin(fmax(c[i], 0.0), 1.0) * 65535.0); memcpy(out + n, &x, 2); n += 2; break; }
        case HALF:      { const uint16_t x = float_to_half((float)c[i]); memcpy(out + n, &x, 2); n += 2; break; }
        case FLOAT:     { const float x = (float)c[i]; memcpy(out + n, &x, 4); n += 4; break; }
        case U8:        out[n++] = (uint8_t)c[i]; break;
        case U16:       { const uint16_t x = (uint16_t)c[i]; memcpy(out + n, &x, 2); n += 2; break; }
        case U32:       { const uint32_t x = (uint32_t)c[i]; memcpy(out + n, &x, 4); n += 4; break; }
        case S8:        out[n++] = (uint8_t)(int8_t)c[i]; break;
        case S16:       { const int16_t x = (int16_t)c[i]; memcpy(out + n, &x, 2); n += 2; break; }
        case S32:       { const int32_t x = (int32_t)c[i]; memcpy(out + n, &x, 4); n += 4; break; }
        }
    }
    return n;
}

/* The attachments of the tests with several: the format, the type the fragment function returns for it, what it
 * returns (as source and as numbers), and the clear colour. */
static const struct mrt_att {
    MTLPixelFormat format;
    const char *name, *type, *value;
    double draw[4], clear[4];
} g_mrt[8] = {
    { MTLPixelFormatRGBA8Unorm, "RGBA8Unorm", "float4", "float4(0.2, 0.4, 0.6, 0.8)", { 0.2, 0.4, 0.6, 0.8 }, { 0.8, 0.6, 0.4, 0.2 } },
    { MTLPixelFormatRG16Float, "RG16Float", "float4", "float4(1.5, -0.25, 0.0, 1.0)", { 1.5, -0.25, 0, 1 }, { 0.5, 2.0, 0, 0 } },
    { MTLPixelFormatR32Uint, "R32Uint", "uint4", "uint4(0xdeadbeefu, 0u, 0u, 1u)", { 3735928559.0, 0, 0, 1 }, { 123456789.0, 0, 0, 0 } },
    { MTLPixelFormatBGRA8Unorm, "BGRA8Unorm", "float4", "float4(1.0, 0.4, 0.2, 0.6)", { 1.0, 0.4, 0.2, 0.6 }, { 0.2, 0.6, 1.0, 0.4 } },
    { MTLPixelFormatRGBA16Float, "RGBA16Float", "float4", "float4(0.5, 2.0, -1.0, 4.0)", { 0.5, 2.0, -1.0, 4.0 }, { -0.5, 0.25, 8.0, 1.0 } },
    { MTLPixelFormatR8Unorm, "R8Unorm", "float4", "float4(0.6, 0.0, 0.0, 1.0)", { 0.6, 0, 0, 1 }, { 0.4, 0, 0, 0 } },
    { MTLPixelFormatRGBA8Sint, "RGBA8Sint", "int4", "int4(-128, 127, -1, 5)", { -128, 127, -1, 5 }, { -7, 100, 0, -100 } },
    { MTLPixelFormatRG8Unorm, "RG8Unorm", "float4", "float4(0.2, 0.8, 0.0, 1.0)", { 0.2, 0.8, 0, 1 }, { 1.0, 0.0, 0, 0 } },
};

/* A fragment function fs_mrt that returns the values of the attachments at[0..n-1] as [[color(index[i])]]. */
static NSString *mrt_source(const int *at, const int *index, int n)
{
    NSMutableString *s = [NSMutableString stringWithString:@"struct MrtOut {\n"];

    for (int i = 0; i < n; i++)
        [s appendFormat:@"    %s c%d [[color(%d)]];\n", g_mrt[at[i]].type, i, index[i]];
    [s appendString:@"};\nfragment MrtOut fs_mrt(VOut in [[stage_in]])\n{\n    MrtOut o;\n"];
    for (int i = 0; i < n; i++)
        [s appendFormat:@"    o.c%d = %s;\n", i, g_mrt[at[i]].value];
    [s appendString:@"    return o;\n}\n"];
    return s;
}

/*
 * n colour attachments of different formats, a 16 x 8 target, a quad over 4..12 by 2..6 whose fragment function
 * returns a value of its own for each. Each attachment has a clear colour of its own; the second one is not cleared by
 * this pass but loaded (an earlier pass cleared it), and the fourth has load action DontCare, so only the quad's
 * pixels of it are looked at. With four attachments the third has store action DontCare and is not looked at at all
 * (with eight it is stored). `index` says which attachment index each one is at.
 */
static bool mrt_run(struct amt *t, const char *name, int n, const int *index)
{
    enum { W = 16, H = 8, X0 = 4, Y0 = 2, X1 = 12, Y1 = 6 };
    int at[8];
    id<MTLTexture> tex[8];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor], *before = [MTLRenderPassDescriptor renderPassDescriptor];

    for (int i = 0; i < n; i++)
        at[i] = i;
    id<MTLLibrary> lib = rs_library(t, mrt_source(at, index, n), name);
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_mrt", MTLPixelFormatInvalid, MTLPixelFormatInvalid, MTLPixelFormatInvalid,
                                            ^(MTLRenderPipelineDescriptor *pd) {
                                                for (int i = 0; i < n; i++)
                                                    pd.colorAttachments[index[i]].pixelFormat = g_mrt[i].format;
                                            }, name);
    if (!pso)
        return false;
    for (int i = 0; i < n; i++) {
        const double *c = g_mrt[i].clear;
        MTLRenderPassColorAttachmentDescriptor *a = pass.colorAttachments[index[i]];

        tex[i] = rs_target(t, g_mrt[i].format, W, H);
        NEED(tex[i], "%s: a %d x %d %s texture", name, W, H, g_mrt[i].name);
        a.texture = tex[i];
        a.clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]);
        a.loadAction = i == 1 ? MTLLoadActionLoad : i == 3 ? MTLLoadActionDontCare : MTLLoadActionClear;
        a.storeAction = n == 4 && i == 2 ? MTLStoreActionDontCare : MTLStoreActionStore;
        if (i == 1) {
            before.colorAttachments[0].texture = tex[i];
            before.colorAttachments[0].clearColor = a.clearColor;
            before.colorAttachments[0].loadAction = MTLLoadActionClear;
            before.colorAttachments[0].storeAction = MTLStoreActionStore;
        }
    }
    AMTRasterGeo *g = geo_new(W, H);
    geo_rect(g, X0, Y0, X1, Y1, 0.5, RGBA(0, 0, 0, 0));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "%s: a vertex buffer", name);
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc;
    if (n > 1) {
        enc = rs_begin(t, before, nil, nil, &cb, name);
        if (!enc)
            return false;
        [enc endEncoding];
    }
    enc = rs_begin(t, pass, pso, vb, &cb, name);
    if (!enc)
        return false;
    draw6(enc, 0);
    [enc endEncoding];
    if (!amt_commit_wait(cb, name))
        return false;

    for (int i = 0; i < n; i++) {
        uint8_t clear_px[16], draw_px[16], want[W * H * 16];
        char rec[96];
        const int bpp = px_encode(g_mrt[i].format, g_mrt[i].clear, clear_px);

        if (n == 4 && i == 2)
            continue;                   /* (not stored) */
        NSData *got = amt_read(t, tex[i], 0, 0, (NSUInteger)bpp, name);
        if (!got || got.length != (NSUInteger)(W * H * bpp))
            continue;
        px_encode(g_mrt[i].format, g_mrt[i].draw, draw_px);
        fill(want, W, bpp, 0, 0, W, H, clear_px);
        fill(want, W, bpp, X0, Y0, X1, Y1, draw_px);
        snprintf(rec, sizeof(rec), "raster.%s.color%d", name, index[i]);
        if (i == 3) {
            /* not cleared and not loaded: the quad's pixels only */
            uint8_t part[(X1 - X0) * (Y1 - Y0) * 16], want_part[(X1 - X0) * (Y1 - Y0) * 16];

            for (int y = Y0; y < Y1; y++)
                memcpy(part + (y - Y0) * (X1 - X0) * bpp, (const uint8_t *)got.bytes + (y * W + X0) * bpp, (size_t)((X1 - X0) * bpp));
            fill(want_part, X1 - X0, bpp, 0, 0, X1 - X0, Y1 - Y0, draw_px);
            expect_bytes(rec, [NSData dataWithBytes:part length:(NSUInteger)((X1 - X0) * (Y1 - Y0) * bpp)], want_part, X1 - X0, Y1 - Y0, bpp, 0,
                         "%s: colour attachment %d (%s, load action DontCare) holds %s in the quad's pixels", name, index[i],
                         g_mrt[i].name, g_mrt[i].value);
        } else {
            expect_bytes(rec, got, want, W, H, bpp, 0, "%s: colour attachment %d (%s, %s) holds %s in the quad and its own clear colour "
                         "around it", name, index[i], g_mrt[i].name, i == 1 ? "loaded" : "cleared", g_mrt[i].value);
        }
    }
    return true;
}

static bool raster_mrt_2(struct amt *t)
{
    return mrt_run(t, "mrt_2", 2, (const int[8]){ 0, 1 });
}

static bool raster_mrt_4(struct amt *t)
{
    return mrt_run(t, "mrt_4", 4, (const int[8]){ 0, 1, 2, 3 });
}

static bool raster_mrt_8(struct amt *t)
{
    return mrt_run(t, "mrt_8", 8, (const int[8]){ 0, 1, 2, 3, 4, 5, 6, 7 });
}

/* An attachment index that is skipped: RGBA8Unorm at 0 and R32Uint at 2 (the table's third), nothing at 1. */
static bool raster_mrt_skip(struct amt *t)
{
    enum { W = 16, H = 8, X0 = 4, Y0 = 2, X1 = 12, Y1 = 6 };
    static const int at[2] = { 0, 2 }, index[2] = { 0, 2 };
    id<MTLTexture> tex[2];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLLibrary> lib = rs_library(t, mrt_source(at, index, 2), "mrt_skip");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_mrt", MTLPixelFormatInvalid, MTLPixelFormatInvalid, MTLPixelFormatInvalid,
                                            ^(MTLRenderPipelineDescriptor *pd) {
                                                for (int i = 0; i < 2; i++)
                                                    pd.colorAttachments[index[i]].pixelFormat = g_mrt[at[i]].format;
                                            }, "mrt_skip");
    if (!pso)
        return false;
    for (int i = 0; i < 2; i++) {
        const double *c = g_mrt[at[i]].clear;

        tex[i] = rs_target(t, g_mrt[at[i]].format, W, H);
        NEED(tex[i], "mrt_skip: a %d x %d %s texture", W, H, g_mrt[at[i]].name);
        pass.colorAttachments[index[i]].texture = tex[i];
        pass.colorAttachments[index[i]].clearColor = MTLClearColorMake(c[0], c[1], c[2], c[3]);
        pass.colorAttachments[index[i]].loadAction = MTLLoadActionClear;
        pass.colorAttachments[index[i]].storeAction = MTLStoreActionStore;
    }
    AMTRasterGeo *g = geo_new(W, H);
    geo_rect(g, X0, Y0, X1, Y1, 0.5, RGBA(0, 0, 0, 0));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "mrt_skip: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, pass, pso, vb, &cb, "mrt_skip");
    if (!enc)
        return false;
    draw6(enc, 0);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "mrt_skip"))
        return false;
    for (int i = 0; i < 2; i++) {
        uint8_t clear_px[16], draw_px[16], want[W * H * 16];
        const int bpp = px_encode(g_mrt[at[i]].format, g_mrt[at[i]].clear, clear_px);

        px_encode(g_mrt[at[i]].format, g_mrt[at[i]].draw, draw_px);
        fill(want, W, bpp, 0, 0, W, H, clear_px);
        fill(want, W, bpp, X0, Y0, X1, Y1, draw_px);
        expect_bytes(i ? "raster.mrt_skip.color2" : "raster.mrt_skip.color0", amt_read(t, tex[i], 0, 0, (NSUInteger)bpp, "mrt_skip"), want,
                     W, H, bpp, 0, "mrt_skip: with attachments at 0 and 2 and none at 1, colour attachment %d (%s) holds %s in the quad "
                     "and its clear colour around it", index[i], g_mrt[at[i]].name, g_mrt[at[i]].value);
    }
    return true;
}

/*
 * Blending and a write mask for each attachment. Three RGBA8Unorm attachments, each with a clear colour of its own;
 * the fragment function returns the same colour, 51, 102, 153 with alpha 204, for all three:
 *   0  added to what is there (one, one)
 *   1  not blended, write mask green and alpha
 *   2  blended over what is there (sourceAlpha, oneMinusSourceAlpha), write mask red, green and blue
 */
static bool raster_mrt_state(struct amt *t)
{
    enum { W = 16, H = 8, X0 = 4, Y0 = 2, X1 = 12, Y1 = 6, N = 3 };
    static const struct blend_cfg cfg[N] = {
        { MTLBlendFactorOne, MTLBlendFactorOne, MTLBlendOperationAdd, MTLBlendFactorOne, MTLBlendFactorOne, MTLBlendOperationAdd },
        { MTLBlendFactorOne, MTLBlendFactorZero, MTLBlendOperationAdd, MTLBlendFactorOne, MTLBlendFactorZero, MTLBlendOperationAdd },
        { MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendOperationAdd,
          MTLBlendFactorSourceAlpha, MTLBlendFactorOneMinusSourceAlpha, MTLBlendOperationAdd },
    };
    static const MTLColorWriteMask mask[N] = { MTLColorWriteMaskAll, MTLColorWriteMaskGreen | MTLColorWriteMaskAlpha,
                                               MTLColorWriteMaskRed | MTLColorWriteMaskGreen | MTLColorWriteMaskBlue };
    static const MTLColorWriteMask bit[4] = { MTLColorWriteMaskRed, MTLColorWriteMaskGreen, MTLColorWriteMaskBlue, MTLColorWriteMaskAlpha };
    static const uint8_t clear[N][4] = { { 30, 60, 90, 20 }, { 200, 150, 100, 50 }, { 255, 0, 128, 64 } }, s[4] = { 51, 102, 153, 204 };
    id<MTLTexture> tex[N];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    id<MTLLibrary> lib = rs_library(t,
        @"struct ThreeOut {\n"
         "    float4 a [[color(0)]];\n"
         "    float4 b [[color(1)]];\n"
         "    float4 c [[color(2)]];\n"
         "};\n"
         "fragment ThreeOut fs_three(VOut in [[stage_in]])\n"
         "{\n"
         "    ThreeOut o;\n"
         "    o.a = in.color;\n"
         "    o.b = in.color;\n"
         "    o.c = in.color;\n"
         "    return o;\n"
         "}\n", "mrt_state");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_three", MTLPixelFormatInvalid, MTLPixelFormatInvalid, MTLPixelFormatInvalid,
                                            ^(MTLRenderPipelineDescriptor *pd) {
                                                for (int i = 0; i < N; i++) {
                                                    pd.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA8Unorm;
                                                    if (i != 1)
                                                        blend_set(pd.colorAttachments[i], &cfg[i]);
                                                    pd.colorAttachments[i].writeMask = mask[i];
                                                }
                                            }, "mrt_state");
    if (!pso)
        return false;
    for (int i = 0; i < N; i++) {
        tex[i] = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
        NEED(tex[i], "mrt_state: a %d x %d RGBA8Unorm texture", W, H);
        pass.colorAttachments[i].texture = tex[i];
        pass.colorAttachments[i].clearColor = MTLClearColorMake(clear[i][0] / 255.0, clear[i][1] / 255.0, clear[i][2] / 255.0, clear[i][3] / 255.0);
        pass.colorAttachments[i].loadAction = MTLLoadActionClear;
        pass.colorAttachments[i].storeAction = MTLStoreActionStore;
    }
    AMTRasterGeo *g = geo_new(W, H);
    geo_rect(g, X0, Y0, X1, Y1, 0.5, RGBA8(s[0], s[1], s[2], s[3]));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "mrt_state: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, pass, pso, vb, &cb, "mrt_state");
    if (!enc)
        return false;
    draw6(enc, 0);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "mrt_state"))
        return false;
    for (int i = 0; i < N; i++) {
        static const char *const how[N] = { "added, every channel", "not blended, green and alpha written", "blended over, alpha not written" };
        uint8_t want[W * H * 4], px[4];
        char rec[64];
        double sd[4], dd[4], out[4];

        for (int j = 0; j < 4; j++) {
            sd[j] = (double)(s[j] / 255.0f);
            dd[j] = clear[i][j] / 255.0;
        }
        blend_model(&cfg[i], sd, sd, dd, g_blend_color, out);
        for (int j = 0; j < 4; j++)
            px[j] = (mask[i] & bit[j]) ? (uint8_t)lround(fmin(fmax(out[j], 0.0), 1.0) * 255.0) : clear[i][j];
        fill(want, W, 4, 0, 0, W, H, clear[i]);
        fill(want, W, 4, X0, Y0, X1, Y1, px);
        snprintf(rec, sizeof(rec), "raster.mrt_state.color%d", i);
        expect_bytes(rec, amt_read(t, tex[i], 0, 0, 4, "mrt_state"), want, W, H, 4, i == 1 ? 0 : BLEND_TOLERANCE_8,
                     "mrt_state: colour attachment %d has blending and a write mask of its own (%s)", i, how[i]);
    }
    return true;
}

/* --- 7. multisampling ------------------------------------------------------------------------------------------ */

/*
 * Whether a point is in a triangle (corners in any order, pixels, y down): inside all three edges, or exactly on one
 * that is a top edge (horizontal, the triangle below it) or a left edge (the triangle to its right).
 */
static bool tri_covers(const double tri[3][2], double px, double py)
{
    double v[3][2];

    memcpy(v, tri, sizeof(v));
    const double area = (v[1][0] - v[0][0]) * (v[2][1] - v[0][1]) - (v[2][0] - v[0][0]) * (v[1][1] - v[0][1]);
    if (area == 0)
        return false;
    if (area < 0) {                     /* make it clockwise as the picture shows it */
        memcpy(v[1], tri[2], sizeof(v[1]));
        memcpy(v[2], tri[1], sizeof(v[2]));
    }
    for (int k = 0; k < 3; k++) {
        const double dx = v[(k + 1) % 3][0] - v[k][0], dy = v[(k + 1) % 3][1] - v[k][1];
        const double e = dx * (py - v[k][1]) - dy * (px - v[k][0]);

        if (e < 0 || (e == 0 && !((dy == 0 && dx > 0) || dy < 0)))
            return false;
    }
    return true;
}

/* The triangle of the multisampling tests, on a 16 x 16 target: corners on pixel corners, so the sample positions
 * (sixteenths of a pixel) are compared with its edges without any rounding; no edge is horizontal, vertical or at 45
 * degrees; and with the standard positions of 2, 4 and 8 samples no sample lies on an edge (the nearest is 0.0086 of
 * a pixel from one), so the rule for a sample on an edge does not come into it. */
#define MS_W 16
#define MS_H 16
static const double g_ms_tri[3][2] = { { 1, 2 }, { 15, 6 }, { 3, 14 } };
static const uint8_t g_ms_clear[4] = { 8, 16, 24, 255 }, g_ms_color[4] = { 248, 144, 88, 255 };
/* (the colours differ by 240, 128 and 64: the average of any k of 2, 4 or 8 samples is a whole number of 255ths) */

/* Whether the device has textures of n samples. Every Mac has 4, so a device that says it has not fails a check;
 * 2 and 8 are tested only where the device announces them. */
static bool ms_have(struct amt *t, int n, const char *name)
{
    const bool have = [t->dev supportsTextureSampleCount:(NSUInteger)n];

    if (n == 4)
        CHECK(have, "%s: the device has textures of 4 samples (supportsTextureSampleCount:), as every Mac has", name);
    else if (!have)
        amt_skip("raster.%s: the device says it has no textures of %d samples (supportsTextureSampleCount:)", name, n);
    return have;
}

/* Which samples of each pixel the triangle covers, by the device's default sample positions: a bit for each. The
 * positions go into pos[16] if it is not NULL. */
static bool ms_coverage(struct amt *t, int n, uint32_t cover[MS_W * MS_H], MTLSamplePosition *pos_out, const char *name)
{
    MTLSamplePosition pos[16];
    bool sane = true;

    memset(pos, 0, sizeof(pos));
    NEED([t->dev respondsToSelector:@selector(getDefaultSamplePositions:count:)], "%s: the device answers getDefaultSamplePositions:count:", name);
    [t->dev getDefaultSamplePositions:pos count:(NSUInteger)n];
    for (int i = 0; i < n; i++)
        sane &= pos[i].x >= 0 && pos[i].x < 1 && pos[i].y >= 0 && pos[i].y < 1;
    NEED(sane, "%s: the %d default sample positions are inside the pixel (the first at %g,%g)", name, n, pos[0].x, pos[0].y);
    if (pos_out)
        memcpy(pos_out, pos, sizeof(pos));
    for (int y = 0; y < MS_H; y++) {
        for (int x = 0; x < MS_W; x++) {
            cover[y * MS_W + x] = 0;
            for (int i = 0; i < n; i++)
                if (tri_covers(g_ms_tri, x + (double)pos[i].x, y + (double)pos[i].y))
                    cover[y * MS_W + x] |= 1u << i;
        }
    }
    return true;
}

static id<MTLTexture> rs_ms_target(struct amt *t, MTLPixelFormat format, int w, int h, int samples, bool read)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:(NSUInteger)w height:(NSUInteger)h
                                                                              mipmapped:NO];

    td.textureType = MTLTextureType2DMultisample;
    td.sampleCount = (NSUInteger)samples;
    td.usage = MTLTextureUsageRenderTarget | (read ? MTLTextureUsageShaderRead : 0);
    td.storageMode = MTLStorageModePrivate;
    return [t->dev newTextureWithDescriptor:td];
}

/* A pass that clears a multisampled colour texture and resolves it into `resolve` (and keeps the samples if `keep`). */
static MTLRenderPassDescriptor *ms_pass(id<MTLTexture> ms, id<MTLTexture> resolve, const uint8_t clear[4], bool keep)
{
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

    pass.colorAttachments[0].texture = ms;
    pass.colorAttachments[0].resolveTexture = resolve;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = keep ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionMultisampleResolve;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(clear[0] / 255.0, clear[1] / 255.0, clear[2] / 255.0, clear[3] / 255.0);
    return pass;
}

static int popcount32(uint32_t v)
{
    int n = 0;

    for (; v; v &= v - 1)
        n++;
    return n;
}

/* a where k of n samples are a and the rest b; exact for the colours of these tests */
static void ms_average(const uint8_t a[4], const uint8_t b[4], int k, int n, uint8_t out[4])
{
    for (int j = 0; j < 4; j++)
        out[j] = (uint8_t)lround((a[j] * k + b[j] * (n - k)) / (double)n);
}

/*
 * The samples of a multisampled texture, read in a later pass by a fragment function (read(coord, sample) of a
 * texture2d_ms, or of a depth2d_ms) into a single-sampled texture n times as wide: sample i of pixel x,y lands at
 * i * w + x, y. RGBA8Unorm for a colour texture, R32Float for a depth one; nil and a failed check if it cannot be done.
 */
static NSData *ms_read_samples(struct amt *t, id<MTLTexture> ms, int n, bool depth, const char *name)
{
    const int w = (int)ms.width, h = (int)ms.height;
    const MTLPixelFormat fmt = depth ? MTLPixelFormatR32Float : MTLPixelFormatRGBA8Unorm;
    id<MTLLibrary> lib = rs_library(t, depth ?
        @"fragment float4 fs_samples(VOut in [[stage_in]], depth2d_ms<float> ms [[texture(0)]])\n"
         "{\n"
         "    return float4(ms.read(uint2(in.color.xy), uint(in.color.z + 0.5)), 0.0, 0.0, 1.0);\n"
         "}\n" :
        @"fragment float4 fs_samples(VOut in [[stage_in]], texture2d_ms<float> ms [[texture(0)]])\n"
         "{\n"
         "    return ms.read(uint2(in.color.xy), uint(in.color.z + 0.5));\n"
         "}\n", name);

    if (!lib)
        return nil;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_samples", fmt, MTLPixelFormatInvalid, MTLPixelFormatInvalid, nil, name);
    id<MTLTexture> target = rs_target(t, fmt, n * w, h);
    if (!pso)
        return nil;
    if (!target) {
        amt_check(0, "%s: a %d x %d texture to read the samples into", name, n * w, h);
        return nil;
    }
    /* the colour carries the pixel's coordinates (x + 0.5, y + 0.5 at a pixel's centre) and the sample's number */
    AMTRasterGeo *g = geo_new(n * w, h);
    for (int i = 0; i < n; i++)
        geo_rect4(g, i * w, 0, (i + 1) * w, h, (const double[4]){ 0.5, 0.5, 0.5, 0.5 }, RGBA(0, 0, i, 0), RGBA(w, 0, i, 0), RGBA(0, h, i, 0),
                  RGBA(w, h, i, 0));
    id<MTLBuffer> vb = geo_buffer(t, g);
    if (!vb) {
        amt_check(0, "%s: a vertex buffer", name);
        return nil;
    }
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA(0, 0, 0, 0), nil, 0, nil, 0), pso, vb, &cb, name);
    if (!enc)
        return nil;
    [enc setFragmentTexture:ms atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:(NSUInteger)(6 * n)];
    [enc endEncoding];
    if (!amt_commit_wait(cb, name))
        return nil;
    return amt_read(t, target, 0, 0, 4, name);
}

/* The picture the samples must be: sample i of pixel x,y is `in` where bit i of cover[] is set, `out` elsewhere. */
static void ms_want_samples(const uint32_t *cover, int w, int h, int n, const uint8_t in[4], const uint8_t out[4], uint8_t *want)
{
    for (int i = 0; i < n; i++)
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                memcpy(want + (y * n * w + i * w + x) * 4, (cover[y * w + x] >> i) & 1 ? in : out, 4);
}

/*
 * A triangle into a multisampled RGBA8Unorm texture of n samples, resolved into a single-sampled one by the store
 * action. A pixel of the resolved picture is the average of its samples, each the triangle's colour if the sample's
 * position is in the triangle and the clear colour if not: inside the triangle its colour, outside the clear colour,
 * and on the edges a mix that says how many samples were covered. Exact: the averages are whole numbers.
 */
static bool msaa_resolve_run(struct amt *t, int n)
{
    char name[32], rec[64];
    uint32_t cover[MS_W * MS_H];
    uint8_t want[MS_W * MS_H * 4];
    MTLSamplePosition pos[16];
    int inside = 0, edge = 0;

    snprintf(name, sizeof(name), "msaa_resolve_%d", n);
    if (!ms_have(t, n, name))
        return true;
    if (!ms_coverage(t, n, cover, pos, name))
        return false;
    snprintf(rec, sizeof(rec), "raster.%s.positions", name);
    amt_record(rec, 'B', 0, pos, (size_t)n * sizeof(pos[0]));
    id<MTLLibrary> lib = rs_library(t, nil, name);
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *pd) { pd.rasterSampleCount = (NSUInteger)n; }, name);
    if (!pso)
        return false;
    id<MTLTexture> ms = rs_ms_target(t, MTLPixelFormatRGBA8Unorm, MS_W, MS_H, n, false);
    id<MTLTexture> resolve = rs_target(t, MTLPixelFormatRGBA8Unorm, MS_W, MS_H);
    NEED(ms && resolve, "%s: a %d x %d RGBA8Unorm texture of %d samples and one of one sample to resolve into", name, MS_W, MS_H, n);
    AMTRasterGeo *g = geo_new(MS_W, MS_H);
    geo_tri(g, g_ms_tri[0][0], g_ms_tri[0][1], g_ms_tri[1][0], g_ms_tri[1][1], g_ms_tri[2][0], g_ms_tri[2][1], 0.5,
            RGBA8(g_ms_color[0], g_ms_color[1], g_ms_color[2], g_ms_color[3]));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "%s: a vertex buffer", name);
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, ms_pass(ms, resolve, g_ms_clear, false), pso, vb, &cb, name);
    if (!enc)
        return false;
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (!amt_commit_wait(cb, name))
        return false;
    for (int i = 0; i < MS_W * MS_H; i++) {
        const int k = popcount32(cover[i]);

        ms_average(g_ms_color, g_ms_clear, k, n, want + i * 4);
        inside += k == n;
        edge += k > 0 && k < n;
    }
    snprintf(rec, sizeof(rec), "raster.%s", name);
    expect_bytes(rec, amt_read(t, resolve, 0, 0, 4, name), want, MS_W, MS_H, 4, 0, "%s: a triangle drawn with %d samples and resolved "
                 "(MTLStoreActionMultisampleResolve): %d pixels inside are its colour, %d on its edges the average of the samples "
                 "that the default sample positions say it covers, the rest the clear colour", name, n, inside, edge);
    return true;
}

/*
 * The same with 4 samples and MTLStoreActionStoreAndMultisampleResolve: the resolved picture, and the samples
 * themselves, read in a later pass with read(coord, sample) of a texture2d_ms: each sample is the triangle's colour or
 * the clear colour, by its own position.
 */
static bool raster_msaa_store_resolve(struct amt *t)
{
    enum { N = 4 };
    uint32_t cover[MS_W * MS_H];
    uint8_t want[MS_W * MS_H * 4], want_s[N * MS_W * MS_H * 4];

    if (!ms_have(t, N, "msaa_store_resolve") || !ms_coverage(t, N, cover, NULL, "msaa_store_resolve"))
        return false;
    id<MTLLibrary> lib = rs_library(t, nil, "msaa_store_resolve");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *pd) { pd.rasterSampleCount = N; },
                                            "msaa_store_resolve");
    if (!pso)
        return false;
    id<MTLTexture> ms = rs_ms_target(t, MTLPixelFormatRGBA8Unorm, MS_W, MS_H, N, true);
    id<MTLTexture> resolve = rs_target(t, MTLPixelFormatRGBA8Unorm, MS_W, MS_H);
    NEED(ms && resolve, "msaa_store_resolve: a %d x %d RGBA8Unorm texture of %d samples and one of one sample to resolve into", MS_W, MS_H, N);
    AMTRasterGeo *g = geo_new(MS_W, MS_H);
    geo_tri(g, g_ms_tri[0][0], g_ms_tri[0][1], g_ms_tri[1][0], g_ms_tri[1][1], g_ms_tri[2][0], g_ms_tri[2][1], 0.5,
            RGBA8(g_ms_color[0], g_ms_color[1], g_ms_color[2], g_ms_color[3]));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "msaa_store_resolve: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, ms_pass(ms, resolve, g_ms_clear, true), pso, vb, &cb, "msaa_store_resolve");
    if (!enc)
        return false;
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "msaa_store_resolve"))
        return false;
    for (int i = 0; i < MS_W * MS_H; i++)
        ms_average(g_ms_color, g_ms_clear, popcount32(cover[i]), N, want + i * 4);
    expect_bytes("raster.msaa_store_resolve.resolved", amt_read(t, resolve, 0, 0, 4, "msaa_store_resolve"), want, MS_W, MS_H, 4, 0,
                 "msaa_store_resolve: a triangle drawn with %d samples, stored and resolved "
                 "(MTLStoreActionStoreAndMultisampleResolve): the resolved picture is the average of the samples", N);
    ms_want_samples(cover, MS_W, MS_H, N, g_ms_color, g_ms_clear, want_s);
    expect_bytes("raster.msaa_store_resolve.samples", ms_read_samples(t, ms, N, false, "msaa_store_resolve"), want_s, N * MS_W, MS_H, 4, 0,
                 "msaa_store_resolve: the stored samples, read in a later pass with read(coord, sample) of a texture2d_ms: sample i is "
                 "the triangle's colour where default sample position i is in the triangle");
    return true;
}

/*
 * A multisampled depth attachment (Depth32Float, 4 samples) beside the multisampled colour. The triangle at z 0.25,
 * then a quad over the whole target at z 0.5, less: the depth test is of each sample, so in the resolved colour a pixel
 * on the triangle's edge is the average of the triangle's colour for the samples it covers and the quad's for the
 * others. Then the depth samples themselves, read in a later pass with read(coord, sample) of a depth2d_ms: 0.25 where
 * the triangle covers the sample, 0.5 elsewhere.
 */
static bool raster_msaa_depth(struct amt *t)
{
    enum { N = 4 };
    uint32_t cover[MS_W * MS_H];
    uint8_t want[MS_W * MS_H * 4];
    float want_z[N * MS_W * MS_H];

    if (!ms_have(t, N, "msaa_depth") || !ms_coverage(t, N, cover, NULL, "msaa_depth"))
        return false;
    id<MTLLibrary> lib = rs_library(t, nil, "msaa_depth");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float,
                                            MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *pd) { pd.rasterSampleCount = N; }, "msaa_depth");
    id<MTLDepthStencilState> ds = rs_ds(t, MTLCompareFunctionLess, true, NULL, NULL, "msaa_depth");
    if (!pso || !ds)
        return false;
    id<MTLTexture> ms = rs_ms_target(t, MTLPixelFormatRGBA8Unorm, MS_W, MS_H, N, false);
    id<MTLTexture> msz = rs_ms_target(t, MTLPixelFormatDepth32Float, MS_W, MS_H, N, true);
    id<MTLTexture> resolve = rs_target(t, MTLPixelFormatRGBA8Unorm, MS_W, MS_H);
    NEED(ms && msz && resolve, "msaa_depth: %d x %d RGBA8Unorm and Depth32Float textures of %d samples and an RGBA8Unorm one of one "
         "sample to resolve into", MS_W, MS_H, N);
    AMTRasterGeo *g = geo_new(MS_W, MS_H);
    geo_tri(g, g_ms_tri[0][0], g_ms_tri[0][1], g_ms_tri[1][0], g_ms_tri[1][1], g_ms_tri[2][0], g_ms_tri[2][1], 0.25,
            RGBA8(g_ms_color[0], g_ms_color[1], g_ms_color[2], g_ms_color[3]));
    geo_rect(g, 0, 0, MS_W, MS_H, 0.5, RGBA8(g_ms_clear[0], g_ms_clear[1], g_ms_clear[2], g_ms_clear[3]));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "msaa_depth: a vertex buffer");
    MTLRenderPassDescriptor *pass = ms_pass(ms, resolve, (const uint8_t[4]){ 0, 0, 0, 0 }, false);
    pass.depthAttachment.texture = msz;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = 1.0;
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, pass, pso, vb, &cb, "msaa_depth");
    if (!enc)
        return false;
    [enc setDepthStencilState:ds];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    draw6(enc, 3);
    [enc endEncoding];
    if (!amt_commit_wait(cb, "msaa_depth"))
        return false;
    for (int i = 0; i < MS_W * MS_H; i++)
        ms_average(g_ms_color, g_ms_clear, popcount32(cover[i]), N, want + i * 4);
    expect_bytes("raster.msaa_depth.resolved", amt_read(t, resolve, 0, 0, 4, "msaa_depth"), want, MS_W, MS_H, 4, 0,
                 "msaa_depth: with a multisampled depth attachment a quad behind a triangle is hidden sample by sample: the resolved "
                 "edge pixels are the average of both colours by the samples the triangle covers");
    for (int i = 0; i < N; i++)
        for (int y = 0; y < MS_H; y++)
            for (int x = 0; x < MS_W; x++)
                want_z[y * N * MS_W + i * MS_W + x] = (cover[y * MS_W + x] >> i) & 1 ? 0.25f : 0.5f;
    NSData *z = ms_read_samples(t, msz, N, true, "msaa_depth");
    expect_floats("raster.msaa_depth.samples", z.bytes, want_z, N * MS_W, N * MS_W * MS_H, 1, 0,
                  "msaa_depth: the depth samples, read in a later pass with read(coord, sample) of a depth2d_ms, are 0.25 where the "
                  "triangle covers the sample and 0.5 elsewhere");
    return true;
}

/*
 * [[sample_mask]] as an output of the fragment function, 4 samples. Eight 4 x 4 pixel cells, the fragment function
 * returns the masks 0x0, 0x1, 0x2, 0x4, 0x8, 0x5, 0xa and 0xf (taken from the colour's alpha, fifteenths): a sample is
 * written if its bit is set. The resolved colour is the average: as many quarters of the way from the clear colour as
 * the mask has bits; and the samples read in a later pass say which.
 */
static bool raster_msaa_sample_mask(struct amt *t)
{
    enum { N = 4, W = 32, H = 4, CS = 4, CELLS = 8 };
    static const uint32_t masks[CELLS] = { 0x0, 0x1, 0x2, 0x4, 0x8, 0x5, 0xa, 0xf };
    uint32_t cover[W * H];
    uint8_t want[W * H * 4], want_s[N * W * H * 4];

    if (!ms_have(t, N, "msaa_sample_mask"))
        return false;
    id<MTLLibrary> lib = rs_library(t,
        @"struct MaskOut {\n"
         "    float4 color [[color(0)]];\n"
         "    uint mask [[sample_mask]];\n"
         "};\n"
         "fragment MaskOut fs_mask(VOut in [[stage_in]])\n"
         "{\n"
         "    MaskOut o;\n"
         "    o.color = float4(in.color.rgb, 1.0);\n"
         "    o.mask = uint(in.color.a * 15.0 + 0.5);\n"
         "    return o;\n"
         "}\n", "msaa_sample_mask");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_mask", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *pd) { pd.rasterSampleCount = N; },
                                            "msaa_sample_mask");
    if (!pso)
        return false;
    id<MTLTexture> ms = rs_ms_target(t, MTLPixelFormatRGBA8Unorm, W, H, N, true), resolve = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    NEED(ms && resolve, "msaa_sample_mask: a %d x %d RGBA8Unorm texture of %d samples and one of one sample to resolve into", W, H, N);
    AMTRasterGeo *g = geo_new(W, H);
    for (int i = 0; i < CELLS; i++)
        geo_rect(g, i * CS, 0, (i + 1) * CS, H, 0.5, RGBA(g_ms_color[0] / 255.0f, g_ms_color[1] / 255.0f, g_ms_color[2] / 255.0f, masks[i] / 15.0f));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "msaa_sample_mask: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, ms_pass(ms, resolve, g_ms_clear, true), pso, vb, &cb, "msaa_sample_mask");
    if (!enc)
        return false;
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 * CELLS];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "msaa_sample_mask"))
        return false;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            cover[y * W + x] = masks[x / CS];
            ms_average(g_ms_color, g_ms_clear, popcount32(masks[x / CS]), N, want + (y * W + x) * 4);
        }
    }
    expect_bytes("raster.msaa_sample_mask.resolved", amt_read(t, resolve, 0, 0, 4, "msaa_sample_mask"), want, W, H, 4, 0,
                 "msaa_sample_mask: a fragment function that returns a [[sample_mask]] writes as many of the 4 samples as the mask has "
                 "bits (8 masks; the resolved colour is the average)");
    ms_want_samples(cover, W, H, N, g_ms_color, g_ms_clear, want_s);
    expect_bytes("raster.msaa_sample_mask.samples", ms_read_samples(t, ms, N, false, "msaa_sample_mask"), want_s, N * W, H, 4, 0,
                 "msaa_sample_mask: and those samples are the ones whose bits are set (the samples read in a later pass)");
    return true;
}

/*
 * alphaToCoverageEnabled, 4 samples: the fragment's alpha says how many of its samples are written. Five 8 x 8 pixel
 * cells of white with alpha 0, 0.25, 0.5, 0.75 and 1 over a clear colour of 0, resolved. Metal does not say which
 * samples, nor exactly how many, an alpha between 0 and 1 turns on, so:
 *   alpha 0 writes nothing and alpha 1 every sample: those two cells exactly;
 *   for the three between, the share of samples written, averaged over the cell (the resolved red), is within one
 *   sample of four (0.25) of the alpha, and does not go down as the alpha goes up.
 * Recorded: the two exact cells, and for the three others whether they were within that.
 */
static bool raster_msaa_alpha_to_coverage(struct amt *t)
{
    enum { N = 4, W = 64, H = 8, CS = 8, CELLS = 5 };
    static const float alpha[CELLS] = { 0.0f, 0.25f, 0.5f, 0.75f, 1.0f };
    double share[CELLS];
    uint8_t ends[2 * CS * CS * 4], want_ends[2 * CS * CS * 4], within[CELLS - 2];
    bool ok = true;

    if (!ms_have(t, N, "msaa_alpha_to_coverage"))
        return false;
    id<MTLLibrary> lib = rs_library(t, nil, "msaa_alpha_to_coverage");
    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, ^(MTLRenderPipelineDescriptor *pd) {
                                                pd.rasterSampleCount = N;
                                                pd.alphaToCoverageEnabled = YES;
                                            }, "msaa_alpha_to_coverage");
    if (!pso)
        return false;
    id<MTLTexture> ms = rs_ms_target(t, MTLPixelFormatRGBA8Unorm, W, H, N, false), resolve = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    NEED(ms && resolve, "msaa_alpha_to_coverage: a %d x %d RGBA8Unorm texture of %d samples and one of one sample to resolve into", W, H, N);
    AMTRasterGeo *g = geo_new(W, H);
    for (int i = 0; i < CELLS; i++)
        geo_rect(g, i * CS, 0, (i + 1) * CS, H, 0.5, RGBA(1, 1, 1, alpha[i]));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "msaa_alpha_to_coverage: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, ms_pass(ms, resolve, (const uint8_t[4]){ 0, 0, 0, 0 }, false), pso, vb, &cb,
                                               "msaa_alpha_to_coverage");
    if (!enc)
        return false;
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 * CELLS];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "msaa_alpha_to_coverage"))
        return false;
    NSData *got = amt_read(t, resolve, 0, 0, 4, "msaa_alpha_to_coverage");
    if (!got || got.length != W * H * 4)
        return false;
    const uint8_t *p = got.bytes;
    for (int i = 0; i < CELLS; i++) {
        double sum = 0;

        for (int y = 0; y < CS; y++)
            for (int x = 0; x < CS; x++)
                sum += p[(y * W + i * CS + x) * 4];
        share[i] = sum / (255.0 * CS * CS);
    }
    for (int y = 0; y < CS; y++) {
        memcpy(ends + y * 2 * CS * 4, p + y * W * 4, CS * 4);
        memcpy(ends + (y * 2 * CS + CS) * 4, p + (y * W + (CELLS - 1) * CS) * 4, CS * 4);
    }
    fill(want_ends, 2 * CS, 4, 0, 0, CS, CS, (const uint8_t[4]){ 0, 0, 0, 0 });
    fill(want_ends, 2 * CS, 4, CS, 0, 2 * CS, CS, (const uint8_t[4]){ 255, 255, 255, 255 });
    expect_bytes("raster.msaa_alpha_to_coverage.ends", [NSData dataWithBytes:ends length:sizeof(ends)], want_ends, 2 * CS, CS, 4, 0,
                 "msaa_alpha_to_coverage: an alpha of 0 writes no sample and an alpha of 1 all four");
    for (int i = 1; i < CELLS - 1; i++) {
        within[i - 1] = fabs(share[i] - (double)alpha[i]) <= 1.0 / N + 1e-9 && share[i] >= share[i - 1] - 1e-9 && share[i] <= share[i + 1] + 1e-9;
        ok &= within[i - 1];
    }
    CHECK(ok, "msaa_alpha_to_coverage: an alpha of 0.25, 0.5 and 0.75 writes that share of the samples, within one sample of %d, and "
          "not fewer as the alpha goes up (the shares read %.3f, %.3f, %.3f)", N, share[1], share[2], share[3]);
    amt_record("raster.msaa_alpha_to_coverage.between", 'B', 0, within, sizeof(within));
    return true;
}

/* --- 8. primitive types ---------------------------------------------------------------------------------------- */

/*
 * Points with [[point_size]]: a point is a square of that many pixels a side around its position, and a pixel is drawn
 * when its centre is in the square. Sizes 1 and 3 centred on a pixel's centre and size 8 centred on a pixel's corner,
 * so that the squares' sides lie on pixel boundaries: exactly 1, 9 and 64 pixels. The vertex function takes the size
 * from the position's z.
 */
static bool raster_points(struct amt *t)
{
    enum { W = 32, H = 16, N = 5 };
    static const struct { double x, y, size; uint8_t c[4]; } pt[N] = {
        { 3.5, 3.5, 1, { 255, 0, 0, 255 } },   { 10.5, 4.5, 3, { 0, 255, 0, 255 } }, { 20, 8, 8, { 0, 0, 255, 255 } },
        { 0.5, 15.5, 1, { 255, 255, 0, 255 } }, { 28.5, 12.5, 3, { 0, 255, 255, 255 } },
    };
    id<MTLLibrary> lib = rs_library(t,
        @"struct PointOut {\n"
         "    float4 position [[position]];\n"
         "    float4 color;\n"
         "    float size [[point_size]];\n"
         "};\n"
         "vertex PointOut vs_point(VIn in [[stage_in]])\n"
         "{\n"
         "    PointOut o;\n"
         "    o.position = float4(in.position.xy, 0.5, 1.0);\n"
         "    o.color = in.color;\n"
         "    o.size = in.position.z;\n"
         "    return o;\n"
         "}\n", "points");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_point", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "points");
    if (!pso)
        return false;
    id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    NEED(target, "points: a %d x %d RGBA8Unorm texture", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    for (int i = 0; i < N; i++)
        geo_v(g, pt[i].x, pt[i].y, pt[i].size, RGBA8(pt[i].c[0], pt[i].c[1], pt[i].c[2], pt[i].c[3]));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "points: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA8(10, 20, 30, 255), nil, 0, nil, 0), pso, vb, &cb, "points");
    if (!enc)
        return false;
    [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:N];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "points"))
        return false;
    uint8_t want[W * H * 4];
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 10, 20, 30, 255 });
    for (int i = 0; i < N; i++)
        fill(want, W, 4, (int)(pt[i].x - pt[i].size / 2), (int)(pt[i].y - pt[i].size / 2), (int)(pt[i].x + pt[i].size / 2),
             (int)(pt[i].y + pt[i].size / 2), pt[i].c);
    expect_bytes("raster.points", amt_read(t, target, 0, 0, 4, "points"), want, W, H, 4, 0,
                 "points: points of [[point_size]] 1, 3 and 8 cover squares of 1, 9 and 64 pixels around their positions");
    return true;
}

/* What a line test wants of each pixel. */
enum { PX_CLEAR, PX_DRAWN, PX_EITHER };

/* The pixels of a line from the centre of pixel x0,y0 to the centre of x1,y1 (horizontal, vertical or at 45 degrees):
 * drawn, but the two ends are open unless `closed_start` or `closed_end` says that end is a joint of a strip. */
static void line_want(uint8_t *cls, int w, int x0, int y0, int x1, int y1, bool closed_start, bool closed_end)
{
    const int n = MAX(abs(x1 - x0), abs(y1 - y0)), sx = (x1 > x0) - (x1 < x0), sy = (y1 > y0) - (y1 < y0);

    for (int i = 0; i <= n; i++) {
        uint8_t *c = &cls[(y0 + i * sy) * w + x0 + i * sx];
        const bool open = (i == 0 && !closed_start) || (i == n && !closed_end);

        if (!open)
            *c = PX_DRAWN;
        else if (*c == PX_CLEAR)
            *c = PX_EITHER;
    }
}

/* Whether the line from a to b runs along an axis to the right or down. */
static bool right_or_down(const int a[2], const int b[2])
{
    return (b[1] == a[1] && b[0] > a[0]) || (b[0] == a[0] && b[1] > a[1]);
}

/* A line strip through the centres of the pixels pt[0..n-1]: the pixels between the ends of each of its lines are
 * drawn; a joint is drawn if the two lines that meet there both run along an axis, to the right or down; any other
 * joint (one at which a diagonal line starts or ends, among them) is open, as the two ends of the strip are.
 * raster_line_strip says why. */
static void strip_want(uint8_t *cls, int w, const int (*pt)[2], int n)
{
    for (int i = 1; i < n; i++) {
        const bool this = right_or_down(pt[i - 1], pt[i]);
        const bool before = i > 1 && right_or_down(pt[i - 2], pt[i - 1]);
        const bool after = i < n - 1 && right_or_down(pt[i], pt[i + 1]);

        line_want(cls, w, pt[i - 1][0], pt[i - 1][1], pt[i][0], pt[i][1], this && before, this && after);
    }
}

/* One check and one record of a picture of lines of one colour: every pixel that must be drawn is, every pixel that
 * must be clear is; the open pixels (the ends, and the joints a test leaves open) are not looked at, and are recorded
 * as clear whatever they are. */
static bool lines_check(const char *rec, NSData *got, const uint8_t *cls, int w, int h, const uint8_t color[4], const uint8_t clear[4],
                        const char *text)
{
    if (!got || got.length != (NSUInteger)(w * h * 4))
        return false;
    uint8_t *masked = SCRATCH((size_t)(w * h * 4));
    const uint8_t *p = got.bytes;
    int missing = 0, extra = 0, other = 0, open = 0, open_drawn = 0, fx = -1, fy = -1;

    memcpy(masked, p, (size_t)(w * h * 4));
    for (int i = 0; i < w * h; i++) {
        const bool drawn = !memcmp(p + i * 4, color, 4), empty = !memcmp(p + i * 4, clear, 4);
        bool bad = false;

        if (!drawn && !empty)
            other++, bad = true;
        else if (cls[i] == PX_DRAWN && !drawn)
            missing++, bad = true;
        else if (cls[i] == PX_CLEAR && drawn)
            extra++, bad = true;
        if (cls[i] == PX_EITHER) {
            open++;
            open_drawn += drawn;
            memcpy(masked + i * 4, clear, 4);
        }
        if (bad && fx < 0)
            fx = i % w, fy = i / w;
    }
    amt_check(!missing && !extra && !other, "%s (%d pixels that must be drawn are not, %d are drawn that must not be, %d are neither "
              "colour%s%.0d%s%.0d; the %d open pixels are not looked at, %d of them are drawn)", text, missing, extra, other,
              fx >= 0 ? "; the first at " : "", fx >= 0 ? fx : 0, fx >= 0 ? "," : "", fx >= 0 ? fy : 0, open, open_drawn);
    amt_record(rec, 'B', 0, masked, (size_t)(w * h * 4));
    return !missing && !extra && !other;
}

/*
 * Lines, from pixel centre to pixel centre: a horizontal one each way, a vertical one, and one at 45 degrees each way.
 * A line draws the pixels whose centres it passes through; whether it draws the pixel it starts in and the one it ends
 * in depends on the rule for the ends, which Metal does not give (the diamond-exit rule leaves out the last one, others
 * leave out the first, or draw both), so those two pixels of each line are not looked at. Every pixel between them
 * must be drawn, every other pixel must be clear.
 */
static bool raster_lines(struct amt *t)
{
    enum { W = 32, H = 32, N = 5 };
    static const int line[N][4] = { { 3, 4, 12, 4 }, { 12, 28, 3, 28 }, { 20, 2, 20, 11 }, { 4, 16, 13, 25 }, { 28, 16, 19, 25 } };
    static const uint8_t color[4] = { 255, 255, 255, 255 }, clear[4] = { 0, 0, 0, 255 };
    uint8_t cls[W * H];
    id<MTLLibrary> lib = rs_library(t, nil, "lines");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "lines");
    if (!pso)
        return false;
    id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    NEED(target, "lines: a %d x %d RGBA8Unorm texture", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    memset(cls, PX_CLEAR, sizeof(cls));
    for (int i = 0; i < N; i++) {
        geo_v(g, line[i][0] + 0.5, line[i][1] + 0.5, 0.5, RGBA8(255, 255, 255, 255));
        geo_v(g, line[i][2] + 0.5, line[i][3] + 0.5, 0.5, RGBA8(255, 255, 255, 255));
        line_want(cls, W, line[i][0], line[i][1], line[i][2], line[i][3], false, false);
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "lines: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA8(0, 0, 0, 255), nil, 0, nil, 0), pso, vb, &cb, "lines");
    if (!enc)
        return false;
    [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:2 * N];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "lines"))
        return false;
    lines_check("raster.lines", amt_read(t, target, 0, 0, 4, "lines"), cls, W, H, color, clear,
                "lines: two horizontal lines, a vertical one and two at 45 degrees draw the pixels between their ends and no other");
    return true;
}

/*
 * Line strips, through pixel centres, each into a 16 x 16 texture of its own:
 *   bent    3,3 right to 12,3, down to 12,12, then up to the left at 45 degrees to 5,5
 *   stairs  1,2 right to 5,2, down to 5,6, right to 9,6, down to 9,10, right to 13,10, down to 13,14
 * The pixels strictly between the ends of each line must be drawn and every pixel off the strip must be clear, as in
 * "lines". What Metal does not say is which pixels a line draws at its ends, and so which of two lines draws the pixel
 * where they meet. Two rules are in use. By the diamond-exit rule a line draws the pixel it starts in and not the one
 * it ends in, so every joint is drawn once, by the line that starts there. By the other a line is a rectangle one
 * pixel wide from end to end, and a centre that lies exactly on an end of the rectangle, as the centres at both ends
 * do here, is in it only if that end is a top or a left edge of the rectangle: a line going to the right, or straight
 * down, then draws its first pixel and not its last, as by the diamond-exit rule, but a line going to the left, or
 * straight up, draws its last and not its first. The two rules agree where a line going right meets a line going
 * down, in either order, and those joints must be drawn: 12,3 of the bent strip and all five of the stairs. They do
 * not agree at 12,12, where the line going down ends and the 45-degree one going up and to the left starts: by the
 * first rule the diagonal line draws that pixel, by the second neither line does. Apple's GPU draws it, an Intel Arc
 * does not. So a joint at which a diagonal line starts or ends (or one going left or up, of which there are none
 * here) is not looked at, like the two ends of a strip, and is recorded as clear.
 */
static bool raster_line_strip(struct amt *t)
{
    enum { W = 16, H = 16, NB = 4, NS = 7 };
    static const int bent[NB][2] = { { 3, 3 }, { 12, 3 }, { 12, 12 }, { 5, 5 } };
    static const int stairs[NS][2] = { { 1, 2 }, { 5, 2 }, { 5, 6 }, { 9, 6 }, { 9, 10 }, { 13, 10 }, { 13, 14 } };
    static const uint8_t color[4] = { 255, 255, 255, 255 }, clear[4] = { 0, 0, 0, 255 };
    uint8_t cls[W * H];
    id<MTLTexture> target[2];
    id<MTLCommandBuffer> cb = nil;
    id<MTLLibrary> lib = rs_library(t, nil, "line_strip");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "line_strip");
    if (!pso)
        return false;
    AMTRasterGeo *g = geo_new(W, H);
    for (int i = 0; i < NB; i++)
        geo_v(g, bent[i][0] + 0.5, bent[i][1] + 0.5, 0.5, RGBA8(255, 255, 255, 255));
    for (int i = 0; i < NS; i++)
        geo_v(g, stairs[i][0] + 0.5, stairs[i][1] + 0.5, 0.5, RGBA8(255, 255, 255, 255));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "line_strip: a vertex buffer");
    for (int s = 0; s < 2; s++) {
        target[s] = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
        NEED(target[s], "line_strip: a %d x %d RGBA8Unorm texture", W, H);
        id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target[s], RGBA8(0, 0, 0, 255), nil, 0, nil, 0), pso, vb, &cb, "line_strip");
        if (!enc)
            return false;
        [enc drawPrimitives:MTLPrimitiveTypeLineStrip vertexStart:s ? NB : 0 vertexCount:s ? NS : NB];
        [enc endEncoding];
    }
    if (!amt_commit_wait(cb, "line_strip"))
        return false;
    memset(cls, PX_CLEAR, sizeof(cls));
    strip_want(cls, W, bent, NB);
    lines_check("raster.line_strip", amt_read(t, target[0], 0, 0, 4, "line_strip"), cls, W, H, color, clear,
                "line_strip: a line strip of a horizontal, a vertical and a 45-degree line draws the pixels between the ends of each, "
                "the joint of the two lines that run along the axes, and no other; the joint where the diagonal line starts is open, "
                "as the two ends are: Metal does not say which line draws a joint, and devices differ where one of the two is diagonal");
    memset(cls, PX_CLEAR, sizeof(cls));
    strip_want(cls, W, stairs, NS);
    lines_check("raster.line_strip.stairs", amt_read(t, target[1], 0, 0, 4, "line_strip"), cls, W, H, color, clear,
                "line_strip: a line strip of six lines along the axes, a staircase going right and down, draws the pixels between "
                "the ends of each, its five joints, and no other; its two ends are open");
    return true;
}

/*
 * Triangle strips. A strip of eight vertices is a band of six triangles; the second, fourth and sixth have their
 * corners in the other order, and still face the way the first does. With back faces culled a strip whose first
 * triangle is clockwise is drawn whole and one whose first triangle is counterclockwise not at all; with front faces
 * culled the other way round. Left half of a 32 x 16 target: back faces culled; right half: front faces culled.
 */
static bool raster_triangle_strip(struct amt *t)
{
    enum { W = 32, H = 16 };
    id<MTLLibrary> lib = rs_library(t, nil, "triangle_strip");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "triangle_strip");
    if (!pso)
        return false;
    id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
    NEED(target, "triangle_strip: a %d x %d RGBA8Unorm texture", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    for (int half = 0; half < 2; half++) {
        for (int ccw = 0; ccw < 2; ccw++) {
            const int x = half * 16 + 2, y = ccw ? 9 : 2;

            /* (bottom, top), (bottom, top), ... is clockwise first; (top, bottom), ... counterclockwise first */
            for (int i = 0; i < 4; i++) {
                geo_v(g, x + 4 * i, ccw ? y : y + 4, 0.5, RGBA8(255, 100 * ccw, 100 * half, 255));
                geo_v(g, x + 4 * i, ccw ? y + 4 : y, 0.5, RGBA8(255, 100 * ccw, 100 * half, 255));
            }
        }
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "triangle_strip: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA8(10, 20, 30, 255), nil, 0, nil, 0), pso, vb, &cb, "triangle_strip");
    if (!enc)
        return false;
    [enc setFrontFacingWinding:MTLWindingClockwise];
    for (int half = 0; half < 2; half++) {
        [enc setCullMode:half ? MTLCullModeFront : MTLCullModeBack];
        for (int ccw = 0; ccw < 2; ccw++)
            [enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:(NSUInteger)((half * 2 + ccw) * 8) vertexCount:8];
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "triangle_strip"))
        return false;
    uint8_t want[W * H * 4];
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 10, 20, 30, 255 });
    fill(want, W, 4, 2, 2, 14, 6, (const uint8_t[4]){ 255, 0, 0, 255 });
    fill(want, W, 4, 18, 9, 30, 13, (const uint8_t[4]){ 255, 100, 100, 255 });
    expect_bytes("raster.triangle_strip", amt_read(t, target, 0, 0, 4, "triangle_strip"), want, W, H, 4, 0,
                 "triangle_strip: a strip of six triangles is one band, and all six face the way the first does (a strip that starts "
                 "clockwise is drawn whole with back faces culled and not at all with front faces culled; the other the other way)");
    return true;
}

/*
 * The restart index of an indexed strip: 0xffff with 16-bit indices and 0xffffffff with 32-bit ones end a strip and
 * start a new one. Two quads as one indexed triangle strip, 0 1 2 3, restart, 4 5 6 7: the two quads and nothing
 * between them. For 16 bits the vertex buffer has 65536 vertices and vertex 65535 is in the middle of the target, so
 * an index 0xffff taken as a vertex would draw triangles to it. Then the same for an indexed line strip, 8 9,
 * restart, 10 11: two lines along a row with a gap between them (their ends are open, as in "lines").
 */
static bool raster_strip_restart(struct amt *t)
{
    enum { W = 32, H = 16 };
    static const uint16_t idx16[9] = { 0, 1, 2, 3, 0xffff, 4, 5, 6, 7 };
    static const uint32_t idx32[9] = { 0, 1, 2, 3, 0xffffffffu, 4, 5, 6, 7 };
    static const uint16_t line16[5] = { 8, 9, 0xffff, 10, 11 };
    static const uint32_t line32[5] = { 8, 9, 0xffffffffu, 10, 11 };
    static const int line[2][2] = { { 2, 9 }, { 22, 29 } };          /* from x to x along row 14 */
    static const uint8_t white[4] = { 255, 255, 255, 255 }, black[4] = { 0, 0, 0, 255 };
    id<MTLLibrary> lib = rs_library(t, nil, "strip_restart");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "strip_restart");
    if (!pso)
        return false;
    AMTRasterGeo *g = geo_new(W, H);
    for (int q = 0; q < 2; q++) {
        const int x = q ? 20 : 2, y = q ? 9 : 2, w = q ? 6 : 4;

        geo_v(g, x, y + 4, 0.5, RGBA8(255, 200 * q, 0, 255));
        geo_v(g, x, y, 0.5, RGBA8(255, 200 * q, 0, 255));
        geo_v(g, x + w, y + 4, 0.5, RGBA8(255, 200 * q, 0, 255));
        geo_v(g, x + w, y, 0.5, RGBA8(255, 200 * q, 0, 255));
    }
    for (int l = 0; l < 2; l++) {
        geo_v(g, line[l][0] + 0.5, 14.5, 0.5, RGBA8(255, 255, 255, 255));
        geo_v(g, line[l][1] + 0.5, 14.5, 0.5, RGBA8(255, 255, 255, 255));
    }
    id<MTLBuffer> vb = [t->dev newBufferWithLength:65536 * sizeof(struct vtx) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ib16 = [t->dev newBufferWithBytes:idx16 length:sizeof(idx16) options:MTLResourceStorageModeShared];
    id<MTLBuffer> ib32 = [t->dev newBufferWithBytes:idx32 length:sizeof(idx32) options:MTLResourceStorageModeShared];
    id<MTLBuffer> lb16 = [t->dev newBufferWithBytes:line16 length:sizeof(line16) options:MTLResourceStorageModeShared];
    id<MTLBuffer> lb32 = [t->dev newBufferWithBytes:line32 length:sizeof(line32) options:MTLResourceStorageModeShared];
    NEED(vb && ib16 && ib32 && lb16 && lb32, "strip_restart: a vertex buffer of 65536 vertices and four index buffers");
    struct vtx *v = vb.contents;
    memcpy(v, g->v, 12 * sizeof(struct vtx));
    v[65535] = (struct vtx){ 0, 0, 0.5f, 1, 0, 0, 1, 1 };
    for (int bits = 16; bits <= 32; bits += 16) {
        char rec[64];
        id<MTLTexture> target = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
        NEED(target, "strip_restart: a %d x %d RGBA8Unorm texture", W, H);
        id<MTLCommandBuffer> cb = nil;
        id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(target, RGBA8(10, 20, 30, 255), nil, 0, nil, 0), pso, vb, &cb, "strip_restart");
        if (!enc)
            return false;
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:9 indexType:bits == 16 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32
                       indexBuffer:bits == 16 ? ib16 : ib32 indexBufferOffset:0];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "strip_restart"))
            return false;
        uint8_t want[W * H * 4];
        fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 10, 20, 30, 255 });
        fill(want, W, 4, 2, 2, 6, 6, (const uint8_t[4]){ 255, 0, 0, 255 });
        fill(want, W, 4, 20, 9, 26, 13, (const uint8_t[4]){ 255, 200, 0, 255 });
        snprintf(rec, sizeof(rec), "raster.strip_restart.uint%d", bits);
        expect_bytes(rec, amt_read(t, target, 0, 0, 4, "strip_restart"), want, W, H, 4, 0, "strip_restart: an indexed triangle strip "
                     "of %d-bit indices with the restart index %s between two quads draws the two quads and nothing between them",
                     bits, bits == 16 ? "0xffff" : "0xffffffff");

        /* the line strip, into a texture of its own */
        uint8_t cls[W * H];
        char text[200];
        id<MTLTexture> target2 = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
        NEED(target2, "strip_restart: a %d x %d RGBA8Unorm texture", W, H);
        cb = nil;
        if (!(enc = rs_begin(t, rs_pass(target2, RGBA8(0, 0, 0, 255), nil, 0, nil, 0), pso, vb, &cb, "strip_restart")))
            return false;
        [enc drawIndexedPrimitives:MTLPrimitiveTypeLineStrip indexCount:5 indexType:bits == 16 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32
                       indexBuffer:bits == 16 ? lb16 : lb32 indexBufferOffset:0];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "strip_restart"))
            return false;
        memset(cls, PX_CLEAR, sizeof(cls));
        for (int l = 0; l < 2; l++)
            line_want(cls, W, line[l][0], 14, line[l][1], 14, false, false);
        snprintf(rec, sizeof(rec), "raster.strip_restart.lines_uint%d", bits);
        snprintf(text, sizeof(text), "strip_restart: an indexed line strip of %d-bit indices with the restart index between two lines "
                 "draws the two lines and nothing between them", bits);
        lines_check(rec, amt_read(t, target2, 0, 0, 4, "strip_restart"), cls, W, H, white, black, text);
    }
    return true;
}

/* --- 9. depth bias and depth clip mode ------------------------------------------------------------------------ */

/*
 * setDepthBias:slopeScale:clamp:. The bias added to a fragment's depth is
 *     depthBias * 2^(e - 23) + slopeScale * max(|dz/dx|, |dz/dy|)
 * where e is the exponent of the largest depth of the triangle (a Depth32Float attachment: the unit is the step of a
 * float at that depth) and the slopes are per pixel; a clamp above 0 is the most it may be, a clamp below 0 the least.
 * Eight 4 x 4 pixel cells of a 32 x 4 target, the depth cleared to 1:
 *   0..2  a quad at 0.5 written, then the same quad again with less: with a bias of -64 it is in front (drawn, and the
 *         depth is 0.5 - 64 * 2^-24, four times the tolerance below 0.5), with +64 and with no bias it is not
 *   3     z 0.25, bias 2^22: 0.25 + 2^22 * 2^-25 = 0.375
 *   4     the same with a clamp of 0.0625: 0.3125
 *   5     z 0.75, bias -2^21 (-0.125) with a clamp of -0.0625: 0.6875
 *   6     z from 0.25 at the cell's left to 0.5 at its right (1/16 a pixel), slope scale 2: 0.125 more than the plane
 *   7     z from 0.25 at the top to 0.5 at the bottom, slope scale -1: 0.0625 less than the plane
 * The depth within 2^-20 (DEPTH_TOLERANCE): Metal does not document the formula to the bit.
 */
static bool raster_depth_bias(struct amt *t)
{
    enum { W = 32, H = 4, CS = 4 };
    static const struct { float bias, slope, clamp; } b[8] = {
        { -64, 0, 0 }, { 64, 0, 0 }, { 0, 0, 0 }, { 4194304, 0, 0 }, { 4194304, 0, 0.0625f }, { -2097152, 0, -0.0625f }, { 0, 2, 0 }, { 0, -1, 0 },
    };
    id<MTLLibrary> lib = rs_library(t, nil, "depth_bias");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float,
                                            MTLPixelFormatInvalid, nil, "depth_bias");
    id<MTLDepthStencilState> always = rs_ds(t, MTLCompareFunctionAlways, true, NULL, NULL, "depth_bias");
    id<MTLDepthStencilState> less = rs_ds(t, MTLCompareFunctionLess, true, NULL, NULL, "depth_bias");
    if (!pso || !always || !less)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), depth = rs_target(t, MTLPixelFormatDepth32Float, W, H);
    NEED(color && depth, "depth_bias: a %d x %d RGBA8Unorm texture and a Depth32Float one", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    const float *red = RGBA8(255, 0, 0, 255), *green = RGBA8(0, 255, 0, 255);
    for (int i = 0; i < 3; i++)                 /* vertices 0.. : the quads at 0.5 that are there first */
        geo_rect(g, i * CS, 0, (i + 1) * CS, H, 0.5, red);
    for (int i = 0; i < 3; i++)                 /* 18.. : the same again, biased */
        geo_rect(g, i * CS, 0, (i + 1) * CS, H, 0.5, green);
    geo_rect(g, 3 * CS, 0, 4 * CS, H, 0.25, green);     /* 36 */
    geo_rect(g, 4 * CS, 0, 5 * CS, H, 0.25, green);     /* 42 */
    geo_rect(g, 5 * CS, 0, 6 * CS, H, 0.75, green);     /* 48 */
    geo_rect4(g, 6 * CS, 0, 7 * CS, H, (const double[4]){ 0.25, 0.5, 0.25, 0.5 }, green, green, green, green);      /* 54 */
    geo_rect4(g, 7 * CS, 0, 8 * CS, H, (const double[4]){ 0.25, 0.25, 0.5, 0.5 }, green, green, green, green);      /* 60 */
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "depth_bias: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(color, RGBA8(0, 0, 0, 255), depth, 1.0, nil, 0), pso, vb, &cb, "depth_bias");
    if (!enc)
        return false;
    [enc setDepthStencilState:always];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:18];
    for (int i = 0; i < 8; i++) {
        [enc setDepthStencilState:i < 3 ? less : always];
        [enc setDepthBias:b[i].bias slopeScale:b[i].slope clamp:b[i].clamp];
        draw6(enc, 18 + i * 6);
    }
    [enc endEncoding];
    if (!amt_commit_wait(cb, "depth_bias"))
        return false;

    uint8_t want[W * H * 4];
    float want_z[W * H];
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 0, 255, 0, 255 });
    fill(want, W, 4, CS, 0, 3 * CS, H, (const uint8_t[4]){ 255, 0, 0, 255 });
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            const int i = x / CS;
            const double plane = i < 3 ? 0.5 : i < 5 ? 0.25 : i == 5 ? 0.75 : i == 6 ? 0.25 + (x - 6 * CS + 0.5) / 16 : 0.25 + (y + 0.5) / 16;
            const double top = i < 3 ? 0.5 : i < 5 ? 0.25 : i == 5 ? 0.75 : 0.5;       /* the largest depth of the triangle */
            int e;

            frexp(top, &e);                     /* top = m * 2^e with m in [0.5, 1): the exponent of top is e - 1 */
            double bias = (double)b[i].bias * ldexp(1.0, e - 1 - 23) + (double)b[i].slope * (i >= 6 ? 1.0 / 16 : 0.0);
            if (b[i].clamp > 0)
                bias = fmin(bias, (double)b[i].clamp);
            else if (b[i].clamp < 0)
                bias = fmax(bias, (double)b[i].clamp);
            want_z[y * W + x] = (float)(i == 1 || i == 2 ? 0.5 : plane + bias);
        }
    }
    expect_bytes("raster.depth_bias.color", amt_read(t, color, 0, 0, 4, "depth_bias"), want, W, H, 4, 0,
                 "depth_bias: a quad drawn again at the same depth with less is in front with a depth bias of -64 and not with +64 or "
                 "with none");
    NSData *z = amt_read(t, depth, 0, 0, 4, "depth_bias");
    expect_floats("raster.depth_bias.depth", z.bytes, want_z, W, W * H, 1, DEPTH_TOLERANCE, "depth_bias: the depth written is the "
                  "triangle's plus depthBias * 2^(exponent - 23) + slopeScale * the largest slope, held by the clamp (8 cases)");
    return true;
}

/*
 * setDepthClipMode:. A 16 x 8 target, depth cleared to 0.5, always and written; the top row of 4-pixel-high cells
 * with MTLDepthClipModeClip (as a new encoder has it), the bottom row with MTLDepthClipModeClamp:
 *   a  a quad at z 1.5: clipped away; clamped: drawn with depth 1
 *   b  a quad at z -0.5: clipped away; clamped: drawn with depth 0
 *   c  a quad 8 pixels wide whose z goes from 0.5 at its left to 1.5 at its right: clipped where z is beyond 1, which
 *      is its right half (the centres next to the cut are at z 0.9375 and 1.0625); clamped: all of it, depth at most 1
 * The colour exactly; the depth within 2^-20 (it is interpolated in c).
 */
static bool raster_depth_clip(struct amt *t)
{
    enum { W = 16, H = 8, CS = 4 };
    id<MTLLibrary> lib = rs_library(t, nil, "depth_clip");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatDepth32Float,
                                            MTLPixelFormatInvalid, nil, "depth_clip");
    id<MTLDepthStencilState> ds = rs_ds(t, MTLCompareFunctionAlways, true, NULL, NULL, "depth_clip");
    if (!pso || !ds)
        return false;
    id<MTLTexture> color = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H), depth = rs_target(t, MTLPixelFormatDepth32Float, W, H);
    NEED(color && depth, "depth_clip: a %d x %d RGBA8Unorm texture and a Depth32Float one", W, H);
    AMTRasterGeo *g = geo_new(W, H);
    const float *c = RGBA8(0, 255, 0, 255);
    for (int row = 0; row < 2; row++) {
        geo_rect(g, 0, row * CS, CS, (row + 1) * CS, 1.5, c);
        geo_rect(g, CS, row * CS, 2 * CS, (row + 1) * CS, -0.5, c);
        geo_rect4(g, 2 * CS, row * CS, 4 * CS, (row + 1) * CS, (const double[4]){ 0.5, 1.5, 0.5, 1.5 }, c, c, c, c);
    }
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "depth_clip: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    id<MTLRenderCommandEncoder> enc = rs_begin(t, rs_pass(color, RGBA8(0, 0, 0, 255), depth, 0.5, nil, 0), pso, vb, &cb, "depth_clip");
    if (!enc)
        return false;
    [enc setDepthStencilState:ds];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:18];
    [enc setDepthClipMode:MTLDepthClipModeClamp];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:18 vertexCount:18];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "depth_clip"))
        return false;
    uint8_t want[W * H * 4];
    float want_z[W * H];
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 0, 0, 0, 255 });
    fill_f(want_z, W, 0, 0, W, H, 0.5f);
    fill(want, W, 4, 2 * CS, 0, 3 * CS, CS, (const uint8_t[4]){ 0, 255, 0, 255 });
    fill(want, W, 4, 0, CS, W, H, (const uint8_t[4]){ 0, 255, 0, 255 });
    fill_f(want_z, W, 0, CS, CS, H, 1.0f);
    fill_f(want_z, W, CS, CS, 2 * CS, H, 0.0f);
    for (int y = 0; y < H; y++) {
        for (int x = 2 * CS; x < W; x++) {
            const double z = 0.5 + (x - 2 * CS + 0.5) / 8;

            if (y >= CS || z < 1)
                want_z[y * W + x] = (float)fmin(z, 1.0);
        }
    }
    expect_bytes("raster.depth_clip.color", amt_read(t, color, 0, 0, 4, "depth_clip"), want, W, H, 4, 0,
                 "depth_clip: with depth clip mode clip what is beyond the far or before the near plane is not drawn; with clamp it is");
    NSData *z = amt_read(t, depth, 0, 0, 4, "depth_clip");
    expect_floats("raster.depth_clip.depth", z.bytes, want_z, W, W * H, 1, DEPTH_TOLERANCE,
                  "depth_clip: with clamp the depth written is held to 0..1 (1 beyond the far plane, 0 before the near plane)");
    return true;
}

/* --- 10. load and store actions, clear colours, what a pass can render to -------------------------------------- */

/*
 * Load and store actions of a colour attachment, 16 x 8 RGBA8Unorm textures:
 *   a  cleared and a quad drawn, stored; a second pass loads it and draws another quad: the clear colour and both quads
 *   b  load action DontCare and a quad over the whole target: every pixel is the quad's (what was there is not looked at)
 *   c  cleared and drawn with store action DontCare (not looked at), then a pass that clears it and stores: the clear colour
 */
static bool raster_load_store(struct amt *t)
{
    enum { W = 16, H = 8 };
    id<MTLTexture> tex[3];
    id<MTLLibrary> lib = rs_library(t, nil, "load_store");

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, "load_store");
    if (!pso)
        return false;
    for (int i = 0; i < 3; i++) {
        tex[i] = rs_target(t, MTLPixelFormatRGBA8Unorm, W, H);
        NEED(tex[i], "load_store: a %d x %d RGBA8Unorm texture", W, H);
    }
    AMTRasterGeo *g = geo_new(W, H);
    geo_rect(g, 2, 2, 6, 6, 0.5, RGBA8(255, 0, 0, 255));
    geo_rect(g, 10, 2, 14, 6, 0.5, RGBA8(0, 255, 0, 255));
    geo_rect(g, 0, 0, W, H, 0.5, RGBA8(0, 0, 255, 255));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "load_store: a vertex buffer");
    id<MTLCommandBuffer> cb = nil;
    MTLRenderPassDescriptor *pass = rs_pass(tex[0], RGBA8(10, 20, 30, 255), nil, 0, nil, 0);
    id<MTLRenderCommandEncoder> enc = rs_begin(t, pass, pso, vb, &cb, "load_store");
    if (!enc)
        return false;
    draw6(enc, 0);
    [enc endEncoding];
    pass = rs_pass(tex[0], RGBA8(99, 99, 99, 99), nil, 0, nil, 0);
    pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
    if (!(enc = rs_begin(t, pass, pso, vb, &cb, "load_store")))
        return false;
    draw6(enc, 6);
    [enc endEncoding];
    pass = rs_pass(tex[1], RGBA8(99, 99, 99, 99), nil, 0, nil, 0);
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    if (!(enc = rs_begin(t, pass, pso, vb, &cb, "load_store")))
        return false;
    draw6(enc, 12);
    [enc endEncoding];
    pass = rs_pass(tex[2], RGBA8(99, 99, 99, 99), nil, 0, nil, 0);
    pass.colorAttachments[0].storeAction = MTLStoreActionDontCare;
    if (!(enc = rs_begin(t, pass, pso, vb, &cb, "load_store")))
        return false;
    draw6(enc, 0);
    [enc endEncoding];
    if (!(enc = rs_begin(t, rs_pass(tex[2], RGBA8(40, 50, 60, 70), nil, 0, nil, 0), nil, nil, &cb, "load_store")))
        return false;
    [enc endEncoding];
    if (!amt_commit_wait(cb, "load_store"))
        return false;
    uint8_t want[W * H * 4];
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 10, 20, 30, 255 });
    fill(want, W, 4, 2, 2, 6, 6, (const uint8_t[4]){ 255, 0, 0, 255 });
    fill(want, W, 4, 10, 2, 14, 6, (const uint8_t[4]){ 0, 255, 0, 255 });
    expect_bytes("raster.load_store.load", amt_read(t, tex[0], 0, 0, 4, "load_store"), want, W, H, 4, 0,
                 "load_store: a pass with load action Load keeps what the pass before it cleared and drew, and adds its own quad");
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 0, 0, 255, 255 });
    expect_bytes("raster.load_store.dontcare", amt_read(t, tex[1], 0, 0, 4, "load_store"), want, W, H, 4, 0,
                 "load_store: after a pass with load action DontCare and a quad over the whole target every pixel is the quad's");
    fill(want, W, 4, 0, 0, W, H, (const uint8_t[4]){ 40, 50, 60, 70 });
    expect_bytes("raster.load_store.clear", amt_read(t, tex[2], 0, 0, 4, "load_store"), want, W, H, 4, 0,
                 "load_store: a texture left by a pass with store action DontCare, then cleared by a pass that stores, is the clear colour");
    return true;
}

/*
 * Clear colours, by passes that draw nothing, read back exactly: normalized (a value that is n/255 or n/65535), sRGB
 * (the clear colour is linear: the linear values of the bytes 40, 128 and 220), float (as a 16-bit and as a 32-bit
 * float holds the number) and integer formats, signed and unsigned, 8, 16 and 32 bits. The 32-bit integers include
 * values that a 32-bit float does not hold (16777217, 4294967295): a clear colour is four doubles.
 */
static bool raster_clear_colors(struct amt *t)
{
    enum { W = 4, H = 4 };
    static const struct { MTLPixelFormat format; const char *name; double c[4]; } f[] = {
        { MTLPixelFormatRGBA8Unorm, "RGBA8Unorm", { 0.2, 0.4, 0.6, 0.8 } },
        { MTLPixelFormatBGRA8Unorm, "BGRA8Unorm", { 0.2, 0.4, 0.6, 0.8 } },
        { MTLPixelFormatRGBA16Unorm, "RGBA16Unorm", { 0.2, 0.6, 1.0, 0.0 } },
        { MTLPixelFormatRGBA8Unorm_sRGB, "RGBA8Unorm_sRGB", { 0, 0, 0, 0.2 } },        /* (red, green and blue set below) */
        { MTLPixelFormatRGBA16Float, "RGBA16Float", { 1.5, -2.0, 0.25, 100.0 } },
        { MTLPixelFormatRGBA32Float, "RGBA32Float", { 0.1, -1e10, 3.5e-5, 16777216.0 } },
        { MTLPixelFormatRGBA8Uint, "RGBA8Uint", { 255, 0, 128, 7 } },
        { MTLPixelFormatRGBA16Uint, "RGBA16Uint", { 65535, 0, 1234, 40000 } },
        { MTLPixelFormatRGBA32Uint, "RGBA32Uint", { 4294967295.0, 0, 16777217, 123456789 } },
        { MTLPixelFormatRGBA8Sint, "RGBA8Sint", { -128, 127, -1, 5 } },
        { MTLPixelFormatRGBA16Sint, "RGBA16Sint", { -32768, 32767, -1234, 5 } },
        { MTLPixelFormatRGBA32Sint, "RGBA32Sint", { -2147483648.0, 2147483647, -16777217, 5 } },
    };
    enum { N = sizeof(f) / sizeof(f[0]) };
    id<MTLTexture> tex[N];
    double c[N][4];
    id<MTLCommandBuffer> cb = nil;

    for (int i = 0; i < (int)N; i++) {
        memcpy(c[i], f[i].c, sizeof(c[i]));
        if (f[i].format == MTLPixelFormatRGBA8Unorm_sRGB) {
            c[i][0] = srgb_decode(40 / 255.0);
            c[i][1] = srgb_decode(128 / 255.0);
            c[i][2] = srgb_decode(220 / 255.0);
        }
        tex[i] = rs_target(t, f[i].format, W, H);
        NEED(tex[i], "clear_colors: a %d x %d %s texture", W, H, f[i].name);
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = tex[i];
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(c[i][0], c[i][1], c[i][2], c[i][3]);
        id<MTLRenderCommandEncoder> enc = rs_begin(t, pass, nil, nil, &cb, "clear_colors");
        if (!enc)
            return false;
        [enc endEncoding];
    }
    if (!amt_commit_wait(cb, "clear_colors"))
        return false;
    for (int i = 0; i < (int)N; i++) {
        uint8_t px[16], want[W * H * 16];
        char rec[64], bytes[64];
        const int bpp = px_encode(f[i].format, c[i], px);

        fill(want, W, bpp, 0, 0, W, H, px);
        hex(bytes, sizeof(bytes), px, bpp);
        snprintf(rec, sizeof(rec), "raster.clear_colors.%s", f[i].name);
        expect_bytes(rec, amt_read(t, tex[i], 0, 0, (NSUInteger)bpp, "clear_colors"), want, W, H, bpp, 0,
                     "clear_colors: %s cleared to %.9g, %.9g, %.9g, %.9g reads back as %s", f[i].name, c[i][0], c[i][1], c[i][2], c[i][3], bytes);
    }
    return true;
}

static void pass_target(MTLRenderPassDescriptor *pass, id<MTLTexture> tex, NSUInteger level, NSUInteger slice, NSUInteger plane,
                        const uint8_t clear[4])
{
    pass.colorAttachments[0].texture = tex;
    pass.colorAttachments[0].level = level;
    pass.colorAttachments[0].slice = slice;
    pass.colorAttachments[0].depthPlane = plane;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(clear[0] / 255.0, clear[1] / 255.0, clear[2] / 255.0, clear[3] / 255.0);
}

/*
 * What a pass renders to when the attachment is not level 0 of a 2D texture: mip level 1 of slice 2 of an array
 * texture (16 x 16, 3 levels, 4 slices: the target is 8 x 8), one face of a cube (8 x 8, face 3), one depth plane of a
 * 3D texture (8 x 8 x 4, plane 2). In each case the neighbours (the levels above and below and the slices beside it;
 * the faces beside it; the other planes) are cleared to colours of their own first, and must still hold them after a
 * quad over 2..6 by 1..5 was drawn into the one.
 */
static bool target_run(struct amt *t, const char *name, MTLTextureType type)
{
    enum { S = 8, MAXN = 5 };
    static const uint8_t bg[4] = { 10, 20, 30, 255 }, quad[4] = { 200, 100, 50, 255 };
    const bool array = type == MTLTextureType2DArray, cube = type == MTLTextureTypeCube;
    const char *what = array ? "level 1 of slice 2 of a 2D array texture" : cube ? "face 3 of a cube texture" : "depth plane 2 of a 3D texture";
    /* the one drawn into first, then its neighbours: level, slice (or face), depth plane */
    const NSUInteger where[3][MAXN][3] = {
        { { 1, 2, 0 }, { 1, 1, 0 }, { 1, 3, 0 }, { 0, 2, 0 }, { 2, 2, 0 } },
        { { 0, 3, 0 }, { 0, 2, 0 }, { 0, 4, 0 }, { 0, 0, 0 }, { 0, 5, 0 } },
        { { 0, 0, 2 }, { 0, 0, 0 }, { 0, 0, 1 }, { 0, 0, 3 }, { 0, 0, 3 } },
    };
    const int k = array ? 0 : cube ? 1 : 2, n = k == 2 ? 4 : MAXN;
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];
    id<MTLLibrary> lib = rs_library(t, nil, name);

    if (!lib)
        return false;
    id<MTLRenderPipelineState> pso = rs_pso(t, lib, @"vs_main", @"fs_color", MTLPixelFormatRGBA8Unorm, MTLPixelFormatInvalid,
                                            MTLPixelFormatInvalid, nil, name);
    if (!pso)
        return false;
    td.textureType = type;
    td.pixelFormat = MTLPixelFormatRGBA8Unorm;
    td.width = array ? 2 * S : S;
    td.height = array ? 2 * S : S;
    td.depth = k == 2 ? 4 : 1;
    td.arrayLength = array ? 4 : 1;
    td.mipmapLevelCount = array ? 3 : 1;
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td];
    NEED(tex, "%s: a texture to render into %s", name, what);
    AMTRasterGeo *g = geo_new(S, S);
    geo_rect(g, 2, 1, 6, 5, 0.5, RGBA8(quad[0], quad[1], quad[2], quad[3]));
    id<MTLBuffer> vb = geo_buffer(t, g);
    NEED(vb, "%s: a vertex buffer", name);
    id<MTLCommandBuffer> cb = nil;
    for (int i = 1; i <= n; i++) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        const int j = i % n;                    /* the neighbours, then the one */

        pass_target(pass, tex, where[k][j][0], where[k][j][1], where[k][j][2], j ? (const uint8_t[4]){ (uint8_t)(50 * j), 0, (uint8_t)(250 - 50 * j), 255 } : bg);
        id<MTLRenderCommandEncoder> enc = rs_begin(t, pass, j ? nil : pso, j ? nil : vb, &cb, name);
        if (!enc)
            return false;
        if (!j)
            draw6(enc, 0);
        [enc endEncoding];
    }
    if (!amt_commit_wait(cb, name))
        return false;

    uint8_t want[4 * 2 * S * 2 * S * 4];
    char rec[96];
    snprintf(rec, sizeof(rec), "raster.%s", name);
    if (k == 2) {
        /* the whole volume in one read: plane after plane */
        for (int j = 0; j < n; j++)
            fill(want + where[k][j][2] * S * S * 4, S, 4, 0, 0, S, S, j ? (const uint8_t[4]){ (uint8_t)(50 * j), 0, (uint8_t)(250 - 50 * j), 255 } : bg);
        fill(want + 2 * S * S * 4, S, 4, 2, 1, 6, 5, quad);
        expect_bytes(rec, amt_read(t, tex, 0, 0, 4, name), want, S, S * 4, 4, 0, "%s: a quad drawn into %s is in that plane, and the "
                     "three other planes still hold what they were cleared to", name, what);
        return true;
    }
    fill(want, S, 4, 0, 0, S, S, bg);
    fill(want, S, 4, 2, 1, 6, 5, quad);
    expect_bytes(rec, amt_read(t, tex, where[k][0][0], where[k][0][1], 4, name), want, S, S, 4, 0, "%s: a quad drawn into %s is there, "
                 "on the clear colour", name, what);
    for (int j = 1; j < n; j++) {
        const int s = S * 2 >> (array ? where[k][j][0] : 1);

        fill(want, s, 4, 0, 0, s, s, (const uint8_t[4]){ (uint8_t)(50 * j), 0, (uint8_t)(250 - 50 * j), 255 });
        snprintf(rec, sizeof(rec), "raster.%s.neighbour%d", name, j);
        expect_bytes(rec, amt_read(t, tex, where[k][j][0], where[k][j][1], 4, name), want, s, s, 4, 0, "%s: level %lu of %s %lu still "
                     "holds what it was cleared to", name, (unsigned long)where[k][j][0], cube ? "face" : "slice", (unsigned long)where[k][j][1]);
    }
    return true;
}

/* --- the part -------------------------------------------------------------------------------------------------- */

bool amt_part_raster(struct amt *t)
{
    if (amt_want("raster.depth_compare")) raster_depth_compare(t);
    if (amt_want("raster.depth_write")) raster_depth_write(t);
    if (amt_want("raster.depth_clear")) raster_depth_clear(t);
    if (amt_want("raster.depth_interp")) raster_depth_interp(t);
    if (amt_want("raster.depth16")) raster_depth16(t);
    if (amt_want("raster.depth_load")) raster_depth_load(t);
    if (amt_want("raster.depth_frag")) raster_depth_frag(t);
    if (amt_want("raster.stencil_ops")) raster_stencil_ops(t);
    if (amt_want("raster.stencil_compare")) raster_stencil_compare(t);
    if (amt_want("raster.stencil_masks")) raster_stencil_masks(t);
    if (amt_want("raster.stencil_faces")) raster_stencil_faces(t);
    if (amt_want("raster.depth_stencil_d32s8")) raster_depth_stencil_d32s8(t);
    if (amt_want("raster.depth_stencil_d24s8")) raster_depth_stencil_d24s8(t);
    if (amt_want("raster.blend_factors_rgba8")) raster_blend_factors_rgba8(t);
    if (amt_want("raster.blend_factors_rgba16f")) raster_blend_factors_rgba16f(t);
    if (amt_want("raster.blend_ops_rgba8")) raster_blend_ops_rgba8(t);
    if (amt_want("raster.blend_ops_rgba16f")) raster_blend_ops_rgba16f(t);
    if (amt_want("raster.blend_source1")) raster_blend_source1(t);
    if (amt_want("raster.blend_srgb")) raster_blend_srgb(t);
    if (amt_want("raster.write_mask")) raster_write_mask(t);
    if (amt_want("raster.cull")) raster_cull(t);
    if (amt_want("raster.front_facing")) raster_front_facing(t);
    if (amt_want("raster.fill_lines")) raster_fill_lines(t);
    if (amt_want("raster.viewport")) raster_viewport(t);
    if (amt_want("raster.viewport_depth")) raster_viewport_depth(t);
    if (amt_want("raster.scissor")) raster_scissor(t);
    if (amt_want("raster.frag_position")) raster_frag_position(t);
    if (amt_want("raster.mrt_2")) raster_mrt_2(t);
    if (amt_want("raster.mrt_4")) raster_mrt_4(t);
    if (amt_want("raster.mrt_8")) raster_mrt_8(t);
    if (amt_want("raster.mrt_skip")) raster_mrt_skip(t);
    if (amt_want("raster.mrt_state")) raster_mrt_state(t);
    if (amt_want("raster.msaa_resolve_2")) msaa_resolve_run(t, 2);
    if (amt_want("raster.msaa_resolve_4")) msaa_resolve_run(t, 4);
    if (amt_want("raster.msaa_resolve_8")) msaa_resolve_run(t, 8);
    if (amt_want("raster.msaa_store_resolve")) raster_msaa_store_resolve(t);
    if (amt_want("raster.msaa_depth")) raster_msaa_depth(t);
    if (amt_want("raster.msaa_sample_mask")) raster_msaa_sample_mask(t);
    if (amt_want("raster.msaa_alpha_to_coverage")) raster_msaa_alpha_to_coverage(t);
    if (amt_want("raster.points")) raster_points(t);
    if (amt_want("raster.lines")) raster_lines(t);
    if (amt_want("raster.line_strip")) raster_line_strip(t);
    if (amt_want("raster.triangle_strip")) raster_triangle_strip(t);
    if (amt_want("raster.strip_restart")) raster_strip_restart(t);
    if (amt_want("raster.depth_bias")) raster_depth_bias(t);
    if (amt_want("raster.depth_clip")) raster_depth_clip(t);
    if (amt_want("raster.load_store")) raster_load_store(t);
    if (amt_want("raster.clear_colors")) raster_clear_colors(t);
    if (amt_want("raster.target_mip_slice")) target_run(t, "target_mip_slice", MTLTextureType2DArray);
    if (amt_want("raster.target_cube")) target_run(t, "target_cube", MTLTextureTypeCube);
    if (amt_want("raster.target_3d")) target_run(t, "target_3d", MTLTextureType3D);
    return true;
}
