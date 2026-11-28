/* SPDX-License-Identifier: MIT */
/*
 * Linux's regs/xe_engine_regs.h sizes a ring in the GPU's pages through PAGE_SIZE. Those are 4 KiB whatever the
 * machine this is built on uses (an Apple silicon Mac running the host tests has 16 KiB pages).
 */
#ifndef ARCXE_COMPAT_ASM_PAGE_H
#define ARCXE_COMPAT_ASM_PAGE_H

#include <linux/types.h>

#undef PAGE_SIZE
#define PAGE_SIZE XE_PAGE_SIZE

#endif
