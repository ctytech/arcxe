// SPDX-License-Identifier: MIT
/*
 * MOCS: the table of caching behaviours. A surface, a blit or a command streamer's own accesses name an entry of
 * it by its index (the driver uses the uncached one, index 1, in RING_CMD_CCTL and BLIT_CCTL; Mesa puts indices in
 * its surface states), and the table says what the index means. Entries that are not defined mean "cache in L3".
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_mocs.c: struct xe_mocs_entry, struct xe_mocs_info, the L3 options,
 * MOCS_ENTRY, dg2_mocs_desc, regs_are_mcr, get_mocs_settings (the XE_DG2 case), get_entry_control,
 * __init_mocs_table, get_entry_l3cc, l3cc_combine, init_l3cc_table, xe_mocs_init. Copyright (c) 2022 Intel
 * Corporation.
 *
 * What a DG2 has: the table's L3 half only (HAS_LNCF_MOCS), in the 32 LNCFCMOCS registers, two entries each. The
 * other half, the global MOCS registers that say how the last-level cache is used, exists on integrated graphics
 * and from graphics version 20 on; a discrete card before that has no such cache to share, and Linux does not
 * program them there (the control values of a DG2's table are all zero). __init_mocs_table is ported for
 * completeness of the file and is not reached. The tables of other platforms and the debugfs dump are not ported;
 * xe_mocs_verify, which reads the registers back, is this driver's own.
 */
#include "xe_core.h"

enum {
    HAS_GLOBAL_MOCS = BIT(0),
    HAS_LNCF_MOCS = BIT(1),
};

struct xe_mocs_entry {
    u32 control_value;
    u16 l3cc_value;
    u16 used;
};

struct xe_mocs_info {
    /*
     * Size of the spec's suggested MOCS programming table. It can be smaller than the number of hardware registers;
     * the registers for the remaining indices are programmed to match unused_entries_index.
     */
    unsigned int table_size;
    /* Number of MOCS entries supported by the hardware */
    unsigned int num_mocs_regs;
    const struct xe_mocs_entry *table;
    u8 uc_index;
    u8 wb_index;
    u8 unused_entries_index;
};

/* Helper defines */
#define XELP_NUM_MOCS_ENTRIES   64  /* 63-64 are reserved, but configured. */

/* L3 caching options */
#define L3_0_DIRECT     L3_CACHEABILITY(0)
#define L3_1_UC         L3_CACHEABILITY(1)
#define L3_2_RESERVED   L3_CACHEABILITY(2)
#define L3_3_WB         L3_CACHEABILITY(3)

#define MOCS_ENTRY(__idx, __control_value, __l3cc_value) \
    [__idx] = { \
        .control_value = __control_value, \
        .l3cc_value = __l3cc_value, \
        .used = 1, \
    }

static const struct xe_mocs_entry dg2_mocs_desc[] = {
    /* UC - Coherent; GO:L3 */
    MOCS_ENTRY(0, 0, L3_1_UC | L3_LKUP(1)),
    /* UC - Coherent; GO:Memory */
    MOCS_ENTRY(1, 0, L3_1_UC | L3_GLBGO(1) | L3_LKUP(1)),
    /* UC - Non-Coherent; GO:Memory */
    MOCS_ENTRY(2, 0, L3_1_UC | L3_GLBGO(1)),

    /* WB - LC */
    MOCS_ENTRY(3, 0, L3_3_WB | L3_LKUP(1)),
};

/* From graphics 12.50 on the registers are replicated and steered (a DG2 is 12.55). */
static bool regs_are_mcr(const struct xe_device *xe)
{
    return xe->info.graphics_verx100 >= 1250;
}

static unsigned int get_mocs_settings(const struct xe_device *xe, struct xe_mocs_info *info)
{
    unsigned int flags = 0;

    info->table = NULL;
    info->table_size = 0;
    info->num_mocs_regs = 0;
    info->uc_index = info->wb_index = info->unused_entries_index = 0;

    switch (xe->info.platform) {
    case XE_DG2:
        info->table_size = ARRAY_SIZE(dg2_mocs_desc);
        info->table = dg2_mocs_desc;
        info->uc_index = 1;
        /* Last entry is RO on hardware, don't bother with what was written when checking later */
        info->num_mocs_regs = XELP_NUM_MOCS_ENTRIES - 1;
        info->unused_entries_index = 3;
        break;
    default:
        return 0;
    }

    if (!xe->info.is_dgfx || xe->info.graphics_verx100 >= 2000)
        flags |= HAS_GLOBAL_MOCS;
    if (xe->info.graphics_verx100 < 2000)
        flags |= HAS_LNCF_MOCS;

    return flags;
}

/* The control value of an entry; of the "unused" entry when the table does not define it. */
static u32 get_entry_control(const struct xe_mocs_info *info, unsigned int index)
{
    if (index < info->table_size && info->table[index].used)
        return info->table[index].control_value;
    return info->table[info->unused_entries_index].control_value;
}

static void __init_mocs_table(struct xe_device *xe, const struct xe_mocs_info *info)
{
    unsigned int i;
    u32 mocs;

    for (i = 0; i < info->num_mocs_regs; i++) {
        mocs = get_entry_control(info, i);

        if (regs_are_mcr(xe))
            xe_gt_mcr_multicast_write(xe, XEHP_GLOBAL_MOCS(i), mocs);
        else
            xe_mmio_write32(xe, XELP_GLOBAL_MOCS(i), mocs);
    }
}

/* The L3 value of an entry; of the "unused" entry when the table does not define it. */
static u16 get_entry_l3cc(const struct xe_mocs_info *info, unsigned int index)
{
    if (index < info->table_size && info->table[index].used)
        return info->table[index].l3cc_value;
    return info->table[info->unused_entries_index].l3cc_value;
}

static u32 l3cc_combine(u16 low, u16 high)
{
    return low | (u32)high << 16;
}

static void init_l3cc_table(struct xe_device *xe, const struct xe_mocs_info *info)
{
    unsigned int i;
    u32 l3cc;

    for (i = 0; i < (info->num_mocs_regs + 1) / 2; i++) {
        l3cc = l3cc_combine(get_entry_l3cc(info, 2 * i), get_entry_l3cc(info, 2 * i + 1));

        if (regs_are_mcr(xe))
            xe_gt_mcr_multicast_write(xe, XEHP_LNCFCMOCS(i), l3cc);
        else
            xe_mmio_write32(xe, XELP_LNCFCMOCS(i), l3cc);
    }
}

/*
 * xe_mocs_init: programs the table. The caller holds the GT's force wake. Linux does this before the GuC is
 * started for good; here it is a stage of its own, after everything that ran without it.
 */
void xe_mocs_init(struct xe_device *xe)
{
    struct xe_mocs_info table;
    unsigned int flags;

    flags = get_mocs_settings(xe, &table);

    if (flags & HAS_GLOBAL_MOCS)
        __init_mocs_table(xe, &table);
    if (flags & HAS_LNCF_MOCS)
        init_l3cc_table(xe, &table);
    xe->gt.mocs_programmed = true;
}

/*
 * Reads the table back from the card. Returns how many registers do not hold their value; *checked counts the
 * registers read and *first_bad is the number of the first that differs. The last entry of the table (the upper
 * half of the last register) is read-only on the hardware and is not compared. The caller holds the GT's force
 * wake.
 */
u32 xe_mocs_verify(struct xe_device *xe, u32 *checked, u32 *first_bad)
{
    struct xe_mocs_info table;
    const unsigned int flags = get_mocs_settings(xe, &table);
    u32 bad = 0, n = 0, i;

    if (first_bad)
        *first_bad = ~0u;
    if (flags & HAS_LNCF_MOCS) {
        const u32 regs = (table.num_mocs_regs + 1) / 2;

        for (i = 0; i < regs; i++) {
            const u32 want = l3cc_combine(get_entry_l3cc(&table, 2 * i), get_entry_l3cc(&table, 2 * i + 1));
            const u32 mask = 2 * i + 1 < table.num_mocs_regs ? ~0u : 0xffffu;
            const u32 got = regs_are_mcr(xe) ? xe_gt_mcr_unicast_read_any(xe, XEHP_LNCFCMOCS(i))
                                             : xe_mmio_read32(xe, XELP_LNCFCMOCS(i));

            n++;
            if ((got & mask) != (want & mask)) {
                if (!bad && first_bad)
                    *first_bad = i;
                bad++;
            }
        }
    }
    if (checked)
        *checked = n;
    return bad;
}
