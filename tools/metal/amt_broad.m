/* SPDX-License-Identifier: MIT */
/*
 * arcxe-metal, part "broad": Apple's frameworks on the device, broadly. The part "frameworks" hands each of them
 * the device and asks for a picture or three; this asks for what they have:
 *
 *   ci          Core Image: every built-in filter (CIFilter filterNamesInCategory:kCICategoryBuiltIn) that gives a
 *               picture with ordinary inputs: its defaults, and for what has no default a test picture, a mask, a
 *               colour, a point, a text, a table. Each rendered by a CIContext on the device into a texture.
 *   mps         Metal Performance Shaders: its image kernels (filters, morphology, thresholds, statistics,
 *               histograms, pyramids, scaling, arithmetic), matrix kernels and neural-network kernels
 *   scenekit    SCNRenderer: lights of every kind, shadows, materials of every lighting model (physically based
 *               among them), textures, transparency, a scene of many nodes
 *   spritekit   SKRenderer: a shader of the program's own, particles, text, an effect node, shapes, a crop node,
 *               blend modes, lights
 *
 * These bring hundreds of shaders the project did not write. No result is computed here: what a case must give is
 * what the same call gives on Apple's own device. Every case records what it read back with a tolerance
 * (tests/metal/compare.py compares the two machines' records), and counts as "ran" if the framework gave a
 * picture at all. A case that Apple's device does not run either is no case (it is listed as not run).
 *
 * Asked for by name (--only broad [--sub ci|mps|scenekit|spritekit]): not part of --all.
 *   AMT_BROAD_SKIP=<name>,<name>...   leave these cases out (a case that ends the process is found by the name
 *                                     printed before it, with -v)
 *   AMT_BROAD_SOFTWARE=1              Core Image only: render with Core Image's own software renderer, not on the
 *                                     device (for telling a difference of Core Image's between two systems from
 *                                     one of the device's)
 */
#import "amt.h"
#import "amt_more.h"

#import <AppKit/AppKit.h>
#import <CoreImage/CoreImage.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#import <SceneKit/SceneKit.h>
#import <SpriteKit/SpriteKit.h>

enum { BN = 64 };       /* the pictures are BN x BN */

static unsigned g_ran, g_not_run;

static bool broad_skip(NSString *name)
{
    const char *list = getenv("AMT_BROAD_SKIP");

    if (!list || !list[0])
        return false;
    for (NSString *one in [@(list) componentsSeparatedByString:@","])
        if ([one isEqualToString:name])
            return true;
    return false;
}

/*
 * --sub <group> runs a group; --sub <group>.<text> the cases of the group whose name contains the text
 * (--sub ci.CIBloom, --sub mps.image.sobel).
 */
static bool broad_group_wanted(const char *group)
{
    const size_t n = strlen(group);

    return !g_amt_filter || !strcmp(g_amt_filter, group) || (!strncmp(g_amt_filter, group, n) && g_amt_filter[n] == '.');
}

static bool broad_case_wanted(const char *group, const char *name)
{
    char full[200];

    if (!g_amt_filter || !strcmp(g_amt_filter, group))
        return true;
    snprintf(full, sizeof(full), "%s.%s", group, name);
    return strstr(full, g_amt_filter) != NULL;
}

/* a case that did not give a picture: said, and counted */
static void broad_not_run(NSString *name, NSString *why)
{
    g_not_run++;
    printf("       not run: %s: %s\n", name.UTF8String, why.UTF8String);
}

static void broad_ran(const char *record, const void *bytes, size_t n, char kind, double tol)
{
    g_ran++;
    amt_record(record, kind, tol, bytes, n);
}

static unsigned g_failed_cases;

/*
 * One case: `body` gives what it read back, or nil and why. A case that gives nothing on a device of Apple's is no
 * case (the test asks for something the framework does not do); on the card it is a failure of the case.
 */
static void broad_case(struct amt *t, const char *group, const char *name, char kind, double tol, NSData *(^body)(NSString **why))
{
    char record[200];
    NSString *full = [NSString stringWithFormat:@"%s.%s", group, name], *why = nil;
    NSData *got = nil;

    if (!broad_case_wanted(group, name))
        return;
    if (broad_skip(full)) {
        broad_not_run(full, @"left out by AMT_BROAD_SKIP");
        return;
    }
    if (g_verbose) {
        printf("   %s\n", full.UTF8String);
        fflush(stdout);
    }
    @autoreleasepool {
        @try {
            got = body(&why);
        } @catch (NSException *e) {
            why = [NSString stringWithFormat:@"it raised: %@", e.reason ?: e.name];
            got = nil;
        }
    }
    if (!got.length) {
        if (t->ref) {
            broad_not_run(full, why ?: @"it gave nothing");
        } else {
            g_failed_cases++;
            amt_check(0, "%s: the framework gives a result on the device (%s)", full.UTF8String, (why ?: @"it gave nothing").UTF8String);
        }
        return;
    }
    snprintf(record, sizeof(record), "broad.%s", full.UTF8String);
    broad_ran(record, got.bytes, got.length, kind, tol);
}

/* Commits and waits; nil if the command buffer completed, else what it ended with. */
static NSString *broad_commit(id<MTLCommandBuffer> cb)
{
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted)
        return nil;
    return [NSString stringWithFormat:@"the command buffer ended with status %lu: %@", (unsigned long)cb.status, cb.error.localizedDescription ?: @"no error given"];
}

/* --- test pictures ------------------------------------------------------------------------------------------------ */

/* which: 0 a picture with edges, ramps and colours; 1 another (diagonal stripes); 2 a mask (a soft disc, grey);
 * 3 a ramp from black to white. Always the same pixels. */
static void broad_pixels(int which, uint8_t *p, unsigned n)
{
    for (unsigned y = 0; y < n; y++) {
        for (unsigned x = 0; x < n; x++) {
            uint8_t *q = p + 4 * (y * n + x);
            const double dx = (x + 0.5) / n - 0.5, dy = (y + 0.5) / n - 0.5, r = sqrt(dx * dx + dy * dy);

            switch (which) {
            case 0:
                q[0] = (uint8_t)(x * 255 / (n - 1));
                q[1] = (uint8_t)(y * 255 / (n - 1));
                q[2] = (uint8_t)(((x / 8 + y / 8) & 1) ? 220 : 40);
                break;
            case 1:
                q[0] = (uint8_t)(((x + y) / 6 & 1) ? 240 : 30);
                q[1] = (uint8_t)(128 + 100 * sin(x * 0.3));
                q[2] = (uint8_t)(255 - y * 255 / (n - 1));
                break;
            case 2:
                q[0] = q[1] = q[2] = (uint8_t)(r < 0.2 ? 255 : r > 0.4 ? 0 : 255 * (0.4 - r) / 0.2);
                break;
            default:
                q[0] = q[1] = q[2] = (uint8_t)(x * 255 / (n - 1));
                break;
            }
            q[3] = 255;
        }
    }
}

static CGImageRef broad_cgimage(int which, unsigned n)
{
    uint8_t *pixels = malloc(n * n * 4);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef c;
    CGImageRef image;

    broad_pixels(which, pixels, n);
    c = CGBitmapContextCreate(pixels, n, n, 8, n * 4, cs, (CGBitmapInfo)kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    image = c ? CGBitmapContextCreateImage(c) : NULL;
    if (c)
        CGContextRelease(c);
    CGColorSpaceRelease(cs);
    free(pixels);
    return image;
}

static id<MTLTexture> broad_target(struct amt *t, MTLPixelFormat format, NSUInteger n)
{
    return amt_texture2d(t, format, n, n, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite);
}

/* --- Core Image --------------------------------------------------------------------------------------------------- */

static CIImage *ci_picture(int which)
{
    CGImageRef cg = broad_cgimage(which, BN);
    CIImage *image = cg ? [CIImage imageWithCGImage:cg options:@{ kCIImageColorSpace : [NSNull null] }] : nil;

    if (cg)
        CGImageRelease(cg);
    return image;
}

/*
 * A value for one input of a filter, from what the filter says of the input; nil to leave the input as setDefaults
 * left it. Core Image's defaults are made for a picture of some 300 pixels (a centre at 150, 150; a radius of
 * 150): places and distances are brought to the test picture's 64. What has no default and no ordinary value
 * (a number that is optional, an object of a class of its own) is left out.
 */
static id ci_value(NSString *filter, NSString *key, NSDictionary *attr, id have, CIImage *const pictures[4])
{
    NSString *cls = attr[kCIAttributeClass], *type = attr[kCIAttributeType];
    const double scale = BN / 300.0;

    if ([cls isEqualToString:@"CIImage"]) {
        if ([key isEqualToString:kCIInputImageKey])
            return pictures[0];
        if ([key isEqualToString:@"inputMeans"])
            return nil;                 /* (optional: the filter finds its own) */
        if ([key isEqualToString:@"inputPaletteImage"])
            return [pictures[1] imageByCroppingToRect:CGRectMake(0, 20, 8, 1)];    /* (a palette is a row of colours) */
        if ([key rangeOfString:@"Mask"].location != NSNotFound || [key rangeOfString:@"Matte"].location != NSNotFound ||
            [key rangeOfString:@"Disparity"].location != NSNotFound || [key rangeOfString:@"Depth"].location != NSNotFound)
            return pictures[2];
        if ([key rangeOfString:@"Gradient"].location != NSNotFound || [key rangeOfString:@"Shading"].location != NSNotFound ||
            [key rangeOfString:@"Displacement"].location != NSNotFound)
            return pictures[3];
        return pictures[1];
    }
    if ([cls isEqualToString:@"NSNumber"]) {
        /* a distance that is larger than the picture is brought down with it */
        if ([type isEqualToString:kCIAttributeTypeDistance] && [have isKindOfClass:[NSNumber class]] && [have doubleValue] > BN / 4)
            return @(round([have doubleValue] * scale));
        return nil;
    }
    if ([cls isEqualToString:@"CIVector"]) {
        CIVector *v = [have isKindOfClass:[CIVector class]] ? have : nil;

        if ([type isEqualToString:kCIAttributeTypeRectangle])
            return [CIVector vectorWithX:0 Y:0 Z:BN W:BN];
        if ([type isEqualToString:kCIAttributeTypePosition]) {
            /* (the four corners of the perspective filters: a quadrilateral inside the picture) */
            if ([key isEqualToString:@"inputTopLeft"])
                return [CIVector vectorWithX:8 Y:56];
            if ([key isEqualToString:@"inputTopRight"])
                return [CIVector vectorWithX:56 Y:60];
            if ([key isEqualToString:@"inputBottomRight"])
                return [CIVector vectorWithX:52 Y:8];
            if ([key isEqualToString:@"inputBottomLeft"])
                return [CIVector vectorWithX:12 Y:10];
            return v && v.count >= 2 ? [CIVector vectorWithX:round(v.X * scale) Y:round(v.Y * scale)] : [CIVector vectorWithX:BN / 2 Y:BN / 2];
        }
        if ([type isEqualToString:kCIAttributeTypePosition3])
            return v && v.count >= 3 ? [CIVector vectorWithX:round(v.X * scale) Y:round(v.Y * scale) Z:round(v.Z * scale)] :
                                       [CIVector vectorWithX:BN / 2 Y:BN / 2 Z:BN];
        return v ? nil : [CIVector vectorWithX:0.5 Y:0.5 Z:0.5 W:1];
    }
    if (have)
        return nil;
    if ([cls isEqualToString:@"CIColor"])
        return [CIColor colorWithRed:0.8 green:0.3 blue:0.2 alpha:1];
    if ([cls isEqualToString:@"NSString"])
        return @"ArcXe 15";
    if ([cls isEqualToString:@"NSAttributedString"])
        return [[NSAttributedString alloc] initWithString:@"ArcXe" attributes:@{ NSFontAttributeName : [NSFont fontWithName:@"Helvetica" size:18] ?: [NSFont systemFontOfSize:18] }];
    if ([cls isEqualToString:@"NSData"]) {
        /* a colour table (a cube of 2 x 2 x 2 colours that leaves every colour as it is), or a message for a code
         * (each kind of code takes its own kind of message) */
        if ([key rangeOfString:@"Cube"].location != NSNotFound) {
            float cube[8 * 4];

            for (int i = 0; i < 8; i++) {
                cube[4 * i] = (float)(i & 1), cube[4 * i + 1] = (float)(i >> 1 & 1), cube[4 * i + 2] = (float)(i >> 2 & 1), cube[4 * i + 3] = 1.0f;
            }
            return [NSData dataWithBytes:cube length:sizeof(cube)];
        }
        NSString *message = [filter isEqualToString:@"CIEAN13BarcodeGenerator"] ? @"5901234123457" :
                            [filter isEqualToString:@"CICodabarBarcodeGenerator"] ? @"A12345B" :
                            [filter isEqualToString:@"CIInterleaved2of5BarcodeGenerator"] ? @"12345678" : @"ArcXe on an Intel Arc A750";
        return [message dataUsingEncoding:NSISOLatin1StringEncoding];
    }
    if ([cls isEqualToString:@"NSArray"] && [key isEqualToString:@"inputMesh"])
        return @[ [CIVector vectorWithX:8 Y:8 Z:56 W:8], [CIVector vectorWithX:56 Y:8 Z:32 W:56], [CIVector vectorWithX:32 Y:56 Z:8 W:8] ];
    if ([cls isEqualToString:@"NSAffineTransform"]) {
        NSAffineTransform *tr = [NSAffineTransform transform];

        [tr translateXBy:BN / 2 yBy:BN / 2];
        [tr rotateByDegrees:20];
        [tr scaleBy:0.8];
        [tr translateXBy:-BN / 2 yBy:-BN / 2];
        return tr;
    }
    if ([cls isEqualToString:@"NSValue"] && [type isEqualToString:kCIAttributeTypeTransform]) {
        const CGAffineTransform tr = CGAffineTransformMakeRotation(0.3);

        return [NSValue valueWithBytes:&tr objCType:@encode(CGAffineTransform)];
    }
    if ([key rangeOfString:@"ColorSpace"].location != NSNotFound) {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);

        return CFBridgingRelease(cs);
    }
    return nil;
}

/* The filters that are not given ordinary inputs here, and why: they want what a picture, a number or a text is
 * not (a trained model, a camera's calibration, a depth map with its metadata), or they ask a neural network of the
 * system's for a picture, which is not a filter's arithmetic and need not be the same on two systems. */
static NSString *ci_left_out(NSString *name)
{
    static NSDictionary<NSString *, NSString *> *why;
    static dispatch_once_t once;

    dispatch_once(&once, ^{
        why = @{
            @"CICoreMLModelFilter" : @"it wants a trained model",
            @"CICameraCalibrationLensCorrection" : @"it wants a camera's calibration data",
            @"CIBarcodeGenerator" : @"it wants the description of a code that was read",
            @"CIPersonSegmentation" : @"it asks a neural network of the system's",
            @"CISaliencyMapFilter" : @"it asks a neural network of the system's",
            @"CIDepthBlurEffect" : @"it wants a depth map with its metadata and asks a neural network of the system's",
            @"CIPortraitEffectLight" : @"it wants a portrait's depth and face data",
            @"CIPortraitEffectContour" : @"it wants a portrait's depth and face data",
            @"CIPortraitEffectStudio" : @"it wants a portrait's depth and face data",
            @"CIPortraitEffectStage" : @"it wants a portrait's depth and face data",
            @"CIPortraitEffectStageMono" : @"it wants a portrait's depth and face data",
            @"CIPortraitEffectStageWhite" : @"it wants a portrait's depth and face data",
            @"CIPortraitEffectCommercial" : @"it wants a portrait's depth and face data",
            @"CIPortraitEffectBlack" : @"it wants a portrait's depth and face data",
        };
    });
    return why[name];
}

static id<MTLTexture> mps_source(struct amt *t, int which, MTLPixelFormat format, bool mipmapped);

static bool broad_ci(struct amt *t)
{
    const bool software = getenv("AMT_BROAD_SOFTWARE") != NULL;
    NSDictionary *options = @{ kCIContextWorkingColorSpace : [NSNull null], kCIContextOutputColorSpace : [NSNull null],
                               kCIContextCacheIntermediates : @NO };
    CIContext *ctx = software ? [CIContext contextWithOptions:@{ kCIContextWorkingColorSpace : [NSNull null], kCIContextOutputColorSpace : [NSNull null],
                                                                 kCIContextUseSoftwareRenderer : @YES, kCIContextCacheIntermediates : @NO }] :
                                [CIContext contextWithMTLDevice:t->dev options:options];
    CIImage *const pictures[4] = { ci_picture(0), ci_picture(1), ci_picture(2), ci_picture(3) };
    NSArray<NSString *> *names = [[CIFilter filterNamesInCategory:kCICategoryBuiltIn] sortedArrayUsingSelector:@selector(compare:)];
    const CGRect all = CGRectMake(0, 0, BN, BN);
    const unsigned ran0 = g_ran, not0 = g_not_run;
    unsigned failed = 0;

    NEED(ctx && pictures[0] && pictures[1] && pictures[2] && pictures[3], "ci: a Core Image context %s and the test pictures",
         software ? "of the software renderer" : "on the device");
    amt_note("ci: Core Image has %lu built-in filters here", (unsigned long)names.count);
    for (NSString *name in names) {
        @autoreleasepool {
            NSString *out_why = ci_left_out(name);
            char record[160];

            if (!broad_case_wanted("ci", name.UTF8String))
                continue;
            if (broad_skip(name)) {
                broad_not_run(name, @"left out by AMT_BROAD_SKIP");
                continue;
            }
            if (out_why) {
                broad_not_run(name, out_why);
                continue;
            }
            if (g_verbose) {
                printf("   ci: %s\n", name.UTF8String);
                fflush(stdout);
            }
            CIImage *image = nil;
            NSString *threw = nil;
            @try {
                CIFilter *f = [CIFilter filterWithName:name];

                [f setDefaults];
                for (NSString *key in f.inputKeys) {
                    NSDictionary *attr = f.attributes[key];
                    id have = nil;

                    @try {
                        have = [f valueForKey:key];
                    } @catch (NSException *e) {
                        have = nil;
                    }
                    id value = ci_value(name, key, attr, have, pictures);
                    if (value)
                        [f setValue:value forKey:key];
                }
                image = f.outputImage;
            } @catch (NSException *e) {
                threw = e.reason ?: e.name;
            }
            if (!image) {
                broad_not_run(name, threw ? [@"it raised: " stringByAppendingString:threw] : @"it gives no picture with these inputs");
                continue;
            }
            if (CGRectIsEmpty(image.extent)) {
                broad_not_run(name, @"its picture is of no size");
                continue;
            }
            image = [image imageByCroppingToRect:all];
            snprintf(record, sizeof(record), "broad.ci.%s", name.UTF8String);
            NSError *error = nil;
            NSData *got = nil;
            if (software) {
                NSMutableData *bitmap = [NSMutableData dataWithLength:BN * BN * 4];

                @try {
                    /* (the bitmap's first row is the picture's lowest; a texture's is its highest: turned here, so
                     * that the record is the one a device gives) */
                    [ctx render:image toBitmap:bitmap.mutableBytes rowBytes:BN * 4 bounds:all format:kCIFormatRGBA8 colorSpace:nil];
                    for (unsigned y = 0; y < BN / 2; y++) {
                        uint8_t row[BN * 4], *a = (uint8_t *)bitmap.mutableBytes + y * BN * 4, *b = (uint8_t *)bitmap.mutableBytes + (BN - 1 - y) * BN * 4;

                        memcpy(row, a, sizeof(row)), memcpy(a, b, sizeof(row)), memcpy(b, row, sizeof(row));
                    }
                    got = bitmap;
                } @catch (NSException *e) {
                    threw = e.reason ?: e.name;
                }
            } else {
                id<MTLTexture> target = broad_target(t, MTLPixelFormatRGBA8Unorm, BN);
                CIRenderDestination *dest = target ? [[CIRenderDestination alloc] initWithMTLTexture:target commandBuffer:nil] : nil;

                dest.colorSpace = nil;
                dest.alphaMode = CIRenderDestinationAlphaPremultiplied;
                @try {
                    /* (Core Image writes the pixels the picture covers and leaves the others as they are; what a new
                     * texture holds is nobody's promise, so the destination is cleared first, by Core Image) */
                    CIRenderTask *clear = dest ? [ctx startTaskToClear:dest error:&error] : nil;
                    CIRenderInfo *cleared = clear ? [clear waitUntilCompletedAndReturnError:&error] : nil;
                    CIRenderTask *task = cleared ? [ctx startTaskToRender:image fromRect:all toDestination:dest atPoint:CGPointZero error:&error] : nil;
                    CIRenderInfo *info = task ? [task waitUntilCompletedAndReturnError:&error] : nil;

                    if (info)
                        got = amt_read(t, target, 0, 0, 4, record);
                } @catch (NSException *e) {
                    threw = e.reason ?: e.name;
                }
            }
            if (!got) {
                /* a filter that gave a picture to render and whose rendering failed: on a device of Apple's that is
                 * no case; on the card it is a failure of this case */
                if (t->ref || software) {
                    broad_not_run(name, [NSString stringWithFormat:@"Core Image did not render it (%@)", threw ?: error.localizedDescription ?: @"no reason given"]);
                } else {
                    failed++;
                    amt_check(0, "ci.%s: Core Image renders it on the device (%s)", name.UTF8String,
                              (threw ?: error.localizedDescription ?: @"no reason given").UTF8String);
                }
                continue;
            }
            broad_ran(record, got.bytes, got.length, 'U', 2);
        }
    }
    /* a texture as a picture's source, and the older way of drawing into a texture: what SpriteKit's effect nodes
     * and other programs do with Core Image */
    if (!software) {
        broad_case(t, "ci", "texture.as_source", 'U', 2, ^NSData *(NSString **why) {
            id<MTLTexture> source = mps_source(t, 0, MTLPixelFormatRGBA8Unorm, false), target = broad_target(t, MTLPixelFormatRGBA8Unorm, BN);
            CIImage *image = source ? [CIImage imageWithMTLTexture:source options:@{ kCIImageColorSpace : [NSNull null] }] : nil;
            CIFilter *f = [CIFilter filterWithName:@"CIColorInvert"];
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];

            if (!image || CGRectIsEmpty(image.extent)) {
                *why = image ? @"the picture made of a texture is of no size" : @"Core Image makes no picture of a texture";
                return nil;
            }
            [f setValue:image forKey:kCIInputImageKey];
            [ctx render:f.outputImage toMTLTexture:target commandBuffer:cb bounds:all colorSpace:CGColorSpaceCreateDeviceRGB()];
            if ((*why = broad_commit(cb)))
                return nil;
            return amt_read(t, target, 0, 0, 4, "ci texture");
        });
        /* (a texture made without saying what it is for, which is how SpriteKit makes what an effect node draws into) */
        broad_case(t, "ci", "texture.of_unknown_usage", 'U', 2, ^NSData *(NSString **why) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:BN height:BN mipmapped:NO];
            id<MTLTexture> target = broad_target(t, MTLPixelFormatRGBA8Unorm, BN);
            uint8_t *rgba = malloc(BN * BN * 4);
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];

            d.usage = MTLTextureUsageUnknown;
            d.storageMode = MTLStorageModeManaged;
            id<MTLTexture> source = [t->dev newTextureWithDescriptor:d];
            broad_pixels(1, rgba, BN);
            [source replaceRegion:MTLRegionMake2D(0, 0, BN, BN) mipmapLevel:0 withBytes:rgba bytesPerRow:BN * 4];
            free(rgba);
            CIImage *image = source ? [CIImage imageWithMTLTexture:source options:nil] : nil;
            if (!image || CGRectIsEmpty(image.extent)) {
                *why = image ? @"the picture made of a texture is of no size" : @"Core Image makes no picture of a texture";
                return nil;
            }
            CIFilter *f = [CIFilter filterWithName:@"CIHueAdjust"];
            [f setValue:image forKey:kCIInputImageKey];
            [f setValue:@2.0 forKey:kCIInputAngleKey];
            [ctx render:f.outputImage toMTLTexture:target commandBuffer:cb bounds:all colorSpace:CGColorSpaceCreateDeviceRGB()];
            if ((*why = broad_commit(cb)))
                return nil;
            return amt_read(t, target, 0, 0, 4, "ci texture");
        });
        broad_case(t, "ci", "texture.blurred_into_another", 'U', 2, ^NSData *(NSString **why) {
            id<MTLTexture> source = mps_source(t, 1, MTLPixelFormatRGBA8Unorm, false), target = broad_target(t, MTLPixelFormatBGRA8Unorm, BN);
            CIImage *image = source ? [CIImage imageWithMTLTexture:source options:nil] : nil;
            CIFilter *f = [CIFilter filterWithName:@"CIGaussianBlur"];

            if (!image || CGRectIsEmpty(image.extent)) {
                *why = image ? @"the picture made of a texture is of no size" : @"Core Image makes no picture of a texture";
                return nil;
            }
            [f setValue:[image imageByClampingToExtent] forKey:kCIInputImageKey];
            [f setValue:@2.0 forKey:kCIInputRadiusKey];
            [ctx render:f.outputImage toMTLTexture:target commandBuffer:nil bounds:all colorSpace:CGColorSpaceCreateDeviceRGB()];
            /* (no command buffer was given: Core Image made and committed its own; one of ours behind it waits for it) */
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];
            if ((*why = broad_commit(cb)))
                return nil;
            return amt_read(t, target, 0, 0, 4, "ci texture");
        });
    }
    CHECK(g_amt_filter && strcmp(g_amt_filter, "ci") ? g_ran - ran0 > 0 : g_ran - ran0 > 150,
          "ci: %u of Core Image's %lu built-in filters gave a picture and were rendered %s (%u were not run, %u failed)",
          g_ran - ran0, (unsigned long)names.count, software ? "by its software renderer" : "on the device", g_not_run - not0, failed);
    return true;
}

/* --- Metal Performance Shaders: image kernels --------------------------------------------------------------------- */

static unsigned mps_bpp(MTLPixelFormat f)
{
    switch (f) {
    case MTLPixelFormatR8Unorm:         return 1;
    case MTLPixelFormatRGBA16Float:     return 8;
    case MTLPixelFormatRGBA32Float:     return 16;
    default:                            return 4;       /* RGBA8, BGRA8, R32Float */
    }
}

/* A texture MPS reads and writes, every level filled with zeroes (what a kernel does not write is then the same
 * on every device). */
static id<MTLTexture> mps_texture(struct amt *t, MTLPixelFormat format, unsigned w, unsigned h, bool mipmapped)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:mipmapped];
    id<MTLTexture> tex;
    void *zero = calloc((size_t)w * h, mps_bpp(format));

    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModeManaged;
    tex = [t->dev newTextureWithDescriptor:d];
    for (NSUInteger level = 0; tex && level < tex.mipmapLevelCount; level++)
        [tex replaceRegion:MTLRegionMake2D(0, 0, MAX(w >> level, 1u), MAX(h >> level, 1u)) mipmapLevel:level withBytes:zero
               bytesPerRow:MAX(w >> level, 1u) * mps_bpp(format)];
    free(zero);
    return tex;
}

/* One of the test pictures as a texture: RGBA8, or (R8) its first channel. */
static id<MTLTexture> mps_source(struct amt *t, int which, MTLPixelFormat format, bool mipmapped)
{
    id<MTLTexture> tex = mps_texture(t, format, BN, BN, mipmapped);
    uint8_t *rgba = malloc(BN * BN * 4), *one = malloc(BN * BN);

    broad_pixels(which, rgba, BN);
    for (unsigned i = 0; i < BN * BN; i++)
        one[i] = rgba[4 * i];
    if (format == MTLPixelFormatR8Unorm)
        [tex replaceRegion:MTLRegionMake2D(0, 0, BN, BN) mipmapLevel:0 withBytes:one bytesPerRow:BN];
    else
        [tex replaceRegion:MTLRegionMake2D(0, 0, BN, BN) mipmapLevel:0 withBytes:rgba bytesPerRow:BN * 4];
    free(rgba);
    free(one);
    return tex;
}

static NSData *mps_unary(struct amt *t, MPSUnaryImageKernel *k, id<MTLTexture> src, MTLPixelFormat format, unsigned w, unsigned h, NSString **why)
{
    id<MTLTexture> dst = mps_texture(t, format, w, h, false);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];

    if (!k || !src || !dst) {
        *why = @"no kernel or no texture";
        return nil;
    }
    [k encodeToCommandBuffer:cb sourceTexture:src destinationTexture:dst];
    if ((*why = broad_commit(cb)))
        return nil;
    return amt_read(t, dst, 0, 0, mps_bpp(format), "mps");
}

static NSData *mps_binary(struct amt *t, MPSBinaryImageKernel *k, id<MTLTexture> a, id<MTLTexture> b, NSString **why)
{
    id<MTLTexture> dst = mps_texture(t, MTLPixelFormatRGBA8Unorm, BN, BN, false);
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];

    if (!k || !a || !b || !dst) {
        *why = @"no kernel or no texture";
        return nil;
    }
    [k encodeToCommandBuffer:cb primaryTexture:a secondaryTexture:b destinationTexture:dst];
    if ((*why = broad_commit(cb)))
        return nil;
    return amt_read(t, dst, 0, 0, 4, "mps");
}

#define MPS_IMAGE(name_, kernel_, source_, format_, w_, h_, kind_, tol_) \
    broad_case(t, "mps", "image." name_, kind_, tol_, ^NSData *(NSString **why) { \
        MPSUnaryImageKernel *k_ = (kernel_); \
        return mps_unary(t, k_, source_, format_, w_, h_, why); \
    })

static void broad_mps_image(struct amt *t)
{
    id<MTLDevice> dev = t->dev;
    id<MTLTexture> src = mps_source(t, 0, MTLPixelFormatRGBA8Unorm, false), other = mps_source(t, 1, MTLPixelFormatRGBA8Unorm, false);
    id<MTLTexture> mask = mps_source(t, 2, MTLPixelFormatR8Unorm, false);
    static const float emboss[9] = { -2, -1, 0, -1, 1, 1, 0, 1, 2 };
    static float wide[25], probe[9] = { 0, 0.1f, 0, 0.1f, 0, 0.1f, 0, 0.1f, 0 };
    const MTLPixelFormat RGBA8 = MTLPixelFormatRGBA8Unorm, F4 = MTLPixelFormatRGBA32Float;

    for (int i = 0; i < 25; i++)
        wide[i] = (i == 12 ? 2.0f : -1.0f / 24);        /* (sharpen: the weights sum to 1) */

    /* filters */
    MPS_IMAGE("gaussian_blur_1", [[MPSImageGaussianBlur alloc] initWithDevice:dev sigma:1.0f], src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("gaussian_blur_3", ({ MPSImageGaussianBlur *k = [[MPSImageGaussianBlur alloc] initWithDevice:dev sigma:3.0f];
                                    k.edgeMode = MPSImageEdgeModeClamp; k; }), src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("box_5x3", [[MPSImageBox alloc] initWithDevice:dev kernelWidth:5 kernelHeight:3], src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("tent_5x5", ({ MPSImageTent *k = [[MPSImageTent alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5];
                             k.edgeMode = MPSImageEdgeModeClamp; k; }), src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("median_3", [[MPSImageMedian alloc] initWithDevice:dev kernelDiameter:3], src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("median_5", ({ MPSImageMedian *k = [[MPSImageMedian alloc] initWithDevice:dev kernelDiameter:5];
                             k.edgeMode = MPSImageEdgeModeClamp; k; }), other, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("sobel", [[MPSImageSobel alloc] initWithDevice:dev], src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("laplacian", ({ MPSImageLaplacian *k = [[MPSImageLaplacian alloc] initWithDevice:dev];
                              k.bias = 0.5f; k.edgeMode = MPSImageEdgeModeClamp; k; }), src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("convolution_3x3", ({ MPSImageConvolution *k = [[MPSImageConvolution alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 weights:emboss];
                                    k.bias = 0.25f; k.edgeMode = MPSImageEdgeModeClamp; k; }), src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("convolution_5x5", [[MPSImageConvolution alloc] initWithDevice:dev kernelWidth:5 kernelHeight:5 weights:wide], other, RGBA8, BN, BN, 'U', 2);
    /* morphology */
    MPS_IMAGE("area_max_3x3", [[MPSImageAreaMax alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3], src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("area_min_5x3", [[MPSImageAreaMin alloc] initWithDevice:dev kernelWidth:5 kernelHeight:3], other, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("dilate_3x3", [[MPSImageDilate alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 values:probe], src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("erode_3x3", [[MPSImageErode alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 values:probe], src, RGBA8, BN, BN, 'U', 2);
    /* thresholds */
    MPS_IMAGE("threshold_binary", [[MPSImageThresholdBinary alloc] initWithDevice:dev thresholdValue:0.5f maximumValue:1.0f linearGrayColorTransform:NULL],
              src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("threshold_binary_inverse",
              [[MPSImageThresholdBinaryInverse alloc] initWithDevice:dev thresholdValue:0.4f maximumValue:0.8f linearGrayColorTransform:NULL], src, RGBA8,
              BN, BN, 'U', 2);
    MPS_IMAGE("threshold_truncate", [[MPSImageThresholdTruncate alloc] initWithDevice:dev thresholdValue:0.5f linearGrayColorTransform:NULL], src, RGBA8,
              BN, BN, 'U', 2);
    MPS_IMAGE("threshold_to_zero", [[MPSImageThresholdToZero alloc] initWithDevice:dev thresholdValue:0.5f linearGrayColorTransform:NULL], src, RGBA8, BN,
              BN, 'U', 2);
    MPS_IMAGE("threshold_to_zero_inverse", [[MPSImageThresholdToZeroInverse alloc] initWithDevice:dev thresholdValue:0.5f linearGrayColorTransform:NULL],
              src, RGBA8, BN, BN, 'U', 2);
    /* sums */
    /* (sums of up to 4096 values, up to 4096: a 32-bit float there has steps of 1/2048, and two orders of adding
     * differ by some tens of them) */
    MPS_IMAGE("integral", [[MPSImageIntegral alloc] initWithDevice:dev], src, F4, BN, BN, 'F', 0.05);
    MPS_IMAGE("integral_of_squares", [[MPSImageIntegralOfSquares alloc] initWithDevice:dev], src, F4, BN, BN, 'F', 0.05);
    /* sizes and layouts */
    MPS_IMAGE("lanczos_half", [[MPSImageLanczosScale alloc] initWithDevice:dev], src, RGBA8, BN / 2, BN / 2, 'U', 2);
    MPS_IMAGE("lanczos_larger", [[MPSImageLanczosScale alloc] initWithDevice:dev], src, RGBA8, BN * 3 / 2, BN * 3 / 2, 'U', 2);
    MPS_IMAGE("bilinear_half", [[MPSImageBilinearScale alloc] initWithDevice:dev], src, RGBA8, BN / 2, BN / 2, 'U', 2);
    MPS_IMAGE("bilinear_larger", [[MPSImageBilinearScale alloc] initWithDevice:dev], other, RGBA8, BN * 3 / 2, BN, 'U', 2);
    MPS_IMAGE("transpose", [[MPSImageTranspose alloc] initWithDevice:dev], src, RGBA8, BN, BN, 'U', 0);
    MPS_IMAGE("conversion_bgra", [[MPSImageConversion alloc] initWithDevice:dev srcAlpha:MPSAlphaTypeAlphaIsOne destAlpha:MPSAlphaTypeAlphaIsOne
                                                           backgroundColor:NULL conversionInfo:nil], src, MTLPixelFormatBGRA8Unorm, BN, BN, 'U', 1);
    MPS_IMAGE("conversion_half", [[MPSImageConversion alloc] initWithDevice:dev srcAlpha:MPSAlphaTypeAlphaIsOne destAlpha:MPSAlphaTypeAlphaIsOne
                                                           backgroundColor:NULL conversionInfo:nil], src, MTLPixelFormatRGBA16Float, BN, BN, 'B', 0);
    MPS_IMAGE("canny", [[MPSImageCanny alloc] initWithDevice:dev], src, RGBA8, BN, BN, 'U', 2);
    MPS_IMAGE("distance_transform", [[MPSImageEuclideanDistanceTransform alloc] initWithDevice:dev], mask, MTLPixelFormatR32Float, BN, BN, 'F', 0.01);
    /* statistics: a texture of one or two pixels */
    MPS_IMAGE("statistics_min_max", [[MPSImageStatisticsMinAndMax alloc] initWithDevice:dev], src, F4, 2, 1, 'F', 0.002);
    MPS_IMAGE("statistics_mean", [[MPSImageStatisticsMean alloc] initWithDevice:dev], src, F4, 1, 1, 'F', 0.002);
    MPS_IMAGE("statistics_mean_variance", [[MPSImageStatisticsMeanAndVariance alloc] initWithDevice:dev], src, F4, 2, 1, 'F', 0.002);
    /* a row or a column for each row or column */
    MPS_IMAGE("reduce_row_max", [[MPSImageReduceRowMax alloc] initWithDevice:dev], src, RGBA8, 1, BN, 'U', 1);
    MPS_IMAGE("reduce_row_min", [[MPSImageReduceRowMin alloc] initWithDevice:dev], src, RGBA8, 1, BN, 'U', 1);
    MPS_IMAGE("reduce_row_mean", [[MPSImageReduceRowMean alloc] initWithDevice:dev], src, RGBA8, 1, BN, 'U', 1);
    MPS_IMAGE("reduce_row_sum", [[MPSImageReduceRowSum alloc] initWithDevice:dev], src, F4, 1, BN, 'F', 0.002);
    MPS_IMAGE("reduce_column_max", [[MPSImageReduceColumnMax alloc] initWithDevice:dev], src, RGBA8, BN, 1, 'U', 1);
    MPS_IMAGE("reduce_column_min", [[MPSImageReduceColumnMin alloc] initWithDevice:dev], src, RGBA8, BN, 1, 'U', 1);
    MPS_IMAGE("reduce_column_mean", [[MPSImageReduceColumnMean alloc] initWithDevice:dev], src, RGBA8, BN, 1, 'U', 1);
    MPS_IMAGE("reduce_column_sum", [[MPSImageReduceColumnSum alloc] initWithDevice:dev], src, F4, BN, 1, 'F', 0.002);

    /* two pictures to one */
    broad_case(t, "mps", "image.add", 'U', 2, ^NSData *(NSString **why) {
        MPSImageAdd *k = [[MPSImageAdd alloc] initWithDevice:dev];

        k.primaryScale = 0.5f, k.secondaryScale = 0.5f;
        return mps_binary(t, k, src, other, why);
    });
    broad_case(t, "mps", "image.subtract", 'U', 2, ^NSData *(NSString **why) {
        MPSImageSubtract *k = [[MPSImageSubtract alloc] initWithDevice:dev];

        k.bias = 0.5f, k.primaryScale = 0.5f, k.secondaryScale = 0.5f;
        return mps_binary(t, k, src, other, why);
    });
    broad_case(t, "mps", "image.multiply", 'U', 2, ^NSData *(NSString **why) {
        return mps_binary(t, [[MPSImageMultiply alloc] initWithDevice:dev], src, other, why);
    });
    broad_case(t, "mps", "image.divide", 'U', 2, ^NSData *(NSString **why) {
        MPSImageDivide *k = [[MPSImageDivide alloc] initWithDevice:dev];

        k.primaryScale = 0.25f, k.bias = 0.1f;
        return mps_binary(t, k, src, other, why);
    });

    /* pyramids: the smaller levels of a texture, made from its largest */
    broad_case(t, "mps", "image.gaussian_pyramid", 'U', 2, ^NSData *(NSString **why) {
        id<MTLTexture> tex = mps_source(t, 0, RGBA8, true);
        MPSImageGaussianPyramid *k = [[MPSImageGaussianPyramid alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        NSMutableData *all = [NSMutableData data];

        if (![k encodeToCommandBuffer:cb inPlaceTexture:&tex fallbackCopyAllocator:nil]) {
            *why = @"the kernel does not work in place";
            return nil;
        }
        if ((*why = broad_commit(cb)))
            return nil;
        for (NSUInteger level = 1; level < 5; level++) {
            NSData *one = amt_read(t, tex, level, 0, 4, "mps pyramid");

            if (!one)
                return nil;
            [all appendData:one];
        }
        return all;
    });
    broad_case(t, "mps", "image.laplacian_pyramid", 'U', 2, ^NSData *(NSString **why) {
        id<MTLTexture> tex = mps_source(t, 0, RGBA8, true), dst = mps_texture(t, RGBA8, BN, BN, true);
        MPSImageGaussianPyramid *g = [[MPSImageGaussianPyramid alloc] initWithDevice:dev];
        MPSImageLaplacianPyramid *k = [[MPSImageLaplacianPyramid alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        NSMutableData *all = [NSMutableData data];

        k.laplacianBias = 0.5f, k.laplacianScale = 0.5f;
        if (![g encodeToCommandBuffer:cb inPlaceTexture:&tex fallbackCopyAllocator:nil]) {
            *why = @"the Gaussian pyramid does not work in place";
            return nil;
        }
        [k encodeToCommandBuffer:cb sourceTexture:tex destinationTexture:dst];
        if ((*why = broad_commit(cb)))
            return nil;
        for (NSUInteger level = 0; level < 3; level++) {
            NSData *one = amt_read(t, dst, level, 0, 4, "mps pyramid");

            if (!one)
                return nil;
            [all appendData:one];
        }
        return all;
    });

    /* histograms: counted into a buffer; a picture made even with one, and one given another's */
    MPSImageHistogramInfo info = { .numberOfHistogramEntries = 256, .histogramForAlpha = NO, .minPixelValue = { 0, 0, 0, 0 },
                                   .maxPixelValue = { 1, 1, 1, 1 } };
    const MPSImageHistogramInfo *pinfo = &info;
    broad_case(t, "mps", "image.histogram", 'B', 0, ^NSData *(NSString **why) {
        MPSImageHistogram *k = [[MPSImageHistogram alloc] initWithDevice:dev histogramInfo:pinfo];
        const size_t size = [k histogramSizeForSourceFormat:src.pixelFormat];
        id<MTLBuffer> buf = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        memset(buf.contents, 0, size);
        [k encodeToCommandBuffer:cb sourceTexture:src histogram:buf histogramOffset:0];
        if ((*why = broad_commit(cb)))
            return nil;
        return [NSData dataWithBytes:buf.contents length:size];
    });
    broad_case(t, "mps", "image.normalized_histogram", 'B', 0, ^NSData *(NSString **why) {
        MPSImageNormalizedHistogram *k = [[MPSImageNormalizedHistogram alloc] initWithDevice:dev histogramInfo:pinfo];
        MPSImageStatisticsMinAndMax *mm = [[MPSImageStatisticsMinAndMax alloc] initWithDevice:dev];
        const size_t size = [k histogramSizeForSourceFormat:src.pixelFormat];
        id<MTLBuffer> buf = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
        id<MTLTexture> minmax = mps_texture(t, MTLPixelFormatRGBA32Float, 2, 1, false);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        memset(buf.contents, 0, size);
        [mm encodeToCommandBuffer:cb sourceTexture:src destinationTexture:minmax];
        [k encodeToCommandBuffer:cb sourceTexture:src minmaxTexture:minmax histogram:buf histogramOffset:0];
        if ((*why = broad_commit(cb)))
            return nil;
        return [NSData dataWithBytes:buf.contents length:size & ~(size_t)3];
    });
    broad_case(t, "mps", "image.histogram_equalization", 'U', 2, ^NSData *(NSString **why) {
        MPSImageHistogram *h = [[MPSImageHistogram alloc] initWithDevice:dev histogramInfo:pinfo];
        MPSImageHistogramEqualization *k = [[MPSImageHistogramEqualization alloc] initWithDevice:dev histogramInfo:pinfo];
        const size_t size = [h histogramSizeForSourceFormat:src.pixelFormat];
        id<MTLBuffer> buf = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
        id<MTLTexture> dst = mps_texture(t, RGBA8, BN, BN, false);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [h encodeToCommandBuffer:cb sourceTexture:src histogram:buf histogramOffset:0];
        [k encodeTransformToCommandBuffer:cb sourceTexture:src histogram:buf histogramOffset:0];
        [k encodeToCommandBuffer:cb sourceTexture:src destinationTexture:dst];
        if ((*why = broad_commit(cb)))
            return nil;
        return amt_read(t, dst, 0, 0, 4, "mps");
    });
    broad_case(t, "mps", "image.histogram_specification", 'U', 2, ^NSData *(NSString **why) {
        MPSImageHistogram *h = [[MPSImageHistogram alloc] initWithDevice:dev histogramInfo:pinfo];
        MPSImageHistogramSpecification *k = [[MPSImageHistogramSpecification alloc] initWithDevice:dev histogramInfo:pinfo];
        const size_t size = [h histogramSizeForSourceFormat:src.pixelFormat];
        id<MTLBuffer> mine = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
        id<MTLBuffer> wanted = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
        id<MTLTexture> dst = mps_texture(t, RGBA8, BN, BN, false);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [h encodeToCommandBuffer:cb sourceTexture:src histogram:mine histogramOffset:0];
        [h encodeToCommandBuffer:cb sourceTexture:other histogram:wanted histogramOffset:0];
        [k encodeTransformToCommandBuffer:cb sourceTexture:src sourceHistogram:mine sourceHistogramOffset:0 desiredHistogram:wanted
                   desiredHistogramOffset:0];
        [k encodeToCommandBuffer:cb sourceTexture:src destinationTexture:dst];
        if ((*why = broad_commit(cb)))
            return nil;
        return amt_read(t, dst, 0, 0, 4, "mps");
    });

    /* a mask made to follow a picture's edges: coefficients first, then the mask from them */
    broad_case(t, "mps", "image.guided_filter", 'U', 3, ^NSData *(NSString **why) {
        MPSImageGuidedFilter *k = [[MPSImageGuidedFilter alloc] initWithDevice:dev kernelDiameter:5];
        id<MTLTexture> coefficients = mps_texture(t, MTLPixelFormatRGBA32Float, BN, BN, false), dst = mps_texture(t, RGBA8, BN, BN, false);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        k.epsilon = 0.01f;
        [k encodeRegressionToCommandBuffer:cb sourceTexture:mask guidanceTexture:src weightsTexture:nil destinationCoefficientsTexture:coefficients];
        [k encodeReconstructionToCommandBuffer:cb guidanceTexture:src coefficientsTexture:coefficients destinationTexture:dst];
        if ((*why = broad_commit(cb)))
            return nil;
        return amt_read(t, dst, 0, 0, 4, "mps");
    });

    /* the brightest points of a picture, into a buffer (in whatever order: sorted here) */
    broad_case(t, "mps", "image.find_keypoints", 'B', 0, ^NSData *(NSString **why) {
        enum { MAXK = 32 };
        static const uint8_t at[][2] = { { 5, 9 }, { 17, 3 }, { 30, 30 }, { 44, 12 }, { 60, 60 }, { 2, 50 }, { 33, 47 } };
        MPSImageKeypointRangeInfo range = { .maximumKeypoints = MAXK, .minimumThresholdValue = 0.75f };
        MPSImageFindKeypoints *k = [[MPSImageFindKeypoints alloc] initWithDevice:dev info:&range];
        id<MTLTexture> points = mps_texture(t, MTLPixelFormatR8Unorm, BN, BN, false);
        id<MTLBuffer> count = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> data = [dev newBufferWithLength:MAXK * sizeof(MPSImageKeypointData) options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        MTLRegion region = MTLRegionMake2D(0, 0, BN, BN);
        uint8_t *pixels = calloc(BN, BN);
        unsigned n;

        for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++)
            pixels[at[i][1] * BN + at[i][0]] = (uint8_t)(200 + 5 * i);
        [points replaceRegion:region mipmapLevel:0 withBytes:pixels bytesPerRow:BN];
        free(pixels);
        memset(count.contents, 0, 64);
        memset(data.contents, 0, data.length);
        [k encodeToCommandBuffer:cb sourceTexture:points regions:&region numberOfRegions:1 keypointCountBuffer:count keypointCountBufferOffset:0
              keypointDataBuffer:data keypointDataBufferOffset:0];
        if ((*why = broad_commit(cb)))
            return nil;
        n = MIN(*(const uint32_t *)count.contents, (uint32_t)MAXK);
        MPSImageKeypointData *found = data.contents;
        qsort_b(found, n, sizeof(*found), ^int(const void *a, const void *b) {
            const MPSImageKeypointData *p = a, *q = b;
            const int pa = p->keypointCoordinate.y * 65536 + p->keypointCoordinate.x, qa = q->keypointCoordinate.y * 65536 + q->keypointCoordinate.x;

            return pa < qa ? -1 : pa > qa;
        });
        NSMutableData *out = [NSMutableData dataWithBytes:&n length:sizeof(n)];
        for (unsigned i = 0; i < n; i++) {
            const uint16_t xy[2] = { found[i].keypointCoordinate.x, found[i].keypointCoordinate.y };
            const uint8_t v = (uint8_t)lroundf(found[i].keypointColorValue * 255);

            [out appendBytes:xy length:sizeof(xy)];
            [out appendBytes:&v length:1];
        }
        return out;
    });
}

/* --- Metal Performance Shaders: matrix kernels -------------------------------------------------------------------- */

/* The i-th test value of a series: a multiple of 1/32 from -2 to 2 (exact as a 16-bit float too), always the same. */
static float broad_value(unsigned seed, unsigned i)
{
    uint32_t x = (seed + 1) * 2654435761u + i * 40503u;

    x ^= x >> 15, x *= 2246822519u, x ^= x >> 13;
    return (float)((int)(x % 129) - 64) / 32.0f;
}

/* A matrix of 32-bit floats in a buffer the CPU reads; what value each element has is given by `fill`. */
static MPSMatrix *mx_new(struct amt *t, unsigned rows, unsigned cols, MPSDataType type, float (^fill)(unsigned r, unsigned c))
{
    const size_t row_bytes = [MPSMatrixDescriptor rowBytesForColumns:cols dataType:type];
    MPSMatrixDescriptor *d = [MPSMatrixDescriptor matrixDescriptorWithRows:rows columns:cols rowBytes:row_bytes dataType:type];
    id<MTLBuffer> buf = [t->dev newBufferWithLength:row_bytes * rows options:MTLResourceStorageModeShared];

    memset(buf.contents, 0, buf.length);
    for (unsigned r = 0; fill && r < rows; r++)
        for (unsigned c = 0; c < cols; c++)
            ((float *)((char *)buf.contents + r * row_bytes))[c] = fill(r, c);
    return [[MPSMatrix alloc] initWithBuffer:buf descriptor:d];
}

static MPSMatrix *mx(struct amt *t, unsigned rows, unsigned cols, unsigned seed)
{
    return mx_new(t, rows, cols, MPSDataTypeFloat32, ^float(unsigned r, unsigned c) {
        return broad_value(seed, r * cols + c);
    });
}

static MPSVector *vec(struct amt *t, unsigned n, float (^fill)(unsigned i))
{
    MPSVectorDescriptor *d = [MPSVectorDescriptor vectorDescriptorWithLength:n dataType:MPSDataTypeFloat32];
    id<MTLBuffer> buf = [t->dev newBufferWithLength:MAX(n * 4, 16u) options:MTLResourceStorageModeShared];

    memset(buf.contents, 0, buf.length);
    for (unsigned i = 0; fill && i < n; i++)
        ((float *)buf.contents)[i] = fill(i);
    return [[MPSVector alloc] initWithBuffer:buf descriptor:d];
}

/* The elements of a matrix, row after row, without what pads its rows. */
static NSData *mx_data(MPSMatrix *m)
{
    NSMutableData *out = [NSMutableData data];

    for (NSUInteger r = 0; r < m.rows; r++)
        [out appendBytes:(const char *)m.data.contents + r * m.rowBytes length:m.columns * 4];
    return out;
}

static void broad_mps_matrix(struct amt *t)
{
    id<MTLDevice> dev = t->dev;
    enum { N = 8 };
    /* a matrix that every decomposition takes: its diagonal outweighs the rest, and it is its own transpose */
    float (^solid)(unsigned, unsigned) = ^float(unsigned r, unsigned c) {
        return r == c ? 6.0f + (float)r / 4 : broad_value(77, MIN(r, c) * 16 + MAX(r, c)) / 4;
    };

    broad_case(t, "mps", "matrix.multiplication", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx(t, 12, 9, 1), *b = mx(t, 9, 7, 2), *c = mx_new(t, 12, 7, MPSDataTypeFloat32, nil);
        MPSMatrixMultiplication *k = [[MPSMatrixMultiplication alloc] initWithDevice:dev transposeLeft:NO transposeRight:NO resultRows:12 resultColumns:7
                                                                     interiorColumns:9 alpha:1.0 beta:0.0];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb leftMatrix:a rightMatrix:b resultMatrix:c];
        return (*why = broad_commit(cb)) ? nil : mx_data(c);
    });
    broad_case(t, "mps", "matrix.multiplication_transposed", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx(t, 9, 12, 3), *b = mx(t, 7, 9, 4), *c = mx(t, 12, 7, 5);
        MPSMatrixMultiplication *k = [[MPSMatrixMultiplication alloc] initWithDevice:dev transposeLeft:YES transposeRight:YES resultRows:12
                                                                       resultColumns:7 interiorColumns:9 alpha:0.5 beta:2.0];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb leftMatrix:a rightMatrix:b resultMatrix:c];
        return (*why = broad_commit(cb)) ? nil : mx_data(c);
    });
    broad_case(t, "mps", "matrix.vector_multiplication", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx(t, 10, 6, 6);
        MPSVector *x = vec(t, 6, ^float(unsigned i) { return broad_value(7, i); }), *y = vec(t, 10, nil);
        MPSMatrixVectorMultiplication *k = [[MPSMatrixVectorMultiplication alloc] initWithDevice:dev transpose:NO rows:10 columns:6 alpha:1.0 beta:0.0];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb inputMatrix:a inputVector:x resultVector:y];
        return (*why = broad_commit(cb)) ? nil : [NSData dataWithBytes:y.data.contents length:10 * 4];
    });
    broad_case(t, "mps", "matrix.sum", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx(t, 6, 5, 8), *b = mx(t, 6, 5, 9), *c = mx(t, 6, 5, 10), *r = mx_new(t, 6, 5, MPSDataTypeFloat32, nil);
        MPSMatrixSum *k = [[MPSMatrixSum alloc] initWithDevice:dev count:3 rows:6 columns:5 transpose:NO];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb sourceMatrices:@[ a, b, c ] resultMatrix:r scaleVector:nil offsetVector:nil biasVector:nil startIndex:0];
        return (*why = broad_commit(cb)) ? nil : mx_data(r);
    });
    broad_case(t, "mps", "matrix.softmax", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx(t, 5, 10, 11), *r = mx_new(t, 5, 10, MPSDataTypeFloat32, nil);
        MPSMatrixSoftMax *k = [[MPSMatrixSoftMax alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb inputMatrix:a resultMatrix:r];
        return (*why = broad_commit(cb)) ? nil : mx_data(r);
    });
    broad_case(t, "mps", "matrix.log_softmax", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx(t, 5, 10, 12), *r = mx_new(t, 5, 10, MPSDataTypeFloat32, nil);
        MPSMatrixLogSoftMax *k = [[MPSMatrixLogSoftMax alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb inputMatrix:a resultMatrix:r];
        return (*why = broad_commit(cb)) ? nil : mx_data(r);
    });
    static const struct { const char *name; MPSCNNNeuronType type; float a, b, c; } neurons[] = {
        { "matrix.neuron_relu", MPSCNNNeuronTypeReLU, 0.1f, 0, 0 },          { "matrix.neuron_sigmoid", MPSCNNNeuronTypeSigmoid, 0, 0, 0 },
        { "matrix.neuron_tanh", MPSCNNNeuronTypeTanH, 1.0f, 0.5f, 0 },       { "matrix.neuron_linear", MPSCNNNeuronTypeLinear, 2.0f, 0.25f, 0 },
        { "matrix.neuron_absolute", MPSCNNNeuronTypeAbsolute, 0, 0, 0 },     { "matrix.neuron_softplus", MPSCNNNeuronTypeSoftPlus, 1.0f, 1.0f, 0 },
        { "matrix.neuron_elu", MPSCNNNeuronTypeELU, 0.5f, 0, 0 },            { "matrix.neuron_hard_sigmoid", MPSCNNNeuronTypeHardSigmoid, 0.2f, 0.5f, 0 },
    };
    for (unsigned i = 0; i < sizeof(neurons) / sizeof(neurons[0]); i++) {
        broad_case(t, "mps", neurons[i].name, 'F', 0.001, ^NSData *(NSString **why) {
            MPSMatrix *a = mx(t, 6, 9, 13 + i), *r = mx_new(t, 6, 9, MPSDataTypeFloat32, nil);
            MPSVector *bias = vec(t, 9, ^float(unsigned j) { return broad_value(40, j) / 8; });
            MPSMatrixNeuron *k = [[MPSMatrixNeuron alloc] initWithDevice:dev];
            id<MTLCommandBuffer> cb = [t->queue commandBuffer];

            [k setNeuronType:neurons[i].type parameterA:neurons[i].a parameterB:neurons[i].b parameterC:neurons[i].c];
            [k encodeToCommandBuffer:cb inputMatrix:a biasVector:bias resultMatrix:r];
            return (*why = broad_commit(cb)) ? nil : mx_data(r);
        });
    }
    broad_case(t, "mps", "matrix.fully_connected", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *in = mx(t, 4, 12, 21), *weights = mx(t, 12, 7, 22), *r = mx_new(t, 4, 7, MPSDataTypeFloat32, nil);
        MPSVector *bias = vec(t, 7, ^float(unsigned j) { return broad_value(41, j) / 4; });
        MPSMatrixFullyConnected *k = [[MPSMatrixFullyConnected alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k setNeuronType:MPSCNNNeuronTypeReLU parameterA:0 parameterB:0 parameterC:0];
        [k encodeToCommandBuffer:cb inputMatrix:in weightMatrix:weights biasVector:bias resultMatrix:r];
        return (*why = broad_commit(cb)) ? nil : mx_data(r);
    });
    broad_case(t, "mps", "matrix.batch_normalization", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *in = mx(t, 5, 8, 23), *r = mx_new(t, 5, 8, MPSDataTypeFloat32, nil);
        MPSVector *mean = vec(t, 8, ^float(unsigned j) { return broad_value(42, j) / 4; });
        MPSVector *variance = vec(t, 8, ^float(unsigned j) { return 0.5f + (float)j / 8; });
        MPSVector *gamma = vec(t, 8, ^float(unsigned j) { return 1.0f + broad_value(43, j) / 8; });
        MPSVector *beta = vec(t, 8, ^float(unsigned j) { return broad_value(44, j) / 8; });
        MPSMatrixBatchNormalization *k = [[MPSMatrixBatchNormalization alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        k.epsilon = 0.001f;
        [k encodeToCommandBuffer:cb inputMatrix:in meanVector:mean varianceVector:variance gammaVector:gamma betaVector:beta resultMatrix:r];
        return (*why = broad_commit(cb)) ? nil : mx_data(r);
    });
    broad_case(t, "mps", "matrix.copy", 'B', 0, ^NSData *(NSString **why) {
        MPSMatrix *a = mx(t, 8, 8, 24), *r = mx_new(t, 8, 8, MPSDataTypeFloat32, nil);
        MPSMatrixCopy *k = [[MPSMatrixCopy alloc] initWithDevice:dev copyRows:5 copyColumns:4 sourcesAreTransposed:NO destinationsAreTransposed:NO];
        const MPSMatrixCopyOffsets offsets = { .sourceRowOffset = 1, .sourceColumnOffset = 2, .destinationRowOffset = 3, .destinationColumnOffset = 1 };
        MPSMatrixCopyDescriptor *d = [MPSMatrixCopyDescriptor descriptorWithSourceMatrix:a destinationMatrix:r offsets:offsets];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb copyDescriptor:d];
        return (*why = broad_commit(cb)) ? nil : mx_data(r);
    });
    broad_case(t, "mps", "matrix.find_top_k", 'F', 0.0001, ^NSData *(NSString **why) {
        /* (values that are all different, so that which are the largest is not a matter of order) */
        MPSMatrix *a = mx_new(t, 4, 16, MPSDataTypeFloat32, ^float(unsigned r, unsigned c) { return (float)((c * 7 + r * 5) % 16) + (float)r / 4; });
        MPSMatrix *index = mx_new(t, 4, 3, MPSDataTypeUInt32, nil), *value = mx_new(t, 4, 3, MPSDataTypeFloat32, nil);
        MPSMatrixFindTopK *k = [[MPSMatrixFindTopK alloc] initWithDevice:dev numberOfTopKValues:3];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        NSMutableData *out = [NSMutableData data];

        [k encodeToCommandBuffer:cb inputMatrix:a resultIndexMatrix:index resultValueMatrix:value];
        if ((*why = broad_commit(cb)))
            return nil;
        /* (the indices as floats, to record one kind of value) */
        for (unsigned r = 0; r < 4; r++) {
            for (unsigned c = 0; c < 3; c++) {
                const float i = (float)((const uint32_t *)((const char *)index.data.contents + r * index.rowBytes))[c];

                [out appendBytes:&i length:4];
            }
        }
        [out appendData:mx_data(value)];
        return out;
    });
    broad_case(t, "mps", "matrix.decomposition_lu", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx_new(t, N, N, MPSDataTypeFloat32, solid), *lu = mx_new(t, N, N, MPSDataTypeFloat32, nil);
        MPSMatrix *pivots = mx_new(t, 1, N, MPSDataTypeUInt32, nil);
        id<MTLBuffer> status = [dev newBufferWithLength:16 options:MTLResourceStorageModeShared];
        MPSMatrixDecompositionLU *k = [[MPSMatrixDecompositionLU alloc] initWithDevice:dev rows:N columns:N];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        *(int *)status.contents = 99;
        [k encodeToCommandBuffer:cb sourceMatrix:a resultMatrix:lu pivotIndices:pivots status:status];
        if ((*why = broad_commit(cb)))
            return nil;
        if (*(const int *)status.contents != MPSMatrixDecompositionStatusSuccess) {
            *why = [NSString stringWithFormat:@"the decomposition's status is %d", *(const int *)status.contents];
            return nil;
        }
        return mx_data(lu);
    });
    broad_case(t, "mps", "matrix.solve_lu", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx_new(t, N, N, MPSDataTypeFloat32, solid), *lu = mx_new(t, N, N, MPSDataTypeFloat32, nil);
        MPSMatrix *pivots = mx_new(t, 1, N, MPSDataTypeUInt32, nil), *b = mx(t, N, 2, 25), *x = mx_new(t, N, 2, MPSDataTypeFloat32, nil);
        MPSMatrixDecompositionLU *k = [[MPSMatrixDecompositionLU alloc] initWithDevice:dev rows:N columns:N];
        MPSMatrixSolveLU *solve = [[MPSMatrixSolveLU alloc] initWithDevice:dev transpose:NO order:N numberOfRightHandSides:2];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb sourceMatrix:a resultMatrix:lu pivotIndices:pivots status:nil];
        [solve encodeToCommandBuffer:cb sourceMatrix:lu rightHandSideMatrix:b pivotIndices:pivots solutionMatrix:x];
        return (*why = broad_commit(cb)) ? nil : mx_data(x);
    });
    broad_case(t, "mps", "matrix.decomposition_cholesky", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx_new(t, N, N, MPSDataTypeFloat32, solid), *l = mx_new(t, N, N, MPSDataTypeFloat32, nil);
        MPSMatrixDecompositionCholesky *k = [[MPSMatrixDecompositionCholesky alloc] initWithDevice:dev lower:YES order:N];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];
        NSMutableData *out = [NSMutableData data];

        [k encodeToCommandBuffer:cb sourceMatrix:a resultMatrix:l status:nil];
        if ((*why = broad_commit(cb)))
            return nil;
        /* (the lower triangle is the result; what the kernel leaves above it is not) */
        for (unsigned r = 0; r < N; r++)
            [out appendBytes:(const char *)l.data.contents + r * l.rowBytes length:(r + 1) * 4];
        return out;
    });
    broad_case(t, "mps", "matrix.solve_cholesky", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx_new(t, N, N, MPSDataTypeFloat32, solid), *l = mx_new(t, N, N, MPSDataTypeFloat32, nil);
        MPSMatrix *b = mx(t, N, 3, 26), *x = mx_new(t, N, 3, MPSDataTypeFloat32, nil);
        MPSMatrixDecompositionCholesky *k = [[MPSMatrixDecompositionCholesky alloc] initWithDevice:dev lower:NO order:N];
        MPSMatrixSolveCholesky *solve = [[MPSMatrixSolveCholesky alloc] initWithDevice:dev upper:YES order:N numberOfRightHandSides:3];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb sourceMatrix:a resultMatrix:l status:nil];
        [solve encodeToCommandBuffer:cb sourceMatrix:l rightHandSideMatrix:b solutionMatrix:x];
        return (*why = broad_commit(cb)) ? nil : mx_data(x);
    });
    broad_case(t, "mps", "matrix.solve_triangular", 'F', 0.001, ^NSData *(NSString **why) {
        MPSMatrix *a = mx_new(t, N, N, MPSDataTypeFloat32, ^float(unsigned r, unsigned c) { return c > r ? 0.0f : solid(r, c); });
        MPSMatrix *b = mx(t, N, 2, 27), *x = mx_new(t, N, 2, MPSDataTypeFloat32, nil);
        MPSMatrixSolveTriangular *solve = [[MPSMatrixSolveTriangular alloc] initWithDevice:dev right:NO upper:NO transpose:NO unit:NO order:N
                                                                    numberOfRightHandSides:2 alpha:1.0];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [solve encodeToCommandBuffer:cb sourceMatrix:a rightHandSideMatrix:b solutionMatrix:x];
        return (*why = broad_commit(cb)) ? nil : mx_data(x);
    });
    /* random numbers of a generator that is defined (Mersenne Twister, Philox) from a seed */
    broad_case(t, "mps", "matrix.random_mtgp32", 'F', 0.0001, ^NSData *(NSString **why) {
        MPSMatrix *r = mx_new(t, 8, 16, MPSDataTypeFloat32, nil);
        MPSMatrixRandomDistributionDescriptor *d = [MPSMatrixRandomDistributionDescriptor uniformDistributionDescriptorWithMinimum:-1.0f maximum:1.0f];
        MPSMatrixRandomMTGP32 *k = [[MPSMatrixRandomMTGP32 alloc] initWithDevice:dev destinationDataType:MPSDataTypeFloat32 seed:1234
                                                          distributionDescriptor:d];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb destinationMatrix:r];
        return (*why = broad_commit(cb)) ? nil : mx_data(r);
    });
    broad_case(t, "mps", "matrix.random_philox", 'F', 0.0001, ^NSData *(NSString **why) {
        MPSMatrix *r = mx_new(t, 8, 16, MPSDataTypeFloat32, nil);
        MPSMatrixRandomDistributionDescriptor *d = [MPSMatrixRandomDistributionDescriptor normalDistributionDescriptorWithMean:0.0f standardDeviation:1.0f];
        MPSMatrixRandomPhilox *k = [[MPSMatrixRandomPhilox alloc] initWithDevice:dev destinationDataType:MPSDataTypeFloat32 seed:4321
                                                          distributionDescriptor:d];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb destinationMatrix:r];
        return (*why = broad_commit(cb)) ? nil : mx_data(r);
    });
}

/* --- Metal Performance Shaders: neural-network kernels ------------------------------------------------------------ */

/* 16-bit floats, which is what an MPSImage holds unless told otherwise */
static uint16_t half_of(float f)
{
    uint32_t x;

    memcpy(&x, &f, 4);
    const uint32_t sign = (x >> 16) & 0x8000u, e = (x >> 23) & 0xff, m = x & 0x7fffffu;
    const int he = (int)e - 127 + 15;

    if (e == 0 || he < -10)
        return (uint16_t)sign;
    if (he <= 0)
        return (uint16_t)(sign | ((m | 0x800000u) >> (14 - he)));
    if (he >= 31)
        return (uint16_t)(sign | 0x7c00u);
    return (uint16_t)(sign | ((uint32_t)he << 10) | (m >> 13));
}

static float float_of(uint16_t h)
{
    const uint32_t sign = (uint32_t)(h & 0x8000u) << 16, e = (h >> 10) & 31;
    uint32_t m = h & 0x3ffu, x;
    float f;

    if (e == 0) {
        if (!m) {
            x = sign;
        } else {
            unsigned s = 0;

            while (!(m & 0x400u))
                m <<= 1, s++;
            x = sign | ((113 - s) << 23) | ((m & 0x3ffu) << 13);
        }
    } else if (e == 31) {
        x = sign | 0x7f800000u | (m << 13);
    } else {
        x = sign | ((e + 112) << 23) | (m << 13);
    }
    memcpy(&f, &x, 4);
    return f;
}

/* An image of w x h x c values of a series (more than four channels is a texture of several slices). */
static MPSImage *nn_image(struct amt *t, unsigned w, unsigned h, unsigned c, unsigned seed)
{
    MPSImageDescriptor *d = [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatFloat16 width:w height:h featureChannels:c];
    MPSImage *image = [[MPSImage alloc] initWithDevice:t->dev imageDescriptor:d];
    uint16_t *v = malloc((size_t)w * h * c * 2);

    for (unsigned i = 0; i < w * h * c; i++)
        v[i] = half_of(broad_value(seed, i));
    [image writeBytes:v dataLayout:MPSDataLayoutHeightxWidthxFeatureChannels imageIndex:0];
    free(v);
    return image;
}

/* What an image holds, as 32-bit floats (to be called after the command buffer that made it has completed; the
 * command buffer was told to bring the image to the CPU). */
static NSData *nn_data(MPSImage *image)
{
    const size_t n = image.width * image.height * image.featureChannels;
    uint16_t *v = calloc(n, 2);
    NSMutableData *out = [NSMutableData dataWithLength:n * 4];
    float *f = out.mutableBytes;

    [image readBytes:v dataLayout:MPSDataLayoutHeightxWidthxFeatureChannels imageIndex:0];
    for (size_t i = 0; i < n; i++)
        f[i] = float_of(v[i]);
    free(v);
    return out;
}

static NSData *nn_unary(struct amt *t, MPSCNNKernel *k, MPSImage *src, NSString **why)
{
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];

    if (!k || !src) {
        *why = @"no kernel or no image";
        return nil;
    }
    k.destinationImageAllocator = [MPSImage defaultAllocator];
    MPSImage *dst = [k encodeToCommandBuffer:cb sourceImage:src];
    [dst synchronizeOnCommandBuffer:cb];
    if ((*why = broad_commit(cb)))
        return nil;
    return nn_data(dst);
}

static NSData *nn_binary(struct amt *t, MPSCNNBinaryKernel *k, MPSImage *a, MPSImage *b, NSString **why)
{
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];

    if (!k || !a || !b) {
        *why = @"no kernel or no image";
        return nil;
    }
    k.destinationImageAllocator = [MPSImage defaultAllocator];
    MPSImage *dst = [k encodeToCommandBuffer:cb primaryImage:a secondaryImage:b];
    [dst synchronizeOnCommandBuffer:cb];
    if ((*why = broad_commit(cb)))
        return nil;
    return nn_data(dst);
}

/* The weights of a convolution or a fully connected layer: small values of a series. */
@interface BroadWeights : NSObject <MPSCNNConvolutionDataSource>
- (instancetype)initWithDescriptor:(MPSCNNConvolutionDescriptor *)d seed:(unsigned)seed;
@end

@implementation BroadWeights {
    MPSCNNConvolutionDescriptor *_d;
    NSMutableData *_weights, *_bias;
}

- (instancetype)initWithDescriptor:(MPSCNNConvolutionDescriptor *)d seed:(unsigned)seed
{
    if ((self = [super init])) {
        const NSUInteger n = d.outputFeatureChannels * d.kernelHeight * d.kernelWidth * d.inputFeatureChannels;

        _d = d;
        _weights = [NSMutableData dataWithLength:n * 4];
        _bias = [NSMutableData dataWithLength:d.outputFeatureChannels * 4];
        for (NSUInteger i = 0; i < n; i++)
            ((float *)_weights.mutableBytes)[i] = broad_value(seed, (unsigned)i) / 8;
        for (NSUInteger i = 0; i < d.outputFeatureChannels; i++)
            ((float *)_bias.mutableBytes)[i] = broad_value(seed + 1000, (unsigned)i) / 8;
    }
    return self;
}

- (MPSDataType)dataType { return MPSDataTypeFloat32; }
- (MPSCNNConvolutionDescriptor *)descriptor { return _d; }
- (void *)weights { return _weights.mutableBytes; }
- (float *)biasTerms { return _bias.mutableBytes; }
- (BOOL)load { return YES; }
- (void)purge { }
- (NSString *)label { return @"arcxe-metal broad"; }
- (id)copyWithZone:(NSZone *)zone { return self; }
@end

/* What a normalization is given per channel. */
@interface BroadNorm : NSObject <MPSCNNBatchNormalizationDataSource, MPSCNNInstanceNormalizationDataSource>
- (instancetype)initWithChannels:(unsigned)channels;
@end

@implementation BroadNorm {
    unsigned _n;
    float _gamma[16], _beta[16], _mean[16], _variance[16];
}

- (instancetype)initWithChannels:(unsigned)channels
{
    if ((self = [super init])) {
        _n = MIN(channels, 16u);
        for (unsigned i = 0; i < _n; i++) {
            _gamma[i] = 1.0f + broad_value(60, i) / 8, _beta[i] = broad_value(61, i) / 8;
            _mean[i] = broad_value(62, i) / 4, _variance[i] = 0.5f + (float)i / 8;
        }
    }
    return self;
}

- (NSUInteger)numberOfFeatureChannels { return _n; }
- (float *)gamma { return _gamma; }
- (float *)beta { return _beta; }
- (float *)mean { return _mean; }
- (float *)variance { return _variance; }
- (BOOL)load { return YES; }
- (void)purge { }
- (NSString *)label { return @"arcxe-metal broad"; }
- (id)copyWithZone:(NSZone *)zone { return self; }
@end

#define NN(name_, kernel_, source_) \
    broad_case(t, "mps", "nn." name_, 'F', NN_TOL, ^NSData *(NSString **why) { \
        MPSCNNKernel *k_ = (kernel_); \
        return nn_unary(t, k_, source_, why); \
    })

static void broad_mps_nn(struct amt *t)
{
    id<MTLDevice> dev = t->dev;
    /* 16-bit floats of values up to some 8: one step of theirs is 1/128; two devices that round differently
     * are a step apart */
    const double NN_TOL = 0.01;
    enum { S = 16 };
    MPSImage *in4 = nn_image(t, S, S, 4, 1), *in8 = nn_image(t, S, S, 8, 2), *in3 = nn_image(t, S, S, 3, 3), *other8 = nn_image(t, S, S, 8, 4);

    if (!in4 || !in8 || !in3 || !other8) {
        amt_check(t->ref ? 1 : 0, "mps.nn: images of 16-bit floats on the device");
        return;
    }
    /* convolutions */
    NN("convolution_3x3", ({
        MPSCNNConvolutionDescriptor *d = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:3 kernelHeight:3 inputFeatureChannels:4
                                                                                        outputFeatureChannels:8];
        [[MPSCNNConvolution alloc] initWithDevice:dev weights:[[BroadWeights alloc] initWithDescriptor:d seed:101]]; }), in4);
    NN("convolution_5x5_stride_2_relu", ({
        MPSCNNConvolutionDescriptor *d = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:5 kernelHeight:5 inputFeatureChannels:8
                                                                                        outputFeatureChannels:6];
        d.strideInPixelsX = d.strideInPixelsY = 2;
        d.fusedNeuronDescriptor = [MPSNNNeuronDescriptor cnnNeuronDescriptorWithType:MPSCNNNeuronTypeReLU a:0.1f];
        [[MPSCNNConvolution alloc] initWithDevice:dev weights:[[BroadWeights alloc] initWithDescriptor:d seed:102]]; }), in8);
    NN("convolution_dilated", ({
        MPSCNNConvolutionDescriptor *d = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:3 kernelHeight:3 inputFeatureChannels:3
                                                                                        outputFeatureChannels:5];
        d.dilationRateX = d.dilationRateY = 2;
        [[MPSCNNConvolution alloc] initWithDevice:dev weights:[[BroadWeights alloc] initWithDescriptor:d seed:103]]; }), in3);
    NN("convolution_1x1_groups", ({
        MPSCNNConvolutionDescriptor *d = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:1 kernelHeight:1 inputFeatureChannels:8
                                                                                        outputFeatureChannels:8];
        d.groups = 2;
        [[MPSCNNConvolution alloc] initWithDevice:dev weights:[[BroadWeights alloc] initWithDescriptor:d seed:104]]; }), in8);
    NN("convolution_depthwise", ({
        MPSCNNDepthWiseConvolutionDescriptor *d = [MPSCNNDepthWiseConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:3 kernelHeight:3
                                                                                                           inputFeatureChannels:8
                                                                                                          outputFeatureChannels:8];
        [[MPSCNNConvolution alloc] initWithDevice:dev weights:[[BroadWeights alloc] initWithDescriptor:d seed:105]]; }), in8);
    NN("convolution_transpose", ({
        MPSCNNConvolutionDescriptor *d = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:3 kernelHeight:3 inputFeatureChannels:4
                                                                                        outputFeatureChannels:4];
        d.strideInPixelsX = d.strideInPixelsY = 2;
        [[MPSCNNConvolutionTranspose alloc] initWithDevice:dev weights:[[BroadWeights alloc] initWithDescriptor:d seed:106]]; }), in4);
    NN("fully_connected", ({
        MPSCNNConvolutionDescriptor *d = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:S kernelHeight:S inputFeatureChannels:4
                                                                                        outputFeatureChannels:10];
        [[MPSCNNFullyConnected alloc] initWithDevice:dev weights:[[BroadWeights alloc] initWithDescriptor:d seed:107]]; }), in4);
    /* pooling */
    NN("pooling_max", [[MPSCNNPoolingMax alloc] initWithDevice:dev kernelWidth:2 kernelHeight:2 strideInPixelsX:2 strideInPixelsY:2], in8);
    NN("pooling_average", [[MPSCNNPoolingAverage alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 strideInPixelsX:2 strideInPixelsY:2], in4);
    NN("pooling_l2_norm", [[MPSCNNPoolingL2Norm alloc] initWithDevice:dev kernelWidth:2 kernelHeight:2 strideInPixelsX:2 strideInPixelsY:2], in8);
    NN("pooling_max_dilated", [[MPSCNNDilatedPoolingMax alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3 dilationRateX:2 dilationRateY:2
                                                             strideInPixelsX:1 strideInPixelsY:1], in4);
    /* one value to one */
    static const struct { const char *name; MPSCNNNeuronType type; float a, b; } neurons[] = {
        { "nn.neuron_relu", MPSCNNNeuronTypeReLU, 0.1f, 0 },            { "nn.neuron_sigmoid", MPSCNNNeuronTypeSigmoid, 0, 0 },
        { "nn.neuron_tanh", MPSCNNNeuronTypeTanH, 1.0f, 0.5f },         { "nn.neuron_linear", MPSCNNNeuronTypeLinear, 1.5f, 0.25f },
        { "nn.neuron_absolute", MPSCNNNeuronTypeAbsolute, 0, 0 },       { "nn.neuron_softplus", MPSCNNNeuronTypeSoftPlus, 1.0f, 1.0f },
        { "nn.neuron_softsign", MPSCNNNeuronTypeSoftSign, 0, 0 },       { "nn.neuron_elu", MPSCNNNeuronTypeELU, 0.5f, 0 },
        { "nn.neuron_relun", MPSCNNNeuronTypeReLUN, 0.1f, 1.0f },       { "nn.neuron_hard_sigmoid", MPSCNNNeuronTypeHardSigmoid, 0.2f, 0.5f },
        { "nn.neuron_power", MPSCNNNeuronTypePower, 0.25f, 1.0f },     /* (with c = 2 below: (a x + b) squared) */
    };
    for (unsigned i = 0; i < sizeof(neurons) / sizeof(neurons[0]); i++) {
        broad_case(t, "mps", neurons[i].name, 'F', NN_TOL, ^NSData *(NSString **why) {
            MPSNNNeuronDescriptor *d = [MPSNNNeuronDescriptor cnnNeuronDescriptorWithType:neurons[i].type a:neurons[i].a b:neurons[i].b c:2.0f];

            return nn_unary(t, [[MPSCNNNeuron alloc] initWithDevice:dev neuronDescriptor:d], i & 1 ? in8 : in4, why);
        });
    }
    NN("softmax", [[MPSCNNSoftMax alloc] initWithDevice:dev], in8);
    NN("log_softmax", [[MPSCNNLogSoftMax alloc] initWithDevice:dev], in4);
    /* normalizations */
    NN("batch_normalization", [[MPSCNNBatchNormalization alloc] initWithDevice:dev dataSource:[[BroadNorm alloc] initWithChannels:8]], in8);
    NN("instance_normalization", [[MPSCNNInstanceNormalization alloc] initWithDevice:dev dataSource:[[BroadNorm alloc] initWithChannels:4]], in4);
    NN("local_contrast_normalization", ({ MPSCNNLocalContrastNormalization *k = [[MPSCNNLocalContrastNormalization alloc] initWithDevice:dev kernelWidth:3
                                                                                                                              kernelHeight:3];
                                          k.delta = 0.5f; k; }), in4);     /* (a divisor that does not come near nothing) */
    NN("cross_channel_normalization", [[MPSCNNCrossChannelNormalization alloc] initWithDevice:dev kernelSize:3], in8);
    NN("spatial_normalization", [[MPSCNNSpatialNormalization alloc] initWithDevice:dev kernelWidth:3 kernelHeight:3], in4);
    /* sizes and shapes */
    NN("upsampling_nearest", [[MPSCNNUpsamplingNearest alloc] initWithDevice:dev integerScaleFactorX:2 integerScaleFactorY:2], in8);
    NN("upsampling_bilinear", [[MPSCNNUpsamplingBilinear alloc] initWithDevice:dev integerScaleFactorX:2 integerScaleFactorY:3], in4);
    NN("resize_bilinear", [[MPSNNResizeBilinear alloc] initWithDevice:dev resizeWidth:24 resizeHeight:10 alignCorners:YES], in8);
    NN("pad", ({ const MPSImageCoordinate before = { 2, 1, 0 }, after = { 1, 3, 0 };
                 MPSNNPad *k = [[MPSNNPad alloc] initWithDevice:dev paddingSizeBefore:before paddingSizeAfter:after];
                 k.edgeMode = MPSImageEdgeModeMirror; k; }), in4);
    NN("slice", ({ MPSNNSlice *k = [[MPSNNSlice alloc] initWithDevice:dev];
                   k.offset = (MPSOffset){ 3, 2, 0 }; k.clipRect = MTLRegionMake3D(0, 0, 0, 8, 6, 1); k; }), in8);
    broad_case(t, "mps", "nn.reshape", 'F', NN_TOL, ^NSData *(NSString **why) {
        MPSNNReshape *k = [[MPSNNReshape alloc] initWithDevice:dev];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        k.destinationImageAllocator = [MPSImage defaultAllocator];
        MPSImage *dst = [k encodeToCommandBuffer:cb sourceImage:in8 reshapedWidth:S * 2 reshapedHeight:S reshapedFeatureChannels:4];
        [dst synchronizeOnCommandBuffer:cb];
        return (*why = broad_commit(cb)) ? nil : nn_data(dst);
    });
    /* over a row, a column or the channels */
    NN("reduce_row_max", [[MPSNNReduceRowMax alloc] initWithDevice:dev], in8);
    NN("reduce_column_mean", [[MPSNNReduceColumnMean alloc] initWithDevice:dev], in4);
    NN("reduce_channels_sum", [[MPSNNReduceFeatureChannelsSum alloc] initWithDevice:dev], in8);
    NN("reduce_channels_argument_max", [[MPSNNReduceFeatureChannelsArgumentMax alloc] initWithDevice:dev], in8);
    /* two images to one */
    broad_case(t, "mps", "nn.add", 'F', NN_TOL, ^NSData *(NSString **why) {
        return nn_binary(t, [[MPSCNNAdd alloc] initWithDevice:dev], in8, other8, why);
    });
    broad_case(t, "mps", "nn.subtract", 'F', NN_TOL, ^NSData *(NSString **why) {
        MPSCNNSubtract *k = [[MPSCNNSubtract alloc] initWithDevice:dev];

        k.primaryScale = 0.5f, k.bias = 0.25f;
        return nn_binary(t, k, in8, other8, why);
    });
    broad_case(t, "mps", "nn.multiply", 'F', NN_TOL, ^NSData *(NSString **why) {
        return nn_binary(t, [[MPSCNNMultiply alloc] initWithDevice:dev], in8, other8, why);
    });
    /* an image to a matrix and back */
    broad_case(t, "mps", "nn.image_to_matrix", 'F', NN_TOL, ^NSData *(NSString **why) {
        MPSImageCopyToMatrix *k = [[MPSImageCopyToMatrix alloc] initWithDevice:dev dataLayout:MPSDataLayoutFeatureChannelsxHeightxWidth];
        MPSMatrix *m = mx_new(t, 1, S * S * 8, MPSDataTypeFloat32, nil);
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb sourceImage:in8 destinationMatrix:m];
        return (*why = broad_commit(cb)) ? nil : mx_data(m);
    });
    broad_case(t, "mps", "nn.matrix_to_image", 'F', NN_TOL, ^NSData *(NSString **why) {
        MPSMatrixCopyToImage *k = [[MPSMatrixCopyToImage alloc] initWithDevice:dev dataLayout:MPSDataLayoutHeightxWidthxFeatureChannels];
        MPSMatrix *m = mx(t, 1, S * S * 8, 31);
        MPSImage *dst = [[MPSImage alloc] initWithDevice:dev imageDescriptor:[MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatFloat16
                                                                                                                             width:S height:S featureChannels:8]];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        [k encodeToCommandBuffer:cb sourceMatrix:m destinationImage:dst];
        [dst synchronizeOnCommandBuffer:cb];
        return (*why = broad_commit(cb)) ? nil : nn_data(dst);
    });
    /* a network: convolution, ReLU, pooling, a fully connected layer and a softmax, as one graph */
    broad_case(t, "mps", "nn.graph", 'F', NN_TOL, ^NSData *(NSString **why) {
        MPSCNNConvolutionDescriptor *d1 = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:3 kernelHeight:3 inputFeatureChannels:4
                                                                                         outputFeatureChannels:8];
        MPSCNNConvolutionDescriptor *d2 = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:S / 2 kernelHeight:S / 2
                                                                                          inputFeatureChannels:8 outputFeatureChannels:10];
        MPSNNImageNode *input = [MPSNNImageNode nodeWithHandle:nil];
        MPSCNNConvolutionNode *conv = [MPSCNNConvolutionNode nodeWithSource:input weights:[[BroadWeights alloc] initWithDescriptor:d1 seed:111]];
        MPSCNNNeuronReLUNode *relu = [MPSCNNNeuronReLUNode nodeWithSource:conv.resultImage a:0.0f];
        MPSCNNPoolingMaxNode *pool = [MPSCNNPoolingMaxNode nodeWithSource:relu.resultImage filterSize:2 stride:2];
        MPSCNNFullyConnectedNode *full = [MPSCNNFullyConnectedNode nodeWithSource:pool.resultImage
                                                                          weights:[[BroadWeights alloc] initWithDescriptor:d2 seed:112]];
        MPSCNNSoftMaxNode *soft = [MPSCNNSoftMaxNode nodeWithSource:full.resultImage];
        MPSNNGraph *graph = [MPSNNGraph graphWithDevice:dev resultImage:soft.resultImage resultImageIsNeeded:YES];
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        if (!graph) {
            *why = @"no graph";
            return nil;
        }
        graph.destinationImageAllocator = [MPSImage defaultAllocator];
        MPSImage *dst = [graph encodeToCommandBuffer:cb sourceImages:@[ in4 ]];
        [dst synchronizeOnCommandBuffer:cb];
        return (*why = broad_commit(cb)) ? nil : nn_data(dst);
    });
}

static bool broad_mps(struct amt *t)
{
    const unsigned ran0 = g_ran, not0 = g_not_run, failed0 = g_failed_cases;
    const BOOL takes = MPSSupportsMTLDevice(t->dev);

    printf("       mps: MPSSupportsMTLDevice says %s\n", takes ? "yes" : "no");
    if (!takes) {
        amt_skip("mps: Metal Performance Shaders does not take the device (MPSSupportsMTLDevice); no kernel of it is tried");
        return true;
    }
    broad_mps_image(t);
    broad_mps_matrix(t);
    broad_mps_nn(t);
    CHECK(g_ran - ran0 > 0, "mps: %u cases of Metal Performance Shaders gave a result on the device (%u were not run, %u failed)", g_ran - ran0,
          g_not_run - not0, g_failed_cases - failed0);
    return true;
}

/* --- SceneKit ----------------------------------------------------------------------------------------------------- */

enum { SN = 96 };       /* the scenes are drawn SN x SN */

static NSColor *rgb(double r, double g, double b)
{
    return [NSColor colorWithSRGBRed:r green:g blue:b alpha:1];
}

static id broad_image(int which)
{
    return CFBridgingRelease(broad_cgimage(which, BN));
}

static SCNNode *scn_eye(SCNScene *scene, double x, double y, double z)
{
    SCNNode *eye = [SCNNode node];

    eye.camera = [SCNCamera camera];
    eye.camera.fieldOfView = 40;
    eye.camera.zNear = 0.1;
    eye.camera.zFar = 60;
    eye.position = SCNVector3Make(x, y, z);
    [scene.rootNode addChildNode:eye];
    [eye lookAt:SCNVector3Make(0, 0, 0)];
    return eye;
}

static SCNNode *scn_light(SCNScene *scene, SCNLightType type, NSColor *colour, double intensity, double x, double y, double z)
{
    SCNNode *n = [SCNNode node];

    n.light = [SCNLight light];
    n.light.type = type;
    n.light.color = colour;
    n.light.intensity = intensity;
    n.position = SCNVector3Make(x, y, z);
    [scene.rootNode addChildNode:n];
    [n lookAt:SCNVector3Make(0, 0, 0)];
    return n;
}

static SCNMaterial *scn_material(SCNLightingModel model, id diffuse)
{
    SCNMaterial *m = [SCNMaterial material];

    m.lightingModelName = model;
    m.diffuse.contents = diffuse;
    return m;
}

static SCNNode *scn_add(SCNScene *scene, SCNGeometry *g, SCNMaterial *m, double x, double y, double z)
{
    SCNNode *n = [SCNNode nodeWithGeometry:g];

    if (m)
        g.materials = @[ m ];
    n.position = SCNVector3Make(x, y, z);
    [scene.rootNode addChildNode:n];
    return n;
}

/* What most scenes stand on: a grey floor, a sphere, a box turned a little and a torus. */
static void scn_stage(SCNScene *scene, SCNLightingModel model)
{
    SCNNode *box;

    scn_add(scene, [SCNPlane planeWithWidth:8 height:8], scn_material(model, rgb(0.6, 0.6, 0.6)), 0, -0.8, 0).eulerAngles = SCNVector3Make(-M_PI_2, 0, 0);
    scn_add(scene, [SCNSphere sphereWithRadius:0.7], scn_material(model, rgb(0.9, 0.2, 0.2)), -1.3, -0.1, 0);
    box = scn_add(scene, [SCNBox boxWithWidth:1 height:1 length:1 chamferRadius:0], scn_material(model, rgb(0.2, 0.7, 0.3)), 0.2, -0.3, 0.4);
    box.eulerAngles = SCNVector3Make(0, 0.6, 0);
    scn_add(scene, [SCNTorus torusWithRingRadius:0.5 pipeRadius:0.2], scn_material(model, rgb(0.2, 0.3, 0.9)), 1.4, -0.2, -0.3).eulerAngles =
        SCNVector3Make(0.9, 0, 0.3);
}

/* A square of (n + 1) x (n + 1) points from -1 to 1 whose height is given, with normals, texture coordinates and
 * (if asked) a colour per point; as triangles, lines or points. */
static SCNGeometry *scn_grid(unsigned n, SCNGeometryPrimitiveType kind, bool colours, float (^height)(float x, float y))
{
    const unsigned count = (n + 1) * (n + 1);
    NSMutableData *pos = [NSMutableData dataWithLength:count * 12], *nrm = [NSMutableData dataWithLength:count * 12];
    NSMutableData *uv = [NSMutableData dataWithLength:count * 8], *col = [NSMutableData dataWithLength:count * 12], *idx = [NSMutableData data];
    float *p = pos.mutableBytes, *nn = nrm.mutableBytes, *u = uv.mutableBytes, *c = col.mutableBytes;
    NSMutableArray<SCNGeometrySource *> *sources = [NSMutableArray array];
    NSInteger primitives = 0;

    for (unsigned j = 0; j <= n; j++) {
        for (unsigned i = 0; i <= n; i++) {
            const unsigned k = j * (n + 1) + i;
            const float x = (float)i / n * 2 - 1, y = (float)j / n * 2 - 1, e = 0.01f;
            const float dx = (height(x + e, y) - height(x - e, y)) / (2 * e), dy = (height(x, y + e) - height(x, y - e)) / (2 * e);
            const float len = sqrtf(dx * dx + dy * dy + 1);

            p[3 * k] = x, p[3 * k + 1] = y, p[3 * k + 2] = height(x, y);
            nn[3 * k] = -dx / len, nn[3 * k + 1] = -dy / len, nn[3 * k + 2] = 1 / len;
            u[2 * k] = (float)i / n, u[2 * k + 1] = 1 - (float)j / n;
            c[3 * k] = (float)i / n, c[3 * k + 1] = (float)j / n, c[3 * k + 2] = 1 - (float)i / n;
        }
    }
    for (unsigned j = 0; j < n; j++) {
        for (unsigned i = 0; i < n; i++) {
            const uint16_t a = (uint16_t)(j * (n + 1) + i), b = a + 1, d = (uint16_t)(a + n + 1), e = d + 1;

            if (kind == SCNGeometryPrimitiveTypeTriangles) {
                const uint16_t tri[6] = { a, b, e, a, e, d };

                [idx appendBytes:tri length:sizeof(tri)];
                primitives += 2;
            } else if (kind == SCNGeometryPrimitiveTypeLine) {
                const uint16_t lines[4] = { a, b, a, d };

                [idx appendBytes:lines length:sizeof(lines)];
                primitives += 2;
            } else {
                [idx appendBytes:&a length:2];
                primitives += 1;
            }
        }
    }
    [sources addObject:[SCNGeometrySource geometrySourceWithData:pos semantic:SCNGeometrySourceSemanticVertex vectorCount:count floatComponents:YES
                                             componentsPerVector:3 bytesPerComponent:4 dataOffset:0 dataStride:12]];
    [sources addObject:[SCNGeometrySource geometrySourceWithData:nrm semantic:SCNGeometrySourceSemanticNormal vectorCount:count floatComponents:YES
                                             componentsPerVector:3 bytesPerComponent:4 dataOffset:0 dataStride:12]];
    [sources addObject:[SCNGeometrySource geometrySourceWithData:uv semantic:SCNGeometrySourceSemanticTexcoord vectorCount:count floatComponents:YES
                                             componentsPerVector:2 bytesPerComponent:4 dataOffset:0 dataStride:8]];
    if (colours)
        [sources addObject:[SCNGeometrySource geometrySourceWithData:col semantic:SCNGeometrySourceSemanticColor vectorCount:count floatComponents:YES
                                                 componentsPerVector:3 bytesPerComponent:4 dataOffset:0 dataStride:12]];
    SCNGeometryElement *element = [SCNGeometryElement geometryElementWithData:idx primitiveType:kind primitiveCount:primitives bytesPerIndex:2];
    if (kind == SCNGeometryPrimitiveTypePoint) {
        element.pointSize = 0.12;
        element.minimumPointScreenSpaceRadius = 2;
        element.maximumPointScreenSpaceRadius = 4;
    }
    return [SCNGeometry geometryWithSources:sources elements:@[ element ]];
}

/* A library of the program's own for a material's program and a technique's pass. */
static NSString *const g_scn_source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct NodeBuffer { float4x4 modelViewProjectionTransform; };\n"
     "struct PIn { float3 position [[attribute(0)]]; float2 uv [[attribute(6)]]; };\n"    /* SceneKit's position, and its first texture coordinate */
     "struct POut { float4 position [[position]]; float2 uv; };\n"
     "vertex POut prog_vs(PIn in [[stage_in]], constant NodeBuffer &scn_node [[buffer(1)]])\n"
     "{\n"
     "    POut o;\n"
     "    o.position = scn_node.modelViewProjectionTransform * float4(in.position, 1.0);\n"
     "    o.uv = in.uv;\n"
     "    return o;\n"
     "}\n"
     "fragment float4 prog_fs(POut in [[stage_in]], texture2d<float> picture [[texture(0)]])\n"
     "{\n"
     "    constexpr sampler s(filter::linear, address::repeat);\n"
     "    float4 c = picture.sample(s, in.uv * 2.0);\n"
     "    return float4(c.bgr * (0.5 + 0.5 * step(0.5, fract(in.uv.y * 4.0))), 1.0);\n"
     "}\n"
     "struct TIn { float4 position [[attribute(0)]]; };\n"
     "struct TOut { float4 position [[position]]; float2 uv; };\n"
     "vertex TOut tech_vs(TIn in [[stage_in]])\n"
     "{\n"
     "    TOut o;\n"
     "    o.position = in.position;\n"
     "    o.uv = float2((in.position.x + 1.0) * 0.5, (1.0 - in.position.y) * 0.5);\n"
     "    return o;\n"
     "}\n"
     "fragment float4 tech_fs(TOut in [[stage_in]], texture2d<float> colorSampler [[texture(0)]])\n"
     "{\n"
     "    constexpr sampler s(filter::nearest);\n"
     "    float4 c = colorSampler.sample(s, in.uv);\n"
     "    return in.uv.x < 0.5 ? float4(1.0 - c.rgb, 1.0) : float4(c.ggg, 1.0);\n"
     "}\n";

/*
 * Draws the scene (three times: what SceneKit prepares over its first frames, an environment's reflections for
 * one, is then there) and gives the last picture. how: @"samples" a multisampled pass, resolved; @"technique" a
 * technique for the renderer; @"unprepared" the scene is not prepared before its first frame.
 */
static NSData *scn_render(struct amt *t, SCNScene *scene, SCNNode *eye, NSDictionary *how, NSString **why)
{
    SCNRenderer *renderer = [SCNRenderer rendererWithDevice:t->dev options:nil];
    const NSUInteger samples = [how[@"samples"] unsignedIntegerValue];
    id<MTLTexture> target = broad_target(t, MTLPixelFormatBGRA8Unorm, SN);
    id<MTLTexture> depth = gaps_texture(t, samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D, MTLPixelFormatDepth32Float, SN, SN, 1,
                                        MAX(samples, 1u), MTLTextureUsageRenderTarget, MTLStorageModePrivate);
    id<MTLTexture> colour = samples > 1 ? gaps_texture(t, MTLTextureType2DMultisample, MTLPixelFormatBGRA8Unorm, SN, SN, 1, samples,
                                                       MTLTextureUsageRenderTarget, MTLStorageModePrivate) : nil;

    if (!renderer || !target || !depth || (samples > 1 && !colour)) {
        *why = renderer ? @"no texture to draw into" : @"SceneKit gives no renderer on the device";
        return nil;
    }
    renderer.scene = scene;
    renderer.pointOfView = eye;
    renderer.autoenablesDefaultLighting = NO;
    if (how[@"technique"])
        renderer.technique = how[@"technique"];
    [SCNTransaction flush];
    /* (everything the scene needs is made before its first frame: left to itself SceneKit makes some of it while
     * frames are already drawn, and the same scene then gives one of two pictures on Apple's device too) */
    if (!how[@"unprepared"])
        [renderer prepareObject:scene shouldAbortBlock:nil];
    for (int frame = 0; frame < 3; frame++) {
        id<MTLCommandBuffer> cb = [t->queue commandBuffer];

        MTLRenderPassDescriptor *pass = amt_pass(samples > 1 ? colour : target, 0, 0, 0, 1);

        if (samples > 1) {
            pass.colorAttachments[0].resolveTexture = target;
            pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        }
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        pass.depthAttachment.clearDepth = 1.0;
        [renderer renderAtTime:0 viewport:CGRectMake(0, 0, SN, SN) commandBuffer:cb passDescriptor:pass];
        if ((*why = broad_commit(cb)))
            return nil;
    }
    return amt_read(t, target, 0, 0, 4, "scenekit");
}

typedef SCNNode *(^scn_build)(SCNScene *scene, NSMutableDictionary *how);

/* The tolerance of a scene: SceneKit's shaders compute colours in 16-bit floats where a device has them (Apple's)
 * and the result goes through the sRGB curve, which is steep in the dark: two devices are some steps of 255 apart.
 * A scene's record is a picture (kind 'P'): the pixels on the edge of a shape or of a texel, at most 1 in 100,
 * may be further apart (tests/metal/compare.py). */
enum { SCN_TOL = 4 };

static void scn_case(struct amt *t, const char *name, scn_build build)
{
    broad_case(t, "scenekit", name, 'P', SCN_TOL, ^NSData *(NSString **why) {
        SCNScene *scene = [SCNScene scene];
        NSMutableDictionary *how = [NSMutableDictionary dictionary];

        scene.background.contents = rgb(0.05, 0.05, 0.1);
        SCNNode *eye = build(scene, how);
        if (!eye) {
            *why = how[@"why"] ?: @"the scene could not be built";
            return nil;
        }
        return scn_render(t, scene, eye, how, why);
    });
}

static bool broad_scenekit(struct amt *t)
{
    const unsigned ran0 = g_ran, not0 = g_not_run, failed0 = g_failed_cases;
    SCNLightingModel BLINN = SCNLightingModelBlinn, PBR = SCNLightingModelPhysicallyBased;

    /* lights */
    scn_case(t, "light.omni", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scn_stage(scene, BLINN);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 3);
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "light.directional", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scn_stage(scene, SCNLightingModelLambert);
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 0.95, 0.8), 1000, -2, 4, 3);
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "light.spot", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *l;

        scn_stage(scene, BLINN);
        l = scn_light(scene, SCNLightTypeSpot, rgb(1, 1, 1), 2000, 0, 4, 2);
        l.light.spotInnerAngle = 20, l.light.spotOuterAngle = 50;
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "light.ambient_and_directional", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scn_stage(scene, SCNLightingModelPhong);
        scn_light(scene, SCNLightTypeAmbient, rgb(0.4, 0.4, 0.6), 400, 0, 0, 0);
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 800, 3, 3, 1);
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "light.omni_attenuated", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *l;

        scn_stage(scene, BLINN);
        l = scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 2500, -1, 1, 1.5);
        l.light.attenuationStartDistance = 0.5, l.light.attenuationEndDistance = 4, l.light.attenuationFalloffExponent = 2;
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "light.three_coloured", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scn_stage(scene, BLINN);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 0.1, 0.1), 900, -3, 2, 2);
        scn_light(scene, SCNLightTypeOmni, rgb(0.1, 1, 0.1), 900, 3, 2, 2);
        scn_light(scene, SCNLightTypeDirectional, rgb(0.1, 0.1, 1), 700, 0, 4, -3);
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "light.area", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *l;

        scn_stage(scene, PBR);
        l = scn_light(scene, SCNLightTypeArea, rgb(1, 1, 1), 3000, 0, 2.5, 2);
        l.light.areaType = SCNLightAreaTypeRectangle;
        l.light.areaExtents = simd_make_float3(3, 1.5f, 0);
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "light.spot_with_gobo", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *l;

        scn_stage(scene, BLINN);
        l = scn_light(scene, SCNLightTypeSpot, rgb(1, 1, 1), 2500, 0, 5, 1);
        l.light.spotInnerAngle = 40, l.light.spotOuterAngle = 60;
        l.light.gobo.contents = broad_image(0);
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "light.category_mask", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scn_stage(scene, BLINN);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 3).light.categoryBitMask = 2;
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 150, 0, 0, 0);
        scene.rootNode.childNodes[1].categoryBitMask = 2;       /* (the sphere alone is lit by the first) */
        return scn_eye(scene, 0, 2, 6);
    });

    /* shadows */
    scn_case(t, "shadow.directional", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *l;

        scn_stage(scene, BLINN);
        l = scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, -2, 5, 2);
        l.light.castsShadow = YES, l.light.shadowMapSize = CGSizeMake(512, 512), l.light.shadowSampleCount = 1, l.light.shadowRadius = 1;
        l.light.shadowColor = [NSColor colorWithSRGBRed:0 green:0 blue:0 alpha:0.8];
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "shadow.spot_soft", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *l;

        scn_stage(scene, BLINN);
        l = scn_light(scene, SCNLightTypeSpot, rgb(1, 1, 1), 2500, 2, 5, 2);
        l.light.spotInnerAngle = 30, l.light.spotOuterAngle = 70;
        l.light.castsShadow = YES, l.light.shadowMapSize = CGSizeMake(512, 512), l.light.shadowSampleCount = 8, l.light.shadowRadius = 4;
        l.light.zNear = 1, l.light.zFar = 20;
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "shadow.cascaded", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *l;

        scn_stage(scene, BLINN);
        l = scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 3, 5, 1);
        l.light.castsShadow = YES, l.light.shadowMapSize = CGSizeMake(256, 256), l.light.shadowSampleCount = 1;
        l.light.shadowCascadeCount = 3, l.light.automaticallyAdjustsShadowProjection = YES, l.light.maximumShadowDistance = 20;
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "shadow.deferred", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *l;

        scn_stage(scene, BLINN);
        l = scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, -3, 4, 3);
        l.light.castsShadow = YES, l.light.shadowMapSize = CGSizeMake(512, 512), l.light.shadowSampleCount = 1;
        l.light.shadowMode = SCNShadowModeDeferred;
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "shadow.not_cast_by_one", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *l;

        scn_stage(scene, BLINN);
        scene.rootNode.childNodes[2].castsShadow = NO;          /* (the box) */
        l = scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 0, 5, 3);
        l.light.castsShadow = YES, l.light.shadowMapSize = CGSizeMake(512, 512), l.light.shadowSampleCount = 1;
        return scn_eye(scene, 0, 2, 6);
    });

    /* materials */
    static const struct { const char *name; int model; } models[] = {
        { "material.constant", 0 }, { "material.lambert", 1 }, { "material.phong", 2 }, { "material.blinn", 3 }, { "material.physically_based", 4 },
    };
    for (unsigned i = 0; i < sizeof(models) / sizeof(models[0]); i++) {
        scn_case(t, models[i].name, ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
            SCNLightingModel names[] = { SCNLightingModelConstant, SCNLightingModelLambert, SCNLightingModelPhong, SCNLightingModelBlinn,
                                         SCNLightingModelPhysicallyBased };
            SCNMaterial *m = scn_material(names[models[i].model], rgb(0.9, 0.5, 0.1));

            m.specular.contents = rgb(1, 1, 1);
            m.shininess = 0.6;
            m.metalness.contents = @0.2, m.roughness.contents = @0.4;
            scn_add(scene, [SCNSphere sphereWithRadius:1.2], m, 0, 0, 0);
            scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1200, 2, 3, 4);
            scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 150, 0, 0, 0);
            return scn_eye(scene, 0, 0, 5);
        });
    }
    scn_case(t, "material.pbr_metal_in_environment", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(PBR, rgb(0.9, 0.8, 0.5));

        m.metalness.contents = @1.0, m.roughness.contents = @0.15;
        scn_add(scene, [SCNSphere sphereWithRadius:1.2], m, 0, 0, 0);
        scene.lightingEnvironment.contents = @[ broad_image(0), broad_image(1), broad_image(3), broad_image(0), broad_image(1), broad_image(2) ];
        scene.lightingEnvironment.intensity = 1.0;
        return scn_eye(scene, 0, 0, 5);
    });
    scn_case(t, "material.pbr_rough_in_environment", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(PBR, rgb(0.3, 0.6, 0.9));

        m.metalness.contents = @0.0, m.roughness.contents = @0.8;
        scn_add(scene, [SCNTorus torusWithRingRadius:1.0 pipeRadius:0.4], m, 0, 0, 0).eulerAngles = SCNVector3Make(1.0, 0, 0);
        scene.lightingEnvironment.contents = @[ broad_image(0), broad_image(1), broad_image(3), broad_image(0), broad_image(1), broad_image(2) ];
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 600, 2, 3, 4);
        return scn_eye(scene, 0, 0, 5);
    });
    /* (no scene with a clear coat: Apple's device gives one of two pictures for it from one run to the next, some
     * 550 of its values up to 19 apart, so there is nothing to compare the card's with) */
    scn_case(t, "material.emission_and_multiply", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(BLINN, rgb(0.5, 0.5, 0.5));

        m.emission.contents = rgb(0.0, 0.3, 0.5);
        m.multiply.contents = rgb(1.0, 0.6, 0.6);
        scn_add(scene, [SCNCapsule capsuleWithCapRadius:0.6 height:2.4], m, 0, 0, 0).eulerAngles = SCNVector3Make(0, 0, 0.6);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 2, 3, 4);
        return scn_eye(scene, 0, 0, 5);
    });
    scn_case(t, "material.reflective_cube", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(BLINN, rgb(0.2, 0.2, 0.2));

        m.reflective.contents = @[ broad_image(0), broad_image(1), broad_image(3), broad_image(0), broad_image(1), broad_image(2) ];
        m.fresnelExponent = 1.5;
        scn_add(scene, [SCNSphere sphereWithRadius:1.2], m, 0, 0, 0);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 800, 2, 3, 4);
        return scn_eye(scene, 0, 0, 5);
    });
    scn_case(t, "material.double_sided_and_culled", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *both = scn_material(SCNLightingModelLambert, rgb(0.9, 0.8, 0.1)), *front = scn_material(SCNLightingModelLambert, rgb(0.1, 0.8, 0.9));

        both.doubleSided = YES;
        front.cullMode = SCNCullModeFront;
        scn_add(scene, [SCNTube tubeWithInnerRadius:0.5 outerRadius:0.6 height:1.5], both, -1, 0, 0).eulerAngles = SCNVector3Make(0.9, 0, 0);
        scn_add(scene, [SCNCone coneWithTopRadius:0.2 bottomRadius:0.8 height:1.5], front, 1, 0, 0).eulerAngles = SCNVector3Make(0.9, 0, 0);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1200, 0, 3, 4);
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 200, 0, 0, 0);
        return scn_eye(scene, 0, 0, 5);
    });
    scn_case(t, "material.lines", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(SCNLightingModelConstant, rgb(1, 1, 1));

        m.fillMode = SCNFillModeLines;
        scn_add(scene, [SCNBox boxWithWidth:2 height:2 length:2 chamferRadius:0], m, 0, 0, 0).eulerAngles = SCNVector3Make(0.5, 0.6, 0);
        return scn_eye(scene, 0, 0, 6);
    });

    /* textures */
    scn_case(t, "texture.diffuse", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scn_add(scene, [SCNBox boxWithWidth:2 height:2 length:2 chamferRadius:0], scn_material(SCNLightingModelLambert, broad_image(0)), 0, 0, 0)
            .eulerAngles = SCNVector3Make(0.5, 0.7, 0);
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 2, 3, 4);
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 300, 0, 0, 0);
        return scn_eye(scene, 0, 0, 6);
    });
    scn_case(t, "texture.repeated_nearest", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        /* (the picture of large squares: with stripes a few texels wide most of a turned plane's pixels would lie
         * on the line between two texels) */
        SCNMaterial *m = scn_material(SCNLightingModelConstant, broad_image(0));

        m.diffuse.wrapS = m.diffuse.wrapT = SCNWrapModeRepeat;
        m.diffuse.magnificationFilter = m.diffuse.minificationFilter = SCNFilterModeNearest;
        m.diffuse.mipFilter = SCNFilterModeNone;
        m.diffuse.contentsTransform = SCNMatrix4MakeScale(2, 2, 1);
        scn_add(scene, [SCNPlane planeWithWidth:3 height:3], m, 0, 0, 0).eulerAngles = SCNVector3Make(-0.4, 0.3, 0);
        return scn_eye(scene, 0, 0, 5);
    });
    scn_case(t, "texture.mipmapped_into_the_distance", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(SCNLightingModelConstant, broad_image(0));

        m.diffuse.wrapS = m.diffuse.wrapT = SCNWrapModeRepeat;
        m.diffuse.mipFilter = SCNFilterModeLinear;
        m.diffuse.maxAnisotropy = 1;
        m.diffuse.contentsTransform = SCNMatrix4MakeScale(12, 12, 1);
        scn_add(scene, [SCNPlane planeWithWidth:40 height:40], m, 0, -1, -10).eulerAngles = SCNVector3Make(-M_PI_2, 0, 0);
        return scn_eye(scene, 0, 0.5, 5);
    });
    scn_case(t, "texture.anisotropic", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(SCNLightingModelConstant, broad_image(1));

        m.diffuse.wrapS = m.diffuse.wrapT = SCNWrapModeMirror;
        m.diffuse.mipFilter = SCNFilterModeLinear;
        m.diffuse.maxAnisotropy = 8;
        m.diffuse.contentsTransform = SCNMatrix4MakeScale(10, 10, 1);
        scn_add(scene, [SCNPlane planeWithWidth:40 height:40], m, 0, -1, -10).eulerAngles = SCNVector3Make(-M_PI_2, 0, 0);
        return scn_eye(scene, 0, 0.5, 5);
    });
    /* (two more of the same floor, to tell what differs in "texture.anisotropic" apart: without the anisotropic
     * filter; and with it, seen from a little higher, so that the floor's far edge does not run through a row of
     * pixel centres, where which pixels an edge takes is the rasterizer's last bit) */
    scn_case(t, "texture.anisotropic_off", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(SCNLightingModelConstant, broad_image(1));

        m.diffuse.wrapS = m.diffuse.wrapT = SCNWrapModeMirror;
        m.diffuse.mipFilter = SCNFilterModeLinear;
        m.diffuse.maxAnisotropy = 1;
        m.diffuse.contentsTransform = SCNMatrix4MakeScale(10, 10, 1);
        scn_add(scene, [SCNPlane planeWithWidth:40 height:40], m, 0, -1, -10).eulerAngles = SCNVector3Make(-M_PI_2, 0, 0);
        return scn_eye(scene, 0, 0.5, 5);
    });
    scn_case(t, "texture.anisotropic_from_higher", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(SCNLightingModelConstant, broad_image(1));

        m.diffuse.wrapS = m.diffuse.wrapT = SCNWrapModeMirror;
        m.diffuse.mipFilter = SCNFilterModeLinear;
        m.diffuse.maxAnisotropy = 8;
        m.diffuse.contentsTransform = SCNMatrix4MakeScale(10, 10, 1);
        scn_add(scene, [SCNPlane planeWithWidth:40 height:40], m, 0, -1, -10).eulerAngles = SCNVector3Make(-M_PI_2, 0, 0);
        return scn_eye(scene, 0, 0.57, 5);
    });
    scn_case(t, "texture.normal_map", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(BLINN, rgb(0.7, 0.7, 0.7));

        m.normal.contents = broad_image(1);
        m.normal.intensity = 0.6;
        m.specular.contents = rgb(1, 1, 1);
        scn_add(scene, [SCNSphere sphereWithRadius:1.3], m, 0, 0, 0);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1200, 2, 3, 4);
        return scn_eye(scene, 0, 0, 5);
    });
    scn_case(t, "texture.pbr_maps", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(PBR, broad_image(0));

        m.metalness.contents = broad_image(2);
        m.roughness.contents = broad_image(3);
        m.ambientOcclusion.contents = broad_image(2);
        m.emission.contents = broad_image(1);
        m.emission.intensity = 0.2;
        scn_add(scene, [SCNBox boxWithWidth:2 height:2 length:2 chamferRadius:0.2], m, 0, 0, 0).eulerAngles = SCNVector3Make(0.5, 0.7, 0);
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1500, 2, 3, 4);
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 300, 0, 0, 0);
        return scn_eye(scene, 0, 0, 6);
    });
    scn_case(t, "texture.sky_box", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scene.background.contents = @[ broad_image(0), broad_image(1), broad_image(3), broad_image(0), broad_image(1), broad_image(2) ];
        scn_add(scene, [SCNSphere sphereWithRadius:0.8], scn_material(SCNLightingModelConstant, rgb(1, 1, 1)), 0, 0, 0);
        return scn_eye(scene, 2, 1.5, 4);
    });
    scn_case(t, "texture.picture_behind", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scene.background.contents = broad_image(0);
        scn_add(scene, [SCNPyramid pyramidWithWidth:1.5 height:1.5 length:1.5], scn_material(SCNLightingModelLambert, rgb(0.8, 0.8, 0.8)), 0, -0.5, 0)
            .eulerAngles = SCNVector3Make(0, 0.5, 0);
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 2, 3, 4);
        return scn_eye(scene, 0, 1, 5);
    });

    /* transparency */
    static const struct { const char *name; SCNBlendMode blend; SCNTransparencyMode mode; double alpha; } clear[] = {
        { "transparent.half", SCNBlendModeAlpha, SCNTransparencyModeAOne, 0.5 },
        { "transparent.single_layer", SCNBlendModeAlpha, SCNTransparencyModeSingleLayer, 0.4 },
        { "transparent.dual_layer", SCNBlendModeAlpha, SCNTransparencyModeDualLayer, 0.4 },
        { "transparent.add", SCNBlendModeAdd, SCNTransparencyModeAOne, 0.7 },
        { "transparent.subtract", SCNBlendModeSubtract, SCNTransparencyModeAOne, 0.7 },
        { "transparent.multiply", SCNBlendModeMultiply, SCNTransparencyModeAOne, 1.0 },
        { "transparent.screen", SCNBlendModeScreen, SCNTransparencyModeAOne, 0.8 },
        { "transparent.replace", SCNBlendModeReplace, SCNTransparencyModeAOne, 0.5 },
    };
    for (unsigned i = 0; i < sizeof(clear) / sizeof(clear[0]); i++) {
        scn_case(t, clear[i].name, ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
            SCNMaterial *m = scn_material(BLINN, rgb(0.9, 0.9, 0.2));

            scn_stage(scene, BLINN);
            m.transparency = clear[i].alpha;
            m.transparencyMode = clear[i].mode;
            m.blendMode = clear[i].blend;
            scn_add(scene, [SCNSphere sphereWithRadius:1.0], m, 0, 0.2, 1.5);
            scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 4);
            scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 200, 0, 0, 0);
            return scn_eye(scene, 0, 2, 6);
        });
    }
    scn_case(t, "transparent.three_sheets", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        static const double c[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } };

        scn_stage(scene, SCNLightingModelLambert);
        for (int i = 0; i < 3; i++) {
            SCNMaterial *m = scn_material(SCNLightingModelConstant, rgb(c[i][0], c[i][1], c[i][2]));

            m.transparency = 0.5;
            m.doubleSided = YES;
            m.writesToDepthBuffer = NO;
            scn_add(scene, [SCNPlane planeWithWidth:1.6 height:1.6], m, -0.5 + 0.5 * i, 0.3, 1.0 + 0.5 * i);
        }
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 1, 3, 4);
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "transparent.texture_with_holes", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *m = scn_material(SCNLightingModelLambert, rgb(0.9, 0.6, 0.2));

        scn_stage(scene, SCNLightingModelLambert);
        m.transparent.contents = broad_image(2);        /* (a soft disc: opaque in the middle) */
        m.transparencyMode = SCNTransparencyModeRGBZero;
        m.doubleSided = YES;
        scn_add(scene, [SCNPlane planeWithWidth:2.5 height:2.5], m, 0, 0.5, 1.5);
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 1, 3, 4);
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "transparent.node_opacity", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scn_stage(scene, BLINN);
        scene.rootNode.childNodes[1].opacity = 0.3;
        scene.rootNode.childNodes[3].opacity = 0.6;
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 4);
        return scn_eye(scene, 0, 2, 6);
    });

    /* many nodes */
    scn_case(t, "nodes.every_shape", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        NSArray<SCNGeometry *> *shapes = @[
            [SCNBox boxWithWidth:1 height:1 length:1 chamferRadius:0.15], [SCNSphere sphereWithRadius:0.6], [SCNCylinder cylinderWithRadius:0.5 height:1],
            [SCNCone coneWithTopRadius:0 bottomRadius:0.6 height:1],      [SCNTorus torusWithRingRadius:0.45 pipeRadius:0.18],
            [SCNCapsule capsuleWithCapRadius:0.35 height:1.2],            [SCNTube tubeWithInnerRadius:0.3 outerRadius:0.5 height:1],
            [SCNPyramid pyramidWithWidth:1 height:1 length:1],            [SCNPlane planeWithWidth:1 height:1],
        ];

        for (unsigned i = 0; i < shapes.count; i++) {
            SCNMaterial *m = scn_material(BLINN, rgb(0.3 + 0.2 * (i % 3), 0.9 - 0.1 * i, 0.2 + 0.09 * i));

            scn_add(scene, shapes[i], m, -1.6 + 1.6 * (i % 3), 1.6 - 1.6 * (i / 3), 0).eulerAngles = SCNVector3Make(0.4, 0.3 * i, 0);
        }
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1200, 2, 3, 6);
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 200, 0, 0, 0);
        return scn_eye(scene, 0, 0, 8);
    });
    scn_case(t, "nodes.hundred_boxes", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNBox *box = [SCNBox boxWithWidth:0.5 height:0.5 length:0.5 chamferRadius:0];

        box.materials = @[ scn_material(SCNLightingModelLambert, rgb(0.8, 0.7, 0.3)) ];
        for (int i = 0; i < 100; i++) {
            SCNNode *n = [SCNNode nodeWithGeometry:box];

            n.position = SCNVector3Make(-3.15 + 0.7 * (i % 10), -3.15 + 0.7 * (i / 10), -0.3 * ((i * 7) % 5));
            n.eulerAngles = SCNVector3Make(0.1 * (i % 7), 0.07 * i, 0);
            [scene.rootNode addChildNode:n];
        }
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 2, 3, 6);
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 200, 0, 0, 0);
        return scn_eye(scene, 0, 0, 11);
    });
    scn_case(t, "nodes.tree_of_transforms", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *parent = scene.rootNode;

        for (int i = 0; i < 6; i++) {
            SCNNode *n = [SCNNode nodeWithGeometry:[SCNBox boxWithWidth:1.2 height:0.3 length:0.3 chamferRadius:0]];

            n.geometry.materials = @[ scn_material(BLINN, rgb(1.0 - 0.15 * i, 0.3, 0.15 * i + 0.1)) ];
            n.position = SCNVector3Make(i ? 1.0 : -1.2, i ? 0.0 : -2.2, 0);
            n.eulerAngles = SCNVector3Make(0, 0, 0.5);
            n.scale = SCNVector3Make(0.9, 0.9, 0.9);
            n.pivot = SCNMatrix4MakeTranslation(-0.6, 0, 0);
            [parent addChildNode:n];
            parent = n;
        }
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1200, 0, 2, 5);
        return scn_eye(scene, 0, 0, 9);
    });
    scn_case(t, "nodes.hidden_and_ordered", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNMaterial *over = scn_material(SCNLightingModelConstant, rgb(1, 1, 0));

        scn_stage(scene, BLINN);
        scene.rootNode.childNodes[2].hidden = YES;
        over.readsFromDepthBuffer = NO;
        scn_add(scene, [SCNSphere sphereWithRadius:0.3], over, -1.3, -0.1, -2).renderingOrder = 10;     /* (behind the sphere, drawn over it) */
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 4);
        return scn_eye(scene, 0, 2, 6);
    });

    /* geometry of other kinds */
    scn_case(t, "geometry.text", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNText *text = [SCNText textWithString:@"Xe" extrusionDepth:6];
        SCNNode *n;

        text.font = [NSFont fontWithName:@"Helvetica-Bold" size:36] ?: [NSFont boldSystemFontOfSize:36];
        text.flatness = 0.3;
        n = scn_add(scene, text, scn_material(BLINN, rgb(0.9, 0.7, 0.2)), -2.1, -1.2, 0);
        n.scale = SCNVector3Make(0.08, 0.08, 0.08);
        n.eulerAngles = SCNVector3Make(0, 0.3, 0);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1200, 1, 3, 5);
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 200, 0, 0, 0);
        return scn_eye(scene, 0, 0, 6);
    });
    scn_case(t, "geometry.shape", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        NSBezierPath *star = [NSBezierPath bezierPath];

        for (int i = 0; i < 10; i++) {
            const double r = i & 1 ? 0.6 : 1.5, a = M_PI / 5 * i;
            const NSPoint p = NSMakePoint(r * sin(a), r * cos(a));

            if (i)
                [star lineToPoint:p];
            else
                [star moveToPoint:p];
        }
        [star closePath];
        scn_add(scene, [SCNShape shapeWithPath:star extrusionDepth:0.5], scn_material(BLINN, rgb(0.3, 0.8, 0.9)), 0, 0, 0).eulerAngles =
            SCNVector3Make(0.3, 0.6, 0);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1200, 1, 3, 5);
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 200, 0, 0, 0);
        return scn_eye(scene, 0, 0, 6);
    });
    static const struct { const char *name; SCNGeometryPrimitiveType kind; } grids[] = {
        { "geometry.own_triangles_with_colours", SCNGeometryPrimitiveTypeTriangles },
        { "geometry.own_lines", SCNGeometryPrimitiveTypeLine },
        { "geometry.own_points", SCNGeometryPrimitiveTypePoint },
    };
    for (unsigned i = 0; i < sizeof(grids) / sizeof(grids[0]); i++) {
        scn_case(t, grids[i].name, ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
            SCNGeometry *g = scn_grid(12, grids[i].kind, true, ^float(float x, float y) { return 0.3f * sinf(3 * x) * cosf(2 * y); });
            SCNMaterial *m = scn_material(grids[i].kind == SCNGeometryPrimitiveTypeTriangles ? SCNLightingModelLambert : SCNLightingModelConstant,
                                          rgb(1, 1, 1));

            m.doubleSided = YES;
            scn_add(scene, g, m, 0, 0, 0).eulerAngles = SCNVector3Make(-0.9, 0, 0.3);
            scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 1, 3, 5);
            scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 300, 0, 0, 0);
            return scn_eye(scene, 0, 0, 4);
        });
    }
    scn_case(t, "geometry.reflecting_floor", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNFloor *floor = [SCNFloor floor];

        floor.reflectivity = 0.5;
        floor.reflectionFalloffEnd = 0;
        floor.reflectionResolutionScaleFactor = 1.0;
        scn_add(scene, floor, scn_material(BLINN, rgb(0.3, 0.3, 0.35)), 0, -0.8, 0);
        scn_add(scene, [SCNSphere sphereWithRadius:0.7], scn_material(BLINN, rgb(0.9, 0.2, 0.2)), -0.9, 0, 0);
        scn_add(scene, [SCNBox boxWithWidth:1 height:1 length:1 chamferRadius:0], scn_material(BLINN, rgb(0.2, 0.7, 0.3)), 0.9, -0.2, 0).eulerAngles =
            SCNVector3Make(0, 0.6, 0);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1200, 1, 3, 4);
        return scn_eye(scene, 0, 1.2, 6);
    });
    scn_case(t, "geometry.morphed", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNGeometry *flat = scn_grid(12, SCNGeometryPrimitiveTypeTriangles, false, ^float(float x, float y) { return 0; });
        SCNGeometry *wave = scn_grid(12, SCNGeometryPrimitiveTypeTriangles, false, ^float(float x, float y) { return 0.5f * sinf(4 * x); });
        SCNGeometry *bowl = scn_grid(12, SCNGeometryPrimitiveTypeTriangles, false, ^float(float x, float y) { return 0.6f * (x * x + y * y); });
        SCNMaterial *m = scn_material(BLINN, rgb(0.8, 0.5, 0.9));
        SCNNode *n;

        m.doubleSided = YES;
        n = scn_add(scene, flat, m, 0, 0, 0);
        n.eulerAngles = SCNVector3Make(-1.0, 0, 0.2);
        n.morpher = [[SCNMorpher alloc] init];
        n.morpher.targets = @[ wave, bowl ];
        n.morpher.calculationMode = SCNMorpherCalculationModeNormalized;
        [n.morpher setWeight:0.6 forTargetAtIndex:0];
        [n.morpher setWeight:0.4 forTargetAtIndex:1];
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 1, 3, 5);
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 200, 0, 0, 0);
        return scn_eye(scene, 0, 0, 4);
    });
    scn_case(t, "geometry.skinned", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        enum { GN = 12, COUNT = (GN + 1) * (GN + 1) };
        SCNGeometry *strip = scn_grid(GN, SCNGeometryPrimitiveTypeTriangles, true, ^float(float x, float y) { return 0; });
        SCNNode *lower = [SCNNode node], *upper = [SCNNode node], *n;
        NSMutableData *weights = [NSMutableData dataWithLength:COUNT * 8], *indices = [NSMutableData dataWithLength:COUNT * 4];
        SCNMaterial *m = scn_material(SCNLightingModelLambert, rgb(1, 1, 1));

        for (unsigned j = 0; j <= GN; j++) {
            for (unsigned i = 0; i <= GN; i++) {
                const unsigned k = j * (GN + 1) + i;
                const float up = (float)j / GN;

                ((float *)weights.mutableBytes)[2 * k] = 1 - up, ((float *)weights.mutableBytes)[2 * k + 1] = up;
                ((uint16_t *)indices.mutableBytes)[2 * k] = 0, ((uint16_t *)indices.mutableBytes)[2 * k + 1] = 1;
            }
        }
        lower.position = SCNVector3Make(0, -1, 0);
        upper.position = SCNVector3Make(0, 0, 0);
        [scene.rootNode addChildNode:lower];
        [scene.rootNode addChildNode:upper];
        m.doubleSided = YES;
        n = scn_add(scene, strip, m, 0, 0, 0);
        n.skinner = [SCNSkinner skinnerWithBaseGeometry:strip bones:@[ lower, upper ]
                              boneInverseBindTransforms:@[ [NSValue valueWithSCNMatrix4:SCNMatrix4Invert(lower.transform)],
                                                           [NSValue valueWithSCNMatrix4:SCNMatrix4Invert(upper.transform)] ]
                                            boneWeights:[SCNGeometrySource geometrySourceWithData:weights semantic:SCNGeometrySourceSemanticBoneWeights
                                                                                      vectorCount:COUNT floatComponents:YES componentsPerVector:2
                                                                                bytesPerComponent:4 dataOffset:0 dataStride:8]
                                            boneIndices:[SCNGeometrySource geometrySourceWithData:indices semantic:SCNGeometrySourceSemanticBoneIndices
                                                                                      vectorCount:COUNT floatComponents:NO componentsPerVector:2
                                                                                bytesPerComponent:2 dataOffset:0 dataStride:4]];
        upper.eulerAngles = SCNVector3Make(0, 0, 0.9);          /* (the upper half bends over) */
        scn_light(scene, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 1, 3, 5);
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 300, 0, 0, 0);
        return scn_eye(scene, 0, 0, 4.5);
    });

    /* the camera's effects, fog, a multisampled pass */
    scn_case(t, "camera.orthographic", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *eye;

        scn_stage(scene, BLINN);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 4);
        eye = scn_eye(scene, 2, 3, 6);
        eye.camera.usesOrthographicProjection = YES;
        eye.camera.orthographicScale = 2.5;
        return eye;
    });
    scn_case(t, "camera.hdr_bloom", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *eye;

        scn_stage(scene, BLINN);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 3000, 1, 3, 4);
        eye = scn_eye(scene, 0, 2, 6);
        eye.camera.wantsHDR = YES, eye.camera.wantsExposureAdaptation = NO;
        eye.camera.bloomIntensity = 1.0, eye.camera.bloomThreshold = 0.6, eye.camera.bloomBlurRadius = 6;
        return eye;
    });
    scn_case(t, "camera.vignette_and_colour", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *eye;

        scn_stage(scene, BLINN);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 4);
        eye = scn_eye(scene, 0, 2, 6);
        eye.camera.wantsHDR = YES, eye.camera.wantsExposureAdaptation = NO;
        eye.camera.vignettingIntensity = 1.0, eye.camera.vignettingPower = 1.0;
        eye.camera.saturation = 0.3, eye.camera.contrast = 0.5, eye.camera.colorFringeStrength = 2.0;
        return eye;
    });
    scn_case(t, "camera.depth_of_field", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *eye;

        scn_stage(scene, BLINN);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 4);
        eye = scn_eye(scene, 0, 2, 6);
        eye.camera.wantsDepthOfField = YES, eye.camera.focusDistance = 3.0, eye.camera.fStop = 0.5, eye.camera.focalBlurSampleCount = 16;
        eye.camera.focalLength = 50;
        return eye;
    });
    scn_case(t, "camera.ambient_occlusion", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        SCNNode *eye;

        scn_stage(scene, SCNLightingModelLambert);
        scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 1000, 0, 0, 0);
        eye = scn_eye(scene, 0, 2, 6);
        eye.camera.screenSpaceAmbientOcclusionIntensity = 2.0, eye.camera.screenSpaceAmbientOcclusionRadius = 1.0;
        return eye;
    });
    scn_case(t, "camera.fog", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scn_stage(scene, BLINN);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 4);
        scene.fogStartDistance = 4, scene.fogEndDistance = 9, scene.fogDensityExponent = 1, scene.fogColor = rgb(0.7, 0.7, 0.8);
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "camera.multisampled", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        scn_stage(scene, BLINN);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 4);
        how[@"samples"] = @4;
        return scn_eye(scene, 0, 2, 6);
    });

    /* shaders of the program's own: modifiers at SceneKit's four entry points, a whole program, a technique */
    static NSString *const modifiers[4][2] = {
        { @"surface", @"#pragma arguments\nfloat stripes;\n#pragma body\n"
                       "float s = sin(_surface.diffuseTexcoord.x * stripes);\n_surface.diffuse.rgb *= 0.4 + 0.6 * step(0.0, s);\n" },
        { @"geometry", @"_geometry.position.xyz += _geometry.normal * 0.15 * sin(_geometry.position.y * 8.0);\n" },
        { @"fragment", @"_output.color.rgb = vec3(1.0) - _output.color.rgb;\n" },
        { @"lighting", @"float d = max(0.0, dot(_surface.normal, _light.direction));\nd = floor(d * 4.0) / 4.0;\n"
                        "_lightingContribution.diffuse += _light.intensity.rgb * d;\n" },
    };
    for (unsigned i = 0; i < 4; i++) {
        const char *name = i == 0 ? "shader.modifier_surface" : i == 1 ? "shader.modifier_geometry" : i == 2 ? "shader.modifier_fragment" :
                                                                                                              "shader.modifier_lighting";
        scn_case(t, name, ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
            NSArray<SCNShaderModifierEntryPoint> *points = @[ SCNShaderModifierEntryPointSurface, SCNShaderModifierEntryPointGeometry,
                                                              SCNShaderModifierEntryPointFragment, SCNShaderModifierEntryPointLightingModel ];
            SCNMaterial *m = scn_material(SCNLightingModelLambert, rgb(0.9, 0.6, 0.2));

            m.shaderModifiers = @{ points[i] : modifiers[i][1] };
            if (i == 0)
                [m setValue:@30.0 forKey:@"stripes"];
            scn_add(scene, [SCNSphere sphereWithRadius:1.2], m, 0, 0, 0);
            scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1200, 2, 3, 4);
            scn_light(scene, SCNLightTypeAmbient, rgb(1, 1, 1), 150, 0, 0, 0);
            return scn_eye(scene, 0, 0, 5);
        });
    }
    scn_case(t, "shader.program", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        NSError *error = nil;
        id<MTLLibrary> lib = [t->dev newLibraryWithSource:g_scn_source options:nil error:&error];
        SCNProgram *program = [SCNProgram program];
        SCNMaterial *m = [SCNMaterial material];

        if (!lib) {
            how[@"why"] = [NSString stringWithFormat:@"the program's library does not compile: %@", error.localizedDescription];
            return nil;
        }
        program.library = lib;
        program.vertexFunctionName = @"prog_vs";
        program.fragmentFunctionName = @"prog_fs";
        m.program = program;
        [m setValue:[SCNMaterialProperty materialPropertyWithContents:broad_image(0)] forKey:@"picture"];
        scn_add(scene, [SCNBox boxWithWidth:2 height:2 length:2 chamferRadius:0], m, 0, 0, 0).eulerAngles = SCNVector3Make(0.5, 0.7, 0);
        return scn_eye(scene, 0, 0, 6);
    });
    scn_case(t, "shader.technique", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        id<MTLLibrary> lib = [t->dev newLibraryWithSource:g_scn_source options:nil error:NULL];
        SCNTechnique *technique = [SCNTechnique techniqueWithDictionary:@{
            @"passes" : @{ @"turn" : @{ @"draw" : @"DRAW_QUAD", @"metalVertexShader" : @"tech_vs", @"metalFragmentShader" : @"tech_fs",
                                        @"inputs" : @{ @"colorSampler" : @"COLOR" }, @"outputs" : @{ @"color" : @"COLOR" } } },
            @"sequence" : @[ @"turn" ],
            @"symbols" : @{},
        }];

        if (!lib || !technique) {
            how[@"why"] = lib ? @"SceneKit makes no technique of the description" : @"the technique's library does not compile";
            return nil;
        }
        technique.library = lib;
        how[@"technique"] = technique;
        scn_stage(scene, BLINN);
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 4);
        return scn_eye(scene, 0, 2, 6);
    });
    scn_case(t, "shader.node_filter", ^SCNNode *(SCNScene *scene, NSMutableDictionary *how) {
        CIFilter *f = [CIFilter filterWithName:@"CIColorInvert"];

        scn_stage(scene, BLINN);
        [f setDefaults];
        scene.rootNode.childNodes[2].filters = @[ f ];          /* (the box, through Core Image) */
        how[@"unprepared"] = @YES;      /* (preparing a scene with a filtered node ends the process, on Apple's device) */
        scn_light(scene, SCNLightTypeOmni, rgb(1, 1, 1), 1000, 1, 3, 4);
        return scn_eye(scene, 0, 2, 6);
    });

    CHECK(g_ran - ran0 > 0, "scenekit: %u scenes were drawn by SceneKit on the device (%u were not run, %u failed)", g_ran - ran0, g_not_run - not0,
          g_failed_cases - failed0);
    return true;
}

/* --- SpriteKit ---------------------------------------------------------------------------------------------------- */

enum { KN = 96 };       /* the scenes are KN x KN points and pixels */

static SKTexture *sk_texture(int which)
{
    CGImageRef cg = broad_cgimage(which, BN);
    SKTexture *tex = [SKTexture textureWithCGImage:cg];

    CGImageRelease(cg);
    return tex;
}

static SKColor *sk_rgb(double r, double g, double b, double a)
{
    return [SKColor colorWithSRGBRed:r green:g blue:b alpha:a];
}

static SKSpriteNode *sk_sprite(SKNode *parent, SKTexture *tex, SKColor *colour, double x, double y, double w, double h)
{
    SKSpriteNode *s = tex ? [SKSpriteNode spriteNodeWithTexture:tex size:CGSizeMake(w, h)] : [SKSpriteNode spriteNodeWithColor:colour size:CGSizeMake(w, h)];

    s.position = CGPointMake(x, y);
    [parent addChild:s];
    return s;
}

/*
 * Draws the scene after `frames` steps of a sixtieth of a second (what actions move has then moved by a known
 * amount). how: @"encoder" draws through an encoder of the program's own; @"emitter" and @"advance" an emitter and
 * the seconds its particles are moved on by.
 */
static NSData *sk_render(struct amt *t, SKScene *scene, NSDictionary *how, NSString **why)
{
    SKRenderer *renderer = [SKRenderer rendererWithDevice:t->dev];
    id<MTLTexture> target = broad_target(t, MTLPixelFormatBGRA8Unorm, KN);
    /* (depth and stencil with the pass, as a view of SpriteKit's own has them: shapes and crop nodes are drawn into
     * the stencil first, and without one a device that is not Apple's gets their whole rectangles) */
    id<MTLTexture> ds = amt_texture2d(t, MTLPixelFormatDepth32Float_Stencil8, KN, KN, MTLTextureUsageRenderTarget);
    const int frames = [how[@"frames"] intValue];
    id<MTLCommandBuffer> cb = [t->queue commandBuffer];
    MTLRenderPassDescriptor *pass = amt_pass(target, 0, 0, 0, 1);

    pass.depthAttachment.texture = ds;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionDontCare;
    pass.depthAttachment.clearDepth = 1.0;
    pass.stencilAttachment.texture = ds;
    pass.stencilAttachment.loadAction = MTLLoadActionClear;
    pass.stencilAttachment.storeAction = MTLStoreActionDontCare;
    pass.stencilAttachment.clearStencil = 0;
    if (!renderer || !target || !ds) {
        *why = renderer ? @"no texture to draw into" : @"SpriteKit gives no renderer on the device";
        return nil;
    }
    renderer.scene = scene;
    /* (from a time that is not nothing: SpriteKit takes a time of 0 for "no time yet" and moves nothing) */
    for (int i = 0; i <= frames; i++)
        [renderer updateAtTime:100.0 + i / 60.0];
    /* (an SKRenderer's updates do not move an emitter's particles, on Apple's device either: the emitter is told
     * how much time has passed, after the scene's first update; told before it, what it emits differs from run to
     * run) */
    if (how[@"emitter"])
        [(SKEmitterNode *)how[@"emitter"] advanceSimulationTime:[how[@"advance"] doubleValue]];
    if (how[@"encoder"]) {
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];

        [renderer renderWithViewport:CGRectMake(0, 0, KN, KN) renderCommandEncoder:enc renderPassDescriptor:pass commandQueue:t->queue];
        [enc endEncoding];
    } else {
        [renderer renderWithViewport:CGRectMake(0, 0, KN, KN) commandBuffer:cb renderPassDescriptor:pass];
    }
    if ((*why = broad_commit(cb)))
        return nil;
    return amt_read(t, target, 0, 0, 4, "spritekit");
}

typedef void (^sk_build)(SKScene *scene, NSMutableDictionary *how);

/* The tolerance of a scene: colours are blended in 8 bits a channel, once or a few times over. */
enum { SK_TOL = 2 };

static void sk_case(struct amt *t, const char *name, sk_build build)
{
    broad_case(t, "spritekit", name, 'P', SK_TOL, ^NSData *(NSString **why) {
        SKScene *scene = [SKScene sceneWithSize:CGSizeMake(KN, KN)];
        NSMutableDictionary *how = [NSMutableDictionary dictionary];

        scene.backgroundColor = sk_rgb(0.1, 0.1, 0.25, 1);
        build(scene, how);
        if (how[@"why"]) {
            *why = how[@"why"];
            return nil;
        }
        return sk_render(t, scene, how, why);
    });
}

static bool broad_spritekit(struct amt *t)
{
    const unsigned ran0 = g_ran, not0 = g_not_run, failed0 = g_failed_cases;

    printf("       spritekit: the main display's scale is %g here (%lu screens)\n", (double)[NSScreen mainScreen].backingScaleFactor,
           (unsigned long)[NSScreen screens].count);

    /* sprites */
    sk_case(t, "sprite.textured", ^(SKScene *scene, NSMutableDictionary *how) {
        SKTexture *near = sk_texture(0);

        /* (nearest texel, and the sprite a third of a pixel off the grid: no pixel's centre then lies on the line
         * between two texels, where which of the two is nearest is a matter of the last bit) */
        near.filteringMode = SKTextureFilteringNearest;
        sk_sprite(scene, near, nil, 28.3, 66.3, 48, 48);
        sk_sprite(scene, sk_texture(1), nil, 68, 30, 40, 40).zRotation = 0.5;
        sk_sprite(scene, sk_texture(0), nil, 76, 76, 24, 16).alpha = 0.6;
    });
    sk_case(t, "sprite.tinted", ^(SKScene *scene, NSMutableDictionary *how) {
        for (int i = 0; i < 4; i++) {
            SKSpriteNode *s = sk_sprite(scene, sk_texture(3), nil, 24 + 48 * (i & 1), 24 + 48 * (i >> 1), 40, 40);

            s.color = sk_rgb(i == 0, i == 1, i == 2, 1);
            s.colorBlendFactor = 0.25 + 0.25 * i;
        }
    });
    sk_case(t, "sprite.part_of_a_texture", ^(SKScene *scene, NSMutableDictionary *how) {
        SKTexture *whole = sk_texture(0), *part = [SKTexture textureWithRect:CGRectMake(0.25, 0.25, 0.5, 0.25) inTexture:whole];
        SKSpriteNode *nine;

        /* (32 x 16 texels on 96 x 48 pixels: three pixels a texel, their centres never between two texels) */
        part.filteringMode = SKTextureFilteringNearest;
        sk_sprite(scene, part, nil, 48, 70, 96, 48);
        nine = sk_sprite(scene, sk_texture(1), nil, 48, 26, 88, 40);
        nine.centerRect = CGRectMake(0.25, 0.25, 0.5, 0.5);     /* (the corners keep their size, the middle stretches) */
    });
    sk_case(t, "sprite.hundred", ^(SKScene *scene, NSMutableDictionary *how) {
        SKTexture *a = sk_texture(0), *b = sk_texture(1);

        for (int i = 0; i < 100; i++) {
            SKSpriteNode *s = sk_sprite(scene, i & 1 ? a : b, nil, 6 + 9.3 * (i % 10), 6 + 9.3 * (i / 10), 8, 8);

            s.zRotation = 0.1 * i;
            s.alpha = 0.5 + 0.005 * i;
        }
    });
    sk_case(t, "sprite.order_and_anchor", ^(SKScene *scene, NSMutableDictionary *how) {
        static const double c[4][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { 1, 1, 0 } };

        for (int i = 0; i < 4; i++) {
            SKSpriteNode *s = sk_sprite(scene, nil, sk_rgb(c[i][0], c[i][1], c[i][2], 1), 30 + 12 * i, 30 + 12 * i, 36, 36);

            s.zPosition = (i * 3) % 4;                           /* (not the order they were added in) */
            s.anchorPoint = CGPointMake(0.25 * i, 0.5);
        }
    });
    sk_case(t, "sprite.tree_with_alpha", ^(SKScene *scene, NSMutableDictionary *how) {
        SKNode *group = [SKNode node];

        group.position = CGPointMake(48, 48);
        group.zRotation = 0.3;
        group.alpha = 0.5;
        [group setScale:1.2];
        [scene addChild:group];
        sk_sprite(scene, sk_texture(1), nil, 48, 48, 96, 96).zPosition = -1;
        sk_sprite(group, sk_texture(0), nil, -14, 0, 30, 30);
        sk_sprite(group, nil, sk_rgb(1, 1, 1, 1), 16, 4, 24, 40).alpha = 0.5;
    });
    sk_case(t, "sprite.warped", ^(SKScene *scene, NSMutableDictionary *how) {
        SKSpriteNode *s = sk_sprite(scene, sk_texture(0), nil, 48, 48, 80, 80);
        vector_float2 from[9], to[9];

        for (int i = 0; i < 9; i++) {
            from[i] = simd_make_float2((i % 3) / 2.0f, (i / 3) / 2.0f);
            to[i] = from[i];
        }
        to[4] = simd_make_float2(0.7f, 0.35f);                   /* (the middle pulled aside) */
        to[8] = simd_make_float2(0.9f, 0.8f);
        s.warpGeometry = [SKWarpGeometryGrid gridWithColumns:2 rows:2 sourcePositions:from destPositions:to];
        s.subdivisionLevels = 3;
    });
    sk_case(t, "sprite.through_own_encoder", ^(SKScene *scene, NSMutableDictionary *how) {
        sk_sprite(scene, sk_texture(0), nil, 36, 36, 56, 56);
        sk_sprite(scene, nil, sk_rgb(1, 0.5, 0, 0.7), 60, 60, 40, 40);
        how[@"encoder"] = @YES;
    });

    /* blend modes */
    static const struct { const char *name; SKBlendMode mode; } blends[] = {
        { "blend.alpha", SKBlendModeAlpha },       { "blend.add", SKBlendModeAdd },             { "blend.subtract", SKBlendModeSubtract },
        { "blend.multiply", SKBlendModeMultiply }, { "blend.multiply_x2", SKBlendModeMultiplyX2 }, { "blend.screen", SKBlendModeScreen },
        { "blend.replace", SKBlendModeReplace },   { "blend.multiply_alpha", SKBlendModeMultiplyAlpha },
    };
    for (unsigned i = 0; i < sizeof(blends) / sizeof(blends[0]); i++) {
        sk_case(t, blends[i].name, ^(SKScene *scene, NSMutableDictionary *how) {
            SKSpriteNode *over;

            sk_sprite(scene, sk_texture(0), nil, 48, 48, 80, 80);
            over = sk_sprite(scene, sk_texture(1), nil, 56, 56, 64, 64);
            over.alpha = 0.7;
            over.blendMode = blends[i].mode;
        });
    }

    /* shaders of the program's own (SpriteKit's dialect; it makes a Metal shader of them) */
    sk_case(t, "shader.on_a_sprite", ^(SKScene *scene, NSMutableDictionary *how) {
        SKSpriteNode *s = sk_sprite(scene, sk_texture(0), nil, 48, 48, 88, 88);

        s.shader = [SKShader shaderWithSource:@"void main() {\n"
                                               "    vec4 c = texture2D(u_texture, v_tex_coord);\n"
                                               "    float s = step(0.5, fract(v_tex_coord.x * u_stripes));\n"
                                               "    gl_FragColor = vec4(mix(c.rgb, u_tint.rgb, s * 0.6), 1.0);\n"
                                               "}\n"
                                     uniforms:@[ [SKUniform uniformWithName:@"u_stripes" float:6.0f],
                                                 [SKUniform uniformWithName:@"u_tint" vectorFloat4:simd_make_float4(1, 1, 0, 1)] ]];
    });
    sk_case(t, "shader.with_attributes", ^(SKScene *scene, NSMutableDictionary *how) {
        SKShader *shader = [SKShader shaderWithSource:@"void main() {\n"
                                                       "    vec4 c = texture2D(u_texture, v_tex_coord);\n"
                                                       "    gl_FragColor = vec4(c.rgb * a_gain + a_shift.rgb, 1.0);\n"
                                                       "}\n"];

        shader.attributes = @[ [SKAttribute attributeWithName:@"a_gain" type:SKAttributeTypeFloat],
                               [SKAttribute attributeWithName:@"a_shift" type:SKAttributeTypeVectorFloat4] ];
        for (int i = 0; i < 4; i++) {
            SKSpriteNode *s = sk_sprite(scene, sk_texture(i & 1), nil, 26 + 44 * (i & 1), 26 + 44 * (i >> 1), 40, 40);

            s.shader = shader;
            [s setValue:[SKAttributeValue valueWithFloat:0.4f + 0.2f * i] forAttributeNamed:@"a_gain"];
            [s setValue:[SKAttributeValue valueWithVectorFloat4:simd_make_float4(0.1f * i, 0, 0.3f - 0.1f * i, 0)] forAttributeNamed:@"a_shift"];
        }
    });
    sk_case(t, "shader.with_a_second_texture", ^(SKScene *scene, NSMutableDictionary *how) {
        SKSpriteNode *s = sk_sprite(scene, sk_texture(0), nil, 48, 48, 88, 88);

        s.shader = [SKShader shaderWithSource:@"void main() {\n"
                                               "    vec4 a = texture2D(u_texture, v_tex_coord);\n"
                                               "    vec4 b = texture2D(u_other, v_tex_coord.yx);\n"
                                               "    gl_FragColor = vec4(mix(a.rgb, b.rgb, smoothstep(0.3, 0.7, v_tex_coord.y)), 1.0);\n"
                                               "}\n"
                                     uniforms:@[ [SKUniform uniformWithName:@"u_other" texture:sk_texture(1)] ]];
    });
    sk_case(t, "shader.on_a_shape", ^(SKScene *scene, NSMutableDictionary *how) {
        SKShapeNode *shape = [SKShapeNode shapeNodeWithCircleOfRadius:38];

        shape.position = CGPointMake(48, 48);
        shape.lineWidth = 0;
        shape.fillColor = sk_rgb(1, 1, 1, 1);
        shape.fillShader = [SKShader shaderWithSource:@"void main() {\n"
                                                       "    float r = length(v_tex_coord - vec2(0.5));\n"
                                                       "    gl_FragColor = vec4(v_tex_coord.x, step(0.25, r), v_tex_coord.y, 1.0);\n"
                                                       "}\n"];
        [scene addChild:shape];
    });

    /* particles: every range nothing, so that each is born and moves as the one before */
    sk_case(t, "particles.stream", ^(SKScene *scene, NSMutableDictionary *how) {
        SKEmitterNode *e = [SKEmitterNode node];

        e.position = CGPointMake(14, 14);
        e.particleBirthRate = 12, e.particleLifetime = 2, e.particleLifetimeRange = 0;
        e.particlePositionRange = CGVectorMake(0, 0);
        e.emissionAngle = 1.0, e.emissionAngleRange = 0;
        e.particleSpeed = 50, e.particleSpeedRange = 0;
        e.yAcceleration = -18;
        e.particleSize = CGSizeMake(10, 10);
        e.particleScale = 1, e.particleScaleRange = 0, e.particleScaleSpeed = -0.3;
        e.particleAlpha = 1, e.particleAlphaRange = 0, e.particleAlphaSpeed = -0.3;
        e.particleRotation = 0, e.particleRotationRange = 0, e.particleRotationSpeed = 1.5;
        e.particleColor = sk_rgb(1, 0.8, 0.2, 1), e.particleColorBlendFactor = 1;
        e.particleColorAlphaRange = e.particleColorRedRange = e.particleColorGreenRange = e.particleColorBlueRange = 0;
        e.particleBlendMode = SKBlendModeAlpha;
        [scene addChild:e];
        how[@"emitter"] = e, how[@"advance"] = @1.5;
    });
    sk_case(t, "particles.textured_added", ^(SKScene *scene, NSMutableDictionary *how) {
        SKEmitterNode *e = [SKEmitterNode node];

        e.position = CGPointMake(48, 10);
        e.particleTexture = sk_texture(2);
        e.particleBirthRate = 8, e.particleLifetime = 3, e.particleLifetimeRange = 0;
        e.particlePositionRange = CGVectorMake(0, 0);
        e.emissionAngle = M_PI_2, e.emissionAngleRange = 0;
        e.particleSpeed = 28, e.particleSpeedRange = 0;
        e.xAcceleration = 6;
        e.particleSize = CGSizeMake(24, 24);
        e.particleScale = 0.5, e.particleScaleRange = 0, e.particleScaleSpeed = 0.3;
        e.particleAlpha = 0.8, e.particleAlphaRange = 0, e.particleAlphaSpeed = -0.25;
        e.particleRotationRange = 0;
        e.particleColorSequence = [[SKKeyframeSequence alloc] initWithKeyframeValues:@[ sk_rgb(1, 1, 0.4, 1), sk_rgb(1, 0.3, 0.1, 1), sk_rgb(0.3, 0.1, 0.5, 1) ]
                                                                               times:@[ @0.0, @0.5, @1.0 ]];
        e.particleColorBlendFactor = 1;
        e.particleBlendMode = SKBlendModeAdd;
        [scene addChild:e];
        how[@"emitter"] = e, how[@"advance"] = @2.0;
    });
    sk_case(t, "particles.over_a_picture", ^(SKScene *scene, NSMutableDictionary *how) {
        SKEmitterNode *e = [SKEmitterNode node];

        e.position = CGPointMake(80, 80);
        e.particleBirthRate = 10, e.particleLifetime = 2.5, e.particleLifetimeRange = 0;
        e.numParticlesToEmit = 20;
        e.particlePositionRange = CGVectorMake(0, 0);
        e.emissionAngle = 3.6, e.emissionAngleRange = 0;
        e.particleSpeed = 36, e.particleSpeedRange = 0;
        e.particleSize = CGSizeMake(8, 14);
        e.particleScaleRange = 0, e.particleAlphaRange = 0, e.particleRotationRange = 0;
        e.particleZPosition = 1;
        e.particleColor = sk_rgb(0.3, 1, 0.6, 1), e.particleColorBlendFactor = 1;
        e.particleBlendMode = SKBlendModeScreen;
        [scene addChild:e];
        sk_sprite(scene, sk_texture(1), nil, 48, 48, 96, 96).zPosition = -1;
        how[@"emitter"] = e, how[@"advance"] = @2.0, how[@"frames"] = @2;
    });

    /* text */
    sk_case(t, "text.label", ^(SKScene *scene, NSMutableDictionary *how) {
        SKLabelNode *a = [SKLabelNode labelNodeWithFontNamed:@"Helvetica-Bold"], *b = [SKLabelNode labelNodeWithFontNamed:@"Times-Roman"];

        a.text = @"ArcXe", a.fontSize = 26, a.fontColor = sk_rgb(1, 0.9, 0.3, 1), a.position = CGPointMake(48, 56);
        b.text = @"A750 15", b.fontSize = 18, b.fontColor = sk_rgb(0.5, 1, 1, 1), b.position = CGPointMake(48, 22), b.zRotation = 0.15;
        [scene addChild:a];
        [scene addChild:b];
    });
    sk_case(t, "text.lines_and_attributes", ^(SKScene *scene, NSMutableDictionary *how) {
        SKLabelNode *a = [SKLabelNode node];
        NSMutableAttributedString *s = [[NSMutableAttributedString alloc]
            initWithString:@"one two three four five"
                attributes:@{ NSFontAttributeName : [NSFont fontWithName:@"Helvetica" size:15] ?: [NSFont systemFontOfSize:15],
                              NSForegroundColorAttributeName : sk_rgb(1, 1, 1, 1) }];

        [s addAttribute:NSForegroundColorAttributeName value:sk_rgb(1, 0.3, 0.3, 1) range:NSMakeRange(4, 3)];
        [s addAttribute:NSFontAttributeName value:[NSFont fontWithName:@"Helvetica-Bold" size:19] ?: [NSFont boldSystemFontOfSize:19] range:NSMakeRange(8, 5)];
        a.attributedText = s;
        a.numberOfLines = 0;
        a.preferredMaxLayoutWidth = 84;
        a.verticalAlignmentMode = SKLabelVerticalAlignmentModeCenter;
        a.position = CGPointMake(48, 48);
        [scene addChild:a];
    });

    /* effect nodes: what is under them drawn into a picture first, then filtered or shaded */
    sk_case(t, "effect.blurred", ^(SKScene *scene, NSMutableDictionary *how) {
        SKEffectNode *effect = [SKEffectNode node];
        CIFilter *blur = [CIFilter filterWithName:@"CIGaussianBlur"];

        [blur setDefaults];
        [blur setValue:@3.0 forKey:kCIInputRadiusKey];
        effect.filter = blur;
        effect.shouldEnableEffects = YES;
        [scene addChild:effect];
        sk_sprite(effect, sk_texture(0), nil, 40, 52, 48, 48);
        sk_sprite(effect, nil, sk_rgb(1, 1, 1, 1), 66, 30, 24, 24).zRotation = 0.4;
        sk_sprite(scene, nil, sk_rgb(1, 0, 0, 1), 84, 84, 14, 14);      /* (not under the effect: sharp) */
    });
    sk_case(t, "effect.colours_turned", ^(SKScene *scene, NSMutableDictionary *how) {
        SKEffectNode *effect = [SKEffectNode node];
        CIFilter *hue = [CIFilter filterWithName:@"CIHueAdjust"];

        [hue setDefaults];
        [hue setValue:@2.0 forKey:kCIInputAngleKey];
        effect.filter = hue;
        effect.shouldEnableEffects = YES;
        effect.shouldRasterize = YES;
        [scene addChild:effect];
        sk_sprite(effect, sk_texture(0), nil, 48, 48, 72, 72);
    });
    sk_case(t, "effect.shaded", ^(SKScene *scene, NSMutableDictionary *how) {
        SKEffectNode *effect = [SKEffectNode node];

        effect.shouldEnableEffects = YES;
        effect.shader = [SKShader shaderWithSource:@"void main() {\n"
                                                    "    vec2 uv = v_tex_coord + vec2(0.03 * sin(v_tex_coord.y * 30.0), 0.0);\n"
                                                    "    gl_FragColor = texture2D(u_texture, uv);\n"
                                                    "}\n"];
        [scene addChild:effect];
        sk_sprite(effect, sk_texture(1), nil, 48, 48, 64, 64);
        sk_sprite(effect, nil, sk_rgb(1, 1, 1, 1), 48, 48, 20, 70);
    });
    sk_case(t, "effect.cropped", ^(SKScene *scene, NSMutableDictionary *how) {
        SKCropNode *crop = [SKCropNode node];
        SKShapeNode *mask = [SKShapeNode shapeNodeWithCircleOfRadius:30];

        mask.fillColor = sk_rgb(1, 1, 1, 1);
        mask.lineWidth = 0;
        mask.position = CGPointMake(48, 48);
        crop.maskNode = mask;
        [scene addChild:crop];
        sk_sprite(crop, sk_texture(0), nil, 48, 48, 90, 90);
    });
    sk_case(t, "effect.cropped_by_a_sprite", ^(SKScene *scene, NSMutableDictionary *how) {
        SKCropNode *crop = [SKCropNode node];
        SKSpriteNode *mask = [SKSpriteNode spriteNodeWithColor:sk_rgb(1, 1, 1, 1) size:CGSizeMake(50, 30)];

        mask.position = CGPointMake(48, 48);
        mask.zRotation = 0.5;
        crop.maskNode = mask;
        [scene addChild:crop];
        sk_sprite(crop, sk_texture(1), nil, 48, 48, 90, 90);
    });

    /* shapes */
    sk_case(t, "shape.filled_and_stroked", ^(SKScene *scene, NSMutableDictionary *how) {
        SKShapeNode *circle = [SKShapeNode shapeNodeWithCircleOfRadius:18];
        SKShapeNode *box = [SKShapeNode shapeNodeWithRect:CGRectMake(-22, -14, 44, 28) cornerRadius:8];
        SKShapeNode *ellipse = [SKShapeNode shapeNodeWithEllipseOfSize:CGSizeMake(60, 20)];

        circle.position = CGPointMake(26, 68), circle.fillColor = sk_rgb(0.9, 0.2, 0.2, 1), circle.strokeColor = sk_rgb(1, 1, 1, 1), circle.lineWidth = 3;
        box.position = CGPointMake(64, 62), box.fillColor = sk_rgb(0.2, 0.8, 0.3, 0.8), box.strokeColor = sk_rgb(1, 1, 0, 1), box.lineWidth = 2;
        ellipse.position = CGPointMake(48, 22), ellipse.fillColor = sk_rgb(0.2, 0.4, 1, 1), ellipse.lineWidth = 0;
        /* (edges not smoothed: how wide SpriteKit makes a smoothed edge goes by the scale of the machine's display, not
         * by the device; the case "shape.smoothed_edges" has them, and says so) */
        circle.antialiased = box.antialiased = ellipse.antialiased = NO;
        [scene addChild:circle];
        [scene addChild:box];
        [scene addChild:ellipse];
    });
    sk_case(t, "shape.smoothed_edges", ^(SKScene *scene, NSMutableDictionary *how) {
        SKShapeNode *circle = [SKShapeNode shapeNodeWithCircleOfRadius:30];

        circle.position = CGPointMake(48, 48), circle.fillColor = sk_rgb(0.9, 0.2, 0.2, 1), circle.strokeColor = sk_rgb(1, 1, 1, 1), circle.lineWidth = 4;
        circle.antialiased = YES;
        [scene addChild:circle];
    });
    sk_case(t, "shape.path_with_glow", ^(SKScene *scene, NSMutableDictionary *how) {
        CGMutablePathRef star = CGPathCreateMutable();
        SKShapeNode *shape;

        for (int i = 0; i < 10; i++) {
            const double r = i & 1 ? 14 : 36, a = M_PI / 5 * i;

            if (i)
                CGPathAddLineToPoint(star, NULL, r * sin(a), r * cos(a));
            else
                CGPathMoveToPoint(star, NULL, r * sin(a), r * cos(a));
        }
        CGPathCloseSubpath(star);
        shape = [SKShapeNode shapeNodeWithPath:star];
        CGPathRelease(star);
        shape.position = CGPointMake(48, 46);
        shape.fillColor = sk_rgb(0.9, 0.7, 0.1, 1), shape.strokeColor = sk_rgb(1, 1, 1, 1);
        shape.lineWidth = 2, shape.glowWidth = 3, shape.lineJoin = kCGLineJoinRound, shape.antialiased = NO;
        [scene addChild:shape];
    });
    sk_case(t, "shape.lines_not_smoothed", ^(SKScene *scene, NSMutableDictionary *how) {
        CGPoint pts[6] = { { 8, 10 }, { 30, 80 }, { 48, 20 }, { 66, 86 }, { 88, 12 }, { 50, 50 } };
        SKShapeNode *line = [SKShapeNode shapeNodeWithPoints:pts count:6], *curve = [SKShapeNode shapeNodeWithSplinePoints:pts count:5];

        line.strokeColor = sk_rgb(1, 1, 1, 1), line.lineWidth = 4, line.antialiased = NO, line.lineCap = kCGLineCapSquare;
        curve.strokeColor = sk_rgb(1, 0.4, 0.4, 1), curve.lineWidth = 2, curve.antialiased = NO;
        [scene addChild:line];
        [scene addChild:curve];
    });

    /* light on sprites, with the shadows they cast */
    sk_case(t, "light.on_sprites", ^(SKScene *scene, NSMutableDictionary *how) {
        SKLightNode *light = [SKLightNode node];
        SKSpriteNode *ground = sk_sprite(scene, sk_texture(0), nil, 48, 48, 96, 96);

        ground.lightingBitMask = 1;
        ground.zPosition = -1;
        light.position = CGPointMake(30, 66);
        light.categoryBitMask = 1;
        light.lightColor = sk_rgb(1, 1, 0.8, 1), light.ambientColor = sk_rgb(0.15, 0.15, 0.3, 1), light.falloff = 1.5;
        [scene addChild:light];
    });
    sk_case(t, "light.with_normals_and_shadows", ^(SKScene *scene, NSMutableDictionary *how) {
        SKLightNode *light = [SKLightNode node];
        SKTexture *tex = sk_texture(1);
        SKSpriteNode *ground = sk_sprite(scene, tex, nil, 48, 48, 96, 96), *post = sk_sprite(scene, nil, sk_rgb(0.9, 0.9, 0.9, 1), 56, 44, 14, 14);

        ground.normalTexture = [tex textureByGeneratingNormalMapWithSmoothness:0.4 contrast:2.0];
        ground.lightingBitMask = 1, ground.shadowedBitMask = 1;
        ground.zPosition = -1;
        post.lightingBitMask = 1, post.shadowCastBitMask = 1;
        light.position = CGPointMake(22, 74);
        light.categoryBitMask = 1;
        light.lightColor = sk_rgb(1, 1, 1, 1), light.ambientColor = sk_rgb(0.2, 0.2, 0.2, 1), light.shadowColor = sk_rgb(0, 0, 0, 0.7), light.falloff = 1;
        [scene addChild:light];
    });

    /* what is laid out or turned by nodes of its own */
    sk_case(t, "layout.tile_map", ^(SKScene *scene, NSMutableDictionary *how) {
        SKTileGroup *a = [SKTileGroup tileGroupWithTileDefinition:[SKTileDefinition tileDefinitionWithTexture:sk_texture(0) size:CGSizeMake(16, 16)]];
        SKTileGroup *b = [SKTileGroup tileGroupWithTileDefinition:[SKTileDefinition tileDefinitionWithTexture:sk_texture(1) size:CGSizeMake(16, 16)]];
        SKTileSet *set = [SKTileSet tileSetWithTileGroups:@[ a, b ]];
        SKTileMapNode *map = [SKTileMapNode tileMapNodeWithTileSet:set columns:6 rows:6 tileSize:CGSizeMake(16, 16)];

        for (int i = 0; i < 36; i++)
            if (i % 5 != 2)
                [map setTileGroup:(i * 7 / 3) & 1 ? a : b forColumn:i % 6 row:i / 6];
        map.position = CGPointMake(48, 48);
        [scene addChild:map];
    });
    sk_case(t, "layout.camera", ^(SKScene *scene, NSMutableDictionary *how) {
        SKCameraNode *camera = [SKCameraNode node];

        sk_sprite(scene, sk_texture(0), nil, 48, 48, 64, 64);
        sk_sprite(scene, nil, sk_rgb(1, 0, 0, 1), 20, 20, 16, 16);
        camera.position = CGPointMake(40, 44);
        camera.zRotation = 0.4;
        [camera setScale:0.75];
        [scene addChild:camera];
        scene.camera = camera;
    });
    sk_case(t, "layout.turned_in_space", ^(SKScene *scene, NSMutableDictionary *how) {
        SKTransformNode *turn = [SKTransformNode node];

        turn.position = CGPointMake(48, 48);
        turn.xRotation = 0.7, turn.yRotation = 0.4;
        [scene addChild:turn];
        sk_sprite(turn, sk_texture(0), nil, 0, 0, 70, 70);
    });
    sk_case(t, "layout.scene_of_scenekit", ^(SKScene *scene, NSMutableDictionary *how) {
        SK3DNode *node = [SK3DNode nodeWithViewportSize:CGSizeMake(72, 72)];
        SCNScene *inner = [SCNScene scene];

        scn_add(inner, [SCNBox boxWithWidth:1.4 height:1.4 length:1.4 chamferRadius:0], scn_material(SCNLightingModelLambert, rgb(0.9, 0.5, 0.1)), 0, 0, 0)
            .eulerAngles = SCNVector3Make(0.5, 0.7, 0);
        scn_light(inner, SCNLightTypeDirectional, rgb(1, 1, 1), 1000, 2, 3, 4);
        scn_light(inner, SCNLightTypeAmbient, rgb(1, 1, 1), 300, 0, 0, 0);
        node.scnScene = inner;
        node.pointOfView = scn_eye(inner, 0, 0, 5);
        node.autoenablesDefaultLighting = NO;
        node.position = CGPointMake(48, 48);
        [scene addChild:node];
        sk_sprite(scene, sk_texture(1), nil, 48, 48, 96, 96).zPosition = -1;
    });
    sk_case(t, "layout.moved_by_actions", ^(SKScene *scene, NSMutableDictionary *how) {
        SKSpriteNode *a = sk_sprite(scene, sk_texture(0), nil, 20, 20, 30, 30), *b = sk_sprite(scene, nil, sk_rgb(0, 1, 1, 1), 70, 70, 20, 20);

        [a runAction:[SKAction group:@[ [SKAction moveTo:CGPointMake(70, 60) duration:1.0], [SKAction rotateByAngle:2.0 duration:1.0],
                                        [SKAction scaleTo:1.6 duration:1.0] ]]];
        [b runAction:[SKAction sequence:@[ [SKAction fadeAlphaTo:0.2 duration:0.25], [SKAction colorizeWithColor:sk_rgb(1, 0, 1, 1) colorBlendFactor:1 duration:0.25] ]]];
        how[@"frames"] = @45;        /* (three quarters of a second) */
    });
    sk_case(t, "layout.texture_changed_by_the_cpu", ^(SKScene *scene, NSMutableDictionary *how) {
        SKMutableTexture *tex = [SKMutableTexture mutableTextureWithSize:CGSizeMake(32, 32)];

        [tex modifyPixelDataWithBlock:^(void *bytes, size_t length) {
            uint8_t *p = bytes;

            for (size_t i = 0; i + 3 < length; i += 4) {
                const unsigned x = (unsigned)(i / 4) % 32, y = (unsigned)(i / 4) / 32;

                p[i] = (uint8_t)(x * 8), p[i + 1] = (uint8_t)(y * 8), p[i + 2] = (uint8_t)((x ^ y) & 4 ? 255 : 0), p[i + 3] = 255;
            }
        }];
        tex.filteringMode = SKTextureFilteringNearest;
        sk_sprite(scene, tex, nil, 48, 48, 96, 96);              /* (three pixels a texel) */
    });

    CHECK(g_ran - ran0 > 0, "spritekit: %u scenes were drawn by SpriteKit on the device (%u were not run, %u failed)", g_ran - ran0, g_not_run - not0,
          g_failed_cases - failed0);
    return true;
}

/* --- the part ----------------------------------------------------------------------------------------------------- */

#define GROUP(group, call) \
    do { \
        if (broad_group_wanted(group)) { \
            @autoreleasepool { \
                @try { \
                    call; \
                } @catch (NSException *exception_) { \
                    amt_check(0, "%s: no exception (%s)", group, exception_.description.UTF8String); \
                } \
            } \
        } \
    } while (0)

bool amt_part_broad(struct amt *t)
{
    GROUP("ci", broad_ci(t));
    GROUP("mps", broad_mps(t));
    GROUP("scenekit", broad_scenekit(t));
    GROUP("spritekit", broad_spritekit(t));
    return true;
}
