/*
 * What the decoder and the encoder share (arcxe_video_common.c). Nothing here leaves the bundle's binary.
 */
#ifndef ARCXE_VIDEO_H
#define ARCXE_VIDEO_H

#include <libavutil/buffer.h>

#define ARCXE_EXPORT __attribute__((visibility("default")))

/*
 * 1: H.264 and H.265 beside AV1. 0 (build/build_vt.sh with VT_CODECS=av1): AV1 alone; neither this bundle nor
 * the FFmpeg and the Mesa it is built with then have anything of H.264 or H.265 in them, which is what a
 * bundle that is handed on is built as.
 */
#ifndef ARCXE_VIDEO_H26X
#define ARCXE_VIDEO_H26X 1
#endif

/* ARCXE_VIDEO_LOG: 0 nothing, 1 this bundle's lines on stderr, 2 FFmpeg's too */
int axv_logging(void);
void axv_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* FFmpeg's own messages are switched as ARCXE_VIDEO_LOG says, once */
void axv_ffmpeg_once(void);

/*
 * The process's Vulkan device on the card (an AVHWDeviceContext), made at the first call and let go with the
 * last reference. NULL if the driver cannot be loaded or has no device for this process.
 */
AVBufferRef *axv_device_get(void);
void axv_device_put(AVBufferRef **ref);

#endif
