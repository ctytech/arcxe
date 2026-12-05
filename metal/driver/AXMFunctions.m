/* SPDX-License-Identifier: MIT */
/*
 * Function pointers: visible function tables (MTLVisibleFunctionTable). A function of a pipeline may call through
 * a table of functions whose entries the program sets when it runs, out of the functions the pipeline's descriptor
 * linked (MTLLinkedFunctions.functions).
 *
 * The card calls no function it is handed at run time, and the translator knows that: with the candidates in hand
 * it makes of every lookup in a table a choice among them (AXMLibrary.m, axm_linked_shader_of; axm_translate.h,
 * axm_xlate_link_tables), and a table is then what the choice reads: a buffer of 64-bit numbers, one an entry,
 * i + 1 for the pipeline's i-th linked function and 0 for none. A function handle is that number with the
 * function's name; a table is a buffer of the driver's own, bound in the buffer slot the function names for it.
 * A table is of the pipeline state that made it, as Metal has it: the numbers are that pipeline's.
 */
#import "AXMDriver.h"

@implementation AXMFunctionHandle
- (MTLFunctionType)functionType { return _type; }
- (NSString *)name { return _name; }
- (id<MTLDevice>)device { return _dev; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ _number }; }
@end

@implementation AXMVisibleFunctionTable {
    NSString *_label;
}
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (MTLCPUCacheMode)cpuCacheMode { return MTLCPUCacheModeDefaultCache; }
- (MTLStorageMode)storageMode { return MTLStorageModePrivate; }
- (MTLHazardTrackingMode)hazardTrackingMode { return MTLHazardTrackingModeTracked; }
- (MTLResourceOptions)resourceOptions { return MTLResourceStorageModePrivate; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { return MTLPurgeableStateNonVolatile; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return _buffer.allocatedSize; }
- (void)makeAliasable { }
- (BOOL)isAliasable { return NO; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ [_buffer gpuAddress] }; }

- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index
{
    AXMFunctionHandle *h = (AXMFunctionHandle *)function;

    if (index >= _count) {
        axm_error_once("function table: entry %lu of a table of %lu", (unsigned long)index, (unsigned long)_count);
        return;
    }
    if (h && (![h isKindOfClass:[AXMFunctionHandle class]] || h->_candidates != _candidates)) {
        /* (the number would be another pipeline's: its function, if it has one of that number at all) */
        axm_error_once("function table: a function handle that is not of the pipeline state the table was made by; the entry is left empty");
        h = nil;
    }
    ((uint64_t *)_buffer->_b.map)[index] = h ? h->_number : 0;
}
- (void)setFunctions:(const id<MTLFunctionHandle> __unsafe_unretained [])functions withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFunction:functions[i] atIndex:range.location + i];
}
@end

/* The handle of a function among a stage's candidates (the function object the descriptor linked, or one of its name). */
static AXMFunctionHandle *handle_of(AXMDevice *dev, NSArray *candidates, id<MTLFunction> function)
{
    NSUInteger at = function ? [candidates indexOfObjectIdenticalTo:function] : NSNotFound;

    for (NSUInteger i = 0; at == NSNotFound && function && i < candidates.count; i++)
        if ([[candidates[i] name] isEqualToString:function.name])
            at = i;
    if (at == NSNotFound) {
        axm_error_once("function handle: %s is none of the functions the pipeline's descriptor linked", function ? function.name.UTF8String : "nil");
        return nil;
    }
    AXMFunctionHandle *h = [AXMFunctionHandle new];
    h->_dev = dev;
    h->_name = [function.name copy];
    h->_type = function.functionType;
    h->_number = at + 1;
    h->_candidates = candidates;
    return h;
}

static AXMVisibleFunctionTable *table_of(AXMDevice *dev, NSArray *candidates, MTLVisibleFunctionTableDescriptor *d)
{
    AXMVisibleFunctionTable *t = [AXMVisibleFunctionTable new];
    const NSUInteger count = MAX(d.functionCount, 1u);

    /* (a buffer the processor writes and the card reads; a new one reads as zeroes: no function anywhere) */
    t->_dev = dev;
    t->_count = d.functionCount;
    t->_candidates = candidates;
    t->_buffer = (AXMBuffer *)[dev newBufferWithLength:count * sizeof(uint64_t) options:MTLResourceStorageModeShared];
    return t->_buffer ? t : nil;
}

/* (the two pipeline states' methods for function tables are here and nowhere else: their classes' own files have none of them) */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wobjc-protocol-method-implementation"
@implementation AXMComputePipelineState (Functions)
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function { return handle_of(_dev, _candidates ?: @[], function); }
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor
{
    return table_of(_dev, _candidates ?: @[], descriptor);
}
/* (functions compiled elsewhere and added to a pipeline that is made already: there is nothing compiled to add, and
 * what a table's lookups choose among is part of the kernel's module) */
- (id<MTLComputePipelineState>)newComputePipelineStateWithAdditionalBinaryFunctions:(NSArray<id<MTLFunction>> *)functions error:(NSError **)error
{
    if (!functions.count)
        return self;
    if (error)
        *error = axm_nserror(AXMErrorDomain, 1, @"functions added to a compute pipeline state that is made already are not in this driver: "
                             "link them with the descriptor (linkedFunctions)");
    return nil;
}
@end

@implementation AXMRenderPipelineState (Functions)
- (NSArray *)axmCandidatesOf:(MTLRenderStages)stage
{
    return (stage == MTLRenderStageFragment ? _fragmentCandidates : stage == MTLRenderStageVertex ? _vertexCandidates : nil) ?: @[];
}
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage
{
    return handle_of(_dev, [self axmCandidatesOf:stage], function);
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage
{
    return table_of(_dev, [self axmCandidatesOf:stage], descriptor);
}
- (id<MTLRenderPipelineState>)newRenderPipelineStateWithAdditionalBinaryFunctions:(MTLRenderPipelineFunctionsDescriptor *)functions error:(NSError **)error
{
    if (error)
        *error = axm_nserror(AXMErrorDomain, 1, @"functions added to a render pipeline state that is made already are not in this driver: "
                             "link them with the descriptor");
    return nil;
}
@end
#pragma clang diagnostic pop
