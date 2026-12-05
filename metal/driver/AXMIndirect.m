/* SPDX-License-Identifier: MIT */
/*
 * ArcXe's Metal driver: indirect command buffers, as far as the processor fills them.
 *
 * An indirect command buffer is a list of draws (or of dispatches) that a program fills once and has an encoder
 * run many times: executeCommandsInBuffer:withRange:. Each entry may name a pipeline state and buffers of its own.
 * Apple's drivers keep the list in the card's memory in a form of their own, so that a kernel can fill it too.
 * Here the list is kept as it was given, an object per entry, and the encoder that executes it encodes each entry
 * as the draw or dispatch it is (AXMCommands.m, axmExecute). So:
 *
 *   - what a program fills from the processor is run: indirectRenderCommandAtIndex:, indirectComputeCommandAtIndex:,
 *     reset, and the blit encoder's reset, copy and optimize (which do their work when they are encoded: the list
 *     is the processor's, and one thread's calls keep their order);
 *   - what a function would fill on the card is not there: a function with an argument of type command_buffer
 *     is not translated, and its pipeline state is refused with that reason;
 *   - a range read from a buffer (executeCommandsInBuffer:indirectBuffer:indirectBufferOffset:) is read when the
 *     call is encoded, from the buffer's contents as the processor sees them then.
 *
 * An entry that draws patches (drawPatches:) draws nothing: tessellation is in the driver since 2026-12-05
 * (axm_tess.h), but not from an indirect command buffer.
 */
#import "AXMDriver.h"

@implementation AXMIndirectCommand

- (void)reset
{
    @synchronized(self) {
        _kind = AXM_ICB_NONE;
        _renderState = nil;
        _computeState = nil;
        _vertexBuffers = nil;
        _fragmentBuffers = nil;
        _kernelBuffers = nil;
        _memory = nil;
        _indexBuffer = nil;
        _barrier = false;
    }
}

static void bind(NSMutableDictionary * __strong *table, id<MTLBuffer> buffer, NSUInteger offset, NSUInteger index)
{
    if (!*table)
        *table = [NSMutableDictionary new];
    (*table)[@(index)] = buffer ? @[ buffer, @(offset) ] : @[ [NSNull null], @(offset) ];
}

/* --- a draw --- */
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state { @synchronized(self) { _renderState = state; } }
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    @synchronized(self) { bind(&_vertexBuffers, buffer, offset, index); }
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    if (stride != MTLAttributeStrideStatic)
        axm_error_once("indirect command: a stride given with the vertex buffer is not in this driver yet");
    [self setVertexBuffer:buffer offset:offset atIndex:index];
}
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    @synchronized(self) { bind(&_fragmentBuffers, buffer, offset, index); }
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance
{
    @synchronized(self) {
        _kind = AXM_ICB_DRAW;
        _primitive = type;
        _start = start;
        _count = count;
        _instances = instances;
        _baseInstance = baseInstance;
    }
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)buffer indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance
{
    @synchronized(self) {
        _kind = AXM_ICB_DRAW_INDEXED;
        _primitive = type;
        _count = count;
        _indexType = indexType;
        _indexBuffer = buffer;
        _indexOffset = offset;
        _instances = instances;
        _baseVertex = baseVertex;
        _baseInstance = baseInstance;
    }
}
- (void)drawPatches:(NSUInteger)controlPoints patchStart:(NSUInteger)start patchCount:(NSUInteger)count
   patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexOffset instanceCount:(NSUInteger)instances
       baseInstance:(NSUInteger)baseInstance tessellationFactorBuffer:(id<MTLBuffer>)factors
tessellationFactorBufferOffset:(NSUInteger)factorOffset tessellationFactorBufferInstanceStride:(NSUInteger)stride
{
    axm_error_once("indirect command: patches drawn by an entry of an indirect command buffer are not in this driver: the entry draws nothing");
    @synchronized(self) { _kind = AXM_ICB_NONE; }
}
- (void)drawIndexedPatches:(NSUInteger)controlPoints patchStart:(NSUInteger)start patchCount:(NSUInteger)count
          patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexOffset
   controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer controlPointIndexBufferOffset:(NSUInteger)controlPointIndexOffset
             instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)baseInstance tessellationFactorBuffer:(id<MTLBuffer>)factors
tessellationFactorBufferOffset:(NSUInteger)factorOffset tessellationFactorBufferInstanceStride:(NSUInteger)stride
{
    axm_error_once("indirect command: drawIndexedPatches is tessellation, which is not in this driver yet: the entry draws nothing");
    @synchronized(self) { _kind = AXM_ICB_NONE; }
}
/* (a barrier before the entry: every entry is encoded as a draw of its own here, in order, so there is one) */
- (void)setBarrier { @synchronized(self) { _barrier = true; } }
- (void)clearBarrier { @synchronized(self) { _barrier = false; } }

/* --- a dispatch --- */
- (void)setComputePipelineState:(id<MTLComputePipelineState>)state { @synchronized(self) { _computeState = state; } }
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    @synchronized(self) { bind(&_kernelBuffers, buffer, offset, index); }
}
- (void)setKernelBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    [self setKernelBuffer:buffer offset:offset atIndex:index];
}
- (void)concurrentDispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)perGroup
{
    @synchronized(self) {
        _kind = AXM_ICB_GROUPS;
        _grid = groups;
        _perGroup = perGroup;
    }
}
- (void)concurrentDispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)perGroup
{
    @synchronized(self) {
        _kind = AXM_ICB_THREADS;
        _grid = threads;
        _perGroup = perGroup;
    }
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    @synchronized(self) {
        if (!_memory)
            _memory = [NSMutableDictionary new];
        _memory[@(index)] = @(length);
    }
}
- (void)setStageInRegion:(MTLRegion)region
{
    @synchronized(self) {
        _stageIn = region;
        _hasStageIn = true;
    }
}
- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height { }

/* What the entry holds, into another entry (the blit encoder's copy). */
- (void)axmCopyTo:(AXMIndirectCommand *)to
{
    @synchronized(self) {
        to->_kind = _kind;
        to->_renderState = _renderState;
        to->_computeState = _computeState;
        to->_vertexBuffers = [_vertexBuffers mutableCopy];
        to->_fragmentBuffers = [_fragmentBuffers mutableCopy];
        to->_kernelBuffers = [_kernelBuffers mutableCopy];
        to->_memory = [_memory mutableCopy];
        to->_primitive = _primitive;
        to->_start = _start;
        to->_count = _count;
        to->_instances = _instances;
        to->_baseInstance = _baseInstance;
        to->_baseVertex = _baseVertex;
        to->_indexType = _indexType;
        to->_indexBuffer = _indexBuffer;
        to->_indexOffset = _indexOffset;
        to->_grid = _grid;
        to->_perGroup = _perGroup;
        to->_stageIn = _stageIn;
        to->_hasStageIn = _hasStageIn;
        to->_barrier = _barrier;
    }
}

@end

@implementation AXMIndirectCommandBuffer {
    NSString *_label;
}

- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSUInteger)size { return _commands.count; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ 0 }; }
/* (a resource, as Metal has it: memory of the process here, and none of the card's) */
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode { return MTLStorageModeShared; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return _commands.count * 256; }
- (void)makeAliasable { }
- (BOOL)isAliasable { return NO; }

- (AXMIndirectCommand *)axmCommandAtIndex:(NSUInteger)index
{
    return index < _commands.count ? _commands[index] : nil;
}
- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)index
{
    return _render ? [self axmCommandAtIndex:index] : nil;
}
- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)index
{
    return _render ? nil : [self axmCommandAtIndex:index];
}
- (void)resetWithRange:(NSRange)range
{
    for (NSUInteger i = range.location; i < NSMaxRange(range) && i < _commands.count; i++)
        [_commands[i] reset];
}

@end

@implementation AXMDevice (IndirectCommandBuffers)

- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)d
                                                       maxCommandCount:(NSUInteger)count options:(MTLResourceOptions)options
{
    const MTLIndirectCommandType draws = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed | MTLIndirectCommandTypeDrawPatches |
                                         MTLIndirectCommandTypeDrawIndexedPatches;
    const MTLIndirectCommandType dispatches = MTLIndirectCommandTypeConcurrentDispatch | MTLIndirectCommandTypeConcurrentDispatchThreads;
    const MTLIndirectCommandType types = d.commandTypes;

    if (!count || count > 16384 * 16 || !types || (types & ~(draws | dispatches)) || ((types & draws) && (types & dispatches))) {
        axm_error("no indirect command buffer: %lu commands of types %#lx (draws or dispatches, not both; mesh draws are not in this "
                  "driver)", (unsigned long)count, (unsigned long)types);
        return nil;
    }
    AXMIndirectCommandBuffer *icb = [AXMIndirectCommandBuffer new];
    NSMutableArray *commands = [NSMutableArray arrayWithCapacity:count];

    for (NSUInteger i = 0; i < count; i++)
        [commands addObject:[AXMIndirectCommand new]];
    icb->_dev = self;
    icb->_commands = commands;
    icb->_render = (types & draws) != 0;
    icb->_inheritState = d.inheritPipelineState;
    icb->_inheritBuffers = d.inheritBuffers;
    icb->_options = options;
    return icb;
}

@end
