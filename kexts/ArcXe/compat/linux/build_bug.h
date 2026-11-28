/* SPDX-License-Identifier: MIT */
#ifndef ARCXE_COMPAT_LINUX_BUILD_BUG_H
#define ARCXE_COMPAT_LINUX_BUILD_BUG_H

/* 1 when x is an integer constant expression, 0 otherwise, and itself always a constant expression (as in Linux) */
#define __is_constexpr(x) \
    (sizeof(int) == sizeof(*(8 ? ((void *)((long)(x) * 0l)) : (int *)8)))

/* evaluates to 0, and fails the build when e is a non-zero constant */
#define BUILD_BUG_ON_ZERO(e)        ((int)(sizeof(struct { int : (-!!(e)); })))

/*
 * Linux checks these only when the condition folds to a constant and lets the optimiser drop the rest. Here the
 * condition is replaced by 0 when it is not a constant, so the check is an expression that is legal anywhere.
 */
#define BUILD_BUG_ON_MSG(cond, msg) \
    ((void)sizeof(struct { \
        _Static_assert(!__builtin_choose_expr(__builtin_constant_p(cond), (cond), 0), msg); \
        int unused_; }))
#define BUILD_BUG_ON(cond)          BUILD_BUG_ON_MSG(cond, "BUILD_BUG_ON(" #cond ")")
#define static_assert(expr, ...)    _Static_assert(expr, #expr)

#endif
