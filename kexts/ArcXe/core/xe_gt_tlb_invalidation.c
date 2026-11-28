// SPDX-License-Identifier: MIT
/*
 * Having the card forget address translations it cached, by a request to the GuC over the buffer channel. The GuC
 * answers with an event carrying the request's sequence number.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_gt_tlb_invalidation.c: send_tlb_invalidation,
 * xe_gt_tlb_invalidation_guc, xe_gt_tlb_invalidation_range, tlb_invalidation_seqno_past,
 * xe_guc_tlb_invalidation_done_handler. Copyright (c) 2023 Intel Corporation. The register path Linux uses before
 * the channel is up is in xe_ggtt.c (xe_ggtt_invalidate). The first function here flushes the GuC's own cache of
 * global GTT lookups; the range one has every engine drop what it cached of part of an address space.
 *
 * Linux returns at once and signals a fence when the event arrives; this waits for it, polling.
 */
#include "xe_core.h"
#include "abi/guc_actions_abi.h"

#define TLB_INVALIDATION_SEQNO_MAX  0x100000
#define TLB_TIMEOUT_US              (250 * 1000)    /* Linux: HZ / 4, plus what a full channel takes to drain */

/* XE_GUC_TLB_INVAL_FLUSH_CACHE, which the header writes as a shift of a signed 1 into the sign bit */
#define TLB_INVAL_FLUSH_CACHE       0x80000000u

#define MAKE_INVAL_OP(type) (((u32)(type) << XE_GUC_TLB_INVAL_TYPE_SHIFT) | \
                             ((u32)XE_GUC_TLB_INVAL_MODE_HEAVY << XE_GUC_TLB_INVAL_MODE_SHIFT) | \
                             TLB_INVAL_FLUSH_CACHE)

/* Has the GuC already answered seqno? Sequence numbers wrap, so "past" is judged over half the range. */
static bool tlb_invalidation_seqno_past(const struct xe_guc *guc, u32 seqno)
{
    const s32 delta = (s32)seqno - (s32)guc->tlb_seqno_recv;

    if (delta < -(TLB_INVALIDATION_SEQNO_MAX / 2))
        return false;
    if (delta > (TLB_INVALIDATION_SEQNO_MAX / 2))
        return true;
    return guc->tlb_seqno_recv >= seqno;
}

static bool tlb_invalidation_done(struct xe_device *xe, void *arg)
{
    (void)arg;
    return tlb_invalidation_seqno_past(&xe->guc, xe->guc.tlb_wait_seqno);
}

/* Sends an invalidation request (action[1] becomes its sequence number) and waits until the GuC says it is done. */
static int send_tlb_invalidation(struct xe_device *xe, u32 *action, u32 len)
{
    struct xe_guc *guc = &xe->guc;
    u32 seqno;
    int ret;

    if (!guc->tlb_seqno)
        guc->tlb_seqno = 1;
    seqno = guc->tlb_seqno;
    action[1] = seqno;

    ret = xe_guc_ct_send(xe, action, len, G2H_LEN_DW_TLB_INVALIDATE, 1);
    if (ret)
        return ret;
    guc->tlb_seqno = (guc->tlb_seqno + 1) % TLB_INVALIDATION_SEQNO_MAX;
    if (!guc->tlb_seqno)
        guc->tlb_seqno = 1;

    guc->tlb_wait_seqno = seqno;
    ret = xe_guc_ct_wait(xe, tlb_invalidation_done, NULL, TLB_TIMEOUT_US, XE_WAIT_G2H);
    if (ret == -XE_ETIMEDOUT)
        xe_err(xe, "the GuC did not acknowledge TLB invalidation %u (last acknowledged: %u)", seqno,
               guc->tlb_seqno_recv);
    return ret;
}

/* Invalidates the GuC's own TLB and waits until it says it has. */
int xe_gt_tlb_invalidation_guc(struct xe_device *xe)
{
    u32 action[] = {
        XE_GUC_ACTION_TLB_INVALIDATION,
        0,                                          /* the sequence number */
        MAKE_INVAL_OP(XE_GUC_TLB_INVAL_GUC),
    };

    return send_tlb_invalidation(xe, action, ARRAY_SIZE(action));
}

static u64 roundup_pow_of_two_u64(u64 x)
{
    u64 p = 1;

    while (p < x)
        p <<= 1;
    return p;
}

static u32 ilog2_u64(u64 x)
{
    return 63u - (u32)__builtin_clzll(x);
}

/*
 * What a request to invalidate [start, end) must name: the hardware takes a power-of-two length and a start that
 * is a multiple of it, and nothing between 2 MiB and 16 MiB (xe_gt_tlb_invalidation_range).
 */
void xe_gt_tlb_invalidation_range_args(u64 start, u64 end, u64 *inv_start, u64 *inv_length)
{
    const u64 orig_start = start;
    u64 length = end - start;
    u64 align;

    if (length < SZ_4K)
        length = SZ_4K;

    /*
     * A larger unit is needed when the start is not a multiple of the length: the length must grow until one
     * aligned block of it covers the whole range.
     */
    align = roundup_pow_of_two_u64(length);
    start = ALIGN_DOWN(start, align);
    end = ALIGN(end, align);
    length = align;
    while (start + length < end) {
        length <<= 1;
        start = ALIGN_DOWN(orig_start, length);
    }

    /* the smallest invalidation the hardware expects for a 2 MiB page is 16 MiB */
    if (length >= SZ_2M) {
        if (length < SZ_16M)
            length = SZ_16M;
        start = ALIGN_DOWN(orig_start, length);
    }
    *inv_start = start;
    *inv_length = length;
}

/*
 * Has every engine drop its cached translations of [start, end) in the address space with this ASID (0 on DG2,
 * which has none), and waits until the GuC says they are gone.
 */
int xe_gt_tlb_invalidation_range(struct xe_device *xe, u64 start, u64 end, u32 asid)
{
    u32 action[7];
    u32 len = 0;
    u64 length;

    if (end <= start)
        return -XE_EINVAL;
    xe_gt_tlb_invalidation_range_args(start, end, &start, &length);

    action[len++] = XE_GUC_ACTION_TLB_INVALIDATION;
    action[len++] = 0;                              /* the sequence number */
    action[len++] = MAKE_INVAL_OP(XE_GUC_TLB_INVAL_PAGE_SELECTIVE);     /* DG2: has_range_tlb_invalidation */
    action[len++] = asid;
    action[len++] = lower_32_bits(start);
    action[len++] = upper_32_bits(start);
    action[len++] = ilog2_u64(length) - ilog2_u64(SZ_4K);

    return send_tlb_invalidation(xe, action, len);
}

int xe_guc_tlb_invalidation_done_handler(struct xe_device *xe, const u32 *msg, u32 len)
{
    if (len != 1)
        return -XE_EPROTO;
    /* The GuC answers in order; one seen again or late is simply ignored. */
    if (tlb_invalidation_seqno_past(&xe->guc, msg[0]))
        return 0;
    xe->guc.tlb_seqno_recv = msg[0];
    return 0;
}
