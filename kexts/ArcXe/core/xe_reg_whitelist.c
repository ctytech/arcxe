// SPDX-License-Identifier: MIT
/*
 * The register whitelist. A batch that is not privileged (every batch of a process) may load and store only the
 * registers the hardware lets it; the driver can add to those through twelve slots per engine
 * (RING_FORCE_TO_NONPRIV): a register, or a block of 4, 16 or 64 of them, for reading, writing or both, or to deny
 * what the hardware would allow. This file says which; xe_reg_sr.c writes the slots.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_reg_whitelist.c: match_not_render, register_whitelist,
 * xe_reg_whitelist_process_engine, xe_reg_whitelist_print_entry. Copyright (c) 2023 Intel Corporation. The table
 * holds the entries a DG2 can match (see xe_wa.c); those of Xe_LP, PVC and Xe2 are left out.
 */
#include "xe_core.h"
#include "regs/xe_engine_regs.h"
#include "regs/xe_oa_regs.h"
#include "xe_rtp.h"

#undef XE_REG_MCR
#define XE_REG_MCR(...)     XE_REG(__VA_ARGS__, .mcr = 1)

/* Intel's XE_RTP_PROCESS_CTX_INITIALIZER names two of the context's fields and leaves the rest to be zero. */
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

static bool match_not_render(const struct xe_gt *gt, const struct xe_hw_engine *hwe)
{
    (void)gt;
    return hwe->class != XE_ENGINE_CLASS_RENDER;
}

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winitializer-overrides"

static const struct xe_rtp_entry_sr register_whitelist[] = {
    { XE_RTP_NAME("allow_read_ctx_timestamp"),
      XE_RTP_RULES(GRAPHICS_VERSION_RANGE(1200, 1260), FUNC(match_not_render)),
      XE_RTP_ACTIONS(WHITELIST(RING_CTX_TIMESTAMP(0),
                               RING_FORCE_TO_NONPRIV_ACCESS_RD,
                               XE_RTP_ACTION_FLAG(ENGINE_BASE)))
    },
    { XE_RTP_NAME("oa_reg_render"),
      XE_RTP_RULES(GRAPHICS_VERSION_RANGE(1200, XE_RTP_END_VERSION_UNDEFINED),
                   ENGINE_CLASS(RENDER)),
      XE_RTP_ACTIONS(WHITELIST(OAG_MMIOTRIGGER,
                               RING_FORCE_TO_NONPRIV_ACCESS_RW),
                     WHITELIST(OAG_OASTATUS,
                               RING_FORCE_TO_NONPRIV_ACCESS_RD),
                     WHITELIST(OAG_OAHEADPTR,
                               RING_FORCE_TO_NONPRIV_ACCESS_RD |
                               RING_FORCE_TO_NONPRIV_RANGE_4))
    },
    { XE_RTP_NAME("oa_reg_compute"),
      XE_RTP_RULES(GRAPHICS_VERSION_RANGE(1200, XE_RTP_END_VERSION_UNDEFINED),
                   ENGINE_CLASS(COMPUTE)),
      XE_RTP_ACTIONS(WHITELIST(OAG_MMIOTRIGGER,
                               RING_FORCE_TO_NONPRIV_ACCESS_RW),
                     WHITELIST(OAG_OASTATUS,
                               RING_FORCE_TO_NONPRIV_ACCESS_RD),
                     WHITELIST(OAG_OAHEADPTR,
                               RING_FORCE_TO_NONPRIV_ACCESS_RD |
                               RING_FORCE_TO_NONPRIV_RANGE_4))
    },
    {}
};

#pragma clang diagnostic pop

/* xe_reg_whitelist_process_engine: the registers a batch on this engine is to be allowed go into the engine's list. */
void xe_reg_whitelist_process_engine(struct xe_hw_engine *hwe)
{
    struct xe_rtp_process_ctx ctx = XE_RTP_PROCESS_CTX_INITIALIZER(hwe);

    xe_rtp_process_to_sr(&ctx, register_whitelist, &hwe->reg_whitelist);
}

/* xe_reg_whitelist_print_entry: one slot, as a line of the log. */
void xe_reg_whitelist_print_entry(struct xe_device *xe, const char *engine, u32 reg,
                                  const struct xe_reg_sr_entry *entry)
{
    const u32 val = entry->set_bits;
    const char *access_str = "(invalid)";
    unsigned int range_bit = 2;
    u32 range_start, range_end;
    bool deny;

    deny = val & RING_FORCE_TO_NONPRIV_DENY;

    switch (val & RING_FORCE_TO_NONPRIV_RANGE_MASK) {
    case RING_FORCE_TO_NONPRIV_RANGE_4:
        range_bit = 4;
        break;
    case RING_FORCE_TO_NONPRIV_RANGE_16:
        range_bit = 6;
        break;
    case RING_FORCE_TO_NONPRIV_RANGE_64:
        range_bit = 8;
        break;
    }

    range_start = reg & REG_GENMASK(25, range_bit);
    range_end = range_start | REG_GENMASK(range_bit, 0);

    switch (val & RING_FORCE_TO_NONPRIV_ACCESS_MASK) {
    case RING_FORCE_TO_NONPRIV_ACCESS_RW:
        access_str = "rw";
        break;
    case RING_FORCE_TO_NONPRIV_ACCESS_RD:
        access_str = "read";
        break;
    case RING_FORCE_TO_NONPRIV_ACCESS_WR:
        access_str = "write";
        break;
    }

    xe_info(xe, "%s whitelist: registers %#x to %#x: %s %s access", engine, range_start, range_end,
            deny ? "deny" : "allow", access_str);
}
