// SPDX-License-Identifier: MIT
//
// arcxe-regid: asks Metal what CoreDisplay asks it for a display's accelerator (CoreDisplay::CreateMetalDevice,
// read in macOS 26.6.1): for each Metal device, MTLCopyDeviceForRegistryID(the device's registry ID), and for each
// IOAccelerator service in the registry, MTLCopyDeviceForRegistryID(the service's registry ID). In WindowServer a
// display with a display pipe whose accelerator gets no device this way is an assertion ("Failed to create
// MetalDevice"), which is how the first boot-pipe experiment in the VM ended (docs/HANDOFF.md, 2026-11-28).
//
//   clang -fobjc-arc -O1 -Wall tools/arcxe-regid.m -framework Metal -framework IOKit -framework Foundation -o out/arcxe-regid
//   ARCXE_METAL=1 out/arcxe-regid          (with the accelerator service published: sudo sysctl debug.arcxe_metal=60)
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <objc/runtime.h>

extern id<MTLDevice> MTLCopyDeviceForRegistryID(uint64_t registryID);     // Metal.framework, not in the SDK's headers

int main(int argc, char **argv)
{
    @autoreleasepool {
        int bad = 0;
        NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();
        printf("MTLCopyAllDevices: %lu device(s)\n", (unsigned long)all.count);
        for (id<MTLDevice> d in all) {
            const uint64_t rid = d.registryID;
            id<MTLDevice> again = MTLCopyDeviceForRegistryID(rid);
            printf("  %s (%s): registryID %#llx headless %d -> MTLCopyDeviceForRegistryID: %s%s\n", d.name.UTF8String,
                   object_getClassName(d), rid, (int)d.isHeadless, again ? object_getClassName(again) : "nil",
                   again == d ? " (the same object)" : again ? " (another object)" : "");
            if (!again) bad++;
        }
        io_iterator_t it = IO_OBJECT_NULL;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOAccelerator"), &it) == KERN_SUCCESS) {
            io_service_t s;
            while ((s = IOIteratorNext(it))) {
                uint64_t rid = 0;
                io_name_t cls = "";
                IORegistryEntryGetRegistryEntryID(s, &rid);
                IOObjectGetClass(s, cls);
                id<MTLDevice> d = MTLCopyDeviceForRegistryID(rid);
                printf("IOAccelerator service %s, registry ID %#llx -> MTLCopyDeviceForRegistryID: %s\n", cls, rid,
                       d ? d.name.UTF8String : "nil");
                if (!d) bad++;
                IOObjectRelease(s);
            }
            IOObjectRelease(it);
        }
        printf("%d not found\n", bad);
        // With --inherited: the creation methods ("new...") that Metal's base class has and the driver's class does
        // not replace. Each is answered by _MTLDevice, some of them with nil and no error (as
        // newComputePipelineStateWithDescriptor:error: was, which Core Animation calls): candidates to look at.
        if (argc > 1 && !strcmp(argv[1], "--inherited") && all.count) {
            Class base = objc_getClass("_MTLDevice");
            NSMutableSet<NSString *> *own = [NSMutableSet new];
            for (Class c = object_getClass(all[0]); c && c != base; c = class_getSuperclass(c)) {
                unsigned n = 0;
                Method *m = class_copyMethodList(c, &n);
                for (unsigned i = 0; i < n; i++) [own addObject:NSStringFromSelector(method_getName(m[i]))];
                free(m);
            }
            unsigned n = 0, listed = 0;
            Method *m = base ? class_copyMethodList(base, &n) : NULL;
            NSMutableArray<NSString *> *names = [NSMutableArray new];
            for (unsigned i = 0; i < n; i++) {
                NSString *name = NSStringFromSelector(method_getName(m[i]));
                if ([name hasPrefix:@"new"] && ![own containsObject:name]) [names addObject:name];
            }
            free(m);
            for (NSString *name in [names sortedArrayUsingSelector:@selector(compare:)]) { printf("  base only: %s\n", name.UTF8String); listed++; }
            printf("%u creation method(s) of _MTLDevice the driver's class does not replace\n", listed);
        }
        return bad ? 1 : 0;
    }
}
