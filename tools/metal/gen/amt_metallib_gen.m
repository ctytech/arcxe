/* SPDX-License-Identifier: MIT */
/*
 * Makes tools/metal/amt_metallib.h: what Apple's compiler makes of tools/metal/amt_metallib.metal, as the bytes of
 * a .metallib, for the test "gaps.metallib" of tools/arcxe-metal. NOT part of the test program: it asks Metal's
 * library object for its container (-[_MTLLibrary libraryDataContents], not a public method), because a Mac with
 * the Command Line Tools alone has no `metal` command to make a .metallib with.
 *
 * Usage: amt_metallib_gen <source.metal> <out.h> [ArcXeMTLDriver.bundle]
 *   without a bundle the Mac's own Metal device compiles; with one, the device of that bundle (the machine with
 *   the card has no other, and a library made on the older macOS loads on the newer one).
 * tools/metal/amt_metallib.sh runs it. (In a directory of its own: build/build_metal_tests.sh takes every .m of tools/metal/.)
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>

@interface NSObject (Gen)
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
- (id)libraryDataContents;
@end

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 3) {
            fprintf(stderr, "usage: amt_metallib_gen <source.metal> <out.h> [ArcXeMTLDriver.bundle]\n");
            return 2;
        }
        id<MTLDevice> dev = nil;
        NSError *error = nil;
        if (argc > 3) {
            NSBundle *b = [NSBundle bundleWithPath:[[NSURL fileURLWithPath:@(argv[3])] URLByStandardizingPath].path];
            if (![b loadAndReturnError:&error]) {
                fprintf(stderr, "the bundle does not load: %s\n", error.localizedDescription.UTF8String);
                return 1;
            }
            dev = [[[b classNamed:@"ArcXeMTLDevice"] alloc]
                   initWithAcceleratorPort:IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("ArcXe"))];
        } else {
            dev = MTLCreateSystemDefaultDevice();
        }
        NSString *source = [NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&error];
        id<MTLLibrary> lib = dev && source ? [dev newLibraryWithSource:source options:nil error:&error] : nil;
        if (!lib || ![(id)lib respondsToSelector:@selector(libraryDataContents)]) {
            fprintf(stderr, "no library: %s\n", error ? error.localizedDescription.UTF8String : "no device, no source, or no contents");
            return 1;
        }
        NSData *data = [NSData dataWithData:[(id)lib libraryDataContents]];
        unsigned char sha[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(data.bytes, (CC_LONG)data.length, sha);
        NSMutableString *h = [NSMutableString new];
        [h appendString:@"/* SPDX-License-Identifier: MIT */\n/*\n"];
        [h appendFormat:@" * A Metal library for the test \"gaps.metallib\" of tools/arcxe-metal: what Apple's compiler (macOS %@) made of\n"
                         " * tools/metal/amt_metallib.metal, as -[_MTLLibrary libraryDataContents] gave it. Made by tools/metal/amt_metallib.sh;\n"
                         " * do not edit. %lu bytes, sha256 %02x%02x%02x%02x%02x%02x%02x%02x. Three functions: mlib_vs, mlib_fs, mlib_kernel.\n */\n",
                        [NSProcessInfo processInfo].operatingSystemVersionString, (unsigned long)data.length, sha[0], sha[1], sha[2], sha[3],
                        sha[4], sha[5], sha[6], sha[7]];
        [h appendFormat:@"static const unsigned char amt_metallib[%lu] = {", (unsigned long)data.length];
        const unsigned char *p = data.bytes;
        for (NSUInteger i = 0; i < data.length; i++)
            [h appendFormat:@"%s%u,", i % 24 ? "" : "\n    ", p[i]];
        [h appendString:@"\n};\n"];
        if (![h writeToFile:@(argv[2]) atomically:YES encoding:NSUTF8StringEncoding error:&error]) {
            fprintf(stderr, "cannot write %s\n", argv[2]);
            return 1;
        }
        printf("%s: %lu bytes of library\n", argv[2], (unsigned long)data.length);
    }
    return 0;
}
