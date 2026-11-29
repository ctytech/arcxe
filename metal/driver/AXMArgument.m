/* SPDX-License-Identifier: MIT */
/*
 * Argument buffers. See AXMDriver.h, axm_argbuf.h (the arithmetic) and axm_vk.h (the heap).
 *
 * A Metal function may take a struct of textures, samplers, pointers to buffers and plain values as one buffer
 * argument, and a program fills such a buffer once and hands it to many draws. What the shader reads there, on
 * the card, is eight bytes per texture, sampler and pointer: the translator's shaders take a texture's eight bytes
 * as an index into one array of all the process's textures, a sampler's as an index into one of all its samplers,
 * and a pointer's as the buffer's address on the card. This file is the driver's side of that:
 *
 *   - Every texture and every sampler has a number from the moment it is made (its gpuResourceID): its slot in
 *     those arrays. Samplers of one state share a slot and a Vulkan sampler, since Metal counts the different
 *     samplers a program may put into argument buffers (maxArgumentBufferSamplerCount).
 *   - The arrays ("the heap") are one descriptor set of the Vulkan device, made the first time a function that
 *     reads one becomes a pipeline, and written whenever a texture or sampler comes or goes.
 *   - MTLArgumentEncoder. Metal's own base class of a device makes argument encoders out of two things a driver
 *     gives it: a layout for a struct type (where each member lies) and an encoder for a layout. The layout here
 *     is the struct as Apple's compiler laid it out, because that is where the translator's shaders read; the
 *     encoder writes the numbers and addresses there. A program may as well write them itself.
 *
 * Nothing here is taken from another driver.
 */
#import "AXMDriver.h"

#import <objc/message.h>
#import <objc/runtime.h>

_Static_assert(AXM_BIND_HEAP_SET == AXM_HEAP_SET, "the set the tables know the heap by is the one the Vulkan side makes");

/* Metal's own base classes of a layout and of an encoder (Metal.framework exports them; no public header). */
@interface _MTLIndirectArgumentBufferLayout : NSObject
- (void)setStructType:(MTLStructType *)type withDevice:(id<MTLDevice>)device;
@end
@interface _MTLIndirectArgumentEncoder : NSObject
- (instancetype)initWithLayout:(id)layout device:(id<MTLDevice>)device;
@end

/* --- the numbers ---------------------------------------------------------------------------------------------- */

/* The samplers of one state: one Vulkan sampler, one slot. */
@interface AXMSamplerSlot : NSObject {
@public
    VkSampler _sampler;
    uint32_t _slot;
    NSUInteger _users;
    NSData *_key;
}
@end
@implementation AXMSamplerSlot
@end

/* One Vulkan device in a process, so one heap and one table of numbers. */
static struct {
    NSRecursiveLock *lock;
    struct axm_ids textures, samplers;
    NSMapTable<NSNumber *, AXMTexture *> *texture_of;       /* by slot; the texture is not kept alive by it */
    NSMutableDictionary<NSData *, AXMSamplerSlot *> *sampler_by_state;
    NSMutableDictionary<NSNumber *, AXMSamplerSlot *> *sampler_by_slot;
    VkImageView empty_sampled, empty_storage;               /* what a slot holds whose texture has gone */
    bool heap_tried;
} g;

static void numbers_once(void)
{
    static dispatch_once_t once;

    dispatch_once(&once, ^{
        g.lock = [NSRecursiveLock new];
        g.texture_of = [NSMapTable strongToWeakObjectsMapTable];
        g.sampler_by_state = [NSMutableDictionary new];
        g.sampler_by_slot = [NSMutableDictionary new];
        /* the first slots are the driver's: slot 0 is "no texture", 1 to 5 the empty texture of each kind */
        if (axm_ids_init(&g.textures, AXM_HEAP_TEXTURES, 6) || axm_ids_init(&g.samplers, AXM_HEAP_SAMPLERS, 1))
            axm_error("no memory for the numbers of textures and samplers: none will have one");
    });
}

/* A sampler's state as bytes that are equal for equal states (field by field into zeroed memory: the bytes
 * between the fields are part of what is compared). */
static NSData *sampler_key(const struct axm_sampler_state *s)
{
    struct axm_sampler_state clean;

    memset(&clean, 0, sizeof(clean));
    clean.min_filter = s->min_filter;
    clean.mag_filter = s->mag_filter;
    clean.mip_filter = s->mip_filter;
    memcpy(clean.address, s->address, sizeof(clean.address));
    clean.compare = s->compare;
    clean.compare_on = s->compare_on;
    clean.pixel_coordinates = s->pixel_coordinates;
    clean.border = s->border;
    clean.max_anisotropy = s->max_anisotropy;
    clean.lod_min = s->lod_min;
    clean.lod_max = s->lod_max;
    clean.lod_bias = s->lod_bias;
    return [NSData dataWithBytes:&clean length:sizeof(clean)];
}

@implementation AXMDevice (ArgumentBuffers)

- (uint64_t)axmNumberTexture:(AXMTexture *)texture
{
    VkImageView sampled = VK_NULL_HANDLE, storage = VK_NULL_HANDLE;
    uint32_t slot;

    numbers_once();
    [g.lock lock];
    slot = axm_ids_take(&g.textures);
    if (slot) {
        [g.texture_of setObject:texture forKey:@(slot)];
        if (g.heap_tried) {
            [texture axmHeapViews:&sampled storage:&storage];
            axm_heap_write_texture(slot, sampled ?: g.empty_sampled, storage ?: g.empty_storage);
        }
    }
    [g.lock unlock];
    if (!slot)
        axm_error_once("more than %u textures at once: the ones beyond have no number (gpuResourceID 0) and cannot be named in an "
                       "argument buffer", AXM_HEAP_TEXTURES - 6);
    return axm_id_make(AXM_ID_TEXTURE, slot);
}

- (void)axmForgetTexture:(uint64_t)number
{
    const uint32_t slot = axm_id_slot(number, AXM_ID_TEXTURE, AXM_HEAP_TEXTURES);

    if (!slot)
        return;
    [g.lock lock];
    if (axm_ids_give(&g.textures, slot)) {
        [g.texture_of removeObjectForKey:@(slot)];
        /* (its view is about to go: the slot is left with the empty texture, so that a number that outlives its
         * texture reads nothing instead of what lies where the texture was) */
        if (g.heap_tried)
            axm_heap_write_texture(slot, g.empty_sampled, g.empty_storage);
    }
    [g.lock unlock];
}

- (AXMTexture *)axmTextureOfNumber:(uint64_t)number
{
    const uint32_t slot = axm_id_slot(number, AXM_ID_TEXTURE, AXM_HEAP_TEXTURES);
    AXMTexture *t = nil;

    if (!slot)
        return nil;
    [g.lock lock];
    t = [g.texture_of objectForKey:@(slot)];
    [g.lock unlock];
    return t;
}

/* The sampler takes the Vulkan sampler and the slot of its state: those of an equal state that is alive, or new ones. */
- (uint64_t)axmNumberSampler:(AXMSamplerState *)sampler
{
    NSData *key = sampler_key(&sampler->_state);
    AXMSamplerSlot *slot;
    uint32_t number = 0;

    numbers_once();
    [g.lock lock];
    slot = g.sampler_by_state[key];
    if (slot) {
        axm_sampler_destroy(sampler->_sampler);
        sampler->_sampler = slot->_sampler;
        slot->_users++;
        number = slot->_slot;
    } else if ((number = axm_ids_take(&g.samplers))) {
        slot = [AXMSamplerSlot new];
        slot->_sampler = sampler->_sampler;
        slot->_slot = number;
        slot->_users = 1;
        slot->_key = key;
        g.sampler_by_state[key] = slot;
        g.sampler_by_slot[@(number)] = slot;
        if (g.heap_tried)
            axm_heap_write_sampler(number, slot->_sampler);
    }
    [g.lock unlock];
    if (!number)
        axm_error_once("more than %u different sampler states at once: the ones beyond have no number (gpuResourceID 0) and cannot "
                       "be named in an argument buffer", AXM_HEAP_SAMPLERS - 1);
    return axm_id_make(AXM_ID_SAMPLER, number);
}

/* (the last sampler of a state takes the Vulkan sampler with it) */
- (void)axmForgetSampler:(uint64_t)number
{
    const uint32_t slot = axm_id_slot(number, AXM_ID_SAMPLER, AXM_HEAP_SAMPLERS);

    if (!slot)
        return;
    [g.lock lock];
    AXMSamplerSlot *s = g.sampler_by_slot[@(slot)];
    if (s && !--s->_users) {
        axm_sampler_destroy(s->_sampler);
        [g.sampler_by_state removeObjectForKey:s->_key];
        [g.sampler_by_slot removeObjectForKey:@(slot)];
        axm_ids_give(&g.samplers, slot);
    }
    [g.lock unlock];
}

/* The Vulkan sampler of the state a number names (every sampler of that state has it). */
- (VkSampler)axmVkSamplerOfNumber:(uint64_t)number
{
    const uint32_t slot = axm_id_slot(number, AXM_ID_SAMPLER, AXM_HEAP_SAMPLERS);
    VkSampler sampler = VK_NULL_HANDLE;

    if (!slot)
        return VK_NULL_HANDLE;
    [g.lock lock];
    sampler = g.sampler_by_slot[@(slot)] ? g.sampler_by_slot[@(slot)]->_sampler : VK_NULL_HANDLE;
    [g.lock unlock];
    return sampler;
}

- (VkDescriptorSetLayout)axmHeapLayout
{
    /* per reserved slot (1 to 5; 0 is as 1): the empty texture a number of 0 reads in a function that declares
     * this kind (the translator sends a number of 0 to the slot of the kind it declares) */
    static const struct { uint8_t dim; bool arrayed; } kinds[6] = { { AXM_DIM_2D, false }, { AXM_DIM_2D, false }, { AXM_DIM_2D, true },
                                                                    { AXM_DIM_3D, false }, { AXM_DIM_CUBE, false }, { AXM_DIM_CUBE, true } };
    AXMTexture *empty[6] = { nil };
    AXMSamplerState *none;
    VkDescriptorSetLayout layout;

    numbers_once();
    if (!axm_heap_possible())
        return VK_NULL_HANDLE;
    /* (made before the lock is taken: making them takes the device's own lock, and numbers them) */
    for (unsigned int i = 0; i < 6; i++)
        empty[i] = [self axmNoTextureOfDim:kinds[i].dim arrayed:kinds[i].arrayed multisampled:false storage:true];
    none = [self axmNoSampler];
    [g.lock lock];
    layout = axm_heap_layout();
    if (layout && !g.heap_tried) {
        g.heap_tried = true;
        for (unsigned int i = 0; i < 6; i++) {
            VkImageView sampled = VK_NULL_HANDLE, storage = VK_NULL_HANDLE;

            [empty[i] axmHeapViews:&sampled storage:&storage];
            axm_heap_write_texture(i, sampled, storage);
            if (i == 1) {
                g.empty_sampled = sampled;
                g.empty_storage = storage;
            }
        }
        if (none)
            axm_heap_write_sampler(0, none->_sampler);
        /* everything that is alive */
        for (NSNumber *slot in g.texture_of.keyEnumerator.allObjects) {
            AXMTexture *t = [g.texture_of objectForKey:slot];
            VkImageView sampled = VK_NULL_HANDLE, storage = VK_NULL_HANDLE;

            if (!t)
                continue;
            [t axmHeapViews:&sampled storage:&storage];
            axm_heap_write_texture(slot.unsignedIntValue, sampled ?: g.empty_sampled, storage ?: g.empty_storage);
        }
        for (NSNumber *slot in g.sampler_by_slot)
            axm_heap_write_sampler(slot.unsignedIntValue, g.sampler_by_slot[slot]->_sampler);
        axm_log("the heap of all textures and samplers: made, %u textures and %u sampler states written", g.textures.used, g.samplers.used);
    }
    [g.lock unlock];
    return layout;
}

@end

/* --- where the members of an argument buffer lie --------------------------------------------------------------- */

/*
 * The layout of one struct type. Metal's base class keeps the type; this adds the table of its members
 * (axm_arg_layout) and, for a member that points to another argument buffer, that buffer's layout.
 */
@interface AXMArgumentLayout : _MTLIndirectArgumentBufferLayout {
@public
    AXMDevice *_dev;
    struct axm_arg_layout _l;
    NSMutableDictionary<NSNumber *, AXMArgumentLayout *> *_nested;     /* by the argument index of the pointer */
    NSString *_why;                     /* why there is no layout of this type, if there is none */
}
@end

/* The bytes one value of a type takes and its alignment, as Apple's compiler lays structs out (what the type's
 * own description says: a struct's last member's end, an array's stride times its length). 0 for a type that
 * cannot be told. */
static uint64_t type_extent(MTLStructType *st, uint32_t *align);

static uint64_t member_extent(MTLStructMember *m, uint32_t *align)
{
    uint32_t size = 0, a = 0;

    *align = 1;
    if (m.dataType == MTLDataTypeStruct)
        return type_extent(m.structType, align);
    if (m.dataType == MTLDataTypeArray) {
        MTLArrayType *at = m.arrayType;
        uint64_t one = 0;

        if (at.elementType == MTLDataTypeStruct)
            one = type_extent(at.elementStructType, align);
        else if (at.elementType == MTLDataTypeArray)
            one = at.stride;            /* (an array of arrays: its stride is what one inner array takes) */
        else if (axm_arg_type((uint32_t)at.elementType, &size, &a) != AXM_ARG_NONE) {
            one = size;
            *align = a;
        }
        if (!one || !at.arrayLength || at.arrayLength > AXM_ARG_MAX_BYTES / MAX(at.stride, one))
            return 0;
        return (uint64_t)MAX(at.stride, one) * (at.arrayLength - 1) + one;
    }
    if (axm_arg_type((uint32_t)m.dataType, &size, &a) == AXM_ARG_NONE)
        return 0;
    *align = a;
    return size;
}

static uint64_t type_extent(MTLStructType *st, uint32_t *align)
{
    uint64_t end = 0;

    *align = 1;
    for (MTLStructMember *m in st.members) {
        uint32_t a = 1;
        const uint64_t bytes = member_extent(m, &a);

        if (!bytes || m.offset > AXM_ARG_MAX_BYTES - bytes)
            return 0;
        end = MAX(end, m.offset + bytes);
        *align = MAX(*align, a);
    }
    return end ? (end + *align - 1) & ~((uint64_t)*align - 1) : 0;
}

/* Whether something in a struct is a texture, a sampler or a buffer, however deep: then the struct is no run of
 * plain bytes, and its members have argument indices of their own. metal::array<T, N> is such a struct to Metal:
 * one member, "__elems", which is the array. */
static bool holds_resources(MTLStructType *st, unsigned depth)
{
    if (depth > 8)
        return false;
    for (MTLStructMember *m in st.members) {
        uint32_t size = 0, align = 1;
        MTLDataType t = m.dataType;

        if (t == MTLDataTypeArray) {
            MTLArrayType *at = m.arrayType;

            while (at.elementType == MTLDataTypeArray && at.elementArrayType)
                at = at.elementArrayType;
            if (at.elementType == MTLDataTypeStruct) {
                if (holds_resources(at.elementStructType, depth + 1))
                    return true;
                continue;
            }
            t = at.elementType;
        }
        if (t == MTLDataTypeStruct) {
            if (holds_resources(m.structType, depth + 1))
                return true;
            continue;
        }
        const uint8_t kind = axm_arg_type((uint32_t)t, &size, &align);
        if (kind == AXM_ARG_TEXTURE || kind == AXM_ARG_SAMPLER || kind == AXM_ARG_BUFFER)
            return true;
    }
    return false;
}

@implementation AXMArgumentLayout

- (void)dealloc { axm_arg_free(&_l); }

/* The struct type a pointer member points to, if that is an argument buffer of its own. */
static MTLStructType *nested_type(MTLPointerType *pt)
{
    return pt.elementIsArgumentBuffer && pt.elementType == MTLDataTypeStruct ? pt.elementStructType : nil;
}

- (void)axmNest:(MTLPointerType *)pt at:(NSUInteger)index
{
    MTLStructType *st = nested_type(pt);

    if (!st)
        return;
    AXMArgumentLayout *inner = [AXMArgumentLayout new];
    [inner setStructType:st withDevice:_dev];
    if (!_nested)
        _nested = [NSMutableDictionary new];
    _nested[@(index)] = inner;
}

- (void)setStructType:(MTLStructType *)type withDevice:(id<MTLDevice>)device
{
    /* A struct a function declares comes with every member's place (Apple's compiler's). One that Metal makes of
     * a program's list of descriptors (newArgumentEncoderWithArguments:) has none: every member is at 0. Then the
     * members are placed here, in the order of their indices. */
    bool placed = type.members.count <= 1;

    [super setStructType:type withDevice:device];
    _dev = [(id)device isKindOfClass:[AXMDevice class]] ? (AXMDevice *)device : nil;
    axm_arg_free(&_l);
    _nested = nil;
    _why = nil;
    for (MTLStructMember *m in type.members)
        placed |= m.offset != 0;
    [self axmAddMembersOf:type at:0 placed:placed depth:0];
    if (!_why && axm_arg_place(&_l))
        _why = @"it would be longer than a buffer can be";
    if (_why) {
        axm_error("no layout for an argument buffer: %s", _why.UTF8String);
        axm_arg_free(&_l);
    }
}

/* The members of a struct, each where it lies: base is where the struct itself begins in the argument buffer. */
- (void)axmAddMembersOf:(MTLStructType *)type at:(uint64_t)base placed:(bool)placed depth:(unsigned)depth
{
    for (MTLStructMember *m in type.members) {
        const uint64_t offset = placed ? base + m.offset : AXM_ARG_UNPLACED;
        const uint32_t index = (uint32_t)MIN(m.argumentIndex, (NSUInteger)UINT32_MAX);
        uint32_t size = 0, align = 1, count = 1;
        uint8_t kind = axm_arg_type((uint32_t)m.dataType, &size, &align);

        if (m.dataType == MTLDataTypeArray) {
            MTLArrayType *at = m.arrayType;

            kind = axm_arg_type((uint32_t)at.elementType, &size, &align);
            if (kind == AXM_ARG_TEXTURE || kind == AXM_ARG_SAMPLER || kind == AXM_ARG_BUFFER ||
                (kind == AXM_ARG_CONSTANT && at.argumentIndexStride)) {
                /* each element has an argument index of its own */
                count = (uint32_t)MIN(at.arrayLength, (NSUInteger)UINT32_MAX);
                if (kind == AXM_ARG_BUFFER)
                    for (NSUInteger e = 0; e < at.arrayLength && e < 4096; e++)
                        [self axmNest:at.elementPointerType at:m.argumentIndex + e];
            } else {
                /* an array of plain values as one member: constantDataAtIndex: gives its beginning */
                const uint64_t bytes = member_extent(m, &align);

                kind = bytes && bytes <= UINT32_MAX ? AXM_ARG_CONSTANT : AXM_ARG_NONE;
                size = (uint32_t)bytes;
            }
        } else if (m.dataType == MTLDataTypeStruct && placed && depth < 8 && holds_resources(m.structType, 0)) {
            /* a struct of resources (metal::array<T, N> of textures, samplers or buffers; a struct the program
             * groups its resources in): its members are the argument buffer's own, at the struct's place */
            [self axmAddMembersOf:m.structType at:base + m.offset placed:true depth:depth + 1];
            if (_why)
                break;
            continue;
        } else if (m.dataType == MTLDataTypeStruct) {
            const uint64_t bytes = member_extent(m, &align);

            kind = bytes && bytes <= UINT32_MAX ? AXM_ARG_CONSTANT : AXM_ARG_NONE;
            size = (uint32_t)bytes;
        } else if (kind == AXM_ARG_BUFFER) {
            [self axmNest:m.pointerType at:m.argumentIndex];
        }
        if (kind == AXM_ARG_NONE || axm_arg_add(&_l, kind, index, count, size, align, offset)) {
            _why = [NSString stringWithFormat:@"member %@ (argument index %lu, data type %lu) is of a kind that is not in this driver, "
                    "or lies where no member can", m.name, (unsigned long)m.argumentIndex, (unsigned long)m.dataType];
            break;
        }
    }
}

- (id<MTLDevice>)device { return _dev; }
- (NSUInteger)encodedLength { return (NSUInteger)_l.length; }
- (NSUInteger)alignment { return _l.align ? _l.align : 1; }
- (NSUInteger)stride { return (NSUInteger)_l.length; }
/* (the bytes are the struct as the function declares it: what Metal asks before it corrects what it says of the
 * members' places) */
- (BOOL)bufferLayoutMatchesFrontEndLayout { return YES; }
- (NSUInteger)constantOffsetAtIndex:(NSUInteger)index
{
    uint32_t element = 0;
    const struct axm_arg_member *m = index <= UINT32_MAX ? axm_arg_find(&_l, (uint32_t)index, &element) : NULL;

    return m ? (NSUInteger)axm_arg_offset(m, element) : 0;
}
- (id)bufferLayoutForResourceAtIndex:(NSUInteger)index { return _nested[@(index)]; }
/* (what Metal's validation reads of an encoded buffer: the eight bytes of a member) */
- (uint64_t)axmNumberAt:(NSUInteger)index in:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
{
    uint32_t element = 0;
    const struct axm_arg_member *m = index <= UINT32_MAX ? axm_arg_find(&_l, (uint32_t)index, &element) : NULL;

    return m && [(id)buffer isKindOfClass:[AXMBuffer class]] ?
           axm_id_read(((AXMBuffer *)buffer)->_b.map, ((AXMBuffer *)buffer)->_b.size, offset + axm_arg_offset(m, element)) : 0;
}
- (NSUInteger)uniqueIdentifierForTextureAtIndex:(NSUInteger)index inIndirectArgumentBuffer:(id<MTLBuffer>)buffer atOffset:(NSUInteger)offset
{
    return (NSUInteger)[self axmNumberAt:index in:buffer offset:offset];
}
- (NSUInteger)uniqueIdentifierForSamplerAtIndex:(NSUInteger)index inIndirectArgumentBuffer:(id<MTLBuffer>)buffer atOffset:(NSUInteger)offset
{
    return (NSUInteger)[self axmNumberAt:index in:buffer offset:offset];
}
- (void *)virtualAddressForBufferAtIndex:(NSUInteger)index inIndirectArgumentBuffer:(id<MTLBuffer>)buffer atOffset:(NSUInteger)offset
{
    return (void *)(uintptr_t)[self axmNumberAt:index in:buffer offset:offset];
}
@end

/* --- the encoder ----------------------------------------------------------------------------------------------- */

@interface AXMArgumentEncoder : _MTLIndirectArgumentEncoder <MTLArgumentEncoder> {
@public
    AXMArgumentLayout *_layout;
    AXMDevice *_dev;
    AXMBuffer *_buffer;
    NSUInteger _offset;
    NSString *_axmLabel;
}
@end

@implementation AXMArgumentEncoder

- (instancetype)initWithLayout:(id)layout device:(id<MTLDevice>)device
{
    if ((self = [super initWithLayout:layout device:device])) {
        _layout = layout;
        _dev = (AXMDevice *)device;
    }
    return self;
}

- (id<MTLDevice>)device { return _dev; }
- (id)layout { return _layout; }
- (NSString *)label { return _axmLabel; }
- (void)setLabel:(NSString *)label { _axmLabel = [label copy]; }
- (NSUInteger)encodedLength { return _layout.encodedLength; }
- (NSUInteger)alignment { return _layout.alignment; }

- (void)setArgumentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset
{
    _buffer = [(id)buffer isKindOfClass:[AXMBuffer class]] ? (AXMBuffer *)buffer : nil;
    _offset = offset;
    if (buffer && !_buffer)
        axm_error_once("setArgumentBuffer: a buffer that is not this device's");
}
- (void)setIndirectArgumentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset { [self setArgumentBuffer:buffer offset:offset]; }
- (void)setArgumentBuffer:(id<MTLBuffer>)buffer startOffset:(NSUInteger)start arrayElement:(NSUInteger)element
{
    [self setArgumentBuffer:buffer offset:start + element * _layout.encodedLength];
}

/* Where the member with an argument index lies in the buffer that is set, if it is of this kind and all of it
 * is inside the buffer; NULL, with the reason said once, if not. */
- (uint8_t *)axmPlaceOf:(NSUInteger)index kind:(uint8_t)kind bytes:(uint32_t *)bytes
{
    uint32_t element = 0;
    const struct axm_arg_member *m = index <= UINT32_MAX ? axm_arg_find(&_layout->_l, (uint32_t)index, &element) : NULL;

    if (!m || m->kind != kind) {
        axm_error_once("an argument encoder was given something for argument index %lu, which its struct has not or has as another "
                       "kind of thing", (unsigned long)index);
        return NULL;
    }
    /* (the bytes of a private buffer are not the program's to write: Metal wants an argument buffer the CPU can see) */
    uint8_t *base = _buffer ? [_buffer contents] : NULL;
    const uint64_t at = (uint64_t)_offset + axm_arg_offset(m, element);
    if (!base || at > _buffer->_b.size || m->size > _buffer->_b.size - at) {
        axm_error_once("an argument encoder has no buffer the CPU can see, or the buffer ends before the member at argument index %lu",
                       (unsigned long)index);
        return NULL;
    }
    if (bytes)
        *bytes = m->size;
    return base + at;
}

- (void)axmWrite:(uint64_t)value at:(NSUInteger)index kind:(uint8_t)kind
{
    uint8_t *p = [self axmPlaceOf:index kind:kind bytes:NULL];

    if (p)
        memcpy(p, &value, sizeof(value));
}

- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index
{
    AXMTexture *t = [(id)texture isKindOfClass:[AXMTexture class]] ? (AXMTexture *)texture : nil;

    [self axmWrite:t ? t->_number : 0 at:index kind:AXM_ARG_TEXTURE];
}
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTexture:textures[i] atIndex:range.location + i];
}

- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index
{
    AXMSamplerState *s = [(id)sampler isKindOfClass:[AXMSamplerState class]] ? (AXMSamplerState *)sampler : nil;

    [self axmWrite:s ? s->_number : 0 at:index kind:AXM_ARG_SAMPLER];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setSamplerState:samplers[i] atIndex:range.location + i];
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    AXMBuffer *b = [(id)buffer isKindOfClass:[AXMBuffer class]] ? (AXMBuffer *)buffer : nil;
    const uint64_t address = b ? [b gpuAddress] : 0;

    [self axmWrite:address ? address + offset : 0 at:index kind:AXM_ARG_BUFFER];
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}

- (void *)constantDataAtIndex:(NSUInteger)index
{
    return [self axmPlaceOf:index kind:AXM_ARG_CONSTANT bytes:NULL];
}

- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index
{
    AXMArgumentLayout *inner = [_layout bufferLayoutForResourceAtIndex:index];

    if (!inner) {
        axm_error_once("newArgumentEncoderForBufferAtIndex: argument index %lu is not a pointer to an argument buffer", (unsigned long)index);
        return nil;
    }
    return inner->_why ? nil : [[AXMArgumentEncoder alloc] initWithLayout:inner device:_dev];
}

/* (what this driver has not: said once by the driver's usual way, since Metal's base class would end the process) */
- (void)setRenderPipelineState:(id)state atIndex:(NSUInteger)index { axm_error_once("argument encoder: render pipeline states are not in this driver"); }
- (void)setComputePipelineState:(id)state atIndex:(NSUInteger)index { axm_error_once("argument encoder: compute pipeline states are not in this driver"); }
- (void)setIndirectCommandBuffer:(id)buffer atIndex:(NSUInteger)index { axm_error_once("argument encoder: indirect command buffers are not in this driver"); }
- (void)setAccelerationStructure:(id)structure atIndex:(NSUInteger)index { axm_error_once("argument encoder: acceleration structures are not in this driver"); }
- (void)setVisibleFunctionTable:(id)table atIndex:(NSUInteger)index { axm_error_once("argument encoder: function tables are not in this driver"); }
- (void)setIntersectionFunctionTable:(id)table atIndex:(NSUInteger)index { axm_error_once("argument encoder: function tables are not in this driver"); }
- (void)setDepthStencilState:(id)state atIndex:(NSUInteger)index { axm_error_once("argument encoder: depth-stencil states are not in this driver"); }
@end

@implementation AXMDevice (ArgumentEncoders)

/* The two things Metal's base class of a device asks a driver for when a program wants an argument encoder (from
 * a function, from a buffer binding or from a list of descriptors): the layout of a struct type, which it then
 * tells the type, and an encoder for a layout. */
- (id)newIndirectArgumentBufferLayoutWithStructType:(MTLStructType *)type
{
    AXMArgumentLayout *l = [AXMArgumentLayout new];

    l->_dev = self;
    return l;
}

- (id<MTLArgumentEncoder>)newIndirectArgumentEncoderWithLayout:(id)layout
{
    AXMArgumentLayout *l = [layout isKindOfClass:[AXMArgumentLayout class]] ? layout : nil;

    if (!l || l->_why) {
        axm_error("no argument encoder: %s", l ? l->_why.UTF8String : "the layout is not this driver's");
        return nil;
    }
    return [[AXMArgumentEncoder alloc] initWithLayout:l device:self];
}

@end

/* --- what a function says of its arguments, for Metal's own code ------------------------------------------------ */

/*
 * -[MTLFunction newArgumentEncoderWithBufferIndex:] is a method of Metal's own function object. It asks the
 * function what it says of its arguments (reflectionWithOptions:binaryArchives: and its like), finds the buffer
 * and hands its struct type to the device, as above. That reflection it asks of the device's compiler, which for a
 * device of another maker wants a compiler plugin of that maker's inside Apple's compiler service; this driver has
 * none, and the answer is nil. The library, though, holds the same account, written by Apple's compiler, and
 * Metal's own class reads it (axm_function_reflection, which the pipeline states use for what they say of their
 * arguments). So for functions of this driver's devices, and for no others, the question is answered from the
 * library. The methods are Metal's, replaced in the running process; a function of another device goes the way
 * it always went.
 */
static id (*g_reflection_archives)(id, SEL, NSUInteger, id);
static id (*g_reflection_library)(id, SEL, NSUInteger, id);

static id reflection_of(id function, SEL sel, NSUInteger options, id other, id (*original)(id, SEL, NSUInteger, id))
{
    id device = [function respondsToSelector:@selector(device)] ? [function device] : nil;

    if ([device isKindOfClass:[AXMDevice class]])
        return axm_function_reflection(device, function);
    return original ? original(function, sel, options, other) : nil;
}
static id reflection_archives(id self, SEL sel, NSUInteger options, id archives)
{
    return reflection_of(self, sel, options, archives, g_reflection_archives);
}
static id reflection_library(id self, SEL sel, NSUInteger options, id library)
{
    return reflection_of(self, sel, options, library, g_reflection_library);
}

void axm_argument_hooks(void)
{
    static dispatch_once_t once;

    dispatch_once(&once, ^{
        Class cls = NSClassFromString(@"_MTLFunction");
        Method a = cls ? class_getInstanceMethod(cls, sel_registerName("reflectionWithOptions:binaryArchives:")) : NULL;
        Method l = cls ? class_getInstanceMethod(cls, sel_registerName("reflectionWithOptions:pipelineLibrary:")) : NULL;

        /* (only methods of exactly this shape: an unsigned integer and an object in, an object out) */
        if (a && !strcmp(method_getTypeEncoding(a) ?: "", "@32@0:8Q16@24"))
            g_reflection_archives = (id (*)(id, SEL, NSUInteger, id))method_setImplementation(a, (IMP)reflection_archives);
        if (l && !strcmp(method_getTypeEncoding(l) ?: "", "@32@0:8Q16@24"))
            g_reflection_library = (id (*)(id, SEL, NSUInteger, id))method_setImplementation(l, (IMP)reflection_library);
        if (!g_reflection_archives)
            axm_error("Metal's function objects have not the method this driver answers for them: a function gives no argument "
                      "encoder (newArgumentEncoderWithBufferIndex:); the device's newArgumentEncoderWithArguments: does");
    });
}
