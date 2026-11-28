/* SPDX-License-Identifier: MIT */
/* What the parts "gaps", "every" and "frameworks" of tools/arcxe-metal share beyond amt.h (defined in amt_gaps.m). */
#ifndef AMT_MORE_H
#define AMT_MORE_H

#import "amt.h"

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

/* A triangle that covers the whole target; uv is 0,0 at the picture's top left. */
#define GAPS_VS \
    "#include <metal_stdlib>\n" \
    "using namespace metal;\n" \
    "struct VOut { float4 position [[position]]; float2 uv; };\n" \
    "vertex VOut gaps_vs(uint vid [[vertex_id]])\n" \
    "{\n" \
    "    float2 p = float2(float((vid << 1) & 2), float(vid & 2));\n" \
    "    VOut o;\n" \
    "    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);\n" \
    "    o.uv = float2(p.x, 1.0 - p.y);\n" \
    "    return o;\n" \
    "}\n"

id<MTLTexture> gaps_texture(struct amt *t, MTLTextureType type, MTLPixelFormat format, NSUInteger w, NSUInteger h, NSUInteger slices,
                            NSUInteger samples, MTLTextureUsage usage, MTLStorageMode mode);
/* nearest or linear, clamp to edge, not mipmapped; pixels: normalizedCoordinates NO */
id<MTLSamplerState> gaps_sampler(struct amt *t, MTLSamplerMinMagFilter filter, bool pixels);
/* One triangle over the whole of `target` (cleared to nothing first), then the target's bytes. */
NSData *gaps_draw(struct amt *t, id<MTLRenderPipelineState> pso, id<MTLTexture> target, NSUInteger bpp,
                  void (^bind)(id<MTLRenderCommandEncoder> enc), const char *what);
/* A check that what was read back is what was expected (within tol), and the record of it. */
void gaps_same_u8(NSData *got, const uint8_t *want, size_t n, int tol, const char *record, const char *fmt, ...)
    __attribute__((format(printf, 6, 7)));
void gaps_same_f32(NSData *got, const float *want, size_t n, float tol, const char *record, const char *fmt, ...)
    __attribute__((format(printf, 6, 7)));

#endif
