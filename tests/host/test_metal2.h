/* SPDX-License-Identifier: MIT */
/*
 * The Metal driver's tables, which are plain C so that they run here (metal/driver/): Metal's pixel and vertex
 * formats and the arithmetic of a copy between a buffer and a texture (axm_formats.h); what a SPIR-V module of
 * the translator's declares, read from the module (axm_spirv.h), on three modules the translator made
 * (spirv_probe.h) and on what is left of them when they are cut short or damaged; and the tables between Metal's
 * way of naming a shader's arguments and Vulkan's (axm_bind.h): a stage's set, the vertex descriptor, a kernel's
 * dispatches. Included by test_core.c after test_metal.h (whose guarded copy it uses).
 */

#include "axm_formats.h"
#include "axm_bind.h"
#include "spirv_probe.h"

/* --- formats ---------------------------------------------------------------------------------------------------- */

/* The bytes of a pixel (or of a block, or of the depth part) as the format's name says them. */
static unsigned int format_bytes_by_name(const char *name)
{
    static const struct { const char *prefix; unsigned int bytes; } known[] = {
        { "RGB10A2", 4 },   { "BGR10A2", 4 },   { "RG11B10", 4 },   { "RGB9E5", 4 },    { "BC1", 8 },   { "BC4", 8 },
        { "BC2", 16 },      { "BC3", 16 },      { "BC5", 16 },      { "BC6H", 16 },     { "BC7", 16 },
        { "Depth16", 2 },   { "Depth24", 4 },   { "Depth32", 4 },   { "Stencil8", 1 },  { "A8", 1 },
        { "RGBA8", 4 },     { "BGRA8", 4 },     { "RGBA16", 8 },    { "RGBA32", 16 },   { "RG8", 2 },   { "RG16", 4 },
        { "RG32", 8 },      { "R8", 1 },        { "R16", 2 },       { "R32", 4 },
    };

    for (unsigned int i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (!strncmp(name, known[i].prefix, strlen(known[i].prefix)))
            return known[i].bytes;
    return 0;
}

static void test_metal_formats(void)
{
    struct axm_copy_layout lay;
    unsigned int i, j;

    CHECK(AXM_FORMAT_COUNT == 64);
    for (i = 0; i < AXM_FORMAT_COUNT; i++) {
        const struct axm_format *f = &axm_formats[i];
        const bool depth = strstr(f->name, "Depth") != NULL, stencil = strstr(f->name, "Stencil") != NULL;
        const bool srgb = strstr(f->name, "_sRGB") != NULL, bc = !strncmp(f->name, "BC", 2);

        /* found by its number, and by no other; the table rises, so no number is there twice */
        CHECK(axm_format(f->mtl) == f);
        CHECK(!i || axm_formats[i - 1].mtl < f->mtl);
        CHECK(f->bytes == format_bytes_by_name(f->name));
        CHECK(f->block == (bc ? 4 : 1));
        CHECK(!!(f->flags & AXM_F_COMPRESSED) == bc);
        CHECK(!!(f->flags & AXM_F_DEPTH) == depth && !!(f->flags & AXM_F_STENCIL) == stencil);
        CHECK(!!(f->flags & AXM_F_SRGB) == srgb);
        CHECK(f->kind == (strstr(f->name, "Uint") || !strcmp(f->name, "Stencil8") ? AXM_K_UINT :
                          strstr(f->name, "Sint") ? AXM_K_SINT : AXM_K_FLOAT));
        /* the other transfer function: the same name with or without _sRGB, and back again */
        {
            const struct axm_format *pair = axm_format_srgb_pair(f);

            CHECK(!srgb || pair);
            if (pair) {
                const struct axm_format *lin = srgb ? pair : f, *nonlin = srgb ? f : pair;

                CHECK(axm_format_srgb_pair(pair) == f && pair->bytes == f->bytes && pair->block == f->block);
                CHECK(!strncmp(lin->name, nonlin->name, strlen(lin->name)) && !strcmp(nonlin->name + strlen(lin->name), "_sRGB"));
            }
        }
        /* what a copy with a buffer moves per pixel: all of it, or the part a program names */
        CHECK(axm_format_copy_bytes(f, AXM_ASPECT_ALL) == (depth && stencil ? 0u : f->bytes));
        CHECK(axm_format_copy_bytes(f, AXM_ASPECT_DEPTH) == (depth ? f->bytes : 0u));
        CHECK(axm_format_copy_bytes(f, AXM_ASPECT_STENCIL) == (stencil ? 1u : 0u));
    }
    CHECK(!axm_format_srgb_pair(NULL) && !axm_format_srgb_pair(axm_format(10)) && !axm_format_srgb_pair(axm_format(252)));
    /* numbers Metal has and this driver has not, and numbers Metal has not */
    CHECK(!axm_format(0) && !axm_format(2) && !axm_format(11) && !axm_format(40) && !axm_format(240) && !axm_format(261) &&
          !axm_format(100000));
    CHECK(axm_format(70) && !strcmp(axm_format(70)->name, "RGBA8Unorm") && axm_format(260)->bytes == 4);

    /* a copy between a buffer and a region: tight, with longer rows, with longer images */
    CHECK(axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 8, 1, 0, 0, &lay) && lay.row_pixels == 16 && lay.image_rows == 8 && lay.bytes == 512);
    CHECK(axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 8, 1, 64, 512, &lay) && lay.row_pixels == 16 && lay.image_rows == 8 && lay.bytes == 512);
    CHECK(axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 8, 1, 80, 0, &lay) && lay.row_pixels == 20 && lay.image_rows == 8 &&
          lay.bytes == 7 * 80 + 64);
    CHECK(axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 8, 3, 80, 800, &lay) && lay.row_pixels == 20 && lay.image_rows == 10 &&
          lay.bytes == 2 * 800 + 7 * 80 + 64);
    CHECK(axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 1, 1, 1, 0, 0, &lay) && lay.bytes == 4);
    CHECK(axm_copy_layout(axm_format(125), AXM_ASPECT_ALL, 3, 2, 1, 0, 0, &lay) && lay.row_pixels == 3 && lay.bytes == 96);
    /* rows that do not hold the region, or are not whole pixels; images that do not hold their rows, or are not whole rows */
    CHECK(!axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 8, 1, 60, 0, &lay));
    CHECK(!axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 8, 1, 66, 0, &lay));
    CHECK(!axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 8, 1, 64, 448, &lay));
    CHECK(!axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 8, 1, 64, 520, &lay));
    /* nothing to copy, and sizes no texture has */
    CHECK(!axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 0, 8, 1, 0, 0, &lay) && !axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 0, 1, 0, 0, &lay) &&
          !axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 8, 0, 0, 0, &lay));
    CHECK(!axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 0x100001, 8, 1, 0, 0, &lay) &&
          !axm_copy_layout(axm_format(70), AXM_ASPECT_ALL, 16, 8, 1, 0x4000004, 0, &lay));
    /* blocks: rows and images are counted in blocks, a part of a block is a block */
    CHECK(axm_copy_layout(axm_format(130), AXM_ASPECT_ALL, 8, 8, 1, 0, 0, &lay) && lay.row_pixels == 8 && lay.image_rows == 8 && lay.bytes == 32);
    CHECK(axm_copy_layout(axm_format(130), AXM_ASPECT_ALL, 6, 5, 1, 0, 0, &lay) && lay.row_pixels == 8 && lay.image_rows == 8 && lay.bytes == 32);
    CHECK(axm_copy_layout(axm_format(134), AXM_ASPECT_ALL, 8, 8, 1, 48, 0, &lay) && lay.row_pixels == 12 && lay.image_rows == 8 && lay.bytes == 48 + 32);
    CHECK(!axm_copy_layout(axm_format(134), AXM_ASPECT_ALL, 8, 8, 1, 40, 0, &lay));
    /* depth and stencil: each part by its name, the two together by neither */
    CHECK(axm_copy_layout(axm_format(252), AXM_ASPECT_ALL, 4, 4, 1, 0, 0, &lay) && lay.bytes == 64);
    CHECK(axm_copy_layout(axm_format(253), AXM_ASPECT_ALL, 4, 4, 1, 0, 0, &lay) && lay.bytes == 16);
    CHECK(!axm_copy_layout(axm_format(260), AXM_ASPECT_ALL, 4, 4, 1, 0, 0, &lay));
    CHECK(axm_copy_layout(axm_format(260), AXM_ASPECT_DEPTH, 4, 4, 1, 0, 0, &lay) && lay.bytes == 64);
    CHECK(axm_copy_layout(axm_format(260), AXM_ASPECT_STENCIL, 4, 4, 1, 0, 0, &lay) && lay.bytes == 16 && lay.row_pixels == 4);
    CHECK(axm_copy_layout(axm_format(260), AXM_ASPECT_STENCIL, 4, 4, 1, 7, 0, &lay) && lay.row_pixels == 7 && lay.bytes == 3 * 7 + 4);
    CHECK(!axm_copy_layout(axm_format(70), AXM_ASPECT_DEPTH, 4, 4, 1, 0, 0, &lay) && !axm_copy_layout(axm_format(252), AXM_ASPECT_STENCIL, 4, 4, 1, 0, 0, &lay));

    /* levels */
    CHECK(axm_mip_size(256, 0) == 256 && axm_mip_size(256, 1) == 128 && axm_mip_size(256, 8) == 1 && axm_mip_size(256, 9) == 1);
    CHECK(axm_mip_size(5, 1) == 2 && axm_mip_size(5, 2) == 1 && axm_mip_size(1, 5) == 1 && axm_mip_size(7, 40) == 1);
    CHECK(axm_mip_levels(1, 1, 1) == 1 && axm_mip_levels(256, 256, 1) == 9 && axm_mip_levels(256, 1, 1) == 9 && axm_mip_levels(1, 256, 1) == 9);
    CHECK(axm_mip_levels(5, 3, 1) == 3 && axm_mip_levels(8, 8, 16) == 5 && axm_mip_levels(255, 1, 1) == 8 && axm_mip_levels(2, 1, 1) == 2);

    /* vertex formats: each found by its number and by no other; the sizes of some, and numbers Metal has not */
    CHECK(AXM_VERTEX_FORMAT_COUNT == 53);
    for (i = 0; i < AXM_VERTEX_FORMAT_COUNT; i++) {
        CHECK(axm_vertex_format(axm_vertex_formats[i].mtl) == &axm_vertex_formats[i]);
        CHECK(axm_vertex_formats[i].bytes >= 1 && axm_vertex_formats[i].bytes <= 16);
        for (j = 0; j < i; j++)
            CHECK(axm_vertex_formats[j].mtl != axm_vertex_formats[i].mtl);
    }
    CHECK(!axm_vertex_format(0) && !axm_vertex_format(43) && !axm_vertex_format(44) && !axm_vertex_format(56) && !axm_vertex_format(1000));
    CHECK(axm_vertex_format(28)->bytes == 4 && axm_vertex_format(29)->bytes == 8 && axm_vertex_format(30)->bytes == 12 &&
          axm_vertex_format(31)->bytes == 16);                              /* float, float2, float3, float4 */
    CHECK(axm_vertex_format(3)->bytes == 4 && axm_vertex_format(9)->bytes == 4 && axm_vertex_format(2)->bytes == 3);    /* uchar4, uchar4 normalized, uchar3 */
    CHECK(axm_vertex_format(13)->bytes == 4 && axm_vertex_format(15)->bytes == 8 && axm_vertex_format(25)->bytes == 4 &&
          axm_vertex_format(27)->bytes == 8);                               /* ushort2, ushort4, half2, half4 */
    CHECK(axm_vertex_format(36)->bytes == 4 && axm_vertex_format(39)->bytes == 16 && axm_vertex_format(41)->bytes == 4 &&
          axm_vertex_format(45)->bytes == 1 && axm_vertex_format(49)->bytes == 2 && axm_vertex_format(53)->bytes == 2);
    CHECK(axm_index_bytes(0) == 2 && axm_index_bytes(1) == 4 && axm_index_bytes(2) == 0 && axm_index_bytes(100) == 0);
}

/* --- what a module declares ------------------------------------------------------------------------------------- */

/* The scan of len bytes of a module, on a copy that ends at a page that cannot be read: -1 refused, 0 scanned. */
static int spv_scan(const uint32_t *words, size_t len, struct axm_spv_info *info)
{
    struct axm_spv_info local;
    char err[160] = "";
    void *base = NULL;
    size_t mapped = 0;
    u8 *copy = guarded_copy((const u8 *)words, len, &base, &mapped);
    uint32_t *aligned;
    int ret;

    if (!copy)
        return -2;
    /* (the scan reads words: the copy is handed over in memory of its own alignment only if it is aligned) */
    aligned = ((uintptr_t)copy & 3) ? NULL : (uint32_t *)(void *)copy;
    if (!aligned) {
        /* a length that is not whole words: the reader must refuse it by the length alone */
        static uint32_t dummy[8];

        ret = axm_spv_scan(dummy, len, info ? info : &local, err, sizeof(err));
    } else {
        ret = axm_spv_scan(aligned, len, info ? info : &local, err, sizeof(err));
    }
    if (ret && !err[0])
        ret = -3;                               /* refused without a reason */
    if (!ret && (info ? info : &local)->nvars > AXM_SPV_MAX_VARS)
        ret = -4;
    munmap(base, mapped);
    return ret;
}

static const struct axm_spv_var *spv_var(const struct axm_spv_info *info, uint32_t set, uint32_t binding)
{
    for (uint32_t i = 0; i < info->nvars; i++)
        if (info->vars[i].set == set && info->vars[i].binding == binding)
            return &info->vars[i];
    return NULL;
}

static bool spv_is(const struct axm_spv_info *info, uint32_t binding, uint8_t kind, uint8_t dim, bool arrayed, uint32_t count)
{
    const struct axm_spv_var *v = spv_var(info, 0, binding);

    return v && v->kind == kind && v->dim == dim && v->arrayed == arrayed && !v->multisampled && v->count == count;
}

/* A module made here, word by word. */
struct spv_made {
    uint32_t w[256];
    unsigned int n;
};
static void spv_op(struct spv_made *m, uint32_t op, unsigned int operands, ...)
{
    va_list ap;

    m->w[m->n++] = op | (operands + 1) << 16;
    va_start(ap, operands);
    for (unsigned int i = 0; i < operands; i++)
        m->w[m->n++] = va_arg(ap, uint32_t);
    va_end(ap);
}
static void spv_begin(struct spv_made *m, uint32_t bound)
{
    memset(m, 0, sizeof(*m));
    m->w[0] = AXM_SPV_MAGIC;
    m->w[1] = 0x00010400;
    m->w[3] = bound;
    m->n = 5;
    spv_op(m, 15, 3, 5u, 1u, 0x6e69616du);     /* OpEntryPoint GLCompute %1 "main" */
}

static void test_metal_spirv(void)
{
    static const struct { const uint32_t *words; size_t bytes; } probes[3] = {
        { spirv_probe_v, sizeof(spirv_probe_v) }, { spirv_probe_f, sizeof(spirv_probe_f) }, { spirv_probe_k, sizeof(spirv_probe_k) },
    };
    struct axm_spv_info info;
    struct spv_made m;
    static uint32_t copy[1024];
    unsigned int p;
    size_t len;

    /* the vertex function: two buffers, two attributes read, two values handed on */
    CHECK(spv_scan(spirv_probe_v, sizeof(spirv_probe_v), &info) == 0);
    CHECK(info.model == AXM_MODEL_VERTEX && info.nvars == 2 && info.inputs == 0x3 && info.outputs == 0x3 && !info.push_constants &&
          !info.spec_ids);
    CHECK(spv_is(&info, 1, AXM_SPV_STORAGE_BUFFER, 0, false, 1) && spv_is(&info, 2, AXM_SPV_STORAGE_BUFFER, 0, false, 1));
    CHECK(!info.frag_depth && !info.frag_stencil && !info.sample_mask);
    /* the fragment function: four textures of four kinds, a sampler, a sampler of the shader's own, a buffer */
    CHECK(spv_scan(spirv_probe_f, sizeof(spirv_probe_f), &info) == 0);
    CHECK(info.model == AXM_MODEL_FRAGMENT && info.nvars == 7 && info.inputs == 0x3 && info.outputs == 0x1 && !info.push_constants);
    CHECK(spv_is(&info, 0, AXM_SPV_STORAGE_BUFFER, 0, false, 1));
    CHECK(spv_is(&info, 32, AXM_SPV_SAMPLED_IMAGE, AXM_DIM_2D, false, 1) && spv_is(&info, 35, AXM_SPV_SAMPLED_IMAGE, AXM_DIM_2D, true, 1));
    CHECK(spv_is(&info, 36, AXM_SPV_SAMPLED_IMAGE, AXM_DIM_CUBE, false, 1) && spv_is(&info, 37, AXM_SPV_SAMPLED_IMAGE, AXM_DIM_3D, false, 1));
    CHECK(spv_is(&info, 160, AXM_SPV_SAMPLER, 0, false, 1) && spv_is(&info, 161, AXM_SPV_SAMPLER, 0, false, 1));
    /* the kernel: a texture it reads, one it writes, two buffers, where a dispatch lies, and its group's three sizes */
    CHECK(spv_scan(spirv_probe_k, sizeof(spirv_probe_k), &info) == 0);
    CHECK(info.model == AXM_MODEL_COMPUTE && info.nvars == 4 && info.push_constants && info.spec_ids == 0x7 && !info.inputs && !info.outputs);
    CHECK(spv_is(&info, 32, AXM_SPV_SAMPLED_IMAGE, AXM_DIM_2D, false, 1) && spv_is(&info, 481, AXM_SPV_STORAGE_IMAGE, AXM_DIM_2D, false, 1));
    CHECK(spv_is(&info, 0, AXM_SPV_STORAGE_BUFFER, 0, false, 1) && spv_is(&info, 1, AXM_SPV_STORAGE_BUFFER, 0, false, 1));

    for (p = 0; p < 3; p++) {
        const size_t words = probes[p].bytes / 4;
        int refused = 0, scanned = 0;

        /* cut short at every length: refused, or read within what is there (a read beyond ends this program) */
        for (len = 0; len < probes[p].bytes; len++) {
            const int r = spv_scan(probes[p].words, len, NULL);

            CHECK(r == 0 || r == -1);
            if (len & 3) {
                char why[160] = "";

                /* a length that is not whole words is refused by the length alone, also where its whole words
                 * would be a module (here on the module itself, whose next bytes are there to be read) */
                CHECK(r == -1);
                CHECK(axm_spv_scan(probes[p].words, len, &info, why, sizeof(why)) == -1);
            }
            refused += r == -1;
            scanned += r == 0;
        }
        /* (a module cut between two instructions is a shorter module: its entry point is among the first of them) */
        CHECK(refused > (int)(probes[p].bytes * 3 / 4) && scanned > 0);
        /* each word damaged three ways: refused or scanned, never read beyond, never more variables than there is room for */
        for (len = 0; len < words; len++) {
            for (int how = 0; how < 3; how++) {
                memcpy(copy, probes[p].words, probes[p].bytes);
                copy[len] = how == 0 ? 0 : how == 1 ? 0xffffffffu : copy[len] ^ 0x80000000u;
                {
                    const int r = spv_scan(copy, probes[p].bytes, &info);

                    CHECK(r == 0 || r == -1);
                    CHECK(r || info.nvars <= AXM_SPV_MAX_VARS);
                }
            }
        }
    }
    /* the header: another magic number, no IDs, more IDs than words */
    memcpy(copy, spirv_probe_v, sizeof(spirv_probe_v));
    copy[0] = 0x07230204;
    CHECK(spv_scan(copy, sizeof(spirv_probe_v), NULL) == -1);
    memcpy(copy, spirv_probe_v, sizeof(spirv_probe_v));
    copy[3] = 0;
    CHECK(spv_scan(copy, sizeof(spirv_probe_v), NULL) == -1);
    copy[3] = (uint32_t)(sizeof(spirv_probe_v) / 4 + 1);
    CHECK(spv_scan(copy, sizeof(spirv_probe_v), NULL) == -1);
    copy[3] = (uint32_t)(sizeof(spirv_probe_v) / 4);
    CHECK(spv_scan(copy, sizeof(spirv_probe_v), NULL) == 0);

    /* the fragment function's arguments moved to a set of their own: all seven, and nothing else in the module */
    memcpy(copy, spirv_probe_f, sizeof(spirv_probe_f));
    CHECK(axm_spv_move_set(copy, sizeof(spirv_probe_f), 0, 1) == 7);
    {
        unsigned int changed = 0;

        for (len = 0; len < sizeof(spirv_probe_f) / 4; len++)
            changed += copy[len] != spirv_probe_f[len];
        CHECK(changed == 7);
    }
    CHECK(spv_scan(copy, sizeof(spirv_probe_f), &info) == 0 && info.nvars == 7);
    for (p = 0; p < info.nvars; p++)
        CHECK(info.vars[p].set == 1);
    CHECK(spv_var(&info, 1, 32) && spv_var(&info, 1, 161) && !spv_var(&info, 0, 32));
    CHECK(axm_spv_move_set(copy, sizeof(spirv_probe_f), 0, 1) == 0);
    CHECK(axm_spv_move_set(copy, sizeof(spirv_probe_f), 1, 4) == 7);
    /* a module that is not one, or ends inside an instruction, is not touched */
    CHECK(axm_spv_move_set(copy, sizeof(spirv_probe_f) - 1, 4, 5) == -1 && axm_spv_move_set(copy, 16, 4, 5) == -1);
    copy[0] ^= 1;
    CHECK(axm_spv_move_set(copy, sizeof(spirv_probe_f), 4, 5) == -1);
    copy[0] ^= 1;
    /* ... nor one that ends inside its last instruction but one (found as the scan finds it: cut there, it is refused) */
    memcpy(copy, spirv_probe_f, sizeof(spirv_probe_f));
    for (len = sizeof(spirv_probe_f) - 4; len > sizeof(spirv_probe_f) - 64; len -= 4)
        if (spv_scan(spirv_probe_f, len, NULL) == -1)
            break;
    CHECK(len > sizeof(spirv_probe_f) - 64 && axm_spv_move_set(copy, len, 0, 1) == -1);
    CHECK(!memcmp(copy, spirv_probe_f, 64) && axm_spv_move_set(copy, sizeof(spirv_probe_f) - 2, 0, 1) == -1);

    /* kinds the translator's modules for this driver do not have, in a module made here: an array of four textures,
     * an array of samplers without a length, an image and its sampler in one, a uniform block, an attachment read */
    spv_begin(&m, 40);
    spv_op(&m, 71, 3, 20u, 34u, 0u); spv_op(&m, 71, 3, 20u, 33u, 3u);         /* %20: set 0, binding 3 */
    spv_op(&m, 71, 3, 21u, 34u, 0u); spv_op(&m, 71, 3, 21u, 33u, 4u);
    spv_op(&m, 71, 3, 22u, 34u, 2u); spv_op(&m, 71, 3, 22u, 33u, 5u);         /* %22: set 2 */
    spv_op(&m, 71, 3, 23u, 34u, 0u); spv_op(&m, 71, 3, 23u, 33u, 6u);
    spv_op(&m, 71, 3, 24u, 34u, 0u); spv_op(&m, 71, 3, 24u, 33u, 7u);
    spv_op(&m, 71, 3, 25u, 34u, 0u);                                          /* %25: a set and no binding */
    spv_op(&m, 71, 2, 9u, 2u);                                                /* %9: Block */
    spv_op(&m, 22, 2, 2u, 32u);                                               /* %2 = float */
    spv_op(&m, 21, 3, 3u, 32u, 0u);                                           /* %3 = uint */
    spv_op(&m, 43, 3, 3u, 4u, 4u);                                            /* %4 = 4 */
    spv_op(&m, 25, 8, 5u, 2u, 1u, 0u, 0u, 0u, 1u, 0u);                        /* %5 = image 2D, sampled */
    spv_op(&m, 28, 3, 6u, 5u, 4u);                                            /* %6 = %5[4] */
    spv_op(&m, 26, 1, 7u);                                                    /* %7 = sampler */
    spv_op(&m, 29, 2, 8u, 7u);                                                /* %8 = %7[] */
    spv_op(&m, 30, 2, 9u, 2u);                                                /* %9 = struct { float } */
    spv_op(&m, 27, 2, 10u, 5u);                                               /* %10 = sampled image of %5 */
    spv_op(&m, 25, 8, 11u, 2u, 6u, 0u, 0u, 0u, 2u, 0u);                       /* %11 = image SubpassData */
    spv_op(&m, 32, 3, 12u, 0u, 6u); spv_op(&m, 32, 3, 13u, 0u, 8u); spv_op(&m, 32, 3, 14u, 0u, 10u);
    spv_op(&m, 32, 3, 15u, 2u, 9u); spv_op(&m, 32, 3, 16u, 0u, 11u);
    spv_op(&m, 59, 3, 12u, 20u, 0u); spv_op(&m, 59, 3, 13u, 21u, 0u); spv_op(&m, 59, 3, 14u, 22u, 0u);
    spv_op(&m, 59, 3, 15u, 23u, 2u); spv_op(&m, 59, 3, 16u, 24u, 0u); spv_op(&m, 59, 3, 12u, 25u, 0u);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 5 && info.model == AXM_MODEL_COMPUTE);
    CHECK(spv_is(&info, 3, AXM_SPV_SAMPLED_IMAGE, AXM_DIM_2D, false, 4));
    CHECK(spv_is(&info, 4, AXM_SPV_SAMPLER, 0, false, 0));
    CHECK(spv_var(&info, 2, 5) && spv_var(&info, 2, 5)->kind == AXM_SPV_COMBINED && spv_var(&info, 2, 5)->dim == AXM_DIM_2D);
    CHECK(spv_is(&info, 6, AXM_SPV_UNIFORM_BUFFER, 0, false, 1));
    CHECK(spv_var(&info, 0, 7) && spv_var(&info, 0, 7)->kind == AXM_SPV_OTHER);
    /* an array of arrays is as many as the two lengths say: 4 x 4 textures */
    spv_begin(&m, 40);
    spv_op(&m, 71, 3, 20u, 34u, 0u); spv_op(&m, 71, 3, 20u, 33u, 3u);
    spv_op(&m, 22, 2, 2u, 32u);
    spv_op(&m, 21, 3, 3u, 32u, 0u);
    spv_op(&m, 43, 3, 3u, 4u, 4u);
    spv_op(&m, 25, 8, 5u, 2u, 1u, 0u, 0u, 0u, 1u, 0u);
    spv_op(&m, 28, 3, 6u, 5u, 4u);
    spv_op(&m, 28, 3, 7u, 6u, 4u);                                            /* %7 = %6[4] */
    spv_op(&m, 32, 3, 12u, 0u, 7u);
    spv_op(&m, 59, 3, 12u, 20u, 0u);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 1 && spv_is(&info, 3, AXM_SPV_SAMPLED_IMAGE, AXM_DIM_2D, false, 16));
    /* as many bound variables as there is room for are taken, one more is refused */
    {
        static uint32_t big[5 + 4 + 8 + (AXM_SPV_MAX_VARS + 1) * 12];
        unsigned int n = 0, v;

        for (int extra = 0; extra < 2; extra++) {
            const unsigned int vars = AXM_SPV_MAX_VARS + (unsigned int)extra;

            n = 0;
            big[n++] = AXM_SPV_MAGIC; big[n++] = 0x00010400; big[n++] = 0; big[n++] = 10 + vars; big[n++] = 0;
            big[n++] = 15 | 4u << 16; big[n++] = 5; big[n++] = 1; big[n++] = 0x6e69616d;
            big[n++] = 26 | 2u << 16; big[n++] = 2;                                      /* %2 = sampler */
            big[n++] = 32 | 4u << 16; big[n++] = 3; big[n++] = 0; big[n++] = 2;          /* %3 = pointer to it */
            for (v = 0; v < vars; v++) {
                big[n++] = 71 | 4u << 16; big[n++] = 10 + v; big[n++] = 34; big[n++] = 0;
                big[n++] = 71 | 4u << 16; big[n++] = 10 + v; big[n++] = 33; big[n++] = v;
                big[n++] = 59 | 4u << 16; big[n++] = 3; big[n++] = 10 + v; big[n++] = 0;
            }
            CHECK(n <= sizeof(big) / 4);
            if (!extra)
                CHECK(spv_scan(big, n * 4, &info) == 0 && info.nvars == AXM_SPV_MAX_VARS && spv_is(&info, 255, AXM_SPV_SAMPLER, 0, false, 1));
            else
                CHECK(spv_scan(big, n * 4, NULL) == -1);
        }
    }
    /* a module without an entry point is none; one whose bound variable has no type is refused */
    m.w[5] = 0 | 4u << 16;                                                    /* (the entry point made into nothing) */
    CHECK(spv_scan(m.w, m.n * 4, NULL) == -1);
    spv_begin(&m, 21);
    spv_op(&m, 71, 3, 20u, 34u, 0u); spv_op(&m, 71, 3, 20u, 33u, 3u);
    spv_op(&m, 59, 3, 12u, 20u, 0u);                                          /* a variable of a type that is not there */
    CHECK(spv_scan(m.w, m.n * 4, NULL) == -1);
    /* ... and with its type, the same module is taken (so it was the type that was missed, and nothing else) */
    spv_op(&m, 26, 1, 2u);
    spv_op(&m, 32, 3, 12u, 0u, 2u);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 1 && spv_is(&info, 3, AXM_SPV_SAMPLER, 0, false, 1));
    /* A module that ends with an instruction shorter than its kind has: a decoration without its number, an image
     * type without its properties. Each is passed over; what would be its missing words lies beyond the module. */
    spv_begin(&m, 9);
    spv_op(&m, 26, 1, 2u);
    spv_op(&m, 71, 2, 7u, 34u);                                               /* OpDecorate %7 DescriptorSet, and no set */
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 0);
    spv_begin(&m, 9);
    spv_op(&m, 26, 1, 2u);
    spv_op(&m, 71, 2, 7u, 33u);
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 0);
    spv_begin(&m, 9);
    spv_op(&m, 26, 1, 2u);
    spv_op(&m, 25, 2, 5u, 2u);                                                /* OpTypeImage %5 %2, and nothing more */
    CHECK(spv_scan(m.w, m.n * 4, &info) == 0 && info.nvars == 0);
}

/* --- the tables ------------------------------------------------------------------------------------------------- */

static void refl_add(struct axm_reflection *r, uint8_t res, uint32_t metal_index, uint32_t binding)
{
    struct axm_refl_binding *b = &r->b[r->n++];

    memset(b, 0, sizeof(*b));
    b->res = res;
    b->metal_index = metal_index;
    b->described = true;
    b->set = 0;
    b->binding = binding;
    b->count = 1;
}

static const struct axm_bind_entry *bind_at(const struct axm_bind_table *t, uint32_t binding)
{
    for (uint32_t i = 0; i < t->n; i++)
        if (t->e[i].binding == binding)
            return &t->e[i];
    return NULL;
}

static bool bind_is(const struct axm_bind_table *t, uint32_t binding, uint8_t res, uint8_t slot)
{
    const struct axm_bind_entry *e = bind_at(t, binding);

    return e && e->res == res && e->slot == slot;
}

/* Whether a grid of threads[] in groups of local[] is covered by the plan's regions, every thread once. */
static bool plan_covers(const uint32_t threads[3], const uint32_t local[3], unsigned int *regions_out)
{
    static u8 seen[64 * 64 * 16];
    struct axm_dispatch_region r[8];
    const unsigned int n = axm_dispatch_plan(threads, local, r);
    const uint32_t total = threads[0] * threads[1] * threads[2];
    bool ok = n >= 1 && n <= 8 && total <= sizeof(seen);
    uint32_t words[12];

    *regions_out = n;
    memset(seen, 0, sizeof(seen));
    for (unsigned int i = 0; ok && i < n; i++) {
        axm_dispatch_words(threads, local, &r[i], words);
        for (int d = 0; d < 3; d++) {
            /* a group never larger than asked, a base on a group's boundary, the words the kernel is given */
            ok &= r[i].local[d] >= 1 && r[i].local[d] <= local[d] && r[i].groups[d] >= 1;
            ok &= r[i].thread_base[d] == r[i].group_base[d] * local[d];
            ok &= words[d] == threads[d] && words[3 + d] == r[i].thread_base[d] && words[6 + d] == r[i].group_base[d];
            ok &= words[9 + d] == (threads[d] + local[d] - 1) / local[d];
        }
        for (uint32_t z = 0; ok && z < r[i].groups[2] * r[i].local[2]; z++)
            for (uint32_t y = 0; y < r[i].groups[1] * r[i].local[1]; y++)
                for (uint32_t x = 0; x < r[i].groups[0] * r[i].local[0]; x++) {
                    const uint32_t gx = r[i].thread_base[0] + x, gy = r[i].thread_base[1] + y, gz = r[i].thread_base[2] + z;

                    if (gx >= threads[0] || gy >= threads[1] || gz >= threads[2]) {
                        ok = false;         /* a thread outside the grid */
                        continue;
                    }
                    seen[(gz * threads[1] + gy) * threads[0] + gx]++;
                }
    }
    for (uint32_t i = 0; ok && i < total; i++)
        ok &= seen[i] == 1;
    return ok;
}

static void test_metal_bind(void)
{
    static struct axm_reflection refl;
    static struct axm_bind_table t;
    struct axm_spv_info info;
    static uint32_t moved[1024];
    char err[200] = "";
    uint32_t i;

    /* the vertex function of the probe: its two buffers */
    CHECK(axm_spv_scan(spirv_probe_v, sizeof(spirv_probe_v), &info, err, sizeof(err)) == 0);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_BUFFER, 1, 1);
    refl_add(&refl, AXM_RES_BUFFER, 2, 2);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 2 && t.nstatic == 0 && t.buffers == 0x6);
    CHECK(bind_is(&t, 1, AXM_RES_BUFFER, 1) && bind_is(&t, 2, AXM_RES_BUFFER, 2));
    /* the module is of set 0: asked for as another set's, it is refused */
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "set 0, binding"));
    /* the reflection does not name one of them */
    refl.n = 1;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "binding 2"));
    /* ... names it without a place, as a sampler, as another kind this driver does not bind, beyond Metal's slots */
    refl.n = 2;
    refl.b[1].described = false;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1);
    refl.b[1].described = true;
    refl.b[1].res = AXM_RES_SAMPLER;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "disagree"));
    refl.b[1].res = AXM_RES_NONE;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1);
    refl.b[1].res = AXM_RES_BUFFER;
    refl.b[1].metal_index = AXM_SLOTS_BUFFER;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "beyond"));
    refl.b[1].metal_index = AXM_SLOTS_BUFFER - 1;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && bind_is(&t, 2, AXM_RES_BUFFER, 30) && t.buffers == (1u << 30 | 2u));
    /* two names for one binding: the same twice is one argument, two different ones are refused */
    refl.b[1].metal_index = 2;
    refl_add(&refl, AXM_RES_BUFFER, 2, 2);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 2);
    refl.b[2].metal_index = 3;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "two different"));

    /* the fragment function, its arguments moved to set 1: textures, a sampler, the shader's own sampler, a buffer */
    memcpy(moved, spirv_probe_f, sizeof(spirv_probe_f));
    CHECK(axm_spv_move_set(moved, sizeof(spirv_probe_f), 0, 1) == 7);
    CHECK(axm_spv_scan(moved, sizeof(spirv_probe_f), &info, err, sizeof(err)) == 0);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_TEXTURE, 0, 32);
    refl_add(&refl, AXM_RES_SAMPLER, 0, 160);
    refl_add(&refl, AXM_RES_BUFFER, 0, 0);
    refl_add(&refl, AXM_RES_TEXTURE, 3, 35);
    refl_add(&refl, AXM_RES_TEXTURE, 4, 36);
    refl_add(&refl, AXM_RES_TEXTURE, 5, 37);
    refl_add(&refl, AXM_RES_STATIC_SAMPLER, 1, 161);
    refl.b[6].sampler.min_filter = refl.b[6].sampler.mag_filter = AXM_FILTER_LINEAR;
    refl.b[6].sampler.address[0] = refl.b[6].sampler.address[1] = refl.b[6].sampler.address[2] = AXM_ADDRESS_REPEAT;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == 0 && t.n == 7 && t.nstatic == 1 && t.buffers == 0x1);
    CHECK(bind_is(&t, 32, AXM_RES_TEXTURE, 0) && bind_at(&t, 32)->dim == AXM_DIM_2D && !bind_at(&t, 32)->arrayed);
    CHECK(bind_is(&t, 35, AXM_RES_TEXTURE, 3) && bind_at(&t, 35)->dim == AXM_DIM_2D && bind_at(&t, 35)->arrayed);
    CHECK(bind_is(&t, 36, AXM_RES_TEXTURE, 4) && bind_at(&t, 36)->dim == AXM_DIM_CUBE);
    CHECK(bind_is(&t, 37, AXM_RES_TEXTURE, 5) && bind_at(&t, 37)->dim == AXM_DIM_3D);
    CHECK(bind_is(&t, 160, AXM_RES_SAMPLER, 0) && bind_is(&t, 0, AXM_RES_BUFFER, 0));
    /* the shader's own sampler: the first of the table's, with the state the reflection gives */
    CHECK(bind_is(&t, 161, AXM_RES_STATIC_SAMPLER, 0) && t.statics[0].min_filter == AXM_FILTER_LINEAR &&
          t.statics[0].address[1] == AXM_ADDRESS_REPEAT);
    /* the same module as set 0's is refused; a texture named as a written one, and a sampler as a texture, too */
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1);
    refl.b[0].res = AXM_RES_STORAGE_TEXTURE;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == -1);
    refl.b[0].res = AXM_RES_TEXTURE;
    refl.b[1].res = AXM_RES_TEXTURE;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == -1);
    refl.b[1].res = AXM_RES_SAMPLER;
    /* slots beyond Metal's */
    refl.b[0].metal_index = AXM_SLOTS_TEXTURE;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == -1);
    refl.b[0].metal_index = AXM_SLOTS_TEXTURE - 1;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == 0 && bind_is(&t, 32, AXM_RES_TEXTURE, AXM_SLOTS_TEXTURE - 1));
    refl.b[0].metal_index = 0;
    refl.b[1].metal_index = AXM_SLOTS_SAMPLER;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == -1);
    refl.b[1].metal_index = AXM_SLOTS_SAMPLER - 1;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == 0 && bind_is(&t, 160, AXM_RES_SAMPLER, AXM_SLOTS_SAMPLER - 1));
    refl.b[1].metal_index = 0;
    /* an array where the reflection has one thing, with a length and without, and kinds this driver cannot bind */
    for (i = 0; i < info.nvars; i++)
        if (info.vars[i].binding == 35)
            info.vars[i].count = 4;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "array"));
    for (i = 0; i < info.nvars; i++)
        if (info.vars[i].binding == 35)
            info.vars[i].count = 0;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "array"));
    for (i = 0; i < info.nvars; i++)
        if (info.vars[i].binding == 35) {
            info.vars[i].count = 1;
            info.vars[i].kind = AXM_SPV_COMBINED;
        }
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "cannot bind"));
    for (i = 0; i < info.nvars; i++)
        if (info.vars[i].binding == 35)
            info.vars[i].kind = AXM_SPV_SAMPLED_IMAGE;
    for (i = 0; i < info.nvars; i++)
        if (info.vars[i].binding == 0)
            info.vars[i].kind = AXM_SPV_UNIFORM_BUFFER;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == -1);
    for (i = 0; i < info.nvars; i++)
        if (info.vars[i].binding == 0)
            info.vars[i].kind = AXM_SPV_STORAGE_BUFFER;
    /* one binding declared twice in the module is one entry; as two kinds it is refused */
    info.vars[info.nvars] = *spv_var(&info, 1, 0);
    info.nvars++;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == 0 && t.n == 7);
    /* (declared twice as two kinds, the reflection's one name fits one of them at most: refused as a disagreement) */
    info.vars[info.nvars - 1].kind = AXM_SPV_SAMPLED_IMAGE;
    CHECK(axm_bind_build(&info, 1, &refl, &t, err, sizeof(err)) == -1 && strstr(err, "disagree"));
    info.nvars--;
    /* more samplers of the shader's own than the table holds */
    {
        static struct axm_spv_info many;
        static struct axm_reflection r;

        memset(&many, 0, sizeof(many));
        memset(&r, 0, sizeof(r));
        many.model = AXM_MODEL_FRAGMENT;
        for (i = 0; i <= AXM_MAX_STATIC_SAMPLERS; i++) {
            many.vars[i].set = 1;
            many.vars[i].binding = 160 + i;
            many.vars[i].kind = AXM_SPV_SAMPLER;
            many.vars[i].count = 1;
            refl_add(&r, AXM_RES_STATIC_SAMPLER, i, 160 + i);
            r.b[i].sampler.lod_max = (float)i;
        }
        many.nvars = AXM_MAX_STATIC_SAMPLERS;
        CHECK(axm_bind_build(&many, 1, &r, &t, err, sizeof(err)) == 0 && t.nstatic == AXM_MAX_STATIC_SAMPLERS);
        for (i = 0; i < AXM_MAX_STATIC_SAMPLERS; i++)
            CHECK(bind_is(&t, 160 + i, AXM_RES_STATIC_SAMPLER, (uint8_t)i) && t.statics[i].lod_max == (float)i);
        many.nvars = AXM_MAX_STATIC_SAMPLERS + 1;
        CHECK(axm_bind_build(&many, 1, &r, &t, err, sizeof(err)) == -1);
    }

    /* the kernel: a texture read, a texture written, two buffers */
    CHECK(axm_spv_scan(spirv_probe_k, sizeof(spirv_probe_k), &info, err, sizeof(err)) == 0);
    memset(&refl, 0, sizeof(refl));
    refl_add(&refl, AXM_RES_TEXTURE, 0, 32);
    refl_add(&refl, AXM_RES_STORAGE_TEXTURE, 1, 481);
    refl_add(&refl, AXM_RES_BUFFER, 0, 0);
    refl_add(&refl, AXM_RES_BUFFER, 1, 1);
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == 0 && t.n == 4 && t.buffers == 0x3);
    CHECK(bind_is(&t, 32, AXM_RES_TEXTURE, 0) && bind_is(&t, 481, AXM_RES_STORAGE_TEXTURE, 1) && bind_is(&t, 0, AXM_RES_BUFFER, 0) &&
          bind_is(&t, 1, AXM_RES_BUFFER, 1));
    refl.b[1].res = AXM_RES_TEXTURE;
    CHECK(axm_bind_build(&info, 0, &refl, &t, err, sizeof(err)) == -1);

    /* the vertex descriptor of tools/metal/amt_bind.m's layouts: six attributes from buffers 0, 7, 12 and 30 */
    {
        struct axm_vertex_in in;
        struct axm_vertex_table v;
        const uint32_t reads = 1u << 0 | 1u << 1 | 1u << 2 | 1u << 3 | 1u << 5 | 1u << 9;

        memset(&in, 0, sizeof(in));
        in.attr[0].format = 29; in.attr[0].buffer = 0;  in.attr[0].offset = 4;
        in.attr[5].format = 30; in.attr[5].buffer = 0;  in.attr[5].offset = 12;
        in.attr[1].format = 9;  in.attr[1].buffer = 30; in.attr[1].offset = 0;
        in.attr[3].format = 13; in.attr[3].buffer = 30; in.attr[3].offset = 4;
        in.attr[2].format = 29; in.attr[2].buffer = 7;  in.attr[2].offset = 0;
        in.attr[9].format = 21; in.attr[9].buffer = 12; in.attr[9].offset = 8;
        in.attr[20].format = 31; in.attr[20].buffer = 25;       /* described, and not read by the function */
        in.layout[0].stride = 24;  in.layout[0].step = AXM_STEP_PER_VERTEX;    in.layout[0].rate = 1;
        in.layout[30].stride = 8;  in.layout[30].step = AXM_STEP_PER_VERTEX;   in.layout[30].rate = 1;
        in.layout[7].stride = 8;   in.layout[7].step = AXM_STEP_PER_INSTANCE;  in.layout[7].rate = 2;
        in.layout[12].stride = 16; in.layout[12].step = AXM_STEP_CONSTANT;     in.layout[12].rate = 0;
        in.layout[25].stride = 16; in.layout[25].step = AXM_STEP_PER_VERTEX;   in.layout[25].rate = 1;
        CHECK(axm_vertex_build(&in, reads, 28, 4095, true, &v, err, sizeof(err)) == 0);
        /* the four buffers in use become bindings 0 to 3 in rising order; buffer 25 is not among them */
        CHECK(v.nbindings == 4 && v.buffers == (1u << 0 | 1u << 7 | 1u << 12 | 1u << 30));
        CHECK(v.binding[0].buffer == 0 && v.binding[0].stride == 24 && !v.binding[0].per_instance);
        CHECK(v.binding[1].buffer == 7 && v.binding[1].stride == 8 && v.binding[1].per_instance && v.binding[1].divisor == 2);
        CHECK(v.binding[2].buffer == 12 && v.binding[2].stride == 0 && !v.binding[2].per_instance);
        CHECK(v.binding[3].buffer == 30 && v.binding[3].stride == 8 && !v.binding[3].per_instance);
        /* the attributes in rising order of their location, each at the binding of its buffer */
        CHECK(v.nattrs == 6);
        CHECK(v.attr[0].location == 0 && v.attr[0].binding == 0 && v.attr[0].format == 29 && v.attr[0].offset == 4);
        CHECK(v.attr[1].location == 1 && v.attr[1].binding == 3 && v.attr[1].format == 9 && v.attr[1].offset == 0);
        CHECK(v.attr[2].location == 2 && v.attr[2].binding == 1 && v.attr[2].format == 29);
        CHECK(v.attr[3].location == 3 && v.attr[3].binding == 3 && v.attr[3].format == 13 && v.attr[3].offset == 4);
        CHECK(v.attr[4].location == 5 && v.attr[4].binding == 0 && v.attr[4].format == 30 && v.attr[4].offset == 12);
        CHECK(v.attr[5].location == 9 && v.attr[5].binding == 2 && v.attr[5].format == 21 && v.attr[5].offset == 8);
        /* a function that reads nothing needs no descriptor; one that reads something needs one that describes it */
        CHECK(axm_vertex_build(NULL, 0, 28, 4095, true, &v, err, sizeof(err)) == 0 && !v.nattrs && !v.nbindings && !v.buffers);
        CHECK(axm_vertex_build(&in, 0, 28, 4095, true, &v, err, sizeof(err)) == 0 && !v.nattrs && !v.nbindings);
        CHECK(axm_vertex_build(NULL, 1, 28, 4095, true, &v, err, sizeof(err)) == -1);
        CHECK(axm_vertex_build(&in, reads | 1u << 4, 28, 4095, true, &v, err, sizeof(err)) == -1 && strstr(err, "attribute 4"));
        CHECK(axm_vertex_build(&in, reads | 1u << 31, 28, 4095, true, &v, err, sizeof(err)) == -1);
        /* what the card takes: so many buffers, so long a stride */
        CHECK(axm_vertex_build(&in, reads, 4, 24, true, &v, err, sizeof(err)) == 0);
        CHECK(axm_vertex_build(&in, reads, 3, 4095, true, &v, err, sizeof(err)) == -1);
        CHECK(axm_vertex_build(&in, reads, 28, 23, true, &v, err, sizeof(err)) == -1);
        /* a buffer beyond Metal's, no stride, a step this driver has not, a rate of nothing */
        in.attr[2].buffer = 31;
        CHECK(axm_vertex_build(&in, reads, 28, 4095, true, &v, err, sizeof(err)) == -1);
        in.attr[2].buffer = 7;
        in.layout[30].stride = 0;
        CHECK(axm_vertex_build(&in, reads, 28, 4095, true, &v, err, sizeof(err)) == -1 && strstr(err, "no stride"));
        in.layout[30].stride = 8;
        in.layout[0].step = 3;
        CHECK(axm_vertex_build(&in, reads, 28, 4095, true, &v, err, sizeof(err)) == -1);
        in.layout[0].step = AXM_STEP_PER_VERTEX;
        in.layout[7].rate = 0;
        CHECK(axm_vertex_build(&in, reads, 28, 4095, false, &v, err, sizeof(err)) == -1);
        CHECK(axm_vertex_build(&in, reads, 28, 4095, true, &v, err, sizeof(err)) == 0 && v.binding[1].per_instance && v.binding[1].divisor == 0);
        /* a buffer that steps not at all may be without a stride */
        in.layout[12].stride = 0;
        CHECK(axm_vertex_build(&in, reads, 28, 4095, true, &v, err, sizeof(err)) == 0 && v.binding[2].stride == 0);
    }

    /* a kernel's dispatches */
    {
        static const uint32_t cases[][6] = {
            { 64, 1, 1, 64, 1, 1 },  { 4096, 1, 1, 64, 1, 1 }, { 64, 64, 1, 8, 8, 1 },  { 16, 16, 16, 4, 4, 4 },   /* whole groups */
            { 100, 1, 1, 64, 1, 1 }, { 70, 50, 1, 16, 16, 1 }, { 9, 7, 5, 4, 4, 4 },    { 64, 50, 1, 16, 16, 1 },  /* remainders */
            { 3, 1, 1, 8, 1, 1 },    { 3, 5, 2, 8, 8, 8 },     { 1, 1, 1, 1, 1, 1 },    { 63, 63, 15, 64, 64, 16 },
            { 17, 1, 1, 1, 1, 1 },   { 33, 2, 3, 32, 1, 2 },
        };
        static const unsigned int regions[] = { 1, 1, 1, 1, 2, 4, 8, 2, 1, 1, 1, 1, 1, 4 };
        struct axm_dispatch_region r[8];
        const uint32_t g100[3] = { 100, 1, 1 }, l64[3] = { 64, 1, 1 }, zero[3] = { 0, 1, 1 }, one[3] = { 1, 1, 1 };
        unsigned int n;

        for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            CHECK(plan_covers(&cases[i][0], &cases[i][3], &n));
            CHECK(n == regions[i]);
        }
        /* 100 threads in groups of 64: one group of 64, then one of 36 that begins at thread 64, group 1 */
        CHECK(axm_dispatch_plan(g100, l64, r) == 2);
        CHECK(r[0].local[0] == 64 && r[0].groups[0] == 1 && r[0].thread_base[0] == 0 && r[0].group_base[0] == 0);
        CHECK(r[1].local[0] == 36 && r[1].groups[0] == 1 && r[1].thread_base[0] == 64 && r[1].group_base[0] == 1);
        CHECK(r[1].local[1] == 1 && r[1].groups[1] == 1 && r[1].thread_base[1] == 0 && r[1].local[2] == 1);
        /* nothing to run, and a group of nothing */
        CHECK(axm_dispatch_plan(zero, one, r) == 0 && axm_dispatch_plan(one, zero, r) == 0);
    }
}
