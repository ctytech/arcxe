// SPDX-License-Identifier: MIT
//
// arcxe-kernel: builds compute pipelines from the kernels of a compiled Metal library on the ArcXe device, the ways
// Core Animation does, and says what Metal answered. Written for `compute_average_luma` of QuartzCore's library:
// inside WindowServer its pipeline did not build ("Metal failed to build compute pipeline"), which Core Animation
// answers with abort_with_payload: the end of the first logged-in session on the card (docs/HANDOFF.md, 2026-11-28).
//
//   clang -fobjc-arc -O1 -Wall tools/arcxe-kernel.m -framework Metal -framework Foundation -o out/arcxe-kernel
//   ARCXE_METAL=1 out/arcxe-kernel [library.metallib] [function ...]      (the accelerator service published)
// Without a library: QuartzCore's. Without functions: every kernel of the library.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

@protocol AXKPrivate
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor error:(NSError **)error;
- (BOOL)supportsTileShaders;
@end

/*
 * Which kernels of QuartzCore's library Core Animation can ask a device for (read in QuartzCore of macOS 26.6.1,
 * CA::OGL::MetalContext): its feature bits are the device's answers to supportsFamily: for Apple1 to Apple9 and to a
 * few yes-or-no properties. The tile kernels (tile_*: get_tile_pipeline, tile_downsample_surface,
 * tile_simd_blur_surface, the tile branch of calculate_average_luma, their part of warmup_shaders) are behind
 * -supportsTileShaders; the imageblock form of the variable blur (create_variable_blur_mip_surface, which asks for
 * variable_blur_copy_base_mip_compute) is behind supportsFamily:Apple4, and without it Core Animation takes its
 * render-pass form. A kernel that does not build is the end of WindowServer only if it can be asked for.
 */
static const char *axk_gate(NSString *name, id<MTLDevice> dev, BOOL *open)
{
    if ([name hasPrefix:@"tile_"]) {
        *open = [(id)dev respondsToSelector:@selector(supportsTileShaders)] && [(id<AXKPrivate>)dev supportsTileShaders];
        return "-supportsTileShaders";
    }
    if ([name isEqualToString:@"variable_blur_copy_base_mip_compute"]) {
        *open = [dev supportsFamily:MTLGPUFamilyApple4];
        return "supportsFamily:Apple4";
    }
    *open = YES;
    return NULL;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        NSString *path = argc > 1 ? @(argv[1]) : @"/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib";
        id<MTLDevice> dev = nil;
        for (id<MTLDevice> d in MTLCopyAllDevices())
            if ([d.name containsString:@"Arc"]) dev = d;
        if (!dev) { printf("no ArcXe device (is the service published, and ARCXE_METAL=1 set?)\n"); return 2; }
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:path] error:&err];
        if (!lib) { printf("no library: %s\n", err.description.UTF8String); return 2; }
        NSMutableArray<NSString *> *names = [NSMutableArray new];
        for (int i = 2; i < argc; i++) [names addObject:@(argv[i])];
        if (!names.count) [names addObjectsFromArray:lib.functionNames];
        int kernels = 0, bad = 0, unreachable = 0;
        for (NSString *name in names) {
            id<MTLFunction> f = [lib newFunctionWithName:name];
            if (!f) { printf("%s: no such function\n", name.UTF8String); bad++; continue; }
            if (f.functionType != MTLFunctionTypeKernel) continue;
            kernels++;
            err = nil;
            id<MTLComputePipelineState> a = [dev newComputePipelineStateWithFunction:f error:&err];
            NSError *err2 = nil;
            MTLComputePipelineDescriptor *desc = [MTLComputePipelineDescriptor new];
            desc.computeFunction = f;
            desc.label = name;
            MTLComputePipelineReflection *refl = nil;
            id<MTLComputePipelineState> b = [dev newComputePipelineStateWithDescriptor:desc
                options:MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo reflection:&refl error:&err2];
            /* Core Animation's own call (CA::OGL::MetalContext::get_compute_pipeline, read in QuartzCore of macOS
             * 26.6.1): a descriptor with a label and the function, and a selector that is not in the SDK's headers. */
            NSError *err3 = nil;
            id c = nil;
            const BOOL has3 = [(id)dev respondsToSelector:@selector(newComputePipelineStateWithDescriptor:error:)];
            desc.label = [NSString stringWithFormat:@"com.apple.coreanimation.%@", name];
            c = [(id<AXKPrivate>)dev newComputePipelineStateWithDescriptor:desc error:&err3];
            BOOL open = YES;
            const char *gate = axk_gate(name, dev, &open);
            if (a && b && c) {
                printf("%s: ok (threads %lu x %lu, %lu arguments)\n", name.UTF8String, (unsigned long)a.threadExecutionWidth,
                       (unsigned long)(a.maxTotalThreadsPerThreadgroup / a.threadExecutionWidth), (unsigned long)refl.arguments.count);
            } else if (gate && !open) {
                /* does not build, and Core Animation cannot ask this device for it */
                unreachable++;
                printf("%s: does not build here, and is not asked for: Core Animation asks for it only if the device says yes to %s, and this one says no\n",
                       name.UTF8String, gate);
            } else {
                bad++;
                printf("%s: FAILED%s%s\n  with function:   %s\n  with descriptor: %s\n  Core Animation's call (-newComputePipelineStateWithDescriptor:error:, the device %s to it): %s\n",
                       name.UTF8String, gate ? ", and the device says yes to " : "", gate ? gate : "",
                       a ? "ok" : err.description.UTF8String, b ? "ok" : err2.description.UTF8String,
                       has3 ? "responds" : "DOES NOT RESPOND", c ? "ok" : err3 ? err3.description.UTF8String : "nil, error (null)");
            }
        }
        printf("the device: supportsTileShaders %d, supportsFamily Apple4 %d, Common1 %d\n",
               (int)([(id)dev respondsToSelector:@selector(supportsTileShaders)] && [(id<AXKPrivate>)dev supportsTileShaders]),
               (int)[dev supportsFamily:MTLGPUFamilyApple4], (int)[dev supportsFamily:MTLGPUFamilyCommon1]);
        printf("%d kernel(s), %d failed, %d that do not build and cannot be asked for\n", kernels, bad, unreachable);
        return bad ? 1 : 0;
    }
}
