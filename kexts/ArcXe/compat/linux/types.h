/* SPDX-License-Identifier: MIT */
/*
 * The few Linux kernel names the vendored xe headers (vendor/linux) and the ported core need. This is the whole
 * "Linux side" of the OS layer for headers: types, bit helpers and compile-time checks, nothing that touches XNU.
 */
#ifndef ARCXE_COMPAT_LINUX_TYPES_H
#define ARCXE_COMPAT_LINUX_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <linux/compiler.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;

typedef u16 __le16;
typedef u32 __le32;
typedef u64 __le64;

#define U8_MAX   ((u8)~0U)
#define U16_MAX  ((u16)~0U)
#define U32_MAX  ((u32)~0U)
#define U64_MAX  ((u64)~0ULL)

#define SZ_1K    0x00000400u
#define SZ_4K    0x00001000u
#define SZ_8K    0x00002000u
#define SZ_16K   0x00004000u
#define SZ_32K   0x00008000u
#define SZ_64K   0x00010000u
#define SZ_1M    0x00100000u
#define SZ_2M    0x00200000u
#define SZ_4M    0x00400000u
#define SZ_8M    0x00800000u
#define SZ_16M   0x01000000u
#define SZ_256M  0x10000000u
#define SZ_1G    0x40000000ull

#define XE_PAGE_SHIFT 12
#define XE_PAGE_SIZE  (1u << XE_PAGE_SHIFT)

#define ALIGN(x, a)        (((x) + ((__typeof__(x))(a) - 1)) & ~((__typeof__(x))(a) - 1))
#define ALIGN_DOWN(x, a)   ((x) & ~((__typeof__(x))(a) - 1))
#define IS_ALIGNED(x, a)   (((x) & ((__typeof__(x))(a) - 1)) == 0)
#define ARRAY_SIZE(a)      (sizeof(a) / sizeof((a)[0]))
#define DIV_ROUND_CLOSEST(x, d) (((x) + ((d) / 2)) / (d))
#define DIV_ROUND_UP(x, d) (((x) + (d) - 1) / (d))

#define lower_32_bits(n) ((u32)((n) & 0xffffffffu))
#define upper_32_bits(n) ((u32)(((u64)(n)) >> 32))

#endif
