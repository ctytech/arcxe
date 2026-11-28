/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal, part "frameworks": the first programs the project did not write. Apple's own frameworks that take
 * an MTLDevice and draw offscreen are handed the device and asked for a picture each:
 *
 *   coreimage   CIContext on the device: a colour inverted, one picture laid over another, a blurred checkerboard,
 *               each rendered into a texture
 *   metalkit    MTKTextureLoader (a texture from a CGImage and from the bytes of a PNG, with mipmaps), and MTKMesh
 *               (a box of Model I/O in the device's buffers, drawn)
 *   mps         MPSSupportsMTLDevice, and if it says yes a Gaussian blur and a 3 x 3 convolution
 *   spritekit   SKRenderer: a scene of two coloured sprites into a texture
 *   scenekit    SCNRenderer: a box, a camera and a constant material into a texture
 *
 * They bring shaders the project did not write and may call methods of a device that are not public. What a test
 * expects is what the same call gives on Apple's own device (--ref on a Mac): the two machines' records are
 * compared with the tolerance each result states (tests/metal/compare.py); what can be computed is checked here
 * as well. ARCXE_METAL_ABSENT=<file> makes the driver write down every method it was asked for and has not; the
 * part lists them per framework.
 *
 * Asked for by name (--only frameworks [--sub coreimage|metalkit|mps|spritekit|scenekit]): not part of --all.
 */
#import "amt.h"
#import "amt_more.h"

#import <CoreImage/CoreImage.h>
#import <ImageIO/ImageIO.h>
#import <MetalKit/MetalKit.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <ModelIO/ModelIO.h>
#import <SceneKit/SceneKit.h>
#import <SpriteKit/SpriteKit.h>

#include <unistd.h>

enum { FW_N = 64 };

/* --- what the driver was asked for and has not ------------------------------------------------------------------ */

static char g_absent_path[256];

static void fw_begin(const char *name)
{
    snprintf(g_absent_path, sizeof(g_absent_path), "%sarcxe-metal-absent-%d-%s.txt", NSTemporaryDirectory().UTF8String, getpid(), name);
    unlink(g_absent_path);
    setenv("ARCXE_METAL_ABSENT", g_absent_path, 1);
}

/* Prints what the framework asked the driver for that it has not (nothing on a device of Apple's). */
static void fw_end(struct amt *t, const char *name)
{
    NSString *text = [NSString stringWithContentsOfFile:@(g_absent_path) encoding:NSUTF8StringEncoding error:NULL];
    NSArray<NSString *> *lines = [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]];
    unsigned n = 0;

    for (NSString *l in lines)
        n += l.length != 0;
    if (!t->ref)
        printf("       %s asked the driver for %u method(s) it has not%s\n", name, n, n ? ":" : "");
    for (NSString *l in lines)
        if (l.length)
            printf("         %s\n", l.UTF8String);
    unlink(g_absent_path);
    unsetenv("ARCXE_METAL_ABSENT");
}

static id<MTLTexture> fw_target(struct amt *t, MTLPixelFormat format)
{
    return amt_texture2d(t, format, FW_N, FW_N, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
}

/* The bytes of a target, recorded for the comparison with the other machine; how far its pixels are from a colour
 * in a rectangle (the worst channel), or -1 if it could not be read. */
static NSData *fw_read(struct amt *t, id<MTLTexture> target, const char *record, int tol, const char *what)
{
    NSData *got = amt_read(t, target, 0, 0, 4, what);

    if (got)
        amt_record(record, 'U', tol, got.bytes, got.length);
    return got;
}

static int fw_worst(NSData *got, unsigned x0, unsigned y0, unsigned x1, unsigned y1, const uint8_t rgba[4])
{
    const uint8_t *p = got.bytes;
    int worst = 0;

    if (got.length != FW_N * FW_N * 4)
        return 999;
    for (unsigned y = y0; y < y1; y++)
        for (unsigned x = x0; x < x1; x++)
            for (int c = 0; c < 4; c++)
                worst = MAX(worst, abs((int)p[4 * (y * FW_N + x) + c] - (int)rgba[c]));
    return worst;
}

/* --- Core Image --------------------------------------------------------------------------------------------------- */

static NSData *ci_render(struct amt *t, CIContext *ctx, CIImage *image, const char *record, int tol, const char *what)
{
    id<MTLTexture> target = fw_target(t, MTLPixelFormatRGBA8Unorm);
    CIRenderDestination *dest = target ? [[CIRenderDestination alloc] initWithMTLTexture:target commandBuffer:nil] : nil;
    NSError *error = nil;

    if (!dest) {
        amt_check(0, "%s: a target texture and a Core Image destination on it", what);
        return nil;
    }
    dest.colorSpace = nil;              /* (the values as the filters compute them: no colour management) */
    dest.alphaMode = CIRenderDestinationAlphaPremultiplied;
    CIRenderTask *task = [ctx startTaskToRender:image fromRect:CGRectMake(0, 0, FW_N, FW_N) toDestination:dest atPoint:CGPointZero error:&error];
    CIRenderInfo *info = task ? [task waitUntilCompletedAndReturnError:&error] : nil;
    amt_check(info != nil, "%s: Core Image rendered it into the texture%s%s", what, error ? ": " : "",
              error ? error.localizedDescription.UTF8String : "");
    if (!info)
        return nil;
    amt_note("%s: %ld pass(es), %ld pixels, %.1f ms of kernel compile and execution", what, (long)info.passCount, (long)info.pixelsProcessed,
             (info.kernelCompileTime + info.kernelExecutionTime) * 1000);
    return fw_read(t, target, record, tol, what);
}

static bool fw_coreimage(struct amt *t)
{
    fw_begin("coreimage");
    CIContext *ctx = [CIContext contextWithMTLDevice:t->dev options:@{ kCIContextWorkingColorSpace : [NSNull null],
                                                                       kCIContextOutputColorSpace : [NSNull null],
                                                                       kCIContextCacheIntermediates : @NO }];
    const CGRect all = CGRectMake(0, 0, FW_N, FW_N);

    CHECK(ctx != nil, "coreimage: a CIContext on the device");
    if (!ctx) {
        fw_end(t, "Core Image");
        return false;
    }
    /* 1. a colour, inverted: every pixel 1 - the colour */
    CIImage *plain = [[CIImage imageWithColor:[CIColor colorWithRed:0.2 green:0.4 blue:0.6 alpha:1.0]] imageByCroppingToRect:all];
    NSData *got = ci_render(t, ctx, [plain imageByApplyingFilter:@"CIColorInvert"], "frameworks.coreimage.invert", 1, "coreimage.invert");
    if (got)
        CHECK(fw_worst(got, 0, 0, FW_N, FW_N, (const uint8_t[]){ 204, 153, 102, 255 }) <= 1,
              "coreimage.invert: CIColorInvert of (0.2, 0.4, 0.6) is (0.8, 0.6, 0.4) in every pixel (worst %d of 255)",
              fw_worst(got, 0, 0, FW_N, FW_N, (const uint8_t[]){ 204, 153, 102, 255 }));
    /* 2. a red square laid over a blue ground */
    CIImage *ground = [[CIImage imageWithColor:[CIColor colorWithRed:0 green:0 blue:1 alpha:1]] imageByCroppingToRect:all];
    CIImage *square = [[CIImage imageWithColor:[CIColor colorWithRed:1 green:0 blue:0 alpha:1]] imageByCroppingToRect:CGRectMake(16, 16, 32, 32)];
    got = ci_render(t, ctx, [square imageByCompositingOverImage:ground], "frameworks.coreimage.over", 1, "coreimage.over");
    if (got) {
        CHECK(fw_worst(got, 20, 20, 44, 44, (const uint8_t[]){ 255, 0, 0, 255 }) <= 1, "coreimage.over: the square is red");
        CHECK(fw_worst(got, 0, 0, 12, FW_N, (const uint8_t[]){ 0, 0, 255, 255 }) <= 1 && fw_worst(got, 52, 0, FW_N, FW_N, (const uint8_t[]){ 0, 0, 255, 255 }) <= 1,
              "coreimage.over: the ground beside it is blue");
    }
    /* 3. a checkerboard, blurred: what it is exactly is Core Image's; the two machines are compared */
    CIImage *checker = [[CIFilter filterWithName:@"CICheckerboardGenerator" withInputParameters:@{
        @"inputCenter" : [CIVector vectorWithX:0 Y:0], @"inputColor0" : [CIColor colorWithRed:1 green:1 blue:1 alpha:1],
        @"inputColor1" : [CIColor colorWithRed:0 green:0 blue:0 alpha:1], @"inputWidth" : @8, @"inputSharpness" : @1 }] outputImage];
    CIImage *blurred = [[[checker imageByCroppingToRect:all] imageByClampingToExtent] imageByApplyingGaussianBlurWithSigma:2.0];
    got = ci_render(t, ctx, [blurred imageByCroppingToRect:all], "frameworks.coreimage.blur", 3, "coreimage.blur");
    if (got) {
        const uint8_t *p = got.bytes;
        double sum = 0;
        unsigned between = 0;
        char row[FW_N * 4 + 1] = "";

        for (unsigned i = 0; i < FW_N * FW_N; i++) {
            sum += p[4 * i];
            between += p[4 * i] > 24 && p[4 * i] < 231;
        }
        for (unsigned x = 0; x < 20; x++)
            snprintf(row + strlen(row), sizeof(row) - strlen(row), "%u ", p[4 * (4 * FW_N + x)]);
        amt_note("coreimage.blur: the fifth row begins %s", row);
        /* (a sharp checkerboard has no pixel between black and white; blurred, the pixels near every edge are) */
        CHECK(fabs(sum / (FW_N * FW_N) - 127.5) < 6 && between > FW_N * FW_N / 4,
              "coreimage.blur: a checkerboard of 8 pixel squares blurred with sigma 2 is grey on average (%.1f), and %u of its %d pixels "
              "are between black and white", sum / (FW_N * FW_N), between, FW_N * FW_N);
    }
    fw_end(t, "Core Image");
    return true;
}

/* --- MetalKit ----------------------------------------------------------------------------------------------------- */

static CGImageRef mk_image(uint8_t *pixels, unsigned n)
{
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef c;
    CGImageRef image;

    for (unsigned y = 0; y < n; y++) {
        for (unsigned x = 0; x < n; x++) {
            uint8_t *p = pixels + 4 * (y * n + x);

            p[0] = (uint8_t)(x * 255 / (n - 1)), p[1] = (uint8_t)(y * 255 / (n - 1)), p[2] = (uint8_t)((x ^ y) & 1 ? 200 : 40), p[3] = 255;
        }
    }
    c = CGBitmapContextCreate(pixels, n, n, 8, n * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    image = c ? CGBitmapContextCreateImage(c) : NULL;
    if (c)
        CGContextRelease(c);
    CGColorSpaceRelease(cs);
    return image;
}

static NSString *const g_mesh_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct MIn { float3 position [[attribute(0)]]; float3 normal [[attribute(1)]]; };\n"
     "struct MOut { float4 position [[position]]; float3 normal; };\n"
     "vertex MOut mesh_vs(MIn in [[stage_in]])\n"
     "{\n"
     "    MOut o;\n"
     "    o.position = float4(in.position.xy, 0.5 - in.position.z * 0.5, 1.0);\n"
     "    o.normal = in.normal;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 mesh_fs(MOut in [[stage_in]])\n"
     "{\n"
     "    return float4(in.normal * 0.5 + 0.5, 1.0);\n"
     "}\n";

static bool fw_metalkit(struct amt *t)
{
    enum { N = 16 };
    static uint8_t pixels[N * N * 4], back[N * N * 4];
    NSError *error = nil;

    fw_begin("metalkit");
    /* a texture from a CGImage */
    MTKTextureLoader *loader = [[MTKTextureLoader alloc] initWithDevice:t->dev];
    CGImageRef image = mk_image(pixels, N);
    NSDictionary *options = @{ MTKTextureLoaderOptionSRGB : @NO, MTKTextureLoaderOptionTextureUsage : @(MTLTextureUsageShaderRead),
                               MTKTextureLoaderOptionTextureStorageMode : @(MTLStorageModeManaged) };
    CHECK(loader && image, "metalkit: an MTKTextureLoader on the device and a CGImage of %d x %d", N, N);
    id<MTLTexture> tex = loader && image ? [loader newTextureWithCGImage:image options:options error:&error] : nil;
    CHECK(tex != nil, "metalkit.loader: a texture from the CGImage%s%s", error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    if (tex) {
        const bool bgra = tex.pixelFormat == MTLPixelFormatBGRA8Unorm;
        size_t bad = 0;

        CHECK(tex.width == N && tex.height == N && (tex.pixelFormat == MTLPixelFormatRGBA8Unorm || bgra) && tex.device == t->dev,
              "metalkit.loader: it is %d x %d, RGBA8 or BGRA8 (format %lu), of this device", N, N, (unsigned long)tex.pixelFormat);
        [tex getBytes:back bytesPerRow:N * 4 fromRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0];
        for (unsigned i = 0; i < N * N; i++) {
            const uint8_t want[4] = { pixels[4 * i + (bgra ? 2 : 0)], pixels[4 * i + 1], pixels[4 * i + (bgra ? 0 : 2)], 255 };

            bad += memcmp(back + 4 * i, want, 4) != 0;
        }
        CHECK(!bad, "metalkit.loader: its texels are the image's pixels (%zu of %d differ)", bad, N * N);
        amt_record("frameworks.metalkit.cgimage", 'B', 0, back, sizeof(back));
    }
    /* from the bytes of a PNG, with mipmaps asked for */
    NSMutableData *png = [NSMutableData data];
    CGImageDestinationRef out = image ? CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png, CFSTR("public.png"), 1, NULL) : NULL;
    if (out) {
        CGImageDestinationAddImage(out, image, NULL);
        CGImageDestinationFinalize(out);
        CFRelease(out);
    }
    error = nil;
    id<MTLTexture> mipped = png.length ? [loader newTextureWithData:png options:@{ MTKTextureLoaderOptionSRGB : @NO,
                                                                                   MTKTextureLoaderOptionGenerateMipmaps : @YES,
                                                                                   MTKTextureLoaderOptionAllocateMipmaps : @YES }
                                                              error:&error] : nil;
    CHECK(mipped != nil, "metalkit.loader: a texture from the %lu bytes of a PNG, with mipmaps%s%s", (unsigned long)png.length,
          error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    if (mipped) {
        uint8_t last[4] = { 0 };

        CHECK(mipped.width == N && mipped.mipmapLevelCount == 5, "metalkit.loader: it has the %d x %d image and 5 levels (%lu)", N, N,
              (unsigned long)mipped.mipmapLevelCount);
        NSData *top = amt_read(t, mipped, 0, 0, 4, "metalkit.loader"), *one = amt_read(t, mipped, 4, 0, 4, "metalkit.loader");
        if (one.length == 4)
            memcpy(last, one.bytes, 4);
        /* (the last level is the mean of the image: red and green ramps, a blue checker) */
        CHECK(top.length == sizeof(pixels) && abs((int)last[mipped.pixelFormat == MTLPixelFormatBGRA8Unorm ? 2 : 0] - 127) <= 3 &&
              abs((int)last[1] - 127) <= 3 && abs((int)last[mipped.pixelFormat == MTLPixelFormatBGRA8Unorm ? 0 : 2] - 120) <= 3,
              "metalkit.loader: its smallest level is the image's mean colour (%u, %u, %u)", last[0], last[1], last[2]);
        if (top)
            amt_record("frameworks.metalkit.png.level0", 'B', 0, top.bytes, top.length);
        amt_record("frameworks.metalkit.png.level4", 'U', 3, last, 4);
    }
    if (image)
        CGImageRelease(image);

    /* a mesh of Model I/O in the device's buffers, drawn: the box's front face is a square of one colour */
    MTKMeshBufferAllocator *allocator = [[MTKMeshBufferAllocator alloc] initWithDevice:t->dev];
    MDLMesh *box = [MDLMesh newBoxWithDimensions:(vector_float3){ 1, 1, 1 } segments:(vector_uint3){ 1, 1, 1 }
                                    geometryType:MDLGeometryTypeTriangles inwardNormals:NO allocator:allocator];
    error = nil;
    MTKMesh *mesh = box ? [[MTKMesh alloc] initWithMesh:box device:t->dev error:&error] : nil;
    CHECK(mesh != nil, "metalkit.mesh: an MTKMesh of a Model I/O box%s%s", error ? ": " : "", error ? error.localizedDescription.UTF8String : "");
    if (mesh) {
        MTKSubmesh *sub = mesh.submeshes.firstObject;
        id<MTLLibrary> lib = amt_library(t, g_mesh_source, "metalkit.mesh");
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        MTLDepthStencilDescriptor *dd = [MTLDepthStencilDescriptor new];
        id<MTLTexture> target = fw_target(t, MTLPixelFormatRGBA8Unorm), depth = fw_target(t, MTLPixelFormatDepth32Float);

        CHECK(mesh.vertexCount == 24 && mesh.vertexBuffers.count >= 1 && sub.indexCount == 36 && mesh.vertexBuffers[0].buffer.device == t->dev &&
              sub.indexBuffer.buffer.device == t->dev, "metalkit.mesh: 24 vertices and 36 indices, in buffers of this device");
        pd.vertexFunction = [lib newFunctionWithName:@"mesh_vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"mesh_fs"];
        pd.vertexDescriptor = MTKMetalVertexDescriptorFromModelIO(box.vertexDescriptor);
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        error = nil;
        id<MTLRenderPipelineState> pso = lib ? [t->dev newRenderPipelineStateWithDescriptor:pd error:&error] : nil;
        dd.depthCompareFunction = MTLCompareFunctionLess;
        dd.depthWriteEnabled = YES;
        id<MTLDepthStencilState> dss = [t->dev newDepthStencilStateWithDescriptor:dd];
        CHECK(pso != nil, "metalkit.mesh: a pipeline state with the vertex descriptor MetalKit makes of Model I/O's%s%s", error ? ": " : "",
              error ? error.localizedDescription.UTF8String : "");
        if (pso && dss && target && depth) {
            MTLRenderPassDescriptor *pass = amt_pass(target, 0, 0, 0, 1);
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];

            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.storeAction = MTLStoreActionDontCare;
            pass.depthAttachment.clearDepth = 1.0;
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:pso];
            [enc setDepthStencilState:dss];
            for (NSUInteger i = 0; i < mesh.vertexBuffers.count; i++)
                [enc setVertexBuffer:mesh.vertexBuffers[i].buffer offset:mesh.vertexBuffers[i].offset atIndex:i];
            [enc drawIndexedPrimitives:sub.primitiveType indexCount:sub.indexCount indexType:sub.indexType indexBuffer:sub.indexBuffer.buffer
                     indexBufferOffset:sub.indexBuffer.offset];
            [enc endEncoding];
            if (amt_commit_wait(cb, "metalkit.mesh")) {
                NSData *got = fw_read(t, target, "frameworks.metalkit.mesh", 1, "metalkit.mesh");

                /* the face towards the viewer (z = +0.5, normal +z) covers the middle half of the picture */
                CHECK(got && fw_worst(got, 17, 17, 47, 47, (const uint8_t[]){ 128, 128, 255, 255 }) <= 1,
                      "metalkit.mesh: the box's front face is a square of its normal's colour");
                CHECK(got && fw_worst(got, 0, 0, FW_N, 15, (const uint8_t[]){ 0, 0, 0, 255 }) <= 1 &&
                      fw_worst(got, 0, 49, FW_N, FW_N, (const uint8_t[]){ 0, 0, 0, 255 }) <= 1, "metalkit.mesh: around it nothing is drawn");
            }
        }
    }
    fw_end(t, "MetalKit");
    return true;
}

/* --- Metal Performance Shaders ------------------------------------------------------------------------------------ */

static bool fw_mps(struct amt *t)
{
    enum { N = 32 };
    static const float weights[9] = { 1 / 16.0f, 2 / 16.0f, 1 / 16.0f, 2 / 16.0f, 4 / 16.0f, 2 / 16.0f, 1 / 16.0f, 2 / 16.0f, 1 / 16.0f };
    static uint8_t texels[N * N * 4], want[N * N * 4];
    const BOOL takes = MPSSupportsMTLDevice(t->dev);

    fw_begin("mps");
    printf("       mps: MPSSupportsMTLDevice says %s\n", takes ? "yes" : "no");
    if (!takes) {
        amt_skip("mps: Metal Performance Shaders does not take the device (MPSSupportsMTLDevice); no kernel of it is tried");
        fw_end(t, "Metal Performance Shaders");
        return true;
    }
    id<MTLTexture> src = gaps_texture(t, MTLTextureType2D, MTLPixelFormatRGBA8Unorm, N, N, 1, 1, MTLTextureUsageShaderRead, MTLStorageModeManaged);
    MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:N height:N mipmapped:NO];
    dd.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    dd.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dst = [t->dev newTextureWithDescriptor:dd], dst2 = [t->dev newTextureWithDescriptor:dd];
    NEED(src && dst && dst2, "mps: a source texture and two to write");
    for (unsigned y = 0; y < N; y++) {
        for (unsigned x = 0; x < N; x++) {
            uint8_t *p = texels + 4 * (y * N + x);

            p[0] = (uint8_t)((x / 4 + y / 4) & 1 ? 230 : 20), p[1] = (uint8_t)(x * 8), p[2] = (uint8_t)(255 - y * 8), p[3] = 255;
        }
    }
    [src replaceRegion:MTLRegionMake2D(0, 0, N, N) mipmapLevel:0 withBytes:texels bytesPerRow:N * 4];

    /* a 3 x 3 convolution with weights that are the same in every direction, edges clamped: computed here too */
    MPSImageConvolution *conv = [[MPSImageConvolution alloc] initWithDevice:t->dev kernelWidth:3 kernelHeight:3 weights:weights];
    conv.edgeMode = MPSImageEdgeModeClamp;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    [conv encodeToCommandBuffer:cb sourceTexture:src destinationTexture:dst];
    if (amt_commit_wait(cb, "mps.convolution")) {
        NSData *got = amt_read(t, dst, 0, 0, 4, "mps.convolution");

        for (int y = 0; y < N; y++) {
            for (int x = 0; x < N; x++) {
                for (int c = 0; c < 4; c++) {
                    double sum = 0;

                    for (int ky = -1; ky <= 1; ky++)
                        for (int kx = -1; kx <= 1; kx++)
                            sum += (double)weights[(ky + 1) * 3 + kx + 1] *
                                   texels[4 * (MIN(MAX(y + ky, 0), N - 1) * N + MIN(MAX(x + kx, 0), N - 1)) + c];
                    want[4 * (y * N + x) + c] = (uint8_t)lround(sum);
                }
            }
        }
        gaps_same_u8(got, want, sizeof(want), 1, "frameworks.mps.convolution",
                     "mps.convolution: MPSImageConvolution with a 3 x 3 kernel gives each pixel the weighted sum of its neighbours");
    }
    /* a Gaussian blur: the two machines are compared; here only that it smooths and keeps the mean */
    MPSImageGaussianBlur *blur = [[MPSImageGaussianBlur alloc] initWithDevice:t->dev sigma:2.0f];
    blur.edgeMode = MPSImageEdgeModeClamp;
    cb = [t->queue commandBuffer];
    [blur encodeToCommandBuffer:cb sourceTexture:src destinationTexture:dst2];
    if (amt_commit_wait(cb, "mps.blur")) {
        NSData *got = amt_read(t, dst2, 0, 0, 4, "mps.blur");
        const uint8_t *p = got.bytes;
        double mean_in = 0, mean_out = 0;
        int lo = 255, hi = 0;

        for (unsigned i = 0; got.length == sizeof(texels) && i < N * N; i++) {
            mean_in += texels[4 * i], mean_out += p[4 * i];
            lo = MIN(lo, (int)p[4 * i]), hi = MAX(hi, (int)p[4 * i]);
        }
        CHECK(got.length == sizeof(texels) && fabs(mean_in - mean_out) / (N * N) < 4 && hi - lo < 190,
              "mps.blur: MPSImageGaussianBlur keeps the picture's mean (%.1f, was %.1f) and narrows its range (%d to %d, was 20 to 230)",
              mean_out / (N * N), mean_in / (N * N), lo, hi);
        if (got)
            amt_record("frameworks.mps.blur", 'U', 2, got.bytes, got.length);
    }
    fw_end(t, "Metal Performance Shaders");
    return true;
}

/* --- SpriteKit ---------------------------------------------------------------------------------------------------- */

static bool fw_spritekit(struct amt *t)
{
    fw_begin("spritekit");
    SKRenderer *renderer = [SKRenderer rendererWithDevice:t->dev];
    SKScene *scene = [SKScene sceneWithSize:CGSizeMake(FW_N, FW_N)];
    id<MTLTexture> target = fw_target(t, MTLPixelFormatBGRA8Unorm);

    CHECK(renderer != nil, "spritekit: an SKRenderer on the device");
    if (!renderer || !target) {
        fw_end(t, "SpriteKit");
        return false;
    }
    scene.backgroundColor = [SKColor colorWithSRGBRed:0 green:0 blue:1 alpha:1];
    SKSpriteNode *red = [SKSpriteNode spriteNodeWithColor:[SKColor colorWithSRGBRed:1 green:0 blue:0 alpha:1] size:CGSizeMake(32, 16)];
    red.position = CGPointMake(32, 44);         /* (the scene's y goes up: this is the upper part of the picture) */
    SKSpriteNode *green = [SKSpriteNode spriteNodeWithColor:[SKColor colorWithSRGBRed:0 green:1 blue:0 alpha:1] size:CGSizeMake(16, 16)];
    green.position = CGPointMake(16, 12);
    [scene addChild:red];
    [scene addChild:green];
    renderer.scene = scene;
    [renderer updateAtTime:0];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MTLRenderPassDescriptor *pass = amt_pass(target, 0, 0, 0, 1);
    [renderer renderWithViewport:CGRectMake(0, 0, FW_N, FW_N) commandBuffer:cb renderPassDescriptor:pass];
    if (amt_commit_wait(cb, "spritekit")) {
        NSData *got = fw_read(t, target, "frameworks.spritekit", 2, "spritekit");

        /* BGRA: the red sprite covers x 16..48, picture rows 12..28; the green one x 8..24, rows 44..60 */
        CHECK(got && fw_worst(got, 18, 14, 46, 26, (const uint8_t[]){ 0, 0, 255, 255 }) <= 2, "spritekit: the red sprite is where the scene puts it");
        CHECK(got && fw_worst(got, 10, 46, 22, 58, (const uint8_t[]){ 0, 255, 0, 255 }) <= 2, "spritekit: and the green one");
        if (got)
            amt_note("spritekit: the picture's first pixel (the scene's ground) is %u %u %u %u (BGRA)", ((const uint8_t *)got.bytes)[0],
                     ((const uint8_t *)got.bytes)[1], ((const uint8_t *)got.bytes)[2], ((const uint8_t *)got.bytes)[3]);
    }
    fw_end(t, "SpriteKit");
    return true;
}

/* --- SceneKit ----------------------------------------------------------------------------------------------------- */

static bool fw_scenekit(struct amt *t)
{
    fw_begin("scenekit");
    SCNRenderer *renderer = [SCNRenderer rendererWithDevice:t->dev options:nil];
    SCNScene *scene = [SCNScene scene];
    id<MTLTexture> target = fw_target(t, MTLPixelFormatBGRA8Unorm), depth = fw_target(t, MTLPixelFormatDepth32Float);

    CHECK(renderer != nil, "scenekit: an SCNRenderer on the device");
    if (!renderer || !target || !depth) {
        fw_end(t, "SceneKit");
        return false;
    }
    SCNBox *box = [SCNBox boxWithWidth:1 height:1 length:1 chamferRadius:0];
    box.firstMaterial.lightingModelName = SCNLightingModelConstant;
    box.firstMaterial.diffuse.contents = [NSColor colorWithSRGBRed:1 green:0.5 blue:0 alpha:1];
    [scene.rootNode addChildNode:[SCNNode nodeWithGeometry:box]];
    SCNNode *eye = [SCNNode node];
    eye.camera = [SCNCamera camera];
    eye.camera.usesOrthographicProjection = YES;
    eye.camera.orthographicScale = 1.0;         /* (the picture is 2 units high: the box covers its middle half) */
    eye.position = SCNVector3Make(0, 0, 5);
    [scene.rootNode addChildNode:eye];
    scene.background.contents = [NSColor colorWithSRGBRed:0 green:0 blue:0 alpha:1];
    renderer.scene = scene;
    renderer.pointOfView = eye;
    renderer.autoenablesDefaultLighting = NO;
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MTLRenderPassDescriptor *pass = amt_pass(target, 0, 0, 0, 1);
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionDontCare;
    pass.depthAttachment.clearDepth = 1.0;
    [renderer renderAtTime:0 viewport:CGRectMake(0, 0, FW_N, FW_N) commandBuffer:cb passDescriptor:pass];
    if (amt_commit_wait(cb, "scenekit")) {
        NSData *got = fw_read(t, target, "frameworks.scenekit", 3, "scenekit");
        const uint8_t *p = got.bytes;

        if (got.length == FW_N * FW_N * 4) {
            const uint8_t *mid = p + 4 * (32 * FW_N + 32), *corner = p + 4 * (2 * FW_N + 2);

            amt_note("scenekit: the middle pixel is %u %u %u %u, a corner %u %u %u %u (BGRA)", mid[0], mid[1], mid[2], mid[3], corner[0],
                     corner[1], corner[2], corner[3]);
            /* (what orange is in bytes is SceneKit's colour management; that the box is there and the ground is not is checked) */
            CHECK(mid[2] > 200 && mid[0] < 60 && fw_worst(got, 20, 20, 44, 44, mid) <= 3, "scenekit: the box is drawn in its colour in the middle of the picture");
            CHECK(corner[0] < 30 && corner[1] < 30 && corner[2] < 30, "scenekit: and the ground around it is dark");
        }
    }
    fw_end(t, "SceneKit");
    return true;
}

/* --- the part ----------------------------------------------------------------------------------------------------- */

bool amt_part_frameworks(struct amt *t)
{
    RUN("coreimage", fw_coreimage(t));
    RUN("metalkit", fw_metalkit(t));
    RUN("mps", fw_mps(t));
    RUN("spritekit", fw_spritekit(t));
    RUN("scenekit", fw_scenekit(t));
    return true;
}
