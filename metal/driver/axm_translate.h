/* SPDX-License-Identifier: MIT */
/*
 * From a Metal library (the container Apple's compiler makes: AIR, which is LLVM bitcode) to SPIR-V, one module
 * per function, and the translator's reflection of each: which Metal argument is which Vulkan binding. The
 * translation itself is not this file's: it is done by a library of its own beside the driver,
 * libnvmtl_translate.dylib, if the bundle has one.
 */
#ifndef AXM_TRANSLATE_H
#define AXM_TRANSLATE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { AXM_STAGE_VERTEX = 0, AXM_STAGE_FRAGMENT = 1, AXM_STAGE_KERNEL = 2 };

struct axm_shader {
    char name[128];             /* the function's name in the Metal source */
    int stage;
    char error[400];            /* why this function has no SPIR-V (then spirv is NULL): the others of the library have */
    uint32_t *spirv;            /* its entry point is "main" */
    size_t bytes;
    char *reflection;           /* the translator's account of the function's arguments, as JSON */
    size_t reflection_bytes;
    char *text;                 /* a kernel's LLVM assembly, kept: it is translated again for threadgroup memory of a length */
};

/*
 * The two steps by themselves, as the driver takes them for one function at a time (a function of Metal's own
 * library object gives its bitcode; nothing is translated before a pipeline wants it).
 */
/* 0 if the system's LLVM and the translator are loaded, else -1 with the reason. */
int  axm_xlate_ready(char *err, size_t errlen);
/* A function's bitcode as LLVM assembly: NUL-terminated, for the caller to free(); NULL with the reason. */
char *axm_air_text(const void *bitcode, size_t len, char *err, size_t errlen);

/* What a translation may depend on beside the function's text. All of it may be left out. */
struct axm_xlate_options {
    const uint32_t *threadgroup_lengths;    /* a kernel's threadgroup memory: bytes by buffer index, 0 for "not said" */
    unsigned int threadgroup_count;
    /* The states of samplers the encoder has bound, where the translation depends on one (coordinates in pixels:
     * the translator then reads texels itself and filters them in the shader). The translator's own JSON:
     * {"samplers":{"<metal index>":{...state...}},"constants":{}} */
    const char *samplers_json;
    /* How many samples a pixel of the pass has, for a fragment function that asks (get_num_samples()); 0: not said. */
    uint32_t raster_samples;
    /* A kernel's stage input, from the compute pipeline's descriptor, in the translator's words: the number of
     * attributes, then per attribute its index, buffer index, byte offset and MTLAttributeFormat; the number of
     * buffer layouts, then per layout its buffer index, stride, MTLStepFunction and step rate. The kernel then
     * reads each attribute from the buffer the program binds at that index. NULL: the kernel has none. */
    const uint32_t *stage_in;
    uint32_t stage_in_words;
};
/* LLVM assembly to SPIR-V and, if `json` is not NULL, the translator's reflection of the function. Both are the
 * caller's to free(). 0, or -1 with the reason. `name` is for ARCXE_METAL_DUMP. */
int  axm_xlate(const char *name, const char *text, int stage, const struct axm_xlate_options *o, uint32_t **spirv, size_t *bytes,
               char **json, size_t *json_bytes, char *err, size_t errlen);

/*
 * A function that calls visible functions by name ([[visible]] functions that a pipeline's descriptor links:
 * MTLLinkedFunctions). visible_refs: the names the function's text refers to, as a JSON array of strings ("[]"
 * for none); NULL with the reason. link: the text with those calls made calls of the functions the modules define
 * (symbols[i] is defined in modules[i], LLVM assembly), to be translated like any other; NULL with the reason.
 * Both are the caller's to free().
 */
char *axm_xlate_visible_refs(const char *text, char *err, size_t errlen);
char *axm_xlate_link(const char *text, int stage, const char *const *symbols, const char *const *modules, size_t n,
                     char *err, size_t errlen);

/*
 * A function that reads visible function tables (visible_function_table<...>, filled by the program when it runs:
 * MTLVisibleFunctionTable). link_tables: the text with every lookup in a table made a choice among the candidates,
 * the functions a pipeline's descriptor links, in their order: a table's entry is a number of 64 bits, i + 1 for
 * candidate i and 0 for no function (the driver's table object writes them: AXMFunctions.m). symbols[i] is defined
 * in modules[i]. The functions it calls by name are linked as by axm_xlate_link (refs). For the caller to free();
 * NULL with the reason.
 */
char *axm_xlate_link_tables(const char *text, int stage, const char *const *ref_symbols, const char *const *ref_modules, size_t nrefs,
                            const char *const *symbols, const char *const *modules, size_t n, char *err, size_t errlen);

/*
 * A mesh function, and the object function before it if the pipeline has one, as the translator lowers them: each
 * becomes a kernel that writes what the function gives into a buffer instead (the translator's mesh_lower.rs has
 * the layout; axm_mesh.h reads it back and makes stages of the kernels), with the translator's link "Local": each
 * threadgroup's block at the start of memory of its own. object_text NULL: a mesh function alone. The three texts
 * are the caller's to free(): *object (with an object function), *mesh, and *vertex, a vertex function the
 * translator would draw the block with, which this driver translates only to learn where the fragment function's
 * inputs lie. layout: nine numbers, struct axm_mesh_layout's. 0, or -1 with the reason.
 */
int axm_xlate_mesh(const char *object_text, const char *object_entry, const char *mesh_text, const char *mesh_entry,
                   char **object, char **mesh, char **vertex, uint32_t layout[9], char *err, size_t errlen);

/* An address in the translator's library once it is loaded (which build it is: axm_store.m), or NULL. */
const void *axm_xlate_image(void);

/*
 * The store of translations on disk (axm_store.h says what it is and when an entry is believed; axm_store.m).
 * axm_store_on: there is one for this process (never for root's). A key covers everything a translation depends
 * on. get: the two parts of the entry of a key, if there is one that passes every check. put: keeps them.
 */
#ifdef __OBJC__
@class NSData;
bool axm_store_on(void);
void axm_store_key(uint8_t key[32], uint32_t kind, NSData *bitcode, int stage, const struct axm_xlate_options *o, bool wants_json);
bool axm_store_get(const uint8_t key[32], uint32_t kind, NSData **a, NSData **b);
void axm_store_put(const uint8_t key[32], uint32_t kind, const void *a, size_t a_bytes, const void *b, size_t b_bytes);
/* Mesa's cache of what it compiled, in the store's folder: to be called before the Vulkan driver is brought up
 * (axm_store.m). axm_store_mesa_dir: where it is, or NULL when Mesa keeps nothing. */
void axm_store_mesa(const char *driver_path);
const char *axm_store_mesa_dir(void);
#endif

/* A whole library at once, through this project's reader of the container (tools/arcxe-xlate.m; the driver takes
 * one function at a time from Metal's library object instead).
 * 0 and the functions (each with SPIR-V, or with the reason it has none), or -1 with the reason in err if the
 * library cannot be read at all or the tools for it are not there. */
int  axm_translate_library(const void *metallib, size_t len, const struct axm_xlate_options *o, struct axm_shader **shaders,
                           unsigned int *count, char *err, size_t errlen);
void axm_translate_free(struct axm_shader *shaders, unsigned int count);
/* One function of a library by its name, of whatever kind (a [[visible]] one too), as LLVM assembly for the
 * caller to free(); `type` gets the container's number for its kind (0 vertex, 1 fragment, 2 kernel, others).
 * NULL with the reason. */
char *axm_library_text(const void *metallib, size_t len, const char *name, int *type, char *err, size_t errlen);

#endif
