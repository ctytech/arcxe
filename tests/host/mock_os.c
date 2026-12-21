// SPDX-License-Identifier: MIT
/*
 * A register-level model of a DG2 card, implementing os/xe_os.h, so the core in kexts/ArcXe/core runs on any Mac.
 *
 * The model is strict where a mistake in the driver would matter on hardware:
 *   - the GT answers nothing useful unless its force wake is held;
 *   - the WOPCM registers lock on first write;
 *   - the firmware DMA follows the global GTT entries the driver wrote to the host pages it allocated, and the
 *     boot ROM "authenticates" by comparing what it found there with the firmware file, byte for byte;
 *   - the GuC writes its hwconfig table through the GTT too;
 *   - registers of the render well need the render force wake, not the GT's; replicated (MCR) registers read as
 *     zero when the steering register points at a part of the chip the fuses say is absent;
 *   - a GuC started with the full ADS checks it against the fuses (engine masks, mapping table, register lists,
 *     golden contexts) and refuses to start otherwise;
 *   - the buffer channel is the GuC's side of the real protocol: it validates the descriptors it is given, owns the
 *     H2G head and the G2H tail, flags a ring it cannot parse and then stops listening, and refuses requests about
 *     contexts that are not in the state they need (a submission for an unregistered context, for one);
 *   - a scheduled context is executed: the engine loads the registers its image lists, runs the ring from head to
 *     tail and the batch it calls, and finds the batch and its target by walking the page tables the driver built,
 *     which it reads from video memory only;
 *   - video memory starts out holding junk, not zeroes; it is mapped by the engine only the way a DG2 accepts
 *     (2 MiB and 1 GiB entries, or whole 64 KiB units of entries carrying the hint, never a lone 4 KiB entry);
 *   - the engine caches every translation it makes and keeps it until it is told to drop it (a flush in the ring,
 *     an invalidation request to the GuC, a reset), so a mapping changed without invalidation is still followed;
 *   - in a batch that is not privileged the "global GTT" bits of commands are ignored, as on the hardware;
 *   - a batch can wait for the host (MI_SEMAPHORE_WAIT) and is resumed when the host has done its part;
 *   - there are two engines, each with its own registers, its own cache of translations and the commands it has:
 *     the render engine takes PIPE_CONTROL and no blit, the copy engine MI_FLUSH_DW and the blits (fill, copy, and
 *     the copy of compression metadata) and no PIPE_CONTROL; a context runs on the engine of the class it was
 *     registered for;
 *   - every 256 bytes of video memory have a byte of compression metadata (flat CCS) in an area the driver cannot
 *     map; it starts out as junk too, and only the copy engine's XY_CTRL_SURF_COPY_BLT reads or writes it;
 *   - a directory entry can name a table in the compact layout (32 entries of 64 KiB);
 *   - a register load in the ring reaches the engine's registers; in a batch run through page tables it is dropped;
 *   - the card's interrupt is the register hierarchy of a DG2: the GuC raises its vector when it writes a message
 *     and an engine when it executes MI_USER_INTERRUPT, each only if its class is enabled and the vector unmasked;
 *     a pending source can only be cleared after its identity has been read; a read of GT_INTR_DW holds the
 *     register until it is written; the card sends one message when the master is enabled with something pending,
 *     and the OS calls the driver's handler for it only where a thread could get the driver's lock.
 * Bus addresses of host pages are deliberately unrelated to their CPU addresses.
 *
 * It models behaviour as Linux's xe driver expects it, not silicon: passing here shows the driver's logic and
 * sequence are self-consistent, not that a real card accepts them.
 */
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "mock_os.h"
#include "arcxe_iomap.h"
#include "abi/guc_actions_slpc_abi.h"
#include "abi/guc_actions_abi.h"
#include "abi/guc_messages_abi.h"
#include "abi/guc_errors_abi.h"
#include "regs/xe_engine_regs.h"
#include "xe_pcode_api.h"
#include "xe_uc_fw_abi.h"

#define GSM_OFFSET  SZ_8M

static u64 g_now_us;

static u32 rd(struct xe_os *os, u32 off)
{
    u32 v;

    memcpy(&v, os->bar0 + off, 4);
    return v;
}

static void wr(struct xe_os *os, u32 off, u32 v)
{
    memcpy(os->bar0 + off, &v, 4);
}

void mock_poke32(struct xe_os *os, u32 off, u32 v) { wr(os, off, v); }
u32  mock_peek32(struct xe_os *os, u32 off) { return rd(os, off); }

u64 mock_peek_pte(struct xe_os *os, u64 ggtt_addr)
{
    u64 v;

    memcpy(&v, os->bar0 + GSM_OFFSET + (ggtt_addr >> 12) * 8, 8);
    return v;
}

void mock_poke_pte(struct xe_os *os, u64 ggtt_addr, u64 pte)
{
    memcpy(os->bar0 + GSM_OFFSET + (ggtt_addr >> 12) * 8, &pte, 8);
}

/* The slot of the live host page with this bus address, or -1. */
static int page_slot(struct xe_os *os, u64 bus)
{
    const u64 index = (bus - os->bus_base) >> 12;
    unsigned int i;

    if (bus & 0xfff)
        return -1;
    if (bus >= os->bus_base && index < MOCK_MAX_PAGES) {
        const u32 slot = os->bus_slot[index];

        return slot && os->page_cpu[slot - 1] && os->page_bus[slot - 1] == bus ? (int)slot - 1 : -1;
    }
    /* pages handed out in a row (dma_contiguous) are few, and elsewhere */
    for (i = 0; i < MOCK_MAX_PAGES; i++)
        if (os->page_cpu[i] && os->page_bus[i] == bus)
            return (int)i;
    return -1;
}

/* What the card sees at a GTT address: the host page behind it, or NULL. */
static u8 *ggtt_deref(struct xe_os *os, u64 ggtt_addr)
{
    u64 pte;
    int slot;

    if (ggtt_addr >> 32)            /* the table covers 4 GiB */
        return NULL;
    pte = mock_peek_pte(os, ggtt_addr);
    if (!(pte & XE_PAGE_PRESENT) || (pte & XE_GGTT_PTE_DM))
        return NULL;
    slot = page_slot(os, pte & XE_GGTT_PTE_ADDR_MASK);
    return slot < 0 ? NULL : os->page_cpu[slot] + (ggtt_addr & 0xfff);
}

/* Copies len bytes out of / into GTT space; false if any page is not mapped to live host memory. */
static bool ggtt_copy(struct xe_os *os, u64 ggtt_addr, void *buf, size_t len, bool to_gtt)
{
    u8 *b = buf;

    while (len) {
        const size_t chunk = 0x1000 - (ggtt_addr & 0xfff) < len ? 0x1000 - (ggtt_addr & 0xfff) : len;
        u8 *p = ggtt_deref(os, ggtt_addr);

        if (!p)
            return false;
        if (to_gtt)
            memcpy(p, b, chunk);
        else
            memcpy(b, p, chunk);
        ggtt_addr += chunk;
        b += chunk;
        len -= chunk;
    }
    return true;
}

/* --- video memory -------------------------------------------------------------------------------------------- */

/*
 * All of video memory exists (as address space the host only pays for when a page is touched). A page holds
 * MOCK_VRAM_FILL until somebody writes it: nothing may assume video memory starts out as zero.
 */
static void vram_touch(struct xe_os *os, u64 offset, u64 size)
{
    u64 page;

    for (page = offset >> 12; page < (offset + size + 0xfff) >> 12; page++) {
        if (os->vram_touched[page >> 3] & (1u << (page & 7)))
            continue;
        memset(os->vram_base + (page << 12), MOCK_VRAM_FILL, 0x1000);
        os->vram_touched[page >> 3] |= (u8)(1u << (page & 7));
    }
}

static bool vram_touched(struct xe_os *os, u64 dpa)
{
    const u64 page = dpa >> 12;

    return dpa < os->vram_size && (os->vram_touched[page >> 3] & (1u << (page & 7)));
}

/* What the card finds at one of its own (video memory) addresses, or NULL beyond the memory it may use. */
static u8 *vram_deref(struct xe_os *os, u64 dpa)
{
    if (dpa >= os->vram_usable)
        return NULL;
    vram_touch(os, dpa & ~0xfffull, 0x1000);
    return os->vram_base + dpa;
}

/* Video memory as the card has it, for a test to look at what the driver cannot reach. */
u8 *mock_vram(struct xe_os *os, u64 offset)
{
    vram_touch(os, offset & ~0xfffull, 0x1000);
    return os->vram_base + offset;
}

/*
 * Flat CCS: a byte of compression metadata for every 256 bytes of video memory, kept by the card from the end of
 * the usable part on (where XEHP_FLAT_CCS_BASE_ADDR points). Junk, like the rest, until it is written.
 */
u8 *mock_ccs(struct xe_os *os, u64 offset)
{
    const u64 at = os->vram_usable + (offset >> 8);

    vram_touch(os, at & ~0xfffull, 0x1000);
    return os->vram_base + at;
}

void *xe_os_vram_map(struct xe_os *os, u64 offset, size_t size)
{
    unsigned int i;

    if (os->vram_map_fail || (offset & 0xfff) || (size & 0xfff) || !size || offset + size > os->bar_len[2] ||
        offset + size > os->vram_size)
        return NULL;
    for (i = 0; i < MOCK_MAX_VRAM_MAPS; i++) {
        if (os->vram[i].cpu)
            continue;
        if (offset < os->fb_end && os->fb_start < offset + size)
            os->vram_fb_maps++;         /* the firmware's framebuffer is not the driver's to map */
        if (os->vram_writes_lost) {
            /* a window that is not connected to the card's memory: writes go nowhere the card looks */
            if (posix_memalign((void **)&os->vram[i].cpu, 0x1000, size))
                return NULL;
            memset(os->vram[i].cpu, MOCK_VRAM_FILL, size);
            os->vram[i].detached = true;
        } else {
            vram_touch(os, offset, size);
            os->vram[i].cpu = os->vram_base + offset;
            os->vram[i].detached = false;
        }
        os->vram[i].offset = offset;
        os->vram[i].size = size;
        os->vram_maps_live++;
        os->vram_maps_total++;
        return os->vram[i].cpu;
    }
    fprintf(stderr, "mock: out of video memory windows\n");
    abort();
}

void xe_os_vram_unmap(struct xe_os *os, void *cpu, size_t size)
{
    unsigned int i;

    for (i = 0; i < MOCK_MAX_VRAM_MAPS; i++) {
        if (!cpu || os->vram[i].cpu != cpu)
            continue;
        if (size != os->vram[i].size)
            os->vram_bad_unmaps++;
        if (os->vram[i].detached)
            free(os->vram[i].cpu);
        os->vram[i].cpu = NULL;
        os->vram_maps_live--;
        return;
    }
    os->vram_bad_unmaps++;          /* unmapping something that was never mapped */
}

/* --- the driver's bookkeeping memory -------------------------------------------------------------------------- */

struct heap_head {
    u64 magic;
    u64 size;
    struct heap_head *next;     /* while it waits in the list of freed blocks */
    u64 pad;
};

#define HEAP_MAGIC  0x6865617068656170ull

/*
 * A freed block is not given back at once: it waits, as it was left, until this much has been freed after it. A
 * driver that goes on using a block it freed then reads what it left there, the same in every run, and frees it a
 * second time where its counting says so, which heap_bad_frees records: a failed check and not a test program
 * that falls over or never ends.
 */
#define HEAP_KEEP_BYTES     (16u << 20)

/* The blocks that are allocated now, so that a pointer can be told live without looking at what it points at. */
#define HEAP_SET_SIZE   (1u << 16)

static unsigned int heap_slot(const void *p)
{
    return (unsigned int)(((uintptr_t)p >> 4) * 2654435761u) & (HEAP_SET_SIZE - 1);
}

static void heap_set_add(struct xe_os *os, void *p)
{
    unsigned int i = heap_slot(p);

    while (os->heap_set[i])
        i = (i + 1) & (HEAP_SET_SIZE - 1);
    os->heap_set[i] = p;
}

static bool heap_set_has(const struct xe_os *os, const void *p)
{
    unsigned int i;

    for (i = heap_slot(p); os->heap_set[i]; i = (i + 1) & (HEAP_SET_SIZE - 1))
        if (os->heap_set[i] == p)
            return true;
    return false;
}

static void heap_set_del(struct xe_os *os, const void *p)
{
    unsigned int i = heap_slot(p), j;

    while (os->heap_set[i] && os->heap_set[i] != p)
        i = (i + 1) & (HEAP_SET_SIZE - 1);
    if (!os->heap_set[i])
        return;
    /* close the gap, so that what was put behind it is still found */
    for (j = (i + 1) & (HEAP_SET_SIZE - 1); os->heap_set[j]; j = (j + 1) & (HEAP_SET_SIZE - 1)) {
        const unsigned int home = heap_slot(os->heap_set[j]);

        if (((j - home) & (HEAP_SET_SIZE - 1)) >= ((j - i) & (HEAP_SET_SIZE - 1))) {
            os->heap_set[i] = os->heap_set[j];
            i = j;
        }
    }
    os->heap_set[i] = NULL;
}

void *xe_os_alloc(struct xe_os *os, size_t size)
{
    struct heap_head *h;

    if (!size || (os->heap_fail_after >= 0 && os->heap_allocs >= os->heap_fail_after))
        return NULL;
    h = calloc(1, sizeof(*h) + size);
    if (!h)
        return NULL;
    h->magic = HEAP_MAGIC;
    h->size = size;
    os->heap_allocs++;
    os->heap_live++;
    os->heap_bytes += size;
    heap_set_add(os, h + 1);
    return h + 1;
}

void xe_os_free(struct xe_os *os, void *p, size_t size)
{
    struct heap_head *h = (struct heap_head *)p - 1;

    if (!p || h->magic != HEAP_MAGIC || h->size != size) {
        os->heap_bad_frees++;       /* freed twice, never allocated, or with another size than it was asked for */
        return;
    }
    h->magic = 0;
    os->heap_live--;
    os->heap_bytes -= size;
    heap_set_del(os, p);
    h->next = NULL;
    if (os->heap_kept_last)
        ((struct heap_head *)os->heap_kept_last)->next = h;
    else
        os->heap_kept_first = h;
    os->heap_kept_last = h;
    os->heap_kept_bytes += size;
    while (os->heap_kept_bytes > HEAP_KEEP_BYTES && os->heap_kept_first != h) {
        struct heap_head *old = os->heap_kept_first;

        os->heap_kept_first = old->next;
        os->heap_kept_bytes -= old->size;
        free(old);
    }
}

static void heap_kept_free(struct xe_os *os)
{
    struct heap_head *h = os->heap_kept_first, *next;

    for (; h; h = next) {
        next = h->next;
        free(h);
    }
    os->heap_kept_first = os->heap_kept_last = NULL;
    os->heap_kept_bytes = 0;
}

/* --- the engines this card has, from its fuses (the model's own reading of them) ----------------------------- */

struct mock_engine_desc {
    u8  guc_class, instance;
    u32 base;
};

static const struct mock_engine_desc mock_engines[] = {
    { GUC_RENDER_CLASS, 0, 0x2000 },
    { GUC_BLITTER_CLASS, 0, 0x22000 },
    { GUC_VIDEO_CLASS, 0, 0x1c0000 }, { GUC_VIDEO_CLASS, 1, 0x1c4000 }, { GUC_VIDEO_CLASS, 2, 0x1d0000 },
    { GUC_VIDEO_CLASS, 3, 0x1d4000 }, { GUC_VIDEO_CLASS, 4, 0x1e0000 }, { GUC_VIDEO_CLASS, 5, 0x1e4000 },
    { GUC_VIDEO_CLASS, 6, 0x1f0000 }, { GUC_VIDEO_CLASS, 7, 0x1f4000 },
    { GUC_VIDEOENHANCE_CLASS, 0, 0x1c8000 }, { GUC_VIDEOENHANCE_CLASS, 1, 0x1d8000 },
    { GUC_VIDEOENHANCE_CLASS, 2, 0x1e8000 }, { GUC_VIDEOENHANCE_CLASS, 3, 0x1f8000 },
    { GUC_COMPUTE_CLASS, 0, 0x1a000 }, { GUC_COMPUTE_CLASS, 1, 0x1c000 }, { GUC_COMPUTE_CLASS, 2, 0x1e000 },
    { GUC_COMPUTE_CLASS, 3, 0x26000 },
};

static bool mock_engine_present(struct xe_os *os, const struct mock_engine_desc *e)
{
    const u32 media = rd(os, 0x9140);                       /* bit set: present. 7:0 decoders, 19:16 enhancers */
    const u32 dss = rd(os, 0x913c) | rd(os, 0x9144);        /* geometry and compute DSS */

    switch (e->guc_class) {
    case GUC_VIDEO_CLASS:        return (media >> e->instance) & 1;
    case GUC_VIDEOENHANCE_CLASS: return (media >> (16 + e->instance)) & 1;
    case GUC_COMPUTE_CLASS:      return ((dss >> (8 * e->instance)) & 0xff) != 0;   /* a DSS in its quarter */
    default:                     return true;
    }
}

u32 mock_expected_engine_mask(struct xe_os *os, unsigned int guc_class)
{
    unsigned int i;
    u32 mask = 0;

    for (i = 0; i < ARRAY_SIZE(mock_engines); i++)
        if (mock_engines[i].guc_class == guc_class && mock_engine_present(os, &mock_engines[i]))
            mask |= 1u << mock_engines[i].instance;
    return mask;
}

int mock_registered_contexts(const struct xe_os *os)
{
    int i, n = 0;

    for (i = 0; i < MOCK_MAX_CTX; i++)
        n += os->ctx[i].registered;
    return n;
}

/* --- the card's interrupt ------------------------------------------------------------------------------------ */

/* The card sends its message. Whether a handler is called for it is the OS's business (mock_irq_deliver). */
static void irq_send(struct xe_os *os)
{
    os->irq_msgs++;
    if (!os->irq_handler) {
        os->irq_msgs_nobody++;
        return;
    }
    if (os->irq_msgs_lost || os->irq_lose_next > 0) {
        if (os->irq_lose_next > 0)
            os->irq_lose_next--;
        os->irq_lost++;
        return;
    }
    os->irq_msg_pending = true;
}

static void irq_eval(struct xe_os *os)
{
    const bool line = os->irq_master && os->irq_tile;

    if (line && !os->irq_line)
        irq_send(os);
    os->irq_line = line;
}

/* A bit of GT_INTR_DW comes up: that is what sets the GT's bit in the graphics master, and that the tile's. */
static void irq_set_dw(struct xe_os *os, unsigned int bank, u32 bit)
{
    if (os->irq_dw_locked[bank]) {
        os->irq_dw_queued[bank] |= bit;
        return;
    }
    if (os->irq_dw[bank] & bit)
        return;                     /* already pending: the new vector goes out with the same identity */
    os->irq_dw[bank] |= bit;
    os->irq_dw_serviced[bank] &= ~bit;
    if (!(os->irq_gfx & GT_DW_IRQ(bank))) {
        os->irq_gfx |= GT_DW_IRQ(bank);
        os->irq_tile |= DG1_MSTR_TILE(0);
    }
    irq_eval(os);
}

/* Where a source shows in GT_INTR_DW: the render engine, the copy engine and the GuC in the first, the video
 * engines in the second (the decoders from bit 0 up, the enhancers from bit 31 down). */
static unsigned int irq_source_bank(unsigned int src)
{
    return src >= MOCK_IRQ_VCS(0) && src <= MOCK_IRQ_VECS(3) ? 1 : 0;
}

static u32 irq_source_bit(unsigned int src)
{
    if (src >= MOCK_IRQ_VCS(0) && src < MOCK_IRQ_VECS(0))
        return INTR_VCS(src - MOCK_IRQ_VCS(0));
    if (src >= MOCK_IRQ_VECS(0) && src <= MOCK_IRQ_VECS(3))
        return INTR_VECS(src - MOCK_IRQ_VECS(0));
    if (src == MOCK_IRQ_CCS0)
        return INTR_CCS(0);
    return src == MOCK_IRQ_RCS ? INTR_RCS0 : src == MOCK_IRQ_BCS ? INTR_BCS(0) : INTR_GUC;
}

/* What a source's identity names: its class in 18:16 and its instance in 25:20. */
static u32 irq_source_identity(unsigned int src)
{
    if (src >= MOCK_IRQ_VCS(0) && src < MOCK_IRQ_VECS(0))
        return (1u << 16) | ((src - MOCK_IRQ_VCS(0)) << 20);
    if (src >= MOCK_IRQ_VECS(0) && src <= MOCK_IRQ_VECS(3))
        return (2u << 16) | ((src - MOCK_IRQ_VECS(0)) << 20);
    if (src == MOCK_IRQ_CCS0)
        return 5u << 16;
    return (src == MOCK_IRQ_RCS ? 0u : src == MOCK_IRQ_BCS ? 3u : 4u) << 16;
}

/* A source raises a vector. It gets as far as its class's enable and its instance's mask let it. */
static void irq_raise(struct xe_os *os, unsigned int src, u16 vec)
{
    u32 enable, mask;

    if (src >= MOCK_IRQ_VCS(0) && src < MOCK_IRQ_VECS(0)) {
        /* the decoders' class in the enable's upper half; two instances to a mask register, the even one above */
        const unsigned int n = src - MOCK_IRQ_VCS(0);
        const u32 reg = n < 2 ? rd(os, VCS0_VCS1_INTR_MASK.addr) : n < 4 ? rd(os, VCS2_VCS3_INTR_MASK.addr) : ~0u;

        enable = rd(os, VCS_VECS_INTR_ENABLE.addr) >> 16;
        mask = (n & 1) ? reg & 0xffff : reg >> 16;
    } else if (src >= MOCK_IRQ_VECS(0) && src <= MOCK_IRQ_VECS(3)) {
        const unsigned int n = src - MOCK_IRQ_VECS(0);
        const u32 reg = n < 2 ? rd(os, VECS0_VECS1_INTR_MASK.addr) : ~0u;

        enable = rd(os, VCS_VECS_INTR_ENABLE.addr) & 0xffff;
        mask = (n & 1) ? reg & 0xffff : reg >> 16;
    } else if (src == MOCK_IRQ_CCS0) {
        enable = rd(os, CCS_RSVD_INTR_ENABLE.addr) >> 16;
        mask = rd(os, CCS0_CCS1_INTR_MASK.addr) >> 16;
    } else if (src == MOCK_IRQ_RCS) {
        enable = rd(os, RENDER_COPY_INTR_ENABLE.addr) >> 16;
        mask = rd(os, RCS0_RSVD_INTR_MASK.addr) >> 16;
    } else if (src == MOCK_IRQ_BCS) {
        enable = rd(os, RENDER_COPY_INTR_ENABLE.addr) & 0xffff;
        mask = rd(os, BCS_RSVD_INTR_MASK.addr) >> 16;
    } else {
        enable = rd(os, GUC_SG_INTR_ENABLE.addr) >> 16;
        mask = rd(os, GUC_SG_INTR_MASK.addr) >> 16;
    }
    os->irq_raised[src]++;
    vec &= (u16)(enable & ~mask);
    if (!vec) {
        os->irq_gated[src]++;
        return;
    }
    os->irq_iir[src] |= vec;
    irq_set_dw(os, irq_source_bank(src), irq_source_bit(src));
}

/* An interrupt register is touched: a test may have asked for an event at exactly this point. */
static void irq_access(struct xe_os *os, u32 offset)
{
    if (offset < 0x190000 || offset >= 0x190110 || !os->irq_inject_after)
        return;
    if (--os->irq_inject_after == 0)
        irq_raise(os, os->irq_inject_src, os->irq_inject_vec);
}

void mock_irq_raise(struct xe_os *os, unsigned int src, u16 vec)
{
    irq_raise(os, src, vec);
}

/* A bit of GT_INTR_DW that the driver never enabled comes up, with an identity of the test's choosing. */
void mock_irq_stray(struct xe_os *os, unsigned int bank, unsigned int bit, unsigned int class_, unsigned int instance,
                    u16 vec)
{
    os->irq_stray_bank = (u8)bank;
    os->irq_stray_bit = 1u << bit;
    os->irq_stray_class = (u8)class_;
    os->irq_stray_instance = (u8)instance;
    os->irq_stray_iir |= vec;
    irq_set_dw(os, bank, 1u << bit);
}

static bool irq_reg_read(struct xe_os *os, u32 offset, u32 *v)
{
    unsigned int bank;

    irq_access(os, offset);
    if (offset == DG1_MSTR_TILE_INTR.addr) {
        if (os->irq_in_handler && os->irq_master)
            os->irq_unmasked_reads++;
        *v = (os->irq_master ? DG1_MSTR_IRQ : 0) | os->irq_tile;
        return true;
    }
    if (offset == GFX_MSTR_IRQ.addr) {
        *v = os->irq_gfx | (os->irq_display_stuck ? DISPLAY_IRQ : 0);
        return true;
    }
    for (bank = 0; bank < 2; bank++) {
        if (offset == GT_INTR_DW(bank).addr) {
            *v = os->irq_dw[bank];
            if (*v)
                os->irq_dw_locked[bank] = true;     /* until it is written */
            return true;
        }
        if (offset == INTR_IDENTITY_REG(bank).addr) {
            if (os->irq_ident_wait[bank] > 0) {
                os->irq_ident_wait[bank]--;         /* not there yet */
                *v = 0;
            } else {
                *v = os->irq_ident[bank];
            }
            return true;
        }
    }
    if (offset == GU_MISC_IRQ_OFFSET + 8)
        os->irq_gu_misc_iir_reads++;
    return false;
}

static bool irq_reg_write(struct xe_os *os, u32 offset, u32 value)
{
    unsigned int bank, src;

    irq_access(os, offset);
    /* the status of GU misc and of the PCU: written off with ones */
    if (offset == GU_MISC_IRQ_OFFSET + 8 || offset == PCU_IRQ_OFFSET + 8) {
        wr(os, offset, rd(os, offset) & ~value);
        return true;
    }
    if (offset == DG1_MSTR_TILE_INTR.addr) {
        os->irq_master = (value & DG1_MSTR_IRQ) != 0;
        os->irq_tile &= ~(value & ~DG1_MSTR_IRQ);
        if (os->irq_display_stuck)
            os->irq_tile |= DG1_MSTR_TILE(0);       /* what nobody quiets comes straight back */
        irq_eval(os);
        return true;
    }
    if (offset == GFX_MSTR_IRQ.addr) {
        os->irq_gfx &= ~value;
        return true;
    }
    for (bank = 0; bank < 2; bank++) {
        if (offset == GT_INTR_DW(bank).addr) {
            const u32 clear = value & os->irq_dw[bank];
            u32 queued = os->irq_dw_queued[bank], bit;

            /* a bit cannot be cleared before its identity has been read: it stays */
            if (clear & ~os->irq_dw_serviced[bank])
                os->irq_dw_bad_clears++;
            os->irq_dw[bank] &= ~(clear & os->irq_dw_serviced[bank]);
            os->irq_dw_locked[bank] = false;
            os->irq_dw_queued[bank] = 0;
            for (bit = 1; queued; bit <<= 1) {
                if (queued & bit) {
                    queued &= ~bit;
                    irq_set_dw(os, bank, bit);
                }
            }
            return true;
        }
        if (offset == IIR_REG_SELECTOR(bank).addr) {
            if (!value || (value & (value - 1)) || !(os->irq_dw[bank] & value)) {
                os->irq_selector_bad++;
                return true;
            }
            if (os->irq_ident[bank] & INTR_DATA_VALID)
                os->irq_ident_unacked++;
            os->irq_ident_wait[bank] = os->irq_identity_delay;
            for (src = 0; src < MOCK_IRQ_SOURCES; src++)
                if (bank == irq_source_bank(src) && irq_source_bit(src) == value)
                    break;
            /* an interrupt a test raised by hand at the place of a source that has raised none itself */
            if (src < MOCK_IRQ_SOURCES && !os->irq_iir[src] && os->irq_stray_iir && bank == os->irq_stray_bank &&
                value == os->irq_stray_bit)
                src = MOCK_IRQ_SOURCES;
            if (os->irq_identity_dead) {
                os->irq_ident[bank] = 0;
                return true;
            }
            if (src == MOCK_IRQ_SOURCES) {
                if (bank != os->irq_stray_bank || value != os->irq_stray_bit) {
                    os->irq_ident[bank] = 0;
                    return true;
                }
                os->irq_ident[bank] = INTR_DATA_VALID | os->irq_stray_iir | ((u32)os->irq_stray_class << 16) |
                                      ((u32)os->irq_stray_instance << 20);
                os->irq_stray_iir = 0;
                os->irq_dw_serviced[bank] |= value;
                return true;
            }
            /* class in 18:16, instance in 25:20, the vectors in 15:0; reading it out empties the source */
            os->irq_ident[bank] = INTR_DATA_VALID | os->irq_iir[src] | irq_source_identity(src);
            os->irq_iir[src] = 0;
            os->irq_dw_serviced[bank] |= value;
            return true;
        }
        if (offset == INTR_IDENTITY_REG(bank).addr) {
            if (value & INTR_DATA_VALID)
                os->irq_ident[bank] = 0;
            return true;
        }
    }
    return false;
}

/* Something on the card that is not the GT's raises the interrupt once (the display, say). */
void mock_irq_foreign(struct xe_os *os)
{
    wr(os, GU_MISC_IRQ_OFFSET + 8, GU_MISC_GSE);
    os->irq_gfx |= GU_MISC_IRQ;
    os->irq_tile |= DG1_MSTR_TILE(0);
    irq_eval(os);
}

static void guc_forget(struct xe_os *os)
{
    unsigned int i;

    os->h2g_kicked = false;
    os->guc_running = false;
    os->guc_full = false;
    os->ct_enabled = false;
    os->ct_broken = false;
    memset(&os->h2g, 0, sizeof(os->h2g));
    memset(&os->g2h, 0, sizeof(os->g2h));
    memset(os->ctx, 0, MOCK_MAX_CTX * sizeof(os->ctx[0]));
    os->h2g_head = os->g2h_tail = 0;
    for (i = 0; i < MOCK_ENGINES; i++) {
        os->eng[i].run.active = false;
        os->eng[i].loaded = false;
    }
    os->slpc_running = false;
    os->gucrc = false;
}

/*
 * The full ADS, checked the way a firmware that is going to schedule on these engines depends on it. Returns NULL
 * when it is acceptable, else what is wrong; *mmio says the fault is in the register lists.
 */
static const char *guc_check_full_ads(struct xe_os *os, const struct guc_ads *ads, const struct guc_gt_system_info *info,
                                      bool *mmio)
{
    unsigned int c, i, k;

    *mmio = false;
    for (c = 0; c < GUC_MAX_ENGINE_CLASSES; c++) {
        u32 want = mock_expected_engine_mask(os, c);
        unsigned int logical = 0;

        if (os->guc_accepts_fewer_engines && !(info->engine_enabled_masks[c] & ~want))
            want = info->engine_enabled_masks[c];
        if (info->engine_enabled_masks[c] != want)
            return "ADS engine masks do not match the card's fuses";

        /* logical instance n of a class is its n-th present engine; unused slots hold the "invalid" value */
        for (i = 0; i < GUC_MAX_INSTANCES_PER_CLASS; i++)
            if (want & (1u << i)) {
                if (info->mapping_table[c][logical] != i)
                    return "ADS mapping table does not list the engines in order";
                logical++;
            }
        for (i = logical; i < GUC_MAX_INSTANCES_PER_CLASS; i++)
            if (info->mapping_table[c][i] != GUC_MAX_INSTANCES_PER_CLASS)
                return "ADS mapping table has entries for engines that do not exist";

        if (want) {
            if (!ads->eng_state_size[c] || !ggtt_deref(os, ads->golden_context_lrca[c]) ||
                !ggtt_deref(os, (u64)ads->golden_context_lrca[c] + 0x1000 + 96 * 4 + ads->eng_state_size[c] - 1))
                return "ADS golden context of an enabled class is not mapped, or has no size";
        } else if (ads->eng_state_size[c] || ads->golden_context_lrca[c]) {
            return "ADS has a golden context for a class with no engine";
        }
        for (i = 0; i < GUC_CAPTURE_LIST_INDEX_MAX; i++)
            if (!ggtt_deref(os, ads->capture_instance[i][c]) || !ggtt_deref(os, ads->capture_class[i][c]) ||
                !ggtt_deref(os, ads->capture_global[i]))
                return "ADS capture lists are not mapped";
    }

    *mmio = true;
    for (i = 0; i < ARRAY_SIZE(mock_engines); i++) {
        const struct mock_engine_desc *e = &mock_engines[i];
        const struct guc_mmio_reg_set *set = &ads->reg_state_list[e->guc_class][e->instance];
        const u32 need[] = { e->base + 0x29c /* mode */, e->base + 0x80 /* status page */, e->base + 0xa8 /* IMR */ };
        struct guc_mmio_reg reg;
        u32 found = 0;

        if (!mock_engine_present(os, e) || !(info->engine_enabled_masks[e->guc_class] & (1u << e->instance))) {
            if (set->count || set->address)
                return "ADS has a register list for an engine that does not exist";
            continue;
        }
        if (set->count < ARRAY_SIZE(need) || set->count > MOCK_REGSET_MAX)
            return "ADS register list of an engine is missing or absurd";
        for (k = 0; k < set->count; k++) {
            unsigned int m;

            if (!ggtt_copy(os, (u64)set->address + k * sizeof(reg), &reg, sizeof(reg), false))
                return "ADS register list is not mapped";
            /* flags: masked, steered, masked with value, restore only; the group and instance to steer to */
            if (!reg.offset || reg.offset >= SZ_4M || (reg.offset & 3) || (reg.flags & ~0x00f0f00fu))
                return "ADS register list has an entry that is not a register";
            /* what the model's GuC will save and restore around a reset of one of the model's two engines */
            for (m = 0; m < MOCK_ENGINES; m++)
                if (os->eng[m].base == e->base) {
                    if (!k)
                        os->regset_n[m] = 0;
                    os->regset_flags[m][os->regset_n[m]] = reg.flags;
                    os->regset[m][os->regset_n[m]++] = reg.offset;
                }
            for (c = 0; c < ARRAY_SIZE(need); c++)
                if (reg.offset == need[c])
                    found |= 1u << c;
            /* the render engine stands for the render/compute reset domain and carries its mode registers */
            if (e->guc_class == GUC_RENDER_CLASS && reg.offset == 0x14800)
                found |= 1u << 3;
        }
        if ((found & 7) != 7)
            return "ADS register list lacks the engine's mode, status page or interrupt mask register";
        if (e->guc_class == GUC_RENDER_CLASS && !(found & 8))
            return "ADS register list of the render engine lacks RCU_MODE";
    }
    return NULL;
}

static void guc_fail(struct xe_os *os, u32 bootrom, u32 ukernel, const char *why)
{
    guc_forget(os);
    os->guc_fail_reason = why;
    wr(os, GUC_STATUS.addr, (bootrom << 1) | (ukernel << 8));
}

/* The boot ROM and firmware start-up, run when the driver triggers the DMA. */
static void guc_boot(struct xe_os *os)
{
    const u64 src = rd(os, DMA_ADDR_0_LOW.addr) | ((u64)(rd(os, DMA_ADDR_0_HIGH.addr) & 0xffff) << 32);
    const u32 size = rd(os, DMA_COPY_SIZE.addr);
    const u32 wopcm_size = rd(os, GUC_WOPCM_SIZE.addr);
    const u32 wopcm_off = rd(os, DMA_GUC_WOPCM_OFFSET.addr);
    const u32 ads_ggtt = (rd(os, SOFT_SCRATCH(1 + GUC_CTL_ADS).addr) >> GUC_ADS_ADDR_SHIFT) << 12;
    const u32 log_param = rd(os, SOFT_SCRATCH(1 + GUC_CTL_LOG_PARAMS).addr);
    struct xe_uc_fw fw = { 0 };
    const char *why;
    u8 *image;
    struct guc_ads ads;
    struct guc_policies pol;
    struct guc_gt_system_info info;
    bool full;
    u32 i;

    os->guc_boots++;
    if (!(rd(os, GUC_STATUS.addr) & GS_MIA_IN_RESET))
        return guc_fail(os, 0, 0, "DMA started while the GuC was not in reset");
    if (!os->bus_master)
        return guc_fail(os, 0, 0, "bus mastering is off: the card cannot read host memory");
    if ((rd(os, DMA_ADDR_0_HIGH.addr) & DMA_ADDR_SPACE_MASK) != DMA_ADDRESS_SPACE_GGTT ||
        (rd(os, DMA_ADDR_1_HIGH.addr) & DMA_ADDR_SPACE_MASK) != DMA_ADDRESS_SPACE_WOPCM)
        return guc_fail(os, XE_BOOTROM_STATUS_LOADLOC_FAILED, 0, "DMA address spaces are wrong");
    if (rd(os, DMA_ADDR_1_LOW.addr) != 0x2000)
        return guc_fail(os, XE_BOOTROM_STATUS_LOADLOC_FAILED, 0, "firmware not loaded at 8 KiB in WOPCM");
    if (!(wopcm_size & GUC_WOPCM_SIZE_LOCKED) || !(wopcm_off & GUC_WOPCM_OFFSET_VALID))
        return guc_fail(os, XE_BOOTROM_STATUS_WOPCM_FAILED, 0, "WOPCM is not programmed");
    if (size + 0x2000 > (wopcm_size & GUC_WOPCM_SIZE_MASK))
        return guc_fail(os, XE_BOOTROM_STATUS_WOPCM_FAILED, 0, "firmware does not fit the GuC's WOPCM");
    if (!(rd(os, GUC_SHIM_CONTROL.addr) & GUC_ENABLE_READ_CACHE_LOGIC))
        return guc_fail(os, XE_BOOTROM_STATUS_EXCEPTION, 0, "GUC_SHIM_CONTROL was not programmed");
    if (!os->fw_data || xe_uc_fw_parse_css(os->fw_data, os->fw_size, &fw, &why))
        return guc_fail(os, XE_BOOTROM_STATUS_NO_KEY_FOUND, 0, "no firmware in the model");
    if (size != xe_uc_fw_upload_size(&fw))
        return guc_fail(os, XE_BOOTROM_STATUS_RSA_FAILED, 0, "DMA size is not header + code");

    /* the copy: what is really behind the GTT range the driver named */
    image = malloc(size);
    if (!ggtt_copy(os, src, image, size, false)) {
        free(image);
        return guc_fail(os, XE_BOOTROM_STATUS_RSA_FAILED, 0, "DMA source is not mapped to host memory");
    }
    if (memcmp(image, os->fw_data, size)) {
        free(image);
        return guc_fail(os, XE_BOOTROM_STATUS_RSA_FAILED, 0, "the bytes behind the GTT are not the firmware");
    }
    free(image);

    /* the signature, by whichever path this key size uses */
    {
        const u8 *rsa = (const u8 *)os->fw_data + xe_uc_fw_rsa_offset(&fw);
        u8 got[1024];

        if (fw.rsa_size > 256) {
            if (fw.rsa_size > sizeof(got) ||
                !ggtt_copy(os, rd(os, UOS_RSA_SCRATCH(0).addr), got, fw.rsa_size, false) ||
                memcmp(got, rsa, fw.rsa_size))
                return guc_fail(os, XE_BOOTROM_STATUS_RSA_FAILED, 0, "signature address does not hold the signature");
        } else if (memcmp(os->bar0 + UOS_RSA_SCRATCH(0).addr, rsa, 256)) {
            return guc_fail(os, XE_BOOTROM_STATUS_RSA_FAILED, 0, "signature registers do not hold the signature");
        }
    }
    if (os->force_rsa_fail)
        return guc_fail(os, XE_BOOTROM_STATUS_RSA_FAILED, 0, "forced by the test");

    /* firmware start-up: its parameters and the ADS they point at */
    if (rd(os, SOFT_SCRATCH(1 + GUC_CTL_DEVID).addr) != (((u32)os->devid << 16) | os->revid))
        return guc_fail(os, XE_BOOTROM_STATUS_JUMP_PASSED, XE_GUC_LOAD_STATUS_ERROR_DEVID_BUILD_MISMATCH,
                        "device ID parameter is wrong");
    if (!(log_param & GUC_LOG_VALID) || !ggtt_deref(os, (u64)(log_param >> GUC_LOG_BUF_ADDR_SHIFT) << 12))
        return guc_fail(os, XE_BOOTROM_STATUS_JUMP_PASSED, XE_GUC_LOAD_STATUS_INIT_DATA_INVALID,
                        "log buffer parameter does not point at host memory");
    if (!ggtt_copy(os, ads_ggtt, &ads, sizeof(ads), false) ||
        !ggtt_copy(os, ads.scheduler_policies, &pol, sizeof(pol), false) ||
        !ggtt_copy(os, ads.gt_system_info, &info, sizeof(info), false) ||
        !ggtt_deref(os, ads.private_data) ||
        (fw.private_data_size && !ggtt_deref(os, (u64)ads.private_data + fw.private_data_size - 1)))
        return guc_fail(os, XE_BOOTROM_STATUS_JUMP_PASSED, XE_GUC_LOAD_STATUS_INIT_DATA_INVALID,
                        "ADS or something it points at is not mapped");
    for (i = 0, full = false; i < GUC_MAX_ENGINE_CLASSES; i++)
        full |= info.engine_enabled_masks[i] != 0;
    if (pol.is_valid != 1 ||
        (!full && (info.mapping_table[0][0] != GUC_MAX_INSTANCES_PER_CLASS ||
                   info.mapping_table[GUC_MAX_ENGINE_CLASSES - 1][GUC_MAX_INSTANCES_PER_CLASS - 1] !=
                       GUC_MAX_INSTANCES_PER_CLASS)))
        return guc_fail(os, XE_BOOTROM_STATUS_JUMP_PASSED, XE_GUC_LOAD_STATUS_INIT_DATA_INVALID,
                        "ADS policies or mapping table are not initialised");
    if (full) {
        bool mmio = false;

        why = guc_check_full_ads(os, &ads, &info, &mmio);
        if (!why && os->fail_full_load)
            why = "forced by the test";
        if (why)
            return guc_fail(os, XE_BOOTROM_STATUS_JUMP_PASSED,
                            mmio ? XE_GUC_LOAD_STATUS_INIT_MMIO_SAVE_RESTORE_INVALID
                                 : XE_GUC_LOAD_STATUS_INIT_DATA_INVALID, why);
    }

    guc_forget(os);
    os->guc_running = true;
    os->guc_full = full;
    memcpy(os->guc_engine_masks, info.engine_enabled_masks, sizeof(os->guc_engine_masks));
    for (i = 0; i < GUC_CTL_MAX_DWORDS; i++)
        os->guc_params[i] = rd(os, SOFT_SCRATCH(1 + i).addr);
    os->guc_fail_reason = NULL;
    wr(os, GUC_STATUS.addr, GS_AUTH_STATUS_GOOD | (XE_BOOTROM_STATUS_JUMP_PASSED << 1) |
                            (XE_GUC_LOAD_STATUS_READY << 8));
}

/* --- an engine executing a context --------------------------------------------------------------------------- */

/* Hardware offsets, from an engine's base, of the registers a context image loads (independent of the driver). */
#define ENG_RING_TAIL       0x030
#define ENG_RING_HEAD       0x034
#define ENG_RING_START      0x038
#define ENG_RING_CTL        0x03c
#define ENG_HWS_PGA         0x080
#define ENG_MI_MODE         0x09c
#define ENG_BLIT_CCTL       0x204
#define ENG_CTX_CONTROL     0x244
#define ENG_PDP0_LDW        0x270
#define ENG_PDP0_UDW        0x274
#define ENG_MODE            0x29c
#define ENG_GPR0            0x600       /* sixteen 64-bit general-purpose registers: any batch may use them */
#define ENG_GPR_END         0x680
#define MOCK_RING_CTX_DWORDS 96         /* an image's registers up to here are always loaded; the rest is engine state */

/*
 * Registers of the render pipeline that are part of a context: the engine saves them into the context's image and
 * loads them from it, in a list of its own beyond the image's first page. These are the ones Linux's context
 * workarounds and tunings for a DG2 touch.
 */
const u32 mock_ctx_regs[MOCK_CTX_REGS] = { 0x6208, 0x6604, 0x7004, 0x703c, 0x7044, 0x731c, 0x83a4, 0xb158 };
#define MOCK_CTXREG_OFFSET  0x2000      /* from the context's status page: where that list is in an image */
#define MOCK_SVG_OFFSET     0x3000      /* ... and the state instructions the context has emitted */
#define MOCK_BCS_CTXREG_DWORD 600       /* where the copy engine keeps BLIT_CCTL in an image's first page */

static bool is_render_ctx_reg(u32 reg)
{
    unsigned int k;

    for (k = 0; k < MOCK_CTX_REGS; k++)
        if (mock_ctx_regs[k] == reg)
            return true;
    return false;
}

/* The render context registers the hardware gives any batch, with no whitelist slot. */
static bool nonpriv_builtin(const struct xe_os *os, u32 reg)
{
    static const u32 given[] = { 0x6208, 0x7004, 0x731c, 0xb158 };
    unsigned int k;

    if (os->nonpriv_builtin_none || !is_render_ctx_reg(reg))
        return false;
    if (os->nonpriv_builtin_ctx)
        return true;
    for (k = 0; k < ARRAY_SIZE(given); k++)
        if (given[k] == reg)
            return true;
    return false;
}

/*
 * Does one of the engine's whitelist slots let a batch that is not privileged read (or write) the register? A slot
 * names a register, or a block of 4, 16 or 64 of them, and the access it allows; bit 30 denies instead.
 */
static bool nonpriv_allows(struct xe_os *os, const struct mock_engine *eng, u32 reg, bool write)
{
    unsigned int i;

    if (os->nonpriv_ignored)
        return false;
    for (i = 0; i < 12; i++) {
        const u32 v = rd(os, eng->base + 0x4d0 + 4 * i);
        const u32 span = 4u << (2 * (v & 3)), start = (v & 0x03fffffcu) & ~(span - 1), access = (v >> 28) & 3;

        if (!v || reg < start || reg >= start + span)
            continue;
        if (v & (1u << 30))
            return false;
        if (access == 0 || access == (write ? 2u : 1u))
            return true;
    }
    return false;
}

/* The render engine's current context has emitted a state instruction: its header is kept, once. */
static void svg_note(struct xe_os *os, u32 header, u32 len)
{
    int k;

    for (k = 0; k < os->svg_n; k++)
        if (os->svg[k] == header)
            return;
    if (os->svg_n < MOCK_SVG_MAX) {
        os->svg[os->svg_n] = header;
        os->svg_len[os->svg_n++] = (u16)len;
    }
}

static bool is_gpr(const struct mock_engine *eng, u32 reg)
{
    return reg >= eng->base + ENG_GPR0 && reg < eng->base + ENG_GPR_END && !(reg & 3);
}

#define PT_ADDR             0x0000fffffffff000ull

static bool is_masked_reg(u32 off);

static u8 *sys_page(struct xe_os *os, u64 bus)
{
    const int slot = page_slot(os, bus);

    return slot < 0 ? NULL : os->page_cpu[slot];
}

/*
 * An engine's cache of translations (its TLB). An entry stays until something invalidates it: a flush command in
 * the ring, a request to the GuC, a reset. It is deliberately not dropped when a context is switched out or its
 * tables change: a driver that changes a mapping and does not invalidate is caught using the old one. Each engine
 * has its own: a flush in one engine's ring does nothing for the other.
 */
static void tlb_flush(struct xe_os *os, struct mock_engine *eng)
{
    eng->tlb_gen++;
    eng->tlb_flushes++;
    os->tlb_flushes++;
}

static void tlb_flush_all(struct xe_os *os)
{
    unsigned int i;

    for (i = 0; i < MOCK_ENGINES; i++)
        os->eng[i].tlb_gen++;
    os->tlb_flushes++;
}

static void tlb_flush_range(struct xe_os *os, u64 start, u64 length)
{
    unsigned int i, k;

    for (k = 0; k < MOCK_ENGINES; k++) {
        if (!os->eng[k].contexts_run)
            continue;               /* it has cached nothing */
        for (i = 0; i < MOCK_TLB_ENTRIES; i++)
            if (os->eng[k].tlb[i].va >= start && os->eng[k].tlb[i].va - start < length)
                os->eng[k].tlb[i].gen = 0;
    }
    os->tlb_range_flushes++;
}

static struct mock_tlb_entry *tlb_slot(struct mock_engine *eng, u64 root, u64 va)
{
    return &eng->tlb[((u32)(va >> 12) ^ ((u32)(root >> 12) * 2654435761u)) & (MOCK_TLB_ENTRIES - 1)];
}

static const struct mock_tlb_entry *tlb_find(struct mock_engine *eng, u64 root, u64 va)
{
    const struct mock_tlb_entry *e = tlb_slot(eng, root, va);

    return e->gen == eng->tlb_gen && e->root == root && e->va == va ? e : NULL;
}

/* Sixteen entries that together map one aligned 64 KiB unit, each carrying the 64 KiB hint? */
static bool pt_ps64_unit(struct xe_os *os, u64 table, unsigned int index, bool devmem)
{
    const unsigned int first = index & ~15u;
    u64 e0, e;
    unsigned int k;

    memcpy(&e0, os->vram_base + table + first * 8ull, 8);
    if ((e0 & PT_ADDR) & 0xffff)
        return false;
    for (k = 0; k < 16; k++) {
        memcpy(&e, os->vram_base + table + (first + k) * 8ull, 8);
        if (!(e & XE_PAGE_PRESENT) || !(e & XE_PTE_PS64) || !!(e & XE_PPGTT_PTE_DM) != devmem ||
            (e & XE_PTE_NULL) || (e & PT_ADDR) != (e0 & PT_ADDR) + k * 0x1000ull || ((e ^ e0) & XE_PAGE_RW))
            return false;
    }
    return true;
}

/*
 * One 4 KiB page of a context's address space as the engine sees it: from its cache when it translated the page
 * before, else by walking the four levels of page tables, which it reads from video memory only (the one place a
 * discrete card looks for them). false: the walk failed (the hardware raises a page fault; the GuC reports it).
 */
static bool gpu_translate(struct xe_os *os, struct mock_engine *eng, const struct mock_gpu_as *as, u64 addr,
                          bool write, struct mock_tlb_entry *out, const char **why)
{
    const u64 root = as->pml4 & PT_ADDR, va = addr & ~0xfffull;
    const struct mock_tlb_entry *hit;
    u64 table = root, entry = 0, size, phys;
    unsigned int index = 0;
    bool writable = true, compact = false;
    int level;

    if (!as->ppgtt) {
        *why = "a context without page tables used an address that needs them";
        return false;
    }
    if (addr >> 48) {
        *why = "address beyond 48 bits";
        return false;
    }
    if (!(as->pml4 & XE_PAGE_PRESENT)) {
        *why = "the context's PDP0 does not hold a present root table";
        return false;
    }
    hit = tlb_find(eng, root, va);
    if (hit) {
        os->tlb_hits++;
        *out = *hit;
        goto have;
    }

    for (level = 3; ; level--) {
        /* a table in the compact layout has 32 entries, each for 64 KiB */
        index = compact ? (unsigned int)(addr >> 16) & 0x1f : (unsigned int)(addr >> (12 + 9 * level)) & 0x1ff;
        if (table >= os->vram_usable || !vram_touched(os, table)) {
            *why = "a page table is not in video memory the driver wrote (a discrete card reads them only there)";
            return false;
        }
        os->pt_reads++;
        memcpy(&entry, os->vram_base + table + index * 8ull, 8);
        if (!(entry & XE_PAGE_PRESENT)) {
            *why = "page-table entry not present";
            return false;
        }
        writable = writable && (entry & XE_PAGE_RW);
        if (level == 0)
            break;
        if (entry & XE_PDE_PS_2M) {
            if (level == 3) {
                *why = "a root entry that claims to map memory itself";
                return false;
            }
            break;                  /* maps 1 GiB (level 2) or 2 MiB (level 1) itself */
        }
        if (entry & XE_PTE_NULL) {
            *why = "a null entry that is not marked as mapping its whole range";
            return false;
        }
        if (entry & XE_PDE_64K) {
            if (level != 1) {
                *why = "the compact-layout flag on an entry that does not point at a lowest-level table";
                return false;
            }
            compact = true;
        }
        table = entry & PT_ADDR;
    }
    size = compact ? 0x10000ull : 1ull << (12 + 9 * level);

    memset(out, 0, sizeof(*out));
    out->gen = eng->tlb_gen;
    out->root = root;
    out->va = va;
    out->writable = writable;
    if (entry & XE_PTE_NULL) {
        out->kind = MOCK_XL_NULL;
        os->walks_null++;
    } else if (compact) {
        if (!(entry & XE_PPGTT_PTE_DM)) {
            *why = "a table in the compact layout maps something that is not video memory";
            return false;
        }
        if (entry & PT_ADDR & 0xf000) {
            *why = "a 64 KiB entry whose address is not a multiple of 64 KiB";
            return false;
        }
        phys = (entry & PT_ADDR) + (addr & 0xf000);
        if (phys >= os->vram_usable) {
            *why = "an entry maps video memory beyond what the card may use";
            return false;
        }
        out->kind = MOCK_XL_VRAM;
        out->phys = phys;
        os->walks_compact++;
    } else {
        /* in an entry that maps 2 MiB or 1 GiB, bit 12 is not part of the address */
        if (level && (entry & PT_ADDR & (size - 1) & ~0x1000ull)) {
            *why = "a 2 MiB or 1 GiB entry whose address is not a multiple of its size";
            return false;
        }
        phys = (entry & PT_ADDR & ~(size - 1)) + (addr & (size - 1) & ~0xfffull);
        if (entry & XE_PPGTT_PTE_DM) {
            if (level == 0 && !pt_ps64_unit(os, table, index, true)) {
                *why = "video memory behind a lone 4 KiB entry: DG2 needs a whole 64 KiB unit carrying the hint";
                return false;
            }
            if (phys >= os->vram_usable) {
                *why = "an entry maps video memory beyond what the card may use";
                return false;
            }
            out->kind = MOCK_XL_VRAM;
            os->walks_vram[level]++;
        } else {
            if (level == 0 && (entry & XE_PTE_PS64) && !pt_ps64_unit(os, table, index, false)) {
                *why = "the 64 KiB hint on entries that are not one aligned 64 KiB unit";
                return false;
            }
            if (!sys_page(os, phys)) {
                *why = "page-table entry points at memory that is not a host page given to the card";
                return false;
            }
            out->kind = MOCK_XL_SYS;
            os->walks_sys[level]++;
        }
        out->phys = phys;
    }
    *tlb_slot(eng, root, va) = *out;

have:
    if (write && !out->writable) {
        *why = "write through a read-only page-table entry";
        return false;
    }
    return true;
}

/*
 * The memory behind one page of the context's own address space, for a read or a write by the engine. *p is NULL
 * for a page that maps nothing (reads give zero, writes are dropped) and for a write into the firmware's
 * framebuffer (noted, and not carried out). false: the page walk failed, or the translation was stale.
 */
static bool gpu_page(struct xe_os *os, struct mock_engine *eng, const struct mock_gpu_as *as, u64 addr, bool write,
                     u8 **p, struct mock_tlb_entry *x, const char **why, bool *fault)
{
    *p = NULL;
    *fault = true;
    if (!gpu_translate(os, eng, as, addr, write, x, why))
        return false;
    *fault = false;
    if (x->kind == MOCK_XL_NULL) {
        if (write)
            os->null_writes++;
        else
            os->null_reads++;
        return true;
    }
    if (x->kind == MOCK_XL_SYS) {
        *p = sys_page(os, x->phys);
        if (!*p) {
            /* only a cached translation can lead here: the walk checks the page exists */
            os->stale_tlb_uses++;
            *fault = true;
            *why = "the engine used a cached translation to host memory that has been freed";
            return false;
        }
        return true;
    }
    if (write && x->phys < os->fb_end && x->phys + 0x1000 > os->fb_start) {
        os->fb_gpu_writes++;        /* the firmware's framebuffer */
        return true;
    }
    *p = vram_deref(os, x->phys);
    return true;
}

/*
 * A read or a write by the engine: through the global GTT, or through the context's own address space. *fault is
 * set when it is the page walk that failed.
 */
static bool gpu_rw(struct xe_os *os, struct mock_engine *eng, const struct mock_gpu_as *as, bool ggtt, u64 addr,
                   void *buf, size_t len, bool write, const char **why, bool *fault)
{
    struct mock_tlb_entry x;
    u8 *p;

    if ((addr & 0xfff) + len > 0x1000) {
        *why = "an access that crosses a page";
        return false;
    }
    if (ggtt) {
        p = ggtt_deref(os, addr);
        if (!p) {
            *why = "the engine used a global GTT address that maps no host page";
            return false;
        }
    } else {
        if (!gpu_page(os, eng, as, addr, write, &p, &x, why, fault))
            return false;
        if (!p) {
            if (!write)
                memset(buf, 0, len);
            return true;
        }
        p += addr & 0xfff;
    }
    if (write)
        memcpy(p, buf, len);
    else
        memcpy(buf, p, len);
    return true;
}

static bool cs_fetch(struct xe_os *os, struct mock_engine *eng, struct mock_cs_stream *st, u32 *dw, const char **why,
                     bool *fault)
{
    const u64 addr = st->base + (st->ring ? st->pos % st->size : st->pos);

    if (!gpu_rw(os, eng, &eng->run.as, st->ggtt, addr, dw, 4, false, why, fault))
        return false;
    if (st->ring) {
        if (st->left < 4) {
            *why = "a command runs past the ring's tail";
            return false;
        }
        st->left -= 4;
    }
    st->pos += 4;
    return true;
}

/* --- the copy engine's blits ---------------------------------------------------------------------------------- */

/*
 * XY_FAST_COLOR_BLT: fills a rectangle of 32-bit pixels. The model does the fills a driver that clears memory
 * makes: whole rows, from a page boundary, each row a whole number of pages.
 */
static bool blt_fill(struct xe_os *os, struct mock_engine *eng, const u32 *dw, const char **why, bool *fault)
{
    const u32 pitch = (dw[1] & 0x3ffff) + 1, width = dw[3] & 0xffff;
    u32 rows = dw[3] >> 16;
    const u64 addr = dw[4] | ((u64)(dw[5] & 0xffff) << 32);
    const bool system = dw[6] >> 31;
    u64 done;

    if (((dw[0] >> 19) & 7) != 2) {
        *why = "XY_FAST_COLOR_BLT of a colour depth the model does not know (it knows 32 bits)";
        return false;
    }
    if (dw[2] || (u64)width * 4 != pitch || (pitch & 0xfff) || (addr & 0xfff) || !rows) {
        *why = "XY_FAST_COLOR_BLT of a shape the model does not do (it does whole rows of whole pages)";
        return false;
    }
    if (((dw[1] >> 22) & 0x3f) != 1)
        os->blt_mocs_bad++;
    if (os->blt_fill_short)
        rows--;
    for (done = 0; done < (u64)rows * pitch; done += 0x1000) {
        struct mock_tlb_entry x;
        u32 *p32;
        u8 *p;
        unsigned int k;

        if (!gpu_page(os, eng, &eng->run.as, addr + done, true, &p, &x, why, fault))
            return false;
        if (x.kind != MOCK_XL_NULL && (x.kind == MOCK_XL_SYS) != system) {
            *why = "XY_FAST_COLOR_BLT: the memory-type bit does not say where the destination is";
            return false;
        }
        if (!p)
            continue;
        if (os->blt_fill_skip_page && x.kind == MOCK_XL_VRAM && x.phys == os->blt_fill_skip_page)
            continue;
        p32 = (u32 *)(void *)p;
        for (k = 0; k < 1024; k++)
            if (!(os->blt_fill_leaves_word && k == 5 && x.kind == MOCK_XL_VRAM && ((x.phys >> 12) & 15) == 15))
                p32[k] = dw[7];
    }
    os->blt_fills++;
    os->blt_bytes_filled += (u64)rows * pitch;
    return true;
}

/* XY_FAST_COPY_BLT, for the copies a driver that moves memory makes: linear, whole rows of whole pages. */
static bool blt_copy(struct xe_os *os, struct mock_engine *eng, const u32 *dw, const char **why, bool *fault)
{
    const u32 pitch = dw[1] & 0xffff, width = dw[3] & 0xffff, rows = dw[3] >> 16;
    const u64 dst = dw[4] | ((u64)(dw[5] & 0xffff) << 32), src = dw[8] | ((u64)(dw[9] & 0xffff) << 32);
    u8 zero[0x1000];
    u64 done;

    if (((dw[1] >> 24) & 7) != 3) {
        *why = "XY_FAST_COPY_BLT of a colour depth the model does not know (it knows 32 bits)";
        return false;
    }
    if (dw[0] & ((3u << 20) | (3u << 13))) {
        *why = "XY_FAST_COPY_BLT between tiled surfaces is not modelled";
        return false;
    }
    if (dw[2] || dw[6] || (dw[7] & 0xffff) != pitch || (u64)width * 4 != pitch || (pitch & 0xfff) ||
        ((dst | src) & 0xfff) || !rows) {
        *why = "XY_FAST_COPY_BLT of a shape the model does not do (it does whole rows of whole pages)";
        return false;
    }
    if (!os->blt_copies)
        os->blit_cctl_at_first_copy = rd(os, eng->base + ENG_BLIT_CCTL);
    memset(zero, 0, sizeof(zero));
    for (done = 0; done < (u64)rows * pitch; done += 0x1000) {
        struct mock_tlb_entry x;
        u8 *from, *to;

        if (!gpu_page(os, eng, &eng->run.as, src + done, false, &from, &x, why, fault) ||
            !gpu_page(os, eng, &eng->run.as, dst + done, true, &to, &x, why, fault))
            return false;
        if (!to)
            continue;
        memmove(to, from ? from : zero, 0x1000);
        if (os->blt_copy_garbles)
            to[0x7f3]++;
        if (os->blt_copy_swaps) {
            unsigned int k;

            for (k = 0; k < 0x1000; k += 4) {
                const u8 a = to[k], b = to[k + 1];

                to[k] = to[k + 3];
                to[k + 1] = to[k + 2];
                to[k + 2] = b;
                to[k + 3] = a;
            }
        }
    }
    os->blt_copies++;
    os->blt_bytes_copied += (u64)rows * pitch;
    return true;
}

/*
 * XY_CTRL_SURF_COPY_BLT: copies compression metadata, 256 bytes (what 64 KiB of video memory have) per block. An
 * address is either "direct", of memory that holds metadata as plain data, or "indirect", of the video memory the
 * metadata belongs to.
 */
static bool blt_ctrl_surf(struct xe_os *os, struct mock_engine *eng, const u32 *dw, const char **why, bool *fault)
{
    const bool src_direct = (dw[0] >> 21) & 1, dst_direct = (dw[0] >> 20) & 1;
    const u32 blocks = ((dw[0] >> 8) & 0x3ff) + 1;
    const u64 src = dw[1] | ((u64)(dw[2] & 0xffff) << 32), dst = dw[3] | ((u64)(dw[4] & 0xffff) << 32);
    u32 b;

    if ((!src_direct && (src & 0xffff)) || (!dst_direct && (dst & 0xffff)) || (src & 0xff) || (dst & 0xff)) {
        *why = "XY_CTRL_SURF_COPY_BLT: an address that is not at the start of a block";
        return false;
    }
    if ((dw[2] >> 26) != 1 || (dw[4] >> 26) != 1)
        os->blt_mocs_bad++;
    for (b = 0; b < blocks; b++) {
        const u64 from = src + (u64)b * (src_direct ? 256 : 0x10000), to = dst + (u64)b * (dst_direct ? 256 : 0x10000);
        struct mock_tlb_entry x;
        u8 block[256], *p;

        if (!gpu_page(os, eng, &eng->run.as, from, false, &p, &x, why, fault))
            return false;
        if (src_direct) {
            if (p)
                memcpy(block, p + (from & 0xfff), 256);
            else
                memset(block, 0, 256);
        } else {
            if (x.kind != MOCK_XL_VRAM) {
                *why = "XY_CTRL_SURF_COPY_BLT: metadata asked of memory that has none (it is not video memory)";
                return false;
            }
            memcpy(block, mock_ccs(os, x.phys), 256);
        }

        if (!gpu_page(os, eng, &eng->run.as, to, true, &p, &x, why, fault))
            return false;
        if (dst_direct) {
            if (p)
                memcpy(p + (to & 0xfff), block, 256);
        } else {
            if (x.kind != MOCK_XL_VRAM) {
                *why = "XY_CTRL_SURF_COPY_BLT: metadata written for memory that has none (it is not video memory)";
                return false;
            }
            if (!os->ccs_ignored)
                memcpy(mock_ccs(os, x.phys), block, 256);
            os->ccs_pending = true;
            os->ccs_blocks_written++;
        }
    }
    os->ccs_blits++;
    return true;
}

/*
 * Runs the context on the engine from where it is: to the end of its ring (CS_DONE), until a command makes it wait
 * for something the host has not done yet (CS_BLOCKED; call again later), or until it fails.
 */
enum { CS_DONE = 0, CS_BLOCKED, CS_HUNG, CS_FAIL };

static int engine_exec(struct xe_os *os, struct mock_engine *eng, const char **why, bool *fault)
{
    struct mock_run *e = &eng->run;
    const bool render = eng->guc_class == GUC_RENDER_CLASS || eng->guc_class == GUC_COMPUTE_CLASS;
    u32 dw[16], n, i;
    int budget = 65536;

    while (budget-- > 0) {
        struct mock_cs_stream *st = &e->stack[e->depth];
        /*
         * The ring, and a batch started from the global GTT, are privileged. In any other batch the "use the
         * global GTT" bit of a command is ignored: the address is one in the context's own space.
         */
        const bool privileged = st->ggtt;

        if (e->hung)
            return CS_HUNG;
        if (e->waiting) {
            u32 v = 0;

            if (!gpu_rw(os, eng, &e->as, e->sema_ggtt, e->sema_addr, &v, 4, false, why, fault))
                return CS_FAIL;
            if (v != e->sema_data)
                return CS_BLOCKED;
            e->waiting = false;
            os->sema_resumes++;
        }
        if (st->ring && !st->left)
            return CS_DONE;
        if (!cs_fetch(os, eng, st, &dw[0], why, fault))
            return CS_FAIL;

        if ((dw[0] & 0xffff0000u) == 0x7a000000u) {                 /* PIPE_CONTROL */
            if (!render) {
                *why = "PIPE_CONTROL on the copy engine, which has no 3D pipeline";
                return CS_FAIL;
            }
            n = (dw[0] & 0xff) + 2;
            if (n != 6) {
                *why = "PIPE_CONTROL of a length the model does not know";
                return CS_FAIL;
            }
            for (i = 1; i < n; i++)
                if (!cs_fetch(os, eng, st, &dw[i], why, fault))
                    return CS_FAIL;
            if (dw[1] & (1u << 18))                                 /* TLB invalidate */
                tlb_flush(os, eng);
            if (dw[1] & (1u << 14)) {                               /* post-sync: write a qword */
                bool g = true;
                u64 addr = dw[2] & ~7u;

                if (dw[1] & (1u << 21))                             /* an index into the context's status page */
                    addr = e->as.lrca + (dw[2] & 0xff8);
                else if (!(dw[1] & (1u << 24)) || !privileged)      /* not "global GTT": the context's own space */
                    g = false, addr |= (u64)dw[3] << 32;
                if (!gpu_rw(os, eng, &e->as, g, addr, &dw[4], 8, true, why, fault))
                    return CS_FAIL;
            }
            continue;
        }
        if ((dw[0] >> 29) == 3) {                                   /* the 3D pipeline's state instructions */
            const bool single = ((dw[0] >> 27) & 3) == 1;
            u32 skip;

            if (!render) {
                *why = "a 3D state instruction on the copy engine, which has no 3D pipeline";
                return CS_FAIL;
            }
            n = single ? 1 : (dw[0] & 0xff) + 2;
            for (i = 1; i < n; i++)
                if (!cs_fetch(os, eng, st, &skip, why, fault))
                    return CS_FAIL;
            svg_note(os, dw[0], n);
            os->svg_cmds++;
            continue;
        }
        if ((dw[0] >> 29) == 2) {                                   /* the blitter's commands */
            const u32 opcode = (dw[0] >> 22) & 0x7f;
            const u32 want = opcode == 0x44 ? 16 : opcode == 0x42 ? 10 : opcode == 0x48 ? 5 : 0;
            bool ok;

            if (render) {
                *why = "a blit on the render engine, which has no blitter";
                return CS_FAIL;
            }
            n = (dw[0] & 0xff) + 2;
            if (!want || n != want) {
                *why = "a blit the model's copy engine does not know, or of a length it does not have on a DG2";
                return CS_FAIL;
            }
            for (i = 1; i < n; i++)
                if (!cs_fetch(os, eng, st, &dw[i], why, fault))
                    return CS_FAIL;
            if (privileged) {
                *why = "a blit in the ring or in a global GTT batch is not modelled";
                return CS_FAIL;
            }
            ok = opcode == 0x44 ? blt_fill(os, eng, dw, why, fault) :
                 opcode == 0x42 ? blt_copy(os, eng, dw, why, fault) : blt_ctrl_surf(os, eng, dw, why, fault);
            if (!ok)
                return CS_FAIL;
            continue;
        }
        if (dw[0] >> 29) {
            *why = "a command the model's engine does not know";
            return CS_FAIL;
        }
        switch ((dw[0] >> 23) & 0x3f) {
        case 0x00:      /* MI_NOOP */
        case 0x05:      /* MI_ARB_CHECK */
            break;
        case 0x08:      /* MI_ARB_ON_OFF */
            break;
        case 0x02:      /* MI_USER_INTERRUPT */
            os->user_interrupts++;
            if (!os->irq_engine_silent)
                irq_raise(os, (unsigned int)eng->index, GT_RENDER_USER_INTERRUPT);
            break;
        case 0x0a:      /* MI_BATCH_BUFFER_END */
            if (!e->depth) {
                *why = "MI_BATCH_BUFFER_END in the ring";
                return CS_FAIL;
            }
            e->depth--;
            os->batches_executed++;
            eng->batches_executed++;
            break;
        case 0x1c: {    /* MI_SEMAPHORE_WAIT: data, then address */
            n = (dw[0] & 0xff) + 2;
            if (n != 4 && n != 5) {
                *why = "MI_SEMAPHORE_WAIT of a length the model does not know";
                return CS_FAIL;
            }
            for (i = 1; i < n; i++)
                if (!cs_fetch(os, eng, st, &dw[i], why, fault))
                    return CS_FAIL;
            if (!(dw[0] & (1u << 15)) || ((dw[0] >> 12) & 7) != 4) {
                *why = "MI_SEMAPHORE_WAIT in a mode the model does not know (it knows: polling, equal)";
                return CS_FAIL;
            }
            e->sema_data = dw[1];
            e->sema_addr = dw[2] | ((u64)dw[3] << 32);
            e->sema_ggtt = privileged && (dw[0] & (1u << 22));
            e->waiting = !os->sema_ignored;
            os->sema_waits++;
            break;
        }
        case 0x20: {    /* MI_STORE_DATA_IMM: an address, then dwords (or, with bit 21, qwords) to store from it on */
            const bool ggtt = privileged && ((dw[0] >> 22) & 1);
            u64 addr;
            u32 v;

            n = (dw[0] & 0x3ff) + 2;
            if (n < 4 || n > 0x400 || ((dw[0] & (1u << 21)) && ((n - 3) & 1))) {
                *why = "MI_STORE_DATA_IMM of a length it cannot have";
                return CS_FAIL;
            }
            for (i = 1; i < 3; i++)
                if (!cs_fetch(os, eng, st, &dw[i], why, fault))
                    return CS_FAIL;
            addr = dw[1] | ((u64)dw[2] << 32);
            for (i = 3; i < n; i++) {
                if (!cs_fetch(os, eng, st, &v, why, fault))
                    return CS_FAIL;
                if (os->bcs_store_lost && !render && e->depth && !(dw[0] & (1u << 21)))
                    continue;
                if (os->sdi_lose_addr && !ggtt && addr + (i - 3) * 4ull == os->sdi_lose_addr)
                    continue;
                if (!gpu_rw(os, eng, &e->as, ggtt, addr + (i - 3) * 4ull, &v, 4, true, why, fault))
                    return CS_FAIL;
                if (i == 3) {
                    os->last_store_addr = addr;
                    os->last_store_value = v;
                }
            }
            if (dw[0] & (1u << 21))
                os->sdi_qwords += (int)(n - 3) / 2;
            os->stores++;
            break;
        }
        case 0x22:      /* MI_LOAD_REGISTER_IMM: pairs of register and value */
            n = (dw[0] & 0xff) + 2;
            if (!(n & 1)) {
                *why = "MI_LOAD_REGISTER_IMM of a length it cannot have";
                return CS_FAIL;
            }
            for (i = 1; i < n; i += 2) {
                u32 reg, value;

                if (!cs_fetch(os, eng, st, &reg, why, fault) || !cs_fetch(os, eng, st, &value, why, fault))
                    return CS_FAIL;
                if (!privileged && is_gpr(eng, reg)) {
                    wr(os, reg, value);     /* the general-purpose registers are every batch's to use */
                    os->lri_gpr++;
                } else if (!privileged && nonpriv_allows(os, eng, reg, true)) {
                    if (is_masked_reg(reg))
                        wr(os, reg, (rd(os, reg) & ~(value >> 16)) | (value & (value >> 16)));
                    else
                        wr(os, reg, value);
                    os->nonpriv_writes++;   /* a whitelist slot allows it */
                } else if (!privileged) {
                    os->lri_dropped++;      /* not on the whitelist a batch may write: the hardware drops it */
                } else if (reg >= eng->base && reg < eng->base + 0x1000 && !(reg & 3)) {
                    if (is_masked_reg(reg))
                        wr(os, reg, (rd(os, reg) & ~(value >> 16)) | (value & (value >> 16)));
                    else
                        wr(os, reg, value);
                    os->lri_writes++;
                } else if (render && is_render_ctx_reg(reg)) {
                    /* a register of the render pipeline that is part of the context */
                    if (is_masked_reg(reg))
                        wr(os, reg, (rd(os, reg) & ~(value >> 16)) | (value & (value >> 16)));
                    else
                        wr(os, reg, value);
                    os->lri_ctx++;
                } else {
                    os->lri_foreign++;      /* not one of this engine's registers: not modelled */
                }
            }
            break;
        case 0x24: {    /* MI_STORE_REGISTER_MEM: a register, then the address its value goes to */
            u32 v;

            n = (dw[0] & 0xff) + 2;
            if (n != 4) {
                *why = "MI_STORE_REGISTER_MEM of a length the model does not know";
                return CS_FAIL;
            }
            for (i = 1; i < n; i++)
                if (!cs_fetch(os, eng, st, &dw[i], why, fault))
                    return CS_FAIL;
            v = rd(os, dw[1]);
            if (dw[1] == eng->base + 0x3a8)
                v = 0x80 + (u32)eng->batches_executed;      /* the context's timestamp: it has run, so not zero */
            {
                const bool ctx_reg = render && is_render_ctx_reg(dw[1]);
                const bool listed = !privileged && nonpriv_allows(os, eng, dw[1], false);

                if (!privileged && !is_gpr(eng, dw[1]) && !listed && !(render && nonpriv_builtin(os, dw[1])) &&
                    !(os->nonpriv_builtin_reg && dw[1] == os->nonpriv_builtin_reg) &&
                    !(dw[1] == eng->base + 0x3a8 && (render || os->nonpriv_builtin_timestamp))) {
                    /* not a register a batch may read */
                    if (os->srm_refused_dropped) {
                        os->srm_dropped++;
                        break;
                    }
                    os->srm_refused++;
                    v = 0;
                } else if ((dw[1] < eng->base || dw[1] >= eng->base + 0x1000 || (dw[1] & 3)) && !ctx_reg && !listed) {
                    *why = "MI_STORE_REGISTER_MEM of a register that is not the engine's";
                    return CS_FAIL;
                } else if (listed) {
                    os->nonpriv_reads++;
                }
            }
            if (!gpu_rw(os, eng, &e->as, privileged && ((dw[0] >> 22) & 1), dw[2] | ((u64)dw[3] << 32), &v, 4, true,
                        why, fault))
                return CS_FAIL;
            os->srm_stores++;
            break;
        }
        case 0x26: {    /* MI_FLUSH_DW: flush, and optionally store a dword or qword afterwards */
            if (render) {
                *why = "MI_FLUSH_DW on the render engine, which flushes with PIPE_CONTROL";
                return CS_FAIL;
            }
            n = (dw[0] & 0x3f) + 2;
            if (n != 4 && n != 5) {
                *why = "MI_FLUSH_DW of a length the model does not know";
                return CS_FAIL;
            }
            for (i = 1; i < n; i++)
                if (!cs_fetch(os, eng, st, &dw[i], why, fault))
                    return CS_FAIL;
            os->flush_dws++;
            if (dw[0] & (1u << 18)) {                               /* TLB invalidate */
                /*
                 * A decoder's bitstream unit keeps translations of its own, which it drops only when bit 7 says
                 * so too (what i915 sets for every decoder; whether a real DG2 needs it was not shown). The model
                 * has one cache per engine and takes the strict reading: a decoder's is dropped only when both
                 * bits are set.
                 */
                if (eng->guc_class == GUC_VIDEO_CLASS && !(dw[0] & (1u << 7)))
                    os->bsd_flushes_missing++;
                else
                    tlb_flush(os, eng);
            }
            if (dw[0] & (1u << 16))                                 /* the compression metadata too */
                os->ccs_pending = false;
            if (dw[0] & (1u << 14)) {                               /* post-sync: store */
                bool g = true;
                u64 addr = dw[1] & ~7u;

                if (dw[0] & (1u << 21))                             /* an index into the context's status page */
                    addr = e->as.lrca + (dw[1] & 0xff8);
                else if (!(dw[1] & 4) || !privileged)               /* not "global GTT": the context's own space */
                    g = false, addr |= (u64)dw[2] << 32;
                if (!gpu_rw(os, eng, &e->as, g, addr, &dw[3], (n - 3) * 4, true, why, fault))
                    return CS_FAIL;
            }
            break;
        }
        case 0x2e: {    /* MI_COPY_MEM_MEM: destination, then source */
            u32 v = 0;

            for (i = 1; i < 5; i++)
                if (!cs_fetch(os, eng, st, &dw[i], why, fault))
                    return CS_FAIL;
            if (!gpu_rw(os, eng, &e->as, privileged && ((dw[0] >> 22) & 1), dw[3] | ((u64)dw[4] << 32), &v, 4, false,
                        why, fault))
                return CS_FAIL;
            if (!gpu_rw(os, eng, &e->as, privileged && ((dw[0] >> 21) & 1), dw[1] | ((u64)dw[2] << 32), &v, 4, true,
                        why, fault))
                return CS_FAIL;
            os->copies++;
            break;
        }
        case 0x31: {    /* MI_BATCH_BUFFER_START */
            for (i = 1; i < 3; i++)
                if (!cs_fetch(os, eng, st, &dw[i], why, fault))
                    return CS_FAIL;
            /* from the ring it is a call; in a batch it is a jump to another one (or back into the same) */
            memset(&e->stack[1], 0, sizeof(e->stack[1]));
            e->stack[1].ggtt = !(dw[0] & (1u << 8));
            e->stack[1].base = dw[1] | ((u64)dw[2] << 32);
            e->depth = 1;
            break;
        }
        default:
            *why = "a command the model's engine does not know";
            return CS_FAIL;
        }
    }
    /* it would go on for ever: the context stays on the engine until something takes it off */
    e->hung = true;
    os->hangs++;
    return CS_HUNG;
}

/* --- a context's image --------------------------------------------------------------------------------------- */

#define MOCK_IMAGE_DWORDS   1024
#define MOCK_IMAGE_SLOTS    256

/*
 * The register list in the first page of an image: where each value is (a dword index) and which of the engine's
 * registers it belongs to (an offset from the engine's base). Returns how many, or -1 and why.
 */
static int image_slots(const u32 *image, u32 base, u32 *slot_idx, u32 *slot_reg, const char **why)
{
    u32 i, n = 0, relative;

    for (i = 0; i < MOCK_IMAGE_DWORDS; ) {
        u32 count;

        if (image[i] == 0) {
            i++;
            continue;
        }
        if ((image[i] & 0xff800000u) == 0x05000000u)            /* MI_BATCH_BUFFER_END: end of the list */
            return (int)n;
        if ((image[i] & 0xff800000u) != 0x11000000u) {
            *why = "the context image holds something that is not a register load";
            return -1;
        }
        count = ((image[i] & 0xff) + 1) / 2;
        if (!count || i + 1 + 2 * count > MOCK_IMAGE_DWORDS || n + count > MOCK_IMAGE_SLOTS) {
            *why = "the context image has a register load of a bad length";
            return -1;
        }
        /*
         * A load that says its registers are the command streamer's own (bit 19) names them by their offset from
         * the engine's base: the engine takes the low twelve bits and ignores the rest, which is why an image one
         * engine of a class saved is good on another. A load without the bit names registers in full.
         */
        relative = image[i] & (1u << 19);
        for (i++; count; count--, i += 2) {
            const u32 off = relative ? image[i] & 0xfff : image[i] - base;

            if (off >= 0x1000 || (off & 3)) {
                *why = "the context image loads a register that is not the engine's";
                return -1;
            }
            slot_idx[n] = i + 1;
            slot_reg[n] = off;
            n++;
        }
    }
    *why = "the context image's register list does not end";
    return -1;
}

/* What the model leaves in an image beside its magic: whose engine state it is. The engines of a video class share
 * a layout, so an image one of them saved is good on the others; the render and the copy engine have their own. */
static u32 eng_state_mark(const struct mock_engine *eng)
{
    return eng->index < MOCK_VCS(0) ? (u32)eng->index : 0x80u | eng->guc_class;
}

/*
 * The engine loads a context from its image. The context control comes first: it says whether the engine state
 * (what the image lists beyond the ring context) is to be restored, and that can only be if the image holds one.
 */
static bool ctx_restore(struct xe_os *os, struct mock_engine *eng, u64 lrca, const char **why)
{
    u32 image[MOCK_IMAGE_DWORDS], idx[MOCK_IMAGE_SLOTS], reg[MOCK_IMAGE_SLOTS], ctl;
    bool inhibit;
    int n, k;

    if (!ggtt_copy(os, lrca + 0x1000, image, sizeof(image), false)) {
        *why = "the context image is not mapped";
        return false;
    }
    n = image_slots(image, eng->base, idx, reg, why);
    if (n < 0)
        return false;
    for (k = 0; k < n; k++)
        if (reg[k] == ENG_CTX_CONTROL)                          /* a masked register */
            wr(os, eng->base + ENG_CTX_CONTROL, (rd(os, eng->base + ENG_CTX_CONTROL) & ~(image[idx[k]] >> 16)) |
                                                (image[idx[k]] & (image[idx[k]] >> 16) & 0xffff));
    ctl = rd(os, eng->base + ENG_CTX_CONTROL);
    if (!(ctl & CTX_CTRL_INHIBIT_SYN_CTX_SWITCH)) {
        *why = "context control: synchronous context switches are not inhibited";
        return false;
    }
    inhibit = ctl & CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT;
    if (!inhibit && image[MOCK_STATE_DWORD] != (MOCK_STATE_MAGIC | eng_state_mark(eng))) {
        *why = "context control: the engine would restore its state from an image that has none";
        return false;
    }
    for (k = 0; k < n; k++) {
        if (reg[k] == ENG_CTX_CONTROL)
            continue;
        if (inhibit && idx[k] >= MOCK_RING_CTX_DWORDS && !os->inhibit_loads_registers)
            continue;
        wr(os, eng->base + reg[k], image[idx[k]]);
    }
    /*
     * The engine state proper, which the driver's register list does not describe: the hardware keeps it in the
     * image in its own layout. The model's is its mark, and the general-purpose registers after it.
     */
    if (!inhibit || os->inhibit_loads_registers)
        for (k = 0; k < (ENG_GPR_END - ENG_GPR0) / 4; k++)
            wr(os, eng->base + ENG_GPR0 + 4 * (u32)k, image[MOCK_STATE_DWORD + 1 + k]);
    if (eng->index == MOCK_BCS && (!inhibit || os->inhibit_loads_registers) && !os->bcs_ctx_reg_not_restored &&
        image[MOCK_BCS_CTXREG_DWORD] == 0x11000001u && image[MOCK_BCS_CTXREG_DWORD + 1] == eng->base + ENG_BLIT_CCTL)
        wr(os, eng->base + ENG_BLIT_CCTL, image[MOCK_BCS_CTXREG_DWORD + 2]);
    if (eng->index == MOCK_RCS) {
        u32 blk[1 + 2 * MOCK_CTX_REGS], page[1024], pos;

        /* the render pipeline's context registers, from the list the engine saved them in */
        if ((!inhibit || os->inhibit_loads_registers) && !os->ctx_regs_not_restored &&
            ggtt_copy(os, lrca + MOCK_CTXREG_OFFSET, blk, sizeof(blk), false) &&
            blk[0] == (0x11000000u | (2 * MOCK_CTX_REGS - 1)))
            for (k = 0; k < MOCK_CTX_REGS; k++)
                if (is_render_ctx_reg(blk[1 + 2 * k]))
                    wr(os, blk[1 + 2 * k], is_masked_reg(blk[1 + 2 * k]) ? blk[2 + 2 * k] & 0xffff : blk[2 + 2 * k]);
        /*
         * The state instructions: what the image holds is the context's. An image that holds none resets nothing:
         * the context goes on with what the one before it left in the pipeline.
         */
        os->svg_n = 0;
        if (!inhibit && ggtt_copy(os, lrca + MOCK_SVG_OFFSET, page, sizeof(page), false))
            for (pos = 0; pos < 1024 && page[pos]; ) {
                const u32 len = ((page[pos] >> 27) & 3) == 1 ? 1 : (page[pos] & 0xff) + 2;

                svg_note(os, page[pos], len);
                pos += len;
            }
    }
    if (inhibit)
        os->ctx_restores_inhibited++;
    else
        os->ctx_restores++;
    eng->restored = !inhibit;
    return true;
}

/*
 * The engine writes a context's state into its image: where the ring got to, the context control (which from now
 * on says "restore"), and the engine state. The ring's tail, start and size and the page tables are the driver's
 * to write and are left alone.
 */
static void ctx_save(struct xe_os *os, struct mock_engine *eng, u64 lrca)
{
    u32 image[MOCK_IMAGE_DWORDS], idx[MOCK_IMAGE_SLOTS], reg[MOCK_IMAGE_SLOTS];
    const char *why = NULL;
    int n, k;

    if (!ggtt_copy(os, lrca + 0x1000, image, sizeof(image), false))
        return;
    n = image_slots(image, eng->base, idx, reg, &why);
    for (k = 0; k < n; k++) {
        if (reg[k] == ENG_CTX_CONTROL) {
            u32 v = rd(os, eng->base + ENG_CTX_CONTROL) & 0xffff;

            if (!os->ctx_save_keeps_inhibit)
                v &= ~CTX_CTRL_ENGINE_CTX_RESTORE_INHIBIT;
            image[idx[k]] = 0xffff0000u | v;
        } else if (reg[k] == ENG_RING_HEAD || idx[k] >= MOCK_RING_CTX_DWORDS) {
            image[idx[k]] = rd(os, eng->base + reg[k]);
        }
    }
    image[MOCK_STATE_DWORD] = MOCK_STATE_MAGIC | eng_state_mark(eng);
    for (k = 0; k < (ENG_GPR_END - ENG_GPR0) / 4; k++)
        image[MOCK_STATE_DWORD + 1 + k] = rd(os, eng->base + ENG_GPR0 + 4 * (u32)k);
    if (os->ctx_save_garbles && eng->restored)
        image[1] = 0xdeadbeef;
    if (eng->index == MOCK_BCS && !os->bcs_ctx_reg_not_saved) {
        /* the copy engine's own context register beyond the ring context: the cache setting of its blits */
        image[MOCK_BCS_CTXREG_DWORD] = 0x11000001u;
        image[MOCK_BCS_CTXREG_DWORD + 1] = eng->base + ENG_BLIT_CCTL;
        image[MOCK_BCS_CTXREG_DWORD + 2] = rd(os, eng->base + ENG_BLIT_CCTL);
    }
    ggtt_copy(os, lrca + 0x1000, image, sizeof(image), true);
    if (eng->index == MOCK_RCS) {
        u32 blk[1 + 2 * MOCK_CTX_REGS], page[1024], pos = 0;

        /* the render pipeline's context registers, as a register load of the engine's own making */
        memset(blk, 0, sizeof(blk));
        if (!os->ctx_regs_not_saved) {
            blk[0] = 0x11000000u | (2 * MOCK_CTX_REGS - 1);
            for (k = 0; k < MOCK_CTX_REGS; k++) {
                blk[1 + 2 * k] = mock_ctx_regs[k];
                blk[2 + 2 * k] = is_masked_reg(mock_ctx_regs[k]) ? 0xffff0000u | (rd(os, mock_ctx_regs[k]) & 0xffff)
                                                                 : rd(os, mock_ctx_regs[k]);
            }
        }
        ggtt_copy(os, lrca + MOCK_CTXREG_OFFSET, blk, sizeof(blk), true);
        /* the state instructions this context emitted, each with its settings; zeroes where it emitted none */
        memset(page, 0, sizeof(page));
        for (k = 0; k < os->svg_n && !os->svg_not_saved && pos + os->svg_len[k] <= 1024; k++) {
            page[pos] = os->svg[k];
            pos += os->svg_len[k];
        }
        ggtt_copy(os, lrca + MOCK_SVG_OFFSET, page, sizeof(page), true);
    }
    os->ctx_saves++;
    /* the hardware keeps notes of its own in a context's status page */
    {
        u32 stamp = 0xc5b00000u | ((u32)os->ctx_saves & 0xfffff);

        ggtt_copy(os, lrca + 16 * 4, &stamp, 4, true);
    }
}

/* The ring is done: the context is saved (its image says the ring is empty) and leaves the engine. */
static void engine_finish(struct xe_os *os, struct mock_engine *eng)
{
    struct mock_run *e = &eng->run;

    wr(os, eng->base + ENG_RING_HEAD, e->tail);
    if (os->ctx_saved_only_on_switch) {
        /* nothing else wants the engine: the context stays loaded, and its image is as it was */
        eng->loaded = true;
        eng->loaded_lrca = e->as.lrca;
    } else {
        ctx_save(os, eng, e->as.lrca);
        eng->loaded = false;
    }
    if (os->ccs_pending) {
        os->ccs_unflushed++;        /* metadata was written and the job did not flush it */
        os->ccs_pending = false;
    }
    e->active = false;
}

/* Is the engine one this card has? The render and the copy engine always; a video engine if its fuse leaves it. */
static bool eng_present(struct xe_os *os, const struct mock_engine *eng)
{
    const u32 media = rd(os, 0x9140);                       /* bit set: present. 7:0 decoders, 19:16 enhancers */

    if (eng->index >= MOCK_VCS(0) && eng->index < MOCK_VECS(0))
        return (media >> (eng->index - MOCK_VCS(0))) & 1;
    if (eng->index >= MOCK_VECS(0) && eng->index <= MOCK_VECS(3))
        return (media >> (16 + eng->index - MOCK_VECS(0))) & 1;
    return true;
}

/*
 * The engine a context of this class, allowed on these instances, runs on: the first engine of the class, counted
 * among those the card has, that the context's mask names. NULL when there is none.
 */
static struct mock_engine *engine_for(struct xe_os *os, const struct mock_ctx *ctx)
{
    unsigned int i, logical = 0;

    for (i = 0; i < MOCK_ENGINES; i++) {
        if (os->eng[i].guc_class != ctx->guc_class || !eng_present(os, &os->eng[i]))
            continue;
        if (ctx->submit_mask & (1u << logical))
            return &os->eng[i];
        logical++;
    }
    return NULL;
}

/*
 * The GuC puts a context on the engine of its class. The engine restores it by executing the "load register"
 * commands of its image, then runs its ring from head to tail and saves the new head back; a batch that waits for
 * the host leaves the context on the engine (RUN_OK, and engine_resume carries on). RUN_NOTHING: the engine never
 * started on it (it hangs, as far as the host can tell). RUN_FAULT: a page fault. RUN_ERROR: a bad command.
 */
enum { RUN_OK = 0, RUN_NOTHING, RUN_FAULT, RUN_ERROR };

static int engine_run_context(struct xe_os *os, struct mock_engine *eng, u32 id, const char **why)
{
    const struct mock_ctx *ctx = &os->ctx[id];
    struct mock_run *e = &eng->run;
    bool fault = false;
    const u64 lrca = ctx->desc & 0xfffff000ull;
    struct mock_cs_stream ring = { .ring = true, .ggtt = true };
    u32 head, tail, ctl;

    if (os->engine_hang || (os->bcs_hang && eng->guc_class == GUC_BLITTER_CLASS) ||
        (os->rcs_hang && eng->guc_class == GUC_RENDER_CLASS) ||
        (os->media_hang && eng->index >= MOCK_VCS(0) && eng->index <= MOCK_VECS(3) &&
         (!os->media_hang_engine || os->media_hang_engine == eng->index))) {
        *why = "forced by the test";
        return RUN_NOTHING;
    }
    /* the engine as the driver left it */
    if (!(rd(os, eng->base + ENG_MODE) & GFX_DISABLE_LEGACY_MODE)) {
        *why = "the engine is not in execlist mode";
        return RUN_NOTHING;
    }
    if (rd(os, eng->base + ENG_MI_MODE) & STOP_RING) {
        *why = "the engine's ring is stopped";
        return RUN_NOTHING;
    }
    if (!ggtt_deref(os, rd(os, eng->base + ENG_HWS_PGA))) {
        *why = "the engine has no status page";
        return RUN_NOTHING;
    }

    if (eng->loaded && eng->loaded_lrca == lrca) {
        /* the context is still loaded: only the ring's new end is taken from the image */
        u32 new_tail = 0;

        if (!ggtt_copy(os, lrca + 0x1000 + 7 * 4, &new_tail, 4, false)) {
            *why = "the context image is not mapped";
            return RUN_NOTHING;
        }
        wr(os, eng->base + ENG_RING_TAIL, new_tail);
        os->ctx_lite_restores++;
    } else {
        if (eng->loaded)
            ctx_save(os, eng, eng->loaded_lrca);        /* the one that was idle on the engine makes room */
        eng->loaded = false;
        if (!ctx_restore(os, eng, lrca, why))
            return RUN_NOTHING;
    }

    ctl = rd(os, eng->base + ENG_RING_CTL);
    ring.base = rd(os, eng->base + ENG_RING_START);
    ring.size = (ctl & 0x001ff000) + 0x1000;
    head = rd(os, eng->base + ENG_RING_HEAD) & 0x1ffffc;
    tail = rd(os, eng->base + ENG_RING_TAIL) & 0x1ffff8;
    if (!(ctl & 1) || (ring.size & (ring.size - 1)) || head >= ring.size || tail >= ring.size ||
        !ggtt_deref(os, ring.base) || !ggtt_deref(os, ring.base + ring.size - 4)) {
        *why = "the context's ring registers do not describe a mapped ring";
        return RUN_NOTHING;
    }
    ring.pos = head;
    ring.left = (tail - head) & (ring.size - 1);

    memset(e, 0, sizeof(*e));
    e->active = true;
    e->ctx_id = id;
    e->as.lrca = lrca;
    e->as.ppgtt = (ctx->desc >> 8) & 1;
    e->as.pml4 = rd(os, eng->base + ENG_PDP0_LDW) | ((u64)rd(os, eng->base + ENG_PDP0_UDW) << 32);
    e->stack[0] = ring;
    e->tail = tail;
    os->contexts_run++;
    eng->contexts_run++;

    switch (engine_exec(os, eng, why, &fault)) {
    case CS_DONE:
        engine_finish(os, eng);
        return RUN_OK;
    case CS_BLOCKED:
    case CS_HUNG:
        return RUN_OK;
    default:
        e->active = false;
        os->ccs_pending = false;
        return fault ? RUN_FAULT : RUN_ERROR;
    }
}

/* --- the GuC's side of the buffer channel -------------------------------------------------------------------- */

#define HXG_ORIGIN_GUC      (1u << 31)
#define HXG_TYPE(x)         ((u32)(x) << 28)

/* The channel is dead: the GuC flags the ring it could not make sense of and stops listening. */
static void ct_break(struct xe_os *os, u32 status, const char *why)
{
    if (os->h2g.desc)
        ggtt_copy(os, os->h2g.desc + 8, &status, 4, true);
    os->ct_broken = true;
    if (!os->ct_fail_reason)
        os->ct_fail_reason = why;
}

/* Appends one message (hxg[0..n-1] under a CTB header carrying fence) to the G2H ring. */
static void g2h_put(struct xe_os *os, u32 fence, u32 *hxg, u32 n)
{
    const u32 size = os->g2h.size / 4;
    struct guc_ct_buffer_desc d;
    u32 hdr = (fence << 16) | n, space, i, tail;

    if (os->ct_drop_replies || !os->ct_enabled)
        return;
    if (!ggtt_copy(os, os->g2h.desc, &d, sizeof(d), false))
        return ct_break(os, GUC_CTB_STATUS_MISMATCH, "G2H descriptor is no longer mapped");
    if (d.tail != os->g2h_tail || d.head >= size)
        return ct_break(os, GUC_CTB_STATUS_MISMATCH, "the host changed the G2H tail, or its head is out of range");
    space = (d.head - os->g2h_tail - 1) & (size - 1);
    if (n + 1 > space) {
        d.status = GUC_CTB_STATUS_OVERFLOW;
        ggtt_copy(os, os->g2h.desc + 8, &d.status, 4, true);
        os->ct_broken = true;
        if (!os->ct_fail_reason)
            os->ct_fail_reason = "G2H ring is full: the host is not consuming it (or not updating its head)";
        return;
    }
    if (os->ct_corrupt_g2h) {
        hxg[0] &= ~HXG_ORIGIN_GUC;
        os->ct_corrupt_g2h = false;
    }
    tail = os->g2h_tail;
    ggtt_copy(os, os->g2h.base + tail * 4ull, &hdr, 4, true);
    tail = (tail + 1) % size;
    for (i = 0; i < n; i++) {
        ggtt_copy(os, os->g2h.base + tail * 4ull, &hxg[i], 4, true);
        tail = (tail + 1) % size;
    }
    if (tail < os->g2h_tail)
        os->ct_g2h_wraps++;
    os->g2h_tail = tail;
    ggtt_copy(os, os->g2h.desc + 4, &tail, 4, true);
    os->ct_g2h_msgs++;
    /* "I wrote you a message" */
    if (!os->irq_guc_silent)
        irq_raise(os, MOCK_IRQ_GUC, GUC_INTR_GUC2HOST);
}

static void g2h_event(struct xe_os *os, u32 action, u32 a, u32 b, u32 n)
{
    u32 hxg[3] = { HXG_ORIGIN_GUC | HXG_TYPE(GUC_HXG_TYPE_EVENT) | action, a, b };

    g2h_put(os, 0, hxg, 1 + n);
}

static void g2h_failure(struct xe_os *os, u32 fence, u32 error, const char *why)
{
    u32 hxg[1] = { HXG_ORIGIN_GUC | HXG_TYPE(GUC_HXG_TYPE_RESPONSE_FAILURE) | (0x7u << 16) | error };

    os->ct_refusals++;
    if (os->verbose)
        printf("      ~ GuC refuses: %s\n", why);
    g2h_put(os, fence, hxg, 1);
}

/*
 * The GuC resets an engine (a context on it would not yield). The engine loses what its registers held: all of its
 * own range, the whitelist slots among them, and for the render engine the state of the render pipeline. Before
 * the reset the GuC reads the registers on the list it was given for the engine, and afterwards it writes them
 * back: what is not on the list stays lost.
 */
static int mcr_kind(u32 off);
static bool mcr_terminated_at(struct xe_os *os, u32 off, u32 group, u32 instance);

static void engine_reset(struct xe_os *os, struct mock_engine *eng)
{
    static const struct { u32 first, last; } render_state[] = {
        { 0x5200, 0x7fff }, { 0x8300, 0x84ff }, { 0xe000, 0xe6ff }, { 0x14800, 0x14807 },
    };
    const int n = os->regset_n[eng->index];
    u32 saved[MOCK_REGSET_MAX], slots[12], off;
    unsigned int r;
    int k;

    os->engine_resets++;
    for (k = 0; k < n; k++) {
        const u32 reg = os->regset[eng->index][k], flags = os->regset_flags[eng->index][k];

        saved[k] = rd(os, reg);
        /*
         * A replicated register: the GuC has no steering of its own and reads the copy its list names, or copy
         * 0/0 when the list names none. From a copy that does not exist it reads zero, and zero is what it then
         * writes back.
         */
        if (mcr_kind(reg) &&
            mcr_terminated_at(os, reg, (flags & 2) ? (flags >> 12) & 0xf : 0, (flags & 2) ? (flags >> 20) & 0xf : 0))
            saved[k] = 0;
    }
    for (k = 0; k < 12; k++)
        slots[k] = rd(os, eng->base + 0x4d0 + 4 * (u32)k);

    for (off = eng->base; off < eng->base + 0x1000; off += 4)
        wr(os, off, 0);
    wr(os, eng->base + ENG_MI_MODE, 1u << 9);               /* idle */
    if (os->reset_keeps_nonpriv)
        for (k = 0; k < 12; k++)
            wr(os, eng->base + 0x4d0 + 4 * (u32)k, slots[k]);
    if (eng->index == MOCK_RCS) {
        for (r = 0; r < ARRAY_SIZE(render_state); r++)
            for (off = render_state[r].first; off <= render_state[r].last; off += 4)
                wr(os, off, 0);
        for (k = 0; k < MOCK_CTX_REGS; k++)
            wr(os, mock_ctx_regs[k], 0);
        os->svg_n = 0;
        if (os->reset_clears_mocs)
            for (k = 0; k < 32; k++)
                wr(os, 0xb020 + 4 * (u32)k, 0);
    }
    if (!os->reset_restores_nothing) {
        for (k = 0; k < n; k++)
            if (os->regset[eng->index][k] != os->reset_loses_reg)
                wr(os, os->regset[eng->index][k], saved[k]);
        os->regset_restored += n;
    }
}

void mock_engine_reset(struct xe_os *os, unsigned int engine)
{
    if (engine < MOCK_ENGINES)
        engine_reset(os, &os->eng[engine]);
}

/* What the GuC tells the host when a context did not run to its end. */
static void guc_run_outcome(struct xe_os *os, u32 id, int outcome, const char *why)
{
    if (outcome == RUN_OK)
        return;
    os->exec_fail_reason = why;
    if (os->verbose)
        printf("      ~ engine: %s\n", why);
    /* a page fault, or that it had to reset the engine; a hung engine says nothing */
    if (outcome == RUN_FAULT)
        g2h_event(os, XE_GUC_ACTION_NOTIFY_MEMORY_CAT_ERROR, id, 0, 1);
    else if (outcome == RUN_ERROR)
        g2h_event(os, XE_GUC_ACTION_CONTEXT_RESET_NOTIFICATION, id, 0, 1);
}

/* The context on the engine got more work while it was there: it runs on to the ring's new end. */
static void engine_extend(struct xe_os *os, struct mock_run *e)
{
    struct mock_cs_stream *ring = &e->stack[0];
    u32 tail = 0;

    if (!ggtt_copy(os, e->as.lrca + 0x1000 + 7 * 4, &tail, 4, false))
        return;
    tail &= 0x1ffff8;
    if (tail >= ring->size)
        return;
    e->tail = tail;
    ring->left = (tail - ring->pos) & (ring->size - 1);
}

/*
 * Another context wants the engine and the one on it is getting nowhere. One that waits for the host is taken off
 * and keeps its place for later. One whose batch never ends cannot be taken off, whether or not it switched
 * arbitration off (on the A750 a batch that jumps to itself is not preempted): the GuC resets the engine under
 * it and says so.
 */
static void engine_preempt(struct xe_os *os, struct mock_engine *eng)
{
    struct mock_run *e = &eng->run;
    const u32 id = e->ctx_id;

    if (e->hung) {
        engine_reset(os, eng);
        e->active = false;
        eng->loaded = false;
        g2h_event(os, XE_GUC_ACTION_CONTEXT_RESET_NOTIFICATION, id, 0, 1);
        return;
    }
    ctx_save(os, eng, e->as.lrca);
    os->ctx[id].saved = *e;
    os->ctx[id].has_saved = true;
    e->active = false;
    eng->loaded = false;
    eng->rr = id;
    os->preemptions++;
}

/* The engine is free: the contexts that were taken off it get their turns, one after the other. */
static void engine_schedule(struct xe_os *os, struct mock_engine *eng)
{
    while (!eng->run.active && os->guc_running) {
        const char *why = NULL;
        bool fault = false;
        u32 k, id = MOCK_MAX_CTX;

        for (k = 1; k <= MOCK_MAX_CTX && id == MOCK_MAX_CTX; k++) {
            const u32 c = (eng->rr + k) % MOCK_MAX_CTX;

            if (os->ctx[c].has_saved && os->ctx[c].registered && os->ctx[c].enabled && engine_for(os, &os->ctx[c]) == eng)
                id = c;
        }
        if (id == MOCK_MAX_CTX)
            return;
        eng->rr = id;
        os->ctx[id].has_saved = false;
        if (eng->loaded)
            ctx_save(os, eng, eng->loaded_lrca);
        eng->loaded = false;
        if (!ctx_restore(os, eng, os->ctx[id].saved.as.lrca, &why)) {
            guc_run_outcome(os, id, RUN_NOTHING, why);
            continue;
        }
        eng->run = os->ctx[id].saved;
        engine_extend(os, &eng->run);
        switch (engine_exec(os, eng, &why, &fault)) {
        case CS_DONE:
            engine_finish(os, eng);
            break;
        case CS_BLOCKED:
        case CS_HUNG:
            return;
        default:
            eng->run.active = false;
            os->ccs_pending = false;
            guc_run_outcome(os, id, fault ? RUN_FAULT : RUN_ERROR, why);
        }
    }
}

static void guc_run(struct xe_os *os, u32 id)
{
    struct mock_engine *eng = engine_for(os, &os->ctx[id]);
    const char *why = NULL;

    if (!eng) {
        /* an engine the model does not have: nothing ever runs, as with an engine that hangs */
        guc_run_outcome(os, id, RUN_NOTHING, "the model has only the render engine and the copy engine");
        return;
    }
    if (eng->run.active && eng->run.ctx_id == id) {
        /* more work for the context that has the engine */
        os->submits_while_running++;
        engine_extend(os, &eng->run);
        return;
    }
    if (os->ctx[id].has_saved)
        return;                     /* it waits its turn, and will find the new work when it gets it */
    if (eng->run.active)
        engine_preempt(os, eng);
    guc_run_outcome(os, id, engine_run_context(os, eng, id, &why), why);
    engine_schedule(os, eng);
}

/* Is another context waiting for this engine? */
static bool engine_contended(struct xe_os *os, const struct mock_engine *eng)
{
    u32 c;

    for (c = 0; c < MOCK_MAX_CTX; c++)
        if (os->ctx[c].has_saved && os->ctx[c].enabled && engine_for(os, &os->ctx[c]) == eng)
            return true;
    return false;
}

/* Time passed on the host: a batch that was waiting for it may be able to go on, and the others get their turns. */
static void engine_resume(struct xe_os *os)
{
    unsigned int k;

    for (k = 0; k < MOCK_ENGINES; k++) {
        struct mock_engine *eng = &os->eng[k];
        struct mock_run *e = &eng->run;
        const char *why = NULL;
        bool fault = false;

        if (!os->guc_running)
            continue;
        if (!e->active) {
            engine_schedule(os, eng);
            continue;
        }
        switch (engine_exec(os, eng, &why, &fault)) {
        case CS_BLOCKED:
        case CS_HUNG:
            /* its time slice is over if somebody else wants the engine */
            if (engine_contended(os, eng)) {
                engine_preempt(os, eng);
                engine_schedule(os, eng);
            }
            break;
        case CS_DONE:
            engine_finish(os, eng);
            engine_schedule(os, eng);
            break;
        default:
            e->active = false;
            os->ccs_pending = false;
            guc_run_outcome(os, e->ctx_id, fault ? RUN_FAULT : RUN_ERROR, why);
            engine_schedule(os, eng);
        }
    }
}

/* One host-to-GuC message. hxg[0] is the HXG header, len counts it. */
static void guc_ct_dispatch(struct xe_os *os, u32 fence, const u32 *hxg, u32 len)
{
    const u32 type = FIELD_GET(GUC_HXG_MSG_0_TYPE, hxg[0]);
    const u32 action = FIELD_GET(GUC_HXG_REQUEST_MSG_0_ACTION, hxg[0]);
    const bool wants_reply = type == GUC_HXG_TYPE_REQUEST;
    u32 ok[1] = { HXG_ORIGIN_GUC | HXG_TYPE(GUC_HXG_TYPE_RESPONSE_SUCCESS) };
    u32 id;

    if ((hxg[0] & HXG_ORIGIN_GUC) || (type != GUC_HXG_TYPE_REQUEST && type != GUC_HXG_TYPE_FAST_REQUEST))
        return ct_break(os, GUC_CTB_STATUS_MISMATCH, "H2G message is neither a request nor a fast request from the host");
    if (wants_reply && os->ct_retry_once) {
        u32 retry[1] = { HXG_ORIGIN_GUC | HXG_TYPE(GUC_HXG_TYPE_NO_RESPONSE_RETRY) | 0x1 };

        os->ct_retry_once = false;
        g2h_put(os, fence, retry, 1);
        return;
    }

    switch (action) {
    case XE_GUC_ACTION_TLB_INVALIDATION:
        if (len < 3)
            return g2h_failure(os, fence, 0x30, "TLB invalidation of a wrong length");
        if ((hxg[2] & 0xff) == XE_GUC_TLB_INVAL_PAGE_SELECTIVE) {
            /* part of an address space: ASID, start, and log2 of the length in 4 KiB pages */
            u64 start, length;

            if (len != 7)
                return g2h_failure(os, fence, 0x30, "range invalidation of a wrong length");
            if (hxg[3])
                return g2h_failure(os, fence, 0x32, "range invalidation with an ASID: this card has none");
            if (hxg[6] > 36)
                return g2h_failure(os, fence, 0x33, "range invalidation longer than the address space");
            start = hxg[4] | ((u64)hxg[5] << 32);
            length = 0x1000ull << hxg[6];
            /* a start that is a multiple of the length, and nothing between 2 MiB and 16 MiB */
            if ((start & (length - 1)) || (length >= SZ_2M && length < SZ_16M))
                return g2h_failure(os, fence, 0x34, "range invalidation the hardware cannot express");
            os->ct_range_invalidations++;
            os->last_inval_start = start;
            os->last_inval_length = length;
            if (!os->guc_ignore_range_inval)
                tlb_flush_range(os, start, length);
            if (wants_reply)
                g2h_put(os, fence, ok, 1);
            if (!os->guc_drop_range_inval)
                g2h_event(os, XE_GUC_ACTION_TLB_INVALIDATION_DONE, hxg[1], 0, 1);
            return;
        }
        if (len != 3)
            return g2h_failure(os, fence, 0x30, "TLB invalidation of a wrong length");
        if ((hxg[2] & 0xff) != XE_GUC_TLB_INVAL_GUC && (hxg[2] & 0xff) != XE_GUC_TLB_INVAL_FULL)
            return g2h_failure(os, fence, 0x31, "TLB invalidation of a type the model does not know");
        os->ct_tlb_invalidations++;
        if ((hxg[2] & 0xff) == XE_GUC_TLB_INVAL_FULL)
            tlb_flush_all(os);
        if (wants_reply)
            g2h_put(os, fence, ok, 1);
        g2h_event(os, XE_GUC_ACTION_TLB_INVALIDATION_DONE, hxg[1], 0, 1);
        return;

    case XE_GUC_ACTION_REGISTER_CONTEXT: {
        u32 mask, n_logical;
        u64 desc;

        if (len != 12)
            return g2h_failure(os, fence, 0x30, "context registration of a wrong length");
        id = hxg[2];
        desc = hxg[10] | ((u64)hxg[11] << 32);
        if (!os->guc_full)
            return g2h_failure(os, fence, 0x32, "this GuC was started without engines: it cannot take contexts");
        if (os->guc_refuse_register)
            return g2h_failure(os, fence, 0x33, "forced by the test");
        if (id >= MOCK_MAX_CTX || os->ctx[id].registered)
            return g2h_failure(os, fence, 0x34, "context ID out of range or already registered");
        if (hxg[1] != CONTEXT_REGISTRATION_FLAG_KMD || hxg[5] || hxg[6] || hxg[7] || hxg[8] || hxg[9])
            return g2h_failure(os, fence, 0x35, "registration flags or work-queue fields are wrong for a single context");
        if (hxg[3] >= GUC_MAX_ENGINE_CLASSES || !os->guc_engine_masks[hxg[3]])
            return g2h_failure(os, fence, 0x36, "registration for an engine class the ADS did not enable");
        mask = os->guc_engine_masks[hxg[3]];
        n_logical = (u32)__builtin_popcount(mask);
        if (!hxg[4] || (hxg[4] >> n_logical))
            return g2h_failure(os, fence, 0x37, "submit mask names no engine, or one that does not exist");
        if (!(desc & 1) || ((desc >> 3) & 3) != 3 || (desc >> 32) || !ggtt_deref(os, desc & 0xfffff000ull) ||
            !ggtt_deref(os, (desc & 0xfffff000ull) + 0x1000))
            return g2h_failure(os, fence, 0x38, "context descriptor is not valid, or its image is not mapped");
        os->ctx[id].registered = true;
        os->ctx[id].enabled = false;
        os->ctx[id].guc_class = hxg[3];
        os->ctx[id].submit_mask = hxg[4];
        os->ctx[id].desc = desc;
        os->ctx[id].policies = 0;
        os->contexts_registered++;
        break;
    }

    case XE_GUC_ACTION_HOST2GUC_UPDATE_CONTEXT_POLICIES: {
        u32 i;

        if (len < 2 || ((len - 2) & 1))
            return g2h_failure(os, fence, 0x30, "policy update of a wrong length");
        id = hxg[1];
        if (id >= MOCK_MAX_CTX || !os->ctx[id].registered)
            return g2h_failure(os, fence, 0x40, "policy update for a context that is not registered");
        for (i = 2; i < len; i += 2)
            if ((hxg[i] >> 16) < 0x2001 || (hxg[i] >> 16) > 0x2005 || (hxg[i] & 0xffff) != 1)
                return g2h_failure(os, fence, 0x41, "policy update with an unknown key or length");
        for (i = 2; i < len; i += 2)
            if ((hxg[i] >> 16) == GUC_CONTEXT_POLICIES_KLV_ID_SLPM_GT_FREQUENCY) {
                os->ctx[id].freq_req = hxg[i + 1];
                os->ctx[id].freq_reqs++;
            }
        os->ctx[id].policies++;
        os->policy_updates++;
        break;
    }

    case XE_GUC_ACTION_SCHED_CONTEXT_MODE_SET:
        if (len != 3)
            return g2h_failure(os, fence, 0x30, "scheduling mode change of a wrong length");
        id = hxg[1];
        if (id >= MOCK_MAX_CTX || !os->ctx[id].registered)
            return g2h_failure(os, fence, 0x50, "scheduling enabled for a context that is not registered");
        if (hxg[2] > 1 || os->ctx[id].enabled == (hxg[2] == 1))
            return g2h_failure(os, fence, 0x51, "scheduling mode is already what was asked for, or not a mode");
        os->ctx[id].enabled = hxg[2] == 1;
        {
            struct mock_engine *eng = engine_for(os, &os->ctx[id]);

            if (!os->ctx[id].enabled) {
                os->ctx[id].has_saved = false;
                if (eng && eng->run.active && eng->run.ctx_id == id) {
                    /* taken off the engine, wherever it was; one whose batch never ends costs an engine reset */
                    const bool reset = eng->run.hung;

                    eng->run.active = false;
                    eng->loaded = false;
                    if (reset) {
                        engine_reset(os, eng);
                        g2h_event(os, XE_GUC_ACTION_CONTEXT_RESET_NOTIFICATION, id, 0, 1);
                    }
                }
            }
            if (wants_reply)
                g2h_put(os, fence, ok, 1);
            g2h_event(os, XE_GUC_ACTION_SCHED_CONTEXT_MODE_DONE, id, hxg[2], 2);
            if (os->ctx[id].enabled)
                guc_run(os, id);
            else if (eng)
                engine_schedule(os, eng);
        }
        return;

    case XE_GUC_ACTION_SCHED_CONTEXT:
        if (len != 2)
            return g2h_failure(os, fence, 0x30, "submission of a wrong length");
        id = hxg[1];
        if (id >= MOCK_MAX_CTX || !os->ctx[id].registered || !os->ctx[id].enabled)
            return g2h_failure(os, fence, 0x60, "submission for a context that is not registered and enabled");
        guc_run(os, id);
        break;

    case XE_GUC_ACTION_DEREGISTER_CONTEXT:
        if (len != 2)
            return g2h_failure(os, fence, 0x30, "deregistration of a wrong length");
        id = hxg[1];
        if (id >= MOCK_MAX_CTX || !os->ctx[id].registered || os->ctx[id].enabled)
            return g2h_failure(os, fence, 0x70, "deregistration of a context that is not registered, or still enabled");
        memset(&os->ctx[id], 0, sizeof(os->ctx[id]));
        os->contexts_deregistered++;
        if (wants_reply)
            g2h_put(os, fence, ok, 1);
        g2h_event(os, XE_GUC_ACTION_DEREGISTER_CONTEXT_DONE, id, 0, 1);
        return;

    case GUC_ACTION_HOST2GUC_PC_SLPC_REQUEST: {
        const u32 event = len > 1 ? (hxg[1] >> 8) & 0xff : ~0u, argc = len > 1 ? hxg[1] & 0xff : 0;
        const u32 rpn = ((rd(os, 0x145998) >> 16) & 0xff) * 50;

        if (len < 2 || len != 2 + argc)
            return g2h_failure(os, fence, 0x30, "frequency control request of a wrong length");
        if (!(os->guc_params[GUC_CTL_FEATURE] & GUC_CTL_ENABLE_SLPC))
            return g2h_failure(os, fence, 0x80, "frequency control was not announced when the GuC was started");
        if (os->slpc_refuse)
            return g2h_failure(os, fence, 0x81, "forced by the test");
        switch (event) {
        case SLPC_EVENT_RESET: {
            u32 size = 0, state;

            if (argc != 2 || hxg[3])
                return g2h_failure(os, fence, 0x82, "frequency control start with wrong arguments");
            if (!ggtt_copy(os, hxg[2], &size, 4, false) || size != 2 * 4096 || !ggtt_deref(os, (u64)hxg[2] + 4096))
                return g2h_failure(os, fence, 0x83, "the shared pages are not mapped, or do not give their size");
            os->slpc_shared = hxg[2];
            os->slpc_resets++;
            os->slpc_min = os->slpc_start_min ? os->slpc_start_min : rpn;
            os->slpc_max = os->slpc_start_max ? os->slpc_start_max : MOCK_SLPC_RPMAX;
            os->slpc_running = !os->slpc_never_runs && !os->slpc_start_us;
            os->slpc_running_at = os->slpc_never_runs || !os->slpc_start_us ? 0 : g_now_us + os->slpc_start_us;
            state = os->slpc_running ? SLPC_GLOBAL_STATE_RUNNING : SLPC_GLOBAL_STATE_INITIALIZING;
            ggtt_copy(os, os->slpc_shared + offsetof(struct slpc_shared_data, header.global_state), &state, 4, true);
            break;
        }
        case SLPC_EVENT_QUERY_TASK_STATE: {
            u32 v[2];

            if (argc != 2 || !os->slpc_running || hxg[2] != os->slpc_shared)
                return g2h_failure(os, fence, 0x84, "query of a frequency control that is not running, or of other pages");
            if (os->slpc_query_dead || (os->slpc_query_dead_after && os->slpc_queries >= os->slpc_query_dead_after))
                return;
            v[0] = SLPC_GTPERF_TASK_ENABLED;
            v[1] = (((os->slpc_max * 3 + 25) / 50) & 0xff) | ((((os->slpc_min * 3 + 25) / 50) & 0xff) << 8);
            ggtt_copy(os, os->slpc_shared + offsetof(struct slpc_shared_data, task_state_data), v, 8, true);
            os->slpc_queries++;
            break;
        }
        case SLPC_EVENT_PARAMETER_SET:
            if (argc != 2 || !os->slpc_running || hxg[2] >= SLPC_MAX_PARAM)
                return g2h_failure(os, fence, 0x85, "a parameter of a frequency control that is not running, or no parameter");
            if (!os->slpc_ignores_limits) {
                if (hxg[2] == SLPC_PARAM_GLOBAL_MIN_GT_UNSLICE_FREQ_MHZ)
                    os->slpc_min = hxg[3];
                if (hxg[2] == SLPC_PARAM_GLOBAL_MAX_GT_UNSLICE_FREQ_MHZ)
                    os->slpc_max = hxg[3];
            }
            if (hxg[2] == SLPC_PARAM_IGNORE_EFFICIENT_FREQUENCY)
                os->slpc_ignore_eff = hxg[3];
            if (hxg[2] == SLPC_PARAM_STRATEGIES)
                os->slpc_strategies = hxg[3];
            os->slpc_params++;
            break;
        case SLPC_EVENT_PARAMETER_UNSET:
            if (argc != 1 || !os->slpc_running || hxg[2] >= SLPC_MAX_PARAM)
                return g2h_failure(os, fence, 0x85, "a parameter of a frequency control that is not running, or no parameter");
            break;
        default:
            return g2h_failure(os, fence, 0x86, "a frequency control event the model does not know");
        }
        break;
    }

    case GUC_ACTION_HOST2GUC_SETUP_PC_GUCRC:
        if (len != 2 || hxg[1] > GUCRC_FIRMWARE_CONTROL)
            return g2h_failure(os, fence, 0x30, "RC6 control request of a wrong length or mode");
        os->gucrc = hxg[1] == GUCRC_FIRMWARE_CONTROL;
        os->gucrc_requests++;
        if (os->gucrc) {
            wr(os, RC_CONTROL.addr, 0x80040000);        /* the GuC switches RC6 on, its own way */
            wr(os, RC_STATE.addr, os->gucrc_rc_state);
        }
        break;

    default:
        return g2h_failure(os, fence, 0x10, "an action the model's GuC does not know");
    }
    if (wants_reply)
        g2h_put(os, fence, ok, 1);
}

/* The host raised the host-to-GuC interrupt with the buffer channel enabled: read everything new in the H2G ring. */
static void guc_ct_process(struct xe_os *os)
{
    const u32 size = os->h2g.size / 4;
    struct guc_ct_buffer_desc d;
    u32 msg[256], head, i;

    if (os->ct_broken)
        return;
    if (!ggtt_copy(os, os->h2g.desc, &d, sizeof(d), false))
        return ct_break(os, GUC_CTB_STATUS_MISMATCH, "H2G descriptor is no longer mapped");
    if (d.head != os->h2g_head)
        return ct_break(os, GUC_CTB_STATUS_MISMATCH, "the host changed the H2G head, which is the GuC's");
    if (d.tail >= size)
        return ct_break(os, GUC_CTB_STATUS_OVERFLOW, "H2G tail is beyond the ring");
    if (d.status)
        return;

    head = os->h2g_head;
    while (head != d.tail) {
        const u32 avail = (d.tail - head) & (size - 1);
        u32 hdr, len;

        ggtt_copy(os, os->h2g.base + head * 4ull, &hdr, 4, false);
        len = hdr & 0xff;
        if ((hdr >> 12) & 0xf)
            return ct_break(os, GUC_CTB_STATUS_MISMATCH, "H2G message of an unknown format");
        if (1 + len > avail)
            return ct_break(os, GUC_CTB_STATUS_UNDERFLOW, "H2G message is longer than what the tail says was written");
        if ((hdr >> 8) & 0xf)
            return ct_break(os, GUC_CTB_STATUS_MISMATCH, "H2G header has reserved bits set");
        for (i = 0; i < len; i++)
            ggtt_copy(os, os->h2g.base + ((head + 1 + i) % size) * 4ull, &msg[i], 4, false);
        if (head + 1 + len >= size)
            os->ct_h2g_wraps++;
        head = (head + 1 + len) % size;
        /* the GuC's head moves as it reads, before it acts */
        os->h2g_head = head;
        ggtt_copy(os, os->h2g.desc, &head, 4, true);
        if (!len)
            continue;               /* a bare header: padding the host writes before it wraps */
        os->ct_h2g_msgs++;
        guc_ct_dispatch(os, hdr >> 16, msg, len);
        if (os->ct_broken)
            return;
    }
}

/* Register-channel requests that set the buffer channel up. Returns the reply's first dword. */
static u32 guc_ct_mmio_request(struct xe_os *os, u32 action, u32 d1, u32 d2, u32 d3)
{
    const u32 ok = FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_GUC) |
                   FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_RESPONSE_SUCCESS);
    const u32 fail = FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_GUC) |
                     FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_RESPONSE_FAILURE);

    if (action == GUC_ACTION_HOST2GUC_SELF_CFG) {
        const u32 key = d1 >> 16, len = d1 & 0xffff;
        const u64 value = d2 | ((u64)d3 << 32);
        struct mock_ctb *ctb = key <= GUC_KLV_SELF_CFG_H2G_CTB_SIZE_KEY ? &os->h2g : &os->g2h;

        if (os->ct_enabled)
            return fail | 0x20;                         /* not while the channel is in use */
        switch (key) {
        case GUC_KLV_SELF_CFG_H2G_CTB_ADDR_KEY:
        case GUC_KLV_SELF_CFG_G2H_CTB_ADDR_KEY:
            if (len != 2)
                return fail | 0x21;
            ctb->base = value;
            ctb->have |= 1;
            return ok | 1;
        case GUC_KLV_SELF_CFG_H2G_CTB_DESCRIPTOR_ADDR_KEY:
        case GUC_KLV_SELF_CFG_G2H_CTB_DESCRIPTOR_ADDR_KEY:
            if (len != 2)
                return fail | 0x21;
            ctb->desc = value;
            ctb->have |= 2;
            return ok | 1;
        case GUC_KLV_SELF_CFG_H2G_CTB_SIZE_KEY:
        case GUC_KLV_SELF_CFG_G2H_CTB_SIZE_KEY:
            if (len != 1 || d3)
                return fail | 0x21;
            ctb->size = d2;
            ctb->have |= 4;
            return ok | 1;
        default:
            return ok | 0;                              /* a key this firmware does not know: none was parsed */
        }
    }

    /* GUC_ACTION_HOST2GUC_CONTROL_CTB */
    if (d1 == GUC_CTB_CONTROL_DISABLE) {
        os->ct_enabled = false;
        return ok;
    }
    if (d1 != GUC_CTB_CONTROL_ENABLE || os->ct_reject_control)
        return fail | 0x22;
    {
        const struct mock_ctb *ctbs[2] = { &os->h2g, &os->g2h };
        struct guc_ct_buffer_desc d;
        u32 i, k;

        for (i = 0; i < 2; i++) {
            const struct mock_ctb *c = ctbs[i];

            if (c->have != 7)
                return fail | 0x23;                     /* not fully described */
            if (!c->size || (c->size & 0xfff) || (c->size & (c->size - 1)) || (c->base & 0xfff) || (c->desc & 0x3f))
                return fail | 0x24;
            if (c->base >> 32 || c->desc >> 32 || c->base < SZ_4M || c->base + c->size > GUC_GGTT_TOP)
                return fail | 0x25;                     /* not where the GuC can reach */
            if (!ggtt_copy(os, c->desc, &d, sizeof(d), false))
                return fail | 0x26;
            if (d.head || d.tail || d.status)
                return fail | 0x27;                     /* a descriptor must start out empty */
            for (k = 0; k < ARRAY_SIZE(d.reserved); k++)
                if (d.reserved[k])
                    return fail | 0x27;
            for (k = 0; k < c->size; k += 0x1000)
                if (!ggtt_deref(os, c->base + k))
                    return fail | 0x28;
        }
        if (os->h2g.base < os->g2h.base + os->g2h.size && os->g2h.base < os->h2g.base + os->h2g.size)
            return fail | 0x29;                         /* the two rings overlap */
        if (os->h2g.desc == os->g2h.desc)
            return fail | 0x29;
    }
    os->ct_enabled = true;
    os->ct_broken = false;
    os->h2g_head = os->g2h_tail = 0;
    return ok;
}

/* A register-channel request, processed when the driver raises the host-to-GuC interrupt. */
static void guc_request(struct xe_os *os)
{
    const u32 req0 = rd(os, VF_SW_FLAG(0).addr);
    const u32 lo = rd(os, VF_SW_FLAG(1).addr), hi = rd(os, VF_SW_FLAG(2).addr), size = rd(os, VF_SW_FLAG(3).addr);
    const u32 ok = FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_GUC) |
                   FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_RESPONSE_SUCCESS);
    const u32 fail = FIELD_PREP(GUC_HXG_MSG_0_ORIGIN, GUC_HXG_ORIGIN_GUC) |
                     FIELD_PREP(GUC_HXG_MSG_0_TYPE, GUC_HXG_TYPE_RESPONSE_FAILURE);

    if (!os->guc_running)
        return;                 /* nobody is listening: the driver must time out */
    if (os->ct_enabled) {
        /* with the buffer channel on, the interrupt means "look at the H2G ring" */
        guc_ct_process(os);
        return;
    }
    os->guc_requests++;
    if (FIELD_GET(GUC_HXG_REQUEST_MSG_0_ACTION, req0) == GUC_ACTION_HOST2GUC_SELF_CFG ||
        FIELD_GET(GUC_HXG_REQUEST_MSG_0_ACTION, req0) == GUC_ACTION_HOST2GUC_CONTROL_CTB) {
        wr(os, VF_SW_FLAG(0).addr,
           guc_ct_mmio_request(os, FIELD_GET(GUC_HXG_REQUEST_MSG_0_ACTION, req0), lo, hi, size));
        return;
    }
    if (FIELD_GET(GUC_HXG_REQUEST_MSG_0_ACTION, req0) != XE_GUC_ACTION_GET_HWCONFIG) {
        wr(os, VF_SW_FLAG(0).addr, fail | 0x30);
        return;
    }
    if (!lo && !hi && !size) {
        wr(os, VF_SW_FLAG(0).addr, ok | os->hwconfig_size);
        return;
    }
    if (hi || size < os->hwconfig_size || os->hwconfig_drop_copy ||
        !ggtt_copy(os, lo, os->hwconfig, os->hwconfig_size, true)) {
        if (os->hwconfig_drop_copy)
            wr(os, VF_SW_FLAG(0).addr, ok | os->hwconfig_size);     /* claims success, writes nothing */
        else
            wr(os, VF_SW_FLAG(0).addr, fail | 0x31);
        return;
    }
    wr(os, VF_SW_FLAG(0).addr, ok | os->hwconfig_size);
}

static bool gt_awake(struct xe_os *os)
{
    return (rd(os, FORCEWAKE_ACK_GT.addr) & 1) != 0;
}

static bool render_awake(struct xe_os *os)
{
    return (rd(os, FORCEWAKE_ACK_RENDER.addr) & 1) != 0;
}

/* Registers in the render power well (the render and compute engines, and their state). */
static bool in_render_well(u32 off)
{
    return (off >= 0x2000 && off <= 0x26ff) || (off >= 0x2800 && off <= 0x2aff) ||
           (off >= 0x5200 && off <= 0x7fff) || (off >= 0x8140 && off <= 0x815f) ||
           (off >= 0x8300 && off <= 0x84ff) || (off >= 0xde80 && off <= 0xe8ff) ||
           (off >= 0x14800 && off <= 0x14fff) || (off >= 0x1a000 && off <= 0x1ffff) ||
           (off >= 0x26000 && off <= 0x27fff);
}

/* Registers in the GT power well: garbage (here: zero, and writes dropped) while it sleeps. */
static bool in_gt_well(u32 off)
{
    return off >= 0x2000 && off < 0x40000 && !in_render_well(off);
}

/*
 * The media engines' wells: one per video decoder and per video enhancer. Returns the well's acknowledge register,
 * or 0 for a register that is in none of them.
 */
static u32 media_well_ack(u32 off)
{
    static const u32 vdbox[8] = { 0x1c0000, 0x1c4000, 0x1d0000, 0x1d4000, 0x1e0000, 0x1e4000, 0x1f0000, 0x1f4000 };
    static const u32 vebox[4] = { 0x1c8000, 0x1d8000, 0x1e8000, 0x1f8000 };
    unsigned int k;

    for (k = 0; k < 8; k++)
        if (off >= vdbox[k] && off < vdbox[k] + 0x4000)
            return 0xd50 + 4 * k;
    for (k = 0; k < 4; k++)
        if (off >= vebox[k] && off < vebox[k] + 0x4000)
            return 0xd70 + 4 * k;
    return 0;
}

static bool well_asleep(struct xe_os *os, u32 off)
{
    const u32 media = media_well_ack(off);

    return (in_gt_well(off) && !gt_awake(os)) || (in_render_well(off) && !render_awake(os)) ||
           (media && !(rd(os, media) & 1));
}

/* One of the two registers of an engine's timestamp? */
static bool is_engine_timestamp(struct xe_os *os, u32 offset)
{
    unsigned int k;

    for (k = 0; k < MOCK_ENGINES; k++)
        if (offset == os->eng[k].base + 0x358 || offset == os->eng[k].base + 0x35c)
            return true;
    return false;
}

/* The frequency the GT runs at, as GT_PERF_STATUS gives it (bits 19:11, in units of 50/3 MHz). */
static u32 mock_perf_status(struct xe_os *os)
{
    const u32 rp0 = (rd(os, 0x145998) & 0xff) * 50;
    unsigned int k;
    bool busy = false;
    u32 mhz;

    if (os->freq_reads_zero || !gt_awake(os))
        return 0;                                       /* a GT that is asleep runs at no frequency */
    for (k = 0; k < MOCK_ENGINES; k++)
        busy |= os->eng[k].run.active;
    if (os->slpc_running)
        mhz = busy ? os->slpc_max : os->slpc_min;       /* the GuC chooses, between its limits */
    else
        mhz = ((rd(os, 0xa008) >> 23) * 50 + 1) / 3;    /* what the driver last asked for (RPNSWREQ) */
    if (mhz > rp0)
        mhz = rp0;                                      /* the card cannot do more */
    if (os->freq_force_mhz)
        mhz = os->freq_force_mhz;
    if (busy && os->freq_busy_force_mhz)
        mhz = os->freq_busy_force_mhz;
    return (((mhz * 3 + 25) / 50) & 0x1ff) << 11;
}

/* Registers whose upper half selects which of the lower bits a write changes. */
static bool is_masked_reg(u32 off)
{
    switch (off) {
    case 0x209c:    /* RING_MI_MODE (render) */
    case 0x20c4:    /* RING_CMD_CCTL */
    case 0x20ec:    /* CS_DEBUG_MODE1 */
    case 0x2244:    /* RING_CONTEXT_CONTROL */
    case 0x229c:    /* RING_MODE */
    case 0x2209c:   /* the same four of the copy engine */
    case 0x220c4:
    case 0x22244:
    case 0x2229c:
    case 0x6208:    /* CHICKEN_RASTER_2 */
    case 0x7004:    /* CACHE_MODE_1 */
    case 0x703c:    /* XEHP_PSS_MODE2 */
    case 0x7044:    /* XEHP_PSS_CHICKEN */
    case 0x731c:    /* XEHP_SLICE_COMMON_ECO_CHICKEN1 */
    case 0x83a4:    /* VF_PREEMPTION */
    case 0x83b4:    /* VFG_PREEMPTION_CHICKEN */
    case 0xe18c:    /* SAMPLER_MODE */
    case 0xe420:    /* CACHE_MODE_SS */
    case 0xe48c:    /* ROW_CHICKEN4 */
    case 0xe4f4:    /* ROW_CHICKEN2 */
    case 0xe5f0:    /* XEHP_HDC_CHICKEN0 */
    case 0x14800:   /* RCU_MODE */
    case 0x14804:   /* CCS_MODE */
        return true;
    default:
        return false;
    }
}

/*
 * Replicated registers. A copy that belongs to a part of the chip the fuses removed is "terminated": it reads as
 * zero and ignores writes. Which copy a read reaches is chosen by the steering register (0xfdc): group in bits
 * 30:27, instance in 26:24; with bit 31 a write goes to every copy.
 */
enum { MCR_NONE = 0, MCR_L3BANK, MCR_MSLICE, MCR_LNCF, MCR_DSS };

static int mcr_kind(u32 off)
{
    if ((off >= 0x8c80 && off <= 0x8cff) || (off >= 0xb100 && off <= 0xb3ff))
        return MCR_L3BANK;
    if ((off >= 0xdd00 && off <= 0xddff) || (off >= 0xe900 && off <= 0xefff))
        return MCR_MSLICE;
    if ((off >= 0xb000 && off <= 0xb0ff) || (off >= 0xd880 && off <= 0xd8ff))
        return MCR_LNCF;
    if ((off >= 0x5200 && off <= 0x52ff) || (off >= 0x5400 && off <= 0x7fff) || (off >= 0x8140 && off <= 0x815f) ||
        (off >= 0x8d00 && off <= 0x8dff) || (off >= 0x94d0 && off <= 0x955f) || (off >= 0x9680 && off <= 0x96ff) ||
        (off >= 0xd800 && off <= 0xd87f) || (off >= 0xdc00 && off <= 0xdcff) || (off >= 0xde80 && off <= 0xe8ff) ||
        (off >= 0x17000 && off <= 0x17fff) || (off >= 0x24a00 && off <= 0x24a7f))
        return MCR_DSS;
    return MCR_NONE;
}

/* Is this copy of a replicated register one that does not exist? */
static bool mcr_terminated_at(struct xe_os *os, u32 off, u32 group, u32 instance)
{
    const u32 meml3 = rd(os, 0x9118) & 0xf;                 /* memory slices present */
    const u32 dss = rd(os, 0x913c) | rd(os, 0x9144);        /* DSS present */

    switch (mcr_kind(off)) {
    case MCR_L3BANK:    /* 8 banks per memory slice; the bank number is group:instance */
        return !((meml3 >> ((((group << 2) | instance) / 8) & 3)) & 1) || ((group << 2) | instance) > 31;
    case MCR_MSLICE:
        return group > 3 || !((meml3 >> group) & 1);
    case MCR_LNCF:      /* 2 per memory slice */
        return (group >> 1) > 3 || !((meml3 >> (group >> 1)) & 1);
    case MCR_DSS:       /* 4 per group */
        return instance > 3 || group * 4 + instance > 31 || !((dss >> (group * 4 + instance)) & 1);
    default:
        return false;
    }
}

/* Is the copy the steering register selects one that does not exist? */
static bool mcr_terminated(struct xe_os *os, u32 off)
{
    const u32 sel = rd(os, 0xfdc);

    return mcr_terminated_at(os, off, (sel >> 27) & 0xf, (sel >> 24) & 0x7);
}


/* --- the card's GSC behind HECI ------------------------------------------------------------------------------ */

static void gsc_violation(struct xe_os *os, const char *what)
{
    if (!os->gsc.violations++)
        os->gsc.first_violation = what;
}

/* A restart that was under way has ended, if its time is up: the GSC is back, with a PXP client if it has memory. */
static void gsc_tick(struct xe_os *os)
{
    struct mock_gsc *g = &os->gsc;

    if (g->restart_at && g_now_us >= g->restart_at) {
        g->restart_at = 0;
        g->pxp_mode = !g->never_pxp;
        g->pxp_client_at = g_now_us + 50000;                /* its PXP client comes up a little later */
    }
}

static void gsc_hbm_put(struct xe_os *os, const void *body, u32 len);
static const u8 *gsc_client_uuid(const struct mock_gsc *g, u8 addr, u8 *fixed);

/* A PXP client that has come up since the host was given the list: the host is told, if it allowed that. */
static void gsc_late_client(struct xe_os *os)
{
    struct mock_gsc *g = &os->gsc;
    u8 fixed, req[28];
    const u8 *uuid = gsc_client_uuid(g, MOCK_GSC_PXP_ADDR, &fixed);
    const u32 max = 4096;

    if (!uuid || g->pxp_listed || !g->started || !g->enumerated || !g->allow_add || g->no_late_client || !g->me_ready)
        return;
    memset(req, 0, sizeof(req));
    req[0] = 0x0f;
    req[1] = MOCK_GSC_PXP_ADDR;
    memcpy(req + 4, uuid, 16);
    req[20] = 1;
    req[21] = 1;
    req[22] = fixed;
    memcpy(req + 24, &max, 4);
    g->pxp_listed = true;
    g->adds++;
    gsc_hbm_put(os, req, sizeof(req));
}

static void gsc_put(struct xe_os *os, u32 hdr, const void *body, u32 len)
{
    struct mock_gsc *g = &os->gsc;
    u32 i;

    if ((u8)(g->m_wp - g->m_rp) + 1 + (len + 3) / 4 > MOCK_GSC_DEPTH) {
        gsc_violation(os, "the host left the firmware's buffer full");
        return;
    }
    g->mbuf[g->m_wp++] = hdr | (len << 16) | (1u << 31);
    for (i = 0; i < len; i += 4) {
        u32 dw = 0;

        memcpy(&dw, (const u8 *)body + i, len - i < 4 ? len - i : 4);
        g->mbuf[g->m_wp++] = dw;
    }
    g->host_flags |= 2;                                     /* interrupt status */
}

static void gsc_hbm_put(struct xe_os *os, const void *body, u32 len)
{
    gsc_put(os, 0, body, len);
}

static const u8 mock_gsc_uuid_mkhi[16] = { 0xfb, 0xc1, 0xe0, 0x46, 0x46, 0xa5, 0x4f, 0x41,
                                           0x91, 0x70, 0xb7, 0xf4, 0x6d, 0x57, 0xb4, 0xad };
static const u8 mock_gsc_uuid_pxp[16] = { 0xf1, 0xfc, 0xf6, 0xfb, 0xcf, 0x96, 0x2e, 0x4e,
                                          0xa6, 0xa6, 0x1b, 0xab, 0x8c, 0xbe, 0x36, 0xb1 };
static const u8 mock_gsc_uuid_other[16] = { 0x7e, 0xab, 0x38, 0xb6, 0xe2, 0x94, 0xa2, 0x4e,
                                            0xa5, 0x52, 0xd1, 0xc5, 0x4b, 0x62, 0x7f, 0x04 };

static const u8 *gsc_client_uuid(const struct mock_gsc *g, u8 addr, u8 *fixed)
{
    *fixed = 0;
    if (addr == MOCK_GSC_MKHI_ADDR) {
        *fixed = MOCK_GSC_MKHI_ADDR;
        return mock_gsc_uuid_mkhi;
    }
    if (addr == MOCK_GSC_OTHER_ADDR)
        return mock_gsc_uuid_other;
    if (addr == MOCK_GSC_PXP_ADDR && g->pxp_mode && g_now_us >= g->pxp_client_at) {
        *fixed = g->pxp_dynamic ? 0 : MOCK_GSC_PXP_ADDR;
        return mock_gsc_uuid_pxp;
    }
    return NULL;
}

/* The answer to a command, once the host has made room for one. */
static void gsc_reply(struct xe_os *os)
{
    struct mock_gsc *g = &os->gsc;
    u8 body[16] = { 1, 3, 0, 0, 2, 3, g->reply_client, 0 };
    const u32 written = 16;

    if (!g->reply_pending || (g->pxp_dynamic && !g->host_credits) || g->silent)
        return;
    g->reply_pending = false;
    memcpy(body + 8, &g->reply_fence, 4);
    memcpy(body + 12, &written, 4);
    gsc_put(os, MOCK_GSC_PXP_ADDR | ((u32)g->conn_host << 8) | (1u << 28), body, sizeof(body));
    /* ... and over a connection the host may send the next */
    if (g->pxp_dynamic) {
        g->host_credits--;
        const u8 fc[8] = { 0x08, MOCK_GSC_PXP_ADDR, g->conn_host };

        gsc_hbm_put(os, fc, sizeof(fc));
        g->credits_given++;
    }
}

/* The PXP request in video memory: load and verify the HuC whose image is at the address it names. */
static void gsc_command(struct xe_os *os, const u8 *b, u32 len)
{
    struct mock_gsc *g = &os->gsc;
    u32 sgl[6], req[6], out[4], status = 0;
    u64 in_at, out_at, image;

    if (g->pxp_dynamic) {
        if (!g->credits_given) {
            gsc_violation(os, "a command without a credit for it");
            return;
        }
        g->credits_given--;
    }
    /* the list: one extended header of 9 dwords; it: the GSC's kind, physical addresses, one in and one out */
    if (len != 40 || b[0] != 1 || b[1] != 9 || b[4] != 2 || b[5] != 9 || b[7] != 3 || b[12] != 1 || b[13] != 1) {
        gsc_violation(os, "a command whose extended header is not the GSC's, with one address in and one out");
        return;
    }
    memcpy(sgl, b + 16, sizeof(sgl));
    in_at = sgl[0] | ((u64)sgl[1] << 32);
    out_at = sgl[3] | ((u64)sgl[4] << 32);
    if (in_at + sgl[2] > os->vram_usable || out_at + sgl[5] > os->vram_usable || sgl[2] < 24 || sgl[5] < 16) {
        gsc_violation(os, "a command whose request or answer is not in video memory, or too short");
        return;
    }
    g->huc_requests++;
    memcpy(req, mock_vram(os, in_at), sizeof(req));
    image = req[4] | ((u64)req[5] << 32);
    if (req[0] != 0x00040003u || req[1] != 0x3a || req[3] != 8) {
        status = 0x1002;                                    /* not the API version or command it knows */
    } else if (g->refuse_huc) {
        status = 0x100e;
    } else if (rd(os, HUC_KERNEL_LOAD_INFO.addr) & 1) {
        status = 0x4013;                                    /* it is loaded already */
        g->already++;
    } else if (!g->huc_image || image + g->huc_size > os->vram_usable ||
               memcmp(mock_vram(os, image), g->huc_image, g->huc_size)) {
        status = 0x1001;                                    /* what lies there is not the HuC's image */
    } else {
        g->huc_loads++;
        if (!g->no_verify)
            wr(os, HUC_KERNEL_LOAD_INFO.addr, rd(os, HUC_KERNEL_LOAD_INFO.addr) | 1);
    }
    out[0] = req[0];
    out[1] = req[1];
    out[2] = status;
    out[3] = 0;
    memcpy(mock_vram(os, out_at), out, sizeof(out));
    g->reply_pending = true;
    g->reply_client = b[6];
    memcpy(&g->reply_fence, b + 8, 4);
    gsc_reply(os);
}

/* One whole message of the host's. */
static void gsc_message(struct xe_os *os, u32 hdr, const u8 *b, u32 len)
{
    struct mock_gsc *g = &os->gsc;
    const u8 me = hdr & 0xff, host = (hdr >> 8) & 0xff;
    u8 res[40];

    memset(res, 0, sizeof(res));
    if (me == 0 && host == 0 && len >= 4) {
        switch (b[0]) {
        case 0x01:                                          /* start: the version the host speaks */
            res[0] = 0x81;
            res[1] = !g->old_bus && b[3] == 2 && b[2] == 2;
            res[2] = g->old_bus ? 1 : 2;
            res[3] = 2;
            g->started = res[1];
            gsc_hbm_put(os, res, 4);
            return;
        case 0x13:                                          /* capabilities */
            if (!g->started)
                break;
            res[0] = 0x93;
            res[1] = g->no_gsc_cap ? 0 : b[1] & 2;
            g->caps = res[1] & 2;
            gsc_hbm_put(os, res, 4);
            return;
        case 0x04: {                                        /* which addresses have a client */
            u8 fixed;
            unsigned int a;

            if (!g->started)
                break;
            res[0] = 0x84;
            for (a = 1; a < 16; a++)
                if (gsc_client_uuid(g, (u8)a, &fixed)) {
                    res[4 + a / 8] |= (u8)(1u << (a % 8));
                    if (a == MOCK_GSC_PXP_ADDR)
                        g->pxp_listed = true;
                }
            g->allow_add = b[1] & 1;
            g->enumerated = true;
            gsc_hbm_put(os, res, 36);
            return;
        }
        case 0x05: {                                        /* a client's properties */
            u8 fixed;
            const u8 *uuid = gsc_client_uuid(g, b[1], &fixed);
            const u32 max = 4096;

            if (!g->started)
                break;
            res[0] = 0x85;
            res[1] = b[1];
            res[2] = uuid ? 0 : 1;
            if (uuid) {
                memcpy(res + 4, uuid, 16);
                res[20] = 1;
                res[21] = 1;
                res[22] = fixed;
                memcpy(res + 24, &max, 4);
            }
            gsc_hbm_put(os, res, 28);
            return;
        }
        case 0x06:                                          /* connect */
            if (!g->started)
                break;
            res[0] = 0x86;
            res[1] = b[1];
            res[2] = b[2];
            res[3] = b[1] == MOCK_GSC_PXP_ADDR && g->pxp_mode && g->pxp_dynamic && b[2] ? 0 : 1;
            gsc_hbm_put(os, res, 4);
            if (!res[3]) {
                const u8 fc[8] = { 0x08, b[1], b[2] };

                g->connected = true;
                g->conn_host = b[2];
                g->connects++;
                g->credits_given = 1;
                g->host_credits = 0;
                gsc_hbm_put(os, fc, sizeof(fc));
            }
            return;
        case 0x8f:                                          /* the host has noted a client that was added */
            if (g->pxp_listed && b[1] == MOCK_GSC_PXP_ADDR && !b[2])
                return;
            break;
        case 0x08:                                          /* a credit of the host's */
            if (g->connected && b[1] == MOCK_GSC_PXP_ADDR && b[2] == g->conn_host) {
                g->host_credits++;
                gsc_reply(os);
                return;
            }
            break;
        default:
            break;
        }
        gsc_violation(os, "a bus message out of turn, or one the model does not know");
        return;
    }
    if (me == MOCK_GSC_MKHI_ADDR && host == 0 && g->started) {
        /* "the graphics memory is ready", and the GSC may go into PXP mode: it restarts */
        if (len == 8 && b[0] == 0x30 && b[1] == 0x01 && (b[4] & 1) && (g->opmem_limit & (1u << 31)) &&
            (g->opmem_limit & 0x7fffffffu) == 1024 &&
            (g->opmem_lo | ((u64)g->opmem_hi << 32)) + (4u << 20) <= os->vram_usable) {
            g->mem_ready++;
            g->restarts++;
            g->me_ready = false;
            g->started = g->connected = false;
            g->restart_at = g_now_us + (g->restart_us ? g->restart_us : 300000);
            return;
        }
        gsc_violation(os, "a message to the GSC's own client that is not \"memory ready\" with 4 MiB named");
        return;
    }
    if (me == MOCK_GSC_PXP_ADDR && !g->pxp_dynamic && g->pxp_listed && host == 0 && (hdr & (1u << 28))) {
        /* its PXP client at a fixed address: no connection, no credits */
        if (!g->caps) {
            gsc_violation(os, "an extended header that was not granted");
            return;
        }
        g->conn_host = 0;
        gsc_command(os, b, len);
        return;
    }
    if (me == MOCK_GSC_PXP_ADDR && g->pxp_dynamic && g->connected && host == g->conn_host && (hdr & (1u << 28))) {
        if (!g->caps) {
            gsc_violation(os, "an extended header that was not granted");
            return;
        }
        gsc_command(os, b, len);
        return;
    }
    gsc_violation(os, "a message to a client that is not there, or not connected");
}

static bool gsc_reg_read(struct xe_os *os, u32 offset, u32 *v)
{
    struct mock_gsc *g = &os->gsc;

    if (offset < MOCK_GSC_BASE || offset >= MOCK_GSC_BASE + 0x1000)
        return false;
    if (g->dead) {
        *v = ~0u;
        return true;
    }
    gsc_tick(os);
    gsc_late_client(os);
    switch (offset - MOCK_GSC_BASE) {
    case 0x004:
        *v = (MOCK_GSC_DEPTH << 24) | ((u32)g->h_wp << 16) | ((u32)g->h_rp << 8) | g->host_flags;
        break;
    case 0x008:
        if (g->m_rp == g->m_wp) {
            gsc_violation(os, "the firmware's buffer read when it was empty");
            *v = 0;
        } else {
            *v = g->mbuf[g->m_rp++];
        }
        break;
    case 0x00c:
        *v = (MOCK_GSC_DEPTH << 24) | ((u32)g->m_wp << 16) | ((u32)g->m_rp << 8) | (g->me_ready ? 8 : 0);
        break;
    case 0x100: *v = g->opmem_lo; break;
    case 0x104: *v = g->opmem_hi; break;
    case 0x108: *v = g->opmem_limit; break;
    case 0xc40: *v = 0x00000245; break;                     /* its first status register: working */
    case 0xc68: *v = g->pxp_mode ? 3 : 1; break;            /* the fifth: how it was started */
    default:    *v = 0; break;
    }
    return true;
}

static bool gsc_reg_write(struct xe_os *os, u32 offset, u32 value)
{
    struct mock_gsc *g = &os->gsc;

    if (offset < MOCK_GSC_BASE || offset >= MOCK_GSC_BASE + 0x1000)
        return false;
    if (g->dead)
        return true;
    gsc_tick(os);
    switch (offset - MOCK_GSC_BASE) {
    case 0x000:
        if ((u8)(g->h_wp - g->h_rp) >= MOCK_GSC_DEPTH)
            gsc_violation(os, "the host's buffer written when it was full");
        else
            g->hbuf[g->h_wp++] = value;
        break;
    case 0x004:
        g->host_flags &= ~(value & 2);                      /* interrupt status: written as 1 it is cleared */
        g->host_flags = (g->host_flags & 2) | (value & 0x19);
        if (value & 0x10) {
            /* reset: both buffers empty, the conversation over; the firmware is ready again unless it restarts */
            g->resets++;
            g->h_wp = g->h_rp = g->m_wp = g->m_rp = 0;
            g->started = g->caps = g->connected = g->reply_pending = false;
            g->enumerated = g->allow_add = g->pxp_listed = false;
            g->credits_given = g->host_credits = 0;
            g->host_flags &= ~8u;                           /* the host is not ready while it resets */
            g->me_ready = !g->restart_at;
            break;
        }
        if ((value & 4) && g->me_ready) {
            /* "look at your buffer": every whole message in it */
            while (g->h_rp != g->h_wp) {
                const u32 hdr = g->hbuf[g->h_rp], len = (hdr >> 16) & 0x1ff, slots = (len + 3) / 4;
                u8 body[512];
                u32 i;

                if ((u8)(g->h_wp - g->h_rp) < 1 + slots)
                    break;
                if (!(g->host_flags & 8)) {
                    gsc_violation(os, "a message from a host that has not said it is ready");
                    g->h_rp = g->h_wp;
                    break;
                }
                g->h_rp++;
                for (i = 0; i < slots; i++)
                    memcpy(body + 4 * i, &g->hbuf[g->h_rp++], 4);
                gsc_message(os, hdr, body, len);
                if (!g->me_ready)
                    break;                                  /* it has gone to restart */
            }
        }
        break;
    case 0x100: g->opmem_lo = value; break;
    case 0x104: g->opmem_hi = value; break;
    case 0x108: g->opmem_limit = value; break;
    default:
        gsc_violation(os, "a write to a register of the interface the model does not know");
        break;
    }
    return true;
}

/* A HuC image the way Intel ships one for these cards: a directory of named parts, the manifest among them. */
void *mock_make_huc(u16 major, u16 minor, u16 hotfix, u16 build, size_t *size)
{
    const u32 manifest_at = 0x100, total = 0x3000;
    u8 *f = calloc(1, total);
    struct gsc_cpd_header_v2 *cpd = (void *)f;
    struct gsc_cpd_entry *e = (void *)(f + sizeof(*cpd));
    struct gsc_manifest_header *man = (void *)(f + manifest_at);
    u32 i;

    cpd->header_marker = GSC_CPD_HEADER_MARKER;
    cpd->num_of_entries = 2;
    cpd->header_version = 2;
    cpd->entry_version = 1;
    cpd->header_length = sizeof(*cpd);
    memcpy(e[0].name, "HUCP.man", 8);
    e[0].offset = manifest_at;
    e[0].length = sizeof(*man);
    memcpy(e[1].name, "huc_fw", 6);
    e[1].offset = 0x1000;
    e[1].length = 0x2000;
    man->header_type = 4;
    man->fw_version.major = major;
    man->fw_version.minor = minor;
    man->fw_version.hotfix = hotfix;
    man->fw_version.build = build;
    for (i = 0x1000; i < total; i++)
        f[i] = (u8)(i * 31 + 7);
    *size = total;
    return f;
}

void mock_set_huc(struct xe_os *os, const void *data, size_t size)
{
    os->fw2_file = data;
    os->fw2_file_size = size;
    os->gsc.huc_image = data;
    os->gsc.huc_size = size;
}

int xe_os_firmware2_get(struct xe_os *os, const char *name, const void **data, size_t *size)
{
    (void)name;
    if (!os->fw2_file)
        return -XE_ENOENT;
    *data = os->fw2_file;
    *size = os->fw2_file_size;
    os->fw2_gets++;
    return 0;
}

void xe_os_firmware2_put(struct xe_os *os, const void *data, size_t size)
{
    (void)data;
    (void)size;
    os->fw2_gets--;
}

u32 xe_os_read32(struct xe_os *os, u32 offset)
{
    u32 v;

    if (os->bar_dead)
        return ~0u;
    if (offset >= GSM_OFFSET)
        return rd(os, offset);
    if (gsc_reg_read(os, offset, &v))
        return v;
    if (irq_reg_read(os, offset, &v))
        return v;
    if (mock_display_read(os, offset, &v))
        return v;
    if (offset == 0x1381b4)
        return mock_perf_status(os);
    if (well_asleep(os, offset)) {
        os->asleep_accesses++;
        return 0;
    }
    if (mcr_terminated(os, offset)) {
        os->mcr_terminated_reads++;
        return 0;
    }
    if (is_engine_timestamp(os, offset)) {
        /*
         * An engine's timestamp: 36 bits that count at the GT's reference clock (19.2 MHz), in two registers that
         * are not read in one go, so the upper one can change between the two reads.
         */
        const u64 lead = offset >= os->eng[MOCK_BCS].base && offset < os->eng[MOCK_BCS].base + 0x1000 ?
                         MOCK_BCS_TIMESTAMP_LEAD : 0;
        const u64 ticks = (g_now_us * 96 / 5 + os->timestamp_offset + lead) & ((1ull << 36) - 1);

        os->timestamp_reads++;
        if (os->timestamp_step_us)
            g_now_us += os->timestamp_step_us;
        /* a driver that reads the pair again for ever, because its two halves never agree, is stopped here */
        if (os->timestamp_reads_max && os->timestamp_reads > os->timestamp_reads_max && os->fatal)
            os->fatal(os, "an engine's timestamp is read again and again without end");
        return (offset & 4) ? (u32)(ticks >> 32) : (u32)ticks;
    }
    return rd(os, offset);
}

void xe_os_write32(struct xe_os *os, u32 offset, u32 value)
{
    if (os->bar_dead)
        return;
    if (os->nwrites < MOCK_MAX_WRITE_LOG)
        os->write_log[os->nwrites] = offset;
    os->nwrites++;
    /* the interrupt handler's business: the interrupt registers (the GT's, GU misc, PCU) and the GuC's doorbell */
    if (os->irq_in_handler && (offset < 0x190000 || offset >= 0x190200) && (offset < 0x444e0 || offset >= 0x44500))
        os->irq_handler_stray_writes++;

    if (offset < GSM_OFFSET && mock_display_write(os, offset, value))
        return;
    if (gsc_reg_write(os, offset, value))
        return;
    if (os->nonpriv_sticky_slot && offset == os->eng[MOCK_RCS].base + 0x4d0 + 4 * (os->nonpriv_sticky_slot - 1)) {
        const u32 old = rd(os, offset);

        /* a fault: once it names a register, the slot keeps naming it */
        if (old && old != os->eng[MOCK_RCS].base + 0x94) {
            os->nonpriv_sticky_hits++;
            return;
        }
    }
    if (offset == FORCEWAKE_GT.addr || offset == FORCEWAKE_RENDER.addr) {
        const u32 ack = offset == FORCEWAKE_GT.addr ? FORCEWAKE_ACK_GT.addr : FORCEWAKE_ACK_RENDER.addr;
        const u32 mask = value >> 16;

        if (!os->forcewake_dead && !(os->render_forcewake_dead && offset == FORCEWAKE_RENDER.addr)) {
            const u32 was = rd(os, ack) & 1;

            wr(os, ack, (rd(os, ack) & ~mask) | (value & mask));
            /* the GT is let go to sleep: a register that does not keep its value asleep has lost it */
            if (offset == FORCEWAKE_GT.addr && was && !(rd(os, ack) & 1) && os->sleep_loses_reg)
                wr(os, os->sleep_loses_reg, 0);
        }
        return;
    }
    if ((offset >= 0xa540 && offset < 0xa560) || (offset >= 0xa560 && offset < 0xa570)) {
        /* a media engine's well: it exists only if the fuses leave the engine */
        const bool vdbox = offset < 0xa560;
        const u32 n = (offset - (vdbox ? 0xa540 : 0xa560)) / 4, mask = value >> 16;
        const u32 present = vdbox ? rd(os, 0x9140) & 0xff : (rd(os, 0x9140) >> 16) & 0xf;
        const u32 ack = (vdbox ? 0xd50 : 0xd70) + 4 * n;

        if (!os->media_forcewake_dead && ((present >> n) & 1) &&
            !(os->media_forcewake_dead_after && os->media_wakes >= os->media_forcewake_dead_after && (value & mask & 1))) {
            wr(os, ack, (rd(os, ack) & ~mask) | (value & mask));
            if (value & mask & 1)
                os->media_wakes++;
        }
        return;
    }
    if (well_asleep(os, offset)) {
        os->asleep_accesses++;
        return;
    }
    if (offset >= 0x4000 && offset < 0x4100)
        os->global_mocs_writes++;

    if (offset == PCODE_MAILBOX.addr) {
        if (value & PCODE_READY) {
            if ((value & 0xff) == DGFX_PCODE_STATUS) {
                if (os->pcode_not_ready)
                    wr(os, PCODE_DATA0.addr, 0);
                else
                    wr(os, PCODE_DATA0.addr, DGFX_INIT_STATUS_COMPLETE);
            }
            value &= ~(PCODE_READY | PCODE_ERROR_MASK);
        }
        wr(os, offset, value);
        return;
    }
    if (offset == GDRST.addr) {
        if (value & (GRDOM_GUC | GRDOM_FULL)) {
            guc_forget(os);
            os->guc_resets++;
            wr(os, GUC_STATUS.addr, GS_MIA_IN_RESET);
        }
        if (value & GRDOM_FULL) {
            /* every engine too: back to legacy mode, stopped, with no status page, no context, nothing cached */
            unsigned int k;

            os->gt_resets++;
            tlb_flush_all(os);
            for (k = 0; k < MOCK_ENGINES; k++) {
                u32 g;

                os->eng[k].run.active = false;
                os->eng[k].loaded = false;
                for (g = ENG_GPR0; g < ENG_GPR_END; g += 4)
                    wr(os, os->eng[k].base + g, 0);
                wr(os, os->eng[k].base + ENG_MODE, 0);
                wr(os, os->eng[k].base + ENG_MI_MODE, STOP_RING | (1u << 9));
                wr(os, os->eng[k].base + ENG_HWS_PGA, 0);
                wr(os, os->eng[k].base + ENG_BLIT_CCTL, 0);
                for (g = 0; g < 12; g++)
                    wr(os, os->eng[k].base + 0x4d0 + 4 * g, 0);
            }
            for (k = 0; k < MOCK_CTX_REGS; k++)
                wr(os, mock_ctx_regs[k], 0);
            os->svg_n = 0;
            os->ccs_pending = false;
        }
        wr(os, offset, 0);
        return;
    }
    if (offset == GUC_WOPCM_SIZE.addr) {
        if (!(rd(os, offset) & GUC_WOPCM_SIZE_LOCKED))
            wr(os, offset, (value & GUC_WOPCM_SIZE_MASK) | GUC_WOPCM_SIZE_LOCKED);
        return;
    }
    if (offset == DMA_GUC_WOPCM_OFFSET.addr) {
        if (!(rd(os, offset) & GUC_WOPCM_OFFSET_VALID))
            wr(os, offset, (value & (GUC_WOPCM_OFFSET_MASK | HUC_LOADING_AGENT_GUC)) | GUC_WOPCM_OFFSET_VALID);
        return;
    }
    if (offset == DMA_CTRL.addr) {
        const u32 mask = value >> 16;
        u32 v = (rd(os, offset) & ~mask) | (value & mask);

        if (v & START_DMA) {
            guc_boot(os);
            v &= ~START_DMA;
        }
        wr(os, offset, v);
        return;
    }
    if (irq_reg_write(os, offset, value))
        return;
    if (offset == GUC_HOST_INTERRUPT.addr) {
        /* a card that takes its time: the GuC looks at the ring when time passes (mock_tick) */
        if (os->async && os->guc_running && os->ct_enabled)
            os->h2g_kicked = true;
        else
            guc_request(os);
        return;
    }
    if (offset == GUC_TLB_INV_CR.addr) {
        os->tlb_invalidations++;
        return;
    }
    {
        unsigned int k;

        for (k = 0; k < ARRAY_SIZE(os->reg_stuck); k++)
            if (os->reg_stuck[k] && os->reg_stuck[k] == offset) {
                os->reg_stuck_writes++;
                return;
            }
    }
    if (is_masked_reg(offset)) {
        const u32 mask = value >> 16;

        wr(os, offset, (rd(os, offset) & ~mask) | (value & mask));
        return;
    }
    if (mcr_kind(offset) && !(rd(os, 0xfdc) & (1u << 31))) {
        /* the steering register was left in unicast mode: the write reaches one copy only, or none */
        os->mcr_unicast_writes++;
        if (mcr_terminated(os, offset))
            return;
    }
    /* the last entry of the MOCS table (the upper half of the last LNCFCMOCS register) cannot be written */
    if (offset == 0xb020 + 31 * 4)
        value = (value & 0xffff) | (rd(os, offset) & 0xffff0000u);
    wr(os, offset, value);
}

u64 xe_os_read64(struct xe_os *os, u32 offset)
{
    u64 v;

    if (os->bar_dead)
        return ~0ull;
    memcpy(&v, os->bar0 + offset, 8);
    return v;
}

void xe_os_write64(struct xe_os *os, u32 offset, u64 value)
{
    if (os->bar_dead)
        return;
    if (offset < GSM_OFFSET) {
        os->bad_writes++;
        return;
    }
    os->pte_writes++;
    if (os->ggtt_read_only)
        return;
    memcpy(os->bar0 + offset, &value, 8);
}

u16 xe_os_pci_read16(struct xe_os *os, u32 offset)
{
    switch (offset) {
    case 0x00: return 0x8086;
    case 0x02: return os->devid;
    case 0x50: return os->gmch_ctl;
    default:   return 0;
    }
}

u8 xe_os_pci_read8(struct xe_os *os, u32 offset)
{
    return offset == 0x08 ? os->revid : 0;
}

u64 xe_os_bar_start(struct xe_os *os, unsigned int bar) { return bar < 6 ? os->bar_start[bar] : 0; }
u64 xe_os_bar_len(struct xe_os *os, unsigned int bar)   { return bar < 6 ? os->bar_len[bar] : 0; }

/* Virtual time: waiting costs nothing, and every look at the clock moves it so no loop can spin for ever. */
static struct xe_os *g_tick_os;      /* the card that lives through the time the driver spends waiting */

/* Time passed: the GuC reads what it was told to look at, and the engines go on. */
static void mock_tick(struct xe_os *os)
{
    if (os->h2g_kicked) {
        os->h2g_kicked = false;
        if (os->guc_running && os->ct_enabled)
            guc_ct_process(os);
    }
    if (os->slpc_running_at && g_now_us >= os->slpc_running_at && os->guc_running) {
        u32 state = SLPC_GLOBAL_STATE_RUNNING;

        /* the GuC's frequency control has come up: it says so in the shared pages */
        os->slpc_running_at = 0;
        os->slpc_running = true;
        ggtt_copy(os, os->slpc_shared + offsetof(struct slpc_shared_data, header.global_state), &state, 4, true);
    }
    engine_resume(os);
}

void xe_os_udelay(u32 usec)
{
    g_now_us += usec;
    if (g_tick_os) {
        if (g_tick_os->irq_in_handler)
            g_tick_os->irq_handler_waits++;     /* the handler must not wait for anything */
        mock_tick(g_tick_os);
    }
}

/* --- the OS's side of the card's interrupt ------------------------------------------------------------------- */

#define MOCK_IRQ_LATENCY_US     20      /* from the card's message to the woken thread running again */
#define MOCK_IRQ_WAIT_ROUNDS    4

int xe_os_irq_install(struct xe_os *os, void (*handler)(void *arg), void *arg)
{
    if (os->irq_no_msi)
        return -XE_ENODEV;
    os->irq_handler = handler;
    os->irq_arg = arg;
    os->irq_os_enabled = false;
    os->irq_msg_pending = false;
    os->irq_installs++;
    return 0;
}

void xe_os_irq_uninstall(struct xe_os *os)
{
    if (!os->irq_handler)
        return;
    if (os->irq_msg_pending)
        os->irq_dropped_at_uninstall++;
    if (os->irq_master)
        os->irq_master_on_at_uninstall++;
    os->irq_msg_pending = false;
    os->irq_handler = NULL;
    os->irq_arg = NULL;
    os->irq_os_enabled = false;
    os->irq_uninstalls++;
}

void xe_os_irq_enable(struct xe_os *os)  { os->irq_os_enabled = true; }
void xe_os_irq_disable(struct xe_os *os) { os->irq_os_enabled = false; }

void xe_os_irq_wake(struct xe_os *os)
{
    os->irq_wakes++;
    os->irq_woken = true;
}

/*
 * The handler finishes clients' jobs by walking each engine's list of contexts with unfinished jobs. Before the
 * driver is let anywhere near that, the lists are looked at from outside: every entry must be a block of the
 * driver's memory that is allocated now, linked the way it says it is, on its own engine, and have a job. If not,
 * the driver must not go on (it would read freed memory): the test is told, and ends.
 */
static bool irq_lists_ok(struct xe_os *os)
{
    const struct xe_device *xe = os->irq_arg ? os->irq_arg : os->timer_arg;
    unsigned int id;

    if (!xe || os->irq_list_damage)
        return !os->irq_list_damage;
    for (id = 0; id < XE_NUM_HW_ENGINES; id++) {
        const struct xe_hw_engine *hwe = &xe->gt.hw_engines[id];
        const struct xe_exec_queue *q, *prev = NULL;
        unsigned int n = 0;

        for (q = hwe->irq_queues; q; prev = q, q = q->irq_next)
            if (!heap_set_has(os, q) || n++ > 4096 || !q->irq_linked || q->irq_prev != prev || q->hwe != hwe ||
                !q->pending)
                goto damaged;
    }
    return true;

damaged:
    os->irq_list_damage++;
    os->irq_msg_pending = false;
    if (os->fatal)
        os->fatal(os, "an engine's list of contexts with unfinished jobs is damaged: the handler would walk it");
    return false;
}

/*
 * The OS calls the handler for a message that arrived. The model does this only where a thread of the OS could
 * have taken the driver's lock: inside a wait, or when a test says so between two calls into the core.
 */
bool mock_irq_deliver(struct xe_os *os)
{
    void (*handler)(void *arg) = os->irq_handler;

    if (!os->irq_msg_pending || !os->irq_os_enabled || !handler || os->irq_in_handler)
        return false;
    if (!irq_lists_ok(os))
        return false;
    os->irq_msg_pending = false;
    os->irq_in_handler = true;
    os->irq_handler_calls++;
    handler(os->irq_arg);
    os->irq_in_handler = false;
    return true;
}

/* The handler is called although the card sent nothing: a stray interrupt, or one that was on its way. */
void mock_irq_spurious(struct xe_os *os)
{
    void (*handler)(void *arg) = os->irq_handler;

    if (!handler || os->irq_in_handler)
        return;
    os->irq_in_handler = true;
    os->irq_spurious_calls++;
    handler(os->irq_arg);
    os->irq_in_handler = false;
}

/* --- the OS's side of the timer ------------------------------------------------------------------------------ */

int xe_os_timer_install(struct xe_os *os, void (*fn)(void *arg), void *arg)
{
    if (os->timer_none)
        return -XE_ENODEV;
    os->timer_fn = fn;
    os->timer_arg = arg;
    os->timer_armed = false;
    os->timer_installs++;
    return 0;
}

void xe_os_timer_uninstall(struct xe_os *os)
{
    if (!os->timer_fn)
        return;
    if (os->timer_armed)
        os->timer_armed_at_uninstall++;
    os->timer_fn = NULL;
    os->timer_arg = NULL;
    os->timer_armed = false;
    os->timer_uninstalls++;
}

void xe_os_timer_arm(struct xe_os *os, u64 when_us)
{
    if (!os->timer_fn) {
        os->timer_bad_arms++;
        return;
    }
    os->timer_armed = true;
    os->timer_when = when_us;
    os->timer_arms++;
}

void xe_os_timer_cancel(struct xe_os *os)
{
    os->timer_armed = false;
    os->timer_cancels++;
}

/*
 * The system calls the timer's function, if the time it was set for has come. Like the interrupt handler it is
 * only let in where a thread could have taken the driver's lock, and it walks the same lists of contexts.
 */
bool mock_timer_run(struct xe_os *os)
{
    void (*fn)(void *arg) = os->timer_fn;

    if (!fn || !os->timer_armed || g_now_us < os->timer_when || os->timer_in_fn || os->irq_in_handler)
        return false;
    if (!irq_lists_ok(os))
        return false;
    os->timer_armed = false;
    os->timer_in_fn = true;
    os->timer_fires++;
    fn(os->timer_arg);
    os->timer_in_fn = false;
    return true;
}

static int irq_wait(struct xe_os *os, u32 timeout_us, bool idle)
{
    unsigned int round;

    if (os->irq_in_handler) {
        os->irq_handler_waits++;
        return -XE_ETIMEDOUT;
    }
    if (os->timer_in_fn) {
        os->timer_fn_waits++;
        return -XE_ETIMEDOUT;
    }
    /* (a sleeper whose sleep the clock ends walks the lists itself) */
    if (!irq_lists_ok(os))
        return 0;
    os->irq_woken = false;
    for (round = 0; round < MOCK_IRQ_WAIT_ROUNDS; round++) {
        int calls = 0;

        mock_tick(os);
        mock_timer_run(os);
        while (mock_irq_deliver(os)) {
            /* a handler that cannot quiet the card and does not give up would be called for ever */
            if (++calls > 100000) {
                os->irq_runaway++;
                os->irq_msg_pending = false;
                break;
            }
        }
        /* a thread that sleeps between two calls has let go of the driver: others get their turn */
        if (idle && os->irq_idle_hook && !round)
            os->irq_idle_hook(os, os->irq_idle_arg);
        if (os->irq_woken) {
            g_now_us += MOCK_IRQ_LATENCY_US;
            return 0;
        }
        g_now_us += timeout_us / MOCK_IRQ_WAIT_ROUNDS;
    }
    g_now_us += timeout_us % MOCK_IRQ_WAIT_ROUNDS;
    os->irq_wait_timeouts++;
    return -XE_ETIMEDOUT;
}

int xe_os_irq_wait(struct xe_os *os, u32 timeout_us)
{
    os->irq_waits++;
    if (os->irq_wait_hook && !os->irq_in_handler)
        os->irq_wait_hook(os, os->irq_wait_arg);
    return irq_wait(os, timeout_us, false);
}

int mock_irq_idle_wait(struct xe_os *os, u32 timeout_us)
{
    os->irq_idle_waits++;
    return irq_wait(os, timeout_us, true);
}

void xe_os_usleep(u32 usec)
{
    xe_os_udelay(usec);
}
u64  xe_os_time_us(void)    { return g_now_us++; }
u64  xe_os_time_ns(void)    { return g_now_us++ * 1000ull; }

void xe_os_log(struct xe_os *os, const char *fmt, ...)
{
    char line[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (!strncmp(line, "ERROR", 5))
        os->errors_logged++;
    if (os->log_watch && strstr(line, os->log_watch))
        os->log_watch_hits++;
    if (os->verbose)
        printf("      | %s\n", line);
}

void xe_os_device_lost(struct xe_os *os, const char *where)
{
    os->device_lost++;
    if (os->verbose)
        printf("      ! device lost at %s\n", where);
}

void xe_os_checkpoint(struct xe_os *os, const char *what)
{
    os->checkpoints++;
    if (os->verbose)
        printf("      . %s\n", what);
    if (os->checkpoint_hook)
        os->checkpoint_hook(os, what);
}

int xe_os_dma_alloc(struct xe_os *os, size_t size, struct xe_dma *dma)
{
    const u32 npages = (u32)((size + 0xfff) >> 12);
    u32 i, slot = 0;

    if (os->dma_fail_after >= 0 && os->dma_allocs >= os->dma_fail_after)
        return -XE_ENOMEM;
    memset(dma, 0, sizeof(*dma));
    dma->pages = calloc(npages, sizeof(u64));
    if (posix_memalign(&dma->cpu, 0x1000, (size_t)npages << 12))
        return -XE_ENOMEM;
    memset(dma->cpu, 0, (size_t)npages << 12);
    dma->npages = npages;
    if (os->dma_contiguous) {
        if (!os->dma_contig_next)
            os->dma_contig_next = os->bus_base + SZ_1G;
        os->dma_contig_next = (os->dma_contig_next + SZ_2M - 1) & ~((u64)SZ_2M - 1);
    }
    for (i = 0; i < npages; i++) {
        while (slot < MOCK_MAX_PAGES && os->page_cpu[slot])
            slot++;
        if (slot == MOCK_MAX_PAGES) {
            fprintf(stderr, "mock: out of page slots\n");
            abort();
        }
        os->page_cpu[slot] = (u8 *)dma->cpu + ((size_t)i << 12);
        if (os->dma_contiguous) {
            if (os->dma_contig_break && i == os->dma_contig_break)
                os->dma_contig_next += 64 * SZ_1M + 0x1000;     /* a jump, to an address that is no multiple of 64 KiB */
            os->page_bus[slot] = os->dma_contig_next;
            os->dma_contig_next += 0x1000;
        } else {
            /* scattered and well above 4 GiB, so nothing can mistake a bus address for a pointer or a 32-bit value */
            os->page_bus[slot] = os->bus_base + ((u64)(slot * 7919u % MOCK_MAX_PAGES) << 12);
            os->bus_slot[slot * 7919u % MOCK_MAX_PAGES] = slot + 1;
        }
        dma->pages[i] = os->page_bus[slot];
    }
    dma->priv = &os->dma_live;      /* the mark of pages that came from here and have not gone back */
    os->dma_allocs++;
    os->dma_live++;
    return 0;
}

void xe_os_dma_free(struct xe_os *os, struct xe_dma *dma)
{
    u32 i;

    if (dma->priv != &os->dma_live) {
        /* a process's pinned pages freed as if they were the driver's own, or pages freed a second time */
        os->dma_bad_frees++;
        return;
    }
    for (i = 0; i < dma->npages; i++) {
        const int slot = page_slot(os, dma->pages[i]);

        if (slot >= 0 && os->page_cpu[slot] == (u8 *)dma->cpu + ((size_t)i << 12))
            os->page_cpu[slot] = NULL;
    }
    free(dma->cpu);
    free(dma->pages);
    memset(dma, 0, sizeof(*dma));
    os->dma_live--;
}

/* --- processes ---------------------------------------------------------------------------------------------- */

static bool user_fault(struct xe_os *os, void *task, u64 uaddr)
{
    if (!uaddr)
        return true;
    if (!task)
        return false;               /* the driver's own client: its addresses are the driver's */
    if (os->user_copy_fail || (os->user_bad_addr && uaddr == os->user_bad_addr))
        return true;
    if (os->user_fault_after >= 0 && os->user_fault_after-- == 0) {
        os->user_fault_after = 0;   /* and every copy after it */
        return true;
    }
    return false;
}

/*
 * A process may pass any number as an address, and a kernel's copy from or to it then fails with a fault: the
 * kernel does not fall over. Here the "process" is the test program, so a copy that touches memory the test
 * program does not have is caught the same way, and the call gets XE_EFAULT. (A driver that takes one call's
 * arguments for another's reads handles as addresses; that is to end in a failed check.)
 */
static sigjmp_buf g_copy_jmp;
static volatile sig_atomic_t g_copy_armed;
static struct sigaction g_copy_old[2];
static bool g_copy_installed;

static void copy_fault(int sig, siginfo_t *info, void *ctx)
{
    (void)info;
    (void)ctx;
    if (g_copy_armed) {
        g_copy_armed = 0;
        siglongjmp(g_copy_jmp, 1);
    }
    /* not a copy's: the handler that was there before gets it when the access is made again */
    sigaction(sig, &g_copy_old[sig == SIGBUS], NULL);
}

static int process_copy(struct xe_os *os, void *task, void *dst, const void *src, size_t size)
{
    if (!task) {
        memcpy(dst, src, size);     /* the driver's own client: its addresses are the driver's */
        return 0;
    }
    if (!g_copy_installed) {
        struct sigaction sa;

        memset(&sa, 0, sizeof(sa));
        sa.sa_sigaction = copy_fault;
        sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, &g_copy_old[0]);
        sigaction(SIGBUS, &sa, &g_copy_old[1]);
        g_copy_installed = true;
    }
    if (sigsetjmp(g_copy_jmp, 0)) {
        os->user_wild_copies++;
        return -XE_EFAULT;
    }
    g_copy_armed = 1;
    memcpy(dst, src, size);
    g_copy_armed = 0;
    return 0;
}

int xe_os_copy_from_user(struct xe_os *os, void *task, u64 uaddr, void *dst, size_t size)
{
    os->user_copies_in++;
    if (user_fault(os, task, uaddr))
        return -XE_EFAULT;
    return process_copy(os, task, dst, (const void *)(uintptr_t)uaddr, size);
}

int xe_os_copy_to_user(struct xe_os *os, void *task, u64 uaddr, const void *src, size_t size)
{
    os->user_copies_out++;
    if (user_fault(os, task, uaddr))
        return -XE_EFAULT;
    return process_copy(os, task, (void *)(uintptr_t)uaddr, src, size);
}

/*
 * A view of memory in a process, made the way os-xnu.cpp makes it: IOMemoryDescriptor::createMappingInTask with
 * the options of arcxe_user_map_options(). The model does with the options what IOKit does:
 *   - without kIOMapAnywhere the mapping is wanted at address 0, which fails;
 *   - without kIOMapUnique a task that already has a mapping of the same memory with the same options is handed
 *     that mapping again (one more reference to the same object, at the same address);
 *   - IOMemoryMap::unmap() takes the mapping out of the task for everybody who holds the object.
 * The last two together are what an A750 showed without kIOMapUnique: two views of one buffer, and the first unmap
 * took both. In the model a view's address is the memory itself, so two mappings of one buffer are at the same
 * address here even when they are mappings of their own; mock_user_view_live() says whether an address is still
 * mapped for a task.
 */
int xe_os_user_map(struct xe_os *os, void *task, const struct xe_dma *dma, u64 vram_offset, u64 size,
                   bool write_combine, u64 *addr, void **handle)
{
    const unsigned int options = arcxe_user_map_options(write_combine || !dma);
    unsigned int i, slot = MOCK_MAX_USER_MAPS;

    *addr = 0;
    *handle = NULL;
    if (!task || !size || (size & 0xfff))
        return -XE_EINVAL;
    if (os->user_map_fail || !(options & ARCXE_IOMAP_ANYWHERE))
        return -XE_ENOMEM;
    for (i = 0; i < MOCK_MAX_USER_MAPS; i++) {
        if (!os->user_map[i].refs) {
            if (slot == MOCK_MAX_USER_MAPS)
                slot = i;
            continue;
        }
        if (!os->user_map[i].live)
            continue;
        /* video memory one process can see must not be shown to another */
        if (!dma && os->user_map[i].vram && os->user_map[i].task != task &&
            vram_offset < os->user_map[i].offset + os->user_map[i].size && os->user_map[i].offset < vram_offset + size)
            os->user_map_shared_vram++;
    }
    if (slot == MOCK_MAX_USER_MAPS)
        return -XE_ENOMEM;
    if (dma) {
        if (size != (u64)dma->npages << 12)
            return -XE_EINVAL;
        os->user_map[slot].cpu = dma->cpu;
    } else {
        if ((vram_offset & 0xfff) || vram_offset + size > os->bar_len[2] || vram_offset + size > os->vram_usable)
            return -XE_ENXIO;
        if (vram_offset < os->fb_end && os->fb_start < vram_offset + size)
            os->vram_fb_maps++;
        if ((options & ARCXE_IOMAP_CACHE_MASK) != ARCXE_IOMAP_WRITE_COMBINE)
            os->user_map_cached_vram++;
        vram_touch(os, vram_offset, size);
        os->user_map[slot].cpu = os->vram_base + vram_offset;
    }
    if (!(options & ARCXE_IOMAP_UNIQUE)) {
        for (i = 0; i < MOCK_MAX_USER_MAPS; i++) {
            if (i != slot && os->user_map[i].refs && os->user_map[i].live && os->user_map[i].task == task &&
                os->user_map[i].cpu == os->user_map[slot].cpu && os->user_map[i].size == size &&
                os->user_map[i].options == options) {
                os->user_map[i].refs++;
                os->user_maps_handed_out_again++;
                *addr = (u64)(uintptr_t)os->user_map[i].cpu;
                *handle = &os->user_map[i];
                return 0;
            }
        }
    }
    os->user_map[slot].refs = 1;
    os->user_map[slot].options = options;
    os->user_map[slot].task = task;
    os->user_map[slot].vram = !dma;
    os->user_map[slot].offset = vram_offset;
    os->user_map[slot].size = size;
    os->user_map[slot].live = true;
    os->user_maps_live++;
    os->user_maps_total++;
    *addr = (u64)(uintptr_t)os->user_map[slot].cpu;
    *handle = &os->user_map[slot];
    return 0;
}

void xe_os_user_unmap(struct xe_os *os, void *task, void *handle)
{
    unsigned int i;

    for (i = 0; i < MOCK_MAX_USER_MAPS; i++)
        if (handle == &os->user_map[i] && os->user_map[i].refs && os->user_map[i].task == task) {
            /* IOMemoryMap::unmap(): out of the task, for every holder of the object; then release() */
            if (os->user_map[i].live) {
                os->user_map[i].live = false;
                os->user_maps_live--;
            }
            os->user_map[i].refs--;
            return;
        }
    os->user_bad_unmaps++;
}

/* Is this address of a process still a view the driver made (and not one that went with another view's unmap)? */
bool mock_user_view_live(const struct xe_os *os, const void *task, u64 addr)
{
    unsigned int i;

    for (i = 0; i < MOCK_MAX_USER_MAPS; i++)
        if (os->user_map[i].refs && os->user_map[i].live && os->user_map[i].task == task &&
            addr >= (u64)(uintptr_t)os->user_map[i].cpu && addr - (u64)(uintptr_t)os->user_map[i].cpu < os->user_map[i].size)
            return true;
    return false;
}

/*
 * A process's own pages, pinned: they are the test's memory, and from here on host pages the card may be given,
 * at bus addresses of their own.
 */
int xe_os_user_pin(struct xe_os *os, void *task, u64 uaddr, u64 size, bool read_only, struct xe_dma *dma)
{
    const u32 npages = (u32)(size >> 12);
    unsigned int i, rec = MOCK_MAX_USER_PINS;
    u32 slot = 0;

    memset(dma, 0, sizeof(*dma));
    if (!task || !uaddr || !size || ((uaddr | size) & 0xfff)) {
        os->user_bad_pins++;        /* the driver is to refuse these itself */
        return -XE_EINVAL;
    }
    if (os->user_pin_fail || os->user_copy_fail || (os->user_bad_addr && uaddr == os->user_bad_addr))
        return -XE_EFAULT;
    if (os->user_pin_fail_after >= 0 && os->user_pin_fail_after-- == 0) {
        os->user_pin_fail_after = 0;    /* and every pin after it */
        return -XE_EFAULT;
    }
    for (i = 0; i < MOCK_MAX_USER_PINS && rec == MOCK_MAX_USER_PINS; i++)
        if (!os->user_pin[i].live)
            rec = i;
    if (rec == MOCK_MAX_USER_PINS)
        return -XE_ENOMEM;
    dma->pages = calloc(npages, sizeof(u64));
    if (os->dma_contiguous) {
        if (!os->dma_contig_next)
            os->dma_contig_next = os->bus_base + SZ_1G;
        os->dma_contig_next = (os->dma_contig_next + SZ_2M - 1) & ~((u64)SZ_2M - 1);
    }
    for (i = 0; i < npages; i++) {
        while (slot < MOCK_MAX_PAGES && os->page_cpu[slot])
            slot++;
        if (slot == MOCK_MAX_PAGES) {
            fprintf(stderr, "mock: out of page slots\n");
            abort();
        }
        os->page_cpu[slot] = (u8 *)(uintptr_t)uaddr + ((size_t)i << 12);
        if (os->dma_contiguous) {
            os->page_bus[slot] = os->dma_contig_next;
            os->dma_contig_next += 0x1000;
        } else {
            os->page_bus[slot] = os->bus_base + ((u64)(slot * 7919u % MOCK_MAX_PAGES) << 12);
            os->bus_slot[slot * 7919u % MOCK_MAX_PAGES] = slot + 1;
        }
        dma->pages[i] = os->page_bus[slot];
    }
    /* a fault: the layer says it pinned the range and gives one page fewer */
    dma->npages = os->user_pin_short ? npages - 1 : npages;
    dma->priv = &os->user_pin[rec];
    os->user_pin[rec].task = task;
    os->user_pin[rec].uaddr = uaddr;
    os->user_pin[rec].size = size;
    os->user_pin[rec].pages = dma->pages;
    os->user_pin[rec].ro = read_only;
    os->user_pin[rec].live = true;
    os->user_pins_live++;
    os->user_pins_total++;
    os->user_pinned_bytes += size;
    if (read_only)
        os->user_pins_ro++;
    return 0;
}

void xe_os_user_unpin(struct xe_os *os, struct xe_dma *dma)
{
    unsigned int i, rec;

    for (rec = 0; rec < MOCK_MAX_USER_PINS; rec++)
        if (dma->priv == &os->user_pin[rec] && os->user_pin[rec].live && os->user_pin[rec].pages == dma->pages)
            break;
    if (rec == MOCK_MAX_USER_PINS) {
        os->user_bad_unpins++;
        return;
    }
    for (i = 0; i < (u32)(os->user_pin[rec].size >> 12); i++) {
        const int slot = page_slot(os, dma->pages[i]);

        if (slot >= 0 && os->page_cpu[slot] == (u8 *)(uintptr_t)os->user_pin[rec].uaddr + ((size_t)i << 12))
            os->page_cpu[slot] = NULL;
    }
    os->user_pinned_bytes -= os->user_pin[rec].size;
    os->user_pin[rec].live = false;
    os->user_pins_live--;
    free(dma->pages);
    memset(dma, 0, sizeof(*dma));
}

int xe_os_firmware_get(struct xe_os *os, const char *name, const void **data, size_t *size)
{
    (void)name;
    if (!os->fw_file)
        return -XE_ENOENT;
    *data = os->fw_file;
    *size = os->fw_file_size;
    os->fw_gets++;
    return 0;
}

void xe_os_firmware_put(struct xe_os *os, const void *data, size_t size)
{
    (void)data;
    (void)size;
    os->fw_gets--;
}

/* A well-formed GuC image the way Intel ships it for DG2: 128-byte CSS header, code, then key, modulus, exponent. */
void *mock_make_firmware(u32 ucode_bytes, u32 key_bytes, u16 major, u16 minor, u16 patch, size_t *size)
{
    const u32 key_dw = key_bytes / 4, mod_dw = key_dw, exp_dw = 1;
    const size_t total = 128 + ucode_bytes + (size_t)(key_dw + mod_dw + exp_dw) * 4;
    u32 *css = calloc(1, total);
    u8 *p = (u8 *)css;
    size_t i;

    css[0] = 6;                                         /* module_type */
    css[1] = 32 + key_dw + mod_dw + exp_dw;             /* header_size_dw */
    css[2] = 0x10000;                                   /* header_version */
    css[4] = 0x8086;                                    /* module_vendor */
    css[6] = css[1] + ucode_bytes / 4;                  /* size_dw */
    css[7] = key_dw;
    css[8] = mod_dw;
    css[9] = exp_dw;
    css[16] = ((u32)major << 16) | ((u32)minor << 8) | patch;   /* sw_version */
    css[17] = (1u << 16) | (17u << 8) | 0;                      /* submission_version */
    css[30] = 0x23000;                                          /* private_data_size */
    for (i = 128; i < total; i++)
        p[i] = (u8)(i * 2654435761u >> 13);
    *size = total;
    return css;
}

/* The registers as the card has them when it comes out of reset, with its power: before anybody's firmware ran. */
static void mock_cold_regs(struct xe_os *os)
{
    u32 i;

    wr(os, GU_CNTL.addr, LMEM_INIT);
    /* these two sit in the GT well: readable only while force wake is held */
    wr(os, XEHP_TILE_ADDR_RANGE(0).__reg.addr, (u32)(os->vram_size / SZ_1G) << 8);
    wr(os, XEHP_FLAT_CCS_BASE_ADDR.__reg.addr, (u32)(os->vram_usable / SZ_64K) << 8);
    wr(os, DSMBASE.addr, (u32)(os->vram_size - 64 * (u64)SZ_1M));
    wr(os, DSMBASE.addr + 4, (u32)((os->vram_size - 64 * (u64)SZ_1M) >> 32));
    wr(os, MIRROR_FUSE3.addr, 0x1);
    wr(os, 0x145998, (16u << 16) | 48u);                /* RP_STATE_CAP: RPn 800 MHz, RP0 2400 MHz */
    wr(os, 0x145ef0, 24u << 8);                         /* FREQ_INFO_REC: the efficient frequency, 1200 MHz */
    /* what level 6 reads for user space: 16 EUs per DSS, a 38.4 MHz crystal whose timestamps count every other cycle */
    wr(os, 0x9134, 0xff);
    wr(os, 0xa26c, 0);
    wr(os, 0xd00, (2u << 3) | (2u << 1));
    wr(os, GUC_STATUS.addr, GS_MIA_IN_RESET);
    /* interrupts as a reset leaves them: nothing enabled, everything masked, stale bits in the graphics master */
    wr(os, RCS0_RSVD_INTR_MASK.addr, ~0u);
    wr(os, BCS_RSVD_INTR_MASK.addr, ~0u);
    wr(os, GUC_SG_INTR_MASK.addr, ~0u);
    os->irq_gfx = MOCK_IRQ_STALE_MASTER;
    /* GU misc and the PCU as a firmware may leave them: unmasked, enabled, something latched */
    wr(os, GU_MISC_IRQ_OFFSET + 8, 0x1);
    wr(os, GU_MISC_IRQ_OFFSET + 12, GU_MISC_GSE);
    wr(os, PCU_IRQ_OFFSET + 8, 0x2);
    wr(os, PCU_IRQ_OFFSET + 12, 0x3);

    /*
     * What level 3 reads. An A750-like card: 28 of 32 DSS (the first four are fused off, so nothing replicated per
     * DSS can be read with the steering left at its default), two video decoders (0 and 2), two enhancers.
     */
    wr(os, 0x913c, 0xfffffff0);                         /* geometry DSS */
    wr(os, 0x9144, 0xfffffff0);                         /* compute DSS */
    wr(os, 0x9140, 0x00030005);                         /* media engines present */
    wr(os, 0xfdc, 1u << 31);                            /* steering: multicast, group 0, instance 0 */
    wr(os, 0xe7c8, 0x00000100);                         /* replicated registers with bits of their own to keep */
    wr(os, 0xe7cc, 0x00000001);
    /* the engines as a reset leaves them: legacy mode, ring stopped and idle, no status page */
    for (i = 0; i < MOCK_ENGINES; i++) {
        wr(os, os->eng[i].base + ENG_MODE, 0);
        wr(os, os->eng[i].base + ENG_MI_MODE, STOP_RING | (1u << 9));
        wr(os, os->eng[i].base + ENG_HWS_PGA, 0);
    }
}

struct xe_os *mock_create(void)
{
    struct xe_os *os = calloc(1, sizeof(*os));
    const u64 vram = 8ull * SZ_1G;
    const u32 fb_w = 1920, fb_h = 1080, fb_stride = 1920 * 4;
    u32 i;

    os->bar0 = calloc(1, SZ_16M);
    mock_display_reset(os);
    os->heap_set = calloc(HEAP_SET_SIZE, sizeof(os->heap_set[0]));
    os->ctx = calloc(MOCK_MAX_CTX, sizeof(os->ctx[0]));
    os->eng[MOCK_RCS] = (struct mock_engine){ .name = "rcs0", .base = 0x2000, .guc_class = GUC_RENDER_CLASS };
    os->eng[MOCK_BCS] = (struct mock_engine){ .name = "bcs0", .base = 0x22000, .guc_class = GUC_BLITTER_CLASS };
    os->eng[MOCK_CCS0] = (struct mock_engine){ .name = "ccs0", .base = 0x1a000, .guc_class = GUC_COMPUTE_CLASS };
    for (i = 0; i < ARRAY_SIZE(mock_engines); i++) {
        /* the video engines, each at its place in the table whether the fuses leave it or not (eng_present) */
        static const char *const names[12] = { "vcs0", "vcs1", "vcs2", "vcs3", "vcs4", "vcs5", "vcs6", "vcs7",
                                               "vecs0", "vecs1", "vecs2", "vecs3" };
        const struct mock_engine_desc *e = &mock_engines[i];

        if (e->guc_class == GUC_VIDEO_CLASS)
            os->eng[MOCK_VCS(e->instance)] = (struct mock_engine){ .name = names[e->instance], .base = e->base,
                                                                   .guc_class = GUC_VIDEO_CLASS };
        else if (e->guc_class == GUC_VIDEOENHANCE_CLASS)
            os->eng[MOCK_VECS(e->instance)] = (struct mock_engine){ .name = names[8 + e->instance], .base = e->base,
                                                                    .guc_class = GUC_VIDEOENHANCE_CLASS };
    }
    for (i = 0; i < MOCK_ENGINES; i++) {
        os->eng[i].tlb = calloc(MOCK_TLB_ENTRIES, sizeof(os->eng[i].tlb[0]));
        os->eng[i].tlb_gen = 1;
        os->eng[i].index = (int)i;
    }
    os->user_fault_after = -1;
    os->user_pin_fail_after = -1;
    os->devid = 0x56A1;
    os->revid = 0x08;
    os->gmch_ctl = 3 << 6;                              /* 8 MiB of GTT entries */
    os->bar_start[0] = 0x6000000000ull;
    os->bar_len[0] = SZ_16M;
    os->bar_start[2] = 0x6400000000ull;
    os->bar_len[2] = 8ull * SZ_1G;                      /* Resizable BAR on */
    os->bus_base = 0x230000000ull;
    os->bus_master = true;
    os->dma_fail_after = -1;
    os->heap_fail_after = -1;

    /* video memory: address space only, until a page is used */
    os->vram_size = vram;
    os->vram_usable = vram - 96 * (u64)SZ_1M;
    os->vram_base = mmap(NULL, (size_t)vram, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (os->vram_base == MAP_FAILED) {
        fprintf(stderr, "mock: cannot reserve address space for video memory\n");
        abort();
    }
    os->vram_touched = calloc(1, (size_t)(vram >> 15));
    os->fb_start = 0;
    os->fb_end = ((u64)fb_stride * fb_h + 0xfff) & ~0xfffull;
    g_tick_os = os;

    mock_cold_regs(os);

    /* the firmware's display: pipe A, 1920x1080, linear XRGB8888, plane at GTT 0x00800000 from video memory 0 */
    wr(os, 0x70008, 1u << 31);
    wr(os, 0x60000, ((2200u - 1) << 16) | (1920 - 1));
    wr(os, 0x6000c, ((1125u - 1) << 16) | (1080 - 1));
    wr(os, 0x6001c, ((fb_w - 1) << 16) | (fb_h - 1));
    wr(os, 0x70180, (1u << 31) | (4u << 24));
    wr(os, 0x70188, fb_stride / 64);
    wr(os, 0x70190, ((fb_h - 1) << 16) | (fb_w - 1));
    wr(os, 0x7019c, MOCK_FB_GGTT);
    for (i = 0; i < (fb_stride * fb_h + 0xfff) >> 12; i++)
        mock_poke_pte(os, MOCK_FB_GGTT + ((u64)i << 12), ((u64)i << 12) | XE_GGTT_PTE_DM | XE_PAGE_PRESENT);

    os->hwconfig_size = 6 * 4;
    os->hwconfig[0] = 1;  os->hwconfig[1] = 1; os->hwconfig[2] = 1;        /* max slices = 1 */
    os->hwconfig[3] = 70; os->hwconfig[4] = 1; os->hwconfig[5] = 32;       /* max subslices = 32 */
    return os;
}

/*
 * A system sleep: the card lost its power and has it again, and the OS has put its configuration space back. What
 * was on the card is gone: every register is as a reset leaves it (no firmware's picture this time: the firmware
 * does not run at a wake), the GuC is in reset and knows no context, the engines run nothing and have cached
 * nothing, no interrupt is pending, video memory and its compression metadata hold junk and so do the global GTT's
 * entries (they are in video memory). Host memory, the OS's own state and the monitors are as they were.
 */
void mock_power_cycle(struct xe_os *os)
{
    u64 page;
    unsigned int k;

    os->power_cycles++;
    for (page = 0; page < os->vram_size >> 12; page++)
        if (os->vram_touched[page >> 3] & (1u << (page & 7)))
            memset(os->vram_base + (page << 12), MOCK_VRAM_FILL ^ 0x5a, 0x1000);
    os->fb_start = os->fb_end = 0;          /* no firmware framebuffer to keep out of */
    memset(os->bar0, 0, SZ_16M);
    memset(os->bar0 + GSM_OFFSET, MOCK_VRAM_FILL ^ 0x5a, SZ_16M - GSM_OFFSET);
    mock_cold_regs(os);

    guc_forget(os);
    os->ct_fail_reason = NULL;
    memset(os->regset_n, 0, sizeof(os->regset_n));
    os->svg_n = 0;
    tlb_flush_all(os);
    for (k = 0; k < MOCK_ENGINES; k++) {
        os->eng[k].run.active = false;
        os->eng[k].loaded = false;
        os->eng[k].restored = false;
        os->eng[k].loaded_lrca = 0;
    }
    os->ccs_pending = false;

    os->irq_msg_pending = false;
    os->irq_master = os->irq_line = false;
    os->irq_tile = 0;
    os->irq_gfx = MOCK_IRQ_STALE_MASTER;
    memset(os->irq_dw, 0, sizeof(os->irq_dw));
    memset(os->irq_dw_queued, 0, sizeof(os->irq_dw_queued));
    memset(os->irq_dw_serviced, 0, sizeof(os->irq_dw_serviced));
    memset(os->irq_dw_locked, 0, sizeof(os->irq_dw_locked));
    memset(os->irq_ident, 0, sizeof(os->irq_ident));
    memset(os->irq_ident_wait, 0, sizeof(os->irq_ident_wait));
    memset(os->irq_iir, 0, sizeof(os->irq_iir));

    /* the GSC starts anew, without its memory, and with it goes the HuC (its register was zeroed above) */
    os->gsc.me_ready = os->gsc.host_ready = os->gsc.started = os->gsc.caps = os->gsc.pxp_mode = false;
    os->gsc.connected = os->gsc.reply_pending = false;
    os->gsc.restart_at = os->gsc.pxp_client_at = 0;
    os->gsc.enumerated = os->gsc.allow_add = os->gsc.pxp_listed = false;
    os->gsc.host_flags = 0;
    os->gsc.h_wp = os->gsc.h_rp = os->gsc.m_wp = os->gsc.m_rp = 0;
    os->gsc.opmem_lo = os->gsc.opmem_hi = os->gsc.opmem_limit = 0;

    mock_display_power_cycle(os);
}

void mock_set_hwconfig(struct xe_os *os, const u32 *table, u32 dwords)
{
    memcpy(os->hwconfig, table, dwords * sizeof(u32));
    os->hwconfig_size = dwords * 4;
}

/*
 * The Metal stage. What ArcXe.cpp does with IOKit, the model does with one registry entry: attach and
 * registerService() make the service findable and tell every process that holds a publish notification for a
 * class it is of; terminate() takes it out and tells those that were told of it.
 *
 * mock_metal_devices() is Metal's loader, as read from Metal.framework of macOS 26.6.1 (-[MTLIOAccelService
 * GlobalContext init], getMetalPluginClassForService) and libsystem_sandbox (gpu_bundle_find_trusted):
 *   - the services of class IOAccelerator: a service is one if that is its class or a class above it;
 *   - of each, the string property MetalPluginName; without it the service is passed over;
 *   - <name>.bundle in /System/Library/Extensions, then in /Library/GPUBundles: the first that is there;
 *   - the class named by MetalPluginClassName (the bundle's principal class without it).
 */
static bool metal_svc_matches(const struct xe_os *os, const char *cls)
{
    return os->metal_svc.present && (!strcmp(os->metal_svc.class_name, cls) || !strcmp(os->metal_svc.super_name, cls));
}

static int mock_metal_publish(void *ctx)
{
    struct xe_os *os = ctx;
    struct arcxe_metal_service svc;
    unsigned int i;

    if (os->metal_no_registry)
        return -1;
    if (os->metal_svc.present) {
        os->metal_double_publishes++;
        return -1;
    }
    arcxe_metal_describe(&svc);
    memset(&os->metal_svc, 0, sizeof(os->metal_svc));
    snprintf(os->metal_svc.class_name, sizeof(os->metal_svc.class_name), "%s", svc.class_name);
    snprintf(os->metal_svc.super_name, sizeof(os->metal_svc.super_name), "%s", svc.super_name);
    snprintf(os->metal_svc.parent_class, sizeof(os->metal_svc.parent_class), "%s", svc.parent_class);
    for (i = 0; i < 2; i++) {
        snprintf(os->metal_svc.keys[i], sizeof(os->metal_svc.keys[i]), "%s", svc.keys[i]);
        snprintf(os->metal_svc.values[i], sizeof(os->metal_svc.values[i]), "%s", svc.values[i]);
    }
    os->metal_svc.present = true;
    os->metal_publishes++;
    if (metal_svc_matches(os, "IOAccelerator"))
        os->metal_notifications += os->metal_processes;
    return 0;
}

static void mock_metal_withdraw(void *ctx)
{
    struct xe_os *os = ctx;

    if (!os->metal_svc.present) {
        os->metal_bad_withdrawals++;
        return;
    }
    if (metal_svc_matches(os, "IOAccelerator"))
        os->metal_terminations += os->metal_processes;
    os->metal_svc.present = false;
    os->metal_withdrawals++;
}

static void mock_metal_timer_arm(void *ctx, uint64_t when_us)
{
    struct xe_os *os = ctx;

    os->metal_timer_armed = true;
    os->metal_timer_when = when_us;
    os->metal_timer_arms++;
}

static void mock_metal_timer_cancel(void *ctx)
{
    struct xe_os *os = ctx;

    os->metal_timer_armed = false;
    os->metal_timer_cancels++;
}

const struct arcxe_metal_ops mock_metal_ops = {
    .publish = mock_metal_publish,
    .withdraw = mock_metal_withdraw,
    .timer_arm = mock_metal_timer_arm,
    .timer_cancel = mock_metal_timer_cancel,
};

bool mock_metal_timer_run(struct xe_os *os, struct arcxe_metal *m, u64 now_us)
{
    if (!os->metal_timer_armed || now_us < os->metal_timer_when)
        return false;
    os->metal_timer_armed = false;
    os->metal_timer_fires++;
    arcxe_metal_timer(m, &mock_metal_ops, os, now_us);
    return true;
}

int mock_metal_devices(const struct xe_os *os, char *bundle, size_t bundle_len, char *cls, size_t cls_len)
{
    static const char *const dirs[] = { "/System/Library/Extensions", "/Library/GPUBundles" };
    const char *name = NULL, *cls_name = "";
    char path[160];
    unsigned int i, d, b;

    if (bundle_len)
        bundle[0] = 0;
    if (cls_len)
        cls[0] = 0;
    if (!metal_svc_matches(os, "IOAccelerator"))
        return 0;
    for (i = 0; i < 2; i++) {
        if (!strcmp(os->metal_svc.keys[i], "MetalPluginName"))
            name = os->metal_svc.values[i];
        else if (!strcmp(os->metal_svc.keys[i], "MetalPluginClassName"))
            cls_name = os->metal_svc.values[i];
    }
    if (!name || !name[0])
        return 0;
    for (d = 0; d < 2; d++) {
        snprintf(path, sizeof(path), "%s/%s.bundle", dirs[d], name);
        for (b = 0; b < 4; b++) {
            if (os->metal_bundles[b] && !strcmp(os->metal_bundles[b], path)) {
                snprintf(bundle, bundle_len, "%s", path);
                snprintf(cls, cls_len, "%s", cls_name);
                return 1;
            }
        }
    }
    return 0;
}

void mock_set_firmware(struct xe_os *os, const void *data, size_t size)
{
    os->fw_file = data;
    os->fw_file_size = size;
    os->fw_data = data;
    os->fw_size = size;
}

void mock_destroy(struct xe_os *os)
{
    unsigned int i;

    for (i = 0; i < MOCK_MAX_VRAM_MAPS; i++)
        if (os->vram[i].cpu && os->vram[i].detached)
            free(os->vram[i].cpu);
    if (g_tick_os == os)
        g_tick_os = NULL;
    munmap(os->vram_base, (size_t)os->vram_size);
    for (i = 0; i < MOCK_ENGINES; i++)
        free(os->eng[i].tlb);
    free(os->ctx);
    heap_kept_free(os);
    free(os->heap_set);
    free(os->vram_touched);
    free(os->bar0);
    for (i = 0; i < sizeof(os->surfaces) / sizeof(os->surfaces[0]); i++)
        free(os->surfaces[i].mem);
    free(os);
}

/*
 * The pipe stage. What kexts/ArcXe/arcxe_pipe.h's callers do with IOKit and IOSurface, the model
 * does with tables of its own, as read from macOS 26.6.1 on an A750 machine (docs/HOW-IT-WORKS.md, section 9).
 *
 * Apple's base class of the AGDC object (AppleGraphicsDeviceControl::start): it asks the object attribute 1 with
 * 0x2c bytes for the answer and, if the answer says class 1 or 2, attribute 0x980 with 0xdc; it keeps both in a
 * table of sixteen (an object that finds no free place is started all the same, without one); it registers the
 * service. Its stop takes the object out of the table. Its user client lets a task in that holds one of two
 * entitlements, unless the object's own newUserClient decides otherwise, which this driver's does: it lets in no
 * process but the one of the boot session (arcxe_boot.h; ArcXe.cpp, ArcXeGraphicsDeviceControl::newUserClient),
 * and none when there is no session. agdc_lets_tasks_in stands for that admission: off, as it starts, the object
 * lets nobody in.
 */
#define MOCK_AGDC_TABLE 16

static int mock_agdc_publish(void *ctx)
{
    struct xe_os *os = ctx;
    uint8_t vendor[ARCXE_AGDC_VENDOR_BYTES], fbs[ARCXE_AGDC_FBS_BYTES];
    size_t size;
    u32 cls;

    if (os->agdc_no_registry || !os->agdc)
        return -1;
    if (os->agdc_svc.present) {
        os->agdc_double_publishes++;
        return -1;
    }
    /* the base class's start: its two questions, which the object must be able to answer before it is started */
    memset(vendor, 0xa5, sizeof(vendor));
    size = sizeof(vendor);
    if (arcxe_agdc_attribute(os->agdc, ARCXE_AGDC_ATTR_VENDOR, NULL, 0, vendor, &size) != ARCXE_KIO_OK) {
        os->agdc_start_refused++;
        return -1;
    }
    memcpy(&cls, vendor + 0x28, 4);
    if (cls == 1 || cls == 2) {
        memset(fbs, 0xa5, sizeof(fbs));
        size = sizeof(fbs);
        if (arcxe_agdc_attribute(os->agdc, ARCXE_AGDC_ATTR_FBS, NULL, 0, fbs, &size) != ARCXE_KIO_OK) {
            os->agdc_start_refused++;
            return -1;
        }
    }
    memset(&os->agdc_svc, 0, sizeof(os->agdc_svc));
    snprintf(os->agdc_svc.class_name, sizeof(os->agdc_svc.class_name), "ArcXeGraphicsDeviceControl");
    snprintf(os->agdc_svc.super_name, sizeof(os->agdc_svc.super_name), "AppleGraphicsDeviceControl");
    snprintf(os->agdc_svc.parent_class, sizeof(os->agdc_svc.parent_class), "ArcXe");
    os->agdc_svc.table_index = os->agdc_table_others < MOCK_AGDC_TABLE ? os->agdc_table_others : -1;
    os->agdc_svc.registry_id = 0x100000900ull + (u64)os->agdc_publishes;
    os->agdc_svc.present = true;
    os->agdc_publishes++;
    return 0;
}

static void mock_agdc_withdraw(void *ctx)
{
    struct xe_os *os = ctx;

    if (!os->agdc_svc.present) {
        os->agdc_bad_withdrawals++;
        return;
    }
    os->agdc_svc.present = false;
    os->agdc_svc.table_index = -1;
    os->agdc_withdrawals++;
}

static void mock_agdc_timer_arm(void *ctx, uint64_t when_us)
{
    struct xe_os *os = ctx;

    os->agdc_timer_armed = true;
    os->agdc_timer_when = when_us;
    os->agdc_timer_arms++;
}

static void mock_agdc_timer_cancel(void *ctx)
{
    struct xe_os *os = ctx;

    os->agdc_timer_armed = false;
    os->agdc_timer_cancels++;
}

const struct arcxe_metal_ops mock_agdc_ops = {
    .publish = mock_agdc_publish,
    .withdraw = mock_agdc_withdraw,
    .timer_arm = mock_agdc_timer_arm,
    .timer_cancel = mock_agdc_timer_cancel,
};

bool mock_agdc_timer_run(struct xe_os *os, struct arcxe_metal *m, u64 now_us)
{
    if (!os->agdc_timer_armed || now_us < os->agdc_timer_when)
        return false;
    os->agdc_timer_armed = false;
    arcxe_metal_timer(m, &mock_agdc_ops, os, now_us);
    return true;
}

u64 mock_registry_id(void *ctx, u64 object)
{
    struct xe_os *os = ctx;

    if (object && object == os->pipe_fb_object)
        return os->pipe_fb_id;
    if (object && object == os->pipe_pci_object)
        return os->pipe_pci_id;
    return 0;
}

/* The class's own user client: the entitlement, the sizes the base class insists on for the attributes it knows,
 * and for 0x980 the objects turned into registry IDs. */
u32 mock_agdc_user_attribute(struct xe_os *os, bool task_entitled, u32 attr, const void *in, size_t in_size, void *out,
                             size_t *out_size)
{
    u32 r;

    os->agdc_client_opens++;
    if (!os->agdc_svc.present)
        return ARCXE_KIO_NO_DEVICE;
    if (!os->agdc_lets_tasks_in || !task_entitled) {
        os->agdc_client_refusals++;
        return ARCXE_KIO_NOT_PERMITTED;
    }
    if (attr == ARCXE_AGDC_ATTR_PIPELINE && (in_size != ARCXE_AGDC_PIPELINE_BYTES || !in || !out || !out_size ||
                                             *out_size != ARCXE_AGDC_PIPELINE_BYTES))
        return ARCXE_KIO_BAD_ARGUMENT;
    if (attr == ARCXE_AGDC_ATTR_FBS && (!out || !out_size || *out_size != ARCXE_AGDC_FBS_BYTES))
        return ARCXE_KIO_BAD_ARGUMENT;
    r = arcxe_agdc_attribute(os->agdc, attr, in, in_size, out, out_size);
    if (r == ARCXE_KIO_OK && attr == ARCXE_AGDC_ATTR_FBS)
        arcxe_agdc_fbs_ids(out, mock_registry_id, os);
    return r;
}

/* IOSurface: IOSurfaceRoot::lookupSurface(id, task) gives the surface with a reference for the caller, or
 * nothing for an ID that is not there or is another task's; the reference alone keeps the memory. */
u32 mock_surface_create(struct xe_os *os, const void *task, u32 width, u32 height, u32 bytes_per_row, u32 format)
{
    unsigned int i;

    for (i = 0; i < sizeof(os->surfaces) / sizeof(os->surfaces[0]); i++) {
        struct mock_surface *s = &os->surfaces[i];

        if (s->id || s->mem)
            continue;
        memset(s, 0, sizeof(*s));
        s->bytes = (u64)bytes_per_row * height;
        s->mem = calloc(1, (size_t)s->bytes + 1);
        if (!s->mem)
            return 0;
        s->id = ++os->surface_next_id + 0x40;
        s->width = width;
        s->height = height;
        s->bytes_per_row = bytes_per_row;
        s->format = format;
        s->task = task;
        s->user_refs = 1;
        return s->id;
    }
    return 0;
}

struct mock_surface *mock_surface(struct xe_os *os, u32 id)
{
    unsigned int i;

    for (i = 0; i < sizeof(os->surfaces) / sizeof(os->surfaces[0]); i++)
        if (id && os->surfaces[i].id == id)
            return &os->surfaces[i];
    return NULL;
}

static void mock_surface_drop(struct xe_os *os, struct mock_surface *s)
{
    if (s->user_refs || s->kernel_refs)
        return;
    /* (the memory is poisoned first: a pipe that still read it would copy this) */
    memset(s->mem, 0xdd, (size_t)s->bytes);
    free(s->mem);
    memset(s, 0, sizeof(*s));
    os->surface_frees++;
}

void mock_surface_free(struct xe_os *os, u32 id)
{
    struct mock_surface *s = mock_surface(os, id);

    if (!s || !s->user_refs)
        return;
    s->user_refs = 0;
    /* its ID finds nothing from now on, whoever still holds the object */
    if (s->kernel_refs)
        s->id = 0x80000000u | s->id;
    mock_surface_drop(os, s);
}

static int mock_pipe_surface(void *ctx, uint64_t owner, uint32_t id, int write, struct arcxe_pipe_image *im)
{
    struct xe_os *os = ctx;
    struct mock_surface *s = (id & 0x80000000u) ? NULL : mock_surface(os, id);

    (void)write;
    os->surface_lookups++;
    /* (the owner of a pipe client is its task) */
    if (!s || !s->user_refs || (uint64_t)(uintptr_t)s->task != owner || s->no_memory || s->is_protected) {
        os->surface_misses++;
        return -1;
    }
    s->kernel_refs++;
    memset(im, 0, sizeof(*im));
    im->base = s->mem;
    im->bytes = s->bytes;
    im->width = s->width;
    im->height = s->height;
    im->bytes_per_row = s->bytes_per_row;
    im->format = s->format;
    im->id = id;
    return 0;
}

static void mock_pipe_release(void *ctx, uint64_t owner, struct arcxe_pipe_image *im)
{
    struct xe_os *os = ctx;
    unsigned int i;

    (void)owner;
    for (i = 0; i < sizeof(os->surfaces) / sizeof(os->surfaces[0]); i++) {
        struct mock_surface *s = &os->surfaces[i];

        if (s->mem && s->mem == im->base && s->kernel_refs > 0) {
            s->kernel_refs--;
            os->surface_releases++;
            mock_surface_drop(os, s);
            return;
        }
    }
    os->surface_bad_releases++;
}

static int mock_pipe_message(void *ctx, uint64_t owner, const uint64_t words[ARCXE_PIPE_MESSAGE_WORDS])
{
    struct xe_os *os = ctx;

    if (owner == os->pipe_dead_port || os->pipe_message_count == (int)(sizeof(os->pipe_messages) / sizeof(os->pipe_messages[0]))) {
        os->pipe_messages_lost++;
        return -1;
    }
    os->pipe_messages[os->pipe_message_count].owner = owner;
    memcpy(os->pipe_messages[os->pipe_message_count].words, words, ARCXE_PIPE_MESSAGE_WORDS * sizeof(words[0]));
    os->pipe_message_count++;
    return 0;
}

const struct arcxe_pipe_ops mock_pipe_ops = {
    .surface = mock_pipe_surface,
    .release = mock_pipe_release,
    .message = mock_pipe_message,
};

/* "<key>name</key><true/>" in a dictionary's serialized text: what the presentation code reads as a byte above 0 */
static bool mock_caps_true(const char *text, const char *key)
{
    char want[96];

    snprintf(want, sizeof(want), "<key>%s</key><true/>", key);
    return strstr(text, want) != NULL;
}

/*
 * The presentation code's way to a display pipe for a framebuffer, as read from IOPresentment
 * (ioPresentmentCreateAssociationMap, IOPresentmentCreateForRegistryID):
 *   1. every service of class AppleGraphicsDeviceControl is opened and asked attribute 1; one whose answer says
 *      class 1 or 2 is a GPU's;
 *   2. it is asked attribute 0x980: the framebuffers' registry IDs. A framebuffer has a pipe only if it is listed;
 *   3. the device must have a service of class IOAccelerator, which is opened with type 4, told the pipe's index
 *      (selector 0) and asked for its capabilities (selector 2): both keys must be there;
 *   4. the client is closed and opened a second time.
 */
enum mock_presentment_result mock_presentment(struct xe_os *os, u64 fb_registry_id, bool door, bool task_entitled, bool is_root)
{
    uint8_t vendor[ARCXE_AGDC_VENDOR_BYTES], fbs[ARCXE_AGDC_FBS_BYTES];
    struct arcxe_pipe_client client;
    char caps[512];
    size_t size, len;
    u32 r, cls, n, i;
    u64 id;
    int open;
    bool listed = false;

    if (!os->agdc_svc.present || !os->agdc)
        return MOCK_PRESENTMENT_NO_AGDC;
    size = sizeof(vendor);
    if (door)
        r = arcxe_agdc_attribute(os->agdc, ARCXE_AGDC_ATTR_VENDOR, NULL, 0, vendor, &size);
    else
        r = mock_agdc_user_attribute(os, task_entitled, ARCXE_AGDC_ATTR_VENDOR, NULL, 0, vendor, &size);
    if (r == ARCXE_KIO_NOT_PERMITTED)
        return MOCK_PRESENTMENT_AGDC_CLOSED;
    memcpy(&cls, vendor + 0x28, 4);
    if (r != ARCXE_KIO_OK || (cls != 1 && cls != 2))
        return MOCK_PRESENTMENT_NOT_A_GPU;
    size = sizeof(fbs);
    if (door) {
        r = arcxe_agdc_attribute(os->agdc, ARCXE_AGDC_ATTR_FBS, NULL, 0, fbs, &size);
        if (r == ARCXE_KIO_OK)
            arcxe_agdc_fbs_ids(fbs, mock_registry_id, os);
    } else {
        r = mock_agdc_user_attribute(os, task_entitled, ARCXE_AGDC_ATTR_FBS, NULL, 0, fbs, &size);
    }
    if (r != ARCXE_KIO_OK)
        return MOCK_PRESENTMENT_NO_FB;
    memcpy(&n, fbs + 0x30, 4);
    for (i = 0; i < n && i < 20; i++) {
        memcpy(&id, fbs + 0x3c + 8 * i, 8);
        if (id && id == fb_registry_id)
            listed = true;
    }
    if (!listed)
        return MOCK_PRESENTMENT_NO_FB;
    if (!os->pipe_accel_present)
        return MOCK_PRESENTMENT_NO_ACCEL;
    for (open = 0; open < 2; open++) {
        if (arcxe_pipe_may_open(os->pipe_accel_allows, is_root, ARCXE_PIPE_CLIENT_TYPE, 0) != ARCXE_KIO_OK)
            return MOCK_PRESENTMENT_NO_CLIENT;
        arcxe_pipe_client_init(&client, 0x7001);
        if (arcxe_pipe_set_index(&client, 0, &id) != ARCXE_KIO_OK)
            return MOCK_PRESENTMENT_NO_CLIENT;
        if (open == 0) {
            if (arcxe_pipe_caps(&client, caps, sizeof(caps), &len) != ARCXE_KIO_OK || !len || caps[len - 1] ||
                !mock_caps_true(caps, "DisplayPipeSupported") || !mock_caps_true(caps, "TransactionsSupported"))
                return MOCK_PRESENTMENT_NO_CAPS;
        }
        arcxe_pipe_close(&client);
    }
    return MOCK_PRESENTMENT_PIPE;
}
