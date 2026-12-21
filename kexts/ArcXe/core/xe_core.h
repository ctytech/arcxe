/* SPDX-License-Identifier: MIT */
/*
 * ArcXe core: bring-up of an Intel Arc A-series (DG2) card, ported from the Linux xe driver (v6.12, MIT,
 * Copyright (c) Intel Corporation) to plain C over the small OS interface in os/xe_os.h.
 *
 * The register and firmware-interface definitions are Linux's own headers, unmodified, in vendor/linux. The code
 * in this directory follows the xe file of the same name; each file names the functions it was ported from.
 */
#ifndef XE_CORE_H
#define XE_CORE_H

#include <linux/types.h>
#include <linux/bits.h>
#include <linux/bitfield.h>
#include <linux/build_bug.h>
#include <linux/compiler.h>

#include "regs/xe_reg_defs.h"
#include "regs/xe_regs.h"
#include "regs/xe_gt_regs.h"
#include "regs/xe_guc_regs.h"
#include "regs/xe_gtt_defs.h"
#include "regs/xe_bars.h"
#include "regs/xe_lrc_layout.h"
#include "abi/guc_communication_ctb_abi.h"
#include "xe_guc_fwif.h"
#include "xe_step_types.h"

#include "xe_os.h"
#include "xe_display.h"

/* Errors are negative; the numbers are Darwin's errno values so a log line reads the same on both sides. */
#define XE_EPERM      1
#define XE_ENOENT     2
#define XE_EIO        5
#define XE_ENXIO      6
#define XE_E2BIG      7
#define XE_ENOEXEC    8
#define XE_ENOMEM     12
#define XE_EACCES     13
#define XE_EFAULT     14
#define XE_EBUSY      16
#define XE_ENODEV     19
#define XE_EINVAL     22
#define XE_ENOTTY     25
#define XE_ENOSPC     28
#define XE_EPIPE      32
#define XE_EAGAIN     35        /* from a client call: not yet, call again (the OS layer does, after a pause) */
#define XE_ETIMEDOUT  60
#define XE_ECANCELED  89
#define XE_EPROTO     100
#define XE_ETIME      101       /* what Linux's waits return when their time is up */
#define XE_EOPNOTSUPP 102       /* part of Linux's interface that is not ported */

/*
 * How far the driver may go. Each level includes the ones below it.
 *   1  look only: wake the GT, read identity, memory layout and what the firmware left on the display
 *   2  start the GuC: map host memory in the global GTT, load and authenticate the firmware, ask it for hwconfig
 *   3  run a batch: reload the GuC for submission, open its buffer channel, set up the render engine, build one
 *      context with its own page tables and have the GPU execute a self-test batch in it
 *   4  memory: manage video memory, put buffers in it, map them in an address space with the page sizes the card
 *      wants, have the GPU read and write them, and change a mapping while the GPU is using the address space
 *   5  migrate: set up the copy engine, run more than one context at a time, give the copy engine a context with an
 *      address space of its own, and use it to clear and copy buffers; a new buffer for a process is cleared
 *   6  clients: record the default context image of each engine class, so that a new context starts from known
 *      register state; then serve processes through Linux's xe interface (buffers, address spaces, contexts, jobs,
 *      sync objects), tried first by a client inside the driver, and stay up for clients afterwards
 *   7  interrupts: the card's interrupt is taken, the GuC's and the engines' interrupts are unmasked, and from then
 *      on a wait for the GuC or for a job sleeps until the interrupt instead of looking again and again
 *   8  state: the register state a 3D job relies on. The GT's workarounds and tunings, the engines' whitelists, the
 *      context workarounds recorded into the default context images, the MOCS table, the GuC's frequency control
 *      started, and a timer that takes a context away when its job has run for too long with nobody waiting
 * Not a level of its own: with media=1 in the config a level 8 run goes on to the video engines (xe_media.c). They
 * are set up, each runs a batch, their classes' default context images are recorded, and a client inside the driver
 * runs jobs on them; then processes are offered them. A stage of these that fails leaves the device serving without
 * video engines.
 */
#define XE_LEVEL_OFF    0
#define XE_LEVEL_PROBE  1
#define XE_LEVEL_GUC    2
#define XE_LEVEL_BATCH  3
#define XE_LEVEL_MEMORY 4
#define XE_LEVEL_MIGRATE 5
#define XE_LEVEL_CLIENT 6
#define XE_LEVEL_IRQ    7
#define XE_LEVEL_STATE  8
#define XE_LEVEL_MAX    XE_LEVEL_STATE

enum xe_stage {
    XE_STAGE_NONE = 0,
    XE_STAGE_IDENT,         /* the PCI ID is a DG2 this driver knows */
    XE_STAGE_MMIO,          /* the register BAR answers */
    XE_STAGE_PCODE,         /* the card's power controller finished starting */
    XE_STAGE_LMEM,          /* the card's firmware trained video memory */
    XE_STAGE_FORCEWAKE,     /* the GT power well wakes when asked */
    XE_STAGE_VRAM,          /* video memory layout read */
    XE_STAGE_GGTT,          /* global GTT located and sized */
    XE_STAGE_DISPLAY,       /* firmware display state read */
    XE_STAGE_GUC_FW,        /* GuC firmware file found and well formed */
    XE_STAGE_WOPCM,         /* GuC's protected memory partitioned */
    XE_STAGE_GUC_LOADED,    /* GuC authenticated by the boot ROM and running */
    XE_STAGE_HWCONFIG,      /* GuC answered a request and wrote its hwconfig table into host memory */
    XE_STAGE_GT_INIT,       /* engines read from the fuses, register steering chosen, PAT programmed */
    XE_STAGE_GUC_SUBMISSION,/* GuC reloaded with the full ADS: it knows the engines and can schedule */
    XE_STAGE_GUC_CT,        /* buffer-based message channel registered; a request went out and its reply came back */
    XE_STAGE_ENGINE,        /* render engine (RCS0) set up for execlist-mode submission */
    XE_STAGE_CONTEXT,       /* page tables in video memory, context image, ring and batch built */
    XE_STAGE_FIRST_BATCH,   /* the GPU executed the batch: its write is in host memory */
    XE_STAGE_MEM_OBJECTS,   /* video memory manager up; buffers in video memory and system memory; BAR 2 reads back */
    XE_STAGE_MEM_BIND,      /* an address space with 4 KiB, 64 KiB and 2 MiB entries built, and a context on it */
    XE_STAGE_MEM_BATCH,     /* the GPU ran a batch from video memory and wrote and read every buffer */
    XE_STAGE_MEM_SCRATCH,   /* unmapped addresses read as zero and swallow writes (when the space has scratch) */
    XE_STAGE_MEM_REBIND,    /* a mapping was replaced under a running batch and the GPU followed the new one */
    XE_STAGE_ENGINE_BCS,    /* copy engine (BCS0) set up for execlist-mode submission */
    XE_STAGE_COPY_BATCH,    /* two contexts at once, on the render and the copy engine: each ran its batch */
    XE_STAGE_MIGRATE,       /* the copy engine's own context and address space; it wrote a page-table entry and used it */
    XE_STAGE_MIG_CLEAR,     /* a buffer the render engine filled was cleared by the copy engine */
    XE_STAGE_MIG_COPY,      /* system memory copied to video memory and back, and found unchanged */
    XE_STAGE_MIG_FRESH,     /* a new buffer for a process, where that data was, reads as zero */
    XE_STAGE_DEFAULT_LRC,   /* default context images recorded for the render and copy engines, and given to the GuC */
    XE_STAGE_CLIENT_OPEN,   /* two clients opened inside the driver; the device queries answer consistently */
    XE_STAGE_CLIENT_EXEC,   /* a client made buffers, an address space and a context, and ran jobs through the calls */
    XE_STAGE_CLIENT_ISOLATION, /* a second client saw neither the first one's memory nor its registers nor its handles */
    XE_STAGE_CLIENT_CLOSE,  /* closing the clients gave everything back; the device now serves processes */
    XE_STAGE_IRQ_INSTALL,   /* the card's interrupt taken from the OS, every source masked, the master enabled: it is quiet */
    XE_STAGE_IRQ_GUC,       /* the GuC's interrupt unmasked: the wait for its message was ended by the interrupt */
    XE_STAGE_IRQ_ENGINE,    /* the engines' user interrupts unmasked: the wait for a job on each was ended by its interrupt */
    XE_STAGE_IRQ_CLIENT,    /* a client's waits (on a sync object, of an exec that must wait) slept until the interrupt */
    XE_STAGE_WA_GT,         /* the GT's workarounds and tunings written; every one reads back as set */
    XE_STAGE_WA_ENGINE,     /* the engines' workarounds read back as set */
    XE_STAGE_WA_WHITELIST,  /* the engines' whitelist slots written and read back; a batch reads a register through one */
    XE_STAGE_WA_LRC,        /* the context workarounds recorded into the default images; a new context has their values */
    XE_STAGE_MOCS,          /* the MOCS table programmed; its registers read back */
    XE_STAGE_GUC_PC,        /* the GuC's frequency control started; limits set; the frequency read idle and under load */
    XE_STAGE_JOB_TIMER,     /* a job that never ends, with nobody waiting: the timer took its context away */
    XE_STAGE_MEDIA_ENGINES, /* the video engines (decoders, enhancers) set up for execlist-mode submission */
    XE_STAGE_MEDIA_BATCH,   /* every video engine executed a batch, and its user interrupt came for it */
    XE_STAGE_MEDIA_LRC,     /* the default context images of the two video classes recorded and given to the GuC */
    XE_STAGE_MEDIA_CLIENT,  /* a client ran jobs on every video engine through the calls; processes are offered them */
    XE_STAGE_MEDIA_HUC,     /* the card's GSC loaded and verified the HuC firmware: clients are told there is one */
    XE_STAGE_COUNT
};

const char *xe_stage_name(enum xe_stage stage);

enum xe_subplatform { XE_DG2_G10 = 10, XE_DG2_G11 = 11, XE_DG2_G12 = 12 };

/*
 * What Linux's rule tables test a device for (xe_rtp.c): the names its tables are written with. This driver
 * identifies one platform; Linux's xe_platform_types.h lists the others.
 */
enum xe_platform { XE_PLATFORM_UNINITIALIZED = 0, XE_DG2 };
#define XE_SUBPLATFORM_DG2_G10  XE_DG2_G10
#define XE_SUBPLATFORM_DG2_G11  XE_DG2_G11
#define XE_SUBPLATFORM_DG2_G12  XE_DG2_G12

struct xe_device_info {
    u8  platform;               /* enum xe_platform */
    u8  subplatform;            /* enum xe_subplatform */
    u8  step_graphics;          /* enum xe_step (xe_step_types.h), from the PCI revision */
    u8  step_media;
    u32 graphics_verx100;       /* 1255: Xe_HPG (graphics_xehpg in Linux's xe_pci.c) */
    u32 media_verx100;          /* 1255: Xe_HPM (media_xehpm) */
    bool is_dgfx;
};

/* --- force wake --------------------------------------------------------------------------------------------- */
enum xe_fw_domain_id {
    XE_FW_GT = 0,
    XE_FW_RENDER,
    XE_FW_MEDIA_VDBOX0,         /* one well per video decoder, and per video enhancer: woken by level 8 for the
                                   GT's workarounds, and by whoever touches that engine's registers (xe_media.c) */
    XE_FW_MEDIA_VDBOX7 = XE_FW_MEDIA_VDBOX0 + 7,
    XE_FW_MEDIA_VEBOX0,
    XE_FW_MEDIA_VEBOX3 = XE_FW_MEDIA_VEBOX0 + 3,
    XE_FW_DOMAIN_COUNT
};

struct xe_fw_domain {
    u32 reg_ctl;
    u32 reg_ack;
    u32 ref;
};

/* --- video memory ------------------------------------------------------------------------------------------- */
struct xe_vram {
    u64 io_start;               /* BAR 2 */
    u64 io_size;
    u64 tile_offset;            /* start of this tile in the card's address space (0 on DG2) */
    u64 actual_size;            /* what the card has */
    u64 usable_size;            /* minus what the card keeps for itself (flat CCS, stolen) */
    u64 cpu_visible;            /* min(usable, BAR 2): below usable on a small-BAR setup */
    u64 stolen_base;            /* offset of the stolen region, 0 if none */
    u64 stolen_size;
    u32 tile_addr_range;        /* raw register values, for the report */
    u32 flat_ccs_base;
    u64 dsm_base;
};

/* --- global GTT --------------------------------------------------------------------------------------------- */
#define XE_GGTT_MAX_RESERVED 8

struct xe_ggtt {
    u32 gsm_size;               /* bytes of page-table entries */
    u64 size;                   /* address space they cover */
    u64 floor;                  /* lowest address the driver may use (below it is WOPCM) */
    u64 next_top;               /* allocations grow down from here */
    struct { u64 start, end; } reserved[XE_GGTT_MAX_RESERVED];
    unsigned int nreserved;
    u32 writes;                 /* entries written, for the report */
};

/* --- what the firmware left on the display ------------------------------------------------------------------- */
#define XE_MAX_PIPES 4

struct xe_pipe_state {
    bool enabled;               /* transcoder running */
    bool plane_enabled;         /* primary plane on */
    bool plane_linear;          /* not tiled */
    bool plane_xrgb8888;
    bool pte_present;
    bool pte_lmem;
    u32  transconf, ddi_func_ctl;
    u32  htotal, vtotal, hactive, vactive;
    u32  src_w, src_h;
    u32  plane_ctl, plane_stride_reg, plane_surf, plane_size_reg;
    u32  plane_w, plane_h, stride_bytes;
    u32  cursor_ctl, cursor_base;
    u64  pte;                   /* global GTT entry behind plane_surf */
    u64  lmem_offset;           /* where in video memory the plane's first page is */
    u64  phys;                  /* CPU address of that page through BAR 2, 0 when it is not CPU visible */
};

/* --- engines ----------------------------------------------------------------------------------------------- */
/* Both enums are Linux's (xe_hw_engine_types.h): the GuC interface and the fuse decoding count in these terms. */
enum xe_engine_class {
    XE_ENGINE_CLASS_RENDER = 0,
    XE_ENGINE_CLASS_VIDEO_DECODE = 1,
    XE_ENGINE_CLASS_VIDEO_ENHANCE = 2,
    XE_ENGINE_CLASS_COPY = 3,
    XE_ENGINE_CLASS_OTHER = 4,
    XE_ENGINE_CLASS_COMPUTE = 5,
    XE_ENGINE_CLASS_MAX = 6,
};

enum xe_hw_engine_id {
    XE_HW_ENGINE_RCS0,
    XE_HW_ENGINE_BCS0, XE_HW_ENGINE_BCS1, XE_HW_ENGINE_BCS2, XE_HW_ENGINE_BCS3, XE_HW_ENGINE_BCS4,
    XE_HW_ENGINE_BCS5, XE_HW_ENGINE_BCS6, XE_HW_ENGINE_BCS7, XE_HW_ENGINE_BCS8,
    XE_HW_ENGINE_VCS0, XE_HW_ENGINE_VCS1, XE_HW_ENGINE_VCS2, XE_HW_ENGINE_VCS3, XE_HW_ENGINE_VCS4,
    XE_HW_ENGINE_VCS5, XE_HW_ENGINE_VCS6, XE_HW_ENGINE_VCS7,
    XE_HW_ENGINE_VECS0, XE_HW_ENGINE_VECS1, XE_HW_ENGINE_VECS2, XE_HW_ENGINE_VECS3,
    XE_HW_ENGINE_CCS0, XE_HW_ENGINE_CCS1, XE_HW_ENGINE_CCS2, XE_HW_ENGINE_CCS3,
    XE_HW_ENGINE_GSCCS0,
    XE_NUM_HW_ENGINES,
};
#define XE_HW_ENGINE_RCS_MASK   GENMASK_ULL(XE_HW_ENGINE_RCS0, XE_HW_ENGINE_RCS0)
#define XE_HW_ENGINE_CCS_MASK   GENMASK_ULL(XE_HW_ENGINE_CCS3, XE_HW_ENGINE_CCS0)

/* Registers an engine needs set whenever it comes out of reset: applied by the driver, restored by the GuC. */
#define XE_REG_SR_MAX 24

struct xe_reg_sr_entry {
    struct xe_reg reg;
    u32 clr_bits;
    u32 set_bits;
    u32 read_mask;              /* bits that can be read back to check the write */
};

struct xe_reg_sr {
    struct xe_reg_sr_entry entry[XE_REG_SR_MAX];    /* sorted by register address, as Linux's xarray is */
    u32 count;
    u32 errors;
};

struct xe_hw_engine {
    const char *name;           /* NULL: this card does not have the engine */
    enum xe_engine_class class;
    enum xe_hw_engine_id id;
    enum xe_fw_domain_id domain;
    u16 instance;
    u16 logical_instance;
    u32 mmio_base;
    struct xe_reg_sr reg_sr;
    struct xe_reg_sr reg_lrc;   /* registers that are part of a context: loaded by the context's first job */
    struct xe_reg_sr reg_whitelist; /* registers a batch that is not privileged may read or write (xe_reg_whitelist.c) */
    bool whitelist_applied;     /* its RING_FORCE_TO_NONPRIV slots hold the list */
    struct xe_dma hwsp;         /* hardware status page */
    u32 hwsp_ggtt;
    u32 saved_hws_pga;          /* what RING_HWS_PGA held before this driver pointed it at its own page */
    bool ring_enabled;
    /* interrupts (level 7) */
    struct xe_exec_queue *irq_queues;   /* clients' contexts on it with jobs not seen to finish (Linux: fence_irq) */
    u32 user_queues;            /* clients' contexts on it (xe_exec.c): what a queue with several placements goes by */
    u32 irq_user;               /* user interrupts: a job's end */
    u32 irq_other;              /* any other vector it raised */
};

/* --- GT: fuses, register steering --------------------------------------------------------------------------- */
enum xe_steering_type {
    XE_STEER_L3BANK,
    XE_STEER_MSLICE,
    XE_STEER_LNCF,
    XE_STEER_DSS,
    XE_STEER_IMPLICIT,          /* ranges whose steering the hardware default (set once) already gets right */
    XE_STEER_TYPES,
};

struct xe_gt {
    u32 g_dss_mask;             /* geometry DSS present, from the fuses */
    u32 c_dss_mask;             /* compute DSS present */
    u32 dss_per_grp;
    struct { u8 group, instance; } steering[XE_STEER_TYPES];
    bool steering_ready;
    u64 engine_mask;            /* BIT(enum xe_hw_engine_id) */
    struct xe_hw_engine hw_engines[XE_NUM_HW_ENGINES];
    u32 irq_master, irq_render_enable, irq_guc_enable;     /* interrupt enables as found (read only) */
    /* what Linux reports to user space only (xe_gt_topology.c, xe_gt_clock.c) */
    u32 eu_mask_per_dss;        /* a bit per EU of one DSS */
    u64 l3_bank_mask;
    u32 reference_clock;        /* Hz: what the engines' timestamps count in */
    bool user_info_ready;
    /*
     * The context image a new context of the class starts from (xe_gt_record_default_lrcs): the state the engine
     * was in after the driver's context registers were loaded, as the hardware itself saved it. NULL until recorded.
     */
    void *default_lrc[XE_ENGINE_CLASS_MAX];
    /* level 8 */
    struct xe_reg_sr reg_sr;    /* the GT's own workarounds and tunings (xe_wa.c gt_was, xe_tuning.c gt_tunings) */
    struct {
        unsigned long gt, engine, lrc, oob;     /* a bit per table entry whose rules matched (Linux: bitmaps) */
        bool oob_initialized;
    } wa_active;
    bool state_lists_ready;     /* the GT's list and the engines' whitelists have been worked out */
    bool lrc_was_recorded;      /* the default images hold the context workarounds: a context loads nothing itself */
    bool mocs_programmed;
    bool ccs_offered;           /* CCS0 passed bring-up in mode 1 and is offered to clients */
};

/* --- video memory manager (xe_ttm_vram_mgr.c) --------------------------------------------------------------- */
#define XE_VRAM_MAX_RESERVED    12

struct xe_vram_extent {
    u64 start, size;
};

struct xe_vram_mgr {
    struct xe_vram_extent *free;    /* what is free: sorted by start, no two touching */
    u32 nfree, cap;
    u64 size;                       /* the manager hands out [0, size) of video memory */
    u64 visible_size;               /* the part of that BAR 2 reaches */
    u64 avail, visible_avail;       /* bytes free in all of it, and in the visible part */
    u32 visible_spared;             /* clients' buffers sent to system memory to keep the visible part's reserve */
    u64 reserved;                   /* bytes kept out of use: the firmware's display, stolen memory */
    u64 place_start, place_size;    /* the range kept for the second head's framebuffers (xe_options), 0: none */
    struct xe_vram_extent resv[XE_VRAM_MAX_RESERVED];   /* those ranges: never handed out, never taken back */
    u32 nresv;
    u32 live;                       /* allocations not yet freed */
    bool ready;
};

#define XE_VRAM_ALLOC_VISIBLE   BIT(0)      /* must be where the CPU can reach it through BAR 2 */

/* --- buffer objects (xe_bo.c) ------------------------------------------------------------------------------- */
#define XE_BO_FLAG_SYSTEM           BIT(0)  /* system memory */
#define XE_BO_FLAG_VRAM             BIT(1)  /* video memory */
#define XE_BO_FLAG_NEEDS_CPU_ACCESS BIT(2)  /* video memory the CPU must be able to map */
#define XE_BO_FLAG_GGTT             BIT(3)  /* also mapped in the global GTT (system memory only) */
#define XE_BO_FLAG_USER             BIT(4)  /* for a process: nobody sees it before it is cleared (data and CCS) */
#define XE_BO_FLAG_CPU_WC           BIT(5)  /* a process maps it write-combined (video memory always is) */
#define XE_BO_FLAG_USERPTR          BIT(6)  /* a process's own pages, pinned (system memory): it has no handle and
                                               lives as long as its mappings do */

struct xe_bo {
    u64 size;                   /* bytes: whole 4 KiB pages of system memory, whole 64 KiB of video memory */
    u32 flags;
    u32 refs;
    u32 vmas;                   /* mappings in address spaces that refer to it */
    struct xe_dma dma;          /* system memory */
    u64 vram_offset;            /* video memory: where, counted from its start */
    void *vaddr;                /* CPU view: always for system memory, for video memory between vmap and vunmap */
    u32 vmaps;
    u32 ggtt;                   /* global GTT address, 0 when not mapped there */
    bool ccs_cleared;           /* video memory: its compression metadata (flat CCS) was cleared */
    u32 user_maps;              /* views of it in processes' address spaces */
    const struct xe_vm *private_vm;     /* made for one address space of its client: it can be mapped only there */
};

/* --- page tables and address spaces (xe_pt.c, xe_vm.c) ------------------------------------------------------- */
/*
 * On a discrete card the hardware reads page directories and tables from video memory only (their entries have no
 * bit to say otherwise), so every table is a page of video memory the CPU can reach. Tables are handed out from
 * chunks of it, each mapped once.
 */
#define XE_PT_CHUNK_SIZE        SZ_2M
#define XE_PT_CHUNK_PAGES       (XE_PT_CHUNK_SIZE / SZ_4K)
#define XE_PDES                 512u
#define XE_VM_MAX_LEVEL         3           /* the root table's level: four levels, 48 bits of address */
#define MAX_HUGEPTE_LEVEL       2           /* 1 GiB */

struct xe_pt_chunk {
    struct xe_pt_chunk *next;
    u64 offset;                 /* in video memory */
    u8 *cpu;
    u64 map[XE_PT_CHUNK_PAGES / 64];
    u32 used;
};

struct xe_pt {
    u64 dpa;                    /* the card's address of the table */
    u64 *cpu;
    u64 *shadow;                /* what the table holds, in the driver's own memory: what the driver reads */
    struct xe_pt_chunk *chunk;
    struct xe_pt **children;    /* level > 0: the table each entry points at, NULL for none or a huge entry */
    struct xe_pt *next;         /* on a list of tables waiting to be freed */
    u16 num_live;               /* entries that are not empty */
    u8 level;                   /* 0: its entries map 4 KiB pages */
};

struct xe_pt_pool {
    struct xe_pt_chunk *chunks;
    u32 nchunks;
    u32 tables;                 /* tables handed out */
    u32 tables_total;           /* ever handed out, for the report */
};

/* One mapping in an address space. */
#define XE_VMA_READ_ONLY        BIT(0)
#define XE_VMA_NULL             BIT(1)      /* maps nothing: reads give zero, writes are dropped */
/* A mapping made for jobs that are yet to be handed over, not for a batch that is running: the card is not told to
 * drop what it cached of the range (in an address space with scratch: "nothing here"). Every job drops what its
 * engine cached before its batch starts (xe_ring_ops.c), so the jobs the mapping is for see it. This is what Linux
 * does for every mapping of such an address space (xe_pt.c, bind_op_prepare), and what a process's mappings get:
 * telling the card and waiting for its answer cost more than everything else a mapping does. */
#define XE_VMA_LAZY             BIT(2)

struct xe_vma {
    struct xe_vma *next;
    u64 start, end;
    struct xe_bo *bo;           /* NULL for a null mapping */
    u64 bo_offset;
    u32 flags;
    u16 pat_index;              /* which caching mode its entries name (xe_pat.c) */
};

#define XE_VM_FLAG_SCRATCH_PAGE BIT(0)      /* unmapped addresses behave as null mappings instead of faulting */
#define XE_VM_FLAG_MIGRATION    BIT(1)      /* the copy engine's own: its tables are written by xe_migrate.c */

struct xe_vm {
    u32 flags;
    struct xe_pt *root;
    struct xe_pt *scratch_pt;   /* level 2, full of null 1 GiB entries: what an empty root entry points at */
    struct xe_vma *vmas;        /* sorted by start */
    u32 nvmas;
    u32 vma_splits;             /* mappings parted in two because a range that was unmapped or mapped over cut them */
    struct xe_vma *zombie_vmas; /* unmapped, but the card was not heard to forget them: kept until the space goes */
    struct xe_pt *zombie_pts;
    u32 queues;                 /* contexts that run in it */
    u32 tables;                 /* page tables it owns, the root and the scratch table included */
    u32 ptes_4k, ptes_64k, ptes_2m, ptes_1g;    /* leaf entries written, by the size the hardware maps with */
    u32 pt_splits;              /* entries of 2 MiB or 1 GiB replaced by a table, to take part of a mapping away */
    u32 pt_unit_splits;         /* 64 KiB units of system memory that lost their hint the same way */
    u32 invalidations;          /* range invalidations sent to the GuC */
    u32 leaked;                 /* tables and buffers deliberately not freed after a failed invalidation */
    u64 bind_gen;               /* bumped on every new mapping so queues flush TLB only when stale */
};

struct xe_lrc {
    struct xe_dma bo;           /* ring, then per-process status page, then the context image */
    u32 ggtt;
    u32 size;
    struct { u32 size, tail; } ring;
    u64 desc;                   /* context descriptor without the address */
    u32 next_seqno;
    bool from_default;          /* started from the class's default image: the engine restores its state from it */
};

/* exec queue state, as Linux's xe_guc_submit.c keeps it */
#define EXEC_QUEUE_STATE_REGISTERED         BIT(0)
#define EXEC_QUEUE_STATE_ENABLED            BIT(1)
#define EXEC_QUEUE_STATE_PENDING_ENABLE     BIT(2)
#define EXEC_QUEUE_STATE_PENDING_DISABLE    BIT(3)
#define EXEC_QUEUE_STATE_DESTROYED          BIT(4)
#define EXEC_QUEUE_STATE_RESET              BIT(6)
#define EXEC_QUEUE_STATE_BANNED             BIT(8)      /* it takes no more jobs (Linux: EXEC_QUEUE_STATE_BANNED) */
#define EXEC_QUEUE_STATE_SUBMITTED          BIT(16)     /* ArcXe: the hardware may hold this context */

/* Linux's xe_exec_queue_types.h */
#define EXEC_QUEUE_FLAG_KERNEL              BIT(0)
#define EXEC_QUEUE_FLAG_PERMANENT           BIT(1)      /* lives as long as the device does */
#define EXEC_QUEUE_FLAG_VM                  BIT(2)      /* a client's bind queue: it names binds, it has no context */
/* A client's queue whose work the GuC is to answer with a high frequency at once, where it otherwise watches the
 * load first (Linux after v6.12, the "low latency hint": xe_exec_queue.c, and init_policies in xe_guc_submit.c). */
#define EXEC_QUEUE_FLAG_LOW_LATENCY         BIT(3)
/* (guc_actions_slpc_abi.h of Linux after v6.12: what a queue's SLPM_GT_FREQUENCY policy says for such a queue, and
 * the strategy that makes the GuC act on it) */
#define SLPC_CTX_FREQ_REQ_IS_COMPUTE        BIT(28)
#define SLPC_OPTIMIZED_STRATEGY_COMPUTE     BIT(0)
#define EXEC_QUEUE_FLAG_HIGH_PRIORITY       BIT(4)      /* kernel queues only */

struct xe_exec_queue {
    struct xe_hw_engine *hwe;
    struct xe_vm *vm;           /* NULL: the context runs in the global GTT */
    struct xe_lrc lrc;
    u32 flags;
    u32 guc_id;                 /* allocated when the queue is made, the GuC's name for it until it is freed */
    u32 logical_mask;
    u32 state;
    u32 wait_seqno;             /* the job being waited for */
    struct { u32 priority, timeslice_us, preempt_timeout_us; } sched_props;
    bool lrc_regs_emitted;      /* the engine's reg_lrc list has been loaded into this context */
    /* a client's queue (xe_exec.c) */
    struct xe_file *xef;        /* NULL: the driver's own */
    struct xe_fence *pending;   /* its jobs that have not been seen to finish, oldest first */
    struct xe_fence *last;      /* the newest job's fence, kept after it finished: what an empty exec hands out */
    u32 ring_done;              /* the ring up to here has been executed */
    u64 last_bind_gen;          /* vm->bind_gen at the last job whose ring preamble flushed TLB */
    u32 jobs_submitted, jobs_completed;
    struct xe_exec_queue *irq_next, *irq_prev;  /* on its engine's list while it has pending jobs */
    bool irq_linked;
    u32 job_timeout_ms;         /* how long a job of it may run (0: the device's limit) */
    bool timer_banned;          /* it was the timer that took it away */
    bool selftest_hang;         /* the driver's self-test gave it a job that never ends: losing it is no error */
};

/*
 * What a job leaves behind for those who wait for it (Linux: a dma_fence). A queue's job has q set until it is
 * seen to have finished or the queue goes; a fence without a queue is finished. Counted by reference.
 */
struct xe_fence {
    u32 refs;
    struct xe_exec_queue *q;
    struct xe_fence *next;      /* on the queue's list of pending jobs */
    u32 seqno;
    u32 ring_end;               /* where the job's commands end in the ring */
    u64 submit_us;
    int error;                  /* 0, or why the job did not run to its end */
    bool signaled;
    /*
     * A point on a timeline (xe_sync.c; ArcXe's own code, where Linux has a dma_fence_chain). It stands for `inner`,
     * the fence that was put on the timeline at `point`, and for `prev`, whatever the sync object held before: it
     * has finished when both have. Points that were added in ascending order form a run; prev_point is the value of
     * the point before it in its run, kept after that point itself has been forgotten.
     */
    bool is_point;
    u64 point, prev_point;
    u64 run;
    struct xe_fence *inner, *prev;
    /*
     * Several jobs' fences as one (xe_sync.c; Linux: a dma_fence_array): what a transfer puts on a timeline when
     * the point it takes stands for more than one unfinished job. It has finished when each of them has. `inner`
     * of a point is a job's fence, the stub or such a set, never a point.
     */
    struct xe_fence **set;
    u32 nset;
};

/*
 * A sync object, DRM's: a place a fence can be put and waited for. Used as a timeline it holds the newest of its
 * points.
 */
struct xe_syncobj {
    struct xe_fence *fence;     /* NULL: nothing has been put there */
};

/* --- clients (xe_file.c) ------------------------------------------------------------------------------------ */
#define XE_FILE_MAX_HANDLES     (1u << 18)      /* per kind, per client */
#define XE_FILE_MAX_QUEUES      256u
#define XE_FILE_MAX_VMS         64u
#define XE_FILE_MAX_SYNCS       1024u           /* DRM_XE_MAX_SYNCS */
#define XE_FILE_MAX_SYNCOBJ_ARRAY 65536u        /* sync objects one wait, signal, reset or query may name */
#define XE_FILE_MAX_BINDS       1024u
/* (64 until ArcXe 0.21.0: with every program given a Metal device, and Mesa opening the card twice for each,
 * a desktop's own processes alone came near it. A client that asks for nothing holds a struct and no memory of
 * the card's.) */
#define XE_MAX_FILES            512u

/* Handles are small numbers from 1 up; the lowest free one is given out, as Linux's idr and xarray do. */
struct xe_handle_table {
    void **slot;                /* slot[handle - 1] */
    u32 cap, used, max;
    u32 hint;                   /* no free slot below this index */
};

/* A view of a buffer in the client's own address space. It holds the buffer until it is taken down. */
struct xe_user_map {
    struct xe_user_map *next;
    struct xe_bo *bo;
    u64 addr, size;
    void *os_handle;
};

struct xe_file {
    struct xe_file *next;       /* on the device's list */
    void *task;                 /* the OS layer's name for the process; NULL: the driver itself */
    bool admin;                 /* may raise priorities, and sees how much memory is in use */
    struct xe_handle_table bos, vms, queues, syncobjs;
    struct xe_user_map *maps;
    u32 nmaps;
    u64 sysmem_bytes;           /* system memory its buffers hold */
    u32 calls, refused;         /* calls made, and calls that ended in an error other than "again" */
};

/*
 * Level 6's own client test, run inside the driver through the same calls a process makes. Two clients, A and B:
 *   A: batch (video memory the CPU can reach), target (video memory, beyond BAR 2 when the BAR is small),
 *      result (system memory); an address space with scratch; a context on the render engine
 *   B: batch and result; an address space with scratch in which nothing is at the address A's target has
 */
#define XE_CLIENTTEST_VALUES    12

struct xe_clienttest {
    struct xe_file *a, *b;
    u32 a_vm, a_q, a_batch, a_target, a_result, a_sync[2];
    u32 b_vm, b_q, b_batch, b_result, b_sync;
    u64 batch_addr, target_addr, result_addr;
    u32 seed;
    u32 expect[XE_CLIENTTEST_VALUES], got[XE_CLIENTTEST_VALUES];
    u32 checks, mismatches, jobs, calls;
    u32 exec_us[4];
    u32 queries_ok;             /* a bit per device query that answered consistently */
    /* what the device held before the clients opened, to compare with after they closed */
    u32 base_bos, base_guc_ids, base_tables, base_allocs;
    u64 base_vram_avail;
    bool target_beyond_bar, regs_checked, regs_leaked, mem_isolated, handles_isolated;
    bool open_ok, exec_ok, isolation_ok, close_ok;
};

/* The self-test batch: one MI_STORE_DATA_IMM into a host page. */
struct xe_selftest {
    struct xe_bo *batch, *target;   /* system memory; also in the global GTT when the batch runs from there */
    u64 batch_addr, target_addr;    /* GPU addresses, in the VM or in the global GTT */
    u32 value;                      /* what the batch stores */
    u32 result;                     /* what the CPU found */
    u32 seqno;
    u32 exec_us;
    bool passed;
};

/*
 * The memory self-test of level 4. Addresses are in one address space; the buffers are:
 *   batch   64 KiB of video memory the CPU can reach: the commands
 *   vis     64 KiB of video memory the CPU can reach, mapped with 64 KiB entries
 *   huge    2 MiB of video memory the CPU can reach, mapped with one 2 MiB entry
 *   hidden  2 MiB + 128 KiB of video memory, beyond BAR 2 when the BAR is small: a 2 MiB entry and 64 KiB entries
 *   big     optional, a size from the config, beyond BAR 2: 1 GiB entries when it is that large
 *   sys     16 KiB of system memory, mapped with 4 KiB entries: where the GPU copies what the CPU cannot see
 *   spare   64 KiB of video memory the CPU can reach: what vis's address is switched to under a running batch
 *   sync    a page of system memory: how the batch and the CPU take turns
 */
#define XE_MEMTEST_VALUES   16

struct xe_memtest {
    struct xe_bo *batch, *vis, *huge, *hidden, *big, *sys, *spare, *sync;
    u64 batch_addr, vis_addr, huge_addr, hidden_addr, big_addr, sys_addr, sync_addr, hole_addr, far_hole_addr;
    u32 *batch_cpu;
    u8  *vis_cpu, *huge_cpu, *spare_cpu;
    u32 seed;                       /* the values of a run derive from it */
    u32 expect[XE_MEMTEST_VALUES], got[XE_MEMTEST_VALUES];
    u32 checks, mismatches;
    u32 jobs;
    u64 job_start_us;
    u32 exec_us[3];                 /* the three jobs: batch, scratch, rebind */
    u32 bar_checks;                 /* qwords written and read back through BAR 2 */
    u32 invalidations;              /* range invalidations the GuC acknowledged for the test's address space */
    bool hidden_beyond_bar;         /* the hidden buffer really is where the CPU cannot reach */
    bool scratch;
    bool objects_ok, bind_ok, batch_ok, scratch_ok, rebind_ok;
};

/* --- the copy engine's context (xe_migrate.c) ---------------------------------------------------------------- */
#define XE_MIGRATE_CLEAR_FLAG_BO_DATA   BIT(0)
#define XE_MIGRATE_CLEAR_FLAG_CCS_DATA  BIT(1)
#define XE_MIGRATE_CLEAR_FLAG_FULL      (XE_MIGRATE_CLEAR_FLAG_BO_DATA | XE_MIGRATE_CLEAR_FLAG_CCS_DATA)

struct xe_migrate {
    struct xe_exec_queue *q;        /* a kernel context on the copy engine */
    struct xe_vm *vm;               /* its address space: only the root is xe_vm.c's, the rest is pt_bo */
    struct xe_bo *pt_bo;            /* 32 pages of video memory: every table below the root */
    u64 *pt_cpu;
    struct xe_bo *bb_bo;            /* where its batches are written (Linux: the tile's kernel_bb_pool) */
    u32 *bb_cpu;
    u64 batch_base_ofs;             /* the batch pool's address in its address space */
    u64 cleared_mem_ofs;            /* 1 GiB of that address space that reads as zero */
    u64 min_chunk_size;             /* video memory is blitted in multiples of this */
    u32 jobs;                       /* jobs completed */
    u32 clears, copies;             /* operations completed */
    u32 ptes_emitted;               /* page-table entries the copy engine was told to write */
    u32 ccs_blits;                  /* XY_CTRL_SURF_COPY_BLT commands emitted */
    u64 bytes_cleared, bytes_copied;
    u32 last_exec_us;               /* how long the last job took, submission to completion */
    bool failed;                    /* a job did not complete: nothing more is run in this context */
};

/*
 * Level 5, the first test: two contexts registered with the GuC at once, one on the render engine and one on the
 * copy engine, each running a batch that stores a value into a host page, both through the global GTT.
 */
struct xe_copytest {
    struct xe_exec_queue *q[2];
    struct xe_bo *batch[2], *target[2];
    u32 value[2], result[2], seqno[2];
    u32 exec_us;
    bool passed;
};

/*
 * Level 5, the migrate tests. The render engine has a context and an address space of its own here, to write into
 * and read out of buffers the CPU cannot see:
 *   probe   a page of system memory the copy engine reaches through a page-table entry it wrote itself
 *   batch   128 KiB of video memory the CPU can reach: the render engine's commands
 *   res     system memory: where the render engine puts the samples it reads
 *   dirty   video memory beyond BAR 2 (when the BAR is small): samples written by the render engine, then cleared
 *   src     system memory, filled by the CPU
 *   mid     video memory beyond BAR 2: src is copied here, and from here to back
 *   back    system memory: compared with src by the CPU
 *   fresh   a new buffer for a process, created where mid was: must read as zero
 */
#define XE_MIGTEST_MAX_SAMPLES  768

struct xe_migtest {
    struct xe_bo *probe, *batch, *res, *dirty, *src, *mid, *back, *fresh;
    u32 *batch_cpu;
    u64 batch_addr, res_addr, dirty_addr, mid_addr;
    u64 size;                       /* of dirty, src, mid, back and fresh */
    u64 mid_offset;                 /* where mid was in video memory */
    u32 seed;
    u32 samples;                    /* dwords the render engine writes or reads per buffer */
    u32 checks, mismatches;
    u32 jobs;                       /* render engine jobs */
    u32 probe_value, probe_result;
    u32 clear_us, copy_us[2], fresh_us;     /* whole operations, all their passes */
    u32 passes[4];                  /* copy engine jobs: clear, copy to video memory, copy back, the new buffer */
    bool dirty_beyond_bar, mid_beyond_bar, fresh_same_place;
    bool probe_ok, clear_ok, copy_ok, fresh_ok;
};

/* --- GuC ---------------------------------------------------------------------------------------------------- */
struct xe_fw_version { u16 major, minor, patch; };

struct xe_uc_fw {
    const char *path;
    const void *data;           /* the file, from the OS layer */
    size_t size;
    u32 css_offset;
    u32 ucode_size;
    u32 rsa_size;
    u32 private_data_size;
    struct xe_fw_version release, compat;
    struct xe_dma dma;          /* the copy the GPU reads */
    u32 ggtt_addr;
};

struct xe_wopcm {
    u32 size;
    u32 guc_base;
    u32 guc_size;
    bool locked_by_firmware;    /* the registers were already locked when the driver looked */
};

/* Where the parts of the ADS are, for given list sizes (the layout moves once the engines are known). */
struct xe_guc_ads_layout {
    u32 regset_offset, regset_size;
    u32 golden_lrc_offset, golden_lrc_size;
    u32 waklv_offset, waklv_size;
    u32 capture_offset, capture_size;
    u32 um_queues_offset;
    u32 private_data_offset, private_data_size;
    u32 total;
};

/* The buffer-based message channel (CTB): two rings in host memory, host-to-GuC and GuC-to-host. */
enum xe_guc_ct_state {
    XE_GUC_CT_STATE_NOT_INITIALIZED = 0,
    XE_GUC_CT_STATE_DISABLED,
    XE_GUC_CT_STATE_STOPPED,
    XE_GUC_CT_STATE_ENABLED,
};

struct xe_guc_ctb {
    struct guc_ct_buffer_desc *desc;
    u32 *cmds;
    struct {
        u32 size;               /* dwords */
        u32 resv_space;
        u32 head, tail;
        u32 space;
        bool broken;
    } info;
};

/* A request whose reply is waited for. */
struct xe_g2h_fence {
    u32 *response_buffer;
    u32 seqno;
    u32 response_data;
    u16 response_len;
    u16 error;
    u16 hint;
    u16 reason;
    bool retry;
    bool fail;
    bool done;
};

struct xe_guc_ct {
    struct xe_dma bo;
    u32 ggtt;
    struct xe_guc_ctb h2g, g2h;
    enum xe_guc_ct_state state;
    u32 g2h_outstanding;
    u32 g2h_unreserved;         /* messages from the GuC that no sender had set room aside for */
    u32 fence_seqno;
    struct xe_g2h_fence *fence;     /* the one request in flight; Linux keeps an xarray, this driver has one sender */
    u32 msg[GUC_CTB_MSG_MAX_LEN];
    u32 h2g_sent, g2h_received;
    u32 fast_req_failures;          /* a request that expects no reply was refused by the GuC */
    u32 last_error, last_hint;
    int irq_error;                  /* what stopped the receive path in the interrupt handler, for the next waiter */
};

/* Which context IDs are in use (xe_guc_id_mgr.c). */
struct xe_guc_id_mgr {
    u64 *bitmap;
    u32 total, used;
};

/*
 * Linux's guc->submission_state: the IDs, and the context each ID stands for (an xarray there; here a table in
 * leaves of 256 that exist only while they hold something).
 */
#define XE_GUC_LOOKUP_LEAF      256u
#define XE_GUC_LOOKUP_LEAVES    ((GUC_ID_MAX + XE_GUC_LOOKUP_LEAF - 1) / XE_GUC_LOOKUP_LEAF)

struct xe_guc_submission_state {
    struct xe_guc_id_mgr idm;
    struct xe_exec_queue **lookup[XE_GUC_LOOKUP_LEAVES];
    u16 leaf_used[XE_GUC_LOOKUP_LEAVES];
    u32 queues;                 /* contexts with an ID */
};

/*
 * The GuC's power conservation (xe_guc_pc.c): frequency control (SLPC), and optionally RC6. The two pages are what
 * the driver and the firmware share (struct slpc_shared_data).
 */
struct xe_guc_pc {
    struct xe_dma bo;
    u32 ggtt;
    u32 rp0_freq, rpe_freq, rpn_freq;       /* MHz: the card's highest, its efficient and its lowest frequency */
    u32 user_requested_min, user_requested_max;
    u32 floor_before;           /* the lowest frequency as it was before arcxe_core_freq_floor first changed it */
    bool strategy_compute;      /* the GuC took the strategy that answers low-latency queues at once */
    bool freq_ready;            /* started, and its limits adjusted */
    bool started;               /* the GuC took the start request and reports itself running */
    bool gucrc;                 /* RC6 was handed to the GuC */
    bool rc_saved;              /* ... and these are what RC_CONTROL and RC_STATE held before, to put back */
    u32 rc_control_found, rc_state_found;
    u32 rc_restores;
    u32 resets_sent, queries, params_set;
};

struct xe_guc {
    struct xe_uc_fw fw;
    struct xe_wopcm wopcm;
    struct xe_dma log, ads, hwconfig;
    u32 log_ggtt, ads_ggtt, hwconfig_ggtt;
    u32 ads_size;               /* what was allocated for (the minimal layout) */
    struct xe_guc_ads_layout ads_layout;    /* the layout last populated */
    u32 hwconfig_size;
    u32 params[GUC_CTL_MAX_DWORDS];
    u32 status;                 /* GUC_STATUS when the load ended */
    u32 load_ms;
    u32 log_level;
    bool upload_started;        /* the DMA was triggered: the GuC must be reset before its memory is freed */
    bool running;
    bool full_load;             /* running with the full ADS, not the minimal one */
    bool submission_enabled;

    struct xe_guc_ct ct;
    u32 tlb_seqno, tlb_seqno_recv, tlb_wait_seqno;
    struct xe_guc_submission_state submission_state;
    u32 resets_seen, cat_errors_seen;
    struct xe_guc_pc pc;
};

/* --- interrupts (xe_irq.c) ---------------------------------------------------------------------------------- */
/*
 * How the handler and everybody else exclude each other: see os/xe_os.h. The handler (xe_irq_handler) runs with the
 * core held like any caller; a caller lets it run only by waiting (xe_irq_wait).
 */
#define XE_IRQ_WAIT_SLICE_US    (10u * 1000)    /* a sleeping wait looks for itself this often (a lost interrupt) */
#define XE_IRQ_STORM_LIMIT      256u            /* interrupts in a row with nothing of this driver's: switched off */

struct xe_irq {
    bool installed;             /* the OS layer has the handler */
    bool enabled;               /* Linux's xe->irq.enabled: the handler may touch the card */
    bool guc_enabled;           /* the GuC's interrupt is unmasked: its messages are announced */
    bool hwe_enabled;           /* the engines' user interrupts are unmasked: a job's end is announced */
    bool storm;                 /* switched off: too many interrupts in a row that were nothing of this driver's */
    bool lost_device;           /* the registers read all ones in the handler: nothing was touched from then on */
    /* the registers as the driver found them, before it reset them */
    u32 found_tile, found_master, found_render_enable, found_guc_enable, found_render_mask, found_guc_mask;
    /* what arrived */
    u32 handled;                /* handler runs that found an interrupt of the GT */
    u32 none;                   /* handler runs that found nothing pending */
    u32 runs_empty;             /* handler runs with nothing of this driver's: those, and what was not the GT's */
    u32 while_disabled;         /* handler runs while enabled was false: the card was not touched */
    u32 guc;                    /* the GuC's: it wrote a message */
    u32 guc_other;              /* the GuC's, other vectors */
    u32 unknown;                /* identities that name nothing this driver has set up */
    u32 invalid_identity;       /* the identity register did not become valid */
    u32 foreign;                /* runs whose master control had bits that are not the GT's (display, GU misc) */
    u32 idle_run;               /* handler runs in a row with nothing of this driver's */
    u32 last_master, last_dw[2], last_foreign;
    u32 wakes;                  /* xe_os_irq_wake calls */
    /* waits */
    u32 sleeps;                 /* waits that slept (the core's, and clients' through the OS layer) */
    u32 woken;                  /* sleeps ended by an interrupt */
    u32 timeouts;               /* sleeps ended by the clock */
    u32 polled;                 /* the clock found an interrupt pending in the registers: its message never came */
    u32 missed;                 /* the clock found a message or a finished job that no interrupt had announced */
};

/* What a wait is waiting for, so that it knows whether an interrupt will tell it (xe_guc_ct_wait). */
#define XE_WAIT_POLL            0u          /* something no interrupt announces: look again and again */
#define XE_WAIT_G2H             BIT(0)      /* something a message from the GuC brings about */
#define XE_WAIT_JOB             BIT(1)      /* the end of a job: its engine's user interrupt */

/*
 * Level 7's self-test: two contexts of the driver's own in the global GTT, one per engine, each running several
 * jobs that store a value; and one client inside the driver.
 */
#define XE_IRQTEST_JOBS         4

struct xe_irqtest {
    struct xe_file *xef;        /* the client of stage irq-client, while it is open */
    bool install_ok, guc_ok, engine_ok, client_ok;
    u32 quiet_us;               /* how long the line was watched with every source masked */
    u32 quiet_irqs;             /* interrupts that arrived meanwhile */
    u32 guc_requests, guc_irqs, guc_woken, guc_us;      /* requests, the GuC's interrupts, waits they ended, the request's time */
    u32 jobs[2], user_irqs[2], job_woken[2];            /* per engine (render, copy): jobs, user interrupts, waits they ended */
    u32 job_us[2][XE_IRQTEST_JOBS];                     /* submission to the wait's return */
    u32 value[2], result[2];
    u32 client_jobs, client_sleeps, client_woken, client_calls, client_again;
    u32 client_us[3];           /* exec to done: a plain job, the job that waited for the driver, the job made to wait for it */
    u32 checks, mismatches;
    u32 missed, polled;         /* xe->irq's, as the test left them */
};

/* --- the timer for jobs that never end (xe_exec.c) ----------------------------------------------------------- */
/*
 * One timer for all clients' contexts: armed for the moment the oldest unfinished job's time is up. Its function
 * (xe_job_timer_fn) runs under the rule of the interrupt handler (os/xe_os.h) and, like it, never waits: it starts
 * taking an overdue context away, and the GuC's confirmations arrive as its messages do.
 */
struct xe_job_timer {
    bool installed;             /* the OS layer has the function */
    bool armed;
    u64 deadline_us;
    u32 arms, fired;            /* times armed, times the function ran */
    u32 bans;                   /* contexts it took away */
    u32 found_reset;            /* ... of them, those the GuC had reset already */
    u32 retries;                /* runs that found a context it could not take yet (its enabling not confirmed) */
};

/* --- sleep and wake (xe_pm.c) --------------------------------------------------------------------------------- */
#define XE_PM_PIECE_MAX         SZ_256M     /* the most one buffer of system memory holds (xe_os_dma_alloc) */
#define XE_PM_QUIESCE_MS        2000u       /* how long the clients' jobs on the card are given to finish */

/* A range of video memory that was in use when the card went to sleep. */
struct xe_pm_piece {
    u64 vram_offset, size;
    struct xe_bo *data;         /* what was in it (system memory) */
    struct xe_bo *ccs;          /* its compression metadata, size / 256 bytes; NULL without */
    volatile u64 *cpu;          /* put back by the CPU, through this window, before the copy engine runs: its tables */
    bool skip;                  /* not kept: the copy engine's batches, written anew for each job */
};

/* Entries of the global GTT that were in use. */
struct xe_pm_ggtt {
    u64 start, end;
    u64 *ptes;
};

enum xe_pm_how {
    XE_PM_NOTHING = 0,          /* the bring-up had not got to the global GTT: there is nothing to keep */
    XE_PM_KEPT,                 /* everything was kept: wake puts it back */
    XE_PM_LOST,                 /* the bring-up had got somewhere, but not far enough for its state to be kept */
};

struct xe_pm {
    bool suspended;             /* between xe_pm_suspend and xe_pm_resume: nothing may touch the card */
    u8   how;                   /* enum xe_pm_how: what the last suspend did */
    /* what was on, to be on again */
    u32  fw_refs[XE_FW_DOMAIN_COUNT];
    bool irq_on, irq_guc, irq_hwe, pc_started;
    struct xe_display_resume heads[XE_DISPLAY_HEADS];
    /* what was kept */
    struct xe_pm_piece *pieces;
    u32  npieces, pieces_cap;
    struct xe_pm_ggtt ggtt[1 + XE_GGTT_MAX_RESERVED];
    u32  nggtt;
    /* for the report: the last suspend and resume, and how many there were */
    u32  suspends, resumes, failures;
    u32  quiesce_bans;          /* clients' contexts taken away because their jobs did not finish in time */
    u64  kept_bytes, cpu_bytes; /* video memory kept; of it, put back by the CPU */
    u32  kept_pieces, ggtt_entries;
    u32  suspend_us, save_us, resume_us, restore_us, display_us;
    u32  heads_lit;             /* a bit per head lit again */
    int  last_error;
    const char *failed_at;      /* the step the last resume failed at, NULL if none */
};

/* --- level 8's self-test (xe_state_test.c) -------------------------------------------------------------------- */
#define XE_STATETEST_LRC_REGS   XE_REG_SR_MAX

struct xe_statetest {
    struct xe_file *xef;        /* the client of a stage, while it is open */
    bool gt_ok, engine_ok, whitelist_ok, lrc_ok, mocs_ok, pc_ok, timer_ok;
    /* wa-gt */
    u32 gt_entries, gt_checked, gt_mismatches;
    u32 gt_was, gt_tunings;     /* table entries whose rules matched */
    u32 tile_wa;                /* XEHP_CLOCK_GATE_DIS as read back (Wa_22010954014) */
    u32 media_wells;            /* media power wells that were woken for the GT's list */
    /*
     * What the card had kept of the GT's list, looked at without failing on it: before this run wrote it (what the
     * run before left), before the MOCS stage (the GT has slept since, the GuC has not been reloaded), and after
     * the last stage's engine reset. Each: how many registers did not hold their bits, and the first (~0: none).
     */
    u32 gt_unset_found, gt_unset_found_first;
    u32 gt_unset_slept, gt_unset_slept_first;
    u32 gt_unset_reset, gt_unset_reset_first;
    /* wa-engine */
    u32 engine_entries[2], engine_checked[2], engine_mismatches[2];     /* render, copy */
    /* wa-whitelist */
    u32 wl_entries[2], wl_slots_ok[2], wl_slots_bad[2];
    u32 wl_read_allowed, wl_read_dropped;   /* listed registers a batch that is not privileged stored, and not */
    u32 wl_other_read;          /* bit 0, 1: a register beside a listed one, one on no list, gave a value too */
    u32 wl_value[2];
    u32 wl_before[5], wl_after[5];          /* what the batch stored of each with the slots empty, and filled */
    u32 wl_refused_before;                  /* listed registers the card did not give with the slots empty */
    u32 wl_proven;                          /* ... of those, the ones it gave with the lists in the slots */
    /*
     * What a slot does, shown with an entry of the test's own: a register no list names and no batch is given,
     * stored by a client's batch before the entry is in a spare slot, with it there, and after it is gone again.
     */
    u32 wl_test_reg, wl_test_slot, wl_test_mmio, wl_test_before, wl_test_with, wl_test_after;
    bool wl_test_ran, wl_test_shown;
    /* wa-context */
    u32 lrc_entries[2];
    u32 lrc_in_image, lrc_image_ok;         /* list entries found in the recorded images, and those with the value */
    u32 lrc_dirtied;                        /* ... that another context changed first, and read back as changed */
    u32 lrc_ctx_checked, lrc_ctx_ok;        /* ... as a new context of the driver's reads them after that */
    u32 lrc_user_read, lrc_user_ok;         /* ... as a client's batch may read them, and how many held the value */
    u32 lrc_user_refused;                   /* ... that a client's batch was not given (zero, or nothing, stored) */
    u32 lrc_user_in_image, lrc_user_image_ok;   /* ... found in the client's context after its job, and set there */
    bool lrc_user_forced;                   /* the client's context was saved only when another took the engine */
    u32 svg_in_old, svg_in_new;             /* state instructions found in the image before and after (of 50) */
    u32 lrc_reg[XE_STATETEST_LRC_REGS], lrc_want[XE_STATETEST_LRC_REGS], lrc_got[XE_STATETEST_LRC_REGS];
    /* mocs */
    u32 mocs_regs, mocs_ok_regs, mocs_first_bad, mocs_before0;
    /* guc-pc */
    u32 pc_state, pc_start_us;
    u32 pc_min, pc_max;                     /* the limits the GuC reports, MHz */
    u32 pc_freq_idle, pc_freq_load_min, pc_freq_load_max, pc_req_idle, pc_req_load;
    u32 pc_load_passes, pc_load_us;
    /* job-timer */
    u32 timer_timeout_ms, timer_ban_us;     /* the job's limit, and when its context was found taken away */
    u32 timer_fired, timer_bans, timer_resets;
    u32 timer_after_ok;                     /* a job on a new context ran afterwards */
    u32 reset_engine_mismatches, reset_slots_bad, reset_mocs_bad;   /* what an engine reset cost, if there was one */
    u32 checks, mismatches;
};

/*
 * The video engines (xe_media.c): what the media stages did and found. `offered` is what the rest of the driver
 * asks: a client may name a video engine (xe_exec.c) and is told of them (xe_query.c) only while it is set.
 */
#define XE_MEDIA_MAX_ENGINES    12          /* eight decoders and four enhancers: what a DG2's fuses can leave */

struct xe_mediatest {
    struct xe_file *xef;        /* the client of the last stage, while it is open */
    bool engines_ok, batch_ok, lrc_ok, client_ok;
    bool irq;                   /* the video engines' user interrupts are enabled and unmasked */
    bool offered;               /* clients may use the video engines */
    enum xe_stage failed;       /* the media stage that failed (XE_STAGE_NONE: none), and why */
    int error;
    /* media-engines */
    u32 engines, decoders, enhancers;       /* set up */
    u32 engine_entries, engine_checked, engine_mismatches;  /* their workaround registers, read back */
    u32 whitelist_entries;
    /* media-batch */
    u32 batch_value[XE_MEDIA_MAX_ENGINES], batch_result[XE_MEDIA_MAX_ENGINES], batch_us[XE_MEDIA_MAX_ENGINES];
    u32 batch_irqs;             /* engines whose user interrupt arrived for the batch */
    u32 batch_woken;            /* ... and ended the sleep of the wait for it (a short job can be over before) */
    /* media-lrc */
    u32 lrc_classes;            /* classes with a recorded default image */
    u32 lrc_jobs;               /* jobs of contexts made from the images, one on each engine */
    /* media-client */
    u32 client_engines_listed, client_queues, client_jobs, client_values, client_wrong;
    u32 client_spread;          /* engines of the decode class that queues with every placement were put on */
    u32 client_irq_sleeps;      /* its waits that an interrupt ended */
    u32 checks, mismatches;
};

/*
 * The card's GSC over HECI (xe_heci.c): the bus conversation's state, the firmware's clients, one connection.
 */
#define XE_HECI1_BASE           0x373000u   /* DG2_GSC_HECI1_BASE: the interface the GSC's PXP client is behind */
#define XE_HECI_HOST_ADDR       1           /* the host's end of the one connection this driver makes */
#define XE_HECI_MAX_CLIENTS     32

struct xe_heci_client {
    u8  addr;                   /* the firmware's address of it */
    u8  fixed;                  /* not 0: it is talked to without a connection */
    u8  uuid[16];
    u32 max_msg;
};

struct xe_heci {
    bool up;                    /* the bus conversation has got as far as the list of clients */
    bool gsc_cap;               /* the GSC's extended header was granted */
    bool connected;
    bool conn_fixed;            /* ... to a client with a fixed address: no connection was made, no credits count */
    u8   major, minor;          /* the bus protocol's version both sides speak */
    u8   depth;                 /* slots of the host's buffer */
    u8   conn_me, conn_host;
    u8   valid[32];             /* a bit for each address that has a client */
    u32  nclients;
    struct xe_heci_client client[XE_HECI_MAX_CLIENTS];
    u32  tx_credits;            /* messages the host may still send over the connection */
    u32  resets, sent, received, stray, timeouts;
    u32  added;                 /* clients the firmware added after it had listed them */
    const char *failed_at;      /* what last failed (NULL: nothing), with the error and the two status registers */
    int  error;
    u32  last_hcsr, last_mecsr;
};

/*
 * The HuC (xe_huc.c): the media engines' second firmware. On a DG2 the card's GSC loads and authenticates it, from
 * an image in video memory, when it is asked to over HECI. `place` is 8 MiB of video memory kept for it from the
 * start: 4 MiB the GSC works in, then the image, then a page for the request and its answer.
 */
#define XE_HUC_PLACE_BYTES      (8u << 20)
#define XE_HUC_OPMEM_BYTES      (4u << 20)
#define XE_HUC_IMAGE_OFFSET     XE_HUC_OPMEM_BYTES
#define XE_HUC_IMAGE_MAX        (2u << 20)
#define XE_HUC_CMD_OFFSET       (XE_HUC_IMAGE_OFFSET + XE_HUC_IMAGE_MAX)

struct xe_huc {
    const void *data;           /* the firmware file, from the OS layer, while the device is up */
    size_t size;
    bool have_place;            /* the video memory manager kept the place */
    u64  place;                 /* its offset in video memory */
    bool running;               /* the card says the HuC is loaded and verified: clients are told there is one */
    bool found_running;         /* ... and said so before anything was asked of the GSC (it survived a restart) */
    bool pxp_was_ready;         /* the GSC was in the mode that has a PXP client already */
    struct xe_fw_version version;
    u16  build;
    u32  loads;                 /* times the GSC was asked for it (bring-ups and wakes) */
    u32  load_us;               /* how long the last took, everything included */
    u32  pxp_wait_us;           /* ... of it, the wait for the GSC to restart with its memory */
    u32  client_wait_us;        /* ... and the wait for its PXP client to be there */
    u32  pxp_status;            /* the GSC's answer to the request */
    u32  fwsts1, fwsts5;        /* the GSC's status registers after it */
    u32  load_info;             /* HUC_KERNEL_LOAD_INFO after it */
    const char *failed_at;      /* what failed (NULL: nothing) */
    int  error;
};

/* --- the device --------------------------------------------------------------------------------------------- */
/* Switches for experiments on hardware; all zero is the normal sequence. Set from /Library/ArcXe/config. */
struct xe_options {
    unsigned int skip_pcode;        /* do not ask the power controller for its status */
    unsigned int settle_ms;         /* pause before the first GT wake request */
    unsigned int stop_after;        /* stop cleanly after this stage number (0: run to the level) */
    unsigned int fw_timeout_ms;     /* how long to wait for a force wake acknowledge (0: Linux's 50 ms) */
    /* level 3 */
    unsigned int no_slpc;           /* do not tell the GuC it will be given frequency control */
    unsigned int skip_ct_probe;     /* do not send the first request over the buffer channel in its own stage */
    unsigned int ggtt_batch;        /* run the batch from the global GTT, in a context without page tables */
    unsigned int batch_timeout_ms;  /* how long to wait for the batch (0: 2000) */
    unsigned int guc_log_level;     /* 0: the default (1, errors only); 2..5 verbose */
    unsigned int keep_context;      /* leave the context registered after the batch instead of tearing it down */
    unsigned int only_rcs;          /* describe only the render engine to the GuC */
    unsigned int skip_reg_sr;       /* do not write the render engine's register list (it is still given to the GuC) */
    unsigned int simple_ring;       /* run the batch between two plain stores, without the pipeline flushes */
    unsigned int no_engine_check;   /* go on even if the render engine's registers do not read back as written */
    /* level 4 */
    unsigned int mem_no_scratch;    /* the test's address space faults on unmapped addresses instead of ignoring them */
    unsigned int mem_big_mb;        /* also map a buffer of this many MiB of video memory (1024 and up: 1 GiB entries) */
    unsigned int mem_no_inval;      /* an experiment: change the mapping without telling the GuC to invalidate */
    unsigned int mem_keep;          /* leave the test's buffers, address space and context in place afterwards */
    unsigned int mem_ro_batch;      /* map the test's batch read-only (i915 does not trust read-only entries on DG2) */
    /* level 5 */
    unsigned int mig_size_kb;       /* size of the migrate tests' buffers in KiB (0: 10304, three passes of the engine) */
    unsigned int mig_no_ccs;        /* leave the flat-CCS metadata alone: no XY_CTRL_SURF_COPY_BLT is sent */
    unsigned int mig_no_identity;   /* reach video memory through entries the copy engine writes, not the identity map */
    unsigned int mig_no_clear;      /* a control: a new buffer for a process is not cleared; the last stage must fail */
    unsigned int mig_no_lrc_regs;   /* do not load the copy engine's context registers (BLIT_CCTL) in a first job */
    /* level 6 */
    unsigned int client_empty_lrc;  /* a control: contexts start from the empty image, not the recorded default one */
    unsigned int client_no_fw;      /* do not keep the GT awake while clients have contexts (Linux does not) */
    unsigned int client_job_timeout_ms; /* a client's job that runs longer has its context taken away (0: 5000) */
    unsigned int client_sysmem_mb;  /* how much system memory all clients' buffers may hold (0: 1024) */
    /* level 7 */
    unsigned int irq_off;           /* config irq=0: no interrupt is taken; every wait polls, as at level 6 */
    unsigned int irq_no_guc;        /* a control: the GuC's interrupt is left masked; stage irq-guc must then fail */
    unsigned int irq_no_engine;     /* a control: the engines' interrupts are left masked; stage irq-engine must fail */
    /* level 8 */
    unsigned int wa_no_gt;          /* a control: the GT's workarounds and tunings are not written; stage wa-gt must fail */
    unsigned int wa_no_whitelist;   /* a control: the whitelist slots are not written; stage wa-whitelist must fail */
    unsigned int wa_no_lrc;         /* a control: the context workarounds are left out of the default images; stage
                                       wa-context must fail */
    unsigned int no_mocs;           /* a control: the MOCS table is not programmed; stage mocs must fail */
    unsigned int pc_no_start;       /* a control: the GuC's frequency control is not started; stage guc-pc must fail */
    unsigned int pc_gucrc;          /* also hand RC6 to the GuC, as Linux does (default: RC6 is left as it was found) */
    unsigned int no_low_latency;    /* a client's low-latency hint is not taken (and the device does not say it takes
                                       one): every queue's frequency is the GuC's to find, as with Linux v6.12 */
    unsigned int all_low_latency;   /* every client's queue is given the hint, asked for or not */
    unsigned int no_job_timer;      /* a control: the timer is never armed; stage job-timer must fail */
    unsigned int guc_regset_linux;  /* the GuC's save/restore list exactly as Linux xe v6.12 has it: without the
                                       whitelist slots and the MOCS registers i915 adds */
    unsigned int state_go_on;       /* a level 8 stage that fails does not end the run: the stages after it are
                                       tried too, and the run then ends as failed at the first that did. For
                                       finding out, in one run, what a card makes of each of them */
    unsigned int pc_wait_ms;        /* how long the GuC's frequency control is given to report a state (0: Linux's
                                       5 ms) */
    /* the video engines (xe_media.c) */
    unsigned int media;             /* config media=1: after level 8's stages, set the video engines up and offer them */
    unsigned int media_no_irq;      /* a control: their interrupts are left masked; stage media-batch must fail */
    unsigned int media_no_lrc;      /* a control: no default image is recorded for their classes; stage media-lrc must
                                       fail */
    unsigned int media_no_huc;      /* the HuC firmware is not asked for: the video engines as ArcXe 0.27.0 had them */
    /* mode setting: video memory kept out of use from the start for the second head's framebuffers, so that a
     * framebuffer driver can be told where a second monitor's screen will be before the card is touched (0: none) */
    u64 display_place_offset, display_place_bytes;
    u32 display_force_ports;        /* ports whose hot-plug pin is taken as up (xe_display.hpd_force) */
    u64 display_place_each;         /* how much of display_place_bytes is one head's (0: XE_HEAD_PLACE_BYTES) */
    u32 display_heads;              /* how many heads the configuration may light (4: pipe A has one slice of the data
                                       buffer from the start, so that pipe B can come beside it; xe_display.split_ab) */
};

struct xe_device {
    struct xe_os *os;
    unsigned int level;             /* how far probe may go */
    struct xe_options opt;

    u16 devid;
    u8  revid;
    enum xe_subplatform subplatform;
    const char *name;
    struct xe_device_info info;     /* what the rule tables are matched against (xe_rtp.c) */

    struct xe_fw_domain fw[XE_FW_DOMAIN_COUNT];

    u32 gu_cntl;
    u32 pcode_status;
    u32 mirror_fuse3;
    u32 vdbox_vebox_disable;
    u32 rp0_mhz, rpn_mhz;

    struct xe_vram vram;
    struct xe_ggtt ggtt;
    struct xe_pipe_state pipe[XE_MAX_PIPES];
    struct xe_display display;      /* mode setting (xe_display.c): what this driver itself lit */
    struct xe_guc guc;

    struct xe_gt gt;
    struct xe_vram_mgr vram_mgr;
    struct xe_pt_pool pt_pool;
    u32 bos_live;                   /* buffer objects in existence */
    u32 heap_fail;                  /* allocations of bookkeeping memory that failed */
    struct xe_vm *vm;               /* the self-tests' address space and render-engine context, one at a time */
    struct xe_exec_queue *q;
    struct xe_migrate *migrate;     /* the copy engine's context, once level 5 has made it */
    struct xe_selftest selftest;
    struct xe_memtest memtest;
    struct xe_copytest copytest;
    struct xe_migtest migtest;
    struct xe_clienttest clienttest;
    struct xe_irq irq;
    struct xe_irqtest irqtest;
    struct xe_job_timer job_timer;
    struct xe_statetest statetest;
    struct xe_mediatest media;      /* the video engines (xe_media.c) */
    struct xe_heci heci;            /* the card's GSC over HECI (xe_heci.c) */
    struct xe_huc huc;              /* the HuC firmware (xe_huc.c) */
    struct xe_pm pm;                /* sleep and wake (xe_pm.c) */

    /* clients (level 6) */
    struct xe_file *files;
    u32 nfiles;
    u32 files_refused;              /* opens answered XE_EBUSY: XE_MAX_FILES clients were open */
    u32 sysmem_refused;             /* clients' buffers refused (XE_ENOSPC): they held as much system memory as they may */
    u64 sysmem_user_peak;           /* the most system memory the clients' buffers held at once */
    u32 user_queues;                /* clients' contexts in existence: the GT is kept awake while there are any */
    bool user_fw_held;
    u64 sysmem_user_bytes;          /* system memory in clients' buffers, and their own memory pinned for the card */
    u32 userptr_pins;               /* user pointers pinned now */
    struct xe_fence *stub_fence;    /* a fence that has always finished: what a signalled sync object holds */
    u64 timeline_runs;              /* runs of timeline points begun so far: the name of the next one */
    bool serving;                   /* level 6 finished: processes may open the device */
    bool wedged;                    /* the GT was reset under the clients: nothing works until the next bring-up */
    u32 client_jobs, client_bans;
    u32 ct_failures_seen;           /* guc.ct.fast_req_failures when the clients' side last looked */
    /*
     * When a call that answered XE_EAGAIN wants to be made again at the latest, interrupt or not: the moment its own
     * time is up (a wait on a sync object), or a job it depends on has run for too long. 0: no such moment.
     */
    u64 again_at_us;

    enum xe_stage reached;          /* last stage that completed */
    enum xe_stage failed;           /* stage that failed, XE_STAGE_NONE if none */
    int error;
};

/* xe_pm.c */
int  xe_pm_suspend(struct xe_device *xe);
int  xe_pm_resume(struct xe_device *xe);
void xe_pm_release(struct xe_device *xe);

/* xe_device.c */
int  xe_device_identify(u16 devid, enum xe_subplatform *sub, const char **name);
void xe_device_init(struct xe_device *xe, struct xe_os *os, unsigned int level);
void xe_device_set_options(struct xe_device *xe, const struct xe_options *opt);
int  xe_device_probe(struct xe_device *xe);
void xe_device_remove(struct xe_device *xe);

/* xe_mmio.c */
static inline u32 xe_mmio_read32(struct xe_device *xe, struct xe_reg reg)
{
    return xe_os_read32(xe->os, reg.addr);
}
static inline void xe_mmio_write32(struct xe_device *xe, struct xe_reg reg, u32 val)
{
    xe_os_write32(xe->os, reg.addr, val);
}
u32  xe_mmio_rmw32(struct xe_device *xe, struct xe_reg reg, u32 clr, u32 set);
u64  xe_mmio_read64_2x32(struct xe_device *xe, struct xe_reg reg);
int  xe_mmio_wait32(struct xe_device *xe, struct xe_reg reg, u32 mask, u32 val, u32 timeout_us, u32 *out, bool atomic);
int  xe_mmio_wait32_not(struct xe_device *xe, struct xe_reg reg, u32 mask, u32 val, u32 timeout_us, u32 *out,
                        bool atomic);
int  xe_mmio_write32_and_verify(struct xe_device *xe, struct xe_reg reg, u32 val, u32 mask, u32 eval);

/* the object a rule table is processed for, back to the device (Linux: gt_to_xe, hwe->gt) */
static inline struct xe_device *gt_to_xe(const struct xe_gt *gt);
static inline struct xe_gt *hwe_to_gt(const struct xe_hw_engine *hwe);

/* xe_step.c */
void xe_step_pre_gmdid_get(struct xe_device *xe);
const char *xe_step_name(u8 step);

/* xe_force_wake.c */
void xe_force_wake_init(struct xe_device *xe);
void xe_force_wake_init_engines(struct xe_device *xe);
int  xe_force_wake_get_all(struct xe_device *xe, u32 *media_wells);
void xe_force_wake_put_all(struct xe_device *xe);
int  xe_force_wake_restore(struct xe_device *xe);
int  xe_force_wake_get(struct xe_device *xe, enum xe_fw_domain_id id);
int  xe_force_wake_put(struct xe_device *xe, enum xe_fw_domain_id id);
static inline bool xe_force_wake_held(const struct xe_device *xe, enum xe_fw_domain_id id)
{
    return xe->fw[id].ref != 0;
}

/* xe_pcode.c */
int  xe_pcode_ready(struct xe_device *xe, u32 timeout_us);
int  xe_wait_for_lmem_ready(struct xe_device *xe, u32 timeout_us);
int  xe_pcode_read(struct xe_device *xe, u32 mbox, u32 *val);

/* xe_vram.c */
int  xe_vram_probe(struct xe_device *xe);

/* xe_ttm_vram_mgr.c */
int  xe_ttm_vram_mgr_init(struct xe_device *xe);
void xe_ttm_vram_mgr_fini(struct xe_device *xe);
int  xe_ttm_vram_mgr_alloc(struct xe_device *xe, u64 size, u64 align, u32 flags, u64 *offset);
u64  xe_ttm_vram_mgr_visible_reserve(const struct xe_device *xe);
void xe_ttm_vram_mgr_free(struct xe_device *xe, u64 offset, u64 size);
u64  xe_ttm_vram_mgr_boot_fb_end(const struct xe_pipe_state *p);
bool xe_ttm_vram_mgr_check(const struct xe_device *xe);

/* xe_bo.c */
int  xe_bo_create(struct xe_device *xe, u64 size, u32 flags, struct xe_bo **out);
int  xe_bo_create_userptr(struct xe_device *xe, void *task, u64 uaddr, u64 size, bool read_only, struct xe_bo **out);
void xe_bo_get(struct xe_bo *bo);
void xe_bo_put(struct xe_device *xe, struct xe_bo *bo);
int  xe_bo_vmap(struct xe_device *xe, struct xe_bo *bo, void **cpu);
void xe_bo_vunmap(struct xe_device *xe, struct xe_bo *bo);
u64  xe_bo_addr(const struct xe_device *xe, const struct xe_bo *bo, u64 offset);
u64  xe_bo_contig(const struct xe_bo *bo, u64 offset);
static inline bool xe_bo_is_vram(const struct xe_bo *bo)
{
    return bo->flags & XE_BO_FLAG_VRAM;
}
static inline bool xe_bo_cpu_visible(const struct xe_device *xe, const struct xe_bo *bo)
{
    return !xe_bo_is_vram(bo) || bo->vram_offset + bo->size <= xe->vram.cpu_visible;
}

/* xe_ggtt.c */
#define XE_GGTT_PTE_ADDR_MASK   GENMASK_ULL(45, 12)
int  xe_ggtt_init_early(struct xe_device *xe);
u64  xe_ggtt_read_pte(struct xe_device *xe, u64 addr);
void xe_ggtt_write_pte(struct xe_device *xe, u64 addr, u64 pte);
int  xe_ggtt_reserve(struct xe_device *xe, u64 start, u64 size);
int  xe_ggtt_insert_dma(struct xe_device *xe, const struct xe_dma *dma, u32 *ggtt_addr);
void xe_ggtt_remove(struct xe_device *xe, u32 ggtt_addr, u32 npages);
int  xe_ggtt_alloc_range(struct xe_device *xe, u32 size, u32 *ggtt_addr);
int  xe_ggtt_map_vram(struct xe_device *xe, u32 ggtt_addr, u64 vram_offset, u64 size);
void xe_ggtt_unmap_range(struct xe_device *xe, u32 ggtt_addr, u32 npages);
void xe_ggtt_invalidate(struct xe_device *xe);

/* host pages mapped in the global GTT, the way every buffer the GuC or an engine reads is made (xe_ggtt.c) */
int  xe_ggtt_buf_alloc(struct xe_device *xe, size_t size, struct xe_dma *dma, u32 *ggtt);
void xe_ggtt_buf_free(struct xe_device *xe, struct xe_dma *dma, u32 *ggtt);

/* xe_display_ro.c */
void xe_display_readout(struct xe_device *xe);
const struct xe_pipe_state *xe_display_boot_pipe(const struct xe_device *xe, unsigned int *index);

/* xe_uc_fw.c */
#define XE_GUC_FIRMWARE_PATH    "i915/dg2_guc_70.bin"
int  xe_uc_fw_parse_css(const void *data, size_t size, struct xe_uc_fw *fw, const char **why);
int  xe_guc_fw_check_version(const struct xe_uc_fw *fw, const char **why);
static inline u32 xe_uc_fw_upload_size(const struct xe_uc_fw *fw)
{
    return 128 /* sizeof(struct uc_css_header) */ + fw->ucode_size;
}
static inline u32 xe_uc_fw_rsa_offset(const struct xe_uc_fw *fw)
{
    return fw->css_offset + 128 + fw->ucode_size;
}

/* xe_heci.c */
u32  xe_heci_fwsts(struct xe_device *xe, unsigned int n);
void xe_heci_ext_op_mem_read(struct xe_device *xe, u64 *base, u64 *bytes);
void xe_heci_ext_op_mem_write(struct xe_device *xe, u64 base, u64 bytes);
int  xe_heci_reset(struct xe_device *xe);
int  xe_heci_start(struct xe_device *xe);
const struct xe_heci_client *xe_heci_find(const struct xe_device *xe, const u8 uuid[16]);
const struct xe_heci_client *xe_heci_wait_client(struct xe_device *xe, const u8 uuid[16], u32 timeout_ms);
int  xe_heci_connect(struct xe_device *xe, const struct xe_heci_client *c);
int  xe_heci_send_fixed(struct xe_device *xe, const struct xe_heci_client *c, const void *msg, u32 len);
int  xe_heci_gsc_command(struct xe_device *xe, u8 client_id, u32 fence_id, u64 in_addr, u32 in_len, u64 out_addr,
                         u32 out_len, u32 timeout_ms);

/* xe_huc.c */
bool xe_huc_wanted(const struct xe_device *xe);
int  xe_huc_image_check(const void *data, size_t size, struct xe_fw_version *version, u16 *build, const char **why);
int  xe_huc_load(struct xe_device *xe);
void xe_huc_fini(struct xe_device *xe);

/* xe_wopcm.c */
u32  xe_wopcm_size(const struct xe_device *xe);
int  xe_wopcm_layout(u32 wopcm_size, u32 guc_fw_size, u32 huc_fw_size, u32 *guc_base, u32 *guc_size,
                     const char **why);
int  xe_wopcm_init(struct xe_device *xe);

/* xe_guc.c */
int  xe_guc_init(struct xe_device *xe);
int  xe_guc_min_load_for_hwconfig(struct xe_device *xe);
void xe_guc_fini(struct xe_device *xe);
int  xe_guc_reset(struct xe_device *xe);
void xe_guc_stop(struct xe_device *xe);
int  xe_guc_mmio_send_recv(struct xe_device *xe, const u32 *request, u32 len, u32 *response);
int  xe_guc_self_cfg32(struct xe_device *xe, u16 key, u32 val);
int  xe_guc_self_cfg64(struct xe_device *xe, u16 key, u64 val);
void xe_guc_notify(struct xe_device *xe);
void xe_guc_init_params_post_hwconfig(struct xe_device *xe);
int  xe_guc_upload(struct xe_device *xe);
int  xe_guc_enable_communication(struct xe_device *xe);
void xe_guc_post_load_init(struct xe_device *xe);
void xe_guc_sanitize(struct xe_device *xe);
void xe_guc_enable_irq(struct xe_device *xe);
void xe_guc_irq_handler(struct xe_device *xe, u16 iir);
int  xe_guc_hwconfig_lookup_u32(const u32 *table, u32 size_bytes, u32 key, u32 *value);
static inline u16 xe_engine_class_to_guc_class(enum xe_engine_class class)
{
    switch (class) {
    case XE_ENGINE_CLASS_RENDER:        return GUC_RENDER_CLASS;
    case XE_ENGINE_CLASS_VIDEO_DECODE:  return GUC_VIDEO_CLASS;
    case XE_ENGINE_CLASS_VIDEO_ENHANCE: return GUC_VIDEOENHANCE_CLASS;
    case XE_ENGINE_CLASS_COPY:          return GUC_BLITTER_CLASS;
    case XE_ENGINE_CLASS_COMPUTE:       return GUC_COMPUTE_CLASS;
    case XE_ENGINE_CLASS_OTHER:         return GUC_GSC_OTHER_CLASS;
    default:                            return GUC_MAX_ENGINE_CLASSES;
    }
}

/* xe_guc_ads.c */
#define XE_GUC_ADS_MAX_GOLDEN_LRC_SIZE  (SZ_4K * 64)
size_t xe_guc_ads_layout(u32 private_data_size, u32 *private_data_offset);
void xe_guc_ads_layout_for(u32 regset_bytes, u32 golden_lrc_bytes, u32 private_data_size,
                           struct xe_guc_ads_layout *out);
void xe_guc_ads_populate_minimal(struct xe_device *xe);
int  xe_guc_ads_populate(struct xe_device *xe);

/* xe_guc_ct.c */
int  xe_guc_ct_init(struct xe_device *xe);
void xe_guc_ct_fini(struct xe_device *xe);
int  xe_guc_ct_enable(struct xe_device *xe);
void xe_guc_ct_disable(struct xe_device *xe);
static inline bool xe_guc_ct_enabled(const struct xe_device *xe)
{
    return xe->guc.ct.state == XE_GUC_CT_STATE_ENABLED;
}
int  xe_guc_ct_send(struct xe_device *xe, const u32 *action, u32 len, u32 g2h_len, u32 num_g2h);
int  xe_guc_ct_send_recv(struct xe_device *xe, const u32 *action, u32 len, u32 *response_buffer);
int  xe_guc_ct_receive(struct xe_device *xe);
int  xe_guc_ct_wait(struct xe_device *xe, bool (*done)(struct xe_device *xe, void *arg), void *arg, u32 timeout_us,
                    u32 what);
void xe_guc_ct_irq_handler(struct xe_device *xe);
void xe_guc_ct_log_state(struct xe_device *xe, const char *why);

/* xe_gt_tlb_invalidation.c */
int  xe_gt_tlb_invalidation_guc(struct xe_device *xe);
int  xe_gt_tlb_invalidation_range(struct xe_device *xe, u64 start, u64 end, u32 asid);
void xe_gt_tlb_invalidation_range_args(u64 start, u64 end, u64 *inv_start, u64 *inv_length);
int  xe_guc_tlb_invalidation_done_handler(struct xe_device *xe, const u32 *msg, u32 len);

/* xe_guc_id_mgr.c */
int  xe_guc_id_mgr_init(struct xe_device *xe, struct xe_guc_id_mgr *idm, unsigned int limit);
void xe_guc_id_mgr_fini(struct xe_device *xe, struct xe_guc_id_mgr *idm);
int  xe_guc_id_mgr_reserve(struct xe_guc_id_mgr *idm, unsigned int count);
void xe_guc_id_mgr_release(struct xe_guc_id_mgr *idm, unsigned int id, unsigned int count);

/* xe_guc_submit.c */
int  xe_guc_submit_init(struct xe_device *xe);
void xe_guc_submit_fini(struct xe_device *xe);
void xe_guc_submit_reset(struct xe_device *xe);
void xe_guc_submit_resume_rings(struct xe_device *xe);
int  xe_guc_exec_queue_init(struct xe_device *xe, struct xe_exec_queue *q);
void xe_guc_exec_queue_fini(struct xe_device *xe, struct xe_exec_queue *q);
struct xe_exec_queue *xe_guc_exec_queue_lookup(const struct xe_device *xe, u32 guc_id);
int  xe_guc_submit_register(struct xe_device *xe, struct xe_exec_queue *q);
int  xe_guc_submit_exec_queue(struct xe_device *xe, struct xe_exec_queue *q);
int  xe_guc_submit_job_wait(struct xe_device *xe, struct xe_exec_queue *q, u32 seqno, u32 failures_before,
                            u32 timeout_ms);
int  xe_guc_submit_teardown(struct xe_device *xe, struct xe_exec_queue *q);
int  xe_guc_submit_teardown_start(struct xe_device *xe, struct xe_exec_queue *q);
int  xe_guc_sched_done_handler(struct xe_device *xe, const u32 *msg, u32 len);
int  xe_guc_deregister_done_handler(struct xe_device *xe, const u32 *msg, u32 len);
int  xe_guc_exec_queue_reset_handler(struct xe_device *xe, const u32 *msg, u32 len);
int  xe_guc_exec_queue_reset_failure_handler(struct xe_device *xe, const u32 *msg, u32 len);
int  xe_guc_exec_queue_memory_cat_error_handler(struct xe_device *xe, const u32 *msg, u32 len);

/* xe_gt_topology.c */
void xe_gt_topology_init(struct xe_device *xe);
bool xe_gt_topology_has_dss_in_quadrant(const struct xe_device *xe, int quad);

/* xe_gt_mcr.c */
void xe_gt_mcr_init(struct xe_device *xe);
void xe_gt_mcr_set_implicit_defaults(struct xe_device *xe);
u32  xe_gt_mcr_unicast_read_any(struct xe_device *xe, struct xe_reg_mcr reg);
void xe_gt_mcr_steering_for_guc(struct xe_device *xe, struct xe_reg_mcr reg, u8 *group, u8 *instance);
void xe_gt_mcr_multicast_write(struct xe_device *xe, struct xe_reg_mcr reg, u32 value);

/* xe_pat.c */
#define XE_PAT_INDEX_WB     0       /* xe->pat.idx[XE_CACHE_WB] on DG2 */
#define XE_PAT_ENTRIES      4       /* xelp_pat_table */
void xe_pat_init(struct xe_device *xe);
/* xe_pat_index_get_coh_mode: only entry 0 (write-back) keeps the CPU's and the GPU's caches coherent. */
static inline bool xe_pat_index_coherent(u16 pat_index)
{
    return pat_index == XE_PAT_INDEX_WB;
}

/* xe_reg_sr.c */
int  xe_reg_sr_add(struct xe_device *xe, struct xe_reg_sr *sr, const struct xe_reg_sr_entry *e);
void xe_reg_sr_apply_mmio(struct xe_device *xe, const struct xe_reg_sr *sr);
u32  xe_reg_sr_entry_value(struct xe_device *xe, const struct xe_reg_sr_entry *entry);
u32  xe_reg_sr_verify(struct xe_device *xe, const struct xe_reg_sr *sr, const char *what, u32 *checked);
void xe_reg_sr_apply_whitelist(struct xe_device *xe, struct xe_hw_engine *hwe);
void xe_reg_sr_clear_whitelist(struct xe_device *xe, struct xe_hw_engine *hwe);
u32  xe_reg_sr_count_unset(struct xe_device *xe, const struct xe_reg_sr *sr, u32 *first);
u32  xe_reg_sr_verify_whitelist(struct xe_device *xe, const struct xe_hw_engine *hwe, u32 *slots_ok);

/* xe_wa.c, xe_tuning.c, xe_reg_whitelist.c: Linux's rule tables, the entries a DG2 can match */
enum {
    XE_WA_OOB_22012773006,      /* graphics 12.00 to 12.50: not a DG2 */
    XE_WA_OOB_14014475959,
    XE_WA_OOB_22011391025,
    XE_WA_OOB_22012727170,
    XE_WA_OOB_22012727685,
    XE_WA_OOB_1409600907,       /* graphics 12.00 to 12.50: not a DG2 */
    XE_WA_OOB_14016763929,
    XE_WA_OOB_22010954014,
    XE_WA_OOB_14018913170,
    XE_WA_OOB_14019789679,
    _XE_WA_OOB_COUNT
};
/* Is the workaround with this number active on the card? (Linux: XE_WA(gt, id)) */
#define XE_WA(xe__, id__)   (((xe__)->gt.wa_active.oob >> XE_WA_OOB_ ## id__) & 1ul)
void xe_wa_process_oob(struct xe_device *xe);
void xe_wa_process_gt(struct xe_device *xe);
void xe_wa_process_engine(struct xe_hw_engine *hwe);
void xe_wa_process_lrc(struct xe_hw_engine *hwe);
void xe_wa_apply_tile_workarounds(struct xe_device *xe);
void xe_wa_dump(struct xe_device *xe);
void xe_tuning_process_gt(struct xe_device *xe);
void xe_tuning_process_engine(struct xe_hw_engine *hwe);
void xe_tuning_process_lrc(struct xe_hw_engine *hwe);
void xe_reg_whitelist_process_engine(struct xe_hw_engine *hwe);
void xe_reg_whitelist_print_entry(struct xe_device *xe, const char *engine, u32 reg, const struct xe_reg_sr_entry *entry);
unsigned int xe_wa_table_sizes(unsigned int *gt, unsigned int *engine, unsigned int *lrc, unsigned int *oob);

/* xe_mocs.c */
#define XE_MOCS_LNCF_REGS       32u         /* LNCFCMOCS registers a DG2's table fills: two entries each */
void xe_mocs_init(struct xe_device *xe);
u32  xe_mocs_verify(struct xe_device *xe, u32 *checked, u32 *first_bad);

/* xe_guc_pc.c */
int  xe_guc_pc_init(struct xe_device *xe);
void xe_guc_pc_fini(struct xe_device *xe);
int  xe_guc_pc_start(struct xe_device *xe);
int  xe_guc_pc_stop(struct xe_device *xe);
void xe_guc_pc_init_early(struct xe_device *xe);
u32  xe_guc_pc_get_act_freq(struct xe_device *xe);
int  xe_guc_pc_get_cur_freq(struct xe_device *xe, u32 *freq);
int  xe_guc_pc_get_min_freq(struct xe_device *xe, u32 *freq);
int  xe_guc_pc_get_max_freq(struct xe_device *xe, u32 *freq);
int  xe_guc_pc_set_min_freq(struct xe_device *xe, u32 freq);
int  xe_guc_pc_set_max_freq(struct xe_device *xe, u32 freq);
int  xe_guc_pc_gucrc_disable(struct xe_device *xe);
u32  xe_guc_pc_global_state(const struct xe_device *xe);

/* xe_hw_engine.c */
#define XE_DG2_MOCS_UC_INDEX    1           /* xe_mocs.c: the uncached entry of DG2's table (gt->mocs.uc_index) */
#define for_each_hw_engine(hwe__, xe__, id__) \
    for ((id__) = 0; (id__) < XE_NUM_HW_ENGINES; (id__)++) \
        if (!((hwe__) = &(xe__)->gt.hw_engines[(id__)])->name) {} else
int  xe_hw_engines_init_early(struct xe_device *xe);
int  xe_hw_engine_init(struct xe_device *xe, struct xe_hw_engine *hwe);
void xe_hw_engine_fini(struct xe_device *xe, struct xe_hw_engine *hwe);
int  xe_hw_engine_resume(struct xe_device *xe, struct xe_hw_engine *hwe);
u32  xe_hw_engine_mask_per_class(const struct xe_device *xe, enum xe_engine_class class);
struct xe_hw_engine *xe_gt_any_hw_engine_by_reset_domain(struct xe_device *xe, enum xe_engine_class class);
bool xe_gt_ccs_mode_enabled(const struct xe_device *xe);
void xe_gt_ccs_mode_apply(struct xe_device *xe);
void xe_hw_engine_log_state(struct xe_device *xe, const struct xe_hw_engine *hwe, const char *why);
struct xe_hw_engine *xe_gt_hw_engine(struct xe_device *xe, enum xe_engine_class class, u16 instance);
void xe_hw_engine_handle_irq(struct xe_device *xe, struct xe_hw_engine *hwe, u16 intr_vec);
static inline u32 xe_hw_engine_mmio_read32(struct xe_device *xe, const struct xe_hw_engine *hwe, struct xe_reg reg)
{
    reg.addr += hwe->mmio_base;
    return xe_mmio_read32(xe, reg);
}
static inline void xe_hw_engine_mmio_write32(struct xe_device *xe, const struct xe_hw_engine *hwe, struct xe_reg reg,
                                             u32 val)
{
    reg.addr += hwe->mmio_base;
    xe_mmio_write32(xe, reg, val);
}

/* xe_pt.c */
#define XE_VM_SELFTEST_BASE     0x0000008080600000ull   /* a non-zero index at every level of the walk */
u64  xe_pte_encode_addr(u64 addr, u16 pat_index, u32 pt_level, bool devmem, u64 flags);
u64  xe_pde_encode_addr(u64 dpa, u16 pat_index);
unsigned int xe_pt_index(u64 addr, unsigned int level);
int  xe_pt_create(struct xe_device *xe, struct xe_vm *vm, unsigned int level, struct xe_pt **out);
void xe_pt_destroy(struct xe_device *xe, struct xe_vm *vm, struct xe_pt *pt);
void xe_pt_destroy_list(struct xe_device *xe, struct xe_vm *vm, struct xe_pt *list);
void xe_pt_destroy_tree(struct xe_device *xe, struct xe_vm *vm, struct xe_pt *pt);
u64  xe_pt_empty_pte(const struct xe_vm *vm, unsigned int level);
void xe_pt_populate_empty(struct xe_vm *vm, struct xe_pt *pt);
/* One entry written by hand, and one read from the card itself (xe_migrate.c, for the copy engine's root table). */
void xe_pt_write_entry(struct xe_pt *pt, unsigned int index, u64 value);
u64  xe_pt_read_card(const struct xe_pt *pt, unsigned int index);
int  xe_pt_bind(struct xe_device *xe, struct xe_vm *vm, const struct xe_vma *vma);
void xe_pt_unbind(struct xe_device *xe, struct xe_vm *vm, u64 start, u64 end, struct xe_pt **dead);
int  xe_pt_split(struct xe_device *xe, struct xe_vm *vm, const struct xe_vma *vma, u64 addr, u64 *lo, u64 *hi);
u64  xe_pt_lookup(const struct xe_vm *vm, u64 addr, unsigned int *level);
void xe_pt_pool_fini(struct xe_device *xe);

/* xe_vm.c */
int  xe_vm_create(struct xe_device *xe, u32 flags, struct xe_vm **out);
int  xe_vm_bind(struct xe_device *xe, struct xe_vm *vm, u64 addr, struct xe_bo *bo, u64 bo_offset, u64 size,
                u32 flags);
int  xe_vm_bind_pat(struct xe_device *xe, struct xe_vm *vm, u64 addr, struct xe_bo *bo, u64 bo_offset, u64 size,
                    u32 flags, u16 pat_index);
int  xe_vm_unbind_bo(struct xe_device *xe, struct xe_vm *vm, const struct xe_bo *bo, u32 *removed);
int  xe_vm_create_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_vm_destroy_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_vm_bind_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_vm_unbind(struct xe_device *xe, struct xe_vm *vm, u64 addr, u64 size);
int  xe_vm_unbind_range(struct xe_device *xe, struct xe_vm *vm, u64 addr, u64 range);
int  xe_vm_destroy(struct xe_device *xe, struct xe_vm *vm);
static inline bool xe_vm_is_migration(const struct xe_vm *vm)
{
    return vm->flags & XE_VM_FLAG_MIGRATION;
}
u64  xe_vm_pdp4_descriptor(const struct xe_vm *vm);
const struct xe_vma *xe_vm_find_vma(const struct xe_vm *vm, u64 addr);

/* xe_lrc.c */
#define LRC_PPHWSP_SIZE                 SZ_4K
#define LRC_PPHWSP_SCRATCH_ADDR         (0x34 * 4)
#define LRC_SEQNO_PPHWSP_OFFSET         512
#define LRC_START_SEQNO_PPHWSP_OFFSET   (LRC_SEQNO_PPHWSP_OFFSET + 8)
#define LRC_CTX_JOB_TIMESTAMP_OFFSET    (LRC_START_SEQNO_PPHWSP_OFFSET + 8)
size_t xe_gt_lrc_size(enum xe_engine_class class);
size_t xe_lrc_skip_size(void);
int  xe_lrc_init(struct xe_device *xe, struct xe_lrc *lrc, const struct xe_hw_engine *hwe, const struct xe_vm *vm,
                 u32 ring_size);
void xe_lrc_finish(struct xe_device *xe, struct xe_lrc *lrc);
void xe_lrc_write_ring(struct xe_lrc *lrc, const void *data, size_t size);
void xe_lrc_set_ring_tail(struct xe_lrc *lrc, u32 tail);
u32  xe_lrc_read_ctx_reg(const struct xe_lrc *lrc, int reg_nr);
void xe_lrc_write_ctx_reg(struct xe_lrc *lrc, int reg_nr, u32 val);
u64  xe_lrc_descriptor(const struct xe_lrc *lrc);
static inline u32 xe_lrc_pphwsp_offset(const struct xe_lrc *lrc)       { return lrc->ring.size; }
static inline u32 xe_lrc_regs_offset(const struct xe_lrc *lrc)         { return lrc->ring.size + LRC_PPHWSP_SIZE; }
static inline u32 xe_lrc_ggtt_addr(const struct xe_lrc *lrc)           { return lrc->ggtt + xe_lrc_pphwsp_offset(lrc); }
static inline u32 xe_lrc_ring_ggtt_addr(const struct xe_lrc *lrc)      { return lrc->ggtt; }
static inline u32 xe_lrc_seqno_ggtt_addr(const struct xe_lrc *lrc)
{
    return xe_lrc_ggtt_addr(lrc) + LRC_SEQNO_PPHWSP_OFFSET;
}
static inline u32 xe_lrc_start_seqno_ggtt_addr(const struct xe_lrc *lrc)
{
    return xe_lrc_ggtt_addr(lrc) + LRC_START_SEQNO_PPHWSP_OFFSET;
}
static inline u32 xe_lrc_ctx_job_timestamp_ggtt_addr(const struct xe_lrc *lrc)
{
    return xe_lrc_ggtt_addr(lrc) + LRC_CTX_JOB_TIMESTAMP_OFFSET;
}
static inline u32 xe_lrc_ctx_timestamp_ggtt_addr(const struct xe_lrc *lrc)
{
    return lrc->ggtt + xe_lrc_regs_offset(lrc) + CTX_TIMESTAMP * (u32)sizeof(u32);
}
u32  xe_lrc_seqno(const struct xe_lrc *lrc);
u32  xe_lrc_start_seqno(const struct xe_lrc *lrc);
const void *xe_lrc_image(const struct xe_lrc *lrc);
/* A seqno b has been reached when the status page holds a: sequence numbers wrap. */
static inline bool xe_seqno_passed(u32 a, u32 b)
{
    return (s32)(a - b) >= 0;
}

/* xe_ring_ops.c */
#define MAX_JOB_SIZE_DW 48
void xe_ring_ops_emit_job(struct xe_device *xe, struct xe_exec_queue *q, u64 batch_addr, u32 seqno);
void xe_ring_ops_emit_migration_job(struct xe_device *xe, struct xe_exec_queue *q, u64 batch_addr0, u64 batch_addr1,
                                    u32 migrate_flush_flags, u32 seqno);

/* xe_exec_queue.c */
int  xe_exec_queue_create(struct xe_device *xe, struct xe_hw_engine *hwe, struct xe_vm *vm, u32 flags,
                          struct xe_exec_queue **out);
int  xe_exec_queue_create_class(struct xe_device *xe, struct xe_vm *vm, enum xe_engine_class class, u32 flags,
                                struct xe_exec_queue **out);
void xe_exec_queue_destroy(struct xe_device *xe, struct xe_exec_queue *q);
static inline bool xe_exec_queue_is_migration(const struct xe_exec_queue *q)
{
    return q->vm && xe_vm_is_migration(q->vm);      /* xe_sched_job_is_migration */
}

/* xe_migrate.c */
int  xe_migrate_init(struct xe_device *xe);
void xe_migrate_fini(struct xe_device *xe);
int  xe_migrate_clear(struct xe_device *xe, struct xe_bo *bo, u32 clear_flags);
int  xe_migrate_copy(struct xe_device *xe, struct xe_bo *src_bo, struct xe_bo *dst_bo);
int  xe_migrate_probe(struct xe_device *xe, struct xe_bo *page, u32 value);
int  xe_migrate_vram_transfer(struct xe_device *xe, u64 vram_offset, u64 size, struct xe_bo *sys, u64 sys_offset,
                             struct xe_bo *ccs, u64 ccs_offset, bool restore);
u32  xe_device_ccs_bytes(const struct xe_device *xe, u64 size);
static inline bool xe_migrate_ready(const struct xe_device *xe)
{
    return xe->migrate && !xe->migrate->failed;
}

/* xe_file.c: clients, their handles, and the calls a client makes */
int  xe_file_open(struct xe_device *xe, void *task, bool admin, struct xe_file **out);
void xe_file_close(struct xe_device *xe, struct xe_file *xef);
struct xe_bo *xe_file_bo_at(struct xe_device *xe, void *task, u64 addr, u64 *bo_offset);
int  xe_file_ioctl(struct xe_device *xe, struct xe_file *xef, u32 nr, void *arg, u32 size);
u32  xe_file_ioctl_size(u32 nr);
bool xe_file_is_sync_wait(u32 nr);
int  xe_handle_alloc(struct xe_device *xe, struct xe_handle_table *t, void *object, u32 *handle);
void *xe_handle_lookup(const struct xe_handle_table *t, u32 handle);
void *xe_handle_remove(struct xe_device *xe, struct xe_handle_table *t, u32 handle);
void xe_handle_table_fini(struct xe_device *xe, struct xe_handle_table *t);
void xe_device_poll(struct xe_device *xe);
void xe_device_declare_wedged(struct xe_device *xe, const char *why);
void xe_file_wait_again(struct xe_device *xe, u32 timeout_us);
u32  xe_file_again_us(const struct xe_device *xe, u32 max_us);
static inline void xe_again_at(struct xe_device *xe, u64 when_us)
{
    if (!xe->again_at_us || when_us < xe->again_at_us)
        xe->again_at_us = when_us;
}

/* xe_query.c */
struct drm_xe_device_query;
int  xe_query_ioctl(struct xe_device *xe, struct xe_file *xef, struct drm_xe_device_query *query);
u64  xe_sysmem_limit(const struct xe_device *xe);

/* xe_sync.c: fences and DRM's sync objects */
struct drm_xe_sync;
struct xe_sync_entry {
    struct xe_syncobj *syncobj;
    struct xe_fence *fence;     /* what the call waits for (a reference); NULL: nothing, or it finished long ago */
    struct xe_fence *chain;     /* a timeline point made ahead of time: putting the call's fence there cannot fail */
    u64 timeline_value;
    u32 type;                   /* DRM_XE_SYNC_TYPE_* */
    bool signal;                /* the call puts its fence there; otherwise it waits for what is there */
};
struct xe_fence *xe_fence_create(struct xe_device *xe, struct xe_exec_queue *q, u32 seqno);
struct xe_fence *xe_fence_get(struct xe_fence *f);
void xe_fence_put(struct xe_device *xe, struct xe_fence *f);
void xe_fence_signal(struct xe_fence *f, int error);
struct xe_fence *xe_fence_stub(struct xe_device *xe);
void xe_sync_fini(struct xe_device *xe);
void xe_syncobj_free(struct xe_device *xe, struct xe_syncobj *so);
void xe_syncobj_replace_fence(struct xe_device *xe, struct xe_syncobj *so, struct xe_fence *f);
#define XE_SYNC_STACK_MAX 8
int  xe_sync_parse(struct xe_device *xe, struct xe_file *xef, u64 user_syncs, u32 count, struct xe_sync_entry **out);
int  xe_sync_parse_buf(struct xe_device *xe, struct xe_file *xef, u64 user_syncs, u32 count,
                       struct xe_sync_entry *stack_buf, u32 stack_cap, struct xe_sync_entry **out);
bool xe_sync_in_pending(struct xe_device *xe, const struct xe_sync_entry *syncs, u32 count);
void xe_sync_signal_out(struct xe_device *xe, struct xe_sync_entry *syncs, u32 count, struct xe_fence *f);
struct xe_fence *xe_fence_point_alloc(struct xe_device *xe);
void xe_syncobj_add_point(struct xe_device *xe, struct xe_syncobj *so, struct xe_fence *node, struct xe_fence *f,
                          u64 point);
int  xe_syncobj_timeline_wait_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_syncobj_timeline_signal_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_syncobj_query_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_syncobj_transfer_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
void xe_sync_free(struct xe_device *xe, struct xe_sync_entry *syncs, u32 count);
void xe_sync_free_buf(struct xe_device *xe, struct xe_sync_entry *syncs, u32 count, struct xe_sync_entry *stack_buf);
int  xe_syncobj_create_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_syncobj_destroy_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_syncobj_wait_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_syncobj_reset_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_syncobj_signal_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);

/* xe_exec.c: clients' contexts and their jobs */
int  xe_exec_queue_create_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_exec_queue_destroy_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_exec_queue_get_property_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
int  xe_exec_ioctl(struct xe_device *xe, struct xe_file *xef, void *arg);
void xe_exec_queue_poll(struct xe_device *xe, struct xe_exec_queue *q);
u32  xe_exec_quiesce(struct xe_device *xe, u32 timeout_ms);
void xe_exec_queue_user_destroy(struct xe_device *xe, struct xe_exec_queue *q);
void xe_exec_queue_ban(struct xe_device *xe, struct xe_exec_queue *q, int error, const char *why);
u32  xe_hw_fence_irq_run(struct xe_device *xe, struct xe_hw_engine *hwe);
int  xe_job_timer_install(struct xe_device *xe);
void xe_job_timer_uninstall(struct xe_device *xe);
void xe_job_timer_fn(void *arg);
u32  xe_exec_queue_job_timeout_ms(const struct xe_device *xe, const struct xe_exec_queue *q);
struct drm_xe_engine_class_instance;
struct xe_hw_engine *xe_user_engine(struct xe_device *xe, const struct drm_xe_engine_class_instance *eci);

/* xe_irq.c: the card's interrupt */
int  xe_irq_install(struct xe_device *xe);
void xe_irq_uninstall(struct xe_device *xe);
void xe_irq_suspend(struct xe_device *xe);
void xe_irq_resume(struct xe_device *xe, bool guc, bool hwe);
void xe_irq_enable_hwe(struct xe_device *xe);
void xe_irq_disable_media(struct xe_device *xe);
void xe_irq_handler(void *arg);
void xe_irq_wake(struct xe_device *xe);
int  xe_irq_wait(struct xe_device *xe, u32 timeout_us);
#define XE_IRQ_LOOK_NOTHING     0
#define XE_IRQ_LOOK_PENDING     1           /* an interrupt was pending in the registers: handled, counted as polled */
#define XE_IRQ_LOOK_UNANNOUNCED 2           /* a message or a finished job without one: counted as missed */
int  xe_irq_clock_look(struct xe_device *xe);
void xe_irq_note_unannounced(struct xe_device *xe);
void xe_irq_client_waited(struct xe_device *xe, bool woken);
void xe_irq_log_state(struct xe_device *xe, const char *why);
static inline bool xe_irq_enabled(const struct xe_device *xe)
{
    return xe->irq.installed && xe->irq.enabled;
}
/* Will an interrupt end a wait for this? If not, the wait has to look for itself. */
static inline bool xe_irq_announces(const struct xe_device *xe, u32 what)
{
    if (!what || !xe_irq_enabled(xe))
        return false;
    if ((what & XE_WAIT_G2H) && !xe->irq.guc_enabled)
        return false;
    if ((what & XE_WAIT_JOB) && !xe->irq.hwe_enabled)
        return false;
    return true;
}
/* Everything is announced: a client's thread may sleep instead of making its call again and again. */
static inline bool xe_irq_armed(const struct xe_device *xe)
{
    return xe_irq_announces(xe, XE_WAIT_G2H | XE_WAIT_JOB);
}
/* Does this bring-up go on to level 7's stages? Then it is their last one that lets processes in. */
static inline bool xe_irq_wanted(const struct xe_device *xe)
{
    return xe->level >= XE_LEVEL_IRQ && !xe->opt.irq_off;
}

/* xe_irq_test.c: level 7's stages */
int  xe_gt_irq_install(struct xe_device *xe);
int  xe_gt_irq_guc(struct xe_device *xe);
int  xe_gt_irq_engine(struct xe_device *xe);
int  xe_gt_irq_client(struct xe_device *xe);
int  xe_irq_test_fail(struct xe_device *xe, int ret);

/* xe_state_test.c: level 8's stages */
int  xe_gt_state_wa_gt(struct xe_device *xe);
int  xe_gt_state_wa_engine(struct xe_device *xe);
int  xe_gt_state_wa_whitelist(struct xe_device *xe);
int  xe_gt_state_wa_lrc(struct xe_device *xe);
int  xe_gt_state_mocs(struct xe_device *xe);
int  xe_gt_state_guc_pc(struct xe_device *xe);
int  xe_gt_state_job_timer(struct xe_device *xe);
void xe_state_test_abort(struct xe_device *xe);

/* xe_media.c: the video engines, after level 8 (config media=1) */
int  xe_gt_compute_init(struct xe_device *xe);
int  xe_gt_media_engines(struct xe_device *xe);
int  xe_gt_media_batch(struct xe_device *xe);
int  xe_gt_media_lrc(struct xe_device *xe);
int  xe_gt_media_client(struct xe_device *xe);
int  xe_gt_media_huc(struct xe_device *xe);
void xe_media_withdraw(struct xe_device *xe, enum xe_stage failed, int error);
void xe_media_test_abort(struct xe_device *xe);
static inline bool xe_hw_engine_is_media(const struct xe_hw_engine *hwe)
{
    return hwe->class == XE_ENGINE_CLASS_VIDEO_DECODE || hwe->class == XE_ENGINE_CLASS_VIDEO_ENHANCE;
}
void xe_gt_state_lists_init(struct xe_device *xe);
/* Does this bring-up go on to level 8's stages? Then it is their last one that lets processes in. */
static inline bool xe_state_wanted(const struct xe_device *xe)
{
    return xe->level >= XE_LEVEL_STATE && xe->level >= XE_LEVEL_IRQ && !xe->opt.irq_off;
}

/* xe_client_test.c: level 6's stages after the default context images */
int  xe_gt_client_open(struct xe_device *xe);
int  xe_gt_client_exec(struct xe_device *xe);
int  xe_gt_client_isolation(struct xe_device *xe);
int  xe_gt_client_close(struct xe_device *xe);
void xe_client_test_abort(struct xe_device *xe);

/* xe_gt.c, xe_uc.c */
int  xe_gt_record_default_lrcs(struct xe_device *xe);
int  xe_gt_rerecord_default_lrcs(struct xe_device *xe, void *old_image[XE_ENGINE_CLASS_MAX]);
int  xe_gt_record_class_lrc(struct xe_device *xe, struct xe_hw_engine *hwe);
int  xe_gt_lrc_wait_saved(struct xe_device *xe, const struct xe_exec_queue *q, u32 timeout_us);
u32  xe_lrc_emit_hwe_state_instructions(const struct xe_device *xe, const struct xe_hw_engine *hwe, u32 *cs);
u32  xe_lrc_count_state_instructions(const void *image, size_t size, u32 *total);
bool xe_lrc_image_find_reg(const void *image, size_t size, u32 reg, u32 *value);
void xe_gt_default_lrcs_fini(struct xe_device *xe);
void xe_gt_user_info_init(struct xe_device *xe);
int  xe_gt_exec_queue_kill(struct xe_device *xe, struct xe_exec_queue *q);
void xe_guc_ads_populate_post_load(struct xe_device *xe);
int  xe_gt_init_engines(struct xe_device *xe);
int  xe_uc_load_for_submission(struct xe_device *xe);
int  xe_gt_ct_probe(struct xe_device *xe);
int  xe_gt_engine_setup(struct xe_device *xe);
int  xe_gt_context_setup(struct xe_device *xe);
int  xe_gt_first_batch(struct xe_device *xe);
int  xe_gt_mem_objects(struct xe_device *xe);
int  xe_gt_mem_bind(struct xe_device *xe);
int  xe_gt_mem_batch(struct xe_device *xe);
int  xe_gt_mem_scratch(struct xe_device *xe);
int  xe_gt_mem_rebind(struct xe_device *xe);
int  xe_gt_copy_engine_setup(struct xe_device *xe);
int  xe_gt_copy_batch(struct xe_device *xe);
int  xe_gt_migrate_setup(struct xe_device *xe);
int  xe_gt_migrate_clear(struct xe_device *xe);
int  xe_gt_migrate_copy(struct xe_device *xe);
int  xe_gt_migrate_fresh(struct xe_device *xe);
int  xe_gt_fw_get(struct xe_device *xe);
void xe_gt_fw_put(struct xe_device *xe);
void xe_gt_exec_queue_release(struct xe_device *xe, struct xe_exec_queue *q);
void xe_gt_job_log_state(struct xe_device *xe, const struct xe_exec_queue *q, const char *why);
void xe_gt_fini(struct xe_device *xe);
int  xe_gt_reset_hw(struct xe_device *xe);

static inline struct xe_device *gt_to_xe(const struct xe_gt *gt)
{
    return (struct xe_device *)((char *)gt - offsetof(struct xe_device, gt));
}
/* Only for an engine the card has: its id is its index in the GT's table. */
static inline struct xe_gt *hwe_to_gt(const struct xe_hw_engine *hwe)
{
    return (struct xe_gt *)((char *)(hwe - hwe->id) - offsetof(struct xe_gt, hw_engines));
}

#define xe_info(xe, fmt, ...)  xe_os_log((xe)->os, fmt, ##__VA_ARGS__)
#define xe_err(xe, fmt, ...)   xe_os_log((xe)->os, "ERROR: " fmt, ##__VA_ARGS__)

#endif
