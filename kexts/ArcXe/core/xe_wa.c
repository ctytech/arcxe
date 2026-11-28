// SPDX-License-Identifier: MIT
/*
 * Hardware workarounds: register settings the hardware's documentation asks of the driver beyond the normal
 * programming sequences. By where they are applied:
 *
 *   GT workarounds      registers of the GT as a whole. Written once (and again after a GT reset).
 *   engine workarounds  registers an engine loses when it is reset. Written when the engine is set up, and handed to
 *                       the GuC, which resets engines by itself and restores them (xe_guc_ads.c).
 *   LRC workarounds     registers that are saved and restored with a context. Loaded once, by a batch, into the
 *                       context whose image becomes the default every later context starts from (xe_gt.c).
 *   OOB workarounds     everything that is not a register write: the code asks XE_WA(xe, <number>) where it has to do
 *                       something differently.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_wa.c: gt_was, engine_was, lrc_was, oob_was (which Linux generates
 * from xe_wa_oob.rules), xe_wa_process_oob, xe_wa_process_gt, xe_wa_process_engine, xe_wa_process_lrc, xe_wa_dump,
 * xe_wa_apply_tile_workarounds. Copyright (c) 2022 Intel Corporation.
 *
 * The tables hold the entries a DG2 can match, in Linux's order and wording: those for PLATFORM(DG2) and its
 * subplatforms, and those for a range of versions that includes graphics or media 12.55. The entries of other
 * platforms (TGL, RKL, ADL, DG1, PVC, Xe_LPG, Xe_LPM+, Xe2) are left out: this driver identifies DG2 cards only.
 * Two out-of-band rules that cannot match a DG2 are kept because ported code asks for them.
 */
#include "xe_core.h"
#include "regs/xe_engine_regs.h"
#include "xe_rtp.h"

#undef XE_REG_MCR
#define XE_REG_MCR(...)     XE_REG(__VA_ARGS__, .mcr = 1)

/* Intel's XE_RTP_PROCESS_CTX_INITIALIZER names two of the context's fields and leaves the rest to be zero. */
#pragma clang diagnostic ignored "-Wmissing-field-initializers"

/* An action may give a field after the macro has (.read_mask = 0): the last one counts. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winitializer-overrides"

static const struct xe_rtp_entry_sr gt_was[] = {
    { XE_RTP_NAME("14011060649"),
      XE_RTP_RULES(MEDIA_VERSION_RANGE(1200, 1255),
                   ENGINE_CLASS(VIDEO_DECODE),
                   FUNC(xe_rtp_match_even_instance)),
      XE_RTP_ACTIONS(SET(VDBOX_CGCTL3F10(0), IECPUNIT_CLKGATE_DIS)),
      XE_RTP_ENTRY_FLAG(FOREACH_ENGINE),
    },
    { XE_RTP_NAME("14015795083"),
      XE_RTP_RULES(GRAPHICS_VERSION_RANGE(1200, 1260)),
      XE_RTP_ACTIONS(CLR(MISCCPCTL, DOP_CLOCK_GATE_RENDER_ENABLE))
    },

    /* DG2 */

    { XE_RTP_NAME("22010523718"),
      XE_RTP_RULES(SUBPLATFORM(DG2, G10)),
      XE_RTP_ACTIONS(SET(UNSLICE_UNIT_LEVEL_CLKGATE, CG3DDISCFEG_CLKGATE_DIS))
    },
    { XE_RTP_NAME("14011006942"),
      XE_RTP_RULES(SUBPLATFORM(DG2, G10)),
      XE_RTP_ACTIONS(SET(SUBSLICE_UNIT_LEVEL_CLKGATE, DSS_ROUTER_CLKGATE_DIS))
    },
    { XE_RTP_NAME("14014830051"),
      XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(CLR(SARB_CHICKEN1, COMP_CKN_IN))
    },
    { XE_RTP_NAME("18018781329"),
      XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(SET(RENDER_MOD_CTRL, FORCE_MISS_FTLB),
                     SET(COMP_MOD_CTRL, FORCE_MISS_FTLB),
                     SET(XEHP_VDBX_MOD_CTRL, FORCE_MISS_FTLB),
                     SET(XEHP_VEBX_MOD_CTRL, FORCE_MISS_FTLB))
    },
    { XE_RTP_NAME("1509235366"),
      XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(SET(XEHP_GAMCNTRL_CTRL,
                         INVALIDATION_BROADCAST_MODE_DIS |
                         GLOBAL_INVALIDATION_MODE))
    },

    {}
};

static const struct xe_rtp_entry_sr engine_was[] = {
    { XE_RTP_NAME("14010826681, 1606700617, 22010271021, 18019627453"),
      XE_RTP_RULES(GRAPHICS_VERSION_RANGE(1200, 1255), ENGINE_CLASS(RENDER)),
      XE_RTP_ACTIONS(SET(CS_DEBUG_MODE1(RENDER_RING_BASE),
                         FF_DOP_CLOCK_GATE_DISABLE))
    },

    /* DG2 */

    { XE_RTP_NAME("22013037850"),
      XE_RTP_RULES(PLATFORM(DG2), FUNC(xe_rtp_match_first_render_or_compute)),
      XE_RTP_ACTIONS(SET(LSC_CHICKEN_BIT_0_UDW,
                         DISABLE_128B_EVICTION_COMMAND_UDW))
    },
    { XE_RTP_NAME("22014226127"),
      XE_RTP_RULES(PLATFORM(DG2), FUNC(xe_rtp_match_first_render_or_compute)),
      XE_RTP_ACTIONS(SET(LSC_CHICKEN_BIT_0, DISABLE_D8_D16_COASLESCE))
    },
    { XE_RTP_NAME("18017747507"),
      XE_RTP_RULES(PLATFORM(DG2), FUNC(xe_rtp_match_first_render_or_compute)),
      XE_RTP_ACTIONS(SET(VFG_PREEMPTION_CHICKEN,
                         POLYGON_TRIFAN_LINELOOP_DISABLE))
    },
    { XE_RTP_NAME("22012826095, 22013059131"),
      XE_RTP_RULES(SUBPLATFORM(DG2, G11),
                   FUNC(xe_rtp_match_first_render_or_compute)),
      XE_RTP_ACTIONS(FIELD_SET(LSC_CHICKEN_BIT_0_UDW,
                               MAXREQS_PER_BANK,
                               REG_FIELD_PREP(MAXREQS_PER_BANK, 2)))
    },
    { XE_RTP_NAME("22013059131"),
      XE_RTP_RULES(SUBPLATFORM(DG2, G11),
                   FUNC(xe_rtp_match_first_render_or_compute)),
      XE_RTP_ACTIONS(SET(LSC_CHICKEN_BIT_0, FORCE_1_SUB_MESSAGE_PER_FRAGMENT))
    },
    { XE_RTP_NAME("14015227452"),
      XE_RTP_RULES(PLATFORM(DG2),
                   FUNC(xe_rtp_match_first_render_or_compute)),
      XE_RTP_ACTIONS(SET(ROW_CHICKEN4, XEHP_DIS_BBL_SYSPIPE))
    },
    { XE_RTP_NAME("18028616096"),
      XE_RTP_RULES(PLATFORM(DG2),
                   FUNC(xe_rtp_match_first_render_or_compute)),
      XE_RTP_ACTIONS(SET(LSC_CHICKEN_BIT_0_UDW, UGM_FRAGMENT_THRESHOLD_TO_3))
    },
    { XE_RTP_NAME("22015475538"),
      XE_RTP_RULES(PLATFORM(DG2),
                   FUNC(xe_rtp_match_first_render_or_compute)),
      XE_RTP_ACTIONS(SET(LSC_CHICKEN_BIT_0_UDW, DIS_CHAIN_2XSIMD8))
    },
    { XE_RTP_NAME("22012654132"),
      XE_RTP_RULES(SUBPLATFORM(DG2, G11),
                   FUNC(xe_rtp_match_first_render_or_compute)),
      XE_RTP_ACTIONS(SET(CACHE_MODE_SS, ENABLE_PREFETCH_INTO_IC,
                         /*
                          * Register can't be read back for verification on
                          * DG2 due to Wa_14012342262
                          */
                         .read_mask = 0))
    },
    { XE_RTP_NAME("1509727124"),
      XE_RTP_RULES(PLATFORM(DG2), ENGINE_CLASS(RENDER)),
      XE_RTP_ACTIONS(SET(SAMPLER_MODE, SC_DISABLE_POWER_OPTIMIZATION_EBB))
    },
    { XE_RTP_NAME("22012856258"),
      XE_RTP_RULES(PLATFORM(DG2), ENGINE_CLASS(RENDER)),
      XE_RTP_ACTIONS(SET(ROW_CHICKEN2, DISABLE_READ_SUPPRESSION))
    },
    { XE_RTP_NAME("22010960976, 14013347512"),
      XE_RTP_RULES(PLATFORM(DG2), ENGINE_CLASS(RENDER)),
      XE_RTP_ACTIONS(CLR(XEHP_HDC_CHICKEN0,
                         LSC_L1_FLUSH_CTL_3D_DATAPORT_FLUSH_EVENTS_MASK))
    },
    { XE_RTP_NAME("14015150844"),
      XE_RTP_RULES(PLATFORM(DG2), FUNC(xe_rtp_match_first_render_or_compute)),
      XE_RTP_ACTIONS(SET(XEHP_HDC_CHICKEN0, DIS_ATOMIC_CHAINING_TYPED_WRITES,
                         XE_RTP_NOCHECK))
    },

    {}
};

static const struct xe_rtp_entry_sr lrc_was[] = {
    /* DG2 */

    { XE_RTP_NAME("16013271637"),
      XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(SET(XEHP_SLICE_COMMON_ECO_CHICKEN1,
                         MSC_MSAA_REODER_BUF_BYPASS_DISABLE))
    },
    { XE_RTP_NAME("14014947963"),
      XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(FIELD_SET(VF_PREEMPTION,
                               PREEMPTION_VERTEX_COUNT,
                               0x4000))
    },
    { XE_RTP_NAME("18018764978"),
      XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(SET(XEHP_PSS_MODE2,
                         SCOREBOARD_STALL_FLUSH_CONTROL))
    },
    { XE_RTP_NAME("18019271663"),
      XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(SET(CACHE_MODE_1, MSAA_OPTIMIZATION_REDUC_DISABLE))
    },
    { XE_RTP_NAME("14019877138"),
      XE_RTP_RULES(PLATFORM(DG2)),
      XE_RTP_ACTIONS(SET(XEHP_PSS_CHICKEN, FD_END_COLLECT))
    },

    {}
};

/*
 * Linux generates this table from xe_wa_oob.rules: one entry per workaround number, and where a number has
 * several lines there, one set of rules per line with OR between them. The order is that of the XE_WA_OOB_ names
 * in xe_core.h.
 */
static const struct xe_rtp_entry oob_was[] = {
    [XE_WA_OOB_22012773006] = { XE_RTP_NAME("22012773006"), XE_RTP_RULES(GRAPHICS_VERSION_RANGE(1200, 1250)) },
    [XE_WA_OOB_14014475959] = { XE_RTP_NAME("14014475959"),
                                XE_RTP_RULES(GRAPHICS_VERSION_RANGE(1270, 1271), GRAPHICS_STEP(A0, B0), OR,
                                             PLATFORM(DG2)) },
    [XE_WA_OOB_22011391025] = { XE_RTP_NAME("22011391025"), XE_RTP_RULES(PLATFORM(DG2)) },
    [XE_WA_OOB_22012727170] = { XE_RTP_NAME("22012727170"), XE_RTP_RULES(SUBPLATFORM(DG2, G11)) },
    [XE_WA_OOB_22012727685] = { XE_RTP_NAME("22012727685"), XE_RTP_RULES(SUBPLATFORM(DG2, G11)) },
    [XE_WA_OOB_1409600907]  = { XE_RTP_NAME("1409600907"), XE_RTP_RULES(GRAPHICS_VERSION_RANGE(1200, 1250)) },
    [XE_WA_OOB_14016763929] = { XE_RTP_NAME("14016763929"),
                                XE_RTP_RULES(SUBPLATFORM(DG2, G10), OR,
                                             SUBPLATFORM(DG2, G12)) },
    [XE_WA_OOB_22010954014] = { XE_RTP_NAME("22010954014"), XE_RTP_RULES(PLATFORM(DG2)) },
    [XE_WA_OOB_14018913170] = { XE_RTP_NAME("14018913170"),
                                XE_RTP_RULES(GRAPHICS_VERSION(2004), GRAPHICS_STEP(A0, B0), OR,
                                             MEDIA_VERSION(2000), GRAPHICS_STEP(A0, A1), OR,
                                             GRAPHICS_VERSION_RANGE(1270, 1274), OR,
                                             MEDIA_VERSION(1300), OR,
                                             PLATFORM(DG2)) },
    [XE_WA_OOB_14019789679] = { XE_RTP_NAME("14019789679"),
                                XE_RTP_RULES(GRAPHICS_VERSION(1255), OR,
                                             GRAPHICS_VERSION_RANGE(1270, 2004)) },
    {}
};

#pragma clang diagnostic pop

_Static_assert(ARRAY_SIZE(oob_was) - 1 == _XE_WA_OOB_COUNT, "one out-of-band entry per XE_WA_OOB_ name");
_Static_assert(ARRAY_SIZE(gt_was) <= 8 * sizeof(unsigned long), "a bit per GT workaround");
_Static_assert(ARRAY_SIZE(engine_was) <= 8 * sizeof(unsigned long), "a bit per engine workaround");
_Static_assert(ARRAY_SIZE(lrc_was) <= 8 * sizeof(unsigned long), "a bit per context workaround");
_Static_assert(ARRAY_SIZE(oob_was) <= 8 * sizeof(unsigned long), "a bit per out-of-band workaround");

/* How many entries each table has, the end marker not counted. Returns their sum. */
unsigned int xe_wa_table_sizes(unsigned int *gt, unsigned int *engine, unsigned int *lrc, unsigned int *oob)
{
    if (gt)
        *gt = ARRAY_SIZE(gt_was) - 1;
    if (engine)
        *engine = ARRAY_SIZE(engine_was) - 1;
    if (lrc)
        *lrc = ARRAY_SIZE(lrc_was) - 1;
    if (oob)
        *oob = ARRAY_SIZE(oob_was) - 1;
    return (unsigned int)(ARRAY_SIZE(gt_was) + ARRAY_SIZE(engine_was) + ARRAY_SIZE(lrc_was) + ARRAY_SIZE(oob_was) - 4);
}

/* xe_wa_process_oob: marks in the GT which out-of-band workarounds are active on this card. */
void xe_wa_process_oob(struct xe_device *xe)
{
    struct xe_rtp_process_ctx ctx = XE_RTP_PROCESS_CTX_INITIALIZER(&xe->gt);

    xe_rtp_process_ctx_enable_active_tracking(&ctx, &xe->gt.wa_active.oob, ARRAY_SIZE(oob_was));
    xe->gt.wa_active.oob_initialized = true;
    xe_rtp_process(&ctx, oob_was);
}

/* xe_wa_process_gt: the GT workarounds that apply to this card go into the GT's list. */
void xe_wa_process_gt(struct xe_device *xe)
{
    struct xe_rtp_process_ctx ctx = XE_RTP_PROCESS_CTX_INITIALIZER(&xe->gt);

    xe_rtp_process_ctx_enable_active_tracking(&ctx, &xe->gt.wa_active.gt, ARRAY_SIZE(gt_was));
    xe_rtp_process_to_sr(&ctx, gt_was, &xe->gt.reg_sr);
}

/* xe_wa_process_engine: the engine workarounds that apply to this engine go into its list. */
void xe_wa_process_engine(struct xe_hw_engine *hwe)
{
    struct xe_rtp_process_ctx ctx = XE_RTP_PROCESS_CTX_INITIALIZER(hwe);

    xe_rtp_process_ctx_enable_active_tracking(&ctx, &hwe_to_gt(hwe)->wa_active.engine, ARRAY_SIZE(engine_was));
    xe_rtp_process_to_sr(&ctx, engine_was, &hwe->reg_sr);
}

/*
 * xe_wa_process_lrc: the context workarounds that apply to this engine go into the list of registers a context of
 * its class is given.
 */
void xe_wa_process_lrc(struct xe_hw_engine *hwe)
{
    struct xe_rtp_process_ctx ctx = XE_RTP_PROCESS_CTX_INITIALIZER(hwe);

    xe_rtp_process_ctx_enable_active_tracking(&ctx, &hwe_to_gt(hwe)->wa_active.lrc, ARRAY_SIZE(lrc_was));
    xe_rtp_process_to_sr(&ctx, lrc_was, &hwe->reg_lrc);
}

static void dump_table(struct xe_device *xe, const char *what, unsigned long active, const char *const *names,
                       unsigned int n)
{
    char line[400];
    size_t used = 0;
    unsigned int i;

    line[0] = 0;
    for (i = 0; i < n; i++) {
        const char *name = names[i];
        size_t len;

        if (!((active >> i) & 1) || !name)
            continue;
        for (len = 0; name[len]; len++)
            ;
        if (used + len + 3 >= sizeof(line))
            break;
        if (used) {
            line[used++] = ';';
            line[used++] = ' ';
        }
        for (len = 0; name[len]; len++)
            line[used++] = name[len];
        line[used] = 0;
    }
    xe_info(xe, "%s: %s", what, used ? line : "none");
}

/* xe_wa_dump: which workarounds are active, by their numbers, in the log. */
void xe_wa_dump(struct xe_device *xe)
{
    const char *names[8 * sizeof(unsigned long)];
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(gt_was) - 1; i++)
        names[i] = gt_was[i].name;
    dump_table(xe, "GT workarounds", xe->gt.wa_active.gt, names, ARRAY_SIZE(gt_was) - 1);
    for (i = 0; i < ARRAY_SIZE(engine_was) - 1; i++)
        names[i] = engine_was[i].name;
    dump_table(xe, "engine workarounds", xe->gt.wa_active.engine, names, ARRAY_SIZE(engine_was) - 1);
    for (i = 0; i < ARRAY_SIZE(lrc_was) - 1; i++)
        names[i] = lrc_was[i].name;
    dump_table(xe, "context workarounds", xe->gt.wa_active.lrc, names, ARRAY_SIZE(lrc_was) - 1);
    for (i = 0; i < ARRAY_SIZE(oob_was) - 1; i++)
        names[i] = oob_was[i].name;
    dump_table(xe, "out-of-band workarounds", xe->gt.wa_active.oob, names, ARRAY_SIZE(oob_was) - 1);
}

/*
 * xe_wa_apply_tile_workarounds: what is outside the GT (the card's own logic around it). Such a register keeps its
 * value across any reset of the GT or of an engine, so it is written once.
 */
void xe_wa_apply_tile_workarounds(struct xe_device *xe)
{
    if (XE_WA(xe, 22010954014))
        xe_mmio_rmw32(xe, XEHP_CLOCK_GATE_DIS, 0, SGSI_SIDECLK_DIS);
}
