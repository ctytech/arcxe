/*
 * arcxe-vt: decodes a movie's video track through VideoToolbox and says what came out.
 *
 * It does what a player does, without the player: the compressed samples are read from the file as they are
 * (AVAssetReader, no decoding), a VTDecompressionSession is made for the track's format, and every sample is
 * handed to it. For every picture that comes back one line is printed, in display order:
 *
 *   <display time in the track's time scale> <MD5 of the picture's luma and chroma rows>
 *
 * The MD5 is taken over the same bytes as ffmpeg's "-pix_fmt nv12 -f framemd5" (p010le for 10 bits), so two
 * runs of this tool, or one run and ffmpeg's software decoder, can be compared picture by picture
 * (tests/video/vt.sh does). The summary on stderr says which decoder VideoToolbox used and how long it took.
 *
 * Usage:
 *   arcxe-vt [options] <movie>
 *     --plugin <file>       register the decoder in <file> (ArcXeVideo.bundle or its executable) in this
 *                           process only, for the track's codec, before the session is made. Nothing is installed.
 *     --metal-first         ask Metal for its devices before anything else, as a program with a window has done
 *                           long before it decodes: with the decoder inside the installed Metal bundle, that is
 *                           what brings it into this process in time for the first session
 *     --register-plain      with --plugin: register without matching information (VTRegisterVideoDecoder)
 *     --no-hardware         ask VideoToolbox not to use a hardware decoder
 *     --require-hardware    ask VideoToolbox for a hardware decoder or none
 *     --async               decode asynchronously (kVTDecodeFrame_EnableAsynchronousDecompression)
 *     --temporal            allow the decoder to reorder (kVTDecodeFrame_EnableTemporalProcessing)
 *     --bgra                ask for BGRA pictures (VideoToolbox converts); the MD5 is then of the BGRA rows
 *     --frames <n>          stop after n samples
 *     --skip <n>            leave out the first n samples (the session then starts in the middle of a group)
 *     --repeat <n>          n sessions one after the other in this process, each over the whole track; the
 *                           pictures of each must be those of the first
 *     --attachments         print what is attached to the first picture (colour, shape)
 *     --no-hash             do not hash the pictures (for timing: the MD5 costs more than the decoding)
 *     --quiet               no line per picture
 *   arcxe-vt --tables <plug-in bundle> <factory function> <codec>
 *                           ask one of the system's decoder plug-ins for an instance and print the tables
 *                           behind it (how video/vt_abi.h was found), for example
 *                           --tables /System/Library/Video/Plug-Ins/AppleH264SW.bundle H264VideoDecoder_CreateInstance avc1
 *
 * Build: build/build_vt.sh, or
 *   clang -arch x86_64 -O2 -Wall -fobjc-arc tools/arcxe-vt.m -o arcxe-vt -framework Foundation \
 *     -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework Metal
 */
#import <AVFoundation/AVFoundation.h>
#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach_time.h>

#include "../video/vt_abi.h"

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

struct picture {
    int back;                   /* times the callback came for this sample */
    OSStatus status;
    VTDecodeInfoFlags info;
    int64_t pts;
    int has_image;
    unsigned char md5[CC_MD5_DIGEST_LENGTH];
};

static struct picture *pictures;
static long picture_count, picture_room;
static long late_callbacks;             /* came back after the call that sent the sample had returned */
static long sample_in_call = -1;
static OSType first_format;
static size_t first_width, first_height;
static int first_iosurface, first_attachments;
static char first_attachment_text[4096];
static int no_hash;

static void hash_picture(CVPixelBufferRef pb, unsigned char *md5)
{
    CC_MD5_CTX ctx;
    OSType f = CVPixelBufferGetPixelFormatType(pb);
    size_t planes = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetPlaneCount(pb) : 1;
    size_t sample_bytes = (f == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ||
                           f == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange) ? 2 : 1;

    CC_MD5_Init(&ctx);
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    for (size_t p = 0; p < planes; p++) {
        const unsigned char *base = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBaseAddressOfPlane(pb, p) : CVPixelBufferGetBaseAddress(pb);
        size_t stride = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBytesPerRowOfPlane(pb, p) : CVPixelBufferGetBytesPerRow(pb);
        size_t rows = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetHeightOfPlane(pb, p) : CVPixelBufferGetHeight(pb);
        size_t row_bytes;

        if (!CVPixelBufferIsPlanar(pb))
            row_bytes = CVPixelBufferGetWidth(pb) * 4;
        else if (p == 0)
            row_bytes = CVPixelBufferGetWidth(pb) * sample_bytes;
        else
            row_bytes = CVPixelBufferGetWidthOfPlane(pb, p) * 2 * sample_bytes;
        for (size_t y = 0; base && y < rows; y++)
            CC_MD5_Update(&ctx, base + y * stride, (CC_LONG)row_bytes);
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    CC_MD5_Final(md5, &ctx);
}

static void picture_back(void *refcon, void *frame_refcon, OSStatus status, VTDecodeInfoFlags info,
                         CVImageBufferRef image, CMTime pts, CMTime duration)
{
    long i = (long)(intptr_t)frame_refcon;
    struct picture *p;

    (void)refcon; (void)duration;
    if (i < 0 || i >= picture_count)
        return;
    p = &pictures[i];
    @synchronized ([NSProcessInfo processInfo]) {
        p->back++;
        p->status = status;
        p->info = info;
        p->pts = CMTIME_IS_VALID(pts) ? pts.value : i;
        if (i != sample_in_call)
            late_callbacks++;
        if (image) {
            p->has_image = 1;
            if (!no_hash)
                hash_picture(image, p->md5);
            if (!first_format) {
                CFDictionaryRef att = CVBufferCopyAttachments(image, kCVAttachmentMode_ShouldPropagate);
                first_format = CVPixelBufferGetPixelFormatType(image);
                first_width = CVPixelBufferGetWidth(image);
                first_height = CVPixelBufferGetHeight(image);
                first_iosurface = CVPixelBufferGetIOSurface(image) != NULL;
                first_attachments = att ? (int)CFDictionaryGetCount(att) : 0;
                if (att) {
                    CFStringRef text = CFCopyDescription(att);
                    CFStringGetCString(text, first_attachment_text, sizeof(first_attachment_text), kCFStringEncodingUTF8);
                    CFRelease(text);
                    CFRelease(att);
                }
            }
        }
    }
}

static int by_pts(const void *a, const void *b)
{
    const struct picture *x = a, *y = b;
    return x->pts < y->pts ? -1 : x->pts > y->pts;
}

static void dump_table(const char *what, const unsigned char *p, int bytes)
{
    printf("%s at %p\n", what, (const void *)p);
    printf("  +  0  %u (version)\n", *(const uint32_t *)p);
    for (int off = 4; off + 8 <= bytes; off += 8) {
        uint64_t v;
        Dl_info info;
        const char *name = "";

        memcpy(&v, p + off, 8);
        if (v > 0x100000 && dladdr((const void *)v, &info) && info.dli_sname)
            name = info.dli_sname;
        printf("  +%3d  %#018llx  %s\n", off, (unsigned long long)v, name);
    }
}

static int tables(const char *bundle, const char *factory_name, const char *codec)
{
    char exe[1024];
    const char *base = strrchr(bundle, '/') ? strrchr(bundle, '/') + 1 : bundle;
    VTVideoDecoderFactory factory;
    VTVideoDecoderRef dec = NULL;
    const VTVideoDecoderVTable *vt;
    void *h;
    OSStatus err;

    if (strlen(codec) != 4 || strlen(base) <= strlen(".bundle"))
        return 2;
    snprintf(exe, sizeof(exe), "%s/Contents/MacOS/%.*s", bundle, (int)(strlen(base) - strlen(".bundle")), base);
    h = dlopen(exe, RTLD_NOW);
    if (!h) {
        fprintf(stderr, "arcxe-vt: %s\n", dlerror());
        return 1;
    }
    factory = (VTVideoDecoderFactory)dlsym(h, factory_name);
    if (!factory) {
        fprintf(stderr, "arcxe-vt: no %s in %s\n", factory_name, exe);
        return 1;
    }
    err = factory((FourCharCode)((codec[0] << 24) | (codec[1] << 16) | (codec[2] << 8) | codec[3]), kCFAllocatorDefault, &dec);
    printf("factory returned %d, decoder %p\n", (int)err, (void *)dec);
    if (err || !dec)
        return 1;
    vt = (const VTVideoDecoderVTable *)CMBaseObjectGetVTable((CMBaseObjectRef)dec);
    printf("table at %p: base class %p, decoder class %p\n", (const void *)vt, (const void *)vt->base.baseClass,
           (const void *)vt->videoDecoderClass);
    dump_table("base class (CMBaseClass)", (const unsigned char *)vt->base.baseClass, 76);
    dump_table("decoder or encoder class (VTVideoDecoderClass, VTVideoEncoderClass)", (const unsigned char *)vt->videoDecoderClass, 100);
    printf("the decoder's own storage at %p (object %p)\n", CMBaseObjectGetDerivedStorage((CMBaseObjectRef)dec), (void *)dec);
    CFShow(dec);
    return 0;
}

struct options {
    int no_hw, require_hw, async, temporal, bgra, quiet, attachments, with_plugin;
    long max_frames, skip;
};

/* One session over the whole track. Returns 0 if every sample came back once with a picture or as not shown. */
static int decode_once(AVURLAsset *asset, AVAssetTrack *track, CMVideoFormatDescriptionRef fmt, const char *movie,
                       const struct options *o, int last)
{
    FourCharCode codec = CMFormatDescriptionGetMediaSubType(fmt);
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
    int no_hw = o->no_hw, require_hw = o->require_hw, async = o->async, temporal = o->temporal, bgra = o->bgra;
    int quiet = o->quiet || !last, plugin = o->with_plugin;
    long max_frames = o->max_frames, skipped = 0;

    picture_count = 0;
    late_callbacks = 0;
    NSMutableDictionary *spec = [NSMutableDictionary dictionary];
    if (no_hw)
        spec[(__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder] = @NO;
    if (require_hw)
        spec[(__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder] = @YES;
    NSDictionary *dest = bgra ? @{ (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA) } : nil;
    VTDecompressionOutputCallbackRecord cb = { picture_back, NULL };
    VTDecompressionSessionRef session = NULL;
    OSStatus err = VTDecompressionSessionCreate(NULL, fmt, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)dest, &cb, &session);
    if (err || !session) {
        fprintf(stderr, "arcxe-vt: VTDecompressionSessionCreate: %d\n", (int)err);
        return 1;
    }
    CFTypeRef using_hw = NULL;
    OSStatus hw_err = VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &using_hw);

    NSError *error = nil;
    AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
    AVAssetReaderTrackOutput *output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
    output.alwaysCopiesSampleData = NO;
    [reader addOutput:output];
    if (![reader startReading]) {
        fprintf(stderr, "arcxe-vt: cannot read %s: %s\n", movie, reader.error.localizedDescription.UTF8String);
        return 1;
    }

    VTDecodeFrameFlags flags = (async ? kVTDecodeFrame_EnableAsynchronousDecompression : 0) |
                               (temporal ? kVTDecodeFrame_EnableTemporalProcessing : 0);
    long refused = 0;
    OSStatus first_refusal = 0;
    uint64_t t0 = mach_absolute_time();
    CMSampleBufferRef sample;
    while (picture_count < max_frames && (sample = [output copyNextSampleBuffer])) {
        if (CMSampleBufferGetNumSamples(sample) > 0 && CMSampleBufferGetDataBuffer(sample) && skipped++ >= o->skip) {
            long i;
            VTDecodeInfoFlags info = 0;

            @synchronized ([NSProcessInfo processInfo]) {
                if (picture_count == picture_room) {
                    picture_room = picture_room ? picture_room * 2 : 4096;
                    pictures = realloc(pictures, (size_t)picture_room * sizeof(*pictures));
                }
                i = picture_count++;
                memset(&pictures[i], 0, sizeof(pictures[i]));
                pictures[i].pts = CMSampleBufferGetPresentationTimeStamp(sample).value;
                sample_in_call = i;
            }
            err = VTDecompressionSessionDecodeFrame(session, sample, flags, (void *)(intptr_t)i, &info);
            @synchronized ([NSProcessInfo processInfo]) {
                sample_in_call = -1;
            }
            if (err) {
                if (!refused++)
                    first_refusal = err;
            }
        }
        CFRelease(sample);
    }
    VTDecompressionSessionFinishDelayedFrames(session);
    VTDecompressionSessionWaitForAsynchronousFrames(session);
    uint64_t t1 = mach_absolute_time();
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    double ms = (double)(t1 - t0) * tb.numer / tb.denom / 1e6;
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);

    long with_image = 0, failed = 0, never = 0, twice = 0, dropped = 0;
    OSStatus first_failure = 0;
    for (long i = 0; i < picture_count; i++) {
        struct picture *p = &pictures[i];
        if (p->back == 0) never++;
        if (p->back > 1) twice++;
        if (p->status) { if (!failed++) first_failure = p->status; }
        else if (p->has_image) with_image++;
        else if (p->back) dropped++;
    }
    qsort(pictures, (size_t)picture_count, sizeof(*pictures), by_pts);
    if (!quiet) {
        for (long i = 0; i < picture_count; i++) {
            struct picture *p = &pictures[i];
            char hex[2 * CC_MD5_DIGEST_LENGTH + 1] = "";
            if (!p->has_image)
                continue;
            for (int k = 0; k < CC_MD5_DIGEST_LENGTH; k++)
                snprintf(hex + 2 * k, 3, "%02x", p->md5[k]);
            printf("%lld %s\n", (long long)p->pts, hex);
        }
    }
    fprintf(stderr, "%c%c%c%c %dx%d: %ld samples, %ld pictures, %ld not shown, %ld failed (first %d), %ld refused (first %d), "
                    "%ld never answered, %ld answered twice, %ld answered late; %.0f ms, %.1f pictures/s\n",
            codec >> 24, codec >> 16, codec >> 8, codec, dim.width, dim.height, picture_count, with_image, dropped,
            failed, (int)first_failure, refused, (int)first_refusal, never, twice, late_callbacks, ms,
            ms > 0 ? with_image * 1000.0 / ms : 0.0);
    if (hw_err)
        fprintf(stderr, "(VideoToolbox does not say whether the decoder is a hardware one: %d)\n", (int)hw_err);
    fprintf(stderr, "decoder: %s%s; pictures %c%c%c%c %zux%zu, %s, %d attachments\n",
            using_hw == kCFBooleanTrue ? "hardware" : using_hw == kCFBooleanFalse ? "software" : "unknown kind",
            plugin ? " (plug-in registered in this process)" : "",
            first_format >> 24, first_format >> 16, first_format >> 8, first_format ? first_format : ' ', first_width, first_height,
            first_iosurface ? "IOSurface" : "plain memory", first_attachments);
    if (using_hw)
        CFRelease(using_hw);
    if (o->attachments && last && first_attachment_text[0])
        fprintf(stderr, "the first picture's attachments: %s\n", first_attachment_text);
    return (failed || refused || never || twice || with_image == 0) ? 1 : 0;
}

static int usage(void)
{
    fprintf(stderr, "usage: arcxe-vt [--plugin <file>] [--register-plain] [--metal-first] [--no-hardware] [--require-hardware] [--async]\n"
                    "                [--temporal] [--bgra] [--frames <n>] [--skip <n>] [--repeat <n>]\n"
                    "                [--attachments] [--no-hash] [--quiet] <movie>\n"
                    "       arcxe-vt --tables <plug-in bundle> <factory function> <codec>\n");
    return 2;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        const char *plugin = NULL, *movie = NULL;
        int plain = 0, metal_first = 0, no_hw = 0, require_hw = 0, async = 0, temporal = 0, bgra = 0, quiet = 0, attachments = 0;
        long max_frames = LONG_MAX, skip = 0, repeat = 1;

        if (argc == 5 && !strcmp(argv[1], "--tables"))
            return tables(argv[2], argv[3], argv[4]);
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--plugin") && i + 1 < argc) plugin = argv[++i];
            else if (!strcmp(argv[i], "--register-plain")) plain = 1;
            else if (!strcmp(argv[i], "--metal-first")) metal_first = 1;
            else if (!strcmp(argv[i], "--no-hardware")) no_hw = 1;
            else if (!strcmp(argv[i], "--require-hardware")) require_hw = 1;
            else if (!strcmp(argv[i], "--async")) async = 1;
            else if (!strcmp(argv[i], "--temporal")) temporal = 1;
            else if (!strcmp(argv[i], "--bgra")) bgra = 1;
            else if (!strcmp(argv[i], "--quiet")) quiet = 1;
            else if (!strcmp(argv[i], "--no-hash")) no_hash = quiet = 1;
            else if (!strcmp(argv[i], "--frames") && i + 1 < argc) max_frames = atol(argv[++i]);
            else if (!strcmp(argv[i], "--skip") && i + 1 < argc) skip = atol(argv[++i]);
            else if (!strcmp(argv[i], "--repeat") && i + 1 < argc) repeat = atol(argv[++i]);
            else if (!strcmp(argv[i], "--attachments")) attachments = 1;
            else if (argv[i][0] == '-') return usage();
            else movie = argv[i];
        }
        if (!movie || repeat < 1 || skip < 0)
            return usage();
        if (metal_first) {
            NSArray *devices = MTLCopyAllDevices();
            fprintf(stderr, "Metal: %lu devices\n", (unsigned long)devices.count);
        }

        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(movie)] options:nil];
        AVAssetTrack *track = [[asset tracksWithMediaType:AVMediaTypeVideo] firstObject];
        if (!track || track.formatDescriptions.count == 0) {
            fprintf(stderr, "arcxe-vt: %s has no video track that AVFoundation reads\n", movie);
            return 1;
        }
        CMVideoFormatDescriptionRef fmt = (__bridge CMVideoFormatDescriptionRef)track.formatDescriptions[0];
        FourCharCode codec = CMFormatDescriptionGetMediaSubType(fmt);

        /* Apple's software decoders for AV1 and VP9 are there only for a process that asks for them. */
        if (codec == kCMVideoCodecType_AV1 || codec == kCMVideoCodecType_VP9)
            VTRegisterSupplementalVideoDecoderIfAvailable(codec);

        if (plugin) {
            NSString *path = @(plugin);
            if ([path hasSuffix:@".bundle"] || [path hasSuffix:@".bundle/"])
                path = [[path stringByAppendingPathComponent:@"Contents/MacOS"]
                        stringByAppendingPathComponent:[[path lastPathComponent] stringByDeletingPathExtension]];
            void *h = dlopen(path.fileSystemRepresentation, RTLD_NOW);
            VTVideoDecoderFactory factory = h ? (VTVideoDecoderFactory)dlsym(h, "ArcXeVideoDecoder_CreateInstance") : NULL;
            OSStatus err;

            if (!factory) {
                fprintf(stderr, "arcxe-vt: %s\n", h ? "the plug-in has no ArcXeVideoDecoder_CreateInstance" : dlerror());
                return 1;
            }
            if (plain) {
                err = VTRegisterVideoDecoder(codec, factory);
            } else {
                NSDictionary *info = @{ @"CMClassImplementationID": @"com.arcxe.videotoolbox.videodecoder.in-process",
                                        @"CMClassImplementationName": @"ArcXe decoder (registered by arcxe-vt)",
                                        @"VTIsHardwareAccelerated": @YES,
                                        @"VTRating": @500 };
                err = VTRegisterVideoDecoderWithInfo(codec, (__bridge CFDictionaryRef)info, factory);
            }
            if (err) {
                fprintf(stderr, "arcxe-vt: VideoToolbox does not register the decoder: %d\n", (int)err);
                return 1;
            }
        }

        struct options o = { no_hw, require_hw, async, temporal, bgra, quiet, attachments, plugin != NULL, max_frames, skip };
        int bad = 0;
        unsigned char first_run[CC_MD5_DIGEST_LENGTH], this_run[CC_MD5_DIGEST_LENGTH];

        for (long run = 0; run < repeat; run++) {
            @autoreleasepool {
                CC_MD5_CTX all;

                bad |= decode_once(asset, track, fmt, movie, &o, run == repeat - 1);
                CC_MD5_Init(&all);
                for (long i = 0; i < picture_count; i++)
                    CC_MD5_Update(&all, pictures[i].md5, CC_MD5_DIGEST_LENGTH);
                CC_MD5_Final(run ? this_run : first_run, &all);
                if (run && memcmp(first_run, this_run, sizeof(first_run))) {
                    fprintf(stderr, "arcxe-vt: session %ld gave other pictures than the first\n", run + 1);
                    bad = 1;
                }
            }
        }
        if (repeat > 1)
            fprintf(stderr, "%ld sessions one after the other: %s\n", repeat, bad ? "NOT all right" : "the same pictures every time");
        return bad;
    }
}
