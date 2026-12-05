/* SPDX-License-Identifier: MIT */
/*
 * What the parts of tools/arcxe-metal share: the checks, a device and a queue, and the few steps every part
 * repeats (a library from source, a texture, a command buffer committed and waited for, a texture read back).
 *
 * The rule of every part: only the public Metal interface, and the same program must pass on Apple's own device
 * (arcxe-metal --ref, on any Mac) and on the card. A check that fails on Apple's device is a wrong check. Where
 * Metal defines the result exactly the check is exact; where it does not (filtering, blending, depth precision)
 * the check states its tolerance. Each part also records what it read back (amt_record), so that the results of
 * two machines can be compared value for value (tests/metal/compare.py).
 */
#ifndef AMT_H
#define AMT_H

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct amt {
    id<MTLDevice> dev;
    id<MTLCommandQueue> queue;
    bool ref;                   /* a device of Apple's (--ref), not the card */
};

extern int g_checks, g_failed, g_verbose;

void amt_check(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define CHECK(cond, ...)    amt_check(!!(cond), __VA_ARGS__)
/* a step the rest of the function cannot go on without */
#define NEED(cond, ...)     do { int ok_ = !!(cond); amt_check(ok_, __VA_ARGS__); if (!ok_) return false; } while (0)
/* something this device says it has not: said, not counted */
void amt_skip(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/* a line of information, with -v */
void amt_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/*
 * For what Metal announces only through a GPU family and has no property of its own for (threadgroups of unequal
 * sizes, for one): true if the device is of such a family (`by_family`), and also if the run was started with
 * --unannounced, which tries what a device does not announce. Otherwise it says that the test is skipped.
 * The card's driver claims no family until every part of one is there, so this is how its tests still run.
 */
extern int g_amt_unannounced;
bool amt_announced(struct amt *t, bool by_family, const char *what);

double amt_ms(void);

/* Whether the test of this name is to run (--sub <text>: only those whose name contains the text). */
extern const char *g_amt_filter;
bool amt_want(const char *name);

/* A library from Metal source; nil (and a failed check that names `what`) if it does not compile. */
id<MTLLibrary> amt_library(struct amt *t, NSString *source, const char *what);
/* A render pipeline state of two functions of a library, for one colour attachment of `format`, with an optional
 * vertex descriptor; nil and a failed check if there is none. */
id<MTLRenderPipelineState> amt_pipeline(struct amt *t, id<MTLLibrary> lib, NSString *vs, NSString *fs, MTLPixelFormat format,
                                        MTLVertexDescriptor *vd, const char *what);
id<MTLComputePipelineState> amt_compute_pipeline(struct amt *t, id<MTLLibrary> lib, NSString *name, const char *what);

/* A 2D texture, one level, private storage. */
id<MTLTexture> amt_texture2d(struct amt *t, MTLPixelFormat format, NSUInteger w, NSUInteger h, MTLTextureUsage usage);
/* A render pass that clears `target` (level 0, slice 0) to r,g,b,a and stores. */
MTLRenderPassDescriptor *amt_pass(id<MTLTexture> target, double r, double g, double b, double a);

/* Commits and waits; a failed check that names `what` unless the command buffer completed without an error. */
bool amt_commit_wait(id<MTLCommandBuffer> cb, const char *what);

/*
 * The bytes of one level and slice of a texture, read back by a blit into a shared buffer: width * height * depth *
 * bytes_per_pixel bytes, rows tightly packed. nil and a failed check if it cannot be read.
 */
NSData *amt_read(struct amt *t, id<MTLTexture> tex, NSUInteger level, NSUInteger slice, NSUInteger bytes_per_pixel, const char *what);

/* How many of n bytes differ by more than tol; *worst (if not NULL) takes the largest difference. */
size_t amt_diff_u8(const uint8_t *a, const uint8_t *b, size_t n, int tol, int *worst);
/* The same for 32-bit floats, absolute difference; a NaN on one side only counts as a difference. */
size_t amt_diff_f32(const float *a, const float *b, size_t n, float tol, float *worst);

/*
 * Records a result under a name for the comparison between two machines (--record <file>):
 *   kind 'B'  bytes that Metal defines exactly: compared for equality
 *   kind 'U'  unsigned bytes compared with tolerance tol (0 to 255) per byte
 *   kind 'F'  32-bit floats compared with absolute tolerance tol
 *   kind 'P'  the bytes of a picture a framework drew from a scene: as 'U', but 1 in 100 of them may be further
 *             apart (pixels on the edge of a shape or of a texel; tests/metal/compare.py says why)
 * A name must be recorded once per run; without --record this does nothing.
 */
void amt_record(const char *name, char kind, double tol, const void *data, size_t bytes);
bool amt_record_open(const char *path);
void amt_record_close(void);

/* The parts. Each returns false only if it could not run at all; what it checked is in the counts. */
bool amt_part_bind(struct amt *t);      /* buffers as shader arguments, vertex layouts, indexed and instanced draws */
bool amt_part_texture(struct amt *t);   /* textures and samplers in shaders, mipmaps, pixel formats */
bool amt_part_raster(struct amt *t);    /* depth and stencil, blending, culling, viewports, several attachments, MSAA */
bool amt_part_compute(struct amt *t);   /* compute pipelines and dispatches */
bool amt_part_blit(struct amt *t);      /* the blit encoder, CPU reads and writes, handlers, status and errors */
bool amt_part_gaps(struct amt *t);      /* what the driver could not do, or had never run */
bool amt_part_every(struct amt *t);     /* what every Metal device has: constants, reflection, heaps, ... */
bool amt_part_argbuf(struct amt *t);    /* argument buffers: encoders and their layout, render, compute, nested, arrays */
bool amt_part_caps(struct amt *t);      /* what the device says of itself against what it does */
bool amt_part_family(struct amt *t);    /* what the GPU families above Common1 add: several viewports, layered passes, ... */
bool amt_part_apps(struct amt *t);      /* what programs nobody here wrote asked: a pointer that walks a buffer, linked functions, ... */
bool amt_part_metal3(struct amt *t);    /* what GPU family Metal3 adds: tessellation, mesh shaders, ray tracing, ... */
bool amt_part_frameworks(struct amt *t);    /* Apple's frameworks drawing offscreen on the device */
bool amt_part_broad(struct amt *t);     /* the same frameworks broadly: every Core Image filter, MPS kernels, scenes */
bool amt_part_layer(struct amt *t);     /* a CAMetalLayer on the device, without a window: drawables and presenting */
bool amt_part_compositor(struct amt *t);    /* Core Animation's renderer on a texture of the device: a desktop's layer trees */
bool amt_part_server(struct amt *t);    /* what a compositor asks beyond that: queues, events, surfaces, its own pipelines */
bool amt_part_pipe(struct amt *t);      /* the kext's display pipe, with this program in the presentation code's part: NOT on Apple's */
bool amt_part_lost(struct amt *t);      /* a shader that never ends: NOT on a device of Apple's */

/* How the program was started (its argv), for a part that starts the program once more as another process. */
extern char **g_amt_argv;

#endif
