/* SPDX-License-Identifier: MIT */
#ifndef ARCXE_COMPAT_LINUX_COMPILER_H
#define ARCXE_COMPAT_LINUX_COMPILER_H

#ifndef __packed
#define __packed        __attribute__((__packed__))
#endif
#define __iomem
#define likely(x)       __builtin_expect(!!(x), 1)
#define unlikely(x)     __builtin_expect(!!(x), 0)

#endif
