/* SPDX-License-Identifier: MIT */
/*
 * What the driver's own client tests share (xe_client_test.c: levels 6 and 7; xe_state_test.c: level 8): the calls a
 * process makes, made from inside the driver, and batches written into a client's buffers.
 */
#ifndef XE_CLIENT_TEST_H
#define XE_CLIENT_TEST_H

#include "xe_core.h"
#include "arcxe_uapi.h"
#include "instructions/xe_mi_commands.h"

#define CLIENT_TIMEOUT_MS       2000u
#define CLIENT_WAIT_SLICE_US    (10u * 1000)    /* how long a client's thread sleeps at most before it calls again */
#define MI_STORE_REGISTER_MEM   (__MI_INSTR(0x24) | XE_INSTR_NUM_DW(4))
/* The first general-purpose register of an engine's command streamer: part of every context, free for batches. */
#define CS_GPR0(base)           ((base) + 0x600)

#define CT_BASE         ((5ull << 39) | (3ull << 30))
#define CT_BATCH_ADDR   (CT_BASE + 0x10000)
#define CT_TARGET_ADDR  (CT_BASE + 0x200000)
#define CT_RESULT_ADDR  (CT_BASE + 0x400000)
#define CT_TARGET_OFS   0x40u

/* MI_SEMAPHORE_WAIT as a batch that is not privileged may use it: four dwords, polling, "equal" (see xe_gt.c). */
#define CT_SEMAPHORE_WAIT       (__MI_INSTR(0x1c) | XE_INSTR_NUM_DW(4) | REG_BIT(15) | (4u << 12))
#define CT_SEMA_OFS             0x40u       /* in the result page: what the waiting batch waits for */
#define CT_SEMA_GO              0x600d600du

#define CALL(xef_, request_, arg_)  ct_call(xe, xef_, request_, &(arg_), (u32)sizeof(arg_))
#define UPTR(p_)                    ((u64)(uintptr_t)(p_))

int  ct_call(struct xe_device *xe, struct xe_file *xef, unsigned long request, void *arg, u32 size);
int  ct_wait(struct xe_device *xe, struct xe_file *xef, u32 handle, u32 *us);
int  ct_gem(struct xe_device *xe, struct xe_file *xef, u64 size, bool vram, bool visible, u32 *handle);
int  ct_syncobj(struct xe_device *xe, struct xe_file *xef, u32 *handle);
int  ct_vm_and_queue(struct xe_device *xe, struct xe_file *xef, bool with_queue, u32 *vm, u32 *q);
int  ct_queue_class(struct xe_device *xe, struct xe_file *xef, u32 vm, u16 engine_class, u32 *q);
void ct_bind_op(struct drm_xe_vm_bind_op *op, u32 obj, u64 addr, u64 range);
int  ct_run(struct xe_device *xe, struct xe_file *xef, u32 q, u64 addr, u32 in_sync, u32 out_sync, const char *what,
            u32 *us);
int  ct_exec_once(struct xe_device *xe, struct xe_file *xef, u32 q, u64 addr, u32 in_sync, u32 out_sync);
volatile u32 *ct_bo_cpu(struct xe_device *xe, struct xe_file *xef, u32 handle);

/* A batch written into a client's buffer through the driver's own view of it. */
struct ct_bb {
    volatile u32 *cs;
    u32 len;
};

static inline void ct_emit(struct ct_bb *bb, u32 v)
{
    bb->cs[bb->len++] = v;
}

static inline void ct_sdi(struct ct_bb *bb, u64 addr, u32 value)
{
    ct_emit(bb, MI_STORE_DATA_IMM | MI_SDI_NUM_DW(1));
    ct_emit(bb, lower_32_bits(addr));
    ct_emit(bb, upper_32_bits(addr));
    ct_emit(bb, value);
}

static inline void ct_copy(struct ct_bb *bb, u64 dst, u64 src)
{
    ct_emit(bb, MI_COPY_MEM_MEM);
    ct_emit(bb, lower_32_bits(dst));
    ct_emit(bb, upper_32_bits(dst));
    ct_emit(bb, lower_32_bits(src));
    ct_emit(bb, upper_32_bits(src));
}

static inline void ct_lri(struct ct_bb *bb, u32 reg, u32 value)
{
    ct_emit(bb, MI_LOAD_REGISTER_IMM | MI_LRI_NUM_REGS(1));
    ct_emit(bb, reg);
    ct_emit(bb, value);
}

static inline void ct_srm(struct ct_bb *bb, u32 reg, u64 addr)
{
    ct_emit(bb, MI_STORE_REGISTER_MEM);
    ct_emit(bb, reg);
    ct_emit(bb, lower_32_bits(addr));
    ct_emit(bb, upper_32_bits(addr));
}

#endif
