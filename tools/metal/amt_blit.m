/* SPDX-License-Identifier: MIT */
/*
 * Part "blit" of tools/arcxe-metal (amt.h): the blit encoder, what the CPU reads and writes of textures and buffers,
 * the synchronization of managed resources, the handlers and the status of a command buffer, and the errors a
 * program can cause legally.
 *
 * How a copy is checked. Every texture of a test has a model: the bytes the test says each of its levels and slices
 * holds. A copy is encoded and done on the model with the same arguments, and at the end every byte of the texture
 * is read back (a blit into a shared buffer) and compared with the model: the part a copy wrote and the part it had
 * to leave alone. Buffers likewise. Nothing is expected because a device returned it.
 *
 * What Metal asks of the arguments, and every test keeps to. Each of these is what Metal's validation
 * (MTL_DEBUG_LAYER=1) says on a device of Apple's, where the whole part runs clean:
 *   - buffer to buffer and fillBuffer: offsets and sizes are multiples of 4. Apple's documentation asks that of a
 *     program on macOS; the validation of an Apple silicon Mac lets other values pass, the tests do not use them
 *   - buffer to texture and back, replaceRegion and getBytes: the offset, bytesPerRow and bytesPerImage are
 *     multiples of the size of a pixel (of a block for a compressed format, whose rectangles are whole blocks)
 *   - the two textures of a copy have one format. Also RGBA8Unorm into RGBA8Unorm_sRGB is refused; a view of the one
 *     texture in the other's format is the way (blit.t2t.srgb)
 *   - a texture the CPU reads or writes (replaceRegion, getBytes) is managed, never private
 *   - the forms of replaceRegion and getBytes without bytesPerImage take one depth plane of a 3D texture, not more
 *   - after the GPU wrote a managed resource the CPU does not touch it before a synchronize has completed; after the
 *     CPU wrote a managed buffer it says so (didModifyRange) before the GPU reads it
 *   - `contents` is never asked of a private buffer (refused; without validation an Apple silicon Mac returns a
 *     pointer all the same, which a program must not count on)
 *
 * A test that needs something the device does not give (nil from newTextureWithDescriptor:, newBufferWith...,
 * blitCommandEncoder, ...) fails a check and returns; a method the device lacks altogether raises an exception,
 * which is a failed check of that test too (RUN below). No encoder is left open on either way out.
 */
#import "amt.h"

#include <stdarg.h>
#include <sys/mman.h>
#include <unistd.h>

#define COUNT(a)        (sizeof(a) / sizeof((a)[0]))
#define ORG(x, y, z)    MTLOriginMake(x, y, z)
#define SZ(w, h, d)     MTLSizeMake(w, h, d)
#define PRIV            MTLStorageModePrivate
#define MANAGED         MTLStorageModeManaged
#define READ            MTLTextureUsageShaderRead
#define SECONDS(n)      dispatch_time(DISPATCH_TIME_NOW, (int64_t)(n) * (int64_t)NSEC_PER_SEC)

/*
 * A command buffer and a blit encoder in it (a failed check and a return if there is none); BLIT_END ends, commits
 * and waits. Between the two nothing may return: an encoder must be ended.
 */
#define BLIT_BEGIN(what) \
    id<MTLCommandBuffer> cb = [t->queue commandBuffer]; \
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder]; \
    if (!cb || !blit) { \
        amt_check(0, "%s: a command buffer and a blit encoder", what); \
        return false; \
    }
#define BLIT_END(what) \
    [blit endEncoding]; \
    if (!amt_commit_wait(cb, what)) \
        return false

/* --- bytes ---------------------------------------------------------------------------------------------------- */

/* n bytes that depend on the seed and do not repeat: no two rows, pixels or textures of a test look alike. */
static void pat(void *dst, size_t n, uint32_t seed)
{
    uint8_t *p = dst;
    uint32_t x = (seed + 1) * 2654435761u;

    if (!x)
        x = 0x2545f491u;
    for (size_t i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        p[i] = (uint8_t)(x >> 9);
    }
}

/* A check that n bytes are the n bytes expected; it says how many are not and which is the first. */
static bool expect_bytes(const void *got, const void *want, size_t n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static bool expect_bytes(const void *got, const void *want, size_t n, const char *fmt, ...)
{
    const uint8_t *g = got, *w = want;
    size_t bad = 0, first = 0;
    char msg[320];
    va_list ap;

    for (size_t i = 0; i < n; i++)
        if (g[i] != w[i] && !bad++)
            first = i;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (bad)
        amt_check(0, "%s (%zu of %zu bytes differ; the first is byte %zu: %02x, expected %02x)", msg, bad, n, first, g[first],
                  w[first]);
    else
        amt_check(1, "%s (%zu bytes)", msg, n);
    return !bad;
}

static bool all_bytes(const uint8_t *p, size_t n, uint8_t value)
{
    for (size_t i = 0; i < n; i++)
        if (p[i] != value)
            return false;
    return true;
}

/* A shared buffer filled with a pattern; nil and a failed check if there is none. */
static id<MTLBuffer> buf_shared(struct amt *t, NSUInteger length, uint32_t seed, const char *what)
{
    id<MTLBuffer> b = [t->dev newBufferWithLength:length options:MTLResourceStorageModeShared];

    if (!b || !b.contents || b.length != length) {
        amt_check(0, "%s: a shared buffer of %lu bytes", what, (unsigned long)length);
        return nil;
    }
    pat(b.contents, length, seed);
    return b;
}

/* --- a texture and its model ---------------------------------------------------------------------------------- */

struct fmt {
    MTLPixelFormat format;
    NSUInteger bpp;             /* the bytes of a pixel, or of a block of a compressed format */
    NSUInteger block;           /* 1, or the pixels along the side of a block */
    const char *name;
};

static const struct fmt F_RGBA8 = { MTLPixelFormatRGBA8Unorm, 4, 1, "rgba8" };

/* a pixel of 1, 2, 4, 8 and 16 bytes */
static const struct fmt g_sizes[] = {
    { MTLPixelFormatR8Unorm, 1, 1, "r8" },
    { MTLPixelFormatR16Uint, 2, 1, "r16ui" },
    { MTLPixelFormatRGBA8Unorm, 4, 1, "rgba8" },
    { MTLPixelFormatRGBA16Float, 8, 1, "rgba16f" },
    { MTLPixelFormatRGBA32Float, 16, 1, "rgba32f" },
};

@interface AmtBlitImage : NSObject
@property (nonatomic, strong) id<MTLTexture> tex;
@property (nonatomic) NSUInteger w, h, d, levels, slices;       /* slices: of an array, or the six faces of a cube */
@property (nonatomic) NSUInteger bpp, block;
@property (nonatomic) MTLBlitOption options;    /* which plane of a depth and stencil texture this is the model of */
@property (nonatomic) BOOL x8;                  /* 24 bits of depth in 4 bytes: the fourth byte means nothing */
@property (nonatomic, strong) NSMutableArray<NSMutableData *> *planes;
@end

@implementation AmtBlitImage
@end

static NSUInteger mip(NSUInteger v, NSUInteger level)
{
    v >>= level;
    return v ? v : 1;
}

/* the width and height of a level in pixels, or in blocks */
static NSUInteger img_bw(AmtBlitImage *im, NSUInteger level) { return (mip(im.w, level) + im.block - 1) / im.block; }
static NSUInteger img_bh(AmtBlitImage *im, NSUInteger level) { return (mip(im.h, level) + im.block - 1) / im.block; }
static size_t img_bytes(AmtBlitImage *im, NSUInteger level) { return img_bw(im, level) * img_bh(im, level) * mip(im.d, level) * im.bpp; }
static uint8_t *img_px(AmtBlitImage *im, NSUInteger level, NSUInteger slice) { return im.planes[level * im.slices + slice].mutableBytes; }

static const char *type_name(MTLTextureType type)
{
    return type == MTLTextureType2D ? "2D" : type == MTLTextureType2DArray ? "2D array" : type == MTLTextureTypeCube ? "cube" :
           type == MTLTextureType3D ? "3D" : "?";
}

/* A texture that is what was asked for; nil and a failed check if it is not. */
static id<MTLTexture> tex_make(struct amt *t, MTLTextureType type, MTLPixelFormat format, NSUInteger w, NSUInteger h, NSUInteger d,
                               NSUInteger levels, NSUInteger length, MTLStorageMode storage, MTLTextureUsage usage, const char *what)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor new];

    td.textureType = type;
    td.pixelFormat = format;
    td.width = w;
    td.height = h;
    td.depth = d;
    td.mipmapLevelCount = levels;
    td.arrayLength = length;
    td.storageMode = storage;
    td.usage = usage;
    id<MTLTexture> tex = [t->dev newTextureWithDescriptor:td];
    const bool ok = tex && tex.textureType == type && tex.pixelFormat == format && tex.width == w && tex.height == h && tex.depth == d &&
                    tex.mipmapLevelCount == levels && tex.arrayLength == length && tex.storageMode == storage;

    amt_check(ok, "%s: a %s texture of format %lu, %lu x %lu x %lu, %lu level(s), array of %lu, storage mode %lu", what, type_name(type),
              (unsigned long)format, (unsigned long)w, (unsigned long)h, (unsigned long)d, (unsigned long)levels, (unsigned long)length,
              (unsigned long)storage);
    return ok ? tex : nil;
}

/* The model of a texture: every level and slice filled with a pattern of its own. */
static AmtBlitImage *img_model(id<MTLTexture> tex, NSUInteger bpp, NSUInteger block, MTLBlitOption options, uint32_t seed)
{
    AmtBlitImage *im = [AmtBlitImage new];

    im.tex = tex;
    im.w = tex.width;
    im.h = tex.height;
    im.d = tex.depth;
    im.levels = tex.mipmapLevelCount;
    im.slices = tex.textureType == MTLTextureTypeCube ? 6 : tex.textureType == MTLTextureType3D ? 1 : tex.arrayLength;
    im.bpp = bpp;
    im.block = block;
    im.options = options;
    im.planes = [NSMutableArray array];
    for (NSUInteger level = 0; level < im.levels; level++) {
        for (NSUInteger slice = 0; slice < im.slices; slice++) {
            NSMutableData *plane = [NSMutableData dataWithLength:img_bytes(im, level)];

            pat(plane.mutableBytes, plane.length, seed * 1009u + (uint32_t)(level * 31 + slice));
            [im.planes addObject:plane];
        }
    }
    return im;
}

/* The model into the texture: one blit from a shared buffer for each level and slice, rows tightly packed. */
static bool img_upload(struct amt *t, AmtBlitImage *im, const char *what)
{
    size_t total = 0, off = 0;

    for (NSUInteger level = 0; level < im.levels; level++)
        total += img_bytes(im, level) * im.slices;
    id<MTLBuffer> buf = buf_shared(t, total, 0, what);
    if (!buf)
        return false;
    BLIT_BEGIN(what);
    for (NSUInteger level = 0; level < im.levels; level++) {
        const NSUInteger bpr = img_bw(im, level) * im.bpp, bpi = bpr * img_bh(im, level);
        const MTLSize size = SZ(mip(im.w, level), mip(im.h, level), mip(im.d, level));

        for (NSUInteger slice = 0; slice < im.slices; slice++) {
            memcpy((uint8_t *)buf.contents + off, img_px(im, level, slice), img_bytes(im, level));
            if (im.options)
                [blit copyFromBuffer:buf sourceOffset:off sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:size
                           toTexture:im.tex destinationSlice:slice destinationLevel:level destinationOrigin:ORG(0, 0, 0)
                             options:im.options];
            else
                [blit copyFromBuffer:buf sourceOffset:off sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:size
                           toTexture:im.tex destinationSlice:slice destinationLevel:level destinationOrigin:ORG(0, 0, 0)];
            off += img_bytes(im, level);
        }
    }
    BLIT_END(what);
    return true;
}

/* A texture with its model; with `upload` the texture holds what the model says, without it the test fills both. */
static AmtBlitImage *img_make(struct amt *t, MTLTextureType type, const struct fmt *f, NSUInteger w, NSUInteger h, NSUInteger d,
                              NSUInteger levels, NSUInteger length, MTLStorageMode storage, MTLTextureUsage usage, uint32_t seed,
                              bool upload, const char *what)
{
    id<MTLTexture> tex = tex_make(t, type, f->format, w, h, d, levels, length, storage, usage, what);

    if (!tex)
        return nil;
    AmtBlitImage *im = img_model(tex, f->bpp, f->block, MTLBlitOptionNone, seed);
    if (upload && !img_upload(t, im, what))
        return nil;
    return im;
}

/* Every level and slice of the texture, one after the other, read back by one blit each into one shared buffer. */
static NSMutableData *img_read(struct amt *t, AmtBlitImage *im, const char *what)
{
    size_t total = 0, off = 0;

    for (NSUInteger level = 0; level < im.levels; level++)
        total += img_bytes(im, level) * im.slices;
    id<MTLBuffer> buf = buf_shared(t, total, 0, what);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = buf ? [cb blitCommandEncoder] : nil;

    if (!blit) {
        amt_check(0, "%s: a buffer and a blit encoder to read the texture back", what);
        return nil;
    }
    memset(buf.contents, 0x5a, total);
    for (NSUInteger level = 0; level < im.levels; level++) {
        const NSUInteger bpr = img_bw(im, level) * im.bpp, bpi = bpr * img_bh(im, level);
        const MTLSize size = SZ(mip(im.w, level), mip(im.h, level), mip(im.d, level));

        for (NSUInteger slice = 0; slice < im.slices; slice++) {
            if (im.options)
                [blit copyFromTexture:im.tex sourceSlice:slice sourceLevel:level sourceOrigin:ORG(0, 0, 0) sourceSize:size
                             toBuffer:buf destinationOffset:off destinationBytesPerRow:bpr destinationBytesPerImage:bpi
                              options:im.options];
            else
                [blit copyFromTexture:im.tex sourceSlice:slice sourceLevel:level sourceOrigin:ORG(0, 0, 0) sourceSize:size
                             toBuffer:buf destinationOffset:off destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
            off += img_bytes(im, level);
        }
    }
    [blit endEncoding];
    if (!amt_commit_wait(cb, what))
        return nil;
    NSMutableData *data = [NSMutableData dataWithBytes:buf.contents length:total];
    if (im.x8)
        for (size_t i = 3; i < total; i += 4)
            ((uint8_t *)data.mutableBytes)[i] = 0;
    return data;
}

/*
 * One check: every byte of every level and slice of the texture, as the GPU returns it, is the model's. With a name
 * the bytes are recorded under it.
 */
static bool img_verify(struct amt *t, AmtBlitImage *im, const char *record, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static bool img_verify(struct amt *t, AmtBlitImage *im, const char *record, const char *fmt, ...)
{
    size_t bad = 0, total = 0, off = 0, at = 0;
    NSUInteger bad_level = 0, bad_slice = 0;
    unsigned int got_byte = 0, want_byte = 0;
    char msg[320];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    NSMutableData *data = img_read(t, im, msg);
    if (!data)
        return false;
    const uint8_t *got = data.bytes;
    for (NSUInteger level = 0; level < im.levels; level++) {
        for (NSUInteger slice = 0; slice < im.slices; slice++) {
            const uint8_t *want = img_px(im, level, slice);
            const size_t n = img_bytes(im, level);

            for (size_t i = 0; i < n; i++) {
                if (got[off + i] != want[i] && !bad++) {
                    bad_level = level;
                    bad_slice = slice;
                    at = i;
                    got_byte = got[off + i];
                    want_byte = want[i];
                }
            }
            off += n;
            total += n;
        }
    }
    if (bad)
        amt_check(0, "%s (%zu of %zu bytes differ; the first is byte %zu of level %lu, slice %lu: %02x, expected %02x)", msg, bad, total,
                  at, (unsigned long)bad_level, (unsigned long)bad_slice, got_byte, want_byte);
    else
        amt_check(1, "%s (%zu bytes in %lu level(s) of %lu slice(s))", msg, total, (unsigned long)im.levels, (unsigned long)im.slices);
    if (record)
        amt_record(record, 'B', 0, got, total);
    return !bad;
}

/* texture to texture: the copy, and the same copy on the models */
static void copy_tt(id<MTLBlitCommandEncoder> blit, AmtBlitImage *src, NSUInteger ss, NSUInteger sl, MTLOrigin so, MTLSize size,
                    AmtBlitImage *dst, NSUInteger ds, NSUInteger dl, MTLOrigin org)
{
    const NSUInteger k = src.block, bpp = src.bpp;
    const NSUInteger sbw = img_bw(src, sl), sbh = img_bh(src, sl), dbw = img_bw(dst, dl), dbh = img_bh(dst, dl);
    const NSUInteger cw = (size.width + k - 1) / k, ch = (size.height + k - 1) / k;
    const uint8_t *s = img_px(src, sl, ss);
    uint8_t *d = img_px(dst, dl, ds);

    [blit copyFromTexture:src.tex sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:size
                toTexture:dst.tex destinationSlice:ds destinationLevel:dl destinationOrigin:org];
    for (NSUInteger z = 0; z < size.depth; z++)
        for (NSUInteger y = 0; y < ch; y++)
            memmove(d + (((org.z + z) * dbh + org.y / k + y) * dbw + org.x / k) * bpp,
                    s + (((so.z + z) * sbh + so.y / k + y) * sbw + so.x / k) * bpp, cw * bpp);
}

/* whole levels and slices on the models, as the two short forms of the texture copy move them */
static void model_copy_levels(AmtBlitImage *src, NSUInteger ss, NSUInteger sl, AmtBlitImage *dst, NSUInteger ds, NSUInteger dl,
                              NSUInteger slices, NSUInteger levels)
{
    for (NSUInteger l = 0; l < levels; l++)
        for (NSUInteger s = 0; s < slices; s++)
            memcpy(img_px(dst, dl + l, ds + s), img_px(src, sl + l, ss + s), img_bytes(src, sl + l));
}

/*
 * buffer to texture, and the same on the model: `size` pixels to `org` of a level and slice, from rows `bpr` bytes
 * apart and images `bpi` bytes apart that begin `offset` bytes into the buffer. What lies between the rows is not
 * the texture's.
 */
static void copy_bt(id<MTLBlitCommandEncoder> blit, id<MTLBuffer> buf, NSUInteger offset, NSUInteger bpr, NSUInteger bpi, MTLSize size,
                    AmtBlitImage *im, NSUInteger slice, NSUInteger level, MTLOrigin org)
{
    const NSUInteger k = im.block, bpp = im.bpp, bw = img_bw(im, level), bh = img_bh(im, level);
    const NSUInteger cw = (size.width + k - 1) / k, ch = (size.height + k - 1) / k;
    const uint8_t *s = (const uint8_t *)buf.contents + offset;
    uint8_t *d = img_px(im, level, slice);

    if (im.options)
        [blit copyFromBuffer:buf sourceOffset:offset sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:size
                   toTexture:im.tex destinationSlice:slice destinationLevel:level destinationOrigin:org options:im.options];
    else
        [blit copyFromBuffer:buf sourceOffset:offset sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:size
                   toTexture:im.tex destinationSlice:slice destinationLevel:level destinationOrigin:org];
    for (NSUInteger z = 0; z < size.depth; z++)
        for (NSUInteger y = 0; y < ch; y++)
            memcpy(d + (((org.z + z) * bh + org.y / k + y) * bw + org.x / k) * bpp, s + z * bpi + y * bpr, cw * bpp);
}

/*
 * texture to buffer, and the same on `want`, the bytes the buffer should hold afterwards: the pixels of the rows,
 * and between the rows what was there before.
 */
static void copy_tb(id<MTLBlitCommandEncoder> blit, AmtBlitImage *im, NSUInteger slice, NSUInteger level, MTLOrigin org, MTLSize size,
                    id<MTLBuffer> buf, NSUInteger offset, NSUInteger bpr, NSUInteger bpi, uint8_t *want)
{
    const NSUInteger k = im.block, bpp = im.bpp, bw = img_bw(im, level), bh = img_bh(im, level);
    const NSUInteger cw = (size.width + k - 1) / k, ch = (size.height + k - 1) / k;
    const uint8_t *s = img_px(im, level, slice);

    if (im.options)
        [blit copyFromTexture:im.tex sourceSlice:slice sourceLevel:level sourceOrigin:org sourceSize:size
                     toBuffer:buf destinationOffset:offset destinationBytesPerRow:bpr destinationBytesPerImage:bpi options:im.options];
    else
        [blit copyFromTexture:im.tex sourceSlice:slice sourceLevel:level sourceOrigin:org sourceSize:size
                     toBuffer:buf destinationOffset:offset destinationBytesPerRow:bpr destinationBytesPerImage:bpi];
    for (NSUInteger z = 0; z < size.depth; z++)
        for (NSUInteger y = 0; y < ch; y++)
            memcpy(want + offset + z * bpi + y * bpr, s + (((org.z + z) * bh + org.y / k + y) * bw + org.x / k) * bpp, cw * bpp);
}

/* --- 1. texture to texture ------------------------------------------------------------------------------------ */

/* Rectangles with offsets, in a format of each pixel size. */
static bool t2t_rect(struct amt *t, const struct fmt *f, const char *what)
{
    const uint32_t seed = 100 + (uint32_t)f->bpp * 3;
    AmtBlitImage *src = img_make(t, MTLTextureType2D, f, 16, 12, 1, 1, 1, PRIV, READ, seed, true, what);
    AmtBlitImage *dst = img_make(t, MTLTextureType2D, f, 20, 16, 1, 1, 1, PRIV, READ, seed + 1, true, what);
    AmtBlitImage *twin = img_make(t, MTLTextureType2D, f, 16, 12, 1, 1, 1, PRIV, READ, seed + 2, true, what);
    char name[96];

    if (!src || !dst || !twin)
        return false;
    BLIT_BEGIN(what);
    copy_tt(blit, src, 0, 0, ORG(3, 2, 0), SZ(7, 5, 1), dst, 0, 0, ORG(9, 10, 0));      /* a rectangle inside */
    copy_tt(blit, src, 0, 0, ORG(0, 0, 0), SZ(1, 1, 1), dst, 0, 0, ORG(19, 15, 0));     /* one pixel into the last corner */
    copy_tt(blit, src, 0, 0, ORG(0, 11, 0), SZ(16, 1, 1), dst, 0, 0, ORG(2, 0, 0));     /* the last row */
    copy_tt(blit, src, 0, 0, ORG(15, 0, 0), SZ(1, 12, 1), dst, 0, 0, ORG(0, 4, 0));     /* the last column */
    copy_tt(blit, src, 0, 0, ORG(8, 4, 0), SZ(4, 4, 1), dst, 0, 0, ORG(13, 12, 0));     /* over a part of the first */
    copy_tt(blit, src, 0, 0, ORG(0, 0, 0), SZ(16, 12, 1), twin, 0, 0, ORG(0, 0, 0));    /* all of it */
    BLIT_END(what);
    snprintf(name, sizeof(name), "%s.dst", what);
    img_verify(t, dst, name, "%s: five rectangles copied into a %s texture, the rest of it untouched", what, f->name);
    snprintf(name, sizeof(name), "%s.twin", what);
    img_verify(t, twin, name, "%s: a texture copied whole with an origin and a size", what);
    img_verify(t, src, NULL, "%s: the source is as it was", what);
    return true;
}

static bool blit_t2t_mips(struct amt *t)
{
    const char *what = "blit.t2t.mips";
    AmtBlitImage *src = img_make(t, MTLTextureType2D, &F_RGBA8, 32, 32, 1, 6, 1, PRIV, READ, 11, true, what);
    AmtBlitImage *dst = img_make(t, MTLTextureType2D, &F_RGBA8, 16, 16, 1, 5, 1, PRIV, READ, 12, true, what);

    if (!src || !dst)
        return false;
    BLIT_BEGIN(what);
    copy_tt(blit, src, 0, 1, ORG(4, 4, 0), SZ(8, 8, 1), dst, 0, 0, ORG(8, 0, 0));       /* level 1 into level 0 */
    copy_tt(blit, src, 0, 0, ORG(10, 20, 0), SZ(4, 4, 1), dst, 0, 2, ORG(0, 0, 0));     /* a part of level 0 fills level 2 */
    copy_tt(blit, src, 0, 3, ORG(0, 0, 0), SZ(4, 4, 1), dst, 0, 1, ORG(4, 4, 0));       /* all of level 3 into level 1 */
    copy_tt(blit, src, 0, 4, ORG(0, 0, 0), SZ(2, 2, 1), dst, 0, 3, ORG(0, 0, 0));
    copy_tt(blit, src, 0, 5, ORG(0, 0, 0), SZ(1, 1, 1), dst, 0, 4, ORG(0, 0, 0));       /* the 1 x 1 levels */
    copy_tt(blit, dst, 0, 1, ORG(0, 0, 0), SZ(3, 2, 1), dst, 0, 0, ORG(1, 13, 0));      /* from one level of a texture to another of it */
    BLIT_END(what);
    img_verify(t, dst, "blit.t2t.mips", "%s: copies between mip levels, every level of the destination", what);
    img_verify(t, src, NULL, "%s: the source is as it was", what);
    return true;
}

static bool blit_t2t_array(struct amt *t)
{
    const char *what = "blit.t2t.array";
    AmtBlitImage *src = img_make(t, MTLTextureType2DArray, &F_RGBA8, 8, 8, 1, 2, 5, PRIV, READ, 21, true, what);
    AmtBlitImage *dst = img_make(t, MTLTextureType2DArray, &F_RGBA8, 8, 8, 1, 2, 3, PRIV, READ, 22, true, what);
    AmtBlitImage *in = img_make(t, MTLTextureType2D, &F_RGBA8, 8, 8, 1, 1, 1, PRIV, READ, 23, true, what);
    AmtBlitImage *out = img_make(t, MTLTextureType2D, &F_RGBA8, 8, 8, 1, 1, 1, PRIV, READ, 24, true, what);

    if (!src || !dst || !in || !out)
        return false;
    BLIT_BEGIN(what);
    copy_tt(blit, src, 4, 0, ORG(0, 0, 0), SZ(8, 8, 1), dst, 0, 0, ORG(0, 0, 0));       /* a whole slice */
    copy_tt(blit, src, 1, 0, ORG(2, 2, 0), SZ(4, 4, 1), dst, 2, 0, ORG(4, 0, 0));
    copy_tt(blit, src, 3, 1, ORG(0, 0, 0), SZ(4, 4, 1), dst, 1, 1, ORG(0, 0, 0));       /* a whole level of a slice */
    copy_tt(blit, src, 0, 1, ORG(1, 1, 0), SZ(2, 2, 1), dst, 2, 0, ORG(0, 6, 0));       /* level 1 of a slice into level 0 of another */
    copy_tt(blit, dst, 0, 0, ORG(0, 0, 0), SZ(4, 4, 1), dst, 1, 0, ORG(4, 4, 0));       /* between two slices of one texture */
    copy_tt(blit, in, 0, 0, ORG(0, 0, 0), SZ(8, 2, 1), dst, 2, 0, ORG(0, 2, 0));        /* a 2D texture into a slice */
    copy_tt(blit, src, 2, 0, ORG(0, 0, 0), SZ(8, 8, 1), out, 0, 0, ORG(0, 0, 0));       /* a slice into a 2D texture */
    BLIT_END(what);
    img_verify(t, dst, "blit.t2t.array", "%s: copies between the slices of arrays, every slice and level of the destination", what);
    img_verify(t, out, "blit.t2t.array.2d", "%s: a slice copied into a 2D texture", what);
    img_verify(t, src, NULL, "%s: the source is as it was", what);
    return true;
}

static bool blit_t2t_cube(struct amt *t)
{
    const char *what = "blit.t2t.cube";
    AmtBlitImage *src = img_make(t, MTLTextureTypeCube, &F_RGBA8, 8, 8, 1, 2, 1, PRIV, READ, 31, true, what);
    AmtBlitImage *dst = img_make(t, MTLTextureTypeCube, &F_RGBA8, 8, 8, 1, 2, 1, PRIV, READ, 32, true, what);
    AmtBlitImage *in = img_make(t, MTLTextureType2D, &F_RGBA8, 8, 8, 1, 1, 1, PRIV, READ, 33, true, what);
    AmtBlitImage *out = img_make(t, MTLTextureType2D, &F_RGBA8, 8, 8, 1, 1, 1, PRIV, READ, 34, true, what);

    if (!src || !dst || !in || !out)
        return false;
    BLIT_BEGIN(what);
    for (NSUInteger f = 0; f < 6; f++)                                                  /* each face into another face */
        copy_tt(blit, src, f, 0, ORG(f, 0, 0), SZ(8 - f, 4, 1), dst, 5 - f, 0, ORG(0, 4, 0));
    copy_tt(blit, src, 2, 1, ORG(0, 0, 0), SZ(4, 4, 1), dst, 3, 1, ORG(0, 0, 0));       /* level 1 of a face */
    copy_tt(blit, dst, 0, 0, ORG(0, 4, 0), SZ(4, 4, 1), dst, 1, 0, ORG(2, 0, 0));       /* between two faces of one cube */
    copy_tt(blit, in, 0, 0, ORG(0, 0, 0), SZ(3, 3, 1), dst, 4, 0, ORG(5, 0, 0));        /* a 2D texture into a face */
    copy_tt(blit, src, 5, 0, ORG(0, 0, 0), SZ(8, 8, 1), out, 0, 0, ORG(0, 0, 0));       /* a face into a 2D texture */
    BLIT_END(what);
    img_verify(t, dst, "blit.t2t.cube", "%s: copies between the faces of cubes, every face and level of the destination", what);
    img_verify(t, out, "blit.t2t.cube.2d", "%s: a face copied into a 2D texture", what);
    img_verify(t, src, NULL, "%s: the source is as it was", what);
    return true;
}

static bool blit_t2t_3d(struct amt *t)
{
    const char *what = "blit.t2t.3d";
    AmtBlitImage *src = img_make(t, MTLTextureType3D, &F_RGBA8, 8, 8, 8, 2, 1, PRIV, READ, 41, true, what);
    AmtBlitImage *dst = img_make(t, MTLTextureType3D, &F_RGBA8, 8, 8, 4, 1, 1, PRIV, READ, 42, true, what);
    AmtBlitImage *in = img_make(t, MTLTextureType2D, &F_RGBA8, 8, 8, 1, 1, 1, PRIV, READ, 43, true, what);
    AmtBlitImage *out = img_make(t, MTLTextureType2D, &F_RGBA8, 8, 8, 1, 1, 1, PRIV, READ, 44, true, what);

    if (!src || !dst || !in || !out)
        return false;
    BLIT_BEGIN(what);
    copy_tt(blit, src, 0, 0, ORG(1, 1, 2), SZ(6, 6, 3), dst, 0, 0, ORG(2, 0, 1));       /* three planes in one copy */
    copy_tt(blit, src, 0, 1, ORG(0, 0, 3), SZ(4, 4, 1), dst, 0, 0, ORG(0, 4, 0));       /* a plane of level 1 into plane 0 */
    copy_tt(blit, in, 0, 0, ORG(0, 0, 0), SZ(4, 2, 1), dst, 0, 0, ORG(4, 6, 3));        /* a 2D texture into a plane */
    copy_tt(blit, src, 0, 0, ORG(0, 0, 7), SZ(8, 8, 1), out, 0, 0, ORG(0, 0, 0));       /* a plane into a 2D texture */
    copy_tt(blit, src, 0, 0, ORG(0, 0, 0), SZ(2, 2, 2), dst, 0, 0, ORG(0, 6, 1));       /* two planes of a small box */
    copy_tt(blit, dst, 0, 0, ORG(2, 0, 1), SZ(4, 3, 1), dst, 0, 0, ORG(4, 0, 0));       /* from one plane of a texture to another of it */
    BLIT_END(what);
    img_verify(t, dst, "blit.t2t.3d", "%s: copies between the depth planes of 3D textures, every plane of the destination", what);
    img_verify(t, out, "blit.t2t.3d.2d", "%s: a depth plane copied into a 2D texture", what);
    img_verify(t, src, NULL, "%s: the source is as it was", what);
    return true;
}

/*
 * A format and its sRGB form. Metal's validation refuses a copy between two textures of different formats, also
 * between RGBA8Unorm and RGBA8Unorm_sRGB; the way Metal has for it is a view of the one texture in the other's
 * format (newTextureViewWithPixelFormat:), which is then a texture of the same format as the other. The bytes are
 * moved as they are: nothing is converted.
 */
static AmtBlitImage *img_view(AmtBlitImage *im, MTLPixelFormat format, const char *what)
{
    id<MTLTexture> tex = [im.tex newTextureViewWithPixelFormat:format];
    AmtBlitImage *view = [AmtBlitImage new];
    const bool ok = tex && tex.pixelFormat == format && tex.width == im.w && tex.height == im.h;

    amt_check(ok, "%s: a view of the texture in format %lu", what, (unsigned long)format);
    if (!ok)
        return nil;
    view.tex = tex;
    view.w = im.w;
    view.h = im.h;
    view.d = im.d;
    view.levels = im.levels;
    view.slices = im.slices;
    view.bpp = im.bpp;
    view.block = im.block;
    view.planes = im.planes;        /* the same bytes: a view has no storage of its own */
    return view;
}

static bool blit_t2t_srgb(struct amt *t)
{
    static const struct fmt lin = { MTLPixelFormatRGBA8Unorm, 4, 1, "rgba8" }, srgb = { MTLPixelFormatRGBA8Unorm_sRGB, 4, 1, "rgba8 sRGB" };
    static const struct fmt blin = { MTLPixelFormatBGRA8Unorm, 4, 1, "bgra8" }, bsrgb = { MTLPixelFormatBGRA8Unorm_sRGB, 4, 1, "bgra8 sRGB" };
    const char *what = "blit.t2t.srgb";
    const MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    AmtBlitImage *a = img_make(t, MTLTextureType2D, &lin, 16, 16, 1, 1, 1, PRIV, usage, 51, true, what);
    AmtBlitImage *b = img_make(t, MTLTextureType2D, &srgb, 16, 16, 1, 1, 1, PRIV, usage, 52, true, what);
    AmtBlitImage *c = img_make(t, MTLTextureType2D, &blin, 16, 16, 1, 1, 1, PRIV, usage, 53, true, what);
    AmtBlitImage *d = img_make(t, MTLTextureType2D, &bsrgb, 16, 16, 1, 1, 1, PRIV, usage, 54, true, what);

    if (!a || !b || !c || !d)
        return false;
    AmtBlitImage *a_srgb = img_view(a, MTLPixelFormatRGBA8Unorm_sRGB, what), *b_lin = img_view(b, MTLPixelFormatRGBA8Unorm, what);
    AmtBlitImage *c_srgb = img_view(c, MTLPixelFormatBGRA8Unorm_sRGB, what);
    if (!a_srgb || !b_lin || !c_srgb)
        return false;
    BLIT_BEGIN(what);
    copy_tt(blit, a_srgb, 0, 0, ORG(0, 0, 0), SZ(10, 8, 1), b, 0, 0, ORG(6, 0, 0));     /* RGBA8, seen as sRGB, into the sRGB texture */
    copy_tt(blit, a, 0, 0, ORG(2, 8, 0), SZ(9, 8, 1), b_lin, 0, 0, ORG(0, 8, 0));       /* RGBA8 into the sRGB texture seen as RGBA8 */
    copy_tt(blit, b, 0, 0, ORG(0, 0, 0), SZ(6, 8, 1), a_srgb, 0, 0, ORG(10, 0, 0));     /* and back, into the view */
    copy_tt(blit, c_srgb, 0, 0, ORG(4, 4, 0), SZ(8, 8, 1), d, 0, 0, ORG(0, 0, 0));      /* BGRA8 into its sRGB form */
    BLIT_END(what);
    img_verify(t, b, "blit.t2t.srgb.to", "%s: RGBA8Unorm copied into RGBA8Unorm_sRGB through a view of either, byte for byte", what);
    img_verify(t, a, "blit.t2t.srgb.from", "%s: RGBA8Unorm_sRGB copied into a view of RGBA8Unorm: the texture itself has the bytes", what);
    img_verify(t, d, "blit.t2t.srgb.bgra", "%s: BGRA8Unorm copied into BGRA8Unorm_sRGB, byte for byte", what);
    return true;
}

/*
 * copyFromTexture:toTexture: copies "as many whole surfaces as possible" (MTLBlitCommandEncoder.h): from the level
 * of the one texture that has the size of the other's level 0, as many levels and as many slices as both have. The
 * six faces of a cube are six surfaces.
 */
static bool blit_t2t_whole(struct amt *t)
{
    const char *what = "blit.t2t.whole";
    /* two of one shape */
    AmtBlitImage *a = img_make(t, MTLTextureType2DArray, &F_RGBA8, 16, 8, 1, 3, 4, PRIV, READ, 61, true, what);
    AmtBlitImage *b = img_make(t, MTLTextureType2DArray, &F_RGBA8, 16, 8, 1, 3, 4, PRIV, READ, 62, true, what);
    /* the destination's level 0 is the source's level 1; it has fewer levels and fewer slices */
    AmtBlitImage *big = img_make(t, MTLTextureType2DArray, &F_RGBA8, 32, 32, 1, 6, 4, PRIV, READ, 63, true, what);
    AmtBlitImage *small = img_make(t, MTLTextureType2DArray, &F_RGBA8, 16, 16, 1, 3, 3, PRIV, READ, 64, true, what);
    /* the source's level 0 is the destination's level 2 */
    AmtBlitImage *tiny = img_make(t, MTLTextureType2DArray, &F_RGBA8, 8, 8, 1, 2, 2, PRIV, READ, 65, true, what);
    AmtBlitImage *wide = img_make(t, MTLTextureType2DArray, &F_RGBA8, 32, 32, 1, 6, 4, PRIV, READ, 66, true, what);
    /* a 3D texture: every depth plane of every level */
    AmtBlitImage *va = img_make(t, MTLTextureType3D, &F_RGBA8, 8, 8, 4, 3, 1, PRIV, READ, 67, true, what);
    AmtBlitImage *vb = img_make(t, MTLTextureType3D, &F_RGBA8, 8, 8, 4, 3, 1, PRIV, READ, 68, true, what);
    /* a cube: its six faces are its surfaces */
    AmtBlitImage *ca = img_make(t, MTLTextureTypeCube, &F_RGBA8, 8, 8, 1, 2, 1, PRIV, READ, 69, true, what);
    AmtBlitImage *cb2 = img_make(t, MTLTextureTypeCube, &F_RGBA8, 8, 8, 1, 2, 1, PRIV, READ, 70, true, what);

    if (!a || !b || !big || !small || !tiny || !wide || !va || !vb || !ca || !cb2)
        return false;
    BLIT_BEGIN(what);
    [blit copyFromTexture:a.tex toTexture:b.tex];
    model_copy_levels(a, 0, 0, b, 0, 0, 4, 3);
    [blit copyFromTexture:big.tex toTexture:small.tex];
    model_copy_levels(big, 0, 1, small, 0, 0, 3, 3);            /* levels: min(6 - 1, 3 - 0); slices: min(4, 3) */
    [blit copyFromTexture:tiny.tex toTexture:wide.tex];
    model_copy_levels(tiny, 0, 0, wide, 0, 2, 2, 2);            /* levels: min(2 - 0, 6 - 2); slices: min(2, 4) */
    [blit copyFromTexture:va.tex toTexture:vb.tex];
    model_copy_levels(va, 0, 0, vb, 0, 0, 1, 3);
    [blit copyFromTexture:ca.tex toTexture:cb2.tex];
    model_copy_levels(ca, 0, 0, cb2, 0, 0, 6, 2);
    BLIT_END(what);
    img_verify(t, b, "blit.t2t.whole.same", "%s: a texture copied into one of the same shape: every level and slice", what);
    img_verify(t, small, "blit.t2t.whole.smaller", "%s: levels 1 to 3 of slices 0 to 2 copied into a texture whose level 0 is the "
               "source's level 1", what);
    img_verify(t, wide, "blit.t2t.whole.larger", "%s: both levels of both slices copied into levels 2 and 3 of a larger texture, "
               "the rest of it untouched", what);
    img_verify(t, vb, "blit.t2t.whole.3d", "%s: a 3D texture copied whole: every plane of every level", what);
    img_verify(t, cb2, "blit.t2t.whole.cube", "%s: a cube copied whole: every face of both levels", what);
    img_verify(t, big, NULL, "%s: a source is as it was", what);
    return true;
}

/* copyFromTexture:sourceSlice:sourceLevel:toTexture:destinationSlice:destinationLevel:sliceCount:levelCount: */
static bool blit_t2t_levels(struct amt *t)
{
    const char *what = "blit.t2t.levels";
    AmtBlitImage *src = img_make(t, MTLTextureType2DArray, &F_RGBA8, 32, 32, 1, 6, 4, PRIV, READ, 71, true, what);
    AmtBlitImage *dst = img_make(t, MTLTextureType2DArray, &F_RGBA8, 16, 16, 1, 5, 5, PRIV, READ, 72, true, what);
    AmtBlitImage *vs = img_make(t, MTLTextureType3D, &F_RGBA8, 8, 8, 4, 3, 1, PRIV, READ, 73, true, what);
    AmtBlitImage *vd = img_make(t, MTLTextureType3D, &F_RGBA8, 4, 4, 2, 2, 1, PRIV, READ, 74, true, what);
    AmtBlitImage *cs = img_make(t, MTLTextureTypeCube, &F_RGBA8, 8, 8, 1, 2, 1, PRIV, READ, 75, true, what);
    AmtBlitImage *cd = img_make(t, MTLTextureTypeCube, &F_RGBA8, 8, 8, 1, 2, 1, PRIV, READ, 76, true, what);

    if (!src || !dst || !vs || !vd || !cs || !cd)
        return false;
    BLIT_BEGIN(what);
    [blit copyFromTexture:src.tex sourceSlice:1 sourceLevel:1 toTexture:dst.tex destinationSlice:2 destinationLevel:0 sliceCount:2
               levelCount:3];
    model_copy_levels(src, 1, 1, dst, 2, 0, 2, 3);
    [blit copyFromTexture:src.tex sourceSlice:0 sourceLevel:4 toTexture:dst.tex destinationSlice:0 destinationLevel:3 sliceCount:1
               levelCount:2];
    model_copy_levels(src, 0, 4, dst, 0, 3, 1, 2);
    [blit copyFromTexture:vs.tex sourceSlice:0 sourceLevel:1 toTexture:vd.tex destinationSlice:0 destinationLevel:0 sliceCount:1
               levelCount:2];
    model_copy_levels(vs, 0, 1, vd, 0, 0, 1, 2);
    [blit copyFromTexture:cs.tex sourceSlice:2 sourceLevel:0 toTexture:cd.tex destinationSlice:0 destinationLevel:0 sliceCount:3
               levelCount:2];                                   /* the slices of a cube are its faces */
    model_copy_levels(cs, 2, 0, cd, 0, 0, 3, 2);
    BLIT_END(what);
    img_verify(t, dst, "blit.t2t.levels", "%s: 3 levels of 2 slices, then 2 levels of 1 slice, copied; the other levels and slices "
               "untouched", what);
    img_verify(t, vd, "blit.t2t.levels.3d", "%s: levels 1 and 2 of a 3D texture copied into levels 0 and 1 of a smaller one", what);
    img_verify(t, cd, "blit.t2t.levels.cube", "%s: both levels of faces 2 to 4 of a cube copied into faces 0 to 2 of another, its "
               "other faces untouched", what);
    img_verify(t, src, NULL, "%s: the source is as it was", what);
    return true;
}


/* --- 2. buffer to buffer -------------------------------------------------------------------------------------- */

/* one copy between buffers, and the same on the bytes each of them should hold */
static void copy_bb(id<MTLBlitCommandEncoder> blit, id<MTLBuffer> src, const uint8_t *wsrc, NSUInteger so, id<MTLBuffer> dst,
                    uint8_t *wdst, NSUInteger doff, NSUInteger n)
{
    [blit copyFromBuffer:src sourceOffset:so toBuffer:dst destinationOffset:doff size:n];
    memmove(wdst + doff, wsrc + so, n);
}

static bool blit_b2b_copy(struct amt *t)
{
    const char *what = "blit.b2b.copy";
    enum { N = 1024, BIG = 140000, BIG_OFF = 4092, BIG_N = 131076 };
    id<MTLBuffer> a = buf_shared(t, N, 81, what), b = buf_shared(t, N, 82, what), c = buf_shared(t, N, 83, what);
    id<MTLBuffer> big_a = buf_shared(t, BIG, 84, what), big_b = buf_shared(t, BIG, 85, what);

    if (!a || !b || !c || !big_a || !big_b)
        return false;
    NSMutableData *ma = [NSMutableData dataWithBytes:a.contents length:N], *mb = [NSMutableData dataWithBytes:b.contents length:N];
    NSMutableData *mc = [NSMutableData dataWithBytes:c.contents length:N];
    NSMutableData *mbig_a = [NSMutableData dataWithBytes:big_a.contents length:BIG];
    NSMutableData *mbig_b = [NSMutableData dataWithBytes:big_b.contents length:BIG];
    uint8_t *wa = ma.mutableBytes, *wb = mb.mutableBytes, *wc = mc.mutableBytes;

    BLIT_BEGIN(what);
    copy_bb(blit, a, wa, 0, b, wb, 512, 256);           /* several copies in one encoder */
    copy_bb(blit, a, wa, 100, b, wb, 4, 60);
    copy_bb(blit, a, wa, 1020, b, wb, 1020, 4);         /* the last four bytes */
    copy_bb(blit, b, wb, 500, c, wc, 8, 300);           /* bytes the first copy wrote, and bytes it did not */
    copy_bb(blit, c, wc, 0, c, wc, 512, 256);           /* within one buffer */
    copy_bb(blit, c, wc, 768, c, wc, 320, 128);
    [blit endEncoding];
    id<MTLBlitCommandEncoder> second = [cb blitCommandEncoder];
    NEED(second, "%s: a second blit encoder in the command buffer", what);
    copy_bb(second, c, wc, 512, a, wa, 0, 512);         /* what the first encoder wrote */
    copy_bb(second, big_a, mbig_a.bytes, 8, big_b, mbig_b.mutableBytes, BIG_OFF, BIG_N);    /* 128 KiB and 4 bytes, across pages */
    [second endEncoding];
    if (!amt_commit_wait(cb, what))
        return false;
    expect_bytes(b.contents, wb, N, "%s: three copies with offsets into a buffer, the rest of it untouched", what);
    expect_bytes(c.contents, wc, N, "%s: a copy of what an earlier copy of the encoder wrote, and two copies within one buffer", what);
    expect_bytes(a.contents, wa, N, "%s: a copy by a second encoder of the command buffer", what);
    expect_bytes(big_b.contents, mbig_b.bytes, BIG, "%s: %d bytes copied to offset %d, the bytes before and after untouched", what, BIG_N,
                 BIG_OFF);
    expect_bytes(big_a.contents, mbig_a.bytes, BIG, "%s: the source is as it was", what);
    amt_record("blit.b2b.copy.a", 'B', 0, a.contents, N);
    amt_record("blit.b2b.copy.b", 'B', 0, b.contents, N);
    amt_record("blit.b2b.copy.c", 'B', 0, c.contents, N);
    amt_record("blit.b2b.copy.big", 'B', 0, big_b.contents, BIG);
    return true;
}

static bool blit_b2b_fill(struct amt *t)
{
    const char *what = "blit.b2b.fill";
    enum { N = 4096 };
    id<MTLBuffer> b = buf_shared(t, N, 86, what);
    uint8_t want[N];

    if (!b)
        return false;
    memcpy(want, b.contents, N);
#define FILL(off, n, v) do { [blit fillBuffer:b range:NSMakeRange(off, n) value:v]; memset(want + (off), v, n); } while (0)
    BLIT_BEGIN(what);
    FILL(64, 64, 0xab);
    FILL(1000, 4, 0x01);            /* four bytes */
    FILL(256, 256, 0x00);           /* zero is a value like another */
    FILL(2048, 2048, 0xff);         /* to the end of the buffer */
    FILL(2052, 8, 0x33);            /* inside an earlier fill */
    FILL(0, 4, 0x80);               /* the first four bytes */
    BLIT_END(what);
#undef FILL
    expect_bytes(b.contents, want, N, "%s: six ranges filled, each with its value; the bytes around them untouched", what);
    amt_record("blit.b2b.fill", 'B', 0, b.contents, N);
    return true;
}

/* --- 3. buffer to texture and texture to buffer --------------------------------------------------------------- */

/* every format here is one a Mac's device must have; the bytes are moved as they are, whatever they mean */
static const struct fmt g_formats[] = {
    { MTLPixelFormatR8Unorm, 1, 1, "r8" },
    { MTLPixelFormatR8Snorm, 1, 1, "r8s" },
    { MTLPixelFormatR8Uint, 1, 1, "r8ui" },
    { MTLPixelFormatRG8Unorm, 2, 1, "rg8" },
    { MTLPixelFormatR16Unorm, 2, 1, "r16" },
    { MTLPixelFormatR16Uint, 2, 1, "r16ui" },
    { MTLPixelFormatR16Float, 2, 1, "r16f" },
    { MTLPixelFormatRGBA8Unorm, 4, 1, "rgba8" },
    { MTLPixelFormatRGBA8Unorm_sRGB, 4, 1, "rgba8srgb" },
    { MTLPixelFormatBGRA8Unorm, 4, 1, "bgra8" },
    { MTLPixelFormatRGB10A2Unorm, 4, 1, "rgb10a2" },
    { MTLPixelFormatRG11B10Float, 4, 1, "rg11b10f" },
    { MTLPixelFormatRGB9E5Float, 4, 1, "rgb9e5" },
    { MTLPixelFormatR32Uint, 4, 1, "r32ui" },
    { MTLPixelFormatR32Float, 4, 1, "r32f" },
    { MTLPixelFormatRG16Float, 4, 1, "rg16f" },
    { MTLPixelFormatRGBA16Unorm, 8, 1, "rgba16" },
    { MTLPixelFormatRGBA16Float, 8, 1, "rgba16f" },
    { MTLPixelFormatRG32Float, 8, 1, "rg32f" },
    { MTLPixelFormatRGBA32Uint, 16, 1, "rgba32ui" },
    { MTLPixelFormatRGBA32Float, 16, 1, "rgba32f" },
};

/*
 * One format: a rectangle into the texture from rows that are longer than the rectangle and do not begin at the
 * start of the buffer (what lies between the rows must not arrive), and a rectangle out of it into such rows (what
 * lies between them must stay).
 */
static bool buftex_one(struct amt *t, const struct fmt *f, const char *what)
{
    const NSUInteger bpp = f->bpp;
    const NSUInteger in_bpr = (7 + 3) * bpp, in_off = 5 * bpp, in_len = in_off + in_bpr * 4 + 8 * bpp;
    const NSUInteger out_bpr = (9 + 2) * bpp, out_off = 7 * bpp, out_len = out_off + out_bpr * 6 + 6 * bpp;
    AmtBlitImage *im = img_make(t, MTLTextureType2D, f, 12, 10, 1, 1, 1, PRIV, READ, 300 + (uint32_t)f->format, true, what);
    id<MTLBuffer> in = buf_shared(t, in_len, 301 + (uint32_t)f->format, what);
    id<MTLBuffer> out = buf_shared(t, out_len, 302 + (uint32_t)f->format, what);
    char name[96];

    if (!im || !in || !out)
        return false;
    NSMutableData *want = [NSMutableData dataWithBytes:out.contents length:out_len];
    BLIT_BEGIN(what);
    copy_bt(blit, in, in_off, in_bpr, in_bpr * 4, SZ(7, 4, 1), im, 0, 0, ORG(4, 5, 0));
    copy_tb(blit, im, 0, 0, ORG(2, 3, 0), SZ(9, 6, 1), out, out_off, out_bpr, out_bpr * 6, want.mutableBytes);
    BLIT_END(what);
    snprintf(name, sizeof(name), "%s.texture", what);
    img_verify(t, im, name, "%s: 7 x 4 pixels of %lu bytes from rows of 10 pixels' length into a 12 x 10 texture; the gaps between "
               "the rows did not arrive, the rest of the texture is untouched", what, (unsigned long)bpp);
    expect_bytes(out.contents, want.bytes, out_len, "%s: 9 x 6 pixels out of it into rows of 11 pixels' length, %lu bytes into the "
                 "buffer; the gaps between the rows and the bytes around are untouched", what, (unsigned long)out_off);
    snprintf(name, sizeof(name), "%s.buffer", what);
    amt_record(name, 'B', 0, out.contents, out_len);
    return true;
}

/* A 3D texture: several depth planes in one copy, the images further apart than the rows of one need. */
static bool blit_buftex_3d(struct amt *t)
{
    const char *what = "blit.buftex.3d";
    const NSUInteger in_bpr = (5 + 1) * 4, in_bpi = in_bpr * (4 + 2), in_off = 16, in_len = in_off + in_bpi * 3 + 64;
    const NSUInteger out_bpr = (6 + 2) * 4, out_bpi = out_bpr * (5 + 1), out_off = 8, out_len = out_off + out_bpi * 3 + 40;
    AmtBlitImage *im = img_make(t, MTLTextureType3D, &F_RGBA8, 8, 6, 5, 2, 1, PRIV, READ, 91, true, what);
    id<MTLBuffer> in = buf_shared(t, in_len, 92, what), out = buf_shared(t, out_len, 93, what);

    if (!im || !in || !out)
        return false;
    NSMutableData *want = [NSMutableData dataWithBytes:out.contents length:out_len];
    BLIT_BEGIN(what);
    copy_bt(blit, in, in_off, in_bpr, in_bpi, SZ(5, 4, 3), im, 0, 0, ORG(2, 1, 1));         /* into planes 1 to 3 */
    copy_bt(blit, in, 0, 2 * 4, 2 * 4 * 2, SZ(2, 2, 2), im, 0, 1, ORG(2, 1, 0));            /* into both planes of level 1 (4 x 3 x 2) */
    copy_tb(blit, im, 0, 0, ORG(1, 0, 2), SZ(6, 5, 3), out, out_off, out_bpr, out_bpi, want.mutableBytes);     /* planes 2 to 4 */
    BLIT_END(what);
    img_verify(t, im, "blit.buftex.3d.texture", "%s: 5 x 4 pixels of three depth planes in one copy, from images of 6 rows of 6 "
               "pixels' length; and into level 1", what);
    expect_bytes(out.contents, want.bytes, out_len, "%s: 6 x 5 pixels of three depth planes out in one copy, into images of 6 rows "
                 "of 8 pixels' length; the gaps untouched", what);
    amt_record("blit.buftex.3d.buffer", 'B', 0, out.contents, out_len);
    return true;
}

/* A block-compressed format: rows of blocks. The blocks are moved as they are; nothing here decodes them. */
static bool bc_one(struct amt *t, const struct fmt *f, const char *what)
{
    const NSUInteger bpb = f->bpp;
    const NSUInteger in_bpr = 3 * bpb, in_off = 2 * bpb, in_len = in_off + in_bpr * 2 + 2 * bpb;
    const NSUInteger out_bpr = 3 * bpb, out_off = bpb, out_len = out_off + out_bpr * 3 + 2 * bpb;
    /* 16 x 12 is 4 x 3 blocks; the levels below are 8 x 6 (2 x 2 blocks), 4 x 3, 2 x 1 and 1 x 1 (one block each) */
    AmtBlitImage *im = img_make(t, MTLTextureType2D, f, 16, 12, 1, 5, 1, PRIV, READ, 400 + (uint32_t)f->format, true, what);
    AmtBlitImage *other = img_make(t, MTLTextureType2D, f, 8, 8, 1, 1, 1, PRIV, READ, 401 + (uint32_t)f->format, true, what);
    id<MTLBuffer> in = buf_shared(t, in_len, 402 + (uint32_t)f->format, what);
    id<MTLBuffer> out = buf_shared(t, out_len, 403 + (uint32_t)f->format, what);
    char name[96];

    if (!im || !other || !in || !out)
        return false;
    snprintf(name, sizeof(name), "%s.levels", what);
    img_verify(t, im, name, "%s: five levels of blocks of %lu bytes written and read back, the last three smaller than a block", what,
               (unsigned long)bpb);
    NSMutableData *want = [NSMutableData dataWithBytes:out.contents length:out_len];
    BLIT_BEGIN(what);
    copy_bt(blit, in, in_off, in_bpr, in_bpr * 2, SZ(8, 8, 1), im, 0, 0, ORG(4, 4, 0));     /* 2 x 2 blocks from rows of 3 */
    copy_tt(blit, im, 0, 0, ORG(4, 4, 0), SZ(8, 4, 1), other, 0, 0, ORG(0, 4, 0));          /* 2 x 1 blocks, texture to texture */
    copy_tb(blit, im, 0, 0, ORG(8, 0, 0), SZ(8, 12, 1), out, out_off, out_bpr, out_bpr * 3, want.mutableBytes);    /* 2 x 3 blocks */
    BLIT_END(what);
    snprintf(name, sizeof(name), "%s.texture", what);
    img_verify(t, im, name, "%s: 2 x 2 blocks from rows of 3 blocks' length into the texture, the other blocks untouched", what);
    snprintf(name, sizeof(name), "%s.copy", what);
    img_verify(t, other, name, "%s: 2 x 1 blocks copied between two textures", what);
    expect_bytes(out.contents, want.bytes, out_len, "%s: 2 x 3 blocks out into rows of 3 blocks' length; the gaps untouched", what);
    snprintf(name, sizeof(name), "%s.buffer", what);
    amt_record(name, 'B', 0, out.contents, out_len);
    return true;
}

/*
 * Depth and stencil. A texture of both has two planes, and a copy to or from a buffer names one of them
 * (MTLBlitOptionDepthFromDepthStencil: 4 bytes a pixel; MTLBlitOptionStencilFromDepthStencil: 1 byte a pixel); a copy
 * between two textures moves both. The depth values are floats in [0, 1) with 24 bits, which every depth format
 * with 32 bits holds exactly.
 */
struct dsfmt {
    MTLPixelFormat format;
    const char *name;
    NSUInteger depth_bpp;       /* 0: no depth */
    bool stencil, depth_float, x8;
};

static void depth_values(uint8_t *p, size_t n, const struct dsfmt *f)
{
    for (size_t i = 0; i + 4 <= n; i += 4) {
        uint32_t u;

        memcpy(&u, p + i, 4);
        if (f->depth_float) {
            const float v = (float)(u >> 8) / 16777216.0f;

            memcpy(p + i, &v, 4);
        } else if (f->x8) {
            p[i + 3] = 0;
        }
    }
}

static bool ds_one(struct amt *t, const struct dsfmt *f, const char *what)
{
    const bool both = f->depth_bpp && f->stencil;
    const MTLTextureUsage usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> ta = tex_make(t, MTLTextureType2D, f->format, 12, 10, 1, 1, 1, PRIV, usage, what);
    id<MTLTexture> tb = tex_make(t, MTLTextureType2D, f->format, 12, 10, 1, 1, 1, PRIV, usage, what);
    AmtBlitImage *plane[2][2] = { { nil, nil }, { nil, nil } };     /* [texture][0 depth, 1 stencil] */
    id<MTLBuffer> in[2], out[2];
    NSMutableData *want[2];
    NSUInteger out_len[2] = { 0, 0 };
    char name[96];

    if (!ta || !tb)
        return false;
    for (int i = 0; i < 2; i++) {
        id<MTLTexture> tex = i ? tb : ta;

        if (f->depth_bpp) {
            plane[i][0] = img_model(tex, f->depth_bpp, 1, both ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone, 500 + (uint32_t)i);
            plane[i][0].x8 = f->x8;
            depth_values(img_px(plane[i][0], 0, 0), img_bytes(plane[i][0], 0), f);
        }
        if (f->stencil)
            plane[i][1] = img_model(tex, 1, 1, both ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionNone, 510 + (uint32_t)i);
        for (int p = 0; p < 2; p++)
            if (plane[i][p] && !img_upload(t, plane[i][p], what))
                return false;
    }
    /* each plane filled from a buffer by a copy of its own: writing the one left the other alone */
    for (int p = 0; p < 2; p++) {
        if (!plane[0][p])
            continue;
        snprintf(name, sizeof(name), "%s.%s", what, p ? "stencil" : "depth");
        img_verify(t, plane[0][p], name, "%s: the %s plane of a 12 x 10 %s texture, written from a buffer and read back", what,
                   p ? "stencil" : "depth", f->name);
    }
    /* rectangles in and out with rows longer than they need, as for the colour formats */
    for (int p = 0; p < 2; p++) {
        const NSUInteger bpp = p ? 1 : f->depth_bpp;
        const NSUInteger in_bpr = (7 + 3) * bpp, in_off = 5 * bpp, in_len = in_off + in_bpr * 4 + 8 * bpp;
        const NSUInteger out_bpr = (9 + 2) * bpp, out_off = 7 * bpp;

        if (!plane[0][p])
            continue;
        out_len[p] = out_off + out_bpr * 6 + 6 * bpp;
        in[p] = buf_shared(t, in_len, 520 + (uint32_t)p, what);
        out[p] = buf_shared(t, out_len[p], 530 + (uint32_t)p, what);
        if (!in[p] || !out[p])
            return false;
        if (!p)
            depth_values(in[p].contents, in_len, f);
        want[p] = [NSMutableData dataWithBytes:out[p].contents length:out_len[p]];
    }
    {
        BLIT_BEGIN(what);
        for (int p = 0; p < 2; p++) {
            const NSUInteger bpp = p ? 1 : f->depth_bpp;

            if (!plane[0][p])
                continue;
            /* (the two planes at different places: a write of the one that spoiled the other there would show) */
            copy_bt(blit, in[p], 5 * bpp, (7 + 3) * bpp, (7 + 3) * bpp * 4, SZ(7, 4, 1), plane[0][p], 0, 0,
                    p ? ORG(1, 1, 0) : ORG(4, 5, 0));
            if (!(f->x8 && !p))     /* (24 bits in 4 bytes: the fourth byte of what comes out is not defined) */
                copy_tb(blit, plane[0][p], 0, 0, ORG(2, 3, 0), SZ(9, 6, 1), out[p], 7 * bpp, (9 + 2) * bpp, (9 + 2) * bpp * 6,
                        want[p].mutableBytes);
        }
        /* texture to texture: a rectangle of every plane the format has */
        [blit copyFromTexture:ta sourceSlice:0 sourceLevel:0 sourceOrigin:ORG(1, 2, 0) sourceSize:SZ(8, 5, 1)
                    toTexture:tb destinationSlice:0 destinationLevel:0 destinationOrigin:ORG(3, 4, 0)];
        for (int p = 0; p < 2; p++) {
            AmtBlitImage *s = plane[0][p], *d = plane[1][p];

            if (!s)
                continue;
            for (NSUInteger y = 0; y < 5; y++)
                memcpy(img_px(d, 0, 0) + ((4 + y) * 12 + 3) * s.bpp, img_px(s, 0, 0) + ((2 + y) * 12 + 1) * s.bpp, 8 * s.bpp);
        }
        BLIT_END(what);
    }
    for (int p = 0; p < 2; p++) {
        const char *pname = p ? "stencil" : "depth";

        if (!plane[0][p])
            continue;
        snprintf(name, sizeof(name), "%s.%s.rect", what, pname);
        img_verify(t, plane[0][p], name, "%s: 7 x 4 values of %s from rows of 10 into the texture, the rest of the plane untouched", what,
                   pname);
        if (!(f->x8 && !p)) {
            expect_bytes(out[p].contents, want[p].bytes, out_len[p], "%s: 9 x 6 values of %s out into rows of 11; the gaps untouched",
                         what, pname);
            snprintf(name, sizeof(name), "%s.%s.buffer", what, pname);
            amt_record(name, 'B', 0, out[p].contents, out_len[p]);
        }
        snprintf(name, sizeof(name), "%s.%s.copy", what, pname);
        img_verify(t, plane[1][p], name, "%s: 8 x 5 pixels copied between two textures: the %s plane of the destination", what, pname);
    }
    return true;
}

/* --- 4. generateMipmapsForTexture ----------------------------------------------------------------------------- */

/*
 * Only what every filter agrees on: the levels of a texture of one colour are of that colour, exactly. (An average
 * of equal values is the value; 8 bits leave room for the rounding of any weights that sum to 1.) The levels below
 * the first hold other bytes before, so a generator that did nothing is seen.
 */
static bool mipgen_one(struct amt *t, MTLTextureType type, const struct fmt *f, NSUInteger w, NSUInteger h, NSUInteger d,
                       NSUInteger levels, NSUInteger length, MTLTextureUsage usage, const char *record, const char *what)
{
    AmtBlitImage *im = img_make(t, type, f, w, h, d, levels, length, PRIV, usage, 600 + (uint32_t)type, false, what);

    if (!im)
        return false;
    for (NSUInteger slice = 0; slice < im.slices; slice++) {
        const uint8_t colour[4] = { (uint8_t)(37 + 40 * slice), (uint8_t)(129 - 20 * slice), (uint8_t)(200 + 9 * slice), 255 };
        uint8_t *p = img_px(im, 0, slice);

        for (size_t i = 0; i < img_bytes(im, 0); i++)
            p[i] = colour[i % 4];
    }
    if (!img_upload(t, im, what))
        return false;
    for (NSUInteger level = 1; level < im.levels; level++)
        for (NSUInteger slice = 0; slice < im.slices; slice++)
            memcpy(img_px(im, level, slice), img_px(im, 0, slice), img_bytes(im, level));   /* (every pixel the same four bytes) */
    BLIT_BEGIN(what);
    [blit generateMipmapsForTexture:im.tex];
    BLIT_END(what);
    return img_verify(t, im, record, "%s: every level of a %s texture of %lu x %lu x %lu, each slice of one colour, is of that "
                      "colour after generateMipmapsForTexture", what, type_name(type), (unsigned long)w, (unsigned long)h,
                      (unsigned long)d);
}

static bool blit_mipgen(struct amt *t)
{
    static const struct fmt bgra = { MTLPixelFormatBGRA8Unorm, 4, 1, "bgra8" };
    const char *what = "blit.mipgen";
    const MTLTextureUsage target = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;

    mipgen_one(t, MTLTextureType2D, &F_RGBA8, 64, 32, 1, 7, 1, READ, "blit.mipgen.2d", what);
    mipgen_one(t, MTLTextureType2D, &bgra, 20, 12, 1, 5, 1, target, "blit.mipgen.npot", what);  /* 20x12, 10x6, 5x3, 2x1, 1x1 */
    mipgen_one(t, MTLTextureType2DArray, &F_RGBA8, 16, 16, 1, 5, 3, READ, "blit.mipgen.array", what);
    mipgen_one(t, MTLTextureTypeCube, &F_RGBA8, 16, 16, 1, 5, 1, target, "blit.mipgen.cube", what);
    mipgen_one(t, MTLTextureType3D, &F_RGBA8, 16, 8, 4, 5, 1, READ, "blit.mipgen.3d", what);
    return true;
}

/* --- 5. textures from the CPU ---------------------------------------------------------------------------------- */

enum { FORM_SHORT, FORM_SLICE };

/*
 * replaceRegion in one of its two forms, and the same on the model. The short form has no slice and no
 * bytesPerImage: it is for slice 0, and of a 3D texture for one depth plane at a time (for more, Metal's validation
 * asks for a bytesPerImage, and without one every plane is read from the same bytes). In the form with a slice,
 * bytesPerImage is 0 unless the texture is 3D. The same holds for the two forms of getBytes.
 */
static void cpu_replace(AmtBlitImage *im, MTLRegion r, NSUInteger level, NSUInteger slice, const uint8_t *bytes, NSUInteger bpr,
                        NSUInteger bpi, int form)
{
    const NSUInteger step = form == FORM_SLICE && bpi ? bpi : bpr * r.size.height;
    const NSUInteger bw = img_bw(im, level), bh = img_bh(im, level);
    uint8_t *d = img_px(im, level, form == FORM_SLICE ? slice : 0);

    if (form == FORM_SHORT)
        [im.tex replaceRegion:r mipmapLevel:level withBytes:bytes bytesPerRow:bpr];
    else
        [im.tex replaceRegion:r mipmapLevel:level slice:slice withBytes:bytes bytesPerRow:bpr bytesPerImage:bpi];
    for (NSUInteger z = 0; z < r.size.depth; z++)
        for (NSUInteger y = 0; y < r.size.height; y++)
            memcpy(d + (((r.origin.z + z) * bh + r.origin.y + y) * bw + r.origin.x) * im.bpp, bytes + z * step + y * bpr,
                   r.size.width * im.bpp);
}

/*
 * getBytes in one of its two forms into memory that holds a pattern, and one check that the memory then holds what
 * the model says: the pixels of the region in the rows, and the pattern still between and after them.
 */
static bool cpu_get(AmtBlitImage *im, MTLRegion r, NSUInteger level, NSUInteger slice, NSUInteger bpr, NSUInteger bpi, int form,
                    const char *record, const char *fmt, ...) __attribute__((format(printf, 9, 10)));
static bool cpu_get(AmtBlitImage *im, MTLRegion r, NSUInteger level, NSUInteger slice, NSUInteger bpr, NSUInteger bpi, int form,
                    const char *record, const char *fmt, ...)
{
    const NSUInteger step = form == FORM_SLICE && bpi ? bpi : bpr * r.size.height;
    const NSUInteger bw = img_bw(im, level), bh = img_bh(im, level);
    const size_t n = step * r.size.depth + 24;
    const uint8_t *s = img_px(im, level, form == FORM_SLICE ? slice : 0);
    NSMutableData *got = [NSMutableData dataWithLength:n], *want = [NSMutableData dataWithLength:n];
    uint8_t *w = want.mutableBytes;
    char msg[320];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    pat(got.mutableBytes, n, 4242);
    memcpy(w, got.bytes, n);
    if (form == FORM_SHORT)
        [im.tex getBytes:got.mutableBytes bytesPerRow:bpr fromRegion:r mipmapLevel:level];
    else
        [im.tex getBytes:got.mutableBytes bytesPerRow:bpr bytesPerImage:bpi fromRegion:r mipmapLevel:level slice:slice];
    for (NSUInteger z = 0; z < r.size.depth; z++)
        for (NSUInteger y = 0; y < r.size.height; y++)
            memcpy(w + z * step + y * bpr, s + (((r.origin.z + z) * bh + r.origin.y + y) * bw + r.origin.x) * im.bpp,
                   r.size.width * im.bpp);
    const bool ok = expect_bytes(got.bytes, w, n, "%s", msg);
    if (record)
        amt_record(record, 'B', 0, got.bytes, n);
    return ok;
}

/* every level and slice of a managed texture as getBytes returns it: one check for each */
static bool cpu_get_all(AmtBlitImage *im, const char *record, const char *what, const char *when)
{
    bool ok = true;
    char name[96];

    for (NSUInteger level = 0; level < im.levels; level++) {
        const NSUInteger w = mip(im.w, level), h = mip(im.h, level), d = mip(im.d, level);

        for (NSUInteger slice = 0; slice < im.slices; slice++) {
            if (record)
                snprintf(name, sizeof(name), "%s.%lu.%lu", record, (unsigned long)level, (unsigned long)slice);
            ok &= cpu_get(im, MTLRegionMake3D(0, 0, 0, w, h, d), level, slice, w * im.bpp, im.d > 1 ? w * h * im.bpp : 0, FORM_SLICE,
                          record ? name : NULL, "%s: getBytes of level %lu, slice %lu %s", what, (unsigned long)level,
                          (unsigned long)slice, when);
        }
    }
    return ok;
}

/* every level and slice written whole from the CPU, each with bytes of its own */
static void cpu_fill_all(AmtBlitImage *im, uint32_t seed)
{
    for (NSUInteger level = 0; level < im.levels; level++) {
        const NSUInteger w = mip(im.w, level), h = mip(im.h, level), d = mip(im.d, level);
        NSMutableData *px = [NSMutableData dataWithLength:img_bytes(im, level)];

        for (NSUInteger slice = 0; slice < im.slices; slice++) {
            pat(px.mutableBytes, px.length, seed + (uint32_t)(level * 16 + slice));
            cpu_replace(im, MTLRegionMake3D(0, 0, 0, w, h, d), level, slice, px.bytes, w * im.bpp, im.d > 1 ? w * h * im.bpp : 0,
                        FORM_SLICE);
        }
    }
}

/* A 2D texture in a format of each pixel size: whole, parts, rows with padding, both forms of each call. */
static bool cpu_rect(struct amt *t, const struct fmt *f, const char *what)
{
    const NSUInteger bpp = f->bpp;
    AmtBlitImage *im = img_make(t, MTLTextureType2D, f, 16, 12, 1, 1, 1, MANAGED, READ, 0, false, what);
    uint8_t px[16 * 12 * 16];
    char name[96];

    if (!im)
        return false;
    pat(px, sizeof(px), 700 + (uint32_t)bpp);
    cpu_replace(im, MTLRegionMake2D(0, 0, 16, 12), 0, 0, px, 16 * bpp, 0, FORM_SHORT);              /* all of it, rows packed */
    pat(px, sizeof(px), 701 + (uint32_t)bpp);
    cpu_replace(im, MTLRegionMake2D(5, 3, 7, 6), 0, 0, px, (7 + 2) * bpp, 0, FORM_SHORT);           /* a part, from longer rows */
    pat(px, sizeof(px), 702 + (uint32_t)bpp);
    cpu_replace(im, MTLRegionMake2D(15, 11, 1, 1), 0, 0, px, bpp, 0, FORM_SLICE);                   /* the last pixel */
    pat(px, sizeof(px), 703 + (uint32_t)bpp);
    cpu_replace(im, MTLRegionMake2D(0, 0, 16, 1), 0, 0, px, 16 * bpp, 0, FORM_SLICE);               /* the first row */
    pat(px, sizeof(px), 704 + (uint32_t)bpp);
    cpu_replace(im, MTLRegionMake2D(0, 2, 1, 10), 0, 0, px, 3 * bpp, 0, FORM_SLICE);                /* a column, a pixel in rows of 3 */

    snprintf(name, sizeof(name), "%s.all", what);
    cpu_get(im, MTLRegionMake2D(0, 0, 16, 12), 0, 0, 16 * bpp, 0, FORM_SHORT, name,
            "%s: a 16 x 12 %s texture written by five replaceRegion calls reads back whole with getBytes", what, f->name);
    snprintf(name, sizeof(name), "%s.part", what);
    cpu_get(im, MTLRegionMake2D(2, 1, 11, 9), 0, 0, (11 + 3) * bpp, 0, FORM_SLICE, name,
            "%s: getBytes of 11 x 9 pixels into rows of 14 pixels' length: the pixels, and the gaps between the rows untouched", what);
    cpu_get(im, MTLRegionMake2D(15, 11, 1, 1), 0, 0, bpp, 0, FORM_SHORT, NULL, "%s: getBytes of the last pixel", what);
    snprintf(name, sizeof(name), "%s.gpu", what);
    img_verify(t, im, name, "%s: the GPU reads from the texture what the CPU wrote (a blit into a buffer)", what);
    return true;
}

static bool blit_cpu_mips(struct amt *t)
{
    const char *what = "blit.cpu.mips";
    AmtBlitImage *im = img_make(t, MTLTextureType2D, &F_RGBA8, 16, 8, 1, 5, 1, MANAGED, READ, 0, false, what);  /* to 1 x 1 */
    uint8_t px[16 * 8 * 4 + 256];

    if (!im)
        return false;
    for (NSUInteger level = 0; level < 5; level++) {
        const NSUInteger w = mip(16, level), h = mip(8, level);

        pat(px, sizeof(px), 710 + (uint32_t)level);
        cpu_replace(im, MTLRegionMake2D(0, 0, w, h), level, 0, px, w * 4, 0, level & 1 ? FORM_SLICE : FORM_SHORT);
        if (w >= 4) {       /* then a part of the level, from longer rows */
            pat(px, sizeof(px), 720 + (uint32_t)level);
            cpu_replace(im, MTLRegionMake2D(w / 4, h / 2, w / 2, h / 2), level, 0, px, (w / 2 + 3) * 4, 0,
                        level & 1 ? FORM_SHORT : FORM_SLICE);
        }
    }
    cpu_get_all(im, "blit.cpu.mips", what, "after replaceRegion of every level");
    for (NSUInteger level = 0; level < 3; level++) {
        const NSUInteger w = mip(16, level), h = mip(8, level);

        cpu_get(im, MTLRegionMake2D(w / 4, 0, w / 2, h), level, 0, (w / 2 + 1) * 4, 0, FORM_SHORT, NULL,
                "%s: getBytes of a part of level %lu into rows with a gap", what, (unsigned long)level);
    }
    img_verify(t, im, "blit.cpu.mips.gpu", "%s: the GPU reads from every level what the CPU wrote", what);
    return true;
}

/* The slices of an array and the faces of a cube: the form with slice:. */
static bool cpu_slices(struct amt *t, MTLTextureType type, NSUInteger length, const char *record, const char *what)
{
    AmtBlitImage *im = img_make(t, type, &F_RGBA8, 8, 8, 1, 2, length, MANAGED, READ, 0, false, what);
    uint8_t px[8 * 8 * 4 + 64];
    char name[96];

    if (!im)
        return false;
    cpu_fill_all(im, 730 + (uint32_t)type);
    for (NSUInteger slice = 0; slice < im.slices; slice++) {    /* then a part of each slice, another part in each */
        pat(px, sizeof(px), 740 + (uint32_t)slice);
        cpu_replace(im, MTLRegionMake2D(slice, 1, 8 - slice, 3), 0, slice, px, (8 - slice + 1) * 4, 0, FORM_SLICE);
        cpu_replace(im, MTLRegionMake2D(1, slice % 3, 2, 2), 1, slice, px + 4, 3 * 4, 0, FORM_SLICE);
    }
    cpu_get_all(im, record, what, "after replaceRegion of every slice");
    for (NSUInteger slice = 0; slice < im.slices; slice++)
        cpu_get(im, MTLRegionMake2D(2, slice, 5, 2), 0, slice, (5 + 2) * 4, 0, FORM_SLICE, NULL,
                "%s: getBytes of a part of slice %lu into rows with a gap", what, (unsigned long)slice);
    snprintf(name, sizeof(name), "%s.gpu", record);
    img_verify(t, im, name, "%s: the GPU reads from every slice and level what the CPU wrote", what);
    return true;
}

/* A 3D texture: several depth planes in one call, the images further apart than their rows need. */
static bool blit_cpu_3d(struct amt *t)
{
    const char *what = "blit.cpu.3d";
    AmtBlitImage *im = img_make(t, MTLTextureType3D, &F_RGBA8, 8, 6, 4, 2, 1, MANAGED, READ, 0, false, what);   /* level 1: 4 x 3 x 2 */
    uint8_t px[2048];

    if (!im)
        return false;
    pat(px, sizeof(px), 750);
    cpu_replace(im, MTLRegionMake3D(0, 0, 0, 8, 6, 4), 0, 0, px, 8 * 4, 8 * 4 * 6, FORM_SLICE);     /* four planes, one after the other */
    pat(px, sizeof(px), 751);
    cpu_replace(im, MTLRegionMake3D(0, 0, 0, 4, 3, 2), 1, 0, px, 5 * 4, 5 * 4 * 5, FORM_SLICE);     /* level 1: rows of 5, images of 5 rows */
    pat(px, sizeof(px), 752);
    cpu_replace(im, MTLRegionMake3D(2, 1, 1, 5, 4, 2), 0, 0, px, 7 * 4, 7 * 4 * 5, FORM_SLICE);     /* a box in planes 1 and 2 */
    pat(px, sizeof(px), 753);
    cpu_replace(im, MTLRegionMake3D(0, 4, 3, 8, 2, 1), 0, 0, px, 8 * 4, 0, FORM_SHORT);     /* two rows of the last plane: the short form */

    cpu_get(im, MTLRegionMake3D(0, 0, 0, 8, 6, 4), 0, 0, 8 * 4, 8 * 4 * 6, FORM_SLICE, "blit.cpu.3d.0",
            "%s: an 8 x 6 x 4 texture written by replaceRegion reads back with getBytes, four planes in one call", what);
    cpu_get(im, MTLRegionMake3D(0, 0, 0, 4, 3, 2), 1, 0, 4 * 4, 4 * 4 * 3, FORM_SLICE, "blit.cpu.3d.1", "%s: both planes of level 1", what);
    cpu_get(im, MTLRegionMake3D(1, 1, 1, 6, 4, 3), 0, 0, 8 * 4, 8 * 4 * 6, FORM_SLICE, "blit.cpu.3d.box",
            "%s: getBytes of a box of three planes into images of 6 rows of 8 pixels' length: the pixels, and the gaps untouched", what);
    cpu_get(im, MTLRegionMake3D(3, 2, 2, 4, 3, 1), 0, 0, 5 * 4, 0, FORM_SHORT, NULL, "%s: getBytes of a part of one plane, the short form",
            what);
    img_verify(t, im, "blit.cpu.3d.gpu", "%s: the GPU reads from every plane of both levels what the CPU wrote", what);
    return true;
}

static NSString *const g_show_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct ShowOut {\n"
     "    float4 position [[position]];\n"
     "};\n"
     "vertex ShowOut blit_show_vertex(uint vid [[vertex_id]])\n"
     "{\n"
     "    ShowOut out;\n"
     "    out.position = float4(vid == 1 ? 3.0 : -1.0, vid == 2 ? 3.0 : -1.0, 0.0, 1.0);\n"
     "    return out;\n"
     "}\n"
     "fragment float4 blit_show_fragment(ShowOut in [[stage_in]], texture2d<float> tex [[texture(0)]])\n"
     "{\n"
     "    return tex.read(uint2(in.position.xy));\n"
     "}\n";

/*
 * What the CPU writes into a managed texture, a shader reads: a triangle over the whole of a 16 x 16 RGBA8 target
 * whose fragment shader returns the texel of its own pixel. 8-bit values go through a float and come back the same.
 * Then the CPU writes again, after the GPU has used the texture, and the GPU must see that too.
 */
static bool blit_cpu_render(struct amt *t)
{
    const char *what = "blit.cpu.render";
    AmtBlitImage *im = img_make(t, MTLTextureType2D, &F_RGBA8, 16, 16, 1, 1, 1, MANAGED, READ, 0, false, what);
    AmtBlitImage *copy = img_make(t, MTLTextureType2D, &F_RGBA8, 16, 16, 1, 1, 1, PRIV, READ, 760, true, what);
    id<MTLTexture> target = tex_make(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 16, 16, 1, 1, 1, PRIV, MTLTextureUsageRenderTarget, what);
    id<MTLLibrary> lib = amt_library(t, g_show_source, what);
    id<MTLRenderPipelineState> pipe = amt_pipeline(t, lib, @"blit_show_vertex", @"blit_show_fragment", MTLPixelFormatRGBA8Unorm, nil, what);
    uint8_t px[16 * 16 * 4];

    if (!im || !copy || !target || !pipe)
        return false;
    AmtBlitImage *shown = img_model(target, 4, 1, MTLBlitOptionNone, 0);
    for (int round = 0; round < 2; round++) {
        pat(px, sizeof(px), 761 + (uint32_t)round);
        if (!round)
            cpu_replace(im, MTLRegionMake2D(0, 0, 16, 16), 0, 0, px, 16 * 4, 0, FORM_SHORT);
        else
            cpu_replace(im, MTLRegionMake2D(3, 5, 9, 7), 0, 0, px, 9 * 4, 0, FORM_SHORT);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 0, 0, 0, 0)];
        NEED(cb && enc, "%s: a render encoder", what);
        [enc setRenderPipelineState:pipe];
        [enc setFragmentTexture:im.tex atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        NEED(blit, "%s: a blit encoder", what);
        copy_tt(blit, im, 0, 0, ORG(0, 0, 0), SZ(16, 16, 1), copy, 0, 0, ORG(0, 0, 0));
        [blit endEncoding];
        if (!amt_commit_wait(cb, what))
            return false;
        memcpy(img_px(shown, 0, 0), img_px(im, 0, 0), sizeof(px));      /* what was drawn: the texture, pixel for pixel */
        img_verify(t, shown, round ? "blit.cpu.render.again" : "blit.cpu.render", "%s: a shader reads from the texture what the CPU "
                   "wrote %s", what, round ? "into a part of it after the GPU had used it" : "with replaceRegion");
        img_verify(t, copy, round ? "blit.cpu.render.copy.again" : "blit.cpu.render.copy",
                   "%s: and a copy of it into a private texture holds the same", what);
    }
    return true;
}

/*
 * What the GPU writes into a managed texture, the CPU reads after a synchronize has completed: of the whole resource
 * (synchronizeResource:), or of one level of one slice (synchronizeTexture:slice:level:), after which only that
 * level of that slice is read.
 */
static bool blit_cpu_sync(struct amt *t)
{
    const char *what = "blit.cpu.sync";
    AmtBlitImage *im = img_make(t, MTLTextureType2DArray, &F_RGBA8, 8, 8, 1, 2, 3, MANAGED, READ, 0, false, what);
    id<MTLTexture> target = tex_make(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, 16, 16, 1, 1, 1, MANAGED,
                                     MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, what);
    id<MTLBuffer> in = buf_shared(t, 1024, 770, what);

    if (!im || !target || !in)
        return false;
    /* everything from the CPU first; then the GPU writes two parts, and synchronizes in the same encoder */
    cpu_fill_all(im, 771);
    {
        BLIT_BEGIN(what);
        copy_bt(blit, in, 0, 5 * 4, 5 * 4 * 4, SZ(5, 4, 1), im, 1, 0, ORG(2, 3, 0));
        copy_bt(blit, in, 512, 4 * 4, 4 * 4 * 4, SZ(4, 4, 1), im, 2, 1, ORG(0, 0, 0));
        [blit synchronizeResource:im.tex];
        BLIT_END(what);
    }
    cpu_get_all(im, "blit.cpu.sync.resource", what, "after the GPU wrote two parts and synchronizeResource");

    /* the GPU writes every level and slice anew; one level of one slice is synchronized, by a later command buffer */
    for (NSUInteger level = 0; level < im.levels; level++)
        for (NSUInteger slice = 0; slice < im.slices; slice++)
            pat(img_px(im, level, slice), img_bytes(im, level), 780 + (uint32_t)(level * 8 + slice));
    if (!img_upload(t, im, what))
        return false;
    {
        BLIT_BEGIN(what);
        [blit synchronizeTexture:im.tex slice:2 level:1];
        BLIT_END(what);
    }
    cpu_get(im, MTLRegionMake2D(0, 0, 4, 4), 1, 2, 4 * 4, 0, FORM_SLICE, "blit.cpu.sync.level",
            "%s: getBytes of level 1 of slice 2 after the GPU wrote every level and slice and synchronizeTexture:slice:level: of that one",
            what);
    {
        BLIT_BEGIN(what);
        [blit synchronizeTexture:im.tex slice:0 level:0];
        [blit synchronizeTexture:im.tex slice:1 level:0];
        BLIT_END(what);
    }
    cpu_get(im, MTLRegionMake2D(0, 0, 8, 8), 0, 0, 8 * 4, 0, FORM_SHORT, "blit.cpu.sync.level0", "%s: then level 0 of slice 0", what);
    cpu_get(im, MTLRegionMake2D(1, 2, 6, 5), 0, 1, 6 * 4, 0, FORM_SLICE, NULL, "%s: and a part of level 0 of slice 1", what);
    {
        BLIT_BEGIN(what);
        [blit synchronizeResource:im.tex];
        BLIT_END(what);
    }
    cpu_get_all(im, "blit.cpu.sync.all", what, "after synchronizeResource in a command buffer of its own");

    /* a managed texture the GPU renders into */
    {
        const uint8_t colour[4] = { 51, 102, 153, 255 };
        uint8_t got[16 * 16 * 4], want[16 * 16 * 4];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:amt_pass(target, 51 / 255.0, 102 / 255.0, 153 / 255.0, 1)];
        NEED(cb && enc, "%s: a render encoder for a managed texture", what);
        [enc endEncoding];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        NEED(blit, "%s: a blit encoder", what);
        [blit synchronizeResource:target];
        [blit endEncoding];
        if (!amt_commit_wait(cb, what))
            return false;
        for (size_t i = 0; i < sizeof(want); i++)
            want[i] = colour[i % 4];
        memset(got, 0x5a, sizeof(got));
        [target getBytes:got bytesPerRow:16 * 4 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
        expect_bytes(got, want, sizeof(want), "%s: getBytes of a managed texture a render pass cleared to 51,102,153,255, after "
                     "synchronizeResource", what);
        amt_record("blit.cpu.sync.render", 'B', 0, got, sizeof(got));
    }
    return true;
}

/* --- 6. buffers from the CPU ----------------------------------------------------------------------------------- */

/* One copy of n bytes from a buffer into a shared one, committed and waited for. */
static bool buf_copy_out(struct amt *t, id<MTLBuffer> src, id<MTLBuffer> out, NSUInteger n, const char *what)
{
    BLIT_BEGIN(what);
    [blit copyFromBuffer:src sourceOffset:0 toBuffer:out destinationOffset:0 size:n];
    BLIT_END(what);
    return true;
}

static bool blit_buf_new(struct amt *t)
{
    const char *what = "blit.buf.new";
    enum { N = 4096, ODD = 4099 };
    id<MTLBuffer> shared = [t->dev newBufferWithLength:ODD options:MTLResourceStorageModeShared];
    id<MTLBuffer> managed = [t->dev newBufferWithLength:N options:MTLResourceStorageModeManaged];
    id<MTLBuffer> priv = [t->dev newBufferWithLength:N options:MTLResourceStorageModePrivate];
    id<MTLBuffer> out = buf_shared(t, N, 800, what);
    static const uint8_t zero[N];

    NEED(shared && shared.contents, "%s: a shared buffer of %d bytes", what, ODD);
    NEED(managed && managed.contents, "%s: a managed buffer of %d bytes", what, N);
    NEED(priv, "%s: a private buffer of %d bytes", what, N);
    if (!out)
        return false;
    CHECK(shared.length == ODD && managed.length == N && priv.length == N, "%s: each buffer has the length asked for (%lu, %lu, %lu)",
          what, (unsigned long)shared.length, (unsigned long)managed.length, (unsigned long)priv.length);
    CHECK(shared.storageMode == MTLStorageModeShared && managed.storageMode == MTLStorageModeManaged &&
          priv.storageMode == MTLStorageModePrivate, "%s: and the storage mode asked for (%lu, %lu, %lu)", what,
          (unsigned long)shared.storageMode, (unsigned long)managed.storageMode, (unsigned long)priv.storageMode);
    CHECK(shared.device == t->dev, "%s: and is the device's", what);
    CHECK(all_bytes(shared.contents, ODD, 0), "%s: a new shared buffer reads as zeroes", what);
    CHECK(all_bytes(managed.contents, N, 0), "%s: a new managed buffer reads as zeroes", what);
    /* and the GPU reads zeroes from each */
    if (!buf_copy_out(t, shared, out, N, what))
        return false;
    expect_bytes(out.contents, zero, N, "%s: the GPU reads zeroes from a new shared buffer", what);
    pat(out.contents, N, 801);
    if (!buf_copy_out(t, managed, out, N, what))
        return false;
    expect_bytes(out.contents, zero, N, "%s: the GPU reads zeroes from a new managed buffer", what);
    pat(out.contents, N, 802);
    if (!buf_copy_out(t, priv, out, N, what))
        return false;
    expect_bytes(out.contents, zero, N, "%s: the GPU reads zeroes from a new private buffer", what);
    amt_record("blit.buf.new", 'B', 0, out.contents, N);
    return true;
}

static bool blit_buf_contents(struct amt *t)
{
    const char *what = "blit.buf.contents";
    enum { N = 4096 };
    static uint8_t bytes[N];
    uint8_t want[N];

    pat(bytes, N, 810);
    memcpy(want, bytes, N);
    id<MTLBuffer> b = [t->dev newBufferWithBytes:bytes length:N options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = buf_shared(t, N, 811, what), src = buf_shared(t, 256, 812, what);
    NEED(b && b.contents && b.length == N, "%s: a buffer made of %d bytes", what, N);
    if (!out || !src)
        return false;
    uint8_t *const p = b.contents;

    CHECK(p != bytes, "%s: the buffer has memory of its own, not the bytes it was made of", what);
    expect_bytes(p, want, N, "%s: newBufferWithBytes: the buffer holds the bytes", what);
    memset(bytes, 0xee, N);         /* the program's bytes change; the buffer's must not */
    expect_bytes(p, want, N, "%s: and still holds them after the program changed its own copy", what);
    if (!buf_copy_out(t, b, out, N, what))
        return false;
    expect_bytes(out.contents, want, N, "%s: the GPU reads them from it", what);
    CHECK(b.contents == p, "%s: contents is the same pointer after a command buffer used the buffer", what);

    /* the CPU writes through contents; nothing else is needed for a shared buffer */
    pat(want, N, 813);
    memcpy(p, want, N);
    if (!buf_copy_out(t, b, out, N, what))
        return false;
    expect_bytes(out.contents, want, N, "%s: what the CPU wrote through contents, a later blit reads", what);
    pat(want + 1000, 600, 814);
    memcpy(p + 1000, want + 1000, 600);
    if (!buf_copy_out(t, b, out, N, what))
        return false;
    expect_bytes(out.contents, want, N, "%s: and again after a part of it was written", what);
    amt_record("blit.buf.contents.gpu", 'B', 0, out.contents, N);

    /* the GPU writes; the CPU reads through the same pointer */
    {
        BLIT_BEGIN(what);
        [blit copyFromBuffer:src sourceOffset:0 toBuffer:b destinationOffset:2048 size:256];
        [blit fillBuffer:b range:NSMakeRange(3000, 100) value:0xc3];
        BLIT_END(what);
    }
    memcpy(want + 2048, src.contents, 256);
    memset(want + 3000, 0xc3, 100);
    CHECK(b.contents == p, "%s: contents is still the same pointer", what);
    expect_bytes(p, want, N, "%s: what the GPU wrote into the buffer, the CPU reads through contents; the rest is as the CPU left it",
                 what);
    amt_record("blit.buf.contents.cpu", 'B', 0, p, N);
    return true;
}

/* A managed buffer: the CPU says what it changed (didModifyRange:), the GPU's writes arrive with synchronizeResource:. */
static bool blit_buf_managed(struct amt *t)
{
    const char *what = "blit.buf.managed";
    enum { N = 4096 };
    id<MTLBuffer> m = [t->dev newBufferWithLength:N options:MTLResourceStorageModeManaged];
    id<MTLBuffer> out = buf_shared(t, N, 820, what), src = buf_shared(t, 256, 821, what);
    uint8_t want[N];

    NEED(m && m.contents && m.length == N, "%s: a managed buffer of %d bytes", what, N);
    if (!out || !src)
        return false;
    uint8_t *const p = m.contents;

    pat(want, N, 822);
    memcpy(p, want, N);
    [m didModifyRange:NSMakeRange(0, N)];
    if (!buf_copy_out(t, m, out, N, what))
        return false;
    expect_bytes(out.contents, want, N, "%s: what the CPU wrote and declared with didModifyRange:, the GPU reads", what);

    pat(want + 1000, 500, 823);     /* a part of it, and only that part declared */
    memcpy(p + 1000, want + 1000, 500);
    [m didModifyRange:NSMakeRange(1000, 500)];
    if (!buf_copy_out(t, m, out, N, what))
        return false;
    expect_bytes(out.contents, want, N, "%s: and a part written later and declared alone", what);
    amt_record("blit.buf.managed.gpu", 'B', 0, out.contents, N);

    /* the GPU writes two ranges; the CPU reads after the synchronize has completed */
    {
        BLIT_BEGIN(what);
        [blit copyFromBuffer:src sourceOffset:0 toBuffer:m destinationOffset:2048 size:256];
        [blit fillBuffer:m range:NSMakeRange(3000, 100) value:0xc3];
        [blit synchronizeResource:m];
        BLIT_END(what);
    }
    memcpy(want + 2048, src.contents, 256);
    memset(want + 3000, 0xc3, 100);
    CHECK(m.contents == p, "%s: contents is the same pointer after the GPU wrote the buffer", what);
    expect_bytes(p, want, N, "%s: what the GPU wrote, the CPU reads after synchronizeResource:; the rest is as the CPU left it", what);
    amt_record("blit.buf.managed.cpu", 'B', 0, p, N);

    /* and the CPU again, after the GPU */
    pat(want + 8, 64, 824);
    memcpy(p + 8, want + 8, 64);
    [m didModifyRange:NSMakeRange(8, 64)];
    if (!buf_copy_out(t, m, out, N, what))
        return false;
    expect_bytes(out.contents, want, N, "%s: the GPU reads the CPU's next write, and its own earlier ones", what);
    return true;
}

/* A private buffer: the program has no pointer to it. Filled by blits and read back by a blit. */
static bool blit_buf_private(struct amt *t)
{
    const char *what = "blit.buf.private";
    enum { N = 4096 };
    id<MTLBuffer> p = [t->dev newBufferWithLength:N options:MTLResourceStorageModePrivate];
    id<MTLBuffer> out = buf_shared(t, N, 830, what), src = buf_shared(t, N, 831, what);
    uint8_t want[N];

    NEED(p && p.length == N && p.storageMode == MTLStorageModePrivate, "%s: a private buffer of %d bytes", what, N);
    if (!out || !src)
        return false;
    memset(want, 0, N);             /* (a new buffer is zeroes: blit.buf.new) */
    BLIT_BEGIN(what);
    copy_bb(blit, src, src.contents, 0, p, want, 256, 1024);
    [blit fillBuffer:p range:NSMakeRange(2048, 512) value:0x7e];
    memset(want + 2048, 0x7e, 512);
    copy_bb(blit, p, want, 256, p, want, 3072, 512);        /* within the private buffer */
    copy_bb(blit, src, src.contents, 4000, p, want, 4, 96);
    [blit copyFromBuffer:p sourceOffset:0 toBuffer:out destinationOffset:0 size:N];
    BLIT_END(what);
    expect_bytes(out.contents, want, N, "%s: two copies into it, a fill and a copy within it, read back by a copy out of it", what);
    amt_record("blit.buf.private", 'B', 0, out.contents, N);
    return true;
}

/*
 * A buffer of the program's own pages (newBufferWithBytesNoCopy:): the GPU reads and writes the program's memory.
 * 64 KiB is whole pages on a machine with pages of 4 KiB and on one with pages of 16 KiB.
 */
enum { NOCOPY_N = 65536 };

static bool nocopy_use(struct amt *t, id<MTLBuffer> nc, uint8_t *mem, uint8_t *want, const char *what)
{
    id<MTLBuffer> out = buf_shared(t, NOCOPY_N, 840, what), src = buf_shared(t, 8192, 841, what);

    NEED(nc, "%s: a buffer made of %d bytes of the program's own pages", what, NOCOPY_N);
    if (!out || !src)
        return false;
    CHECK(nc.contents == mem, "%s: its contents is the program's pointer", what);
    CHECK(nc.length == NOCOPY_N && nc.storageMode == MTLStorageModeShared, "%s: its length is %lu and it is shared", what,
          (unsigned long)nc.length);
    if (!buf_copy_out(t, nc, out, NOCOPY_N, what))
        return false;
    expect_bytes(out.contents, want, NOCOPY_N, "%s: the GPU reads what the program's memory holds", what);
    {
        BLIT_BEGIN(what);
        copy_bb(blit, src, src.contents, 0, nc, want, 14336, 8192);     /* across the end of a page of either size */
        [blit fillBuffer:nc range:NSMakeRange(40000, 4096) value:0x3c];
        memset(want + 40000, 0x3c, 4096);
        BLIT_END(what);
    }
    expect_bytes(mem, want, NOCOPY_N, "%s: what the GPU wrote is in the program's own memory, and nothing else changed there", what);
    amt_record("blit.buf.nocopy.cpu", 'B', 0, mem, NOCOPY_N);
    pat(want + 50000, 10000, 842);      /* the program writes its memory again; the GPU reads it */
    memcpy(mem + 50000, want + 50000, 10000);
    if (!buf_copy_out(t, nc, out, NOCOPY_N, what))
        return false;
    expect_bytes(out.contents, want, NOCOPY_N, "%s: and what the program then wrote there, the GPU reads", what);
    amt_record("blit.buf.nocopy.gpu", 'B', 0, out.contents, NOCOPY_N);
    return true;
}

static bool blit_buf_nocopy_readonly(struct amt *t)
{
    const char *what = "blit.buf.nocopy_readonly";
    uint8_t *mem = mmap(NULL, NOCOPY_N, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    uint8_t *want = malloc(NOCOPY_N);
    id<MTLBuffer> out = buf_shared(t, NOCOPY_N, 847, what);

    NEED(mem != MAP_FAILED && want && out, "%s: pages, a model and a destination", what);
    pat(mem, NOCOPY_N, 848);
    memcpy(want, mem, NOCOPY_N);
    NEED(!mprotect(mem, NOCOPY_N, PROT_READ), "%s: the source pages are read-only", what);
    id<MTLBuffer> nc = [t->dev newBufferWithBytesNoCopy:mem length:NOCOPY_N options:MTLResourceStorageModeShared deallocator:nil];
    NEED(nc, "%s: the card accepts a read-only host allocation as a read-only GPU mapping", what);
    if (buf_copy_out(t, nc, out, NOCOPY_N, what))
        expect_bytes(out.contents, want, NOCOPY_N, "%s: the GPU reads every byte of the read-only allocation", what);
    free(want);
    munmap(mem, NOCOPY_N);
    return true;
}

static bool blit_buf_nocopy_large(struct amt *t)
{
    const char *what = "blit.buf.nocopy_large";
    const size_t bytes = 3840u * 2160u * 4u;       /* the backing Core Animation first makes in WindowServer */
    uint8_t *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    uint8_t *want = malloc(bytes);
    id<MTLBuffer> out = buf_shared(t, bytes, 844, what);

    NEED(mem != MAP_FAILED && want && out, "%s: %zu bytes of program pages and a destination", what, bytes);
    pat(mem, bytes, 845);
    memcpy(want, mem, bytes);
    id<MTLBuffer> nc = [t->dev newBufferWithBytesNoCopy:mem length:bytes options:MTLResourceStorageModeShared deallocator:nil];
    NEED(nc, "%s: the card takes the whole 3840 x 2160 BGRA allocation", what);
    if (buf_copy_out(t, nc, out, bytes, what))
        expect_bytes(out.contents, want, bytes, "%s: every byte of the large host allocation was read by the card", what);
    {
        BLIT_BEGIN(what);
        [blit fillBuffer:nc range:NSMakeRange(31 * 4096, 4096) value:0xa6];
        memset(want + 31 * 4096, 0xa6, 4096);
        BLIT_END(what);
    }
    expect_bytes(mem, want, bytes, "%s: a write across a page in the large host allocation arrives in the program's memory", what);
    free(want);
    munmap(mem, bytes);
    return true;
}

static bool blit_buf_nocopy_untouched(struct amt *t)
{
    const char *what = "blit.buf.nocopy_untouched";
    const size_t bytes = 3840u * 2160u * 4u;
    uint8_t *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    id<MTLBuffer> out = buf_shared(t, bytes, 846, what);

    NEED(mem != MAP_FAILED && out, "%s: untouched anonymous pages and a destination", what);
    id<MTLBuffer> nc = [t->dev newBufferWithBytesNoCopy:mem length:bytes options:MTLResourceStorageModeShared deallocator:nil];
    NEED(nc, "%s: the card accepts pages the program has never read or written", what);
    {
        BLIT_BEGIN(what);
        [blit fillBuffer:nc range:NSMakeRange(0, bytes) value:0x5a];
        BLIT_END(what);
    }
    if (buf_copy_out(t, nc, out, bytes, what)) {
        size_t bad = 0;
        for (size_t i = 0; i < bytes; i += 4096)
            bad += ((const uint8_t *)out.contents)[i] != 0x5a;
        CHECK(!bad, "%s: every page of the previously untouched allocation holds the GPU's fill (%zu wrong)", what, bad);
    }
    munmap(mem, bytes);
    return true;
}

static bool blit_buf_nocopy(struct amt *t)
{
    const char *what = "blit.buf.nocopy";
    uint8_t *mem = mmap(NULL, NOCOPY_N, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    NSMutableData *model = [NSMutableData dataWithLength:NOCOPY_N];
    NSMutableData *log = [NSMutableData dataWithLength:3 * sizeof(int)];    /* calls, with the pointer, with the length */
    dispatch_semaphore_t freed = dispatch_semaphore_create(0);
    uint8_t *want = model.mutableBytes;
    bool made = false;
    int seen[3];

    NEED(mem != MAP_FAILED, "%s: %d bytes of pages from mmap", what, NOCOPY_N);
    pat(mem, NOCOPY_N, 843);
    memcpy(want, mem, NOCOPY_N);
    @autoreleasepool {
        id<MTLBuffer> nc = [t->dev newBufferWithBytesNoCopy:mem length:NOCOPY_N options:MTLResourceStorageModeShared
                                                deallocator:^(void *pointer, NSUInteger length) {
            @synchronized (log) {
                int *l = log.mutableBytes;

                l[0]++;
                l[1] += pointer == mem;
                l[2] += length == NOCOPY_N;
            }
            dispatch_semaphore_signal(freed);
        }];
        made = nc != nil;
        nocopy_use(t, nc, mem, want, what);
        nc = nil;
    }
    if (!made) {
        munmap(mem, NOCOPY_N);
        return false;
    }
    /* the program has released the buffer, and every command buffer that used it has completed */
    const bool called = !dispatch_semaphore_wait(freed, SECONDS(5));
    CHECK(called, "%s: the deallocator is called once the buffer is released (within 5 s)", what);
    if (!called)
        return false;               /* (the pages stay: the buffer may still be there) */
    dispatch_semaphore_wait(freed, dispatch_time(DISPATCH_TIME_NOW, 20 * (int64_t)NSEC_PER_MSEC));     /* a second call would arrive now */
    @synchronized (log) {
        memcpy(seen, log.bytes, sizeof(seen));
    }
    CHECK(seen[0] == 1 && seen[1] == 1 && seen[2] == 1, "%s: called once, with the program's pointer and length (%d call(s))", what,
          seen[0]);
    expect_bytes(mem, want, NOCOPY_N, "%s: the memory is the program's again and holds what it held", what);
    munmap(mem, NOCOPY_N);
    return true;
}

/* --- 7. command buffers ---------------------------------------------------------------------------------------- */

static bool blit_cb_status(struct amt *t)
{
    const char *what = "blit.cb.status";
    enum { N = 256 };
    id<MTLBuffer> src = buf_shared(t, N, 900, what), dst = buf_shared(t, N, 901, what);
    uint8_t seen[4];

    if (!src || !dst)
        return false;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    NEED(cb, "%s: a command buffer", what);
    seen[0] = (uint8_t)cb.status;
    CHECK(cb.status == MTLCommandBufferStatusNotEnqueued, "%s: a new command buffer is not enqueued (status %lu)", what,
          (unsigned long)cb.status);
    CHECK(!cb.error, "%s: and has no error", what);
    CHECK(cb.device == t->dev, "%s: its device is the device", what);
    CHECK(cb.commandQueue == t->queue, "%s: its queue is the queue it came from", what);
    CHECK(cb.retainedReferences, "%s: it retains what it refers to", what);
    cb.label = @"amt blit status";
    CHECK([cb.label isEqualToString:@"amt blit status"], "%s: it has the label it was given", what);
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    NEED(blit, "%s: a blit encoder", what);
    blit.label = @"amt blit encoder";
    const bool encoder_ok = [blit.label isEqualToString:@"amt blit encoder"] && blit.device == t->dev;
    [blit copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:0 size:N];
    [blit endEncoding];
    CHECK(encoder_ok, "%s: the encoder has its label and the device", what);
    CHECK(cb.status == MTLCommandBufferStatusNotEnqueued, "%s: still not enqueued after encoding (status %lu)", what,
          (unsigned long)cb.status);
    [cb enqueue];
    seen[1] = (uint8_t)cb.status;
    CHECK(cb.status == MTLCommandBufferStatusEnqueued, "%s: enqueued after enqueue (status %lu)", what, (unsigned long)cb.status);
    [cb commit];
    MTLCommandBufferStatus s = cb.status;
    CHECK(s >= MTLCommandBufferStatusCommitted && s <= MTLCommandBufferStatusCompleted, "%s: committed or later after commit (status %lu)",
          what, (unsigned long)s);
    amt_note("%s: status %lu right after commit", what, (unsigned long)s);
    [cb waitUntilScheduled];
    s = cb.status;
    seen[2] = s >= MTLCommandBufferStatusScheduled;
    CHECK(s == MTLCommandBufferStatusScheduled || s == MTLCommandBufferStatusCompleted,
          "%s: scheduled or completed after waitUntilScheduled (status %lu)", what, (unsigned long)s);
    [cb waitUntilCompleted];
    seen[3] = (uint8_t)cb.status;
    CHECK(cb.status == MTLCommandBufferStatusCompleted, "%s: completed after waitUntilCompleted (status %lu)", what,
          (unsigned long)cb.status);
    CHECK(!cb.error, "%s: and has no error (%s)", what, cb.error ? cb.error.localizedDescription.UTF8String : "none");
    CHECK(cb.GPUStartTime > 0 && cb.GPUEndTime > 0 && cb.GPUStartTime <= cb.GPUEndTime,
          "%s: GPUStartTime and GPUEndTime are set, the start not after the end (%.6f, %.6f)", what, cb.GPUStartTime, cb.GPUEndTime);
    [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted && [cb.label isEqualToString:@"amt blit status"],
          "%s: a second waitUntilCompleted returns, the status and the label stay", what);
    expect_bytes(dst.contents, src.contents, N, "%s: and it did its copy", what);
    amt_record("blit.cb.status", 'B', 0, seen, sizeof(seen));

    /* committed without enqueue; with no encoder at all; with an encoder that encodes nothing */
    id<MTLCommandBuffer> empty = [t->queue commandBuffer], idle = [t->queue commandBuffer];
    NEED(empty && idle, "%s: two more command buffers", what);
    blit = [idle blitCommandEncoder];
    NEED(blit, "%s: a blit encoder", what);
    [blit endEncoding];
    [empty commit];
    [idle commit];
    [idle waitUntilCompleted];
    [empty waitUntilCompleted];
    CHECK(empty.status == MTLCommandBufferStatusCompleted && !empty.error, "%s: a command buffer with nothing in it completes (status %lu)",
          what, (unsigned long)empty.status);
    CHECK(idle.status == MTLCommandBufferStatusCompleted && !idle.error,
          "%s: a command buffer whose only encoder encoded nothing completes (status %lu)", what, (unsigned long)idle.status);
    return true;
}

/* What the handlers of a command buffer saw. They run on threads of Metal's: everything under the lock of `log`. */
enum { HANDLERS = 3 };

struct handler_log {
    int next;                                   /* the number the next handler to run takes: 1, 2, ... */
    int scheduled_at[HANDLERS], completed_at[HANDLERS];
    int scheduled_calls[HANDLERS], completed_calls[HANDLERS];
    int scheduled_status[HANDLERS], completed_status[HANDLERS];
    int completed_error[HANDLERS];
    int other_buffer;                           /* handlers that were given another command buffer */
};

static bool blit_cb_handlers(struct amt *t)
{
    const char *what = "blit.cb.handlers";
    enum { N = 256 };
    id<MTLBuffer> src = buf_shared(t, N, 910, what), dst = buf_shared(t, N, 911, what);
    NSMutableData *log = [NSMutableData dataWithLength:sizeof(struct handler_log)];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    struct handler_log l;

    if (!src || !dst)
        return false;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    NEED(cb && blit, "%s: a command buffer and a blit encoder", what);
    [blit copyFromBuffer:src sourceOffset:0 toBuffer:dst destinationOffset:0 size:N];
    [blit endEncoding];
    const uintptr_t expect = (uintptr_t)(__bridge void *)cb;      /* (a number: the handlers do not hold the command buffer) */
    for (int i = 0; i < HANDLERS; i++) {
        [cb addScheduledHandler:^(id<MTLCommandBuffer> b) {
            @synchronized (log) {
                struct handler_log *h = log.mutableBytes;

                h->scheduled_at[i] = ++h->next;
                h->scheduled_calls[i]++;
                h->scheduled_status[i] = (int)b.status;
                h->other_buffer += (uintptr_t)(__bridge void *)b != expect;
            }
        }];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
            @synchronized (log) {
                struct handler_log *h = log.mutableBytes;

                h->completed_at[i] = ++h->next;
                h->completed_calls[i]++;
                h->completed_status[i] = (int)b.status;
                h->completed_error[i] = b.error != nil;
                h->other_buffer += (uintptr_t)(__bridge void *)b != expect;
            }
            dispatch_semaphore_signal(done);
        }];
    }
    @synchronized (log) {
        memcpy(&l, log.bytes, sizeof(l));
    }
    CHECK(!l.next, "%s: no handler is called before commit", what);
    [cb commit];
    [cb waitUntilCompleted];
    @synchronized (log) {
        memcpy(&l, log.bytes, sizeof(l));
    }
    amt_note("%s: when waitUntilCompleted returned, %d of the %d handlers had been called", what, l.next, 2 * HANDLERS);
    bool in_time = true;
    for (int i = 0; i < HANDLERS; i++)
        in_time &= !dispatch_semaphore_wait(done, SECONDS(5));
    CHECK(in_time, "%s: the %d completed handlers are called within 5 s of completion", what, HANDLERS);
    usleep(10000);                  /* a handler called twice would be called again about now */
    @synchronized (log) {
        memcpy(&l, log.bytes, sizeof(l));
    }
    bool once = true, order = true, before = true, status = true, sched_status = true;
    for (int i = 0; i < HANDLERS; i++) {
        once &= l.scheduled_calls[i] == 1 && l.completed_calls[i] == 1;
        if (i) {
            order &= l.scheduled_at[i] > l.scheduled_at[i - 1] && l.completed_at[i] > l.completed_at[i - 1];
        }
        for (int j = 0; j < HANDLERS; j++)
            before &= l.scheduled_at[i] < l.completed_at[j];
        status &= l.completed_status[i] == (int)MTLCommandBufferStatusCompleted && !l.completed_error[i];
        sched_status &= l.scheduled_status[i] >= (int)MTLCommandBufferStatusScheduled &&
                        l.scheduled_status[i] <= (int)MTLCommandBufferStatusCompleted;
    }
    CHECK(once, "%s: each of the %d scheduled and %d completed handlers is called exactly once (%d,%d,%d and %d,%d,%d)", what, HANDLERS,
          HANDLERS, l.scheduled_calls[0], l.scheduled_calls[1], l.scheduled_calls[2], l.completed_calls[0], l.completed_calls[1],
          l.completed_calls[2]);
    CHECK(before, "%s: every scheduled handler before every completed handler", what);
    CHECK(order, "%s: each kind in the order the handlers were added (scheduled %d,%d,%d; completed %d,%d,%d)", what, l.scheduled_at[0],
          l.scheduled_at[1], l.scheduled_at[2], l.completed_at[0], l.completed_at[1], l.completed_at[2]);
    CHECK(status, "%s: a completed handler sees the status completed and no error (%d,%d,%d)", what, l.completed_status[0],
          l.completed_status[1], l.completed_status[2]);
    CHECK(sched_status, "%s: a scheduled handler sees the status scheduled or completed (%d,%d,%d)", what, l.scheduled_status[0],
          l.scheduled_status[1], l.scheduled_status[2]);
    CHECK(!l.other_buffer, "%s: every handler is given the command buffer it was added to", what);
    expect_bytes(dst.contents, src.contents, N, "%s: and the command buffer did its copy", what);
    const uint8_t rec[4] = { (uint8_t)once, (uint8_t)before, (uint8_t)order, (uint8_t)status };
    amt_record("blit.cb.handlers", 'B', 0, rec, sizeof(rec));
    return true;
}

/*
 * A program may let go of a resource once it has encoded its use: the command buffer holds it until it has run.
 * Here a buffer and a texture are released right after encoding, other resources of their sizes are made (they
 * would take the memory if it had been given back), and then the command buffer is committed.
 */
static bool blit_cb_release(struct amt *t)
{
    const char *what = "blit.cb.release";
    enum { N = 4096, PIXELS = 16 * 16 * 4 };
    id<MTLBuffer> out = buf_shared(t, N + PIXELS, 920, what);
    uint8_t want[N + PIXELS];
    __weak id<MTLBuffer> weak_buffer = nil;
    __weak id<MTLTexture> weak_texture = nil;
    bool encoded = false;

    if (!out)
        return false;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    NEED(cb && cb.retainedReferences, "%s: a command buffer that retains what it refers to", what);
    @autoreleasepool {
        AmtBlitImage *im = img_make(t, MTLTextureType2D, &F_RGBA8, 16, 16, 1, 1, 1, PRIV, READ, 921, true, what);
        id<MTLBuffer> src = buf_shared(t, N, 922, what);
        id<MTLBlitCommandEncoder> blit = im && src ? [cb blitCommandEncoder] : nil;

        if (blit) {
            memcpy(want, src.contents, N);
            memcpy(want + N, img_px(im, 0, 0), PIXELS);
            [blit copyFromBuffer:src sourceOffset:0 toBuffer:out destinationOffset:0 size:N];
            [blit copyFromTexture:im.tex sourceSlice:0 sourceLevel:0 sourceOrigin:ORG(0, 0, 0) sourceSize:SZ(16, 16, 1)
                         toBuffer:out destinationOffset:N destinationBytesPerRow:16 * 4 destinationBytesPerImage:PIXELS];
            [blit endEncoding];
            weak_buffer = src;
            weak_texture = im.tex;
            encoded = true;
        }
    }
    NEED(encoded, "%s: a copy from a buffer and a copy from a texture encoded", what);
    /* the program's references are gone. Not committed unless the command buffer has its own: it would use freed memory. */
    NEED(weak_buffer != nil && weak_texture != nil, "%s: the buffer and the texture the program released after encoding are still "
         "there: the command buffer holds them", what);
    @autoreleasepool {
        for (uint32_t i = 0; i < 4; i++) {
            id<MTLBuffer> other = buf_shared(t, N, 930 + i, what);
            AmtBlitImage *im = img_make(t, MTLTextureType2D, &F_RGBA8, 16, 16, 1, 1, 1, PRIV, READ, 940 + i, true, what);

            if (!other || !im)
                return false;
        }
    }
    if (!amt_commit_wait(cb, what))
        return false;
    expect_bytes(out.contents, want, N + PIXELS, "%s: the command buffer copied what the released buffer and texture held", what);
    amt_record("blit.cb.release", 'B', 0, out.contents, N + PIXELS);
    return true;
}

/* commandBufferWithUnretainedReferences: the program keeps the resources until the command buffer has completed. */
static bool blit_cb_unretained(struct amt *t)
{
    const char *what = "blit.cb.unretained";
    enum { N = 1024, PIXELS = 16 * 16 * 4 };
    id<MTLBuffer> src = buf_shared(t, N, 950, what), out = buf_shared(t, N + PIXELS, 951, what);
    AmtBlitImage *im = img_make(t, MTLTextureType2D, &F_RGBA8, 16, 16, 1, 1, 1, PRIV, READ, 952, true, what);
    uint8_t want[N + PIXELS];

    if (!src || !out || !im)
        return false;
    id<MTLCommandBuffer> cb = [t->queue commandBufferWithUnretainedReferences];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    NEED(cb && blit, "%s: a command buffer with unretained references and a blit encoder", what);
    memcpy(want, src.contents, N);
    memcpy(want + N, img_px(im, 0, 0), PIXELS);
    [blit copyFromBuffer:src sourceOffset:0 toBuffer:out destinationOffset:0 size:N];
    [blit copyFromTexture:im.tex sourceSlice:0 sourceLevel:0 sourceOrigin:ORG(0, 0, 0) sourceSize:SZ(16, 16, 1)
                 toBuffer:out destinationOffset:N destinationBytesPerRow:16 * 4 destinationBytesPerImage:PIXELS];
    [blit endEncoding];
    CHECK(!cb.retainedReferences, "%s: it says it does not retain what it refers to", what);
    CHECK(cb.commandQueue == t->queue && cb.device == t->dev, "%s: it has the queue and the device", what);
    if (!amt_commit_wait(cb, what))
        return false;
    expect_bytes(out.contents, want, N + PIXELS, "%s: it copied from a buffer and a texture the program kept", what);
    amt_record("blit.cb.unretained", 'B', 0, out.contents, N + PIXELS);
    return true;
}

/*
 * 200 command buffers committed without waiting for any, then all waited for. Each copies one cell of a buffer into
 * the next: the last cell holds what the first held only if they ran in the order they were committed.
 */
static bool blit_cb_many(struct amt *t)
{
    const char *what = "blit.cb.many";
    enum { COUNT_CB = 200, CELL = 16, N = (COUNT_CB + 1) * CELL };
    id<MTLBuffer> buf = buf_shared(t, N, 960, what);
    NSMutableArray<id<MTLCommandBuffer>> *all = [NSMutableArray array];
    uint8_t want[N];
    int completed = 0;

    if (!buf)
        return false;
    for (int i = 0; i <= COUNT_CB; i++)
        memcpy(want + i * CELL, buf.contents, CELL);
    for (int i = 0; i < COUNT_CB; i++) {
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

        if (!cb || !blit)
            break;
        [blit copyFromBuffer:buf sourceOffset:i * CELL toBuffer:buf destinationOffset:(i + 1) * CELL size:CELL];
        [blit endEncoding];
        [cb commit];
        [all addObject:cb];
    }
    for (id<MTLCommandBuffer> cb in all) {
        [cb waitUntilCompleted];
        completed += cb.status == MTLCommandBufferStatusCompleted && !cb.error;
    }
    CHECK(all.count == COUNT_CB && completed == COUNT_CB, "%s: %d command buffers committed without waiting all completed without an "
          "error (%lu committed, %d completed)", what, COUNT_CB, (unsigned long)all.count, completed);
    expect_bytes(buf.contents, want, N, "%s: they ran in the order they were committed: each copied what the one before it wrote", what);
    amt_record("blit.cb.many", 'B', 0, buf.contents, N);
    return true;
}

/*
 * Four threads commit to one queue at once. Each has a lane of the buffer and copies cell after cell along it, a
 * command buffer for each copy; a lane is right only if that thread's command buffers ran in its order.
 * (The threads check nothing themselves: the checks of amt.h are the main thread's.)
 */
static bool blit_cb_threads(struct amt *t)
{
    const char *what = "blit.cb.threads";
    enum { THREADS = 4, PER = 24, CELL = 16, LANE = (PER + 1) * CELL };
    id<MTLBuffer> buf = buf_shared(t, THREADS * LANE, 970, what);
    NSMutableData *result = [NSMutableData dataWithLength:THREADS * sizeof(int)];
    dispatch_group_t group = dispatch_group_create();
    dispatch_semaphore_t gate = dispatch_semaphore_create(0);
    id<MTLCommandQueue> queue = t->queue;
    uint8_t want[THREADS * LANE];
    int completed[THREADS];

    if (!buf)
        return false;
    for (int i = 0; i < THREADS; i++)
        for (int k = 0; k <= PER; k++)
            memcpy(want + i * LANE + k * CELL, (const uint8_t *)buf.contents + i * LANE, CELL);
    for (int i = 0; i < THREADS; i++) {
        dispatch_group_enter(group);
        [NSThread detachNewThreadWithBlock:^{
            @autoreleasepool {
                NSMutableArray<id<MTLCommandBuffer>> *mine = [NSMutableArray array];
                int ok = 0;

                dispatch_semaphore_wait(gate, SECONDS(5));
                for (int k = 0; k < PER; k++) {
                    id<MTLCommandBuffer> cb = [queue commandBuffer];
                    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

                    if (!cb || !blit)
                        break;
                    [blit copyFromBuffer:buf sourceOffset:i * LANE + k * CELL toBuffer:buf destinationOffset:i * LANE + (k + 1) * CELL
                                    size:CELL];
                    [blit endEncoding];
                    [cb commit];
                    [mine addObject:cb];
                }
                for (id<MTLCommandBuffer> cb in mine) {
                    [cb waitUntilCompleted];
                    ok += cb.status == MTLCommandBufferStatusCompleted && !cb.error;
                }
                @synchronized (result) {
                    ((int *)result.mutableBytes)[i] = ok;
                }
            }
            dispatch_group_leave(group);
        }];
    }
    for (int i = 0; i < THREADS; i++)
        dispatch_semaphore_signal(gate);
    NEED(!dispatch_group_wait(group, SECONDS(20)), "%s: the %d threads have committed and waited for their command buffers within 20 s",
         what, THREADS);
    @synchronized (result) {
        memcpy(completed, result.bytes, sizeof(completed));
    }
    CHECK(completed[0] == PER && completed[1] == PER && completed[2] == PER && completed[3] == PER,
          "%s: every thread's %d command buffers completed without an error (%d, %d, %d, %d)", what, PER, completed[0], completed[1],
          completed[2], completed[3]);
    expect_bytes(buf.contents, want, THREADS * LANE, "%s: every thread's command buffers ran in the order it committed them", what);
    amt_record("blit.cb.threads", 'B', 0, buf.contents, THREADS * LANE);
    return true;
}

/* Two queues of one device. Across queues there is no order, so the program waits where it needs one. */
static bool blit_cb_queues(struct amt *t)
{
    const char *what = "blit.cb.queues";
    enum { CELL = 16, PAIRS = 10, N = 2 * PAIRS * CELL };
    id<MTLCommandQueue> other = [t->dev newCommandQueue];
    id<MTLBuffer> a = buf_shared(t, CELL, 980, what), b = buf_shared(t, CELL, 981, what), c = buf_shared(t, CELL, 982, what);
    id<MTLBuffer> src = buf_shared(t, N, 983, what), dst = buf_shared(t, N, 984, what);
    NSMutableArray<id<MTLCommandBuffer>> *all = [NSMutableArray array];
    int completed = 0, right_queue = 0;

    NEED(other && other != t->queue && other.device == t->dev, "%s: a second command queue of the device", what);
    if (!a || !b || !c || !src || !dst)
        return false;
    /* one queue writes, the other reads what it wrote */
    id<MTLCommandBuffer> first = [t->queue commandBuffer], second = [other commandBuffer];
    NEED(first && second, "%s: a command buffer of each queue", what);
    id<MTLBlitCommandEncoder> blit = [first blitCommandEncoder];
    NEED(blit, "%s: a blit encoder of the first queue", what);
    CHECK(first.commandQueue == t->queue && second.commandQueue == other, "%s: each command buffer names its own queue", what);
    [blit copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:CELL];
    [blit endEncoding];
    if (!amt_commit_wait(first, what))
        return false;
    blit = [second blitCommandEncoder];
    NEED(blit, "%s: a blit encoder of the second queue", what);
    [blit copyFromBuffer:b sourceOffset:0 toBuffer:c destinationOffset:0 size:CELL];
    [blit endEncoding];
    if (!amt_commit_wait(second, what))
        return false;
    expect_bytes(c.contents, a.contents, CELL, "%s: a command buffer of the second queue reads what one of the first wrote", what);

    /* both at once: command buffers of the two queues in turn, each with a cell of its own, none waited for */
    for (int i = 0; i < 2 * PAIRS; i++) {
        id<MTLCommandQueue> queue = i & 1 ? other : t->queue;
        id<MTLCommandBuffer> cb = [queue commandBuffer];

        blit = [cb blitCommandEncoder];
        if (!cb || !blit)
            break;
        [blit copyFromBuffer:src sourceOffset:i * CELL toBuffer:dst destinationOffset:i * CELL size:CELL];
        [blit endEncoding];
        right_queue += cb.commandQueue == queue;
        [cb commit];
        [all addObject:cb];
    }
    for (id<MTLCommandBuffer> cb in all) {
        [cb waitUntilCompleted];
        completed += cb.status == MTLCommandBufferStatusCompleted && !cb.error;
    }
    CHECK(all.count == 2 * PAIRS && completed == 2 * PAIRS && right_queue == 2 * PAIRS,
          "%s: %d command buffers committed to the two queues in turn all completed (%d)", what, 2 * PAIRS, completed);
    expect_bytes(dst.contents, src.contents, N, "%s: and each did its copy", what);
    amt_record("blit.cb.queues", 'B', 0, dst.contents, N);
    return true;
}

/*
 * enqueue fixes the order of execution, commit does not: two command buffers are enqueued first, second and
 * committed second, first. The second copies b into c, the first a into b; c ends up with a's bytes only if the
 * second ran after the first.
 */
static bool blit_cb_order(struct amt *t)
{
    const char *what = "blit.cb.order";
    enum { N = 64 };
    id<MTLBuffer> a = buf_shared(t, N, 990, what), b = buf_shared(t, N, 991, what), c = buf_shared(t, N, 992, what);
    uint8_t c_before[N];

    if (!a || !b || !c)
        return false;
    memcpy(c_before, c.contents, N);
    id<MTLCommandBuffer> first = [t->queue commandBuffer], second = [t->queue commandBuffer];
    NEED(first && second, "%s: two command buffers", what);
    [first enqueue];
    [second enqueue];
    CHECK(first.status == MTLCommandBufferStatusEnqueued && second.status == MTLCommandBufferStatusEnqueued,
          "%s: both are enqueued before anything is encoded in them", what);
    id<MTLBlitCommandEncoder> blit = [second blitCommandEncoder], other = nil;
    if (blit) {
        [blit copyFromBuffer:b sourceOffset:0 toBuffer:c destinationOffset:0 size:N];
        [blit endEncoding];
        other = [first blitCommandEncoder];
        if (other) {
            [other copyFromBuffer:a sourceOffset:0 toBuffer:b destinationOffset:0 size:N];
            [other endEncoding];
        }
    }
    if (!blit || !other) {
        /* (what is enqueued must be committed: the queue would wait for it for ever, and every later test with it) */
        [first commit];
        [second commit];
        NEED(0, "%s: a blit encoder in each of the two", what);
    }
    [second commit];
    usleep(20000);                  /* time enough for the second to run, if it did not wait for the first */
    const MTLCommandBufferStatus held = second.status;
    CHECK(held >= MTLCommandBufferStatusCommitted && held < MTLCommandBufferStatusCompleted && !memcmp(c.contents, c_before, N),
          "%s: the second, committed first, has not run while the first is not committed (status %lu)", what, (unsigned long)held);
    [first commit];
    [second waitUntilCompleted];
    [first waitUntilCompleted];
    CHECK(first.status == MTLCommandBufferStatusCompleted && !first.error && second.status == MTLCommandBufferStatusCompleted &&
          !second.error, "%s: both completed without an error", what);
    expect_bytes(b.contents, a.contents, N, "%s: the first copied a into b", what);
    expect_bytes(c.contents, a.contents, N, "%s: the second ran after it: c holds what the first wrote into b", what);
    amt_record("blit.cb.order", 'B', 0, c.contents, N);
    return true;
}

/* --- 8. errors a program can cause legally --------------------------------------------------------------------- */

static NSString *const g_lib_broken =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void blit_broken(uint3 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    this is not Metal;\n"
     "}\n";

static NSString *const g_lib_warning =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "#warning blit: a warning and nothing else\n"
     "kernel void blit_warned(uint3 gid [[thread_position_in_grid]])\n"
     "{\n"
     "    int unused;\n"
     "}\n";

static NSString *const g_lib_three =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct LibOut {\n"
     "    float4 position [[position]];\n"
     "};\n"
     "static float4 blit_lib_helper(float4 v)\n"
     "{\n"
     "    return v * 0.5;\n"
     "}\n"
     "vertex LibOut blit_lib_vertex(uint vid [[vertex_id]])\n"
     "{\n"
     "    LibOut out;\n"
     "    out.position = float4(float(vid), 0.0, 0.0, 1.0);\n"
     "    return out;\n"
     "}\n"
     "fragment float4 blit_lib_fragment(LibOut in [[stage_in]])\n"
     "{\n"
     "    return blit_lib_helper(in.position);\n"
     "}\n"
     "kernel void blit_lib_kernel(uint3 gid [[thread_position_in_grid]])\n"
     "{\n"
     "}\n";

static bool blit_lib(struct amt *t)
{
    const char *what = "blit.lib";
    NSError *error = nil;

    /* a source that does not compile: no library, and an error that says so */
    id<MTLLibrary> broken = [t->dev newLibraryWithSource:g_lib_broken options:nil error:&error];
    CHECK(!broken, "%s: a source that does not compile gives no library", what);
    CHECK(error && [error.domain isEqualToString:MTLLibraryErrorDomain], "%s: and an error of MTLLibraryErrorDomain (%s)", what,
          error ? error.domain.UTF8String : "no error");
    CHECK(error && error.code == MTLLibraryErrorCompileFailure, "%s: whose code is MTLLibraryErrorCompileFailure (%ld)", what,
          error ? (long)error.code : -1L);
    CHECK(error && error.localizedDescription.length, "%s: and which says something", what);
    if (error)
        amt_note("%s: %s", what, [error.localizedDescription componentsSeparatedByString:@"\n"].firstObject.UTF8String);
    broken = [t->dev newLibraryWithSource:g_lib_broken options:nil error:NULL];
    CHECK(!broken, "%s: no library either when the program has no place for the error", what);

    /*
     * a source with a warning and nothing worse: a library. Metal may hand out an error object that carries the
     * warning (MTLLibraryErrorCompileWarning) or none; both are right.
     */
    error = nil;
    id<MTLLibrary> warned = [t->dev newLibraryWithSource:g_lib_warning options:nil error:&error];
    NEED(warned, "%s: a source with a warning and no error gives a library (%s)", what,
         error ? error.localizedDescription.UTF8String : "no error given");
    CHECK(!error || ([error.domain isEqualToString:MTLLibraryErrorDomain] && error.code == MTLLibraryErrorCompileWarning),
          "%s: with no error object, or one of MTLLibraryErrorDomain whose code is MTLLibraryErrorCompileWarning (%s)", what,
          error ? error.description.UTF8String : "none");
    amt_note("%s: for the warning Metal gave %s", what, error ? "an error object" : "no error object");
    id<MTLFunction> warned_function = [warned newFunctionWithName:@"blit_warned"];
    CHECK(warned_function && warned_function.functionType == MTLFunctionTypeKernel, "%s: and the library has its function", what);

    /* the functions of a library, and a name that is not one */
    id<MTLLibrary> lib = amt_library(t, g_lib_three, what);
    if (!lib)
        return false;
    NSSet<NSString *> *names = [NSSet setWithArray:lib.functionNames ?: @[]];
    NSSet<NSString *> *expected = [NSSet setWithArray:@[ @"blit_lib_vertex", @"blit_lib_fragment", @"blit_lib_kernel" ]];
    CHECK(lib.functionNames.count == 3 && [names isEqualToSet:expected], "%s: functionNames are the vertex, the fragment and the kernel "
          "function, in some order (%s)", what, [lib.functionNames componentsJoinedByString:@", "].UTF8String);
    id<MTLFunction> vs = [lib newFunctionWithName:@"blit_lib_vertex"], fs = [lib newFunctionWithName:@"blit_lib_fragment"];
    id<MTLFunction> ks = [lib newFunctionWithName:@"blit_lib_kernel"];
    CHECK(vs && fs && ks && vs.functionType == MTLFunctionTypeVertex && fs.functionType == MTLFunctionTypeFragment &&
          ks.functionType == MTLFunctionTypeKernel, "%s: each is there by its name and is of its kind", what);
    CHECK([vs.name isEqualToString:@"blit_lib_vertex"] && vs.device == t->dev, "%s: a function has its name and the device", what);
    CHECK(![lib newFunctionWithName:@"blit_lib_nothing"], "%s: newFunctionWithName: of a name that is not in the library gives nil", what);
    CHECK(![lib newFunctionWithName:@""], "%s: and of an empty name", what);
    return true;
}

/* --- 9. optimizeContentsForGPUAccess and optimizeContentsForCPUAccess ------------------------------------------ */

/* They may change how a texture is stored, never what it holds. */
static bool blit_optimize(struct amt *t)
{
    const char *what = "blit.optimize";
    AmtBlitImage *priv = img_make(t, MTLTextureType2DArray, &F_RGBA8, 16, 16, 1, 3, 2, PRIV, READ, 995, true, what);
    AmtBlitImage *man = img_make(t, MTLTextureType2D, &F_RGBA8, 16, 16, 1, 2, 1, MANAGED, READ, 0, false, what);
    AmtBlitImage *src = img_make(t, MTLTextureType2D, &F_RGBA8, 16, 16, 1, 1, 1, PRIV, READ, 996, true, what);

    if (!priv || !man || !src)
        return false;
    cpu_fill_all(man, 997);
    {
        BLIT_BEGIN(what);
        [blit optimizeContentsForGPUAccess:priv.tex];
        [blit optimizeContentsForGPUAccess:man.tex];
        [blit synchronizeResource:man.tex];
        BLIT_END(what);
    }
    img_verify(t, priv, "blit.optimize.gpu", "%s: a private texture holds the same after optimizeContentsForGPUAccess:", what);
    img_verify(t, man, NULL, "%s: a managed texture holds the same after it, as the GPU reads it", what);
    cpu_get_all(man, NULL, what, "of the managed texture after optimizeContentsForGPUAccess:");
    {
        BLIT_BEGIN(what);
        [blit optimizeContentsForCPUAccess:priv.tex];
        [blit optimizeContentsForCPUAccess:man.tex];
        [blit synchronizeResource:man.tex];
        BLIT_END(what);
    }
    img_verify(t, priv, "blit.optimize.cpu", "%s: a private texture holds the same after optimizeContentsForCPUAccess:", what);
    img_verify(t, man, NULL, "%s: a managed texture holds the same after it, as the GPU reads it", what);
    cpu_get_all(man, NULL, what, "of the managed texture after optimizeContentsForCPUAccess:");
    {
        BLIT_BEGIN(what);
        [blit optimizeContentsForGPUAccess:priv.tex slice:1 level:1];
        [blit optimizeContentsForCPUAccess:priv.tex slice:0 level:2];
        [blit optimizeContentsForGPUAccess:man.tex slice:0 level:1];
        [blit optimizeContentsForCPUAccess:man.tex slice:0 level:0];
        /* and a texture that was optimized is written like any other */
        copy_tt(blit, src, 0, 0, ORG(2, 2, 0), SZ(8, 8, 1), priv, 1, 0, ORG(4, 4, 0));
        copy_tt(blit, src, 0, 0, ORG(0, 0, 0), SZ(4, 4, 1), man, 0, 1, ORG(4, 4, 0));
        [blit synchronizeResource:man.tex];
        BLIT_END(what);
    }
    img_verify(t, priv, "blit.optimize.level", "%s: a private texture after the two calls for one level of one slice, and a copy into it",
               what);
    img_verify(t, man, "blit.optimize.managed", "%s: a managed texture after them and a copy into it, as the GPU reads it", what);
    cpu_get_all(man, NULL, what, "of the managed texture after them");
    return true;
}

/* --- the part -------------------------------------------------------------------------------------------------- */

/*
 * One test, if it is wanted. A device that lacks a method of Metal's raises an exception where one that lacks a
 * feature returns nil; neither may end the run: the exception is a failed check of the test, and the next test runs.
 */
#define RUN(test, call) \
    do { \
        if (amt_want(test)) { \
            @autoreleasepool { \
                @try { \
                    call; \
                } @catch (NSException *exception_) { \
                    amt_check(0, "%s: no exception (%s)", test, exception_.description.UTF8String); \
                } \
            } \
        } \
    } while (0)

bool amt_part_blit(struct amt *t)
{
    static const struct fmt bc[] = {
        { MTLPixelFormatBC1_RGBA, 8, 4, "bc1" },
        { MTLPixelFormatBC3_RGBA, 16, 4, "bc3" },
        { MTLPixelFormatBC7_RGBAUnorm, 16, 4, "bc7" },
    };
    static const struct dsfmt ds[] = {
        { MTLPixelFormatDepth32Float, "depth32f", 4, false, true, false },
        { MTLPixelFormatDepth16Unorm, "depth16", 2, false, false, false },
        { MTLPixelFormatStencil8, "stencil8", 0, true, false, false },
        { MTLPixelFormatDepth32Float_Stencil8, "depth32f_stencil8", 4, true, true, false },
        { MTLPixelFormatDepth24Unorm_Stencil8, "depth24_stencil8", 4, true, false, true },
    };
    char name[96];

    /* 1. texture to texture */
    for (unsigned int i = 0; i < COUNT(g_sizes); i++) {
        snprintf(name, sizeof(name), "blit.t2t.rect.%s", g_sizes[i].name);
        RUN(name, t2t_rect(t, &g_sizes[i], name));
    }
    RUN("blit.t2t.mips", blit_t2t_mips(t));
    RUN("blit.t2t.array", blit_t2t_array(t));
    RUN("blit.t2t.cube", blit_t2t_cube(t));
    RUN("blit.t2t.3d", blit_t2t_3d(t));
    RUN("blit.t2t.srgb", blit_t2t_srgb(t));
    RUN("blit.t2t.whole", blit_t2t_whole(t));
    RUN("blit.t2t.levels", blit_t2t_levels(t));
    /* 2. buffer to buffer */
    RUN("blit.b2b.copy", blit_b2b_copy(t));
    RUN("blit.b2b.fill", blit_b2b_fill(t));
    /* 3. buffer to texture and back */
    for (unsigned int i = 0; i < COUNT(g_formats); i++) {
        snprintf(name, sizeof(name), "blit.buftex.%s", g_formats[i].name);
        RUN(name, buftex_one(t, &g_formats[i], name));
    }
    RUN("blit.buftex.3d", blit_buftex_3d(t));
    for (unsigned int i = 0; i < COUNT(bc); i++) {
        snprintf(name, sizeof(name), "blit.bc.%s", bc[i].name);
        if (!t->dev.supportsBCTextureCompression) {
            if (amt_want(name))
                amt_skip("%s: the device has no BC texture compression", name);
            continue;
        }
        RUN(name, bc_one(t, &bc[i], name));
    }
    for (unsigned int i = 0; i < COUNT(ds); i++) {
        snprintf(name, sizeof(name), "blit.ds.%s", ds[i].name);
        if (ds[i].format == MTLPixelFormatDepth24Unorm_Stencil8 && !t->dev.isDepth24Stencil8PixelFormatSupported) {
            if (amt_want(name))
                amt_skip("%s: the device has no Depth24Unorm_Stencil8", name);
            continue;
        }
        RUN(name, ds_one(t, &ds[i], name));
    }
    /* 4. mipmaps */
    RUN("blit.mipgen", blit_mipgen(t));
    /* 5. textures from the CPU */
    for (unsigned int i = 0; i < COUNT(g_sizes); i++) {
        snprintf(name, sizeof(name), "blit.cpu.rect.%s", g_sizes[i].name);
        RUN(name, cpu_rect(t, &g_sizes[i], name));
    }
    RUN("blit.cpu.mips", blit_cpu_mips(t));
    RUN("blit.cpu.array", cpu_slices(t, MTLTextureType2DArray, 4, "blit.cpu.array", "blit.cpu.array"));
    RUN("blit.cpu.cube", cpu_slices(t, MTLTextureTypeCube, 1, "blit.cpu.cube", "blit.cpu.cube"));
    RUN("blit.cpu.3d", blit_cpu_3d(t));
    RUN("blit.cpu.render", blit_cpu_render(t));
    RUN("blit.cpu.sync", blit_cpu_sync(t));
    /* 6. buffers from the CPU */
    RUN("blit.buf.new", blit_buf_new(t));
    RUN("blit.buf.contents", blit_buf_contents(t));
    RUN("blit.buf.managed", blit_buf_managed(t));
    RUN("blit.buf.private", blit_buf_private(t));
    RUN("blit.buf.nocopy", blit_buf_nocopy(t));
    RUN("blit.buf.nocopy_readonly", blit_buf_nocopy_readonly(t));
    RUN("blit.buf.nocopy_large", blit_buf_nocopy_large(t));
    RUN("blit.buf.nocopy_untouched", blit_buf_nocopy_untouched(t));
    /* 7. command buffers */
    RUN("blit.cb.status", blit_cb_status(t));
    RUN("blit.cb.handlers", blit_cb_handlers(t));
    RUN("blit.cb.release", blit_cb_release(t));
    RUN("blit.cb.unretained", blit_cb_unretained(t));
    RUN("blit.cb.many", blit_cb_many(t));
    RUN("blit.cb.threads", blit_cb_threads(t));
    RUN("blit.cb.queues", blit_cb_queues(t));
    RUN("blit.cb.order", blit_cb_order(t));
    /* 8. errors */
    RUN("blit.lib", blit_lib(t));
    /* 9. optimizeContents */
    RUN("blit.optimize", blit_optimize(t));
    return true;
}
