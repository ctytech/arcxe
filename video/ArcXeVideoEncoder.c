/*
 * ArcXeVideoEncoder: a VideoToolbox encoder on the card's video engines, for H.264, H.265 and AV1.
 *
 * A program that asks VideoToolbox to compress video gets an object made by ArcXeVideoEncoder_CreateInstance
 * below, in its own process (video/ArcXeVideoRegister.c is how VideoToolbox comes to know of it), sets
 * properties on it and hands it one pixel buffer after the other. The way to the card is the one
 * tests/video/encode.sh proved with the ffmpeg program: FFmpeg's h264_vulkan, hevc_vulkan and av1_vulkan write the
 * parameter sets and slice headers (for AV1: the sequence header, and Mesa's driver the frame headers) and keep
 * the reference pictures, Mesa's driver builds the engine's commands,
 * the kext's video engine runs them. What this file adds is VideoToolbox's side (video/vt_abi.h): its
 * properties turned into an encoder's settings, a pixel buffer put into the card's memory, and the bytes that
 * come back made into the sample buffer a program expects.
 *
 * What is not obvious here.
 *
 * The FFmpeg encoder is opened at the first picture, not when the session starts: a program sets the bit rate,
 * the profile, the key picture interval and the frame rate after it made the session, and an FFmpeg encoder
 * takes them when it is opened and not later. For the same reason a property that changes while pictures are
 * coming means a new encoder, which begins with a key picture and its own parameter sets. Programs that send
 * video over a network change the bit rate all the time, so that one is taken up without ado only where a key
 * picture comes anyway, or when it moves by more than a quarter; smaller steps wait for the next key picture.
 *
 * Every picture comes back before encodeFrame returns: no B-pictures are made (Mesa's encoders for this card
 * were not tried with them) and FFmpeg is told to work on one picture at a time. completeFrames therefore has
 * nothing to wait for; should FFmpeg hold a picture back all the same, it is drained and flushed there.
 *
 * FFmpeg writes a stream with start codes and its parameter sets in front; a program gets what Apple's encoders
 * give: each unit behind its length, the parameter sets in the format description and not in the samples.
 * AV1 has no start codes: a packet is a row of OBUs, each with its size, and so is a sample; the format
 * description carries the sequence header in an "av1C" record, as a file's sample entry does, and a key
 * picture's sample begins with the sequence header as well. Temporal delimiters and padding are left out.
 *
 * The rate control of these encoders is the HuC firmware's. Without it Mesa has a constant quantizer only: an
 * encoder that cannot be opened at a bit rate is opened at a constant quantizer instead, and says so
 * (ARCXE_VIDEO_LOG=1).
 */
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>

#include "arcxe_video.h"
#include "vt_abi.h"

OSStatus ARCXE_EXPORT ArcXeVideoEncoder_CreateInstance(FourCharCode codecType, CFAllocatorRef allocator,
                                                       VTVideoEncoderRef *out);

#define VE_PENDING 64                   /* pictures FFmpeg may hold at once; it holds none as it is set up */
#define VE_DEFAULT_QP 26
#define VE_DEFAULT_FPS 30.0

/* What the program asked for. Taken when an FFmpeg encoder is opened. */
struct ve_wish {
    int profile;                        /* AV_PROFILE_*, or AV_PROFILE_UNKNOWN: High, or Main as the pictures are */
    int depth;                          /* 8 or 10 if the profile says, 0: as the pictures come */
    int64_t bitrate;                    /* bits a second; 0: none asked for */
    int constant;                       /* the rate is to be held, not averaged */
    int64_t peak;                       /* bits a second from a data rate limit; 0: none */
    double quality;                     /* 0 to 1; below 0: none asked for */
    int gop;                            /* pictures from one key picture to the next; 0: none asked for */
    double gop_seconds;                 /* the same in seconds; 0: none */
    double fps;                         /* 0: none asked for */
    int all_key;                        /* no temporal compression */
    int cavlc;                          /* H.264 */
    int primaries, transfer, matrix;    /* H.273 code points; 2: not said */
    int par_h, par_v;                   /* 0: square */
    int realtime;
};

struct ve_pending {
    VTVideoEncoderFrame token;
    CMTime pts, duration;
};

struct ve_out {
    VTVideoEncoderFrame token;
    OSStatus status;
    CMSampleBufferRef sample;
};

struct ve {
    pthread_mutex_t lock;
    int lock_made;
    VTVideoEncoderSession session;
    FourCharCode codec;
    enum AVCodecID id;
    int width, height;

    struct ve_wish wish, opened;
    CFTypeRef said[4];                  /* colour primaries, transfer function, matrix and pixel shape as the
                                           program gave them: VideoToolbox asks for them back when it makes the
                                           format description */

    AVBufferRef *device;
    AVBufferRef *frames;                /* pictures in the card's memory, as the encoder takes them */
    AVCodecContext *avctx;
    AVFrame *wrap;                      /* a pixel buffer's rows, for FFmpeg to read */
    AVPacket *pkt;
    OSType opened_format;               /* the pixel buffers' format the encoder was opened for */
    int opened_gop;
    CMVideoFormatDescriptionRef format;

    struct ve_pending pending[VE_PENDING];
    unsigned head, count;
    int64_t counter;                    /* pictures given to this FFmpeg encoder */

    uint64_t pictures_in, pictures_out, key_pictures, failed, bytes, opens;
    uint64_t ns_upload, ns_encode;
};

static struct ve *ve_of(VTVideoEncoderRef enc)
{
    return (struct ve *)CMBaseObjectGetDerivedStorage((CMBaseObjectRef)enc);
}

static enum AVCodecID ve_codec_id(FourCharCode codec)
{
    switch (codec) {
#if ARCXE_VIDEO_H26X
    case 'avc1': return AV_CODEC_ID_H264;
    case 'hvc1': return AV_CODEC_ID_HEVC;
#endif
    case 'av01': return AV_CODEC_ID_AV1;
    default:     return AV_CODEC_ID_NONE;
    }
}

static int ve_format_depth(OSType format)
{
    switch (format) {
    case kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange:
    case kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:
        return 8;
    case kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange:
    case kCVPixelFormatType_420YpCbCr10BiPlanarFullRange:
        return 10;
    default:
        return 0;
    }
}

static int ve_format_full_range(OSType format)
{
    return format == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange || format == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange;
}

/*
 * The pixel buffers this encoder takes: two planes, 4:2:0, at the session's size. VideoToolbox converts what
 * the program hands in. H.264 is 8 bits here; H.265 takes 8 or 10 and makes Main or Main 10 of them, unless
 * the program named the profile, in which case the buffers are asked for at that depth. AV1 takes 8 or 10: its
 * Main profile has both.
 */
static OSStatus ve_set_buffer_attributes(struct ve *e)
{
    static const int32_t all[] = { kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                   kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr10BiPlanarFullRange };
    int first = 0, n = 4;
    CFMutableArrayRef formats = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef nw = CFNumberCreate(NULL, kCFNumberIntType, &e->width);
    CFNumberRef nh = CFNumberCreate(NULL, kCFNumberIntType, &e->height);
    OSStatus err;

    if (e->id == AV_CODEC_ID_H264 || e->wish.depth == 8)
        n = 2;
    else if (e->wish.depth == 10)
        first = 2;
    for (int i = first; i < n; i++) {
        CFNumberRef f = CFNumberCreate(NULL, kCFNumberSInt32Type, &all[i]);
        CFArrayAppendValue(formats, f);
        CFRelease(f);
    }
    CFDictionarySetValue(d, kCVPixelBufferPixelFormatTypeKey, formats);
    CFDictionarySetValue(d, kCVPixelBufferWidthKey, nw);
    CFDictionarySetValue(d, kCVPixelBufferHeightKey, nh);
    err = VTEncoderSessionSetPixelBufferAttributes(e->session, d);
    CFRelease(formats); CFRelease(nw); CFRelease(nh); CFRelease(d);
    return err;
}

/* ---- from FFmpeg's stream to a program's sample ------------------------------------------------------------ */

/*
 * The next unit of a stream with start codes, from *pos on: where it begins and how long it is. 0 at the end.
 * (A unit ends in a set bit, so zeros before the next start code are not part of it.)
 */
static int ve_next_unit(const uint8_t *d, size_t n, size_t *pos, const uint8_t **unit, size_t *len)
{
    size_t i = *pos, start, end;

    while (i + 3 <= n && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1))
        i++;
    if (i + 3 > n)
        return 0;
    start = i += 3;
    while (i + 3 <= n && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1))
        i++;
    end = i + 3 <= n ? i : n;
    *pos = end;
    while (end > start && d[end - 1] == 0)
        end--;
    *unit = d + start;
    *len = end - start;
    return end > start;
}

/* Is the unit a parameter set (or an access unit delimiter)? Those are not put into samples. */
static int ve_unit_is_parameters(enum AVCodecID id, const uint8_t *unit)
{
    if (id == AV_CODEC_ID_H264) {
        int t = unit[0] & 0x1f;
        return t == 7 || t == 8 || t == 9;
    } else {
        int t = (unit[0] >> 1) & 0x3f;
        return t >= 32 && t <= 35;
    }
}

/* ---- AV1: a row of OBUs ------------------------------------------------------------------------------------- */

#define VE_OBU_SEQUENCE_HEADER 1
#define VE_OBU_TEMPORAL_DELIMITER 2
#define VE_OBU_TILE_LIST 8
#define VE_OBU_PADDING 15

/*
 * The next OBU of a row of them, from *pos on: its type, where it begins (its header) and how long it is with
 * header and size, and where what it holds begins and how long that is. 0 at the end or at a damaged one.
 */
static int ve_next_obu(const uint8_t *d, size_t n, size_t *pos, int *type, const uint8_t **obu, size_t *obu_len,
                       const uint8_t **payload, size_t *payload_len)
{
    size_t i = *pos, size = 0;
    int has_size;

    if (i >= n || (d[i] & 0x80))
        return 0;
    *obu = d + i;
    *type = (d[i] >> 3) & 15;
    has_size = (d[i] >> 1) & 1;
    i += (d[i] & 4) ? 2 : 1;
    if (i > n)
        return 0;
    if (has_size) {
        int shift = 0, more = 1;

        while (more) {
            if (i >= n || shift > 28)
                return 0;
            size |= (size_t)(d[i] & 0x7f) << shift;
            more = d[i++] & 0x80;
            shift += 7;
        }
        if (size > n - i)
            return 0;
    } else {
        size = n - i;
    }
    *payload = d + i;
    *payload_len = size;
    *obu_len = (size_t)(d + i + size - *obu);
    *pos = i + size;
    return 1;
}

struct ve_bits {
    const uint8_t *d;
    size_t bits, at;
};

/* The next count bits, first bit highest; zeros past the end. */
static uint32_t ve_bits(struct ve_bits *b, int count)
{
    uint32_t v = 0;

    while (count-- > 0) {
        v <<= 1;
        if (b->at < b->bits)
            v |= (b->d[b->at >> 3] >> (7 - (b->at & 7))) & 1;
        b->at++;
    }
    return v;
}

/* AV1's uvlc(): as many zeros as there are bits after the one that ends them. */
static void ve_skip_uvlc(struct ve_bits *b)
{
    int zeros = 0;

    while (b->at < b->bits && !ve_bits(b, 1))
        zeros++;
    if (zeros < 32)
        ve_bits(b, zeros);
}

/*
 * The four bytes an "av1C" record begins with, read out of a sequence header (AV1's specification, 5.5; the
 * record: AV1 Codec ISO Media File Format Binding, 2.3): profile, level and tier of the first operating point,
 * and what the pictures are made of. 0 if the header ends before that was said.
 */
static int ve_av1c_head(const uint8_t *seq, size_t len, uint8_t head[4])
{
    struct ve_bits b = { seq, len * 8, 0 };
    uint32_t profile, level = 0, tier = 0, reduced, high_bitdepth, twelve = 0, mono = 0, sub_x = 1, sub_y = 1, position = 0;
    uint32_t model = 0, delay = 0, model_length = 0, order_hint, n;

    profile = ve_bits(&b, 3);
    ve_bits(&b, 1);                                             /* still_picture */
    reduced = ve_bits(&b, 1);
    if (reduced) {
        level = ve_bits(&b, 5);
    } else {
        if (ve_bits(&b, 1)) {                                   /* timing_info_present_flag */
            ve_bits(&b, 32);
            ve_bits(&b, 32);
            if (ve_bits(&b, 1))
                ve_skip_uvlc(&b);
            model = ve_bits(&b, 1);
            if (model) {
                model_length = ve_bits(&b, 5) + 1;
                ve_bits(&b, 32);
                ve_bits(&b, 10);
            }
        }
        delay = ve_bits(&b, 1);
        n = ve_bits(&b, 5) + 1;
        for (uint32_t i = 0; i < n; i++) {
            uint32_t l, t = 0;

            ve_bits(&b, 12);
            l = ve_bits(&b, 5);
            if (l > 7)
                t = ve_bits(&b, 1);
            if (model && ve_bits(&b, 1)) {
                ve_bits(&b, (int)model_length);
                ve_bits(&b, (int)model_length);
                ve_bits(&b, 1);
            }
            if (delay && ve_bits(&b, 1))
                ve_bits(&b, 4);
            if (i == 0) {
                level = l;
                tier = t;
            }
        }
    }
    n = ve_bits(&b, 4) + 1;                                     /* the bits of a width, of a height */
    n += ve_bits(&b, 4) + 1;
    ve_bits(&b, (int)n);
    if (!reduced && ve_bits(&b, 1))                             /* frame_id_numbers_present_flag */
        ve_bits(&b, 7);
    ve_bits(&b, 3);                                             /* 128x128, filter intra, intra edge filter */
    if (!reduced) {
        ve_bits(&b, 4);                                         /* interintra, masked, warped, dual filter */
        order_hint = ve_bits(&b, 1);
        if (order_hint)
            ve_bits(&b, 2);
        n = ve_bits(&b, 1) ? 2 : ve_bits(&b, 1);                /* seq_force_screen_content_tools */
        if (n > 0 && !ve_bits(&b, 1))
            ve_bits(&b, 1);
        if (order_hint)
            ve_bits(&b, 3);
    }
    ve_bits(&b, 3);                                             /* superres, cdef, restoration */
    high_bitdepth = ve_bits(&b, 1);
    if (profile == 2 && high_bitdepth)
        twelve = ve_bits(&b, 1);
    if (profile != 1)
        mono = ve_bits(&b, 1);
    n = 0;
    if (ve_bits(&b, 1)) {                                       /* color_description_present_flag */
        n = ve_bits(&b, 24);
    }
    if (mono) {
        ve_bits(&b, 1);
    } else if (n == ((1u << 16) | (13u << 8) | 0)) {            /* sRGB: 4:4:4 */
        sub_x = sub_y = 0;
    } else {
        ve_bits(&b, 1);                                         /* color_range */
        if (profile == 1) {
            sub_x = sub_y = 0;
        } else if (profile == 2 && twelve) {
            sub_x = ve_bits(&b, 1);
            sub_y = sub_x ? ve_bits(&b, 1) : 0;
        } else if (profile == 2) {
            sub_y = 0;
        }
        if (sub_x && sub_y)
            position = ve_bits(&b, 2);
    }
    if (b.at > b.bits)
        return 0;
    head[0] = 0x81;
    head[1] = (uint8_t)(profile << 5 | level);
    head[2] = (uint8_t)(tier << 7 | high_bitdepth << 6 | twelve << 5 | mono << 4 | sub_x << 3 | sub_y << 2 | position);
    head[3] = 0;
    return 1;
}

/* AV1's format description: the "av1C" record of the sequence header the open encoder wrote at its start. */
static OSStatus ve_make_format_av1(struct ve *e)
{
    const uint8_t *obu, *payload, *seq = NULL;
    size_t obu_len, payload_len, seq_len = 0, pos = 0;
    uint8_t head[4];
    int type;
    CFMutableDataRef record;
    CFDictionaryRef atoms, extensions;
    CMVideoFormatDescriptionRef own = NULL;
    const void *key, *value;
    OSStatus err;

    while (ve_next_obu(e->avctx->extradata, (size_t)e->avctx->extradata_size, &pos, &type, &obu, &obu_len, &payload, &payload_len)) {
        if (type == VE_OBU_SEQUENCE_HEADER && ve_av1c_head(payload, payload_len, head)) {
            seq = obu;
            seq_len = obu_len;
            break;
        }
    }
    if (!seq || !(record = CFDataCreateMutable(NULL, 0)))
        return kVTVideoEncoderMalfunctionErr;
    CFDataAppendBytes(record, head, 4);
    CFDataAppendBytes(record, seq, (CFIndex)seq_len);
    key = CFSTR("av1C");
    value = record;
    atoms = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    key = kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms;
    value = atoms;
    extensions = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    /* VideoToolbox makes the session's own of it: with what the session knows besides (colour, shape). */
    err = VTEncoderSessionCreateVideoFormatDescription(e->session, e->codec, e->width, e->height, extensions, &own);
    if (err || !own)
        err = CMVideoFormatDescriptionCreate(NULL, e->codec, e->width, e->height, extensions, &own);
    CFRelease(extensions);
    CFRelease(atoms);
    CFRelease(record);
    if (err || !own)
        return err ? err : kVTVideoEncoderMalfunctionErr;
    if (e->format)
        CFRelease(e->format);
    e->format = own;
    return noErr;
}

/* Does an OBU of this type go into a sample? */
static int ve_obu_kept(int type)
{
    return type != VE_OBU_TEMPORAL_DELIMITER && type != VE_OBU_PADDING && type != VE_OBU_TILE_LIST;
}

/*
 * An AV1 packet of the encoder's as a sample: its OBUs but for delimiters and padding; a key picture's begins
 * with the sequence header, the encoder's own if the packet has one and the one of its start otherwise.
 */
static OSStatus ve_make_sample_av1(struct ve *e, const AVPacket *pkt, const struct ve_pending *p, CMSampleBufferRef *out)
{
    const int key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
    const uint8_t *obu, *payload;
    size_t obu_len, payload_len, pos = 0, total = 0, at = 0, lead = 0;
    int type, has_sequence = 0, has_picture = 0;
    CMBlockBufferRef block = NULL;
    CMSampleBufferRef sample = NULL;
    CMSampleTimingInfo timing = { p->duration, p->pts, kCMTimeInvalid };
    CFArrayRef attachments;
    char *bytes = NULL;
    OSStatus err;

    while (ve_next_obu(pkt->data, (size_t)pkt->size, &pos, &type, &obu, &obu_len, &payload, &payload_len)) {
        if (!ve_obu_kept(type))
            continue;
        if (type == VE_OBU_SEQUENCE_HEADER)
            has_sequence = 1;
        else
            has_picture = 1;
        total += obu_len;
    }
    if (pos != (size_t)pkt->size || !has_picture)
        return kVTVideoEncoderMalfunctionErr;
    if (key && !has_sequence)
        total += lead = (size_t)e->avctx->extradata_size;
    err = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, total, kCFAllocatorDefault, NULL, 0, total,
                                             kCMBlockBufferAssureMemoryNowFlag, &block);
    if (!err)
        err = CMBlockBufferGetDataPointer(block, 0, NULL, NULL, &bytes);
    if (err || !bytes) {
        if (block)
            CFRelease(block);
        return err ? err : kVTAllocationFailedErr;
    }
    if (lead) {
        memcpy(bytes, e->avctx->extradata, lead);
        at = lead;
    }
    pos = 0;
    while (ve_next_obu(pkt->data, (size_t)pkt->size, &pos, &type, &obu, &obu_len, &payload, &payload_len)) {
        if (!ve_obu_kept(type))
            continue;
        memcpy(bytes + at, obu, obu_len);
        at += obu_len;
    }
    err = CMSampleBufferCreateReady(NULL, block, e->format, 1, 1, &timing, 1, &total, &sample);
    CFRelease(block);
    if (err || !sample)
        return err ? err : kVTAllocationFailedErr;
    attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        CFMutableDictionaryRef a = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);

        CFDictionarySetValue(a, kCMSampleAttachmentKey_DependsOnOthers, key ? kCFBooleanFalse : kCFBooleanTrue);
        if (!key)
            CFDictionarySetValue(a, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    }
    e->bytes += total;
    *out = sample;
    return noErr;
}

/* The format description of what the open encoder writes, from the parameter sets it wrote at its start. */
static OSStatus ve_make_format(struct ve *e)
{
    const uint8_t *sets[16], *unit;
    size_t sizes[16], len, pos = 0;
    size_t n = 0;
    CMVideoFormatDescriptionRef plain = NULL, own = NULL;
    OSStatus err;

    if (e->id == AV_CODEC_ID_AV1)
        return ve_make_format_av1(e);
    while (n < 16 && ve_next_unit(e->avctx->extradata, (size_t)e->avctx->extradata_size, &pos, &unit, &len)) {
        if (e->id == AV_CODEC_ID_H264 ? ((unit[0] & 0x1f) == 7 || (unit[0] & 0x1f) == 8)
                                      : (((unit[0] >> 1) & 0x3f) >= 32 && ((unit[0] >> 1) & 0x3f) <= 34)) {
            sets[n] = unit;
            sizes[n++] = len;
        }
    }
    if (n < 2)
        return kVTVideoEncoderMalfunctionErr;
    if (e->id == AV_CODEC_ID_H264)
        err = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, n, sets, sizes, 4, &plain);
    else
        err = CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, n, sets, sizes, 4, NULL, &plain);
    if (err || !plain)
        return err ? err : kVTVideoEncoderMalfunctionErr;
    /* VideoToolbox makes the session's own of it: with what the session knows besides (colour, shape). */
    err = VTEncoderSessionCreateVideoFormatDescription(e->session, e->codec, e->width, e->height,
                                                       CMFormatDescriptionGetExtensions(plain), &own);
    if (!err && own) {
        CFRelease(plain);
        plain = own;
    }
    if (e->format)
        CFRelease(e->format);
    e->format = plain;
    return noErr;
}

/* A packet of the encoder's as a sample: each unit behind its four-byte length, the parameter sets left out. */
static OSStatus ve_make_sample(struct ve *e, const AVPacket *pkt, const struct ve_pending *p, CMSampleBufferRef *out)
{
    const uint8_t *unit;
    size_t len, pos = 0, total = 0, at = 0;
    CMBlockBufferRef block = NULL;
    CMSampleBufferRef sample = NULL;
    CMSampleTimingInfo timing = { p->duration, p->pts, kCMTimeInvalid };
    CFArrayRef attachments;
    char *bytes = NULL;
    OSStatus err;

    if (e->id == AV_CODEC_ID_AV1)
        return ve_make_sample_av1(e, pkt, p, out);
    while (ve_next_unit(pkt->data, (size_t)pkt->size, &pos, &unit, &len))
        if (!ve_unit_is_parameters(e->id, unit))
            total += 4 + len;
    if (!total)
        return kVTVideoEncoderMalfunctionErr;
    err = CMBlockBufferCreateWithMemoryBlock(NULL, NULL, total, kCFAllocatorDefault, NULL, 0, total,
                                             kCMBlockBufferAssureMemoryNowFlag, &block);
    if (!err)
        err = CMBlockBufferGetDataPointer(block, 0, NULL, NULL, &bytes);
    if (err || !bytes) {
        if (block)
            CFRelease(block);
        return err ? err : kVTAllocationFailedErr;
    }
    pos = 0;
    while (ve_next_unit(pkt->data, (size_t)pkt->size, &pos, &unit, &len)) {
        if (ve_unit_is_parameters(e->id, unit))
            continue;
        bytes[at] = (char)(len >> 24); bytes[at + 1] = (char)(len >> 16); bytes[at + 2] = (char)(len >> 8); bytes[at + 3] = (char)len;
        memcpy(bytes + at + 4, unit, len);
        at += 4 + len;
    }
    err = CMSampleBufferCreateReady(NULL, block, e->format, 1, 1, &timing, 1, &total, &sample);
    CFRelease(block);
    if (err || !sample)
        return err ? err : kVTAllocationFailedErr;
    attachments = CMSampleBufferGetSampleAttachmentsArray(sample, true);
    if (attachments && CFArrayGetCount(attachments) > 0) {
        CFMutableDictionaryRef a = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(attachments, 0);
        const int key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;

        CFDictionarySetValue(a, kCMSampleAttachmentKey_DependsOnOthers, key ? kCFBooleanFalse : kCFBooleanTrue);
        if (!key)
            CFDictionarySetValue(a, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
    }
    e->bytes += total;
    *out = sample;
    return noErr;
}

/* ---- the FFmpeg encoder ------------------------------------------------------------------------------------ */

static void ve_close_encoder(struct ve *e)
{
    if (e->avctx)
        avcodec_free_context(&e->avctx);
    av_buffer_unref(&e->frames);
    if (e->format) {
        CFRelease(e->format);
        e->format = NULL;
    }
    e->head = e->count = 0;
    e->counter = 0;
}

static double ve_fps(const struct ve_wish *w)
{
    return w->fps >= 1.0 && w->fps <= 480.0 ? w->fps : VE_DEFAULT_FPS;
}

/* Pictures from one key picture to the next: what was asked for, in pictures or seconds; two seconds otherwise. */
static int ve_gop(const struct ve_wish *w)
{
    const double fps = ve_fps(w);
    int gop = w->gop > 0 ? w->gop : 0;

    if (w->all_key)
        return 1;
    if (w->gop_seconds > 0) {
        const int by_time = (int)lrint(w->gop_seconds * fps);
        if (!gop || by_time < gop)
            gop = by_time;
    }
    if (!gop)
        gop = (int)lrint(2 * fps);
    return gop < 1 ? 1 : gop;
}

/*
 * A quality from 0 to 1 as a quantizer: 1 is 18, a half is 32, 0 is 46. AV1 counts its quantizer from 0 to 255
 * and in steps a quarter as large: four times that.
 */
static int ve_qp(const struct ve *e)
{
    const struct ve_wish *w = &e->wish;
    const int qp = w->quality < 0 ? VE_DEFAULT_QP : (int)lrint(46.0 - 28.0 * (w->quality > 1 ? 1 : w->quality));

    return e->id == AV_CODEC_ID_AV1 ? 4 * qp : qp;
}

static const char *ve_profile_word(int profile)
{
    switch (profile) {
    case AV_PROFILE_H264_CONSTRAINED_BASELINE: return "Constrained Baseline";
    case AV_PROFILE_H264_MAIN:                 return "Main";
    case AV_PROFILE_H264_HIGH:                 return "High";
    case AV_PROFILE_HEVC_MAIN_10:              return "Main 10";
    default:                                   return "Main";      /* AV_PROFILE_HEVC_MAIN is 1 */
    }
}

static OSStatus ve_open_encoder(struct ve *e, OSType format)
{
    const struct ve_wish *w = &e->wish;
    const int depth = ve_format_depth(format);
    const char *name = e->id == AV_CODEC_ID_H264 ? "h264_vulkan" : e->id == AV_CODEC_ID_HEVC ? "hevc_vulkan" : "av1_vulkan";
    const AVCodec *codec = avcodec_find_encoder_by_name(name);
    const double fps = ve_fps(w);
    const int gop = ve_gop(w);
    AVHWFramesContext *fc;
    int profile, r = -1;

    ve_close_encoder(e);
    if (!codec || !depth || (e->id == AV_CODEC_ID_H264 && depth != 8))
        return kVTVideoEncoderMalfunctionErr;
    if (e->id == AV_CODEC_ID_H264)
        profile = w->profile != AV_PROFILE_UNKNOWN ? w->profile : AV_PROFILE_H264_HIGH;
    else if (e->id == AV_CODEC_ID_HEVC)
        profile = depth == 10 ? AV_PROFILE_HEVC_MAIN_10 : AV_PROFILE_HEVC_MAIN;
    else
        profile = AV_PROFILE_AV1_MAIN;

    e->frames = av_hwframe_ctx_alloc(e->device);
    if (!e->frames)
        return kVTAllocationFailedErr;
    fc = (AVHWFramesContext *)e->frames->data;
    fc->format = AV_PIX_FMT_VULKAN;
    fc->sw_format = depth == 10 ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
    fc->width = e->width;
    fc->height = e->height;
    if ((r = av_hwframe_ctx_init(e->frames)) < 0) {
        axv_log("encoder: no pictures in the card's memory: %s", av_err2str(r));
        ve_close_encoder(e);
        return kVTVideoEncoderMalfunctionErr;
    }

    /* at the bit rate asked for; if that cannot be had (no HuC), at a constant quantizer */
    for (int with_rate = w->bitrate > 0; with_rate >= 0; with_rate--) {
        AVCodecContext *c = avcodec_alloc_context3(codec);

        if (!c)
            break;
        c->width = e->width;
        c->height = e->height;
        c->pix_fmt = AV_PIX_FMT_VULKAN;
        c->hw_frames_ctx = av_buffer_ref(e->frames);
        c->framerate = av_d2q(fps, 100000);
        c->time_base = av_inv_q(c->framerate);
        c->gop_size = gop;
        c->max_b_frames = 0;
        c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        c->color_range = ve_format_full_range(format) ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
        c->color_primaries = w->primaries;
        c->color_trc = w->transfer;
        c->colorspace = w->matrix;
        if (w->par_h > 0 && w->par_v > 0)
            c->sample_aspect_ratio = (AVRational){ w->par_h, w->par_v };
        av_opt_set_int(c->priv_data, "async_depth", 1, 0);
        av_opt_set_int(c->priv_data, "profile", profile, 0);
        if (e->id == AV_CODEC_ID_H264) {
            av_opt_set_int(c->priv_data, "units", 0, 0);
            av_opt_set_int(c->priv_data, "coder", w->cavlc || profile == AV_PROFILE_H264_CONSTRAINED_BASELINE ? 0 : 1, 0);
        }
        if (with_rate) {
            c->bit_rate = w->bitrate;
            c->rc_max_rate = w->constant ? w->bitrate : w->peak > w->bitrate ? w->peak : w->bitrate + w->bitrate / 2;
            av_opt_set(c->priv_data, "rc_mode", w->constant ? "cbr" : "vbr", 0);
        } else {
            av_opt_set(c->priv_data, "rc_mode", "cqp", 0);
            av_opt_set_int(c->priv_data, "qp", ve_qp(e), 0);
        }
        if (!c->hw_frames_ctx || (r = avcodec_open2(c, codec, NULL)) < 0) {
            axv_log("encoder: %s does not open%s: %s", name, with_rate ? " at a bit rate" : "", av_err2str(r));
            avcodec_free_context(&c);
            continue;
        }
        e->avctx = c;
        if (w->bitrate > 0 && !with_rate)
            axv_log("encoder: %lld kbit/s was asked for and cannot be had; a constant quantizer of %d instead",
                    (long long)(w->bitrate / 1000), ve_qp(e));
        if (with_rate)
            axv_log("encoder: %s %s, %d bits, %s bit rate %lld kbit/s, a key picture every %d, %.3f pictures a second", name,
                    ve_profile_word(profile), depth, w->constant ? "constant" : "average", (long long)(w->bitrate / 1000), gop, fps);
        else
            axv_log("encoder: %s %s, %d bits, constant quantizer %d, a key picture every %d, %.3f pictures a second", name,
                    ve_profile_word(profile), depth, ve_qp(e), gop, fps);
        break;
    }
    if (!e->avctx || !e->avctx->extradata || ve_make_format(e) != noErr) {
        ve_close_encoder(e);
        return kVTVideoEncoderMalfunctionErr;
    }
    e->opened = *w;
    e->opened_format = format;
    e->opened_gop = gop;
    e->opens++;
    return noErr;
}

/*
 * Must a new encoder be opened before this picture? For another kind of pixel buffer and for any setting but
 * the rate, yes. For the rate, where a key picture comes anyway, or when it moved by more than a quarter.
 */
static int ve_must_reopen(const struct ve *e, OSType format, int key_asked)
{
    const struct ve_wish *a = &e->wish, *b = &e->opened;

    if (!e->avctx || format != e->opened_format)
        return 1;
    if (a->profile != b->profile || a->gop != b->gop || a->gop_seconds != b->gop_seconds || a->fps != b->fps ||
        a->all_key != b->all_key || a->cavlc != b->cavlc || a->primaries != b->primaries || a->transfer != b->transfer ||
        a->matrix != b->matrix || a->par_h != b->par_h || a->par_v != b->par_v)
        return 1;
    if (a->bitrate == b->bitrate && a->constant == b->constant && a->peak == b->peak && a->quality == b->quality)
        return 0;
    if (key_asked || e->counter % e->opened_gop == 0 || a->constant != b->constant || !a->bitrate != !b->bitrate)
        return 1;
    if (a->bitrate && b->bitrate)
        return llabs(a->bitrate - b->bitrate) * 4 > b->bitrate;
    return a->quality != b->quality;
}

static void ve_not_freed(void *opaque, uint8_t *data)
{
    (void)opaque; (void)data;
}

/*
 * The pixel buffer's picture into a picture in the card's memory. FFmpeg copies the rows into a buffer of its
 * own and has the card take them from there; the buffer's planes are named as three blocks so that it does not
 * try to have the driver use the pixel buffer's own pages (video/ArcXeVideoDecoder.c has the same and why:
 * here it would also have to keep them until the card has read them).
 */
static int ve_upload(struct ve *e, CVPixelBufferRef image, AVFrame *hw)
{
    AVHWFramesContext *fc = (AVHWFramesContext *)e->frames->data;
    AVFrame *w = e->wrap;
    int r;

    if ((r = av_hwframe_get_buffer(e->frames, hw, 0)) < 0)
        return r;
    if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess)
        return AVERROR(EIO);
    w->format = fc->sw_format;
    w->width = e->width;
    w->height = e->height;
    for (int plane = 0; plane < 2; plane++) {
        const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, (size_t)plane);
        const size_t rows = CVPixelBufferGetHeightOfPlane(image, (size_t)plane);

        w->data[plane] = CVPixelBufferGetBaseAddressOfPlane(image, (size_t)plane);
        w->linesize[plane] = (int)stride;
        w->buf[plane] = av_buffer_create(w->data[plane], stride * rows, ve_not_freed, NULL, AV_BUFFER_FLAG_READONLY);
    }
    w->buf[2] = av_buffer_create(w->data[1], 0, ve_not_freed, NULL, AV_BUFFER_FLAG_READONLY);
    r = (w->data[0] && w->data[1] && w->buf[0] && w->buf[1] && w->buf[2]) ? av_hwframe_transfer_data(hw, w, 0) : AVERROR(ENOMEM);
    av_frame_unref(w);
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    return r;
}

/* Takes what the encoder has ready and makes samples of it, for the pictures that wait, oldest first. */
static void ve_collect(struct ve *e, struct ve_out *outs, unsigned *n_outs)
{
    while (*n_outs < VE_PENDING && e->count && avcodec_receive_packet(e->avctx, e->pkt) >= 0) {
        const struct ve_pending *p = &e->pending[e->head];
        struct ve_out *o = &outs[(*n_outs)++];

        o->token = p->token;
        o->sample = NULL;
        o->status = ve_make_sample(e, e->pkt, p, &o->sample);
        if (o->status == noErr) {
            e->pictures_out++;
            if (e->pkt->flags & AV_PKT_FLAG_KEY)
                e->key_pictures++;
        } else {
            e->failed++;
        }
        e->head = (e->head + 1) % VE_PENDING;
        e->count--;
        av_packet_unref(e->pkt);
    }
}

/* The pictures that still wait are given back as failed: nothing more will come for them. */
static void ve_fail_pending(struct ve *e, struct ve_out *outs, unsigned *n_outs, OSStatus status)
{
    while (*n_outs < VE_PENDING && e->count) {
        struct ve_out *o = &outs[(*n_outs)++];

        o->token = e->pending[e->head].token;
        o->sample = NULL;
        o->status = status;
        e->failed++;
        e->head = (e->head + 1) % VE_PENDING;
        e->count--;
    }
}

static void ve_emit(struct ve *e, struct ve_out *outs, unsigned n_outs)
{
    for (unsigned i = 0; i < n_outs; i++) {
        VTEncoderSessionEmitEncodedFrame(e->session, outs[i].token, outs[i].status, 0, outs[i].sample);
        if (outs[i].sample)
            CFRelease(outs[i].sample);
    }
}

/* Has the encoder hand out everything it holds, and makes it ready for more. */
static void ve_drain(struct ve *e, struct ve_out *outs, unsigned *n_outs)
{
    if (!e->avctx || !e->count)
        return;
    avcodec_send_frame(e->avctx, NULL);
    ve_collect(e, outs, n_outs);
    ve_fail_pending(e, outs, n_outs, kVTVideoEncoderMalfunctionErr);
    avcodec_flush_buffers(e->avctx);
}

/* ---- VideoToolbox's calls ---------------------------------------------------------------------------------- */

static OSStatus ve_start_session(VTVideoEncoderRef enc, VTVideoEncoderSession session, CMVideoDimensions dim)
{
    struct ve *e = ve_of(enc);
    const int limit = e->id == AV_CODEC_ID_HEVC ? 8192 : 4096;
    /* an AV1 picture is one tile here, and a tile is at most 4096 wide and 4096 x 2304 large */
    const int too_large = e->id == AV_CODEC_ID_AV1 && (int64_t)dim.width * dim.height > 4096 * 2304;
    OSStatus err;

    pthread_mutex_lock(&e->lock);
    e->session = session;
    e->width = dim.width;
    e->height = dim.height;
    if (dim.width < 32 || dim.height < 32 || dim.width > limit || dim.height > limit || too_large || (dim.width & 1) || (dim.height & 1)) {
        axv_log("encoder: not taken: %d x %d", dim.width, dim.height);
        err = kVTVideoEncoderNotAvailableNowErr;
    } else if (!e->device && !(e->device = axv_device_get())) {
        err = kVTVideoEncoderNotAvailableNowErr;
    } else if (!e->wrap && !(e->wrap = av_frame_alloc())) {
        err = kVTAllocationFailedErr;
    } else if (!e->pkt && !(e->pkt = av_packet_alloc())) {
        err = kVTAllocationFailedErr;
    } else {
        err = ve_set_buffer_attributes(e);
        if (!err)
            axv_log("encoder session: %c%c%c%c %dx%d", e->codec >> 24, e->codec >> 16, e->codec >> 8, e->codec, dim.width, dim.height);
    }
    pthread_mutex_unlock(&e->lock);
    return err;
}

static OSStatus ve_encode_frame(VTVideoEncoderRef enc, VTVideoEncoderFrame token, CVImageBufferRef image, CMTime pts,
                                CMTime duration, CFDictionaryRef properties, VTEncodeInfoFlags *info_out)
{
    struct ve *e = ve_of(enc);
    struct ve_out outs[VE_PENDING];
    unsigned n_outs = 0;
    const void *force = properties ? CFDictionaryGetValue(properties, kVTEncodeFrameOptionKey_ForceKeyFrame) : NULL;
    const int key_asked = force && CFGetTypeID(force) == CFBooleanGetTypeID() && CFBooleanGetValue(force);
    OSStatus status = noErr;
    AVFrame *hw = NULL;
    uint64_t t0, t1;
    OSType format;
    int r, waits = 0;

    if (info_out)
        *info_out = 0;
    if (!image || CFGetTypeID(image) != CVPixelBufferGetTypeID())
        return kVTParameterErr;
    format = CVPixelBufferGetPixelFormatType(image);

    pthread_mutex_lock(&e->lock);
    e->pictures_in++;
    if (!e->device || !ve_format_depth(format) || !CVPixelBufferIsPlanar(image) || CVPixelBufferGetPlaneCount(image) < 2 ||
        (int)CVPixelBufferGetWidth(image) != e->width || (int)CVPixelBufferGetHeight(image) != e->height) {
        status = kVTParameterErr;
    } else {
        if (ve_must_reopen(e, format, key_asked)) {
            ve_drain(e, outs, &n_outs);
            status = ve_open_encoder(e, format);
        }
        if (status == noErr && e->count == VE_PENDING)
            ve_drain(e, outs, &n_outs);
        if (status == noErr && !(hw = av_frame_alloc()))
            status = kVTAllocationFailedErr;
    }
    if (status == noErr) {
        t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        r = ve_upload(e, image, hw);
        t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        e->ns_upload += t1 - t0;
        if (r < 0) {
            axv_log("encoder: the picture does not get into the card's memory: %s", av_err2str(r));
            status = kVTVideoEncoderMalfunctionErr;
        } else {
            struct ve_pending *p = &e->pending[(e->head + e->count) % VE_PENDING];

            hw->pts = e->counter;
            if (key_asked)
                hw->pict_type = AV_PICTURE_TYPE_I;
            p->token = token;
            p->pts = pts;
            p->duration = duration;
            r = avcodec_send_frame(e->avctx, hw);
            if (r < 0) {
                axv_log("encoder: picture %lld: %s", (long long)e->counter, av_err2str(r));
                status = kVTVideoEncoderMalfunctionErr;
            } else {
                e->counter++;
                e->count++;
                ve_collect(e, outs, &n_outs);
                waits = e->count > 0;
            }
            e->ns_encode += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t1;
        }
    }
    av_frame_free(&hw);
    if (status != noErr)
        e->failed++;
    pthread_mutex_unlock(&e->lock);

    ve_emit(e, outs, n_outs);
    if (status != noErr)
        VTEncoderSessionEmitEncodedFrame(e->session, token, status, 0, NULL);
    else if (waits && info_out)
        *info_out = kVTEncodeInfo_Asynchronous;
    return noErr;
}

static OSStatus ve_complete_frames(VTVideoEncoderRef enc, CMTime until)
{
    struct ve *e = ve_of(enc);
    struct ve_out outs[VE_PENDING];
    unsigned n_outs = 0;

    (void)until;
    pthread_mutex_lock(&e->lock);
    ve_drain(e, outs, &n_outs);
    pthread_mutex_unlock(&e->lock);
    ve_emit(e, outs, n_outs);
    return noErr;
}

/* ---- properties -------------------------------------------------------------------------------------------- */

static CFStringRef ve_profile_name(const struct ve *e)
{
    if (e->id == AV_CODEC_ID_H264) {
        switch (e->wish.profile) {
        case AV_PROFILE_H264_CONSTRAINED_BASELINE: return kVTProfileLevel_H264_Baseline_AutoLevel;
        case AV_PROFILE_H264_MAIN:                 return kVTProfileLevel_H264_Main_AutoLevel;
        default:                                   return kVTProfileLevel_H264_High_AutoLevel;
        }
    }
    if (e->wish.depth == 10 || (!e->wish.depth && ve_format_depth(e->opened_format) == 10))
        return kVTProfileLevel_HEVC_Main10_AutoLevel;
    return kVTProfileLevel_HEVC_Main_AutoLevel;
}

/*
 * The properties a program may set, and the two it may only read. VideoToolbox asks for this list again and
 * again (a dozen times for one picture), so it is made once for each codec and kept.
 */
static OSStatus ve_copy_supported_properties(VTVideoEncoderRef enc, CFDictionaryRef *out)
{
    static CFDictionaryRef lists[3];
    static pthread_mutex_t lists_lock = PTHREAD_MUTEX_INITIALIZER;
    struct ve *e = ve_of(enc);
    const int which = e->id == AV_CODEC_ID_H264 ? 0 : e->id == AV_CODEC_ID_HEVC ? 1 : 2;

    if (!out)
        return kVTParameterErr;
    pthread_mutex_lock(&lists_lock);
    if (!lists[which]) {
        const CFStringRef set[] = {
            kVTCompressionPropertyKey_ProfileLevel, kVTCompressionPropertyKey_AverageBitRate,
            kVTCompressionPropertyKey_ConstantBitRate, kVTCompressionPropertyKey_DataRateLimits,
            kVTCompressionPropertyKey_Quality, kVTCompressionPropertyKey_MaxKeyFrameInterval,
            kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, kVTCompressionPropertyKey_ExpectedFrameRate,
            kVTCompressionPropertyKey_RealTime, kVTCompressionPropertyKey_AllowFrameReordering,
            kVTCompressionPropertyKey_AllowTemporalCompression, kVTCompressionPropertyKey_MaxFrameDelayCount,
            kVTCompressionPropertyKey_ColorPrimaries, kVTCompressionPropertyKey_TransferFunction,
            kVTCompressionPropertyKey_YCbCrMatrix, kVTCompressionPropertyKey_PixelAspectRatio,
            kVTCompressionPropertyKey_H264EntropyMode,
        };
        const CFStringRef read[] = { kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,
                                     kVTCompressionPropertyKey_NumberOfPendingFrames };
        const void *k = kVTPropertyReadWriteStatusKey, *rw = kVTPropertyReadWriteStatus_ReadWrite, *ro = kVTPropertyReadWriteStatus_ReadOnly;
        CFDictionaryRef settable = CFDictionaryCreate(NULL, &k, &rw, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionaryRef readable = CFDictionaryCreate(NULL, &k, &ro, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

        /* AV1 has one profile here, and VideoToolbox no names for AV1's */
        for (size_t i = 0; i < sizeof(set) / sizeof(set[0]); i++)
            if ((which == 0 || set[i] != kVTCompressionPropertyKey_H264EntropyMode) &&
                (which != 2 || set[i] != kVTCompressionPropertyKey_ProfileLevel))
                CFDictionarySetValue(d, set[i], settable);
        for (size_t i = 0; i < sizeof(read) / sizeof(read[0]); i++)
            CFDictionarySetValue(d, read[i], readable);
        CFRelease(settable);
        CFRelease(readable);
        lists[which] = d;
    }
    *out = CFRetain(lists[which]);
    pthread_mutex_unlock(&lists_lock);
    return noErr;
}

static int ve_number(CFTypeRef v, double *out)
{
    if (v && CFGetTypeID(v) == CFNumberGetTypeID())
        return CFNumberGetValue(v, kCFNumberDoubleType, out);
    if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) {
        *out = CFBooleanGetValue(v);
        return 1;
    }
    return 0;
}

static int ve_has(CFStringRef s, const char *word)
{
    char text[128];

    return CFStringGetCString(s, text, sizeof(text), kCFStringEncodingUTF8) && strstr(text, word) != NULL;
}

static void ve_log_key(const char *what, CFStringRef key)
{
    char name[128] = "?";

    if (axv_logging() <= 0)
        return;
    CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
    axv_log("%s %s", what, name);
}

/* Which of the four properties that are kept as they were given is this? -1: none of them. */
static int ve_said_index(CFStringRef key)
{
    if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries)) return 0;
    if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction)) return 1;
    if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix)) return 2;
    if (CFEqual(key, kVTCompressionPropertyKey_PixelAspectRatio)) return 3;
    return -1;
}

/* A value of NULL puts the property back to "not asked for". */
static OSStatus ve_set_property(CMBaseObjectRef obj, CFStringRef key, CFTypeRef value)
{
    struct ve *e = CMBaseObjectGetDerivedStorage(obj);
    struct ve_wish *w = &e->wish;
    const int is_string = value && CFGetTypeID(value) == CFStringGetTypeID();
    OSStatus err = noErr;
    int attributes = 0;
    double n = 0;

    if (!key)
        return kVTParameterErr;
    pthread_mutex_lock(&e->lock);
    if (ve_said_index(key) >= 0) {
        CFTypeRef *said = &e->said[ve_said_index(key)];

        if (*said)
            CFRelease(*said);
        *said = value ? CFRetain(value) : NULL;
    }
    if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel) && e->id == AV_CODEC_ID_AV1) {
        err = kVTPropertyNotSupportedErr;
    } else if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
        if (!value) {
            w->profile = AV_PROFILE_UNKNOWN;
            w->depth = 0;
        } else if (!is_string) {
            err = kVTParameterErr;
        } else if (e->id == AV_CODEC_ID_H264) {
            if (ve_has(value, "H264_Baseline") || ve_has(value, "H264_ConstrainedBaseline"))
                w->profile = AV_PROFILE_H264_CONSTRAINED_BASELINE;
            else if (ve_has(value, "H264_Main"))
                w->profile = AV_PROFILE_H264_MAIN;
            else if (ve_has(value, "H264_High") || ve_has(value, "H264_ConstrainedHigh"))
                w->profile = AV_PROFILE_H264_HIGH;
            else
                err = kVTPropertyNotSupportedErr;
        } else if (ve_has(value, "HEVC_Main10")) {
            w->depth = 10;
        } else if (ve_has(value, "HEVC_Main_")) {
            w->depth = 8;
        } else {
            err = kVTPropertyNotSupportedErr;
        }
        attributes = !err && e->id == AV_CODEC_ID_HEVC && e->session;
    } else if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) {
        if (!value || (ve_number(value, &n) && n >= 0)) {
            w->bitrate = (int64_t)n;
            w->constant = 0;
        } else {
            err = kVTParameterErr;
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_ConstantBitRate)) {
        if (!value || (ve_number(value, &n) && n >= 0)) {
            w->bitrate = (int64_t)n;
            w->constant = n > 0;
        } else {
            err = kVTParameterErr;
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_DataRateLimits)) {
        /* pairs of bytes and seconds; the tightest of them is the peak */
        double bytes, seconds;

        w->peak = 0;
        if (value && CFGetTypeID(value) == CFArrayGetTypeID()) {
            for (CFIndex i = 0; i + 1 < CFArrayGetCount(value); i += 2) {
                if (ve_number(CFArrayGetValueAtIndex(value, i), &bytes) && ve_number(CFArrayGetValueAtIndex(value, i + 1), &seconds) &&
                    bytes > 0 && seconds > 0) {
                    const int64_t rate = (int64_t)(bytes * 8 / seconds);
                    if (!w->peak || rate < w->peak)
                        w->peak = rate;
                }
            }
        } else if (value) {
            err = kVTParameterErr;
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_Quality)) {
        if (!value)
            w->quality = -1;
        else if (ve_number(value, &n) && n >= 0 && n <= 1)
            w->quality = n;
        else
            err = kVTParameterErr;
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval)) {
        if (!value || (ve_number(value, &n) && n >= 0 && n < INT_MAX))
            w->gop = (int)n;
        else
            err = kVTParameterErr;
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) {
        if (!value || (ve_number(value, &n) && n >= 0))
            w->gop_seconds = n;
        else
            err = kVTParameterErr;
    } else if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) {
        if (!value || (ve_number(value, &n) && n >= 0))
            w->fps = n;
        else
            err = kVTParameterErr;
    } else if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
        w->realtime = ve_number(value, &n) && n != 0;
    } else if (CFEqual(key, kVTCompressionPropertyKey_AllowTemporalCompression)) {
        w->all_key = value && ve_number(value, &n) && n == 0;
    } else if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering) ||
               CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount)) {
        /* taken and already so: pictures are not reordered and none is held */
    } else if (CFEqual(key, kVTCompressionPropertyKey_H264EntropyMode) && e->id == AV_CODEC_ID_H264) {
        w->cavlc = is_string && CFEqual(value, kVTH264EntropyMode_CAVLC);
    } else if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries)) {
        w->primaries = is_string ? CVColorPrimariesGetIntegerCodePointForString(value) : AVCOL_PRI_UNSPECIFIED;
    } else if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction)) {
        w->transfer = is_string ? CVTransferFunctionGetIntegerCodePointForString(value) : AVCOL_TRC_UNSPECIFIED;
    } else if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix)) {
        w->matrix = is_string ? CVYCbCrMatrixGetIntegerCodePointForString(value) : AVCOL_SPC_UNSPECIFIED;
    } else if (CFEqual(key, kVTCompressionPropertyKey_PixelAspectRatio)) {
        double h = 0, v = 0;

        w->par_h = w->par_v = 0;
        if (value && CFGetTypeID(value) == CFDictionaryGetTypeID() &&
            ve_number(CFDictionaryGetValue(value, kCMFormatDescriptionKey_PixelAspectRatioHorizontalSpacing), &h) &&
            ve_number(CFDictionaryGetValue(value, kCMFormatDescriptionKey_PixelAspectRatioVerticalSpacing), &v) &&
            h >= 1 && v >= 1 && h != v && h < 65536 && v < 65536) {
            w->par_h = (int)h;
            w->par_v = (int)v;
        }
    } else {
        ve_log_key("encoder: a property it does not have was set:", key);
        err = kVTPropertyNotSupportedErr;
    }
    if (attributes)
        ve_set_buffer_attributes(e);
    pthread_mutex_unlock(&e->lock);
    return err;
}

static CFNumberRef ve_number_of(double v, int whole)
{
    const int64_t i = (int64_t)v;

    return whole ? CFNumberCreate(NULL, kCFNumberSInt64Type, &i) : CFNumberCreate(NULL, kCFNumberDoubleType, &v);
}

static OSStatus ve_copy_property(CMBaseObjectRef obj, CFStringRef key, CFAllocatorRef allocator, void *value_out)
{
    struct ve *e = CMBaseObjectGetDerivedStorage(obj);
    const struct ve_wish *w = &e->wish;
    CFTypeRef v = NULL;
    OSStatus err = noErr;

    (void)allocator;
    if (!key || !value_out)
        return kVTParameterErr;
    pthread_mutex_lock(&e->lock);
    if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder))
        v = CFRetain(kCFBooleanTrue);
    else if (CFEqual(key, kVTCompressionPropertyKey_NumberOfPendingFrames))
        v = ve_number_of(e->count, 1);
    else if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel) && e->id != AV_CODEC_ID_AV1)
        v = CFRetain(ve_profile_name(e));
    else if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate))
        v = ve_number_of(w->constant ? 0 : (double)w->bitrate, 1);
    else if (CFEqual(key, kVTCompressionPropertyKey_ConstantBitRate))
        v = ve_number_of(w->constant ? (double)w->bitrate : 0, 1);
    else if (CFEqual(key, kVTCompressionPropertyKey_Quality))
        v = ve_number_of(w->quality < 0 ? (46.0 - VE_DEFAULT_QP) / 28.0 : w->quality, 0);
    else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval))
        v = ve_number_of(ve_gop(w), 1);
    else if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate))
        v = ve_number_of(w->fps, 0);
    else if (CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount))
        v = ve_number_of(0, 1);
    else if (CFEqual(key, kVTCompressionPropertyKey_RealTime))
        v = CFRetain(w->realtime ? kCFBooleanTrue : kCFBooleanFalse);
    else if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering))
        v = CFRetain(kCFBooleanFalse);
    else if (CFEqual(key, kVTCompressionPropertyKey_AllowTemporalCompression))
        v = CFRetain(w->all_key ? kCFBooleanFalse : kCFBooleanTrue);
    else if (CFEqual(key, kVTCompressionPropertyKey_H264EntropyMode) && e->id == AV_CODEC_ID_H264)
        v = CFRetain(w->cavlc || w->profile == AV_PROFILE_H264_CONSTRAINED_BASELINE ? kVTH264EntropyMode_CAVLC : kVTH264EntropyMode_CABAC);
    else if (ve_said_index(key) >= 0 && e->said[ve_said_index(key)])
        v = CFRetain(e->said[ve_said_index(key)]);
    else
        err = kVTPropertyNotSupportedErr;
    pthread_mutex_unlock(&e->lock);
    /* (the four that are kept as given and were not given: VideoToolbox then goes by the pictures) */
    if (err && ve_said_index(key) < 0)
        ve_log_key("encoder: a property it does not have was asked for:", key);
    if (!err)
        *(CFTypeRef *)value_out = v;
    return err;
}

static CFStringRef ve_copy_debug_description(CMBaseObjectRef obj)
{
    struct ve *e = CMBaseObjectGetDerivedStorage(obj);

    return CFStringCreateWithFormat(NULL, NULL, CFSTR("<ArcXeVideoEncoder %p: %dx%d, %llu pictures in, %llu out>"),
                                    (void *)obj, e->width, e->height, (unsigned long long)e->pictures_in,
                                    (unsigned long long)e->pictures_out);
}

static void ve_finalize(CMBaseObjectRef obj)
{
    struct ve *e = CMBaseObjectGetDerivedStorage(obj);

    if (e->session)
        axv_log("encoder session ends: %llu pictures in, %llu out (%llu key pictures), %llu failed, %llu bytes; %.1f ms putting "
                "pictures into the card's memory, %.1f ms encoding; %llu encoders opened", (unsigned long long)e->pictures_in,
                (unsigned long long)e->pictures_out, (unsigned long long)e->key_pictures, (unsigned long long)e->failed,
                (unsigned long long)e->bytes, (double)e->ns_upload / 1e6, (double)e->ns_encode / 1e6,
                (unsigned long long)e->opens);
    ve_close_encoder(e);
    av_frame_free(&e->wrap);
    av_packet_free(&e->pkt);
    axv_device_put(&e->device);
    for (int i = 0; i < 4; i++) {
        if (e->said[i]) {
            CFRelease(e->said[i]);
            e->said[i] = NULL;
        }
    }
    if (e->lock_made) {
        pthread_mutex_destroy(&e->lock);
        e->lock_made = 0;
    }
}

static const CMBaseClass ve_base_class = {
    .version = 1,
    .derivedStorageSize = sizeof(struct ve),
    .finalize = ve_finalize,
    .copyDebugDescription = ve_copy_debug_description,
    .copyProperty = ve_copy_property,
    .setProperty = ve_set_property,
};

static const VTVideoEncoderClass ve_encoder_class = {
    .version = 1,
    .startSession = ve_start_session,
    .encodeFrame = ve_encode_frame,
    .completeFrames = ve_complete_frames,
    .copySupportedPropertyDictionary = ve_copy_supported_properties,
};

static const VTVideoEncoderVTable ve_vtable = {
    .base = { NULL, &ve_base_class },
    .videoEncoderClass = &ve_encoder_class,
};

OSStatus ArcXeVideoEncoder_CreateInstance(FourCharCode codecType, CFAllocatorRef allocator, VTVideoEncoderRef *out)
{
    CMBaseObjectRef obj = NULL;
    struct ve *e;
    OSStatus err;

    if (!out)
        return kVTParameterErr;
    *out = NULL;
    if (ve_codec_id(codecType) == AV_CODEC_ID_NONE)
        return kVTVideoEncoderNotAvailableNowErr;
    axv_ffmpeg_once();
    err = CMDerivedObjectCreate(allocator, &ve_vtable.base, VTVideoEncoderGetClassID(), &obj);
    if (err || !obj)
        return err ? err : kVTAllocationFailedErr;
    e = CMBaseObjectGetDerivedStorage(obj);
    if (pthread_mutex_init(&e->lock, NULL) != 0) {
        CFRelease(obj);
        return kVTAllocationFailedErr;
    }
    e->lock_made = 1;
    e->codec = codecType;
    e->id = ve_codec_id(codecType);
    e->wish.profile = AV_PROFILE_UNKNOWN;
    e->wish.quality = -1;
    e->wish.primaries = AVCOL_PRI_UNSPECIFIED;
    e->wish.transfer = AVCOL_TRC_UNSPECIFIED;
    e->wish.matrix = AVCOL_SPC_UNSPECIFIED;
    *out = (VTVideoEncoderRef)obj;
    return noErr;
}
