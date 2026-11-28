// SPDX-License-Identifier: MIT
/*
 * Which of the GuC's context IDs are in use. A context is known to the GuC by a number the driver picks; the GuC
 * accepts any below GUC_ID_MAX.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe/xe_guc_id_mgr.c: xe_guc_id_mgr_init, __fini_idm,
 * idm_reserve_chunk_locked (the part without "retain", which is for SR-IOV), idm_release_chunk_locked,
 * xe_guc_id_mgr_reserve_locked, xe_guc_id_mgr_release_locked. Copyright (c) 2024 Intel Corporation. No lock: the
 * driver runs on one thread so far.
 */
#include "xe_core.h"

#define IDM_WORDS(total)    (((total) + 63u) / 64u)

static bool idm_test(const struct xe_guc_id_mgr *idm, unsigned int id)
{
    return idm->bitmap[id / 64] & BIT_ULL(id % 64);
}

/* limit ~0: every ID the firmware supports. */
int xe_guc_id_mgr_init(struct xe_device *xe, struct xe_guc_id_mgr *idm, unsigned int limit)
{
    if (idm->bitmap || idm->total || idm->used)
        return -XE_EBUSY;
    if (limit == ~0u)
        limit = GUC_ID_MAX;
    else if (limit > GUC_ID_MAX)
        return -XE_E2BIG;
    else if (!limit)
        return -XE_EINVAL;

    idm->bitmap = xe_os_alloc(xe->os, IDM_WORDS(limit) * sizeof(u64));
    if (!idm->bitmap) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    idm->total = limit;
    return 0;
}

void xe_guc_id_mgr_fini(struct xe_device *xe, struct xe_guc_id_mgr *idm)
{
    if (!idm->bitmap)
        return;
    if (idm->used)
        xe_err(xe, "GuC context IDs: %u of %u were never given back", idm->used, idm->total);
    xe_os_free(xe->os, idm->bitmap, IDM_WORDS(idm->total) * sizeof(u64));
    idm->bitmap = NULL;
    idm->total = 0;
    idm->used = 0;
}

/*
 * count IDs in a row, the lowest there are (bitmap_find_next_zero_area from 0). Returns the first, or a negative
 * error: XE_ENOENT before the manager is set up (Linux: ENODATA), XE_ENOSPC when there is no such run.
 */
int xe_guc_id_mgr_reserve(struct xe_guc_id_mgr *idm, unsigned int count)
{
    unsigned int id, run = 0;

    if (!count)
        return -XE_EINVAL;
    if (!idm->total)
        return -XE_ENOENT;

    for (id = 0; id < idm->total; id++) {
        /* a whole word in use: skip it */
        if (!(id % 64) && idm->bitmap[id / 64] == U64_MAX) {
            run = 0;
            id += 63;
            continue;
        }
        if (idm_test(idm, id)) {
            run = 0;
            continue;
        }
        if (++run == count) {
            const unsigned int first = id + 1 - count;
            unsigned int n;

            for (n = first; n <= id; n++)
                idm->bitmap[n / 64] |= BIT_ULL(n % 64);
            idm->used += count;
            return (int)first;
        }
    }
    return -XE_ENOSPC;
}

/* Gives back count IDs from id on. Anything that was not reserved is left alone (Linux asserts). */
void xe_guc_id_mgr_release(struct xe_guc_id_mgr *idm, unsigned int id, unsigned int count)
{
    unsigned int n;

    if (!count || count > idm->used || id >= idm->total || count > idm->total - id)
        return;
    for (n = id; n < id + count; n++)
        if (!idm_test(idm, n))
            return;
    for (n = id; n < id + count; n++)
        idm->bitmap[n / 64] &= ~BIT_ULL(n % 64);
    idm->used -= count;
}
