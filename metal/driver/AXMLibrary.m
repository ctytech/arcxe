/* SPDX-License-Identifier: MIT */
/* Shaders (what this driver keeps beside Metal's function objects), render and compute pipeline states and what
 * they say of their arguments. See AXMDriver.h. */
#import "AXMDriver.h"

#include <stdatomic.h>
#import "axm_translate.h"
#import "axm_store.h"

#import <CommonCrypto/CommonDigest.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <pthread.h>

/* --- the translator's reflection ------------------------------------------------------------------------------ */

static uint8_t one_of(NSString *s, NSArray<NSString *> *names, uint8_t otherwise)
{
    const NSUInteger i = [s isKindOfClass:[NSString class]] ? [names indexOfObject:s] : NSNotFound;

    return i == NSNotFound ? otherwise : (uint8_t)i;
}

static uint32_t number(id v, uint32_t otherwise)
{
    return [v isKindOfClass:[NSNumber class]] ? [v unsignedIntValue] : otherwise;
}

static uint8_t address_mode(NSString *s)
{
    /* (the translator's names; a sampler a shader declares has no mirror-clamp-to-edge) */
    static const uint8_t modes[] = { AXM_ADDRESS_CLAMP_TO_ZERO, AXM_ADDRESS_CLAMP_TO_EDGE, AXM_ADDRESS_REPEAT,
                                     AXM_ADDRESS_MIRROR_REPEAT, AXM_ADDRESS_CLAMP_TO_BORDER };
    const uint8_t i = one_of(s, @[ @"ClampToZero", @"ClampToEdge", @"Repeat", @"MirroredRepeat", @"ClampToBorder" ], 1);

    return modes[i];
}

static bool sampler_state(NSDictionary *d, struct axm_sampler_state *s)
{
    static const uint8_t compares[] = { AXM_COMPARE_NEVER, AXM_COMPARE_LESS, AXM_COMPARE_LESS_EQUAL, AXM_COMPARE_GREATER,
                                        AXM_COMPARE_GREATER_EQUAL, AXM_COMPARE_EQUAL, AXM_COMPARE_NOT_EQUAL, AXM_COMPARE_ALWAYS,
                                        AXM_COMPARE_NEVER };

    memset(s, 0, sizeof(*s));
    if (![d isKindOfClass:[NSDictionary class]])
        return false;
    /* (a filter this driver does not know, bicubic, is refused with the function) */
    s->min_filter = one_of(d[@"min_filter"], @[ @"Nearest", @"Linear" ], 0xff);
    s->mag_filter = one_of(d[@"mag_filter"], @[ @"Nearest", @"Linear" ], 0xff);
    s->mip_filter = one_of(d[@"mip_filter"], @[ @"None", @"Nearest", @"Linear" ], 0xff);
    if (s->min_filter == 0xff || s->mag_filter == 0xff || s->mip_filter == 0xff)
        return false;
    s->address[0] = address_mode(d[@"address_mode_s"]);
    s->address[1] = address_mode(d[@"address_mode_t"]);
    s->address[2] = address_mode(d[@"address_mode_r"]);
    s->pixel_coordinates = [d[@"coordinates"] isEqual:@"Pixel"];
    const uint8_t c = one_of(d[@"compare_function"], @[ @"None", @"Less", @"LessEqual", @"Greater", @"GreaterEqual", @"Equal",
                                                        @"NotEqual", @"Always", @"Never" ], 0);
    s->compare = compares[c];
    s->compare_on = c != 0 && c != 8;
    s->border = one_of(d[@"border_color"], @[ @"TransparentBlack", @"OpaqueBlack", @"OpaqueWhite" ], 0);
    s->max_anisotropy = (uint16_t)MIN(number(d[@"max_anisotropy"], 1), 16u);
    s->lod_min = [d[@"lod_min_clamp"] isKindOfClass:[NSNumber class]] ? [d[@"lod_min_clamp"] floatValue] : 0.0f;
    s->lod_max = [d[@"lod_max_clamp"] isKindOfClass:[NSNumber class]] ? [d[@"lod_max_clamp"] floatValue] : 1000.0f;
    s->lod_bias = [d[@"lod_bias"] isKindOfClass:[NSNumber class]] ? [d[@"lod_bias"] floatValue] : 0.0f;
    return true;
}

int axm_reflection_parse(NSData *json, const uint32_t *stage_in, uint32_t stage_in_words, struct axm_reflection *out, char *err, size_t errlen)
{
    NSError *error = nil;
    NSDictionary *root = [NSJSONSerialization JSONObjectWithData:json options:0 error:&error];

    memset(out, 0, sizeof(*out));
    if (![root isKindOfClass:[NSDictionary class]] || ![root[@"bindings"] isKindOfClass:[NSArray class]]) {
        snprintf(err, errlen, "the translator's reflection is not what this driver reads");
        return -1;
    }
    for (NSDictionary *b in root[@"bindings"]) {
        if (![b isKindOfClass:[NSDictionary class]])
            continue;
        if (out->n == AXM_REFL_MAX) {
            snprintf(err, errlen, "the translator's reflection has more arguments than this driver takes");
            return -1;
        }
        NSString *kind = b[@"kind"];
        NSDictionary *d = b[@"descriptor"];

        /* (an attribute of a kernel's stage input whose layout is known is no argument of its own: the kernel
         * reads it from the layout's buffer, below) */
        if (stage_in_words && [kind isEqual:@"KernelStageInput"])
            continue;
        struct axm_refl_binding *r = &out->b[out->n++];

        r->metal_index = number(b[@"metal_index"], UINT32_MAX);
        if ([d isKindOfClass:[NSDictionary class]]) {
            r->described = true;
            r->set = number(d[@"set"], UINT32_MAX);
            r->binding = number(d[@"binding"], UINT32_MAX);
            r->count = number(d[@"count"], 0);
        }
        if ([kind isEqual:@"Buffer"])
            r->res = AXM_RES_BUFFER;
        else if ([kind isEqual:@"TextureArray"])        /* (several textures as one argument: read, or written) */
            r->res = [b[@"access"] isEqual:@"Storage"] ? AXM_RES_STORAGE_TEXTURE : AXM_RES_TEXTURE;
        else if ([kind isEqual:@"Texture"])
            r->res = AXM_RES_TEXTURE;
        else if ([kind isEqual:@"StorageImage"])
            r->res = AXM_RES_STORAGE_TEXTURE;
        else if ([kind isEqual:@"Sampler"])
            r->res = AXM_RES_SAMPLER;
        else if ([kind isEqual:@"StaticSampler"]) {
            if (!sampler_state(b[@"static_sampler"], &r->sampler)) {
                snprintf(err, errlen, "a sampler the shader declares has a state this driver does not have");
                return -1;
            }
            r->res = AXM_RES_STATIC_SAMPLER;
        } else if ([kind isEqual:@"ThreadgroupBuffer"] && r->metal_index < AXM_SLOTS_BUFFER) {
            out->threadgroup_buffers |= 1u << r->metal_index;
        } else if ([kind isEqual:@"EmbeddedArgBufferTexture"] || [kind isEqual:@"EmbeddedArgBufferSampler"]) {
            /* a member of an argument buffer that the translator may leave as a binding of the function's own set
             * (it says so for every member; the module has the binding only where it did): which buffer, and
             * where in it the member's eight bytes are */
            NSDictionary *source = b[@"embedded_source"];

            if ([source isKindOfClass:[NSDictionary class]]) {
                r->buffer_index = number(source[@"buffer_index"], UINT32_MAX);
                r->field_offset = number(source[@"field_offset"], UINT32_MAX);
                r->res = [kind isEqual:@"EmbeddedArgBufferSampler"] ? AXM_RES_EMBEDDED_SAMPLER :
                         [b[@"access"] isEqual:@"Sampled"] ? AXM_RES_EMBEDDED_TEXTURE : AXM_RES_EMBEDDED_STORAGE_TEXTURE;
            }
        } else if ([kind isEqual:@"BufferAddressTable"]) {
            r->res = AXM_RES_ADDRESS_TABLE;
        }
        /* (every other kind: AXM_RES_NONE, which is refused if the module really has it) */
    }
    /* the buffers a kernel's stage input is laid out in: the translator makes the kernel read them as buffers at
     * their own indices, and its reflection does not say so */
    if (stage_in_words > 1 && 1 + 4 * (size_t)stage_in[0] < stage_in_words) {
        const uint32_t *layouts = stage_in + 1 + 4 * stage_in[0];
        const uint32_t count = MIN(layouts[0], (uint32_t)((stage_in + stage_in_words - layouts - 1) / 4));

        for (uint32_t i = 0; i < count; i++) {
            const uint32_t index = layouts[1 + 4 * i];
            bool have = false;

            for (uint32_t k = 0; k < out->n; k++)
                have |= out->b[k].res == AXM_RES_BUFFER && out->b[k].described && out->b[k].set == 0 && out->b[k].binding == index;
            if (have || index >= AXM_SLOTS_BUFFER)
                continue;
            if (out->n == AXM_REFL_MAX) {
                snprintf(err, errlen, "the translator's reflection has more arguments than this driver takes");
                return -1;
            }
            struct axm_refl_binding *r = &out->b[out->n++];
            memset(r, 0, sizeof(*r));
            r->metal_index = index;
            r->described = true;
            r->set = 0;
            r->binding = index;
            r->count = 1;
            r->res = AXM_RES_BUFFER;
        }
    }
    /* what the function hands on or takes, each with the name Metal joins the two stages by */
    NSArray *varyings = root[@"varyings"];
    if ([varyings isKindOfClass:[NSArray class]]) {
        for (NSDictionary *v in varyings) {
            if (![v isKindOfClass:[NSDictionary class]])
                continue;
            if (out->nvaryings == AXM_VARYINGS_MAX) {
                snprintf(err, errlen, "the function has more varyings than this driver takes (%d)", AXM_VARYINGS_MAX);
                return -1;
            }
            NSString *name = v[@"user_semantic"];
            struct axm_varying *o = &out->varyings[out->nvaryings++];

            o->location = number(v[@"location"], UINT32_MAX);
            o->name = [name isKindOfClass:[NSString class]] && name.length ? axm_varying_name(name.UTF8String) : 0;
        }
    }
    id dispatch = root[@"kernel_dispatch"];
    if ([dispatch isEqual:@"Workgroups"]) {
        out->dispatch = AXM_DISPATCH_WORKGROUPS;
    } else if ([dispatch isKindOfClass:[NSDictionary class]]) {
        NSDictionary *dynamic = dispatch[@"ThreadsDynamic"];

        if ([dynamic isKindOfClass:[NSDictionary class]]) {
            out->dispatch = AXM_DISPATCH_THREADS_DYNAMIC;
            out->push_offset = number(dynamic[@"offset"], 0);
        } else {
            out->dispatch = AXM_DISPATCH_THREADS_FIXED;
        }
    }
    NSArray *local = root[@"local_size"];
    for (NSUInteger i = 0; i < 3; i++)
        out->local_size[i] = [local isKindOfClass:[NSArray class]] && local.count == 3 ? number(local[i], 0) : 0;
    return 0;
}

/* --- modules and shaders -------------------------------------------------------------------------------------- */

@implementation AXMModule
- (void)dealloc
{
    axm_set_layout_destroy(_layout);
    for (unsigned int i = 0; i < AXM_MAX_STATIC_SAMPLERS; i++)
        axm_sampler_destroy(_statics[i]);
    free(_info);
    free(_refl);
    free(_table);
}
@end

@implementation AXMShader {
    id _function;                       /* Metal's own object (not kept alive by this: it keeps this alive) */
    int _asks;                          /* whether it asks how many samples a pixel has: -1 not known yet */
    NSData *_bitcode;
    NSData *_text;                      /* the function's LLVM assembly, with its NUL: made when the first module is */
    NSData *_json;                      /* the translator's reflection of it */
    NSMutableDictionary<NSData *, id> *_modules;    /* by key: an AXMModule, or the reason there is none (NSString) */
}

static NSData *key_data(const struct axm_module_key *key)
{
    static const struct axm_module_key plain;

    return [NSData dataWithBytes:key ? key : &plain length:sizeof(plain)];
}

/* The states of the samplers a key names, as the translator takes them. */
- (NSString *)axmSamplersJSON:(const struct axm_module_key *)key
{
    NSMutableArray *parts = [NSMutableArray new];

    for (unsigned int i = 0; i < AXM_SLOTS_SAMPLER; i++) {
        NSString *state = key->sampler[i] ? [_dev axmPixelStateJSON:key->sampler[i]] : nil;

        if (state)
            [parts addObject:[NSString stringWithFormat:@"\"%u\":%@", i, state]];
    }
    return parts.count ? [NSString stringWithFormat:@"{\"samplers\":{%@},\"constants\":{}}", [parts componentsJoinedByString:@","]] : nil;
}

/* The function's LLVM assembly: made once, when it is first wanted. false with the reason. */
- (bool)axmText:(char *)err length:(size_t)errlen
{
    @synchronized(self) {
        if (_text)
            return true;
        char *text = axm_air_text(_bitcode.bytes, _bitcode.length, err, errlen);

        if (!text)
            return false;
        _text = [NSData dataWithBytesNoCopy:text length:strlen(text) + 1 freeWhenDone:YES];
        const char *dir = getenv("ARCXE_METAL_DUMP");
        if (dir && dir[0] && ![_name containsString:@"/"])
            [_text writeToFile:[NSString stringWithFormat:@"%s/%@.ll", dir, _name] atomically:NO];
        return true;
    }
}

/* (the call as Apple's compiler writes it: air.get_num_samples.i32, which no other name begins with)
 * What is read off the function's text is kept in the store too, so that a function whose translation is there
 * needs no text at all. */
- (bool)axmAsksSamples
{
    char err[256] = "";
    uint8_t key[AXM_STORE_KEY];
    NSData *facts = nil;

    if (_type != MTLFunctionTypeFragment)
        return false;
    @synchronized(self) {
        if (_asks >= 0)
            return _asks;
        const bool stored = axm_store_on();
        if (stored) {
            axm_store_key(key, AXM_STORE_FACTS, _bitcode, AXM_STAGE_FRAGMENT, NULL, false);
            if (axm_store_get(key, AXM_STORE_FACTS, &facts, NULL)) {
                _asks = (*(const uint8_t *)facts.bytes & 1) != 0;
                return _asks;
            }
        }
        if (![self axmText:err length:sizeof(err)])
            return false;               /* (not kept: the function does not translate either, and says so there) */
        _asks = strstr(_text.bytes, "@air.get_num_samples.") != NULL;
        if (stored) {
            const uint8_t flags = _asks ? 1 : 0;

            axm_store_put(key, AXM_STORE_FACTS, &flags, 1, NULL, 0);
        }
        return _asks;
    }
}

/*
 * A module of the function: translated, then what the module declares scanned, the reflection read, the table of
 * its set built from the two, and the set's layout and the shader's own samplers made. A fragment function's
 * arguments are moved to set 1 first: the vertex and the fragment function of a pipeline each have their own
 * buffer 0.
 */
- (AXMModule *)axmMake:(const struct axm_module_key *)key why:(NSString **)why
{
    static const VkDescriptorType types[] = {
        [AXM_RES_BUFFER] = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,           [AXM_RES_TEXTURE] = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        [AXM_RES_STORAGE_TEXTURE] = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,   [AXM_RES_SAMPLER] = VK_DESCRIPTOR_TYPE_SAMPLER,
        [AXM_RES_STATIC_SAMPLER] = VK_DESCRIPTOR_TYPE_SAMPLER,          [AXM_RES_DISPATCH] = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        [AXM_RES_ADDRESS_TABLE] = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,    [AXM_RES_EMBEDDED_TEXTURE] = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
        [AXM_RES_EMBEDDED_STORAGE_TEXTURE] = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, [AXM_RES_EMBEDDED_SAMPLER] = VK_DESCRIPTOR_TYPE_SAMPLER,
        [AXM_RES_TEXEL_BUFFER] = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER,
        [AXM_RES_STORAGE_TEXEL_BUFFER] = VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
    };
    static const uint32_t none[AXM_SLOTS_BUFFER];
    const int stage = _type == MTLFunctionTypeVertex ? AXM_STAGE_VERTEX : _type == MTLFunctionTypeFragment ? AXM_STAGE_FRAGMENT : AXM_STAGE_KERNEL;
    struct axm_xlate_options o = { 0 };
    struct axm_set_binding b[AXM_BIND_MAX];
    uint32_t *spirv = NULL;
    size_t bytes = 0, json_bytes = 0;
    char *json = NULL;
    char err[600] = "";
    AXMModule *m = [AXMModule new];

    NSString *samplers = key ? [self axmSamplersJSON:key] : nil;
    const bool staged = key && key->stage_in_words;
    NSData *reflection = nil;
    o.raster_samples = key ? key->samples : 0;
    if (staged) {
        o.stage_in = key->stage_in;
        o.stage_in_words = key->stage_in_words;
    }
    if (key && memcmp(key->memory, none, sizeof(none))) {
        o.threadgroup_lengths = key->memory;
        o.threadgroup_count = AXM_SLOTS_BUFFER;
    }
    o.samplers_json = samplers.UTF8String;
    /*
     * The translation: from the store on disk if it is there (axm_store.h: by a key over the bitcode, what is
     * asked of the translator for it and the two builds, and only an entry that passes every check), else by the
     * translator, and then kept. With ARCXE_METAL_DUMP the translator always runs: the dump is its output.
     */
    const bool wants_json = !(_json && !staged);
    const char *dump = getenv("ARCXE_METAL_DUMP");
    const bool stored = axm_store_on() && !(dump && dump[0]);
    uint8_t skey[AXM_STORE_KEY];
    NSData *kept = nil, *kept_json = nil;
    if (stored) {
        axm_store_key(skey, AXM_STORE_TRANSLATION, _bitcode, stage, &o, wants_json);
        if (axm_store_get(skey, AXM_STORE_TRANSLATION, &kept, &kept_json) && (!wants_json || kept_json.length)) {
            bytes = kept.length;
            if (!(spirv = malloc(bytes))) {
                *why = @"no memory";
                return nil;
            }
            memcpy(spirv, kept.bytes, bytes);
            if (wants_json) {
                json_bytes = kept_json.length;
                if (!(json = malloc(json_bytes + 1))) {
                    free(spirv);
                    *why = @"no memory";
                    return nil;
                }
                memcpy(json, kept_json.bytes, json_bytes);
                json[json_bytes] = 0;
            }
        } else {
            kept = nil;
        }
    }
    if (!kept) {
        if (![self axmText:err length:sizeof(err)]) {
            *why = [NSString stringWithFormat:@"function %@ was not translated: %s", _name, err];
            return nil;
        }
        axm_stat(AXM_STAT_TRANSLATED, 1);
        if (axm_xlate(_name.UTF8String, _text.bytes, stage, &o, &spirv, &bytes, wants_json ? &json : NULL, &json_bytes, err, sizeof(err))) {
            /* (with the dump: the text of a function that was refused is kept under a name of its own. A program
             * whose functions all have one name, which a browser's have, writes <name>.ll over and over) */
            if (dump && dump[0] && ![_name containsString:@"/"]) {
                static _Atomic unsigned refused;

                [_text writeToFile:[NSString stringWithFormat:@"%s/%@.refused-%u.ll", dump, _name, atomic_fetch_add(&refused, 1)]
                        atomically:NO];
            }
            *why = [NSString stringWithFormat:@"function %@ was not translated%s: %s", _name,
                    samplers ? " for a sampler with coordinates in pixels" : "", err];
            return nil;
        }
        if (stored)
            axm_store_put(skey, AXM_STORE_TRANSLATION, spirv, bytes, json, json ? json_bytes : 0);
    }
    if (json) {
        reflection = [NSData dataWithBytesNoCopy:json length:json_bytes freeWhenDone:YES];
        if (!_json)
            _json = reflection;
    } else {
        reflection = _json;
    }
    if (key && key->by_buffer) {
        size_t moved_bytes = 0;
        uint32_t *moved = axm_spv_push_to_uniform(spirv, bytes, 0, AXM_BINDING_DISPATCH, &moved_bytes);

        free(spirv);
        if (!moved) {
            *why = [NSString stringWithFormat:@"function %@: its module has no block of push constants to read from a buffer", _name];
            return nil;
        }
        spirv = moved;
        bytes = moved_bytes;
        m->_byBuffer = true;
    }
    /* an array of textures as one argument: its accesses are marked as differing from thread to thread */
    {
        size_t marked_bytes = 0;
        uint32_t *marked = axm_spv_nonuniform(spirv, bytes, &marked_bytes);

        if (marked) {
            free(spirv);
            spirv = marked;
            bytes = marked_bytes;
        } else if (marked_bytes) {
            free(spirv);
            *why = [NSString stringWithFormat:@"function %@: its module does not parse", _name];
            return nil;
        }
    }
    m->_spirv = [NSData dataWithBytesNoCopy:spirv length:bytes freeWhenDone:YES];
    m->_info = calloc(1, sizeof(*m->_info));
    m->_refl = calloc(1, sizeof(*m->_refl));
    m->_table = calloc(1, sizeof(*m->_table));
    if (!m->_info || !m->_refl || !m->_table) {
        *why = @"no memory";
        return nil;
    }
    if ((_set && axm_spv_move_set((uint32_t *)m->_spirv.bytes, bytes, 0, _set) < 0) ||
        axm_spv_scan(m->_spirv.bytes, bytes, m->_info, err, sizeof(err)) ||
        axm_reflection_parse(reflection, staged ? key->stage_in : NULL, staged ? key->stage_in_words : 0, m->_refl, err, sizeof(err)) ||
        axm_bind_build(m->_info, _set, m->_refl, m->_table, err, sizeof(err))) {
        *why = [NSString stringWithFormat:@"function %@ cannot be used by this driver: %s", _name, err[0] ? err : "its module does not parse"];
        return nil;
    }
    /* A post-tessellation vertex function ([[patch(quad, 4)]]): the translator makes a tessellation evaluation
     * stage of it, which wants two stages before it that this driver does not make yet (a vertex stage that hands
     * the control points on, a control stage that reads the factors). As a vertex stage it is nothing the card's
     * compiler should be handed. Refused here, by what the module says it is, and not left to a vertex descriptor
     * that happens to have a patch's step function. (2 is SPIR-V's TessellationEvaluation.) */
    if (_type == MTLFunctionTypeVertex && m->_info->model == 2) {
        *why = [NSString stringWithFormat:@"function %@ is a post-tessellation vertex function, and tessellation is not in this driver yet", _name];
        return nil;
    }
    /* a function that reads an argument buffer reaches textures and samplers through the heap of all of them */
    if (m->_table->heap && ![_dev axmHeapLayout]) {
        *why = [NSString stringWithFormat:@"function %@ reads textures or samplers of an argument buffer, and the card's driver has "
                "not what the heap of all textures needs", _name];
        return nil;
    }
    for (uint32_t i = 0; i < m->_table->nstatic; i++) {
        if (axm_make_sampler(&m->_table->statics[i], &m->_statics[i])) {
            *why = [NSString stringWithFormat:@"function %@: the card refused a sampler the shader declares", _name];
            return nil;
        }
    }
    for (uint32_t i = 0; i < m->_table->n; i++) {
        b[i].binding = m->_table->e[i].binding;
        b[i].type = types[m->_table->e[i].res];
        b[i].count = m->_table->e[i].count;
    }
    /*
     * The buffers whose offset is given when the set is bound: plain buffer arguments, each in a slot nothing else
     * of the set reads, the AXM_DYN_MAX of the lowest bindings. Not in a set with the table of addresses, which
     * holds every slot's offset itself; and not the buffer that members of an argument buffer are read from.
     */
    {
        const struct axm_bind_table *t = m->_table;
        uint32_t once = 0, twice = 0;

        memset(m->_dynOf, -1, sizeof(m->_dynOf));
        for (uint32_t i = 0; i < t->n; i++) {
            const struct axm_bind_entry *e = &t->e[i];
            const bool plain = e->res == AXM_RES_BUFFER;

            if (!plain && e->res != AXM_RES_EMBEDDED_TEXTURE && e->res != AXM_RES_EMBEDDED_STORAGE_TEXTURE && e->res != AXM_RES_EMBEDDED_SAMPLER)
                continue;
            if (e->slot >= AXM_SLOTS_BUFFER)
                continue;
            if (!plain || (once & (1u << e->slot)))
                twice |= 1u << e->slot;
            once |= 1u << e->slot;
        }
        m->_used = t->addresses ? ~0u : once;
        while (!t->addresses && m->_ndyn < AXM_DYN_MAX) {
            int next = -1;

            for (uint32_t i = 0; i < t->n; i++) {
                const struct axm_bind_entry *e = &t->e[i];

                if (e->res == AXM_RES_BUFFER && e->slot < AXM_SLOTS_BUFFER && !(twice & (1u << e->slot)) && m->_dynOf[i] < 0 &&
                    (next < 0 || e->binding < t->e[next].binding))
                    next = (int)i;
            }
            if (next < 0)
                break;
            m->_dynOf[next] = (int8_t)m->_ndyn;
            m->_dynSlot[m->_ndyn++] = t->e[next].slot;
            m->_dyn |= 1u << t->e[next].slot;
            b[next].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        }
    }
    const VkShaderStageFlags stages = _type == MTLFunctionTypeVertex ? VK_SHADER_STAGE_VERTEX_BIT :
                                      _type == MTLFunctionTypeFragment ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_COMPUTE_BIT;
    if (axm_set_layout_create(b, m->_table->n, stages, &m->_layout)) {
        *why = [NSString stringWithFormat:@"function %@: the card refused the layout of its arguments", _name];
        return nil;
    }
    return m;
}

- (AXMModule *)axmModuleFor:(const struct axm_module_key *)key why:(NSString **)why
{
    NSData *k = key_data(key);
    NSString *reason = nil;

    @synchronized(self) {
        id have = _modules[k];

        if (!have) {
            have = [self axmMake:key why:&reason] ?: (reason ?: @"no module");
            if (!_modules)
                _modules = [NSMutableDictionary new];
            _modules[k] = have;
            if ([have isKindOfClass:[NSString class]])
                axm_error("%s", [have UTF8String]);
            else if (!key || !memcmp(key->sampler, (const uint8_t[AXM_SLOTS_SAMPLER]){ 0 }, AXM_SLOTS_SAMPLER)) {
                /* a module made for no sampler with coordinates in pixels says which sampler slots the function reads */
                const struct axm_bind_table *t = ((AXMModule *)have)->_table;

                for (uint32_t i = 0; i < t->n; i++)
                    if (t->e[i].res == AXM_RES_SAMPLER)
                        _samplerSlots |= 1u << t->e[i].slot;
            }
        }
        if ([have isKindOfClass:[NSString class]]) {
            if (why)
                *why = have;
            return nil;
        }
        return have;
    }
}

/* (a linked shader's text is the link's, not its bitcode's: axm_linked_shader_of) */
- (void)axmSetText:(NSData *)text { _text = text; }
- (NSData *)axmBitcode { return _bitcode; }
- (const char *)axmTextOr:(char *)err length:(size_t)errlen { return [self axmText:err length:errlen] ? _text.bytes : NULL; }

- (instancetype)initWithDevice:(AXMDevice *)dev function:(id)function bitcode:(NSData *)bitcode
{
    if ((self = [super init])) {
        _dev = dev;
        _function = function;
        _bitcode = bitcode;
        _name = [[function name] copy] ?: @"(a function without a name)";
        _type = [(id<MTLFunction>)function functionType];
        _set = _type == MTLFunctionTypeFragment ? 1 : 0;
        _asks = -1;
    }
    return self;
}
@end

static char g_shader_key;

AXMShader *axm_shader_of(AXMDevice *dev, id function, NSString **why)
{
    AXMShader *s = function ? objc_getAssociatedObject(function, &g_shader_key) : nil;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH + 1];

    if (s)
        return s;
    if (![function respondsToSelector:@selector(bitcodeData)] || ![function respondsToSelector:@selector(functionType)] ||
        ![function respondsToSelector:@selector(name)]) {
        if (why)
            *why = [NSString stringWithFormat:@"an object of class %s is not a function of a Metal library", function ? object_getClassName(function) : "nil"];
        return nil;
    }
    /* (the bitcode comes as dispatch data, which is an NSData; a copy in one piece is what the reader wants) */
    id raw = [function bitcodeData];
    NSData *bitcode = [raw isKindOfClass:[NSData class]] ? [NSData dataWithData:raw] : nil;
    const MTLFunctionType type = [(id<MTLFunction>)function functionType];
    if (!bitcode.length || (type != MTLFunctionTypeVertex && type != MTLFunctionTypeFragment && type != MTLFunctionTypeKernel)) {
        if (why)
            *why = [NSString stringWithFormat:@"function %@ %s", [function name], bitcode.length ? "is of a kind that is not in this driver (not a "
                    "vertex, fragment or kernel function)" : "has no bitcode"];
        return nil;
    }
    /* Two function objects of one function (a library asked twice) share a shader: by what the bitcode is. */
    CC_SHA256(bitcode.bytes, (CC_LONG)bitcode.length, digest);
    digest[CC_SHA256_DIGEST_LENGTH] = (unsigned char)type;
    s = [dev axmShaderForHash:[NSData dataWithBytes:digest length:sizeof(digest)] make:^AXMShader *{
        return [[AXMShader alloc] initWithDevice:dev function:function bitcode:bitcode];
    }];
    objc_setAssociatedObject(function, &g_shader_key, s, OBJC_ASSOCIATION_RETAIN);
    return s;
}

/* --- a function that calls visible functions by name ---------------------------------------------------------- */

/* A global's name in LLVM assembly, where it stands as a whole name, made another. */
static NSString *axm_rename_global(NSString *text, NSString *from, NSString *to)
{
    NSMutableString *out = [NSMutableString stringWithCapacity:text.length + 64];
    NSString *needle = [@"@" stringByAppendingString:from];
    NSCharacterSet *more = [NSCharacterSet characterSetWithCharactersInString:
                            @"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._$-"];
    NSUInteger at = 0;

    while (at < text.length) {
        const NSRange found = [text rangeOfString:needle options:0 range:NSMakeRange(at, text.length - at)];

        if (found.location == NSNotFound)
            break;
        const NSUInteger end = NSMaxRange(found);
        [out appendString:[text substringWithRange:NSMakeRange(at, found.location - at)]];
        if (end < text.length && [more characterIsMember:[text characterAtIndex:end]])
            [out appendString:needle];
        else
            [out appendFormat:@"@%@", to];
        at = end;
    }
    [out appendString:[text substringFromIndex:at]];
    return out;
}

static bool axm_defines(NSString *module, NSString *symbol)
{
    NSString *call = [NSString stringWithFormat:@"@%@(", symbol];

    for (NSString *line in [module componentsSeparatedByString:@"\n"])
        if ([line hasPrefix:@"define "] && [line containsString:call])
            return true;
    return false;
}

/*
 * The shader of a function for a pipeline whose descriptor links functions to it (MTLLinkedFunctions: `functions`
 * and `privateFunctions`). A function that calls a [[visible]] function by name has a declaration where the
 * callee would be and a line of metadata that names it (air.visible_function_reference); SPIR-V has no call of
 * something that is linked later, and the translator refused such a function ("unsupported Metal visible function
 * reference"). SwiftUI's renderer draws its custom effects so: its fragment function `custom_effect_fragment`
 * calls `custom_fn`, and the pipeline links the effect (Calendar, Books and Freeform ask for
 * "custom_effect:distanceGradient_v1" when they start). Here the callee is known, so the two are made one
 * function before the translation (the translator's own link of the texts, nvmtl_link_visible), and the result is
 * a shader of its own: by the function's bitcode and that of every function linked into it.
 *
 * A function that refers to no visible function is its own shader whatever the descriptor links. One whose
 * reference none of the linked functions answers is refused with the name.
 */
AXMShader *axm_linked_shader_of(AXMDevice *dev, id function, MTLLinkedFunctions *linked, NSString **why)
{
    AXMShader *plain = axm_shader_of(dev, function, why);
    NSMutableArray *given = [NSMutableArray new];
    char err[512] = "";

    if (!plain || !linked)
        return plain;
    [given addObjectsFromArray:linked.functions ?: @[]];
    [given addObjectsFromArray:linked.privateFunctions ?: @[]];
    if (!given.count)
        return plain;
    const char *text = [plain axmTextOr:err length:sizeof(err)];
    if (!text) {
        if (why)
            *why = [NSString stringWithFormat:@"function %@ cannot be used by this driver: %s", plain->_name, err];
        return nil;
    }
    if (!strstr(text, "air.visible_function_reference"))
        return plain;
    char *refs = axm_xlate_visible_refs(text, err, sizeof(err));
    NSArray *symbols = refs ? [NSJSONSerialization JSONObjectWithData:[NSData dataWithBytesNoCopy:refs length:strlen(refs) freeWhenDone:YES]
                                                               options:0 error:NULL] : nil;
    if (![symbols isKindOfClass:[NSArray class]]) {
        if (why)
            *why = [NSString stringWithFormat:@"function %@ was not translated: its visible function references could not be read: %s",
                    plain->_name, err[0] ? err : "not a list"];
        return nil;
    }
    if (!symbols.count)
        return plain;
    /* which linked function answers which name: the one of that name; and where one name is asked and one function
     * given, that one (a function made under another name for the purpose) */
    NSMutableArray<NSString *> *names = [NSMutableArray new];
    NSMutableArray<NSData *> *bitcodes = [NSMutableArray new];
    for (id symbol in symbols) {
        id callee = nil;

        if (![symbol isKindOfClass:[NSString class]])
            continue;
        for (id f in given)
            if ([f respondsToSelector:@selector(name)] && [[f name] isEqualToString:symbol])
                callee = f;
        if (!callee && symbols.count == 1 && given.count == 1)
            callee = given[0];
        id raw = [callee respondsToSelector:@selector(bitcodeData)] ? [callee bitcodeData] : nil;
        NSData *bitcode = [raw isKindOfClass:[NSData class]] ? [NSData dataWithData:raw] : nil;
        if (!bitcode.length) {
            NSMutableArray *have = [NSMutableArray new];

            for (id f in given)
                [have addObject:[f respondsToSelector:@selector(name)] ? ([f name] ?: @"(no name)") : @"(not a function)"];
            if (why)
                *why = [NSString stringWithFormat:@"function %@ was not translated: it calls the visible function %@, which the "
                        "pipeline's linked functions (%@) do not give", plain->_name, symbol, [have componentsJoinedByString:@", "]];
            return nil;
        }
        [names addObject:[NSString stringWithFormat:@"%@\n%@", symbol, [callee name] ?: @""]];
        [bitcodes addObject:bitcode];
    }
    /* the shader of this function with these linked into it */
    NSMutableData *identity = [NSMutableData dataWithData:[plain axmBitcode]];
    for (NSUInteger i = 0; i < names.count; i++) {
        const uint64_t length = bitcodes[i].length;

        [identity appendData:[names[i] dataUsingEncoding:NSUTF8StringEncoding]];
        [identity appendBytes:&length length:sizeof(length)];
        [identity appendData:bitcodes[i]];
    }
    unsigned char digest[CC_SHA256_DIGEST_LENGTH + 2];
    CC_SHA256(identity.bytes, (CC_LONG)identity.length, digest);
    digest[CC_SHA256_DIGEST_LENGTH] = (unsigned char)plain->_type;
    digest[CC_SHA256_DIGEST_LENGTH + 1] = 'L';
    __block NSString *refused = nil;
    AXMShader *s = [dev axmShaderForHash:[NSData dataWithBytes:digest length:sizeof(digest)] make:^AXMShader *{
        const int stage = plain->_type == MTLFunctionTypeVertex ? AXM_STAGE_VERTEX :
                          plain->_type == MTLFunctionTypeFragment ? AXM_STAGE_FRAGMENT : AXM_STAGE_KERNEL;
        NSMutableArray<NSString *> *modules = [NSMutableArray new], *wanted = [NSMutableArray new];
        const char *csymbols[16], *cmodules[16];
        char e[512] = "";

        if (names.count > 16) {
            refused = @"it calls more than 16 visible functions";
            return nil;
        }
        for (NSUInteger i = 0; i < names.count; i++) {
            NSArray<NSString *> *pair = [names[i] componentsSeparatedByString:@"\n"];
            char *module = axm_air_text(bitcodes[i].bytes, bitcodes[i].length, e, sizeof(e));
            NSString *m = module ? [NSString stringWithUTF8String:module] : nil;

            free(module);
            if (!m) {
                refused = [NSString stringWithFormat:@"the linked function %@ cannot be read: %s", pair[1], e];
                return nil;
            }
            /* (a function linked under another name than the one the caller declares: the callee's own name is
             * the one its text defines) */
            if (!axm_defines(m, pair[0]) && pair[1].length && axm_defines(m, pair[1]))
                m = axm_rename_global(m, pair[1], pair[0]);
            [wanted addObject:pair[0]];
            [modules addObject:m];
            csymbols[i] = wanted[i].UTF8String;
            cmodules[i] = modules[i].UTF8String;
        }
        char *all = axm_xlate_link(text, stage, csymbols, cmodules, names.count, e, sizeof(e));
        if (!all) {
            refused = [NSString stringWithFormat:@"its visible functions (%@) were not linked: %s", [wanted componentsJoinedByString:@", "], e];
            return nil;
        }
        AXMShader *made = [[AXMShader alloc] initWithDevice:dev function:function bitcode:identity];
        [made axmSetText:[NSData dataWithBytesNoCopy:all length:strlen(all) + 1 freeWhenDone:YES]];
        const char *dir = getenv("ARCXE_METAL_DUMP");
        if (dir && dir[0] && ![made->_name containsString:@"/"])
            [[NSData dataWithBytes:all length:strlen(all)] writeToFile:[NSString stringWithFormat:@"%s/%@.linked.ll", dir, made->_name] atomically:NO];
        return made;
    }];
    if (!s && why)
        *why = [NSString stringWithFormat:@"function %@ was not translated: %@", plain->_name, refused ?: @"its visible functions were not linked"];
    return s;
}

/* --- what a pipeline says of its arguments -------------------------------------------------------------------- */

/*
 * Metal's library holds, for each function, an account of its arguments that Apple's compiler wrote: names, kinds,
 * indices, whether the function uses them, and the layout of what a buffer argument points to. Metal's own class
 * reads it (the objects are those a pipeline of Apple's device hands out), so what a program is told here is what
 * it is told there. Before a vertex function's own arguments Apple's device lists the buffers of the vertex
 * descriptor; those are made here (vertex_descriptor_buffers).
 */
id axm_function_reflection(AXMDevice *dev, id function)
{
    static char key;
    id r = function ? objc_getAssociatedObject(function, &key) : nil;
    Class cls = NSClassFromString(@"MTLFunctionReflectionInternal");

    if (r)
        return r;
    if (!cls || ![cls instancesRespondToSelector:@selector(initWithDevice:libReflectionData:functionType:)] ||
        ![cls instancesRespondToSelector:@selector(bindings)] || ![function respondsToSelector:@selector(reflectionData)])
        return nil;
    id data = [function reflectionData];
    if (!data)
        return nil;
    r = [[cls alloc] initWithDevice:dev libReflectionData:data functionType:[(id<MTLFunction>)function functionType]];
    if (r)
        objc_setAssociatedObject(function, &key, r, OBJC_ASSOCIATION_RETAIN);
    return r;
}

static NSArray *reflected(AXMDevice *dev, id function, bool bindings)
{
    id r = axm_function_reflection(dev, function);
    NSArray *list = bindings ? (NSArray *)[r bindings] : (NSArray *)[r arguments];

    return [list isKindOfClass:[NSArray class]] ? list : @[];
}

/*
 * The buffers of a vertex descriptor as a render pipeline's reflection lists them, read from Apple's own device
 * (an M4, macOS 27): one entry for each buffer slot that an attribute of the descriptor names, in the order of the
 * slots, called "vertexBuffer.0", "vertexBuffer.1", ... (the number counts the entries, the index is the slot);
 * a read-only buffer that is no argument of the function, of a struct as long as the layout's stride, aligned to
 * 4; "used" if the function reads one of the slot's attributes. They come before the function's own arguments,
 * in both lists. Made with Metal's own class of a buffer binding, so that they are what Apple's device hands out;
 * none if that class is not as it was read (then the list is the function's arguments alone).
 */
static NSArray *vertex_descriptor_buffers(MTLVertexDescriptor *vd, uint32_t reads)
{
    Class cls = NSClassFromString(@"MTLBufferBindingInternal");
    const SEL make = sel_registerName("initWithName:type:access:isActive:locationIndex:arraySize:dataType:pixelFormat:aluType:"
                                      "isConstantBuffer:dataSize:alignment:");
    const SEL mark = sel_registerName("setVertexDescriptorBuffer:"), argument = sel_registerName("setIsArgument:");
    NSMutableArray *list = [NSMutableArray new];
    uint32_t named = 0, used = 0;

    if (!vd || !cls || ![cls instancesRespondToSelector:make] || ![cls instancesRespondToSelector:mark] ||
        ![cls instancesRespondToSelector:argument])
        return list;
    for (NSUInteger i = 0; i < AXM_VERTEX_SLOTS; i++) {
        MTLVertexAttributeDescriptor *a = vd.attributes[i];

        if (a.format == MTLVertexFormatInvalid || a.bufferIndex >= AXM_VERTEX_SLOTS)
            continue;
        named |= 1u << a.bufferIndex;
        if (reads & (1u << i))
            used |= 1u << a.bufferIndex;
    }
    for (NSUInteger slot = 0; slot < AXM_VERTEX_SLOTS; slot++) {
        if (!(named & (1u << slot)))
            continue;
        NSString *name = [NSString stringWithFormat:@"vertexBuffer.%lu", (unsigned long)list.count];
        id b = ((id (*)(id, SEL, NSString *, NSUInteger, NSUInteger, BOOL, NSUInteger, NSUInteger, NSUInteger, NSUInteger, NSUInteger, BOOL,
                        NSUInteger, NSUInteger))objc_msgSend)([cls alloc], make, name, (NSUInteger)MTLBindingTypeBuffer,
                                                             (NSUInteger)MTLBindingAccessReadOnly, (used & (1u << slot)) != 0, slot, 1,
                                                             (NSUInteger)MTLDataTypeStruct, 0, 0, NO, vd.layouts[slot].stride, 4);
        if (!b)
            continue;
        ((void (*)(id, SEL, BOOL))objc_msgSend)(b, mark, YES);
        ((void (*)(id, SEL, BOOL))objc_msgSend)(b, argument, NO);
        [list addObject:b];
    }
    return list;
}

@interface AXMRenderPipelineReflection : MTLRenderPipelineReflection {
@public
    NSArray *_vertex[2], *_fragment[2];     /* [0] arguments, [1] bindings */
}
@end
@implementation AXMRenderPipelineReflection
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic ignored "-Wdeprecated-implementations"
- (NSArray<MTLArgument *> *)vertexArguments { return _vertex[0]; }
- (NSArray<MTLArgument *> *)fragmentArguments { return _fragment[0]; }
- (NSArray<MTLArgument *> *)tileArguments { return nil; }
#pragma clang diagnostic pop
- (NSArray<id<MTLBinding>> *)vertexBindings { return _vertex[1]; }
- (NSArray<id<MTLBinding>> *)fragmentBindings { return _fragment[1]; }
- (NSArray<id<MTLBinding>> *)tileBindings { return @[]; }
- (NSArray<id<MTLBinding>> *)objectBindings { return @[]; }
- (NSArray<id<MTLBinding>> *)meshBindings { return @[]; }
@end

@interface AXMComputePipelineReflection : MTLComputePipelineReflection {
@public
    NSArray *_list[2];
}
@end
@implementation AXMComputePipelineReflection
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#pragma clang diagnostic ignored "-Wdeprecated-implementations"
- (NSArray<MTLArgument *> *)arguments { return _list[0]; }
#pragma clang diagnostic pop
- (NSArray<id<MTLBinding>> *)bindings { return _list[1]; }
@end

/* --- render pipeline states ----------------------------------------------------------------------------------- */

static bool axm_blend_factor(MTLBlendFactor f, VkBlendFactor *out)
{
    switch (f) {
    case MTLBlendFactorZero:                        *out = VK_BLEND_FACTOR_ZERO; return true;
    case MTLBlendFactorOne:                         *out = VK_BLEND_FACTOR_ONE; return true;
    case MTLBlendFactorSourceColor:                 *out = VK_BLEND_FACTOR_SRC_COLOR; return true;
    case MTLBlendFactorOneMinusSourceColor:         *out = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR; return true;
    case MTLBlendFactorSourceAlpha:                 *out = VK_BLEND_FACTOR_SRC_ALPHA; return true;
    case MTLBlendFactorOneMinusSourceAlpha:         *out = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA; return true;
    case MTLBlendFactorDestinationColor:            *out = VK_BLEND_FACTOR_DST_COLOR; return true;
    case MTLBlendFactorOneMinusDestinationColor:    *out = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR; return true;
    case MTLBlendFactorDestinationAlpha:            *out = VK_BLEND_FACTOR_DST_ALPHA; return true;
    case MTLBlendFactorOneMinusDestinationAlpha:    *out = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA; return true;
    case MTLBlendFactorSourceAlphaSaturated:        *out = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE; return true;
    case MTLBlendFactorBlendColor:                  *out = VK_BLEND_FACTOR_CONSTANT_COLOR; return true;
    case MTLBlendFactorOneMinusBlendColor:          *out = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR; return true;
    case MTLBlendFactorBlendAlpha:                  *out = VK_BLEND_FACTOR_CONSTANT_ALPHA; return true;
    case MTLBlendFactorOneMinusBlendAlpha:          *out = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA; return true;
    case MTLBlendFactorSource1Color:                *out = VK_BLEND_FACTOR_SRC1_COLOR; break;
    case MTLBlendFactorOneMinusSource1Color:        *out = VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR; break;
    case MTLBlendFactorSource1Alpha:                *out = VK_BLEND_FACTOR_SRC1_ALPHA; break;
    case MTLBlendFactorOneMinusSource1Alpha:        *out = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA; break;
    default:                                        return false;
    }
    return axm_vk_info()->features.dualSrcBlend;    /* (the four that take a second colour from the fragment function) */
}

static bool axm_blend_op(MTLBlendOperation o, VkBlendOp *out)
{
    switch (o) {
    case MTLBlendOperationAdd:              *out = VK_BLEND_OP_ADD; return true;
    case MTLBlendOperationSubtract:         *out = VK_BLEND_OP_SUBTRACT; return true;
    case MTLBlendOperationReverseSubtract:  *out = VK_BLEND_OP_REVERSE_SUBTRACT; return true;
    case MTLBlendOperationMin:              *out = VK_BLEND_OP_MIN; return true;
    case MTLBlendOperationMax:              *out = VK_BLEND_OP_MAX; return true;
    default:                                return false;
    }
}

static bool axm_topology(MTLPrimitiveType t, VkPrimitiveTopology *out)
{
    switch (t) {
    case MTLPrimitiveTypePoint:         *out = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; return true;
    case MTLPrimitiveTypeLine:          *out = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; return true;
    case MTLPrimitiveTypeLineStrip:     *out = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; return true;
    case MTLPrimitiveTypeTriangle:      *out = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; return true;
    case MTLPrimitiveTypeTriangleStrip: *out = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; return true;
    default:                            return false;
    }
}

@implementation AXMRenderProgram
- (void)dealloc
{
    for (unsigned int i = 0; i < AXM_RENDER_VARIANTS; i++)
        axm_pipeline_destroy(_p[i]);
    axm_pipeline_layout_destroy(_layout);
}
@end

@implementation AXMRenderPipelineState {
@public
    NSString *_label;
    NSUInteger _rasterSampleCount;
    BOOL _indirect;                     /* the descriptor said supportIndirectCommandBuffers */
}
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (NSUInteger)rasterSampleCount { return _rasterSampleCount; }
/* (every pipeline state can be named by an entry of an indirect command buffer here: an entry is encoded as the
 * draw it is. The answer is what the program asked for, as on Apple's device.) */
- (BOOL)supportIndirectCommandBuffers { return _indirect; }
- (BOOL)threadgroupSizeMatchesTileSize { return NO; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ 0 }; }

/* The two modules for these sampler states and the layout of their two sets; nil with the reason. */
- (AXMRenderProgram *)axmProgram:(const uint8_t *)vs fragment:(const uint8_t *)fs why:(NSString **)why
{
    struct axm_module_key vk, fk;
    AXMRenderProgram *p = [AXMRenderProgram new];

    memset(&vk, 0, sizeof(vk));
    memset(&fk, 0, sizeof(fk));
    if (vs)
        memcpy(vk.sampler, vs, sizeof(vk.sampler));
    if (fs)
        memcpy(fk.sampler, fs, sizeof(fk.sampler));
    /* (a fragment function that asks how many samples a pixel has is translated for this pipeline's count) */
    if (_fs && [_fs axmAsksSamples])
        fk.samples = (uint32_t)MAX(_rasterSampleCount, 1u);
    if (!(p->_vm = [_vs axmModuleFor:&vk why:why]) || (_fs && !(p->_fm = [_fs axmModuleFor:&fk why:why])))
        return nil;
    /*
     * What the fragment function takes, read from where the vertex function writes it. Metal joins the two by
     * name; the translator numbers each function's own in its own order (axm_bind.h, struct axm_varying). Where
     * the two numberings differ (a fragment function that takes fewer than the vertex function hands on, or in
     * another order: every shader that comes through SPIRV-Cross with an input it does not read), this program
     * has the fragment module in a copy whose inputs are moved. (A game's texture atlas was put together by such
     * a pair, and every sprite in it was one colour: the fragment function read the vertex function's first
     * output where it wanted the second.)
     */
    p->_fsSpirv = p->_fm ? p->_fm->_spirv : nil;
    uint8_t map[32];
    if (p->_fm && axm_varying_map(p->_vm->_refl, p->_fm->_refl, map)) {
        NSMutableData *moved = [p->_fm->_spirv mutableCopy];

        if (axm_spv_move_inputs(moved.mutableBytes, moved.length, map) < 0) {
            *why = @"the fragment function's module does not parse";
            return nil;
        }
        p->_fsSpirv = moved;
        axm_trace("pipeline of %s and %s: the fragment function's inputs are moved to the vertex function's outputs of the same names",
                  _vs->_name.UTF8String, _fs->_name.UTF8String);
    }
    /* the vertex function's set, the fragment function's, and, if either reads an argument buffer's textures or
     * samplers, the heap of all of them as the third (with a set of nothing in between if there is no fragment
     * function) */
    p->_heap = p->_vm->_table->heap || (p->_fm && p->_fm->_table->heap);
    const VkDescriptorSetLayout sets[3] = { p->_vm->_layout, p->_fm ? p->_fm->_layout : p->_heap ? axm_empty_layout() : VK_NULL_HANDLE,
                                            p->_heap ? [_dev axmHeapLayout] : VK_NULL_HANDLE };
    if ((p->_heap && (!sets[1] || !sets[2])) || axm_pipeline_layout_create(sets, p->_heap ? 3 : p->_fm ? 2 : 1, 0, 0, 0, &p->_layout)) {
        *why = @"the card refused the layout of the two functions' arguments";
        return nil;
    }
    return p;
}

- (AXMRenderProgram *)programForVertexSamplers:(const uint8_t *)vs fragmentSamplers:(const uint8_t *)fs
{
    uint8_t both[2 * AXM_SLOTS_SAMPLER];
    NSString *why = nil;

    if (!vs && !fs)
        return _plain;
    memset(both, 0, sizeof(both));
    if (vs)
        memcpy(both, vs, AXM_SLOTS_SAMPLER);
    if (fs)
        memcpy(both + AXM_SLOTS_SAMPLER, fs, AXM_SLOTS_SAMPLER);
    NSData *key = [NSData dataWithBytes:both length:sizeof(both)];
    @synchronized(self) {
        id have = _programs[key];

        if (!have) {
            have = [self axmProgram:vs fragment:fs why:&why] ?: [NSNull null];
            if (!_programs)
                _programs = [NSMutableDictionary new];
            _programs[key] = have;
            if (have == [NSNull null])
                axm_error("draw: no pipeline for the sampler states that are set: %s", why.UTF8String);
        }
        return have == [NSNull null] ? nil : have;
    }
}

- (VkPipeline)pipelineOf:(AXMRenderProgram *)program for:(MTLPrimitiveType)type fill:(MTLTriangleFillMode)fill clamp:(bool)clamp
{
    const bool lines = fill == MTLTriangleFillModeLines;

    if (!program || (NSUInteger)type > MTLPrimitiveTypeTriangleStrip)
        return VK_NULL_HANDLE;
    const unsigned int v = axm_render_variant(type, fill, clamp);
    /* All but the first draw of a kind find the pipeline made: that is read without the lock, here and by the
     * encoder itself (AXMCommands.m, axmReadyFor:). A pipeline is written once, whole, under the lock, and never
     * taken away while the program lives. */
    const VkPipeline made = __atomic_load_n(&program->_p[v], __ATOMIC_ACQUIRE);

    if (made)
        return made;
    @synchronized(program) {
        if (!program->_p[v] && !program->_failed[v]) {
            struct axm_render_pipeline_desc d = _desc;
            VkPipeline pipeline = VK_NULL_HANDLE;
            char err[256] = "";

            d.vs = program->_vm->_spirv.bytes;
            d.vs_bytes = program->_vm->_spirv.length;
            d.fs = program->_fsSpirv.bytes;
            d.fs_bytes = program->_fsSpirv.length;
            d.layout = program->_layout;
            d.polygon_mode = lines ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
            d.depth_clamp = clamp;
            if ((lines && !axm_vk_info()->features.fillModeNonSolid) || (clamp && !axm_vk_info()->features.depthClamp))
                snprintf(err, sizeof(err), "the card has not this fill mode or depth clip mode");
            if (err[0] || !axm_topology(type, &d.topology) || axm_render_pipeline_create(&d, &pipeline, err, sizeof(err))) {
                axm_error("no pipeline for primitive type %lu, fill mode %lu, depth clamp %d: %s", (unsigned long)type,
                          (unsigned long)fill, clamp, err);
                program->_failed[v] = true;
            } else {
                __atomic_store_n(&program->_p[v], pipeline, __ATOMIC_RELEASE);
            }
        }
        return program->_p[v];
    }
}
@end

/*
 * Every pipeline state the device is asked for is counted when it is asked for and when it is answered
 * (AXM_STAT_PIPELINES_BEGUN, _DONE), and with ARCXE_METAL_TRACE=1 a line says which functions, how long it took, on
 * which thread and with which options. What that showed: Core Animation makes the pipeline a layer needs on a thread
 * of its own the first time, and draws the layer with a generic shader of its own meanwhile (HOW-IT-WORKS section 9).
 */
static uint64_t pipeline_begun(void)
{
    axm_stat(AXM_STAT_PIPELINES_BEGUN, 1);
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static void pipeline_done(uint64_t t0, const char *kind, id<MTLFunction> a, id<MTLFunction> b, MTLPipelineOption options, bool made)
{
    axm_stat(AXM_STAT_PIPELINES_DONE, 1);
    if (axm_tracing()) {
        uint64_t thread = 0;

        pthread_threadid_np(NULL, &thread);
        axm_trace("%s pipeline state %s%s%s: %s in %.1f ms, thread %llu%s, options 0x%lx", kind, a ? a.name.UTF8String : "-", b ? "/" : "",
                  b ? b.name.UTF8String : "", made ? "made" : "refused", (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6,
                  (unsigned long long)thread, pthread_main_np() ? " (the main thread)" : "", (unsigned long)options);
    }
}

@implementation AXMDevice (RenderPipelines)

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                                                         reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection
                                                              error:(NSError **)error
{
    const uint64_t t0 = pipeline_begun();
    id<MTLRenderPipelineState> s = [self axmRenderPipelineOf:d options:options reflection:reflection error:error];

    pipeline_done(t0, "render", d.vertexFunction, d.fragmentFunction, options, s != nil);
    return s;
}

/* The format of integers in a vertex buffer that a function reads as floats: the "scaled" one of the same layout. */
static VkFormat axm_scaled_format(VkFormat f)
{
    switch (f) {
    case VK_FORMAT_R8_UINT:             return VK_FORMAT_R8_USCALED;
    case VK_FORMAT_R8G8_UINT:           return VK_FORMAT_R8G8_USCALED;
    case VK_FORMAT_R8G8B8_UINT:         return VK_FORMAT_R8G8B8_USCALED;
    case VK_FORMAT_R8G8B8A8_UINT:       return VK_FORMAT_R8G8B8A8_USCALED;
    case VK_FORMAT_R8_SINT:             return VK_FORMAT_R8_SSCALED;
    case VK_FORMAT_R8G8_SINT:           return VK_FORMAT_R8G8_SSCALED;
    case VK_FORMAT_R8G8B8_SINT:         return VK_FORMAT_R8G8B8_SSCALED;
    case VK_FORMAT_R8G8B8A8_SINT:       return VK_FORMAT_R8G8B8A8_SSCALED;
    case VK_FORMAT_R16_UINT:            return VK_FORMAT_R16_USCALED;
    case VK_FORMAT_R16G16_UINT:         return VK_FORMAT_R16G16_USCALED;
    case VK_FORMAT_R16G16B16_UINT:      return VK_FORMAT_R16G16B16_USCALED;
    case VK_FORMAT_R16G16B16A16_UINT:   return VK_FORMAT_R16G16B16A16_USCALED;
    case VK_FORMAT_R16_SINT:            return VK_FORMAT_R16_SSCALED;
    case VK_FORMAT_R16G16_SINT:         return VK_FORMAT_R16G16_SSCALED;
    case VK_FORMAT_R16G16B16_SINT:      return VK_FORMAT_R16G16B16_SSCALED;
    case VK_FORMAT_R16G16B16A16_SINT:   return VK_FORMAT_R16G16B16A16_SSCALED;
    default:                            return f;
    }
}

/*
 * A pipeline state that could not be made, in a program that is not ours.
 *
 * Metal's answer to a pipeline descriptor that cannot be served is nil and an error, and that is what this driver
 * gives where the descriptor is at fault, and to whoever asked for the driver by hand. But most refusals here are
 * the driver's own: a function the shader translator cannot translate yet, or one the card's compiler does not
 * take. No driver of Apple's refuses a function that compiled, so programs are not written for it: ANGLE, which a
 * browser draws WebGL with, takes a refused pipeline state for a lost context, the browser ends its GPU process
 * and starts another, and after a few of those it stops using the GPU until it is started again. One page with
 * one such shader then costs every page its acceleration (seen with the WebGL conformance test
 * glsl/bugs/sampler-array-using-loop-index, docs/HOW-IT-WORKS.md, section 8).
 *
 * So a program that is on the list of programs gets a state all the same: one that stands for the state that
 * could not be made, whose draws draw nothing and whose dispatches do nothing. What is missing from the picture is
 * what that pipeline would have drawn, and the log says which function and why, once for each such state.
 */
bool axm_lenient(void)
{
    static _Atomic int answer = -1;

    if (atomic_load(&answer) < 0) {
        const char *e = getenv("ARCXE_METAL_LENIENT"), *name = getprogname();

        atomic_store(&answer, e && e[0] == '1' && !e[1] && !(name && !strcmp(name, "WindowServer")));
    }
    return atomic_load(&answer) != 0;
}

/* Is the reason a pipeline state was refused for this driver's to answer for (and not the descriptor's)? */
static bool axm_refusal_is_ours(NSString *why)
{
    static NSString *const ours[] = { @"was not translated", @"cannot be used by this driver", @"its module", @"did not compile",
                                      @"the card refused", @"the translator", @"is not in this driver yet" };

    for (unsigned i = 0; i < sizeof(ours) / sizeof(ours[0]); i++)
        if ([why rangeOfString:ours[i]].location != NSNotFound)
            return true;
    return false;
}

- (id<MTLRenderPipelineState>)axmRenderPipelineOf:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                                       reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error
{
    AXMRenderPipelineState *s = [AXMRenderPipelineState new];
    struct axm_render_pipeline_desc *p = &s->_desc;
    struct axm_vertex_in in;
    const struct axm_vk_info *info = axm_vk_info();
    NSString *why = nil;
    char err[256] = "";

    if (error)
        *error = nil;
    if (reflection)
        *reflection = nil;
    s->_dev = self;
    s->_label = [d.label copy];
    s->_indirect = d.supportIndirectCommandBuffers;
    if (!d.vertexFunction)
        why = @"it needs a vertex function";
    else if (!(s->_vs = axm_linked_shader_of(self, d.vertexFunction, [d respondsToSelector:@selector(vertexLinkedFunctions)] ? d.vertexLinkedFunctions : nil, &why)) ||
             (d.fragmentFunction && !(s->_fs = axm_linked_shader_of(self, d.fragmentFunction,
                                                                    [d respondsToSelector:@selector(fragmentLinkedFunctions)] ? d.fragmentLinkedFunctions : nil, &why))))
        ;
    else if (s->_vs->_type != MTLFunctionTypeVertex || (s->_fs && s->_fs->_type != MTLFunctionTypeFragment))
        why = @"the vertex function is not a vertex function, or the fragment function not a fragment function";
    else if (options & MTLPipelineOptionFailOnBinaryArchiveMiss)
        why = @"it is in no binary archive (there are none in this driver), and the options say to fail then";
    else {
        s->_rasterSampleCount = MAX(d.rasterSampleCount, 1u);      /* (a module may depend on it: axmProgram) */
        s->_plain = [s axmProgram:NULL fragment:NULL why:&why];
    }
    /* the attachments */
    for (NSUInteger i = 0; !why && i < AXM_MAX_COLOR; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
        const struct axm_format *f = axm_format(c.pixelFormat);
        struct axm_blend *b = &p->blend[i];

        if (c.pixelFormat == MTLPixelFormatInvalid)
            continue;
        if (!f || (f->flags & (AXM_F_DEPTH | AXM_F_STENCIL | AXM_F_COMPRESSED))) {
            why = [NSString stringWithFormat:@"colour attachment %lu has a pixel format that cannot be drawn into (%lu)",
                   (unsigned long)i, (unsigned long)c.pixelFormat];
            break;
        }
        p->ncolor = (uint32_t)i + 1;
        p->color_formats[i] = (VkFormat)f->vk;
        b->enable = c.blendingEnabled;
        if (!axm_blend_factor(c.sourceRGBBlendFactor, &b->src_rgb) || !axm_blend_factor(c.destinationRGBBlendFactor, &b->dst_rgb) ||
            !axm_blend_factor(c.sourceAlphaBlendFactor, &b->src_alpha) || !axm_blend_factor(c.destinationAlphaBlendFactor, &b->dst_alpha) ||
            !axm_blend_op(c.rgbBlendOperation, &b->op_rgb) || !axm_blend_op(c.alphaBlendOperation, &b->op_alpha)) {
            if (b->enable)
                why = [NSString stringWithFormat:@"colour attachment %lu blends with a factor or operation the card has not", (unsigned long)i];
            memset(b, 0, sizeof(*b));
        }
        b->write_mask = ((c.writeMask & MTLColorWriteMaskRed) ? VK_COLOR_COMPONENT_R_BIT : 0) |
                        ((c.writeMask & MTLColorWriteMaskGreen) ? VK_COLOR_COMPONENT_G_BIT : 0) |
                        ((c.writeMask & MTLColorWriteMaskBlue) ? VK_COLOR_COMPONENT_B_BIT : 0) |
                        ((c.writeMask & MTLColorWriteMaskAlpha) ? VK_COLOR_COMPONENT_A_BIT : 0);
    }
    if (!why && d.depthAttachmentPixelFormat != MTLPixelFormatInvalid) {
        const struct axm_format *f = axm_format(d.depthAttachmentPixelFormat);

        if (!f || !(f->flags & AXM_F_DEPTH))
            why = @"the depth attachment's pixel format has no depth";
        else
            p->depth_format = (VkFormat)f->vk;
    }
    if (!why && d.stencilAttachmentPixelFormat != MTLPixelFormatInvalid) {
        const struct axm_format *f = axm_format(d.stencilAttachmentPixelFormat);

        if (!f || !(f->flags & AXM_F_STENCIL))
            why = @"the stencil attachment's pixel format has no stencil";
        else
            p->stencil_format = (VkFormat)f->vk;
    }
    if (!why) {
        s->_rasterSampleCount = MAX(d.rasterSampleCount, 1u);
        p->samples = (uint32_t)s->_rasterSampleCount;
        p->alpha_to_coverage = d.alphaToCoverageEnabled;
        p->alpha_to_one = d.alphaToOneEnabled && info->features.alphaToOne;
        p->raster_discard = !d.rasterizationEnabled;
        if (![self supportsTextureSampleCount:p->samples])
            why = [NSString stringWithFormat:@"the card has not %u samples", p->samples];
        else if (p->ncolor > 1 && !info->features.independentBlend)
            why = @"the card blends all colour attachments alike";
    }
    /* the vertex descriptor: what the vertex function reads must be described; the buffer slots in use become
     * Vulkan's vertex bindings, numbered from 0 (axm_vertex_build) */
    if (!why) {
        MTLVertexDescriptor *vd = d.vertexDescriptor;

        memset(&in, 0, sizeof(in));
        for (NSUInteger i = 0; vd && i < AXM_VERTEX_SLOTS; i++) {
            MTLVertexAttributeDescriptor *a = vd.attributes[i];
            MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];

            in.attr[i].format = (uint8_t)MIN(a.format, 255u);
            in.attr[i].buffer = (uint8_t)MIN(a.bufferIndex, 255u);
            in.attr[i].offset = (uint32_t)a.offset;
            in.layout[i].stride = (uint32_t)l.stride;
            in.layout[i].step = (uint8_t)MIN(l.stepFunction, 255u);
            in.layout[i].rate = (uint32_t)l.stepRate;
        }
        if (axm_vertex_build(vd ? &in : NULL, s->_plain->_vm->_info->inputs, MIN(info->limits.maxVertexInputBindings, (uint32_t)AXM_MAX_VERTEX_BUFFERS),
                             info->limits.maxVertexInputBindingStride, info->f14.vertexAttributeInstanceRateZeroDivisor,
                             &s->_vertex, err, sizeof(err)))
            why = [NSString stringWithUTF8String:err];
    }
    for (uint32_t i = 0; !why && i < s->_vertex.nattrs; i++) {
        const struct axm_vertex_format *vf = axm_vertex_format(s->_vertex.attr[i].format);
        VkFormatProperties fp = { 0 };
        VkFormat format = vf ? (VkFormat)vf->vk : VK_FORMAT_UNDEFINED;

        /* Integers in the buffer that the function reads as floats: Metal converts them (1 is 1.0). Vulkan does so
         * for a format that says "scaled", and leaves it undefined for one that says "int". (WebGL's attributes
         * of bytes and shorts that are not normalized are these: ANGLE describes them as UChar3, Short2 and the
         * like and reads float vectors.) There are no scaled formats of 32 bits: those stay as they are. */
        if (vf && s->_vertex.attr[i].location < 32 && (s->_plain->_vm->_info->float_inputs & (1u << s->_vertex.attr[i].location)))
            format = axm_scaled_format(format);
        if (vf)
            axm_vk_format(format, &fp);
        if (!vf || !(fp.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
            why = [NSString stringWithFormat:@"attribute %u has a vertex format the card has not (%u)", s->_vertex.attr[i].location,
                   s->_vertex.attr[i].format];
            break;
        }
        p->attrs[i].location = s->_vertex.attr[i].location;
        p->attrs[i].binding = s->_vertex.attr[i].binding;
        p->attrs[i].offset = s->_vertex.attr[i].offset;
        p->attrs[i].format = format;
    }
    if (why && axm_lenient() && axm_refusal_is_ours(why)) {
        axm_error("render pipeline state %s%s: %s. It is answered with a state that draws nothing (ARCXE_METAL_LENIENT=0: with nil)",
                  d.label ? "" : "without a label", d.label ? d.label.UTF8String : "", why.UTF8String);
        s->_broken = true;
        return s;
    }
    if (why) {
        if (error)
            *error = axm_nserror(AXMErrorDomain, 1, @"no render pipeline: %@", why);
        return nil;
    }
    p->nattrs = s->_vertex.nattrs;
    p->nbindings = s->_vertex.nbindings;
    for (uint32_t i = 0; i < s->_vertex.nbindings; i++) {
        p->bindings[i].binding = i;
        p->bindings[i].stride = s->_vertex.binding[i].stride;
        p->bindings[i].per_instance = s->_vertex.binding[i].per_instance;
        p->bindings[i].divisor = s->_vertex.binding[i].divisor;
    }
    /* the pipeline for triangles now, so that shaders the card's compiler does not take are refused here */
    if (![s pipelineOf:s->_plain for:MTLPrimitiveTypeTriangle fill:MTLTriangleFillModeFill clamp:false]) {
        if (axm_lenient()) {
            axm_error("render pipeline state %s: the shaders did not compile for the card. It is answered with a state that draws "
                      "nothing (ARCXE_METAL_LENIENT=0: with nil)", d.label ? d.label.UTF8String : "without a label");
            s->_broken = true;
            return s;
        }
        if (error)
            *error = axm_nserror(AXMErrorDomain, 2, @"no render pipeline: the shaders did not compile for the card (the reason is in the log)");
        return nil;
    }
    if (reflection) {
        AXMRenderPipelineReflection *r = [AXMRenderPipelineReflection new];

        NSArray *buffers = vertex_descriptor_buffers(d.vertexDescriptor, s->_plain->_vm->_info->inputs);

        for (int k = 0; k < 2; k++) {
            r->_vertex[k] = [buffers arrayByAddingObjectsFromArray:reflected(self, d.vertexFunction, k)];
            r->_fragment[k] = reflected(self, d.fragmentFunction, k);
        }
        *reflection = r;
    }
    return s;
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)error
{
    return [self newRenderPipelineStateWithDescriptor:d options:MTLPipelineOptionNone reflection:NULL error:error];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
                           completionHandler:(MTLNewRenderPipelineStateCompletionHandler)handler
{
    NSError *error = nil;
    id<MTLRenderPipelineState> s = [self newRenderPipelineStateWithDescriptor:d error:&error];

    handler(s, error);
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(MTLPipelineOption)options
                           completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)handler
{
    MTLRenderPipelineReflection *reflection = nil;
    NSError *error = nil;
    id<MTLRenderPipelineState> s = [self newRenderPipelineStateWithDescriptor:d options:options reflection:&reflection error:&error];

    handler(s, reflection, error);
}

@end

/* --- compute pipeline states ---------------------------------------------------------------------------------- */

@implementation AXMKernelProgram
- (void)dealloc
{
    for (unsigned int i = 0; i < _n; i++)
        axm_pipeline_destroy(_pipes[i].pipeline);
    free(_pipes);
    axm_pipeline_layout_destroy(_layout);
}
@end

@implementation AXMComputePipelineState {
@public
    NSString *_label;
    BOOL _indirect;
}
- (id<MTLDevice>)device { return _dev; }
- (NSString *)label { return _label; }
- (BOOL)supportIndirectCommandBuffers { return _indirect; }
/* What Metal programs size their groups with: a width whose multiples make a group, and the most threads a group may have. */
- (NSUInteger)maxTotalThreadsPerThreadgroup { return axm_vk_info()->limits.maxComputeWorkGroupInvocations; }
/* (the threads of a SIMD group: a kernel that uses SIMD-group operations is run that many to a hardware thread,
 * axm_spv_simd_groups) */
- (NSUInteger)threadExecutionWidth { return MIN((uint32_t)AXM_SIMD_GROUP_THREADS, axm_vk_info()->limits.maxComputeWorkGroupInvocations); }
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ 0 }; }

- (AXMKernelProgram *)axmProgram:(const struct axm_module_key *)key why:(NSString **)why
{
    AXMKernelProgram *p = [AXMKernelProgram new];

    if (!(p->_m = [_fn axmModuleFor:key why:why]))
        return nil;
    const bool push = p->_m->_info->push_constants;
    if (push && p->_m->_refl->dispatch != AXM_DISPATCH_THREADS_DYNAMIC) {
        *why = @"the translator gave the kernel a way of being dispatched that this driver does not have";
        return nil;
    }
    p->_sized = (p->_m->_info->spec_ids & 7) == 7;
    p->_placed = push || p->_m->_byBuffer;
    /* (a kernel that reads an argument buffer's textures or samplers has the heap of all of them as its third set) */
    p->_heap = p->_m->_table->heap;
    const VkDescriptorSetLayout sets[3] = { p->_m->_layout, p->_heap ? axm_empty_layout() : VK_NULL_HANDLE,
                                            p->_heap ? [_dev axmHeapLayout] : VK_NULL_HANDLE };
    if ((p->_heap && (!sets[1] || !sets[2])) ||
        axm_pipeline_layout_create(sets, p->_heap ? 3 : 1, p->_m->_refl->push_offset, push ? 48 : 0, VK_SHADER_STAGE_COMPUTE_BIT, &p->_layout)) {
        *why = @"the card refused the layout of the kernel's arguments";
        return nil;
    }
    return p;
}

- (AXMKernelProgram *)programFor:(const struct axm_module_key *)key
{
    NSData *k = [NSData dataWithBytes:key length:sizeof(*key)];
    NSString *why = nil;

    @synchronized(self) {
        id have = _programs[k];

        if (!have) {
            have = [self axmProgram:key why:&why] ?: [NSNull null];
            if (!_programs)
                _programs = [NSMutableDictionary new];
            _programs[k] = have;
            if (have == [NSNull null])
                axm_error("dispatch: no pipeline of kernel %s for what is set: %s", _fn->_name.UTF8String, why.UTF8String);
        }
        return have == [NSNull null] ? nil : have;
    }
}

- (VkPipeline)pipelineOf:(AXMKernelProgram *)program localSize:(const uint32_t *)local
{
    static const uint32_t spec_ids[3] = { 0, 1, 2 };       /* (the translator's: the three sizes of a kernel's group) */
    const VkPhysicalDeviceLimits *l = &axm_vk_info()->limits;
    VkPipeline pipeline = VK_NULL_HANDLE;
    char err[256] = "";

    if (!program)
        return VK_NULL_HANDLE;
    if (!local[0] || !local[1] || !local[2] || local[0] > l->maxComputeWorkGroupSize[0] || local[1] > l->maxComputeWorkGroupSize[1] ||
        local[2] > l->maxComputeWorkGroupSize[2] || (uint64_t)local[0] * local[1] * local[2] > l->maxComputeWorkGroupInvocations) {
        axm_error_once("dispatch: a threadgroup of %u x %u x %u threads is more than the card runs (%u in all)", local[0], local[1],
                       local[2], l->maxComputeWorkGroupInvocations);
        return VK_NULL_HANDLE;
    }
    if (!program->_sized && memcmp(local, program->_m->_refl->local_size, 3 * sizeof(uint32_t))) {
        axm_error_once("dispatch: this kernel was translated for threadgroups of %u x %u x %u only", program->_m->_refl->local_size[0],
                       program->_m->_refl->local_size[1], program->_m->_refl->local_size[2]);
        return VK_NULL_HANDLE;
    }
    @synchronized(program) {
        for (unsigned int i = 0; i < program->_n; i++)
            if (!memcmp(program->_pipes[i].local, local, sizeof(program->_pipes[i].local)))
                return program->_pipes[i].pipeline;
        /* (a kernel that counts on the threads of a SIMD group running in step: axm_spv_simd_groups) */
        const bool in_step = axm_spv_simd_groups(program->_m->_spirv.bytes, program->_m->_spirv.length) == 1;
        if (axm_compute_pipeline_create(program->_m->_spirv.bytes, program->_m->_spirv.length, program->_layout,
                                        program->_sized ? spec_ids : NULL, local, in_step, &pipeline, err, sizeof(err))) {
            axm_error("no compute pipeline for threadgroups of %u x %u x %u: %s", local[0], local[1], local[2], err);
            return VK_NULL_HANDLE;
        }
        if (in_step && !strcmp(err, "split"))
            axm_error_once("a kernel that uses SIMD-group operations did not compile to run %d threads in step: it runs as the card's "
                           "compiler sees fit, and what it hands from thread to thread across a simdgroup_barrier may arrive late",
                           AXM_SIMD_GROUP_THREADS);
        void *grown = realloc(program->_pipes, (program->_n + 1) * sizeof(*program->_pipes));
        if (!grown) {
            axm_pipeline_destroy(pipeline);
            return VK_NULL_HANDLE;
        }
        program->_pipes = grown;
        memcpy(program->_pipes[program->_n].local, local, sizeof(program->_pipes[program->_n].local));
        program->_pipes[program->_n++].pipeline = pipeline;
        return pipeline;
    }
}
@end

@implementation AXMDevice (ComputePipelines)

/*
 * The stage input of a compute pipeline's descriptor in the translator's words (axm_translate.h): the attributes
 * that have a format, and the layouts of the buffers they are in. 0 words if it has none; a reason if it is one
 * this driver has not.
 */
static NSString *stage_in_words(MTLStageInputOutputDescriptor *d, uint32_t *words, uint32_t *count)
{
    uint32_t attributes = 0, layouts = 0, at = 1, buffers = 0;

    *count = 0;
    for (NSUInteger i = 0; d && i < 31; i++) {
        MTLAttributeDescriptor *a = d.attributes[i];

        if (a.format == MTLAttributeFormatInvalid)
            continue;
        if (attributes == 16)
            return @"its stage input has more than 16 attributes";
        if (a.bufferIndex >= AXM_SLOTS_BUFFER)
            return @"an attribute of its stage input names a buffer index that is not one";
        words[at++] = (uint32_t)i, words[at++] = (uint32_t)a.bufferIndex, words[at++] = (uint32_t)a.offset, words[at++] = (uint32_t)a.format;
        buffers |= 1u << a.bufferIndex;
        attributes++;
    }
    if (!attributes)
        return nil;
    words[0] = attributes;
    const uint32_t layouts_at = at++;
    for (uint32_t b = 0; b < AXM_SLOTS_BUFFER; b++) {
        MTLBufferLayoutDescriptor *l = d.layouts[b];

        if (!(buffers & (1u << b)))
            continue;
        if (l.stepFunction == MTLStepFunctionThreadPositionInGridXIndexed || l.stepFunction == MTLStepFunctionThreadPositionInGridYIndexed)
            return @"its stage input is read through an index buffer, which is not in this driver yet";
        if (l.stepFunction != MTLStepFunctionConstant && l.stepFunction != MTLStepFunctionThreadPositionInGridX &&
            l.stepFunction != MTLStepFunctionThreadPositionInGridY)
            return @"a buffer of its stage input has a step function that is not a kernel's";
        words[at++] = b, words[at++] = (uint32_t)l.stride, words[at++] = (uint32_t)l.stepFunction, words[at++] = (uint32_t)MAX(l.stepRate, 1u);
        layouts++;
    }
    words[layouts_at] = layouts;
    *count = at;
    return nil;
}

- (id<MTLComputePipelineState>)axmComputePipelineOf:(id<MTLFunction>)function stageIn:(MTLStageInputOutputDescriptor *)stageIn
                                              label:(NSString *)label options:(MTLPipelineOption)options
                                         reflection:(MTLAutoreleasedComputePipelineReflection *)reflection error:(NSError **)error
{
    const uint64_t t0 = pipeline_begun();
    id<MTLComputePipelineState> s = [self axmComputePipelineMake:function stageIn:stageIn label:label options:options reflection:reflection
                                                           error:error];

    pipeline_done(t0, "compute", function, nil, options, s != nil);
    return s;
}

- (id<MTLComputePipelineState>)axmComputePipelineMake:(id<MTLFunction>)function stageIn:(MTLStageInputOutputDescriptor *)stageIn
                                                label:(NSString *)label options:(MTLPipelineOption)options
                                           reflection:(MTLAutoreleasedComputePipelineReflection *)reflection error:(NSError **)error
{
    AXMComputePipelineState *s = [AXMComputePipelineState new];
    NSString *why = nil;

    if (error)
        *error = nil;
    if (reflection)
        *reflection = nil;
    s->_dev = self;
    s->_label = [label copy];
    if (!function)
        why = @"it needs a kernel function";
    else if (!(s->_fn = axm_shader_of(self, function, &why)))
        ;
    else if (s->_fn->_type != MTLFunctionTypeKernel)
        why = @"the function is not a kernel";
    else if (options & MTLPipelineOptionFailOnBinaryArchiveMiss)
        why = @"it is in no binary archive (there are none in this driver), and the options say to fail then";
    else if (!(why = stage_in_words(stageIn, s->_base.stage_in, &s->_base.stage_in_words)))
        s->_plain = [s axmProgram:&s->_base why:&why];
    /* compiled once now, for a group of one thread, so that a kernel the card's compiler does not take is refused here */
    if (!why) {
        const uint32_t one[3] = { 1, 1, 1 };

        s->_programs = [NSMutableDictionary dictionaryWithObject:s->_plain forKey:[NSData dataWithBytes:&s->_base length:sizeof(s->_base)]];
        if (![s pipelineOf:s->_plain localSize:s->_plain->_sized ? one : s->_plain->_m->_refl->local_size])
            why = @"the kernel did not compile for the card (the reason is in the log)";
    }
    if (why && axm_lenient() && axm_refusal_is_ours(why)) {
        axm_error("compute pipeline state %s%s: %s. It is answered with a state that does nothing (ARCXE_METAL_LENIENT=0: with nil)",
                  label ? "" : "without a label", label ? label.UTF8String : "", why.UTF8String);
        s->_broken = true;
        s->_plain = nil;
        return s;
    }
    if (why) {
        if (error)
            *error = axm_nserror(AXMErrorDomain, 3, @"no compute pipeline: %@", why);
        return nil;
    }
    if (reflection) {
        AXMComputePipelineReflection *r = [AXMComputePipelineReflection new];

        for (int k = 0; k < 2; k++)
            r->_list[k] = reflected(self, function, k);
        *reflection = r;
    }
    return s;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options
                                                        reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                             error:(NSError **)error
{
    return [self axmComputePipelineOf:function stageIn:nil label:nil options:options reflection:reflection error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)function error:(NSError **)error
{
    return [self axmComputePipelineOf:function stageIn:nil label:nil options:MTLPipelineOptionNone reflection:NULL error:error];
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)options
                                                          reflection:(MTLAutoreleasedComputePipelineReflection *)reflection
                                                               error:(NSError **)error
{
    id<MTLComputePipelineState> state = [self axmComputePipelineOf:d.computeFunction stageIn:d.stageInputDescriptor label:d.label options:options reflection:reflection error:error];

    if ([(id)state isKindOfClass:[AXMComputePipelineState class]])
        ((AXMComputePipelineState *)state)->_indirect = d.supportIndirectCommandBuffers;
    return state;
}

/* Not in the SDK's headers, and the call Core Animation makes for every kernel of its own
 * (CA::OGL::MetalContext::get_compute_pipeline, read in QuartzCore of macOS 26.6.1: a descriptor with a label and the
 * function, then this). _MTLDevice has the method and answers nil with no error, and to Core Animation a kernel
 * without a pipeline is abort_with_payload: that ended the first logged-in session composited on the card, when
 * Mission Control made it compute a backdrop's luminance (compute_average_luma; 2026-11-28, WindowServer's report in
 * out/readings/vm-2026-11-28). tools/arcxe-kernel.m makes the same call on every kernel of a library. */
- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d error:(NSError **)error
{
    id<MTLComputePipelineState> state = [self axmComputePipelineOf:d.computeFunction stageIn:d.stageInputDescriptor label:d.label options:MTLPipelineOptionNone reflection:NULL error:error];

    if ([(id)state isKindOfClass:[AXMComputePipelineState class]])
        ((AXMComputePipelineState *)state)->_indirect = d.supportIndirectCommandBuffers;
    return state;
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler
{
    NSError *error = nil;
    id<MTLComputePipelineState> s = [self axmComputePipelineOf:d.computeFunction stageIn:d.stageInputDescriptor label:d.label options:MTLPipelineOptionNone reflection:NULL error:&error];

    handler(s, error);
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function completionHandler:(MTLNewComputePipelineStateCompletionHandler)handler
{
    NSError *error = nil;
    id<MTLComputePipelineState> s = [self axmComputePipelineOf:function stageIn:nil label:nil options:MTLPipelineOptionNone reflection:NULL error:&error];

    handler(s, error);
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)function options:(MTLPipelineOption)options
                          completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
    MTLComputePipelineReflection *reflection = nil;
    NSError *error = nil;
    id<MTLComputePipelineState> s = [self axmComputePipelineOf:function stageIn:nil label:nil options:options reflection:&reflection error:&error];

    handler(s, reflection, error);
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)d options:(MTLPipelineOption)options
                            completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)handler
{
    MTLComputePipelineReflection *reflection = nil;
    NSError *error = nil;
    id<MTLComputePipelineState> s = [self axmComputePipelineOf:d.computeFunction stageIn:d.stageInputDescriptor label:d.label options:options reflection:&reflection error:&error];

    handler(s, reflection, error);
}

@end
