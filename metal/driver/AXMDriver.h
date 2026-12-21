/* SPDX-License-Identifier: MIT */
/*
 * ArcXe's Metal driver: the classes a Metal program talks to, on Mesa's Vulkan driver (axm_vk.h). Written for
 * this project; nothing is taken from another driver.
 *
 * What Metal asks of a driver (read from Metal.framework of macOS 26.6.1, docs/HOW-IT-WORKS.md section 8): the
 * device class must be a subclass of Metal's own _MTLDevice and have initWithAcceleratorPort:. _MTLDevice brings
 * the device's queues, the table of limits (initLimits, by featureProfile) and the way from Metal source to a
 * library of AIR (newLibraryWithSource: asks Apple's compiler service). Everything that touches the card is
 * this driver's: queues, command buffers, encoders, buffers, textures, samplers, libraries of SPIR-V, pipelines.
 *
 * Libraries and functions are Metal's own objects too (_MTLDevice makes them, however a library comes: from
 * source, from a .metallib, specialized with function constants, stitched); what the driver keeps of a function
 * hangs beside it (AXMShader). The other classes are plain objects that answer the public protocols. A method of a
 * protocol that this driver does not have answers nil or zero and says so once in the log (AXMObject).
 *
 *   AXMDevice.m     the device, what it says of itself, and what makes the other objects
 *   AXMResources.m  buffers, textures and their views (on a buffer's memory and on an IOSurface too), heaps,
 *                   samplers, depth-stencil states
 *   AXMLibrary.m    shaders (a function's LLVM assembly and the SPIR-V modules made of it, with the translator's
 *                   reflection and the table of a stage's set), what a pipeline says of its arguments, render and
 *                   compute pipeline states
 *   AXMCommands.m   queues, command buffers, and the render, compute and blit encoders
 *   AXMArgument.m   argument buffers: the numbers textures and samplers go by, the heap of all of them, the layout
 *                   of an argument buffer and the encoder that writes one
 *   AXMIndirect.m   indirect command buffers, as far as the processor fills them
 *   AXMAccel.m      ray tracing: acceleration structures and the encoder that builds them
 *   AXMFunctions.m  function handles and visible function tables
 *   AXMArchive.m    binary archives
 *   axm_formats.h, axm_spirv.h, axm_bind.h, axm_heap.h, axm_argbuf.h   the tables, in plain C (the host tests run them)
 *   axm_tess.h, axm_mesh.h   the stages the driver makes itself, as SPIR-V: the two before a tessellation
 *                   evaluation stage, and a mesh or task stage out of a kernel (plain C too)
 *   axm_translate.m the way from a function's bitcode to SPIR-V; axm_vk.c the Vulkan side
 *   shaders/        the driver's own shaders (one kernel), as SPIR-V in axm_shaders_spv.h
 */
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>

#include <time.h>
#include "axm_vk.h"
#include "axm_surface.h"
#include "axm_formats.h"
#include "axm_bind.h"
#include "axm_heap.h"
#include "axm_argbuf.h"
#include "axm_events.h"
#include "axm_tess.h"
#include "axm_mesh.h"

/* Metal's own base class of every device (Metal.framework exports it; it has no public header). */
@interface _MTLDevice : NSObject <MTLDevice>
- (instancetype)init;
@end

void axm_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));       /* when ARCXE_METAL_LOG=1 */
bool axm_tracing(void);                                                         /* ARCXE_METAL_TRACE=1 */
void axm_trace_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* A line per pass, draw, dispatch, copy. What the line says is worked out only when it is wanted: a draw's line
 * names its functions, and asking them for their names at every draw costs more than the draw's own commands. */
#define axm_trace(...) do { if (__builtin_expect(axm_tracing(), 0)) axm_trace_line(__VA_ARGS__); } while (0)
/* axm_error, always to the system log: in axm_vk.h, which the C files include too */
/*
 * Is a pipeline state whose function this driver could not translate or compile answered with a state that draws
 * nothing, instead of with nil and an error? Yes in a program that is on the list (the gate says so in the
 * environment: ARCXE_METAL_LENIENT), no in WindowServer, in a program that asked by ARCXE_METAL=1 and wherever
 * ARCXE_METAL_LENIENT=0 says so. AXMLibrary.m has why.
 */
bool axm_lenient(void);
/* an error a program makes again and again (a draw without a pipeline): said once per place */
#define axm_error_once(...) do { static _Atomic int said_; if (!said_) { said_ = 1; axm_error(__VA_ARGS__); } } while (0)
NSError *axm_nserror(NSString *domain, NSInteger code, NSString *fmt, ...) NS_FORMAT_FUNCTION(3, 4);

extern NSString *const AXMErrorDomain;

/*
 * Counts of what the driver did, for the tests and for whoever asks what a frame cost (-[AXMDevice axmStatistics],
 * a dictionary by these names; not public, and only this driver's device has it).
 */
enum axm_stat {
    AXM_STAT_SURFACE_IN,            /* a surface's contents copied into a texture's image */
    AXM_STAT_SURFACE_IN_SKIPPED,    /* ... not copied, because the surface's seed had not moved */
    AXM_STAT_SURFACE_IN_CPU,        /* of the copies: through the CPU (a surface whose pages the card has not) */
    AXM_STAT_SURFACE_OUT,           /* a texture's image copied into its surface */
    AXM_STAT_SURFACE_OUT_SKIPPED,   /* ... not copied: the display pipe shows the frame from the image (axm_pipe.h) */
    AXM_STAT_STORE_HIT,             /* a translated shader taken from the store on disk */
    AXM_STAT_STORE_MISS,            /* ... not there: translated */
    AXM_STAT_STORE_BAD,             /* ... there and not usable (damaged, another's file): translated, and written anew */
    AXM_STAT_STORE_WRITTEN,
    AXM_STAT_TRANSLATED,            /* translations run */
    AXM_STAT_DRAWS,
    AXM_STAT_SETS,                  /* descriptor sets written */
    AXM_STAT_COMMAND_BUFFERS,
    AXM_STAT_NS_DRAW,               /* nanoseconds: making a draw ready (pipeline, vertex buffers, sets), the sets included */
    AXM_STAT_NS_SETS,               /* ... of which: writing descriptor sets (dispatches' sets too) */
    AXM_STAT_NS_COMMIT,             /* ... in commit: the last commands, the hand-over to the card */
    /* Pipeline states asked for (render and compute, by any of the device's methods) and answered, made or refused.
     * The difference is how many are being made now: Core Animation makes the one a layer needs on a thread of its
     * own and draws the layer another way meanwhile (HOW-IT-WORKS section 9), and a test that compares two frames of
     * a tree waits until none is being made. */
    AXM_STAT_PIPELINES_BEGUN,
    AXM_STAT_PIPELINES_DONE,
    AXM_STAT_COUNT
};
void axm_stat(enum axm_stat what, uint64_t n);

/* The three times are taken only when asked for (ARCXE_METAL_TIMES=1 in the environment when the driver is loaded):
 * two readings of the clock around every draw and every set are a millisecond of a frame of some thousand draws. */
extern bool axm_stat_times;
static inline uint64_t axm_stat_t0(void)
{
    return axm_stat_times ? clock_gettime_nsec_np(CLOCK_UPTIME_RAW) : 0;
}
static inline void axm_stat_ns(enum axm_stat what, uint64_t t0)
{
    if (axm_stat_times)
        axm_stat(what, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
}

/* What a method this driver does not have does: says so once per selector, and answers nil or zero. */
@interface AXMObject : NSObject
/* A number of its own for each object (not public: Metal's own base classes have it, and Apple's frameworks ask
 * command buffers and encoders for it to tell them apart in their traces). */
- (uint64_t)globalTraceObjectID;
/* (not public: whether the object holds protected content; Core Image and Metal Performance Shaders ask it of
 * command buffers and of heaps. Nothing here does.) */
- (NSUInteger)protectionOptions;
- (void)setProtectionOptions:(NSUInteger)options;
@end
NSMethodSignature *axm_signature(Class cls, SEL sel);
void axm_absent(id object, NSInvocation *inv);

@class AXMDevice, AXMCommandQueue, AXMCommandBuffer, AXMBuffer, AXMTexture, AXMTexelBuffer, AXMSamplerState, AXMShader, AXMModule, AXMHeap;
@class AXMAccelerationStructure;

/*
 * Metal's private protocol of a device. MTLAddDevice, which puts a new device on Metal's list, asserts that the
 * device conforms to it. It is named here and nothing more: at run time the name stands for Metal's own protocol,
 * which was registered first. _MTLDevice has most of its methods; one that neither it nor this driver has is
 * answered like any other absent method.
 */
@protocol MTLDeviceSPI <MTLDevice>
@end

@interface AXMDevice : _MTLDevice <MTLDevice, MTLDeviceSPI>
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
/* What a slot the program left empty is given, so that the card is never handed nothing: kept for the device's life. */
- (AXMBuffer *)axmNoBuffer;
- (AXMTexture *)axmNoTextureOfDim:(uint8_t)dim arrayed:(bool)arrayed multisampled:(bool)ms storage:(bool)storage;
- (AXMSamplerState *)axmNoSampler;
/* (a texture buffer of 16 texels of zero that a function reads as `comp`, AXM_COMP_*) */
- (AXMTexelBuffer *)axmNoTexelsOfComp:(uint8_t)comp;
/* The number (1 to 255) of a sampler state with coordinates in pixels, the same for equal states; 0 if there are
 * more such states than numbers. And the state of a number, as the translator's JSON. */
- (uint8_t)axmPixelState:(const struct axm_sampler_state *)state;
- (NSString *)axmPixelStateJSON:(uint8_t)number;
/* The driver's own kernel that makes, on the card, the words a kernel reads for where an indirect dispatch lies
 * (shaders/dispatch_words.comp): made once. */
- (bool)axmDispatchWords:(VkPipeline *)pipeline layout:(VkPipelineLayout *)layout setLayout:(VkDescriptorSetLayout *)setLayout;
/* The driver's own pass that writes, into a stencil resolve target of this format, the stencil of the sample the
 * depth resolve chose (shaders/whole_target.vert, stencil_pick.frag): made once per format. */
- (bool)axmStencilPick:(VkPipeline *)pipeline format:(VkFormat)format layout:(VkPipelineLayout *)layout
             setLayout:(VkDescriptorSetLayout *)setLayout;
/* One shader for one bitcode: kept for as long as something uses it. */
- (AXMShader *)axmShaderForHash:(NSData *)hash make:(AXMShader *(^)(void))make;
/* The counts of enum axm_stat, by name (not public; the test program asks it of this driver's device only). */
- (NSDictionary<NSString *, NSNumber *> *)axmStatistics;
@end

@interface AXMDevice (Textures)
/* A texture in memory of its own (heap nil), or in a heap: where the heap finds room, or at *place. */
- (AXMTexture *)axmTextureWithDescriptor:(MTLTextureDescriptor *)d heap:(AXMHeap *)heap place:(const uint64_t *)place;
/* (scanout: an image a display plane can read, where the card makes one: axm_vk.h) */
- (AXMTexture *)axmTextureWithDescriptor:(MTLTextureDescriptor *)d heap:(AXMHeap *)heap place:(const uint64_t *)place scanout:(bool)scanout;
@end

/*
 * Argument buffers (AXMArgument.m, axm_argbuf.h). Every texture and every sampler has a number from the moment it
 * is made: its slot in the heap of all textures and samplers (axm_vk.h), which is what Metal calls its
 * gpuResourceID and what an argument buffer holds of it. The heap itself is made when the first function that
 * reads one is made into a pipeline; from then on a texture that comes is written into its slot and one that goes
 * leaves its slot to a texture of one texel.
 */
@interface AXMDevice (ArgumentBuffers)
- (uint64_t)axmNumberTexture:(AXMTexture *)texture;         /* 0 if every slot is taken */
- (uint64_t)axmNumberSampler:(AXMSamplerState *)sampler;
- (void)axmForgetTexture:(uint64_t)number;
- (void)axmForgetSampler:(uint64_t)number;
/* What a number names, if it is alive (what the driver reads a buffer's bytes for: axm_write_set). */
- (AXMTexture *)axmTextureOfNumber:(uint64_t)number;
- (VkSampler)axmVkSamplerOfNumber:(uint64_t)number;      /* (the samplers of one state share one) */
/* The heap's layout for a pipeline layout: makes the heap if it is not there and writes everything alive into it.
 * VK_NULL_HANDLE if the card's driver cannot have one. */
- (VkDescriptorSetLayout)axmHeapLayout;
@end
/* Makes Metal's function objects of this driver's devices answer what they say of their arguments (which Metal
 * asks of a compiler plugin that this driver has not): once, when the first device is made. */
void axm_argument_hooks(void);

/* What this driver asks of Metal's own objects beyond the public interface (Metal.framework of macOS 26; each is
 * asked for with respondsToSelector before it is used). */
@interface NSObject (AXMMetalPrivate)
- (id)bitcodeData;                      /* _MTLFunction: the function's LLVM bitcode (AIR) */
- (id)reflectionData;                   /* _MTLFunction: what its library says of its arguments */
- (instancetype)initWithDevice:(id)device libReflectionData:(id)data functionType:(NSUInteger)type;    /* MTLFunctionReflectionInternal */
- (NSArray *)arguments;                 /* MTLFunctionReflection */
- (NSArray *)bindings;
@end

/* --- resources ------------------------------------------------------------------------------------------------ */

@interface AXMBuffer : AXMObject <MTLBuffer> {
@public
    struct axm_buffer _b;
    AXMDevice *_dev;
    MTLResourceOptions _options;
    void (^_deallocator)(void *pointer, NSUInteger length);     /* newBufferWithBytesNoCopy */
    AXMHeap *_heap;                     /* the heap it lies in, if it does: where, and how many bytes of it */
    uint64_t _heapOffset, _heapBytes;
    bool _aliasable;                    /* its range was given back to the heap while it lives (makeAliasable) */
}
/* Where the card sees the buffer (Metal's gpuAddress): what an argument buffer holds of it. */
- (uint64_t)gpuAddress;
@end

/*
 * A heap: one allocation on the card that buffers and textures are placed in (axm_heap.h keeps which ranges are
 * taken). A resource of a heap keeps the heap alive and gives its range back when it goes.
 */
@interface AXMHeap : AXMObject <MTLHeap> {
@public
    AXMDevice *_dev;
    struct axm_memory _m;
    struct axm_heap _ranges;
    MTLHeapType _type;
    MTLResourceOptions _options;
}
- (void)axmGiveBack:(uint64_t)offset bytes:(uint64_t)bytes;
@end

/* What is not public and this driver asks of objects of Apple's all the same, each only after respondsToSelector:
 * a layer's texture descriptor (QuartzCore sets the two for a drawable's texture), and a drawable. */
@interface NSObject (AXMNotPublic)
- (BOOL)framebufferOnly;
- (BOOL)isDrawable;
- (void)presentWithOptions:(NSDictionary *)options;
@end

@interface AXMTexture : AXMObject <MTLTexture> {
@public
    struct axm_image _i;                /* its own image; a view of another texture has none (_parent has it) */
    AXMTexture *_parent;
    AXMDevice *_dev;
    const struct axm_format *_f;
    VkImage _img;                       /* its own image's, or its parent's */
    VkImageView _view;                  /* the whole texture, as shaders see it */
    VkImageViewType _viewType;
    MTLTextureType _type;
    MTLPixelFormat _format;
    MTLTextureUsage _usage;
    MTLResourceOptions _options;
    MTLTextureSwizzleChannels _swizzle;
    uint32_t _width, _height, _depth, _levels, _layers, _samples;   /* _layers: Vulkan's (six per cube) */
    uint32_t _baseLevel, _baseLayer;    /* of a view, in the image */
    VkImageAspectFlags _aspects;        /* all the format has */
    VkImageAspectFlags _viewAspects;    /* what a shader reads: colour, or depth, or stencil */
    AXMHeap *_heap;                     /* the heap its image lies in, if it does */
    uint64_t _heapOffset, _heapBytes;
    bool _aliasable;
    /* A texture on a buffer's memory (-[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]): the buffer, where
     * in it, and its rows. The image is the card's own; the two are brought in step (axmLinearIn, axmLinearOut). */
    AXMBuffer *_linear;
    NSUInteger _linearOffset, _linearRow;
    IOSurfaceRef _surface;              /* or on an IOSurface (newTextureWithDescriptor:iosurface:plane:): which, and its plane */
    NSUInteger _surfacePlane;
    /* The surface's own pages, given to the card as a buffer (axm_surface.h), and where the plane lies in it: a
     * command buffer that wrote the texture ends with the card's copy of the image into them. Without it
     * (_surfaceShared false) the rows go through the CPU. */
    struct axm_buffer _surfaceBuf;
    struct axm_surface_place _surfacePlace;
    bool _surfaceShared;
    /* The surface's seed when the image last took the surface's contents (axm_surface.h, axm_surface_in_needed);
     * not known after this driver wrote the surface itself. Read and written under @synchronized(the texture). */
    bool _seedKnown;
    uint32_t _seed;
    /* Frames shown where they were drawn (axm_pipe.h). _scanCapable: the image was made the way a display plane
     * reads one, and where it lies is known. _scanNamed: the kext's display pipe has been told so for this surface
     * (taken back when the texture goes). _pagesBehind: the last command buffer that wrote the texture left the
     * copy into the surface's memory out, so the image holds the frame and the surface's memory an older one:
     * nothing is copied from that memory into the image while this holds. Each command buffer that writes the
     * texture takes a number at its commit (_commitSeq); _behindSeq is the number of the last one that left the
     * copy out, so that an earlier one that copied and ends later does not say "the memory is whole again".
     * The four under @synchronized(the texture). */
    bool _scanCapable, _scanNamed, _pagesBehind;
    uint64_t _commitSeq, _behindSeq;
    double _scanRefusedAt;              /* when the kext last did not take it (CACurrentMediaTime) */
    bool _framebufferOnly, _drawable;   /* what a layer's descriptor says of a drawable's texture */
    _Atomic int _linearWriters;         /* command buffers that write it and have not ended */
    uint64_t _number;                   /* its gpuResourceID: its slot in the heap of all textures, marked (axm_argbuf.h) */
}
/* What the heap holds of the texture: the view a function reads it through, and the one it writes it through
 * (VK_NULL_HANDLE where the texture cannot be read, or cannot be written, from a function). */
- (void)axmHeapViews:(VkImageView *)sampled storage:(VkImageView *)storage;
/* (a texture on an IOSurface whose pages the card has) the copy between its image and those pages */
- (VkBufferImageCopy)axmSurfaceCopy;
/* For a texture on a buffer's memory: the buffer's bytes into the image, before an encoder reads it (unless a
 * command buffer that writes the texture is still under way: then the image is ahead); and the image into the
 * buffer's bytes, when a command buffer that wrote it has ended. Nothing for any other texture. */
- (void)axmLinearIn;
- (void)axmLinearOut;
/* (a texture on an IOSurface) the surface's seed now, and whether its contents have to be brought into the image */
- (bool)axmSurfaceStale:(uint32_t *)seed;
- (void)axmSurfaceTook:(uint32_t)seed;      /* the image holds what the surface held at this seed */
- (void)axmSurfaceWritten;                  /* this driver wrote the surface: its seed moves on, the image's is forgotten */
/* A view of one level and one layer (or of one depth plane of a 3D texture), as a render pass attaches it. */
- (VkImageView)axmAttachmentViewOfLevel:(NSUInteger)level slice:(NSUInteger)slice plane:(NSUInteger)plane;
- (VkImageView)axmLayeredViewOfLevel:(NSUInteger)level first:(NSUInteger)first count:(uint32_t *)count;
/* The view a shader's argument of this dimension takes: the texture's own if it fits, else one made for it. */
/* one aspect (depth, or stencil) of one level and slice, for a shader of the driver's own to read */
- (VkImageView)axmSampleView:(VkImageAspectFlags)aspect level:(NSUInteger)level slice:(NSUInteger)slice;
- (VkImageView)axmViewForDim:(uint8_t)dim arrayed:(bool)arrayed;
/* Whether a region lies in a level: the origin, the size, the level and the slice all checked. The first is for
 * what a multisampled texture cannot do (copies with a buffer, reads and writes from the CPU). */
- (bool)axmRegionOk:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice;
- (bool)axmRegionOkAnySamples:(MTLRegion)region level:(NSUInteger)level slice:(NSUInteger)slice;
@end

/*
 * A texture buffer (MTLTextureTypeTextureBuffer): a row of texels that are a buffer's bytes, which a function
 * fetches by index (Metal's texture_buffer; Vulkan's texel buffer, GLSL's samplerBuffer). It is a Metal texture and
 * no image: to the card it is a view of the buffer (axm_texel_view_create), so nothing is copied and the two are
 * never out of step. A class of its own, so that everything that wants a texture with an image (a pass's
 * attachments, the blits, the heap of all textures) takes it for what it is to them: not a texture of this driver.
 * It can be set in a texture slot of an encoder (struct axm_slots, texels[]), and nothing else.
 */
@interface AXMTexelBuffer : AXMObject <MTLTexture> {
@public
    AXMDevice *_dev;
    AXMBuffer *_buffer;                 /* whose bytes the texels are (kept alive) */
    const struct axm_format *_f;
    VkBufferView _view;
    MTLPixelFormat _format;
    MTLTextureUsage _usage;
    MTLResourceOptions _options;
    NSUInteger _offset, _row;           /* where in the buffer, and the row length the program named */
    uint32_t _width;                    /* in texels */
    bool _storage;                      /* a function may write it (its usage, and the card takes the format for it) */
    bool _own;                          /* the buffer was made for it (-[MTLDevice newTextureWithDescriptor:]) */
}
/* The texture buffer of `d` on `buffer`'s bytes from `offset` on; nil, with the reason logged. */
+ (AXMTexelBuffer *)axmOn:(AXMBuffer *)buffer descriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset
              bytesPerRow:(NSUInteger)bytesPerRow;
@end

@interface AXMSamplerState : AXMObject <MTLSamplerState> {
@public
    AXMDevice *_dev;
    VkSampler _sampler;
    struct axm_sampler_state _state;
    uint8_t _pixel;                     /* 0, or the number of this state among those with coordinates in pixels
                                         * (AXMDevice axmPixelState:): what a shader's translation then depends on */
    uint64_t _number;                   /* its gpuResourceID: its slot among the heap's samplers, marked */
    NSMutableDictionary *_clamped;      /* the states that are this one with other LOD clamps (axmClampedMin:max:) */
}
/* This state with the two LOD clamps a set...SamplerState:lodMinClamp:lodMaxClamp: call gives: itself if they are
 * its own, else a state made for them once and kept. */
- (AXMSamplerState *)axmClampedMin:(float)lodMin max:(float)lodMax;
@end
@interface AXMDevice (Samplers)
- (AXMSamplerState *)axmSamplerOfState:(const struct axm_sampler_state *)state label:(NSString *)label;
@end
/* The Vulkan sampler of a state as this driver keeps it (a Metal descriptor's, or a shader's own). */
int axm_make_sampler(const struct axm_sampler_state *s, VkSampler *out);

@interface AXMDepthStencilState : AXMObject <MTLDepthStencilState> {
@public
    AXMDevice *_dev;
    bool _depthTest, _depthWrite, _stencil;
    VkCompareOp _depthCompare;
    struct axm_stencil_face _front, _back;
}
@end

/* Bytes on their way into textures (replaceRegion:, AXMResources.m): lets go of those the card is done with; with
 * `all`, waits for every one first. */
void axm_uploads_reap(bool all);

/* A library beside the driver's own, if code may be loaded from it (metal/arcxe_mtl_gate.h); nil if not. */
NSString *axm_trusted_library(NSString *name);

/* --- shaders --------------------------------------------------------------------------------------------------- */

/*
 * Libraries and functions are Metal's own objects: _MTLDevice makes them (from source through Apple's compiler
 * service, from a .metallib, specialized with function constants, stitched), and they give a function's name,
 * kind, attributes, constants and its bitcode. What this driver adds to a function is kept beside it: an
 * AXMShader, which has the function's LLVM assembly and the SPIR-V modules made of it.
 *
 * A function has more than one module, because some things that Metal says with a draw or dispatch, or with the
 * pipeline, are part of a module here: the state of a bound sampler whose coordinates are in pixels (the
 * translator then reads texels itself), the lengths of a kernel's threadgroup memory, whether a kernel is told
 * where a dispatch lies by push constants or, for a dispatch whose size is in a buffer, by a buffer of the
 * driver's own, and, for a fragment function that asks how many samples a pixel has (get_num_samples()), the
 * pipeline's sample count. A module is made the first time a draw or dispatch needs it and kept.
 */
#define AXM_STAGE_IN_WORDS 192              /* 2 counts, 16 attributes and 31 layouts of 4 words each */
struct axm_module_key {
    uint8_t sampler[AXM_SLOTS_SAMPLER];     /* per sampler slot: 0, or the number of a state with coordinates in pixels */
    uint32_t memory[AXM_SLOTS_BUFFER];      /* a kernel's threadgroup memory, bytes by buffer index */
    uint32_t by_buffer;                     /* a kernel: where a dispatch lies is read from a buffer (AXM_RES_DISPATCH) */
    uint32_t samples;                       /* a fragment function that asks for it: the pipeline's sample count; else 0 */
    /* a kernel with a stage input: the compute pipeline descriptor's account of it, in the translator's words
     * (axm_translate.h); 0 words: none */
    uint32_t stage_in_words;
    uint32_t stage_in[AXM_STAGE_IN_WORDS];
};

/* How many of a module's buffer arguments take their offset at the bind (AXMModule). */
#define AXM_DYN_MAX 4

/* One translation of a function: its SPIR-V, what the module declares, the translator's reflection, and from the
 * two the table of the stage's descriptor set (axm_bind.h), with the set's layout and the shader's own samplers.
 * A vertex function's and a kernel's arguments are in set 0, a fragment function's in set 1. */
@interface AXMModule : NSObject {
@public
    NSData *_spirv;
    struct axm_spv_info *_info;
    struct axm_reflection *_refl;
    struct axm_bind_table *_table;
    VkDescriptorSetLayout _layout;
    VkSampler _statics[AXM_MAX_STATIC_SAMPLERS];
    bool _byBuffer;
    /* Which buffer slots the set is made of (a bit each; all of them if it holds the table of addresses), and of
     * those the ones whose offset is not written into the set but given when the set is bound (Vulkan's dynamic
     * storage buffers; no more than AXM_DYN_MAX a module, so that a vertex and a fragment function together stay
     * within what the card takes): a draw that only moved such an offset binds the set it has again. _dynSlot
     * names them in the order of their bindings, which is the order the offsets are given in; _dynOf says for
     * each entry of the table which of them it is, or -1. */
    uint32_t _used, _dyn;
    uint8_t _ndyn, _dynSlot[AXM_DYN_MAX];
    int8_t _dynOf[AXM_BIND_MAX];
}
@end

@interface AXMShader : NSObject {
@public
    AXMDevice *_dev;
    NSString *_name;
    MTLFunctionType _type;
    uint32_t _set;
    uint32_t _samplerSlots;             /* the sampler slots the function reads, a bit each (from its plain module) */
}
/* The module for a key (NULL: the plain one); nil with the reason. A function that does not translate keeps its
 * reason and is not tried again. */
- (AXMModule *)axmModuleFor:(const struct axm_module_key *)key why:(NSString **)why;
/* Whether the function asks how many samples a pixel has (get_num_samples()): its module then depends on the
 * pipeline's sample count. */
- (bool)axmAsksSamples;
/* For a shader that is a function with others linked into it (axm_linked_shader_of): its text, given; and what
 * such a shader is made of. */
- (void)axmSetText:(NSData *)text;
/*
 * A shader of a text that is given, which no function of a library has: what the translator's lowering made of a
 * mesh or object function (a kernel, and the vertex function it would draw with). `set`: the descriptor set its
 * arguments are moved to. `stages`: the stages its set is for, where they are not the type's own. `fit`: what
 * makes of each translation the module the card is given (axm_mesh.h), or nil; it answers nil with the reason.
 */
- (instancetype)initWithDevice:(AXMDevice *)dev name:(NSString *)name type:(MTLFunctionType)type text:(NSData *)text set:(uint32_t)set
                        stages:(VkShaderStageFlags)stages fit:(NSData *(^)(NSData *spirv, NSString **why))fit;
- (NSData *)axmBitcode;
- (const char *)axmTextOr:(char *)err length:(size_t)errlen;
@end

/* The shader of one of Metal's function objects; nil with the reason for an object that is none or has no bitcode. */
AXMShader *axm_shader_of(AXMDevice *dev, id function, NSString **why);
/* ... and for a pipeline that links functions to it (visible functions it calls by name); `linked` may be nil. */
AXMShader *axm_linked_shader_of(AXMDevice *dev, id function, MTLLinkedFunctions *linked, NSString **why);
/* What Metal's library says of a function's arguments (MTLFunctionReflection of Metal's own; nil if it has none). */
id axm_function_reflection(AXMDevice *dev, id function);

/* The translator's reflection (JSON) as the structure of axm_bind.h. 0, or -1 with the reason. */
/* (stage_in: the words of a kernel's stage input, or NULL: its attributes are then read from the buffers the
 * layouts name, which the reflection is given as the kernel's buffers) */
int axm_reflection_parse(NSData *json, const uint32_t *stage_in, uint32_t stage_in_words, struct axm_reflection *out, char *err, size_t errlen);

/* The Vulkan pipelines of a Metal render pipeline state: per pair of modules (a "program": the plain one, and one
 * for each set of pixel-coordinate samplers it was drawn with) one per primitive type, fill mode and depth clip
 * mode, each made when the first draw asks for it. */
#define AXM_RENDER_VARIANTS (5 * 2 * 2)
/* Which of them a draw takes (type: no more than MTLPrimitiveTypeTriangleStrip). */
static inline unsigned int axm_render_variant(MTLPrimitiveType type, MTLTriangleFillMode fill, bool clamp)
{
    return (unsigned int)type + (fill == MTLTriangleFillModeLines ? 5 : 0) + (clamp ? 10 : 0);
}
@interface AXMRenderProgram : NSObject {
@public
    AXMModule *_vm, *_fm;
    NSData *_fsSpirv;                   /* the fragment module as this program's pipelines are made of it: _fm's own, or
                                         * a copy whose inputs are where _vm writes them (AXMLibrary.m, axmProgram:) */
    VkPipelineLayout _layout;
    bool _heap;                         /* a function reads the heap of all textures: it is the layout's third set */
    NSData *_tessES;                    /* a tessellation pipeline's evaluation stage: _vm's module fitted to it (axm_tess.h) */
    /* A mesh pipeline (axm_mesh.h): _vm is the mesh stage's module, _om the task stage's if there is an object
     * function; its Vulkan pipelines are by the two threadgroup sizes a draw names, and by fill and clip mode. */
    AXMModule *_om;
    struct axm_mesh_pipe { uint32_t mesh_local[3], task_local[3]; uint8_t lines, clamp; VkPipeline pipeline; } *_meshPipes;
    unsigned int _nmeshPipes;
    VkPipeline _p[AXM_RENDER_VARIANTS];
    bool _failed[AXM_RENDER_VARIANTS];
}
@end

@interface AXMRenderPipelineState : AXMObject <MTLRenderPipelineState> {
@public
    AXMDevice *_dev;
    AXMShader *_vs, *_fs;
    struct axm_render_pipeline_desc _desc;      /* all but the two modules and the layout, which are a program's */
    struct axm_vertex_table _vertex;
    AXMRenderProgram *_plain;
    NSMutableDictionary<NSData *, AXMRenderProgram *> *_programs;   /* by the two stages' sampler keys */
    bool _broken;                       /* it stands for a state that could not be made: its draws draw nothing (axm_lenient) */
    /* Tessellation (axm_tess.h): _vs is a post-tessellation vertex function, the translator's evaluation stage. The
     * plan of the two stages this driver makes before it, and the two; NULL and nil for every other pipeline. */
    struct axm_tess_plan *_tess;
    NSData *_tessVS, *_tessCS;
    uint8_t _tessIndexBytes;            /* control point indices: 0 none, 2 or 4 bytes each */
    /* Mesh shaders (axm_mesh.h): _vs is then the mesh function's kernel made a mesh stage, _os the object
     * function's made a task stage (nil: none), and _meshRef the vertex function the translator would draw the
     * mesh's block with, of which only what it says of its outputs is used. NULL and nil for every other pipeline. */
    struct axm_mesh_plan *_mesh;
    AXMShader *_os, *_meshRef;
    /* the functions the descriptor linked for each stage, in its order: what a function table's entries name (AXMFunctions.m) */
    NSArray *_vertexCandidates, *_fragmentCandidates;
}
/* (a mesh pipeline's) for these threadgroup sizes; object: NULL without an object function */
- (VkPipeline)meshPipelineOf:(AXMRenderProgram *)program objectLocal:(const uint32_t *)object meshLocal:(const uint32_t *)mesh
                        fill:(MTLTriangleFillMode)fill clamp:(bool)clamp;
/* vs, fs: AXM_SLOTS_SAMPLER numbers each (struct axm_module_key's), or NULL for the plain program */
- (AXMRenderProgram *)programForVertexSamplers:(const uint8_t *)vs fragmentSamplers:(const uint8_t *)fs;
- (VkPipeline)pipelineOf:(AXMRenderProgram *)program for:(MTLPrimitiveType)type fill:(MTLTriangleFillMode)fill clamp:(bool)clamp;
@end

/*
 * The Vulkan pipelines of a kernel: per module (a "program") one per threadgroup size it was dispatched with.
 * Metal gives the size with the dispatch; Vulkan has it in the pipeline.
 */
@interface AXMKernelProgram : NSObject {
@public
    AXMModule *_m;
    VkPipelineLayout _layout;
    bool _heap;                         /* the kernel reads the heap of all textures: it is the layout's third set */
    bool _sized;                        /* the module takes its group size by specialization */
    bool _placed;                       /* the module reads where a dispatch lies: push constants, or the buffer */
    unsigned int _n;
    struct { uint32_t local[3]; VkPipeline pipeline; } *_pipes;
}
@end

@interface AXMComputePipelineState : AXMObject <MTLComputePipelineState> {
@public
    AXMDevice *_dev;
    AXMShader *_fn;
    AXMKernelProgram *_plain;
    NSMutableDictionary<NSData *, AXMKernelProgram *> *_programs;   /* by struct axm_module_key */
    struct axm_module_key _base;        /* what every module of this pipeline depends on: its stage input */
    bool _broken;                       /* as a render pipeline state's: its dispatches do nothing */
    NSArray *_candidates;               /* the functions the descriptor linked, in its order (AXMFunctions.m) */
}
- (AXMKernelProgram *)programFor:(const struct axm_module_key *)key;
- (VkPipeline)pipelineOf:(AXMKernelProgram *)program localSize:(const uint32_t *)local;
@end

/* The layout of a tessellation control stage's own set (AXM_TESS_SET): the factor buffer, the patch index buffer and
 * the buffers of data per patch. Made once; VK_NULL_HANDLE if the card refuses it. */
VkDescriptorSetLayout axm_tess_layout(void);

/* --- ray tracing (AXMAccel.m) ------------------------------------------------------------------------------------ */

/* An acceleration structure: Vulkan's, in memory of its own on the card. One of instances also has the user ID of
 * each of its instances, in a buffer the translator's functions read them from (AXM_RES_INSTANCE_IDS), and keeps
 * the structures its instances name. */
@interface AXMAccelerationStructure : AXMObject <MTLAccelerationStructure> {
@public
    AXMDevice *_dev;
    struct axm_accel _a;
    AXMBuffer *_userIDs;
    NSArray *_children;
}
@end

/* --- function tables (AXMFunctions.m) ---------------------------------------------------------------------------- */

/* A function a pipeline's descriptor linked, as that pipeline numbers it: its place in the list, from 1. */
@interface AXMFunctionHandle : AXMObject <MTLFunctionHandle> {
@public
    AXMDevice *_dev;
    NSString *_name;
    MTLFunctionType _type;
    uint64_t _number;
    NSArray *_candidates;               /* the list it is a number in (a table takes only handles of its own list) */
}
@end

/* A table of such numbers, of 64 bits each: a buffer, bound where the function names its table. */
@interface AXMVisibleFunctionTable : AXMObject <MTLVisibleFunctionTable> {
@public
    AXMDevice *_dev;
    AXMBuffer *_buffer;
    NSUInteger _count;
    NSArray *_candidates;
}
@end

/* --- binary archives (AXMArchive.m) ------------------------------------------------------------------------------ */

/* The list of the pipelines that were added to it. */
@interface AXMBinaryArchive : AXMObject <MTLBinaryArchive>
- (bool)axmHas:(NSData *)key;
@end
/* What a pipeline is known by in an archive: its functions' bitcode and what it draws into. */
NSData *axm_archive_key_render(MTLRenderPipelineDescriptor *d);
NSData *axm_archive_key_mesh(MTLMeshRenderPipelineDescriptor *d);
NSData *axm_archive_key_compute(id<MTLFunction> kernel);
/* Whether one of a descriptor's archives has the pipeline. */
bool axm_archives_have(NSArray *archives, NSData *key);

/* --- indirect command buffers (AXMIndirect.m) ------------------------------------------------------------------- */

enum { AXM_ICB_NONE = 0, AXM_ICB_DRAW, AXM_ICB_DRAW_INDEXED, AXM_ICB_GROUPS, AXM_ICB_THREADS };

/* One entry of an indirect command buffer: a draw or a dispatch as the program gave it, with the pipeline state
 * and the buffers it names for itself. A buffer table holds, by slot, the buffer (or NSNull) and its offset. */
@interface AXMIndirectCommand : AXMObject <MTLIndirectRenderCommand, MTLIndirectComputeCommand> {
@public
    int _kind;
    id<MTLRenderPipelineState> _renderState;
    id<MTLComputePipelineState> _computeState;
    NSMutableDictionary<NSNumber *, NSArray *> *_vertexBuffers, *_fragmentBuffers, *_kernelBuffers;
    NSMutableDictionary<NSNumber *, NSNumber *> *_memory;   /* threadgroup memory lengths by index */
    MTLPrimitiveType _primitive;
    NSUInteger _start, _count, _instances, _baseInstance, _indexOffset;
    NSInteger _baseVertex;
    MTLIndexType _indexType;
    id<MTLBuffer> _indexBuffer;
    MTLSize _grid, _perGroup;
    MTLRegion _stageIn;
    bool _hasStageIn, _barrier;
}
- (void)axmCopyTo:(AXMIndirectCommand *)to;
@end

@interface AXMIndirectCommandBuffer : AXMObject <MTLIndirectCommandBuffer> {
@public
    AXMDevice *_dev;
    NSArray<AXMIndirectCommand *> *_commands;
    bool _render;                       /* draws; else dispatches */
    bool _inheritState, _inheritBuffers;    /* an entry draws with the encoder's pipeline state, and buffers */
    MTLResourceOptions _options;
}
- (AXMIndirectCommand *)axmCommandAtIndex:(NSUInteger)index;
@end

@interface AXMDevice (IndirectCommandBuffers)
@end

/* --- commands -------------------------------------------------------------------------------------------------- */

/* A fence (newFence): an object to hand to the encoders, which order everything already. */
@interface AXMFence : AXMObject {
@public
    AXMDevice *_dev;
    NSString *_label;
}
@end

/*
 * An event of the driver's own (newEvent): a number that command buffers of this device set and wait for, and
 * nothing a program can read. A shared event is not this class: it is Metal's own object on IOSurface's
 * (axm_events.h), which -[_MTLDevice newSharedEvent] makes.
 */
@interface AXMEvent : AXMObject <MTLEvent> {
@public
    AXMDevice *_dev;
    NSCondition *_cond;
    uint64_t _value;
}
@end

@interface AXMCommandQueue : AXMObject <MTLCommandQueue> {
@public
    AXMDevice *_dev;
    dispatch_queue_t _waiter;           /* where command buffers are waited for, in the order they were handed over */
    dispatch_queue_t _handlers;         /* where their handlers are called, in that order */
    NSMutableArray<AXMCommandBuffer *> *_order;     /* enqueued and not yet handed to the card, in that order */
    _Atomic uint32_t _orderedPending;   /* command buffers on the way through their parts on _waiter (axm_events.h) */
}
- (instancetype)initWithDevice:(AXMDevice *)dev;
- (void)axmEnqueue:(AXMCommandBuffer *)cb;
- (void)axmCommitted;                   /* hands over, from the front, every one that is committed */
/* The queue handlers are called on: the driver's own serial queue, which runs on the program's when it gave one
 * (setCompletionQueue:). */
- (dispatch_queue_t)axmHandlers;
@end

@interface AXMCommandBuffer : AXMObject <MTLCommandBuffer> {
@public
    struct axm_cmd _c;
    AXMCommandQueue *_queue;
    NSMutableSet *_held;                /* what the commands use, until the card is done with them */
#define AXM_HELD_RECENT 16
    const void *_recent[AXM_HELD_RECENT];   /* the last things put into _held, by where their pointers fall (hold:) */
    NSMutableArray *_scheduled, *_completed;
    NSCondition *_cond;
    MTLCommandBufferStatus _status;
    NSError *_error;
    id _encoder;                        /* the encoder that is recording, if one is */
    bool _begun, _enqueued, _committed, _retains;
    bool _cardDone, _handlersDone;      /* how it ended is known; its handlers have been called */
    CFTimeInterval _gpuStart, _gpuEnd;
    AXMBuffer *_scratch;                /* where setBytes: puts its bytes */
    NSUInteger _scratchUsed;
    NSMutableArray<AXMBuffer *> *_scratches;    /* every such buffer it took: kept alive until the card is done */
    NSMutableArray<AXMTexture *> *_linearWritten;   /* textures on a buffer's memory that its commands write */
    NSMutableArray *_presents;          /* presentDrawable: and its forms: what is told the drawables when it has completed */
    NSMutableArray<AXMTexture *> *_drawablesWritten;    /* the drawables' textures its commands write (commit) */
    bool _surfacesWritten;              /* its commands write a texture on an IOSurface that is no drawable's (commit) */
    uint32_t _passLayers;               /* while a pass is being set up: its renderTargetArrayLength, then how many
                                         * of them every attachment has (0: not a layered pass) */
    NSMutableArray<NSNumber *> *_pipeMarked;    /* the surfaces it marked for the kext's display pipe (axm_pipe.h) */
    /* Frames shown where they were drawn (axm_pipe.h): what the pipe answered for each surface this command buffer
     * writes (asked once, with the mark), and the textures whose copy into the surface's memory it left out. */
    NSMutableDictionary<NSNumber *, NSNumber *> *_pipeAnswers;
    NSMutableSet<AXMTexture *> *_flipped;
    NSMapTable<AXMTexture *, NSNumber *> *_commitSeqs;  /* the number each written texture's commit took */
    /* Events (axm_events.h): the command buffer is cut where one stands. _c is always the run of commands that is
     * being recorded, and at commit the last one. */
    struct axm_cmd *_segs;              /* the runs of commands before its events, in order */
    uint32_t _nsegs;
    struct axm_part *_parts;            /* its parts in order, the last run of commands not among them */
    uint32_t _nparts;
    NSMutableArray *_events;            /* the events the parts name, by index */
    /* Textures on IOSurfaces that its commands read (axmIn:): each surface's pages are copied into the texture's
     * image by the prelude of the run of commands that reads it, and when the command buffer has completed the
     * texture is told which seed of the surface its image holds. */
    NSMutableSet<AXMTexture *> *_insRun;        /* those the run of commands being recorded has copied already */
    NSMutableArray *_ins;                       /* (texture, seed) of every such copy */
    NSMutableSet<AXMTexture *> *_outRun;        /* textures on a buffer's or a surface's memory that the run being recorded writes */
    bool _waits;                                /* a wait for an event stands somewhere before what is being recorded */
    /* per-command-buffer direct-mapped descriptor set cache (valid for the lifetime of _c's descriptor pools) */
#define AXM_SET_CACHE_SIZE     64
#define AXM_SET_CACHE_MAX_BIND 8
    struct axm_set_cache_entry {
        VkDescriptorSetLayout layout;
        VkDescriptorSet set;
        uint32_t n;
        uint64_t a[AXM_SET_CACHE_MAX_BIND];
        uint64_t b[AXM_SET_CACHE_MAX_BIND];
    } _setCache[AXM_SET_CACHE_SIZE];
}
- (bool)record;                         /* the Vulkan command buffer exists and takes commands */
- (void)hold:(id)object;
- (void)axmWrites:(AXMTexture *)texture;    /* its commands write this texture (only a texture on a buffer's memory cares) */
- (void)axmIn:(AXMTexture *)texture;        /* its commands read this texture: one on a buffer's or a surface's memory is brought in step */
- (void)axmPresent;                     /* tells the drawables it presents, when the card is done (AXMCommands.m) */
- (AXMBuffer *)axmScratch:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset;
- (void)axmSubmit;                      /* by the queue, when its turn has come */
@end

/* What a stage's slots hold, as the encoder was told. The objects are kept alive by the command buffer. */
struct axm_slots {
    __unsafe_unretained AXMBuffer *buffer[AXM_SLOTS_BUFFER];
    uint64_t offset[AXM_SLOTS_BUFFER];
    uint64_t stride[AXM_SLOTS_BUFFER];
    uint32_t strideSet;                 /* slots given an explicit attributeStride != MTLAttributeStrideStatic */
    __unsafe_unretained AXMTexture *texture[AXM_SLOTS_TEXTURE];
    /* a texture slot that was given a texture buffer holds it here, and nothing in texture[] */
    __unsafe_unretained AXMTexelBuffer *texels[AXM_SLOTS_TEXTURE];
    __unsafe_unretained AXMSamplerState *sampler[AXM_SLOTS_SAMPLER];
    /* a buffer slot that was given an acceleration structure holds it here */
    __unsafe_unretained AXMAccelerationStructure *accel[AXM_SLOTS_BUFFER];
    uint32_t pixel;                     /* the sampler slots that hold a state with coordinates in pixels, a bit each */
    __unsafe_unretained AXMBuffer *dispatch;    /* a kernel's AXM_RES_DISPATCH: the driver's buffer, and where in it */
    uint64_t dispatch_offset;
    /* What changed since the encoder last made a draw or dispatch ready: a texture, texture buffer or sampler
     * (dirty), the buffer of a slot (bufDirty, a bit a slot), or only a slot's offset (offDirty). */
    bool dirty;
    uint32_t bufDirty, offDirty;
};

/* The set an encoder last wrote for a stage: the module it was written for, and whether every buffer whose offset
 * is given at the bind was one the card could be given as it was (if not, the set holds the buffer of zeroes in
 * its place and is written anew for the next draw). */
struct axm_stage_set {
    VkDescriptorSet set;
    __unsafe_unretained AXMModule *m;
    bool plain;
};

/*
 * Writes a set for a module's arguments from the slots and returns it; VK_NULL_HANDLE if there is none. dyn takes
 * the offsets to bind it with (AXM_DYN_MAX of them: the module's _ndyn first are used), *plain whether each of
 * those buffers was taken as the slot has it.
 */
VkDescriptorSet axm_write_set(__unsafe_unretained AXMCommandBuffer *cb, __unsafe_unretained AXMShader *fn, __unsafe_unretained AXMModule *m,
                              const struct axm_slots *slots, uint32_t *dyn, bool *plain);
/*
 * Brings a stage's set in step with the slots and binds it as set `number` of the layout, if anything is to be
 * done: writes a new one if what the set is made of changed (or the module is another), binds the one it has with
 * new offsets if only offsets given at the bind moved, binds it again if the pipeline is another (`rebind`).
 * false if there is no set to be had.
 * (Neither function counts what it is handed: the encoder that calls them keeps all of it alive, and they are
 * called for every draw.)
 */
bool axm_stage_bind(__unsafe_unretained AXMCommandBuffer *cb, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t number,
                    __unsafe_unretained AXMShader *fn, __unsafe_unretained AXMModule *m, const struct axm_slots *slots,
                    struct axm_stage_set *have, bool rebind);

/* Formats and other values of Metal's as Vulkan's. */
VkCompareOp axm_compare_op(MTLCompareFunction f);
