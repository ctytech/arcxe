/*
 * arcxe-vtenc: encodes a movie's video track through VideoToolbox and writes what came out as a movie.
 *
 * It does what a program that records or exports video does: the track's pictures are read as pixel buffers
 * (AVAssetReader decodes them), a VTCompressionSession is made for the codec asked for, properties are set on it
 * as a program sets them, and every picture is handed to it. The samples that come back are written into an
 * MP4 or QuickTime file as they are (AVAssetWriter, no encoding), so that any decoder can be asked what is in
 * them (tests/video/vt_encode.sh has ffmpeg's software decoder measure the result against the source).
 * The summary on stderr says which encoder VideoToolbox used, how many pictures came back and how, the bit rate
 * of what was written, and how long it took.
 *
 * Usage:
 *   arcxe-vtenc [options] <movie in> <movie out (.mp4 or .mov)>
 *     --plugin <file>       register the encoder in <file> (ArcXeVideo.bundle or its executable) in this process
 *                           only, before the session is made. Nothing is installed.
 *     --metal-first         ask Metal for its devices before anything else, as a program with a window has done:
 *                           with the encoder inside the installed Metal bundle, that brings it into this process
 *     --codec h264|hevc|av1 (default h264)
 *     --bitrate <kbit/s>    an average bit rate (AverageBitRate)
 *     --constant            with --bitrate: a constant bit rate (ConstantBitRate)
 *     --peak <kbit/s>       a data rate limit over one second (DataRateLimits)
 *     --quality <0..1>      a quality instead of a bit rate (Quality)
 *     --profile <name>      baseline, main, high (H.264); main, main10 (H.265); AV1 has none to choose
 *     --keyint <n>          a key picture at least every n pictures (MaxKeyFrameInterval)
 *     --fps <n>             the expected frame rate (default: the track's)
 *     --realtime            RealTime
 *     --low-latency         ask for the low-latency rate control (what a browser asks for a call's video)
 *     --ten-bit             hand over 10-bit pixel buffers
 *     --bgra                hand over BGRA pixel buffers (VideoToolbox converts them for the encoder)
 *     --force-key <n>       ask for a key picture at every nth picture (ForceKeyFrame)
 *     --rate-at <n>:<kbit/s>  change the average bit rate before picture n (may be given three times)
 *     --colour              say that the pictures are BT.709 (primaries, transfer function, matrix)
 *     --no-hardware         ask VideoToolbox not to use a hardware encoder
 *     --require-hardware    ask VideoToolbox for a hardware encoder or none
 *     --frames <n>          stop after n pictures
 *
 * Build: build/build_vt.sh.
 */
#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dlfcn.h>
#include <mach/mach_time.h>

#include "../video/vt_abi.h"

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

static NSMutableArray *g_samples;       /* CMSampleBuffers in the order they came back */
static long g_back, g_failed, g_dropped, g_late, g_key, g_in_call = -1;
static OSStatus g_first_failure;
static size_t g_bytes;

static void sample_back(void *refcon, void *frame_refcon, OSStatus status, VTEncodeInfoFlags info, CMSampleBufferRef sample)
{
    (void)refcon;
    @synchronized (g_samples) {
        g_back++;
        if ((long)(intptr_t)frame_refcon != g_in_call)
            g_late++;
        if (status) {
            if (!g_failed++)
                g_first_failure = status;
        } else if (!sample || (info & kVTEncodeInfo_FrameDropped)) {
            g_dropped++;
        } else {
            CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sample, false);
            CFDictionaryRef a = att && CFArrayGetCount(att) ? CFArrayGetValueAtIndex(att, 0) : NULL;
            if (!a || !CFDictionaryContainsKey(a, kCMSampleAttachmentKey_NotSync))
                g_key++;
            g_bytes += CMSampleBufferGetTotalSampleSize(sample);
            [g_samples addObject:(__bridge id)sample];
        }
    }
}

static void set(VTCompressionSessionRef s, CFStringRef key, id value, const char *what)
{
    OSStatus err = VTSessionSetProperty(s, key, (__bridge CFTypeRef)value);
    if (err)
        fprintf(stderr, "arcxe-vtenc: the encoder does not take %s: %d\n", what, (int)err);
}

static int usage(void)
{
    fprintf(stderr, "usage: arcxe-vtenc [--plugin <file>] [--metal-first] [--codec h264|hevc|av1] [--bitrate <kbit/s>] [--constant]\n"
                    "                   [--peak <kbit/s>] [--quality <0..1>] [--profile <name>] [--keyint <n>] [--fps <n>] [--realtime] [--low-latency]\n"
                    "                   [--ten-bit] [--bgra] [--force-key <n>] [--rate-at <n>:<kbit/s>] [--colour] [--no-hardware]\n"
                    "                   [--require-hardware] [--frames <n>] <movie in> <movie out>\n");
    return 2;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        const char *plugin = NULL, *in = NULL, *out = NULL, *codec_name = "h264", *profile = NULL;
        int metal_first = 0, constant = 0, realtime = 0, low_latency = 0, colour = 0, ten_bit = 0, bgra = 0, no_hw = 0, require_hw = 0;
        long bitrate = 0, peak = 0, keyint = 0, force_key = 0, max_frames = LONG_MAX, rate_at[3] = { -1, -1, -1 }, rate_to[3] = { 0, 0, 0 };
        double quality = -1, fps = 0;
        int rates = 0;

        for (int i = 1; i < argc; i++) {
            const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
            if (!strcmp(a, "--plugin") && v) { plugin = v; i++; }
            else if (!strcmp(a, "--metal-first")) metal_first = 1;
            else if (!strcmp(a, "--codec") && v) { codec_name = v; i++; }
            else if (!strcmp(a, "--bitrate") && v) { bitrate = atol(v); i++; }
            else if (!strcmp(a, "--constant")) constant = 1;
            else if (!strcmp(a, "--peak") && v) { peak = atol(v); i++; }
            else if (!strcmp(a, "--quality") && v) { quality = atof(v); i++; }
            else if (!strcmp(a, "--profile") && v) { profile = v; i++; }
            else if (!strcmp(a, "--keyint") && v) { keyint = atol(v); i++; }
            else if (!strcmp(a, "--fps") && v) { fps = atof(v); i++; }
            else if (!strcmp(a, "--realtime")) realtime = 1;
            else if (!strcmp(a, "--low-latency")) low_latency = 1;
            else if (!strcmp(a, "--colour")) colour = 1;
            else if (!strcmp(a, "--ten-bit")) ten_bit = 1;
            else if (!strcmp(a, "--bgra")) bgra = 1;
            else if (!strcmp(a, "--force-key") && v) { force_key = atol(v); i++; }
            else if (!strcmp(a, "--rate-at") && v && rates < 3 && sscanf(v, "%ld:%ld", &rate_at[rates], &rate_to[rates]) == 2) { rates++; i++; }
            else if (!strcmp(a, "--no-hardware")) no_hw = 1;
            else if (!strcmp(a, "--require-hardware")) require_hw = 1;
            else if (!strcmp(a, "--frames") && v) { max_frames = atol(v); i++; }
            else if (a[0] == '-') return usage();
            else if (!in) in = a;
            else if (!out) out = a;
            else return usage();
        }
        const FourCharCode codec = !strcmp(codec_name, "h264") ? kCMVideoCodecType_H264 : !strcmp(codec_name, "hevc") ? kCMVideoCodecType_HEVC :
                                   !strcmp(codec_name, "av1") ? kCMVideoCodecType_AV1 : 0;
        if (!in || !out || !codec)
            return usage();

        if (metal_first)
            fprintf(stderr, "Metal: %lu devices\n", (unsigned long)MTLCopyAllDevices().count);
        if (plugin) {
            NSString *path = @(plugin);
            if ([path hasSuffix:@".bundle"] || [path hasSuffix:@".bundle/"])
                path = [[path stringByAppendingPathComponent:@"Contents/MacOS"]
                        stringByAppendingPathComponent:[[path lastPathComponent] stringByDeletingPathExtension]];
            void *h = dlopen(path.fileSystemRepresentation, RTLD_NOW);
            VTVideoEncoderFactory factory = h ? (VTVideoEncoderFactory)dlsym(h, "ArcXeVideoEncoder_CreateInstance") : NULL;
            NSDictionary *info = @{ @"CMClassImplementationID": @"com.arcxe.videotoolbox.videoencoder.in-process",
                                    @"CMClassImplementationName": @"ArcXe encoder (registered by arcxe-vtenc)",
                                    @"VTIsHardwareAccelerated": @YES,
                                    @"VTRating": @500 };
            OSStatus err;

            if (!factory) {
                fprintf(stderr, "arcxe-vtenc: %s\n", h ? "the file has no ArcXeVideoEncoder_CreateInstance" : dlerror());
                return 1;
            }
            if ((err = VTRegisterVideoEncoderWithInfo(codec, (__bridge CFDictionaryRef)info, factory))) {
                fprintf(stderr, "arcxe-vtenc: VideoToolbox does not register the encoder: %d\n", (int)err);
                return 1;
            }
        }

        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(in)] options:nil];
        AVAssetTrack *track = [[asset tracksWithMediaType:AVMediaTypeVideo] firstObject];
        if (!track) {
            fprintf(stderr, "arcxe-vtenc: %s has no video track that AVFoundation reads\n", in);
            return 1;
        }
        const CGSize size = track.naturalSize;
        const int width = (int)size.width, height = (int)size.height;
        if (fps <= 0)
            fps = track.nominalFrameRate > 0 ? track.nominalFrameRate : 30;
        const OSType source_format = bgra ? kCVPixelFormatType_32BGRA :
                                     ten_bit ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        NSError *error = nil;
        AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
        AVAssetReaderTrackOutput *source = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
                                             outputSettings:@{ (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(source_format) }];
        source.alwaysCopiesSampleData = NO;
        [reader addOutput:source];
        if (![reader startReading]) {
            fprintf(stderr, "arcxe-vtenc: cannot read %s: %s\n", in, reader.error.localizedDescription.UTF8String);
            return 1;
        }

        NSMutableDictionary *spec = [NSMutableDictionary dictionary];
        if (no_hw)
            spec[(__bridge NSString *)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder] = @NO;
        if (require_hw)
            spec[(__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder] = @YES;
        if (low_latency)
            spec[(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl] = @YES;
        VTCompressionSessionRef session = NULL;
        OSStatus err = VTCompressionSessionCreate(NULL, width, height, codec, (__bridge CFDictionaryRef)spec, NULL, NULL,
                                                  sample_back, NULL, &session);
        if (err || !session) {
            fprintf(stderr, "arcxe-vtenc: VTCompressionSessionCreate: %d\n", (int)err);
            return 1;
        }
        g_samples = [NSMutableArray array];

        if (profile) {
            CFStringRef p = !strcmp(profile, "baseline") ? kVTProfileLevel_H264_Baseline_AutoLevel :
                            !strcmp(profile, "main") ? (codec == kCMVideoCodecType_H264 ? kVTProfileLevel_H264_Main_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel) :
                            !strcmp(profile, "high") ? kVTProfileLevel_H264_High_AutoLevel :
                            !strcmp(profile, "main10") ? kVTProfileLevel_HEVC_Main10_AutoLevel : NULL;
            if (!p || codec == kCMVideoCodecType_AV1)
                return usage();
            set(session, kVTCompressionPropertyKey_ProfileLevel, (__bridge id)p, "the profile");
        }
        if (bitrate > 0)
            set(session, constant ? kVTCompressionPropertyKey_ConstantBitRate : kVTCompressionPropertyKey_AverageBitRate,
                @(bitrate * 1000), constant ? "a constant bit rate" : "an average bit rate");
        if (peak > 0)
            set(session, kVTCompressionPropertyKey_DataRateLimits, @[ @(peak * 1000 / 8), @1.0 ], "a data rate limit");
        if (quality >= 0)
            set(session, kVTCompressionPropertyKey_Quality, @(quality), "a quality");
        if (keyint > 0)
            set(session, kVTCompressionPropertyKey_MaxKeyFrameInterval, @(keyint), "a key picture interval");
        set(session, kVTCompressionPropertyKey_ExpectedFrameRate, @(fps), "the frame rate");
        set(session, kVTCompressionPropertyKey_AllowFrameReordering, @NO, "\"no reordering\"");
        if (realtime)
            set(session, kVTCompressionPropertyKey_RealTime, @YES, "\"real time\"");
        if (colour) {
            set(session, kVTCompressionPropertyKey_ColorPrimaries, (__bridge id)kCVImageBufferColorPrimaries_ITU_R_709_2, "the colour primaries");
            set(session, kVTCompressionPropertyKey_TransferFunction, (__bridge id)kCVImageBufferTransferFunction_ITU_R_709_2, "the transfer function");
            set(session, kVTCompressionPropertyKey_YCbCrMatrix, (__bridge id)kCVImageBufferYCbCrMatrix_ITU_R_709_2, "the colour matrix");
        }
        err = VTCompressionSessionPrepareToEncodeFrames(session);
        if (err)
            fprintf(stderr, "arcxe-vtenc: VTCompressionSessionPrepareToEncodeFrames: %d\n", (int)err);
        CFTypeRef using_hw = NULL;
        VTSessionCopyProperty(session, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &using_hw);

        long n = 0, refused = 0;
        OSStatus first_refusal = 0;
        CMTime first_pts = kCMTimeInvalid, last_pts = kCMTimeInvalid;
        uint64_t t0 = mach_absolute_time();
        CMSampleBufferRef picture;
        while (n < max_frames && (picture = [source copyNextSampleBuffer])) {
            CVImageBufferRef image = CMSampleBufferGetImageBuffer(picture);
            if (image) {
                const CMTime pts = CMSampleBufferGetPresentationTimeStamp(picture);
                CMTime duration = CMSampleBufferGetDuration(picture);
                NSDictionary *frame_properties = force_key > 0 && n % force_key == 0 ?
                    @{ (__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame: @YES } : nil;
                VTEncodeInfoFlags info = 0;

                for (int r = 0; r < rates; r++)
                    if (rate_at[r] == n)
                        set(session, kVTCompressionPropertyKey_AverageBitRate, @(rate_to[r] * 1000), "a new bit rate");
                if (!CMTIME_IS_VALID(duration))
                    duration = CMTimeMake(1000, (int32_t)lrint(fps * 1000));
                if (!CMTIME_IS_VALID(first_pts))
                    first_pts = pts;
                last_pts = CMTimeAdd(pts, duration);
                @synchronized (g_samples) { g_in_call = n; }
                err = VTCompressionSessionEncodeFrame(session, image, pts, duration, (__bridge CFDictionaryRef)frame_properties,
                                                      (void *)(intptr_t)n, &info);
                @synchronized (g_samples) { g_in_call = -1; }
                if (err && !refused++)
                    first_refusal = err;
                n++;
            }
            CFRelease(picture);
        }
        VTCompressionSessionCompleteFrames(session, kCMTimeInvalid);
        uint64_t t1 = mach_absolute_time();
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        const double ms = (double)(t1 - t0) * tb.numer / tb.denom / 1e6;
        VTCompressionSessionInvalidate(session);
        CFRelease(session);

        /* what came back, into a file as it is */
        long written = 0;
        if (g_samples.count) {
            NSURL *url = [NSURL fileURLWithPath:@(out)];
            [[NSFileManager defaultManager] removeItemAtURL:url error:NULL];
            AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:url
                                       fileType:[@(out) hasSuffix:@".mov"] ? AVFileTypeQuickTimeMovie : AVFileTypeMPEG4 error:&error];
            CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)g_samples[0]);
            AVAssetWriterInput *input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:nil
                                                                         sourceFormatHint:fmt];
            input.expectsMediaDataInRealTime = NO;
            if (!writer || ![writer canAddInput:input]) {
                fprintf(stderr, "arcxe-vtenc: cannot write %s: %s\n", out, error.localizedDescription.UTF8String);
                return 1;
            }
            [writer addInput:input];
            [writer startWriting];
            [writer startSessionAtSourceTime:first_pts];
            for (id s in g_samples) {
                while (!input.readyForMoreMediaData)
                    [NSThread sleepForTimeInterval:0.002];
                if (![input appendSampleBuffer:(__bridge CMSampleBufferRef)s]) {
                    fprintf(stderr, "arcxe-vtenc: the file does not take sample %ld: %s\n", written, writer.error.localizedDescription.UTF8String);
                    break;
                }
                written++;
            }
            [input markAsFinished];
            dispatch_semaphore_t done = dispatch_semaphore_create(0);
            [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
            dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
            if (writer.status != AVAssetWriterStatusCompleted) {
                fprintf(stderr, "arcxe-vtenc: %s was not finished: %s\n", out, writer.error.localizedDescription.UTF8String);
                written = -1;
            }
        }

        const double seconds = CMTIME_IS_VALID(first_pts) ? CMTimeGetSeconds(CMTimeSubtract(last_pts, first_pts)) : 0;
        fprintf(stderr, "%s %dx%d: %ld pictures in, %ld samples out (%ld key pictures), %ld failed (first %d), %ld refused (first %d), "
                        "%ld not encoded, %ld never answered, %ld answered late; %zu bytes, %.0f kbit/s over %.2f s; %.0f ms, %.1f pictures/s\n",
                codec_name, width, height, n, (long)g_samples.count, g_key, g_failed, (int)g_first_failure, refused, (int)first_refusal,
                g_dropped, n - g_back, g_late, g_bytes, seconds > 0 ? g_bytes * 8 / seconds / 1000 : 0.0, seconds, ms,
                ms > 0 ? g_samples.count * 1000.0 / ms : 0.0);
        fprintf(stderr, "encoder: %s%s; %ld samples written to %s\n",
                using_hw == kCFBooleanTrue ? "hardware" : using_hw == kCFBooleanFalse ? "software" : "unknown kind",
                plugin ? " (registered in this process)" : "", written, out);
        if (using_hw)
            CFRelease(using_hw);
        return (g_failed || refused || n == 0 || g_back != n || (long)g_samples.count != n || written != n) ? 1 : 0;
    }
}
