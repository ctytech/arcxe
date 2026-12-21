/* SPDX-License-Identifier: MIT */
#ifndef MOCK_OS_H
#define MOCK_OS_H

#include "xe_core.h"
#include "arcxe_metal.h"
#include "arcxe_pipe.h"

#define MOCK_MAX_PAGES      65536
#define MOCK_MAX_WRITE_LOG  4096
#define MOCK_FB_GGTT        0x00800000u
#define MOCK_MAX_VRAM_MAPS  128         /* BAR 2 windows, as the kext's ARCXE_MAX_VRAM_MAPS */
#define MOCK_MAX_CTX        1024        /* context IDs the model's GuC keeps; the real one takes any below GUC_ID_MAX */
#define MOCK_TLB_ENTRIES    16384       /* per engine */
#define MOCK_ENGINES        15          /* rcs0, bcs0, eight decoders, four enhancers, ccs0 */
#define MOCK_RCS            0           /* the render engine */
#define MOCK_BCS            1           /* the copy engine */
#define MOCK_VCS(n)         (2 + (n))   /* video decoder n (0 to 7): there only if the fuses leave it */
#define MOCK_VECS(n)        (10 + (n))  /* video enhancer n (0 to 3) */
#define MOCK_CCS0           14          /* compute engine 0 (mode 1) */
#define MOCK_VRAM_FILL      0xdb        /* what video memory holds before anybody writes it */
#define MOCK_MAX_USER_PINS  64
#define MOCK_MAX_USER_MAPS  256
#define MOCK_STATE_MAGIC    0x57a7e000u /* what the model leaves in an image it has saved engine state into */
#define MOCK_STATE_DWORD    512         /* ... at this dword of the image's first page */
/* what can raise the card's interrupt in the model: the engines (a source's number is its engine's) and the GuC */
#define MOCK_IRQ_RCS        MOCK_RCS
#define MOCK_IRQ_BCS        MOCK_BCS
#define MOCK_IRQ_VCS(n)     MOCK_VCS(n)
#define MOCK_IRQ_VECS(n)    MOCK_VECS(n)
#define MOCK_IRQ_CCS0       MOCK_CCS0
#define MOCK_IRQ_GUC        MOCK_ENGINES
#define MOCK_IRQ_SOURCES    (MOCK_ENGINES + 1)
#define MOCK_IRQ_STALE_MASTER 0x0c000000u   /* what GFX_MSTR_IRQ holds before anybody clears it (as on the A750) */
#define MOCK_REGSET_MAX     128         /* registers of one engine's save/restore list the model's GuC keeps */
#define MOCK_SVG_MAX        64          /* state instructions the render engine's current context has emitted */
#define MOCK_CTX_REGS       8           /* registers of the render pipeline that are part of a context */
#define MOCK_SLPC_RPMAX     2500u       /* MHz: the highest frequency the model's GuC starts out with (above RP0) */

/* One ring of the GuC's buffer channel, as the driver registered it. */
struct mock_ctb {
    u64  desc, base;
    u32  size;
    u32  have;                      /* which of the three keys were set */
};

struct mock_cs_stream {
    bool ring;                      /* wraps at size; else a batch, read until its end command */
    bool ggtt;
    u64  base;
    u32  size, pos, left;           /* ring: bytes still to execute */
};

struct mock_gpu_as {
    bool ppgtt;                     /* the context has page tables of its own */
    u64  pml4;                      /* their root, as the context's PDP0 gives it */
    u64  lrca;                      /* GTT address of the context's status page */
};

/* The context on an engine, when one is. */
struct mock_run {
    bool active;
    bool waiting;                   /* in a semaphore wait */
    bool hung;                      /* in a batch that never ends: it cannot be preempted, only reset */
    u32  ctx_id;
    struct mock_gpu_as as;
    struct mock_cs_stream stack[2]; /* the ring, and the batch it called */
    int  depth;
    u32  tail;
    u64  sema_addr;
    u32  sema_data;
    bool sema_ggtt;
};

struct mock_ctx {
    bool registered, enabled;
    u32  guc_class, submit_mask;
    u64  desc;                      /* context descriptor: address of its image and the mode bits */
    u32  policies;                  /* policy updates received */
    u32  freq_req, freq_reqs;       /* what it was last told of the context's frequency (key 0x2005), and how often */
    bool has_saved;                 /* it was taken off the engine in the middle of its work and waits its turn */
    struct mock_run saved;
};

/* What the engine found behind one 4 KiB page of an address space, as it caches it. */
enum { MOCK_XL_SYS = 1, MOCK_XL_VRAM, MOCK_XL_NULL };

struct mock_tlb_entry {
    u32  gen;                       /* valid while it is the engine's current one */
    bool writable;
    int  kind;
    u64  root;                      /* the address space: its root table */
    u64  va;
    u64  phys;                      /* bus address of the host page, or the video memory address */
};

struct mock_engine {
    const char *name;
    u32  base;                      /* of its registers */
    u8   guc_class;
    struct mock_tlb_entry *tlb;     /* the translations it has cached */
    u32  tlb_gen;
    struct mock_run run;
    bool restored;                  /* the context on it had its engine state restored from its image */
    bool loaded;                    /* an idle context's state is still in the registers, not yet in its image */
    u64  loaded_lrca;
    u32  rr;                        /* the context that last got a turn */
    int  index;
    int  contexts_run, batches_executed, tlb_flushes;
};

/*
 * The card's GSC behind its HECI interface (0x373000), as far as loading the HuC goes: the two buffers and their
 * control registers, the bus conversation (version 2.2, capabilities, the clients and their properties, a
 * connection, credits), the message that says its memory is ready, upon which it restarts into the mode that has a
 * PXP client, and the PXP request that has it load the HuC from video memory.
 */
#define MOCK_GSC_BASE       0x373000u
#define MOCK_GSC_DEPTH      32u         /* slots of each buffer */
#define MOCK_GSC_MKHI_ADDR  2           /* its own client, at a fixed address */
#define MOCK_GSC_OTHER_ADDR 4           /* a client nobody here asks for */
#define MOCK_GSC_PXP_ADDR   7           /* the PXP client: there only once the GSC has its memory */

struct mock_gsc {
    /* what a test may ask of it */
    bool dead;                  /* its registers read all ones */
    bool old_bus;               /* it speaks bus protocol 2.1: no capabilities, no extended header */
    bool no_gsc_cap;            /* it does not grant the GSC's extended header */
    bool never_pxp;             /* told its memory is ready, it restarts and has no PXP client all the same */
    bool refuse_huc;            /* it answers the request with an error status */
    bool no_verify;             /* it takes the request and the card never says the HuC is verified */
    bool silent;                /* it takes the request and never answers */
    bool pxp_dynamic;           /* its PXP client is not at a fixed address: it wants a connection, and credits count
                                   (an A750's is fixed) */
    bool no_late_client;        /* it never adds a client after its list (a host that did not allow it sees the same) */
    u32  restart_us;            /* how long its restart takes */
    const void *huc_image;      /* the image it is willing to load: what lies at the address it is given must be it */
    size_t huc_size;
    /* its state */
    bool me_ready, host_ready, started, caps, pxp_mode, connected, reply_pending;
    u64  restart_at;            /* a restart is under way until then (0: none) */
    u64  pxp_client_at;         /* after a restart its PXP client is there from then on (0: as soon as it is asked) */
    bool enumerated;            /* the host has been given the list of clients */
    bool allow_add, pxp_listed; /* the host allowed clients to be added; the host has been told of the PXP client */
    u32  host_flags;            /* the host's IE, IS, RDY and RST bits */
    u32  hbuf[256], mbuf[256];  /* host to firmware, firmware to host */
    u8   h_wp, h_rp, m_wp, m_rp;
    u32  opmem_lo, opmem_hi, opmem_limit;
    u8   conn_host;
    u32  credits_given;         /* messages the host may still send over the connection */
    u32  host_credits;          /* answers the host has made room for */
    u8   reply_client;
    u32  reply_fence;
    /* what it saw */
    int  resets, restarts, mem_ready, connects, huc_requests, huc_loads, already, adds;
    int  violations;
    const char *first_violation;
};

/* The display engine and up to four monitors, DisplayPort or HDMI (mock_display.c). */
#define MOCK_SINKS  4
#define MOCK_PIPES  4               /* the pipes that are modelled, in the order of the driver's heads: A, C, D, B */

struct mock_sink {
    int  sink_ddi, sink_aux;        /* the port (its DDI index) the monitor is on, -1: none; its AUX channel */
    /* an HDMI monitor: no AUX channel; its EDID and status registers on the DDC pins `ddc_pin` */
    bool hdmi;
    int  ddc_pin;
    u8   hdmi_level;                /* the transmitter row its port must be at to lock (the board's) */
    bool hpd_low;                   /* its pin stays down while it is plugged in (its DDC still answers) */
    bool ddc_deaf;                  /* its DDC pins do not answer */
    bool scdc;                      /* it answers at the status registers' address (0x54) */
    u8   scdc_tmds_config;          /* SCDC 0x20 as it stands (bit 0 scrambling, bit 1 the 1/40 clock ratio): a monitor
                                       sees a picture only when it was told what the port sends */
    u32  scdc_writes;
    u32  scdc_forgets;              /* it forgets that setting this many times when its port starts sending (it wakes) */
    u32  hdmi_locks;                /* looks at which it had a picture (the model counts them, mock_display_hdmi_signal) */
    const u8 *edid;
    u32  edid_len;
    u8   edid_segment, edid_offset;
    u32  edid_chunk;                /* the receiver gives at most this many bytes a read (0: all that is asked) */
    bool edid_corrupt_once;         /* the base block's checksum arrives wrong the first time */
    u32  edid_stops;
    u8   dpcd[0x700], dpcd_ext[16];
    u8   need_vswing, need_preemph; /* the levels at which the receiver recovers the clock, and equalises */
    u32  fail_rate;                 /* a link rate (kHz) at which nothing ever locks */
    bool trained;
    u32  cr_reached, pattern_writes;
    bool deaf;                      /* plugged in, its pin up, and not answering on the AUX channel (a monitor waking) */
    bool lose_link;                 /* the receiver has lost the link the port trained (it says so until trained anew) */
};

struct mock_pipe {
    bool pipe_frozen, pipe_never_starts, plane_on;
    u64  pipe_start_us, scan_vram;
    u32  frames_at_stop, pipe_status, pipe_enables, pipe_disables, plane_arms;
    /* what the plane scans out from (PLANE_SURFLIVE): what PLANE_SURF was given, from the vertical blank after */
    u32  surf_live, surf_pending, surf_pending_frame;
    bool surf_is_pending;
    /* the cursor plane, as its base register's write armed it */
    bool cursor_on;
    u32  cursor_arms, cursor_mode, cursor_base, cursor_pos;
};

struct mock_display {
    struct mock_sink sink[MOCK_SINKS];
    struct mock_pipe pipe[MOCK_PIPES];
    bool board_lanes_reversed;      /* the board crosses the lanes: nothing locks unless the port is told */
    u32  aux_transactions, aux_timeouts, aux_defers, aux_defer_count;
    u32  aux_defer_every;           /* every n-th transaction is answered "not yet" (0: none) */
    u32  aux_garble;                /* this many transactions come back undecodable */
    /* the flash */
    const u8 *vbt;
    u32  vbt_len, vbt_flash_at, orom_offset, spi_addr, spi_reads;
    /* hot-plug: pulses the card has latched on its pins and not been asked about (bits of SHOTPLUG_CTL_DDI, _TC) */
    u32  hpd_latch_ddi, hpd_latch_tc, hpd_clears;
    bool off_the_bus;               /* the card does not answer: its hot-plug registers read all ones */
    /* the pipes */
    bool model_pipe;                /* the pipes are modelled (off: their registers only store, as a firmware's picture) */
    u32  cdclk_changes_live;        /* the core clock changed while a pipe ran (allowed upwards: counted) */
    /* faults */
    u32  stuck_well;                /* 1 + the index of a main power well that never comes up (0: none) */
    bool pll_never_locks, cdclk_never_locks, no_idle_done;
    /* the I2C controller of the DDC pins (GMBUS) */
    struct {
        bool active, nak, wait_phase;
        u8   addr;
        bool read;
        u32  remaining;             /* bytes of the read cycle not yet taken from GMBUS3 */
        u32  at;                    /* where the next byte comes from (the target's own offset) */
        u32  transfers, stops, naks, bytes;
    } gmbus;
    /* what the driver did that hardware would not forgive */
    u32  violations;
    char first_violation[120];
    u32  reads;
};

struct xe_os {
    struct mock_display disp;
    u8  *bar0;
    u16  devid;
    u8   revid;
    u16  gmch_ctl;
    u64  bar_start[6], bar_len[6];

    /* host pages handed to the driver: CPU address and the bus address the card uses for it */
    u8  *page_cpu[MOCK_MAX_PAGES];
    u64  page_bus[MOCK_MAX_PAGES];
    u32  bus_slot[MOCK_MAX_PAGES];  /* by (bus address - bus_base) / 4 KiB: the slot + 1 that holds it */
    u64  bus_base;
    int  dma_allocs, dma_live, dma_fail_after;
    int  dma_bad_frees;             /* something was freed as the driver's own pages that is not: a process's */
    bool dma_contiguous;            /* not a fault: a buffer's pages follow each other, from a multiple of 2 MiB */
    u64  dma_contig_next;
    u32  dma_contig_break;          /* ... except that after this many pages (0: never) the rest are elsewhere */

    const void *fw_file;            /* what xe_os_firmware_get returns */
    size_t fw_file_size;
    const void *fw_data;            /* what the boot ROM compares the upload with */
    size_t fw_size;
    int  fw_gets;

    u32  hwconfig[16];
    u32  hwconfig_size;

    /* faults a test can switch on */
    bool bar_dead, forcewake_dead, pcode_not_ready, ggtt_read_only, force_rsa_fail, hwconfig_drop_copy;
    bool bus_master;
    bool verbose;
    /* level 3 faults */
    bool render_forcewake_dead;     /* the render well never acknowledges */
    bool fail_full_load;            /* the firmware rejects the full ADS */
    bool ct_reject_control;         /* the GuC refuses to enable the buffer channel */
    bool ct_drop_replies;           /* the GuC stops writing to the G2H ring */
    bool ct_corrupt_g2h;            /* the next G2H message does not claim to come from the GuC */
    bool ct_retry_once;             /* the next request is answered "retry" */
    bool guc_refuse_register;       /* context registration fails */
    bool engine_hang;               /* the engine never executes what it is given */
    bool vram_map_fail;
    bool vram_writes_lost;          /* windows onto video memory are not connected to it */
    bool guc_accepts_fewer_engines; /* not a fault: the firmware does not insist on every engine the fuses give */
    /* level 4 faults */
    bool guc_ignore_range_inval;    /* the GuC acknowledges a range invalidation without doing it */
    bool guc_drop_range_inval;      /* the GuC never acknowledges a range invalidation */
    /* level 5 faults */
    bool bcs_hang;                  /* the copy engine never executes what it is given */
    bool blt_fill_short;            /* a fill stops one row early */
    bool blt_fill_leaves_word;      /* a fill leaves one dword in the last page of every 64 KiB of video memory */
    u64  blt_fill_skip_page;        /* a fill leaves this page of video memory (by its offset) alone; 0: none */
    bool bcs_store_lost;            /* a dword store in a batch of the copy engine goes nowhere */
    bool blt_copy_garbles;          /* a copy changes a byte in every page it writes */
    bool blt_copy_swaps;            /* a copy reverses the bytes of every dword (twice gives the original back) */
    bool ccs_ignored;               /* compression metadata is not written */
    /* level 6 */
    bool ctx_save_keeps_inhibit;    /* a saved image still says "do not restore the engine state" */
    bool ctx_saved_only_on_switch;  /* not a fault: an idle context stays loaded until another takes the engine */
    bool inhibit_loads_registers;   /* not a fault: "do not restore" still loads every register the image lists */
    bool ctx_save_garbles;          /* a context that was restored is saved as something that is not an image */
    bool rcs_hang;                  /* the render engine never executes what it is given */
    bool media_hang;                /* a video engine never executes what it is given */
    int  media_hang_engine;         /* ... only this one (a MOCK_VCS / MOCK_VECS number; 0: every video engine) */
    u64  timestamp_offset;          /* added to every engine's timestamp counter */
#define MOCK_BCS_TIMESTAMP_LEAD 0x123456000ull  /* each engine counts for itself: the copy engine is this far ahead */
    u32  timestamp_step_us;         /* time that passes with every read of a timestamp register */
    int  timestamp_reads;
    int  timestamp_reads_max;       /* more reads than this end the test (0: no limit) */
    bool user_copy_fail;            /* a process's memory cannot be read or written */
    bool user_pin_fail;             /* a process's memory cannot be pinned */
    bool user_pin_short;            /* a fault: a pin gives one page fewer than it was asked for */
    int  user_pin_fail_after;       /* ... from this many pins on (-1: never) */
    struct { void *task; u64 uaddr, size; u64 *pages; bool ro, live; } user_pin[MOCK_MAX_USER_PINS];
    int  user_pins_live, user_pins_total, user_pins_ro, user_bad_unpins;
    int  user_bad_pins;             /* a pin was asked for that the driver must not ask for: no process, no pages */
    u64  user_pinned_bytes;
    int  user_fault_after;          /* ... from this many copies on (-1: never) */
    u64  user_bad_addr;             /* ... at this address only (0: none) */
    bool user_map_fail;             /* a buffer cannot be mapped into a process */

    /* video memory: all of it, lazily; and the windows the driver has open onto it through BAR 2 */
    u8  *vram_base;
    u64  vram_size, vram_usable;
    u8  *vram_touched;              /* a bit per page: somebody has written or mapped it */
    struct { u64 offset; size_t size; u8 *cpu; bool detached; } vram[MOCK_MAX_VRAM_MAPS];
    int  vram_maps_live, vram_maps_total, vram_bad_unmaps;
    u64  fb_start, fb_end;          /* the firmware's framebuffer in video memory: nobody else's */
    int  vram_fb_maps, fb_gpu_writes;

    /* what processes see (level 6) */
    /* a mapping as IOKit keeps it: `refs` holders, and `live` until any of them unmaps it */
    struct { void *task; bool vram; u64 offset, size; const void *cpu; bool live; unsigned int refs, options; }
        user_map[MOCK_MAX_USER_MAPS];
    int  user_maps_handed_out_again; /* a view was given the mapping the process already had (no kIOMapUnique) */
    int  user_maps_live, user_maps_total, user_bad_unmaps, user_copies_in, user_copies_out;
    int  user_wild_copies;          /* copies at addresses the process does not have: each got XE_EFAULT */
    int  user_map_shared_vram;      /* two processes were shown the same video memory */
    int  user_map_cached_vram;      /* video memory was mapped without write-combining */

    /* the driver's bookkeeping memory */
    int  heap_allocs, heap_live, heap_fail_after, heap_bad_frees;
    size_t heap_bytes;
    void **heap_set;                        /* every block that is allocated now */
    void *heap_kept_first, *heap_kept_last; /* freed blocks, kept for a while as they were left */
    u64  heap_kept_bytes;

    /* the engines */
    struct mock_engine eng[MOCK_ENGINES];
    int  tlb_hits, tlb_flushes, tlb_range_flushes, stale_tlb_uses, pt_reads;
    int  walks_compact;             /* walks that ended in a table of 64 KiB entries */
    /* the copy engine's commands */
    int  blt_fills, blt_copies, ccs_blits, flush_dws, lri_writes, lri_foreign, lri_dropped, sdi_qwords;
    int  blt_mocs_bad;              /* blits that did not name the uncached MOCS entry */
    int  ccs_unflushed;             /* contexts that left the engine with metadata written and not flushed */
    bool ccs_pending;
    u64  blt_bytes_filled, blt_bytes_copied, ccs_blocks_written;
    u32  blit_cctl_at_first_copy;   /* what BLIT_CCTL held when the first XY_FAST_COPY_BLT ran */
    int  walks_sys[4], walks_vram[4], walks_null, null_reads, null_writes;
    int  sema_waits, sema_resumes, stores, copies, submits_while_running;
    /* contexts sharing an engine (level 6) */
    int  ctx_saves, ctx_restores, ctx_restores_inhibited, ctx_lite_restores, preemptions, engine_resets, hangs;
    int  srm_stores, srm_dropped, lri_gpr;
    int  srm_refused;                       /* stores of a register a batch may not read: zero was stored instead */
    int  ct_range_invalidations;
    u64  last_inval_start, last_inval_length;

    /* the GuC's view */
    u32  guc_params[GUC_CTL_MAX_DWORDS];    /* the parameters it started with */
    bool guc_full;                          /* started with the full ADS */
    u32  guc_engine_masks[GUC_MAX_ENGINE_CLASSES];
    struct mock_ctb h2g, g2h;
    bool ct_enabled, ct_broken;
    u32  h2g_head, g2h_tail;                /* the GuC's own indices */
    struct mock_ctx *ctx;                   /* MOCK_MAX_CTX of them, by ID */
    const char *ct_fail_reason, *exec_fail_reason;
    int  ct_h2g_msgs, ct_g2h_msgs, ct_h2g_wraps, ct_g2h_wraps, ct_refusals, ct_tlb_invalidations;
    int  contexts_registered, contexts_deregistered, contexts_run, batches_executed, user_interrupts, gt_resets;
    int  mcr_terminated_reads, mcr_unicast_writes;
    u64  last_store_addr;
    u32  last_store_value;

    /*
     * The card's interrupt (level 7). The registers are the hierarchy a DG2 has: a source's vector is latched if
     * its class is enabled and the vector not masked; that sets the source's bit in GT_INTR_DW0, which sets the
     * GT's bit in GFX_MSTR_IRQ and the tile's in DG1_MSTR_TILE_INTR; with the master enabled the card sends its
     * message. A message is sent when "master enabled and a tile bit set" becomes true, and at no other time.
     */
    void (*irq_handler)(void *arg);         /* what the driver gave the OS */
    void *irq_arg;
    bool irq_os_enabled;
    bool irq_msg_pending;                   /* a message arrived and the handler has not been called for it yet */
    bool irq_master, irq_line;
    bool irq_woken;                         /* xe_os_irq_wake since the wait in progress began */
    bool irq_in_handler;
    u32  irq_tile, irq_gfx;                 /* the status bits of the two master registers */
    u32  irq_dw[2];                         /* GT_INTR_DW0/1 */
    u32  irq_dw_queued[2];                  /* ... what arrived while a read was holding the register */
    u32  irq_dw_serviced[2];                /* ... bits whose identity has been read since they were set */
    bool irq_dw_locked[2];
    u32  irq_ident[2];                      /* INTR_IDENTITY_REG0/1 */
    u16  irq_iir[MOCK_IRQ_SOURCES];         /* each source's latched vectors */
    /* one more source, for an interrupt the driver did not ask for: any bit of either bank, any identity */
    u32  irq_stray_bit;
    u8   irq_stray_bank, irq_stray_class, irq_stray_instance;
    u16  irq_stray_iir;
    /* a source raises a vector at the n-th access to an interrupt register from now (0: not) */
    int  irq_inject_after;
    unsigned int irq_inject_src;
    u16  irq_inject_vec;
    void (*irq_wait_hook)(struct xe_os *os, void *arg);     /* called as a wait of the core's begins */
    void *irq_wait_arg;
    /* the GuC acts on what it was sent when time passes, not inside the write that told it to look */
    bool async, h2g_kicked;
    /* interrupt faults */
    bool irq_no_msi;                        /* the OS has no interrupt to give for the card */
    bool irq_msgs_lost;                     /* the card's messages never arrive (the registers still say pending) */
    int  irq_lose_next;                     /* ... the next n of them */
    bool irq_guc_silent;                    /* the GuC writes its messages without raising its interrupt */
    bool irq_engine_silent;                 /* MI_USER_INTERRUPT raises nothing */
    bool irq_display_stuck;                 /* something that is not the GT's keeps the master status up */
    bool irq_identity_dead;                 /* the identity register never becomes valid */
    int  irq_identity_delay;                /* not a fault: it becomes valid only at the n-th read after the select */
    int  irq_ident_wait[2];
    u64  sdi_lose_addr;                     /* a store of a dword to this address of a context's goes nowhere; 0: none */
    bool sema_ignored;                      /* a batch that is to wait for the host does not wait */
    void (*irq_idle_hook)(struct xe_os *os, void *arg);     /* what other threads do while one sleeps between calls */
    void *irq_idle_arg;
    /* what happened to interrupts */
    int  irq_installs, irq_uninstalls, irq_msgs, irq_lost, irq_handler_calls, irq_spurious_calls;
    int  irq_msgs_nobody;                   /* messages the card sent with no handler installed */
    int  irq_raised[MOCK_IRQ_SOURCES];      /* events of each source */
    int  irq_gated[MOCK_IRQ_SOURCES];       /* ... that went nowhere: class not enabled, or vector masked */
    int  irq_dw_bad_clears;                 /* GT_INTR_DW bits written off without their identity having been read */
    int  irq_ident_unacked;                 /* an identity selected while the last one had not been acknowledged */
    int  irq_selector_bad;                  /* a selector that names nothing pending, or more than one bit */
    int  irq_waits, irq_wait_timeouts, irq_idle_waits, irq_wakes;
    int  irq_handler_waits;                 /* the handler waited or slept: it never may */
    int  irq_handler_stray_writes;          /* the handler wrote a register that is neither an interrupt register nor
                                               the GuC's doorbell */
    int  irq_unmasked_reads;                /* the handler read the master status without switching the master off first */
    int  irq_gu_misc_iir_reads;             /* reads of GU misc's status register */
    int  irq_runaway;                       /* a wait in which the handler was called without end */
    int  irq_list_damage;                   /* an engine's list of contexts was not a list of live contexts */
    /* The driver is in a state it must not be let go on from (it would walk freed memory): the test ends. */
    void (*fatal)(struct xe_os *os, const char *why);
    int  irq_dropped_at_uninstall;          /* a message was pending when the handler was taken away */
    int  irq_master_on_at_uninstall;        /* the card could still interrupt when the handler was taken away */

    /*
     * Level 8.
     * The timer: its function is called when the time it was set for has come, and only where a thread could have
     * taken the driver's lock: inside a wait, or when a test says so (mock_timer_run).
     */
    void (*timer_fn)(void *arg);
    void *timer_arg;
    bool timer_armed, timer_in_fn;
    u64  timer_when;
    bool timer_none;                        /* a fault: the system has no timer to give */
    int  timer_installs, timer_uninstalls, timer_arms, timer_cancels, timer_fires;
    int  timer_fn_waits;                    /* the timer's function waited: it never may */
    int  timer_bad_arms;                    /* set with no function named */
    int  timer_armed_at_uninstall;
    /* the media engines' power wells, one per decoder and enhancer the fuses leave */
    u32  freq_busy_force_mhz;               /* a fault: with a context on an engine the GT runs at this frequency */
    int  slpc_query_dead_after;             /* a fault: the GuC answers this many queries for its limits, then none */
    u32  slpc_start_us;                     /* not a fault: how long the GuC takes to report itself running (0: at once) */
    u64  slpc_running_at;
    bool media_forcewake_dead;              /* a fault: they never acknowledge */
    int  media_forcewake_dead_after;        /* a fault: ... from the one after this many wakes on (0: not used) */
    int  media_wakes;
    int  policy_updates;                    /* policy updates the GuC took, of all contexts */
    int  global_mocs_writes;                /* writes to the table of the other half of MOCS, which a DG2 has not */
    const char *log_watch;                  /* lines of the log that contain this are counted */
    int  log_watch_hits;
    /* registers that do not take what is written to them (0: none): a fault */
    u32  reg_stuck[4];
    int  reg_stuck_writes;
    /*
     * Whitelists. A batch that is not privileged may load or store a register only if a slot of the engine's
     * (RING_FORCE_TO_NONPRIV) allows it; the general-purpose registers are always allowed.
     */
    /*
     * As on an A750: a store of a register the batch may not read puts zero where the value should go, and four of
     * the render context registers (0x6208, 0x7004, 0x731c, 0xb158) are given to any batch.
     */
    bool srm_refused_dropped;               /* not a fault: such a store is dropped instead, and nothing is written */
    bool nonpriv_builtin_ctx;               /* not a fault: the hardware lets any batch read every render context register */
    bool nonpriv_builtin_none;              /* not a fault: ... none of them */
    bool nonpriv_builtin_timestamp;         /* not a fault: ... and every engine's context timestamp (the render
                                               engine's it gives in any case) */
    bool reset_keeps_nonpriv;               /* not a fault: an engine reset leaves the whitelist slots as they are */
    bool reset_clears_mocs;                 /* not a fault: a reset of the render engine costs the MOCS registers */
    bool reset_restores_nothing;            /* a fault: the GuC does not restore its register list after a reset */
    bool nonpriv_ignored;                   /* a fault: the slots hold what is written and allow nothing */
    u32  nonpriv_builtin_reg;               /* not a fault: one more register the hardware gives to any batch */
    u32  nonpriv_sticky_slot;               /* a fault: this slot of the render engine (counted from 1) keeps the
                                             * entry it was given, whatever is written into it afterwards */
    int  nonpriv_sticky_hits;
    int  nonpriv_reads, nonpriv_writes, lri_ctx;
    /* the save/restore list the GuC was given for each of the two engines, and what it did with it */
    u32  regset[MOCK_ENGINES][MOCK_REGSET_MAX];
    u32  regset_flags[MOCK_ENGINES][MOCK_REGSET_MAX];
    u32  sleep_loses_reg;                   /* not a fault: a register that does not keep its value while the GT
                                               sleeps (0: none) */
    int  regset_n[MOCK_ENGINES], regset_restored;
    /* the render engine's context state beyond the registers of its own range */
    u32  svg[MOCK_SVG_MAX];                 /* headers of the state instructions the current context has emitted */
    u16  svg_len[MOCK_SVG_MAX];
    int  svg_n, svg_cmds;
    bool ctx_regs_not_saved;                /* not a fault: the render pipeline's registers are not part of an image */
    bool svg_not_saved;                     /* a fault: ... nor the state instructions */
    bool bcs_ctx_reg_not_saved;             /* not a fault: the copy engine does not keep BLIT_CCTL in its images */
    bool ctx_regs_not_restored;             /* a fault: the render engine keeps its context registers in an image and
                                               does not load them from it */
    bool bcs_ctx_reg_not_restored;          /* a fault: ... the copy engine, BLIT_CCTL */
    u32  reset_loses_reg;                   /* a fault: the GuC does not restore this register of its list (0: none) */
    u32  freq_force_mhz;                    /* a fault: the GT runs at this frequency whatever it is told (0: not) */
    /* the GuC's frequency control (SLPC), and the frequency the GT runs at */
    bool slpc_running;
    bool slpc_refuse;                       /* a fault: it refuses every request */
    bool slpc_never_runs;                   /* a fault: it takes the start request and never reports itself running */
    bool slpc_query_dead;                   /* a fault: it does not answer the query for its limits */
    bool slpc_ignores_limits;               /* a fault: it keeps the limits it started with */
    bool freq_reads_zero;                   /* a fault: the frequency register reads zero (as in RC6) */
    bool gucrc;                             /* RC6 was handed to it */
    u32  gucrc_rc_state;                    /* what it writes into RC_STATE when it is */
    u64  slpc_shared;
    u32  slpc_min, slpc_max, slpc_start_max;    /* MHz; slpc_start_max 0: MOCK_SLPC_RPMAX */
    u32  slpc_start_min;                    /* MHz; 0: the card's lowest */
    u32  slpc_ignore_eff;                   /* what it was last told about its "efficient frequency" rule */
    u32  slpc_strategies;                   /* ... and about its strategies (SLPC_PARAM_STRATEGIES) */
    int  slpc_resets, slpc_queries, slpc_params, gucrc_requests;

    /*
     * The Metal stage. The I/O registry as far as one service of the driver's goes, a timer of the
     * driver's own beside the core's, and what Metal's loader makes of that registry (mock_metal_devices). The
     * driver puts the service in and takes it out through mock_metal_ops, as ArcXe.cpp does through IOKit.
     */
    struct {
        bool present;                       /* attached and registered: IOKit's matching finds it */
        char class_name[32], super_name[32], parent_class[32];
        char keys[2][32], values[2][64];    /* its string properties */
    } metal_svc;
    bool metal_no_registry;                 /* a fault: the registry does not take the service */
    bool metal_timer_armed;
    u64  metal_timer_when;
    int  metal_processes;                   /* processes that have started Metal: each holds a publish notification */
    const char *metal_bundles[4];           /* the bundle directories the file system has */
    int  metal_publishes, metal_withdrawals, metal_timer_arms, metal_timer_cancels, metal_timer_fires;
    int  metal_double_publishes;            /* put in while it was there */
    int  metal_bad_withdrawals;             /* taken out while it was not */
    int  metal_notifications;               /* times a process was told a service of the class Metal matches appeared */
    int  metal_terminations;                /* ... and that it went */

    /*
     * The pipe stage (kexts/ArcXe/arcxe_pipe.h). What the driver's pipe touches outside itself:
     *   - the I/O registry as far as the AGDC object goes, with what Apple's base class of it does when an object
     *     of the class is started and stopped (mock_agdc_ops), and the base class's user client;
     *   - IOSurface: surfaces with an ID, an owning task and memory that stays while anybody holds it;
     *   - the port a pipe client's messages go to;
     *   - and the presentation code's part (mock_presentment), which is how user space decides that a framebuffer
     *     has a display pipe.
     */
    struct {
        bool present;                       /* started by the base class and registered */
        char class_name[32], super_name[40], parent_class[32];
        int  table_index;                   /* its place in the base class's table of sixteen; -1: none was free */
        u64  registry_id;
    } agdc_svc;
    struct arcxe_agdc *agdc;                /* the object's answers: set by the driver before it publishes */
    bool agdc_no_registry;                  /* a fault: the registry does not take the object */
    int  agdc_table_others;                 /* objects of the class other drivers have in the table (16 at most) */
    bool agdc_timer_armed;
    u64  agdc_timer_when;
    int  agdc_publishes, agdc_withdrawals, agdc_double_publishes, agdc_bad_withdrawals, agdc_timer_arms, agdc_timer_cancels;
    int  agdc_start_refused;                /* the base class's start did not get its two answers */
    int  agdc_client_opens, agdc_client_refusals;   /* tasks that asked for the class's user client, and were refused */
    bool agdc_lets_tasks_in;                /* the object's newUserClient lets a task with Apple's entitlement in */
    u64  pipe_fb_object, pipe_pci_object;   /* the framebuffer and the PCI device as kernel objects (tokens) */
    u64  pipe_fb_id, pipe_pci_id;           /* ... and their registry IDs */
    struct mock_surface {
        u32  id;                            /* 0: free */
        u32  width, height, bytes_per_row, format;
        u8  *mem;
        u64  bytes;
        const void *task;                   /* the task it was made in: the one that finds it by its ID */
        int  user_refs, kernel_refs;        /* the memory goes when both are 0 */
        bool no_memory;                     /* a fault: its memory cannot be wired (its task has gone) */
        bool is_protected;
    } surfaces[16];
    u32  surface_next_id;
    int  surface_lookups, surface_misses, surface_releases, surface_frees, surface_bad_releases;
    struct {
        u64 owner;
        u64 words[ARCXE_PIPE_MESSAGE_WORDS];
    } pipe_messages[64];
    int  pipe_message_count, pipe_messages_lost;
    u64  pipe_dead_port;                    /* a fault: this owner's port takes no message (its task has died) */
    bool pipe_accel_present;                /* the accelerator service is in the registry */
    bool pipe_accel_allows;                 /* ... and its newUserClient answers type 4 (the pipe's permission) */

    /* what happened */
    bool guc_running;
    const char *guc_fail_reason;
    int  guc_boots, guc_resets, guc_requests, tlb_invalidations;
    int  asleep_accesses, bad_writes, errors_logged, checkpoints, device_lost;
    struct mock_gsc gsc;
    const void *fw2_file;           /* what xe_os_firmware2_get returns (the HuC's file), NULL: there is none */
    size_t fw2_file_size;
    int  fw2_gets;
    int  bsd_flushes_missing;       /* flushes on a decoder that were to drop its translations and left the bitstream
                                       unit's in place */
    int  power_cycles;
    void (*checkpoint_hook)(struct xe_os *os, const char *what);    /* the test's, at each checkpoint */
    u32  pte_writes;
    u32  nwrites;
    u32  write_log[MOCK_MAX_WRITE_LOG];
};

struct xe_os *mock_create(void);
bool  mock_display_read(struct xe_os *os, u32 off, u32 *v);
bool  mock_display_write(struct xe_os *os, u32 off, u32 value);
void  mock_display_reset(struct xe_os *os);
void  mock_display_plug(struct xe_os *os, int ddi, int aux_ch, const u8 *edid, u32 edid_len);
void  mock_display_plug_second(struct xe_os *os, int ddi, int aux_ch, const u8 *edid, u32 edid_len);
void  mock_display_set_vbt(struct xe_os *os, const u8 *vbt, u32 len);
void  mock_display_unplug(struct xe_os *os, unsigned int sink);
void  mock_display_replug(struct xe_os *os, unsigned int sink, int ddi, int aux_ch, const u8 *edid, u32 edid_len);
void  mock_display_pulse(struct xe_os *os, unsigned int sink, bool long_pulse);
/* An HDMI monitor as sink `sink`: on the port with that DDI index, its EDID on DDC pins `ddc_pin`, locking only to
 * TMDS sent at transmitter row `level`. */
void  mock_display_plug_hdmi(struct xe_os *os, unsigned int sink, int ddi, int ddc_pin, u8 level, const u8 *edid,
                             u32 edid_len);
/* Is an HDMI monitor getting a picture now: TMDS from a running transcoder in HDMI or DVI mode, at the clock its
 * timings say, through a port at its level, with the board's lanes? */
bool  mock_display_hdmi_signal(struct xe_os *os, unsigned int sink);
void  mock_destroy(struct xe_os *os);
void  mock_power_cycle(struct xe_os *os);               /* a system sleep: the card loses its power, and has it again */
void  mock_display_power_cycle(struct xe_os *os);       /* ... the display engine's part */
bool  mock_user_view_live(const struct xe_os *os, const void *task, u64 addr);
void  mock_set_firmware(struct xe_os *os, const void *data, size_t size);
void *mock_make_huc(u16 major, u16 minor, u16 hotfix, u16 build, size_t *size);
void  mock_set_huc(struct xe_os *os, const void *data, size_t size);
void *mock_make_firmware(u32 ucode_bytes, u32 key_bytes, u16 major, u16 minor, u16 patch, size_t *size);
void  mock_poke32(struct xe_os *os, u32 off, u32 v);
u32   mock_peek32(struct xe_os *os, u32 off);
u64   mock_peek_pte(struct xe_os *os, u64 ggtt_addr);
void  mock_poke_pte(struct xe_os *os, u64 ggtt_addr, u64 pte);
void  mock_set_hwconfig(struct xe_os *os, const u32 *table, u32 dwords);
u32   mock_expected_engine_mask(struct xe_os *os, unsigned int guc_class);
int   mock_registered_contexts(const struct xe_os *os);
u8   *mock_vram(struct xe_os *os, u64 offset);          /* video memory as the card has it, reachable or not */
u8   *mock_ccs(struct xe_os *os, u64 offset);           /* the compression metadata of video memory at offset */
bool  mock_irq_deliver(struct xe_os *os);               /* the OS calls the handler for a pending message, if any */
void  mock_irq_spurious(struct xe_os *os);              /* the handler is called with no message behind it */
int   mock_irq_idle_wait(struct xe_os *os, u32 timeout_us);  /* a thread sleeps between two calls into the core */
void  mock_irq_foreign(struct xe_os *os);               /* something that is not the GT's raises the interrupt once */
void  mock_irq_stray(struct xe_os *os, unsigned int bank, unsigned int bit, unsigned int class_, unsigned int instance,
                     u16 vec);                          /* a source the driver did not enable is pending all the same */
void  mock_irq_raise(struct xe_os *os, unsigned int src, u16 vec);     /* a source raises a vector, if it is let */
bool  mock_timer_run(struct xe_os *os);                 /* the timer's function is called, if its time has come */
void  mock_engine_reset(struct xe_os *os, unsigned int engine);    /* the GuC resets an engine, as for a hang */
extern const struct arcxe_metal_ops mock_metal_ops;     /* the registry and the timer of the Metal stage; ctx: the os */
bool  mock_metal_timer_run(struct xe_os *os, struct arcxe_metal *m, u64 now_us);    /* ... its function is called, if
                                                           it is set and its time has come */
int   mock_metal_devices(const struct xe_os *os, char *bundle, size_t bundle_len, char *cls, size_t cls_len);
                                                        /* what Metal's loader finds for a process that asks now */
extern const struct arcxe_metal_ops mock_agdc_ops;      /* the registry and the timer for the AGDC object; ctx: the os */
bool  mock_agdc_timer_run(struct xe_os *os, struct arcxe_metal *m, u64 now_us);
extern const struct arcxe_pipe_ops mock_pipe_ops;       /* IOSurface and the message port; ctx: the os */
u32   mock_surface_create(struct xe_os *os, const void *task, u32 width, u32 height, u32 bytes_per_row, u32 format);
void  mock_surface_free(struct xe_os *os, u32 id);     /* user space lets go of it */
struct mock_surface *mock_surface(struct xe_os *os, u32 id);   /* NULL once it has gone */
u64   mock_registry_id(void *ctx, u64 object);         /* the registry ID of a kernel object the model knows; ctx: the os */
/* An attribute asked of the AGDC object from user space, through the class's own user client (task_entitled:
 * the task holds one of Apple's two entitlements). 0, or an IOKit return code. */
u32   mock_agdc_user_attribute(struct xe_os *os, bool task_entitled, u32 attr, const void *in, size_t in_size, void *out,
                               size_t *out_size);
/* The presentation code's question "has this framebuffer a display pipe?", step by step as user space asks it.
 * door: the questions go through the driver's door (the test program) and not through the class's user client. */
enum mock_presentment_result {
    MOCK_PRESENTMENT_PIPE = 0,              /* yes */
    MOCK_PRESENTMENT_NO_AGDC,               /* no object of the class for a GPU: "Unable to acquire map" */
    MOCK_PRESENTMENT_AGDC_CLOSED,           /* the object lets the task not in: "Unable to open AGDC connection" */
    MOCK_PRESENTMENT_NOT_A_GPU,             /* attribute 1 does not say class 1 or 2 */
    MOCK_PRESENTMENT_NO_FB,                 /* attribute 0x980 does not list the framebuffer */
    MOCK_PRESENTMENT_NO_ACCEL,              /* no accelerator service for the device */
    MOCK_PRESENTMENT_NO_CLIENT,             /* the accelerator answers no type 4 */
    MOCK_PRESENTMENT_NO_CAPS,               /* the pipe's text lacks one of the two keys */
};
enum mock_presentment_result mock_presentment(struct xe_os *os, u64 fb_registry_id, bool door, bool task_entitled, bool is_root);
extern const u32 mock_ctx_regs[MOCK_CTX_REGS];          /* the render pipeline's context registers the model has */

#endif
