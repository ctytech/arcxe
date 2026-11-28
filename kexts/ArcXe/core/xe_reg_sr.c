// SPDX-License-Identifier: MIT
/*
 * Save/restore lists: for each engine, the registers that must hold particular bits whenever the engine is out of
 * reset (workarounds, tunings, default state). The driver applies a list once; the GuC is handed the registers'
 * addresses in the ADS and restores them itself after it resets an engine.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_reg_sr.c: compatible_entries, xe_reg_sr_add, apply_one_mmio,
 * xe_reg_sr_apply_mmio, xe_reg_sr_apply_whitelist. Copyright (c) 2022 Intel Corporation. The two functions that
 * read a list back (xe_reg_sr_verify, xe_reg_sr_verify_whitelist) are this driver's own. A fixed array kept sorted by address stands in for
 * Linux's xarray (which iterates in address order, the order the ADS lists them in).
 */
#include "xe_core.h"
#include "regs/xe_engine_regs.h"

static bool compatible_entries(const struct xe_reg_sr_entry *e1, const struct xe_reg_sr_entry *e2)
{
    /* Two entries for one register must not disagree about any bit. */
    if (e1->clr_bits & e2->clr_bits || e1->set_bits & e2->set_bits ||
        e1->clr_bits & e2->set_bits || e1->set_bits & e2->clr_bits)
        return false;
    if (e1->reg.raw != e2->reg.raw)
        return false;
    return true;
}

int xe_reg_sr_add(struct xe_device *xe, struct xe_reg_sr *sr, const struct xe_reg_sr_entry *e)
{
    u32 i, pos = sr->count;
    int ret;

    for (i = 0; i < sr->count; i++) {
        struct xe_reg_sr_entry *pentry = &sr->entry[i];

        if (pentry->reg.addr == e->reg.addr) {
            if (!compatible_entries(pentry, e)) {
                ret = -XE_EINVAL;
                goto fail;
            }
            pentry->clr_bits |= e->clr_bits;
            pentry->set_bits |= e->set_bits;
            pentry->read_mask |= e->read_mask;
            return 0;
        }
        if (pentry->reg.addr > e->reg.addr && pos == sr->count)
            pos = i;
    }
    if (sr->count == XE_REG_SR_MAX) {
        ret = -XE_ENOMEM;
        goto fail;
    }
    for (i = sr->count; i > pos; i--)
        sr->entry[i] = sr->entry[i - 1];
    sr->entry[pos] = *e;
    sr->count++;
    return 0;

fail:
    xe_err(xe, "discarding save-restore register %#x (clear %#x, set %#x): error %d", e->reg.addr, e->clr_bits,
           e->set_bits, -ret);
    sr->errors++;
    return ret;
}

/*
 * What an entry's register is to hold. A masked register takes the bits to change in its upper half: clr_bits,
 * which always covers set_bits. Any other register is read first, unless every bit is being set.
 */
u32 xe_reg_sr_entry_value(struct xe_device *xe, const struct xe_reg_sr_entry *entry)
{
    const struct xe_reg reg = entry->reg;
    const struct xe_reg_mcr reg_mcr = { .__reg = reg };
    u32 val;

    if (reg.masked)
        val = entry->clr_bits << 16;
    else if (entry->clr_bits + 1)
        val = (reg.mcr ? xe_gt_mcr_unicast_read_any(xe, reg_mcr) : xe_mmio_read32(xe, reg)) & ~entry->clr_bits;
    else
        val = 0;
    return val | entry->set_bits;
}

static void apply_one_mmio(struct xe_device *xe, const struct xe_reg_sr_entry *entry)
{
    const struct xe_reg reg = entry->reg;
    const struct xe_reg_mcr reg_mcr = { .__reg = reg };
    const u32 val = xe_reg_sr_entry_value(xe, entry);

    if (reg.mcr)
        xe_gt_mcr_multicast_write(xe, reg_mcr, val);
    else
        xe_mmio_write32(xe, reg, val);
}

/* The caller holds the force wake domains the registers are in. */
void xe_reg_sr_apply_mmio(struct xe_device *xe, const struct xe_reg_sr *sr)
{
    u32 i;

    for (i = 0; i < sr->count; i++)
        apply_one_mmio(xe, &sr->entry[i]);
}

/*
 * Reads every register of the list back and compares the bits its entry says can be read (read_mask) with the
 * bits it set. Returns how many differ; *checked counts the entries that could be compared. Linux has no such
 * check in xe (i915 has: wa_verify); the caller holds the force wake domains the registers are in.
 */
static u32 sr_check(struct xe_device *xe, const struct xe_reg_sr *sr, const char *what, u32 *checked, u32 *first)
{
    u32 i, bad = 0, n = 0;

    if (first)
        *first = ~0u;
    for (i = 0; i < sr->count; i++) {
        const struct xe_reg_sr_entry *entry = &sr->entry[i];
        const struct xe_reg reg = entry->reg;
        const struct xe_reg_mcr reg_mcr = { .__reg = reg };
        u32 val;

        if (!entry->read_mask)
            continue;
        n++;
        val = reg.mcr ? xe_gt_mcr_unicast_read_any(xe, reg_mcr) : xe_mmio_read32(xe, reg);
        if ((val & entry->read_mask) != (entry->set_bits & entry->read_mask)) {
            if (!bad && first)
                *first = reg.addr;
            bad++;
            if (what)
                xe_err(xe, "%s: register %#x reads %#x; of its bits %#x, %#x should be set", what, reg.addr, val,
                       entry->read_mask, entry->set_bits & entry->read_mask);
        }
    }
    if (checked)
        *checked = n;
    return bad;
}

u32 xe_reg_sr_verify(struct xe_device *xe, const struct xe_reg_sr *sr, const char *what, u32 *checked)
{
    return sr_check(xe, sr, what, checked, NULL);
}

/*
 * xe_reg_sr_count_unset: the same look without a word to the log: how many registers of the list do not hold
 * their bits, and the first of them (~0: none). For finding out what a card has kept, where losing a value is
 * not this driver's failure. The caller holds the force wake the registers need.
 */
u32 xe_reg_sr_count_unset(struct xe_device *xe, const struct xe_reg_sr *sr, u32 *first)
{
    return sr_check(xe, sr, NULL, NULL, first);
}

/*
 * xe_reg_sr_apply_whitelist: the engine's whitelist goes into its RING_FORCE_TO_NONPRIV slots, one entry per slot;
 * the slots that are left name a register that is harmless to allow (RING_NOPID), as Linux fills them. The caller
 * holds the engine's force wake domain.
 */
void xe_reg_sr_apply_whitelist(struct xe_device *xe, struct xe_hw_engine *hwe)
{
    const struct xe_reg_sr *sr = &hwe->reg_whitelist;
    const u32 mmio_base = hwe->mmio_base;
    unsigned int slot = 0;
    u32 i;

    if (!sr->count)
        return;

    for (i = 0; i < sr->count; i++) {
        const struct xe_reg_sr_entry *entry = &sr->entry[i];

        if (slot == RING_MAX_NONPRIV_SLOTS) {
            xe_err(xe, "%s: all %d whitelist slots are in use; the rest of its list is left out", hwe->name,
                   RING_MAX_NONPRIV_SLOTS);
            break;
        }

        xe_reg_whitelist_print_entry(xe, hwe->name, entry->reg.addr, entry);
        xe_mmio_write32(xe, RING_FORCE_TO_NONPRIV(mmio_base, slot), entry->reg.addr | entry->set_bits);
        slot++;
    }

    /* And clear the rest just in case of garbage */
    for (; slot < RING_MAX_NONPRIV_SLOTS; slot++) {
        const u32 addr = RING_NOPID(mmio_base).addr;

        xe_mmio_write32(xe, RING_FORCE_TO_NONPRIV(mmio_base, slot), addr);
    }
    hwe->whitelist_applied = true;
}

/*
 * Reads the engine's slots back: each must hold what xe_reg_sr_apply_whitelist writes. Returns how many do not;
 * *slots_ok counts those that do. The caller holds the engine's force wake domain.
 */
/*
 * All twelve slots of the engine name nothing a batch can use: each is given what xe_reg_sr_apply_whitelist writes
 * into the slots a list does not fill. The slots keep their values from one bring-up to the next, so a test of
 * what they do starts from here. The caller holds the engine's force wake.
 */
void xe_reg_sr_clear_whitelist(struct xe_device *xe, struct xe_hw_engine *hwe)
{
    const u32 mmio_base = hwe->mmio_base;
    unsigned int slot;

    for (slot = 0; slot < RING_MAX_NONPRIV_SLOTS; slot++)
        xe_mmio_write32(xe, RING_FORCE_TO_NONPRIV(mmio_base, slot), RING_NOPID(mmio_base).addr);
    hwe->whitelist_applied = false;
}

u32 xe_reg_sr_verify_whitelist(struct xe_device *xe, const struct xe_hw_engine *hwe, u32 *slots_ok)
{
    const struct xe_reg_sr *sr = &hwe->reg_whitelist;
    const u32 mmio_base = hwe->mmio_base;
    u32 slot, bad = 0, ok = 0;

    for (slot = 0; slot < RING_MAX_NONPRIV_SLOTS && sr->count; slot++) {
        const u32 want = slot < sr->count ? (sr->entry[slot].reg.addr | sr->entry[slot].set_bits)
                                          : RING_NOPID(mmio_base).addr;
        const u32 got = xe_mmio_read32(xe, RING_FORCE_TO_NONPRIV(mmio_base, slot));

        if (got == want) {
            ok++;
        } else {
            bad++;
            xe_err(xe, "%s: whitelist slot %u reads %#x, and %#x was written", hwe->name, slot, got, want);
        }
    }
    if (slots_ok)
        *slots_ok = ok;
    return bad;
}
