/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal: a Metal program for the ArcXe accelerator service and ArcXeMTLDriver.bundle (metal/,
 * docs/HOW-IT-WORKS.md section 8). It uses the public Metal interface and nothing else to reach the card:
 *
 *   devices    MTLCopyAllDevices lists a device that is the A-series card; what it says about itself;
 *              what MTLCreateSystemDefaultDevice gives
 *   resources  a command queue; a buffer the CPU can see; a texture written from memory and read back
 *   clear      a render pass that only clears a 256 x 256 texture, copied into a buffer: every pixel the colour
 *   triangle   a vertex and a fragment shader compiled from Metal source, a triangle with a colour at each
 *              corner drawn into the texture, read back twice (a blit into a buffer, and getBytes) and checked
 *              pixel by pixel, as tools/arcxe-vk.c checks its triangle
 *
 * For a device to be there, the kext must serve processes and have published its accelerator service
 * (config metal=1, a bring-up by hand, `sudo sysctl debug.arcxe_metal=<seconds>`), the bundle must be in
 * /Library/GPUBundles, and this program must have asked for a device: its name in /Library/ArcXe/metal-allow,
 * or ARCXE_METAL=1 in its environment.
 *
 * and, each a part of its own in tools/metal/ (amt.h says what they share):
 *
 *   bind       buffers as shader arguments, vertex layouts, indexed and instanced draws
 *   texture    textures and samplers in shaders, mipmaps, pixel formats
 *   raster     depth and stencil, blending, culling, viewports and scissors, several attachments, multisampling
 *   compute    compute pipelines and dispatches
 *   blit       the blit encoder, reads and writes from the CPU, handlers, status and errors
 *   gaps       what the driver could not do or had never run: sampler states with coordinates in pixels, threadgroup
 *              counts the card wrote, a handler that waits; 1D textures, cube arrays, swizzle, the resolve of depth
 *              and stencil, alpha to one, a library from a .metallib, five more pixel formats
 *   every      what every Metal device has: function constants, the reflection of a pipeline's arguments, argument
 *              buffers, arrays of textures and samplers, heaps, visibility results, a store action given late
 *   caps       what the device says of itself (families, limits, features) against what it does
 *   metal3     what GPU family Metal3 adds: tessellation, mesh shaders, ray tracing, function tables, binary
 *              archives, fast resource loading, a fragment's primitive ID and texture LOD queries
 *   frameworks Apple's own frameworks drawing offscreen on the device: Core Image, MetalKit, Metal Performance
 *              Shaders, SpriteKit, SceneKit (asked for by name: not part of --all)
 *   layer      a CAMetalLayer on the device, without a window: drawables, presenting, and what is then in a
 *              drawable's IOSurface (asked for by name)
 *   compositor Core Animation's renderer (CARenderer) on a texture of the device: layer trees of the kind a desktop
 *              has, at 2560 x 1440, timed (asked for by name)
 *   server     what a compositor asks of a device beyond Core Animation's renderer: the queues its handlers run on,
 *              shared events (also across two processes, with a surface), a surface that has not changed, SkyLight's
 *              and CoreDisplay's own pipelines (asked for by name)
 *   lost       a shader that never ends: what a program sees of a lost device (never on a device of Apple's)
 *
 * Options:
 *   -v              print every check, not only the failed ones
 *   --only <part>   one of the parts above (what a part needs from the earlier ones is still done)
 *   --all           devices, resources, clear, triangle, then bind, texture, raster, compute, blit, gaps, every and caps
 *   --sub <text>    of the parts in tools/metal/, only the tests whose name contains <text>
 *   --ref           run on this Mac's own Metal device instead of the card: the same checks must pass there
 *   --unannounced   also run the tests of what Metal announces only through a GPU family, on a device that is of
 *                   none (the card's driver claims no family until all of one is there)
 *   --record <file> write what was read back, for tests/metal/compare.py to compare two machines' runs
 *   --frames <n>    clear and triangle n times on one device, with another clear colour each time
 *   --loop <n>      everything n times, with a new queue and new resources each time
 *   --die-mid       exit after the triangle's command buffer was committed, without waiting for it and without
 *                   giving anything back
 *   --ppm <file>    write the picture as the card returned it
 *   --window        NOT A TEST THAT RUNS UNSEEN: a window of the program's own on the screen, drawn by the device,
 *                   for --seconds (default 20), then it closes itself (tools/metal/amt_window.m says what is
 *                   drawn and how it is checked). --view layer|mtkview|skview|scnview, --size WxH (points),
 *                   --script resize,move,cover,minimize, --fbonly, --capture file.png
 *   --bundle <dir>  FOR DEVELOPMENT, not Metal's way: load this ArcXeMTLDriver.bundle directly and ask its class
 *                   for a device, without the accelerator service and without Metal's loader. The device is then
 *                   not in MTLCopyAllDevices, and part "devices" says so.
 *   --sandbox <profile.sb> [--sandbox-param NAME=VALUE]...
 *                   apply this sandbox profile, with these parameters, to the process before the first part runs:
 *                   the parts then run as they would inside a sandboxed program (tests/webkit/gpu-sandbox.sh runs
 *                   them inside WebKit's GPU process's own profile)
 *
 * Build: build/build_metal_tests.sh (x86_64 for the machine with the card, and this Mac's own architecture for --ref)
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>

#import "amt.h"
#import "amt_window.h"

#include <dlfcn.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now_ms(void) { return amt_ms(); }

/* --- one run ------------------------------------------------------------------------------------------------- */

#define IMG_W 256
#define IMG_H 256

struct vertex {
    float x, y;
    float r, g, b;
};

/* In Metal's clip space (y up); the picture's origin is at the top left, so these are the pixels of arcxe-vk's. */
static const struct vertex g_tri[3] = {
    { -0.5f,  0.5f, 1.0f, 0.0f, 0.0f },         /* pixel (64, 64): red */
    {  0.5f,  0.5f, 0.0f, 1.0f, 0.0f },         /* pixel (192, 64): green */
    {  0.0f, -0.5f, 0.0f, 0.0f, 1.0f },         /* pixel (128, 192): blue */
};

static NSString *const g_shader_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct VertexIn {\n"
     "    float2 position [[attribute(0)]];\n"
     "    float3 color [[attribute(1)]];\n"
     "};\n"
     "struct VertexOut {\n"
     "    float4 position [[position]];\n"
     "    float3 color;\n"
     "};\n"
     "vertex VertexOut tri_vertex(VertexIn in [[stage_in]])\n"
     "{\n"
     "    VertexOut out;\n"
     "    out.position = float4(in.position, 0.0, 1.0);\n"
     "    out.color = in.color;\n"
     "    return out;\n"
     "}\n"
     "fragment float4 tri_fragment(VertexOut in [[stage_in]])\n"
     "{\n"
     "    return float4(in.color, 1.0);\n"
     "}\n";

static const char *g_bundle, *g_ppm;
static int g_frames = 1, g_die_mid, g_ref;

/*
 * --sandbox: a sandbox profile this process applies to itself before any part runs, after it has started, as
 * WebKit's GPU process applies its own (tests/webkit/gpu-sandbox.sh gives it WebKit's profile and parameters).
 * sandbox-exec cannot stand in: it applies the profile before the program starts, and a profile that filters
 * system calls stops dyld itself. Both calls are libsystem_sandbox's and in no header of the SDK.
 */
int sandbox_init_with_parameters(const char *profile, uint64_t flags, const char *const parameters[], char **errorbuf);
void sandbox_free_error(char *errorbuf);

#define SANDBOX_PARAMS_MAX 32
static const char *g_sandbox;
static const char *g_sandbox_params[2 * SANDBOX_PARAMS_MAX + 1];   /* name, value, ..., NULL */
static int g_sandbox_nparams;

static bool sandbox_param(const char *arg)
{
    char *name = strdup(arg), *eq = name ? strchr(name, '=') : NULL;

    if (!eq || eq == name || g_sandbox_nparams >= SANDBOX_PARAMS_MAX) {
        free(name);
        return false;
    }
    *eq = 0;
    g_sandbox_params[2 * g_sandbox_nparams] = name;
    g_sandbox_params[2 * g_sandbox_nparams + 1] = eq + 1;
    g_sandbox_nparams++;
    return true;
}

static bool sandbox_apply(void)
{
    NSError *error = nil;
    NSString *text = [NSString stringWithContentsOfFile:@(g_sandbox) encoding:NSUTF8StringEncoding error:&error];
    char *why = NULL;

    if (!text) {
        fprintf(stderr, "sandbox: cannot read %s: %s\n", g_sandbox, error.localizedDescription.UTF8String);
        return false;
    }
    /*
     * WebKit's services read preferences from the files themselves, and may not change them, from before their
     * sandbox on (XPCServiceMain: CoreFoundation's "direct mode"): their profiles refuse cfprefsd. A process that
     * meets the refusal only later switches to that mode by itself and, on macOS 26.7, then waits forever for an
     * answer from its own connection (Metal's first list of devices asks IOSurface, which reads a preference).
     */
    void (*direct)(unsigned char) = (void (*)(unsigned char))dlsym(RTLD_DEFAULT, "_CFPrefsSetDirectModeEnabled");
    void (*readOnly)(unsigned char) = (void (*)(unsigned char))dlsym(RTLD_DEFAULT, "_CFPrefsSetReadOnly");
    if (direct)
        direct(1);
    if (readOnly)
        readOnly(1);
    /*
     * And what such a process has done long before it applies its profile, which the profile would refuse:
     * libdispatch's worker threads started (workq_open is on no list; refused, every queue but the main thread's
     * stood still), and the user's cache and temporary folders asked of confstr, which asks dirhelper and
     * opendirectoryd once and keeps the answer (WebKit passes both folders to its profile as parameters).
     */
    dispatch_group_t started = dispatch_group_create();
    dispatch_group_async(started, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{});
    dispatch_group_wait(started, DISPATCH_TIME_FOREVER);
    char folder[PATH_MAX];
    confstr(_CS_DARWIN_USER_CACHE_DIR, folder, sizeof(folder));
    confstr(_CS_DARWIN_USER_TEMP_DIR, folder, sizeof(folder));
    if (sandbox_init_with_parameters(text.UTF8String, 0, g_sandbox_params, &why)) {
        fprintf(stderr, "sandbox: %s was not applied: %s\n", g_sandbox, why ? why : strerror(errno));
        if (why)
            sandbox_free_error(why);
        return false;
    }
    printf("sandbox: %s applied with %d parameter(s); from here on this process is in it\n", g_sandbox,
           g_sandbox_nparams);
    return true;
}

struct run {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLTexture> target;
    id<MTLBuffer> readback, vertices;
    id<MTLRenderPipelineState> pipeline;
    uint8_t *pixels;                    /* the picture as last read back */
};

/* The registry entry of the accelerator service Metal makes the device of, 0 if there is none. */
static uint64_t accelerator_entry(io_service_t *service)
{
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ArcXeAccelerator"));
    uint64_t entry = 0;

    if (s)
        IORegistryEntryGetRegistryEntryID(s, &entry);
    if (service)
        *service = s;
    else if (s)
        IOObjectRelease(s);
    return entry;
}

/* DEVELOPMENT: the bundle's class asked for a device directly, as Metal's loader would ask it. */
@interface NSObject (ArcXeMetalDriverClass)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

static id<MTLDevice> device_from_bundle(void)
{
    NSString *path = [[NSURL fileURLWithPath:@(g_bundle)] URLByStandardizingPath].path;
    NSBundle *bundle = [NSBundle bundleWithPath:path];
    NSError *error = nil;
    io_service_t service = 0;

    if (![bundle loadAndReturnError:&error]) {
        printf("  the bundle at %s does not load: %s\n", path.UTF8String, error ? error.localizedDescription.UTF8String : "no bundle there");
        return nil;
    }
    Class cls = [bundle classNamed:@"ArcXeMTLDevice"];

    /*
     * Where the installed bundle's list gives every process a device, Metal has loaded the installed bundle into
     * this process already, and a class of the same name is there twice: the one asked by name is the installed
     * one. Run with ARCXE_METAL=0 then, so that the installed bundle answers Metal with no device and loads no
     * driver; this bundle's class is taken from its own binary, and asked with ARCXE_METAL=1.
     */
    const char *env = getenv("ARCXE_METAL");
    if (env && env[0] == '0' && !env[1]) {
        void *image = dlopen(bundle.executablePath.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL);
        void *own = image ? dlsym(image, "OBJC_CLASS_$_ArcXeMTLDevice") : NULL;

        if (own) {
            cls = (__bridge Class)own;
            setenv("ARCXE_METAL", "1", 1);
            printf("  ARCXE_METAL=0: Metal's own list was refused; the class is the one of %s\n", bundle.executablePath.UTF8String);
        }
    }
    accelerator_entry(&service);
    if (!service)
        service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ArcXe"));
    if (!cls) {
        printf("  the bundle has no class ArcXeMTLDevice\n");
        return nil;
    }
    return [[cls alloc] initWithAcceleratorPort:service];
}

static bool part_devices(struct run *r, bool print)
{
    NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();
    id<MTLDevice> def = MTLCreateSystemDefaultDevice();
    const uint64_t entry = accelerator_entry(NULL);

    if (g_ref) {
        /* this Mac's own device: the checks of the parts must pass on it as they must on the card */
        r->device = def;
        NEED(r->device, "--ref: this Mac has a Metal device");
        if (print)
            printf("devices: --ref, on %s\n", def.name.UTF8String);
        return true;
    }
    if (print)
        printf("devices: Metal lists %lu, the accelerator service is %s\n", (unsigned long)all.count,
               entry ? "in the registry" : "not in the registry");
    for (id<MTLDevice> d in all) {
        if (print)
            printf("  %s, registry ID %#llx\n", d.name.UTF8String, d.registryID);
        if ([d.name containsString:@"Arc"] && !r->device)
            r->device = d;
    }
    if (g_bundle) {
        r->device = device_from_bundle();
        NEED(r->device, "DEVELOPMENT: the class of %s gave a device (not Metal's loader: the device is not in Metal's list)",
             g_bundle);
    } else {
        NEED(entry, "the ArcXe accelerator service is in the registry (sudo sysctl debug.arcxe_metal=<seconds>)");
        NEED(r->device, "MTLCopyAllDevices lists the card (%lu device(s) listed)", (unsigned long)all.count);
        CHECK(r->device.registryID == entry, "its registry ID %#llx is the accelerator service's (%#llx)",
              r->device.registryID, entry);
    }
    id<MTLDevice> d = r->device;
    CHECK(d.name.length && [d.name containsString:@"Arc"], "name: %s", d.name.UTF8String);
    CHECK(!d.isLowPower && !d.isRemovable && !d.hasUnifiedMemory, "a discrete card: low power %d, removable %d, unified memory %d",
          d.isLowPower, d.isRemovable, d.hasUnifiedMemory);
    CHECK(d.isHeadless, "headless: no display is driven through it");
    CHECK(d.recommendedMaxWorkingSetSize >= (1ull << 30), "recommended working set %llu MiB", d.recommendedMaxWorkingSetSize >> 20);
    CHECK(d.maxBufferLength >= (16u << 20), "largest buffer %lu MiB", (unsigned long)(d.maxBufferLength >> 20));
    if (print) {
        printf("  %s: registry ID %#llx, location %lu, working set %llu MiB, largest buffer %lu MiB, allocated %lu KiB\n",
               d.name.UTF8String, d.registryID, (unsigned long)d.location, d.recommendedMaxWorkingSetSize >> 20,
               (unsigned long)(d.maxBufferLength >> 20), (unsigned long)(d.currentAllocatedSize >> 10));
        printf("  families: Common1 %d Common2 %d Common3 %d Mac2 %d Metal3 %d; default device: %s\n",
               [d supportsFamily:MTLGPUFamilyCommon1], [d supportsFamily:MTLGPUFamilyCommon2],
               [d supportsFamily:MTLGPUFamilyCommon3], [d supportsFamily:MTLGPUFamilyMac2], [d supportsFamily:MTLGPUFamilyMetal3],
               def ? def.name.UTF8String : "none");
    }
    return true;
}

static bool submit_and_wait(id<MTLCommandBuffer> cb, const char *what, double *took_ms)
{
    const double t0 = now_ms();

    [cb commit];
    [cb waitUntilCompleted];
    if (took_ms)
        *took_ms = now_ms() - t0;
    NEED(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "%s: the command buffer completed (status %lu%s%s)", what,
         (unsigned long)cb.status, cb.error ? ", " : "", cb.error ? cb.error.localizedDescription.UTF8String : "");
    return true;
}

static bool part_resources(struct run *r)
{
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                 width:IMG_W height:IMG_H mipmapped:NO];
    static uint8_t pattern[64 * 64 * 4], back[64 * 64 * 4];
    const MTLRegion region = MTLRegionMake2D(32, 96, 64, 64);
    double took = 0;

    r->queue = [r->device newCommandQueue];
    NEED(r->queue && r->queue.device == r->device, "a command queue");

    r->readback = [r->device newBufferWithLength:IMG_W * IMG_H * 4 options:MTLResourceStorageModeShared];
    NEED(r->readback && r->readback.length == IMG_W * IMG_H * 4 && r->readback.contents,
         "a shared buffer of %d bytes, mapped at %p", IMG_W * IMG_H * 4, r->readback.contents);
    r->pixels = r->readback.contents;
    bool zero = true;
    for (int i = 0; i < IMG_W * IMG_H * 4; i++)
        zero &= r->pixels[i] == 0;
    CHECK(zero, "a new buffer reads as zeroes");
    r->vertices = [r->device newBufferWithBytes:g_tri length:sizeof(g_tri) options:MTLResourceStorageModeShared];
    NEED(r->vertices && !memcmp(r->vertices.contents, g_tri, sizeof(g_tri)), "a buffer made of %zu bytes holds them", sizeof(g_tri));

    /* Managed, not private: the CPU writes and reads it below (replaceRegion, getBytes), which Metal allows for a
     * texture that has a copy the CPU can see, and for no other. On Apple's own device a private one crashes there. */
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeManaged;
    r->target = [r->device newTextureWithDescriptor:td];
    NEED(r->target && r->target.width == IMG_W && r->target.height == IMG_H && r->target.pixelFormat == MTLPixelFormatRGBA8Unorm,
         "a %d x %d RGBA8 texture in the card's memory", IMG_W, IMG_H);

    /* memory -> texture -> memory: a region written with a pattern comes back as it was */
    for (unsigned int i = 0; i < sizeof(pattern); i++)
        pattern[i] = (uint8_t)(i * 7 + (i >> 8) * 13 + 5);
    [r->target replaceRegion:region mipmapLevel:0 withBytes:pattern bytesPerRow:64 * 4];
    memset(back, 0xee, sizeof(back));
    [r->target getBytes:back bytesPerRow:64 * 4 fromRegion:region mipmapLevel:0];
    CHECK(!memcmp(pattern, back, sizeof(pattern)), "64 x 64 pixels written into the texture from memory read back unchanged");

    /* an empty command buffer goes to the card and comes back */
    if (!submit_and_wait([r->queue commandBuffer], "an empty command buffer", &took))
        return false;
    CHECK(1, "an empty command buffer was committed and completed after %.2f ms", took);
    return true;
}

/* The clear colour of frame n: exact in 8 bits, and another one each frame so that an old picture is noticed. */
static void clear_color(int frame, uint8_t rgba[4])
{
    rgba[0] = (uint8_t)(51 + (frame * 17) % 128);
    rgba[1] = (uint8_t)(102 + (frame * 29) % 128);
    rgba[2] = (uint8_t)(153 - (frame * 13) % 128);
    rgba[3] = 255;
}

static MTLRenderPassDescriptor *pass_for(struct run *r, int frame)
{
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    uint8_t c[4];

    clear_color(frame, c);
    pass.colorAttachments[0].texture = r->target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(c[0] / 255.0, c[1] / 255.0, c[2] / 255.0, c[3] / 255.0);
    return pass;
}

static void copy_out(struct run *r, id<MTLCommandBuffer> cb)
{
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];

    [blit copyFromTexture:r->target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake(IMG_W, IMG_H, 1) toBuffer:r->readback destinationOffset:0
   destinationBytesPerRow:IMG_W * 4 destinationBytesPerImage:IMG_W * IMG_H * 4];
    /* (a managed texture's copy for the CPU is brought up to date when a program asks: getBytes reads that copy) */
    [blit synchronizeResource:r->target];
    [blit endEncoding];
}

static bool part_clear(struct run *r, int frame, bool report)
{
    id<MTLCommandBuffer> cb = [r->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass_for(r, frame)];
    uint8_t want[4];
    int wrong = 0;
    double took = 0;

    NEED(enc, "clear: a render encoder for the texture");
    [enc endEncoding];
    copy_out(r, cb);
    memset(r->pixels, 0x5a, IMG_W * IMG_H * 4);
    if (!submit_and_wait(cb, "clear", &took))
        return false;
    clear_color(frame, want);
    for (int i = 0; i < IMG_W * IMG_H; i++)
        wrong += memcmp(r->pixels + 4 * i, want, 4) != 0;
    if (report || wrong)
        CHECK(!wrong, "clear: every pixel is %u,%u,%u,%u after a pass that only clears (%d wrong; pixel 0,0 reads %u,%u,%u,%u), %.2f ms",
              want[0], want[1], want[2], want[3], wrong, r->pixels[0], r->pixels[1], r->pixels[2], r->pixels[3], took);
    return !wrong;
}

static bool triangle_setup(struct run *r)
{
    MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    NSError *error = nil;
    double t0 = now_ms();

    id<MTLLibrary> lib = [r->device newLibraryWithSource:g_shader_source options:nil error:&error];
    NEED(lib, "triangle: the two shaders compiled from Metal source into a library%s%s", error ? ": " : "",
         error ? error.localizedDescription.UTF8String : "");
    CHECK(1, "triangle: library of %lu function(s) from Metal source, %.1f ms", (unsigned long)lib.functionNames.count, now_ms() - t0);
    id<MTLFunction> vs = [lib newFunctionWithName:@"tri_vertex"], fs = [lib newFunctionWithName:@"tri_fragment"];
    NEED(vs && fs && vs.functionType == MTLFunctionTypeVertex && fs.functionType == MTLFunctionTypeFragment,
         "triangle: the library has the vertex and the fragment function");

    vd.attributes[0].format = MTLVertexFormatFloat2;
    vd.attributes[0].offset = offsetof(struct vertex, x);
    vd.attributes[0].bufferIndex = 0;
    vd.attributes[1].format = MTLVertexFormatFloat3;
    vd.attributes[1].offset = offsetof(struct vertex, r);
    vd.attributes[1].bufferIndex = 0;
    vd.layouts[0].stride = sizeof(struct vertex);
    pd.vertexFunction = vs;
    pd.fragmentFunction = fs;
    pd.vertexDescriptor = vd;
    pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    t0 = now_ms();
    r->pipeline = [r->device newRenderPipelineStateWithDescriptor:pd error:&error];
    NEED(r->pipeline, "triangle: a render pipeline state of the two functions%s%s", error ? ": " : "",
         error ? error.localizedDescription.UTF8String : "");
    CHECK(1, "triangle: render pipeline state, %.1f ms", now_ms() - t0);
    return true;
}

/*
 * What the picture must be. The corners are at pixel (64,64), (192,64) and (128,192); a pixel is covered if its
 * centre is inside, and the two slanted edges pass a quarter of a pixel from the nearest centres, so the covered
 * set is exact: 8192 pixels. Inside, the colour is the corners' colours weighted by the centre's barycentric
 * coordinates. Tolerances as in tools/arcxe-vk.c: 8 pixels on the wrong side of an edge, 2 of 255 per channel
 * inside, none for the clear colour.
 */
#define TRI_COVER_TOLERANCE 8
#define TRI_COLOR_TOLERANCE 2

static bool triangle_verify(const uint8_t *pixels, int frame, bool report, const char *how)
{
    const double ax = 64, ay = 64, bx = 192, by = 64, cx = 128, cy = 192;
    const double area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    uint8_t clear[4];
    int covered = 0, expected = 0, wrong_cover = 0, wrong_clear = 0, wrong_color = 0, worst = 0;

    clear_color(frame, clear);
    for (int y = 0; y < IMG_H; y++) {
        for (int x = 0; x < IMG_W; x++) {
            const uint8_t *px = pixels + 4 * (y * IMG_W + x);
            const double qx = x + 0.5, qy = y + 0.5;
            const double wa = ((bx - qx) * (cy - qy) - (cx - qx) * (by - qy)) / area;
            const double wb = ((cx - qx) * (ay - qy) - (ax - qx) * (cy - qy)) / area;
            const double wc = 1.0 - wa - wb;
            const bool inside = wa > 0 && wb > 0 && wc > 0;
            const bool is_clear = !memcmp(px, clear, 4);

            expected += inside;
            if (!inside) {
                if (!is_clear) {
                    if (px[3] == 255 && abs(px[0] + px[1] + px[2] - 255) <= 3 * TRI_COLOR_TOLERANCE)
                        wrong_cover++, covered++;
                    else
                        wrong_clear++;
                }
                continue;
            }
            if (is_clear) {
                wrong_cover++;
                continue;
            }
            covered++;
            const int want[4] = { (int)lround(wa * 255), (int)lround(wb * 255), (int)lround(wc * 255), 255 };
            for (int ch = 0; ch < 4; ch++) {
                const int d = abs(px[ch] - want[ch]);

                if (d > worst)
                    worst = d;
                if (d > TRI_COLOR_TOLERANCE) {
                    wrong_color++;
                    break;
                }
            }
        }
    }
    const bool ok = abs(covered - expected) <= TRI_COVER_TOLERANCE && wrong_cover <= TRI_COVER_TOLERANCE && !wrong_clear && !wrong_color;
    const uint8_t *corner = pixels, *centre = pixels + 4 * (107 * IMG_W + 128);
    if (report || !ok) {
        CHECK(expected == 8192, "the triangle should cover %d pixels of %d", expected, IMG_W * IMG_H);
        CHECK(abs(covered - expected) <= TRI_COVER_TOLERANCE && wrong_cover <= TRI_COVER_TOLERANCE,
              "triangle (%s): %d pixels covered, %d expected; %d on the wrong side (tolerance %d)", how, covered, expected,
              wrong_cover, TRI_COVER_TOLERANCE);
        CHECK(!wrong_clear, "triangle (%s): outside it every pixel is the clear colour %u,%u,%u,%u (pixel 0,0 reads %u,%u,%u,%u; %d wrong)",
              how, clear[0], clear[1], clear[2], clear[3], corner[0], corner[1], corner[2], corner[3], wrong_clear);
        CHECK(!wrong_color, "triangle (%s): inside it every pixel is its corners' colours blended, within %d of 255 (worst %d; "
              "%d pixels off; the centre reads %u,%u,%u,%u)", how, TRI_COLOR_TOLERANCE, worst, wrong_color, centre[0], centre[1],
              centre[2], centre[3]);
    }
    return ok;
}

static bool part_triangle(struct run *r, int frame, bool report)
{
    static uint8_t again[IMG_W * IMG_H * 4];
    id<MTLCommandBuffer> cb = [r->queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass_for(r, frame)];
    double took = 0;

    NEED(enc, "triangle: a render encoder for the texture");
    [enc setRenderPipelineState:r->pipeline];
    [enc setVertexBuffer:r->vertices offset:0 atIndex:0];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    copy_out(r, cb);
    memset(r->pixels, 0x5a, IMG_W * IMG_H * 4);
    if (g_die_mid) {
        [cb commit];
        printf("triangle: committed; exiting without waiting for it and without giving anything back\n");
        fflush(stdout);
        _exit(0);
    }
    if (!submit_and_wait(cb, "triangle", &took))
        return false;
    if (report)
        CHECK(1, "triangle: clear, draw and copy into the buffer, %.2f ms from commit to completed", took);
    bool ok = triangle_verify(r->pixels, frame, report, "blit into a buffer");
    /* the same picture, read the other way */
    memset(again, 0xa5, sizeof(again));
    [r->target getBytes:again bytesPerRow:IMG_W * 4 fromRegion:MTLRegionMake2D(0, 0, IMG_W, IMG_H) mipmapLevel:0];
    const bool same = !memcmp(again, r->pixels, sizeof(again));
    if (report || !same)
        CHECK(same, "triangle: getBytes returns the same %d bytes as the blit", IMG_W * IMG_H * 4);
    if (g_ppm && report) {
        FILE *f = fopen(g_ppm, "wb");

        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", IMG_W, IMG_H);
            for (int i = 0; i < IMG_W * IMG_H; i++)
                fwrite(r->pixels + 4 * i, 1, 3, f);
            fclose(f);
        }
    }
    return ok && same;
}

enum { PART_ALL, PART_DEVICES, PART_RESOURCES, PART_CLEAR, PART_TRIANGLE, PART_EVERYTHING, PART_BIND, PART_TEXTURE,
       PART_RASTER, PART_COMPUTE, PART_BLIT, PART_GAPS, PART_EVERY, PART_ARGBUF, PART_CAPS, PART_FRAMEWORKS, PART_BROAD, PART_LAYER,
       PART_COMPOSITOR, PART_SERVER, PART_PIPE, PART_LOST, PART_FAMILY, PART_APPS, PART_METAL3 };

/* resources, clear, triangle: as before the parts of tools/metal/ existed */
static bool run_old(struct run *r, int part, double t0)
{
    if (!part_resources(r))
        return false;
    if (part == PART_RESOURCES)
        return true;
    if (part == PART_ALL || part == PART_TRIANGLE)
        if (!triangle_setup(r))
            return false;
    int bad = 0;
    for (int frame = 0; frame < g_frames; frame++) {
        if (part == PART_ALL || part == PART_CLEAR)
            bad += !part_clear(r, frame, frame == 0);
        if (part == PART_ALL || part == PART_TRIANGLE)
            bad += !part_triangle(r, frame + 1, frame == 0);
        if (bad > 4)
            break;                      /* (each has said what was wrong) */
    }
    if (g_frames > 1)
        CHECK(!bad, "%d frames on one device: every one as it should be (%d not), %.0f ms", g_frames, bad, now_ms() - t0);
    CHECK(r->device.currentAllocatedSize > 0, "the device counts %lu KiB of memory held by this process",
          (unsigned long)(r->device.currentAllocatedSize >> 10));
    return !bad;
}

/* The parts of tools/metal/: each on the device, with a queue of its own. */
static bool run_parts(struct run *r, int part)
{
    static const struct { int part; const char *name; bool (*run)(struct amt *); } parts[] = {
        { PART_BIND, "bind", amt_part_bind },       { PART_TEXTURE, "texture", amt_part_texture },
        { PART_RASTER, "raster", amt_part_raster }, { PART_COMPUTE, "compute", amt_part_compute },
        { PART_BLIT, "blit", amt_part_blit },       { PART_GAPS, "gaps", amt_part_gaps },
        { PART_EVERY, "every", amt_part_every },    { PART_ARGBUF, "argbuf", amt_part_argbuf },
        { PART_CAPS, "caps", amt_part_caps },
        { PART_FAMILY, "family", amt_part_family },
        { PART_APPS, "apps", amt_part_apps },
        { PART_METAL3, "metal3", amt_part_metal3 },
        { PART_FRAMEWORKS, "frameworks", amt_part_frameworks },
        { PART_BROAD, "broad", amt_part_broad },
        { PART_LAYER, "layer", amt_part_layer },
        { PART_COMPOSITOR, "compositor", amt_part_compositor },
        { PART_SERVER, "server", amt_part_server },
        { PART_PIPE, "pipe", amt_part_pipe },
        { PART_LOST, "lost", amt_part_lost },
    };
    bool ok = true;

    for (unsigned int i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
        /* (--all is every part but the two that are asked for by name: Apple's frameworks, and the lost device) */
        if (part != parts[i].part &&
            !(part == PART_EVERYTHING && parts[i].part != PART_LOST && parts[i].part != PART_FRAMEWORKS && parts[i].part != PART_BROAD &&
              parts[i].part != PART_LAYER && parts[i].part != PART_COMPOSITOR && parts[i].part != PART_SERVER &&
              parts[i].part != PART_PIPE))
            continue;
        if (parts[i].part == PART_PIPE && g_ref) {
            printf("pipe: not run on a device of Apple's (the display pipe is the kext's)\n");
            continue;
        }
        if (parts[i].part == PART_LOST && g_ref) {
            printf("lost: not run on a device of Apple's (a shader that never ends would hang this Mac's GPU)\n");
            continue;
        }
        struct amt t = { .dev = r->device, .queue = [r->device newCommandQueue], .ref = g_ref };
        const int checks = g_checks, failed = g_failed;
        const double t0 = now_ms();

        NEED(t.queue, "%s: a command queue", parts[i].name);
        @autoreleasepool {
            ok &= parts[i].run(&t);
        }
        printf("%s: %d checks, %d failed, %.0f ms\n", parts[i].name, g_checks - checks, g_failed - failed, now_ms() - t0);
    }
    return ok;
}

static struct amt_window_options g_window = { .view = NULL };

/* --window: the device as for every part, then the window (tools/metal/amt_window.m). */
static bool run_window(void)
{
    struct run r = { 0 };

    if (!part_devices(&r, true))
        return false;
    struct amt t = { .dev = r.device, .queue = [r.device newCommandQueue], .ref = g_ref };
    NEED(t.queue, "window: a command queue");
    return amt_window(&t, &g_window);
}

static bool run_once(int part, bool print)
{
    struct run r = { 0 };
    const double t0 = now_ms();

    if (!part_devices(&r, print))
        return false;
    if (part == PART_DEVICES)
        return true;
    if (part >= PART_BIND)
        return run_parts(&r, part);
    if (part == PART_EVERYTHING) {
        const bool ok = run_old(&r, PART_ALL, t0);

        return run_parts(&r, part) && ok;
    }
    return run_old(&r, part, t0);
}

int main(int argc, char **argv)
{
    int part = PART_ALL, loops = 1;

    setvbuf(stdout, NULL, _IOLBF, 0);
    g_amt_argv = argv;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v"))
            g_verbose = 1;
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) {
            const char *p = argv[++i];

            part = !strcmp(p, "devices") ? PART_DEVICES : !strcmp(p, "resources") ? PART_RESOURCES :
                   !strcmp(p, "clear") ? PART_CLEAR : !strcmp(p, "triangle") ? PART_TRIANGLE :
                   !strcmp(p, "bind") ? PART_BIND : !strcmp(p, "texture") ? PART_TEXTURE : !strcmp(p, "raster") ? PART_RASTER :
                   !strcmp(p, "compute") ? PART_COMPUTE : !strcmp(p, "blit") ? PART_BLIT : !strcmp(p, "caps") ? PART_CAPS :
                   !strcmp(p, "gaps") ? PART_GAPS : !strcmp(p, "every") ? PART_EVERY : !strcmp(p, "argbuf") ? PART_ARGBUF :
                   !strcmp(p, "frameworks") ? PART_FRAMEWORKS : !strcmp(p, "broad") ? PART_BROAD : !strcmp(p, "layer") ? PART_LAYER :
                   !strcmp(p, "compositor") ? PART_COMPOSITOR : !strcmp(p, "server") ? PART_SERVER : !strcmp(p, "pipe") ? PART_PIPE :
                   !strcmp(p, "lost") ? PART_LOST : !strcmp(p, "family") ? PART_FAMILY :
                   !strcmp(p, "apps") ? PART_APPS : !strcmp(p, "metal3") ? PART_METAL3 : -1;
        } else if (!strcmp(argv[i], "--all"))
            part = PART_EVERYTHING;
        else if (!strcmp(argv[i], "--ref"))
            g_ref = 1;
        else if (!strcmp(argv[i], "--unannounced"))
            g_amt_unannounced = 1;
        else if (!strcmp(argv[i], "--sub") && i + 1 < argc)
            g_amt_filter = argv[++i];
        else if (!strcmp(argv[i], "--record") && i + 1 < argc) {
            if (!amt_record_open(argv[++i])) {
                fprintf(stderr, "cannot write %s\n", argv[i]);
                return 2;
            }
        } else if (!strcmp(argv[i], "--frames") && i + 1 < argc)
            g_frames = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--loop") && i + 1 < argc)
            loops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--die-mid"))
            g_die_mid = 1;
        else if (!strcmp(argv[i], "--ppm") && i + 1 < argc)
            g_ppm = argv[++i];
        else if (!strcmp(argv[i], "--bundle") && i + 1 < argc)
            g_bundle = argv[++i];
        else if (!strcmp(argv[i], "--sandbox") && i + 1 < argc)
            g_sandbox = argv[++i];
        else if (!strcmp(argv[i], "--sandbox-param") && i + 1 < argc) {
            if (!sandbox_param(argv[++i]))
                part = -1;
        } else if (!strcmp(argv[i], "--window"))
            g_window.view = g_window.view ?: "layer";
        else if (!strcmp(argv[i], "--view") && i + 1 < argc)
            g_window.view = argv[++i];
        else if (!strcmp(argv[i], "--seconds") && i + 1 < argc)
            g_window.seconds = atof(argv[++i]);
        else if (!strcmp(argv[i], "--size") && i + 1 < argc)
            sscanf(argv[++i], "%ux%u", &g_window.w, &g_window.h);
        else if (!strcmp(argv[i], "--script") && i + 1 < argc)
            g_window.script = argv[++i];
        else if (!strcmp(argv[i], "--fbonly"))
            g_window.fbonly = true;
        else if (!strcmp(argv[i], "--capture") && i + 1 < argc)
            g_window.capture = argv[++i];
        else
            part = -1;
    }
    if (part < 0 || g_frames < 1 || loops < 1) {
        fprintf(stderr, "usage: arcxe-metal [-v] [--only devices|resources|clear|triangle|bind|texture|raster|compute|blit|gaps|every|argbuf|\n"
                        "                                    caps|family|frameworks|broad|layer|compositor|server|pipe|lost]\n"
                        "                   [--all] [--sub text] [--ref] [--unannounced] [--record file] [--frames n] [--loop n]\n"
                        "                   [--die-mid]\n"
                        "                   [--ppm file] [--bundle <ArcXeMTLDriver.bundle>]\n"
                        "                   [--sandbox <profile.sb> [--sandbox-param NAME=VALUE]...]\n"
                        "                   [--window [--view layer|mtkview|skview|scnview] [--seconds n] [--size WxH]\n"
                        "                             [--script resize,move,cover,minimize] [--fbonly] [--capture file.png]]\n");
        return 2;
    }
    if (g_sandbox && !sandbox_apply())
        return 2;
    /*
     * The parts that play WindowServer's part (Core Animation's renderer on a desktop's layer trees, what a
     * compositor asks beyond it, the display pipe) are told what WindowServer is told: GPU family Common1 and no
     * other (metal/driver/AXMDevice.m, supportsFamily:). Core Animation chooses other functions for a device of
     * family Mac2, one of which the translator cannot translate yet (Tc33Xh_Isrc: a load of half4 through a
     * pointer to a struct of other types), and its renderer ends the process when a pipeline state is refused.
     * ARCXE_METAL_FAMILY=mac2 in the environment runs them with the answer every other process gets.
     */
    if (part == PART_COMPOSITOR || part == PART_SERVER || part == PART_PIPE)
        setenv("ARCXE_METAL_FAMILY", "common1", 0);
    const double t0 = now_ms();
    if (g_window.view) {
        @autoreleasepool {
            run_window();
        }
        amt_record_close();
        printf("%d checks, %d failed, %.0f ms\n", g_checks, g_failed, now_ms() - t0);
        return g_failed ? 1 : 0;
    }
    for (int l = 0; l < loops; l++) {
        @autoreleasepool {
            if (!run_once(part, l == 0) && loops > 1) {
                printf("  (stopped in sequence %d of %d)\n", l + 1, loops);
                break;
            }
        }
    }
    amt_record_close();
    printf("%d checks, %d failed, %.0f ms\n", g_checks, g_failed, now_ms() - t0);
    return g_failed ? 1 : 0;
}
