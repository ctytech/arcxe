/* SPDX-License-Identifier: MIT */
/*
 * Part "compute" of tools/arcxe-metal (amt.h has the rules): compute pipeline states, the three ways to dispatch,
 * buffers and textures as a kernel's arguments, the order of the work of one command buffer, atomics, threadgroup
 * memory, and arithmetic.
 *
 * Every expected value is worked out here on the CPU. Integers, unorm8 and floats whose result is exactly
 * representable are compared exactly; a filtered texture and the math functions are compared with a tolerance that
 * the check states, and the comment at the check says where the tolerance comes from.
 *
 * What is made legal by asking the device, and skipped (said, not counted) where the device says no:
 *   - a threadgroup's size against the pipeline state's maxTotalThreadsPerThreadgroup and the device's
 *     maxThreadsPerThreadgroup (group_fits, group2d)
 *   - dispatchThreads (threadgroups that are not all whole) against the GPU families that have it (has_nonuniform,
 *     through amt_announced: --unannounced tries it on a device that claims no family)
 *   - read-write textures against readWriteTextureSupport (compute.tex_rw)
 *
 * Buffer offsets are multiples of 256 bytes, so that no device's rule for their alignment comes into it. No kernel
 * has a loop without a small constant bound.
 */
#import "amt.h"

#include <stdarg.h>
#include <stddef.h>

#define KSRC(body)  @"#include <metal_stdlib>\nusing namespace metal;\n" body

/* A step of the plumbing (a command buffer, an encoder): said only if it fails, and the test ends there. */
#define MUST(cond, ...)     do { if (!(cond)) { amt_check(0, __VA_ARGS__); return false; } } while (0)

/* --- what the tests share -------------------------------------------------------------------------------------- */

/* 32 bits that are the same on every run and every machine. */
static uint32_t rnd(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    const uint32_t hi = *s >> 16;

    *s = *s * 1664525u + 1013904223u;
    return hi << 16 | *s >> 16;
}

static NSUInteger ceil_div(NSUInteger a, NSUInteger b)
{
    return (a + b - 1) / b;
}

/* A buffer the CPU sees, of zeroes. */
static id<MTLBuffer> new_buf(struct amt *t, size_t bytes)
{
    id<MTLBuffer> b = [t->dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];

    if (!b || !b.contents)
        return nil;
    memset(b.contents, 0, bytes);
    return b;
}

/* d is the depth of a 3D texture and the number of slices of an array. */
static id<MTLTexture> new_tex(struct amt *t, MTLTextureType type, MTLPixelFormat format, NSUInteger w, NSUInteger h, NSUInteger d,
                              NSUInteger levels, MTLTextureUsage usage, MTLStorageMode mode)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];

    td.textureType = type;
    td.pixelFormat = format;
    td.width = w;
    td.height = h;
    td.depth = type == MTLTextureType3D ? d : 1;
    td.arrayLength = type == MTLTextureType2DArray ? d : 1;
    td.mipmapLevelCount = levels;
    td.usage = usage;
    td.storageMode = mode;
    return [t->dev newTextureWithDescriptor:td];
}

/* Whether a threadgroup of this size is one the pipeline state and the device take. */
static bool group_fits(struct amt *t, id<MTLComputePipelineState> p, MTLSize per)
{
    const MTLSize m = t->dev.maxThreadsPerThreadgroup;

    return per.width <= m.width && per.height <= m.height && per.depth <= m.depth &&
           per.width * per.height * per.depth <= p.maxTotalThreadsPerThreadgroup;
}

/* w x h (powers of two), the larger side halved until it fits: the threadgroup of the tests whose point it is not. */
static MTLSize group2d(struct amt *t, id<MTLComputePipelineState> p, NSUInteger w, NSUInteger h)
{
    MTLSize per = MTLSizeMake(w, h, 1);

    while (!group_fits(t, p, per) && (per.width > 1 || per.height > 1)) {
        if (per.width >= per.height)
            per.width /= 2;
        else
            per.height /= 2;
    }
    return per;
}

/*
 * One command buffer with one compute pass and one dispatch: the buffers at the indices 0, 1, ... (no offset), the
 * textures likewise, and `bytes` (if any) by setBytes at the index after the last buffer.
 */
static bool run1(struct amt *t, id<MTLComputePipelineState> p, NSArray<id<MTLBuffer>> *bufs, NSArray<id<MTLTexture>> *texs,
                 const void *bytes, size_t len, MTLSize groups, MTLSize per, const char *what)
{
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MUST(cb, "%s: a command buffer", what);
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    MUST(enc, "%s: a compute encoder", what);

    [enc setComputePipelineState:p];
    for (NSUInteger i = 0; i < bufs.count; i++)
        [enc setBuffer:bufs[i] offset:0 atIndex:i];
    for (NSUInteger i = 0; i < texs.count; i++)
        [enc setTexture:texs[i] atIndex:i];
    if (bytes)
        [enc setBytes:bytes length:len atIndex:bufs.count];
    [enc dispatchThreadgroups:groups threadsPerThreadgroup:per];
    [enc endEncoding];
    return amt_commit_wait(cb, what);
}

/* A managed texture's copy for the CPU brought up to date with what the GPU wrote (getBytes reads that copy). */
static bool sync_texture(struct amt *t, id<MTLTexture> tex, const char *what)
{
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MUST(cb, "%s: a command buffer", what);
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    MUST(blit, "%s: a blit encoder", what);

    [blit synchronizeResource:tex];
    [blit endEncoding];
    return amt_commit_wait(cb, what);
}

static bool same_u32(const void *got, const void *want, size_t n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static bool same_u8(const void *got, const void *want, size_t n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static bool near_f32(const float *got, const float *want, size_t n, float tol, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));

/* One check: n 32-bit words are the expected ones. */
static bool same_u32(const void *got, const void *want, size_t n, const char *fmt, ...)
{
    const uint32_t *g = got, *w = want;
    size_t bad = 0, first = 0;
    char what[320];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(what, sizeof(what), fmt, ap);
    va_end(ap);
    for (size_t i = 0; i < n; i++)
        if (g[i] != w[i] && !bad++)
            first = i;
    if (bad)
        amt_check(0, "%s (%zu of %zu words wrong; word %zu reads %#x, should be %#x)", what, bad, n, first, g[first], w[first]);
    else
        amt_check(1, "%s", what);
    return !bad;
}

/* One check: n bytes are the expected ones. */
static bool same_u8(const void *got, const void *want, size_t n, const char *fmt, ...)
{
    const uint8_t *g = got, *w = want;
    size_t bad = 0, first = 0;
    char what[320];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(what, sizeof(what), fmt, ap);
    va_end(ap);
    for (size_t i = 0; i < n; i++)
        if (g[i] != w[i] && !bad++)
            first = i;
    if (bad)
        amt_check(0, "%s (%zu of %zu bytes wrong; byte %zu reads %u, should be %u)", what, bad, n, first, g[first], w[first]);
    else
        amt_check(1, "%s", what);
    return !bad;
}

/* One check: n floats are the expected ones within tol (0: equal, and -0 is 0); the text gets the tolerance. */
static bool near_f32(const float *got, const float *want, size_t n, float tol, const char *fmt, ...)
{
    float worst = 0;
    char what[320];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(what, sizeof(what), fmt, ap);
    va_end(ap);
    const size_t bad = amt_diff_f32(got, want, n, tol, &worst);
    if (tol > 0)
        amt_check(!bad, "%s, within %g (%zu of %zu further off; the worst by %g)", what, tol, bad, n, worst);
    else
        amt_check(!bad, "%s, exactly (%zu of %zu differ; the worst by %g)", what, bad, n, worst);
    return !bad;
}

/* A float as the 16 bits of a half, rounded to the nearest (ties to even). */
static uint16_t f2h(float f)
{
    uint32_t x;

    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000;
    const int e = (int)((x >> 23) & 0xff) - 127;
    uint32_t m = x & 0x7fffff;

    if (e == 128)
        return (uint16_t)(sign | 0x7c00 | (m ? 0x200 : 0));
    if (e > 15)
        return (uint16_t)(sign | 0x7c00);
    if (e >= -14) {
        uint32_t h = (uint32_t)(e + 15) << 10 | m >> 13;
        const uint32_t rest = m & 0x1fff;

        if (rest > 0x1000 || (rest == 0x1000 && (h & 1)))
            h++;
        return (uint16_t)(sign | h);
    }
    if (e >= -25) {
        const int shift = -e - 1;               /* 14 for the largest subnormals */
        m |= 0x800000;
        uint32_t h = m >> shift;
        const uint32_t rest = m & ((1u << shift) - 1), half = 1u << (shift - 1);

        if (rest > half || (rest == half && (h & 1)))
            h++;
        return (uint16_t)(sign | h);
    }
    return (uint16_t)sign;
}

static float h2f(uint16_t h)
{
    const uint32_t sign = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 0x1f, m = h & 0x3ff;
    uint32_t x;
    float f;

    if (e == 0) {
        f = ldexpf((float)m, -24);
        return sign ? -f : f;
    }
    x = e == 31 ? sign | 0x7f800000 | m << 13 : sign | (e + 112) << 23 | m << 13;
    memcpy(&f, &x, 4);
    return f;
}

/* --- pixel formats, as the texture tests fill, read and expect them -------------------------------------------- */

enum kind { K_UN8, K_F16, K_F32, K_U8, K_U16, K_U32, K_S8, K_S16, K_S32 };
enum { CLASS_FLOAT, CLASS_UINT, CLASS_INT };            /* texture2d<float>, <uint>, <int> */

struct fmt {
    MTLPixelFormat format;
    const char *name;
    enum kind kind;
    int channels;
    int tier;               /* the MTLReadWriteTextureTier from which Metal has it as a read-write texture */
};

static const struct fmt g_fmt[] = {
    { MTLPixelFormatR32Float,    "R32Float",    K_F32, 1, 1 },
    { MTLPixelFormatR32Uint,     "R32Uint",     K_U32, 1, 1 },
    { MTLPixelFormatR32Sint,     "R32Sint",     K_S32, 1, 1 },
    { MTLPixelFormatRGBA32Float, "RGBA32Float", K_F32, 4, 2 },
    { MTLPixelFormatRGBA32Uint,  "RGBA32Uint",  K_U32, 4, 2 },
    { MTLPixelFormatRGBA32Sint,  "RGBA32Sint",  K_S32, 4, 2 },
    { MTLPixelFormatRGBA16Float, "RGBA16Float", K_F16, 4, 2 },
    { MTLPixelFormatRGBA16Uint,  "RGBA16Uint",  K_U16, 4, 2 },
    { MTLPixelFormatRGBA16Sint,  "RGBA16Sint",  K_S16, 4, 2 },
    { MTLPixelFormatRGBA8Unorm,  "RGBA8Unorm",  K_UN8, 4, 2 },
    { MTLPixelFormatRGBA8Uint,   "RGBA8Uint",   K_U8,  4, 2 },
    { MTLPixelFormatRGBA8Sint,   "RGBA8Sint",   K_S8,  4, 2 },
    { MTLPixelFormatR16Float,    "R16Float",    K_F16, 1, 2 },
    { MTLPixelFormatR16Uint,     "R16Uint",     K_U16, 1, 2 },
    { MTLPixelFormatR16Sint,     "R16Sint",     K_S16, 1, 2 },
    { MTLPixelFormatR8Unorm,     "R8Unorm",     K_UN8, 1, 2 },
    { MTLPixelFormatR8Uint,      "R8Uint",      K_U8,  1, 2 },
    { MTLPixelFormatR8Sint,      "R8Sint",      K_S8,  1, 2 },
};
#define N_FMT   (sizeof(g_fmt) / sizeof(g_fmt[0]))

static const struct fmt *fmt_of(MTLPixelFormat format)
{
    for (size_t i = 0; i < N_FMT; i++)
        if (g_fmt[i].format == format)
            return &g_fmt[i];
    return &g_fmt[0];       /* (every format the tests name is in the table) */
}

static int kind_bytes(enum kind k)
{
    return k == K_UN8 || k == K_U8 || k == K_S8 ? 1 : k == K_F16 || k == K_U16 || k == K_S16 ? 2 : 4;
}

static int kind_class(enum kind k)
{
    return k <= K_F32 ? CLASS_FLOAT : k <= K_U32 ? CLASS_UINT : CLASS_INT;
}

static size_t fmt_bpp(const struct fmt *f)
{
    return (size_t)kind_bytes(f->kind) * (size_t)f->channels;
}

/*
 * The picture every texture test uses: channel c of pixel x,y is the number k = (29 x + 53 y + 71 c + seed) mod 256,
 * and a format holds k as
 *   unorm8          k / 255
 *   float, half     k / 8 - 4       (exact in a half)
 *   uint 8, 16, 32  k * mul + add   (1, 0;  251, 1000;  0x01010101, 0x12345 modulo 2^32)
 *   sint 8, 16, 32  (k - 128) * mul (1;  255;  16777000)
 * The kernels that write a texture compute the same from the thread's position.
 */
static unsigned pat(unsigned x, unsigned y, unsigned c, unsigned seed)
{
    return (x * 29 + y * 53 + c * 71 + seed) & 0xff;
}

static uint32_t kind_mul(enum kind k)
{
    return k == K_U16 ? 251 : k == K_U32 ? 0x01010101u : 1;
}

static uint32_t kind_add(enum kind k)
{
    return k == K_U16 ? 1000 : k == K_U32 ? 0x12345 : 0;
}

static int32_t kind_imul(enum kind k)
{
    return k == K_S16 ? 255 : k == K_S32 ? 16777000 : 1;
}

static void put_channel(enum kind kind, uint8_t *p, unsigned k)
{
    switch (kind) {
    case K_UN8:
    case K_U8:
        *p = (uint8_t)k;
        break;
    case K_S8:
        *p = (uint8_t)(int8_t)((int)k - 128);
        break;
    case K_F16: {
        const uint16_t v = f2h((float)k * 0.125f - 4.0f);
        memcpy(p, &v, 2);
        break;
    }
    case K_U16: {
        const uint16_t v = (uint16_t)(k * kind_mul(kind) + kind_add(kind));
        memcpy(p, &v, 2);
        break;
    }
    case K_S16: {
        const int16_t v = (int16_t)(((int)k - 128) * kind_imul(kind));
        memcpy(p, &v, 2);
        break;
    }
    case K_F32: {
        const float v = (float)k * 0.125f - 4.0f;
        memcpy(p, &v, 4);
        break;
    }
    case K_U32: {
        const uint32_t v = k * kind_mul(kind) + kind_add(kind);
        memcpy(p, &v, 4);
        break;
    }
    case K_S32: {
        const int32_t v = ((int)k - 128) * kind_imul(kind);
        memcpy(p, &v, 4);
        break;
    }
    }
}

/* The bytes of a w x h texture of the format that holds the picture. */
static void fmt_fill(const struct fmt *f, unsigned w, unsigned h, unsigned seed, uint8_t *raw)
{
    const int cb = kind_bytes(f->kind);

    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++)
            for (int c = 0; c < f->channels; c++)
                put_channel(f->kind, raw + ((size_t)(y * w + x) * (size_t)f->channels + (size_t)c) * (size_t)cb, pat(x, y, (unsigned)c, seed));
}

/*
 * What read() returns for each pixel of those bytes: four floats, or four 32-bit integers; 0, 0 and 1 for the
 * channels the format has not.
 */
static void fmt_decode(const struct fmt *f, const uint8_t *raw, size_t pixels, uint32_t *out)
{
    const int cb = kind_bytes(f->kind), cls = kind_class(f->kind);

    for (size_t i = 0; i < pixels; i++) {
        for (int c = 0; c < 4; c++) {
            const uint8_t *p = raw + (i * (size_t)f->channels + (size_t)c) * (size_t)cb;
            float fv = c == 3 ? 1.0f : 0.0f;
            uint32_t iv = c == 3;
            uint16_t v16 = 0;

            if (c < f->channels) {
                if (cb == 2)
                    memcpy(&v16, p, 2);
                switch (f->kind) {
                case K_UN8: fv = (float)*p / 255.0f; break;
                case K_F16: fv = h2f(v16); break;
                case K_F32: memcpy(&fv, p, 4); break;
                case K_U8:  iv = *p; break;
                case K_U16: iv = v16; break;
                case K_S8:  iv = (uint32_t)(int32_t)(int8_t)*p; break;
                case K_S16: iv = (uint32_t)(int32_t)(int16_t)v16; break;
                case K_U32:
                case K_S32: memcpy(&iv, p, 4); break;
                }
            }
            if (cls == CLASS_FLOAT)
                memcpy(&out[i * 4 + (size_t)c], &fv, 4);
            else
                out[i * 4 + (size_t)c] = iv;
        }
    }
}

/* --- compute.pipeline ------------------------------------------------------------------------------------------- */

static NSString *const g_src_pipeline = KSRC(
    "struct Dim { uint w; uint h; };\n"
    "kernel void fill(device uint *out [[buffer(0)]], constant Dim &d [[buffer(1)]], uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= d.w || gid.y >= d.h)\n"
    "        return;\n"
    "    out[gid.y * d.w + gid.x] = gid.x * 3u + gid.y * 1000u + 7u;\n"
    "}\n");

/*
 * A pipeline state from a function and from a descriptor; what each says of its threads; and a buffer filled by
 * each: once in threadgroups of 8 x 8, once in threadgroups of threadExecutionWidth x (maxTotalThreadsPerThreadgroup
 * / threadExecutionWidth), which is the size Apple's documentation tells a program to use. The grid (200 x 50) is a
 * multiple of neither, so the kernel's own bound is what keeps the threads past the edge out.
 */
static bool compute_pipeline(struct amt *t)
{
    enum { W = 200, H = 50, TAIL = 64 };
    static const uint32_t dim[2] = { W, H };
    static uint32_t want[W * H + TAIL];
    NSError *error = nil;
    id<MTLLibrary> lib = amt_library(t, g_src_pipeline, "compute.pipeline");

    if (!lib)
        return false;
    id<MTLFunction> f = [lib newFunctionWithName:@"fill"];
    NEED(f, "compute.pipeline: the library has the function fill");
    CHECK(f.functionType == MTLFunctionTypeKernel && [f.name isEqualToString:@"fill"], "compute.pipeline: it is a kernel named fill");
    CHECK([lib newFunctionWithName:@"no_such_kernel"] == nil, "compute.pipeline: a name the library has not gives no function");

    id<MTLComputePipelineState> ps[2];
    ps[0] = [t->dev newComputePipelineStateWithFunction:f error:&error];
    NEED(ps[0], "compute.pipeline: newComputePipelineStateWithFunction%s%s", error ? ": " : "",
         error ? error.localizedDescription.UTF8String : "");
    MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
    pd.computeFunction = f;
    pd.label = @"amt fill";
    error = nil;
    ps[1] = [t->dev newComputePipelineStateWithDescriptor:pd options:MTLPipelineOptionNone reflection:nil error:&error];
    NEED(ps[1], "compute.pipeline: newComputePipelineStateWithDescriptor%s%s", error ? ": " : "",
         error ? error.localizedDescription.UTF8String : "");
    CHECK(ps[0].device == t->dev && ps[1].device == t->dev, "compute.pipeline: both states are the device's");
    CHECK([ps[1].label isEqualToString:@"amt fill"], "compute.pipeline: the state made of a descriptor has its label");

    for (unsigned int i = 0; i < W * H + TAIL; i++)
        want[i] = i < W * H ? (i % W) * 3 + (i / W) * 1000 + 7 : 0xa5a5a5a5u;
    for (int i = 0; i < 2; i++) {
        const char *how = i ? "descriptor" : "function";
        const NSUInteger width = ps[i].threadExecutionWidth, most = ps[i].maxTotalThreadsPerThreadgroup;
        const bool sane = width >= 1 && most >= width && most % width == 0;
        MTLSize per = MTLSizeMake(8, 8, 1);

        CHECK(sane, "compute.pipeline (%s): threadExecutionWidth %lu and maxTotalThreadsPerThreadgroup %lu: both at least 1, "
              "the second a multiple of the first", how, (unsigned long)width, (unsigned long)most);
        if (i && sane)
            per = MTLSizeMake(width, most / width, 1);
        if (!group_fits(t, ps[i], per)) {
            amt_skip("compute.pipeline (%s): the device takes no threadgroup of %lu x %lu (maxThreadsPerThreadgroup)", how,
                     (unsigned long)per.width, (unsigned long)per.height);
            continue;
        }
        id<MTLBuffer> out = new_buf(t, sizeof(want));
        NEED(out, "compute.pipeline (%s): a shared buffer of %zu bytes", how, sizeof(want));
        memset((uint32_t *)out.contents + W * H, 0xa5, TAIL * 4);
        if (!run1(t, ps[i], @[ out ], nil, dim, sizeof(dim), MTLSizeMake(ceil_div(W, per.width), ceil_div(H, per.height), 1), per,
                  "compute.pipeline"))
            continue;
        same_u32(out.contents, want, W * H + TAIL, "compute.pipeline (%s): %d x %d threads in threadgroups of %lu x %lu each wrote "
                 "3 x + 1000 y + 7, and nothing after the last", how, W, H, (unsigned long)per.width, (unsigned long)per.height);
        amt_record(i ? "compute.pipeline.descriptor" : "compute.pipeline.function", 'B', 0, out.contents, sizeof(want));
    }
    return true;
}

/* --- compute.groups, compute.threads, compute.indirect: what a thread is told about itself ----------------------- */

#define REC         20              /* the words a thread writes */
#define GUARD       4               /* records before and after the grid's that nothing may write */
#define SENTINEL    0xa5a5a5a5u

/*
 * Each thread adds one to the first word of its record and writes what it was told into the rest. A thread whose
 * position is outside the records the buffer has (it must not exist) counts itself in the very last record.
 */
static NSString *const g_src_grid = KSRC(
    "struct GridParams { uint w; uint h; uint d; uint guard; };\n"
    "kernel void grid(device uint *out [[buffer(0)]], constant GridParams &p [[buffer(1)]],\n"
    "                 uint3 pos [[thread_position_in_grid]], uint3 lpos [[thread_position_in_threadgroup]],\n"
    "                 uint3 gpos [[threadgroup_position_in_grid]], uint index [[thread_index_in_threadgroup]],\n"
    "                 uint3 per [[threads_per_threadgroup]], uint3 groups [[threadgroups_per_grid]],\n"
    "                 uint3 threads [[threads_per_grid]])\n"
    "{\n"
    "    if (pos.x >= p.w || pos.y >= p.h || pos.z >= p.d) {\n"
    "        uint stray = (p.guard * 2u + p.w * p.h * p.d) * 20u;\n"
    "        out[stray] = out[stray] + 1u;\n"
    "        return;\n"
    "    }\n"
    "    uint r = (p.guard + (pos.z * p.h + pos.y) * p.w + pos.x) * 20u;\n"
    "    out[r] = out[r] + 1u;\n"
    "    out[r + 1u] = index;\n"
    "    out[r + 2u] = pos.x;\n"
    "    out[r + 3u] = pos.y;\n"
    "    out[r + 4u] = pos.z;\n"
    "    out[r + 5u] = lpos.x;\n"
    "    out[r + 6u] = lpos.y;\n"
    "    out[r + 7u] = lpos.z;\n"
    "    out[r + 8u] = gpos.x;\n"
    "    out[r + 9u] = gpos.y;\n"
    "    out[r + 10u] = gpos.z;\n"
    "    out[r + 11u] = per.x;\n"
    "    out[r + 12u] = per.y;\n"
    "    out[r + 13u] = per.z;\n"
    "    out[r + 14u] = groups.x;\n"
    "    out[r + 15u] = groups.y;\n"
    "    out[r + 16u] = groups.z;\n"
    "    out[r + 17u] = threads.x;\n"
    "    out[r + 18u] = threads.y;\n"
    "    out[r + 19u] = threads.z;\n"
    "}\n"
    "struct Args { uint x; uint y; uint z; uint at; };\n"
    "kernel void make_args(device uint *args [[buffer(0)]], constant Args &a [[buffer(1)]])\n"
    "{\n"
    "    args[a.at] = a.x;\n"
    "    args[a.at + 1u] = a.y;\n"
    "    args[a.at + 2u] = a.z;\n"
    "}\n");

struct grid {
    uint32_t g[3];          /* the threads of the grid */
    uint32_t per[3];        /* the threads of a threadgroup */
    uint32_t pad[3];        /* the grid rounded up to whole threadgroups: the records the buffer has */
    bool uniform;           /* dispatched as whole threadgroups */
};

static struct grid grid_of(MTLSize a, MTLSize per, bool threads)
{
    struct grid g = { .per = { (uint32_t)per.width, (uint32_t)per.height, (uint32_t)per.depth }, .uniform = !threads };
    const NSUInteger in[3] = { a.width, a.height, a.depth };

    for (int i = 0; i < 3; i++) {
        g.g[i] = (uint32_t)(threads ? in[i] : in[i] * g.per[i]);
        g.pad[i] = (g.g[i] + g.per[i] - 1) / g.per[i] * g.per[i];
    }
    return g;
}

static size_t grid_records(const struct grid *g)
{
    return (size_t)g->pad[0] * g->pad[1] * g->pad[2];
}

static size_t grid_record(const struct grid *g, uint32_t x, uint32_t y, uint32_t z)
{
    return GUARD + ((size_t)z * g->pad[1] + y) * g->pad[0] + x;
}

/* The output: zeroes in the records of the grid's threads, the sentinel in every other word. */
static id<MTLBuffer> grid_buffer(struct amt *t, const struct grid *g)
{
    const size_t words = (grid_records(g) + 2 * GUARD + 1) * REC;
    id<MTLBuffer> buf = [t->dev newBufferWithLength:words * 4 options:MTLResourceStorageModeShared];

    if (!buf || !buf.contents)
        return nil;
    uint32_t *w = buf.contents;
    for (size_t i = 0; i < words; i++)
        w[i] = SENTINEL;
    for (uint32_t z = 0; z < g->g[2]; z++)
        for (uint32_t y = 0; y < g->g[1]; y++)
            for (uint32_t x = 0; x < g->g[0]; x++)
                memset(w + grid_record(g, x, y, z) * REC, 0, REC * 4);
    return buf;
}

static void grid_bind(id<MTLComputeCommandEncoder> enc, id<MTLComputePipelineState> p, id<MTLBuffer> out, const struct grid *g)
{
    const uint32_t params[4] = { g->pad[0], g->pad[1], g->pad[2], GUARD };

    [enc setComputePipelineState:p];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc setBytes:params length:sizeof(params) atIndex:1];
}

/*
 * Every record against what Metal defines. With whole threadgroups that is everything a thread is told:
 *   thread_position_in_grid         its place; each place once
 *   thread_position_in_threadgroup  the place modulo the threadgroup's size
 *   threadgroup_position_in_grid    the place divided by the threadgroup's size
 *   thread_index_in_threadgroup     (lz * per.y + ly) * per.x + lx
 *   threads_per_threadgroup, threadgroups_per_grid, threads_per_grid   as dispatched
 * With dispatchThreads (g->uniform false) the threadgroups at the far edges are partial. The grid's threads still
 * each run once and none beyond it, threads_per_grid is the grid, the threadgroups are as many as it takes to cover
 * it, and a thread's threadgroup and its place in it are still the quotient and the remainder (Metal cuts the grid
 * into threadgroups from the origin). What a thread of a partial threadgroup reads as threads_per_threadgroup is
 * less certain. Apple's documentation ("Calculating Threadgroup and Grid Sizes") speaks of smaller threadgroups
 * along the edges, and Apple's own GPU gives such a thread the smaller size (what is left of the grid); nothing says
 * that a device may not give it the size that was dispatched. The check takes either, and wants the thread's index
 * to be its place in a threadgroup of the size it read. Neither of the two is recorded for those threads.
 */
static void grid_verify(const struct grid *g, id<MTLBuffer> out, const char *name)
{
    const uint32_t *w = out.contents;
    const size_t recs = grid_records(g), threads = (size_t)g->g[0] * g->g[1] * g->g[2];
    const uint32_t groups[3] = { g->pad[0] / g->per[0], g->pad[1] / g->per[1], g->pad[2] / g->per[2] };
    size_t bad[10] = { 0 }, outside = 0, whole = 0, partial = 0;
    uint32_t *canon = calloc(threads ? threads : 1, REC * 4), *c = canon;

    if (!canon)
        return;
    for (uint32_t z = 0; z < g->pad[2]; z++) {
        for (uint32_t y = 0; y < g->pad[1]; y++) {
            for (uint32_t x = 0; x < g->pad[0]; x++) {
                const uint32_t *r = w + grid_record(g, x, y, z) * REC;
                const uint32_t l[3] = { x % g->per[0], y % g->per[1], z % g->per[2] };
                const uint32_t gp[3] = { x / g->per[0], y / g->per[1], z / g->per[2] };
                /* (the threadgroup lies wholly inside the grid) */
                const bool full = (gp[0] + 1) * g->per[0] <= g->g[0] && (gp[1] + 1) * g->per[1] <= g->g[1] &&
                                  (gp[2] + 1) * g->per[2] <= g->g[2];

                if (x >= g->g[0] || y >= g->g[1] || z >= g->g[2]) {
                    for (int i = 0; i < REC; i++)
                        if (r[i] != SENTINEL) {
                            outside++;
                            break;
                        }
                    continue;
                }
                bad[0] += r[0] != 1;
                bad[1] += r[2] != x || r[3] != y || r[4] != z;
                bad[2] += r[5] != l[0] || r[6] != l[1] || r[7] != l[2];
                bad[3] += r[8] != gp[0] || r[9] != gp[1] || r[10] != gp[2];
                bad[7] += r[17] != g->g[0] || r[18] != g->g[1] || r[19] != g->g[2];
                memcpy(c, r, REC * 4);
                if (full) {
                    whole++;
                    bad[4] += r[1] != (l[2] * g->per[1] + l[1]) * g->per[0] + l[0];
                    bad[5] += r[11] != g->per[0] || r[12] != g->per[1] || r[13] != g->per[2];
                } else {
                    /* (what is left of the grid for this threadgroup) */
                    const uint32_t left[3] = { MIN(g->per[0], g->g[0] - gp[0] * g->per[0]), MIN(g->per[1], g->g[1] - gp[1] * g->per[1]),
                                               MIN(g->per[2], g->g[2] - gp[2] * g->per[2]) };
                    const bool as_left = r[11] == left[0] && r[12] == left[1] && r[13] == left[2];
                    const bool as_dispatched = r[11] == g->per[0] && r[12] == g->per[1] && r[13] == g->per[2];

                    if (!partial++)
                        amt_note("%s: the thread at %u,%u,%u, in a partial threadgroup of %ux%ux%u, reads threads_per_threadgroup "
                                 "%u,%u,%u and index %u", name, x, y, z, left[0], left[1], left[2], r[11], r[12], r[13], r[1]);
                    bad[8] += !as_left && !as_dispatched;
                    bad[9] += r[1] != (l[2] * r[12] + l[1]) * r[11] + l[0];
                    c[1] = c[11] = c[12] = c[13] = 0;       /* either of two: not recorded */
                }
                bad[6] += r[14] != groups[0] || r[15] != groups[1] || r[16] != groups[2];
                c += REC;
            }
        }
    }
    for (size_t i = 0; i < GUARD * REC; i++)
        outside += w[i] != SENTINEL;
    for (size_t i = (GUARD + recs) * REC; i < (2 * GUARD + recs + 1) * REC; i++)
        outside += w[i] != SENTINEL;

    CHECK(!bad[0], "%s: each of the %zu threads ran once (%zu did not)", name, threads, bad[0]);
    CHECK(!outside, "%s: no thread ran outside the grid: the records around it are untouched (%zu are not)", name, outside);
    CHECK(!bad[1], "%s: thread_position_in_grid is the thread's place (%zu wrong)", name, bad[1]);
    CHECK(!bad[2], "%s: thread_position_in_threadgroup is the place modulo %ux%ux%u (%zu wrong)", name, g->per[0], g->per[1],
          g->per[2], bad[2]);
    CHECK(!bad[3], "%s: threadgroup_position_in_grid is the place divided by %ux%ux%u (%zu wrong)", name, g->per[0], g->per[1],
          g->per[2], bad[3]);
    CHECK(!bad[4], "%s: thread_index_in_threadgroup is (z * height + y) * width + x in the threadgroup, in the %zu threads of "
          "whole threadgroups (%zu wrong)", name, whole, bad[4]);
    CHECK(!bad[5], "%s: threads_per_threadgroup is %ux%ux%u, in the threads of whole threadgroups (%zu wrong)", name, g->per[0],
          g->per[1], g->per[2], bad[5]);
    if (partial) {
        CHECK(!bad[8], "%s: in the %zu threads of partial threadgroups threads_per_threadgroup is what is left of the grid for "
              "the threadgroup, or the size dispatched (%zu neither)", name, partial, bad[8]);
        CHECK(!bad[9], "%s: and thread_index_in_threadgroup is the thread's place in a threadgroup of the size it reads (%zu wrong)",
              name, bad[9]);
    }
    CHECK(!bad[6], "%s: threadgroups_per_grid is %ux%ux%u (%zu wrong)", name, groups[0], groups[1], groups[2], bad[6]);
    CHECK(!bad[7], "%s: threads_per_grid is %ux%ux%u (%zu wrong)", name, g->g[0], g->g[1], g->g[2], bad[7]);
    amt_record(name, 'B', 0, canon, threads * REC * 4);
    free(canon);
}

static void grid_name(char *name, size_t size, const char *test, const struct grid *g)
{
    snprintf(name, size, "%s.%ux%ux%u_by_%ux%ux%u", test, g->g[0], g->g[1], g->g[2], g->per[0], g->per[1], g->per[2]);
}

/* One grid: `a` threadgroups of `per` threads, or (threads) a grid of `a` threads cut into threadgroups of `per`. */
static bool grid_dispatch(struct amt *t, id<MTLComputePipelineState> p, bool threads, MTLSize a, MTLSize per, const char *test)
{
    const struct grid g = grid_of(a, per, threads);
    char name[96];

    grid_name(name, sizeof(name), test, &g);
    if (!group_fits(t, p, per)) {
        amt_skip("%s: the device takes no threadgroup of this size (maxTotalThreadsPerThreadgroup %lu)", name,
                 (unsigned long)p.maxTotalThreadsPerThreadgroup);
        return true;
    }
    id<MTLBuffer> out = grid_buffer(t, &g);
    NEED(out, "%s: a shared buffer of %zu records", name, grid_records(&g) + 2 * GUARD + 1);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MUST(cb, "%s: a command buffer", name);
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    MUST(enc, "%s: a compute encoder", name);

    grid_bind(enc, p, out, &g);
    if (threads)
        [enc dispatchThreads:a threadsPerThreadgroup:per];
    else
        [enc dispatchThreadgroups:a threadsPerThreadgroup:per];
    [enc endEncoding];
    if (!amt_commit_wait(cb, name))
        return false;
    grid_verify(&g, out, name);
    return true;
}

/* dispatchThreadgroups in one, two and three dimensions. */
static bool compute_groups(struct amt *t)
{
    static const struct { MTLSize groups, per; } shapes[] = {
        { { 64, 1, 1 }, { 64, 1, 1 } },
        { { 8, 8, 1 },  { 8, 8, 1 } },
        { { 8, 8, 1 },  { 16, 4, 1 } },
        { { 8, 8, 1 },  { 1, 1, 1 } },
        { { 4, 4, 4 },  { 4, 4, 4 } },
        { { 3, 2, 5 },  { 2, 4, 3 } },          /* no two sides alike: an axis taken for another shows */
    };
    id<MTLComputePipelineState> p = amt_compute_pipeline(t, amt_library(t, g_src_grid, "compute.groups"), @"grid", "compute.groups");

    if (!p)
        return false;
    for (unsigned int i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++)
        grid_dispatch(t, p, false, shapes[i].groups, shapes[i].per, "compute.groups");
    return true;
}

/*
 * Threadgroups that are not all whole (dispatchThreads): Metal has no property for them, only these families of
 * GPU. (compute_threads asks amt_announced with this, so that a device that claims no family can still be tried.)
 */
static bool has_nonuniform(struct amt *t)
{
    return [t->dev supportsFamily:MTLGPUFamilyApple4] || [t->dev supportsFamily:MTLGPUFamilyMac2] ||
           [t->dev supportsFamily:MTLGPUFamilyCommon3] || [t->dev supportsFamily:MTLGPUFamilyMetal3];
}

/* dispatchThreads with grids that are no multiple of the threadgroup in x, in y, in both, in z, and in all three. */
static bool compute_threads(struct amt *t)
{
    static const struct { MTLSize threads, per; } shapes[] = {
        { { 100, 1, 1 }, { 64, 1, 1 } },
        { { 70, 48, 1 }, { 16, 16, 1 } },
        { { 64, 50, 1 }, { 16, 16, 1 } },
        { { 70, 50, 1 }, { 16, 16, 1 } },
        { { 8, 8, 5 },   { 4, 4, 4 } },
        { { 9, 7, 5 },   { 4, 4, 4 } },
        { { 64, 32, 1 }, { 16, 16, 1 } },       /* and one that is a multiple */
        { { 3, 2, 1 },   { 8, 8, 1 } },         /* and one smaller than a threadgroup */
    };

    if (!amt_announced(t, has_nonuniform(t), "compute.threads: threadgroups of unequal sizes"))
        return true;
    id<MTLComputePipelineState> p = amt_compute_pipeline(t, amt_library(t, g_src_grid, "compute.threads"), @"grid", "compute.threads");

    if (!p)
        return false;
    for (unsigned int i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++)
        grid_dispatch(t, p, true, shapes[i].threads, shapes[i].per, "compute.threads");
    return true;
}

/*
 * dispatchThreadgroupsWithIndirectBuffer: the number of threadgroups from a buffer, at an offset; once written by
 * the CPU, once by a kernel of the pass before in the same command buffer (the buffer then still holds 1, 1, 1 when
 * the dispatch is encoded: a driver that read it then runs too few threads). Every other word of the buffer is 1,
 * so that a wrong offset gives a small grid and a failed check, not a huge one.
 */
static bool compute_indirect(struct amt *t)
{
    enum { WORDS = 64, AT_CPU = 5, AT_GPU = 40 };
    const MTLSize per = MTLSizeMake(4, 4, 2);
    const struct grid g1 = grid_of(MTLSizeMake(5, 3, 2), per, false), g2 = grid_of(MTLSizeMake(3, 7, 1), per, false);
    const uint32_t make[4] = { 3, 7, 1, AT_GPU };
    id<MTLLibrary> lib = amt_library(t, g_src_grid, "compute.indirect");
    id<MTLComputePipelineState> p = amt_compute_pipeline(t, lib, @"grid", "compute.indirect");
    id<MTLComputePipelineState> pargs = amt_compute_pipeline(t, lib, @"make_args", "compute.indirect");
    char name1[96], name2[96];

    if (!p)
        return false;
    if (!group_fits(t, p, per)) {
        amt_skip("compute.indirect: the device takes no threadgroup of 4x4x2");
        return true;
    }
    grid_name(name1, sizeof(name1), "compute.indirect.cpu", &g1);
    grid_name(name2, sizeof(name2), "compute.indirect.gpu", &g2);
    id<MTLBuffer> args = new_buf(t, WORDS * 4), out1 = grid_buffer(t, &g1), out2 = grid_buffer(t, &g2);
    NEED(args && out1 && out2, "compute.indirect: three shared buffers");
    uint32_t *a = args.contents;
    for (int i = 0; i < WORDS; i++)
        a[i] = 1;
    a[AT_CPU] = 5;
    a[AT_CPU + 1] = 3;
    a[AT_CPU + 2] = 2;

    /* the arguments as the CPU wrote them */
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MUST(cb, "compute.indirect: a command buffer");
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    MUST(enc, "compute.indirect: a compute encoder");
    grid_bind(enc, p, out1, &g1);
    [enc dispatchThreadgroupsWithIndirectBuffer:args indirectBufferOffset:AT_CPU * 4 threadsPerThreadgroup:per];
    [enc endEncoding];
    if (amt_commit_wait(cb, name1))
        grid_verify(&g1, out1, name1);

    /* the arguments as a kernel of the pass before writes them */
    if (!pargs)
        return false;
    cb = [t->queue commandBuffer];
    MUST(cb, "compute.indirect: a second command buffer");
    enc = [cb computeCommandEncoder];
    MUST(enc, "compute.indirect: a compute encoder");
    [enc setComputePipelineState:pargs];
    [enc setBuffer:args offset:0 atIndex:0];
    [enc setBytes:make length:sizeof(make) atIndex:1];
    [enc dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
    [enc endEncoding];
    enc = [cb computeCommandEncoder];
    MUST(enc, "compute.indirect: a second compute encoder");
    grid_bind(enc, p, out2, &g2);
    [enc dispatchThreadgroupsWithIndirectBuffer:args indirectBufferOffset:AT_GPU * 4 threadsPerThreadgroup:per];
    [enc endEncoding];
    if (!amt_commit_wait(cb, name2))
        return false;
    CHECK(a[AT_GPU] == 3 && a[AT_GPU + 1] == 7 && a[AT_GPU + 2] == 1, "compute.indirect: the kernel wrote 3, 7, 1 into the "
          "buffer of arguments (it reads %u, %u, %u)", a[AT_GPU], a[AT_GPU + 1], a[AT_GPU + 2]);
    grid_verify(&g2, out2, name2);
    return true;
}

/* --- compute.buffers -------------------------------------------------------------------------------------------- */

static NSString *const g_src_buffers = KSRC(
    "struct P { uint mul; uint add; uint n; uint pad; };\n"
    "kernel void offs(const device uint *a [[buffer(2)]], const device uint *b [[buffer(3)]], device uint *out [[buffer(4)]],\n"
    "                 constant P &p [[buffer(0)]], constant uint *table [[buffer(6)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid < p.n)\n"
    "        out[gid] = a[gid] * p.mul + b[gid] + p.add + table[gid & 7u];\n"
    "}\n"
    "kernel void inplace(device uint *d [[buffer(1)]], constant P &p [[buffer(0)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid < p.n)\n"
    "        d[gid] = d[gid] * p.mul + p.add + gid;\n"
    "}\n");

/*
 * Buffers at several indices and offsets, set in the three ways an encoder has; a buffer read and another written;
 * one changed in place; a small struct of parameters by setBytes, read through a constant reference; a table read
 * through a constant pointer.
 */
static bool compute_buffers(struct amt *t)
{
    enum { N = 256, WORDS = 1024 };
    const uint32_t gap = 0xccccccccu;       /* what the output buffers hold where nothing is written */
    static uint32_t want_out[WORDS], want_out2[WORDS], want_d[WORDS];
    struct { uint32_t mul, add, n, pad; } prm = { 0, 0, N, 0 };
    uint32_t seed = 4;
    id<MTLLibrary> lib = amt_library(t, g_src_buffers, "compute.buffers");
    id<MTLComputePipelineState> offs = amt_compute_pipeline(t, lib, @"offs", "compute.buffers");
    id<MTLComputePipelineState> inplace = amt_compute_pipeline(t, lib, @"inplace", "compute.buffers");

    if (!offs || !inplace)
        return false;
    id<MTLBuffer> a = new_buf(t, WORDS * 4), b = new_buf(t, WORDS * 4), out = new_buf(t, WORDS * 4), out2 = new_buf(t, WORDS * 4);
    id<MTLBuffer> table = new_buf(t, WORDS), d = new_buf(t, WORDS * 4);
    NEED(a && b && out && out2 && table && d, "compute.buffers: six shared buffers");

    uint32_t *aw = a.contents, *bw = b.contents, *tw = table.contents, *dw = d.contents;
    for (int i = 0; i < WORDS; i++) {
        aw[i] = rnd(&seed);
        bw[i] = rnd(&seed);
        dw[i] = rnd(&seed);
        want_d[i] = dw[i];
        want_out[i] = want_out2[i] = gap;
        ((uint32_t *)out.contents)[i] = ((uint32_t *)out2.contents)[i] = gap;
    }
    for (int i = 0; i < WORDS / 4; i++)
        tw[i] = (uint32_t)i * 0x01000193u ^ 0xabcdefu;

    /* (the offsets below are in bytes; these windows are the same in words) */
    for (uint32_t i = 0; i < N; i++) {
        want_out[256 + i] = aw[64 + i] * 3 + bw[128 + i] + 100 + tw[64 + (i & 7)];      /* setBuffer:offset:atIndex: */
        want_out[512 + i] = aw[256 + i] * 5 + bw[192 + i] + 7 + tw[64 + (i & 7)];       /* setBufferOffset:atIndex: */
        want_out2[128 + i] = bw[64 + i] * 7 + aw[192 + i] + 1 + tw[64 + (i & 7)];       /* setBuffers:offsets:withRange: */
        want_d[64 + i] = dw[64 + i] * 9 + 4 + i;
    }

    const MTLSize per = group2d(t, offs, 64, 1), groups = MTLSizeMake(N / per.width, 1, 1);
    const id<MTLBuffer> swapped[3] = { b, a, out2 };
    const NSUInteger swapped_at[3] = { 256, 768, 512 };
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MUST(cb, "compute.buffers: a command buffer");
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    MUST(enc, "compute.buffers: a compute encoder");

    [enc setComputePipelineState:offs];
    [enc setBuffer:a offset:256 atIndex:2];
    [enc setBuffer:b offset:512 atIndex:3];
    [enc setBuffer:out offset:1024 atIndex:4];
    [enc setBuffer:table offset:256 atIndex:6];
    prm.mul = 3;
    prm.add = 100;
    [enc setBytes:&prm length:sizeof(prm) atIndex:0];
    [enc dispatchThreadgroups:groups threadsPerThreadgroup:per];

    [enc setBufferOffset:1024 atIndex:2];
    [enc setBufferOffset:768 atIndex:3];
    [enc setBufferOffset:2048 atIndex:4];
    prm.mul = 5;
    prm.add = 7;
    [enc setBytes:&prm length:sizeof(prm) atIndex:0];
    [enc dispatchThreadgroups:groups threadsPerThreadgroup:per];

    [enc setBuffers:swapped offsets:swapped_at withRange:NSMakeRange(2, 3)];
    prm.mul = 7;
    prm.add = 1;
    [enc setBytes:&prm length:sizeof(prm) atIndex:0];
    [enc dispatchThreadgroups:groups threadsPerThreadgroup:per];

    [enc setComputePipelineState:inplace];
    [enc setBuffer:d offset:256 atIndex:1];
    prm.mul = 9;
    prm.add = 4;
    [enc setBytes:&prm length:sizeof(prm) atIndex:0];
    [enc dispatchThreadgroups:groups threadsPerThreadgroup:per];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "compute.buffers"))
        return false;

    const uint32_t *ow = out.contents, *ow2 = out2.contents;
    same_u32(ow + 256, want_out + 256, N, "compute.buffers: setBuffer:offset:atIndex: at the indices 2, 3, 4 and 6 with the offsets "
             "256, 512, 1024 and 256: out[i] = a[i] * 3 + b[i] + 100 + table[i & 7], the factor and the addend by setBytes");
    same_u32(ow + 512, want_out + 512, N, "compute.buffers: after setBufferOffset:atIndex: to 1024, 768 and 2048 the same kernel "
             "reads and writes there");
    same_u32(ow2 + 128, want_out2 + 128, N, "compute.buffers: after setBuffers:offsets:withRange: of three buffers at 2 to 4 the "
             "kernel reads the two in the other order and writes the third");
    same_u32(ow, want_out, WORDS, "compute.buffers: the first output buffer outside the two windows is untouched");
    same_u32(ow2, want_out2, WORDS, "compute.buffers: the second output buffer outside its window is untouched");
    same_u32(dw, want_d, WORDS, "compute.buffers: a buffer changed in place at offset 256: d[i] = d[i] * 9 + 4 + i for %d words, "
             "the others untouched", N);
    amt_record("compute.buffers.offsets", 'B', 0, ow, WORDS * 4);
    amt_record("compute.buffers.set_buffers", 'B', 0, ow2, WORDS * 4);
    amt_record("compute.buffers.in_place", 'B', 0, dw, WORDS * 4);
    return true;
}

/* --- compute.structs -------------------------------------------------------------------------------------------- */

/*
 * Mixed is laid out by Metal's rules (a float3 takes 16 bytes and is aligned to 16, a float4x4 to 16, a long to 8,
 * a float2 to 8, a packed_float3 to 4): struct mixed_in below is the same bytes, and the kernel says sizeof(Mixed).
 */
static NSString *const g_src_structs = KSRC(
    "struct Mixed {\n"
    "    float3 v;\n"
    "    float s;\n"
    "    float4x4 m;\n"
    "    int arr[5];\n"
    "    char c;\n"
    "    short sh;\n"
    "    half h;\n"
    "    long l;\n"
    "    ulong ul;\n"
    "    uchar uc;\n"
    "    ushort us;\n"
    "    packed_float3 pv;\n"
    "    float2 v2;\n"
    "};\n"
    "struct MixedOut {\n"
    "    float4 mv;\n"
    "    float3 v3;\n"
    "    int sum;\n"
    "    long l;\n"
    "    ulong ul;\n"
    "    half h;\n"
    "    short sh;\n"
    "    char c;\n"
    "    uchar uc;\n"
    "    ushort us;\n"
    "    float2 v2;\n"
    "    uint gid;\n"
    "    uint size;\n"
    "};\n"
    "kernel void structs(constant Mixed &in [[buffer(0)]], device MixedOut *out [[buffer(1)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    float g = float(gid);\n"
    "    out[gid].mv = in.m * float4(in.v, in.s) + g * 0.5f;\n"
    "    out[gid].v3 = in.v * in.s + float3(in.pv) * g;\n"
    "    int sum = int(gid);\n"
    "    for (int i = 0; i < 5; i++)\n"
    "        sum += in.arr[i] * (i + 1);\n"
    "    out[gid].sum = sum;\n"
    "    out[gid].l = in.l * long(gid + 1u) - long(in.c);\n"
    "    out[gid].ul = in.ul * ulong(gid + 3u) + (in.ul >> 33u);\n"
    "    out[gid].h = in.h * half(2.0f) + half(g) * half(0.25f);\n"
    "    out[gid].sh = short(int(in.sh) * 3 + int(gid));\n"
    "    out[gid].c = char(int(in.c) - int(gid));\n"
    "    out[gid].uc = uchar(uint(in.uc) + gid * 5u);\n"
    "    out[gid].us = ushort(uint(in.us) * 3u + gid);\n"
    "    out[gid].v2 = in.v2 * g;\n"
    "    out[gid].gid = gid;\n"
    "    out[gid].size = uint(sizeof(Mixed));\n"
    "}\n");

struct mixed_in {
    float v[3], pad0;
    float s, pad1[3];
    float m[4][4];              /* m[column][row] */
    int32_t arr[5];
    int8_t c, pad2;
    int16_t sh;
    uint16_t h, pad3[3];
    int64_t l;
    uint64_t ul;
    uint8_t uc, pad4;
    uint16_t us;
    float pv[3];
    float v2[2], pad5[2];
};
_Static_assert(sizeof(struct mixed_in) == 176 && offsetof(struct mixed_in, s) == 16 && offsetof(struct mixed_in, m) == 32 &&
               offsetof(struct mixed_in, arr) == 96 && offsetof(struct mixed_in, c) == 116 && offsetof(struct mixed_in, sh) == 118 &&
               offsetof(struct mixed_in, h) == 120 && offsetof(struct mixed_in, l) == 128 && offsetof(struct mixed_in, ul) == 136 &&
               offsetof(struct mixed_in, uc) == 144 && offsetof(struct mixed_in, us) == 146 && offsetof(struct mixed_in, pv) == 148 &&
               offsetof(struct mixed_in, v2) == 160, "struct mixed_in is Metal's Mixed");

struct mixed_out {
    float mv[4];
    float v3[3], pad0;
    int32_t sum, pad1;
    int64_t l;
    uint64_t ul;
    uint16_t h;
    int16_t sh;
    int8_t c;
    uint8_t uc;
    uint16_t us;
    float v2[2];
    uint32_t gid;
    uint32_t size;
};
_Static_assert(sizeof(struct mixed_out) == 80 && offsetof(struct mixed_out, v3) == 16 && offsetof(struct mixed_out, sum) == 32 &&
               offsetof(struct mixed_out, l) == 40 && offsetof(struct mixed_out, ul) == 48 && offsetof(struct mixed_out, h) == 56 &&
               offsetof(struct mixed_out, sh) == 58 && offsetof(struct mixed_out, c) == 60 && offsetof(struct mixed_out, uc) == 61 &&
               offsetof(struct mixed_out, us) == 62 && offsetof(struct mixed_out, v2) == 64 && offsetof(struct mixed_out, gid) == 72,
               "struct mixed_out is Metal's MixedOut");

/* (a float that is zero, as +0: a kernel may give either sign, and the record is compared by bytes) */
static float pz(float x)
{
    return x == 0 ? 0.0f : x;
}

/* What the kernel structs must write for thread gid; every float of it is exactly representable. */
static void mixed_expect(const struct mixed_in *in, uint32_t gid, struct mixed_out *o)
{
    const float g = (float)gid, vec[4] = { in->v[0], in->v[1], in->v[2], in->s };

    memset(o, 0, sizeof(*o));
    for (int r = 0; r < 4; r++) {
        float sum = 0;

        for (int c = 0; c < 4; c++)
            sum += in->m[c][r] * vec[c];
        o->mv[r] = pz(sum + g * 0.5f);
    }
    for (int i = 0; i < 3; i++)
        o->v3[i] = pz(in->v[i] * in->s + in->pv[i] * g);
    o->sum = (int32_t)gid;
    for (int i = 0; i < 5; i++)
        o->sum += in->arr[i] * (i + 1);
    o->l = in->l * (int64_t)(gid + 1) - (int64_t)in->c;
    o->ul = in->ul * (uint64_t)(gid + 3) + (in->ul >> 33);
    o->h = f2h(h2f(in->h) * 2.0f + g * 0.25f);
    o->sh = (int16_t)(in->sh * 3 + (int)gid);
    o->c = (int8_t)(in->c - (int)gid);
    o->uc = (uint8_t)(in->uc + gid * 5);
    o->us = (uint16_t)(in->us * 3u + gid);
    o->v2[0] = pz(in->v2[0] * g);
    o->v2[1] = pz(in->v2[1] * g);
    o->gid = gid;
    o->size = sizeof(struct mixed_in);
}

/*
 * A struct of mixed members read through a constant reference (at an offset in its buffer), and an array of structs
 * written through a device pointer, each member by itself: vectors and a matrix, an array, 64-bit integers, a half,
 * 8- and 16-bit integers.
 */
static bool compute_structs(struct amt *t)
{
    enum { NS = 64 };
    static struct mixed_out got_s[NS], want_s[NS];
    struct mixed_in in = {
        .v = { 1.5f, -2.25f, 4.0f }, .s = 0.5f, .arr = { 3, -7, 11, -13, 17 }, .c = -5, .sh = -1234, .h = f2h(1.5f),
        .l = -0x123456789abLL, .ul = 0xfedcba9876543210ULL, .uc = 200, .us = 50000, .pv = { 0.25f, -0.5f, 8.0f }, .v2 = { -1.5f, 2.75f },
    };
    id<MTLComputePipelineState> p = amt_compute_pipeline(t, amt_library(t, g_src_structs, "compute.structs"), @"structs",
                                                         "compute.structs");

    if (!p)
        return false;
    id<MTLBuffer> min = new_buf(t, 256 + sizeof(in)), mout = new_buf(t, NS * sizeof(struct mixed_out));
    NEED(min && mout, "compute.structs: two shared buffers");
    for (int c = 0; c < 4; c++)
        for (int r = 0; r < 4; r++)
            in.m[c][r] = (float)((c * 3 + r * 5) % 7) - 3.0f;
    memcpy((uint8_t *)min.contents + 256, &in, sizeof(in));
    for (uint32_t i = 0; i < NS; i++)
        mixed_expect(&in, i, &want_s[i]);

    const MTLSize per = group2d(t, p, 64, 1);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MUST(cb, "compute.structs: a command buffer");
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    MUST(enc, "compute.structs: a compute encoder");
    [enc setComputePipelineState:p];
    [enc setBuffer:min offset:256 atIndex:0];
    [enc setBuffer:mout offset:0 atIndex:1];
    [enc dispatchThreadgroups:MTLSizeMake(NS / per.width, 1, 1) threadsPerThreadgroup:per];
    [enc endEncoding];
    if (!amt_commit_wait(cb, "compute.structs"))
        return false;

    /* member by member (the padding between members is nobody's) */
    const struct mixed_out *mo = mout.contents;
    size_t bad[6] = { 0 };
    memset(got_s, 0, sizeof(got_s));
    for (int i = 0; i < NS; i++) {
        struct mixed_out *g = &got_s[i];
        const struct mixed_out *w = &want_s[i];

        for (int k = 0; k < 4; k++)
            g->mv[k] = pz(mo[i].mv[k]);
        for (int k = 0; k < 3; k++)
            g->v3[k] = pz(mo[i].v3[k]);
        g->v2[0] = pz(mo[i].v2[0]);
        g->v2[1] = pz(mo[i].v2[1]);
        g->sum = mo[i].sum;
        g->l = mo[i].l;
        g->ul = mo[i].ul;
        g->h = mo[i].h;
        g->sh = mo[i].sh;
        g->c = mo[i].c;
        g->uc = mo[i].uc;
        g->us = mo[i].us;
        g->gid = mo[i].gid;
        g->size = mo[i].size;
        bad[0] += memcmp(g->mv, w->mv, sizeof(g->mv)) || memcmp(g->v3, w->v3, sizeof(g->v3)) || memcmp(g->v2, w->v2, sizeof(g->v2));
        bad[1] += g->sum != w->sum;
        bad[2] += g->l != w->l || g->ul != w->ul;
        bad[3] += g->h != w->h;
        bad[4] += g->sh != w->sh || g->c != w->c || g->uc != w->uc || g->us != w->us;
        bad[5] += g->gid != w->gid || g->size != w->size;
    }
    CHECK(!bad[5], "compute.structs: %d structs written through a device pointer, each by its thread, and sizeof(Mixed) is %zu in "
          "the kernel (%zu wrong; the first says thread %u, size %u)", NS, sizeof(in), bad[5], got_s[0].gid, got_s[0].size);
    CHECK(!bad[0], "compute.structs: a float3 with its padding, a float after it, a float4x4, a packed_float3 and a float2 read "
          "from a constant struct at offset 256: matrix * vector and the two sums, exactly (%zu of %d structs wrong; the first has "
          "%g %g %g %g, should have %g %g %g %g)", bad[0], NS, got_s[0].mv[0], got_s[0].mv[1], got_s[0].mv[2], got_s[0].mv[3],
          want_s[0].mv[0], want_s[0].mv[1], want_s[0].mv[2], want_s[0].mv[3]);
    CHECK(!bad[1], "compute.structs: an int array of 5 in the struct, summed with weights (%zu wrong; the first is %d, should be %d)",
          bad[1], got_s[0].sum, want_s[0].sum);
    CHECK(!bad[2], "compute.structs: a long and a ulong: products and a shift in 64 bits (%zu wrong; the last has %lld and %#llx, "
          "should have %lld and %#llx)", bad[2], got_s[NS - 1].l, got_s[NS - 1].ul, want_s[NS - 1].l, want_s[NS - 1].ul);
    CHECK(!bad[3], "compute.structs: a half: 1.5 * 2 + thread / 4, exact in 16 bits (%zu wrong; the last is %#x, should be %#x)", bad[3],
          got_s[NS - 1].h, want_s[NS - 1].h);
    CHECK(!bad[4], "compute.structs: char, short, uchar and ushort members, the unsigned ones wrapping (%zu wrong; the last has "
          "%d %d %u %u, should have %d %d %u %u)", bad[4], got_s[NS - 1].c, got_s[NS - 1].sh, got_s[NS - 1].uc, got_s[NS - 1].us,
          want_s[NS - 1].c, want_s[NS - 1].sh, want_s[NS - 1].uc, want_s[NS - 1].us);
    amt_record("compute.structs", 'B', 0, got_s, sizeof(got_s));
    return true;
}

/* --- compute.tex_read ------------------------------------------------------------------------------------------- */

static NSString *const g_src_tex_read = KSRC(
    "kernel void rd_float(texture2d<float, access::read> tex [[texture(0)]], device float4 *out [[buffer(0)]],\n"
    "                     uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x < tex.get_width() && gid.y < tex.get_height())\n"
    "        out[gid.y * tex.get_width() + gid.x] = tex.read(gid);\n"
    "}\n"
    "kernel void rd_uint(texture2d<uint, access::read> tex [[texture(0)]], device uint4 *out [[buffer(0)]],\n"
    "                    uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x < tex.get_width() && gid.y < tex.get_height())\n"
    "        out[gid.y * tex.get_width() + gid.x] = tex.read(gid);\n"
    "}\n"
    "kernel void rd_int(texture2d<int, access::read> tex [[texture(0)]], device int4 *out [[buffer(0)]],\n"
    "                   uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x < tex.get_width() && gid.y < tex.get_height())\n"
    "        out[gid.y * tex.get_width() + gid.x] = tex.read(gid);\n"
    "}\n"
    "kernel void query(texture2d<float, access::read> tex [[texture(0)]], device uint *out [[buffer(0)]])\n"
    "{\n"
    "    out[0] = tex.get_width();\n"
    "    out[1] = tex.get_height();\n"
    "    out[2] = tex.get_num_mip_levels();\n"
    "    out[3] = tex.get_width(1u);\n"
    "    out[4] = tex.get_height(2u);\n"
    "}\n");

/*
 * Textures the CPU filled, read with read() into a buffer. Integers and floats come back as they are; an unorm8
 * channel as byte / 255, checked twice: within 1e-6 as a float (the division's rounding is not Metal's to define:
 * 1e-6 is 16 times the spacing of floats below 1), and exactly once multiplied by 255 and rounded.
 */
static bool compute_tex_read(struct amt *t)
{
    enum { W = 16, H = 8 };
    static const MTLPixelFormat formats[] = {
        MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA32Float, MTLPixelFormatR32Float,
        MTLPixelFormatR32Uint,    MTLPixelFormatRGBA8Uint,   MTLPixelFormatRGBA16Sint,
    };
    static const uint32_t want_query[5] = { 32, 16, 4, 16, 4 };
    static uint8_t raw[W * H * 16];
    static uint32_t want[W * H * 4];
    id<MTLLibrary> lib = amt_library(t, g_src_tex_read, "compute.tex_read");
    id<MTLComputePipelineState> rd[3], query;

    rd[CLASS_FLOAT] = amt_compute_pipeline(t, lib, @"rd_float", "compute.tex_read");
    rd[CLASS_UINT] = amt_compute_pipeline(t, lib, @"rd_uint", "compute.tex_read");
    rd[CLASS_INT] = amt_compute_pipeline(t, lib, @"rd_int", "compute.tex_read");
    query = amt_compute_pipeline(t, lib, @"query", "compute.tex_read");

    for (unsigned int i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        const struct fmt *f = fmt_of(formats[i]);
        const int cls = kind_class(f->kind);
        char name[64];

        if (!rd[cls])
            continue;                   /* (its kernel is no pipeline state: said above) */
        const MTLSize per = group2d(t, rd[cls], 8, 8);
        id<MTLTexture> tex = new_tex(t, MTLTextureType2D, f->format, W, H, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
        id<MTLBuffer> out = new_buf(t, W * H * 16);

        CHECK(tex && out, "compute.tex_read: a managed %d x %d %s texture and a buffer", W, H, f->name);
        if (!tex || !out)
            continue;
        snprintf(name, sizeof(name), "compute.tex_read.%s", f->name);
        fmt_fill(f, W, H, 3 + i * 17, raw);
        [tex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:raw bytesPerRow:W * fmt_bpp(f)];
        memset(out.contents, 0x5a, W * H * 16);
        if (!run1(t, rd[cls], @[ out ], @[ tex ], NULL, 0, MTLSizeMake(W / per.width, H / per.height, 1), per, name))
            continue;
        fmt_decode(f, raw, W * H, want);
        if (f->kind == K_UN8) {
            const float *g = out.contents;
            size_t bad = 0;

            near_f32(g, (const float *)want, W * H * 4, 1e-6f, "compute.tex_read: %s read as floats is byte / 255", f->name);
            for (int k = 0; k < W * H * 4; k++)
                bad += !(g[k] >= 0 && g[k] <= 1) || (uint8_t)lroundf(g[k] * 255.0f) != raw[k];
            CHECK(!bad, "compute.tex_read: %s read, times 255 and rounded, is the byte exactly (%zu of %d not)", f->name, bad, W * H * 4);
            amt_record(name, 'F', 1e-6, g, W * H * 16);
        } else {
            same_u32(out.contents, want, W * H * 4, "compute.tex_read: %s read is what the CPU wrote%s", f->name,
                     f->channels == 1 ? ", with 0, 0, 1 for the channels it has not" : "");
            amt_record(name, 'B', 0, out.contents, W * H * 16);
        }
    }

    /* the sizes a kernel asks a texture for */
    if (!query)
        return false;
    id<MTLTexture> mip = new_tex(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 32, 16, 1, 4, MTLTextureUsageShaderRead,
                                 MTLStorageModePrivate);
    id<MTLBuffer> q = new_buf(t, 64);
    NEED(mip && q, "compute.tex_read: a 32 x 16 texture of 4 levels and a buffer");
    if (!run1(t, query, @[ q ], @[ mip ], NULL, 0, MTLSizeMake(1, 1, 1), MTLSizeMake(1, 1, 1), "compute.tex_read.query"))
        return false;
    same_u32(q.contents, want_query, 5, "compute.tex_read: get_width, get_height, get_num_mip_levels, get_width(1), get_height(2) "
             "of a 32 x 16 texture of 4 levels are 32, 16, 4, 16, 4");
    amt_record("compute.tex_read.query", 'B', 0, q.contents, sizeof(want_query));
    return true;
}

/* --- compute.tex_sample ----------------------------------------------------------------------------------------- */

/*
 * Two samples a thread in each kernel: with two sampler states the encoder binds, and with two samplers the shader
 * declares. The linear ones are taken a quarter of a texel off a texel's centre in one direction and three quarters
 * in the other, so the weights (1/4, 3/4) are exact in any fixed-point form a sampler computes them in; the nearest
 * ones at texel centres.
 */
static NSString *const g_src_tex_sample = KSRC(
    "struct SP { float2 inv; uint w; uint h; };\n"
    "kernel void smp_state(texture2d<float, access::sample> tex [[texture(0)]], sampler s_linear [[sampler(0)]],\n"
    "                      sampler s_nearest [[sampler(1)]], device float4 *out [[buffer(0)]], constant SP &p [[buffer(1)]],\n"
    "                      uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= p.w || gid.y >= p.h)\n"
    "        return;\n"
    "    float2 c = float2(gid);\n"
    "    uint i = (gid.y * p.w + gid.x) * 2u;\n"
    "    out[i] = tex.sample(s_linear, (c + float2(0.75f, 1.25f)) * p.inv);\n"
    "    out[i + 1u] = tex.sample(s_nearest, (c + float2(3.5f, 2.5f)) * p.inv + float2(1.0f, -2.0f), level(0.0f));\n"
    "}\n"
    "constexpr sampler cs_linear(coord::normalized, address::clamp_to_edge, filter::linear);\n"
    "constexpr sampler cs_pixel(coord::pixel, address::clamp_to_edge, filter::nearest);\n"
    "kernel void smp_const(texture2d<float, access::sample> tex [[texture(0)]], device float4 *out [[buffer(0)]],\n"
    "                      constant SP &p [[buffer(1)]], uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= p.w || gid.y >= p.h)\n"
    "        return;\n"
    "    float2 c = float2(gid);\n"
    "    uint i = (gid.y * p.w + gid.x) * 2u;\n"
    "    out[i] = tex.sample(cs_linear, (c + float2(1.25f, 0.75f)) * p.inv, level(0.0f));\n"
    "    out[i + 1u] = tex.sample(cs_pixel, c + float2(2.5f, -0.5f));\n"
    "}\n");

/* The reference: a sample of an RGBA8Unorm picture at u, v in texels (0 to w, 0 to h), nearest or linear. */
static void sample_ref(const uint8_t *src, int w, int h, double u, double v, bool linear, bool repeat, float out[4])
{
    const double x = linear ? u - 0.5 : u, y = linear ? v - 0.5 : v;
    const int x0 = (int)floor(x), y0 = (int)floor(y);
    const double fx = linear ? x - x0 : 0, fy = linear ? y - y0 : 0;
    double sum[4] = { 0, 0, 0, 0 };

    for (int j = 0; j < 2; j++) {
        for (int i = 0; i < 2; i++) {
            const double weight = (i ? fx : 1 - fx) * (j ? fy : 1 - fy);
            int xi = x0 + i, yi = y0 + j;

            if (repeat) {
                xi = ((xi % w) + w) % w;
                yi = ((yi % h) + h) % h;
            } else {
                xi = xi < 0 ? 0 : xi >= w ? w - 1 : xi;
                yi = yi < 0 ? 0 : yi >= h ? h - 1 : yi;
            }
            for (int c = 0; c < 4; c++)
                sum[c] += weight * src[(yi * w + xi) * 4 + c] / 255.0;
        }
    }
    for (int c = 0; c < 4; c++)
        out[c] = (float)sum[c];
}

/*
 * A texture sampled in a kernel. Tolerances: a nearest sample is a texel, byte / 255 within 1e-6 as in
 * compute.tex_read. A linear sample is within 0.002, half a step of the 8-bit data: the weights are exact (see the
 * shader), so what is left is the precision the sampler filters unorm8 texels with, which Metal does not state; a
 * result that rounds to the right byte, or the next, is within it.
 */
static bool compute_tex_sample(struct amt *t)
{
    enum { W = 8, H = 8 };
    static const char *const names[4] = { "state_linear", "state_nearest", "constexpr_linear", "constexpr_pixel" };
    static const char *const what[4] = {
        "a sampler state, linear, clamped to the edge, a quarter texel right of and three quarters below the centres",
        "a sampler state, nearest, repeating, at the centres 3 right and 2 down, plus 1 and minus 2 whole textures",
        "a constexpr sampler, linear, clamped to the edge, three quarters right of and a quarter below the centres",
        "a constexpr sampler in pixel coordinates, nearest, clamped to the edge, at the centres 2 right and 1 up",
    };
    static uint8_t src[W * H * 4];
    static float got[W * H * 4], want[4][W * H * 4];
    const struct { float inv[2]; uint32_t w, h; } sp = { { 1.0f / W, 1.0f / H }, W, H };
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    id<MTLLibrary> lib = amt_library(t, g_src_tex_sample, "compute.tex_sample");
    id<MTLComputePipelineState> ps[2];

    ps[0] = amt_compute_pipeline(t, lib, @"smp_state", "compute.tex_sample");
    ps[1] = amt_compute_pipeline(t, lib, @"smp_const", "compute.tex_sample");
    if (!ps[0] && !ps[1])
        return false;
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    id<MTLSamplerState> linear = [t->dev newSamplerStateWithDescriptor:sd];
    sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
    sd.sAddressMode = sd.tAddressMode = MTLSamplerAddressModeRepeat;
    id<MTLSamplerState> nearest = [t->dev newSamplerStateWithDescriptor:sd];
    NEED(linear && nearest, "compute.tex_sample: two sampler states");
    id<MTLTexture> tex = new_tex(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, W, H, 1, 1, MTLTextureUsageShaderRead,
                                 MTLStorageModeManaged);
    NEED(tex, "compute.tex_sample: a managed %d x %d RGBA8Unorm texture", W, H);

    /* neighbours differ by 11 of 255 across and 9 down */
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            const int i = y * W + x;

            for (int c = 0; c < 4; c++)
                src[i * 4 + c] = (uint8_t)(x * 11 + y * 9 + c * 30);
        }
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            const int i = y * W + x;

            sample_ref(src, W, H, x + 0.75, y + 1.25, true, false, &want[0][i * 4]);
            sample_ref(src, W, H, x + 3.5 + W, y + 2.5 - 2 * H, false, true, &want[1][i * 4]);
            sample_ref(src, W, H, x + 1.25, y + 0.75, true, false, &want[2][i * 4]);
            sample_ref(src, W, H, x + 2.5, y - 0.5, false, false, &want[3][i * 4]);
        }
    [tex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:src bytesPerRow:W * 4];

    for (int k = 0; k < 2; k++) {
        if (!ps[k])
            continue;
        const MTLSize per = group2d(t, ps[k], 8, 8);
        id<MTLBuffer> out = new_buf(t, W * H * 2 * 16);
        NEED(out, "compute.tex_sample: a shared buffer");
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        MUST(cb, "compute.tex_sample: a command buffer");
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        MUST(enc, "compute.tex_sample: a compute encoder");
        [enc setComputePipelineState:ps[k]];
        [enc setTexture:tex atIndex:0];
        if (k == 0) {
            [enc setSamplerState:linear atIndex:0];
            [enc setSamplerState:nearest atIndex:1];
        }
        [enc setBuffer:out offset:0 atIndex:0];
        [enc setBytes:&sp length:sizeof(sp) atIndex:1];
        [enc dispatchThreadgroups:MTLSizeMake(W / per.width, H / per.height, 1) threadsPerThreadgroup:per];
        [enc endEncoding];
        if (!amt_commit_wait(cb, "compute.tex_sample"))
            continue;

        const float *o = out.contents;
        for (int j = 0; j < 2; j++) {
            const double tol = j == 0 ? 0.002 : 1e-6;           /* the first of each kernel is the linear one */
            char name[64];

            for (int i = 0; i < W * H; i++)
                memcpy(&got[i * 4], o + (i * 2 + j) * 4, 16);
            snprintf(name, sizeof(name), "compute.tex_sample.%s", names[k * 2 + j]);
            near_f32(got, want[k * 2 + j], W * H * 4, (float)tol, "compute.tex_sample: %s", what[k * 2 + j]);
            amt_record(name, 'F', tol, got, sizeof(got));
        }
    }
    return true;
}

/* --- compute.tex_write ------------------------------------------------------------------------------------------ */

/* The picture of pat() computed by the thread; seed, and the factors of the integer formats, by setBytes. */
static NSString *const g_src_tex_write = KSRC(
    "struct WP { uint seed; uint mul; uint add; int imul; };\n"
    "static uint4 pattern(uint2 gid, uint seed)\n"
    "{\n"
    "    return (gid.x * 29u + gid.y * 53u + uint4(0u, 71u, 142u, 213u) + seed) & 0xffu;\n"
    "}\n"
    "kernel void wr_unorm(texture2d<float, access::write> tex [[texture(0)]], constant WP &p [[buffer(0)]],\n"
    "                     uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    tex.write(float4(pattern(gid, p.seed)) / 255.0f, gid);\n"
    "}\n"
    "kernel void wr_float(texture2d<float, access::write> tex [[texture(0)]], constant WP &p [[buffer(0)]],\n"
    "                     uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    tex.write(float4(pattern(gid, p.seed)) * 0.125f - 4.0f, gid);\n"
    "}\n"
    "kernel void wr_uint(texture2d<uint, access::write> tex [[texture(0)]], constant WP &p [[buffer(0)]],\n"
    "                    uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    tex.write(pattern(gid, p.seed) * p.mul + p.add, gid);\n"
    "}\n"
    "kernel void wr_int(texture2d<int, access::write> tex [[texture(0)]], constant WP &p [[buffer(0)]],\n"
    "                   uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    tex.write((int4(pattern(gid, p.seed)) - 128) * p.imul, gid);\n"
    "}\n");

/*
 * A kernel writes a private and a managed texture of each format; the private one is read back by a blit into a
 * buffer, the managed one by getBytes after synchronizeResource. All exact: a float written to unorm8 is k / 255
 * give or take the division's rounding, which is nowhere near the half step that would round to another byte; the
 * floats and halves are k / 8 - 4.
 */
static bool compute_tex_write(struct amt *t)
{
    enum { W = 16, H = 8 };
    static const MTLPixelFormat formats[] = {
        MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float, MTLPixelFormatRGBA32Float,
        MTLPixelFormatR32Float,   MTLPixelFormatR32Uint,     MTLPixelFormatRGBA8Uint,
    };
    static uint8_t want[W * H * 16], got[W * H * 16];
    id<MTLLibrary> lib = amt_library(t, g_src_tex_write, "compute.tex_write");
    id<MTLComputePipelineState> wr_unorm = amt_compute_pipeline(t, lib, @"wr_unorm", "compute.tex_write");
    id<MTLComputePipelineState> wr[3];

    wr[CLASS_FLOAT] = amt_compute_pipeline(t, lib, @"wr_float", "compute.tex_write");
    wr[CLASS_UINT] = amt_compute_pipeline(t, lib, @"wr_uint", "compute.tex_write");
    wr[CLASS_INT] = amt_compute_pipeline(t, lib, @"wr_int", "compute.tex_write");

    for (unsigned int i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        const struct fmt *f = fmt_of(formats[i]);
        const size_t bpp = fmt_bpp(f), bytes = W * H * bpp;
        const struct { uint32_t seed, mul, add; int32_t imul; } wp = { 11 + i * 17, kind_mul(f->kind), kind_add(f->kind),
                                                                       kind_imul(f->kind) };
        id<MTLComputePipelineState> p = f->kind == K_UN8 ? wr_unorm : wr[kind_class(f->kind)];
        char name[64];

        if (!p)
            continue;                   /* (its kernel is no pipeline state: said above) */
        const MTLSize per = group2d(t, p, 8, 8), groups = MTLSizeMake(W / per.width, H / per.height, 1);
        id<MTLTexture> priv = new_tex(t, MTLTextureType2D, f->format, W, H, 1, 1, MTLTextureUsageShaderWrite, MTLStorageModePrivate);
        id<MTLTexture> managed = new_tex(t, MTLTextureType2D, f->format, W, H, 1, 1, MTLTextureUsageShaderWrite, MTLStorageModeManaged);

        CHECK(priv && managed, "compute.tex_write: a private and a managed %d x %d %s texture a shader may write", W, H, f->name);
        if (!priv || !managed)
            continue;
        fmt_fill(f, W, H, wp.seed, want);

        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        MUST(cb, "compute.tex_write: a command buffer");
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        MUST(enc, "compute.tex_write: a compute encoder");
        [enc setComputePipelineState:p];
        [enc setBytes:&wp length:sizeof(wp) atIndex:0];
        [enc setTexture:priv atIndex:0];
        [enc dispatchThreadgroups:groups threadsPerThreadgroup:per];
        [enc setTexture:managed atIndex:0];
        [enc dispatchThreadgroups:groups threadsPerThreadgroup:per];
        [enc endEncoding];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        MUST(blit, "compute.tex_write: a blit encoder");
        [blit synchronizeResource:managed];
        [blit endEncoding];
        snprintf(name, sizeof(name), "compute.tex_write.%s", f->name);
        if (!amt_commit_wait(cb, name))
            continue;

        NSData *back = amt_read(t, priv, 0, 0, bpp, name);
        if (back) {
            same_u8(back.bytes, want, bytes, "compute.tex_write: a private %s texture written by a kernel, read back by a blit", f->name);
            snprintf(name, sizeof(name), "compute.tex_write.%s.private", f->name);
            amt_record(name, 'B', 0, back.bytes, bytes);
        }
        memset(got, 0x5a, bytes);
        [managed getBytes:got bytesPerRow:W * bpp fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        same_u8(got, want, bytes, "compute.tex_write: a managed %s texture written by a kernel, synchronized, read by getBytes", f->name);
        snprintf(name, sizeof(name), "compute.tex_write.%s.managed", f->name);
        amt_record(name, 'B', 0, got, bytes);
    }
    return true;
}

/* --- compute.tex_rw --------------------------------------------------------------------------------------------- */

static NSString *const g_src_tex_rw = KSRC(
    "kernel void rw_float(texture2d<float, access::read_write> tex [[texture(0)]], uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= tex.get_width() || gid.y >= tex.get_height())\n"
    "        return;\n"
    "    float4 c = tex.read(gid);\n"
    "    tex.write(c * 0.5f + 0.25f, gid);\n"
    "}\n"
    "kernel void rw_uint(texture2d<uint, access::read_write> tex [[texture(0)]], uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= tex.get_width() || gid.y >= tex.get_height())\n"
    "        return;\n"
    "    uint4 c = tex.read(gid);\n"
    "    tex.write(c ^ uint4(0x5au, 0xa5u, 0x33u, 0xccu), gid);\n"
    "}\n"
    "kernel void rw_int(texture2d<int, access::read_write> tex [[texture(0)]], uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= tex.get_width() || gid.y >= tex.get_height())\n"
    "        return;\n"
    "    int4 c = tex.read(gid);\n"
    "    tex.write(c ^ int4(0x15, 0x2a, 0x3f, 0x40), gid);\n"
    "}\n");

/*
 * What the kernels above leave of the bytes of fmt_fill. Floats and halves: v / 2 + 1 / 4, exact. Unorm8: the byte
 * b becomes b / 510 + 1 / 4, which is b / 2 + 63.75 steps of 1 / 255: a quarter of a step from the nearest byte and
 * a quarter from the rounding point, so the byte it rounds to is certain. Integers: an exclusive or of the low
 * bits, which leaves every value in its format's range.
 */
static void fmt_rw_expect(const struct fmt *f, const uint8_t *src, size_t pixels, uint8_t *dst)
{
    static const uint32_t xu[4] = { 0x5a, 0xa5, 0x33, 0xcc }, xs[4] = { 0x15, 0x2a, 0x3f, 0x40 };
    const int cb = kind_bytes(f->kind), cls = kind_class(f->kind);

    for (size_t i = 0; i < pixels; i++) {
        for (int c = 0; c < f->channels; c++) {
            const size_t at = (i * (size_t)f->channels + (size_t)c) * (size_t)cb;
            const uint32_t x = cls == CLASS_UINT ? xu[c] : xs[c];
            uint16_t v16;
            uint32_t v32;
            float fv;

            switch (f->kind) {
            case K_UN8:
                dst[at] = (uint8_t)lround(src[at] * 0.5 + 63.75);
                break;
            case K_U8:
            case K_S8:
                dst[at] = (uint8_t)(src[at] ^ x);
                break;
            case K_F16:
                memcpy(&v16, src + at, 2);
                v16 = f2h(h2f(v16) * 0.5f + 0.25f);
                memcpy(dst + at, &v16, 2);
                break;
            case K_U16:
            case K_S16:
                memcpy(&v16, src + at, 2);
                v16 = (uint16_t)(v16 ^ x);
                memcpy(dst + at, &v16, 2);
                break;
            case K_F32:
                memcpy(&fv, src + at, 4);
                fv = fv * 0.5f + 0.25f;
                memcpy(dst + at, &fv, 4);
                break;
            case K_U32:
            case K_S32:
                memcpy(&v32, src + at, 4);
                v32 ^= x;
                memcpy(dst + at, &v32, 4);
                break;
            }
        }
    }
}

/* A texture read and written by the same kernel, for each format the device's readWriteTextureSupport allows. */
static bool compute_tex_rw(struct amt *t)
{
    enum { W = 16, H = 8 };
    static uint8_t src[W * H * 16], want[W * H * 16], got[W * H * 16];
    const MTLReadWriteTextureTier tier = t->dev.readWriteTextureSupport;
    int skipped = 0;

    if (tier == MTLReadWriteTextureTierNone) {
        amt_skip("compute.tex_rw: the device has no read-write textures (readWriteTextureSupport is 0)");
        return true;
    }
    id<MTLLibrary> lib = amt_library(t, g_src_tex_rw, "compute.tex_rw");
    id<MTLComputePipelineState> rw[3];
    rw[CLASS_FLOAT] = amt_compute_pipeline(t, lib, @"rw_float", "compute.tex_rw");
    rw[CLASS_UINT] = amt_compute_pipeline(t, lib, @"rw_uint", "compute.tex_rw");
    rw[CLASS_INT] = amt_compute_pipeline(t, lib, @"rw_int", "compute.tex_rw");

    for (unsigned int i = 0; i < N_FMT; i++) {
        const struct fmt *f = &g_fmt[i];
        const size_t bpp = fmt_bpp(f), bytes = W * H * bpp;
        id<MTLComputePipelineState> p = rw[kind_class(f->kind)];
        char name[64];

        if ((int)tier < f->tier) {
            skipped++;
            continue;
        }
        if (!p)
            continue;                   /* (its kernel is no pipeline state: said above) */
        const MTLSize per = group2d(t, p, 8, 8);
        id<MTLTexture> tex = new_tex(t, MTLTextureType2D, f->format, W, H, 1, 1, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite,
                                     MTLStorageModeManaged);
        CHECK(tex != nil, "compute.tex_rw: a managed %d x %d %s texture a shader may read and write", W, H, f->name);
        if (!tex)
            continue;
        snprintf(name, sizeof(name), "compute.tex_rw.%s", f->name);
        fmt_fill(f, W, H, 7 + i * 13, src);
        fmt_rw_expect(f, src, W * H, want);
        [tex replaceRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0 withBytes:src bytesPerRow:W * bpp];
        if (!run1(t, p, nil, @[ tex ], NULL, 0, MTLSizeMake(W / per.width, H / per.height, 1), per, name) ||
            !sync_texture(t, tex, name))
            continue;
        memset(got, 0x5a, bytes);
        [tex getBytes:got bytesPerRow:W * bpp fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        same_u8(got, want, bytes, "compute.tex_rw: %s read and written in place by one kernel: %s", f->name,
                f->kind == K_UN8 ? "v / 2 + 1 / 4, to the byte" : kind_class(f->kind) == CLASS_FLOAT ? "v / 2 + 1 / 4, exactly" :
                "an exclusive or of each channel");
        amt_record(name, 'B', 0, got, bytes);
    }
    if (skipped)
        amt_skip("compute.tex_rw: %d formats that only tier 2 has as read-write textures (the device's tier is %lu)", skipped,
                 (unsigned long)tier);
    return true;
}

/* --- compute.tex_array3d ---------------------------------------------------------------------------------------- */

static NSString *const g_src_tex_array3d = KSRC(
    "kernel void wr_array(texture2d_array<float, access::write> tex [[texture(0)]], uint3 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= tex.get_width() || gid.y >= tex.get_height() || gid.z >= tex.get_array_size())\n"
    "        return;\n"
    "    uint4 k = (gid.x * 29u + gid.y * 53u + gid.z * 97u + uint4(0u, 71u, 142u, 213u) + 11u) & 0xffu;\n"
    "    tex.write(float4(k) / 255.0f, gid.xy, gid.z);\n"
    "}\n"
    "kernel void wr_3d(texture3d<uint, access::write> tex [[texture(0)]], uint3 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= tex.get_width() || gid.y >= tex.get_height() || gid.z >= tex.get_depth())\n"
    "        return;\n"
    "    tex.write(uint4(gid.x + gid.y * 1000u + gid.z * 1000000u + 0x80000000u, 0u, 0u, 0u), gid);\n"
    "}\n"
    "struct Dim { uint w; uint h; uint d; uint pad; };\n"
    "kernel void rd_both(texture2d_array<float, access::read> arr [[texture(0)]], texture3d<uint, access::read> vol [[texture(1)]],\n"
    "                    device uint *out [[buffer(0)]], constant Dim &p [[buffer(1)]], uint3 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= p.w || gid.y >= p.h || gid.z >= p.d)\n"
    "        return;\n"
    "    uint i = ((gid.z * p.h + gid.y) * p.w + gid.x) * 2u;\n"
    "    uint4 q = uint4(arr.read(gid.xy, gid.z) * 255.0f + 0.5f);\n"
    "    out[i] = q.x | q.y << 8u | q.z << 16u | q.w << 24u;\n"
    "    out[i + 1u] = vol.read(gid).x;\n"
    "}\n");

/*
 * A 2D array and a 3D texture written by a grid whose z is the slice, read back slice by slice; and both read by a
 * kernel of a later command buffer.
 */
static bool compute_tex_array3d(struct amt *t)
{
    enum { W = 16, H = 8, D = 5 };
    static const uint32_t dim[4] = { W, H, D, 0 };
    static uint8_t want_a[D][W * H * 4], got_a[D][W * H * 4];
    static uint32_t want_v[D * W * H], want_o[D * W * H * 2];
    id<MTLLibrary> lib = amt_library(t, g_src_tex_array3d, "compute.tex_array3d");
    id<MTLComputePipelineState> wa = amt_compute_pipeline(t, lib, @"wr_array", "compute.tex_array3d");
    id<MTLComputePipelineState> wv = amt_compute_pipeline(t, lib, @"wr_3d", "compute.tex_array3d");
    id<MTLComputePipelineState> rb = amt_compute_pipeline(t, lib, @"rd_both", "compute.tex_array3d");
    bool array_ok = false, volume_ok = false;

    for (uint32_t z = 0; z < D; z++) {
        for (uint32_t y = 0; y < H; y++) {
            for (uint32_t x = 0; x < W; x++) {
                const uint32_t i = (z * H + y) * W + x;
                uint8_t *px = &want_a[z][(y * W + x) * 4];

                for (uint32_t c = 0; c < 4; c++)
                    px[c] = (uint8_t)(x * 29 + y * 53 + z * 97 + c * 71 + 11);
                want_v[i] = x + y * 1000 + z * 1000000 + 0x80000000u;
                want_o[i * 2] = px[0] | (uint32_t)px[1] << 8 | (uint32_t)px[2] << 16 | (uint32_t)px[3] << 24;
                want_o[i * 2 + 1] = want_v[i];
            }
        }
    }
    id<MTLTexture> arr = new_tex(t, MTLTextureType2DArray, MTLPixelFormatRGBA8Unorm, W, H, D, 1,
                                 MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, MTLStorageModePrivate);
    id<MTLTexture> vol = new_tex(t, MTLTextureType3D, MTLPixelFormatR32Uint, W, H, D, 1,
                                 MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, MTLStorageModePrivate);
    CHECK(arr != nil, "compute.tex_array3d: a %d x %d RGBA8Unorm array of %d slices", W, H, D);
    CHECK(vol != nil, "compute.tex_array3d: a %d x %d x %d R32Uint texture", W, H, D);

    if (wa && arr) {
        const MTLSize per = group2d(t, wa, 8, 8);

        if (run1(t, wa, nil, @[ arr ], NULL, 0, MTLSizeMake(W / per.width, H / per.height, D), per, "compute.tex_array3d.array")) {
            bool all = true;

            for (NSUInteger z = 0; z < D; z++) {
                NSData *slice = amt_read(t, arr, 0, z, 4, "compute.tex_array3d.array");

                all &= slice != nil;
                if (slice)
                    memcpy(got_a[z], slice.bytes, sizeof(got_a[z]));
            }
            if (all) {
                array_ok = same_u8(got_a, want_a, sizeof(want_a), "compute.tex_array3d: the %d slices of the array, each written "
                                   "by the threads of its z with write(colour, xy, slice)", D);
                amt_record("compute.tex_array3d.array", 'B', 0, got_a, sizeof(got_a));
            }
        }
    }
    if (wv && vol) {
        const MTLSize per = group2d(t, wv, 8, 8);

        if (run1(t, wv, nil, @[ vol ], NULL, 0, MTLSizeMake(W / per.width, H / per.height, D), per, "compute.tex_array3d.3d")) {
            NSData *v = amt_read(t, vol, 0, 0, 4, "compute.tex_array3d.3d");

            if (v) {
                volume_ok = same_u32(v.bytes, want_v, D * W * H, "compute.tex_array3d: the 3D texture, each texel written with its "
                                     "x + 1000 y + 1000000 z + 2^31");
                amt_record("compute.tex_array3d.3d", 'B', 0, v.bytes, sizeof(want_v));
            }
        }
    }
    /* (reading them back in a kernel says something only if they hold what they should) */
    if (rb && array_ok && volume_ok) {
        const MTLSize per = group2d(t, rb, 8, 8);
        id<MTLBuffer> out = new_buf(t, sizeof(want_o));

        NEED(out, "compute.tex_array3d: a shared buffer");
        if (run1(t, rb, @[ out ], @[ arr, vol ], dim, sizeof(dim), MTLSizeMake(W / per.width, H / per.height, D), per,
                 "compute.tex_array3d.read")) {
            same_u32(out.contents, want_o, D * W * H * 2, "compute.tex_array3d: a kernel reads both with read(xy, slice) and "
                     "read(xyz)");
            amt_record("compute.tex_array3d.read", 'B', 0, out.contents, sizeof(want_o));
        }
    }
    return true;
}

/* --- compute.tex_mip -------------------------------------------------------------------------------------------- */

/*
 * The box filter in integers, so that its rounding is the kernel's own and not a format's: four bytes, plus two,
 * divided by four. The level is read with read(coord, lod) from the whole texture; the next level is written
 * through a view of that one level.
 */
static NSString *const g_src_tex_mip = KSRC(
    "kernel void box(texture2d<float, access::read> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]],\n"
    "                constant uint &lod [[buffer(0)]], uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x >= dst.get_width() || gid.y >= dst.get_height())\n"
    "        return;\n"
    "    uint4 sum = uint4(0u);\n"
    "    for (uint j = 0u; j < 2u; j++)\n"
    "        for (uint i = 0u; i < 2u; i++)\n"
    "            sum += uint4(src.read(gid * 2u + uint2(i, j), lod) * 255.0f + 0.5f);\n"
    "    dst.write(float4((sum + 2u) / 4u) / 255.0f, gid);\n"
    "}\n");

/* Every level of a texture made from the one above by a kernel, the dispatches one after another in one pass. */
static bool compute_tex_mip(struct amt *t)
{
    enum { W = 32, LEVELS = 6 };
    static uint8_t want[LEVELS][W * W * 4], got[LEVELS][W * W * 4], rec[W * W * 4];
    uint32_t seed = 77;
    size_t rec_bytes = 0, bad = 0;
    id<MTLComputePipelineState> p = amt_compute_pipeline(t, amt_library(t, g_src_tex_mip, "compute.tex_mip"), @"box", "compute.tex_mip");

    if (!p)
        return false;
    id<MTLTexture> tex = new_tex(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, W, W, 1, LEVELS,
                                 MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, MTLStorageModeManaged);
    NEED(tex && tex.mipmapLevelCount == LEVELS, "compute.tex_mip: a managed %d x %d RGBA8Unorm texture of %d levels", W, W, LEVELS);
    id<MTLTexture> views[LEVELS];
    for (NSUInteger l = 1; l < LEVELS; l++) {
        views[l] = [tex newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureType2D levels:NSMakeRange(l, 1)
                                               slices:NSMakeRange(0, 1)];
        NEED(views[l] && views[l].width == (NSUInteger)W >> l && views[l].mipmapLevelCount == 1, "compute.tex_mip: a view of level %lu alone",
             (unsigned long)l);
    }
    for (int i = 0; i < W * W * 4; i++)
        want[0][i] = (uint8_t)(rnd(&seed) >> 13);
    for (int l = 1; l < LEVELS; l++) {
        const int w = W >> l, up = w * 2;

        for (int y = 0; y < w; y++)
            for (int x = 0; x < w; x++)
                for (int c = 0; c < 4; c++) {
                    const uint8_t *s = want[l - 1];

                    want[l][(y * w + x) * 4 + c] = (uint8_t)((s[(2 * y * up + 2 * x) * 4 + c] + s[(2 * y * up + 2 * x + 1) * 4 + c] +
                                                              s[((2 * y + 1) * up + 2 * x) * 4 + c] +
                                                              s[((2 * y + 1) * up + 2 * x + 1) * 4 + c] + 2) / 4);
                }
    }
    [tex replaceRegion:MTLRegionMake2D(0, 0, W, W) mipmapLevel:0 withBytes:want[0] bytesPerRow:W * 4];

    const MTLSize per = group2d(t, p, 8, 8);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MUST(cb, "compute.tex_mip: a command buffer");
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    MUST(enc, "compute.tex_mip: a compute encoder");
    [enc setComputePipelineState:p];
    [enc setTexture:tex atIndex:0];
    for (uint32_t l = 0; l + 1 < LEVELS; l++) {
        const NSUInteger w = W >> (l + 1);

        [enc setTexture:views[l + 1] atIndex:1];
        [enc setBytes:&l length:sizeof(l) atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(ceil_div(w, per.width), ceil_div(w, per.height), 1) threadsPerThreadgroup:per];
    }
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    MUST(blit, "compute.tex_mip: a blit encoder");
    [blit synchronizeResource:tex];
    [blit endEncoding];
    if (!amt_commit_wait(cb, "compute.tex_mip"))
        return false;

    for (NSUInteger l = 0; l < LEVELS; l++) {
        const NSUInteger w = W >> l;

        memset(got[l], 0x5a, w * w * 4);
        [tex getBytes:got[l] bytesPerRow:w * 4 fromRegion:MTLRegionMake2D(0, 0, w, w) mipmapLevel:l];
        if (l) {
            for (NSUInteger i = 0; i < w * w * 4; i++)
                bad += got[l][i] != want[l][i];
            memcpy(rec + rec_bytes, got[l], w * w * 4);
            rec_bytes += w * w * 4;
        }
    }
    same_u8(got[0], want[0], W * W * 4, "compute.tex_mip: level 0 is what the CPU wrote");
    CHECK(!bad, "compute.tex_mip: the levels 1 to %d, each the box filter of the level above read with read(coord, lod), are the "
          "CPU's, to the byte (%zu of %zu bytes wrong; the 1 x 1 level reads %u,%u,%u,%u, should be %u,%u,%u,%u)", LEVELS - 1, bad,
          rec_bytes, got[LEVELS - 1][0], got[LEVELS - 1][1], got[LEVELS - 1][2], got[LEVELS - 1][3], want[LEVELS - 1][0],
          want[LEVELS - 1][1], want[LEVELS - 1][2], want[LEVELS - 1][3]);
    amt_record("compute.tex_mip", 'B', 0, rec, rec_bytes);
    return true;
}

/* --- compute.chain: later work sees earlier work ----------------------------------------------------------------- */

/* `second` and `tsecond` read places other threads of `first` and `tfirst` wrote: all of the first must be done. */
static NSString *const g_src_chain = KSRC(
    "struct CP { uint n; uint seed; uint w; uint h; };\n"
    "kernel void first(device uint *x [[buffer(0)]], constant CP &p [[buffer(2)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid < p.n)\n"
    "        x[gid] = gid * gid + p.seed;\n"
    "}\n"
    "kernel void second(const device uint *x [[buffer(0)]], device uint *y [[buffer(1)]], constant CP &p [[buffer(2)]],\n"
    "                   uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid < p.n)\n"
    "        y[gid] = x[p.n - 1u - gid] * 3u + x[gid];\n"
    "}\n"
    "kernel void tfirst(texture2d<uint, access::write> tex [[texture(0)]], constant CP &p [[buffer(2)]],\n"
    "                   uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x < p.w && gid.y < p.h)\n"
    "        tex.write(uint4(gid.x * 7u + gid.y * 131u + p.seed, 0u, 0u, 0u), gid);\n"
    "}\n"
    "kernel void tsecond(texture2d<uint, access::read> tex [[texture(0)]], device uint *z [[buffer(1)]], constant CP &p [[buffer(2)]],\n"
    "                    uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    if (gid.x < p.w && gid.y < p.h)\n"
    "        z[gid.y * p.w + gid.x] = tex.read(uint2(p.w - 1u - gid.x, p.h - 1u - gid.y)).x + 1u;\n"
    "}\n");

/*
 * One command buffer: `first`, then `second`, as two dispatches of one pass or (two) each in a pass of its own.
 * Both see x at buffer 0 and tex at texture 0 (whichever there is), the parameters at buffer 2; `second` writes out
 * at buffer 1.
 */
static bool chain_run(struct amt *t, id<MTLComputePipelineState> first, id<MTLComputePipelineState> second, bool two,
                      id<MTLBuffer> x, id<MTLTexture> tex, id<MTLBuffer> out, const void *prm, size_t prm_len, MTLSize groups,
                      MTLSize per)
{
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MUST(cb, "compute.chain: a command buffer");
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    MUST(enc, "compute.chain: a compute encoder");

    for (int pass = 0; pass < 2; pass++) {
        if (pass == 0 || two) {
            if (pass) {
                [enc endEncoding];
                enc = [cb computeCommandEncoder];
                MUST(enc, "compute.chain: a second compute encoder");
            }
            [enc setBytes:prm length:prm_len atIndex:2];
            if (x)
                [enc setBuffer:x offset:0 atIndex:0];
            if (tex)
                [enc setTexture:tex atIndex:0];
        }
        if (pass)
            [enc setBuffer:out offset:0 atIndex:1];
        [enc setComputePipelineState:pass ? second : first];
        [enc dispatchThreadgroups:groups threadsPerThreadgroup:per];
    }
    [enc endEncoding];
    return amt_commit_wait(cb, "compute.chain");
}

/*
 * Two dispatches in one pass, and two passes in one command buffer: the second reads, from a buffer and from a
 * texture, what the first wrote.
 */
static bool compute_chain(struct amt *t)
{
    enum { N = 1024, W = 32, H = 16 };
    static uint32_t want_y[N], want_z[W * H];
    id<MTLLibrary> lib = amt_library(t, g_src_chain, "compute.chain");
    id<MTLComputePipelineState> first = amt_compute_pipeline(t, lib, @"first", "compute.chain");
    id<MTLComputePipelineState> second = amt_compute_pipeline(t, lib, @"second", "compute.chain");
    id<MTLComputePipelineState> tfirst = amt_compute_pipeline(t, lib, @"tfirst", "compute.chain");
    id<MTLComputePipelineState> tsecond = amt_compute_pipeline(t, lib, @"tsecond", "compute.chain");

    for (int two = 0; two < 2; two++) {
        const char *how = two ? "two passes of one command buffer" : "two dispatches of one pass";
        const struct { uint32_t n, seed, w, h; } cp = { N, two ? 0x20000u : 0x10000u, W, H };

        if (first && second) {
            const MTLSize per = group2d(t, first, 64, 1);
            id<MTLBuffer> x = new_buf(t, N * 4), y = new_buf(t, N * 4);

            NEED(x && y, "compute.chain: two shared buffers");
            for (uint32_t i = 0; i < N; i++)
                want_y[i] = ((N - 1 - i) * (N - 1 - i) + cp.seed) * 3 + i * i + cp.seed;
            if (chain_run(t, first, second, two, x, nil, y, &cp, sizeof(cp), MTLSizeMake(N / per.width, 1, 1), per)) {
                same_u32(y.contents, want_y, N, "compute.chain: %s, the second reads the buffer the first wrote: y[i] = "
                         "3 x[n - 1 - i] + x[i]", how);
                amt_record(two ? "compute.chain.passes.buffer" : "compute.chain.dispatches.buffer", 'B', 0, y.contents, N * 4);
            }
        }
        if (tfirst && tsecond) {
            const MTLSize per = group2d(t, tfirst, 8, 8);
            id<MTLBuffer> z = new_buf(t, W * H * 4);
            id<MTLTexture> tex = new_tex(t, MTLTextureType2D, MTLPixelFormatR32Uint, W, H, 1, 1,
                                         MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, MTLStorageModePrivate);

            NEED(z && tex, "compute.chain: a shared buffer and a %d x %d R32Uint texture", W, H);
            for (uint32_t j = 0; j < H; j++)
                for (uint32_t i = 0; i < W; i++)
                    want_z[j * W + i] = (W - 1 - i) * 7 + (H - 1 - j) * 131 + cp.seed + 1;
            if (chain_run(t, tfirst, tsecond, two, nil, tex, z, &cp, sizeof(cp), MTLSizeMake(W / per.width, H / per.height, 1), per)) {
                same_u32(z.contents, want_z, W * H, "compute.chain: %s, the second reads the texture the first wrote, mirrored", how);
                amt_record(two ? "compute.chain.passes.texture" : "compute.chain.dispatches.texture", 'B', 0, z.contents, W * H * 4);
            }
        }
    }
    return true;
}

/* --- compute.with_render ---------------------------------------------------------------------------------------- */

/*
 * A triangle that covers the target. A fragment's position is its pixel's centre: divided by the size it is the
 * centre of the same texel of a texture of that size, which a nearest sampler returns as it is; its integer part is
 * the pixel.
 */
static NSString *const g_src_render = KSRC(
    "struct VOut { float4 pos [[position]]; };\n"
    "vertex VOut cover(uint vid [[vertex_id]])\n"
    "{\n"
    "    VOut o;\n"
    "    o.pos = float4(float((vid << 1u) & 2u) * 2.0f - 1.0f, float(vid & 2u) * 2.0f - 1.0f, 0.0f, 1.0f);\n"
    "    return o;\n"
    "}\n"
    "constexpr sampler texel(coord::normalized, address::clamp_to_edge, filter::nearest);\n"
    "fragment float4 show(VOut in [[stage_in]], texture2d<float> tex [[texture(0)]])\n"
    "{\n"
    "    return tex.sample(texel, in.pos.xy / float2(tex.get_width(), tex.get_height()));\n"
    "}\n"
    "fragment float4 draw(VOut in [[stage_in]])\n"
    "{\n"
    "    uint2 q = uint2(in.pos.xy);\n"
    "    uint4 k = (q.x * 29u + q.y * 53u + uint4(0u, 71u, 142u, 213u) + 5u) & 0xffu;\n"
    "    return float4(k) / 255.0f;\n"
    "}\n"
    "kernel void paint(texture2d<float, access::write> tex [[texture(0)]], uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    uint4 k = (gid.x * 29u + gid.y * 53u + uint4(0u, 71u, 142u, 213u) + 9u) & 0xffu;\n"
    "    tex.write(float4(k) / 255.0f, gid);\n"
    "}\n"
    "kernel void pack(texture2d<float, access::read> tex [[texture(0)]], device uint *out [[buffer(0)]],\n"
    "                 uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    uint4 q = uint4(tex.read(gid) * 255.0f + 0.5f);\n"
    "    out[gid.y * tex.get_width() + gid.x] = q.x | q.y << 8u | q.z << 16u | q.w << 24u;\n"
    "}\n");

/*
 * A compute pass and a render pass in one command buffer, in both orders: a kernel paints a texture that the render
 * pass then samples, texel for pixel, into its target; and a render pass draws a picture that a kernel then reads.
 * The sizes are powers of two, so the division in `show` is exact.
 */
static bool compute_with_render(struct amt *t)
{
    enum { W = 16, H = 16 };
    static uint8_t want9[W * H * 4];
    static uint32_t want5[W * H];
    id<MTLLibrary> lib = amt_library(t, g_src_render, "compute.with_render");
    id<MTLComputePipelineState> paint = amt_compute_pipeline(t, lib, @"paint", "compute.with_render");
    id<MTLComputePipelineState> pack = amt_compute_pipeline(t, lib, @"pack", "compute.with_render");
    id<MTLRenderPipelineState> show = amt_pipeline(t, lib, @"cover", @"show", MTLPixelFormatRGBA8Unorm, nil, "compute.with_render");
    id<MTLRenderPipelineState> draw = amt_pipeline(t, lib, @"cover", @"draw", MTLPixelFormatRGBA8Unorm, nil, "compute.with_render");

    for (unsigned int y = 0; y < H; y++)
        for (unsigned int x = 0; x < W; x++) {
            uint8_t k5[4];

            for (unsigned int c = 0; c < 4; c++) {
                want9[(y * W + x) * 4 + c] = (uint8_t)pat(x, y, c, 9);
                k5[c] = (uint8_t)pat(x, y, c, 5);
            }
            want5[y * W + x] = k5[0] | (uint32_t)k5[1] << 8 | (uint32_t)k5[2] << 16 | (uint32_t)k5[3] << 24;
        }

    /* compute, then render */
    if (paint && show) {
        const MTLSize per = group2d(t, paint, 8, 8);
        id<MTLTexture> painted = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
        id<MTLTexture> shown = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget);
        NEED(painted && shown, "compute.with_render: two %d x %d RGBA8Unorm textures, one a shader writes and one a render target", W, H);

        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        MUST(cb, "compute.with_render: a command buffer");
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        MUST(enc, "compute.with_render: a compute encoder");
        [enc setComputePipelineState:paint];
        [enc setTexture:painted atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(W / per.width, H / per.height, 1) threadsPerThreadgroup:per];
        [enc endEncoding];
        id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:amt_pass(shown, 0, 0, 0, 0)];
        MUST(render, "compute.with_render: a render encoder");
        [render setRenderPipelineState:show];
        [render setFragmentTexture:painted atIndex:0];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [render endEncoding];
        if (amt_commit_wait(cb, "compute.with_render")) {
            NSData *a = amt_read(t, painted, 0, 0, 4, "compute.with_render"), *b = amt_read(t, shown, 0, 0, 4, "compute.with_render");

            if (a) {
                same_u8(a.bytes, want9, sizeof(want9), "compute.with_render: the texture a kernel painted");
                amt_record("compute.with_render.painted", 'B', 0, a.bytes, sizeof(want9));
            }
            if (b) {
                same_u8(b.bytes, want9, sizeof(want9), "compute.with_render: the target of the render pass after it, whose "
                        "fragments sample that texture");
                amt_record("compute.with_render.shown", 'B', 0, b.bytes, sizeof(want9));
            }
        }
    }

    /* render, then compute */
    if (pack && draw) {
        const MTLSize per = group2d(t, pack, 8, 8);
        id<MTLTexture> drawn = amt_texture2d(t, MTLPixelFormatRGBA8Unorm, W, H, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
        id<MTLBuffer> out = new_buf(t, W * H * 4);
        NEED(drawn && out, "compute.with_render: a %d x %d RGBA8Unorm render target a shader reads, and a buffer", W, H);

        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        MUST(cb, "compute.with_render: a second command buffer");
        id<MTLRenderCommandEncoder> render = [cb renderCommandEncoderWithDescriptor:amt_pass(drawn, 0, 0, 0, 0)];
        MUST(render, "compute.with_render: a render encoder");
        [render setRenderPipelineState:draw];
        [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [render endEncoding];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        MUST(enc, "compute.with_render: a compute encoder");
        [enc setComputePipelineState:pack];
        [enc setTexture:drawn atIndex:0];
        [enc setBuffer:out offset:0 atIndex:0];
        [enc dispatchThreadgroups:MTLSizeMake(W / per.width, H / per.height, 1) threadsPerThreadgroup:per];
        [enc endEncoding];
        if (amt_commit_wait(cb, "compute.with_render")) {
            same_u32(out.contents, want5, W * H, "compute.with_render: a kernel reads the picture the render pass before it drew");
            amt_record("compute.with_render.packed", 'B', 0, out.contents, sizeof(want5));
        }
    }
    return true;
}

/* --- compute.then_blit ------------------------------------------------------------------------------------------ */

static NSString *const g_src_blit = KSRC(
    "kernel void emit(texture2d<uint, access::write> tex [[texture(0)]], device uint *b [[buffer(0)]],\n"
    "                 uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    uint v = gid.x * 3u + gid.y * 257u + 0xc0de0000u;\n"
    "    tex.write(uint4(v, 0u, 0u, 0u), gid);\n"
    "    b[gid.y * 16u + gid.x] = ~v;\n"
    "}\n");

/* A blit pass after a compute pass copies what the kernel wrote: texture to buffer, texture to texture, buffer to buffer. */
static bool compute_then_blit(struct amt *t)
{
    enum { W = 16, H = 16, AT = 64, TAIL = 64 };
    static uint32_t want[W * H];
    static uint8_t want_d[AT + W * H * 4 + TAIL];
    id<MTLComputePipelineState> p = amt_compute_pipeline(t, amt_library(t, g_src_blit, "compute.then_blit"), @"emit", "compute.then_blit");

    if (!p)
        return false;
    id<MTLTexture> tex = amt_texture2d(t, MTLPixelFormatR32Uint, W, H, MTLTextureUsageShaderWrite);
    id<MTLTexture> copy = amt_texture2d(t, MTLPixelFormatR32Uint, W, H, MTLTextureUsageShaderRead);
    id<MTLBuffer> b = new_buf(t, W * H * 4), c = new_buf(t, W * H * 4), d = new_buf(t, sizeof(want_d));
    NEED(tex && copy && b && c && d, "compute.then_blit: two %d x %d R32Uint textures and three buffers", W, H);
    memset(d.contents, 0xee, sizeof(want_d));
    memset(want_d, 0xee, sizeof(want_d));
    for (uint32_t i = 0; i < W * H; i++) {
        const uint32_t inv = ~((i % W) * 3 + (i / W) * 257 + 0xc0de0000u);

        want[i] = ~inv;
        memcpy(want_d + AT + i * 4, &inv, 4);
    }

    const MTLSize per = group2d(t, p, 8, 8);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MUST(cb, "compute.then_blit: a command buffer");
    id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
    MUST(enc, "compute.then_blit: a compute encoder");
    [enc setComputePipelineState:p];
    [enc setTexture:tex atIndex:0];
    [enc setBuffer:b offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(W / per.width, H / per.height, 1) threadsPerThreadgroup:per];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    MUST(blit, "compute.then_blit: a blit encoder");
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                 toBuffer:c destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * H * 4];
    [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                toTexture:copy destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit copyFromBuffer:b sourceOffset:0 toBuffer:d destinationOffset:AT size:W * H * 4];
    [blit endEncoding];
    if (!amt_commit_wait(cb, "compute.then_blit"))
        return false;

    same_u32(c.contents, want, W * H, "compute.then_blit: the texture a kernel wrote, copied into a buffer by the blit pass after it");
    same_u8(d.contents, want_d, sizeof(want_d), "compute.then_blit: the buffer the kernel wrote, copied into another at offset %d, "
            "and nothing around it", AT);
    amt_record("compute.then_blit.texture_to_buffer", 'B', 0, c.contents, sizeof(want));
    amt_record("compute.then_blit.buffer_to_buffer", 'B', 0, d.contents, sizeof(want_d));
    NSData *back = amt_read(t, copy, 0, 0, 4, "compute.then_blit");
    if (back) {
        same_u32(back.bytes, want, W * H, "compute.then_blit: the texture copied into another texture by the same blit pass");
        amt_record("compute.then_blit.texture_to_texture", 'B', 0, back.bytes, sizeof(want));
    }
    return true;
}

/* --- compute.atomics -------------------------------------------------------------------------------------------- */

static NSString *const g_src_atomics = KSRC(
    "kernel void hist(device atomic_uint *bins [[buffer(0)]], uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    uint b = (gid.x * 7u + gid.y * 13u + (gid.x ^ gid.y)) & 63u;\n"
    "    atomic_fetch_add_explicit(&bins[b], 1u, memory_order_relaxed);\n"
    "    atomic_fetch_add_explicit(&bins[64], 1u, memory_order_relaxed);\n"
    "    atomic_fetch_add_explicit(&bins[65], gid.x + 3u * gid.y, memory_order_relaxed);\n"
    "}\n");

/* 1024 x 1024 threads add into 64 bins, into one counter, and their x + 3 y into one sum: no addition may be lost. */
static bool compute_atomics(struct amt *t)
{
    enum { S = 1024, BINS = 64 };
    uint32_t want[BINS + 2] = { 0 };
    id<MTLComputePipelineState> p = amt_compute_pipeline(t, amt_library(t, g_src_atomics, "compute.atomics"), @"hist", "compute.atomics");

    if (!p)
        return false;
    id<MTLBuffer> bins = new_buf(t, sizeof(want));
    NEED(bins, "compute.atomics: a shared buffer of %d counters", BINS + 2);
    for (uint32_t y = 0; y < S; y++)
        for (uint32_t x = 0; x < S; x++) {
            want[(x * 7 + y * 13 + (x ^ y)) & 63]++;
            want[BINS]++;
            want[BINS + 1] += x + 3 * y;
        }
    const MTLSize per = group2d(t, p, 16, 16);
    if (!run1(t, p, @[ bins ], nil, NULL, 0, MTLSizeMake(S / per.width, S / per.height, 1), per, "compute.atomics"))
        return false;
    const uint32_t *got = bins.contents;
    same_u32(got, want, BINS, "compute.atomics: a histogram of %d bins over %d x %d threads with atomic_fetch_add_explicit", BINS, S, S);
    CHECK(got[BINS] == want[BINS], "compute.atomics: one counter every thread adds 1 to reads %u, should be %u", got[BINS], want[BINS]);
    CHECK(got[BINS + 1] == want[BINS + 1], "compute.atomics: one sum every thread adds its x + 3 y to reads %u, should be %u",
          got[BINS + 1], want[BINS + 1]);
    amt_record("compute.atomics", 'B', 0, got, sizeof(want));
    return true;
}

/* --- compute.arith ---------------------------------------------------------------------------------------------- */

#define FK  24              /* the floats `exact` writes for a pair */
#define MK  10              /* the floats `maths` writes for a triple */

/*
 * Seven kernels, so that one a device cannot run does not take the others with it: five of integers (each reads the
 * pair a, b of its thread), two of floats.
 */
static NSString *const g_src_arith = KSRC(
    "kernel void ints(const device uint *src [[buffer(0)]], device uint *out [[buffer(1)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    uint a = src[gid * 2u], b = src[gid * 2u + 1u];\n"
    "    int sa = int(a), sb = int(b);\n"
    "    uint sh = b & 31u, bnz = b | 1u;\n"
    "    int sbnz = (sb == 0 || sb == -1) ? 3 : sb;\n"
    "    uint o = gid * 25u;\n"
    "    out[o] = a + b;\n"
    "    out[o + 1u] = a - b;\n"
    "    out[o + 2u] = a * b;\n"
    "    out[o + 3u] = a / bnz;\n"
    "    out[o + 4u] = a % bnz;\n"
    "    out[o + 5u] = uint(sa / sbnz);\n"
    "    out[o + 6u] = uint(sa % sbnz);\n"
    "    out[o + 7u] = a << sh;\n"
    "    out[o + 8u] = a >> sh;\n"
    "    out[o + 9u] = uint(sa >> sh);\n"
    "    out[o + 10u] = a & b;\n"
    "    out[o + 11u] = a | b;\n"
    "    out[o + 12u] = a ^ b;\n"
    "    out[o + 13u] = ~a;\n"
    "    out[o + 14u] = uint(-sa);\n"
    "    out[o + 15u] = min(a, b);\n"
    "    out[o + 16u] = max(a, b);\n"
    "    out[o + 17u] = uint(min(sa, sb));\n"
    "    out[o + 18u] = uint(max(sa, sb));\n"
    "    out[o + 19u] = clamp(a, 0x1000u, 0x7fff0000u);\n"
    "    out[o + 20u] = uint(clamp(sa, -100000, 100000));\n"
    "    out[o + 21u] = uint(abs(sa));\n"
    "    out[o + 22u] = (a < b ? 1u : 0u) | (sa < sb ? 2u : 0u) | (a == b ? 4u : 0u) | (a >= b ? 8u : 0u) | (sa >= sb ? 16u : 0u);\n"
    "    out[o + 23u] = select(a, b, (a & 1u) != 0u);\n"
    "    out[o + 24u] = uint(int(a << 24u) >> 24);\n"
    "}\n"
    "kernel void bits(const device uint *src [[buffer(0)]], device uint *out [[buffer(1)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    uint a = src[gid * 2u], b = src[gid * 2u + 1u];\n"
    "    uint o = gid * 6u;\n"
    "    out[o] = popcount(a);\n"
    "    out[o + 1u] = clz(a);\n"
    "    out[o + 2u] = ctz(a);\n"
    "    out[o + 3u] = mulhi(a, b);\n"
    "    out[o + 4u] = uint(mulhi(int(a), int(b)));\n"
    "    out[o + 5u] = rotate(a, b & 31u);\n"
    "}\n"
    "kernel void narrow(const device uint *src [[buffer(0)]], device uint *out [[buffer(1)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    uint a = src[gid * 2u], b = src[gid * 2u + 1u];\n"
    "    uint o = gid * 6u;\n"
    "    uchar ua = uchar(a), ub = uchar(b);\n"
    "    ushort wa = ushort(a), wb = ushort(b);\n"
    "    out[o] = uint(uchar(ua + ub));\n"
    "    out[o + 1u] = uint(uchar(ua * ub));\n"
    "    out[o + 2u] = uint(ushort(wa + wb));\n"
    "    out[o + 3u] = uint(ushort(uint(wa) * uint(wb)));\n"
    "    uchar4 va = uchar4(uchar(a), uchar(a >> 8u), uchar(a >> 16u), uchar(a >> 24u));\n"
    "    uchar4 vb = uchar4(uchar(b), uchar(b >> 8u), uchar(b >> 16u), uchar(b >> 24u));\n"
    "    uchar4 vs = va + vb, vm = va * vb;\n"
    "    out[o + 4u] = uint(vs.x) | uint(vs.y) << 8u | uint(vs.z) << 16u | uint(vs.w) << 24u;\n"
    "    out[o + 5u] = uint(vm.x) | uint(vm.y) << 8u | uint(vm.z) << 16u | uint(vm.w) << 24u;\n"
    "}\n"
    "kernel void wide(const device uint *src [[buffer(0)]], device uint *out [[buffer(1)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    uint a = src[gid * 2u], b = src[gid * 2u + 1u];\n"
    "    uint o = gid * 10u;\n"
    "    uint sh = b & 31u, bnz = b | 1u;\n"
    "    ulong la = ulong(a) << 32u | ulong(b);\n"
    "    ulong lb = (ulong(b) << 32u) + ulong(b) + ulong(a);\n"
    "    ulong lm = la * lb, ls = la + lb, ld = la / ulong(bnz);\n"
    "    long sl = long(la) >> (sh + 1u);\n"
    "    out[o] = uint(lm);\n"
    "    out[o + 1u] = uint(lm >> 32u);\n"
    "    out[o + 2u] = uint(ls);\n"
    "    out[o + 3u] = uint(ls >> 32u);\n"
    "    out[o + 4u] = uint(ld);\n"
    "    out[o + 5u] = uint(ld >> 32u);\n"
    "    out[o + 6u] = uint(la % ulong(bnz));\n"
    "    out[o + 7u] = uint(ulong(sl));\n"
    "    out[o + 8u] = uint(ulong(sl) >> 32u);\n"
    "    out[o + 9u] = (la < lb ? 1u : 0u) | (long(la) < long(lb) ? 2u : 0u);\n"
    "}\n"
    "static uint gcd_bounded(uint a, uint b)\n"
    "{\n"
    "    for (uint k = 0u; k < 32u && b != 0u; k++) {\n"
    "        uint r = a % b;\n"
    "        a = b;\n"
    "        b = r;\n"
    "    }\n"
    "    return a;\n"
    "}\n"
    "static int pick(int v, uint sel)\n"
    "{\n"
    "    int r = 0;\n"
    "    switch (sel) {\n"
    "    case 0u:\n"
    "        r = v + 1;\n"
    "        break;\n"
    "    case 1u:\n"
    "        r = v * 2;\n"
    "        break;\n"
    "    case 2u:\n"
    "    case 3u:\n"
    "        r = -v;\n"
    "        break;\n"
    "    case 4u:\n"
    "        r = v >> 1;\n"
    "        break;\n"
    "    default:\n"
    "        r = 77;\n"
    "        break;\n"
    "    }\n"
    "    return r;\n"
    "}\n"
    "kernel void flow(const device uint *src [[buffer(0)]], device uint *out [[buffer(1)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    uint a = src[gid * 2u], b = src[gid * 2u + 1u];\n"
    "    uint o = gid * 5u;\n"
    "    uint v = (a & 0xffffu) | 1u, steps = 0u;\n"
    "    for (uint k = 0u; k < 64u; k++) {\n"
    "        if (v == 1u)\n"
    "            break;\n"
    "        v = (v & 1u) != 0u ? 3u * v + 1u : v >> 1u;\n"
    "        steps++;\n"
    "    }\n"
    "    out[o] = steps;\n"
    "    out[o + 1u] = v;\n"
    "    out[o + 2u] = gcd_bounded(a & 0xffffu, b & 0xffffu);\n"
    "    out[o + 3u] = uint(pick(int(a) >> 8, a % 7u));\n"
    "    out[o + 4u] = gid;\n"
    "}\n"
    "kernel void exact(const device float *src [[buffer(0)]], device float *out [[buffer(1)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    float x = src[gid * 2u], y = src[gid * 2u + 1u];\n"
    "    uint o = gid * 24u;\n"
    "    out[o] = x + y;\n"
    "    out[o + 1u] = x - y;\n"
    "    out[o + 2u] = x * y;\n"
    "    out[o + 3u] = x * 0.5f;\n"
    "    out[o + 4u] = x / 4.0f;\n"
    "    out[o + 5u] = floor(x);\n"
    "    out[o + 6u] = ceil(x);\n"
    "    out[o + 7u] = trunc(x);\n"
    "    out[o + 8u] = round(x);\n"
    "    out[o + 9u] = rint(x);\n"
    "    out[o + 10u] = fract(x);\n"
    "    out[o + 11u] = abs(x);\n"
    "    out[o + 12u] = -x;\n"
    "    out[o + 13u] = min(x, y);\n"
    "    out[o + 14u] = max(x, y);\n"
    "    out[o + 15u] = sign(x);\n"
    "    out[o + 16u] = step(y, x);\n"
    "    out[o + 17u] = clamp(x, -10.0f, 10.0f);\n"
    "    out[o + 18u] = float(int(x));\n"
    "    out[o + 19u] = float(uint(abs(x)) + 1u);\n"
    "    out[o + 20u] = x * y + x;\n"
    "    out[o + 21u] = (x < y ? 1.0f : 0.0f) + (x == y ? 2.0f : 0.0f) + (x >= y ? 4.0f : 0.0f);\n"
    "    out[o + 22u] = float(int(x * 8.0f) & 0xff);\n"
    "    out[o + 23u] = saturate(x * 0.125f);\n"
    "}\n"
    "kernel void maths(const device float *src [[buffer(0)]], device float *out [[buffer(1)]], uint gid [[thread_position_in_grid]])\n"
    "{\n"
    "    float x = src[gid * 3u], y = src[gid * 3u + 1u], z = src[gid * 3u + 2u];\n"
    "    uint o = gid * 10u;\n"
    "    out[o] = sqrt(y);\n"
    "    out[o + 1u] = fma(x, y, z);\n"
    "    out[o + 2u] = clamp(x, -1.5f, 0.75f);\n"
    "    out[o + 3u] = mix(x, y, 0.3f);\n"
    "    out[o + 4u] = dot(float3(x, y, z), float3(y, z, x));\n"
    "    float3 n = normalize(float3(x, y, z));\n"
    "    out[o + 5u] = n.x;\n"
    "    out[o + 6u] = n.y;\n"
    "    out[o + 7u] = n.z;\n"
    "    out[o + 8u] = sin(x * 1.5f);\n"
    "    out[o + 9u] = pow(y, x);\n"
    "}\n");

/* v shifted right by n (1 to 63), the sign filling in. */
static uint64_t asr64(uint64_t v, unsigned n)
{
    return v >> n | (v >> 63 ? ~(~0ull >> n) : 0);
}

static uint32_t asr32(uint32_t v, unsigned n)
{
    return n ? v >> n | (v >> 31 ? ~(~0u >> n) : 0) : v;
}

/*
 * What the integer kernels must write for the pair a, b of thread gid: C's own arithmetic, kept clear of what C
 * leaves open (the inputs keep the kernels clear of what Metal leaves open: no division by zero, no negative of
 * the most negative int, no signed overflow).
 */
static void ints_expect(uint32_t a, uint32_t b, uint32_t gid, uint32_t *o)
{
    const int32_t sa = (int32_t)a, sb = (int32_t)b;
    const uint32_t sh = b & 31, bnz = b | 1;
    const int32_t sbnz = (sb == 0 || sb == -1) ? 3 : sb;

    o[0] = a + b;
    o[1] = a - b;
    o[2] = a * b;
    o[3] = a / bnz;
    o[4] = a % bnz;
    o[5] = (uint32_t)(sa / sbnz);
    o[6] = (uint32_t)(sa % sbnz);
    o[7] = a << sh;
    o[8] = a >> sh;
    o[9] = asr32(a, sh);
    o[10] = a & b;
    o[11] = a | b;
    o[12] = a ^ b;
    o[13] = ~a;
    o[14] = 0u - a;
    o[15] = a < b ? a : b;
    o[16] = a > b ? a : b;
    o[17] = (uint32_t)(sa < sb ? sa : sb);
    o[18] = (uint32_t)(sa > sb ? sa : sb);
    o[19] = a < 0x1000u ? 0x1000u : a > 0x7fff0000u ? 0x7fff0000u : a;
    o[20] = (uint32_t)(sa < -100000 ? -100000 : sa > 100000 ? 100000 : sa);
    o[21] = sa < 0 ? 0u - a : a;
    o[22] = (a < b ? 1u : 0u) | (sa < sb ? 2u : 0u) | (a == b ? 4u : 0u) | (a >= b ? 8u : 0u) | (sa >= sb ? 16u : 0u);
    o[23] = a & 1 ? b : a;
    o[24] = (uint32_t)(int32_t)(int8_t)(uint8_t)a;
}

static void bits_expect(uint32_t a, uint32_t b, uint32_t gid, uint32_t *o)
{
    const uint32_t sh = b & 31;

    o[0] = (uint32_t)__builtin_popcount(a);
    o[1] = a ? (uint32_t)__builtin_clz(a) : 32;         /* Metal's clz and ctz of 0 are the width */
    o[2] = a ? (uint32_t)__builtin_ctz(a) : 32;
    o[3] = (uint32_t)((uint64_t)a * b >> 32);
    o[4] = (uint32_t)((uint64_t)((int64_t)(int32_t)a * (int32_t)b) >> 32);
    o[5] = sh ? a << sh | a >> (32 - sh) : a;
}

static void narrow_expect(uint32_t a, uint32_t b, uint32_t gid, uint32_t *o)
{
    o[0] = (uint8_t)((a & 0xff) + (b & 0xff));
    o[1] = (uint8_t)((a & 0xff) * (b & 0xff));
    o[2] = (uint16_t)((a & 0xffff) + (b & 0xffff));
    o[3] = (uint16_t)((a & 0xffff) * (b & 0xffff));
    o[4] = o[5] = 0;
    for (int k = 0; k < 4; k++) {               /* four bytes at a time, each wrapping on its own */
        const uint32_t x = a >> (8 * k) & 0xff, y = b >> (8 * k) & 0xff;

        o[4] |= ((x + y) & 0xff) << (8 * k);
        o[5] |= ((x * y) & 0xff) << (8 * k);
    }
}

static void wide_expect(uint32_t a, uint32_t b, uint32_t gid, uint32_t *o)
{
    const uint32_t sh = b & 31, bnz = b | 1;
    const uint64_t la = (uint64_t)a << 32 | b, lb = ((uint64_t)b << 32) + b + a;
    const uint64_t lm = la * lb, ls = la + lb, ld = la / bnz, sl = asr64(la, sh + 1);

    o[0] = (uint32_t)lm;
    o[1] = (uint32_t)(lm >> 32);
    o[2] = (uint32_t)ls;
    o[3] = (uint32_t)(ls >> 32);
    o[4] = (uint32_t)ld;
    o[5] = (uint32_t)(ld >> 32);
    o[6] = (uint32_t)(la % bnz);
    o[7] = (uint32_t)sl;
    o[8] = (uint32_t)(sl >> 32);
    o[9] = (la < lb ? 1u : 0u) | ((int64_t)la < (int64_t)lb ? 2u : 0u);
}

static void flow_expect(uint32_t a, uint32_t b, uint32_t gid, uint32_t *o)
{
    const int32_t v8 = (int32_t)asr32(a, 8);
    uint32_t v = (a & 0xffff) | 1, steps = 0, ga = a & 0xffff, gb = b & 0xffff;
    int32_t r;

    for (uint32_t k = 0; k < 64; k++) {
        if (v == 1)
            break;
        v = v & 1 ? 3 * v + 1 : v >> 1;
        steps++;
    }
    o[0] = steps;
    o[1] = v;
    for (uint32_t k = 0; k < 32 && gb != 0; k++) {
        const uint32_t rem = ga % gb;

        ga = gb;
        gb = rem;
    }
    o[2] = ga;
    switch (a % 7) {
    case 0:
        r = v8 + 1;
        break;
    case 1:
        r = v8 * 2;
        break;
    case 2:
    case 3:
        r = -v8;
        break;
    case 4:
        r = (int32_t)asr32((uint32_t)v8, 1);
        break;
    default:
        r = 77;
        break;
    }
    o[3] = (uint32_t)r;
    o[4] = gid;
}

/* What `exact` must write for x, y, both multiples of 1/8 below 126 in size: every result is exactly representable. */
static void exact_expect(float x, float y, float *o)
{
    o[0] = x + y;
    o[1] = x - y;
    o[2] = x * y;
    o[3] = x * 0.5f;
    o[4] = x / 4.0f;
    o[5] = floorf(x);
    o[6] = ceilf(x);
    o[7] = truncf(x);
    o[8] = roundf(x);                           /* halves away from zero, as Metal's round */
    o[9] = rintf(x);                            /* halves to even, as Metal's rint */
    o[10] = x - floorf(x);
    o[11] = fabsf(x);
    o[12] = -x;
    o[13] = x < y ? x : y;
    o[14] = x > y ? x : y;
    o[15] = (float)((x > 0) - (x < 0));
    o[16] = x < y ? 0.0f : 1.0f;
    o[17] = x < -10.0f ? -10.0f : x > 10.0f ? 10.0f : x;
    o[18] = (float)(int32_t)x;
    o[19] = (float)((uint32_t)fabsf(x) + 1);
    o[20] = x * y + x;
    o[21] = (x < y ? 1.0f : 0.0f) + (x == y ? 2.0f : 0.0f) + (x >= y ? 4.0f : 0.0f);
    o[22] = (float)((int32_t)(x * 8.0f) & 0xff);
    o[23] = x * 0.125f < 0 ? 0.0f : x * 0.125f > 1 ? 1.0f : x * 0.125f;
}

/*
 * Arithmetic by value. Integers (32-bit operators; popcount, clz, ctz, mulhi, rotate; 8 and 16 bits wrapping; 64
 * bits; a loop that ends on its data, a switch, two functions): exact. Floats whose results are exactly
 * representable: equal (a zero of either sign is zero). And ten results that are not, against the same in double
 * precision, with these tolerances:
 *   sqrt, fma, clamp, mix, dot, normalize   1e-5: the inputs are chosen so that every result is below 16 in size,
 *                                           where floats are 1e-6 apart, and each is a handful of rounded steps
 *   pow                                     1e-4, for results up to 16: about 100 times the spacing there; it is the
 *                                           least accurate of them, made of a logarithm and an exponential
 *   sin                                     1e-3, for arguments between -3 and 3: the shaders are compiled with fast
 *                                           math (Metal's default), for which the Metal Shading Language
 *                                           specification bounds the absolute error of sin within -pi to pi by 0.0008
 */
static bool compute_arith(struct amt *t)
{
    enum { N = 256, IK_MOST = 25 };
    static const struct {
        const char *kernel;
        uint32_t k;                 /* the words it writes for a pair */
        void (*expect)(uint32_t a, uint32_t b, uint32_t gid, uint32_t *o);
        const char *what;
    } sets[] = {
        { "ints", 25, ints_expect, "32-bit integers: + - * / % of both signs, shifts, bits, negation, min, max, clamp, abs, "
                                   "comparisons, select" },
        { "bits", 6, bits_expect, "popcount, clz, ctz, mulhi of both signs, rotate" },
        { "narrow", 6, narrow_expect, "8 and 16 bits wrapping: uchar and ushort sums and products, and a uchar4 at a time" },
        { "wide", 10, wide_expect, "64-bit integers: product, sum, quotient, remainder, a shift with the sign, comparisons" },
        { "flow", 5, flow_expect, "a loop that ends on its data, a function with a loop, a function with a switch" },
    };
    static const uint32_t special[][2] = {
        { 0, 0 },          { 1, 1 },          { 0xffffffffu, 1 }, { 0x7fffffffu, 0xffffffffu }, { 0x80000001u, 31 },
        { 12345, 0 },      { 0, 77 },         { 0xffffffffu, 0xffffffffu }, { 27, 0x80000000u }, { 3, 7 },
        { 7, 0xfffffffeu }, { 0x10000, 0x10000 }, { 0xfffffff9u, 2 }, { 0x00ff00ffu, 0x0f0f0f0fu }, { 97, 0x7fffffffu },
    };
    static const float fspecial[][2] = {
        { 0, 0 },       { 0.5f, -0.5f }, { 2.5f, 1 },      { -2.5f, 3.5f }, { 1.5f, -1.5f }, { -0.5f, 0.5f },
        { 3.5f, 3.5f }, { -0.125f, 8 },  { 124.875f, -125 }, { -125, 125 },   { 10, -10 },     { -10.125f, 10.125f },
    };
    static uint32_t want_i[N * IK_MOST];
    static float want_f[N * FK], want_m[N * 8], want_sin[N], want_pow[N], got_m[N * 8], got_sin[N], got_pow[N];
    uint32_t seed = 2026;
    id<MTLLibrary> lib = amt_library(t, g_src_arith, "compute.arith");

    if (!lib)
        return false;
    id<MTLBuffer> in_i = new_buf(t, N * 2 * 4), in_f = new_buf(t, N * 2 * 4), in_m = new_buf(t, N * 3 * 4);
    NEED(in_i && in_f && in_m, "compute.arith: three shared buffers of inputs");

    uint32_t *ii = in_i.contents;
    float *fi = in_f.contents, *mi = in_m.contents;
    for (uint32_t i = 0; i < N; i++) {
        if (i < sizeof(special) / sizeof(special[0])) {
            ii[i * 2] = special[i][0];
            ii[i * 2 + 1] = special[i][1];
        } else {
            const uint32_t shift = i & 1 ? 0 : rnd(&seed) & 31;        /* small ones too */

            ii[i * 2] = rnd(&seed);
            ii[i * 2 + 1] = rnd(&seed) >> shift;
            if (ii[i * 2] == 0x80000000u)       /* the one int whose negative is not an int */
                ii[i * 2] = 1;
        }
        if (i < sizeof(fspecial) / sizeof(fspecial[0])) {
            fi[i * 2] = fspecial[i][0];
            fi[i * 2 + 1] = fspecial[i][1];
        } else {
            fi[i * 2] = (float)((int)(rnd(&seed) % 2001) - 1000) / 8.0f;
            fi[i * 2 + 1] = (float)((int)(rnd(&seed) % 2001) - 1000) / 8.0f;
        }
        exact_expect(fi[i * 2], fi[i * 2 + 1], want_f + i * FK);

        /* x and z between -2 and 2, y between 0.25 and 2 */
        const float x = mi[i * 3] = (float)((int)(rnd(&seed) % 4001) - 2000) / 1000.0f;
        const float y = mi[i * 3 + 1] = 0.25f + (float)(rnd(&seed) % 1751) / 1000.0f;
        const float z = mi[i * 3 + 2] = (float)((int)(rnd(&seed) % 4001) - 2000) / 1000.0f;
        const double len = sqrt((double)x * x + (double)y * y + (double)z * z);
        float *m = want_m + i * 8;

        m[0] = (float)sqrt((double)y);
        m[1] = (float)((double)x * y + z);
        m[2] = x < -1.5f ? -1.5f : x > 0.75f ? 0.75f : x;
        m[3] = (float)(x + ((double)y - x) * (double)0.3f);
        m[4] = (float)((double)x * y + (double)y * z + (double)z * x);
        m[5] = (float)(x / len);
        m[6] = (float)(y / len);
        m[7] = (float)(z / len);
        want_sin[i] = (float)sin((double)(x * 1.5f));
        want_pow[i] = (float)pow((double)y, (double)x);
    }

    for (unsigned int s = 0; s < sizeof(sets) / sizeof(sets[0]); s++) {
        const uint32_t k = sets[s].k;
        char name[64];
        id<MTLComputePipelineState> p = amt_compute_pipeline(t, lib, @(sets[s].kernel), "compute.arith");

        if (!p)
            continue;
        const MTLSize per = group2d(t, p, 64, 1);
        id<MTLBuffer> out = new_buf(t, N * k * 4);
        NEED(out, "compute.arith: a shared buffer of results");
        snprintf(name, sizeof(name), "compute.arith.%s", sets[s].kernel);
        if (!run1(t, p, @[ in_i, out ], nil, NULL, 0, MTLSizeMake(N / per.width, 1, 1), per, name))
            continue;
        const uint32_t *g = out.contents;
        size_t bad = 0, first = 0;

        for (uint32_t i = 0; i < N; i++)
            sets[s].expect(ii[i * 2], ii[i * 2 + 1], i, want_i + i * k);
        for (size_t i = 0; i < N * k; i++)
            if (g[i] != want_i[i] && !bad++)
                first = i;
        CHECK(!bad, "compute.arith: %s: %u results for each of %d pairs (%zu wrong; the first is result %zu of the pair %#x, %#x: "
              "%#x, should be %#x)", sets[s].what, k, N, bad, first % k, ii[first / k * 2], ii[first / k * 2 + 1], g[first],
              want_i[first]);
        amt_record(name, 'B', 0, g, N * k * 4);
    }

    id<MTLComputePipelineState> exact = amt_compute_pipeline(t, lib, @"exact", "compute.arith");
    if (exact) {
        const MTLSize per = group2d(t, exact, 64, 1);
        id<MTLBuffer> out = new_buf(t, N * FK * 4);
        NEED(out, "compute.arith: a shared buffer of results");
        if (run1(t, exact, @[ in_f, out ], nil, NULL, 0, MTLSizeMake(N / per.width, 1, 1), per, "compute.arith.exact")) {
            const float *g = out.contents;
            size_t bad = 0, first = 0;

            for (size_t i = 0; i < N * FK; i++)
                if (!(g[i] == want_f[i]) && !bad++)
                    first = i;
            CHECK(!bad, "compute.arith: floats whose results are exactly representable: + - *, floor, ceil, trunc, round, rint, "
                  "fract, abs, min, max, sign, step, clamp, saturate, conversions, comparisons: %d results for each of %d pairs "
                  "(%zu wrong; the first is result %zu of the pair %g, %g: %g, should be %g)", FK, N, bad, first % FK,
                  fi[first / FK * 2], fi[first / FK * 2 + 1], g[first], want_f[first]);
            amt_record("compute.arith.exact", 'F', 0, g, N * FK * 4);
        }
    }

    id<MTLComputePipelineState> maths = amt_compute_pipeline(t, lib, @"maths", "compute.arith");
    if (maths) {
        const MTLSize per = group2d(t, maths, 64, 1);
        id<MTLBuffer> out = new_buf(t, N * MK * 4);
        NEED(out, "compute.arith: a shared buffer of results");
        if (run1(t, maths, @[ in_m, out ], nil, NULL, 0, MTLSizeMake(N / per.width, 1, 1), per, "compute.arith.maths")) {
            const float *g = out.contents;

            for (int i = 0; i < N; i++) {
                memcpy(got_m + i * 8, g + i * MK, 8 * 4);
                got_sin[i] = g[i * MK + 8];
                got_pow[i] = g[i * MK + 9];
            }
            near_f32(got_m, want_m, N * 8, 1e-5f, "compute.arith: sqrt, fma, clamp, mix, dot and normalize of %d triples", N);
            near_f32(got_pow, want_pow, N, 1e-4f, "compute.arith: pow(y, x) for y from 0.25 to 2 and x from -2 to 2");
            near_f32(got_sin, want_sin, N, 1e-3f, "compute.arith: sin of arguments from -3 to 3");
            amt_record("compute.arith.maths", 'F', 1e-5, got_m, sizeof(got_m));
            amt_record("compute.arith.pow", 'F', 1e-4, got_pow, sizeof(got_pow));
            amt_record("compute.arith.sin", 'F', 1e-3, got_sin, sizeof(got_sin));
        }
    }
    return true;
}

/* --- compute.large ---------------------------------------------------------------------------------------------- */

static NSString *const g_src_large = KSRC(
    "kernel void big(texture2d<uint, access::write> tex [[texture(0)]], device uint *out [[buffer(0)]],\n"
    "                uint2 gid [[thread_position_in_grid]])\n"
    "{\n"
    "    uint h = (gid.x * 2654435761u) ^ (gid.y * 40503u + 0x9e3779b9u) ^ (gid.x << 16u | gid.y);\n"
    "    out[gid.y * 1024u + gid.x] = h;\n"
    "    tex.write(uint4(~h, 0u, 0u, 0u), gid);\n"
    "}\n");

/* 1024 x 1024 threads, each writing a word of a buffer and a texel of a texture: all 2 x 1048576 checked. */
static bool compute_large(struct amt *t)
{
    enum { S = 1024 };
    size_t bad_b = 0, bad_t = 0, first_b = 0, first_t = 0;
    id<MTLComputePipelineState> p = amt_compute_pipeline(t, amt_library(t, g_src_large, "compute.large"), @"big", "compute.large");

    if (!p)
        return false;
    id<MTLTexture> tex = amt_texture2d(t, MTLPixelFormatR32Uint, S, S, MTLTextureUsageShaderWrite);
    id<MTLBuffer> out = new_buf(t, S * S * 4);
    NEED(tex && out, "compute.large: a %d x %d R32Uint texture and a buffer of %d bytes", S, S, S * S * 4);
    const MTLSize per = group2d(t, p, 16, 16);
    if (!run1(t, p, @[ out ], @[ tex ], NULL, 0, MTLSizeMake(S / per.width, S / per.height, 1), per, "compute.large"))
        return false;
    NSData *back = amt_read(t, tex, 0, 0, 4, "compute.large");
    if (!back)
        return false;
    const uint32_t *gb = out.contents, *gt = back.bytes;
    for (uint32_t y = 0; y < S; y++)
        for (uint32_t x = 0; x < S; x++) {
            const uint32_t h = (x * 2654435761u) ^ (y * 40503u + 0x9e3779b9u) ^ (x << 16 | y);
            const size_t i = (size_t)y * S + x;

            if (gb[i] != h && !bad_b++)
                first_b = i;
            if (gt[i] != ~h && !bad_t++)
                first_t = i;
        }
    CHECK(!bad_b, "compute.large: %d x %d threads each wrote its word of a buffer (%zu wrong; the first at %zu,%zu reads %#x)", S, S,
          bad_b, first_b % S, first_b / S, gb[first_b]);
    CHECK(!bad_t, "compute.large: and its texel of a texture (%zu wrong; the first at %zu,%zu reads %#x)", bad_t, first_t % S,
          first_t / S, gt[first_t]);
    amt_record("compute.large.buffer", 'B', 0, gb, S * S * 4);
    amt_record("compute.large.texture", 'B', 0, gt, S * S * 4);
    return true;
}

/* --- compute.tgmem ---------------------------------------------------------------------------------------------- */

/*
 * Each thread puts its input into the threadgroup's memory at its index; after the barrier each sums what all the
 * threads of its threadgroup put there, and reads its neighbour's.
 */
static NSString *const g_src_tgmem = KSRC(
    "struct TP { uint w; uint n; };\n"
    "kernel void tgsum(const device uint *src [[buffer(0)]], device uint *out [[buffer(1)]], constant TP &p [[buffer(2)]],\n"
    "                  threadgroup uint *scratch [[threadgroup(0)]], uint3 gid [[thread_position_in_grid]],\n"
    "                  uint index [[thread_index_in_threadgroup]])\n"
    "{\n"
    "    uint i = gid.y * p.w + gid.x;\n"
    "    scratch[index] = src[i];\n"
    "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
    "    uint sum = 0u;\n"
    "    for (uint k = 0u; k < 64u; k++)\n"
    "        if (k < p.n)\n"
    "            sum += scratch[k];\n"
    "    out[i * 2u] = sum;\n"
    "    out[i * 2u + 1u] = scratch[(index + 1u) % p.n];\n"
    "}\n");

/* setThreadgroupMemoryLength, a threadgroup pointer and threadgroup_barrier: a sum for each threadgroup. */
static bool compute_tgmem(struct amt *t)
{
    enum { N = 1024 };
    static const struct { MTLSize groups, per; } shapes[] = {
        { { 16, 1, 1 }, { 64, 1, 1 } },
        { { 4, 4, 1 },  { 8, 8, 1 } },
    };
    static uint32_t want[N * 2];
    uint32_t seed = 31;
    id<MTLComputePipelineState> p = amt_compute_pipeline(t, amt_library(t, g_src_tgmem, "compute.tgmem"), @"tgsum", "compute.tgmem");

    if (!p)
        return false;
    for (unsigned int s = 0; s < sizeof(shapes) / sizeof(shapes[0]); s++) {
        const MTLSize per = shapes[s].per, groups = shapes[s].groups;
        const uint32_t pw = (uint32_t)per.width, ph = (uint32_t)per.height, w = (uint32_t)(groups.width * per.width);
        const uint32_t h = (uint32_t)(groups.height * per.height), n = pw * ph;
        const uint32_t tp[2] = { w, n };
        char name[64];

        snprintf(name, sizeof(name), "compute.tgmem.%ux%u_by_%ux%u", w, h, pw, ph);
        if (!group_fits(t, p, per)) {
            amt_skip("%s: the device takes no threadgroup of this size", name);
            continue;
        }
        id<MTLBuffer> src = new_buf(t, N * 4), out = new_buf(t, N * 2 * 4);
        NEED(src && out, "%s: two shared buffers", name);
        uint32_t *in = src.contents;
        for (int i = 0; i < N; i++)
            in[i] = rnd(&seed);
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                const uint32_t gx = x / pw * pw, gy = y / ph * ph;          /* the threadgroup's corner */
                const uint32_t index = (y - gy) * pw + (x - gx), next = (index + 1) % n;
                uint32_t sum = 0;

                for (uint32_t k = 0; k < n; k++)
                    sum += in[(gy + k / pw) * w + gx + k % pw];
                want[(y * w + x) * 2] = sum;
                want[(y * w + x) * 2 + 1] = in[(gy + next / pw) * w + gx + next % pw];
            }

        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        MUST(cb, "%s: a command buffer", name);
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        MUST(enc, "%s: a compute encoder", name);
        [enc setComputePipelineState:p];
        [enc setBuffer:src offset:0 atIndex:0];
        [enc setBuffer:out offset:0 atIndex:1];
        [enc setBytes:tp length:sizeof(tp) atIndex:2];
        [enc setThreadgroupMemoryLength:64 * 4 atIndex:0];
        [enc dispatchThreadgroups:groups threadsPerThreadgroup:per];
        [enc endEncoding];
        if (!amt_commit_wait(cb, name))
            continue;
        same_u32(out.contents, want, N * 2, "%s: after threadgroup_barrier every thread reads, in %d bytes of threadgroup memory, "
                 "what the %u threads of its threadgroup wrote: their sum, and its neighbour's word", name, 64 * 4, n);
        amt_record(name, 'B', 0, out.contents, N * 2 * 4);
    }
    return true;
}

/* ------------------------------------------------------------------------------------------------------------------ */

bool amt_part_compute(struct amt *t)
{
    static const struct {
        const char *name;
        bool (*run)(struct amt *t);
    } tests[] = {
        { "compute.pipeline", compute_pipeline },           { "compute.groups", compute_groups },
        { "compute.threads", compute_threads },             { "compute.indirect", compute_indirect },
        { "compute.buffers", compute_buffers },             { "compute.structs", compute_structs },
        { "compute.tex_read", compute_tex_read },           { "compute.tex_sample", compute_tex_sample },
        { "compute.tex_write", compute_tex_write },         { "compute.tex_rw", compute_tex_rw },
        { "compute.tex_array3d", compute_tex_array3d },     { "compute.tex_mip", compute_tex_mip },
        { "compute.chain", compute_chain },                 { "compute.with_render", compute_with_render },
        { "compute.then_blit", compute_then_blit },         { "compute.atomics", compute_atomics },
        { "compute.arith", compute_arith },                 { "compute.large", compute_large },
        { "compute.tgmem", compute_tgmem },
    };

    /* (a pool for each: what a test made is gone before the next begins) */
    for (unsigned int i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        if (amt_want(tests[i].name)) {
            @autoreleasepool {
                tests[i].run(t);
            }
        }
    }
    return true;
}
