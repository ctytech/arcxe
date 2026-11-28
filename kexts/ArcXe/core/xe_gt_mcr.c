// SPDX-License-Identifier: MIT
/*
 * Multicast/replicated (MCR) registers: one address, several copies in the hardware (per slice, per L3 bank, per
 * DSS). A write normally reaches all of them; a read returns one, chosen by a steering register, and a copy that
 * belongs to a fused-off part of the chip reads as zero. So before reading such a register the steering must point
 * at a copy that exists, and which one that is depends on the fuses.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_gt_mcr.c, the DG2 path: the xehp_* and dg2_implicit steering
 * tables, init_steering_l3bank, init_steering_mslice, dss_per_group, xe_gt_mcr_get_dss_steering,
 * init_steering_dss, xe_gt_mcr_init, xe_gt_mcr_set_implicit_defaults, xe_gt_mcr_get_nonterminated_steering,
 * rw_with_mcr_steering, xe_gt_mcr_unicast_read_any, xe_gt_mcr_multicast_write. Copyright (c) 2022 Intel
 * Corporation. Unlocked, like the rest of the bring-up; the steering semaphore is for hardware newer than DG2.
 */
#include "xe_core.h"

struct xe_mmio_range {
    u32 start;
    u32 end;
};

static const struct xe_mmio_range xehp_l3bank_steering_table[] = {
    { 0x008C80, 0x008CFF },
    { 0x00B100, 0x00B3FF },
    { 0, 0 },
};

/* The "GAM" ranges the bspec also lists as MSLICE have rules of their own: see the implicit table. */
static const struct xe_mmio_range xehp_mslice_steering_table[] = {
    { 0x00DD00, 0x00DDFF },
    { 0x00E900, 0x00FFFF }, /* 0xEA00 - 0xEFFF is unused */
    { 0, 0 },
};

static const struct xe_mmio_range xehp_lncf_steering_table[] = {
    { 0x00B000, 0x00B0FF },
    { 0x00D880, 0x00D8FF },
    { 0, 0 },
};

/* DSS steering is used for GSLICE ranges as well */
static const struct xe_mmio_range xehp_dss_steering_table[] = {
    { 0x005200, 0x0052FF },     /* GSLICE */
    { 0x005400, 0x007FFF },     /* GSLICE */
    { 0x008140, 0x00815F },     /* GSLICE (0x8140-0x814F), DSS (0x8150-0x815F) */
    { 0x008D00, 0x008DFF },     /* DSS */
    { 0x0094D0, 0x00955F },     /* GSLICE (0x94D0-0x951F), DSS (0x9520-0x955F) */
    { 0x009680, 0x0096FF },     /* DSS */
    { 0x00D800, 0x00D87F },     /* GSLICE */
    { 0x00DC00, 0x00DCFF },     /* GSLICE */
    { 0x00DE80, 0x00E8FF },     /* DSS (0xE000-0xE0FF reserved ) */
    { 0x017000, 0x017FFF },     /* GSLICE */
    { 0x024A00, 0x024A7F },     /* DSS */
    { 0, 0 },
};

static const struct xe_mmio_range dg2_implicit_steering_table[] = {
    { 0x000B00, 0x000BFF },     /* SF (SQIDI replication) */
    { 0x001000, 0x001FFF },     /* SF (SQIDI replication) */
    { 0x004000, 0x004AFF },     /* GAM (MSLICE replication) */
    { 0x008700, 0x0087FF },     /* MCFG (SQIDI replication) */
    { 0x00C800, 0x00CFFF },     /* GAM (MSLICE replication) */
    { 0x00F000, 0x00FFFF },     /* GAM (MSLICE replication) */
    { 0, 0 },
};

static const struct xe_mmio_range *const steering_ranges[XE_STEER_TYPES] = {
    [XE_STEER_L3BANK]   = xehp_l3bank_steering_table,
    [XE_STEER_MSLICE]   = xehp_mslice_steering_table,
    [XE_STEER_LNCF]     = xehp_lncf_steering_table,
    [XE_STEER_DSS]      = xehp_dss_steering_table,
    [XE_STEER_IMPLICIT] = dg2_implicit_steering_table,
};

static bool in_range(const struct xe_mmio_range *range, u32 addr)
{
    return addr >= range->start && addr <= range->end;
}

static u32 first_bit(u32 mask)
{
    return mask ? (u32)__builtin_ctz(mask) : 0;
}

static void init_steering_l3bank(struct xe_device *xe)
{
    const u32 mslice_mask = REG_FIELD_GET(MEML3_EN_MASK, xe_mmio_read32(xe, MIRROR_FUSE3));
    const u32 bank = first_bit(mslice_mask) * 8;

    /*
     * Like the mslice registers: find an mslice that exists and steer to the first L3 bank of that quad. The bank
     * number is split between the low bits of group and instance.
     */
    xe->gt.steering[XE_STEER_L3BANK].group = (u8)((bank >> 2) & 0x7);
    xe->gt.steering[XE_STEER_L3BANK].instance = (u8)(bank & 0x3);
}

static void init_steering_mslice(struct xe_device *xe)
{
    const u32 mask = REG_FIELD_GET(MEML3_EN_MASK, xe_mmio_read32(xe, MIRROR_FUSE3));

    /*
     * An mslice's registers are live when its meml3 or one of its DSS exists. There is always at least one meml3,
     * so that alone finds a live mslice.
     */
    xe->gt.steering[XE_STEER_MSLICE].group = (u8)first_bit(mask);
    xe->gt.steering[XE_STEER_MSLICE].instance = 0;      /* unused */

    /* LNCF termination follows mslice presence too; either LNCF of a live mslice works, so always the first. */
    xe->gt.steering[XE_STEER_LNCF].group = (u8)(first_bit(mask) << 1);
    xe->gt.steering[XE_STEER_LNCF].instance = 0;        /* unused */
}

/*
 * How many DSS make a steering group. The hwconfig table gives the layout's maximum slice and subslice counts;
 * when it lacks either (the A750's table has no subslice maximum) Linux falls back to the usual layout.
 */
static u32 dss_per_group(struct xe_device *xe)
{
#define HWCONFIG_ATTR_MAX_SLICES    1
#define HWCONFIG_ATTR_MAX_SUBSLICES 70
    u32 max_slices = 0, max_subslices = 0;

    if (!xe->guc.hwconfig.cpu || xe->reached < XE_STAGE_HWCONFIG)
        goto fallback;
    if (xe_guc_hwconfig_lookup_u32(xe->guc.hwconfig.cpu, xe->guc.hwconfig_size, HWCONFIG_ATTR_MAX_SLICES,
                                   &max_slices) < 0 || max_slices == 0)
        goto fallback;
    if (xe_guc_hwconfig_lookup_u32(xe->guc.hwconfig.cpu, xe->guc.hwconfig_size, HWCONFIG_ATTR_MAX_SUBSLICES,
                                   &max_subslices) < 0 || max_subslices == 0)
        goto fallback;
    return DIV_ROUND_UP(max_subslices, max_slices);

fallback:
    return 4;       /* graphics 12.50 and later, other than PVC */
}

static void init_steering_dss(struct xe_device *xe)
{
    const u32 g = xe->gt.g_dss_mask, c = xe->gt.c_dss_mask;
    const u32 first_g = g ? first_bit(g) : 32, first_c = c ? first_bit(c) : 32;
    u32 dss = first_g < first_c ? first_g : first_c;

    if (dss >= 32)
        dss = 0;        /* no DSS at all: nothing sensible to steer to, and nothing to read */
    xe->gt.dss_per_grp = dss_per_group(xe);
    xe->gt.steering[XE_STEER_DSS].group = (u8)(dss / xe->gt.dss_per_grp);
    xe->gt.steering[XE_STEER_DSS].instance = (u8)(dss % xe->gt.dss_per_grp);
}

/* Needs force wake, the fuse-derived DSS masks (xe_gt_topology_init) and, if there is one, the hwconfig table. */
void xe_gt_mcr_init(struct xe_device *xe)
{
    init_steering_l3bank(xe);
    init_steering_mslice(xe);
    init_steering_dss(xe);
    xe->gt.steering_ready = true;
}

/* Ranges that need no steering per access: it is enough to set their steering registers once. */
void xe_gt_mcr_set_implicit_defaults(struct xe_device *xe)
{
    const u32 steer_val = REG_FIELD_PREP(MCR_SLICE_MASK, 0) | REG_FIELD_PREP(MCR_SUBSLICE_MASK, 2);

    xe_mmio_write32(xe, MCFG_MCR_SELECTOR, steer_val);
    xe_mmio_write32(xe, SF_MCR_SELECTOR, steer_val);
    /*
     * GAM registers must be read from instance 1, which is the hardware's default steering for them and is never
     * changed.
     */
}

/* true: steer to *group / *instance before reading. false: the register needs no steering. */
static bool get_nonterminated_steering(struct xe_device *xe, struct xe_reg reg, u8 *group, u8 *instance)
{
    unsigned int type, i;

    for (type = 0; type < XE_STEER_IMPLICIT; type++) {
        for (i = 0; steering_ranges[type][i].end > 0; i++) {
            if (in_range(&steering_ranges[type][i], reg.addr)) {
                *group = xe->gt.steering[type].group;
                *instance = xe->gt.steering[type].instance;
                return true;
            }
        }
    }
    for (i = 0; steering_ranges[XE_STEER_IMPLICIT][i].end > 0; i++)
        if (in_range(&steering_ranges[XE_STEER_IMPLICIT][i], reg.addr))
            return false;

    /* Not in any table: Linux warns and guesses 0/0. */
    xe_err(xe, "MCR register %#x is in no steering table", reg.addr);
    *group = 0;
    *instance = 0;
    return true;
}

/*
 * xe_gt_mcr_steering_for_guc: the copy of a replicated register that somebody without a steering register of his
 * own is to use. The GuC is such a somebody: it saves and restores the registers on its list around an engine
 * reset, and for a replicated one it must be told which copy (i915: guc_mcr_reg_add, with
 * intel_gt_mcr_get_nonterminated_steering). A register of the tables gets the copy that exists; any other gets
 * the default the driver keeps in the steering register for them, group 0 instance 2 on a DG2
 * (xe_gt_mcr_set_implicit_defaults).
 */
void xe_gt_mcr_steering_for_guc(struct xe_device *xe, struct xe_reg_mcr reg_mcr, u8 *group, u8 *instance)
{
    if (!get_nonterminated_steering(xe, reg_mcr.__reg, group, instance)) {
        *group = 0;
        *instance = 2;
    }
}

/*
 * Reads one live copy of an MCR register. The steering register is left in multicast mode, which is how every
 * write expects to find it.
 */
u32 xe_gt_mcr_unicast_read_any(struct xe_device *xe, struct xe_reg_mcr reg_mcr)
{
    const struct xe_reg reg = reg_mcr.__reg;
    u8 group, instance;

    if (!get_nonterminated_steering(xe, reg, &group, &instance))
        return xe_mmio_read32(xe, reg);

    xe_mmio_write32(xe, MCR_SELECTOR,
                    REG_FIELD_PREP(MCR_SLICE_MASK, group) | REG_FIELD_PREP(MCR_SUBSLICE_MASK, instance) |
                    MCR_MULTICAST);
    return xe_mmio_read32(xe, reg);
}

/* Writes every copy. Reads leave the steering register in multicast mode, so there is nothing to set up. */
void xe_gt_mcr_multicast_write(struct xe_device *xe, struct xe_reg_mcr reg_mcr, u32 value)
{
    xe_mmio_write32(xe, reg_mcr.__reg, value);
}
