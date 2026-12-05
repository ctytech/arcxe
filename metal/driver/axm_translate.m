/* SPDX-License-Identifier: MIT */
/*
 * See axm_translate.h. Three steps, of which only the first is this project's own work:
 *
 *   1. The container. A Metal library ("MTLB") is a header, a list of functions (name, kind, where its bitcode
 *      is) and the bitcode of each: one LLVM module per function. axm_mtlb.h reads the list.
 *   2. Bitcode to LLVM assembly. AIR is LLVM bitcode in the dialect of Apple's Metal compiler. macOS has that
 *      compiler's LLVM as a library (GPUCompiler.framework, the one Metal's own compiler service uses), and it
 *      has LLVM's C interface: the module is parsed and printed with it. So the text is printed by the LLVM that
 *      wrote the bitcode, and nothing has to be shipped for it. LLVM's default answer to an error in its input
 *      is to end the process, so a handler of this file's takes the errors instead.
 *   3. LLVM assembly to SPIR-V: libnvmtl_translate.dylib beside the driver (translator/, LGPL-3.0-or-later,
 *      metal2vulkan with NullMoth's changes; a library of its own, loaded here and not linked into the driver).
 *
 * ARCXE_METAL_DUMP=<directory> writes each function's assembly and SPIR-V there (<name>.ll, <name>.spv), and the
 * assembly of one that was not translated as <name>.refused-<n>.ll (AXMLibrary.m).
 */
#import "AXMDriver.h"
#import "axm_translate.h"
#import "axm_mtlb.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* --- 2. the system's LLVM ------------------------------------------------------------------------------------ */

#define GPU_COMPILER "/System/Library/PrivateFrameworks/GPUCompiler.framework/GPUCompiler"

typedef void *LLVMRef;

static struct {
    LLVMRef (*ContextCreate)(void);
    void (*ContextDispose)(LLVMRef);
    void (*ContextSetDiagnosticHandler)(LLVMRef, void (*)(LLVMRef, void *), void *);
    LLVMRef (*CreateMemoryBufferWithMemoryRangeCopy)(const char *, size_t, const char *);
    void (*DisposeMemoryBuffer)(LLVMRef);
    int (*ParseBitcodeInContext2)(LLVMRef, LLVMRef, LLVMRef *);
    char *(*PrintModuleToString)(LLVMRef);
    void (*DisposeModule)(LLVMRef);
    int (*GetDiagInfoSeverity)(LLVMRef);
    char *(*GetDiagInfoDescription)(LLVMRef);
    void (*DisposeMessage)(char *);
    const char *missing;
} llvm;

static struct {
    int (*translate)(const char *ll, const char *stage, uint8_t **out, size_t *len, char *err, size_t errlen);
    int (*reflect)(const char *ll, const char *stage, uint8_t **out, size_t *len, char *err, size_t errlen);
    int (*translate_samplers)(const char *ll, const char *stage, const char *json, uint8_t **out, size_t *len, char *err, size_t errlen);
    void (*set_caps)(uint32_t caps);
    void (*set_threadgroup_lengths)(const uint32_t *lengths, uint32_t count);
    void (*set_raster_sample_count)(uint32_t samples);      /* (a translator without it: every function is told 1) */
    uint32_t (*set_kernel_stage_in)(const uint32_t *words, uint32_t count);     /* (1: taken; without it: no stage input) */
    void (*free)(uint8_t *p, size_t len);
    /* (a function that calls visible functions by name, and the modules that define them: axm_xlate_link) */
    int (*visible_refs)(const char *ll, uint8_t **out, size_t *len, char *err, size_t errlen);
    int (*link_visible)(const char *ll, const char *stage, const char *const *symbols, const char *const *modules, size_t n,
                        uint8_t **out, size_t *len, char *err, size_t errlen);
    /* (a function that reads function tables filled at run time: axm_xlate_link_tables) */
    int (*link_runtime)(const char *ll, const char *stage, const char *const *refs, const char *const *ref_mods, size_t nref,
                        const char *const *cands, const char *const *cand_mods, size_t ncand, uint8_t **out, size_t *len, char *err, size_t errlen);
    /* (a mesh function and its object function made kernels: axm_xlate_mesh) */
    int (*lower_mesh2)(const char *obj_ll, const char *obj_entry, const char *ll, const char *entry, uint32_t mode, uint32_t cap,
                       uint8_t **out_o, size_t *out_o_len, uint8_t **out_k, size_t *out_k_len, uint8_t **out_v, size_t *out_v_len,
                       uint32_t *layout, char *err, size_t errlen);
    const char *why_not;
} xl;

static void load_once(void)
{
    void *h = dlopen(GPU_COMPILER, RTLD_NOW | RTLD_LOCAL);

    if (!h) {
        llvm.missing = "GPUCompiler.framework";
    } else {
#define SYM(name) if (!(llvm.name = dlsym(h, "LLVM" #name)) && !llvm.missing) llvm.missing = "LLVM" #name;
        SYM(ContextCreate) SYM(ContextDispose) SYM(ContextSetDiagnosticHandler) SYM(CreateMemoryBufferWithMemoryRangeCopy)
        SYM(DisposeMemoryBuffer) SYM(ParseBitcodeInContext2) SYM(PrintModuleToString) SYM(DisposeModule)
        SYM(GetDiagInfoSeverity) SYM(GetDiagInfoDescription) SYM(DisposeMessage)
#undef SYM
    }
    /*
     * The translator as the reference's plugin uses it reaches a shader's textures through a table and one heap of
     * all textures (a set and a buffer of its own that the plugin fills). This driver binds each argument where the
     * translator's documented layout puts it (translator/translator/docs/REFLECTION.md: buffers at binding n,
     * textures at 32 + n, samplers at 160 + n, written textures at 480 + n), which is what the translator does with
     * this switch of its own. It reads it once, at its first translation.
     */
    setenv("NVMTL_NO_BINDLESS_ALL", "1", 1);
    /*
     * What an argument buffer names is another matter: there the heap is how the translator's shaders reach
     * textures, and this driver has that heap (AXMArgument.m). A sampler in an argument buffer the translator
     * reads from the heap only when it must, and otherwise leaves as a binding of the function's own set, which a
     * driver can only fill from the buffer's bytes when a draw is encoded. With this switch of its own it reads
     * every such sampler from the heap, when the card runs the draw, as Metal does.
     */
    setenv("NVMTL_ARGBUF_SAMPLERS", "1", 1);
    /* The same for an array of textures and for a written texture that are members of an argument buffer: a
     * switch this project added to the translator (NOTICE). */
    setenv("NVMTL_ARGBUF_HEAP_MEMBERS", "1", 1);
    NSString *path = axm_trusted_library(@"libnvmtl_translate.dylib");
    if (!path) {
        xl.why_not = "this driver bundle has no shader translator (libnvmtl_translate.dylib)";
    } else if (!(h = dlopen(path.fileSystemRepresentation, RTLD_NOW | RTLD_LOCAL))) {
        xl.why_not = "the shader translator does not load";
        axm_error("%s", dlerror());
    } else {
        xl.translate = dlsym(h, "nvmtl_translate");
        xl.reflect = dlsym(h, "nvmtl_reflect");
        xl.free = dlsym(h, "nvmtl_translate_free");
        xl.set_caps = dlsym(h, "nvmtl_translate_set_caps");
        xl.set_threadgroup_lengths = dlsym(h, "nvmtl_translate_set_threadgroup_lengths");
        xl.translate_samplers = dlsym(h, "nvmtl_translate_samplers");
        xl.set_raster_sample_count = dlsym(h, "nvmtl_translate_set_raster_sample_count");
        xl.set_kernel_stage_in = dlsym(h, "nvmtl_translate_set_kernel_stage_in");
        xl.visible_refs = dlsym(h, "nvmtl_visible_refs");
        xl.link_visible = dlsym(h, "nvmtl_link_visible");
        xl.lower_mesh2 = dlsym(h, "nvmtl_lower_mesh2");
        xl.link_runtime = dlsym(h, "nvmtl_link_runtime");
        if (!xl.translate || !xl.reflect || !xl.free || !xl.set_caps || !xl.set_threadgroup_lengths || !xl.translate_samplers)
            xl.why_not = "the shader translator has not the six functions this driver calls";
        else
            /* 1 and 2: a texture a kernel writes or reads as storage is declared without a format, because the
             * format is the bound texture's and not known here (the card reads and writes storage images without
             * one: asked for when the device is made). 4: there are no rasterization rate maps. 8: the heap of all
             * textures has an empty texture of each kind in its slots 1 to 5, and a number of 0 in an argument
             * buffer ("no texture") is to read the one of the kind the function declares (AXMArgument.m). */
            xl.set_caps(1 | 2 | 4 | 8);
    }
}

struct diag {
    bool error;
    char text[256];
};

/* (severity 0 is an error; warnings and remarks are let go) */
static void on_diagnostic(LLVMRef info, void *ctx)
{
    struct diag *d = ctx;

    if (llvm.GetDiagInfoSeverity(info) != 0 || d->error)
        return;
    char *text = llvm.GetDiagInfoDescription(info);
    d->error = true;
    snprintf(d->text, sizeof(d->text), "%s", text ? text : "an error without a description");
    if (text)
        llvm.DisposeMessage(text);
}

/* A function's bitcode as LLVM assembly; the caller frees it with free(). */
static char *air_to_text(const void *bitcode, size_t len, char *err, size_t errlen)
{
    struct diag d = { 0 };
    LLVMRef ctx = llvm.ContextCreate(), buf, mod = NULL;
    char *text = NULL;

    llvm.ContextSetDiagnosticHandler(ctx, on_diagnostic, &d);
    buf = llvm.CreateMemoryBufferWithMemoryRangeCopy(bitcode, len, "air");
    if (llvm.ParseBitcodeInContext2(ctx, buf, &mod) || d.error || !mod) {
        snprintf(err, errlen, "the function's bitcode is not a module the system's LLVM reads: %s",
                 d.error ? d.text : "no reason given");
    } else {
        char *printed = llvm.PrintModuleToString(mod);

        if (printed) {
            text = strdup(printed);
            llvm.DisposeMessage(printed);
        }
        if (!text)
            snprintf(err, errlen, "the system's LLVM printed nothing for the function");
    }
    if (mod)
        llvm.DisposeModule(mod);
    llvm.DisposeMemoryBuffer(buf);
    llvm.ContextDispose(ctx);
    return text;
}

/* --- the steps ----------------------------------------------------------------------------------------------- */

static void dump(const char *name, const char *ext, const void *data, size_t len)
{
    const char *dir = getenv("ARCXE_METAL_DUMP");
    char path[1024];
    FILE *f;

    if (!dir || !dir[0] || !name || strchr(name, '/') || !data)
        return;
    snprintf(path, sizeof(path), "%s/%s.%s", dir, name, ext);
    if ((f = fopen(path, "wb"))) {
        fwrite(data, 1, len, f);
        fclose(f);
    }
}

int axm_xlate_ready(char *err, size_t errlen)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;

    pthread_once(&once, load_once);
    if (llvm.missing) {
        snprintf(err, errlen, "the system's Metal compiler library has no %s: AIR cannot be read on this macOS", llvm.missing);
        return -1;
    }
    if (xl.why_not) {
        snprintf(err, errlen, "%s: Metal shaders cannot be turned into SPIR-V", xl.why_not);
        return -1;
    }
    return 0;
}

const void *axm_xlate_image(void)
{
    char err[128];

    return axm_xlate_ready(err, sizeof(err)) ? NULL : (const void *)xl.translate;
}

char *axm_air_text(const void *bitcode, size_t len, char *err, size_t errlen)
{
    if (axm_xlate_ready(err, errlen))
        return NULL;
    return air_to_text(bitcode, len, err, errlen);
}

/* What the translator hands out, as a string of the caller's to free(). */
static char *xl_string(uint8_t *out, size_t len)
{
    char *copy = out ? malloc(len + 1) : NULL;

    if (copy) {
        memcpy(copy, out, len);
        copy[len] = 0;
    }
    if (out)
        xl.free(out, len);
    return copy;
}

char *axm_xlate_visible_refs(const char *text, char *err, size_t errlen)
{
    uint8_t *out = NULL;
    size_t len = 0;

    if (axm_xlate_ready(err, errlen))
        return NULL;
    if (!xl.visible_refs || !xl.link_visible) {
        snprintf(err, errlen, "the shader translator of this bundle links no visible functions");
        return NULL;
    }
    err[0] = 0;
    if (xl.visible_refs(text, &out, &len, err, errlen) || !out) {
        if (!err[0])
            snprintf(err, errlen, "the translator did not say which visible functions the function calls");
        return NULL;
    }
    return xl_string(out, len);
}

char *axm_xlate_link(const char *text, int stage, const char *const *symbols, const char *const *modules, size_t n,
                     char *err, size_t errlen)
{
    static const char *const stage_name[3] = { "vertex", "fragment", "kernel" };
    uint8_t *out = NULL;
    size_t len = 0;

    if (stage < 0 || stage > 2) {
        snprintf(err, errlen, "not a vertex, fragment or kernel function");
        return NULL;
    }
    if (axm_xlate_ready(err, errlen))
        return NULL;
    if (!xl.link_visible) {
        snprintf(err, errlen, "the shader translator of this bundle links no visible functions");
        return NULL;
    }
    err[0] = 0;
    if (xl.link_visible(text, stage_name[stage], symbols, modules, n, &out, &len, err, errlen) || !out || !len) {
        if (!err[0])
            snprintf(err, errlen, "the translator did not link the visible functions");
        if (out)
            xl.free(out, len);
        return NULL;
    }
    /* (the translator's text ends in a NUL of its own, which the length counts) */
    return xl_string(out, len);
}

char *axm_xlate_link_tables(const char *text, int stage, const char *const *ref_symbols, const char *const *ref_modules, size_t nrefs,
                            const char *const *symbols, const char *const *modules, size_t n, char *err, size_t errlen)
{
    static const char *const stage_name[3] = { "vertex", "fragment", "kernel" };
    uint8_t *out = NULL;
    size_t len = 0;

    if (stage < 0 || stage > 2) {
        snprintf(err, errlen, "not a vertex, fragment or kernel function");
        return NULL;
    }
    if (axm_xlate_ready(err, errlen))
        return NULL;
    if (!xl.link_runtime) {
        snprintf(err, errlen, "the shader translator of this bundle links no function tables");
        return NULL;
    }
    err[0] = 0;
    if (xl.link_runtime(text, stage_name[stage], ref_symbols, ref_modules, nrefs, symbols, modules, n, &out, &len, err, errlen) || !out || !len) {
        if (!err[0])
            snprintf(err, errlen, "the translator did not link the function tables");
        if (out)
            xl.free(out, len);
        return NULL;
    }
    return xl_string(out, len);
}

int axm_xlate_mesh(const char *object_text, const char *object_entry, const char *mesh_text, const char *mesh_entry,
                   char **object, char **mesh, char **vertex, uint32_t layout[9], char *err, size_t errlen)
{
    const uint32_t mode = 3, cap = 0;       /* (the translator's Link::Local, which has no cap) */
    uint8_t *o = NULL, *k = NULL, *v = NULL;
    size_t o_len = 0, k_len = 0, v_len = 0;

    *object = *mesh = *vertex = NULL;
    if (axm_xlate_ready(err, errlen))
        return -1;
    if (!xl.lower_mesh2) {
        snprintf(err, errlen, "the shader translator of this bundle lowers no mesh functions");
        return -1;
    }
    err[0] = 0;
    memset(layout, 0, 9 * sizeof(uint32_t));
    if (xl.lower_mesh2(object_text, object_entry, mesh_text, mesh_entry, mode, cap, &o, &o_len, &k, &k_len, &v, &v_len, layout, err, errlen) ||
        !k || !v || (object_text && !o)) {
        if (!err[0])
            snprintf(err, errlen, "the translator did not lower the mesh function");
        if (o)
            xl.free(o, o_len);
        if (k)
            xl.free(k, k_len);
        if (v)
            xl.free(v, v_len);
        return -1;
    }
    *object = o ? xl_string(o, o_len) : NULL;
    *mesh = xl_string(k, k_len);
    *vertex = xl_string(v, v_len);
    return 0;
}

int axm_xlate(const char *name, const char *text, int stage, const struct axm_xlate_options *o, uint32_t **spirv, size_t *bytes,
              char **json, size_t *json_bytes, char *err, size_t errlen)
{
    static const char *const stage_name[3] = { "vertex", "fragment", "kernel" };
    uint8_t *out = NULL, *refl = NULL;
    size_t len = 0, refl_len = 0;
    int ret = -1, rc;
    bool staged = false;

    *spirv = NULL;
    *bytes = 0;
    if (json) {
        *json = NULL;
        *json_bytes = 0;
    }
    if (stage < 0 || stage > 2) {
        snprintf(err, errlen, "not a vertex, fragment or kernel function");
        return -1;
    }
    if (axm_xlate_ready(err, errlen))
        return -1;
    err[0] = 0;
    /* (the lengths are the translator's for this thread, until they are taken away again) */
    if (o && o->threadgroup_lengths)
        xl.set_threadgroup_lengths(o->threadgroup_lengths, o->threadgroup_count);
    if (o && o->raster_samples && xl.set_raster_sample_count)
        xl.set_raster_sample_count(o->raster_samples);
    /* (the stage input is the translator's for this thread too, for the translation and for the reflection) */
    if (o && o->stage_in_words) {
        if (!xl.set_kernel_stage_in || !xl.set_kernel_stage_in(o->stage_in, o->stage_in_words)) {
            snprintf(err, errlen, "the kernel's stage input has a format, a step function or a count the translator does not take");
            if (o->threadgroup_lengths)
                xl.set_threadgroup_lengths(NULL, 0);
            if (o->raster_samples && xl.set_raster_sample_count)
                xl.set_raster_sample_count(0);
            return -1;
        }
        staged = true;
    }
    if (o && o->samplers_json)
        rc = xl.translate_samplers(text, stage_name[stage], o->samplers_json, &out, &len, err, errlen);
    else
        rc = xl.translate(text, stage_name[stage], &out, &len, err, errlen);
    if (o && o->threadgroup_lengths)
        xl.set_threadgroup_lengths(NULL, 0);
    if (o && o->raster_samples && xl.set_raster_sample_count)
        xl.set_raster_sample_count(0);
    if (rc || !out || !len || (len & 3)) {
        if (!err[0])
            snprintf(err, errlen, "the translator gave no SPIR-V");
        goto done;
    }
    /* what the function's arguments are, and where the translator put each */
    if (json && (xl.reflect(text, stage_name[stage], &refl, &refl_len, err, errlen) || !refl || !refl_len)) {
        if (!err[0])
            snprintf(err, errlen, "the translator gave no reflection");
        goto done;
    }
    if (!(*spirv = malloc(len)) || (json && !(*json = malloc(refl_len + 1)))) {
        free(*spirv);
        *spirv = NULL;
        snprintf(err, errlen, "no memory");
        goto done;
    }
    memcpy(*spirv, out, len);
    *bytes = len;
    if (json) {
        memcpy(*json, refl, refl_len);
        (*json)[refl_len] = 0;
        *json_bytes = refl_len;
    }
    dump(name, "spv", out, len);
    dump(name, "json", refl, refl_len);
    ret = 0;
done:
    if (staged)
        xl.set_kernel_stage_in(NULL, 0);
    if (out)
        xl.free(out, len);
    if (refl)
        xl.free(refl, refl_len);
    return ret;
}

/* --- a whole library ------------------------------------------------------------------------------------------ */

int axm_translate_library(const void *metallib, size_t len, const struct axm_xlate_options *o, struct axm_shader **shaders,
                          unsigned int *count, char *err, size_t errlen)
{
    struct axm_mtlb_function *f = NULL;
    struct axm_shader *s;
    unsigned int n = 0, made = 0;

    *shaders = NULL;
    *count = 0;
    if (axm_xlate_ready(err, errlen))
        return -1;
    if (axm_mtlb_functions(metallib, len, &f, &n, err, errlen))
        return -1;
    if (!(s = calloc(n, sizeof(*s)))) {
        free(f);
        snprintf(err, errlen, "no memory");
        return -1;
    }
    for (unsigned int i = 0; i < n; i++) {
        char why[400] = "";
        char *text;

        if (f[i].type < 0 || f[i].type > 2)
            continue;                   /* not a vertex, fragment or kernel function: nothing a pipeline is made of */
        snprintf(s[made].name, sizeof(s[made].name), "%s", f[i].name);
        s[made].stage = f[i].type;
        text = air_to_text((const uint8_t *)metallib + f[i].bitcode, (size_t)f[i].size, why, sizeof(why));
        if (text)
            dump(f[i].name, "ll", text, strlen(text));
        /* (a kernel's stage input is only a kernel's) */
        if (!text || axm_xlate(f[i].name, text, f[i].type, f[i].type == 2 ? o : NULL, &s[made].spirv, &s[made].bytes, &s[made].reflection,
                               &s[made].reflection_bytes, why, sizeof(why))) {
            /* this function cannot be used; the library's others can */
            snprintf(s[made].error, sizeof(s[made].error), "%s", why[0] ? why : "the translator gave no SPIR-V");
            free(text);
            made++;
            continue;
        }
        s[made].text = text;
        made++;
    }
    free(f);
    if (!made) {
        free(s);
        snprintf(err, errlen, "the library has no vertex, fragment or kernel function");
        return -1;
    }
    *shaders = s;
    *count = made;
    return 0;
}

char *axm_library_text(const void *metallib, size_t len, const char *name, int *type, char *err, size_t errlen)
{
    struct axm_mtlb_function *f = NULL;
    unsigned int n = 0;
    char *text = NULL;

    if (axm_xlate_ready(err, errlen) || axm_mtlb_functions(metallib, len, &f, &n, err, errlen))
        return NULL;
    snprintf(err, errlen, "the library has no function %s", name);
    for (unsigned int i = 0; i < n && !text; i++) {
        if (strcmp(f[i].name, name))
            continue;
        if (type)
            *type = f[i].type;
        text = air_to_text((const uint8_t *)metallib + f[i].bitcode, (size_t)f[i].size, err, errlen);
    }
    free(f);
    return text;
}

void axm_translate_free(struct axm_shader *shaders, unsigned int count)
{
    for (unsigned int i = 0; i < count; i++) {
        free(shaders[i].spirv);
        free(shaders[i].reflection);
        free(shaders[i].text);
    }
    free(shaders);
}
