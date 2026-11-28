/* SPDX-License-Identifier: MIT */
/* Counting and pasting macro arguments: what Intel's xe_args.h and xe_rtp_helpers.h (vendor/linux) build on. */
#ifndef ARCXE_COMPAT_LINUX_ARGS_H
#define ARCXE_COMPAT_LINUX_ARGS_H

#define ARCXE_COUNT_ARGS_(_0, _1, _2, _3, _4, _5, _6, _7, _8, _9, _10, _11, _12, _n, X...) _n
#define COUNT_ARGS(X...)    ARCXE_COUNT_ARGS_(, ##X, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0)

#define ARCXE_CONCAT_(a, b) a ## b
#define CONCATENATE(a, b)   ARCXE_CONCAT_(a, b)

#endif
