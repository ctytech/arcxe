/* SPDX-License-Identifier: MIT */
/* Buffers, textures and their views, samplers, depth-stencil states. See AXMDriver.h. */
#import "AXMDriver.h"

#import <IOSurface/IOSurface.h>
#import "axm_pipe.h"

#include <float.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdatomic.h>

/* One command buffer of the driver's own, run and waited for: how a texture is read and written from the CPU. */
static bool axm_run_now(const char *what, void (^record)(struct axm_cmd *c))
{
    struct axm_cmd c;
    VkResult r;

    if (axm_cmd_begin(&c)) {
        axm_error("%s: no command buffer", what);
        return false;
    }
    axm_cmd_barrier(&c);
    record(&c);
    r = axm_cmd_submit(&c);
    if (r == VK_SUCCESS)
        r = axm_cmd_wait(&c, UINT64_MAX);
    /* (a device that is lost may still hold the buffer: then it is left alone) */
    if (r == VK_SUCCESS)
        axm_cmd_free(&c);
    else
        axm_error("%s failed: %s", what, axm_vk_result(r));
    return r == VK_SUCCESS;
}

/*
 * Bytes on their way into a texture (replaceRegion:). The copy from a staging buffer into the image is handed to
 * the card and not waited for: whatever reads the texture afterwards is handed to the card behind it, and the card
 * runs what it is handed in that order. Until the card is done, the copy's command buffer, the staging buffer it
 * reads and the texture it writes are kept here; then the staging buffer goes back to a small pool, so that an
 * upload costs no call into the kernel for memory. (Core Animation uploads pictures it holds on the CPU every
 * frame they change: with a buffer made and let go and a wait for each, that was a third of a desktop frame's
 * time on the recording thread.)
 */
@interface AXMUpload : NSObject {
@public
    struct axm_cmd _c;
    struct axm_buffer _staging;
    AXMTexture *_texture;
}
@end
@implementation AXMUpload
@end

enum { AXM_STAGING_POOL = 12, AXM_UPLOADS_MOST = 48 };
static NSMutableArray<AXMUpload *> *g_uploads;
static struct axm_buffer g_staging[AXM_STAGING_POOL];
static NSObject *g_upload_lock;

static void uploads_init(void)
{
    static dispatch_once_t once;

    dispatch_once(&once, ^{
        g_uploads = [NSMutableArray new];
        g_upload_lock = [NSObject new];
    });
}

/* (with the lock held) a staging buffer of at least `bytes`: one of the pool's that is not much larger, or a new one */
static bool staging_get(struct axm_buffer *b, uint64_t bytes)
{
    uint64_t size = 65536;

    for (int i = 0; i < AXM_STAGING_POOL; i++)
        if (g_staging[i].buf && g_staging[i].size >= bytes && g_staging[i].size <= MAX(bytes * 4, (uint64_t)1 << 20)) {
            *b = g_staging[i];
            memset(&g_staging[i], 0, sizeof(g_staging[i]));
            return true;
        }
    while (size < bytes)
        size *= 2;
    return axm_buffer_create(b, size) == 0;
}

static void staging_put(struct axm_buffer *b)
{
    for (int i = 0; i < AXM_STAGING_POOL; i++)
        if (!g_staging[i].buf && b->size <= (64u << 20)) {
            g_staging[i] = *b;
            memset(b, 0, sizeof(*b));
            return;
        }
    axm_buffer_destroy(b);
}

/* Lets go of the uploads the card is done with, from the oldest on; with `all`, waits for every one. */
void axm_uploads_reap(bool all)
{
    uploads_init();
    @synchronized(g_upload_lock) {
        while (g_uploads.count) {
            AXMUpload *u = g_uploads[0];
            const VkResult r = axm_cmd_wait(&u->_c, all ? UINT64_MAX : 0);

            if (r == VK_TIMEOUT)
                break;
            /* (a device that is lost may still hold the buffers: they are left alone) */
            if (r == VK_SUCCESS) {
                axm_cmd_free(&u->_c);
                staging_put(&u->_staging);
            }
            [g_uploads removeObjectAtIndex:0];
        }
    }
}

/* --- buffers -------------------------------------------------------------------------------------------------- */

@implementation AXMBuffer {
    NSString *_label;
    uint64_t _address;
}
/* (not public: which process a buffer is counted against; WindowServer names the owner of what it was handed.
 * Nothing is counted per process here.) */
- (void)setResponsibleProcess:(int)pid { }
- (int)responsibleProcess { return 0; }
- (void)dealloc
{
    void *pointer = _b.map;
    const NSUInteger length = (NSUInteger)_b.size;

    axm_buffer_destroy(&_b);
    if (_heap && !_aliasable)
        [_heap axmGiveBack:_heapOffset bytes:_heapBytes];
    if (_deallocator)
        _deallocator(pointer, length);
}
- (NSUInteger)length { return (NSUInteger)_b.size; }
- (void *)contents { return (_options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate ? NULL : _b.map; }
/* The buffer's memory is the one the card reads and writes: a managed buffer has no second copy to bring up to date. */
- (void)didModifyRange:(NSRange)range { }
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeUntracked; }
- (NSUInteger)allocatedSize { return (NSUInteger)(_b.host ? _b.size : _b.alloc); }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
/* MTLResource (macOS 14.4): the task the memory is to be counted against. WebKit's GPU process names the web page's
 * process so for every buffer and texture it makes. The driver's memory is the kernel extension's, which keeps no
 * count by task to move it to: there is nothing to hand over. */
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token { (void)task_id_token; return KERN_SUCCESS; }
- (id<MTLHeap>)heap { return _heap; }
- (NSUInteger)heapOffset { return (NSUInteger)_heapOffset; }
/* (its range may be given to another resource of the heap while it lives: what it holds is then anyone's) */
- (void)makeAliasable
{
    if (_heap && !_aliasable) {
        _aliasable = true;
        [_heap axmGiveBack:_heapOffset bytes:_heapBytes];
    }
}
- (BOOL)isAliasable { return _aliasable; }
/* Where the card sees the buffer: asked of the card's driver once (it does not change while the buffer lives). */
- (uint64_t)gpuAddress
{
    @synchronized(self) {
        if (!_address)
            _address = axm_buffer_address(&_b);
        return _address;
    }
}
- (id<MTLBuffer>)remoteStorageBuffer { return nil; }
- (void)addDebugMarker:(NSString *)marker range:(NSRange)range { }
- (void)removeAllDebugMarkers { }

/*
 * A texture on this buffer's memory. Vulkan can lay an image on a buffer's memory only with rows as long as the
 * card chooses, and Metal lets the program choose (bytesPerRow). So the texture has an image of its own, and the
 * two are kept in step where a program can tell: the buffer's bytes are copied into the image when the texture
 * is given to an encoder (or read from the CPU), and the image into the buffer's bytes when a command buffer
 * that wrote the texture has ended (or after a write from the CPU). What a program cannot do here is have the
 * card write the buffer and read the texture in the same command buffer and see the one in the other.
 * A texture buffer is another thing, and is the buffer's memory itself.
 */
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
{
    const struct axm_format *f = axm_format(d.pixelFormat);
    const NSUInteger align = [_dev minimumLinearTextureAlignmentForPixelFormat:d.pixelFormat];
    MTLTextureDescriptor *own = [d copy];
    const char *why = NULL;

    /* (a texture buffer is no image at all: a view of these bytes, AXMTexelBuffer below) */
    if (d.textureType == MTLTextureTypeTextureBuffer)
        return [AXMTexelBuffer axmOn:self descriptor:d offset:offset bytesPerRow:bytesPerRow];
    if (!f || (f->flags & (AXM_F_DEPTH | AXM_F_STENCIL | AXM_F_COMPRESSED)))
        why = "a pixel format that has depth, stencil or blocks, or is not in this driver";
    else if (d.textureType != MTLTextureType2D || d.mipmapLevelCount > 1 || d.sampleCount > 1 || d.arrayLength > 1 || !d.width || !d.height)
        why = "it must be a 2D texture of one level, one slice and one sample";
    else if ((_options & MTLResourceStorageModeMask) == MTLResourceStorageModePrivate)
        why = "the buffer's memory must be one the CPU can see";
    else if (bytesPerRow < d.width * f->bytes || bytesPerRow % f->bytes || (align && (offset % align || bytesPerRow % align)))
        why = "rows shorter than the texture's, or an offset or a row length that is not a multiple of the device's alignment for it";
    else if (offset > _b.size || bytesPerRow * (d.height - 1) + d.width * f->bytes > _b.size - offset)
        why = "the buffer does not hold it";
    if (why) {
        axm_error("no texture on a buffer's memory: %s", why);
        return nil;
    }
    own.storageMode = MTLStorageModePrivate;
    AXMTexture *t = (AXMTexture *)[_dev newTextureWithDescriptor:own];
    if (!t)
        return nil;
    t->_options = d.resourceOptions;
    t->_linear = self;
    t->_linearOffset = offset;
    t->_linearRow = bytesPerRow;
    return t;
}
/*
 * (Not public: the same with the length of an image. Core Animation's renderer asks for it for the pictures it has
 * on the CPU, and takes its other way when the answer is nil: a texture of its own that it fills with
 * replaceRegion: when a picture changes. That is the answer here, on purpose. A texture on a buffer's memory is
 * kept in step by a copy each time it is given to an encoder, which for a picture that does not change is a copy
 * a frame for nothing: a tree of pictures took 7.0 ms a frame with such textures and 2.5 without, at 2560 x 1440.
 * ARCXE_METAL_LINEAR_TEXTURES=1 hands them out, for comparing.)
 */
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
                                   bytesPerImage:(NSUInteger)bytesPerImage
{
    const char *env = getenv("ARCXE_METAL_LINEAR_TEXTURES");

    if (env && env[0] == '1')
        return [self newTextureWithDescriptor:d offset:offset bytesPerRow:bytesPerRow];
    axm_trace("buffer %p: asked for a linear texture of %lu x %lu on its memory: no (the asker fills a texture of its own)", self,
              (unsigned long)d.width, (unsigned long)d.height);
    return nil;
}
@end

/* --- texture buffers ------------------------------------------------------------------------------------------ */

@implementation AXMTexelBuffer {
    NSString *_label;
}

+ (AXMTexelBuffer *)axmOn:(AXMBuffer *)buffer descriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset
              bytesPerRow:(NSUInteger)bytesPerRow
{
    const struct axm_format *f = axm_format(d.pixelFormat);
    const VkPhysicalDeviceLimits *l = &axm_vk_info()->limits;
    const MTLTextureUsage usage = d.usage != MTLTextureUsageUnknown ? d.usage : MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    const NSUInteger width = d.width;
    AXMTexelBuffer *t = [AXMTexelBuffer new];
    VkFormatProperties fp = { 0 };
    const char *why = NULL;

    if (f)
        axm_vk_format((VkFormat)f->vk, &fp);
    if (!f || (f->flags & (AXM_F_DEPTH | AXM_F_STENCIL | AXM_F_COMPRESSED | AXM_F_SRGB)) ||
        !(fp.bufferFeatures & VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT))
        why = "a pixel format the card does not read from a buffer, or one that is not in this driver";
    else if (!width || d.height > 1 || d.depth > 1 || d.mipmapLevelCount > 1 || d.sampleCount > 1 || d.arrayLength > 1)
        why = "it must be one row of texels: no height, levels, slices or samples";
    else if (width > l->maxTexelBufferElements)
        why = "more texels than the card reads from one buffer";
    else if (offset % [buffer->_dev minimumTextureBufferAlignmentForPixelFormat:d.pixelFormat])
        why = "an offset that is not a multiple of the device's alignment for it (minimumTextureBufferAlignmentForPixelFormat:)";
    else if (bytesPerRow && bytesPerRow < width * f->bytes)
        why = "a row shorter than the texture's";
    else if (offset > buffer->_b.size || width * f->bytes > buffer->_b.size - offset)
        why = "the buffer does not hold it";
    else if (axm_texel_view_create(buffer->_b.buf, (VkFormat)f->vk, offset, (uint64_t)width * f->bytes, &t->_view))
        why = "the card gave no view of the buffer";
    if (why) {
        axm_error("no texture buffer on a buffer's memory: %s (%s, %lu texels of %lu x %lu, offset %lu, rows of %lu, buffer of %llu bytes)",
                  why, f ? f->name : "?", (unsigned long)width, (unsigned long)d.height, (unsigned long)d.depth, (unsigned long)offset,
                  (unsigned long)bytesPerRow, (unsigned long long)buffer->_b.size);
        return nil;
    }
    t->_dev = buffer->_dev;
    t->_buffer = buffer;
    t->_f = f;
    t->_format = d.pixelFormat;
    t->_usage = usage;
    t->_options = d.resourceOptions;
    t->_offset = offset;
    t->_row = bytesPerRow ?: width * f->bytes;
    t->_width = (uint32_t)width;
    t->_storage = (usage & MTLTextureUsageShaderWrite) && (fp.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT);
    axm_trace("texture buffer %p: format %s, %lu texels on buffer %p at %lu, usage 0x%lx", t, f->name, (unsigned long)width, buffer,
              (unsigned long)offset, (unsigned long)usage);
    return t;
}

- (BOOL)isCompressed { return NO; }
- (void)dealloc { axm_texel_view_destroy(_view); }
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (void)setResponsibleProcess:(int)pid { }
- (int)responsibleProcess { return 0; }
- (MTLTextureType)textureType { return MTLTextureTypeTextureBuffer; }
- (MTLPixelFormat)pixelFormat { return _format; }
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return 1; }
- (NSUInteger)depth { return 1; }
- (NSUInteger)mipmapLevelCount { return 1; }
- (NSUInteger)sampleCount { return 1; }
- (NSUInteger)arrayLength { return 1; }
- (MTLTextureUsage)usage { return _usage; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)isDrawable { return NO; }
- (BOOL)isShareable { return NO; }
- (BOOL)allowGPUOptimizedContents { return NO; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (MTLTextureSwizzleChannels)swizzle
{
    return MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
}
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeUntracked; }
- (NSUInteger)allocatedSize { return (NSUInteger)_width * _f->bytes; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
/* MTLResource (macOS 14.4): the task the memory is to be counted against. WebKit's GPU process names the web page's
 * process so for every buffer and texture it makes. The driver's memory is the kernel extension's, which keeps no
 * count by task to move it to: there is nothing to hand over. */
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token { (void)task_id_token; return KERN_SUCCESS; }
- (id<MTLTexture>)parentTexture { return nil; }
- (NSUInteger)parentRelativeLevel { return 0; }
- (NSUInteger)parentRelativeSlice { return 0; }
/* (one the device made has a buffer of the driver's own, which is not the program's to see) */
- (id<MTLBuffer>)buffer { return _own ? nil : _buffer; }
- (NSUInteger)bufferOffset { return _own ? 0 : _offset; }
- (NSUInteger)bufferBytesPerRow { return _own ? 0 : _row; }
- (IOSurfaceRef)iosurface { return NULL; }
- (NSUInteger)iosurfacePlane { return 0; }
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (void)makeAliasable { }
- (BOOL)isAliasable { return NO; }
- (BOOL)isSparse { return NO; }
/* (no number: the heap of all textures holds images, and a function reaches a texture buffer only through a slot) */
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ 0 }; }

/* The texels `r` names, as bytes of the buffer; NULL for a region the row does not have or a buffer the CPU cannot see. */
- (uint8_t *)axmBytesOf:(MTLRegion)r level:(NSUInteger)level slice:(NSUInteger)slice
{
    if (level || slice || r.origin.y || r.origin.z || r.size.height != 1 || r.size.depth != 1 || !r.size.width ||
        r.origin.x >= _width || r.size.width > _width - r.origin.x || !_buffer->_b.map)
        return NULL;
    return (uint8_t *)_buffer->_b.map + _offset + r.origin.x * _f->bytes;
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
    const uint8_t *from = [self axmBytesOf:r level:level slice:slice];

    if (!bytes || !from) {
        axm_error("getBytes: a region a texture buffer does not have");
        return;
    }
    /* (what the card wrote into the buffer before is there when the command buffers that wrote it have completed:
     * as for the buffer's own contents) */
    memcpy(bytes, from, r.size.width * _f->bytes);
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level
{
    [self getBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:r mipmapLevel:level slice:0];
}

- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
          bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
{
    uint8_t *to = [self axmBytesOf:r level:level slice:slice];

    if (!bytes || !to) {
        axm_error("replaceRegion: a region a texture buffer does not have");
        return;
    }
    memcpy(to, bytes, r.size.width * _f->bytes);
}

- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bytesPerRow
{
    [self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0];
}

/* Another reading of the same bytes: the same row, in a format of texels as large. */
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format
{
    const struct axm_format *f = axm_format(format);
    MTLTextureDescriptor *d;

    if (!f || f->bytes != _f->bytes) {
        axm_error("no view of a texture buffer: a pixel format that is not in this driver, or of texels of another size");
        return nil;
    }
    d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:format width:_width resourceOptions:_options usage:_usage];
    AXMTexelBuffer *v = [AXMTexelBuffer axmOn:_buffer descriptor:d offset:_offset bytesPerRow:_row];
    if (v)
        v->_own = _own;
    return v;
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels
                                         slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)swizzle
{
    const MTLTextureSwizzleChannels same = self.swizzle;

    if (type != MTLTextureTypeTextureBuffer || levels.location || levels.length != 1 || slices.location || slices.length != 1 ||
        memcmp(&swizzle, &same, sizeof(same))) {
        axm_error("no view of a texture buffer: it can only be seen as what it is (one row, its channels in their order)");
        return nil;
    }
    return [self newTextureViewWithPixelFormat:format];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels
                                         slices:(NSRange)slices
{
    return [self newTextureViewWithPixelFormat:format textureType:type levels:levels slices:slices swizzle:self.swizzle];
}
@end

/* --- textures ------------------------------------------------------------------------------------------------- */

static VkImageViewType axm_view_type(MTLTextureType type)
{
    switch (type) {
    case MTLTextureType1D:              return VK_IMAGE_VIEW_TYPE_1D;
    case MTLTextureType1DArray:         return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case MTLTextureType2D:
    case MTLTextureType2DMultisample:   return VK_IMAGE_VIEW_TYPE_2D;
    case MTLTextureType2DArray:
    case MTLTextureType2DMultisampleArray: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case MTLTextureTypeCube:            return VK_IMAGE_VIEW_TYPE_CUBE;
    case MTLTextureTypeCubeArray:       return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case MTLTextureType3D:              return VK_IMAGE_VIEW_TYPE_3D;
    default:                            return VK_IMAGE_VIEW_TYPE_MAX_ENUM;
    }
}

static VkComponentSwizzle axm_swizzle(MTLTextureSwizzle s)
{
    switch (s) {
    case MTLTextureSwizzleZero:     return VK_COMPONENT_SWIZZLE_ZERO;
    case MTLTextureSwizzleOne:      return VK_COMPONENT_SWIZZLE_ONE;
    case MTLTextureSwizzleRed:      return VK_COMPONENT_SWIZZLE_R;
    case MTLTextureSwizzleGreen:    return VK_COMPONENT_SWIZZLE_G;
    case MTLTextureSwizzleBlue:     return VK_COMPONENT_SWIZZLE_B;
    case MTLTextureSwizzleAlpha:    return VK_COMPONENT_SWIZZLE_A;
    }
    return VK_COMPONENT_SWIZZLE_IDENTITY;
}

static VkComponentMapping axm_mapping(MTLTextureSwizzleChannels s)
{
    const VkComponentMapping m = { axm_swizzle(s.red), axm_swizzle(s.green), axm_swizzle(s.blue), axm_swizzle(s.alpha) };

    return m;
}

@implementation AXMTexture {
    NSString *_label;
    NSMutableDictionary<NSNumber *, NSNumber *> *_views;    /* the views made for attachments and for arguments of another shape */
}

- (BOOL)isCompressed { return (_f->flags & AXM_F_COMPRESSED) != 0; }

- (void)dealloc
{
    [_dev axmForgetTexture:_number];    /* (before its views go: the heap's slot is given another) */
    for (NSNumber *v in _views.allValues)
        axm_view_destroy((VkImageView)(uintptr_t)v.unsignedLongLongValue);
    axm_view_destroy(_view);
    if (!_parent)
        axm_image_destroy(&_i);
    if (_heap && !_aliasable)
        [_heap axmGiveBack:_heapOffset bytes:_heapBytes];
    /* (the display pipe is told that the surface's frame is no longer in this image, before the image goes: the
     * kext holds the memory for as long as a display still shows it) */
    if (_scanNamed && _surface)
        axm_pipe_scanout(IOSurfaceGetID(_surface), 0, 0, 0, 0);
    /* (the card lets go of the surface's pages before the surface is let go of) */
    if (_surfaceShared)
        axm_buffer_destroy(&_surfaceBuf);
    if (_surface)
        CFRelease(_surface);
}

/* Whether seeds are gone by (axm_surface.h). ARCXE_METAL_SURFACE_SEED=0: every use copies, as before. */
static bool axm_seeds_trusted(void)
{
    static _Atomic int on = -1;

    if (atomic_load(&on) < 0) {
        const char *e = getenv("ARCXE_METAL_SURFACE_SEED");

        atomic_store(&on, !(e && e[0] == '0' && !e[1]));
    }
    return atomic_load(&on) == 1;
}

- (bool)axmSurfaceStale:(uint32_t *)seed
{
    AXMTexture *root = _parent ?: self;

    *seed = root->_surface ? IOSurfaceGetSeed(root->_surface) : 0;
    @synchronized(root) {
        /* (the image is ahead of the surface's memory: its last frame was shown from the image and never copied
         * out, axm_pipe.h. What the memory holds is an older frame, which must not come back into the image.) */
        if (root->_pagesBehind)
            return false;
        return axm_surface_in_needed(root->_seedKnown, root->_seed, *seed, axm_seeds_trusted());
    }
}

- (void)axmSurfaceTook:(uint32_t)seed
{
    AXMTexture *root = _parent ?: self;

    @synchronized(root) {
        root->_seedKnown = true;
        root->_seed = seed;
    }
}

/*
 * This driver wrote the surface (the card copied the image into its pages, or the CPU did). Whoever else holds
 * the surface goes by its seed, so the seed is moved on: a lock for writing does that, and the CPU's way has
 * locked it so already. And what seed the image stands for is forgotten: the image is what the surface holds
 * now, but which of the surface's seeds that is cannot be said without a race against another writer, and a seed
 * that is not known only costs one copy at the next read.
 */
- (void)axmSurfaceWritten
{
    AXMTexture *root = _parent ?: self;

    if (!root->_surface)
        return;
    if (root->_surfaceShared && IOSurfaceLock(root->_surface, kIOSurfaceLockAvoidSync, NULL) == kIOReturnSuccess)
        IOSurfaceUnlock(root->_surface, kIOSurfaceLockAvoidSync, NULL);
    @synchronized(root) {
        root->_seedKnown = false;
    }
}

/* A texture whose texels are someone else's memory (a buffer's, an IOSurface's) is brought in step with it: `in`
 * that memory into the image, else the image into that memory. See newTextureWithDescriptor:offset:bytesPerRow:.
 * This is the way that waits: one command buffer of the driver's own, run at once. A command buffer that reads a
 * texture on a surface whose pages the card has does not come here (AXMCommands.m, axmIn:). */
- (void)axmLinear:(bool)in
{
    AXMTexture *root = _parent ?: self;
    AXMBuffer *b = root->_linear;
    const VkImage img = root->_img;
    uint32_t seed = 0;

    if ((!b && !root->_surface) || (in && atomic_load(&root->_linearWriters) > 0))
        return;
    /* a surface that has not changed since the image took its contents is not copied again */
    if (!b && in && ![root axmSurfaceStale:&seed]) {
        axm_stat(AXM_STAT_SURFACE_IN_SKIPPED, 1);
        return;
    }
    if (b) {
        const VkBufferImageCopy copy = { .bufferOffset = root->_linearOffset, .bufferRowLength = (uint32_t)(root->_linearRow / root->_f->bytes),
                                         .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                         .imageExtent = { root->_width, root->_height, 1 } };
        const VkBuffer buf = b->_b.buf;

        axm_run_now(in ? "a texture on a buffer's memory (the buffer's bytes into it)" : "a texture on a buffer's memory (into the buffer's bytes)",
                    ^(struct axm_cmd *c) {
            if (in)
                axm_cmd_copy_buffer_to_image(c, buf, img, &copy);
            else
                axm_cmd_copy_image_to_buffer(c, img, buf, &copy);
        });
        return;
    }
    /* an IOSurface whose pages the card has (axm_surface.h): the card copies, with the surface's rows */
    if (root->_surfaceShared) {
        const VkBufferImageCopy copy = [root axmSurfaceCopy];
        const VkBuffer buf = root->_surfaceBuf.buf;
        const bool ran = axm_run_now(in ? "a texture on an IOSurface (the card copies the surface's pages into it)" :
                                          "a texture on an IOSurface (the card copies it into the surface's pages)", ^(struct axm_cmd *c) {
            if (in)
                axm_cmd_copy_buffer_to_image(c, buf, img, &copy);
            else
                axm_cmd_copy_image_to_buffer(c, img, buf, &copy);
        });

        axm_stat(in ? AXM_STAT_SURFACE_IN : AXM_STAT_SURFACE_OUT, 1);
        if (in && ran)
            [root axmSurfaceTook:seed];
        else if (!in)
            [root axmSurfaceWritten];
        return;
    }
    /* an IOSurface: its rows are as long as it says; they go through a buffer of the card's with tight rows */
    const IOSurfaceRef surface = root->_surface;
    const size_t plane = root->_surfacePlane, tight = (size_t)root->_width * root->_f->bytes;
    const VkBufferImageCopy copy = { .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, .imageExtent = { root->_width, root->_height, 1 } };
    struct axm_buffer staging, *st = &staging;
    bool have;

    /* (from the pool the uploads use: a surface that goes this way does so for every frame it changes in) */
    uploads_init();
    @synchronized(g_upload_lock) {
        have = staging_get(st, tight * root->_height);
    }
    if (!have) {
        axm_error("a texture on an IOSurface: no buffer to carry its %zu bytes", tight * root->_height);
        return;
    }
    if (IOSurfaceLock(surface, in ? kIOSurfaceLockReadOnly : 0, in ? &seed : NULL) == kIOReturnSuccess) {
        const bool planar = IOSurfaceGetPlaneCount(surface) > 0;
        uint8_t *base = planar ? IOSurfaceGetBaseAddressOfPlane(surface, plane) : IOSurfaceGetBaseAddress(surface);
        const size_t row = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
        const size_t rows = MIN((size_t)root->_height, planar ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface));

        if (base && row >= tight) {
            if (in) {
                for (size_t y = 0; y < rows; y++)
                    memcpy((uint8_t *)st->map + y * tight, base + y * row, tight);
                /* (the seed is the one the surface had while it was locked for this read) */
                if (axm_run_now("a texture on an IOSurface (the surface's bytes into it)", ^(struct axm_cmd *c) {
                        axm_cmd_copy_buffer_to_image(c, st->buf, img, &copy);
                    }))
                    [root axmSurfaceTook:seed];
                axm_stat(AXM_STAT_SURFACE_IN, 1);
                axm_stat(AXM_STAT_SURFACE_IN_CPU, 1);
            } else if (axm_run_now("a texture on an IOSurface (into the surface's bytes)", ^(struct axm_cmd *c) {
                           axm_cmd_copy_image_to_buffer(c, img, st->buf, &copy);
                       })) {
                for (size_t y = 0; y < rows; y++)
                    memcpy(base + y * row, (const uint8_t *)st->map + y * tight, tight);
                axm_stat(AXM_STAT_SURFACE_OUT, 1);
            }
        }
        IOSurfaceUnlock(surface, in ? kIOSurfaceLockReadOnly : 0, NULL);
        if (!in)
            [root axmSurfaceWritten];
    }
    @synchronized(g_upload_lock) {
        staging_put(st);
    }
}
- (void)axmLinearIn { [self axmLinear:true]; }
- (void)axmLinearOut { [self axmLinear:false]; }

/* The copy between the image and the surface's pages (only for a texture whose surface is shared with the card). */
- (VkBufferImageCopy)axmSurfaceCopy
{
    AXMTexture *root = _parent ?: self;

    return (VkBufferImageCopy){ .bufferOffset = root->_surfacePlace.offset, .bufferRowLength = root->_surfacePlace.row_pixels,
                                .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
                                .imageExtent = { root->_width, root->_height, 1 } };
}

- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
/* (not public: which process a texture is counted against; Core Animation's renderer names the owner of a window's
 * contents. Nothing is counted per process here.) */
- (void)setResponsibleProcess:(int)pid { }
- (int)responsibleProcess { return 0; }
- (MTLTextureType)textureType { return _type; }
- (MTLPixelFormat)pixelFormat { return _format; }
- (NSUInteger)width { return _width; }
- (NSUInteger)height { return _height; }
- (NSUInteger)depth { return _depth; }
- (NSUInteger)mipmapLevelCount { return _levels; }
- (NSUInteger)sampleCount { return _samples; }
- (NSUInteger)arrayLength
{
    return _type == MTLTextureTypeCube || _type == MTLTextureTypeCubeArray ? _layers / 6 : _layers;
}
- (MTLTextureUsage)usage { return _usage; }
/* (what a layer's descriptor said of a drawable's texture; isDrawable is not public: Core Image asks it of a
 * texture it is to render into) */
- (BOOL)isFramebufferOnly { return (_parent ?: self)->_framebufferOnly; }
- (BOOL)isDrawable { return (_parent ?: self)->_drawable; }
- (BOOL)isShareable { return NO; }
- (BOOL)allowGPUOptimizedContents { return YES; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (MTLTextureSwizzleChannels)swizzle { return _swizzle; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeUntracked; }
- (NSUInteger)allocatedSize
{
    AXMTexture *root = _parent ?: self;

    return (NSUInteger)(root->_linear ? root->_linear->_b.size : root->_i.alloc);
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
/* MTLResource (macOS 14.4): the task the memory is to be counted against. WebKit's GPU process names the web page's
 * process so for every buffer and texture it makes. The driver's memory is the kernel extension's, which keeps no
 * count by task to move it to: there is nothing to hand over. */
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token { (void)task_id_token; return KERN_SUCCESS; }
- (id<MTLTexture>)parentTexture { return _parent; }
- (NSUInteger)parentRelativeLevel { return _parent ? _baseLevel - _parent->_baseLevel : 0; }
- (NSUInteger)parentRelativeSlice { return _parent ? _baseLayer - _parent->_baseLayer : 0; }
- (id<MTLBuffer>)buffer { return (_parent ?: self)->_linear; }
- (NSUInteger)bufferOffset { return (_parent ?: self)->_linearOffset; }
- (NSUInteger)bufferBytesPerRow { return (_parent ?: self)->_linearRow; }
- (IOSurfaceRef)iosurface
{
    axm_trace("texture %p: asked for its IOSurface (%p)", self, (_parent ?: self)->_surface);
    return (_parent ?: self)->_surface;
}
- (NSUInteger)iosurfacePlane { return (_parent ?: self)->_surfacePlane; }
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (id<MTLHeap>)heap { return (_parent ?: self)->_heap; }
- (NSUInteger)heapOffset { return (NSUInteger)(_parent ?: self)->_heapOffset; }
- (void)makeAliasable
{
    if (_heap && !_aliasable) {
        _aliasable = true;
        [_heap axmGiveBack:_heapOffset bytes:_heapBytes];
    }
}
- (BOOL)isAliasable { return (_parent ?: self)->_aliasable; }
- (BOOL)isSparse { return NO; }
/* The number an argument buffer holds of it: its slot in the heap of all textures (AXMArgument.m). */
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ _number }; }

- (void)axmHeapViews:(VkImageView *)sampled storage:(VkImageView *)storage
{
    const VkImageUsageFlags usage = (_parent ?: self)->_i.d.usage;
    const bool cube = _viewType == VK_IMAGE_VIEW_TYPE_CUBE || _viewType == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;

    *sampled = (usage & VK_IMAGE_USAGE_SAMPLED_BIT) ? _view : VK_NULL_HANDLE;
    /* (a cube is written as the array of its faces) */
    *storage = !(usage & VK_IMAGE_USAGE_STORAGE_BIT) ? VK_NULL_HANDLE : cube ? [self axmViewForDim:AXM_DIM_2D arrayed:true] : _view;
}

/* A view kept with the texture: made the first time it is asked for. */
- (VkImageView)axmCachedView:(uint64_t)key type:(VkImageViewType)type aspects:(VkImageAspectFlags)aspects level:(uint32_t)level
                      levels:(uint32_t)levels layer:(uint32_t)layer layers:(uint32_t)layers swizzled:(bool)swizzled
{
    @synchronized(self) {
        NSNumber *have = _views[@(key)];
        VkImageView view = VK_NULL_HANDLE;

        if (have)
            return (VkImageView)(uintptr_t)have.unsignedLongLongValue;
        const VkComponentMapping m = axm_mapping(_swizzle);
        if (axm_view_create(_img, type, (VkFormat)_f->vk, aspects, _baseLevel + level, levels, _baseLayer + layer, layers,
                            swizzled ? &m : NULL, &view))
            return VK_NULL_HANDLE;
        if (!_views)
            _views = [NSMutableDictionary new];
        _views[@(key)] = @((unsigned long long)(uintptr_t)view);
        return view;
    }
}

- (VkImageView)axmAttachmentViewOfLevel:(NSUInteger)level slice:(NSUInteger)slice plane:(NSUInteger)plane
{
    /* a depth plane of a 3D texture is a layer of it for this purpose (the image was made so) */
    const uint32_t layer = (uint32_t)(_type == MTLTextureType3D ? plane : slice);
    const uint32_t limit = _type == MTLTextureType3D ? axm_mip_size(_depth, (uint32_t)level) : _layers;

    if (level >= _levels || layer >= limit)
        return VK_NULL_HANDLE;
    return [self axmCachedView:(uint64_t)level | (uint64_t)layer << 8 type:VK_IMAGE_VIEW_TYPE_2D aspects:_aspects level:(uint32_t)level
                        levels:1 layer:layer layers:1 swizzled:false];
}

/*
 * Several layers of one level as the attachment of a layered pass (renderTargetArrayLength): the slices of an
 * array, the faces of a cube, the depth planes of a 3D texture, from `first` on. A vertex function says which one
 * a primitive goes to ([[render_target_array_index]]). *count: how many are asked for, and how many there are.
 */
- (VkImageView)axmLayeredViewOfLevel:(NSUInteger)level first:(NSUInteger)first count:(uint32_t *)count
{
    const uint32_t limit = _type == MTLTextureType3D ? axm_mip_size(_depth, (uint32_t)level) : _layers;

    if (level >= _levels || first >= limit || !*count)
        return VK_NULL_HANDLE;
    if (*count > limit - (uint32_t)first)
        *count = limit - (uint32_t)first;
    return [self axmCachedView:1ull << 60 | (uint64_t)level | (uint64_t)first << 8 | (uint64_t)*count << 32 type:VK_IMAGE_VIEW_TYPE_2D_ARRAY
                       aspects:_aspects level:(uint32_t)level levels:1 layer:(uint32_t)first layers:*count swizzled:false];
}

/* One aspect (depth, or stencil) of one level and slice, as a shader of the driver's own reads it. */
- (VkImageView)axmSampleView:(VkImageAspectFlags)aspect level:(NSUInteger)level slice:(NSUInteger)slice
{
    if (level >= _levels || slice >= _layers || !(_aspects & aspect) || !((_parent ?: self)->_i.d.usage & VK_IMAGE_USAGE_SAMPLED_BIT))
        return VK_NULL_HANDLE;
    return [self axmCachedView:1ull << 61 | (uint64_t)aspect << 32 | (uint64_t)level | (uint64_t)slice << 8 type:VK_IMAGE_VIEW_TYPE_2D
                       aspects:aspect level:(uint32_t)level levels:1 layer:(uint32_t)slice layers:1 swizzled:false];
}

- (VkImageView)axmViewForDim:(uint8_t)dim arrayed:(bool)arrayed
{
    const VkImageViewType want = dim == AXM_DIM_3D ? VK_IMAGE_VIEW_TYPE_3D :
                                 dim == AXM_DIM_CUBE ? (arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE) :
                                 dim == AXM_DIM_1D ? (arrayed ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D) :
                                 arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;

    if (want == _viewType)
        return _view;
    /* the same layers seen another way: a cube as an array of its faces (a kernel that writes a cube), an array's
     * first layer as a plain texture, a plain texture as an array of one */
    const bool flat = (want == VK_IMAGE_VIEW_TYPE_2D || want == VK_IMAGE_VIEW_TYPE_2D_ARRAY) && _type != MTLTextureType3D &&
                      _type != MTLTextureType1D && _type != MTLTextureType1DArray;
    if (!flat)
        return _view;                   /* (a texture of another kind than the shader declares: the program's error) */
    return [self axmCachedView:1ull << 62 | want type:want aspects:_viewAspects level:0 levels:_levels layer:0
                        layers:want == VK_IMAGE_VIEW_TYPE_2D ? 1 : _layers swizzled:true];
}

- (bool)axmRegionOk:(MTLRegion)r level:(NSUInteger)level slice:(NSUInteger)slice
{
    return _samples == 1 && [self axmRegionOkAnySamples:r level:level slice:slice];
}

- (bool)axmRegionOkAnySamples:(MTLRegion)r level:(NSUInteger)level slice:(NSUInteger)slice
{
    if (level >= _levels || slice >= (_type == MTLTextureType3D ? 1 : _layers))
        return false;
    const NSUInteger w = axm_mip_size(_width, (uint32_t)level), h = axm_mip_size(_height, (uint32_t)level),
                     d = axm_mip_size(_depth, (uint32_t)level);
    return r.size.width && r.size.height && r.size.depth && r.origin.x < w && r.origin.y < h && r.origin.z < d &&
           r.size.width <= w - r.origin.x && r.size.height <= h - r.origin.y && r.size.depth <= d - r.origin.z;
}

- (VkBufferImageCopy)axmCopyOf:(MTLRegion)r level:(NSUInteger)level slice:(NSUInteger)slice
{
    const VkBufferImageCopy c = { .imageSubresource = { _viewAspects, _baseLevel + (uint32_t)level, _baseLayer + (uint32_t)slice, 1 },
                                  .imageOffset = { (int32_t)r.origin.x, (int32_t)r.origin.y, (int32_t)r.origin.z },
                                  .imageExtent = { (uint32_t)r.size.width, (uint32_t)r.size.height, (uint32_t)r.size.depth } };

    return c;
}

/*
 * The pixels as the card has them now: copied into a buffer the CPU can see, after everything committed before.
 * (A managed texture has no second copy in system memory here, so what a program reads is always up to date,
 * with or without a synchronize.)
 */
- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
      fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
{
    struct axm_copy_layout tight;

    axm_trace("texture %p: getBytes of %lu x %lu at %lu, %lu, level %lu, slice %lu", self, (unsigned long)r.size.width, (unsigned long)r.size.height,
              (unsigned long)r.origin.x, (unsigned long)r.origin.y, (unsigned long)level, (unsigned long)slice);
    struct axm_buffer staging;
    struct axm_buffer *st = &staging;
    bool have = false;

    /* (the buffer the card copies into: one of the pool the uploads use, where a new one for every call was a
     * megabyte of fresh memory made, mapped and given back for every megabyte read) */
    uploads_init();
    if (bytes && [self axmRegionOk:r level:level slice:slice] &&
        axm_copy_layout(_f, AXM_ASPECT_ALL, r.size.width, r.size.height, r.size.depth, 0, 0, &tight)) {
        @synchronized(g_upload_lock) {
            have = staging_get(st, tight.bytes);
        }
    }
    if (!have) {
        axm_error("getBytes: a region, level or slice this texture does not have, or a format with no one layout in memory");
        return;
    }
    [self axmLinearIn];
    const NSUInteger rows = (r.size.height + _f->block - 1) / _f->block;
    const NSUInteger row_bytes = (NSUInteger)(tight.bytes / (rows * r.size.depth));
    const VkBufferImageCopy copy = [self axmCopyOf:r level:level slice:slice];
    const VkImage img = _img;

    if (!bytesPerRow)
        bytesPerRow = row_bytes;
    if (!bytesPerImage)
        bytesPerImage = bytesPerRow * rows;
    if (bytesPerRow >= row_bytes && axm_run_now("getBytes", ^(struct axm_cmd *c) { axm_cmd_copy_image_to_buffer(c, img, st->buf, &copy); })) {
        for (NSUInteger z = 0; z < r.size.depth; z++)
            for (NSUInteger y = 0; y < rows; y++)
                memcpy((uint8_t *)bytes + z * bytesPerImage + y * bytesPerRow,
                       (const uint8_t *)st->map + (z * rows + y) * row_bytes, row_bytes);
    }
    @synchronized(g_upload_lock) {
        staging_put(st);
    }
}

- (void)getBytes:(void *)bytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level
{
    [self getBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:r mipmapLevel:level slice:0];
}

- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)bytes
          bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage
{
    axm_trace("texture %p: replaceRegion of %lu x %lu at %lu, %lu, level %lu, slice %lu", self, (unsigned long)r.size.width, (unsigned long)r.size.height,
              (unsigned long)r.origin.x, (unsigned long)r.origin.y, (unsigned long)level, (unsigned long)slice);
    struct axm_copy_layout tight;
    struct axm_buffer staging;
    struct axm_buffer *st = &staging;
    AXMTexture *root = _parent ?: self;

    if (!bytes || ![self axmRegionOk:r level:level slice:slice] ||
        !axm_copy_layout(_f, AXM_ASPECT_ALL, r.size.width, r.size.height, r.size.depth, 0, 0, &tight)) {
        axm_error("replaceRegion: a region, level or slice this texture does not have, or a format with no one layout in memory");
        return;
    }
    const NSUInteger rows = (r.size.height + _f->block - 1) / _f->block;
    const NSUInteger row_bytes = (NSUInteger)(tight.bytes / (rows * r.size.depth));
    const VkBufferImageCopy copy = [self axmCopyOf:r level:level slice:slice];
    const VkImage img = _img;

    if (!bytesPerRow)
        bytesPerRow = row_bytes;
    if (!bytesPerImage)
        bytesPerImage = bytesPerRow * rows;
    if (bytesPerRow < row_bytes) {
        axm_error("replaceRegion: rows of %lu bytes do not hold the region's %lu", (unsigned long)bytesPerRow, (unsigned long)row_bytes);
        return;
    }
    /* A texture with an image of its own and nothing else to keep in step: the copy is handed to the card and not
     * waited for (AXMUpload, above). */
    if (!root->_linear && !root->_surface) {
        AXMUpload *u = [AXMUpload new];
        bool sent = false;

        axm_uploads_reap(false);
        @synchronized(g_upload_lock) {
            if (staging_get(&u->_staging, tight.bytes)) {
                for (NSUInteger z = 0; z < r.size.depth; z++)
                    for (NSUInteger y = 0; y < rows; y++)
                        memcpy((uint8_t *)u->_staging.map + (z * rows + y) * row_bytes,
                               (const uint8_t *)bytes + z * bytesPerImage + y * bytesPerRow, row_bytes);
                if (!axm_cmd_begin(&u->_c)) {
                    axm_cmd_barrier(&u->_c);
                    axm_cmd_copy_buffer_to_image(&u->_c, u->_staging.buf, img, &copy);
                    if (axm_cmd_submit(&u->_c) == VK_SUCCESS) {
                        u->_texture = root;
                        [g_uploads addObject:u];
                        sent = true;
                    } else {
                        axm_cmd_free(&u->_c);
                    }
                }
                if (!sent)
                    staging_put(&u->_staging);
            }
        }
        if (!sent)
            axm_error("replaceRegion: the bytes could not be handed to the card");
        /* (not without end: when many are on their way, the oldest are waited for) */
        if (g_uploads.count > AXM_UPLOADS_MOST)
            axm_uploads_reap(true);
        return;
    }
    if (axm_buffer_create(st, tight.bytes)) {
        axm_error("replaceRegion: no buffer to carry %llu bytes", (unsigned long long)tight.bytes);
        return;
    }
    {
        for (NSUInteger z = 0; z < r.size.depth; z++)
            for (NSUInteger y = 0; y < rows; y++)
                memcpy((uint8_t *)st->map + (z * rows + y) * row_bytes,
                       (const uint8_t *)bytes + z * bytesPerImage + y * bytesPerRow, row_bytes);
        [self axmLinearIn];             /* (a texture on a buffer's memory: what the rest of it is, first) */
        axm_run_now("replaceRegion", ^(struct axm_cmd *c) { axm_cmd_copy_buffer_to_image(c, st->buf, img, &copy); });
        [self axmLinearOut];
    }
    axm_buffer_destroy(st);
}

- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)level withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bytesPerRow
{
    [self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bytesPerRow bytesPerImage:0];
}

/* --- views of a texture --- */

/* Another texture object on the same image: other levels and slices, another kind, another reading of its bits. */
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels
                                         slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)swizzle
{
    AXMTexture *root = _parent ?: self;
    const bool cube = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
    const bool stencil_view = (format == MTLPixelFormatX32_Stencil8 || format == MTLPixelFormatX24_Stencil8) &&
                              (_f->flags & AXM_F_STENCIL);
    const struct axm_format *f = stencil_view ? _f : axm_format(format);
    const VkImageViewType vt = axm_view_type(type);
    AXMTexture *v = [AXMTexture new];
    const char *why = NULL;

    if (!f)
        why = "a pixel format that is not in this driver";
    else if (vt == VK_IMAGE_VIEW_TYPE_MAX_ENUM)
        why = "a texture type that is not in this driver";
    else if (!levels.length || levels.location >= _levels || levels.length > _levels - levels.location)
        why = "levels the texture does not have";
    else if (!slices.length || slices.location >= _layers || slices.length > _layers - slices.location || (cube && slices.length % 6))
        why = "slices the texture does not have";
    else if ((type == MTLTextureType3D) != (_type == MTLTextureType3D) ||
             (type == MTLTextureType2DMultisample) != (_type == MTLTextureType2DMultisample))
        why = "a 3D or multisampled texture can only be seen as what it is";
    else if (f != _f && f != axm_format_srgb_pair(_f) &&
             (!(root->_usage & MTLTextureUsagePixelFormatView) || f->bytes != _f->bytes || f->block != _f->block ||
              ((f->flags | _f->flags) & (AXM_F_DEPTH | AXM_F_STENCIL))))
        why = "a pixel format the texture cannot be seen as (another size, or the texture was not made for views)";
    if (why) {
        axm_error("no texture view: %s", why);
        return nil;
    }
    v->_parent = root;
    v->_dev = _dev;
    v->_f = f;
    v->_img = _img;
    v->_type = type;
    v->_viewType = vt;
    v->_format = format;
    v->_usage = _usage;
    v->_options = _options;
    v->_swizzle = swizzle;
    v->_baseLevel = _baseLevel + (uint32_t)levels.location;
    v->_baseLayer = _baseLayer + (uint32_t)slices.location;
    v->_levels = (uint32_t)levels.length;
    v->_layers = (uint32_t)slices.length;
    v->_samples = _samples;
    v->_width = axm_mip_size(_width, (uint32_t)levels.location);
    v->_height = axm_mip_size(_height, (uint32_t)levels.location);
    v->_depth = axm_mip_size(_depth, (uint32_t)levels.location);
    v->_aspects = stencil_view ? VK_IMAGE_ASPECT_STENCIL_BIT : _aspects;
    v->_viewAspects = stencil_view ? VK_IMAGE_ASPECT_STENCIL_BIT : _viewAspects;
    const VkComponentMapping m = axm_mapping(swizzle);
    if (axm_view_create(v->_img, vt, (VkFormat)f->vk, v->_viewAspects, v->_baseLevel, v->_levels, v->_baseLayer, v->_layers, &m,
                        &v->_view)) {
        axm_error("no texture view: the card refused it (format %s as %s)", _f->name, f->name);
        return nil;
    }
    v->_number = [_dev axmNumberTexture:v];
    return v;
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format textureType:(MTLTextureType)type levels:(NSRange)levels
                                         slices:(NSRange)slices
{
    return [self newTextureViewWithPixelFormat:format textureType:type levels:levels slices:slices swizzle:_swizzle];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)format
{
    return [self newTextureViewWithPixelFormat:format textureType:_type levels:NSMakeRange(0, _levels) slices:NSMakeRange(0, _layers)
                                       swizzle:_swizzle];
}
@end

/*
 * What a texture is for. A descriptor may leave it open (MTLTextureUsageUnknown, which is 0): the texture can then
 * be read, written and drawn into, and seen in another pixel format, and it says so itself: on Apple's device its
 * `usage` reads 0x17, not 0. Core Image asks a texture's usage before it makes a picture of it, and SpriteKit makes
 * the textures its effect nodes draw into without naming a usage.
 */
static MTLTextureUsage axm_texture_usage(MTLTextureUsage asked)
{
    return asked != MTLTextureUsageUnknown ? asked :
           MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
}

@implementation AXMDevice (Textures)

/* What Vulkan image a texture descriptor asks for; NULL, or why there cannot be one. */
- (const char *)axmImage:(struct axm_image_desc *)out of:(MTLTextureDescriptor *)d
{
    const struct axm_format *f = axm_format(d.pixelFormat);
    const MTLTextureType type = d.textureType;
    const VkImageViewType vt = axm_view_type(type);
    const bool cube = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;
    const bool array = type == MTLTextureType1DArray || type == MTLTextureType2DArray || type == MTLTextureTypeCubeArray;
    const bool ms = type == MTLTextureType2DMultisample;
    /* MTLTextureUsageUnknown: the texture may be used in every way (axm_texture_usage) */
    const bool unknown = d.usage == MTLTextureUsageUnknown;
    const MTLTextureUsage usage = axm_texture_usage(d.usage);
    struct axm_image_desc id = { 0 };
    VkFormatProperties fp;

    memset(out, 0, sizeof(*out));
    if (!f)
        return "a pixel format that is not in this driver";
    if (vt == VK_IMAGE_VIEW_TYPE_MAX_ENUM || type == MTLTextureType2DMultisampleArray)
        return "a texture type that is not in this driver";
    axm_vk_format((VkFormat)f->vk, &fp);
    const VkFormatFeatureFlags can = fp.optimalTilingFeatures;
    const bool ds = f->flags & (AXM_F_DEPTH | AXM_F_STENCIL);

    id.type = type == MTLTextureType3D ? VK_IMAGE_TYPE_3D :
              type == MTLTextureType1D || type == MTLTextureType1DArray ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D;
    id.format = (VkFormat)f->vk;
    id.width = (uint32_t)d.width;
    id.height = id.type == VK_IMAGE_TYPE_1D ? 1 : (uint32_t)d.height;
    id.depth = type == MTLTextureType3D ? (uint32_t)d.depth : 1;
    id.levels = (uint32_t)MAX(d.mipmapLevelCount, 1u);
    id.layers = (uint32_t)(array ? MAX(d.arrayLength, 1u) : 1) * (cube ? 6 : 1);
    id.samples = ms ? (uint32_t)MAX(d.sampleCount, 1u) : 1;
    id.aspects = ds ? ((f->flags & AXM_F_DEPTH ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (f->flags & AXM_F_STENCIL ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)) :
                      VK_IMAGE_ASPECT_COLOR_BIT;
    id.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((can & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) && (!ds || ms || unknown || (d.usage & MTLTextureUsageShaderRead)))
        id.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    /* what can be drawn into may be drawn into: a resolve target, and the target of a generated mipmap, are */
    if (ds && (can & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
        id.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    else if (!ds && !(f->flags & AXM_F_COMPRESSED) && (can & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
        id.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    /* (not a multisampled one: Metal's shading language has no write to such a texture, the card makes no such
     * image, and programs name the usage all the same: ANGLE gives every texture of a WebGL context all three) */
    if ((usage & MTLTextureUsageShaderWrite) && (can & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) && !ms)
        id.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (cube)
        id.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (type == MTLTextureType3D && (id.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT))
        id.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;       /* a pass draws into one depth plane */
    if (!ds && ((usage & MTLTextureUsagePixelFormatView) || axm_format_srgb_pair(f)))
        id.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    *out = id;
    if (!can)
        return "the card has not this pixel format";
    /* (a texture that is not said to be for anything is for whatever its format allows, and is refused for none
     * of it) */
    if (!unknown && (d.usage & MTLTextureUsageRenderTarget) &&
        !(id.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)))
        return "the card cannot draw into this pixel format";
    /* (a usage of "shader write" for a format with depth or stencil is taken and means nothing: no function can
     * write such a texture, and programs name the usage all the same; Apple's device makes the texture too) */
    /* (nor is an sRGB format refused for it: no Mac's card that is not Apple's writes one from a
     * function, and programs name all three usages all the same. AvatarKit, the Memoji pictures of Contacts and
     * Messages, makes its snapshot's RGBA8Unorm_sRGB target so and divides by the nil texture's width. A function
     * that does write such a texture is told at the draw or dispatch, as for every texture not made for it.) */
    if (!unknown && (d.usage & MTLTextureUsageShaderWrite) && !(id.usage & VK_IMAGE_USAGE_STORAGE_BIT) && !ds && !ms &&
        !(f->flags & AXM_F_SRGB))
        return "the card cannot write this pixel format from a shader";
    if (!id.width || !id.height || !id.depth || id.levels > axm_mip_levels(id.width, id.height, id.depth))
        return "a size of nothing, or more levels than the size has";
    if (!axm_vk_image_ok(id.format, id.type, id.usage, id.flags, id.samples, NULL))
        return "the card cannot make a texture of this format, kind, usage and sample count";
    return NULL;
}

/* The texture, in memory of its own, or in a heap: where the heap finds room, or (place) where the program says. */
- (AXMTexture *)axmTextureWithDescriptor:(MTLTextureDescriptor *)d heap:(AXMHeap *)heap place:(const uint64_t *)place
{
    return [self axmTextureWithDescriptor:d heap:heap place:place scanout:false];
}

- (AXMTexture *)axmTextureWithDescriptor:(MTLTextureDescriptor *)d heap:(AXMHeap *)heap place:(const uint64_t *)place scanout:(bool)scanout
{
    const struct axm_format *f = axm_format(d.pixelFormat);
    const MTLTextureType type = d.textureType;
    struct axm_image_desc id;
    AXMTexture *t = [AXMTexture new];
    uint64_t offset = 0, bytes = 0, align = 1;
    char err[256] = "";
    const char *why = [self axmImage:&id of:d];
    bool failed = why != NULL;

    if (!failed && heap) {
        @synchronized(heap) {
            if (axm_image_needs(&id, &bytes, &align) || (place && (*place % align || axm_heap_place(&heap->_ranges, *place, bytes))) ||
                (!place && axm_heap_alloc(&heap->_ranges, bytes, align, &offset))) {
                why = place ? "the heap has not that place for it (beyond its size, or not aligned as the texture must be)" :
                              "the heap has no room for it";
                failed = true;
            } else if (place) {
                offset = *place;
            }
        }
        /* (a place the program named: what lies there is the program's, and is left as it is) */
        id.placed = place != NULL;
        if (!failed && axm_image_create_in(&t->_i, &id, &heap->_m, offset, err, sizeof(err))) {
            [heap axmGiveBack:offset bytes:bytes];
            failed = true;
        }
    } else if (!failed) {
        /* an image a display plane can read, if the card makes one of this kind; else, and if that fails, the
         * image any texture has */
        id.scanout = scanout && id.type == VK_IMAGE_TYPE_2D && axm_vk_scanout_possible() &&
                     axm_vk_image_ok_linear(id.format, id.type, id.usage, id.flags);
        failed = axm_image_create(&t->_i, &id, err, sizeof(err)) != 0;
        if (failed && id.scanout) {
            id.scanout = false;
            failed = axm_image_create(&t->_i, &id, err, sizeof(err)) != 0;
        }
    }
    if (failed) {
        axm_error("no texture: %s (%s, type %lu, %lu x %lu x %lu, %lu levels, %lu slices, %lu samples, usage %#lx)", why ? why : err,
                  f ? f->name : "?", (unsigned long)type, (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.depth,
                  (unsigned long)d.mipmapLevelCount, (unsigned long)d.arrayLength, (unsigned long)d.sampleCount, (unsigned long)d.usage);
        return nil;
    }
    const bool ds = f->flags & (AXM_F_DEPTH | AXM_F_STENCIL);
    t->_dev = self;
    t->_f = f;
    t->_img = t->_i.img;
    t->_type = type;
    t->_viewType = axm_view_type(type);
    t->_format = d.pixelFormat;
    t->_usage = axm_texture_usage(d.usage);
    t->_options = d.resourceOptions;
    t->_swizzle = d.swizzle;
    t->_width = id.width;
    t->_height = id.height;
    t->_depth = id.depth;
    t->_levels = id.levels;
    t->_layers = id.layers;
    t->_samples = id.samples;
    t->_aspects = id.aspects;
    t->_viewAspects = !ds ? VK_IMAGE_ASPECT_COLOR_BIT : (f->flags & AXM_F_DEPTH) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
    if (heap) {
        t->_heap = heap;
        t->_heapOffset = offset;
        t->_heapBytes = bytes;
    }
    const VkComponentMapping m = axm_mapping(t->_swizzle);
    if (axm_view_create(t->_img, t->_viewType, id.format, t->_viewAspects, 0, id.levels, 0, id.layers, &m, &t->_view)) {
        axm_error("no texture: the card gave no view of it (%s)", f->name);
        return nil;
    }
    t->_number = [self axmNumberTexture:t];
    return t;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d
{
    /* A texture buffer with no buffer named: one of the driver's own under it, which reads as zeroes when new. */
    if (d.textureType == MTLTextureTypeTextureBuffer) {
        const struct axm_format *f = axm_format(d.pixelFormat);
        const NSUInteger bytes = f && d.width <= self.maxBufferLength / f->bytes ? d.width * f->bytes : 0;
        AXMBuffer *under = bytes ? (AXMBuffer *)[self newBufferWithLength:bytes options:d.resourceOptions & ~MTLResourceStorageModeMask] : nil;
        AXMTexelBuffer *t = under ? [AXMTexelBuffer axmOn:under descriptor:d offset:0 bytesPerRow:bytes] : nil;

        if (!under)
            axm_error("no texture buffer: a pixel format that is not in this driver, or no buffer of its size (%lu texels)", (unsigned long)d.width);
        if (t)
            t->_own = true;
        return t;
    }
    id<MTLTexture> made = [self axmTextureWithDescriptor:d heap:nil place:NULL];

    axm_trace("texture %p: format %lu, type %lu, %lu x %lu x %lu, %lu levels, %lu slices, %lu samples, usage 0x%lx, storage %lu", made,
              (unsigned long)d.pixelFormat, (unsigned long)d.textureType, (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.depth,
              (unsigned long)d.mipmapLevelCount, (unsigned long)d.arrayLength, (unsigned long)d.sampleCount, (unsigned long)d.usage,
              (unsigned long)d.storageMode);
    return made;
}

/*
 * A texture on an IOSurface (what Core Image, Core Video and a layer hand a device). The surface's memory is the
 * system's; the texture has an image of its own on the card, and the two are kept in step as a texture on a
 * buffer's memory is (AXMBuffer newTextureWithDescriptor:offset:bytesPerRow:): the surface's bytes into the image
 * when the texture is given to an encoder, the image into the surface's bytes when a command buffer that wrote it
 * has ended. So whoever reads the surface after a command buffer has completed sees what was drawn; nothing is
 * shared while the card is drawing.
 */
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane
{
    const struct axm_format *f = axm_format(d.pixelFormat);

    axm_trace("texture on an IOSurface %p plane %lu: format %lu, %lu x %lu, usage 0x%lx", surface, (unsigned long)plane, (unsigned long)d.pixelFormat,
              (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.usage);
    MTLTextureDescriptor *own = [d copy];
    const char *why = NULL;

    if (!surface)
        why = "no surface";
    else if (!f || (f->flags & (AXM_F_DEPTH | AXM_F_STENCIL | AXM_F_COMPRESSED)))
        why = "a pixel format that has depth, stencil or blocks, or is not in this driver";
    else if (d.textureType != MTLTextureType2D || d.mipmapLevelCount > 1 || d.sampleCount > 1 || d.arrayLength > 1 || !d.width || !d.height)
        why = "it must be a 2D texture of one level, one slice and one sample";
    else {
        const bool planar = IOSurfaceGetPlaneCount(surface) > 0;
        const size_t w = planar ? IOSurfaceGetWidthOfPlane(surface, plane) : IOSurfaceGetWidth(surface);
        const size_t h = planar ? IOSurfaceGetHeightOfPlane(surface, plane) : IOSurfaceGetHeight(surface);
        const size_t row = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);

        if ((planar && plane >= IOSurfaceGetPlaneCount(surface)) || (!planar && plane) || d.width > w || d.height > h || row < d.width * f->bytes)
            why = "the surface has not that plane, or is smaller than the texture, or its rows are shorter than the texture's";
    }
    if (why) {
        axm_error("no texture on an IOSurface: %s", why);
        return nil;
    }
    /*
     * A second texture on a surface that has one already is a view of that one: the two are then the same image on
     * the card, as on Apple's device they are the same memory. Core Image writes a surface through one texture and
     * reads it through another in the next command, before anything has completed (its sunbeams filter: a piece
     * of its noise copied into a surface, and sampled); with an image each, the second saw the surface as it was
     * before. (A texture of another size than the first, or of a format the first cannot be seen as, has its own.)
     */
    static NSMapTable<NSNumber *, AXMTexture *> *on_surfaces;
    static dispatch_once_t once;
    NSNumber *key = @(((uint64_t)IOSurfaceGetID(surface) << 8) | (plane & 0xff));

    dispatch_once(&once, ^{
        on_surfaces = [NSMapTable strongToWeakObjectsMapTable];
    });
    @synchronized(on_surfaces) {
        AXMTexture *first = [on_surfaces objectForKey:key];

        if (first && first->_dev == self && first->_surface == surface && first->_width == d.width && first->_height == d.height &&
            (first->_f == f || axm_format_srgb_pair(first->_f) == f)) {
            AXMTexture *same = (AXMTexture *)[first newTextureViewWithPixelFormat:d.pixelFormat];

            if (same) {
                same->_usage = axm_texture_usage(d.usage);
                same->_options = d.resourceOptions;
                return same;
            }
        }
    }
    own.textureType = MTLTextureType2D;
    own.storageMode = MTLStorageModePrivate;
    /* (for every use its format allows: a later texture on the same surface may be for another than this one) */
    own.usage = MTLTextureUsageUnknown;
    /*
     * Frames shown where they were drawn (axm_pipe.h): in the compositor, with a kext that flips, a texture the
     * compositor draws into, on the whole of a plain surface of four-byte pixels whose rows a display plane can
     * take, gets an image that plane can read. Whether the surface is one of a display's is not known here; the
     * display pipe says so when it has been handed the surface, and only then is the image named to it.
     */
    const bool scanout = axm_pipe_flips() && IOSurfaceGetPlaneCount(surface) <= 1 && plane == 0 &&
                         (d.pixelFormat == MTLPixelFormatBGRA8Unorm || d.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) &&
                         (d.usage == MTLTextureUsageUnknown || (d.usage & MTLTextureUsageRenderTarget)) &&
                         d.width == IOSurfaceGetWidth(surface) && d.height == IOSurfaceGetHeight(surface) &&
                         d.width * 4 % 64 == 0 && d.mipmapLevelCount <= 1 && d.sampleCount <= 1;
    AXMTexture *t = [self axmTextureWithDescriptor:own heap:nil place:NULL scanout:scanout];
    if (!t)
        return nil;
    t->_scanCapable = t->_i.d.scanout && t->_i.scan_address && t->_i.scan_row >= t->_width * 4 && t->_i.scan_row % 64 == 0;
    if (scanout)
        axm_trace("texture %p on IOSurface %#x: %s (rows of %u bytes)", t, IOSurfaceGetID(surface),
                  t->_scanCapable ? "its image is one a display plane can read" : "no image a display plane can read was made",
                  t->_i.scan_row);
    t->_usage = axm_texture_usage(d.usage);
    t->_options = d.resourceOptions;
    t->_surface = (IOSurfaceRef)CFRetain(surface);
    t->_surfacePlane = plane;
    /* what a layer says of a drawable's texture (the descriptor's properties for it are not public) */
    if ([d respondsToSelector:@selector(framebufferOnly)])
        t->_framebufferOnly = [(id)d framebufferOnly];
    if ([d respondsToSelector:@selector(isDrawable)])
        t->_drawable = [(id)d isDrawable];
    /*
     * The surface's own pages for the card (axm_surface.h). The surface's memory is mapped into this process once
     * and stays where it is for as long as the surface is held, which is as long as the texture lives.
     * ARCXE_METAL_SURFACE_COPY=1 keeps the older way, through the CPU, for comparison.
     */
    const char *copy_env = getenv("ARCXE_METAL_SURFACE_COPY");
    if (!(copy_env && copy_env[0] == '1') && IOSurfaceLock(surface, kIOSurfaceLockReadOnly | kIOSurfaceLockAvoidSync, NULL) == kIOReturnSuccess) {
        const bool planar = IOSurfaceGetPlaneCount(surface) > 0;
        const uintptr_t base = (uintptr_t)IOSurfaceGetBaseAddress(surface);
        const uintptr_t at = planar ? (uintptr_t)IOSurfaceGetBaseAddressOfPlane(surface, plane) : base;
        const size_t row = planar ? IOSurfaceGetBytesPerRowOfPlane(surface, plane) : IOSurfaceGetBytesPerRow(surface);
        const struct axm_vk_info *info = axm_vk_info();
        /* how far the surface's mapping reaches from its base, by the kernel's word: a surface that ends inside
         * its last page is given to the card with the whole of that page (axm_surface.h) */
        mach_vm_address_t region = base;
        mach_vm_size_t region_size = 0;
        vm_region_basic_info_data_64_t region_info;
        mach_msg_type_number_t region_count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t region_object = MACH_PORT_NULL;
        uint64_t mapped = 0;
        if (base && mach_vm_region(mach_task_self(), &region, &region_size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&region_info,
                                   &region_count, &region_object) == KERN_SUCCESS) {
            if (region <= base && region_size > base - region &&
                (region_info.protection & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE))
                mapped = region + region_size - base;
            if (region_object != MACH_PORT_NULL)
                mach_port_deallocate(mach_task_self(), region_object);
        }
        const char *not = axm_surface_plan(base, IOSurfaceGetAllocSize(surface), mapped, at, row, t->_width, t->_height, f->bytes,
                                           info->host_pointers ? info->host_pointer_align : 0, &t->_surfacePlace);

        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly | kIOSurfaceLockAvoidSync, NULL);
        if (!not && axm_buffer_wrap(&t->_surfaceBuf, (void *)base, t->_surfacePlace.bytes))
            not = "the card's driver did not take the surface's pages";
        t->_surfaceShared = !not;
        axm_trace("texture %p on IOSurface %#x: %s%s (%zu bytes a row, %zu in all)", t, IOSurfaceGetID(surface),
                  not ? "kept in step through the CPU: " : "the card has the surface's pages", not ? not : "", row,
                  IOSurfaceGetAllocSize(surface));
    }
    @synchronized(on_surfaces) {
        [on_surfaces setObject:t forKey:key];
    }
    return t;
}

/* (not public: the same with a slice, which a surface of this driver's textures has not) */
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane slice:(NSUInteger)slice
{
    return slice ? nil : [self newTextureWithDescriptor:d iosurface:surface plane:plane];
}

@end

/* --- heaps ---------------------------------------------------------------------------------------------------- */

@implementation AXMHeap {
    NSString *_label;
}
- (void)dealloc
{
    axm_heap_fini(&_ranges);
    axm_memory_destroy(&_m);
}
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_options & MTLResourceStorageModeMask) >> MTLResourceStorageModeShift); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)((_options & MTLResourceCPUCacheModeMask) >> MTLResourceCPUCacheModeShift); }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeUntracked; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLHeapType)type { return _type; }
- (NSUInteger)size { return (NSUInteger)_m.size; }
- (NSUInteger)currentAllocatedSize { return (NSUInteger)_m.size; }
- (NSUInteger)usedSize
{
    @synchronized(self) {
        return (NSUInteger)axm_heap_used(&_ranges);
    }
}
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment
{
    @synchronized(self) {
        return (NSUInteger)axm_heap_largest(&_ranges, alignment ? alignment : 1);
    }
}
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
/* MTLResource (macOS 14.4): the task the memory is to be counted against. WebKit's GPU process names the web page's
 * process so for every buffer and texture it makes. The driver's memory is the kernel extension's, which keeps no
 * count by task to move it to: there is nothing to hand over. */
- (kern_return_t)setOwnerWithIdentity:(task_id_token_t)task_id_token { (void)task_id_token; return KERN_SUCCESS; }

- (void)axmGiveBack:(uint64_t)offset bytes:(uint64_t)bytes
{
    @synchronized(self) {
        axm_heap_free(&_ranges, offset, bytes);
    }
}

/* (a resource of a heap has the heap's storage mode, whatever its own options say: Metal wants them the same) */
- (AXMBuffer *)axmBuffer:(NSUInteger)length options:(MTLResourceOptions)options place:(const uint64_t *)place
{
    AXMBuffer *b = [AXMBuffer new];
    uint64_t offset = 0, bytes = 0, align = 1;

    if ((place != NULL) != (_type == MTLHeapTypePlacement)) {
        axm_error("no buffer of a heap: a place is given for a buffer of a placement heap and of no other");
        return nil;
    }
    @synchronized(self) {
        if (!length || axm_buffer_needs(length, &bytes, &align) || (place && (*place % align || axm_heap_place(&_ranges, *place, bytes))) ||
            (!place && axm_heap_alloc(&_ranges, bytes, align, &offset))) {
            axm_error("no buffer of %lu bytes in the heap: %s", (unsigned long)length, place ? "the heap has not that place for it" :
                      "the heap has no room for it");
            return nil;
        }
        if (place)
            offset = *place;
    }
    if (axm_buffer_create_in(&b->_b, length, &_m, offset)) {
        [self axmGiveBack:offset bytes:bytes];
        axm_error("no buffer of %lu bytes in the heap: the card refused it there", (unsigned long)length);
        return nil;
    }
    if (b->_b.map)
        memset(b->_b.map, 0, length);
    b->_dev = _dev;
    b->_options = (options & ~(MTLResourceOptions)MTLResourceStorageModeMask) | (_options & MTLResourceStorageModeMask);
    b->_heap = self;
    b->_heapOffset = offset;
    b->_heapBytes = bytes;
    return b;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    return [self axmBuffer:length options:options place:NULL];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset
{
    const uint64_t place = offset;

    return [self axmBuffer:length options:options place:&place];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d
{
    if (_type == MTLHeapTypePlacement) {
        axm_error("no texture of a heap: a placement heap wants the place given");
        return nil;
    }
    return [_dev axmTextureWithDescriptor:d heap:self place:NULL];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset
{
    const uint64_t place = offset;

    if (_type != MTLHeapTypePlacement) {
        axm_error("no texture of a heap: only a placement heap takes a place");
        return nil;
    }
    return [_dev axmTextureWithDescriptor:d heap:self place:&place];
}
@end

@implementation AXMDevice (Heaps)

- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)d
{
    AXMHeap *h = [AXMHeap new];
    const MTLStorageMode mode = d.storageMode;

    if (d.type != MTLHeapTypeAutomatic && d.type != MTLHeapTypePlacement) {
        axm_error("no heap: a kind of heap that is not in this driver (sparse)");
        return nil;
    }
    if (!d.size || mode == MTLStorageModeMemoryless || axm_memory_create(&h->_m, d.size, mode != MTLStorageModePrivate)) {
        axm_error("no heap of %lu bytes: the card gave no memory for it", (unsigned long)d.size);
        return nil;
    }
    axm_heap_init(&h->_ranges, h->_m.size);
    h->_dev = self;
    h->_type = d.type;
    h->_options = ((MTLResourceOptions)mode << MTLResourceStorageModeShift) | ((MTLResourceOptions)d.cpuCacheMode << MTLResourceCPUCacheModeShift);
    return h;
}

- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options
{
    uint64_t bytes = 0, align = 1;

    if (axm_buffer_needs(length, &bytes, &align))
        return (MTLSizeAndAlign){ 0, 0 };
    return (MTLSizeAndAlign){ (NSUInteger)bytes, (NSUInteger)align };
}

- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)d
{
    struct axm_image_desc id;
    uint64_t bytes = 0, align = 1;

    if ([self axmImage:&id of:d] || axm_image_needs(&id, &bytes, &align))
        return (MTLSizeAndAlign){ 0, 0 };
    return (MTLSizeAndAlign){ (NSUInteger)bytes, (NSUInteger)align };
}

@end

/* --- samplers ------------------------------------------------------------------------------------------------- */

static VkSamplerAddressMode axm_address(uint8_t a)
{
    switch (a) {
    case AXM_ADDRESS_CLAMP_TO_EDGE:         return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case AXM_ADDRESS_MIRROR_CLAMP_TO_EDGE:  return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
    case AXM_ADDRESS_REPEAT:                return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case AXM_ADDRESS_MIRROR_REPEAT:         return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    default:                                return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    }
}

int axm_make_sampler(const struct axm_sampler_state *s, VkSampler *out)
{
    const struct axm_vk_info *info = axm_vk_info();
    VkSamplerCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                               .magFilter = s->mag_filter == AXM_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                               .minFilter = s->min_filter == AXM_FILTER_LINEAR ? VK_FILTER_LINEAR : VK_FILTER_NEAREST,
                               .mipmapMode = s->mip_filter == AXM_MIP_LINEAR ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST,
                               .addressModeU = axm_address(s->address[0]), .addressModeV = axm_address(s->address[1]),
                               .addressModeW = axm_address(s->address[2]), .mipLodBias = s->lod_bias,
                               .compareEnable = s->compare_on,
                               .compareOp = axm_compare_op((MTLCompareFunction)s->compare) };
    bool border = false;

    *out = VK_NULL_HANDLE;
    if (s->mip_filter == AXM_MIP_NONE) {
        /* only the first level is ever read: what Vulkan's specification gives as the way to say so */
        ci.minLod = 0.0f;
        ci.maxLod = 0.25f;
    } else {
        ci.minLod = s->lod_min;
        ci.maxLod = s->lod_max > 1000.0f ? VK_LOD_CLAMP_NONE : s->lod_max;
    }
    /* (not for a state with a nearest filter: axm_sampler_anisotropy says why) */
    const uint32_t taps = axm_sampler_anisotropy(s, info->features.samplerAnisotropy ? (uint32_t)info->limits.maxSamplerAnisotropy : 0);
    if (taps > 1) {
        ci.anisotropyEnable = VK_TRUE;
        ci.maxAnisotropy = (float)taps;
    }
    for (int i = 0; i < 3; i++)
        border |= s->address[i] == AXM_ADDRESS_CLAMP_TO_BORDER;
    /* (clamp to zero is a border of nothing; Vulkan has one border colour for all three directions) */
    ci.borderColor = !border || s->border == AXM_BORDER_TRANSPARENT_BLACK ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK :
                     s->border == AXM_BORDER_OPAQUE_BLACK ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
    return axm_sampler_create(&ci, out);
}

@implementation AXMSamplerState {
@public
    NSString *_label;
}
/* (a sampler with a number shares its Vulkan sampler with the others of its state: the last of them takes it along) */
- (void)dealloc
{
    if (_number)
        [_dev axmForgetSampler:_number];
    else
        axm_sampler_destroy(_sampler);
}
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
/* The number an argument buffer holds of it: its state's slot among the heap's samplers (AXMArgument.m). */
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ _number }; }
/*
 * The clamps that come with the call that binds a sampler stand in place of the descriptor's: Vulkan has them in
 * the sampler and nowhere else, so each pair a program gives makes a state of its own, once, kept by the state it
 * was made from. (ANGLE binds every sampler this way, with the range OpenGL's TEXTURE_MIN_LOD and TEXTURE_MAX_LOD
 * give: the whole range unless a page sets them.) A program that walks through many pairs gets the kept ones
 * thrown away at 64 and made again.
 */
- (AXMSamplerState *)axmClampedMin:(float)lodMin max:(float)lodMax
{
    if (!(lodMin == lodMin) || !(lodMax == lodMax))     /* (not a number: the state as it is) */
        return self;
    if (lodMin < 0.0f)
        lodMin = 0.0f;
    if (lodMax < lodMin)
        lodMax = lodMin;
    if ((lodMin == _state.lod_min && lodMax == _state.lod_max) ||
        (lodMin == _state.lod_min && lodMax > 1000.0f && _state.lod_max > 1000.0f))
        return self;
    NSArray *key = @[ @(lodMin), @(lodMax) ];
    @synchronized(self) {
        AXMSamplerState *state = _clamped[key];

        if (state)
            return state;
        struct axm_sampler_state s = _state;
        s.lod_min = lodMin;
        s.lod_max = lodMax;
        if (!(state = [_dev axmSamplerOfState:&s label:_label]))
            return self;
        if (!_clamped)
            _clamped = [NSMutableDictionary new];
        else if (_clamped.count >= 64)
            [_clamped removeAllObjects];
        _clamped[key] = state;
        return state;
    }
}
@end

@implementation AXMDevice (Samplers)

static uint8_t axm_address_of(MTLSamplerAddressMode m)
{
    switch (m) {
    case MTLSamplerAddressModeClampToEdge:          return AXM_ADDRESS_CLAMP_TO_EDGE;
    case MTLSamplerAddressModeMirrorClampToEdge:    return AXM_ADDRESS_MIRROR_CLAMP_TO_EDGE;
    case MTLSamplerAddressModeRepeat:               return AXM_ADDRESS_REPEAT;
    case MTLSamplerAddressModeMirrorRepeat:         return AXM_ADDRESS_MIRROR_REPEAT;
    case MTLSamplerAddressModeClampToZero:          return AXM_ADDRESS_CLAMP_TO_ZERO;
    case MTLSamplerAddressModeClampToBorderColor:   return AXM_ADDRESS_CLAMP_TO_BORDER;
    }
    return AXM_ADDRESS_CLAMP_TO_EDGE;
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)d
{
    axm_trace("sampler: min %lu mag %lu mip %lu, address %lu %lu %lu, anisotropy %lu, lod %g to %g, compare %lu, normalized %d, border %lu",
              (unsigned long)d.minFilter, (unsigned long)d.magFilter, (unsigned long)d.mipFilter, (unsigned long)d.sAddressMode,
              (unsigned long)d.tAddressMode, (unsigned long)d.rAddressMode, (unsigned long)d.maxAnisotropy, (double)d.lodMinClamp,
              (double)d.lodMaxClamp, (unsigned long)d.compareFunction, d.normalizedCoordinates, (unsigned long)d.borderColor);
    const struct axm_sampler_state s = {
        .min_filter = d.minFilter == MTLSamplerMinMagFilterLinear ? AXM_FILTER_LINEAR : AXM_FILTER_NEAREST,
        .mag_filter = d.magFilter == MTLSamplerMinMagFilterLinear ? AXM_FILTER_LINEAR : AXM_FILTER_NEAREST,
        .mip_filter = d.mipFilter == MTLSamplerMipFilterLinear ? AXM_MIP_LINEAR :
                      d.mipFilter == MTLSamplerMipFilterNearest ? AXM_MIP_NEAREST : AXM_MIP_NONE,
        .address = { axm_address_of(d.sAddressMode), axm_address_of(d.tAddressMode), axm_address_of(d.rAddressMode) },
        /* A sampler's comparison is used by sample_compare and by nothing else; "never", Metal's default, is what
         * a sampler without one compares with. */
        .compare = (uint8_t)d.compareFunction,
        .compare_on = d.compareFunction != MTLCompareFunctionNever,
        .pixel_coordinates = !d.normalizedCoordinates,
        .border = d.borderColor == MTLSamplerBorderColorOpaqueBlack ? AXM_BORDER_OPAQUE_BLACK :
                  d.borderColor == MTLSamplerBorderColorOpaqueWhite ? AXM_BORDER_OPAQUE_WHITE : AXM_BORDER_TRANSPARENT_BLACK,
        .max_anisotropy = (uint16_t)MIN(d.maxAnisotropy, 16u),
        .lod_min = d.lodMinClamp,
        .lod_max = d.lodMaxClamp,
    };
    return [self axmSamplerOfState:&s label:d.label];
}

/* A sampler state object for a state: a descriptor's, or another state's with other clamps (axmClampedMin:max:). */
- (AXMSamplerState *)axmSamplerOfState:(const struct axm_sampler_state *)given label:(NSString *)label
{
    const struct axm_sampler_state s = *given;
    AXMSamplerState *state = [AXMSamplerState new];

    /*
     * Coordinates in pixels. Vulkan has such samplers, but only for shaders that sample with an explicit level of
     * detail, which the translator's modules do not promise. So the sampler state becomes part of the shader: a
     * pipeline that is drawn with such a state is translated for it (the translator then reads texels itself and
     * filters them in the shader), and the Vulkan sampler made here is only bound, never asked. Each such state
     * has a number, by which the modules made for it are found again (AXMShader).
     */
    state->_state = s;
    if (s.pixel_coordinates && !(state->_pixel = [self axmPixelState:&s])) {
        axm_error("no sampler: more than 255 different sampler states with coordinates in pixels (normalizedCoordinates = NO)");
        return nil;
    }
    if (axm_make_sampler(&s, &state->_sampler)) {
        axm_error("no sampler: the card refused it");
        return nil;
    }
    state->_dev = self;
    state->_label = [label copy];
    /* (Metal wants a program to say with the descriptor that a sampler will be named in an argument buffer,
     * supportArgumentBuffers, and only its validation layer holds a program to it: Apple's own device gives every
     * sampler a number. So does this: the samplers of one state share a slot, so the ones never named cost none.) */
    state->_number = [self axmNumberSampler:state];
    return state;
}

@end

/* --- depth and stencil ---------------------------------------------------------------------------------------- */

static VkStencilOp axm_stencil_op(MTLStencilOperation o)
{
    switch (o) {
    case MTLStencilOperationKeep:           return VK_STENCIL_OP_KEEP;
    case MTLStencilOperationZero:           return VK_STENCIL_OP_ZERO;
    case MTLStencilOperationReplace:        return VK_STENCIL_OP_REPLACE;
    case MTLStencilOperationIncrementClamp: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case MTLStencilOperationDecrementClamp: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case MTLStencilOperationInvert:         return VK_STENCIL_OP_INVERT;
    case MTLStencilOperationIncrementWrap:  return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case MTLStencilOperationDecrementWrap:  return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    }
    return VK_STENCIL_OP_KEEP;
}

/* (a face without a descriptor is Metal's default one: always passes, keeps what is there) */
static struct axm_stencil_face axm_face(MTLStencilDescriptor *d)
{
    const struct axm_stencil_face none = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS,
                                           0xffffffffu, 0xffffffffu };
    const struct axm_stencil_face f = { axm_stencil_op(d.stencilFailureOperation), axm_stencil_op(d.depthFailureOperation),
                                        axm_stencil_op(d.depthStencilPassOperation), axm_compare_op(d.stencilCompareFunction),
                                        d.readMask, d.writeMask };

    return d ? f : none;
}

@implementation AXMDepthStencilState {
@public
    NSString *_label;
}
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
@end

@implementation AXMDevice (DepthStencil)

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)d
{
    AXMDepthStencilState *s = [AXMDepthStencilState new];

    s->_dev = self;
    s->_label = [d.label copy];
    s->_depthCompare = axm_compare_op(d.depthCompareFunction);
    s->_depthWrite = d.depthWriteEnabled;
    /* (a test that always passes and writes nothing is no test) */
    s->_depthTest = d.depthCompareFunction != MTLCompareFunctionAlways || d.depthWriteEnabled;
    s->_stencil = d.frontFaceStencil || d.backFaceStencil;
    s->_front = axm_face(d.frontFaceStencil);
    s->_back = axm_face(d.backFaceStencil);
    return s;
}

@end
