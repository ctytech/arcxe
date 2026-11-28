/* SPDX-License-Identifier: MIT */
/*
 * arcxe-vk: Mesa's Intel Vulkan driver (ANV) on ArcXe, without a Vulkan loader.
 *
 * The program loads libvulkan_intel.dylib (build/build_anv.sh) by itself, asks it for its entry points the way a
 * loader does (vk_icdGetInstanceProcAddr) and then, with nothing between it and the driver:
 *
 *   info      finds the card, prints its properties, memory heaps and queue families, and checks that nothing
 *             which passes a file descriptor is offered
 *   device    creates a device (ANV submits its own first batches here and waits for them) and has an empty
 *             command buffer executed
 *   triangle  draws a triangle with a colour at each corner into an offscreen image, copies the image into a
 *             buffer and checks every pixel: the clear colour outside, the corner colours blended inside
 *   compute   has a compute shader fill a buffer and checks every value
 *   plumbing  what the port to ArcXe changed in Mesa, through Vulkan: waits that time out when they should
 *             (absolute times are converted between two clocks), calibrated timestamps of the card and the CPU,
 *             two mappings of small allocations that share a buffer, and memory of the process itself that the
 *             card writes into (a host pointer)
 *
 * With no option it runs all five once. Options:
 *   --driver <file>   the driver (default: libvulkan_intel.dylib beside this program, then ARCXE_VK_DRIVER)
 *   --only <part>     info, device, triangle, compute or plumbing (info and device always run first)
 *   --frames <n>      draw the triangle and run the compute shader n times on one device (default 1)
 *   --loop <n>        run the whole sequence n times, each on a device of its own
 *   --die-mid         exit in the middle: after a draw and a dispatch were submitted, without waiting for them
 *                     and without giving anything back
 *   --hang            first hand the card a compute shader that never ends, on a device of its own: how long
 *                     the wait for its fence takes and what it returns, what Mesa answers afterwards (the
 *                     device is lost), and that everything can still be given back; then the usual sequence
 *                     on a new device in the same process. What the driver did is in the kernel log
 *   --driver may also name a library with vkGetInstanceProcAddr (tools/arcxe-vk-icd-shim.c)
 *   --ppm <file>      write the triangle's picture as it came back
 *   -v                print every check, not only the failed ones
 *
 * Only root can open ArcXe unless client-any-user=1, and the driver must be serving (level 6 or higher).
 *
 * Build (x86_64, on the Mac with the Mesa tree or on the test PC; <mesa> is where Mesa's include/ is):
 *   clang -arch x86_64 -O2 -Wall -I<mesa>/include tools/arcxe-vk.c -o out/anv/arcxe-vk
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <libgen.h>
#include <mach-o/dyld.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "arcxe-vk-spv.h"

/* --- checks -------------------------------------------------------------------------------------------------- */

static int g_checks, g_failed, g_verbose;

static void check_(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check_(int ok, const char *fmt, ...)
{
    va_list ap;

    g_checks++;
    if (ok && !g_verbose)
        return;
    if (!ok)
        g_failed++;
    printf("  %s ", ok ? "ok  " : "FAIL");
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

#define CHECK(cond, ...)    check_(!!(cond), __VA_ARGS__)
/* a step the rest cannot go on without */
#define NEED(cond, ...)     do { int ok_ = !!(cond); check_(ok_, __VA_ARGS__); if (!ok_) return false; } while (0)

static double now_ms(void)
{
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6;
}

/* --- the driver's functions ---------------------------------------------------------------------------------- */

#define VK_FUNCTIONS(X) \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkEnumerateDeviceExtensionProperties) \
    X(vkGetPhysicalDeviceExternalSemaphoreProperties) X(vkGetPhysicalDeviceExternalFenceProperties) \
    X(vkGetPhysicalDeviceExternalBufferProperties) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkCreateDevice) X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkQueueWaitIdle) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandBuffer) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkGetFenceStatus) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkDestroyPipeline) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) \
    X(vkCmdPipelineBarrier) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) \
    X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdBindVertexBuffers) X(vkCmdDraw) \
    X(vkCmdCopyImageToBuffer) X(vkCmdBindDescriptorSets) X(vkCmdPushConstants) X(vkCmdDispatch) \
    X(vkCmdFillBuffer) X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkWaitSemaphores) X(vkSignalSemaphore) \
    X(vkGetSemaphoreCounterValue) X(vkGetPhysicalDeviceCalibrateableTimeDomainsKHR) X(vkGetCalibratedTimestampsKHR) \
    X(vkGetMemoryHostPointerPropertiesEXT)

static struct {
    PFN_vkGetInstanceProcAddr get;      /* the driver's vk_icdGetInstanceProcAddr */
    PFN_vkCreateInstance vkCreateInstance;
    PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion;
#define X(name) PFN_##name name;
    VK_FUNCTIONS(X)
#undef X
} vk;

static const char *g_driver_path;

static bool load_driver(void)
{
    static char beside[4096];
    uint32_t len = sizeof(beside);
    const char *path = g_driver_path;
    uint32_t icd_version = 5;
    void *lib;

    if (!path && !_NSGetExecutablePath(beside, &len)) {
        static char dir[4096];

        snprintf(dir, sizeof(dir), "%s/libvulkan_intel.dylib", dirname(beside));
        if (!access(dir, R_OK))
            path = dir;
    }
    if (!path)
        path = getenv("ARCXE_VK_DRIVER");
    NEED(path, "a driver to load (--driver <file>, or libvulkan_intel.dylib beside this program)");

    lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    NEED(lib, "dlopen %s%s%s", path, lib ? "" : ": ", lib ? "" : dlerror());

    VkResult (*negotiate)(uint32_t *) = (VkResult (*)(uint32_t *))dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    vk.get = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!negotiate && !vk.get) {
        /* not a driver but a library a program written for a loader would open (tools/arcxe-vk-icd-shim.c,
         * which the conformance tests are run through): it has vkGetInstanceProcAddr and nothing to negotiate */
        vk.get = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
        NEED(vk.get, "the library exports vkGetInstanceProcAddr (or the two vk_icd entry points of a driver)");
    } else {
        NEED(negotiate && vk.get, "the driver exports vk_icdNegotiateLoaderICDInterfaceVersion and vk_icdGetInstanceProcAddr");
        NEED(negotiate(&icd_version) == VK_SUCCESS, "loader interface version %u agreed", icd_version);
    }

    vk.vkCreateInstance = (PFN_vkCreateInstance)vk.get(NULL, "vkCreateInstance");
    vk.vkEnumerateInstanceVersion = (PFN_vkEnumerateInstanceVersion)vk.get(NULL, "vkEnumerateInstanceVersion");
    NEED(vk.vkCreateInstance && vk.vkEnumerateInstanceVersion, "vkCreateInstance and vkEnumerateInstanceVersion found");
    return true;
}

static bool load_functions(VkInstance instance)
{
    const char *missing = NULL;

#define X(name) vk.name = (PFN_##name)vk.get(instance, #name); if (!vk.name && !missing) missing = #name;
    VK_FUNCTIONS(X)
#undef X
    NEED(!missing, "every function this program calls is in the driver%s%s", missing ? ", missing: " : "", missing ? missing : "");
    return true;
}

/* --- one run ------------------------------------------------------------------------------------------------- */

#define IMG_W 256
#define IMG_H 256
#define COMPUTE_COUNT 65573u            /* not a multiple of the shader's group size */
#define COMPUTE_GUARD 16u               /* words after them that must be left alone */
#define SENTINEL 0xdeadbeefu

struct run {
    VkInstance instance;
    VkPhysicalDevice phys;
    VkPhysicalDeviceMemoryProperties mem;
    float timestamp_period;             /* nanoseconds per tick of the card's clock */
    VkDeviceSize host_ptr_align;
    uint32_t family;
    VkDevice dev;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;

    /* triangle */
    VkImage image;
    VkDeviceMemory image_mem;
    VkImageView view;
    VkBuffer vbuf, readback;
    VkDeviceMemory vbuf_mem, readback_mem;
    void *vbuf_map;
    uint8_t *readback_map;
    VkShaderModule vert, frag;
    VkPipelineLayout tri_layout;
    VkPipeline tri_pipeline;

    /* compute */
    VkBuffer cbuf;
    VkDeviceMemory cbuf_mem;
    uint32_t *cbuf_map;
    VkShaderModule comp;
    VkDescriptorSetLayout set_layout;
    VkDescriptorPool desc_pool;
    VkDescriptorSet set;
    VkPipelineLayout comp_layout;
    VkPipeline comp_pipeline;
};

static const char *g_ppm;
static int g_frames = 1, g_die_mid;

static uint32_t memory_type(const struct run *r, uint32_t allowed, VkMemoryPropertyFlags want)
{
    for (uint32_t i = 0; i < r->mem.memoryTypeCount; i++) {
        if ((allowed & (1u << i)) && (r->mem.memoryTypes[i].propertyFlags & want) == want)
            return i;
    }
    return UINT32_MAX;
}

static bool has_extension(const VkExtensionProperties *ext, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(ext[i].extensionName, name))
            return true;
    }
    return false;
}

static bool part_info(struct run *r, bool print)
{
    uint32_t version = 0, n = 0;
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "arcxe-vk",
                              .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkPhysicalDevice devices[8];
    VkResult res;

    NEED(vk.vkEnumerateInstanceVersion(&version) == VK_SUCCESS && version >= VK_API_VERSION_1_3,
         "instance version %u.%u.%u", VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version), VK_API_VERSION_PATCH(version));
    res = vk.vkCreateInstance(&ici, NULL, &r->instance);
    NEED(res == VK_SUCCESS, "vkCreateInstance (%d)", res);
    if (!load_functions(r->instance))
        return false;

    n = 8;
    res = vk.vkEnumeratePhysicalDevices(r->instance, &n, devices);
    NEED((res == VK_SUCCESS || res == VK_INCOMPLETE) && n >= 1,
         "vkEnumeratePhysicalDevices: %u device(s) (%d)%s", n, res,
         n ? "" : ": is ArcXe serving (level 6 or higher), and is this root?");
    r->phys = devices[0];

    VkPhysicalDeviceDriverProperties drv = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES };
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT,
                                                    .pNext = &drv };
    VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &pci };
    vk.vkGetPhysicalDeviceProperties2(r->phys, &p2);
    const VkPhysicalDeviceProperties *p = &p2.properties;

    if (print) {
        printf("device: %s\n", p->deviceName);
        printf("  vendor %#06x device %#06x, type %d, at PCI %04x:%02x:%02x.%u\n", p->vendorID, p->deviceID, p->deviceType,
               pci.pciDomain, pci.pciBus, pci.pciDevice, pci.pciFunction);
        printf("  Vulkan %u.%u.%u, driver %s (%s), conformance %u.%u.%u.%u\n", VK_API_VERSION_MAJOR(p->apiVersion),
               VK_API_VERSION_MINOR(p->apiVersion), VK_API_VERSION_PATCH(p->apiVersion), drv.driverName, drv.driverInfo,
               drv.conformanceVersion.major, drv.conformanceVersion.minor, drv.conformanceVersion.subminor,
               drv.conformanceVersion.patch);
        printf("  limits: image 2D %u, viewports %u, compute groups %u x %u x %u, push constants %u bytes\n",
               p->limits.maxImageDimension2D, p->limits.maxViewports, p->limits.maxComputeWorkGroupCount[0],
               p->limits.maxComputeWorkGroupCount[1], p->limits.maxComputeWorkGroupCount[2], p->limits.maxPushConstantsSize);
    }
    CHECK(p->vendorID == 0x8086, "the vendor is Intel (%#x)", p->vendorID);
    CHECK(p->deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU, "it is a discrete card (type %d)", p->deviceType);
    CHECK(p->apiVersion >= VK_API_VERSION_1_3, "the device offers Vulkan 1.3 or later");
    r->timestamp_period = p->limits.timestampPeriod;

    vk.vkGetPhysicalDeviceMemoryProperties(r->phys, &r->mem);
    uint64_t local = 0, host = 0;
    for (uint32_t i = 0; i < r->mem.memoryHeapCount; i++) {
        const bool is_local = r->mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;

        if (print)
            printf("  heap %u: %llu MiB%s\n", i, (unsigned long long)(r->mem.memoryHeaps[i].size >> 20),
                   is_local ? ", on the card" : ", system memory");
        *(is_local ? &local : &host) += r->mem.memoryHeaps[i].size;
    }
    for (uint32_t i = 0; print && i < r->mem.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = r->mem.memoryTypes[i].propertyFlags;

        printf("  memory type %u: heap %u%s%s%s%s\n", i, r->mem.memoryTypes[i].heapIndex,
               f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? " device-local" : "",
               f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT ? " host-visible" : "",
               f & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT ? " coherent" : "",
               f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT ? " cached" : "");
    }
    CHECK(local >= (1ull << 30), "memory on the card: %llu MiB", (unsigned long long)(local >> 20));
    CHECK(host > 0, "system memory offered: %llu MiB", (unsigned long long)(host >> 20));
    CHECK(memory_type(r, ~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != UINT32_MAX &&
          memory_type(r, ~0u, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != UINT32_MAX,
          "a memory type on the card and one the CPU can map");

    VkQueueFamilyProperties fam[16];
    n = 16;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(r->phys, &n, fam);
    r->family = UINT32_MAX;
    for (uint32_t i = 0; i < n; i++) {
        if (print)
            printf("  queue family %u: %u queue(s)%s%s%s%s\n", i, fam[i].queueCount,
                   fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT ? " graphics" : "",
                   fam[i].queueFlags & VK_QUEUE_COMPUTE_BIT ? " compute" : "",
                   fam[i].queueFlags & VK_QUEUE_TRANSFER_BIT ? " transfer" : "",
                   fam[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT ? " sparse" : "");
        if (r->family == UINT32_MAX && (fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (fam[i].queueFlags & VK_QUEUE_COMPUTE_BIT))
            r->family = i;
    }
    NEED(r->family != UINT32_MAX, "a queue family that draws and computes (family %u of %u)", r->family, n);

    /* what cannot exist on a connection to ArcXe must not be offered */
    uint32_t next = 0;
    vk.vkEnumerateDeviceExtensionProperties(r->phys, NULL, &next, NULL);
    VkExtensionProperties *ext = calloc(next ? next : 1, sizeof(*ext));
    vk.vkEnumerateDeviceExtensionProperties(r->phys, NULL, &next, ext);
    if (print)
        printf("  %u device extensions\n", next);
    static const char *const never[] = { "VK_KHR_external_memory_fd", "VK_KHR_external_semaphore_fd", "VK_KHR_external_fence_fd",
                                         "VK_EXT_external_memory_dma_buf", "VK_EXT_image_drm_format_modifier",
                                         "VK_EXT_physical_device_drm", "VK_EXT_map_memory_placed", "VK_KHR_swapchain",
                                         "VK_KHR_performance_query" };
    for (size_t i = 0; i < sizeof(never) / sizeof(never[0]); i++)
        CHECK(!has_extension(ext, next, never[i]), "%s is not offered", never[i]);
    CHECK(has_extension(ext, next, "VK_KHR_timeline_semaphore") || p->apiVersion >= VK_API_VERSION_1_2, "timeline semaphores");
    CHECK(has_extension(ext, next, "VK_EXT_external_memory_host"), "VK_EXT_external_memory_host (host pointers) is offered");
    CHECK(has_extension(ext, next, "VK_KHR_calibrated_timestamps"), "VK_KHR_calibrated_timestamps is offered: the card's clock can be read");
    free(ext);

    VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
    VkPhysicalDeviceProperties2 p2h = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp };
    vk.vkGetPhysicalDeviceProperties2(r->phys, &p2h);
    r->host_ptr_align = hp.minImportedHostPointerAlignment;

    VkPhysicalDeviceExternalSemaphoreInfo si = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
                                                 .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT };
    VkExternalSemaphoreProperties sp = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES };
    vk.vkGetPhysicalDeviceExternalSemaphoreProperties(r->phys, &si, &sp);
    CHECK(!sp.externalSemaphoreFeatures, "a semaphore cannot be exported as a file descriptor (features %#x)", sp.externalSemaphoreFeatures);
    VkPhysicalDeviceExternalFenceInfo fi = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO,
                                             .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT };
    VkExternalFenceProperties fp = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES };
    vk.vkGetPhysicalDeviceExternalFenceProperties(r->phys, &fi, &fp);
    CHECK(!fp.externalFenceFeatures, "a fence cannot be exported as a sync file (features %#x)", fp.externalFenceFeatures);
    VkPhysicalDeviceExternalBufferInfo bi = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO,
                                              .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                              .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT };
    VkExternalBufferProperties bp = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES };
    vk.vkGetPhysicalDeviceExternalBufferProperties(r->phys, &bi, &bp);
    CHECK(!bp.externalMemoryProperties.externalMemoryFeatures, "a buffer's memory cannot be exported as a file descriptor (features %#x)",
          bp.externalMemoryProperties.externalMemoryFeatures);
    return true;
}

static bool submit_and_wait(struct run *r, const char *what, double *took_ms)
{
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &r->cmd };
    const double t0 = now_ms();
    VkResult res = vk.vkQueueSubmit(r->queue, 1, &si, r->fence);

    NEED(res == VK_SUCCESS, "%s: vkQueueSubmit (%d)", what, res);
    res = vk.vkWaitForFences(r->dev, 1, &r->fence, VK_TRUE, 10ull * 1000 * 1000 * 1000);
    if (took_ms)
        *took_ms = now_ms() - t0;
    NEED(res == VK_SUCCESS, "%s: the card finished it within 10 s (vkWaitForFences %d) after %.2f ms", what, res, now_ms() - t0);
    NEED(vk.vkResetFences(r->dev, 1, &r->fence) == VK_SUCCESS, "%s: fence reset", what);
    return true;
}

static bool part_device(struct run *r)
{
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = r->family,
                                    .queueCount = 1, .pQueuePriorities = &priority };
    VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                             .timelineSemaphore = VK_TRUE };
    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f12,
                                             .dynamicRendering = VK_TRUE };
    static const char *const extensions[] = { "VK_KHR_calibrated_timestamps", "VK_EXT_external_memory_host" };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f13, .queueCreateInfoCount = 1,
                               .pQueueCreateInfos = &qci, .enabledExtensionCount = 2, .ppEnabledExtensionNames = extensions };
    double t0 = now_ms(), took = 0;
    VkResult res = vk.vkCreateDevice(r->phys, &dci, NULL, &r->dev);

    /* ANV sets the card's state up with batches of its own in here, and waits for each */
    NEED(res == VK_SUCCESS, "vkCreateDevice (%d): the driver's own first batches ran, %.1f ms", res, now_ms() - t0);
    vk.vkGetDeviceQueue(r->dev, r->family, 0, &r->queue);
    NEED(r->queue, "the queue");

    VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = r->family };
    NEED(vk.vkCreateCommandPool(r->dev, &pci, NULL, &r->pool) == VK_SUCCESS, "command pool");
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = r->pool,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    NEED(vk.vkAllocateCommandBuffers(r->dev, &cai, &r->cmd) == VK_SUCCESS, "command buffer");
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    NEED(vk.vkCreateFence(r->dev, &fci, NULL, &r->fence) == VK_SUCCESS, "fence");

    /* a command buffer with nothing in it: a batch ANV writes, the card runs and the fence reports */
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    NEED(vk.vkBeginCommandBuffer(r->cmd, &bi) == VK_SUCCESS && vk.vkEndCommandBuffer(r->cmd) == VK_SUCCESS, "an empty command buffer");
    NEED(vk.vkGetFenceStatus(r->dev, r->fence) == VK_NOT_READY, "the fence is not signalled before the submit");
    if (!submit_and_wait(r, "empty command buffer", &took))
        return false;
    CHECK(1, "an empty command buffer was submitted and finished after %.2f ms", took);
    NEED(vk.vkQueueWaitIdle(r->queue) == VK_SUCCESS, "vkQueueWaitIdle");
    return true;
}

static bool make_buffer(struct run *r, VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer *buf, VkDeviceMemory *mem, void **map,
                        const char *what)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage,
                               .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkMemoryRequirements req;

    NEED(vk.vkCreateBuffer(r->dev, &bci, NULL, buf) == VK_SUCCESS, "%s: buffer of %llu bytes", what, (unsigned long long)size);
    vk.vkGetBufferMemoryRequirements(r->dev, *buf, &req);
    const uint32_t type = memory_type(r, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    NEED(type != UINT32_MAX, "%s: a memory type the CPU can map", what);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type };
    NEED(vk.vkAllocateMemory(r->dev, &mai, NULL, mem) == VK_SUCCESS, "%s: %llu bytes of memory type %u", what,
         (unsigned long long)req.size, type);
    NEED(vk.vkBindBufferMemory(r->dev, *buf, *mem, 0) == VK_SUCCESS, "%s: bound", what);
    NEED(vk.vkMapMemory(r->dev, *mem, 0, VK_WHOLE_SIZE, 0, map) == VK_SUCCESS && *map, "%s: mapped at %p", what, *map);
    return true;
}

/* The triangle, in normalized device coordinates, and what it is in pixels of a 256 x 256 picture. */
struct vertex {
    float x, y;
    float r, g, b;
};

static const struct vertex g_tri[3] = {
    { -0.5f, -0.5f, 1.0f, 0.0f, 0.0f },         /* pixel (64, 64): red */
    {  0.5f, -0.5f, 0.0f, 1.0f, 0.0f },         /* pixel (192, 64): green */
    {  0.0f,  0.5f, 0.0f, 0.0f, 1.0f },         /* pixel (128, 192): blue */
};

static bool triangle_setup(struct run *r)
{
    VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                              .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { IMG_W, IMG_H, 1 }, .mipLevels = 1, .arrayLayers = 1,
                              .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                              .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                              .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
    VkMemoryRequirements req;

    NEED(vk.vkCreateImage(r->dev, &ici, NULL, &r->image) == VK_SUCCESS, "triangle: a %d x %d RGBA8 image", IMG_W, IMG_H);
    vk.vkGetImageMemoryRequirements(r->dev, r->image, &req);
    const uint32_t type = memory_type(r, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    NEED(type != UINT32_MAX, "triangle: a memory type on the card for the image");
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type };
    NEED(vk.vkAllocateMemory(r->dev, &mai, NULL, &r->image_mem) == VK_SUCCESS, "triangle: %llu bytes on the card (type %u)",
         (unsigned long long)req.size, type);
    NEED(vk.vkBindImageMemory(r->dev, r->image, r->image_mem, 0) == VK_SUCCESS, "triangle: image bound");
    VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = r->image, .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                  .format = ici.format,
                                  .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    NEED(vk.vkCreateImageView(r->dev, &vci, NULL, &r->view) == VK_SUCCESS, "triangle: image view");

    void *map;
    if (!make_buffer(r, sizeof(g_tri), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &r->vbuf, &r->vbuf_mem, &r->vbuf_map, "vertex buffer"))
        return false;
    memcpy(r->vbuf_map, g_tri, sizeof(g_tri));
    if (!make_buffer(r, IMG_W * IMG_H * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &r->readback, &r->readback_mem, &map, "read-back buffer"))
        return false;
    r->readback_map = map;

    VkShaderModuleCreateInfo vs = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(tri_vert_spv),
                                    .pCode = tri_vert_spv };
    VkShaderModuleCreateInfo fs = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(tri_frag_spv),
                                    .pCode = tri_frag_spv };
    NEED(vk.vkCreateShaderModule(r->dev, &vs, NULL, &r->vert) == VK_SUCCESS &&
         vk.vkCreateShaderModule(r->dev, &fs, NULL, &r->frag) == VK_SUCCESS, "triangle: shader modules");
    VkPipelineLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    NEED(vk.vkCreatePipelineLayout(r->dev, &lci, NULL, &r->tri_layout) == VK_SUCCESS, "triangle: pipeline layout");

    const VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = r->vert, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = r->frag, .pName = "main" },
    };
    const VkVertexInputBindingDescription binding = { .binding = 0, .stride = sizeof(struct vertex), .inputRate = VK_VERTEX_INPUT_RATE_VERTEX };
    const VkVertexInputAttributeDescription attrs[2] = {
        { .location = 0, .binding = 0, .format = VK_FORMAT_R32G32_SFLOAT, .offset = offsetof(struct vertex, x) },
        { .location = 1, .binding = 0, .format = VK_FORMAT_R32G32B32_SFLOAT, .offset = offsetof(struct vertex, r) },
    };
    const VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                      .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &binding,
                                                      .vertexAttributeDescriptionCount = 2, .pVertexAttributeDescriptions = attrs };
    const VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    const VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1,
                                                   .scissorCount = 1 };
    const VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                        .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
                                                        .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f };
    const VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    const VkPipelineColorBlendAttachmentState att = { .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT };
    const VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                     .attachmentCount = 1, .pAttachments = &att };
    const VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    const VkPipelineDynamicStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2,
                                                  .pDynamicStates = dyn };
    const VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
    const VkPipelineRenderingCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1,
                                                .pColorAttachmentFormats = &color_format };
    const VkGraphicsPipelineCreateInfo gpi = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci, .stageCount = 2,
                                               .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                                               .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
                                               .pColorBlendState = &cb, .pDynamicState = &ds, .layout = r->tri_layout };
    const double t0 = now_ms();
    VkResult res = vk.vkCreateGraphicsPipelines(r->dev, VK_NULL_HANDLE, 1, &gpi, NULL, &r->tri_pipeline);
    NEED(res == VK_SUCCESS, "triangle: the vertex and the fragment shader compiled into a pipeline (%d), %.1f ms", res, now_ms() - t0);
    return true;
}

/* The clear colour of frame n: exact in 8 bits, and another one each frame so that an old picture is noticed. */
static void clear_color(int frame, uint8_t rgba[4])
{
    rgba[0] = (uint8_t)(51 + (frame * 17) % 128);
    rgba[1] = (uint8_t)(102 + (frame * 29) % 128);
    rgba[2] = (uint8_t)(153 - (frame * 13) % 128);
    rgba[3] = 255;
}

static bool triangle_record(struct run *r, int frame)
{
    uint8_t c[4];
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    const VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

    clear_color(frame, c);
    NEED(vk.vkResetCommandBuffer(r->cmd, 0) == VK_SUCCESS && vk.vkBeginCommandBuffer(r->cmd, &bi) == VK_SUCCESS, "triangle: command buffer begun");

    VkImageMemoryBarrier to_color = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                      .image = r->image, .subresourceRange = range };
    vk.vkCmdPipelineBarrier(r->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL,
                            1, &to_color);

    const VkRenderingAttachmentInfo color = { .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = r->view,
                                              .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                              .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                              .clearValue.color.float32 = { c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f, c[3] / 255.0f } };
    const VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { IMG_W, IMG_H } }, .layerCount = 1,
                                 .colorAttachmentCount = 1, .pColorAttachments = &color };
    vk.vkCmdBeginRendering(r->cmd, &ri);
    vk.vkCmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r->tri_pipeline);
    const VkViewport viewport = { 0.0f, 0.0f, IMG_W, IMG_H, 0.0f, 1.0f };
    const VkRect2D scissor = { { 0, 0 }, { IMG_W, IMG_H } };
    const VkDeviceSize zero = 0;
    vk.vkCmdSetViewport(r->cmd, 0, 1, &viewport);
    vk.vkCmdSetScissor(r->cmd, 0, 1, &scissor);
    vk.vkCmdBindVertexBuffers(r->cmd, 0, 1, &r->vbuf, &zero);
    vk.vkCmdDraw(r->cmd, 3, 1, 0, 0);
    vk.vkCmdEndRendering(r->cmd);

    VkImageMemoryBarrier to_src = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT, .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = r->image, .subresourceRange = range };
    vk.vkCmdPipelineBarrier(r->cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1,
                            &to_src);
    const VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { IMG_W, IMG_H, 1 } };
    vk.vkCmdCopyImageToBuffer(r->cmd, r->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r->readback, 1, &copy);
    NEED(vk.vkEndCommandBuffer(r->cmd) == VK_SUCCESS, "triangle: command buffer recorded");
    return true;
}

/*
 * Every pixel of the picture against what the rules of rasterization say. A pixel is covered when its centre is
 * inside the triangle. The corners are at whole pixel coordinates and the two slanted edges pass a quarter of a
 * pixel from the nearest centres, so no centre is on an edge and the covered set is exact: 8192 pixels, the
 * triangle's area. Inside, the colour is the corners' colours weighted by the centre's barycentric coordinates.
 *
 * Tolerances: no pixel may be covered that should not be, or the other way round, beyond 8 pixels (0.1 % of the
 * triangle); a covered pixel's channel may be off by 2 of 255; the clear colour must be exact.
 */
#define TRI_COVER_TOLERANCE 8
#define TRI_COLOR_TOLERANCE 2

static bool triangle_verify(struct run *r, int frame, bool report)
{
    const double ax = 64, ay = 64, bx = 192, by = 64, cx = 128, cy = 192;
    const double area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    uint8_t clear[4];
    int covered = 0, expected = 0, wrong_cover = 0, wrong_clear = 0, wrong_color = 0, worst = 0;

    clear_color(frame, clear);
    for (int y = 0; y < IMG_H; y++) {
        for (int x = 0; x < IMG_W; x++) {
            const uint8_t *px = r->readback_map + 4 * (y * IMG_W + x);
            const double qx = x + 0.5, qy = y + 0.5;
            /* barycentric weights of A, B and C at the pixel centre */
            const double wa = ((bx - qx) * (cy - qy) - (cx - qx) * (by - qy)) / area;
            const double wb = ((cx - qx) * (ay - qy) - (ax - qx) * (cy - qy)) / area;
            const double wc = 1.0 - wa - wb;
            const bool inside = wa > 0 && wb > 0 && wc > 0;
            const bool is_clear = !memcmp(px, clear, 4);

            expected += inside;
            if (!inside) {
                if (!is_clear) {
                    /* drawn where nothing should be, or a clear colour that is not the one asked for */
                    if (px[3] == 255 && abs(px[0] + px[1] + px[2] - 255) <= 3 * TRI_COLOR_TOLERANCE)
                        wrong_cover++, covered++;
                    else
                        wrong_clear++;
                }
                continue;
            }
            if (is_clear) {
                wrong_cover++;
                continue;
            }
            covered++;
            const int want[4] = { (int)lround(wa * 255), (int)lround(wb * 255), (int)lround(wc * 255), 255 };
            for (int ch = 0; ch < 4; ch++) {
                const int d = abs(px[ch] - want[ch]);

                if (d > worst)
                    worst = d;
                if (d > TRI_COLOR_TOLERANCE) {
                    wrong_color++;
                    break;
                }
            }
        }
    }

    if (g_ppm) {
        FILE *f = fopen(g_ppm, "wb");

        if (f) {
            fprintf(f, "P6\n%d %d\n255\n", IMG_W, IMG_H);
            for (int i = 0; i < IMG_W * IMG_H; i++)
                fwrite(r->readback_map + 4 * i, 1, 3, f);
            fclose(f);
        }
    }

    const uint8_t *corner = r->readback_map, *centre = r->readback_map + 4 * (107 * IMG_W + 128);
    if (report) {
        CHECK(expected == 8192, "the triangle should cover %d pixels of %d", expected, IMG_W * IMG_H);
        CHECK(abs(covered - expected) <= TRI_COVER_TOLERANCE && wrong_cover <= TRI_COVER_TOLERANCE,
              "triangle: %d pixels covered, %d expected; %d pixels on the wrong side (tolerance %d)", covered, expected, wrong_cover,
              TRI_COVER_TOLERANCE);
        CHECK(!wrong_clear, "triangle: outside it every pixel is the clear colour %u,%u,%u,%u (pixel 0,0 reads %u,%u,%u,%u; %d wrong)",
              clear[0], clear[1], clear[2], clear[3], corner[0], corner[1], corner[2], corner[3], wrong_clear);
        CHECK(!wrong_color, "triangle: inside it every pixel is its corners' colours blended, within %d of 255 (worst %d; %d pixels off; "
              "the centre reads %u,%u,%u,%u)", TRI_COLOR_TOLERANCE, worst, wrong_color, centre[0], centre[1], centre[2], centre[3]);
    }
    return abs(covered - expected) <= TRI_COVER_TOLERANCE && wrong_cover <= TRI_COVER_TOLERANCE && !wrong_clear && !wrong_color;
}

static bool compute_setup(struct run *r)
{
    void *map;

    if (!make_buffer(r, (COMPUTE_COUNT + COMPUTE_GUARD) * 4ull, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, &r->cbuf, &r->cbuf_mem, &map,
                     "compute buffer"))
        return false;
    r->cbuf_map = map;

    VkShaderModuleCreateInfo cs = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(fill_comp_spv),
                                    .pCode = fill_comp_spv };
    NEED(vk.vkCreateShaderModule(r->dev, &cs, NULL, &r->comp) == VK_SUCCESS, "compute: shader module");
    const VkDescriptorSetLayoutBinding b = { .binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
                                             .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT };
    VkDescriptorSetLayoutCreateInfo sli = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b };
    NEED(vk.vkCreateDescriptorSetLayout(r->dev, &sli, NULL, &r->set_layout) == VK_SUCCESS, "compute: descriptor set layout");
    const VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    VkDescriptorPoolCreateInfo dpi = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
                                       .pPoolSizes = &ps };
    NEED(vk.vkCreateDescriptorPool(r->dev, &dpi, NULL, &r->desc_pool) == VK_SUCCESS, "compute: descriptor pool");
    VkDescriptorSetAllocateInfo dai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = r->desc_pool,
                                        .descriptorSetCount = 1, .pSetLayouts = &r->set_layout };
    NEED(vk.vkAllocateDescriptorSets(r->dev, &dai, &r->set) == VK_SUCCESS, "compute: descriptor set");
    const VkDescriptorBufferInfo dbi = { r->cbuf, 0, VK_WHOLE_SIZE };
    const VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = r->set, .dstBinding = 0, .descriptorCount = 1,
                                     .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi };
    vk.vkUpdateDescriptorSets(r->dev, 1, &w, 0, NULL);

    const VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 12 };
    VkPipelineLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                       .pSetLayouts = &r->set_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    NEED(vk.vkCreatePipelineLayout(r->dev, &lci, NULL, &r->comp_layout) == VK_SUCCESS, "compute: pipeline layout");
    const VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                              .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                         .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = r->comp, .pName = "main" },
                                              .layout = r->comp_layout };
    const double t0 = now_ms();
    VkResult res = vk.vkCreateComputePipelines(r->dev, VK_NULL_HANDLE, 1, &cpi, NULL, &r->comp_pipeline);
    NEED(res == VK_SUCCESS, "compute: the shader compiled into a pipeline (%d), %.1f ms", res, now_ms() - t0);
    return true;
}

static bool compute_record(struct run *r, int frame)
{
    const uint32_t params[3] = { 3u + (uint32_t)frame, 7u + 1000u * (uint32_t)frame, COMPUTE_COUNT };
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };

    for (uint32_t i = 0; i < COMPUTE_COUNT + COMPUTE_GUARD; i++)
        r->cbuf_map[i] = SENTINEL;
    NEED(vk.vkResetCommandBuffer(r->cmd, 0) == VK_SUCCESS && vk.vkBeginCommandBuffer(r->cmd, &bi) == VK_SUCCESS, "compute: command buffer begun");
    vk.vkCmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->comp_pipeline);
    vk.vkCmdBindDescriptorSets(r->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->comp_layout, 0, 1, &r->set, 0, NULL);
    vk.vkCmdPushConstants(r->cmd, r->comp_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), params);
    vk.vkCmdDispatch(r->cmd, (COMPUTE_COUNT + 63) / 64, 1, 1);
    NEED(vk.vkEndCommandBuffer(r->cmd) == VK_SUCCESS, "compute: command buffer recorded");
    return true;
}

static bool compute_verify(struct run *r, int frame, bool report)
{
    const uint32_t mul = 3u + (uint32_t)frame, add = 7u + 1000u * (uint32_t)frame;
    uint32_t wrong = 0, first_wrong = 0, guard_wrong = 0;

    for (uint32_t i = 0; i < COMPUTE_COUNT; i++) {
        if (r->cbuf_map[i] != i * mul + add) {
            if (!wrong)
                first_wrong = i;
            wrong++;
        }
    }
    for (uint32_t i = COMPUTE_COUNT; i < COMPUTE_COUNT + COMPUTE_GUARD; i++)
        guard_wrong += r->cbuf_map[i] != SENTINEL;
    if (report) {
        CHECK(!wrong, "compute: all %u values are index * %u + %u (%u wrong%s%u; value 1000 reads %u)", COMPUTE_COUNT, mul, add, wrong,
              wrong ? ", the first at " : ", first wrong: none, ", first_wrong, r->cbuf_map[1000]);
        CHECK(!guard_wrong, "compute: the %u words after them were left alone (%u changed)", COMPUTE_GUARD, guard_wrong);
    }
    return !wrong && !guard_wrong;
}

/*
 * What the port changed in Mesa, seen through Vulkan.
 */
static bool part_plumbing(struct run *r)
{
    VkResult res;
    double t0, took;

    /* 1. Waits. Mesa hands the kernel absolute times on its own clock; ArcXe measures them on another. */
    t0 = now_ms();
    res = vk.vkWaitForFences(r->dev, 1, &r->fence, VK_TRUE, 0);
    took = now_ms() - t0;
    CHECK(res == VK_TIMEOUT && took < 5, "a wait of 0 on a fence nobody signals: VK_TIMEOUT at once (%d after %.2f ms)", res, took);
    t0 = now_ms();
    res = vk.vkWaitForFences(r->dev, 1, &r->fence, VK_TRUE, 60ull * 1000 * 1000);
    took = now_ms() - t0;
    CHECK(res == VK_TIMEOUT && took >= 60 && took < 120, "a wait of 60 ms on it: VK_TIMEOUT after 60 ms (%d after %.2f ms)", res, took);

    VkSemaphoreTypeCreateInfo sti = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE };
    VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &sti };
    VkSemaphore sem = VK_NULL_HANDLE;
    uint64_t value = 1, counter = 99;
    NEED(vk.vkCreateSemaphore(r->dev, &sci, NULL, &sem) == VK_SUCCESS, "a timeline semaphore");
    VkSemaphoreWaitInfo swi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &sem, .pValues = &value };
    t0 = now_ms();
    res = vk.vkWaitSemaphores(r->dev, &swi, 40ull * 1000 * 1000);
    took = now_ms() - t0;
    CHECK(res == VK_TIMEOUT && took >= 40 && took < 100, "a wait of 40 ms for a timeline value nobody signals: VK_TIMEOUT after 40 ms (%d after %.2f ms)",
          res, took);
    VkSemaphoreSignalInfo ssi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = sem, .value = 5 };
    CHECK(vk.vkSignalSemaphore(r->dev, &ssi) == VK_SUCCESS && vk.vkGetSemaphoreCounterValue(r->dev, sem, &counter) == VK_SUCCESS &&
          counter == 5, "the timeline signalled to 5 reads %llu", (unsigned long long)counter);
    value = 5;
    t0 = now_ms();
    res = vk.vkWaitSemaphores(r->dev, &swi, UINT64_MAX);
    CHECK(res == VK_SUCCESS && now_ms() - t0 < 5, "a wait without end for the value it has returns at once (%d)", res);
    vk.vkDestroySemaphore(r->dev, sem, NULL);

    /* 2. The card's clock and the CPU's, read together. ArcXe reports the CPU's time on its one clock; the
     *    layer puts it on the clock that was asked for. */
    VkTimeDomainKHR domains[8];
    uint32_t n = 8;
    bool has_device = false, has_raw = false;
    res = vk.vkGetPhysicalDeviceCalibrateableTimeDomainsKHR(r->phys, &n, domains);
    for (uint32_t i = 0; i < n; i++) {
        has_device |= domains[i] == VK_TIME_DOMAIN_DEVICE_KHR;
        has_raw |= domains[i] == VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR;
    }
    CHECK(res == VK_SUCCESS && has_device && has_raw, "time domains: the device's and CLOCK_MONOTONIC_RAW among %u", n);
    if (has_device && has_raw) {
        const VkCalibratedTimestampInfoKHR infos[2] = {
            { .sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, .timeDomain = VK_TIME_DOMAIN_DEVICE_KHR },
            { .sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, .timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_KHR },
        };
        uint64_t a[2] = { 0 }, b[2] = { 0 }, dev_a = 0, dev_b = 0;

        res = vk.vkGetCalibratedTimestampsKHR(r->dev, 2, infos, a, &dev_a);
        const uint64_t cpu_a = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        usleep(25000);
        VkResult res2 = vk.vkGetCalibratedTimestampsKHR(r->dev, 2, infos, b, &dev_b);
        const double cpu_ms = (double)(b[1] - a[1]) / 1e6;
        const double card_ms = (double)(b[0] - a[0]) * r->timestamp_period / 1e6;

        CHECK(res == VK_SUCCESS && res2 == VK_SUCCESS, "vkGetCalibratedTimestamps twice (%d, %d), deviation %llu and %llu ns", res, res2,
              (unsigned long long)dev_a, (unsigned long long)dev_b);
        CHECK(cpu_a >= a[1] && cpu_a - a[1] < 2000000, "the CPU time it reports is CLOCK_MONOTONIC_RAW: %lld ns before this program read that clock",
              (long long)(cpu_a - a[1]));
        CHECK(cpu_ms >= 25 && cpu_ms < 60, "25 ms later the CPU time is %.3f ms further", cpu_ms);
        CHECK(card_ms > cpu_ms - 0.5 && card_ms < cpu_ms + 0.5, "and the card's clock %.3f ms further (%llu ticks of %.3f ns)", card_ms,
              (unsigned long long)(b[0] - a[0]), r->timestamp_period);
    }

    /* 3. Two small allocations: ANV puts them into one buffer, ArcXe maps a buffer whole. Unmapping one must
     *    leave the other. */
    VkBuffer buf[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkDeviceMemory mem[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    void *map[2] = { NULL, NULL };
    if (!make_buffer(r, 4096, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &buf[0], &mem[0], &map[0], "small allocation A") ||
        !make_buffer(r, 4096, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &buf[1], &mem[1], &map[1], "small allocation B"))
        return false;
    memset(map[0], 0xa1, 4096);
    memset(map[1], 0xb2, 4096);
    vk.vkUnmapMemory(r->dev, mem[0]);
    volatile uint8_t *pb = map[1];
    pb[100] = 0xb3;
    CHECK(pb[0] == 0xb2 && pb[100] == 0xb3 && pb[4095] == 0xb2, "A unmapped: B (%p, %lld bytes from A) still reads and writes", map[1],
          (long long)((char *)map[1] - (char *)map[0]));
    void *again = NULL;
    NEED(vk.vkMapMemory(r->dev, mem[0], 0, VK_WHOLE_SIZE, 0, &again) == VK_SUCCESS && again, "A mapped again at %p", again);
    CHECK(((uint8_t *)again)[0] == 0xa1 && ((uint8_t *)again)[4095] == 0xa1 && pb[100] == 0xb3, "A holds what was written before, B is as it was");
    for (int i = 0; i < 2; i++) {
        vk.vkDestroyBuffer(r->dev, buf[i], NULL);
        vk.vkFreeMemory(r->dev, mem[i], NULL);         /* frees mapped memory: the mapping goes with it */
    }

    /* 4. A host pointer: 64 KiB of this process's memory become a buffer, and the card fills it. */
    const size_t page = r->host_ptr_align ? (size_t)r->host_ptr_align : 4096, size = 65536;
    uint32_t *block = NULL;
    NEED(page <= size && !posix_memalign((void **)&block, size, 3 * size), "host pointer: %zu bytes of this process, aligned to %zu", 3 * size, page);
    for (size_t i = 0; i < 3 * size / 4; i++)
        block[i] = SENTINEL;
    void *host = (char *)block + size;
    VkMemoryHostPointerPropertiesEXT hpp = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
    res = vk.vkGetMemoryHostPointerPropertiesEXT(r->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host, &hpp);
    NEED(res == VK_SUCCESS && hpp.memoryTypeBits, "host pointer: memory types %#x (%d)", hpp.memoryTypeBits, res);
    VkExternalMemoryBufferCreateInfo emb = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                             .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &emb, .size = size,
                               .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkBuffer hbuf = VK_NULL_HANDLE;
    VkDeviceMemory hmem = VK_NULL_HANDLE;
    NEED(vk.vkCreateBuffer(r->dev, &bci, NULL, &hbuf) == VK_SUCCESS, "host pointer: buffer");
    VkImportMemoryHostPointerInfoEXT imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                             .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = host };
    uint32_t type = 0;
    while (!(hpp.memoryTypeBits & (1u << type)))
        type++;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = size, .memoryTypeIndex = type };
    res = vk.vkAllocateMemory(r->dev, &mai, NULL, &hmem);
    NEED(res == VK_SUCCESS, "host pointer: %zu bytes at %p imported as memory type %u (%d)", size, host, type, res);
    NEED(vk.vkBindBufferMemory(r->dev, hbuf, hmem, 0) == VK_SUCCESS, "host pointer: bound");
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    NEED(vk.vkResetCommandBuffer(r->cmd, 0) == VK_SUCCESS && vk.vkBeginCommandBuffer(r->cmd, &bi) == VK_SUCCESS, "host pointer: command buffer");
    vk.vkCmdFillBuffer(r->cmd, hbuf, 0, size, 0xc0ffee11u);
    NEED(vk.vkEndCommandBuffer(r->cmd) == VK_SUCCESS, "host pointer: a fill recorded");
    if (!submit_and_wait(r, "host pointer", &took))
        return false;
    size_t wrong = 0, guard_wrong = 0;
    for (size_t i = 0; i < size / 4; i++) {
        wrong += block[size / 4 + i] != 0xc0ffee11u;
        guard_wrong += block[i] != SENTINEL;
        guard_wrong += block[2 * size / 4 + i] != SENTINEL;
    }
    CHECK(!wrong, "host pointer: the card filled all %zu words of the process's memory (%zu wrong, the first reads %#x), %.2f ms", size / 4, wrong,
          block[size / 4], took);
    CHECK(!guard_wrong, "host pointer: the 64 KiB before and after it were left alone (%zu changed)", guard_wrong);
    vk.vkDestroyBuffer(r->dev, hbuf, NULL);
    vk.vkFreeMemory(r->dev, hmem, NULL);
    free(block);
    return true;
}

/*
 * A job of ANV's that never ends (--hang): a compute shader that waits for a word nobody writes. What is looked
 * at is what the application sees: how long the wait for the job's fence takes and what it returns, what the
 * calls after it return, and that everything can still be given back. What the driver did about the job (the
 * context taken away, the engine reset) is in the kernel log; the caller then runs a whole sequence on a new
 * device in this process.
 */
static const char *vk_result_name(VkResult res)
{
    switch (res) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_NOT_READY: return "VK_NOT_READY";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    default: return "another result";
    }
}

static bool part_hang(struct run *r)
{
    VkShaderModule spin = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &r->cmd };
    VkResult res, wait, status, idle, again;
    double t0, waited;

    VkShaderModuleCreateInfo cs = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(spin_comp_spv),
                                    .pCode = spin_comp_spv };
    NEED(vk.vkCreateShaderModule(r->dev, &cs, NULL, &spin) == VK_SUCCESS, "hang: shader module");
    const VkComputePipelineCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                              .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                         .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = spin, .pName = "main" },
                                              .layout = r->comp_layout };
    NEED(vk.vkCreateComputePipelines(r->dev, VK_NULL_HANDLE, 1, &cpi, NULL, &pipeline) == VK_SUCCESS, "hang: pipeline");

    r->cbuf_map[0] = 0;
    r->cbuf_map[1] = SENTINEL;
    NEED(vk.vkResetCommandBuffer(r->cmd, 0) == VK_SUCCESS && vk.vkBeginCommandBuffer(r->cmd, &bi) == VK_SUCCESS, "hang: command buffer begun");
    vk.vkCmdBindPipeline(r->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    vk.vkCmdBindDescriptorSets(r->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->comp_layout, 0, 1, &r->set, 0, NULL);
    vk.vkCmdDispatch(r->cmd, 1, 1, 1);
    NEED(vk.vkEndCommandBuffer(r->cmd) == VK_SUCCESS, "hang: command buffer recorded");

    t0 = now_ms();
    res = vk.vkQueueSubmit(r->queue, 1, &si, r->fence);
    NEED(res == VK_SUCCESS, "hang: the job that never ends was submitted (%s)", vk_result_name(res));
    wait = vk.vkWaitForFences(r->dev, 1, &r->fence, VK_TRUE, 30ull * 1000 * 1000 * 1000);
    waited = now_ms() - t0;
    CHECK(wait != VK_TIMEOUT, "hang: the wait for its fence ended by itself: %s after %.0f ms (limit of the wait: 30000 ms)",
          vk_result_name(wait), waited);
    status = vk.vkGetFenceStatus(r->dev, r->fence);
    idle = vk.vkQueueWaitIdle(r->queue);
    /* one more job on the queue whose context is gone */
    again = vk.vkResetCommandBuffer(r->cmd, 0);
    if (again == VK_SUCCESS)
        again = vk.vkBeginCommandBuffer(r->cmd, &bi);
    if (again == VK_SUCCESS)
        again = vk.vkEndCommandBuffer(r->cmd);
    if (again == VK_SUCCESS)
        again = vk.vkQueueSubmit(r->queue, 1, &si, VK_NULL_HANDLE);
    printf("  hang: vkWaitForFences %s after %.0f ms; then vkGetFenceStatus %s, vkQueueWaitIdle %s, another submit %s\n",
           vk_result_name(wait), waited, vk_result_name(status), vk_result_name(idle), vk_result_name(again));
    CHECK(wait == VK_ERROR_DEVICE_LOST || status == VK_ERROR_DEVICE_LOST || idle == VK_ERROR_DEVICE_LOST || again == VK_ERROR_DEVICE_LOST,
          "hang: Mesa told the application that the device is lost");
    CHECK(again != VK_SUCCESS, "hang: nothing more is accepted on the lost device (%s)", vk_result_name(again));
    CHECK(r->cbuf_map[1] == SENTINEL, "hang: the shader did not get to its end (word 1 reads %#x)", r->cbuf_map[1]);

    vk.vkDestroyPipeline(r->dev, pipeline, NULL);
    vk.vkDestroyShaderModule(r->dev, spin, NULL);
    return true;
}

static void teardown(struct run *r)
{
    if (r->dev) {
        vk.vkDeviceWaitIdle(r->dev);
        if (r->comp_pipeline) vk.vkDestroyPipeline(r->dev, r->comp_pipeline, NULL);
        if (r->comp_layout) vk.vkDestroyPipelineLayout(r->dev, r->comp_layout, NULL);
        if (r->desc_pool) vk.vkDestroyDescriptorPool(r->dev, r->desc_pool, NULL);
        if (r->set_layout) vk.vkDestroyDescriptorSetLayout(r->dev, r->set_layout, NULL);
        if (r->comp) vk.vkDestroyShaderModule(r->dev, r->comp, NULL);
        if (r->cbuf) vk.vkDestroyBuffer(r->dev, r->cbuf, NULL);
        if (r->cbuf_mem) vk.vkFreeMemory(r->dev, r->cbuf_mem, NULL);
        if (r->tri_pipeline) vk.vkDestroyPipeline(r->dev, r->tri_pipeline, NULL);
        if (r->tri_layout) vk.vkDestroyPipelineLayout(r->dev, r->tri_layout, NULL);
        if (r->vert) vk.vkDestroyShaderModule(r->dev, r->vert, NULL);
        if (r->frag) vk.vkDestroyShaderModule(r->dev, r->frag, NULL);
        if (r->readback) vk.vkDestroyBuffer(r->dev, r->readback, NULL);
        if (r->readback_mem) vk.vkFreeMemory(r->dev, r->readback_mem, NULL);
        if (r->vbuf) vk.vkDestroyBuffer(r->dev, r->vbuf, NULL);
        if (r->vbuf_mem) vk.vkFreeMemory(r->dev, r->vbuf_mem, NULL);
        if (r->view) vk.vkDestroyImageView(r->dev, r->view, NULL);
        if (r->image) vk.vkDestroyImage(r->dev, r->image, NULL);
        if (r->image_mem) vk.vkFreeMemory(r->dev, r->image_mem, NULL);
        if (r->fence) vk.vkDestroyFence(r->dev, r->fence, NULL);
        if (r->pool) vk.vkDestroyCommandPool(r->dev, r->pool, NULL);
        vk.vkDestroyDevice(r->dev, NULL);
    }
    if (r->instance)
        vk.vkDestroyInstance(r->instance, NULL);
}

enum { PART_INFO, PART_DEVICE, PART_TRIANGLE, PART_COMPUTE, PART_PLUMBING, PART_ALL, PART_HANG };

static bool run_once(int part, bool print_info)
{
    struct run r = { 0 };
    bool ok = false;
    double took, tri_ms = 0, comp_ms = 0;

    if (!part_info(&r, print_info))
        goto out;
    if (part == PART_INFO) {
        ok = true;
        goto out;
    }
    if (!part_device(&r))
        goto out;
    if (part == PART_DEVICE) {
        ok = true;
        goto out;
    }

    if (part == PART_HANG) {
        const double t0 = now_ms();

        if (!compute_setup(&r) || !part_hang(&r))
            goto out;
        teardown(&r);
        CHECK(1, "hang: everything of the lost device was given back, the device and the instance destroyed, %.0f ms after the start",
              now_ms() - t0);
        return true;
    }

    const bool tri = part == PART_TRIANGLE || part == PART_ALL, comp = part == PART_COMPUTE || part == PART_ALL;
    if ((part == PART_PLUMBING || part == PART_ALL) && !g_die_mid && !part_plumbing(&r))
        goto out;
    if (tri && !triangle_setup(&r))
        goto out;
    if (comp && !compute_setup(&r))
        goto out;

    if (g_die_mid) {
        /* a draw and a dispatch are handed to the card, and the process is gone before either is waited for */
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &r.cmd };

        if (tri && triangle_record(&r, 0))
            CHECK(vk.vkQueueSubmit(r.queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "die-mid: a draw submitted");
        printf("exiting in the middle: buffers mapped, pipelines live, a job on the card, %d checks, %d failed\n", g_checks, g_failed);
        fflush(stdout);
        _exit(g_failed ? 1 : 0);
    }

    for (int frame = 0; frame < g_frames; frame++) {
        const bool report = frame == 0 || frame == g_frames - 1;

        if (tri) {
            memset(r.readback_map, 0x5a, IMG_W * IMG_H * 4);
            if (!triangle_record(&r, frame) || !submit_and_wait(&r, "triangle", &took))
                goto out;
            tri_ms += took;
            if (!triangle_verify(&r, frame, report) && !report)
                CHECK(0, "triangle: frame %d of %d is wrong", frame, g_frames);
        }
        if (comp) {
            if (!compute_record(&r, frame) || !submit_and_wait(&r, "compute", &took))
                goto out;
            comp_ms += took;
            if (!compute_verify(&r, frame, report) && !report)
                CHECK(0, "compute: run %d of %d is wrong", frame, g_frames);
        }
    }
    if (tri)
        CHECK(1, "triangle: %d frame(s) drawn, read back and checked, %.2f ms each from submit to done", g_frames, tri_ms / g_frames);
    if (comp)
        CHECK(1, "compute: %d run(s) checked, %.2f ms each from submit to done", g_frames, comp_ms / g_frames);
    ok = true;
out:
    teardown(&r);
    return ok;
}

int main(int argc, char **argv)
{
    int part = PART_ALL, loop = 1, hang = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) {
            g_verbose = 1;
        } else if (!strcmp(argv[i], "--driver") && i + 1 < argc) {
            g_driver_path = argv[++i];
        } else if (!strcmp(argv[i], "--only") && i + 1 < argc) {
            const char *p = argv[++i];

            part = !strcmp(p, "info") ? PART_INFO : !strcmp(p, "device") ? PART_DEVICE : !strcmp(p, "triangle") ? PART_TRIANGLE :
                   !strcmp(p, "compute") ? PART_COMPUTE : !strcmp(p, "plumbing") ? PART_PLUMBING : -1;
        } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            g_frames = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--loop") && i + 1 < argc) {
            loop = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--die-mid")) {
            g_die_mid = 1;
        } else if (!strcmp(argv[i], "--hang")) {
            hang = 1;
        } else if (!strcmp(argv[i], "--ppm") && i + 1 < argc) {
            g_ppm = argv[++i];
        } else {
            part = -1;
        }
    }
    if (part < 0 || g_frames < 1 || loop < 1) {
        fprintf(stderr, "usage: arcxe-vk [--driver <file>] [--only info|device|triangle|compute|plumbing] [--frames <n>] [--loop <n>] [--die-mid] [--hang] "
                        "[--ppm <file>] [-v]\n");
        return 2;
    }

    if (!load_driver()) {
        printf("%d checks, %d failed\n", g_checks, g_failed);
        return 1;
    }
    const double t0 = now_ms();
    if (hang) {
        /* the job that never ends first; what follows runs on a new device in the same process */
        if (!run_once(PART_HANG, false))
            printf("stopped in the hang part\n");
        else
            printf("after the hang: the usual sequence on a new device\n");
    }
    for (int i = 0; i < loop; i++) {
        if (!run_once(part, i == 0 && !hang)) {
            printf("stopped in sequence %d of %d\n", i + 1, loop);
            break;
        }
    }
    printf("%d checks, %d failed, %.0f ms\n", g_checks, g_failed, now_ms() - t0);
    return g_failed ? 1 : 0;
}
