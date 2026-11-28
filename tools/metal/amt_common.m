/* SPDX-License-Identifier: MIT */
/* See amt.h. */
#import "amt.h"

#include <stdarg.h>
#include <time.h>

int g_checks, g_failed, g_verbose;

void amt_check(int ok, const char *fmt, ...)
{
    va_list ap;

    g_checks++;
    if (ok && !g_verbose)
        return;
    if (!ok)
        g_failed++;
    printf("  %s ", ok ? "ok  " : "FAIL");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

void amt_skip(const char *fmt, ...)
{
    va_list ap;

    printf("  skip ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

void amt_note(const char *fmt, ...)
{
    va_list ap;

    if (!g_verbose)
        return;
    printf("       ");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

const char *g_amt_filter;
int g_amt_unannounced;

bool amt_announced(struct amt *t, bool by_family, const char *what)
{
    if (by_family)
        return true;
    if (g_amt_unannounced) {
        amt_note("%s: the device is of no family that has it; tried all the same (--unannounced)", what);
        return true;
    }
    amt_skip("%s: the device is of no family that has it (--unannounced tries it all the same)", what);
    return false;
}

bool amt_want(const char *name)
{
    if (g_amt_filter && !strstr(name, g_amt_filter))
        return false;
    if (g_verbose)
        printf(" %s\n", name);
    return true;
}

double amt_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

id<MTLLibrary> amt_library(struct amt *t, NSString *source, const char *what)
{
    NSError *error = nil;
    id<MTLLibrary> lib = [t->dev newLibraryWithSource:source options:nil error:&error];

    amt_check(lib != nil, "%s: the shaders compiled from Metal source%s%s", what, lib ? "" : ": ",
              lib ? "" : (error ? error.localizedDescription.UTF8String : "no error given"));
    return lib;
}

id<MTLRenderPipelineState> amt_pipeline(struct amt *t, id<MTLLibrary> lib, NSString *vs, NSString *fs, MTLPixelFormat format,
                                        MTLVertexDescriptor *vd, const char *what)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    NSError *error = nil;

    if (!lib)
        return nil;
    pd.vertexFunction = [lib newFunctionWithName:vs];
    pd.fragmentFunction = [lib newFunctionWithName:fs];
    pd.vertexDescriptor = vd;
    pd.colorAttachments[0].pixelFormat = format;
    if (!pd.vertexFunction || !pd.fragmentFunction) {
        amt_check(0, "%s: the library has %s and %s", what, vs.UTF8String, fs.UTF8String);
        return nil;
    }
    id<MTLRenderPipelineState> state = [t->dev newRenderPipelineStateWithDescriptor:pd error:&error];
    amt_check(state != nil, "%s: a render pipeline state of %s and %s%s%s", what, vs.UTF8String, fs.UTF8String, state ? "" : ": ",
              state ? "" : (error ? error.localizedDescription.UTF8String : "no error given"));
    return state;
}

id<MTLComputePipelineState> amt_compute_pipeline(struct amt *t, id<MTLLibrary> lib, NSString *name, const char *what)
{
    NSError *error = nil;

    if (!lib)
        return nil;
    id<MTLFunction> f = [lib newFunctionWithName:name];
    if (!f) {
        amt_check(0, "%s: the library has %s", what, name.UTF8String);
        return nil;
    }
    id<MTLComputePipelineState> state = [t->dev newComputePipelineStateWithFunction:f error:&error];
    amt_check(state != nil, "%s: a compute pipeline state of %s%s%s", what, name.UTF8String, state ? "" : ": ",
              state ? "" : (error ? error.localizedDescription.UTF8String : "no error given"));
    return state;
}

id<MTLTexture> amt_texture2d(struct amt *t, MTLPixelFormat format, NSUInteger w, NSUInteger h, MTLTextureUsage usage)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];

    td.usage = usage;
    td.storageMode = MTLStorageModePrivate;
    return [t->dev newTextureWithDescriptor:td];
}

MTLRenderPassDescriptor *amt_pass(id<MTLTexture> target, double r, double g, double b, double a)
{
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];

    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, a);
    return pass;
}

bool amt_commit_wait(id<MTLCommandBuffer> cb, const char *what)
{
    [cb commit];
    [cb waitUntilCompleted];
    const bool ok = cb.status == MTLCommandBufferStatusCompleted && !cb.error;
    if (!ok)
        amt_check(0, "%s: the command buffer completed (status %lu%s%s)", what, (unsigned long)cb.status, cb.error ? ", " : "",
                  cb.error ? cb.error.localizedDescription.UTF8String : "");
    return ok;
}

NSData *amt_read(struct amt *t, id<MTLTexture> tex, NSUInteger level, NSUInteger slice, NSUInteger bpp, const char *what)
{
    if (!tex) {
        amt_check(0, "%s: a texture to read back", what);
        return nil;
    }
    const NSUInteger w = MAX(tex.width >> level, 1u), h = MAX(tex.height >> level, 1u), d = MAX(tex.depth >> level, 1u);
    const NSUInteger bytes = w * h * d * bpp;
    id<MTLBuffer> buf = [t->dev newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = buf ? [t->queue commandBuffer] : nil;
    /* (an encoder is only asked for when it will be used and ended: Metal does not take one let go of open) */
    id<MTLBlitCommandEncoder> blit = cb ? [cb blitCommandEncoder] : nil;

    if (!buf || !blit) {
        amt_check(0, "%s: a buffer of %lu bytes and a blit encoder to read the texture back", what, (unsigned long)bytes);
        return nil;
    }
    memset(buf.contents, 0x5a, bytes);
    [blit copyFromTexture:tex sourceSlice:slice sourceLevel:level sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, d)
                 toBuffer:buf destinationOffset:0 destinationBytesPerRow:w * bpp destinationBytesPerImage:w * h * bpp];
    [blit endEncoding];
    if (!amt_commit_wait(cb, what))
        return nil;
    return [NSData dataWithBytes:buf.contents length:bytes];
}

size_t amt_diff_u8(const uint8_t *a, const uint8_t *b, size_t n, int tol, int *worst)
{
    size_t bad = 0;
    int w = 0;

    for (size_t i = 0; i < n; i++) {
        const int d = abs((int)a[i] - (int)b[i]);

        if (d > w)
            w = d;
        bad += d > tol;
    }
    if (worst)
        *worst = w;
    return bad;
}

size_t amt_diff_f32(const float *a, const float *b, size_t n, float tol, float *worst)
{
    size_t bad = 0;
    float w = 0;

    for (size_t i = 0; i < n; i++) {
        if (isnan(a[i]) || isnan(b[i])) {
            if (isnan(a[i]) != isnan(b[i])) {
                bad++;
                w = INFINITY;
            }
            continue;
        }
        const float d = fabsf(a[i] - b[i]);

        if (d > w)
            w = d;
        bad += !(d <= tol);
    }
    if (worst)
        *worst = w;
    return bad;
}

/* --- the record of a run ------------------------------------------------------------------------------------- */

static FILE *g_record;

bool amt_record_open(const char *path)
{
    g_record = fopen(path, "wb");
    if (g_record)
        fputs("AMTR1\n", g_record);
    return g_record != NULL;
}

void amt_record_close(void)
{
    if (g_record)
        fclose(g_record);
    g_record = NULL;
}

/* A line "name kind tolerance bytes", then the bytes, then a newline. */
void amt_record(const char *name, char kind, double tol, const void *data, size_t bytes)
{
    if (!g_record || !data)
        return;
    fprintf(g_record, "%s %c %.9g %zu\n", name, kind, tol, bytes);
    fwrite(data, 1, bytes, g_record);
    fputc('\n', g_record);
}
