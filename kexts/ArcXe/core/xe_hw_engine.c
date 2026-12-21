// SPDX-License-Identifier: MIT
/*
 * The engines: which ones this card has, and making one ready to be given contexts.
 *
 * The list of engines comes from the platform (graphics_xehpg and media_xehpm in Linux's xe_pci.c) with the ones
 * the fuses disable taken out. All of them are described to the GuC in the ADS. The render engine (RCS0) and the
 * copy engine (BCS0) are set up by the bring-up's levels 3 and 5; the video engines (VCS: decode and encode, VECS:
 * enhance) by the media stages (xe_media.c, config media=1), each in a power well of its own.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe: xe_hw_engine.c (engine_infos, xe_hw_engine_enable_ring,
 * hw_engine_setup_default_state, xe_hw_engine_setup_default_lrc_state, hw_engine_init_early, hw_engine_init,
 * hw_engine_setup_logical_mapping,
 * read_media_fuses, read_copy_fuses, read_compute_fuses_from_dss, xe_hw_engines_init_early,
 * xe_hw_engine_mask_per_class), xe_gt.c (xe_gt_any_hw_engine_by_reset_domain) and xe_gt_ccs_mode.h
 * (xe_gt_ccs_mode_enabled). Copyright (c) 2021-2024 Intel Corporation. An engine's workarounds, tunings and
 * whitelist come from Linux's rule tables (xe_wa.c, xe_tuning.c, xe_reg_whitelist.c through xe_rtp.c); the two
 * default-state entries a DG2 matches are written out here.
 *
 * Not ported yet: the engine classes' scheduling properties beyond the defaults a context is given, and
 * everything for the compute engines past their description.
 */
#include <string.h>

#include "xe_core.h"
#include "regs/xe_engine_regs.h"

struct engine_info {
    const char *name;
    enum xe_engine_class class;
    u16 instance;
    enum xe_fw_domain_id domain;
    u32 mmio_base;
};

/*
 * The engines a DG2 can have, each with the power well its registers are in (Linux: engine_infos' domain). A video
 * engine's well is its own: the driver wakes it for as long as it touches the engine's registers, and the GuC wakes
 * it to run a context.
 */
static const struct engine_info engine_infos[XE_NUM_HW_ENGINES] = {
    [XE_HW_ENGINE_RCS0]  = { "rcs0",  XE_ENGINE_CLASS_RENDER,        0, XE_FW_RENDER, RENDER_RING_BASE },
    [XE_HW_ENGINE_BCS0]  = { "bcs0",  XE_ENGINE_CLASS_COPY,          0, XE_FW_RENDER, BLT_RING_BASE },
    [XE_HW_ENGINE_VCS0]  = { "vcs0",  XE_ENGINE_CLASS_VIDEO_DECODE,  0, XE_FW_MEDIA_VDBOX0 + 0, BSD_RING_BASE },
    [XE_HW_ENGINE_VCS1]  = { "vcs1",  XE_ENGINE_CLASS_VIDEO_DECODE,  1, XE_FW_MEDIA_VDBOX0 + 1, BSD2_RING_BASE },
    [XE_HW_ENGINE_VCS2]  = { "vcs2",  XE_ENGINE_CLASS_VIDEO_DECODE,  2, XE_FW_MEDIA_VDBOX0 + 2, BSD3_RING_BASE },
    [XE_HW_ENGINE_VCS3]  = { "vcs3",  XE_ENGINE_CLASS_VIDEO_DECODE,  3, XE_FW_MEDIA_VDBOX0 + 3, BSD4_RING_BASE },
    [XE_HW_ENGINE_VCS4]  = { "vcs4",  XE_ENGINE_CLASS_VIDEO_DECODE,  4, XE_FW_MEDIA_VDBOX0 + 4, XEHP_BSD5_RING_BASE },
    [XE_HW_ENGINE_VCS5]  = { "vcs5",  XE_ENGINE_CLASS_VIDEO_DECODE,  5, XE_FW_MEDIA_VDBOX0 + 5, XEHP_BSD6_RING_BASE },
    [XE_HW_ENGINE_VCS6]  = { "vcs6",  XE_ENGINE_CLASS_VIDEO_DECODE,  6, XE_FW_MEDIA_VDBOX0 + 6, XEHP_BSD7_RING_BASE },
    [XE_HW_ENGINE_VCS7]  = { "vcs7",  XE_ENGINE_CLASS_VIDEO_DECODE,  7, XE_FW_MEDIA_VDBOX0 + 7, XEHP_BSD8_RING_BASE },
    [XE_HW_ENGINE_VECS0] = { "vecs0", XE_ENGINE_CLASS_VIDEO_ENHANCE, 0, XE_FW_MEDIA_VEBOX0 + 0, VEBOX_RING_BASE },
    [XE_HW_ENGINE_VECS1] = { "vecs1", XE_ENGINE_CLASS_VIDEO_ENHANCE, 1, XE_FW_MEDIA_VEBOX0 + 1, VEBOX2_RING_BASE },
    [XE_HW_ENGINE_VECS2] = { "vecs2", XE_ENGINE_CLASS_VIDEO_ENHANCE, 2, XE_FW_MEDIA_VEBOX0 + 2, XEHP_VEBOX3_RING_BASE },
    [XE_HW_ENGINE_VECS3] = { "vecs3", XE_ENGINE_CLASS_VIDEO_ENHANCE, 3, XE_FW_MEDIA_VEBOX0 + 3, XEHP_VEBOX4_RING_BASE },
    [XE_HW_ENGINE_CCS0]  = { "ccs0",  XE_ENGINE_CLASS_COMPUTE,       0, XE_FW_RENDER, COMPUTE0_RING_BASE },
    [XE_HW_ENGINE_CCS1]  = { "ccs1",  XE_ENGINE_CLASS_COMPUTE,       1, XE_FW_RENDER, COMPUTE1_RING_BASE },
    [XE_HW_ENGINE_CCS2]  = { "ccs2",  XE_ENGINE_CLASS_COMPUTE,       2, XE_FW_RENDER, COMPUTE2_RING_BASE },
    [XE_HW_ENGINE_CCS3]  = { "ccs3",  XE_ENGINE_CLASS_COMPUTE,       3, XE_FW_RENDER, COMPUTE3_RING_BASE },
};

/* graphics_xehpg.hw_engine_mask | media_xehpm.hw_engine_mask */
#define DG2_HW_ENGINE_MASK \
    (BIT_ULL(XE_HW_ENGINE_RCS0) | BIT_ULL(XE_HW_ENGINE_BCS0) | \
     GENMASK_ULL(XE_HW_ENGINE_CCS3, XE_HW_ENGINE_CCS0) | \
     GENMASK_ULL(XE_HW_ENGINE_VCS7, XE_HW_ENGINE_VCS0) | \
     GENMASK_ULL(XE_HW_ENGINE_VECS3, XE_HW_ENGINE_VECS0))

/* --- which engines exist ------------------------------------------------------------------------------------ */

u32 xe_hw_engine_mask_per_class(const struct xe_device *xe, enum xe_engine_class class)
{
    unsigned int id;
    u32 mask = 0;

    for (id = 0; id < XE_NUM_HW_ENGINES; id++) {
        const struct xe_hw_engine *hwe = &xe->gt.hw_engines[id];

        if (hwe->name && hwe->class == class)
            mask |= BIT(hwe->instance);
    }
    return mask;
}

/* More than one compute engine: the GuC is given the register that shares the compute slices between them. */
bool xe_gt_ccs_mode_enabled(const struct xe_device *xe)
{
    return __builtin_popcountll(xe->gt.engine_mask & XE_HW_ENGINE_CCS_MASK) > 1;
}

/*
 * Program CCS_MODE (0x14804, masked) for mode 1: assign every present compute slice to CCS0, matching Linux
 * v6.12 __xe_gt_apply_ccs_mode() when num_engines == 1. The caller holds XE_FW_GT and XE_FW_RENDER.
 */
void xe_gt_ccs_mode_apply(struct xe_device *xe)
{
    const u32 ccs_mask = xe_hw_engine_mask_per_class(xe, XE_ENGINE_CLASS_COMPUTE);
    u32 mode = CCS_MODE_CSLICE_0_3_MASK;
    u32 cslice;

    if (!ccs_mask)
        return;
    for (cslice = 0; cslice < 4; cslice++) {
        if (ccs_mask & BIT(cslice))
            mode &= ~((u32)CCS_MODE_CSLICE_MASK << (cslice * 3u));
    }
    xe_mmio_write32(xe, CCS_MODE, (CCS_MODE_CSLICE_0_3_MASK << 16) | mode);
}

/* The render and compute engines reset together; the first of them stands for the group. */
struct xe_hw_engine *xe_gt_any_hw_engine_by_reset_domain(struct xe_device *xe, enum xe_engine_class class)
{
    struct xe_hw_engine *hwe;
    unsigned int id;

    for_each_hw_engine(hwe, xe, id) {
        switch (class) {
        case XE_ENGINE_CLASS_RENDER:
        case XE_ENGINE_CLASS_COMPUTE:
            if (hwe->class == XE_ENGINE_CLASS_RENDER || hwe->class == XE_ENGINE_CLASS_COMPUTE)
                return hwe;
            break;
        default:
            if (hwe->class == class)
                return hwe;
        }
    }
    return NULL;
}

static void read_media_fuses(struct xe_device *xe)
{
    /* On Xe_HP and later a set bit is an engine that is present. */
    const u32 media_fuse = xe_mmio_read32(xe, GT_VEBOX_VDBOX_DISABLE);
    const u32 vdbox_mask = REG_FIELD_GET(GT_VDBOX_DISABLE_MASK, media_fuse);
    const u32 vebox_mask = REG_FIELD_GET(GT_VEBOX_DISABLE_MASK, media_fuse);
    unsigned int i, j;

    for (i = XE_HW_ENGINE_VCS0, j = 0; i <= XE_HW_ENGINE_VCS7; ++i, ++j)
        if ((xe->gt.engine_mask & BIT_ULL(i)) && !(BIT(j) & vdbox_mask))
            xe->gt.engine_mask &= ~BIT_ULL(i);
    for (i = XE_HW_ENGINE_VECS0, j = 0; i <= XE_HW_ENGINE_VECS3; ++i, ++j)
        if ((xe->gt.engine_mask & BIT_ULL(i)) && !(BIT(j) & vebox_mask))
            xe->gt.engine_mask &= ~BIT_ULL(i);
}

/* read_copy_fuses applies to graphics 12.60 only (a DG2 is 12.55 and has the one copy engine). */

static void read_compute_fuses_from_dss(struct xe_device *xe)
{
    unsigned int i, j;

    /* Only for platforms that can have more than one compute engine. */
    if (__builtin_popcountll(xe->gt.engine_mask & XE_HW_ENGINE_CCS_MASK) <= 1)
        return;
    for (i = XE_HW_ENGINE_CCS0, j = 0; i <= XE_HW_ENGINE_CCS3; ++i, ++j)
        if ((xe->gt.engine_mask & BIT_ULL(i)) && !xe_gt_topology_has_dss_in_quadrant(xe, (int)j))
            xe->gt.engine_mask &= ~BIT_ULL(i);
}

/* --- what an engine's registers must hold ------------------------------------------------------------------- */

static void hw_engine_setup_default_state(struct xe_device *xe, struct xe_hw_engine *hwe)
{
    /*
     * RING_CMD_CCTL: the MOCS entry the command streamer uses for its own accesses when a command has no field for
     * one. The uncached entry, for reads and writes.
     */
    const u32 ring_cmd_cctl_val = REG_FIELD_PREP(CMD_CCTL_WRITE_OVERRIDE_MASK, XE_DG2_MOCS_UC_INDEX) |
                                  REG_FIELD_PREP(CMD_CCTL_READ_OVERRIDE_MASK, XE_DG2_MOCS_UC_INDEX);

    const struct xe_reg_sr_entry e = {
        .reg = RING_CMD_CCTL(hwe->mmio_base),
        .clr_bits = CMD_CCTL_WRITE_OVERRIDE_MASK | CMD_CCTL_READ_OVERRIDE_MASK,
        .set_bits = ring_cmd_cctl_val,
        .read_mask = CMD_CCTL_WRITE_OVERRIDE_MASK | CMD_CCTL_READ_OVERRIDE_MASK,
    };

    xe_reg_sr_add(xe, &hwe->reg_sr, &e);
}

/*
 * xe_hw_engine_setup_default_lrc_state: registers that are saved and restored with a context, so they are loaded
 * by a context's commands (xe_ring_ops.c) and not written here. Of Linux's three entries a DG2 matches one.
 */
static void hw_engine_setup_default_lrc_state(struct xe_device *xe, struct xe_hw_engine *hwe)
{
    /*
     * BLIT_CCTL: the MOCS entries a blit uses when its command has no field for one (XY_FAST_COPY_BLT has none
     * before graphics version 20). The uncached entry, for source and destination.
     */
    const u32 blit_cctl_val = REG_FIELD_PREP(BLIT_CCTL_DST_MOCS_MASK, XE_DG2_MOCS_UC_INDEX) |
                              REG_FIELD_PREP(BLIT_CCTL_SRC_MOCS_MASK, XE_DG2_MOCS_UC_INDEX);
    const struct xe_reg_sr_entry e = {
        .reg = BLIT_CCTL(hwe->mmio_base),
        .clr_bits = BLIT_CCTL_DST_MOCS_MASK | BLIT_CCTL_SRC_MOCS_MASK,
        .set_bits = blit_cctl_val,
        .read_mask = BLIT_CCTL_DST_MOCS_MASK | BLIT_CCTL_SRC_MOCS_MASK,
    };

    if (hwe->class == XE_ENGINE_CLASS_COPY)
        xe_reg_sr_add(xe, &hwe->reg_lrc, &e);
}

static void hw_engine_init_early(struct xe_device *xe, struct xe_hw_engine *hwe, enum xe_hw_engine_id id)
{
    const struct engine_info *info = &engine_infos[id];

    memset(hwe, 0, sizeof(*hwe));
    if (!info->name || !(xe->gt.engine_mask & BIT_ULL(id)))
        return;

    hwe->name = info->name;
    hwe->class = info->class;
    hwe->instance = info->instance;
    hwe->mmio_base = info->mmio_base;
    hwe->domain = info->domain;
    hwe->id = id;

    xe_tuning_process_engine(hwe);
    xe_wa_process_engine(hwe);
    hw_engine_setup_default_state(xe, hwe);
    hw_engine_setup_default_lrc_state(xe, hwe);
    xe_reg_whitelist_process_engine(hwe);
}

/* A simple logical numbering: the engines of a class, in order. */
static void hw_engine_setup_logical_mapping(struct xe_device *xe)
{
    int class;

    for (class = 0; class < XE_ENGINE_CLASS_MAX; ++class) {
        struct xe_hw_engine *hwe;
        unsigned int id;
        u16 logical_instance = 0;

        for_each_hw_engine(hwe, xe, id)
            if ((int)hwe->class == class)
                hwe->logical_instance = logical_instance++;
    }
}

/* Reads the fuses (the GT must be awake, the DSS masks loaded) and fills in the engine table. */
int xe_hw_engines_init_early(struct xe_device *xe)
{
    unsigned int i;

    xe->gt.engine_mask = DG2_HW_ENGINE_MASK;
    read_media_fuses(xe);
    read_compute_fuses_from_dss(xe);
    if (xe->opt.only_rcs)
        xe->gt.engine_mask &= XE_HW_ENGINE_RCS_MASK;        /* an experiment: see struct xe_options */

    for (i = 0; i < XE_NUM_HW_ENGINES; i++)
        hw_engine_init_early(xe, &xe->gt.hw_engines[i], i);
    hw_engine_setup_logical_mapping(xe);
    xe_force_wake_init_engines(xe);

    if (!xe->gt.hw_engines[XE_HW_ENGINE_RCS0].name) {
        xe_err(xe, "the card reports no render engine");
        return -XE_ENODEV;
    }
    return 0;
}

/* --- making an engine ready --------------------------------------------------------------------------------- */

static void xe_hw_engine_enable_ring(struct xe_device *xe, struct xe_hw_engine *hwe)
{
    const u32 ccs_mask = xe_hw_engine_mask_per_class(xe, XE_ENGINE_CLASS_COMPUTE);

    if (hwe->class == XE_ENGINE_CLASS_COMPUTE && ccs_mask)
        xe_mmio_write32(xe, RCU_MODE, _MASKED_BIT_ENABLE(RCU_MODE_CCS_ENABLE));

    /* no interrupt goes into the status page; the status page; execlist mode; let the ring run */
    xe_hw_engine_mmio_write32(xe, hwe, RING_HWSTAM(0), ~0x0u);
    xe_hw_engine_mmio_write32(xe, hwe, RING_HWS_PGA(0), hwe->hwsp_ggtt);
    xe_hw_engine_mmio_write32(xe, hwe, RING_MODE(0), _MASKED_BIT_ENABLE(GFX_DISABLE_LEGACY_MODE));
    xe_hw_engine_mmio_write32(xe, hwe, RING_MI_MODE(0), _MASKED_BIT_DISABLE(STOP_RING));
    xe_hw_engine_mmio_read32(xe, hwe, RING_MI_MODE(0));
}

void xe_hw_engine_log_state(struct xe_device *xe, const struct xe_hw_engine *hwe, const char *why)
{
    xe_info(xe, "%s (%s): MODE %#x MI_MODE %#x HWS_PGA %#x HEAD %#x TAIL %#x START %#x CTL %#x ACTHD %#x:%08x "
            "BBADDR %#x:%08x IPEHR %#x INSTDONE %#x EIR %#x ESR %#x EXECLIST_STATUS %#x:%08x CTX_CONTROL %#x",
            hwe->name, why,
            xe_hw_engine_mmio_read32(xe, hwe, RING_MODE(0)), xe_hw_engine_mmio_read32(xe, hwe, RING_MI_MODE(0)),
            xe_hw_engine_mmio_read32(xe, hwe, RING_HWS_PGA(0)), xe_hw_engine_mmio_read32(xe, hwe, RING_HEAD(0)),
            xe_hw_engine_mmio_read32(xe, hwe, RING_TAIL(0)), xe_hw_engine_mmio_read32(xe, hwe, RING_START(0)),
            xe_hw_engine_mmio_read32(xe, hwe, RING_CTL(0)), xe_hw_engine_mmio_read32(xe, hwe, RING_ACTHD_UDW(0)),
            xe_hw_engine_mmio_read32(xe, hwe, RING_ACTHD(0)), xe_hw_engine_mmio_read32(xe, hwe, RING_BBADDR_UDW(0)),
            xe_hw_engine_mmio_read32(xe, hwe, RING_BBADDR(0)), xe_hw_engine_mmio_read32(xe, hwe, RING_IPEHR(0)),
            xe_hw_engine_mmio_read32(xe, hwe, RING_INSTDONE(0)), xe_hw_engine_mmio_read32(xe, hwe, RING_EIR(0)),
            xe_hw_engine_mmio_read32(xe, hwe, RING_ESR(0)),
            xe_hw_engine_mmio_read32(xe, hwe, RING_EXECLIST_STATUS_HI(0)),
            xe_hw_engine_mmio_read32(xe, hwe, RING_EXECLIST_STATUS_LO(0)),
            xe_hw_engine_mmio_read32(xe, hwe, RING_CONTEXT_CONTROL(0)));
}

/*
 * hw_engine_init: applies the engine's register list, gives it a status page and switches its ring to execlist
 * mode, which is what the GuC submits through. The caller holds the engine's force wake domain and the GT's.
 */
int xe_hw_engine_init(struct xe_device *xe, struct xe_hw_engine *hwe)
{
    int ret;

    if (!xe_force_wake_held(xe, hwe->domain) || !xe_force_wake_held(xe, XE_FW_GT))
        return -XE_EINVAL;

    if (!xe->opt.skip_reg_sr) {
        xe_os_checkpoint(xe->os, "engine: apply its register list");
        xe_reg_sr_apply_mmio(xe, &hwe->reg_sr);
    }

    ret = xe_ggtt_buf_alloc(xe, SZ_4K, &hwe->hwsp, &hwe->hwsp_ggtt);
    if (ret)
        return ret;

    xe_os_checkpoint(xe->os, "engine: status page, execlist mode, ring enabled");
    hwe->saved_hws_pga = xe_hw_engine_mmio_read32(xe, hwe, RING_HWS_PGA(0));
    xe_hw_engine_enable_ring(xe, hwe);
    hwe->ring_enabled = true;

    if (!(xe_hw_engine_mmio_read32(xe, hwe, RING_MODE(0)) & GFX_DISABLE_LEGACY_MODE) ||
        xe_hw_engine_mmio_read32(xe, hwe, RING_HWS_PGA(0)) != hwe->hwsp_ggtt ||
        (xe_hw_engine_mmio_read32(xe, hwe, RING_MI_MODE(0)) & STOP_RING)) {
        xe_err(xe, "%s did not take its set-up%s", hwe->name,
               xe->opt.no_engine_check ? " (going on, as the config asks)" : "");
        xe_hw_engine_log_state(xe, hwe, "after set-up");
        if (!xe->opt.no_engine_check)
            return -XE_EIO;
    }
    return 0;
}

/*
 * After a sleep: the engine was set up before (xe_hw_engine_init) and has come back from a power cycle with none of
 * it. Its register list again, and its ring pointed at the status page it already has (Linux: do_gt_restart,
 * xe_hw_engine_enable_ring for each engine). The caller holds the engine's force wake domain and the GT's.
 */
int xe_hw_engine_resume(struct xe_device *xe, struct xe_hw_engine *hwe)
{
    if (!hwe->name || !hwe->ring_enabled)
        return 0;
    if (!xe_force_wake_held(xe, hwe->domain) || !xe_force_wake_held(xe, XE_FW_GT))
        return -XE_EINVAL;
    if (!xe->opt.skip_reg_sr)
        xe_reg_sr_apply_mmio(xe, &hwe->reg_sr);
    xe_hw_engine_enable_ring(xe, hwe);
    if (!(xe_hw_engine_mmio_read32(xe, hwe, RING_MODE(0)) & GFX_DISABLE_LEGACY_MODE) ||
        xe_hw_engine_mmio_read32(xe, hwe, RING_HWS_PGA(0)) != hwe->hwsp_ggtt ||
        (xe_hw_engine_mmio_read32(xe, hwe, RING_MI_MODE(0)) & STOP_RING)) {
        xe_err(xe, "%s did not take its set-up after the sleep", hwe->name);
        xe_hw_engine_log_state(xe, hwe, "after the sleep");
        if (!xe->opt.no_engine_check)
            return -XE_EIO;
    }
    return 0;
}

/* xe_gt_hw_engine: the engine of a class with this (physical) instance number, as an interrupt's identity names it. */
struct xe_hw_engine *xe_gt_hw_engine(struct xe_device *xe, enum xe_engine_class class, u16 instance)
{
    struct xe_hw_engine *hwe;
    unsigned int id;

    for_each_hw_engine(hwe, xe, id)
        if (hwe->class == class && hwe->instance == instance)
            return hwe;
    return NULL;
}

/*
 * xe_hw_engine_handle_irq: an engine raised intr_vec. A user interrupt is the last command of a job in the ring
 * (emit_user_interrupt): the jobs of the clients' contexts on the engine that have finished get their fences
 * signalled (Linux: xe_hw_fence_irq_run), and whoever waits is woken: for a sync object, or for a job of the
 * driver's own (Linux: wake_up_all(&xe->ufence_wq), and the fence's waiters). Called from the interrupt handler.
 */
void xe_hw_engine_handle_irq(struct xe_device *xe, struct xe_hw_engine *hwe, u16 intr_vec)
{
    if (intr_vec & GT_RENDER_USER_INTERRUPT) {
        hwe->irq_user++;
        xe_hw_fence_irq_run(xe, hwe);
    }
    if (intr_vec & ~GT_RENDER_USER_INTERRUPT)
        hwe->irq_other++;
    xe_irq_wake(xe);
}

/* The status page goes back to the system, so the engine must not be left pointing at it. */
void xe_hw_engine_fini(struct xe_device *xe, struct xe_hw_engine *hwe)
{
    if (hwe->ring_enabled) {
        if (!xe_force_wake_get(xe, XE_FW_GT)) {
            if (!xe_force_wake_get(xe, hwe->domain)) {
                xe_hw_engine_mmio_write32(xe, hwe, RING_HWS_PGA(0), hwe->saved_hws_pga);
                xe_force_wake_put(xe, hwe->domain);
            }
            xe_force_wake_put(xe, XE_FW_GT);
        }
        hwe->ring_enabled = false;
    }
    xe_ggtt_buf_free(xe, &hwe->hwsp, &hwe->hwsp_ggtt);
}
