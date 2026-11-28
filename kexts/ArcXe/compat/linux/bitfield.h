/* SPDX-License-Identifier: MIT */
#ifndef ARCXE_COMPAT_LINUX_BITFIELD_H
#define ARCXE_COMPAT_LINUX_BITFIELD_H

#include <linux/bits.h>
#include <linux/build_bug.h>

/* shift of the lowest set bit of a (non-zero, constant or not) mask */
#define __bf_shf(x)             (__builtin_ffsll(x) - 1)

#define FIELD_PREP(mask, val)   (((__typeof__(mask))(val) << __bf_shf(mask)) & (mask))
#define FIELD_GET(mask, reg)    ((__typeof__(mask))(((reg) & (mask)) >> __bf_shf(mask)))
#define FIELD_MAX(mask)         ((__typeof__(mask))((mask) >> __bf_shf(mask)))

#endif
