// SPDX-License-Identifier: MIT
/*
 * Page tables of an address space (PPGTT): 48 bits of address, four levels of 512 entries. An entry at the lowest
 * level maps a 4 KiB page; entries one and two levels up can map 2 MiB and 1 GiB directly.
 *
 * Ported from Linux v6.12 drivers/gpu/drm/xe: xe_vm.c (pte_encode_pat_index, pde_encode_pat_index, pte_encode_ps,
 * xelp_pde_encode_bo, xelp_pte_encode_vma, xelp_pte_encode_addr) and xe_pt.c (xe_pt_create, xe_pt_populate_empty,
 * __xe_pt_empty_pte, xe_pt_hugepte_possible, xe_pt_scan_64K, xe_pt_is_pte_ps64K, xe_pt_stage_bind_entry,
 * xe_pt_stage_unbind_entry, xe_pt_destroy). Copyright (c) 2022 Intel Corporation.
 *
 * What DG2 asks for (XE_VRAM_FLAGS_NEED64K): video memory is never mapped with a lone 4 KiB entry. Either an entry
 * one or two levels up maps it, or the sixteen lowest-level entries of a 64 KiB unit all carry XE_PTE_PS64, which
 * needs the address, the buffer's place in video memory and the size to be multiples of 64 KiB.
 *
 * Differences from Linux: it walks the tree with a generic walker and stages every change in a shadow copy that
 * is committed or dropped; here a recursive walk writes entries as it goes, and a bind that fails half way is
 * undone by unbinding what it wrote. Its "compact" layout of a lowest-level table (XE_PDE_64K: 32 entries of
 * 64 KiB) is not used: a buffer in video memory is one piece here, so whenever a whole table's worth could be
 * mapped compactly it is mapped with a 2 MiB entry instead, or with XE_PTE_PS64 entries. A table is a page of
 * video memory from a chunk mapped once (Linux maps all of BAR 2 and makes each table a buffer object).
 *
 * Taking part of a mapping away (level 9) is done differently from Linux as well. Linux unbinds the whole old
 * mapping and binds again what is to stay, in one staged update. Here what stays is never taken away: the entry
 * the cut goes through is first replaced, in one write, by a table one level down that maps the same memory in
 * smaller entries (xe_pt_split), and then only the entries of the part that goes are emptied. The rule for the
 * 64 KiB hint is Linux's: a unit carries it only while it lies wholly inside one mapping, so a cut through a
 * unit of system memory takes the hint off its sixteen entries, and a cut through a unit of video memory is
 * refused (XE_EINVAL, as Linux's rebind of the remainder is).
 */
#include <string.h>

#include "xe_core.h"

#define XE_PTE_SHIFT    12
#define XE_PDE_SHIFT    9

/* Index into the table at `level` (0: the page table whose entries map pages, 3: the root) for an address. */
unsigned int xe_pt_index(u64 addr, unsigned int level)
{
    return (unsigned int)(addr >> (XE_PTE_SHIFT + XE_PDE_SHIFT * level)) & (XE_PDES - 1);
}

static u64 pt_entry_size(unsigned int level)
{
    return 1ull << (XE_PTE_SHIFT + XE_PDE_SHIFT * level);
}

/*
 * A table is in video memory, which the driver reaches through BAR 2: a read from there is a trip to the card and
 * back, about a microsecond, and a mapping of a megabyte of single pages would make 256 of them only to see that
 * its entries are free. So the driver keeps what it wrote in memory of its own (the shadow) and reads that; every
 * write goes to both. The card itself is read (pt_read_card) only where the question is whether video memory took
 * a write: twice when a table is made, once for each new table's entry in its parent, and once for the first
 * entry a mapping writes.
 */
static void pt_write(struct xe_pt *pt, unsigned int index, u64 value)
{
    pt->shadow[index] = value;
    ((volatile u64 *)pt->cpu)[index] = value;
}

static u64 pt_read(const struct xe_pt *pt, unsigned int index)
{
    return pt->shadow[index];
}

static u64 pt_read_card(const struct xe_pt *pt, unsigned int index)
{
    return ((const volatile u64 *)pt->cpu)[index];
}

/* (for the copy engine's address space, whose root xe_migrate.c fills in by hand) */
void xe_pt_write_entry(struct xe_pt *pt, unsigned int index, u64 value)
{
    pt_write(pt, index, value);
}

u64 xe_pt_read_card(const struct xe_pt *pt, unsigned int index)
{
    return pt_read_card(pt, index);
}

/* --- entries ------------------------------------------------------------------------------------------------ */

static u64 pte_encode_pat_index(u16 pat_index, u32 pt_level)
{
    u64 pte = 0;

    if (pat_index & BIT(0))
        pte |= XE_PPGTT_PTE_PAT0;
    if (pat_index & BIT(1))
        pte |= XE_PPGTT_PTE_PAT1;
    if (pat_index & BIT(2))
        pte |= pt_level ? XE_PPGTT_PDE_PDPE_PAT2 : XE_PPGTT_PTE_PAT2;
    return pte;
}

static u64 pde_encode_pat_index(u16 pat_index)
{
    u64 pte = 0;

    if (pat_index & BIT(0))
        pte |= XE_PPGTT_PTE_PAT0;
    if (pat_index & BIT(1))
        pte |= XE_PPGTT_PTE_PAT1;
    return pte;
}

static u64 pte_encode_ps(u32 pt_level)
{
    if (pt_level == 1)
        return XE_PDE_PS_2M;
    if (pt_level == 2)
        return XE_PDPE_PS_1G;
    return 0;
}

/*
 * An entry that maps memory at `level`: a 4 KiB page at level 0, 2 MiB at 1, 1 GiB at 2. devmem says the address
 * is in video memory; a bus address of system memory has it clear. flags: XE_PTE_PS64 or nothing.
 */
u64 xe_pte_encode_addr(u64 addr, u16 pat_index, u32 pt_level, bool devmem, u64 flags)
{
    u64 pte = addr;

    pte |= XE_PAGE_PRESENT | XE_PAGE_RW;
    pte |= pte_encode_pat_index(pat_index, pt_level);
    pte |= pte_encode_ps(pt_level);
    if (devmem)
        pte |= XE_PPGTT_PTE_DM;
    pte |= flags & XE_PTE_PS64;
    return pte;
}

/*
 * An entry that points at the next table down. There is no bit here to say where that table is: on a discrete
 * card the address is always one in video memory.
 */
u64 xe_pde_encode_addr(u64 dpa, u16 pat_index)
{
    return dpa | XE_PAGE_PRESENT | XE_PAGE_RW | pde_encode_pat_index(pat_index);
}

/*
 * What an entry holds when nothing is mapped there. Without scratch: nothing, so that a stray access faults. With
 * scratch: a null entry (reads give zero, writes are dropped) of the largest size at levels that can map, and at
 * the root a pointer to a table full of null 1 GiB entries.
 */
u64 xe_pt_empty_pte(const struct xe_vm *vm, unsigned int level)
{
    if (!(vm->flags & XE_VM_FLAG_SCRATCH_PAGE))
        return 0;
    if (level > MAX_HUGEPTE_LEVEL)
        return xe_pde_encode_addr(vm->scratch_pt->dpa, XE_PAT_INDEX_WB);
    return xe_pte_encode_addr(0, XE_PAT_INDEX_WB, level, true, 0) | XE_PTE_NULL;
}

/* --- tables: pages of video memory -------------------------------------------------------------------------- */

static int pool_page_get(struct xe_device *xe, struct xe_pt_chunk **chunk, unsigned int *index)
{
    struct xe_pt_pool *pool = &xe->pt_pool;
    struct xe_pt_chunk *c;
    unsigned int word, bit;
    int ret;

    for (c = pool->chunks; c; c = c->next)
        if (c->used < XE_PT_CHUNK_PAGES)
            break;
    if (!c) {
        c = xe_os_alloc(xe->os, sizeof(*c));
        if (!c) {
            xe->heap_fail++;
            return -XE_ENOMEM;
        }
        ret = xe_ttm_vram_mgr_alloc(xe, XE_PT_CHUNK_SIZE, XE_PT_CHUNK_SIZE, XE_VRAM_ALLOC_VISIBLE, &c->offset);
        if (ret) {
            xe_os_free(xe->os, c, sizeof(*c));
            return ret;
        }
        xe_os_checkpoint(xe->os, "page tables: map a chunk of video memory through BAR 2");
        c->cpu = xe_os_vram_map(xe->os, c->offset, XE_PT_CHUNK_SIZE);
        if (!c->cpu) {
            xe_err(xe, "could not map %u KiB of video memory at offset %#llx through BAR 2",
                   XE_PT_CHUNK_SIZE / SZ_1K, (unsigned long long)c->offset);
            xe_ttm_vram_mgr_free(xe, c->offset, XE_PT_CHUNK_SIZE);
            xe_os_free(xe->os, c, sizeof(*c));
            return -XE_ENOMEM;
        }
        c->next = pool->chunks;
        pool->chunks = c;
        pool->nchunks++;
    }
    for (word = 0; word < ARRAY_SIZE(c->map); word++)
        if (c->map[word] != U64_MAX)
            break;
    bit = (unsigned int)__builtin_ctzll(~c->map[word]);
    c->map[word] |= BIT_ULL(bit);
    c->used++;
    *chunk = c;
    *index = word * 64 + bit;
    return 0;
}

static void pool_chunk_release(struct xe_device *xe, struct xe_pt_chunk *c)
{
    struct xe_pt_pool *pool = &xe->pt_pool;
    struct xe_pt_chunk **link;

    for (link = &pool->chunks; *link; link = &(*link)->next) {
        if (*link == c) {
            *link = c->next;
            break;
        }
    }
    pool->nchunks--;
    xe_os_vram_unmap(xe->os, c->cpu, XE_PT_CHUNK_SIZE);
    xe_ttm_vram_mgr_free(xe, c->offset, XE_PT_CHUNK_SIZE);
    xe_os_free(xe->os, c, sizeof(*c));
}

static void pool_page_put(struct xe_device *xe, struct xe_pt_chunk *c, unsigned int index)
{
    c->map[index / 64] &= ~BIT_ULL(index % 64);
    if (!--c->used)
        pool_chunk_release(xe, c);
}

/* A new table, every entry zero. */
int xe_pt_create(struct xe_device *xe, struct xe_vm *vm, unsigned int level, struct xe_pt **out)
{
    struct xe_pt *pt;
    unsigned int index = 0, i;
    int ret;

    *out = NULL;
    pt = xe_os_alloc(xe->os, sizeof(*pt));
    if (!pt) {
        xe->heap_fail++;
        return -XE_ENOMEM;
    }
    if (level) {
        pt->children = xe_os_alloc(xe->os, XE_PDES * sizeof(pt->children[0]));
        if (!pt->children) {
            xe->heap_fail++;
            xe_os_free(xe->os, pt, sizeof(*pt));
            return -XE_ENOMEM;
        }
    }
    pt->shadow = xe_os_alloc(xe->os, XE_PAGE_SIZE);
    if (!pt->shadow) {
        xe->heap_fail++;
        if (pt->children)
            xe_os_free(xe->os, pt->children, XE_PDES * sizeof(pt->children[0]));
        xe_os_free(xe->os, pt, sizeof(*pt));
        return -XE_ENOMEM;
    }
    ret = pool_page_get(xe, &pt->chunk, &index);
    if (ret) {
        xe_os_free(xe->os, pt->shadow, XE_PAGE_SIZE);
        if (pt->children)
            xe_os_free(xe->os, pt->children, XE_PDES * sizeof(pt->children[0]));
        xe_os_free(xe->os, pt, sizeof(*pt));
        return ret;
    }
    pt->cpu = (u64 *)(void *)(pt->chunk->cpu + (size_t)index * XE_PAGE_SIZE);
    pt->dpa = xe->vram.tile_offset + pt->chunk->offset + (u64)index * XE_PAGE_SIZE;
    pt->level = (u8)level;
    xe->pt_pool.tables++;
    xe->pt_pool.tables_total++;
    vm->tables++;

    /* video memory holds whatever was there before */
    for (i = 0; i < XE_PDES; i++)
        pt_write(pt, i, 0);
    if (pt_read_card(pt, 0) || pt_read_card(pt, XE_PDES - 1)) {
        xe_err(xe, "video memory at %#llx did not take a write through BAR 2", (unsigned long long)pt->dpa);
        xe_pt_destroy(xe, vm, pt);
        return -XE_EIO;
    }
    *out = pt;
    return 0;
}

/* The table is cleared before its page goes back: no stale table is left behind in video memory. */
void xe_pt_destroy(struct xe_device *xe, struct xe_vm *vm, struct xe_pt *pt)
{
    unsigned int i;

    for (i = 0; i < XE_PDES; i++)
        pt_write(pt, i, 0);
    pool_page_put(xe, pt->chunk, (unsigned int)(((u8 *)(void *)pt->cpu - pt->chunk->cpu) / XE_PAGE_SIZE));
    if (pt->children)
        xe_os_free(xe->os, pt->children, XE_PDES * sizeof(pt->children[0]));
    xe_os_free(xe->os, pt->shadow, XE_PAGE_SIZE);
    xe_os_free(xe->os, pt, sizeof(*pt));
    xe->pt_pool.tables--;
    vm->tables--;
}

void xe_pt_destroy_list(struct xe_device *xe, struct xe_vm *vm, struct xe_pt *list)
{
    while (list) {
        struct xe_pt *next = list->next;

        xe_pt_destroy(xe, vm, list);
        list = next;
    }
}

/* A table and everything under it. */
void xe_pt_destroy_tree(struct xe_device *xe, struct xe_vm *vm, struct xe_pt *pt)
{
    unsigned int i;

    if (!pt)
        return;
    if (pt->children)
        for (i = 0; i < XE_PDES; i++)
            xe_pt_destroy_tree(xe, vm, pt->children[i]);
    xe_pt_destroy(xe, vm, pt);
}

void xe_pt_populate_empty(struct xe_vm *vm, struct xe_pt *pt)
{
    const u64 empty = xe_pt_empty_pte(vm, pt->level);
    unsigned int i;

    if (!empty)
        return;                     /* a new table is all zero already */
    for (i = 0; i < XE_PDES; i++)
        pt_write(pt, i, empty);
}

/* Whatever is left of the pool when the device goes: tables whose owner was lost. The card is stopped by now. */
void xe_pt_pool_fini(struct xe_device *xe)
{
    struct xe_pt_pool *pool = &xe->pt_pool;

    if (pool->tables)
        xe_err(xe, "%u page table(s) were never freed", pool->tables);
    while (pool->chunks) {
        struct xe_pt_chunk *c = pool->chunks;
        unsigned int i, j;

        for (i = 0; i < XE_PT_CHUNK_PAGES; i++) {
            volatile u64 *page = (volatile u64 *)(void *)(c->cpu + (size_t)i * XE_PAGE_SIZE);

            if (!(c->map[i / 64] & BIT_ULL(i % 64)))
                continue;
            for (j = 0; j < XE_PDES; j++)
                page[j] = 0;
        }
        pool_chunk_release(xe, c);
    }
    pool->tables = 0;
}

/* --- binding ------------------------------------------------------------------------------------------------ */

struct pt_bind_walk {
    struct xe_device *xe;
    struct xe_vm *vm;
    const struct xe_vma *vma;
    bool null;                  /* maps nothing */
    bool devmem;                /* the buffer is video memory */
    bool needs_64K;             /* ... which this card must not see through a lone 4 KiB entry */
    bool found_64K;             /* the 64 KiB unit starting at addr_64K can carry XE_PTE_PS64 */
    u64  addr_64K;
    u64  end;                   /* where the mapping ends: a unit must lie within it (and so within one table) */
    bool checked;               /* a leaf entry was read back */
};

static u64 walk_dma(const struct pt_bind_walk *w, u64 addr)
{
    return xe_bo_addr(w->xe, w->vma->bo, w->vma->bo_offset + (addr - w->vma->start));
}

static u64 walk_contig(const struct pt_bind_walk *w, u64 addr)
{
    return xe_bo_contig(w->vma->bo, w->vma->bo_offset + (addr - w->vma->start));
}

/* Can [addr, next) be mapped by one entry at this level (xe_pt_hugepte_possible)? */
static bool pt_hugepte_possible(const struct pt_bind_walk *w, u64 addr, u64 next, unsigned int level)
{
    const u64 size = pt_entry_size(level);

    if (!level || level > MAX_HUGEPTE_LEVEL)
        return false;
    /* does the range cover the whole entry? */
    if (!IS_ALIGNED(addr, size) || next - addr != size)
        return false;
    if (w->null)
        return true;
    /* is the memory behind it one piece, and at a multiple of the entry's size? */
    if (walk_contig(w, addr) < size)
        return false;
    return IS_ALIGNED(walk_dma(w, addr), size);
}

/* Can the 64 KiB at addr be mapped as one unit (xe_pt_scan_64K, for one unit)? */
static bool pt_scan_64K(const struct pt_bind_walk *w, u64 addr)
{
    if (!IS_ALIGNED(addr, (u64)SZ_64K))
        return false;
    if (addr + SZ_64K > w->end)
        return false;
    if (w->null)
        return true;
    return IS_ALIGNED(walk_dma(w, addr), (u64)SZ_64K) && walk_contig(w, addr) >= SZ_64K;
}

static bool pt_is_pte_ps64K(struct pt_bind_walk *w, u64 addr)
{
    /* the address is within a unit already found */
    if (w->found_64K && addr - w->addr_64K < SZ_64K)
        return true;
    w->found_64K = pt_scan_64K(w, addr);
    w->addr_64K = addr;
    return w->found_64K;
}

static int pt_bind_level(struct pt_bind_walk *w, struct xe_pt *pt, u64 addr, u64 end)
{
    struct xe_vm *vm = w->vm;
    const unsigned int level = pt->level;
    const u64 size = pt_entry_size(level);
    const u64 empty = xe_pt_empty_pte(vm, level);

    while (addr < end) {
        const unsigned int index = xe_pt_index(addr, level);
        const u64 entry_end = ALIGN_DOWN(addr, size) + size;
        const u64 next = end < entry_end ? end : entry_end;
        struct xe_pt *child = pt->children ? pt->children[index] : NULL;

        if (level == 0 || pt_hugepte_possible(w, addr, next, level)) {
            u64 pte = w->null ? 0 : walk_dma(w, addr);

            if (child || pt_read(pt, index) != empty)
                return -XE_EBUSY;
            if (!w->null && (pte & ~XE_GGTT_PTE_ADDR_MASK))
                return -XE_EINVAL;      /* an address a page-table entry cannot hold */

            /* xelp_pte_encode_vma, and the default_pte of xe_pt_stage_bind */
            pte |= XE_PAGE_PRESENT;
            if (!(w->vma->flags & XE_VMA_READ_ONLY))
                pte |= XE_PAGE_RW;
            pte |= pte_encode_pat_index(w->vma->pat_index, level);
            pte |= pte_encode_ps(level);
            if (w->null)
                pte |= XE_PTE_NULL;
            if (w->devmem)
                pte |= XE_PPGTT_PTE_DM;

            if (level == 0) {
                if (pt_is_pte_ps64K(w, addr)) {
                    pte |= XE_PTE_PS64;
                    if (IS_ALIGNED(addr, (u64)SZ_64K))
                        vm->ptes_64k++;
                } else if (w->needs_64K) {
                    return -XE_EINVAL;
                } else {
                    vm->ptes_4k++;
                }
            } else if (level == 1) {
                vm->ptes_2m++;
            } else {
                vm->ptes_1g++;
            }

            pt_write(pt, index, pte);
            pt->num_live++;
            if (!w->checked) {
                w->checked = true;
                if (pt_read_card(pt, index) != pte) {
                    xe_err(w->xe, "video memory at %#llx did not hold a page-table entry",
                           (unsigned long long)pt->dpa);
                    return -XE_EIO;
                }
            }
        } else {
            int ret;

            if (!child) {
                u64 pde;

                if (pt_read(pt, index) != empty)
                    return -XE_EBUSY;   /* an entry that maps memory directly is in the way */
                ret = xe_pt_create(w->xe, vm, level - 1, &child);
                if (ret)
                    return ret;
                xe_pt_populate_empty(vm, child);
                pde = xe_pde_encode_addr(child->dpa, XE_PAT_INDEX_WB);
                pt_write(pt, index, pde);
                pt->children[index] = child;
                pt->num_live++;
                if (pt_read_card(pt, index) != pde) {
                    xe_err(w->xe, "video memory at %#llx did not hold a page-table entry",
                           (unsigned long long)pt->dpa);
                    return -XE_EIO;
                }
            }
            ret = pt_bind_level(w, child, addr, next);
            if (ret)
                return ret;
        }
        addr = next;
    }
    return 0;
}

static void bind_walk_init(struct pt_bind_walk *w, struct xe_device *xe, struct xe_vm *vm, const struct xe_vma *vma)
{
    memset(w, 0, sizeof(*w));
    w->xe = xe;
    w->vm = vm;
    w->vma = vma;
    w->null = !vma->bo;
    w->devmem = vma->bo && xe_bo_is_vram(vma->bo);
    w->needs_64K = w->devmem;       /* XE_VM_FLAG_64K: every DG2 */
    w->end = vma->end;
}

/*
 * Writes the entries for one mapping. On failure the tree may hold part of it: the caller unbinds the range, which
 * removes whatever was written.
 */
int xe_pt_bind(struct xe_device *xe, struct xe_vm *vm, const struct xe_vma *vma)
{
    struct pt_bind_walk w;

    bind_walk_init(&w, xe, vm, vma);
    return pt_bind_level(&w, vm->root, vma->start, vma->end);
}

/* --- cutting ------------------------------------------------------------------------------------------------ */

/*
 * The entry `index` of `pt` maps 2 MiB or 1 GiB of `vma` by itself, from `start` on. It is replaced by a table one
 * level down that maps the same memory the same way in 512 entries. The new table is complete before the one
 * write that puts it in place, so an engine that walks the tables meanwhile finds the old entry or the new table,
 * and either gives it the same memory.
 */
static int pt_split_entry(struct xe_device *xe, struct xe_vm *vm, const struct xe_vma *vma, struct xe_pt *pt,
                          unsigned int index, u64 start)
{
    const u64 size = pt_entry_size(pt->level);
    struct pt_bind_walk w;
    struct xe_pt *child;
    u64 pde;
    int ret;

    ret = xe_pt_create(xe, vm, pt->level - 1u, &child);
    if (ret)
        return ret;
    xe_pt_populate_empty(vm, child);
    bind_walk_init(&w, xe, vm, vma);
    ret = pt_bind_level(&w, child, start, start + size);
    if (ret) {
        xe_pt_destroy_tree(xe, vm, child);
        return ret;
    }
    pde = xe_pde_encode_addr(child->dpa, XE_PAT_INDEX_WB);
    pt_write(pt, index, pde);
    pt->children[index] = child;
    vm->pt_splits++;
    if (pt_read_card(pt, index) != pde) {
        xe_err(xe, "video memory at %#llx did not hold a page-table entry", (unsigned long long)pt->dpa);
        return -XE_EIO;
    }
    return 0;
}

/*
 * Makes `addr`, which lies inside `vma`, a place where its entries can be parted: no entry may map across it, and
 * no 64 KiB unit may carry the hint across it. What `vma` maps is the same before and after. [*lo, *hi) is widened
 * to hold every entry and unit that was replaced: what the card may have cached of them must go with the cut.
 */
int xe_pt_split(struct xe_device *xe, struct xe_vm *vm, const struct xe_vma *vma, u64 addr, u64 *lo, u64 *hi)
{
    struct xe_pt *pt = vm->root;

    for (;;) {
        const unsigned int level = pt->level;
        const u64 size = pt_entry_size(level);
        const unsigned int index = xe_pt_index(addr, level);
        const u64 start = ALIGN_DOWN(addr, size);
        int ret;

        if (level == 0) {
            const u64 unit = ALIGN_DOWN(addr, (u64)SZ_64K);
            const unsigned int first = xe_pt_index(unit, 0);
            unsigned int i;

            /*
             * A unit that carries the hint lies wholly inside the mapping: all sixteen entries, or none. (Never a
             * unit of video memory, which must keep the hint: xe_vm_unbind_range has refused that cut.)
             */
            if (IS_ALIGNED(addr, (u64)SZ_64K) || !(pt_read(pt, index) & XE_PTE_PS64))
                return 0;
            for (i = first; i < first + 16; i++)
                pt_write(pt, i, pt_read(pt, i) & ~(u64)XE_PTE_PS64);
            vm->pt_unit_splits++;
            if (unit < *lo)
                *lo = unit;
            if (unit + SZ_64K > *hi)
                *hi = unit + SZ_64K;
            return 0;
        }
        if (IS_ALIGNED(addr, size))
            return 0;
        if (!pt->children[index]) {
            if (pt_read(pt, index) == xe_pt_empty_pte(vm, level)) {
                xe_err(xe, "the page tables hold nothing at %#llx, inside a mapping", (unsigned long long)addr);
                return -XE_EIO;
            }
            ret = pt_split_entry(xe, vm, vma, pt, index, start);
            if (ret)
                return ret;
            if (start < *lo)
                *lo = start;
            if (start + size > *hi)
                *hi = start + size;
        }
        pt = pt->children[index];
    }
}

/* --- unbinding ---------------------------------------------------------------------------------------------- */

static void pt_unbind_level(struct xe_device *xe, struct xe_vm *vm, struct xe_pt *pt, u64 addr, u64 end,
                            struct xe_pt **dead)
{
    const unsigned int level = pt->level;
    const u64 size = pt_entry_size(level);
    const u64 empty = xe_pt_empty_pte(vm, level);

    while (addr < end) {
        const unsigned int index = xe_pt_index(addr, level);
        const u64 entry_end = ALIGN_DOWN(addr, size) + size;
        const u64 next = end < entry_end ? end : entry_end;
        struct xe_pt *child = pt->children ? pt->children[index] : NULL;

        if (child) {
            pt_unbind_level(xe, vm, child, addr, next, dead);
            if (!child->num_live) {
                /* nothing is left in it: the entry that led to it goes, and the table once the card forgot it */
                pt_write(pt, index, empty);
                pt->children[index] = NULL;
                pt->num_live--;
                child->next = *dead;
                *dead = child;
            }
        } else if (pt_read(pt, index) != empty) {
            if (level && (!IS_ALIGNED(addr, size) || next - addr != size))
                xe_err(xe, "unmapping part of a %s entry at %#llx: the whole entry goes", level == 1 ? "2 MiB" : "1 GiB",
                       (unsigned long long)ALIGN_DOWN(addr, size));
            pt_write(pt, index, empty);
            pt->num_live--;
        }
        addr = next;
    }
}

/*
 * Empties every entry in [start, end). Tables left with nothing in them are unhooked and put on *dead: the caller
 * frees them (xe_pt_destroy_list) once the card can no longer be walking them.
 */
void xe_pt_unbind(struct xe_device *xe, struct xe_vm *vm, u64 start, u64 end, struct xe_pt **dead)
{
    pt_unbind_level(xe, vm, vm->root, start, end, dead);
}

/*
 * What the tables say about an address, as the driver wrote them: the entry that decides it and the level it is
 * at. For tests and reports; the hardware does its own walk.
 */
u64 xe_pt_lookup(const struct xe_vm *vm, u64 addr, unsigned int *level)
{
    const struct xe_pt *pt = vm->root;

    for (;;) {
        const unsigned int index = xe_pt_index(addr, pt->level);

        if (!pt->children || !pt->children[index]) {
            if (level)
                *level = pt->level;
            return pt_read(pt, index);
        }
        pt = pt->children[index];
    }
}
