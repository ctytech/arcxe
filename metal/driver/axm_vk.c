/* SPDX-License-Identifier: MIT */
/* See axm_vk.h. The driver is loaded the way tools/arcxe-vk.c loads it: its two vk_icd entry points, no loader. */
#include "axm_vk.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_FUNCTIONS(X) \
    X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceImageFormatProperties) X(vkEnumerateDeviceExtensionProperties) \
    X(vkCreateDevice) X(vkGetDeviceQueue) \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandPool) \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkResetDescriptorPool) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCreateBufferView) X(vkDestroyBufferView) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) \
    X(vkCreatePipelineCache) X(vkDestroyPipelineCache) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) \
    X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCmdBindDescriptorSets) \
    X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkDestroyPipeline) \
    X(vkCmdPipelineBarrier) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBindPipeline) \
    X(vkCmdSetViewportWithCount) X(vkCmdSetScissorWithCount) X(vkCmdSetCullMode) X(vkCmdSetFrontFace) \
    X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp) \
    X(vkCmdSetStencilTestEnable) X(vkCmdSetStencilOp) X(vkCmdSetStencilCompareMask) X(vkCmdSetStencilWriteMask) \
    X(vkCmdSetStencilReference) X(vkCmdSetDepthBiasEnable) X(vkCmdSetDepthBias) X(vkCmdSetBlendConstants) \
    X(vkCmdBindVertexBuffers) X(vkCmdBindVertexBuffers2) X(vkCmdBindIndexBuffer) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDrawIndirect) \
    X(vkCmdDrawIndexedIndirect) X(vkCmdPushConstants) X(vkCmdDispatch) X(vkCmdDispatchIndirect) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyBuffer) X(vkCmdFillBuffer) X(vkCmdCopyImage) \
    X(vkCmdBlitImage) X(vkGetDeviceBufferMemoryRequirements) X(vkGetDeviceImageMemoryRequirements) \
    X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) \
    X(vkGetPhysicalDeviceProperties2) X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkCmdResetQueryPool) X(vkCmdBeginQuery) \
    X(vkCmdEndQuery) X(vkCmdCopyQueryPoolResults) X(vkGetBufferDeviceAddress)
/* (of extensions: there if the driver has them) */
#define VK_OPTIONAL(X) X(vkCmdSetSampleLocationsEXT) X(vkCmdSetSampleLocationsEnableEXT) \
    X(vkCmdDrawMeshTasksEXT) X(vkCmdDrawMeshTasksIndirectEXT) \
    X(vkCreateAccelerationStructureKHR) X(vkDestroyAccelerationStructureKHR) X(vkGetAccelerationStructureBuildSizesKHR) \
    X(vkCmdBuildAccelerationStructuresKHR) X(vkGetAccelerationStructureDeviceAddressKHR) X(vkCmdCopyAccelerationStructureKHR) \
    X(vkCmdWriteAccelerationStructuresPropertiesKHR) \
    X(vkGetImageSubresourceLayout) X(vkGetDeviceMemoryOpaqueCaptureAddress)

static struct {
    void *lib;
    PFN_vkGetInstanceProcAddr get;
#define X(name) PFN_##name name;
    VK_FUNCTIONS(X)
    VK_OPTIONAL(X)
#undef X
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    VkPipelineCache pipe_cache;
    uint32_t family;
    VkPhysicalDeviceMemoryProperties mem;
    struct axm_vk_info info;
    pthread_mutex_t queue_lock;         /* a Vulkan queue takes one submit at a time */
    bool up;
    char why_not[256];                  /* why the last attempt to come up failed */
    atomic_bool lost;
    atomic_ullong allocated;
} vk = { .queue_lock = PTHREAD_MUTEX_INITIALIZER };

static pthread_mutex_t g_up_lock = PTHREAD_MUTEX_INITIALIZER;

const char *axm_vk_result(VkResult r)
{
    switch (r) {
    case VK_SUCCESS:                        return "VK_SUCCESS";
    case VK_TIMEOUT:                        return "VK_TIMEOUT";
    case VK_NOT_READY:                      return "VK_NOT_READY";
    case VK_ERROR_OUT_OF_HOST_MEMORY:       return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:     return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED:    return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST:              return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_INCOMPATIBLE_DRIVER:      return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_FEATURE_NOT_PRESENT:      return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_FORMAT_NOT_SUPPORTED:     return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_INVALID_SHADER_NV:        return "VK_ERROR_INVALID_SHADER";
    case VK_ERROR_OUT_OF_POOL_MEMORY:       return "VK_ERROR_OUT_OF_POOL_MEMORY";
    case VK_ERROR_FRAGMENTED_POOL:          return "VK_ERROR_FRAGMENTED_POOL";
    case VK_ERROR_INVALID_EXTERNAL_HANDLE:  return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
    default:                                return "a Vulkan error";
    }
}

static VkResult note(VkResult r)
{
    if (r == VK_ERROR_DEVICE_LOST)
        atomic_store(&vk.lost, true);
    return r;
}

static int fail(char *err, size_t errlen, const char *what, VkResult r)
{
    if (r != VK_SUCCESS)
        snprintf(err, errlen, "%s: %s (%d)", what, axm_vk_result(r), r);
    else
        snprintf(err, errlen, "%s", what);
    return -1;
}

static bool has_extension(const VkExtensionProperties *list, uint32_t n, const char *name)
{
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(list[i].extensionName, name))
            return true;
    return false;
}

/*
 * ARCXE_METAL_VK_ERRORS=1: what Mesa's driver says when a call fails (file, line and its own words; a release
 * build of Mesa says nothing by itself) goes to the driver's log. For finding out why a device could not be made
 * in a process that is not ours: a result code alone does not say which of some twenty steps it was.
 */
static VkBool32 VKAPI_CALL vk_said(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT types,
                                   const VkDebugUtilsMessengerCallbackDataEXT *data, void *user)
{
    if (data && data->pMessage)
        axm_error("Mesa: %s%s%s", data->pMessageIdName ? data->pMessageIdName : "", data->pMessageIdName ? ": " : "", data->pMessage);
    return VK_FALSE;
}

static int up_locked(const char *driver_path, char *err, size_t errlen)
{
    const VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "ArcXeMTLDriver",
                                    .apiVersion = VK_API_VERSION_1_4 };
    const char *says = getenv("ARCXE_METAL_VK_ERRORS");
    const bool said = says && says[0] == '1' && !says[1];
    static const char *const instance_extensions[] = { VK_EXT_DEBUG_UTILS_EXTENSION_NAME };
    const VkDebugUtilsMessengerCreateInfoEXT messenger = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT,
        .pfnUserCallback = vk_said };
    const VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                       .pNext = said ? &messenger : NULL, .enabledExtensionCount = said ? 1 : 0,
                                       .ppEnabledExtensionNames = said ? instance_extensions : NULL };
    /* Everything the card has is switched on, as a Metal device has no switches. Two are not: bounds checks on
     * every buffer access (Metal does not promise them, and they cost), and protected memory (not offered). */
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT };
    VkPhysicalDeviceVulkan14Features f14 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES };
    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f14 };
    VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f13 };
    VkPhysicalDeviceVulkan11Features f11 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &f12 };
    VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11 };
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
                                    .pQueuePriorities = &priority };
    const char *extensions[16];
    bool has_locations = false, has_eds3 = false, has_interlock = false, has_mesh = false, has_rays = false;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR accel = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR };
    VkPhysicalDeviceRayQueryFeaturesKHR ray_query = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR };
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT };
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT interlock = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT };
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f2, .queueCreateInfoCount = 1,
                               .pQueueCreateInfos = &qci, .ppEnabledExtensionNames = extensions };
    VkResult (*negotiate)(uint32_t *);
    PFN_vkCreateInstance create_instance;
    VkQueueFamilyProperties families[8];
    VkExtensionProperties *ext = NULL;
    VkPhysicalDeviceProperties props;
    VkPhysicalDevice devices[4];
    uint32_t version = 5, n = 4, next = 0, i;
    const char *missing = NULL;
    VkResult r;

    vk.lib = dlopen(driver_path, RTLD_NOW | RTLD_LOCAL);
    if (!vk.lib) {
        snprintf(err, errlen, "cannot load %s: %s", driver_path, dlerror());
        return -1;
    }
    negotiate = (VkResult (*)(uint32_t *))dlsym(vk.lib, "vk_icdNegotiateLoaderICDInterfaceVersion");
    vk.get = (PFN_vkGetInstanceProcAddr)dlsym(vk.lib, "vk_icdGetInstanceProcAddr");
    if (!negotiate || !vk.get)
        return fail(err, errlen, "the Vulkan driver lacks its two vk_icd entry points", VK_SUCCESS);
    if ((r = negotiate(&version)) != VK_SUCCESS)
        return fail(err, errlen, "the Vulkan driver refused loader interface version 5", r);
    create_instance = (PFN_vkCreateInstance)vk.get(NULL, "vkCreateInstance");
    if (!create_instance)
        return fail(err, errlen, "the Vulkan driver has no vkCreateInstance", VK_SUCCESS);
    if ((r = create_instance(&ici, NULL, &vk.instance)) != VK_SUCCESS)
        return fail(err, errlen, "vkCreateInstance", r);
#define X(name) vk.name = (PFN_##name)vk.get(vk.instance, #name); if (!vk.name && !missing) missing = #name;
    VK_FUNCTIONS(X)
#undef X
    if (missing) {
        snprintf(err, errlen, "the Vulkan driver has no %s", missing);
        return -1;
    }
    if (said) {
        PFN_vkCreateDebugUtilsMessengerEXT listen = (PFN_vkCreateDebugUtilsMessengerEXT)vk.get(vk.instance, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerEXT kept;      /* for the life of the process, as the instance is */

        if (listen)
            listen(vk.instance, &messenger, NULL, &kept);
    }
    /* No card here means the kext is not serving processes, or this user may not open it (client-any-user). */
    r = vk.vkEnumeratePhysicalDevices(vk.instance, &n, devices);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n)
        return fail(err, errlen, "the Vulkan driver found no card (is ArcXe serving processes, and may this user open it?)",
                    r == VK_INCOMPLETE ? VK_SUCCESS : r);
    vk.phys = devices[0];
    vk.vkGetPhysicalDeviceProperties(vk.phys, &props);
    if (props.apiVersion < VK_API_VERSION_1_4)
        return fail(err, errlen, "the Vulkan driver is older than Vulkan 1.4, which this driver is written against", VK_SUCCESS);
    vk.vkGetPhysicalDeviceMemoryProperties(vk.phys, &vk.mem);
    n = 8;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(vk.phys, &n, families);
    vk.family = UINT32_MAX;
    for (i = 0; i < n; i++)
        if ((families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            vk.family = i;
            break;
        }
    if (vk.family == UINT32_MAX)
        return fail(err, errlen, "the card has no queue that draws and computes", VK_SUCCESS);
    qci.queueFamilyIndex = vk.family;

    /* what the device has beyond Vulkan 1.4 that this driver uses */
    n = 0;
    if (vk.vkEnumerateDeviceExtensionProperties(vk.phys, NULL, &n, NULL) == VK_SUCCESS && n && (ext = calloc(n, sizeof(*ext)))) {
        if (vk.vkEnumerateDeviceExtensionProperties(vk.phys, NULL, &n, ext) != VK_SUCCESS)
            n = 0;
        /* a buffer on a program's own pages (newBufferWithBytesNoCopy) */
        if (has_extension(ext, n, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) {
            extensions[next++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
            vk.info.host_pointers = true;
            vk.info.host_pointer_align = 4096;
        }
        /* a fragment shader that writes the stencil reference (shaders/stencil_pick.frag) */
        if (has_extension(ext, n, VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME)) {
            extensions[next++] = VK_EXT_SHADER_STENCIL_EXPORT_EXTENSION_NAME;
            vk.info.stencil_export = true;
        }
        has_interlock = has_extension(ext, n, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME);
        has_locations = has_extension(ext, n, VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);
        has_eds3 = has_extension(ext, n, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
        has_mesh = has_extension(ext, n, VK_EXT_MESH_SHADER_EXTENSION_NAME);
        has_rays = has_extension(ext, n, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) && has_extension(ext, n, VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
                   has_extension(ext, n, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
        free(ext);
    }
    if (has_rays) {
        accel.pNext = &ray_query;
        ray_query.pNext = f2.pNext;
        f2.pNext = &accel;
    }
    if (has_mesh) {
        mesh.pNext = f2.pNext;
        f2.pNext = &mesh;
    }
    if (has_eds3)
        f14.pNext = &eds3;
    if (has_interlock) {
        interlock.pNext = f2.pNext;
        f2.pNext = &interlock;
    }
    vk.vkGetPhysicalDeviceFeatures2(vk.phys, &f2);
    f2.features.robustBufferAccess = VK_FALSE;
    /* Metal's ray tracing (AXMAccel.m): acceleration structures built on the card and rays sent from any function
     * (ray queries); of the first extension nothing but the structures themselves. */
    if (has_rays) {
        const VkBool32 both = accel.accelerationStructure && ray_query.rayQuery && f12.bufferDeviceAddress;

        accel.accelerationStructure = ray_query.rayQuery = both;
        accel.accelerationStructureCaptureReplay = accel.accelerationStructureIndirectBuild = accel.accelerationStructureHostCommands = VK_FALSE;
        if (both) {
            extensions[next++] = VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME;
            extensions[next++] = VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME;
            extensions[next++] = VK_KHR_RAY_QUERY_EXTENSION_NAME;
            vk.info.rays = true;
        }
    }
    /* Metal's mesh and object functions (axm_mesh.h): both stages or neither, and nothing else of the extension
     * (its other switches each want another feature switched on with them). */
    if (has_mesh) {
        const VkBool32 both = mesh.meshShader && mesh.taskShader;

        mesh.meshShader = mesh.taskShader = both;
        mesh.multiviewMeshShader = mesh.primitiveFragmentShadingRateMeshShader = mesh.meshShaderQueries = VK_FALSE;
        if (both) {
            extensions[next++] = VK_EXT_MESH_SHADER_EXTENSION_NAME;
            vk.info.mesh = true;
        }
    }
    /* Metal's raster order groups: fragments that cover the same pixel go through the part of a fragment function
     * that reads and writes a texture or a buffer one after the other, in the order of their primitives. Vulkan's
     * word for it is the pixel interlock, which the translator puts around such a function (translator/, finalize). */
    if (has_interlock && interlock.fragmentShaderPixelInterlock) {
        interlock.fragmentShaderSampleInterlock = VK_FALSE;
        interlock.fragmentShaderShadingRateInterlock = VK_FALSE;
        extensions[next++] = VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME;
        vk.info.raster_order = true;
    } else if (has_interlock) {
        f2.pNext = interlock.pNext;
    }
    /* Where the samples of a pixel lie (Metal's programmable sample positions): only with the switch for it as
     * dynamic state, so that one pipeline serves passes with and without. Nothing else of that extension is asked for. */
    {
        const VkBool32 can = has_locations && has_eds3 && eds3.extendedDynamicState3SampleLocationsEnable;

        memset(&eds3, 0, sizeof(eds3));
        eds3.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT;
        eds3.extendedDynamicState3SampleLocationsEnable = can;
        if (can) {
            VkPhysicalDeviceSampleLocationsPropertiesEXT sl = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT };
            VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sl };

            vk.vkGetPhysicalDeviceProperties2(vk.phys, &p2);
            extensions[next++] = VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME;
            extensions[next++] = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
            vk.info.sample_locations = true;
            vk.info.sample_location_bits = sl.sampleLocationSubPixelBits;
            vk.info.sample_location_counts = sl.sampleLocationSampleCounts;
        } else {
            f14.pNext = NULL;
        }
    }
    f11.protectedMemory = VK_FALSE;
    if (!f13.dynamicRendering || !f2.features.shaderStorageImageReadWithoutFormat || !f2.features.shaderStorageImageWriteWithoutFormat)
        return fail(err, errlen, "the Vulkan driver lacks dynamic rendering or storage images without a format", VK_SUCCESS);

    dci.enabledExtensionCount = next;

    /* (ANV sets the card's state up with batches of its own in here, and waits for each) */
    if ((r = vk.vkCreateDevice(vk.phys, &dci, NULL, &vk.dev)) != VK_SUCCESS)
        return fail(err, errlen, "vkCreateDevice", r);
    vk.vkGetDeviceQueue(vk.dev, vk.family, 0, &vk.queue);
    if (!vk.queue)
        return fail(err, errlen, "the device gave no queue", VK_SUCCESS);
    {
        const VkPipelineCacheCreateInfo pcci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
        if (vk.vkCreatePipelineCache(vk.dev, &pcci, NULL, &vk.pipe_cache) != VK_SUCCESS)
            vk.pipe_cache = VK_NULL_HANDLE;
    }
#define X(name) vk.name = (PFN_##name)vk.get(vk.instance, #name);
    VK_OPTIONAL(X)
#undef X
    if (!vk.vkCmdSetSampleLocationsEXT || !vk.vkCmdSetSampleLocationsEnableEXT)
        vk.info.sample_locations = false;
    if (!vk.vkCmdDrawMeshTasksEXT || !vk.vkCmdDrawMeshTasksIndirectEXT)
        vk.info.mesh = false;
    if (!vk.vkCreateAccelerationStructureKHR || !vk.vkDestroyAccelerationStructureKHR || !vk.vkGetAccelerationStructureBuildSizesKHR ||
        !vk.vkCmdBuildAccelerationStructuresKHR || !vk.vkGetAccelerationStructureDeviceAddressKHR || !vk.vkCmdCopyAccelerationStructureKHR ||
        !vk.vkCmdWriteAccelerationStructuresPropertiesKHR)
        vk.info.rays = false;
    if (vk.info.mesh) {
        VkPhysicalDeviceMeshShaderPropertiesEXT mp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_PROPERTIES_EXT };
        VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &mp };

        vk.vkGetPhysicalDeviceProperties2(vk.phys, &p2);
        vk.info.mesh_vertices = mp.maxMeshOutputVertices;
        vk.info.mesh_primitives = mp.maxMeshOutputPrimitives;
        vk.info.mesh_output_bytes = mp.maxMeshOutputMemorySize;
        vk.info.mesh_shared_bytes = mp.maxMeshSharedMemorySize;
        vk.info.mesh_payload_bytes = mp.maxTaskPayloadSize;
        vk.info.mesh_threads = mp.maxMeshWorkGroupInvocations;
        vk.info.task_threads = mp.maxTaskWorkGroupInvocations;
    }

    /* how many textures and samplers one set may hold that is written while it is bound (the heap of all textures);
     * and whether a kernel can be made to run 32 threads in step */
    {
        VkPhysicalDeviceVulkan13Properties p13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES };
        VkPhysicalDeviceVulkan12Properties p12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES, .pNext = &p13 };
        VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12 };

        vk.vkGetPhysicalDeviceProperties2(vk.phys, &p2);
        vk.info.simd_groups = f13.subgroupSizeControl && (p13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) &&
                              p13.minSubgroupSize <= AXM_SIMD_GROUP_THREADS && p13.maxSubgroupSize >= AXM_SIMD_GROUP_THREADS;
        vk.info.heap_textures = p12.maxDescriptorSetUpdateAfterBindSampledImages < p12.maxDescriptorSetUpdateAfterBindStorageImages ?
                                p12.maxDescriptorSetUpdateAfterBindSampledImages : p12.maxDescriptorSetUpdateAfterBindStorageImages;
        if (p12.maxPerStageDescriptorUpdateAfterBindSampledImages < vk.info.heap_textures)
            vk.info.heap_textures = p12.maxPerStageDescriptorUpdateAfterBindSampledImages;
        if (p12.maxPerStageDescriptorUpdateAfterBindStorageImages < vk.info.heap_textures)
            vk.info.heap_textures = p12.maxPerStageDescriptorUpdateAfterBindStorageImages;
        /* (both arrays and the samplers are one set, and a stage has all of it) */
        if (p12.maxPerStageUpdateAfterBindResources / 2 < vk.info.heap_textures)
            vk.info.heap_textures = p12.maxPerStageUpdateAfterBindResources / 2;
        if (p12.maxUpdateAfterBindDescriptorsInAllPools / 2 < vk.info.heap_textures)
            vk.info.heap_textures = p12.maxUpdateAfterBindDescriptorsInAllPools / 2;
        vk.info.heap_samplers = p12.maxDescriptorSetUpdateAfterBindSamplers < p12.maxPerStageDescriptorUpdateAfterBindSamplers ?
                                p12.maxDescriptorSetUpdateAfterBindSamplers : p12.maxPerStageDescriptorUpdateAfterBindSamplers;
    }

    snprintf(vk.info.name, sizeof(vk.info.name), "%s", props.deviceName);
    vk.info.vendor_id = props.vendorID;
    vk.info.device_id = props.deviceID;
    vk.info.api_version = props.apiVersion;
    vk.info.driver_version = props.driverVersion;
    vk.info.limits = props.limits;
    vk.info.features = f2.features;
    vk.info.f11 = f11;
    vk.info.f12 = f12;
    vk.info.f13 = f13;
    vk.info.f14 = f14;
    vk.info.f11.pNext = vk.info.f12.pNext = vk.info.f13.pNext = vk.info.f14.pNext = NULL;
    for (i = 0; i < vk.mem.memoryHeapCount; i++) {
        if (vk.mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
            vk.info.device_bytes += vk.mem.memoryHeaps[i].size;
        else
            vk.info.host_bytes += vk.mem.memoryHeaps[i].size;
    }
    /* the largest heap a mappable memory type lies in: what one buffer the CPU can see may be at most */
    for (i = 0; i < vk.mem.memoryTypeCount; i++) {
        const VkMemoryType *t = &vk.mem.memoryTypes[i];

        if ((t->propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            vk.mem.memoryHeaps[t->heapIndex].size > vk.info.max_buffer_bytes)
            vk.info.max_buffer_bytes = vk.mem.memoryHeaps[t->heapIndex].size;
    }
    return 0;
}

int axm_vk_up(const char *driver_path, char *err, size_t errlen)
{
    int ret = 0;

    pthread_mutex_lock(&g_up_lock);
    if (!vk.up) {
        if (vk.lib) {
            /* It failed before in this process. The driver is not unloaded and not tried again: its state is unknown. */
            snprintf(err, errlen, "%s", vk.why_not);
            ret = -1;
        } else {
            ret = up_locked(driver_path, err, errlen);
            if (ret)
                snprintf(vk.why_not, sizeof(vk.why_not), "%s", err);
            else
                vk.up = true;
            if (!vk.lib)
                vk.lib = (void *)1;     /* so that a load that failed is not repeated either */
        }
    }
    pthread_mutex_unlock(&g_up_lock);
    return ret;
}

bool axm_vk_is_up(void) { return vk.up; }
bool axm_vk_lost(void) { return atomic_load(&vk.lost); }
const struct axm_vk_info *axm_vk_info(void) { return &vk.info; }
uint64_t axm_vk_allocated(void) { return atomic_load(&vk.allocated); }

void axm_vk_format(VkFormat format, VkFormatProperties *p)
{
    memset(p, 0, sizeof(*p));
    if (vk.up && format != VK_FORMAT_UNDEFINED)
        vk.vkGetPhysicalDeviceFormatProperties(vk.phys, format, p);
}

bool axm_vk_image_ok(VkFormat format, VkImageType type, VkImageUsageFlags usage, VkImageCreateFlags flags, uint32_t samples,
                     VkImageFormatProperties *p)
{
    VkImageFormatProperties local;

    if (!p)
        p = &local;
    memset(p, 0, sizeof(*p));
    if (!vk.up || format == VK_FORMAT_UNDEFINED ||
        vk.vkGetPhysicalDeviceImageFormatProperties(vk.phys, format, type, VK_IMAGE_TILING_OPTIMAL, usage, flags, p) != VK_SUCCESS)
        return false;
    return !samples || (p->sampleCounts & samples);
}

static uint32_t memory_type(uint32_t allowed, VkMemoryPropertyFlags want)
{
    uint32_t i;

    for (i = 0; i < vk.mem.memoryTypeCount; i++)
        if ((allowed & (1u << i)) && (vk.mem.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

static VkResult allocate(const VkMemoryRequirements *req, VkMemoryPropertyFlags want, const void *next, VkDeviceMemory *mem)
{
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = next, .allocationSize = req->size };
    VkResult r;

    mai.memoryTypeIndex = memory_type(req->memoryTypeBits, want);
    if (mai.memoryTypeIndex == UINT32_MAX)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    r = note(vk.vkAllocateMemory(vk.dev, &mai, NULL, mem));
    if (r == VK_SUCCESS)
        atomic_fetch_add(&vk.allocated, req->size);
    return r;
}

static void release(VkDeviceMemory mem, uint64_t size)
{
    if (!mem)
        return;
    vk.vkFreeMemory(vk.dev, mem, NULL);
    atomic_fetch_sub(&vk.allocated, size);
}

/* --- buffers ------------------------------------------------------------------------------------------------- */

/* (the two texel buffer usages: any Metal buffer may be given a texture buffer on its memory, axm_texel_view_create) */
#define BUFFER_USAGE_PLAIN (VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | \
                            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | \
                            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | \
                            VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT)
/* Every buffer has an address a shader can be handed (Metal's gpuAddress; an argument buffer names its buffers by
 * it), if the card's driver gives addresses out. Vulkan wants to be told with the buffer and with its memory. */
/* (and any buffer may hold the vertices, indices or boxes an acceleration structure is built of) */
#define BUFFER_USAGE (BUFFER_USAGE_PLAIN | (vk.info.f12.bufferDeviceAddress ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0) | \
                      (vk.info.rays ? VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR : 0))

static const VkMemoryAllocateFlagsInfo g_addressable = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                                         .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT };
/* what a buffer's memory is allocated with, in front of `next` */
static const void *addressable(VkMemoryAllocateFlagsInfo *flags, const void *next)
{
    if (!vk.info.f12.bufferDeviceAddress)
        return next;
    *flags = g_addressable;
    flags->pNext = next;
    return flags;
}

/* Small recycle pool for frequently allocated/freed exact-size shared buffers (4 KiB..1 MiB). */
#define AXM_BUF_POOL_MAX   32
#define AXM_BUF_POOL_BYTES (8ull << 20)
static struct {
    pthread_mutex_t lock;
    struct axm_buffer items[AXM_BUF_POOL_MAX];
    uint32_t n;
    uint64_t bytes;
} buf_pool = { .lock = PTHREAD_MUTEX_INITIALIZER };

static bool buf_pool_take(uint64_t size, struct axm_buffer *out)
{
    bool got = false;

    if (size < 4096 || size > (1ull << 20) || axm_vk_lost())
        return false;
    pthread_mutex_lock(&buf_pool.lock);
    for (uint32_t i = buf_pool.n; i > 0; i--) {
        if (buf_pool.items[i - 1].size == size) {
            *out = buf_pool.items[i - 1];
            buf_pool.items[i - 1] = buf_pool.items[--buf_pool.n];
            buf_pool.bytes -= out->alloc;
            atomic_fetch_add(&vk.allocated, out->alloc);
            got = true;
            break;
        }
    }
    pthread_mutex_unlock(&buf_pool.lock);
    return got;
}

static bool buf_pool_put(struct axm_buffer *b)
{
    bool kept = false;

    if (b->heap || b->host || b->priv || !b->buf || !b->mem || !b->map ||
        b->size < 4096 || b->size > (1ull << 20) || axm_vk_lost())
        return false;
    pthread_mutex_lock(&buf_pool.lock);
    if (buf_pool.n < AXM_BUF_POOL_MAX && buf_pool.bytes + b->alloc <= AXM_BUF_POOL_BYTES) {
        buf_pool.items[buf_pool.n++] = *b;
        buf_pool.bytes += b->alloc;
        atomic_fetch_sub(&vk.allocated, b->alloc);
        memset(b, 0, sizeof(*b));
        kept = true;
    }
    pthread_mutex_unlock(&buf_pool.lock);
    return kept;
}

static void setup_enqueue_buf(struct axm_buffer *b);
static void setup_cancel_or_wait_buf(struct axm_buffer *b);
static void setup_cancel_or_wait_img(struct axm_image *i);
static void setup_flush_and_wait_all(void);

int axm_buffer_create(struct axm_buffer *b, uint64_t size)
{
    const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = BUFFER_USAGE,
                                     .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkMemoryAllocateFlagsInfo flags;
    VkMemoryRequirements req;

    memset(b, 0, sizeof(*b));
    if (!vk.up || !size)
        return -1;
    if (buf_pool_take(size, b))
        return 0;
    if (note(vk.vkCreateBuffer(vk.dev, &bci, NULL, &b->buf)) != VK_SUCCESS)
        return -1;
    vk.vkGetBufferMemoryRequirements(vk.dev, b->buf, &req);
    if (allocate(&req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, addressable(&flags, NULL),
                 &b->mem) != VK_SUCCESS) {
        axm_buffer_destroy(b);
        return -1;
    }
    b->alloc = req.size;
    b->size = size;
    if (note(vk.vkBindBufferMemory(vk.dev, b->buf, b->mem, 0)) != VK_SUCCESS ||
        note(vk.vkMapMemory(vk.dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map)) != VK_SUCCESS || !b->map) {
        axm_buffer_destroy(b);
        return -1;
    }
    return 0;
}

int axm_buffer_create_private(struct axm_buffer *b, uint64_t size)
{
    const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = BUFFER_USAGE,
                                     .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    VkMemoryAllocateFlagsInfo flags;
    VkMemoryRequirements req;

    memset(b, 0, sizeof(*b));
    if (!vk.up || !size)
        return -1;
    if (note(vk.vkCreateBuffer(vk.dev, &bci, NULL, &b->buf)) != VK_SUCCESS)
        return -1;
    vk.vkGetBufferMemoryRequirements(vk.dev, b->buf, &req);
    if (allocate(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, addressable(&flags, NULL), &b->mem) != VK_SUCCESS) {
        vk.vkDestroyBuffer(vk.dev, b->buf, NULL);
        return axm_buffer_create(b, size);
    }
    b->alloc = req.size;
    b->size = size;
    b->priv = true;
    if (note(vk.vkBindBufferMemory(vk.dev, b->buf, b->mem, 0)) != VK_SUCCESS) {
        axm_buffer_destroy(b);
        return -1;
    }
    setup_enqueue_buf(b);
    return 0;
}

/* The program's own pages as the buffer's memory: the card reads and writes them where they are. */
int axm_buffer_wrap(struct axm_buffer *b, void *pointer, uint64_t size)
{
    const VkExternalMemoryBufferCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                                   .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ext, .size = size,
                                     .usage = BUFFER_USAGE, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    const VkImportMemoryHostPointerInfoEXT import = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                                      .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                      .pHostPointer = pointer };
    VkMemoryAllocateFlagsInfo flags;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = size };
    VkMemoryRequirements req;
    uint32_t i;

    mai.pNext = addressable(&flags, &import);
    memset(b, 0, sizeof(*b));
    if (!vk.up || !vk.info.host_pointers || !size || !pointer || ((uintptr_t)pointer | size) & (vk.info.host_pointer_align - 1))
        return -1;
    {
        const VkResult r = note(vk.vkCreateBuffer(vk.dev, &bci, NULL, &b->buf));
        if (r != VK_SUCCESS) {
            axm_error("no-copy buffer: vkCreateBuffer: %s", axm_vk_result(r));
            return -1;
        }
    }
    vk.vkGetBufferMemoryRequirements(vk.dev, b->buf, &req);
    /* (the driver takes a host pointer for any of its memory types that the CPU can see) */
    mai.memoryTypeIndex = UINT32_MAX;
    for (i = 0; i < vk.mem.memoryTypeCount; i++)
        if ((req.memoryTypeBits & (1u << i)) && (vk.mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
            !(vk.mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            mai.memoryTypeIndex = i;
            break;
        }
    if (mai.memoryTypeIndex == UINT32_MAX || req.size > size) {
        axm_error("no-copy buffer: no host memory type, or %llu bytes required for %llu", (unsigned long long)req.size,
                  (unsigned long long)size);
        axm_buffer_destroy(b);
        return -1;
    }
    {
        const VkResult r = note(vk.vkAllocateMemory(vk.dev, &mai, NULL, &b->mem));
        if (r != VK_SUCCESS) {
            axm_error("no-copy buffer: vkAllocateMemory of %llu bytes: %s", (unsigned long long)size, axm_vk_result(r));
            axm_buffer_destroy(b);
            return -1;
        }
    }
    b->host = true;
    b->size = size;
    b->map = pointer;
    {
        const VkResult r = note(vk.vkBindBufferMemory(vk.dev, b->buf, b->mem, 0));
        if (r != VK_SUCCESS) {
            axm_error("no-copy buffer: vkBindBufferMemory: %s", axm_vk_result(r));
            axm_buffer_destroy(b);
            return -1;
        }
    }
    return 0;
}

uint64_t axm_buffer_address(const struct axm_buffer *b)
{
    const VkBufferDeviceAddressInfo info = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b->buf };

    return vk.up && b->buf && vk.info.f12.bufferDeviceAddress ? vk.vkGetBufferDeviceAddress(vk.dev, &info) : 0;
}

void axm_buffer_destroy(struct axm_buffer *b)
{
    if (b->setup)
        setup_cancel_or_wait_buf(b);
    if (buf_pool_put(b))
        return;
    if (b->buf)
        vk.vkDestroyBuffer(vk.dev, b->buf, NULL);
    if (b->heap) {
        /* (the memory is the heap's) */
    } else if (b->host) {
        if (b->mem)
            vk.vkFreeMemory(vk.dev, b->mem, NULL);
    } else {
        release(b->mem, b->alloc);      /* (freeing the memory unmaps it) */
    }
    memset(b, 0, sizeof(*b));
}

/* --- a heap's memory ------------------------------------------------------------------------------------------ */

static const VkBufferCreateInfo *buffer_info(VkBufferCreateInfo *bci, uint64_t size)
{
    memset(bci, 0, sizeof(*bci));
    bci->sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci->size = size;
    bci->usage = BUFFER_USAGE;
    bci->sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    return bci;
}

static void buffer_requirements(uint64_t size, VkMemoryRequirements *req)
{
    VkBufferCreateInfo bci;
    const VkDeviceBufferMemoryRequirements info = { .sType = VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS,
                                                    .pCreateInfo = buffer_info(&bci, size) };
    VkMemoryRequirements2 r2 = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2 };

    vk.vkGetDeviceBufferMemoryRequirements(vk.dev, &info, &r2);
    *req = r2.memoryRequirements;
}

int axm_buffer_needs(uint64_t size, uint64_t *bytes, uint64_t *align)
{
    VkMemoryRequirements req;

    if (!vk.up || !size)
        return -1;
    buffer_requirements(size, &req);
    *bytes = req.size;
    *align = req.alignment ? req.alignment : 1;
    return 0;
}

/* One allocation for a heap. Its memory type is one a buffer may lie in; an image that may not is refused when
 * it is placed (axm_image_create_in). */
int axm_memory_create(struct axm_memory *m, uint64_t size, bool cpu_visible)
{
    VkMemoryAllocateFlagsInfo flags;
    VkMemoryRequirements req;

    memset(m, 0, sizeof(*m));
    if (!vk.up || !size)
        return -1;
    buffer_requirements(size, &req);
    req.size = size;
    const VkMemoryPropertyFlags want = cpu_visible ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT :
                                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    m->type = memory_type(req.memoryTypeBits, want);
    /* (its buffers have addresses like every buffer, so its memory is allocated for that) */
    if (m->type == UINT32_MAX || allocate(&req, want, addressable(&flags, NULL), &m->mem) != VK_SUCCESS)
        return -1;
    m->size = size;
    if (cpu_visible && (note(vk.vkMapMemory(vk.dev, m->mem, 0, VK_WHOLE_SIZE, 0, &m->map)) != VK_SUCCESS || !m->map)) {
        axm_memory_destroy(m);
        return -1;
    }
    return 0;
}

void axm_memory_destroy(struct axm_memory *m)
{
    /* (images made in a heap's memory may still be pending or in flight: flush and wait) */
    setup_flush_and_wait_all();
    release(m->mem, m->size);
    memset(m, 0, sizeof(*m));
}

int axm_buffer_create_in(struct axm_buffer *b, uint64_t size, const struct axm_memory *m, uint64_t offset)
{
    VkBufferCreateInfo bci;
    VkMemoryRequirements req;

    memset(b, 0, sizeof(*b));
    if (!vk.up || !size || !m->mem || note(vk.vkCreateBuffer(vk.dev, buffer_info(&bci, size), NULL, &b->buf)) != VK_SUCCESS)
        return -1;
    b->heap = true;
    vk.vkGetBufferMemoryRequirements(vk.dev, b->buf, &req);
    if (!(req.memoryTypeBits & (1u << m->type)) || (req.alignment && offset % req.alignment) || offset > m->size ||
        req.size > m->size - offset || note(vk.vkBindBufferMemory(vk.dev, b->buf, m->mem, offset)) != VK_SUCCESS) {
        axm_buffer_destroy(b);
        return -1;
    }
    b->size = size;
    b->alloc = req.size;
    b->map = m->map ? (uint8_t *)m->map + offset : NULL;
    return 0;
}

/* --- images -------------------------------------------------------------------------------------------------- */

/*
 * One command buffer of the driver's own, handed to the card and not waited for: what sets a new image up. The
 * queue runs what it is handed in order, so every command buffer that names the image comes after it, and making a
 * texture does not wait for the card (which may have a frame's work before it). The command buffers are kept in
 * the order they were handed over, each with a number; a later call frees those the card is done with, and the
 * image's end waits for its own (setup_wait): an image is not destroyed under a command buffer that names it.
 */
/*
 * Deferred setup queue: image layout transitions/clears and private-buffer zero-fills are batched into a single
 * command buffer flushed before the next user submit (or when AXM_PENDING_MAX ops accumulate). Creating and
 * destroying a texture before any submit costs zero GPU submissions and zero waits.
 *
 * Lock ordering: ALWAYS setup.lock -> vk.queue_lock.
 */
#define AXM_SETUP_MAX   32
#define AXM_PENDING_MAX 64
struct axm_pending_op {
    bool is_buf;
    VkImage img;
    VkImageAspectFlags aspects;
    VkFormat format;
    bool clear;
    VkBuffer buf;
};
static struct {
    pthread_mutex_t lock;
    struct axm_cmd c[AXM_SETUP_MAX];    /* a ring: first is the oldest */
    uint32_t first, n;
    uint64_t handed, done;              /* the number of the last one handed over, and of the last one freed */
    struct axm_pending_op pending[AXM_PENDING_MAX];
    atomic_uint pending_n;              /* modified only under setup.lock; cleared to 0 only after submit */
} setup = { .lock = PTHREAD_MUTEX_INITIALIZER };

static VkResult cmd_submit_raw(struct axm_cmd *c);

/* (with the lock) The oldest, waited for if `wait`: freed, unless the card has not done with it yet. */
static bool setup_reap(bool wait)
{
    struct axm_cmd *c = &setup.c[setup.first];
    const VkResult r = axm_cmd_wait(c, wait ? UINT64_MAX : 0);

    if (r == VK_TIMEOUT)
        return false;
    /* (one that failed: the device is lost, and nothing runs under what is destroyed from here on) */
    axm_cmd_free(c);
    setup.first = (setup.first + 1) % AXM_SETUP_MAX;
    setup.n--;
    setup.done++;
    return true;
}

/* (with setup.lock) Submits all queued setup ops in one command buffer. */
static VkResult setup_flush_locked(void)
{
    const uint32_t n = atomic_load_explicit(&setup.pending_n, memory_order_relaxed);
    VkImageMemoryBarrier barriers[AXM_PENDING_MAX];
    uint32_t nbar = 0;
    struct axm_cmd sc;
    VkResult r;

    if (!n)
        return VK_SUCCESS;
    if (axm_cmd_begin(&sc))
        return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t k = 0; k < n; k++) {
        const struct axm_pending_op *op = &setup.pending[k];
        if (!op->is_buf) {
            barriers[nbar++] = (VkImageMemoryBarrier){
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = op->img,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                .subresourceRange = { op->aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS }
            };
        }
    }
    if (nbar)
        vk.vkCmdPipelineBarrier(sc.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                0, 0, NULL, 0, NULL, nbar, barriers);
    for (uint32_t k = 0; k < n; k++) {
        const struct axm_pending_op *op = &setup.pending[k];
        if (op->is_buf) {
            vk.vkCmdFillBuffer(sc.cb, op->buf, 0, VK_WHOLE_SIZE, 0);
        } else if (op->clear) {
            const VkImageSubresourceRange all = { op->aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
            const bool blocks = op->format >= VK_FORMAT_BC1_RGB_UNORM_BLOCK && op->format <= VK_FORMAT_BC7_SRGB_BLOCK;

            if (op->aspects & VK_IMAGE_ASPECT_COLOR_BIT) {
                static const VkClearColorValue nothing;

                if (!blocks)
                    vk.vkCmdClearColorImage(sc.cb, op->img, VK_IMAGE_LAYOUT_GENERAL, &nothing, 1, &all);
            } else {
                static const VkClearDepthStencilValue nothing;

                vk.vkCmdClearDepthStencilImage(sc.cb, op->img, VK_IMAGE_LAYOUT_GENERAL, &nothing, 1, &all);
            }
        }
    }
    r = cmd_submit_raw(&sc);
    if (r != VK_SUCCESS) {
        axm_cmd_free(&sc);
        atomic_store_explicit(&setup.pending_n, 0, memory_order_release);
        return r;
    }
    while (setup.n == AXM_SETUP_MAX)
        setup_reap(true);
    setup.c[(setup.first + setup.n++) % AXM_SETUP_MAX] = sc;
    setup.handed++;
    atomic_store_explicit(&setup.pending_n, 0, memory_order_release);
    while (setup.n > 1 && setup_reap(false))
        ;
    return VK_SUCCESS;
}

static void setup_enqueue_img(struct axm_image *i, bool clear)
{
    pthread_mutex_lock(&setup.lock);
    uint32_t n = atomic_load_explicit(&setup.pending_n, memory_order_relaxed);
    if (n == AXM_PENDING_MAX) {
        setup_flush_locked();
        n = atomic_load_explicit(&setup.pending_n, memory_order_relaxed);
    }
    setup.pending[n] = (struct axm_pending_op){
        .is_buf = false,
        .img = i->img,
        .aspects = i->d.aspects,
        .format = i->d.format,
        .clear = clear,
    };
    atomic_store_explicit(&setup.pending_n, n + 1, memory_order_release);
    i->setup = setup.handed + 1;
    pthread_mutex_unlock(&setup.lock);
}

static void setup_enqueue_buf(struct axm_buffer *b)
{
    pthread_mutex_lock(&setup.lock);
    uint32_t n = atomic_load_explicit(&setup.pending_n, memory_order_relaxed);
    if (n == AXM_PENDING_MAX) {
        setup_flush_locked();
        n = atomic_load_explicit(&setup.pending_n, memory_order_relaxed);
    }
    setup.pending[n] = (struct axm_pending_op){
        .is_buf = true,
        .buf = b->buf,
    };
    atomic_store_explicit(&setup.pending_n, n + 1, memory_order_release);
    b->setup = setup.handed + 1;
    pthread_mutex_unlock(&setup.lock);
}

static void setup_cancel_or_wait_img(struct axm_image *i)
{
    if (!i->setup)
        return;
    pthread_mutex_lock(&setup.lock);
    if (i->setup > setup.handed) {
        uint32_t n = atomic_load_explicit(&setup.pending_n, memory_order_relaxed);
        for (uint32_t k = 0; k < n; k++) {
            if (!setup.pending[k].is_buf && setup.pending[k].img == i->img) {
                setup.pending[k] = setup.pending[--n];
                atomic_store_explicit(&setup.pending_n, n, memory_order_release);
                break;
            }
        }
    } else {
        while (setup.n && setup.done < i->setup)
            setup_reap(true);
    }
    pthread_mutex_unlock(&setup.lock);
    i->setup = 0;
}

static void setup_cancel_or_wait_buf(struct axm_buffer *b)
{
    if (!b->setup)
        return;
    pthread_mutex_lock(&setup.lock);
    if (b->setup > setup.handed) {
        uint32_t n = atomic_load_explicit(&setup.pending_n, memory_order_relaxed);
        for (uint32_t k = 0; k < n; k++) {
            if (setup.pending[k].is_buf && setup.pending[k].buf == b->buf) {
                setup.pending[k] = setup.pending[--n];
                atomic_store_explicit(&setup.pending_n, n, memory_order_release);
                break;
            }
        }
    } else {
        while (setup.n && setup.done < b->setup)
            setup_reap(true);
    }
    pthread_mutex_unlock(&setup.lock);
    b->setup = 0;
}

static void setup_flush_and_wait_all(void)
{
    pthread_mutex_lock(&setup.lock);
    if (atomic_load_explicit(&setup.pending_n, memory_order_relaxed))
        setup_flush_locked();
    while (setup.n)
        setup_reap(true);
    pthread_mutex_unlock(&setup.lock);
}

/* A new image is cleared to zeroes in the command buffer that sets it up (axm_vk.h says why), unless
 * ARCXE_METAL_ZERO_TEXTURES=0. */
static bool zero_new_images(void)
{
    static int on = -1;

    if (on < 0) {
        const char *e = getenv("ARCXE_METAL_ZERO_TEXTURES");

        on = !(e && e[0] == '0');
    }
    return on;
}

/* Can an image for a display be made at all (axm_vk.h, axm_image_desc.scanout): the two calls that say where it
 * lies, and a card whose driver gives its memory an address that can be asked for. */
bool axm_vk_scanout_possible(void)
{
    return vk.up && vk.info.f12.bufferDeviceAddress && vk.vkGetImageSubresourceLayout && vk.vkGetDeviceMemoryOpaqueCaptureAddress;
}

bool axm_vk_image_ok_linear(VkFormat format, VkImageType type, VkImageUsageFlags usage, VkImageCreateFlags flags)
{
    VkImageFormatProperties p;

    return vk.up && format != VK_FORMAT_UNDEFINED &&
           vk.vkGetPhysicalDeviceImageFormatProperties(vk.phys, format, type, VK_IMAGE_TILING_LINEAR, usage, flags, &p) == VK_SUCCESS;
}

static const VkImageCreateInfo *image_info(VkImageCreateInfo *ici, const struct axm_image_desc *d)
{
    memset(ici, 0, sizeof(*ici));
    ici->sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici->flags = d->flags;
    ici->imageType = d->type;
    ici->format = d->format;
    ici->extent = (VkExtent3D){ d->width, d->height, d->depth };
    ici->mipLevels = d->levels;
    ici->arrayLayers = d->layers;
    ici->samples = (VkSampleCountFlagBits)d->samples;
    /* (an image a display plane is to read: rows one after the other, and so no compression beside it) */
    ici->tiling = d->scanout ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;
    ici->usage = d->usage;
    ici->sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici->initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    return ici;
}

/* in a heap's memory at `offset` if `m` is given, else in memory of its own on the card */
static int image_create(struct axm_image *i, const struct axm_image_desc *d, const struct axm_memory *m, uint64_t offset,
                        char *err, size_t errlen)
{
    VkImageCreateInfo ici;
    VkMemoryAllocateFlagsInfo flags;
    VkMemoryRequirements req;
    VkResult r;

    memset(i, 0, sizeof(*i));
    if (!vk.up)
        return fail(err, errlen, "the Vulkan driver is not up", VK_SUCCESS);
    if (!d->width || !d->height || !d->depth || !d->levels || !d->layers || !d->samples)
        return fail(err, errlen, "an image of no size", VK_SUCCESS);
    if (d->scanout && (m || !axm_vk_scanout_possible() || d->levels != 1 || d->layers != 1 || d->samples != 1))
        return fail(err, errlen, "an image for a display: not in a heap, one level, one layer, one sample", VK_SUCCESS);
    if ((r = note(vk.vkCreateImage(vk.dev, image_info(&ici, d), NULL, &i->img))) != VK_SUCCESS)
        return fail(err, errlen, "vkCreateImage", r);
    i->d = *d;
    i->heap = m != NULL;
    vk.vkGetImageMemoryRequirements(vk.dev, i->img, &req);
    if (m) {
        if (!(req.memoryTypeBits & (1u << m->type)) || (req.alignment && offset % req.alignment) || offset > m->size ||
            req.size > m->size - offset) {
            axm_image_destroy(i);
            return fail(err, errlen, "the image does not fit the heap's memory at that place (its kind of memory, its alignment or its size)",
                        VK_SUCCESS);
        }
    } else if ((r = allocate(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, d->scanout ? addressable(&flags, NULL) : NULL,
                             &i->mem)) != VK_SUCCESS) {
        /* (a display's image: memory with an address that can be asked for, as a buffer's has) */
        axm_image_destroy(i);
        return fail(err, errlen, "no memory on the card for the image", r);
    }
    i->alloc = req.size;
    if ((r = note(vk.vkBindImageMemory(vk.dev, i->img, m ? m->mem : i->mem, m ? offset : 0))) != VK_SUCCESS) {
        axm_image_destroy(i);
        return fail(err, errlen, "the image could not be set up", r);
    }
    setup_enqueue_img(i, zero_new_images() && !d->placed);
    if (d->scanout) {
        /* where the picture lies: the card's address of its first pixel in this process's address space, and
         * how long its rows are. Whether a plane can read that is the kext's to say. */
        const VkImageSubresource sub = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 };
        const VkDeviceMemoryOpaqueCaptureAddressInfo info = { .sType = VK_STRUCTURE_TYPE_DEVICE_MEMORY_OPAQUE_CAPTURE_ADDRESS_INFO,
                                                              .memory = i->mem };
        VkSubresourceLayout layout;
        uint64_t address;

        memset(&layout, 0, sizeof(layout));
        vk.vkGetImageSubresourceLayout(vk.dev, i->img, &sub, &layout);
        address = vk.vkGetDeviceMemoryOpaqueCaptureAddress(vk.dev, &info);
        if (address && layout.rowPitch && layout.rowPitch <= UINT32_MAX) {
            i->scan_address = address + layout.offset;
            i->scan_row = (uint32_t)layout.rowPitch;
        }
    }
    return 0;
}

int axm_image_create(struct axm_image *i, const struct axm_image_desc *d, char *err, size_t errlen)
{
    return image_create(i, d, NULL, 0, err, errlen);
}

int axm_image_create_in(struct axm_image *i, const struct axm_image_desc *d, const struct axm_memory *m, uint64_t offset,
                        char *err, size_t errlen)
{
    if (!m->mem)
        return fail(err, errlen, "a heap without memory", VK_SUCCESS);
    return image_create(i, d, m, offset, err, errlen);
}

int axm_image_needs(const struct axm_image_desc *d, uint64_t *bytes, uint64_t *align)
{
    VkImageCreateInfo ici;
    const VkDeviceImageMemoryRequirements info = { .sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS,
                                                   .pCreateInfo = image_info(&ici, d) };
    VkMemoryRequirements2 r2 = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2 };

    if (!vk.up || !d->width || !d->height || !d->depth || !d->levels || !d->layers || !d->samples)
        return -1;
    vk.vkGetDeviceImageMemoryRequirements(vk.dev, &info, &r2);
    *bytes = r2.memoryRequirements.size;
    *align = r2.memoryRequirements.alignment ? r2.memoryRequirements.alignment : 1;
    return 0;
}

void axm_image_destroy(struct axm_image *i)
{
    /* (cancel if still pending, or wait if the setup batch was already submitted) */
    setup_cancel_or_wait_img(i);
    if (i->img)
        vk.vkDestroyImage(vk.dev, i->img, NULL);
    if (!i->heap)
        release(i->mem, i->alloc);
    memset(i, 0, sizeof(*i));
}

int axm_view_create(VkImage img, VkImageViewType type, VkFormat format, VkImageAspectFlags aspects, uint32_t base_level,
                    uint32_t levels, uint32_t base_layer, uint32_t layers, const VkComponentMapping *swizzle, VkImageView *view)
{
    VkImageViewCreateInfo vci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, .viewType = type,
                                  .format = format, .subresourceRange = { aspects, base_level, levels, base_layer, layers } };

    *view = VK_NULL_HANDLE;
    if (swizzle)
        vci.components = *swizzle;
    return vk.up && note(vk.vkCreateImageView(vk.dev, &vci, NULL, view)) == VK_SUCCESS ? 0 : -1;
}

void axm_view_destroy(VkImageView view)
{
    if (view)
        vk.vkDestroyImageView(vk.dev, view, NULL);
}

int axm_texel_view_create(VkBuffer buf, VkFormat format, uint64_t offset, uint64_t bytes, VkBufferView *view)
{
    const VkBufferViewCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, .buffer = buf, .format = format,
                                        .offset = offset, .range = bytes };

    *view = VK_NULL_HANDLE;
    return vk.up && buf && bytes && note(vk.vkCreateBufferView(vk.dev, &ci, NULL, view)) == VK_SUCCESS ? 0 : -1;
}

void axm_texel_view_destroy(VkBufferView view)
{
    if (view)
        vk.vkDestroyBufferView(vk.dev, view, NULL);
}

int axm_sampler_create(const VkSamplerCreateInfo *ci, VkSampler *sampler)
{
    *sampler = VK_NULL_HANDLE;
    return vk.up && note(vk.vkCreateSampler(vk.dev, ci, NULL, sampler)) == VK_SUCCESS ? 0 : -1;
}

void axm_sampler_destroy(VkSampler sampler)
{
    if (sampler)
        vk.vkDestroySampler(vk.dev, sampler, NULL);
}

/* --- layouts ------------------------------------------------------------------------------------------------- */

int axm_set_layout_create(const struct axm_set_binding *b, uint32_t n, VkShaderStageFlags stages, VkDescriptorSetLayout *out)
{
    VkDescriptorSetLayoutBinding *bindings = n ? calloc(n, sizeof(*bindings)) : NULL;
    VkDescriptorSetLayoutCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = n,
                                           .pBindings = bindings };
    VkResult r;

    *out = VK_NULL_HANDLE;
    if (!vk.up || (n && !bindings))
        return -1;
    for (uint32_t i = 0; i < n; i++) {
        bindings[i].binding = b[i].binding;
        bindings[i].descriptorType = b[i].type;
        bindings[i].descriptorCount = b[i].count;
        bindings[i].stageFlags = stages;
    }
    r = note(vk.vkCreateDescriptorSetLayout(vk.dev, &ci, NULL, out));
    free(bindings);
    return r == VK_SUCCESS ? 0 : -1;
}

void axm_set_layout_destroy(VkDescriptorSetLayout layout)
{
    if (layout)
        vk.vkDestroyDescriptorSetLayout(vk.dev, layout, NULL);
}

int axm_pipeline_layout_create(const VkDescriptorSetLayout *sets, uint32_t nsets, uint32_t push_offset, uint32_t push_bytes,
                               VkShaderStageFlags push_stages, VkPipelineLayout *out)
{
    const VkPushConstantRange range = { .stageFlags = push_stages, .offset = push_offset, .size = push_bytes };
    const VkPipelineLayoutCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = nsets,
                                            .pSetLayouts = sets, .pushConstantRangeCount = push_bytes ? 1 : 0,
                                            .pPushConstantRanges = push_bytes ? &range : NULL };

    *out = VK_NULL_HANDLE;
    return vk.up && note(vk.vkCreatePipelineLayout(vk.dev, &ci, NULL, out)) == VK_SUCCESS ? 0 : -1;
}

void axm_pipeline_layout_destroy(VkPipelineLayout layout)
{
    if (layout)
        vk.vkDestroyPipelineLayout(vk.dev, layout, NULL);
}

/* --- the heap of all textures and samplers ------------------------------------------------------------------- */

static struct {
    pthread_mutex_t lock;               /* a set is written by one thread at a time */
    VkDescriptorSetLayout layout, empty;
    VkDescriptorPool pool;
    VkDescriptorSet set;
    bool tried;
} heap = { .lock = PTHREAD_MUTEX_INITIALIZER };

bool axm_heap_possible(void)
{
    const VkPhysicalDeviceVulkan12Features *f = &vk.info.f12;

    return vk.up && f->bufferDeviceAddress && f->runtimeDescriptorArray && f->descriptorBindingPartiallyBound &&
           f->descriptorBindingSampledImageUpdateAfterBind && f->descriptorBindingStorageImageUpdateAfterBind &&
           f->descriptorBindingUpdateUnusedWhilePending && f->shaderSampledImageArrayNonUniformIndexing &&
           f->shaderStorageImageArrayNonUniformIndexing && vk.info.heap_textures >= AXM_HEAP_TEXTURES &&
           vk.info.heap_samplers >= AXM_HEAP_SAMPLERS;
}

static void heap_make(void)
{
    static const VkDescriptorBindingFlags each = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                                 VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    static const VkDescriptorBindingFlags flags[3] = { each, each, each };
    static const VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    static const VkDescriptorSetLayoutBinding bindings[3] = {
        { 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, AXM_HEAP_TEXTURES, stages, NULL },
        { 1, VK_DESCRIPTOR_TYPE_SAMPLER, AXM_HEAP_SAMPLERS, stages, NULL },
        { 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, AXM_HEAP_TEXTURES, stages, NULL },
    };
    const VkDescriptorSetLayoutBindingFlagsCreateInfo bf = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
                                                             .bindingCount = 3, .pBindingFlags = flags };
    const VkDescriptorSetLayoutCreateInfo lci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &bf,
                                                  .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
                                                  .bindingCount = 3, .pBindings = bindings };
    static const VkDescriptorPoolSize sizes[3] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, AXM_HEAP_TEXTURES },
                                                   { VK_DESCRIPTOR_TYPE_SAMPLER, AXM_HEAP_SAMPLERS },
                                                   { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, AXM_HEAP_TEXTURES } };
    const VkDescriptorPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                             .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = 1,
                                             .poolSizeCount = 3, .pPoolSizes = sizes };
    VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 1 };
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet set = VK_NULL_HANDLE;

    if (!axm_heap_possible())
        return;
    if (note(vk.vkCreateDescriptorSetLayout(vk.dev, &lci, NULL, &layout)) != VK_SUCCESS)
        return;
    ai.pSetLayouts = &layout;
    if (note(vk.vkCreateDescriptorPool(vk.dev, &pci, NULL, &pool)) != VK_SUCCESS ||
        (ai.descriptorPool = pool, note(vk.vkAllocateDescriptorSets(vk.dev, &ai, &set)) != VK_SUCCESS)) {
        if (pool)
            vk.vkDestroyDescriptorPool(vk.dev, pool, NULL);
        vk.vkDestroyDescriptorSetLayout(vk.dev, layout, NULL);
        return;
    }
    heap.layout = layout;
    heap.pool = pool;
    heap.set = set;
}

VkDescriptorSetLayout axm_heap_layout(void)
{
    VkDescriptorSetLayout layout;

    pthread_mutex_lock(&heap.lock);
    if (!heap.tried) {
        heap.tried = true;
        heap_make();
    }
    layout = heap.layout;
    pthread_mutex_unlock(&heap.lock);
    return layout;
}

bool axm_heap_made(void)
{
    bool made;

    pthread_mutex_lock(&heap.lock);
    made = heap.set != VK_NULL_HANDLE;
    pthread_mutex_unlock(&heap.lock);
    return made;
}

VkDescriptorSet axm_heap_set(void)
{
    return heap.set;                    /* (who binds it has its layout, so it is made) */
}

void axm_heap_write_texture(uint32_t slot, VkImageView sampled, VkImageView storage)
{
    const VkDescriptorImageInfo a = { .imageView = sampled, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    const VkDescriptorImageInfo b = { .imageView = storage, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkWriteDescriptorSet w[2];
    uint32_t n = 0;

    if (slot >= AXM_HEAP_TEXTURES)
        return;
    pthread_mutex_lock(&heap.lock);
    if (heap.set) {
        memset(w, 0, sizeof(w));
        if (sampled) {
            w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[n].dstSet = heap.set;
            w[n].dstBinding = 0;
            w[n].dstArrayElement = slot;
            w[n].descriptorCount = 1;
            w[n].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            w[n++].pImageInfo = &a;
        }
        if (storage) {
            w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[n].dstSet = heap.set;
            w[n].dstBinding = 2;
            w[n].dstArrayElement = slot;
            w[n].descriptorCount = 1;
            w[n].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w[n++].pImageInfo = &b;
        }
        if (n)
            vk.vkUpdateDescriptorSets(vk.dev, n, w, 0, NULL);
    }
    pthread_mutex_unlock(&heap.lock);
}

void axm_heap_write_sampler(uint32_t slot, VkSampler sampler)
{
    const VkDescriptorImageInfo info = { .sampler = sampler };
    const VkWriteDescriptorSet w = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .dstArrayElement = slot,
                                     .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &info };
    VkWriteDescriptorSet copy = w;

    if (slot >= AXM_HEAP_SAMPLERS || !sampler)
        return;
    pthread_mutex_lock(&heap.lock);
    if (heap.set) {
        copy.dstSet = heap.set;
        vk.vkUpdateDescriptorSets(vk.dev, 1, &copy, 0, NULL);
    }
    pthread_mutex_unlock(&heap.lock);
}

VkDescriptorSetLayout axm_empty_layout(void)
{
    const VkDescriptorSetLayoutCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkDescriptorSetLayout layout;

    pthread_mutex_lock(&heap.lock);
    if (!heap.empty && vk.up && note(vk.vkCreateDescriptorSetLayout(vk.dev, &ci, NULL, &heap.empty)) != VK_SUCCESS)
        heap.empty = VK_NULL_HANDLE;
    layout = heap.empty;
    pthread_mutex_unlock(&heap.lock);
    return layout;
}

/* --- command buffers ----------------------------------------------------------------------------------------- */

/*
 * What a command buffer is made of is kept when the command buffer is done, and the next one takes it: a command
 * pool with its command buffer (and its prelude's, once one was asked for) and a fence, and the descriptor pools
 * its draws filled. Making them anew costs calls into the kernel (a descriptor pool is memory of the card's, made,
 * bound and mapped), a program makes a command buffer or several for every frame, and a pass of many draws fills a
 * pool every few dozen draws. What is kept is reset, not as it was left: nothing of the command buffer before is
 * seen by the next. No more than AXM_SPARE_KITS and AXM_SPARE_SETS are kept; a lost device keeps nothing.
 */
#define AXM_SPARE_KITS 32
#define AXM_SPARE_SETS 64
static struct {
    pthread_mutex_t lock;
    struct axm_spare_kit { VkCommandPool pool; VkCommandBuffer cb, pre; VkFence fence; } kit[AXM_SPARE_KITS];
    uint32_t nkits;
    VkDescriptorPool sets[AXM_SPARE_SETS];
    uint32_t nsets;
} spare = { .lock = PTHREAD_MUTEX_INITIALIZER };

int axm_cmd_begin(struct axm_cmd *c)
{
    const VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = vk.family };
    VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    const VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    const VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                          .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    bool kept = false;

    memset(c, 0, sizeof(*c));
    if (!vk.up)
        return -1;
    pthread_mutex_lock(&spare.lock);
    if (spare.nkits) {
        const struct axm_spare_kit *k = &spare.kit[--spare.nkits];

        c->pool = k->pool;
        c->cb = k->cb;
        c->spare_pre = k->pre;
        c->fence = k->fence;
        kept = true;
    }
    pthread_mutex_unlock(&spare.lock);
    if (!kept) {
        if (note(vk.vkCreateCommandPool(vk.dev, &pci, NULL, &c->pool)) != VK_SUCCESS)
            return -1;
        cai.commandPool = c->pool;
        if (note(vk.vkAllocateCommandBuffers(vk.dev, &cai, &c->cb)) != VK_SUCCESS ||
            note(vk.vkCreateFence(vk.dev, &fci, NULL, &c->fence)) != VK_SUCCESS) {
            c->dead = true;
            axm_cmd_free(c);
            return -1;
        }
    }
    if (note(vk.vkBeginCommandBuffer(c->cb, &bi)) != VK_SUCCESS) {
        c->dead = true;
        axm_cmd_free(c);
        return -1;
    }
    c->recording = true;
    return 0;
}

bool axm_cmd_pre_copy_buffer_to_image(struct axm_cmd *c, VkBuffer buf, VkImage img, const VkBufferImageCopy *r)
{
    if (!c->recording || c->submitted)
        return false;
    if (!c->pre) {
        const VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = c->pool,
                                                  .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
        const VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                              .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        /* (what earlier command buffers wrote, into the pages or into the image, is visible to the copies) */
        const VkMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                    .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                                     VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                                                     VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };

        /* (the one the command buffer before this one left in the pool, if it had a prelude) */
        if (c->spare_pre) {
            c->pre = c->spare_pre;
            c->spare_pre = VK_NULL_HANDLE;
        } else if (note(vk.vkAllocateCommandBuffers(vk.dev, &cai, &c->pre)) != VK_SUCCESS) {
            c->pre = VK_NULL_HANDLE;
            return false;
        }
        if (note(vk.vkBeginCommandBuffer(c->pre, &bi)) != VK_SUCCESS) {
            c->dead = true;             /* (the pool frees it with the rest, and is not kept) */
            return false;
        }
        c->pre_recording = true;
        vk.vkCmdPipelineBarrier(c->pre, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, NULL, 0, NULL);
    }
    if (!c->pre_recording)
        return false;
    vk.vkCmdCopyBufferToImage(c->pre, buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, r);
    return true;
}

static VkResult cmd_submit_raw(struct axm_cmd *c)
{
    VkCommandBuffer both[2] = { c->pre, c->cb };
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &c->cb };
    VkResult r;

    if (!c->recording || c->submitted)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (c->rendering)
        axm_cmd_end_rendering(c);
    c->recording = false;
    if ((r = note(vk.vkEndCommandBuffer(c->cb))) != VK_SUCCESS) {
        c->dead = true;
        return r;
    }
    /* the prelude first, in the same hand-over: the card runs the two in that order */
    if (c->pre_recording) {
        c->pre_recording = false;
        if ((r = note(vk.vkEndCommandBuffer(c->pre))) != VK_SUCCESS) {
            c->dead = true;
            return r;
        }
        si.commandBufferCount = 2;
        si.pCommandBuffers = both;
    }
    pthread_mutex_lock(&vk.queue_lock);
    r = note(vk.vkQueueSubmit(vk.queue, 1, &si, c->fence));
    pthread_mutex_unlock(&vk.queue_lock);
    if (r == VK_SUCCESS)
        c->submitted = true;
    else
        c->dead = true;                 /* (what a refused submit leaves of the fence is not known) */
    return r;
}

VkResult axm_cmd_submit(struct axm_cmd *c)
{
    if (atomic_load_explicit(&setup.pending_n, memory_order_acquire) != 0) {
        pthread_mutex_lock(&setup.lock);
        setup_flush_locked();
        pthread_mutex_unlock(&setup.lock);
    }
    return cmd_submit_raw(c);
}

VkResult axm_cmd_wait(struct axm_cmd *c, uint64_t timeout_ns)
{
    VkResult r;

    if (!c->submitted)
        return VK_ERROR_INITIALIZATION_FAILED;
    r = note(vk.vkWaitForFences(vk.dev, 1, &c->fence, VK_TRUE, timeout_ns));
    if (r == VK_SUCCESS)
        c->done = true;
    else if (r != VK_TIMEOUT)
        c->dead = true;
    return r;
}

/*
 * Not while the card may still be running it: the caller has waited, or never submitted. Its parts are kept for
 * the next command buffer (above) if the card is known to be done with them and nothing went wrong on the way:
 * never submitted, or submitted and waited for with success; and not on a lost device.
 */
void axm_cmd_free(struct axm_cmd *c)
{
    const bool keep = vk.up && !c->dead && !axm_vk_lost() && c->pool && c->cb && c->fence && (!c->submitted || c->done);
    bool kit = false;

    for (uint32_t i = 0; i < c->nqueries; i++)
        vk.vkDestroyQueryPool(vk.dev, c->queries[i], NULL);
    free(c->queries);
    if (keep) {
        /* reset first, outside the lock: a pool on the list is one any thread may take */
        for (uint32_t i = 0; i < c->npools; i++)
            if (note(vk.vkResetDescriptorPool(vk.dev, c->pools[i], 0)) != VK_SUCCESS) {
                vk.vkDestroyDescriptorPool(vk.dev, c->pools[i], NULL);
                c->pools[i] = VK_NULL_HANDLE;
            }
        kit = note(vk.vkResetCommandPool(vk.dev, c->pool, 0)) == VK_SUCCESS &&
              (!c->submitted || note(vk.vkResetFences(vk.dev, 1, &c->fence)) == VK_SUCCESS);
        pthread_mutex_lock(&spare.lock);
        for (uint32_t i = 0; i < c->npools; i++)
            if (c->pools[i] && spare.nsets < AXM_SPARE_SETS) {
                spare.sets[spare.nsets++] = c->pools[i];
                c->pools[i] = VK_NULL_HANDLE;
            }
        if (kit && spare.nkits < AXM_SPARE_KITS)
            spare.kit[spare.nkits++] = (struct axm_spare_kit){ c->pool, c->cb, c->pre ? c->pre : c->spare_pre, c->fence };
        else
            kit = false;
        pthread_mutex_unlock(&spare.lock);
    }
    for (uint32_t i = 0; i < c->npools; i++)
        if (c->pools[i])
            vk.vkDestroyDescriptorPool(vk.dev, c->pools[i], NULL);      /* (frees its sets) */
    free(c->pools);
    if (!kit) {
        if (c->fence)
            vk.vkDestroyFence(vk.dev, c->fence, NULL);
        if (c->pool)
            vk.vkDestroyCommandPool(vk.dev, c->pool, NULL);             /* (frees its command buffers) */
    }
    memset(c, 0, sizeof(*c));
}

/* A pool for the sets of a command buffer: when one is full, the next is made. */
static VkDescriptorPool new_pool(struct axm_cmd *c)
{
    static const VkDescriptorPoolSize sizes[] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 8192 }, { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1024 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 4096 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 8192 },  { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2048 },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 4096 },        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1024 }, { VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 512 },
        { VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 512 },     /* (the last: only where the card's driver has them) */
    };
    const VkDescriptorPoolCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1024,
                                            .poolSizeCount = sizeof(sizes) / sizeof(sizes[0]) - (vk.info.rays ? 0 : 1), .pPoolSizes = sizes };
    VkDescriptorPool pool = VK_NULL_HANDLE, *grown;

    /* (the list grows by doubling: a pass of thousands of draws asks for hundreds of pools) */
    if (c->npools == c->cpools) {
        const uint32_t cap = c->cpools ? c->cpools * 2 : 8;

        if (!(grown = realloc(c->pools, cap * sizeof(*grown))))
            return VK_NULL_HANDLE;
        c->pools = grown;
        c->cpools = cap;
    }
    /* one that an earlier command buffer filled and that was reset when that one was done, or a new one */
    pthread_mutex_lock(&spare.lock);
    if (spare.nsets)
        pool = spare.sets[--spare.nsets];
    pthread_mutex_unlock(&spare.lock);
    if (!pool && note(vk.vkCreateDescriptorPool(vk.dev, &ci, NULL, &pool)) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    c->pools[c->npools++] = pool;
    return pool;
}

VkDescriptorSet axm_cmd_alloc_set(struct axm_cmd *c, VkDescriptorSetLayout layout)
{
    VkDescriptorSetAllocateInfo ai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorSetCount = 1,
                                       .pSetLayouts = &layout };
    VkDescriptorSet set = VK_NULL_HANDLE;

    /* the newest pool first; a pool that is full or fragmented answers so, and a new one is tried once */
    for (int attempt = 0; attempt < 2; attempt++) {
        ai.descriptorPool = c->npools && !attempt ? c->pools[c->npools - 1] : new_pool(c);
        if (!ai.descriptorPool)
            return VK_NULL_HANDLE;
        if (note(vk.vkAllocateDescriptorSets(vk.dev, &ai, &set)) == VK_SUCCESS)
            return set;
    }
    return VK_NULL_HANDLE;
}

void axm_update_sets(uint32_t n, const VkWriteDescriptorSet *writes)
{
    vk.vkUpdateDescriptorSets(vk.dev, n, writes, 0, NULL);
}

void axm_cmd_bind_sets(struct axm_cmd *c, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first, uint32_t n,
                       const VkDescriptorSet *sets)
{
    vk.vkCmdBindDescriptorSets(c->cb, point, layout, first, n, sets, 0, NULL);
}

void axm_cmd_bind_set_at(struct axm_cmd *c, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t number, VkDescriptorSet set,
                         uint32_t noffsets, const uint32_t *offsets)
{
    vk.vkCmdBindDescriptorSets(c->cb, point, layout, number, 1, &set, noffsets, offsets);
}

void axm_cmd_barrier(struct axm_cmd *c)
{
    const VkMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                         VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT |
                         VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                         VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT |
                         VK_ACCESS_MEMORY_WRITE_BIT };

    if (c->rendering)
        return;                         /* (inside a pass nothing may be said; Metal promises nothing there either) */
    vk.vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}

/*
 * Inside a pass Vulkan takes a barrier only between the stages that work on pixels, without naming an image, and
 * only from a driver with dynamicRenderingLocalRead (Vulkan 1.4 has it). Every image is in the layout GENERAL here,
 * which is one of the two an attachment may have for it. What it does on the card: the render target cache is
 * written out and the samplers' cache forgotten before the next draw, so that a draw which samples the pass's own
 * attachment reads what the draws before it wrote.
 */
bool axm_cmd_barrier_in_pass(struct axm_cmd *c)
{
    const VkMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT };
    const VkPipelineStageFlags pixels = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

    if (!c->rendering) {
        axm_cmd_barrier(c);
        return true;
    }
    if (!vk.info.f14.dynamicRenderingLocalRead)
        return false;
    vk.vkCmdPipelineBarrier(c->cb, pixels, pixels, VK_DEPENDENCY_BY_REGION_BIT, 1, &b, 0, NULL, 0, NULL);
    return true;
}

/* --- render passes ------------------------------------------------------------------------------------------- */

static void attachment(VkRenderingAttachmentInfo *out, const struct axm_attachment *a)
{
    memset(out, 0, sizeof(*out));
    out->sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    out->imageView = a->view;
    out->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
    out->loadOp = a->load;
    out->storeOp = a->store;
    out->clearValue = a->clear;
    if (a->view && a->resolve) {
        out->resolveMode = a->resolve_mode;
        out->resolveImageView = a->resolve;
        out->resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL;
    }
}

void axm_cmd_begin_rendering(struct axm_cmd *c, const struct axm_rendering *r)
{
    VkRenderingAttachmentInfo color[AXM_MAX_COLOR], depth, stencil;
    VkRenderingInfo ri = { .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = { { 0, 0 }, { r->width, r->height } },
                           .layerCount = r->layers ? r->layers : 1, .colorAttachmentCount = r->ncolor,
                           .pColorAttachments = color };
    VkImage ds_img = VK_NULL_HANDLE;
    VkImageAspectFlags ds_aspects = 0;
    bool ds_load_keep = false, ds_store = false;

    for (uint32_t i = 0; i < r->ncolor && i < AXM_MAX_COLOR; i++)
        attachment(&color[i], &r->color[i]);
    if (r->depth.view) {
        attachment(&depth, &r->depth);
        ri.pDepthAttachment = &depth;
    }
    if (r->stencil.view) {
        attachment(&stencil, &r->stencil);
        ri.pStencilAttachment = &stencil;
    }
    axm_cmd_barrier(c);
    /*
     * Render-only depth/stencil attachments (never created with SAMPLED_BIT): transition to
     * DEPTH_STENCIL_ATTACHMENT_OPTIMAL for the pass so ANV keeps full DG2 HiZ+CCS instead of write-through HIZ_CCS_WT.
     */
    {
        const bool d_opt = r->depth.view && r->depth.opt_layout && r->depth.image;
        const bool s_opt = r->stencil.view && r->stencil.opt_layout && r->stencil.image;
        const bool same = !r->depth.view || !r->stencil.view || r->depth.image == r->stencil.image;

        if (same && ((r->depth.view && r->stencil.view) ? (d_opt && s_opt) : (d_opt || s_opt))) {
            ds_img = r->depth.view ? r->depth.image : r->stencil.image;
            ds_aspects = (r->depth.view ? r->depth.aspects : 0) | (r->stencil.view ? r->stencil.aspects : 0);
            ds_load_keep = (r->depth.view && r->depth.load == VK_ATTACHMENT_LOAD_OP_LOAD) ||
                           (r->stencil.view && r->stencil.load == VK_ATTACHMENT_LOAD_OP_LOAD);
            ds_store = (r->depth.view && r->depth.store == VK_ATTACHMENT_STORE_OP_STORE) ||
                       (r->stencil.view && r->stencil.store == VK_ATTACHMENT_STORE_OP_STORE);
            const VkImageMemoryBarrier b = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = ds_load_keep ? VK_ACCESS_MEMORY_WRITE_BIT : 0,
                .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                .oldLayout = ds_load_keep ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = ds_img,
                .subresourceRange = { ds_aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
            };
            vk.vkCmdPipelineBarrier(c->cb, ds_load_keep ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                    VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                    0, 0, NULL, 0, NULL, 1, &b);
            if (r->depth.view)
                depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            if (r->stencil.view)
                stencil.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        }
    }
    vk.vkCmdBeginRendering(c->cb, &ri);
    c->rendering = true;
    c->ds_opt_img = ds_img;
    c->ds_opt_aspects = ds_aspects;
    c->ds_opt_store = ds_store;
    /* (a pass begins with no viewport and no scissor of its own: the encoder sets the first of each) */
    c->nvp = c->nsc = 0;
    c->area_w = r->width;
    c->area_h = r->height;
}

void axm_cmd_end_rendering(struct axm_cmd *c)
{
    if (!c->rendering)
        return;
    vk.vkCmdEndRendering(c->cb);
    c->rendering = false;
    if (c->ds_opt_img) {
        const VkImageMemoryBarrier b = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = c->ds_opt_store ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            .oldLayout = c->ds_opt_store ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = c->ds_opt_img,
            .subresourceRange = { c->ds_opt_aspects, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS },
        };
        vk.vkCmdPipelineBarrier(c->cb,
                                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
        c->ds_opt_img = VK_NULL_HANDLE;
        c->ds_opt_aspects = 0;
        c->ds_opt_store = false;
    }
}

/* (the two dynamic states are only in the pipelines of a driver that has them: axm_render_pipeline_create) */
void axm_cmd_sample_positions(struct axm_cmd *c, uint32_t count, const float (*xy)[2])
{
    VkSampleLocationEXT where[16];
    VkSampleLocationsInfoEXT info = { .sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT, .sampleLocationsPerPixel = (VkSampleCountFlagBits)count,
                                      .sampleLocationGridSize = { 1, 1 }, .sampleLocationsCount = count, .pSampleLocations = where };

    if (!vk.info.sample_locations)
        return;
    if (!count || count > 16) {
        vk.vkCmdSetSampleLocationsEnableEXT(c->cb, VK_FALSE);
        return;
    }
    /* (Metal's and Vulkan's are the same: from the pixel's top left, 0 to 1, in the picture as it is stored) */
    for (uint32_t i = 0; i < count; i++) {
        where[i].x = xy[i][0];
        where[i].y = xy[i][1];
    }
    vk.vkCmdSetSampleLocationsEnableEXT(c->cb, VK_TRUE);
    vk.vkCmdSetSampleLocationsEXT(c->cb, &info);
}

VkQueryPool axm_cmd_query_pool(struct axm_cmd *c, uint32_t count)
{
    const VkQueryPoolCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION,
                                       .queryCount = count };
    VkQueryPool pool = VK_NULL_HANDLE, *grown;

    if (c->rendering || note(vk.vkCreateQueryPool(vk.dev, &ci, NULL, &pool)) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    if (!(grown = realloc(c->queries, (c->nqueries + 1) * sizeof(*grown)))) {
        vk.vkDestroyQueryPool(vk.dev, pool, NULL);
        return VK_NULL_HANDLE;
    }
    c->queries = grown;
    c->queries[c->nqueries++] = pool;
    vk.vkCmdResetQueryPool(c->cb, pool, 0, count);
    return pool;
}

void axm_cmd_begin_query(struct axm_cmd *c, VkQueryPool pool, uint32_t query, bool counting)
{
    vk.vkCmdBeginQuery(c->cb, pool, query, counting && vk.info.features.occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
}

void axm_cmd_end_query(struct axm_cmd *c, VkQueryPool pool, uint32_t query)
{
    vk.vkCmdEndQuery(c->cb, pool, query);
}

void axm_cmd_copy_query(struct axm_cmd *c, VkQueryPool pool, uint32_t query, VkBuffer buffer, uint64_t offset)
{
    vk.vkCmdCopyQueryPoolResults(c->cb, pool, query, 1, buffer, offset, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
}

/*
 * Metal's clip space has y up and its picture has the origin at the top left; Vulkan's clip space has y down.
 * A viewport of negative height, starting at its lower edge, makes the one the other.
 *
 * How many there are is the encoder's to say in Metal (setViewports:count:), so it is dynamic here too (Vulkan
 * 1.3: "with count"). Vulkan wants as many scissors as viewports at every draw, and Metal's two calls are apart:
 * a viewport that was given no scissor of its own is cut to the pass's area, which is what Metal's is before a
 * program sets one, and a scissor beyond the last viewport is kept and not used.
 */
static void viewports_out(struct axm_cmd *c)
{
    VkRect2D sc[AXM_MAX_VIEWPORTS];
    const uint32_t n = c->nvp ? c->nvp : 1;

    for (uint32_t i = 0; i < n; i++)
        sc[i] = i < c->nsc ? c->sc[i] : (VkRect2D){ { 0, 0 }, { c->area_w, c->area_h } };
    if (c->nvp)
        vk.vkCmdSetViewportWithCount(c->cb, n, c->vp);
    vk.vkCmdSetScissorWithCount(c->cb, n, sc);
}

static uint32_t viewports_most(void)
{
    const uint32_t card = vk.info.features.multiViewport ? vk.info.limits.maxViewports : 1;

    return card < AXM_MAX_VIEWPORTS ? card : AXM_MAX_VIEWPORTS;
}

void axm_cmd_viewports(struct axm_cmd *c, uint32_t n, const double (*v)[6])
{
    if (!n)
        return;
    c->nvp = n < viewports_most() ? n : viewports_most();
    for (uint32_t i = 0; i < c->nvp; i++)
        c->vp[i] = (VkViewport){ .x = (float)v[i][0], .y = (float)(v[i][1] + v[i][3]), .width = (float)v[i][2],
                                 .height = (float)-v[i][3], .minDepth = (float)v[i][4], .maxDepth = (float)v[i][5] };
    viewports_out(c);
}

void axm_cmd_scissors(struct axm_cmd *c, uint32_t n, const uint32_t (*r)[4])
{
    if (!n)
        return;
    c->nsc = n < viewports_most() ? n : viewports_most();
    for (uint32_t i = 0; i < c->nsc; i++)
        c->sc[i] = (VkRect2D){ { (int32_t)r[i][0], (int32_t)r[i][1] }, { r[i][2], r[i][3] } };
    viewports_out(c);
}

void axm_cmd_viewport(struct axm_cmd *c, double x, double y, double w, double h, double znear, double zfar)
{
    const double v[1][6] = { { x, y, w, h, znear, zfar } };

    axm_cmd_viewports(c, 1, v);
}

void axm_cmd_scissor(struct axm_cmd *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    const uint32_t r[1][4] = { { x, y, w, h } };

    axm_cmd_scissors(c, 1, r);
}

void axm_cmd_cull(struct axm_cmd *c, VkCullModeFlags cull, VkFrontFace front)
{
    vk.vkCmdSetCullMode(c->cb, cull);
    vk.vkCmdSetFrontFace(c->cb, front);
}

void axm_cmd_depth(struct axm_cmd *c, bool test, bool write, VkCompareOp op)
{
    vk.vkCmdSetDepthTestEnable(c->cb, test);
    vk.vkCmdSetDepthWriteEnable(c->cb, write);
    vk.vkCmdSetDepthCompareOp(c->cb, op);
}

void axm_cmd_stencil(struct axm_cmd *c, bool enable, const struct axm_stencil_face *front, const struct axm_stencil_face *back)
{
    vk.vkCmdSetStencilTestEnable(c->cb, enable);
    vk.vkCmdSetStencilOp(c->cb, VK_STENCIL_FACE_FRONT_BIT, front->fail, front->pass, front->depth_fail, front->compare);
    vk.vkCmdSetStencilOp(c->cb, VK_STENCIL_FACE_BACK_BIT, back->fail, back->pass, back->depth_fail, back->compare);
    vk.vkCmdSetStencilCompareMask(c->cb, VK_STENCIL_FACE_FRONT_BIT, front->read_mask);
    vk.vkCmdSetStencilCompareMask(c->cb, VK_STENCIL_FACE_BACK_BIT, back->read_mask);
    vk.vkCmdSetStencilWriteMask(c->cb, VK_STENCIL_FACE_FRONT_BIT, front->write_mask);
    vk.vkCmdSetStencilWriteMask(c->cb, VK_STENCIL_FACE_BACK_BIT, back->write_mask);
}

void axm_cmd_stencil_reference(struct axm_cmd *c, uint32_t front, uint32_t back)
{
    vk.vkCmdSetStencilReference(c->cb, VK_STENCIL_FACE_FRONT_BIT, front);
    vk.vkCmdSetStencilReference(c->cb, VK_STENCIL_FACE_BACK_BIT, back);
}

void axm_cmd_depth_bias(struct axm_cmd *c, bool enable, float constant, float slope, float clamp)
{
    vk.vkCmdSetDepthBiasEnable(c->cb, enable);
    vk.vkCmdSetDepthBias(c->cb, constant, clamp, slope);
}

void axm_cmd_blend_constants(struct axm_cmd *c, const float rgba[4])
{
    vk.vkCmdSetBlendConstants(c->cb, rgba);
}

void axm_cmd_bind_pipeline(struct axm_cmd *c, VkPipelineBindPoint point, VkPipeline pipeline)
{
    vk.vkCmdBindPipeline(c->cb, point, pipeline);
}

void axm_cmd_bind_vertex_buffer(struct axm_cmd *c, uint32_t binding, VkBuffer buffer, uint64_t offset)
{
    const VkDeviceSize off = offset;

    vk.vkCmdBindVertexBuffers(c->cb, binding, 1, &buffer, &off);
}

void axm_cmd_bind_vertex_buffer_stride(struct axm_cmd *c, uint32_t binding, VkBuffer buffer, uint64_t offset, uint64_t stride)
{
    const VkDeviceSize off = offset;
    const VkDeviceSize str = stride;

    vk.vkCmdBindVertexBuffers2(c->cb, binding, 1, &buffer, &off, NULL, &str);
}

void axm_cmd_bind_index_buffer(struct axm_cmd *c, VkBuffer buffer, uint64_t offset, VkIndexType type)
{
    vk.vkCmdBindIndexBuffer(c->cb, buffer, offset, type);
}

void axm_cmd_draw(struct axm_cmd *c, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
                  uint32_t first_instance)
{
    vk.vkCmdDraw(c->cb, vertex_count, instance_count, first_vertex, first_instance);
}

void axm_cmd_draw_indexed(struct axm_cmd *c, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                          int32_t vertex_offset, uint32_t first_instance)
{
    vk.vkCmdDrawIndexed(c->cb, index_count, instance_count, first_index, vertex_offset, first_instance);
}

/* (Metal's two structures of indirect arguments are Vulkan's, field for field) */
void axm_cmd_draw_indirect(struct axm_cmd *c, VkBuffer buffer, uint64_t offset, bool indexed)
{
    if (indexed)
        vk.vkCmdDrawIndexedIndirect(c->cb, buffer, offset, 1, 0);
    else
        vk.vkCmdDrawIndirect(c->cb, buffer, offset, 1, 0);
}

/* --- acceleration structures ---------------------------------------------------------------------------------- */

/* A build's description in Vulkan's words. geometries, ranges, counts: room for b->ngeometry (or one, for instances). */
static void accel_info(const struct axm_accel_build *b, VkAccelerationStructureBuildGeometryInfoKHR *info, VkAccelerationStructureGeometryKHR *geometries,
                       VkAccelerationStructureBuildRangeInfoKHR *ranges, uint32_t *counts)
{
    const uint32_t n = b->top ? 1 : b->ngeometry;

    memset(info, 0, sizeof(*info));
    info->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    info->type = b->top ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    /* (every one may be copied into a smaller one: Metal asks no leave for that when one is built) */
    info->flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR | (b->refit ? VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR : 0) |
                  (b->fast_build ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR);
    info->mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    info->geometryCount = n;
    info->pGeometries = geometries;
    memset(geometries, 0, n * sizeof(*geometries));
    memset(ranges, 0, n * sizeof(*ranges));
    for (uint32_t i = 0; i < n; i++) {
        VkAccelerationStructureGeometryKHR *g = &geometries[i];

        g->sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        if (b->top) {
            g->geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
            g->geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
            g->geometry.instances.data.deviceAddress = b->instances;
            counts[i] = ranges[i].primitiveCount = b->instance_count;
            continue;
        }
        const struct axm_accel_geometry *s = &b->geometry[i];
        g->flags = s->opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
        if (s->boxes) {
            g->geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
            g->geometry.aabbs.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
            g->geometry.aabbs.data.deviceAddress = s->data;
            g->geometry.aabbs.stride = s->stride;
        } else {
            g->geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            g->geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            g->geometry.triangles.vertexFormat = s->vertex_format;
            g->geometry.triangles.vertexData.deviceAddress = s->data;
            g->geometry.triangles.vertexStride = s->stride;
            g->geometry.triangles.maxVertex = s->max_vertex;
            g->geometry.triangles.indexType = s->index_bytes == 2 ? VK_INDEX_TYPE_UINT16 : s->index_bytes == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_NONE_KHR;
            g->geometry.triangles.indexData.deviceAddress = s->index_bytes ? s->indices : 0;
            g->geometry.triangles.transformData.deviceAddress = s->transform;
        }
        counts[i] = ranges[i].primitiveCount = s->count;
    }
}

int axm_accel_sizes(const struct axm_accel_build *b, uint64_t *size, uint64_t *build_scratch, uint64_t *refit_scratch)
{
    const uint32_t n = b->top ? 1 : b->ngeometry;
    VkAccelerationStructureBuildSizesInfoKHR sizes = { .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    VkAccelerationStructureBuildGeometryInfoKHR info;
    VkAccelerationStructureGeometryKHR *geometries = calloc(n ? n : 1, sizeof(*geometries));
    VkAccelerationStructureBuildRangeInfoKHR *ranges = calloc(n ? n : 1, sizeof(*ranges));
    uint32_t *counts = calloc(n ? n : 1, sizeof(*counts));
    int result = -1;

    if (vk.up && vk.info.rays && geometries && ranges && counts) {
        accel_info(b, &info, geometries, ranges, counts);
        vk.vkGetAccelerationStructureBuildSizesKHR(vk.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, counts, &sizes);
        *size = sizes.accelerationStructureSize;
        *build_scratch = sizes.buildScratchSize;
        *refit_scratch = sizes.updateScratchSize;
        result = 0;
    }
    free(geometries);
    free(ranges);
    free(counts);
    return result;
}

/* (of no kind yet: whether it is one of triangles or one of instances is said when it is built, as in Metal) */
int axm_accel_create(struct axm_accel *a, uint64_t size)
{
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                               .usage = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT };
    VkAccelerationStructureCreateInfoKHR ci = { .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, .size = size,
                                                .type = VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR };
    VkAccelerationStructureDeviceAddressInfoKHR ai = { .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR };
    VkMemoryAllocateFlagsInfo flags;
    VkMemoryRequirements req;

    memset(a, 0, sizeof(*a));
    if (!vk.up || !vk.info.rays || !size || note(vk.vkCreateBuffer(vk.dev, &bci, NULL, &a->storage.buf)) != VK_SUCCESS)
        return -1;
    vk.vkGetBufferMemoryRequirements(vk.dev, a->storage.buf, &req);
    if (allocate(&req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, addressable(&flags, NULL), &a->storage.mem) != VK_SUCCESS ||
        note(vk.vkBindBufferMemory(vk.dev, a->storage.buf, a->storage.mem, 0)) != VK_SUCCESS) {
        axm_accel_destroy(a);
        return -1;
    }
    a->storage.alloc = req.size;
    a->storage.size = size;
    ci.buffer = a->storage.buf;
    if (note(vk.vkCreateAccelerationStructureKHR(vk.dev, &ci, NULL, &a->as)) != VK_SUCCESS) {
        axm_accel_destroy(a);
        return -1;
    }
    ai.accelerationStructure = a->as;
    a->address = vk.vkGetAccelerationStructureDeviceAddressKHR(vk.dev, &ai);
    a->size = size;
    return 0;
}

void axm_accel_destroy(struct axm_accel *a)
{
    if (a->as && vk.vkDestroyAccelerationStructureKHR)
        vk.vkDestroyAccelerationStructureKHR(vk.dev, a->as, NULL);
    a->as = VK_NULL_HANDLE;
    axm_buffer_destroy(&a->storage);
}

/* (what was built is there for what follows in the command buffer: another build that names it, a function that sends rays into it) */
static void accel_barrier(struct axm_cmd *c)
{
    const VkMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                .srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                                                 VK_ACCESS_MEMORY_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                                                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };

    vk.vkCmdPipelineBarrier(c->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}

void axm_cmd_accel_build(struct axm_cmd *c, const struct axm_accel_build *b, const struct axm_accel *dst, const struct axm_accel *from,
                         uint64_t scratch)
{
    const uint32_t n = b->top ? 1 : b->ngeometry;
    VkAccelerationStructureBuildGeometryInfoKHR info;
    VkAccelerationStructureGeometryKHR *geometries = calloc(n ? n : 1, sizeof(*geometries));
    VkAccelerationStructureBuildRangeInfoKHR *ranges = calloc(n ? n : 1, sizeof(*ranges));
    uint32_t *counts = calloc(n ? n : 1, sizeof(*counts));
    const VkAccelerationStructureBuildRangeInfoKHR *all = ranges;

    if (vk.info.rays && geometries && ranges && counts && !c->rendering) {
        accel_info(b, &info, geometries, ranges, counts);
        if (from) {
            info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR;
            info.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
            info.srcAccelerationStructure = from->as;
        }
        info.dstAccelerationStructure = dst->as;
        info.scratchData.deviceAddress = scratch;
        accel_barrier(c);
        vk.vkCmdBuildAccelerationStructuresKHR(c->cb, 1, &info, &all);
        accel_barrier(c);
    }
    free(geometries);
    free(ranges);
    free(counts);
}

void axm_cmd_accel_copy(struct axm_cmd *c, const struct axm_accel *from, const struct axm_accel *to, bool compact)
{
    const VkCopyAccelerationStructureInfoKHR info = { .sType = VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR, .src = from->as, .dst = to->as,
                                                      .mode = compact ? VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR :
                                                                        VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR };

    if (!vk.info.rays || c->rendering)
        return;
    accel_barrier(c);
    vk.vkCmdCopyAccelerationStructureKHR(c->cb, &info);
    accel_barrier(c);
}

bool axm_cmd_accel_compacted_size(struct axm_cmd *c, const struct axm_accel *a, VkBuffer buffer, uint64_t offset, bool wide)
{
    const VkQueryPoolCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryCount = 1,
                                       .queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR };
    VkQueryPool pool = VK_NULL_HANDLE, *grown;

    if (!vk.info.rays || c->rendering || note(vk.vkCreateQueryPool(vk.dev, &ci, NULL, &pool)) != VK_SUCCESS)
        return false;
    /* (the pool goes with the command buffer, as the pools of its passes' visibility results do) */
    if (!(grown = realloc(c->queries, (c->nqueries + 1) * sizeof(*grown)))) {
        vk.vkDestroyQueryPool(vk.dev, pool, NULL);
        return false;
    }
    c->queries = grown;
    c->queries[c->nqueries++] = pool;
    accel_barrier(c);
    vk.vkCmdResetQueryPool(c->cb, pool, 0, 1);
    vk.vkCmdWriteAccelerationStructuresPropertiesKHR(c->cb, 1, &a->as, VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, pool, 0);
    vk.vkCmdCopyQueryPoolResults(c->cb, pool, 0, 1, buffer, offset, wide ? 8 : 4, VK_QUERY_RESULT_WAIT_BIT | (wide ? VK_QUERY_RESULT_64_BIT : 0));
    accel_barrier(c);
    return true;
}

void axm_cmd_draw_mesh(struct axm_cmd *c, uint32_t x, uint32_t y, uint32_t z)
{
    if (vk.vkCmdDrawMeshTasksEXT)
        vk.vkCmdDrawMeshTasksEXT(c->cb, x, y, z);
}

void axm_cmd_draw_mesh_indirect(struct axm_cmd *c, VkBuffer buffer, uint64_t offset)
{
    if (vk.vkCmdDrawMeshTasksIndirectEXT)
        vk.vkCmdDrawMeshTasksIndirectEXT(c->cb, buffer, offset, 1, 12);
}

void axm_cmd_push_constants(struct axm_cmd *c, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset,
                            uint32_t bytes, const void *data)
{
    vk.vkCmdPushConstants(c->cb, layout, stages, offset, bytes, data);
}

void axm_cmd_dispatch(struct axm_cmd *c, uint32_t x, uint32_t y, uint32_t z)
{
    vk.vkCmdDispatch(c->cb, x, y, z);
}

void axm_cmd_dispatch_indirect(struct axm_cmd *c, VkBuffer buffer, uint64_t offset)
{
    vk.vkCmdDispatchIndirect(c->cb, buffer, offset);
}

/* --- copies -------------------------------------------------------------------------------------------------- */

void axm_cmd_copy_buffer(struct axm_cmd *c, VkBuffer src, uint64_t src_offset, VkBuffer dst, uint64_t dst_offset, uint64_t size)
{
    const VkBufferCopy r = { .srcOffset = src_offset, .dstOffset = dst_offset, .size = size };

    vk.vkCmdCopyBuffer(c->cb, src, dst, 1, &r);
}

void axm_cmd_fill_buffer(struct axm_cmd *c, VkBuffer buffer, uint64_t offset, uint64_t size, uint32_t value)
{
    vk.vkCmdFillBuffer(c->cb, buffer, offset, size, value);
}

void axm_cmd_copy_image_to_buffer(struct axm_cmd *c, VkImage img, VkBuffer buf, const VkBufferImageCopy *r)
{
    vk.vkCmdCopyImageToBuffer(c->cb, img, VK_IMAGE_LAYOUT_GENERAL, buf, 1, r);
}

void axm_cmd_copy_buffer_to_image(struct axm_cmd *c, VkBuffer buf, VkImage img, const VkBufferImageCopy *r)
{
    vk.vkCmdCopyBufferToImage(c->cb, buf, img, VK_IMAGE_LAYOUT_GENERAL, 1, r);
}

void axm_cmd_copy_image(struct axm_cmd *c, VkImage src, VkImage dst, const VkImageCopy *r)
{
    vk.vkCmdCopyImage(c->cb, src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL, 1, r);
}

void axm_cmd_blit_image(struct axm_cmd *c, VkImage src, VkImage dst, const VkImageBlit *r, VkFilter filter)
{
    vk.vkCmdBlitImage(c->cb, src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL, 1, r, filter);
}

/* --- pipelines ----------------------------------------------------------------------------------------------- */

static VkResult module(const uint32_t *spirv, size_t bytes, VkShaderModule *out)
{
    const VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = spirv };

    *out = VK_NULL_HANDLE;
    return note(vk.vkCreateShaderModule(vk.dev, &ci, NULL, out));
}

int axm_render_pipeline_create(const struct axm_render_pipeline_desc *d, VkPipeline *out, char *err, size_t errlen)
{
    VkPipelineShaderStageCreateInfo stages[4] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .pName = "main" },
    };
    uint32_t nstages = 1;
    /* (a mesh pipeline's two threadgroup sizes: specialization constants 0, 1 and 2 of each stage's module) */
    static const VkSpecializationMapEntry local_entries[3] = { { 0, 0, 4 }, { 1, 4, 4 }, { 2, 8, 4 } };
    const VkSpecializationInfo mesh_local = { .mapEntryCount = 3, .pMapEntries = local_entries, .dataSize = 12, .pData = d->mesh_local };
    const VkSpecializationInfo task_local = { .mapEntryCount = 3, .pMapEntries = local_entries, .dataSize = 12, .pData = d->task_local };
    const VkPipelineTessellationStateCreateInfo ts = { .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO,
                                                       .patchControlPoints = d->patch_points };
    VkVertexInputBindingDescription bindings[AXM_MAX_VERTEX_BUFFERS];
    VkVertexInputBindingDivisorDescription divisors[AXM_MAX_VERTEX_BUFFERS];
    VkVertexInputAttributeDescription attrs[AXM_MAX_VERTEX_ATTRS];
    VkPipelineVertexInputDivisorStateCreateInfo div = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO,
                                                        .pVertexBindingDivisors = divisors };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                .pVertexBindingDescriptions = bindings,
                                                .pVertexAttributeDescriptions = attrs };
    /* Metal restarts a strip at the highest index value, always; Vulkan allows that for strips without asking more */
    const bool strip = d->topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP || d->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    const VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                        .topology = d->tes ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : d->topology,
                                                        .primitiveRestartEnable = strip && !d->tes };
    /* (how many viewports and scissors there are is the encoder's: axm_cmd_viewports) */
    const VkPipelineViewportStateCreateInfo vp = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    /* Culling, winding and depth bias are the encoder's (dynamic). With the viewport turned over, what is clockwise
     * in Metal's picture is clockwise in Vulkan's. */
    const VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                        .depthClampEnable = d->depth_clamp,
                                                        .rasterizerDiscardEnable = d->raster_discard,
                                                        .polygonMode = d->polygon_mode, .cullMode = VK_CULL_MODE_NONE,
                                                        .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1.0f };
    const VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                      .rasterizationSamples = (VkSampleCountFlagBits)(d->samples ? d->samples : 1),
                                                      .alphaToCoverageEnable = d->alpha_to_coverage,
                                                      .alphaToOneEnable = d->alpha_to_one };
    /* (depth and stencil tests are the encoder's too; what is here is what Metal has without a depth-stencil state) */
    const VkPipelineDepthStencilStateCreateInfo dss = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
                                                        .depthCompareOp = VK_COMPARE_OP_ALWAYS, .maxDepthBounds = 1.0f };
    VkPipelineColorBlendAttachmentState att[AXM_MAX_COLOR];
    const VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                     .attachmentCount = d->ncolor, .pAttachments = att };
    /* (the last two only where the driver has them: where a pixel's samples lie is the pass's in Metal) */
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
        VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
        VK_DYNAMIC_STATE_STENCIL_OP, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
        VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE,
        VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_ENABLE_EXT, VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT,
    };
    const VkPipelineDynamicStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                  .dynamicStateCount = sizeof(dyn) / sizeof(dyn[0]) - (vk.info.sample_locations ? 0 : 2),
                                                  .pDynamicStates = dyn };
    const VkPipelineRenderingCreateInfo rci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                                .colorAttachmentCount = d->ncolor, .pColorAttachmentFormats = d->color_formats,
                                                .depthAttachmentFormat = d->depth_format,
                                                .stencilAttachmentFormat = d->stencil_format };
    VkGraphicsPipelineCreateInfo gpi = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rci,
                                         .pStages = stages, .pVertexInputState = d->mesh ? NULL : &vi,
                                         .pInputAssemblyState = d->mesh ? NULL : &ia, .pTessellationState = d->tes ? &ts : NULL,
                                         .pViewportState = &vp, .pRasterizationState = &rs,
                                         .pMultisampleState = &ms, .pDepthStencilState = &dss, .pColorBlendState = &cb,
                                         .pDynamicState = &ds, .layout = d->layout };
    VkShaderModule made[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
    VkResult r;
    uint32_t i;

    *out = VK_NULL_HANDLE;
    if (!vk.up)
        return fail(err, errlen, "the Vulkan driver is not up", VK_SUCCESS);
    if (d->mesh && (!vk.info.mesh || d->vs || d->tes))
        return fail(err, errlen, "mesh shaders: the card's driver has none, or a pipeline with a vertex stage as well", VK_SUCCESS);
    if (d->tes && (!d->tcs || !d->patch_points || !vk.info.features.tessellationShader ||
                   d->patch_points > vk.info.limits.maxTessellationPatchSize))
        return fail(err, errlen, "tessellation: the card has none, or not patches of so many control points", VK_SUCCESS);
    if (d->nattrs > AXM_MAX_VERTEX_ATTRS || d->nbindings > AXM_MAX_VERTEX_BUFFERS || d->ncolor > AXM_MAX_COLOR)
        return fail(err, errlen, "more vertex attributes, vertex buffers or colour attachments than this driver takes", VK_SUCCESS);
    for (i = 0; i < d->nbindings; i++) {
        bindings[i].binding = d->bindings[i].binding;
        bindings[i].stride = d->bindings[i].stride;
        bindings[i].inputRate = d->bindings[i].per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
        if (d->bindings[i].per_instance && d->bindings[i].divisor != 1) {
            divisors[div.vertexBindingDivisorCount].binding = d->bindings[i].binding;
            divisors[div.vertexBindingDivisorCount++].divisor = d->bindings[i].divisor;
        }
    }
    if (div.vertexBindingDivisorCount)
        vi.pNext = &div;
    for (i = 0; i < d->nattrs; i++) {
        attrs[i].location = d->attrs[i].location;
        attrs[i].binding = d->attrs[i].binding;
        attrs[i].format = d->attrs[i].format;
        attrs[i].offset = d->attrs[i].offset;
    }
    vi.vertexBindingDescriptionCount = d->nbindings;
    vi.vertexAttributeDescriptionCount = d->nattrs;
    for (i = 0; i < d->ncolor; i++) {
        const struct axm_blend *b = &d->blend[i];

        memset(&att[i], 0, sizeof(att[i]));
        att[i].blendEnable = b->enable;
        att[i].srcColorBlendFactor = b->src_rgb;
        att[i].dstColorBlendFactor = b->dst_rgb;
        att[i].colorBlendOp = b->op_rgb;
        att[i].srcAlphaBlendFactor = b->src_alpha;
        att[i].dstAlphaBlendFactor = b->dst_alpha;
        att[i].alphaBlendOp = b->op_alpha;
        att[i].colorWriteMask = b->write_mask;
    }

    {
        const struct { const uint32_t *spirv; size_t bytes; VkShaderStageFlagBits stage; const char *what; } parts[6] = {
            { d->mesh ? d->task : NULL, d->task_bytes, VK_SHADER_STAGE_TASK_BIT_EXT, "the task shader's SPIR-V was not taken" },
            { d->mesh, d->mesh_bytes, VK_SHADER_STAGE_MESH_BIT_EXT, "the mesh shader's SPIR-V was not taken" },
            { d->vs, d->vs_bytes, VK_SHADER_STAGE_VERTEX_BIT, "the vertex shader's SPIR-V was not taken" },
            { d->tes ? d->tcs : NULL, d->tcs_bytes, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, "the tessellation control shader's SPIR-V was not taken" },
            { d->tes, d->tes_bytes, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, "the tessellation evaluation shader's SPIR-V was not taken" },
            { d->fs, d->fs_bytes, VK_SHADER_STAGE_FRAGMENT_BIT, "the fragment shader's SPIR-V was not taken" },
        };

        nstages = 0;
        for (i = 0; i < 6; i++) {
            if (!parts[i].spirv)
                continue;
            if ((r = module(parts[i].spirv, parts[i].bytes, &made[nstages])) != VK_SUCCESS) {
                while (nstages)
                    vk.vkDestroyShaderModule(vk.dev, made[--nstages], NULL);
                return fail(err, errlen, parts[i].what, r);
            }
            stages[nstages].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[nstages].stage = parts[i].stage;
            stages[nstages].pName = "main";
            stages[nstages].module = made[nstages];
            stages[nstages].pSpecializationInfo = parts[i].stage == VK_SHADER_STAGE_MESH_BIT_EXT ? &mesh_local :
                                                  parts[i].stage == VK_SHADER_STAGE_TASK_BIT_EXT ? &task_local : NULL;
            nstages++;
        }
    }
    gpi.stageCount = nstages;
    r = note(vk.vkCreateGraphicsPipelines(vk.dev, vk.pipe_cache, 1, &gpi, NULL, out));
    while (nstages)
        vk.vkDestroyShaderModule(vk.dev, made[--nstages], NULL);
    if (r != VK_SUCCESS)
        return fail(err, errlen, "the shaders did not compile into a pipeline", r);
    return 0;
}

int axm_compute_pipeline_create(const uint32_t *spirv, size_t bytes, VkPipelineLayout layout, const uint32_t *spec_ids,
                                const uint32_t *local_size, bool simd_groups, VkPipeline *out, char *err, size_t errlen)
{
    VkSpecializationMapEntry entries[3];
    const VkSpecializationInfo spec = { .mapEntryCount = 3, .pMapEntries = entries, .dataSize = 3 * sizeof(uint32_t),
                                        .pData = local_size };
    VkComputePipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
                                       .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                  .stage = VK_SHADER_STAGE_COMPUTE_BIT, .pName = "main" } };
    VkShaderModule m = VK_NULL_HANDLE;
    VkResult r;

    *out = VK_NULL_HANDLE;
    if (err && errlen)
        err[0] = 0;
    if (!vk.up)
        return fail(err, errlen, "the Vulkan driver is not up", VK_SUCCESS);
    if (spec_ids && local_size) {
        for (uint32_t i = 0; i < 3; i++) {
            entries[i].constantID = spec_ids[i];
            entries[i].offset = i * (uint32_t)sizeof(uint32_t);
            entries[i].size = sizeof(uint32_t);
        }
        ci.stage.pSpecializationInfo = &spec;
    }
    if ((r = module(spirv, bytes, &m)) != VK_SUCCESS)
        return fail(err, errlen, "the kernel's SPIR-V was not taken", r);
    ci.stage.module = m;
    /* The threads of a SIMD group in step: 32 to a hardware thread (ARCXE_METAL_SIMD_GROUPS=0: as the card's
     * compiler sees fit, for measurement). */
    const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo simd = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = AXM_SIMD_GROUP_THREADS };
    {
        const char *e = getenv("ARCXE_METAL_SIMD_GROUPS");

        if (simd_groups && vk.info.simd_groups && !(e && e[0] == '0'))
            ci.stage.pNext = &simd;
    }
    r = note(vk.vkCreateComputePipelines(vk.dev, vk.pipe_cache, 1, &ci, NULL, out));
    if (r != VK_SUCCESS && ci.stage.pNext) {
        /* (it does not compile for 32 in step: better a kernel whose SIMD groups may be split than none; the caller
         * is told, and says so) */
        ci.stage.pNext = NULL;
        r = note(vk.vkCreateComputePipelines(vk.dev, vk.pipe_cache, 1, &ci, NULL, out));
        if (r == VK_SUCCESS && err && errlen)
            snprintf(err, errlen, "split");
    }
    vk.vkDestroyShaderModule(vk.dev, m, NULL);
    if (r != VK_SUCCESS)
        return fail(err, errlen, "the kernel did not compile into a pipeline", r);
    return 0;
}

void axm_pipeline_destroy(VkPipeline pipeline)
{
    if (pipeline)
        vk.vkDestroyPipeline(vk.dev, pipeline, NULL);
}
