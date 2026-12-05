/* SPDX-License-Identifier: MIT */
/*
 * arcxe-xlate: the Metal driver's way from Metal source to SPIR-V, on any Mac and without the card. It asks the
 * Mac's own Metal device to compile the source (Apple's compiler service), takes the library's container, and
 * runs the driver's three steps on it (metal/driver/axm_translate.m): the container's list of functions, the
 * system's LLVM for bitcode to assembly, the translator for assembly to SPIR-V and for the reflection. For each
 * function it writes <name>.ll, <name>.spv and <name>.json into a directory.
 *
 * For development: what the translator makes of a shader can be read (spirv-dis, spirv-val) before anything goes
 * to the card.
 *
 * Usage: arcxe-xlate <translator dylib> <source.metal> <outdir> [--stage-in <words,...>]
 *        (--stage-in: the stage input of the source's kernels, in the words of axm_translate.h)
 *        arcxe-xlate <translator dylib> <library.metallib> -
 *        (a library that is compiled already, a framework's own for one: every function of it through the
 *        translator, and a line for each that says whether it has SPIR-V or why not. Nothing is written: `-` is
 *        where the directory would be. Needs no Metal device.)
 *        arcxe-xlate <translator dylib> <library.metallib> <outdir> --link <function> <name>=<visible function>...
 *        (one function of a compiled library with the library's [[visible]] functions linked into it, as a
 *        pipeline's linked functions are: <name> is what the function calls, <visible function> what answers
 *        the call. Writes <function>.linked.ll and <function>.spv into the directory.)
 *        arcxe-xlate <translator dylib> <library.metallib> <outdir> --tables <function> <visible function>...
 *        (one function that reads visible function tables, with the functions a pipeline would link for them:
 *        writes each function's text, <function>.tables.ll and <function>.spv)
 *        arcxe-xlate <translator dylib> <library.metallib> <outdir> --mesh <mesh function> [<object function>]
 *        (a mesh function, alone or behind an object function, as the translator lowers them and as the driver
 *        makes stages of them: the kernels' and the vertex function's text, SPIR-V and reflection, and
 *        <mesh function>.mesh.spv and .task.spv, the stages)
 * Built by build/build_metal.sh as out/metal/arcxe-xlate (x86_64, because the translator is built for x86_64; it
 * runs under Rosetta on Apple silicon). The translator is given the switches the driver gives it.
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "axm_translate.h"
#include "axm_mesh.h"

static NSString *g_translator;

/* what axm_translate.m asks of the driver */
void axm_log(const char *fmt, ...) { (void)fmt; }
void axm_error(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
NSString *axm_trusted_library(NSString *name) { (void)name; return g_translator; }

int main(int argc, char **argv)
{
    /* (as the driver says on the card, whose Vulkan driver exports stencil: metal/driver/AXMDevice.m) */
    setenv("NVMTL_STENCIL_EXPORT_NATIVE", "1", 0);
    @autoreleasepool {
        /* a kernel's stage input, as the driver gives it to the translator (axm_translate.h): numbers with commas */
        static uint32_t stage_in[256];
        struct axm_xlate_options options = { 0 };

        if (argc == 6 && !strcmp(argv[4], "--stage-in")) {
            char *at = argv[5];

            while (*at && options.stage_in_words < 256) {
                stage_in[options.stage_in_words++] = (uint32_t)strtoul(at, &at, 0);
                if (*at == ',')
                    at++;
            }
            options.stage_in = stage_in;
        } else if (argc >= 7 && !strcmp(argv[4], "--link")) {
            NSData *library = [NSData dataWithContentsOfFile:@(argv[2]) options:NSDataReadingMappedIfSafe error:NULL];
            const char *symbols[16], *modules[16];
            char err[1024] = "", *text, *linked, *json = NULL;
            uint32_t *spirv = NULL;
            size_t bytes = 0, json_bytes = 0, n = 0;
            int type = -1;

            g_translator = [[NSURL fileURLWithPath:@(argv[1])] URLByStandardizingPath].path;
            if (!library || !(text = axm_library_text(library.bytes, library.length, argv[5], &type, err, sizeof(err)))) {
                fprintf(stderr, "%s: %s\n", argv[5], library ? err : "cannot read the library");
                return 1;
            }
            char *refs = axm_xlate_visible_refs(text, err, sizeof(err));
            printf("%s refers to: %s\n", argv[5], refs ? refs : err);
            free(refs);
            for (int i = 6; i < argc && n < 16; i++, n++) {
                char *eq = strchr(argv[i], '=');
                int kind = -1;

                if (!eq) {
                    fprintf(stderr, "not <name>=<visible function>: %s\n", argv[i]);
                    return 2;
                }
                *eq = 0;
                symbols[n] = argv[i];
                if (!(modules[n] = axm_library_text(library.bytes, library.length, eq + 1, &kind, err, sizeof(err)))) {
                    fprintf(stderr, "%s: %s\n", eq + 1, err);
                    return 1;
                }
                /* (the function's own name is what its text defines: for the link it is called what the caller calls it) */
                if (strcmp(eq + 1, argv[i])) {
                    NSString *m = [@(modules[n]) stringByReplacingOccurrencesOfString:[NSString stringWithFormat:@"@%s(", eq + 1]
                                                                     withString:[NSString stringWithFormat:@"@%s(", argv[i]]];
                    modules[n] = strdup(m.UTF8String);
                }
            }
            if (!(linked = axm_xlate_link(text, type, symbols, modules, n, err, sizeof(err)))) {
                fprintf(stderr, "not linked: %s\n", err);
                return 3;
            }
            [[NSFileManager defaultManager] createDirectoryAtPath:@(argv[3]) withIntermediateDirectories:YES attributes:nil error:NULL];
            [[NSData dataWithBytes:linked length:strlen(linked)] writeToFile:[NSString stringWithFormat:@"%s/%s.linked.ll", argv[3], argv[5]] atomically:NO];
            if (axm_xlate(argv[5], linked, type, NULL, &spirv, &bytes, &json, &json_bytes, err, sizeof(err))) {
                fprintf(stderr, "linked, NOT TRANSLATED: %s\n", err);
                return 3;
            }
            [[NSData dataWithBytes:spirv length:bytes] writeToFile:[NSString stringWithFormat:@"%s/%s.spv", argv[3], argv[5]] atomically:NO];
            printf("%s with %zu function(s) linked: stage %d, %zu bytes of SPIR-V\n", argv[5], n, type, bytes);
            return 0;
        } else if (argc >= 7 && !strcmp(argv[4], "--tables")) {
            /* arcxe-xlate <translator> <library.metallib> <outdir> --tables <function> <candidate>...: a function that
             * reads visible function tables, with the candidates a pipeline would link */
            NSData *library = [NSData dataWithContentsOfFile:@(argv[2]) options:NSDataReadingMappedIfSafe error:NULL];
            const char *symbols[16], *modules[16];
            char err[1024] = "", *text, *linked, *json = NULL;
            uint32_t *spirv = NULL;
            size_t bytes = 0, json_bytes = 0, n = 0;
            int type = -1, kind = -1;

            g_translator = [[NSURL fileURLWithPath:@(argv[1])] URLByStandardizingPath].path;
            if (!library || !(text = axm_library_text(library.bytes, library.length, argv[5], &type, err, sizeof(err)))) {
                fprintf(stderr, "%s: %s\n", argv[5], library ? err : "cannot read the library");
                return 1;
            }
            for (int i = 6; i < argc && n < 16; i++, n++) {
                symbols[n] = argv[i];
                if (!(modules[n] = axm_library_text(library.bytes, library.length, argv[i], &kind, err, sizeof(err)))) {
                    fprintf(stderr, "%s: %s\n", argv[i], err);
                    return 1;
                }
            }
            [[NSFileManager defaultManager] createDirectoryAtPath:@(argv[3]) withIntermediateDirectories:YES attributes:nil error:NULL];
            [[NSData dataWithBytes:text length:strlen(text)] writeToFile:[NSString stringWithFormat:@"%s/%s.ll", argv[3], argv[5]] atomically:NO];
            for (size_t i = 0; i < n; i++)
                [[NSData dataWithBytes:modules[i] length:strlen(modules[i])] writeToFile:[NSString stringWithFormat:@"%s/%s.ll", argv[3], symbols[i]] atomically:NO];
            if (!(linked = axm_xlate_link_tables(text, type, NULL, NULL, 0, symbols, modules, n, err, sizeof(err)))) {
                fprintf(stderr, "not linked: %s\n", err);
                return 3;
            }
            [[NSData dataWithBytes:linked length:strlen(linked)] writeToFile:[NSString stringWithFormat:@"%s/%s.tables.ll", argv[3], argv[5]] atomically:NO];
            if (axm_xlate(argv[5], linked, type, NULL, &spirv, &bytes, &json, &json_bytes, err, sizeof(err))) {
                fprintf(stderr, "linked, NOT TRANSLATED: %s\n", err);
                return 3;
            }
            [[NSData dataWithBytes:spirv length:bytes] writeToFile:[NSString stringWithFormat:@"%s/%s.spv", argv[3], argv[5]] atomically:NO];
            [[NSData dataWithBytes:json length:json_bytes] writeToFile:[NSString stringWithFormat:@"%s/%s.json", argv[3], argv[5]] atomically:NO];
            printf("%s with %zu candidate(s): stage %d, %zu bytes of SPIR-V\n", argv[5], n, type, bytes);
            return 0;
        } else if (argc >= 6 && !strcmp(argv[4], "--mesh")) {
            /* arcxe-xlate <translator> <library.metallib> <outdir> --mesh <mesh function> [<object function>]:
             * the two as the translator lowers them (kernels), each translated, with what it says of them */
            NSData *library = [NSData dataWithContentsOfFile:@(argv[2]) options:NSDataReadingMappedIfSafe error:NULL];
            char err[1024] = "", *mesh_text, *object_text = NULL, *o = NULL, *k = NULL, *v = NULL;
            uint32_t layout[9];
            int type = -1;

            g_translator = [[NSURL fileURLWithPath:@(argv[1])] URLByStandardizingPath].path;
            if (!library || !(mesh_text = axm_library_text(library.bytes, library.length, argv[5], &type, err, sizeof(err)))) {
                fprintf(stderr, "%s: %s\n", argv[5], library ? err : "cannot read the library");
                return 1;
            }
            printf("%s: kind %d\n", argv[5], type);
            if (argc > 6 && !(object_text = axm_library_text(library.bytes, library.length, argv[6], &type, err, sizeof(err)))) {
                fprintf(stderr, "%s: %s\n", argv[6], err);
                return 1;
            }
            [[NSFileManager defaultManager] createDirectoryAtPath:@(argv[3]) withIntermediateDirectories:YES attributes:nil error:NULL];
            [[NSData dataWithBytes:mesh_text length:strlen(mesh_text)] writeToFile:[NSString stringWithFormat:@"%s/%s.ll", argv[3], argv[5]] atomically:NO];
            if (object_text)
                [[NSData dataWithBytes:object_text length:strlen(object_text)] writeToFile:[NSString stringWithFormat:@"%s/%s.ll", argv[3], argv[6]] atomically:NO];
            if (axm_xlate_mesh(object_text, argc > 6 ? argv[6] : NULL, mesh_text, argv[5], &o, &k, &v, layout, err, sizeof(err))) {
                fprintf(stderr, "not lowered: %s\n", err);
                return 3;
            }
            printf("layout: nv %u np %u k %u vs %u ps %u idx_off %u block %u tr %u rs %u\n", layout[0], layout[1], layout[2], layout[3],
                   layout[4], layout[5], layout[6], layout[7], layout[8]);
            /* (the vertex function first: the stages are made with what it says of the mesh's values) */
            const struct { const char *suffix, *text; int stage; } parts[3] = { { "vertex", v, 0 }, { "object", o, 2 }, { "kernel", k, 2 } };
            struct axm_mesh_plan plan;
            memset(&plan, 0, sizeof(plan));
            memcpy(&plan.layout, layout, sizeof(plan.layout));
            plan.object = o != NULL;
            for (int i = 0; i < 3; i++) {
                uint32_t *spirv = NULL;
                size_t bytes = 0, json_bytes = 0;
                char *json = NULL;

                if (!parts[i].text)
                    continue;
                [[NSData dataWithBytes:parts[i].text length:strlen(parts[i].text)]
                    writeToFile:[NSString stringWithFormat:@"%s/%s.%s.ll", argv[3], argv[5], parts[i].suffix] atomically:NO];
                if (axm_xlate(argv[5], parts[i].text, parts[i].stage, NULL, &spirv, &bytes, &json, &json_bytes, err, sizeof(err))) {
                    printf("%s: lowered, NOT TRANSLATED: %s\n", parts[i].suffix, err);
                    continue;
                }
                [[NSData dataWithBytes:spirv length:bytes] writeToFile:[NSString stringWithFormat:@"%s/%s.%s.spv", argv[3], argv[5], parts[i].suffix] atomically:NO];
                [[NSData dataWithBytes:json length:json_bytes] writeToFile:[NSString stringWithFormat:@"%s/%s.%s.json", argv[3], argv[5], parts[i].suffix] atomically:NO];
                printf("%s: %zu bytes of SPIR-V, %zu of reflection\n", parts[i].suffix, bytes, json_bytes);
                if (i == 0) {
                    if (axm_mesh_outputs(spirv, bytes, &plan, err, sizeof(err))) {
                        printf("the mesh's values: %s\n", err);
                        return 3;
                    }
                    continue;
                }
                /* the stage the driver makes of the kernel (axm_mesh.h) */
                size_t stage_bytes = 0;
                uint32_t *stage = axm_mesh_fit(spirv, bytes, &plan, i == 1, i == 1 ? 0 : 48, &stage_bytes, err, sizeof(err));
                if (!stage) {
                    printf("%s: NO STAGE: %s\n", parts[i].suffix, err);
                    continue;
                }
                [[NSData dataWithBytes:stage length:stage_bytes]
                    writeToFile:[NSString stringWithFormat:@"%s/%s.%s.spv", argv[3], argv[5], i == 1 ? "task" : "mesh"] atomically:NO];
                printf("%s: a %s stage of %zu bytes\n", parts[i].suffix, i == 1 ? "task" : "mesh", stage_bytes);
            }
            return 0;
        } else if (argc != 4) {
            fprintf(stderr, "usage: arcxe-xlate <libnvmtl_translate.dylib> <source.metal> <outdir> [--stage-in <words,...>]\n");
            return 2;
        }
        g_translator = [[NSURL fileURLWithPath:@(argv[1])] URLByStandardizingPath].path;
        NSError *error = nil;
        if ([@(argv[2]) hasSuffix:@".metallib"]) {
            NSData *library = [NSData dataWithContentsOfFile:@(argv[2]) options:NSDataReadingMappedIfSafe error:&error];
            struct axm_shader *made = NULL;
            unsigned int n = 0, with = 0, by_stage[3] = { 0 };
            char why[1024] = "";

            if (!library) {
                fprintf(stderr, "cannot read %s\n", argv[2]);
                return 1;
            }
            /*
             * A framework's library may be several in one file (Core Animation's is: a list as of a universal
             * binary, big-endian, of one library of AIR and one compiled for each GPU of Apple's): the one that
             * is AIR is the one that begins with "MTLB".
             */
            const uint8_t *bytes = library.bytes;
            size_t at = 0, length = library.length;
            if (length >= 8 && bytes[0] == 0xca && bytes[1] == 0xfe && bytes[2] == 0xba && bytes[3] == 0xbe) {
                const uint32_t slices = (uint32_t)bytes[4] << 24 | (uint32_t)bytes[5] << 16 | (uint32_t)bytes[6] << 8 | bytes[7];

                for (uint32_t i = 0; i < slices && 8 + 20 * (size_t)(i + 1) <= length; i++) {
                    const uint8_t *e = bytes + 8 + 20 * (size_t)i;
                    const size_t off = (size_t)e[8] << 24 | (size_t)e[9] << 16 | (size_t)e[10] << 8 | e[11];
                    const size_t size = (size_t)e[12] << 24 | (size_t)e[13] << 16 | (size_t)e[14] << 8 | e[15];

                    if (off <= length && size <= length - off && size >= 4 && !memcmp(bytes + off, "MTLB", 4)) {
                        printf("(a file of %u libraries: the one of AIR is %zu bytes at %zu)\n", slices, size, off);
                        at = off;
                        length = size;
                        break;
                    }
                }
            }
            if (axm_translate_library(bytes + at, length, NULL, &made, &n, why, sizeof(why))) {
                fprintf(stderr, "not translated: %s\n", why);
                return 1;
            }
            for (unsigned int i = 0; i < n; i++) {
                with += made[i].spirv != NULL;
                if (made[i].stage >= 0 && made[i].stage < 3)
                    by_stage[made[i].stage]++;
                if (made[i].spirv)
                    printf("%s: stage %d, %zu bytes of SPIR-V\n", made[i].name, made[i].stage, made[i].bytes);
                else
                    printf("%s: stage %d, NOT TRANSLATED: %s\n", made[i].name, made[i].stage, made[i].error);
            }
            printf("%u functions (%u vertex, %u fragment, %u kernel): %u have SPIR-V, %u have not\n", n, by_stage[0], by_stage[1], by_stage[2],
                   with, n - with);
            axm_translate_free(made, n);
            return with == n ? 0 : 3;
        }
        NSString *source = [NSString stringWithContentsOfFile:@(argv[2]) encoding:NSUTF8StringEncoding error:&error];
        if (!source) {
            fprintf(stderr, "cannot read %s\n", argv[2]);
            return 1;
        }
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) {
            fprintf(stderr, "this Mac has no Metal device to compile with\n");
            return 1;
        }
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        if (!lib) {
            fprintf(stderr, "the source does not compile: %s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        const SEL contents = sel_registerName("libraryDataContents");
        if (![(id)lib respondsToSelector:contents]) {
            fprintf(stderr, "Metal's library of class %s does not give its contents\n", object_getClassName(lib));
            return 1;
        }
        NSData *metallib = ((id (*)(id, SEL))objc_msgSend)(lib, contents);
        struct axm_shader *shaders = NULL;
        unsigned int count = 0;
        char err[1024] = "";

        setenv("ARCXE_METAL_DUMP", argv[3], 1);
        [[NSFileManager defaultManager] createDirectoryAtPath:@(argv[3]) withIntermediateDirectories:YES attributes:nil error:NULL];
        [metallib writeToFile:[@(argv[3]) stringByAppendingPathComponent:@"library.metallib"] atomically:NO];
        if (axm_translate_library(metallib.bytes, metallib.length, options.stage_in_words ? &options : NULL, &shaders, &count, err, sizeof(err))) {
            fprintf(stderr, "not translated: %s\n", err);
            return 1;
        }
        for (unsigned int i = 0; i < count; i++)
            printf("%s: stage %d, %zu bytes of SPIR-V, %zu of reflection\n", shaders[i].name, shaders[i].stage, shaders[i].bytes,
                   shaders[i].reflection_bytes);
        axm_translate_free(shaders, count);
    }
    return 0;
}
