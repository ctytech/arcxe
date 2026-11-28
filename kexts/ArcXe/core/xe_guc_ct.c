// SPDX-License-Identifier: MIT
/*
 * The GuC's buffer-based message channel (CTB): one blob of host memory in the global GTT holding two descriptors
 * and two rings of dwords, host-to-GuC (H2G) and GuC-to-host (G2H). Each side owns one index of each ring: the
 * sender its tail, the receiver its head. Everything after the firmware's start-up goes through here: context
 * registration, scheduling, and the GuC's notifications.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_guc_ct.c: guc_ct_size, xe_guc_ct_init, guc_ct_ctb_h2g_init,
 * guc_ct_ctb_g2h_init, guc_ct_ctb_h2g_register, guc_ct_ctb_g2h_register, guc_ct_control_toggle, xe_guc_ct_enable,
 * xe_guc_ct_disable, h2g_has_room, g2h_has_room, h2g_reserve_space, __g2h_reserve_space, __g2h_release_space,
 * h2g_write, next_ct_seqno, __guc_ct_send_locked, guc_ct_send_locked, xe_guc_ct_send, guc_ct_send_recv,
 * parse_g2h_event, parse_g2h_response, parse_g2h_msg, process_g2h_msg, g2h_read, dequeue_one_g2h, receive_g2h.
 * Copyright (c) 2022 Intel Corporation.
 *
 * Differences from Linux:
 *   - No worker and no locks of its own. xe_guc_ct_receive is Linux's receive_g2h, the function its interrupt
 *     worker and its "safe mode" poller (used when MSI is unavailable) both call. Here it is called by a wait that
 *     polls (levels 3 to 6, and irq=0) and, once the GuC's interrupt is unmasked (level 7), by the interrupt
 *     handler (xe_guc_ct_irq_handler), which the OS layer runs with the core held: the lock Linux has around
 *     dequeue_one_g2h is the one every caller of the core holds. A wait then sleeps (xe_guc_ct_wait).
 *   - One request with a reply can be in flight (ct->fence) where Linux keeps an xarray of them.
 *   - The page-fault and SR-IOV events are logged as unexpected: this driver enables neither.
 */
#include <string.h>

#include "xe_core.h"
#include "abi/guc_actions_abi.h"
#include "abi/guc_messages_abi.h"

#define SZ_128K                 (2 * SZ_64K)
#define CTB_DESC_SIZE           ALIGN((u32)sizeof(struct guc_ct_buffer_desc), (u32)(2 * SZ_1K))
#define CTB_H2G_BUFFER_SIZE     (SZ_4K)
#define CTB_G2H_BUFFER_SIZE     (SZ_128K)
#define G2H_ROOM_BUFFER_SIZE    (CTB_G2H_BUFFER_SIZE / 2)

/* linux/circ_buf.h: free slots of a ring whose size is a power of two, keeping one slot empty */
#define CIRC_CNT(head, tail, size)      (((head) - (tail)) & ((size) - 1))
#define CIRC_SPACE(head, tail, size)    CIRC_CNT((tail), ((head) + 1), (size))

#define H2G_CT_HEADERS          (GUC_CTB_HDR_LEN + 1)   /* one dword of CTB header and one of HXG header */

/*
 * The fence in a message's header is the sender's; the GuC copies it into its reply. One bit tells replies to
 * requests that wait for one from replies (failures) to requests that do not.
 */
#define CT_SEQNO_MASK           GENMASK(14, 0)
#define CT_SEQNO_UNTRACKED      BIT(15)

#define CT_REPLY_TIMEOUT_US     (1000 * 1000)

static size_t guc_ct_size(void)
{
    return 2 * CTB_DESC_SIZE + CTB_H2G_BUFFER_SIZE + CTB_G2H_BUFFER_SIZE;
}

int xe_guc_ct_init(struct xe_device *xe)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    int ret;

    BUILD_BUG_ON(sizeof(struct guc_ct_buffer_desc) != 64);

    memset(ct, 0, sizeof(*ct));
    ret = xe_ggtt_buf_alloc(xe, guc_ct_size(), &ct->bo, &ct->ggtt);
    if (ret)
        return ret;
    ct->state = XE_GUC_CT_STATE_DISABLED;
    return 0;
}

void xe_guc_ct_fini(struct xe_device *xe)
{
    struct xe_guc_ct *ct = &xe->guc.ct;

    ct->state = XE_GUC_CT_STATE_NOT_INITIALIZED;
    ct->fence = NULL;
    ct->h2g.desc = ct->g2h.desc = NULL;
    ct->h2g.cmds = ct->g2h.cmds = NULL;
    xe_ggtt_buf_free(xe, &ct->bo, &ct->ggtt);
}

static void guc_ct_ctb_h2g_init(struct xe_guc_ct *ct)
{
    struct xe_guc_ctb *h2g = &ct->h2g;
    u8 *base = ct->bo.cpu;

    h2g->info.size = CTB_H2G_BUFFER_SIZE / sizeof(u32);
    h2g->info.resv_space = 0;
    h2g->info.tail = 0;
    h2g->info.head = 0;
    h2g->info.space = CIRC_SPACE(h2g->info.tail, h2g->info.head, h2g->info.size) - h2g->info.resv_space;
    h2g->info.broken = false;

    h2g->desc = (struct guc_ct_buffer_desc *)base;
    memset(h2g->desc, 0, sizeof(*h2g->desc));
    h2g->cmds = (u32 *)(base + CTB_DESC_SIZE * 2);
}

static void guc_ct_ctb_g2h_init(struct xe_guc_ct *ct)
{
    struct xe_guc_ctb *g2h = &ct->g2h;
    u8 *base = ct->bo.cpu;

    g2h->info.size = CTB_G2H_BUFFER_SIZE / sizeof(u32);
    g2h->info.resv_space = G2H_ROOM_BUFFER_SIZE / sizeof(u32);
    g2h->info.head = 0;
    g2h->info.tail = 0;
    g2h->info.space = CIRC_SPACE(g2h->info.tail, g2h->info.head, g2h->info.size) - g2h->info.resv_space;
    g2h->info.broken = false;

    g2h->desc = (struct guc_ct_buffer_desc *)(base + CTB_DESC_SIZE);
    memset(g2h->desc, 0, sizeof(*g2h->desc));
    g2h->cmds = (u32 *)(base + CTB_DESC_SIZE * 2 + CTB_H2G_BUFFER_SIZE);
}

static int guc_ct_ctb_h2g_register(struct xe_device *xe)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    const u32 desc_addr = ct->ggtt;
    const u32 ctb_addr = ct->ggtt + CTB_DESC_SIZE * 2;
    const u32 size = ct->h2g.info.size * (u32)sizeof(u32);
    int err;

    err = xe_guc_self_cfg64(xe, GUC_KLV_SELF_CFG_H2G_CTB_DESCRIPTOR_ADDR_KEY, desc_addr);
    if (err)
        return err;
    err = xe_guc_self_cfg64(xe, GUC_KLV_SELF_CFG_H2G_CTB_ADDR_KEY, ctb_addr);
    if (err)
        return err;
    return xe_guc_self_cfg32(xe, GUC_KLV_SELF_CFG_H2G_CTB_SIZE_KEY, size);
}

static int guc_ct_ctb_g2h_register(struct xe_device *xe)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    const u32 desc_addr = ct->ggtt + CTB_DESC_SIZE;
    const u32 ctb_addr = ct->ggtt + CTB_DESC_SIZE * 2 + CTB_H2G_BUFFER_SIZE;
    const u32 size = ct->g2h.info.size * (u32)sizeof(u32);
    int err;

    err = xe_guc_self_cfg64(xe, GUC_KLV_SELF_CFG_G2H_CTB_DESCRIPTOR_ADDR_KEY, desc_addr);
    if (err)
        return err;
    err = xe_guc_self_cfg64(xe, GUC_KLV_SELF_CFG_G2H_CTB_ADDR_KEY, ctb_addr);
    if (err)
        return err;
    return xe_guc_self_cfg32(xe, GUC_KLV_SELF_CFG_G2H_CTB_SIZE_KEY, size);
}

static int guc_ct_control_toggle(struct xe_device *xe, bool enable)
{
    const u32 request[HOST2GUC_CONTROL_CTB_REQUEST_MSG_LEN] = {
        FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_HOST) |
        FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_REQUEST) |
        FIELD_PREP(GUC_HXG_REQUEST_MSG_0_ACTION, GUC_ACTION_HOST2GUC_CONTROL_CTB),
        FIELD_PREP(HOST2GUC_CONTROL_CTB_REQUEST_MSG_1_CONTROL, enable ? GUC_CTB_CONTROL_ENABLE : GUC_CTB_CONTROL_DISABLE),
    };
    const int ret = xe_guc_mmio_send_recv(xe, request, ARRAY_SIZE(request), NULL);

    return ret > 0 ? -XE_EPROTO : ret;
}

static void xe_guc_ct_set_state(struct xe_guc_ct *ct, enum xe_guc_ct_state state)
{
    ct->g2h_outstanding = 0;
    ct->fence = NULL;
    ct->irq_error = 0;
    ct->state = state;
}

/* Registers both rings with a running GuC over the register channel and switches the buffer channel on. */
int xe_guc_ct_enable(struct xe_device *xe)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    int err;

    if (ct->state == XE_GUC_CT_STATE_NOT_INITIALIZED || !ct->bo.cpu)
        return -XE_ENODEV;

    guc_ct_ctb_h2g_init(ct);
    guc_ct_ctb_g2h_init(ct);

    xe_os_checkpoint(xe->os, "guc-ct: register the host-to-GuC ring");
    err = guc_ct_ctb_h2g_register(xe);
    if (err)
        goto err_out;
    xe_os_checkpoint(xe->os, "guc-ct: register the GuC-to-host ring");
    err = guc_ct_ctb_g2h_register(xe);
    if (err)
        goto err_out;
    xe_os_checkpoint(xe->os, "guc-ct: enable the buffer channel");
    err = guc_ct_control_toggle(xe, true);
    if (err)
        goto err_out;

    xe_guc_ct_set_state(ct, XE_GUC_CT_STATE_ENABLED);
    return 0;

err_out:
    xe_err(xe, "the GuC did not accept the buffer channel (error %d)", -err);
    return err;
}

/* Nothing is told to the GuC here: the caller is about to reset it, as in Linux. */
void xe_guc_ct_disable(struct xe_device *xe)
{
    struct xe_guc_ct *ct = &xe->guc.ct;

    if (ct->state != XE_GUC_CT_STATE_NOT_INITIALIZED)
        xe_guc_ct_set_state(ct, XE_GUC_CT_STATE_DISABLED);
}

void xe_guc_ct_log_state(struct xe_device *xe, const char *why)
{
    const struct xe_guc_ct *ct = &xe->guc.ct;

    if (!ct->h2g.desc || !ct->g2h.desc)
        return;
    xe_info(xe, "buffer channel (%s): state %d, H2G head %u tail %u status %#x (ours: tail %u space %u%s), "
            "G2H head %u tail %u status %#x (ours: head %u space %u outstanding %u%s), %u sent, %u received", why,
            ct->state, ct->h2g.desc->head, ct->h2g.desc->tail, ct->h2g.desc->status, ct->h2g.info.tail,
            ct->h2g.info.space, ct->h2g.info.broken ? ", broken" : "", ct->g2h.desc->head, ct->g2h.desc->tail,
            ct->g2h.desc->status, ct->g2h.info.head, ct->g2h.info.space, ct->g2h_outstanding,
            ct->g2h.info.broken ? ", broken" : "", ct->h2g_sent, ct->g2h_received);
}

/* --- sending ------------------------------------------------------------------------------------------------ */

static bool h2g_has_room(struct xe_guc_ct *ct, u32 cmd_len)
{
    struct xe_guc_ctb *h2g = &ct->h2g;

    if (cmd_len > h2g->info.space) {
        /* the GuC may have read some since we last looked */
        h2g->info.head = h2g->desc->head;
        if (h2g->info.head >= h2g->info.size) {
            h2g->info.broken = true;
            return false;
        }
        h2g->info.space = CIRC_SPACE(h2g->info.tail, h2g->info.head, h2g->info.size) - h2g->info.resv_space;
        if (cmd_len > h2g->info.space)
            return false;
    }
    return true;
}

static bool g2h_has_room(struct xe_guc_ct *ct, u32 g2h_len)
{
    if (!g2h_len)
        return true;
    return ct->g2h.info.space > g2h_len;
}

static int has_room(struct xe_guc_ct *ct, u32 cmd_len, u32 g2h_len)
{
    if (!g2h_has_room(ct, g2h_len) || !h2g_has_room(ct, cmd_len))
        return -XE_EBUSY;
    return 0;
}

static void h2g_reserve_space(struct xe_guc_ct *ct, u32 cmd_len)
{
    ct->h2g.info.space -= cmd_len;
}

/* Room in the G2H ring is set aside when a message that will be answered is sent, so the answer always fits. */
static void g2h_reserve_space(struct xe_guc_ct *ct, u32 g2h_len, u32 num_g2h)
{
    if (g2h_len) {
        ct->g2h.info.space -= g2h_len;
        ct->g2h_outstanding += num_g2h;
    }
}

static void g2h_release_space(struct xe_guc_ct *ct, u32 g2h_len)
{
    if (!ct->g2h_outstanding ||
        ct->g2h.info.space + g2h_len > ct->g2h.info.size - ct->g2h.info.resv_space) {
        /* Linux asserts; a reply nobody reserved room for must not corrupt the count, and is counted itself */
        ct->g2h_unreserved++;
        return;
    }
    ct->g2h.info.space += g2h_len;
    ct->g2h_outstanding--;
}

/* -XE_EBUSY here means "the message would wrap: the rest of the ring was filled with no-ops, try again". */
#define H2G_WRAPPED     (-XE_EBUSY - 1000)

static int h2g_write(struct xe_device *xe, const u32 *action, u32 len, u32 ct_fence_value, bool want_response)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    struct xe_guc_ctb *h2g = &ct->h2g;
    const u32 tail = h2g->info.tail;
    const u32 full_len = len + GUC_CTB_HDR_LEN;
    u32 *map = h2g->cmds + tail;
    u32 cmd[H2G_CT_HEADERS];

    if (full_len > GUC_CTB_MSG_MAX_LEN || tail > h2g->info.size)
        return -XE_EINVAL;

    /* The message would wrap: fill up with zeros (no-ops), move to the start, and have the credits checked again. */
    if (tail + full_len > h2g->info.size) {
        memset(map, 0, (h2g->info.size - tail) * sizeof(u32));
        h2g_reserve_space(ct, h2g->info.size - tail);
        h2g->info.tail = 0;
        h2g->desc->tail = h2g->info.tail;
        return H2G_WRAPPED;
    }

    /* dw0: CT header with the fence; dw1: HXG header with the action; dw2 on: the action's data */
    cmd[0] = FIELD_PREP(GUC_CTB_MSG_0_FORMAT, GUC_CTB_FORMAT_HXG) |
             FIELD_PREP(GUC_CTB_MSG_0_NUM_DWORDS, len) |
             FIELD_PREP(GUC_CTB_MSG_0_FENCE, ct_fence_value);
    cmd[1] = FIELD_PREP(GUC_HXG_MSG_0_TYPE, want_response ? GUC_HXG_TYPE_REQUEST : GUC_HXG_TYPE_FAST_REQUEST) |
             FIELD_PREP(GUC_HXG_EVENT_MSG_0_ACTION | GUC_HXG_EVENT_MSG_0_DATA0, action[0]);

    /* The message must be in the ring before the descriptor says so. */
    memcpy(map, cmd, sizeof(cmd));
    memcpy(map + H2G_CT_HEADERS, action + 1, (len - 1) * sizeof(u32));
    __sync_synchronize();

    h2g->info.tail = (tail + full_len) % h2g->info.size;
    h2g_reserve_space(ct, full_len);
    h2g->desc->tail = h2g->info.tail;
    __sync_synchronize();
    return 0;
}

static u16 next_ct_seqno(struct xe_guc_ct *ct, bool is_g2h_fence)
{
    u32 seqno = ct->fence_seqno++ & CT_SEQNO_MASK;

    if (!is_g2h_fence)
        seqno |= CT_SEQNO_UNTRACKED;
    return (u16)seqno;
}

static int __guc_ct_send(struct xe_device *xe, const u32 *action, u32 len, u32 g2h_len, u32 num_g2h,
                         struct xe_g2h_fence *g2h_fence)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    bool wrapped = false;
    u16 seqno;
    int ret;

    if (!len || (g2h_fence && (g2h_len || num_g2h)) || (!g2h_len) != (!num_g2h))
        return -XE_EINVAL;
    if (ct->h2g.info.broken)
        return -XE_EPIPE;
    if (ct->state == XE_GUC_CT_STATE_DISABLED || ct->state == XE_GUC_CT_STATE_NOT_INITIALIZED)
        return -XE_ENODEV;
    if (ct->state == XE_GUC_CT_STATE_STOPPED)
        return -XE_ECANCELED;
    if (ct->h2g.desc->status) {
        /* the GuC found something wrong with what it read (Linux only notices when it next dumps the channel) */
        xe_err(xe, "the GuC flagged the host-to-GuC ring: status %#x", ct->h2g.desc->status);
        ct->h2g.info.broken = true;
        return -XE_EPIPE;
    }

    if (g2h_fence) {
        g2h_len = GUC_CTB_HXG_MSG_MAX_LEN;
        num_g2h = 1;
        if (g2h_fence->seqno == ~0u) {
            if (ct->fence)
                return -XE_EBUSY;       /* one request with a reply at a time */
            g2h_fence->seqno = next_ct_seqno(ct, true);
            ct->fence = g2h_fence;
        }
        seqno = (u16)g2h_fence->seqno;
    } else {
        seqno = next_ct_seqno(ct, false);
    }

retry:
    ret = has_room(ct, len + GUC_CTB_HDR_LEN, g2h_len);
    if (ret)
        return ret;
    ret = h2g_write(xe, action, len, seqno, g2h_fence != NULL);
    if (ret == H2G_WRAPPED) {
        /* once: after it the tail is at the start of the ring, where any message fits */
        if (wrapped) {
            ct->h2g.info.broken = true;
            return -XE_EPIPE;
        }
        wrapped = true;
        goto retry;
    }
    if (ret)
        return ret;

    g2h_reserve_space(ct, g2h_len, num_g2h);
    ct->h2g_sent++;
    xe_guc_notify(xe);
    return 0;
}

static int dequeue_one_g2h(struct xe_device *xe);

/*
 * Credits run out when the GuC is slower than the host. For the H2G ring there is nothing to do but wait for it to
 * read; for the G2H ring, reading what is there gives room back. About a second of either, then the channel is
 * declared dead.
 */
static int guc_ct_send(struct xe_device *xe, const u32 *action, u32 len, u32 g2h_len, u32 num_g2h,
                       struct xe_g2h_fence *g2h_fence)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    u32 sleep_period_ms = 1;
    int ret;

try_again:
    ret = __guc_ct_send(xe, action, len, g2h_len, num_g2h, g2h_fence);
    if (ret != -XE_EBUSY || (g2h_fence && ct->fence && ct->fence != g2h_fence))
        return ret;

    if (ct->h2g.info.broken)
        goto broken;
    if (!h2g_has_room(ct, len + GUC_CTB_HDR_LEN)) {
        if (ct->h2g.info.broken || sleep_period_ms == 1024)
            goto broken;
        xe_os_usleep(sleep_period_ms * 1000);
        sleep_period_ms <<= 1;
        goto try_again;
    } else {
        const u64 end = xe_os_time_us() + CT_REPLY_TIMEOUT_US;

        while (ct->g2h_outstanding && ct->g2h.desc->tail == ct->g2h.info.head) {
            if (xe_os_time_us() >= end)
                goto broken;
            xe_os_usleep(1000);
        }
        if (dequeue_one_g2h(xe) < 0)
            goto broken;
        goto try_again;
    }

broken:
    xe_err(xe, "no forward progress on the host-to-GuC ring: the GuC must be reset");
    xe_guc_ct_log_state(xe, "send stuck");
    ct->h2g.info.broken = true;
    return -XE_EPIPE;
}

/*
 * Sends a message that the GuC acts on without answering (unless it fails). g2h_len and num_g2h say how much room
 * the events it will cause later need in the G2H ring.
 */
int xe_guc_ct_send(struct xe_device *xe, const u32 *action, u32 len, u32 g2h_len, u32 num_g2h)
{
    return guc_ct_send(xe, action, len, g2h_len, num_g2h, NULL);
}

static bool ct_fence_done(struct xe_device *xe, void *arg)
{
    (void)arg;
    return !xe->guc.ct.fence || xe->guc.ct.fence->done;
}

/*
 * Sends a request and waits for the GuC's reply. Returns the reply's length in dwords when response_buffer is
 * given (it must hold GUC_CTB_MAX_DWORDS), else the 28 bits of data in the reply's first dword; negative on error.
 */
int xe_guc_ct_send_recv(struct xe_device *xe, const u32 *action, u32 len, u32 *response_buffer)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    struct xe_g2h_fence g2h_fence;
    int retries = 10;
    int ret;

retry:
    memset(&g2h_fence, 0, sizeof(g2h_fence));
    g2h_fence.response_buffer = response_buffer;
    g2h_fence.seqno = ~0u;

    ret = guc_ct_send(xe, action, len, 0, 0, &g2h_fence);
    if (ret) {
        if (ct->fence == &g2h_fence)
            ct->fence = NULL;
        return ret;
    }

    ret = xe_guc_ct_wait(xe, ct_fence_done, NULL, CT_REPLY_TIMEOUT_US, XE_WAIT_G2H);
    if (ct->fence == &g2h_fence)
        ct->fence = NULL;           /* it lives on this stack: nothing may point at it past here */
    if (ret == -XE_ETIMEDOUT || !g2h_fence.done) {
        xe_err(xe, "GuC request %#x over the buffer channel: no reply (fence %u)", action[0], g2h_fence.seqno);
        xe_guc_ct_log_state(xe, "no reply");
        return ret ? ret : -XE_ETIMEDOUT;
    }
    if (ret)
        return ret;

    if (g2h_fence.retry) {
        if (--retries > 0)
            goto retry;
        xe_err(xe, "GuC request %#x: asked to retry too many times (reason %#x)", action[0], g2h_fence.reason);
        return -XE_EBUSY;
    }
    if (g2h_fence.fail) {
        xe_err(xe, "GuC request %#x failed: error %#x hint %#x", action[0], g2h_fence.error, g2h_fence.hint);
        ct->last_error = g2h_fence.error;
        ct->last_hint = g2h_fence.hint;
        return -XE_EIO;
    }
    return response_buffer ? (int)g2h_fence.response_len : (int)g2h_fence.response_data;
}

/* --- receiving ---------------------------------------------------------------------------------------------- */

static int parse_g2h_event(struct xe_device *xe, const u32 *msg, u32 len)
{
    const u32 *hxg = msg + GUC_CTB_MSG_MIN_LEN;
    const u32 action = FIELD_GET(GUC_HXG_EVENT_MSG_0_ACTION, hxg[0]);

    /* These are the events room was reserved for when the request that causes them was sent. */
    switch (action) {
    case XE_GUC_ACTION_SCHED_CONTEXT_MODE_DONE:
    case XE_GUC_ACTION_DEREGISTER_CONTEXT_DONE:
    case XE_GUC_ACTION_SCHED_ENGINE_MODE_DONE:
    case XE_GUC_ACTION_TLB_INVALIDATION_DONE:
        g2h_release_space(&xe->guc.ct, len);
    }
    return 0;
}

static int parse_g2h_response(struct xe_device *xe, const u32 *msg, u32 len)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    const u32 *hxg = msg + GUC_CTB_MSG_MIN_LEN;
    const u32 hxg_len = len - GUC_CTB_MSG_MIN_LEN;
    const u32 fence = FIELD_GET(GUC_CTB_MSG_0_FENCE, msg[0]);
    const u32 type = FIELD_GET(GUC_HXG_MSG_0_TYPE, hxg[0]);
    struct xe_g2h_fence *g2h_fence = ct->fence;

    /*
     * A reply to a request that expects none is the GuC refusing it. Nothing waits for it, so the refusal is
     * recorded and reported as a broken protocol: whoever sent the request did something the GuC does not allow.
     */
    if (fence & CT_SEQNO_UNTRACKED) {
        if (type == GUC_HXG_TYPE_RESPONSE_FAILURE) {
            ct->last_error = FIELD_GET(GUC_HXG_FAILURE_MSG_0_ERROR, hxg[0]);
            ct->last_hint = FIELD_GET(GUC_HXG_FAILURE_MSG_0_HINT, hxg[0]);
            xe_err(xe, "the GuC refused a request (fence %#x): error %#x hint %#x", fence, ct->last_error,
                   ct->last_hint);
        } else {
            xe_err(xe, "unexpected reply of type %u to a request that expects none (fence %#x)", type, fence);
        }
        ct->fast_req_failures++;
        return -XE_EPROTO;
    }

    if (!g2h_fence || g2h_fence->seqno != fence) {
        /* The sender may have given up waiting; the channel itself is fine. */
        xe_info(xe, "GuC reply with fence %u that nobody is waiting for", fence);
        g2h_release_space(ct, GUC_CTB_HXG_MSG_MAX_LEN);
        return 0;
    }
    ct->fence = NULL;

    if (type == GUC_HXG_TYPE_RESPONSE_FAILURE) {
        g2h_fence->fail = true;
        g2h_fence->error = (u16)FIELD_GET(GUC_HXG_FAILURE_MSG_0_ERROR, hxg[0]);
        g2h_fence->hint = (u16)FIELD_GET(GUC_HXG_FAILURE_MSG_0_HINT, hxg[0]);
    } else if (type == GUC_HXG_TYPE_NO_RESPONSE_RETRY) {
        g2h_fence->retry = true;
        g2h_fence->reason = (u16)FIELD_GET(GUC_HXG_RETRY_MSG_0_REASON, hxg[0]);
    } else if (g2h_fence->response_buffer) {
        g2h_fence->response_len = (u16)hxg_len;
        memcpy(g2h_fence->response_buffer, hxg, hxg_len * sizeof(u32));
    } else {
        g2h_fence->response_data = FIELD_GET(GUC_HXG_RESPONSE_MSG_0_DATA0, hxg[0]);
    }

    g2h_release_space(ct, GUC_CTB_HXG_MSG_MAX_LEN);
    g2h_fence->done = true;
    return 0;
}

static int parse_g2h_msg(struct xe_device *xe, const u32 *msg, u32 len)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    const u32 *hxg = msg + GUC_CTB_MSG_MIN_LEN;
    const u32 origin = FIELD_GET(GUC_HXG_MSG_0_ORIGIN, hxg[0]);
    const u32 type = FIELD_GET(GUC_HXG_MSG_0_TYPE, hxg[0]);

    if (origin != GUC_HXG_ORIGIN_GUC) {
        xe_err(xe, "GuC-to-host ring broken on read: a message that does not come from the GuC (%#x)", hxg[0]);
        ct->g2h.info.broken = true;
        return -XE_EPROTO;
    }

    switch (type) {
    case GUC_HXG_TYPE_EVENT:
        return parse_g2h_event(xe, msg, len);
    case GUC_HXG_TYPE_RESPONSE_SUCCESS:
    case GUC_HXG_TYPE_RESPONSE_FAILURE:
    case GUC_HXG_TYPE_NO_RESPONSE_RETRY:
        return parse_g2h_response(xe, msg, len);
    default:
        xe_err(xe, "GuC-to-host ring broken on read: message type %u (%#x)", type, hxg[0]);
        ct->g2h.info.broken = true;
        return -XE_EPROTO;
    }
}

static int process_g2h_msg(struct xe_device *xe, const u32 *msg, u32 len)
{
    const u32 hxg_len = len - GUC_CTB_MSG_MIN_LEN;
    const u32 *hxg = msg + GUC_CTB_MSG_MIN_LEN;
    const u32 *payload = hxg + GUC_HXG_EVENT_MSG_MIN_LEN;
    const u32 adj_len = hxg_len - GUC_HXG_EVENT_MSG_MIN_LEN;
    u32 action;
    int ret = 0;

    if (FIELD_GET(GUC_HXG_MSG_0_TYPE, hxg[0]) != GUC_HXG_TYPE_EVENT)
        return 0;

    action = FIELD_GET(GUC_HXG_EVENT_MSG_0_ACTION, hxg[0]);
    switch (action) {
    case XE_GUC_ACTION_SCHED_CONTEXT_MODE_DONE:
        ret = xe_guc_sched_done_handler(xe, payload, adj_len);
        break;
    case XE_GUC_ACTION_DEREGISTER_CONTEXT_DONE:
        ret = xe_guc_deregister_done_handler(xe, payload, adj_len);
        break;
    case XE_GUC_ACTION_CONTEXT_RESET_NOTIFICATION:
        ret = xe_guc_exec_queue_reset_handler(xe, payload, adj_len);
        break;
    case XE_GUC_ACTION_ENGINE_FAILURE_NOTIFICATION:
        ret = xe_guc_exec_queue_reset_failure_handler(xe, payload, adj_len);
        break;
    case XE_GUC_ACTION_NOTIFY_MEMORY_CAT_ERROR:
        ret = xe_guc_exec_queue_memory_cat_error_handler(xe, payload, adj_len);
        break;
    case XE_GUC_ACTION_TLB_INVALIDATION_DONE:
        ret = xe_guc_tlb_invalidation_done_handler(xe, payload, adj_len);
        break;
    case XE_GUC_ACTION_SCHED_ENGINE_MODE_DONE:
    case XE_GUC_ACTION_STATE_CAPTURE_NOTIFICATION:
    case XE_GUC_ACTION_NOTIFY_FLUSH_LOG_BUFFER_TO_FILE:
        break;      /* nothing to do with these yet */
    default:
        xe_err(xe, "unexpected GuC event %#06x (%u dwords)", action, hxg_len);
    }

    if (ret)
        xe_err(xe, "GuC event %#06x could not be handled (error %d)", action, -ret);
    return 0;
}

/* Copies one message out of the G2H ring. Returns its length in dwords, 0 when the ring is empty, or an error. */
static int g2h_read(struct xe_device *xe, u32 *msg)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    struct xe_guc_ctb *g2h = &ct->g2h;
    u32 tail, head, len;
    s32 avail;

    if (ct->state == XE_GUC_CT_STATE_DISABLED || ct->state == XE_GUC_CT_STATE_NOT_INITIALIZED)
        return -XE_ENODEV;
    if (ct->state == XE_GUC_CT_STATE_STOPPED)
        return -XE_ECANCELED;
    if (g2h->info.broken)
        return -XE_EPIPE;

    /* how many dwords the GuC has written that we have not read */
    tail = g2h->desc->tail;
    if (tail >= g2h->info.size || g2h->desc->status) {
        xe_err(xe, "GuC-to-host ring broken on read: tail %u of %u, status %#x", tail, g2h->info.size,
               g2h->desc->status);
        g2h->info.broken = true;
        return -XE_EPROTO;
    }
    avail = (s32)(tail - g2h->info.head);
    if (avail == 0)
        return 0;
    if (avail < 0)
        avail += (s32)g2h->info.size;

    msg[0] = g2h->cmds[g2h->info.head];
    len = FIELD_GET(GUC_CTB_MSG_0_NUM_DWORDS, msg[0]) + GUC_CTB_MSG_MIN_LEN;
    if (len > (u32)avail) {
        xe_err(xe, "GuC-to-host ring broken on read: a message of %u dwords with %d available", len, avail);
        g2h->info.broken = true;
        return -XE_EPROTO;
    }
    if (len < GUC_CTB_HXG_MSG_MIN_LEN) {
        xe_err(xe, "GuC-to-host ring broken on read: a message with no body (%#x)", msg[0]);
        g2h->info.broken = true;
        return -XE_EPROTO;
    }

    head = (g2h->info.head + 1) % g2h->info.size;
    avail = (s32)len - 1;

    /* the body, in two pieces when it wraps */
    if ((u32)avail + head > g2h->info.size) {
        const u32 avail_til_wrap = g2h->info.size - head;

        memcpy(msg + 1, g2h->cmds + head, avail_til_wrap * sizeof(u32));
        memcpy(msg + 1 + avail_til_wrap, g2h->cmds, ((u32)avail - avail_til_wrap) * sizeof(u32));
    } else {
        memcpy(msg + 1, g2h->cmds + head, (u32)avail * sizeof(u32));
    }

    /* our copy of the head, then the one the GuC sees */
    g2h->info.head = (head + (u32)avail) % g2h->info.size;
    g2h->desc->head = g2h->info.head;
    __sync_synchronize();
    return (int)len;
}

/* Negative on error, 0 when the ring is empty, 1 when a message was handled and more may be there. */
static int dequeue_one_g2h(struct xe_device *xe)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    int len, ret;

    len = g2h_read(xe, ct->msg);
    if (len <= 0)
        return len;
    ct->g2h_received++;

    ret = parse_g2h_msg(xe, ct->msg, (u32)len);
    if (ret < 0)
        return ret;
    ret = process_g2h_msg(xe, ct->msg, (u32)len);
    if (ret < 0)
        return ret;
    return 1;
}

/*
 * Handles everything the GuC has sent. This is the one receive path: the polling waits below call it, and so does
 * the interrupt handler. Returns 0, or the error that stopped it.
 */
int xe_guc_ct_receive(struct xe_device *xe)
{
    int ret;

    do {
        ret = dequeue_one_g2h(xe);
    } while (ret == 1);
    return ret;
}

/*
 * xe_guc_ct_irq_handler: the GuC raised its interrupt, which means it wrote a message. Linux wakes the waiters and
 * queues its worker; here the handler is on a thread and holds the core, so it does the worker's part itself.
 */
void xe_guc_ct_irq_handler(struct xe_device *xe)
{
    struct xe_guc_ct *ct = &xe->guc.ct;
    int ret;

    if (!xe_guc_ct_enabled(xe))
        return;
    ret = xe_guc_ct_receive(xe);
    /* what a waiter that polls would have been returned: kept for the one that sleeps */
    if (ret < 0 && !ct->irq_error)
        ct->irq_error = ret;
    xe_irq_wake(xe);
}

/* What the receive path would return to a waiter that looked itself: the handler's error, or the channel's state. */
static int ct_sleeper_error(struct xe_guc_ct *ct)
{
    const int ret = ct->irq_error;

    if (ret) {
        ct->irq_error = 0;
        return ret;
    }
    if (ct->state == XE_GUC_CT_STATE_DISABLED || ct->state == XE_GUC_CT_STATE_NOT_INITIALIZED)
        return -XE_ENODEV;
    if (ct->state == XE_GUC_CT_STATE_STOPPED)
        return -XE_ECANCELED;
    if (ct->g2h.info.broken)
        return -XE_EPIPE;
    return 0;
}

/*
 * Waits until done() says so: Linux's wait queues. `what` says what the condition depends on (XE_WAIT_*).
 *
 * If an interrupt announces that, the wait sleeps: the handler, which runs while it sleeps, receives the GuC's
 * messages and notices finished jobs, and wakes it. Every XE_IRQ_WAIT_SLICE_US it looks for itself all the same,
 * so that a lost interrupt costs that much and not the whole timeout, and counts what it finds (xe_irq_clock_look).
 *
 * Otherwise (no interrupt taken, irq=0, or a condition nothing announces) it polls the channel as it did before
 * there were interrupts.
 */
int xe_guc_ct_wait(struct xe_device *xe, bool (*done)(struct xe_device *xe, void *arg), void *arg, u32 timeout_us,
                   u32 what)
{
    const u64 end = xe_os_time_us() + timeout_us;
    u32 wait = 50;
    int ret;

    while (xe_irq_announces(xe, what)) {
        u64 now;
        int look;

        ret = ct_sleeper_error(&xe->guc.ct);
        if (ret)
            return ret;
        if (done(xe, arg))
            return 0;
        now = xe_os_time_us();
        if (now >= end) {
            /* one last look, as below */
            look = xe_irq_clock_look(xe);
            ret = ct_sleeper_error(&xe->guc.ct);
            if (ret)
                return ret;
            if (!done(xe, arg))
                return -XE_ETIMEDOUT;
            if (look == XE_IRQ_LOOK_NOTHING)
                xe_irq_note_unannounced(xe);
            return 0;
        }
        if (!xe_irq_wait(xe, end - now < XE_IRQ_WAIT_SLICE_US ? (u32)(end - now) : XE_IRQ_WAIT_SLICE_US))
            continue;
        /* the clock ended the sleep */
        look = xe_irq_clock_look(xe);
        if (look == XE_IRQ_LOOK_NOTHING && !xe->guc.ct.irq_error && done(xe, arg))
            xe_irq_note_unannounced(xe);
    }

    for (;;) {
        ret = xe_guc_ct_receive(xe);
        if (ret < 0)
            return ret;
        if (done(xe, arg))
            return 0;
        if (xe_os_time_us() >= end)
            break;
        xe_os_usleep(wait);
        if (wait < 2000)
            wait <<= 1;
    }
    /* one last look, in case the thread was held up for longer than it asked for */
    ret = xe_guc_ct_receive(xe);
    if (ret < 0)
        return ret;
    return done(xe, arg) ? 0 : -XE_ETIMEDOUT;
}
