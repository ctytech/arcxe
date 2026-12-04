// SPDX-License-Identifier: MIT
/*
 * GuC power conservation: the firmware's frequency control (SLPC: it picks the GT's frequency from how busy the
 * engines are, between a minimum and a maximum the driver may move) and, optionally, its control of RC6.
 *
 * The driver and the firmware share two pages (struct slpc_shared_data). The driver names them in a "reset" event;
 * the firmware writes its state there, and on a "query task state" event the limits it works with.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_guc_pc.c: wait_for_pc_state, pc_action_reset,
 * pc_action_query_task_state, pc_action_set_param, pc_action_setup_gucrc, decode_freq,
 * pc_get_min_freq, pc_set_min_freq, pc_get_max_freq, pc_set_max_freq, tgl_update_rpe_value, pc_update_rp_values,
 * xe_guc_pc_get_act_freq, xe_guc_pc_get_cur_freq, xe_guc_pc_get_min_freq, xe_guc_pc_set_min_freq,
 * xe_guc_pc_get_max_freq, xe_guc_pc_set_max_freq, tgl_init_fused_rp_values, xe_guc_pc_init_early,
 * pc_adjust_freq_bounds, pc_adjust_requested_freq, pc_init_freqs, xe_guc_pc_gucrc_disable, xe_guc_pc_start,
 * xe_guc_pc_stop, xe_guc_pc_init; and from xe_gt_idle.c xe_gt_idle_disable_c6. Copyright (c) 2022 Intel
 * Corporation.
 *
 * Differences from Linux:
 *   - Linux hands RC6 to the GuC at the end of xe_guc_pc_start. Here that is done only when the config asks for it
 *     (pc-gucrc=1): the card's display is still the firmware's, driven by macOS, and RC6 is left as it was found.
 *   - When RC6 is taken back from the GuC, Linux leaves it switched off: RC_CONTROL and RC_STATE are written to
 *     zero (xe_gt_idle_disable_c6). Here the two registers are put back to what they held before the GuC was given
 *     RC6. An A750 holds RC_STATE = 0x40000 as its firmware leaves it and sleeps whenever it is idle; this driver
 *     does not set RC6 up itself, so zero would leave the card with whatever zero means until the next reboot.
 *   - pc_init_pcode_freq (the power controller's table of ring frequencies) is not ported: it is for hardware with
 *     a cache shared with the CPU (has_llc), which a discrete card is not.
 *   - The paths for other hardware (MTL's registers, PVC, the frequency cap of Wa_22019338487, skip_guc_pc) are not
 *     ported. pc_set_cur_freq, which raises the frequency for the firmware load, is in xe_guc.c since level 2.
 *   - No lock: the core runs on one thread at a time.
 */
#include <string.h>

#include "xe_core.h"
#include "abi/guc_actions_abi.h"
#include "abi/guc_actions_slpc_abi.h"

#define MCHBAR_MIRROR_BASE_SNB  0x140000

#define RP_STATE_CAP            XE_REG(MCHBAR_MIRROR_BASE_SNB + 0x5998)
#define   RP0_MASK              REG_GENMASK(7, 0)
#define   RP1_MASK              REG_GENMASK(15, 8)
#define   RPN_MASK              REG_GENMASK(23, 16)

#define FREQ_INFO_REC           XE_REG(MCHBAR_MIRROR_BASE_SNB + 0x5ef0)
#define   RPE_MASK              REG_GENMASK(15, 8)

#define   CAGF_MASK             REG_GENMASK(19, 11)     /* of GT_PERF_STATUS */

#define GT_FREQUENCY_MULTIPLIER 50
#define GT_FREQUENCY_SCALER     3

#define SLPC_SHARED_SIZE        ALIGN((u32)sizeof(struct slpc_shared_data), (u32)XE_PAGE_SIZE)

#define SLPC_EVENT(id, count) \
    (FIELD_PREP(HOST2GUC_PC_SLPC_REQUEST_MSG_1_EVENT_ID, id) | \
     FIELD_PREP(HOST2GUC_PC_SLPC_REQUEST_MSG_1_EVENT_ARGC, count))

static struct slpc_shared_data *pc_shared(const struct xe_device *xe)
{
    return xe->guc.pc.bo.cpu;
}

/* A dword of the shared pages, as the firmware last wrote it (the structure is packed: no pointers into it). */
static u32 pc_shared_rd32(const struct xe_device *xe, size_t offset)
{
    const volatile u8 *p = (const volatile u8 *)pc_shared(xe) + offset;

    return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24;
}

/* The firmware's state, as it last wrote it into the shared pages; NOT_RUNNING when there are none. */
u32 xe_guc_pc_global_state(const struct xe_device *xe)
{
    if (!pc_shared(xe))
        return SLPC_GLOBAL_STATE_NOT_RUNNING;
    return pc_shared_rd32(xe, offsetof(struct slpc_shared_data, header.global_state));
}

static int wait_for_pc_state(struct xe_device *xe, enum slpc_global_state state)
{
    /* roughly 5 ms, but no need for precision (Linux); pc-wait-ms gives the firmware longer */
    const u32 timeout_us = xe->opt.pc_wait_ms ? xe->opt.pc_wait_ms * 1000 : 5000;
    u32 slept, wait = 10;

    for (slept = 0; slept < timeout_us;) {
        if (xe_guc_pc_global_state(xe) == (u32)state)
            return 0;

        xe_os_usleep(wait);
        slept += wait;
        wait <<= 1;
        if (slept + wait > timeout_us)
            wait = timeout_us - slept;
    }

    return -XE_ETIMEDOUT;
}

static int pc_action_reset(struct xe_device *xe)
{
    const u32 action[] = {
        GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST,
        SLPC_EVENT(SLPC_EVENT_RESET, 2),
        xe->guc.pc.ggtt,
        0,
    };
    int ret;

    ret = xe_guc_ct_send(xe, action, ARRAY_SIZE(action), 0, 0);
    if (ret)
        xe_err(xe, "the request to start the GuC's frequency control could not be sent (error %d)", -ret);
    else
        xe->guc.pc.resets_sent++;

    return ret;
}

static int pc_action_query_task_state(struct xe_device *xe)
{
    const u32 action[] = {
        GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST,
        SLPC_EVENT(SLPC_EVENT_QUERY_TASK_STATE, 2),
        xe->guc.pc.ggtt,
        0,
    };
    int ret;

    if (wait_for_pc_state(xe, SLPC_GLOBAL_STATE_RUNNING))
        return -XE_EAGAIN;

    /* Blocking here to ensure the results are ready before reading them */
    ret = xe_guc_ct_send_recv(xe, action, ARRAY_SIZE(action), NULL);
    if (ret < 0)
        xe_err(xe, "the GuC did not answer the query for its frequency limits (error %d)", -ret);
    else
        xe->guc.pc.queries++;

    return ret < 0 ? ret : 0;
}

static int pc_action_set_param(struct xe_device *xe, u8 id, u32 value)
{
    const u32 action[] = {
        GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST,
        SLPC_EVENT(SLPC_EVENT_PARAMETER_SET, 2),
        id,
        value,
    };
    int ret;

    if (wait_for_pc_state(xe, SLPC_GLOBAL_STATE_RUNNING))
        return -XE_EAGAIN;

    ret = xe_guc_ct_send(xe, action, ARRAY_SIZE(action), 0, 0);
    if (ret)
        xe_err(xe, "frequency control parameter %u = %u could not be sent (error %d)", id, value, -ret);
    else
        xe->guc.pc.params_set++;

    return ret;
}

static int pc_action_setup_gucrc(struct xe_device *xe, u32 mode)
{
    const u32 action[] = {
        GUC_ACTION_HOST2GUC_SETUP_PC_GUCRC,
        mode,
    };
    int ret;

    ret = xe_guc_ct_send(xe, action, ARRAY_SIZE(action), 0, 0);
    if (ret)
        xe_err(xe, "RC6 control mode %u could not be sent to the GuC (error %d)", mode, -ret);
    return ret;
}

static u32 decode_freq(u32 raw)
{
    return DIV_ROUND_CLOSEST(raw * GT_FREQUENCY_MULTIPLIER, GT_FREQUENCY_SCALER);
}

static u32 pc_task_freq(const struct xe_device *xe)
{
    return pc_shared_rd32(xe, offsetof(struct slpc_shared_data, task_state_data.freq));
}

static u32 pc_get_min_freq(const struct xe_device *xe)
{
    return decode_freq(FIELD_GET(SLPC_MIN_UNSLICE_FREQ_MASK, pc_task_freq(xe)));
}

static int pc_set_min_freq(struct xe_device *xe, u32 freq)
{
    struct xe_guc_pc *pc = &xe->guc.pc;

    /* Let's only check for the rpn-rp0 range. If max < min, min becomes a fixed request. */
    if (freq < pc->rpn_freq || freq > pc->rp0_freq)
        return -XE_EINVAL;

    /*
     * GuC policy is to elevate minimum frequency to the efficient levels. Our goal is to have the admin choices
     * respected.
     */
    pc_action_set_param(xe, SLPC_PARAM_IGNORE_EFFICIENT_FREQUENCY, freq < pc->rpe_freq);

    return pc_action_set_param(xe, SLPC_PARAM_GLOBAL_MIN_GT_UNSLICE_FREQ_MHZ, freq);
}

static u32 pc_get_max_freq(const struct xe_device *xe)
{
    return decode_freq(FIELD_GET(SLPC_MAX_UNSLICE_FREQ_MASK, pc_task_freq(xe)));
}

static int pc_set_max_freq(struct xe_device *xe, u32 freq)
{
    const struct xe_guc_pc *pc = &xe->guc.pc;

    /*
     * Let's only check for the rpn-rp0 range. If max < min, min becomes a fixed request. Also, overclocking is
     * not supported.
     */
    if (freq < pc->rpn_freq || freq > pc->rp0_freq)
        return -XE_EINVAL;

    return pc_action_set_param(xe, SLPC_PARAM_GLOBAL_MAX_GT_UNSLICE_FREQ_MHZ, freq);
}

/* The efficient frequency, as the card's power controller has resolved it. */
static void tgl_update_rpe_value(struct xe_device *xe)
{
    const u32 reg = xe_mmio_read32(xe, FREQ_INFO_REC);

    xe->guc.pc.rpe_freq = REG_FIELD_GET(RPE_MASK, reg) * GT_FREQUENCY_MULTIPLIER;
}

static void pc_update_rp_values(struct xe_device *xe)
{
    struct xe_guc_pc *pc = &xe->guc.pc;

    tgl_update_rpe_value(xe);

    /*
     * RPe is decided at runtime by PCODE. In the rare case where that's smaller than the fused min, we will trust
     * the PCODE and use that as our minimum one.
     */
    if (pc->rpe_freq < pc->rpn_freq)
        pc->rpn_freq = pc->rpe_freq;
}

/*
 * xe_guc_pc_get_act_freq: the frequency the GT is running at, in MHz. 0 while the GT is in RC6. The register is
 * outside the GT's power wells.
 */
u32 xe_guc_pc_get_act_freq(struct xe_device *xe)
{
    u32 freq;

    freq = xe_mmio_read32(xe, GT_PERF_STATUS);
    freq = REG_FIELD_GET(CAGF_MASK, freq);

    return decode_freq(freq);
}

/* xe_guc_pc_get_cur_freq: the frequency that is being asked for, in MHz. */
int xe_guc_pc_get_cur_freq(struct xe_device *xe, u32 *freq)
{
    int ret;

    /* GuC SLPC plays with cur freq request when GuCRC is enabled. Block RC6 for a more reliable read. */
    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;

    *freq = xe_mmio_read32(xe, RPNSWREQ);

    *freq = REG_FIELD_GET(REQ_RATIO_MASK, *freq);
    *freq = decode_freq(*freq);

    xe_gt_fw_put(xe);
    return 0;
}

/* xe_guc_pc_get_min_freq: the lowest frequency the GuC will choose; XE_EAGAIN while frequency control is not up. */
int xe_guc_pc_get_min_freq(struct xe_device *xe, u32 *freq)
{
    int ret;

    if (!xe->guc.pc.freq_ready)
        return -XE_EAGAIN;      /* Might be in the middle of a gt reset */

    /* GuC SLPC plays with min freq request when GuCRC is enabled. Block RC6 for a more reliable read. */
    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;

    ret = pc_action_query_task_state(xe);
    if (!ret)
        *freq = pc_get_min_freq(xe);

    xe_gt_fw_put(xe);
    return ret;
}

/* xe_guc_pc_set_min_freq: XE_EINVAL for a frequency outside what the card can do. */
int xe_guc_pc_set_min_freq(struct xe_device *xe, u32 freq)
{
    int ret;

    if (!xe->guc.pc.freq_ready)
        return -XE_EAGAIN;

    ret = pc_set_min_freq(xe, freq);
    if (ret)
        return ret;

    xe->guc.pc.user_requested_min = freq;
    return 0;
}

/* xe_guc_pc_get_max_freq: the highest frequency the GuC will choose. */
int xe_guc_pc_get_max_freq(struct xe_device *xe, u32 *freq)
{
    int ret;

    if (!xe->guc.pc.freq_ready)
        return -XE_EAGAIN;

    ret = pc_action_query_task_state(xe);
    if (ret)
        return ret;

    *freq = pc_get_max_freq(xe);
    return 0;
}

int xe_guc_pc_set_max_freq(struct xe_device *xe, u32 freq)
{
    int ret;

    if (!xe->guc.pc.freq_ready)
        return -XE_EAGAIN;

    ret = pc_set_max_freq(xe, freq);
    if (ret)
        return ret;

    xe->guc.pc.user_requested_max = freq;
    return 0;
}

/* What the card's fuses say it can do: the highest and the lowest frequency. */
static void tgl_init_fused_rp_values(struct xe_device *xe)
{
    struct xe_guc_pc *pc = &xe->guc.pc;
    const u32 reg = xe_mmio_read32(xe, RP_STATE_CAP);

    pc->rp0_freq = REG_FIELD_GET(RP0_MASK, reg) * GT_FREQUENCY_MULTIPLIER;
    pc->rpn_freq = REG_FIELD_GET(RPN_MASK, reg) * GT_FREQUENCY_MULTIPLIER;
}

/* xe_guc_pc_init_early: the card's frequency range. The registers are outside the GT's power wells. */
void xe_guc_pc_init_early(struct xe_device *xe)
{
    tgl_init_fused_rp_values(xe);
}

static int pc_adjust_freq_bounds(struct xe_device *xe)
{
    const struct xe_guc_pc *pc = &xe->guc.pc;
    int ret;

    ret = pc_action_query_task_state(xe);
    if (ret)
        goto out;

    /*
     * GuC defaults to some RPmax that is not actually achievable without overclocking. Let's adjust it to the
     * Hardware RP0, which is the regular maximum
     */
    if (pc_get_max_freq(xe) > pc->rp0_freq) {
        ret = pc_set_max_freq(xe, pc->rp0_freq);
        if (ret)
            goto out;
    }

    /* Same thing happens for Server platforms where min is listed as RPMax */
    if (pc_get_min_freq(xe) > pc->rp0_freq)
        ret = pc_set_min_freq(xe, pc->rp0_freq);

out:
    return ret;
}

static int pc_adjust_requested_freq(struct xe_device *xe)
{
    const struct xe_guc_pc *pc = &xe->guc.pc;
    int ret = 0;

    if (pc->user_requested_min != 0) {
        ret = pc_set_min_freq(xe, pc->user_requested_min);
        if (ret)
            return ret;
    }

    if (pc->user_requested_max != 0) {
        ret = pc_set_max_freq(xe, pc->user_requested_max);
        if (ret)
            return ret;
    }

    return ret;
}

static int pc_init_freqs(struct xe_device *xe)
{
    int ret;

    ret = pc_adjust_freq_bounds(xe);
    if (ret)
        goto out;

    ret = pc_adjust_requested_freq(xe);
    if (ret)
        goto out;

    pc_update_rp_values(xe);

    /* The frequencies are really ready for use only after the user requested ones got restored. */
    xe->guc.pc.freq_ready = true;

out:
    return ret;
}

/*
 * Where Linux has xe_gt_idle_disable_c6 (both registers to zero): RC6 as it was before the GuC was given it. The GT
 * well is held by the caller.
 */
static void pc_rc6_restore(struct xe_device *xe)
{
    struct xe_guc_pc *pc = &xe->guc.pc;

    if (!pc->rc_saved)
        return;
    xe_mmio_write32(xe, RC_CONTROL, pc->rc_control_found);
    xe_mmio_write32(xe, RC_STATE, pc->rc_state_found);
    pc->rc_saved = false;
    pc->rc_restores++;
}

/* xe_guc_pc_gucrc_disable: takes control of RC6 back from the GuC, and leaves RC6 as it was found. */
int xe_guc_pc_gucrc_disable(struct xe_device *xe)
{
    int ret;

    ret = pc_action_setup_gucrc(xe, GUCRC_HOST_CONTROL);
    if (ret)
        return ret;

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;

    pc_rc6_restore(xe);

    xe_gt_fw_put(xe);
    xe->guc.pc.gucrc = false;
    return 0;
}

/*
 * xe_guc_pc_start: starts the firmware's frequency control and brings its limits inside what the card can do. The
 * GuC must have been started with GUC_CTL_ENABLE_SLPC and its buffer channel must be up.
 */
int xe_guc_pc_start(struct xe_device *xe)
{
    struct xe_guc_pc *pc = &xe->guc.pc;
    struct slpc_shared_data *data = pc_shared(xe);
    int ret;

    if (!data)
        return -XE_ENODEV;

    ret = xe_gt_fw_get(xe);
    if (ret)
        return ret;

    /* What the pages say is the word of the firmware that had them before: this one has yet to speak. */
    pc->started = false;
    memset(data, 0, SLPC_SHARED_SIZE);
    data->header.size = SLPC_SHARED_SIZE;

    if (xe->opt.pc_no_start) {
        xe_info(xe, "pc-no-start: the start request is not sent, as the config asks; this stage must fail");
    } else {
        ret = pc_action_reset(xe);
        if (ret)
            goto out;
    }

    if (wait_for_pc_state(xe, SLPC_GLOBAL_STATE_RUNNING)) {
        xe_err(xe, "the GuC's frequency control did not start: its state reads %u, and %u is \"running\"",
               xe_guc_pc_global_state(xe), SLPC_GLOBAL_STATE_RUNNING);
        ret = -XE_EIO;
        goto out;
    }
    pc->started = true;

    ret = pc_init_freqs(xe);
    if (ret)
        goto out;

    /*
     * Linux after v6.12 (xe_guc_pc_start, "Enable SLPC Optimized Strategy for compute"): with this strategy the GuC
     * raises the frequency at once for the work of a queue whose policy says so (EXEC_QUEUE_FLAG_LOW_LATENCY,
     * init_policies), where it otherwise watches the load first. A GuC that refuses the parameter goes on as
     * before; Linux does not look at the answer either.
     */
    pc->strategy_compute = false;
    if (!xe->opt.no_low_latency) {
        const int set = pc_action_set_param(xe, SLPC_PARAM_STRATEGIES, SLPC_OPTIMIZED_STRATEGY_COMPUTE);

        pc->strategy_compute = !set;
        if (set)
            xe_info(xe, "the GuC did not take the frequency strategy for low-latency queues (error %d): their work is "
                    "answered as every other queue's", -set);
    }

    if (xe->opt.pc_gucrc) {
        /* what RC6 is set to now is what it goes back to when the GuC gives it up */
        const u32 control = xe_mmio_read32(xe, RC_CONTROL), state = xe_mmio_read32(xe, RC_STATE);

        ret = pc_action_setup_gucrc(xe, GUCRC_FIRMWARE_CONTROL);
        if (!ret) {
            /* (a second start finds the GuC's values there: what the first one found is what counts) */
            if (!pc->rc_saved) {
                pc->rc_control_found = control;
                pc->rc_state_found = state;
                pc->rc_saved = true;
            }
            pc->gucrc = true;
            xe_info(xe, "RC6 is the GuC's now (pc-gucrc); RC_CONTROL was %#x and RC_STATE %#x, and are put back "
                    "when it is taken from the GuC again", pc->rc_control_found, pc->rc_state_found);
        }
    }

out:
    xe_gt_fw_put(xe);
    return ret;
}

/* xe_guc_pc_stop: from here on its limits are not asked for or set. */
int xe_guc_pc_stop(struct xe_device *xe)
{
    xe->guc.pc.freq_ready = false;
    return 0;
}

/* xe_guc_pc_init: the pages shared with the firmware, and the card's frequency range. */
int xe_guc_pc_init(struct xe_device *xe)
{
    struct xe_guc_pc *pc = &xe->guc.pc;
    int ret;

    if (pc->bo.cpu)
        return 0;
    ret = xe_ggtt_buf_alloc(xe, SLPC_SHARED_SIZE, &pc->bo, &pc->ggtt);
    if (ret)
        return ret;
    xe_guc_pc_init_early(xe);
    return 0;
}

/*
 * xe_guc_pc_fini_hw, and the pages: RC6 goes back to the host if the GuC had it, while the GuC can still be told.
 * Called before the GuC is stopped; the pages are freed after it has been.
 */
void xe_guc_pc_fini(struct xe_device *xe)
{
    struct xe_guc_pc *pc = &xe->guc.pc;

    if (pc->gucrc && xe_guc_ct_enabled(xe) && !xe->wedged)
        xe_guc_pc_gucrc_disable(xe);
    /*
     * The GuC could not be told, or would not listen: it is about to be stopped, or was reset with the GT. The
     * registers are put back all the same, so that RC6 is not left as the GuC had set it.
     */
    if (pc->rc_saved && !xe_gt_fw_get(xe)) {
        pc_rc6_restore(xe);
        xe_gt_fw_put(xe);
    }
    xe_guc_pc_stop(xe);
    pc->started = false;
    pc->gucrc = false;
}
