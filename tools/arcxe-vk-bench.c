/* SPDX-License-Identifier: MIT */
/*
 * arcxe-vk-bench: portable headless Vulkan benchmark matching tools/arcxe-bench.m, plus Vulkan/kernel microbenchmarks
 * to isolate kext overhead vs ANV port overhead vs Metal driver overhead on macOS and Linux (Fedora 45).
 *
 * Build on macOS (loads libvulkan_intel.dylib directly or via --driver):
 *   clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -Wall -Iout/mesa-src/mesa/include tools/arcxe-vk-bench.c -lpthread -lm -o out/arcxe-vk-bench
 *
 * Build on Linux (loads libvulkan.so.1 via Vulkan loader):
 *   cc -O2 -Wall -DARCXE_VK_LOADER tools/arcxe-vk-bench.c -ldl -lpthread -lm -o arcxe-vk-bench
 *
 * Usage: arcxe-vk-bench [--driver <path>] [--only <name>[,<name>...]] [--frames <n>]
 *   names: draws state fill depth geometry compute compute-gflops vram-bw submit submit-q bo-map-unmap alloc multi-thread upload readback
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>

#if defined(__APPLE__)
#include <libgen.h>
#include <mach-o/dyld.h>
#endif

#include "arcxe-vk-bench-spv.h"

/* --- timing & stats ------------------------------------------------------------------------------------------ */

static double now_ms(void)
{
    struct timespec ts;
#if defined(CLOCK_MONOTONIC)
    clock_gettime(CLOCK_MONOTONIC, &ts);
#else
    clock_gettime(CLOCK_REALTIME, &ts);
#endif
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static void cpu_ms(double *user, double *sys)
{
    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    *user = ru.ru_utime.tv_sec * 1e3 + ru.ru_utime.tv_usec / 1e3;
    *sys = ru.ru_stime.tv_sec * 1e3 + ru.ru_stime.tv_usec / 1e3;
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

struct series {
    double v[2048];
    int n;
    double user0, sys0, user, sys;
};

static void s_begin(struct series *s) { s->n = 0; cpu_ms(&s->user0, &s->sys0); }
static void s_add(struct series *s, double v) { if (s->n < 2048) s->v[s->n++] = v; }
static void s_end(struct series *s)
{
    double u, k;
    cpu_ms(&u, &k);
    s->user = (u - s->user0) / (s->n ? s->n : 1);
    s->sys = (k - s->sys0) / (s->n ? s->n : 1);
    if (s->n > 1)
        qsort(s->v, (size_t)s->n, sizeof(s->v[0]), cmp_double);
}
static double s_med(const struct series *s) { return s->n ? s->v[s->n / 2] : 0; }
static double s_best(const struct series *s) { return s->n ? s->v[0] : 0; }

static void line(const char *name, double figure, const char *unit, const struct series *s, const char *more)
{
    printf("%-14s %12.1f %-13s frame %8.3f ms median, %8.3f best; cpu %7.3f user %7.3f sys%s%s\n",
           name, figure, unit, s_med(s), s_best(s), s->user, s->sys,
           more && more[0] ? "; " : "", more ? more : "");
    fflush(stdout);
}

static const char *g_only = NULL;
static int g_frames = 30;
static const char *g_driver = NULL;

static bool want(const char *name)
{
    if (!g_only) return true;
    size_t len = strlen(name);
    for (const char *p = g_only; *p;) {
        const char *e = strchr(p, ',');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        if (n == len && !strncmp(p, name, n)) return true;
        p += n + (e ? 1 : 0);
    }
    return false;
}

/* --- Vulkan loader / ICD ------------------------------------------------------------------------------------- */

#define VK_FNS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkCreateDevice) X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkQueueWaitIdle) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkFreeCommandBuffers) \
    X(vkResetCommandBuffer) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkDestroyPipeline) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) \
    X(vkCmdPipelineBarrier) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) \
    X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDispatch) X(vkCmdPushConstants) \
    X(vkCmdBindDescriptorSets) X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) \
    X(vkCmdFillBuffer)

static struct {
    PFN_vkGetInstanceProcAddr get;
    PFN_vkCreateInstance vkCreateInstance;
#define X(n) PFN_##n n;
    VK_FNS(X)
#undef X
} vk;

static VkInstance g_inst;
static VkPhysicalDevice g_phys;
static VkPhysicalDeviceMemoryProperties g_mem;
static VkDevice g_dev;
static VkQueue g_gfx_q, g_comp_q;
static uint32_t g_gfx_fam = UINT32_MAX, g_comp_fam = UINT32_MAX;
static VkCommandPool g_gfx_pool, g_comp_pool;
static bool g_has_dedicated_compute = false;

static void die(const char *msg, VkResult r)
{
    fprintf(stderr, "FATAL: %s (VkResult=%d)\n", msg, (int)r);
    exit(1);
}
#define VK_CHECK(expr) do { VkResult _r = (expr); if (_r != VK_SUCCESS) die(#expr, _r); } while (0)

static bool load_vk(void)
{
    const char *path = g_driver;
    void *lib = NULL;
#if defined(ARCXE_VK_LOADER)
    if (!path) path = "libvulkan.so.1";
    lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
#else
    static char def[4096];
    if (!path) {
        path = getenv("ARCXE_VK_DRIVER");
    }
#if defined(__APPLE__)
    if (!path) {
        uint32_t len = sizeof(def);
        if (!_NSGetExecutablePath(def, &len)) {
            static char p[4096];
            snprintf(p, sizeof(p), "%s/libvulkan_intel.dylib", dirname(def));
            if (!access(p, R_OK)) path = p;
        }
    }
    if (!path) {
        const char *bundle = "/Library/GPUBundles/ArcXeMTLDriver.bundle/Contents/Resources/libvulkan_intel.dylib";
        if (!access(bundle, R_OK)) path = bundle;
    }
#endif
    if (path) lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
#endif
    if (!lib) {
        fprintf(stderr, "dlopen failed for %s: %s\n", path ? path : "(null)", dlerror());
        return false;
    }
    VkResult (*neg)(uint32_t *) = (VkResult (*)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    vk.get = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (neg && vk.get) {
        uint32_t ver = 5;
        if (neg(&ver) != VK_SUCCESS) return false;
    } else {
        vk.get = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    }
    if (!vk.get) return false;
    vk.vkCreateInstance = (PFN_vkCreateInstance)vk.get(NULL, "vkCreateInstance");
    if (!vk.vkCreateInstance) return false;

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "arcxe-vk-bench",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VK_CHECK(vk.vkCreateInstance(&ici, NULL, &g_inst));
#define X(n) vk.n = (PFN_##n)vk.get(g_inst, #n);
    VK_FNS(X)
#undef X
    uint32_t n = 0;
    VK_CHECK(vk.vkEnumeratePhysicalDevices(g_inst, &n, NULL));
    if (!n) { fprintf(stderr, "no Vulkan devices\n"); return false; }
    VkPhysicalDevice devs[16];
    if (n > 16) n = 16;
    VK_CHECK(vk.vkEnumeratePhysicalDevices(g_inst, &n, devs));
    g_phys = devs[0];
    VkPhysicalDeviceProperties props;
    for (uint32_t i = 0; i < n; i++) {
        vk.vkGetPhysicalDeviceProperties(devs[i], &props);
        if (props.vendorID == 0x8086) { g_phys = devs[i]; break; }
    }
    vk.vkGetPhysicalDeviceProperties(g_phys, &props);
    vk.vkGetPhysicalDeviceMemoryProperties(g_phys, &g_mem);
    printf("arcxe-vk-bench on %s (vendor %04x device %04x, api %u.%u.%u), %d frames\n",
           props.deviceName, props.vendorID, props.deviceID,
           VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion),
           g_frames);
    printf("heaps:");
    for (uint32_t i = 0; i < g_mem.memoryHeapCount; i++)
        printf(" [%u]=%lluMiB%s", i, (unsigned long long)(g_mem.memoryHeaps[i].size >> 20),
               (g_mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) ? "(dev)" : "(sys)");
    printf("\n");

    uint32_t qn = 0;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &qn, NULL);
    VkQueueFamilyProperties qf[16];
    if (qn > 16) qn = 16;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &qn, qf);
    printf("queues:");
    for (uint32_t i = 0; i < qn; i++) {
        printf(" [%u]=%u(flags=0x%x)", i, qf[i].queueCount, qf[i].queueFlags);
        if (g_gfx_fam == UINT32_MAX && (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            g_gfx_fam = i;
        if ((qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            g_comp_fam = i;
            g_has_dedicated_compute = true;
        }
    }
    printf("\n");
    if (g_gfx_fam == UINT32_MAX) { fprintf(stderr, "no graphics queue\n"); return false; }
    if (g_comp_fam == UINT32_MAX) g_comp_fam = g_gfx_fam;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci[2] = {
        { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_gfx_fam, .queueCount = 1, .pQueuePriorities = &prio },
        { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_comp_fam, .queueCount = 1, .pQueuePriorities = &prio },
    };
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .dynamicRendering = VK_TRUE,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &f13,
        .queueCreateInfoCount = g_has_dedicated_compute ? 2u : 1u,
        .pQueueCreateInfos = qci,
    };
    VK_CHECK(vk.vkCreateDevice(g_phys, &dci, NULL, &g_dev));
    vk.vkGetDeviceQueue(g_dev, g_gfx_fam, 0, &g_gfx_q);
    vk.vkGetDeviceQueue(g_dev, g_comp_fam, 0, &g_comp_q);

    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = g_gfx_fam,
    };
    VK_CHECK(vk.vkCreateCommandPool(g_dev, &pci, NULL, &g_gfx_pool));
    if (g_has_dedicated_compute) {
        pci.queueFamilyIndex = g_comp_fam;
        VK_CHECK(vk.vkCreateCommandPool(g_dev, &pci, NULL, &g_comp_pool));
    } else {
        g_comp_pool = g_gfx_pool;
    }
    return true;
}

/* --- helpers ------------------------------------------------------------------------------------------------- */

static uint32_t find_mem(uint32_t bits, VkMemoryPropertyFlags req, VkMemoryPropertyFlags pref, VkMemoryPropertyFlags avoid)
{
    int best = -1, best_score = -1;
    for (uint32_t i = 0; i < g_mem.memoryTypeCount; i++) {
        if (!(bits & (1u << i))) continue;
        VkMemoryPropertyFlags f = g_mem.memoryTypes[i].propertyFlags;
        if ((f & req) != req) continue;
        int score = 0;
        if ((f & pref) == pref) score += 4;
        if (avoid && (f & avoid)) score -= 2;
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) die("no matching memory type", VK_ERROR_OUT_OF_DEVICE_MEMORY);
    return (uint32_t)best;
}

struct buf { VkBuffer b; VkDeviceMemory m; void *map; VkDeviceSize size; };
struct img { VkImage im; VkDeviceMemory m; VkImageView view; VkFormat fmt; uint32_t w, h; };

static struct buf mk_buf(VkDeviceSize sz, VkBufferUsageFlags usage, VkMemoryPropertyFlags req, VkMemoryPropertyFlags pref, VkMemoryPropertyFlags avoid, bool map)
{
    struct buf o = { .size = sz };
    VkBufferCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sz, .usage = usage };
    VK_CHECK(vk.vkCreateBuffer(g_dev, &ci, NULL, &o.b));
    VkMemoryRequirements mr;
    vk.vkGetBufferMemoryRequirements(g_dev, o.b, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = find_mem(mr.memoryTypeBits, req, pref, avoid) };
    VK_CHECK(vk.vkAllocateMemory(g_dev, &ai, NULL, &o.m));
    VK_CHECK(vk.vkBindBufferMemory(g_dev, o.b, o.m, 0));
    if (map) VK_CHECK(vk.vkMapMemory(g_dev, o.m, 0, sz, 0, &o.map));
    return o;
}

static void rm_buf(struct buf *o)
{
    if (o->map) vk.vkUnmapMemory(g_dev, o->m);
    if (o->b) vk.vkDestroyBuffer(g_dev, o->b, NULL);
    if (o->m) vk.vkFreeMemory(g_dev, o->m, NULL);
    memset(o, 0, sizeof(*o));
}

static struct img mk_img(uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags asp)
{
    struct img o = { .fmt = fmt, .w = w, .h = h };
    VkImageCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt,
        .extent = { w, h, 1 },
        .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VK_CHECK(vk.vkCreateImage(g_dev, &ci, NULL, &o.im));
    VkMemoryRequirements mr;
    vk.vkGetImageMemoryRequirements(g_dev, o.im, &mr);
    VkMemoryAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
                                .memoryTypeIndex = find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, 0) };
    VK_CHECK(vk.vkAllocateMemory(g_dev, &ai, NULL, &o.m));
    VK_CHECK(vk.vkBindImageMemory(g_dev, o.im, o.m, 0));
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = o.im,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = fmt,
        .subresourceRange = { asp, 0, 1, 0, 1 },
    };
    VK_CHECK(vk.vkCreateImageView(g_dev, &vci, NULL, &o.view));
    return o;
}

static void rm_img(struct img *o)
{
    if (o->view) vk.vkDestroyImageView(g_dev, o->view, NULL);
    if (o->im) vk.vkDestroyImage(g_dev, o->im, NULL);
    if (o->m) vk.vkFreeMemory(g_dev, o->m, NULL);
    memset(o, 0, sizeof(*o));
}

static VkShaderModule mk_mod(const uint32_t *code, size_t bytes)
{
    VkShaderModule m;
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code };
    VK_CHECK(vk.vkCreateShaderModule(g_dev, &ci, NULL, &m));
    return m;
}

static VkCommandBuffer alloc_cmd(VkCommandPool pool)
{
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VK_CHECK(vk.vkAllocateCommandBuffers(g_dev, &ai, &cb));
    return cb;
}

static void submit_wait(VkQueue q, VkCommandBuffer cb, VkFence f)
{
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    VK_CHECK(vk.vkResetFences(g_dev, 1, &f));
    VK_CHECK(vk.vkQueueSubmit(q, 1, &si, f));
    VK_CHECK(vk.vkWaitForFences(g_dev, 1, &f, VK_TRUE, UINT64_MAX));
}

static void img_barrier(VkCommandBuffer cb, VkImage im, VkImageAspectFlags asp, VkImageLayout oldl, VkImageLayout newl)
{
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .oldLayout = oldl, .newLayout = newl,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = im, .subresourceRange = { asp, 0, 1, 0, 1 },
    };
    vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            0, 0, NULL, 0, NULL, 1, &b);
}

static struct img mk_checker(uint32_t sz, uint8_t a, uint8_t b, VkCommandBuffer cb, VkFence f)
{
    struct img im = mk_img(sz, sz, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    struct buf st = mk_buf((VkDeviceSize)sz * sz * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, true);
    uint8_t *p = st.map;
    for (uint32_t y = 0; y < sz; y++)
        for (uint32_t x = 0; x < sz; x++) {
            uint8_t v = ((x >> 4) ^ (y >> 4)) & 1 ? a : b;
            uint8_t *q = p + ((size_t)y * sz + x) * 4;
            q[0] = v; q[1] = (uint8_t)(v ^ 0x55); q[2] = (uint8_t)(255 - v); q[3] = 255;
        }
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VK_CHECK(vk.vkBeginCommandBuffer(cb, &bi));
    img_barrier(cb, im.im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkBufferImageCopy r = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { sz, sz, 1 } };
    vk.vkCmdCopyBufferToImage(cb, st.b, im.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    img_barrier(cb, im.im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VK_CHECK(vk.vkEndCommandBuffer(cb));
    submit_wait(g_gfx_q, cb, f);
    rm_buf(&st);
    return im;
}

static VkPipeline mk_gfx_pipe(VkPipelineLayout pl, VkShaderModule vs, VkShaderModule fs,
                              VkFormat color, VkFormat depth, bool blend, bool depth_test, bool has_vtx)
{
    VkPipelineShaderStageCreateInfo st[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
    };
    VkVertexInputBindingDescription vb = { 0, 12, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va = { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = has_vtx ? 1u : 0u, .pVertexBindingDescriptions = &vb,
        .vertexAttributeDescriptionCount = has_vtx ? 1u : 0u, .pVertexAttributeDescriptions = &va,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = has_vtx ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
    };
    VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1 };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = depth_test ? VK_TRUE : VK_FALSE,
        .depthWriteEnable = depth_test ? VK_TRUE : VK_FALSE,
        .depthCompareOp = VK_COMPARE_OP_LESS,
    };
    VkPipelineColorBlendAttachmentState ba = {
        .blendEnable = blend ? VK_TRUE : VK_FALSE,
        .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA, .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .colorBlendOp = VK_BLEND_OP_ADD,
        .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        .alphaBlendOp = VK_BLEND_OP_ADD,
        .colorWriteMask = 0xf,
    };
    VkPipelineColorBlendStateCreateInfo cbs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dsi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dyn };
    VkPipelineRenderingCreateInfo ri = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &color,
        .depthAttachmentFormat = depth,
    };
    VkGraphicsPipelineCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &ri, .stageCount = 2, .pStages = st,
        .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp,
        .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = &ds,
        .pColorBlendState = &cbs, .pDynamicState = &dsi, .layout = pl,
    };
    VkPipeline p;
    VK_CHECK(vk.vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &pci, NULL, &p));
    return p;
}

/* --- benchmarks ---------------------------------------------------------------------------------------------- */

static void bench_draws(bool heavy)
{
    enum { N = 10000, W = 1920, H = 1080 };
    VkFence f; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(vk.vkCreateFence(g_dev, &fci, NULL, &f));
    VkCommandBuffer cb = alloc_cmd(g_gfx_pool);

    struct img color = mk_img(W, H, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    struct img depth = mk_img(W, H, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
    struct img tex[4];
    for (int i = 0; i < 4; i++) tex[i] = mk_checker(64, (uint8_t)(255 - i * 50), (uint8_t)(i * 40), cb, f);
    VkSampler smp;
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR };
    VK_CHECK(vk.vkCreateSampler(g_dev, &sci, NULL, &smp));

    VkDescriptorSetLayoutBinding bnd[2] = {
        { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorSetLayout dsl;
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bnd };
    VK_CHECK(vk.vkCreateDescriptorSetLayout(g_dev, &dslci, NULL, &dsl));
    VkPipelineLayout pl;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl };
    VK_CHECK(vk.vkCreatePipelineLayout(g_dev, &plci, NULL, &pl));
    VkShaderModule vs = mk_mod(quad_vert_spv, sizeof(quad_vert_spv)), fs = mk_mod(quad_frag_spv, sizeof(quad_frag_spv));
    VkPipeline pipe[2] = {
        mk_gfx_pipe(pl, vs, fs, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_D32_SFLOAT, false, false, false),
        mk_gfx_pipe(pl, vs, fs, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_D32_SFLOAT, true, false, false),
    };

    const uint32_t stride = 256;
    struct buf per[2];
    for (int b = 0; b < 2; b++) {
        per[b] = mk_buf((VkDeviceSize)N * stride, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, true);
        for (int i = 0; i < N; i++) {
            float *d = (float *)((uint8_t *)per[b].map + (size_t)i * stride);
            float x = (float)(i % 100) / 50.0f - 1.0f, y = (float)(i / 100) / 50.0f - 1.0f;
            d[0] = x; d[1] = y; d[2] = 0.018f; d[3] = 0.018f;
            d[4] = 1.0f; d[5] = (float)(i & 7) / 7.0f; d[6] = b ? 0.5f : 1.0f; d[7] = 0.8f;
        }
    }

    VkDescriptorPoolSize ps[2] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 8 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 },
    };
    VkDescriptorPool dp;
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 8, .poolSizeCount = 2, .pPoolSizes = ps };
    VK_CHECK(vk.vkCreateDescriptorPool(g_dev, &dpci, NULL, &dp));
    VkDescriptorSet sets[8];
    VkDescriptorSetLayout dsls[8];
    for (int i = 0; i < 8; i++) dsls[i] = dsl;
    VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 8, .pSetLayouts = dsls };
    VK_CHECK(vk.vkAllocateDescriptorSets(g_dev, &dsai, sets));
    for (int i = 0; i < 8; i++) {
        VkDescriptorBufferInfo bi = { per[i >> 2].b, 0, 32 };
        VkDescriptorImageInfo ii = { smp, tex[i & 3].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkWriteDescriptorSet w[2] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[i], .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[i], .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii },
        };
        vk.vkUpdateDescriptorSets(g_dev, 2, w, 0, NULL);
    }

    struct series total, encode;
    for (int fr = -3; fr < g_frames; fr++) {
        if (fr == 0) { s_begin(&total); encode.n = 0; }
        double t0 = now_ms();
        VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        VK_CHECK(vk.vkBeginCommandBuffer(cb, &cbi));
        if (fr == -3) {
            img_barrier(cb, color.im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            img_barrier(cb, depth.im, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
        }
        VkRenderingAttachmentInfo ca = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = color.view,
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = { .color = { { 0.1f, 0.2f, 0.3f, 1.0f } } },
        };
        VkRenderingAttachmentInfo da = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = depth.view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .clearValue = { .depthStencil = { 1.0f, 0 } },
        };
        VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { W, H } },
                               .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = &da };
        vk.vkCmdBeginRendering(cb, &ri);
        VkViewport vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
        VkRect2D sc = { { 0, 0 }, { W, H } };
        vk.vkCmdSetViewport(cb, 0, 1, &vp);
        vk.vkCmdSetScissor(cb, 0, 1, &sc);
        vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe[0]);
        for (int i = 0; i < N; i++) {
            uint32_t off = (uint32_t)i * stride;
            if (heavy) {
                vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe[i & 1]);
                vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &sets[((i & 1) << 2) | (i & 3)], 1, &off);
            } else {
                vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &sets[(i >> 4) & 3], 1, &off);
            }
            vk.vkCmdDraw(cb, 4, 1, 0, 0);
        }
        vk.vkCmdEndRendering(cb);
        VK_CHECK(vk.vkEndCommandBuffer(cb));
        double t1 = now_ms();
        submit_wait(g_gfx_q, cb, f);
        double t2 = now_ms();
        if (fr >= 0) { s_add(&total, t2 - t0); s_add(&encode, t1 - t0); }
    }
    s_end(&total);
    if (encode.n > 1) qsort(encode.v, (size_t)encode.n, sizeof(encode.v[0]), cmp_double);
    char more[128];
    snprintf(more, sizeof(more), "encode %.3f ms (%.0f ns/draw), submit+wait %.3f ms",
             s_med(&encode), s_med(&encode) * 1e6 / N, s_med(&total) - s_med(&encode));
    line(heavy ? "state" : "draws", N / s_med(&total), "kdraws/s", &total, more);

    vk.vkDestroyDescriptorPool(g_dev, dp, NULL);
    for (int i = 0; i < 2; i++) { rm_buf(&per[i]); vk.vkDestroyPipeline(g_dev, pipe[i], NULL); }
    vk.vkDestroyShaderModule(g_dev, vs, NULL); vk.vkDestroyShaderModule(g_dev, fs, NULL);
    vk.vkDestroyPipelineLayout(g_dev, pl, NULL); vk.vkDestroyDescriptorSetLayout(g_dev, dsl, NULL);
    vk.vkDestroySampler(g_dev, smp, NULL);
    for (int i = 0; i < 4; i++) rm_img(&tex[i]);
    rm_img(&depth); rm_img(&color);
    vk.vkFreeCommandBuffers(g_dev, g_gfx_pool, 1, &cb);
    vk.vkDestroyFence(g_dev, f, NULL);
}

static void bench_fill(bool with_depth)
{
    enum { LAYERS = 64, W = 2560, H = 1440 };
    VkFence f; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(vk.vkCreateFence(g_dev, &fci, NULL, &f));
    VkCommandBuffer cb = alloc_cmd(g_gfx_pool);

    struct img color = mk_img(W, H, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    struct img depth = with_depth ? mk_img(W, H, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT) : (struct img){0};
    struct img tex = mk_checker(1024, 255, 96, cb, f);
    VkSampler smp;
    VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR };
    VK_CHECK(vk.vkCreateSampler(g_dev, &sci, NULL, &smp));

    VkDescriptorSetLayoutBinding bnd[2] = {
        { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorSetLayout dsl;
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bnd };
    VK_CHECK(vk.vkCreateDescriptorSetLayout(g_dev, &dslci, NULL, &dsl));
    VkPipelineLayout pl;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl };
    VK_CHECK(vk.vkCreatePipelineLayout(g_dev, &plci, NULL, &pl));
    VkShaderModule vs = mk_mod(layer_vert_spv, sizeof(layer_vert_spv)), fs = mk_mod(quad_frag_spv, sizeof(quad_frag_spv));
    VkPipeline pipe = mk_gfx_pipe(pl, vs, fs, VK_FORMAT_B8G8R8A8_UNORM,
                                  with_depth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_UNDEFINED, !with_depth, with_depth, false);

    struct buf lb = mk_buf(LAYERS * 256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, true);
    for (int i = 0; i < LAYERS; i++) {
        float *l = (float *)((uint8_t *)lb.map + i * 256);
        l[0] = with_depth ? 0.1f + 0.8f * (float)i / LAYERS : 0.5f;
        l[1] = 0.5f; l[2] = 0; l[3] = 0;
    }
    VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1 }, { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 } };
    VkDescriptorPool dp;
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = ps };
    VK_CHECK(vk.vkCreateDescriptorPool(g_dev, &dpci, NULL, &dp));
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VK_CHECK(vk.vkAllocateDescriptorSets(g_dev, &dsai, &set));
    VkDescriptorBufferInfo bi = { lb.b, 0, 16 };
    VkDescriptorImageInfo ii = { smp, tex.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet w[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii },
    };
    vk.vkUpdateDescriptorSets(g_dev, 2, w, 0, NULL);

    struct series s;
    for (int fr = -3; fr < g_frames; fr++) {
        if (fr == 0) s_begin(&s);
        double t0 = now_ms();
        VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        VK_CHECK(vk.vkBeginCommandBuffer(cb, &cbi));
        if (fr == -3) {
            img_barrier(cb, color.im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            if (with_depth) img_barrier(cb, depth.im, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
        }
        VkRenderingAttachmentInfo ca = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = color.view,
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = { .color = { { 0.1f, 0.2f, 0.3f, 1.0f } } },
        };
        VkRenderingAttachmentInfo da = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = depth.view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .clearValue = { .depthStencil = { 1.0f, 0 } },
        };
        VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { W, H } },
                               .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca,
                               .pDepthAttachment = with_depth ? &da : NULL };
        vk.vkCmdBeginRendering(cb, &ri);
        VkViewport vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
        VkRect2D sc = { { 0, 0 }, { W, H } };
        vk.vkCmdSetViewport(cb, 0, 1, &vp); vk.vkCmdSetScissor(cb, 0, 1, &sc);
        vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        for (int i = 0; i < LAYERS; i++) {
            uint32_t off = (uint32_t)i * 256;
            vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 1, &off);
            vk.vkCmdDraw(cb, 3, 1, 0, 0);
        }
        vk.vkCmdEndRendering(cb);
        VK_CHECK(vk.vkEndCommandBuffer(cb));
        submit_wait(g_gfx_q, cb, f);
        if (fr >= 0) s_add(&s, now_ms() - t0);
    }
    s_end(&s);
    line(with_depth ? "depth" : "fill", (double)LAYERS * W * H / 1e6 / s_med(&s), "Gpixel/s", &s, NULL);

    vk.vkDestroyDescriptorPool(g_dev, dp, NULL); rm_buf(&lb);
    vk.vkDestroyPipeline(g_dev, pipe, NULL); vk.vkDestroyShaderModule(g_dev, vs, NULL); vk.vkDestroyShaderModule(g_dev, fs, NULL);
    vk.vkDestroyPipelineLayout(g_dev, pl, NULL); vk.vkDestroyDescriptorSetLayout(g_dev, dsl, NULL);
    vk.vkDestroySampler(g_dev, smp, NULL); rm_img(&tex);
    if (with_depth) rm_img(&depth);
    rm_img(&color);
    vk.vkFreeCommandBuffers(g_dev, g_gfx_pool, 1, &cb);
    vk.vkDestroyFence(g_dev, f, NULL);
}

static void bench_geometry(void)
{
    enum { GRID = 500, DRAWS = 20, W = 1920, H = 1080 };
    const uint32_t nv = (GRID + 1) * (GRID + 1), ni = GRID * GRID * 6;
    VkFence f; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(vk.vkCreateFence(g_dev, &fci, NULL, &f));
    VkCommandBuffer cb = alloc_cmd(g_gfx_pool);
    struct img color = mk_img(W, H, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    struct img depth = mk_img(W, H, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);

    VkDescriptorSetLayoutBinding bnd = { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL };
    VkDescriptorSetLayout dsl;
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &bnd };
    VK_CHECK(vk.vkCreateDescriptorSetLayout(g_dev, &dslci, NULL, &dsl));
    VkPipelineLayout pl;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl };
    VK_CHECK(vk.vkCreatePipelineLayout(g_dev, &plci, NULL, &pl));
    VkShaderModule vs = mk_mod(mesh_vert_spv, sizeof(mesh_vert_spv)), fs = mk_mod(mesh_frag_spv, sizeof(mesh_frag_spv));
    VkPipeline pipe = mk_gfx_pipe(pl, vs, fs, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_D32_SFLOAT, false, true, true);

    struct buf vb = mk_buf((VkDeviceSize)nv * 12, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, true);
    struct buf ib = mk_buf((VkDeviceSize)ni * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, true);
    struct buf mb = mk_buf((VkDeviceSize)DRAWS * 256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, true);
    float *v = vb.map; uint32_t *ix = ib.map;
    for (int y = 0; y <= GRID; y++)
        for (int x = 0; x <= GRID; x++) {
            *v++ = (float)x / GRID * 2.0f - 1.0f;
            *v++ = (float)y / GRID * 2.0f - 1.0f;
            *v++ = 0.3f * sinf((float)x * 0.05f) * cosf((float)y * 0.05f);
        }
    for (int y = 0; y < GRID; y++)
        for (int x = 0; x < GRID; x++) {
            uint32_t a = (uint32_t)(y * (GRID + 1) + x), b = a + 1, c = a + GRID + 1, d = c + 1;
            *ix++ = a; *ix++ = b; *ix++ = c; *ix++ = b; *ix++ = d; *ix++ = c;
        }
    for (int i = 0; i < DRAWS; i++) {
        float *m = (float *)((uint8_t *)mb.map + i * 256);
        float sc = 0.2f + 0.03f * (float)i;
        memset(m, 0, 64);
        m[0] = sc; m[5] = sc; m[10] = 0.5f; m[14] = 0.5f; m[15] = 1.0f;
    }

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1 };
    VkDescriptorPool dp;
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VK_CHECK(vk.vkCreateDescriptorPool(g_dev, &dpci, NULL, &dp));
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VK_CHECK(vk.vkAllocateDescriptorSets(g_dev, &dsai, &set));
    VkDescriptorBufferInfo bi = { mb.b, 0, 64 };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &bi };
    vk.vkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);

    struct series s;
    VkDeviceSize z = 0;
    for (int fr = -3; fr < g_frames; fr++) {
        if (fr == 0) s_begin(&s);
        double t0 = now_ms();
        VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        VK_CHECK(vk.vkBeginCommandBuffer(cb, &cbi));
        if (fr == -3) {
            img_barrier(cb, color.im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            img_barrier(cb, depth.im, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
        }
        VkRenderingAttachmentInfo ca = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = color.view,
            .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = { .color = { { 0.1f, 0.2f, 0.3f, 1.0f } } },
        };
        VkRenderingAttachmentInfo da = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = depth.view,
            .imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .clearValue = { .depthStencil = { 1.0f, 0 } },
        };
        VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { W, H } },
                               .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca, .pDepthAttachment = &da };
        vk.vkCmdBeginRendering(cb, &ri);
        VkViewport vp = { 0, 0, (float)W, (float)H, 0.0f, 1.0f };
        VkRect2D sc = { { 0, 0 }, { W, H } };
        vk.vkCmdSetViewport(cb, 0, 1, &vp); vk.vkCmdSetScissor(cb, 0, 1, &sc);
        vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vk.vkCmdBindVertexBuffers(cb, 0, 1, &vb.b, &z);
        vk.vkCmdBindIndexBuffer(cb, ib.b, 0, VK_INDEX_TYPE_UINT32);
        for (int i = 0; i < DRAWS; i++) {
            uint32_t off = (uint32_t)i * 256;
            vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &set, 1, &off);
            vk.vkCmdDrawIndexed(cb, ni, 1, 0, 0, 0);
        }
        vk.vkCmdEndRendering(cb);
        VK_CHECK(vk.vkEndCommandBuffer(cb));
        submit_wait(g_gfx_q, cb, f);
        if (fr >= 0) s_add(&s, now_ms() - t0);
    }
    s_end(&s);
    line("geometry", (double)DRAWS * GRID * GRID * 2 / 1e3 / s_med(&s), "Mtriangles/s", &s, NULL);

    vk.vkDestroyDescriptorPool(g_dev, dp, NULL);
    rm_buf(&vb); rm_buf(&ib); rm_buf(&mb);
    vk.vkDestroyPipeline(g_dev, pipe, NULL); vk.vkDestroyShaderModule(g_dev, vs, NULL); vk.vkDestroyShaderModule(g_dev, fs, NULL);
    vk.vkDestroyPipelineLayout(g_dev, pl, NULL); vk.vkDestroyDescriptorSetLayout(g_dev, dsl, NULL);
    rm_img(&depth); rm_img(&color);
    vk.vkFreeCommandBuffers(g_dev, g_gfx_pool, 1, &cb);
    vk.vkDestroyFence(g_dev, f, NULL);
}

static void bench_compute(void)
{
    enum { SIZE = 2048 };
    VkFence f; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(vk.vkCreateFence(g_dev, &fci, NULL, &f));
    VkCommandBuffer cb = alloc_cmd(g_comp_pool);
    struct img out = mk_img(SIZE, SIZE, VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT);

    VkDescriptorSetLayoutBinding bnd = { 0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    VkDescriptorSetLayout dsl;
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &bnd };
    VK_CHECK(vk.vkCreateDescriptorSetLayout(g_dev, &dslci, NULL, &dsl));
    VkPipelineLayout pl;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl };
    VK_CHECK(vk.vkCreatePipelineLayout(g_dev, &plci, NULL, &pl));
    VkShaderModule cs = mk_mod(mandel_comp_spv, sizeof(mandel_comp_spv));
    VkComputePipelineCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cs, .pName = "main" },
        .layout = pl,
    };
    VkPipeline pipe;
    VK_CHECK(vk.vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &pci, NULL, &pipe));
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 };
    VkDescriptorPool dp;
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VK_CHECK(vk.vkCreateDescriptorPool(g_dev, &dpci, NULL, &dp));
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VK_CHECK(vk.vkAllocateDescriptorSets(g_dev, &dsai, &set));
    VkDescriptorImageInfo ii = { VK_NULL_HANDLE, out.view, VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &ii };
    vk.vkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);

    struct series s;
    for (int fr = -3; fr < g_frames; fr++) {
        if (fr == 0) s_begin(&s);
        double t0 = now_ms();
        VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        VK_CHECK(vk.vkBeginCommandBuffer(cb, &cbi));
        if (fr == -3) img_barrier(cb, out.im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
        vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
        vk.vkCmdDispatch(cb, SIZE / 8, SIZE / 8, 1);
        VK_CHECK(vk.vkEndCommandBuffer(cb));
        submit_wait(g_comp_q, cb, f);
        if (fr >= 0) s_add(&s, now_ms() - t0);
    }
    s_end(&s);
    line("compute", (double)SIZE * SIZE * 64 / 1e6 / s_med(&s), "Gsteps/s", &s,
         g_has_dedicated_compute ? "dedicated compute queue" : "graphics queue");

    vk.vkDestroyDescriptorPool(g_dev, dp, NULL);
    vk.vkDestroyPipeline(g_dev, pipe, NULL); vk.vkDestroyShaderModule(g_dev, cs, NULL);
    vk.vkDestroyPipelineLayout(g_dev, pl, NULL); vk.vkDestroyDescriptorSetLayout(g_dev, dsl, NULL);
    rm_img(&out);
    vk.vkFreeCommandBuffers(g_dev, g_comp_pool, 1, &cb);
    vk.vkDestroyFence(g_dev, f, NULL);
}

static void bench_gflops(void)
{
    enum { THREADS = 1024 * 1024, ITERS = 512 };
    VkFence f; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(vk.vkCreateFence(g_dev, &fci, NULL, &f));
    VkCommandBuffer cb = alloc_cmd(g_comp_pool);
    struct buf out = mk_buf((VkDeviceSize)THREADS * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, 0, false);

    VkDescriptorSetLayoutBinding bnd = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
    VkDescriptorSetLayout dsl;
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &bnd };
    VK_CHECK(vk.vkCreateDescriptorSetLayout(g_dev, &dslci, NULL, &dsl));
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 };
    VkPipelineLayout pl;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VK_CHECK(vk.vkCreatePipelineLayout(g_dev, &plci, NULL, &pl));
    VkShaderModule cs = mk_mod(fma_comp_spv, sizeof(fma_comp_spv));
    VkComputePipelineCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cs, .pName = "main" },
        .layout = pl,
    };
    VkPipeline pipe;
    VK_CHECK(vk.vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &pci, NULL, &pipe));
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    VkDescriptorPool dp;
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VK_CHECK(vk.vkCreateDescriptorPool(g_dev, &dpci, NULL, &dp));
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VK_CHECK(vk.vkAllocateDescriptorSets(g_dev, &dsai, &set));
    VkDescriptorBufferInfo bi = { out.b, 0, out.size };
    VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi };
    vk.vkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);

    uint32_t iters = ITERS;
    struct series s;
    for (int fr = -3; fr < g_frames; fr++) {
        if (fr == 0) s_begin(&s);
        double t0 = now_ms();
        VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        VK_CHECK(vk.vkBeginCommandBuffer(cb, &cbi));
        vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
        vk.vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, &iters);
        vk.vkCmdDispatch(cb, THREADS / 256, 1, 1);
        VK_CHECK(vk.vkEndCommandBuffer(cb));
        submit_wait(g_comp_q, cb, f);
        if (fr >= 0) s_add(&s, now_ms() - t0);
    }
    s_end(&s);
    /* 4 fma(vec4) = 16 mul+add = 32 FLOPs per iteration */
    double gflops = (double)THREADS * ITERS * 32.0 / 1e6 / s_med(&s);
    line("compute-gflops", gflops, "GFLOP/s", &s,
         g_has_dedicated_compute ? "dedicated compute queue" : "graphics queue");

    vk.vkDestroyDescriptorPool(g_dev, dp, NULL);
    vk.vkDestroyPipeline(g_dev, pipe, NULL); vk.vkDestroyShaderModule(g_dev, cs, NULL);
    vk.vkDestroyPipelineLayout(g_dev, pl, NULL); vk.vkDestroyDescriptorSetLayout(g_dev, dsl, NULL);
    rm_buf(&out);
    vk.vkFreeCommandBuffers(g_dev, g_comp_pool, 1, &cb);
    vk.vkDestroyFence(g_dev, f, NULL);
}

static void bench_vram_bw(void)
{
    const VkDeviceSize sz = 64ull << 20;
    VkFence f; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(vk.vkCreateFence(g_dev, &fci, NULL, &f));
    VkCommandBuffer cb = alloc_cmd(g_comp_pool);
    struct buf a = mk_buf(sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, 0, false);
    struct buf b = mk_buf(sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, 0, false);
    struct buf c = mk_buf(sz, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, 0, false);

    VkDescriptorSetLayoutBinding bnd[3] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
    };
    VkDescriptorSetLayout dsl;
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bnd };
    VK_CHECK(vk.vkCreateDescriptorSetLayout(g_dev, &dslci, NULL, &dsl));
    VkPipelineLayout pl;
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl };
    VK_CHECK(vk.vkCreatePipelineLayout(g_dev, &plci, NULL, &pl));
    VkShaderModule cs = mk_mod(triad_comp_spv, sizeof(triad_comp_spv));
    VkComputePipelineCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cs, .pName = "main" },
        .layout = pl,
    };
    VkPipeline pipe;
    VK_CHECK(vk.vkCreateComputePipelines(g_dev, VK_NULL_HANDLE, 1, &pci, NULL, &pipe));
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 };
    VkDescriptorPool dp;
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps };
    VK_CHECK(vk.vkCreateDescriptorPool(g_dev, &dpci, NULL, &dp));
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &dsl };
    VK_CHECK(vk.vkAllocateDescriptorSets(g_dev, &dsai, &set));
    VkDescriptorBufferInfo bi[3] = { { a.b, 0, sz }, { b.b, 0, sz }, { c.b, 0, sz } };
    VkWriteDescriptorSet w[3] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[2] },
    };
    vk.vkUpdateDescriptorSets(g_dev, 3, w, 0, NULL);

    struct series s;
    for (int fr = -3; fr < g_frames; fr++) {
        if (fr == 0) s_begin(&s);
        double t0 = now_ms();
        VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        VK_CHECK(vk.vkBeginCommandBuffer(cb, &cbi));
        vk.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vk.vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, NULL);
        vk.vkCmdDispatch(cb, (uint32_t)(sz / 16 / 256), 1, 1);
        VK_CHECK(vk.vkEndCommandBuffer(cb));
        submit_wait(g_comp_q, cb, f);
        if (fr >= 0) s_add(&s, now_ms() - t0);
    }
    s_end(&s);
    /* triad touches 3 x 64 MiB = 192 MiB */
    line("vram-bw", (3.0 * 64.0 / 1024.0) / (s_med(&s) / 1e3), "GiB/s", &s, "64 MiB triad");

    vk.vkDestroyDescriptorPool(g_dev, dp, NULL);
    vk.vkDestroyPipeline(g_dev, pipe, NULL); vk.vkDestroyShaderModule(g_dev, cs, NULL);
    vk.vkDestroyPipelineLayout(g_dev, pl, NULL); vk.vkDestroyDescriptorSetLayout(g_dev, dsl, NULL);
    rm_buf(&a); rm_buf(&b); rm_buf(&c);
    vk.vkFreeCommandBuffers(g_dev, g_comp_pool, 1, &cb);
    vk.vkDestroyFence(g_dev, f, NULL);
}

static void bench_submit(void)
{
    enum { N = 500 };
    struct buf a = mk_buf(4096, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, 0, false);
    struct buf b = mk_buf(4096, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, 0, false);
    VkFence f; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(vk.vkCreateFence(g_dev, &fci, NULL, &f));
    VkCommandBuffer cbs[N];
    VkCommandBufferAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_gfx_pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = N };
    VK_CHECK(vk.vkAllocateCommandBuffers(g_dev, &ai, cbs));
    VkBufferCopy reg = { 0, 0, 64 };
    struct series s;
    for (int fr = -1; fr < (g_frames + 9) / 10; fr++) {
        if (fr == 0) s_begin(&s);
        for (int i = 0; i < N; i++) {
            double t0 = now_ms();
            VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            VK_CHECK(vk.vkBeginCommandBuffer(cbs[0], &cbi));
            vk.vkCmdCopyBuffer(cbs[0], a.b, b.b, 1, &reg);
            VK_CHECK(vk.vkEndCommandBuffer(cbs[0]));
            submit_wait(g_gfx_q, cbs[0], f);
            if (fr >= 0) s_add(&s, now_ms() - t0);
        }
    }
    s_end(&s);
    line("submit", s_med(&s) * 1e3, "us/roundtrip", &s, NULL);

    for (int fr = -1; fr < (g_frames + 9) / 10; fr++) {
        if (fr == 0) s_begin(&s);
        double t0 = now_ms();
        for (int i = 0; i < N; i++) {
            VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            VK_CHECK(vk.vkBeginCommandBuffer(cbs[i], &cbi));
            vk.vkCmdCopyBuffer(cbs[i], a.b, b.b, 1, &reg);
            VK_CHECK(vk.vkEndCommandBuffer(cbs[i]));
            VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cbs[i] };
            VK_CHECK(vk.vkResetFences(g_dev, 1, &f));
            VK_CHECK(vk.vkQueueSubmit(g_gfx_q, 1, &si, i == N - 1 ? f : VK_NULL_HANDLE));
        }
        VK_CHECK(vk.vkWaitForFences(g_dev, 1, &f, VK_TRUE, UINT64_MAX));
        if (fr >= 0) s_add(&s, (now_ms() - t0) / N);
    }
    s_end(&s); s.user /= N; s.sys /= N;
    line("submit-q", s_med(&s) * 1e3, "us/commit", &s, "500 queued, last waited");

    vk.vkFreeCommandBuffers(g_dev, g_gfx_pool, N, cbs);
    vk.vkDestroyFence(g_dev, f, NULL);
    rm_buf(&a); rm_buf(&b);
}

static void bench_bo_map_unmap(void)
{
    enum { N = 1000 };
    const VkDeviceSize sizes[2] = { 65536, 4u << 20 };
    const char *names[2] = { "map-64k", "map-4m" };
    for (int k = 0; k < 2; k++) {
        struct buf b = mk_buf(sizes[k], VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, 0, false);
        struct series s;
        for (int fr = -1; fr < 5; fr++) {
            if (fr == 0) s_begin(&s);
            double t0 = now_ms();
            for (int i = 0; i < N; i++) {
                void *p = NULL;
                VK_CHECK(vk.vkMapMemory(g_dev, b.m, 0, sizes[k], 0, &p));
                ((volatile uint8_t *)p)[0] = (uint8_t)i;
                vk.vkUnmapMemory(g_dev, b.m);
            }
            if (fr >= 0) s_add(&s, (now_ms() - t0) / N);
        }
        s_end(&s); s.user /= N; s.sys /= N;
        line(names[k], s_med(&s) * 1e3, "us/map+unmap", &s, NULL);
        rm_buf(&b);
    }
}

static void bench_alloc(void)
{
    enum { N = 200 };
    struct series s;
    for (int fr = -1; fr < 3; fr++) {
        if (fr == 0) s_begin(&s);
        double t0 = now_ms();
        for (int i = 0; i < N; i++) {
            struct buf b = mk_buf(65536, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, true);
            ((volatile uint8_t *)b.map)[0] = 1;
            rm_buf(&b);
        }
        if (fr >= 0) s_add(&s, (now_ms() - t0) / N);
    }
    s_end(&s); s.user /= N; s.sys /= N;
    line("alloc-buf-hv", s_med(&s) * 1e3, "us/buffer", &s, "64 KiB host-visible");

    for (int fr = -1; fr < 3; fr++) {
        if (fr == 0) s_begin(&s);
        double t0 = now_ms();
        for (int i = 0; i < N; i++) {
            struct buf b = mk_buf(65536, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, 0, false);
            rm_buf(&b);
        }
        if (fr >= 0) s_add(&s, (now_ms() - t0) / N);
    }
    s_end(&s); s.user /= N; s.sys /= N;
    line("alloc-buf-dev", s_med(&s) * 1e3, "us/buffer", &s, "64 KiB device-local");

    for (int fr = -1; fr < 3; fr++) {
        if (fr == 0) s_begin(&s);
        double t0 = now_ms();
        for (int i = 0; i < N / 2; i++) {
            struct img im = mk_img(512, 512, VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
            rm_img(&im);
        }
        if (fr >= 0) s_add(&s, (now_ms() - t0) / (N / 2));
    }
    s_end(&s); s.user /= N / 2; s.sys /= N / 2;
    line("alloc-tex", s_med(&s) * 1e3, "us/image", &s, "512x512 device-local");
}

struct mt_arg { int id; int iters; double ms; };
static pthread_mutex_t g_q_mu = PTHREAD_MUTEX_INITIALIZER;
static void *mt_worker(void *p)
{
    struct mt_arg *a = p;
    VkCommandPool pool;
    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_gfx_fam };
    VK_CHECK(vk.vkCreateCommandPool(g_dev, &pci, NULL, &pool));
    VkCommandBuffer cb = alloc_cmd(pool);
    VkFence f; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(vk.vkCreateFence(g_dev, &fci, NULL, &f));
    struct buf src = mk_buf(65536, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, 0, false);
    struct buf dst = mk_buf(65536, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, 0, false);
    VkBufferCopy reg = { 0, 0, 64 };
    double t0 = now_ms();
    for (int i = 0; i < a->iters; i++) {
        void *m = NULL;
        VK_CHECK(vk.vkMapMemory(g_dev, src.m, 0, 65536, 0, &m));
        ((volatile uint8_t *)m)[0] = (uint8_t)i;
        vk.vkUnmapMemory(g_dev, src.m);
        VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        VK_CHECK(vk.vkBeginCommandBuffer(cb, &cbi));
        vk.vkCmdCopyBuffer(cb, src.b, dst.b, 1, &reg);
        VK_CHECK(vk.vkEndCommandBuffer(cb));
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
        VK_CHECK(vk.vkResetFences(g_dev, 1, &f));
        pthread_mutex_lock(&g_q_mu);
        VK_CHECK(vk.vkQueueSubmit(g_gfx_q, 1, &si, f));
        pthread_mutex_unlock(&g_q_mu);
        VK_CHECK(vk.vkWaitForFences(g_dev, 1, &f, VK_TRUE, UINT64_MAX));
    }
    a->ms = now_ms() - t0;
    rm_buf(&src); rm_buf(&dst);
    vk.vkDestroyFence(g_dev, f, NULL);
    vk.vkDestroyCommandPool(g_dev, pool, NULL);
    return NULL;
}

static void bench_multi_thread(void)
{
    enum { T = 4, ITERS = 250 };
    pthread_t th[T];
    struct mt_arg args[T];
    struct series s; s_begin(&s);
    double t0 = now_ms();
    for (int i = 0; i < T; i++) { args[i] = (struct mt_arg){ i, ITERS, 0 }; pthread_create(&th[i], NULL, mt_worker, &args[i]); }
    for (int i = 0; i < T; i++) pthread_join(th[i], NULL);
    double dt = now_ms() - t0;
    s_add(&s, dt); s_end(&s);
    char more[128];
    snprintf(more, sizeof(more), "4 threads x %d (map+unmap+submit+wait)", ITERS);
    line("multi-thread", (T * ITERS) / (dt / 1e3), "ops/s", &s, more);
}

static void bench_xfer(bool readback)
{
    enum { SIZE = 1024, N = 20 };
    VkFence f; VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VK_CHECK(vk.vkCreateFence(g_dev, &fci, NULL, &f));
    VkCommandBuffer cb = alloc_cmd(g_gfx_pool);
    struct img im = mk_img(SIZE, SIZE, VK_FORMAT_B8G8R8A8_UNORM,
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    VkDeviceSize sz = (VkDeviceSize)SIZE * SIZE * 4;
    struct buf st = mk_buf(sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0, true);
    uint8_t *cpu = malloc(sz);
    memset(cpu, 0x5a, sz);
    memset(st.map, 0x5a, sz);
    VkBufferImageCopy r = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { SIZE, SIZE, 1 } };

    VkCommandBufferBeginInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VK_CHECK(vk.vkBeginCommandBuffer(cb, &cbi));
    img_barrier(cb, im.im, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                readback ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VK_CHECK(vk.vkEndCommandBuffer(cb));
    submit_wait(g_gfx_q, cb, f);

    struct series s;
    for (int fr = -3; fr < g_frames; fr++) {
        if (fr == 0) s_begin(&s);
        double t0 = now_ms();
        for (int i = 0; i < N; i++) {
            if (!readback) memcpy(st.map, cpu, sz);
            VK_CHECK(vk.vkBeginCommandBuffer(cb, &cbi));
            if (readback) vk.vkCmdCopyImageToBuffer(cb, im.im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, st.b, 1, &r);
            else vk.vkCmdCopyBufferToImage(cb, st.b, im.im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
            VK_CHECK(vk.vkEndCommandBuffer(cb));
            submit_wait(g_gfx_q, cb, f);
            if (readback) memcpy(cpu, st.map, sz);
        }
        if (fr >= 0) s_add(&s, (now_ms() - t0) / N);
    }
    s_end(&s); s.user /= N; s.sys /= N;
    line(readback ? "readback" : "upload", 4.0 / s_med(&s) * 1e3, "MiB/s", &s, "1024x1024 RGBA8 staging");

    free(cpu); rm_buf(&st); rm_img(&im);
    vk.vkFreeCommandBuffers(g_dev, g_gfx_pool, 1, &cb);
    vk.vkDestroyFence(g_dev, f, NULL);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--driver") && i + 1 < argc) g_driver = argv[++i];
        else if (!strcmp(argv[i], "--only") && i + 1 < argc) g_only = argv[++i];
        else if (!strcmp(argv[i], "--frames") && i + 1 < argc) g_frames = atoi(argv[++i]);
        else {
            fprintf(stderr, "usage: arcxe-vk-bench [--driver <path>] [--only <names>] [--frames <n>]\n");
            return 2;
        }
    }
    if (g_frames < 1 || g_frames > 1000) g_frames = 30;
    if (!load_vk()) return 1;
    if (want("draws")) bench_draws(false);
    if (want("state")) bench_draws(true);
    if (want("fill")) bench_fill(false);
    if (want("depth")) bench_fill(true);
    if (want("geometry")) bench_geometry();
    if (want("compute")) bench_compute();
    if (want("compute-gflops")) bench_gflops();
    if (want("vram-bw")) bench_vram_bw();
    if (want("submit")) bench_submit();
    if (want("bo-map-unmap")) bench_bo_map_unmap();
    if (want("alloc")) bench_alloc();
    if (want("multi-thread")) bench_multi_thread();
    if (want("upload")) bench_xfer(false);
    if (want("readback")) bench_xfer(true);

    vk.vkDeviceWaitIdle(g_dev);
    if (g_has_dedicated_compute) vk.vkDestroyCommandPool(g_dev, g_comp_pool, NULL);
    vk.vkDestroyCommandPool(g_dev, g_gfx_pool, NULL);
    vk.vkDestroyDevice(g_dev, NULL);
    vk.vkDestroyInstance(g_inst, NULL);
    return 0;
}
