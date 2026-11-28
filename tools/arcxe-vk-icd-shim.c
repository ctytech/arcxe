/*
 * arcxe-vk-icd-shim: the one symbol a program wants from "the Vulkan library", on top of Mesa's driver.
 *
 * A program written for a Vulkan loader opens a library and takes vkGetInstanceProcAddr from it by name;
 * Khronos's conformance tests do exactly that (deqp-vk --deqp-vk-library-path=<this file>). Mesa's driver
 * exports only what a loader looks for: vk_icdNegotiateLoaderICDInterfaceVersion and vk_icdGetInstanceProcAddr.
 * This library is the few lines between the two, so that no Vulkan loader has to be built or installed:
 * it loads the driver, negotiates the interface as a loader would (as tools/arcxe-vk.c does), and hands every
 * question to the driver. Nothing is added, filtered or wrapped: what the program calls are the driver's own
 * functions. What a loader would do besides (layers, several drivers, sorting devices) does not exist here.
 *
 * The driver is libvulkan_intel.dylib in the directory this library is in, or the file named by
 * ARCXE_VK_DRIVER.
 *
 *   clang -arch x86_64 -O2 -Wall -dynamiclib tools/arcxe-vk-icd-shim.c -o out/anv/libarcxe_vk_shim.dylib
 */
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*shim_void_fn)(void);
typedef shim_void_fn (*shim_gipa_fn)(void *instance, const char *name);

static pthread_once_t shim_once = PTHREAD_ONCE_INIT;
static shim_gipa_fn shim_gipa;

__attribute__((visibility("default"))) shim_void_fn vkGetInstanceProcAddr(void *instance, const char *name);

static void shim_load(void)
{
    char path[PATH_MAX];
    const char *env = getenv("ARCXE_VK_DRIVER");

    if (env && *env) {
        snprintf(path, sizeof(path), "%s", env);
    } else {
        Dl_info me;
        char *slash;

        if (!dladdr((void *)&vkGetInstanceProcAddr, &me) || !me.dli_fname) {
            fprintf(stderr, "arcxe-vk-icd-shim: cannot find where this library is; set ARCXE_VK_DRIVER\n");
            return;
        }
        snprintf(path, sizeof(path), "%s", me.dli_fname);
        slash = strrchr(path, '/');
        snprintf(slash ? slash + 1 : path, sizeof(path) - (size_t)(slash ? slash + 1 - path : 0), "libvulkan_intel.dylib");
    }

    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "arcxe-vk-icd-shim: %s\n", dlerror());
        return;
    }
    int32_t (*negotiate)(uint32_t *) = (int32_t (*)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    shim_gipa_fn gipa = (shim_gipa_fn)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!negotiate || !gipa) {
        fprintf(stderr, "arcxe-vk-icd-shim: %s is not a Vulkan driver (no vk_icd entry points)\n", path);
        return;
    }
    /* Version 5: the driver answers VK_ERROR_INCOMPATIBLE_DRIVER itself and takes Vulkan 1.1 and later. */
    uint32_t version = 5;
    int32_t r = negotiate(&version);
    if (r != 0 || version < 5) {
        fprintf(stderr, "arcxe-vk-icd-shim: the driver refused loader interface 5 (result %d, version %u)\n", r, version);
        return;
    }
    if (getenv("ARCXE_VK_SHIM_VERBOSE"))
        fprintf(stderr, "arcxe-vk-icd-shim: %s, loader interface %u\n", path, version);
    shim_gipa = gipa;
}

shim_void_fn vkGetInstanceProcAddr(void *instance, const char *name)
{
    pthread_once(&shim_once, shim_load);
    return shim_gipa ? shim_gipa(instance, name) : NULL;
}
