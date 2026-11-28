// SPDX-License-Identifier: MIT
/*
 * Tunings: register settings the hardware's documentation recommends for performance, as opposed to the ones it
 * requires for correctness (xe_wa.c). They are kept in the same three kinds of list.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_tuning.c: gt_tunings, engine_tunings, lrc_tunings,
 * xe_tuning_process_gt, xe_tuning_process_engine, xe_tuning_process_lrc. Copyright (c) 2022 Intel Corporation. The
 * tables hold the entries a DG2 can match (see xe_wa.c); those of Xe_LP, Xe_LPG and Xe2 are left out.
 */
#include "xe_core.h"
#include "xe_rtp.h"

#undef XE_REG_MCR
#define XE_REG_MCR(...)     XE_REG(__VA_ARGS__, .mcr = 1)

/* Intel's XE_RTP_PROCESS_CTX_INITIALIZER names two of the context's fields and leaves the rest to be zero. */
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

static const struct xe_rtp_entry_sr gt_tunings[] = {
    { XE_RTP_NAME("Tuning: Blend Fill Caching Optimization Disable"),
      XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(SET(XEHP_L3SCQREG7, BLEND_FILL_CACHING_OPT_DIS))
    },
    { XE_RTP_NAME("Tuning: 32B Access Enable"),
      XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(SET(XEHP_SQCM, EN_32B_ACCESS))
    },

    {}
};

static const struct xe_rtp_entry_sr engine_tunings[] = {
    { XE_RTP_NAME("Tuning: Set Indirect State Override"),
      XE_RTP_RULES(GRAPHICS_VERSION_RANGE(1200, 1274),
                   ENGINE_CLASS(RENDER)),
      XE_RTP_ACTIONS(SET(SAMPLER_MODE, INDIRECT_STATE_BASE_ADDR_OVERRIDE))
    },
    {}
};

static const struct xe_rtp_entry_sr lrc_tunings[] = {
    /* DG2 */

    { XE_RTP_NAME("Tuning: L3 cache"),
      XE_RTP_RULES(PLATFORM(DG2), ENGINE_CLASS(RENDER)),
      XE_RTP_ACTIONS(FIELD_SET(XEHP_L3SQCREG5, L3_PWM_TIMER_INIT_VAL_MASK,
                               REG_FIELD_PREP(L3_PWM_TIMER_INIT_VAL_MASK, 0x7f)))
    },
    { XE_RTP_NAME("Tuning: TDS gang timer"),
      XE_RTP_RULES(PLATFORM(DG2), ENGINE_CLASS(RENDER)),
      /* read verification is ignored as in i915 - need to check enabling */
      XE_RTP_ACTIONS(FIELD_SET_NO_READ_MASK(XEHP_FF_MODE2,
                                            FF_MODE2_TDS_TIMER_MASK,
                                            FF_MODE2_TDS_TIMER_128))
    },
    { XE_RTP_NAME("Tuning: TBIMR fast clip"),
      XE_RTP_RULES(PLATFORM(DG2), ENGINE_CLASS(RENDER)),
      XE_RTP_ACTIONS(SET(CHICKEN_RASTER_2, TBIMR_FAST_CLIP))
    },

    {}
};

void xe_tuning_process_gt(struct xe_device *xe)
{
    struct xe_rtp_process_ctx ctx = XE_RTP_PROCESS_CTX_INITIALIZER(&xe->gt);

    xe_rtp_process_to_sr(&ctx, gt_tunings, &xe->gt.reg_sr);
}

void xe_tuning_process_engine(struct xe_hw_engine *hwe)
{
    struct xe_rtp_process_ctx ctx = XE_RTP_PROCESS_CTX_INITIALIZER(hwe);

    xe_rtp_process_to_sr(&ctx, engine_tunings, &hwe->reg_sr);
}

/*
 * xe_tuning_process_lrc: the tunings that touch registers which are part of a context go into the list of
 * registers a context of the engine's class is given.
 */
void xe_tuning_process_lrc(struct xe_hw_engine *hwe)
{
    struct xe_rtp_process_ctx ctx = XE_RTP_PROCESS_CTX_INITIALIZER(hwe);

    xe_rtp_process_to_sr(&ctx, lrc_tunings, &hwe->reg_lrc);
}
