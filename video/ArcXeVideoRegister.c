/*
 * ArcXeVideoRegister: makes the card's decoder known to VideoToolbox in the process this library is loaded into.
 *
 * VideoToolbox finds decoders as plug-ins in /System/Library/Video/Plug-Ins and /Library/Video/Plug-Ins, and
 * a plug-in that is not on the system volume must be signed by Apple: CoreMedia's registry checks every such
 * bundle against a signing requirement compiled into it ("anchor apple ...") and leaves out what fails. The
 * switch that turns the check off is read only on Apple's internal systems. So ArcXeVideoDecoder.bundle cannot
 * be found the way Apple's decoders are, wherever it is put (docs/HOW-IT-WORKS.md, "VideoToolbox", has how this
 * was read off the system).
 *
 * What VideoToolbox does take from anyone is a decoder registered by the process itself
 * (VTRegisterVideoDecoderWithInfo), and such a decoder then runs in that process, which is where the card can
 * be reached. This library is that registration, to be loaded by whatever of ArcXe is already in the process:
 * the Metal bundle's gate loads it for a process that gets a device (metal/ArcXeMTLDriver.m), and a test can
 * insert it (DYLD_INSERT_LIBRARIES).
 *
 * It is small and careful because of where it runs:
 *
 *   - it does not link VideoToolbox and never loads it. A process that does not use VideoToolbox pays for one
 *     callback per library it loads; when VideoToolbox's image appears, the registration is made;
 *   - the decoder itself (FFmpeg's decoders, Mesa's driver) is loaded when VideoToolbox first asks for an
 *     instance, that is when the process first decodes H.264, H.265 or AV1;
 *   - it never calls into VideoToolbox on the thread that loaded it. That thread may be inside VideoToolbox
 *     (VideoToolbox lists Metal's devices while it chooses a decoder, which is what loads the Metal bundle in
 *     a program that has not used Metal), or inside the dynamic loader. The registration runs on a thread of
 *     its own; the loading thread waits for it a moment when it is not inside the loader, so that the session
 *     being made is already offered the decoder, and goes on without it if the moment passes.
 *
 * What this cannot do: a program that has nothing of ArcXe in it when it makes its first decoding session gets
 * Apple's decoder for that session. That is a command-line program that never used Metal: VideoToolbox itself
 * lists Metal's devices while it chooses the decoder, and the registration that follows comes after the choice.
 * A program with a window has had its Metal device long before.
 *
 * ARCXE_VIDEO_DECODER=0 in the environment keeps a process from registering; ARCXE_VIDEO_LOG=1 reports on stderr.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VR_VIDEOTOOLBOX "/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox"
#define VR_WAIT_MS 250

/* VideoToolbox's and the decoder's, by their shapes only (video/vt_decoder_abi.h has them in full) */
typedef int32_t (*vr_factory_fn)(uint32_t codecType, CFAllocatorRef allocator, void **out);
typedef int32_t (*vr_register_fn)(uint32_t codecType, CFDictionaryRef info, vr_factory_fn factory);

#define VR_NOT_AVAILABLE (-12913)       /* kVTVideoDecoderNotAvailableNowErr */

static atomic_int vr_started;
static dispatch_semaphore_t vr_done;
static pthread_once_t vr_decoder_once = PTHREAD_ONCE_INIT;
static vr_factory_fn vr_decoder_factory;

static int vr_logging(void)
{
    const char *e = getenv("ARCXE_VIDEO_LOG");
    return e && atoi(e) > 0;
}

/* The decoder is the file ArcXeVideoDecoder beside this library. */
static void vr_load_decoder(void)
{
    char path[PATH_MAX];
    Dl_info me;
    char *slash;
    void *lib;

    if (!dladdr((void *)&vr_load_decoder, &me) || !me.dli_fname || strlen(me.dli_fname) + 32 > sizeof(path))
        return;
    strlcpy(path, me.dli_fname, sizeof(path));
    if (!(slash = strrchr(path, '/')))
        return;
    strlcpy(slash + 1, "ArcXeVideoDecoder", sizeof(path) - (size_t)(slash + 1 - path));
    lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (lib)
        vr_decoder_factory = (vr_factory_fn)dlsym(lib, "ArcXeVideoDecoder_CreateInstance");
    if (vr_logging())
        fprintf(stderr, "ArcXeVideoRegister: %s%s%s\n", path, vr_decoder_factory ? " loaded" : " not loaded: ",
                vr_decoder_factory ? "" : lib ? "no factory in it" : dlerror());
}

/* What VideoToolbox calls for an instance. A decoder that cannot be loaded is one VideoToolbox passes over. */
static int32_t vr_factory(uint32_t codecType, CFAllocatorRef allocator, void **out)
{
    pthread_once(&vr_decoder_once, vr_load_decoder);
    if (!vr_decoder_factory) {
        if (out)
            *out = NULL;
        return VR_NOT_AVAILABLE;
    }
    return vr_decoder_factory(codecType, allocator, out);
}

static void vr_register(void *unused)
{
    static const struct { uint32_t codec; const char *id; const char *name; } decoders[] = {
        { 'avc1', "com.arcxe.videotoolbox.videodecoder.avc",  "ArcXe H.264 decoder (Intel Arc video engine)" },
        { 'hvc1', "com.arcxe.videotoolbox.videodecoder.hevc", "ArcXe H.265 decoder (Intel Arc video engine)" },
        { 'hev1', "com.arcxe.videotoolbox.videodecoder.hev1", "ArcXe H.265 decoder (Intel Arc video engine)" },
        { 'av01', "com.arcxe.videotoolbox.videodecoder.av1",  "ArcXe AV1 decoder (Intel Arc video engine)" },
    };
    /* VideoToolbox is in the process already (that is why this runs): this takes its handle and loads nothing. */
    void *vt = dlopen(VR_VIDEOTOOLBOX, RTLD_NOW | RTLD_NOLOAD);
    vr_register_fn reg = vt ? (vr_register_fn)dlsym(vt, "VTRegisterVideoDecoderWithInfo") : NULL;
    int rating = 500, made = 0;
    CFNumberRef rating_number;

    (void)unused;
    if (reg) {
        /* the words of a plug-in's CMMatchingInfo (video/Info.plist): a hardware decoder, rated above Apple's
         * software ones (200) and its hardware ones (400), which a Mac with this card does not have */
        rating_number = CFNumberCreate(NULL, kCFNumberIntType, &rating);
        for (size_t i = 0; i < sizeof(decoders) / sizeof(decoders[0]); i++) {
            CFStringRef id = CFStringCreateWithCString(NULL, decoders[i].id, kCFStringEncodingUTF8);
            CFStringRef name = CFStringCreateWithCString(NULL, decoders[i].name, kCFStringEncodingUTF8);
            const void *keys[] = { CFSTR("CMClassImplementationID"), CFSTR("CMClassImplementationName"),
                                   CFSTR("VTIsHardwareAccelerated"), CFSTR("VTRating") };
            const void *values[] = { id, name, kCFBooleanTrue, rating_number };
            CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks,
                                                      &kCFTypeDictionaryValueCallBacks);

            if (reg(decoders[i].codec, info, vr_factory) == 0)
                made++;
            CFRelease(info);
            CFRelease(name);
            CFRelease(id);
        }
        CFRelease(rating_number);
    }
    if (vr_logging())
        fprintf(stderr, "ArcXeVideoRegister: %d decoders registered with VideoToolbox%s\n", made,
                reg ? "" : " (VideoToolbox has no VTRegisterVideoDecoderWithInfo)");
    dispatch_semaphore_signal(vr_done);
}

static int vr_is_videotoolbox(const struct mach_header *mh)
{
    Dl_info info;
    size_t n, m = strlen(VR_VIDEOTOOLBOX);

    if (!dladdr(mh, &info) || !info.dli_fname)
        return 0;
    n = strlen(info.dli_fname);
    return n >= m && !strcmp(info.dli_fname + n - m, VR_VIDEOTOOLBOX);
}

static void vr_start(void)
{
    if (atomic_exchange(&vr_started, 1))
        return;
    dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), NULL, vr_register);
}

/* Called by the loader for every image, on the thread that loads it, with the loader's own lock held. */
static void vr_image_added(const struct mach_header *mh, intptr_t slide)
{
    (void)slide;
    if (!atomic_load(&vr_started) && vr_is_videotoolbox(mh))
        vr_start();
}

__attribute__((constructor)) static void vr_init(void)
{
    const char *off = getenv("ARCXE_VIDEO_DECODER");
    const char *name = getprogname();
    int there = 0;

    if (off && !strcmp(off, "0"))
        return;
    /* VideoToolbox's own decoder service: its sandbox names the kernel services it may open, and the card is
     * not one of them. A decoder registered there could only fail and be passed over, session after session. */
    if (name && !strcmp(name, "VTDecoderXPCService"))
        return;
    vr_done = dispatch_semaphore_create(0);
    if (!vr_done)
        return;
    /* Is VideoToolbox here already? Then the thread that loaded this library may be about to make a session
     * (or be in the middle of making one), and is given a moment to have the decoder in time. */
    for (uint32_t i = 0, n = _dyld_image_count(); i < n && !there; i++) {
        const char *name = _dyld_get_image_name(i);
        size_t len = name ? strlen(name) : 0, m = strlen(VR_VIDEOTOOLBOX);
        there = len >= m && !strcmp(name + len - m, VR_VIDEOTOOLBOX);
    }
    if (there) {
        vr_start();
        if (dispatch_semaphore_wait(vr_done, dispatch_time(DISPATCH_TIME_NOW, VR_WAIT_MS * NSEC_PER_MSEC)) && vr_logging())
            fprintf(stderr, "ArcXeVideoRegister: not registered within %d ms; it follows\n", VR_WAIT_MS);
    } else {
        _dyld_register_func_for_add_image(vr_image_added);
    }
}
