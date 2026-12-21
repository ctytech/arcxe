/* SPDX-License-Identifier: MIT */
/*
 * The Vulkan side of ArcXe's Metal driver: Mesa's Intel driver (ANV, libvulkan_intel.dylib) loaded without a
 * Vulkan loader, one instance and one device per process, and the operations the Metal objects are made of.
 * Plain C; the Objective-C classes call nothing of Vulkan but through this.
 *
 * Two decisions run through all of it, both for simplicity over speed:
 *   - Every image is kept in VK_IMAGE_LAYOUT_GENERAL from the moment it is made. Nothing follows layouts, so two
 *     command buffers may be recorded and committed in any order, and a texture may be an attachment in one pass
 *     and sampled in the next without bookkeeping.
 *   - In return, every pass, copy and dispatch begins with a barrier over everything (axm_cmd_barrier), which
 *     makes what earlier commands wrote visible to what follows: Metal promises that order, Vulkan asks to be told.
 */
#ifndef AXM_VK_H
#define AXM_VK_H

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct axm_vk_info {
    char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    uint32_t vendor_id, device_id, api_version, driver_version;
    uint64_t device_bytes;          /* memory on the card, all heaps */
    uint64_t host_bytes;            /* system memory the driver may give out */
    uint64_t max_buffer_bytes;      /* the largest buffer the CPU can see */
    VkPhysicalDeviceLimits limits;
    VkPhysicalDeviceFeatures features;      /* what the device was made with */
    VkPhysicalDeviceVulkan11Features f11;
    VkPhysicalDeviceVulkan12Features f12;
    VkPhysicalDeviceVulkan13Features f13;
    VkPhysicalDeviceVulkan14Features f14;
    bool host_pointers;             /* VK_EXT_external_memory_host: a buffer on a program's own pages */
    uint64_t host_pointer_align;
    bool sample_locations;          /* VK_EXT_sample_locations, with the switch for it in the encoder's hands */
    bool raster_order;              /* VK_EXT_fragment_shader_interlock, per pixel: Metal's raster order groups */
    uint32_t sample_location_bits;  /* how finely a sample can be placed in a pixel: 2^bits steps each way */
    uint32_t sample_location_counts;    /* the sample counts whose places can be chosen, a bit each */
    uint32_t heap_textures, heap_samplers;  /* how many of each one set may hold that is written while it is bound */
    bool simd_groups;               /* the card can be told how many threads of a kernel run in step, and 32 is one
                                     * of the numbers (Metal's threadExecutionWidth is promised with it) */
    /* VK_KHR_acceleration_structure and VK_KHR_ray_query: acceleration structures, and functions that send rays
     * into them (AXMAccel.m) */
    bool rays;
    /* VK_EXT_mesh_shader: mesh and task stages (axm_mesh.h), and how much one mesh threadgroup may give: vertices,
     * primitives, bytes of both together, bytes of memory its threads share, and the bytes of a task's payload */
    bool mesh;
    uint32_t mesh_vertices, mesh_primitives, mesh_output_bytes, mesh_shared_bytes, mesh_payload_bytes, mesh_threads, task_threads;
    bool stencil_export;            /* VK_EXT_shader_stencil_export: a fragment shader may give the stencil reference
                                     * (the driver's own pass for Metal's stencil resolve by the depth's sample) */
};

/* Brings the driver up for this process, once. 0, or -1 with the reason in err. */
int  axm_vk_up(const char *driver_path, char *err, size_t errlen);
bool axm_vk_is_up(void);
bool axm_vk_lost(void);             /* the device was lost (a job that never ended, a fault): nothing works any more */
const struct axm_vk_info *axm_vk_info(void);
uint64_t axm_vk_allocated(void);    /* bytes of device memory this process holds */
const char *axm_vk_result(VkResult r);

/* The driver's error log (AXMDevice.m), always to the system log. Declared here and not in AXMDriver.h with its kin,
 * so that the driver's C files (axm_vk.c, axm_pipe.c) have this one declaration too and their formats are checked. */
void axm_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* What the card can do with a format, and whether an image of this kind can be made at all. */
void axm_vk_format(VkFormat format, VkFormatProperties *p);
bool axm_vk_image_ok(VkFormat format, VkImageType type, VkImageUsageFlags usage, VkImageCreateFlags flags, uint32_t samples,
                     VkImageFormatProperties *p);

/* --- buffers: memory the CPU can see (mapped), or private device-local VRAM (map == NULL) ------------------- */
struct axm_buffer {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *map;
    uint64_t size, alloc;
    uint64_t setup;                 /* pending/submitted zero-fill setup batch number for private buffers */
    bool host;                      /* the memory is the program's own (axm_buffer_wrap): not this driver's to free */
    bool heap;                      /* the memory is a heap's (axm_buffer_create_in): not this buffer's to free */
    bool priv;                      /* device-local VRAM buffer, not CPU-mapped */
};
int  axm_buffer_create(struct axm_buffer *b, uint64_t size);
int  axm_buffer_create_private(struct axm_buffer *b, uint64_t size);
/* Where the buffer lies as the card sees it (Metal's gpuAddress): what a shader is handed for a buffer that an
 * argument buffer names. 0 if the driver gives buffers no address. */
uint64_t axm_buffer_address(const struct axm_buffer *b);
int  axm_buffer_wrap(struct axm_buffer *b, void *pointer, uint64_t size);   /* page-aligned memory of the program's */
void axm_buffer_destroy(struct axm_buffer *b);

/* --- a heap's memory: one allocation that buffers and images are placed in ----------------------------------- */
struct axm_memory {
    VkDeviceMemory mem;
    void *map;                      /* if the CPU can see it, else NULL */
    uint64_t size;
    uint32_t type;                  /* its memory type: what is placed in it must allow that type */
};
int  axm_memory_create(struct axm_memory *m, uint64_t size, bool cpu_visible);
void axm_memory_destroy(struct axm_memory *m);
/* What a buffer or an image needs of a heap: bytes, and the alignment of its place. 0, or -1. */
int  axm_buffer_needs(uint64_t size, uint64_t *bytes, uint64_t *align);
int  axm_buffer_create_in(struct axm_buffer *b, uint64_t size, const struct axm_memory *m, uint64_t offset);

/* --- images -------------------------------------------------------------------------------------------------- */
struct axm_image_desc {
    VkImageType type;
    VkFormat format;
    uint32_t width, height, depth, levels, layers, samples;
    VkImageUsageFlags usage;
    VkImageCreateFlags flags;
    VkImageAspectFlags aspects;     /* every aspect the format has */
    bool placed;                    /* in a heap, at a place the program named: what lies there is the program's
                                     * (another texture may be meant to lie on it), so the image is not cleared */
    bool scanout;                   /* made the way a display plane reads a picture (rows one after the other, no
                                     * compression), in memory of its own whose address on the card can be asked
                                     * for: the kext's display pipe can then show it where it is (axm_pipe.h) */
};
struct axm_image {
    VkImage img;
    VkDeviceMemory mem;
    struct axm_image_desc d;
    uint64_t alloc;
    bool heap;                      /* the memory is a heap's: not this image's to free */
    uint64_t setup;                 /* the number of the command buffer that sets it up (axm_vk.c, run_soon) */
    uint64_t scan_address;          /* d.scanout: the card's address of the first pixel in this process's address
                                     * space, and the bytes of a row; 0: not known, the image is like any other */
    uint32_t scan_row;
};
/* Could an image be made with `scanout` at all, and would the card take one of this format and use? */
bool axm_vk_scanout_possible(void);
bool axm_vk_image_ok_linear(VkFormat format, VkImageType type, VkImageUsageFlags usage, VkImageCreateFlags flags);
/* Makes the image, gives it memory on the card, puts it into VK_IMAGE_LAYOUT_GENERAL and clears it to zeroes (a
 * command buffer of its own, handed to the card and not waited for: the queue runs it before every command buffer
 * that names the image, and axm_image_destroy waits for it). Why zeroes: Metal does not say what a new texture holds, and Apple's
 * device hands out memory that is zero unless the process itself just let go of it; the card's driver hands a
 * process its own freed memory as it was. Apple's frameworks read texels they never wrote and count on the first
 * (Metal Performance Shaders' local contrast normalization gave other numbers in the last row from run to run).
 * Not cleared: a format in blocks (the card clears none), and an image placed in a heap by the program.
 * ARCXE_METAL_ZERO_TEXTURES=0 leaves every image as its memory was, for measurement. */
int  axm_image_create(struct axm_image *i, const struct axm_image_desc *d, char *err, size_t errlen);
void axm_image_destroy(struct axm_image *i);
/* The same in a heap's memory at `offset` (the image does not own the memory then). */
int  axm_image_needs(const struct axm_image_desc *d, uint64_t *bytes, uint64_t *align);
int  axm_image_create_in(struct axm_image *i, const struct axm_image_desc *d, const struct axm_memory *m, uint64_t offset,
                         char *err, size_t errlen);
int  axm_view_create(VkImage img, VkImageViewType type, VkFormat format, VkImageAspectFlags aspects, uint32_t base_level,
                     uint32_t levels, uint32_t base_layer, uint32_t layers, const VkComponentMapping *swizzle, VkImageView *view);
void axm_view_destroy(VkImageView view);

/* --- texel buffers: a range of a buffer's bytes that a function reads (or writes) as texels of a format ------ */
/* Metal's texture buffer. Nothing is copied: the view is of the buffer's own memory, so what the CPU or the card
 * writes into the buffer is what a function reads through the view. `offset` must be a multiple of the card's
 * minTexelBufferOffsetAlignment and the format one the card takes for it (bufferFeatures of axm_vk_format). */
int  axm_texel_view_create(VkBuffer buf, VkFormat format, uint64_t offset, uint64_t bytes, VkBufferView *view);
void axm_texel_view_destroy(VkBufferView view);

int  axm_sampler_create(const VkSamplerCreateInfo *ci, VkSampler *sampler);
void axm_sampler_destroy(VkSampler sampler);

/* --- descriptor set layouts and pipeline layouts ------------------------------------------------------------- */
struct axm_set_binding {
    uint32_t binding;
    VkDescriptorType type;
    uint32_t count;                 /* 1; more for an array of textures as one argument */
};
int  axm_set_layout_create(const struct axm_set_binding *b, uint32_t n, VkShaderStageFlags stages, VkDescriptorSetLayout *out);
void axm_set_layout_destroy(VkDescriptorSetLayout layout);
/* push_bytes > 0: a push-constant range of that size at push_offset, for push_stages */
int  axm_pipeline_layout_create(const VkDescriptorSetLayout *sets, uint32_t nsets, uint32_t push_offset, uint32_t push_bytes,
                                VkShaderStageFlags push_stages, VkPipelineLayout *out);
void axm_pipeline_layout_destroy(VkPipelineLayout layout);

/* --- the heap of all textures and samplers ------------------------------------------------------------------- */
/*
 * What an argument buffer holds of a texture or a sampler is a number, and the shaders the translator makes of a
 * function with an argument buffer reach the thing through that number: an index into one array of all the
 * process's sampled textures (set AXM_HEAP_SET, binding 0), one of all its written textures (binding 2) and one of
 * all its samplers (binding 1). The three arrays are one descriptor set of the device's, made when the first
 * function needs it, written whenever a texture or a sampler comes or goes (while command buffers that use the set
 * are under way: "update after bind"), and bound beside the sets of a draw's or a dispatch's own arguments.
 */
#define AXM_HEAP_SET            2
#define AXM_HEAP_TEXTURES       131072      /* (the translator masks a texture's number to 17 bits) */
#define AXM_HEAP_SAMPLERS       2048        /* (and a sampler's to 11) */
/* Whether the card's driver has what the heap needs (asked when the device is made). */
bool axm_heap_possible(void);
/* The set's layout, for a pipeline layout; VK_NULL_HANDLE if the heap cannot be made. Made once. */
VkDescriptorSetLayout axm_heap_layout(void);
VkDescriptorSet axm_heap_set(void);
bool axm_heap_made(void);
/* A slot's texture as shaders read it and as they write it (either may be VK_NULL_HANDLE: then that array's slot
 * is left as it is), and a slot's sampler. Nothing happens before the heap is made: who makes it writes what is
 * alive then (AXMDevice axmHeapLayout). */
void axm_heap_write_texture(uint32_t slot, VkImageView sampled, VkImageView storage);
void axm_heap_write_sampler(uint32_t slot, VkSampler sampler);
/* A layout of no bindings: the place of a set that a pipeline has not (a render pipeline without a fragment
 * function still counts its sets up to the heap's). */
VkDescriptorSetLayout axm_empty_layout(void);

/* --- command buffers: one pool each, so that two can be recorded on two threads ------------------------------ */
#define AXM_MAX_VIEWPORTS 16
struct axm_cmd {
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    bool recording, submitted, rendering;
    bool done;                      /* submitted, and waited for with success: the card is done with it */
    bool dead;                      /* something failed on the way: its parts are not kept for another (axm_cmd_free) */
    VkDescriptorPool *pools;        /* the descriptor sets of this command buffer's draws and dispatches */
    uint32_t npools, cpools;
    VkQueryPool *queries;           /* the visibility results of its passes */
    uint32_t nqueries;
    VkCommandBuffer pre;            /* its prelude, if it has one: commands the card runs before everything in cb */
    VkCommandBuffer spare_pre;      /* a prelude's command buffer that came with the pool, not yet begun */
    bool pre_recording;
    /* the viewports and scissors of the pass that is being recorded (axm_cmd_viewports) */
    uint32_t nvp, nsc, area_w, area_h;
    VkViewport vp[AXM_MAX_VIEWPORTS];
    VkRect2D sc[AXM_MAX_VIEWPORTS];
    /* render-only depth/stencil image temporarily transitioned to DEPTH_STENCIL_ATTACHMENT_OPTIMAL for full HiZ */
    VkImage ds_opt_img;
    VkImageAspectFlags ds_opt_aspects;
    bool ds_opt_store;
};
int  axm_cmd_begin(struct axm_cmd *c);
/*
 * The prelude: a copy of a buffer into an image that the card is to run before everything the command buffer
 * holds, whenever it is asked for while the command buffer is being recorded, also in the middle of a pass. It is
 * how the pages of an IOSurface come into the image of a texture on it: when the command buffer is handed to the
 * card, not when the texture is named (AXMCommands.m, axmIn:). false if there is no command buffer for it.
 */
bool axm_cmd_pre_copy_buffer_to_image(struct axm_cmd *c, VkBuffer buf, VkImage img, const VkBufferImageCopy *r);
VkResult axm_cmd_submit(struct axm_cmd *c);                     /* ends the recording and hands it to the queue */
VkResult axm_cmd_wait(struct axm_cmd *c, uint64_t timeout_ns);  /* VK_SUCCESS, VK_TIMEOUT or an error */
void axm_cmd_free(struct axm_cmd *c);
/* A set of this layout that lives as long as the command buffer; VK_NULL_HANDLE if there is none to be had. */
VkDescriptorSet axm_cmd_alloc_set(struct axm_cmd *c, VkDescriptorSetLayout layout);
void axm_update_sets(uint32_t n, const VkWriteDescriptorSet *writes);
void axm_cmd_bind_sets(struct axm_cmd *c, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t first, uint32_t n,
                       const VkDescriptorSet *sets);
/* One set, with the offsets of its buffers that take theirs at the bind (in the order of their bindings). */
void axm_cmd_bind_set_at(struct axm_cmd *c, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t number, VkDescriptorSet set,
                         uint32_t noffsets, const uint32_t *offsets);

/* What earlier commands wrote is visible to what follows. */
void axm_cmd_barrier(struct axm_cmd *c);
/*
 * The same inside a render pass, for what the pass's own draws wrote: its attachments, and textures and buffers its
 * fragments wrote. A fragment of a later draw may then read the pixel an earlier draw of the pass left, through a
 * texture that is the pass's attachment (Metal's memory barrier for render targets). false if the card's driver
 * lets nothing be said inside a pass (Vulkan's dynamicRenderingLocalRead): nothing is done then.
 */
bool axm_cmd_barrier_in_pass(struct axm_cmd *c);

/* --- render passes ------------------------------------------------------------------------------------------- */
#define AXM_MAX_COLOR 8
struct axm_attachment {
    VkImageView view;               /* VK_NULL_HANDLE: this index is not used */
    VkImageView resolve;            /* where the samples are resolved to at the end, or VK_NULL_HANDLE */
    VkImage image;                  /* backing image (used for render-only depth/stencil optimal layout) */
    VkImageAspectFlags aspects;     /* aspects of `image` */
    VkResolveModeFlagBits resolve_mode;
    VkAttachmentLoadOp load;
    VkAttachmentStoreOp store;
    VkClearValue clear;
    bool opt_layout;                /* true: depth/stencil image is never sampled; use DEPTH_STENCIL_ATTACHMENT_OPTIMAL */
};
struct axm_rendering {
    uint32_t width, height, layers;
    uint32_t ncolor;
    struct axm_attachment color[AXM_MAX_COLOR];
    struct axm_attachment depth, stencil;
};
void axm_cmd_begin_rendering(struct axm_cmd *c, const struct axm_rendering *r);
void axm_cmd_end_rendering(struct axm_cmd *c);

/* Where the samples of a pixel lie, for the passes that say so (Metal's programmable sample positions): given
 * before a pass's first draw, in Metal's terms (0 to 1 from the pixel's top left); count 0: the standard places. */
void axm_cmd_sample_positions(struct axm_cmd *c, uint32_t count, const float (*xy)[2]);

/* Visibility results (occlusion queries): a pool of `count` queries that lives as long as the command buffer and
 * is reset here (not inside a pass); a query counts the samples that pass between its begin and its end, and its
 * result is copied into a buffer as 64 bits when the pass has ended. */
VkQueryPool axm_cmd_query_pool(struct axm_cmd *c, uint32_t count);
void axm_cmd_begin_query(struct axm_cmd *c, VkQueryPool pool, uint32_t query, bool counting);
void axm_cmd_end_query(struct axm_cmd *c, VkQueryPool pool, uint32_t query);
void axm_cmd_copy_query(struct axm_cmd *c, VkQueryPool pool, uint32_t query, VkBuffer buffer, uint64_t offset);

/* The state a pipeline of this driver leaves to the encoder (all of it dynamic in Vulkan 1.3). */
/* Metal's viewport: origin at the top left, y down in the picture, y up in clip space */
void axm_cmd_viewport(struct axm_cmd *c, double x, double y, double w, double h, double znear, double zfar);
void axm_cmd_scissor(struct axm_cmd *c, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
/* Several: a vertex function names the one a primitive goes to ([[viewport_array_index]]). v: n times x, y,
 * width, height, near, far, as Metal has them; r: n times x, y, width, height. More than AXM_MAX_VIEWPORTS, or
 * than the card has, are not taken. */
void axm_cmd_viewports(struct axm_cmd *c, uint32_t n, const double (*v)[6]);
void axm_cmd_scissors(struct axm_cmd *c, uint32_t n, const uint32_t (*r)[4]);
void axm_cmd_cull(struct axm_cmd *c, VkCullModeFlags cull, VkFrontFace front);
void axm_cmd_depth(struct axm_cmd *c, bool test, bool write, VkCompareOp op);
struct axm_stencil_face {
    VkStencilOp fail, depth_fail, pass;
    VkCompareOp compare;
    uint32_t read_mask, write_mask;
};
void axm_cmd_stencil(struct axm_cmd *c, bool enable, const struct axm_stencil_face *front, const struct axm_stencil_face *back);
void axm_cmd_stencil_reference(struct axm_cmd *c, uint32_t front, uint32_t back);
void axm_cmd_depth_bias(struct axm_cmd *c, bool enable, float constant, float slope, float clamp);
void axm_cmd_blend_constants(struct axm_cmd *c, const float rgba[4]);

void axm_cmd_bind_pipeline(struct axm_cmd *c, VkPipelineBindPoint point, VkPipeline pipeline);
void axm_cmd_bind_vertex_buffer(struct axm_cmd *c, uint32_t binding, VkBuffer buffer, uint64_t offset);
void axm_cmd_bind_vertex_buffer_stride(struct axm_cmd *c, uint32_t binding, VkBuffer buffer, uint64_t offset, uint64_t stride);
void axm_cmd_bind_index_buffer(struct axm_cmd *c, VkBuffer buffer, uint64_t offset, VkIndexType type);
void axm_cmd_draw(struct axm_cmd *c, uint32_t vertex_count, uint32_t instance_count, uint32_t first_vertex,
                  uint32_t first_instance);
void axm_cmd_draw_indexed(struct axm_cmd *c, uint32_t index_count, uint32_t instance_count, uint32_t first_index,
                          int32_t vertex_offset, uint32_t first_instance);
void axm_cmd_draw_indirect(struct axm_cmd *c, VkBuffer buffer, uint64_t offset, bool indexed);
/* threadgroups of a mesh pipeline's first stage (its task stage if it has one): a grid of them, or the grid's three
 * numbers from a buffer */
void axm_cmd_draw_mesh(struct axm_cmd *c, uint32_t x, uint32_t y, uint32_t z);
void axm_cmd_draw_mesh_indirect(struct axm_cmd *c, VkBuffer buffer, uint64_t offset);

/* --- acceleration structures (AXMAccel.m) -------------------------------------------------------------------- */

/* One on the card: Vulkan's object, the memory it lies in, and its address (what an instance names it by). */
struct axm_accel {
    VkAccelerationStructureKHR as;
    struct axm_buffer storage;
    uint64_t address, size;
    bool top;                       /* of instances (else of triangles or boxes) */
};
/* What one is built of. A geometry of triangles or of bounding boxes: where its data lies on the card. */
struct axm_accel_geometry {
    bool boxes, opaque;
    uint64_t data, stride;          /* the vertices, or the boxes (two corners of three floats each) */
    VkFormat vertex_format;
    uint32_t max_vertex;
    uint64_t indices;               /* 0: none */
    uint32_t index_bytes;           /* 2 or 4 */
    uint64_t transform;             /* 0: none; else a matrix of three rows of four floats */
    uint32_t count;                 /* triangles, or boxes */
};
struct axm_accel_build {
    bool top;
    uint32_t ngeometry;             /* (not top) */
    const struct axm_accel_geometry *geometry;
    uint64_t instances;             /* (top) where Vulkan's instance records lie, 64 bytes each */
    uint32_t instance_count;
    bool refit;                     /* built so that it can be refitted; or, in a build command, a refit */
    bool fast_build;
};
/* How large one built of this will be at most, and how much scratch a build and a refit want. 0, or -1. */
int  axm_accel_sizes(const struct axm_accel_build *b, uint64_t *size, uint64_t *build_scratch, uint64_t *refit_scratch);
int  axm_accel_create(struct axm_accel *a, uint64_t size);
void axm_accel_destroy(struct axm_accel *a);
/* Builds dst (from: NULL; or what is refitted into dst, which may be dst itself). */
void axm_cmd_accel_build(struct axm_cmd *c, const struct axm_accel_build *b, const struct axm_accel *dst, const struct axm_accel *from,
                         uint64_t scratch);
void axm_cmd_accel_copy(struct axm_cmd *c, const struct axm_accel *from, const struct axm_accel *to, bool compact);
/* How large a compacted copy of one would be, written as a number of 32 or 64 bits into a buffer. false if the
 * card gave no query for it. */
bool axm_cmd_accel_compacted_size(struct axm_cmd *c, const struct axm_accel *a, VkBuffer buffer, uint64_t offset, bool wide);

/* --- compute ------------------------------------------------------------------------------------------------- */
void axm_cmd_push_constants(struct axm_cmd *c, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset,
                            uint32_t bytes, const void *data);
void axm_cmd_dispatch(struct axm_cmd *c, uint32_t x, uint32_t y, uint32_t z);
void axm_cmd_dispatch_indirect(struct axm_cmd *c, VkBuffer buffer, uint64_t offset);

/* --- copies -------------------------------------------------------------------------------------------------- */
void axm_cmd_copy_buffer(struct axm_cmd *c, VkBuffer src, uint64_t src_offset, VkBuffer dst, uint64_t dst_offset, uint64_t size);
void axm_cmd_fill_buffer(struct axm_cmd *c, VkBuffer buffer, uint64_t offset, uint64_t size, uint32_t value);
void axm_cmd_copy_image_to_buffer(struct axm_cmd *c, VkImage img, VkBuffer buf, const VkBufferImageCopy *r);
void axm_cmd_copy_buffer_to_image(struct axm_cmd *c, VkBuffer buf, VkImage img, const VkBufferImageCopy *r);
void axm_cmd_copy_image(struct axm_cmd *c, VkImage src, VkImage dst, const VkImageCopy *r);
void axm_cmd_blit_image(struct axm_cmd *c, VkImage src, VkImage dst, const VkImageBlit *r, VkFilter filter);

/* --- pipelines ----------------------------------------------------------------------------------------------- */
#define AXM_MAX_VERTEX_ATTRS    31
#define AXM_MAX_VERTEX_BUFFERS  31
struct axm_blend {
    bool enable;                    /* else the source replaces what is there */
    VkBlendFactor src_rgb, dst_rgb, src_alpha, dst_alpha;
    VkBlendOp op_rgb, op_alpha;
    uint32_t write_mask;            /* VkColorComponentFlags */
};
struct axm_render_pipeline_desc {
    const uint32_t *vs, *fs;        /* SPIR-V; fs may be NULL: nothing is shaded, only depth and stencil written */
    size_t vs_bytes, fs_bytes;
    /* Tessellation (axm_tess.h): the control and the evaluation stage between the two, and how many control points
     * a patch has. tes NULL: none; the topology is then the draw's, else it is patches. */
    const uint32_t *tcs, *tes;
    size_t tcs_bytes, tes_bytes;
    uint32_t patch_points;
    /* Mesh shaders (axm_mesh.h): the mesh stage in the vertex stage's place (then vs is NULL and nothing is read
     * from vertex buffers), and the task stage before it if the pipeline has an object function. Each stage's
     * threadgroup size, which Metal gives with the draw, is the module's three specialization constants 0 to 2. */
    const uint32_t *mesh, *task;
    size_t mesh_bytes, task_bytes;
    uint32_t mesh_local[3], task_local[3];
    VkPipelineLayout layout;
    uint32_t ncolor;
    VkFormat color_formats[AXM_MAX_COLOR];
    struct axm_blend blend[AXM_MAX_COLOR];
    VkFormat depth_format, stencil_format;
    uint32_t samples;
    bool alpha_to_coverage, alpha_to_one, raster_discard;
    VkPrimitiveTopology topology;
    VkPolygonMode polygon_mode;
    bool depth_clamp;
    uint32_t nattrs, nbindings;
    struct { uint32_t location, binding, offset; VkFormat format; } attrs[AXM_MAX_VERTEX_ATTRS];
    struct { uint32_t binding, stride; bool per_instance; uint32_t divisor; } bindings[AXM_MAX_VERTEX_BUFFERS];
};
int  axm_render_pipeline_create(const struct axm_render_pipeline_desc *d, VkPipeline *out, char *err, size_t errlen);
#ifndef AXM_SIMD_GROUP_THREADS
#define AXM_SIMD_GROUP_THREADS 32       /* (also in axm_spirv.h: the threads of a SIMD group, Metal's threadExecutionWidth) */
#endif
/* local_size: the threadgroup's size, given to the module through three specialization constants (spec_ids);
 * NULL if the module has none. simd_groups: the kernel counts on the threads of a SIMD group running in step
 * (axm_spirv.h, axm_spv_simd_groups): the card is told to run AXM_SIMD_GROUP_THREADS of them to a hardware thread,
 * if it can; if the kernel does not compile so, it is compiled as the card sees fit, and err then holds "split"
 * though 0 is returned. */
int  axm_compute_pipeline_create(const uint32_t *spirv, size_t bytes, VkPipelineLayout layout, const uint32_t *spec_ids,
                                 const uint32_t *local_size, bool simd_groups, VkPipeline *out, char *err, size_t errlen);
void axm_pipeline_destroy(VkPipeline pipeline);

#endif
