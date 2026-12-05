/* SPDX-License-Identifier: MIT */
/*
 * Part "texture" of tools/arcxe-metal: textures and samplers in shaders, mipmaps, pixel formats, texture views
 * (amt.h says what the parts share and the rule they follow).
 *
 * How a test here is made. One triangle covers a small target, and the fragment shader samples the texture under
 * test at a place it computes from the pixel's own position ([[position]] is the pixel's centre, x + 0.5 and
 * y + 0.5, exactly) or takes from a table in a buffer, so that every pixel of the target is one case and the place
 * it sampled is known here to the last bit. What a pixel must be is computed here, from the texels that were
 * uploaded, by the rules Metal gives: which texel a coordinate falls in, how an address mode wraps, the weights of
 * a linear filter, which level a level of detail selects, how a format's bits become a number. Nothing is compared
 * with what a device was seen to return.
 *
 * Exact wherever Metal is: nearest filtering at texel centres, read(), the queries, the level a whole level of
 * detail selects, a format's bytes, float and integer formats sampled, values rendered at exact codes. With a
 * tolerance, said in the check, where Metal is not:
 *   2 of 255    a linear filter, between texels or between mip levels: the weights are fixed point in hardware,
 *               good to about 1/256 of the difference between two texels (at most 1 of 255), and the result is
 *               rounded to 8 bits once more (1)
 *   1 of 255    anisotropic filtering where it should change nothing; a generated mip level against the 2 x 2 box
 *               of the level above (a quarter rounded up or down)
 *   1 or 2 of 255   BC1 to BC5. S3TC and RGTC give the values between a block's two ends in real numbers (thirds,
 *               fifths, sevenths of the way) and say nothing of precision. BC1 and BC2 colours within 1: decoders
 *               widen 5:6:5 by repeating bits or by dividing, and round the thirds. BC4, BC5 and BC3's alpha
 *               within 2: Apple's GPU blends them with weights of n/64, the nearest to the sevenths and fifths,
 *               which is up to 0.43/64 of the difference between the ends away, 1.7 of 255 (it reads 145.5 where
 *               the sevenths give 144), and the result is rounded once more. BC7 is defined to the bit: exact
 *   5e-7        a normalised format sampled as a float: c / (2^n - 1), about four units in the last place of a
 *               float near 1, because Metal gives the quotient and not how it is rounded
 *   0.5/255     red, green and blue of an sRGB format sampled as a float, against the exact sRGB curve. How
 *               precisely a device follows the curve when it decodes is the hardware's: Metal does not define it
 *               (nor do Direct3D and Vulkan). Apple's GPU returns linear values of 12 bits (n/4095, within 1.2e-4
 *               of the curve), the Arc's sampler is within 0.0012 of it. Half a step of 8-bit linear light allows
 *               both and still sees a decode that is missing or wrong. (Alpha is not sRGB: 5e-7, as any unorm.)
 *   1/256 of the range   a linear filter of a 32-bit float format
 *   mip_generate_npot states its own: where a level's size is odd, Metal does not say where the filter sits.
 *
 * CPU access is to managed textures only (the card has no shared ones); depth and stencil textures are private,
 * written and read by blits. Every test makes what it needs and stops at the first thing the device does not give;
 * only the tests of the formats share something, the few shaders they all sample and render with (struct
 * tex_fmt_ctx), made by the first of them that runs.
 */
#import "amt.h"

#include <float.h>
#include <stdarg.h>

#define COUNT(a)    (sizeof(a) / sizeof((a)[0]))

#define TOL_LINEAR  2           /* of 255: see above */
#define TOL_NORM    5e-7f
#define TOL_SRGB    (0.5f / 255)
#define WHY_LINEAR  "linear weights are good to about 1/256, and the result is rounded to 8 bits"

/* --- what the tests share ------------------------------------------------------------------------------------ */

/*
 * Every shader source starts with this: a triangle that covers the target (no vertex buffer), with uv from 0,0 at
 * the top left to 1,1 at the bottom right, and the parameters of a draw.
 */
#define TEX_HEAD \
    "#include <metal_stdlib>\n" \
    "using namespace metal;\n" \
    "struct VOut {\n" \
    "    float4 pos [[position]];\n" \
    "    float2 uv;\n" \
    "};\n" \
    "struct Par {\n" \
    "    float4 a;\n" \
    "    float4 b;\n" \
    "};\n" \
    "vertex VOut tex_vs(uint vid [[vertex_id]])\n" \
    "{\n" \
    "    VOut out;\n" \
    "    float2 p = float2(float((vid << 1) & 2), float(vid & 2));\n" \
    "    out.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);\n" \
    "    out.uv = float2(p.x, 1.0 - p.y);\n" \
    "    return out;\n" \
    "}\n"

/* A 2D texture sampled at position * a.xy + a.zw: the derivatives are a.xy for every pixel, exactly. */
#define TEX_FS_AFFINE \
    "fragment float4 fs_affine(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n" \
    "                          constant Par &p [[buffer(0)]])\n" \
    "{\n" \
    "    return tex.sample(smp, in.pos.xy * p.a.xy + p.a.zw);\n" \
    "}\n"

static NSString *tex_source(const char *body)
{
    return [NSString stringWithFormat:@"%s%s", TEX_HEAD, body];
}

static id<MTLTexture> tex_new(struct amt *t, MTLTextureType type, MTLPixelFormat format, NSUInteger w, NSUInteger h, NSUInteger d,
                              NSUInteger slices, NSUInteger levels, MTLTextureUsage usage, MTLStorageMode mode)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];

    td.textureType = type;
    td.pixelFormat = format;
    td.width = w;
    td.height = h;
    td.depth = d;
    td.arrayLength = slices;
    td.mipmapLevelCount = levels;
    td.usage = usage;
    td.storageMode = mode;
    return [t->dev newTextureWithDescriptor:td];
}

static MTLSamplerDescriptor *tex_sd(MTLSamplerMinMagFilter minf, MTLSamplerMinMagFilter magf, MTLSamplerMipFilter mipf,
                                    MTLSamplerAddressMode addr)
{
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];

    sd.minFilter = minf;
    sd.magFilter = magf;
    sd.mipFilter = mipf;
    sd.sAddressMode = sd.tAddressMode = sd.rAddressMode = addr;
    return sd;
}

static id<MTLSamplerState> tex_sampler(struct amt *t, MTLSamplerMinMagFilter minmag, MTLSamplerMipFilter mipf, MTLSamplerAddressMode addr)
{
    return [t->dev newSamplerStateWithDescriptor:tex_sd(minmag, minmag, mipf, addr)];
}

static id<MTLSamplerState> tex_nearest(struct amt *t)
{
    return tex_sampler(t, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge);
}

/*
 * The texels the tests upload, RGBA8, for one level and one slice (or face) of a texture: every texel another
 * value, and another one in every level and slice. TEX_CONTRAST is the pattern for the weights of a filter:
 * neighbours differ by all of 255.
 */
#define TEX_CONTRAST 1000

static void tex_pattern(uint8_t *out, unsigned seed, unsigned level, unsigned slice, unsigned w, unsigned h, unsigned d)
{
    for (unsigned z = 0; z < d; z++) {
        for (unsigned y = 0; y < h; y++) {
            for (unsigned x = 0; x < w; x++) {
                uint8_t *p = out + 4 * ((z * h + y) * w + x);

                if (seed == TEX_CONTRAST) {
                    p[0] = ((x ^ y ^ z) & 1) ? 255 : 0;
                    p[1] = (x & 1) ? 0 : 255;
                    p[2] = (y & 1) ? 255 : 0;
                    p[3] = (uint8_t)(255 - (x * 5 + y * 23 + z * 59 + slice * 7) % 256);
                } else {
                    p[0] = (uint8_t)(x * 29 + slice * 61 + seed * 7 + 5);
                    p[1] = (uint8_t)(y * 37 + z * 53 + level * 101 + 11);
                    p[2] = (uint8_t)((x + 3 * y) * 13 + z * 71 + slice * 17 + level * 43 + 3);
                    p[3] = (uint8_t)(255 - x * 9 - y * 5 - z * 3 - slice * 19 - level * 31);
                }
            }
        }
    }
}

/* The pattern into every level and every slice (or face) of a managed RGBA8 texture. */
static void tex_fill(id<MTLTexture> tex, unsigned seed)
{
    const unsigned slices = tex.textureType == MTLTextureTypeCube ? 6 : (unsigned)tex.arrayLength;
    const bool volume = tex.textureType == MTLTextureType3D;

    for (unsigned level = 0; level < tex.mipmapLevelCount; level++) {
        const unsigned w = MAX((unsigned)tex.width >> level, 1u), h = MAX((unsigned)tex.height >> level, 1u);
        const unsigned d = MAX((unsigned)tex.depth >> level, 1u);
        uint8_t *px = malloc(w * h * d * 4);

        for (unsigned slice = 0; slice < slices; slice++) {
            tex_pattern(px, seed, level, slice, w, h, d);
            [tex replaceRegion:MTLRegionMake3D(0, 0, 0, w, h, d) mipmapLevel:level slice:slice withBytes:px bytesPerRow:w * 4
                 bytesPerImage:volume ? w * h * 4 : 0];
        }
        free(px);
    }
}

/* One draw: a triangle over a new w x h target of `format`, with these things bound, and the target read back. */
struct tex_draw {
    id<MTLRenderPipelineState> pso;
    MTLPixelFormat format;
    NSUInteger w, h;
    NSUInteger bpp;                     /* of the target; 0: 4, or 16 for the RGBA32 formats */
    id<MTLTexture> tex[4];              /* fragment textures 0 to 3 */
    id<MTLSamplerState> smp[2];         /* fragment samplers 0 and 1 */
    const void *par;                    /* fragment buffer 0: copied into a shared buffer */
    size_t par_len;
    id<MTLTexture> vtex;                /* vertex texture 0 */
    id<MTLSamplerState> vsmp;           /* vertex sampler 0 */
    NSUInteger vertices;                /* 0: the three of tex_vs */
};

static NSData *tex_draw(struct amt *t, const struct tex_draw *d, const char *what)
{
    const bool wide = d->format == MTLPixelFormatRGBA32Float || d->format == MTLPixelFormatRGBA32Uint ||
                      d->format == MTLPixelFormatRGBA32Sint;
    id<MTLTexture> target = amt_texture2d(t, d->format, d->w, d->h, MTLTextureUsageRenderTarget);
    id<MTLBuffer> par = nil;

    if (!d->pso)
        return nil;                     /* (said when the pipeline state was asked for) */
    if (d->par)
        par = [t->dev newBufferWithBytes:d->par length:d->par_len options:MTLResourceStorageModeShared];
    if (!target || (d->par && !par)) {
        amt_check(0, "%s: a %lu x %lu target to draw into%s", what, (unsigned long)d->w, (unsigned long)d->h,
                  d->par ? " and a shared buffer for the shader's parameters" : "");
        return nil;
    }
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0.2, 0.4, 0.6, 0.8)];

    if (!enc) {
        amt_check(0, "%s: a render encoder for the target", what);
        return nil;
    }
    [enc setRenderPipelineState:d->pso];
    for (unsigned i = 0; i < COUNT(d->tex); i++)
        if (d->tex[i])
            [enc setFragmentTexture:d->tex[i] atIndex:i];
    for (unsigned i = 0; i < COUNT(d->smp); i++)
        if (d->smp[i])
            [enc setFragmentSamplerState:d->smp[i] atIndex:i];
    if (par)
        [enc setFragmentBuffer:par offset:0 atIndex:0];
    if (d->vtex)
        [enc setVertexTexture:d->vtex atIndex:0];
    if (d->vsmp)
        [enc setVertexSamplerState:d->vsmp atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:d->vertices ? d->vertices : 3];
    [enc endEncoding];
    if (!amt_commit_wait(cb, what))
        return nil;
    return amt_read(t, target, 0, 0, d->bpp ? d->bpp : wide ? 16 : 4, what);
}

/*
 * The check of what was read back against what it must be, n bytes, each within tol (0: exactly), and its record
 * (record may be NULL). The text says what was compared; how close, and the first byte that is not, are added.
 */
static bool tex_same(const void *got_, size_t got_n, const void *want_, size_t n, int tol, const char *record, const char *fmt, ...)
    __attribute__((format(printf, 7, 8)));
static bool tex_same(const void *got_, size_t got_n, const void *want_, size_t n, int tol, const char *record, const char *fmt, ...)
{
    const uint8_t *got = got_, *want = want_;
    char what[320], where[96] = "";
    va_list ap;
    int worst = 0;

    va_start(ap, fmt);
    vsnprintf(what, sizeof(what), fmt, ap);
    va_end(ap);
    if (!got || got_n < n) {
        amt_check(0, "%s: %zu bytes read back, %zu are needed", what, got ? got_n : 0, n);
        return false;
    }
    const size_t bad = amt_diff_u8(got, want, n, tol, &worst);

    for (size_t i = 0; bad && i < n; i++) {
        if (abs((int)got[i] - (int)want[i]) > tol) {
            snprintf(where, sizeof(where), "; byte %zu reads %u, should be %u", i, got[i], want[i]);
            break;
        }
    }
    if (record)
        amt_record(record, tol ? 'U' : 'B', tol, got, n);
    if (tol)
        amt_check(!bad, "%s: within %d of 255 (worst %d; %zu of %zu bytes off%s)", what, tol, worst, bad, n, where);
    else
        amt_check(!bad, "%s: exactly (%zu of %zu bytes differ%s)", what, bad, n, where);
    return !bad;
}

/* The same for n 32-bit floats, each within tol (0: exactly). */
static bool tex_same_f(const void *got_, size_t got_n, const float *want, size_t n, float tol, const char *record, const char *fmt, ...)
    __attribute__((format(printf, 7, 8)));
static bool tex_same_f(const void *got_, size_t got_n, const float *want, size_t n, float tol, const char *record, const char *fmt, ...)
{
    char what[320], where[112] = "";
    va_list ap;
    float worst = 0;

    va_start(ap, fmt);
    vsnprintf(what, sizeof(what), fmt, ap);
    va_end(ap);
    if (!got_ || got_n < n * 4) {
        amt_check(0, "%s: %zu bytes read back, %zu are needed", what, got_ ? got_n : 0, n * 4);
        return false;
    }
    float *got = malloc(n * 4);

    memcpy(got, got_, n * 4);
    const size_t bad = amt_diff_f32(got, want, n, tol, &worst);

    for (size_t i = 0; bad && i < n; i++) {
        if (isnan(got[i]) != isnan(want[i]) || !(fabsf(got[i] - want[i]) <= tol)) {
            snprintf(where, sizeof(where), "; float %zu reads %.9g, should be %.9g", i, got[i], want[i]);
            break;
        }
    }
    if (record)
        amt_record(record, 'F', tol, got, n * 4);
    if (tol > 0)
        amt_check(!bad, "%s: within %g (worst %g; %zu of %zu floats off%s)", what, tol, worst, bad, n, where);
    else
        amt_check(!bad, "%s: exactly (%zu of %zu floats differ%s)", what, bad, n, where);
    free(got);
    return !bad;
}

/* The same for RGBA8 pixels where the channels have each their own tolerance; recorded with the largest of them. */
static bool tex_same_rgba(const void *got_, size_t got_n, const void *want_, size_t pixels, const int tol[4], const char *record,
                          const char *fmt, ...) __attribute__((format(printf, 7, 8)));
static bool tex_same_rgba(const void *got_, size_t got_n, const void *want_, size_t pixels, const int tol[4], const char *record,
                          const char *fmt, ...)
{
    const uint8_t *got = got_, *want = want_;
    const int most = MAX(MAX(tol[0], tol[1]), MAX(tol[2], tol[3]));
    char what[400], where[96] = "";
    va_list ap;
    int worst[4] = { 0, 0, 0, 0 };
    size_t bad = 0;

    va_start(ap, fmt);
    vsnprintf(what, sizeof(what), fmt, ap);
    va_end(ap);
    if (!got || got_n < pixels * 4) {
        amt_check(0, "%s: %zu bytes read back, %zu are needed", what, got ? got_n : 0, pixels * 4);
        return false;
    }
    for (size_t i = 0; i < pixels * 4; i++) {
        const int d = abs((int)got[i] - (int)want[i]);

        worst[i & 3] = MAX(worst[i & 3], d);
        if (d > tol[i & 3] && !bad++)
            snprintf(where, sizeof(where), "; byte %zu reads %u, should be %u", i, got[i], want[i]);
    }
    if (record)
        amt_record(record, most ? 'U' : 'B', most, got, pixels * 4);
    amt_check(!bad, "%s: red, green, blue, alpha within %d, %d, %d, %d of 255 (worst %d, %d, %d, %d; %zu of %zu bytes off%s)", what,
              tol[0], tol[1], tol[2], tol[3], worst[0], worst[1], worst[2], worst[3], bad, pixels * 4, where);
    return !bad;
}

/* Rows of w * bpp bytes from memory into level 0 of a texture the CPU cannot write (a private one): a blit from a
 * shared buffer. options: which plane of a depth and stencil texture. */
static bool tex_blit_write(struct amt *t, id<MTLTexture> tex, const void *bytes, NSUInteger bpp, MTLBlitOption options, const char *what)
{
    const NSUInteger w = tex.width, h = tex.height;
    id<MTLBuffer> buf = [t->dev newBufferWithBytes:bytes length:w * h * bpp options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

    if (!buf || !blit) {
        amt_check(0, "%s: a shared buffer of %lu bytes and a blit encoder to copy it into the texture", what,
                  (unsigned long)(w * h * bpp));
        [blit endEncoding];
        return false;
    }
    [blit copyFromBuffer:buf sourceOffset:0 sourceBytesPerRow:w * bpp sourceBytesPerImage:w * h * bpp sourceSize:MTLSizeMake(w, h, 1)
               toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0) options:options];
    [blit endEncoding];
    return amt_commit_wait(cb, what);
}

/* Level 0 of a 2D texture into memory by a blit, `rows` rows of row_bytes (rows of blocks for a compressed format);
 * options: which plane of a depth and stencil texture. */
static NSData *tex_blit_read(struct amt *t, id<MTLTexture> tex, NSUInteger row_bytes, NSUInteger rows, MTLBlitOption options,
                             const char *what)
{
    const NSUInteger bytes = row_bytes * rows;
    id<MTLBuffer> buf = [t->dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

    if (!buf || !blit) {
        amt_check(0, "%s: a shared buffer of %lu bytes and a blit encoder to read the texture back", what, (unsigned long)bytes);
        [blit endEncoding];
        return nil;
    }
    memset(buf.contents, 0x5a, bytes);
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(tex.width, tex.height, 1) toBuffer:buf destinationOffset:0 destinationBytesPerRow:row_bytes
 destinationBytesPerImage:bytes options:options];
    [blit endEncoding];
    if (!amt_commit_wait(cb, what))
        return nil;
    return [NSData dataWithBytes:buf.contents length:bytes];
}

/* --- the sampler, on the CPU ---------------------------------------------------------------------------------- */

struct tex_img {
    int w, h, d;                        /* d > 1: a 3D texture */
    const uint8_t *px;                  /* RGBA8, w * h * d texels */
};

struct tex_smp {
    bool linear;
    MTLSamplerAddressMode s, t, r;
    float border[4];                    /* what a texel outside is, for clampToZero and clampToBorderColor */
};

#define TEX_OUTSIDE (-1)

/* The texel that index i of an axis of n texels is, by the address mode; TEX_OUTSIDE: the border. */
static int tex_wrap(int i, int n, MTLSamplerAddressMode mode)
{
    int j;

    switch (mode) {
    case MTLSamplerAddressModeClampToEdge:
        return i < 0 ? 0 : i >= n ? n - 1 : i;
    case MTLSamplerAddressModeMirrorClampToEdge:        /* mirrored once about 0, then clamped */
        j = i < 0 ? -1 - i : i;
        return j >= n ? n - 1 : j;
    case MTLSamplerAddressModeRepeat:
        return ((i % n) + n) % n;
    case MTLSamplerAddressModeMirrorRepeat:             /* 0 1 2 3 3 2 1 0 0 1 ... */
        j = ((i % (2 * n)) + 2 * n) % (2 * n);
        return j < n ? j : 2 * n - 1 - j;
    default:                                            /* clampToZero, clampToBorderColor */
        return i < 0 || i >= n ? TEX_OUTSIDE : i;
    }
}

/*
 * What sampling an RGBA8 texture at u, v (and w) gives, as the 8-bit value an RGBA8Unorm target stores. Nearest:
 * the texel the coordinate falls in. Linear: the two texels on each axis whose centres are either side of the
 * coordinate, weighted by how near each is. Each texel index goes through the address mode on its own.
 */
static void tex_sample(const struct tex_img *im, const struct tex_smp *sm, double u, double v, double w, uint8_t out[4])
{
    const double c[3] = { u * im->w, v * im->h, w * im->d };
    const int size[3] = { im->w, im->h, im->d };
    const MTLSamplerAddressMode mode[3] = { sm->s, sm->t, sm->r };
    int first[3], taps[3];
    double frac[3], sum[4] = { 0, 0, 0, 0 };

    for (int a = 0; a < 3; a++) {
        if (a == 2 && im->d == 1) {
            first[a] = 0, taps[a] = 1, frac[a] = 0;
        } else if (sm->linear) {
            const double p = c[a] - 0.5;

            first[a] = (int)floor(p), taps[a] = 2, frac[a] = p - floor(p);
        } else {
            first[a] = (int)floor(c[a]), taps[a] = 1, frac[a] = 0;
        }
    }
    for (int dz = 0; dz < taps[2]; dz++) {
        for (int dy = 0; dy < taps[1]; dy++) {
            for (int dx = 0; dx < taps[0]; dx++) {
                const int tap[3] = { dx, dy, dz };
                int at[3];
                double weight = 1;
                bool outside = false;

                for (int a = 0; a < 3; a++) {
                    if (taps[a] == 2)
                        weight *= tap[a] ? frac[a] : 1 - frac[a];
                    at[a] = a == 2 && im->d == 1 ? 0 : tex_wrap(first[a] + tap[a], size[a], mode[a]);
                    outside |= at[a] == TEX_OUTSIDE;
                }
                for (int ch = 0; ch < 4; ch++)
                    sum[ch] += weight * (outside ? sm->border[ch] : im->px[4 * ((at[2] * im->h + at[1]) * im->w + at[0]) + ch] / 255.0);
            }
        }
    }
    for (int ch = 0; ch < 4; ch++)
        out[ch] = (uint8_t)lround(sum[ch] * 255.0);
}

/* --- sampling each kind of texture ---------------------------------------------------------------------------- */

static const char g_fs_basic[] =
    "fragment float4 fs_uv(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
    "{\n"
    "    return tex.sample(smp, in.uv);\n"
    "}\n"
    TEX_FS_AFFINE;

/* A 2D texture drawn one texel to a pixel: with the uv the vertex shader gives, and with the pixel's position. */
static bool texture_sample_2d(struct amt *t)
{
    enum { W = 8, H = 4 };
    const float par[8] = { 1.0f / W, 1.0f / H, 0, 0 };
    uint8_t want[W * H * 4];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_basic), "sample_2d");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, W, H, 1, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex && tex.width == W && tex.height == H && tex.textureType == MTLTextureType2D, "sample_2d: a managed %d x %d RGBA8Unorm texture",
         W, H);
    id<MTLSamplerState> smp = tex_nearest(t);
    NEED(smp, "sample_2d: a sampler state (nearest, clamp to edge)");
    tex_fill(tex, 1);
    tex_pattern(want, 1, 0, 0, W, H, 1);

    id<MTLRenderPipelineState> uv = amt_pipeline(t, lib, @"tex_vs", @"fs_uv", MTLPixelFormatRGBA8Unorm, nil, "sample_2d");
    id<MTLRenderPipelineState> affine = amt_pipeline(t, lib, @"tex_vs", @"fs_affine", MTLPixelFormatRGBA8Unorm, nil, "sample_2d");
    struct tex_draw d = { .pso = uv, .format = MTLPixelFormatRGBA8Unorm, .w = W, .h = H, .tex = { tex }, .smp = { smp } };
    NSData *got = tex_draw(t, &d, "sample_2d");

    if (got)
        tex_same(got.bytes, got.length, want, sizeof(want), 0, "texture.sample_2d.varying",
                 "sample_2d: %d x %d texels drawn one to a pixel with the vertex shader's uv are the texels uploaded", W, H);
    d.pso = affine;
    d.par = par;
    d.par_len = sizeof(par);
    got = tex_draw(t, &d, "sample_2d");
    if (got)
        tex_same(got.bytes, got.length, want, sizeof(want), 0, "texture.sample_2d.position",
                 "sample_2d: and with uv made of the pixel's position");
    return true;
}

static const char g_fs_array[] =
    "fragment float4 fs_array(VOut in [[stage_in]], texture2d_array<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
    "{\n"
    "    uint slice = uint(in.pos.y) / 4;\n"
    "    float2 uv = float2(in.pos.x, in.pos.y - float(slice * 4)) * 0.25;\n"
    "    return tex.sample(smp, uv, slice);\n"
    "}\n";

/* A 2D array: the target is the slices one under the other, each selected by its index. */
static bool texture_sample_2d_array(struct amt *t)
{
    enum { N = 4, SLICES = 5 };
    uint8_t want[N * N * SLICES * 4];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_array), "sample_2d_array");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, N, N, 1, SLICES, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex && tex.arrayLength == SLICES && tex.textureType == MTLTextureType2DArray,
         "sample_2d_array: a managed %d x %d RGBA8Unorm array of %d slices", N, N, SLICES);
    id<MTLSamplerState> smp = tex_nearest(t);
    NEED(smp, "sample_2d_array: a sampler state (nearest, clamp to edge)");
    tex_fill(tex, 2);
    for (unsigned s = 0; s < SLICES; s++)
        tex_pattern(want + s * N * N * 4, 2, 0, s, N, N, 1);

    struct tex_draw d = { .pso = amt_pipeline(t, lib, @"tex_vs", @"fs_array", MTLPixelFormatRGBA8Unorm, nil, "sample_2d_array"),
                          .format = MTLPixelFormatRGBA8Unorm, .w = N, .h = N * SLICES, .tex = { tex }, .smp = { smp } };
    NSData *got = tex_draw(t, &d, "sample_2d_array");

    if (!got)
        return false;
    tex_same(got.bytes, got.length, want, sizeof(want), 0, "texture.sample_2d_array",
             "sample_2d_array: each of the %d slices, selected by its index, is the texels uploaded into it", SLICES);
    return true;
}

/* A texture sampled at the place a table gives for each pixel: xyz the coordinate, w (of every entry) the target's
 * width. A cube, and a 3D texture. */
static const char g_fs_cube[] =
    "fragment float4 fs_cube(VOut in [[stage_in]], texturecube<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n"
    "                        const device float4 *at [[buffer(0)]])\n"
    "{\n"
    "    uint i = uint(in.pos.y) * uint(at[0].w) + uint(in.pos.x);\n"
    "    return tex.sample(smp, at[i].xyz);\n"
    "}\n";

static const char g_fs_3d[] =
    "fragment float4 fs_3d(VOut in [[stage_in]], texture3d<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n"
    "                      const device float4 *at [[buffer(0)]])\n"
    "{\n"
    "    uint i = uint(in.pos.y) * uint(at[0].w) + uint(in.pos.x);\n"
    "    return tex.sample(smp, at[i].xyz);\n"
    "}\n";

/*
 * The direction that points at sc, tc (each -1 to 1) of a face of a cube map. The face is the axis of the largest
 * component and its sign, in the order +X -X +Y -Y +Z -Z; on it s and t run as the comments say, and the texture
 * coordinate is (sc / |major| + 1) / 2, (tc / |major| + 1) / 2.
 */
static void cube_dir(unsigned face, float sc, float tc, float out[3])
{
    const float dir[6][3] = {
        { 1, -tc, -sc },                /* +X: s = -z, t = -y */
        { -1, -tc, sc },                /* -X: s = +z, t = -y */
        { sc, 1, tc },                  /* +Y: s = +x, t = +z */
        { sc, -1, -tc },                /* -Y: s = +x, t = -z */
        { sc, -tc, 1 },                 /* +Z: s = +x, t = -y */
        { -sc, -tc, -1 },               /* -Z: s = -x, t = -y */
    };

    memcpy(out, dir[face], sizeof(dir[face]));
}

/* A cube: every texel of every face by the direction that points at its centre; and the middle of each face with
 * a linear filter. */
static bool texture_sample_cube(struct amt *t)
{
    enum { N = 4 };
    static const float scale[6] = { 1, 2, 0.5f, 4, 3, 0.25f };      /* the direction's length does not matter */
    uint8_t texels[6 * N * N * 4], middle[6 * 4];
    float dirs[6 * N * N][4], centres[6][4];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_cube), "sample_cube");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureTypeCube, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex && tex.textureType == MTLTextureTypeCube, "sample_cube: a managed RGBA8Unorm cube of %d x %d faces", N, N);
    id<MTLSamplerState> nearest = tex_nearest(t);
    id<MTLSamplerState> linear = tex_sampler(t, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge);
    NEED(nearest && linear, "sample_cube: two sampler states (nearest, linear)");
    tex_fill(tex, 3);
    for (unsigned face = 0; face < 6; face++) {
        const uint8_t *f = texels + face * N * N * 4;

        tex_pattern(texels + face * N * N * 4, 3, 0, face, N, N, 1);
        for (unsigned j = 0; j < N; j++) {
            for (unsigned i = 0; i < N; i++) {
                float *d = dirs[(face * N + j) * N + i];

                cube_dir(face, 2 * (i + 0.5f) / N - 1, 2 * (j + 0.5f) / N - 1, d);
                for (int a = 0; a < 3; a++)
                    d[a] *= scale[face];
                d[3] = N;
            }
        }
        cube_dir(face, 0, 0, centres[face]);
        centres[face][3] = 6;
        for (int ch = 0; ch < 4; ch++)      /* the four texels round the middle, a quarter of each */
            middle[face * 4 + ch] = (uint8_t)lround((f[4 * ((N / 2 - 1) * N + N / 2 - 1) + ch] + f[4 * ((N / 2 - 1) * N + N / 2) + ch] +
                                                     f[4 * (N / 2 * N + N / 2 - 1) + ch] + f[4 * (N / 2 * N + N / 2) + ch]) / 4.0);
    }

    struct tex_draw d = { .pso = amt_pipeline(t, lib, @"tex_vs", @"fs_cube", MTLPixelFormatRGBA8Unorm, nil, "sample_cube"),
                          .format = MTLPixelFormatRGBA8Unorm, .w = N, .h = 6 * N, .tex = { tex }, .smp = { nearest },
                          .par = dirs, .par_len = sizeof(dirs) };
    NSData *got = tex_draw(t, &d, "sample_cube");

    if (!got)
        return false;
    tex_same(got.bytes, got.length, texels, sizeof(texels), 0, "texture.sample_cube.faces",
             "sample_cube: every texel of the six faces, by the direction that points at its centre");
    d.w = 6;
    d.h = 1;
    d.smp[0] = linear;
    d.par = centres;
    d.par_len = sizeof(centres);
    got = tex_draw(t, &d, "sample_cube");
    if (got)
        tex_same(got.bytes, got.length, middle, sizeof(middle), TOL_LINEAR, "texture.sample_cube.middle",
                 "sample_cube: the middle of each face with a linear filter is its four middle texels, a quarter of each (" WHY_LINEAR ")");
    return true;
}

/* A 3D texture: every texel of every plane; and between planes with a linear filter. */
static bool texture_sample_3d(struct amt *t)
{
    enum { W = 4, H = 4, D = 3, ROWS = 5 };
    /* where along the depth, in planes: 0.5 is half way from plane 0 to plane 1, 0.25 a quarter of the way */
    static const float between[ROWS] = { 0.5f, 0.25f, 1.5f, 1.25f, 2.0f };
    static uint8_t texels[W * H * D * 4], want[W * ROWS * 4];
    float at[W * H * D][4], at2[W * ROWS][4];
    const struct tex_img img = { W, H, D, texels };
    const struct tex_smp model = { true, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToEdge,
                                   { 0, 0, 0, 0 } };
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_3d), "sample_3d");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType3D, MTLPixelFormatRGBA8Unorm, W, H, D, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex && tex.textureType == MTLTextureType3D && tex.depth == D, "sample_3d: a managed %d x %d x %d RGBA8Unorm 3D texture", W, H, D);
    id<MTLSamplerState> nearest = tex_nearest(t);
    id<MTLSamplerState> linear = tex_sampler(t, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge);
    NEED(nearest && linear, "sample_3d: two sampler states (nearest, linear)");
    tex_fill(tex, 4);
    tex_pattern(texels, 4, 0, 0, W, H, D);
    for (unsigned z = 0; z < D; z++) {
        for (unsigned y = 0; y < H; y++) {
            for (unsigned x = 0; x < W; x++) {
                float *p = at[(z * H + y) * W + x];

                p[0] = (x + 0.5f) / W, p[1] = (y + 0.5f) / H, p[2] = (z + 0.5f) / D, p[3] = W;
            }
        }
    }
    for (unsigned row = 0; row < ROWS; row++) {
        for (unsigned x = 0; x < W; x++) {
            float *p = at2[row * W + x];

            p[0] = (x + 0.5f) / W, p[1] = ((x + row) % H + 0.5f) / H, p[2] = (between[row] + 0.5f) / D, p[3] = W;
            tex_sample(&img, &model, p[0], p[1], p[2], want + 4 * (row * W + x));
        }
    }

    struct tex_draw d = { .pso = amt_pipeline(t, lib, @"tex_vs", @"fs_3d", MTLPixelFormatRGBA8Unorm, nil, "sample_3d"),
                          .format = MTLPixelFormatRGBA8Unorm, .w = W, .h = H * D, .tex = { tex }, .smp = { nearest },
                          .par = at, .par_len = sizeof(at) };
    NSData *got = tex_draw(t, &d, "sample_3d");

    if (!got)
        return false;
    tex_same(got.bytes, got.length, texels, sizeof(texels), 0, "texture.sample_3d.planes",
             "sample_3d: every texel of the %d depth planes, sampled at its centre", D);
    d.h = ROWS;
    d.smp[0] = linear;
    d.par = at2;
    d.par_len = sizeof(at2);
    got = tex_draw(t, &d, "sample_3d");
    if (got)
        tex_same(got.bytes, got.length, want, sizeof(want), TOL_LINEAR, "texture.sample_3d.between",
                 "sample_3d: between two planes (a half and a quarter of the way) a linear filter gives both, weighted (" WHY_LINEAR ")");
    return true;
}

/* --- read() and the queries ----------------------------------------------------------------------------------- */

static const char g_fs_read_2d[] =
    "fragment float4 fs_read(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    return tex.read(uint2(in.pos.xy), uint(p.a.x));\n"
    "}\n";

static const char g_fs_read_array[] =
    "fragment float4 fs_read(VOut in [[stage_in]], texture2d_array<float> tex [[texture(0)]])\n"
    "{\n"
    "    uint2 q = uint2(in.pos.xy);\n"
    "    return tex.read(uint2(q.x, q.y % 4), q.y / 4, 0);\n"
    "}\n";

static const char g_fs_read_cube[] =
    "fragment float4 fs_read(VOut in [[stage_in]], texturecube<float> tex [[texture(0)]])\n"
    "{\n"
    "    uint2 q = uint2(in.pos.xy);\n"
    "    return tex.read(uint2(q.x, q.y % 4), q.y / 4, 0);\n"
    "}\n";

static const char g_fs_read_3d[] =
    "fragment float4 fs_read(VOut in [[stage_in]], texture3d<float> tex [[texture(0)]])\n"
    "{\n"
    "    uint2 q = uint2(in.pos.xy);\n"
    "    return tex.read(uint3(q.x, q.y % 4, q.y / 4), 0);\n"
    "}\n";

/* read() of a 2D texture, levels 0 and 1. */
static bool texture_read_2d(struct amt *t)
{
    enum { W = 8, H = 4 };
    uint8_t want[W * H * 4];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_read_2d), "read_2d");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, W, H, 1, 1, 2, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex && tex.mipmapLevelCount == 2, "read_2d: a managed %d x %d RGBA8Unorm texture of 2 levels", W, H);
    tex_fill(tex, 5);
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"tex_vs", @"fs_read", MTLPixelFormatRGBA8Unorm, nil, "read_2d");

    for (unsigned level = 0; level < 2; level++) {
        const unsigned w = W >> level, h = H >> level;
        const float par[8] = { (float)level };
        struct tex_draw d = { .pso = pso, .format = MTLPixelFormatRGBA8Unorm, .w = w, .h = h, .tex = { tex },
                              .par = par, .par_len = sizeof(par) };
        NSData *got = tex_draw(t, &d, "read_2d");

        if (!got)
            return false;
        tex_pattern(want, 5, level, 0, w, h, 1);
        tex_same(got.bytes, got.length, want, w * h * 4, 0, level ? "texture.read_2d.level1" : "texture.read_2d.level0",
                 "read_2d: read(coord, %u) of every texel of level %u (%u x %u) is the texel uploaded", level, level, w, h);
    }
    return true;
}

/* read() of the kinds that have a third index: the slice of an array, the face of a cube, the plane of a 3D
 * texture. The target is the slices (faces, planes) one under the other. */
static bool texture_read_layers(struct amt *t, MTLTextureType type, const char *name, const char *source, unsigned layers, unsigned seed)
{
    enum { N = 4 };
    static uint8_t want[N * N * 6 * 4];
    const bool volume = type == MTLTextureType3D, cube = type == MTLTextureTypeCube;
    char record[64];
    id<MTLLibrary> lib = amt_library(t, tex_source(source), name);

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, type, MTLPixelFormatRGBA8Unorm, N, N, volume ? layers : 1, volume || cube ? 1 : layers, 1,
                                 MTLTextureUsageShaderRead, MTLStorageModeManaged);
    NEED(tex && tex.textureType == type, "%s: a managed %d x %d RGBA8Unorm texture of %u %s", name, N, N, layers,
         volume ? "planes" : cube ? "faces" : "slices");
    tex_fill(tex, seed);
    if (volume)
        tex_pattern(want, seed, 0, 0, N, N, layers);
    else
        for (unsigned s = 0; s < layers; s++)
            tex_pattern(want + s * N * N * 4, seed, 0, s, N, N, 1);

    struct tex_draw d = { .pso = amt_pipeline(t, lib, @"tex_vs", @"fs_read", MTLPixelFormatRGBA8Unorm, nil, name),
                          .format = MTLPixelFormatRGBA8Unorm, .w = N, .h = N * layers, .tex = { tex } };
    NSData *got = tex_draw(t, &d, name);

    if (!got)
        return false;
    snprintf(record, sizeof(record), "texture.%s", name);
    tex_same(got.bytes, got.length, want, N * N * layers * 4, 0, record, "%s: read() of every texel of the %u %s is the texel uploaded",
             name, layers, volume ? "planes" : cube ? "faces" : "slices");
    return true;
}

static const char g_fs_query[] =
    "static float4 four(uint a, uint b, uint c, uint d)\n"
    "{\n"
    "    return float4(float(a), float(b), float(c), float(d)) / 255.0;\n"
    "}\n"
    "fragment float4 fs_query(VOut in [[stage_in]], texture2d_array<float> arr [[texture(0)]], texturecube<float> cube [[texture(1)]],\n"
    "                         texture3d<float> vol [[texture(2)]], texture2d<float> flat [[texture(3)]])\n"
    "{\n"
    "    uint x = uint(in.pos.x);\n"
    "    if (x == 0)\n"
    "        return four(arr.get_width(), arr.get_height(), arr.get_num_mip_levels(), arr.get_array_size());\n"
    "    if (x == 1)\n"
    "        return four(arr.get_width(1), arr.get_height(1), arr.get_width(2), arr.get_height(2));\n"
    "    if (x == 2)\n"
    "        return four(cube.get_width(), cube.get_height(), cube.get_num_mip_levels(), cube.get_width(1));\n"
    "    if (x == 3)\n"
    "        return four(vol.get_width(), vol.get_height(), vol.get_depth(), vol.get_num_mip_levels());\n"
    "    if (x == 4)\n"
    "        return four(vol.get_width(1), vol.get_height(1), vol.get_depth(1), 0);\n"
    "    return four(flat.get_width(), flat.get_height(), flat.get_num_mip_levels(), flat.get_width(3));\n"
    "}\n";

/* What a shader is told of a texture: its size (of a level), how many levels, how many slices. Each number is
 * written as n / 255 into one channel of a pixel. */
static bool texture_query(struct amt *t)
{
    static const uint8_t want[6 * 4] = {
        24, 10, 3, 5,                   /* the array: width, height, levels, slices */
        12, 5, 6, 2,                    /* its level 1 and level 2: 24 >> 1, 10 >> 1, 24 >> 2, 10 >> 2 */
        16, 16, 5, 8,                   /* the cube: width, height, levels, width of level 1 */
        12, 6, 10, 2,                   /* the 3D texture: width, height, depth, levels */
        6, 3, 5, 0,                     /* its level 1 */
        40, 20, 6, 5,                   /* the 2D texture: width, height, levels (a full chain of 40), 40 >> 3 */
    };
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_query), "query");

    if (!lib)
        return false;
    id<MTLTexture> arr = tex_new(t, MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, 24, 10, 1, 5, 3, MTLTextureUsageShaderRead,
                                 MTLStorageModePrivate);
    id<MTLTexture> cube = tex_new(t, MTLTextureTypeCube, MTLPixelFormatRGBA8Unorm, 16, 16, 1, 1, 5, MTLTextureUsageShaderRead,
                                  MTLStorageModePrivate);
    id<MTLTexture> vol = tex_new(t, MTLTextureType3D, MTLPixelFormatRGBA8Unorm, 12, 6, 10, 1, 2, MTLTextureUsageShaderRead,
                                 MTLStorageModePrivate);
    id<MTLTexture> flat = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 40, 20, 1, 1, 6, MTLTextureUsageShaderRead,
                                  MTLStorageModePrivate);
    NEED(arr && cube && vol && flat, "query: a 24 x 10 array of 5 slices and 3 levels, a cube of 16 with 5 levels, a 12 x 6 x 10 3D texture "
         "of 2 levels, a 40 x 20 texture of 6 levels");
    CHECK(arr.width == 24 && arr.height == 10 && arr.arrayLength == 5 && arr.mipmapLevelCount == 3 && cube.width == 16 &&
          cube.mipmapLevelCount == 5 && vol.depth == 10 && vol.mipmapLevelCount == 2 && flat.mipmapLevelCount == 6,
          "query: the textures say of themselves what their descriptors asked for");

    struct tex_draw d = { .pso = amt_pipeline(t, lib, @"tex_vs", @"fs_query", MTLPixelFormatRGBA8Unorm, nil, "query"),
                          .format = MTLPixelFormatRGBA8Unorm, .w = 6, .h = 1, .tex = { arr, cube, vol, flat } };
    NSData *got = tex_draw(t, &d, "query");

    if (!got)
        return false;
    tex_same(got.bytes, got.length, want, sizeof(want), 0, "texture.query",
             "query: get_width, get_height, get_depth (of levels 0 to 3), get_num_mip_levels and get_array_size in a shader");
    return true;
}

/* --- samplers -------------------------------------------------------------------------------------------------- */

static const char *filter_name(MTLSamplerMinMagFilter f)
{
    return f == MTLSamplerMinMagFilterLinear ? "linear" : "nearest";
}

/*
 * The min and the mag filter, each nearest and linear. The texture is drawn twice as large (16 x 16 pixels over
 * 8 x 8 texels: the mag filter, and every pixel a quarter of a texel from a centre) and at half the size (4 x 4
 * pixels, each two texels wide and placed a quarter of a texel past a centre: the min filter). A nearest filter
 * gives the texel, a linear one three quarters of it and a quarter of its neighbour.
 */
static bool texture_sampler_filter(struct amt *t)
{
    enum { N = 8 };
    static const MTLSamplerMinMagFilter filters[2] = { MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterLinear };
    static uint8_t texels[N * N * 4], want[4 * N * N * 4];
    const struct tex_img img = { N, N, 1, texels };
    char record[96];
    id<MTLLibrary> lib = amt_library(t, tex_source(TEX_FS_AFFINE), "sampler_filter");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex, "sampler_filter: a managed %d x %d RGBA8Unorm texture", N, N);
    tex_fill(tex, TEX_CONTRAST);
    tex_pattern(texels, TEX_CONTRAST, 0, 0, N, N, 1);
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"tex_vs", @"fs_affine", MTLPixelFormatRGBA8Unorm, nil, "sampler_filter");

    for (unsigned i = 0; i < 4; i++) {
        const MTLSamplerMinMagFilter minf = filters[i & 1], magf = filters[i >> 1];
        id<MTLSamplerState> smp = [t->dev newSamplerStateWithDescriptor:tex_sd(minf, magf, MTLSamplerMipFilterNotMipmapped,
                                                                               MTLSamplerAddressModeClampToEdge)];
        NEED(smp, "sampler_filter: a sampler state with minFilter %s, magFilter %s", filter_name(minf), filter_name(magf));

        for (unsigned minified = 0; minified < 2; minified++) {
            const unsigned size = minified ? N / 2 : 2 * N;
            /* u * N is (x + 0.5) / 2 when magnified, 2 * (x + 0.5) - 0.25 when minified */
            const float par[8] = { minified ? 2.0f / N : 0.5f / N, minified ? 2.0f / N : 0.5f / N, minified ? -0.25f / N : 0,
                                   minified ? -0.25f / N : 0 };
            const MTLSamplerMinMagFilter used = minified ? minf : magf;
            const struct tex_smp model = { used == MTLSamplerMinMagFilterLinear, MTLSamplerAddressModeClampToEdge,
                                           MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToEdge, { 0, 0, 0, 0 } };
            struct tex_draw d = { .pso = pso, .format = MTLPixelFormatRGBA8Unorm, .w = size, .h = size, .tex = { tex }, .smp = { smp },
                                  .par = par, .par_len = sizeof(par) };
            NSData *got = tex_draw(t, &d, "sampler_filter");

            if (!got)
                return false;
            for (unsigned y = 0; y < size; y++)
                for (unsigned x = 0; x < size; x++)
                    tex_sample(&img, &model, (x + 0.5) * par[0] + par[2], (y + 0.5) * par[1] + par[3], 0, want + 4 * (y * size + x));
            snprintf(record, sizeof(record), "texture.sampler_filter.min_%s.mag_%s.%s", filter_name(minf), filter_name(magf),
                     minified ? "minified" : "magnified");
            tex_same(got.bytes, got.length, want, size * size * 4, model.linear ? TOL_LINEAR : 0, record,
                     "sampler_filter: minFilter %s, magFilter %s, drawn %s: the %s filter, %s%s", filter_name(minf), filter_name(magf),
                     minified ? "at half the size" : "twice as large", minified ? "min" : "mag",
                     model.linear ? "3/4 of a texel and 1/4 of its neighbour" : "the texel the coordinate falls in",
                     model.linear ? " (" WHY_LINEAR ")" : "");
        }
    }
    return true;
}

/* The address modes, with the border colours of clampToBorderColor. */
struct tex_addr {
    const char *name;
    MTLSamplerAddressMode mode;
    MTLSamplerBorderColor border;
    float color[4];
};

static const struct tex_addr g_addr[] = {
    { "clampToEdge", MTLSamplerAddressModeClampToEdge, MTLSamplerBorderColorTransparentBlack, { 0, 0, 0, 0 } },
    { "mirrorClampToEdge", MTLSamplerAddressModeMirrorClampToEdge, MTLSamplerBorderColorTransparentBlack, { 0, 0, 0, 0 } },
    { "repeat", MTLSamplerAddressModeRepeat, MTLSamplerBorderColorTransparentBlack, { 0, 0, 0, 0 } },
    { "mirrorRepeat", MTLSamplerAddressModeMirrorRepeat, MTLSamplerBorderColorTransparentBlack, { 0, 0, 0, 0 } },
    { "clampToZero", MTLSamplerAddressModeClampToZero, MTLSamplerBorderColorTransparentBlack, { 0, 0, 0, 0 } },
    { "clampToBorderColor.transparentBlack", MTLSamplerAddressModeClampToBorderColor, MTLSamplerBorderColorTransparentBlack, { 0, 0, 0, 0 } },
    { "clampToBorderColor.opaqueBlack", MTLSamplerAddressModeClampToBorderColor, MTLSamplerBorderColorOpaqueBlack, { 0, 0, 0, 1 } },
    { "clampToBorderColor.opaqueWhite", MTLSamplerAddressModeClampToBorderColor, MTLSamplerBorderColorOpaqueWhite, { 1, 1, 1, 1 } },
};

enum { ADDR_EDGE, ADDR_MIRROR_EDGE, ADDR_REPEAT, ADDR_MIRROR_REPEAT, ADDR_ZERO, ADDR_BORDER_TRANSPARENT, ADDR_BORDER_BLACK, ADDR_BORDER_WHITE };

/*
 * One draw of a 4 x 4 texture with address mode `as` on s and `at` on t, on a 16 x 16 target. Nearest: pixel x
 * samples the centre of texel x - 6, so texels -6 to 9, a texture and a half either side. Linear: pixel x samples
 * at (x + 0.5) / 2 - 2 texels, a quarter of a texel from a centre, from 2 texels before the texture to 2 after it.
 */
static bool tex_address_draw(struct amt *t, id<MTLRenderPipelineState> pso, id<MTLTexture> tex, const struct tex_img *img,
                             const struct tex_addr *as, const struct tex_addr *at, bool linear, const char *test)
{
    enum { PX = 16 };
    static uint8_t want[PX * PX * 4];
    const float n = (float)img->w;
    const float par[8] = { linear ? 0.5f / n : 1 / n, linear ? 0.5f / n : 1 / n, linear ? -2 / n : -6 / n, linear ? -2 / n : -6 / n };
    const struct tex_addr *border = as->mode == MTLSamplerAddressModeClampToBorderColor ? as : at;
    const MTLSamplerMinMagFilter filter = linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    struct tex_smp model = { linear, as->mode, at->mode, MTLSamplerAddressModeClampToEdge, { 0, 0, 0, 0 } };
    MTLSamplerDescriptor *sd = tex_sd(filter, filter, MTLSamplerMipFilterNotMipmapped, as->mode);
    char record[128];

    sd.tAddressMode = at->mode;
    if (border->mode == MTLSamplerAddressModeClampToBorderColor) {
        sd.borderColor = border->border;
        memcpy(model.border, border->color, sizeof(model.border));
    }
    id<MTLSamplerState> smp = [t->dev newSamplerStateWithDescriptor:sd];
    NEED(smp, "%s: a sampler state with sAddressMode %s, tAddressMode %s, %s", test, as->name, at->name, filter_name(filter));

    struct tex_draw d = { .pso = pso, .format = MTLPixelFormatRGBA8Unorm, .w = PX, .h = PX, .tex = { tex }, .smp = { smp },
                          .par = par, .par_len = sizeof(par) };
    NSData *got = tex_draw(t, &d, test);

    if (!got)
        return false;
    for (unsigned y = 0; y < PX; y++)
        for (unsigned x = 0; x < PX; x++)
            tex_sample(img, &model, (x + 0.5) * par[0] + par[2], (y + 0.5) * par[1] + par[3], 0, want + 4 * (y * PX + x));
    if (as == at)
        snprintf(record, sizeof(record), "texture.%s.%s", test, as->name);
    else
        snprintf(record, sizeof(record), "texture.%s.s_%s.t_%s", test, as->name, at->name);
    return tex_same(got.bytes, got.length, want, sizeof(want), linear ? TOL_LINEAR : 0, record,
                    "%s: s %s, t %s: %s", test, as->name, at->name,
                    linear ? "a linear filter across the edges takes the texels the mode gives (" WHY_LINEAR ")"
                           : "texel centres from 6 texels before the texture to 6 after it");
}

static bool texture_sampler_address(struct amt *t, bool linear)
{
    enum { N = 4 };
    /* s and t with different modes (never two that both have a border of their own) */
    static const uint8_t mixed[][2] = {
        { ADDR_REPEAT, ADDR_EDGE }, { ADDR_EDGE, ADDR_MIRROR_REPEAT }, { ADDR_MIRROR_REPEAT, ADDR_MIRROR_EDGE },
        { ADDR_MIRROR_EDGE, ADDR_REPEAT }, { ADDR_ZERO, ADDR_REPEAT }, { ADDR_MIRROR_REPEAT, ADDR_BORDER_WHITE },
    };
    static uint8_t texels[N * N * 4];
    const struct tex_img img = { N, N, 1, texels };
    const char *test = linear ? "sampler_address_linear" : "sampler_address";
    id<MTLLibrary> lib = amt_library(t, tex_source(TEX_FS_AFFINE), test);

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex, "%s: a managed %d x %d RGBA8Unorm texture", test, N, N);
    tex_fill(tex, 6);
    tex_pattern(texels, 6, 0, 0, N, N, 1);
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"tex_vs", @"fs_affine", MTLPixelFormatRGBA8Unorm, nil, test);

    if (!pso)
        return false;
    for (unsigned i = 0; i < COUNT(g_addr); i++)
        tex_address_draw(t, pso, tex, &img, &g_addr[i], &g_addr[i], linear, test);
    for (unsigned i = 0; i < COUNT(mixed); i++)
        tex_address_draw(t, pso, tex, &img, &g_addr[mixed[i][0]], &g_addr[mixed[i][1]], linear, test);
    return true;
}

/* rAddressMode, on a 3D texture: every plane index from 6 before the texture to 6 after it. */
static bool texture_sampler_address_3d(struct amt *t)
{
    enum { N = 4, ROWS = 16 };
    static uint8_t texels[N * N * N * 4], want[N * ROWS * 4];
    float at[N * ROWS][4];
    const struct tex_img img = { N, N, N, texels };
    char record[128];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_3d), "sampler_address_3d");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType3D, MTLPixelFormatRGBA8Unorm, N, N, N, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex, "sampler_address_3d: a managed %d x %d x %d RGBA8Unorm 3D texture", N, N, N);
    tex_fill(tex, 7);
    tex_pattern(texels, 7, 0, 0, N, N, N);
    for (unsigned row = 0; row < ROWS; row++) {
        for (unsigned x = 0; x < N; x++) {
            float *p = at[row * N + x];

            p[0] = (x + 0.5f) / N, p[1] = (row % N + 0.5f) / N, p[2] = ((float)row - 6 + 0.5f) / N, p[3] = N;
        }
    }
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"tex_vs", @"fs_3d", MTLPixelFormatRGBA8Unorm, nil, "sampler_address_3d");

    for (unsigned i = 0; i < COUNT(g_addr); i++) {
        const struct tex_addr *a = &g_addr[i];
        struct tex_smp model = { false, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToEdge, a->mode, { 0, 0, 0, 0 } };
        MTLSamplerDescriptor *sd = tex_sd(MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped,
                                          MTLSamplerAddressModeClampToEdge);

        sd.rAddressMode = a->mode;
        sd.borderColor = a->border;
        memcpy(model.border, a->color, sizeof(model.border));
        id<MTLSamplerState> smp = [t->dev newSamplerStateWithDescriptor:sd];
        NEED(smp, "sampler_address_3d: a sampler state with rAddressMode %s", a->name);

        struct tex_draw d = { .pso = pso, .format = MTLPixelFormatRGBA8Unorm, .w = N, .h = ROWS, .tex = { tex }, .smp = { smp },
                              .par = at, .par_len = sizeof(at) };
        NSData *got = tex_draw(t, &d, "sampler_address_3d");

        if (!got)
            return false;
        for (unsigned k = 0; k < N * ROWS; k++)
            tex_sample(&img, &model, at[k][0], at[k][1], at[k][2], want + 4 * k);
        snprintf(record, sizeof(record), "texture.sampler_address_3d.%s", a->name);
        tex_same(got.bytes, got.length, want, sizeof(want), 0, record,
                 "sampler_address_3d: r %s (s and t clampToEdge): plane centres from 6 planes before the texture to 6 after it", a->name);
    }
    return true;
}

static const char g_fs_compare[] =
    "fragment float4 fs_compare(VOut in [[stage_in]], depth2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
    "{\n"
    "    float ref = float(uint(in.pos.y)) * 0.125;\n"
    "    float r = tex.sample_compare(smp, float2(in.pos.x * 0.25, 0.375), ref);\n"
    "    return float4(r, r, r, 1.0);\n"
    "}\n";

static bool tex_compare(MTLCompareFunction f, double ref, double depth)
{
    switch (f) {
    case MTLCompareFunctionNever:           return false;
    case MTLCompareFunctionLess:            return ref < depth;
    case MTLCompareFunctionEqual:           return ref == depth;
    case MTLCompareFunctionLessEqual:       return ref <= depth;
    case MTLCompareFunctionGreater:         return ref > depth;
    case MTLCompareFunctionNotEqual:        return ref != depth;
    case MTLCompareFunctionGreaterEqual:    return ref >= depth;
    default:                                return true;
    }
}

/*
 * A sampler with a compare function and a depth texture: sample_compare(s, uv, ref) is 1 where "ref <function>
 * the texel's depth" holds and 0 where it does not. Depths 0.25, 0.5, 0.75 and 1 across, references 0, 1/8 ... 1
 * down: each function sees a reference below, at and above a depth. All of them are exact in a float.
 */
static bool texture_sampler_compare(struct amt *t)
{
    enum { W = 4, H = 4, REFS = 9 };
    static const struct { MTLCompareFunction f; const char *name, *says; } functions[] = {
        { MTLCompareFunctionNever, "never", "0 everywhere" },
        { MTLCompareFunctionLess, "less", "1 where the reference is less than the depth, 0 elsewhere" },
        { MTLCompareFunctionEqual, "equal", "1 where the reference is the depth, 0 elsewhere" },
        { MTLCompareFunctionLessEqual, "lessEqual", "1 where the reference is less than or equal to the depth, 0 elsewhere" },
        { MTLCompareFunctionGreater, "greater", "1 where the reference is greater than the depth, 0 elsewhere" },
        { MTLCompareFunctionNotEqual, "notEqual", "1 where the reference is not the depth, 0 elsewhere" },
        { MTLCompareFunctionGreaterEqual, "greaterEqual", "1 where the reference is greater than or equal to the depth, 0 elsewhere" },
        { MTLCompareFunctionAlways, "always", "1 everywhere" },
    };
    float depth[W * H];
    uint8_t want[W * REFS * 4];
    char record[96];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_compare), "sampler_compare");

    if (!lib)
        return false;
    /* (a depth texture is private: the CPU does not write it, a blit does) */
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatDepth32Float, W, H, 1, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModePrivate);
    NEED(tex, "sampler_compare: a private %d x %d Depth32Float texture", W, H);
    for (unsigned i = 0; i < W * H; i++)
        depth[i] = (i % W + 1) * 0.25f;
    if (!tex_blit_write(t, tex, depth, 4, MTLBlitOptionNone, "sampler_compare: depths copied in from a buffer"))
        return false;
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"tex_vs", @"fs_compare", MTLPixelFormatRGBA8Unorm, nil, "sampler_compare");

    for (unsigned i = 0; i < COUNT(functions); i++) {
        MTLSamplerDescriptor *sd = tex_sd(MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped,
                                          MTLSamplerAddressModeClampToEdge);

        sd.compareFunction = functions[i].f;
        id<MTLSamplerState> smp = [t->dev newSamplerStateWithDescriptor:sd];
        NEED(smp, "sampler_compare: a sampler state with compareFunction %s", functions[i].name);

        struct tex_draw d = { .pso = pso, .format = MTLPixelFormatRGBA8Unorm, .w = W, .h = REFS, .tex = { tex }, .smp = { smp } };
        NSData *got = tex_draw(t, &d, "sampler_compare");

        if (!got)
            return false;
        for (unsigned y = 0; y < REFS; y++) {
            for (unsigned x = 0; x < W; x++) {
                const uint8_t r = tex_compare(functions[i].f, y * 0.125, (x + 1) * 0.25) ? 255 : 0;
                uint8_t *p = want + 4 * (y * W + x);

                p[0] = p[1] = p[2] = r, p[3] = 255;
            }
        }
        snprintf(record, sizeof(record), "texture.sampler_compare.%s", functions[i].name);
        tex_same(got.bytes, got.length, want, sizeof(want), 0, record, "sampler_compare: %s: sample_compare is %s", functions[i].name,
                 functions[i].says);
    }
    return true;
}

static const char g_fs_constexpr[] =
    "constexpr sampler c_repeat(coord::normalized, address::repeat, filter::nearest);\n"
    "constexpr sampler c_linear(coord::normalized, address::clamp_to_edge, filter::linear);\n"
    "constexpr sampler c_mixed(coord::normalized, s_address::mirrored_repeat, t_address::clamp_to_zero, mag_filter::nearest,\n"
    "                          min_filter::nearest, mip_filter::none);\n"
    "fragment float4 fs_repeat(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    return tex.sample(c_repeat, in.pos.xy * p.a.xy + p.a.zw);\n"
    "}\n"
    "fragment float4 fs_linear(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    return tex.sample(c_linear, in.pos.xy * p.a.xy + p.a.zw);\n"
    "}\n"
    "fragment float4 fs_mixed(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    return tex.sample(c_mixed, in.pos.xy * p.a.xy + p.a.zw);\n"
    "}\n";

/* Samplers declared in the shader (constexpr sampler): no sampler state is bound. The places are those of the
 * address tests. */
static bool texture_sampler_constexpr(struct amt *t)
{
    enum { N = 4, PX = 16 };
    static const struct { NSString *fs; const char *name, *says; struct tex_smp model; } cases[] = {
        { @"fs_repeat", "repeat_nearest", "address::repeat, filter::nearest",
          { false, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeRepeat, MTLSamplerAddressModeRepeat, { 0, 0, 0, 0 } } },
        { @"fs_linear", "clamp_linear", "address::clamp_to_edge, filter::linear",
          { true, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToEdge, MTLSamplerAddressModeClampToEdge, { 0, 0, 0, 0 } } },
        { @"fs_mixed", "mirror_zero_nearest", "s_address::mirrored_repeat, t_address::clamp_to_zero, nearest",
          { false, MTLSamplerAddressModeMirrorRepeat, MTLSamplerAddressModeClampToZero, MTLSamplerAddressModeClampToEdge, { 0, 0, 0, 0 } } },
    };
    static uint8_t texels[N * N * 4], want[PX * PX * 4];
    const struct tex_img img = { N, N, 1, texels };
    char record[96];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_constexpr), "sampler_constexpr");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex, "sampler_constexpr: a managed %d x %d RGBA8Unorm texture", N, N);
    tex_fill(tex, 8);
    tex_pattern(texels, 8, 0, 0, N, N, 1);
    for (unsigned i = 0; i < COUNT(cases); i++) {
        const bool linear = cases[i].model.linear;
        const float par[8] = { linear ? 0.5f / N : 1.0f / N, linear ? 0.5f / N : 1.0f / N, linear ? -2.0f / N : -6.0f / N,
                               linear ? -2.0f / N : -6.0f / N };
        struct tex_draw d = { .pso = amt_pipeline(t, lib, @"tex_vs", cases[i].fs, MTLPixelFormatRGBA8Unorm, nil, "sampler_constexpr"),
                              .format = MTLPixelFormatRGBA8Unorm, .w = PX, .h = PX, .tex = { tex }, .par = par, .par_len = sizeof(par) };
        NSData *got = tex_draw(t, &d, "sampler_constexpr");

        if (!got)
            continue;
        for (unsigned y = 0; y < PX; y++)
            for (unsigned x = 0; x < PX; x++)
                tex_sample(&img, &cases[i].model, (x + 0.5) * par[0] + par[2], (y + 0.5) * par[1] + par[3], 0, want + 4 * (y * PX + x));
        snprintf(record, sizeof(record), "texture.sampler_constexpr.%s", cases[i].name);
        tex_same(got.bytes, got.length, want, sizeof(want), linear ? TOL_LINEAR : 0, record,
                 "sampler_constexpr: constexpr sampler(%s) samples as a sampler state of the same kind would%s", cases[i].says,
                 linear ? " (" WHY_LINEAR ")" : "");
    }
    return true;
}

/* normalizedCoordinates NO: the coordinate is in texels. The pixel's position is the coordinate (less 2, so that
 * some of it is outside and clamped). */
static bool texture_sampler_unnormalized(struct amt *t)
{
    enum { N = 8, PX = 12 };
    static const float par[8] = { 1, 1, -2, -2 };
    static uint8_t texels[N * N * 4], want[PX * PX * 4];
    MTLSamplerDescriptor *sd = tex_sd(MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped,
                                      MTLSamplerAddressModeClampToEdge);
    id<MTLLibrary> lib = amt_library(t, tex_source(TEX_FS_AFFINE), "sampler_unnormalized");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex, "sampler_unnormalized: a managed %d x %d RGBA8Unorm texture", N, N);
    tex_fill(tex, 9);
    tex_pattern(texels, 9, 0, 0, N, N, 1);
    sd.normalizedCoordinates = NO;
    id<MTLSamplerState> smp = [t->dev newSamplerStateWithDescriptor:sd];
    NEED(smp, "sampler_unnormalized: a sampler state with normalizedCoordinates NO (nearest, clamp to edge, not mipmapped)");

    struct tex_draw d = { .pso = amt_pipeline(t, lib, @"tex_vs", @"fs_affine", MTLPixelFormatRGBA8Unorm, nil, "sampler_unnormalized"),
                          .format = MTLPixelFormatRGBA8Unorm, .w = PX, .h = PX, .tex = { tex }, .smp = { smp },
                          .par = par, .par_len = sizeof(par) };
    NSData *got = tex_draw(t, &d, "sampler_unnormalized");

    if (!got)
        return false;
    for (int y = 0; y < PX; y++)
        for (int x = 0; x < PX; x++)        /* the coordinate x + 0.5 - 2 is in texel x - 2 */
            memcpy(want + 4 * (y * PX + x), texels + 4 * (tex_wrap(y - 2, N, MTLSamplerAddressModeClampToEdge) * N +
                                                           tex_wrap(x - 2, N, MTLSamplerAddressModeClampToEdge)), 4);
    tex_same(got.bytes, got.length, want, sizeof(want), 0, "texture.sampler_unnormalized",
             "sampler_unnormalized: a coordinate in texels reads the texel it is in, from 2 texels before the texture to 2 after it");
    return true;
}

/* --- mip levels ------------------------------------------------------------------------------------------------ */

enum { MIP_SIZE = 32, MIP_LEVELS = 6 };

/* The colour of every texel of a level of the mip chain the tests below sample: which level was read is seen. */
static const uint8_t g_mip_color[MIP_LEVELS][4] = {
    { 255, 0, 0, 255 }, { 0, 255, 0, 255 }, { 0, 0, 255, 255 }, { 255, 255, 0, 128 }, { 0, 255, 255, 64 }, { 255, 0, 255, 32 },
};

static id<MTLTexture> tex_mip_chain(struct amt *t)
{
    static uint8_t px[MIP_SIZE * MIP_SIZE * 4];
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, MIP_SIZE, MIP_SIZE, 1, 1, MIP_LEVELS,
                                 MTLTextureUsageShaderRead, MTLStorageModeManaged);

    /* (a texture that came back with fewer levels is not written to: the test that asked says so) */
    for (unsigned level = 0; tex && tex.mipmapLevelCount == MIP_LEVELS && level < MIP_LEVELS; level++) {
        const unsigned n = MIP_SIZE >> level;

        for (unsigned i = 0; i < n * n; i++)
            memcpy(px + 4 * i, g_mip_color[level], 4);
        [tex replaceRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:level withBytes:px bytesPerRow:n * 4];
    }
    return tex;
}

/* the chain sampled: with the level of detail the derivatives give (TEX_FS_AFFINE), with level(), with bias(), with
 * gradient2d(); a test's library holds only the ways it uses, so that a device without one of them fails that test */
static const char g_fs_level[] =
    "fragment float4 fs_level(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n"
    "                         constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    float lod = float(uint(in.pos.x)) * p.b.x + p.b.y;\n"
    "    return tex.sample(smp, in.pos.xy * p.a.xy + p.a.zw, level(lod));\n"
    "}\n";

static const char g_fs_bias[] =
    "fragment float4 fs_bias(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n"
    "                        constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    float b = float(uint(in.pos.x)) * p.b.x + p.b.y;\n"
    "    return tex.sample(smp, in.pos.xy * p.a.xy + p.a.zw, bias(b));\n"
    "}\n";

static const char g_fs_grad[] =
    "fragment float4 fs_grad(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n"
    "                        constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    float g = float(1u << uint(in.pos.x)) * p.b.x;\n"
    "    return tex.sample(smp, in.pos.xy * p.a.xy + p.a.zw, gradient2d(float2(g, 0.0), float2(0.0, g)));\n"
    "}\n";

/* What a pixel is when the sampler takes level of detail `lod` of the chain: that level, or the two either side
 * of it, weighted (a linear mip filter). */
static void mip_expect(double lod, uint8_t out[4])
{
    const int l0 = (int)floor(lod), l1 = l0 + 1 < MIP_LEVELS ? l0 + 1 : l0;
    const double f = lod - l0;

    for (int ch = 0; ch < 4; ch++)
        out[ch] = (uint8_t)lround((1 - f) * g_mip_color[l0][ch] + f * g_mip_color[l1][ch]);
}

/* What a test of the chain has: the texture, and a pipeline state for each way of sampling it asked for. */
enum { MIP_IMPLICIT = 1, MIP_LEVEL = 2, MIP_BIAS = 4, MIP_GRAD = 8 };

struct mip_kit {
    id<MTLTexture> tex;
    id<MTLRenderPipelineState> implicit, level, bias, grad;
};

static bool mip_kit(struct amt *t, struct mip_kit *k, unsigned ways, const char *test)
{
    NSString *source = [NSString stringWithFormat:@"%s%s%s%s%s", TEX_HEAD, ways & MIP_IMPLICIT ? TEX_FS_AFFINE : "",
                                                  ways & MIP_LEVEL ? g_fs_level : "", ways & MIP_BIAS ? g_fs_bias : "",
                                                  ways & MIP_GRAD ? g_fs_grad : ""];
    id<MTLLibrary> lib = amt_library(t, source, test);

    if (!lib)
        return false;
    k->tex = tex_mip_chain(t);
    NEED(k->tex && k->tex.mipmapLevelCount == MIP_LEVELS, "%s: a managed %d x %d RGBA8Unorm texture with its %d levels, each of one colour",
         test, MIP_SIZE, MIP_SIZE, MIP_LEVELS);
    if (ways & MIP_IMPLICIT)
        k->implicit = amt_pipeline(t, lib, @"tex_vs", @"fs_affine", MTLPixelFormatRGBA8Unorm, nil, test);
    if (ways & MIP_LEVEL)
        k->level = amt_pipeline(t, lib, @"tex_vs", @"fs_level", MTLPixelFormatRGBA8Unorm, nil, test);
    if (ways & MIP_BIAS)
        k->bias = amt_pipeline(t, lib, @"tex_vs", @"fs_bias", MTLPixelFormatRGBA8Unorm, nil, test);
    if (ways & MIP_GRAD)
        k->grad = amt_pipeline(t, lib, @"tex_vs", @"fs_grad", MTLPixelFormatRGBA8Unorm, nil, test);
    return (!(ways & MIP_IMPLICIT) || k->implicit) && (!(ways & MIP_LEVEL) || k->level) && (!(ways & MIP_BIAS) || k->bias) &&
           (!(ways & MIP_GRAD) || k->grad);
}

/*
 * One draw of the chain on a w x h target: sx, sy texels of level 0 to a pixel (the derivatives), and for
 * fs_level and fs_bias the level or the bias of column x is x * step + base. lod[x] is the level of detail the
 * sampler must end up with in column x.
 */
static bool mip_draw(struct amt *t, id<MTLRenderPipelineState> pso, id<MTLTexture> tex, id<MTLSamplerState> smp, float sx, float sy,
                     float step, float base, unsigned w, unsigned h, const double *lod, int tol, const char *record, const char *what)
{
    enum { MAX_W = 32, MAX_H = 4 };
    const float par[8] = { sx / MIP_SIZE, sy / MIP_SIZE, 0, 0, step, base };
    uint8_t want[MAX_W * MAX_H * 4];
    struct tex_draw d = { .pso = pso, .format = MTLPixelFormatRGBA8Unorm, .w = w, .h = h, .tex = { tex }, .smp = { smp },
                          .par = par, .par_len = sizeof(par) };
    NSData *got = tex_draw(t, &d, what);

    if (!got || w > MAX_W || h > MAX_H)
        return false;
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            mip_expect(lod[x], want + 4 * (y * w + x));
    return tex_same(got.bytes, got.length, want, w * h * 4, tol, record, "%s", what);
}

static id<MTLSamplerState> mip_sampler(struct amt *t, MTLSamplerMipFilter mipf, float lod_min, float lod_max)
{
    MTLSamplerDescriptor *sd = tex_sd(MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterNearest, mipf, MTLSamplerAddressModeClampToEdge);

    sd.lodMinClamp = lod_min;
    sd.lodMaxClamp = lod_max;
    return [t->dev newSamplerStateWithDescriptor:sd];
}

/* level(n): every level by its number. */
static bool texture_mip_level(struct amt *t)
{
    static const double lod[MIP_LEVELS] = { 0, 1, 2, 3, 4, 5 };
    struct mip_kit k = { .tex = nil };

    if (!mip_kit(t, &k, MIP_LEVEL, "mip_level"))
        return false;
    id<MTLSamplerState> smp = mip_sampler(t, MTLSamplerMipFilterNearest, 0, FLT_MAX);
    NEED(smp, "mip_level: a sampler state with a nearest mip filter");
    mip_draw(t, k.level, k.tex, smp, 1, 1, 1, 0, MIP_LEVELS, 1, lod, 0, "texture.mip_level",
             "mip_level: sample(..., level(n)) for n = 0 to 5 reads the colour uploaded into level n");
    return true;
}

/* bias(b): the level of detail of the derivatives, plus b. */
static bool texture_mip_bias(struct amt *t)
{
    static const double up[MIP_LEVELS] = { 0, 1, 2, 3, 4, 5 }, down[4] = { 3, 2, 1, 0 }, part[4] = { 0, 1, 1, 2 };
    struct mip_kit k = { .tex = nil };

    if (!mip_kit(t, &k, MIP_BIAS, "mip_bias"))
        return false;
    id<MTLSamplerState> smp = mip_sampler(t, MTLSamplerMipFilterNearest, 0, FLT_MAX);
    NEED(smp, "mip_bias: a sampler state with a nearest mip filter");
    mip_draw(t, k.bias, k.tex, smp, 1, 1, 1, 0, MIP_LEVELS, 2, up, 0, "texture.mip_bias.up",
             "mip_bias: one texel to a pixel (level of detail 0) with bias(n), n = 0 to 5, reads level n");
    mip_draw(t, k.bias, k.tex, smp, 8, 8, -1, 0, 4, 2, down, 0, "texture.mip_bias.down",
             "mip_bias: 8 texels to a pixel (level of detail 3) with bias(-n), n = 0 to 3, reads level 3 - n");
    mip_draw(t, k.bias, k.tex, smp, 2, 2, 0.5f, -0.75f, 4, 2, part, 0, "texture.mip_bias.part",
             "mip_bias: 2 texels to a pixel (level of detail 1) with bias -0.75, -0.25, 0.25, 0.75 reads the nearest level: 0, 1, 1, 2");
    return true;
}

/* Minification: the level of detail is log2 of the texels to a pixel, and a nearest mip filter takes that level. */
static bool texture_mip_minify(struct amt *t)
{
    static const struct { float sx, sy; double lod; const char *name; } cases[] = {
        { 0.5f, 0.5f, 0, "half" }, { 1, 1, 0, "1" }, { 2, 2, 1, "2" }, { 4, 4, 2, "4" }, { 8, 8, 3, "8" }, { 16, 16, 4, "16" },
        { 32, 32, 5, "32" }, { 4, 1, 2, "4x1" }, { 1, 8, 3, "1x8" },
    };
    struct mip_kit k = { .tex = nil };
    char record[64], what[200];

    if (!mip_kit(t, &k, MIP_IMPLICIT, "mip_minify"))
        return false;
    id<MTLSamplerState> smp = mip_sampler(t, MTLSamplerMipFilterNearest, 0, FLT_MAX);
    NEED(smp, "mip_minify: a sampler state with a nearest mip filter");
    for (unsigned i = 0; i < COUNT(cases); i++) {
        const double lod[4] = { cases[i].lod, cases[i].lod, cases[i].lod, cases[i].lod };

        snprintf(record, sizeof(record), "texture.mip_minify.%s", cases[i].name);
        snprintf(what, sizeof(what), "mip_minify: %g x %g texels of level 0 to a pixel reads level %g (the larger of the two decides)",
                 cases[i].sx, cases[i].sy, cases[i].lod);
        mip_draw(t, k.implicit, k.tex, smp, cases[i].sx, cases[i].sy, 0, 0, 4, 4, lod, 0, record, what);
    }
    return true;
}

/* gradient2d(): the derivatives given by the shader. */
static bool texture_mip_gradient(struct amt *t)
{
    static const double lod[MIP_LEVELS] = { 0, 1, 2, 3, 4, 5 };
    struct mip_kit k = { .tex = nil };

    if (!mip_kit(t, &k, MIP_GRAD, "mip_gradient"))
        return false;
    id<MTLSamplerState> smp = mip_sampler(t, MTLSamplerMipFilterNearest, 0, FLT_MAX);
    NEED(smp, "mip_gradient: a sampler state with a nearest mip filter");
    mip_draw(t, k.grad, k.tex, smp, 1, 1, 1.0f / MIP_SIZE, 0, MIP_LEVELS, 1, lod, 0, "texture.mip_gradient",
             "mip_gradient: sample(..., gradient2d()) with derivatives of 2^n texels, n = 0 to 5, reads level n");
    return true;
}

/*
 * min_lod_clamp(c): whatever level of detail a sample comes to, by the derivatives, with a bias or by gradients, it
 * is not below c. (Until 2026-12-05 the translator carried the clamp of a
 * sample with gradients only and left every other out without a word: NOTICE.)
 */
static const char g_fs_minlod[] =
    "fragment float4 fs_minlod(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n"
    "                          constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    float c = float(uint(in.pos.x)) * p.b.x + p.b.y;\n"
    "    return tex.sample(smp, in.pos.xy * p.a.xy + p.a.zw, min_lod_clamp(c));\n"
    "}\n"
    "fragment float4 fs_minlod_offset(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n"
    "                                 constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    float c = float(uint(in.pos.x)) * p.b.x + p.b.y;\n"
    "    return tex.sample(smp, in.pos.xy * p.a.xy + p.a.zw, min_lod_clamp(c), int2(1, 0));\n"
    "}\n"
    "fragment float4 fs_minlod_bias(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n"
    "                               constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    float c = float(uint(in.pos.x)) * p.b.x + p.b.y;\n"
    "    return tex.sample(smp, in.pos.xy * p.a.xy + p.a.zw, bias(1.0), min_lod_clamp(c));\n"
    "}\n"
    "fragment float4 fs_minlod_grad(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n"
    "                               constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    float c = float(uint(in.pos.x)) * p.b.x + p.b.y;\n"
    "    return tex.sample(smp, in.pos.xy * p.a.xy + p.a.zw, gradient2d(float2(0.125, 0.0), float2(0.0, 0.125)), min_lod_clamp(c));\n"
    "}\n";

static bool texture_mip_min_lod(struct amt *t)
{
    static const double up[MIP_LEVELS] = { 0, 1, 2, 3, 4, 5 }, from3[MIP_LEVELS] = { 3, 3, 3, 3, 4, 5 }, from1[MIP_LEVELS] = { 1, 1, 2, 3, 4, 5 };
    static const double from2[MIP_LEVELS] = { 2, 2, 2, 3, 4, 5 };
    enum { W = 21 };
    double part[W];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_minlod), "mip_min_lod");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_mip_chain(t);
    NEED(tex && tex.mipmapLevelCount == MIP_LEVELS, "mip_min_lod: a managed %d x %d RGBA8Unorm texture with its %d levels, each of one colour",
         MIP_SIZE, MIP_SIZE, MIP_LEVELS);
    id<MTLRenderPipelineState> plain = amt_pipeline(t, lib, @"tex_vs", @"fs_minlod", MTLPixelFormatRGBA8Unorm, nil, "mip_min_lod");
    id<MTLRenderPipelineState> offset = amt_pipeline(t, lib, @"tex_vs", @"fs_minlod_offset", MTLPixelFormatRGBA8Unorm, nil, "mip_min_lod");
    id<MTLRenderPipelineState> bias = amt_pipeline(t, lib, @"tex_vs", @"fs_minlod_bias", MTLPixelFormatRGBA8Unorm, nil, "mip_min_lod");
    id<MTLRenderPipelineState> grad = amt_pipeline(t, lib, @"tex_vs", @"fs_minlod_grad", MTLPixelFormatRGBA8Unorm, nil, "mip_min_lod");
    id<MTLSamplerState> smp = mip_sampler(t, MTLSamplerMipFilterNearest, 0, FLT_MAX);
    id<MTLSamplerState> linear = mip_sampler(t, MTLSamplerMipFilterLinear, 0, FLT_MAX);
    NEED(smp && linear, "mip_min_lod: sampler states with a nearest and a linear mip filter");

    mip_draw(t, plain, tex, smp, 1, 1, 1, 0, MIP_LEVELS, 2, up, 0, "texture.mip_min_lod.up",
             "mip_min_lod: one texel to a pixel (level of detail 0) with min_lod_clamp(n), n = 0 to 5, reads level n");
    mip_draw(t, plain, tex, smp, 8, 8, 1, 0, MIP_LEVELS, 2, from3, 0, "texture.mip_min_lod.above",
             "mip_min_lod: 8 texels to a pixel (level of detail 3) with min_lod_clamp(n) reads level 3 until n is above it: 3, 3, 3, 3, 4, 5");
    mip_draw(t, offset, tex, smp, 1, 1, 1, 0, MIP_LEVELS, 2, up, 0, "texture.mip_min_lod.offset",
             "mip_min_lod: the same with an offset given too: level n");
    mip_draw(t, bias, tex, smp, 1, 1, 1, 0, MIP_LEVELS, 2, from1, 0, "texture.mip_min_lod.bias",
             "mip_min_lod: bias(1.0) and min_lod_clamp(n) on a level of detail of 0: 1, 1, 2, 3, 4, 5");
    mip_draw(t, grad, tex, smp, 1, 1, 1, 0, MIP_LEVELS, 2, from2, 0, "texture.mip_min_lod.gradient",
             "mip_min_lod: gradient2d() of 4 texels (level of detail 2) and min_lod_clamp(n): 2, 2, 2, 3, 4, 5");
    for (unsigned x = 0; x < W; x++)
        part[x] = x * 0.25;
    mip_draw(t, plain, tex, linear, 1, 1, 0.25f, 0, W, 1, part, TOL_LINEAR, "texture.mip_min_lod.linear",
             "mip_min_lod: min_lod_clamp(n) for n = 0 to 5 in steps of 1/4 with a linear mip filter is the two levels either side, "
             "weighted (" WHY_LINEAR ")");
    /* (Not here: a sample with min_lod_clamp() in a vertex function. Apple's compiler does not make a pipeline state of
     * one on the M4, macOS 27.2: "Compilation failed due to an interrupted connection". The translator gives such a
     * sample the clamp as its level, which its own test has: translator/translator/tests/arcxe_min_lod.rs.) */
    return true;
}

/* A linear mip filter: between two levels, both, weighted by how far the level of detail is from each. */
static bool texture_mip_linear(struct amt *t)
{
    enum { W = 21 };
    double lod[W];
    struct mip_kit k = { .tex = nil };

    if (!mip_kit(t, &k, MIP_LEVEL, "mip_linear"))
        return false;
    id<MTLSamplerState> smp = mip_sampler(t, MTLSamplerMipFilterLinear, 0, FLT_MAX);
    NEED(smp, "mip_linear: a sampler state with a linear mip filter");
    for (unsigned x = 0; x < W; x++)
        lod[x] = x * 0.25;
    mip_draw(t, k.level, k.tex, smp, 1, 1, 0.25f, 0, W, 1, lod, TOL_LINEAR, "texture.mip_linear",
             "mip_linear: level(n) for n = 0 to 5 in steps of 1/4 with a linear mip filter is the two levels either side, weighted "
             "(" WHY_LINEAR ")");
    return true;
}

/* The three mip filters on one texture: notMipmapped reads level 0 whatever the level of detail. */
static bool texture_sampler_mip_filter(struct amt *t)
{
    static const struct { MTLSamplerMipFilter f; const char *name; double implicit, level[4]; int tol; } cases[] = {
        { MTLSamplerMipFilterNotMipmapped, "notMipmapped", 0, { 0, 0, 0, 0 }, 0 },
        { MTLSamplerMipFilterNearest, "nearest", 2, { 1, 2, 2, 3 }, 0 },
        { MTLSamplerMipFilterLinear, "linear", 2, { 1.25, 1.75, 2.25, 2.75 }, TOL_LINEAR },
    };
    struct mip_kit k = { .tex = nil };
    char record[96], what[240];

    if (!mip_kit(t, &k, MIP_IMPLICIT | MIP_LEVEL, "sampler_mip_filter"))
        return false;
    for (unsigned i = 0; i < COUNT(cases); i++) {
        const double lod[4] = { cases[i].implicit, cases[i].implicit, cases[i].implicit, cases[i].implicit };
        id<MTLSamplerState> smp = mip_sampler(t, cases[i].f, 0, FLT_MAX);
        NEED(smp, "sampler_mip_filter: a sampler state with mipFilter %s", cases[i].name);

        snprintf(record, sizeof(record), "texture.sampler_mip_filter.%s.minified", cases[i].name);
        snprintf(what, sizeof(what), "sampler_mip_filter: %s, 4 texels to a pixel (level of detail 2), reads level %g%s", cases[i].name,
                 cases[i].implicit, cases[i].tol ? " (" WHY_LINEAR ")" : "");
        mip_draw(t, k.implicit, k.tex, smp, 4, 4, 0, 0, 4, 4, lod, cases[i].tol, record, what);
        snprintf(record, sizeof(record), "texture.sampler_mip_filter.%s.level", cases[i].name);
        snprintf(what, sizeof(what), "sampler_mip_filter: %s, level(1.25), (1.75), (2.25), (2.75) reads levels %g, %g, %g, %g%s",
                 cases[i].name, cases[i].level[0], cases[i].level[1], cases[i].level[2], cases[i].level[3],
                 cases[i].tol ? " (" WHY_LINEAR ")" : "");
        mip_draw(t, k.level, k.tex, smp, 1, 1, 0.5f, 1.25f, 4, 1, cases[i].level, cases[i].tol, record, what);
    }
    return true;
}

/* lodMinClamp and lodMaxClamp: the level of detail, however it came about, is kept between the two. */
static bool texture_sampler_lod_clamp(struct amt *t)
{
    static const double l0[6] = { 0, 0, 0, 0, 0, 0 }, l1[6] = { 1, 1, 1, 1, 1, 1 }, l2[6] = { 2, 2, 2, 2, 2, 2 }, l3[6] = { 3, 3, 3, 3, 3, 3 };
    static const double both[6] = { 1, 1, 2, 3, 3, 3 }, half[6] = { 1.5, 1.5, 1.5, 1.5, 1.5, 1.5 };
    struct mip_kit k = { .tex = nil };

    if (!mip_kit(t, &k, MIP_IMPLICIT | MIP_LEVEL, "sampler_lod_clamp"))
        return false;
    id<MTLSamplerState> min2 = mip_sampler(t, MTLSamplerMipFilterNearest, 2, FLT_MAX);
    id<MTLSamplerState> max1 = mip_sampler(t, MTLSamplerMipFilterNearest, 0, 1);
    id<MTLSamplerState> min1max3 = mip_sampler(t, MTLSamplerMipFilterNearest, 1, 3);
    id<MTLSamplerState> minhalf = mip_sampler(t, MTLSamplerMipFilterLinear, 1.5f, FLT_MAX);
    NEED(min2 && max1 && min1max3 && minhalf, "sampler_lod_clamp: sampler states with lodMinClamp 2; lodMaxClamp 1; lodMinClamp 1 and "
         "lodMaxClamp 3; lodMinClamp 1.5 and a linear mip filter");

    mip_draw(t, k.implicit, k.tex, min2, 1, 1, 0, 0, 4, 4, l2, 0, "texture.sampler_lod_clamp.min2.lod0",
             "sampler_lod_clamp: lodMinClamp 2, one texel to a pixel (level of detail 0), reads level 2");
    mip_draw(t, k.implicit, k.tex, min2, 8, 8, 0, 0, 4, 4, l3, 0, "texture.sampler_lod_clamp.min2.lod3",
             "sampler_lod_clamp: lodMinClamp 2, 8 texels to a pixel (level of detail 3), reads level 3");
    mip_draw(t, k.implicit, k.tex, max1, 8, 8, 0, 0, 4, 4, l1, 0, "texture.sampler_lod_clamp.max1.lod3",
             "sampler_lod_clamp: lodMaxClamp 1, 8 texels to a pixel (level of detail 3), reads level 1");
    mip_draw(t, k.implicit, k.tex, max1, 1, 1, 0, 0, 4, 4, l0, 0, "texture.sampler_lod_clamp.max1.lod0",
             "sampler_lod_clamp: lodMaxClamp 1, one texel to a pixel (level of detail 0), reads level 0");
    mip_draw(t, k.level, k.tex, min1max3, 1, 1, 1, 0, 6, 1, both, 0, "texture.sampler_lod_clamp.min1max3.level",
             "sampler_lod_clamp: lodMinClamp 1 and lodMaxClamp 3, level(n) for n = 0 to 5, reads levels 1, 1, 2, 3, 3, 3");
    mip_draw(t, k.implicit, k.tex, minhalf, 1, 1, 0, 0, 4, 4, half, TOL_LINEAR, "texture.sampler_lod_clamp.min1_5.linear",
             "sampler_lod_clamp: lodMinClamp 1.5 with a linear mip filter, level of detail 0, is half level 1 and half level 2 "
             "(" WHY_LINEAR ")");
    return true;
}

/*
 * maxAnisotropy, where the result does not depend on it. (1) A texture whose levels all hold one colour, drawn
 * 8 texels wide and 1 high to a pixel: whatever texels of whatever levels the filter takes, they are that colour.
 * (2) A texture drawn one texel to a pixel: the footprint is one texel, there is nothing to be anisotropic about.
 * Metal does not define the anisotropic filter, so equal within 1 of 255, not exactly.
 */
static bool texture_sampler_anisotropy(struct amt *t)
{
    enum { N = 32, LEVELS = 6, M = 8 };
    static const uint8_t color[4] = { 77, 150, 201, 255 };
    static const unsigned counts[] = { 1, 2, 4, 8, 16 };
    static uint8_t px[N * N * 4], texels[M * M * 4], want[M * M * 4];
    char record[96];
    id<MTLLibrary> lib = amt_library(t, tex_source(TEX_FS_AFFINE), "sampler_anisotropy");

    if (!lib)
        return false;
    id<MTLTexture> flat = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, LEVELS, MTLTextureUsageShaderRead,
                                  MTLStorageModeManaged);
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, M, M, 1, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(flat && tex && flat.mipmapLevelCount == LEVELS, "sampler_anisotropy: a managed %d x %d RGBA8Unorm texture with its %d levels, and "
         "one of %d x %d", N, N, LEVELS, M, M);
    for (unsigned i = 0; i < N * N; i++)
        memcpy(px + 4 * i, color, 4);
    for (unsigned level = 0; level < LEVELS; level++)
        [flat replaceRegion:MTLRegionMake2D(0, 0, N >> level, N >> level) mipmapLevel:level withBytes:px bytesPerRow:(N >> level) * 4];
    tex_fill(tex, 10);
    tex_pattern(texels, 10, 0, 0, M, M, 1);
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"tex_vs", @"fs_affine", MTLPixelFormatRGBA8Unorm, nil, "sampler_anisotropy");

    for (unsigned i = 0; i < COUNT(counts); i++) {
        const float wide[8] = { 8.0f / N, 1.0f / N, 0, 0 }, same[8] = { 1.0f / M, 1.0f / M, 0, 0 };
        MTLSamplerDescriptor *sd = tex_sd(MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear,
                                          MTLSamplerAddressModeRepeat);

        sd.maxAnisotropy = counts[i];
        id<MTLSamplerState> smp = [t->dev newSamplerStateWithDescriptor:sd];
        NEED(smp, "sampler_anisotropy: a sampler state with maxAnisotropy %u (linear, linear mip filter)", counts[i]);

        struct tex_draw d = { .pso = pso, .format = MTLPixelFormatRGBA8Unorm, .w = 4, .h = 4, .tex = { flat }, .smp = { smp },
                              .par = wide, .par_len = sizeof(wide) };
        NSData *got = tex_draw(t, &d, "sampler_anisotropy");

        if (!got)
            return false;
        for (unsigned k = 0; k < 16; k++)
            memcpy(want + 4 * k, color, 4);
        snprintf(record, sizeof(record), "texture.sampler_anisotropy.%u.one_colour", counts[i]);
        tex_same(got.bytes, got.length, want, 16 * 4, 1, record,
                 "sampler_anisotropy: maxAnisotropy %u, 8 x 1 texels to a pixel of a texture that is one colour in every level, is that colour",
                 counts[i]);

        d.w = d.h = M;
        d.tex[0] = tex;
        d.par = same;
        got = tex_draw(t, &d, "sampler_anisotropy");
        if (!got)
            return false;
        snprintf(record, sizeof(record), "texture.sampler_anisotropy.%u.one_to_one", counts[i]);
        tex_same(got.bytes, got.length, texels, sizeof(texels), 1, record,
                 "sampler_anisotropy: maxAnisotropy %u, one texel to a pixel at texel centres, is the texels", counts[i]);
    }
    return true;
}

/*
 * maxAnisotropy with filters that are not linear. SceneKit gives every material's sampler the largest anisotropy
 * unless told otherwise, also one whose filters are "nearest"; Metal says nothing of what the two mean together.
 * What Apple's device does (an M4): with nearest filters each of the anisotropic filter's taps is a nearest
 * texel. Where the footprint is nearly round (a surface that faces the eye) that is one tap, the nearest texel;
 * where it is long, several nearest texels are averaged. The card's anisotropic filter is a filter mode of its
 * sampler that replaces the others, so a driver that hands the number on gets linear taps where a program asked
 * for texels (SceneKit's turned plane with a nearest filter had blended pixels along every texel's edge).
 *   round:  16 x 12 pixels, 1.3 texels to a pixel across and 1.6 down. Checked: with both filters nearest and no
 *           mip filter the picture is the nearest texels, exactly, for anisotropy 1 and for 16.
 *   long:   0.37 texels to a pixel across and 5.3 down (a footprint 14 times as long as it is wide). Nothing is
 *           checked: what anisotropy 16 changes against 1 is noted for eight combinations of filters (-v).
 * No pixel's centre is nearer than 0.04 texels to a line between two texels.
 */
static bool texture_sampler_anisotropy_filters(struct amt *t)
{
    enum { M = 8, LEVELS = 4, W = 16, H = 12 };
    static const struct { const char *name; MTLSamplerMinMagFilter minf, magf; MTLSamplerMipFilter mipf; } combos[] = {
        { "nearest_nearest_none", MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped },
        { "nearest_linear_none", MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped },
        { "linear_nearest_none", MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNotMipmapped },
        { "linear_linear_none", MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped },
        { "nearest_nearest_mipnearest", MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterNearest },
        { "nearest_nearest_miplinear", MTLSamplerMinMagFilterNearest, MTLSamplerMinMagFilterNearest, MTLSamplerMipFilterLinear },
        { "linear_linear_mipnearest", MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNearest },
        { "linear_linear_miplinear", MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterLinear },
    };
    static const struct { const char *name; double sx, sy, ox, oy; } shapes[2] = { { "round", 1.3, 1.6, 0.2, 0.3 }, { "long", 0.37, 5.3, 0.16, 0.21 } };
    static uint8_t texels[M * M * 4], want[W * H * 4];
    char record[96];
    id<MTLLibrary> lib = amt_library(t, tex_source(TEX_FS_AFFINE), "sampler_anisotropy_filters");

    if (!lib)
        return false;
    id<MTLTexture> one = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, M, M, 1, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    id<MTLTexture> chain = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, M, M, 1, 1, LEVELS, MTLTextureUsageShaderRead,
                                   MTLStorageModeManaged);
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"tex_vs", @"fs_affine", MTLPixelFormatRGBA8Unorm, nil, "sampler_anisotropy_filters");
    NEED(one && chain && pso, "sampler_anisotropy_filters: a %d x %d texture of one level, one of %d, and a pipeline state", M, M, LEVELS);
    tex_fill(one, TEX_CONTRAST);
    tex_fill(chain, TEX_CONTRAST);
    tex_pattern(texels, TEX_CONTRAST, 0, 0, M, M, 1);
    for (unsigned s = 0; s < 2; s++) {
        const float par[8] = { (float)(shapes[s].sx / M), (float)(shapes[s].sy / M), (float)(shapes[s].ox / M), (float)(shapes[s].oy / M) };

        for (unsigned y = 0; y < H; y++) {
            for (unsigned x = 0; x < W; x++) {
                const unsigned tx = (unsigned)floor((x + 0.5) * shapes[s].sx + shapes[s].ox) % M,
                               ty = (unsigned)floor((y + 0.5) * shapes[s].sy + shapes[s].oy) % M;

                memcpy(want + 4 * (y * W + x), texels + 4 * (ty * M + tx), 4);
            }
        }
        for (unsigned k = 0; k < (s ? COUNT(combos) : 1u); k++) {
            NSData *got[2] = { nil, nil };

            for (unsigned a = 0; a < 2; a++) {
                MTLSamplerDescriptor *sd = tex_sd(combos[k].minf, combos[k].magf, combos[k].mipf, MTLSamplerAddressModeRepeat);

                sd.maxAnisotropy = a ? 16 : 1;
                id<MTLSamplerState> smp = [t->dev newSamplerStateWithDescriptor:sd];
                NEED(smp, "sampler_anisotropy_filters.%s.%s: a sampler state with maxAnisotropy %d", shapes[s].name, combos[k].name, a ? 16 : 1);
                struct tex_draw d = { .pso = pso, .format = MTLPixelFormatRGBA8Unorm, .w = W, .h = H,
                                      .tex = { combos[k].mipf == MTLSamplerMipFilterNotMipmapped ? one : chain }, .smp = { smp },
                                      .par = par, .par_len = sizeof(par) };
                got[a] = tex_draw(t, &d, "sampler_anisotropy_filters");
                if (!got[a])
                    return false;
                if (s)
                    continue;
                snprintf(record, sizeof(record), "texture.sampler_anisotropy_filters.round.%d", a ? 16 : 1);
                tex_same(got[a].bytes, got[a].length, want, sizeof(want), 0, record,
                         "sampler_anisotropy_filters: nearest filters, no mip filter, a footprint of 1.3 x 1.6 texels, maxAnisotropy %d: "
                         "every pixel is its nearest texel", a ? 16 : 1);
            }
            if (!s)
                continue;
            size_t apart = 0, off = 0;
            for (size_t i = 0; i < MIN(got[0].length, got[1].length); i++)
                apart += ((const uint8_t *)got[0].bytes)[i] != ((const uint8_t *)got[1].bytes)[i];
            for (size_t i = 0; i < MIN(got[1].length, sizeof(want)); i++)
                off += ((const uint8_t *)got[1].bytes)[i] != want[i];
            amt_note("sampler_anisotropy_filters.long.%s: maxAnisotropy 16 against 1: %s (%zu of %d bytes apart); with 16, %zu bytes "
                     "are not the nearest texel's", combos[k].name, apart ? "another picture" : "the same picture", apart, W * H * 4, off);
        }
    }
    return true;
}

/*
 * A cube map on a sphere's rim. SceneKit reads a material's reflection from a cube map of one level through a
 * sampler with linear filters and the largest anisotropy, in the direction the eye's ray is reflected to. At the
 * sphere's rim that direction turns fast from pixel to pixel, so a pixel's footprint in the cube map is long, and
 * what an anisotropic filter makes of a long footprint is each card's own (Metal defines none). This draws the
 * same thing with a shader of the test's own: a sphere over the target, each pixel the cube map in the reflected
 * direction, once with anisotropy 1 and once with 16.
 * Checked: nothing of the filter. Noted (-v), and recorded if AMT_RECORD_UNDEFINED is set (results Metal does not
 * define, to lay two machines' pictures beside each other): how many pixels anisotropy 16 changes, in the rim
 * (the outer tenth of the radius) and inside it.
 */
static const char g_fs_rim[] =
    "fragment float4 fs_rim(VOut in [[stage_in]], texturecube<float> tex [[texture(0)]], sampler smp [[sampler(0)]],\n"
    "                       constant Par &p [[buffer(0)]])\n"
    "{\n"
    "    float2 q = in.pos.xy * p.a.xy + p.a.zw;\n"
    "    float r2 = dot(q, q);\n"
    "    if (r2 >= 1.0)\n"
    "        return float4(0.0, 0.0, 0.0, 1.0);\n"
    "    float3 n = float3(q.x, -q.y, sqrt(1.0 - r2));\n"
    "    return tex.sample(smp, reflect(float3(0.0, 0.0, -1.0), n));\n"
    "}\n";

static bool texture_cube_rim(struct amt *t)
{
    enum { N = 64, W = 96 };
    const float par[8] = { 2.08f / W, 2.08f / W, -1.04f, -1.04f };
    NSData *got[2] = { nil, nil };
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_rim), "cube_rim");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureTypeCube, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"tex_vs", @"fs_rim", MTLPixelFormatRGBA8Unorm, nil, "cube_rim");
    NEED(tex && pso, "cube_rim: a cube of %d x %d faces and a pipeline state", N, N);
    tex_fill(tex, 21);
    for (unsigned a = 0; a < 2; a++) {
        MTLSamplerDescriptor *sd = tex_sd(MTLSamplerMinMagFilterLinear, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped,
                                          MTLSamplerAddressModeClampToEdge);

        sd.maxAnisotropy = a ? 16 : 1;
        id<MTLSamplerState> smp = [t->dev newSamplerStateWithDescriptor:sd];
        NEED(smp, "cube_rim: a sampler state with linear filters and maxAnisotropy %d", a ? 16 : 1);
        struct tex_draw d = { .pso = pso, .format = MTLPixelFormatRGBA8Unorm, .w = W, .h = W, .tex = { tex }, .smp = { smp },
                              .par = par, .par_len = sizeof(par) };
        got[a] = tex_draw(t, &d, "cube_rim");
        if (!got[a])
            return false;
        if (getenv("AMT_RECORD_UNDEFINED"))
            amt_record(a ? "undefined.cube_rim.anisotropy16" : "undefined.cube_rim.anisotropy1", 'U', 2, got[a].bytes, got[a].length);
    }
    unsigned rim = 0, inside = 0, rim_all = 0, inside_all = 0;
    const uint8_t *one = got[0].bytes, *sixteen = got[1].bytes;
    for (unsigned y = 0; y < W; y++) {
        for (unsigned x = 0; x < W; x++) {
            const double qx = (x + 0.5) * 2.08 / W - 1.04, qy = (y + 0.5) * 2.08 / W - 1.04, r2 = qx * qx + qy * qy;
            int worst = 0;

            if (r2 >= 1.0)
                continue;
            for (unsigned c = 0; c < 4; c++)
                worst = MAX(worst, abs(one[4 * (y * W + x) + c] - sixteen[4 * (y * W + x) + c]));
            if (r2 > 0.81) {
                rim_all++;
                rim += worst > 8;
            } else {
                inside_all++;
                inside += worst > 8;
            }
        }
    }
    amt_note("cube_rim: maxAnisotropy 16 against 1 changes %u of the rim's %u pixels by more than 8, and %u of the %u inside it",
             rim, rim_all, inside, inside_all);
    return true;
}

/* --- generateMipmapsForTexture: -------------------------------------------------------------------------------- */

/*
 * A power of two: every level is half the one above, and the natural filter is the 2 x 2 box, the mean of four
 * texels. Each level read back is compared with the box of the level above as it was read back; the mean is a
 * multiple of a quarter, and whether a device rounds it to nearest or cuts it off is not Metal's to say: within 1.
 */
static bool texture_mip_generate(struct amt *t)
{
    enum { N = 64, LEVELS = 7 };
    static uint8_t above[N * N * 4], level[N * N * 4], want[N * N * 4];
    char record[64];
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, LEVELS, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);

    NEED(tex && tex.mipmapLevelCount == LEVELS, "mip_generate: a managed %d x %d RGBA8Unorm texture with its %d levels", N, N, LEVELS);
    for (unsigned y = 0; y < N; y++)
        for (unsigned x = 0; x < N; x++)
            for (unsigned ch = 0; ch < 4; ch++)
                want[4 * (y * N + x) + ch] = (uint8_t)(x * (7 + 4 * ch) + y * (13 + 6 * ch) + ((x * y) >> 2) * 31 + ch * 59);
    [tex replaceRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0 withBytes:want bytesPerRow:N * 4];

    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    NEED(blit, "mip_generate: a blit encoder");
    [blit generateMipmapsForTexture:tex];
    [blit synchronizeResource:tex];             /* (managed: the CPU's copy is brought up to date when asked) */
    [blit endEncoding];
    if (!amt_commit_wait(cb, "mip_generate"))
        return false;

    for (unsigned l = 0; l < LEVELS; l++) {
        const unsigned n = N >> l;

        memset(level, 0xee, n * n * 4);
        [tex getBytes:level bytesPerRow:n * 4 fromRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:l];
        snprintf(record, sizeof(record), "texture.mip_generate.level%u", l);
        if (l == 0) {
            tex_same(level, n * n * 4, want, n * n * 4, 0, record, "mip_generate: level 0 is as it was uploaded");
        } else {
            for (unsigned y = 0; y < n; y++)
                for (unsigned x = 0; x < n; x++)
                    for (unsigned ch = 0; ch < 4; ch++) {
                        const uint8_t *a = above + 4 * (2 * y * 2 * n + 2 * x) + ch;

                        want[4 * (y * n + x) + ch] = (uint8_t)((a[0] + a[4] + a[2 * n * 4] + a[2 * n * 4 + 4] + 2) / 4);
                    }
            tex_same(level, n * n * 4, want, n * n * 4, 1, record,
                     "mip_generate: level %u (%u x %u) is the 2 x 2 box of level %u as read back (a mean of four, rounded either way)",
                     l, n, n, l - 1);
        }
        memcpy(above, level, n * n * 4);
    }
    return true;
}

/* A level from the one above by a linear filter at the centre of each of its texels: what a linear blit does. */
static void npot_linear(const uint8_t *src, unsigned sw, unsigned sh, uint8_t *dst, unsigned dw, unsigned dh)
{
    for (unsigned j = 0; j < dh; j++) {
        for (unsigned i = 0; i < dw; i++) {
            const double sx = (i + 0.5) * sw / dw - 0.5, sy = (j + 0.5) * sh / dh - 0.5;
            const double fx = sx - floor(sx), fy = sy - floor(sy);
            const unsigned x0 = (unsigned)MAX((int)floor(sx), 0), y0 = (unsigned)MAX((int)floor(sy), 0);
            const unsigned x1 = MIN((unsigned)((int)floor(sx) + 1), sw - 1), y1 = MIN((unsigned)((int)floor(sy) + 1), sh - 1);

            for (unsigned ch = 0; ch < 4; ch++) {
                const double top = (1 - fx) * src[4 * (y0 * sw + x0) + ch] + fx * src[4 * (y0 * sw + x1) + ch];
                const double bottom = (1 - fx) * src[4 * (y1 * sw + x0) + ch] + fx * src[4 * (y1 * sw + x1) + ch];

                dst[4 * (j * dw + i) + ch] = (uint8_t)lround((1 - fy) * top + fy * bottom);
            }
        }
    }
}

/* A level from the one above by the plain box: texels 2i and 2i + 1, and the odd one at the end left out. */
static void npot_box(const uint8_t *src, unsigned sw, unsigned sh, uint8_t *dst, unsigned dw, unsigned dh)
{
    for (unsigned j = 0; j < dh; j++) {
        for (unsigned i = 0; i < dw; i++) {
            const unsigned x0 = MIN(2 * i, sw - 1), x1 = MIN(2 * i + 1, sw - 1), y0 = MIN(2 * j, sh - 1), y1 = MIN(2 * j + 1, sh - 1);

            for (unsigned ch = 0; ch < 4; ch++)
                dst[4 * (j * dw + i) + ch] = (uint8_t)((src[4 * (y0 * sw + x0) + ch] + src[4 * (y0 * sw + x1) + ch] +
                                                        src[4 * (y1 * sw + x0) + ch] + src[4 * (y1 * sw + x1) + ch] + 2) / 4);
        }
    }
}

/*
 * Not a power of two: 37 x 23, whose levels are 18 x 11, 9 x 5, 4 x 2, 2 x 1, 1 x 1. Where the size of the level
 * above is odd, a texel of the level below covers a little more than two of its texels, and Metal does not say
 * which filter a device then uses: a linear filter at the texel's centre, an exact box, or the plain box of texels
 * 2i and 2i + 1 are all reasonable, and they sit up to one texel of the level above apart. So level 0 is a ramp
 * (red rises 6 a texel across, green 10 a texel down; blue and alpha are constant), on which every such filter
 * gives the ramp at the place it sits, and each level is compared with a linear filter of the level above as it was
 * read back, within: 1 for rounding, plus, on an axis where the level above is odd, one texel's step of that level
 * (6 * 37 / its width for red, 10 * 23 / its height for green). Blue and alpha must stay what they are, exactly.
 */
static bool texture_mip_generate_npot(struct amt *t)
{
    enum { W = 37, H = 23, LEVELS = 6, RED = 6, GREEN = 10 };
    static uint8_t above[W * H * 4], linear[W * H * 4], box[W * H * 4];
    char record[64];
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, W, H, 1, 1, LEVELS, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);

    NEED(tex && tex.mipmapLevelCount == LEVELS, "mip_generate_npot: a managed %d x %d RGBA8Unorm texture with its %d levels", W, H, LEVELS);
    for (unsigned y = 0; y < H; y++) {
        for (unsigned x = 0; x < W; x++) {
            uint8_t *p = above + 4 * (y * W + x);

            p[0] = (uint8_t)(RED * x), p[1] = (uint8_t)(GREEN * y), p[2] = 77, p[3] = 255;
        }
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:above bytesPerRow:W * 4];

    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    NEED(blit, "mip_generate_npot: a blit encoder");
    [blit generateMipmapsForTexture:tex];
    [blit endEncoding];
    if (!amt_commit_wait(cb, "mip_generate_npot"))
        return false;

    for (unsigned l = 0; l < LEVELS; l++) {
        const unsigned w = MAX(W >> l, 1), h = MAX(H >> l, 1);
        const unsigned sw = l ? MAX(W >> (l - 1), 1) : W, sh = l ? MAX(H >> (l - 1), 1) : H;       /* the level above */
        NSData *got = amt_read(t, tex, l, 0, 4, "mip_generate_npot");       /* (the card's copy, by a blit) */

        if (!got)
            return false;
        const uint8_t *level = got.bytes;

        snprintf(record, sizeof(record), "texture.mip_generate_npot.level%u", l);
        if (l == 0) {
            tex_same(level, got.length, above, W * H * 4, 0, record, "mip_generate_npot: level 0 is as it was uploaded");
            continue;
        }
        const int tol[4] = { 1 + ((sw & 1) && sw > 1 ? (int)ceil((double)RED * W / sw) : 0),
                             1 + ((sh & 1) && sh > 1 ? (int)ceil((double)GREEN * H / sh) : 0), 0, 0 };
        int worst[4] = { 0, 0, 0, 0 }, worst_box = 0;
        unsigned bad = 0;

        npot_linear(above, sw, sh, linear, w, h);
        npot_box(above, sw, sh, box, w, h);
        for (unsigned i = 0; i < w * h * 4; i++) {
            const int diff = abs((int)level[i] - (int)linear[i]);

            worst[i & 3] = MAX(worst[i & 3], diff);
            worst_box = MAX(worst_box, abs((int)level[i] - (int)box[i]));
            bad += diff > tol[i & 3];
        }
        amt_record(record, 'U', MAX(tol[0], tol[1]), level, w * h * 4);
        CHECK(!bad, "mip_generate_npot: level %u (%u x %u) is level %u (%u x %u) as read back through a linear filter: red within %d, "
              "green within %d (1, and one texel's step of the level above where its size is odd), blue and alpha exactly "
              "(worst %d, %d, %d, %d; %u bytes off)", l, w, h, l - 1, sw, sh, tol[0], tol[1], worst[0], worst[1], worst[2], worst[3], bad);
        amt_note("mip_generate_npot: level %u is within %d of a linear filter at each texel's centre, within %d of the plain 2 x 2 box",
                 l, MAX(MAX(worst[0], worst[1]), MAX(worst[2], worst[3])), worst_box);
        memcpy(above, level, w * h * 4);
    }
    return true;
}

/* --- pixel formats --------------------------------------------------------------------------------------------- */

enum { F_UNORM, F_SNORM, F_UINT, F_SINT, F_FLOAT };
enum { L_PLAIN, L_BGRA, L_A, L_10A2, L_11_11_10F, L_9E5 };      /* how the channels lie in a texel */
enum { FMT_RENDER = 1, FMT_SRGB = 2 };

struct tex_fmt {
    MTLPixelFormat format;
    const char *name;
    uint8_t type, layout, channels, bits, flags;
};

/*
 * Formats every Mac has. FMT_RENDER: a colour attachment on every Mac (A8Unorm and RGB9E5Float are not, on the
 * GPUs of Intel Macs).
 */
#define FMT(name, type, layout, channels, bits, flags) { MTLPixelFormat##name, #name, type, layout, channels, bits, flags }
static const struct tex_fmt g_fmt[] = {
    FMT(R8Unorm, F_UNORM, L_PLAIN, 1, 8, FMT_RENDER),
    FMT(R8Snorm, F_SNORM, L_PLAIN, 1, 8, FMT_RENDER),
    FMT(R8Uint, F_UINT, L_PLAIN, 1, 8, FMT_RENDER),
    FMT(R8Sint, F_SINT, L_PLAIN, 1, 8, FMT_RENDER),
    FMT(R16Unorm, F_UNORM, L_PLAIN, 1, 16, FMT_RENDER),
    FMT(R16Snorm, F_SNORM, L_PLAIN, 1, 16, FMT_RENDER),
    FMT(R16Uint, F_UINT, L_PLAIN, 1, 16, FMT_RENDER),
    FMT(R16Sint, F_SINT, L_PLAIN, 1, 16, FMT_RENDER),
    FMT(R16Float, F_FLOAT, L_PLAIN, 1, 16, FMT_RENDER),
    FMT(RG8Unorm, F_UNORM, L_PLAIN, 2, 8, FMT_RENDER),
    FMT(RG8Snorm, F_SNORM, L_PLAIN, 2, 8, FMT_RENDER),
    FMT(RG8Uint, F_UINT, L_PLAIN, 2, 8, FMT_RENDER),
    FMT(RG8Sint, F_SINT, L_PLAIN, 2, 8, FMT_RENDER),
    FMT(RG16Unorm, F_UNORM, L_PLAIN, 2, 16, FMT_RENDER),
    FMT(RG16Snorm, F_SNORM, L_PLAIN, 2, 16, FMT_RENDER),
    FMT(RG16Uint, F_UINT, L_PLAIN, 2, 16, FMT_RENDER),
    FMT(RG16Sint, F_SINT, L_PLAIN, 2, 16, FMT_RENDER),
    FMT(RG16Float, F_FLOAT, L_PLAIN, 2, 16, FMT_RENDER),
    FMT(R32Uint, F_UINT, L_PLAIN, 1, 32, FMT_RENDER),
    FMT(R32Sint, F_SINT, L_PLAIN, 1, 32, FMT_RENDER),
    FMT(R32Float, F_FLOAT, L_PLAIN, 1, 32, FMT_RENDER),
    FMT(RG32Uint, F_UINT, L_PLAIN, 2, 32, FMT_RENDER),
    FMT(RG32Sint, F_SINT, L_PLAIN, 2, 32, FMT_RENDER),
    FMT(RG32Float, F_FLOAT, L_PLAIN, 2, 32, FMT_RENDER),
    FMT(RGBA8Unorm, F_UNORM, L_PLAIN, 4, 8, FMT_RENDER),
    FMT(RGBA8Unorm_sRGB, F_UNORM, L_PLAIN, 4, 8, FMT_RENDER | FMT_SRGB),
    FMT(RGBA8Snorm, F_SNORM, L_PLAIN, 4, 8, FMT_RENDER),
    FMT(RGBA8Uint, F_UINT, L_PLAIN, 4, 8, FMT_RENDER),
    FMT(RGBA8Sint, F_SINT, L_PLAIN, 4, 8, FMT_RENDER),
    FMT(BGRA8Unorm, F_UNORM, L_BGRA, 4, 8, FMT_RENDER),
    FMT(BGRA8Unorm_sRGB, F_UNORM, L_BGRA, 4, 8, FMT_RENDER | FMT_SRGB),
    FMT(RGB10A2Unorm, F_UNORM, L_10A2, 4, 0, FMT_RENDER),
    FMT(RGB10A2Uint, F_UINT, L_10A2, 4, 0, FMT_RENDER),
    FMT(RG11B10Float, F_FLOAT, L_11_11_10F, 3, 0, FMT_RENDER),
    FMT(RGB9E5Float, F_FLOAT, L_9E5, 3, 0, 0),
    FMT(RGBA16Unorm, F_UNORM, L_PLAIN, 4, 16, FMT_RENDER),
    FMT(RGBA16Snorm, F_SNORM, L_PLAIN, 4, 16, FMT_RENDER),
    FMT(RGBA16Uint, F_UINT, L_PLAIN, 4, 16, FMT_RENDER),
    FMT(RGBA16Sint, F_SINT, L_PLAIN, 4, 16, FMT_RENDER),
    FMT(RGBA16Float, F_FLOAT, L_PLAIN, 4, 16, FMT_RENDER),
    FMT(RGBA32Uint, F_UINT, L_PLAIN, 4, 32, FMT_RENDER),
    FMT(RGBA32Sint, F_SINT, L_PLAIN, 4, 32, FMT_RENDER),
    FMT(RGBA32Float, F_FLOAT, L_PLAIN, 4, 32, FMT_RENDER),
    FMT(A8Unorm, F_UNORM, L_A, 1, 8, 0),
};

#define FMT_N 16                        /* texels of a format's test: 4 x 4 */

static unsigned fmt_bytes(const struct tex_fmt *f)
{
    return f->layout <= L_A ? f->channels * f->bits / 8u : 4;
}

static uint32_t g_tex_rand;

static uint32_t tex_rand(void)             /* 24 bits, the same ones every run */
{
    g_tex_rand = g_tex_rand * 1664525u + 1013904223u;
    return g_tex_rand >> 8;
}

/*
 * The texels of a format's test: the first eight hold the ends of each channel's range and the values next to
 * them, the rest are scattered. Floats are finite and normal, or zero (what becomes of a NaN or a denormal on its
 * way through a shader is not Metal's to say).
 */
static void fmt_texels(const struct tex_fmt *f, uint8_t *out)
{
    static const uint32_t edge8[8] = { 0x00, 0xff, 0x80, 0x7f, 0x01, 0x81, 0xfe, 0x40 };
    static const uint32_t edge16[8] = { 0x0000, 0xffff, 0x8000, 0x7fff, 0x0001, 0x8001, 0xfffe, 0x1234 };
    static const uint32_t edge32[8] = { 0, 0xffffffffu, 0x80000000u, 0x7fffffffu, 1, 0x80000001u, 0xfffffffeu, 0x12345678u };
    /* 0, 1, -1, 0.5, the largest, its negative, the smallest normal, a third (rounded) */
    static const uint32_t half[8] = { 0x0000, 0x3c00, 0xbc00, 0x3800, 0x7bff, 0xfbff, 0x0400, 0x3555 };
    static const float single[8] = { 0.0f, 1.0f, -1.0f, 0.5f, 3.0e38f, -3.0e38f, 1.5e-30f, 0.3333333433f };
    static const uint32_t packed[8] = { 0, 0xffffffffu, 0x000003ffu, 0x000ffc00u, 0x3ff00000u, 0xc0000000u, 0x40000001u, 0x9abcdef0u };
    const unsigned bytes = fmt_bytes(f);

    g_tex_rand = (uint32_t)f->format * 2654435761u + 12345u;
    for (unsigned i = 0; i < FMT_N; i++) {
        uint8_t *p = out + i * bytes;
        uint32_t v = 0;

        if (f->layout == L_11_11_10F) {             /* three floats without a sign: 5 bits of exponent, 6, 6 and 5 of mantissa */
            for (unsigned c = 0; c < 3; c++) {
                const unsigned mbits = c == 2 ? 5 : 6;
                unsigned e = 1 + tex_rand() % 30, m = tex_rand() & ((1u << mbits) - 1);

                if (i == 0)
                    e = 0, m = 0;                           /* 0 */
                else if (i == 1)
                    e = 30, m = (1u << mbits) - 1;          /* the largest finite */
                else if (i == 2)
                    e = 15, m = 0;                          /* 1 */
                else if (i == 3)
                    e = 1, m = 0;                           /* the smallest normal */
                v |= (e << mbits | m) << (c * 11);
            }
            memcpy(p, &v, 4);
        } else if (f->layout == L_10A2 || f->layout == L_9E5) {
            v = i < 8 ? packed[i] : tex_rand() << 16 ^ tex_rand();
            memcpy(p, &v, 4);
        } else {
            for (unsigned c = 0; c < f->channels; c++) {
                const unsigned k = (i + 3 * c) & 7;

                if (f->type == F_FLOAT && f->bits == 16)
                    v = i < 8 ? half[k] : (tex_rand() & 0x83ff) | (1 + tex_rand() % 30) << 10;
                else if (f->type == F_FLOAT && i < 8)
                    memcpy(&v, &single[k], 4);
                else if (f->type == F_FLOAT)
                    v = (tex_rand() & 1) << 31 | (64 + tex_rand() % 127) << 23 | (tex_rand() & 0x7fffff);
                else
                    v = i >= 8 ? tex_rand() << 16 ^ tex_rand() : f->bits == 8 ? edge8[k] : f->bits == 16 ? edge16[k] : edge32[k];
                memcpy(p + c * f->bits / 8, &v, f->bits / 8);
            }
        }
    }
}

static double srgb_to_linear(double c)
{
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

/*
 * 16 texels of an sRGB format as a shader read them (four floats each) against what the texels decode to. Red,
 * green and blue go through the sRGB curve, and how precisely a device follows it is the hardware's (see the top
 * of the file): within 0.5/255. Alpha is not sRGB, and is held to what any unorm channel is. Two checks and two
 * records, each with its own tolerance.
 */
static void tex_same_srgb(const void *got_, size_t got_n, const float *want, const char *record, const char *what)
{
    enum { N = 16 };
    float got[N * 4], rgb[N * 3], want_rgb[N * 3], alpha[N], want_alpha[N];
    char name[128];

    if (!got_ || got_n < sizeof(got)) {
        amt_check(0, "%s: %zu bytes read back, %zu are needed", what, got_ ? got_n : 0, sizeof(got));
        return;
    }
    memcpy(got, got_, sizeof(got));
    for (unsigned i = 0; i < N; i++) {
        for (unsigned c = 0; c < 3; c++) {
            rgb[3 * i + c] = got[4 * i + c];
            want_rgb[3 * i + c] = want[4 * i + c];
        }
        alpha[i] = got[4 * i + 3];
        want_alpha[i] = want[4 * i + 3];
    }
    snprintf(name, sizeof(name), "%s.rgb", record);
    tex_same_f(rgb, sizeof(rgb), want_rgb, N * 3, TOL_SRGB, name, "%s: red, green and blue are the texels' codes through the sRGB curve "
               "(0.5/255: how precisely the curve is followed is the hardware's, Metal does not define it; Apple's GPU is within "
               "1.2e-4, the Arc's sampler within 0.0012)", what);
    snprintf(name, sizeof(name), "%s.alpha", record);
    tex_same_f(alpha, sizeof(alpha), want_alpha, N, TOL_NORM, name, "%s: alpha is not sRGB: code / 255", what);
}

static float half_to_float(unsigned h)
{
    const int e = (h >> 10) & 31, m = h & 0x3ff;
    const double v = e ? ldexp(1024 + m, e - 25) : ldexp(m, -24);

    return (float)(h & 0x8000 ? -v : v);
}

/* What a texel is to a shader: f for a texture2d<float>, u for a texture2d<uint> or <int> (the bits of the int). */
struct fmt_value {
    double f[4];
    uint32_t u[4];
};

/*
 * Metal's rules: a unorm of n bits is c / (2^n - 1); a snorm is c / (2^(n-1) - 1), and the most negative code is
 * -1 as the one above it is; an integer is itself; a channel the format has not is 0, and alpha 1; an sRGB format
 * holds red, green and blue through the sRGB curve and alpha as it is.
 */
static void fmt_decode(const struct tex_fmt *f, const uint8_t *p, struct fmt_value *o)
{
    static const uint8_t bgra[4] = { 2, 1, 0, 3 };
    uint32_t w = 0;

    *o = (struct fmt_value){ { 0, 0, 0, 1 }, { 0, 0, 0, 1 } };
    switch (f->layout) {
    case L_10A2:                        /* red in bits 0 to 9, green 10 to 19, blue 20 to 29, alpha 30 and 31 */
        memcpy(&w, p, 4);
        for (unsigned c = 0; c < 4; c++) {
            o->u[c] = c < 3 ? (w >> (10 * c)) & 0x3ff : w >> 30;
            o->f[c] = o->u[c] / (c < 3 ? 1023.0 : 3.0);
        }
        break;
    case L_11_11_10F:                   /* red in bits 0 to 10, green 11 to 21, blue 22 to 31 */
        memcpy(&w, p, 4);
        for (unsigned c = 0; c < 3; c++) {
            const int mbits = c == 2 ? 5 : 6;
            const unsigned field = (w >> (11 * c)) & ((1u << (mbits + 5)) - 1);
            const int e = (int)(field >> mbits), m = (int)(field & ((1u << mbits) - 1));

            o->f[c] = e ? ldexp((1 << mbits) + m, e - 15 - mbits) : ldexp(m, -14 - mbits);
        }
        break;
    case L_9E5:                         /* three mantissas of 9 bits, then one exponent of 5 for all */
        memcpy(&w, p, 4);
        for (unsigned c = 0; c < 3; c++)
            o->f[c] = ldexp((w >> (9 * c)) & 0x1ff, (int)(w >> 27) - 15 - 9);
        break;
    default:
        for (unsigned c = 0; c < f->channels; c++) {
            const unsigned at = f->layout == L_BGRA ? bgra[c] : f->layout == L_A ? 3 : c;
            const int64_t top = (int64_t)1 << (f->bits - 1);

            w = 0;
            memcpy(&w, p + c * f->bits / 8, f->bits / 8);
            const int64_t s = ((int64_t)w ^ top) - top;         /* with its sign */

            switch (f->type) {
            case F_UNORM:   o->f[at] = w / (double)(2 * top - 1); break;
            case F_SNORM:   o->f[at] = fmax(s / (double)(top - 1), -1.0); break;
            case F_UINT:    o->u[at] = w; break;
            case F_SINT:    o->u[at] = (uint32_t)s; break;
            default:
                if (f->bits == 16) {
                    o->f[at] = half_to_float(w);
                } else {
                    float v;

                    memcpy(&v, &w, 4);
                    o->f[at] = v;
                }
                break;
            }
        }
        break;
    }
    if (f->flags & FMT_SRGB)
        for (unsigned c = 0; c < 3; c++)
            o->f[c] = srgb_to_linear(o->f[c]);
}

/* The bytes a device stores when what the texels decode to is rendered: the texels, but that a snorm's most
 * negative code, which is -1, comes back as the other -1. */
static void fmt_rendered(const struct tex_fmt *f, uint8_t *texels)
{
    if (f->type != F_SNORM)
        return;
    for (unsigned i = 0; i < FMT_N * f->channels; i++) {
        uint8_t *p = texels + i * f->bits / 8;

        if (f->bits == 8 && p[0] == 0x80)
            p[0] = 0x81;
        else if (f->bits == 16 && p[0] == 0x00 && p[1] == 0x80)
            p[0] = 0x01;
    }
}

/*
 * What the tests of the formats share, made when the first of them needs it: for each way a shader sees a texel
 * (float, uint, int, depth) a library of two functions, one that samples a 4 x 4 texture into a 4 x 4 target of
 * four 32-bit channels of that kind, one that writes values from a buffer into the format under test.
 */
enum { KIND_FLOAT, KIND_UINT, KIND_INT, KIND_DEPTH, KINDS };

struct tex_fmt_ctx {
    id<MTLSamplerState> nearest;
    id<MTLLibrary> lib[KINDS];
    id<MTLRenderPipelineState> sample[KINDS];
    bool tried[KINDS];
    /* and for the BC formats: a texture drawn one texel to a pixel into an RGBA8Unorm and an RGBA8Unorm_sRGB target */
    id<MTLLibrary> bc_lib;
    id<MTLRenderPipelineState> bc_draw[2];
    bool bc_tried[2];
};

#define FMT_FS(T, V) \
    "fragment " V " fs_sample(VOut in [[stage_in]], texture2d<" T "> tex [[texture(0)]], sampler smp [[sampler(0)]])\n" \
    "{\n" \
    "    return tex.sample(smp, in.pos.xy * 0.25);\n" \
    "}\n" \
    "fragment " V " fs_render(VOut in [[stage_in]], const device " V " *value [[buffer(0)]])\n" \
    "{\n" \
    "    return value[uint(in.pos.y) * 4 + uint(in.pos.x)];\n" \
    "}\n"

static const char *const g_fmt_fs[KINDS] = {
    FMT_FS("float", "float4"),
    FMT_FS("uint", "uint4"),
    FMT_FS("int", "int4"),
    "struct DepthOut {\n"
    "    float depth [[depth(any)]];\n"
    "};\n"
    "fragment float4 fs_sample(VOut in [[stage_in]], depth2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
    "{\n"
    "    return float4(tex.sample(smp, in.pos.xy * 0.25), 0.0, 0.0, 1.0);\n"
    "}\n"
    "fragment DepthOut fs_render(VOut in [[stage_in]], const device float4 *value [[buffer(0)]])\n"
    "{\n"
    "    DepthOut out;\n"
    "    out.depth = value[uint(in.pos.y) * 4 + uint(in.pos.x)].x;\n"
    "    return out;\n"
    "}\n",
};

static const char *const g_kind_name[KINDS] = { "float", "uint", "int", "depth" };
static const MTLPixelFormat g_kind_target[KINDS] = { MTLPixelFormatRGBA32Float, MTLPixelFormatRGBA32Uint, MTLPixelFormatRGBA32Sint,
                                                     MTLPixelFormatRGBA32Float };

static bool fmt_kind(struct amt *t, struct tex_fmt_ctx *cx, unsigned kind, const char *name)
{
    if (!cx->tried[kind]) {
        char what[64];

        snprintf(what, sizeof(what), "format tests (%s)", g_kind_name[kind]);
        cx->tried[kind] = true;
        cx->lib[kind] = amt_library(t, tex_source(g_fmt_fs[kind]), what);
        cx->sample[kind] = amt_pipeline(t, cx->lib[kind], @"tex_vs", @"fs_sample", g_kind_target[kind], nil, what);
    }
    if (!cx->nearest)
        cx->nearest = tex_nearest(t);
    NEED(cx->lib[kind] && cx->sample[kind] && cx->nearest, "%s: the shaders, the pipeline state and the sampler state the format tests "
         "sample a %s texture with", name, g_kind_name[kind]);
    return true;
}

/*
 * One colour format: 16 known texels are uploaded into a managed 4 x 4 texture and read back, from the CPU's copy
 * and from the card's; the texture is sampled with a nearest sampler into a float (uint, int) target and each
 * channel compared with what the texel's bits decode to; and, if the format can be rendered to, what the texels
 * decode to is rendered into a texture of the format, whose bytes must be the texels again.
 */
static bool texture_format(struct amt *t, struct tex_fmt_ctx *cx, const struct tex_fmt *f)
{
    const unsigned bytes = fmt_bytes(f), kind = f->type == F_UINT ? KIND_UINT : f->type == F_SINT ? KIND_INT : KIND_FLOAT;
    const bool srgb = f->flags & FMT_SRGB;
    const float tol = kind != KIND_FLOAT || f->type == F_FLOAT ? 0 : TOL_NORM;
    uint8_t texels[FMT_N * 16], back[FMT_N * 16];
    float want_f[FMT_N * 4];
    uint32_t want_u[FMT_N * 4];
    char record[96], what[96];

    fmt_texels(f, texels);
    for (unsigned i = 0; i < FMT_N; i++) {
        struct fmt_value v;

        fmt_decode(f, texels + i * bytes, &v);
        for (unsigned c = 0; c < 4; c++) {
            want_f[4 * i + c] = (float)v.f[c];
            want_u[4 * i + c] = v.u[c];
        }
    }

    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, f->format, 4, 4, 1, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    NEED(tex && tex.pixelFormat == f->format, "%s: a managed 4 x 4 texture", f->name);
    [tex replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:texels bytesPerRow:4 * bytes];
    memset(back, 0xee, sizeof(back));
    [tex getBytes:back bytesPerRow:4 * bytes fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
    tex_same(back, FMT_N * bytes, texels, FMT_N * bytes, 0, NULL, "%s: 16 texels (%u bytes each) written with replaceRegion come back from "
             "getBytes", f->name, bytes);
    NSData *got = amt_read(t, tex, 0, 0, bytes, f->name);
    if (!got)
        return false;
    snprintf(record, sizeof(record), "texture.format.%s.bytes", f->name);
    tex_same(got.bytes, got.length, texels, FMT_N * bytes, 0, record, "%s: and from the card's copy, by a blit into a buffer", f->name);

    if (!fmt_kind(t, cx, kind, f->name))
        return false;
    struct tex_draw d = { .pso = cx->sample[kind], .format = g_kind_target[kind], .w = 4, .h = 4, .tex = { tex }, .smp = { cx->nearest } };

    got = tex_draw(t, &d, f->name);
    if (!got)
        return false;
    snprintf(record, sizeof(record), "texture.format.%s.sampled", f->name);
    snprintf(what, sizeof(what), "%s: sampled (nearest) as texture2d<float>", f->name);
    if (srgb)
        tex_same_srgb(got.bytes, got.length, want_f, record, what);
    else if (kind == KIND_FLOAT)
        tex_same_f(got.bytes, got.length, want_f, FMT_N * 4, tol, record, "%s, each channel is what the texel's bits decode to", what);
    else
        tex_same(got.bytes, got.length, want_u, sizeof(want_u), 0, record, "%s: sampled (nearest) as texture2d<%s>, each channel is "
                 "the texel's integer", f->name, g_kind_name[kind]);

    if (f->flags & FMT_RENDER) {
        struct tex_draw r = { .pso = amt_pipeline(t, cx->lib[kind], @"tex_vs", @"fs_render", f->format, nil, f->name),
                              .format = f->format, .w = 4, .h = 4, .bpp = bytes,
                              .par = kind == KIND_FLOAT ? (const void *)want_f : (const void *)want_u, .par_len = FMT_N * 16 };

        got = tex_draw(t, &r, f->name);
        if (!got)
            return false;
        fmt_rendered(f, texels);
        snprintf(record, sizeof(record), "texture.format.%s.rendered", f->name);
        tex_same(got.bytes, got.length, texels, FMT_N * bytes, 0, record, "%s: the same 16 values returned by a fragment shader into a "
                 "texture of the format are stored as the texels' bytes", f->name);
    }
    amt_note("%s: 16 texels uploaded and read back (getBytes, blit); sampled as %s, %s%s", f->name, g_kind_name[kind],
             srgb ? "within 0.5/255 of the sRGB curve (alpha within 5e-7)" : tol > 0 ? "within 5e-7" : "exact",
             f->flags & FMT_RENDER ? "; rendered to and read back, exact" : "; not rendered to (not a colour attachment on every Mac)");
    return true;
}

/* --- depth and stencil formats --------------------------------------------------------------------------------- */

struct tex_ds {
    MTLPixelFormat format;
    const char *name;
    bool depth, stencil;
    uint8_t depth_bytes;                /* of a depth in a buffer: 4 a float, 2 a 16-bit unorm; 0: none, or not known here */
    double depth_max;                   /* the largest code of a unorm depth; 0: the depth is a float */
    MTLPixelFormat stencil_view;        /* the format of the view a shader reads the stencil of a combined format through */
};

static const struct tex_ds g_ds[] = {
    { MTLPixelFormatDepth32Float, "Depth32Float", true, false, 4, 0, MTLPixelFormatInvalid },
    { MTLPixelFormatDepth16Unorm, "Depth16Unorm", true, false, 2, 65535, MTLPixelFormatInvalid },
    { MTLPixelFormatStencil8, "Stencil8", false, true, 0, 0, MTLPixelFormatInvalid },
    { MTLPixelFormatDepth32Float_Stencil8, "Depth32Float_Stencil8", true, true, 4, 0, MTLPixelFormatX32_Stencil8 },
    /* (how its depth lies in a buffer is not something this Mac can show: its depth is only rendered and sampled) */
    { MTLPixelFormatDepth24Unorm_Stencil8, "Depth24Unorm_Stencil8", true, true, 0, 16777215, MTLPixelFormatX24_Stencil8 },
};

static id<MTLRenderPipelineState> tex_depth_pipeline(struct amt *t, id<MTLLibrary> lib, const struct tex_ds *f)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    NSError *error = nil;

    if (!lib)
        return nil;
    pd.vertexFunction = [lib newFunctionWithName:@"tex_vs"];
    pd.fragmentFunction = [lib newFunctionWithName:@"fs_render"];
    pd.depthAttachmentPixelFormat = f->format;
    if (f->stencil)
        pd.stencilAttachmentPixelFormat = f->format;
    if (!pd.vertexFunction || !pd.fragmentFunction) {
        amt_check(0, "%s: the library has tex_vs and fs_render", f->name);
        return nil;
    }
    id<MTLRenderPipelineState> state = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
    amt_check(state != nil, "%s: a render pipeline state with no colour attachment, whose fragment function returns a depth%s%s", f->name,
              state ? "" : ": ", state ? "" : (error ? error.localizedDescription.UTF8String : "no error given"));
    return state;
}

/*
 * One depth or stencil format, on a private 4 x 4 texture, twice: with values copied in from a buffer by a blit,
 * then with values rendered (the depth returned by a fragment shader, the stencil cleared to 0xA5 by the pass).
 * Each time the planes are read back by a blit (exact) and sampled in a shader: the depth as depth2d<float>, the
 * stencil as texture2d<uint> (of a combined format, through a view of its stencil).
 *
 * A float depth is stored as it is. A unorm depth of code c reads as c / max; rendered, the shader returns
 * (c + 0.25) / max, which is stored as c whether the device rounds to nearest or cuts off, so the bytes are exact.
 */
static bool texture_format_ds(struct amt *t, struct tex_fmt_ctx *cx, const struct tex_ds *f)
{
    const bool combined = f->depth && f->stencil;
    const MTLBlitOption dopt = combined ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;
    const MTLBlitOption sopt = combined ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionNone;
    const float tol = f->depth_max > 0 ? TOL_NORM : 0;
    id<MTLRenderPipelineState> pso = nil;
    id<MTLDepthStencilState> dss = nil;
    char record[96], what[160];

    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, f->format, 4, 4, 1, 1, 1,
                                 MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | (combined ? MTLTextureUsagePixelFormatView : 0),
                                 MTLStorageModePrivate);
    NEED(tex && tex.pixelFormat == f->format, "%s: a private 4 x 4 texture to sample and to render to", f->name);
    id<MTLTexture> stencil = tex;
    if (combined) {
        stencil = [tex newTextureViewWithPixelFormat:f->stencil_view];
        NEED(stencil && stencil.pixelFormat == f->stencil_view, "%s: a view of its stencil for a shader to read", f->name);
    }
    if (f->depth) {
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];

        if (!fmt_kind(t, cx, KIND_DEPTH, f->name))
            return false;
        dd.depthCompareFunction = MTLCompareFunctionAlways;
        dd.depthWriteEnabled = YES;
        dss = [t->dev newDepthStencilStateWithDescriptor:dd];
        NEED(dss, "%s: a depth state that always passes and writes", f->name);
        pso = tex_depth_pipeline(t, cx->lib[KIND_DEPTH], f);
        if (!pso)
            return false;
    }
    if (f->stencil && !fmt_kind(t, cx, KIND_UINT, f->name))
        return false;

    for (unsigned pass = 0; pass < 2; pass++) {
        const char *how = pass ? "rendered" : "copied";
        const bool depth = f->depth && (pass || f->depth_bytes);
        float value[FMT_N][4], want_d[FMT_N * 4];
        uint8_t depth_bytes[FMT_N * 4], sval[FMT_N];
        uint32_t want_s[FMT_N];

        for (unsigned i = 0; i < FMT_N; i++) {
            const unsigned k = pass ? FMT_N - 1 - i : i;        /* (the rendered values are the copied ones, in another order) */
            const float fl = k == 0 ? 0.0f : k == 1 ? 1.0f : (float)((k * 0x9e3779b1u >> 8) & 0xffffff) / 16777216.0f;
            const uint32_t code = k == 0 ? 0 : k == 1 ? (uint32_t)f->depth_max : (k * 40503u + 977u) & 0xffff;
            const float stored = f->depth_max > 0 ? (float)(code / f->depth_max) : fl;

            value[i][0] = f->depth_max > 0 ? (code == (uint32_t)f->depth_max ? 1.0f : (float)((code + 0.25) / f->depth_max)) : fl;
            value[i][1] = value[i][2] = value[i][3] = 0;
            want_d[4 * i] = stored, want_d[4 * i + 1] = 0, want_d[4 * i + 2] = 0, want_d[4 * i + 3] = 1;
            if (f->depth_bytes == 4)
                memcpy(depth_bytes + 4 * i, &stored, 4);
            else
                depth_bytes[2 * i] = (uint8_t)code, depth_bytes[2 * i + 1] = (uint8_t)(code >> 8);
            sval[i] = pass ? 0xa5 : i == 0 ? 0 : i == 1 ? 255 : (uint8_t)(i * 37 + 11);
            want_s[i] = sval[i];
        }

        if (!pass) {
            snprintf(what, sizeof(what), "%s: depths copied in from a buffer", f->name);
            if (depth && !tex_blit_write(t, tex, depth_bytes, f->depth_bytes, dopt, what))
                return false;
            snprintf(what, sizeof(what), "%s: stencil values copied in from a buffer", f->name);
            if (f->stencil && !tex_blit_write(t, tex, sval, 1, sopt, what))
                return false;
        } else {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            id<MTLBuffer> values = nil;

            if (f->depth) {
                values = [t->dev newBufferWithBytes:value length:sizeof(value) options:MTLResourceStorageModeShared];
                NEED(values, "%s: a shared buffer of the depths to render", f->name);
                rp.depthAttachment.texture = tex;
                rp.depthAttachment.loadAction = MTLLoadActionClear;
                rp.depthAttachment.storeAction = MTLStoreActionStore;
                rp.depthAttachment.clearDepth = 1.0;
            }
            if (f->stencil) {
                rp.stencilAttachment.texture = tex;
                rp.stencilAttachment.loadAction = MTLLoadActionClear;
                rp.stencilAttachment.storeAction = MTLStoreActionStore;
                rp.stencilAttachment.clearStencil = 0xa5;
            }
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            NEED(enc, "%s: a render encoder for a pass with only this texture", f->name);
            if (f->depth) {
                [enc setRenderPipelineState:pso];
                [enc setDepthStencilState:dss];
                [enc setFragmentBuffer:values offset:0 atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding];
            snprintf(what, sizeof(what), "%s: a pass that renders into it", f->name);
            if (!amt_commit_wait(cb, what))
                return false;
        }

        if (depth) {
            if (f->depth_bytes) {
                NSData *got = tex_blit_read(t, tex, 4 * f->depth_bytes, 4, dopt, f->name);

                if (!got)
                    return false;
                snprintf(record, sizeof(record), "texture.format.%s.depth.%s.bytes", f->name, how);
                tex_same(got.bytes, got.length, depth_bytes, FMT_N * f->depth_bytes, 0, record,
                         "%s: 16 depths %s read back by a blit into a buffer", f->name,
                         pass ? "returned by a fragment shader" : "copied in from a buffer");
            }
            struct tex_draw d = { .pso = cx->sample[KIND_DEPTH], .format = MTLPixelFormatRGBA32Float, .w = 4, .h = 4, .tex = { tex },
                                  .smp = { cx->nearest } };
            NSData *got = tex_draw(t, &d, f->name);

            if (!got)
                return false;
            snprintf(record, sizeof(record), "texture.format.%s.depth.%s.sampled", f->name, how);
            tex_same_f(got.bytes, got.length, want_d, FMT_N * 4, tol, record, "%s: the depths %s, sampled (nearest) as depth2d<float>",
                       f->name, how);
        }
        if (f->stencil) {
            uint32_t red[FMT_N];
            NSData *got = tex_blit_read(t, tex, 4, 4, sopt, f->name);

            if (!got)
                return false;
            snprintf(record, sizeof(record), "texture.format.%s.stencil.%s.bytes", f->name, how);
            tex_same(got.bytes, got.length, sval, FMT_N, 0, record, "%s: 16 stencil values %s read back by a blit into a buffer", f->name,
                     pass ? "cleared to 0xA5 by the pass" : "copied in from a buffer");

            struct tex_draw d = { .pso = cx->sample[KIND_UINT], .format = MTLPixelFormatRGBA32Uint, .w = 4, .h = 4, .tex = { stencil },
                                  .smp = { cx->nearest } };

            got = tex_draw(t, &d, f->name);
            if (!got || got.length < FMT_N * 16)
                return false;
            for (unsigned i = 0; i < FMT_N; i++)
                memcpy(&red[i], (const uint8_t *)got.bytes + 16 * i, 4);
            snprintf(record, sizeof(record), "texture.format.%s.stencil.%s.sampled", f->name, how);
            tex_same(red, sizeof(red), want_s, sizeof(want_s), 0, record, "%s: the stencil values %s, sampled (nearest) as texture2d<uint>%s: "
                     "the red channel", f->name, how, combined ? " through a view of the stencil" : "");
        }
    }
    amt_note("%s: private; %s%s%s", f->name,
             f->depth ? (f->depth_bytes ? "depth copied in by a blit and rendered by a fragment shader, each read back by a blit (exact) "
                                          "and sampled as depth2d<float>" : "depth rendered by a fragment shader and sampled as "
                                          "depth2d<float> (not copied to or from a buffer)") : "",
             f->depth && f->stencil ? "; " : "",
             f->stencil ? "stencil copied in by a blit and cleared by a pass, each read back by a blit (exact) and sampled as "
                          "texture2d<uint>" : "");
    return true;
}

/* --- BC formats ------------------------------------------------------------------------------------------------ */

static void bc_pack(const uint8_t index[16], unsigned bits, uint8_t *out)       /* 16 indices of `bits` bits, the first one lowest */
{
    uint64_t all = 0;

    for (unsigned i = 0; i < 16; i++)
        all |= (uint64_t)index[i] << (bits * i);
    for (unsigned k = 0; k < 2 * bits; k++)
        out[k] = (uint8_t)(all >> (8 * k));
}

/* BC1's block: two colours of 5:6:5 bits and 16 indices of 2 bits. */
static void bc_color_block(uint8_t out[8], unsigned c0, unsigned c1, const uint8_t index[16])
{
    out[0] = (uint8_t)c0, out[1] = (uint8_t)(c0 >> 8), out[2] = (uint8_t)c1, out[3] = (uint8_t)(c1 >> 8);
    bc_pack(index, 2, out + 4);
}

/*
 * What it decodes to. Index 0 and 1 are the two colours; with c0 > c1 (and always in BC2 and BC3) index 2 and 3
 * are a third and two thirds of the way between; else index 2 is half way and index 3 is transparent black.
 */
static void bc_color_decode(const uint8_t b[8], bool always_four, double out[16][4])
{
    const unsigned c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
    const uint32_t index = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
    double c[4][4] = {
        { (c0 >> 11) / 31.0, ((c0 >> 5) & 63) / 63.0, (c0 & 31) / 31.0, 1 },
        { (c1 >> 11) / 31.0, ((c1 >> 5) & 63) / 63.0, (c1 & 31) / 31.0, 1 },
    };

    for (int ch = 0; ch < 4; ch++) {
        if (always_four || c0 > c1) {
            c[2][ch] = (2 * c[0][ch] + c[1][ch]) / 3;
            c[3][ch] = (c[0][ch] + 2 * c[1][ch]) / 3;
        } else {
            c[2][ch] = (c[0][ch] + c[1][ch]) / 2;
            c[3][ch] = 0;
        }
    }
    for (unsigned i = 0; i < 16; i++)
        memcpy(out[i], c[(index >> (2 * i)) & 3], sizeof(out[i]));
}

/* BC4's block (and the alpha of BC3): two values of 8 bits and 16 indices of 3 bits. */
static void bc_alpha_block(uint8_t out[8], unsigned a0, unsigned a1, const uint8_t index[16])
{
    out[0] = (uint8_t)a0, out[1] = (uint8_t)a1;
    bc_pack(index, 3, out + 2);
}

/* Index 0 and 1 are the two values; with a0 > a1 indices 2 to 7 are six steps between them; else 2 to 5 are four
 * steps between them, 6 is 0 and 7 is 1. */
static void bc_alpha_decode(const uint8_t b[8], double out[16])
{
    const double a0 = b[0], a1 = b[1];
    uint64_t index = 0;

    for (unsigned k = 0; k < 6; k++)
        index |= (uint64_t)b[2 + k] << (8 * k);
    for (unsigned i = 0; i < 16; i++) {
        const unsigned k = (index >> (3 * i)) & 7;
        const double v = k == 0 ? a0 : k == 1 ? a1 : b[0] > b[1] ? ((8 - k) * a0 + (k - 1) * a1) / 7 :
                         k < 6 ? ((6 - k) * a0 + (k - 1) * a1) / 5 : k == 6 ? 0 : 255;

        out[i] = v / 255;
    }
}

static void bits_put(uint8_t *out, unsigned *at, unsigned value, unsigned n)
{
    for (unsigned k = 0; k < n; k++, (*at)++)
        if (value >> k & 1)
            out[*at >> 3] |= (uint8_t)(1u << (*at & 7));
}

/*
 * A BC7 block of mode 6, the plainest: one pair of RGBA endpoints of 7 bits each with one more low bit per
 * endpoint, and 16 indices of 4 bits (the first has 3, its top bit is 0). Bits from the lowest: 0000001 (the
 * mode), R0 R1 G0 G1 B0 B1 A0 A1, P0 P1, the indices. BC7 is defined to the bit: a texel is
 * ((64 - w) * e0 + w * e1 + 32) >> 6 with e = (7 bits << 1) | P and w the weight of its index.
 */
static void bc7_block(uint8_t out[16], const uint8_t end[2][4], const uint8_t low[2], const uint8_t index[16], double decoded[16][4])
{
    static const uint8_t weight[16] = { 0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64 };
    unsigned at = 0;

    memset(out, 0, 16);
    bits_put(out, &at, 1u << 6, 7);
    for (unsigned ch = 0; ch < 4; ch++)
        for (unsigned k = 0; k < 2; k++)
            bits_put(out, &at, end[k][ch], 7);
    bits_put(out, &at, low[0], 1);
    bits_put(out, &at, low[1], 1);
    bits_put(out, &at, index[0], 3);
    for (unsigned i = 1; i < 16; i++)
        bits_put(out, &at, index[i], 4);
    for (unsigned i = 0; i < 16; i++) {
        for (unsigned ch = 0; ch < 4; ch++) {
            const unsigned e0 = (unsigned)end[0][ch] << 1 | low[0], e1 = (unsigned)end[1][ch] << 1 | low[1], w = weight[index[i]];

            decoded[i][ch] = (((64 - w) * e0 + w * e1 + 32) >> 6) / 255.0;
        }
    }
}

struct tex_bc {
    MTLPixelFormat format;
    const char *name;
    uint8_t kind;                       /* 1, 2, 3, 4, 5, 7 */
    bool srgb;
};

static const struct tex_bc g_bc[] = {
    { MTLPixelFormatBC1_RGBA, "BC1_RGBA", 1, false },           { MTLPixelFormatBC1_RGBA_sRGB, "BC1_RGBA_sRGB", 1, true },
    { MTLPixelFormatBC2_RGBA, "BC2_RGBA", 2, false },           { MTLPixelFormatBC2_RGBA_sRGB, "BC2_RGBA_sRGB", 2, true },
    { MTLPixelFormatBC3_RGBA, "BC3_RGBA", 3, false },           { MTLPixelFormatBC3_RGBA_sRGB, "BC3_RGBA_sRGB", 3, true },
    { MTLPixelFormatBC4_RUnorm, "BC4_RUnorm", 4, false },       { MTLPixelFormatBC5_RGUnorm, "BC5_RGUnorm", 5, false },
    { MTLPixelFormatBC7_RGBAUnorm, "BC7_RGBAUnorm", 7, false }, { MTLPixelFormatBC7_RGBAUnorm_sRGB, "BC7_RGBAUnorm_sRGB", 7, true },
};

/*
 * Four blocks (8 x 8 texels) of a BC format, and what each texel decodes to as an RGBA8 value. The blocks use both
 * ways of each kind of block (c0 > c1 and not, a0 > a1 and not, equal ends) and every index.
 */
static void bc_build(unsigned kind, uint8_t blocks[4][16], uint8_t rgba[64][4])
{
    static const uint16_t colors[4][2] = { { 0xf800, 0x001f }, { 0x07e0, 0xffff }, { 0xa534, 0x2965 }, { 0x7bef, 0x7bef } };
    static const uint8_t alphas[4][2] = { { 240, 16 }, { 16, 240 }, { 255, 0 }, { 100, 100 } };
    static const uint8_t ends[4][2][4] = {
        { { 0, 0, 0, 127 }, { 127, 127, 127, 127 } }, { { 100, 20, 60, 5 }, { 30, 90, 127, 120 } },
        { { 127, 0, 64, 127 }, { 0, 127, 32, 0 } }, { { 50, 60, 70, 80 }, { 50, 60, 70, 80 } },
    };
    static const uint8_t lows[4][2] = { { 0, 1 }, { 1, 0 }, { 1, 1 }, { 0, 0 } };

    for (unsigned n = 0; n < 4; n++) {
        uint8_t i2[16], i3[16], i3b[16], i4[16], *b = blocks[n];
        double c[16][4], a[16], a2[16];

        for (unsigned i = 0; i < 16; i++) {
            i2[i] = (i + n) & 3, i3[i] = (i + 3 * n) & 7, i3b[i] = (i * 3 + n) & 7, i4[i] = (i * 5 + n * 3) & 15;
            c[i][0] = c[i][1] = c[i][2] = 0, c[i][3] = 1;
        }
        i4[0] &= 7;
        memset(b, 0, 16);
        switch (kind) {
        case 1:
            bc_color_block(b, colors[n][0], colors[n][1], i2);
            bc_color_decode(b, false, c);
            break;
        case 2:                         /* 16 alphas of 4 bits, then the colour block */
            for (unsigned i = 0; i < 16; i++) {
                const unsigned nibble = (i * 7 + n * 3) & 15;

                b[i / 2] |= (uint8_t)(nibble << (4 * (i & 1)));
                a[i] = nibble / 15.0;
            }
            bc_color_block(b + 8, colors[n][0], colors[n][1], i2);
            bc_color_decode(b + 8, true, c);
            for (unsigned i = 0; i < 16; i++)
                c[i][3] = a[i];
            break;
        case 3:                         /* an alpha block, then the colour block */
            bc_alpha_block(b, alphas[n][0], alphas[n][1], i3);
            bc_alpha_decode(b, a);
            bc_color_block(b + 8, colors[n][0], colors[n][1], i2);
            bc_color_decode(b + 8, true, c);
            for (unsigned i = 0; i < 16; i++)
                c[i][3] = a[i];
            break;
        case 4:                         /* an alpha block that is red */
        case 5:                         /* two: red and green */
            bc_alpha_block(b, alphas[n][0], alphas[n][1], i3);
            bc_alpha_decode(b, a);
            if (kind == 5) {
                bc_alpha_block(b + 8, alphas[(n + 1) & 3][0], alphas[(n + 1) & 3][1], i3b);
                bc_alpha_decode(b + 8, a2);
            }
            for (unsigned i = 0; i < 16; i++)
                c[i][0] = a[i], c[i][1] = kind == 5 ? a2[i] : 0;
            break;
        default:
            bc7_block(b, ends[n], lows[n], i4, c);
            break;
        }
        for (unsigned i = 0; i < 16; i++)
            for (unsigned ch = 0; ch < 4; ch++)
                rgba[((n >> 1) * 4 + (i >> 2)) * 8 + (n & 1) * 4 + (i & 3)][ch] = (uint8_t)lround(c[i][ch] * 255);
    }
}

/*
 * One BC format: four known blocks are uploaded into a managed 8 x 8 texture and read back (exact), and the
 * texture is drawn one texel to a pixel with a nearest sampler: each pixel is what its texel decodes to. An sRGB
 * form is drawn into an RGBA8Unorm_sRGB target, which turns the linear value the sampler gives back into the code
 * the block decodes to (a device whose two conversions undo each other returns the code; both Apple's GPU and the
 * Arc do).
 *
 * BC7 exactly. Of the others, exactly what the format gives exactly: BC1's alpha (0 or 1), BC2's (n / 15), the
 * channels BC4 and BC5 have not. Within 1: the colours of BC1, BC2 and BC3. Within 2: BC4, BC5 and BC3's alpha
 * (the top of the file says why).
 */
static bool texture_format_bc(struct amt *t, struct tex_fmt_ctx *cx, const struct tex_bc *f)
{
    /* by f->kind: the tolerance of red, green, blue, alpha, and what the check says of it */
    static const struct { int tol[4]; const char *why, *note; } how[8] = {
        [1] = { { 1, 1, 1, 0 }, "colours within 1: decoders widen 5:6:5 and round the thirds between a block's two ends differently; "
                                "alpha is 0 or 1, exactly", "colours within 1 of 255, alpha exact" },
        [2] = { { 1, 1, 1, 0 }, "colours within 1: decoders widen 5:6:5 and round the thirds between a block's two ends differently; "
                                "alpha is n / 15, exactly", "colours within 1 of 255, alpha exact" },
        [3] = { { 1, 1, 1, 2 }, "colours within 1: decoders widen 5:6:5 and round the thirds differently; alpha within 2: the sevenths "
                                "and fifths between its two ends may be blended with weights of n/64, as Apple's GPU does",
                "colours within 1 of 255, alpha within 2" },
        [4] = { { 2, 0, 0, 0 }, "red within 2: the sevenths and fifths between a block's two ends may be blended with weights of n/64, as "
                                "Apple's GPU does; green and blue are 0 and alpha 1, exactly", "red within 2 of 255, the rest exact" },
        [5] = { { 2, 2, 0, 0 }, "red and green within 2: the sevenths and fifths between a block's two ends may be blended with weights of "
                                "n/64, as Apple's GPU does; blue is 0 and alpha 1, exactly", "red and green within 2 of 255, the rest exact" },
        [7] = { { 0, 0, 0, 0 }, "BC7 is defined to the bit", "exact" },
    };
    const unsigned block = f->kind == 1 || f->kind == 4 ? 8 : 16;
    const MTLPixelFormat target = f->srgb ? MTLPixelFormatRGBA8Unorm_sRGB : MTLPixelFormatRGBA8Unorm;
    uint8_t blocks[4][16], data[4 * 16], back[4 * 16], rgba[64][4];
    char record[96];

    if (!t->dev.supportsBCTextureCompression) {
        amt_skip("texture.format.%s: the device has no BC texture compression (supportsBCTextureCompression is NO)", f->name);
        return true;
    }
    if (!cx->bc_lib && !cx->bc_tried[0] && !cx->bc_tried[1])
        cx->bc_lib = amt_library(t, tex_source(g_fs_basic), "format tests (BC)");
    if (!cx->bc_tried[f->srgb]) {
        cx->bc_tried[f->srgb] = true;
        cx->bc_draw[f->srgb] = amt_pipeline(t, cx->bc_lib, @"tex_vs", @"fs_uv", target, nil, "format tests (BC)");
    }
    NEED(cx->bc_lib && cx->bc_draw[f->srgb], "%s: the shaders and the pipeline state the BC format tests draw a texture with into an %s "
         "target", f->name, f->srgb ? "RGBA8Unorm_sRGB" : "RGBA8Unorm");
    bc_build(f->kind, blocks, rgba);
    for (unsigned n = 0; n < 4; n++)
        memcpy(data + n * block, blocks[n], block);

    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, f->format, 8, 8, 1, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    NEED(tex && tex.pixelFormat == f->format, "%s: a managed 8 x 8 texture (four blocks of %u bytes)", f->name, block);
    id<MTLSamplerState> smp = tex_nearest(t);
    NEED(smp, "%s: a sampler state (nearest, clamp to edge)", f->name);
    [tex replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:data bytesPerRow:2 * block];
    memset(back, 0xee, sizeof(back));
    [tex getBytes:back bytesPerRow:2 * block fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    tex_same(back, 4 * block, data, 4 * block, 0, NULL, "%s: four blocks written with replaceRegion come back from getBytes", f->name);
    NSData *got = tex_blit_read(t, tex, 2 * block, 2, MTLBlitOptionNone, f->name);
    if (!got)
        return false;
    snprintf(record, sizeof(record), "texture.format.%s.bytes", f->name);
    tex_same(got.bytes, got.length, data, 4 * block, 0, record, "%s: and from the card's copy, by a blit into a buffer", f->name);

    struct tex_draw d = { .pso = cx->bc_draw[f->srgb], .format = target, .w = 8, .h = 8, .tex = { tex }, .smp = { smp } };

    got = tex_draw(t, &d, f->name);
    if (!got)
        return false;
    snprintf(record, sizeof(record), "texture.format.%s.sampled", f->name);
    if (f->kind == 7)
        tex_same(got.bytes, got.length, rgba, sizeof(rgba), 0, record, "%s: drawn one texel to a pixel%s, each pixel is what its texel "
                 "decodes to (%s)", f->name, f->srgb ? " into an sRGB target" : "", how[f->kind].why);
    else
        tex_same_rgba(got.bytes, got.length, rgba, 64, how[f->kind].tol, record, "%s: drawn one texel to a pixel%s, each pixel is what "
                      "its texel decodes to (%s)", f->name, f->srgb ? " into an sRGB target" : "", how[f->kind].why);
    amt_note("%s: four blocks uploaded and read back (getBytes, blit); sampled%s, %s", f->name,
             f->srgb ? " into an sRGB target" : "", how[f->kind].note);
    return true;
}

/* --- linear filtering of 32-bit float formats ------------------------------------------------------------------ */

/*
 * R32Float, RG32Float and RGBA32Float through a linear sampler, where the device says it filters them. A 2 x 2
 * texture drawn on 4 x 4 pixels: the pixels are a quarter of a texel from the centres, so each is 3/4 of a texel
 * and 1/4 of its neighbour on each axis (the outer ones meet the edge, clamped). Within 1/256 of the largest
 * difference between two texels of a channel: what the weights of a linear filter are good to.
 */
static bool texture_filter_float32(struct amt *t)
{
    static const struct { MTLPixelFormat format; const char *name; unsigned channels; } formats[] = {
        { MTLPixelFormatR32Float, "R32Float", 1 }, { MTLPixelFormatRG32Float, "RG32Float", 2 }, { MTLPixelFormatRGBA32Float, "RGBA32Float", 4 },
    };
    /* texel (x, y) of channel c: [c][y * 2 + x]; the largest difference in a channel is 2 */
    static const float texel[4][4] = { { 0.25f, 0.75f, 1.5f, -0.5f }, { 1.0f, -1.0f, 0.0f, 0.5f }, { 2.0f, 0.0f, 1.0f, 1.25f },
                                       { 0.5f, 0.5f, 0.0f, 1.0f } };
    static const float par[8] = { 0.25f, 0.25f, 0, 0 };
    const float tol = 2.0f / 256;
    char record[96];

    if (!t->dev.supports32BitFloatFiltering) {
        amt_skip("texture.filter_float32: the device does not filter 32-bit float formats (supports32BitFloatFiltering is NO)");
        return true;
    }
    id<MTLLibrary> lib = amt_library(t, tex_source(TEX_FS_AFFINE), "filter_float32");
    if (!lib)
        return false;
    id<MTLSamplerState> smp = tex_sampler(t, MTLSamplerMinMagFilterLinear, MTLSamplerMipFilterNotMipmapped, MTLSamplerAddressModeClampToEdge);
    NEED(smp, "filter_float32: a sampler state (linear, clamp to edge)");
    id<MTLRenderPipelineState> pso = amt_pipeline(t, lib, @"tex_vs", @"fs_affine", MTLPixelFormatRGBA32Float, nil, "filter_float32");

    for (unsigned i = 0; i < COUNT(formats); i++) {
        const unsigned channels = formats[i].channels;
        float data[4 * 4], want[16 * 4];
        id<MTLTexture> tex = tex_new(t, MTLTextureType2D, formats[i].format, 2, 2, 1, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
        NEED(tex, "filter_float32: a managed 2 x 2 %s texture", formats[i].name);

        for (unsigned k = 0; k < 4; k++)
            for (unsigned c = 0; c < channels; c++)
                data[k * channels + c] = texel[c][k];
        [tex replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:data bytesPerRow:2 * channels * 4];
        for (unsigned y = 0; y < 4; y++) {
            for (unsigned x = 0; x < 4; x++) {
                /* the coordinate in texels, less a half: -0.25, 0.25, 0.75, 1.25; the two texels either side, clamped */
                const double cx = (x + 0.5) / 2 - 0.5, cy = (y + 0.5) / 2 - 0.5, fx = cx - floor(cx), fy = cy - floor(cy);
                const int x0 = MAX((int)floor(cx), 0), x1 = MIN((int)floor(cx) + 1, 1);
                const int y0 = MAX((int)floor(cy), 0), y1 = MIN((int)floor(cy) + 1, 1);

                for (unsigned c = 0; c < 4; c++)
                    want[4 * (y * 4 + x) + c] = c >= channels ? (c == 3 ? 1.0f : 0.0f) :
                        (float)((1 - fy) * ((1 - fx) * texel[c][y0 * 2 + x0] + fx * texel[c][y0 * 2 + x1]) +
                                fy * ((1 - fx) * texel[c][y1 * 2 + x0] + fx * texel[c][y1 * 2 + x1]));
            }
        }
        struct tex_draw d = { .pso = pso, .format = MTLPixelFormatRGBA32Float, .w = 4, .h = 4, .tex = { tex }, .smp = { smp },
                              .par = par, .par_len = sizeof(par) };
        NSData *got = tex_draw(t, &d, "filter_float32");

        if (!got)
            return false;
        snprintf(record, sizeof(record), "texture.filter_float32.%s", formats[i].name);
        tex_same_f(got.bytes, got.length, want, 16 * 4, tol, record, "filter_float32: %s through a linear sampler, a quarter of a texel "
                   "from the centres, is 3/4 and 1/4 of two texels on each axis (1/256 of the largest difference between texels, 2)",
                   formats[i].name);
    }
    return true;
}

/* --- texture views --------------------------------------------------------------------------------------------- */

/* An sRGB view of a unorm texture: the same bytes, read through the sRGB curve; the texture itself reads as before. */
static bool texture_view_srgb(struct amt *t)
{
    uint8_t texels[16 * 4];
    float linear[16 * 4], plain[16 * 4];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fmt_fs[KIND_FLOAT]), "view_srgb");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 4, 4, 1, 1, 1,
                                 MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView, MTLStorageModeManaged);
    NEED(tex, "view_srgb: a managed 4 x 4 RGBA8Unorm texture that may be viewed in another format");
    tex_fill(tex, 11);
    tex_pattern(texels, 11, 0, 0, 4, 4, 1);
    id<MTLTexture> view = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB];
    NEED(view, "view_srgb: newTextureViewWithPixelFormat: RGBA8Unorm_sRGB");
    CHECK(view.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB && view.width == 4 && view.height == 4 && view.textureType == MTLTextureType2D &&
          view.parentTexture == tex && tex.pixelFormat == MTLPixelFormatRGBA8Unorm,
          "view_srgb: the view is RGBA8Unorm_sRGB, 4 x 4, and its parent is the texture, which is still RGBA8Unorm");
    id<MTLSamplerState> smp = tex_nearest(t);
    NEED(smp, "view_srgb: a sampler state (nearest, clamp to edge)");
    for (unsigned i = 0; i < 64; i++) {
        plain[i] = (float)(texels[i] / 255.0);
        linear[i] = (i & 3) == 3 ? plain[i] : (float)srgb_to_linear(texels[i] / 255.0);
    }

    struct tex_draw d = { .pso = amt_pipeline(t, lib, @"tex_vs", @"fs_sample", MTLPixelFormatRGBA32Float, nil, "view_srgb"),
                          .format = MTLPixelFormatRGBA32Float, .w = 4, .h = 4, .tex = { view }, .smp = { smp } };
    NSData *got = tex_draw(t, &d, "view_srgb");

    if (!got)
        return false;
    tex_same_srgb(got.bytes, got.length, linear, "texture.view_srgb.view", "view_srgb: sampled through the view, the bytes are sRGB codes");
    d.tex[0] = tex;
    got = tex_draw(t, &d, "view_srgb");
    if (got)
        tex_same_f(got.bytes, got.length, plain, 64, TOL_NORM, "texture.view_srgb.texture", "view_srgb: sampled itself, the texture is "
                   "still byte / 255");
    return true;
}

/* A view of some of a texture's levels: the view's level 0 is the first of them. */
static bool texture_view_level(struct amt *t)
{
    static const double one[4] = { 2, 2, 2, 2 }, three[3] = { 1, 2, 3 };
    struct mip_kit k = { .tex = nil };

    if (!mip_kit(t, &k, MIP_IMPLICIT | MIP_LEVEL, "view_level"))
        return false;
    id<MTLSamplerState> smp = mip_sampler(t, MTLSamplerMipFilterNearest, 0, FLT_MAX);
    NEED(smp, "view_level: a sampler state with a nearest mip filter");
    id<MTLTexture> view = [k.tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                        levels:NSMakeRange(2, 1) slices:NSMakeRange(0, 1)];
    NEED(view, "view_level: newTextureViewWithPixelFormat:textureType:levels:slices: of level 2 alone");
    CHECK(view.width == MIP_SIZE >> 2 && view.height == MIP_SIZE >> 2 && view.mipmapLevelCount == 1 && view.parentTexture == k.tex &&
          view.parentRelativeLevel == 2 && view.pixelFormat == MTLPixelFormatRGBA8Unorm,
          "view_level: the view is %d x %d with one level, level 2 of its parent", MIP_SIZE >> 2, MIP_SIZE >> 2);
    mip_draw(t, k.implicit, view, smp, 1, 1, 0, 0, 4, 4, one, 0, "texture.view_level.one",
             "view_level: a view of level 2 alone, sampled, reads the colour uploaded into level 2");

    view = [k.tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(1, 3)
                                         slices:NSMakeRange(0, 1)];
    NEED(view, "view_level: newTextureViewWithPixelFormat:textureType:levels:slices: of levels 1 to 3");
    CHECK(view.width == MIP_SIZE >> 1 && view.mipmapLevelCount == 3 && view.parentRelativeLevel == 1,
          "view_level: the view is %d wide with three levels, from level 1 of its parent", MIP_SIZE >> 1);
    mip_draw(t, k.level, view, smp, 1, 1, 1, 0, 3, 1, three, 0, "texture.view_level.three",
             "view_level: a view of levels 1 to 3, sampled with level(0), (1), (2), reads the colours of levels 1, 2, 3");
    return true;
}

static const char g_fs_view_slice[] =
    "fragment float4 fs_uv(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
    "{\n"
    "    return tex.sample(smp, in.uv);\n"
    "}\n"
    "fragment float4 fs_array(VOut in [[stage_in]], texture2d_array<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
    "{\n"
    "    uint slice = uint(in.pos.y) / 4;\n"
    "    float2 uv = float2(in.pos.x, in.pos.y - float(slice * 4)) * 0.25;\n"
    "    return tex.sample(smp, uv, slice);\n"
    "}\n";

/* Views of the slices of an array: one slice as a 2D texture, three of them as a shorter array. */
static bool texture_view_slice(struct amt *t)
{
    enum { N = 4, SLICES = 5 };
    uint8_t want[N * N * 3 * 4];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_fs_view_slice), "view_slice");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, N, N, 1, SLICES, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex, "view_slice: a managed %d x %d RGBA8Unorm array of %d slices", N, N, SLICES);
    id<MTLSamplerState> smp = tex_nearest(t);
    NEED(smp, "view_slice: a sampler state (nearest, clamp to edge)");
    tex_fill(tex, 12);

    id<MTLTexture> view = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D
                                                      levels:NSMakeRange(0, 1) slices:NSMakeRange(3, 1)];
    NEED(view, "view_slice: newTextureViewWithPixelFormat:textureType:levels:slices: of slice 3 as a 2D texture");
    CHECK(view.textureType == MTLTextureType2D && view.arrayLength == 1 && view.width == N && view.parentTexture == tex &&
          view.parentRelativeSlice == 3, "view_slice: the view is a 2D texture, slice 3 of its parent");
    struct tex_draw d = { .pso = amt_pipeline(t, lib, @"tex_vs", @"fs_uv", MTLPixelFormatRGBA8Unorm, nil, "view_slice"),
                          .format = MTLPixelFormatRGBA8Unorm, .w = N, .h = N, .tex = { view }, .smp = { smp } };
    NSData *got = tex_draw(t, &d, "view_slice");

    if (!got)
        return false;
    tex_pattern(want, 12, 0, 3, N, N, 1);
    tex_same(got.bytes, got.length, want, N * N * 4, 0, "texture.view_slice.one",
             "view_slice: a 2D view of slice 3, sampled as texture2d, is the texels uploaded into slice 3");

    view = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2DArray levels:NSMakeRange(0, 1)
                                       slices:NSMakeRange(1, 3)];
    NEED(view, "view_slice: newTextureViewWithPixelFormat:textureType:levels:slices: of slices 1 to 3 as an array");
    CHECK(view.textureType == MTLTextureType2DArray && view.arrayLength == 3 && view.parentRelativeSlice == 1,
          "view_slice: the view is an array of three slices, from slice 1 of its parent");
    d.pso = amt_pipeline(t, lib, @"tex_vs", @"fs_array", MTLPixelFormatRGBA8Unorm, nil, "view_slice");
    d.h = N * 3;
    d.tex[0] = view;
    got = tex_draw(t, &d, "view_slice");
    if (!got)
        return false;
    for (unsigned s = 0; s < 3; s++)
        tex_pattern(want + s * N * N * 4, 12, 0, 1 + s, N, N, 1);
    tex_same(got.bytes, got.length, want, sizeof(want), 0, "texture.view_slice.three",
             "view_slice: an array view of slices 1 to 3: its slices 0, 1, 2 are the texels uploaded into slices 1, 2, 3");
    return true;
}

/* --- a texture in a vertex shader ------------------------------------------------------------------------------ */

static const char g_vs_texture[] =
    "struct CellOut {\n"
    "    float4 pos [[position]];\n"
    "    float4 color [[flat]];\n"
    "};\n"
    "static CellOut cell_corner(uint vid, float4 color)\n"
    "{\n"
    "    uint cell = vid / 6, c = vid % 6;\n"
    "    float2 corner = float2(float(c == 1 || c == 4 || c == 5), float(c == 2 || c == 3 || c == 5));\n"
    "    float2 p = (float2(float(cell % 4), float(cell / 4)) + corner) * 0.25;\n"
    "    CellOut out;\n"
    "    out.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);\n"
    "    out.color = color;\n"
    "    return out;\n"
    "}\n"
    "vertex CellOut vs_read(uint vid [[vertex_id]], texture2d<float> tex [[texture(0)]])\n"
    "{\n"
    "    uint cell = vid / 6;\n"
    "    return cell_corner(vid, tex.read(uint2(cell % 4, cell / 4)));\n"
    "}\n"
    "vertex CellOut vs_sample(uint vid [[vertex_id]], texture2d<float> tex [[texture(0)]], sampler smp [[sampler(0)]])\n"
    "{\n"
    "    uint cell = vid / 6;\n"
    "    float2 uv = (float2(float(cell % 4), float(cell / 4)) + 0.5) * 0.25;\n"
    "    return cell_corner(vid, tex.sample(smp, uv, level(0.0)));\n"
    "}\n"
    "fragment float4 fs_color(CellOut in [[stage_in]])\n"
    "{\n"
    "    return in.color;\n"
    "}\n";

/*
 * A texture as an argument of a vertex shader. 16 squares of two triangles tile an 8 x 8 target, 2 x 2 pixels each;
 * the vertex shader takes the colour of square n from texel n of a 4 x 4 texture (with read(), and with sample()
 * and a sampler), and the fragment shader only passes it on.
 */
static bool texture_vertex_stage(struct amt *t)
{
    enum { N = 4, PX = 8 };
    uint8_t texels[N * N * 4], want[PX * PX * 4];
    id<MTLLibrary> lib = amt_library(t, tex_source(g_vs_texture), "vertex_stage");

    if (!lib)
        return false;
    id<MTLTexture> tex = tex_new(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex, "vertex_stage: a managed %d x %d RGBA8Unorm texture", N, N);
    id<MTLSamplerState> smp = tex_nearest(t);
    NEED(smp, "vertex_stage: a sampler state (nearest, clamp to edge)");
    tex_fill(tex, 13);
    tex_pattern(texels, 13, 0, 0, N, N, 1);
    for (unsigned y = 0; y < PX; y++)
        for (unsigned x = 0; x < PX; x++)
            memcpy(want + 4 * (y * PX + x), texels + 4 * ((y / 2) * N + x / 2), 4);

    struct tex_draw d = { .pso = amt_pipeline(t, lib, @"vs_read", @"fs_color", MTLPixelFormatRGBA8Unorm, nil, "vertex_stage"),
                          .format = MTLPixelFormatRGBA8Unorm, .w = PX, .h = PX, .vtex = tex, .vertices = N * N * 6 };
    NSData *got = tex_draw(t, &d, "vertex_stage");

    if (got)
        tex_same(got.bytes, got.length, want, sizeof(want), 0, "texture.vertex_stage.read",
                 "vertex_stage: 16 squares, each the colour its vertex shader read() from a texel of the texture");
    d.pso = amt_pipeline(t, lib, @"vs_sample", @"fs_color", MTLPixelFormatRGBA8Unorm, nil, "vertex_stage");
    d.vsmp = smp;
    got = tex_draw(t, &d, "vertex_stage");
    if (got)
        tex_same(got.bytes, got.length, want, sizeof(want), 0, "texture.vertex_stage.sample",
                 "vertex_stage: and with sample(sampler, uv, level(0)) in the vertex shader");
    return true;
}

/* --- the part -------------------------------------------------------------------------------------------------- */

#define RUN(name, call) \
    do { \
        if (amt_want("texture." name)) { \
            @autoreleasepool { \
                call; \
            } \
        } \
    } while (0)

bool amt_part_texture(struct amt *t)
{
    struct tex_fmt_ctx cx = { .nearest = nil };
    char name[96];

    RUN("sample_2d", texture_sample_2d(t));
    RUN("sample_2d_array", texture_sample_2d_array(t));
    RUN("sample_cube", texture_sample_cube(t));
    RUN("sample_3d", texture_sample_3d(t));
    RUN("read_2d", texture_read_2d(t));
    RUN("read_2d_array", texture_read_layers(t, MTLTextureType2DArray, "read_2d_array", g_fs_read_array, 5, 14));
    RUN("read_cube", texture_read_layers(t, MTLTextureTypeCube, "read_cube", g_fs_read_cube, 6, 15));
    RUN("read_3d", texture_read_layers(t, MTLTextureType3D, "read_3d", g_fs_read_3d, 3, 16));
    RUN("query", texture_query(t));

    RUN("sampler_filter", texture_sampler_filter(t));
    RUN("sampler_mip_filter", texture_sampler_mip_filter(t));
    RUN("sampler_address", texture_sampler_address(t, false));
    RUN("sampler_address_linear", texture_sampler_address(t, true));
    RUN("sampler_address_3d", texture_sampler_address_3d(t));
    RUN("sampler_lod_clamp", texture_sampler_lod_clamp(t));
    RUN("sampler_anisotropy", texture_sampler_anisotropy(t));
    RUN("sampler_anisotropy_filters", texture_sampler_anisotropy_filters(t));
    RUN("cube_rim", texture_cube_rim(t));
    RUN("sampler_compare", texture_sampler_compare(t));
    RUN("sampler_constexpr", texture_sampler_constexpr(t));
    RUN("sampler_unnormalized", texture_sampler_unnormalized(t));

    RUN("mip_level", texture_mip_level(t));
    RUN("mip_bias", texture_mip_bias(t));
    RUN("mip_minify", texture_mip_minify(t));
    RUN("mip_gradient", texture_mip_gradient(t));
    RUN("mip_min_lod", texture_mip_min_lod(t));
    RUN("mip_linear", texture_mip_linear(t));
    RUN("mip_generate", texture_mip_generate(t));
    RUN("mip_generate_npot", texture_mip_generate_npot(t));

    for (unsigned i = 0; i < COUNT(g_fmt); i++) {
        snprintf(name, sizeof(name), "texture.format.%s", g_fmt[i].name);
        if (amt_want(name)) {
            @autoreleasepool {
                texture_format(t, &cx, &g_fmt[i]);
            }
        }
    }
    for (unsigned i = 0; i < COUNT(g_ds); i++) {
        snprintf(name, sizeof(name), "texture.format.%s", g_ds[i].name);
        if (!amt_want(name))
            continue;
        /* (a texture in a format the device has not must never be asked for) */
        if (g_ds[i].format == MTLPixelFormatDepth24Unorm_Stencil8 && !t->dev.isDepth24Stencil8PixelFormatSupported) {
            amt_skip("%s: the device has no Depth24Unorm_Stencil8 (depth24Stencil8PixelFormatSupported is NO)", name);
            continue;
        }
        @autoreleasepool {
            texture_format_ds(t, &cx, &g_ds[i]);
        }
    }
    for (unsigned i = 0; i < COUNT(g_bc); i++) {
        snprintf(name, sizeof(name), "texture.format.%s", g_bc[i].name);
        if (amt_want(name)) {
            @autoreleasepool {
                texture_format_bc(t, &cx, &g_bc[i]);
            }
        }
    }
    RUN("filter_float32", texture_filter_float32(t));

    RUN("view_srgb", texture_view_srgb(t));
    RUN("view_level", texture_view_level(t));
    RUN("view_slice", texture_view_slice(t));

    RUN("vertex_stage", texture_vertex_stage(t));
    return true;
}
