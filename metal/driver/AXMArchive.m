/* SPDX-License-Identifier: MIT */
/*
 * Binary archives (MTLBinaryArchive). On a device of Apple's an archive holds pipelines compiled for the GPU, so
 * that a program need not compile them again when it next runs; a pipeline state can be asked for "only if it is
 * in one of these archives" (MTLPipelineOptionFailOnBinaryArchiveMiss).
 *
 * Here what is compiled is kept elsewhere, and for every program without its asking: the translations in the store
 * on disk (axm_store.h), what the card's compiler made of them in Mesa's cache beside it. So an archive of this
 * driver is the list of the pipelines that were added to it, each known by its functions' bitcode and by what it
 * draws into: adding a pipeline makes it once (which fills the two stores), a pipeline state asked for with "fail
 * if it is not in the archive" is made if the list has it, and the file an archive is written to holds the list.
 * An archive from a file reads the list back; a file that is not such a list is refused, as Apple's device refuses
 * a file that is none of its own.
 */
#import "AXMDriver.h"

#import <CommonCrypto/CommonDigest.h>

static const char k_magic[8] = { 'A', 'X', 'M', 'A', 'R', 'C', 'H', '1' };

static void key_function(CC_SHA256_CTX *ctx, id function)
{
    id raw = [function respondsToSelector:@selector(bitcodeData)] ? [function bitcodeData] : nil;
    NSData *bitcode = [raw isKindOfClass:[NSData class]] ? [NSData dataWithData:raw] : nil;
    const uint32_t length = (uint32_t)bitcode.length;

    /* (the length too: no function, and so no bitcode, is not the same as the next function's bytes) */
    CC_SHA256_Update(ctx, &length, sizeof(length));
    CC_SHA256_Update(ctx, bitcode.bytes, (CC_LONG)bitcode.length);
}

/* (render and mesh pipeline descriptors name these alike) */
static void key_targets(CC_SHA256_CTX *ctx, MTLRenderPipelineDescriptor *d)
{
    uint32_t words[AXM_MAX_COLOR + 3];

    for (NSUInteger i = 0; i < AXM_MAX_COLOR; i++)
        words[i] = (uint32_t)d.colorAttachments[i].pixelFormat;
    words[AXM_MAX_COLOR] = (uint32_t)d.depthAttachmentPixelFormat;
    words[AXM_MAX_COLOR + 1] = (uint32_t)d.stencilAttachmentPixelFormat;
    words[AXM_MAX_COLOR + 2] = (uint32_t)MAX(d.rasterSampleCount, 1u);
    CC_SHA256_Update(ctx, words, sizeof(words));
}

static NSData *key_end(CC_SHA256_CTX *ctx)
{
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];

    CC_SHA256_Final(digest, ctx);
    return [NSData dataWithBytes:digest length:sizeof(digest)];
}

NSData *axm_archive_key_render(MTLRenderPipelineDescriptor *d)
{
    CC_SHA256_CTX ctx;

    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, "render", 6);
    key_function(&ctx, d.vertexFunction);
    key_function(&ctx, d.fragmentFunction);
    key_targets(&ctx, d);
    return key_end(&ctx);
}

NSData *axm_archive_key_mesh(MTLMeshRenderPipelineDescriptor *d)
{
    CC_SHA256_CTX ctx;

    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, "mesh", 4);
    key_function(&ctx, d.objectFunction);
    key_function(&ctx, d.meshFunction);
    key_function(&ctx, d.fragmentFunction);
    key_targets(&ctx, (MTLRenderPipelineDescriptor *)d);
    return key_end(&ctx);
}

NSData *axm_archive_key_compute(id<MTLFunction> kernel)
{
    CC_SHA256_CTX ctx;

    CC_SHA256_Init(&ctx);
    CC_SHA256_Update(&ctx, "compute", 7);
    key_function(&ctx, kernel);
    return key_end(&ctx);
}

@implementation AXMBinaryArchive {
    AXMDevice *_dev;
    NSString *_label;
    NSMutableSet<NSData *> *_keys;
}
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }

- (bool)axmHas:(NSData *)key
{
    @synchronized(self) {
        return [_keys containsObject:key];
    }
}
- (void)axmAdd:(NSData *)key
{
    @synchronized(self) {
        [_keys addObject:key];
    }
}

/*
 * A pipeline is added by making it, without the archives its descriptor names: that translates its functions and
 * compiles them for the card, which is what the two stores then hold. One that cannot be made is not added.
 */
- (BOOL)addRenderPipelineFunctionsWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
    MTLRenderPipelineDescriptor *d = [descriptor copy];

    d.binaryArchives = nil;
    if (![_dev newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:NULL error:error])
        return NO;
    [self axmAdd:axm_archive_key_render(descriptor)];
    return YES;
}
- (BOOL)addMeshRenderPipelineFunctionsWithDescriptor:(MTLMeshRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
    MTLMeshRenderPipelineDescriptor *d = [descriptor copy];

    d.binaryArchives = nil;
    if (![_dev newRenderPipelineStateWithMeshDescriptor:d options:MTLPipelineOptionNone reflection:NULL error:error])
        return NO;
    [self axmAdd:axm_archive_key_mesh(descriptor)];
    return YES;
}
- (BOOL)addComputePipelineFunctionsWithDescriptor:(MTLComputePipelineDescriptor *)descriptor error:(NSError **)error
{
    MTLComputePipelineDescriptor *d = [descriptor copy];

    d.binaryArchives = nil;
    if (![_dev newComputePipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:NULL error:error])
        return NO;
    [self axmAdd:axm_archive_key_compute(descriptor.computeFunction)];
    return YES;
}
- (BOOL)addTileRenderPipelineFunctionsWithDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor error:(NSError **)error
{
    if (error)
        *error = axm_nserror(AXMErrorDomain, 1, @"tile render pipelines are not in this driver");
    return NO;
}
/* (a function by itself, for the pipelines that will name it as one they link: nothing of it is compiled until
 * a pipeline is made of it, so there is nothing to keep, and nothing to refuse) */
- (BOOL)addFunctionWithDescriptor:(MTLFunctionDescriptor *)descriptor library:(id<MTLLibrary>)library error:(NSError **)error
{
    if (error)
        *error = nil;
    return YES;
}

- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error
{
    NSMutableData *file = [NSMutableData dataWithBytes:k_magic length:sizeof(k_magic)];

    if (error)
        *error = nil;
    @synchronized(self) {
        if (!_keys.count) {
            if (error)
                *error = axm_nserror(AXMErrorDomain, 1, @"the binary archive holds no pipeline: there is nothing to write");
            return NO;
        }
        /* (in an order of its own, so that the same archive is the same file) */
        for (NSData *key in [_keys.allObjects sortedArrayUsingComparator:^NSComparisonResult(NSData *a, NSData *b) {
            const int c = memcmp(a.bytes, b.bytes, MIN(a.length, b.length));

            return c < 0 ? NSOrderedAscending : c > 0 ? NSOrderedDescending : NSOrderedSame;
        }])
            [file appendData:key];
    }
    return [file writeToURL:url options:NSDataWritingAtomic error:error];
}

+ (AXMBinaryArchive *)axmWithDevice:(AXMDevice *)dev descriptor:(MTLBinaryArchiveDescriptor *)d error:(NSError **)error
{
    AXMBinaryArchive *a = [AXMBinaryArchive new];

    if (error)
        *error = nil;
    a->_dev = dev;
    a->_keys = [NSMutableSet new];
    if (d.url) {
        NSData *file = [NSData dataWithContentsOfURL:d.url options:0 error:error];

        if (!file)
            return nil;
        if (file.length < sizeof(k_magic) || memcmp(file.bytes, k_magic, sizeof(k_magic)) ||
            (file.length - sizeof(k_magic)) % CC_SHA256_DIGEST_LENGTH) {
            if (error)
                *error = axm_nserror(AXMErrorDomain, 1, @"%@ is no binary archive of this driver", d.url.path);
            return nil;
        }
        for (NSUInteger at = sizeof(k_magic); at < file.length; at += CC_SHA256_DIGEST_LENGTH)
            [a->_keys addObject:[file subdataWithRange:NSMakeRange(at, CC_SHA256_DIGEST_LENGTH)]];
    }
    return a;
}
@end

bool axm_archives_have(NSArray *archives, NSData *key)
{
    for (id archive in archives)
        if ([archive isKindOfClass:[AXMBinaryArchive class]] && [(AXMBinaryArchive *)archive axmHas:key])
            return true;
    return false;
}

@implementation AXMDevice (BinaryArchives)
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)d error:(NSError **)error
{
    return [AXMBinaryArchive axmWithDevice:self descriptor:d error:error];
}
@end
