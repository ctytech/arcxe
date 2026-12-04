/*
 * ArcXeVideoDecoder: a VideoToolbox decoder on the card's video engines.
 *
 * A program that asks VideoToolbox to decode H.264, H.265 or AV1 gets an object made by
 * ArcXeVideoDecoder_CreateInstance below, in its own process, and hands it one compressed picture after the
 * other. (How VideoToolbox comes to know of this decoder is video/ArcXeVideoRegister.c: not as a plug-in in a
 * folder, which VideoToolbox takes only from Apple.) The way to the card is the one tests/video/ proved with
 * ffmpeg: FFmpeg's decoders read the stream and keep the reference pictures, their Vulkan Video back end has
 * Mesa's driver build the engine's commands, and the kext's video engine runs them. What this file adds is the
 * two ends: VideoToolbox's on one side (video/vt_decoder_abi.h), a pixel buffer filled from the decoded picture
 * on the other.
 *
 * Three things here are not obvious.
 *
 * Every picture is given back before decodeFrame returns, in the order the pictures came in. That is what
 * Apple's decoders do (their table has no finishDelayedFrames) and what programs count on: one that decodes
 * a picture and waits for it would wait for ever if the decoder kept it for reordering. FFmpeg's decoders hand
 * pictures out in display order, some pictures late. So for H.264 and H.265 the picture is not taken from
 * their output but where they ask for its memory (get_buffer2): when the packet has been sent, the picture
 * that was asked for is the one the packet decoded, and the engine's work on it is queued. What the decoders
 * hand out later is dropped. AV1 has no reordering of that kind, but two things of its own: a sample may show
 * a picture that was decoded earlier and decode none, and a program may hand over one frame at a time, a frame
 * that is never shown among them, and want each one's picture (ffmpeg's VideoToolbox path does; a file's
 * samples are whole temporal units, each showing one picture). So for AV1 what the decoder hands out for the
 * sample is given back if it hands something out, and otherwise the picture the sample decoded.
 *
 * FFmpeg is built to be given Vulkan's entry point (--enable-vulkan-static), and this file is what gives it:
 * vkGetInstanceProcAddr below loads Mesa's driver from this bundle and asks it. No Vulkan loader, no library
 * search path and no file outside the bundle are involved, and nothing is exported but the factory.
 *
 * The picture is copied: read back from the card's memory into a pixel buffer. Section "VideoToolbox" of
 * docs/HOW-IT-WORKS.md says what that costs and what would avoid it.
 *
 * Environment (for tests): ARCXE_VIDEO_DRIVER names Mesa's driver file, ARCXE_VIDEO_LOG=1 reports on stderr,
 * =2 adds FFmpeg's own messages.
 */
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/pixdesc.h>

#include "vt_decoder_abi.h"

#define ARCXE_EXPORT __attribute__((visibility("default")))

OSStatus ARCXE_EXPORT ArcXeVideoDecoder_CreateInstance(FourCharCode codecType, CFAllocatorRef allocator,
                                                       VTVideoDecoderRef *out);

static int vd_log_level = -1;

static int vd_logging(void)
{
    if (vd_log_level < 0) {
        const char *e = getenv("ARCXE_VIDEO_LOG");
        vd_log_level = e ? atoi(e) : 0;
    }
    return vd_log_level;
}

static void vd_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vd_log(const char *fmt, ...)
{
    va_list ap;

    if (vd_logging() <= 0)
        return;
    fputs("ArcXeVideoDecoder: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* ---- Vulkan's entry point, from Mesa's driver in this bundle ---------------------------------------------- */

typedef void (*vd_void_fn)(void);
typedef vd_void_fn (*vd_gipa_fn)(void *instance, const char *name);

static pthread_once_t vd_driver_once = PTHREAD_ONCE_INIT;
static vd_gipa_fn vd_driver_gipa;

/*
 * Mesa offers Vulkan Video only when asked to (ANV_DEBUG); the word is added to whatever the process has.
 * It is read when the driver makes its first instance, which is after this.
 */
static void vd_ask_for_video(void)
{
    const char *have = getenv("ANV_DEBUG");
    char both[512];

    if (!have || !*have) {
        setenv("ANV_DEBUG", "video-decode", 1);
    } else if (!strstr(have, "video-decode")) {
        snprintf(both, sizeof(both), "%s,video-decode", have);
        setenv("ANV_DEBUG", both, 1);
    }
}

static void vd_driver_load(void)
{
    char path[PATH_MAX];
    const char *env = getenv("ARCXE_VIDEO_DRIVER");
    Dl_info me;

    if (env && *env) {
        snprintf(path, sizeof(path), "%s", env);
    } else {
        /* <bundle>/Contents/MacOS/ArcXeVideoDecoder -> <bundle>/Contents/Resources/libvulkan_intel.dylib */
        char *slash;

        if (!dladdr((void *)&ArcXeVideoDecoder_CreateInstance, &me) || !me.dli_fname) {
            vd_log("cannot tell where this plug-in is");
            return;
        }
        snprintf(path, sizeof(path), "%s", me.dli_fname);
        slash = strrchr(path, '/');
        if (slash)
            *slash = 0;
        slash = strrchr(path, '/');
        if (!slash) {
            vd_log("%s is not inside a bundle", me.dli_fname);
            return;
        }
        snprintf(slash, sizeof(path) - (size_t)(slash - path), "/Resources/libvulkan_intel.dylib");
    }

    vd_ask_for_video();
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        vd_log("%s", dlerror());
        return;
    }
    int32_t (*negotiate)(uint32_t *) = (int32_t (*)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    vd_gipa_fn gipa = (vd_gipa_fn)dlsym(lib, "vk_icdGetInstanceProcAddr");
    uint32_t version = 5;
    if (!negotiate || !gipa || negotiate(&version) != 0 || version < 5) {
        vd_log("%s is not the Vulkan driver this was built for", path);
        return;
    }
    vd_log("driver %s", path);
    vd_driver_gipa = gipa;
}

/* FFmpeg's hwcontext_vulkan.c calls this by name; it never leaves this file's image. */
__attribute__((visibility("hidden"))) vd_void_fn vkGetInstanceProcAddr(void *instance, const char *name);
vd_void_fn vkGetInstanceProcAddr(void *instance, const char *name)
{
    pthread_once(&vd_driver_once, vd_driver_load);
    return vd_driver_gipa ? vd_driver_gipa(instance, name) : NULL;
}

/* ---- one Vulkan device for all of the process's sessions --------------------------------------------------- */

static pthread_mutex_t vd_device_lock = PTHREAD_MUTEX_INITIALIZER;
static AVBufferRef *vd_device;
static unsigned vd_device_users;

static AVBufferRef *vd_device_get(void)
{
    AVBufferRef *ref = NULL;

    pthread_mutex_lock(&vd_device_lock);
    if (!vd_device) {
        pthread_once(&vd_driver_once, vd_driver_load);
        if (vd_driver_gipa) {
            int r = av_hwdevice_ctx_create(&vd_device, AV_HWDEVICE_TYPE_VULKAN, NULL, NULL, 0);
            if (r < 0) {
                vd_log("no Vulkan device: %s", av_err2str(r));
                vd_device = NULL;
            }
        }
    }
    if (vd_device && (ref = av_buffer_ref(vd_device)))
        vd_device_users++;
    pthread_mutex_unlock(&vd_device_lock);
    return ref;
}

static void vd_device_put(AVBufferRef **ref)
{
    if (!*ref)
        return;
    pthread_mutex_lock(&vd_device_lock);
    av_buffer_unref(ref);
    if (--vd_device_users == 0)
        av_buffer_unref(&vd_device);
    pthread_mutex_unlock(&vd_device_lock);
}

/* ---- the decoder ------------------------------------------------------------------------------------------- */

struct vd {
    pthread_mutex_t lock;
    int lock_made;
    VTVideoDecoderSession session;
    FourCharCode codec;

    AVBufferRef *device;
    AVCodecContext *avctx;
    AVPacket *pkt;
    AVFrame *out;               /* what the decoder hands out */
    AVFrame *shown;             /* AV1: the picture the sample in work shows, if the decoder handed one out */
    AVFrame *cur;               /* the picture the sample in work decoded */
    AVFrame *sw;                /* the picture read back from the card */

    int shown_counts;           /* AV1 */
    int first_buffer;           /* H.265 asks for the picture first and for stand-ins of missing ones after;
                                   H.264 and AV1 ask for the picture last */
    int buffers;                /* asked for while this sample was decoded */
    int crop_left, crop_top;    /* as the decoder's output last said */

    int width, height, depth, full_range;       /* from the format description */
    CVPixelBufferPoolRef pool;                  /* own pool, when VideoToolbox's does not fit */
    OSType pool_format;
    int pool_width, pool_height;

    AVFrame *wrap;              /* a pixel buffer's rows, for FFmpeg to read the picture into */
    int no_direct;              /* FFmpeg refused that once */

    uint64_t samples, pictures, dropped, failed;
    uint64_t ns_decode, ns_read;                /* in FFmpeg's decoder; waiting for the engine and reading back */
};

static struct vd *vd_of(VTVideoDecoderRef dec)
{
    return (struct vd *)CMBaseObjectGetDerivedStorage((CMBaseObjectRef)dec);
}

static enum AVCodecID vd_codec_id(FourCharCode codec)
{
    switch (codec) {
    case 'avc1': case 'avc3': return AV_CODEC_ID_H264;
    case 'hvc1': case 'hev1': return AV_CODEC_ID_HEVC;
    case 'av01':              return AV_CODEC_ID_AV1;
    default:                  return AV_CODEC_ID_NONE;
    }
}

/* The decoder configuration record of the format description ("avcC", "hvcC", "av1C"), or NULL. */
static CFDataRef vd_config_record(CMFormatDescriptionRef fmt, FourCharCode codec)
{
    CFDictionaryRef atoms = CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
    CFStringRef key = vd_codec_id(codec) == AV_CODEC_ID_H264 ? CFSTR("avcC") :
                      vd_codec_id(codec) == AV_CODEC_ID_HEVC ? CFSTR("hvcC") : CFSTR("av1C");
    CFTypeRef v;

    if (!atoms || CFGetTypeID(atoms) != CFDictionaryGetTypeID())
        return NULL;
    v = CFDictionaryGetValue(atoms, key);
    if (v && CFGetTypeID(v) == CFArrayGetTypeID() && CFArrayGetCount(v) > 0)
        v = CFArrayGetValueAtIndex(v, 0);
    return v && CFGetTypeID(v) == CFDataGetTypeID() ? (CFDataRef)v : NULL;
}

/*
 * What the card's engine and Mesa decode: H.264 in 8 bits 4:2:0, H.265 Main and Main 10, AV1 Main in 8 or 10
 * bits without film grain. The record says which it is before a picture is seen, so that a stream of another
 * kind is refused when the session starts and VideoToolbox goes on to its next decoder. Returns the bit depth,
 * or 0 for a stream that is not taken.
 */
static int vd_stream_depth(FourCharCode codec, CFDataRef record, int width, int height)
{
    const uint8_t *p = record ? CFDataGetBytePtr(record) : NULL;
    CFIndex n = record ? CFDataGetLength(record) : 0;

    if (width < 16 || height < 16)
        return 0;
    switch (vd_codec_id(codec)) {
    case AV_CODEC_ID_H264:
        if (n < 4 || width > 4096 || height > 4096)
            return 0;
        switch (p[1]) {                 /* profile_idc */
        case 66: case 77: case 88: case 100:
            return 8;
        default:
            return 0;                   /* 10 bits, 4:2:2, 4:4:4, the scalable and multiview ones */
        }
    case AV_CODEC_ID_HEVC:
        if (n < 23 || width > 8192 || height > 8192)
            return 0;
        if ((p[1] & 0x1f) != 1 && (p[1] & 0x1f) != 2)   /* general_profile_idc: Main, Main 10 */
            return 0;
        if ((p[16] & 3) != 1)                           /* chroma_format_idc: 4:2:0 */
            return 0;
        if ((p[17] & 7) != (p[18] & 7))                 /* luma and chroma depth */
            return 0;
        return (p[17] & 7) == 0 ? 8 : (p[17] & 7) == 2 ? 10 : 0;
    case AV_CODEC_ID_AV1:
        if (n < 4 || width > 8192 || height > 8192)
            return 0;
        if ((p[1] >> 5) != 0)                           /* seq_profile: Main */
            return 0;
        if ((p[2] & 0x20) || (p[2] & 0x10))             /* twelve_bit, monochrome */
            return 0;
        if ((p[2] & 0x0c) != 0x0c)                      /* 4:2:0 */
            return 0;
        return (p[2] & 0x40) ? 10 : 8;
    default:
        return 0;
    }
}

static OSType vd_pixel_format(int depth, int full_range)
{
    if (depth > 8)
        return full_range ? kCVPixelFormatType_420YpCbCr10BiPlanarFullRange : kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    return full_range ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
}

static CFDictionaryRef vd_buffer_attributes(OSType format, int width, int height)
{
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int32_t f = (int32_t)format;
    CFNumberRef nf = CFNumberCreate(NULL, kCFNumberSInt32Type, &f);
    CFNumberRef nw = CFNumberCreate(NULL, kCFNumberIntType, &width);
    CFNumberRef nh = CFNumberCreate(NULL, kCFNumberIntType, &height);

    CFDictionarySetValue(d, kCVPixelBufferPixelFormatTypeKey, nf);
    CFDictionarySetValue(d, kCVPixelBufferWidthKey, nw);
    CFDictionarySetValue(d, kCVPixelBufferHeightKey, nh);
    CFDictionarySetValue(d, kCVPixelBufferIOSurfacePropertiesKey, empty);
    CFRelease(nf); CFRelease(nw); CFRelease(nh); CFRelease(empty);
    return d;
}

static enum AVPixelFormat vd_get_format(AVCodecContext *c, const enum AVPixelFormat *list)
{
    (void)c;
    for (; *list != AV_PIX_FMT_NONE; list++)
        if (*list == AV_PIX_FMT_VULKAN)
            return *list;
    vd_log("FFmpeg has no Vulkan decode for this stream");
    return AV_PIX_FMT_NONE;             /* no decoding in software here: VideoToolbox has its own for that */
}

static int vd_get_buffer(AVCodecContext *c, AVFrame *f, int flags)
{
    struct vd *d = c->opaque;
    int r = avcodec_default_get_buffer2(c, f, flags);

    if (r < 0)
        return r;
    if (f->format == AV_PIX_FMT_VULKAN) {
        if (!(d->first_buffer && d->buffers)) {
            av_frame_unref(d->cur);
            if (av_frame_ref(d->cur, f) < 0)
                av_frame_unref(d->cur);
        }
        d->buffers++;
    }
    return 0;
}

static void vd_close(struct vd *d)
{
    if (d->avctx)
        avcodec_free_context(&d->avctx);
    av_packet_free(&d->pkt);
    av_frame_free(&d->out);
    av_frame_free(&d->shown);
    av_frame_free(&d->cur);
    av_frame_free(&d->sw);
    av_frame_free(&d->wrap);
    vd_device_put(&d->device);
    if (d->pool) {
        CVPixelBufferPoolRelease(d->pool);
        d->pool = NULL;
    }
}

static OSStatus vd_start_session(VTVideoDecoderRef dec, VTVideoDecoderSession session, CMVideoFormatDescriptionRef fmt)
{
    struct vd *d = vd_of(dec);
    FourCharCode codec = CMFormatDescriptionGetMediaSubType(fmt);
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
    CFDataRef record = vd_config_record(fmt, codec);
    CFTypeRef full = CMFormatDescriptionGetExtension(fmt, kCMFormatDescriptionExtension_FullRangeVideo);
    const AVCodec *codec_impl = avcodec_find_decoder(vd_codec_id(codec));
    OSStatus err = kVTVideoDecoderUnsupportedDataFormatErr;
    CFDictionaryRef attrs;
    int r;

    pthread_mutex_lock(&d->lock);
    vd_close(d);
    d->session = session;
    d->codec = codec;
    d->width = dim.width;
    d->height = dim.height;
    d->full_range = full && CFGetTypeID(full) == CFBooleanGetTypeID() && CFBooleanGetValue(full);
    d->depth = vd_stream_depth(codec, record, dim.width, dim.height);
    d->crop_left = d->crop_top = 0;
    d->no_direct = 0;
    if (!codec_impl || !d->depth) {
        vd_log("not taken: %c%c%c%c %dx%d%s", codec >> 24, codec >> 16, codec >> 8, codec, dim.width, dim.height,
               record ? "" : ", no configuration record");
        goto fail;
    }

    err = kVTVideoDecoderNotAvailableNowErr;
    if (!(d->device = vd_device_get()))
        goto fail;

    err = kVTAllocationFailedErr;
    d->pkt = av_packet_alloc();
    d->out = av_frame_alloc();
    d->shown = av_frame_alloc();
    d->cur = av_frame_alloc();
    d->sw = av_frame_alloc();
    d->wrap = av_frame_alloc();
    d->avctx = avcodec_alloc_context3(codec_impl);
    if (!d->pkt || !d->out || !d->shown || !d->cur || !d->sw || !d->wrap || !d->avctx)
        goto fail;
    d->avctx->extradata_size = (int)CFDataGetLength(record);
    d->avctx->extradata = av_mallocz((size_t)d->avctx->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!d->avctx->extradata)
        goto fail;
    memcpy(d->avctx->extradata, CFDataGetBytePtr(record), (size_t)d->avctx->extradata_size);
    d->avctx->opaque = d;
    d->avctx->thread_count = 1;         /* the picture must be decoded when avcodec_send_packet returns */
    d->avctx->get_format = vd_get_format;
    d->avctx->get_buffer2 = vd_get_buffer;
    d->avctx->hw_device_ctx = av_buffer_ref(d->device);
    if (!d->avctx->hw_device_ctx)
        goto fail;
    d->shown_counts = codec_impl->id == AV_CODEC_ID_AV1;
    d->first_buffer = codec_impl->id == AV_CODEC_ID_HEVC;
    if (codec_impl->id == AV_CODEC_ID_AV1)      /* FFmpeg's Vulkan AV1 wants to be told that grain is not its job */
        d->avctx->export_side_data |= AV_CODEC_EXPORT_DATA_FILM_GRAIN;

    err = kVTVideoDecoderUnsupportedDataFormatErr;
    r = avcodec_open2(d->avctx, codec_impl, NULL);
    if (r < 0) {
        vd_log("FFmpeg does not open the decoder: %s", av_err2str(r));
        goto fail;
    }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    r = d->avctx->properties & FF_CODEC_PROPERTY_FILM_GRAIN;   /* deprecated in FFmpeg 8, and the only early word on it */
#pragma clang diagnostic pop
    if (r) {
        vd_log("not taken: AV1 with film grain");
        goto fail;
    }

    attrs = vd_buffer_attributes(vd_pixel_format(d->depth, d->full_range), d->width, d->height);
    err = VTDecoderSessionSetPixelBufferAttributes(session, attrs);
    CFRelease(attrs);
    if (err) {
        vd_log("VideoToolbox does not take the pixel buffer attributes: %d", (int)err);
        goto fail;
    }
    vd_log("session: %c%c%c%c %dx%d, %d bits%s", codec >> 24, codec >> 16, codec >> 8, codec, d->width, d->height,
           d->depth, d->full_range ? ", full range" : "");
    pthread_mutex_unlock(&d->lock);
    return noErr;

fail:
    vd_close(d);
    pthread_mutex_unlock(&d->lock);
    return err;
}

/* A pixel buffer of the format and size the picture has: from VideoToolbox's pool if that fits, else an own. */
static CVPixelBufferRef vd_pixel_buffer(struct vd *d, OSType format, int width, int height)
{
    CVPixelBufferPoolRef pool = VTDecoderSessionGetPixelBufferPool(d->session);
    CVPixelBufferRef pb = NULL;

    if (pool && CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &pb) == kCVReturnSuccess && pb) {
        if (CVPixelBufferGetPixelFormatType(pb) == format && (int)CVPixelBufferGetWidth(pb) == width &&
            (int)CVPixelBufferGetHeight(pb) == height)
            return pb;
        CVPixelBufferRelease(pb);
        pb = NULL;
    }
    if (d->pool && (d->pool_format != format || d->pool_width != width || d->pool_height != height)) {
        CVPixelBufferPoolRelease(d->pool);
        d->pool = NULL;
    }
    if (!d->pool) {
        CFDictionaryRef attrs = vd_buffer_attributes(format, width, height);
        CVReturn r = CVPixelBufferPoolCreate(NULL, NULL, attrs, &d->pool);
        CFRelease(attrs);
        if (r != kCVReturnSuccess)
            return NULL;
        d->pool_format = format;
        d->pool_width = width;
        d->pool_height = height;
        vd_log("own pixel buffer pool: %dx%d", width, height);
    }
    CVPixelBufferPoolCreatePixelBuffer(NULL, d->pool, &pb);
    return pb;
}

static void vd_not_freed(void *opaque, uint8_t *data)
{
    (void)opaque; (void)data;
}

/*
 * Reads the picture back from the card into a pixel buffer, the part of it that is shown: width x height
 * from (left, top). Both are two planes, luma and interleaved chroma, 8 bits or 16 per sample.
 *
 * FFmpeg reads into the pixel buffer's own rows when the shown part starts at the picture's corner, which is
 * nearly always. Otherwise, or if FFmpeg refuses such a destination, the whole picture is read into memory of
 * this decoder's and the part copied from there.
 *
 * FFmpeg 8.0 has two ways back from the card (vulkan_transfer_frame in its hwcontext_vulkan.c). It has the
 * card copy the picture into a buffer of its own that stays mapped, and copies the rows from there; or, when
 * the destination's planes are one or two blocks of memory, it has the driver take those pages as the buffer
 * (a host pointer) and the card write into them. The second sounds better and is slower here, measured: the
 * pages of every picture are pinned and bound and let go again (1080p H.264: 7.6 ms a picture against 5.4).
 * FFmpeg decides by how many blocks the destination names, so the pixel buffer's two planes are named as
 * three, the third empty, which is neither of the layouts it takes pages from. Should a later FFmpeg decide
 * otherwise the pictures are the same, and should it refuse, the own memory is next.
 */
static OSStatus vd_picture_out(struct vd *d, AVFrame *hw, int left, int top, int width, int height, CVPixelBufferRef *out)
{
    AVHWFramesContext *fc = hw->hw_frames_ctx ? (AVHWFramesContext *)hw->hw_frames_ctx->data : NULL;
    const AVPixFmtDescriptor *desc;
    CVPixelBufferRef pb;
    uint8_t *base[2];
    size_t stride[2];
    OSStatus status = noErr;
    uint64_t t0;
    int depth, bytes, r = -1;

    if (!fc || (fc->sw_format != AV_PIX_FMT_NV12 && fc->sw_format != AV_PIX_FMT_P010))
        return kVTVideoDecoderUnsupportedDataFormatErr;
    desc = av_pix_fmt_desc_get(fc->sw_format);
    depth = desc->comp[0].depth;
    bytes = depth > 8 ? 2 : 1;
    left &= ~1;
    top &= ~1;
    if (width <= 0 || height <= 0 || left + width > fc->width || top + height > fc->height)
        return kVTVideoDecoderBadDataErr;
    hw->width = fc->width;
    hw->height = fc->height;

    pb = vd_pixel_buffer(d, vd_pixel_format(depth, d->full_range), width, height);
    if (!pb)
        return kVTAllocationFailedErr;
    if (CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
        CVPixelBufferRelease(pb);
        return kVTAllocationFailedErr;
    }
    for (int plane = 0; plane < 2; plane++) {
        int rows = plane ? (height + 1) / 2 : height;
        size_t row_bytes = (size_t)(plane ? (width + 1) / 2 * 2 : width) * (size_t)bytes;

        base[plane] = CVPixelBufferGetBaseAddressOfPlane(pb, (size_t)plane);
        stride[plane] = CVPixelBufferGetBytesPerRowOfPlane(pb, (size_t)plane);
        if (!base[plane] || stride[plane] < row_bytes || stride[plane] > INT_MAX ||
            (int)CVPixelBufferGetHeightOfPlane(pb, (size_t)plane) < rows) {
            status = kVTVideoDecoderMalfunctionErr;
            goto done;
        }
    }

    t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!left && !top && !d->no_direct) {
        AVFrame *w = d->wrap;

        w->format = fc->sw_format;
        w->width = width;
        w->height = height;
        for (int plane = 0; plane < 2; plane++) {
            int rows = plane ? (height + 1) / 2 : height;

            w->data[plane] = base[plane];
            w->linesize[plane] = (int)stride[plane];
            w->buf[plane] = av_buffer_create(base[plane], stride[plane] * (size_t)rows, vd_not_freed, NULL, 0);
        }
        w->buf[2] = av_buffer_create(base[1], 0, vd_not_freed, NULL, 0);
        r = (w->buf[0] && w->buf[1] && w->buf[2]) ? av_hwframe_transfer_data(w, hw, 0) : AVERROR(ENOMEM);
        av_frame_unref(w);
        if (r < 0) {
            vd_log("FFmpeg does not read into the pixel buffer (%s): reading into own memory from here on", av_err2str(r));
            d->no_direct = 1;
        }
    }
    if (r < 0) {
        if (!d->sw->buf[0] || d->sw->format != fc->sw_format || d->sw->width != fc->width || d->sw->height != fc->height) {
            av_frame_unref(d->sw);
            d->sw->format = fc->sw_format;
            d->sw->width = fc->width;
            d->sw->height = fc->height;
            if (av_frame_get_buffer(d->sw, 0) < 0) {
                status = kVTAllocationFailedErr;
                goto done;
            }
        }
        r = av_hwframe_transfer_data(d->sw, hw, 0);
        if (r < 0) {
            vd_log("the picture does not come back from the card: %s", av_err2str(r));
            status = kVTVideoDecoderMalfunctionErr;
            goto done;
        }
        for (int plane = 0; plane < 2; plane++) {
            int rows = plane ? (height + 1) / 2 : height;
            size_t row_bytes = (size_t)(plane ? (width + 1) / 2 * 2 : width) * (size_t)bytes;
            const uint8_t *src = d->sw->data[plane] + (size_t)(plane ? top / 2 : top) * (size_t)d->sw->linesize[plane] +
                                 (size_t)left * (size_t)bytes;

            for (int y = 0; y < rows; y++)
                memcpy(base[plane] + (size_t)y * stride[plane], src + (size_t)y * (size_t)d->sw->linesize[plane], row_bytes);
        }
    }
    d->ns_read += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;

done:
    CVPixelBufferUnlockBaseAddress(pb, 0);
    if (status != noErr) {
        CVPixelBufferRelease(pb);
        return status;
    }
    /* Colour and shape VideoToolbox attaches itself, from the format description; this one it leaves to the decoder. */
    CVBufferSetAttachment(pb, kCVImageBufferChromaSubsamplingKey, kCVImageBufferChromaSubsampling_420, kCVAttachmentMode_ShouldPropagate);
    *out = pb;
    return noErr;
}

static OSStatus vd_decode_frame(VTVideoDecoderRef dec, VTVideoDecoderFrame frame, CMSampleBufferRef sample,
                                VTDecodeFrameFlags flags, VTDecodeInfoFlags *info_out)
{
    struct vd *d = vd_of(dec);
    CMBlockBufferRef block = CMSampleBufferGetDataBuffer(sample);
    size_t len = block ? CMBlockBufferGetDataLength(block) : 0;
    CVPixelBufferRef pb = NULL;
    OSStatus status = noErr;
    VTDecodeInfoFlags info = 0;
    int r;

    pthread_mutex_lock(&d->lock);
    if (!d->avctx) {
        pthread_mutex_unlock(&d->lock);
        return kVTVideoDecoderMalfunctionErr;
    }
    d->samples++;
    d->buffers = 0;
    av_frame_unref(d->cur);
    av_frame_unref(d->shown);

    if (!len || len > INT_MAX / 2 || av_new_packet(d->pkt, (int)len) < 0) {
        status = len ? kVTAllocationFailedErr : kVTVideoDecoderBadDataErr;
    } else if (CMBlockBufferCopyDataBytes(block, 0, len, d->pkt->data) != kCMBlockBufferNoErr) {
        status = kVTVideoDecoderBadDataErr;
    } else {
        uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);

        r = avcodec_send_packet(d->avctx, d->pkt);
        if (r < 0) {
            vd_log("sample %llu: %s", (unsigned long long)d->samples, av_err2str(r));
            status = kVTVideoDecoderBadDataErr;
        }
        /*
         * The decoder's own output must be taken or it stops taking packets. Only AV1's is of use: a sample
         * there may show a picture decoded earlier and decode none.
         */
        while (avcodec_receive_frame(d->avctx, d->out) >= 0) {
            d->crop_left = (int)d->out->crop_left;
            d->crop_top = (int)d->out->crop_top;
            if (d->shown_counts && !d->shown->buf[0])
                av_frame_move_ref(d->shown, d->out);
            else
                av_frame_unref(d->out);
        }
        d->ns_decode += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    }
    av_packet_unref(d->pkt);

    if (status == noErr && !(flags & kVTDecodeFrame_DoNotOutputFrame)) {
        if (d->shown->buf[0] && d->shown->format == AV_PIX_FMT_VULKAN)
            status = vd_picture_out(d, d->shown, 0, 0, d->shown->width, d->shown->height, &pb);
        else if (d->cur->buf[0] && d->cur->format == AV_PIX_FMT_VULKAN)
            status = vd_picture_out(d, d->cur, d->crop_left, d->crop_top, d->avctx->width, d->avctx->height, &pb);
    }
    av_frame_unref(d->cur);
    av_frame_unref(d->shown);

    if (status != noErr) {
        d->failed++;
    } else if (!pb) {
        info |= kVTDecodeInfo_FrameDropped;
        d->dropped++;
    } else {
        d->pictures++;
    }
    pthread_mutex_unlock(&d->lock);

    if (info_out)
        *info_out = info;
    VTDecoderSessionEmitDecodedFrame(d->session, frame, status, info, pb);
    if (pb)
        CVPixelBufferRelease(pb);
    return noErr;
}

static Boolean vd_can_accept(VTVideoDecoderRef dec, CMFormatDescriptionRef fmt)
{
    struct vd *d = vd_of(dec);
    FourCharCode codec = CMFormatDescriptionGetMediaSubType(fmt);
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(fmt);
    int depth = vd_stream_depth(codec, vd_config_record(fmt, codec), dim.width, dim.height);
    Boolean yes;

    /* FFmpeg's decoders take new parameter sets as they come; a pixel buffer of another kind is another session. */
    pthread_mutex_lock(&d->lock);
    yes = d->avctx && vd_codec_id(codec) == vd_codec_id(d->codec) && depth == d->depth &&
          dim.width == d->width && dim.height == d->height;
    pthread_mutex_unlock(&d->lock);
    return yes;
}

/*
 * The one property this decoder has: that it is a hardware decoder. Programs ask the session for it and some
 * (browsers) go back to their own software decoder when the answer is not yes. VideoToolbox hands the question
 * on only for properties named here.
 */
static OSStatus vd_copy_supported_properties(VTVideoDecoderRef dec, CFDictionaryRef *out)
{
    const void *keys[] = { kVTPropertyTypeKey, kVTPropertyReadWriteStatusKey };
    const void *values[] = { kVTPropertyType_Boolean, kVTPropertyReadWriteStatus_ReadOnly };
    CFDictionaryRef about, all;
    const void *name = kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder;

    (void)dec;
    if (!out)
        return kVTParameterErr;
    about = CFDictionaryCreate(NULL, keys, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    all = CFDictionaryCreate(NULL, &name, (const void **)&about, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(about);
    *out = all;
    return noErr;
}

static void vd_log_key(const char *what, CFStringRef key)
{
    char name[128] = "?";

    if (vd_logging() <= 0)
        return;
    if (key)
        CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
    vd_log("%s %s", what, name);
}

static OSStatus vd_copy_property(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef allocator, void *value_out)
{
    (void)obj; (void)allocator;
    if (key && value_out && CFEqual(key, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder)) {
        *(CFTypeRef *)value_out = CFRetain(kCFBooleanTrue);
        return noErr;
    }
    vd_log_key("asked for property", key);
    return kVTPropertyNotSupportedErr;
}

static OSStatus vd_set_property(CMBaseObjectRef obj, CFStringRef key, CFTypeRef value)
{
    (void)obj; (void)value;
    vd_log_key("given property", key);
    return kVTPropertyNotSupportedErr;
}

static CFStringRef vd_copy_debug_description(CMBaseObjectRef obj)
{
    struct vd *d = CMBaseObjectGetDerivedStorage(obj);

    return CFStringCreateWithFormat(NULL, NULL, CFSTR("<ArcXeVideoDecoder %p: %dx%d, %llu samples, %llu pictures>"),
                                    (void *)obj, d->width, d->height, (unsigned long long)d->samples,
                                    (unsigned long long)d->pictures);
}

static void vd_finalize(CMBaseObjectRef obj)
{
    struct vd *d = CMBaseObjectGetDerivedStorage(obj);

    if (d->avctx)
        vd_log("session ends: %llu samples, %llu pictures, %llu not shown, %llu failed; %.1f ms in the decoder, "
               "%.1f ms waiting for the card and reading pictures back%s", (unsigned long long)d->samples, (unsigned long long)d->pictures,
               (unsigned long long)d->dropped, (unsigned long long)d->failed, (double)d->ns_decode / 1e6,
               (double)d->ns_read / 1e6, d->no_direct ? " (through own memory)" : "");
    vd_close(d);
    if (d->lock_made) {
        pthread_mutex_destroy(&d->lock);
        d->lock_made = 0;
    }
}

static const CMBaseClass vd_base_class = {
    .version = 1,
    .derivedStorageSize = sizeof(struct vd),
    .finalize = vd_finalize,
    .copyDebugDescription = vd_copy_debug_description,
    .copyProperty = vd_copy_property,
    .setProperty = vd_set_property,
};

static const VTVideoDecoderClass vd_decoder_class = {
    .version = 1,
    .startSession = vd_start_session,
    .decodeFrame = vd_decode_frame,
    .copySupportedPropertyDictionary = vd_copy_supported_properties,
    .canAcceptFormatDescription = vd_can_accept,
};

static const VTVideoDecoderVTable vd_vtable = {
    .base = { NULL, &vd_base_class },
    .videoDecoderClass = &vd_decoder_class,
};

static void vd_ffmpeg_quiet(void)
{
    av_log_set_level(vd_logging() >= 2 ? AV_LOG_VERBOSE : AV_LOG_QUIET);
}

OSStatus ArcXeVideoDecoder_CreateInstance(FourCharCode codecType, CFAllocatorRef allocator, VTVideoDecoderRef *out)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    CMBaseObjectRef obj = NULL;
    struct vd *d;
    OSStatus err;

    if (!out)
        return kVTParameterErr;
    *out = NULL;
    if (vd_codec_id(codecType) == AV_CODEC_ID_NONE)
        return kVTVideoDecoderUnsupportedDataFormatErr;
    pthread_once(&once, vd_ffmpeg_quiet);
    err = CMDerivedObjectCreate(allocator, &vd_vtable.base, VTVideoDecoderGetClassID(), &obj);
    if (err || !obj)
        return err ? err : kVTAllocationFailedErr;
    d = CMBaseObjectGetDerivedStorage(obj);
    if (pthread_mutex_init(&d->lock, NULL) != 0) {
        CFRelease(obj);
        return kVTAllocationFailedErr;
    }
    d->lock_made = 1;
    d->codec = codecType;
    *out = (VTVideoDecoderRef)obj;
    return noErr;
}
