/* SPDX-License-Identifier: MIT */
/*
 * Metal's pixel formats, vertex formats and index types as Vulkan's, and the arithmetic of a copy between a
 * buffer and a texture. Plain C tables and functions, so that the host tests run them (tests/host/test_metal.h).
 *
 * A format that is not in the table is one this driver does not have; whether the card can do what a program
 * asks of a format that is in it (sample, filter, render, blend, resolve, write from a kernel) is asked of the
 * card when a texture is made (AXMResources.m), not written down here.
 *
 * The numbers are Metal's own (MTLPixelFormat, MTLVertexFormat): the header is not included, so that this file
 * compiles as C. With Vulkan's headers included before it the table carries VkFormat values; without, zero.
 */
#ifndef AXM_FORMATS_H
#define AXM_FORMATS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef VK_VERSION_1_0
#define AXM_VK(name) VK_FORMAT_##name
#else
#define AXM_VK(name) 0
#endif

enum { AXM_F_DEPTH = 1, AXM_F_STENCIL = 2, AXM_F_SRGB = 4, AXM_F_COMPRESSED = 8 };
enum { AXM_K_FLOAT = 0, AXM_K_SINT = 1, AXM_K_UINT = 2 };     /* what a clear value or a shader's result is */

struct axm_format {
    uint16_t mtl;               /* MTLPixelFormat */
    const char *name;
    int vk;                     /* VkFormat */
    uint8_t bytes;              /* of a pixel, or of a block of a compressed format; of the depth part for depth+stencil */
    uint8_t block;              /* a block's width and height in pixels: 1, or 4 */
    uint8_t flags;
    uint8_t kind;
};

#define AXM_FORMAT_TABLE(X) \
    X(  1, A8Unorm,               A8_UNORM,                   1, 1, 0,                           AXM_K_FLOAT) \
    X( 10, R8Unorm,               R8_UNORM,                   1, 1, 0,                           AXM_K_FLOAT) \
    X( 12, R8Snorm,               R8_SNORM,                   1, 1, 0,                           AXM_K_FLOAT) \
    X( 13, R8Uint,                R8_UINT,                    1, 1, 0,                           AXM_K_UINT) \
    X( 14, R8Sint,                R8_SINT,                    1, 1, 0,                           AXM_K_SINT) \
    X( 20, R16Unorm,              R16_UNORM,                  2, 1, 0,                           AXM_K_FLOAT) \
    X( 22, R16Snorm,              R16_SNORM,                  2, 1, 0,                           AXM_K_FLOAT) \
    X( 23, R16Uint,               R16_UINT,                   2, 1, 0,                           AXM_K_UINT) \
    X( 24, R16Sint,               R16_SINT,                   2, 1, 0,                           AXM_K_SINT) \
    X( 25, R16Float,              R16_SFLOAT,                 2, 1, 0,                           AXM_K_FLOAT) \
    X( 30, RG8Unorm,              R8G8_UNORM,                 2, 1, 0,                           AXM_K_FLOAT) \
    X( 32, RG8Snorm,              R8G8_SNORM,                 2, 1, 0,                           AXM_K_FLOAT) \
    X( 33, RG8Uint,               R8G8_UINT,                  2, 1, 0,                           AXM_K_UINT) \
    X( 34, RG8Sint,               R8G8_SINT,                  2, 1, 0,                           AXM_K_SINT) \
    X( 53, R32Uint,               R32_UINT,                   4, 1, 0,                           AXM_K_UINT) \
    X( 54, R32Sint,               R32_SINT,                   4, 1, 0,                           AXM_K_SINT) \
    X( 55, R32Float,              R32_SFLOAT,                 4, 1, 0,                           AXM_K_FLOAT) \
    X( 60, RG16Unorm,             R16G16_UNORM,               4, 1, 0,                           AXM_K_FLOAT) \
    X( 62, RG16Snorm,             R16G16_SNORM,               4, 1, 0,                           AXM_K_FLOAT) \
    X( 63, RG16Uint,              R16G16_UINT,                4, 1, 0,                           AXM_K_UINT) \
    X( 64, RG16Sint,              R16G16_SINT,                4, 1, 0,                           AXM_K_SINT) \
    X( 65, RG16Float,             R16G16_SFLOAT,              4, 1, 0,                           AXM_K_FLOAT) \
    X( 70, RGBA8Unorm,            R8G8B8A8_UNORM,             4, 1, 0,                           AXM_K_FLOAT) \
    X( 71, RGBA8Unorm_sRGB,       R8G8B8A8_SRGB,              4, 1, AXM_F_SRGB,                  AXM_K_FLOAT) \
    X( 72, RGBA8Snorm,            R8G8B8A8_SNORM,             4, 1, 0,                           AXM_K_FLOAT) \
    X( 73, RGBA8Uint,             R8G8B8A8_UINT,              4, 1, 0,                           AXM_K_UINT) \
    X( 74, RGBA8Sint,             R8G8B8A8_SINT,              4, 1, 0,                           AXM_K_SINT) \
    X( 80, BGRA8Unorm,            B8G8R8A8_UNORM,             4, 1, 0,                           AXM_K_FLOAT) \
    X( 81, BGRA8Unorm_sRGB,       B8G8R8A8_SRGB,              4, 1, AXM_F_SRGB,                  AXM_K_FLOAT) \
    X( 90, RGB10A2Unorm,          A2B10G10R10_UNORM_PACK32,   4, 1, 0,                           AXM_K_FLOAT) \
    X( 91, RGB10A2Uint,           A2B10G10R10_UINT_PACK32,    4, 1, 0,                           AXM_K_UINT) \
    X( 92, RG11B10Float,          B10G11R11_UFLOAT_PACK32,    4, 1, 0,                           AXM_K_FLOAT) \
    X( 93, RGB9E5Float,           E5B9G9R9_UFLOAT_PACK32,     4, 1, 0,                           AXM_K_FLOAT) \
    X( 94, BGR10A2Unorm,          A2R10G10B10_UNORM_PACK32,   4, 1, 0,                           AXM_K_FLOAT) \
    X(103, RG32Uint,              R32G32_UINT,                8, 1, 0,                           AXM_K_UINT) \
    X(104, RG32Sint,              R32G32_SINT,                8, 1, 0,                           AXM_K_SINT) \
    X(105, RG32Float,             R32G32_SFLOAT,              8, 1, 0,                           AXM_K_FLOAT) \
    X(110, RGBA16Unorm,           R16G16B16A16_UNORM,         8, 1, 0,                           AXM_K_FLOAT) \
    X(112, RGBA16Snorm,           R16G16B16A16_SNORM,         8, 1, 0,                           AXM_K_FLOAT) \
    X(113, RGBA16Uint,            R16G16B16A16_UINT,          8, 1, 0,                           AXM_K_UINT) \
    X(114, RGBA16Sint,            R16G16B16A16_SINT,          8, 1, 0,                           AXM_K_SINT) \
    X(115, RGBA16Float,           R16G16B16A16_SFLOAT,        8, 1, 0,                           AXM_K_FLOAT) \
    X(123, RGBA32Uint,            R32G32B32A32_UINT,         16, 1, 0,                           AXM_K_UINT) \
    X(124, RGBA32Sint,            R32G32B32A32_SINT,         16, 1, 0,                           AXM_K_SINT) \
    X(125, RGBA32Float,           R32G32B32A32_SFLOAT,       16, 1, 0,                           AXM_K_FLOAT) \
    X(130, BC1_RGBA,              BC1_RGBA_UNORM_BLOCK,       8, 4, AXM_F_COMPRESSED,            AXM_K_FLOAT) \
    X(131, BC1_RGBA_sRGB,         BC1_RGBA_SRGB_BLOCK,        8, 4, AXM_F_COMPRESSED | AXM_F_SRGB, AXM_K_FLOAT) \
    X(132, BC2_RGBA,              BC2_UNORM_BLOCK,           16, 4, AXM_F_COMPRESSED,            AXM_K_FLOAT) \
    X(133, BC2_RGBA_sRGB,         BC2_SRGB_BLOCK,            16, 4, AXM_F_COMPRESSED | AXM_F_SRGB, AXM_K_FLOAT) \
    X(134, BC3_RGBA,              BC3_UNORM_BLOCK,           16, 4, AXM_F_COMPRESSED,            AXM_K_FLOAT) \
    X(135, BC3_RGBA_sRGB,         BC3_SRGB_BLOCK,            16, 4, AXM_F_COMPRESSED | AXM_F_SRGB, AXM_K_FLOAT) \
    X(140, BC4_RUnorm,            BC4_UNORM_BLOCK,            8, 4, AXM_F_COMPRESSED,            AXM_K_FLOAT) \
    X(141, BC4_RSnorm,            BC4_SNORM_BLOCK,            8, 4, AXM_F_COMPRESSED,            AXM_K_FLOAT) \
    X(142, BC5_RGUnorm,           BC5_UNORM_BLOCK,           16, 4, AXM_F_COMPRESSED,            AXM_K_FLOAT) \
    X(143, BC5_RGSnorm,           BC5_SNORM_BLOCK,           16, 4, AXM_F_COMPRESSED,            AXM_K_FLOAT) \
    X(150, BC6H_RGBFloat,         BC6H_SFLOAT_BLOCK,         16, 4, AXM_F_COMPRESSED,            AXM_K_FLOAT) \
    X(151, BC6H_RGBUfloat,        BC6H_UFLOAT_BLOCK,         16, 4, AXM_F_COMPRESSED,            AXM_K_FLOAT) \
    X(152, BC7_RGBAUnorm,         BC7_UNORM_BLOCK,           16, 4, AXM_F_COMPRESSED,            AXM_K_FLOAT) \
    X(153, BC7_RGBAUnorm_sRGB,    BC7_SRGB_BLOCK,            16, 4, AXM_F_COMPRESSED | AXM_F_SRGB, AXM_K_FLOAT) \
    X(250, Depth16Unorm,          D16_UNORM,                  2, 1, AXM_F_DEPTH,                 AXM_K_FLOAT) \
    X(252, Depth32Float,          D32_SFLOAT,                 4, 1, AXM_F_DEPTH,                 AXM_K_FLOAT) \
    X(253, Stencil8,              S8_UINT,                    1, 1, AXM_F_STENCIL,               AXM_K_UINT) \
    X(255, Depth24Unorm_Stencil8, D24_UNORM_S8_UINT,          4, 1, AXM_F_DEPTH | AXM_F_STENCIL, AXM_K_FLOAT) \
    X(260, Depth32Float_Stencil8, D32_SFLOAT_S8_UINT,         4, 1, AXM_F_DEPTH | AXM_F_STENCIL, AXM_K_FLOAT)

static const struct axm_format axm_formats[] = {
#define X(mtl, name, vk, bytes, block, flags, kind) { mtl, #name, AXM_VK(vk), bytes, block, flags, kind },
    AXM_FORMAT_TABLE(X)
#undef X
};
#define AXM_FORMAT_COUNT (sizeof(axm_formats) / sizeof(axm_formats[0]))

static inline const struct axm_format *axm_format(unsigned long mtl)
{
    for (size_t i = 0; i < AXM_FORMAT_COUNT; i++)
        if (axm_formats[i].mtl == mtl)
            return &axm_formats[i];
    return NULL;
}

/* The form of a format with the other transfer function (sRGB for linear and back), or NULL if it has none. */
static inline const struct axm_format *axm_format_srgb_pair(const struct axm_format *f)
{
    static const uint16_t pairs[][2] = { { 70, 71 }, { 80, 81 }, { 130, 131 }, { 132, 133 }, { 134, 135 }, { 152, 153 } };

    for (size_t i = 0; f && i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        if (pairs[i][0] == f->mtl)
            return axm_format(pairs[i][1]);
        if (pairs[i][1] == f->mtl)
            return axm_format(pairs[i][0]);
    }
    return NULL;
}

/* The bytes of one pixel (or block) in a copy between a buffer and the texture: all of it, its depth, or its stencil. */
enum { AXM_ASPECT_ALL = 0, AXM_ASPECT_DEPTH = 1, AXM_ASPECT_STENCIL = 2 };
static inline unsigned int axm_format_copy_bytes(const struct axm_format *f, int aspect)
{
    if (aspect == AXM_ASPECT_STENCIL)
        return (f->flags & AXM_F_STENCIL) ? 1 : 0;
    if (aspect == AXM_ASPECT_DEPTH)
        return (f->flags & AXM_F_DEPTH) ? f->bytes : 0;
    /* a format with depth and stencil has no one layout in a buffer: a program must name the part */
    if ((f->flags & (AXM_F_DEPTH | AXM_F_STENCIL)) == (AXM_F_DEPTH | AXM_F_STENCIL))
        return 0;
    return f->bytes;
}

/*
 * A copy between a buffer and a region of a texture, as Metal describes it (bytes per row and per image, either
 * of which may be 0 for "as tight as the region"), turned into what Vulkan wants (the row's length in pixels and
 * the image's height in rows), with the number of bytes of the buffer the copy touches.
 */
struct axm_copy_layout {
    uint32_t row_pixels;        /* VkBufferImageCopy.bufferRowLength */
    uint32_t image_rows;        /* VkBufferImageCopy.bufferImageHeight */
    uint64_t bytes;             /* from the offset to the end of the last pixel touched */
};

/* false: the format has no such part, the region is empty, or the row or image length does not hold the region
 * or is not a whole number of pixels (or blocks, or rows). */
static inline bool axm_copy_layout(const struct axm_format *f, int aspect, uint64_t width, uint64_t height, uint64_t depth,
                                   uint64_t bytes_per_row, uint64_t bytes_per_image, struct axm_copy_layout *out)
{
    const uint64_t px = axm_format_copy_bytes(f, aspect);
    uint64_t cols, rows, row_bytes;

    if (!px || !width || !height || !depth || width > 0x100000 || height > 0x100000 || depth > 0x100000)
        return false;
    cols = (width + f->block - 1) / f->block;       /* in pixels, or in blocks */
    rows = (height + f->block - 1) / f->block;
    row_bytes = cols * px;
    if (!bytes_per_row)
        bytes_per_row = row_bytes;
    if (!bytes_per_image)
        bytes_per_image = bytes_per_row * rows;
    if (bytes_per_row < row_bytes || bytes_per_row % px || bytes_per_image < bytes_per_row * rows ||
        bytes_per_image % bytes_per_row || bytes_per_row / px > 0x1000000 || bytes_per_image / bytes_per_row > 0x1000000)
        return false;
    out->row_pixels = (uint32_t)(bytes_per_row / px * f->block);
    out->image_rows = (uint32_t)(bytes_per_image / bytes_per_row * f->block);
    out->bytes = (depth - 1) * bytes_per_image + (rows - 1) * bytes_per_row + row_bytes;
    return true;
}

/* The size of a mip level: never less than one. */
static inline uint32_t axm_mip_size(uint32_t size, uint32_t level)
{
    const uint32_t s = level < 32 ? size >> level : 0;

    return s ? s : 1;
}

/* How many levels a full chain has for the largest of the three sizes. */
static inline uint32_t axm_mip_levels(uint32_t width, uint32_t height, uint32_t depth)
{
    uint32_t largest = width > height ? width : height, levels = 1;

    if (depth > largest)
        largest = depth;
    while (largest > 1) {
        largest >>= 1;
        levels++;
    }
    return levels;
}

/* --- vertex formats and index types -------------------------------------------------------------------------- */

struct axm_vertex_format {
    uint8_t mtl;                /* MTLVertexFormat */
    int vk;
    uint8_t bytes;
};

#define AXM_VERTEX_FORMAT_TABLE(X) \
    X( 1, R8G8_UINT, 2)             X( 2, R8G8B8_UINT, 3)           X( 3, R8G8B8A8_UINT, 4) \
    X( 4, R8G8_SINT, 2)             X( 5, R8G8B8_SINT, 3)           X( 6, R8G8B8A8_SINT, 4) \
    X( 7, R8G8_UNORM, 2)            X( 8, R8G8B8_UNORM, 3)          X( 9, R8G8B8A8_UNORM, 4) \
    X(10, R8G8_SNORM, 2)            X(11, R8G8B8_SNORM, 3)          X(12, R8G8B8A8_SNORM, 4) \
    X(13, R16G16_UINT, 4)           X(14, R16G16B16_UINT, 6)        X(15, R16G16B16A16_UINT, 8) \
    X(16, R16G16_SINT, 4)           X(17, R16G16B16_SINT, 6)        X(18, R16G16B16A16_SINT, 8) \
    X(19, R16G16_UNORM, 4)          X(20, R16G16B16_UNORM, 6)       X(21, R16G16B16A16_UNORM, 8) \
    X(22, R16G16_SNORM, 4)          X(23, R16G16B16_SNORM, 6)       X(24, R16G16B16A16_SNORM, 8) \
    X(25, R16G16_SFLOAT, 4)         X(26, R16G16B16_SFLOAT, 6)      X(27, R16G16B16A16_SFLOAT, 8) \
    X(28, R32_SFLOAT, 4)            X(29, R32G32_SFLOAT, 8)         X(30, R32G32B32_SFLOAT, 12) \
    X(31, R32G32B32A32_SFLOAT, 16) \
    X(32, R32_SINT, 4)              X(33, R32G32_SINT, 8)           X(34, R32G32B32_SINT, 12) \
    X(35, R32G32B32A32_SINT, 16) \
    X(36, R32_UINT, 4)              X(37, R32G32_UINT, 8)           X(38, R32G32B32_UINT, 12) \
    X(39, R32G32B32A32_UINT, 16) \
    X(40, A2B10G10R10_SNORM_PACK32, 4) X(41, A2B10G10R10_UNORM_PACK32, 4) X(42, B8G8R8A8_UNORM, 4) \
    X(45, R8_UINT, 1)               X(46, R8_SINT, 1)               X(47, R8_UNORM, 1)      X(48, R8_SNORM, 1) \
    X(49, R16_UINT, 2)              X(50, R16_SINT, 2)              X(51, R16_UNORM, 2)     X(52, R16_SNORM, 2) \
    X(53, R16_SFLOAT, 2)            X(54, B10G11R11_UFLOAT_PACK32, 4) X(55, E5B9G9R9_UFLOAT_PACK32, 4)

static const struct axm_vertex_format axm_vertex_formats[] = {
#define X(mtl, vk, bytes) { mtl, AXM_VK(vk), bytes },
    AXM_VERTEX_FORMAT_TABLE(X)
#undef X
};
#define AXM_VERTEX_FORMAT_COUNT (sizeof(axm_vertex_formats) / sizeof(axm_vertex_formats[0]))

static inline const struct axm_vertex_format *axm_vertex_format(unsigned long mtl)
{
    for (size_t i = 0; i < AXM_VERTEX_FORMAT_COUNT; i++)
        if (axm_vertex_formats[i].mtl == mtl)
            return &axm_vertex_formats[i];
    return NULL;
}

/* MTLIndexType: 0 is 16 bits, 1 is 32. The bytes of an index, 0 for anything else. */
static inline unsigned int axm_index_bytes(unsigned long mtl_index_type)
{
    return mtl_index_type == 0 ? 2 : mtl_index_type == 1 ? 4 : 0;
}

#endif
