/*
 * What the decoder and the encoder of this bundle share: the way to Mesa's driver, one Vulkan device for all
 * of the process's sessions, and what is reported on stderr.
 *
 * FFmpeg is built to be given Vulkan's entry point by what it is linked into (--enable-vulkan-static), and this
 * file is what gives it: vkGetInstanceProcAddr below loads Mesa's driver from this bundle and asks it. No Vulkan
 * loader, no library search path and no file outside the bundle are involved.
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

#include <libavutil/hwcontext.h>
#include <libavutil/log.h>

#include "arcxe_video.h"

static int axv_log_level = -1;

int axv_logging(void)
{
    if (axv_log_level < 0) {
        const char *e = getenv("ARCXE_VIDEO_LOG");
        axv_log_level = e ? atoi(e) : 0;
    }
    return axv_log_level;
}

void axv_log(const char *fmt, ...)
{
    va_list ap;

    if (axv_logging() <= 0)
        return;
    fputs("ArcXeVideo: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* ---- Vulkan's entry point, from Mesa's driver in this bundle ---------------------------------------------- */

typedef void (*axv_void_fn)(void);
typedef axv_void_fn (*axv_gipa_fn)(void *instance, const char *name);

static pthread_once_t axv_driver_once = PTHREAD_ONCE_INIT;
static axv_gipa_fn axv_driver_gipa;

/*
 * Mesa offers Vulkan Video only when asked to (ANV_DEBUG), decoding and encoding each by its word; what is
 * missing is added to whatever the process has. It is read when the driver makes its first instance, which is
 * after this.
 */
static void axv_ask_for_video(void)
{
    static const char *const words[] = { "video-decode", "video-encode" };
    char all[512];

    for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        const char *have = getenv("ANV_DEBUG");

        if (!have || !*have) {
            setenv("ANV_DEBUG", words[i], 1);
        } else if (!strstr(have, words[i])) {
            snprintf(all, sizeof(all), "%s,%s", have, words[i]);
            setenv("ANV_DEBUG", all, 1);
        }
    }
}

static void axv_driver_load(void)
{
    char path[PATH_MAX];
    const char *env = getenv("ARCXE_VIDEO_DRIVER");
    Dl_info me;

    if (env && *env) {
        snprintf(path, sizeof(path), "%s", env);
    } else {
        /* <bundle>/Contents/MacOS/ArcXeVideo -> <bundle>/Contents/Resources/libvulkan_intel.dylib */
        char *slash;

        if (!dladdr((void *)&axv_driver_load, &me) || !me.dli_fname) {
            axv_log("cannot tell where this plug-in is");
            return;
        }
        snprintf(path, sizeof(path), "%s", me.dli_fname);
        slash = strrchr(path, '/');
        if (slash)
            *slash = 0;
        slash = strrchr(path, '/');
        if (!slash) {
            axv_log("%s is not inside a bundle", me.dli_fname);
            return;
        }
        snprintf(slash, sizeof(path) - (size_t)(slash - path), "/Resources/libvulkan_intel.dylib");
    }

    axv_ask_for_video();
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        axv_log("%s", dlerror());
        return;
    }
    int32_t (*negotiate)(uint32_t *) = (int32_t (*)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    axv_gipa_fn gipa = (axv_gipa_fn)dlsym(lib, "vk_icdGetInstanceProcAddr");
    uint32_t version = 5;
    if (!negotiate || !gipa || negotiate(&version) != 0 || version < 5) {
        axv_log("%s is not the Vulkan driver this was built for", path);
        return;
    }
    axv_log("driver %s", path);
    axv_driver_gipa = gipa;
}

/* FFmpeg's hwcontext_vulkan.c calls this by name; it never leaves this file's image. */
__attribute__((visibility("hidden"))) axv_void_fn vkGetInstanceProcAddr(void *instance, const char *name);
axv_void_fn vkGetInstanceProcAddr(void *instance, const char *name)
{
    pthread_once(&axv_driver_once, axv_driver_load);
    return axv_driver_gipa ? axv_driver_gipa(instance, name) : NULL;
}

/* ---- one Vulkan device for all of the process's sessions --------------------------------------------------- */

static pthread_mutex_t axv_device_lock = PTHREAD_MUTEX_INITIALIZER;
static AVBufferRef *axv_device;
static unsigned axv_device_users;

AVBufferRef *axv_device_get(void)
{
    AVBufferRef *ref = NULL;

    pthread_mutex_lock(&axv_device_lock);
    if (!axv_device) {
        pthread_once(&axv_driver_once, axv_driver_load);
        if (axv_driver_gipa) {
            int r = av_hwdevice_ctx_create(&axv_device, AV_HWDEVICE_TYPE_VULKAN, NULL, NULL, 0);
            if (r < 0) {
                axv_log("no Vulkan device: %s", av_err2str(r));
                axv_device = NULL;
            }
        }
    }
    if (axv_device && (ref = av_buffer_ref(axv_device)))
        axv_device_users++;
    pthread_mutex_unlock(&axv_device_lock);
    return ref;
}

void axv_device_put(AVBufferRef **ref)
{
    if (!*ref)
        return;
    pthread_mutex_lock(&axv_device_lock);
    av_buffer_unref(ref);
    if (--axv_device_users == 0)
        av_buffer_unref(&axv_device);
    pthread_mutex_unlock(&axv_device_lock);
}

static void axv_ffmpeg_quiet(void)
{
    av_log_set_level(axv_logging() >= 2 ? AV_LOG_VERBOSE : AV_LOG_QUIET);
}

void axv_ffmpeg_once(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;

    pthread_once(&once, axv_ffmpeg_quiet);
}
