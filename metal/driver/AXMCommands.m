/* SPDX-License-Identifier: MIT */
/* Queues, command buffers, and the render, compute and blit encoders. See AXMDriver.h. */
#import "AXMDriver.h"
#import "axm_pipe.h"

#include <time.h>

#import <QuartzCore/CABase.h>
#include <stdatomic.h>

static char g_in_handler;               /* a queue's _handlers carries this as its mark: see axmEnded: */

/*
 * A serial queue of the driver's own for a command queue's handlers. With target, its blocks run on the program's
 * queue (what setCompletionQueue: and setSubmissionQueue: ask for: SkyLight, CoreDisplay and Core Animation give a
 * command queue two dispatch queues of their own when they make it), one after the other in the order they were
 * handed over, and what is asked of the program's queue (its specifics, dispatch_assert_queue) holds inside them.
 * It takes the place of old only when old has run what it still holds, so that no handler overtakes an earlier one.
 */
static dispatch_queue_t axm_handler_queue(dispatch_queue_t old, dispatch_queue_t target, const char *label, const void *mark)
{
    dispatch_queue_t q = dispatch_queue_create_with_target(label, DISPATCH_QUEUE_SERIAL, target);

    dispatch_queue_set_specific(q, mark, (void *)1, NULL);
    if (old) {
        dispatch_suspend(q);
        dispatch_async(old, ^{ dispatch_resume(q); });
    }
    return q;
}

static inline void axm_cb_hold(__unsafe_unretained AXMCommandBuffer *cb, __unsafe_unretained id object)
{
    const void *p = (__bridge const void *)object;
    const unsigned slot = (unsigned)(((uintptr_t)p >> 4) & (AXM_HELD_RECENT - 1));

    if (!object || cb->_recent[slot] == p)
        return;
    [cb hold:object];
}

static inline VkImageView axm_tex_view(__unsafe_unretained AXMTexture *tex, uint8_t dim, bool arrayed)
{
    const VkImageViewType want = dim == AXM_DIM_3D ? VK_IMAGE_VIEW_TYPE_3D :
                                 dim == AXM_DIM_CUBE ? (arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE) :
                                 dim == AXM_DIM_1D ? (arrayed ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D) :
                                 arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;

    return __builtin_expect(want == tex->_viewType, 1) ? tex->_view : [tex axmViewForDim:dim arrayed:arrayed];
}

/* --- a stage's set, written from the encoder's slots ----------------------------------------------------------- */

static VkDescriptorSet write_set(__unsafe_unretained AXMCommandBuffer *cb, __unsafe_unretained AXMShader *fn, __unsafe_unretained AXMModule *m,
                                 const struct axm_slots *slots, uint32_t *dyn, bool *plain);

VkDescriptorSet axm_write_set(__unsafe_unretained AXMCommandBuffer *cb, __unsafe_unretained AXMShader *fn, __unsafe_unretained AXMModule *m,
                              const struct axm_slots *slots, uint32_t *dyn, bool *plain)
{
    const uint64_t t0 = axm_stat_t0();
    const VkDescriptorSet set = write_set(cb, fn, m, slots, dyn, plain);

    axm_stat(AXM_STAT_SETS, 1);
    axm_stat_ns(AXM_STAT_NS_SETS, t0);
    return set;
}

/* An offset the card can be given for a buffer of this size: inside it, and a multiple of what the card asks. */
static inline bool offset_ok(uint64_t offset, uint64_t size, uint64_t align)
{
    return offset < size && !(align > 1 && offset % align);
}

static inline uint64_t axm_mix64(uint64_t h, uint64_t v)
{
    v ^= v >> 30;
    v *= 0xbf58476d1ce4e5b9ull;
    v ^= v >> 27;
    v *= 0x94d049bb133111ebull;
    v ^= v >> 31;
    return (h ^ v) * 0x100000001b3ull;
}

bool axm_stage_bind(__unsafe_unretained AXMCommandBuffer *cb, VkPipelineBindPoint point, VkPipelineLayout layout, uint32_t number,
                    __unsafe_unretained AXMShader *fn, __unsafe_unretained AXMModule *m, const struct axm_slots *s,
                    struct axm_stage_set *have, bool rebind)
{
    const struct axm_bind_table *t = m->_table;
    const uint32_t moved = s->offDirty & m->_used;
    uint32_t dyn[AXM_DYN_MAX] = { 0 };
    /* (a set that holds members of an argument buffer is made of the buffer's bytes, which may have changed since
     * the last draw without the encoder being told: it is written for every draw) */
    bool write = !have->set || have->m != m || !have->plain || s->dirty || t->embedded || (s->bufDirty & m->_used) || (moved & ~m->_dyn);
    const uint64_t align = axm_vk_info()->limits.minStorageBufferOffsetAlignment;

    if (!t->n)
        return true;
    if (!write) {
        if (!rebind && !(moved & m->_dyn))
            return true;
        /* the set as it is, with the offsets of now; one the card cannot be given: written anew, with zeroes there */
        for (uint32_t k = 0; k < m->_ndyn && !write; k++) {
            __unsafe_unretained AXMBuffer *b = s->buffer[m->_dynSlot[k]];

            if (!b || !offset_ok(s->offset[m->_dynSlot[k]], b->_b.size, align))
                write = true;
            else
                dyn[k] = (uint32_t)s->offset[m->_dynSlot[k]];
        }
    }
    if (write) {
        bool cacheable = t->n <= AXM_SET_CACHE_MAX_BIND && !t->embedded;
        uint64_t key_a[AXM_SET_CACHE_MAX_BIND], key_b[AXM_SET_CACHE_MAX_BIND];
        __unsafe_unretained AXMTexture *wr_tex[AXM_SET_CACHE_MAX_BIND];
        uint32_t nwr = 0;
        uint32_t cache_slot = 0;

        if (cacheable) {
            uint64_t h = 14695981039346656037ull;

            h = axm_mix64(h, (uint64_t)(uintptr_t)m->_layout);
            h = axm_mix64(h, t->n);
            memset(dyn, 0, sizeof(dyn));
            for (uint32_t i = 0; i < t->n && cacheable; i++) {
                const struct axm_bind_entry *e = &t->e[i];

                if (e->count > 1) {
                    cacheable = false;
                    break;
                }
                switch (e->res) {
                case AXM_RES_BUFFER: {
                    __unsafe_unretained AXMBuffer *b = s->buffer[e->slot];
                    const uint64_t offset = s->offset[e->slot];
                    const int k = m->_dynOf[i];

                    if (!b || !offset_ok(offset, b->_b.size, align)) {
                        cacheable = false;
                        break;
                    }
                    if (k >= 0) {
                        dyn[k] = (uint32_t)offset;
                        key_a[i] = (uint64_t)(uintptr_t)b->_b.buf;
                        key_b[i] = 0;
                    } else {
                        key_a[i] = (uint64_t)(uintptr_t)b->_b.buf;
                        key_b[i] = offset;
                    }
                    break;
                }
                case AXM_RES_TEXTURE:
                case AXM_RES_STORAGE_TEXTURE: {
                    const bool storage = e->res == AXM_RES_STORAGE_TEXTURE;
                    __unsafe_unretained AXMTexture *tex = s->texture[e->slot];

                    if (!tex || (storage && !((tex->_parent ?: tex)->_i.d.usage & VK_IMAGE_USAGE_STORAGE_BIT))) {
                        cacheable = false;
                        break;
                    }
                    const VkImageView view = axm_tex_view(tex, e->dim, e->arrayed);
                    if (!view) {
                        cacheable = false;
                        break;
                    }
                    key_a[i] = (uint64_t)(uintptr_t)view;
                    key_b[i] = storage ? 1 : 0;
                    if (storage)
                        wr_tex[nwr++] = tex;
                    break;
                }
                case AXM_RES_SAMPLER: {
                    __unsafe_unretained AXMSamplerState *smp = s->sampler[e->slot];

                    if (!smp) {
                        cacheable = false;
                        break;
                    }
                    key_a[i] = (uint64_t)(uintptr_t)smp->_sampler;
                    key_b[i] = 0;
                    break;
                }
                case AXM_RES_STATIC_SAMPLER:
                    key_a[i] = (uint64_t)(uintptr_t)m->_statics[e->slot];
                    key_b[i] = 0;
                    break;
                case AXM_RES_TEXEL_BUFFER:
                case AXM_RES_STORAGE_TEXEL_BUFFER: {
                    const bool storage = e->res == AXM_RES_STORAGE_TEXEL_BUFFER;
                    __unsafe_unretained AXMTexelBuffer *tb = s->texels[e->slot];

                    if (!tb || tb->_f->kind != e->comp || (storage && !tb->_storage)) {
                        cacheable = false;
                        break;
                    }
                    key_a[i] = (uint64_t)(uintptr_t)tb->_view;
                    key_b[i] = storage ? 1 : 0;
                    break;
                }
                default:
                    cacheable = false;
                    break;
                }
                if (cacheable) {
                    h = axm_mix64(h, key_a[i]);
                    h = axm_mix64(h, key_b[i]);
                }
            }
            if (cacheable) {
                cache_slot = (uint32_t)(h & (AXM_SET_CACHE_SIZE - 1));
                const struct axm_set_cache_entry *ce = &cb->_setCache[cache_slot];
                if (ce->layout == m->_layout && ce->set && ce->n == t->n &&
                    !memcmp(ce->a, key_a, t->n * sizeof(key_a[0])) &&
                    !memcmp(ce->b, key_b, t->n * sizeof(key_b[0]))) {
                    for (uint32_t k = 0; k < nwr; k++)
                        [cb axmWrites:wr_tex[k]];
                    have->set = ce->set;
                    have->m = m;
                    have->plain = true;
                    axm_cmd_bind_set_at(&cb->_c, point, layout, number, have->set, m->_ndyn, dyn);
                    return true;
                }
            }
        }
        {
            bool plain = true;

            memset(dyn, 0, sizeof(dyn));
            have->set = axm_write_set(cb, fn, m, s, dyn, &plain);
            have->m = m;
            have->plain = plain;
            if (!have->set)
                return false;
            if (cacheable && plain) {
                struct axm_set_cache_entry *ce = &cb->_setCache[cache_slot];

                ce->layout = m->_layout;
                ce->set = have->set;
                ce->n = t->n;
                memcpy(ce->a, key_a, t->n * sizeof(key_a[0]));
                memcpy(ce->b, key_b, t->n * sizeof(key_b[0]));
            }
        }
    }
    axm_cmd_bind_set_at(&cb->_c, point, layout, number, have->set, m->_ndyn, dyn);
    return true;
}

static VkDescriptorSet write_set(__unsafe_unretained AXMCommandBuffer *cb, __unsafe_unretained AXMShader *fn, __unsafe_unretained AXMModule *m,
                                 const struct axm_slots *slots, uint32_t *dyn, bool *plain)
{
    const struct axm_bind_table *t = m->_table;
    /* (Nothing here is counted: the device outlives the function, and what a slot names is kept by the command
     * buffer since it was set. A set is written for every draw that changed a slot, and counting each buffer and
     * texture up and down again was a sixth of a draw's cost.) */
    __unsafe_unretained AXMDevice *dev = fn->_dev;
    VkWriteDescriptorSet writes[AXM_BIND_MAX];
    union { VkDescriptorBufferInfo buffer; VkDescriptorImageInfo image; VkBufferView texels; } what[AXM_BIND_MAX];
    VkDescriptorImageInfo few[AXM_SLOTS_TEXTURE];       /* the textures of arrays of them (more of them: from the heap) */
    VkWriteDescriptorSetAccelerationStructureKHR rays[8];
    VkAccelerationStructureKHR handles[8];
    uint32_t nrays = 0;
    VkDescriptorImageInfo *more = few;
    const uint32_t cap = MAX(t->images, (uint32_t)AXM_SLOTS_TEXTURE);
    uint32_t nmore = 0;
    const VkDescriptorSet set = axm_cmd_alloc_set(&cb->_c, m->_layout);
    const uint64_t align = axm_vk_info()->limits.minStorageBufferOffsetAlignment;
    bool ok = false;

    if (!set) {
        axm_error_once("no descriptor set for the arguments of %s: the card gave none", fn->_name.UTF8String);
        return VK_NULL_HANDLE;
    }
    if (cap > AXM_SLOTS_TEXTURE && !(more = malloc(cap * sizeof(*more))))
        return VK_NULL_HANDLE;
    memset(writes, 0, t->n * sizeof(writes[0]));
    memset(what, 0, t->n * sizeof(what[0]));
    for (uint32_t i = 0; i < t->n; i++) {
        const struct axm_bind_entry *e = &t->e[i];
        VkWriteDescriptorSet *w = &writes[i];

        w->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w->dstSet = set;
        w->dstBinding = e->binding;
        w->descriptorCount = 1;
        switch (e->res) {
        case AXM_RES_BUFFER: {
            __unsafe_unretained AXMBuffer *b = slots->buffer[e->slot];
            uint64_t offset = slots->offset[e->slot];

            const int k = m->_dynOf[i];

            /* A slot the program left empty, or an offset the card cannot take, is given a buffer of zeroes: the
             * card is never handed nothing. */
            if (!b || !offset_ok(offset, b->_b.size, align)) {
                if (!b)
                    axm_error_once("draw or dispatch: buffer %u of %s is not set; the function reads zeroes", e->slot, fn->_name.UTF8String);
                else
                    axm_error_once("draw or dispatch: buffer %u of %s has an offset (%llu) beyond its length or not a multiple of %llu",
                                   e->slot, fn->_name.UTF8String, offset, align);
                b = [dev axmNoBuffer];
                offset = 0;
                [cb hold:b];
                if (k >= 0)
                    *plain = false;
            }
            if (!b)
                goto done;
            /* (one whose offset is given at the bind: the set holds the buffer from its start) */
            if (k >= 0) {
                dyn[k] = (uint32_t)offset;
                offset = 0;
            }
            w->descriptorType = k >= 0 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            what[i].buffer.buffer = b->_b.buf;
            what[i].buffer.offset = offset;
            what[i].buffer.range = VK_WHOLE_SIZE;
            w->pBufferInfo = &what[i].buffer;
            break;
        }
        case AXM_RES_ACCELERATION: {
            /* (an acceleration structure is named through a structure of its own behind the write) */
            __unsafe_unretained AXMAccelerationStructure *a = slots->accel[e->slot];

            if (!a || nrays == sizeof(rays) / sizeof(rays[0])) {
                axm_error_once("draw or dispatch: acceleration structure %u of %s is not set (or the function has more than eight); not done",
                               e->slot, fn->_name.UTF8String);
                goto done;
            }
            handles[nrays] = a->_a.as;
            rays[nrays] = (VkWriteDescriptorSetAccelerationStructureKHR){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                                                                          .accelerationStructureCount = 1,
                                                                          .pAccelerationStructures = &handles[nrays] };
            w->descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
            w->pNext = &rays[nrays++];
            break;
        }
        case AXM_RES_INSTANCE_IDS: {
            /* the user IDs of the instances of the instance structure the stage has set (of the first, if it has several) */
            __unsafe_unretained AXMBuffer *b = nil;

            for (unsigned int k = 0; !b && k < AXM_SLOTS_BUFFER; k++)
                b = slots->accel[k] ? slots->accel[k]->_userIDs : nil;
            if (!b) {
                b = [dev axmNoBuffer];
                [cb hold:b];
            }
            if (!b)
                goto done;
            w->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            what[i].buffer.buffer = b->_b.buf;
            what[i].buffer.offset = 0;
            what[i].buffer.range = VK_WHOLE_SIZE;
            w->pBufferInfo = &what[i].buffer;
            break;
        }
        case AXM_RES_TEXTURE:
        case AXM_RES_STORAGE_TEXTURE: {
            const bool storage = e->res == AXM_RES_STORAGE_TEXTURE;
            /* one texture, or an array of them as one argument: slot, slot + 1, ... (the first in what[], the
             * others behind each other in more[]) */
            VkDescriptorImageInfo *infos = &what[i].image;

            if (e->count > 1) {
                if (e->count > cap - nmore)
                    goto done;
                infos = &more[nmore];
                nmore += e->count;
            }
            for (uint32_t k = 0; k < e->count; k++) {
                __unsafe_unretained AXMTexture *tex = slots->texture[e->slot + k];

                /* (a texture that cannot be written from a function, given to one that writes: as if none were set) */
                if (tex && storage && !((tex->_parent ?: tex)->_i.d.usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
                    axm_error_once("draw or dispatch: texture %u of %s is written by the function and was not made for that (its usage, "
                                   "or its pixel format)", e->slot + k, fn->_name.UTF8String);
                    tex = nil;
                }
                if (!tex) {
                    axm_error_once("draw or dispatch: texture %u of %s is not set", e->slot + k, fn->_name.UTF8String);
                    tex = [dev axmNoTextureOfDim:e->dim arrayed:e->arrayed multisampled:e->multisampled storage:storage];
                    [cb hold:tex];
                }
                if (!tex)
                    goto done;
                memset(&infos[k], 0, sizeof(infos[k]));
                infos[k].imageView = [tex axmViewForDim:e->dim arrayed:e->arrayed];
                infos[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                if (storage)
                    [cb axmWrites:tex];
            }
            w->descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            w->descriptorCount = e->count;
            w->pImageInfo = infos;
            break;
        }
        case AXM_RES_TEXEL_BUFFER:
        case AXM_RES_STORAGE_TEXEL_BUFFER: {
            /* A texture buffer: the slot must hold one, of texels the function reads as what it declares (floats,
             * or integers of one sign), and for a function that writes it, one that can be written. Anything else
             * is as if nothing were set: the function reads zeroes, and what it writes goes nowhere it is seen. */
            const bool storage = e->res == AXM_RES_STORAGE_TEXEL_BUFFER;
            __unsafe_unretained AXMTexelBuffer *tb = slots->texels[e->slot];

            if (tb && (tb->_f->kind != e->comp || (storage && !tb->_storage))) {
                axm_error_once("draw or dispatch: the texture buffer in texture slot %u of %s (%s) is not of the kind of texels the "
                               "function reads, or is written by the function and was not made for that", e->slot, fn->_name.UTF8String,
                               tb->_f->name);
                tb = nil;
            }
            if (!tb) {
                axm_error_once("draw or dispatch: texture %u of %s, a texture buffer, is not set%s", e->slot, fn->_name.UTF8String,
                               slots->texture[e->slot] ? " (the slot holds a texture of another kind)" : "");
                tb = [dev axmNoTexelsOfComp:e->comp];
                [cb hold:tb];
            }
            if (!tb)
                goto done;
            w->descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
            what[i].texels = tb->_view;
            w->pTexelBufferView = &what[i].texels;
            break;
        }
        case AXM_RES_SAMPLER: {
            __unsafe_unretained AXMSamplerState *s = slots->sampler[e->slot];

            if (!s) {
                axm_error_once("draw or dispatch: sampler %u of %s is not set", e->slot, fn->_name.UTF8String);
                s = [dev axmNoSampler];
                [cb hold:s];
            }
            if (!s)
                goto done;
            w->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            what[i].image.sampler = s->_sampler;
            w->pImageInfo = &what[i].image;
            break;
        }
        case AXM_RES_EMBEDDED_TEXTURE:
        case AXM_RES_EMBEDDED_STORAGE_TEXTURE: {
            /* A texture, or an array of them, that is a member of an argument buffer and that the translator left as
             * a binding of this set: its number is read from the buffer's bytes, here and now. (What the shader
             * reads of an argument buffer by itself, it reads when the card runs it.) */
            const bool storage = e->res == AXM_RES_EMBEDDED_STORAGE_TEXTURE;
            AXMBuffer *owner = slots->buffer[e->slot];
            VkDescriptorImageInfo *infos;

            if (e->count > cap - nmore)
                goto done;
            infos = &more[nmore];
            nmore += e->count;
            for (uint32_t k = 0; k < e->count; k++) {
                const uint64_t number = owner ? axm_id_read(owner->_b.map, owner->_b.size, slots->offset[e->slot] + e->field_offset + 8ull * k) : 0;
                AXMTexture *tex = [dev axmTextureOfNumber:number];

                if (tex && storage && !((tex->_parent ?: tex)->_i.d.usage & VK_IMAGE_USAGE_STORAGE_BIT)) {
                    axm_error_once("draw or dispatch: a texture in the argument buffer of %s (buffer %u) is written by the function and "
                                   "was not made for that", fn->_name.UTF8String, e->slot);
                    tex = nil;
                }
                if (!tex)
                    tex = [dev axmNoTextureOfDim:e->dim arrayed:e->arrayed multisampled:e->multisampled storage:storage];
                else
                    [cb axmIn:tex];
                if (!tex)
                    goto done;
                [cb hold:tex];
                memset(&infos[k], 0, sizeof(infos[k]));
                infos[k].imageView = [tex axmViewForDim:e->dim arrayed:e->arrayed];
                infos[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                if (storage)
                    [cb axmWrites:tex];
            }
            w->descriptorType = storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            w->descriptorCount = e->count;
            w->pImageInfo = infos;
            break;
        }
        case AXM_RES_EMBEDDED_SAMPLER: {
            /* (the same for a sampler: the Vulkan sampler of the state the number names) */
            AXMBuffer *owner = slots->buffer[e->slot];
            const uint64_t number = owner ? axm_id_read(owner->_b.map, owner->_b.size, slots->offset[e->slot] + e->field_offset) : 0;
            VkSampler sampler = [dev axmVkSamplerOfNumber:number];

            if (!sampler) {
                AXMSamplerState *none = [dev axmNoSampler];

                [cb hold:none];
                if (!none)
                    goto done;
                sampler = none->_sampler;
            }
            w->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            what[i].image.sampler = sampler;
            w->pImageInfo = &what[i].image;
            break;
        }
        case AXM_RES_ADDRESS_TABLE: {
            /* Where the card sees each buffer slot's buffer, 64 bits a slot, twice over (the translator reads slot
             * n at entry n, and at 32 + n for one kind of argument): in a buffer of the command buffer's own. */
            uint64_t table[64];
            NSUInteger at = 0;

            memset(table, 0, sizeof(table));
            for (uint32_t n = 0; n < AXM_SLOTS_BUFFER; n++) {
                AXMBuffer *b = slots->buffer[n];
                const uint64_t address = b ? [b gpuAddress] : 0;

                table[n] = table[32 + n] = address ? address + slots->offset[n] : 0;
            }
            AXMBuffer *tb = [cb axmScratch:table length:sizeof(table) offset:&at];
            if (!tb)
                goto done;
            w->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            what[i].buffer.buffer = tb->_b.buf;
            what[i].buffer.offset = at;
            what[i].buffer.range = sizeof(table);
            w->pBufferInfo = &what[i].buffer;
            break;
        }
        case AXM_RES_DISPATCH:
            /* (a module that reads it is only bound for a dispatch that has made it) */
            if (!slots->dispatch)
                goto done;
            w->descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            what[i].buffer.buffer = slots->dispatch->_b.buf;
            what[i].buffer.offset = slots->dispatch_offset;
            what[i].buffer.range = m->_refl->push_offset + 48;
            w->pBufferInfo = &what[i].buffer;
            break;
        default:    /* AXM_RES_STATIC_SAMPLER */
            w->descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            what[i].image.sampler = m->_statics[e->slot];
            w->pImageInfo = &what[i].image;
            break;
        }
    }
    axm_update_sets(t->n, writes);
    ok = true;
done:
    if (more != few)
        free(more);
    return ok ? set : VK_NULL_HANDLE;
}

/* What the setters of the three encoders share: a slot is set, the object kept alive, the set marked stale. */
static void slots_buffer(AXMCommandBuffer *cb, struct axm_slots *s, id<MTLBuffer> buffer, NSUInteger offset, NSUInteger index)
{
    if (index >= AXM_SLOTS_BUFFER)
        return;
    /* the buffer the slot has already (a program names the same one draw after draw, with another offset or the
     * same): at most its offset moved */
    if (buffer && s->buffer[index] == (AXMBuffer *)buffer) {
        if (s->offset[index] != offset) {
            s->offset[index] = offset;
            s->offDirty |= 1u << index;
        }
        return;
    }
    if (buffer && ![(id)buffer isKindOfClass:[AXMBuffer class]])
        return;
    axm_cb_hold(cb, buffer);
    s->buffer[index] = (AXMBuffer *)buffer;
    s->offset[index] = offset;
    s->bufDirty |= 1u << index;
}

/* (an acceleration structure at a buffer index: what a function that sends rays names its structure by) */
static void slots_accel(AXMCommandBuffer *cb, struct axm_slots *s, id<MTLAccelerationStructure> structure, NSUInteger index)
{
    if (index >= AXM_SLOTS_BUFFER || (structure && ![(id)structure isKindOfClass:[AXMAccelerationStructure class]]))
        return;
    [cb hold:structure];
    s->accel[index] = (AXMAccelerationStructure *)structure;
    s->dirty = true;
}

static void slots_offset(struct axm_slots *s, NSUInteger offset, NSUInteger index)
{
    if (index < AXM_SLOTS_BUFFER && s->offset[index] != offset) {
        s->offset[index] = offset;
        s->offDirty |= 1u << index;
    }
}

static void slots_texture(AXMCommandBuffer *cb, struct axm_slots *s, id<MTLTexture> texture, NSUInteger index)
{
    if (index >= AXM_SLOTS_TEXTURE)
        return;
    /* (a texture buffer: no image to bring in step, and a kind of its own in the slot) */
    if ([(id)texture isKindOfClass:[AXMTexelBuffer class]]) {
        [cb hold:texture];
        s->texels[index] = (AXMTexelBuffer *)texture;
        s->texture[index] = nil;
        s->dirty = true;
        return;
    }
    if (texture && ![(id)texture isKindOfClass:[AXMTexture class]])
        return;
    axm_cb_hold(cb, texture);
    if (texture) {
        __unsafe_unretained AXMTexture *t = (AXMTexture *)texture;

        if (__builtin_expect(t->_parent != nil || t->_linear != nil || t->_surface != NULL, 0))
            [cb axmIn:t];
    }
    /* (the texture the slot has already: brought in step as any that is named, and nothing of the set changed) */
    if (s->texture[index] == (AXMTexture *)texture && !s->texels[index])
        return;
    s->texture[index] = (AXMTexture *)texture;
    s->texels[index] = nil;
    s->dirty = true;
}

static void slots_sampler(AXMCommandBuffer *cb, struct axm_slots *s, id<MTLSamplerState> sampler, NSUInteger index)
{
    if (index >= AXM_SLOTS_SAMPLER || (sampler && ![(id)sampler isKindOfClass:[AXMSamplerState class]]))
        return;
    if (sampler && s->sampler[index] == (AXMSamplerState *)sampler)
        return;
    axm_cb_hold(cb, sampler);
    s->sampler[index] = (AXMSamplerState *)sampler;
    if (sampler && ((AXMSamplerState *)sampler)->_pixel)
        s->pixel |= 1u << index;
    else
        s->pixel &= ~(1u << index);
    s->dirty = true;
}

static void slots_bytes(AXMCommandBuffer *cb, struct axm_slots *s, const void *bytes, NSUInteger length, NSUInteger index)
{
    NSUInteger offset = 0;
    AXMBuffer *b = [cb axmScratch:bytes length:length offset:&offset];

    if (b)
        slots_buffer(cb, s, b, offset, index);
}

/*
 * What a program says a pass uses of the things its argument buffers name (useResource:, useHeap:): the encoder is
 * not handed those things, only the buffer that names them. They are kept until the card is done, and a texture
 * whose texels are a buffer's or an IOSurface's is brought in step as one that is set in a slot is.
 */
static void uses(AXMCommandBuffer *cb, id resource, MTLResourceUsage usage)
{
    [cb hold:resource];
    if ([resource isKindOfClass:[AXMTexture class]]) {
        [cb axmIn:(AXMTexture *)resource];
        if (usage & MTLResourceUsageWrite)
            [cb axmWrites:resource];
    }
}

/* --- encoders -------------------------------------------------------------------------------------------------- */

#define AXM_MAX_VISIBILITY 1024         /* how often a pass may switch to another visibility result */

@interface AXMRenderEncoder : AXMObject <MTLRenderCommandEncoder> {
@public
    AXMCommandBuffer *_cb;
    AXMRenderPipelineState *_state;
    AXMRenderProgram *_program;         /* the state's modules for the sampler states that are set */
    uint8_t _programKey[2 * AXM_SLOTS_SAMPLER];
    VkPipeline _bound;                  /* the Vulkan pipeline that is bound */
    VkPipelineLayout _boundLayout;      /* the layout whose sets are currently bound */
    const struct axm_vertex_table *_boundVertex;
    struct axm_slots _vs, _fs;
    struct axm_rendering _pass;         /* the pass as it was begun */
    MTLStoreAction _late[AXM_MAX_COLOR + 2];    /* per attachment (colours, depth, stencil): the store action if the
                                                 * pass left it to be given before the end, else MTLStoreActionUnknown */
    uint32_t _lateMask;                 /* the attachments that left it so, a bit each */
    VkImageView _lateResolve[AXM_MAX_COLOR + 2];    /* where each of those is resolved to, if that is asked for */
    /* Metal's stencil resolve filter "the sample the depth resolve chose" (endEncoding): where the chosen samples'
     * stencil goes, the pass's multisampled depth and stencil as a shader reads them, and which sample depth takes */
    VkImageView _pickTarget, _pickDepth, _pickStencil;
    VkFormat _pickFormat;
    uint32_t _pickSamples;
    bool _pickLargest;
    AXMBuffer *_visBuffer;              /* the pass's visibility result buffer, its queries, and where each one's result goes */
    VkQueryPool _visPool;
    int _visQuery;                      /* the query that is counting, or -1 */
    uint32_t _visCount;
    uint32_t _visOffset[AXM_MAX_VISIBILITY];
    bool _rebind;                       /* the pipeline state changed: its sets and vertex buffers are to be bound anew */
    struct axm_stage_set _vsSet, _fsSet;        /* the sets last written for the two stages */
    uint32_t _vbDirty;                  /* buffer slots set since vertex buffers were last bound, a bit each */
    MTLTriangleFillMode _fill;
    bool _clamp;                        /* depth clip mode: clamp */
    MTLCullMode _cull;
    MTLWinding _winding;
    uint32_t _width, _height;
    bool _ended;
    /* tessellation: the factor buffer as the encoder was told, and the scale */
    AXMBuffer *_tessFactors;
    NSUInteger _tessFactorOffset, _tessFactorStride;
    float _tessScale;
    bool _tessScaled;                   /* the program gave a scale (else it is 1) */
    bool _patches;                      /* the draw being made ready draws patches */
    /* mesh pipelines (axm_mesh.h): what the object and the mesh stage's slots hold, and the sets last written for them */
    struct axm_slots _os, _ms;
    struct axm_stage_set _osSet, _msSet;
}
@end

@interface AXMComputeEncoder : AXMObject <MTLComputeCommandEncoder> {
@public
    AXMCommandBuffer *_cb;
    AXMComputePipelineState *_state;
    AXMKernelProgram *_program;         /* the state's module for what is set */
    struct axm_module_key _key;
    VkPipeline _bound;
    struct axm_slots _slots;
    struct axm_stage_set _set;          /* the set last written for the kernel */
    uint32_t _memory[AXM_SLOTS_BUFFER]; /* the lengths of threadgroup memory, by buffer index */
    bool _rebind;
    bool _ended;
}
@end

@interface AXMBlitEncoder : AXMObject <MTLBlitCommandEncoder> {
@public
    AXMCommandBuffer *_cb;
    bool _ended;
}
@end

/* --- queues ---------------------------------------------------------------------------------------------------- */

@implementation AXMEvent {
    NSString *_label;
}
- (instancetype)init
{
    if ((self = [super init]))
        _cond = [NSCondition new];
    return self;
}
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
@end

@implementation AXMCommandQueue {
    NSString *_label;
    dispatch_queue_t _completionTarget, _submissionTarget;      /* the program's own queues, if it gave some */
}
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (void)insertDebugCaptureBoundary { }
/* (not public; Core Image sets them on a queue of its own. There is one priority here.) */
- (void)setGPUPriority:(NSUInteger)priority { }
- (void)setBackgroundGPUPriority:(NSUInteger)priority { }
/* (and SwiftUI's renderer asks what they are, of every queue it makes: Weather, Calendar, Books, TV. 0 is the
 * priority of a queue nothing was said of.) */
- (NSUInteger)getGPUPriority { return 0; }
- (NSUInteger)getBackgroundGPUPriority { return 0; }
/* Not public either, and of Metal's own base class of every queue: what Apple's frameworks ask of one. */
- (BOOL)isProfilingEnabled { return NO; }
- (void)setProfilingEnabled:(BOOL)on { }
- (BOOL)isStatEnabled { return NO; }
- (BOOL)skipRender { return NO; }
- (void)setSkipRender:(BOOL)skip { }
- (BOOL)executionEnabled { return YES; }
- (void)setExecutionEnabled:(BOOL)on { }
/*
 * Not public, and what a compositor sets on a queue it makes (read from SkyLight's CompositorMetal::new_compositor,
 * CoreDisplay's MetalDevice::GetMTLCommandQueue and Core Animation's new_metal_context): two dispatch queues of
 * its own. On Apple's device (an M4, macOS 27, tried: tools/metal/amt_server.m) both the scheduled and the
 * completed handlers of a command buffer are called on the completion queue, on Metal's own
 * "com.Metal.CompletionQueueDispatch" when none was given, and never on the thread that committed; the submission
 * queue is where Apple's queue hands command buffers to the kernel, and no handler runs there. So here: the
 * completion queue becomes the queue the driver's own handler queue runs on, and the submission queue is kept
 * and given back when asked for, and nothing runs on it: this driver hands a command buffer to the card from
 * the thread that commits it.
 */
- (void)setCompletionQueue:(dispatch_queue_t)queue
{
    @synchronized(self) {
        _completionTarget = queue;
        _handlers = axm_handler_queue(_handlers, queue, "ArcXeMTL: command buffer handlers", &g_in_handler);
    }
}
- (void)setSubmissionQueue:(dispatch_queue_t)queue { @synchronized(self) { _submissionTarget = queue; } }
- (dispatch_queue_t)completionQueue { @synchronized(self) { return _completionTarget; } }
- (dispatch_queue_t)submissionQueue { @synchronized(self) { return _submissionTarget; } }
- (dispatch_queue_t)commitQueue { @synchronized(self) { return _submissionTarget; } }
- (dispatch_queue_t)axmHandlers { @synchronized(self) { return _handlers; } }

/* every command buffer that was committed has ended and its handlers have been called (not from a handler) */
- (void)finish
{
    if (dispatch_get_specific(&g_in_handler))
        return;
    dispatch_sync(_waiter, ^{ });
    dispatch_sync([self axmHandlers], ^{ });
}

- (instancetype)initWithDevice:(AXMDevice *)dev
{
    if ((self = [super init])) {
        _dev = dev;
        _waiter = dispatch_queue_create("ArcXeMTL: waits for the card", DISPATCH_QUEUE_SERIAL);
        _handlers = axm_handler_queue(nil, nil, "ArcXeMTL: command buffer handlers", &g_in_handler);
        _order = [NSMutableArray new];
    }
    return self;
}

- (AXMCommandBuffer *)axmCommandBuffer:(bool)retains
{
    AXMCommandBuffer *cb = [AXMCommandBuffer new];

    cb->_queue = self;
    cb->_held = [NSMutableSet new];
    cb->_scheduled = [NSMutableArray new];
    cb->_completed = [NSMutableArray new];
    cb->_cond = [NSCondition new];
    cb->_status = MTLCommandBufferStatusNotEnqueued;
    cb->_retains = retains;
    return cb;
}
- (id<MTLCommandBuffer>)commandBuffer { return [self axmCommandBuffer:true]; }
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self axmCommandBuffer:false]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)descriptor
{
    return [self axmCommandBuffer:descriptor.retainedReferences];
}

/*
 * Metal runs the command buffers of a queue in the order they were enqueued; one that was not enqueued by the
 * program is enqueued when it is committed. A committed one waits here until every one before it is committed.
 */
- (void)axmEnqueue:(AXMCommandBuffer *)cb
{
    @synchronized(_order) {
        if (!cb->_enqueued) {
            cb->_enqueued = true;
            [_order addObject:cb];
        }
    }
}

- (void)axmCommitted
{
    @synchronized(_order) {
        while (_order.count && _order[0]->_committed) {
            AXMCommandBuffer *cb = _order[0];

            [_order removeObjectAtIndex:0];
            [cb axmSubmit];
        }
    }
}
@end

/* --- command buffers ------------------------------------------------------------------------------------------- */

/* Set by the first command buffer that found the device lost: it is the one that is told so as a timeout. */
static atomic_bool g_lost_told;

/* The sampler state a set...SamplerState:lodMinClamp:lodMaxClamp: call binds (AXMSamplerState axmClampedMin:max:). */
static id<MTLSamplerState> axm_clamped(id<MTLSamplerState> sampler, float lodMin, float lodMax)
{
    return [(id)sampler isKindOfClass:[AXMSamplerState class]] ? [(AXMSamplerState *)sampler axmClampedMin:lodMin max:lodMax] : sampler;
}

/* The range an executeCommandsInBuffer:indirectBuffer: call names: two words in a buffer, read where the
 * processor sees them (a buffer the card alone can reach names nothing here). */
static const MTLIndirectCommandBufferExecutionRange *axm_icb_range(id<MTLBuffer> buffer, NSUInteger offset)
{
    const uint8_t *bytes = [(id)buffer isKindOfClass:[AXMBuffer class]] ? buffer.contents : NULL;

    if (!bytes || offset > buffer.length || buffer.length - offset < sizeof(MTLIndirectCommandBufferExecutionRange) || (offset & 3)) {
        axm_error_once("executeCommandsInBuffer:indirectBuffer: the range is not in a buffer the processor can read: nothing is executed");
        return NULL;
    }
    return (const MTLIndirectCommandBufferExecutionRange *)(const void *)(bytes + offset);
}

/* Is this process the one that composites the desktop? (WindowServer: what it draws goes to the display pipe.) */
static bool axm_is_compositor(void)
{
    static _Atomic int answer = -1;

    if (atomic_load(&answer) < 0) {
        const char *name = getprogname();

        atomic_store(&answer, name && !strcmp(name, "WindowServer"));
    }
    return atomic_load(&answer) != 0;
}

@implementation AXMCommandBuffer {
    NSString *_label;
    NSMutableDictionary *_userDictionary;
}

- (void)dealloc
{
    /* (one that was handed to the card is kept alive by the block that waits for it, so this one never reached it) */
    if (_c.pool)
        axm_cmd_free(&_c);
    for (uint32_t i = 0; i < _nsegs; i++)
        if (_segs[i].pool)
            axm_cmd_free(&_segs[i]);
    free(_segs);
    free(_parts);
}

- (id<MTLDevice>)device { return _queue->_dev; }
- (id<MTLCommandQueue>)commandQueue { return _queue; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (BOOL)retainedReferences { return _retains; }
- (MTLCommandBufferErrorOption)errorOptions { return MTLCommandBufferErrorOptionNone; }
/* Not public, of Metal's own base class of every command buffer: a dictionary for whoever uses the command buffer
 * to keep things in for as long as it lives (Metal Performance Shaders keeps its temporary images there). */
- (NSMutableDictionary *)userDictionary
{
    @synchronized(self) {
        if (!_userDictionary)
            _userDictionary = [NSMutableDictionary new];
        return _userDictionary;
    }
}
- (BOOL)isCommitted { return _committed; }
- (BOOL)isProfilingEnabled { return NO; }
- (void)setProfilingEnabled:(BOOL)on { }
- (BOOL)isStatEnabled { return NO; }
- (BOOL)skipRender { return NO; }
- (BOOL)commitAndWaitUntilSubmitted
{
    [self commit];
    [self waitUntilScheduled];
    return YES;
}
- (CFTimeInterval)kernelStartTime { return _gpuStart; }
- (CFTimeInterval)kernelEndTime { return _gpuEnd; }
- (CFTimeInterval)GPUStartTime { return _gpuStart; }
- (CFTimeInterval)GPUEndTime { return _gpuEnd; }
- (id<MTLLogContainer>)logs { return nil; }
- (void)pushDebugGroup:(NSString *)string { }
- (void)popDebugGroup { }

- (void)enqueue
{
    [_cond lock];
    const bool was = _status == MTLCommandBufferStatusNotEnqueued;
    if (was)
        _status = MTLCommandBufferStatusEnqueued;
    [_cond unlock];
    if (was)
        [_queue axmEnqueue:self];
}

- (MTLCommandBufferStatus)status
{
    [_cond lock];
    const MTLCommandBufferStatus s = _status;
    [_cond unlock];
    return s;
}

- (NSError *)error
{
    [_cond lock];
    NSError *e = _error;
    [_cond unlock];
    return e;
}

- (bool)record
{
    if (_committed)
        return false;
    if (!_begun) {
        if (axm_cmd_begin(&_c)) {
            axm_error_once("no command buffer: the Vulkan driver gave none%s", axm_vk_lost() ? " (the device is lost)" : "");
            return false;
        }
        _begun = true;
    }
    return true;
}

/* (kept whether or not the program asked for it: a set holds no more than one reference to a thing. A frame names
 * the same few buffers and textures draw after draw: the last ones held are remembered, so that naming one again
 * costs a comparison and not a look into the set.) */
- (void)hold:(id)object
{
    const void *p = (__bridge const void *)object;
    const unsigned slot = (unsigned)(((uintptr_t)p >> 4) & (AXM_HELD_RECENT - 1));

    if (!object || _recent[slot] == p)
        return;
    _recent[slot] = p;
    [_held addObject:object];
}

/* A texture on a buffer's memory that this command buffer's commands write: the buffer's bytes are brought up to
 * date when the command buffer has ended, and until then the image is ahead of them. */
- (void)axmWrites:(AXMTexture *)texture
{
    AXMTexture *root = texture->_parent ?: texture;

    if (!root->_linear && !root->_surface)
        return;
    @synchronized(self) {
        if (!_linearWritten) {
            _linearWritten = [NSMutableArray new];
            _outRun = [NSMutableSet new];
        }
        if (![_linearWritten containsObject:root]) {
            [_linearWritten addObject:root];
            atomic_fetch_add(&root->_linearWriters, 1);
        }
        [_outRun addObject:root];
    }
}

/*
 * The run of commands that is being recorded ends here (the command buffer is committed, or an event stands
 * here): the textures on IOSurfaces that the run wrote, and whose surfaces' pages the card has, are copied into
 * their surfaces by the run's last commands. So a surface holds the frame when the run is done: when the command
 * buffer completes (a drawable's surface is what WindowServer is handed), and before a signal that stands behind
 * the run is given (whoever waits for that signal reads the surface next).
 */
- (void)axmRunOut
{
    @synchronized(self) {
        for (AXMTexture *t in _outRun) {
            if (!t->_surfaceShared || !_begun)
                continue;
            /* (a frame the display pipe will show from the image itself is not copied anywhere: axm_pipe.h) */
            if ([self axmPipeFlips:t])
                continue;
            const VkBufferImageCopy copy = [t axmSurfaceCopy];

            axm_cmd_barrier(&_c);
            axm_cmd_copy_image_to_buffer(&_c, t->_img, t->_surfaceBuf.buf, &copy);
            [self hold:t];
        }
        [_outRun removeAllObjects];
    }
}

/*
 * What the kext's display pipe will do with the surface of a texture this command buffer writes (axm_pipe.h):
 * asked once for a command buffer and a surface, with the mark that says "the card is to write it". True: the
 * frame will be shown from the texture's image, and the copy into the surface's memory is left out. Where the pipe
 * says the surface is one it shows and the image is one a display plane can read, the image is named to it, for
 * the frames to come. Called under @synchronized(self).
 */
- (bool)axmPipeFlips:(AXMTexture *)t
{
    const uint32_t sid = t->_surface ? IOSurfaceGetID(t->_surface) : 0;

    if (!sid || !axm_pipe_on())
        return false;
    NSNumber *key = @(sid), *known = _pipeAnswers[key];
    if (known)
        return known.boolValue;
    if (!_pipeMarked)
        _pipeMarked = [NSMutableArray new];
    if (!_pipeAnswers)
        _pipeAnswers = [NSMutableDictionary new];
    [_pipeMarked addObject:key];
    const int answer = axm_pipe_mark_ask(sid);
    bool flips = false;
    if (answer == AXM_PIPE_WANTED && (!t->_scanCapable || !t->_surfaceShared)) {
        static _Atomic int said;
        if (atomic_fetch_add(&said, 1) < 2)
            axm_error("note: surface %#x is one the display pipe shows, and its texture's image is not one a display plane "
                      "can read (%u x %u, format %lu, image for a display %d, address %#llx, rows %u, the card has its pages %d)",
                      sid, t->_width, t->_height, (unsigned long)t->_format, t->_i.d.scanout,
                      (unsigned long long)t->_i.scan_address, t->_i.scan_row, t->_surfaceShared);
    }
    @synchronized(t) {
        if (answer == AXM_PIPE_WANTED && t->_scanCapable && !t->_scanNamed && t->_surfaceShared &&
            CACurrentMediaTime() - t->_scanRefusedAt > 2.0) {
            const int err = axm_pipe_scanout(sid, t->_i.scan_address, t->_width, t->_height, t->_i.scan_row);

            if (!err)
                t->_scanNamed = true;
            else
                t->_scanRefusedAt = CACurrentMediaTime();
            /* (in the log: the first one that is taken, and the first few that are not. A compositor's log is all
             * there is to see of it.) */
            static _Atomic int taken, refused;
            if (!err && !atomic_exchange(&taken, 1))
                axm_error("note: the display pipe shows frames where they are drawn from here on (surface %#x, %u x %u, rows "
                          "of %u bytes, was the first it took)", sid, t->_width, t->_height, t->_i.scan_row);
            else if (err && atomic_fetch_add(&refused, 1) < 4)
                axm_error("the display pipe did not take surface %#x's image (%u x %u, rows of %u bytes, at the card's "
                          "address %#llx): error %d; its frames are copied", sid, t->_width, t->_height, t->_i.scan_row,
                          (unsigned long long)t->_i.scan_address, err);
        }
        flips = answer == AXM_PIPE_FLIP && t->_scanNamed && t->_surfaceShared;
    }
    _pipeAnswers[key] = @(flips);
    if (flips) {
        if (!_flipped)
            _flipped = [NSMutableSet new];
        [_flipped addObject:t];
    }
    return flips;
}

/*
 * A texture that a command of this command buffer reads. One whose texels are a buffer's or an IOSurface's memory
 * is brought in step with that memory first, unless a command buffer that writes it is still under way (the image
 * is then ahead).
 *
 * A texture on a surface whose pages the card has: the copy of the pages into the image is not run here and
 * waited for, it goes into the prelude of the run of commands that reads the texture (axm_vk.h), once for each
 * such run. So the card takes the surface's contents when the command buffer reaches it, which for commands
 * behind a wait for an event is after the event (a compositor waits for the event of a window's owner and then
 * reads the window's surface: axm_events.h), and the thread that records waits for nothing. And a surface whose
 * seed has not moved since the image took it is not copied at all (axm_surface.h).
 */
- (void)axmIn:(AXMTexture *)texture
{
    AXMTexture *root = texture->_parent ?: texture;
    uint32_t seed = 0;

    if (!root->_linear && !root->_surface)
        return;
    if (root->_linear || !root->_surfaceShared || ![self record]) {
        [root axmLinearIn];
        return;
    }
    if (atomic_load(&root->_linearWriters) > 0)
        return;
    @synchronized(self) {
        if ([_insRun containsObject:root])
            return;
        /* (behind a wait for an event the surface is whatever it will be when the event has come, which its seed
         * of now says nothing of: it is copied) */
        if (![root axmSurfaceStale:&seed] && !_waits) {
            axm_stat(AXM_STAT_SURFACE_IN_SKIPPED, 1);
            return;
        }
        const VkBufferImageCopy copy = [root axmSurfaceCopy];
        if (!axm_cmd_pre_copy_buffer_to_image(&_c, root->_surfaceBuf.buf, root->_img, &copy)) {
            [root axmLinearIn];
            return;
        }
        if (!_insRun) {
            _insRun = [NSMutableSet new];
            _ins = [NSMutableArray new];
        }
        [_insRun addObject:root];
        [_ins addObject:@[ root, @(seed) ]];
        [self hold:root];
        axm_stat(AXM_STAT_SURFACE_IN, 1);
    }
}

/*
 * The buffers that setVertexBytes: and the like put their bytes in: 256 KiB each, taken from a few that are kept
 * from one command buffer to the next (a new one is two calls into the kernel and a quarter megabyte of zeroes; a
 * frame of many small layers used one for every hundred draws or so).
 */
enum { AXM_SCRATCH_BYTES = 262144, AXM_SCRATCH_KEPT = 16 };
static NSMutableArray<AXMBuffer *> *g_scratch;

static AXMBuffer *scratch_get(AXMDevice *dev, NSUInteger bytes)
{
    static dispatch_once_t once;

    dispatch_once(&once, ^{ g_scratch = [NSMutableArray new]; });
    if (bytes <= AXM_SCRATCH_BYTES) {
        @synchronized(g_scratch) {
            for (NSUInteger i = 0; i < g_scratch.count; i++) {
                AXMBuffer *b = g_scratch[i];

                if (b->_dev == dev) {
                    [g_scratch removeObjectAtIndex:i];
                    return b;
                }
            }
        }
    }
    return (AXMBuffer *)[dev newBufferWithLength:MAX((NSUInteger)AXM_SCRATCH_BYTES, bytes) options:MTLResourceStorageModeShared];
}

static void scratch_put(NSArray<AXMBuffer *> *buffers)
{
    @synchronized(g_scratch) {
        for (AXMBuffer *b in buffers)
            if (b->_b.size == AXM_SCRATCH_BYTES && g_scratch.count < AXM_SCRATCH_KEPT)
                [g_scratch addObject:b];
    }
}

/* Bytes a program hands over with a draw or dispatch (setVertexBytes: and the like), in a buffer of this command
 * buffer's own. */
- (AXMBuffer *)axmScratch:(const void *)bytes length:(NSUInteger)length offset:(NSUInteger *)offset
{
    const NSUInteger align = 256;

    if (!bytes || !length)
        return nil;
    if (!_scratch || _scratchUsed + length > _scratch->_b.size) {
        _scratch = scratch_get(_queue->_dev, length);
        _scratchUsed = 0;
        if (_scratch) {
            if (!_scratches)
                _scratches = [NSMutableArray new];
            [_scratches addObject:_scratch];
        }
    }
    if (!_scratch)
        return nil;
    *offset = _scratchUsed;
    memcpy((uint8_t *)_scratch->_b.map + _scratchUsed, bytes, length);
    _scratchUsed = (_scratchUsed + length + align - 1) & ~(align - 1);
    return _scratch;
}

- (void)addScheduledHandler:(MTLCommandBufferHandler)block { [_scheduled addObject:[block copy]]; }
- (void)addCompletedHandler:(MTLCommandBufferHandler)block { [_completed addObject:[block copy]]; }

/*
 * How a command buffer ends, in two steps on two serial queues of its command queue.
 *
 *   _waiter    waits for the card, one command buffer after the other in the order they were handed over, and says
 *              how each ended: its status and error are then what they will stay.
 *   _handlers  calls the handlers of each, in the same order, and then lets go of what the commands used.
 *
 * They are two so that a handler may wait for a later command buffer of the same queue: the handler holds the
 * second queue, and the first goes on telling how command buffers end. waitUntilCompleted returns when the
 * handlers have been called; called from a handler it returns when the card is done, because the handlers of that
 * later command buffer cannot run before the one that waits has returned.
 */
- (void)axmEnded:(MTLCommandBufferStatus)status error:(NSError *)error
{
    /* textures on a buffer's memory that it wrote: into the buffer's bytes, before anyone is told that it ended.
     * (A texture on an IOSurface whose pages the card has is there already: the copy was the command buffer's
     * last command, in commit.) */
    /* textures on surfaces that it read: their images hold what the surfaces held at these seeds (said before the
     * ones it wrote are told that they were written) */
    if (status == MTLCommandBufferStatusCompleted)
        for (NSArray *in in _ins)
            [(AXMTexture *)in[0] axmSurfaceTook:[in[1] unsignedIntValue]];
    _ins = nil;
    _insRun = nil;
    for (AXMTexture *t in _linearWritten) {
        if (status == MTLCommandBufferStatusCompleted && !t->_surfaceShared)
            [t axmLinearOut];
        else if (status == MTLCommandBufferStatusCompleted && t->_surface && [_flipped containsObject:t]) {
            /* (its frame is in the image and is shown from there: the surface's memory was not written, and is
             * behind since this command buffer's commit) */
            axm_stat(AXM_STAT_SURFACE_OUT_SKIPPED, 1);
        } else if (status == MTLCommandBufferStatusCompleted && t->_surface) {
            /* (the card has written the surface's pages: the surface's seed moves on for whoever else holds it) */
            axm_stat(AXM_STAT_SURFACE_OUT, 1);
            [t axmSurfaceWritten];
            /* ... and the memory holds the image again, unless a later command buffer has left its copy out */
            @synchronized(t) {
                if ([[_commitSeqs objectForKey:t] unsignedLongLongValue] > t->_behindSeq)
                    t->_pagesBehind = false;
            }
        }
        atomic_fetch_sub(&t->_linearWriters, 1);
    }
    _linearWritten = nil;
    _flipped = nil;
    _commitSeqs = nil;
    _pipeAnswers = nil;
    /* (the surfaces hold what was drawn, or the command buffer failed and nothing more will come: the display
     * pipe need not wait for them any longer) */
    for (NSNumber *sid in _pipeMarked)
        axm_pipe_mark(sid.unsignedIntValue, false);
    _pipeMarked = nil;
    [_cond lock];
    _status = status;
    _error = error;
    _gpuEnd = CACurrentMediaTime();
    if (!_gpuStart)
        _gpuStart = _gpuEnd;
    _cardDone = true;
    [_cond broadcast];
    [_cond unlock];
    dispatch_async([_queue axmHandlers], ^{
        NSArray *scheduled, *completed;

        [self->_cond lock];
        /* (its scheduled handlers were called on this same queue, by a block that was handed over before this one:
         * axmScheduled. One that failed before it reached the card was never scheduled: those who asked to hear of
         * it still do, here.) */
        scheduled = [self->_scheduled copy];
        [self->_scheduled removeAllObjects];
        completed = [self->_completed copy];
        [self->_completed removeAllObjects];
        [self->_cond unlock];
        for (MTLCommandBufferHandler h in scheduled)
            h(self);
        /* presentDrawable: and its forms: the frame is in the drawable's surface now, or the command buffer failed
         * and nothing is shown (axm_surface.h, axm_present_goes) */
        [self axmPresent];
        for (MTLCommandBufferHandler h in completed)
            h(self);
        [self->_held removeAllObjects];
        memset(self->_recent, 0, sizeof(self->_recent));
        /* (the card is done with the bytes: their buffers go to the next command buffer) */
        if (self->_scratches)
            scratch_put(self->_scratches);
        self->_scratches = nil;
        self->_scratch = nil;
        [self->_cond lock];
        self->_handlersDone = true;
        [self->_cond broadcast];
        [self->_cond unlock];
    });
}

/*
 * What a program is told of a device that is lost. The card's driver takes a context away when a job of it does
 * not end (the kext's timer) or faults, and Mesa then reports the device lost for good. In Metal's words: the
 * first command buffer to find it was the one the card was running, and its error is a timeout ("execution of
 * this command buffer took too long"); every one after it is refused, because this process has lost its access
 * to the device ("access to this device has been revoked").
 */
static NSError *axm_lost_error(bool first, const char *when)
{
    if (first)
        return axm_nserror(MTLCommandBufferErrorDomain, MTLCommandBufferErrorTimeout,
                           @"the command buffer did not finish (%s): the card's driver took its context away, as it does with a "
                            "job that does not end; the device is lost to this process", when);
    return axm_nserror(MTLCommandBufferErrorDomain, MTLCommandBufferErrorAccessRevoked,
                       @"the command buffer was not run (%s): the device was lost to this process by an earlier command buffer "
                        "that did not end", when);
}

- (void)commit
{
    const uint64_t t0 = axm_stat_t0();

    [self axmCommit];
    axm_stat(AXM_STAT_COMMAND_BUFFERS, 1);
    axm_stat_ns(AXM_STAT_NS_COMMIT, t0);
}

- (void)axmCommit
{
    axm_uploads_reap(false);            /* (what replaceRegion: left with the card and the card is done with) */
    [_cond lock];
    const bool again = _committed;
    [_cond unlock];
    if (again)
        return;
    if (_encoder) {
        axm_error("commit: an encoder of this command buffer was not ended; it is ended now");
        [_encoder endEncoding];
    }
    /* (a command buffer with nothing in it is still handed to the card: its handlers and its status are the same) */
    const bool recorded = [self record];
    /*
     * Textures on an IOSurface that its commands wrote, and whose surface's pages the card has: the command
     * buffer's last commands copy each image into its surface, so that the surface holds the frame when the
     * command buffer completes (a drawable's surface is what WindowServer is handed).
     */
    if (recorded)
        [self axmRunOut];
    /*
     * The surfaces its commands write, for the kext's display pipe (axm_pipe.h): marked from here until the
     * command buffer has ended and each surface holds what was drawn. A compositor presents a surface when the
     * command buffer is scheduled; the pipe must not copy it before it holds the frame.
     */
    if (axm_pipe_on()) {
        @synchronized(self) {
            for (AXMTexture *t in _linearWritten) {
                const uint32_t sid = t->_surface ? IOSurfaceGetID(t->_surface) : 0;

                if (!sid)
                    continue;
                /* (one the run's end asked the pipe about is marked already: axmPipeFlips) */
                if (_pipeAnswers[@(sid)])
                    continue;
                if (!_pipeMarked)
                    _pipeMarked = [NSMutableArray new];
                [_pipeMarked addObject:@(sid)];
                axm_pipe_mark(sid, true);
            }
        }
    }
    /*
     * Each texture on a surface that it writes takes a number, in the order of the commits; one whose copy into
     * the surface's memory was left out (the frame is shown from the image: axm_pipe.h) has that memory behind
     * its image from here on, until a command buffer with a later number has copied.
     */
    @synchronized(self) {
        for (AXMTexture *t in _linearWritten) {
            if (!t->_surface)
                continue;
            if (!_commitSeqs)
                _commitSeqs = [NSMapTable strongToStrongObjectsMapTable];
            @synchronized(t) {
                const uint64_t seq = ++t->_commitSeq;

                [_commitSeqs setObject:@(seq) forKey:t];
                if ([_flipped containsObject:t]) {
                    t->_behindSeq = seq;
                    t->_pagesBehind = true;
                }
            }
        }
    }
    /*
     * A command buffer that draws into a drawable (the texture of a CAMetalLayer's drawable). Whoever presents the
     * drawable hands its surface to WindowServer, and the frame is in the surface when the card is done, not
     * when the command buffer is scheduled. presentDrawable: is told then (axmPresent). But a program or a
     * framework may present by itself, from a scheduled handler or after waitUntilScheduled (SceneKit's view
     * does the first): so for such a command buffer the scheduled handlers are called, and waitUntilScheduled
     * returns, when the card is done with it. Its status is Scheduled when it is, as for any other.
     */
    /*
     * The same goes for a texture a program made on an IOSurface of its own and hands on itself: a browser's GPU
     * process draws a frame into such a surface, waits until the command buffer is scheduled (ANGLE's
     * eglWaitUntilWorkScheduledANGLE, Dawn's WaitForCommandsToBeScheduled) and then gives the surface to Core
     * Animation as a layer's contents. With Apple's drivers the kernel makes whoever reads the surface next wait
     * for the card; here the frame is in the surface's pages when the card is done, so "scheduled" is told then.
     * Not in WindowServer: what it writes goes to the display pipe, which waits by the marks above, and its
     * compositor is not to wait on its own frames.
     */
    @synchronized(self) {
        for (AXMTexture *t in _linearWritten) {
            if (t->_surface && !t->_drawable && !axm_is_compositor())
                _surfacesWritten = true;
            if (!t->_drawable)
                continue;
            if (!_drawablesWritten)
                _drawablesWritten = [NSMutableArray new];
            [_drawablesWritten addObject:t];
        }
    }
    [_cond lock];
    _committed = true;
    if (_status < MTLCommandBufferStatusCommitted)
        _status = MTLCommandBufferStatusCommitted;
    [_cond unlock];
    if (!recorded)
        _begun = false;
    /* (one that could not be recorded is in the queue's order all the same: the order must not wait for it) */
    [_queue axmEnqueue:self];
    [_queue axmCommitted];
}

/*
 * The command buffer is scheduled: its status says so, and its scheduled handlers are called. On the queue's
 * handler queue, where the completed ones will be called behind them, and never on the thread that committed: a
 * program may hold a lock of its own across commit and take it in the handler, and Apple's queue calls both kinds
 * from the completion queue. One that draws into a drawable keeps them for when the card is done (commit says why).
 */
- (void)axmScheduled
{
    [_cond lock];
    _status = MTLCommandBufferStatusScheduled;
    NSArray *handlers = _drawablesWritten.count || _surfacesWritten || !_scheduled.count ? nil : [_scheduled copy];
    if (handlers)
        [_scheduled removeAllObjects];
    [_cond broadcast];
    [_cond unlock];
    if (!handlers)
        return;
    dispatch_async([_queue axmHandlers], ^{
        for (MTLCommandBufferHandler h in handlers)
            h(self);
    });
}

/* How a run of commands that the card did not take, or did not finish, is told. */
static NSError *axm_card_error(VkResult r, bool submitting)
{
    if (r == VK_ERROR_DEVICE_LOST)
        return submitting ? axm_lost_error(false, "the card did not take it")
                          : axm_lost_error(!atomic_exchange(&g_lost_told, true), "waiting for the card");
    return submitting ? axm_nserror(MTLCommandBufferErrorDomain, MTLCommandBufferErrorInternal,
                                    @"the card did not take the command buffer: %s", axm_vk_result(r))
                      : axm_nserror(MTLCommandBufferErrorDomain, MTLCommandBufferErrorInternal,
                                    @"the command buffer did not finish: %s", axm_vk_result(r));
}

/* --- events: the parts of a command buffer (axm_events.h) --- */

struct axm_plan_ctx {
    __unsafe_unretained AXMCommandBuffer *cb;
    VkResult result;
    bool submitting;                    /* the run that failed was not taken (true) or did not finish (false) */
};

static int plan_run(void *ctx_, uint32_t index)
{
    struct axm_plan_ctx *ctx = ctx_;
    AXMCommandBuffer *cb = ctx->cb;
    struct axm_cmd *c = index < cb->_nsegs ? &cb->_segs[index] : &cb->_c;
    VkResult r = axm_vk_lost() ? VK_ERROR_DEVICE_LOST : axm_cmd_submit(c);

    ctx->submitting = true;
    if (r == VK_SUCCESS) {
        ctx->submitting = false;
        r = axm_cmd_wait(c, UINT64_MAX);
    }
    if (r == VK_SUCCESS) {
        axm_cmd_free(c);
        return 0;
    }
    if (!ctx->submitting)
        memset(c, 0, sizeof(*c));       /* (a device that is lost may still hold the buffer: it is left alone) */
    ctx->result = r;
    return 1;
}

static void plan_signal(void *ctx_, uint32_t index, uint64_t value)
{
    const struct axm_plan_ctx *ctx = ctx_;
    const id event = ctx->cb->_events[index];

    /* A texture on a surface whose pages the card has not, written by the commands before this signal: its frame
     * goes into the surface through the CPU, and it does so now, before whoever waits for the signal reads the
     * surface (the others are in their surfaces already: axmRunOut). */
    for (AXMTexture *t in ctx->cb->_linearWritten)
        if (t->_surface && !t->_surfaceShared)
            [t axmLinearOut];
    /* (a signal raises an event and never lowers it: on Apple's device an event at 5 that a command buffer then
     * signals with 3 stays at 5) */
    if ([event isKindOfClass:[AXMEvent class]]) {
        AXMEvent *e = event;

        [e->_cond lock];
        e->_value = axm_event_signalled(e->_value, value);
        [e->_cond broadcast];
        [e->_cond unlock];
    } else {
        /* a shared event: IOSurface's number, which other processes and listeners see change */
        const id<MTLSharedEvent> shared = event;
        const uint64_t have = shared.signaledValue;

        if (axm_event_signalled(have, value) != have)
            shared.signaledValue = value;
    }
}

static void plan_wait(void *ctx_, uint32_t index, uint64_t value, uint32_t timeout_ms)
{
    const struct axm_plan_ctx *ctx = ctx_;
    const id event = ctx->cb->_events[index];
    const CFTimeInterval until = timeout_ms ? CACurrentMediaTime() + timeout_ms / 1000.0 : 0;

    if ([event isKindOfClass:[AXMEvent class]]) {
        AXMEvent *e = event;

        [e->_cond lock];
        while (!axm_event_reached(e->_value, value)) {
            if (!timeout_ms)
                [e->_cond wait];
            else if (![e->_cond waitUntilDate:[NSDate dateWithTimeIntervalSinceNow:until - CACurrentMediaTime()]])
                break;
        }
        [e->_cond unlock];
        return;
    }
    /* a shared event: woken by whoever sets it, in this process or another; looked at again every second, so that
     * a device that was lost meanwhile ends the wait */
    const id<MTLSharedEvent> shared = event;
    while (!axm_event_reached(shared.signaledValue, value) && !axm_vk_lost()) {
        uint64_t ms = 1000;

        if (timeout_ms) {
            const CFTimeInterval left = until - CACurrentMediaTime();

            if (left <= 0)
                break;
            ms = MIN(ms, (uint64_t)(left * 1000.0) + 1);
        }
        if ([shared waitUntilSignaledValue:value timeoutMS:ms])
            break;
    }
}

/* An event of a command buffer: cuts the commands recorded so far off as a part of their own and adds the event. */
- (void)axmEvent:(id)event kind:(enum axm_part_kind)kind value:(uint64_t)value timeout:(uint32_t)timeout_ms what:(const char *)what
{
    /* (a shared event is Metal's own object, on IOSurface's: it is known by what it answers) */
    const bool shared = [event respondsToSelector:@selector(signaledValue)] && [event respondsToSelector:@selector(setSignaledValue:)] &&
                        [event respondsToSelector:@selector(waitUntilSignaledValue:timeoutMS:)];

    if (!event || (!shared && ![event isKindOfClass:[AXMEvent class]])) {
        axm_error_once("%s: not an event of this device or a shared event; nothing is encoded", what);
        return;
    }
    [_cond lock];
    const bool late = _committed;
    [_cond unlock];
    if (late || _encoder) {
        axm_error_once("%s: %s; nothing is encoded", what, late ? "the command buffer was committed already" :
                       "an encoder of this command buffer is still recording");
        return;
    }
    @synchronized(self) {
        if (!_parts) {
            _parts = calloc(AXM_PARTS_MAX, sizeof(*_parts));
            _segs = calloc(AXM_PARTS_MAX, sizeof(*_segs));
            _events = [NSMutableArray new];
        }
        if (!_parts || !_segs || _nparts + 2 > AXM_PARTS_MAX) {
            axm_error_once("%s: a command buffer takes %d events and runs of commands between them; nothing is encoded", what, AXM_PARTS_MAX);
            return;
        }
        if (_begun) {
            /* what was recorded so far is a run of its own from here on, and the next command begins a new one */
            [self axmRunOut];
            _segs[_nsegs] = _c;
            memset(&_c, 0, sizeof(_c));
            _begun = false;
            axm_parts_add(_parts, &_nparts, AXM_PART_COMMANDS, _nsegs++, 0, 0);
        }
        /* (a texture on a surface that the next run reads is copied again: the surface may be another by then) */
        [_insRun removeAllObjects];
        NSUInteger index = [_events indexOfObjectIdenticalTo:event];
        if (index == NSNotFound) {
            index = _events.count;
            [_events addObject:event];
        }
        axm_parts_add(_parts, &_nparts, kind, (uint32_t)index, value, timeout_ms);
        if (kind == AXM_PART_WAIT)
            _waits = true;
    }
}

- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    [self axmEvent:event kind:AXM_PART_SIGNAL value:value timeout:0 what:"encodeSignalEvent:value:"];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value
{
    [self axmEvent:event kind:AXM_PART_WAIT value:value timeout:0 what:"encodeWaitForEvent:value:"];
}
/* (not public, of Apple's command buffers: the wait with a time after which the command buffer goes on, and the
 * signal with a mask that names GPUs of a group, of which there is one here) */
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(uint32_t)milliseconds
{
    [self axmEvent:event kind:AXM_PART_WAIT value:value timeout:milliseconds what:"encodeWaitForEvent:value:timeout:"];
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value agentMask:(uint64_t)mask
{
    [self axmEvent:event kind:AXM_PART_SIGNAL value:value timeout:0 what:"encodeSignalEvent:value:agentMask:"];
}

/* By the queue, when every command buffer enqueued before this one has been handed over. How it ended is said on
 * the queue's _waiter in every case, so that command buffers end in the order they were handed over. */
- (void)axmSubmit
{
    NSError *failed = nil;

    if (!_begun) {
        failed = axm_vk_lost() ? axm_lost_error(false, "it could not be made")
                               : axm_nserror(MTLCommandBufferErrorDomain, MTLCommandBufferErrorInternal, @"the command buffer could not be made");
        /* (the events of one that could not be made are still given: axm_events.h) */
        if (_nparts) {
            struct axm_plan_ctx ctx = { .cb = self };

            for (uint32_t i = 0; i < _nparts; i++)
                if (_parts[i].kind == AXM_PART_SIGNAL)
                    plan_signal(&ctx, _parts[i].index, _parts[i].value);
        }
        dispatch_async(_queue->_waiter, ^{ [self axmEnded:MTLCommandBufferStatusError error:failed]; });
        return;
    }
    if (axm_queue_ordered(axm_parts_events(_parts, _nparts), atomic_load(&_queue->_orderedPending))) {
        /*
         * A command buffer with events, or one behind such a one: nothing of it reaches the card before its turn
         * has come on the queue's waiting thread, where its parts are gone through in order.
         */
        atomic_fetch_add(&_queue->_orderedPending, 1);
        dispatch_async(_queue->_waiter, ^{
            static const struct axm_plan_ops ops = { plan_run, plan_signal, plan_wait };
            struct axm_plan_ctx ctx = { .cb = self };
            int bad;

            self->_gpuStart = CACurrentMediaTime();
            bad = axm_plan_run(self->_parts, self->_nparts, &ops, &ctx);
            if (!bad) {
                /* the tail: the commands behind the last event. Only now is the command buffer "scheduled": while
                 * one of its waits holds it, Apple's says "committed" too. */
                [self axmScheduled];
                bad = plan_run(&ctx, self->_nsegs);
            }
            atomic_fetch_sub(&self->_queue->_orderedPending, 1);
            if (bad)
                [self axmEnded:MTLCommandBufferStatusError error:axm_card_error(ctx.result, ctx.submitting)];
            else
                [self axmEnded:MTLCommandBufferStatusCompleted error:nil];
        });
        return;
    }
    _gpuStart = CACurrentMediaTime();
    const VkResult r = axm_vk_lost() ? VK_ERROR_DEVICE_LOST : axm_cmd_submit(&_c);

    if (r != VK_SUCCESS) {
        failed = axm_card_error(r, true);
        dispatch_async(_queue->_waiter, ^{ [self axmEnded:MTLCommandBufferStatusError error:failed]; });
        return;
    }
    [self axmScheduled];
    /* The block holds the command buffer until the card is done with it, whatever the program does with it. */
    dispatch_async(_queue->_waiter, ^{
        const VkResult w = axm_cmd_wait(&self->_c, UINT64_MAX);

        if (w == VK_SUCCESS) {
            axm_cmd_free(&self->_c);
            [self axmEnded:MTLCommandBufferStatusCompleted error:nil];
        } else {
            /* (a device that is lost may still hold the buffer: it is left alone) */
            memset(&self->_c, 0, sizeof(self->_c));
            [self axmEnded:MTLCommandBufferStatusError error:axm_card_error(w, false)];
        }
    });
}

- (void)waitUntilScheduled
{
    [_cond lock];
    /* (one that draws into a drawable: until the card is done, so that a program that presents the drawable itself
     * after this wait presents the frame; commit says why) */
    while (_committed && (_status < MTLCommandBufferStatusScheduled || ((_drawablesWritten.count || _surfacesWritten) && !_cardDone)))
        [_cond wait];
    [_cond unlock];
}

- (void)waitUntilCompleted
{
    const bool in_handler = dispatch_get_specific(&g_in_handler) != NULL;

    [_cond lock];
    if (!_committed)
        axm_error("waitUntilCompleted on a command buffer that was not committed: not waiting");
    while (_committed && !(in_handler ? _cardDone : _handlersDone))
        [_cond wait];
    [_cond unlock];
}

/*
 * Presenting. A drawable is QuartzCore's object (a CAMetalLayer's): its texture is one of this driver's on an
 * IOSurface the layer made, and "present" hands that surface to WindowServer through the layer's image queue.
 * What a command buffer has to do is tell the drawable, at the right moment. Metal's own command buffer tells it
 * when it is scheduled and has Apple's GPU signal an event that the compositor waits for; here it is told when the
 * command buffer has completed, which is when the card has written the frame into the surface, and before the
 * program's completed handlers are called. docs/HOW-IT-WORKS.md, "How a layer gets its drawables".
 */
- (void)axmPresent:(id<MTLDrawable>)drawable kind:(int)kind time:(CFTimeInterval)time options:(NSDictionary *)options
{
    if (!drawable)
        return;
    [_cond lock];
    const bool late = _committed;
    if (!late) {
        if (!_presents)
            _presents = [NSMutableArray new];
        [_presents addObject:@[ drawable, @(kind), @(time), options ?: @{} ]];
    }
    [_cond unlock];
    if (late)
        axm_error_once("presentDrawable: on a command buffer that was committed already: the drawable is not presented");
}
- (void)presentDrawable:(id<MTLDrawable>)drawable { [self axmPresent:drawable kind:AXM_PRESENT_NOW time:0 options:nil]; }
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)time
{
    [self axmPresent:drawable kind:AXM_PRESENT_AT_TIME time:time options:nil];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration
{
    [self axmPresent:drawable kind:AXM_PRESENT_AFTER_DURATION time:duration options:nil];
}
/* (not public: the form with a dictionary, which Metal's own command buffer turns the three above into) */
- (void)presentDrawable:(id<MTLDrawable>)drawable options:(NSDictionary *)options
{
    [self axmPresent:drawable kind:-1 time:0 options:options ?: @{}];
}

/*
 * ARCXE_METAL_PRESENT_LOG=<file>: a line for every frame the card wrote into a drawable's surface, written when
 * its command buffer has completed: the time, the surface's ID and size, whether the card has the surface's
 * pages, a sum over the surface's bytes (FNV-1a over each row's pixels), the pixels in its middle and near its top
 * left corner, and whether the command buffer presented the drawable itself (presentDrawable:) or left that to
 * the program. For a view of a framework's own (SKView, SCNView), where a program never holds the drawables, this
 * is the record of what was handed to WindowServer.
 */
static void axm_frame_log(AXMTexture *root, bool presented)
{
    static const char *path;
    static dispatch_once_t once;
    static _Atomic unsigned long count;

    dispatch_once(&once, ^{
        path = getenv("ARCXE_METAL_PRESENT_LOG");
        if (path && !path[0])
            path = NULL;
    });
    if (!path)
        return;
    const IOSurfaceRef surface = root->_surface;
    FILE *f;

    if (!surface || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess)
        return;
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    const size_t row = IOSurfaceGetBytesPerRow(surface), w = root->_width, h = root->_height, bpp = root->_f->bytes;
    uint64_t sum = 0xcbf29ce484222325ull;
    uint32_t middle = 0, corner = 0;

    for (size_t y = 0; y < h; y++)
        for (size_t i = 0; i < w * bpp; i++)
            sum = (sum ^ base[y * row + i]) * 0x100000001b3ull;
    if (bpp == 4) {
        memcpy(&middle, base + (h / 2) * row + (w / 2) * 4, 4);
        memcpy(&corner, base + MIN(h - 1, (size_t)2) * row + MIN(w - 1, (size_t)2) * 4, 4);
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    if ((f = fopen(path, "a"))) {
        fprintf(f, "frame %lu time %.6f surface %#x %zu x %zu shared %d sum %016llx middle %08x corner %08x presented %d\n",
                atomic_fetch_add(&count, 1) + 1, CACurrentMediaTime(), IOSurfaceGetID(surface), w, h, root->_surfaceShared,
                (unsigned long long)sum, middle, corner, presented);
        fclose(f);
    }
}

/* On the queue that calls the handlers, when the card is done. */
- (void)axmPresent
{
    NSArray *presents;
    NSArray<AXMTexture *> *frames;

    [_cond lock];
    presents = _presents;
    _presents = nil;
    frames = _drawablesWritten;
    _drawablesWritten = nil;
    const bool goes = axm_present_goes(_status == MTLCommandBufferStatusCompleted, _error != nil);
    [_cond unlock];
    if (!goes)
        return;
    for (AXMTexture *t in frames) {
        bool by_this = false;

        for (NSArray *p in presents) {
            id tex = [p[0] respondsToSelector:@selector(texture)] ? [p[0] texture] : nil;

            if ([tex isKindOfClass:[AXMTexture class]] && (((AXMTexture *)tex)->_parent ?: (AXMTexture *)tex) == t)
                by_this = true;
        }
        axm_frame_log(t, by_this);
    }
    for (NSArray *p in presents) {
        const id<MTLDrawable> drawable = p[0];
        const int kind = [p[1] intValue];
        const CFTimeInterval time = [p[2] doubleValue];


        @try {
            if (kind == AXM_PRESENT_AT_TIME)
                [drawable presentAtTime:time];
            else if (kind == AXM_PRESENT_AFTER_DURATION)
                [drawable presentAfterMinimumDuration:time];
            else if (kind < 0 && [(id)drawable respondsToSelector:@selector(presentWithOptions:)])
                [(id)drawable presentWithOptions:p[3]];
            else
                [drawable present];
        } @catch (NSException *e) {
            axm_error("presentDrawable: the drawable raised %s: %s", e.name.UTF8String, e.reason.UTF8String);
        }
    }
}

/* --- a render pass --- */

static VkClearValue axm_clear_color(const struct axm_format *f, MTLClearColor c)
{
    VkClearValue v;

    memset(&v, 0, sizeof(v));
    if (f->kind == AXM_K_SINT) {
        v.color.int32[0] = (int32_t)c.red; v.color.int32[1] = (int32_t)c.green;
        v.color.int32[2] = (int32_t)c.blue; v.color.int32[3] = (int32_t)c.alpha;
    } else if (f->kind == AXM_K_UINT) {
        v.color.uint32[0] = (uint32_t)c.red; v.color.uint32[1] = (uint32_t)c.green;
        v.color.uint32[2] = (uint32_t)c.blue; v.color.uint32[3] = (uint32_t)c.alpha;
    } else {
        v.color.float32[0] = (float)c.red; v.color.float32[1] = (float)c.green;
        v.color.float32[2] = (float)c.blue; v.color.float32[3] = (float)c.alpha;
    }
    return v;
}

/* One attachment of a pass as Vulkan's; false if the pass names a texture, level or slice that cannot be attached. */
- (bool)axmAttach:(MTLRenderPassAttachmentDescriptor *)a to:(struct axm_attachment *)out size:(uint32_t *)size samples:(uint32_t *)samples
             late:(bool *)late lateResolve:(VkImageView *)lateResolve
{
    AXMTexture *t = (AXMTexture *)a.texture, *resolve = (AXMTexture *)a.resolveTexture;
    const MTLStoreAction store = a.storeAction;

    memset(out, 0, sizeof(*out));
    if (![t isKindOfClass:[AXMTexture class]])
        return false;
    if (_passLayers) {
        /* a layered pass: every attachment with as many layers as all of them have (the fewest), from its slice on */
        uint32_t n = _passLayers;

        out->view = [t axmLayeredViewOfLevel:a.level first:t->_type == MTLTextureType3D ? a.depthPlane : a.slice count:&n];
        _passLayers = MIN(_passLayers, MAX(n, 1u));
    } else {
        out->view = [t axmAttachmentViewOfLevel:a.level slice:a.slice plane:a.depthPlane];
    }
    if (!out->view)
        return false;
    out->image = t->_img;
    out->aspects = t->_aspects;
    out->opt_layout = (t->_f->flags & (AXM_F_DEPTH | AXM_F_STENCIL)) && !t->_surface && !t->_linear &&
                      !(t->_i.d.usage & VK_IMAGE_USAGE_SAMPLED_BIT);
    [self hold:t];
    if (a.loadAction == MTLLoadActionLoad)
        [self axmIn:t];
    [self axmWrites:t];
    out->load = a.loadAction == MTLLoadActionClear ? VK_ATTACHMENT_LOAD_OP_CLEAR :
                a.loadAction == MTLLoadActionLoad ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    /* An action that is given later (MTLStoreActionUnknown, then setColorStoreAction: and the like before the
     * encoder ends): the pass stores, and a resolve, if that is what is asked for in the end, is made when the
     * encoder ends (endEncoding). What the card drew is never thrown away by a guess. */
    *late = store == MTLStoreActionUnknown;
    *lateResolve = VK_NULL_HANDLE;
    out->store = store == MTLStoreActionDontCare || store == MTLStoreActionMultisampleResolve ? VK_ATTACHMENT_STORE_OP_DONT_CARE :
                                                                                               VK_ATTACHMENT_STORE_OP_STORE;
    if ((store == MTLStoreActionMultisampleResolve || store == MTLStoreActionStoreAndMultisampleResolve || *late) &&
        [resolve isKindOfClass:[AXMTexture class]]) {
        uint32_t n = _passLayers;
        const VkImageView view = _passLayers ?
            [resolve axmLayeredViewOfLevel:a.resolveLevel first:resolve->_type == MTLTextureType3D ? a.resolveDepthPlane : a.resolveSlice count:&n] :
            [resolve axmAttachmentViewOfLevel:a.resolveLevel slice:a.resolveSlice plane:a.resolveDepthPlane];

        if (!view)
            return false;
        if (_passLayers)
            _passLayers = MIN(_passLayers, MAX(n, 1u));
        [self hold:resolve];
        [self axmWrites:resolve];
        if (*late)
            *lateResolve = view;
        else
            out->resolve = view;
    }
    const uint32_t w = axm_mip_size(t->_width, (uint32_t)a.level), h = axm_mip_size(t->_height, (uint32_t)a.level);
    size[0] = size[0] ? MIN(size[0], w) : w;
    size[1] = size[1] ? MIN(size[1], h) : h;
    if (!*samples)
        *samples = t->_samples;
    return true;
}

- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d
{
    MTLRenderPassDepthAttachmentDescriptor *depth = d.depthAttachment;
    MTLRenderPassStencilAttachmentDescriptor *stencil = d.stencilAttachment;
    struct axm_rendering r = { 0 };
    uint32_t size[2] = { 0, 0 }, samples = 0, late_mask = 0;
    VkImageView late_resolve[AXM_MAX_COLOR + 2] = { VK_NULL_HANDLE };
    bool late = false;
    const char *why = NULL;

    if (_encoder)
        why = "another encoder of this command buffer is still open";
    else if (![self record])
        why = "the command buffer takes no more commands";
    /* Layered rendering: the pass draws into that many layers of each attachment at once (axmAttach) */
    _passLayers = (uint32_t)MIN(d.renderTargetArrayLength, (NSUInteger)2048);
    for (NSUInteger i = 0; !why && i < AXM_MAX_COLOR; i++) {
        MTLRenderPassColorAttachmentDescriptor *c = d.colorAttachments[i];
        AXMTexture *t = (AXMTexture *)c.texture;

        if (!t)
            continue;
        if (![self axmAttach:c to:&r.color[i] size:size samples:&samples late:&late lateResolve:&late_resolve[i]] ||
            (t->_f->flags & (AXM_F_DEPTH | AXM_F_STENCIL))) {
            why = "a colour attachment names a texture, level or slice that cannot be drawn into";
            break;
        }
        r.ncolor = (uint32_t)i + 1;
        late_mask |= late ? 1u << i : 0;
        r.color[i].clear = axm_clear_color(t->_f, c.clearColor);
        /* (the samples of an integer format have no average: the first is taken) */
        r.color[i].resolve_mode = t->_f->kind == AXM_K_FLOAT ? VK_RESOLVE_MODE_AVERAGE_BIT : VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    }
    if (!why && depth.texture) {
        AXMTexture *t = (AXMTexture *)depth.texture;

        if (![self axmAttach:depth to:&r.depth size:size samples:&samples late:&late lateResolve:&late_resolve[AXM_MAX_COLOR]] ||
            !(t->_f->flags & AXM_F_DEPTH)) {
            why = "the depth attachment names a texture without depth, or a level or slice it has not";
        } else {
            late_mask |= late ? 1u << AXM_MAX_COLOR : 0;
            r.depth.clear.depthStencil.depth = (float)depth.clearDepth;
            r.depth.resolve_mode = depth.depthResolveFilter == MTLMultisampleDepthResolveFilterMin ? VK_RESOLVE_MODE_MIN_BIT :
                                   depth.depthResolveFilter == MTLMultisampleDepthResolveFilterMax ? VK_RESOLVE_MODE_MAX_BIT :
                                                                                                    VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        }
    }
    if (!why && stencil.texture) {
        AXMTexture *t = (AXMTexture *)stencil.texture;

        if (![self axmAttach:stencil to:&r.stencil size:size samples:&samples late:&late lateResolve:&late_resolve[AXM_MAX_COLOR + 1]] ||
            !(t->_f->flags & AXM_F_STENCIL)) {
            why = "the stencil attachment names a texture without stencil, or a level or slice it has not";
        } else {
            late_mask |= late ? 1u << (AXM_MAX_COLOR + 1) : 0;
            r.stencil.clear.depthStencil.stencil = stencil.clearStencil;
            r.stencil.resolve_mode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            /* (a texture with both is one attachment for Vulkan: each half carries the other's clear value) */
            r.depth.clear.depthStencil.stencil = stencil.clearStencil;
            r.stencil.clear.depthStencil.depth = r.depth.clear.depthStencil.depth;
        }
    }
    /*
     * The stencil resolve filter "the sample the depth resolve chose". With the depth filter "first sample" that
     * is the first sample, which is what Vulkan's resolve takes. With the minimum or the maximum it is a pass of
     * the driver's own after this one (endEncoding), which reads the samples: so they are kept, whatever the
     * program's store action says.
     */
    VkImageView pick_target = VK_NULL_HANDLE, pick_depth = VK_NULL_HANDLE, pick_stencil = VK_NULL_HANDLE;
    VkFormat pick_format = VK_FORMAT_UNDEFINED;
    if (!why && r.stencil.view && r.depth.view && samples > 1 &&
        stencil.stencilResolveFilter == MTLMultisampleStencilResolveFilterDepthResolvedSample &&
        r.depth.resolve_mode != VK_RESOLVE_MODE_SAMPLE_ZERO_BIT &&
        (r.stencil.resolve || late_resolve[AXM_MAX_COLOR + 1])) {
        AXMTexture *dt = (AXMTexture *)depth.texture, *st = (AXMTexture *)stencil.texture, *to = (AXMTexture *)stencil.resolveTexture;

        if (!axm_vk_info()->stencil_export) {
            axm_error_once("render pass: the stencil resolve filter \"depth resolved sample\" needs a shader that writes the "
                           "stencil reference, which the card's driver has not: the first sample's stencil is taken");
        } else {
            pick_depth = [dt axmSampleView:VK_IMAGE_ASPECT_DEPTH_BIT level:depth.level slice:depth.slice];
            pick_stencil = [st axmSampleView:VK_IMAGE_ASPECT_STENCIL_BIT level:stencil.level slice:stencil.slice];
            if (pick_depth && pick_stencil) {
                pick_target = r.stencil.resolve ? r.stencil.resolve : late_resolve[AXM_MAX_COLOR + 1];
                pick_format = (VkFormat)to->_f->vk;
                r.depth.store = VK_ATTACHMENT_STORE_OP_STORE;
                r.stencil.store = VK_ATTACHMENT_STORE_OP_STORE;
            } else {
                axm_error_once("render pass: no view of the multisampled depth or stencil for the stencil resolve filter "
                               "\"depth resolved sample\": the first sample's stencil is taken");
            }
        }
    }
    if (!why && !size[0]) {
        size[0] = (uint32_t)d.renderTargetWidth;
        size[1] = (uint32_t)d.renderTargetHeight;
        if (!size[0] || !size[1])
            why = "the pass has no attachment and no size";
    }
    if (why) {
        axm_error("no render encoder: %s", why);
        return nil;
    }
    r.width = size[0];
    r.height = size[1];
    r.layers = _passLayers ? _passLayers : 1;
    _passLayers = 0;
    AXMRenderEncoder *e = [AXMRenderEncoder new];
    e->_cb = self;
    e->_width = r.width;
    e->_height = r.height;
    e->_winding = MTLWindingClockwise;
    e->_cull = MTLCullModeNone;
    e->_fill = MTLTriangleFillModeFill;
    e->_pass = r;
    e->_lateMask = late_mask;
    memcpy(e->_lateResolve, late_resolve, sizeof(late_resolve));
    e->_pickTarget = pick_target;
    e->_pickDepth = pick_depth;
    e->_pickStencil = pick_stencil;
    e->_pickFormat = pick_format;
    e->_pickSamples = samples;
    e->_pickLargest = r.depth.resolve_mode == VK_RESOLVE_MODE_MAX_BIT;
    /* visibility results: the queries of this pass (they are made ready here, which cannot be done inside it) */
    e->_visQuery = -1;
    if ([(id)d.visibilityResultBuffer isKindOfClass:[AXMBuffer class]]) {
        e->_visBuffer = (AXMBuffer *)d.visibilityResultBuffer;
        e->_visPool = axm_cmd_query_pool(&_c, AXM_MAX_VISIBILITY);
        [self hold:e->_visBuffer];
        if (!e->_visPool)
            axm_error("render pass: no queries for its visibility results; none will be written");
    }
    if (axm_tracing()) {
        for (NSUInteger i = 0; i < AXM_MAX_COLOR + 2; i++) {
            MTLRenderPassAttachmentDescriptor *a = i < AXM_MAX_COLOR ? d.colorAttachments[i] : i == AXM_MAX_COLOR ? (id)depth : (id)stencil;
            AXMTexture *tex = (AXMTexture *)a.texture;

            if (tex)
                axm_trace("pass %p: %s %lu: texture %p (format %lu, %u x %u, %u samples) level %lu slice %lu, load %lu, store %lu, resolve %p",
                          e, i < AXM_MAX_COLOR ? "colour" : i == AXM_MAX_COLOR ? "depth" : "stencil", (unsigned long)(i < AXM_MAX_COLOR ? i : 0), tex,
                          (unsigned long)tex.pixelFormat, tex->_width, tex->_height, tex->_samples, (unsigned long)a.level, (unsigned long)a.slice,
                          (unsigned long)a.loadAction, (unsigned long)a.storeAction, a.resolveTexture);
        }
    }
    axm_cmd_begin_rendering(&_c, &r);
    /* where a pixel's samples lie: the pass's own places if it gives as many as it has samples, else the standard ones */
    {
        MTLSamplePosition where[16];
        float xy[16][2];
        const NSUInteger n = [d getSamplePositions:NULL count:0];

        if (n && n <= 16 && n == samples && (axm_vk_info()->sample_location_counts & n)) {
            [d getSamplePositions:where count:n];
            for (NSUInteger i = 0; i < n; i++) {
                xy[i][0] = where[i].x;
                xy[i][1] = where[i].y;
            }
            axm_cmd_sample_positions(&_c, (uint32_t)n, xy);
        } else {
            if (n)
                axm_error_once("render pass: %lu sample positions for a pass of %u samples, or more than the card places: the standard "
                               "positions are used", (unsigned long)n, samples);
            axm_cmd_sample_positions(&_c, 0, NULL);
        }
    }
    /* what Metal has when an encoder begins */
    static const struct axm_stencil_face keep = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS,
                                                  0xffffffffu, 0xffffffffu };
    static const float zero[4] = { 0, 0, 0, 0 };
    axm_cmd_viewport(&_c, 0, 0, r.width, r.height, 0, 1);
    axm_cmd_scissor(&_c, 0, 0, r.width, r.height);
    axm_cmd_cull(&_c, VK_CULL_MODE_NONE, VK_FRONT_FACE_CLOCKWISE);
    axm_cmd_depth(&_c, false, false, VK_COMPARE_OP_ALWAYS);
    axm_cmd_stencil(&_c, false, &keep, &keep);
    axm_cmd_stencil_reference(&_c, 0, 0);
    axm_cmd_depth_bias(&_c, false, 0, 0, 0);
    axm_cmd_blend_constants(&_c, zero);
    _encoder = e;
    return e;
}

- (id<MTLComputeCommandEncoder>)computeCommandEncoder
{
    if (_encoder || ![self record]) {
        axm_error("no compute encoder: %s", _encoder ? "another encoder of this command buffer is still open" :
                  "the command buffer takes no more commands");
        return nil;
    }
    AXMComputeEncoder *e = [AXMComputeEncoder new];
    e->_cb = self;
    _encoder = e;
    return e;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)type { return [self computeCommandEncoder]; }
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)d { return [self computeCommandEncoder]; }

- (id<MTLBlitCommandEncoder>)blitCommandEncoder
{
    if (_encoder || ![self record]) {
        axm_error("no blit encoder: %s", _encoder ? "another encoder of this command buffer is still open" :
                  "the command buffer takes no more commands");
        return nil;
    }
    AXMBlitEncoder *e = [AXMBlitEncoder new];
    e->_cb = self;
    _encoder = e;
    return e;
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)descriptor { return [self blitCommandEncoder]; }
@end

/* --- the render encoder ---------------------------------------------------------------------------------------- */

@implementation AXMRenderEncoder {
    NSString *_label;
}
- (id<MTLDevice>)device { return _cb.device; }
- (id<MTLCommandBuffer>)commandBuffer { return _cb; }      /* (not public: of Metal's base class of every encoder) */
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
    if (_visQuery >= 0)
        axm_cmd_end_query(&_cb->_c, _visPool, (uint32_t)_visQuery);
    axm_cmd_end_rendering(&_cb->_c);
    /* the visibility results, each to its place in the buffer, in the order they were counted */
    for (uint32_t i = 0; i < _visCount; i++)
        axm_cmd_copy_query(&_cb->_c, _visPool, i, _visBuffer->_b.buf, _visOffset[i]);
    /*
     * The attachments whose store action was given after the pass began, and is a resolve: a second pass over
     * those alone, which loads what the first stored, draws nothing and resolves at its end. (Vulkan wants the
     * resolve named when a pass begins; Metal lets a program say it up to here.)
     */
    if (_lateMask) {
        struct axm_rendering again = _pass;
        bool any = false;

        for (uint32_t k = 0; k < AXM_MAX_COLOR + 2; k++) {
            struct axm_attachment *a = k < AXM_MAX_COLOR ? &again.color[k] : k == AXM_MAX_COLOR ? &again.depth : &again.stencil;
            const bool resolve = (_lateMask & (1u << k)) && _lateResolve[k] &&
                                 (_late[k] == MTLStoreActionMultisampleResolve || _late[k] == MTLStoreActionStoreAndMultisampleResolve);

            if (!a->view)
                continue;
            if (!resolve) {
                a->view = VK_NULL_HANDLE;       /* not part of the second pass */
                continue;
            }
            a->load = VK_ATTACHMENT_LOAD_OP_LOAD;
            a->store = VK_ATTACHMENT_STORE_OP_STORE;
            a->resolve = _lateResolve[k];
            any = true;
        }
        if (any) {
            axm_cmd_begin_rendering(&_cb->_c, &again);
            axm_cmd_end_rendering(&_cb->_c);
        }
    }
    /*
     * The stencil of the sample the depth resolve chose (the pass says where: renderCommandEncoderWithDescriptor).
     * Vulkan's resolve has put the first sample's stencil into the target; a pass of the driver's own over the
     * target's stencil alone now replaces each pixel's with the chosen sample's. Not if the stencil's store action
     * was left open and what was named in the end does not resolve.
     */
    const uint32_t s_at = AXM_MAX_COLOR + 1;
    if (_pickTarget && (!(_lateMask & (1u << s_at)) || _late[s_at] == MTLStoreActionMultisampleResolve ||
                        _late[s_at] == MTLStoreActionStoreAndMultisampleResolve)) {
        struct axm_cmd *c = &_cb->_c;
        VkPipeline pipeline;
        VkPipelineLayout layout;
        VkDescriptorSetLayout set_layout;
        VkDescriptorSet set = VK_NULL_HANDLE;

        if ([(AXMDevice *)_cb.device axmStencilPick:&pipeline format:_pickFormat layout:&layout setLayout:&set_layout])
            set = axm_cmd_alloc_set(c, set_layout);
        if (!set) {
            axm_error_once("render pass: the pass for the stencil resolve filter \"depth resolved sample\" could not be made: "
                           "the first sample's stencil stays");
        } else {
            static const struct axm_stencil_face replace = { VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                                                             VK_COMPARE_OP_ALWAYS, 0xffu, 0xffu };
            static const float zero[4] = { 0, 0, 0, 0 };
            const VkDescriptorImageInfo depths = { VK_NULL_HANDLE, _pickDepth, VK_IMAGE_LAYOUT_GENERAL },
                                        stencils = { VK_NULL_HANDLE, _pickStencil, VK_IMAGE_LAYOUT_GENERAL };
            const VkWriteDescriptorSet writes[2] = {
                { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &depths },
                { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &stencils },
            };
            const int32_t params[2] = { (int32_t)_pickSamples, _pickLargest };
            struct axm_rendering pick = { .width = _pass.width, .height = _pass.height, .layers = 1 };

            pick.stencil.view = _pickTarget;
            pick.stencil.load = VK_ATTACHMENT_LOAD_OP_LOAD;
            pick.stencil.store = VK_ATTACHMENT_STORE_OP_STORE;
            axm_update_sets(2, writes);
            axm_cmd_begin_rendering(c, &pick);
            axm_cmd_sample_positions(c, 0, NULL);
            axm_cmd_viewport(c, 0, 0, pick.width, pick.height, 0, 1);
            axm_cmd_scissor(c, 0, 0, pick.width, pick.height);
            axm_cmd_cull(c, VK_CULL_MODE_NONE, VK_FRONT_FACE_CLOCKWISE);
            axm_cmd_depth(c, false, false, VK_COMPARE_OP_ALWAYS);
            axm_cmd_stencil(c, true, &replace, &replace);
            axm_cmd_stencil_reference(c, 0, 0);
            axm_cmd_depth_bias(c, false, 0, 0, 0);
            axm_cmd_blend_constants(c, zero);
            axm_cmd_bind_pipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            axm_cmd_bind_sets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set);
            axm_cmd_push_constants(c, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params), params);
            axm_cmd_draw(c, 3, 1, 0, 0);
            axm_cmd_end_rendering(c);
        }
    }
    if (_cb->_encoder == self)
        _cb->_encoder = nil;
}

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)state
{
    if (_ended || _state == state)
        return;
    if (![(id)state isKindOfClass:[AXMRenderPipelineState class]])
        return;
    AXMRenderPipelineState *ps = (AXMRenderPipelineState *)state;
    _program = nil;
    _state = ps;
    if (&ps->_vertex != _boundVertex && ps->_vertex.nbindings)
        _vbDirty |= ps->_vertex.buffers;
    axm_cb_hold(_cb, ps);
}

/* vertex stage */
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (_ended)
        return;
    slots_buffer(_cb, &_vs, buffer, offset, index);
    if (index < AXM_SLOTS_BUFFER) {
        _vs.strideSet &= ~(1u << index);
        _vbDirty |= 1u << index;
    }
}
- (void)setVertexBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    if (_ended)
        return;
    slots_buffer(_cb, &_vs, buffer, offset, index);
    if (index < AXM_SLOTS_BUFFER) {
        if (stride != MTLAttributeStrideStatic) {
            _vs.stride[index] = stride;
            _vs.strideSet |= 1u << index;
        } else {
            _vs.strideSet &= ~(1u << index);
        }
        _vbDirty |= 1u << index;
    }
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (!_ended && index < AXM_SLOTS_BUFFER) {
        slots_offset(&_vs, offset, index);
        _vbDirty |= 1u << index;
    }
}
- (void)setVertexBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    if (!_ended && index < AXM_SLOTS_BUFFER) {
        slots_offset(&_vs, offset, index);
        if (stride != MTLAttributeStrideStatic) {
            _vs.stride[index] = stride;
            _vs.strideSet |= 1u << index;
        } else {
            _vs.strideSet &= ~(1u << index);
        }
        _vbDirty |= 1u << index;
    }
}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setVertexBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets
        attributeStrides:(const NSUInteger [])strides withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVertexBuffer:buffers[i] offset:offsets[i] attributeStride:strides[i] atIndex:range.location + i];
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (_ended)
        return;
    slots_bytes(_cb, &_vs, bytes, length, index);
    if (index < AXM_SLOTS_BUFFER) {
        _vs.strideSet &= ~(1u << index);
        _vbDirty |= 1u << index;
    }
}
- (void)setVertexTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { if (!_ended) slots_texture(_cb, &_vs, texture, index); }
- (void)setVertexTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVertexTexture:textures[i] atIndex:range.location + i];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { if (!_ended) slots_sampler(_cb, &_vs, sampler, index); }
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVertexSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index
{
    [self setVertexSamplerState:axm_clamped(sampler, lodMin, lodMax) atIndex:index];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers lodMinClamps:(const float [])lodMins
                lodMaxClamps:(const float [])lodMaxs withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVertexSamplerState:axm_clamped(samplers[i], lodMins[i], lodMaxs[i]) atIndex:range.location + i];
}

/* fragment stage */
- (void)setFragmentBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (!_ended)
        slots_buffer(_cb, &_fs, buffer, offset, index);
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (!_ended)
        slots_offset(&_fs, offset, index);
}
- (void)setFragmentBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (!_ended)
        slots_bytes(_cb, &_fs, bytes, length, index);
}
- (void)setFragmentTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { if (!_ended) slots_texture(_cb, &_fs, texture, index); }
- (void)setFragmentTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentTexture:textures[i] atIndex:range.location + i];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { if (!_ended) slots_sampler(_cb, &_fs, sampler, index); }
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index
{
    [self setFragmentSamplerState:axm_clamped(sampler, lodMin, lodMax) atIndex:index];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers lodMinClamps:(const float [])lodMins
                lodMaxClamps:(const float [])lodMaxs withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setFragmentSamplerState:axm_clamped(samplers[i], lodMins[i], lodMaxs[i]) atIndex:range.location + i];
}

/*
 * The entries of an indirect command buffer, each encoded as the draw it is (AXMIndirect.m). An entry's pipeline
 * state and buffers are its own unless the buffer was made to inherit the encoder's; what the encoder had set
 * before is what it has again afterwards, so the draws that follow are not changed by what the entries named.
 */
- (void)axmExecute:(AXMIndirectCommandBuffer *)icb from:(NSUInteger)first count:(NSUInteger)count
{
    if (_ended || ![icb isKindOfClass:[AXMIndirectCommandBuffer class]] || !icb->_render)
        return;
    AXMRenderPipelineState *state = _state;
    AXMBuffer * __strong vb[AXM_SLOTS_BUFFER], * __strong fb[AXM_SLOTS_BUFFER];
    uint64_t vo[AXM_SLOTS_BUFFER], fo[AXM_SLOTS_BUFFER];
    uint32_t vtouched = 0, ftouched = 0;

    for (unsigned i = 0; i < AXM_SLOTS_BUFFER; i++) {
        vb[i] = _vs.buffer[i], vo[i] = _vs.offset[i];
        fb[i] = _fs.buffer[i], fo[i] = _fs.offset[i];
    }
    [_cb hold:icb];
    for (NSUInteger n = first; n < first + count; n++) {
        AXMIndirectCommand *c = [icb axmCommandAtIndex:n];

        if (!c)
            break;
        @synchronized(c) {
            if (c->_kind != AXM_ICB_DRAW && c->_kind != AXM_ICB_DRAW_INDEXED)
                continue;
            if (!icb->_inheritState) {
                if (!c->_renderState)
                    continue;               /* (an entry that names no pipeline state where it must: nothing to draw with) */
                [self setRenderPipelineState:c->_renderState];
            }
            if (!icb->_inheritBuffers) {
                for (NSNumber *slot in c->_vertexBuffers) {
                    NSArray *b = c->_vertexBuffers[slot];

                    [self setVertexBuffer:b[0] == [NSNull null] ? nil : b[0] offset:[b[1] unsignedIntegerValue] atIndex:slot.unsignedIntegerValue];
                    if (slot.unsignedIntegerValue < AXM_SLOTS_BUFFER)
                        vtouched |= 1u << slot.unsignedIntegerValue;
                }
                for (NSNumber *slot in c->_fragmentBuffers) {
                    NSArray *b = c->_fragmentBuffers[slot];

                    [self setFragmentBuffer:b[0] == [NSNull null] ? nil : b[0] offset:[b[1] unsignedIntegerValue] atIndex:slot.unsignedIntegerValue];
                    if (slot.unsignedIntegerValue < AXM_SLOTS_BUFFER)
                        ftouched |= 1u << slot.unsignedIntegerValue;
                }
            }
            if (c->_kind == AXM_ICB_DRAW)
                [self drawPrimitives:c->_primitive vertexStart:c->_start vertexCount:c->_count instanceCount:c->_instances
                        baseInstance:c->_baseInstance];
            else if (c->_indexBuffer)
                [self drawIndexedPrimitives:c->_primitive indexCount:c->_count indexType:c->_indexType indexBuffer:c->_indexBuffer
                          indexBufferOffset:c->_indexOffset instanceCount:c->_instances baseVertex:c->_baseVertex
                               baseInstance:c->_baseInstance];
        }
    }
    if (!icb->_inheritState && state && _state != state)
        [self setRenderPipelineState:state];
    for (unsigned i = 0; i < AXM_SLOTS_BUFFER; i++) {
        if (vtouched & (1u << i))
            [self setVertexBuffer:vb[i] offset:vo[i] atIndex:i];
        if (ftouched & (1u << i))
            [self setFragmentBuffer:fb[i] offset:fo[i] atIndex:i];
    }
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range
{
    [self axmExecute:(AXMIndirectCommandBuffer *)buffer from:range.location count:range.length];
}
/* (the range from a buffer: read when this is encoded, as the processor sees the buffer then) */
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer indirectBuffer:(id<MTLBuffer>)indirect
           indirectBufferOffset:(NSUInteger)offset
{
    const MTLIndirectCommandBufferExecutionRange *r = axm_icb_range(indirect, offset);

    if (r)
        [self axmExecute:(AXMIndirectCommandBuffer *)buffer from:r->location count:r->length];
}

/* state */
- (void)setViewport:(MTLViewport)v
{
    if (!_ended)
        axm_cmd_viewport(&_cb->_c, v.originX, v.originY, v.width, v.height, v.znear, v.zfar);
}
/* Several viewports: the vertex function says which one a primitive goes to ([[viewport_array_index]]). */
- (void)setViewports:(const MTLViewport [])viewports count:(NSUInteger)count
{
    double v[AXM_MAX_VIEWPORTS][6];
    const uint32_t n = (uint32_t)MIN(count, (NSUInteger)AXM_MAX_VIEWPORTS);

    if (count > AXM_MAX_VIEWPORTS)
        axm_error_once("setViewports:count: more than %d viewports; the first %d are used", AXM_MAX_VIEWPORTS, AXM_MAX_VIEWPORTS);
    for (uint32_t i = 0; i < n; i++) {
        v[i][0] = viewports[i].originX, v[i][1] = viewports[i].originY, v[i][2] = viewports[i].width;
        v[i][3] = viewports[i].height, v[i][4] = viewports[i].znear, v[i][5] = viewports[i].zfar;
    }
    if (!_ended && n)
        axm_cmd_viewports(&_cb->_c, n, v);
}
- (void)setScissorRect:(MTLScissorRect)r
{
    axm_trace("pass %p:   scissor %lu, %lu, %lu x %lu", self, (unsigned long)r.x, (unsigned long)r.y, (unsigned long)r.width, (unsigned long)r.height);
    if (!_ended)
        axm_cmd_scissor(&_cb->_c, (uint32_t)r.x, (uint32_t)r.y, (uint32_t)r.width, (uint32_t)r.height);
}
- (void)setScissorRects:(const MTLScissorRect [])rects count:(NSUInteger)count
{
    uint32_t r[AXM_MAX_VIEWPORTS][4];
    const uint32_t n = (uint32_t)MIN(count, (NSUInteger)AXM_MAX_VIEWPORTS);

    for (uint32_t i = 0; i < n; i++)
        r[i][0] = (uint32_t)rects[i].x, r[i][1] = (uint32_t)rects[i].y, r[i][2] = (uint32_t)rects[i].width, r[i][3] = (uint32_t)rects[i].height;
    if (!_ended && n)
        axm_cmd_scissors(&_cb->_c, n, r);
}

- (void)axmCull
{
    axm_cmd_cull(&_cb->_c, _cull == MTLCullModeFront ? VK_CULL_MODE_FRONT_BIT : _cull == MTLCullModeBack ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE,
                 _winding == MTLWindingCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE);
}
- (void)setFrontFacingWinding:(MTLWinding)winding
{
    if (_ended)
        return;
    _winding = winding;
    [self axmCull];
}
- (void)setCullMode:(MTLCullMode)mode
{
    if (_ended)
        return;
    _cull = mode;
    [self axmCull];
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)mode { _fill = mode; }
- (void)setDepthClipMode:(MTLDepthClipMode)mode { _clamp = mode == MTLDepthClipModeClamp; }
- (void)setDepthBias:(float)bias slopeScale:(float)slope clamp:(float)clamp
{
    if (!_ended)
        axm_cmd_depth_bias(&_cb->_c, bias != 0 || slope != 0, bias, slope, clamp);
}
- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha
{
    const float rgba[4] = { red, green, blue, alpha };

    axm_trace("pass %p:   blend colour %g %g %g %g", self, red, green, blue, alpha);
    if (!_ended)
        axm_cmd_blend_constants(&_cb->_c, rgba);
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)state
{
    AXMDepthStencilState *s = (AXMDepthStencilState *)state;

    if (_ended)
        return;
    if (![s isKindOfClass:[AXMDepthStencilState class]]) {
        static const struct axm_stencil_face keep = { VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS,
                                                      0xffffffffu, 0xffffffffu };
        axm_cmd_depth(&_cb->_c, false, false, VK_COMPARE_OP_ALWAYS);
        axm_cmd_stencil(&_cb->_c, false, &keep, &keep);
        return;
    }
    [_cb hold:s];
    axm_cmd_depth(&_cb->_c, s->_depthTest, s->_depthWrite, s->_depthCompare);
    axm_cmd_stencil(&_cb->_c, s->_stencil, &s->_front, &s->_back);
}
- (void)setStencilReferenceValue:(uint32_t)value
{
    if (!_ended)
        axm_cmd_stencil_reference(&_cb->_c, value, value);
}
- (void)setStencilFrontReferenceValue:(uint32_t)front backReferenceValue:(uint32_t)back
{
    if (!_ended)
        axm_cmd_stencil_reference(&_cb->_c, front, back);
}
/*
 * Visibility results: from here on the samples that pass the depth and stencil tests are counted (Counting), or
 * whether any did (Boolean), into the 64 bits at `offset` of the pass's visibility result buffer, until the mode
 * is set again. Each stretch is one Vulkan occlusion query; its result is copied into the buffer when the pass
 * has ended.
 */
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset
{
    if (_ended)
        return;
    if (_visQuery >= 0) {
        axm_cmd_end_query(&_cb->_c, _visPool, (uint32_t)_visQuery);
        _visQuery = -1;
    }
    if (mode == MTLVisibilityResultModeDisabled)
        return;
    if (!_visBuffer || !_visPool || (offset & 7) || offset > _visBuffer->_b.size || 8 > _visBuffer->_b.size - offset) {
        axm_error_once("setVisibilityResultMode: the pass has no visibility result buffer, or the offset is not 8 bytes inside it");
        return;
    }
    if (_visCount == AXM_MAX_VISIBILITY) {
        axm_error_once("setVisibilityResultMode: more than %d visibility results in one pass; the rest are not counted", AXM_MAX_VISIBILITY);
        return;
    }
    _visOffset[_visCount] = (uint32_t)offset;
    _visQuery = (int)_visCount++;
    axm_cmd_begin_query(&_cb->_c, _visPool, (uint32_t)_visQuery, mode == MTLVisibilityResultModeCounting);
}
/* (an action given late, for an attachment whose pass left it unknown: what it means is done in endEncoding) */
- (void)axmLate:(MTLStoreAction)action at:(uint32_t)k
{
    if (_ended)
        return;
    if (_lateMask & (1u << k))
        _late[k] = action;
    else
        axm_error_once("set...StoreAction: the render pass gave this attachment a store action of its own; the one given late is not taken");
}
- (void)setColorStoreAction:(MTLStoreAction)action atIndex:(NSUInteger)index
{
    if (index < AXM_MAX_COLOR)
        [self axmLate:action at:(uint32_t)index];
}
- (void)setDepthStoreAction:(MTLStoreAction)action { [self axmLate:action at:AXM_MAX_COLOR]; }
- (void)setStencilStoreAction:(MTLStoreAction)action { [self axmLate:action at:AXM_MAX_COLOR + 1]; }
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)options atIndex:(NSUInteger)index { }
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)options { }
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)options { }
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage { uses(_cb, resource, usage); }
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages { uses(_cb, resource, usage); }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage
{
    for (NSUInteger i = 0; i < count; i++)
        uses(_cb, resources[i], usage);
}
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage
              stages:(MTLRenderStages)stages
{
    for (NSUInteger i = 0; i < count; i++)
        uses(_cb, resources[i], usage);
}
/* (a heap's resources are the program's to keep alive; the heap's memory is kept) */
- (void)useHeap:(id<MTLHeap>)heap { [_cb hold:heap]; }
- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages { [_cb hold:heap]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count
{
    for (NSUInteger i = 0; i < count; i++)
        [_cb hold:heaps[i]];
}
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count stages:(MTLRenderStages)stages
{
    for (NSUInteger i = 0; i < count; i++)
        [_cb hold:heaps[i]];
}
/* (the older name of the barrier for render targets below; SkyLight's Metal compositor still sends it) */
- (void)textureBarrier { [self axmBarrier:"texture barrier"]; }
- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages { }
- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages { }

/*
 * A memory barrier inside the pass. The one that matters is the scope "render targets": Core Animation's renderer
 * binds the pass's own colour attachment as a texture of the fragment function and draws, each fragment reading
 * the pixel it is about to write (rounded corners that clip sublayers, blend modes, backdrops), on every GPU that
 * has no framebuffer fetch; before each such draw it says this. Without it the card's sampler reads through a
 * cache that knows nothing of what the pass has drawn, and the picture holds blocks of what was there before.
 * The other scopes (textures and buffers a fragment function wrote) get the same barrier.
 */
- (void)axmBarrier:(const char *)what
{
    axm_trace("pass %p:   memory barrier (%s)", self, what);
    if (_ended)
        return;
    if (!axm_cmd_barrier_in_pass(&_cb->_c))
        axm_error_once("render pass: a memory barrier inside a pass needs Vulkan's dynamicRenderingLocalRead, which the card's driver has "
                       "not: a draw that reads the pass's own attachment reads what was there before the pass");
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before
{
    [self axmBarrier:scope & MTLBarrierScopeRenderTargets ? "render targets" : scope & MTLBarrierScopeTextures ? "textures" : "buffers"];
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count
                       afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before
{
    [self axmBarrier:"resources"];
}

/* Everything a draw needs is bound: the pipeline for this kind of primitive, the vertex buffers, the two sets. */
static bool axm_render_ready_for(__unsafe_unretained AXMRenderEncoder *self, MTLPrimitiveType type);

static inline bool axm_render_ready(__unsafe_unretained AXMRenderEncoder *self, MTLPrimitiveType type)
{
    const uint64_t t0 = axm_stat_t0();
    const bool ready = axm_render_ready_for(self, type);

    axm_stat(AXM_STAT_DRAWS, 1);
    axm_stat_ns(AXM_STAT_NS_DRAW, t0);
    return ready;
}

- (bool)axmReady:(MTLPrimitiveType)type
{
    return axm_render_ready(self, type);
}

static bool axm_render_ready_for(__unsafe_unretained AXMRenderEncoder *self, MTLPrimitiveType type)
{
    struct axm_cmd *c = &self->_cb->_c;

    if (self->_ended || !self->_state) {
        axm_error_once("draw: %s", self->_ended ? "the encoder has ended" : "no render pipeline state is set");
        return false;
    }
    /* (a state that stands for one that could not be made: AXMLibrary.m, axm_lenient) */
    if (self->_state->_broken)
        return false;
    if (self->_state->_mesh) {
        axm_error_once("draw: primitives or patches drawn with a mesh pipeline state, which draws mesh threadgroups");
        return false;
    }
    if ((self->_state->_tess != NULL) != self->_patches) {
        axm_error_once("draw: %s", self->_patches ? "patches drawn with a pipeline state whose vertex function is no post-tessellation vertex function" :
                       "primitives drawn with a pipeline state of a post-tessellation vertex function, which draws patches");
        return false;
    }
    /* The state's modules: the plain ones, unless a sampler that a function reads has coordinates in pixels.
     * (The encoder's state keeps the pipeline state alive and that its programs: the pointers of this path are
     * not counted again for every draw.) */
    __unsafe_unretained AXMRenderProgram *program = self->_state->_plain;
    const uint32_t vp = self->_vs.pixel & self->_state->_vs->_samplerSlots, fp = self->_state->_fs ? self->_fs.pixel & self->_state->_fs->_samplerSlots : 0;
    if (vp | fp) {
        uint8_t key[2 * AXM_SLOTS_SAMPLER] = { 0 };

        for (unsigned int i = 0; i < AXM_SLOTS_SAMPLER; i++) {
            if (vp & (1u << i))
                key[i] = self->_vs.sampler[i]->_pixel;
            if (fp & (1u << i))
                key[AXM_SLOTS_SAMPLER + i] = self->_fs.sampler[i]->_pixel;
        }
        if (!self->_program || self->_program == self->_state->_plain || memcmp(key, self->_programKey, sizeof(key))) {
            program = [self->_state programForVertexSamplers:vp ? key : NULL fragmentSamplers:fp ? key + AXM_SLOTS_SAMPLER : NULL];
            memcpy(self->_programKey, key, sizeof(key));
        } else {
            program = self->_program;
        }
        if (!program)
            return false;
    }
    if (program != self->_program) {
        self->_program = program;
        if (program->_layout != self->_boundLayout)
            self->_rebind = true;                 /* (other layouts: their sets must be bound anew) */
    }
    /* (the pipeline of this kind of draw: all but the first draw of a kind find it made, and read it from the
     * program without a message or a lock) */
    VkPipeline pipeline = (NSUInteger)type <= MTLPrimitiveTypeTriangleStrip ?
        __atomic_load_n(&program->_p[axm_render_variant(type, self->_fill, self->_clamp)], __ATOMIC_ACQUIRE) : VK_NULL_HANDLE;
    if (!pipeline && !(pipeline = [self->_state pipelineOf:program for:type fill:self->_fill clamp:self->_clamp]))
        return false;
    if (pipeline != self->_bound) {
        axm_cmd_bind_pipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        self->_bound = pipeline;
    }
    /* vertex data: the pipeline's vertex binding k is fed from the buffer slot its table names */
    const struct axm_vertex_table *vt = &self->_state->_vertex;
    if (vt->nbindings && (self->_rebind || self->_vbDirty || vt != self->_boundVertex)) {
        for (uint32_t k = 0; k < vt->nbindings; k++) {
            const uint32_t slot = vt->binding[k].buffer;
            const uint64_t stride = (self->_vs.strideSet & (1u << slot)) ? self->_vs.stride[slot] : vt->binding[k].stride;
            __unsafe_unretained AXMBuffer *b = self->_vs.buffer[slot];

            if (!self->_rebind && vt == self->_boundVertex && !(self->_vbDirty & (1u << slot)))
                continue;
            if (!b) {
                axm_error_once("draw: the vertex descriptor reads buffer %u, which is not set; the vertices read zeroes", slot);
                b = [self->_state->_dev axmNoBuffer];
                axm_cb_hold(self->_cb, b);
                if (!b)
                    return false;
                axm_cmd_bind_vertex_buffer_stride(c, k, b->_b.buf, 0, stride);
            } else {
                axm_cmd_bind_vertex_buffer_stride(c, k, b->_b.buf, self->_vs.offset[slot], stride);
            }
        }
    }
    self->_boundVertex = vt;
    self->_vbDirty = 0;
    /* the two stages' sets: written, bound again with other offsets, or left as they are (axm_stage_bind) */
    if (!axm_stage_bind(self->_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, program->_layout, 0, self->_state->_vs, program->_vm, &self->_vs, &self->_vsSet, self->_rebind))
        return false;
    if (program->_fm &&
        !axm_stage_bind(self->_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, program->_layout, 1, self->_state->_fs, program->_fm, &self->_fs, &self->_fsSet, self->_rebind))
        return false;
    /* the heap of all textures and samplers, for functions that read an argument buffer's */
    if (self->_rebind && program->_heap) {
        const VkDescriptorSet heap = axm_heap_set();

        axm_cmd_bind_sets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, program->_layout, AXM_HEAP_SET, 1, &heap);
    }
    self->_boundLayout = program->_layout;
    self->_vs.dirty = self->_fs.dirty = false;
    self->_vs.bufDirty = self->_vs.offDirty = self->_fs.bufDirty = self->_fs.offDirty = 0;
    self->_rebind = false;
    return true;
}

/* (ARCXE_METAL_TRACE: how the first colour attachment is blended and written, and the scissor) */
- (void)axmTraceState
{
    if (!axm_tracing() || !_state)
        return;
    const struct axm_blend *b = &_state->_desc.blend[0];
    AXMTexture *tex = _fs.texture[0];

    if (tex)
        axm_trace("pass %p:   fragment texture 0: %p (format %lu, %u x %u, %u levels), sampler 0: %p", self, tex, (unsigned long)tex.pixelFormat,
                  tex->_width, tex->_height, tex->_levels, _fs.sampler[0]);

    axm_trace("pass %p:   blend %d: rgb %d*src %s %d*dst (op %d), alpha %d*src %d*dst (op %d), write mask 0x%x, %u colour attachment(s), "
              "depth format %d, stencil format %d", self, b->enable, b->src_rgb, "and", b->dst_rgb, b->op_rgb, b->src_alpha, b->dst_alpha,
              b->op_alpha, b->write_mask, _state->_desc.ncolor, _state->_desc.depth_format, _state->_desc.stencil_format);
}

static inline void axm_draw_primitives(__unsafe_unretained AXMRenderEncoder *self, MTLPrimitiveType type,
                                       NSUInteger start, NSUInteger count, NSUInteger instances, NSUInteger base)
{
    const bool ready = axm_render_ready(self, type);

    if (__builtin_expect(axm_tracing(), 0)) {
        axm_trace_line("pass %p: draw of %lu vertices, %lu instances, primitive %lu (%s/%s)%s", self, (unsigned long)count, (unsigned long)instances,
                       (unsigned long)type, self->_state && self->_state->_vs ? self->_state->_vs->_name.UTF8String : "-",
                       self->_state && self->_state->_fs ? self->_state->_fs->_name.UTF8String : "-",
                       ready ? "" : ": NOT DRAWN");
        [self axmTraceState];
    }
    if (ready)
        axm_cmd_draw(&self->_cb->_c, (uint32_t)count, (uint32_t)instances, (uint32_t)start, (uint32_t)base);
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base
{
    axm_draw_primitives(self, type, start, count, instances, base);
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
         instanceCount:(NSUInteger)instances
{
    axm_draw_primitives(self, type, start, count, instances, 0);
}
- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count
{
    axm_draw_primitives(self, type, start, count, 1, 0);
}

static inline bool axm_bind_indices(__unsafe_unretained AXMRenderEncoder *self, __unsafe_unretained id<MTLBuffer> buffer,
                                    NSUInteger offset, MTLIndexType type)
{
    __unsafe_unretained AXMBuffer *b = (AXMBuffer *)buffer;

    if (![b isKindOfClass:[AXMBuffer class]] || !axm_index_bytes(type) || offset >= b->_b.size) {
        axm_error_once("draw: an index buffer, index type or offset that cannot be");
        return false;
    }
    axm_cb_hold(self->_cb, b);
    axm_cmd_bind_index_buffer(&self->_cb->_c, b->_b.buf, offset, type == MTLIndexTypeUInt16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    return true;
}

- (bool)axmIndices:(id<MTLBuffer>)buffer offset:(NSUInteger)offset type:(MTLIndexType)type
{
    return axm_bind_indices(self, buffer, offset, type);
}

static inline void axm_draw_indexed_primitives(__unsafe_unretained AXMRenderEncoder *self, MTLPrimitiveType type,
                                               NSUInteger count, MTLIndexType indexType, __unsafe_unretained id<MTLBuffer> buffer,
                                               NSUInteger offset, NSUInteger instances, NSInteger baseVertex, NSUInteger baseInstance)
{
    const bool ready = axm_render_ready(self, type) && axm_bind_indices(self, buffer, offset, indexType);

    if (__builtin_expect(axm_tracing(), 0)) {
        axm_trace_line("pass %p: draw of %lu indices, %lu instances, primitive %lu (%s/%s)%s", self, (unsigned long)count, (unsigned long)instances,
                       (unsigned long)type, self->_state && self->_state->_vs ? self->_state->_vs->_name.UTF8String : "-",
                       self->_state && self->_state->_fs ? self->_state->_fs->_name.UTF8String : "-",
                       ready ? "" : ": NOT DRAWN");
        [self axmTraceState];
    }
    if (ready)
        axm_cmd_draw_indexed(&self->_cb->_c, (uint32_t)count, (uint32_t)instances, 0, (int32_t)baseVertex, (uint32_t)baseInstance);
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)buffer indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance
{
    axm_draw_indexed_primitives(self, type, count, indexType, buffer, offset, instances, baseVertex, baseInstance);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)buffer indexBufferOffset:(NSUInteger)offset instanceCount:(NSUInteger)instances
{
    axm_draw_indexed_primitives(self, type, count, indexType, buffer, offset, instances, 0, 0);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)count indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)buffer indexBufferOffset:(NSUInteger)offset
{
    axm_draw_indexed_primitives(self, type, count, indexType, buffer, offset, 1, 0, 0);
}

/* (the arguments in a buffer: Metal's two structures are Vulkan's, field for field) */
- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset
{
    AXMBuffer *b = (AXMBuffer *)indirect;

    if (![b isKindOfClass:[AXMBuffer class]] || offset + 16 > b->_b.size || (offset & 3) || ![self axmReady:type])
        return;
    [_cb hold:b];
    axm_cmd_draw_indirect(&_cb->_c, b->_b.buf, offset, false);
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)buffer
            indexBufferOffset:(NSUInteger)indexOffset indirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset
{
    AXMBuffer *b = (AXMBuffer *)indirect;

    if (![b isKindOfClass:[AXMBuffer class]] || offset + 20 > b->_b.size || (offset & 3) || ![self axmReady:type] ||
        ![self axmIndices:buffer offset:indexOffset type:indexType])
        return;
    [_cb hold:b];
    axm_cmd_draw_indirect(&_cb->_c, b->_b.buf, offset, true);
}

/* --- acceleration structures (AXMAccel.m), at the buffer index a stage's function names its own by --- */
- (void)setVertexAccelerationStructure:(id<MTLAccelerationStructure>)structure atBufferIndex:(NSUInteger)index
{ if (!_ended) slots_accel(_cb, &_vs, structure, index); }
- (void)setFragmentAccelerationStructure:(id<MTLAccelerationStructure>)structure atBufferIndex:(NSUInteger)index
{ if (!_ended) slots_accel(_cb, &_fs, structure, index); }
- (void)setObjectAccelerationStructure:(id<MTLAccelerationStructure>)structure atBufferIndex:(NSUInteger)index
{ if (!_ended) slots_accel(_cb, &_os, structure, index); }
- (void)setMeshAccelerationStructure:(id<MTLAccelerationStructure>)structure atBufferIndex:(NSUInteger)index
{ if (!_ended) slots_accel(_cb, &_ms, structure, index); }

/* --- function tables (AXMFunctions.m): each is a buffer of the driver's own, bound where the stage's function names its table --- */
#define AXM_STAGE_TABLES(Stage, slots, dirty) \
- (void)set##Stage##VisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atBufferIndex:(NSUInteger)index \
{ \
    AXMVisibleFunctionTable *t = (AXMVisibleFunctionTable *)table; \
    if (_ended || (t && ![t isKindOfClass:[AXMVisibleFunctionTable class]])) \
        return; \
    [_cb hold:t]; \
    slots_buffer(_cb, &slots, t ? t->_buffer : nil, 0, index); \
    dirty; \
} \
- (void)set##Stage##VisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])tables withBufferRange:(NSRange)range \
{ for (NSUInteger i = 0; i < range.length; i++) [self set##Stage##VisibleFunctionTable:tables[i] atBufferIndex:range.location + i]; }
AXM_STAGE_TABLES(Vertex, _vs, if (index < AXM_SLOTS_BUFFER) _vbDirty |= 1u << index)
AXM_STAGE_TABLES(Fragment, _fs, (void)0)
AXM_STAGE_TABLES(Object, _os, (void)0)
AXM_STAGE_TABLES(Mesh, _ms, (void)0)
#undef AXM_STAGE_TABLES

/* --- mesh threadgroups (axm_mesh.h) --- */

/* The setters of the object and of the mesh stage: each stage has slots of its own. */
#define AXM_STAGE_SETTERS(Stage, slots) \
- (void)set##Stage##Buffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index \
{ if (!_ended) slots_buffer(_cb, &slots, buffer, offset, index); } \
- (void)set##Stage##BufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index \
{ if (!_ended && index < AXM_SLOTS_BUFFER) slots_offset(&slots, offset, index); } \
- (void)set##Stage##Buffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range \
{ for (NSUInteger i = 0; i < range.length; i++) [self set##Stage##Buffer:buffers[i] offset:offsets[i] atIndex:range.location + i]; } \
- (void)set##Stage##Bytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index \
{ if (!_ended) slots_bytes(_cb, &slots, bytes, length, index); } \
- (void)set##Stage##Texture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { if (!_ended) slots_texture(_cb, &slots, texture, index); } \
- (void)set##Stage##Textures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range \
{ for (NSUInteger i = 0; i < range.length; i++) [self set##Stage##Texture:textures[i] atIndex:range.location + i]; } \
- (void)set##Stage##SamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { if (!_ended) slots_sampler(_cb, &slots, sampler, index); } \
- (void)set##Stage##SamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range \
{ for (NSUInteger i = 0; i < range.length; i++) [self set##Stage##SamplerState:samplers[i] atIndex:range.location + i]; } \
- (void)set##Stage##SamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index \
{ [self set##Stage##SamplerState:axm_clamped(sampler, lodMin, lodMax) atIndex:index]; } \
- (void)set##Stage##SamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers lodMinClamps:(const float [])lodMins \
                lodMaxClamps:(const float [])lodMaxs withRange:(NSRange)range \
{ for (NSUInteger i = 0; i < range.length; i++) [self set##Stage##SamplerState:axm_clamped(samplers[i], lodMins[i], lodMaxs[i]) atIndex:range.location + i]; }
AXM_STAGE_SETTERS(Object, _os)
AXM_STAGE_SETTERS(Mesh, _ms)
#undef AXM_STAGE_SETTERS
- (void)setObjectThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    axm_error_once("setObjectThreadgroupMemoryLength: an object function's threadgroup memory is not in this driver");
}

/*
 * A draw of mesh threadgroups: `grid` threadgroups of the pipeline's first stage (the object function's, if it
 * has one; else the mesh function's), each of the threads the draw names for its stage. `indirect`: the grid's
 * three numbers are in a buffer instead. Each stage's kernel is told of its grid by twelve words of push constants
 * (axm_bind.h, axm_dispatch_words): the object stage's first, the mesh stage's after them when there are both.
 */
- (void)axmMesh:(const uint32_t *)grid indirect:(AXMBuffer *)indirect offset:(NSUInteger)offset object:(MTLSize)objectThreads
           mesh:(MTLSize)meshThreads threads:(const uint32_t *)exact
{
    struct axm_cmd *c = &_cb->_c;
    const uint32_t ol[3] = { (uint32_t)objectThreads.width, (uint32_t)objectThreads.height, (uint32_t)objectThreads.depth };
    const uint32_t ml[3] = { (uint32_t)meshThreads.width, (uint32_t)meshThreads.height, (uint32_t)meshThreads.depth };
    const uint64_t t0 = axm_stat_t0();

    axm_stat(AXM_STAT_DRAWS, 1);
    if (_ended || !_state) {
        axm_error_once("draw of mesh threadgroups: %s", _ended ? "the encoder has ended" : "no render pipeline state is set");
        return;
    }
    if (_state->_broken)
        return;
    if (!_state->_mesh) {
        axm_error_once("draw of mesh threadgroups: the pipeline state is none of a mesh function");
        return;
    }
    __unsafe_unretained AXMRenderProgram *program = _state->_plain;
    const bool object = program->_om != nil;
    if (program != _program) {
        _program = program;
        _rebind = true;
    }
    const VkPipeline pipeline = [_state meshPipelineOf:program objectLocal:object ? ol : NULL meshLocal:ml fill:_fill clamp:_clamp];
    axm_trace("pass %p: draw of mesh threadgroups (%s%s%s/%s), object threadgroups of %u x %u x %u, mesh threadgroups of %u x %u x %u%s", self,
              object ? _state->_os->_name.UTF8String : "", object ? "/" : "", _state->_vs->_name.UTF8String,
              _state->_fs ? _state->_fs->_name.UTF8String : "-", ol[0], ol[1], ol[2], ml[0], ml[1], ml[2], pipeline ? "" : ": NOT DRAWN");
    if (!pipeline)
        return;
    if (pipeline != _bound) {
        axm_cmd_bind_pipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        _bound = pipeline;
    }
    if (!axm_stage_bind(_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, program->_layout, 0, _state->_vs, program->_vm, &_ms, &_msSet, _rebind) ||
        (program->_fm &&
         !axm_stage_bind(_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, program->_layout, 1, _state->_fs, program->_fm, &_fs, &_fsSet, _rebind)) ||
        (object &&
         !axm_stage_bind(_cb, VK_PIPELINE_BIND_POINT_GRAPHICS, program->_layout, AXM_TESS_SET, _state->_os, program->_om, &_os, &_osSet, _rebind)))
        return;
    if (_rebind && program->_heap) {
        const VkDescriptorSet heap = axm_heap_set();

        axm_cmd_bind_sets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, program->_layout, AXM_HEAP_SET, 1, &heap);
    }
    _ms.dirty = _os.dirty = _fs.dirty = false;
    _ms.bufDirty = _ms.offDirty = _os.bufDirty = _os.offDirty = _fs.bufDirty = _fs.offDirty = 0;
    _rebind = false;

    /* What the kernels are told: the first stage's grid in threads (as the draw names it, if it named threads) and
     * in threadgroups; the mesh stage behind an object function takes the grid its object asked for, which the card
     * tells it (the top bit), and is given no number of threads. */
    uint32_t words[24];
    memset(words, 0, sizeof(words));
    for (int d = 0; d < 3; d++) {
        const uint32_t *first = object ? ol : ml;

        words[d] = exact ? exact[d] : grid ? grid[d] * first[d] : 0xffffffffu;
        words[9 + d] = grid ? grid[d] : 0x80000000u;
        if (object) {
            words[12 + d] = 0xffffffffu;
            words[12 + 9 + d] = 0x80000000u;
        }
    }
    axm_cmd_push_constants(c, program->_layout, VK_SHADER_STAGE_MESH_BIT_EXT | VK_SHADER_STAGE_TASK_BIT_EXT, 0, sizeof(words), words);
    if (indirect) {
        [_cb hold:indirect];
        axm_cmd_draw_mesh_indirect(c, indirect->_b.buf, offset);
    } else {
        axm_cmd_draw_mesh(c, grid[0], grid[1], grid[2]);
    }
    axm_stat_ns(AXM_STAT_NS_DRAW, t0);
}

- (void)drawMeshThreadgroups:(MTLSize)groups threadsPerObjectThreadgroup:(MTLSize)objectThreads threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
    const uint32_t grid[3] = { (uint32_t)groups.width, (uint32_t)groups.height, (uint32_t)groups.depth };

    if (!grid[0] || !grid[1] || !grid[2])
        return;
    [self axmMesh:grid indirect:nil offset:0 object:objectThreads mesh:meshThreads threads:NULL];
}
/* (threads, not threadgroups: as many threadgroups of the first stage as hold them, and its kernel told the number
 * of threads, so that those beyond it do nothing) */
- (void)drawMeshThreads:(MTLSize)threads threadsPerObjectThreadgroup:(MTLSize)objectThreads threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
    const bool object = _state && _state->_os;
    const MTLSize per = object ? objectThreads : meshThreads;
    const uint32_t exact[3] = { (uint32_t)threads.width, (uint32_t)threads.height, (uint32_t)threads.depth };

    if (!per.width || !per.height || !per.depth || !exact[0] || !exact[1] || !exact[2])
        return;
    const uint32_t grid[3] = { (uint32_t)((threads.width + per.width - 1) / per.width), (uint32_t)((threads.height + per.height - 1) / per.height),
                               (uint32_t)((threads.depth + per.depth - 1) / per.depth) };
    [self axmMesh:grid indirect:nil offset:0 object:objectThreads mesh:meshThreads threads:exact];
}
- (void)drawMeshThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset
                   threadsPerObjectThreadgroup:(MTLSize)objectThreads threadsPerMeshThreadgroup:(MTLSize)meshThreads
{
    AXMBuffer *b = (AXMBuffer *)indirect;

    if (![b isKindOfClass:[AXMBuffer class]] || offset + 12 > b->_b.size || (offset & 3)) {
        axm_error_once("draw of mesh threadgroups: an indirect buffer or offset that cannot be");
        return;
    }
    [self axmMesh:NULL indirect:b offset:offset object:objectThreads mesh:meshThreads threads:NULL];
}

/* --- patches (axm_tess.h) --- */

- (void)setTessellationFactorBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset instanceStride:(NSUInteger)instanceStride
{
    AXMBuffer *b = (AXMBuffer *)buffer;

    if (_ended || (b && ![b isKindOfClass:[AXMBuffer class]]))
        return;
    [_cb hold:b];
    _tessFactors = b;
    _tessFactorOffset = offset;
    _tessFactorStride = instanceStride;
}
- (void)setTessellationFactorScale:(float)scale
{
    _tessScale = scale;
    _tessScaled = true;
}

/*
 * A draw of patches. The i-th patch of the draw has the factors of patch start + i; its number is start + i, or
 * what the patch index buffer holds there; its control points are those of its number (the points, or without
 * `control` the control point indices, at the number times the points of a patch) and so is its data per patch.
 * The control stage is told all of it by its push constants and reads the buffers of its own set.
 *
 * With a patch index buffer the control points of the draw are not in the order of the vertex buffers, and the
 * card is given indices for them, put together here from what the buffers hold now: such a buffer has to be one
 * the processor can read, filled before the draw is encoded.
 */
- (void)axmPatches:(NSUInteger)points start:(NSUInteger)start count:(NSUInteger)count patches:(id<MTLBuffer>)patchBuffer
     patchesOffset:(NSUInteger)patchOffset control:(id<MTLBuffer>)controlBuffer controlOffset:(NSUInteger)controlOffset
         instances:(NSUInteger)instances base:(NSUInteger)base
{
    AXMBuffer *pb = (AXMBuffer *)patchBuffer, *cb = (AXMBuffer *)controlBuffer;
    struct axm_cmd *c = &_cb->_c;

    _patches = true;
    const bool ready = [self axmReady:MTLPrimitiveTypeTriangle];
    _patches = false;
    axm_trace("pass %p: draw of %lu patches of %lu control points from patch %lu, %lu instances (%s/%s)%s", self, (unsigned long)count,
              (unsigned long)points, (unsigned long)start, (unsigned long)instances, _state && _state->_vs ? _state->_vs->_name.UTF8String : "-",
              _state && _state->_fs ? _state->_fs->_name.UTF8String : "-", ready ? "" : ": NOT DRAWN");
    if (!ready || !count || !instances)
        return;
    const struct axm_tess_plan *plan = _state->_tess;
    const uint32_t index_bytes = _state->_tessIndexBytes;
    if (points != plan->points || (cb != nil) != (index_bytes != 0) || (pb && ![pb isKindOfClass:[AXMBuffer class]]) ||
        (cb && ![cb isKindOfClass:[AXMBuffer class]]) || (patchOffset & 3) || (controlOffset % MAX(index_bytes, 1u))) {
        axm_error_once("draw of patches: %lu control points to a patch where the function has %u, or control point indices where the "
                       "pipeline state names none (or none where it names some), or a buffer or offset that cannot be",
                       (unsigned long)points, plan->points);
        return;
    }
    if (!_tessFactors || (_tessFactorOffset & 1) || (_tessFactorStride & 1) || _tessFactorOffset >= _tessFactors->_b.size) {
        axm_error_once("draw of patches: no tessellation factor buffer is set, or its offset or instance stride is odd or beyond it");
        return;
    }
    /* the control stage's set and what it is told */
    __unsafe_unretained AXMBuffer *none = [_state->_dev axmNoBuffer];
    const VkDescriptorSet set = axm_cmd_alloc_set(c, axm_tess_layout());
    struct axm_tess_push push = { .patch_start = (uint32_t)start, .factor_half = (uint32_t)(_tessFactorOffset / 2),
                                  .instance_halves = (uint32_t)(_tessFactorStride / 2), .flags = pb ? 1 : 0,
                                  .scale = plan->scaled && _tessScaled ? _tessScale : 1.0f, .patches_word = (uint32_t)(patchOffset / 4) };
    VkWriteDescriptorSet writes[AXM_TESS_BINDINGS];
    VkDescriptorBufferInfo infos[AXM_TESS_BINDINGS];
    if (!set || !none) {
        axm_error_once("draw of patches: the card gave no descriptor set for the control stage");
        return;
    }
    memset(writes, 0, sizeof(writes));
    for (uint32_t i = 0; i < AXM_TESS_BINDINGS; i++) {
        __unsafe_unretained AXMBuffer *b = i == AXM_TESS_BIND_FACTORS ? _tessFactors : i == AXM_TESS_BIND_PATCHES ? (pb ?: none) : none;

        if (i >= AXM_TESS_BIND_DATA && i - AXM_TESS_BIND_DATA < plan->nbuffers) {
            const uint32_t slot = plan->buffer[i - AXM_TESS_BIND_DATA].slot;

            if (_vs.buffer[slot] && !(_vs.offset[slot] & 3)) {
                b = _vs.buffer[slot];
                push.data_word[i - AXM_TESS_BIND_DATA] = (uint32_t)(_vs.offset[slot] / 4);
            } else {
                axm_error_once("draw of patches: buffer %u, which holds data per patch, is not set or set at an offset that is no multiple "
                               "of 4; the patches read zeroes", slot);
            }
        }
        infos[i] = (VkDescriptorBufferInfo){ .buffer = b->_b.buf, .offset = 0, .range = VK_WHOLE_SIZE };
        writes[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i, .descriptorCount = 1,
                                            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &infos[i] };
    }
    axm_update_sets(AXM_TESS_BINDINGS, writes);
    [_cb hold:pb];
    [_cb hold:cb];
    [_cb hold:none];
    axm_cmd_bind_sets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, _program->_layout, AXM_TESS_SET, 1, &set);
    axm_cmd_push_constants(c, _program->_layout, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, 0, sizeof(push), &push);

    if (!pb) {
        /* the patches in the order of the buffers: the points themselves, or their indices as the program gave them */
        if (!cb) {
            axm_cmd_draw(c, (uint32_t)(count * points), (uint32_t)instances, (uint32_t)(start * points), (uint32_t)base);
        } else {
            axm_cmd_bind_index_buffer(c, cb->_b.buf, controlOffset, index_bytes == 2 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
            axm_cmd_draw_indexed(c, (uint32_t)(count * points), (uint32_t)instances, (uint32_t)(start * points), 0, (uint32_t)base);
        }
        return;
    }
    /* a patch index buffer: indices of 32 bits for the card, from the buffers as they are now */
    const uint32_t *named = pb->_b.map ? (const uint32_t *)((const uint8_t *)pb->_b.map + patchOffset) : NULL;
    const uint8_t *control = cb && cb->_b.map ? (const uint8_t *)cb->_b.map + controlOffset : NULL;
    const uint64_t named_n = pb->_b.size > patchOffset ? (pb->_b.size - patchOffset) / 4 : 0;
    const uint64_t control_n = cb && cb->_b.size > controlOffset ? (cb->_b.size - controlOffset) / index_bytes : 0;
    uint32_t *indices = named && (!cb || control) && start + count <= named_n ? malloc(count * points * sizeof(uint32_t)) : NULL;
    if (!indices) {
        axm_error_once("draw of patches: a patch index buffer (or the control point index buffer drawn with one) that the processor "
                       "cannot read, or that is shorter than the draw: not drawn");
        return;
    }
    for (NSUInteger i = 0; i < count; i++)
        for (NSUInteger k = 0; k < points; k++) {
            const uint64_t at = (uint64_t)named[start + i] * points + k;

            indices[i * points + k] = !cb ? (uint32_t)at : at >= control_n ? 0 :
                                      index_bytes == 2 ? ((const uint16_t *)(const void *)control)[at] : ((const uint32_t *)(const void *)control)[at];
        }
    NSUInteger at = 0;
    AXMBuffer *scratch = [_cb axmScratch:indices length:count * points * sizeof(uint32_t) offset:&at];
    free(indices);
    if (!scratch)
        return;
    axm_cmd_bind_index_buffer(c, scratch->_b.buf, at, VK_INDEX_TYPE_UINT32);
    axm_cmd_draw_indexed(c, (uint32_t)(count * points), (uint32_t)instances, 0, 0, (uint32_t)base);
}

- (void)drawPatches:(NSUInteger)points patchStart:(NSUInteger)start patchCount:(NSUInteger)count patchIndexBuffer:(id<MTLBuffer>)patchBuffer
    patchIndexBufferOffset:(NSUInteger)patchOffset instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base
{
    [self axmPatches:points start:start count:count patches:patchBuffer patchesOffset:patchOffset control:nil controlOffset:0
           instances:instances base:base];
}
- (void)drawIndexedPatches:(NSUInteger)points patchStart:(NSUInteger)start patchCount:(NSUInteger)count patchIndexBuffer:(id<MTLBuffer>)patchBuffer
    patchIndexBufferOffset:(NSUInteger)patchOffset controlPointIndexBuffer:(id<MTLBuffer>)controlBuffer
    controlPointIndexBufferOffset:(NSUInteger)controlOffset instanceCount:(NSUInteger)instances baseInstance:(NSUInteger)base
{
    if (!controlBuffer) {
        axm_error_once("draw of indexed patches: no control point index buffer");
        return;
    }
    [self axmPatches:points start:start count:count patches:patchBuffer patchesOffset:patchOffset control:controlBuffer
       controlOffset:controlOffset instances:instances base:base];
}
/* (the two with their arguments in a buffer: the patches' count would have to be made a count of control points on
 * the card first; not in this driver) */
- (void)drawPatches:(NSUInteger)points patchIndexBuffer:(id<MTLBuffer>)patchBuffer patchIndexBufferOffset:(NSUInteger)patchOffset
     indirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset
{
    axm_error_once("draw of patches with its arguments in a buffer: not in this driver; nothing is drawn");
}
- (void)drawIndexedPatches:(NSUInteger)points patchIndexBuffer:(id<MTLBuffer>)patchBuffer patchIndexBufferOffset:(NSUInteger)patchOffset
    controlPointIndexBuffer:(id<MTLBuffer>)controlBuffer controlPointIndexBufferOffset:(NSUInteger)controlOffset
             indirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset
{
    axm_error_once("draw of indexed patches with its arguments in a buffer: not in this driver; nothing is drawn");
}
@end

/* --- the compute encoder --------------------------------------------------------------------------------------- */

@implementation AXMComputeEncoder {
    NSString *_label;
}
- (id<MTLDevice>)device { return _cb.device; }
- (id<MTLCommandBuffer>)commandBuffer { return _cb; }      /* (not public: of Metal's base class of every encoder) */
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (void)pushDebugGroup:(NSString *)string { }
- (void)popDebugGroup { }
- (void)insertDebugSignpost:(NSString *)string { }
- (MTLDispatchType)dispatchType { return MTLDispatchTypeSerial; }

- (void)endEncoding
{
    if (_ended)
        return;
    _ended = true;
    if (_cb->_encoder == self)
        _cb->_encoder = nil;
}

- (void)setComputePipelineState:(id<MTLComputePipelineState>)state
{
    if (_ended || ![(id)state isKindOfClass:[AXMComputePipelineState class]])
        return;
    if (_state != state) {
        _rebind = true;
        _program = nil;
    }
    _state = (AXMComputePipelineState *)state;
    [_cb hold:state];
}

- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (!_ended)
        slots_buffer(_cb, &_slots, buffer, offset, index);
}
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)structure atBufferIndex:(NSUInteger)index
{
    if (!_ended)
        slots_accel(_cb, &_slots, structure, index);
}
/* (a function table is a buffer of the driver's own, bound where the kernel names its table: AXMFunctions.m) */
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)table atBufferIndex:(NSUInteger)index
{
    AXMVisibleFunctionTable *t = (AXMVisibleFunctionTable *)table;

    if (_ended || (t && ![t isKindOfClass:[AXMVisibleFunctionTable class]]))
        return;
    [_cb hold:t];
    slots_buffer(_cb, &_slots, t ? t->_buffer : nil, 0, index);
}
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __unsafe_unretained [])tables withBufferRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setVisibleFunctionTable:tables[i] atBufferIndex:range.location + i];
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index
{
    if (!_ended)
        slots_offset(&_slots, offset, index);
}
- (void)setBuffers:(const id<MTLBuffer> __unsafe_unretained [])buffers offsets:(const NSUInteger [])offsets withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)index
{
    [self setBuffer:buffer offset:offset atIndex:index];
}
- (void)setBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (!_ended)
        slots_bytes(_cb, &_slots, bytes, length, index);
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index { if (!_ended) slots_texture(_cb, &_slots, texture, index); }
- (void)setTextures:(const id<MTLTexture> __unsafe_unretained [])textures withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index { if (!_ended) slots_sampler(_cb, &_slots, sampler, index); }
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)index
{
    [self setSamplerState:axm_clamped(sampler, lodMin, lodMax) atIndex:index];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __unsafe_unretained [])samplers lodMinClamps:(const float [])lodMins
            lodMaxClamps:(const float [])lodMaxs withRange:(NSRange)range
{
    for (NSUInteger i = 0; i < range.length; i++)
        [self setSamplerState:axm_clamped(samplers[i], lodMins[i], lodMaxs[i]) atIndex:range.location + i];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)index
{
    if (!_ended && index < AXM_SLOTS_BUFFER)
        _memory[index] = (uint32_t)MIN(length, UINT32_MAX);
}
/* The entries of an indirect command buffer of dispatches, each encoded as the dispatch it is (AXMIndirect.m);
 * the encoder's own pipeline state and buffers are what they were afterwards. */
- (void)axmExecute:(AXMIndirectCommandBuffer *)icb from:(NSUInteger)first count:(NSUInteger)count
{
    if (_ended || ![icb isKindOfClass:[AXMIndirectCommandBuffer class]] || icb->_render)
        return;
    AXMComputePipelineState *state = _state;
    AXMBuffer * __strong kb[AXM_SLOTS_BUFFER];
    uint64_t ko[AXM_SLOTS_BUFFER];
    uint32_t touched = 0, memory[AXM_SLOTS_BUFFER];

    for (unsigned i = 0; i < AXM_SLOTS_BUFFER; i++)
        kb[i] = _slots.buffer[i], ko[i] = _slots.offset[i], memory[i] = _memory[i];
    [_cb hold:icb];
    for (NSUInteger n = first; n < first + count; n++) {
        AXMIndirectCommand *c = [icb axmCommandAtIndex:n];

        if (!c)
            break;
        @synchronized(c) {
            if (c->_kind != AXM_ICB_GROUPS && c->_kind != AXM_ICB_THREADS)
                continue;
            if (!icb->_inheritState) {
                if (!c->_computeState)
                    continue;
                [self setComputePipelineState:c->_computeState];
            }
            if (!icb->_inheritBuffers)
                for (NSNumber *slot in c->_kernelBuffers) {
                    NSArray *b = c->_kernelBuffers[slot];

                    [self setBuffer:b[0] == [NSNull null] ? nil : b[0] offset:[b[1] unsignedIntegerValue] atIndex:slot.unsignedIntegerValue];
                    if (slot.unsignedIntegerValue < AXM_SLOTS_BUFFER)
                        touched |= 1u << slot.unsignedIntegerValue;
                }
            for (NSNumber *index in c->_memory)
                [self setThreadgroupMemoryLength:c->_memory[index].unsignedIntegerValue atIndex:index.unsignedIntegerValue];
            if (c->_hasStageIn)
                [self setStageInRegion:c->_stageIn];
            if (c->_kind == AXM_ICB_GROUPS)
                [self dispatchThreadgroups:c->_grid threadsPerThreadgroup:c->_perGroup];
            else
                [self dispatchThreads:c->_grid threadsPerThreadgroup:c->_perGroup];
        }
    }
    if (!icb->_inheritState && state && _state != state)
        [self setComputePipelineState:state];
    for (unsigned i = 0; i < AXM_SLOTS_BUFFER; i++) {
        if (touched & (1u << i))
            [self setBuffer:kb[i] offset:ko[i] atIndex:i];
        _memory[i] = memory[i];
    }
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range
{
    [self axmExecute:(AXMIndirectCommandBuffer *)buffer from:range.location count:range.length];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer indirectBuffer:(id<MTLBuffer>)indirect
           indirectBufferOffset:(NSUInteger)offset
{
    const MTLIndirectCommandBufferExecutionRange *r = axm_icb_range(indirect, offset);

    if (r)
        [self axmExecute:(AXMIndirectCommandBuffer *)buffer from:r->location count:r->length];
}
/* A kernel's stage input is read at the thread's place in the grid (the translator's kernels do): a region that
 * begins at the grid's origin says nothing more; one that begins elsewhere is not in this driver. */
- (void)setStageInRegion:(MTLRegion)region
{
    if (region.origin.x || region.origin.y || region.origin.z)
        axm_error_once("setStageInRegion: a region that does not begin at the grid's origin is not in this driver yet");
}
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage { uses(_cb, resource, usage); }
- (void)useResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count usage:(MTLResourceUsage)usage
{
    for (NSUInteger i = 0; i < count; i++)
        uses(_cb, resources[i], usage);
}
- (void)useHeap:(id<MTLHeap>)heap { [_cb hold:heap]; }
- (void)useHeaps:(const id<MTLHeap> __unsafe_unretained [])heaps count:(NSUInteger)count
{
    for (NSUInteger i = 0; i < count; i++)
        [_cb hold:heaps[i]];
}
- (void)updateFence:(id<MTLFence>)fence { }
- (void)waitForFence:(id<MTLFence>)fence { }
- (void)memoryBarrierWithScope:(MTLBarrierScope)scope { }
- (void)memoryBarrierWithResources:(const id<MTLResource> __unsafe_unretained [])resources count:(NSUInteger)count { }

/* The pipeline for a group size and the kernel's arguments are bound; what earlier dispatches wrote is visible.
 * by_buffer: the module that reads where the dispatch lies from _slots.dispatch (a dispatch whose size is in a buffer). */
- (bool)axmReady:(const uint32_t *)local byBuffer:(bool)by_buffer
{
    struct axm_cmd *c = &_cb->_c;
    struct axm_module_key key;

    if (_ended || !_state) {
        axm_error_once("dispatch: %s", _ended ? "the encoder has ended" : "no compute pipeline state is set");
        return false;
    }
    if (_state->_broken)
        return false;
    /* what the module depends on: threadgroup memory (only of what the kernel has as such), samplers with
     * coordinates in pixels (only in slots the kernel reads), and where it reads the place of a dispatch */
    key = _state->_base;
    const uint32_t memory = _state->_plain->_m->_refl->threadgroup_buffers, pixel = _slots.pixel & _state->_fn->_samplerSlots;
    for (uint32_t i = 0; i < AXM_SLOTS_BUFFER; i++)
        if (memory & (1u << i))
            key.memory[i] = _memory[i];
    for (uint32_t i = 0; i < AXM_SLOTS_SAMPLER; i++)
        if (pixel & (1u << i))
            key.sampler[i] = _slots.sampler[i]->_pixel;
    key.by_buffer = by_buffer;
    if (!_program || memcmp(&key, &_key, sizeof(key))) {
        AXMKernelProgram *program = [_state programFor:&key];

        if (!program)
            return false;
        if (program != _program)
            _rebind = true;
        _program = program;
        _key = key;
    }
    const VkPipeline pipeline = [_state pipelineOf:_program localSize:local];
    if (!pipeline)
        return false;
    axm_cmd_barrier(c);
    if (pipeline != _bound) {
        axm_cmd_bind_pipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        _bound = pipeline;
    }
    if (!axm_stage_bind(_cb, VK_PIPELINE_BIND_POINT_COMPUTE, _program->_layout, 0, _state->_fn, _program->_m, &_slots, &_set, _rebind))
        return false;
    if (_rebind && _program->_heap) {
        const VkDescriptorSet heap = axm_heap_set();

        axm_cmd_bind_sets(c, VK_PIPELINE_BIND_POINT_COMPUTE, _program->_layout, AXM_HEAP_SET, 1, &heap);
    }
    _slots.dirty = false;
    _slots.bufDirty = _slots.offDirty = 0;
    _rebind = false;
    return true;
}

/* A grid of threads in groups of `local`: the whole groups in one dispatch, the remainders in dispatches of
 * smaller groups (axm_dispatch_plan), each told where it lies in the grid. */
- (void)axmDispatch:(const uint32_t *)threads local:(const uint32_t *)local
{
    struct axm_dispatch_region regions[8];
    const unsigned int n = axm_dispatch_plan(threads, local, regions);

    axm_trace("dispatch of %u x %u x %u threads in groups of %u x %u x %u (%s)", threads[0], threads[1], threads[2], local[0], local[1], local[2],
              _state && _state->_fn ? _state->_fn->_name.UTF8String : "-");
    for (unsigned int i = 0; i < n; i++) {
        uint32_t words[12];

        if (![self axmReady:regions[i].local byBuffer:false])
            return;
        if (_program->_placed) {
            axm_dispatch_words(threads, local, &regions[i], words);
            axm_cmd_push_constants(&_cb->_c, _program->_layout, VK_SHADER_STAGE_COMPUTE_BIT, _program->_m->_refl->push_offset,
                                   sizeof(words), words);
        }
        axm_cmd_dispatch(&_cb->_c, regions[i].groups[0], regions[i].groups[1], regions[i].groups[2]);
    }
}

static bool axm_size3(MTLSize s, uint32_t out[3])
{
    if (s.width > UINT32_MAX || s.height > UINT32_MAX || s.depth > UINT32_MAX)
        return false;
    out[0] = (uint32_t)s.width;
    out[1] = (uint32_t)s.height;
    out[2] = (uint32_t)s.depth;
    return true;
}

- (void)dispatchThreadgroups:(MTLSize)groups threadsPerThreadgroup:(MTLSize)perGroup
{
    uint32_t g[3], local[3], threads[3];

    if (!axm_size3(groups, g) || !axm_size3(perGroup, local))
        return;
    for (int d = 0; d < 3; d++) {
        if ((uint64_t)g[d] * local[d] > UINT32_MAX)
            return;
        threads[d] = g[d] * local[d];
    }
    [self axmDispatch:threads local:local];
}

- (void)dispatchThreads:(MTLSize)threadsPerGrid threadsPerThreadgroup:(MTLSize)perGroup
{
    uint32_t threads[3], local[3];

    if (axm_size3(threadsPerGrid, threads) && axm_size3(perGroup, local))
        [self axmDispatch:threads local:local];
}

/*
 * The number of groups in a buffer. The card reads the three counts when it runs the dispatch, and they may be
 * what an earlier pass of the same command buffer wrote there. A kernel that asks how large the grid is
 * (threads_per_grid, threadgroups_per_grid) must be told from the same counts: a small kernel of the driver's own
 * (shaders/dispatch_words.comp) reads them just before the dispatch and writes the 12 words a kernel of the
 * translator's reads into a buffer of this command buffer, and the kernel is dispatched in the form that reads
 * its words from that buffer and not from push constants (axm_spv_push_to_uniform).
 */
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirect indirectBufferOffset:(NSUInteger)offset
                         threadsPerThreadgroup:(MTLSize)perGroup
{
    AXMBuffer *b = (AXMBuffer *)indirect;
    struct axm_cmd *c = &_cb->_c;
    uint32_t local[3];

    if (_ended || !_state || ![b isKindOfClass:[AXMBuffer class]] || offset + 12 > b->_b.size || (offset & 3) || !axm_size3(perGroup, local)) {
        axm_error_once("dispatchThreadgroupsWithIndirectBuffer: no pipeline state, or a buffer, an offset or a threadgroup size that cannot be");
        return;
    }
    [_cb hold:b];
    if (_state->_plain->_placed) {
        static const uint8_t nothing[256];
        const uint32_t at_block = _state->_plain->_m->_refl->push_offset;
        VkPipeline pipeline;
        VkPipelineLayout layout;
        VkDescriptorSetLayout set_layout;
        NSUInteger at = 0;
        AXMBuffer *words = at_block <= sizeof(nothing) - 48 ? [_cb axmScratch:nothing length:at_block + 48 offset:&at] : nil;

        if (!words || ![_state->_dev axmDispatchWords:&pipeline layout:&layout setLayout:&set_layout]) {
            axm_error_once("dispatchThreadgroupsWithIndirectBuffer: the driver's own kernel for the size of the grid could not be made");
            return;
        }
        const VkDescriptorSet set = axm_cmd_alloc_set(c, set_layout);
        if (!set)
            return;
        const VkDescriptorBufferInfo counts = { b->_b.buf, 0, VK_WHOLE_SIZE }, out = { words->_b.buf, 0, VK_WHOLE_SIZE };
        const VkWriteDescriptorSet writes[2] = {
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
              .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &counts },
            { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1,
              .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &out },
        };
        const uint32_t params[5] = { local[0], local[1], local[2], (uint32_t)(offset / 4), (uint32_t)((at + at_block) / 4) };

        axm_update_sets(2, writes);
        axm_cmd_barrier(c);
        axm_cmd_bind_pipeline(c, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        axm_cmd_bind_sets(c, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set);
        axm_cmd_push_constants(c, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), params);
        axm_cmd_dispatch(c, 1, 1, 1);
        /* (the program's kernel and its set are to be bound again) */
        _bound = VK_NULL_HANDLE;
        _rebind = true;
        _slots.dispatch = words;
        _slots.dispatch_offset = at;
        _slots.dirty = true;            /* (the set holds where the dispatch's words are) */
        if (![self axmReady:local byBuffer:true])
            return;
    } else if (![self axmReady:local byBuffer:false]) {
        return;
    }
    axm_cmd_dispatch_indirect(c, b->_b.buf, offset);
}
@end

/* --- the blit encoder ------------------------------------------------------------------------------------------ */

@implementation AXMBlitEncoder {
    NSString *_label;
}
- (id<MTLDevice>)device { return _cb.device; }
- (id<MTLCommandBuffer>)commandBuffer { return _cb; }      /* (not public: of Metal's base class of every encoder) */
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

/* (a texture has no copy in system memory to bring up to date: getBytes reads the card's; a buffer's memory is the
 * card's own) */
- (void)synchronizeResource:(id<MTLResource>)resource { }
- (void)synchronizeTexture:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture { }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture { }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)texture slice:(NSUInteger)slice level:(NSUInteger)level { }
/* Indirect command buffers (AXMIndirect.m): the list is the processor's, so these do their work as they are encoded. */
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range
{
    if (!_ended && [(id)buffer isKindOfClass:[AXMIndirectCommandBuffer class]])
        [buffer resetWithRange:range];
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)range
                      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)index
{
    AXMIndirectCommandBuffer *from = (AXMIndirectCommandBuffer *)source, *to = (AXMIndirectCommandBuffer *)destination;

    if (_ended || ![from isKindOfClass:[AXMIndirectCommandBuffer class]] || ![to isKindOfClass:[AXMIndirectCommandBuffer class]] ||
        from->_render != to->_render)
        return;
    for (NSUInteger i = 0; i < range.length; i++) {
        AXMIndirectCommand *a = [from axmCommandAtIndex:range.location + i], *b = [to axmCommandAtIndex:index + i];

        if (!a || !b)
            break;
        if (a != b)
            [a axmCopyTo:b];
    }
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range { }
- (void)updateFence:(id<MTLFence>)fence { }
- (void)waitForFence:(id<MTLFence>)fence { }

/* The part of a texture a copy with a buffer is about, and the buffer's layout for it. */
- (bool)axmCopy:(VkBufferImageCopy *)copy of:(AXMTexture *)t buffer:(AXMBuffer *)b slice:(NSUInteger)slice level:(NSUInteger)level
         origin:(MTLOrigin)origin size:(MTLSize)size offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow
  bytesPerImage:(NSUInteger)bytesPerImage options:(MTLBlitOption)options
{
    const MTLRegion region = { origin, size };
    const int aspect = (options & MTLBlitOptionStencilFromDepthStencil) ? AXM_ASPECT_STENCIL :
                       (options & MTLBlitOptionDepthFromDepthStencil) ? AXM_ASPECT_DEPTH : AXM_ASPECT_ALL;
    struct axm_copy_layout lay;

    if (_ended || ![t isKindOfClass:[AXMTexture class]] || ![b isKindOfClass:[AXMBuffer class]] ||
        ![t axmRegionOk:region level:level slice:slice] ||
        !axm_copy_layout(t->_f, aspect, size.width, size.height, size.depth, bytesPerRow, bytesPerImage, &lay) ||
        offset > b->_b.size || lay.bytes > b->_b.size - offset)
        return false;
    memset(copy, 0, sizeof(*copy));
    copy->bufferOffset = offset;
    copy->bufferRowLength = lay.row_pixels;
    copy->bufferImageHeight = lay.image_rows;
    copy->imageSubresource.aspectMask = aspect == AXM_ASPECT_STENCIL ? VK_IMAGE_ASPECT_STENCIL_BIT :
                                        aspect == AXM_ASPECT_DEPTH ? VK_IMAGE_ASPECT_DEPTH_BIT : t->_viewAspects;
    copy->imageSubresource.mipLevel = t->_baseLevel + (uint32_t)level;
    copy->imageSubresource.baseArrayLayer = t->_baseLayer + (uint32_t)slice;
    copy->imageSubresource.layerCount = 1;
    copy->imageOffset = (VkOffset3D){ (int32_t)origin.x, (int32_t)origin.y, (int32_t)origin.z };
    copy->imageExtent = (VkExtent3D){ (uint32_t)size.width, (uint32_t)size.height, (uint32_t)size.depth };
    [_cb hold:t];
    [_cb hold:b];
    axm_cmd_barrier(&_cb->_c);
    return true;
}

/* (a texture on a buffer's memory: brought in step before it is read, and noted as written) */
static void blit_reads(AXMCommandBuffer *cb, AXMTexture *t) { [cb axmIn:t]; }
static void blit_writes(AXMCommandBuffer *cb, AXMTexture *t)
{
    [cb axmIn:t];
    [cb axmWrites:t];
}

- (void)copyFromTexture:(id<MTLTexture>)texture sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)buffer
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)bytesPerRow
 destinationBytesPerImage:(NSUInteger)bytesPerImage options:(MTLBlitOption)options
{
    VkBufferImageCopy copy;

    axm_trace("copy of texture %p (level %lu, slice %lu, %lu x %lu at %lu, %lu) to a buffer", texture, (unsigned long)level, (unsigned long)slice,
              (unsigned long)size.width, (unsigned long)size.height, (unsigned long)origin.x, (unsigned long)origin.y);

    if (![self axmCopy:&copy of:(AXMTexture *)texture buffer:(AXMBuffer *)buffer slice:slice level:level origin:origin size:size
                offset:offset bytesPerRow:bytesPerRow bytesPerImage:bytesPerImage options:options]) {
        axm_error_once("copyFromTexture:toBuffer: a region, a row or image length, an offset or a part of the format that does not fit");
        return;
    }
    blit_reads(_cb, (AXMTexture *)texture);
    axm_cmd_copy_image_to_buffer(&_cb->_c, ((AXMTexture *)texture)->_img, ((AXMBuffer *)buffer)->_b.buf, &copy);
}

- (void)copyFromTexture:(id<MTLTexture>)texture sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size toBuffer:(id<MTLBuffer>)buffer
      destinationOffset:(NSUInteger)offset destinationBytesPerRow:(NSUInteger)bytesPerRow
 destinationBytesPerImage:(NSUInteger)bytesPerImage
{
    [self copyFromTexture:texture sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size toBuffer:buffer
        destinationOffset:offset destinationBytesPerRow:bytesPerRow destinationBytesPerImage:bytesPerImage options:MTLBlitOptionNone];
}

- (void)copyFromBuffer:(id<MTLBuffer>)buffer sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)bytesPerRow
   sourceBytesPerImage:(NSUInteger)bytesPerImage sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)texture
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
               options:(MTLBlitOption)options
{
    VkBufferImageCopy copy;

    if (![self axmCopy:&copy of:(AXMTexture *)texture buffer:(AXMBuffer *)buffer slice:slice level:level origin:origin size:size
                offset:offset bytesPerRow:bytesPerRow bytesPerImage:bytesPerImage options:options]) {
        axm_error_once("copyFromBuffer:toTexture: a region, a row or image length, an offset or a part of the format that does not fit");
        return;
    }
    blit_writes(_cb, (AXMTexture *)texture);
    axm_cmd_copy_buffer_to_image(&_cb->_c, ((AXMBuffer *)buffer)->_b.buf, ((AXMTexture *)texture)->_img, &copy);
}

- (void)copyFromBuffer:(id<MTLBuffer>)buffer sourceOffset:(NSUInteger)offset sourceBytesPerRow:(NSUInteger)bytesPerRow
   sourceBytesPerImage:(NSUInteger)bytesPerImage sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)texture
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level destinationOrigin:(MTLOrigin)origin
{
    [self copyFromBuffer:buffer sourceOffset:offset sourceBytesPerRow:bytesPerRow sourceBytesPerImage:bytesPerImage sourceSize:size
               toTexture:texture destinationSlice:slice destinationLevel:level destinationOrigin:origin options:MTLBlitOptionNone];
}

- (void)copyFromBuffer:(id<MTLBuffer>)source sourceOffset:(NSUInteger)sourceOffset toBuffer:(id<MTLBuffer>)destination
     destinationOffset:(NSUInteger)destinationOffset size:(NSUInteger)size
{
    AXMBuffer *s = (AXMBuffer *)source, *d = (AXMBuffer *)destination;

    if (_ended || ![s isKindOfClass:[AXMBuffer class]] || ![d isKindOfClass:[AXMBuffer class]] || !size ||
        sourceOffset > s->_b.size || size > s->_b.size - sourceOffset || destinationOffset > d->_b.size ||
        size > d->_b.size - destinationOffset) {
        axm_error_once("copyFromBuffer:toBuffer: a range that does not fit");
        return;
    }
    [_cb hold:s];
    [_cb hold:d];
    axm_cmd_barrier(&_cb->_c);
    axm_cmd_copy_buffer(&_cb->_c, s->_b.buf, sourceOffset, d->_b.buf, destinationOffset, size);
}

/* Vulkan fills whole words; the bytes before the first and after the last are copied from a few bytes of the value. */
- (void)fillBuffer:(id<MTLBuffer>)buffer range:(NSRange)range value:(uint8_t)value
{
    AXMBuffer *b = (AXMBuffer *)buffer;
    const uint8_t few[8] = { value, value, value, value, value, value, value, value };

    if (_ended || ![b isKindOfClass:[AXMBuffer class]] || !range.length || range.location > b->_b.size ||
        range.length > b->_b.size - range.location) {
        axm_error_once("fillBuffer: a range that does not fit");
        return;
    }
    const NSUInteger end = range.location + range.length;
    const NSUInteger first = MIN((range.location + 3) & ~(NSUInteger)3, end), last = MAX(end & ~(NSUInteger)3, first);
    NSUInteger at = 0;
    AXMBuffer *scratch = first > range.location || end > last ? [_cb axmScratch:few length:sizeof(few) offset:&at] : nil;

    [_cb hold:b];
    axm_cmd_barrier(&_cb->_c);
    if (last > first)
        axm_cmd_fill_buffer(&_cb->_c, b->_b.buf, first, last - first, value * 0x01010101u);
    if (scratch && first > range.location)
        axm_cmd_copy_buffer(&_cb->_c, scratch->_b.buf, at, b->_b.buf, range.location, first - range.location);
    if (scratch && end > last)
        axm_cmd_copy_buffer(&_cb->_c, scratch->_b.buf, at, b->_b.buf, last, end - last);
}

/* One level of some slices, from one texture to another. */
- (void)axmCopyFrom:(AXMTexture *)s slice:(NSUInteger)sslice level:(NSUInteger)slevel origin:(MTLOrigin)so size:(MTLSize)size
                 to:(AXMTexture *)d slice:(NSUInteger)dslice level:(NSUInteger)dlevel origin:(MTLOrigin)dorigin slices:(NSUInteger)slices
{
    const VkImageCopy copy = {
        .srcSubresource = { s->_aspects, s->_baseLevel + (uint32_t)slevel, s->_baseLayer + (uint32_t)sslice, (uint32_t)slices },
        .srcOffset = { (int32_t)so.x, (int32_t)so.y, (int32_t)so.z },
        .dstSubresource = { d->_aspects, d->_baseLevel + (uint32_t)dlevel, d->_baseLayer + (uint32_t)dslice, (uint32_t)slices },
        .dstOffset = { (int32_t)dorigin.x, (int32_t)dorigin.y, (int32_t)dorigin.z },
        .extent = { (uint32_t)size.width, (uint32_t)size.height, (uint32_t)size.depth } };

    [_cb hold:s];
    [_cb hold:d];
    blit_reads(_cb, s);
    blit_writes(_cb, d);
    axm_cmd_barrier(&_cb->_c);
    axm_cmd_copy_image(&_cb->_c, s->_img, d->_img, &copy);
}

- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)sslice sourceLevel:(NSUInteger)slevel
           sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)destination
       destinationSlice:(NSUInteger)dslice destinationLevel:(NSUInteger)dlevel destinationOrigin:(MTLOrigin)dorigin
{
    AXMTexture *s = (AXMTexture *)source, *d = (AXMTexture *)destination;

    axm_trace("copy of texture %p (level %lu, slice %lu, %lu x %lu at %lu, %lu) to texture %p (level %lu, slice %lu, at %lu, %lu)", source,
              (unsigned long)slevel, (unsigned long)sslice, (unsigned long)size.width, (unsigned long)size.height, (unsigned long)so.x,
              (unsigned long)so.y, destination, (unsigned long)dlevel, (unsigned long)dslice, (unsigned long)dorigin.x, (unsigned long)dorigin.y);
    const MTLRegion sr = { so, size }, dr = { dorigin, size };

    if (_ended || ![s isKindOfClass:[AXMTexture class]] || ![d isKindOfClass:[AXMTexture class]] || s->_samples != d->_samples ||
        s->_aspects != d->_aspects || s->_f->bytes != d->_f->bytes || s->_f->block != d->_f->block ||
        slevel >= s->_levels || dlevel >= d->_levels || ![s axmRegionOkAnySamples:sr level:slevel slice:sslice] ||
        ![d axmRegionOkAnySamples:dr level:dlevel slice:dslice]) {
        axm_error_once("copyFromTexture:toTexture: regions, levels or slices that do not fit, or two formats a copy cannot be between");
        return;
    }
    [self axmCopyFrom:s slice:sslice level:slevel origin:so size:size to:d slice:dslice level:dlevel origin:dorigin slices:1];
}

- (void)copyFromTexture:(id<MTLTexture>)source sourceSlice:(NSUInteger)sslice sourceLevel:(NSUInteger)slevel
              toTexture:(id<MTLTexture>)destination destinationSlice:(NSUInteger)dslice destinationLevel:(NSUInteger)dlevel
             sliceCount:(NSUInteger)slices levelCount:(NSUInteger)levels
{
    AXMTexture *s = (AXMTexture *)source, *d = (AXMTexture *)destination;

    if (_ended || ![s isKindOfClass:[AXMTexture class]] || ![d isKindOfClass:[AXMTexture class]] || s->_samples != d->_samples ||
        s->_aspects != d->_aspects || s->_f->bytes != d->_f->bytes || s->_f->block != d->_f->block || !slices || !levels ||
        slevel >= s->_levels || levels > s->_levels - slevel || dlevel >= d->_levels || levels > d->_levels - dlevel ||
        sslice >= s->_layers || slices > s->_layers - sslice || dslice >= d->_layers || slices > d->_layers - dslice) {
        axm_error_once("copyFromTexture:toTexture: levels or slices the textures have not, or two formats a copy cannot be between");
        return;
    }
    for (NSUInteger l = 0; l < levels; l++) {
        const MTLSize size = MTLSizeMake(MIN(axm_mip_size(s->_width, (uint32_t)(slevel + l)), axm_mip_size(d->_width, (uint32_t)(dlevel + l))),
                                         MIN(axm_mip_size(s->_height, (uint32_t)(slevel + l)), axm_mip_size(d->_height, (uint32_t)(dlevel + l))),
                                         MIN(axm_mip_size(s->_depth, (uint32_t)(slevel + l)), axm_mip_size(d->_depth, (uint32_t)(dlevel + l))));

        [self axmCopyFrom:s slice:sslice level:slevel + l origin:MTLOriginMake(0, 0, 0) size:size to:d slice:dslice level:dlevel + l
                   origin:MTLOriginMake(0, 0, 0) slices:slices];
    }
}

- (void)copyFromTexture:(id<MTLTexture>)source toTexture:(id<MTLTexture>)destination
{
    AXMTexture *s = (AXMTexture *)source, *d = (AXMTexture *)destination;

    NSUInteger slevel = 0, dlevel = 0;

    if (![s isKindOfClass:[AXMTexture class]] || ![d isKindOfClass:[AXMTexture class]])
        return;
    /* The two are laid level on level where they are the same size: a level of the larger one is the first level
     * of the smaller one (Metal's rule for this call). */
    while (slevel < s->_levels && (axm_mip_size(s->_width, (uint32_t)slevel) != d->_width ||
                                   axm_mip_size(s->_height, (uint32_t)slevel) != d->_height ||
                                   axm_mip_size(s->_depth, (uint32_t)slevel) != d->_depth))
        slevel++;
    if (slevel == s->_levels) {
        slevel = 0;
        while (dlevel < d->_levels && (axm_mip_size(d->_width, (uint32_t)dlevel) != s->_width ||
                                       axm_mip_size(d->_height, (uint32_t)dlevel) != s->_height ||
                                       axm_mip_size(d->_depth, (uint32_t)dlevel) != s->_depth))
            dlevel++;
        if (dlevel == d->_levels) {
            axm_error_once("copyFromTexture:toTexture: neither texture has a level of the other's size");
            return;
        }
    }
    [self copyFromTexture:source sourceSlice:0 sourceLevel:slevel toTexture:destination destinationSlice:0 destinationLevel:dlevel
               sliceCount:MIN(s->_layers, d->_layers) levelCount:MIN(s->_levels - slevel, d->_levels - dlevel)];
}

/* Each level from the one above it, halved with a linear filter: what the card's blit does. */
- (void)generateMipmapsForTexture:(id<MTLTexture>)texture
{
    AXMTexture *t = (AXMTexture *)texture;
    VkFormatProperties fp;

    if (_ended || ![t isKindOfClass:[AXMTexture class]] || t->_samples != 1)
        return;
    axm_vk_format((VkFormat)t->_f->vk, &fp);
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                      VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((fp.optimalTilingFeatures & need) != need || (t->_f->flags & (AXM_F_DEPTH | AXM_F_STENCIL | AXM_F_COMPRESSED))) {
        axm_error_once("generateMipmapsForTexture: the card cannot filter and draw into this pixel format (%s)", t->_f->name);
        return;
    }
    [_cb hold:t];
    for (uint32_t l = 1; l < t->_levels; l++) {
        const VkImageBlit blit = {
            .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, t->_baseLevel + l - 1, t->_baseLayer, t->_layers },
            .srcOffsets = { { 0, 0, 0 }, { (int32_t)axm_mip_size(t->_width, l - 1), (int32_t)axm_mip_size(t->_height, l - 1),
                                           (int32_t)axm_mip_size(t->_depth, l - 1) } },
            .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, t->_baseLevel + l, t->_baseLayer, t->_layers },
            .dstOffsets = { { 0, 0, 0 }, { (int32_t)axm_mip_size(t->_width, l), (int32_t)axm_mip_size(t->_height, l),
                                           (int32_t)axm_mip_size(t->_depth, l) } } };

        axm_cmd_barrier(&_cb->_c);     /* (the level read is the one just written) */
        axm_cmd_blit_image(&_cb->_c, t->_img, t->_img, &blit, VK_FILTER_LINEAR);
    }
}
@end
