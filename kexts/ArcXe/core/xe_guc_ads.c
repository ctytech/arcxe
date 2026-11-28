// SPDX-License-Identifier: MIT
/*
 * ADS: the block of start-up data the GuC is pointed at when it starts. The minimal one is enough for the firmware
 * to load and hand out its hwconfig table; the full one tells it which engines the card has, which registers to
 * save and restore around an engine reset, and where the golden context images will be, and is what a GuC that
 * schedules contexts needs.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_guc_ads.c: the guc_ads_*_offset/size layout functions,
 * calculate_regset_size, calculate_golden_lrc_size, engine_enable_mask, guc_policies_init,
 * fill_engine_enable_masks, guc_prep_golden_lrc_null, guc_mapping_table_init(_invalid), guc_capture_list_init,
 * guc_mmio_regset_write(_one), guc_mmio_reg_state_init, xe_guc_ads_populate_minimal, xe_guc_ads_populate.
 * Copyright (c) 2022 Intel Corporation.
 *
 * Not ported, because none applies to a DG2: guc_waklv_init (no workaround KLV is selected for this platform),
 * guc_um_init_params (no unified shared memory), guc_doorbell_init (integrated only), Wa_1607983814 (older
 * hardware). xe_guc_ads_populate_post_load is not ported yet either: no default context images are recorded, so the
 * golden contexts stay as guc_prep_golden_lrc_null leaves them, which is the state Linux itself runs its first
 * jobs in.
 */
#include <string.h>

#include "xe_core.h"
#include "regs/xe_engine_regs.h"

/* Slack of a few additional entries per engine */
#define ADS_REGSET_EXTRA_MAX    8

#define PAGE_ALIGN_(x)          ALIGN((u32)(x), (u32)XE_PAGE_SIZE)

struct guc_ads_blob {
    struct guc_ads ads;
    struct guc_policies policies;
    struct guc_gt_system_info system_info;
    struct guc_engine_usage engine_usage;
    struct guc_um_init_params um_init_params;
    /* From here on the location is dynamic. */
    struct guc_mmio_reg regset[];
} __packed;

/* --- layout ------------------------------------------------------------------------------------------------- */

void xe_guc_ads_layout_for(u32 regset_bytes, u32 golden_lrc_bytes, u32 private_data_size,
                           struct xe_guc_ads_layout *out)
{
    out->regset_offset = (u32)offsetof(struct guc_ads_blob, regset);
    out->regset_size = regset_bytes;
    out->golden_lrc_offset = PAGE_ALIGN_(out->regset_offset + out->regset_size);
    out->golden_lrc_size = PAGE_ALIGN_(golden_lrc_bytes);
    out->waklv_offset = PAGE_ALIGN_(out->golden_lrc_offset + out->golden_lrc_size);
    out->waklv_size = SZ_4K;                            /* calculate_waklv_size */
    out->capture_offset = PAGE_ALIGN_(out->waklv_offset + out->waklv_size);
    out->capture_size = XE_PAGE_SIZE;                   /* guc_ads_capture_size: one empty page for now */
    out->um_queues_offset = PAGE_ALIGN_(out->capture_offset + out->capture_size);
    out->private_data_offset = PAGE_ALIGN_(out->um_queues_offset + 0);  /* DG2 has no unified shared memory */
    out->private_data_size = PAGE_ALIGN_(private_data_size);
    out->total = out->private_data_offset + out->private_data_size;
}

/*
 * Size of the ADS before the engines are known (xe_guc_ads_init runs first in Linux too), and where the firmware's
 * private data starts in it. The buffer is allocated XE_GUC_ADS_MAX_GOLDEN_LRC_SIZE larger than this, which is
 * the room the lists of the full ADS grow into.
 */
size_t xe_guc_ads_layout(u32 private_data_size, u32 *private_data_offset)
{
    struct xe_guc_ads_layout l;

    xe_guc_ads_layout_for(ADS_REGSET_EXTRA_MAX * XE_NUM_HW_ENGINES * (u32)sizeof(struct guc_mmio_reg), 0,
                          private_data_size, &l);
    if (private_data_offset)
        *private_data_offset = l.private_data_offset;
    return l.total;
}

/*
 * Beyond Linux xe's list. An engine reset also costs the engine its whitelist slots, and i915 has the GuC keep
 * those and the MOCS registers (guc_mmio_regset_init: "be extra paranoid and include all whitelist registers",
 * "add in local MOCS registers"); xe v6.12 lists neither on a DG2 (the MOCS registers only for Wa_1607983814, on
 * hardware before 12.50). From level 8 on, which is when this driver programs them, they are listed as i915 lists
 * them, unless the config asks for Linux xe's exact list (guc-regset-linux=1).
 */
static bool regset_wants_state(const struct xe_device *xe)
{
    return xe->level >= XE_LEVEL_STATE && !xe->opt.guc_regset_linux;
}

static u32 calculate_regset_size(struct xe_device *xe)
{
    struct xe_hw_engine *hwe;
    unsigned int id;
    u32 count = 0;

    for_each_hw_engine(hwe, xe, id) {
        count += hwe->reg_sr.count;
        if (regset_wants_state(xe) && hwe->reg_whitelist.count)
            count += RING_MAX_NONPRIV_SLOTS;
    }
    count += ADS_REGSET_EXTRA_MAX * XE_NUM_HW_ENGINES;
    if (regset_wants_state(xe))
        count += LNCFCMOCS_REG_COUNT;
    return count * (u32)sizeof(struct guc_mmio_reg);
}

static u32 engine_enable_mask(struct xe_device *xe, enum xe_engine_class class)
{
    return xe_hw_engine_mask_per_class(xe, class);
}

static u32 calculate_golden_lrc_size(struct xe_device *xe)
{
    u32 total_size = 0;
    unsigned int class;

    for (class = 0; class < XE_ENGINE_CLASS_MAX; ++class) {
        if (!engine_enable_mask(xe, (enum xe_engine_class)class))
            continue;
        total_size += PAGE_ALIGN_(xe_gt_lrc_size((enum xe_engine_class)class));
    }
    return total_size;
}

/* --- pieces ------------------------------------------------------------------------------------------------- */

static void guc_policies_init(struct guc_ads_blob *blob)
{
    blob->policies.dpc_promote_time = GLOBAL_POLICY_DEFAULT_DPC_PROMOTE_TIME_US;
    blob->policies.max_num_work_items = GLOBAL_POLICY_MAX_NUM_WI;
    blob->policies.global_flags = 0;
    blob->policies.is_valid = 1;
}

/* Unused entries of the engine mapping table must hold this value, not zero. */
static void guc_mapping_table_init_invalid(struct guc_ads_blob *blob)
{
    unsigned int i, j;

    for (i = 0; i < GUC_MAX_ENGINE_CLASSES; i++)
        for (j = 0; j < GUC_MAX_INSTANCES_PER_CLASS; j++)
            blob->system_info.mapping_table[i][j] = GUC_MAX_INSTANCES_PER_CLASS;
}

static void guc_mapping_table_init(struct xe_device *xe, struct guc_ads_blob *blob)
{
    struct xe_hw_engine *hwe;
    unsigned int id;

    guc_mapping_table_init_invalid(blob);
    for_each_hw_engine(hwe, xe, id) {
        const u8 guc_class = (u8)xe_engine_class_to_guc_class(hwe->class);

        blob->system_info.mapping_table[guc_class][hwe->logical_instance] = (u8)hwe->instance;
    }
}

static void fill_engine_enable_masks(struct xe_device *xe, struct guc_ads_blob *blob)
{
    u32 *masks = blob->system_info.engine_enabled_masks;

    masks[GUC_RENDER_CLASS] = engine_enable_mask(xe, XE_ENGINE_CLASS_RENDER);
    masks[GUC_BLITTER_CLASS] = engine_enable_mask(xe, XE_ENGINE_CLASS_COPY);
    masks[GUC_VIDEO_CLASS] = engine_enable_mask(xe, XE_ENGINE_CLASS_VIDEO_DECODE);
    masks[GUC_VIDEOENHANCE_CLASS] = engine_enable_mask(xe, XE_ENGINE_CLASS_VIDEO_ENHANCE);
    masks[GUC_COMPUTE_CLASS] = engine_enable_mask(xe, XE_ENGINE_CLASS_COMPUTE);
    masks[GUC_GSC_OTHER_CLASS] = engine_enable_mask(xe, XE_ENGINE_CLASS_OTHER);
}

/*
 * Until default context images have been recorded, every enabled class is pointed at the (empty) golden context
 * area, with the size the area will have. The GuC only reads it when it resets an engine.
 */
static void guc_prep_golden_lrc_null(struct xe_device *xe, struct guc_ads_blob *blob,
                                     const struct xe_guc_ads_layout *l)
{
    u8 guc_class;

    for (guc_class = 0; guc_class < GUC_MAX_ENGINE_CLASSES; ++guc_class) {
        if (!blob->system_info.engine_enabled_masks[guc_class])
            continue;
        blob->ads.eng_state_size[guc_class] = l->golden_lrc_size - (u32)xe_lrc_skip_size();
        blob->ads.golden_context_lrca[guc_class] = xe->guc.ads_ggtt + l->golden_lrc_offset;
    }
}

static void guc_capture_list_init(struct xe_device *xe, struct guc_ads_blob *blob, const struct xe_guc_ads_layout *l)
{
    const u32 addr = xe->guc.ads_ggtt + l->capture_offset;
    int i, j;

    /* An empty list for every slot (Linux has a FIXME here too). */
    for (i = 0; i < GUC_CAPTURE_LIST_INDEX_MAX; i++) {
        for (j = 0; j < GUC_MAX_ENGINE_CLASSES; j++) {
            blob->ads.capture_instance[i][j] = addr;
            blob->ads.capture_class[i][j] = addr;
        }
        blob->ads.capture_global[i] = addr;
    }
}

/*
 * The flags of an entry that say which copy of a replicated register the GuC is to save and restore, from i915
 * (Linux v6.12 drivers/gpu/drm/i915/gt/uc/intel_guc_fwif.h). The xe_guc_fwif.h of that version does not have
 * them, and its xe_guc_ads.c lists a replicated register like any other.
 */
#define GUC_REGSET_NEEDS_STEERING       BIT(1)
#define GUC_REGSET_STEERING_GROUP       GENMASK(15, 12)
#define GUC_REGSET_STEERING_INSTANCE    GENMASK(23, 20)

/*
 * One entry. A replicated register is steered, as i915 does it (guc_mcr_reg_add): "the GuC doesn't have a default
 * steering, so we need to explicitly steer all registers that need steering". Without it the GuC saves what some
 * copy holds, on an A750 one that does not exist, and after an engine reset writes that back: the engine's
 * workarounds in such registers were gone (five of the render engine's nine). guc-regset-linux=1 leaves the
 * steering out, as Linux xe v6.12 does.
 */
static void guc_mmio_regset_write_one(struct xe_device *xe, struct guc_mmio_reg *regset, struct xe_reg reg,
                                      unsigned int n_entry)
{
    u32 flags = reg.masked ? GUC_REGSET_MASKED : 0;

    if (reg.mcr && !xe->opt.guc_regset_linux) {
        const struct xe_reg_mcr reg_mcr = { .__reg = reg };
        u8 group = 0, instance = 0;

        xe_gt_mcr_steering_for_guc(xe, reg_mcr, &group, &instance);
        flags |= GUC_REGSET_NEEDS_STEERING | FIELD_PREP(GUC_REGSET_STEERING_GROUP, group) |
                 FIELD_PREP(GUC_REGSET_STEERING_INSTANCE, instance);
    }
    regset[n_entry].offset = reg.addr;
    regset[n_entry].value = 0;
    regset[n_entry].flags = flags;
    regset[n_entry].mask = 0;
}

static unsigned int guc_mmio_regset_write(struct xe_device *xe, struct guc_mmio_reg *regset, struct xe_hw_engine *hwe)
{
    const struct xe_hw_engine *hwe_rcs_reset_domain =
        xe_gt_any_hw_engine_by_reset_domain(xe, XE_ENGINE_CLASS_RENDER);
    const struct {
        struct xe_reg reg;
        bool skip;
    } *e, extra_regs[] = {
        { .reg = RING_MODE(hwe->mmio_base),                                                    },
        { .reg = RING_HWS_PGA(hwe->mmio_base),                                                 },
        { .reg = RING_IMR(hwe->mmio_base),                                                     },
        { .reg = RCU_MODE, .skip = hwe != hwe_rcs_reset_domain                                 },
        { .reg = CCS_MODE, .skip = hwe != hwe_rcs_reset_domain || !xe_gt_ccs_mode_enabled(xe)  },
    };
    unsigned int count = 0;
    u32 i;

    BUILD_BUG_ON(ARRAY_SIZE(extra_regs) > ADS_REGSET_EXTRA_MAX);

    for (i = 0; i < hwe->reg_sr.count; i++)
        guc_mmio_regset_write_one(xe, regset, hwe->reg_sr.entry[i].reg, count++);

    for (e = extra_regs; e < extra_regs + ARRAY_SIZE(extra_regs); e++) {
        if (e->skip)
            continue;
        guc_mmio_regset_write_one(xe, regset, e->reg, count++);
    }

    if (regset_wants_state(xe)) {
        /* the engine's whitelist slots, all twelve: the unused ones hold a value too */
        if (hwe->reg_whitelist.count)
            for (i = 0; i < RING_MAX_NONPRIV_SLOTS; i++)
                guc_mmio_regset_write_one(xe, regset, RING_FORCE_TO_NONPRIV(hwe->mmio_base, i), count++);
        /* the MOCS table's registers, with the engine that stands for the render reset domain */
        if (hwe == hwe_rcs_reset_domain)
            for (i = 0; i < LNCFCMOCS_REG_COUNT; i++)
                guc_mmio_regset_write_one(xe, regset, XEHP_LNCFCMOCS(i).__reg, count++);
    }
    return count;
}

static int guc_mmio_reg_state_init(struct xe_device *xe, struct guc_ads_blob *blob, const struct xe_guc_ads_layout *l)
{
    struct guc_mmio_reg *regset = blob->regset;
    u32 addr = xe->guc.ads_ggtt + l->regset_offset;
    u32 regset_used = 0;
    struct xe_hw_engine *hwe;
    unsigned int id;

    for_each_hw_engine(hwe, xe, id) {
        const u8 gc = (u8)xe_engine_class_to_guc_class(hwe->class);
        unsigned int count;

        /* 1. this engine's registers go into the table; 2. the header records where they are and how many */
        count = guc_mmio_regset_write(xe, regset, hwe);
        if (!count)
            continue;
        blob->ads.reg_state_list[gc][hwe->instance].address = addr;
        blob->ads.reg_state_list[gc][hwe->instance].count = (u16)count;

        addr += count * (u32)sizeof(struct guc_mmio_reg);
        regset += count;
        regset_used += count * (u32)sizeof(struct guc_mmio_reg);
    }
    return regset_used <= l->regset_size ? 0 : -XE_E2BIG;
}

/* --- the two ADS -------------------------------------------------------------------------------------------- */

void xe_guc_ads_populate_minimal(struct xe_device *xe)
{
    struct xe_guc *guc = &xe->guc;
    struct guc_ads_blob *blob = guc->ads.cpu;
    const u32 base = guc->ads_ggtt;
    struct xe_guc_ads_layout *l = &guc->ads_layout;

    xe_guc_ads_layout_for(ADS_REGSET_EXTRA_MAX * XE_NUM_HW_ENGINES * (u32)sizeof(struct guc_mmio_reg), 0,
                          guc->fw.private_data_size, l);
    memset(blob, 0, (size_t)guc->ads.npages * XE_PAGE_SIZE);

    guc_policies_init(blob);
    guc_prep_golden_lrc_null(xe, blob, l);          /* no engine is enabled here, so this writes nothing */
    guc_mapping_table_init_invalid(blob);

    blob->ads.scheduler_policies = base + (u32)offsetof(struct guc_ads_blob, policies);
    blob->ads.gt_system_info = base + (u32)offsetof(struct guc_ads_blob, system_info);
    blob->ads.private_data = base + l->private_data_offset;
}

/*
 * The full ADS. The lists grow with the engines, so everything after them moves (xe_guc_ads_init_post_hwconfig);
 * what was allocated for the minimal one, plus the slack, must still hold it.
 */
int xe_guc_ads_populate(struct xe_device *xe)
{
    struct xe_guc *guc = &xe->guc;
    struct guc_ads_blob *blob = guc->ads.cpu;
    const u32 base = guc->ads_ggtt;
    struct xe_guc_ads_layout *l = &guc->ads_layout;
    int ret;

    xe_guc_ads_layout_for(calculate_regset_size(xe), calculate_golden_lrc_size(xe), guc->fw.private_data_size, l);
    if (l->total > (u64)guc->ads.npages * XE_PAGE_SIZE) {
        xe_err(xe, "the full ADS needs %u bytes, %u were allocated", l->total, guc->ads.npages * XE_PAGE_SIZE);
        return -XE_E2BIG;
    }
    memset(blob, 0, (size_t)guc->ads.npages * XE_PAGE_SIZE);

    guc_policies_init(blob);
    fill_engine_enable_masks(xe, blob);
    ret = guc_mmio_reg_state_init(xe, blob, l);
    if (ret) {
        xe_err(xe, "the engines' register lists do not fit the ADS");
        return ret;
    }
    guc_prep_golden_lrc_null(xe, blob, l);
    guc_mapping_table_init(xe, blob);
    guc_capture_list_init(xe, blob, l);

    blob->ads.scheduler_policies = base + (u32)offsetof(struct guc_ads_blob, policies);
    blob->ads.gt_system_info = base + (u32)offsetof(struct guc_ads_blob, system_info);
    blob->ads.private_data = base + l->private_data_offset;
    return 0;
}

/*
 * guc_populate_golden_lrc: once the default context images exist, each class's goes into the ADS, one after the
 * other in class order, and the class's entry is pointed at its own. The GuC reads them when it resets an engine.
 * A class whose engines the driver has not set up has no image; its place stays zero.
 */
void xe_guc_ads_populate_post_load(struct xe_device *xe)
{
    struct xe_guc *guc = &xe->guc;
    struct guc_ads_blob *blob = guc->ads.cpu;
    const struct xe_guc_ads_layout *l = &guc->ads_layout;
    u32 offset = l->golden_lrc_offset;
    u32 total = 0;
    unsigned int class;

    if (!blob || !guc->full_load)
        return;
    for (class = 0; class < XE_ENGINE_CLASS_MAX; ++class) {
        const u8 guc_class = (u8)xe_engine_class_to_guc_class((enum xe_engine_class)class);
        const u32 real_size = (u32)xe_gt_lrc_size((enum xe_engine_class)class);
        const u32 alloc_size = PAGE_ALIGN_(real_size);

        if (!blob->system_info.engine_enabled_masks[guc_class])
            continue;
        if (total + alloc_size > l->golden_lrc_size)
            break;
        /*
         * The address is that of the whole image, the size that of the engine state alone: what follows the
         * status page and the context registers.
         */
        blob->ads.eng_state_size[guc_class] = real_size - (u32)xe_lrc_skip_size();
        blob->ads.golden_context_lrca[guc_class] = guc->ads_ggtt + offset;
        if (xe->gt.default_lrc[class])
            memcpy((u8 *)blob + offset, xe->gt.default_lrc[class], real_size);
        offset += alloc_size;
        total += alloc_size;
    }
}
