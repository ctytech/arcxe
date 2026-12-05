# How ArcXe works

> [!NOTE]
> **Who this is for:** developers of similar projects (a GPU driver for macOS, a port of a Linux DRM driver, Metal on
> top of Vulkan) and ArcXe's maintainers. It is the design, and what was read in macOS to get there, written as the
> work went: later sections build on earlier ones, and a section's account is as of the release it names. For what
> works today, see the [README](../README.md#what-works); to build, install from a checkout or change a setting, see
> [DEVELOPMENT.md](DEVELOPMENT.md); what was measured at each step is in [RECORD.md](RECORD.md).

This page covers what exists today: the two kexts, the core they are built around (up to the GPU executing a
batch, the management of video memory, the copy engine clearing and copying buffers, processes running jobs, the
card's interrupt, the register state a 3D job relies on, and the calls Mesa's Vulkan driver makes), how the core
is tested without a card, what running it on an Arc A750 showed, Mesa's Vulkan driver built for macOS on top
of it (section 6), what Khronos's conformance tests make of the two together (section 7), and the first piece of
Metal: the service Metal looks for and a Metal driver bundle that draws offscreen and into a window (section 8),
and what it would take for WindowServer itself to composite on the card, with what has been read, built and run
toward it (section 9). The stages that are not written yet are listed in [DEVELOPMENT.md](DEVELOPMENT.md), "What is left".

<details>
<summary>Dated notes of 2026-11-28 and 2026-11-18</summary>

> **2026-11-28:** the test machine is now a virtual machine with the card passed through
> ([TEST-VM.md](TEST-VM.md)), and there WindowServer composited on the card for the first time, with the display
> pipe carrying its frames to the screen (one boot, the login window). What changed for it (ArcXe 0.15.0, ArcXeFB
> 0.3.0, two methods in the Metal driver) is in section 3 and in section 9, "In the virtual machine: the first
> composited frames".
>
> **Current development state, 2026-11-18:** read HANDOFF.md first. The 0.13.1 code has proven a
> one-shot WindowServer Metal device and has an unfinished boot-time framebuffer pipe; the desktop is not yet
> accelerated. IOPresentment acquisition and service withdrawal currently fail in ways recorded there. This page
> remains the detailed historical record through 0.10.0; its older statements that WindowServer has never had a
> device are superseded by the handoff. (Corrected 2026-12-04: the handoff, HANDOFF.md, is no longer in this
> repository; it is kept on the development machine.)

</details>

## Contents

| § | Section | What is in it |
|---|---|---|
| 1 | [The same approach as the NVIDIA driver, and where it differs](#1-the-same-approach-as-the-nvidia-driver-and-where-it-differs) | What ArcXe takes from nullmoth's NVIDIA driver for macOS (the vendor's driver logic over a replaced OS layer, a framebuffer of its own, Metal through a driver bundle) and where it goes another way |
| 2 | [ArcXe.kext](#2-arcxekext) | The kernel extension: its files, [the bring-up sequence](#the-sequence-xe_device_probe), levels 3 to 9 (GuC submission, memory, the copy engine, clients, interrupts, the register state of a 3D job, the calls Mesa makes), the firmware's picture, the trace, [sleep and wake](#system-sleep-and-wake-arcxe-0240-arcxefb-0100), [the video engines](#the-video-engines-arcxe-0270) |
| 3 | [ArcXeFB.kext](#3-arcxefbkext-class-arcxeintelframebuffer-020-to-030) | The IOFramebuffer on a picture the firmware, or an emulated adapter, lit |
| 3a | [Mode setting](#3a-mode-setting-arcxe-0170-0180-the-cards-own-output-lit-by-the-driver) | The card's own outputs lit by the driver: DisplayPort, the firmware's picture taken over, modes for macOS, more heads, HDMI, hot-plug |
| 4 | [Testing without a card](#4-testing-without-a-card) | The register-level model of a DG2 (`tests/host/`) that the kext's core runs on, and what it holds the core to |
| 5 | [Building and installing](#5-building-and-installing) | How the kexts are compiled and linked, and how they are installed |
| 6 | [Mesa's Vulkan driver on ArcXe](#6-mesas-vulkan-driver-on-arcxe) | Mesa's Intel Vulkan driver (ANV) built for macOS: what is built, what is changed in Mesa, the test program, the card |
| 7 | [Khronos's conformance tests on the card](#7-khronoss-conformance-tests-on-the-card) | dEQP-VK without a Vulkan loader: how a run is made, what is run, [the result](#the-result), and what did not pass and whose it is |
| 8 | [Metal: the accelerator service and the driver bundle](#8-metal-the-accelerator-service-and-the-driver-bundle) | [How Metal finds and loads a driver](#how-metal-finds-and-loads-a-driver), the service, the bundle, shaders and the translator, what the device says of itself, drawables and a window, and programs on the card: Chrome, every program, a game through Vulkan, WebKit |
| 9 | [WindowServer on the card](#9-windowserver-on-the-card-what-it-would-take) | Where WindowServer decides how to composite, what it and Core Animation ask of a device, the cost of a frame, the route to the screen, frames shown where they were drawn, [the security question](#the-security-question), and the dated record of the first composited frames |
| 10 | [What a draw and a call cost](#10-what-a-draw-and-a-call-cost-0260) | The benchmark, where the time of a draw, a buffer and a frame went, what was changed for it in the Metal driver and in the kext, and what still separates the driver from Linux's |

### Reading paths

| To find out | Read |
|---|---|
| How a Linux DRM driver's logic runs inside an IOKit kext | §1, then §2: [the sequence](#the-sequence-xe_device_probe) and the levels after it |
| How to test a kernel driver without the hardware | §4 |
| How a card's video decoders and encoders are brought up, and what a Vulkan Video client found | §2 [The video engines](#the-video-engines-arcxe-0270) |
| How the display engine is driven: mode setting, HDMI, hot-plug, sleep | §3, §3a, §2 [System sleep and wake](#system-sleep-and-wake-arcxe-0240-arcxefb-0100) |
| How Mesa's Vulkan driver runs on macOS without DRM, and how far | §6, §7 |
| How Metal.framework finds a third-party driver, and loads it | §8 [How Metal finds and loads a driver](#how-metal-finds-and-loads-a-driver), [Who else is told](#who-else-is-told) |
| What a Metal driver on top of Vulkan has to do | §8 [Shaders](#shaders), [A function's arguments](#a-functions-arguments), [What the device says of itself](#what-the-device-says-of-itself), [Argument buffers](#argument-buffers) |
| What other people's programs ask of a new Metal device | §8 [A browser's GPU process on the card](#a-browsers-gpu-process-on-the-card), [Every program on the card](#every-program-on-the-card), [A game through Vulkan](#a-game-through-vulkan), [WebKit's GPU process](#webkits-gpu-process) |
| How WindowServer comes to composite on a third-party GPU | §9 [Where it is decided](#where-it-is-decided-and-what-would-have-to-be-true), [What WindowServer and Core Animation ask of a device](#what-windowserver-and-core-animation-ask-of-a-device), [The route to the screen](#the-route-to-the-screen), [Frames shown where they were drawn](#frames-shown-where-they-were-drawn) |
| What it costs in security | §9 [The security question](#the-security-question) |

## 1. The same approach as the NVIDIA driver, and where it differs

[nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver) runs NVIDIA's open kernel modules
under macOS by replacing their OS layer, publishes the display through its own IOFramebuffer, and renders through a
Metal driver bundle on Mesa's Vulkan driver. ArcXe keeps that shape:

| NVIDIA driver | ArcXe | State |
|---|---|---|
| `NVRM.kext`: NVIDIA's resource manager over `os-xnu*.cpp` | `ArcXe.kext`: Linux `xe`'s logic over `os/xe_os.h` | bring-up up to the GPU executing a batch, memory management, clearing and copying with the copy engine, jobs from processes, interrupts, and workarounds, MOCS and frequency control, working on an A750 |
| GSP firmware from `/Library/NullMoth/nvfw`, fetched at install | GuC firmware from `/Library/ArcXe/firmware`, fetched at install | done |
| `NVRMFB.kext` (and `NMGopFB` for firmware-lit panels) | `ArcXeFB.kext` | firmware-lit display only; written, never run on a card |
| NVK (`nvk/nvk-macos.patch` on Mesa `90a959eb`) | ANV (`anv/anv-macos.patch` on the same Mesa) | builds, and draws and computes on an A750, headless (section 6); a subset of the Vulkan conformance tests passes on it (section 7) |
| `NVAccel.kext` (an IOAcceleratorFamily2 accelerator WindowServer composites through) | an `IOAccelerator` service of `ArcXe.kext` with the Metal bundle's name, published on request (section 8) | enough for Metal to load the bundle; nothing WindowServer could composite through |
| `NVMTLDriver.bundle` (on `MTLIOAccelDevice`), translator | `ArcXeMTLDriver.bundle` (on `_MTLDevice`, written for this project), the reference's translator as a library of its own | a Metal program draws a triangle offscreen on an A750 (section 8) |
| `-nvoff`, boot guard counter in NVRAM | `-arcxeoff`, boot guard read from the trace file | done |
| `debug.*` sysctls for run-time control | `debug.arcxe_run`, `/Library/ArcXe/config` | done |
| kexts in `/Library/Extensions`, Auxiliary Kernel Collection rebuilt by `install.sh` | the same | done |

One difference is forced. NVIDIA's modules were written to be portable: they compile unmodified against a new OS
layer. Linux's `xe` is written against the whole Linux kernel (DRM, TTM, dma-fence, work queues), so compiling it
unmodified needs a Linux-kernel emulation layer of the size FreeBSD's `drm-kmod` carries. ArcXe instead **ports**
the `xe` logic file by file into plain C, and takes only the definitions verbatim: `vendor/linux/` holds Intel's
register and GuC-interface headers from Linux v6.12 unchanged, with a five-file shim (`kexts/ArcXe/compat/linux/`)
for the types and bit macros they use. Every ported file names the `xe` functions it follows, so it can be diffed
against Linux when Linux changes.

## 2. ArcXe.kext

```
ArcXe.cpp        IOService on the card's IOPCIDevice (its own match category, so the display driver sits beside it):
                 boot-args, config file, boot guard, the run thread, the sysctl that starts a run, the registry report,
                 the lock around the core
os-xnu.cpp       os/xe_os.h on XNU: MMIO, PCI config, IOBufferMemoryDescriptor pages, kernel memory, windows onto
                 BAR 2, firmware files and the trace via the vnode KPI, PCI snapshots, the card's interrupt (MSI)
arcxe_guard.h    trace format, boot guard and config parsing, in plain C so the host tests run them
arcxe_bridge.h   the seam: the core is C (Linux's headers are not valid C++), the IOKit side is C++
core/            xe_device.c  the sequence        xe_force_wake.c  GT power wells
                 xe_pcode.c   power controller    xe_vram.c        video memory layout
                 xe_ggtt.c    global GTT          xe_display_ro.c  firmware display state (read only)
                 xe_uc_fw.c   firmware image      xe_wopcm.c       GuC's protected memory
                 xe_guc.c     upload, authentication, parameters, register-channel messages, hwconfig
                 xe_guc_ads.c the GuC's start-up data, minimal and full
   level 3:      xe_gt.c      the stages          xe_uc.c          the second GuC load
                 xe_gt_topology.c  DSS fuses      xe_gt_mcr.c      steering of replicated registers
                 xe_pat.c     PAT                 xe_reg_sr.c      per-engine register lists
                 xe_hw_engine.c  engines from the fuses, the render engine's set-up
                 xe_guc_ct.c  buffer-based message channel         xe_gt_tlb_invalidation.c
                 xe_guc_submit.c  register / schedule / deregister a context
                 xe_exec_queue.c  xe_lrc.c  context image and ring  xe_ring_ops.c  a job's commands
   level 4:      xe_ttm_vram_mgr.c  who has which part of video memory
                 xe_bo.c      buffer objects, in system or video memory
                 xe_pt.c      page tables: entries of every size, bind and unbind walks
                 xe_vm.c      address spaces: mappings, when the card must forget translations
                 xe_gt_tlb_invalidation.c  (range invalidation)      xe_gt.c  (the memory self-test)
   level 5:      xe_guc_id_mgr.c  which context IDs are in use      xe_guc_submit.c  (many contexts, found by ID)
                 xe_hw_engine.c  (the copy engine)   xe_lrc.c  (its context image)   xe_ring_ops.c  (its jobs)
                 xe_migrate.c  the copy engine's own context: clear a buffer, copy one to another
                 xe_bo.c      (a buffer for a process is cleared)    xe_gt.c  (the copy engine's tests)
   level 6:      xe_gt.c      (default context images)   xe_lrc.c  (a context starts from one)
                 xe_guc_ads.c (the GuC's golden contexts)
                 xe_file.c    clients, their handles, the table of calls, buffers, views in the process
                 xe_query.c   device queries       xe_vm.c  (create, destroy, bind as a client asks for them)
                 xe_exec.c    a client's contexts and jobs          xe_sync.c  fences and sync objects
                 xe_client_test.c  the client test the driver runs on itself
   level 7:      xe_irq.c     the interrupt registers, the top-level handler, what a sleeping wait does
                 xe_guc.c  xe_guc_ct.c  (the GuC's interrupt; a wait that sleeps)
                 xe_hw_engine.c  xe_exec.c  (an engine's user interrupt finishes the clients' jobs)
                 xe_irq_test.c  the level's self-test          xe_client_test.c  (its last stage)
   level 8:      xe_rtp.c     Linux's rule tables: which entry applies to this card, engine, stepping
                 xe_step.c    the stepping, from the PCI revision
                 xe_wa.c  xe_tuning.c  xe_reg_whitelist.c  the tables: workarounds, tunings, whitelists
                 xe_reg_sr.c  (a list read back; whitelist slots)   xe_force_wake.c  (the media engines' wells)
                 xe_mocs.c    the MOCS table       xe_guc_pc.c  the GuC's frequency control (SLPC)
                 xe_lrc.c  xe_gt.c  (the workaround batch; default images recorded again)
                 xe_guc_ads.c (whitelist slots and MOCS registers on the GuC's list, and which copy of a
                 replicated register)   xe_gt_mcr.c  (the copy somebody without a steering register is to use)
                 xe_exec.c  xe_guc_submit.c  (the timer for jobs that never end)
                 xe_state_test.c  the level's self-test
   level 9:      xe_sync.c    (timelines: points, waits, signal, query, transfer; in exec and in bind)
                 xe_vm.c  xe_pt.c  (a map replaces what is there; any range can be unmapped: mappings and
                 page-table entries are parted)   xe_bo.c  (a process's own pages as a buffer: user pointers)
                 xe_exec.c    (bind queues)        xe_query.c  (an engine's timestamp with the CPU's clock)
                 xe_file.c    (DRM's version and capability calls)
                 xe_guc_pc.c  (RC6 goes back as it was found)   xe_state_test.c  (a whitelist entry of the test's own)
arcxe_uapi.h     what a process says to the driver: Linux's xe_drm.h, and ArcXe's three own calls
ArcXe.cpp        (ArcXeUserClient: one per connection; the lock around the core; who may open)
```

### The sequence (`xe_device_probe`)

It is the order of Linux's `xe_device_probe_early` / `xe_device_probe` / `xe_gt_init_hwconfig` / `xe_gt_init`. Each
stage either completes or stops the bring-up; the last completed stage and the failing one are published. The
number is what `stop-after=` takes.

| # | Stage | What happens | Level |
|---|---|---|---|
| 1 | `identify` | PCI ID is one of the DG2 IDs in Linux's `xe_pciids.h` | 1 |
| 2 | `registers` | BAR 0 is 16 MiB and answers | 1 |
| 3 | `pcode-ready` | the card's power controller reports its own start-up complete (mailbox `0x7E`) | 1 |
| 4 | `vram-trained` | `GU_CNTL` says the firmware trained video memory | 1 |
| 5 | `forcewake` | the GT well acknowledges a wake request | 1 |
| 6 | `vram-layout` | size, usable size (up to the flat-CCS area), stolen region, how much BAR 2 reaches | 1 |
| 7 | `ggtt` | size of the global GTT from the GMCH control word; entries are at BAR 0 + 8 MiB | 1 |
| 8 | `display-readout` | per pipe: mode, primary plane, the GTT entry behind it, where that is in video memory | 1 |
| 9 | `guc-firmware` | `i915/dg2_guc_70.bin` read, CSS header parsed, version ≥ 70.29.2 | 2 |
| 10 | `wopcm` | buffers allocated and mapped; WOPCM partitioned and locked (or found locked) | 2 |
| 11 | `guc-running` | GuC reset, minimal ADS, parameters, signature, DMA of the image, wait for `READY` | 2 |
| 12 | `guc-hwconfig` | `GET_HWCONFIG` over the scratch-register channel; the table arrives in host memory | 2 |
| 13 | `gt-init` | PAT programmed; DSS fuses read and register steering chosen; the engine list from the fuses | 3 |
| 14 | `guc-submission` | GuC reset and started again with the full ADS and the platform's workaround flags | 3 |
| 15 | `guc-ct` | both rings of the buffer channel registered and enabled; one request sent, its reply received | 3 |
| 16 | `engine-rcs0` | render engine: register list applied, status page, execlist mode, ring running | 3 |
| 17 | `context` | page tables written into video memory; batch, target page, context image and ring in host memory | 3 |
| 18 | `first-batch` | context registered with the GuC and scheduled; the batch's write and the job's end marker appear in host memory; the context is taken back | 3 |
| 19 | `memory-objects` | buffers created in video memory (reachable through BAR 2, and not) and in system memory; three qwords of each reachable one written and read back through BAR 2 | 4 |
| 20 | `memory-bind` | an address space with scratch; the buffers mapped with 4 KiB, 64 KiB and 2 MiB entries, each mapping announced to the GuC; the tables checked as written; a context on it | 4 |
| 21 | `memory-batch` | a batch in video memory stores into every buffer and copies what the CPU cannot see into system memory; ten values checked | 4 |
| 22 | `memory-scratch` | a batch writes and reads two unmapped addresses: the reads must give zero | 4 |
| 23 | `memory-rebind` | a batch stores, waits for the CPU, and stores again; meanwhile its target's mapping is replaced. The second store must land in the new buffer | 4 |
| 24 | `engine-bcs0` | copy engine: register list applied, status page, execlist mode, ring running | 5 |
| 25 | `copy-batch` | two contexts registered with the GuC at once, one on the render engine and one on the copy engine, both in the global GTT; each runs a batch that stores a value into a host page; both are taken back | 5 |
| 26 | `migrate-init` | the copy engine's own context: its address space written into video memory, a batch pool, a kernel queue; its first job writes a page-table entry with a command and stores a value through it | 5 |
| 27 | `migrate-clear` | the render engine writes samples all over a buffer in video memory the CPU cannot reach and reads them back; the copy engine clears the buffer; the render engine reads the samples again: all zero | 5 |
| 28 | `migrate-copy` | system memory filled by the CPU is copied into video memory and from there into other system memory: every dword as it was, and samples of the copy in video memory read by the render engine | 5 |
| 29 | `migrate-fresh` | that buffer in video memory is freed and a buffer for a process is created in its place: every dword of it and its samples read as zero | 5 |
| 30 | `default-lrc` | on the render and on the copy engine: a context runs with the engine's context registers, a second one takes the engine, the first runs again; its image, as the hardware saved it, becomes the class's default and goes into the GuC's golden contexts | 6 |
| 31 | `client-open` | two clients opened inside the driver; every device query asked through the client call and compared with what the driver knows | 6 |
| 32 | `client-exec` | client A: buffers by handle (one beyond BAR 2), an address space, three mappings in one bind call, a context, two jobs with sync objects, the second made to wait for the first | 6 |
| 33 | `client-isolation` | client B, with its own address space and context, reads the address of A's buffer and the register A's context loaded and must find neither; A runs again and must find both | 6 |
| 34 | `client-close` | both clients closed without having destroyed anything: contexts, buffers, page tables, video memory and GuC IDs must be as before. The device then serves processes (at level 7: after stage 38) | 6 |
| 35 | `irq-install` | every interrupt source of the GT masked, the card's interrupt (MSI) taken from macOS, the master enabled; the line is watched for 20 ms and must stay quiet | 7 |
| 36 | `irq-guc` | the GuC's interrupt unmasked; a request whose completion the GuC reports with a message, the wait for it asleep: the interrupt must end it | 7 |
| 37 | `irq-engine` | the user interrupts of the render and the copy engine unmasked; two contexts, four jobs each, every wait asleep; from the second job on only the engine's interrupt can end the wait | 7 |
| 38 | `irq-client` | a client inside the driver: a wait on a sync object, and an exec that has to wait for a job on the engine, both asleep until the interrupt; the client is closed and everything must be back. The device then serves processes (at level 8: after stage 45) | 7 |
| 39 | `wa-gt` | every power well of the card woken, the media engines' too; the GT's workarounds and tunings written (13 registers on an A750, and one of the card's own); each read back | 8 |
| 40 | `wa-engine` | the workarounds of the render and of the copy engine, written when the engines were set up, read back | 8 |
| 41 | `wa-whitelist` | the two engines' whitelist slots emptied; a client's batches, which are not privileged, store three listed registers; the lists written into the twelve slots of each engine and read back; the batches run again: what the card refused before, it must give now | 8 |
| 42 | `wa-context` | the context workarounds and tunings join the engines' context registers; the default context images are recorded again, from a workaround batch; one context changes every register the image holds, and a new one must read each as recorded; a client's batch stores those it is given, and the client's context, as the hardware saved it, must hold them all | 8 |
| 43 | `mocs` | the MOCS table programmed (32 registers), read back | 8 |
| 44 | `guc-pc` | the GuC's frequency control started; its limits read and brought inside the card's range; the frequency read with the GT idle and with a job on the render engine | 8 |
| 45 | `job-timer` | a client's job that never ends, and nobody waits: the timer takes its context away; the GuC resets the engine; a job on a new context runs; the engine's workarounds, whitelist slots and the MOCS table are read once more. The device then serves processes | 8 |

Stage 12 is the proof for level 2: the GuC, running authenticated firmware, wrote through a global GTT mapping
this driver created into pages this driver allocated. Registers, force wake, the GTT, DMA addresses and the
firmware interface all have to be right for that to happen. Stage 18 is the proof for level 3, stage 23 for
level 4, stage 29 for level 5, stage 34 for level 6, stage 38 for level 7 and stage 45 for level 8, all described
next.

### Level 3: from a running GuC to an executed batch

**The second load.** As in Linux, the GuC that answered the hwconfig request is reset and started again
(`xe_uc_init_post_hwconfig`, `xe_uc_init_hw`), now with the full ADS: which engines exist (the platform's list minus
what the media and DSS fuses remove; an A750 has rcs0, bcs0, two decoders, two enhancers and four compute engines),
the logical-to-physical instance table, for every engine the registers the GuC must save and restore around an
engine reset (the engine's workaround, tuning and default-state registers plus its mode, status-page and
interrupt-mask registers), and where the golden context of each class will be. The parameters carry the workaround
flags Linux resolves for a DG2 from `xe_wa_oob.rules` and announce SLPC. Before it, PAT is programmed and the
steering for replicated (MCR) registers is chosen from the fuses, because the render engine's register list
contains such registers and a read of one that is steered at a fused-off DSS returns zero.

**The buffer channel.** One 136 KiB blob in the global GTT: two descriptors, a 4 KiB host-to-GuC ring and a 128 KiB
GuC-to-host ring. They are registered over the register channel (`SELF_CFG` keys, then `CONTROL_CTB`), after which
every message goes through them. The sender of each ring owns its tail, the receiver its head; a message that will
be answered by an event has room set aside for the answer in the other ring when it is sent. `xe_guc_ct_receive`
is the one receive path (Linux's `receive_g2h`): the waits poll it, and from level 7 on the interrupt handler
calls the same function. The stage's proof is a GuC TLB invalidation: a request out, its completion event back.

**The engine.** `xe_hw_engine_enable_ring` for rcs0: no interrupt in the status page mask, a status page, execlist
mode, ring not stopped. The engine's register list is applied first. Both the GT and the render power well are held
for this and for everything after it.

**The context.** An exec queue of one context on rcs0: a 16 KiB ring, the per-process status page and the 14-page
context image, in host memory mapped in the global GTT. The image is Linux's "empty" one (register offsets from
`dg2_rcs_offsets`, restore of engine state inhibited), which is what Linux uses for the first context on an engine.
The context has its own 48-bit address space (level 4's code, below), with the batch and the page it writes to
mapped as 4 KiB pages of host memory: a root table and one table per level under it.

**Page tables live in video memory.** A page-directory entry has no bit that says where the next table is; on a
discrete card the hardware takes the address as one in video memory (only the last level's entries can name system
memory). So the four tables are in video memory, in the part BAR 2 reaches, written through an uncached mapping.
This is the one place level 3 writes video memory, and the driver's first use of BAR 2.

**The batch.** The ring gets the job Linux's render engine gets (`__emit_job_gen12_render_compute`): flush and
invalidate, "job started" marker, jump to the batch through the context's page tables, flush, "job finished"
marker. The batch is one `MI_STORE_DATA_IMM` of a per-run value into the target page. The context is registered
with the GuC, given its scheduling policy and enabled; the driver then polls the channel and the two places the GPU
writes. Success is all three of: the value in the target page (the engine walked the page tables into host
memory), the job's end marker in the status page, and the GuC's confirmation event.

**Giving it back.** The context is then taken away from the GuC (scheduling off, which the GuC confirms once the
context is off the engine, then deregistered) and only after both confirmations is its memory freed. If the GuC
does not confirm, in a failed run or at removal, the GT is reset (`GDRST` full, Linux's `do_gt_reset`; the display
is not part of the GT) so that nothing on the card still refers to memory that goes back to macOS. At removal the
GuC is stopped before the engine loses its status page.

What is deliberately not there yet is listed in DEVELOPMENT.md; within these stages the differences from Linux are:
no interrupt is enabled before level 7 (the channel is polled, as Linux does without MSI), SLPC is announced but
only started at level 8 and
golden contexts are not recorded (both are the state Linux itself runs its first jobs in), the GT-wide workaround
and MOCS tables are only programmed at level 8, and the context's memory is host memory rather than video memory.

### Level 4: memory

Everything a rendering process will need from the driver before it can submit anything: memory for its buffers, an
address space of its own, and a way to change what is mapped in it while its contexts run.

**Who has which part of video memory** (`xe_ttm_vram_mgr.c`). The manager hands out the usable part of video
memory (8128 MiB on the A750). On a card whose BAR 2 is smaller than its memory (256 MiB here: Resizable BAR is
off) only the bottom is reachable by the CPU, so, as Linux does, a buffer the CPU must reach is placed there and
everything else is placed from the top down, which leaves the reachable part for last. Two things differ from
Linux. Its manager is a buddy allocator that may hand a buffer out in pieces; this one keeps a sorted list of free
ranges and every allocation is one piece, aligned to 2 MiB or 1 GiB once it is that large, so a buffer can always
be mapped with the largest entries its size allows. And the range the firmware's picture is in (the plane, rounded
up, plus 16 MiB) is never handed out, and a free of it is refused: Linux takes that framebuffer over as a buffer of
its own, this driver leaves it to macOS.

**Buffer objects** (`xe_bo.c`). A buffer is system memory (wired pages, as before) or video memory (whole 64 KiB
units: the card's rule, below), counted by reference; a mapping in an address space holds one. A buffer in the
reachable part can be given a CPU view, a window through BAR 2. There is no moving a buffer once made, and a new
buffer is not cleared: Linux does both with the copy engine (`xe_migrate`), which is the next piece of work.

**Address spaces** (`xe_vm.c`, `xe_pt.c`). Four levels of tables for 48 bits of address; tables are created when a
mapping needs them and freed when the last entry in them goes. A table is a page of video memory, handed out from
2 MiB chunks of the reachable part that are each mapped once. What an entry may be is the card's rule, and it is
the reason this code is more than a loop:

- system memory: a 4 KiB entry per page. Where sixteen pages in a row happen to be one aligned 64 KiB piece, the
  entries carry a hint (`XE_PTE_PS64`); where 2 MiB or 1 GiB is one aligned piece, a single entry one or two
  levels up maps it;
- video memory: never a lone 4 KiB entry (DG2 is `XE_VRAM_FLAGS_NEED64K` in Linux). Either an entry one or two
  levels up maps 2 MiB or 1 GiB, or all sixteen entries of a 64 KiB unit carry the hint. Hence 64 KiB as the unit
  of a buffer's size, place and address;
- nothing: with "scratch" (which Mesa asks for) an unmapped address is not a fault: empty entries are null entries
  (`XE_PTE_NULL`), as large as their level allows, and the root's empty entries point at one table of null 1 GiB
  entries. Reads give zero, writes are dropped. Without scratch an empty entry is zero and an access faults.

A bind writes entries as it walks; if it fails half way (no memory for a table) what it wrote is unbound again. A
new mapping may not overlap an existing one, and a mapping is removed whole.

**Forgetting.** An engine caches the translations it has used. Removing a mapping therefore has three steps, in
this order: empty the entries; ask the GuC to invalidate that range of addresses on every engine
(`XE_GUC_TLB_INVAL_PAGE_SELECTIVE`, with the range rounded the way the hardware wants: a power of two, a start that
is a multiple of it, nothing between 2 and 16 MiB) and wait for its acknowledgement; only then free the tables that
became empty and let go of the buffer. If the acknowledgement does not come, neither the tables nor the buffer are
freed until the address space itself goes, because the card may still be using them. In an address space with
scratch a new mapping is announced the same way, since an engine may have cached that nothing was there.
(Since 0.26.0 only the driver's own mappings are: a process's new mapping is for the jobs it hands over next, every
job drops what its engine cached before its batch starts, and Linux leaves such a mapping to that too. A mapping
that replaces another still takes the old one out as above. See [section 10](#10-what-a-draw-and-a-call-cost-0260).)

**Reading a table** (0.26.0). The tables are in video memory, which the driver reaches through BAR 2, uncached: a
read from there is a trip to the card and back. Each table therefore has a copy of its 512 entries in the driver's
own memory; every write goes to both, and what the driver reads is the copy. The card itself is read only where
the question is whether video memory took a write: twice when a table is made, once for each new table's entry in
its parent, once for the first entry a mapping writes.

**The self-test** has no counterpart in Linux's driver (its tests of these things are in IGT). Seven buffers: the
batch, two of 64 KiB and one of 2 MiB that the CPU can reach, 2 MiB + 128 KiB that it cannot (one 2 MiB entry and
two 64 KiB units, at the top of video memory), 16 KiB of system memory, and a page the batch and the CPU use to
take turns. The batch stores a different value at the start and end of each buffer and has the GPU copy what the
CPU cannot see into system memory, where each lands in a different page; the CPU then reads every value, through
BAR 2 or from system memory. The second batch stores to and reads from two unmapped addresses, one inside a table
that maps other things and one with no table near it.

The third batch is the one that tests invalidation. It stores through an address, writes "waiting" into the shared
page, and waits there (`MI_SEMAPHORE_WAIT`, polling) until the CPU writes "go on"; then it stores through the same
address again. While it waits, on the engine, with the translation it just used still cached, the driver unmaps
the buffer at that address and maps another one there, and maps the first buffer at an address the batch had read
as unmapped. The first value must be in the old buffer and nowhere else, the second in the new one. Without the
invalidation the second store goes to the old buffer: that is not an assumption, it is what the A750 does when the
driver is told to skip the invalidation (`mem-no-inval=1`).

Differences from Linux in these stages: operations are carried out and waited for where Linux queues them and
signals a fence; mappings are a sorted list where Linux has an interval tree, and cannot be split; there is no
"compact" layout of a lowest-level table (it is only needed when a buffer is in pieces, which it never is here);
and nothing is evicted, since nothing can yet be moved.

### Level 5: the copy engine

A process's buffer must not show it what the last owner of that memory left there, and on a card whose BAR 2 is
smaller than its video memory the CPU cannot clear most buffers itself. Linux clears and moves buffers with the
copy engine, through one kernel context made for the purpose (`xe_migrate.c`). Level 5 is that context and what it
needs first: more than one context at a time, and the copy engine set up.

**More than one context.** Until here the driver knew exactly one context, with GuC ID 0. Now a context (an exec
queue) and an address space are objects of their own. A queue gets its ID when it is made, the lowest free one
(`xe_guc_id_mgr.c`, a bitmap over the 65535 IDs the firmware takes), and the GuC's reports (scheduling on or off,
deregistered, reset, memory fault) are matched to their queue through a table from ID to queue; Linux uses an
xarray, here it is a table in leaves of 256 that exist only while they hold something. A report about an ID that
names no registered context is refused and logged. When the GT has to be reset because the GuC does not release
one context, every other context is off the card as well, and the driver's records say so.

**The copy engine** (bcs0) is set up exactly as the render engine was: its register list (one register, the cache
setting for its command streamer), a status page, execlist mode, ring running. What differs is in three places:

- its context image is two pages, with Linux's `gen12_xcs_offsets` layout (thirteen registers where the render
  engine's has fifteen; Linux gives a DG2's copy engine this older list, and its video and compute engines a
  newer one);
- it has no 3D pipeline, so a job in its ring flushes with `MI_FLUSH_DW` where the render engine uses
  `PIPE_CONTROL` (Linux's `__emit_job_gen12_simple`), and the "job finished" marker is that command's store;
- one register, `BLIT_CCTL` (the cache setting of blits whose command has no field for it, which on a DG2 is the
  copy command), is part of a context rather than of the engine. Linux loads such registers once per engine class
  with a batch and records the resulting context image as the default every later context starts from. This driver
  records no default images yet, so every context on the copy engine loads the list itself, with the same
  command, in its ring ahead of its first job; from then on the engine saves it with the context.

Stage 25 is the first use of both: two contexts registered at once (IDs 0 and 1), each stores a value into a host
page through the global GTT, the way Linux runs its own first jobs on every engine.

**The copy engine's own context** has an address space built by hand, as in Linux, in one buffer of 32 pages of
video memory:

```
[0, 128 KiB)            the 32 pages themselves, mapped with two 64 KiB entries (the "compact" table layout)
(n + 1) x 2 MiB         what slot n maps: 27 lowest-level tables whose entries the engine writes with commands
255 GiB                 1 GiB that maps nothing and reads as zero
256 GiB + x             byte x of video memory: all of it, by 1 GiB entries, the last GiB by 2 MiB entries
```

Video memory that is one piece (here it always is) is reached through that last "identity" map, with no table to
write. System memory has no such map: for every pass, the batch first stores the entries for up to 8 MiB of pages
into the slots (they are ordinary memory in this address space, which is what the first 128 KiB are for), and then
uses the addresses those slots stand for. A job is therefore two batches with a flush between them that makes the
engine forget its translations (`emit_migration_job_gen12`). The batches themselves are in video memory, found
through the identity map.

- `xe_migrate_clear`: `XY_FAST_COLOR_BLT`, the buffer as a picture of 32-bit pixels 4 KiB wide, colour zero;
- `xe_migrate_copy`: `XY_FAST_COPY_BLT`, between any two buffers of the same size, system or video memory;
- the compression metadata. Every 256 bytes of video memory have a byte of metadata ("flat CCS") in an area at the
  end of video memory the driver cannot map; whoever gets a buffer must not inherit the last owner's. It is
  cleared with every clear and whenever something other than video memory is copied over video memory, and copied
  along when video memory is copied to video memory, with `XY_CTRL_SURF_COPY_BLT` (the zeroes come from the
  1 GiB of nothing at 255 GiB). Because 4 KiB of metadata stand for 1 MiB, video memory is blitted in whole MiB
  until less than one is left.

At most 8 MiB move per job. Linux queues the jobs and returns a fence; this driver submits each and waits for it,
so one batch is in use at a time and the batch pool needs no allocator. If a job does not complete, nothing more
is run in the context: what it holds is unknown.

**A buffer for a process is cleared** (`xe_bo.c`). Linux's rule is kept: a buffer made for a process
(`XE_BO_FLAG_USER`; Linux: `ttm_bo_type_device`) in video memory is cleared, contents and metadata, before
`xe_bo_create` returns it, and cannot be created while the copy engine's context does not exist or has failed. A
buffer the driver makes for itself (page tables, batch pools, the self-tests' buffers) is not cleared and holds
whatever was there; the driver writes what it needs. System memory comes zeroed from macOS.

**The tests** (stages 26 to 29) have no counterpart in Linux's driver. The first job of the context has no blit
in it: a page-table entry written by the engine, then a store through it, so that a card that fails at the next
stage says whether the address space or the blit is at fault. Then, with a render-engine context of the tests'
own that maps the same buffers through ordinary page tables:

- the render engine stores a different value at three places in every 64 KiB of a buffer the CPU cannot reach (the
  first and last dword, and one between) and reads them back; the copy engine clears the buffer; the render
  engine reads the same places: zero;
- system memory the CPU filled (no dword of it zero) is copied into video memory, the render engine reads its
  sample places there, and it is copied back into other system memory, which the CPU compares dword by dword;
- that buffer in video memory is freed and one for a process is created, which the allocator puts in the same
  place; the render engine reads its samples and the copy engine copies all of it into system memory: zero
  everywhere.

The samples through a second engine's own page tables are not decoration. A copy that puts the data in the wrong
place and fetches it back from the same wrong place, or one that reverses bytes both ways, survives a round trip;
it does not survive being read where it should be. And the last stage has a control: with `mig-no-clear=1` the
new buffer is handed out as it is, and the stage must fail, finding the previous buffer's data in it.

Differences from Linux in these stages, besides waiting where Linux queues: a buffer has one place, so clear and
copy take buffers where Linux takes a buffer and its old and new place (and its copy is mostly used to move one
buffer, saving or restoring its metadata in pages kept for that, which no buffer here has because nothing is
evicted); the tables are zeroed when made; page-table updates of other address spaces through this context are
not ported (the CPU writes them); and the MOCS tables the blits' cache settings index are still not programmed.

### Level 6: clients

Up to level 5 every context was the driver's own. Level 6 lets processes have them, which takes two things.

**Default context images** (`xe_gt_record_default_lrcs`, stage 30). Until now a context started from the "empty"
image: only the register offsets filled in, and a flag telling the hardware not to restore the engine state, so
the context began with whatever the context before it had left in the engine. That is how Linux starts the first
context of each engine class, and only that one. For each of the two engines the driver runs a context with the
engine's context registers (the same register list the earlier levels load in a context's first job), has a second
context take the engine so that the hardware saves the first, runs the first again so that what is recorded has
been both saved and restored, and copies its image. Linux copies the image as soon as that third job has
finished. Here it is first checked that the hardware has written the image since (the saved ring head must be
where the ring ends); if not, the second context takes the engine once more. The image must begin with a register
load, or nothing is built on it. From then on `xe_lrc_init` starts a context from a copy of its class's image:
the status page zeroed, the rest copied, and its own ring registers and page-table root written over it. Linux
leaves the context control as the hardware saved it; should the saved value still say "do not restore", the new
context is given the value i915 writes. The images also go into the GuC's ADS (`guc_populate_golden_lrc`), each
class's at its own place, which is what the GuC restores an engine's state from after it had to reset the engine.
`client-empty-lrc=1` switches all of this off again, as a control.

**The calls** (`xe_file.c` and the files beside it). A client is a table of handles for each kind of object
(buffers, address spaces, exec queues, sync objects; the lowest free number is given out, as Linux's idr and
xarray do) and a list of the views it has of buffers. The calls are Linux's, with Linux's structures and its
argument checks, in the order Linux makes them, so that the same wrong call gets the same error:

| Call | What it does here | Not ported (answers `EOPNOTSUPP` unless noted) |
|---|---|---|
| `DEVICE_QUERY` | engines (the two that are set up), memory regions, config, GT list, hwconfig, topology, GuC version; from level 9 engine cycles | OA units (`EINVAL`, as an unknown query) |
| `GEM_CREATE`, `GEM_CLOSE`, `GEM_MMAP_OFFSET` | a buffer in video memory (cleared by the copy engine, data and metadata) or in system memory; with both placements, video memory first | a buffer never moves: one made without `NEEDS_VISIBLE_VRAM` may lie beyond BAR 2 and then cannot be mapped into the process (`ENXIO`) |
| `VM_CREATE`, `VM_DESTROY` | an address space, with scratch or without | long-running and fault mode; an address space cannot be destroyed before its exec queues (`EBUSY`) |
| `VM_BIND` | map, unmap, unmap-all, null mappings, read-only, a caching mode per mapping, several operations per call, sync objects; from level 9 user pointers, bind queues, a map over what is mapped, an unmap of any range | prefetch |
| `EXEC_QUEUE_CREATE`, `_DESTROY`, `_GET_PROPERTY` | one context on the render or the copy engine; priority (above normal takes privilege) and time slice; from level 9 bind queues | queues over several engines at once |
| `EXEC` | one batch; sync objects to wait for and to signal; from level 9 points of timelines | user fences |
| `SYNCOBJ_CREATE`, `_DESTROY`, `_WAIT`, `_RESET`, `_SIGNAL` | DRM's binary sync objects; from level 9 `_TIMELINE_WAIT`, `_TIMELINE_SIGNAL`, `_QUERY`, `_TRANSFER` | sync objects and sync files as file descriptors (no such call) |
| `WAIT_USER_FENCE`, `OBSERVATION` | | all of it |

(As levels 6 to 8 were built, the table's last column was longer: timelines, user pointers, bind queues, engine
cycles and partial unmaps answered `EOPNOTSUPP`, and a map over a mapping `EBUSY`. Level 9, below, is what
changed that.)

What differs from Linux underneath is that there is no scheduler in front of the GuC, and that at this level
nothing is woken by an interrupt (level 7, below, changes the waiting and nothing else). A job goes into its
context's ring and to the GuC when `EXEC` is called. It is found finished
when somebody looks: a job's fence compares its sequence number with what the context wrote into its status page.
So a call that would have to wait (a wait on a sync object; an exec whose job must wait for another, or whose
ring is full; a bind that must wait) does not sleep in the core: it answers "again", and the OS layer lets go of
its lock, pauses and makes the call again; after a tenth of a second the process is told to make it again itself
(`EAGAIN`, which libdrm's `drmIoctl` and Mesa's wrappers already do). The core is not reentrant; one lock around
it serves all clients, and it is never held across a pause. A job that never finishes is noticed the same way,
when somebody waits for it or its queue is destroyed: after `client-job-timeout-ms` its context is taken away (the
GuC is asked to; a context that cannot be preempted costs an engine reset, which is the GuC's doing), its jobs'
fences finish as failed, and the queue takes no more jobs, which `EXEC_QUEUE_GET_PROPERTY` reports as Linux's
"ban". If the GuC does not let go of a context, or refuses a request made for a client, the GT is reset and the
device is "wedged": every call but those that give things back fails until the next bring-up.

What a client cannot do to another: handles are per client; a buffer in video memory is cleared before its handle
exists; a context runs in its own address space, where only its client's buffers can be mapped; its batches are
not privileged; its registers start from the default image; a view of a buffer in a process holds the buffer, so
video memory is not handed to anybody else while a process can still see it; system memory for buffers is wired,
and all clients together get a fixed amount of it. While any client has a context the GT is kept awake (Linux
lets it sleep between jobs; `client-no-fw=1` tries that).

**The client test** (stages 31 to 34, `xe_client_test.c`) makes these calls from inside the driver, through the
same entry point a process's calls come through, before any process is let in: see the stage table. Its check
that one context does not see another's registers uses the first general-purpose register of the render engine's
command streamer, which a batch may load and store: A loads a value and reads it back, B's new context reads the
register and loads its own value, A reads it again. If the card does not let a batch load and read that register
at all, the test says so and goes on without that check.

**On macOS** (`ArcXeUserClient` in `ArcXe.cpp`, `arcxe_uapi.h`): one user client per `IOServiceOpen`. A call is
`IOConnectCallMethod` with the number of Linux's ioctl as the selector, the call's structure as structure input
and output, and one scalar coming back: 0 or the `errno` value. Since 0.25.0 the same call may also be made with
the selector 256 and the ioctl's number as the one scalar that goes in, for a sandbox that lets through the method
numbers of Apple's accelerators unreported and reports every other ([section 8](#webkits-gpu-process)); a number
that is not one byte, or none, is refused. Lists a structure points at are read from the
calling task with `copyin`, on the thread that makes the call; calls from any task other than the one that opened
the connection are refused. A process cannot `mmap` a connection, so mapping a buffer is a call of ArcXe's own:
the driver creates the mapping (the buffer's wired pages, or a piece of BAR 2, write-combined) and removes it
itself, before the buffer's memory can go to anybody else, whatever the process does with the address. Only an
administrator's process can open the device unless the config says otherwise, and a bring-up is refused while a
process has it open.

### Level 7: interrupts

Up to level 6 the driver looked: a wait for the GuC read its ring again and again, and a job was finished when
somebody compared its sequence number with the context's status page. Level 7 takes the card's interrupt, so that
both are announced and a wait sleeps. It follows Linux's `xe_irq.c` on the path a DG2 takes (`dg1_irq_handler`).

**The registers.** An engine, or the GuC, raises a 16-bit vector: bit 0 is the user interrupt that ends every job
in a ring (`MI_USER_INTERRUPT`, which the driver has emitted since level 3), bit 15 of the GuC's is "I wrote you a
message". A vector gets somewhere only if its class is enabled (`RENDER_COPY_INTR_ENABLE`, `GUC_SG_INTR_ENABLE`)
and not masked for the instance (`RCS0_RSVD_INTR_MASK`, `BCS_RSVD_INTR_MASK`, `GUC_SG_INTR_MASK`). Then the
instance's bit comes up in `GT_INTR_DW0` or `1`, that sets the GT's bit in `GFX_MSTR_IRQ`, that the tile's bit in
`DG1_MSTR_TILE_INTR`, and if bit 31 of that register is set the card sends its interrupt: one message (MSI). The
handler goes down the same way, as Linux does: master off; read and acknowledge the tile register and the graphics
master; for each bit of `GT_INTR_DW` select it, read from the identity register which engine and which vectors it
was, acknowledge that, then write the bit off; master on again. A read of `GT_INTR_DW` holds the register until it
is written, and a bit cannot be written off before its identity has been read: both orders are the hardware's, and
the model insists on them.

**Who runs what.** The core is not reentrant, and Linux's answer (a spinlock around the handler, a mutex around
the GuC's channel, a worker, an irq_work for fences) would have meant porting four kinds of context. Here there is
one rule instead, written down in `os/xe_os.h`: the OS layer calls the core's handler on a thread, never in
interrupt context, and only while no other thread is running core code: between two calls into the core, or while
the one caller that is in the core is asleep in `xe_os_irq_wait`. So the handler does Linux's three parts in one
go (`xe_irq_handler`): the registers, the GuC's messages (`xe_guc_ct_receive`, the worker's job), and the fences
of finished jobs (`xe_hw_fence_irq_run`). It never waits. And a message from the GuC is still handled at the very
points where the polling waits used to read the ring themselves, because a wait is the only place a caller lets
the handler in. Nothing of the card is touched in interrupt context at all, which is less than Linux does there.

**Waits.** `xe_guc_ct_wait` is told what its condition depends on: a message from the GuC, the end of a job, or
something no interrupt announces (a batch reaching a semaphore, the hardware saving a context image). The last
kind polls as before, at every level. The others sleep once the interrupt that announces them is unmasked, and
poll until then, so levels 3 to 6 and a run with `irq=0` take exactly the path that was proven on the card. A
sleeping wait is woken by the handler and looks at its condition again.

It also looks by itself every 10 ms (`xe_irq_clock_look`), which Linux does not: at the interrupt registers, at
the GuC's ring and at the clients' unfinished jobs. If the registers hold an interrupt of the GT's, the card
raised it and the message never came: it is handled then and counted (`polled`). If a message or a finished job
is there with nothing in the registers, nothing ever announced it (`missed`). Both counters are in the report, and
the self-test fails on either, so a lost interrupt costs 10 ms and is seen, where in Linux it costs the wait's
whole timeout.

**Clients.** A call still never sleeps in the core: one that would have to wait answers "again". What changed is
what the OS layer does then. It used to pause for 20 µs and call again; now the thread sleeps, having let go of
the core so that other callers get in, until the handler has woken the waiters, and then makes the call again.
The call can name a moment after which it wants to be made again whatever happens (`xe_again_at`): the time a
wait on a sync object runs out, or the time limit of the job it depends on, so that neither is overshot by a
sleep. Two things that are not interrupts wake sleepers as well: a sync object changing hands, and the driver
giving the interrupt up. When the handler sees a user interrupt it finishes the jobs itself: every context of a
client with unfinished jobs is on a list of its engine (Linux: the fences on `hwe->fence_irq`), and the handler
signals the fences of those that ended. A call that looks finds the same thing, as it did at level 6, whichever
comes first.

**A guard Linux does not have.** This kext shares its card: the display belongs to the firmware and to macOS, and
the driver does not touch the display engine's interrupt registers. If the master control reports something that
is not the GT's, the handler counts it and can do nothing more about it, and something it cannot quiet would
interrupt for ever. After 256 interrupts in a row with nothing in them for this driver it gives the interrupt up:
everything masked, the master off, delivery off, every sleeper woken, and all waits poll again from there.

**Taking it and giving it back** (`xe_irq_install`, `xe_irq_uninstall`). Every source of the GT is switched off
and masked first, as Linux's `xe_irq_reset` does (GU misc and the PCU's too; the display's are left alone), then
the OS is asked for the interrupt, then the master is enabled. What is still pending in `GT_INTR_DW` when the
sources are switched off is serviced and dropped, at both ends, which Linux has no need of (i915 does it for
single bits): a source whose bit is already up raises no new interrupt, and a run on the live system may follow
one that left with something pending. Only the render and the copy engine get their interrupts enabled, where
Linux enables every class and, on a DG2, the GSC's HECI interrupt: there is nothing here to handle those. If the
device is wedged the interrupt is switched off and what is left to do is done by polling.

**The self-test** (stages 35 to 38) takes the interrupt one step at a time:

- `irq-install`: with the master enabled and nothing unmasked, the line is watched for 20 ms. An interrupt of
  the GT's then would mean masking does not work; a stream of anything else, that the card cannot be quieted;
- `irq-guc`: the GuC's interrupt unmasked, and the request level 3 proved the channel with. Nobody but the
  handler reads the GuC's ring during a sleeping wait, so the reply can only arrive by interrupt;
- `irq-engine`: the engines' interrupts unmasked; two contexts of the driver's own in the global GTT, four jobs
  each. The GuC reports on a context once, when it first schedules it; from the second job on the only thing that
  can end the wait is the engine's interrupt;
- `irq-client` (in `xe_client_test.c`): a client inside the driver. A wait on a sync object; and an exec that
  must wait: a job that stores, waits for the driver and stores again is on the engine, a second job is told to
  wait for it and its exec answers "again", the driver lets the first job go on and sleeps. The first job's
  interrupt must wake it, and the exec must then be taken. Only this stage lets processes in.

A stage fails if what it waited for happened and no interrupt came, if an interrupt was found pending or an
event unannounced by the clock, or if not one wait slept and was ended by an interrupt. Two controls leave an
interrupt masked on purpose (`irq-no-guc=1`, `irq-no-engine=1`); the stage must then fail. A stage that fails
gives the interrupt back: the device is as it was after level 6, except that it does not serve processes.

**On macOS** (`os-xnu.cpp`, `ArcXe.cpp`). IOKit lists one interrupt for the card, message-signalled. The driver
makes an `IOInterruptEventSource` for it on a work loop of its own: IOKit's part in interrupt context only counts
the interrupt and wakes the work loop's thread, and the action on that thread takes the core's lock and calls the
core's handler. "In the core" is a lock and a flag: whoever enters (a client's call, a bring-up, the removal)
takes the lock and sets the flag, keeps the flag until it leaves, and lets go of the lock in one place only,
`xe_os_irq_wait` (`IOLockSleepDeadline`), which is what lets the interrupt's thread in. Other callers find the
flag set and wait for it. A client's thread whose call said "again" sleeps on the same event with the flag given
up. A bring-up, which used to run without the lock because no client can be open during one, holds the core from
its first step to its last now. The event source is made when the interrupt is first taken and kept until the
driver stops; taking and giving back only name and forget the handler and switch delivery on and off, because an
event source cannot be removed from its work loop by a thread that holds a lock its action may be waiting for.

### Level 8: the register state a 3D job relies on

Up to level 7 the card ran what the driver gave it with its registers as a reset and the firmware had left them,
plus the handful of engine workarounds level 3 wrote. That is enough for stores and blits. A 3D job is written
against a card that has been set up the way Intel's documentation asks: bits that work around hardware errata,
tunings, the table that says what a cache-control index means, a frequency that follows the load. Level 8 is that
set-up. Linux does all of it before its first job (`xe_gt_init_early`, `all_fw_domain_init`, `xe_hw_engines_init`,
`xe_gt_record_default_lrcs`, `xe_uc_init_hw`); here it comes after everything else, as stages of its own, so that
the levels below run exactly what was proven on the card and so that each step can be taken alone on a card whose
display is in use.

**The rule tables** (`xe_rtp.c`, `xe_wa.c`, `xe_tuning.c`, `xe_reg_whitelist.c`). Linux keeps this knowledge as
tables: an entry has rules (platform, subplatform, a range of versions or of steppings, an engine class, a
function) and actions (set these bits of that register, clear those, set a field). `xe_rtp.c` is ported whole:
rules are ANDed, `OR` starts an alternative, an entry can apply once per engine, and which entries matched is
kept, a bit each. The tables are written with Intel's own macros, taken unchanged into `vendor/linux`
(`xe_rtp.h` and its helpers), so an entry reads here as it reads in Linux. They hold the entries a DG2 can match:
those for `PLATFORM(DG2)` and its subplatforms and those for a range that includes graphics or media 12.55. The
entries of other platforms are left out, since this driver identifies no other. The stepping comes from the PCI
revision (`xe_step.c`: an A750 with revision 8 is a G10 at C0); in v6.12 no DG2 entry asks for one, but the rule
is there. What is not a register write Linux calls out-of-band (`xe_wa_oob.rules`): the code asks `XE_WA(xe,
<number>)` where it must do something differently. A G10 or G12 has six such, a G11 seven: three are flags for
the GuC (a G11 has a fourth, from its two more), which until now were written out by hand; one is the card's own
clock gating register; one puts state instructions into the default context image; one (not on a G11) gives
every address space scratch, whether the client asked for it or not. That last one is applied from level 8 on
only: below it a client still gets the faulting address space it asked for, as those levels were proven.

What the tables give an A750 (G10, decoders 0 and 2):

| List | Where it is applied | Entries |
|---|---|---|
| GT (`gt->reg_sr`) | written once, read back (stage 39) | 13: 32-bit access and blend fill caching (tunings), render DOP clock gating off, two clock gates disabled (G10 only), `SARB_CHICKEN1`, forced FTLB miss in four units, the TLB invalidation mode, and the IECP clock gate of each even decoder |
| engine (`hwe->reg_sr`) | written when the engine is set up, since level 3; on the GuC's list | render: 9 (10 on a G11); copy: 1 |
| context (`hwe->reg_lrc`) | loaded once by a batch, kept in the default image | render: 8 (five workarounds, three tunings); copy: `BLIT_CCTL` and, as in Linux, the five workarounds, which name no engine |
| whitelist | the engine's `RING_FORCE_TO_NONPRIV` slots | render: three OA registers; copy: its context timestamp, to read |

**Power wells.** One GT workaround is in the decoders' registers, and each media engine is in a power well of its
own. `xe_force_wake.c` knows those wells now (`xe_force_wake_init_engines`), and stage 39 holds every well the
card has while it writes, as Linux's `XE_FORCEWAKE_ALL` does. The two later looks at the GT's list wake them
again; nothing else does yet.

**The default images, again** (`xe_gt.c`, `xe_lrc.c`). A register that is saved and restored with a context
cannot be written once and left: it has to be in the image every context starts from. Level 6 recorded those
images from contexts that loaded their registers in the ring. Level 8 records them again the way Linux does
(`emit_wa_job`): the first context of the class starts from the empty image and runs a batch that loads the
whole context list with one command and then, on the render engine, emits fifty 3D state instructions with
nothing but their headers. That last part is Wa_14019789679: an image recorded without them has zeroes where
they belong, and a context started from it would inherit the geometry state of whatever ran before. From then on
a context loads nothing in its ring; what it starts with is the image.

**The GuC's list** (`xe_guc_ads.c`). The GuC resets an engine by itself, and restores afterwards only the
registers it was given a list of. Linux `xe` v6.12 lists an engine's own workarounds and five registers of its
set-up, and nothing else on a DG2. i915 differs in two ways, and the A750 showed that both matter. First, i915
also lists the twelve whitelist slots of every engine and the MOCS registers ("be extra paranoid and include all
whitelist registers"): on the A750 an engine reset does cost the engine its slots, which then read `0xe000`. From
level 8 on, which is when this driver writes slots and MOCS, they are on the list. Second, i915 says for every
replicated register on the list which copy the GuC is to use (`guc_mcr_reg_add`: "the GuC doesn't have a default
steering, so we need to explicitly steer all registers that need steering"), in three flag fields of the entry
that v6.12's `xe_guc_fwif.h` does not even define. Without them the GuC saves what some copy holds, on an A750 a
copy that does not exist, and after the reset writes that back: five of the render engine's nine workarounds were
gone after an engine reset, at level 7 as well, and nothing had ever looked. The entries carry the steering now, at
every level (`xe_gt_mcr_steering_for_guc`: the copy the driver itself reads, or the default it keeps in the
steering register for registers that need none). `guc-regset-linux=1` gives v6.12's list unchanged: no slots, no
MOCS registers, no steering.

**MOCS** (`xe_mocs.c`). A surface, a blit or a command streamer names a caching behaviour by an index; the table
says what the index means. A DG2 has the L3 half of the table only: 32 `LNCFCMOCS` registers, two entries each
(uncached with and without lookup, write-back, and write-back for every index the table does not define). The
other half, the global MOCS registers, is for hardware that shares a cache with the CPU or is newer; Linux does
not program it on a discrete DG2, and neither does this. The driver itself uses index 1, the uncached entry, in
`RING_CMD_CCTL` and `BLIT_CCTL`, since level 3.

**Frequency control** (`xe_guc_pc.c`). The GuC was told at its start that it would be given the GT's frequency
(SLPC); now it is. Two pages are shared with it; a "reset" event names them, the GuC writes its state there, and
on a "query" its limits. Its highest frequency may be beyond what the card can do (`RP_STATE_CAP`), and is then
set to that; limits somebody asked for are asked for again after a reload. What Linux does next, handing RC6 to
the GuC as well, is done only with `pc-gucrc=1`: the display on this card is still the firmware's, and RC6 is
left as it was found. `no-slpc=1`, which has existed since level 3, keeps the GuC from being told at all; the
stage then passes over frequency control.

**A timer for jobs that never end** (`xe_exec.c`, `xe_guc_submit.c`, `os/xe_os.h`). Until now a job's time limit
was kept by whoever waited for it. The OS layer has one timer now, set for the moment the oldest unfinished
job's time is up. Its function runs under the rule of the interrupt handler and, like it, never waits: it marks
the queue, fails its jobs, and asks the GuC to take the context off the engine
(`xe_guc_submit_teardown_start`, the first half of the old teardown); the GuC's confirmations arrive as its
messages do, and whoever frees the context later waits only for what is still outstanding. A context whose
enabling the GuC has not confirmed yet cannot be told to stop; the timer comes back for it 10 ms later. A
context that a thread is taking away at that moment (it sleeps in its wait for the GuC, and the timer can run
meanwhile) is left to that thread, which fails the jobs with the reason it found. On XNU the timer is a thread
call that takes the core's lock.

**The self-test** (stages 39 to 45, `xe_state_test.c`) checks each of these where it can be seen:

- a list that was written is read back, bit for bit where an entry says its bits can be read (Linux has no such
  check in `xe`; i915 has);
- the whitelist is tried: a client's batches, which are not privileged, store three listed registers into their
  result page, once with the slots emptied and once with the lists in them. A batch is not told that a register
  is refused. Where the page still holds the marker that was put there, the store was dropped; an A750 does
  not drop it but stores zero (see below), so zero counts as a refusal too, and a register that was refused
  before and has a value afterwards shows what the slots do. The copy engine's context timestamp is the one
  that must: a context that has run does not have a timestamp of zero. The slots are emptied first because
  they keep their values from one bring-up to the next;
- the context registers are looked for in four places: in the recorded image, by walking its register loads;
  from a new context of the driver's own, whose batch may read anything; from a client's batch, which is given
  some of them; and in the client's context itself, as the hardware saved it when the job was done. A register
  that merely kept its value in the engine would pass the second, so first another context changes every one
  that the image holds and leaves, and only then does the new context read. A register the image does not
  hold is not part of a context: it is not changed, since nothing would put it back, and only its value is
  asked for;
- the frequency is read with the GT idle and while a client's job sits on the render engine waiting for the
  driver;
- the timer's stage submits a job that jumps to itself, with a limit of half a second, and then only sleeps. The
  context must be gone by the timer's doing, the GuC must give it up (which costs an engine reset), a job on a
  new context must run, and then the render engine's workarounds, its whitelist slots and the MOCS table are
  read once more: what the reset cost and the GuC did not restore would show;
- three looks at the GT's own list are observations, not checks: before stage 39 writes it (what the run before
  left), before stage 43 (the GT has slept many times since, the GuC has not been started again), and after
  stage 45's engine reset. They count the registers that have lost their bits and name the first, without a
  word of error: Linux writes that list once, as this driver does, and what a card does with it afterwards is
  something to know, not something a stage can put right.

Each stage has a switch that leaves its subject out (`wa-no-gt`, `skip-reg-sr`, `wa-no-whitelist`, `wa-no-lrc`,
`no-mocs`, `pc-no-start`, `no-job-timer`), and the stage must then fail. On a card that is not reset between
runs this has an order to it: a register keeps what an earlier run wrote, so the controls of the stages that
only write and read back (39, 40, 42, 43) mean something only before their stage has passed for the first time
since the card was powered up. Stage 41 empties the slots itself, so its control fails at any time.

Two more switches are for finding out what a card does. With `st-go-on=1` a level 8 stage that fails does not
end the run: the stages after it are tried as well, each failure is logged, and the run ends as failed at the
first one and lets no process in. One run then says what the card makes of every stage, where a card costs a
reboot per new build. `pc-wait-ms=<n>` gives the GuC's frequency control longer than Linux's 5 ms to report
itself running.

Differences from Linux in these stages, besides coming last: the GuC's list is i915's, steering included; RC6 is
not handed to the GuC unless asked; the media and compute engines' lists are worked out (the GuC is given them) but those engines
are not set up, so their registers and whitelists are not written; and the power controller's frequency table
(`pc_init_pcode_freq`) is not ported: it is for hardware with a cache shared with the CPU.

### Level 9: the calls Mesa's Vulkan driver makes

Levels 6 to 8 took the calls of Linux's `xe` interface as far as a test program needed them. The next stage is a
port of Mesa's Intel Vulkan driver (ANV), and ANV needs more. Level 9 is not a level of the bring-up (there is no
`level=9`, and no new stage): it is the part of the interface that was missing, available whenever the device
serves processes, and two loose ends of level 8.

**What was read.** Mesa at tag `mesa-26.3.0-rc3` (commit `90a959eb`, the one the reference project builds on):
`src/intel/dev/xe/`, `src/intel/common/xe/`, `src/intel/common/intel_bind_timeline.c`, `src/intel/vulkan/xe/`,
the parts of `src/intel/vulkan/anv_*.c` that choose them (`anv_physical_device.c`, `anv_device.c`,
`anv_allocator.c`, `anv_sparse.c`, `anv_queue.c`, `anv_gem.c`) and `src/vulkan/runtime/vk_drm_syncobj.c` with
`src/util/u_sync_provider.c`. Nothing of Mesa is in this repository; `tools/arcxe-anv.h` makes the same calls
with batches of its own.

**What ANV calls on an `xe` device with a DG2.** State: *works* means it worked before this stage (ArcXe 0.7.1);
*ported* means this stage added it (0.8.0); *cannot exist* means the call hands out or takes a file descriptor,
or is not a call to the driver at all, with what the Mesa side has to do instead; *later* means it is left, with
the reason.

| Where in ANV | Call, with the flags and arguments ANV uses | State |
|---|---|---|
| finding the device (`vk_instance.c`, `intel_device_info.c`, `anv_physical_device.c`) | `drmGetDevices2`, `drmGetDevice2` (PCI IDs, bus address, node paths); `open()` of the render node; `stat()` of the nodes for their major and minor numbers | cannot exist: there are no device nodes. Mesa side: find the `ArcXe` service in the I/O registry and `IOServiceOpen` it (type `AXE1`); the PCI IDs are on the service's provider and in `DEVICE_QUERY_CONFIG`; no `VK_EXT_physical_device_drm` |
| which kernel driver (`intel_kmd.c`) | `drmGetVersion` = `DRM_IOCTL_VERSION`, twice (lengths, then strings); the name must be `xe` | ported: name `xe`, 1.1.0, as Linux v6.12's |
| every call (`intel_gem.h`) | `intel_ioctl` makes a call again on `EINTR` and `EAGAIN` | works: `EAGAIN` is how ArcXe says "not yet" |
| device information (`dev/xe/intel_device_info.c`) | `DEVICE_QUERY` `MEM_REGIONS`, `CONFIG`, `GT_LIST`, `HWCONFIG`, `GT_TOPOLOGY`, each asked for its size first | works. Of the config flags ANV looks at, only `HAS_VRAM` is set; `HAS_LOW_LATENCY`, `HAS_NO_COMPRESSION_HINT`, `HAS_DISABLE_STATE_CACHE_PERF_FIX` and `HAS_PURGING_SUPPORT` are newer than v6.12 and their features stay off in ANV |
| engines (`common/xe/intel_engine.c`) | `DEVICE_QUERY` `ENGINES`; `UC_FW_VERSION` for the GuC's submission interface (at least 1.1.3, or ANV uses no compute engines) | works; lists the render and the copy engine, so ANV makes a render and a copy queue family |
| what else there is (`common/xe/intel_gem.c`) | `UC_FW_VERSION` for the HuC; `DEVICE_QUERY` `PXP_STATUS`; `DRM_IOCTL_XE_VM_GET_PROPERTY` (page faults) | later: no HuC is loaded (`ENODEV`); protected content and the fault query are newer than v6.12 (`EINVAL`, `ENOTTY`). ANV takes each refusal as "not there"; the fault query is only asked on Xe2 |
| timestamps (`common/xe/intel_gem.c`, `anv_device.c`) | `DEVICE_QUERY` `ENGINE_CYCLES` for the render engine, with a clock ID: at start-up to see whether timestamps can be read, then for `vkGetCalibratedTimestamps` | ported, on the driver's one clock: `clockid` must be `ARCXE_CLOCK_ID` (`CLOCK_UPTIME_RAW`), anything else is `EINVAL`. Mesa side: ask with that ID and convert to the clock the application named |
| performance queries (`anv_perf.c`, `intel_perf`) | `DEVICE_QUERY` `OA_UNITS`, `DRM_IOCTL_XE_OBSERVATION` and a stream file descriptor | later (`EINVAL`, `EOPNOTSUPP`): ANV then offers no `VK_KHR_performance_query`. The stream is a file descriptor and cannot exist as it is |
| sync type (`vk_drm_syncobj.c`, `u_sync_provider.c`) | `SYNCOBJ_CREATE(SIGNALED)`, `SYNCOBJ_WAIT(timeout 0, WAIT_ALL)`, `DRM_IOCTL_GET_CAP(DRM_CAP_SYNCOBJ_TIMELINE)`, `SYNCOBJ_DESTROY` | works; the capability call is ported (sync objects 1, timelines 1, PRIME 0, the rest `EOPNOTSUPP`) |
| fences and semaphores (`vk_drm_syncobj.c`) | `SYNCOBJ_CREATE`, `_DESTROY`, `_RESET`, `_SIGNAL`; `_WAIT` with `WAIT_FOR_SUBMIT`, `WAIT_ALL` and an absolute time | works. Mesa side: the time is on the driver's clock (`DRM_IOCTL_ARCXE_INFO`), where Linux's is `CLOCK_MONOTONIC` |
| timeline semaphores (`vk_drm_syncobj.c`) | `SYNCOBJ_TIMELINE_SIGNAL`, `SYNCOBJ_QUERY` (flags 0), `SYNCOBJ_TIMELINE_WAIT` with `WAIT_FOR_SUBMIT`, `WAIT_ALL` and, for "is the point there yet", `WAIT_AVAILABLE` (also for binary objects, with point 0) | ported |
| copying what a semaphore waits for (`vk_drm_syncobj_copy_payloads`) | `SYNCOBJ_TRANSFER`, flags 0: point to point; and, for several sources, into points 1 to n of a temporary object and out of its point 0 | ported. With `WAIT_FOR_SUBMIT`, which Mesa does not pass, `EOPNOTSUPP` |
| sharing sync objects (`vk_drm_syncobj.c`) | `SYNCOBJ_HANDLE_TO_FD`, `SYNCOBJ_FD_TO_HANDLE`, both also for sync files; `sync_merge` | cannot exist. Mesa side: the sync provider (`util_sync_provider`, a table of functions) is the place to put the calls above on a connection; its four descriptor functions fail, so ANV must not offer `VK_KHR_external_semaphore_fd`, `VK_KHR_external_fence_fd` or sync-file hand-over. `vk_drm_syncobj_move` between shared semaphores goes through a sync file and is covered by the same |
| address space (`xe/anv_device.c`) | `VM_CREATE` with `SCRATCH_PAGE` (always, below Xe2); `VM_DESTROY` after the queues | works |
| the bind timeline (`intel_bind_timeline.c`) | one sync object created `SIGNALED`; every bind signals `DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ` at the next point; every exec waits for the last point; at the end `SYNCOBJ_TIMELINE_WAIT` for it | ported: a bind is finished when its call returns, so its point holds a finished fence at once |
| buffers (`xe/anv_kmd_backend.c`) | `GEM_CREATE`: `vm_id` of the device's address space unless the buffer is to be shared; size rounded to the alignment the config gives; placement video memory, plus system memory when the buffer is mapped; `cpu_caching` WC (WB in system memory only); flags `NEEDS_VISIBLE_VRAM`, `SCANOUT`. `GEM_CLOSE` | works. `NO_COMPRESSION` and the PXP extension are for hardware and features this driver does not report |
| mapping a buffer (`xe_gem_mmap`) | `GEM_MMAP_OFFSET`, then `mmap(fd, offset)`; with `MAP_FIXED` for `VK_EXT_map_memory_placed` | the offset works; `mmap` cannot exist. Mesa side: `DRM_IOCTL_ARCXE_GEM_MMAP` with the offset, `DRM_IOCTL_ARCXE_GEM_MUNMAP`; the driver chooses the address, so no `VK_EXT_map_memory_placed` |
| binding (`xe_vm_bind_op`) | `VM_BIND`, one operation or a vector: `MAP` of a buffer (`pat_index` 1 = WC, 0 = WB; `DUMPABLE` on buffers kept for an error dump), `UNMAP_ALL` by handle, `UNMAP` by range; one sync entry for the bind timeline | works, the timeline entry is ported |
| the null heap (`anv_device_bind_null_va`, `xe_vm_unbind_bo`) | `MAP` with `FLAG_NULL` over 8 GiB at device creation; batch buffers and other buffers are then mapped **into** it, and unbound by mapping nothing over them again; one `UNMAP` of the 8 GiB at the end | ported: a `MAP` replaces what its range held, as on Linux |
| sparse resources (`anv_sparse.c`) | `MAP` with `FLAG_NULL` for the resource; `VM_BIND` with `exec_queue_id` of a bind queue, a vector of `MAP`s of 64 KiB blocks (or of nothing, to unbind) and the application's semaphores as sync entries, binary and timeline; `UNMAP` of the range at the end | ported |
| host memory (`anv_device_import_bo_from_host_ptr`) | `MAP_USERPTR`: the pointer in the bind operation, no handle, `pat_index` 0; `UNMAP` by range | ported: the pages are pinned for the mapping's life |
| shared memory (`anv_gem.c`) | `DRM_IOCTL_PRIME_HANDLE_TO_FD`, `_FD_TO_HANDLE` | cannot exist. Mesa side: no `VK_KHR_external_memory_fd`, no `VK_EXT_external_memory_dma_buf`; what a Metal layer needs to share with the window server will be an interface of its own |
| queues (`xe/anv_queue.c`) | `EXEC_QUEUE_CREATE`: width 1, a placement per engine of the class, `vm_id`, always a `SET_PROPERTY` extension with the priority. For a copy (or compute) queue a second, "companion" render queue. `EXEC_QUEUE_DESTROY` | works. The PXP and state-cache extensions and `LOW_LATENCY_HINT` are only sent when the config flags above say so |
| bind queues (`create_engine`, `bind_engine_idle`) | for every queue that can bind sparse memory (all of them by default): `EXEC_QUEUE_CREATE` with class `DRM_XE_ENGINE_CLASS_VM_BIND`, width 1, one placement; `VM_BIND` with no operations and one sync object to signal, to learn when its binds are done | ported |
| submitting (`xe/anv_batch_chain.c`) | `EXEC`: one batch address; sync entries for what to wait for and what to signal, `SYNCOBJ` or, when a value is given, `TIMELINE_SYNCOBJ`, and the wait for the bind timeline | works, timeline entries ported |
| queue idle (`xe_queue_get_syncobj_for_idle`) | `EXEC` without a batch and one sync object to signal, then `SYNCOBJ_WAIT` with no end | works |
| device status (`anv_xe_device_check_status`) | `EXEC_QUEUE_GET_PROPERTY` (`BAN`) for every queue | works |
| anywhere in ANV | user fences, `DRM_IOCTL_XE_WAIT_USER_FENCE`, queues of width above 1, long-running or fault-mode address spaces, prefetch | not called by ANV: left unported (`EOPNOTSUPP`) |

**Timelines** (`xe_sync.c`). A sync object used as a timeline holds points: at each, a fence, and the timeline
has reached a value when the fence at that point and at every point before it has finished. Linux builds this
from `dma_fence_chain`, which is GPL-only; the calls around it (`drm_syncobj.c`, MIT) are ported, and the points
themselves were written for this driver from what those calls need. A point is a fence of a second kind: it has
its own fence, the point before it, its value and the value of the point before it. What the object held before
its first point, a single fence or nothing, comes before the first point. Points added in ascending order form a
run; a point that is not later than the newest begins a new run with the newest value (the value never goes
back), and, as on Linux, what was before it can then not be asked for by value any more. When a point is added,
everything older than the oldest unfinished fence is forgotten, so a timeline that is signalled for ever stays
one point long; a point keeps the value of the one before it for the questions that need it. A wait for a value
looks for the oldest point of the newest run that still covers it. `SYNCOBJ_QUERY` gives the value before the
oldest unfinished point, or the newest value when nothing is unfinished.

A transfer into a timeline puts in one fence that stands for everything the source point stood for (Linux:
`dma_fence_unwrap_merge`): a fence that has finished when all of it has, the one job's fence when one job is
unfinished, else a set of the unfinished jobs' fences, a queue's newest job standing for its older ones. So a
point never stands for another timeline's point, and timelines cannot come to hang on each other.

**Bind queues** (`xe_exec.c`). Linux runs a bind as a job on the copy engine, in the order of the queue it was
given to. Here the CPU writes the page tables before the call returns, so a bind queue has nothing to run and
nothing to keep in order: it is a handle that can be created, named in a bind, asked whether it is banned (no)
and destroyed, and it takes no batches. A bind call without operations hands out a finished fence, which is all
"wait until the queue's binds are done" can mean.

**A map replaces, an unmap cuts** (`xe_vm.c`, `xe_pt.c`). Until now a mapping could not overlap another and was
removed whole. ANV depends on Linux's behaviour from its first call on: it maps 8 GiB of nothing and puts every
batch buffer into the middle of it. Linux, for a range that cuts through a mapping, unbinds the whole old
mapping and binds again what is to stay, in one staged update of the tables. This driver writes tables in place,
so it does it another way: what stays is never taken away. For each end of the range that lies inside a mapping,
the page-table entry the cut goes through, if it maps 2 MiB or 1 GiB by itself, is replaced by a table one level
down that maps the same memory in 512 entries. The new table is complete before the one write that puts it in
place, so an engine that walks the tables at that moment finds the old entry or the new table, and both lead to
the same memory. Then the mapping's record is parted at the cut, and only then are the entries of the range
itself emptied, the card told to forget them, and the tables that became empty freed. The 64 KiB hint follows
Linux's rule: sixteen entries carry it only while their unit lies wholly inside one mapping. A cut through a unit
of system memory takes the hint off the unit; a cut through a unit of video memory is refused, since a DG2 must
not see video memory through lone 4 KiB entries (Linux refuses the same request when it binds the remainder).
The request to forget covers the mappings that went and every entry or unit that was replaced on the way,
because the card may hold a 2 MiB translation that reaches over the hole. A `MAP` is then an unmap of its range
followed by the old `xe_vm_bind`. Between the two the range reads as unmapped, which Linux's single update
avoids; nothing outside the range is affected at any moment.

**User pointers** (`xe_bo.c`, `os/xe_os.h`). `MAP_USERPTR` makes the process's own memory a buffer. Linux pins
the pages for the moment and follows the process's address space (an MMU notifier; pages are looked up again
before the next exec if anything changed). Here the OS layer wires the pages when the bind is made
(`xe_os_user_pin`; on XNU an `IOMemoryDescriptor` on the task's range, prepared) and they stay those pages until
the last piece of the mapping is gone, whatever the process does with the addresses meanwhile: unmapping them,
or exiting. In the core the pinned pages are a buffer object without a handle, held by its mappings, so parting
and replacing work on it as on any buffer. Pinned memory counts against the same limit as clients' buffers in
system memory (`client-sysmem-mb`).

**The rest.** `DRM_XE_DEVICE_QUERY_ENGINE_CYCLES` reads an engine's 36-bit timestamp, in two registers, between
two looks at the clock, and again if the upper half changed under the read (three times at most), as Linux
does. `DRM_IOCTL_VERSION` and `DRM_IOCTL_GET_CAP` are DRM's own calls, answered because libdrm makes them for
Mesa.

**Two loose ends of level 8.**

- *RC6.* When RC6 is taken back from the GuC, Linux writes `RC_CONTROL` and `RC_STATE` to zero: RC6 off. An A750
  holds `RC_STATE = 0x40000` as its firmware leaves it, and this driver does not set RC6 up itself. So the two
  registers are read before the GuC is given RC6 (`pc-gucrc=1`) and written back to those values when it is
  taken away again, also when the GuC can no longer be told (a wedged device).
- *What a whitelist slot does.* On an A750 none of the registers Linux lists for the two engines shows from a
  batch what the slots do (level 8). Stage 41 now also takes a register that is on no list, that the card
  refuses a batch and that holds a known value, the render engine's `RING_CMD_CCTL`, and has a client's batch
  store it three times: as things are, with a read-only entry for it in the first slot the engine's list leaves
  free, and with the slot emptied again. The slots must read back as the list afterwards; what the three stores
  gave is reported (`WhitelistTestEntry...` in the registry) and does not decide whether the stage passes.

**Differences from Linux at this level**, besides those named above: a wait still does not sleep in the core, and
every look at the sync objects is a fresh one, so a sync object that is reset while somebody waits for it ends
the wait with `EINVAL` where Linux goes on waiting for the fence it found first; when an operation of a bind
array fails, what the operations before it mapped is emptied again, but what they removed or replaced stays
removed (Linux undoes the whole array); mappings are still a sorted list, so a bind costs a walk of the list,
which will want an interval tree when an application has tens of thousands of them.

**The same calls from a process** (`tools/arcxe-anv.h`, `arcxe-client --anv`). One header holds the sequence:
what ANV asks when it identifies the device, a device creation (address space, bind timeline, the null heap, a
workaround buffer, a batch buffer inside the null heap, a buffer in video and one in system memory, a render
queue and a copy queue with their bind queues and the companion queue, the init batches), submits that wait for
a timeline semaphore's value, raise it and signal a fence, a burst of jobs that wait for each other, a sparse
resource bound and unbound through the bind queue, a host pointer the card reads and writes, payload copies,
queue status, memory in use, timestamps, and the teardown in ANV's order, with every result checked (`--anv-shared`
leaves out the four checks of how much memory the whole device has in use, which only hold for a process that
has the device to itself). The header is used twice: by the test program on the card, where a call is `IOConnectCallMethod`, and by the host tests,
where it is a call into the core on the model. So what runs as a process on the A750 has run, call for call, on
the model first, also with the driver's memory failing at each allocation in turn.

### Keeping the firmware's picture

macOS draws on the framebuffer the firmware set up until this driver can set modes itself, so the bring-up must not
disturb it:

- Linux fills every unused global GTT entry with a scratch page at start. ArcXe writes **only the entries of its own
  allocations** and clears only those.
- The ranges the running planes and cursors scan out from are **reserved** before the first allocation
  (`xe_display_readout` -> `xe_ggtt_reserve`), and allocations go top-down from the highest address the GuC can use.
- Nothing in the display engine is written. There is no reset of the card (Linux's driver-initiated FLR is not used).

### Memory the card reads

GuC buffers (firmware image, log, ADS, hwconfig, the message channel) and, from level 3, the engine's status page,
the context image and ring, the batch and its target, and every buffer object in system memory are wired host
pages below 2^46 from `IOBufferMemoryDescriptor::inTaskWithPhysicalMask`, mapped into the global GTT or into a
context's page tables by their physical addresses. That is
only correct when no IOMMU remaps the card, hence OpenCore's `DisableIoMapper`. If one does, the card reads other
memory than intended, the boot ROM's signature check fails, and the bring-up stops at `guc-running` with that error.

### Runs, the trace, and why a run at boot waits

A run is the sequence above, executed on its own thread: once at boot (unless `auto=0`), and again whenever root
writes 1 to `sysctl debug.arcxe_run`. Each run re-reads `/Library/ArcXe/config`, so levels and experiment switches
change without a rebuild or a reboot; on the A750 this is how nearly all testing was done.

Before a run touches the card it must be able to append to `/Library/ArcXe/trace.log`. Every step is then written
there and forced to the medium (`F_FULLFSYNC`) before it runs, with the file opened and closed around each line.
After a freeze, the last line is the step that never returned. The boot guard is read from the same file (an
attempt that began and never ended), which replaced an NVRAM counter: on its first hardware run that counter was
never flushed before the freeze, and the "sync now" key written with a boolean was stored as a variable of its own.

`probe()` and `start()` use only what IOKit has cached (the `vendor-id` and `device-id` properties, the device
memory array), and a run at boot waits `boot-settle-ms` before its first access, following only IOKit's power-state
bookkeeping meanwhile. The reason is timing: macOS loads its System and Auxiliary kernel collections together about
14 s into boot, so this kext and Apple's firmware framebuffer driver are matched on the card within 0.1 ms of each
other, in the middle of the display stack's start. It was once seen that the card left the PCI bus while this
driver was reading its configuration space at that moment; whether the reads had any part in it is unknown (the
test machine also lost the card at boot with this driver idle), so the driver simply stays away until it is over.

### What other kexts and tools see

- `ioreg -r -c ArcXe -l`: `ArcXeState`, `ArcXeStage`, `ArcXeFailedStage`, `ArcXeError`, `ArcXeVRAM`, `ArcXeGGTT`,
  `ArcXeGuC`, `ArcXePipeA`…, `ArcXeHwconfig`, at level 3 `ArcXeEngines`, `ArcXeCT` and `ArcXeBatch`, at level 4
  `ArcXeMemory` (what is free, what is in use, and the self-test's results), at level 5 `ArcXeMigrate` (the copy
  engine's context, what it has cleared and copied, and its tests' results), at level 6 `ArcXeClients`, at level 7
  `ArcXeInterrupts` (which interrupt IOKit gave, how many arrived and from where, how the waits ended, what the
  clock had to find, and the self-test's results), at level 8 `ArcXeStepping` and `ArcXeRegisterState` (which
  table entries apply, and what each stage of the self-test wrote, read back and measured), and `ArcXeLog`, the
  last run's complete log as an array of lines. `tools/arcxe-report.sh` prints it all, with the trace.
- On the PCI device: `model` (unless OpenCore's DeviceProperties already set one), `VRAM,totalsize`, `VRAM,totalMB`.
- `callPlatformFunction("ArcXeBootDisplay", …)`: the firmware display readout, for `ArcXeFB`. Kexts do not link
  against each other; this named call and a versioned struct (`arcxe_bridge.h`) are the whole interface.

### System sleep and wake (ArcXe 0.24.0, ArcXeFB 0.10.0)

*(On `main` and in release 0.24.0; run on one PC.)*

In a system sleep (S3) the card loses its power: configuration space, every register, the GuC, the display engine
and all of its video memory, with the global GTT's entries (they live in video memory) and the compression
metadata. System memory is kept, and with it the contexts' images and rings, the status pages, the GuC's buffers
and the default context images. The aim is that the clients (WindowServer, Metal programs) carry on as if nothing
had happened: their buffers hold what they held, at the same places, mapped at the same addresses.

**The core** (`core/xe_pm.c`, after Linux v6.12 `xe_pm.c` and what it calls). `xe_pm_suspend`: no client may come
in; the clients' jobs are let finish (one that does not, in time, loses its context, as a hung job does); the lit
heads are written down; every range of video memory the manager has handed out or keeps (the firmware's
framebuffer, the heads' places) is copied to system memory as it is, by the copy engine, with its compression
metadata (`XY_CTRL_SURF_COPY_BLT`, as Linux keeps a buffer's CCS pages); the global GTT's entries are read; then
the GT is stopped as Linux's `xe_gt_suspend` stops it. Linux evicts buffer by buffer through TTM and rebuilds its
GTT from its buffer objects; there is no TTM here, so the ranges and the entries are kept as they are.
`xe_pm_resume`, in Linux's order: the power controller and local memory are waited for; force wake is taken again;
the GTT's entries go back; the copy engine's page tables (and every other address space's, which share their chunks)
are written back by the CPU, as Linux's `xe_bo_restore_kernel` does; the GT restarts (`do_gt_restart`: rings,
GuC firmware, interrupts, the whitelists, MOCS, power management); the copy engine puts the video memory back;
the heads are lit again as they were. The clients' contexts are registered with the new GuC when they next submit.
A wake that fails leaves the device wedged (the clients' calls fail; nothing is retried), with `failed_at` saying
where. If the card was still being brought up at the sleep, nothing is kept (`LOST`), and the wake wedges it.

**The kext.** `ArcXe` registers two power states (off, on) under its PCI device. `setPowerState(0)` keeps the
card's state (above) and marks it off: the interrupt handler and the timer leave it alone, calls into the core wait,
the display requests and ArcXeFB's calls are refused, hot-plug looks stop. Trace lines are held in memory from the
start of the sleep (the disk may sleep first, and a synchronous write could hold the sleep up) and written three
seconds after the wake. `setPowerState(1)` puts it back. Both are synchronous; a sleep takes about 0.7 s for
700 MiB of video memory in use. A wake takes about 0.26 s when the card kept its power (a sleep the machine left
at once), and about 0.4 s after a sleep in which it lost its power, because the monitors' links are trained anew. Hot-plug looks stay off for 10 s
after a wake. The registry's `ArcXePower` says what the last sleep and wake came to.

**The framebuffers.** At a system sleep IOFramebuffer clears `pagingState` on every framebuffer, and every call
WindowServer makes then waits in `IOFramebuffer::_extEntry` until the driver says the framebuffer is awake:
`handleEvent(kIOFBNotifyDidWake)`, which counts only on IOGraphics' power thread (IONDRVFramebuffer says it in its
power change). ArcXeFB 0.9.0 said nothing: after the first wake on the PC, WindowServer's main thread waited there
(`extGetCurrentDisplayMode` → `_extEntry` → `sleepGate`, read from the IOGraphics-600 sources against the PC's
kernel collection) until the userspace watchdog restarted the Mac. 0.10.0 says it in `setAttribute
(kIOPowerStateAttribute)`, when the framebuffer leaves state 0, and says `kIOFBNotifyWillSleep` when it enters it.
The order matters: IOFramebuffer clears the screen through the CPU on that event and lets WindowServer draw, so it
must not come before ArcXe has put the video memory back. ArcXe and the three framebuffers are power children of
the same PCI device and are taken one at a time, in the order they joined: the first framebuffer, ArcXe, the
second and third. The second and third find ArcXe awake and say it at once. The first cannot wait for ArcXe inside
its power change, since ArcXe's change waits behind it; so it owes the wake, and a thread call asks ArcXe
(`ARCXE_FN_AWAKE`) every 10 ms. Once ArcXe is awake (or after 30 s regardless), it calls
`setAggressiveness(kIOFBLowPowerAggressiveness, <the level it has>)`, the one thing a driver can do that makes
IOFramebuffer call it again on its power thread (`checkPowerWork` sets `kIOFBSpeedAttribute`), and
`setAttribute` says the wake there. The registry's `ArcXeFBPower` counts sleeps, wakes and the wakes told late.
Display sleep (states 2 and 1) is not touched: the monitors keep their signal, IOGraphics stops drawing.

### The video engines (ArcXe 0.27.0)

A DG2 has, beside the render, copy and compute engines, video decoders (VCS; the same engines encode) and video
enhancers (VECS), as many as its fuses leave: an A750 has `vcs0 vcs2 vecs0 vecs1`. Up to 0.26.0 they were
described to the GuC and nothing more. With `media=1` in the config a level 8 bring-up goes on to them
(`core/xe_media.c`), in four stages after the last of level 8's, numbered 46 to 49.

**What Linux does for them, and what was ported.** Nothing of their own: Linux brings every engine up in the same
functions. So the port is the cases those functions have for these classes. Each video engine's registers are in a
power well of its own (`FORCEWAKE_MEDIA_VDBOX(n)`, `..._VEBOX(n)`), which the driver now wakes for as long as it
touches them; the GuC wakes the well when it puts a context on the engine, so a job needs nothing from the driver.
A context of these classes has the DG2 list of context registers (`dg2_xcs_offsets`), two pages of image. Its job
in the ring is the one of engines that need nothing special; a card without an auxiliary table leaves nothing of
Linux's `__emit_job_gen12_video` beyond that. The two classes' interrupts are enabled in `VCS_VECS_INTR_ENABLE`
and unmasked two instances to a register, and arrive in the second `GT_INTR_DW`. Each class gets a default context
image, recorded on its first engine as level 8 records the render engine's; the image is good on every engine of
the class, because the register loads in an image name registers by their offset from the engine's base (the
model had to learn that: it took an image saved on `vcs0` for no image at all on `vcs2`).

**What is this driver's own.** They come last and by a config key, and a stage that fails does not fail the
bring-up: `xe_media_withdraw` takes back the status pages, the interrupts and the images, and the driver serves as
it does without them. A client names a video engine by its number among its class's engines, which is what the
engine query hands out. A queue that names several engines (Mesa names every decoder) is put on the one with the
fewest clients' contexts when it is made and stays there; Linux gives the GuC all of them and the GuC chooses for
every job. The flush ahead of a decoder's job also tells the decoder's bitstream unit to forget its translations
(`MI_INVALIDATE_BSD`), as i915 does and Linux `xe` does not; whether an A750 needs it was not shown.

**From a process.** Mesa's Intel Vulkan driver has Vulkan Video for these cards (decode: H.264, H.265, AV1, VP9;
encode: H.264, H.265, AV1), compiled in by `-Dvideo-codecs` and switched on at run time by
`ANV_DEBUG=video-decode,video-encode`. It makes one context on the video class for a Vulkan video queue. Three
things had to change in Mesa's patch for it to work here:

- *A session's memory must be mappable.* Mesa itself maps what a program binds to a video session (it zeroes
  VP9's buffers and writes AV1's default tables), and offers every memory type for it. On a card whose BAR does not
  reach all of its memory a buffer that was not made to be mapped cannot be mapped here (Linux moves such a buffer
  when it is first touched), so a session is offered the mappable types only.
- *One video queue, not one per decoder.* Mesa offers as many queues as the card has decoders, and ffmpeg spreads
  the frames of one stream over them. Frames that depend on each other wait for each other; a keyframe depends on
  nothing and was decoded on the second decoder while the last frames before it were still being decoded on the
  first. Both came out damaged: the top rows right and the rest smeared, in some runs and not in others, and
  always from a few frames before a keyframe to the end of the group after it. A session's scratch buffers are
  one set, whichever engine uses them. With one queue 24 of 24 runs were clean where 29 of 30 had not been. Two
  programs, or two devices, still get two decoders: each one's queue goes where the fewest contexts are.
- *No VP9 decode.* Mesa copies VP9's probability tables with the HuC's stream copy and offers the codec without
  asking whether the HuC runs; without it a job never ended (the kext took its context away after five seconds and
  the GuC reset the engine, which is what should happen, and other contexts went on). With the HuC loaded (0.28.0)
  it was no better: one clip's third job still never ended, and another clip decoded its first frame right and
  the 119 after it wrong. What is wrong in that path was not looked for; the codec is not offered.

**The HuC, through the GSC (ArcXe 0.28.0).** A second firmware, for the media engines: Mesa uses it for H.265
decode (a kernel that turns slice headers into commands), for VP9's copies and for an encoder's rate control, and
asks the driver whether one runs with the firmware-version query. Linux `xe` v6.12 loads a HuC by DMA into the
WOPCM below the GuC and has the GuC authenticate it, and says of DG2 that it cannot: a DG2's HuC image
(`i915/dg2_huc_gsc.bin`) has no header the DMA path could use. On these cards the card's GSC, its security
processor, loads and verifies the HuC when it is asked to. i915 asks through Linux's `mei` driver; this kext has a
small client of its own (`core/xe_heci.c`, `core/xe_huc.c`, stage 50, `media-huc`). What it takes, in order:

1. *The GSC's memory.* Before the GSC has a PXP client at all it wants 4 MiB of video memory to work in. Three
   registers of its HECI interface (at 0x373000 in the register BAR) name them; the memory is cleared first.
2. *The bus conversation.* HECI is two circular buffers of dwords and a control register for each side. After a
   reset the host says which version of the bus protocol it speaks (2.2, the first with what follows), asks for
   the capability "the GSC's extended header", asks which addresses have a client, and asks each client what it
   is. The kext does all of it on the calling thread, looking at the registers until an answer is there; it takes
   no interrupt of the interface.
3. *"Your memory is ready."* An eight-byte message to the GSC's own client at a fixed address. The GSC restarts
   itself; its fifth status register says when it is back in the mode that has PXP (92 ms on the A750).
4. *The PXP client.* After the restart the bus conversation starts anew, and the PXP client is not on the list
   yet: the GSC adds it a quarter of a second later, which a host must have allowed when it asked for the list.
   (The first try on the card did not allow it and found one client; the second found the client and tried to
   connect to it, which is wrong too: on this card it is a fixed-address client, talked to without a connection
   and without credits.)
5. *The request.* The whole firmware file lies in video memory; a PXP message (version 4.3, command 0x3a) that
   names its address lies in another page of it. What is sent over HECI is only an extended header with the two
   addresses, the request's and the answer's. The GSC answers with how many bytes it wrote, and the card then says
   in `HUC_KERNEL_LOAD_INFO` that a verified HuC runs. If the answer is not heard and the card says so all the
   same, the card's word counts.

The memory, the image and the request's page are one range, the last 8 MiB of video memory the CPU reaches, kept
out of use from the moment the manager is set up and the same at every bring-up; Linux allocates them anew at
every start. The GSC goes on using its memory when the driver is taken down, so what it was told must stay
nobody else's; for the same reason, whatever its registers name when the driver first looks is kept out of use
too, HuC or no HuC. A restart of the machine resets the GSC (it was not in PXP mode at any start that was
looked at), and so does a sleep in which the card loses its power: the wake asks again, 0.6 s like a start. A
failure at any step leaves the video engines offered without the HuC, and Mesa then offers what does without.

The interface's layouts were read from Linux's `mei` driver, which is GPL-2.0; no code of it was taken, and the
kext's client and the model's GSC (`tests/host/mock_os.c`) are this project's own (`NOTICE`). The model's GSC can
be made to refuse in each of the ways the client handles: a dead interface, an older bus protocol, no extended
header, no PXP client after the restart or none added, a refusal, an answer that never comes, a HuC that is never
verified. (The WOPCM on the PC that was tried is locked by the card's firmware with 1,440 KiB below the GuC; the
HuC's place in it is the GSC's business.)

**AV1 at a bit rate.** Mesa had the HuC keep a bit rate for H.264 and H.265 and encoded AV1 at a constant
quantizer only. The patch adds AV1 (`genX_huc_brc.h`, `genX_cmd_video_enc.c`, the tables in
`anv_video_brc_tables.c`), from what Intel's media driver for Linux, which is MIT too, says of the HuC's two AV1
kernels: what they are handed and where (`NOTICE`). Before a picture is encoded the HuC is run on it:

- It is given its own history, what the encoder counted in the picture before (the motion search's statistics
  and the bytes that came out), the tables it works by, and those of the picture's commands that carry a
  quantizer: the segment and in-loop filter states, the two cost commands of the motion search and the picture
  state, laid one after the other in a buffer, each group ended as a batch is. It writes them again into a
  second buffer with its quantizer, filter levels and costs in them, and the encode calls that buffer where it
  would have had the commands.
- It is given the frame header the same way, as the command that inserts it into the stream, with the bit at
  which the quantizer stands, the loop filter's and CDEF's. It writes the header again: the quantizer it chose,
  and the loop filter's levels, which lengthens the header by twelve bits when the levels were zero before (two
  more levels follow when the first two are not zero).
- So with rate control the picture goes out as one frame OBU, header and tile data behind one size. Without it
  Mesa writes a frame header OBU, a padding OBU and a tile group OBU and has the engine's command streamer store
  the tile group's size after the encode, at a place that depends on the header's length; a header that changes
  length under the HuC's hands would move it. The frame OBU's size stands at the second byte whatever the header
  holds, and is stored there from the count of bytes the engine wrote.
- The entropy coder's start tables depend on the quantizer too: the HuC is given the four default sets and writes
  the one for its quantizer where the encode takes it from, for a picture that does not continue a reference's.

One pass is made (Intel's driver may encode a picture a second time when the HuC asks for it). The HuC's choice
shows in the stream: a quantizer that moves from picture to picture, filter levels where ffmpeg had written
zeros. What was tried is one tile a picture, which is all ffmpeg's encoder asks for; with several, the statistics
the HuC sees are the last tile's alone.

**AV1's motion search had no reference pictures.** Mesa's AV1 encoder named the pictures a frame is predicted
from to the unit that writes the stream and not to the one that searches for motion, and gave that one no
downscaled pictures to search coarsely first (the code said so: a TODO). The search ran against nothing, and
what came out decoded correctly, since prediction itself had the right pictures, and cost far more bits than it
should: a predicted picture was nine tenths the size of a key picture. The patch names the references and their
downscaled copies, and has the encoder write the downscaled copies of each picture it keeps. On the test clip
the same quantizer then gave half the bits at a low rate and a quarter fewer at a high one, and a predicted
picture is two fifths of a key picture.

What the card showed is in [RECORD.md](RECORD.md#what-the-card-showed-with-the-video-engines) and, for AV1 at a
bit rate, in [RECORD.md](RECORD.md#what-the-card-showed-with-av1-at-a-bit-rate).

### VideoToolbox

macOS's programs do not decode or encode video themselves: they hand compressed samples to VideoToolbox and get
pixel buffers back, or the other way round. `video/` makes the card's video engines one of VideoToolbox's
decoders and one of its encoders, for H.264, H.265 and AV1. Nothing of it is in the kext:
it is the way from VideoToolbox to the Vulkan Video that the section above reaches the engines with.

**What a decoder is to VideoToolbox.** A CoreMedia object with two tables of functions, one that every such
object has and one for video decoders: start a session for a format, decode one sample, say whether another
format can be taken, a few about properties. The SDK has no header for it, since only Apple writes decoders.
`video/vt_abi.h` is what was read off macOS 26: the symbols are exported by CoreMedia and VideoToolbox,
and the tables' layout was read from an instance of Apple's own software H.264 decoder
(`arcxe-vt --tables ...`). The tables are packed to four bytes, so a function pointer follows the 32-bit version at
offset 4. A decoder gets a sample and a token for it, and answers with a pixel buffer for that token
(`VTDecoderSessionEmitDecodedFrame`). Apple's decoders answer before the call returns, in the order the samples
come, and their table has no "finish delayed frames"; programs count on it (ffmpeg's VideoToolbox path waits for
the picture after every sample).

**How VideoToolbox finds decoders, and why this one cannot be installed as one.** Decoders are plug-in bundles in
`/System/Library/Video/Plug-Ins` and `/Library/Video/Plug-Ins`, each with a list in its `Info.plist` of what it
decodes, how it is rated, whether it is a hardware decoder and which registry key it needs. A bundle put into
`/Library/Video/Plug-Ins` is read and never used. The reason was found in CoreMedia's registry with a debugger:
for a bundle that is not on the system volume, `figRegistryAddResultItem` checks the bundle's signature against a
requirement compiled into CoreMedia,

    anchor apple or anchor apple generic and info[CFBundleIdentifier] = "com.apple."* and certificate leaf[...]

and leaves the bundle out if it fails. The switch that turns the check off (`figregistry_ignore_codesign`) is
read only on systems with Apple's internal content. So no folder will do, and nothing a user can set.

What VideoToolbox does take from anyone is a decoder that the process itself registers
(`VTRegisterVideoDecoderWithInfo`, with the same words a plug-in's list has: a hardware decoder, rated 500, above
Apple's software decoders at 200 and its hardware ones at 400). Such a decoder runs in that process. That is also
where it has to run: by default VideoToolbox decodes in a service process of its own, whose sandbox names the
kernel services it may open, and ArcXe's is not one of them.

**Who registers.** The part of ArcXe that is in every such process already is the Metal bundle. Its gate, when it
has given a process a device, loads `ArcXeVideoRegister` from `Contents/Resources/ArcXeVideo.bundle` if
the bundle was built with one (`build/build_metal.sh VIDEO=`; WindowServer is left out, and a file
`/Library/GPUBundles/ArcXeVideo.off` switches it off for the machine). That library is a few lines: it
does not link VideoToolbox and never loads it; it waits for VideoToolbox's image to appear in the process,
registers the decoders and the encoders on a thread of its own (the thread that loaded it may be inside
VideoToolbox or inside the dynamic loader), and loads the rest, one file with FFmpeg in it and Mesa beside it,
when VideoToolbox first asks for an instance. In VideoToolbox's service processes it does nothing.

One case is out of its reach. A program that has not used Metal when it makes its first session has nothing of
ArcXe in it. VideoToolbox itself asks Metal for its devices while it chooses a decoder or an encoder (to look up
the registry keys Apple's hardware ones need), which loads the bundle and registers the card's, but the choice is
made from a list taken before. That session gets Apple's; the next one in the same process gets the card's. For
an encoder that is worse than for a decoder: a program that insists on a hardware encoder, as ffmpeg does, is
refused its first session, since this kind of Mac has none of Apple's. A program with a window has had its
Metal device long before it decodes or encodes; a command-line program has not.

**The decoder** (`video/ArcXeVideoDecoder.c`) is FFmpeg's H.264, H.265 and AV1 decoders with their Vulkan Video
back end, the combination `tests/video/decode.sh` proved with the ffmpeg program, on a Mesa of its own inside the
bundle. FFmpeg is built with nothing else in it and to be given Vulkan's entry point by what it is linked into;
the decoder has that function and gets it from Mesa's driver, so there is no Vulkan loader, no search path and
no exported symbol but the factory.

- *Every picture before the call returns.* FFmpeg's decoders hand pictures out in display order, late by the
  reordering depth, and a decoder that is drained to get them forgets its reference pictures. So the picture is
  taken where the decoder asks for its memory (`get_buffer2`): when the packet has been sent, that picture is the
  one the sample decoded and the engine's work on it is queued. For AV1, a sample may show a picture decoded
  earlier and decode none, and ffmpeg hands VideoToolbox one frame at a time, frames that are never shown among
  them, and wants each one's picture: what the decoder hands out for the sample is given back if there is
  something, otherwise the picture the sample decoded.
- *The picture is copied.* The card writes it into a buffer of FFmpeg's that stays mapped, and its rows are copied
  into the pixel buffer. FFmpeg's other way, having the driver take the pixel buffer's own pages as the buffer,
  was slower here (7.6 ms a 1080p H.264 picture against 5.4): pinning and binding every picture's pages costs
  more than copying them. No copy at all would need the decoded image to be an IOSurface's memory from the start,
  which the kext cannot do for a Vulkan image yet.
- *What is refused when the session starts*, so that VideoToolbox goes on to its next decoder: anything but H.264
  at 8 bits 4:2:0, H.265 Main and Main 10, AV1 Main at 8 or 10 bits; AV1 with film grain (the engine does not
  synthesise it); and everything when the Vulkan device cannot be made. VideoToolbox was seen to do so.
- *The pixel buffers* come from VideoToolbox's pool for the session, in the two-plane formats (`420v`, `x420`,
  the full-range ones for full-range streams). VideoToolbox attaches colour and shape from the format
  description itself; asked for BGRA it converts, and the result was Apple's to the byte. The one property the
  decoder has is that it is a hardware decoder, which a browser asks before it uses one.

**The encoder** (`video/ArcXeVideoEncoder.c`) is FFmpeg's `h264_vulkan`, `hevc_vulkan` and `av1_vulkan`, the
encoders `tests/video/encode.sh` proved with the ffmpeg program, in the same file as the decoder and on the same Vulkan
device. Its table was read with a stand-in whose every slot reported its call: the third slot is "complete
frames", before the properties, and a frame's two times are passed by value.

- *Properties first, the encoder at the first picture.* A program makes the session, then sets the profile, the
  bit rate or a quality, the key picture interval, the frame rate, colour; VideoToolbox hands each to the encoder
  if the encoder's list names it. An FFmpeg encoder takes such things when it is opened and not later, so it is
  opened at the first picture. A property that changes while pictures are coming means a new encoder, which
  begins with a key picture. Programs that send video over a network move the bit rate all the time: that one
  is taken up at once only where a key picture comes anyway or when it moved by more than a quarter, and waits
  for the next key picture otherwise.
- *What a session can be asked.* H.264 Constrained Baseline, Main, High; H.265 Main and Main 10, the depth going
  by the pixel buffers unless the profile was named; AV1 Main at 8 or 10 bits as the pixel buffers are (it has
  no profile to name: VideoToolbox has no names for AV1's, and the other two are not 4:2:0), up to 4096 x 2304,
  the largest picture that is one tile. An average bit rate, with a limit over a time, or a
  constant one, or a quality from 0 to 1 (a quantizer from 46 down to 18; 26 if nothing was asked; AV1 counts
  its quantizer four times as finely, 184 down to 72 and 104). The rates
  are the HuC firmware's work: an encoder that cannot be opened at a rate is opened at a constant quantizer and
  says so in its log. A key picture at an interval in pictures or seconds, and for any one picture on request.
  No B-pictures, so every sample comes back before the call returns and "complete frames" has nothing to wait for.
- *In.* VideoToolbox converts what the program hands in to the two-plane formats the encoder names (a BGRA
  picture was tried). The rows are copied into a buffer of FFmpeg's and the card takes the picture from there
  (0.6 ms for 1080p); the encoding itself is 6.9 ms.
- *Out.* FFmpeg writes units behind start codes, the parameter sets in front. A program gets what Apple's
  encoders give: each unit behind its four-byte length, the parameter sets in the sample's format description
  (made by CoreMedia from the sets FFmpeg wrote, then by VideoToolbox into the session's own, which adds colour
  and shape; for those VideoToolbox asks the encoder for what the program set), key pictures and the others
  marked as such. AV1 has no start codes and no parameter sets apart: a packet is a row of OBUs, each with its
  size, and that is what a sample is too. The format description carries the sequence header in an `av1C`
  record, as a file's sample entry does (four bytes read out of the sequence header, then the header itself),
  and a key picture's sample begins with the sequence header; padding and delimiters are left out.
- *What VideoToolbox itself refuses.* A session that asks for the low-latency rate control
  (`EnableLowLatencyRateControl`) is refused with -12902 on the PC that was tried, with this encoder as with
  Apple's alone: VideoToolbox runs that rate control itself and does not get it going there. Chrome asks for it
  for H.264 in "realtime" use.

**Two faults this brought out**, both about the card having two decoders. Mesa's patch offers one video queue
(above). Mesa sized the list of a queue's engines by the number of queues and filled it with every engine of the
class, so with one queue and two decoders it wrote eight bytes past the end. The system's allocator rounds eight
bytes up to sixteen, and every run until then had been fine; Chrome's allocator checks, and ended Chrome's GPU
process the first time the decoder made its device there. The list is now sized by the number of engines.

The other is in how an encode reports what it wrote. The driver has the engine store its count of bytes from a
register, and named that register by the first decoder's address (0x1C08A0), while the kext gives a context
whichever decoder has fewer clients. An encode alone runs on the first and was right; of two at once, the one on
the second read the first's register and came out with key pictures of 25 bytes and nothing else, through
VideoToolbox and with the ffmpeg program alike. Mesa's command builder already turns the render engine's register
numbers into "relative to the engine that runs this" (the bit Intel's commands have for it); it now does the same
for the video engine's range. Decoding reads no register and never showed it.

**Licences.** FFmpeg's two libraries are LGPL and linked into the bundle's binary; the bundle carries the licence
texts and the configuration, and `build/build_vt.sh` builds it again from this project's source and any FFmpeg
with the same interfaces (`NOTICE`). H.264 and H.265 are in it, in FFmpeg's decoders and encoders and in the Mesa
it needs, when it is built for all three codecs: a release's is not. With `VT_CODECS=av1` the script builds FFmpeg
with its AV1 decoder and encoder alone, the decoder, the encoder and the registration take and name AV1 alone
(`ARCXE_VIDEO_H26X` is 0), and the Mesa that goes with it is one with the codecs Mesa builds by default. That is
what release 0.30.0's bundle carries: asked for H.264 or H.265, VideoToolbox finds nothing of this project's and
uses what it has. For that to be worth anything Mesa's patch changes one more line: Mesa offered
`VK_KHR_video_maintenance1`, which FFmpeg's AV1 encoder will not do without, only where H.264 or H.265 was
built in, and now offers it where AV1 is.

What the card showed is in [RECORD.md](RECORD.md#what-the-card-showed-through-videotoolbox).

## 3. ArcXeFB.kext (class `ArcXeIntelFramebuffer`, 0.2.0 to 0.3.0)

(Written before its first run. It has since run on the A750: section 9, "ArcXeFB on the card".) `install.sh`
installs it only with `--with-fb`: a kext with a personality in
the `IOFramebuffer` category is probed for the card's display at every boot, enabled or not, at the moment described
above. Its first run should be a deliberate step of its own, with the machine's owner at the screen.

An `IOFramebuffer` on the card's `IOPCIDevice`, in the `IOFramebuffer` match category with a probe score above
Apple's firmware framebuffer (`IONDRVFramebuffer`). **Its C++ class name is `ArcXeIntelFramebuffer`, which contains
"Intel" on purpose**: CoreDisplay turns IOPresentment on for the display only when some registered `IOFramebuffer`
is named for Intel, AMD, NVIDIA or Apple's paravirtual GPU, and Apple's `IONDRVFramebuffer` is none of those
(section 9, "ArcXe 0.14.0"). So putting this framebuffer in the seat is what lets the display pipe ever carry a
frame on this machine; nothing else here does.

With `arcxefb=1` it starts only if:

1. the boot console (`PE_Video`) is 32 bits per pixel with a sane width, height and pitch (`arcxefb_check_console`);
2. ArcXe is on the same card and its read of the display engine shows a linear XRGB8888 primary plane of the
   console's size and stride, scanning out of a CPU-physical address inside one of the card's memory BARs
   (`arcxefb_check_engine`).

**The console's own base address is not used.** On the A750 under macOS 26.6.1 `PE_Video.v_baseAddr` is a kernel
virtual mapping (`0xffffffee...`), not a physical address, and nothing in the device tree records the physical
framebuffer base early (IONDRVFramebuffer reaches it through the firmware's GOP driver). The only trustworthy
source is ArcXe's engine read, where the plane's page is followed through its global-GTT entry into video memory
and out through BAR 2. So ArcXeFB publishes the address ArcXe read and does not start without it: at boot it waits
up to 45 s (config `arcxefb-wait-ms`) for ArcXe's bring-up, which keeps off the card for about 20 s first. If ArcXe
never answers, shows no running pipe, or the plane does not match, `start()` returns false and `IONDRVFramebuffer`
takes the device: the firmware's picture is never left without a driver.

Two prerequisites on this machine, both the owner's (boot arguments, which this project never changes): `arcxefb=1`
to enable it, and `gfxrst=4`, without which WhateverGreen (loaded here) copies the boot screen out of the old
framebuffer's mapping when a new framebuffer opens and panics; ArcXeFB refuses to start if WhateverGreen is loaded
without it.

**A console on another display adapter (0.3.0, `arcxefb=2`; run in the test VM on 2026-11-28).** In a virtual
machine with the card passed through, no firmware lights the card and the boot console is the emulated adapter's
(on the test VM QEMU's VMware SVGA adapter: 2560 x 1600 in its BAR 1 at `0x80000000`; [TEST-VM.md](TEST-VM.md)),
so the console is in none of the card's BARs and the checks above say no. With `arcxefb=2`, and only then, the
framebuffer also takes a console that lies wholly inside one memory range of another PCI display adapter
(`arcxefb_check_console_on`; the ranges are IOPCIFamily's records, nothing is read from the adapter), provided
that adapter has no framebuffer of its own yet. It still sits on the card's PCI device, so the registry has what
it has where the firmware lit the card: one framebuffer whose name says Intel, under the card, beside ArcXe, its
AGDC object and its accelerator, which is what the GPU wrangler, CoreDisplay and IOPresentment key on (section 9).
What keeps Apple's `IONDRVFramebuffer` from driving the same memory from the adapter's own PCI device is a second
class of the kext, `ArcXeConsoleHolder`: a plain `IOService` matched on display adapters in the `IOFramebuffer`
category with a score above Apple's, which declines on every Intel adapter and wherever the console is not, and
whose `start()` waits (10 s at most) until `ArcXeIntelFramebuffer` has published that very console; if that
declined or does not come, the holder declines and IOKit hands the adapter to Apple's framebuffer as if the kext
were not installed. The display engine has no part in such a picture: ArcXe is not asked about a plane, and
ArcXe's display pipe takes its destination from five properties the framebuffer sets (`arcxe_bridge.h`), after
checking the range against the other adapter's memory itself (`ArcXe::bootPipeMapForeign`, ArcXe 0.15.0).

Once started it offers one mode (the firmware's), a 60 Hz timer for vblank, a software cursor, and accepts and
drops colour tables. It has no EDID, so macOS sees an unknown display. Sleep is not supported: after wake nothing
re-lights the panel. It writes nothing to the display engine. Mode setting is ArcXe's (section 3a). Since 0.5.0
this framebuffer takes the monitor's modes and EDID from ArcXe once ArcXe has lit the monitor itself in the
adopted picture's memory, and has ArcXe set the mode macOS chooses (section 3a, "On a PC").

## 3a. Mode setting (ArcXe 0.17.0, 0.18.0): the card's own output, lit by the driver

Until 0.17.0 nothing in this project wrote a register of the display engine: a picture was adopted, never made.
In a virtual machine nobody makes one (the card's firmware never runs), so its outputs stayed dark. The code
under `kexts/ArcXe/core/` named `xe_display*.c`, `xe_dp.c`, `xe_edid.c` and `xe_vbt.c` is the display engine's
driver for one case: **pipe A, one DisplayPort output (single stream, 8b/10b, up to HBR3), one linear XRGB8888
plane, the pipe's scaler when the framebuffer is not the mode's size.** It is ported from Linux v6.12's i915
display code; each file names the functions it follows. The register offsets are written out in `xe_display.h`
(i915's display headers do not compile outside Linux and are not vendored).

**How it was written.** The same card and monitor were first run under Linux (the reference VM of
[TEST-VM.md](TEST-VM.md)) and read out: every non-zero display register (`/dev/mem` on BAR 0, 4,454 of them),
i915's debug log of the output being switched off and on, its power domain and watermark state, the
configuration table and the EDID. The port was then written against that: the model's tests compare the
registers a mode set leaves with the ones Linux left (below), and the first run on the card under macOS lit the
monitor.

**The pieces, in the order a mode set uses them:**

| File | What it does |
|---|---|
| `xe_display_hw.c` | The engine below a mode (`icl_display_core_init`): the reset handshake, power well 1 with its fuse waits, the core display clock (one 1305.6 MHz PLL whose output is "squashed" to one of thirteen frequencies, `dg2_cdclk_table`), the data buffer's slices, the memory bus credits, the wait for the PHYs' calibration, two workarounds, power well 2, hot-plug detection. And the configuration table, read through the card's SPI registers (`spi_oprom_get_vbt`): in a virtual machine the option ROM is hidden, the flash is not |
| `xe_vbt.c` | That table's general definitions block: which ports are wired, DisplayPort or HDMI, the AUX channel, the lane count, and **lane reversal**. On the A750 this was written with, every port's lanes are reversed; a port programmed without that bit sends training patterns the monitor never locks to. Without a table the ports are assumed straight, and the log says so |
| `xe_dp.c` | The AUX channel (`intel_dp_aux_xfer`: a message in five data registers, the hardware's own time-out, retries on a deferred or garbled reply), DPCD reads and writes, the receiver's capabilities (with the extended field a DisplayPort 1.4 monitor hides its real rates in), the EDID over I2C-over-AUX with the segment pointer for blocks beyond the second; the port's PLL in the Synopsys PHY from i915's four tables (`dg2_dp_*_100`); link training as the specification orders it (clock recovery with pattern 1, equalisation with pattern 4, 3 or 2, the receiver's requests for more swing and pre-emphasis followed through `_dg2_snps_trans`) |
| `xe_edid.c` | The base block's detailed timings and name, a CTA-861 extension's detailed timings and a few numbered ones, a DisplayID extension's type I and VII timings. Not standard timings (they need the CVT formulas) |
| `xe_display.c` | Detection; the choice of mode and of link (the lowest rate and fewest lanes that carry it, as Linux chooses; the next ones if that does not train); the framebuffer (video memory the CPU reaches, mapped into one fixed 64 MiB range of the global GTT that is re-pointed at each new framebuffer); the sequence (`hsw_crtc_enable`, `tgl_ddi_pre_enable_dp`): PLL, the port's lane power, transcoder clock, DDI function, training, link ratios, timings, scaler, pipe workarounds, watermark level 0 and the plane's share of the data buffer, transcoder on, plane on; and the way back in Linux's order, which also takes a pipe over that a firmware lit |

**What is deliberately less than Linux.** No reference counting of power domains (one output, known needs).
No DMC firmware, so no DC power states; only watermark level 0 (the deeper levels serve those states). The
core clock is changed only with every pipe off. Every mode set is a full one: dark, then lit (about 0.1 s of
register work; the monitor takes its own time to show a picture again). No interrupts: the vertical blank is not
taken, and the hot-plug pins are looked at (when somebody asks; four times a second with `display-hotplug=1`,
below). No gamma or colour matrix. 8 bits a colour unless 10 is asked for.

**The kext's side** (`ArcXe.cpp`, "mode setting"). `display=1` in `/Library/ArcXe/config` lights the first
DisplayPort monitor at its preferred mode after a bring-up that reached level 4 (a framebuffer needs the video
memory manager), inside the traced attempt, so that the boot guard covers it. It does this only where no
firmware lit the card: a firmware's pipe is the picture `ArcXeFB` adopted, and it is taken over only by the
sysctl's word `takeover`. `sudo sysctl debug.arcxe_display=<words>` does the same by hand: `on`, a size with an
optional rate (`2560x1440@144`), `off`, `detect`, `check`, and with a mode `port=B`, `bpc=10`, `fb=2560x1600`,
`lanes=2`, `rate=540000`, `mirror`. The framebuffer is painted (bars, a ramp, a white edge on all four sides)
through a write-combining mapping of its own before the plane is switched on. `ioreg -r -c ArcXe -d 1` has the
state under `ArcXeDisplay` (the monitor, its modes, the link as trained, the framebuffer, counts), and
`tools/arcxe-report.sh` prints it.

`check` is what stands in for eyes: over half a second it asks whether the pipe counted frames, whether it
reported an underrun, and what the monitor says in its own registers (every lane's clock recovered, equalised
and symbol-locked, the lanes aligned, and "receiving a stream in sync"). It is run after every mode set.

**The mirror** (`display-mirror=1`, or the word `mirror`). In a virtual machine the desktop is on the emulated
adapter's screen, where `ArcXeFB` adopted it. With the mirror the framebuffer has that screen's size (the
pipe's scaler fits it into the monitor's mode with its shape kept: 2560 x 1600 becomes 2304 x 1440 in the
middle of 2560 x 1440), and a 60 Hz thread call copies the screen to it when it has changed: all of it after
the display pipe wrote a frame, the pointer's rows when only the pointer moved (the pointer is `ArcXeFB`'s,
composited in the screen's memory), all of it twice a second regardless, and fifteen times a second when no
display pipe writes the screen (the software compositor tells nobody). A copy of 2560 x 1600 takes about 2 ms
there. It is a second copy of every frame and a stop-gap: the end state is the framebuffer macOS sees being the
card's own ([DEVELOPMENT.md](DEVELOPMENT.md), "What is left", item 7a).

**On a PC: the firmware's picture taken over in place, and the framebuffer's modes (ArcXe 0.18.0, ArcXeFB
0.5.0).** Where a firmware lit the card, its framebuffer is the picture `ArcXeFB` adopted: IOFramebuffer,
WindowServer, the pointer and the display pipe all have that memory mapped. So this driver's own picture goes
*there*:

- *The place.* `arcxe_core_display_boot_place` gives where the firmware's plane scans out from (on the A750 PCs:
  video memory 0) and how much the memory manager kept out of use with it (the plane rounded up to 2 MiB, and
  16 MiB more: 32 MiB for 2560 x 1440). A mode set with `fb_fixed` maps the display's range of the global GTT onto
  that memory instead of allocating any, and never frees it. A framebuffer that does not fit is refused before
  anything is touched.
- *The take-over* (`display-takeover=1` with `display=1`, or the sysctl's word `takeover`): the engine is brought
  up beside the running pipe as Linux does it, the monitor's EDID is read, the firmware's pipe is switched off in
  order and the monitor lit again at the desktop's size (the monitor's mode of that size; its preferred mode with
  the pipe's scaler where it has none), with the framebuffer's rows where they were. Nothing is painted; the
  desktop is on the screen again after the dark of one mode set. A port whose AUX channel had power keeps it at
  detection: on this display engine a DisplayPort link holds that power while it is lit. At boot it is done only
  in place; if the mode set fails it is tried once more, and after that the screen stays dark until a restart
  (the firmware's own configuration cannot be put back), which is the risk of this setting.
- *The join* (`display-modes=1`, or the word `modes`). ArcXe calls `ArcXeFBDisplay` on the framebuffer with the
  monitor's list of modes (timings included), its EDID and the place (`arcxe_bridge.h`). `ArcXeFB` checks that it
  is the picture it has (`arcxefb_display_check`), and from then on offers the monitor's modes instead of its one
  (`arcxefb_modes.h`: those ArcXe says can be lit, whose framebuffer fits the place, each timing once; display
  mode `0x1000 + n` is the monitor's mode n), answers DDC with the EDID (`hasDDCConnect`, `getDDCBlock`), and
  calls the connection-change interrupt IOGraphics registered. macOS then reads the display anew, as after a
  hot-plug: a named monitor with its sizes and refresh rates.
- *When macOS is told.* A WindowServer that starts while the list changes under it aborts: CoreDisplay still
  holds the adopted mode's number, asks about it, and asserts when the framebuffer has no such mode
  (`build_mode_list_if_needed`, macOS 26.7.3; seen at every start of one boot). So the adopted mode's number
  stays answered after the change (as the mode that was lit then; it is not listed), and at boot ArcXe tells
  the framebuffer only five seconds after the display pipe's first frame, when WindowServer composites and its
  displays are built (a minute after the bring-up where no frame comes). The change then reaches it as a
  monitor being plugged in does. A WindowServer that starts later, with the monitor's modes in place, finds a
  consistent list.
- *A mode set by macOS.* `setDisplayMode` goes to ArcXe (`ArcXeDisplaySetMode`), which sets the monitor's mode of
  that number with a framebuffer of the mode's own size at the same first byte. When the size changes, the plane
  stays off until the display pipe has the new size, the AGDC object answers with it and the memory is black.
  A mode that does not light is answered with an error after the mode before it was lit again. IOFramebuffer
  asks for the aperture after every mode set and maps it anew; its address never changes. The pointer is taken
  off the screen for the length of the mode set. The vertical blank timer runs at the lit mode's rate.
- *What it is not.* The framebuffer never moves, so in a virtual machine (the console on the emulated adapter)
  none of this applies and the mirror remains. No mode larger than the place holds. A bring-up by hand is refused
  while the desktop is on such a picture, and `off` is too. Sleep is still not handled.

**A second monitor (ArcXe 0.19.0, ArcXeFB 0.6.0; config `display-heads=2`).** Three things had one of
everything and now have two: the display engine's driver (a second *head*), macOS's side (a second framebuffer),
and the display pipe (a second screen to copy frames to).

- *The second head is pipe C, not pipe B* (`core/xe_display.c`). Head 0 stays pipe A, where a firmware puts its
  picture. The reason is the data buffer: on this card pipes A and B share slices 1 and 2, one each when both run
  (Linux's `dg2_allowed_dbufs`), so lighting B would halve A's share under a running picture, which Linux does in
  step with the vertical blank. Pipe C has slices 3 and 4 behind a memory bus of their own whether A runs or not,
  and a plane's blocks are numbered from its own bus's first slice (`mbus_ddb_offset`): the same numbers on both
  pipes. So a second monitor comes, changes its mode and goes **with nothing of the first one's changing**: its
  own port and PLL (each port has a PHY and a PLL to itself), its own pipe power well, its own two slices, its
  own 64 MiB range of the global GTT. What was not tried: three monitors, or two with one on pipe B.
- *The one thing the heads share is the core clock*, which must carry the faster of the two pipes. With every
  pipe off it is set to what the mode needs, as before. Under the other head's running pipe it is only ever
  raised, the way Linux raises it on this card: the squasher's waveform is rewritten with the PLL locked
  (`intel_cdclk_can_squash`, `_bxt_set_cdclk`; with Wa_15010685871 the squasher is switched off for an instant
  first, which is the full clock, never less). It is not taken down again until every pipe is off.
- *A port belongs to one head.* A mode set names a head; with no port named it takes the first monitor the other
  head has not lit. A take-over in place now lights **the port the firmware's picture was on**
  (`xe_display_boot_port`, from the firmware's transcoder), so that with two monitors plugged in the desktop
  stays on the screen it was on; the other monitor is the second head's.
- *The second head's framebuffer has a place of its own.* Head 0 on a PC lives in the firmware's framebuffer
  (above). Head 1 has nothing of the kind, so it is given one (`xe_display_place`): video memory the CPU
  reaches, kept until the display engine is given up. Every mode of head 1 is set with `fb_fixed` there, so its
  framebuffer driver has one address for every mode, exactly as head 0's has. Where a framebuffer driver is to
  have that screen, the place is decided **before the card is touched**: 32 MiB (3840 x 2160 fits) right behind
  what the memory manager keeps for the firmware's framebuffer (one formula for both,
  `arcxe_display_boot_fb_keep`), which the core is told to keep out of use at the bring-up
  (`ArcXeOptions.displayPlaceOffset`; a range that is not free memory the CPU reaches is not kept, and the second
  monitor is then not lit). By hand, without a second framebuffer, the place is allocated when it is first
  wanted, sized for the monitor's largest mode (16 to 64 MiB).
- *macOS wants one `IOFramebuffer` for each display, and wants it there when WindowServer starts.* CoreDisplay
  makes its displays, and IOPresentment its display pipes, from the framebuffers there are then. So with
  `display-heads=2` ArcXe asks ArcXeFB early at boot, before it makes the AGDC object, for a second framebuffer
  (`ARCXEFB_FN_SECOND_HEAD`): the first one makes a second object of its class on the same PCI device, by hand
  (`attach`, `start`; IOFramebuffer's own `start` registers it). That one adopts no picture, is not the console,
  and answers "nothing connected" (`kConnectionCheckEnable` 0), which is what every port of a card without a
  monitor is to IOGraphics: an offline framebuffer, asked for little (one placeholder mode that is never set).
  **But it must have video memory from its first moment.** CoreDisplay maps every framebuffer's video memory
  (`getVRAMRange`) while WindowServer starts, connected or not, and a framebuffer it cannot map is dropped for
  the life of that WindowServer: the first try on a card ended with "Failed to create FB 2 of 2 (Failed to map
  VRAM)", the connection closed again, and a monitor that was lit, handed over and "online" to IOGraphics with
  nobody in user space to hear of it. So the request for the second framebuffer says where its screen will be
  (the place above), and it publishes that memory at once. The two framebuffers declare no dependency
  (`IOFBDependentID`): each has a controller of its own in IOGraphics, so a connection change of the second is
  processed for the second alone.
- *When it goes online.* After the take-over ArcXe lights a second monitor on head 1, black, and (five seconds
  after the display pipe's first frame, with the first framebuffer's modes) tells the second framebuffer what it
  tells the first: the monitor's modes, its EDID, and the screen (the place: its address in BAR 2, its
  capacity, the size lit). The framebuffer takes that if it is the memory it was made with
  (`arcxefb_display_check_second`), maps it for its pointer, and calls the connection-change interrupt. To
  IOGraphics and WindowServer a monitor has been plugged in. Its modes are then set through ArcXe as the first
  one's are (`ArcXeDisplaySetMode` now names its head; a mode set darkens that head's pipe only).
- *The display pipe gets a second screen.* The AGDC object's answer to attribute 0x980 lists both framebuffers;
  IOPresentment hands a pipe client the framebuffer's place in that list (selector 0), and attributes 0x921 and
  0x711 are asked with it. Pipe 1 copies its frames into head 1's place (`screenAttachSecond`), with the second
  framebuffer's pointer on them. Until the second monitor is lit, pipe 1 has no destination and its end point
  answers with the first one's size (an end point must have one).
- *What it is not.* Without `display-hotplug=1` (below) the second monitor must be plugged in at boot, and one
  that is unplugged stays "connected" to macOS. Without `display-heads=2` nothing of this exists and the driver is
  0.18.0's. In a virtual machine (the console on an emulated adapter) there is no second framebuffer: only the
  sysctl's `on head=1`, which shows the test picture.

**Hot-plug (ArcXe 0.20.0, ArcXeFB 0.7.0; config `display-hotplug=1`).** A monitor may go and come while macOS
runs: the head that showed it goes dark and macOS loses that display; a monitor that is plugged in, the same or
another, into the same port or another, is lit by a head that shows nothing and macOS gains a display. With
`display-heads=2` that includes the case 0.19.0 could not do: a boot with one monitor and a second one plugged in
later.

- *No interrupt is taken.* The card latches what its hot-plug pins do, for a driver that asks: where each pin is
  now (`SDEISR`), and for each pin whether it saw a long or a short pulse since it was last asked (two sticky
  bits a pin in `SHOTPLUG_CTL_DDI` and `SHOTPLUG_CTL_TC`, cleared by writing them back, which is how Linux's
  `icp_irq_handler` reads them inside its interrupt). `xe_display_hpd_look` is that: a few register reads, and a
  write only when something was latched. A card that has dropped off the bus reads all ones, which is no look
  at all: nothing is concluded from it, least of all that every monitor was unplugged. A thread call makes one look every 250 ms once the first framebuffer has
  its monitor's modes. Taking the display engine's interrupt instead would mean the driver's interrupt handler
  owning the display's interrupt registers, which it deliberately leaves alone (level 7, "A guard Linux does not
  have"); a quarter of a second is nothing against the time a monitor takes to show a picture.
- *What a look means* is decided in `arcxe_hotplug.h`, plain C that the host tests run without a card. For a head
  that shows a monitor: its pin low at four looks in a row, a second, is **gone** (less is not enough: a monitor
  that wants to be read anew, or one that is waking, takes its pin away for a moment); its pin low for less and
  back, or a long pulse latched with the pin up, is **read anew**; a short pulse is the monitor asking to be looked at, and its **link**
  is checked. For a head that shows nothing: a port no head shows whose pin was up at two looks in a row
  **comes** to it. A head takes the port it showed last when that one has a monitor again, so that a monitor
  that is plugged back in is the macOS display it was; otherwise the lowest free port. A monitor that could not
  be lit (HDMI, no EDID, a link that does not train) is tried again after five seconds, then ten, doubling up to
  ten minutes, and at once after its pin has been down; the log says it once. A head that is lit and has no
  framebuffer to tell (a second monitor lit by hand) is left alone, and so is its port.
- *One port is read, not all of them* (`xe_display_detect_port`). A look at every port would read every list of
  modes anew under a framebuffer driver that knows its monitor's modes by their place in the list. What a port is
  known to have is replaced only by what was found there, with one exception: a port a head has lit whose monitor
  is plugged in and does not answer (it is waking, or its AUX channel is busy) keeps what was known, for three
  looks; then it counts as gone. Whether what is there is the monitor that was there is its EDID, every byte of
  it, as one number (`xe_display_monitor_key`).
- *Gone.* ArcXe tells the head's framebuffer driver (`ARCXEFB_FN_UNPLUGGED`), which answers "nothing connected"
  from then on (`kConnectionCheckEnable` 0) and calls the connection-change interrupt IOGraphics registered: the
  very path that takes the second framebuffer online, the other way. Then the head is switched off in order (its
  pipe, port, PLL, pipe power, its slices of the data buffer; the monitor is not asked to sleep when its pin says
  it is not there). Three things stay as they are: the head's place in video memory, the display pipe's mapping
  of it, and the framebuffer's lists and memory, so that a WindowServer that still asks about a mode of a display
  it is taking away gets an answer. A mode set on a framebuffer whose monitor is gone is answered "offline"
  without touching the card.
- *The last display is not taken away.* macOS does not survive having no display. When the first monitor's
  cable was pulled a second after the second one's, CoreDisplay put a virtual display in their place, SkyLight
  logged "Incoherent display update!" and aborted WindowServer (`abort_for_bad_display_update`, macOS 26.7.3),
  which ended the login session; with one display left, the same unplugging is a reconfiguration like any
  other. So a head whose monitor goes while it shows the only display macOS has goes dark like any other, and its
  framebuffer driver is told nothing (`arcxe_hotplug_is_last`; the head's report says "unplugged, and macOS not
  told"). macOS keeps a display it draws on and nobody sees, as 0.19.0 kept every display. It ends one of two
  ways. The monitor comes back: the mode it had is set again in the same memory, which has the desktop in it,
  and macOS never hears of any of it. Or another head shows a monitor first: then macOS has that display, and at
  the next look it is told that the first one is disconnected. If it is another monitor that comes to the dark
  head itself, the framebuffer driver takes its modes in place of the old ones with the display connected
  throughout, which is how its first monitor replaced the adopted picture.
- *Come.* The port is read. The same monitor (by its EDID) is lit at the mode it had, another at its preferred
  mode, or at the first of its list that can be lit and fits the head's place when that one does not; always in
  the head's place, so the address of the screen never changes for anybody. The place is made black, the display
  pipe and the AGDC object are told the size, the plane is switched on, and the framebuffer driver is handed the
  monitor as at its first word (`ARCXEFB_FN_REPLUGGED`: modes, EDID, the screen). It checks that the screen is
  the memory it has had all along (`arcxefb_display_check_place`), takes the new lists in place of the old,
  answers "connected" and calls the interrupt. Where the lists change, the rule of 0.18.0 holds: not within five
  seconds of a WindowServer opening its connection. And a display mode number that the new list does not have,
  which the monitor before may have had, answers as the mode that is lit, as the adopted mode's number has since
  0.18.0: CoreDisplay asserts on a number it still holds and the framebuffer no longer knows. A mode is asked
  for by its place in a monitor's list, so both kexts count the monitors a framebuffer was told of
  (`ArcXeFBDisplay.sequence`, interface version 3) and a request names the count of the list it means: one
  that was made of the monitor before, and waited behind the plugging, is answered "offline" and sets nothing.
  If the framebuffer driver does not take the monitor, the head goes dark again and everything ArcXe keeps of
  the head is put back to what that driver still has.
- *The second head's first monitor* (a boot with one monitor, `display-heads=2`) comes the way it does at boot:
  `displayLightSecond` on the port whose pin came up, then the first word to the second framebuffer, which has
  been offline and mapped since WindowServer started.
- *A link that is lost.* A monitor that pulses its pin has DPCD 0x200 to 0x205 read (`xe_display_link_check`:
  the interrupt vector, acknowledged; lane status; alignment). If it says a lane lost its lock, the head's mode
  is set again, which trains the link anew: a full mode set, dark for its length, in the same memory with the
  same picture, and macOS is told nothing. Linux retrains without a mode set; this driver has one proven way to
  train a link and uses it. Three times within half a minute at most, so that a monitor that reports loss again
  and again is not lit again and again (it is looked at once more when the half minute is over); a link that
  will not train is a monitor that is gone, and since its pin is up it comes again at once, as a monitor plugged
  in.
- *The driver's end.* The thread call that looks can be in the middle of a mode set when the driver is told to
  stop. `thread_call_free` succeeds on a call that is still running, so the stop waits for a count of running
  looks to reach zero before it frees the lock they take.
- *What it is not.* Not for the virtual machine's mirror, nor for a head whose framebuffer has no monitor's
  modes (`display-modes=1` is where it starts). A boot with no monitor at all is not helped: the first
  framebuffer adopts the firmware's picture, and a firmware that lit nothing leaves none. A monitor whose
  preferred mode does not fit the head's place (5K on the second head's 32 MiB) gets the first of its modes
  that does. (HDMI was not driven then; since 0.23.0 it is, below.) `sudo sysctl debug.arcxe_display=hotplug` makes one look by hand;
  `="unplug head=1"` treats that head's monitor as unplugged (its pin is taken for low) until `=replug`, which
  is how the whole path is run without a hand on a cable. `ioreg -r -c ArcXe -d 1` has `ArcXeHotplug`: whether
  the pins are looked at, which are up, the two control registers, and counts of what was done.

By hand (`sudo sysctl debug.arcxe_display=...`), on any machine whose first head is this driver's: `on head=1`
lights the next free monitor on pipe C with the test picture (black, if ArcXeFB's second framebuffer is there
to be drawn on), `2560x1440@144 head=1`, `check head=1`, `off head=1`, and `modes head=1` hands a lit second
monitor to the second framebuffer. `ioreg -r -c ArcXe -d 1` has the second head under `ArcXeDisplaySecond`.

**HDMI (ArcXe 0.23.0).** The card's configuration table names the board's connectors. On the A750 this was
written with it has four: ports A, B and D are DisplayPort (A also "HDMI", a dual-mode DisplayPort connector), and
port C is **HDMI only**, which until 0.23.0 was logged as "not driven by this driver". Now a port the table calls
HDMI only is driven as HDMI; a DisplayPort connector still takes only a DisplayPort monitor (an HDMI monitor through
a passive adapter on one is not looked for).

- *What a monitor on it says comes over its DDC pins*, an I2C bus the card's GMBUS controller drives
  (`core/xe_gmbus.c`, after Linux's `intel_gmbus.c`): the EDID at 0x50 behind the segment pointer at 0x30, block
  by block, through the same assembly the AUX channel's EDID uses (`xe_dp_edid_assemble`). Which pins are the
  port's is the table's entry (`ddc_pin`, which a discrete card uses as it is), else the port's own (1 to 4, 9 for
  TC1). The controller is polled, as Linux polls it where it has no interrupt. An HDMI port has no AUX channel,
  and its AUX power is never asked for.
- *The EDID's CTA extension says what kind of monitor it is* (`core/xe_edid.c`): HDMI Licensing's vendor block
  makes it an HDMI monitor and gives its TMDS limit, HDMI Forum's block a limit above 340 MHz and whether it has
  status registers (SCDC). A monitor without HDMI's block is a DVI one, which without a limit of its own is taken
  at single-link DVI's 165 MHz (`intel_hdmi_max_tmds_clock`).
- *The clock is the PLL's, and Linux has only 44 settings for it.* There is no link to choose. The port's PLL
  (the Synopsys PHY's MPLLB) runs at the TMDS clock, which at 8 bits a colour is the pixel clock, and Linux v6.12
  does not compute its dividers for HDMI: it has a table of 44 settings (`dg2_hdmi_25_175` to `dg2_hdmi_593407`)
  and refuses every other clock. So does this driver (`core/xe_hdmi.c`: the same register words, generated from
  Linux's file and each checked by Linux's own formula for the clock a setting gives). The 2560 x 1440 at 60 Hz
  of a reduced-blanking timing (241.5 MHz), 1080p (148.5), 720p, 480p and 640 x 480 are among them; a 2560 x
  1440 at 60.000 Hz of 241.7 MHz, say, is not, and such a mode is not offered to macOS.
  Until ArcXe 0.30.0 the highest was also this driver's own: no TMDS clock above 340 MHz. Since 0.30.0 a clock
  that is not in the table is computed, and a clock above 340 MHz is scrambled (below: "HDMI 2.0").
- *HDMI mode to an HDMI monitor, DVI mode to a DVI one.* To a monitor with HDMI's vendor block the transcoder
  sends HDMI, as Linux does: the general control packet (empty: nothing to say at 8 bits a colour) and an AVI
  infoframe (`xe_hdmi_avi_infoframe`, after `drm_hdmi_avi_infoframe_from_display_mode`): RGB, the mode's CTA
  number and its picture aspect, and full range, which is what macOS composites. Full range is said outright
  (Q = full) where the monitor lets the range be chosen (its video capability block's QS) or where it is the
  mode's default anyway (an IT timing, 640 x 480); otherwise Q stays "default", as CTA-861 requires. Without an
  infoframe some monitors guess the range anew all the time. To a DVI monitor (no HDMI block), or by hand
  (`dvi` in the sysctl), DVI mode: TMDS with no data islands at all. No audio, no deep colour (8 bits a colour
  only: deeper would be a faster TMDS clock).
- *Lit in Linux's order for HDMI*, which is not DisplayPort's (`light()` in `core/xe_display.c`;
  `intel_ddi_pre_enable_hdmi`, `intel_enable_ddi_hdmi`): the PLL at the mode's clock, the port's lane power, the
  transcoder's clock from the port's PHY, every data island off and then the ones this monitor gets written
  (`hsw_set_infoframes`, `hsw_write_infoframe`: the AVI infoframe's 32 bytes with its enable off, then its
  enable), the transcoder's DDI function in HDMI or DVI mode with the sync polarities; the timings, pipe, plane and
  watermark as for DisplayPort (no link ratios: TMDS has none); the transcoder enabled; and only then the port:
  a monitor that can scramble is told to stop where somebody left it scrambling (SCDC 0x20), every lane's
  transmitter at **the table's row for HDMI** (the port entry's `hdmi_level_shifter_value`, which Linux takes as
  it is on this display version; the last row, the strongest, where the table gives none; `level=<0..9>` in the
  sysctl by hand), and the port's buffer, with the board's lane reversal, which must leave idle within 1.2 ms. Off
  is the same as DisplayPort's but for the data islands and the AUX channel.
- *Checked without a link.* DisplayPort's check reads the monitor's lane status over AUX. TMDS has nothing like
  it below 340 MHz: the check is that the pipe counts frames without an underrun and the port's buffer is out of
  idle, and, where the monitor has status registers, what it says it locked to (SCDC `Status_Flags_0`: the clock
  seen, channels 0 to 2 locked), which is read and reported, not judged. A short pulse on an HDMI port's pin has
  no link to check.
- *A pin that stays low.* Linux, and this driver, read an HDMI port only while its hot-plug pin is up. For a
  monitor whose pin does not come up, the sysctl's `force port=C` takes that pin as up (as Linux's connector
  forced "on"), `unforce port=C` takes it back, and `detect port=C` reads that one port anew; none of the three
  for a port a head shows. From the boot on, `display-force-port=<1..5 for A, B, C, D, TC1>` in the config does
  the same for one port. On the A750 this was written with, port C's pin (SDEISR bit 18) has never been seen up,
  with two different HDMI monitors on it, while its DDC pins answer and a head lit on it reaches the monitor: that PC
  runs with `display-force-port=3`. A forced port's monitor is taken as gone only when its EDID stops answering.
  Since ArcXe 0.30.0 no port has to be named: an HDMI port whose pin is down is asked over its DDC pins (below:
  "An HDMI monitor found over DDC").

**A third monitor (ArcXe 0.23.0, ArcXeFB 0.9.0; config `display-heads=3`).** A third head, a third framebuffer,
a third screen for the display pipe, each the second's done once more.

- *The third head is pipe D*, and the data buffer is why its arrival changes something of the second's. Pipes C
  and D share slices 3 and 4 behind their memory bus; with both running Linux gives C slice 3 and D slice 4
  (`dg2_allowed_dbufs`). This driver does so **always**, whether the other runs or not: head 1 has slice 3 (blocks
  0 to 1023 of that bus), head 2 slice 4 (1024 to 2047), so neither's share has to shrink under the other's
  running picture, which is what kept the second head off pipe B. Half a pair is plenty: a level-0 watermark of
  2560 x 1440 at 240 Hz takes a few dozen blocks. Head 0 keeps slices 1 and 2. The cursor's 32 blocks are at the
  top of each head's own. The core clock carries the fastest of three pipes, raised under running ones as before.
- *Which monitor a head takes* when it is told none (`xe_display_auto_port`): the first in port order that no
  other head has, **DisplayPort before HDMI**. So the two DisplayPort monitors that `display-heads=2` put on heads 0
  and 1 stay there, and an HDMI monitor beside them is the third; with one DisplayPort monitor the HDMI one is
  the second. The firmware's port still goes first for head 0.
- *Its framebuffer.* ArcXe asks ArcXeFB for it as for the second (`ARCXEFB_FN_SECOND_HEAD`, request version 2,
  which names head 2; head 1 is still asked for with version 1, so that a mismatched ArcXeFB still makes the
  second), early at boot, only once the second was made: the AGDC object lists them in order and pipe `n` is
  framebuffer `n` of that list, so a gap would point a pipe at the wrong screen. Its screen is the 32 MiB right
  behind the second's: the core keeps both from the bring-up on (`ArcXeOptions.displayPlaceBytes` is 64 MiB, and
  `xe_display_kept_place` gives head `h` its `h`-th part). The AGDC object's answer to attribute 0x980 names
  three framebuffers (masks 0xe, counts 3); a pipe client chooses among three pipes.
- *The rest is the second head's, with a head number*: `displayLightHead`, `displayJoin`, `screenAttachHead`,
  hot-plug's heads (a further head's first monitor comes as at boot), flips and the cursor plane on pipe D,
  `ArcXeDisplayThird` in the registry, `head=2` (or `third`) in the sysctl.

**HDMI 2.0: above 340 MHz, and any clock (ArcXe 0.30.0).** What kept an HDMI monitor at 4K and 30 Hz.

- *Above 340 MHz the stream is scrambled and the clock lane runs at a fortieth of the bit rate*, and the monitor
  must be told both before the port sends (`light()` in `core/xe_display.c`, after Linux's
  `intel_hdmi_handle_sink_scrambling`): SCDC register 0x20 over the port's DDC pins (scrambling on, the 1/40
  ratio), then the transcoder's DDI function with `HDMI_SCRAMBLING` and `HIGH_TMDS_CHAR_RATE`, then the port's
  buffer. A mode is offered above 340 MHz only to a monitor whose EDID has HDMI Forum's block with a limit above
  it and status registers (`xe_hdmi_max_tmds`), and never above the 600 MHz this port sends
  (`XE_HDMI_SOURCE_MAX_TMDS`). At or below 340 MHz nothing is scrambled, as Linux does for a monitor that does
  not ask for it. DVI by hand is refused above 340 MHz.
- *A monitor that was asleep forgets what it was told.* The first scrambled mode set of a sleeping 4K monitor
  left it with a picture it could not read: its status said the clock was seen, its register 0x20 read zero. So
  after the buffer is on the register is read back (after 50 ms, then three times 100 ms apart); a monitor that
  does not have what it was told is told again with the buffer off for the time of the telling
  (`scdc_retold` counts it). Afterwards a head that scrambles is looked at every two seconds as a short pulse
  on its pin would have it looked at (`xe_display_hpd_look`), and `xe_display_link_check` finds a monitor whose
  register has gone back to zero while it says it sees the clock: the head is set again, as a DisplayPort link
  that was lost is trained again. A monitor that sees no clock is asleep or shows another input; a mode set would
  tell it nothing, so it is left, and what it says is logged once, not every two seconds.
  Linux does the same on a hot-plug pulse (`intel_hdmi_reset_link`).
- *The clock is computed where the table has none* (`xe_hdmi_pll_compute` in `core/xe_hdmi.c`, after the
  computation later Linux has in `intel_snps_hdmi_pll.c`). The table's 44 settings are used as they are; any
  other clock from 25 to 600 MHz gets its dividers by the same search (the PLL's oscillator between 2.5 and 5
  GHz, a 16-bit fraction of the 100 MHz reference) and its charge-pump words from the curves Linux gives. Linux's
  arithmetic for those words, copied as it stands, does not give its own table's values (a negative slope read
  as unsigned, a factor that rounds to zero); evaluated in integers in the order the curves are defined, it gives
  39 of the 44 table settings word for word and for every whole kHz from 25 to 600 MHz the exact clock by
  Linux's own formula for what a setting runs at (`tests/host/test_hdmi.h` checks both). So a mode such as
  2560 x 1440 at 60.000 Hz (241.7 MHz) is offered now, and 3840 x 2160 at 60 Hz in both of its timings (594 and
  533.25 MHz).
- *The mode's number.* The AVI infoframe names CTA's numbers above 64 only to an HDMI 2.0 monitor (4K at 50 and
  60 Hz are 96 and 97); `xe_edid.c` knows the numbers 17, 32 to 34, 64 and 93 to 97 beside the earlier ones.
- *Checked as before, and by the monitor's word*: the scrambler's status (SCDC 0x21) is read with the lock bits
  and reported (`check` says "HDMI 2.0 (scrambled, clock ratio 1/40)").

**An HDMI monitor found over DDC (ArcXe 0.30.0).** A port C whose pin stays low needed `display-force-port=3`,
and its monitor could not come or go while macOS ran. An HDMI monitor answers at address 0x50 of its DDC pins
whether or not the pin is up, so the pins' word has a second source (`xe_display_ddc_probe`,
`xe_display_hpd_live` in `core/xe_display_hw.c`): at boot, at every `detect`, and with hot-plug once a second,
each HDMI port of the board's table whose pin is down is asked for one byte; an answer makes the port "live" as
its pin would, and two looks without an answer (or at once, where the pin has just dropped) take that back. The
decisions are the ones the pins had (`arcxe_hotplug.h`): gone, come, read anew. A port whose pin works costs
nothing. `ArcXeHotplug` in the registry says what the pins themselves say and what was found over DDC. DisplayPort ports
are not asked: their pins work, and an AUX transaction to nobody takes its time-outs.

**A fourth monitor (ArcXe 0.30.0, ArcXeFB 0.11.0; config `display-heads=4`).** The card has four pipes and the
A750 four connectors; the fourth head is the one pipe that was left, B.

- *Pipe B shares slices 1 and 2 of the data buffer with pipe A*, which had both. A pipe's share is not changed
  under its running picture, so the first head has slice 1 alone from its first mode set where four heads are
  configured (`xe_display.split_ab`, `head_ddb`), and the fourth has slice 2. Without `display-heads=4` the
  first head keeps both, and a fourth head lit by hand is refused beside it until the first was switched off
  once.
- *The core clock carries the fastest of four pipes* (at least half the fastest pixel rate, at most 652.8 MHz),
  and a head's mode is refused where it would need more: four monitors of which one runs 4K at 60 Hz is within it.
- *Its framebuffer, screen and plane are the third's done once more*: `ARCXE_AGDC_EXTRA_FBS` is 3, the AGDC
  object names four framebuffers, the display pipe has four screens and 24 scanout slots, the hot-plug decisions
  four heads; `ArcXeDisplayFourth` in the registry, `head=3` (or `fourth`) in the sysctl.
- *Where the screens are.* Each further head's screen is 32 MiB of the memory the processor reaches, enough for
  3840 x 2160. On a card whose BAR 2 is 256 MiB (the test PC's: no resizable BAR) four screens are half of it,
  so that is where it stays; with 1 GiB or more of BAR, or `display-place-mb=<32..64>`, each is up to 64 MiB
  (5120 x 2880) as long as all of them stay within half the BAR (`arcxe_display_place_each`). The first head's
  place is at least 32 MiB now, whatever the firmware's picture took.

**Scaled and HiDPI modes (ArcXeFB 0.11.0, ArcXe 0.30.0).** macOS draws a "looks like 1504 x 846" desktop into a
3008 x 1692 framebuffer and has the display engine scale that to the panel's 3840 x 2160. The pipe's scaler did
this already for the sysctl (`fb=WxH`); what was missing was telling macOS.

- *Who makes the modes.* Not the driver. CoreDisplay (which carries what IOGraphics' user library did) makes the
  list of scaled sizes from its own tables, and installs each as a detailed timing in the framebuffer, if four
  things hold, each found by its absence: the framebuffer publishes `IOFBScalerInfo` (the scaler's largest
  source and what it can do: `publishScaler`); every mode's timing says `kIOScalingInfoValid`; the framebuffer's
  `validateDetailedTiming` accepts the timing **and fills in the description it was handed** (nominal size,
  refresh rate, depth: without them CoreDisplay's log says "scaleBase = 0 x 0" and drops the mode); and
  `setDetailedTimings` takes the list. A scaled timing is the monitor's own timing with `horizontalScaled` and
  `verticalScaled` set to the framebuffer's size, and its mode number, 0x80000000 and up, is macOS's own
  (`__reservedA[0]`).
- *What ArcXeFB accepts* (`arcxefb_modes.h`: `arcxefb_timing_check`, `arcxefb_scaled_check`, the core's rules):
  only a timing that is one of the monitor's modes, with a framebuffer the scaler can read (at most 5120 x 4320,
  shrunk by less than three in each direction), that fits the head's screen memory, at a pixel rate the core
  clock carries when the pipe reads the larger picture. Up to 256 timings a head are kept (macOS installed 30
  to 86 on the four monitors here).
- *Setting one* is the mode set there was with a framebuffer size beside it (`ArcXeDisplaySetMode.fbWidth`,
  `fbHeight`; link version 4): the plane reads the framebuffer, the pipe's scaler 1 fills the panel. Flips and
  the cursor plane go on as for any mode.
- *Which monitors get HiDPI sizes is macOS's choice.* It makes the doubled ("Retina") sizes by itself for a
  monitor it takes as dense, here the 4K one; for a 2560 x 1440 or 1920 x 1080 monitor it makes none, as on
  Apple's own cards, unless a display override in `/Library/Displays` lists `scale-resolutions` for it, which
  this driver now carries out. `arcxefbscale=0` among the boot arguments takes the scaler away from macOS.

**Leaving mirroring: a fault in WindowServer's cursor manager (macOS 26.7.3; found 2026-12-05).** With the 4K
HDMI monitor connected macOS mirrors all four displays at every login (the monitor's EDID has a CTA block, so it
counts as a television). Taking them out of mirroring one display at a time ended WindowServer in 9 of 32 starts
of the PC, always in the first such series after a start and never in some 370 rearrangements after it. The
crash reports differ (a release in a ColorSync dictionary's dealloc, in the dealloc of this project's command
buffer's `NSMapTable`, a message to an element of its `NSMutableSet`), but all are the same thing: a block that
`calloc` handed out as zeroed and that was not.

- *Why a block from `calloc` is not zero.* This macOS's allocator zeroes a small block when it is freed and
  `calloc` relies on that. Whoever writes into a block after freeing it leaves bytes that the next `calloc` of that
  size hands to someone else as zeroes (`calloc-after-free.c` in the readings shows it in twenty lines). A
  collection that keeps object pointers in such a block then releases the stray words when it is emptied.
- *Who writes.* `WS::Displays::CDCursorManager::rebuild_displays()` in SkyLight, run on every display
  reconfiguration. It empties a vector of mirror sets (64 bytes each: the master's id, its bounds, a vector of
  the ids that mirror it) and fills it again; for each master it remembers, in a map, a pointer to the element
  it just appended; then, for each display that mirrors, it appends that display's id through the remembered
  pointer. When a later master's append makes the vector grow, the earlier pointers point into the freed old
  buffer, and the ids' vector (three pointers) is written there. The vector keeps its capacity when it is
  emptied, so this happens only while it still grows: after a start with every display in one set (capacity
  one), the first arrangement with two or three sets of which an earlier one is mirrored by somebody. The freed
  buffer is 64 or 128 bytes; the stray pointers lie at 0x28 or 0x68 in it and point at a live four-byte block
  that holds a display's id, which is why every report faults on that id taken for a class pointer.
- *How it was found.* `lldb` on WindowServer over SSH (the PC's SIP allows it), allocation logging switched on
  in the running process (`turn_on_stack_logging`), and at the crash the history of the collection's blocks
  (`malloc_history`): the table and its arrays were this project's, freshly from `calloc`, and the block before
  had been the cursor manager's old buffer. The scripts (`dbg.sh`, `dbg.py`), a dump, the three histories and the
  function's disassembly are in `out/readings/display-outputs-2026-12-05/`. Zombie objects switched on in the
  running process did not help (RunningBoard's XPC decoding fails under them).
- *What avoids it.* Leaving mirroring in one change: every display becomes its own set while nobody mirrors,
  the vector grows to its full size with nothing written through the pointers, and no later arrangement of as
  many displays makes it grow again. `arcxe-displays unmirror all` (`tools/arcxe-displays.c`) does that: 14 of
  14 starts, each followed by three displays mirrored and taken out again one at a time, went on. Nothing in
  the driver can keep WindowServer from the fault, and nothing in the driver or the Metal bundle is part of it;
  a review of the bundle's shared state for a missing lock, done before the cause was known, found none.

**Tests** (`tests/host/test_display.h`, model in `tests/host/mock_display.c`). The model has the display
engine's registers behave (wells that come up, PLLs that lock, the flash, hot-plug pins) and a monitor behind an
AUX channel: its DPCD, its EDID (the real monitor's 384 bytes), and a training state machine that wants the
board's lane order, the rate and lane count it was told, the pattern the port is really sending, and levels the
test chooses. The model counts what hardware does not forgive. The tests: the EDID and table parsers with
damaged and random input; the arithmetic against Linux's numbers (link ratios 7040022/8388608 and
469334/524288, watermark 21 blocks and 1 line, core clock 204 MHz); a mode set whose 51 registers must be the
ones Linux left on the card; other modes and links, the scaler, a receiver that asks for more swing, a rate that
never locks (the next link is taken), late and garbled AUX replies, a PLL or power well or pipe that does not
come up (everything dark and given back each time), no table on a board with crossed lanes (nothing trains, and
that is said), a firmware's pipe taken over, the same in place (the framebuffer where the firmware's was, mode
after mode, nothing of it ever given to the allocator, an AUX channel's power left as found), and the
framebuffer driver's list of modes built from what the core hands over. With 0.19.0 the model has two monitors and
two pipes (A and C), and counts two more things hardware does not forgive: a core clock taken below what a
running pipe needs, and a slice of the data buffer taken from the pipe that uses it. `test_display_two_heads`
lights a second monitor beside the first, changes each one's mode with the other running (the core clock raised
under a running pipe, and not taken down), fails a link on one, switches each off alone, and takes a firmware's
picture over with the second head beside it; the AGDC answers and the pipe's index are tested with two
framebuffers. With 0.20.0 the model's monitors can be
unplugged, plugged in again (another EDID, another port) and made to pulse their pins, and its two hot-plug
control registers latch pulses until they are written back; a monitor can be deaf for a while, and a receiver
can lose the link it was trained to. `test_display_hotplug` runs the core's side against that (a second monitor
plugged in beside a running picture and read without the first being touched; a short pulse with the link
standing and with it lost; a monitor that does not answer for three looks and then does, or never does; a cable
pulled under a lit head, which is switched off without one AUX transaction to nobody; another monitor into the
same port, lit in the same place; the first monitor moved to port A with the second running), and
`test_hotplug_decide` runs `arcxe_hotplug.h` with no card at all: the two looks before a monitor is gone or
come, the pin that is away for one look, pulses, a look by hand, a pin held low by hand, which head takes which
port, the doubling wait after a failure, and the limit on training a link anew.

## 4. Testing without a card

`tests/host/mock_os.c` implements `os/xe_os.h` on a model of a DG2, and `tests/run.sh` runs the real core on it
(with the undefined-behaviour sanitizer on). The model is strict where a driver mistake would matter:

- GT registers read as zero, and writes to them are dropped, unless force wake is held; any such access is counted
  and the tests require zero.
- The WOPCM registers lock on first write.
- The "boot ROM" follows the global GTT entries the driver wrote to the host pages the driver allocated, and
  compares what it finds there with the firmware file, byte for byte; the same for the signature, the ADS and what
  the ADS points at. Bus addresses of pages are unrelated to their CPU addresses, so the two cannot be confused.
- The "GuC" writes hwconfig through the GTT as well, and can be made to claim success without writing.
- Registers of the render well need the render force wake. Replicated registers read as zero when the steering
  register selects a part of the chip the model's fuses remove; the model's first four DSS are fused off, so the
  steering's default never works.
- A GuC started with a full ADS checks it against the fuses: engine masks, the instance table, a register list
  for every engine with its mode, status-page and interrupt-mask registers, golden contexts mapped.
- The buffer channel is the GuC's side of the protocol. It validates the descriptors and rings it is given, owns
  the H2G head and the G2H tail, flags a ring it cannot parse and stops listening, runs out of G2H room if the
  host never moves its head, and refuses requests about a context that is not in the state they need: scheduling,
  submitting or deregistering one that was never registered, for example.
- A scheduled context is executed. The engine must be in execlist mode with its ring running; it loads the
  registers the context image lists, runs the ring from head to tail, and in the batch finds its target by walking
  the page tables from the root in the context image. The tables are looked up as video memory only, and only in
  the window the driver mapped; the last level must name a host page the driver was given. A failed walk is
  reported as the GuC reports it (a memory fault for that context), a bad command as an engine reset.
- All of video memory exists in the model, and starts out holding junk, not zeroes. The engine accepts a mapping
  of it only the way a DG2 does: a 2 MiB or 1 GiB entry whose address is a multiple of its size, or all sixteen
  entries of an aligned 64 KiB unit carrying the hint; a lone 4 KiB entry is a fault. Null entries read as zero and
  drop writes. A write by the GPU into the firmware's framebuffer, and a window the driver opens onto it, are
  counted, and the tests require none.
- The engine caches every translation it makes and keeps it until it is told to drop it: by the flush at the start
  of a job, by an invalidation request to the GuC (which checks that the range is one the hardware can express), or
  by a reset. It is not dropped when a context leaves the engine or its tables change, so a mapping changed without
  invalidation is still followed, and a cached translation to host memory that has been freed is counted.
- In a batch that is not privileged the "global GTT" bits of commands are ignored, as on the hardware.
- A batch can wait for the host (`MI_SEMAPHORE_WAIT`): the context stays on the engine and goes on when the host
  has written what it waits for.
- The driver's bookkeeping memory is counted and can be made to run out at any allocation; a free with the wrong
  size, or of something not allocated, is counted.
- There are two engines, the render and the copy engine, each with its own registers, its own cache of
  translations (a flush in one engine's ring does nothing for the other) and its own commands: `PIPE_CONTROL` on
  the copy engine, or `MI_FLUSH_DW` or a blit on the render engine, is an engine reset. A context runs on the engine
  of the class it was registered for, and the GuC keeps as many contexts as it is given IDs for.
- The copy engine executes the three blits: fill, copy, and the copy of compression metadata. Every 256 bytes of
  video memory have a byte of metadata beyond the usable part, junk like the rest until written, which nothing but
  that last command reads or writes; metadata written and not flushed by the job's last command is counted. A
  fill's "system or video memory" bit must say where its destination really is.
- A directory entry may name a table in the compact layout (32 entries of 64 KiB), which must map video memory.
- A register load in the ring reaches the engine's registers; in a batch run through page tables it is dropped,
  as the hardware drops what is not on a whitelist.
- The card's interrupt is the register hierarchy of a DG2. The GuC raises its vector when it writes a message, an
  engine when it executes `MI_USER_INTERRUPT`, and either gets only as far as the enable and mask registers let
  it. A pending bit of `GT_INTR_DW` cannot be written off before its identity has been read, a read of
  `GT_INTR_DW` holds the register until it is written, a selector must name one pending bit, and an identity must
  be acknowledged before the next is selected: a driver that breaks one of these is counted. The card sends one
  message when "master enabled and something pending" becomes true, and at no other time. The OS's side calls the
  driver's handler for a message only where a thread could have taken the driver's lock: inside a wait, or
  between two calls into the core when a test says so. A handler that waits, that writes anything but the
  interrupt registers and the GuC's doorbell, or that reads the master status with the master still on, is
  counted. A test can lose messages, keep the GuC or an engine silent, make something that is not the GT's
  interrupt for ever, have any source raise a vector at the n-th access to an interrupt register, and leave an
  interrupt pending that the driver never asked for.
- The model's GuC can be made to act when time passes instead of inside the register write that tells it to look
  (every level 7 test runs it that way). With a card that answers at once nothing ever has to be waited for, and
  nothing about waiting is tested.
- For level 8 the model has the registers the tables touch, each in its power well: the media engines have wells
  of their own, which exist only for the engines the fuses leave, and a register behind a sleeping well reads
  zero and is counted. A register can be made not to take a write. The render engine keeps eight registers of
  the 3D pipeline in every context image, and the fifty state instructions a context has emitted; the copy
  engine keeps `BLIT_CCTL`. A new context whose image says "do not restore" starts with what the engine holds,
  as on the hardware, which is why the first context of a recording inherits whatever ran before it.
- A batch that is not privileged may load and store the general-purpose registers, what a whitelist slot of
  its engine names (a register or a block of 4, 16 or 64, to read, to write or both), and what the hardware
  gives any batch: four of the eight context registers, and the render engine's own context timestamp, as an
  A750 does (which also gives the copy engine's timestamp: a switch). A load that is refused is dropped. A store that is refused puts zero where the value should go,
  again as an A750 does; a switch makes the model drop it, the behaviour the stages were first written for.
- The GuC keeps the list of registers the ADS gives it for each engine. When it resets an engine (a context
  that does not yield when it is told to leave) the engine's registers and whitelist slots go back to their
  reset values and the GuC writes back what is on its list, and only that. Switches leave the slots alone,
  make the reset cost the MOCS registers, or make the GuC restore nothing, or everything but one register.
- The GuC's frequency control: it refuses a start it was not announced, wants two mapped pages that give their
  size, writes its state into them (at once, after a while, or never), answers a query with its limits, takes
  new limits, and can be made to refuse, to stay silent or to ignore them. The frequency the GT reports is the
  highest limit while a context is on an engine and the lowest otherwise, never more than the card's highest,
  and zero while the GT is asleep. RC6 can be handed to it and taken back.
- The timer of `os/xe_os.h`: its function is called when its time has come, and, like the interrupt handler, only
  where a thread could have taken the driver's lock: inside a wait or between two calls. A function that waits
  is counted, as are a timer set with no function named and one still set when the function is taken away.

The tests cover: level 1 writes nothing but the wake request and the power-controller mailbox; level 2 reaches
`guc-hwconfig` and leaves the firmware's GTT entries untouched; the allocator goes around a firmware plane placed at
the top of the GTT; a second start finds WOPCM locked; a small (256 MiB) BAR 2; sixteen failures (an unknown card, a dead BAR, power
controller never ready, memory not trained, GT not waking, no BAR 2, nonsense layout, no GTT, firmware missing /
wrong major / truncated, out of memory, GTT not holding writes, bus mastering off, signature rejected, a reply that
wrote nothing), each of which must stop at the right stage, leave no memory, mapping or firmware reference behind,
and leave the GT free to sleep; both of `ArcXeFB`'s decisions; and the boot guard and config parsing, on trace text
exactly as the kext writes it.

For level 3 they cover: the batch through page tables and through the global GTT, with every experiment switch;
that levels 1 and 2 write none of what level 3 programs; stopping after each stage; three runs in a row; 12000
round trips over the channel so that both rings wrap; requests with replies, a retry, and each refusal; steering
and engine lists for other fuse settings; the context image's layout against `xe_lrc_layout.h`; and some thirty
failures (the full ADS rejected, the channel refused / silent / corrupted, the render well not waking, each
allocation failing, BAR 2 not mappable, the context refused, the engine hanging, a GuC that dies holding the
context, and a context built wrongly in ten ways: an entry missing, read-only or pointing at the wrong page, a
directory entry naming system memory, no root, a bad image, a bad ring, a bad command), each of which must stop at
the right stage and leave no memory, mapping, registered context or wake reference behind.

For level 4 they cover: the manager's placement rules, 6000 allocations and frees in random order with the free
list checked after each, frees of what was never handed out, and running out of bookkeeping memory; buffer objects'
sizes, references and CPU views; an address space mapped and unmapped with every entry size, for video memory,
scattered system memory and system memory in one piece, with and without scratch, the tables compared entry by
entry with what they must hold; overlapping and partial requests; a bind that runs out of memory at each of its
allocations; the ranges of 4000 random invalidations; the whole level on a large and a small BAR 2 with each
switch, kept, repeated, and stopped after each stage; and its failures: the GuC acknowledging an invalidation it did
not carry out (the test must notice, and does), never acknowledging one (tables and buffer must stay allocated),
windows onto video memory that lead nowhere, no memory at every one of the run's allocations in turn, video memory
behind entries without the hint, a 2 MiB entry and a 64 KiB unit pointing at the wrong memory, a read-only target, a
store to an unmapped address without scratch, an engine that stops, and an address space nobody freed.

For level 5 they cover: the ID manager (lowest first, runs, giving back, all 65535, running out); 300 queues at
once on two engines, each found by its ID, with the table's leaves coming and going, and each way making one can
fail; what the GuC says about an ID nobody registered; the copy engine's context image against `xe_lrc_layout.h`
and every dword of a plain job and of a migrate job in its ring; the copy engine's address space entry by entry;
clears of eight sizes and copies of four in every direction (system to video, back, video to video, system to
system), each against what the model's video memory and metadata then hold, with the 64 KiB on either side
unchanged; the experiments; the whole level on a large and a small BAR 2 with each switch, repeated, and stopped
after each stage; and its failures: no copy engine, one that never runs or was left in legacy mode, the wrong
engine's command, a store that goes nowhere, a GuC that refuses or goes silent (with one context and with two:
one GT reset must take both off the card, and the copy engine's context must not be used again), BAR 2 not
mappable, tables that never reach the card, no memory at every allocation of the level in turn, a fill that stops
a row short or skips the buffer's last page or leaves one dword per 64 KiB, a copy that changes a byte or
reverses the bytes of every dword, the copy engine's map of video memory pointing 16 MiB off, a clear failing
inside `xe_bo_create`, and the control (`mig-no-clear=1`).

The tests were themselves tested: 45 deliberate bugs were put into level 3's code one at a time in a scratch copy
(wrong head or tail handling in either ring, credits not returned, a missing force wake, page-table entries
pointing at the wrong page or the wrong table, submitting before registering, freeing without deregistering, wrong
context-image offsets, a fused-off engine enabled, a missing register in the ADS lists, reads without steering,
and so on). Every one makes the suite fail, with failed checks rather than a crash or a hang. For level 4 it was
61 (placement and accounting in the manager, missing merges, sizes and alignments, a missing hint or
video-memory bit, huge entries where the memory is not one piece or not aligned, tables or entries left behind by
an unbind, no invalidation, wrong invalidation ranges, references not taken, rollback skipped, memory freed
after a failed invalidation, and so on). The first pass caught 50; eight of the others showed real gaps, which
got tests and are caught now (one led to a stronger check in the self-test itself: two 64 KiB units mapped to the
same memory were invisible to a GPU that only reads back what it wrote). The last three cannot be told apart from
the correct code by any test, because each removes a check that a second check behind it repeats.

For level 5 it was 183 (IDs marked, counted or given back wrongly, the table from ID to context not kept, a
queue on the wrong engine or with the wrong priority, the render engine's layout or commands for the copy engine,
each flush and flag of a migrate job, each entry of the copy engine's address space, passes of the wrong size,
cursors that do not advance, entries without the hint or the video-memory bit, every field of the three blits,
metadata not cleared, not copied or not flushed, a failed context used again, an uncleared buffer handed out,
and each check of the self-test itself removed). The first pass caught 141 with failed checks. Nine of the
injections did not compile and were corrected. Sixteen made the suite crash or hang instead of fail, for three
reasons: a new test and an older level-4 test went on after their set-up had failed, and a pass loop in
`xe_migrate.c` did not end when its cursor did not advance; the tests now stop, and the loop refuses a pass larger
than what is left. Seventeen survived. Eight of those showed real gaps and got tests: a job's wait when the GuC
refused something meanwhile, a context without an ID, the ID table's memory at shut-down, the first job's result
(a store that goes nowhere), a context left behind by a failed first job, the last unit of a large buffer not
among the samples, the samples of the new buffer (which only matter when the copy engine's own view of video
memory is wrong, so that is what the test now makes it), and the copy engine's context after a GT reset. Three
pointed at code that did nothing and was removed; one changed nothing at all (two flags that are the same bit).
Those four injections were dropped and four added for what had changed. After that, 176 of 183 are caught, none
by a crash or a hang. The other seven cannot be told from the correct
code: a bound on a loop that correct code never reaches, a range check that only a read beyond the ID bitmap
would miss, a clip that Linux's constants make a no-op, a window that is closed a second time anyway, and checks
(a batch longer than counted, tables that do not read back through BAR 2) that only a fault the model cannot
produce would reach, or that a second check repeats.

What this does and does not show: the model encodes the behaviour Linux's driver expects of the hardware, so passing
means the port's logic, ordering and bookkeeping are consistent with Linux's. It cannot show that a real card
agrees. For levels 1 and 2 the A750 did agree: both ran correctly the first time their code path was reached on the
card, and what needed fixing on hardware was all on the macOS side (a kernel symbol that is not exported, the NVRAM
guard, when to touch the card).

Level 3 agreed as well. It was walked on the A750 one stage at a time with `stop-after` (13 to 17), each stage
passing the first time it ran there, and then run whole: the first submission executed, 79 µs after it was sent. In
all, 34 of 34 full runs reached `first-batch` (32 through the context's page tables, 2 with `ggtt-batch=1`; among
them `simple-ring`, `only-rcs`, `no-slpc`, `skip-reg-sr`, `skip-ct-probe` and `keep-context`, whose context was
taken back by the next run), with no error line and no GT reset in the trace, and levels 2 and 1 ran normally
afterwards. The card's fuses turned out to be what the model had assumed for an A750 (DSS masks `0xfffffff0`, two
decoders, two enhancers). What the card has not shown is any of level 3's failure paths: nothing failed there, so
the GT-reset fallback, the handlers for engine resets and memory faults, the channel's error handling, its rings
wrapping (a run sends eight messages) and requests with replies have run on the model only. So have the DG2-G11
and G12 differences, other fuse settings, and a large BAR 2.

Level 4 agreed too. Level 3 was run first on the new address-space code (3 of 3), then level 4 was walked with
`stop-after` 19 to 22, each stage passing the first time it ran on the card, and then run whole: 21 of 21 full
runs, among them a 1 GiB and a 4 GiB buffer (one and four 1 GiB entries), an address space without scratch, the
batch mapped read-only, `simple-ring`, `keep-context` and `mem-keep`. Each batch completed 60 to 90 µs after
submission, and the GuC acknowledged every range invalidation (nine in a normal run). The control run,
`mem-no-inval=1`, failed at `memory-rebind` exactly as the model's version of it does: the new buffer held zero and
the unmapped one held the second value. So the engine does keep a translation across the wait, and the request to
the GuC is what removes it. One thing in that run was not what the model does: the store to the address that had
been unmapped did reach the buffer mapped there meanwhile, without any invalidation; in that one run, at least,
the card had not cached "nothing here". What has not run on the card: every failure path of level 4 except that
control (no memory, an invalidation that is never acknowledged, faults), read-only entries being enforced (only
that a read through one works), and system memory mapped with anything but 4 KiB entries.

Level 5 agreed as well (build 0.4.0, 2026-11-14). After the install and a reboot, levels 1 to 4 were run again
first, because their code had changed under them (contexts and address spaces as objects, IDs from the manager):
level 3 four times, one of them through the global GTT, and level 4 four times, one with a 1 GiB buffer, all
passing. Level 5 was then walked with `stop-after` 24 to 28, each stage passing the first time it ran on the
card, and run whole: the first full run passed, and so did the 21 after it. Thirteen of the 22 were plain. The
others: buffers of 64 KiB (one pass per operation), 1088 KiB (two) and 64 MiB (eight passes, 16.7 million dwords
compared, 768 samples); `mig-no-identity` (video memory reached through entries the copy engine wrote itself,
sixteen per 64 KiB unit); `mig-no-ccs`; `mig-no-lrc-regs`; `simple-ring`; and level 4's and level 3's state kept
or varied before it (`mem-keep` with `keep-context`, and `mem-no-scratch` with a 1 GiB buffer). A plain run sends
16 jobs to the copy engine: its first, three passes each for the clear, the two copies and the new buffer, and
three more to read the new buffer back. What the card showed:

- two contexts at once: both batches' writes in host memory 85 to 158 µs after the first submission, and the
  GuC's confirmations matched to IDs 0 and 1;
- the copy engine's first job, a page-table entry written by a command and a store through it: 60 to 88 µs;
- clearing 10304 KiB in three passes took 6.8 to 8.3 ms, copying it from system memory 9.4 to 11.0 ms and back
  9.3 to 11.0 ms, creating the buffer for a process 7.0 to 8.7 ms. Each pass is preceded by a line forced into
  the trace, which is most of that: 64 KiB in one pass takes 2.9 ms, 64 MiB in eight passes 20 ms to clear and
  33 to 39 ms to copy. How long a blit alone takes was not measured;
- every sample and every dword was right in every run: 5,277,580 values per plain run, none wrong.

The control, `mig-no-clear=1`, failed at `migrate-fresh` exactly as the model's version does: the buffer came to
lie where the copied data had been, and all 2,637,824 dwords and all 483 samples still held that data. So video
memory does keep its contents across a free, the allocator does hand the same place out again, and the clear in
`xe_bo_create` is what stands between one owner's data and the next. A second designed failure, `only-rcs=1` (no
copy engine in the list), stopped at `engine-bcs0` as it should. Neither left anything behind: the runs after
them passed, and so did levels 4, 3, 1 and 2 run after level 5, each of which first takes the copy engine's
context back from the GuC. No run froze, and there is no GT reset in the trace.

What has not run on the card: every other failure path of level 5 (a copy-engine job that faults, hangs or is
refused, the GT reset with two contexts registered, memory running out), which exist on the model only; copies
from video memory to video memory and from system memory to system memory, which the self-test does not make;
more than two contexts at a time; and a large BAR 2. Two things ran without the card being able to show that
they did what they are for. The compression metadata is cleared with every buffer (nine such commands per run,
none of them faulted), but nothing in the driver reads it back, so that it is zero afterwards is known for the
model only. And `BLIT_CCTL` is loaded into each copy-engine context, but the runs with and without it
(`mig-no-lrc-regs`) cannot be told apart: it selects a cache setting, in MOCS tables this driver does not program
yet.

Level 6 on the model. The model's engines now save a context when it leaves the engine and restore it when it
comes back: the context control and ring head into the image's register list, and an engine state the driver's
list does not describe (the model's mark, and the sixteen general-purpose registers) elsewhere in the image, with
a note of its own in the status page. A context whose control says "restore" must have been saved once, or the
engine does not run it. The general-purpose registers are every batch's to load and store; any other register
load in a batch is still dropped. Contexts share an engine. Take one that waits for the host and one whose batch
never ends... the first is taken off for another and gets its turn back; the second cannot be taken off, as on the
A750, and costs an engine reset, which the GuC reports. Two things about real cards the model cannot know are switches in it, and the tests run
both ways: whether an idle context stays loaded until another takes the engine, and whether "do not restore"
still loads the registers an image holds (if it does, the control `client-empty-lrc` shows no leak). Processes
are tokens; their memory is the test's, with faults a test can switch on, and a view of video memory in two
processes at once is counted as an error.

The tests (2257 checks): the recording with each of those variants, with an image that is not one, with an engine
that stops, and with memory running out at each allocation; a full level 6 run in eight variants, twice on the
same card each, and stopped after each of its stages; the control; each stage of the client test made to fail by
the card; every call with every argument it refuses, and what it does; jobs: 400 in a row through a ring that
holds about a hundred, jobs queued behind one that waits for the process until the ring is full, a second
client's job running meanwhile, a job and a bind made to wait for another, a mapping changed between jobs, the
copy engine, a batch that never ends (alone on the engine, and with another context wanting it), a batch at an
unmapped address, a queue
destroyed and a client closed with a job waiting; a scripted client run again and again with the driver's memory
failing at the first, second, third... allocation, with the process's memory unreadable from the n-th copy on,
and with system memory failing, checking after each that nothing is left; the GuC not answering while a context
is taken back, and the GuC refusing a request, each with two clients open; and a device removed under its
clients. 129 bugs were injected into the level 6 code one at a time. 112 failed the tests at once. Of the 17 that
did not, seven were gaps that now have tests (how many jobs a recording runs on each engine, which two of them
slipped past; the status page of a new context; read-only mappings; a bind made to wait; a sync object that is
only waited for; when a queued job's time starts); one was a loop that did nothing a later look would not do, and
is gone; the other nine change nothing a test can see: four checks that are made twice (by the call, as Linux
has them, and by the layer below), a pointer that is never used again, an engine that is always set up when
clients exist, comparisons in the last stage that only another bug could trip, a job's failure that the next
call reports anyway, and one line of the stage sequence that no test fails at.

Level 6 on the card (ArcXe 0.5.0, 22 runs in one boot, after level 5 had passed on the new build). It was walked
with `stop-after` 30 to 33, each stage passing the first time it ran on the card, then run whole 15 times, all
passing: six plain, two with `client-no-fw`, and one each with `clients=0`, `client-any-user`, `simple-ring`,
`mem-no-scratch`, `mig-no-ccs`, `mig-no-identity`, and a small system-memory limit with a short job timeout.
What the driver's own client test showed:

- the default images: on both engines the hardware had saved the first context as soon as it was idle (the
  second context was not needed a second time), and the context control in the saved image was `0xffff0008`:
  restore, as the model has it;
- every device query answered what the driver knows; the client's jobs were found finished 74 to 125 µs and
  52 to 106 µs after their exec calls;
- a batch that is not privileged may load and read `CS_GPR0`, so the register check could be made: client B's new
  context did not find A's value, and A's context came back with it after B had had the engine;
- closing both clients gave everything back in every run.

The control, `client-empty-lrc=1`, failed at `client-isolation` as it does on the model: B's new context read
from `CS_GPR0` the very value A's context had loaded. So on a real card a context started from the empty image
does begin with its predecessor's register state, and the recorded image is what keeps one client's registers
from the next.

From processes. `tools/arcxe-client` ran 36 times, all of its checks passing each time (38, more with options):
28 runs of 200 jobs, three of 2000, one of 5000, one of 150,000, and three processes at once with 20,000
each; twelve of them directly after one of the bring-up variants above, one as an ordinary user with
`client-any-user=1`. Without that setting an ordinary user's open is refused, and with `clients=0` everybody's.
About 226,000 jobs in all, each a batch written by the process into a buffer it had mapped, run in the process's
own context and address space, and waited for through a sync object: 52 to 56 µs at best from the exec call to
the wait's return, 63 to 65 µs on average; 150 µs on average with three processes sharing the engine. A job that
waits for the process stays on the engine while another connection's job runs (0.76 to 1.2 ms for that job: the
GuC takes the waiting context off). The buffer made without "must be reachable" lay beyond BAR 2 and could not be
mapped into the process, and its contents were right when read by the GPU. A bring-up asked for while a process
had the device open was refused.

The failures, each of which a process caused on purpose:

- a batch at an unmapped address in an address space without scratch (twice): the GuC reported a fault, the
  context was taken away 14 ms after the exec call, the GuC then reported the engine reset that taking it away
  cost;
- a batch that jumps to itself while another connection wants the engine (three times, once with arbitration
  switched off in the batch, which made no difference): the other job finished 649 ms later, after the GuC had
  given up preempting and reset the engine; the driver found the context reset and took it away;
- the same with nothing else wanting the engine (twice): the driver's own limit ended it, after 5010 ms with the
  default and 1011 ms with `client-job-timeout-ms=1000`, and taking the context away again cost an engine reset;
- a process that exits with everything open, and one that exits with a job waiting on the engine.

After each of these the same process's other contexts, the other connection and every later run worked, the
video memory in use was what it had been (35,008 KiB, the driver's own), and the device was still serving. Seven
contexts were taken away and the GuC reported seven engine resets; the GT was never reset and the device never
wedged.

One thing the card does differently from what the model first assumed: a batch that never ends is not preempted
even with arbitration on. The model now does the same. What has not run on the card: the wedged device (the GuC
not letting go of a context, or refusing a request, with clients open), memory running out during a call, video
memory so full that a buffer goes to system memory, the limits on handles and clients, and more than three
processes at a time. The golden contexts were handed to the GuC, and engine resets happened, but whether the GuC
restored an engine from them cannot be seen from the driver.

Level 7 on the model. The tests (5694 checks of their own; running the tests of clients a second time adds 803):

- the level: a full run, twice on the same card, on a large BAR 2, stopped after each of its stages (what is
  armed is what the stages so far armed, and no process is let in before the last), with `irq=0`, and with an
  identity register that needs several reads; what the registers hold afterwards (`RENDER_COPY_INTR_ENABLE`
  `0x00110011`, the two engine masks `0xffeeffff`, the GuC's enable `0x80000000` and mask `0x7fffffff`, nothing
  of the other engines or of the display), and that level 6 on the same card touches none of them;
- a card that answers inside the write that asks it: the level fails at `irq-engine`, because every job is done
  before a wait for it can sleep. That is what the model's GuC acting when time passes is for;
- the two controls, and what else the card or the system can do: no MSI to be had (the level stops at
  `irq-install` and polling is what it was); messages that never arrive; a GuC or an engine that raises nothing;
  something that is not the GT's interrupting for ever (given up after 256, at `irq-install`); an identity that
  never becomes valid; the GuC or an engine stopping in the middle of the level; a store that goes nowhere; a
  batch that does not wait when told to; one interrupt lost at each wait of the client stage in turn; a buffer
  held back when the client goes; no memory at each allocation of the level in turn. Each must stop at the right
  stage and leave the device as level 6 left it, without the interrupt;
- the handler by itself: called with nothing behind it; 255 of those in a row, and the 256th; something that is
  not the GT's, once; an engine the driver has not set up, in the second `GT_INTR_DW`; the GSC's interrupt; an
  engine the card does not have; a vector that is not the user interrupt; three sources in one message; a
  message that waits while delivery is off; an interrupt on its way after the driver switched them off, and after
  the card left the bus, for which nothing may be written; and an interrupt raised by the render engine at every
  one of the register accesses of a handler run and of a sleeper's look, each of which must be handled in that
  run or the next with nothing left pending, held or switched off;
- waits: one for what never happens (its whole time, a slice at a time), one of a kind nothing announces (never
  sleeps), one with no time; a message lost, a GuC that says nothing, a job of the driver's own whose interrupt
  is lost, never raised, or raised at each of the accesses of the sleeper's two looks; the GuC going silent and
  the channel breaking under a sleeping wait, which must return what a polling wait returns; the interrupt given
  up while the driver sleeps in the core;
- clients: 200 jobs each ended by its interrupt; a second client working while the first sleeps; a sync object
  signalled by another thread; a wait and a job with a time of their own, neither overslept; three contexts on
  one engine's list leaving it in every order; a lost interrupt, a silent engine, and the interrupt given up, each
  with a client asleep; a batch that never ends; the device wedged with a client asleep;
- letting go with an interrupt on its way: removal, removal with a job still waiting on the engine, a new
  bring-up, and the device wedged. The message is dropped, the handler is not called again, what was pending in
  the card is serviced away, and the next bring-up on that card passes;
- the calls the kext makes around a client's call (the bridge), with the model's sleep where the kext sleeps;
- every test of level 6's clients (calls, jobs, robustness) once more on a device brought up to level 7, where
  their waits sleep.

200 bugs were injected into the level 7 code one at a time. The first pass (192 of them) had 162 fail the tests.
Four made the suite crash after failing and two made it hang, all six by damaging the engines' lists of contexts,
which the handler then walked into freed memory or round in a circle. The model now looks at those lists from
outside before the driver may walk them and ends the test when they are not lists of live contexts; the handler's
walk is bounded; a context that is still on a list when it is destroyed is taken off it and reported; and the
stages look at the lists where nobody may be on them. Twenty-four survived. Thirteen were gaps and got tests or a
stricter model: GU misc and PCU registers that start out enabled and latched, an identity register that takes its
time, the interrupt given up while the sleeper's own job is not about to wake it, a look by the clock after the
interrupt is off, an interrupt arriving between a sleeper's two looks, the second error after the channel broke,
the hint for a call's own time, a lost store and an ignored wait in the stages, an interrupt lost at each wait of
the client stage, a buffer held back, and three slips in the bridge's test. Two pointed at code that did nothing
and is gone (an abort for a client that is never open between stages; a retry loop in `irq-guc` for a case that
cannot occur, since only the handler reads the GuC's ring while a wait sleeps), and one led to a real change: what
is pending in `GT_INTR_DW` is now serviced away when the sources are switched off. After that, 189 of 200 fail
the tests, none by a crash or a hang. The other eleven cannot be told from the correct code: a read of a register
that reads zero; an error the handler has already left for the waiter; four checks in the stages that the count
of what the clock found repeats; and five guards against a damaged list, which only another bug could trip and
which the model catches first.

Level 7 on the card (ArcXe 0.6.0, 2026-11-14, 46 runs in one boot). The machine was rebooted once for the new
build, and that boot hung three times before the fourth attempt came up, 3 min 47 s after the reboot was asked
for. The machine hangs in about half of its boots whatever is installed, and in each attempt the driver had
started 14 to 19 s in and logged that it was off (`auto=0`: it touches nothing until it is told to run); still,
three in a row is more than this machine usually needs, and one boot cannot say whether that is chance. Levels 1
to 6 were run first, because a bring-up now holds the core's lock from start to finish: all passed, and
`arcxe-client` at level 6 gave the polling figures for this build. Level 7 was then walked with `stop-after` 35
to 37, each stage passing the first time it ran on the card, and run whole: the first full run passed, and so
did the 24 after it. Fifteen of the 25 were plain; the others had `client-no-fw` (three), `simple-ring`,
`mem-no-scratch`, `mig-no-ccs`, `mig-no-identity`, `clients=0`, `client-any-user`, and a 1 GiB buffer with 64
MiB migrate buffers. What the card showed:

- IOKit lists one interrupt for the card, index 0, type `0x10000` (message-signalled), and registering it for
  this driver succeeded although Apple's firmware framebuffer driver is on the same device. The MSI capability's
  control word was `0x0180` before and `0x0181` after the enable;
- after boot the tile register read `0x1` and the graphics master `0x0c000000` (stale bits; the same master
  value level 3 had recorded), every enable 0 and the masks 0. After the driver's reset, with the master enabled
  and every source masked, nothing arrived in 20 ms, in any run. Later runs found the registers as the run
  before had left them: masters 0, masks all ones;
- `irq-guc`: one request, one interrupt of the GuC's, the wait asleep and ended by it 34 to 200 µs after the
  request;
- `irq-engine`: four jobs and four user interrupts on each engine, and for jobs two to four the interrupt was
  the only thing that could have ended the wait: 79 to 170 µs from submission to the wait's return on the render
  engine, 40 to 147 µs on the copy engine, over all the runs (81 to 83 and 67 to 69 µs in the first). `RING_IMR`
  read 0 on both: the engine's own mask register lets the user interrupt through as it is, and Linux is right
  not to write it;
- `irq-client`: the client's job was found finished 67 to 108 µs after its exec call; the exec that had to wait
  was taken 14 µs after the job it waited for was let go at best, 46 µs in the middle run of the 25 and 238 µs
  at worst, which is the whole path: the engine leaves its semaphore, finishes, raises its interrupt, IOKit
  wakes the driver's thread, the handler finishes the job and wakes the sleeper, and the sleeper makes its call
  again;
- a full run handles 35 or 36 interrupts (14 and 11 of the 25 runs), which carry 38 events, since one interrupt
  can bring two: 26 of the GuC's, 7 user interrupts of the render engine and 5 of the copy engine (the client's
  buffer is cleared by it). The model, where every message of the GuC's raises exactly one, gives the same three
  numbers. Every sleep of a run was ended by an interrupt and none by the clock (35 of 35 in the report that was
  kept); nothing was ever found pending or unannounced by the clock, no interrupt arrived that was not the GT's,
  and none was empty.

The two controls failed as they do on the model. With `irq-no-guc=1` the run stopped at `irq-guc`: the message
was there, the one sleep had been ended by the clock, and the clock's look counted it as unannounced. With
`irq-no-engine=1` it stopped at `irq-engine`: the first job's value was in its target page and no user interrupt
came. So on the card it is these two registers that let the interrupts through, and the stages do notice when
one does not come. Neither left anything behind: the runs after them passed.

From processes. `tools/arcxe-client` ran 28 times against a level 7 device, every check passing each time, about
398,000 jobs in all (among them runs of 2000, 5000, 20,000 and twice 150,000, three processes at once with
20,000 each, and one run as an ordinary user). The registry's counters are published at the end of a bring-up
and say nothing of what happened under processes afterwards, but IOKit's count of interrupts delivered to the
driver is kept across runs: 399,914 at the last bring-up, about one for every job and message. Against the same
build with `irq=0`, which takes the path level 6 took:

| | with interrupts | polling (`irq=0`, and level 6) |
|---|---|---|
| 200 jobs, exec to done | best 58 to 61 µs, mean 70 to 77 µs | best 54 to 57 µs, mean 62 to 73 µs |
| 2000 to 20,000 jobs | best 57 µs, mean 65 µs | best 43 to 52 µs, mean 62 to 65 µs |
| 150,000 jobs | best 46 µs, mean 65 µs; 9.87 s | best 44 µs, mean 65 µs; 9.86 s |
| ... CPU time of the process (`time`) | 0.29 s user, 1.08 s system (`top`: 14%) | 0.39 s user, 1.85 s system (`top`: 21 to 23%) |
| three processes at once | mean 147 to 149 µs | mean 148 to 151 µs |
| `client-no-fw=1`, 2000 jobs | best 61 to 81 µs, mean 333 to 378 µs | best 52 to 60 µs, mean 92 to 104 µs |
| a batch at an unmapped address | context taken away after 12 ms | 12 ms |
| a batch that never ends, another job waiting | 644 to 647 ms | 647 ms |
| a batch that never ends, alone | 5011 ms | 5007 ms |

So interrupts make a job neither faster nor slower on average (65 µs either way: it is the card's time, not the
waiting's), a few microseconds slower at best, and cheaper: about 40% less CPU time for the process, by either
measure. The one place they are clearly slower is `client-no-fw=1`, the experiment in which nothing holds the GT
awake between a client's jobs: there a sleeping wait takes three to four times as long on average. Why was not
looked into (the default keeps the GT awake while clients have contexts, and shows no difference). The failures
a process can cause take the same time either way, and the 5011 ms of the batch that hangs alone show that a
sleeper is up again when the job's time limit of 5 s is reached, which nothing announces. After each of them the device
was still serving; seven contexts were taken away in all and the GuC reported seven engine resets; the GT was
never reset, the device never wedged, and the interrupt was never given up. Levels 6, 5, 4, 3, 1 and 2 were run
again after level 7 (each first gives the interrupt back) and pass.

What has not run on the card: the storm guard (nothing but the GT's interrupts ever arrived), a lost interrupt
(the clock found something only in the control), the wedged device with interrupts on, the interrupt's work loop
being taken down (the kext was never stopped), level 7 at boot (`auto=1`), more than three processes, and anything on the media and compute engines, whose interrupts stay masked.

Level 8 on the model. The tests (17,489 checks of their own, 13,159 of them in the loops that fail every
allocation of a run in turn):

- the rule engine by itself: a rule of each kind and combinations of them, against a G10 at stepping C0, a G11 at
  B1 and a G12 at A0, media of another version and of another stepping than graphics, a stand-alone media IP, a
  platform the tables do not know, integrated graphics, cards with other DSS fused off, and a card without a
  render engine; every kind of action, a register counted from its engine's base, an entry applied once per
  engine, a register named twice, a list that is full; the out-of-band table; the stepping tables for eighteen
  revisions, with their gaps and beyond their end;
- the tables against lists written out independently: what a G10, a G11 and a G12 get in each of the four
  lists, register by register, with the bits to set, to clear and to read back;
- a list written and read back, and found wrong where a register does not take its bits; the whitelist slots
  written, emptied and read back; every power well of the card taken and given back, and a media well that
  does not wake (the first, or a later one);
- what is looked for in a context image: the state instructions (each kind once, not in the status page, not
  past the end of the image) and a register among the loads;
- MOCS: the table against its 32 values, the registers beside it and the other half of the table untouched, a
  register that changed found by its number;
- the level: a full run and what every stage must have written and seen, in the driver and in the model;
  stopped after each stage; twice on the same card; a large BAR 2; each control failing at its stage with what
  that stage must report; the switches that change the level without failing it; levels 7 and below doing none
  of it; a stage refusing to run before the one it builds on;
- what a card may do differently without it being a fault: it gives a batch every context register, or none;
  it drops a refused store; its OA status is not zero; it gives a batch every engine's timestamp; a context is
  saved only when another takes the engine; a context told not to restore loads its registers all the same; a
  GuC whose limits are inside the card's already; an engine reset that leaves the slots alone, or costs the
  MOCS table; a card whose context registers are in no image at all;
- frequency control by itself: before its pages exist, started, limits outside and inside the card's range, a
  lowest frequency below the efficient one, a start after a reload, a firmware that is no longer running, one
  that never comes up after one that did, one that takes longer than Linux allows and the switch for that, RC6
  handed over and taken back, the end;
- the timer: a job that finishes, one that finishes without the engine saying so, one that never ends, two
  clients' jobs that never end, three contexts with limits of their own submitted latest first, a context
  destroyed the moment the timer has taken it, a batch that runs through scratch, the switch that keeps the
  timer off, a wedged device, a context another thread is taking away, a GuC that has gone silent, and the level
  below, which has no timer;
- the GuC's list: the steering in each kind of entry at levels 7 and 8, an engine reset after which everything
  is back, Linux's list, after which five workarounds are not, that list on a card that has every DSS, a card
  whose first DSS is not the first of its group, and a GT register that does not keep its value asleep;
- `st-go-on`: one stage failing, three, two with different errors, the last one, with `stop-after`, and with
  nothing failing;
- what the card, the GuC or the system can do to a stage: registers that do not take a write, slots that give
  nothing, an engine that does not keep or does not load its context registers, a recording that fails, a GuC
  that refuses frequency control, stays silent or keeps limits the card cannot do, a GT that runs faster than
  its highest frequency, a reset after which the GuC restores nothing or all but one register, a system without
  a timer, and no memory at each allocation in turn. Each must stop at its stage and leave nothing behind;
- the bridge: every option and every field of the report.

Bugs were injected into the level 8 code one at a time, as for the levels before. The first pass was made
before the card had seen any of it: 496 bugs, of which 437 failed the tests, 2 made the test program crash and
57 survived. Forty-two of those 59 were gaps and got tests or a stricter model: a version rule that also
matched newer hardware, the media version taken from the graphics version, a revision that is in the table
reported as missing, the card's own clock gate written without its workaround being asked for, a later media
well that does not wake, the half of the MOCS table a DG2 has not, frequency control asked or told something
while it is not running, a frequency rounded down, the highest limit set before the limits are ready, pages
that still said "running" from the firmware before, RC6 not taken back at the end, the room set aside in the
ADS for the longer list, a timer that is not set earlier for an earlier limit, that goes on working on a wedged
device, that takes away a job which had finished, or that is set for the latest of the remaining limits, a
waiter's look that ignores the queue's own limit, the GuC told twice, told without the preemption policy, or
told without room for its answers, what is looked for in the wrong part of a context image, golden contexts
that were not replaced, a failed recording that hands the caller images to free, flags that stay set at
shut-down and after a GT reset, two fields of the report, stages run out of order, and three faults of the
frequency stage. One of the two crashes became a failed check when the image helpers were made to take a
missing image. Three survivors changed the code instead. One was right and the code was wrong: the timer failed
the jobs of a context that a thread was in the middle of taking away, with a different reason than that
thread had found; it leaves them now. Two pointed at a check that did nothing, which is gone. Writing the
tests found one more: frequency control that fails to start a second time was still marked as started.

After the two boots the list was brought up to the code: the three injections above were dropped, 22 were
pointed at the text as it now reads, and 82 were added for what had been added or rewritten (stages 41 and 42,
the steering of the GuC's list, the looks at the GT's list, `st-go-on`, `pc-wait-ms`, the report's new
fields). Of those 82, six survived their first run; one of them was a gap (the steering's instance field in
the wrong bits, which no test saw because the model's first DSS has instance 0) and got a card with other
fuses. The final pass over the code that ran on the card: 575 bugs, 554 fail the tests. Three make the test
program crash: each removes a guard against a null pointer, and a test hands that null pointer over on
purpose. The other eighteen cannot be told from the correct code: two replicated registers written as plain
ones, which on a DG2 is the same write; two checks that the layer below repeats (a power well that is not
held, a timer that is not installed); a batch buffer cleared before it is filled, which matters only if an
engine with state instructions were recorded after another one; three calls that close the self-test's client
when every path has already closed it; two mismatches in stage 42 that a later look of the same stage finds
again; four checks of a client's context that only a bug in how such a context is made could trip, since a
client's context and the driver's own start from the same image; a wait for a context to be saved that can
only fail where the recording before it would have failed; two comparisons in stage 45 that only another bug
could trip; and one failure there that the next step reports anyway.

Level 8 on the card (ArcXe 0.7.0 and 0.7.1, 2026-11-14: 36 and 56 runs, one boot each). The machine was rebooted
twice, once for each build. The first boot came up at the first attempt, 57 s after the reboot was asked for.
The second hung once with the driver idle (it had started 18.7 s in and logged that it was off) and came up at
the second attempt, two minutes after it was asked for. No panic report was written either time.

The first build, 0.7.0. Levels 1, 2 and 7 passed. Level 8 was walked with each control before its stage, since a
control only means something on registers nobody has written yet. `wa-no-gt=1` failed at stage 39 with 13 of 13
registers wrong, then the stage passed: 13 written with the four media wells awake, 13 read back. `skip-reg-sr=1`
failed at stage 40 with 8 of rcs0's 9 and bcs0's 1 wrong, the numbers of the model, then the stage passed.
`wa-no-whitelist=1` failed at stage 41 with all 24 slots reading `0xe000`, then the stage passed. `wa-no-lrc=1`
failed at stage 42: the recorded image held none of the seven context registers that can be read back. Stage 42
itself then found them all in the image, with all fifty state instructions, and read all eight as set from a
new context after another had changed them, and stopped at its last part: a client's batch had read three of
them as zero. The rest of that boot went into finding out what the card does, on the running system and with
the build that was loaded:

- `tools/arcxe-client --srm` (added for this) stores registers over markers from a process's batch. No marker
  survives on the A750: a register the batch may not read is stored as zero. GT registers that had just been
  read back as set came back as 0, and so did the three context registers. Four of the seven come back with
  their value, as do `OAG_OASTATUS` and both timestamps.
- The whitelist control, run a second time, no longer failed: the slots still held what the earlier run had
  written. Registers and slots keep their values from one bring-up to the next.
- A job that never ends, run from a process at level 7 (where the GuC's list has no slots), reset the render
  engine. A control run afterwards read the render engine's twelve slots as `0xe000` again and the copy
  engine's as written: an engine reset costs the engine its slots.
- The same again with `skip-reg-sr=1`, which reads the engines' workarounds without writing them: five of rcs0's
  nine were gone after the reset, `0xe18c`, `0xe48c`, `0xe4f4`, `0xe7c8` and `0xe7cc`, all of them replicated
  registers, although all nine were on the GuC's list. The three in the engine's own range had come back.
- With `wa-no-gt=1` after a bring-up that had written the GT's list: twelve of thirteen still held their bits,
  with or without an engine reset in between; `0x8724` did not.
- The slow waits of `client-no-fw=1` (below).

The second build, 0.7.1, has stages 41 and 42 rewritten for the first finding, the GuC's list steered for the
fourth, three looks at the GT's list for the fifth, and `st-go-on` so that a card costs one boot, not one boot
per stage. Levels 1 and 2 passed, and the walk was done again from the start on the fresh card: `wa-no-gt=1`
failed at 39 (13 of 13); `skip-reg-sr=1` failed at 40 (8 and 1) after 39 had passed; `wa-no-whitelist=1` failed
at 41 (the three and the one slot that should hold an entry held the filler); stage 41 passed; `wa-no-lrc=1`
failed at 42, now also on the client's saved context (seven registers wrong in it); stage 42 passed; `no-mocs=1`
failed at 43 (32 of 32; `LNCFCMOCS` 0 read `0xd000c0`); stage 43 passed; `pc-no-start=1` failed at 44 (the
state read 0); `no-slpc=1` passed over the stage; stage 44 passed; `no-job-timer=1` failed at 45 (the job had
run for 2002 ms and its context was still there); and the first full run passed. Every stage passed the first
time it ran on the card in this build. Then 20 full runs in a row, and 9 more between other things: 30 of 30
ended with the device serving (2 of them with `no-slpc=1`). What the runs reported:

- stage 39: 13 registers, 4 media wells, 13 read back; `XEHP_CLOCK_GATE_DIS` reads `0x2a000`;
- stage 40: rcs0's 9 and bcs0's 1 read back;
- stage 41: all 12 slots of each engine read back. With the slots emptied a client's batches stored
  `OAG_OASTATUS`, `OAG_OAHEADPTR` and the copy engine's context timestamp as `0x30000`, 0 and a count such as
  `0x97`; with the lists in the slots as `0x30000`, 0 and `0x14e`. The card gives the status and the timestamp
  to any batch, and the head pointer holds zero either way: on this card nothing of what Linux lists for these
  two engines shows from a batch what the slots do. The stage says so and passes on the slots;
- stage 42: 9 of the context registers found in the recorded images, 8 with their value (the ninth has no
  bits that can be read back), 50 of 50 state instructions (0 before); 8 changed by one context and read as set
  by the next; a client's batch given 5 and refused 3; the client's context, saved by the hardware as soon as
  it was idle, holding all 8, as set. These are the model's numbers;
- stage 43: 32 registers read back;
- stage 44: the GuC's frequency control reported itself running 514 to 752 µs after it was asked (Linux allows
  5 ms); the card's range is 300 to 2400 MHz, the efficient frequency 600 MHz, and the GuC's limits came out as
  600 to 2400 MHz; idle, held awake, the GT ran at 600 MHz; with a client's job on the render engine at 600 to
  2400 MHz over 41 to 46 readings in 100 ms;
- stage 45: the job lost its context 503 to 511 ms after it was submitted (limit 500 ms), the timer having run
  once; the GuC reported one engine reset and gave the context up; a job on a new context ran; and rcs0's 9
  workarounds, its 12 slots and the 32 MOCS registers still held their values;
- the looks at the GT's list: one register of thirteen, `0x8724`, was without its bit before stage 39 wrote it,
  again before stage 43 and again after the engine reset, in all 30 runs.

A full run takes 1.3 to 1.43 s. The seven stages take 0.67 to 0.80 s of it: about 0.55 s for the timer's stage
(0.5 s of that is the job's limit), 0.12 s for frequency control (0.1 s of sampling), 54 to 64 ms for the context
stage, 24 to 31 ms for the whitelists, about 20 ms for the GT's list, 11 for MOCS and 7 for the engines.

Two more controls after the stages had passed. With `guc-regset-linux=1` stage 45 failed as the model says it
must: after the engine reset five of rcs0's workarounds (the five above) and all twelve of its slots no longer
held their values, the MOCS registers did. With `st-go-on=1`, `wa-no-lrc=1` and `no-job-timer=1` together,
stages 42 and 45 failed, the stages between them ran and passed, and the run ended as failed at stage 42.

From processes. `tools/arcxe-client` ran 26 times against a level 8 device, every check passing each time,
about 460,000 jobs: alone with 200 to 150,000 jobs, three processes at once, three at once with one of them
running a job that never ends, as an ordinary user (refused), exiting with everything open, and exiting with a
job on the engine. A job that never ends lost its context, with another connection wanting the engine, with
arbitration switched off, and alone; a batch at an address where nothing is ran for 5010 ms and then lost its
context, since at this level the address space has scratch whether it was asked for or not. A process's batch
read the four context registers it is given with their workaround bits set. Exec to done, with frequency
control running: 106 to 150 µs on average over 30,000 to 150,000 jobs, 48 to 97 µs at best. With `no-slpc=1`:
64 µs on average, as at level 7. The frequency was not read during those runs; the likely reason is that the
GuC leaves the GT near its lowest frequency for jobs of two commands, where without it the GT stays at the
2400 MHz the firmware load asked for.

The slow waits. At level 7, with `client-no-fw=1`, a job took 333 to 378 µs with waits asleep and 92 to 104 µs
polling, and it was not known why. The interrupt is not the reason. With the driver holding no force wake the
RC6 residency counter runs at 97 to 99.8% of real time while nothing happens: the GT sleeps whenever it is
idle, although `RC_CONTROL` reads 0. `arcxe-client --gap <us>` leaves an exact gap between two jobs. Polling,
without force wake: with no gap 4,414 of 5,000 jobs take under 100 µs; with 20 µs between jobs 332 do; with
50 µs one does, and 4,560 take 200 to 400 µs. Polling with force wake held: the gap makes no difference up to
500 µs. So the GT falls asleep within some 20 to 50 µs of going idle and the next job pays 200 to 300 µs for
waking it. A thread that polls has its next job in before that; a thread that sleeps needs longer to be woken.
With waits asleep and a gap of 100 µs on top, nearly every job takes 400 to 800 µs. The default, the driver
holding the GT awake while a process has a context, avoids all of it, as it was chosen to.

Levels 3, 4, 5, 6 and 7 were run on 0.7.1 after level 8 (level 7 also with `irq=0`, level 8 with `irq=0`, which
ends after level 6's stages) and pass, with the steered list for the GuC that every level now uses.

What the card did differently from the model, in short: a refused register read stores zero instead of nothing;
the card gives any batch four context registers, the OA status and every engine's context timestamp; with
Linux `xe` v6.12's list an engine reset costs five workarounds besides the slots; one GT register does not keep
its value once the GT has slept; and frequency control costs tiny jobs time. The model now does the first and
the third as the card does. Of the second it gives a batch the four context registers and the render engine's
timestamp; the copy engine's timestamp and an OA status that is not zero are switches, so that the tests see
both a card on which the slots show and one, like the A750, on which they do not. The fourth is a switch too.
The fifth is not modelled: the model has no notion of how long a job takes.

What has not run on the card: RC6 handed to the GuC (`pc-gucrc=1`): giving it back writes `RC_STATE` to zero as
Linux does. The register holds `0x40000` as the firmware leaves it, and if that is what lets the GT sleep
(a reading of the register's name, not something that was tested), one such run would keep the GT awake until
the next reboot of a machine that is not this project's to change, so it was left alone; a GuC that takes longer than 5 ms to start frequency control (`pc-wait-ms` was never needed);
the timer finding a context that the GuC had already reset, the timer coming back for a context whose enabling
was not confirmed, and a job that finished without its interrupt; a GT reset at level 8 (the device would be
wedged, and nothing writes the state again); the timer being given back to the system (the kext was never
stopped); level 8 at boot (`auto=1`); a G11 or a G12, another stepping, and a card with other fuses; and
everything on the media and compute engines, whose lists exist and are never written.

Level 9 on the model. The model got what the new calls touch: a process's pages can be pinned (they become host
pages the card may be given, at bus addresses of their own; a pin can be refused, can come back a page short,
and every pin and unpin is counted, as is a pin the driver should have refused itself), the two timestamp
registers of each engine count at the GT's 19.2 MHz, each engine for itself, and can be made to change between
the two reads of a pair, the GuC writes `RC_STATE` as well when it is given RC6, one more register can be given
to any batch (from the start, or from the moment the test entry goes into or comes out of its slot), and a
whitelist slot can be made to keep what it was given. Three things were added for the bug-injection pass, so that
a wrong driver fails a check where it used to make the test program fall over or run for ever: memory the
driver frees is kept for a while as it was left, so a driver that goes on using it reads the same thing every
time and frees it twice where its counting says so, which is counted; pages freed twice or freed as the wrong
kind are counted; and a copy from or to a process at an address the test program does not have fails with
`XE_EFAULT`, as it would in a kernel. The tests (12,037 checks of their own; 50,827 in all at 0.8.0, 51,063 with the real
firmware):

- the calls ANV makes, in ANV's order (`tools/arcxe-anv.h`, the same code the process on the card runs): the
  whole sequence as an administrator's process and as anybody's, with waits polling and with waits asleep;
  left in the middle with a host pointer pinned, sparse binds and five queues open; left while it waits for a
  timeline point that a job which never ends was to signal; and run again and again with the driver's memory
  failing at each of its allocations in turn (321 of them with waits polling, 332 with waits asleep) and with
  the process's memory unreadable from the n-th copy on (270 and 313), after each of which nothing may be left:
  no buffer, table, pin, queue or byte. One run of the sequence on the model is 279 calls, 29 jobs and 72 checks
  of its own (68 for a process that is not an administrator's, which is not told how much memory is in use, and
  for one that runs beside others, see "on the card");
- timelines: values before and after points are added, points that stand for jobs, jobs that finish in either
  order, a value between two points, a wait with a time of its own, waits on several objects for all or any,
  "available", points out of order and a point with the value the newest has, a binary object that becomes a
  timeline and back, the two thousand points after which a timeline is still one point long, points in an exec
  to wait for (two of them, the first finished) and to signal, in a bind, in an exec without a batch, each
  call's refusals (each on a call that would otherwise succeed), and no memory at each allocation;
- transfers: finished and unfinished sources, into binary objects and into timelines, a timeline into itself,
  Mesa's many-to-many copy through a temporary object, two jobs on two engines as one fence, two jobs of one
  queue as the later one's (whichever way round they were put on the timeline), a set put on a timeline again
  behind a later job of one of its queues (taken apart, not nested), a set that is left behind once it has
  finished and not before, and no memory at each allocation;
- cutting, on address spaces with and without scratch: the middle, the start and the end taken out of mappings
  of scattered system memory; whole and partial 64 KiB units of system memory in one piece; a 2 MiB entry of
  system memory, of video memory, and a 1 GiB entry of video memory replaced on the way down, with every page of
  what stays compared against the buffer; the end alone and the start alone taken out of a 2 MiB entry; a table
  that holds nothing inside a mapping (damaged by the test): the cut is refused and says so; cuts through units
  of video memory refused with nothing changed, at the lower end alone and at the upper end alone;
  Mesa's null heap with a buffer mapped into it, nothing mapped over the buffer again, and a buffer over the seam
  of two pieces; a range over two mappings, a third and a gap; no memory at each allocation of a cut; and an
  address space destroyed with its mappings in pieces;
- binds as a client makes them: a mapping over the middle of another, with a batch writing through all of it;
  a page unmapped, and a page mapped over, under a batch that waits on the engine, each with its control (the
  card not told: the store goes to the old page, as on the A750 at level 4); what the card is asked to forget
  after a cut through a 2 MiB entry (all of the entry, which the hardware takes as 16 MiB) and through a 64 KiB
  unit (all of the unit, whichever half the cut is in), and after an unmap of a wide range with one small mapping
  in it; an array that fails half way, also after it pinned a user pointer; a card that never confirms
  forgetting a range that was cut out;
- bind queues: what their creation refuses, that they take no batch, that they are not banned, a bind that
  names one, names a queue that is not one, names none; a bind without operations on one and on none; as many as
  a client may have queues, with no memory for the table of their numbers when it has to grow;
- user pointers: what the call refuses, and what the buffer layer refuses by itself; the pages in the tables, read and written by a batch and seen by the
  process; read-only; part of the mapping unmapped while the rest stays pinned; something mapped over it; the
  same memory twice; exactly as much as clients may hold; a pin that is refused or short; no memory at each
  allocation; memory in one piece mapped by a 2 MiB entry and cut; an address space and a client that go with
  pointers mapped;
- `DRM_IOCTL_VERSION` with buffers too small and missing, `DRM_IOCTL_GET_CAP`, the engine-cycles query against
  the model's clock, for each engine's own counter, with the upper half changing once and changing for ever, and
  every refusal;
- RC6: `RC_CONTROL` and `RC_STATE` as found, changed by the GuC, and back, also on a wedged device (the GT woken
  for it and let go again) and through a second start; RC6 "taken back" from a GuC that never had it: nothing
  is written; the whitelist's test entry on a card where it shows what a slot does, on one whose slots allow
  nothing, on one that drops a refused store, on one that gives the register to any batch, always or only
  before the entry goes in or only after it has come out, and on one whose slot keeps the entry.

Bug injection at level 9. 275 bugs were put into the new and changed code of the core, one at a time
(`xe_sync.c` 116, `xe_vm.c` 48, `xe_pt.c` 23, `xe_query.c` 18, `xe_file.c` 17, `xe_bo.c` 15, `xe_guc_pc.c` 12,
`xe_state_test.c` 12, `xe_exec.c` 9, `arcxe_bridge.c` 5), and the whole suite was run on each. A bug counts as
found only when checks fail and the test program then ends by itself. The first full pass (274 bugs) found 220.
Of the other 54, 28 passed every test, 17 made the test program run on without end, and 9 made it fall over, 4
of those before any check had failed. What was done about them:

- Tests. Several refusals had been tested on calls that would have failed anyway (a transfer with a wrong flag
  between objects that held nothing, a wait with an unknown flag for a point that was not there, a cut through a
  unit of video memory that was wrong at both ends): each is now tested on a call that would succeed without the
  fault. New cases are in the list above: a point with the newest value, an exec that waits for two things, no
  memory for a point when nothing is allocated after it, a set behind another job, the lower and the upper cut
  alone through a large entry, what the card is asked to forget when the cut is in either half of a unit or
  entry, a damaged table, the buffer layer's own refusals, each engine's own counter, the queue limit, the RC6
  cases, the test entry's three looks told apart, a slot that keeps its entry.
- The tests' own conduct. A test that cannot go on after a failed check ends there, instead of reading through a
  pointer the driver did not hand out; the sequence is not run several hundred times with failing memory when it
  does not pass once; every wait in the tests' helpers has an end.
- The model: the three additions named at the start of this part (freed memory kept, pages freed twice, a copy
  at an address the process does not have), and the count of pins the driver should have refused.
- The code, five changes. Putting a set on a timeline compared fences where comparing their queues says the
  same, and no longer does. `xe_pt_split` refused a unit of video memory that `xe_vm_unbind_range` has refused
  before anything is changed, and no longer does. `xe_vm_unbind_range` had a path of its own for a range that
  cuts nothing, which did what the general path does. The RC6 registers were remembered before the GuC was sent
  the request and forgotten when the request could not be sent, also when an earlier start had handed RC6 over:
  they are now remembered once the request is sent, and what the first start found stays. And the search in
  `xe_vm_unbind_bo` now moves on by where a mapping ends, so that it comes to an end whatever a mapping looks
  like: with a bug that left a mapping of no length behind, it never did. (Earlier, before the first full pass:
  `fence_find_point` lost two checks that a third one covers, the ban question a guard, and the request to
  forget is made from the mappings that went and the entries that were replaced, not from the range asked for.)

The final pass, on the code that then ran on the card: **275 bugs; 268 fail checks**; 1 fails 15 checks and
then makes the test program fall over; 2 make it fall over without a failed check; 4 pass every test.

- `bind-puts-every-bo` (a bind lets go of every buffer it looked up, not only of the user pointers it made):
  the in-driver client test and the tests of level 6 fail, then the driver reads a buffer it has freed.
- `range-nomem-ignored` and `split-no-child`: the first leaves out the error when there is no memory for the
  second half of a mapping, the second does not record the table that replaces an entry. Either way the driver's
  next statement goes through a null pointer, and the test program stops there.
- `split-readback-off` and `split-fail-leaks`: the read-back of the one write that puts a new table in place,
  and the clean-up when the new table could not be written. The model's video memory holds what is written
  through a window, so neither can happen there; `xe_pt_bind` has the same read-back since level 4, for the card.
- `walk-init-needs64k`: the walk's refusal of a lone 4 KiB entry of video memory. `xe_vm_bind` refuses such a
  mapping before the tables are touched; Linux has this one as a warning.
- `rc-save-on-failure`: a GuC that could not be sent the RC6 request is taken to hold RC6. The model's channel
  always takes the request at that point, and all the bug would do is put back two values read a moment before.

Not in the pass: the XNU side (`os-xnu.cpp`: pinning a process's pages, the clock) and the test program, which
the model cannot run; they are what the runs on the card are for.

Level 9 on the card (ArcXe 0.8.0, 2026-11-14/15, one boot, 48 bring-ups). The machine was rebooted once. It
came up at the first attempt, 64 s after the reboot was asked for, with no failed attempt and no panic report.
Everything below ran in that boot, with the build the final bug-injection pass was made on.

- The levels below. Levels 1 to 7: one to three runs each, all passing. Level 8: 33 bring-ups. Its controls were
  run before their stages, as at level 8: `wa-no-gt=1` failed at stage 39 with 13 of 13 registers wrong,
  `wa-no-whitelist=1` at 41 with all four entries missing, `wa-no-lrc=1` at 42, `no-mocs=1` at 43 with 32 of 32,
  `pc-no-start=1` at 44, `no-job-timer=1` at 45, and each stage then passed. `skip-reg-sr=1` did not fail this
  time, and could not: the two runs before it in this boot had been plain ones, which write the engines'
  registers, and registers keep their values from one bring-up to the next (my ordering; at level 8 it was run
  first). 20 full runs reached `job-timer` and served; the timer took the test's job away after 503 to 511 ms.
- What a whitelist slot does (stage 41's test entry): in 27 of 27 runs that reached the stage, `RING_CMD_CCTL`
  of rcs0 (`0x20c4`, on no list, holding `0x102`) was stored by a client's batch as 0 with things as they are,
  as `0x102` with a read-only entry for it in slot 3, and as 0 again with the slot emptied. So on an A750 a
  slot gives a batch a register, the entry is what does it, and taking the entry out takes the register away:
  what level 8 could not show with Linux's own entries.
- The calls ANV makes, from a process (`arcxe-client --anv`, 200 submits: 1407 calls, 217 jobs, 72 checks). The
  first run passed every check; nothing in the driver was changed after it. 71 complete sequences ran, every
  check passing in each: 40 alone as an administrator's process (20 of them in a row on connections of their
  own; one with 2000 submits: 12,207 calls, 2017 jobs; at level 6, where waits poll, at level 7 and at level 8;
  one with RC6 under the GuC), 30 as three processes at the same time, and one as an ordinary user's process
  (`client-any-user=1`). Each began and ended with 0 KiB of system memory and 35008 KiB of video memory in use
  (the driver's own). In one run the card read 12 pages of the process's own memory and wrote into each: the
  kernel side of user pointers (`IOMemoryDescriptor` on the task's range, prepared) ran here for the first time.
  The engine's timestamp counted 399,920 cycles in 20,826 us, for 399,859 at 19.2 MHz.
- Times. From the exec call to the return of the wait for its fence, over the 200 submits of a run: 56 us at
  best and 63 us on average at level 7, 62 and 70 us at level 6, and at level 8 65 to 68 us at best and 79 to
  86 us on average in a run right after a bring-up, 77 us on average with RC6 under the GuC, 180 to 260 us in
  twenty runs in a row, and about 400 us with three processes at once. (The level 8 figures are the GuC's
  frequency control at work, as at level 8: little jobs run at the lowest frequency. That is my reading; the
  frequency was not read during these runs.)
- Three processes at once. In the first attempt each process failed one to four of its 72 checks, 15 sequences
  in all: only the ones that compare how much memory the device says is in use with what it was when the
  process opened it. That figure is the whole device's, so it cannot hold while other processes make and free
  buffers; every call and every job passed, and afterwards the device was back at 0 and 35008 KiB. The mistake
  was the test program's: `--anv-shared` leaves those four comparisons out (68 checks), and with it 30 of 30
  sequences passed, three at a time. The driver was not changed.
- Processes that exit in the middle. `--anv-hold` (9 times, twice of those beside other processes) exits with
  12 pages of its memory pinned, a sparse resource bound, five queues and every buffer open; `--anv-die-waiting`
  (8 times) also has a job on the engine that never ends and a thread asleep in a wait for the timeline point
  that job was to signal. After every one of them a process that opened the device found 0 KiB of system
  memory and 35008 KiB of video memory in use, and the next sequence passed all 72 checks. Seen from outside
  that is the core's count; how many of the kernel's own pins are live is not published by this build.
- The old test program: 24 runs against the new build, every check passing (38 to 45 checks; each of `--hang`,
  `--hang-noarb`, `--hang-alone`, `--fault`, `--leak`, `--die-waiting` and 20,000 jobs once).
- RC6 under the GuC (`pc-gucrc=1`), for the first time on a card. The bring-up found `RC_CONTROL` 0 and
  `RC_STATE` `0x40000`, handed RC6 to the GuC, passed all of level 8, and the old test program and the sequence
  passed under it. The next bring-up took RC6 back and found the two registers as they had been: 0 and
  `0x40000`. The GT still sleeps afterwards: the RC6 residency counter advanced by 97.4% of 41.5 s that were
  idle but for one bring-up (95.1% over the three minutes before the GuC had RC6, which held client runs). One
  thing did not go back: the RC idle hysteresis register read 0 before and `0x61a` in every bring-up after.
  The GuC writes it, and neither Linux nor this driver puts it back.

What the card did differently from the model at level 9: nothing that made a check fail in the driver. The
model's process was alone, so the test program's comparison of device-wide memory figures had never met
another process (above). The GuC leaves a third register changed when RC6 is taken back from it; the model's
GuC wrote two. What did not run on the card: any failure path (no memory, a pin that is refused or short,
a process's memory that cannot be read, a card that does not confirm forgetting a range); a cut through a
2 MiB or 1 GiB entry that maps memory (on the card the entries cut were the null heap's, entries of nothing,
down to pages, and 64 KiB units); a map or unmap under a batch that is waiting on the engine with the new code
(level 4's stage does it with the old calls); read-only user pointers; points out of order, sets of fences
from more than one queue beyond the one many-to-many copy of the sequence, and every refusal; the second read
of an engine's timestamp when its upper half changes; RC6 put back on a wedged device.

With a real `dg2_guc_70.bin` at `tests/host/fw/dg2_guc_70.bin` (or passed as an argument), the last six tests
parse Intel's actual image and run the level 2, level 3, level 5, level 6, level 7 and level 8 bring-ups with it (its 8 MiB
of private data decides where everything in the ADS lands).

## 5. Building and installing

`build/build_kexts.sh` compiles the core as C (`-std=gnu11`) and the IOKit side as C++17 with the kernel flags the
reference uses (`-mkernel -fapple-kext -nostdinc`, Kernel.framework headers), links with
`-Xlinker -kext -lkmodc++ -lkmod -lcc_kext`, and writes each kext's list of imported kernel symbols.

`package/install.sh` follows the reference's order: test-build the Auxiliary Kernel Collection with the new kexts
(`kmutil create … --allow-missing-kdk`, all kexts owned by root, because macOS 26's kmutil skips others silently)
before anything changes, back up, install, build the real collection beside the live one, check the bundle IDs are
in it, then swap it in. The test build is not a formality: it refused the first version of `ArcXeFB`, which used a
kernel function macOS 26 does not export to kexts, before anything had been installed. The kexts are not injected
by OpenCore: `ArcXeFB` links against IOGraphicsFamily, which is only in macOS's own kernel collections.

## 6. Mesa's Vulkan driver on ArcXe

Level 9 ended with a list of what a port of Mesa's Intel Vulkan driver (ANV) has to do on its side. This section
is that port: Mesa is built for x86_64 macOS with a small patch, and its ANV runs on the A750 through
`ArcXe.kext` as level 9 left it. (A defect that turned up on the way, and that ANV does not run into, is fixed in
0.8.1; everything below ran on 0.8.0 and again on 0.8.1.) It is headless: there is no window-system code, and nothing
above Vulkan yet. A test program loads the driver by itself, without a Vulkan loader.

### What is built, and from what

`build/build_anv.sh <mesa clone> <toolchain> <out>` produces `libvulkan_intel.dylib` from three things:

| | |
|---|---|
| `anv/MESA_BASE` | Mesa commit `90a959eb`, the `mesa-26.3.0-rc3` tag, the one the reference builds NVK from. The tree is exported from a clone with `git archive`, so there is no `.git` in it |
| `anv/anv-macos.patch` | this project's changes to 27 of Mesa's files (312 added lines, 37 removed) |
| `anv/arcxe/` | four files Mesa does not have, copied to `src/intel/dev/arcxe/`: `intel_arcxe.[ch]` (the connection to ArcXe), `intel_arcxe_drm.c` and `libdrm/xf86drm.h` (the libdrm functions ANV uses, on top of it); and with them `kexts/ArcXe/arcxe_uapi.h` and `kexts/ArcXe/arcxe_metal.h` (the accelerator's client type) |

The driver is cross-compiled, as the reference's NVK is: the build machine may be an arm64 Mac, the compiler is
Apple's with `-arch x86_64 -mmacosx-version-min=15.0`. ANV keeps a few internal shaders in OpenCL C
(`src/intel/shaders/*.cl`); Mesa compiles them at build time with two tools of its own, `mesa_clc` and
`vtn_bindgen2`, which must run on the build machine and must come from the same tree, so the script builds them
first, natively. Nothing is downloaded during a build (`--wrap-mode=nodownload`). Two release builds in different
directories gave the same file, byte for byte (the build directory is inside the source tree and paths are mapped
out of the objects, as in the reference). The library links only what every Mac has: libSystem, libc++, zlib,
expat, IOKit and CoreFoundation; the script refuses anything else, and any strong symbol left unresolved.

`build/anv_toolchain.sh <dir> fetch|build` sets up what the build needs, in one directory and nothing
system-wide. It needs the user's decision to download (about 1.6 GB), so `fetch` is a step of its own.

| Tool | Why |
|---|---|
| LLVM and clang 22.1.8 (LLVM's own macOS arm64 binary), SPIRV-LLVM-Translator v22.1.8, SPIRV-Tools | `mesa_clc`: OpenCL C to LLVM IR to SPIR-V. Mesa requires the translator's version to be the LLVM's |
| SPIRV-Headers, twice | the release that SPIRV-Tools is built with, and the revision the translator names in its `spirv-headers-tag.conf`: it does not compile against the release |
| glslang | Mesa requires `glslangValidator` for any build with the Intel Vulkan driver; it also compiles the test program's shaders |
| CMake, Ninja, meson, Mako, PyYAML, pkgconf | to build the above and Mesa. macOS has no pkg-config, and Mesa finds the translator only through it |

Four things about that toolchain cost time and are now in the scripts:

- **LLVM's release is built with LTO.** Its static libraries hold LLVM 22 bitcode, which Apple's linker (an LLVM
  17) cannot read. What links against them (`llvm-spirv`, `mesa_clc`) is compiled by Apple's clang and linked by
  the release's own `ld64.lld`.
- **LLVM's release carries a libc++ of its own**, beside its libraries, where `-lc++` finds it first. LLVM's own
  programs use the system's. A `mesa_clc` linked against the bundled one loaded both (macOS loads the system's
  into every process) and aborted in `std::locale::~locale` on its first shader. The system's libc++ is now named
  by its path in the SDK.
- **pkgconf leaves out `-I` and `-L` of what it takes for system directories**, by default those of its own
  prefix, which is where SPIRV-Tools and the translator are. It is built with the system's directories named.
- **With LLVM's `bin` on `PATH`, meson took LLVM's clang for the driver's compiler.** The cross file names
  Apple's by path.

### What is changed in Mesa

Mesa's Intel drivers hold a DRM file descriptor and say everything through it. The port keeps that: Mesa goes
on holding an `int fd`. `intel_arcxe_open()` makes the connection (`IOServiceOpen`), opens
`/dev/null` and remembers which connection belongs to that descriptor, so the descriptor is a real one and a
`close()` or `dup()` of it somewhere in Mesa is harmless. The connection is tried on the accelerator service
first (type `AXE2`, while that service is published) and on the `ArcXe` service itself otherwise (type `AXE1`):
a sandbox that lets a process use a GPU names the class `IOAccelerator` and never `ArcXe`
([section 8](#a-browsers-gpu-process-on-the-card)). `/dev/null` is opened for reading only, for the same
reason: nothing is ever read from or written to that descriptor, and such a sandbox refuses the write. Where a
sandbox refuses even that (WebKit's GPU process), the descriptor is on the library's own file, which a process
that loaded it may read ([section 8](#webkits-gpu-process)). Mesa's own virtio layer (`src/intel/dev/virtio`),
which also reaches a kernel driver by another way than `ioctl`, was the model for where the hooks go.

| What level 9 said the Mesa side must do | How it is done | Where |
|---|---|---|
| find and open the `ArcXe` service instead of a DRM device node | `drmGetDevices2` lists the `ArcXe` services of the I/O registry as DRM devices with a render node only; the node's "path" is `arcxe:<registry entry ID>`; PCI IDs and address come from the properties of the PCI device the service is attached to (`vendor-id`, `device-id`, `revision-id`, `reg`). ANV's two `open()` calls become `intel_arcxe_open()`, its three `close()` calls `intel_arcxe_close()`. The runtime's device enumeration, `intel_get_device_info_from_fd` and the kernel-driver detection (`drmGetVersion` must say `xe`) are compiled as they are | `intel_arcxe.c`, `intel_arcxe_drm.c`; `anv_physical_device.c`, `anv_device.c`, `anv_private.h` |
| every call through `IOConnectCallMethod` | `intel_ioctl()` calls `intel_arcxe_ioctl()`: the selector is the low byte of the request (or, to a kext of interface version 3, ArcXe 0.25.0, the selector 256 with that byte as a scalar, which WebKit's sandbox lets through unreported: [section 8](#webkits-gpu-process)), the structure's size is in the request (BSD's `_IOC` encoding, which `drm.h` uses outside Linux), the one scalar that comes back becomes `errno`. `drmIoctl` is the same call. Mesa's sync provider (`util_sync_provider_drm`, in `u_sync_provider.c`) is compiled as it is, because the `drmSyncobj*` functions it calls exist, and `vk_drm_syncobj.c` reaches them through it (the patch only declares the provider for `HAVE_INTEL_ARCXE`, in `u_sync_provider.h`, and leaves the sync type's four descriptor functions out of `vk_drm_syncobj.c`: the last row) | `intel_gem.h`; `intel_arcxe_drm.c` |
| map buffers with ArcXe's map call | `xe_gem_mmap` calls `intel_arcxe_bo_mmap()`, `anv_device_unmap_bo` calls `intel_arcxe_bo_munmap()`. ArcXe maps a whole buffer at an address it chooses; ANV maps parts, and the same buffer many times when it holds many small allocations. So a buffer has one view in the process, made at its first mapping and taken away with its last, and ANV's mappings are counted pointers into it. A view outlives its handle, as on Linux | `xe/anv_kmd_backend.c`, `anv_allocator.c`; `intel_arcxe.c` |
| absolute timeouts and engine timestamps on the driver's clock | in one place, `intel_arcxe_ioctl()`. For `SYNCOBJ_WAIT` and `SYNCOBJ_TIMELINE_WAIT` the absolute time, which Mesa takes from `CLOCK_MONOTONIC`, is turned into what is left of it and added to `CLOCK_UPTIME_RAW` (0, negative and `INT64_MAX` mean the same on both); the structure is copied, so a call that is repeated converts the caller's time again. For `DEVICE_QUERY` `ENGINE_CYCLES` the query is made with `ARCXE_CLOCK_ID` and the CPU time moved to the clock that was asked for by the difference of the two clocks, read between two looks at the driver's | `intel_arcxe.c` |
| offer nothing that passes file descriptors | the extension table: no `KHR_external_memory_fd`, `_semaphore_fd`, `_fence_fd`, `EXT_external_memory_dma_buf`, `_acquire_unmodified`, `EXT_image_drm_format_modifier`, `EXT_physical_device_drm`, `EXT_queue_family_foreign`, `EXT_map_memory_placed` (and its three features). External buffer and image properties report the two descriptor handle types as unsupported. The sync type has none of its four descriptor functions, from which the runtime derives that semaphores and fences have no external handle type. `EXT_external_memory_host` stays: host pointers work | `anv_physical_device.c`, `anv_formats.c`, `vk_drm_syncobj.c` |

What building for macOS needed besides:

- **"libdrm" without `HAVE_LIBDRM`.** Mesa's build takes `dep_libdrm` to be found, which adds the sync provider and
  `vk_drm_syncobj.c`, but `HAVE_LIBDRM` is not defined: that macro also switches on the DRM window-system code
  (dma-buf, sync files, KMS), and there is no DRM here, only the calls. A second macro, `HAVE_INTEL_ARCXE`, marks
  the places that changed.
- **`futex`.** ANV's allocators call `futex_wait` and `futex_wake`, which Mesa has for Linux, the BSDs and
  Windows. On macOS they are `os_sync_wait_on_address` and `os_sync_wake_by_address_*` (macOS 14.4). Only those
  two functions were added: `UTIL_FUTEX_SUPPORTED` stays 0, so the locks of Mesa's util keep the pthread
  implementation they have always had on macOS.
- **Weak entry points.** The entry-point tables name every Vulkan function as a weak symbol, and the ones ANV
  does not have stay undefined (about 10,900 of them). The macOS linker accepts that only with
  `-undefined dynamic_lookup`, which Mesa's own macOS driver (KosmicKrisp) uses too. Since that also hides a
  real missing symbol, the build script looks for undefined symbols that are not weak and stops on any.
- **`vk_image::drm_format_mod`** exists only on Linux and the BSDs in Mesa and ANV reads it everywhere; the field
  now exists on macOS as well and always holds "no modifier" (the reference makes the same change).
- **Anonymous files.** ANV's state tables are backed by an unlinked temporary file on Linux (a memfd), which
  ANV maps again, larger, each time a table grows. macOS has no memfd, and Mesa's fallback, a file in a
  temporary directory, needs a directory the process may write: a browser's GPU process has none, and
  `vkCreateDevice` failed there (`anv_allocator.c:137`, [section 8](#a-browsers-gpu-process-on-the-card)). The
  port has no file: a table's whole range (1 GiB of addresses) is reserved once as anonymous memory, which the
  kernel backs page by page as it is touched, and growing is saying that more of it is in use. (Until 0.18.0
  the file was made in the user's own temporary directory; Mesa's `os_create_anonymous_file` is still changed
  to use that directory, and nothing in the driver calls it any more.)
- **Options.** expat is the SDK's, so the batch decoder (`INTEL_DEBUG=bat`) is in the build. The on-disk shader
  cache is off: the driver writes nothing into a home directory. Ray tracing is compiled (Mesa's default).
- **Two extensions that need a window system** (`VK_EXT_headless_surface`, `VK_EXT_hdr_metadata`) are offered
  only with one. Mesa offers them whatever was built, and without a platform each then lacks the extension it
  depends on. The conformance tests found this (section 7).
- **A fence in Mesa's tracing code that was never set up.** `u_trace_flush` allocates its job with zeroes and
  hands the fence in it to a work queue. Where Mesa's fences are futexes, as on Linux, a fence of zeroes is a
  signalled fence; elsewhere it is a mutex and a condition variable that were never initialised. The fence is
  now initialised and destroyed. The conformance tests found this too, with a build with assertions
  (section 7).
- **A break out of a selection that Mesa's SPIR-V front end dropped** (`src/compiler/spirv/vtn_structured_cfg.c`,
  one character: `|=` for `=`). SPIR-V lets a block inside a selection branch to the selection's merge block,
  and Mesa gives such a selection a loop of its own to break out of when the branch is not simply the end of
  one of its sides. It decides that for each such block in turn, and wrote the answer over the last one: a
  block that needs the loop, followed by one that does not, left the selection without it, the first block's
  break was not written at all, and the blocks behind it ran. Compilers that write SPIR-V from GLSL do not
  make that shape; the translator does, of a loop that ANGLE has rewritten
  ([section 8](#a-browsers-gpu-process-on-the-card), item 9). The fix is not specific to this port.
- **What a sandbox may refuse** (`src/util/os_misc.c`, `rand_xor.c`, `u_debug.h`), found in WebKit's GPU process,
  whose profile lists the system calls and `sysctl` names a process may use ([section 8](#webkits-gpu-process)):
  the page size is libSystem's `vm_page_size` and not `sysconf`, which asks `sysctl` for `hw.pagesize` (refused:
  no page size, no device); the machine's memory is `sysctl`'s `hw.memsize`; the random seed comes from
  `getentropy`, not `/dev/urandom`; and whether the process is set-user-ID or set-group-ID is `issetugid()`,
  not a comparison of `getegid()` with `getgid()` (`getegid` was refused, and the process looked set-group-ID,
  which takes away its environment and its cache).

Not changed: the i915 backend and everything for other generations is still compiled, as in Mesa. The common
window-system code is compiled with no platform, so there are no surfaces and no swapchains.

### The test program

`tools/arcxe-vk.c` loads the driver with `dlopen`, negotiates the loader interface (version 5), takes every
function from `vk_icdGetInstanceProcAddr` and calls the driver directly. Five parts:

- **info**: instance, the physical device with its properties, heaps, memory types and queue families; none of
  the extensions above may be listed, and semaphores, fences and buffers must report no descriptor handle type.
- **device**: `vkCreateDevice`, in which ANV submits its own first batches (the device's initial state, per
  queue) and waits for each; then an empty command buffer with a fence.
- **triangle**: a 256 x 256 RGBA8 image in video memory as a colour attachment, a vertex buffer with three
  vertices (position and colour), a vertex and a fragment shader, dynamic rendering with a clear, a copy of the
  image into a mapped buffer, and a check of all 65,536 pixels. The corners are at whole pixel coordinates and the
  slanted edges pass a quarter of a pixel from the nearest pixel centres, so the covered set is exact: 8192
  pixels. Tolerances: 8 pixels on the wrong side of an edge, 2 of 255 per channel inside, none for the clear
  colour. The clear colour changes with the frame, so an old picture is noticed.
- **compute**: a compute shader writes `index * mul + add` into 65,573 words of a storage buffer (not a multiple
  of its group size) and must leave the 16 words after them alone; `mul` and `add` are push constants and change
  with the frame.
- **plumbing**: what the port changed, through Vulkan: a fence and a timeline wait that must time out after the
  time given; calibrated timestamps of the card and of `CLOCK_MONOTONIC_RAW`, taken twice; two 4 KiB allocations
  that ANV puts into one buffer, one unmapped while the other is used; and 64 KiB of the process's own memory
  imported as a host pointer, which the card fills.

`--frames n` repeats triangle and compute on one device, `--loop n` the whole sequence on devices of their own,
`--die-mid` exits after a draw was submitted, without waiting and without giving anything back, and `--hang`
first hands the card a compute shader that never ends (section 7). `--driver` also takes a library with
`vkGetInstanceProcAddr` instead of a driver, which is how the conformance tests load it. The shaders are
in `tools/arcxe-vk-shaders/`; `tools/arcxe-vk-spv.h` is their SPIR-V, checked in.

### On the card

All of it ran on the A750 with the loaded ArcXe 0.8.0 at level 8, in one boot, without a change to the kext,
and then once more after the boot into 0.8.1. The figures are those of the first runs, on 0.8.0, unless said.

- **The layer first, without Mesa.** `tools/arcxe-layer-test.c`, which uses only `intel_arcxe.c` and
  `intel_arcxe_drm.c`, found the card (`arcxe:100000456`, `8086:56a1` revision 8 at `03:00.0`), read the driver's name (`xe` 1.1.0),
  waited 250 ms on a sync object in 252.14 ms, and got the render engine's timestamp against four clocks, each
  within 31 µs of that clock. Its first version crashed: see the defect below.
- **ANV found the card** as "Intel(R) Arc(tm) A750 Graphics (DG2)", Vulkan 1.4.363, with three heaps: 7872 MiB
  on the card that the CPU cannot map, 256 MiB on the card that it can, 1024 MiB of system memory (the limit
  `client-sysmem-mb`); two queue families (render, copy); 188 device extensions.
- **`vkCreateDevice` worked at the first attempt** (7.4 ms): the first batches ANV wrote ran. An empty command
  buffer took 0.33 ms from submit to its fence.
- **The triangle was right at the first attempt**: 8192 of 8192 pixels covered, none on the wrong side, the
  clear colour exact, every pixel inside exactly the blend the barycentric weights give (worst difference 0 of
  255). Compiling the two shaders into a pipeline took 3.5 ms, a frame 0.34 ms. This is the first shader the
  stack has run on the card.
- **The compute shader** wrote all 65,573 values and left the guard words alone; pipeline 2.9 ms, a run 0.34 ms.
- **Plumbing**: waits of 60 ms and 40 ms timed out after 60.15 and 42.14 ms; 26.502 ms on the CPU's clock were
  26.505 ms on the card's (508,888 ticks of 52.083 ns); the second of two allocations in one buffer stayed usable
  when the first was unmapped; the card filled 16,384 words of the process's own memory and nothing around them.
- **Repeated**: 1000 frames on one device (1.5 s); 50 sequences in a row, each on a device of its own; three and
  five processes at once (five times 10 sequences of 50 frames); 32 processes that exited in the middle, alone,
  ten in a row and three at a time beside running ones. Every check passed (about 130,000 in all, with a debug
  build with assertions and with the release build), and after every group the driver had what it had before in
  use: 0 KiB of system memory, 35,008 KiB of video memory. `arcxe-client` and `arcxe-client --anv` pass afterwards.
- **Again on 0.8.1**, with the same two builds of the driver: the layer test, everything once, 1000 frames with
  each build, 50 sequences in a row, five processes at once, 16 processes that exited in the middle: about 70,000
  more checks, none failed, memory in use as before. The picture the card returned is the same file as on 0.8.0
  (sha256 `b6d50efa6cf56161...`). `vkCreateDevice` took 12.4 ms on that boot, an empty command buffer 0.21 ms.
- An ordinary user gets no device (`client-any-user` was left off).

**What the card and the driver showed.**

- *A defect in ArcXe 0.8.0, in `os-xnu.cpp`, that Mesa does not run into.* When a process maps a buffer a second
  time, IOKit returns the mapping it already made (same address), and the driver's unmap of one view called
  `unmap()` on that shared object: the other view was gone with it. The layer test did exactly that and faulted on
  its first access after the unmap. Mesa's layer has one view per buffer for its own reasons, so it never asks
  for a second. Fixed in 0.8.1, below.
- `IOConnectGetService` returns nothing for this user client, so the layer remembers the registry entry it opened.
- `ETIME` is 101 on macOS (62 on Linux). The driver answers with macOS's numbers and Mesa compares with macOS's,
  so nothing had to be translated.
- Mesa prints "Support for this platform is experimental with Xe KMD": upstream, a DG2 on `xe` is not the
  supported combination (it is on i915). Nothing misbehaved.

**ArcXe 0.8.1: a view of its own every time.** `xe_os_user_map` now asks IOKit for a mapping that is never one
that exists already (`kIOMapUnique`). So that the model can show the difference, the options of that call are
plain C in `kexts/ArcXe/arcxe_iomap.h` (`os-xnu.cpp` checks at compile time that the values are IOKit's), and the
model's `xe_os_user_map` does with them what IOKit does: without "anywhere" the mapping fails; without "unique" a
process is handed the mapping it already has of the same memory, one more reference to the same object; and an
unmap takes that object out of the process for every holder. `mock_user_view_live()` says whether an address is
still mapped. The host test maps a buffer twice, in system and in video memory, gives one view back and asks for
the other (50,839 checks in all now; 51,075 with the real firmware).

*Bug injection* (five bugs in `arcxe_iomap.h`): without "unique", which is 0.8.0, 12 checks fail; without
"anywhere" the test program stops; a view of video memory that is not write-combined fails 45; a wrong value
for the flag passes the model, which only compares the names, and stops the kext build at the compile-time
check; system memory always mapped write-combined survives: the model does not know how a view of system memory
is cached, and on a card it would only be slower.

*On the card.* `arcxe-client` maps a buffer twice, in system and in video memory, writes through one view, reads
through the other, gives the first back and probes the second with a write into a pipe, which the kernel answers
with `EFAULT` where the process would have faulted. Built from the new source and run against the loaded 0.8.0
before the reboot, it failed 4 of 54 checks, those and no others: both views at one address (`0x10adbd000`), the
second gone after the first unmap. After one reboot into 0.8.1 (up at the first attempt, 51 s, no new panic
report) all 56 pass: the views are 64 KiB apart (`0x10fa8a000` and `0x10fa9a000`) and the second stays. Levels 1
to 8 pass on 0.8.1 (level 8 three times), and so do `arcxe-client --anv` alone, ten times in a row and three at
once, `--leak` and `--anv-hold`, with memory in use back at 0 KiB and 35,008 KiB.

**What did not run** with this test program. Nothing with a window system, and of Vulkan only what the program
uses: no textures or samplers, depth, blending, multisampling, geometry or tessellation, indirect draws (which
is where ANV's OpenCL shaders are used), queries, sparse resources, the copy queue family from an application,
ray tracing, video; and no job of ANV's was made to hang. Section 7 is about most of that. None of Mesa's own
unit tests has run, and no speed was measured beyond the times above.

## 7. Khronos's conformance tests on the card

Section 6 ended with one triangle and one compute shader. This section is the measure it named as missing:
Khronos's Vulkan conformance tests (dEQP-VK, from VK-GL-CTS), built for x86_64 macOS and run against
`libvulkan_intel.dylib` on the A750. A part of the suite is run, chosen for what the kext and the Mesa port do;
nothing here is a claim of Vulkan conformance.

### What is built, and from what

`build/build_deqp.sh <toolchain> <out> fetch|build|pack` does it, with the toolchain `build/anv_toolchain.sh`
made (CMake, Ninja, Python) and Apple's compiler.

| | |
|---|---|
| VK-GL-CTS | tag `vulkan-cts-1.4.6.2`, commit `f6a29701`. ANV reports Vulkan 1.4.363 on this card, and 1.4.6.2 is the release Mesa's own CI builds at this project's Mesa commit (`.gitlab-ci/container/build-deqp.sh`), so Mesa's lists of what it expects to fail (`src/intel/ci/`) are about the same tests |
| two commits on top | `541ed087` and `b1a2490a` ("Check requirements in checkSupport", parts 11 and 12), which Mesa's CI applies to that release. They touch the test sources of `binding_model`, `conditional_rendering` and `ssbo` only. Mesa applies two more, for Android and for GCC |
| what the suite builds with | SPIRV-Tools, SPIRV-Headers, glslang, Vulkan-Docs (the suite generates its Vulkan headers from `vk.xml` during the build), amber, jsoncpp, libpng 1.6.50, zlib 1.2.13, Vulkan-Video-Samples, a video generator and one RenderDoc header: what the tag's own `external/fetch_sources.py` pulls in, each at the commit or with the checksum that script names |

`fetch` takes only the named commit of each repository (`git fetch --depth 1`), so git checks what arrives against
the commit ID, and the three plain files against the suite's SHA-256 values: about 85 MB to download, 1.8 GB on
disk. It needs the user's decision to download, like the Mesa toolchain. `build` cross-compiles the one target
`deqp-vk` for x86_64 (`-arch x86_64 -mmacosx-version-min=15.0`, release) with the suite's own macOS platform code;
a clean build takes seven minutes on a ten-core Apple silicon Mac and 1.2 GB. `pack` collects what the machine
with the card needs: `deqp-vk` (65 MB stripped), its data directory, the case lists of the subset, the shim
below and the scripts of `tests/cts/`, 110 MB, and the driver is put beside the shim.

Three things about that build cost time and are now in the script:

- **CMake took this Mac's Homebrew for the system.** The suite looks for a zlib and a libpng on the machine
  before it uses the ones it fetched. It found `/opt/homebrew/lib/libpng.dylib`, an arm64 library, put
  `/opt/homebrew/include` on every compiler command line, and failed 1390 files later, at the link. Its
  subprojects had also picked Homebrew's Python. The search for libpng is now switched off, Homebrew's and
  MacPorts' prefixes are ignored, the Python is named, and the script stops if the generated build names
  anything outside the SDK and the output directory.
- **zlib 1.2.13 does not compile against a current macOS SDK** (its `zutil.h` defines `fdopen` away on a Mac,
  which breaks the SDK's `stdio.h`). zlib is the SDK's, which every Mac has, as in the Mesa build; libpng is
  the fetched one.
- **The suite's video tests are not in a macOS build**: its own `CMakeLists.txt` leaves them out there. They
  report "not supported", and none is in the subset.

`deqp-vk` links only what every Mac has (libSystem, libc++, libz, libobjc and the Cocoa, AppKit, QuartzCore and
OpenGL frameworks its platform code names); the script refuses anything else.

### No Vulkan loader

A program written for a Vulkan loader opens a library and takes `vkGetInstanceProcAddr` from it by name;
`deqp-vk` does that with the file given as `--deqp-vk-library-path`. Mesa's driver exports only what a loader
looks for (`vk_icdNegotiateLoaderICDInterfaceVersion`, `vk_icdGetInstanceProcAddr`). `tools/arcxe-vk-icd-shim.c`
is the few lines between the two: a library that exports `vkGetInstanceProcAddr`, loads the driver that lies
beside it, negotiates the interface as `arcxe-vk` does, and hands every question to the driver. Nothing is
added, filtered or wrapped; what the tests call are the driver's own functions. `arcxe-vk --driver` takes such a
library too, and passes all its checks through the shim on the card. What a loader does besides is absent, and
one case of the subset notices (below).

### How a run is made

Everything is in `tests/cts/`, and runs on the machine with the card with the Python that macOS's Command Line
Tools bring (3.9, standard library only).

- **`run_cts.py`** runs a list of cases, 500 per `deqp-vk` process. It reads the suite's own result log (the
  `.qpa` file, which `deqp-vk` flushes case by case) while the process runs, so it knows which case is open. A
  process that dies loses that one case, recorded as `Crash` with the signal; one whose case stays open for 120
  seconds is killed and the case recorded as `Timeout`; a new process goes on with the cases after it. Every
  case of the list ends in `results.csv` with `deqp-vk`'s own word for it or with what happened to its process,
  and nothing is filtered out. After every such event it runs a command and keeps the output: here the last
  lines the kext wrote to the kernel log. It was tried first against a stand-in for `deqp-vk` that crashes,
  hangs, loses its device, skips cases it does not know and fails to start, each on request.
- **`run_subset.sh`** runs the groups one after another. Before each group the driver is brought up again
  (`level=8 auto=0 client-any-user=1`), so a group starts from a device nothing has used. After each group
  the old test client runs: its first line says how much memory the driver has in use, and its 56 checks say
  whether the device still serves. `deqp-vk` runs as an ordinary user; this is the first time ANV has run here
  for a user who is not root.
- **`subset.txt`** names the groups: lines of group, list file, beginning of the case names, and a step (every
  n-th case of the suite's own list). `make_lists.py` turns it into one case list per group and refuses a line
  that selects nothing. **`summarize.py`** makes the tables below from the results; **`mesa_lists.py`** looks
  the cases that did not pass up in Mesa's lists.

```bash
build/build_deqp.sh out/mesa-toolchain out/deqp fetch
```

```bash
build/build_deqp.sh out/mesa-toolchain out/deqp build
```

```bash
build/build_deqp.sh out/mesa-toolchain out/deqp pack
```

Copy `out/deqp/pack` and, into it, `libvulkan_intel.dylib` to the machine with the card, then there:

```bash
tests/cts/run_subset.sh out/deqp/pack out/deqp/results
```

```bash
python3 tests/cts/summarize.py out/deqp/results --fails out/deqp/results/fails.tsv
```

`run_subset.sh` takes group names after the two directories, and its settings from the environment:
`CTS_JOBS` (processes at once), `CTS_ENV` (variables for the driver), `CTS_DRIVER` (another build of the
driver), `CTS_CONFIG`, `CTS_CHUNK`, `CTS_CASE_TIMEOUT`.

### What is run, and why

The suite's list for a Vulkan 1.4 driver (`mustpass/main/vk-default`) has 3,247,552 cases. The subset is 252,646
of them in 21 groups. What the kext is asked for directly is taken whole or nearly; the rest of Vulkan is
sampled, every n-th case of the suite's list, to see how each kind of test fares on this build.

| Group | What is in it | Why |
|---|---|---|
| `info`, `api.smoke` | what the driver reports; six first draws | does it start at all |
| `api.device` | instance and device creation, also with allocations failing; versions; entry points | the port changed how a device is found and opened |
| `api.info` | every property, feature and format query | the port changed what is offered |
| `api.objects` | every kind of object created and destroyed: singly, many at once, as many as the driver takes, from several threads with one device and with a device per thread, with the application's allocator failing; command buffers; descriptor pools | handles, queues, address spaces and sync objects in the kext, from several threads of a process and from several devices at once |
| `api.buffers` | buffers of every size and usage, buffer views, requirements, fills and updates | buffer creation, binding, the copy queue |
| `api.images` | copies, blits and clears of images, 1 in 40 (clears 1 in 10) | video memory, the render engine's blits |
| `api.external` | external memory, semaphores and fences; DRM format modifiers and protected memory, sampled | what passes a file descriptor is left out by design; this shows the tests see it so |
| `memory` | allocation up to the heap's size, mapping in every pattern, binding, barriers, host pointers; whole | buffers, their mappings into the process, binds, user pointers |
| `sync`, `sync2` | fences, semaphores and events; timeline semaphores; signal order; every write operation followed by every read operation, on one queue and on two (version 2: 1 in 4) | sync objects, timelines, exec with syncs in and out, the copy engine beside the render engine |
| `sparse` | sparse buffers and images: binding, residency, rebinding, aliasing, mip tails, shader access; whole but for the device-group variants | the partial binds of level 9: a map over a range, an unmap of any range, the null heap |
| `draw` | plain, indexed, indirect, instanced and multi draws; with render passes whole, with dynamic rendering 1 in 4 | batches of every shape; indirect draws use ANV's own OpenCL shaders |
| `renderpass` | attachments, load and store operations, formats, resolves; 1 in 2 to 1 in 8 | |
| `pipeline` | the monolithic pipelines: the small groups whole, blend, depth, stencil, vertex input, multisample, images and samplers 1 in 2 to 1 in 60; pipeline libraries 1 in 100 | the bulk of the suite, thinly: state the kext's workarounds and context images are there for |
| `compute` | dispatches, indirect dispatches, workgroup memory | |
| `descriptors` | descriptor updates and copies; shader access to buffers and images, 1 in 4 to 1 in 40; uniform and storage buffer layouts 1 in 8 | |
| `shaders` | GLSL 1 in 4, SPIR-V assembly 1 in 10, subgroups 1 in 20, robustness 1 in 20, memory model, graphicsfuzz | the shader compiler of this build, on a system Mesa does not test it on |
| `textures` | filtering and formats 1 in 4, image load and store 1 in 2, ownership transfer between queues whole, host image copy 1 in 20, YCbCr 1 in 20 | |
| `stages` | queries, rasterization, tessellation, geometry, multiview, dynamic state, conditional rendering, transform feedback, fragment shading rate, mesh shaders, device generated commands, shader objects; whole to 1 in 100 | |
| `raytracing` | ray queries 1 in 20, ray tracing pipelines 1 in 10 | compiled into the driver by Mesa's default and never run here before |

Left out altogether: the window-system tests (there is no surface in this build), the video tests, three groups
for extensions ANV has on no system (cooperative vectors, data graphs, tensors), and the variants of what is
sampled (pipelines as shader objects or libraries beyond the sample, most of `image`).

The whole subset takes 86 minutes on the A750, one process at a time; three hours were allowed for it. A first,
thinner version of the list (82,292 cases) took 37 minutes and gave the same picture.

### The result

On the build that is left installed: ArcXe 0.8.1 (the kext of section 6, unchanged), `libvulkan_intel.dylib` from
`anv/anv-macos.patch` as it is now (release build, sha256 `de90ccd0e1b6db1b`), `deqp-vk` at `vulkan-cts-1.4.6.2`
with the two commits; level 8, an ordinary user, one process at a time, 2026-11-15. The same subset had run
before on the build without the last change to the patch (the fence of the tracing code, below; sha256
`9a99d96eab519eb9`): the same figures in every cell, and compared case by case, none of the 252,646 ends
differently in the two runs.

| group | cases | passed | failed | not supported | crashed | timed out | other | (warnings) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `info` | 21 | 20 | 0 | 1 | 0 | 0 | 0 | 0 |
| `api.smoke` | 6 | 6 | 0 | 0 | 0 | 0 | 0 | 0 |
| `api.device` | 447 | 435 | 2 | 10 | 0 | 0 | 0 | 0 |
| `api.info` | 8361 | 6515 | 0 | 1846 | 0 | 0 | 0 | 0 |
| `api.objects` | 637 | 570 | 0 | 67 | 0 | 0 | 0 | 4 |
| `api.buffers` | 5211 | 4135 | 0 | 1075 | 1 | 0 | 0 | 0 |
| `api.images` | 11857 | 4855 | 0 | 7002 | 0 | 0 | 0 | 0 |
| `api.external` | 641 | 62 | 0 | 579 | 0 | 0 | 0 | 0 |
| `memory` | 6297 | 5058 | 0 | 1239 | 0 | 0 | 0 | 0 |
| `sync` | 33167 | 20879 | 0 | 12288 | 0 | 0 | 0 | 0 |
| `sync2` | 16070 | 10175 | 0 | 5895 | 0 | 0 | 0 | 0 |
| `sparse` | 14827 | 10683 | 0 | 4144 | 0 | 0 | 0 | 0 |
| `draw` | 16676 | 15680 | 0 | 996 | 0 | 0 | 0 | 0 |
| `renderpass` | 15549 | 11781 | 0 | 3768 | 0 | 0 | 0 | 0 |
| `pipeline` | 37112 | 26345 | 0 | 10767 | 0 | 0 | 0 | 0 |
| `compute` | 2531 | 1495 | 0 | 1036 | 0 | 0 | 0 | 0 |
| `descriptors` | 9244 | 8506 | 0 | 738 | 0 | 0 | 0 | 0 |
| `shaders` | 23936 | 17477 | 0 | 6459 | 0 | 0 | 0 | 0 |
| `textures` | 20288 | 9811 | 0 | 10477 | 0 | 0 | 0 | 0 |
| `stages` | 25973 | 14064 | 0 | 11909 | 0 | 0 | 0 | 3 |
| `raytracing` | 3795 | 2074 | 0 | 1721 | 0 | 0 | 0 | 0 |
| **all** | **252646** | **170626** | **2** | **82017** | **1** | **0** | **0** | **7** |

"Passed" includes seven cases that pass with a quality warning (the last column); "failed" is `deqp-vk`'s Fail;
"crashed" and "timed out" are the runner's words for a process that died or was killed with the case open;
"other" would be a case of the list that got no result.

- **170,626 cases passed**, among them every case that ran of `memory` (5,058), `sync` and `sync2` (31,054),
  `sparse` (10,683), `draw` (15,680), `renderpass`, `pipeline`, `compute`, `descriptors`, `shaders`, `textures`,
  `stages` and `raytracing`.
- **No case timed out, and no job hung**: the longest case took 34 seconds (`memory.mapping…full.variable.
  implicit_unmap`, which maps and unmaps a whole heap), against a limit of 120.
- **The driver was left as it was found, 21 times of 21**: after every group it had 0 KiB of system memory and
  35,008 KiB of video memory in use, what it has after a bring-up, and the old test client passed its 56 checks.
- **The kext wrote no error line** into the kernel log during the run. The 21 bring-ups in between all ended
  serving.
- **What passed before still passes on this build.** After the run, at level 8: `arcxe-vk` 126 checks (125
  through the shim, 126 with the build with assertions), 1000 frames with 10,122 checks, the job that never
  ends (below); `arcxe-client` 56 checks and `arcxe-client --anv` 72; `tests/run.sh` 50,839 checks, 51,075 on
  the test machine with the real firmware. An ordinary user without `client-any-user=1` still gets no device.

### What did not pass, and whose it is

With the release build, five cases in all, counting the first, thinner run; three are left. A build with
assertions adds two kinds of stop, in the last two rows.

| Case | What happened | Whose | Evidence |
|---|---|---|---|
| `info.instance_extension_dependencies`, `info.device_extension_dependencies` | failed in the first run: `VK_EXT_headless_surface` and `VK_EXT_hdr_metadata` "missing dependency" | **the Mesa port**; fixed | Mesa offers both whatever was built, and both need an extension that exists only with a window system (`VK_KHR_surface`, `VK_KHR_swapchain`). This build has no platform (`-Dplatforms=`), which Mesa's CI never builds. `anv/anv-macos.patch` now offers them only with a window system; both cases pass in the run above |
| `api.device_init.create_instance_layer_name_abuse.basic` | fails: an instance is created although its layer names are nonsense | **not offered here by design**: there is no Vulkan loader | refusing a layer that does not exist is the loader's work; a driver is never shown the names. The case would pass through a loader and says nothing about the driver. It is left failing rather than answered by the shim, which adds nothing to the driver |
| `api.driver_properties.conformance_version` | fails: "wrong driver conformance version (not known)" | **the same on Linux** | ANV says 1.4.0.0, which this release of the suite no longer has in its list. Mesa's CI leaves the case out for every driver (`.gitlab-ci/all-skips.txt`: it "fails every few months") |
| `api.fill_and_update_buffer.dedicated_alloc.fill_buffer_vk_whole_size_device_address` | `deqp-vk` dies (SIGBUS, SIGSEGV) inside `vkAllocateCommandBuffers` | **the same on Linux**, where there is no compute-only queue | the case asks the suite for the compute-only queue family, gets -1 where there is none, and creates a command pool for family -1; ANV then follows a pointer out of its table (the crash report: `anv_cmd_buffer_init_batch_bo_chain`, an address in no mapping; with assertions: `pool->queue_family_index < device->physical->queue.family_count` in `anv_create_cmd_buffer`). Mesa lists the case as `Crash` on the three platforms it tests without compute queues (`anv-tgl-fails.txt`, `anv-rpl-fails.txt`, `anv-jsl-fails.txt`). Here there is no such queue because the kext does not set up the compute engines |
| 9 cases of `synchronization2.internally_synchronized_queues` with debug labels | pass with the release build; with assertions `deqp-vk` stops in `util_queue_add_job`: "`fence->signalled`" | **the Mesa port**; fixed | Mesa's tracing code (`u_trace_flush`, reached when a queue's debug label ends) allocates a job with zeroes and never sets up the fence in it. With futexes, as on Linux, a fence of zeroes is a signalled fence; on macOS it is an uninitialised mutex and condition variable, which the release build used as they were. `anv/anv-macos.patch` initialises and destroys the fence; all nine pass with assertions |
| 213 cases that copy or draw one slice of a 3D image (`api.image_clearing…3d`, `pipeline…render_to_image…3d`, `renderpasses…remaining_array_layers`) | pass with the release build; with assertions `deqp-vk` stops in `isl_surf_fill_state`: "`info->address % info->surf->alignment_B == 0`" | **Mesa's own**, with assertions only; not changed | a line added for the purpose printed the sum: the buffer's address is aligned (2 MiB), and what is not is the offset Mesa's blit code adds for the slice, a multiple of 4 KiB, while the surface it makes of the slice keeps the 64 KiB alignment of the 3D image it was cut from (`address 0x…fd434000 = buffer 0x…fd400000 + offset 0x34000; surf alignment 0x10000`). The kext's part in an address is the minimum alignment it reports, 64 KiB as on Linux, and the port changes nothing there |

The seven quality warnings are four cases of `api.object_management.alloc_callback_fail` ("allocation callbacks
not called": Mesa makes two kinds of object without asking the application's allocator) and three of
`fragment_operations.early_fragment` (a sample count of 0 with multisampled depth); neither touches the port.

**No defect of the kext was found**, so ArcXe stays at 0.8.1 and nothing had to be installed. In 252,646 cases,
on top of the first run's 82,292, nothing the kext answered made a case fail, no call was missing, and no job
had to be taken away. The Mesa port had three defects, all in what it offers or carries rather than in the
layer of `anv/arcxe/`: the two extensions and the fence.

### What is "not supported"

A third of the subset, 82,017 cases, ends as "not supported". `summarize.py --notsupported` sorts them by what
`deqp-vk` says:

| Kind | Cases | The main reasons |
|---|---:|---|
| left out by design: what passes a file descriptor or needs DRM | 5,838 | semaphores as descriptors (3,384), DRM format modifiers (2,264), fences and memory as descriptors, `dup`, descriptors sent over a socket, DRM device nodes |
| wants a queue this stack does not offer | 15,417 | "exclusive compute queue not supported" (7,408), "no suitable queue pairs found" (6,009), "no queue supporting read operation" (1,945), no compute-only or video queue family (55) |
| everything else | 60,762 | formats and sample counts the hardware or ANV does not have for the use asked (about 29,000), other systems' handle types (6,840: Windows, Android, Fuchsia), extensions ANV has on no DG2 or on no system (`VK_EXT_shader_tile_image`, `VK_EXT_multisampled_render_to_single_sampled`, `VK_KHR_fragment_shader_barycentric`, ray tracing on the host, lazily allocated memory, and 300 more reasons) |

The second kind is the one that is this driver's. On Linux, ANV on a DG2 with `xe` gets its queues from the
engines the kernel reports: one on the render engine, one per compute engine (four on an A750) that can compute
and copy, one on the copy engine. ArcXe sets up the render and the copy engine, so ANV has a render queue and a
copy queue here, and every test that wants a queue that can compute but not draw, or two queues that can both do
the operation under test, has nothing to run on. That is 6% of the subset, and more than half of what `sync2`
reports as not supported. It is not a defect of what is there; it is the size of what the compute engines would add ("What is
left", item 1).

### With a second queue on the render engine

This pass, the next one and the hung jobs ran on the build of the driver before the last change to the patch
(`9a99d96eab519eb9`), which differs from the final one in one function of Mesa's tracing code.

ANV can be told to offer more queues than engines (`ANV_QUEUE_OVERRIDE=gc=2`: two queues on the render engine,
each a context of its own in the kext). With that, the tests that want a pair of queues have one, and `sync` and
`sync2` were run again (`CTS_ENV="ANV_QUEUE_OVERRIDE=gc=2"`):

| | cases | passed | failed | not supported |
|---|---:|---:|---:|---:|
| `sync`, one render queue | 33167 | 20879 | 0 | 12288 |
| `sync`, two | 33167 | 25277 | 0 | 7890 |
| `sync2`, one render queue | 16070 | 10175 | 0 | 5895 |
| `sync2`, two | 16070 | 11497 | 0 | 4573 |

5,720 more cases ran, and all passed: every write operation followed by every read operation, the writer on one
context and the reader on another of the same process, with a semaphore or a timeline point between them. This
is what a compute queue would be to the kext, short of a second engine. It is not what an application gets by
default, so the table above stays the result.

### Several processes at once

Eight groups (`api.objects`, `api.buffers`, `sync`, `sparse`, `draw`, `pipeline`, `compute`, `descriptors`:
119,405 cases) were run again with four `deqp-vk` processes at a time (`CTS_JOBS=4`), 15 minutes instead of 39.
Compared case by case with the run above, **no case ends differently**; the driver's memory in use was back
after each group, and the kext wrote no error line. `memory` was left out of this: its cases size themselves by
the heaps, which four processes would share.

### A job that never ends

No case of the subset made a job hang, so the open point of section 6 was answered with a test of its own.
`arcxe-vk --hang` hands the card a compute shader that waits for a word of its buffer that nobody writes, waits
for the job's fence, and then goes on using and giving back the device:

- **Alone on the card.** `vkWaitForFences` returned `VK_ERROR_DEVICE_LOST` after 5008 ms. The kext's timer had
  taken the context away at its limit for a client's job (`client-job-timeout-ms`, 5000), and the GuC reset the
  render engine 124 ms later; the kernel log has both lines ("a client's context (GuC ID 1, on rcs0) is taken
  away by the timer: a job did not finish in time …; 2 of its 3 jobs had finished", "the GuC reset the engine
  under context 1"). The kext fails the job's fence, the wait in Mesa ends, Mesa asks the queue whether it is
  banned (`DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN`), and marks the device lost. `vkGetFenceStatus`,
  `vkQueueWaitIdle` and another submit all returned `VK_ERROR_DEVICE_LOST` at once; every object, the device
  and the instance could still be destroyed; and the usual sequence on a new device in the same process then
  passed (185 checks in all, none failed).
- **Beside a process that is drawing.** With another `arcxe-vk` drawing 20,000 frames on the same engine, the
  hung job was gone after 649 ms: the GuC cannot take a shader that never ends off the engine for the other
  context, resets the engine itself, and the kext takes the context away when the GuC reports it ("the GuC
  reset the engine under context 2", "… is taken away: the GuC reset it"). The process that was drawing passed
  all its 200,122 checks: the reset cost it nothing that shows.
- After both, the driver had 0 KiB and 35,008 KiB in use, and the old client passed. The first of the two was
  repeated on the final build: lost after 5011 ms, 185 checks, none failed.

The first of the two log lines says "and nobody was waiting for it" although Mesa was waiting, on the fence's
sync object: the timer knows the waits for a job (the exec call's own), not the waits for a sync object. The
wording is wrong for that case; what the driver does is right. (ArcXe 0.9.0 says "a job did not finish in time
(found by the timer)" instead.)

### With assertions

The driver of the table is a release build. Seventeen of the groups (178,654 cases; all but the four sampled
groups at the end) were run again with the build that has Mesa's assertions on (`CTS_DRIVER=…`; sixteen groups
with four processes at once, `memory` by itself). 126,978 cases passed and two failed, the same two as above;
223 stopped on an assertion, and every one of them on one of three: the queue family of the crashing case (1),
the fence of the tracing code (9, the port's), and the alignment of a slice of a 3D image (213, Mesa's own).
With the fence fixed, `sync2` was run once more with assertions: 10,175 passed, as with the release build, and
none stopped. `memory`, the group that leans most on what the port changed (how ANV maps and unmaps a buffer),
gave the release build's figures exactly: 5,058 passed, none stopped. No assertion fired on anything the kext
answered: none in the code that turns the kernel's answers into device information, memory regions and
engines, none in the buffer, bind and submission paths.

### What did not run

- The other 92% of the suite, the window-system tests and the video tests among it.
- Anything on the compute engines, and with them the 15,417 cases that want their queues.
- The same subset on Linux on this card. What stands in for it are Mesa's lists for other Intel generations,
  and for the two assertions the reading of Mesa's code; a case that fails on a DG2 on Linux and passes here,
  or the other way round, would not have been noticed as such.
- `memory` with several processes at once, and anything that fills video memory: no case of the subset came
  near the card's 8 GiB, so what the driver does when a buffer does not fit was not asked.
- The four sampled groups at the end (`shaders`, `textures`, `stages`, `raytracing`) with assertions.
- A job that hangs inside one of the suite's cases: none did. The two hangs above are `arcxe-vk`'s.

## 8. Metal: the accelerator service and the driver bundle

Sections 6 and 7 ended below Metal. This section is what is above it: Metal.framework of macOS 26 loads a driver
bundle for the A750, and an ordinary Metal program, as an ordinary user, does on the card what Metal programs
that draw into textures do: shaders from Metal source with buffers, textures and samplers as their arguments,
render passes with depth, stencil, blending and multisampling, kernels, copies, reads and writes from the CPU.
It began with one triangle; the table under "What of Metal is there" says what there is now and what there is
not. What Apple's tables give every Metal device is there, argument buffers included, so the device says yes to
the lowest GPU family, Common1, and to no other. Apple's own frameworks draw through the driver: Core Image,
MetalKit, Metal Performance Shaders, SpriteKit and SceneKit were handed the device, first for a picture each and
then broadly: every built-in Core Image filter that takes ordinary inputs, 123 kernels of Metal Performance
Shaders, 72 scenes of SceneKit and 42 of SpriteKit, each compared with what Apple's own device gives for the same
call ("Apple's frameworks, broadly"). And a window: a `CAMetalLayer` gets its drawables from the driver, and a
window of the test program's own, with a layer, an `MTKView`, an `SKView` and an `SCNView` in it, was drawn by
the card on the machine's screen, WindowServer compositing as it did before, without a device of this driver's
("How a layer gets its drawables", "A window on the screen"). What a windowed program that was not written here
would still need is at the end of the section; what WindowServer itself would need, Core Animation's renderer
drawing a desktop's layer trees on the card, the bundle inside Apple's own processes and what a compositor asks
of a device beyond the renderer is section 9.

```
Metal program
  -> Metal.framework: finds the service ArcXeAccelerator, loads /Library/GPUBundles/ArcXeMTLDriver.bundle
  -> ArcXeMTLDriver (the bundle's binary): may this process have a device?            metal/ArcXeMTLDriver.m
  -> libarcxe_metal.dylib: Metal's objects on Vulkan                                  metal/driver/
       Metal source -> AIR (Apple's compiler service) -> LLVM assembly (the system's LLVM)
                    -> SPIR-V (libnvmtl_translate.dylib, translator/, LGPL-3.0-or-later)
  -> libvulkan_intel.dylib (Mesa's ANV, section 6) -> ArcXeUserClient -> ArcXe.kext -> card
```

### How Metal finds and loads a driver

Apple documents none of this. It was read from Metal.framework and libsystem_sandbox of macOS 26.6.1 (25G76,
x86_64) on the A750 machine, with lldb as root on a test process (the functions are named below so that the
reading can be repeated), and from the reference's accelerator kext and plugin.

- **The service.** The first time a process asks Metal for a device, `-[MTLIOAccelServiceGlobalContext init]` asks
  IOKit for the services of class `IOAccelerator` (`IOServiceMatching("IOAccelerator")`): those that exist, and,
  through a publish notification that stays for the life of the process, those that appear later. The match is by
  class, so the service has to be an object of a subclass of the kernel class `IOAccelerator`. That class is
  IOGraphicsFamily's; it adds nothing to `IOService` (136 bytes in the SDK and in the running kernel).
- **The bundle.** `getMetalPluginClassForService` reads the service's string property `MetalPluginName` and hands
  it to `gpu_bundle_find_trusted` (libsystem_sandbox), which tries `<name>.bundle` in `/System/Library/Extensions`
  and then in `/Library/GPUBundles`, and takes the first that is a directory and "trusted": SIP must say that the
  path is protected in its class `KernelExtensionManagement` (`/Library/GPUBundles` is, in SIP's list), or the
  path must be in the dyld shared cache. The name is not cleaned, so a name with `../` in it leads anywhere (the
  reference names `../../../Library/GPUBundles/NVMTLDriver`). With SIP's filesystem protections off, as on any
  machine that can install an unsigned kext, the trust question is answered "yes" for every path that was tried,
  a folder in a home directory included.
- **The class.** Metal loads the bundle (`NSBundle`), takes the class the property `MetalPluginClassName` names
  (the principal class without it) and passes the service over unless that class is a subclass of **`_MTLDevice`**,
  Metal's own base class of every device.
- **The device.** `-[MTLIOAccelService initWithAcceleratorPort:deviceClass:]` passes over a service of class
  `IOServiceCompatibility`, registers for the service's general interest (so it hears of its termination) and
  sends the class `alloc` and `initWithAcceleratorPort:` with the service's port. `nil` ends it there. Otherwise
  the device is sent `_setAcceleratorService:` and handed to `MTLAddDevice`, which **asserts that it conforms to
  the protocol `MTLDeviceSPI`**, asks it `_deviceWrapper`, `registryID` and `_registerInterestNotification`, and
  puts it on the list `MTLCopyAllDevices` returns.
- **What `_MTLDevice` is.** 702 methods. `init` makes the device's dispatch queues and its library builder.
  `initWithAcceleratorPort:` is "does not recognise the selector": a driver must have its own. `dealloc`
  **crashes on an object that was never initialised** (`dispatch_release` of a queue that is not there).
  `initLimits` fills the table of limits from `featureProfile`, for which it knows 10000, 10001 and 10002 on
  macOS. `newLibraryWithSource:options:error:` has Apple's compiler service turn Metal source into a library of
  AIR. It has no textures, buffers or queues, no `registryID`, no `_setAcceleratorService:`: Apple's drivers get
  those from `MTLIOAccelDevice`, a subclass whose `initWithAcceleratorPort:` opens the user clients of an
  IOAcceleratorFamily2 accelerator.

The reference takes the long way: its `NVAccel` is a subclass of `IOGraphicsAccelerator2`, written against
reconstructed headers of IOAcceleratorFamily2 (188 KB of source), because its plugin class is a subclass of
`MTLIOAccelDevice`, and because WindowServer composites through it. Metal's loader asks for less, and this stage
does not composite: the service here is an `IOAccelerator` and nothing more, and the device class a subclass of
`_MTLDevice`.

### Who else is told

The publish notification is the important part for the machine's desktop. On the A750 machine the display runs on
this card through Apple's firmware framebuffer, WindowServer composites in software, and no Metal device existed
at all before this stage. WindowServer, Dock, Finder, loginwindow and others have Metal loaded all the same, so
each of them is called the moment such a service is published, and each tries to load the bundle.

Two more things were read. CoreDisplay, inside WindowServer, has `FindAcceleratorWithMTLDevice()`: it takes an
accelerator from the devices `MTLCopyAllDevices` gives it. And IOKit's `IOAccelFindAccelerator` finds a
framebuffer's accelerator by the framebuffer's own properties `IOAccelTypes` and `IOAccelIndex`, which the
firmware framebuffer does not have. CoreDisplay holds the message "Failed to create MetalDevice for accelerator",
and the reference's kext notes WindowServer ending with it every ten seconds on a machine whose only card had a
plugin that refused WindowServer. Among the graphics kexts loaded on the A750 machine only IOGraphicsFamily names
the class at all (a scan of the kernel collection's strings), and it cannot call into a family it does not link.

What follows from it is the shape of everything below: the service is never there unless asked for and goes by
itself; it hangs under the `ArcXe` service, not under the PCI device, and touches no property of the framebuffer;
and the bundle gives WindowServer no device.

Until 2026-11-16 macOS refused to load the bundle into WindowServer and Finder on that machine (library
validation), so the last of the three had run in tests only. Since its owner changed the machine's boot
arguments, those processes do load it, and what they then do is in
[section 9](#the-bundle-inside-apples-processes): 22 processes load the bundle each time the service appears, each
is refused, and none of them notices.

### The service (ArcXe 0.9.0)

`kexts/ArcXe/arcxe_metal.h` is the whole policy, in plain C, with the registry and the timer behind four
function pointers; `ArcXe.cpp` gives it IOKit, the host model gives it a registry of its own.

- The service is `ArcXeAccelerator`, a subclass of `IOAccelerator` with no method and no user client, with the two
  string properties (`MetalPluginName` = `ArcXeMTLDriver`, `MetalPluginClassName` = `ArcXeMTLDevice`), attached to
  the `ArcXe` service and registered. The kext links IOGraphicsFamily for the class (three symbols: its
  metaclass, constructor and destructor). The object carries 256 unused bytes, and the kext compares the size the
  running kernel reports for `IOAccelerator` with its own before it makes one: a later macOS that gave that class
  members would find room for them, or be refused.
- **Permission.** The config must say `metal=1`; the bring-up that read it must have been asked for by hand
  (`sysctl debug.arcxe_run=1`) and must have ended with the device serving processes. A run at boot gives no
  permission, whatever the config says.
- **Request.** `sudo sysctl debug.arcxe_metal=<seconds>` (up to 3600) publishes the service and sets a timer of
  the kext's that takes it away when the time is up. Writing again sets the time anew; writing 0 takes it away at
  once; reading gives the seconds left. Without the timer (no thread call from the kernel) nothing is published.
- **It goes** when the time is up, when 0 is written, when any bring-up begins (a refused one included) and when
  the driver stops; the last two take the permission with it. After a reboot it is not there, and two deliberate
  steps are needed before it can be.
- `ioreg -r -c ArcXe` shows `ArcXeMetal`: whether the config allows it, whether the run was by hand, whether it is
  published, and the counts of publishes, withdrawals, expiries and refusals. The trace file takes a line for each.

A Metal device does not talk to this service. It opens `ArcXeUserClient` on the `ArcXe` service like every other
client, through Mesa. A device made while the service was there goes on working when it is gone.

*Model and tests.* `tests/host/mock_os.c` has a registry entry that the driver puts in and takes out through the
same four functions, a timer, processes that hold a publish notification, and Metal's loader as read above
(`mock_metal_devices`: class match, `MetalPluginName`, the two directories in order, `MetalPluginClassName`).
`tests/host/test_metal.h` runs the policy against it: nothing published without each of the three conditions, a
boot run refused, the limit, the service found by the model's Metal with the right bundle and class and only
while it is there, a timer that goes off early set again, expiry, withdrawal by hand, by a bring-up and by the
driver's stop, a registry that refuses. *Bug injection:* 39 bugs in `arcxe_metal.h` (wrong class or property
names, a boot run allowed, a condition not asked, the timer not set, the time in the wrong unit, the service left
in the registry, the permission kept across a bring-up, and so on). 37 failed checks at once; the two that did
not (the limit off by one, an early timer not set again) each got a check, and now all 39 do. With this stage's
tests (the service, the gate of the bundle, the reader of a Metal library) `tests/run.sh` makes 50,982 checks,
51,218 on the test machine with the real firmware.

### The bundle

`build/build_metal.sh` makes `ArcXeMTLDriver.bundle`; `package/install_metal.sh` puts it into `/Library/GPUBundles`
(owned by root; swapped in by renaming, never written over, because a bundle that is installed may be mapped into
running processes).

| In the bundle | What | From | Licence |
|---|---|---|---|
| `Contents/MacOS/ArcXeMTLDriver` | the class Metal asks for, and who gets a device | `metal/ArcXeMTLDriver.m`, `metal/arcxe_mtl_gate.h` | MIT, this project's |
| `Contents/Resources/libarcxe_metal.dylib` | the driver: Metal's objects on Vulkan | `metal/driver/` | MIT, this project's |
| `Contents/Resources/libvulkan_intel.dylib` | Mesa's Intel Vulkan driver, as section 6 builds it | Mesa `90a959eb` + `anv/` | MIT (Mesa's) |
| `Contents/Resources/libnvmtl_translate.dylib` | LLVM assembly of AIR to SPIR-V | `translator/`: metal2vulkan with NullMoth's changes and C interface, copied from the reference at commit `7412cdd`, with one change of this project's ("A defect in the translator" below; listed in `NOTICE`) | LGPL-3.0-or-later |
| `Contents/Resources/licenses/` | the licence texts of the above and of the Rust crates the translator is built with | | |

Nothing of the reference's plugin (PolyForm Noncommercial) is in it: the driver was written for this project. The
translator is a library of its own that the driver loads and calls through six C functions, so its licence covers
that library and nothing else; it can be replaced by another build of `translator/`.

**The bundle's own binary** is small on purpose, because it is what every process loads. Its class
`ArcXeMTLDevice` is a subclass of `_MTLDevice`, as Metal demands, and no object of it is ever made: its `alloc`
hands out a small object of another class, which answers `initWithAcceleratorPort:`. That is because of
`_MTLDevice`'s `dealloc`: "no device" would otherwise be an allocated, uninitialised `_MTLDevice` being released,
which crashes the process (seen in the first probe; in WindowServer it would have been WindowServer). The small
object decides (`metal/arcxe_mtl_gate.h`, plain C), in this order:

- a process without a name, and WindowServer: no, whatever asks;
- `ARCXE_METAL=1` in the environment: yes; `ARCXE_METAL=0`: no;
- the process's name on a line of `/Library/ArcXe/metal-allow`: yes, if that file is root's and nobody else can
  write it;
- everything else: no.

The order matters to a process that is not ours. What the name and the environment decide is decided without
touching a file: WindowServer never opens the list. For the others the list is read by
`metal/arcxe_mtl_gate_file.h`: opened without following a link and **without blocking** (a fifo put where the list
should be would otherwise hold the open, and with it the process's Metal, until somebody wrote to it), looked at
before it is read (a regular file, root's, that nobody else can write), and counted only as far as its last
whole line if it is longer than the buffer (the start of a name is another name). A list that cannot be read, as
in a process whose sandbox says no, is "no". Nothing is written but one line in the system log for each question
("ArcXeMTL gate: Finder (430): no device: not asked for (list read, errno 0)"): that line is the gate's record of
which process loaded the bundle and what it was told. No lock is taken, nothing is thrown, and no other library
is loaded before the answer is yes.

Only after a yes is the driver loaded, and only from a file that nobody but its owner can write and whose owner
is root or the user the process runs as (so a build in a home directory loads into that user's own processes and
never into root's). The driver loads Mesa and the translator from beside itself by the same rule. *Tests:* the
decision, the file rules and the reading of the list (a fifo that must not hold the test up, a link, a directory,
a file others can write, a list cut by the buffer) run in the host tests; of 26 bugs injected into the first
version 25 failed checks and one (the list's length not kept to) made the test program run for ever; the bugs
injected into this version are in [section 9](#the-bundle-inside-apples-processes).

**The driver** (`metal/driver/`, about 6,200 lines of Objective-C and C and 2,100 of headers). The device is a
subclass of `_MTLDevice` that says it conforms to `MTLDeviceSPI`. Libraries and functions are Metal's own objects,
made by `_MTLDevice` however a library comes (source, a `.metallib`, a bundle, function constants, stitched), and
the driver hangs what it knows of a function beside it. Everything else is a plain object that answers a public
protocol. `AXMDevice.m` is the device, `AXMResources.m` buffers, textures, samplers, heaps and depth-stencil
states, `AXMLibrary.m` what belongs to a function (its modules, its arguments) and pipeline states,
`AXMCommands.m` queues, command buffers and the three encoders, `axm_vk.c` the Vulkan side in plain C (Mesa loaded
without a loader as in section 6, one instance and one device per process, Vulkan 1.4 with every feature the card
has switched on), and four headers of plain C that the host tests run: `axm_formats.h` (pixel and vertex formats),
`axm_spirv.h` (what a module declares, and the three changes the driver makes to one), `axm_bind.h` (the tables
between Metal's arguments and Vulkan's) and `axm_heap.h` (which ranges of a heap are taken). One shader is the
driver's own (`shaders/dispatch_words.comp`, GLSL, compiled into `axm_shaders_spv.h` by `shaders.sh` with the
glslang of section 6's toolchain). What is there and what is not is the table of the next section.

A method of a protocol that is not there answers nil or zero and says so once per selector in the system log
("... is not in this driver yet"). `_MTLDevice` itself has methods for much that this driver has not (argument
encoders, binary archives, events, acceleration structures, tile and mesh pipelines); the device overrides those
and answers nil, so that a program is never handed an object of Apple's that no encoder of this driver knows.
`ARCXE_METAL_ABSENT=<file>` makes the driver write each such selector into a file: that is how the test program
says what a framework asked for and did not get.

Three decisions run through the Vulkan side, the first two for simplicity over speed. **Every image stays in the layout
`GENERAL`** from the moment it is made (a small command buffer of the driver's own puts it there). Nothing follows
layouts, so two command buffers may be recorded and committed in any order, and a texture may be an attachment in
one pass and sampled in the next without bookkeeping. In return **every pass, copy and dispatch begins with a
barrier over everything**, which makes what earlier commands wrote visible to what follows: Metal promises that
order, Vulkan wants to be told. And **nearly all of a pipeline's state is dynamic** (viewport, scissor, culling,
winding, depth test, stencil, depth bias, blend constants: all of it in Vulkan 1.3), as it is the encoder's in
Metal; what Vulkan keeps in the pipeline (the kind of primitive, the fill mode, the depth clip mode) makes
variants of a pipeline state, each compiled when the first draw asks for it. Metal's clip space has y up and its
picture the origin at the top left: a viewport of negative height makes the one the other, and what is clockwise
in Metal's picture stays clockwise.

### What of Metal is there

A program's needs can be checked against this table. "Tested" names the tests of `tools/arcxe-metal` that use it
(`tools/metal/amt_<part>.m`); every one of them passes on the A750 and on Apple's own device unless the row says
otherwise. "Not there" means the call answers nil or does nothing, and says so in the log.

| Metal | There | Not there | Tested by |
|---|---|---|---|
| **Device** | found through Metal's loader; name, vendor name ("Intel"), registry ID, location, memory sizes; headless (to every process but the test program that asks otherwise for itself: [section 9](#what-a-compositor-asks-beyond-core-animations-renderer)); `supportsTextureSampleCount:` (1, 2, 4, 8), `isDepth24Stencil8PixelFormatSupported` (yes), `supportsBCTextureCompression` (yes), `supports32BitFloatFiltering` (yes), `supports32BitMSAA` (yes), `readWriteTextureSupport` (tier 2), `areProgrammableSamplePositionsSupported` (yes), `maxThreadsPerThreadgroup` (1024 each way), `maxBufferLength` (1024 MiB), `getDefaultSamplePositions:`, `heapBufferSizeAndAlignWithLength:`, `heapTextureSizeAndAlignWithDescriptor:`, `minimumLinearTextureAlignmentForPixelFormat:` (16) | the Apple families and Metal4 (`supportsFamily:` says yes to Common1 to Common3, Mac2 and, since 2026-12-05, Metal3: [below](#what-the-device-says-of-itself)); dynamic libraries, barycentric coordinates, pull-model interpolation, counters, sparse textures, rasterization rate maps, vertex amplification: all answered "no" | devices, caps |
| **Command queue and buffer** | status at every step, `error`, scheduled and completed handlers (once each, in the order added, on a dispatch queue of the queue's own and never on the thread that commits; on the program's queue after `setCompletionQueue:`, as on Apple's device), `waitUntilScheduled`, `waitUntilCompleted`, `enqueue` (a queue's buffers run in the order they were enqueued, whatever the order of the commits), retained references, GPU start and end times, commits from several threads, several queues; a completed handler may wait for a later command buffer of its queue (on Apple's own device that waits for ever); **`presentDrawable:`**, `presentDrawable:atTime:` and `presentDrawable:afterMinimumDuration:`: the drawable is told when the command buffer has completed without an error, before the completed handlers ([below](#how-a-layer-gets-its-drawables)) | error options (which encoder failed) | blit.cb.*, gaps.handler_waits (the card only), layer.basic, layer.present, server.queues |
| **Events** | `newSharedEvent`, `newSharedEventWithHandle:`, `newSharedEventWithMachPort:` (Metal's own object, which is IOSurface's: its value, listeners, a handle, a port; it crosses to another process by its port or with a surface); `newEvent`; in a command buffer `encodeSignalEvent:value:` (given when the card has done what stands before it; never lowers an event) and `encodeWaitForEvent:value:` (what stands behind it, and the queue's later command buffers, wait) ([section 9](#what-a-compositor-asks-beyond-core-animations-renderer)) | a signal or wait inside an encoder (Metal has none either) | server.event.* |
| **A lost device** | a command buffer whose shader does not end: status Error, `MTLCommandBufferErrorTimeout`, after the kext's five seconds, or after the 640 ms the card's firmware gives a job that will not make way when another process waits for the engine; everything after it in the process: `MTLCommandBufferErrorAccessRevoked`, at once; a process that draws meanwhile does not notice | getting the device back in the same process: the Vulkan device is lost for good, so is the Metal device | lost |
| **Buffer** | shared, managed and private; `contents`; a new one reads as zeroes; `didModifyRange:` (nothing to do: the buffer's memory is the card's own or memory it reads); `newBufferWithBytesNoCopy:` on whole pages of the program's own (the kext pins them, the card reads and writes them where they are); buffers of a heap; `gpuAddress` | purgeable states (answers "non-volatile") | blit.buf.*, caps.buffer, every.heap, argbuf.direct |
| **Texture** | 1D, 1D array, 2D, 2D array, cube, cube array, 3D, 2D multisample; mip levels; **a new texture reads as zeroes** (not one in blocks, and not one a program places in a heap itself); usage render target, shader read, shader write, pixel format view; `replaceRegion:` and `getBytes:` for any region, level, slice and depth plane; views of other levels, slices, type and pixel format (`newTextureViewWithPixelFormat:...`) and with a swizzle; a swizzle in the descriptor; textures of a heap; **a texture on a buffer's memory** (`newTextureWithDescriptor:offset:bytesPerRow:`) and **on an IOSurface** (`newTextureWithDescriptor:iosurface:plane:`), both with an image of their own that is kept in step ([below](#heaps-late-store-actions-and-the-other-pieces)), and two textures on one surface are one image; **a surface's own pages are given to the card**, which copies the image into them as the last command of a command buffer that wrote it, and copies them into the image before a command buffer that reads the texture, **but only if the surface's seed has moved** since it last did ([section 9](#the-cost-of-a-frame)); the texture of a layer's drawable says `isFramebufferOnly` as the layer does; a texture made without a usage (`MTLTextureUsageUnknown`) is for every use and says so (its `usage` reads 0x17, as on Apple's device); `gpuResourceID`; **texture buffers** (`MTLTextureTypeTextureBuffer`: a view of a buffer's own memory, nothing copied; on a buffer or made by the device; [below](#a-game-through-vulkan)) | multisample arrays, an array of texture buffers as one argument, a texture buffer named by an argument buffer, shared textures, sparse, memoryless, lossy compression; a texture on a buffer or a surface shares no memory with it while the card draws | texture.*, blit.cpu.*, blit.t2t.*, gaps.tex1d, gaps.tex1d_array, gaps.cube_array, gaps.swizzle, every.linear_texture, every.iosurface, every.usage_unknown, gaps.new_texture_zero (the card only), layer.*, server.surface.seed, apps.texels |
| **Pixel formats** | the 64 of `axm_formats.h`: every 8, 16 and 32-bit R, RG and RGBA format (unorm, snorm, uint, sint, float), A8, BGRA8, the sRGB forms of RGBA8 and BGRA8, RGB10A2 (unorm, uint), BGR10A2, RG11B10Float, RGB9E5Float, BC1 to BC7, Depth16, Depth32Float, Stencil8, Depth24Unorm_Stencil8, Depth32Float_Stencil8, and X32_Stencil8 / X24_Stencil8 as views. What the card can do with each (sample, filter, render, write from a kernel, resolve) is asked of the card when a texture is made, and a texture it cannot make is refused with the reason | the packed 16-bit formats, R8/RG8 sRGB, ASTC, ETC2/EAC, PVRTC (the card has none of the three), the extended-range and YUV formats | texture.format.* and gaps.format.* (all 64; the two stencil views through the formats they are views of), blit.buftex.*, blit.ds.* |
| **Sampler state** | nearest and linear, the three mip filters, every address mode (clamp to edge, mirror clamp to edge, repeat, mirror repeat, clamp to zero, clamp to border colour with its three colours), LOD clamps, anisotropy up to 16 (for a state whose two filters are linear: with a nearest filter the state reads texels, as on Apple's device where a footprint is round), every compare function; **coordinates in pixels** (`normalizedCoordinates = NO`), in fragment functions and kernels; samplers a shader declares itself (`constexpr sampler`), coordinates in pixels included | the LOD clamps given with a `set...SamplerState:lodMinClamp:lodMaxClamp:` call (ignored); a border colour for integer textures; one border colour per direction; more than 255 different states with coordinates in pixels in a process | texture.sampler_*, texture.sampler_anisotropy_filters, gaps.sampler_pixel.* |
| **Library and function** | Metal's own objects: from source, from a `.metallib`'s data or file, the default library of a bundle, stitched libraries; vertex, fragment and kernel functions, translated when a pipeline first wants them; **function constants** (`newFunctionWithName:constantValues:`, by index and by name, and through a function descriptor); what a function says of its attributes and constants; a function the translator cannot translate is still a function of the library and says why when a pipeline is made of it; visible functions linked by name; **function tables** that the program fills when it runs, and **binary archives** ([Metal 3](#metal-3)) | dynamic libraries; functions added to a pipeline state that is made already; intersection function tables | every part, every.constants, gaps.metallib; apps.linked; metal3.functions.*, metal3.archive |
| **What a pipeline says of its arguments** | `MTLRenderPipelineReflection` and `MTLComputePipelineReflection` with the pipeline state: bindings and the older arguments, name, kind, index, access, whether the function uses it, the layout of a buffer's struct (members, offsets, types, arrays), a texture's kind, threadgroup memory; the entry "vertexBuffer.n" for each buffer of the vertex descriptor that an attribute the function reads lies in, as Apple's device adds it; an argument buffer's struct, and `newArgumentEncoderWithBufferIndex:` of a function | | every.reflection, argbuf.layout |
| **Arguments of a function** | 31 buffers, 128 textures and 16 samplers per stage, each stage with slots of its own; buffer offsets; bytes given with the call (`set...Bytes:`); a slot a program left empty reads zeroes (a buffer of zeroes, a texture of one texel); **an array of textures as one argument**, read or written, each thread or fragment picking its member; **an array of samplers as one argument**, its member named by a constant or picked when the function runs (since 2026-11-29: each member is a sampler of its own to the module, and a pick is a sample of each member and a choice among them, [below](#a-browsers-gpu-process-on-the-card)); **argument buffers** ([below](#argument-buffers)): textures of every kind, samplers, arrays of both, pointers to buffers and plain values in a struct that is one buffer argument, in vertex and fragment functions and kernels, filled by an `MTLArgumentEncoder` or with `gpuResourceID` and `gpuAddress` written by the program, nested and as arrays indexed by the function; `useResource:` and `useHeap:` | `[[color(n)]]` as input (framebuffer fetch) | bind.*, caps.samplers16, caps.textures31, every.texture_array, argbuf.* |
| **Render pipeline state** | vertex descriptor with 31 attributes, the 53 vertex formats of `axm_formats.h`, buffer slots up to 30, steps per vertex, per instance with a rate, and constant; 8 colour attachments, each with its own blending (every factor, blend colour and second source included, every operation) and write mask; depth and stencil formats; sample count; alpha to coverage; alpha to one; a pipeline of a vertex function alone; **tessellation** (a post-tessellation vertex function, the factors, patches) and **mesh pipelines** (a mesh function, alone or behind an object function): [Metal 3](#metal-3) | vertex amplification, tile pipelines; patches drawn with their arguments in a buffer or by an entry of an indirect command buffer; what a mesh's primitive may carry beside its own values (a layer, a viewport, "culled", a primitive ID) | bind.layouts, metal3.tess.*, metal3.mesh.*, caps.attributes31, raster.blend_*, raster.mrt_*, gaps.alpha_to_one |
| **Render pass and encoder** | colour, depth and stencil attachments by level, slice or depth plane; load and store actions, **also given late** (`setColorStoreAction:` and the like, for a pass that left them unknown); clear values for float, signed and unsigned formats; resolve of multisampled colour (average), depth (first sample, minimum, maximum) and stencil (first sample, or **the sample the depth filter chose**), also with "store and resolve"; **programmable sample positions**; **visibility results** (boolean and counting, up to 1024 in a pass); depth-stencil states (every compare function and stencil operation, masks, front and back, reference values); viewport, scissor, cull mode, winding, depth bias, depth clip mode, fill mode, blend colour; points, lines, line strips, triangles, triangle strips (a strip restarts at the highest index); instances with a first instance; 16 and 32-bit indices with a base vertex; draws with their arguments in a buffer; **a memory barrier inside a pass** (`memoryBarrierWithScope:afterStages:beforeStages:`, `textureBarrier`): a draw may then read the pass's own colour attachment through a texture, as Core Animation's renderer does ([section 9](#the-compositors-part-played-by-the-test-program)) | more than one viewport (the first is used), parallel encoders, rasterization rate maps, a stride given with the draw | raster.*, bind.indexed, bind.indirect, gaps.resolve_depth, gaps.resolve_stencil, every.store_late, every.sample_positions, every.visibility, gaps.target_read (the card only) |
| **Compute** | pipeline states of a kernel; `dispatchThreadgroups:`, `dispatchThreads:` (threadgroups of unequal sizes at the edges), the number of groups from a buffer, **also one the card itself wrote** earlier in the command buffer; buffers, textures read, sampled, written and read-written (the 18 formats of tier 2), samplers; threadgroup memory (`setThreadgroupMemoryLength:`); atomics; 64-bit integers, half floats; `threadExecutionWidth` 32, and **the 32 threads of a SIMD group run in step** for a kernel that uses `simdgroup_barrier` or the `simd_` and `quad_` functions; 1024 threads in a group; **a kernel's stage input** (`stageInputDescriptor` of the compute pipeline descriptor: a struct per thread read from buffers by format, offset and stride, per thread along x or y or the same for all) | a stage input read through an index buffer, and a `setStageInRegion:` that does not begin at the grid's origin | compute.*, gaps.indirect_gpu, gaps.simd_groups, every.stage_in |
| **Blit** | texture to texture (regions, levels, slices, faces, depth planes, whole textures laid level on level, multisampled textures), buffer to buffer, buffer to texture and back with row and image lengths and the depth and stencil options, `fillBuffer:`, `generateMipmapsForTexture:`, `synchronizeResource:` and `optimizeContents...` (nothing to do) | counters, indirect command buffers | blit.*, texture.mip_generate*, every.msaa_blit |
| **Heap** | `newHeapWithDescriptor:` (automatic and placement, private or shared storage): one allocation on the card that buffers and textures are placed in; `size`, `usedSize`, `maxAvailableSizeWithAlignment:`; a resource gives its range back when it goes, or when it is made aliasable | sparse heaps, purgeable states | every.heap |
| **Drawables** | a `CAMetalLayer` on the device: `nextDrawable`, the drawable's texture on the layer's IOSurface, presenting, presented handlers; `framebufferOnly` and not; BGRA8Unorm, BGRA8Unorm_sRGB, RGBA16Float, RGB10A2Unorm, BGR10A2Unorm; any size; a colour space on the layer. The frame is in the surface, written there by the card, when the command buffer completes ([below](#how-a-layer-gets-its-drawables)) | the extended-range formats (`BGRA10_XR` and the like); a residency set for the layer (it asks only a device of Apple's sixth family); presenting when the command buffer is scheduled, with the layer waiting on the drawable's shared event (the driver has events now, but tells the drawable at completion as before) | layer.*, and on a screen `arcxe-metal --window` |
| **Not there at all** | | fences (accepted, nothing done), counters, residency sets, the Metal 4 interface (`MTL4...`). (Acceleration structures and ray tracing, and I/O command queues, are there since 2026-12-05: [Metal 3](#metal-3)) | |

Three things about the card that a program may notice, none of them a difference from what Metal defines. An sRGB
texture read in a shader is up to 0.0012 away from the exact curve (Apple's M4: 0.00012); a line strip does not
draw the pixel where a segment ends at a pixel centre and the next leaves it at 45 degrees; and
`generateMipmapsForTexture:` filters as the card's blit does (on a size that is not a power of two: within 1 of a
linear filter at each texel's centre).

### What the device says of itself

**Where it is written what a family is.** `supportsFamily:` is a promise of everything in a family, so the first
question is what is in one. Three places were read:

- *The SDK's headers* (`Metal.framework/Headers/MTLDevice.h` of the Command Line Tools): the constants
  (`MTLGPUFamilyApple1` to `Apple9`, `Mac2`, `Common1` to `Common3`, `Metal3`, `Metal4`) and, of `supportsFamily:`,
  "Returns TRUE if the GPU Family is supported by this MTLDevice". No header says what a family contains.
- *Apple's documentation* (developer.apple.com/documentation/metal/mtlgpufamily and "Detecting GPU features and
  Metal software versions"): a line per family ("Represents the Common family 1 GPU features."), `common1`,
  `common2`, `common3` and `mac2` marked deprecated and `metal3` not, "A higher GPU version is always a superset
  of an earlier version in the same GPU family", and a pointer to the tables. No list of features on any page.
- *"Metal Feature Set Tables"* (developer.apple.com/metal/Metal-Feature-Set-Tables.pdf). The edition of
  23 October 2026 has, per feature, the programming model ("Metal 3 & 4") and the first Apple hardware family
  that has it (`Apple2` the lowest), and no column for a family that a card of another maker can be of. The
  edition of 2020-10-21, as the Internet Archive kept it on 11 December 2021, still has the columns Common1,
  Common2, Common3, Mac1 and Mac2: it is the one place found where those families are defined feature by
  feature. For `Metal3` no source read says more than its name.

So the families this driver could claim are defined in a superseded edition of Apple's own table, and the current
edition agrees with it where they overlap: every row of Common1 has `Apple2`, "every device", in the edition of
2026.

**Common1, row by row** (edition of 2020-10-21, pages 2 and 3; the test is of `tools/arcxe-metal`, passes on the
A750 and on Apple's M4):

| Common1's row | In the driver | The evidence |
|---|---|---|
| MetalKit | yes | frameworks.metalkit: `MTKTextureLoader`, `MTKMesh` |
| Wide color pixel format | yes: BGR10A2Unorm | gaps.format.BGR10A2Unorm (the extended-range formats are a row of their own, which Common1 has not) |
| Depth-16 pixel format | yes | texture.format.Depth16Unorm, raster.depth16 |
| Linear textures | yes, with an image of its own that is kept in step with the buffer | every.linear_texture |
| Stencil texture views | yes | texture.format (X32_Stencil8 and X24_Stencil8 as views) |
| Sampler max anisotropy, sampler LOD clamp | yes | texture.sampler_anisotropy, texture.sampler_lod_clamp |
| 16-bit unsigned integer coordinates | yes | every.language |
| Dual-source blending | yes | raster.blend_source1 |
| MSAA blits | yes | every.msaa_blit |
| Programmable sample positions | yes | every.sample_positions |
| Deferred store action | yes | every.store_late |
| Resource heaps | yes | every.heap |
| Function specialization | yes | every.constants |
| Extract, insert, and reverse bits; SIMD barrier; uniform type | yes | every.language |
| **Argument buffers tier** ("varies": every device has one) | yes: tier 1 is what the device says ([below](#argument-buffers)) | argbuf.* (123 checks: encoders and their layout, render, vertex and compute functions, every kind of texture, arrays, a member that names nothing, heaps, bytes that arrive late; and what tier 2 adds, which the card does too) |

**The answer, until 2026-11-29.** `supportsFamily:` said **yes to Common1 and no to every other family**. Every
row of Common1 has a test that passes on the A750 and on Apple's M4; the last was argument buffers. A family
that is claimed is claimed whole: Common2 adds tessellation and indirect command buffers to things that were in
the driver (arrays of textures, cube arrays, sampler comparison, occlusion queries, base vertex and instance,
indirect draws, store and resolve); Common3 adds layered rendering, raster order groups, several viewports and
stencil feedback; Mac2 all of those and texture barriers.

**The answer since 2026-11-29: yes to Common1, Common2, Common3 and Mac2** (and to Mac1, which the headers no
longer name and programs still ask), no to every Apple family and to Metal4; **and since 2026-12-05 yes to Metal3**
([Metal 3](#metal-3), below, which also brought tessellation, the row that was missing here). What changed is not the principle
but what was learned of how the question is used. A program does not ask a family to find out about one
feature; it asks it to decide whether to use the device at all. ANGLE's Metal backend, which is what a browser
draws WebGL and its own pages with, asks `MTLGPUFamilyApple7`, then `MTLGPUFamilyMac2`, and after two noes
reports that no display could be initialised; Dawn, the browsers' WebGPU, likewise. Every Mac that runs
macOS 13 or later says yes to Mac2, so nothing is written for a "no" ([A browser's GPU process on the
card](#a-browsers-gpu-process-on-the-card)). The rows of the three families, with what answers each:

| Row (edition of 2020-10-21) | Family | In the driver | The evidence |
|---|---|---|---|
| Arrays of textures, cube map arrays, sampler comparison, counting occlusion queries, base vertex and instance, indirect draws, combined store and resolve, threadgroups of unequal sizes, texture swizzle, read-write textures | Common2 | yes, since the stages that brought them | every.texture_array, gaps.cube_array, texture.sampler_compare, every.visibility, bind.indexed, bind.indirect, raster.msaa_store_resolve, compute.threads, gaps.swizzle, compute.tex_rw |
| **Tessellation** | Common2 | yes, since 2026-12-05 ([Metal 3](#metal-3)); until then a pipeline descriptor that named a post-tessellation vertex function was refused with the reason. Not there: patches drawn with their arguments in a buffer | metal3.tess.* |
| Indirect command buffers | Common2 | **as far as the processor fills them**, since 2026-11-29 (`metal/driver/AXMIndirect.m`): the list is kept as it was given, an object per entry, and the encoder that executes a range encodes each entry as the draw or dispatch it is, with the entry's own pipeline state and buffers or the encoder's (`inheritPipelineState`, `inheritBuffers`); reset, copy and optimize of the blit encoder do their work when they are encoded; a range read from a buffer is read then too. **Not there**: a list that a function fills on the card (an argument of type `command_buffer` is not translated, and the pipeline state is refused with that reason), and entries that draw patches | family.icb |
| Layered rendering | Common3 | yes, since 2026-11-29: a pass with `renderTargetArrayLength` draws into that many slices of an array, faces of a cube or planes of a 3D texture, from the attachment's slice on; the vertex function names the layer | family.layered |
| Several viewports and scissors | Common3 | yes, since 2026-11-29: up to 16; how many is the encoder's to say, so both are dynamic state "with count"; a viewport that was given no scissor is cut to the pass's area | family.viewports |
| Stencil feedback (a fragment function gives its stencil reference) | Common3 | yes, since 2026-11-29: the card's driver has `VK_EXT_shader_stencil_export`, and the translator is told to keep the export (NOTICE) | family.stencil_feedback |
| Raster order groups | Common3 | yes, since 2026-11-29, for a texture or a buffer argument (the form a card without imageblocks has): the whole fragment function runs inside Vulkan's pixel interlock (`VK_EXT_fragment_shader_interlock`), one critical section for every group (NOTICE). `areRasterOrderGroupsSupported` says what the card's driver says | family.raster_order |
| Texture barriers | Mac2 | yes: `textureBarrier` and `memoryBarrierWithScope:` (section 9) | gaps.target_read |
| The LOD clamps given with the call that binds a sampler | (every family: Common1's "sampler LOD clamp") | yes, since 2026-11-29: a pair of clamps makes a sampler state of its own, once, kept by the state it was made from. ANGLE binds every sampler this way | family.lod_clamp_bind |

So, until 2026-12-05, one row of Common2 was missing, tessellation, and of another the half that needs the card
to write the list (which is missing still); and the claim was made all the same: a "no" keeps every browser off the card, and a program that does use what
is missing is told so at the call, in the log, as with everything this driver has not. (Tessellation was then the next
work on the Metal driver, and came with Metal 3: the translator turns a post-tessellation vertex function into a
tessellation evaluation stage, and the driver makes the two stages before it.)

**WindowServer is told the same since 2026-12-05.** Until then it was told Common1 alone: everything about the
desktop had been seen with that answer, and Core Animation's renderer chooses other functions for a device of
family Mac2. With the claim, the test program's compositor part ended in
`CA::OGL::MetalContext::create_pipeline_state`, which ends the process when a pipeline state is refused; the
function was `Tc33Xh_Isrc`, which the translator could not translate ("cannot reinterpret load ... to
Vector(Half, 4)": a half4 read through a pointer to a struct of other types). The translator reads that load now,
the three parts of the test program that play WindowServer's part (compositor, server, pipe) are told what every
program is told, and a desktop was started and used with the answer:
[section 9, "The desktop on Metal 3"](#the-desktop-on-metal-3). `ARCXE_METAL_FAMILY=common1` in a process's
environment gives any process the answer of before, `ARCXE_METAL_FAMILY=mac2` the one of 2026-11-29,
`ARCXE_METAL_FAMILY=metal3` today's, and `ARCXE_METAL_NO_FAMILY=1` makes the device answer no to Common1 as
well, so that what a program does differently can be seen. WindowServer has no environment anybody can set:
`desktop-family=1` (or `=2`) in the kext's config gives its device the older answers at the next boot.

**What the claim of Common1 changes, measured.** Nothing in the device's other answers, and nothing in what
Apple's frameworks draw. (That is Common1 against no family. The claim of Mac2 does change what Metal's base class
answers, 62 of its 260 yes-or-no properties on macOS 26.7.3: measured on 2026-12-05,
[section 9, "The desktop on Metal 3"](#the-desktop-on-metal-3).)

- *Metal's base class.* `_MTLDevice` has some 260 yes-or-no properties that are not public
  (`supportsTextureSwizzle`, `supportsMSAADepthResolve`, ...). They do not come from `supportsFamily:`:
  `-[_MTLDevice supportsX]` asks an object, `_MTLDeviceFeatureQueries`, that Metal makes when its loader adds the
  device (`MTLAddDevice` calls `initFeatureQueries`), out of the device's `featureProfile`. On macOS 26.6.1,
  through the loader, the same build of the driver was asked all 259 of them with and without
  `ARCXE_METAL_NO_FAMILY=1` (`out/metal-re/answers` on the test PC, a list of the selectors and their answers):
  **no answer changes**. So there is nothing that claiming Common1 turns to "yes" without a test, and nothing to
  override on its account.
- *The frameworks.* The part `broad` (below) ran on the card with the family and without it: all 479 results
  (244 of Core Image, 123 of Metal Performance Shaders, 70 of SceneKit, 42 of SpriteKit) are the same byte for
  byte. The five frameworks of the part `frameworks` likewise.

**What Metal's base class says for the device.** Those private properties are "no" for a device whose feature
profile names no Apple hardware, and Apple's frameworks decide by them: Core Image and
Metal Performance Shaders asked fourteen of them, SceneKit eleven (`ARCXE_METAL_ASKED=<file>` makes the driver
write down which; `ARCXE_METAL_ASKED_BY=1` also who asked). The driver answers 27 of them "yes" itself, each
beside the name of the test that shows it (`AXMDevice.m`): base vertex and instance, indirect draws and
dispatches, depth clip mode, the resolve of depth (with its filters) and of stencil, store and resolve,
threadgroups of unequal sizes, cube arrays, swizzle, arrays of textures read and written, read-write textures of
tier 2, sampler comparison, the mirrored clamp, black and white borders, occlusion queries, heaps and placement
heaps, linear textures, sRGB writes, BGR10A2, 64-bit integers. The rest stay "no". Two of the base class's own
answers were wrong for a device that is not Apple's: `minConstantBufferAlignmentBytes` (32, from its table;
Apple's reflection objects use it for a buffer argument's alignment; the card's driver wants 4) and
`supportsPlacementSparse` (it ends the process); both are answered by the driver now.

**A device that Metal's loader did not make is another device to a framework.** With the bundle loaded by hand
(the development path, `--bundle`), SceneKit drew its box with the colour as given, sRGB 0.5 as 128, where the
loader's run and the M4 have it converted to linear, 55. The cause, read from SceneKit of macOS 26.6.1 under
lldb: `C3DMetalIsSupported()`, asked once per process (through `C3DReverseZIsSupported`, from
`-[SCNMTLRenderContext initWithDevice:engineContext:]`), calls `MTLCopyAllDevices()`; a device made by hand is
not on Metal's list, so SceneKit takes the settings of a machine without Metal for its colours. The same
hand-made device in a process that also has a listed device gives 55. And the loader does a second thing a hand
load does not: `MTLAddDevice` makes the feature-query object above (a hand-made device was asked 5 private
properties where the loader's was asked 194). Neither is a defect of the driver: a program gets its device from
Metal. The development path stays what it is for, and the frameworks are run through the loader.

What the device says in public is asked of the card, and the `caps` part uses each to the full: a texture and a
pass of every sample count it announces (2, 4, 8), a fragment function with 16 samplers and one with 31 textures,
a vertex function with 31 attributes, four threadgroups of 32 x 32 threads, a buffer of 64 MiB filled by the card.
The limits behind those are Apple's for every family (31 vertex attributes, 31 buffers, 16 samplers per function,
31 textures in the lowest family and 128 in the newer ones); the driver's own are 31, 31, 16 and 128.

### Metal 3

Since 2026-12-05 `supportsFamily:` says yes to `MTLGPUFamilyMetal3`, and the driver has what the yes is taken for.
The test program's part `metal3` (`tools/metal/amt_metal3.m`, 165 checks) passes on the A750 and on Apple's M4.

**What the family is.** Nothing that could be read says it feature by feature. The "Metal Feature Set Tables" of
23 October 2026 have a column "Metal 3 & 4" that names a programming model, and for each feature the first Apple
hardware family; no column for a family a card of another maker can be of. Apple's forum has an Apple engineer's
answer that the name "is mostly marketing terminology for a set of the latest Metal features", and that a program
should ask the Apple or Mac families. And Metal's own base class does not answer the question from features at
all: `-[_MTLDevice supportsFamily:]` looks the family up in a list that `initGPUFamilySupport` fills from the
kind of device (`getSupportedFamilies(MTLDeviceFeatureProfile)`). What decides is how the answer is used: a program
asks Metal3 where there is no question of its own to ask, which is mesh shaders above all, and then goes on to
`supportsRaytracing`, `supportsFunctionPointers` and the like for the rest. Every Mac that Apple says has Metal 3
(Apple's own chips, the AMD cards of 2017 and later, Intel's UHD 630 and Iris Plus) has what the table below
lists. So the claim is made when the device has it, each row with a test that passes on both machines:

| What a Metal 3 card has | In the driver | The evidence |
|---|---|---|
| Tessellation (Common2's row, missing here until now) | `metal/driver/axm_tess.h`: a vertex and a control stage made for each pipeline, before the translator's evaluation stage | metal3.tess.quad, .inside, .partition, .triangle, .steps, .data, .indexed, .patch_index, .winding |
| Mesh shaders: a mesh function, alone or behind an object function | `axm_mesh.h`: the two functions, lowered by the translator to kernels, made the card's own mesh and task stages | metal3.mesh.cells, .indirect, .object |
| Ray tracing, in kernels and in render functions (`supportsRaytracing`, `supportsRaytracingFromRender`) | `AXMAccel.m`: acceleration structures that the card's driver builds on the card; the translator makes ray queries of Metal's intersector and intersection query | metal3.ray.primitive, .query, .instances, .fragment, .refit, .compact |
| Function pointers, in kernels and in render functions (`supportsFunctionPointers`, `...FromRender`) | `AXMFunctions.m`: a visible function table is a buffer of numbers, and a lookup a choice among the functions the pipeline linked | metal3.functions.compute, .render |
| Binary archives | `AXMArchive.m`: the list of the pipelines added, in a file of the driver's own | metal3.archive |
| Fast resource loading (I/O command queues) | Metal's own classes, which need nothing of a driver but buffers and textures | metal3.io |
| A fragment's primitive ID; which level a sample would read (`supportsQueryTextureLOD`) | the translator; the card has both | metal3.primitive_id, metal3.query_lod |
| Argument buffers of tier 2 | as before ([Argument buffers](#argument-buffers)); the device now says so | argbuf.nested, .indexed, .written, .direct |

**Tessellation.** Metal has one function for it, the post-tessellation vertex function, and says everything else
with the pipeline descriptor, the vertex descriptor, the encoder and the draw. Vulkan has three stages. The
translator makes the last, the evaluation stage, of Metal's function; the driver makes the two before it as SPIR-V,
for each pipeline state (`axm_tess.h`, a small writer of modules and the two stages): a vertex stage that hands on
what it reads (the control points' attributes, and those attributes of the patch that step per instance or not at
all, so that the card reads them as it reads any vertex data), and a control stage that hands the control points
on, reads the patch's factors from the program's factor buffer (halves; scaled; held to the pipeline's highest
factor; made a power of two where the partition mode says so, since Vulkan has no such spacing), reads the data
that steps per patch from the program's buffers, and gives the patch's number. The evaluation stage is fitted to
the pipeline: its spacing, its winding, and the patch's number read from the control stage. What the control
stage is told with a draw is 40 bytes of push constants, and its buffers are a set of its own (the fourth).

What which patch is, was found by asking Apple's device, and is what the tests now hold the card to: the i-th
patch of a draw reads the factors of patch *start + i*, whatever a patch index buffer says; the patch index
buffer names the patch whose control points are drawn (without control point indices: the points at N times the
number; with them: the indices at N times the number), whose data per patch is read, and whose number the
function is given. The partition mode's default is pow2. With the output winding "clockwise" the triangles of a
patch whose u runs right and v up on the screen are front faces of a clockwise front-facing winding; this driver
draws into a viewport that is turned over, so the tessellator is told the other winding. A patch index buffer
makes the driver put indices together for the card when the draw is encoded, from what the buffers hold then.
Data per patch is read from a buffer by the control stage itself, so its formats are those written out there:
floats, halves and 32-bit integers, at offsets and strides that are multiples of 4.

**Mesh shaders.** The card has both stages (Vulkan's mesh and task shaders: Mesa's 67 smoke tests of them pass on
the A750 under this kext). One difference decides how they are used: a Vulkan mesh shader must say how many
vertices and primitives it gives before it writes the first, and Metal's mesh function writes them from any
thread, in any order, and says the primitive count whenever it likes. So what the function gives goes into memory
of its threadgroup first. The translator lowers a mesh function to a kernel that writes into a "buffer", and an
object function to a kernel that writes its grid and payload into two; its lowering was written to lay every
threadgroup's block out in one buffer for a whole draw, which a compute pass then fills and a vertex function
draws. This project added a link to it, "Local" (`translator/translator/src/mesh_lower.rs`): each threadgroup's
block begins at 0, the object's record and payload lie at fixed places. The driver translates the kernels and
changes their SPIR-V (`axm_mesh.h`): the model (a mesh or task shader has a kernel's built-in values), the block's
buffer made memory the threads of a group share, the payload's buffer made the payload both stages name, and a
new entry function around the kernel's. In the mesh stage that function has the first thread set the count to
nothing, every thread run the function and wait, the first thread work out from the indices how many vertices
there are, every thread say the two counts (Vulkan wants them said by all, alike), and the first thread copy the
block into the stage's outputs. In the task stage it ends with the grid and the payload. The fragment function's
inputs are where the translator's vertex function for the block would write them, and what a primitive has is
marked so in the fragment function's module too. The two threadgroup sizes, which Metal gives with the draw, are
specialization constants: a Vulkan pipeline for each pair a pipeline state is drawn with.

**Ray tracing.** The translator makes ray queries of Metal's `intersector` and `intersection_query`, so the card
walks the structure and no function of the program is called for a hit. An acceleration structure is Vulkan's,
built by the card's driver on the card (`AXMAccel.m`): a primitive structure is a bottom level of triangles or
bounding boxes, straight from the program's buffers; an instance structure a top level, for which Metal's
instance descriptors are written anew as Vulkan's records when the build is encoded (the matrix the other way
round, the mask's low eight bits, the structure by its address), and each instance's user ID into a buffer of the
structure's own, which is where the translator's functions read it (their binding 31). Sizes, builds, refits,
copies, the size of a compacted copy and the compacted copy are Vulkan's. A structure is set at a buffer index
of a stage, and is a binding of the stage's set like any other. Two things the tests showed: an intersection
query takes an opaque triangle without asking and hands the function a triangle that is not opaque as a
candidate, on Apple's device as on the card; and the translator started a query into a primitive structure with a
mask of 0, so that it met nothing (fixed, with a test: `translator/translator/tests/arcxe_metal3.rs`).

**Function tables.** The card calls no function it is handed at run time. With the functions a pipeline's
descriptor links in hand, the translator makes of every lookup in a table a choice among them, and the table is
what the choice reads: a buffer of 64-bit numbers, i + 1 for the i-th linked function and 0 for none. A function
handle is that number; `setFunction:atIndex:` writes it; a table is set at the buffer index the function names
for it. The translator read such a table only from a module with opaque pointers, which Apple's compiler does not
write for Metal source: fixed there, with a test.

**Binary archives and fast resource loading.** What is compiled is kept elsewhere here, for every program without
its asking (the translations in the store on disk, what the card's compiler made in Mesa's cache). So an archive
is the list of the pipelines that were added to it: adding one makes it once, a pipeline state asked for with
"fail if it is not in the archive" is made if the list has it, and the archive's file holds the list. Fast
resource loading needed no code: Metal's base class has the queue, the command buffer and the file handle, and
they load into this driver's buffers and textures.

**Not there** (each says so when it is asked for): a mesh's point size, clip distances, and what a primitive may
carry beside its own values (a layer, a viewport, "culled", a primitive ID), which the translator's lowering does
not take; values of a mesh that are halves, shorts or bytes; an object function's threadgroup memory; more
primitives to a mesh threadgroup than the card gives (256); patches drawn with their arguments in a buffer;
intersection functions of the program's own, so bounding boxes are built and never hit; motion, curves, and
instance descriptors that the card itself writes (their buffer has to be one the processor can read, filled when
the build is encoded); function tables in argument buffers; functions added to a pipeline state that is made
already; dynamic libraries, barycentric coordinates (the card's driver has them from the next generation on),
rasterization rate maps, vertex amplification, counters and sparse textures, which the device answers "no" to.
Apple's frameworks ask an archive for more than the public interface (Maps asked
`newSpecializedFunctionWithHash:libraryPath:`): answered nil, which they take for "not in the archive".

**Tests.** The part `metal3`, 165 checks, on the A750 and on the M4; with it the parts of `--all` are 3,096 checks
on the card and 3,021 on the M4, none failing (2026-12-05; the card's count through Metal's loader, the bundle
installed). Host tests for the plain C (`tests/host/test_metal7.h`, on modules of `spirv_probe4.h`): what an
evaluation stage reads, the two stages made for it read back by the driver's own scan, every format of data per
patch, a mesh kernel made a mesh and a task stage, the binding table with an acceleration structure; and every
function that reads a module handed it cut short at every word and with words changed. The stages `arcxe-xlate`
writes out (`--mesh`, and `ARCXE_METAL_DUMP` for a pipeline's tessellation stages) were handed to `spirv-val` by
hand. Three changes to the translator, each with a test (`NOTICE`).

### Shaders

Metal compiles Metal source into AIR, which is LLVM bitcode, and a driver is handed AIR whatever the program
started from. Three steps turn it into what Mesa takes (`metal/driver/axm_translate.m`):

1. **A function's bitcode.** A library is Metal's own object (`_MTLLibrary`), whatever it was made from:
   `_MTLDevice` has Apple's compiler service compile source, reads a `.metallib`, and has the same service
   specialize a function for **function constants** (`newFunctionWithName:constantValues:`) and build stitched
   libraries; all of that works for a device that is not Apple's. Each function is a `_MTLFunction`, and
   `-[_MTLFunction bitcodeData]` gives its AIR, the specialized function its own. The driver keeps what it makes
   of a function (`AXMShader`: the LLVM assembly, the modules) beside the function object, and once per bitcode:
   two functions with the same bitcode (SHA-256) and kind share it. Nothing is translated until a pipeline state
   wants the function. The project's own reader of the `.metallib` container (`metal/driver/axm_mtlb.h`, plain
   C; a header, a list of functions with name, kind and place of the bitcode, one LLVM module per function; every
   offset checked against the length) is what `tools/arcxe-xlate` still uses, without a device.
   *Tests:* the reader runs in the host tests on a library Apple's compiler made (7200 bytes, checked in as
   `tests/host/metallib_probe.h` with its source): the two functions, their names, kinds and bitcode; the
   library cut short at each of its 7200 lengths (refused as long as any bitcode is missing); each of its first
   462 bytes set to 0, to 0xff and with its top bit turned (refused, or read inside the library); and a library
   the test makes itself, with the list of functions at its very end, damaged in nine ways. The copy the reader
   is given ends at a page that cannot be read, so a read beyond the library ends the test program. *Bug
   injection:* 20 bugs in the reader. The first version of the test let 9 of them pass, all of them reads
   beyond a list or an entry that happened to stay inside the 7200 bytes; the library with its list at the end
   is what that showed was missing. Now 11 fail checks, 8 end the test program at the unreadable page, and one
   passes: the limit on the number of functions, which only bounds how much memory a damaged library can make
   the reader ask for (the entries that are not there are refused either way).
2. **Bitcode to LLVM assembly, with the system's own LLVM.** macOS ships the LLVM of its Metal compiler as a
   library (`GPUCompiler.framework`, the one the compiler service uses), and that library has LLVM's C interface.
   The driver parses each module with it and prints it. So the text comes from the LLVM that wrote the bitcode,
   with AIR's own target triple, and nothing has to be shipped or installed for it. (The reference ships an
   upstream LLVM for this step; Apple's compiler tools are not on a Mac without Xcode.) LLVM's default answer to
   an error in its input is to end the process, so the driver gives it a handler that takes the error instead; a
   file of random bytes is refused with "file doesn't start with bitcode header".
3. **LLVM assembly to SPIR-V**: `nvmtl_translate` of `libnvmtl_translate.dylib`, and `nvmtl_reflect` for the
   translator's account of the function's arguments. Each function becomes a module of its own with the entry
   point `main`; a vertex function's `[[attribute(n)]]` inputs are at location n. A function that does not
   translate keeps its reason, which the pipeline state's error then gives; the others of the library are not
   affected. **A function can have several modules**, because three things that Metal says with a draw or a
   dispatch the translator wants to know when it translates: the lengths of threadgroup memory, which sampler
   slots hold a sampler with coordinates in pixels, and whether a kernel is dispatched with its numbers in a
   buffer. The assembly is kept, and a module is made for each such combination when it first occurs
   (`struct axm_module_key`).

**What a pipeline says of its arguments** (`MTLRenderPipelineReflection`, `MTLComputePipelineReflection`) is not
made by the driver. A function carries Apple's compiler's own account (`-[_MTLFunction reflectionData]`), and
Metal's class `MTLFunctionReflectionInternal` reads it into the public objects (`MTLBinding`, `MTLArgument`,
struct and array types). `-[_MTLFunction reflectionWithOptions:]`, the direct way, answers nil for this device: it
wants a compiler plugin of the card's maker. The pipeline states hand out subclasses of the two public
reflection classes that pass those objects on.

`out/metal/arcxe-xlate <translator> <source.metal> <dir>` (`tools/arcxe-xlate.m`) runs these steps on any Mac,
without the card, and writes each function's assembly, SPIR-V and reflection: what the translator makes of a
shader can be read before anything goes to the card. `ARCXE_METAL_DUMP=<directory>` makes the driver write the
same.

The translator is built by `build/build_translator.sh` with the Rust compiler that is on the build machine; it
fetches Rust's standard library for x86_64 (checked against the release's own manifest) and the 17 crates the
lock file names (checked by cargo against the lock) into `out/rust`, and writes nothing outside it.

### A function's arguments

A Metal function says `[[buffer(n)]]`, `[[texture(n)]]`, `[[sampler(n)]]`, and an encoder has, per stage, 31
buffer slots, 128 texture slots and 16 sampler slots. In Vulkan a stage's arguments are the bindings of a
descriptor set. The way from the one to the other:

- **Where the translator puts an argument.** Its documented layout (`translator/translator/docs/REFLECTION.md`)
  is one set with buffers at binding n, textures that are sampled or fetched at 32 + n, samplers at 160 + n,
  textures written as storage at 480 + n, and samplers a shader declares itself in the free bindings from 160.
  Every buffer is a storage buffer. The reflection (JSON) names, for each argument, its kind, its Metal index and
  its binding. As the reference's plugin uses it, the translator does something else with textures: it reaches
  them through a table and one heap of all textures, which that plugin fills. It has a switch of its own for the
  documented layout (`NVMTL_NO_BINDLESS_ALL`, read once from the environment), and the driver sets it before the
  translator's first translation. It also tells the translator two things about the card through
  `nvmtl_translate_set_caps`: that storage images can be read and written without a format in the shader (a
  kernel's `texture2d<float, access::write>` does not say whether it will be given RGBA8 or R32Float; without
  this the translator writes `R32f` into the module), and that there are no rasterization rate maps.
- **What the module really has** is read from the module (`axm_spirv.h`): every variable with a set and a
  binding, and whether it is a storage buffer, a sampled image, a storage image or a sampler, of what dimension,
  one or an array; the locations the stage reads and writes; whether it has push constants and which
  specialization constants. The reflection is made without building a module, so the two can differ; the driver
  builds its table from both (`axm_bind_build`) and **refuses a function where they disagree**, or that has
  something it cannot bind (an array of samplers, an array of buffers, a set of the translator's other
  arrangement), with the reason in the error of the pipeline state.
- **An array of textures as one argument** (`array<texture2d<float>, 4>` at `[[texture(n)]]`) takes the slots n
  to n + 3 in Metal and is one binding with four members in the module. The table notes the count, and the
  descriptor set is written with the four slots' textures. Each thread or fragment may pick another member,
  and for that the module needs a decoration the translator does not write
  ([below](#what-else-the-translator-showed)).
- **A set per stage.** The translator translates each function by itself and puts its arguments into set 0. A
  vertex function's buffer 0 and a fragment function's buffer 0 are different slots, so the fragment function's
  set is moved: its module's `DescriptorSet` decorations are rewritten from 0 to 1 (`axm_spv_move_set`). A
  render pipeline's layout is the vertex function's set and the fragment function's; a kernel's is its one set.
- **At a draw or dispatch**, if a slot of the stage changed or another pipeline state was set, a descriptor set
  is taken from a pool that lives as long as the command buffer, written from the slots through the function's
  table, and bound. (Since 0.26.0 less often: a slot set to what it holds already changes nothing; a set is
  written anew only if something it is made of changed, or the function's module is another; up to four of a
  module's buffers take their offset when the set is bound, so that a draw which only moved an offset binds the
  set it has again; and the pools are kept from one command buffer to the next.
  [Section 10](#10-what-a-draw-and-a-call-cost-0260).) Bytes given with a call (`setVertexBytes:` and the like) go into a buffer of the command
  buffer's own. A slot the program left empty is given a buffer of zeroes or a texture of one texel of the kind
  the shader declares, and the log says so once.
- **Vertex data** comes from the same buffer slots, through the vertex descriptor. A card takes fewer vertex
  buffers than Metal has slots (and programs like slot 30), so the slots in use become Vulkan's vertex bindings
  numbered from 0 (`axm_vertex_build`); attributes the vertex function does not read are left out, and one it
  reads and the descriptor does not describe refuses the pipeline state. A step per instance with a rate is
  Vulkan's divisor; a constant step is a stride of nothing.
- **A kernel's threadgroup size** is given with each dispatch in Metal and is part of the pipeline in Vulkan.
  The translator's kernels take it through three specialization constants, so a compute pipeline state has a
  Vulkan pipeline per size it was dispatched with. Where a dispatch lies in the grid they read from 48 bytes of
  push constants (the grid in threads, the first thread, the first group, the grid in groups).
  `dispatchThreads:` with a grid that is not a multiple of the group becomes up to eight dispatches: the whole
  groups, and the remainders as smaller groups (`axm_dispatch_plan`, the translator's contract). Threadgroup
  memory is given a length with the dispatch too, and the translator wants it when it translates: a kernel's
  LLVM assembly is kept and translated again for each set of lengths it is dispatched with.
- **A dispatch whose numbers are in a buffer** (`dispatchThreadgroupsWithIndirectBuffer:`). The card reads the
  three numbers when it runs the dispatch; the 48 bytes of push constants are written when the command buffer is
  recorded, and the buffer may get its numbers from a kernel that runs earlier in the same command buffer. So
  for such a dispatch the 48 bytes are made on the card: a kernel of the driver's own (`dispatch_words.comp`,
  one thread) reads the three numbers and the threadgroup's size and writes the twelve words into a small buffer,
  and the program's kernel is used in a form that reads them from a uniform buffer instead of push constants
  (`axm_spv_push_to_uniform` turns the module's push-constant block into a uniform block at binding 639 of the
  kernel's set). Then `vkCmdDispatchIndirect`. A dispatch with its numbers in the call uses the push constants as
  before.
- **A sampler with coordinates in pixels** (`normalizedCoordinates = NO`). Vulkan has such samplers, with so many
  conditions (no mipmaps, one address mode, only some kinds of texture) that the translator does not use them:
  it is told the sampler's state when it translates (`nvmtl_translate_samplers`) and writes the sampling as
  arithmetic on the texture's size and texel fetches. So the state must be known before the module exists, and
  Metal gives it with `set...SamplerState:` before a draw. Each different such state gets a small number in the
  device (up to 255), an encoder knows which of its 16 sampler slots hold one, and the draw or dispatch takes
  the module made for exactly those; a function used with other samplers in those slots gets another module.

*Tests.* The three headers are plain C and run in the host tests (`tests/host/test_metal2.h`): the format tables
against what each format's name says (bytes, blocks, depth, stencil, sRGB, signed or not) and the arithmetic of a
copy between a buffer and a texture; the scan on three modules the translator made (`tests/host/spirv_probe.h`,
with their source and reflection), each cut short at every one of its bytes and damaged in each of its words
three ways, on a copy that ends at a page that cannot be read; and the tables built from those modules and from
modules and reflections that disagree. 27,093 checks. *Bug injection:* 140 bugs in the three headers (35, 42 and
63). 120 fail checks, 17 end the test program (at the unreadable page, or caught by the undefined-behaviour
sanitizer), 2 make it run for ever, and 1 passes: a check in `axm_bind_build` that one binding is not two kinds of
argument, which cannot be reached, because the reflection's one name for a binding fits one kind and the other is
refused before as a disagreement. The first run let more pass; each got a check (a length that is not whole
words, an instruction shorter than its kind at the very end of a module, an array without a length, more
variables than the table holds, an array of arrays).

### Heaps, late store actions and the other pieces

What Apple's table gives every device, and how each is made on Vulkan here. Each has a test in the part `every`
or `gaps`.

- **A heap** is one allocation of the card's memory (`VkDeviceMemory`), private or shared as the heap is, and its
  buffers and textures are Vulkan buffers and images bound into it at a place. Which ranges are taken is plain C
  (`axm_heap.h`): an automatic heap gives the lowest place that is free and aligned, a placement heap the place
  the program names, and ranges of a placement heap may lie on each other, which is what such a heap is for.
  What a buffer or a texture needs in a heap (`heapBufferSizeAndAlignWithLength:`,
  `heapTextureSizeAndAlignWithDescriptor:`) is asked of the card without making one
  (`vkGetDeviceBufferMemoryRequirements`, `vkGetDeviceImageMemoryRequirements`).
- **A store action given late.** A pass may leave an attachment's store action open
  (`MTLStoreActionUnknown`) and name it before `endEncoding`. Vulkan wants it when the pass begins. So such an
  attachment is stored, whatever comes; and if what is named at the end resolves, a second pass of no draws
  follows that loads the attachment and resolves it. (Metal's validation allows, for an attachment with a resolve
  texture, only the actions that resolve to be named late.)
- **Visibility results** are Vulkan's occlusion queries: a pass with a visibility buffer gets a pool of queries,
  reset before the pass begins; `setVisibilityResultMode:offset:` ends the running query and begins the one for
  that offset, precise if the mode counts; after the pass the results are copied into the buffer, 8 bytes each,
  by the card.
- **Programmable sample positions** (`setSamplePositions:count:` of the pass descriptor) are
  `VK_EXT_sample_locations`, switched on and off as dynamic state. The card takes positions in sixteenths of a
  pixel, as Metal gives them.
- **A texture on a buffer's memory** (`-[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]`), and **on an
  IOSurface** (`newTextureWithDescriptor:iosurface:plane:`). In Metal the texture and the buffer are the same
  bytes. Here they are not: the texture has an image of its own, the buffer's or surface's bytes are copied into
  it when it is given to an encoder or read from the CPU, and copied back when a command buffer that wrote it
  ends; while one that writes it is under way, nothing is copied in. A program sees the same bytes at every point
  where Metal lets it look (the tests write on one side and read on the other, both ways). Why not the same
  memory: an image on a buffer's memory needs its rows as long as the program says, and Vulkan lets a driver
  choose the row length unless it has `VK_EXT_image_drm_format_modifier`, which this build of Mesa has not. So
  a texture on a surface has an image of its own. Since stage 16 the copy between the two is the card's: the
  surface's own pages are given to the card as a buffer (`axm_surface.h` says when that can be: memory that
  begins and ends on a page, rows of whole pixels, the picture inside it), a command buffer that wrote the texture
  ends with the card's copy of the image into those pages, and the copy the other way, when the texture is
  handed to an encoder, is the card's too. No byte goes through the CPU, and the surface holds the picture when
  the command buffer completes, which is what a drawable needs
  ([How a layer gets its drawables](#how-a-layer-gets-its-drawables)). Where the pages cannot be given, the rows
  go through the CPU as before (`ARCXE_METAL_SURFACE_COPY=1` forces that, for comparison).
- **The stencil resolve filter "the sample the depth resolve chose"**
  (`MTLMultisampleStencilResolveFilterDepthResolvedSample`). Vulkan resolves depth and stencil each by a rule of
  its own and has none that ties them. With the depth filter "first sample" the chosen sample is the first, which
  is Vulkan's stencil resolve. With the minimum or the maximum, the pass keeps its multisampled depth and stencil
  whatever the program's store action says, Vulkan's resolve puts the first sample's stencil into the target,
  and a pass of the driver's own follows over the target's stencil alone (`endEncoding`): one triangle over
  the whole target (`shaders/whole_target.vert`), and a fragment shader (`shaders/stencil_pick.frag`) that reads
  each sample's depth, takes the sample with the smallest or the largest (the first of equals) and writes that
  sample's stencil as the stencil reference of a test that always passes and replaces
  (`VK_EXT_shader_stencil_export`, which the card has; without it the first sample stays and the driver says
  so). A pipeline per stencil format, made when first needed. The test: a quad's edge cuts a column of pixels
  between its samples, the drawn samples have depth 0.25 and stencil 7, the others 1.0 and 2; with the minimum
  the column's stencil must be 7 and with the maximum 2, whichever the first sample is. It passes on the A750
  and on Apple's M4.
- **A new texture is zeroes.** Metal does not say what a new texture holds. Apple's device hands out memory that
  is zero unless the process itself has just let go of it; here a texture of a heap is given the lowest place
  that is free, which is the place of the one just let go of, with what that one held. Apple's own frameworks
  leave texels unwritten and count on zeroes: `MPSNNSlice` writes its clip rectangle and nothing else of the
  picture it makes, and once stage 16's fix made the matrix kernels before it write real products, the rest
  of that picture held them (832 of 2,048 values apart from Apple's device). So every new image is cleared in
  the command buffer that sets it up, which each already had (`to_general`, `axm_vk.c`): one more command, and
  no time that could be measured (every part: 5.8 to 6.1 s with and without; Core Image's 244 filters: 16.60
  and 16.61 s). Not cleared: a format in blocks, which the card cannot clear, and a texture a program places in
  a placement heap itself, where another may be meant to lie under it. `ARCXE_METAL_ZERO_TEXTURES=0` leaves
  images as their memory was. The test is the card's only, since Apple's device makes no such promise (a
  texture made there after one of its size was let go of was seen to hold that one's contents): nine textures
  of a heap, each made where the one before lay, each new one zeroes; it fails with the clearing off.
- **The threads of a SIMD group run in step.** A compute pipeline state says how many threads a SIMD group has
  (`threadExecutionWidth`: 32 here, as on Apple's M4), and Metal's language has a barrier for one SIMD group
  (`simdgroup_barrier`). A kernel may hand a value from one thread of a SIMD group to another through
  threadgroup memory with nothing but that barrier between the write and the read; Metal Performance Shaders'
  fast kernels do, in threadgroups of exactly `threadExecutionWidth` threads. The translator writes the barrier
  as a control barrier whose scope is the subgroup, and Mesa makes of that a fence for the thread's own memory
  operations and no waiting (`brw_from_nir.cpp`: only a barrier of the whole threadgroup waits, and not even
  that one when "the whole workgroup fits in a single HW thread, so all the invocations are already executed
  lock-step"). So it is right exactly when the group's threads are one hardware thread, and Mesa's compiler
  runs a kernel 8, 16 or 32 threads to a hardware thread as it sees fit: `INTEL_DEBUG=cs` showed 8 for the
  local contrast normalization. Its picture then had other numbers in two or three pixels of the last row, not
  the same ones from run to run (8 or 12 of 1,024 values, up to 0.36 off), wherever a thread read its
  neighbour's slot before the neighbour's hardware thread had written it. It had agreed in stage 15, by the
  timing of that day. Now a kernel whose module has such a barrier, or declares one of the capabilities for
  operations across a subgroup (`axm_spv_simd_groups`, plain C, in the host tests), is compiled with a
  required subgroup size of 32 (`VkPipelineShaderStageRequiredSubgroupSizeCreateInfo`, in Vulkan 1.3): Mesa
  then compiles it for 32 in step or not at all, and if not at all the driver compiles it as before and says
  so. Other kernels are left to the compiler (with every kernel at 32 the 123 cases of Metal Performance
  Shaders took 84 s instead of 57). With it all 123 agree with Apple's device, run after run;
  `ARCXE_METAL_SIMD_GROUPS=0` brings the difference back. The project's own test of the property
  (`gaps.simd_groups`: each thread reads what its two neighbours wrote before a `simdgroup_barrier`, one half
  of each group a thousand steps late) passes on both machines, **and on the card also without the rule**: it
  did not bring the two halves apart. The case that fails without the rule is Apple's kernel.
- **Command buffers end on two queues** of a command queue: one waits for the card and sets the status, the
  other calls the handlers. So a completed handler that waits for a later command buffer of its queue gets it:
  the later one's status does not wait for the handler that is waiting for it. On Apple's own device (an M4,
  macOS 27.0.1) that wait never returns; Metal's documentation promises neither. The test for it runs on the card
  only, since a test that hangs on Apple's device shows nothing about Metal.

*Tests.* The plain C of these pieces runs in the host tests (`tests/host/test_metal3.h`, on a kernel the
translator made, `tests/host/spirv_probe2.h`: an array of three written textures, an array of two read ones, a
buffer and a block of push constants). `axm_spv_push_to_uniform`: the kernel's module comes back two
instructions longer with nothing else changed but the storage class, and its table then has the driver's
binding; modules without push constants, with two blocks of them, or without a decoration to put the new ones
beside are refused. `axm_spv_nonuniform`: the three capabilities, the extension (none from SPIR-V 1.5 on), a
decoration for each access and for what is loaded through it; done again to its own result, nothing is declared
twice; every word of the module is still there, in order; a module without such an array says that there is
nothing to do. Both run on the module cut short at every length and damaged in every word three ways, on a copy
that ends at a page that cannot be read, and what they return is measured against the block the allocator gave
for it. `axm_bind_build`: arrays of read and of written textures from their first slot, an array the reflection
gives another length or kind, an array of samplers and one without a length refused. `axm_heap.h`: first fit,
alignment, the whole heap and not a byte more, many ranges taken and given back in a made-up order against a
count of the bytes that the test keeps itself, ranges of a placement heap on each other, a heap as large as a
number can say. 565 checks. *Bug injection:* 89 bugs (31 in `axm_heap.h`, 18 and 28 in the two functions of
`axm_spirv.h`, 12 in what `axm_bind_build` got), each one change of text with the host tests built and run on
it. Twelve passed the first time they were run. Eleven got a check each: rounding up that wraps around, a search for
room that goes back behind a range inside another (twice), a length that is not whole words, an instruction too
short for what is read of it at a module's very end (twice), an ID bound no module can have, another extension
with a name as long, a capability behind the types, and the memory for the new module a word or a few short
(twice; without the address sanitizer, which hangs on the build machine, that shows only where a module's length
is exactly a size the allocator hands out, so the tests make modules of 64 lengths in a row). Now 73 fail
checks, 10 end the test program, 5 make it run for ever, and one passes: `>=` for `>` where a range that adds no bytes is added to a count, which is the same in effect.

### A defect in the translator

The compute part found one, on the card: a kernel that wrote a struct through a device pointer had some members
in the wrong place. Which layer, with the evidence:

- The LLVM assembly was right: `getelementptr inbounds %struct.MixedOut, ... i64 %idx, i32 4` for the fifth member.
- The SPIR-V was wrong: the access chain for that store named member 3. So not Mesa, not the kext.
- `spirv-val` accepts the module: the member it names has the same type.
- The smallest case: `struct G { int sum; long l; ulong ul; }; kernel void k(device G *out, uint gid) { out[gid].ul = 5; }`
  stores to `l`. With the translator's own phase dump (`METAL2VULKAN_PHASE_DUMP`) the index is right after its
  first phase and wrong after the "interface" phase, which rewrites a buffer argument's accesses.
- The cause (`translator/translator/src/passes/resources/rewrites/air_struct_remap.rs`,
  `remap_air_struct_member_index`): it turns an LLVM field index into a member of the struct as the buffer has
  it by walking the members and counting **every gap in the layout as a padding member of LLVM's struct**. Apple's
  compiler writes some records as packed LLVM structs with a member of bytes in every gap (then the count is
  right) and others as ordinary structs, where a gap that alignment explains has no member: `{ i32, i64, i64 }`
  has nothing between the `i32` and the first `i64`. For those, every field behind the gap came out one too low,
  and where that neighbour had the same type the translator took it. A different type made it fall back to the
  index as given, which is why most structs worked.

It was fixed in `translator/` (LGPL, recorded in `NOTICE`), not worked around in the driver: a wrong member in a
module is nothing a driver can see. The function now asks the module, which still holds the struct as LLVM has
it, whether that struct has padding members, and keeps the index if it has none. A test in the same file
translates the kernel above and reads the member from the module: it fails without the change ("left: 1, right:
2") and passes with it. The translator's own 2,263 tests pass with the change; and of the 89 shaders of the test
program, 88 translate to the same bytes as before and the 89th is the kernel that was wrong.

### What else the translator showed

Three more findings of that stage, none of them changed in `translator/` then. (The third, argument buffers,
has since been built on: [Argument buffers](#argument-buffers). What was changed in `translator/` for that and
for Apple's frameworks is under [More defects in the translator](#more-defects-in-the-translator); `NOTICE`
lists every change.)

- **A missing decoration, made up for in the driver.** A kernel that picked a member of an array of textures by
  its thread's position wrote the right texels into the wrong members on the card: every thread of a threadgroup
  used the member one of them had picked. The layer, with the evidence: the test's arithmetic check, which reads
  through a constant index, passed; the SPIR-V had the right access (`OpAccessChain` into the array with the
  thread's index) and `spirv-val` accepted it; and Vulkan says that an index into an array of bindings is taken
  to be the same for all invocations that run together unless the access is decorated `NonUniform`, which Mesa
  uses. The translator does not write the decoration. It is added in the driver (`axm_spv_nonuniform`, plain C,
  in the host tests): every access into such an array, what is loaded through it and what is made of that gets
  the decoration, and the module the capabilities. In the driver and not in the translator because the
  decoration is a statement about the module that needs nothing but the module, and because the reference's own
  use of the translator, one heap for all textures, is another arrangement that this project does not run and
  could not test a change against.
- **An array of samplers as one argument did not translate**, in either of the translator's arrangements:
  "sampler operand is a pointer whose exact sampler state was not recovered". A pipeline state of such a
  function was refused with that reason. (Since 2026-11-29 it is there, because a browser's WebGL needs it:
  ["A browser's GPU process on the card"](#a-browsers-gpu-process-on-the-card), item 7.)
- **Argument buffers translate only into the reference's arrangement.** With the documented layout that the
  driver asks for, a function with an argument buffer still comes out as follows, and the driver had none of it
  at the time, which is why argument buffers were not there. A texture member of the buffer is a number, an index into one
  array of all the process's sampled textures at set 2, binding 0 (131,072 members, the first few reserved for
  empty textures of each kind); written textures are a second such array at binding 2; samplers a third at
  binding 1 (2,048), or, where the translator can tell which member a call uses, bindings from 160 on in the
  function's own set, which the driver would have to fill at each draw from the bytes of the argument buffer
  (the reflection gives the member's offset). A buffer member is the buffer's 64-bit address on the card
  (`PhysicalStorageBuffer64`). What a driver needs for that: the three arrays as one descriptor set that is
  updated while bound, a number for every texture and sampler that is alive, device addresses for buffers,
  `MTLArgumentEncoder` (or the fixed layout Metal 3 defines) writing those numbers, and the residency Metal
  expects (`useResource:`). It was the largest piece that was missing, and the one row of Common1 that was.

### Argument buffers

A function may take a struct of textures, samplers, pointers to buffers and plain values as one buffer argument.
The program fills the buffer through an `MTLArgumentEncoder`, or writes each texture's and sampler's
`gpuResourceID` and each buffer's `gpuAddress` into it itself, and the card reads those when the function runs.

**Which of two ways, and why.** Either the driver is given the arrangement the translator already turns an
argument buffer into (one heap of all textures as a descriptor set of its own, a number for every texture and
sampler, buffers by their address on the card), or the translator learns to put an argument buffer's members into
the function's own set, which the driver fills at each draw from the buffer's bytes. The first was built, on
this evidence:

- With the translator's other arrangement switched on, a function that reaches a second argument buffer through
  a pointer in the first, or that picks one of an array of argument buffers per fragment, does not translate at
  all; with the heap it does. Those are what Metal calls tier 2, and what programs written for macOS 13 and
  later do.
- Metal promises that the card reads the numbers when the function runs: an argument buffer may get its bytes
  after the draw was encoded, from the CPU or from a copy the card makes earlier in the same command buffer.
  A set filled from the bytes at encode time cannot see either. (The test `argbuf.late` does both.)
- What the heap needs, Mesa's driver has on this card: descriptor sets that are updated while bound and need not
  be full (`descriptorBindingUpdateAfterBind`, `PartiallyBound`, `UpdateUnusedWhilePending`), 131,072 and more
  such bindings in a set, and buffer device addresses.

**What it is in the driver** (`metal/driver/AXMArgument.m`, `axm_argbuf.h`; the project's own code, MIT):

- *Numbers.* Every texture gets a slot when it is made and gives it back when it goes; every sampler state too,
  and two sampler states of the same description share one (Apple's documentation counts samplers by
  description as well). `gpuResourceID` is the slot with a mark in the upper half that tells a texture's from a
  sampler's; 0 names nothing. The slots are one bitmap each, searched from where the last one was found, so that
  a slot is not handed out again while others are free (a stale number in an old argument buffer then names an
  empty texture for as long as possible, not another picture). `axm_argbuf.h` is plain C and in the host tests.
- *The heap.* Descriptor set 2 of every pipeline whose function reads one: an array of 131,072 sampled images
  (binding 0), one of 2,048 samplers (binding 1), one of 131,072 storage images (binding 2). It is made when the
  first such function is, written when a texture or sampler is made or goes, and bound with the pipeline. Slots
  1 to 5 hold an empty texture of each kind (2D, 2D array, 3D, cube, cube array): a member that names no texture
  reads one of them, as Metal says a null texture reads zero. The translator masks every number to the array's
  size, so no number reaches outside it.
- *Buffers.* A pointer in an argument buffer is the buffer's 64-bit address on the card plus the offset
  (`gpuAddress`; every buffer and heap is made with the usage for it), and a function that follows one is
  compiled for Vulkan's `PhysicalStorageBuffer64`. The argument buffer itself is bound as any buffer; where the
  function wants its address too, the driver gives it a table of the addresses of the buffers bound to the stage
  (the translator's `BufferAddressTable`, binding 640).
- *The encoder.* `MTLArgumentEncoder` is Metal's own machinery around two classes a driver supplies, both
  subclasses of base classes Metal exports for the purpose (`_MTLIndirectArgumentBufferLayout`,
  `_MTLIndirectArgumentEncoder`); which methods Metal calls on them, and in what order, was read from
  Metal.framework of macOS 26.6.1 under lldb. The layout is the struct layout of Apple's compiler: eight bytes
  for a texture, a sampler or a pointer, plain values by their size and alignment, as the function's reflection
  gives it; where the reflection gives no offsets (an encoder made from a list of descriptors) the driver places
  the members itself by the same rule. On the M4 an encoder for a struct of thirteen members of every kind puts
  them at 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 104 and 112, in 128 bytes aligned to 16; the driver's
  encoder puts them at the same places, and what it writes there is what `gpuResourceID` and `gpuAddress` say
  (`argbuf.layout`, found by letting the encoder write and looking where the bytes changed).
  `-[MTLFunction newArgumentEncoderWithBufferIndex:]` asks the function for its reflection, which Metal gets
  from a compiler object a device of Apple's has and this one has not; the driver answers that one question
  itself, for functions of its own device only.
- *Residency.* `useResource:` and `useHeap:` keep the resources alive until the command buffer has completed and
  bring a texture on a buffer's or a surface's memory in step, as binding it would.
- *What the translator leaves in the function's own set.* Some members it still makes bindings of the function
  (a sampler it can follow to its use; an array of textures; a written texture). The driver fills those at each
  draw from the argument buffer's bytes, which is right only for bytes that are there by then; so the translator
  was changed to read them through the heap as well (a switch, off for the reference's own use of the
  translator; [below](#more-defects-in-the-translator)), and the driver's filling is what is left for a
  translator without the switch.

**The tier.** `argumentBuffersSupport` answers **tier 1**. Everything Apple's documentation says tier 2 adds is
tested and passes on the card: argument buffers the card itself writes, pointers to other argument buffers,
arrays of them indexed by the function, written textures, the C layout, numbers written without an encoder
(`argbuf.nested`, `.indexed` with 16 and with 1000 textures, `.written`, `.direct`; they run on the card with
`--unannounced`). What is not established is tier 2's counts: the documentation gives them in the feature tables
(textures and samplers per function by the hundred thousand and by the thousand), and this heap holds 131,066
textures and 2,047 sampler descriptions for the whole process. A device that says tier 2 is believed by programs
that then do not check; so the device said what was certain. **Since 2026-12-05 it answers tier 2**, with the
claim of GPU family Metal3 ([Metal 3](#metal-3)): a card of that family is taken to have it, and what the tier
adds is what was tested. The counts are as they were, and `maxArgumentBufferSamplerCount` says the second of them.
`ARCXE_METAL_FAMILY=mac2` gives a process the answer of before.

**Tests.** The part `argbuf`: 123 checks, all passing on the A750 and on the M4. Host tests for the plain C (the
slots, the numbers, the layout rule, the binding table with a heap and with members of the function's own set):
in `tests/host/test_metal4.h`; a bug-injection pass over that logic, 108 bugs: 101 fail a check, 7 end the test
program, none survives (the first pass had six survivors; a check was added for four and two were redundant
code, which was removed).

### Apple's frameworks, broadly

The part `frameworks` hands each framework the device and asks for a picture or three. The part `broad`
(`tools/metal/amt_broad.m`) asks for what they have. The frameworks are called from the test program (the
process is still `arcxe-metal`; nothing is installed for it), offscreen, through Metal's loader. No result is
computed by the test: what a case must give is what the same call gives on Apple's own device, and each case's
record is compared between the two machines (`tests/metal/compare_broad.py`).

| Group | What runs | The tolerance its records state |
|---|---|---|
| ci | every filter of `[CIFilter filterNamesInCategory:kCICategoryBuiltIn]` (247 on macOS 26.6.1, 252 on 27.0.1) that gives a picture with ordinary inputs: its defaults, and for what has none a test picture, a mask, a colour, a text, a table; places and distances brought to the 64-pixel picture. Six are left out by name (they want a trained model, a camera's calibration, a depth map with its metadata, the description of a barcode that was read, or they ask a neural network of the system's). Then three cases with a texture as the source and the older way of rendering into one | bytes, 2 of 255 per machine |
| mps | 53 image kernels (blurs, median, Sobel, Laplacian, convolutions, morphology, the five thresholds, integral images, Lanczos and bilinear scaling, transpose, conversion, Canny, distance transform, statistics, row and column reductions, arithmetic, pyramids, histograms with equalization and specification, guided filter, keypoints), 25 matrix kernels (multiplication, sums, soft max, eight neurons, fully connected, batch normalization, copy, top k, LU and Cholesky decompositions and their solvers, two random generators), 45 neural-network kernels (seven convolutions, pooling, eleven neurons, normalizations, upsampling, padding, slicing, reshaping, reductions, arithmetic, image to matrix and back, a graph of five layers) | bytes 0 to 3 of 255; floats 0.0001 to 0.05 by the size of the values, each stated where the case is |
| scenekit | 70 scenes through `SCNRenderer`: nine of lights (omni, directional, spot, ambient, attenuated, coloured, area, a gobo, category masks), five of shadows (directional, soft spot, cascaded, deferred, a caster excluded), the five lighting models, physically based materials in an environment, emission, a reflective cube, culling, lines; seven of textures (filters, wrap, mipmaps, anisotropy, normal map, the maps of a physically based material, a sky box); eleven of transparency (the modes, the blend modes, sheets, a mask, node opacity); nodes by the hundred; text, a shape, geometry of the program's own as triangles, lines and points, a reflecting floor, a morpher, a skinner; the camera's effects (orthographic, bloom, vignette and colour, depth of field, ambient occlusion, fog, a multisampled pass); shader modifiers at SceneKit's four entry points, a program and a technique of the test's own Metal source, a node through a Core Image filter | a picture: 4 of 255 per machine, and 1 value in 100 may be further apart (edges) |
| spritekit | 42 scenes through `SKRenderer`: sprites (textured, tinted, part of a texture and nine-part stretching, a hundred, order and anchor, a tree with alpha, warped, through an encoder of the program's own), the eight blend modes, shaders of the program's own (on a sprite, with attributes, with a second texture, on a shape), particles (every range nothing, so that the scene is the same each time), text, effect nodes (blurred and hue-turned by Core Image, shaded, cropped by a shape and by a sprite), shapes, lights with normals and shadows, a tile map, a camera, a transform node, a SceneKit scene in a node, actions, a texture the CPU changes | a picture: 2 of 255 per machine, 1 in 100 further apart |

**A record of a picture.** A scene's picture has pixels on the edge of a shape or of a texel, and which side such
a pixel falls to turns on the last bit of a coordinate that the framework's own shader computed; two cards need
not agree in it, and Metal does not say they must. So a scene's record is of a kind of its own, `P`: every value
within the tolerance, except at most 1 in 100. The kinds for results Metal defines (`B` exact, `U`, `F`) are as
they were, and the driver's own tests use only those.

**The result** (the A750 against the M4; `tests/metal/run_broad.sh` on the card, the final build):

| Framework | Cases both machines ran | Agree | Do not |
|---|---|---|---|
| Core Image | 244 (241 filters, 3 texture cases); 6 filters not run on either; 5 filters exist only on the newer macOS | 239: 235 with Apple's device, 4 more with Core Image's own software renderer on the card's system | 5 |
| Metal Performance Shaders | 123 | 123 (121 before the translator built such kernels on device addresses) | 0 |
| SceneKit | 72 (70, and two more of one floor that tell its differences apart) | 70 (67 of 70 before) | 2, both the anisotropic filter, which is each card's own |
| SpriteKit | 42 | 41 | 1, and it is not the card's |

On the card every case gave a result (none ended the process, none was refused), the driver had in use
afterwards what it had before, the desktop's processes were the same processes and there was no new crash
report. With the family not claimed (`ARCXE_METAL_NO_FAMILY=1`) all 479 results are the same byte for byte.

**Core Image is two things that differ between the machines**: the device, and Core Image itself (macOS 26.6.1 on
the test PC, 27.0.1 on the Mac). To tell them apart, the group was also run with Core Image's software renderer
(`kCIContextUseSoftwareRenderer`, `AMT_BROAD_SOFTWARE=1`) on both machines. On the Mac, Apple's device and the
software renderer agree for 238 of 246 filters, so the software renderer is a fair second witness; the two
systems' software renderers disagree with each other for 22. A filter on the card counts as agreeing if it is
Apple's device's or the software renderer's of its own system. The five that are neither:

| Filter | From Apple's device | From the software renderer of its own system | The two systems' software renderers |
|---|---|---|---|
| CICannyEdgeDetector | 210 of 16,384 values | 294 | 168 apart |
| CIDroste | 8,192 | 8,192 | all 16,384 apart (yellow on the one system, black on the other) |
| CIEdgeWork | 4 values, by 5 where 4 is allowed | 1,236 | 1,232 apart |
| CISixfoldRotatedTile | 14 | 62 | 76 apart |
| CISobelGradients | 415, the largest by 36 | 823 | 696 apart, the largest by 36 |

For each of the five the two systems' own software renderers are as far apart as the card is from either: these
are filters whose result is not one thing across two versions of Core Image, and no layer of this project is
shown to be wrong by them. They are listed as differing, not excused.

**Metal Performance Shaders: the two** were `MPSMatrixMultiplication` with and without transposes: a block of
the result was zero on the card. The layer was the translator, which read zero through pointers it could not
follow; it refuses that now and builds such a kernel on device addresses
([below](#more-defects-in-the-translator)), and all 123 cases agree with Apple's device.

**SceneKit: the three**, each with its layer. In each the picture is the same to the eye; where they differ was
looked at pixel by pixel (the two machines' records laid on each other), then asked of the driver
(`ARCXE_METAL_TRACE=1`: the sampler state SceneKit makes for the scene), then reproduced with a test of the
project's own on both machines.

| Scene | What differed | The layer, and the evidence | Now |
|---|---|---|---|
| `texture.repeated_nearest` (a turned plane, a texture read with the nearest filter): 1,448 of 36,864 values | along every line between two texels the card had blended colours (5,0,0 on Apple's device, 70,93,0 on the card) | **the driver.** SceneKit's sampler state is nearest, nearest, no mip filter, **anisotropy 16**: it gives every material the largest anisotropy. The driver handed the number to Vulkan, and the card's anisotropic filter is a mode of its sampler that stands in for the other filters and takes linear taps (Mesa: `vk_to_intel_tex_filter` gives `MAPFILTER_ANISOTROPIC` for nearest and linear alike once anisotropy is on). Apple's device takes each tap with the state's own filter. `texture.sampler_anisotropy_filters`: nearest filters, anisotropy 16, a footprint of 1.3 x 1.6 texels: every pixel is its nearest texel on Apple's device; on the card every byte differed | fixed: the anisotropic filter is switched on only for a state whose two filters are linear (`axm_sampler_anisotropy`, in the host tests). The test passes on both machines and the scene agrees |
| `texture.anisotropic` (a floor into the distance, mip filter linear, anisotropy 8): 472 values | the 40 pixels of the right half of the horizon's row, which Apple's device leaves to the sky and the card gives the floor; and some 330 pixels in the floor up to 20 apart | **the two cards' rasterizers and anisotropic filters; no layer of this project.** The floor's far edge runs along a row of pixel centres, and which pixels an edge through centres takes is the rasterizer's last bit. The same floor without the anisotropic filter (`texture.anisotropic_off`) agrees but for exactly those 40 pixels; seen from a little higher (`texture.anisotropic_from_higher`) the row agrees and what is left is in the floor. What an anisotropic filter makes of a long footprint Metal does not define | differs, with its cause known |
| `material.reflective_cube` (a sphere that reflects a cube map): 754 values | a ring one to four pixels wide on the sphere's rim, where the reflected direction turns fastest | **the card's sampler: it does not filter a cube map anisotropically.** SceneKit reads the cube map (one level) through linear filters with anisotropy 16, whatever the material says. `texture.cube_rim` draws the same with a shader of the test's own: with anisotropy 1 the two machines' pictures agree in every pixel, so the translator, the driver and the card read a cube map as Apple's device does; with anisotropy 16 Apple's device changes 1,191 of the rim's 1,256 pixels and the card changes none | differs, with its cause known |

**SpriteKit: the one** is `shape.smoothed_edges`, a circle with a smoothed outline: the soft edge is one pixel
wide on the Mac and two on the test PC. SpriteKit makes that edge as geometry, on the CPU, and how wide goes by
the scale of the machine's main display (2 on the Mac, 1 on the test PC; the test prints it), not by the device.
The same shapes with the smoothing off agree. It is passed to the comparison as known, by name.

**What the frameworks found, by layer.** Every one of these was found by a case that passes on Apple's device,
and each is tested now by a test of the project's own where that is possible:

| What happened on the card | Layer, and the evidence | What was done |
|---|---|---|
| 55 of Core Image's kernels were refused ("owned Load violates its pointer-pointee and value-type contract"), and Core Image then drew nothing for that step: 67 filters showed the picture drawn before | translator: the same LLVM assembly (`ARCXE_METAL_DUMP`) fails in the translator's own tool on any Mac, and translates when the pointer is given to the function directly | fixed in `translator/` ([below](#more-defects-in-the-translator)) |
| `MPSMatrixSum` gave zeroes | translator: the module is valid and reads `column + row * rowBytes` floats in | fixed in `translator/` |
| The green and blue of `MPSImageHistogram` were wrong, the red right; with them histogram equalization and specification, and Core Image's area histograms and Otsu threshold | translator: the module steps a pointer by 256, then by 512 | fixed in `translator/` |
| SceneKit ended the process (SIGFPE in `SCNMTLComputeCommandEncoder::dispatchOnGrid1D`) for a morpher and for a skinner | driver: the compute pipeline state was nil, because a kernel with a stage input was not in the driver; SceneKit divides by the nil state's `threadExecutionWidth` | the kernel's stage input is in the driver now (`every.stage_in`); the translator had it already and is told the layout |
| SpriteKit's effect nodes with a Core Image filter drew a white square | driver: `[CIImage imageWithMTLTexture:]` gave nil for the texture the node draws into, which SpriteKit makes without a usage; the driver said its usage was 0, Apple's device says 0x17 | a texture made with `MTLTextureUsageUnknown` is for every use and says so (`every.usage_unknown`) |
| Core Image's sunbeams had no beams | driver: Core Image copies a piece of its noise into an IOSurface through one texture and samples it through a second texture on the same surface, in the next command; each texture had an image of its own, brought in step with the surface when a command buffer completes | two textures on one surface are one image (`every.iosurface`, which fails on the card without it) |
| (stage 16) `MPSNNSlice` had other values around its clip rectangle once the matrix kernels before it wrote real products | driver: a new texture of a heap lay on what the last one there had held, and the kernel writes only its clip rectangle | a new texture is zeroes ([above](#heaps-late-store-actions-and-the-other-pieces); `gaps.new_texture_zero`, which fails on the card without it) |
| (stage 16) `MPSCNNLocalContrastNormalization` had other numbers in two or three pixels of its last row, not the same from run to run | driver: it announced SIMD groups of 32 threads and let Mesa run the kernel 8 to a hardware thread; the kernel hands values between the threads of a SIMD group across a `simdgroup_barrier`, which Mesa makes no waiting of | a kernel that uses SIMD-group operations is compiled for 32 threads in step ([above](#heaps-late-store-actions-and-the-other-pieces)); the case agrees in every run since |

**What the frameworks showed about themselves**, each a place where the test was wrong first, because Apple's
device is the reference and it did the same or made the difference plain:

- Core Image writes the pixels a picture covers and leaves the others. A new texture is not zeroes on Apple's
  device either (a texture made after one of the same size was released reads that one's contents, on the M4 as
  on the card), so the test clears the destination first, with Core Image's own `startTaskToClear:`.
- SpriteKit draws shapes and crop nodes into the stencil first. On the M4 the pictures are the same byte for byte
  with and without a stencil attachment in the pass; on the card, without one, a shape was its whole rectangle.
  A view of SpriteKit's own has the attachment, so the test's pass has it too. Why Apple's device does without
  was not found.
- An `SKRenderer`'s updates do not move an emitter's particles, on either machine; the emitter is told the time
  itself, after the scene's first update (before it, what it emits differs from run to run on the M4), and a
  time of 0 is "no time yet" to SpriteKit.
- SceneKit's picture of a material with a clear coat is one of two from run to run on the M4 (some 550 values up
  to 19 apart), so the scene is left out; and preparing a scene with a filtered node before its first frame
  (`prepareObject:`) ends the process on the M4.
- A sprite read with the nearest filter must not have a pixel's centre on the line between two texels: which
  texel is nearest there is a matter of the last bit.

`ARCXE_METAL_TRACE=1` in the environment makes the driver write a line for every pass (its attachments, load and
store actions), draw (the functions' names, the blend state), dispatch (the kernel's name, the grid), copy,
texture and sampler a program makes: it is how the lines above were read from what a framework does.

### More defects in the translator

Four changes in `translator/` came with argument buffers and three with the frameworks. Each is marked
"ArcXe (2026-11-15)" in the source, is recorded in `NOTICE` (LGPL-3.0-or-later, as the translator is), and has a
test in the translator's own suite that fails without the change (shown for each by taking the change out); the
suite, 2,272 tests, passes with them. Fixed there and not worked around in the driver because in every case the
module the translator gave was valid SPIR-V that did the wrong thing, or no module at all: a driver cannot see
either from outside.

With argument buffers (found by `argbuf` on the card, eleven failed checks in the first run):

- A function that sampled with a sampler of its argument buffer and read through a pointer of the same buffer
  had the read through the pointer turned into a null constant, in the retry that reads samplers from the
  sampler heap. That retry's construction is now given the device-address model when the function needs it.
- Arrays of textures and written textures of a directly bound argument buffer stayed bindings of the function's
  own set. They may now be read through the heap (a new switch, `NVMTL_ARGBUF_HEAP_MEMBERS=1`, which the driver
  sets; without it the translator does what it did, and its own tests of that arrangement pass).
- `is_null_texture` of such a member was answered when the function was translated; it is answered when it
  runs.
- A multisampled texture as a member was declared as a plain one.

With the frameworks:

- **A pointer handed back inside a struct.** Core Image stitches its kernels from pieces; one piece
  (`_ci_sampler_builder`) returns a struct of a texture, a sampler, a pointer to a matrix and a float2, the
  pointer being an offset into the kernel's one `void` constant buffer; the kernel takes the pointer out of the
  struct and gives it to the filter's function, which loads a float4 through it. What a pointer points into was
  followed through `insertvalue` and `extractvalue` inside one function and lost at a call that returns the
  struct. Now every internal call is inlined, before the first emission, in a module where an internal function
  returns a struct that holds a pointer to data (a struct that only wraps a texture or a sampler is not that
  shape). 55 kernels of Core Image translate with it.
- **A byte step on a pointer to floats.** Metal Performance Shaders addresses a matrix by its row bytes: a
  pointer to floats, stepped by a number of floats, cast to a byte pointer, stepped by `row * rowBytes`, cast
  back and loaded, aligned to 4. The emitter took the byte step for a step in floats and read the float as four
  separate bytes. An access aligned to a scalar's size through a pointer to that scalar can only have been
  stepped by a multiple of the size, so the step is rewritten, in the text, as a step in elements
  (`native/scalar_byte_step.rs`, new; typed pointers only, the cast back must be to the same type, and a load or
  store through it must be aligned to the type's size).
- **A pointer into threadgroup memory that a loop steps.** The histogram kernel keeps a pointer that starts at
  its threadgroup buffer and is stepped by 256 elements for each colour channel. A step composed with the one
  before it was given that one's index a second time in the lowering for threadgroup memory: 0, 256, 768 for
  0, 256, 512. Red was right, green and blue were not.

**Pointers the translator does not model read as zero** (stage 16; the one that stage 15 left).
`MPSMatrixMultiplication`'s kernel steps pointers to floats by the bytes of a row in nested loops, through `phi`s
of the cast pointers, and reads four floats at a time through casts to `float4` pointers. The translator's
ordinary model cannot follow such pointers. It gives a pointer it cannot follow a placeholder, a private variable
of zeroes, which is right for a pointer that is only carried about; but a load through a placeholder was emitted
as a zero of the type (`CopyObject` of a null constant), and a `memcpy` or a coherent store through one was
left out: a module that `spirv-val` accepts, and a block of zeroes in the product on the card. (A plain store
through one was refused already: "the write would be lost".)

What was done, in `translator/` (LGPL, in `NOTICE`):

- *The emission refuses.* Each such access is recorded (`Emitter::note_placeholder_access`) and the emission ends
  with an error that names them ("5 access(es) through an unmodeled pointer placeholder would read zero or be
  lost: a load through %184, ..."). Whatever construction the translator tries next is under the same rule, so no
  path gives a module with such a read.
- *A kernel is then built on device addresses.* In the translator's other model every buffer pointer is an
  address on the card, read from a table of the bound buffers' addresses, and pointer arithmetic is arithmetic;
  the reads are real loads. The emission of a kernel asks `kernel_needs_forced_device_addresses`: is the
  ordinary emission refused for placeholders, and the one on device addresses not? Then that one is taken.
- *The reflection asks the same question* (`requires_device_address_model_for_source`), because the driver makes
  the table of addresses from what the reflection says, and a module that reads a table nobody bound would be
  the next silent error. The answer is a property of the source, kept per source so that neither side emits a
  kernel an extra time, and only asked of a module that has a `phi` or `select` of pointers, a pointer made from
  an integer or a pointer loaded from memory.
- For vertex and fragment functions there is no table of addresses, so nothing is forced: such a function is
  refused, and the pipeline state with it, with the reason.

*The test that fails without it.* Stage 15 had no module of the project's own that showed the fault: its reduced
kernels (a float pointer stepped by bytes around one loop) translate correctly. What the real kernel has more is
the `float4` loads through casts of a pointer that a loop steps across an inner loop. A kernel of the project's
own with that shape, a matrix product by row bytes four floats at a time
(`translator/translator/src/testdata/arcxe_product_by_row_bytes4.metal`, and the assembly Apple's compiler makes
of it), has the same five loads emitted as zeroes. `placeholder_read_tests`: the ordinary emission is refused
and names five loads; the translation is on device addresses (`PhysicalStorageBuffer64`), no `float4` it reads is
a null constant, its six reads are loads at device addresses; the reflection names the table. With the change
switched off (`METAL2VULKAN_ALLOW_PLACEHOLDER_READS=1`) three of the four tests fail. On the card the same kernel
is the test `gaps.row_bytes_product` (16 x 11 times 11 x 8, checked against the CPU's product, exactly): it
passes, and fails with the change switched off; on Apple's device it passes.

*What refusing costs.* The translator's suite has 2,277 tests; three of them translated a function that read
through a placeholder and looked only at the module's shape. They are kept, made with the refusal off, each with
a note; the suite passes (2,276, one ignored as before). On the card nothing that translated before is refused:
the driver's own parts and the 481 cases of Apple's frameworks give what they gave, but for the cases above.

### The test program

`tools/arcxe-metal.m` uses the public Metal interface, and IOKit only to compare a registry ID. Its first parts:

- **devices**: `MTLCopyAllDevices` lists a device whose name says Arc; its registry ID is the accelerator
  service's; what it says about itself; what `MTLCreateSystemDefaultDevice` gives.
- **resources**: a command queue; a shared buffer that reads as zeroes; a buffer made of bytes; a 256 x 256 RGBA8
  texture; 64 x 64 pixels written into it from memory and read back; an empty command buffer.
- **clear**: a render pass that only clears, copied into a buffer: every pixel the clear colour, exactly.
- **triangle**: the library from Metal source, the two functions, a pipeline state with a vertex descriptor, a
  triangle with a colour at each corner, read back by a blit into a buffer and again by `getBytes`. The picture
  is the one of `tools/arcxe-vk.c`, corner for corner, and is checked the same way: 8192 pixels covered, 8 allowed
  on the wrong side of an edge, 2 of 255 per channel inside, the clear colour exact, another clear colour each
  frame.

`--frames n`, `--loop n` and `--die-mid` are as in `arcxe-vk`. `--bundle <dir>` is for development and is not
Metal's way: it loads a bundle directly and asks its class for a device, without the service and without Metal's
loader.

**How a test is known to be right about Metal.** The same program runs on a Mac's own Metal device
(`arcxe-metal --ref`, built for that Mac by `build/build_metal_tests.sh`), and a check that fails there is a
wrong check. The first to be found wrong was one of the above: "resources" wrote and read a private texture from
the CPU, which Metal does not allow, and Apple's device ends the process there. The texture is managed now, and a
`synchronizeResource:` precedes the `getBytes`; the checks and their number are as they were. Every part computes
what it expects on the CPU (which pixels a triangle covers, what a blend gives, what a kernel must write), exactly
where Metal defines the result exactly and with a stated tolerance where it does not, and records what it read
back (`--record <file>`). `tests/metal/compare.py` compares the records of two machines value for value: bytes
that Metal defines must be equal, the others may each be their tolerance away from what the test computed.

The parts that came with the rest of Metal are files of their own in `tools/metal/` (`amt.h` says what they
share):

| Part | What | Tests, checks on the A750 |
|---|---|---|
| bind | buffers as arguments in both stages (other data at the same index), offsets, bytes with the call, a vertex function without a descriptor (`vertex_id`, `instance_id` with a first vertex and a first instance), six attributes of five formats from four buffers (slot 30 among them, a step per instance with a rate of 2, a constant step), indexed draws with 16 and 32-bit indices, an offset and a base vertex, draws from a buffer of arguments, a fragment function with 31 buffers, two pipeline states taken in turn | 7 tests, 39 checks, every picture exact |
| texture | sampling and reading 2D, array, cube and 3D textures; every filter, mip filter and address mode; LOD clamps, bias, anisotropy; compare functions; `constexpr` samplers; mipmaps given and generated; 59 pixel formats (58 on the M4, which has no Depth24Unorm_Stencil8) uploaded, read back, sampled and, where the format can be a target, rendered to; views; textures in a vertex function; anisotropy with nearest filters (a round footprint reads texels); a cube map on a sphere's rim with and without anisotropy (noted, nothing checked of the filter) | 33 tests and 59 formats, 777 checks (764 on the M4) |
| raster | every depth compare function, depth writes, clears, interpolated depth, depth from a fragment function; every stencil operation and compare function, masks, front and back; every blend factor and operation into RGBA8 and RGBA16Float, second-source blending, blending into sRGB, write masks; culling and winding; fill mode; viewports and scissors; 2, 4 and 8 colour attachments; multisampling with 2, 4 and 8 samples, resolve, sample masks, alpha to coverage; points, lines, strips; depth bias and clip mode; load and store actions; targets that are a level, a slice, a cube face, a depth plane | 51 tests, 335 checks |
| compute | pipeline states; six shapes of threadgroups with all seven built-in positions; eight grids that are not multiples of the group; the number of groups from a buffer; buffers with offsets, structs of mixed members; textures read, sampled, written (six formats), read-written (18 formats), arrays and 3D by slice, one level into the next; two dispatches in a pass, compute with render, compute with blit; atomic additions from 1024 x 1024 threads, none lost; integer and float arithmetic by value; threadgroup memory | 19 tests, 402 checks |
| blit | the copies of the table above, 21 formats between buffer and texture, BC blocks, depth and stencil parts; CPU reads and writes of every kind of region; managed and private buffers, a buffer on the program's own pages; command buffer status, handlers, order, threads; a source that does not compile | 71 tests, 471 checks |
| gaps | what was a limit or had never run: samplers with coordinates in pixels (in a fragment function, in a kernel, two states taken in turn); a dispatch whose numbers a kernel wrote earlier in the command buffer; a completed handler that waits for a later command buffer (the card only); 1D textures and arrays of them, cube arrays, swizzle in a descriptor and in a view; the resolve of depth (three filters) and of stencil; alpha to one; a library from the bytes of a `.metallib` and from the file (made by Apple's compiler on macOS 26, checked in as `tools/metal/amt_metallib.h` with its source); BGR10A2, BC4 and BC5 snorm, BC6H both ways; the stencil of the sample the depth resolve chose; a kernel that walks matrices by the bytes of a row through `float4` pointers around two loops, which the translator must build on device addresses; the threads of a SIMD group handing values to each other across a `simdgroup_barrier`; a new texture is zeroes, also in a heap where the last one lay (the card only) | 17 tests and 5 formats, 168 checks (145 on the M4) |
| every | what every Metal device has: function constants (what a function says of them; functions specialized by index, by name and through a function descriptor, in a fragment function and in a kernel); what a render and a compute pipeline state say of their arguments (names, kinds, indices, whether used, the layout of a buffer's struct, a texture's kind, threadgroup memory; the description is recorded and compared with Apple's device's); store actions given late (store, resolve, store and resolve, don't care, for colour and depth); what Common1 names of the language (16-bit coordinates, bit insertion, extraction and reversal, `uniform<T>`, a SIMD barrier); a blit between multisampled textures; visibility results, boolean and counting; heaps, automatic and placement (sizes and alignments, buffers and textures of a heap, what is used and left); sample positions the program gives; a texture on a buffer's memory; a texture on an IOSurface (sampled after the CPU wrote the surface, drawn into, and a second texture on the same surface that reads what the first was drawn into in the same command buffer); an array of textures as one argument, read and written; the "vertexBuffer.n" entries of a render pipeline's reflection; `get_num_samples()` in a fragment function, for 1, 2, 4 and 8 samples; a kernel's stage input (a struct per thread from three buffers: a stride with padding, bytes as a float4, an offset where a buffer is bound, one buffer the same for every thread); a texture made without a usage | 15 tests, 157 checks (155 on the M4) |
| argbuf | argument buffers ([above](#argument-buffers)): where an encoder puts each member and what it writes there; fragment and vertex functions and a kernel with one; the numbers written without an encoder; every kind of texture, arrays of textures and of samplers, a member that names nothing, textures of a heap, bytes that arrive after the draw was encoded; and, for a device of tier 2 or with `--unannounced`, an argument buffer behind a pointer in another, arrays of them picked per fragment (16, and 1000 textures), written textures | 14 tests, 123 checks |
| caps | what the device says of itself, each used to the full | 7 tests, 86 checks |
| lost | a kernel that never ends (never run on a device of Apple's: it would hang that Mac's GPU; what it checks is what `MTLCommandBuffer.h` says in words) | 34 checks |
| frameworks | Apple's frameworks, handed the device: Core Image (a colour inverted, a picture over another, a Gaussian blur of a checkerboard), MetalKit (`MTKTextureLoader` from a CGImage and from a PNG with mipmaps, an `MTKMesh` box drawn), Metal Performance Shaders (`MPSSupportsMTLDevice`, a Gaussian blur, a 3 x 3 convolution), SpriteKit (`SKRenderer`, two sprites), SceneKit (`SCNRenderer`, a box). Each picture is recorded; what can be computed is checked as well; and what the framework asked the driver for and did not get is listed by method | 5 tests, 39 checks |
| broad | Apple's frameworks, asked for what they have ([above](#apples-frameworks-broadly)): groups `ci`, `mps`, `scenekit`, `spritekit`; nothing is computed here, every case records what it read back for the comparison with Apple's device (`--sub <group>` a group, `--sub <group>.<text>` the cases whose name contains the text) | 481 cases on the card |
| layer | a `CAMetalLayer` on the device, **without a window** ([below](#how-a-layer-gets-its-drawables)): a drawable, its texture and surface, a triangle, `presentDrawable:` with the handlers and what they say; 60 frames; the five pixel formats a layer takes on a Mac; a layer that is not framebuffer only (its texture read by a blit and by a later pass of the same command buffer); sizes whose rows the surface pads, and a size changed between frames; drawables taken three at a time; a colour space on the layer; presenting by hand, at a time, after a minimum duration, and never; and the scene of `--window`, 90 frames, each surface checked as the window's are. Every frame is read back from the drawable's IOSurface itself, not through Metal | 10 tests, 244 checks (243 on the M4, where a framebuffer-only layer's surface is in a layout only the GPU reads) |
| compositor | Core Animation's renderer (`CARenderer`) on a texture of the device, drawing layer trees of the kind a desktop has at 2560 x 1440, timed, each compared with Apple's device ([section 9](#the-compositors-part-played-by-the-test-program)) | 24 cases, 142 checks |
| `--window` | not a part that runs unseen: a window of the program's own on the screen, drawn by the device ([below](#a-window-on-the-screen)): `--view layer`, `mtkview`, `skview`, `scnview`; `--script resize,move,cover,minimize`; `--seconds`; every presented surface read back and checked | 22 checks a run with a layer or an `MTKView`, 17 and 18 with the frameworks' views |

`--all` runs the first parts and then bind to caps (not `lost`, `frameworks`, `broad`, `layer` and `compositor`,
which are asked for by name); `--sub <text>` only the tests whose name contains the text; `--unannounced` also what a device does not
announce: what Metal announces only through a GPU family above the device's (threadgroups of unequal sizes) and
what tier 2 of argument buffers adds.

`tests/metal/run_metal.sh` runs the first parts in the ways of the next section, `tests/metal/run_parts.sh` the
others (the layer too, once more with its surfaces kept in step through the CPU, and four processes killed
while they present); both through Metal's own loader, with the driver's memory and the desktop looked at before and after.
`run_parts.sh <arcxe-metal> <arcxe-client> <arcxe-vk> [record file] [seconds] [debug bundle]` also runs the
frameworks (their record goes into `<record file>.frameworks`), the kernel that never ends beside a process that
draws, and, given a bundle built with Mesa's assertions, every part, the frameworks and the lost device once
more through the development path with that bundle.

`tests/metal/run_broad.sh <arcxe-metal> <arcxe-client> <record base> [groups] [seconds]` runs the part `broad` on
the card, a group at a time, the service published only while a group runs; a case that ends the process is
found by the name printed before it and the group is run again without it. Its records
(`<record base>.<group>`) and those of `arcxe-metal --ref --only broad --sub <group> --record ...` on a Mac go to
`tests/metal/compare_broad.py <reference base> <card base> [--software <reference> <card>] [--known <text>]`,
which prints per framework how many cases both machines ran, how many agree, and each that does not.

`tests/metal/run_compositor.sh <arcxe-metal> <arcxe-client> <record> [seconds] [debug bundle]` runs the part
`compositor` on the card through Metal's loader, looks at WindowServer's process ID every second while the
service is there (and ends the part and takes the service away if it changes), prints each case's time, and
runs the part once more with a bundle that has Mesa's assertions on. Its record (365 MB: 24 pictures of
2560 x 1440) and that of `arcxe-metal-ref --ref --only compositor --record ...` go to
`tests/metal/compare_compositor.py <reference record> <card record> [--known <text>]`, which says per case
whether the two pictures are equal, within the case's tolerance or apart, by how much, and where in the picture.

### On the card

All on the A750, macOS 26.6.1, ArcXe 0.9.0 at level 8, in one boot (one reboot, into 0.9.0, up at the first
attempt after 50 s, no new panic report). The kext first: levels 1 to 8 pass on 0.9.0, as do `arcxe-client` (56
checks), `arcxe-client --anv` (72) and `arcxe-vk` (126, as root and as an ordinary user); without `metal=1` the
sysctl answers "Operation not permitted" and nothing is published.

- **The service alone, 20 s, no bundle on the disk.** It was in the registry under `ArcXe`, and the kext's timer
  took it away 20.002 s later. WindowServer, Dock, Finder, loginwindow, SystemUIServer and ControlCenter kept
  their process IDs, no crash report appeared, and WindowServer logged nothing about it.
- **With the bundle installed.** WindowServer and Finder each tried to load it the moment the service was
  published, and macOS refused both: "Library Validation failed: Rejecting
  '/Library/GPUBundles/ArcXeMTLDriver.bundle/Contents/MacOS/ArcXeMTLDriver' (Team ID: none, platform: no) for
  process 'WindowServer(202)'". Metal then finds no class and passes the service over. Both went on as before.
  So on this machine, as it was configured then (no AMFI boot argument; AMFIPass is loaded and does not change
  this), the bundle did not get into WindowServer at all, and the rule that refuses WindowServer in the bundle's
  own binary had run in the host tests only. A sandboxed process of the system's (`talagentd`) was seen being
  denied the bundle's files by its sandbox. No security setting was changed for anything in this section. (On
  2026-11-16 the machine's owner changed its boot arguments; what WindowServer and the others do with the
  bundle since is in [section 9](#the-bundle-inside-apples-processes).)
- **Three things failed on the way**, each in a layer that could be named. A device class whose
  `initWithAcceleratorPort:` returned nil crashed the process in `-[_MTLDevice dealloc]` (Metal's base class;
  found with a probe class before the driver existed, and the reason for the small object above). The test
  program's own development path released an object twice (the test program). And the first device that went
  through Metal's loader was refused by Metal itself: "failed assertion [newDevice
  conformsToProtocol:@protocol(MTLDeviceSPI)] ... in MTLAddDevice" (Metal's loader; the device now says it
  conforms).
- **Devices** (step 3 of the stage). As an ordinary user, with the program's name on the list and no environment
  variable: `MTLCopyAllDevices` lists one device, "Intel(R) Arc(tm) A750 Graphics (DG2)", with the service's
  registry ID; `MTLCreateSystemDefaultDevice` returns the same. Not low power, not removable, no unified memory,
  headless, working set 8128 MiB, largest buffer 1024 MiB.
- **The triangle** (step 4) **was right the first time it ran**: 8192 of 8192 pixels covered, none on the wrong
  side, the clear colour exact, every pixel inside exactly the blend of its corners (worst difference 0 of 255),
  and `getBytes` returned the same 262,144 bytes as the blit. 33 checks, 0 failed. The library took 410 ms the
  first time (Apple's compiler service starting, the system's LLVM and the translator loading), the pipeline
  state 3.5 ms, a frame (clear, draw, copy out) 0.41 ms from commit to completed.

  ![The triangle as Metal drew it on the A750: red, green and blue corners on the clear colour, 256 x 256](first-metal-triangle-a750.png)

- **Repeated, and with processes that exit in the middle** (step 5; `tests/metal/run_metal.sh`):
  as an ordinary user and as root (33 checks each); 1000 frames on one device (4,030 checks, 2.9 s); 20
  sequences in one process (660); 20 processes in a row, each with a device of its own; five processes at once,
  four sequences of 50 frames each (920 checks each); 16 processes that exited right after committing a frame,
  without waiting and without giving anything back, and 8 more beside a process that drew 3000 frames (12,030
  checks); and 20,000 frames on a device whose service was taken away after 3 s (80,030 checks, 42 s), after
  which a new process was listed no device. 102,109 checks in a run, none failed; the run was made twice, the
  second time on the final build. Afterwards the driver had in use what it had before (0 KiB of system memory,
  35,008 KiB of video memory), `arcxe-client` (56), `arcxe-client --anv` (72) and `arcxe-vk` (126) passed, the
  six desktop processes were the same processes as before, and there was no new crash, hang or panic report.
- **With Mesa's assertions on** (a second bundle with the debug build of section 6, through the development
  path): the whole sequence, and 500 frames three times over: 6,115 checks, 0 failed, no assertion.
- **Who gets a device.** A copy of the program under a name that is not on the list is listed no device; with
  `ARCXE_METAL=1` it passes all 33 checks; the listed program with `ARCXE_METAL=0` is listed none. A bundle that
  belongs to a user is refused in a process of root's.

**The rest of Metal** (the same boot, the same kext; no kext change, no install of a kext and no reboot):

- **The earlier checks on the driver as rewritten**: the triangle now goes through the new binding, layout and
  dynamic-state code, and `tests/metal/run_metal.sh`, the script as it was, passed on the final build: the same
  102,109 checks, none failed, memory in use as before, the six desktop processes the same, no new report.
- **bind**: all 39 checks, every picture equal to the last byte to what Apple's M4 drew.
- **Every part, through Metal's own loader, as an ordinary user** (`tests/metal/run_parts.sh`, ALL PASSED):
  2,112 checks in one run of all parts, of which 3 fail, the two limits below; every part five times in one
  process (10,560 checks); three processes at once, every part twice each (12,672); the kernel that never ends
  (34); and every part again in a new process after it (2,112). 27,490 checks in the run, the 39 that fail all
  of the two limits. Afterwards the driver had in use what it had before (0 KiB, 35,008 KiB), `arcxe-client`
  (56), `arcxe-client --anv` (72) and `arcxe-vk` (126) passed, WindowServer and the five others were the same
  processes, and there was no new crash, hang or panic report. The service was published four times, for
  as long as the runs of a group took: under a minute in all.
- **Against Apple's device.** The same program on an Apple M4 (macOS 27.0.1, `--ref`): 2,070 checks, none
  failed, also under Metal's validation layer. The two records compared: 716 results that both machines have,
  11,980,969 values. 664 results are equal byte for byte, among them 599 of the 600 that Metal defines exactly;
  51 are within their tolerance; none fails. The one exact result that differs is the second limit below. 16
  results exist only on the card (Depth24Unorm_Stencil8 and 8 samples, which the M4 has not), one only on the
  M4 (the first limit).
- **The two limits** of that run (both gone since, see below): a sampler state with `normalizedCoordinates = NO`
  was not made (1 check), and after a dispatch whose number of groups the card itself wrote into the indirect
  buffer, a kernel's `threads_per_grid` and `threadgroups_per_grid` were those of the buffer as it was when the
  dispatch was recorded (2 checks; the dispatch itself ran the right threads).
- **What failed on the way, and whose it was.** The translator: the struct defect above (fixed there). The
  driver: a shader's own sampler with coordinates in pixels was refused (the translator does that sampling with
  fetches; the sampler only has to be bound), threadgroup memory was not there, and a whole-texture copy between
  textures of different sizes did not lay the levels on each other as Metal says. The tests: the sRGB tolerance
  (Apple's GPU is ten times closer to the curve than the card; Metal defines neither), the joint of a line strip
  (above), and a kernel meant never to end that ended at once, because Mesa drops a loop that has no effect,
  never-ending or not; it counts now, as `tools/arcxe-vk`'s does. Mesa and the kext: nothing.
- **A lost device.** The kernel's command buffer ended 5.0 s after its commit (5,012 and 5,022 ms in two runs)
  with status Error and
  `MTLCommandBufferErrorTimeout` ("the command buffer did not finish (waiting for the card): the card's driver
  took its context away, as it does with a job that does not end; the device is lost to this process"); its
  completed handler was called once. The kext's log has the two lines of section 7 (the timer taking the context,
  the GuC resetting the engine). A command buffer committed behind it, before it ended, and one committed
  afterwards both ended with `MTLCommandBufferErrorAccessRevoked`, the second at once; the queue still handed
  out command buffers, a buffer's contents could still be read, a new texture was refused. The process ended
  normally, the driver had its memory back, and the next process drew as before.
- **Times.** All parts once: 4.0 s for 2,112 checks and 89 shaders (bind 0.09 s, texture 1.06 s, raster 0.47 s,
  compute 0.84 s, blit 0.49 s, caps 0.19 s). Nothing here was made to be fast, and nothing was measured against
  another driver.

**What every Metal device has, and the first programs the project did not write** (the same boot and the same
kext still: no kext change, no reboot, no security setting touched; the bundle in `/Library/GPUBundles` was
replaced by the new build with `package/install_metal.sh`, and nothing else was installed or downloaded):

- **The limits are gone.** Samplers with coordinates in pixels and the dispatch whose numbers the card wrote
  pass on both machines, and `KNOWN` in `tests/metal/run_parts.sh` is empty. The third thing the earlier notes
  called a defect, a completed handler that waits for a later command buffer of its queue, returns on the card;
  on the M4 the same program waits for ever, so it was no difference from Apple's device in the first place, and
  its test runs on the card only.
- **What was written and had never run** (1D textures, cube arrays, swizzle, the resolve of depth and stencil,
  alpha to one, a library from a `.metallib`, BGR10A2, BC4 and BC5 snorm, BC6H) ran on both machines and passes.
- **Every part, through Metal's own loader, as an ordinary user** (`tests/metal/run_parts.sh` with a record, 60 s
  and the debug bundle; ALL PASSED on the final build): all parts once, 2,382 checks, none failed and none known
  to (bind 39, texture 749, raster 335, compute 402, blit 471, gaps 132, every 135, caps 86, and the 33 of the
  first parts); every part five times in one process (11,910); three processes at once, every part twice each
  (4,764 each); the kernel that never ends (34); every part again in a new process after it (2,382). Then
  `tests/metal/run_metal.sh`, the script of the triangle stage as it was: ALL PASSED. After each script the
  driver had in use what it had before (0 KiB of system memory, 35,008 KiB of video memory), `arcxe-client`
  (56), `arcxe-client --anv` (72) and `arcxe-vk` (126) passed, WindowServer (process 202 through the whole
  stage) and the five others were the same processes, and there was no new crash, hang or panic report. The
  service was published for as long as each group of runs took and taken away after it.
- **Against Apple's device.** The same program on an Apple M4 (macOS 27.0.1, `--ref`): 2,332 checks, none
  failed, also under Metal's validation layer. The two records compared (`tests/metal/compare.py`): 784 results
  that both machines have, 12,006,093 values. 730 results are equal byte for byte, among them all 641 that Metal
  defines exactly; 54 are within their tolerance; none fails, and none is listed as a known difference. 16
  results exist only on the card (Depth24Unorm_Stencil8 and 8 samples, which the M4 has not).
- **Apple's frameworks** (part `frameworks`, through Metal's loader, the process still `arcxe-metal`; nothing of
  it needed a window, the login session or WindowServer): 39 checks, none failed; on the M4 31 (the card's run
  has the checks of the device and of what was asked for besides). All five took the device, and in the final
  build none asked the driver for a method it has not. The two machines' records: 11 pictures, 108,548 values, 8
  equal byte for byte, 3 within their tolerance (the largest difference 1 of 255).

  | Framework | Took the device | What it drew on the A750 | What it asked for that was missing, on the way |
  |---|---|---|---|
  | Core Image (`CIContext contextWithMTLDevice:`) | yes | a colour inverted, one picture over another, a Gaussian blur of a checkerboard, each into a texture: all three byte for byte what the M4 drew | `newLibraryWithStitchedDescriptor:error:` (it builds its kernels as stitched libraries; `_MTLDevice` has it, the driver had answered nil on purpose), `newTextureWithDescriptor:iosurface:plane:` (its intermediate pictures are IOSurfaces), `-[MTLTexture isDrawable]`, `-[MTLCommandQueue setGPUPriority:]` and `setBackgroundGPUPriority:`, the device's `sharedMemorySize` and `dedicatedMemorySize` |
  | MetalKit | yes | `MTKTextureLoader`: a texture from a CGImage and one from the bytes of a PNG with its mipmaps made (levels 0 exact, the smallest level 1 of 255 from the M4's); `MTKMesh`: a box of Model I/O in the device's buffers, drawn, equal to the M4's | nothing by method; the test's depth texture with the usage "shader write" was refused, which Apple's device takes (the usage is accepted now and means nothing for a depth format) |
  | Metal Performance Shaders | yes: `MPSSupportsMTLDevice` answers yes | `MPSImageGaussianBlur` and a 3 x 3 `MPSImageConvolution`: within 1 of 255 of the convolution computed on the CPU and of the M4's | `protectionOptions` of textures and heaps, `-[MTLCommandBuffer userDictionary]`, `globalTraceObjectID`; before they were answered it ended the process ("source may not be nil") |
  | SpriteKit (`SKRenderer`) | yes | a scene of two coloured sprites into a texture: byte for byte the M4's | nothing |
  | SceneKit (`SCNRenderer`) | yes | a box with a constant material, a camera, a depth attachment: byte for byte the M4's | nothing by method; it decides by the device's private yes-or-no properties ([above](#what-the-device-says-of-itself)) |

  Every one of those failures was in the driver (a method or a property that was not there); the frameworks'
  own shaders, which the project did not write, all went through the translator, and nothing failed in Mesa or
  in the kext. One thing is not explained: **SceneKit's picture depends on how the device came into being.**
  Through Metal's loader it is the M4's. With the bundle loaded by hand (the development path, where Metal lists
  no device and the process has no default device) the box's colour arrives as given, sRGB 0.5 as 128, where the
  M4 and the loader's run have it converted to linear, 55. Which question of SceneKit's is answered differently
  there was not found; the development path is not how a program gets the device.
- **With Mesa's assertions on** (the debug bundle, through the development path): every part (2,380 checks),
  the frameworks (37), the kernel that never ends beside a process that draws (32, and 7,140 in the process that
  drew): none failed, and no assertion of Mesa's.
- **The lost device beside a process that draws, through Metal.** While another process ran every part over and
  over, the kernel that never ends lost its device after about 650 ms, not after five seconds: when another
  context waits for the engine, the card's firmware resets the engine under a job that does not make way
  (640 ms, as `arcxe-client` showed with two connections), before the kext's timer looks. What the program sees is the same: status Error,
  `MTLCommandBufferErrorTimeout`, then `MTLCommandBufferErrorAccessRevoked` for what follows. The process that
  drew meanwhile passed every part four times (9,528 checks, none failed) and noticed nothing. (The test's
  first version expected the five seconds and failed on this: the expectation was wrong, not the driver.)
- **What failed on the way, and whose it was.** The translator: the missing `NonUniform` (made up for in the
  driver), arrays of samplers and argument buffers ([above](#what-else-the-translator-showed); not there).
  Metal's base class: `supportsPlacementSparse` ends the process on a device that is not Apple's, and its
  `minConstantBufferAlignmentBytes` of 32 made a buffer argument's alignment 32 where Apple's device says 16
  (both answered by the driver now). The driver: what the frameworks asked for (the table), a depth texture with
  the usage "shader write" refused, and the two limits. The tests: the handler that waits (Apple's device never
  returns), a late store action that Metal's validation does not allow, targets made without the usage they were
  used with, and the five seconds of the lost device. Mesa and the kext: nothing.
- **Times.** All parts once: 4.1 s for 2,382 checks; the frameworks 1.2 s.

**With argument buffers and the family (the final build of this stage).** The kext was not changed (ArcXe 0.9.0,
no install, no reboot); the bundle in `/Library/GPUBundles` was replaced by the new build. All through Metal's
loader, as an ordinary user, the service published only while a group ran:

- `tests/metal/run_parts.sh`: ALL PASSED. Every part once: 2,527 checks, none failed (`argbuf` 123, `every`
  157), the device answering "Common1 yes" and no to every other family; the frameworks: 39; five times in one
  process: 12,635; three processes at once, twice each: 5,054 each; the kernel that never ends: 34, and every
  part again in a new process after it: 2,527; the lost device beside a process that drew every part four times
  (10,108 checks in that process); with Mesa's assertions on (the debug bundle, the development path): every
  part 2,525, the frameworks 37, the lost device 32 beside 7,575: no assertion of Mesa's.
  `tests/metal/run_metal.sh`: ALL PASSED (1000 frames, 20 sequences, 20 processes in a row, five at once,
  processes that exit in the middle, 20,000 frames on a device whose service was taken away: 80,030 checks).
  After each script the driver had in use what it had before (0 KiB of system memory, 35,008 KiB of video
  memory), `arcxe-client` (56), `arcxe-client --anv` (72) and `arcxe-vk` (126) passed, WindowServer (process 202
  through the whole stage) and the five others were the same processes, and there was no new crash, hang or
  panic report of a system process. (One diagnostic of a system process is new in the stage and is not the
  card's: Spotlight's `mds_stores` passed its daily budget of disk writes, 2.1 GB since the boot, indexing what
  was copied to the checkout; "action taken: none".) The host tests: 99,564 checks on the Mac, 99,800 on the
  test PC with the real firmware, none failed.
- Against Apple's device (the M4, `--ref`: 2,475 checks, none failed): 811 results that both machines have,
  12,017,258 values; 756 equal byte for byte, among them all 654 that Metal defines exactly; 55 within their
  tolerance; none fails. 17 exist only on the card (Depth24Unorm_Stencil8 and 8 samples). The frameworks' 11
  pictures: 8 equal, 3 within their tolerance.
- `tests/metal/run_broad.sh`: the 479 cases of [Apple's frameworks, broadly](#apples-frameworks-broadly), 66 s
  for the four groups (Core Image 17 s, Metal Performance Shaders 42 s, SceneKit 5 s, SpriteKit 2 s), every case
  with a result; the same again with the family not claimed, and Core Image's group once more with its software
  renderer.
- What failed on the way, by layer: the translator seven times (four with argument buffers, three with the
  frameworks: [above](#more-defects-in-the-translator)); the driver three times with the frameworks (a kernel's
  stage input, the usage of a texture made without one, two textures on one surface) and in the first runs of
  `argbuf` (members of the function's own set read when the draw was encoded); the tests wherever Apple's
  device showed them wrong (listed with the frameworks). Mesa and the kext: nothing. On the way two processes
  of the test program ended (SceneKit, dividing by the thread width of a compute pipeline state that was nil)
  and left their reports; no other process did.

**With drawables and what stage 15 left (stage 16, the final build).** The kext was not changed (ArcXe 0.9.0,
no install, no reboot); the bundle in `/Library/GPUBundles` was replaced by the new build. Without a window
everything went through Metal's loader as an ordinary user over SSH, the service published only while a group
ran; the windows are in [their own subsection](#a-window-on-the-screen).

- `tests/metal/run_parts.sh`: ALL PASSED. Every part once: 2,591 checks, none failed (`texture` 777, `gaps`
  168); the frameworks: 39; the layer without a window: 252 (the part's 244 and the eight the program makes
  of the device in every process), the same with the surfaces kept in step through the CPU, and once more
  after them; four processes killed while they presented frames of 1280 x 720 and
  2560 x 1440; five times in one process: 12,955; three processes at once, twice each: 5,182 each; the kernel
  that never ends: 34, and every part again in a new process after it: 2,591; the lost device beside a process
  that drew every part four times (10,364 checks in that process); with Mesa's assertions on: every part 2,589,
  the frameworks 37, the layer 250, the lost device 32 beside 7,767: no assertion of Mesa's.
  `tests/metal/run_metal.sh`: ALL PASSED, as before (80,030 checks in its longest run). After each script the
  driver had in use what it had before (0 KiB of system memory, 35,008 KiB of video memory), `arcxe-client`
  (56), `arcxe-client --anv` (72) and `arcxe-vk` (126) passed, WindowServer (process 202 through the whole
  stage, the windows included) and the five others were the same processes, and there was no new crash, hang
  or panic report, of a system process or of the test program. The host tests: 99,924 checks on the Mac,
  100,160 on the test PC with the real firmware, none failed.
- Against Apple's device (the M4, `--ref`: 2,522 checks, the frameworks 32, the layer's part 243, none failed): 822
  results that both machines have, 12,150,250 values; 767 equal byte for byte, among them all 661 that Metal
  defines exactly; 55 within their tolerance; none fails. 17 exist only on the card, as before. The frameworks'
  11 pictures: 8 equal, 3 within their tolerance. The layer's surfaces, read from the IOSurfaces after
  presenting: 13 on both machines, 11 equal byte for byte, 2 within their tolerance; one more only on the card
  (the surface of a layer left as it is made, framebuffer-only, which on the M4 is in a layout the CPU cannot
  read).
- `tests/metal/run_broad.sh`: the 481 cases of [Apple's frameworks, broadly](#apples-frameworks-broadly), 81 s
  for the four groups (Core Image 17 s, Metal Performance Shaders 57 s, SceneKit 5 s, SpriteKit 2 s), every case
  with a result: Core Image 239 of 244 agree, Metal Performance Shaders 123 of 123, SceneKit 70 of 72,
  SpriteKit 41 of 42 and the one that is known.
- What failed on the way, by layer. The translator once: the zero behind a pointer it could not follow
  ([above](#more-defects-in-the-translator)). The driver: anisotropy handed to the card with nearest filters;
  a new texture of a heap that was not zeroes; a kernel with a barrier among a SIMD group's threads compiled
  for groups of 8; and, with the windows, scheduled handlers called before the frame was in the surface, which
  SceneKit's view presents from ([a window on the screen](#a-window-on-the-screen)). Mesa and the kext:
  nothing (that a subgroup's barrier makes no thread wait, and that the compiler chooses the width, is what
  Vulkan lets a driver do: it is this driver that has to ask for the width Metal promises). The tests: wherever
  Apple's device showed them wrong (nearest filters with anisotropy where the footprint is long, a
  framebuffer-only surface's layout, how many surfaces a layer uses, the time of a presented handler without
  a window), and the window script's own bookkeeping (its rule for the driver's memory, the reading of the
  frame log).

**With a memory barrier inside a pass (stage 17, the final build).** The kext was not changed (ArcXe 0.9.0, no
install, no reboot); the bundle in `/Library/GPUBundles` was replaced by the new build. Everything over SSH
through Metal's loader as an ordinary user, the service published only while a group ran, no window, nothing
in the login session.

- `tests/metal/run_compositor.sh`: ALL PASSED: 150 checks, none failed (the part's 142 and the eight of the
  device), in 46 s of which 25 are waited so that the frames are timed with Core Animation's shaders ready;
  with Mesa's assertions on 148, no assertion. The pictures and the times are in
  [section 9](#the-compositors-part-played-by-the-test-program).
- `tests/metal/run_parts.sh`: ALL PASSED. Every part once: 2,603 checks, none failed (twelve more than before:
  `gaps.target_read`, twice); the frameworks 39; the layer 252, three ways; four processes killed while they
  presented; five times in one process 13,015; three processes at once 5,206 each; the kernel that never ends
  34, every part again after it 2,603, and beside a process that drew every part four times (10,412 checks);
  with Mesa's assertions on 2,601, 37, 250, and 32 beside 7,803: no assertion. `tests/metal/run_metal.sh`: ALL
  PASSED. After each script the driver had in use what it had before (0 KiB of system memory, 35,008 KiB of
  video memory), `arcxe-client` (56), `arcxe-client --anv` (72) and `arcxe-vk` (126) passed, WindowServer
  (process 202, as since the boot of 2026-11-15) and the five others were the same processes, and there was no
  new crash, hang or panic report. The host tests: 99,924 checks on the Mac, 100,160 on the test PC, none
  failed.
- Against Apple's device (the M4, `--ref`: 2,528 checks, the frameworks 32, the layer 244, the compositor 143,
  none failed): 822 results on both machines, 767 equal byte for byte (all 661 that Metal defines exactly), 55
  within their tolerance, none failed; 19 only on the card (the two of `gaps.target_read` are new: an Apple GPU
  has no barrier for render targets). The frameworks' pictures 8 equal and 3 within; the layer's surfaces 11
  and 2. `tests/metal/run_broad.sh`: as before, Core Image 239 of 244, Metal Performance Shaders 123 of 123,
  SceneKit 70 of 72, SpriteKit 41 and the one that is known. The compositor: 24 cases, 3 equal, 20 within their
  tolerance, 1 known to differ, none failed.
- What failed on the way, by layer. The driver: a pass that reads its own target after a memory barrier, under
  both of the barrier's names (blocks of old contents wherever Core Animation clips to round corners, blends
  with a mode or fills a backdrop). The translator, Mesa and the kext: nothing. The tests: three, each found
  on Apple's device ([section 9](#the-compositors-part-played-by-the-test-program)).

### How a layer gets its drawables

A window's Metal content is a `CAMetalLayer`. What the layer asks of a device, how a drawable's texture is made
and on what memory, and what presenting does was read from QuartzCore and Metal of macOS 26.6.1 (25G76, x86_64)
on the A750 machine before anything was built: lldb as root over a small program that makes a layer
(`image lookup -r -s` for the names, `disassemble -n` for each function; the functions are named here so that the
reading can be repeated), and then a first run of a layer on Apple's device and on the card. Nothing was taken
from the reference's plugin.

- **A drawable is QuartzCore's object, not the device's.** `CAMetalDrawable` is a class of QuartzCore with some
  sixty methods (`texture`, `present`, `presentAtTime:`, `presentAfterMinimumDuration:`, `addPresentedHandler:`,
  `presentedTime`, `drawableID`, and the private ones of the protocol `MTLDrawableSPI`). A device supplies no
  drawable class.
- **The surface is made by QuartzCore.** `-[CAMetalLayer nextDrawable]` takes the layer's lock and calls
  `CAMetalLayerPrivateNextDrawableLocked`, which collects what the layer's image queue has given back
  (`CAImageQueueCollect_`) and calls `get_unused_drawable`: a drawable of the layer's list whose surface nobody
  is using (`IOSurfaceIsInUse`), or, while the list is shorter than `maximumDrawableCount`, a new one. For a new
  one `CA::Render::create_iosurface_with_pixel_format` makes the IOSurface (named "CAMetalLayer Drawable"),
  `drawable_set_colorspace` and `IOSurfaceSetBulkAttachments2` attach the layer's colour space to it, and
  `register_drawable` registers it with the image queue (`CAImageQueueRegisterIOSurfaceBuffer`). When every
  drawable is out, the function waits on a semaphore: for a second, then nil, unless
  `allowsNextDrawableTimeout` is off.
- **The device is asked for one thing: a texture on that surface.** `allocate_drawable_texture(device, surface,
  width, height, pixel format, usage, framebufferOnly, label, resource index, residency set)` makes a
  `MTLTextureDescriptor` (`texture2DDescriptorWithPixelFormat:width:height:mipmapped:`), sets three things on it
  that are not public (`setIsDrawable:` YES, `setFramebufferOnly:`, `setForceResourceIndex:` with
  `setResourceIndex:`) and `setUsage:`, and calls the public **`newTextureWithDescriptor:iosurface:plane:`** with
  plane 0. The texture is given a label, and `-[CAMetalDrawable texture]` hands it out from then on.
- **What else the layer asks the device.** `layer_private_set_device`: `supportsFamily:` with 1006
  (`MTLGPUFamilyApple6`) and, on a yes, `newResidencySetWithDescriptor:error:`; `isLowPower` and `isRemovable`
  only on a machine with two GPUs that switches between them. `layer_private_check_pixel_format`:
  `supportsExtendedXR10Formats` for the extended-range formats. On the card the device was asked
  `supportsFamily:1006` and nothing it has not.
- **Presenting.** Metal's own command buffer (`-[_MTLCommandBuffer presentDrawable:]`; this driver's command
  buffer is not of that class) adds a scheduled handler that sends the drawable `present` unless the command
  buffer has an error, and `addPresentScheduledHandler:`; `presentDrawable:atTime:` and
  `presentDrawable:afterMinimumDuration:` send `presentAtTime:` and `presentAfterMinimumDuration:` the same way,
  and all three have a private form with a dictionary (`presentDrawable:options:`, `presentWithOptions:`).
  `-[CAMetalDrawable present]` calls `layer_private_present`, which ends in `layer_private_present_impl`:
  `CAImageQueueInsertImage_` puts the surface into the layer's image queue, the layer is marked for the next
  transaction (`CA::Layer::set_commit_needed`), and the presented handlers are told (`didPresentAtTime:`).
  The image queue is memory shared with the render server, which is WindowServer: it composites the surface that
  is current in the queue, and gives a surface back when it has taken a newer one.
- **How Apple's drivers keep the compositor from reading a frame that is not drawn yet.** `layer_private_present`
  looks for the drawable's `sharedEvent`: Apple's command buffers send the drawable `signalOnCommandQueue:`
  (`[[queue device] newSharedEvent]`, `signalEvent:value:`, and the event appended to the surface with
  `CA::SurfaceUtil::CASurfaceAppendSharedEvent`), and with one QuartzCore waits for the event before it inserts
  the surface (`notifyListener:atValue:block:`, "PresentOnFinish"). That is a GPU's event crossing to another
  process; this driver has no shared events.
- **WindowServer has no device of ours and needs none for this.** Nothing in the path above hands WindowServer a
  Metal object: it is given an IOSurface, by its ID, through the image queue. On the A750 machine it composites
  without a GPU driver, so it reads the surface's bytes with the CPU. A drawable is therefore shown if its
  surface's memory holds the frame when the surface is inserted, whoever drew it.

**The surface's memory.** Measured with a layer on the card (`arcxe-metal --only layer --sub probe -v`): the
surface is plain `BGRA` (or the layer's other format), one plane, its base on a page boundary, its size whole
pages, and **its rows padded to a multiple of 256 bytes**: 256 for a width of 1, 33 or 64, 512 for 100, 2,816 for
641, 10,240 for 2,560. On Apple's M4 the surface of a framebuffer-only layer is in a compressed format of the
GPU's (`&BGA`) that the CPU cannot read; with `framebufferOnly = NO` it is plain `BGRA` there too.

**What follows for this driver** (built as described here):

- *The texture.* `newTextureWithDescriptor:iosurface:plane:` is the door, and it was there. It now reads the
  descriptor's `framebufferOnly`, and the texture says so (`isFramebufferOnly`).
- *The memory: the surface's own pages are given to the card, as a buffer.* The texture keeps an image of its own
  on the card, which is what the card draws into at full speed (tiled, with its fast clears); and the surface's
  pages are handed to the card through the kext's user pointers (level 9), as a Vulkan buffer on memory of the
  process (`VK_EXT_external_memory_host`, the way `newBufferWithBytesNoCopy:` is made). A command buffer that
  writes the texture ends with one copy, recorded behind its last command and run by the card: the image into
  the surface's pages, with the surface's row length as the copy's row length. So the frame is in the surface
  when the command buffer completes, no byte of it went through the CPU, and nothing is done at completion.
  Not the other way that was open, an image whose memory is the surface: Vulkan lets the driver choose such an
  image's row length (Mesa's would be 4 bytes times the width, the surface's is the next multiple of 256), so
  it would hold only for widths that are multiples of 64, would need the image untiled, and every blended or
  overdrawn pixel would cross the bus to system memory. A copy's row length is free.
  Where the pages cannot be given (a surface whose base is not on a page boundary, a kext that refuses), the
  older way remains: the card copies into a buffer of its own and the CPU copies the rows into the locked surface.
- *Presenting waits for the frame.* `presentDrawable:` and its two forms send the drawable `present`,
  `presentAtTime:` or `presentAfterMinimumDuration:` when the command buffer has completed without an error:
  after the card has written the frame into the surface and before the program's completed handlers. Apple's
  device presents when the command buffer is scheduled and lets the compositor wait for a shared event; without
  that event, presenting at schedule time would hand WindowServer a surface the card is still writing.
  A command buffer that failed presents nothing, as with Apple's.
- *A program that presents by itself is made to present the frame.* A drawable may be presented without the
  command buffer's help: `[drawable present]` from a scheduled handler, or after `waitUntilScheduled`. SceneKit's
  view does the first (`-[SCNMTLRenderContext endFrameWaitingUntilCompleted:status:error:]` has two ways to
  end a frame, and the one a view in a window took adds a scheduled handler that presents). So for a command
  buffer that draws into a drawable's texture (the layer's descriptor marks it: `isDrawable`), the scheduled
  handlers are called, and `waitUntilScheduled` returns, when the card is done with it: after the frame is in
  the surface, before `presentDrawable:` is carried out and before the completed handlers. Its status says
  Scheduled when it is scheduled, as for any other. Without this SceneKit's frames were handed over as soon as
  they were committed.
- *Nothing of WindowServer changes.* It still has no device, loads no bundle, and composites as it did: it is
  handed surfaces by the process that owns the window.

### A window on the screen

`arcxe-metal --window` (`tools/metal/amt_window.m`) is the one part of the test program that shows something: a
window of its own, 640 x 480 points, whose content the device draws, and which closes itself after a time. It
has to run inside a login session, because a window needs WindowServer. On the A750 machine, whose user sits at
it, each run was agreed with them beforehand: what would appear, for how long, how it is started and how it is
taken away. From SSH it is started by `tests/metal/run_window.sh`: the driver is brought up, the service
published until the program has its device (two seconds), the program started in the console user's session
(`sudo launchctl asuser <uid> sudo -u <user> ...`, which gives it that session's bootstrap namespace and with it
WindowServer), and the service taken away; every second the script looks at WindowServer's process ID, and
would kill the program and take the service away at once if it changed. The program asks for no permission and
takes no picture of the screen.

**What is drawn**, by the device, so that a person sees at a glance that it is right: a dark blue ground, an
orange triangle that turns two degrees a frame, and along the top a line of text with the device's name, the
frame's number and the size (rendered by Core Text into a texture each frame, which a fragment function reads).

**What the evidence is.** What the runs themselves give is none of it someone's eyes or a picture of the
screen; the last entry is the one that is:

- *Every presented surface, read back.* When a frame's command buffer has completed, the program reads the
  drawable's IOSurface, which is what WindowServer is handed, and checks every pixel: the text's bitmap along
  the top, the triangle where its three corners put it for that frame's angle, the ground elsewhere (pixels
  within half a pixel of the triangle's edges may be either). The same check runs on the scene through a layer
  in no window (`layer.scene`), on both machines.
- *What the system says of the window*: on a screen, on the active space, its occlusion state "visible".
- *The presented handlers.* For a drawable that no display takes, QuartzCore calls the handler inside
  `present`. In a window nearly all were called afterwards, some 72 ms after the frame's command buffer
  completed in the layer's own view (two frames at the rate the window ran at; 21 and 55 ms in `MTKView`'s two
  runs): the compositor had taken the frame and given its surface back. On Apple's M4 the handlers also report the time the display showed the frame; on the A750
  machine, where WindowServer composites without a GPU driver, **every `presentedTime` was 0**. A program that
  paces itself by that time has nothing to go by there.
- *For `SKView` and `SCNView`*, where the framework holds the drawables: the driver's own record
  (`ARCXE_METAL_PRESENT_LOG`) of every frame the card wrote into a drawable's surface: how many, a sum over
  each surface's bytes (how many different pictures), the pixel in the middle (the orange of the scene's
  square), whether the card had the surface's pages, and who presented.
- *The owner's word, afterwards.* Asked after the runs (2026-11-15) whether they had seen the turning orange
  triangle in the window on that machine's screen, the machine's owner answered: "Yes, I saw it". That is the
  one piece of evidence that the compositor put the card's frames on the screen. Everything above it is what
  the card wrote into the surfaces WindowServer was handed, and what the system and the compositor said of
  them.

**On the A750's screen** (macOS 26.6.1, 2560 x 1440 at scale 1, ArcXe 0.9.0 at level 8; each run started over
SSH; before and after each: the driver's memory in use the same, WindowServer, Dock, Finder, loginwindow,
SystemUIServer and ControlCenter the same processes, no new crash, hang or panic report):

| Run | What ran | Result |
|---|---|---|
| 1 | a view on a `CAMetalLayer`, 20 s | 602 frames, 602 surfaces read back, none wrong; 3 surfaces in turn |
| 2 | the same with a framebuffer-only layer, 10 s | 302 frames, none wrong |
| 3 | `MTKView`, 15 s | 457 frames, none wrong (459 on the build before the last change) |
| 4 | `SKView` (a square, a bar that turns, a label), 15 s | the card drew 461 frames into the view's drawables, 301 different pictures, all through pages the card has, all presented by their command buffer; the middle pixel the square's orange |
| 5 | `SCNView` (a box that turns), 15 s | 457 frames, 346 different pictures, all through pages the card has, **none presented by its command buffer**: SceneKit presents by itself; the middle pixel the box's orange |
| 6 | resized larger and smaller, moved, covered for 2 s by a second window of the program's own, minimized for 2 s; 40 s | 1,173 frames at three sizes, none wrong; while minimized the handlers were called inside `present` (60 of them); the driver's memory the same at three looks |
| 7 | 120 s | 3,603 frames, none wrong; the driver's memory the same at eleven looks (3,600 KiB of system memory, the three surfaces' pages, and 65,536 KiB of video memory) |
| 8 | killed (SIGKILL) 6 s after its window came up, while it presented | the driver's memory back to what it was; WindowServer and the desktop as before |
| 9 | 20 s, the service left to the kext's timer | the timer took the service away 5 s after the start; 603 frames, none wrong |

Every view ran at **about 30 frames a second** there (30.0 to 30.7), also the two of the frameworks that were
asked for 60; why was not looked for (the test's own loop does a frame at a time; SpriteKit's and SceneKit's do
not). Nothing the views asked of the device was missing (`ARCXE_METAL_ABSENT`): the layer asked
`supportsFamily:` for Apple's sixth family, SpriteKit for seven families, and each went on with the answers.

**What went wrong on the way, and whose it was.** Run 5 first showed nothing of SceneKit's in the driver's
record of presents: SceneKit rendered (the trace had its 461 passes, four samples, resolved into the
drawable's texture) and presented by itself from a scheduled handler, which this driver called when the command
buffer was handed to the card. The driver's: fixed as described above, and runs 3 and 4 were repeated on that
build. Run 4 failed two checks the first time because the test read the wrong columns of the driver's record;
run 1's script compared the driver's memory during the run for equality, where it goes up and down by a
surface. The tests': fixed. So run 4 was shown twice, run 5 three times (once with the driver's trace on, to
find the cause), runs 3 and 4 once more at the end. WindowServer was process 202 throughout.

**On Apple's M4** (macOS 27.0.1, the screen at scale 2, so 1280 x 960 pixels), runs 1, 3, 4, 5 and 6: 576, 441
and 1,083 frames in the three that check surfaces, none wrong; the presented handlers reported times 33 ms
apart. `SKView` and `SCNView` ran for their time; there is no record of their frames on a device of Apple's.

### A browser's GPU process on the card

*2026-11-29 (the branch `chrome-gpu`, since merged), on the second physical PC (macOS 26.7.3, Google Chrome 158.0.8127.89), the desktop
composited on the card as in [section 9](#9-windowserver-on-the-card-what-it-would-take).* The owner's report was
that `chrome://gpu` listed every feature as disabled and that WebGL was not available. What stood in the way,
in the order it was met, each found by running the browser and reading what it and the system said:

1. **The gate.** The browser's own process and its GPU process both loaded the bundle and were told "no device:
   not asked for". Nothing but WindowServer was ever given one. With `ARCXE_METAL=1` in the browser's
   environment both were told yes.
2. **Who may open the card.** The driver then said "the Vulkan driver found no card": the kext lets processes
   that are not root's open it only with `client-any-user=1` in its config
   ([section 2](#level-6-clients)), which is read at the bring-up, so it takes a restart.
3. **The family.** As root and without its sandbox the GPU process got a device, asked
   `supportsFamily:` 1007 (Apple7) and 2002 (Mac2), was told no twice, and reported "Initialization of all (1)
   EGL display types failed". ANGLE's Metal backend does not look further. With a yes to Mac2 (what the answer
   is now, and why: ["What the device says of itself"](#what-the-device-says-of-itself)) the same process came
   up as "ANGLE (Intel, ANGLE Metal Renderer: Intel(R) Arc(tm) A750 Graphics (DG2) ...)", OpenGL ES 3.0, with
   Skia on Dawn's Metal backend ("GraphiteDawnMetal"), and every feature of `chrome://gpu` "enabled".
4. **A multisampled texture with the shader-write usage.** The first WebGL context ended in "the card cannot
   make a texture of this format, kind, usage and sample count (RGBA8Unorm, type 4, ... 4 samples, usage 0x7)":
   ANGLE gives every texture of a WebGL context all three usages, and Vulkan has no multisampled storage image.
   No function can write such a texture in Metal's language either, so the usage is taken and means nothing
   there. After that a WebGL 1 and a WebGL 2 triangle were right to the pixel.
5. **The sandbox**, which is the browser's own profile for its GPU process (read from the browser's binary: it
   begins with `(deny default)`):
   - *The list.* `/Library/ArcXe` is not readable there, `/Library/GPUBundles` is
     (`(allow file-read* ... (subpath "/Library/GPUBundles") ...)`, the rule that lets Metal load a driver at
     all). So the list of processes lies beside the bundle now, `/Library/GPUBundles/ArcXeMTLDriver.allow`: a
     process that could map the bundle can read the list. A line that ends in a star is a prefix, because the
     browser's helpers are several programs (this version draws in "Google Chrome Helper (Aperitif)", an
     earlier one in "Google Chrome Helper (GPU)").
   - *The user client.* `(allow iokit-open (iokit-connection "IOAccelerator") ...)`: a client of a service of
     that class, and of no other. WindowServer's sandbox says the same, and Mesa's layer already opened the
     client on the accelerator child for WindowServer by name; it does so for every process now, and falls
     back to the `ArcXe` service ([section 6](#what-is-changed-in-mesa)).
   - *`/dev/null`.* Mesa's layer opened it read-write for a descriptor that stands for the connection; the
     profile allows reading it. The open failed, and a card that had just been opened was "no card".
   - *A temporary file.* `vkCreateDevice` failed with `anv_allocator.c:137`: ANV's state table wanted an
     unlinked file in a temporary directory, and the profile allows none (it allows Metal's own shader cache
     and nothing else under the user's folders). The table is anonymous memory now
     ([section 6](#what-is-changed-in-mesa)). Mesa's words for the failure came from a switch added for it:
     `ARCXE_METAL_VK_ERRORS=1` makes the driver log what Mesa says when a call fails (file, line, its own
     text), which a release build of Mesa keeps to itself.
   - The profile logs no denial unless the browser is started with `--enable-sandbox-logging`; with it the log
     names each (`deny(1) file-write-data /dev/null`).
   - *What the sandbox still refuses and the driver does without:* the folder of translated shaders
     (`~/Library/Caches/ArcXe` and the user's folder under `/var/folders` are both refused: a GPU process
     translates its shaders at each start, which a WebGL page with 500 objects shows as two and a half seconds
     before it runs at the display's rate), and the marks for the display pipe, which only a compositor's
     surfaces need and an ordinary user's program no longer sends.
6. **When a frame is in its surface.** A browser draws a frame into an IOSurface of its own, waits until the
   command buffer is *scheduled* (ANGLE's `eglWaitUntilWorkScheduledANGLE`, Dawn's
   `WaitForCommandsToBeScheduled`) and hands the surface to Core Animation as a layer's contents. With Apple's
   drivers the kernel makes whoever reads the surface next wait for the card. Here the frame is in the
   surface's pages when the card has run the command buffer's last command, the copy into them. So a command
   buffer that wrote a texture on a surface that is no drawable's is told "scheduled" when the card is done,
   as one that writes a drawable has been since stage 17. Not in WindowServer, whose frames go to the display
   pipe and are held back there by marks.
7. **A pipeline state that cannot be made, and an array of samplers.** Found by Khronos's WebGL conformance
   tests run in the browser: the test `glsl/bugs/sampler-array-using-loop-index` (and `limits/gl-min-textures`
   after it) has a shader in which a loop's index picks a member of `uniform sampler2D uni[2]`, which GLSL ES
   1.00 allows. The driver refused the pipeline state, as Metal's interface has it; ANGLE took the refusal for
   a lost context, the browser ended its GPU process and started another, and every test after it found WebGL
   switched off for the page. Two things came of it:
   - **A program that is on the list gets a pipeline state that draws nothing** in place of one the driver
     could not translate or compile (`axm_lenient`, `metal/driver/AXMLibrary.m`). No driver of Apple's refuses
     a function that compiled, so nothing is written for a refusal: now the picture lacks what that pipeline
     would have drawn, the log names the function and the reason, and the context stays. WindowServer and a
     program that asked for the driver by hand (`ARCXE_METAL=1`: the test program) get nil and the error as
     before; `ARCXE_METAL_LENIENT=0` or `1` in a process's environment says it either way.
   - **The shader itself translates now** (`translator/translator/src/native/sampler_index.rs`, `NOTICE`).
     ANGLE does not index the arrays it is given: it fills a local table with a pointer to each member of the
     array of textures and of the array of samplers and loads from that with the loop's index ("cannot
     reinterpret load to non-bitcastable result Ptr(0)"). A table every slot of which is stored once, before
     anything is loaded, with a pointer to the member of the same number says nothing the arrays do not, so a
     load from it becomes the address of the array's member, in the form Apple's compiler gives a function that
     indexes the array directly. And a sample through `samplers[i]` is made once for each member, each named by
     a constant, and the results are chosen from by `i`: SPIR-V has no way to carry "one of these samplers"
     around, and straight-line code keeps the samples their derivatives, which a branch on `i` would take from
     them. (A texture picked by `i` needed nothing: the emitter indexes an array of textures as it is.) The
     driver's side was one line of the same story: the module has a sampler of its own for each member of such
     an array, at bindings that follow one another, and the reflection names the array once; the set's table
     (`axm_bind.h`) now takes a sampler at a binding nothing names for the member it is. With that an array of
     samplers as an argument of the function itself is there at all, which it had not been. (family.sampler_index)
8. **Integers read as floats.** The same tests' `attribs/gl-vertexattribpointer-offsets`: bytes and shorts in a
   vertex buffer that are not normalized and that the function reads as floats came out as nothing. Metal
   converts them (200 is 200.0); Vulkan does so for a format called "scaled" and leaves it undefined for one
   called "int", which is what the driver named. It now reads from the vertex function's module which inputs
   are floats (`axm_spv_info.float_inputs`) and names the scaled format for those. (family.int_attributes)
9. **A loop left three ways.** Khronos's tests of WebGL 2 run dEQP's shader tests in the browser, and one case
   of some 15,000 in `shaders/functions` gave a wrong result, as a vertex and as a fragment function:
   `functions.control_flow.mixed_return_break_continue`, a `for` loop whose body has a `continue`, a `break`
   and a `return`. It returned what stands behind the loop and not what the `return` in it names. ANGLE
   writes such a loop as a `while` with a flag, Apple's compiler makes a switch over "how the body was left" of
   it, and the translator's SPIR-V for that is valid (`spirv-val`) and, read by hand, right: a selection in
   the loop one side of which either joins the other side's code or branches to the selection's merge block.
   Mesa lost that branch: see "A break out of a selection" under Mesa's changes (section 6). Found by printing
   what Mesa makes of the module on the development Mac (`spirv2nir` of the same Mesa tree, with
   `MESA_SPIRV_DEBUG=structured`): the `if` that should have held a `break` had two empty sides. The same
   shader is `tests/browser/control-flow.js`.
10. **An array of uniform blocks.** `conformance2/buffers/uniform-buffers`: a draw with
   `uniform UBOData { ... } UBOA[2]` read zeroes from both blocks. ANGLE hands such an array to the function
   as an argument buffer of two pointers, `metal::array<constant UBOData *, 2>` at `[[id(0)]]`, and fills it
   with the function's argument encoder. Metal describes an array of textures or samplers written that way as
   an array, and an array of buffers as a struct with one member, `__elems`, which is the array (asked of the
   development Mac's own Metal). The encoder's layout took every struct for plain bytes, so index 0 was "a
   constant", `setBuffer:offset:atIndex:` was refused with a line in the log, and the function read the
   buffer's zeroes as addresses. A struct that holds a texture, a sampler or a buffer, however deep, is now
   entered, and its members lie at the struct's place (`holds_resources`, `metal/driver/AXMArgument.m`).
   (argbuf.wrapped)
11. **A barrier in a fragment function.** `conformance2/extensions/webgl-shader-pixel-local-storage`: for a
   GPU without framebuffer fetch ANGLE keeps a pixel's local storage in a texture that the fragment function
   reads and writes inside a raster order group (which this device has had since the family answer, above),
   with `simdgroup_barrier(mem_flags::mem_texture)` before and after the write. The translator made a kernel's
   barrier of the call, which SPIR-V does not have in a fragment function, and refused the function by its own
   check; the pipeline state drew nothing and eight of the page's 444 checks failed. In a fragment or a vertex
   function the call says something of memory only, and it is now the memory barrier that every stage may
   have (`translator/translator/src/native/stage_barrier.rs`, `NOTICE`). (family.raster_order, the rounds with
   barriers)

**What was not the driver's.** Two of the same tests' pages (`rendering/framebuffer-texture-level1`,
`draw-with-integer-texture-base-level`) ended the browser's GPU process on this machine, and after the second
time the browser switched WebGL off for the page. ANGLE says "Attempting to change base level while the mutable
texture is inconsistently defined" there, a message of its own front end, and Chrome answers that message, once
in a GPU process's life, with a crash report that is meant to leave the process running
(`base::debug::DumpWithoutCrashing`, `gpu/command_buffer/service/gles2_cmd_decoder_passthrough.cc`). On this
PC the report ends the process: `EXC_GUARD`, an illegal move of Mach port 0x103, inside Chrome's own code. It
does so with the driver refusing the browser (`ARCXE_METAL=0`) and WebGL drawn by the processor
(`--enable-unsafe-swiftshader`) just the same, so the card has no part in it; with Chrome's own switch
`--disable-dump-without-crashing-on-angle-portability-messages` both pages pass on the card. The conformance
runs after that finding were made with the switch.

**A function that was refused, on disk.** A browser's functions are all called `main0`, so the driver's dump
(`ARCXE_METAL_DUMP=<directory>`, which needs a browser without its sandbox) wrote one file over and over. The
assembly of a function that was not translated is now also kept as `<name>.refused-<n>.ll`.

**What ran, as the logged-in user, sandboxed, with no switch of any kind** (after a restart with
`client-any-user=1` and the list `Google Chrome Helper*`): `chrome://gpu`'s feature list read through the
browser's debugging interface: `2d_canvas`, `gpu_compositing`, `rasterization`, `video_decode`, `webgl` and
`webgpu` "enabled", `opengl` and `skia_graphite` "enabled_on", the display type `ANGLE_METAL`, the process
sandboxed. A WebGL 1 and a WebGL 2 triangle read back right in all 4,096 pixels; a WebGPU triangle likewise, and
a WebGPU compute pass that wrote 1,024 values, all right (the adapter says "intel", "gen-12hp"); a 2D canvas
with a circle, a gradient and text, read back exactly; a page captured by the browser with its text in five
scripts. The WebGL Aquarium with 500 fish: about 100 frames a second from two and a half seconds after it was
loaded, the slowest frame of half a minute 42 ms. The driver's own log had no line of a missing method from the
browser. **Not seen by this session: the browser's window on the glass.** What the browser reads back is its
own frame; that WindowServer shows it is the owner's to say, and the owner, asked the same night whether the
browser's window looks right on the PC's screen, said "Looks right".

**What it is not.** One browser, one version, minutes. The list is a list and no lock: with
`client-any-user=1` any process of any user can open the kext's user client itself, and a browser's GPU
process draws what web pages send it, with a kext that was written to find out how the card works. A browser
decodes video on the processor (the card's video engines are not brought up). Safari's GPU process cannot load
the bundle (`deny(1) file-map-executable`: WebKit's sandbox names the driver bundles it may map). *(Since
ArcXe 0.25.0 it can: ["WebKit's GPU process"](#webkits-gpu-process).)*

### Every program on the card

*2026-11-30 (the branch `apps-on-card`, since merged; release 0.21.0), on the second physical PC (macOS 26.7.3, 64 GiB, two monitors), the desktop
composited on the card.* The owner asked that the card be made ready for every program to draw on, not one
browser by name. What that is, in the order it was met:

1. **The list says so.** A line that is a star alone gives every process with a name a device (it always
   stood for the empty prefix; nothing had been tried with it), and a line that begins with `!` takes a process
   off again, by name or by prefix, wherever it stands and whatever else names it
   (`metal/arcxe_mtl_gate.h`: `arcxe_gate_lines`, the answers `ARCXE_GATE_EVERYONE` and `ARCXE_GATE_EXCLUDED`).
   `loginwindow` and `SecurityAgent` are taken off by the installer's `--all`: a fault of the driver in one of
   them ends the login session or stands before a password dialog. WindowServer is decided before any list, as
   ever. The list is read to 16 KiB, and one that is longer is believed in nothing: what takes a process off
   may stand in what was not read (`ARCXE_GATE_LIST_TOO_LONG`).
2. **What the first thirty programs asked** (started one after another in the owner's session over SSH,
   watched through the driver's log and the crash reports; the screen itself cannot be read from there):
   - *AvatarKit* (the Memoji pictures of Contacts and Messages, in a helper of its own) divided by a nil
     texture's width: it makes its snapshot's target `RGBA8Unorm_sRGB` with all three usages, and the driver
     refused a texture whose format the card cannot write from a function. No card that is not Apple's writes
     an sRGB format so, and the programs name the usage all the same: the texture is made now, and a function
     that does write it is told at the dispatch (AvatarKit's own conversion kernel does, in place: that is
     still missing). (apps.srgb_usage)
   - *SwiftUI's renderer* (RenderBox; Weather, Calendar, Books, Stocks, the icon service and every other
     SwiftUI program) asked a queue for its priority (`getGPUPriority`), the device for a fence (`newFence`),
     and for pipeline states of functions the translator refused: see 3 and 4.
   - `newBinaryArchiveWithDescriptor:` (Maps, Weather, Journal), `newTiledTextureWithBytesNoCopy:` (Books) and a
     buffer's `newTiledTextureWithDescriptor:` (WindowServer) answer nil, and the programs go on.
3. **A pointer that walks a buffer.** RenderBox finds a path's segment and a gradient's stop by bisection, and
   Apple's compiler keeps the place it has reached as a pointer that the loop moves: a phi and a select of
   pointers into the buffer argument. Logical SPIR-V has no such pointer, and the emitter refused all four
   `path_*_vertex` functions, `uber_vertex` and the gradient fragments ("memory behind a placeholder"), which
   in a program on the list is a pipeline state that draws nothing: every SwiftUI shape. The translator now
   rewrites such a family before it emits (`translator/translator/src/native/buffer_cursor.rs`, `NOTICE`): the
   family carries the number of elements from the argument where it is of one type throughout, or the number
   of bytes where it goes through casts and byte steps (a gradient's stops lie in a `void *` buffer, 16 or 36
   bytes apart), and whatever reads through a member indexes the argument. For vertex and fragment functions
   only: a kernel with such pointers is built on its buffers' addresses, as Metal Performance Shaders' matrix
   kernels have been since they were first tried, and that way is left alone. (apps.cursor: the bisection
   by elements, by bytes in a buffer of bytes and over a union's stops in a constant buffer, and a pointer that
   is one of two; each compared with the same loop on the processor)
4. **A function linked into another.** SwiftUI's effects are a fragment function, `custom_effect_fragment`,
   that calls `custom_fn`, a `[[visible]]` function it only declares; the pipeline's descriptor names the
   function that answers (`fragmentLinkedFunctions.privateFunctions`, a function made under that name from the
   effect: "custom_effect:distanceGradient_v1" in Calendar, Books and Freeform). The translator refuses a
   visible function reference as such, since SPIR-V cannot link later. But here the callee is known when the
   pipeline is made: the driver takes the caller's text and the callee's and has the translator make one of
   them (`axm_linked_shader_of`, `metal/driver/AXMLibrary.m`; the translator's `nvmtl_link_visible`), and the
   result is a shader of its own, by the bitcode of both. Two things in the translator's link were in the way
   (`NOTICE`): it read the reference's metadata only in the form an LLVM with opaque pointers prints, and
   macOS's own prints the function's type in full; and caller and callee each had a `constexpr` sampler under
   the one name every module gives its first, so the linked text had two constants of one name and declared
   one. (apps.linked: a callee with a sampler of its own, and a callee made under the caller's name from a
   function with another, `specializedName`)
5. **How many programs.** After a login with the star on the list, 17 of the session's own processes held a
   device, and each holds two connections to the kext (Mesa opens the card twice). Three limits were met, in
   this order, by starting more programs:
   - *64 connections*, the kext's `XE_MAX_FILES`. 512 now (ArcXe 0.21.0); a connection that asks for nothing
     holds a struct.
   - *A device being made ended its process.* `mediaanalysisd` died at address 4 inside `vkCreateDevice`, a
     minute after the login. Mesa's command builder writes through what a batch hands it without asking
     whether it was handed anything; a batch that cannot grow hands out NULL and keeps the error. The
     builder's commands now go to a place of the thread's own in that case, and the batch's maker returns the
     error it always checked for (`anv/anv-macos.patch`, `genX_mi_builder.h`): the program is told "no Metal
     device" and runs without one.
   - *Why the batch could not grow*: `vm_bind failed with errno 28`. The page tables of every client's address
     space lie in the part of video memory the CPU reaches, and nowhere else; on this card that is the 256 MiB
     of BAR 2 less the 64 kept for the firmware's picture. A buffer a client wants to map, and names both
     placements for, was put there too while there was room, and some twenty programs' mapped buffers filled
     it. Half of that part is now kept for page tables and for buffers that can lie nowhere else, and a
     mappable buffer goes to system memory once only that half is left (`xe_file.c`, `gem_create_ioctl`;
     `xe_ttm_vram_mgr_visible_reserve`). With that, 40 copies of the test program started at once beside the
     session (120 connections, 1,104 page tables at the peak) each got a device and passed its 252 checks,
     where before 22 of 24 were refused.
   - *System memory.* A program that only holds a device has about 12 MiB of wired system memory in buffers;
     all clients together may hold `client-sysmem-mb` (1,024 without the line). The peak of the 40 was 1,487
     MiB. The installer's `--all` writes a quarter of the machine's memory, between 1 and 16 GiB.
   The registry has the account as it is now, `ArcXeClientsNow` (brought up to date when `debug.arcxe_agdc` is
   read): connections open and refused, contexts, system memory held, its peak and refusals, the reachable
   video memory free and kept, page tables, and how many mapped buffers were sent to system memory. The report
   prints it under "programs on the card".

**What ran so**, on the last build: the login session's 17 processes; 38 of macOS's applications one after
another, each open for some seconds (the list is in the README), every one up at the end of its turn and no
crash report from any; Chrome as before (every feature of `chrome://gpu` enabled, WebGL 1 and 2 read back
right); the test program's parts, each with the totals it had before, and the new part `apps`, 58 checks.
After the last fixes the driver's log of a fourteen-program round had three lines: two binary archives and a
tiled texture.

**What it is not.** Minutes, and nobody working in a program. That a window shows what it should was not
seen by this session at all: the screen cannot be captured over SSH there, so "ran" means started, stayed up
and logged nothing. What a program still meets and is told in the log: **tessellation** (AvatarKit's Memoji is
SceneKit with subdivision: its pipeline states draw nothing); **an sRGB texture written by a kernel** (the
same program); a kernel's stage input of a kind the translator does not take (its `blend_generic` kernels);
binary archives and tiled textures. **WebKit's GPU process cannot load the bundle**, so Safari and every
program that shows web content through WebKit draw as before: its sandbox maps code from
`/System/Library/Extensions`, `/System/Library/Frameworks` and the cryptexes, and reads `/Library/GPUBundles`
without being allowed to map from it (`com.apple.WebKit.GPUProcess.sb`; `GamePolicyAgent` is refused the same
way). And even with the bundle mapped, that sandbox filters the calls on an accelerator's user client by their
numbers. Where a bundle would have to lie for that process, and which of the driver's calls its filter lets
through, is the next thing to find out. *(Found with ArcXe 0.25.0: ["WebKit's GPU process"](#webkits-gpu-process).)* The list is still no lock ([above](#a-browsers-gpu-process-on-the-card)).

### A game through Vulkan

*2026-11-30 (release 0.21.1: the Metal bundle only, with the kexts of 0.21.0), on the second physical PC.* A
program that draws with Vulkan on macOS does it through MoltenVK, which is a Vulkan implementation on Metal. So
such a program reaches the card twice translated: its Vulkan becomes Metal in the program's own process, and
the Metal is this driver's, which makes it Vulkan again for Mesa. Nothing in the driver knows of it; MoltenVK is
one more program that asks Metal for what its programs asked Vulkan for, in its own way. The first one tried was
a game: Minecraft 26.3 with its Vulkan backend switched on, the terrain drawn by the Sodium mod. It drew
entities and particles and nothing else. Two things, in the order they were found:

1. **Texture buffers.** Vulkan's texel buffer (GLSL's `samplerBuffer`) is a range of a buffer's bytes that a
   shader fetches as texels by index. Metal has it as a texture type, `MTLTextureTypeTextureBuffer`, made with
   `-[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:]`, and a function names it `texture_buffer<T>`.
   The game's terrain vertex shader reads when each chunk section was built from one (so that it can fade in),
   and its cloud shader reads the clouds' faces from another. The driver had the call for 2D textures only,
   where the texture gets an image of its own that is [kept in step by copying](#heaps-late-store-actions-and-the-other-pieces),
   and refused a module that declares a texel buffer; a listed program gets a pipeline state that draws
   nothing for such a module, so the terrain and the clouds were not there, and the log had the refusal a
   hundred thousand times.

   A texture buffer is now what it is in Vulkan: **a buffer view** (`VkBufferView`) of the Metal buffer's own
   Vulkan buffer, from the offset the program names, in the texture's pixel format
   (`metal/driver/AXMResources.m`, `AXMTexelBuffer`; `axm_vk.c`, `axm_texel_view_create`). Nothing is copied,
   and nothing can be out of step: what the CPU writes into the buffer is what the next draw fetches. It is a
   class of its own and not a kind of `AXMTexture`, because everything else that takes a texture wants an
   image (a pass's attachments, the blits, the heap of all textures an argument buffer's numbers lead to), and
   each of those already answers an object that is not an `AXMTexture` as it answers a texture of another
   device. An encoder's texture slot holds either (`struct axm_slots`: `texture[]`, `texels[]`). On the
   shader's side the translator had it all: `air.read_texture_buffer_1d` becomes `OpImageFetch` on an image of
   dimension `Buffer`, and its reflection names the argument as it names any texture. The driver's scan of
   the module now says "texel buffer" for such a variable, and what a fetch gives (floats, or integers of one
   sign: `axm_spirv.h`), and the table of the stage's set binds it from the texture slot as a uniform or a
   storage texel buffer (`axm_bind.h`). The card is never handed nothing: a slot that is empty, or holds a
   texture of another kind or of other texels than the function reads, is given sixteen texels of zero.
   One the device makes without a buffer has a buffer of the driver's own under it. What is not there: an
   array of texture buffers as one argument, and a texture buffer named by an argument buffer.

2. **What a vertex function hands on is joined to what a fragment function takes by name.** With the terrain
   drawn, every block was one flat colour, and the hotbar a black box. The screen cannot be read over SSH
   there; the game can: its own screenshot (F2), and its dump of every texture atlas and level into files
   (F3 + S), both pressed by the owner and read from the game's folder. The dump showed that the sampling was
   not at fault (a [test](#the-test-program) written for that suspicion, a magnified texture sampled with the
   function's own derivatives as the terrain shader does it, had passed): **the atlas itself was wrong on the
   card**. Every sprite in it that is not animated was one colour, with a diagonal seam.

   The game puts its atlas together on the card: one draw of a quad for each sprite and level. The vertex
   function of those draws hands on two things, a progress (`user(locn0)`) for sprites that blend two frames,
   and a texture coordinate (`user(locn1)`). Of the two fragment functions, the one for blended sprites takes
   both, and the one for all the others takes the coordinate alone. In Metal's intermediate code a function's
   inputs and outputs have no numbers, only names (the attribute a program writes, `[[user(name)]]`, or one
   the compiler makes of a member's name and type); the pipeline joins a fragment function's input to the
   vertex function's output of the same name. SPIR-V joins by number. The translator numbers each function's
   own in the order they stand in it, and says each one's name in its reflection ("linker semantic") for
   whoever puts the two together. The driver put them together as they came, which is right exactly when the
   fragment function takes everything the vertex function hands on, in its order: every pair written by hand
   with one struct for both, and every pair until this one. Here the fragment function's only input was its
   number 0, and at 0 the vertex function writes the progress: every texel of a sprite was fetched at
   (0, something), one colour. Shaders that come from SPIR-V through SPIRV-Cross are all like this when a
   fragment shader does not read everything: the input it does not read is left out of its Metal function.

   Now a render pipeline state's two modules are joined by name when it is made (`AXMLibrary.m`,
   `axmProgram:fragment:why:`; `axm_bind.h`, `axm_varying_map`): for each fragment input, the location the
   vertex function writes the varying of that name to. Where that is not the fragment module's own numbering,
   the pipeline is made of a copy of the module whose inputs' `Location` decorations are rewritten
   (`axm_spirv.h`, `axm_spv_move_inputs`); the module itself, its table and its set's layout are shared as
   before, since nothing of them depends on where an input is read from. An input the vertex function does
   not write (Metal makes no pipeline of such a pair) is moved to a location nothing is written to, so that
   it reads nothing rather than another varying.

**What ran.** The game in one world for some minutes: the owner looked at it and said that it looks right; the
game's screenshot shows textured blocks, rain, the crosshair and the hotbar, and its dump of the block atlas
shows the sprites. The test program's part `apps` has the three tests (texture buffers in a vertex function, a
fragment function and a kernel; five fragment functions that take a part of what a vertex function hands on;
the magnified sampling), and the varyings test fails four of its five on the driver as it was. **What it is
not:** one game, one set of mods, minutes. No other program that draws through MoltenVK was started, nothing
was measured, and what the game does with a shader pack was not looked at.

**How a program's shaders were read without starting it anew.** Metal keeps what it compiled for a process in
the process's cache folder (`com.apple.metal/<n>/libraries.data` under `getconf DARWIN_USER_CACHE_DIR` and the
program's bundle identifier). The file is the libraries one after another; each begins with `MTLB` and has its
length as 64 bits at offset 16. Cut apart, each goes through `arcxe-xlate` with `ARCXE_METAL_DUMP` set, which
writes the function's text, the translator's reflection and the module: 175 of them for the game, among them
the two that read a texture buffer and the pair above.

### WebKit's GPU process

*2026-12-02, night (release 0.25.0: ArcXe 0.25.0 and a new Metal bundle), on the second physical PC
(macOS 26.7.3).* Safari, Mail's messages and every program that shows a web view draw through WebKit, and WebKit
draws in a process of its own, `com.apple.WebKit.GPU`, one for each program that shows web content. With every
program on the list it was the one process that stayed off the card. What stood in the way, in the order it was
met:

1. **Where the bundle may lie.** The process's profile is `com.apple.WebKit.GPUProcess.sb` in WebKit's
   resources (the copy in the OS cryptex, under `/System/Volumes/Preboot/Cryptexes/OS`, is the one Safari's
   WebKit applies). It may read `/Library/GPUBundles`, where Metal looks for a driver that is not Apple's, and
   map code only from `/System/Library/Extensions`, `Frameworks`, `PrivateFrameworks`, `CoreServices`,
   `Components` and `Video/Plug-Ins`, from `/usr/lib` and from the cryptexes: `deny(1) file-map-executable
   /Library/GPUBundles/ArcXeMTLDriver.bundle/...`. All of those are the sealed system volume but one folder:
   `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library` is one of macOS's firmlinks
   (`/usr/share/firmlinks`), a folder of the data volume shown at that place, and the kernel names a file in it
   by that path, so to the sandbox the bundle is under `/System/Library/CoreServices`. Root may write there when
   SIP's filesystem protection is off, as it is for the kexts. `package/install_metal.sh --webkit` (or
   `install.sh --desktop --apps --webkit`) puts the bundle in `.../Contents/Library/ArcXe/ArcXeMTLDriver.bundle`
   and a link to it where it was, `/Library/GPUBundles/ArcXeMTLDriver.bundle`: Metal finds the driver by the link
   as before, every other process loads it through the link, and WebKit's maps it at the path it may. (An update
   of macOS may empty that folder; installing again puts it back. An install without `--webkit` puts a real
   bundle back in `/Library/GPUBundles` and takes the other away; so do `--remove` and `uninstall.sh`.)
2. **The profile on the test program.** What else the profile refuses was found by putting the test program
   in it: `arcxe-metal --sandbox <profile> --sandbox-param NAME=VALUE ...` applies a profile to the program after
   it has started and before the first part runs, with the parameters WebKit gives it, as the GPU process does
   (`sandbox-exec` cannot stand in: the profile's list of system calls stops `dyld` before the program runs).
   `tests/webkit/gpu-sandbox.sh` takes the system's profile as it is, adds `write` for the program's own output
   and nothing else, runs the program in it and prints what the sandbox said of it. The program has to do two
   things first that the GPU process has done before its sandbox: start libdispatch's workers (the profile
   refuses `workq_open`, and the first queue used afterwards hung) and have CFPreferences read directly. What
   the driver met there, each now done another way:
   - **`/dev/null`.** Mesa's layer opened it for the descriptor that stands for a connection, and the profile
     refuses even reading it ("the Vulkan driver found no card"). The descriptor is now on the library's own
     file where the sandbox refuses `/dev/null`, asked beforehand without a report (`sandbox_check` with
     `SANDBOX_CHECK_NO_REPORT`, libsystem_sandbox's, as WebKit itself asks): `anv/arcxe/intel_arcxe.c`.
   - **Four of Mesa's questions to the system** (`anv/anv-macos.patch`): the page size (`sysconf` asks `sysctl`
     for `hw.pagesize`, which is not on the profile's list: no page size and no device; now libSystem's
     `vm_page_size`), the machine's memory (now `sysctl`'s `hw.memsize`, which is on it), the random seed (no
     `/dev/urandom` there: `getentropy`) and whether the process is set-user-ID (`getegid` is not on the list of
     system calls, and the refusal made the process look set-group-ID, which takes away its environment and its
     cache: `issetugid`).
   - **The display pipe's state** in the registry, which only a compositor needs, was read by every process; the
     profile names the properties a process may read, and every other read is a line in the log. Now in
     WindowServer and in a test program as root only (`metal/driver/axm_pipe.c`).
   With those the whole test program passed inside the profile, and does: 2,907 checks, none failed (2,915
   outside it; eight need what the profile refuses the test program itself).
3. **WebKit's own GPU process.** `tools/arcxe-webkit.m` is a program with a web view (`WKWebView`, with a data
   store that is not kept and a window off the screen) that runs the pages of `tests/browser/` in it: a 2D
   canvas, a WebGL 1 and a WebGL 2 triangle, a WebGPU triangle and a WebGPU kernel, each read back by the page.
   WebKit draws them in a GPU process of the program's own, the same `com.apple.WebKit.GPU` with the same profile
   as Safari's. `tests/webkit/webkit.sh` starts it in the logged-in user's session and prints afterwards what
   the driver and the sandbox said of that process, and whether it left a crash report. With release 0.24.0's
   bundle in `/Library/GPUBundles`: the canvas right (drawn on the processor), no WebGL context, no WebGPU
   adapter, the map refused; 7 checks, 2 failed. With the bundle in its place: `ArcXeMTL gate:
   com.apple.WebKit.GPU (...): a device`, and 19 checks right: both WebGL triangles in all 4,096 pixels, the
   WebGPU triangle, 1,024 values from the kernel. WebKit tells pages "Apple GPU" as the renderer whatever the
   GPU is, and the WebGPU adapter "intelr" (from the device's name).
4. **What the process asked that was not there:** `setOwnerWithIdentity:` of a buffer and of a texture (macOS
   14.4: the task whose footprint the resource's memory is counted in; WebKit names the web page's process for
   each). The driver's memory is the kext's, which keeps no count by task: the method is there now, with
   nothing to do (`metal/driver/AXMResources.m`).
5. **A report for every call.** The profile lets the process open a client of an `IOAccelerator` and puts a
   message filter on it: the method numbers of Apple's accelerators go through, any other is let through "with
   report" and "with telemetry", a line in the system log each time (the sandbox folds only identical lines
   that come close together). The driver's calls are numbered as Linux's ioctls (`DRM_IOCTL_XE_EXEC` is 73), so
   those 19 checks left some 2,000 such lines. ArcXe 0.25.0 takes every call also as method 256, which is on the
   profile's list for every processor, with the call's number as the one scalar that goes in
   (`ARCXE_SEL_BY_NUMBER`, `kexts/ArcXe/arcxe_uapi.h`; interface version 3). Mesa's layer asks the driver once,
   at the first connection, whether it has it, and then calls so; with an older kext as before. With 0.25.0 not
   one of those lines was left.
6. **The store of translated shaders.** It was not used in that process at all. The store asked the sandbox
   quietly, as for `/dev/null` above, whether it may make its folder, and asked it of the folder to be made: of
   a path that is not there yet `sandbox_check` says "refused" whatever the rules, while `mkdir` makes it. It
   is asked of the folder that would hold it now. The store's check that it can write, a file made and taken away, cannot work
   there: the profile's list of system calls has neither `unlink` nor `rmdir`, nor `write`, `pwrite` or
   `utimes` (the process writes files through mappings). So in a process that is in a sandbox the store asks
   the sandbox instead of trying, writes an entry through `ftruncate` and a mapping (every process does that
   now), deletes nothing (a bad entry is replaced by the next good one; the stores of old builds stay), sets no
   times and keeps no cache of Mesa's, which writes with `write`. The folder is the one the system gives that
   process, `ArcXe` under its `DARWIN_USER_CACHE_DIR` (WebKit gives each program's GPU process a folder of its
   own there). Seen: 31 entries written in the first run and none afterwards, no file left over, and the second
   run's pages ready in about half the time (the canvas 65 ms against 129, WebGPU 18 against 31).

**What is still in its log**, per start of the process: one `deny(1) syscall-unix 43` and one `286`
(`getegid` and `pthread_getugid_np`, from `confstr`'s look-up of the cache folder, which answers all the same),
`syscall-unix 53` (`sigaltstack`, refused to the system's LLVM inside Apple's Metal compiler, a line for some
shaders it compiles: Apple's code, refused to it in the same way on any GPU), and
`iokit-get-properties ... apple-coprocessor-version` (also Apple's).

**What it is not.** One program's web view and a page of each kind, for seconds. Not Safari's own window or
tabs, not Mail, not a page from the web, and not what WebKit composites into the window: the pages read back
their own canvases, and the window is off the screen. Video goes as before (decoded on the processor). And the
bundle in a folder of CoreTypes is a place that macOS keeps for its own use: an update may empty it, and a
future WebKit may draw its line elsewhere.

### What did not run

- **Tier 2 of argument buffers as an announcement**: what it adds runs on the card (with `--unannounced`), the
  device says tier 1 ([why](#argument-buffers)).
- **A kernel's stage input through an index buffer**, and a stage-input region that does not begin at the
  grid's origin: refused with the reason.
- Of the 481 cases of Apple's frameworks, the seven that do not agree with Apple's device
  ([which, and whose they are](#apples-frameworks-broadly)): five of Core Image, whose result is not one thing
  across two versions of Core Image, and two of SceneKit, the anisotropic filter. The filters, kernels and
  scenes that were left out by name are listed where they are left out (six Core Image filters that want a
  model or a camera; a scene with a clear coat, which Apple's device does not draw the same twice).
- What the table lists as not there.
- **A texture that is the same memory as a buffer or an IOSurface.** The texture has an image of its own; for a
  surface the card copies the image into the surface's pages at the end of a command buffer.
- **In a window:** a picture of the window (the process has no permission to record the screen, and none was
  asked for), so that the frames reached the glass rests on the surfaces read back, the system calling the
  window visible, the handlers that came back from the compositor, and the owner's word that they saw the
  triangle turn on the screen; a presentation time other than 0; two
  windows or two layers at once, and two processes with windows; a window on a second display, full screen,
  another scale than 1; `CAMetalDisplayLink`, `presentsWithTransaction`, `displaySyncEnabled = NO`, the
  extended-range formats and EDR; a device lost while a window is up; sleep and wake with a window up; a
  sandboxed program (whether its sandbox lets it open the driver's user client was not tried); and more than
  about 30 frames a second.
- WindowServer or any other process of Apple's with a device of this driver's. (The bundle inside them, loaded
  and refusing, ran on 2026-11-16: [section 9](#the-bundle-inside-apples-processes).) The reference's report of
  WindowServer ending at start on a card whose plugin refused it is explained by reading (a display pipe without
  a Metal device is an assertion) and was not seen here: this machine has no display pipe.
- A WindowServer that starts while the service is there (a logout, a crash of its own): not tried. What it
  would do is read in [section 9](#where-it-is-decided-and-what-would-have-to-be-true), not seen.
- Of what a compositor is: SkyLight's and CoreDisplay's own code on the device (their pipelines are built from
  their libraries and drawn with by the test program, [section 9](#what-a-compositor-asks-beyond-core-animations-renderer);
  their code itself runs only inside WindowServer), and presentation, which needs a display pipe
  ([section 9](#the-route-to-the-screen)).
- Programs other than the test program and the frameworks called from it. The frameworks brought some
  hundreds of shaders the project did not write; eight defects of the translator were found by them and by
  argument buffers. Real programs will find more of the same kind, and more of the kind stage 16 found in the
  driver: something that agrees one day and not the next (what a new texture holds, which threads run in
  step).
- A machine with SIP's filesystem protections on (the bundle could not be installed there), macOS 15, and a
  machine with a second GPU that has a Metal driver of Apple's.
- The failure paths of the driver on the card other than the lost device (no memory, a library that is not AIR);
  the plain-C headers, the container reader and the gate have host tests, the Objective-C classes have none:
  they are tested on the card only.

### What a windowed Metal program and WindowServer would still need

A window of the test program's own is drawn by the card. What a windowed program that was not written here
would still need, from what was seen, in the order in which it could be taken:

1. **More of Metal than Common1.** Nothing the four kinds of view asked of the device was missing; but SpriteKit
   asked for seven families and was told no to six, and a program that wants `MTLGPUFamilyMac2` or `Metal3`
   stops there. Common2 adds tessellation and indirect command buffers to what the driver has; Common3 layered
   rendering, raster order groups, several viewports; Mac2 and Metal3 more. *(Since 2026-11-29 the device says
   Mac2, with everything of those families but tessellation:
   ["What the device says of itself"](#what-the-device-says-of-itself).)*
2. **What a layer may ask and was not there or not tried**: presenting at schedule time through the drawable's
   shared event (the driver has shared events since stage 18, and a command buffer could signal the drawable's;
   it still tells the drawable at completion, which needs none); the extended-range formats and EDR
   (`supportsExtendedXR10Formats` is no); a residency set for the layer; `CAMetalDisplayLink`;
   `presentsWithTransaction`; a layer without display sync.
3. **Time.** `presentedTime` is 0 on a machine whose WindowServer has no GPU driver, and everything ran at about
   30 frames a second. A frame goes from the card into the surface's pages in system memory (3.2 ms for a
   whole 2560 x 1440 screen), is composited by WindowServer on the CPU, and goes back to the same card's
   framebuffer. That is right, and it is two crossings and a software compositor more than a GPU-composited
   desktop has.
4. **The service as something that stays**: today it is a switch for tests, with a timer, published for two
   seconds while a program starts. For a program started from the Dock to find the card, the driver has to
   come up at boot and serve (today only by hand), the service has to be there from then on, and that is only
   right once these are known: what a WindowServer does that *starts* while the service is there (a logout, a
   crash; the reference reports it ending when its only card's plugin refuses it); what programs do that load
   the bundle and are refused a device, since every Metal process is told, and the list of names has to become
   a policy; what a program does that is handed a device of the lowest family as the system's default; whether
   a sandboxed program can open the driver's user client at all (not tried: an App Store program's sandbox
   names the user clients it may open); and sleep and wake with devices open. *(Since 2026-11-29 the service
   stays for the whole of a desktop session, the list has prefixes and lies where a sandbox can read it, and
   one sandboxed program, a browser's GPU process, opens the user client through the accelerator service:
   ["A browser's GPU process on the card"](#a-browsers-gpu-process-on-the-card).)*
5. **WindowServer compositing on the card** is another order of work, and [section 9](#9-windowserver-on-the-card-what-it-would-take)
   is about it: what WindowServer decides by (a device that is not headless, there when it starts), what kept
   the bundle out of it until its owner changed the machine's boot arguments and what it does with the bundle
   since, what it and Core Animation ask of a device, what the kernel would have to offer (a display pipe:
   without one a display is composited in software whatever Metal device there is), and a plan. Core
   Animation's renderer itself, the code WindowServer composites with, draws a desktop's layer trees on the
   card and agrees with Apple's device, and SkyLight's and CoreDisplay's own pipelines build and draw on it.
6. **Out of the test bench**: an installer that carries the bundle, a bundle location that is trusted with SIP
   on, and the same on macOS 15. And speed: the barrier before every pass and the one layout for every image
   are the simple way, not the fast one.

## 9. WindowServer on the card: what it would take

Section 8 ends with a window that the card draws and WindowServer composites as before, on the CPU. This section
is about the step after that, WindowServer itself compositing on the A750 through this driver: what it composites
with today, where that is decided, what it and Core Animation's renderer ask of a Metal device, what a compositor
asks beyond the renderer and what a frame costs, how a composited frame would reach the screen, what the kernel
would have to offer, the security question and what the machine's owner decided, what Apple's own processes do
with the bundle since, and a plan.

How far it has come: **WindowServer has been given no device, and has met nothing of a display pipe.** The
kernel side of a pipe of the project's own exists since ArcXe 0.10.0, switched off, and has run on the card
against a test program ([below](#the-pipe-built-and-kept-switched-off)). Since 2026-11-16 the bundle is loaded into
WindowServer and twenty-one other processes of Apple's and of other makers whenever the service appears, refuses
each, and none of them notices ([below](#the-bundle-inside-apples-processes)). Everything else here is reading
and the project's own programs on the card; the driver changed no security setting, and the one that changed
was changed by the machine's owner.

Everything was read on the A750 machine itself, macOS 26.6.1 (25G76, x86_64). Each statement carries how it is
known:

- *(read)*: read from that system's own binaries, property lists or registry. User-space frameworks with lldb as
  root over a program that only loads them and stops at `main`; kexts carved out of
  `/System/Library/KernelCollections/*.kc` (they are in no other place on that disk) and disassembled; the names
  of the functions are given so that a reading can be repeated. Nothing of Apple's code is in this document.
- *(run)*: shown by a run of this project's programs, or by what the running system wrote of itself (its log,
  a report, the registry while a test ran).
- *(inferred)*: concluded from the two, not itself seen.

### What WindowServer composites with today

- **The software compositor, with Core Animation's renderer on its software context.** macOS wrote a report of
  WindowServer using a processor for 90 seconds (`/Library/Logs/DiagnosticReports/WindowServer_2026-11-15-051902
  ....cpu_resource.diag`); its heaviest stack is the display update itself: `CGXUpdateDisplay`,
  `WS::Updater::UpdateDisplays`, `WS::Displays::CDDisplay::render_update`,
  `CompositorSW::CompositeLayersToDestination`, `CARenderOGLRender`, `CA::OGL::render`,
  `CA::OGL::Renderer::render`, and at the bottom `CA::OGL::SWContext::draw_elements` and `CA::OGL::SW::scanline`
  *(run)*. WindowServer's log of its own start (10:59:55 on 2026-11-15) says "Software compositor activated."
  twice and "BootSet=S" *(run)*.
- **No Metal device, no accelerator, no display pipe.** `system_profiler` lists the A750 without a Metal line;
  there is no `IOAccelerator` service; the display is an `IONDRVFramebuffer` on the firmware's picture with none
  of `IOAccelTypes`, `IOAccelIndex`, `IOAccelRevision`; the kernel's GPU wrangler lists two GPUs (the A750 and the
  processor's own, which has no driver either), each with one framebuffer and no accelerator; at start
  CoreDisplay's attempt to find a display pipe ends with "Unable to acquire map" *(run)*.
- **A frame reaches the screen through the CPU, inside WindowServer.** For every update CoreDisplay hands
  SkyLight a buffer of ordinary memory as large as what changed (a fresh anonymous mapping), the software
  compositor draws into it, and CoreDisplay copies it, rectangle by rectangle, into the framebuffer's memory,
  which WindowServer has mapped (14,745,600 bytes: 2560 x 1440 x 4), and unmaps the buffer *(read:* CoreDisplay
  `CGXAcquireDisplayDeviceSurface`, `CGXReleaseDisplayDeviceSurface`, `Framebuffer::Framebuffer`*; run:* the
  report's stacks have `present_update` in `munmap` and `render_update` in the branch for such a buffer*)*. No
  kernel call takes part in the copy. [The route to the screen](#the-route-to-the-screen) starts from this.
- **The renderer is the one a GPU-composited WindowServer uses.** SkyLight has three compositors: `CompositorSW`,
  `CompositorMetal` (one per accelerator) and one that draws nothing, for debugging. Both real ones hand the layer
  tree to Core Animation's `CA::OGL::Renderer`; the software one makes it over `kCARenderSoftwareCallbacks`
  (`CA::OGL::SWContext`), the Metal one with `CARenderOGLNew_(kCARenderMetalCallbacks, device, queue, 0)`, which
  calls `CA::OGL::new_metal_context` *(read)*. The public `CARenderer` on a Metal texture calls the same
  `CA::OGL::new_metal_context` and makes the same `CA::OGL::Renderer` *(read)*. That is what
  ["The compositor's part"](#the-compositors-part-played-by-the-test-program) below rests on.

### Where it is decided, and what would have to be true

**Software or Metal is decided once, when WindowServer starts, for the life of the process** *(read:* SkyLight
`WSSystemCanCompositeWithMetal`, `WSCompositorActivateDefault`, `CGXInitializeGL`, `WSInitialize`; every writer of
the variable `active_compositor` was looked for*)*. It waits for IOKit to be quiet, takes `MTLCopyAllDevices()`, and
goes to Metal if **any device answers `isHeadless` NO**. Nothing else is asked there: no family, no feature. After
that only a debug option can change it, and to Metal only if the answer at start was yes. No preference,
environment variable or boot argument was found in SkyLight or CoreDisplay that forces one or the other
(`-disable_ws_acceleration` counts only on a path this machine does not take, and CoreDisplay's preference
`useMetal` is only printed) *(read)*.

**Which device a display gets is decided per display** *(read:* SkyLight `WSGetCompositorForAccelerator`,
`CompositorMetal::new_compositor`; CoreDisplay `CGXMappedDisplayStart`, `CoreDisplay::GPU::GPU`,
`UpdateAcceleratorForMetal`, `FindAcceleratorWithMTLDevice`, `CreateMetalDevice`; Metal
`_MTLIOAccelCopyDeviceForRegistryID)*: CoreDisplay asks the GPU wrangler for each GPU's accelerator when it
starts, keeps it only if `MTLCopyDeviceForRegistryID` of that service's registry ID gives a device, and SkyLight
then looks through `MTLCopyAllDevices()` for the device whose `acceleratorPort` is that very port.

So, for WindowServer on this machine to composite on the A750, in the order in which it meets them:

| | What must be true | Today |
|---|---|---|
| 1 | The accelerator service is in the registry before WindowServer starts | published by hand, for seconds, hours after *(run)* |
| 2 | Metal inside WindowServer makes a device for it: the bundle loads there and its class hands out a device | since 2026-11-16 the bundle is loaded there (the owner's boot arguments, [below](#the-security-question)); its gate refuses WindowServer by name, before it touches a file *(run)* |
| 3 | A device answers `isHeadless` NO | the driver answers YES to every process, and NO only to the test program when that asks so for itself *(run)* |
| 4 | CoreDisplay has an accelerator for the display's framebuffer: the wrangler names one for the GPU | **while the service is published the wrangler does name it**: its entry for the A750 shows the service's registry ID as `acc`, and 0 otherwise (looked at twice a second while the tests ran) *(run)*. That CoreDisplay then takes it is *(read)*, not seen |
| 5 | `MTLCopyDeviceForRegistryID` of that service gives the device in WindowServer | follows from 2 *(read)*. **It did not** *(run, 2026-11-28)*: Metal answers with `[device _deviceWrapper]`, which its base class leaves nil; fixed in the driver ([the first composited frames](#in-the-virtual-machine-the-first-composited-frames-2026-11-28)) |
| 6 | The device's `acceleratorPort` is that service's port | it is *(read)* |
| 7 | CoreDisplay's own use of the device works: its library, three functions, a pipeline for `BGR10A2Unorm` | built and drawn with by the test program on the card, as CoreDisplay asks for them, for all four of its formats ([below](#what-a-compositor-asks-beyond-core-animations-renderer)) *(run)*; inside WindowServer not |
| 8 | The display's surface becomes a texture and what is drawn into it reaches the screen | **it does not, on this machine** *(read)*: a display without a display pipe is handed a surface that is plain memory, SkyLight composites such a display in software whatever Metal device there is, and nothing copies a Metal-composited surface into a framebuffer's memory ([below](#the-route-to-the-screen)) |
| 9 | Every pipeline Core Animation and SkyLight ask for is built, every texture made | Core Animation's: [the compositor's part](#the-compositors-part-played-by-the-test-program). SkyLight's: its 18 pairs of functions in 307 pipelines and its two blur shaders from source, built and drawn with by the test program *(run)*; inside WindowServer not |

Rows 1 to 3 decide software or Metal; rows 4 to 6 which device. The service being found by the wrangler means
that no property of the framebuffer has to be touched for row 4. Row 8 decides whether any of it shows, and it
is the row the plan now turns on.

**What ends WindowServer** *(read)*: Core Animation calls `abort_with_payload` if its shader library does not
load, if a function does not specialise or if a pipeline does not build; SkyLight aborts when a pipeline state or
the texture for a window's contents cannot be made; CoreDisplay asserts when it cannot make its Metal device for a
display **that has a display pipe** (without one, as here, it goes on). And a display in Metal mode whose
accelerator has no device with the same port gets a null compositor: nothing is drawn. A device WindowServer has
once taken may refuse nothing: to these three a refusal is not an error but the end of the process. The sharpest
of them is in SkyLight *(read:* `create_shader`, `MetalShader::CopyPipelineState`*)*: a function that does not
come out of its library for some set of constants is kept as "no shader" and handed on unchecked by most of its
drawing code, and the first use is a fault, with no message. And with a display pipe, a display whose accelerator
gives no Metal device is an assertion at every start of WindowServer; that, not a refusal by itself, is what
fits the reference's note of WindowServer ending every ten seconds on a card whose plugin refused it
*(inferred)*: this machine has no pipe, and here the refusals end nothing *(run)*.

**What follows for this driver as it is**: three things keep WindowServer away, each by itself: the service is
not there when it starts, the bundle's gate refuses it by name, and the device says it is headless. (Until
2026-11-16 the second was macOS itself, which did not load the bundle into it.) All three are the driver's own
now. And a fourth stands behind them: with all three lifted WindowServer would be in Metal mode, and this
display would still be composited in software, for want of a display pipe.

One more thing the reading explains *(inferred)*: CoreDisplay's `MPGetVBLTiming` puts 33,333,333 ns where a
framebuffer gives no blank period, and the firmware framebuffer gives none. That would be why every view of
section 8 ran at about 30 frames a second.

### What WindowServer and Core Animation ask of a device

Read from the three frameworks: every selector that the functions of Core Animation's Metal context
(`CA::OGL::MetalContext`, 315 functions), of SkyLight's Metal compositor and display path and of CoreDisplay send
*(read)*; the receiver of a selector that is not public is taken from its name *(inferred)*. "In the driver" is
the driver as it is now. The last column says whether it was asked on the card *(run)*: by Core Animation's
renderer when it drew the layer trees of the next subsection ("yes"), or by the test program asking as SkyLight
and CoreDisplay do (the case of the part `server` is named). SkyLight's and CoreDisplay's own code has not run
on the device.

| Asked | Where it is asked | In the driver | Asked in the runs |
|---|---|---|---|
| **Who the device is** | | | |
| `isHeadless` | SkyLight, once at start: NO from any device makes Metal compositing possible | answers YES, on purpose; NO only to the test program asking for itself | server.headless |
| `acceleratorPort`, `registryID` | SkyLight (match with the display's accelerator), CoreDisplay, Core Animation | yes | |
| `isLowPower`, `isRemovable`, `peerGroupID`, `name` ("Intel" is looked for by SkyLight and by Metal Performance Shaders), `vendorName` ("intel" is looked for by Core Animation) | all three | yes; `vendorName` is "Intel" (Metal's base class says "Apple") | yes |
| `supportsFamily:` | Core Animation only: Apple1 to 5, 7, 9 and Mac2; SkyLight and CoreDisplay ask no family | no to each of the Apple families; Core Animation takes that for "few features", not for a refusal. Mac2: no until 2026-12-05, yes since, and with the vendor's name that makes Core Animation hold a layer's values in halves ([below](#the-desktop-on-metal-3)) | yes |
| `supportPriorityBand`, `compilerPropagatesThreadPriority:` | SkyLight, CoreDisplay | the first answers NO (only Apple's own device class has it; SkyLight keeps the answer and nothing was found that reads it), the second is Metal's base class, which does nothing | server.small |
| **Limits and yes-or-no properties** | | | |
| `maxTextureWidth2D`, `maxTextureHeight2D`, `maxColorAttachments`, `maxFragmentTextures`, `maxFragmentSamplers`, `minConstantBufferAlignmentBytes`, `iosurfaceReadOnlyTextureAlignmentBytes`, `requiredLinearTextureBytesPerRowForDescriptor:` | Core Animation at start, SkyLight | Metal's base class, from the driver's limits | yes |
| `isFramebufferReadSupported`, `supportsMemorylessRenderTargets`, `supportsRasterOrderGroups`, `supportsTileShaders`, `supportsSIMDGroup` and its two companions, `supportsNativeHardwareFP16`, `supportsYCBCRFormats12`, `supportsYCBCRPackedFormats12`, `supportsExtendedXR10Formats`, `supportsLossyCompression`, `supportsBufferlessClientStorageTexture` | Core Animation; SkyLight the YCbCr and memoryless ones | all answered no (Metal's base class, for a device of no family above Common1): each no selects Core Animation's other way. For a device of Mac2 the base class says yes to `supportsSIMDGroup`, `supportsSIMDReduction` and `supportsBufferlessClientStorageTexture`; the last is answered no by the driver itself since 2026-12-05 ([below](#the-desktop-on-metal-3)) | yes |
| **Making things** | | | |
| `newCommandQueue`, `commandBuffer`, `enqueue`, `commit`, `commitAndWaitUntilSubmitted`, the two waits, scheduled and completed handlers with the GPU times | all three | yes | yes |
| `setSubmissionQueue:`, `setCompletionQueue:` (the dispatch queues handlers are to run on), `setGPUPriority:`, `setBackgroundGPUPriority:` | all three, on a queue they make themselves; SkyLight and CoreDisplay send them without asking whether the queue has them | yes | server.queues, and by Core Animation itself in server.ca_queue |
| `setProtectionOptions:` on every command buffer | Core Animation, SkyLight | yes, since this stage (nothing is protected content) | yes |
| `newLibraryWithURL:error:` (Core Animation's and SkyLight's libraries), `newLibraryWithFile:error:` (CoreDisplay's), `newLibraryWithSource:options:error:` (SkyLight: shadows, blurs), `newFunctionWithName:`, functions with constant values | all three | Metal's own library objects, as for every program | yes |
| `newRenderPipelineStateWithDescriptor:error:`, `newComputePipelineStateWithDescriptor:error:` | all three; **a failure ends the process** | yes | yes |
| `newRenderPipelineStateWithTileDescriptor:...`, `dispatchThreadsPerTile:`, `setImageblockWidth:height:` | Core Animation, only on a device that says it has tile shaders | not there | no |
| `newTextureWithDescriptor:`, `newTextureWithDescriptor:iosurface:plane:` (display surfaces, windows' contents, layers' contents: the way other processes' pixels arrive), texture views, `replaceRegion:`, `getBytes:`, `generateMipmapsForTexture:` | all three; a nil for a window's contents ends SkyLight | yes | yes |
| `newTextureWithSurface:buffer:` (a texture on a legacy accelerated surface, by surface ID) | all three, for clients that still draw that way and for CoreDisplay's older display surface | Metal's base class, which answers nil *(read:* `-[_MTLDevice newTextureWithSurface:buffer:]`*)*. Such a surface needs an accelerator with surfaces in the kernel | no |
| a buffer's `newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:` | Core Animation, for pictures it holds on the CPU | answered nil on purpose: Core Animation then fills a texture of its own, which is quicker here (below) | yes |
| `newTiledTextureWithBytesNoCopy:...`, `didModifyData`, `waitUntilComplete`, `setOwnerWithIdentity:`, `newRemoteTextureViewForDevice:` | Core Animation, SkyLight (two GPUs, client storage) | not there | no |
| `setResponsibleProcess:` | Core Animation, SkyLight: whose memory a texture is | yes, since this stage (nothing is counted) | yes |
| `newHeapWithDescriptor:`, `setPurgeableState:`, `makeAliasable` | Core Animation (its surface heaps), SkyLight | yes (purgeable states are accepted and nothing is purged) | no heap was asked for |
| **Events between processes** | | | |
| `newSharedEvent` | SkyLight: one per compositor (only with a second GPU of the same group) and per accelerated surface | yes: Metal's own object | server.event.* |
| `newSharedEventWithMachPort:`, `encodeSignalEvent:value:`, `encodeWaitForEvent:value:` | Core Animation and SkyLight: an event a client sent with a surface, waited for before the surface is read and signalled when its frame is used | yes | server.event.process (two processes) |
| **Encoders** | | | |
| the public render, blit and compute calls | all three | yes | yes |
| `memoryBarrierWithScope:afterStages:beforeStages:` | Core Animation's `draw`, before a draw that reads the pass's own target | yes, since this stage (it was the first thing found, below) | yes |
| `textureBarrier` | SkyLight's `CompositorMetal::composite` | yes (the same barrier) | `gaps.target_read`, and server.skylight with SkyLight's own function that reads its target |
| `setFragmentTexture:atTextureIndex:samplerState:atSamplerIndex:` | Core Animation's `draw` | not there | no |
| **Pixel formats** | | | |
| `BGRA8Unorm`, `RGBA16Float`, `RGBA16Unorm`, `BGR10A2Unorm`, `A8Unorm`, `R8Unorm`, `RG8Unorm` | made by Core Animation in the runs: targets, intermediate pictures, masks, the two planes of a video frame | yes | yes |
| what an IOSurface's format may become: also `R16Unorm`, `RG16Unorm`, the 16-bit packed formats, `RGBA32Float`, the extended-range formats 552 and 554, and YCbCr formats that have no public name (500 to 582) | Core Animation `four_cc_to_mtl_format`; SkyLight's table has 241 (`BGRG422`), 550, 552, 554 | the packed 16-bit, extended-range and YCbCr formats are not there | no |

What stands out: nothing Core Animation's renderer asked for in the runs is missing, and of what a compositor
that is WindowServer adds, the two queue settings and the events are there now
([below](#what-a-compositor-asks-beyond-core-animations-renderer)). Still not there: surfaces of the older kind
(they need an accelerator in the kernel), tile shaders and the textures of two GPUs (asked only of a device that
says it has them), the packed, extended-range and YCbCr formats, and whatever SkyLight's and CoreDisplay's own
code turns up when it first runs inside WindowServer.

**Their shaders, through the translator** *(run)*. `out/metal/arcxe-xlate <translator> <library.metallib> -`
puts every function of a compiled library through the driver's shader path, without a device (the libraries are
read where they lie; nothing of them is kept):

| Library | Functions | Have SPIR-V |
|---|---|---|
| CoreDisplay's `default.metallib` (24 KB) | 4: 1 vertex, 3 fragment | 4 |
| SkyLight's `SkyLightShaders.air64.metallib` (557 KB) | 31: 7 vertex, 24 fragment | 31 |
| Core Animation's `default.metallib` (160 MB: a file of 19 libraries, one of AIR, 1.6 MB, and one compiled for each GPU of Apple's) | 180: 37 vertex, 119 fragment, 24 kernel | 179 |

The one that has none is `variable_blur_copy_base_mip_compute`, a kernel over a tile's imageblocks, which the
translator refuses with the reason. Core Animation did not ask for it on the card: a tree with variable blurs
(`compositor.variable_blur`) is drawn another way there and agrees with Apple's device. That a function has
SPIR-V does not show that its pipeline builds or draws right; the next subsection shows that for the ones the
layer trees use.

### The compositor's part, played by the test program

`arcxe-metal --only compositor` (`tools/metal/amt_compositor.m`) hands Core Animation's renderer (`CARenderer`) a
texture of the device and layer trees of the kind a desktop has, each drawn offscreen at the size of the test
machine's screen, 2560 x 1440. It needs no window, no login session and nothing of WindowServer's: a renderer in
a process the bundle is allowed into. On the card it runs through Metal's own loader
(`tests/metal/run_compositor.sh`, which also watches WindowServer's process ID while the service is there).

**What is drawn.** Twenty-four cases. Opaque layers in tree and z order; colours with alpha, opacity, a group
with opacity; rounded corners with and without clipping, borders, continuous corners; shadows of layers, of
paths, of a layer's contents; masks (a shape, a gradient, a picture, a mask in a mask); gradient layers; shape
layers; text layers; transforms and a perspective; pictures with every gravity, nine parts, mipmaps; IOSurfaces
as contents, filled by the CPU and drawn by the device; a two-plane 4:2:0 surface as a video frame is; sixteen
of Core Animation's own filters and sixteen blend modes; a blur whose radius a mask gives; backdrop layers (what
is behind a pane, blurred and saturated: a menu bar, a sidebar); flattened groups; 2,400 small layers; and
**a desktop**: a wallpaper, a menu bar and a dock that blur it, four windows with shadows, title bars, text, a
surface the device drew, a sidebar that blurs what is behind the window, an open menu, a pointer. Then the
desktop with a window that moves a little each frame (Core Animation choosing what to redraw), the desktop into
a 16-bit float and into a 10-bit target, and **another process as a window's owner**: a second process of the
test program draws frame after frame into a shared IOSurface with a device of its own, and the first composites
each. The filters and the backdrop layer are classes of Core Animation that are not public (`CAFilter`,
`CABackdropLayer`), reached by name: AppKit builds a window's blurred materials of exactly these.

**What is checked.** A few pixels whose value is beyond doubt (an opaque colour, one colour over another, a
surface's own bytes, the values of the video frame through BT.709's matrix), that a tree drawn twice gives the
same bytes (on the card once Core Animation has made its own pipelines: [Core Animation's own
pipelines](#core-animations-own-pipelines)), and above all the comparison: every case records its last frame,
14.7 million bytes, and `tests/metal/compare_compositor.py` compares the card's record with that of Apple's device
for the same tree
(`arcxe-metal-ref --ref --only compositor`, an Apple M4, macOS 27.0.1), by the rule of section 8's pictures:
each byte within twice the case's tolerance (1 to 3 of 255), but for at most 1 in 100, the pixels on edges.

**The result** *(run)*: on the A750, through Metal's loader, 150 checks, none failed (143 on the M4); 223 since
stage 19's open point was closed, with the waits for Core Animation's pipelines; with Mesa's assertions on, no
assertion; the driver's memory back afterwards, WindowServer and the desktop's processes the same, no new
report. The two machines: **24 cases, 3 equal byte for byte, 20 within their
tolerance** (9 of them with some pixels on edges further apart, at most 6,857 of 14.7 million values), **1 known
to differ, none failed**. The one is `video709`: a video frame tagged with BT.709's transfer function is
converted to the target's sRGB curve, and with which curve BT.709's is undone is Core Animation's choice, made
on the CPU: the card's picture is the frame's values through BT.709's own curve at 1,150 places within 4, the
M4's through a power of 2.4 (macOS 26 against 27). The same frame tagged sRGB, where nothing is to convert,
agrees (`video`), so the two planes, their sampling and the matrix are right on the card. That the choice is the
system's and not the device's is *(inferred)*: no Mac with the other pairing was at hand.

**Times.** A frame of 2560 x 1440 is timed from `beginFrameAtTime:` to the completion of what the renderer
committed, the median of eleven; the first frame of a tree, which waits for the pipelines it needs, apart. The
table, with what the stage after this one changed, is in [the cost of a frame](#the-cost-of-a-frame): a whole
desktop is composited in 7 ms (it was 11.4 when these pictures were first drawn), inside the 16.7 ms of a 60 Hz
display. Core Animation makes its shaders ready on a thread of its own after a renderer is made; the times are
taken after it (`AMT_COMPOSITOR_SETTLE=25`).

**What it found, and whose it was.**

- *The driver: a pass that reads its own target.* The first run drew blocks of what had been in the texture
  wherever a rounded layer clips its sublayers, and no tree with such a layer was the same twice. Core Animation
  binds the pass's own colour attachment as a texture of the fragment function and draws, each fragment reading
  the pixel it is about to write: that is how it clips to round corners, blends with a blend mode and fills a
  backdrop on a GPU without framebuffer fetch, and before each such draw it sends the encoder
  `memoryBarrierWithScope:afterStages:beforeStages:` for render targets (Apple's own GPUs read the target in the
  shader instead, and the M4 fails the test below, so it is not run there). The driver's render encoder had no
  such method. It now makes a barrier inside the pass (`axm_cmd_barrier_in_pass`: Vulkan's
  `dynamicRenderingLocalRead`, between the stages that work on pixels; every image is in the layout `GENERAL`,
  which that allows), so the card writes its render target cache out and forgets the samplers' before the next
  draw. `textureBarrier`, the barrier's older name, which SkyLight's compositor still sends, was an empty
  method and does the same now. Test of the project's own: `gaps.target_read`, 23 barriers in one pass, each
  draw inverting what the one before left, every pixel computed on the CPU, once with each of the two calls;
  each half fails without its method (the card only). *Bug injection:* eight bugs in the barrier (not made,
  made every second time, no write named before it, the colour attachment's writes not named, no read named
  after it, a shader's read not named, each of the two methods doing nothing): the test fails for all eight on
  the card, so both halves of what the barrier says matter to Mesa. Not hidden above: Mesa and the kext did
  what they were asked.
- *The driver: three methods that are not public.* `setProtectionOptions:` on a command buffer and
  `setResponsibleProcess:` on a texture are taken and nothing is done. A buffer's
  `newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:` is answered nil on purpose: Core Animation
  then fills a texture of its own with `replaceRegion:` when a picture changes, where a texture on a buffer's
  memory is brought in step by a copy at every use. Measured both ways: a tree of pictures 2.4 ms a frame
  against 7.0, the desktop 11.2 against 17.0 (`ARCXE_METAL_LINEAR_TEXTURES=1` hands them out).
- *The tests.* Core Animation's renderer takes the texture's first row for the bottom of the picture: the rows
  are turned round when they are read. Three blend modes that leave a pixel not opaque (destination out, source
  atop, exclusive or) are drawn in a flattened group, not on the renderer's own target: there Apple's device
  shows such a pixel magenta and the card empty, and a screen has none. A 16-bit float target holds values a
  little beyond 1 on Apple's device. Each was a wrong test, found because Apple's device is the reference.
- Nothing in the translator, Mesa or the kext.

**What this does not show.** `CARenderer` is Core Animation's part of WindowServer and not the rest: not the
choice of the device, not SkyLight's own drawing (its shaders, window shadows, capture, Metal Performance
Shaders for the desktop's effects), not CoreDisplay's pipelines, not the queue Core Animation makes for itself
(the test hands it one, so that it can wait for the frame), not shared events (no layer tree here has a client
that sends one): those are the next subsection. And not presentation, which is
[the route to the screen](#the-route-to-the-screen). Windows' contents arrive in WindowServer from other
processes as IOSurfaces by their IDs, which the case `client` does; the image queues and hosted contexts
through which they are announced it does not.

### What a compositor asks beyond Core Animation's renderer

`arcxe-metal --only server` (`tools/metal/amt_server.m`, `tools/metal/amt_skylight.m`; on the card through
Metal's loader with `tests/metal/run_server.sh`) asks a device what SkyLight, CoreDisplay and Core Animation ask
inside WindowServer and the part `compositor` does not: each thing the way they ask it, as read from them, in
processes of the test program's own. No window, no login session, nothing of WindowServer's. Every case also runs
on Apple's device (`--ref`, an M4 with macOS 27) except where it says "the card only", and what Apple's device
does with a call was the measure for what the driver does with it.

**The result** *(run)*: on the A750 through Metal's loader 174 checks, none failed (133 on the M4, which has no
store, no gate and no headless switch to check); as root the same, and no store kept; with Mesa's assertions on,
no assertion; in the gate's record of the time a device was given to the test program and to nothing else;
the driver's memory back afterwards, the desktop's processes the same, no new report. What the cases read back
is recorded and compared with Apple's device (`tests/metal/compare.py`): **83 results on both machines, 50
equal byte for byte, 33 within their tolerance, none failed**, the pictures drawn with SkyLight's and
CoreDisplay's own functions among them.

**The small answers** (`server.small`). `supportPriorityBand` is a method of Apple's own device class
(`MTLIOAccelDevice`) only, and the M4 says yes; the driver has it now and says no, and SkyLight keeps the answer
in a byte that nothing was found to read *(read)*. `compilerPropagatesThreadPriority:` is sent by SkyLight and
CoreDisplay and its answer not used; Metal's base class has it and does nothing *(read)*. `vendorName` was
"Apple", from Metal's base class; it is "Intel" now, because Core Animation looks for "intel" in it three times
when it makes its Metal context (among them where it decides about 16-bit float targets) *(read)*; the
renderer's pictures on the card are what they were *(run: the comparison with Apple's device is unchanged)*. A
device whose `name` contains "Intel" gets one more path from SkyLight, for video surfaces that are shown without
being composited (it asks AppleGVACore to convert them), and from Metal Performance Shaders an Intel device
object *(read; neither path ran)*. `supportsMemorylessRenderTargets` and `supportsYCBCRFormats12` are both no on
the card (Metal's base class asks the device for a family it has not), which keeps SkyLight on one colour
attachment and on two plain textures for a 4:2:0 frame *(read for what SkyLight does with the answers, run for
the answers)*. `isRemovable` is no, and has to be: for a removable device SkyLight forgives a missing texture or
pipeline and leaves a hole *(read)*.

**The two queue settings** (`server.queues`). SkyLight, CoreDisplay and Core Animation each make a command queue
and give it two dispatch queues, `setCompletionQueue:` and `setSubmissionQueue:`, without asking whether it has
the methods *(read)*: to a queue without them that is an exception inside WindowServer. What Apple's device does
with them *(run on the M4)*: scheduled and completed handlers both run on the completion queue (without one, on
a queue of Metal's own), never on the thread that commits, and nothing runs on the submission queue. The driver
does the same now: handlers run on a serial queue of its own whose target is the program's completion queue, and
when the program gives another, that one takes over once the old one has run what it was given, so that a
command buffer's handlers stay in order. The submission queue is kept and answered back; nothing runs on it.
Before, the driver ran a scheduled handler on the committing thread when the card took the command buffer at
once: no program of section 8 minded, and a compositor that holds a lock across `commit` would have. The test
commits holding a lock that both handlers take, then 24 command buffers across a change of queue: which queue
each handler is on, their order, none on the committing thread.

**Events** (`server.event.*`). Two things were read first.

- *A shared event is not a GPU driver's object.* Metal's `_MTLSharedEvent` is a subclass of IOSurface's
  `IOSurfaceSharedEvent`: a number kept by the IOSurface kext, which every process that holds its port can read,
  raise and be told of; `-[_MTLDevice newSharedEvent]` makes one without asking the driver anything *(read)*.
  So **an event that crosses to another process needs nothing from this project's kext**. The plan of the last
  stage expected an object there; what stood in the way was the driver's own nil answer, which is gone.
- *How an event comes to a compositor: with the surface.* A client appends to its IOSurface a transaction that
  names an event and a value. Core Animation asks the surface for its transactions when it is about to read
  it, makes the event from its port (`newSharedEventWithMachPort:`) and puts a wait for that value into its
  command buffer before the draws that read the surface; SkyLight signals an event when a frame is used
  *(read)*.

What a driver adds is the two commands of a command buffer. Apple's drivers put them into the kernel's command
stream. This driver cuts a command buffer where one stands (`metal/driver/axm_events.h`, plain C) into runs of
commands, signals and waits, and goes through them in order on the queue's thread that waits for the card: a run
is handed to the card and waited for; a signal is given when everything before it is done; a wait holds
everything behind it, and with it the command buffers committed later on the same queue. Apple's device was the
rule for the rest *(run on the M4)*: a signal never lowers an event (5, then 3, leaves 5); while a command
buffer waits its status stays "committed", and what stands before the wait is done meanwhile; a listener of the
signalled event is called before the command buffer's completed handler, with the work before the signal done.

Three things follow for surfaces, each found on paper before it could fail on the card. A texture's surface
must hold the picture before the signal that announces it is given: the image is copied to the surface at the
end of each run, not of the command buffer. A surface read behind a wait is copied in when the wait is over,
whatever its seed said when the draw was encoded ([the cost of a frame](#the-cost-of-a-frame)). And after a run
has failed (a lost device) no further run is made and no wait waited for, but every signal still to come is
given: no process waits for ever on a command buffer that died.

The cases: `.cpu` (value, listener, a second object of the same event by handle and by port), `.signal`,
`.wait`, `.queues` (one queue's command buffer lets another's go on), `.chain` (eight signals and eight waits in
one command buffer, each wait let go by a listener of the signal before it), `.plain` (`newEvent`, which is not
shared), and **`.process`, two processes**: a window's owner, a second process of the test program with a device
of its own, draws frames into a shared IOSurface and appends a transaction with its event for each; the
compositor finds the event on the surface the way Core Animation does, encodes the wait and the draw that reads
the surface, and commits *before the owner has drawn*; the owner sleeps 200 ms, draws, signals. Behind its wait
the compositor must read the frame that did not exist when it committed. It does, twelve frames of twelve, 209
ms from commit to completion of which the owner slept 200 *(run, on both machines)*. The order of the parts, a
failed run and the queue's order run in the host tests as well.

**Core Animation on a queue of its own** (`server.ca_queue`). The part `compositor` hands Core Animation's
renderer a queue, as SkyLight does inside WindowServer. A renderer that is handed none makes its own and sets
it up itself, which is Core Animation's code doing what SkyLight's does to its queue: it sets both dispatch
queues and a priority, draws, and asked the driver for nothing it has not *(run)*.

**`isHeadless` as a setting** (`server.headless`, the card only). The answer is the driver's switch for the day
a WindowServer is to be given a device, so the same plain C as the gate decides it (`arcxe_gate_headless`): YES,
unless the process's name is exactly `arcxe-metal` and its environment has `ARCXE_METAL_HEADLESS=0`. Neither a
WindowServer nor any other process can be told NO through its environment or through the list. The test: a
process of the test program that asks is told the device is not headless; one that does not ask, one that asks
with another value, and a copy of the program under another name that asks, are told it is.

**SkyLight's and CoreDisplay's own pipelines** (`server.skylight`, `.blur`, `.coredisplay`, `.mps`). What the
two build was read first: every call that makes a pipeline, a function or a library in the two frameworks, and
every function name in their code and strings *(read; the reading is `arcxe-ws2-pipelines-findings.md` in the
stage's notes, with a row for each pair, its constants, formats, vertex layout and bindings)*:

| Whose | What | With |
|---|---|---|
| SkyLight, from `SkyLightShaders.air64.metallib` | 18 pairs of a vertex and a fragment function: 23 of the library's 31 functions (the other 8 are named nowhere in SkyLight) | 7 pairs take constants: 18 yes-or-no values (the pair every window is composited with, and the scaler's two), 4 (a shadow drawn), 57 (the three that make a shadow) |
| SkyLight, compiled from source as it runs | 2 pairs: the horizontal and the vertical pass of a background blur, a library for each radius | 2 more only under a debug option |
| CoreDisplay, from its `default.metallib` | 3 pairs; one takes two numbers as constants, in 17 combinations | 4 target formats |
| Metal Performance Shaders, encoded by SkyLight | 2 kernels: an integral image (of the wallpaper, for the menu bar's colour), screen telemetry (a class that is not public) | |
| compute pipelines | none in SkyLight, none in CoreDisplay | |

A descriptor of SkyLight's carries a vertex descriptor (one of three layouts), one colour attachment in the
target's format, blending on or off, and nothing else; one of CoreDisplay's the two functions and the format.

The test builds them as they are built *(run)*: each function taken by name from the library where it lies on
the machine, its constants set by index as SkyLight sets them (a sample of the option words: 26 of the main
pair's, all 16 of a drawn shadow's, 18 of a shadow's blur, 10 of the scaler's), a pipeline for each target
format and blend setting SkyLight asks for, made from a descriptor with exactly what SkyLight sets, and a draw
with each, its buffers, textures and samplers bound by what the pipeline's own reflection says of them. **307
pipelines of SkyLight's 18 pairs: every function came out of the library, every pipeline built, every draw
completed and gave the same bytes twice.** Where what a function does is beyond doubt it is checked by pixel: a
constant colour, a texture copied, and (the card only) the function that reads the target it draws into, after
`textureBarrier`. *The blur:* SkyLight's two templates are found in the loaded SkyLight image, filled with a
body of the shape SkyLight generates for radii 0, 4, 7 and 40, compiled without options as SkyLight compiles
them, and the four passes of a blurred layer drawn. *CoreDisplay:* its library by `newLibraryWithFile:`; first
the pipeline it builds the moment it adopts a device (10-bit BGR); the pair with constants in all 17
combinations and 4 formats; a colour fill and a texture copy on 8-bit and 10-bit IOSurfaces as display surfaces
are, checked by pixel in the surfaces' own memory; and its lookup table, a 1D array texture of 32-bit floats
filled by three blits each of which says its image is the whole buffer long (a driver that measured each blit's
image against the buffer would refuse two of them). *Metal Performance Shaders:* the integral image is checked
against the sums themselves, the telemetry's thirteen records against the frame.

Not built: the two shadow shaders SkyLight compiles from source only under a debug option; the pair that
SkyLight's library compiles inside applications, not inside WindowServer, for surfaces of the older kind; and
the option words outside the sample.

**What it found, and whose it was.** No function, pipeline or draw of SkyLight's or CoreDisplay's failed on the
card, at the first run or later; the failures on the way were the test's own: what the first record of the
telemetry is; a store entry meant to be damaged that was not; and two arguments bound too short, which the
comparison with Apple's device found. For the larger radii a shadow's blur functions take a buffer of weights,
an array with no length the pipeline could tell, and a transition's vertex function takes a struct of 128
bytes where the others take a matrix of 64. Given one element and 64 bytes, the functions read beyond what was
bound, which Metal leaves undefined, and the two machines' pictures differed in nine results: exactly those
constants, exactly the channel the weights feed. With the arguments as long as the functions read them
(`AMT_SKYLIGHT_ARGS=1` prints what each pipeline says its functions take) the nine agree. What it found
besides is time, and it is Mesa's:

- *Mesa's compiler: the blur of a shadow.* SkyLight's shadow-blur functions unroll their taps by their
  constants. For radii a window's shadow ordinarily has, one such pipeline takes 0.13 to 0.5 s to build on the
  card; for the largest radius SkyLight has a shader for, 22 to 24 s (the M4 builds all 307 pipelines in under
  three seconds). Sampled *(run:
  `sample` on the test program's own process)*: the time is in the back end of Mesa's compiler for Intel, in
  register allocation; not in the translator (its SPIR-V for the function is there in tens of milliseconds, and
  comes from the store thereafter) and not in the driver. The 54 shadow-blur pipelines are 152 of the 154 s
  that the 307 take. A WindowServer on the card would stand still that long the first time a shadow of a given
  radius is made, after every start: nothing keeps Mesa's compiled pipelines from one process to the next. Not
  fixed in this stage; where a fix would be is in [the cost of a frame](#the-cost-of-a-frame).
- Nothing in the translator, nothing in the kext, nothing in the driver's draw path.

**What this does not show.** What the functions compute, beyond the pixels named. SkyLight's own code: which
pair it picks when, its vertex data, its passes; the test plays them from the reading. The option words outside
the sample. Everything a WindowServer does around a frame. And the comparison is between two builds of
SkyLight and CoreDisplay (macOS 26 on the card's machine, 27 on the M4: every function's bitcode differs
between the two libraries, and the newer has two functions more): that their pictures agree says the functions
do the same on both for what the test gives them, and no more than that.

### The cost of a frame

The last stage left a desktop at 11.4 ms a frame on the card (2.7 on the M4) and three things named as
unsolved: a surface's contents crossing to the card at every use, the cost of a draw, and the shaders'
translation at every start. Each was taken up and measured on the part `compositor`, 2560 x 1440, through
Metal's loader, the median of eleven frames after the renderer's warm-up *(run)*:

| Case | A750 before, ms a frame | A750 now | first frame now, ms | Apple M4 |
|---|---|---|---|---|
| orientation | 0.58 | 0.57 | 12 | 0.81 |
| opaque | 0.73 | 0.76 | 1 | 0.89 |
| translucent | 0.82 | 0.82 | 14 | 0.81 |
| corners | 3.27 | 3.32 | 47 | 0.94 |
| shadows | 5.77 | 5.97 | 71 | 3.48 |
| masks | 2.83 | 2.88 | 55 | 1.71 |
| gradients | 0.80 | 0.80 | 46 | 0.77 |
| shapes | 2.01 | 2.04 | 4 | 1.57 |
| text | 0.82 | 0.84 | 25 | 0.82 |
| transforms | 1.01 | 1.04 | 38 | 0.85 |
| images | 2.39 | 2.44 | 24 | 1.47 |
| **iosurface (nine surfaces)** | **11.43** | **0.76** | 13 | 0.54 |
| **video** | **8.92** | **0.72** | 50 | 0.45 |
| filters | 4.45 | 4.51 | 249 | 1.44 |
| variable_blur | 3.77 | 3.85 | 59 | 1.47 |
| backdrop | 1.52 | 1.56 | 31 | 0.63 |
| rasterize | 2.51 | 2.57 | 23 | 1.01 |
| many (2,400 layers) | 20.13 | 21.24 | 30 | 3.29 |
| **desktop** | **11.40** | **7.05** | 91 | 2.66 |
| **motion (a window moving)** | **8.26** | **3.24** | 62 | 0.87 |
| desktop, 16-bit float target | 11.74 | 7.60 | 251 | 2.91 |
| desktop, 10-bit target | 11.72 | 7.45 | 100 | 3.73 |
| **client (a window of 800 x 600 that another process redraws)** | **4.44** | **1.67** | | 0.67 |

(The M4's column is the last stage's: its device did not change. Measured again now, beside other work on that
Mac, the desktop took 3.2 ms there.)

**A surface that has not changed is not copied: this is what the frame was bought with.** A texture on an
IOSurface has an image of its own on the card (section 8), and until now the surface's bytes were copied into it
whenever the texture was given to an encoder. Three changes:

- *The seed.* IOSurface counts a surface's changes itself (`IOSurfaceGetSeed`: it moves whenever a process
  locks the surface to write it). The driver keeps the seed its image was copied at, and copies again only if
  it has moved (`axm_surface_in_needed`, plain C). When the card itself writes the surface (a command buffer
  that drew into the texture, copied out to the surface's pages), the driver moves the seed, so that every
  other texture on that surface, in this process or another, sees a change; and it forgets its own image's
  seed, because between the card's write and the look at the seed another process may have written too: the
  next read copies once more. Behind a wait for an event the seed is not trusted at all: the draw was encoded
  before the owner drew. `ARCXE_METAL_SURFACE_SEED=0` copies every time, as before.
- *Surfaces that end inside a page.* The card can be given a program's memory only in whole pages, and a plain
  surface of 800 x 600 is 468.75 pages, so such surfaces went the slow way, through a buffer and the CPU. A
  surface's last page is its own to the end: the driver now asks the kernel how far the surface is mapped
  (`mach_vm_region`) and gives the card the whole pages if they are; what a copy may touch is still measured
  against the surface's own bytes. The nine surfaces of `iosurface` went through the CPU before and do not now.
- *The copy belongs to the command buffer that reads.* The copies into the card are recorded in a command
  buffer of their own that the card runs just before the program's, handed over in the same call, where they
  were a separate job waited for.

`server.surface.seed` checks all of it on both machines: read five times, right five times and (the card) copied
once, by the card, from the surface's own pages; after the CPU wrote, once more and not three times; after the
device drew into the surface, the frame in the texture and in the surface's bytes and the seed moved. What it
bought is the bold rows: nine unchanged surfaces 11.4 to 0.8 ms, a video frame 8.9 to 0.7, a moving window 8.3
to 3.2, another process's window 4.4 to 1.7, and the desktop 11.4 to 7.05, whose one surface is a window's
contents.

**The cost of a draw: measured, and not where it was thought.** The last stage put "some 8 µs a draw in the
driver" against the 2,400 layers. With the driver's own clock around its draw path (`ARCXE_METAL_TIMES=1`; off
otherwise, because the readings themselves cost a millisecond of such a frame) and Core Animation's thread
sampled *(run: `sample` on the test program's own process)*:

| | desktop | many (2,400 layers) |
|---|---|---|
| draws, descriptor sets written, command buffers in a frame | 299, 483, 3.2 | 4,568, 5,043, 2.2 |
| recording the frame, until the renderer has committed | 4.6 ms | 17 to 18 ms |
| of it in the driver's draw path (pipeline, vertex buffers, sets) | 0.69 ms | 6.0 ms: 1.3 µs a draw |
| of that in writing sets | 0.41 ms | 3.3 ms: 0.65 µs a set |
| in `commit` | 0.08 ms | 0.07 ms |
| the rest of the frame: the card, and waiting for it | 2.4 ms | 3 to 4 ms |

Of the desktop's recording time the samples put 63% inside Mesa (the state it flushes before a draw, pipe
controls, its blits), 11% in the Objective-C runtime, 10% in Core Animation's own code and about 3% in the
driver's. So a draw costs what Mesa does for it, and what the driver asks of Mesa for it: every barrier the
driver puts before a draw that reads its target, and every pass begun and ended, is a pipe control. What was
changed in the driver (uploads that do not wait for the card, a pool of scratch buffers, the objects a command
buffer holds found without a search) bought nothing a repeated run does not also show: `many` is 19.8 to 21.2 ms
on this build, 20.1 before. Not solved. Where it would be: fewer barriers and state changes handed to Mesa for
draws that do not need them, which wants a reading of what Core Animation's draws actually change between
them; or in Mesa.

**A store of translated shaders on disk** (`metal/driver/axm_store.h`, plain C, and `axm_store.m`). A
function's way from AIR to SPIR-V depends on its bitcode, on what the driver asks of the translator for it and
on which driver and translator they are, and on nothing else, so it is kept:

- *Where.* `~/Library/Caches/ArcXe/shaders/<builds>/<key>.axm`, in the user's own cache folder, one file a
  translation. Nothing is written to a system location. A process of root's keeps no store and reads none.
  `ARCXE_METAL_SHADER_STORE=<directory>` puts it elsewhere, `=0` switches it off.
- *Stale entries cannot be read by mistake.* The key is a SHA-256 over the function's bitcode, the stage, the
  options, the translator's switches in the environment, and the identity of both builds (the linker's UUID of
  the driver and of the translator): another build's entries are in another folder and under other names.
  Folders of builds not used for two weeks are removed.
- *A damaged entry is not believed.* A file is read only if it is a regular file of this user's that nobody
  else can write, in such a folder, opened without following a link; and nothing of it is used before all of
  it is checked: its head, its key, its lengths against the file's, a sum over head and contents, and that the
  SPIR-V begins as SPIR-V. A file that fails is removed, the function translated as if there had been none, and
  a good entry written, beside its place and moved there when whole.
- *The tests.* Host tests for the entry's rules (every length it can be cut to, every bit changed, lengths that
  lie with a sum made to fit, names that lead elsewhere, others' files and folders, root); on the card
  `server.store`: a second process translates nothing (15 of 15 from the store) and draws the same bytes; an
  entry cut short, one with a byte changed, one that is no entry, one the group may write and a link are each
  refused and written anew; a switch of the translator's is another key; with `=0` nothing is kept; and as
  root nothing appears in root's cache folder.

What it bought: Core Animation's 19 seconds of translation after a renderer is made happen once for a build
and a user, not in every process at every start; first frames no longer wait for a translation (a desktop's
first frame 141 ms before, 91 now). What it did not buy: Mesa compiles the SPIR-V anew in every process, some
ten seconds of one processor for a renderer's shaders and the twenty-odd seconds of a large shadow's blur
([above](#what-a-compositor-asks-beyond-core-animations-renderer)); SkyLight's 307 pipelines take 154 s with a
cold store and 140 s with a warm one. That was stage 18's end. Both of the next steps it named are done since:

**Mesa's compiled pipelines on disk, beside the translations** (stage 19). Mesa has a cache on disk of its own
for exactly this: one file for each compiled shader, named by a key over the SPIR-V and the state it was
compiled for. The project's build of Mesa left it out; it is compiled in now and off (`build/build_anv.sh`:
`-Dshader-cache=enabled -Dshader-cache-default=false`), so Mesa by itself still writes nothing anywhere, and
the Metal driver switches it on for its own process before Mesa meets the card and names the directory:
`<store>/pipelines/<Mesa's build>/` (`axm_store.m`: `axm_store_mesa`; `ARCXE_METAL_PIPELINE_STORE=0` leaves it
off, and so does `ARCXE_METAL_SHADER_STORE=0`). Why that is safe against a stale or a damaged file:

- *Stale.* The directory is named by the UUID the linker gave the Mesa library that is loaded: another build's
  files are in another directory. (Mesa's own mark of a build, which it puts at the head of every file and
  compares, is the library file's date on macOS; the directory's name does not depend on a date.) Directories
  of builds not used for two weeks are removed, as the translations' are; a folder in use is touched at every
  start, so that one that is only read does not look old.
- *Damaged.* Mesa keeps a CRC-32 of each file's contents in the file and takes a file whose sum is not its
  contents' for a miss. Two things in Mesa were changed for this (`anv/anv-macos.patch`,
  `src/util/disk_cache_os.c`): a file that is there and is no entry is **taken away**, because Mesa's writer
  leaves a file that exists alone, so that a damaged one was compiled again in every process for good *(run:
  the first build did exactly that)*; and a head that is not this build's is a miss in a build with assertions
  too, where it ended the process.
- *Somebody else's.* The directory is this user's own, mode 0700, and checked to be so before Mesa is told of
  it; Mesa makes its own folders inside it 0700. A process of root's has no cache, as it has no store.

**The store for a user without a home folder.** The store's folder was the user's `~/Library/Caches`, which
WindowServer's user has not (its home is `/var/empty`). When that folder is not there, or is not a directory of
this user's, the store goes under the cache folder the system gives every user (`confstr`'s
`_CS_DARWIN_USER_CACHE_DIR`, a folder under `/var/folders` that is the user's own, mode 0700), and only if
nobody else can write it (`axm_store.h`: `axm_store_pick`, with its host tests). On the test machine that
folder exists for WindowServer's user and is its own *(run: looked at, nothing written there)*.

*On the card* *(run; SkyLight's 307 pipelines, `server.skylight`, each time a new process; nothing
published)*: with an empty store 110 to 113 s; with the store 1.7 s (623 files, 28 MB, of them 363 of Mesa's
in 5.4 MB); with the translations and without Mesa's cache 142 s. Then 146 of Mesa's 362 files were damaged
(cut to half, eight bytes changed in the middle, eight in the head, emptied): the next process took 71 s,
recompiled those, passed all its checks, and the one after took 1.7 s again. The build with Mesa's assertions
keeps its own directory; with every file of it damaged in its head it ran to its end with no assertion and
was warm again the run after. A process started with a home that does not exist (`CFFIXED_USER_HOME=/var/empty`)
kept its store under the system's folder for its user and was warm from it (110.8 s, then 1.7 s). What this
means for a WindowServer start: the ten seconds a renderer's shaders took Mesa, and the twenty-two of a large
shadow's blur, are paid once for a build and a user. Not shown: WindowServer's own user writing there (no
process has run as that user). That a pipeline Mesa loads from the cache draws what the one it compiles draws,
byte for byte, was shown after the stage, and what the cache does change (when Core Animation's pipelines are
there) is in [Core Animation's own pipelines](#core-animations-own-pipelines).

**What a frame costs afterwards.** A desktop of 2560 x 1440: 7.05 ms, of which 4.6 are recording (two thirds
of that inside Mesa) and 2.4 the card and the wait for it. That is inside a 60 Hz frame with room, and the
desktop's share of surfaces no longer grows with the number of windows that did not change. 2,400 layers still
take 21 ms.

*Bug injection* over the plain C of this stage (the gate without a file, the list from a file, the headless
switch, the events' plan, the two surface rules, the store): 125 bugs, of which 111 fail checks, 10 end the
test program (an alarm, a fault at a page that must not be read, the sanitizer), and 4 change nothing that can
be observed and are marked so in the list (two branches that exclude each other swapped; a rounding that
differs only for sizes the branch never sees; a check that an earlier one has already made; a word of an
entry's head that the sum covers). The first run left 12; nine checks were added for the eight that were real.

### Core Animation's own pipelines

The key-off regression of stage 19 (ArcXe 0.10.0, the bundle with Mesa's cache on disk) failed 6 of the
compositor part's 150 checks, all "the tree drawn again gives the same bytes", which had passed in stage 18. What
it was, taken apart on the card one thing at a time *(run; the runs are in `arcxe-ca-pipelines-findings.md` of
the stage's notes)*:

- *Which frame.* The part compares a tree's second frame with its last. The last was stage 18's picture byte for
  byte in every case that failed; the second differed from it by 1, rarely 2, in 1 to 110,000 bytes. Read back
  after every frame, it is the first frame that differs and the second that does not: the odd frames are those
  before the case's first read-back.
- *Not a race, not the processor's caches.* From the same state every run gave the same counts (8,433 bytes in
  `filters` in six runs, with or without the 25 s wait before the first frame, after 120 s too); 64 MiB written
  by the processor after each frame changed nothing.
- *What Core Animation draws.* With the driver's trace and a mark at each frame the commands differ from frame
  to frame: Core Animation draws some layers with a generic shader of its own (`VfxXgb`/`Xgc`: the pass's own
  target read in the shader after a barrier, the blend done there) where later frames draw them with the
  layer's own functions (`Tc33Xc_Isrc`, `TimgBovlXc_Isrc`, ...) and the card's blender. In `filters`: 31 such
  draws in the first frame, 19 in the second, then 7, 5, 4, 2, 1, none from the eighth. Each layer's own
  pipeline is made on a thread of Core Animation's, one after another, 9 to 17 ms each, while the frames are
  drawn (`ARCXE_METAL_TRACE=1` now has a line for every pipeline state: which functions, how long, which
  thread). Core Animation compiles in the background and draws another way meanwhile.
- *Why the two ways give other bytes on the card and not on Apple's device.* Metal leaves how a blend is
  rounded to the device (section 8's blending test allows 1 of 255 for it). On Apple's GPUs a blend is shader
  arithmetic either way; on the card the layer's own way is the blender and the generic way is the shader, and
  where a layer blends they round differently. Where the two frames differ, the generic way is Apple's value
  more often than the blender's is (7,507 of 7,987 bytes in `transforms`, against 316); the card's recorded
  picture is the blender's, as in stage 18, within each case's tolerance of Apple's.
- *What Mesa's cache changed: when the pipelines are there, not what they draw.* Core Animation draws the
  generic way only while its generic pipeline is there and the layer's own is not. That pipeline's fragment
  shader is 521 KB of the card's code, and Mesa takes 5.2 to 10.8 s for it: without Mesa's cache Core
  Animation makes the layers' own pipelines on the drawing thread instead and waits for them (the first frame
  170 to 185 ms, no generic draw); with the cache warm both are there at once (the generic way in the first
  frame at most). In the regression `run_server.sh` had filled an empty cache first, and its case `ca_queue`
  makes a renderer and with it the generic pipeline: the generic pipeline came from disk and the cases' own had
  to be compiled. One small case in an empty store makes that state again: `--sub orientation`, then the whole
  part, fails the regression's 6 checks with its very counts (corners 3,496 bytes, shadows 109,633, transforms
  22,268, video 1, filters 8,433, and deep).
- *The others, one at a time, on that state.* Mesa's cache off: passes. The surface seed off
  (`ARCXE_METAL_SURFACE_SEED=0`) and the driver's marks for the pipe off (`ARCXE_METAL_PIPE_MARKS=0`): the same 6
  with the same counts. The kext was 0.10.0 throughout, and with the cache off the part's 24 pictures are those
  of 0.9.0 (stage 18's record) byte for byte. On Apple's device the part passes, 143 checks, its pictures those
  of stage 18 byte for byte.

**A pipeline Mesa loads from disk draws what the one it compiles draws** *(run)*. With the fix below the whole
part was recorded with Mesa's cache off, cold for the cases (the regression's state) and warm: the three records
are the same byte for byte, all 24 cases, and the one with the cache off is stage 18's. Before the fix two cases
were not: `deep`, the desktop into a 16-bit float and a 10-bit target, differed by 1 in 739 and 5,684 bytes of
their blurred panes between a run with every object of Mesa's loaded and one with every object compiled, and
each run alone was the same every time. A search over the 121 objects of Mesa's cache for `deep` alone (the
cache made read-only, so that an object is loaded or compiled and never both) left three: the generic
pipeline's vertex shader, its fragment shader and that shader's NIR, which together make it in milliseconds.
With them Core Animation draws a 128 x 128 texture of 16-bit channels in the first frame the generic way, keeps
it, and samples it in every later frame; the later frames' commands are the same in both runs. With the tree
drawn once before, as below, the run with every object loaded gives the compiled run's picture byte for byte.
Mesa's cache keeps what the compiler gave; no change in Mesa, the translator or the kext.

**The fix is the test's: it compared frames Core Animation was still drawing two ways**
(`tools/metal/amt_compositor.m`, and two counts in the driver):

- The driver counts the pipeline states it is asked for and those it has answered (`pipelines-begun`,
  `pipelines-done` in `axmStatistics`; `metal/driver/AXMLibrary.m`). The difference is how many are being made.
- *Settle* (`comp_settle`): after a tree's first frame the whole picture is drawn again, each time once no
  pipeline is being made, until two frames in a row have asked for none (a check, which fails after a minute or
  200 frames). Then the frames that are compared, timed and recorded.
- *Drawn once before* (`g_scout`): each case's tree is drawn once, its first frame and until settled, and
  nothing of it is checked or recorded; then the case runs with a tree of its own, which Core Animation draws
  the final way from its first frame, the textures it keeps included. The first frame in the `time` line is the
  first tree's, so it still says how long a tree new to Core Animation waits for its pipelines.
- On Apple's device neither (it has not the counts, and its two ways agree). `AMT_COMPOSITOR_SCOUT=0` and
  `AMT_COMPOSITOR_SETTLE_FRAMES=0` leave them out on the card.

The check is as strict as it was: the same bytes, none apart. *The tests that fail without the fix*:
`run_compositor.sh` runs the part a second time through the loader, in a store of its own that starts empty and
holds what `--sub orientation` put there; every check must pass, at least one case must have waited for Core
Animation's pipelines (or the run did not meet the state it is for), and its 24 pictures must be the first run's
byte for byte (the two records' SHA-256; the second record goes through a pipe into the digest, because a
second record of 350 MB on disk took a session past the writes macOS allows a process a day, and macOS wrote a
report of it). With both waits switched off that run fails exactly the regression's 6 checks; without the tree
drawn once before every check "drawn again" passes and the pictures are not the first run's; with the stage 19
driver, which has not the counts, the check "the card's driver counts the pipeline states it makes" fails (a
first version of the test, which did not ask, failed 5 checks "drawn again" there). With the fix: 223, 223 and
221 checks (the part through the loader, the part in the store, the debug bundle), none failed, the pictures the
same, and in the store's run 12 cases in which Core Animation was still making pipelines after the first frame
*(run)*.

### The route to the screen

Row 8 of the table above, answered by reading *(the readings, with function names and offsets, are
`arcxe-ws2-route-findings.md` and `arcxe-ws2-pipe-findings.md` in the stage's notes)*. The question was whether
a frame composited with Metal could reach the firmware framebuffer's memory without a display pipe, so that a
first desktop composited on the card would need nothing new in the kernel: "the short route". **It cannot. The
short route does not exist.** How sure: high. Every step below was read, the three that carry it were read a
second time, and none was run: there is no WindowServer in Metal mode on this machine to look at.

The chain *(read, each step)*:

1. For every update SkyLight asks CoreDisplay for the display's surface (`CoreDisplay::Display::GetNextSurface`).
   CoreDisplay hands out an IOSurface, the only kind a Metal compositor can draw into, only if its switch for
   IOPresentment is on (`UseIOPresentment()`) and a preference that is on by default. Otherwise it hands out the
   "legacy" surface, which on this machine is memory
   ([what WindowServer composites with today](#what-windowserver-composites-with-today)).
2. The switch is cleared when WindowServer starts if CoreDisplay's table of display pipes is empty
   (`CGXMappedDisplayStart`), with or without an accelerator, and nothing sets it again.
3. A display pipe is, to IOPresentment, only ever an accelerator's display-pipe user client, found through a map
   that needs an AGDC object for the GPU (below). This machine has neither *(run: "(IOPresentment) Error: Unable
   to acquire map" in the log at every start of WindowServer)*.
4. With a legacy surface SkyLight does not use the Metal compositor for that display, in Metal mode either:
   `CDDisplay::begin_update` puts the software compositor in its place, and `render_update` asserts if a Metal
   compositor ever meets a legacy surface.
5. The other branch, to its end: if CoreDisplay did hand out IOSurfaces, presenting is one transaction for each
   display pipe, and with no pipe it is nothing. No code in CoreDisplay copies an IOSurface display surface into
   a framebuffer's memory *(read; "no code" is the absence of any other user of the framebuffer's address beside
   an IOSurface, not a proof)*.

So with a device given to WindowServer and nothing else changed, WindowServer would be in Metal mode, would make
its Metal compositor, and this display would be composited by the software compositor exactly as today. No
picture would be lost and none gained *(inferred from the steps; some forty places in SkyLight ask for the Metal
compositor directly, for window backings, capture and shadows, and what they do in that mixed state was not
followed)*.

**What a display pipe is, at the least** *(read: IOPresentment `IOPresentmentCreateForRegistryID` and its map,
IOAccelerator.framework's display-pipe functions, CoreDisplay's `DisplayPipe` and transaction code, and
IOAcceleratorFamily2's own client for comparison)*. Three objects in the kernel under the card's PCI device.
None has to be built on IOAcceleratorFamily2: user space tests class membership only for `IOAccelerator`, which
is IOGraphicsFamily's, and for `AppleGraphicsDeviceControl`, and otherwise speaks selectors.

| Object | Must be | Must answer |
|---|---|---|
| an AGDC object | a registered service whose class is a subclass of Apple's `AppleGraphicsDeviceControl`: the kext links Apple's, and its one pure method is written against a class layout read from the binary | four attributes: 1 (what it is: a GPU, and whose), 0x980 (its framebuffers' registry IDs), 0x921 (the end point: the mode's size and timing), 0x711 (the pipeline's capabilities, sixteen kinds, of which only the planes must be there: one plane that takes BGRA). The pipe's planes, formats and size come from here, not from the pipe |
| an accelerator | a registered service of class `IOAccelerator` or below (`ArcXeAccelerator` is one) whose `newUserClient` answers type 4 | six selectors: 0 (the pipe's index; an ID back), 2 (capabilities as serialized text, of which two keys are read: `DisplayPipeSupported`, `TransactionsSupported`), 3 (where completions are sent), 4 (a transaction begins), 8 (it ends: a block of 0x118 bytes that names the IOSurface **by its ID**, a source, a destination and a dirty rectangle, a time and a token), 9 (wait for a transaction) |
| the framebuffer | as it is | nothing new |

and for each transaction one message back (eleven numbers, the token first), without which CoreDisplay's pool
of display surfaces runs dry after a few frames and the picture stands still. A plain frame is two calls and one
message; no blank interrupt is asked for. What such a pipe would *do* with a frame on this machine is copy the
named surface into the firmware framebuffer's memory, which is what WindowServer does today with its own
buffer. That is **a middle route**: between the short one, which does not exist, and an accelerator of
IOAcceleratorFamily2 with a display engine ([the kernel side](#the-kernel-side)).

Why it is not a small step *(read where it says what the system does; the weighing is this project's)*:

- **It is all or nothing at WindowServer's start, and that WindowServer has no way back.** Once a pipe exists
  CoreDisplay never writes framebuffer memory again for the display. A display with a pipe whose accelerator
  gives no Metal device is an assertion, at every start of WindowServer. Completions that do not come are a
  picture that stands still; capabilities that are missing, no picture. So a pipe may not appear before a Metal
  device works inside WindowServer, and the two must be right the first time they meet.
- **The copy must wait for the card.** Apple's family ties a transaction to the GPU's progress. A pipe of the
  project's own has to know that the card has finished the surface before it copies it. The driver has the
  signal since this stage (an event, given when the card has done the work before it); whether the frame
  WindowServer presents carries one that a kernel object can read was not looked at.
- **The cursor** stays IOFramebuffer's under a pipe, and `IONDRVFramebuffer` draws it into the very memory the
  copy would write. Not followed.
- **Gamma, sleep and wake, mode changes and mirroring** fork on the same switch in some forty places. None read.
- **The kernel's own reaction to a new AGDC object** was not read. The GPU wrangler is itself a subclass of the
  class and tells a GPU's control object to start; AppleGraphicsDevicePolicy imports 33 of the class's symbols,
  and this machine boots with `agdpmod=pikera`, a setting about that very kext.

**What WindowServer's side asks of AGDC** *(read)*. IOPresentment, inside WindowServer, asks an AGDC object who
it is, which framebuffers it has, the end point's size and timing and sixteen kinds of pipeline capability,
once for a framebuffer when its pipe is made and when CoreDisplay wants the capabilities. CoreDisplay itself
asks one thing more, the display policy on or off. SkyLight does not name it. Its user client lets a task in
that holds one of two entitlements of Apple's, and WindowServer's signature has one. On this machine the only
object of the class is the wrangler itself, and neither GPU has one *(run: the registry, and the wrangler's own
lines at WindowServer's start)*; the consequence is the chain above: no map, no pipe, the software compositor,
and nothing asserts.

**Who clears IOGraphicsFamily's once-only probe: nobody** *(read: every access to the byte in IOGraphicsFamily)*.
The mark is one bit in the framebuffer's controller object. `IOFramebuffer::probeAccelerator` is its only
writer and sets it before it looks, so it stays set when no accelerator was found; close, wake, the message
that asks for a probe and an accelerator's end all leave it. It ends with the controller, when the framebuffer
itself is stopped, or at the next boot. For this project: IOGraphicsFamily never probes for an accelerator that
appears after the framebuffer was first opened, so an accelerator of IOAcceleratorFamily2 would have to be there
at boot or call its display machine itself. The middle route does not pass through this probe: IOPresentment
finds its objects by class, and the wrangler found the service whenever it was published.

**What Metal's base class answers for `newTextureWithSurface:buffer:`: nil** *(read)*. It is the texture on a
surface of the older kind, CoreDisplay's legacy display surface among them, when that is an accelerator's and
not memory. On the path this machine takes it is not asked.

**Could an experiment decide it instead?** It could be watched: a WindowServer started with a device that is
not headless, its log read, the screen looked at. The reading says what would be seen (Metal mode, this display
in software, the same picture), and the watching costs a login session, because WindowServer starts only at boot
or after it has ended, and its end is the end of every program in the session. It is in
[the plan](#the-original-plan-at-0100) for what it would show besides.

### The kernel side

What an accelerator is to this macOS, from IOAcceleratorFamily2 487.4.3, IOGraphicsFamily 600, IOSurface
393.5.8, IOGPUFamily 130.16.4 and Apple's own drivers in the same collection (Intel KBL and ICL, AMD X5000 and
X6000, and `AppleParavirtGPU`, the driver of a Mac in a virtual machine and the smallest of them). All *(read)*
unless marked; none of it was run. Where the reference is the source it is said: it built such an accelerator
for macOS 15 and 26 against headers it reconstructed.

- **The class.** An accelerator WindowServer composites through is a subclass of `IOGraphicsAccelerator2`:
  3,544 bytes, 350 virtual methods, 84 of them the family's own, **17 pure**: a stamp memory, an event machine,
  two GPU tasks, the config, set-up and tear-down of the device, a display machine, and one `new...` each for GL,
  CL, 2D and video contexts, surfaces, system and video memory, resources and memory maps. Behind those stand
  nine more family classes a driver must subclass (24 pure methods: the event machine's stamps and barriers, a
  memory map's GPU page tables, video memory's physical segments, a resource's paging and aperture, a channel's
  submit and reset), and four it needs to run a queue and show a frame (display pipe, command queue, the shared
  object and its client). The family has 61 such classes in all, and Apple ships no headers for them.
- **How large Apple's are.** `AppleParavirtGPU`: 16 family classes subclassed, 113 methods overridden, 77,672
  bytes of code with its framebuffer; it has no surface, GL, CL or video class. Intel KBL: 21 classes, 206
  overrides, 551,934 bytes. AMD X6000: 24, 281, 1,055,470. The reference *(its own numbers)*: 14 classes,
  3,214 lines for the accelerator, 1,575 lines of headers written from the binaries.
- **User clients are the family's.** `IOGraphicsAccelerator2::newUserClient` answers twelve types (surface, GL,
  2D, video and CL contexts, display pipe, device, shared, command queue, GL drawable, Metal surface, memory
  info) with about 116 selectors; a driver writes none of them, its part is behind them. Who opens what: Metal's
  `MTLIOAccelDevice` the device, shared, command queue and drawable clients (5, 6, 8, 9); IOPresentment the
  display pipe (4), and it alone; CoreDisplay and SkyLight the surface clients (0 and 0x20) through IOKit's
  `IOAccel...Surface` functions, and `IOAccelFindAccelerator`. The display pipe is given to a client only if it
  holds an entitlement that WindowServer's signature has.
- **This project's device opens none of them.** It is a class on `_MTLDevice`, not on `MTLIOAccelDevice`, and
  talks to `ArcXeUserClient`. Nothing read in Core Animation, SkyLight or CoreDisplay tests a device's class
  (no `isKindOfClass:`, no `respondsToSelector:` on Metal objects in the server's code); what an
  `MTLIOAccelDevice` adds for them is the methods of the table above that are "not there" *(read for the
  absence; whether one of them reads a device's instance variables directly was not looked for)*.
- **What a driver publishes.** Personalities on the `IOPCIDevice` in the match category `IOAccelerator`, with
  `MetalPluginName` (and for some `MetalPluginClassName`), `IOGLBundleName`, `IODVDBundleName`,
  `IOVARendererID`, `IOCFPlugInTypes` (the 2D plug-in), `IOAccelDisplayPipeCapabilities`, counters' and video
  codecs' keys. At start the family sets on the accelerator `IOAccelRevision` 2, `AccelCaps`, `IOCFPlugInTypes`,
  the statistics and `Removable`. AMD's and the virtual machine's accelerators are made by an object on the PCI
  device (a subclass of `AppleGraphicsDeviceControl`) when it is told to; the one that tells it is the kernel's
  GPU wrangler *(inferred from the wrangler's strings and imports and from the virtual machine's handler)*.
- **The tie between framebuffer and accelerator is made by the family, not by the framebuffer.**
  `IOAccelDisplayPipe::init` writes on the `IOFramebuffer` `IOAccelTypes` (the accelerator's path in the
  registry), `IOAccelIndex`, `IOAccelRevision` and `IOCFPlugInTypes` and registers for its notifications (mode
  changes, sleep and wake, power). IOKit's `IOAccelFindAccelerator` reads exactly those. It begins in
  IOGraphicsFamily: `IOFramebuffer::open()` looks below the framebuffer's `IOPCIDevice` for any service that is
  an `IOAccelerator` and calls its `requestProbe`, once for a controller; the family's answer is to have its
  display machine look for the framebuffers under that same PCI device and make a pipe for each. So both must
  hang under one PCI device (`ArcXe` and the firmware framebuffer do, and so would `ArcXeFB`), and the
  accelerator must be there when the framebuffer is first opened, or the driver calls its display machine
  itself, as the reference does. The once-only mark is never cleared
  ([the route to the screen](#the-route-to-the-screen)).
- **What the family asks of a framebuffer**: its current mode and pixel information, the blank interrupt
  (`registerForInterruptType` with `'vbl '`, `setInterruptState`), and the notifications. No cursor. And the
  pipe's transaction methods are empty in the family: putting a surface on a plane of the display is the
  driver's, with its display engine.
- **IOSurface needs no accelerator** *(read, and run:* 213 surfaces and no device cache on the machine as it
  is*)*. It is in the boot collection and links no graphics family. To it an accelerator is a pointer with an
  ID, and one class, `IOSurfaceDeviceCache`, through whose callback it tells the accelerator to page a surface
  off, sync it, or wait. A surface becomes a GPU resource when the shared client's `new_resource` looks it up
  by its ID and the driver's resource class is made on the surface's own memory, or as a copy in video memory.
  That class is where "a surface is the card's memory" would live.
- **IOGPUFamily**, on which Apple-silicon drivers are built, is there as x86_64 code, kernel and user space
  (53 classes, `IOGPU` a subclass of `IOAccelerator` with 49 methods of its own, 10 pure, no display pipe), and
  nothing x86_64 in either collection uses it. Every x86_64 GPU driver Apple ships in this macOS is built on
  IOAcceleratorFamily2. Whether a driver on IOGPUFamily could work there was not looked into.

**What ArcXe has of this, and what is missing.**

| Piece | ArcXe today | Missing, and how large |
|---|---|---|
| The accelerator object | `ArcXeAccelerator`: an `IOAccelerator` (the family's base, which adds nothing to `IOService`) with two properties, no method, no user client, under `ArcXe` and so under the card's PCI device; there only on request | for the long route: a subclass of `IOGraphicsAccelerator2` with the nine classes behind its 17 pure methods and the four for a queue and a pipe. **Large**: Apple's smallest is 16 classes and 113 overrides, against headers that have to be written from the binaries first |
| User clients | `ArcXeUserClient` (Linux's `xe` calls), which the Metal driver uses through Mesa | for the long route none to write for the family's: the work is the classes behind them. For the middle route one of the project's own: type 4, six selectors, one message back ([the route to the screen](#the-route-to-the-screen)) |
| The tie to the framebuffer | none; the GPU wrangler names the service as the GPU's accelerator while it is published *(run)* | nothing in a framebuffer; a matter of order (there before the framebuffer's first open, or the driver's own call), once there is a display machine |
| Display pipe | none | the long route: the pipe's transaction, a surface onto the card's plane. **Large**, because it is the display engine (below). The middle route: a pipe of the project's own that copies the surface into the firmware framebuffer's memory. **Medium**, and all or nothing at WindowServer's start |
| IOSurface | a surface's pages are given to the card as a buffer, copied each way, into the card only when the surface has changed ([the cost of a frame](#the-cost-of-a-frame)) | a resource class on a surface's memory, inside the accelerator above |
| AGDC | none | an `AppleGraphicsDeviceControl` subclass (10 methods of the class's own, one pure): **needed for any display pipe**, the middle route's too; what is asked of it is in [the route to the screen](#the-route-to-the-screen), what the kernel does with a new one was not read |
| The framebuffer | `IONDRVFramebuffer`, Apple's, on the firmware's picture | see `ArcXeFB` |

**`ArcXeFB` today, and what it would have to become.** Today (section 3): 408 lines, an `IOFramebuffer` on the
card's PCI device that adopts the firmware's picture after two checks, with one mode, a 60 Hz timer for the
blank, a software cursor, no EDID, no sleep; 28 of `IOFramebuffer`'s 79 virtual methods; never run on a card.
For the tie it is in the right place and has the calls the family makes. What Apple's framebuffers have and it
has not *(read:* what `IONDRVFramebuffer`, Intel's and AMD's all override, 42 to 57 methods*)*: more than one
mode and detailed timings, EDID (`hasDDCConnect`, `getDDCBlock`, or sense and I2C), a `setDisplayMode` that sets
one, a hardware cursor, the blank from the card's interrupt, connection changes, power states and wake, gamma,
`IOFBDependentID` and `IOFBDependentIndex`. Behind every one of those is the card's display engine, which
ArcXe does not touch: mode setting ported from Linux's i915 display code is the **largest** single piece left in
the project (the reference's framebuffer is 5,546 lines on top of the vendor's own modeset code).

### The middle route, read to its end

What "[the route to the screen](#the-route-to-the-screen)" left unread, read before anything of the pipe was built
*(the readings in full, with image, function and offset for each step: `arcxe-pipe1-agdc-kernel-findings.md`,
`arcxe-pipe1-iosurface-findings.md`, `arcxe-pipe1-selectors-findings.md`, `arcxe-pipe1-cursor-gamma-sleep-findings.md`
in the stage's notes; the base class, Apple's smallest object of it and the attribute filter were read a second
time by the session that wrote the code)*. Nothing in this subsection was run except where it says so. The
question that had to be answered first: **can a new AGDC object take the picture away on this machine? From the
kernel paths read: no, under three conditions, each of which the object can meet by itself.** What can go wrong in
the kernel is not a dark screen but a panic, in the cases named below, and each of them is avoided by how the
object is made.

**The class** *(read: `AppleGraphicsDeviceControl` 8.1.12; its vtable against the SDK's `IOService`)*. A subclass
of `IOService`, 0x110 bytes (`IOService` is 0x88 in the kernel and in the SDK), abstract. 276 virtual slots:
`IOService`'s 266 (the SDK the kext is built with has the same 266, checked by compiling a subclass), then ten of
its own: slot 266, pure, the vendor's attribute method (an attribute number, bytes in and their size, bytes out
and a pointer to their size, the user client's argument block or nothing); slot 267, the same with the class's
own client record as last argument, whose base version calls 266; eight reserved. It overrides `start`, `stop`,
`terminate`, `message` and `newUserClient`. The kext exports all of it by name (64 function symbols, none
private) and declares a compatible version (1.0.0), so another kext can name it as a library: a missing or
changed symbol is then a kext that does not link, not a wrong call.

**What the base class does with a new object** *(read: `start`, `stop`, `terminate`, `doPlugin_Command`,
`newUserClient`, `filtered_doDeviceAttribute`)*:

- `start` asks the object itself, through slot 267, attribute 1 with 0x2c bytes for the answer and, if the answer
  says class 1 or 2, attribute 0x980 with 0xdc, and ignores both results; waits for an `AppleGPUWrangler` service
  without a time limit (there is one on this machine since boot *(run)*); copies the two answers into a table of
  sixteen; tells the class's registered plug-ins "new object" (the one on this machine, the display-metrics
  plug-in, returns at once for that); sets `IOUserClientClass` if the object has none; and **registers the
  service itself**. So the object must be able to answer before `start` is called, and whoever starts it has
  published it.
- **Attribute 0x980 names objects, not IDs, inside the kernel.** At +0x34 the GPU's PCI device or nothing, from
  +0x3c the framebuffers: pointers to the registry entries. For a caller that comes through the class's user
  client the base class's filter replaces each by its registry ID before the answer leaves (the first eight
  framebuffers); kernel callers get the pointers. An object that put IDs there, as stage 18's table had it from
  the user side, would have the kernel call a method on a number: a panic at the first question from user space.
- `terminate` **refuses** while the object's provider is alive and the card is not in a Thunderbolt enclosure. An
  object of the class can only be taken away with its provider, or by a subclass that overrides `terminate` and
  calls `IOService`'s. `stop` tells the plug-ins, clears the table's entry and goes on to `IOService`'s.
- `newUserClient` makes the client class the property names and lets a task in that holds
  `com.apple.private.applegraphicsdevicecontrol` or `com.apple.private.gpuwrangler` (WindowServer has the second).
  A subclass that overrides it decides for itself.

**Who else reacts** *(read; the search for reactors went by class-name strings, imports and personalities over
both kernel collections and every kext property list on the disk, so a kext that reaches the class without naming
it would not have been found)*:

| Who | What it does when an object of the class appears | What keeps it from the display |
|---|---|---|
| **The GPU wrangler** (it hears of every published service) | asks attribute 1; for class 1, 2 or 7 finds the GPU's record through the PCI device above the object, keeps a retained pointer, and asks **attribute 3** for four bytes. Only if bits 0 and 1 come back does the object become the record's control object and get the start signal (attribute 3 set to `InitFlags`, 7 here), on which Apple's objects make their framebuffers and their accelerator | **the object refuses attribute 3**: the wrangler stops there. Its one call into a framebuffer is in a step that runs once for a GPU and ran for this one at boot; the AGDC path does not queue it again |
| **AppleGraphicsDevicePolicy** (the only personality matched on the class) | its `probe` reads the object's property `NeedsPolicyDriver`: a boolean false and it declines. Without the property its `start` asks 0x980, 0x941 and 1 and gives up when fewer than two framebuffers are listed; with two or more it would stay and apply a configuration by board ID | **the property, set to false before `start`** (Apple's own object inside that kext does the same, and so does the wrangler, which is why the policy kext has no object in this machine's registry *(run)*). Behind that, one framebuffer |
| **AppleGraphicsPowerManagement** | compares the name of the object's **parent** with `IGPU` and `GFX0`; on a match it keeps a pointer to the object that it never retains and never clears, and calls it on power-limit changes | **the object hangs under `ArcXe`**, not directly under `GFX0`: no match, nothing kept. Directly under the PCI device, taking the object away would leave that pointer behind: a panic later |
| the display-metrics plug-in | nothing on arrival or departure | |
| `IOFramebuffer::attach` | names the class only for a card in a Thunderbolt enclosure | |

And when the object goes: the wrangler drops its pointers (it has a notification for that) and calls nothing;
the policy kext and the plug-in do nothing; the power-management kext has nothing to forget if it kept nothing.

**`agdpmod=pikera`** *(read: WhateverGreen's source on GitHub, `kern_weg.cpp` and `kern_weg.hpp`, as web pages;
the kext's property list and strings on the machine)*. It is a patch WhateverGreen applies to
AppleGraphicsDevicePolicy when that kext is loaded, unconditionally when given as a boot argument: the string
`board-id` in it becomes `board-ix`, so the policy kext finds no board ID and uses its configuration `Default`,
which does nothing, instead of the one its table has for this machine's board (`Mac-AA95B1DDAB278B95`:
`Config3`, which is a policy for `GFX0`'s outputs and unloads the processor's GPU). On disk the string is
unpatched; whether the loaded copy is patched cannot be seen without a debugger on the kernel, and nothing shows
either way because the policy kext has never started on this boot *(run: no object of its class, no line of its
in the log)*. For this stage it does not matter: with the property above the policy kext declines before it
looks at any board ID.

**What is not known**: what user space does when the object appears (the object lets no task open it, so to
IOPresentment it is an AGDC service that cannot be opened, which its map passes over *(read in stage 18)*; that
no process of the desktop reacts was then seen, [below](#the-pipe-built-and-kept-switched-off)); whether Lilu or
WhateverGreen route any function of these kexts elsewhere in memory; the policy kext after a successful start
(only its call surface was read).

**The four attributes, from a producer** *(read: the control object of the GPU of a Mac in a virtual machine,
`AppleParavirtGPUControl`, and its framebuffer; the smallest of Apple's)*. Stage 18 had what user space reads;
this is what one of Apple's own objects writes, and the kext's answers are these, field for field, with the
card's values:

| Attribute | Layout | The kext's answer |
|---|---|---|
| 1 (0x2c out) | +0 a version word; +4 a name, 32 bytes; +0x24 the PCI IDs, vendor in the low half; +0x28 the class (1 and 2 are GPUs to user space; CoreDisplay takes an answer of class 1 for "the" AGDC service it sends the display policy to) | 0x10000, "ArcXe", 0x56a18086, class 2 |
| 0x980 (0xdc out) | +0 four 64-bit masks with a bit for each framebuffer, from bit 1; +0x20 five counts; +0x34 the PCI device; +0x3c up to twenty framebuffers (objects in the kernel, IDs outside) | masks 2, counts 1, the card, the firmware framebuffer |
| 0x921 (0xb0 in and out) | +8 a word whose bit 0 makes user space ask for link capabilities; +0x1c, +0x20 a width and height; +0x2c a pixel clock; +0x44, +0x48 active and blanking of a line; +0x54, +0x58 of the frame; +0x84 a word (1 in Apple's) | 1; 2560 x 1440 in both places; no clock (user space then takes 60 Hz), no blanking; 1 |
| 0x711 (0x196c in and out) | +0 which framebuffer, +4 the kind, +8 how many entries, entries from +0xc. Kind 0x10, a plane, is 0x32c bytes: +0 flags, +4 blending, +0x1c a count and from +0x24 records of 0x20 bytes, +0x1a4 a second count and from +0x1ac its records. A record: four numbers and at +0x10 the format bits | one plane; one record in each list: 1440, 2560, 1440, 2560 (Apple's object puts its mode's lines and columns there in that order; what the four mean to user space was not decoded), format bit 16, which user space takes for BGRA. The other fifteen kinds refused |

**IOSurface** *(read: IOSurface 393.5.8 and how IOAcceleratorFamily2 uses it; run: a small program of the
reading's own for `IOSurfaceBindAccel`)*. Everything a copy needs is an exported, non-virtual function, and the
kext declares a compatible version, so a kext links it as Apple's drivers do. `IOSurfaceRoot::lookupSurface(ID,
task)` gives the surface with one reference for the caller, or nothing for an ID that is not there or not that
task's (the task is the pipe client's: the kernel's own finds none of WindowServer's surfaces). The reference
alone keeps the object and its memory after user space lets go, so "a surface freed before its transaction ends"
is either a surface that is not found, or one that stays until the pipe releases it. Its memory is a descriptor
that is pageable and has to be wired around the copy (`prepare`, `complete`); a surface whose task's memory has
gone fails there. A row of plane 0 is at the surface's aligned offset plus the plane's offset plus the row times
bytes per row. **An accelerator ID that IOSurface did not hand out does nothing**: it keeps no table of them,
`IOSurfaceBindAccel` returned 0 for every number tried and does not enter the kernel for a surface without a
device cache. So selector 0 answers 0.

**The six selectors, the block and the message, where stage 18 left them open** *(read: IOAccelerator.framework,
IOPresentment, CoreDisplay, IOAcceleratorFamily2, Intel's and AMD's drivers)*:

- Selector 2's answer is asked for with room for 0x4000 bytes, so IOKit hands the kernel a memory descriptor and
  not a buffer; the text is read as a C string. A key's value must be a boolean or a number (a string there ends
  the process *(run, in a program of the reading's own)*).
- Selector 3: of the 0x18 bytes user space sets one 32-bit word, at +0x10 (1: transactions); the rest is its
  stack. The reference IOKit hands over is used as it came for every message.
- The block's mask can carry seven bits: planes 0 and 1, the time (bit 8), and a pipe scaler (4), a colour matrix
  (6), rotation (11) and blanking extensions (16), which are the two words at +0x108. A plain frame is 0x101.
  Rectangles are four 32-bit floats: x, y, width, height; a plain frame's source is the whole surface and its
  destination the whole end point. The time is in mach absolute time units and never 0.
- Selector 9's 0xc bytes: the ID, flags, a time in milliseconds. Flags: the level in bits 0 and 1 (1 active: it
  is the frame shown; 2 complete: a later one has taken its place), bit 2 do not wait, bit 3 say the state. An ID
  never handed out is an error; "not yet" is 0xE00002D6.
- The message: exactly eleven numbers, the token first, the ID in the high half of the second and a status in its
  low half, completion time in the fourth, the type in the ninth (1 done, 8 failed; the framework requires bit
  0, 1 or 3 and a token that is not 0, **anything else is an assertion that ends WindowServer**), 0 in the
  seventh unless blank times follow. One message for each transaction with a token, never two: the token is a
  block that is released after it is called. In order. It may be sent from inside selector 8. CoreDisplay never
  sees the type; a failure reaches it as the status.

**How a pipe learns that the card has finished the surface: it must ask the driver** *(read: SkyLight's
`CompositorMetal`, CoreDisplay's `Display::Present` and `IOPTransaction::Submit`, the frameworks' function
lists)*. SkyLight ends its compositing with `commitAndWaitUntilSubmitted` (then `waitUntilScheduled` if that
says no) and presents; CoreDisplay's own passes commit and wait until scheduled. Nobody waits for completion,
and nothing travels with the frame that a kernel object could wait on: no event, no fence, only the surface's
ID. IOSurface has one statement of "somebody is still writing this" that the kernel can read, a list of write
transactions tied to shared events, but only user space puts anything on it and on this machine nothing does
*(run: no transaction and no shared event object alive)*. Apple's family knows because the surface is a resource
of the driver's own. With this project's Metal driver a surface's memory holds a frame only when the driver has
brought it back from the card, after completion. So the driver says it: a mark on the surface's ID from inside
`commit` until the surface holds the result, and the pipe makes a transaction wait while its surface is marked
([below](#the-pipe-built-and-kept-switched-off)).

**The cursor, gamma, sleep and wake, mode changes, once a display has a pipe** *(read: CoreDisplay, SkyLight,
IOGraphicsFamily, IONDRVSupport; none of it run; a verdict for a first boot with a copying pipe)*:

| | What happens | For a copying pipe |
|---|---|---|
| Cursor | **(corrected 2026-11-29, by eye and by a second reading, of 26.7.3)** a framebuffer that answers "no hardware cursor" gets IOFramebuffer's software cursor, drawn by the kernel into the screen's memory, and CoreDisplay tells SkyLight "the cursor is in the framebuffer" (`CGXMPHardwareCursorActive` from `hardwareCursorCapable`/`Active` in the shared memory): nobody composites a pointer into a frame, except in a scaled accelerator-backed mode (`gAcceleratorBackedModeForcingSWCursor`) | **every copied frame paints the pointer over.** Since ArcXeFB 0.4.0 the framebuffer answers as a hardware cursor and composites the pointer itself, and the pipe's copy writes the pointer's rows with it on them (`kexts/ArcXe/arcxe_cursor.h`) |
| Gamma and colour | with a plane that takes BGRA and no gamma, matrix or linearization kind, CoreDisplay does colour in its own Metal pass and puts that pass's BGRA output on plane 0; selectors 5, 6, 7, 10, 11 never come. Today the firmware framebuffer accepts a gamma table and drops it; under a pipe the table starts to be applied, by CoreDisplay | nothing to do; the colours on the screen may change with the first frame |
| Sleep, wake, WindowServer's end | CoreDisplay waits for its transactions and asks 0x921 and 0x711 again at every wake and rebuild; a WindowServer that ends closes the client with transactions outstanding | **must be right before a pipe is shown**: every transaction completed, also while the display sleeps; the same answers every time; a close in the middle and a reopen survived |
| Mode changes | still through `IOFramebuffer`; with one mode, 0x921 is asked again and must say the same; transactions that carry no surface occur | complete them |
| The watchdog | a display whose transactions do not complete is reported stuck (logged; what follows was not read) | the same rule |
| Frame pacing | 30 frames a second as today unless the message carries blank times | wrong and survivable |
| Screen capture | unaffected | |

### The pipe, built and kept switched off

ArcXe 0.10.0 has the kernel side of the middle route. Nothing of it exists unless it is asked for, WindowServer
cannot meet it, and it copies to a surface the test names, not to the screen.

**The switch.** One key of `/Library/ArcXe/config`, `pipe=1`, read at a bring-up. The rule is the accelerator
service's (section 8), kept a second time: the bring-up must have been asked for by hand and must have ended
serving; a run at boot allows nothing whatever the config says; every bring-up, and the driver's stop, take
everything away first.

| With `pipe=1` | How | Without it |
|---|---|---|
| the AGDC object | `sudo sysctl debug.arcxe_agdc=<seconds>` makes it for that long (an hour at most), `=0` takes it away; a timer of the kext's does when the time is up | the sysctl is refused ("Operation not permitted") |
| the pipe's client | the accelerator (`metal=1` and `debug.arcxe_metal`, as before) answers `IOServiceOpen` type 4, to root's processes, four at most | the accelerator answers as an accelerator without user clients, as in 0.9.0 |
| the door | two selectors of the driver's own user client: an attribute of the AGDC object (root), a mark on a surface | "unsupported" |

`ioreg -r -c ArcXe`: the property `ArcXePipe` says what is allowed, what is there and what happened (what the
object was asked, clients opened, transactions begun, ended, completed, failed, messages, waits for the card,
marks).

**The class header** (`kexts/ArcXe/arcxe_agdc_class.h`). `AppleGraphicsDeviceControl` declared in the project's
own words from the reading above: a subclass of `IOService` with 0x88 bytes of members that the header does not
name, the five methods the class replaces, the pure attribute method, its companion and eight reserved slots,
in that order, and the three plain methods a kernel caller uses. The kext names Apple's kext as a library
(`com.apple.AppleGraphicsDeviceControl`, and `com.apple.iokit.IOSurface` for the surface functions), so a
system that lacks one of the symbols does not link the kext at all. And before an object is made,
`arcxe_agdc_class_check()` compares the header with the class the running kernel has, without calling
anything: the class's size, that it sits directly on `IOService` and `IOService` is the SDK's size, and in the
class's own table of virtual methods (an exported symbol) that `start`, `stop`, `terminate`, `message` and
`newUserClient` are at `IOService`'s slots, that slot 266 is the pure-virtual stub, 267 the companion, 268 and
275 the first and the last reserved one. A kernel whose class is not this one gets no object and a line in the
log. The kext's own table was looked at in the built binary: its slots are those *(run: the build's symbols and
relocations)*.

**The object** (`ArcXeGraphicsDeviceControl`). What it answers is plain C (`kexts/ArcXe/arcxe_pipe.h`,
`arcxe_agdc_attribute`): the four attributes as the table above has them, for the mode the last bring-up read
from the display engine's registers (nothing is asked of the running framebuffer), and "unsupported" for
everything else, the wrangler's attribute 3 first of all. What it is, is what the reading asks: `NeedsPolicyDriver`
= false set before Apple's `start`; a child of `ArcXe`; the card and the firmware framebuffer held as objects
for attribute 0x980 for as long as the object lives; `newUserClient` that lets nobody in (Apple's would let
WindowServer in); `terminate` that goes to `IOService`'s, so that the object can be taken away; and everything
it needs kept in itself, because the wrangler holds a reference of its own for a moment after the object has
gone.

**The pipe's client** (`ArcXePipeClient`, on `ArcXeAccelerator`). The six selectors and the message, plain C
again (`arcxe_pipe_*`): selector 0 takes index 0 and answers 0; selector 2 writes the two keys as serialized
text into the memory descriptor IOKit hands over; selector 3 keeps the reference for the messages; selector 4
hands out IDs that count up, one transaction open at a time; selector 8 takes the block and queues the
transaction (eight at most); selector 9 answers "active", "complete", "not yet" or the state. The copy and the
message are a worker's (a thread call), never selector 8's: the oldest transaction first; the surface found by
its ID for the client's task, wired, mapped, copied row by row into the destination's rectangle, released; then
the eleven words. **What the pipe cannot do it says by the transaction's own message**, type 8 with a reason in
the status: a scaler, a matrix, rotation or blanking extensions asked for, a second plane, a surface of the
older kind, a surface that is not there or not BGRA or protected, a rectangle outside its surface, source and
destination of different sizes, no destination. A block that is no block (its size, its ID) is refused at the
call. One message for each transaction that had a token, none without, none twice.

**The destination** in this stage is a surface the client names with a selector of the project's own
(`0x41580001`). The firmware framebuffer is the stage that shows a pipe to WindowServer; nothing in 0.10.0
knows where it is.

**Marks: how the pipe waits for the card.** The driver's word, as the reading found it must be: the Metal
driver marks a surface's ID from inside `commit` for every surface the command buffer writes and takes the mark
off when the command buffer has ended and the surface holds what was drawn (`metal/driver/axm_pipe.c`, through
the door; only if the kext's `ArcXePipe` says the pipe is allowed when the device is made, and then over a
connection of its own). A transaction whose surface is marked stays where it is in the queue, and so does
everything behind it, until the mark goes or a quarter of a second has passed: a late frame is better than a
pipe that stands still. Marks belong to the process that made them and go with it.

**The door.** The AGDC class's user client is for a task with an entitlement of Apple's, and this object lets
nobody in, so the test program reaches the attributes through `ArcXeUserClient`: selector `0x41580010`, root
only. It asks through Apple's base class as a caller in the kernel does (`doDeviceAttribute`: the class's
filter, then the object), or, with a flag, the object's method alone, so that both ways can be compared; and
it turns the objects attribute 0x980 names into registry IDs before the answer leaves, as Apple's base class
does for its own clients. No entitlement was claimed and nobody was asked for one.

**On the model** (`tests/host/mock_os.c`, `tests/host/test_pipe.h`). The model has what the pipe touches
outside itself: Apple's base class (its two questions at `start`, its table of sixteen, its user client with
the entitlement and the conversion of 0x980), a registry for the object with a timer, IOSurface (surfaces with
an ID, an owning task and memory that stays while anybody holds it and is poisoned when it goes), a port for
the messages, and the presentation code's question "has this framebuffer a pipe?" step by step. The tests:
the four answers byte for byte and what is refused; the switch; who gets as far as a pipe (in this stage only
root's test program through the door; WindowServer's way ends at an object that does not open); the copy with
every rectangle that must be refused and numbers chosen to wrap; a client's life through the six selectors;
marks; two clients; a client that dies with transactions waiting; a surface freed between selector 8 and the
copy. The undefined-behaviour sanitizer found one thing in the copy on the first run: a dirty rectangle's far
edge computed by an addition that could wrap.

*Bug injection* over the pipe's plain C (`arcxe_pipe.h`): 144 bugs, one at a time, in a copy of the header. The
first run: 136 fail checks, 3 end the tests (the sanitizer twice, tests that never end once), 5 survive. Three
of the five were gaps in the tests and got a check each (a dirty rectangle that begins inside and is longer
than can be counted; a dying process's marks taking another's with them; an end without a begin whose block
names ID 0); the other two change nothing that can be observed and are marked so (a slot cleared that is
already not an open transaction; a loop condition that closing a client has already made false). The list:
`arcxe-pipe1-bug-injection.txt` in the stage's notes.

**On the card** *(run; A750, macOS 26.6.1, ArcXe 0.10.0, 2026-11-16, the owner at the screen and a yes for
each first time; `tests/metal/run_pipe.sh`, which looks at the desktop's processes four times a second and
takes everything away at the first change; numbers in `arcxe-pipe1-results-a750.txt`)*.

*The boot.* One reboot, up at the first attempt; the kernel linked the kext against Apple's two kexts
(`kmutil showloaded`: 0.10.0 with the installed binary's UUID, its libraries AppleGraphicsDeviceControl and
IOSurface among them). At boot nothing of the pipe exists.

*The key off.* Levels 1 to 8 three times each, `arcxe-client` (56 checks), `arcxe-client --anv` (72; three at
once 68 each), `arcxe-vk` (126) with the rebuilt Mesa and with stage 18's: as on 0.9.0, memory back at its
start. `debug.arcxe_agdc` is refused ("Operation not permitted"), and the published accelerator answers type 4
as an accelerator without user clients does (0xe00002c7).

*The AGDC object alone, twenty seconds.* It appeared under `ArcXe` with `NeedsPolicyDriver` = No; the class had
two objects instead of one. **The kernel did what the reading said, and nothing else that could be seen**: the
object was asked attribute 1 twice (Apple's `start`, the wrangler), 0x980 once (`start`) and attribute 3 once
(the wrangler's start signal, refused), and nothing after that for the rest of the twenty seconds; the
wrangler's record of the card counted one object more (2 to 3) with its control object still 0 and its flags
unchanged; no object of AppleGraphicsDevicePolicy appeared. Taken away: one object of the class again, the
wrangler's count back at 2. WindowServer, Dock, Finder, loginwindow, SystemUIServer and ControlCenter were the
same processes throughout, WindowServer logged nothing about it, the picture stayed, no report was written.

*The pipe, with the test program as root in the presentation code's part* (`arcxe-metal --only pipe`; 155
checks, none failed; the first run of it failed ten, all in the test itself: it had taken the processor GPU's
firmware framebuffer for the card's, and its fragment shader had a mistake):

| Case | What was shown |
|---|---|
| `pipe.map` | the object is of the class, it and the accelerator are filed under the card (the first parent with a display class code), its parent is `ArcXe`; it lets no task open it (0xe00002e2 for the test program as root); attribute 1 says a GPU of class 2, Intel's; 0x980 lists the card's own firmware framebuffer by its registry ID and names the card, with no kernel address in the answer; 0x921 gives 2560 x 1440 and no clock; of 0x711's sixteen kinds one is answered (one plane, BGRA) and fifteen refused, the same bytes through Apple's base class as from the object itself; attribute 3 and seven others refused. The accelerator answers type 4, takes index 0, gives the two keys as text that unserializes to a dictionary of exactly two true values, is closed and opened again with a port; the eight selectors it has not are "unsupported". **Apple's own `IOAccelDisplayPipeCreate` and `IOAccelDisplayPipeCopyCapabilities` (IOAccelerator.framework) make a pipe on it and read the two keys** |
| `pipe.frame` | the card draws a picture through the Metal driver into an IOSurface of 2560 x 1440 (every pixel computed by a shader from its position; the surface holds it exactly, and the texture reads back the same); the transaction (selector 4, selector 8 with the block a plain frame has) is answered by one message of eleven words: the token, the ID, type 1, no blank times, a completion time on the system's clock; **the destination holds the frame, all 3,686,400 pixels**; a second frame; one without a token is copied and gets no message |
| `pipe.rects` | a part of a surface to a place in another, and a dirty rectangle, write exactly their pixels; eleven things the pipe has not (a scaler, a matrix, rotation, blanking extensions, an older surface, surface 0, a surface that is not there, scaling twice, a rectangle over the edge, half a pixel) and a second plane are each refused by the transaction's own message, type 8 with the reason, and write nothing; an end without a begin, a second begin, another ID, another size are refused at the call |
| `pipe.wait` | selector 9: never handed out, queued, "not yet" after the time asked, active, complete only after the next frame, and the states a query gives |
| `pipe.busy` | a frame whose shader keeps the card busy, presented as a compositor presents (after `waitUntilScheduled`, 0.3 ms after the commit): **the pipe waited for the driver's mark and answered when the card was done (20.8 ms); the destination held the new frame, every pixel.** The control, without the driver's marks: the pipe answered at once and 3,601,648 of the destination's 3,686,400 pixels were not the new frame |
| `pipe.many` | 300 transactions of 2560 x 1440, each answered by its own message in order, the destination right after each: **8.2 ms each** (the two calls, finding, wiring and mapping both surfaces, the copy, the message); eight at once answered in order |
| `pipe.two` | two clients in this process and one in a second process, 200 transactions each at the same time, each answered to the client that made it; four clients are taken, a fifth is "busy" |
| `pipe.kill` | a second process killed (SIGKILL) three times with eight transactions waiting and one begun: this process's transactions were answered throughout, no message of the dead reached it, the dead processes' clients were gone |
| `pipe.freed` | 40 transactions whose surface was freed before the end, or while the transaction waited for a mark: each answered, type 8, "no surface", nothing written; the destination freed: the transaction says so, and the pipe goes on with a new one |

A process that is not root's is refused a client (0xe00002c1). While all of it ran the wrangler named the
accelerator for the card and counted the object, as before; nothing was copied to the screen; the desktop's
processes were the same, WindowServer's log had no line about a pipe, an AGDC object or an accelerator, the
gate gave a Metal device to the test program only, the driver's memory was back at its starting value, and no
crash, hang or panic report was written.

*With the key off, the Metal regression* of section 8 (`run_metal.sh`, `run_parts.sh`, `run_broad.sh`,
`run_compositor.sh`, `run_server.sh`) on 0.10.0 with the new bundle. In the stage's own run `run_compositor.sh`
failed 6 of its 150 checks, all "the tree drawn again gives the same bytes", and `run_pipe.sh off` one, which
was the script's (it took the kext's counts, which run from the boot, for counts of the run). Both were taken up
after the stage: the 6 were the test's, which compared frames Core Animation was still drawing two ways
([Core Animation's own pipelines](#core-animations-own-pipelines)); the script compares the counts before and
after now. **The whole key-off regression on the final build** *(run, through the loader, the service published
only while a part ran)*: `run_pipe.sh off` passed (the object refused, no type 4, the kext made no object and
opened no client); `run_server.sh` 174 checks; `run_compositor.sh` 223, the part again in the regression's
state 223 (4 cases waited for Core Animation's pipelines), with Mesa's assertions 221, none failed; `run_parts.sh`
every part 2,603, frameworks 39, layer 252 three ways, the lost device, killed processes, the debug bundle,
none failed; `run_metal.sh` passed and both `run_broad.sh` ran; the host tests 101,705 on the machine with the card
and 101,469 here; `arcxe-client` 56, `--anv` 72 (three at once 68 each), `arcxe-vk` 126. Against Apple's
device: the compositor 24 cases, 3 equal, 20 within tolerance, 1 known, none failed (its record is stage 18's
byte for byte); the parts 822 results, 767 equal, 55 within, none failed; the server's 83, 50 equal, 33 within;
Core Image 239 of 244, Metal Performance Shaders 123 of 123, SceneKit 70 of 72, SpriteKit 41 and one known. The
desktop's processes were the same throughout, the driver's memory came back after each script, no report was
written, and the machine was left at `level=2`, `auto=0`, nothing published.

**What it does not show.** IOPresentment's and CoreDisplay's own code has not met the pipe: the test program
sends what they were read to send, and two of Apple's own functions were run against it. Not shown either: the
plane record's four numbers accepted by CoreDisplay; a transaction every sixtieth of a second for hours; sleep
and wake with the object there; the copy into the framebuffer. And a frame costs 8.2 ms in the pipe as it is,
most of it finding and mapping two surfaces of 14.7 MB anew for every transaction: a pipe that is shown will
have to keep its mappings.

### Frames shown where they were drawn

ArcXe 0.22.0 (with ArcXeFB 0.8.0 and the Metal bundle of the same source), behind one key of
`/Library/ArcXe/config`, `display-flip=1`, which is off unless asked for. *(On `main` and in release 0.22.0; run on
one PC.)*

**What a frame cost.** The pipe above copies. And before the pipe's copy there is another: a texture on an
IOSurface has an image of its own on the card, and a command buffer that wrote it ends with the card's copy of
that image into the surface's memory ([the cost of a frame](#the-cost-of-a-frame)), because the surface's memory
is what the pipe reads. So a frame of 2560 x 1440 moved 14.7 MB twice after it was drawn: once by the card, from
video memory into the surface's pages, and once by a processor, from those pages onto the screen (5.0 ms a frame
on the PC it was measured on). Neither copy is needed for the picture. A display plane scans out of whatever the
global GTT maps at the address in its surface register, and the image the compositor drew into is video memory
already.

**What has to be true for a plane to read an image**, and who makes it so:

| | Before | With `display-flip=1` |
|---|---|---|
| The image's layout | whatever Mesa chooses for a texture: tiled (Tile 4), with compression metadata beside it | **linear, no compression**: the Metal driver asks Vulkan for `VK_IMAGE_TILING_LINEAR` (`axm_vk.c`, `axm_image_desc.scanout`), for a texture the compositor draws into that covers a plain BGRA surface whose rows are a multiple of 64 bytes, the plane's unit. Mesa is not changed |
| Where the image is | known to Mesa alone | the Metal driver asks Vulkan for the memory's address on the card (`vkGetDeviceMemoryOpaqueCaptureAddress`, for memory made with an address that can be asked for) and for the row length, and tells the kext: "surface S is the buffer at this address of mine" (`ARCXE_DOOR_SCANOUT`). The kext finds the buffer in that process's own address spaces (`xe_file_bo_at`) |
| The global GTT | maps each head's own framebuffer | also sixteen slots of 64 MiB that are given out again (the GTT's allocator gives nothing back): a named buffer is held and mapped in one (`xe_display_scanout_pin`) |
| The plane | points at the head's framebuffer | `PLANE_STRIDE` and `PLANE_SURF` are written for the slot (`xe_display_flip`); the hardware takes both at the next vertical blank. Only a buffer of the head's framebuffer's size is shown, so that the plane's size, format, watermark and share of the data buffer stay what the mode set made them |
| The pointer | composited by ArcXeFB into the screen's memory, and written into every copied frame's rows | on the **cursor plane** of the pipe: the screen's memory is no part of a frame that is shown from elsewhere |

**Which surfaces.** A compositor draws into many surfaces and the core has sixteen slots, so the driver does
not name every image it could. The pipe remembers the surfaces it is handed for the screen; the driver asks,
with the mark it makes at every commit that writes a surface, what the pipe will do with it, and is answered
"copy", "flip" or "name it" (`arcxe_pipe_mark_answer`). "Name it" is the pipe saying that it has been handed
this surface: the driver names the image then, that frame is still copied, the next is flipped. On macOS 26.7.3
a display's surfaces are four that come round again *(run: eight slots in use with two monitors)*.

**A frame, step by step.** WindowServer's compositor commits the command buffer that draws the frame. The Metal
driver asks the pipe (one call into the kernel, as a mark was before); the kext asks the core whether a head
this driver lit has a framebuffer of that surface's size, and whether that head's pointer is on its cursor plane,
and says "flip". The driver then leaves the copy into the surface's memory out of the command buffer, and
remembers that the surface's memory is behind its image (so that nothing copies that memory back into the image
later). CoreDisplay presents the surface: a transaction for the pipe, as ever. The pipe's worker waits for the
driver's mark to go (the card has finished the frame), has the core point the plane at the surface's slot, and
does not answer yet: the surface shown before is still being scanned out until the vertical blank, and
CoreDisplay gives it out for drawing again when the transaction is answered. The worker looks at
`PLANE_SURFLIVE` every millisecond and answers when the plane has the new address (or after 100 ms, counted as
late).

**When it cannot be flipped.** A transaction that is not all of a surface on all of the screen, a surface with
no scanout, a head this driver did not light (a firmware's picture that was not taken over, a virtual machine's
emulated screen), a head whose framebuffer driver has not handed its pointer to the cursor plane: copied as
before, and after the copy the plane is pointed back at the head's own framebuffer if a flip had moved it. One
case has nothing right to copy: the pipe said "flip" at the commit, the driver left the copy out, and by the
time the transaction comes the head has another size (a mode set in between). That transaction is answered
without anything being shown (`FlipsMissed`: one frame at each mode change *(run)*), and the next mark for a
surface no head would show is answered "copy".

**A buffer that is let go of while it is on the screen.** The compositor's texture goes (a mode change makes new
surfaces; WindowServer ends), the driver takes its word back, Mesa frees the memory. The frame is still what the
monitor shows, and the head's own framebuffer may hold a picture from long ago. So the core keeps such a buffer
held and mapped, marked as dying and given to no new flip, until no plane's registers and no plane's live
address point at it; then it goes (`scanout_reap`, at every flip that has landed, at every pin, when a head goes
dark).

**The cursor plane** *(after Linux v6.12 `intel_cursor.c` and the cursor's part of `skl_watermark.c`)*. A square
of 64, 128 or 256 pixels, ARGB with the colours already multiplied by alpha, linear, in video memory (the
display engine of a discrete card reads nothing else), mapped in the global GTT; two such pictures for each head,
so that a new one is written into the half the plane does not show and the base register's write swaps them at a
vertical blank. The control register carries the mode and the arbitration slots of Wa_22012358565, no pipe,
gamma or matrix bit on this display engine; the position is sign and magnitude and may be off the screen to the
left and top; a picture wholly off the screen switches the plane off. Its watermark is that of a plane as wide as
the picture in the 32 blocks of the data buffer that the mode set has kept at the top since 0.17.0. The writes
are in Linux's order (watermark, control, position, base: the base arms the rest), and every mode set writes
them again. ArcXeFB still receives the pointer from IOFramebuffer as before (an image through
`convertCursorImage`, a place through `setCursorState`); before it draws it offers both to ArcXe
(`ARCXE_FN_CURSOR`), and where ArcXe takes them (the key is set, the head is lit by this driver) it takes its own
pointer off the screen's memory and draws none. A pixel that "inverts what is beneath", which a plane cannot do,
becomes half a grey.

**What the surface's memory holds now: not the frame.** Nobody copies a flipped frame into it. The driver's own
texture is right (the image is the texture); screenshots are right *(run: two, read over SSH)*; a process that
maps a display surface and reads its bytes would read an older frame. None is known. `ARCXE_METAL_SCANOUT=0` in
a process's environment, or the config without the key, gives the copies back.

**On the model** (`tests/host/test_flip.h`, `mock_display.c`). The model's pipe takes a new surface address at
the next vertical blank of its own clock and answers `PLANE_SURFLIVE` accordingly; its planes and its cursor say
what hardware would not forgive (addresses with no video memory behind them, a cursor without a watermark, one
wholly outside its pipe, one without its arbitration slots). The tests: the table and the answers; a transaction
flipped, waiting, answered in order, answered late, missed, copied; pins, flips and unflips with every slot in
use, a buffer let go of while shown, a mode set and a head switched off under a flip, the engine given up with
buffers pinned; the cursor's pictures, places and registers over mode sets; a client's buffer found by its
address and held past its connection's end. Eighteen bugs put into the code one at a time: seventeen failed
checks and one did not compile; the first run had left one (a row length that is no multiple of 64 bytes).

**On the card** *(run; A750, macOS 26.7.3, two monitors of 2560 x 1440, 2026-12-02)*.
With the key off the new kexts and bundle do what 0.21.1 does. With it: of
1,839 frames in seven minutes of the owner's use 1,828 were flipped, none late, two missed (the two mode changes
that were made on purpose); the pass of the pipe's worker that answers a frame took 6 to 16 us where the copying pass had taken 4.4 to 5 ms; the
second monitor through a mode change and back, and through an unplug and a replug by the driver's own word;
restarts with flips under way; the Metal test program's parts as in section 8. The machine's owner looked at
both screens, pointer and moving windows included, and found them right. **Not measured**: frames a second, and
what the card pays for drawing into a linear image instead of a tiled one.

### The desktop on Metal 3

ArcXe 0.29.0 and the Metal bundle of the same source, 2026-12-05. *(Released as 0.29.0; run on one PC, macOS 26.7.3.)*
WindowServer's device answers `supportsFamily:` as every program's does, up to Metal3; until then it answered
Common1 alone ([section 8, "What the device says of itself"](#what-the-device-says-of-itself)).

**What Core Animation does with the answer** *(read: QuartzCore of macOS 26.7.3, `CA::OGL::new_metal_context`)*.
When it makes its Metal context it asks `supportsFamily:` for the Apple families, then decides how it holds a
layer's values: in halves if the device says `supportsNativeHardwareFP16`, or is of family Apple1, or if its
`vendorName` in lower case contains "intel" and it says `supportsFamily:` Mac2; in floats otherwise. The last is
the graphics of an Intel Mac, and this card with the claim. In halves it draws with another set
of its functions: the same names with `Xh` where the others have `Xc` (`Tc33Xh_Isrc` for `Tc33Xc_Isrc`; the
struct is `CA::OGL::Metal::Uniform<half>`), and blurs that end in `_lph` for `_lpf`. *(Run:* the test program's
compositor part with `ARCXE_METAL_DUMP`: 82 functions either way, none shared but the test's own two; with
Metal3 67 have `Xh` in the name and 11 end in `_lph`, with Common1 59 have `Xc` and 11 end in `_lpf`; the lists
are `functions-*.txt` in `out/readings/ws-metal3-2026-12-05`.*)* It also asks `supportsRasterOrderGroups`,
`supportsTileShaders`, `supportsSIMDGroup`, `supportsSIMDShuffleAndFill` and `supportsSIMDReduction` there and
keeps the answers; what it does with the SIMD answers was not followed (the driver runs a kernel's SIMD group as
32 threads in step, and every kernel of Core Animation's library but one for tile shaders has SPIR-V).

**The function that was refused.** `Tc33Xh_Isrc` multiplies a colour by a 3 x 3 matrix that lies in a union of
the buffer's struct. The union's first member is `{ float4, half4, 8 bytes }`, the matrix is three half4 over
it, and Apple's compiler reads the first row as a half4 loaded through the union's own address: eight bytes that
are the first two floats of the float4. The translator had ways for a load through an aggregate's first member
when the sizes agree or the member is narrower, and none for a member that is wider and of another element type.
It now takes the member's leading lanes that cover the result (two floats for four halves) and casts their bits
(`OpVectorShuffle`, `OpBitcast`; a cast between vectors keeps the order of memory). The second row, a half4
loaded through the address of the float4's third float, was read already (each float cast to two halves).
*The test that fails without the fix*: `translator/translator/tests/arcxe_compositor.rs`, on a function of this
project's own that Apple's compiler turns into the same three loads (`src/testdata/arcxe_union_rows.metal`).
`NOTICE` lists the change.

**What Metal's base class says for a device of Mac2** *(run: `answers.m` in the readings folder, through the
loader on the card, the same driver with `ARCXE_METAL_FAMILY` common1, mac2 and metal3)*. Of the 260 yes-or-no
properties the device answers, 48 are yes with Common1, 110 with Mac2 and 111 with Metal3
(`supportsArgumentBuffersTier2`); none differs between Common1 and no family, as measured before. So the base
class does answer by `supportsFamily:` for Mac2: 62 properties that this driver did not answer itself become
yes. (The lists were made with the driver's no to `supportsBufferlessClientStorageTexture`, of which below,
already in it: they hold that one as no, and it is not among the 62.) Core Animation's code names two of the
62, `supportsSIMDGroup` and `supportsSIMDReduction`, and `supportsBufferlessClientStorageTexture`; CoreDisplay's
names none *(read: the selectors the two binaries refer to)*. SkyLight's refers to all of them, as to every
such property, which says nothing; what it decides by was not followed.

**The other 60, one by one** *(2026-12-05; read, and run on the development Mac; the noes then run on the card,
at the end of this part)*. Less the two SIMD properties the lists hold 60 that the claim of Mac2 turned to yes
for every program on 2026-11-29, with nothing in the driver behind the answer. (59 was written here at first:
the no to client storage had been counted among the 62.) Three things were looked up for each:

- *What it stands for.* Metal's binary has a line of plain words for each of its features ("Framebuffer sizes
  larger than 64 bytes" is `supportsLargeFramebufferConfigs`, "RGB9E5 & RG11B10 vertex fetch" is
  `supportsExtendedVertexFormats`). The tables below quote it *(read: the strings of Metal of macOS 26.7.3;
  `feature-names.txt` in the readings folder)*.
- *Who asks.* Every image of the PC's shared cache was searched for references to the 60 selectors *(run on the
  PC: `selwho.c` in the readings folder, a program that reads the cache in its own memory; `who-refers.txt`)*.
  Seventeen images refer to all of them or to all but five: Metal, Apple's five drivers, MetalTools, IOGPU,
  MTLSimDriver, GPUToolsTransport, and SkyLight, CoreComposite, CoreML, CMImaging, MPSBenchmarkLoop,
  PhotosensitivityProcessing and PrivateFederatedLearning. That is a device of their own that hands every
  question on, and says nothing. Beside them eleven of the 60 are named by a framework, which the tables give.
  Metal itself asks six outside the object that asks every property once when the device is made *(read)*:
  when it checks a pipeline descriptor (`supportsDynamicAttributeStride`;
  `supportsRenderPassWithoutRenderTarget`; `supportsTexture2DMultisampleArray`, for a vertex function that
  names a layer in a pipeline of more than one sample), a texture descriptor
  (`supportsTexture2DMultisampleArray`), a render pass (`supportsLayeredRendering`) and a dynamic library
  (`supportsStatefulDynamicLibraries`), and when it sets the compiler's options (`supportsBfloat16Buffers`).
- *What the driver does.* Its source and the tests of `tools/arcxe-metal`; and, for what is a matter of the
  shading language, twelve small functions handed to the translator on the development Mac (`probes/` in the
  readings folder, with `arcxe-xlate`). All twelve translate, which says that the translator has the thing and
  not that the card runs it; and of one the SPIR-V shows that the thing was left out (the minimum LOD, below).

*Fifteen stay yes, and a test covers each.*

| Property | Apple's line for it | The test |
|---|---|---|
| `supportsArgumentBuffers` | "Argument buffers" | argbuf.* (CoreRE and ParavirtualizedGraphics ask) |
| `supportsArrayOfSamplers` | "Array Of Samplers" | family.sampler_index, argbuf.arrays |
| `supportsBinaryArchives` | "Binary Archives" | metal3.archive (VectorKit, which draws Maps, asks) |
| `supportsCMPIndirectCommandBuffers` | "Indirect Command Buffers for compute" | family.icb: dispatches the processor fills. A list that a function fills on the card is refused with the reason ([section 8](#what-the-device-says-of-itself)). Vista asks |
| `supportsComputeMemoryBarrier` | "Memory barrier in compute" | gaps.indirect_gpu: a dispatch reads what the dispatch before it wrote, in one encoder. The call itself has nothing to do here |
| `supportsGFXIndirectCommandBuffers` | "Indirect Command Buffers for graphics" | family.icb: draws the processor fills, with the same limit |
| `supportsIndirectTextures` | "Indirect texture access" | argbuf.render, .kinds, .arrays, .heap |
| `supportsIndirectWritableTextures` | "access::write on indirect textures" | argbuf.compute.texture, argbuf.tail |
| `supportsLayeredRendering` | "Layered Rendering" | family.layered (SceneKit, VFX, CoreRE and GPUToolsReplay ask) |
| `supportsMutableTier1ArgumentBuffers` | "Mutable Tier1 Argument Buffers" | argbuf.late.cpu, argbuf.late.card, taking the line to mean an argument buffer whose bytes change after it was bound |
| `supportsRenderMemoryBarrier` | "Memory barrier in render" | gaps.target_read |
| `supportsRenderTextureWrites` | "Writes to textures from vertex and fragment functions" | family.raster_order, for a fragment function. From a vertex function it translates and no test does it |
| `supportsStencilFeedback` | "Stencil Feedback" | family.stencil_feedback |
| `supportsTessellation` | "Tessellation" | metal3.tess.* (SceneKit, VFX and GPUToolsReplay ask) |
| `supportsViewportAndScissorArray` | "Viewport and Scissor Array" | family.viewports |

*Seventeen are answered no by the driver now* (`AXM_NO` in `AXMDevice.m`): each names what the driver has not,
and a program that took the yes was given nil, a refused descriptor or nothing drawn at the call. (For the
minimum LOD it was given a wrong picture and no word.)

| Property | Apple's line for it | Why no |
|---|---|---|
| `supportsDynamicAttributeStride` | "Dynamic Attribute Stride in vertex fetching" | `setVertexBuffer:offset:attributeStride:atIndex:` says that a stride given with the draw is not there, and uses the layout's. CoreRE and ParavirtualizedGraphics ask |
| `supportsExtendedVertexFormats` | "RGB9E5 & RG11B10 vertex fetch" | the driver has the 53 vertex formats up to `MTLVertexFormatHalf`; a pipeline with an attribute of another is refused with the reason |
| `supportsForceSeamsOnCubemaps` | "Force seams on cubemap filtering" | a sampler descriptor's wish for it (not public) is not read, and the card filters across a cube's edges |
| `supportsGPUStatistics` | "gpu statistics" | the driver's command buffer has none of the base class's calls for them (`setStatEnabled:` and the like), and the device has no counters |
| `supportsHeapAccelerationStructureAllocation` | "Heap Acceleration Structure Allocation" | a heap places buffers and textures and has no call that makes an acceleration structure |
| `supportsIndirectStageInRegion` | "Indirect Stage In Region" | `setStageInRegionWithIndirectBuffer:indirectBufferOffset:` is not in the driver |
| `supportsIndirectTessellation` | "Indirect Tessellation" | the two `drawPatches:` calls with their arguments in a buffer draw nothing and say so ([section 8, "Metal 3"](#metal-3)) |
| `supportsPerformanceStateAssertion` | "Performance State Assertion" | `newPerformanceStateAssertion:error:` is the base class's own, which answers nil and an error *(read)* |
| `supportsRayTracingBuffersFromTables` | "Raytracing Buffers from Intersection Function Tables" | no intersection function tables, so no buffers of theirs |
| `supportsRayTracingCurves` | "Ray tracing curve primitives" | a geometry of curves is refused with the reason |
| `supportsRayTracingIndirectInstanceAccelerationStructureBuild` | "Ray Tracing Indirect Instance Acceleration Structure Build" | `MTLIndirectInstanceAccelerationStructureDescriptor` is refused: the processor writes the instances' records for the card when the build is encoded |
| `supportsRayTracingMultiLevelInstancing` | "Ray tracing multi-level instancing" | an instance names a primitive structure: Vulkan's structures have two levels |
| `supportsRayTracingPerPrimitiveData` | "RayTracing Per Primitive Data" | a geometry's primitive data buffer is not read |
| `supportsShaderMinLODClamp` | "Shader Min LOD Clamp" | a function's `min_lod_clamp()` reaches the card only on a sample with gradients: on an ordinary sample the translator leaves it out and says nothing (the probe's SPIR-V samples without it), so the function reads levels it asked not to. **Carried since the same evening, and the property is yes again**: "The least level, carried" below |
| `supportsSharedTextureHandles` | "Shared Texture Handles" | `newSharedTextureWithDescriptor:` and `newSharedTextureWithHandle:` answer nil. CoreRE, ParavirtualizedGraphics, CompositorServices and MetalSerializer ask |
| `supportsStatefulDynamicLibraries` | (no line of its own was found) | no dynamic libraries of any kind: `supportsDynamicLibraries` is no |
| `supportsTexture2DMultisampleArray` | "Texture 2D Multisample Array" | `MTLTextureType2DMultisampleArray` is refused when a texture is made. CoreRE and ParavirtualizedGraphics ask |

*Twenty-eight are open*: the answer stays the base class's yes. "Translates" is the probe on the development Mac.

| Property | Apple's line for it | What is known, and what would settle it |
|---|---|---|
| `supports3DBCTextures` | "BC-format textures with MTLTextureType3D" | the card is asked when a texture is made, and one it cannot make is refused with the reason; no test makes one |
| `supportsBfloat16Buffers` | "Bfloat16 Buffer content" | a kernel that reads and writes `bfloat` in a buffer translates; not run on the card |
| `supportsBinaryLibraries` | "Binary Libraries" | which call it stands for was not found: Apple's code |
| `supportsConcurrentComputeDispatch` | "Concurrent Compute Dispatch" | `computeCommandEncoderWithDispatchType:` gives the serial encoder, which says so: the dispatches run one after another, one of the orders a concurrent encoder may take. No test asks for one |
| `supportsDepthClipModeClampExtended` | "DepthClipModeClamp with zMin != 0 or zMax != 1" | Vulkan clamps to the viewport's range, which the card is given; raster.depth_clip clamps in the range 0 to 1 only, and raster's viewport with another range does not clamp |
| `supportsFastMathInfNaNPropagation` | "Fast Math Inf/NaN Propagation" | what the translator and the card's compiler make of infinities and NaNs in a function compiled with fast math; nothing tests it |
| `supportsFixedLinePointFillDepthGradient`, `isFixedLinePointFillDepthGradientSupported` | "Fixed line/point fill depth gradient" | the card's own way with the depth bias of triangles drawn as lines or points; raster's depth bias fills its triangles |
| `supportsFloat16InfNanFiltering` | "Inf/Nan filtering of 16-bit float values" | the card's filter; nothing tests it |
| `supportsFragmentBufferWrites` | "Writes to buffers from fragment functions" | translates, for a fragment and for a vertex function; no test writes a buffer from either |
| `supportsInvariantVertexPosition` | "Invariant Vertex Position" | the translator marks the position invariant where the function says so; no test |
| `supportsLargeFramebufferConfigs` | "Framebuffer sizes larger than 64 bytes" | neither the driver nor Vulkan has such a limit; raster's eight attachments are 31 bytes a pixel together |
| `supportsMipLevelsSmallerThanBlockSize` | "Mip Levels smaller than Block Size" | Vulkan has such levels; texture.format's BC textures have one level |
| `supportsOpenCLTextureWriteSwizzles` | "OpenCL Texture Write Swizzles" | what it asks of a driver was not found; nothing but Metal and the seventeen refers to it |
| `supportsPacked32TextureBufferWrites` | "Packed 32-bit format Texture Buffer Writes" | the card's answer for a texture buffer of RGB10A2, RG11B10 or RGB9E5 that a function writes; apps.texels writes one of 32-bit unsigned integers |
| `supportsPartialRenderMemoryBarrier` | "Vertex->Vertex,Vertex->Fragment memory barriers in render" | the driver's barrier inside a pass is the same for any stages; gaps.target_read has a fragment function read what one before it drew |
| `supportsPipelineLibraries` | "Pipeline Libraries" | Metal's base class has the object, which makes its pipeline states through the device's ordinary calls *(read)*; untried |
| `supportsQuadGroup` | "Support quad_group* attributes in kernel functions" | translates; gaps.simd_groups tests the barrier of a SIMD group and none of the attributes |
| `supportsQuadReduction` | "Quad Reduction" | translates, in a kernel and in a fragment function; no test |
| `supportsQuadShufflesAndBroadcast` | "QUAD Shuffles And Broadcast" | translates; no test. MPSCore asks, and the part `broad`, with its 123 results of Metal Performance Shaders, passes with the yes; which of its kernels use it was not followed |
| `supportsSIMDShufflesAndBroadcast` | "SIMD Shuffles And Broadcast" | as the line above, MPSCore too |
| `supportsRayTracingExtendedVertexFormats` | "Ray Tracing Extended Vertex Formats and Transformation" | in part: triangles of Float3, Float2, Half2 and Half4 and a geometry's transformation matrix are built, another format is refused with the reason; metal3.ray gives neither a format nor a matrix |
| `supportsRayTracingGPUTableUpdateBuffers` | "Ray Tracing GPU Table Update Buffers" | what it stands for was not found. A function table here is a buffer of numbers that the processor writes, and tables in argument buffers are not there: Apple's code |
| `supportsRayTracingICBs` | "Ray tracing from indirect command buffers" | an entry is encoded as the draw or dispatch it is, so what the encoder has bound holds for it; untried |
| `supportsReadWriteTextureCubeArguments` | "Read-Write Texture Cube Arguments" | translates; compute.tex_rw reads and writes 2D textures. SceneKit and VFX ask |
| `supportsRelaxedTextureViewRequirements` | "sRGB views without MTLTextureUsagePixelFormatView" | in the driver: a view in the other format of an sRGB pair needs no usage (`AXMResources.m`). texture.view_srgb and blit.t2t.srgb make their textures with the usage; the same without it would be the test |
| `supportsRenderPassWithoutRenderTarget` | "A Render Pass without a Render Target" | in the driver: a pass without attachments takes `renderTargetWidth` and `renderTargetHeight`; no test |
| `supportsTextureOutOfBoundsReads` | "Out of Bounds Reads on Textures" | Vulkan defines a read outside an image only with its robust image access. The driver switches on every feature the card's driver says it has, that one among them if it says so; whether it does, and what a function then reads, was not looked at |

**The noes on the card** *(run: the second PC, 2026-12-05, a bundle of this source installed with `--webkit`;
everything through the loader, first with the bundle of before and then with the new one, within ten minutes,
and once more after a restart; `after-noes/` in the readings folder)*.

- `answers.m`: 110 yes with `ARCXE_METAL_FAMILY=mac2` and 111 with Metal3 before, 93 and 94 after. The seventeen
  changed and no other answer did; with Common1 48 both times, the same lines.
- The test program's parts `caps` (94 checks), `family` (151), `metal3` (173), `compositor` (225), `server`
  (174), `frameworks` (39) and `broad` (14): none failed, before or after. Each part's record (`--record`, every
  result's bytes: 350 MB of them for the compositor's part, 9 MB for `broad`'s) is the same file byte for byte
  before and after, in two runs after. So no framework of those parts took another way for one of the seventeen.
- The first run with the new bundle took longer (`broad` 55 s for 3.6 s, the compositor's part 17 s for 7 s, the
  server's 30 s for 15 s) and the second as long as before. That fits a store of compiled functions that begins
  empty for a new library; it was not looked into.
- The system log has one line of "not in this driver" from each run, `-[AXMTexture isCompressed]`, asked in
  `broad`; the run with the bundle of before has it too.

- After a restart: WindowServer took its device (`BootSet=M`, "answers GPU family Metal3 (the driver's own
  answer)"), with the new library in its memory. The fixed load of above, three rounds: 18.5 s of a processor
  for 792 frames in the first, with nothing compiled yet, then 6.26 s for 891 and 6.26 s for 902, as with the
  bundle of before; the window script's 22 checks passed each time and WindowServer stayed the same process.
  The answers and the seven parts again: the same lists, the same counts, none failed.
- The system log of that boot, every line of the driver's in any process, against the boot before it: three
  kinds of line the boot before has not, and each of them is in an earlier boot of the day with the older
  bundle (Maps asking its archive for `newSpecializedFunctionWithHash:libraryPath:`, the wallpaper's extension
  drawing with a texture not set, a surface the display pipe shows whose image a plane cannot read). No report
  of a process that ended.

*Not done.* Nothing that asks one of the seventeen was run (RealityKit, a virtual machine's graphics device, a
program that shares textures between processes), and nobody looked at the screen of that boot.

*The least level, carried* (the same evening; the translator, one line of the driver, the test program). One of
the seventeen was no for a defect and not for a thing that is missing: `min_lod_clamp()`, the least level of
detail a function lets a sample read. Apple's compiler writes it as the float behind a sample's level or bias,
0 when the function names none; the translator read it behind gradients only, so every other sample lost it and
nothing said so. It reads it everywhere now. Where the card computes the level, from a fragment's derivatives
or from gradients, the clamp is the instruction's `MinLod` operand (alone, behind a bias, an offset or both, and
in a comparison), and the module declares the capability, which is Vulkan's `shaderResourceMinLod`; where the
level is given, by the call or because the stage has no derivatives, the level is the greater of the two, since
that operand may not stand beside a level; a sample that the translator makes of fetches (coordinates in pixels,
a bicubic filter, an integer texture) fetches from that level. *The tests that fail without it*: four in
`translator/translator/tests/arcxe_min_lod.rs`, on functions of this project's own, and on the card
`texture.mip_min_lod`, six checks that pass on Apple's M4: a clamp of 0 to 5 on a level of detail of 0 and of 3,
with an offset, with `bias(1.0)`, with gradients, and in quarters with a linear mip filter. With the translator
of before five of the six fail on the card (the one with gradients passes). A vertex function that samples with
a clamp is in the translator's test only: Apple's own compiler makes no pipeline state of one on the M4 ("an
interrupted connection"). The device answers `supportsShaderMinLODClamp` from the card's feature, which is yes
on the A750: sixteen noes are left, and sixteen properties with a test. *(Run, 2026-12-05, a bundle installed and
a restart at 17:19:* 95 yes with Metal3; `--all` 3,109 checks, compositor 225, server 174, layer 252, frameworks
39, broad 14, lost 34, none failed; the fixed load 6.08 and 6.05 s after its first round; WindowServer the same
process, `BootSet=M`.*)* Not looked into: whether any function of Apple's frameworks names a clamp other than 0
(Core Animation's that were read give 0).

**A texture on a picture's own memory.** With `supportsBufferlessClientStorageTexture` Core Animation asks, for
every picture it holds on the CPU, for a texture on that memory with no copy
(`newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:`, not public;
`CA::OGL::MetalContext::copy_image_to_texture` *(read)*). The card reads no memory of a program's, the driver
has no such method, and the first desktop that was told Metal3 wrote "nil client storage texture from buffer"
into the system log 81 times in its first minutes *(run)*. The driver now answers the property no itself. Core
Animation then asks for a linear texture on a buffer, which is refused on purpose
([section 8](#what-of-metal-is-there)), and fills a texture of its own: what it did when WindowServer was told
Common1 (12 such lines in the first minutes of a desktop, 124 in the 14 hours of the boot before).

**The way back.** WindowServer has no environment anybody can set, so the kext carries the word:
`desktop-family=1` (Common1 alone) or `=2` (up to Mac2) in `/Library/ArcXe/config` is published as the entry
`DesktopFamily` of the registry property `ArcXePipe`, which the Metal driver in WindowServer reads when its
device is made (`axm_pipe_setup`, where it also learns of `display-flip=1`). No number, or 3, is Metal3. The
driver says once in the system log which answer WindowServer's device gives and where it came from, and
`tools/arcxe-report.sh` prints the line under "desktop acceleration".

**Run on the card** *(the second PC, A750, one monitor lit, 2026-12-05)*:

- Three boots with the answer Metal3 (the first with the kext of before, 0.28.0, which names no family):
  WindowServer took its device each time, `BootSet=M`, the report's line "WindowServer's device answers GPU
  family Metal3 (the driver's own answer)", frames flipped as before (`display-flip=1`), no refused function
  and no report of WindowServer's. One boot with `desktop-family=1`: "... Common1 (desktop-family in the kext's
  config)", `"DesktopFamily"=1` in the registry, and the desktop as it was before this stage.
- Over SSH in the logged-in session: twelve applications opened and quit, Mission Control and Launchpad opened
  and closed, the test program's window with its script (resize, move, cover, minimize) for each of its four
  kinds of view. WindowServer stayed the same process; the pipe showed 3,627 frames meanwhile.
- A fixed load, three rounds each (three applications, the window script for 8 s, Mission Control twice;
  `ws-load.sh` in the readings folder): WindowServer used 6.13, 6.06 and 6.26 s of a processor for 854 to 874
  frames with Metal3, and 6.15 and 6.07 s for 870 and 884 with Common1 (that boot's first round, with nothing
  compiled yet, 18.1 s). No difference that this load shows.
- A sleep of 154 s (`pmset relative wake 150`, `pmset sleepnow`): woke by the clock, WindowServer the same
  process, the card's state restored, and the window script drew 547 frames afterwards, none late or missed.
- The test program through the loader with the installed bundle: compositor 225 checks, server 174, layer 252,
  frameworks 39, broad 14, lost 34, the parts of `--all` 3,096, none failed; compositor and server once more
  with `ARCXE_METAL_FAMILY=common1`, 225 and 174. The compositor part has a case `says` since this stage (the
  family a compositor's device says, and the no to client storage), and `tests/metal/run_compositor.sh` runs
  the part a third time with the answer of before.

**Seen and not explained.** In the first run of the compositor part with Metal3, "filters: the tree drawn again
gives the same bytes" failed once (600 of 14.7 million bytes apart by 1), and in none of the seventeen runs
of the part after it, with a full store or an empty one. It is the check [above](#core-animations-own-pipelines) that
depends on when Core Animation has its pipelines; the same was seen once with Common1 on 2026-11-29. On Apple's
own device under macOS 27.2 the same check fails in one or two cases of a run, different ones each time.

**Looked at.** The checks above are processes, counts and logs (`screencapture` is refused over SSH). Asked at
the end of that day's work, on the last of those boots, the machine's owner looked at the desktop and found it
right.

**Not done.** The pipe part of the test program was not run (it takes the display from a
session in use); the virtual machine was not started; one monitor was plugged in; nothing ran for longer than
minutes. `run_compositor.sh`'s third run was written and not run (the script brings the driver up anew).

### The security question

**The owner's decision, 2026-11-16.** What follows this paragraph was written for the owner of the machine to
decide by, and is left as it was written. The owner decided for the first of the two settings and changed the
machine's boot arguments themselves. They are now `alcid=1 -amfipassbeta agdpmod=pikera -v -keepsyms=1 debug=0x100
amfi=0x80 amfi_get_out_of_my_way=0x1`. At that boot the kernel logged "signature enforcement disabled by
boot-arg" and "(Sandbox) disabling app bundle & container protections because amfi_get_out_of_my_way is set"
*(run)*. What that switches off is said below under "What 1 and 2 switch off besides", and it is for the whole
system, not for this bundle: it is on record here as the owner's choice. The project changed no boot argument,
no SIP, AMFI, Gatekeeper or library-validation setting and no privacy permission, on that machine or any other,
did not edit the OpenCore configuration and did not mount the EFI partition; it asks for nothing further, and
the arguments stay as their owner set them. `ipc_control_port_options=0`, which the reference lists beside the
two, is not set, and this driver does not need it ([below](#the-bundle-inside-apples-processes)). What changed
for the bundle: the kernel no longer refuses it for WindowServer and Finder, and what those processes then do
with it is [the bundle inside Apple's processes](#the-bundle-inside-apples-processes). (A file with no signature
at all is still refused in such a process, and the kernel logs it: the same subsection.)

As it stood before, for the decision; nothing in it was tried, and no setting was changed.

**What refuses, exactly** *(run, read)*. Each time the service was published, the kernel logged, for
WindowServer and for Finder and for no other process: "Library Validation failed: Rejecting
'/Library/GPUBundles/ArcXeMTLDriver.bundle/Contents/MacOS/ArcXeMTLDriver' (Team ID: none, platform: no) for
process 'WindowServer(202)' (Team ID: N/A, platform: yes), reason: mapping process is a platform binary, but
mapped file is not". The decision is AppleMobileFileIntegrity's, in the kernel (`library_validation`, reached
from `_file_check_library_validation` only for a process that requires library validation): a platform binary
that requires library validation maps no file that is neither a platform binary nor of its team. WindowServer,
Finder and SystemUIServer are signed with that requirement; Dock, loginwindow and ControlCenter are not. The
bundle is signed ad hoc: it has a code hash, no team and no platform identity. It is not Gatekeeper and not the
bundle's place on the disk: that an unsigned kext loads on this machine and the bundle does not is two
different checks (kext signing is off in this machine's SIP configuration, `csr-active-config` 0x803; code
signature enforcement for programs is on).

**What would lift it, by what can be read** *(read; none was seen working here)*:

1. *Boot arguments to AMFI*: `amfi_get_out_of_my_way=1`, or the bit 0x80 of `amfi=<mask>`, which is the same
   (the reference asks for both, with `ipc_control_port_options=0`). AMFI reads its boot arguments only if SIP
   allows it, and this machine's configuration does (the kernel takes "kext signing off" for that), so they
   would be honoured here if they were set. They were not set when this was written: the boot arguments were
   `alcid=1 -amfipassbeta agdpmod=pikera -v`. (They are set since 2026-11-16, and they are honoured: above.)
2. *A preference of the system's*: `/Library/Preferences/com.apple.security.libraryvalidation.plist`, key
   `DisableLibraryValidation`. The daemon `amfid` reads it, and the kernel asks `amfid` before it refuses
   (`check_lv_denial`), for a platform binary too. The file does not exist on this machine. Under which SIP
   conditions `amfid` honours it was not read to the end.
3. *A signature that passes*: Apple's own, or a code hash in a trust cache. Not reachable: there is no way to
   add a trust cache on this machine, and the dyld shared cache, whose files also pass, is sealed.
4. AMFIPass 1.4.1, which this machine's OpenCore loads, lets certain patched system files pass without
   switching AMFI off. It is loaded, and the bundle was refused all the same (816 times each for the two
   processes on 2026-11-15). What it does inside was not read: its file is on the EFI partition, which was not
   mounted.

**What 1 and 2 switch off besides** *(read for the names, the breadth from two public descriptions)*. Neither
is about this bundle; both are about the whole system. With `amfi_get_out_of_my_way` AMFI logs "signature
enforcement disabled by boot-arg": code signatures are no longer enforced for any process, library validation
is off for every process, and entitlements are no longer tied to a signature, so any program can claim any
entitlement, Apple's private ones included; what rests on those (the protections of other programs' data and of
the camera and microphone among them) rests on nothing. The reference says the same of its own requirement in
its `SECURITY.md`; a description by one of the people who work on these boot loaders calls a machine so set up
equal to one with SIP and AMFI both off. The preference of 2 switches off library validation for every process
and leaves signatures enforced: less than 1, and still for the whole system: any program running as the user
could then load its code into another program that has a permission it has not.

**Routes that need neither.**

- *WindowServer stays on its software compositor and the card draws what is in the windows.* This is what
  section 8 built, it needs no setting, and it works today: 30 frames a second, two crossings of the bus for
  every frame of a window, no presentation time.
- *WindowServer loads a Metal driver of Apple's, and a kext of this project's speaks to it.* The bundles of
  Apple's own drivers are platform binaries and load anywhere. Each is the user half of one of the kexts above
  and speaks its kext's own commands through the family's user clients; a kext that answered one of them (the
  virtual machine's, whose host side is a whole framework of its own, or Intel's for another generation of
  hardware) would be the long route below and a translator in the kernel besides. Not a route in practice
  *(inferred)*.
- Giving WindowServer an exception (another entitlement, another launch job) means changing a protected system
  file, which is a security setting like the others.

So: for this driver's code to run inside WindowServer, one of the two system-wide settings is needed, and
which, if either, is the owner's decision. (The owner chose the first: the top of this subsection.)

### The bundle inside Apple's processes

Since the owner's change of 2026-11-16 macOS loads the bundle into every process that uses Metal, WindowServer
among them, whenever the service is in the registry. Before the service was published once under the new
arguments, what such a process then executes was read, hardened and tried without it; the publishes came after,
with the owner's yes.

**What Metal does with a class that hands out no device** *(read: Metal `getMetalPluginClassForService`,
`-[MTLIOAccelServiceGlobalContext registerService:deviceClass:]`, `-[MTLIOAccelService
initWithAcceleratorPort:deviceClass:]`)*. When a service with `MetalPluginName` appears, Metal in each process
finds the bundle among the GPU bundles, loads it, takes its class (which must be a subclass of `_MTLDevice`),
makes a record of the service and asks the class once for a device. A nil leaves the record without a device,
and the service is not asked about again in that process until it has gone and come back. Nothing else follows:
no exception, no second try, no message. So all that a refused process ever executes of this project is the
bundle's small binary: its load, and the gate.

**The gate's refusal path, gone through for what could hurt a process that is not ours**
([section 8](#the-bundle) has the gate as it now is):

| What could go wrong | What was there | What is there now |
|---|---|---|
| the process's sandbox does not let it read the list | the open fails: no device | the same; and WindowServer and a process without a name are refused before any file is touched |
| something other than a file stands where the list should be (a fifo, a link, a directory) | `open` on a fifo waits until somebody writes: the process's Metal would have stood still | opened without waiting and without following a link; what was opened is looked at before it is read |
| a list longer than the gate's buffer | the name at the cut could be the beginning of another name | only whole lines count |
| a library loaded before the answer | none | none: the driver, Mesa and the translator are loaded after a yes |
| something written where the process may not write | nothing was written | one line to the system log for each question |
| an exception, a lock | none thrown, none taken | the same |

Each row with a file in it runs in the host tests (a fifo with an alarm behind it, a link, a directory, a list
others can write, a list cut by the buffer).

**The gate inside Apple's programs, without the service** *(run)*. `tools/arcxe-gate-probe.m` does with the
bundle what Metal's loader does (loads it, takes its class, checks that it is a `_MTLDevice`, asks it for a
device), as a program and as a library that does so when it is loaded, so that with `DYLD_INSERT_LIBRARIES` the
gate runs inside a program of Apple's while nothing is in the registry and no process of the desktop is
involved. Inside `atos`, `symbols`, `safaridriver` and `vmmap`, which are signed to require library validation
as WindowServer and Finder are, and inside `system_profiler` and `sips`: the bundle loads in 1.4 to 5 ms, the
question takes 0.03 to 0.06 ms, each is told "no device", the gate's line is in the log, and each program does
what it was asked to. It also showed one thing about the machine: under the new arguments a file with no
signature at all is still not mapped into a process that requires library validation. The probe's library as
the linker left it, unsigned, was refused in `atos`, `symbols` and `safaridriver`, and the kernel said so, twice
for each: "Library Validation failed: Rejecting '.../libarcxe-gate-probe.dylib' (Team ID: none, platform: no)
for process 'atos(7053)' (Team ID: N/A, platform: yes), reason: mapped file has no cdhash, completely unsigned?
Code has to be at least ad-hoc signed". Those six lines, at 01:57:59, are the only refusals of that kind in the
kernel's log since the boot with the new arguments, and none of them is about the bundle. An ad hoc signature is
enough: the bundle has always had one, and the probe's library was given one.

**The first publish**, five seconds *(run; `tests/metal/publish_desktop.sh`, which looks at the desktop's
processes four times a second and takes the service away if one of them changes)*. 22 processes loaded the
bundle and asked: AccessibilityUIServer, Adobe Desktop Service, ControlCenter, Creative Cloud, Creative Cloud UI
Helper (GPU), CursorUIViewService, DockHelper, Finder, KeepingYouAwake, NotificationCenter, SafeEjectGPUService,
Spotlight, TextInputMenuAgent, TextInputSwitcher, VTDecoderXPCService, WallpaperAerialsExtension, WindowServer,
avconferenced, com.apple.dock.extra, iconservicesagent, loginwindow, mediaanalysisd. Every one was refused:
WindowServer by its name, with no file touched; avconferenced because its sandbox does not let it read the list
(the gate's line says "errno 1"); the others because they are not on it. One more, nsattributedstringagent, was
not let load the bundle at all by its sandbox, and Metal went on without. Dock and SystemUIServer did not ask
and do not have the bundle mapped; WindowServer, Finder, loginwindow and ControlCenter have it mapped since,
and it stays: 20 kB that run once for each publish. WindowServer, Dock, Finder, loginwindow, SystemUIServer and
ControlCenter were the same processes afterwards; no crash, hang or panic report; no line of WindowServer's or
CoreDisplay's about an accelerator; no refusal of the bundle in the kernel's log.

**The second**, thirty seconds, with every part of the test program running on the device meanwhile (2,488
checks, none failed): the same. Then the regression of section 8 through the loader. After the first eleven
publishes the log held 325 questions; a device had been given to `arcxe-metal` 73 times by the list and 7 times
by `ARCXE_METAL=1`, to its copy under another name with `ARCXE_METAL=1` (the scripts' own case for the
environment's yes: the test program's binary under another file name, in a process of the test's), and to
nothing else. The scripts check the same from the gate's lines in every run since, and that WindowServer asked
and was refused by name. By the end of the stage the kext had counted 46 publishes since the boot and 46
withdrawals, 5 of them by its own timer, none refused and none failed.

**What it does not show.** A WindowServer that *starts* while the service is there: every publish was hours
after its start, when which compositor it uses is long decided. And no process of Apple's has had a device.

**`ipc_control_port_options=0`**, which the reference asks for beside the two AMFI arguments and this machine
has not *(read: the kernel's source for the tunable, the reference's notes, OpenCore Legacy Patcher's)*. It is a
tunable of the kernel about a task's own control port, the port through which a task can be read, written and
steered: whether that port may be handed to another process ("immovable") and whether its last reference may be
dropped ("pinned"), with separate bits for Apple's programs and for others. macOS's default is 0x0E. With AMFI's
switch set, AMFI treats every binary as one of the platform's, so other makers' programs fall under the
stricter bits meant for Apple's own, and a program that passes its task port from a child process to its parent
(browsers built on Chromium, Electron apps, Firefox) is ended by a guard exception. Setting the tunable to 0
takes all the bits away. The reference lists it without a reason; its change log names Firefox crashing at
launch; OpenCore Legacy Patcher sets it whenever it lowers SIP. **For this driver it does not matter**: nothing
in the kext, the bundle, Mesa or the translator sends a task or thread port to another process, and what they
do with their own task's port (`IOServiceOpen`, mapping memory into themselves) is outside the rule. Whether
the machine's other programs want it is its owner's matter, and nothing is recommended here.

### ArcXe 0.14.0: the boot session, and CoreDisplay's vendor test (2026-11-18)

This supersedes the plan below where they differ.

**The session.** What the one-shot marks allow is one session in kernel memory (`kexts/ArcXe/arcxe_boot.h`),
bound to the first process named WindowServer that reaches the AGDC object's client, the pipe's client or the
Metal grant, by task and pid. Only that process is admitted; when it has gone, nobody is. Its end is not a
connection's close: only the grant's connection, which the bundle keeps for the process's life, counts, and only
when IOKit says it died and the process is gone or exiting *(run, in a rehearsal on the A750: a kill, an exit and a
SIGTERM withdraw everything within 50 ms; closes, reconnects and a sandbox-refused open withdraw nothing)*. A
withdrawal takes the object out under the lock and terminates it after every lock is let go, never from a client's
own call; the 0.13.1 hang of `debug.arcxe_metal=0` was a synchronous termination under `fMetalLock` whose clients'
`stop()` wanted the same lock *(run: 40 ms with calls in flight)*. The boot service has no timer.

**The map.** IOPresentment builds its map once, in `CoreDisplay::Framebuffer::Framebuffer` inside
`CGXMappedDisplayStart`, about 1.3 s after ArcXe starts at boot, and nothing retries it *(read; the 06:33 boot's
log)*. 0.14.0 makes the session's AGDC object before the 20 s settle, from the boot console's mode, with nothing read
from the card (the console's address is the kernel's mapping by then, so the card's framebuffer is recognised in the
registry: IONDRVFramebuffer's `.Display_boot` holding exactly the console's rows), and checks the display engine's
plane against that mode after the bring-up *(run, in the rehearsal)*.

**The vendor test** *(read: CoreDisplay `UseIOPresentment`, `GetSystemGPUVendors`,
`GetGPUVendorForFramebufferService`, `InitializeUserDefaults`)*. CoreDisplay uses IOPresentment only if the class
names of the registered `IOFramebuffer`s say "Intel", "AMD", "NVDA" or "AppleParavirt" (anything else counts as
nothing). Both framebuffers here are `IONDRVFramebuffer`, so its switch is cleared for the life of WindowServer at
its first call, before the display pipe is made. With them no frame reaches a pipe, whatever this driver does. A
framebuffer of the project's own on the card, whose class name says Intel, would pass (every `useIOP*` default
is 1), and without a pipe CoreDisplay falls back to the software compositor. That framebuffer is the next step
(`kexts/ArcXeFB`, never run on a card, and its first check assumes a physical console address that this machine
does not give).

### ArcXeFB on the card, and the boots that followed (2026-11-18)

**It owns the display** *(run, ArcXeFB 0.2.0)*. At ArcXeFB's early probe the boot console still gives a physical
address (`0x2000000001`: BAR 2 + 0 with XNU's bit-0 flag), so ArcXeFB takes it from there and does not wait for
ArcXe (a wait in its `start()` holds up ArcXe's `start()` on the same PCI device: the first build's 45 s wait
did). The GPU wrangler lists the card's framebuffer as `/ArcXeIntelFramebuffer`, the desktop comes up on the
software compositor, and CoreDisplay enters the IOPresentment path (`Unable to acquire map` with no pipe, then
software, no assert): the vendor test, seen. ArcXe's `bootPipeEarly()` accepts this framebuffer; its
`IOFBMemorySize` check rejects only a nonzero mismatch, because at boot it races the framebuffer's `start()`.

**One boot got to the pipe** *(run, 09:26)*: the AGDC object early, the bring-up `serving` at 37.4 s, the pipe
ready, WindowServer took the grant and was gone 0.93 s later; the withdrawal was clean, then the machine died
without a log.

**Boots stopped surviving** *(counted from the trace, the empty log files and `last`)*: 2 of 12 lost before
ArcXeFB, 20 of 30 after; between 09:08 and 09:47, 7 of 7 boots with a bring-up and 7 of 12 with ArcXe off. The
card read all ones at the end of the settle twice in that time (it did twice on 11-17 with Apple's framebuffer
too). What was found against Apple's `IONDRVFramebuffer` and the reference project's GOP framebuffer *(read:
IOGraphics' source, the reference's source)*: ArcXeFB 0.2.0 registered no power driver, so IOGraphics' power
machinery never ran for it and its power state stayed 0 (Apple's went to 2 within seconds on every boot).
`IOFramebuffer::start()` only does `PMinit`, `joinPMtree` and `temporaryPowerClampOn`; Apple's driver registers
three states in `enableController()` and asks for doze, and `IOFramebuffer::setPowerState` hands each change to
the framebuffer through its controller as `kIODriverPowerAttribute`. ArcXeFB 0.2.1 does the same *(built, not
run)*. Whether that is what kills boots is not known; ArcXe 0.14.1's boot heartbeat (`boot-heartbeat-s`, the
root port's link status in the trace, forced to disk) is there to tell the next one's last seconds.

### In the virtual machine: the first composited frames (2026-11-28)

[TEST-VM.md](TEST-VM.md) describes the machine.

**The screen is not the card's there.** Passed through to a VM without its option ROM, the card is lit by no
firmware; the console and the desktop are on QEMU's emulated adapter. ArcXeFB 0.3.0 (`arcxefb=2`, section 3) puts
`ArcXeIntelFramebuffer` on that console from the card's PCI device and holds the adapter, and ArcXe 0.15.0 maps the
console where it is for the pipe's copies instead of taking a plane's place in video memory. Everything the
presentation code keys on (the GPU wrangler's record of the card with its framebuffer, AGDC object and
accelerator; IOPresentment's map by the first display-class PCI ancestor) is then as on a PC whose firmware lit
the card *(run: the wrangler's lines in WindowServer's log, the rehearsal, the boots below)*.

**What ended WindowServer a second after it took the device** *(run, then read)*. The first boot with the pipe in
the VM went as the PC's one attempt had (section "ArcXeFB on the card"): grant, gone 1.4 s later, clean
withdrawal. The VM survived it and kept the report: `Assertion failed: (Failed to create MetalDevice (non-null)),
function Display`, the assertion "[Where it is decided](#where-it-is-decided-and-what-would-have-to-be-true)" names for
a display with a pipe whose accelerator gives no Metal device. Row 5 of that section's table, "`MTLCopyDeviceForRegistryID`
of that service gives the device in WindowServer: follows from 2 *(read)*", was wrong. Metal (26.6.1,
`_MTLIOAccelCopyDeviceForRegistryID`) does not search its devices by `registryID`: on its notify queue it takes
`acceleratorServicesByRegistryID[ID]` (its own `MTLIOAccelService`, made when the loader registered the service;
if there is none it registers the service and looks once more), that object's `weakDevice` (stored when the
bundle's class answered `initWithAcceleratorPort:`), and returns `[device _deviceWrapper]`. `-[_MTLDevice
_deviceWrapper]` returns nil and `-[_MTLDevice _setDeviceWrapper:]` does nothing; `MTLIOAccelDevice` keeps the
wrapper weakly and answers the wrapper's own `_deviceWrapper`, or itself. A driver on `_MTLDevice` must do the
same or it has no device for any registry ID. `AXMDevice` does now; `tools/arcxe-regid.m` asks Metal the question
in any process (before: nil for a device `MTLCopyAllDevices` lists with that ID; after: the same object).

**Then it composited** *(run, one boot)*. `Metal compositor activated`, `BootSet=M`; CoreDisplay's
`CreateMetalDevice` went on to its library and pipelines without a word; IOPresentment opened the pipe's client
twice (the probe that reads the two capability keys, then the one it keeps); and transactions came at 43 a second,
each for the whole 2560 x 1600 surface: 6,813 completed in 158 s, 7 failed, 1 dropped. Every one waited for the
driver's mark before it was copied. What had only been read is now seen: with a pipe CoreDisplay hands SkyLight
IOSurfaces, the Metal compositor draws into them, and nothing but the pipe writes the framebuffer (the host's
captures show the Metal compositor's drawing of the login window, which differs from the software compositor's in
the clock's translucent numerals, and they show it changing). And the end: a kill of that WindowServer withdrew
the session's objects within 32 ms and the next one, admitted to nothing, logged `Unable to acquire map` and took
the software compositor, as the rehearsal has it.

**A login on it, and what Core Animation asks that its renderer alone had not** *(run, then read)*. The owner
logged in on such a boot; the same WindowServer carried the login and drew the desktop. Two minutes in, Mission
Control made Core Animation compute a backdrop's luminance, and WindowServer ended in `abort_with_payload`:
"Metal failed to build compute pipeline, function=compute_average_luma, (null)". Core Animation builds each of
its kernels with `-newComputePipelineStateWithDescriptor:error:` (`CA::OGL::MetalContext::get_compute_pipeline`),
a selector that is not in the SDK's headers; `_MTLDevice` has it and answers nil with no error. It is the second
method of that kind (after `_deviceWrapper`) that a driver built on `_MTLDevice` inherits as a silent no, and
`tools/arcxe-regid.m --inherited` lists the 106 creation methods that are still the base class's. The compositor
part of section 8's tests had not met it because `CARenderer` in a test program asks for no backdrop luminance.
With the method in the driver the next login held for the quarter of an hour it was left running.
Which of Core Animation's kernels a device can be asked for is decided by its answers: the tile kernels (13 of
the library's 24) only with `-supportsTileShaders`, the imageblock form of the variable blur only with
`supportsFamily:` Apple4 (`MetalContext`'s feature word: one bit for each of Apple1, 2, 3, 4, 5, 7 and 9, then
properties). Those fourteen do not build on this driver and the device says no to both, the first now outright;
the other ten build (`tools/arcxe-kernel.m`).

**What the VM adds to a boot**: WindowServer's `GPUWranglerWaitForPublish` runs into its 60 s limit, because the
kernel's wrangler made a record for the emulated adapter when its PCI device was published and publishes a record
only once a framebuffer, an accelerator or an AGDP client under it has armed it *(read: the three callers of the
function that sets the bit; run: the record's flags, `quiet` alone)*. With Apple's framebuffer on the adapter
that happened at once; the holder is none of the three.

### The corrected plan at 0.13.1 (2026-11-18)

The older plan below is retained as the record of what was known at 0.10.0. These are the current facts:

1. **The one-shot boot service works.** `metal-at-boot=1` is removed from the root-owned config and forced to disk
   before the bare accelerator is published. The parent service is registered before its bring-up thread can publish
   the child. The service can exist before hardware bring-up; the bundle waits for `ArcXeServing`.
2. **WindowServer can have a device.** `windowserver-at-boot=1` becomes one in-kernel grant, not a file WindowServer
   must write. The bundle claims it through `ArcXeAccelerator` client type `0x41584532`, which creates the same
   `ArcXeUserClient` as the direct path. Only after that does the device answer non-headless. A real WindowServer
   logged `Metal compositor activated` and `BootSet=M`.
3. **Read-only host memory was a real defect and is fixed in the ANV layer.** WindowServer gave Core Animation
   buffers backed by `VM_PROT_READ` memory. `IOMemoryDescriptor::prepare` returned `KERN_PROTECTION_FAILURE` when
   asked for a read-write wiring. The ArcXe ANV layer now checks every region of a `MAP_USERPTR` and adds
   `DRM_XE_VM_BIND_FLAG_READONLY` only when the whole range is readable and not writable. Small, large (3840 x 2160),
   untouched and read-only no-copy tests pass on the A750.
4. **The manual pipe is not the current problem.** On 0.13.0, off, AGDC-only and pipe tests all passed. The pipe
   test passed 154 checks, including 300 full-screen transactions at 7.87 ms each, with no new desktop report.
5. **The boot pipe has not carried a frame.** It can map the firmware plane (2560 x 1440, stride 10240, BAR2 offset
   zero on this machine), publish AGDC, and set `ArcXePipeReady`. IOPresentment nevertheless reported `Unable to get
   AGDC information`, `MACH_SEND_INVALID_DEST`, and `Unable to acquire map` before the Metal grant. Its first map
   attempt was before the delayed AGDC publication; waiting only the Metal gate is not enough. A later AGDC open of
   type 2 succeeded, while type 1000 was refused by Apple's base class. These must be understood and fixed before
   another claim of desktop acceleration.
6. **The first withdrawal implementation was wrong.** It synchronously called `metalReset` from `clientClose`, which
   produced a self-deadlock and a userspace watchdog panic. The current source instead sets
   `fWindowServerGonePending` and asks the pipe worker to withdraw. That change is built as 0.13.1 but has not been
   fully verified. A later `debug.arcxe_metal=0` also blocked with clients open. Withdrawal must be redesigned and
   tested as a first-class lifecycle path, not patched incidentally.
7. **Normal ANV connection closure is not process exit.** The current call to `windowServerGone` from
   `ArcXeUserClient::closeClient` can withdraw a live WindowServer's device. Remove that trigger or replace it with
   a real task-exit mechanism. The pipe client's close is a narrower signal, but still needs testing.
8. **Other known details:** `arcxe_trace_write` on a WindowServer client thread causes a sandbox denial for
   `/Library/ArcXe/trace.log`; do not write vnodes in that context. Registry reports can be stale after resets.
   The boot service and AGDC currently have a one-hour timer. No persistent desktop service, mode setting,
   hot-plug, sleep/wake or IOAcceleratorFamily2 accelerator has been completed.

The next boot should happen only after these lifecycle and early-IOPresentment defects are fixed.

### The original plan at 0.10.0

Where it stands. There is no short route ([the route to the screen](#the-route-to-the-screen)). The kernel side
of the middle route is read to its end, built, switched off, and proven on the card by a test program in the
presentation code's part ([above](#the-pipe-built-and-kept-switched-off)). What a compositor asks of the plugin
is there, and what a start costs is paid once ([the cost of a frame](#the-cost-of-a-frame)). The owner has
decided the security question, and the bundle is harmless inside Apple's processes. What is left between this
and a desktop composited on the card is WindowServer itself, and every step of that is taken at a boot.

"Desktop" says whether a stage can disturb the machine's desktop; for those that can, what can go wrong and how
the desktop is got back. Two things hold for every stage that touches WindowServer. **WindowServer decides
everything once, when it starts, and it starts only at boot or after it has ended; its end is the end of the
login session and of every program in it.** So each such experiment costs a session, is made at a boot, for
that one boot, with the owner at the machine. And the machine's own guards hold throughout: SSH does not depend
on WindowServer; `sudo sysctl debug.arcxe_metal=0` and `debug.arcxe_agdc=0` take the service and the object
away and every bring-up does too; `metal=1` and `pipe=1` out of `/Library/ArcXe/config`,
`sudo package/install_metal.sh --remove`, the boot argument `-arcxeoff` (which is the owner's to add) and safe
mode each take the driver's part out of the next start; and the boot guard keeps a bring-up that froze from
being tried again.

1. **Done (stage 19): the kernel side of the middle route**, read, built behind `pipe=1`, run on the card away
   from WindowServer. And **done: what a start would cost** (Mesa's compiled pipelines on disk, the store for a
   user without a home folder), which was stage 3 of the earlier plan.
2. **Next: a WindowServer that starts while the service is there and the bundle refuses it. Small; kext (the
   service at boot, for one boot); desktop: yes.** What it shows is that the first two rows of the table can be
   met without harm. By reading, WindowServer is given an accelerator by the wrangler, gets no device for it,
   logs "System set to use IOP but no display pipes are present", and composites in software as today
   *(inferred)*.
   - *What it needs.* A kext change, and so a reboot besides the boot of the experiment: the service published
     at boot, which nothing does today. A mark in the config (`metal-at-boot=1`, say) that the kext takes out of
     the file before it publishes, so that the boot after is as before whatever happens; publishing early
     enough, which means before WindowServer has waited for IOKit to be quiet, while the driver's own bring-up
     waits twenty seconds at boot for the display stack: the service has to be published without the bring-up,
     as a bare object, which it is. The AGDC object and the pipe stay off (`pipe=1` is not in it). The owner
     at the machine, SSH open, and the owner's yes for that boot.
   - *What can go wrong.* WindowServer ending at its start, again and again (a dark screen, or the login
     window coming back): by reading it should not, because the bundle refuses it and without a pipe a display
     without a device is only logged; it has never been seen. The 21 other processes of the desktop loading
     the bundle at their start instead of hours later: each is refused, as in 46 publishes. A hang of the boot
     that is the machine's own (it has them) taken for the experiment's.
   - *How the desktop is got back.* Over SSH the service taken away (`sudo sysctl debug.arcxe_metal=0`), after
     which launchd starts WindowServer anew; or a reboot, at which the mark is gone; or `-arcxeoff`.
   - *What it does not need*: the pipe, a device for WindowServer, any security setting.
3. **WindowServer with a device and no pipe: the mixed state. Small in code (the gate's rule for WindowServer,
   the headless switch); desktop: yes.** Metal mode, and this display still composited in software: nothing is
   gained on the screen. What it is for: it is the only way to meet what only WindowServer can show (SkyLight
   making its compositor on the device, CoreDisplay adopting it, the forty places that ask for the Metal
   compositor directly) while a failure still leaves a picture, before a pipe makes every failure the
   picture's. What can go wrong, each read above: SkyLight or Core Animation ending the process over a pipeline
   or a texture; windows whose contents the software compositor cannot read; a stall while a shader compiles.
   How it is tried: WindowServer is given a device only while a mark exists that is taken away as the device
   is handed out, so that the WindowServer that starts after a failed one is given none and is as today. How
   the desktop is got back: by itself at WindowServer's next start; else over SSH the list entry or the
   bundle removed, or `metal=0`; else safe mode.
4. **The pipe shown to WindowServer: the first frame composited on the card on this screen. Desktop: yes, all
   or nothing.** Needs 3 without a fault. What the kext still has to get for it: the destination is the
   firmware framebuffer's memory instead of a surface the client names (the kext knows where it is: the plane
   the bring-up reads); the object lets WindowServer in (Apple's `newUserClient`, with its entitlement check)
   and the pipe's client is WindowServer's and no longer root's; the object and the service there at boot,
   by a mark as in 2; mappings kept from one transaction to the next (8.2 ms a frame is too much); every
   transaction completed also while the display sleeps and when WindowServer ends in the middle; and the
   plane record's numbers checked against what CoreDisplay requires of them. What can go wrong: an assertion
   at every start if the device is not there when the pipe is; a picture that stands still if a completion is
   lost; no picture if a capability is wrong; colours that change with the first frame (CoreDisplay starts to
   apply the gamma table itself). There is no fall-back inside a WindowServer that has seen a pipe. How it is
   tried and got back: as 2, at one boot, by a mark the kext clears first.
5. **An accelerator of IOAcceleratorFamily2 and the display engine. The largest; kext, many reboots; desktop:
   yes.** For what a copying pipe cannot give: a surface put on the card's plane instead of copied,
   presentation times and the display's own rate, modes, sleep and wake, a hardware cursor, surfaces that are
   the card's memory, the older accelerated surfaces. As before: the family's headers written from the
   binaries, a subclass with the classes of the table above; `ArcXeFB` run on the card, a pipe's flip, the
   blank interrupt, then mode setting ported from Linux's i915 display code. Nothing of the reference's kext
   may be copied (its licence), and reading it is allowed.

What is large, plainly: stage 5, larger than everything section 8 describes, and not on the way to a first
composited desktop. What decides most now: stage 2, the first time WindowServer starts beside anything of this
driver's, and stage 3, the first time its own code runs on the device. What is the owner's: the reboots, and
each boot at which WindowServer meets something new.

## 10. What a draw and a call cost (0.26.0)

Asked for on 2026-12-04: the driver as fast as Linux's. There was no Linux to measure against (the machine with the
Linux reference on the same card did not answer), so what follows is what was measured on the A750 in the PC, what
was changed, and what Linux does differently where the driver was read against it.

**The benchmark** (`tools/arcxe-bench.m`, built by `build/build_metal_tests.sh`): a few plain things through
Metal's public interface, each timed, with the processor time the process spent in its own code and in the kernel.
`draws`: one pass of 10,000 small textured quads, a buffer offset set for each, a texture for every sixteenth;
`state`: the same with a pipeline state, a buffer and a texture set anew for every draw; `fill` and `depth`: 64
full-screen layers at 2560x1440, blended, and front to back with a depth test; `geometry`: ten million triangles;
`compute`; `submit`: a tiny command buffer committed and waited for; `upload`, `stream`, `readback`; `alloc`:
buffers and textures made and released; `frame`: a small program's frame of 200 draws. It checks nothing, and
`--ref` runs it on a Mac's own device.

**Where the time went** on release 0.25.0 (sampled with `sample` on the benchmark's own process):

- *A draw was 1.5 µs of processor time, a third of it in the kernel.* Each stage's descriptor set was allocated
  and written anew for every draw that had changed a slot, from pools of 64 sets that were made for each command
  buffer and destroyed with it. Mesa gives a descriptor pool a buffer of the card's: a pool made was a buffer
  created, mapped into the address space and into the process, and all of it undone at the end, four to five calls
  into the kernel for every 64 draws. Beside that: the pipeline looked up under a lock and with a 256-byte buffer
  cleared for every draw; the two functions' names asked for at every draw for a trace line that is written only
  when tracing is on; every buffer and texture of a set counted up and down again while the set was written.
- *A call that maps or unmaps a buffer was about 45 µs.* The kext read each page-table entry from video memory
  before it wrote it (a megabyte read through BAR 2 takes 64 ms on this PC, the report's
  `ScreenMiBReadMicroseconds`: half a microsecond an entry), and it had the GuC confirm, for every new
  mapping as for every removed one, that the engines had dropped what they cached. Linux reads its tables from its
  own memory and tells the GuC only when a mapping goes.
- *Making a texture waited for the card*, behind whatever the queue held: the command buffer that sets a new image
  up and clears it was waited for.
- *Reading a texture back* made a buffer of the texture's size for every call: wired memory, zeroed, mapped page
  by page, and given back.

**What was changed.** In the Metal driver: a command buffer's command pool, fence and descriptor pools are reset
and kept for the next one (`axm_vk.c`, `axm_cmd_free`; nothing of one command buffer is seen by the next, and a
lost device keeps nothing); a slot set to what it holds is not a change, and each stage remembers the set it last
wrote and for which module, so a pipeline state that uses the same function binds that set again; a module's
plain buffer arguments, up to four, are dynamic storage buffers, whose offset is given when the set is bound
(`AXMModule`'s `_dyn`; a vertex and a fragment function together stay within the eight the card takes);
`axm_stage_bind` is the one place the three encoders bring a set in step; the pipeline of a draw is read from the
program without a message or a lock once it is made; a trace line's arguments are worked out only when tracing;
the set writer counts nothing it is handed. A new image's set-up is handed to the card and not waited for (the
queue runs it before whatever names the image; the image's end waits for it); `getBytes` and the copy of a surface
through the processor take their buffer from the pool the uploads use. In the kext (0.26.0): the tables' copies
and the mapping that is not announced ([section 2](#2-arcxekext), "Forgetting" and "Reading a table"); Linux's
low-latency hint, which Linux gained after v6.12 (a queue made with `DRM_XE_EXEC_QUEUE_LOW_LATENCY_HINT` has the
key `SLPM_GT_FREQUENCY` of its policy set to "compute", and the GuC is given the strategy that acts on it; config
`low-latency=`); and `sysctl debug.arcxe_freq`, which reads the frequency the GT runs at and, written by root,
sets the lowest the GuC may choose.

**What it came to** on the same PC (median of 30 frames; release 0.25.0, then ArcXe 0.26.0 with the new bundle):

| | 0.25.0 | 0.26.0 |
|---|---|---|
| `draws`: processor time to encode a draw | 1,529 ns | 443 ns |
| `draws`: of a frame's 10,000 draws, time in the kernel | 7.3 ms | 1.1 ms |
| `state`: to encode a draw | 3,434 ns | 1,912 ns |
| `frame`: frames of 200 draws a second | 4,850 to 5,130 | 6,540 to 7,000 |
| `readback` | 543 MiB/s | 3,395 MiB/s |
| a 64 KiB buffer made, touched and released | 130 µs | 59 µs |
| a 512x512 texture made and released | 268 µs | 136 µs |
| `submit`: a tiny command buffer committed and waited for | 152 µs | 131 µs |
| `fill` and `geometry`, with the card at its highest frequency | 97 Gpixel/s, 4.1 Gtriangle/s | 98 to 100 Gpixel/s, 4.1 Gtriangle/s |
| Chrome, a WebGL 2 frame of 5,000 draws with two uniforms each, read back | 31.6 to 34.7 ms | 12.3 ms |

Every check that was run before was run again on it and passed ([RECORD.md](RECORD.md#what-the-card-showed-when-it-was-timed)).

**The frequency, and what was not settled.** The first two boots of that day showed the card slow to raise its
frequency: `fill` ran at 28 to 40 Gpixel/s in the benchmark's 30 frames, and the new sysctl read 800 MHz for the
first second of a full load before 2,200 and 2,400. Raising the floor to 2,400 MHz gave 100 Gpixel/s, and so did
the first run with the low-latency hint. But in the five boots after that the GT was at 2,400 MHz within a tenth
of a second of the load, with the hint, without it, and with `low-latency=0`; three idle minutes did not bring
the slow start back; and the first run after one later boot came out between (64). So the hint is in, the GuC
takes it, and it is off unless a program asks (Linux's default; `low-latency=2` gives it to every queue), and what
made the two boots slow is not known.

**What still separates the driver from Linux's**, largest first as far as reading and these measurements say:

1. *A window's frame is copied twice.* A texture on an IOSurface has an image of its own in video memory; the
   program's frame is copied into the surface's pages, and the compositor copies them into its own image
   ([section 9](#9-windowserver-on-the-card-what-it-would-take)). Linux's compositor reads the buffer the program
   drew into. This wants one buffer of the card's shared by the two processes, found by the surface.
2. *The kext does one thing at a time, and waits.* One lock for every caller and the interrupt; a buffer in video
   memory is cleared by the copy engine and the clear waited for inside it; a removed mapping waits for the GuC
   (most of what is left of the 59 µs above); a job whose turn has not come is refused and tried again, where Linux queues it; every sleeper is
   woken by every interrupt. A tiny job is 107 to 134 µs from hand-over to signalled.
3. *Mesa makes and frees its own buffers as it goes* (a slab given back and taken again while a pass is recorded is
   an unmapping and a mapping). It does so on Linux too; here each costs more, which is what is left of the kernel
   time of `draws`.
4. *BAR 2 is 256 MiB* ([DEVELOPMENT.md](DEVELOPMENT.md)): a buffer the processor must reach lies in system memory
   once half of that is used, and the card reads it over the bus.
5. *The plane's flips are polled* every millisecond, and macOS's vertical blank is a timer, not the pipe's.
6. *In the Metal driver*: a draw that changes its pipeline and both sets is still 1.9 µs, most of it Mesa's own
   work for a pipeline bound and two sets written; a barrier of everything before every pass, dispatch and copy;
   every buffer in system memory, private ones too; pipelines for other primitive types made at the first draw;
   no pipeline cache of Mesa's in a sandboxed process.

Found on the way and left: the trace's line at the start of a bring-up names more options than the 480 characters
a trace line holds, so the last of them (`low-latency=` among them) are not in the file.
