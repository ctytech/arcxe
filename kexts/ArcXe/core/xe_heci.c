// SPDX-License-Identifier: MIT
/*
 * A client of the card's GSC (its security processor) over HECI, as far as loading the HuC firmware needs one.
 *
 * A DG2's GSC is reached through a HECI interface in the card's register BAR (HECI1, at 0x373000): two circular
 * buffers of dwords, one each way, and a control and status register for each side. On top of it the two sides
 * speak the host bus protocol: the host says which version it speaks and which capabilities it wants, asks which
 * clients the firmware has and what each is, connects to one, and from then on each side sends a message to the
 * other only when it has been given a credit for it. A client message to the GSC carries no payload of its own:
 * an extended header names where in video memory the request lies and where the answer is to go.
 *
 * What is done here, and nothing more: reset and readiness, the bus conversation up to the list of clients (and
 * clients the firmware adds to it later), one connection, a message to a fixed-address client, and a command with its address list and the wait for its
 * answer. Everything is done by the calling thread, which looks at the registers until what it waits for is there
 * or its time is up; no interrupt of the interface is taken.
 *
 * This is this project's own code. The layouts of the registers and of the messages are the interface's: they were
 * read from Linux v6.12's description of it (drivers/misc/mei: hw-me-regs.h, hw.h, hw-me.c, hbm.c, client.c, bus.c,
 * which are GPL-2.0), and the order of the steps is the one that driver takes. No code of it is in this file. Where
 * the interface is on a DG2, and that the card's GSC needs video memory of its own before it has a PXP client, is
 * from i915 (i915_reg.h, gt/intel_gsc.c; MIT).
 */
#include <string.h>

#include "xe_core.h"

/* the interface's registers, from its base */
#define HECI_H_CB_WW            0x000u      /* host: write a dword into the host's buffer */
#define HECI_H_CSR              0x004u      /* host: control and status */
#define HECI_ME_CB_RW           0x008u      /* firmware's buffer: read a dword */
#define HECI_ME_CSR             0x00cu      /* firmware: control and status, as the host may read it */
#define HECI_EXT_OP_MEM_LO      0x100u      /* the GSC's own memory: where in video memory, low and high half */
#define HECI_EXT_OP_MEM_HI      0x104u
#define HECI_EXT_OP_MEM_LIMIT   0x108u      /* ... how many 4 KiB pages, and bit 31: these three hold something */
#define HECI_FWSTS(n)           (0xc40u + ((n) < 3 ? 8u * ((n) - 1) : 0x20u + 4u * ((n) - 3)))  /* 1: c40, 5: c68 */

#define CSR_IE                  BIT(0)      /* interrupt enable */
#define CSR_IS                  BIT(1)      /* interrupt status; written as 1 it is cleared */
#define CSR_IG                  BIT(2)      /* interrupt generate: "look at your buffer" */
#define CSR_RDY                 BIT(3)
#define CSR_RST                 BIT(4)
#define CSR_CBRP(v)             (((v) >> 8) & 0xffu)
#define CSR_CBWP(v)             (((v) >> 16) & 0xffu)
#define CSR_CBD(v)              (((v) >> 24) & 0xffu)

/* a message's first dword */
#define MSG_ME(h)               ((h) & 0xffu)
#define MSG_HOST(h)             (((h) >> 8) & 0xffu)
#define MSG_LEN(h)              (((h) >> 16) & 0x1ffu)
#define MSG_EXTENDED            BIT(28)
#define MSG_COMPLETE            BIT(31)
#define MSG_HDR(me, host, len)  ((u32)(me) | ((u32)(host) << 8) | ((u32)(len) << 16) | MSG_COMPLETE)

/* the host bus protocol's messages (to and from address 0) */
#define HBM_START_REQ           0x01
#define HBM_STOP_REQ_FROM_FW    0x03
#define HBM_ENUM_REQ            0x04
#define HBM_PROPS_REQ           0x05
#define HBM_CONNECT_REQ         0x06
#define HBM_FLOW_CONTROL        0x08
#define HBM_ADD_CLIENT_REQ      0x0f        /* from the firmware: a client that was not there at the enumeration */
#define HBM_ENUM_ALLOW_ADD      BIT(0)      /* the firmware may add clients later */
#define HBM_ENUM_IMMEDIATE      BIT(1)      /* ... and need not wait for all of them before it answers */
#define HBM_CAPS_REQ            0x13
#define HBM_RESPONSE            0x80
#define HBM_VERSION_MAJOR       2
#define HBM_VERSION_MINOR       2           /* the first that has capabilities and the GSC's extended header */
#define HBM_CAP_GSC             BIT(1)
#define HBM_STATUS_ALREADY      2           /* a connection that is there already */

/* an extended header for the GSC, host to firmware: 12 bytes and 12 for each address */
#define EXT_HDR_GSC             2
#define GSC_ADDRESS_PHYSICAL_SGL 3

#define HECI_READY_TIMEOUT_MS   2000u
#define HECI_HBM_TIMEOUT_MS     1000u
#define HECI_CLIENTS_TIMEOUT_MS 15000u
#define HECI_CONNECT_TIMEOUT_MS 15000u
#define HECI_POLL_US            200u
#define HECI_MSG_MAX            512u        /* a message's length field has nine bits */

static u32 heci_rd(struct xe_device *xe, u32 reg)
{
    return xe_os_read32(xe->os, XE_HECI1_BASE + reg);
}

static void heci_wr(struct xe_device *xe, u32 reg, u32 value)
{
    xe_os_write32(xe->os, XE_HECI1_BASE + reg, value);
}

/* The host's control register written without touching its interrupt status (a 1 there would clear it). */
static void heci_hcsr_set(struct xe_device *xe, u32 value)
{
    heci_wr(xe, HECI_H_CSR, value & ~CSR_IS);
}

static int heci_fail(struct xe_device *xe, const char *step, int ret)
{
    struct xe_heci *h = &xe->heci;

    h->up = false;
    h->failed_at = step;
    h->error = ret;
    h->last_hcsr = heci_rd(xe, HECI_H_CSR);
    h->last_mecsr = heci_rd(xe, HECI_ME_CSR);
    return ret;
}

u32 xe_heci_fwsts(struct xe_device *xe, unsigned int n)
{
    return heci_rd(xe, HECI_FWSTS(n));
}

void xe_heci_ext_op_mem_read(struct xe_device *xe, u64 *base, u64 *bytes)
{
    const u32 limit = heci_rd(xe, HECI_EXT_OP_MEM_LIMIT);

    *base = 0;
    *bytes = 0;
    if (limit == ~0u || !(limit & BIT(31)))
        return;
    *base = heci_rd(xe, HECI_EXT_OP_MEM_LO) | ((u64)heci_rd(xe, HECI_EXT_OP_MEM_HI) << 32);
    *bytes = (u64)(limit & ~BIT(31)) << 12;
}

void xe_heci_ext_op_mem_write(struct xe_device *xe, u64 base, u64 bytes)
{
    heci_wr(xe, HECI_EXT_OP_MEM_LO, lower_32_bits(base));
    heci_wr(xe, HECI_EXT_OP_MEM_HI, upper_32_bits(base));
    heci_wr(xe, HECI_EXT_OP_MEM_LIMIT, (u32)(bytes >> 12) | BIT(31));
}

/*
 * Reset, and both sides ready: the host asks for a reset, waits until the firmware says it is ready, lets go of
 * the reset and says it is ready itself. The bus conversation starts anew after it.
 */
int xe_heci_reset(struct xe_device *xe)
{
    struct xe_heci *h = &xe->heci;
    const u64 deadline = xe_os_time_us() + (u64)HECI_READY_TIMEOUT_MS * 1000;
    u32 hcsr, mecsr;

    h->up = false;
    h->connected = false;
    h->tx_credits = 0;
    h->nclients = 0;
    h->resets++;

    hcsr = heci_rd(xe, HECI_H_CSR);
    if (hcsr == ~0u)
        return heci_fail(xe, "the interface's registers read all ones", -XE_ENODEV);
    if (hcsr & CSR_RST) {
        /* a reset that was never let go of: asking again would be ignored */
        heci_hcsr_set(xe, hcsr & ~CSR_RST);
        hcsr = heci_rd(xe, HECI_H_CSR);
    }
    heci_wr(xe, HECI_H_CSR, (hcsr | CSR_RST | CSR_IG | CSR_IS) & ~CSR_IE);
    (void)heci_rd(xe, HECI_H_CSR);          /* (the write is posted) */

    for (;;) {
        mecsr = heci_rd(xe, HECI_ME_CSR);
        if (mecsr != ~0u && (mecsr & CSR_RDY))
            break;
        if (xe_os_time_us() >= deadline)
            return heci_fail(xe, "the firmware did not become ready after a reset", -XE_ETIMEDOUT);
        xe_os_usleep(HECI_POLL_US);
    }
    hcsr = heci_rd(xe, HECI_H_CSR);
    heci_hcsr_set(xe, (hcsr | CSR_IG) & ~CSR_RST);
    hcsr = heci_rd(xe, HECI_H_CSR);
    heci_hcsr_set(xe, hcsr | CSR_IG | CSR_RDY);
    h->depth = (u8)CSR_CBD(heci_rd(xe, HECI_H_CSR));
    if (!h->depth)
        return heci_fail(xe, "the host's buffer has no slots", -XE_EIO);
    return 0;
}

/* One message: its first dword and `len` bytes, when the host's buffer has room for all of it. */
static int heci_write(struct xe_device *xe, u32 hdr, const void *body, u32 len, u32 timeout_ms)
{
    struct xe_heci *h = &xe->heci;
    const u32 slots = 1 + (len + 3) / 4;
    const u64 deadline = xe_os_time_us() + (u64)timeout_ms * 1000;
    u32 hcsr, i;

    if (slots > h->depth)
        return -XE_E2BIG;
    for (;;) {
        u32 filled;

        if (!(heci_rd(xe, HECI_ME_CSR) & CSR_RDY))
            return -XE_EPIPE;               /* the firmware has reset itself */
        hcsr = heci_rd(xe, HECI_H_CSR);
        filled = (CSR_CBWP(hcsr) - CSR_CBRP(hcsr)) & 0xffu;
        if (filled > h->depth)
            return -XE_EIO;
        if (h->depth - filled >= slots)
            break;
        if (xe_os_time_us() >= deadline)
            return -XE_ETIMEDOUT;
        xe_os_usleep(HECI_POLL_US);
    }
    heci_wr(xe, HECI_H_CB_WW, hdr);
    for (i = 0; i < len; i += 4) {
        u32 dw = 0;

        memcpy(&dw, (const u8 *)body + i, len - i < 4 ? len - i : 4);
        heci_wr(xe, HECI_H_CB_WW, dw);
    }
    hcsr = heci_rd(xe, HECI_H_CSR);
    heci_hcsr_set(xe, hcsr | CSR_IG);
    h->sent++;
    return 0;
}

/*
 * One message from the firmware, whole (a long one may come in pieces; what does not fit `cap` is dropped):
 * its first dword and its bytes. XE_ETIMEDOUT when none came, XE_EPIPE when the firmware reset itself meanwhile.
 */
static int heci_read(struct xe_device *xe, u32 *hdr_out, u8 *buf, u32 cap, u32 *len_out, u64 deadline)
{
    struct xe_heci *h = &xe->heci;
    u32 total = 0, first_hdr = 0;
    bool first = true;

    for (;;) {
        u32 mecsr = heci_rd(xe, HECI_ME_CSR), hcsr, filled, hdr, len, slots, i;

        if (mecsr == ~0u || !(mecsr & CSR_RDY))
            return -XE_EPIPE;
        filled = (CSR_CBWP(mecsr) - CSR_CBRP(mecsr)) & 0xffu;
        if (filled > CSR_CBD(mecsr))
            return -XE_EIO;
        if (!filled) {
            if (xe_os_time_us() >= deadline)
                return -XE_ETIMEDOUT;
            xe_os_usleep(HECI_POLL_US);
            continue;
        }
        hdr = heci_rd(xe, HECI_ME_CB_RW);
        len = MSG_LEN(hdr);
        slots = (len + 3) / 4;
        /* the firmware puts a message into its buffer whole: what its length names must be there */
        while (((CSR_CBWP(heci_rd(xe, HECI_ME_CSR)) - CSR_CBRP(heci_rd(xe, HECI_ME_CSR))) & 0xffu) < slots) {
            if (xe_os_time_us() >= deadline)
                return -XE_EPROTO;
            xe_os_usleep(HECI_POLL_US);
        }
        for (i = 0; i < slots; i++) {
            const u32 dw = heci_rd(xe, HECI_ME_CB_RW);
            const u32 at = total + 4 * i, n = len - 4 * i < 4 ? len - 4 * i : 4;

            if (at + n <= cap)
                memcpy(buf + at, &dw, n);
        }
        total += len;
        /* "I have read": the firmware may write again; and the interrupt status it raised is cleared */
        hcsr = heci_rd(xe, HECI_H_CSR);
        heci_wr(xe, HECI_H_CSR, hcsr | CSR_IG | (hcsr & CSR_IS));
        if (first) {
            first_hdr = hdr;
            first = false;
        } else if (MSG_ME(hdr) != MSG_ME(first_hdr) || MSG_HOST(hdr) != MSG_HOST(first_hdr)) {
            return -XE_EPROTO;              /* a piece of another message in the middle of one */
        }
        if (hdr & MSG_COMPLETE)
            break;
    }
    h->received++;
    *hdr_out = first_hdr;
    *len_out = total < cap ? total : cap;
    return 0;
}

/*
 * Waits for one message: a bus message whose first byte is `hbm` (hbm != 0; HBM_FLOW_CONTROL: a credit for the
 * connection), or a client message from the connection's firmware client (hbm == 0). What else arrives meanwhile
 * is taken care of: a credit for the connection is counted, a stop request ends the conversation, anything else is
 * counted and dropped.
 */
static void heci_client_record(struct xe_heci *h, const u8 *props, u32 len)
{
    struct xe_heci_client *c = NULL;
    u32 i;

    /* command, address, status (or reserved), reserved; then the UUID, protocol version, connections, fixed address,
     * flags, and the longest message */
    if (len < 4 + 16 + 4 + 4)
        return;
    for (i = 0; i < h->nclients; i++)
        if (h->client[i].addr == props[1])
            c = &h->client[i];
    if (!c) {
        if (h->nclients == XE_HECI_MAX_CLIENTS)
            return;
        c = &h->client[h->nclients++];
    }
    c->addr = props[1];
    memcpy(c->uuid, props + 4, 16);
    c->fixed = props[4 + 16 + 2];
    memcpy(&c->max_msg, props + 4 + 16 + 4, 4);
}

static int heci_write(struct xe_device *xe, u32 hdr, const void *body, u32 len, u32 timeout_ms);

static int heci_wait(struct xe_device *xe, u8 hbm, u32 *hdr_out, u8 *buf, u32 cap, u32 *len, u32 timeout_ms)
{
    struct xe_heci *h = &xe->heci;
    const u64 deadline = xe_os_time_us() + (u64)timeout_ms * 1000;

    for (;;) {
        u32 hdr = 0;
        int ret;

        ret = heci_read(xe, &hdr, buf, cap, len, deadline);

        if (ret) {
            if (ret == -XE_ETIMEDOUT)
                h->timeouts++;
            return ret;
        }
        if (!MSG_ME(hdr) && !MSG_HOST(hdr) && *len >= 1) {
            if (buf[0] == HBM_FLOW_CONTROL && *len >= 3) {
                if (h->connected && buf[1] == h->conn_me && buf[2] == h->conn_host) {
                    h->tx_credits++;
                    if (hbm == HBM_FLOW_CONTROL) {
                        *hdr_out = hdr;
                        return 0;
                    }
                } else {
                    h->stray++;
                }
                continue;
            }
            if (buf[0] == HBM_ADD_CLIENT_REQ && *len >= 4) {
                /* a client the firmware has only now: it is noted, and the firmware is told so */
                const u8 res[4] = { HBM_ADD_CLIENT_REQ | HBM_RESPONSE, buf[1], 0, 0 };

                heci_client_record(h, buf, *len);
                h->added++;
                ret = heci_write(xe, MSG_HDR(0, 0, sizeof(res)), res, sizeof(res), HECI_HBM_TIMEOUT_MS);
                if (ret)
                    return ret;
                if (hbm == HBM_ADD_CLIENT_REQ) {
                    *hdr_out = hdr;
                    return 0;
                }
                continue;
            }
            if (hbm && buf[0] == hbm) {
                *hdr_out = hdr;
                return 0;
            }
            if (buf[0] == HBM_STOP_REQ_FROM_FW)
                return -XE_EPIPE;
            h->stray++;
            continue;
        }
        if (!hbm && h->connected && MSG_ME(hdr) == h->conn_me && MSG_HOST(hdr) == h->conn_host) {
            *hdr_out = hdr;
            return 0;
        }
        h->stray++;
    }
}

static int hbm_exchange(struct xe_device *xe, const u8 *req, u32 req_len, u8 *res, u32 cap, u32 *len, u32 timeout_ms)
{
    u32 hdr = 0;
    int ret = heci_write(xe, MSG_HDR(0, 0, req_len), req, req_len, HECI_HBM_TIMEOUT_MS);

    if (ret)
        return ret;
    return heci_wait(xe, (u8)(req[0] | HBM_RESPONSE), &hdr, res, cap, len, timeout_ms);
}

/*
 * The bus conversation from its start to the list of the firmware's clients: the version (2.2, the first with what
 * is needed here), the capabilities (the GSC's extended header must be granted), which addresses have a client,
 * and each client's properties.
 */
int xe_heci_start(struct xe_device *xe)
{
    struct xe_heci *h = &xe->heci;
    u8 req[8], res[64];
    u32 len = 0, addr;
    int ret;

    ret = xe_heci_reset(xe);
    if (ret)
        return ret;

    memset(req, 0, sizeof(req));
    req[0] = HBM_START_REQ;
    req[2] = HBM_VERSION_MINOR;
    req[3] = HBM_VERSION_MAJOR;
    ret = hbm_exchange(xe, req, 4, res, sizeof(res), &len, HECI_HBM_TIMEOUT_MS);
    if (ret)
        return heci_fail(xe, "the firmware did not answer the bus protocol's start", ret);
    if (len < 4)
        return heci_fail(xe, "the answer to the bus protocol's start is too short", -XE_EPROTO);
    h->minor = res[1] ? HBM_VERSION_MINOR : res[2];
    h->major = res[1] ? HBM_VERSION_MAJOR : res[3];
    if (!res[1])
        return heci_fail(xe, "the firmware speaks an older bus protocol than 2.2, without the GSC's extended header",
                         -XE_EOPNOTSUPP);

    memset(req, 0, sizeof(req));
    req[0] = HBM_CAPS_REQ;
    req[1] = (u8)HBM_CAP_GSC;
    ret = hbm_exchange(xe, req, 4, res, sizeof(res), &len, HECI_HBM_TIMEOUT_MS);
    if (ret)
        return heci_fail(xe, "the firmware did not answer the capabilities request", ret);
    h->gsc_cap = len >= 2 && (res[1] & HBM_CAP_GSC);
    if (!h->gsc_cap)
        return heci_fail(xe, "the firmware does not grant the GSC's extended header", -XE_EOPNOTSUPP);

    memset(req, 0, sizeof(req));
    req[0] = HBM_ENUM_REQ;
    req[1] = (u8)(HBM_ENUM_ALLOW_ADD | HBM_ENUM_IMMEDIATE);
    ret = hbm_exchange(xe, req, 4, res, sizeof(res), &len, HECI_CLIENTS_TIMEOUT_MS);
    if (ret)
        return heci_fail(xe, "the firmware did not list its clients", ret);
    if (len < 4 + 32)
        return heci_fail(xe, "the list of clients is too short", -XE_EPROTO);
    memcpy(h->valid, res + 4, 32);

    for (addr = 1; addr < 256; addr++) {
        u8 props[64];

        if (!(h->valid[addr / 8] & BIT(addr % 8)))
            continue;
        memset(req, 0, sizeof(req));
        req[0] = HBM_PROPS_REQ;
        req[1] = (u8)addr;
        ret = hbm_exchange(xe, req, 4, props, sizeof(props), &len, HECI_HBM_TIMEOUT_MS);
        if (ret)
            return heci_fail(xe, "the firmware did not describe a client", ret);
        if (props[1] != addr || props[2])
            continue;
        heci_client_record(h, props, len);
    }
    h->up = true;
    return 0;
}

/*
 * The client with this UUID, waited for if the firmware does not have it yet: a firmware that was allowed to adds
 * clients to its list when they come up. NULL when it is not there by the end of the time.
 */
const struct xe_heci_client *xe_heci_wait_client(struct xe_device *xe, const u8 uuid[16], u32 timeout_ms)
{
    const u64 deadline = xe_os_time_us() + (u64)timeout_ms * 1000;
    const struct xe_heci_client *c;

    while (!(c = xe_heci_find(xe, uuid))) {
        const u64 now = xe_os_time_us();
        u8 buf[64];
        u32 hdr = 0, len = 0;
        int ret;

        if (!xe->heci.up || now >= deadline)
            return NULL;
        ret = heci_wait(xe, HBM_ADD_CLIENT_REQ, &hdr, buf, sizeof(buf), &len, (u32)((deadline - now + 999) / 1000));
        if (ret) {
            if (ret != -XE_ETIMEDOUT)
                heci_fail(xe, "the wait for the firmware to add a client ended early", ret);
            return NULL;
        }
    }
    return c;
}

const struct xe_heci_client *xe_heci_find(const struct xe_device *xe, const u8 uuid[16])
{
    const struct xe_heci *h = &xe->heci;
    u32 i;

    for (i = 0; i < h->nclients; i++)
        if (!memcmp(h->client[i].uuid, uuid, 16))
            return &h->client[i];
    return NULL;
}

/*
 * A connection to one of the firmware's clients, and the first credit the firmware gives for it. A client with a
 * fixed address has no connection to make: it is talked to from the host's address 0, and neither side counts
 * credits (an A750's GSC has its PXP client so).
 */
int xe_heci_connect(struct xe_device *xe, const struct xe_heci_client *c)
{
    struct xe_heci *h = &xe->heci;
    u8 req[4] = { HBM_CONNECT_REQ, c->addr, XE_HECI_HOST_ADDR, 0 }, res[16];
    u32 len = 0, hdr = 0;
    int ret;

    if (!h->up)
        return -XE_EINVAL;
    h->conn_fixed = c->fixed != 0;
    if (h->conn_fixed) {
        h->conn_me = c->addr;
        h->conn_host = 0;
        h->connected = true;
        h->tx_credits = 0;
        return 0;
    }
    h->conn_me = c->addr;
    h->conn_host = XE_HECI_HOST_ADDR;
    h->connected = true;                    /* (a credit may come right behind the answer) */
    h->tx_credits = 0;
    ret = hbm_exchange(xe, req, sizeof(req), res, sizeof(res), &len, HECI_CONNECT_TIMEOUT_MS);
    if (!ret && (len < 4 || res[1] != c->addr || res[2] != XE_HECI_HOST_ADDR))
        ret = -XE_EPROTO;
    if (!ret && res[3] && res[3] != HBM_STATUS_ALREADY)
        ret = -XE_EACCES;
    if (ret) {
        h->connected = false;
        return heci_fail(xe, "the firmware's client could not be connected to", ret);
    }
    /* the firmware gives the host its first credit by itself */
    while (!h->tx_credits) {
        ret = heci_wait(xe, HBM_FLOW_CONTROL, &hdr, res, sizeof(res), &len, HECI_HBM_TIMEOUT_MS);
        if (ret)
            return heci_fail(xe, "the firmware gave no credit for the connection", ret);
    }
    return 0;
}

/* A message to a client with a fixed address: no connection, no credits, and no answer is waited for. */
int xe_heci_send_fixed(struct xe_device *xe, const struct xe_heci_client *c, const void *msg, u32 len)
{
    int ret;

    if (!xe->heci.up || !c->fixed)
        return -XE_EINVAL;
    ret = heci_write(xe, MSG_HDR(c->addr, 0, len), msg, len, HECI_HBM_TIMEOUT_MS);
    return ret ? heci_fail(xe, "a message to a fixed-address client could not be written", ret) : 0;
}

/*
 * A command for the GSC over the connection: the request lies in video memory at in_addr (in_len bytes of it), the
 * answer goes to out_addr (up to out_len); both are the card's own addresses. Returns the bytes the GSC wrote, or a
 * negative error.
 */
int xe_heci_gsc_command(struct xe_device *xe, u8 client_id, u32 fence_id, u64 in_addr, u32 in_len, u64 out_addr,
                        u32 out_len, u32 timeout_ms)
{
    struct xe_heci *h = &xe->heci;
    u8 msg[4 + 12 + 2 * 12], credit[8] = { HBM_FLOW_CONTROL, h->conn_me, h->conn_host, 0, 0, 0, 0, 0 }, res[64];
    u32 hdr = 0, len = 0, dw;
    int ret;

    if (!h->up || !h->connected)
        return -XE_EINVAL;
    if (!h->conn_fixed && !h->tx_credits)
        return heci_fail(xe, "no credit to send the GSC a command with", -XE_EBUSY);

    memset(msg, 0, sizeof(msg));
    /* the list of extended headers: one of them, of 9 dwords */
    msg[0] = 1;
    msg[1] = (12 + 2 * 12) / 4;
    /* the GSC's: its kind and length in dwords, whose command it is, the kind of addresses, how many in and out */
    msg[4] = EXT_HDR_GSC;
    msg[5] = (12 + 2 * 12) / 4;
    msg[6] = client_id;
    msg[7] = GSC_ADDRESS_PHYSICAL_SGL;
    memcpy(msg + 8, &fence_id, 4);
    msg[12] = 1;
    msg[13] = 1;
    dw = lower_32_bits(in_addr);   memcpy(msg + 16, &dw, 4);
    dw = upper_32_bits(in_addr);   memcpy(msg + 20, &dw, 4);
    memcpy(msg + 24, &in_len, 4);
    dw = lower_32_bits(out_addr);  memcpy(msg + 28, &dw, 4);
    dw = upper_32_bits(out_addr);  memcpy(msg + 32, &dw, 4);
    memcpy(msg + 36, &out_len, 4);

    if (!h->conn_fixed)
        h->tx_credits--;
    ret = heci_write(xe, MSG_HDR(h->conn_me, h->conn_host, sizeof(msg)) | MSG_EXTENDED, msg, sizeof(msg),
                     HECI_HBM_TIMEOUT_MS);
    /* over a connection the firmware answers only with a credit of the host's */
    if (!ret && !h->conn_fixed)
        ret = heci_write(xe, MSG_HDR(0, 0, sizeof(credit)), credit, sizeof(credit), HECI_HBM_TIMEOUT_MS);
    if (ret)
        return heci_fail(xe, "the command for the GSC could not be written", ret);

    ret = heci_wait(xe, 0, &hdr, res, sizeof(res), &len, timeout_ms);
    if (ret)
        return heci_fail(xe, "the GSC did not answer the command", ret);
    /* the answer: a list of one extended header, the GSC's, of 3 dwords: client, fence, bytes written */
    if (!(hdr & MSG_EXTENDED) || len < 4 + 12 || res[0] < 1 || res[4] != EXT_HDR_GSC || res[5] < 3)
        return heci_fail(xe, "the GSC's answer is not an extended header of its kind", -XE_EPROTO);
    memcpy(&dw, res + 8, 4);
    if (res[6] != client_id || dw != fence_id)
        return heci_fail(xe, "the GSC answered another command than the one sent", -XE_EPROTO);
    memcpy(&dw, res + 12, 4);
    return dw > 0x7fffffffu ? -XE_EPROTO : (int)dw;
}
