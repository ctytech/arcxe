// SPDX-License-Identifier: MIT
/*
 * GuC: the microcontroller on the card that schedules contexts on the engines. Nothing can be rendered until its
 * firmware is loaded, authenticated by the boot ROM, and answering.
 *
 * Two loads, as in Linux. The first (xe_uc_init_hwconfig) uses a minimal ADS and ends with the hwconfig table read
 * over the register-based message channel. The second (xe_uc_init_post_hwconfig, xe_uc_init_hw) resets the GuC
 * and starts it again with the full ADS and the platform's workaround flags, after which the buffer-based channel
 * (xe_guc_ct.c) is opened and contexts can be submitted (xe_guc_submit.c).
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe: xe_guc.c (guc_ctl_*, guc_init_params,
 * guc_init_params_post_hwconfig, guc_write_params, xe_guc_reset, guc_prepare_xfer, guc_xfer_rsa, guc_load_done,
 * guc_wait_ucode, __xe_guc_upload, xe_guc_upload, xe_guc_min_load_for_hwconfig, xe_guc_mmio_send_recv,
 * guc_self_cfg, xe_guc_notify, guc_handle_mmio_msg, xe_guc_enable_communication, xe_guc_post_load_init,
 * xe_guc_sanitize), xe_uc_fw.c (uc_fw_xfer), xe_guc_hwconfig.c and xe_guc_pc.c (pc_set_cur_freq,
 * tgl_init_fused_rp_values). Copyright (c) 2022-2024 Intel Corporation.
 *
 * Differences from Linux: the GuC is told it will be given frequency control (SLPC) as on Linux, but that is only
 * started at level 8 (xe_guc_pc.c), after everything that was proven without it; until then the GuC is in the
 * state Linux runs its first jobs in.
 */
#include <string.h>

#include "xe_core.h"
#include "abi/guc_actions_abi.h"
#include "abi/guc_messages_abi.h"
#include "abi/guc_errors_abi.h"

/* Log buffer: one header page, then the crash, debug and capture areas (Linux's non-debug sizes). */
#define CRASH_BUFFER_SIZE       SZ_8K
#define DEBUG_BUFFER_SIZE       SZ_64K
#define CAPTURE_BUFFER_SIZE     SZ_16K
#define GUC_LOG_SIZE            (XE_PAGE_SIZE + CRASH_BUFFER_SIZE + DEBUG_BUFFER_SIZE + CAPTURE_BUFFER_SIZE)

#define GUC_LOG_LEVEL_IS_VERBOSE(x)     ((x) > 1)
#define GUC_LOG_LEVEL_TO_VERBOSITY(x)   (GUC_LOG_LEVEL_IS_VERBOSE(x) ? (x) - 2 : 0)

#define RP_STATE_CAP            XE_REG(0x140000 + 0x5998)
#define   RP0_MASK              REG_GENMASK(7, 0)
#define   RPN_MASK              REG_GENMASK(23, 16)
#define GT_FREQUENCY_MULTIPLIER 50
#define GT_FREQUENCY_SCALER     3

#define GUC_LOAD_TIMEOUT_MS     3000
#define GUC_LOAD_TIME_WARN_MS   200
#define HWCONFIG_MAX_BYTES      SZ_1M

/* --- start-up parameters ------------------------------------------------------------------------------------ */

static u32 guc_ctl_log_params_flags(const struct xe_guc *guc)
{
    const u32 offset = guc->log_ggtt >> XE_PAGE_SHIFT;

    /* None of the three sizes is a whole number of MiB, so they are counted in 4 KiB units (no *_ALLOC_UNITS). */
    BUILD_BUG_ON((CRASH_BUFFER_SIZE / SZ_4K - 1) > (GUC_LOG_CRASH_MASK >> GUC_LOG_CRASH_SHIFT));
    BUILD_BUG_ON((DEBUG_BUFFER_SIZE / SZ_4K - 1) > (GUC_LOG_DEBUG_MASK >> GUC_LOG_DEBUG_SHIFT));
    BUILD_BUG_ON((CAPTURE_BUFFER_SIZE / SZ_4K - 1) > (GUC_LOG_CAPTURE_MASK >> GUC_LOG_CAPTURE_SHIFT));

    return GUC_LOG_VALID |
           GUC_LOG_NOTIFY_ON_HALF_FULL |
           ((CRASH_BUFFER_SIZE / SZ_4K - 1) << GUC_LOG_CRASH_SHIFT) |
           ((DEBUG_BUFFER_SIZE / SZ_4K - 1) << GUC_LOG_DEBUG_SHIFT) |
           ((CAPTURE_BUFFER_SIZE / SZ_4K - 1) << GUC_LOG_CAPTURE_SHIFT) |
           (offset << GUC_LOG_BUF_ADDR_SHIFT);
}

static u32 guc_ctl_debug_flags(const struct xe_guc *guc)
{
    if (!GUC_LOG_LEVEL_IS_VERBOSE(guc->log_level))
        return GUC_LOG_DISABLED;
    return GUC_LOG_LEVEL_TO_VERBOSITY(guc->log_level) << GUC_LOG_VERBOSITY_SHIFT;
}

/* What the firmware must do differently on this card (guc_ctl_wa_flags): the out-of-band workarounds of xe_wa.c. */
static u32 guc_ctl_wa_flags(const struct xe_device *xe)
{
    u32 flags = 0;

    if (XE_WA(xe, 22012773006))
        flags |= GUC_WA_POLLCS;

    if (XE_WA(xe, 14014475959))
        flags |= GUC_WA_HOLD_CCS_SWITCHOUT;

    if (XE_WA(xe, 22011391025))
        flags |= GUC_WA_DUAL_QUEUE;

    /* Wa_22011802037: everything before graphics 12.70 */
    if (xe->info.graphics_verx100 < 1270)
        flags |= GUC_WA_PRE_PARSER;

    if (XE_WA(xe, 22012727170) || XE_WA(xe, 22012727685))
        flags |= GUC_WA_CONTEXT_ISOLATION;

    /* Wa_18020744125 and Wa_1509372804 are for PVC. */

    if (XE_WA(xe, 14018913170))
        flags |= GUC_WA_ENABLE_TSC_CHECK_ON_RC6;

    return flags;
}

static u32 guc_ctl_feature_flags(const struct xe_device *xe)
{
    return xe->opt.no_slpc ? 0 : GUC_CTL_ENABLE_SLPC;
}

static void guc_init_params(struct xe_device *xe)
{
    struct xe_guc *guc = &xe->guc;
    u32 *params = guc->params;

    BUILD_BUG_ON(GUC_CTL_MAX_DWORDS + 2 != SOFT_SCRATCH_COUNT);

    memset(params, 0, sizeof(guc->params));
    params[GUC_CTL_LOG_PARAMS] = guc_ctl_log_params_flags(guc);
    params[GUC_CTL_FEATURE] = 0;
    params[GUC_CTL_DEBUG] = guc_ctl_debug_flags(guc);
    params[GUC_CTL_ADS] = (guc->ads_ggtt >> XE_PAGE_SHIFT) << GUC_ADS_ADDR_SHIFT;
    params[GUC_CTL_WA] = 0;
    params[GUC_CTL_DEVID] = ((u32)xe->devid << 16) | xe->revid;
}

void xe_guc_init_params_post_hwconfig(struct xe_device *xe)
{
    u32 *params = xe->guc.params;

    params[GUC_CTL_LOG_PARAMS] = guc_ctl_log_params_flags(&xe->guc);
    params[GUC_CTL_FEATURE] = guc_ctl_feature_flags(xe);
    params[GUC_CTL_DEBUG] = guc_ctl_debug_flags(&xe->guc);
    params[GUC_CTL_ADS] = (xe->guc.ads_ggtt >> XE_PAGE_SHIFT) << GUC_ADS_ADDR_SHIFT;
    params[GUC_CTL_WA] = guc_ctl_wa_flags(xe);
    params[GUC_CTL_DEVID] = ((u32)xe->devid << 16) | xe->revid;
}

/* The firmware reads these once, when it starts. */
static void guc_write_params(struct xe_device *xe)
{
    u32 i;

    xe_mmio_write32(xe, SOFT_SCRATCH(0), 0);
    for (i = 0; i < GUC_CTL_MAX_DWORDS; i++)
        xe_mmio_write32(xe, SOFT_SCRATCH(1 + i), xe->guc.params[i]);
}

/* --- load --------------------------------------------------------------------------------------------------- */

int xe_guc_reset(struct xe_device *xe)
{
    u32 gdrst = 0, status;
    int ret;

    xe_mmio_write32(xe, GDRST, GRDOM_GUC);
    ret = xe_mmio_wait32(xe, GDRST, GRDOM_GUC, 0, 5000, &gdrst, false);
    if (ret) {
        xe_err(xe, "GuC reset timed out, GDRST = %#x", gdrst);
        return ret;
    }
    status = xe_mmio_read32(xe, GUC_STATUS);
    if (!(status & GS_MIA_IN_RESET)) {
        xe_err(xe, "GuC status %#x after reset: its core should be held in reset", status);
        return -XE_EIO;
    }
    return 0;
}

/* The request is in units of 16.66 MHz. The card's power controller raises the GT clock so the load is quick. */
static void guc_raise_frequency(struct xe_device *xe)
{
    const u32 cap = xe_mmio_read32(xe, RP_STATE_CAP);

    xe->rp0_mhz = REG_FIELD_GET(RP0_MASK, cap) * GT_FREQUENCY_MULTIPLIER;
    xe->rpn_mhz = REG_FIELD_GET(RPN_MASK, cap) * GT_FREQUENCY_MULTIPLIER;
    if (!xe->rp0_mhz)
        return;

    xe_mmio_write32(xe, RP_CONTROL, RPSWCTL_ENABLE);
    xe_mmio_write32(xe, RPNSWREQ,
                    REG_FIELD_PREP(REQ_RATIO_MASK,
                                   DIV_ROUND_CLOSEST(xe->rp0_mhz * GT_FREQUENCY_SCALER, GT_FREQUENCY_MULTIPLIER)));
    xe_os_usleep(200);
    xe_mmio_write32(xe, RP_CONTROL, RPSWCTL_DISABLE);
}

static void guc_prepare_xfer(struct xe_device *xe)
{
    const u32 shim_flags = GUC_ENABLE_READ_CACHE_LOGIC |
                           GUC_ENABLE_READ_CACHE_FOR_SRAM_DATA |
                           GUC_ENABLE_READ_CACHE_FOR_WOPCM_DATA |
                           GUC_ENABLE_MIA_CLOCK_GATING;

    /* Must be programmed before the firmware is copied in. */
    xe_mmio_write32(xe, GUC_SHIM_CONTROL, shim_flags);
    xe_mmio_write32(xe, GT_PM_CONFIG, GT_DOORBELL_ENABLE);
    /* Make sure the GuC receives its timer interrupts. */
    xe_mmio_rmw32(xe, PMINTRMSK, ARAT_EXPIRED_INTRMSK, 0);
}

/*
 * The signature is handed over apart from the code: through 64 scratch registers when it is 256 bytes, or as an
 * address in the GTT when it is larger. Which one a card wants is fixed in its boot ROM.
 */
static int guc_xfer_rsa(struct xe_device *xe)
{
    const struct xe_uc_fw *fw = &xe->guc.fw;
    const u8 *rsa = (const u8 *)fw->data + xe_uc_fw_rsa_offset(fw);
    u32 i;

    if (fw->rsa_size > 256) {
        xe_mmio_write32(xe, UOS_RSA_SCRATCH(0), fw->ggtt_addr + xe_uc_fw_rsa_offset(fw));
        return 0;
    }
    if (fw->rsa_size < UOS_RSA_SCRATCH_COUNT * sizeof(u32))
        return -XE_ENOEXEC;
    for (i = 0; i < UOS_RSA_SCRATCH_COUNT; i++) {
        u32 dw;

        memcpy(&dw, rsa + i * sizeof(u32), sizeof(dw));
        xe_mmio_write32(xe, UOS_RSA_SCRATCH(i), dw);
    }
    return 0;
}

/* Has the card's DMA engine copy the CSS header and the code from the GTT mapping into WOPCM. */
static int guc_fw_xfer(struct xe_device *xe, u32 wopcm_offset, u32 dma_flags)
{
    const struct xe_uc_fw *fw = &xe->guc.fw;
    const u64 src = (u64)fw->ggtt_addr + fw->css_offset;
    u32 dma_ctrl = 0;
    int ret;

    xe_mmio_write32(xe, DMA_ADDR_0_LOW, lower_32_bits(src));
    xe_mmio_write32(xe, DMA_ADDR_0_HIGH, upper_32_bits(src) | DMA_ADDRESS_SPACE_GGTT);
    xe_mmio_write32(xe, DMA_ADDR_1_LOW, wopcm_offset);
    xe_mmio_write32(xe, DMA_ADDR_1_HIGH, DMA_ADDRESS_SPACE_WOPCM);
    xe_mmio_write32(xe, DMA_COPY_SIZE, xe_uc_fw_upload_size(fw));

    xe->guc.upload_started = true;
    xe_mmio_write32(xe, DMA_CTRL, _MASKED_BIT_ENABLE(dma_flags | START_DMA));
    ret = xe_mmio_wait32(xe, DMA_CTRL, START_DMA, 0, 100000, &dma_ctrl, false);
    if (ret)
        xe_err(xe, "the DMA of the GuC firmware did not finish, DMA_CTRL = %#x", dma_ctrl);

    xe_mmio_write32(xe, DMA_CTRL, _MASKED_BIT_DISABLE(dma_flags));
    return ret;
}

/* +1 the firmware is running, -1 it failed for good, 0 still starting. */
static int guc_load_done(u32 status)
{
    const u32 uk_val = REG_FIELD_GET(GS_UKERNEL_MASK, status);
    const u32 br_val = REG_FIELD_GET(GS_BOOTROM_MASK, status);

    switch (uk_val) {
    case XE_GUC_LOAD_STATUS_READY:
        return 1;
    case XE_GUC_LOAD_STATUS_ERROR_DEVID_BUILD_MISMATCH:
    case XE_GUC_LOAD_STATUS_GUC_PREPROD_BUILD_MISMATCH:
    case XE_GUC_LOAD_STATUS_ERROR_DEVID_INVALID_GUCTYPE:
    case XE_GUC_LOAD_STATUS_HWCONFIG_ERROR:
    case XE_GUC_LOAD_STATUS_DPC_ERROR:
    case XE_GUC_LOAD_STATUS_EXCEPTION:
    case XE_GUC_LOAD_STATUS_INIT_DATA_INVALID:
    case XE_GUC_LOAD_STATUS_MPU_DATA_INVALID:
    case XE_GUC_LOAD_STATUS_INIT_MMIO_SAVE_RESTORE_INVALID:
        return -1;
    }

    switch (br_val) {
    case XE_BOOTROM_STATUS_NO_KEY_FOUND:
    case XE_BOOTROM_STATUS_RSA_FAILED:
    case XE_BOOTROM_STATUS_PAVPC_FAILED:
    case XE_BOOTROM_STATUS_WOPCM_FAILED:
    case XE_BOOTROM_STATUS_LOADLOC_FAILED:
    case XE_BOOTROM_STATUS_JUMP_FAILED:
    case XE_BOOTROM_STATUS_RC6CTXCONFIG_FAILED:
    case XE_BOOTROM_STATUS_MPUMAP_INCORRECT:
    case XE_BOOTROM_STATUS_EXCEPTION:
    case XE_BOOTROM_STATUS_PROD_KEY_CHECK_FAILURE:
        return -1;
    }
    return 0;
}

/*
 * The status register steps through many intermediate values at no fixed pace, so the wait is for "any change",
 * repeated, with the total time kept here.
 */
static int guc_wait_ucode(struct xe_device *xe)
{
    struct xe_guc *guc = &xe->guc;
    const u64 before = xe_os_time_us();
    u32 status = 0, ukernel, bootrom;
    u64 ms;
    int done;

    for (;;) {
        const u32 last = status & (GS_UKERNEL_MASK | GS_BOOTROM_MASK);

        xe_mmio_wait32_not(xe, GUC_STATUS, GS_UKERNEL_MASK | GS_BOOTROM_MASK, last, 1000 * 1000, &status, false);
        ms = (xe_os_time_us() - before) / 1000;
        done = guc_load_done(status);
        if (done || ms >= GUC_LOAD_TIMEOUT_MS)
            break;
    }
    guc->status = status;
    guc->load_ms = (u32)ms;
    ukernel = REG_FIELD_GET(GS_UKERNEL_MASK, status);
    bootrom = REG_FIELD_GET(GS_BOOTROM_MASK, status);

    if (done == 1) {
        xe_info(xe, "GuC is running: status %#x after %u ms%s", status, guc->load_ms,
                guc->load_ms > GUC_LOAD_TIME_WARN_MS ? " (slow: the GT clock may be throttled)" : "");
        return 0;
    }

    xe_err(xe, "GuC load failed: status %#x after %u ms (reset %u, boot ROM %#x, firmware %#x, core %#x, auth %#x)",
           status, guc->load_ms, (u32)REG_FIELD_GET(GS_MIA_IN_RESET, status), bootrom, ukernel,
           (u32)REG_FIELD_GET(GS_MIA_MASK, status), (u32)REG_FIELD_GET(GS_AUTH_STATUS_MASK, status));
    switch (bootrom) {
    case XE_BOOTROM_STATUS_NO_KEY_FOUND:
        xe_err(xe, "the boot ROM has no key for this image, header info %#x", xe_mmio_read32(xe, GUC_HEADER_INFO));
        break;
    case XE_BOOTROM_STATUS_RSA_FAILED:
        xe_err(xe, "the boot ROM rejected the firmware's signature");
        break;
    case XE_BOOTROM_STATUS_PROD_KEY_CHECK_FAILURE:
        xe_err(xe, "the firmware is not a production build for this card");
        break;
    }
    switch (ukernel) {
    case XE_GUC_LOAD_STATUS_EXCEPTION:
        xe_err(xe, "the firmware took an exception at %#x", xe_mmio_read32(xe, SOFT_SCRATCH(13)));
        break;
    case XE_GUC_LOAD_STATUS_INIT_DATA_INVALID:
        xe_err(xe, "the firmware rejected its start-up data (ADS)");
        break;
    case XE_GUC_LOAD_STATUS_INIT_MMIO_SAVE_RESTORE_INVALID:
        xe_err(xe, "the firmware rejected the engines' register lists in its start-up data (ADS)");
        break;
    case XE_GUC_LOAD_STATUS_HWCONFIG_START:
        xe_err(xe, "the firmware was still extracting its hwconfig table");
        break;
    }
    return done ? -XE_EIO : -XE_ETIMEDOUT;
}

static int guc_upload(struct xe_device *xe)
{
    int ret;

    guc_raise_frequency(xe);
    guc_write_params(xe);
    guc_prepare_xfer(xe);

    ret = guc_xfer_rsa(xe);
    if (ret)
        return ret;
    /* The firmware expects its code at 8 KiB in WOPCM; what is below is its stack. */
    ret = guc_fw_xfer(xe, 0x2000, UOS_MOVE);
    if (ret)
        return ret;
    return guc_wait_ucode(xe);
}

/* --- register-based messages (before the buffer-based channel exists) ---------------------------------------- */

/*
 * Sends up to four dwords through the scratch registers and waits for the reply. Returns the 28 bits of data in
 * the reply's first dword, or a negative error. response, if given, receives all four reply dwords.
 */
int xe_guc_mmio_send_recv(struct xe_device *xe, const u32 *request, u32 len, u32 *response)
{
    const struct xe_reg reply_reg = VF_SW_FLAG(0);
    u32 header = 0, reply = 0;
    int retries = 10;
    int ret;
    u32 i;

    if (!len || len > VF_SW_FLAG_COUNT)
        return -XE_EINVAL;

retry:
    for (i = 0; i < len; i++)
        xe_mmio_write32(xe, VF_SW_FLAG(i), request[i]);
    xe_mmio_read32(xe, VF_SW_FLAG(VF_SW_FLAG_COUNT - 1));

    /* Raise the host-to-GuC interrupt. */
    xe_mmio_write32(xe, GUC_HOST_INTERRUPT, 0);

    ret = xe_mmio_wait32(xe, reply_reg, GUC_HXG_MSG_0_ORIGIN, FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_GUC),
                         50000, &reply, false);
    if (ret) {
        xe_err(xe, "GuC request %#x: no reply (register reads %#x)", request[0], reply);
        return ret;
    }

    header = xe_mmio_read32(xe, reply_reg);
    if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) == GUC_HXG_TYPE_NO_RESPONSE_BUSY) {
        /*
         * After BUSY the final reply is waited for again. SUCCESS and FAILURE differ in one bit and have every
         * other type bit set, which BUSY does not, so those bits are the mask.
         */
        const u32 resp_bits = GUC_HXG_TYPE_RESPONSE_SUCCESS & GUC_HXG_TYPE_RESPONSE_FAILURE;
        const u32 resp_mask = FIELD_PREP(GUC_HXG_MSG_0_TYPE, resp_bits);

        ret = xe_mmio_wait32(xe, reply_reg, resp_mask, resp_mask, 1000000, &header, false);
        if (FIELD_GET(GUC_HXG_MSG_0_ORIGIN, header) != GUC_HXG_ORIGIN_GUC)
            goto proto;
        if (ret) {
            if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) != GUC_HXG_TYPE_NO_RESPONSE_BUSY)
                goto proto;
            xe_err(xe, "GuC request %#x: still busy after 1 s (%#x)", request[0], header);
            return ret;
        }
    }

    if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) == GUC_HXG_TYPE_NO_RESPONSE_RETRY) {
        if (--retries > 0)
            goto retry;
        xe_err(xe, "GuC request %#x: asked to retry too many times", request[0]);
        return -XE_EBUSY;
    }

    if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) == GUC_HXG_TYPE_RESPONSE_FAILURE) {
        xe_err(xe, "GuC request %#x: failure %#x hint %#x", request[0],
               (u32)FIELD_GET(GUC_HXG_FAILURE_MSG_0_ERROR, header),
               (u32)FIELD_GET(GUC_HXG_FAILURE_MSG_0_HINT, header));
        return -XE_ENXIO;
    }

    if (FIELD_GET(GUC_HXG_MSG_0_TYPE, header) != GUC_HXG_TYPE_RESPONSE_SUCCESS) {
proto:
        xe_err(xe, "GuC request %#x: unexpected reply %#x", request[0], header);
        return -XE_EPROTO;
    }

    if (response) {
        response[0] = header;
        for (i = 1; i < VF_SW_FLAG_COUNT; i++)
            response[i] = xe_mmio_read32(xe, VF_SW_FLAG(i));
    }
    return (int)FIELD_GET(GUC_HXG_RESPONSE_MSG_0_DATA0, header);
}

void xe_guc_notify(struct xe_device *xe)
{
    /* The register can carry a payload; the firmware does not use it yet. */
    xe_mmio_write32(xe, GUC_HOST_INTERRUPT, 0);
}

/* One key of the GuC's own configuration. These must go over the register channel. */
static int guc_self_cfg(struct xe_device *xe, u16 key, u16 len, u64 val)
{
    const u32 request[HOST2GUC_SELF_CFG_REQUEST_MSG_LEN] = {
        FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_HOST) |
        FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_REQUEST) |
        FIELD_PREP(GUC_HXG_REQUEST_MSG_0_ACTION, GUC_ACTION_HOST2GUC_SELF_CFG),
        FIELD_PREP(HOST2GUC_SELF_CFG_REQUEST_MSG_1_KLV_KEY, key) |
        FIELD_PREP(HOST2GUC_SELF_CFG_REQUEST_MSG_1_KLV_LEN, len),
        lower_32_bits(val),
        upper_32_bits(val),
    };
    int ret;

    if (len > 2 || (len == 1 && upper_32_bits(val)))
        return -XE_EINVAL;
    ret = xe_guc_mmio_send_recv(xe, request, ARRAY_SIZE(request), NULL);
    if (ret < 0)
        return ret;
    if (ret > 1)
        return -XE_EPROTO;
    if (!ret) {
        xe_err(xe, "the GuC does not know configuration key %#x", key);
        return -XE_ENOENT;
    }
    return 0;
}

int xe_guc_self_cfg32(struct xe_device *xe, u16 key, u32 val)
{
    return guc_self_cfg(xe, key, 1, val);
}

int xe_guc_self_cfg64(struct xe_device *xe, u16 key, u64 val)
{
    return guc_self_cfg(xe, key, 2, val);
}

/* --- hwconfig ----------------------------------------------------------------------------------------------- */

/* The table is a run of { key, length in dwords, data[length] }. Finds a one-dword attribute. */
int xe_guc_hwconfig_lookup_u32(const u32 *table, u32 size_bytes, u32 key, u32 *value)
{
    u32 remaining = size_bytes / sizeof(u32);

    while (remaining >= 2) {
        const u32 k = table[0], len = table[1];

        if (len > remaining - 2)
            return -XE_EINVAL;
        if (k == key) {
            if (len != 1)
                return -XE_EINVAL;
            *value = table[2];
            return 0;
        }
        table += len + 2;
        remaining -= len + 2;
    }
    return -XE_ENOENT;
}

static int guc_hwconfig_init(struct xe_device *xe)
{
    struct xe_guc *guc = &xe->guc;
    u32 action[4] = { XE_GUC_ACTION_GET_HWCONFIG, 0, 0, 0 };
    int ret;

    /* With no buffer the firmware answers with the table's size. */
    ret = xe_guc_mmio_send_recv(xe, action, ARRAY_SIZE(action), NULL);
    if (ret < 0)
        return ret;
    if (!ret || (u32)ret > HWCONFIG_MAX_BYTES) {
        xe_err(xe, "GuC reports a hwconfig table of %d bytes", ret);
        return -XE_EINVAL;
    }
    guc->hwconfig_size = (u32)ret;

    ret = xe_ggtt_buf_alloc(xe, guc->hwconfig_size, &guc->hwconfig, &guc->hwconfig_ggtt);
    if (ret)
        return ret;

    action[1] = guc->hwconfig_ggtt;
    action[2] = 0;
    action[3] = guc->hwconfig_size;
    ret = xe_guc_mmio_send_recv(xe, action, ARRAY_SIZE(action), NULL);
    if (ret < 0)
        return ret;

    /*
     * The buffer was zeroed, and a real table starts with a non-zero key. If it is still empty the firmware wrote
     * somewhere else: the GTT mapping of host memory is not what the driver believes it is.
     */
    if (((const u32 *)guc->hwconfig.cpu)[0] == 0 && ((const u32 *)guc->hwconfig.cpu)[1] == 0) {
        xe_err(xe, "GuC said it copied %u bytes of hwconfig but the buffer is empty", guc->hwconfig_size);
        return -XE_EIO;
    }
    xe_info(xe, "hwconfig: %u bytes, written by the GuC into host memory through the global GTT",
            guc->hwconfig_size);
    return 0;
}

/* --- entry points ------------------------------------------------------------------------------------------- */

int xe_guc_init(struct xe_device *xe)
{
    struct xe_guc *guc = &xe->guc;
    struct xe_uc_fw *fw = &guc->fw;
    const char *why = "ok";
    int ret;

    fw->path = XE_GUC_FIRMWARE_PATH;
    ret = xe_os_firmware_get(xe->os, fw->path, &fw->data, &fw->size);
    if (ret) {
        fw->data = NULL;
        xe_err(xe, "GuC firmware %s is not installed (error %d); run package/fw_fetch.sh", fw->path, -ret);
        return ret;
    }
    ret = xe_uc_fw_parse_css(fw->data, fw->size, fw, &why);
    if (!ret)
        ret = xe_guc_fw_check_version(fw, &why);
    if (!ret && fw->private_data_size > SZ_16M) {
        why = "the header's private data size is implausible";
        ret = -XE_EINVAL;
    }
    if (ret) {
        xe_err(xe, "GuC firmware %s cannot be used: %s", fw->path, why);
        goto err;
    }
    xe_info(xe, "GuC firmware %u.%u.%u (interface %u.%u.%u): %u bytes of code, %u byte signature", fw->release.major,
            fw->release.minor, fw->release.patch, fw->compat.major, fw->compat.minor, fw->compat.patch,
            fw->ucode_size, fw->rsa_size);
    xe->reached = XE_STAGE_GUC_FW;

    ret = xe_ggtt_buf_alloc(xe, fw->size, &fw->dma, &fw->ggtt_addr);
    if (ret)
        goto err;
    memcpy(fw->dma.cpu, fw->data, fw->size);

    ret = xe_ggtt_buf_alloc(xe, GUC_LOG_SIZE, &guc->log, &guc->log_ggtt);
    if (ret)
        goto err;

    guc->ads_size = (u32)xe_guc_ads_layout(fw->private_data_size, NULL);
    ret = xe_ggtt_buf_alloc(xe, guc->ads_size + XE_GUC_ADS_MAX_GOLDEN_LRC_SIZE, &guc->ads, &guc->ads_ggtt);
    if (ret)
        goto err;

    /* The buffer channel's memory is allocated with the rest (xe_guc_ct_init), though only level 3 opens it. */
    if (xe->level >= XE_LEVEL_BATCH) {
        ret = xe_guc_ct_init(xe);
        if (ret)
            goto err;
    }

    guc_init_params(xe);

    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        goto err;
    ret = xe_wopcm_init(xe);
    xe_force_wake_put(xe, XE_FW_GT);
    if (ret)
        goto err;
    xe->reached = XE_STAGE_WOPCM;
    return 0;

err:
    if (ret == -XE_ENOSPC)
        xe_err(xe, "no room in the global GTT for the GuC's buffers");
    xe_guc_fini(xe);
    return ret;
}

int xe_guc_min_load_for_hwconfig(struct xe_device *xe)
{
    int ret;

    ret = xe_force_wake_get(xe, XE_FW_GT);
    if (ret)
        return ret;

    ret = xe_guc_reset(xe);
    if (ret)
        goto out;

    xe_guc_ads_populate_minimal(xe);

    ret = guc_upload(xe);
    if (ret) {
        /* Leave the GuC stopped rather than half started. */
        xe_guc_reset(xe);
        goto out;
    }
    xe->guc.running = true;
    xe->reached = XE_STAGE_GUC_LOADED;

    ret = guc_hwconfig_init(xe);
    if (ret)
        goto out;
    xe->reached = XE_STAGE_HWCONFIG;

out:
    xe_force_wake_put(xe, XE_FW_GT);
    return ret;
}

/* xe_guc_sanitize: forget what a GuC that is about to be reset was told. */
void xe_guc_sanitize(struct xe_device *xe)
{
    xe_guc_ct_disable(xe);
    xe_guc_submit_reset(xe);
    xe->guc.submission_enabled = false;
    xe->guc.full_load = false;
    xe->guc.running = false;
    /* a GuC that is started again knows nothing of the frequency control it was running */
    xe->guc.pc.started = false;
    xe->guc.pc.freq_ready = false;
    xe->guc.pc.gucrc = false;
}

/* The second load: full ADS, and the parameters xe_guc_init_params_post_hwconfig set. The caller has reset the GuC. */
int xe_guc_upload(struct xe_device *xe)
{
    int ret;

    ret = xe_guc_ads_populate(xe);
    if (ret)
        return ret;
    ret = guc_upload(xe);
    if (ret) {
        /* Leave the GuC stopped rather than half started. */
        xe_guc_reset(xe);
        return ret;
    }
    xe->guc.running = true;
    xe->guc.full_load = true;
    return 0;
}

/* Anything the firmware reported through a scratch register while it had no other channel. */
static void guc_handle_mmio_msg(struct xe_device *xe)
{
    u32 msg = xe_mmio_read32(xe, SOFT_SCRATCH(15));

    msg &= XE_GUC_RECV_MSG_EXCEPTION | XE_GUC_RECV_MSG_CRASH_DUMP_POSTED;
    xe_mmio_write32(xe, SOFT_SCRATCH(15), 0);
    if (msg & XE_GUC_RECV_MSG_CRASH_DUMP_POSTED)
        xe_err(xe, "the GuC posted a crash dump while starting");
    if (msg & XE_GUC_RECV_MSG_EXCEPTION)
        xe_err(xe, "the GuC took an exception while starting");
}

int xe_guc_enable_communication(struct xe_device *xe)
{
    int err;

    /*
     * Linux unmasks the GuC-to-host interrupt here (guc_enable_irq). This driver does it once it has taken the
     * card's interrupt (level 7, xe_guc_enable_irq below); until then, and with irq=0, the channel is polled.
     */
    err = xe_guc_ct_enable(xe);
    if (err)
        return err;
    guc_handle_mmio_msg(xe);
    return 0;
}

/*
 * guc_enable_irq: lets the GuC's "I wrote you a message" (GUC_INTR_GUC2HOST) through. The primary GuC's bits are the
 * upper half of both registers; the lower half is the media GuC's, which a DG2 does not have.
 */
void xe_guc_enable_irq(struct xe_device *xe)
{
    const u32 events = REG_FIELD_PREP(ENGINE1_MASK, GUC_INTR_GUC2HOST);

    /* Primary GuC and media GuC share a single enable bit */
    xe_mmio_write32(xe, GUC_SG_INTR_ENABLE, REG_FIELD_PREP(ENGINE1_MASK, GUC_INTR_GUC2HOST));

    /*
     * There are separate mask bits for primary and media GuCs, so use a RMW operation to avoid clobbering the
     * other GuC's setting.
     */
    xe_mmio_rmw32(xe, GUC_SG_INTR_MASK, events, 0);
}

/* xe_guc_irq_handler: the GuC's interrupt, as the top-level handler identified it. */
void xe_guc_irq_handler(struct xe_device *xe, u16 iir)
{
    if (iir & GUC_INTR_GUC2HOST) {
        xe->irq.guc++;
        xe_guc_ct_irq_handler(xe);
    }
    if (iir & ~GUC_INTR_GUC2HOST)
        xe->irq.guc_other++;
}

void xe_guc_post_load_init(struct xe_device *xe)
{
    /* xe_guc_ads_populate_post_load (golden contexts) is not ported: see xe_guc_ads.c */
    xe->guc.submission_enabled = true;
}

/* Stops the GuC, if it was ever started: from here on it reads and writes nothing. Its memory is still there. */
void xe_guc_stop(struct xe_device *xe)
{
    struct xe_guc *guc = &xe->guc;

    xe_guc_sanitize(xe);
    if (guc->upload_started && !xe_force_wake_get(xe, XE_FW_GT)) {
        xe_guc_reset(xe);
        xe_force_wake_put(xe, XE_FW_GT);
    }
    guc->upload_started = false;
}

void xe_guc_fini(struct xe_device *xe)
{
    struct xe_guc *guc = &xe->guc;

    /* The GuC must be stopped before the memory it was given goes back to the system. */
    xe_guc_stop(xe);

    xe_guc_ct_fini(xe);

    xe_ggtt_buf_free(xe, &guc->pc.bo, &guc->pc.ggtt);
    xe_ggtt_buf_free(xe, &guc->hwconfig, &guc->hwconfig_ggtt);
    xe_ggtt_buf_free(xe, &guc->ads, &guc->ads_ggtt);
    xe_ggtt_buf_free(xe, &guc->log, &guc->log_ggtt);
    xe_ggtt_buf_free(xe, &guc->fw.dma, &guc->fw.ggtt_addr);
    if (guc->fw.data) {
        xe_os_firmware_put(xe->os, guc->fw.data, guc->fw.size);
        guc->fw.data = NULL;
        guc->fw.size = 0;
    }
}
