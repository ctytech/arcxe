/* SPDX-License-Identifier: MIT */
/*
 * Ray tracing: acceleration structures (MTLAccelerationStructure) and the encoder that builds them. A function
 * sends rays with Metal's intersector or intersection_query, which the translator makes ray queries of (SPIR-V's
 * OpRayQuery...); the card walks the structure itself. So an acceleration structure here is Vulkan's, built by the
 * card's driver on the card, and what this file does is say Metal's descriptors in Vulkan's words:
 *
 *   a primitive structure   Vulkan's bottom level: geometries of triangles (vertices, indices and a matrix where
 *                           the program's buffers have them) or of bounding boxes
 *   an instance structure   Vulkan's top level: Metal's instance descriptors are written anew as Vulkan's records
 *                           when the build is encoded (the matrix the other way round, the mask's low eight bits,
 *                           the structure named by its address), and each instance's user ID into a buffer of the
 *                           structure's own, which is where the translator's functions read it
 *
 * What is not here says so when it is asked for: motion, curves, instance descriptors the card writes itself
 * (their buffer has to be one the processor can read, filled before the build is encoded), and intersection
 * functions of the program's own (so bounding boxes are built and never hit: nothing says what is in them).
 */
#import "AXMDriver.h"

#define AXM_ACCEL_SCRATCH_ALIGN 256

@implementation AXMAccelerationStructure {
    NSString *_label;
}
- (void)dealloc { axm_accel_destroy(&_a); }
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSUInteger)size { return (NSUInteger)_a.size; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ _a.address }; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModePrivate; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return (NSUInteger)_a.storage.alloc; }
- (void)makeAliasable { }
- (BOOL)isAliasable { return NO; }
@end

/* The vertex formats the card builds triangles of. */
static VkFormat vertex_format(MTLAttributeFormat f, uint32_t *bytes)
{
    switch (f) {
    case MTLAttributeFormatFloat3:  *bytes = 12; return VK_FORMAT_R32G32B32_SFLOAT;
    case MTLAttributeFormatFloat2:  *bytes = 8; return VK_FORMAT_R32G32_SFLOAT;
    case MTLAttributeFormatHalf2:   *bytes = 4; return VK_FORMAT_R16G16_SFLOAT;
    case MTLAttributeFormatHalf4:   *bytes = 8; return VK_FORMAT_R16G16B16A16_SFLOAT;
    default:                        *bytes = 0; return VK_FORMAT_UNDEFINED;
    }
}

/* A buffer of the driver's own with these bytes, kept by `keep` (a command buffer, or nil for a caller that keeps it). */
static AXMBuffer *bytes_on_card(AXMDevice *dev, const void *bytes, NSUInteger length, AXMCommandBuffer *keep)
{
    AXMBuffer *b = (AXMBuffer *)[dev newBufferWithLength:MAX(length, 16u) options:MTLResourceStorageModeShared];

    if (b && bytes)
        memcpy(b->_b.map, bytes, length);
    [keep hold:b];
    return b;
}

/*
 * A descriptor in Vulkan's words. `cb` nil: only what its size depends on (how many of what); else the addresses
 * too, with everything the build reads kept by the command buffer, and for an instance structure the records
 * written and `dst` given its instances' user IDs and the structures they name. *geometry is the caller's to
 * free(). nil, or what of the descriptor is not in this driver.
 */
static NSString *accel_build_of(AXMDevice *dev, MTLAccelerationStructureDescriptor *d, struct axm_accel_build *b, struct axm_accel_geometry **geometry,
                                AXMCommandBuffer *cb, AXMAccelerationStructure *dst)
{
    memset(b, 0, sizeof(*b));
    *geometry = NULL;
    b->refit = (d.usage & MTLAccelerationStructureUsageRefit) != 0;
    b->fast_build = (d.usage & MTLAccelerationStructureUsagePreferFastBuild) != 0;
    if ([d isKindOfClass:[MTLPrimitiveAccelerationStructureDescriptor class]]) {
        NSArray<MTLAccelerationStructureGeometryDescriptor *> *list = ((MTLPrimitiveAccelerationStructureDescriptor *)d).geometryDescriptors;
        struct axm_accel_geometry *g = calloc(MAX(list.count, 1u), sizeof(*g));

        if (!g)
            return @"no memory";
        *geometry = g;
        b->geometry = g;
        b->ngeometry = (uint32_t)list.count;
        if ([(id)d respondsToSelector:@selector(motionKeyframeCount)] && ((MTLPrimitiveAccelerationStructureDescriptor *)d).motionKeyframeCount > 1)
            return @"an acceleration structure with motion is not in this driver";
        for (NSUInteger i = 0; i < list.count; i++, g++) {
            MTLAccelerationStructureGeometryDescriptor *gd = list[i];

            g->opaque = gd.opaque;
            if ([gd isMemberOfClass:[MTLAccelerationStructureTriangleGeometryDescriptor class]]) {
                MTLAccelerationStructureTriangleGeometryDescriptor *t = (MTLAccelerationStructureTriangleGeometryDescriptor *)gd;
                AXMBuffer *vb = (AXMBuffer *)t.vertexBuffer, *ib = (AXMBuffer *)t.indexBuffer, *mb = (AXMBuffer *)t.transformationMatrixBuffer;
                uint32_t natural = 0;

                g->count = (uint32_t)t.triangleCount;
                g->vertex_format = vertex_format(t.vertexFormat, &natural);
                g->stride = t.vertexStride ? t.vertexStride : natural;
                g->index_bytes = ib ? (t.indexType == MTLIndexTypeUInt16 ? 2 : 4) : 0;
                if (!g->vertex_format)
                    return [NSString stringWithFormat:@"triangles of a vertex format the card builds no acceleration structure of (%lu)",
                            (unsigned long)t.vertexFormat];
                if (!cb)
                    continue;
                if (![vb isKindOfClass:[AXMBuffer class]] || t.vertexBufferOffset >= vb->_b.size || (ib && ![ib isKindOfClass:[AXMBuffer class]]) ||
                    (mb && ![mb isKindOfClass:[AXMBuffer class]]))
                    return @"triangles without a vertex buffer of this device, or with an offset beyond it";
                [cb hold:vb];
                [cb hold:ib];
                g->data = [vb gpuAddress] + t.vertexBufferOffset;
                g->max_vertex = (uint32_t)MIN((vb->_b.size - t.vertexBufferOffset) / MAX(g->stride, 1u), (uint64_t)UINT32_MAX) - 1;
                g->indices = ib ? [ib gpuAddress] + t.indexBufferOffset : 0;
                if (mb) {
                    /* Metal's matrix is four columns of three; Vulkan's three rows of four (which Metal can be told to
                     * give too): the other is written anew, from what the buffer holds now */
                    const bool rows = [t respondsToSelector:@selector(transformationMatrixLayout)] && t.transformationMatrixLayout == MTLMatrixLayoutRowMajor;

                    if (rows) {
                        [cb hold:mb];
                        g->transform = [mb gpuAddress] + t.transformationMatrixBufferOffset;
                    } else if (mb->_b.map && t.transformationMatrixBufferOffset + 48 <= mb->_b.size) {
                        const float *m = (const float *)((const uint8_t *)mb->_b.map + t.transformationMatrixBufferOffset);
                        float turned[12];

                        for (int r = 0; r < 3; r++)
                            for (int c = 0; c < 4; c++)
                                turned[4 * r + c] = m[3 * c + r];
                        g->transform = [bytes_on_card(dev, turned, sizeof(turned), cb) gpuAddress];
                    } else {
                        return @"a geometry's transformation matrix in a buffer the processor cannot read";
                    }
                }
            } else if ([gd isMemberOfClass:[MTLAccelerationStructureBoundingBoxGeometryDescriptor class]]) {
                MTLAccelerationStructureBoundingBoxGeometryDescriptor *bb = (MTLAccelerationStructureBoundingBoxGeometryDescriptor *)gd;
                AXMBuffer *buffer = (AXMBuffer *)bb.boundingBoxBuffer;

                g->boxes = true;
                g->count = (uint32_t)bb.boundingBoxCount;
                g->stride = bb.boundingBoxStride ? bb.boundingBoxStride : 24;
                if (!cb)
                    continue;
                if (![buffer isKindOfClass:[AXMBuffer class]] || bb.boundingBoxBufferOffset >= buffer->_b.size)
                    return @"bounding boxes without a buffer of this device, or with an offset beyond it";
                [cb hold:buffer];
                g->data = [buffer gpuAddress] + bb.boundingBoxBufferOffset;
            } else {
                return [NSString stringWithFormat:@"a geometry of class %s (motion, curves) is not in this driver", object_getClassName(gd)];
            }
        }
        return nil;
    }
    if ([d isMemberOfClass:[MTLInstanceAccelerationStructureDescriptor class]]) {
        MTLInstanceAccelerationStructureDescriptor *id_ = (MTLInstanceAccelerationStructureDescriptor *)d;
        const MTLAccelerationStructureInstanceDescriptorType type = id_.instanceDescriptorType;
        const bool user = type == MTLAccelerationStructureInstanceDescriptorTypeUserID;
        const bool indirect = type == MTLAccelerationStructureInstanceDescriptorTypeIndirect;
        const NSUInteger natural = indirect ? 72 : user ? 68 : 64, stride = id_.instanceDescriptorStride ? id_.instanceDescriptorStride : natural;
        const NSUInteger count = id_.instanceCount;
        AXMBuffer *source = (AXMBuffer *)id_.instanceDescriptorBuffer;
        NSArray *children = id_.instancedAccelerationStructures;

        b->top = true;
        b->instance_count = (uint32_t)count;
        if (type != MTLAccelerationStructureInstanceDescriptorTypeDefault && !user && !indirect)
            return @"instance descriptors with motion are not in this driver";
        if ([(id)d respondsToSelector:@selector(motionTransformCount)] && id_.motionTransformCount)
            return @"instances with motion are not in this driver";
        if (!cb)
            return nil;
        if (count && (![source isKindOfClass:[AXMBuffer class]] || !source->_b.map || stride < natural ||
                      id_.instanceDescriptorBufferOffset + (count - 1) * stride + natural > source->_b.size))
            return @"instance descriptors in a buffer the processor cannot read (this driver writes them anew for the card when the build is "
                    "encoded), or fewer of them than the descriptor says";
        AXMBuffer *records = bytes_on_card(dev, NULL, MAX(count, 1u) * sizeof(VkAccelerationStructureInstanceKHR), cb);
        AXMBuffer *ids = bytes_on_card(dev, NULL, MAX(count, 1u) * sizeof(uint32_t), nil);
        if (!records || !ids)
            return @"no memory";
        for (NSUInteger i = 0; i < count; i++) {
            const uint8_t *in = (const uint8_t *)source->_b.map + id_.instanceDescriptorBufferOffset + i * stride;
            const float *m = (const float *)(const void *)in;
            /* (after the matrix: options, mask, the intersection function table's offset; then the structure's
             * index, or with a user ID the index and the ID, or of an indirect one the ID and the structure's own ID) */
            const uint32_t *w = (const uint32_t *)(const void *)(in + 48);
            VkAccelerationStructureInstanceKHR *out = (VkAccelerationStructureInstanceKHR *)records->_b.map + i;
            const uint32_t options = w[0], mask = w[1], offset = w[2];
            const uint32_t user_id = indirect ? w[3] : user ? w[4] : 0;
            uint64_t address = 0;

            if (indirect) {
                memcpy(&address, in + 64, sizeof(address));
            } else if (w[3] < children.count && [children[w[3]] isKindOfClass:[AXMAccelerationStructure class]]) {
                address = ((AXMAccelerationStructure *)children[w[3]])->_a.address;
            } else {
                return [NSString stringWithFormat:@"instance %lu names acceleration structure %u of the descriptor's %lu", (unsigned long)i, w[3],
                        (unsigned long)children.count];
            }
            for (int r = 0; r < 3; r++)
                for (int c = 0; c < 4; c++)
                    out->transform.matrix[r][c] = m[3 * c + r];
            out->instanceCustomIndex = user_id & 0xffffff;
            out->mask = mask & 0xff;
            out->instanceShaderBindingTableRecordOffset = offset & 0xffffff;
            /* (Metal's options are Vulkan's flags bit for bit: no culling, the winding turned, opaque, not opaque) */
            out->flags = options & 0xf;
            out->accelerationStructureReference = address;
            ((uint32_t *)ids->_b.map)[i] = user_id;
        }
        b->instances = [records gpuAddress];
        for (id child in children)
            [cb hold:child];
        if (dst) {
            dst->_userIDs = ids;
            dst->_children = [children copy];
        }
        return nil;
    }
    return [NSString stringWithFormat:@"an acceleration structure descriptor of class %s is not in this driver", object_getClassName(d)];
}

@implementation AXMDevice (AccelerationStructures)

- (MTLAccelerationStructureSizes)accelerationStructureSizesWithDescriptor:(MTLAccelerationStructureDescriptor *)d
{
    MTLAccelerationStructureSizes sizes = { 0, 0, 0 };
    struct axm_accel_build b;
    struct axm_accel_geometry *geometry = NULL;
    uint64_t size = 0, build = 0, refit = 0;
    NSString *why = axm_vk_info()->rays ? accel_build_of(self, d, &b, &geometry, nil, nil) : @"the card's driver has no acceleration structures";

    if (!why && axm_accel_sizes(&b, &size, &build, &refit))
        why = @"the card gave no sizes";
    free(geometry);
    if (why) {
        axm_error_once("accelerationStructureSizesWithDescriptor: %s; the sizes are 0", why.UTF8String);
        return sizes;
    }
    /* (scratch memory is taken from where the card wants it to begin: room for that is part of what is asked) */
    sizes.accelerationStructureSize = (NSUInteger)size;
    sizes.buildScratchBufferSize = (NSUInteger)build + AXM_ACCEL_SCRATCH_ALIGN;
    sizes.refitScratchBufferSize = (NSUInteger)refit + AXM_ACCEL_SCRATCH_ALIGN;
    return sizes;
}

- (id<MTLAccelerationStructure>)newAccelerationStructureWithSize:(NSUInteger)size
{
    AXMAccelerationStructure *a = [AXMAccelerationStructure new];

    a->_dev = self;
    if (!axm_vk_info()->rays || axm_accel_create(&a->_a, MAX(size, 256u))) {
        axm_error_once("newAccelerationStructureWithSize: %s", axm_vk_info()->rays ? "the card gave none" : "the card's driver has no acceleration structures");
        return nil;
    }
    return a;
}
- (id<MTLAccelerationStructure>)newAccelerationStructureWithDescriptor:(MTLAccelerationStructureDescriptor *)d
{
    const MTLAccelerationStructureSizes sizes = [self accelerationStructureSizesWithDescriptor:d];

    return sizes.accelerationStructureSize ? [self newAccelerationStructureWithSize:sizes.accelerationStructureSize] : nil;
}
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithSize:(NSUInteger)size { return (MTLSizeAndAlign){ size, 256 }; }
- (MTLSizeAndAlign)heapAccelerationStructureSizeAndAlignWithDescriptor:(MTLAccelerationStructureDescriptor *)d
{
    return (MTLSizeAndAlign){ [self accelerationStructureSizesWithDescriptor:d].accelerationStructureSize, 256 };
}
@end

/* --- the encoder ------------------------------------------------------------------------------------------------- */

@interface AXMAccelEncoder : AXMObject <MTLAccelerationStructureCommandEncoder> {
@public
    AXMCommandBuffer *_cb;
    bool _ended;
}
@end

@implementation AXMAccelEncoder {
    NSString *_label;
}
- (id<MTLDevice>)device { return _cb.device; }
- (id<MTLCommandBuffer>)commandBuffer { return _cb; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (void)pushDebugGroup:(NSString *)string { }
- (void)popDebugGroup { }
- (void)insertDebugSignpost:(NSString *)string { }
- (void)endEncoding
{
    if (_ended)
        return;
    _ended = true;
    if (_cb->_encoder == self)
        _cb->_encoder = nil;
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage { [_cb hold:resource]; }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage
{
    for (NSUInteger i = 0; i < count; i++)
        [_cb hold:resources[i]];
}
- (void)useHeap:(id<MTLHeap>)heap { [_cb hold:heap]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count
{
    for (NSUInteger i = 0; i < count; i++)
        [_cb hold:heaps[i]];
}
- (void)updateFence:(id<MTLFence>)fence { }
- (void)waitForFence:(id<MTLFence>)fence { }

/* dst built of d (from nil), or from refitted into dst with d. */
- (void)axmBuild:(AXMAccelerationStructure *)dst from:(AXMAccelerationStructure *)from descriptor:(MTLAccelerationStructureDescriptor *)d
         scratch:(id<MTLBuffer>)scratchBuffer offset:(NSUInteger)scratchOffset what:(const char *)what
{
    AXMBuffer *scratch = (AXMBuffer *)scratchBuffer;
    struct axm_accel_build b;
    struct axm_accel_geometry *geometry = NULL;

    if (_ended || ![dst isKindOfClass:[AXMAccelerationStructure class]] || (from && ![from isKindOfClass:[AXMAccelerationStructure class]]) ||
        ![scratch isKindOfClass:[AXMBuffer class]] || scratchOffset >= scratch->_b.size) {
        axm_error_once("%s: %s", what, _ended ? "the encoder has ended" : "an acceleration structure or a scratch buffer that is none of this device, "
                       "or a scratch offset beyond the buffer");
        return;
    }
    NSString *why = accel_build_of(dst->_dev, d, &b, &geometry, _cb, dst);
    if (why) {
        axm_error("%s: %s; nothing is built", what, why.UTF8String);
        free(geometry);
        return;
    }
    [_cb hold:dst];
    [_cb hold:from];
    [_cb hold:scratch];
    dst->_a.top = b.top;
    const uint64_t address = ([scratch gpuAddress] + scratchOffset + AXM_ACCEL_SCRATCH_ALIGN - 1) & ~(uint64_t)(AXM_ACCEL_SCRATCH_ALIGN - 1);
    axm_trace("acceleration structure %p: %s, %s of %u", dst, what, b.top ? "instances" : "geometries", b.top ? b.instance_count : b.ngeometry);
    axm_cmd_accel_build(&_cb->_c, &b, &dst->_a, from ? &from->_a : NULL, address);
    free(geometry);
}

- (void)buildAccelerationStructure:(id<MTLAccelerationStructure>)structure descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                     scratchBuffer:(id<MTLBuffer>)scratchBuffer scratchBufferOffset:(NSUInteger)scratchBufferOffset
{
    [self axmBuild:(AXMAccelerationStructure *)structure from:nil descriptor:descriptor scratch:scratchBuffer offset:scratchBufferOffset
              what:"build of an acceleration structure"];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination scratchBuffer:(id<MTLBuffer>)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset
{
    [self axmBuild:(AXMAccelerationStructure *)(destination ?: source) from:(AXMAccelerationStructure *)source descriptor:descriptor
           scratch:scratchBuffer offset:scratchBufferOffset what:"refit of an acceleration structure"];
}
- (void)refitAccelerationStructure:(id<MTLAccelerationStructure>)source descriptor:(MTLAccelerationStructureDescriptor *)descriptor
                       destination:(id<MTLAccelerationStructure>)destination scratchBuffer:(id<MTLBuffer>)scratchBuffer
               scratchBufferOffset:(NSUInteger)scratchBufferOffset options:(MTLAccelerationStructureRefitOptions)options
{
    [self refitAccelerationStructure:source descriptor:descriptor destination:destination scratchBuffer:scratchBuffer
                 scratchBufferOffset:scratchBufferOffset];
}

- (void)axmCopy:(AXMAccelerationStructure *)from to:(AXMAccelerationStructure *)to compact:(bool)compact
{
    if (_ended || ![from isKindOfClass:[AXMAccelerationStructure class]] || ![to isKindOfClass:[AXMAccelerationStructure class]]) {
        axm_error_once("copy of an acceleration structure: %s", _ended ? "the encoder has ended" : "one of the two is none of this device");
        return;
    }
    [_cb hold:from];
    [_cb hold:to];
    to->_a.top = from->_a.top;
    to->_userIDs = from->_userIDs;
    to->_children = from->_children;
    axm_cmd_accel_copy(&_cb->_c, &from->_a, &to->_a, compact);
}
- (void)copyAccelerationStructure:(id<MTLAccelerationStructure>)source toAccelerationStructure:(id<MTLAccelerationStructure>)destination
{
    [self axmCopy:(AXMAccelerationStructure *)source to:(AXMAccelerationStructure *)destination compact:false];
}
- (void)copyAndCompactAccelerationStructure:(id<MTLAccelerationStructure>)source toAccelerationStructure:(id<MTLAccelerationStructure>)destination
{
    [self axmCopy:(AXMAccelerationStructure *)source to:(AXMAccelerationStructure *)destination compact:true];
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)structure toBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
                                   sizeDataType:(MTLDataType)type
{
    AXMAccelerationStructure *a = (AXMAccelerationStructure *)structure;
    AXMBuffer *b = (AXMBuffer *)buffer;
    const bool wide = type == MTLDataTypeULong;

    if (_ended || ![a isKindOfClass:[AXMAccelerationStructure class]] || ![b isKindOfClass:[AXMBuffer class]] ||
        offset + (wide ? 8 : 4) > b->_b.size || (offset & (wide ? 7 : 3))) {
        axm_error_once("writeCompactedAccelerationStructureSize: an acceleration structure or a buffer that is none of this device, or an offset "
                       "that cannot be");
        return;
    }
    [_cb hold:a];
    [_cb hold:b];
    if (!axm_cmd_accel_compacted_size(&_cb->_c, &a->_a, b->_b.buf, offset, wide))
        axm_error_once("writeCompactedAccelerationStructureSize: the card gave no query; nothing is written");
}
- (void)writeCompactedAccelerationStructureSize:(id<MTLAccelerationStructure>)structure toBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
{
    [self writeCompactedAccelerationStructureSize:structure toBuffer:buffer offset:offset sizeDataType:MTLDataTypeUInt];
}
@end

/* (the command buffer's two methods for this encoder are here and nowhere else) */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-protocol-method-implementation"
@implementation AXMCommandBuffer (AccelerationStructures)
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoder
{
    if (_encoder || ![self record] || !axm_vk_info()->rays) {
        axm_error("no acceleration structure encoder: %s", _encoder ? "another encoder of this command buffer is still open" :
                  axm_vk_info()->rays ? "the command buffer takes no more commands" : "the card's driver has no acceleration structures");
        return nil;
    }
    AXMAccelEncoder *e = [AXMAccelEncoder new];
    e->_cb = self;
    _encoder = e;
    return e;
}
- (id<MTLAccelerationStructureCommandEncoder>)accelerationStructureCommandEncoderWithDescriptor:(MTLAccelerationStructurePassDescriptor *)descriptor
{
    return [self accelerationStructureCommandEncoder];
}
@end
#pragma clang diagnostic pop
