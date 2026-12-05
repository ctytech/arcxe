# ArcXe: the development record

> [!NOTE]
> **This page is a record, not a guide.** Each part says what was true, and what was measured, when it was
> written; a statement found wrong later is marked `(Corrected <date>: ...)` where it stands, never rewritten.
> For what works today, see the [README](../README.md#what-works). To build, test, install from a checkout or
> change a setting, see [DEVELOPMENT.md](DEVELOPMENT.md).

| Part | What it holds |
|---|---|
| [The overview at ArcXe 0.13.1](#the-overview-at-arcxe-0131) | the dated notes of 2026-11-18 and 2026-11-28, and the project's overview as it stood before the desktop |
| [Status](#status) | every piece of the driver, its state, and how it was checked; what the A750 reported at levels 1 to 8 |
| [What the card did differently at level 8](#what-the-card-did-differently-at-level-8) | where the card differed from the model once its register state was set up as Linux sets it |
| [What the card showed at level 9](#what-the-card-showed-at-level-9) | the calls Mesa's Vulkan driver makes, run on the A750 |
| [What the card showed with Mesa's Vulkan driver](#what-the-card-showed-with-mesas-vulkan-driver) | Mesa's Intel Vulkan driver built for macOS: the first triangle and compute shader |
| [What the conformance tests showed](#what-the-conformance-tests-showed) | Khronos's Vulkan conformance tests: 252,646 cases, what passed, what is not supported, what did not pass and whose it is |
| [What the card showed with Metal](#what-the-card-showed-with-metal) | the Metal driver on the A750, compared with an Apple GPU: [what of Metal there is](#what-of-metal-there-is), [Apple's frameworks](#apples-frameworks-broadly), [a window](#a-window-drawn-by-the-card), [the compositor's part](#the-compositors-part), [Core Animation's own pipelines](#ca-own-pipelines), [beyond the renderer](#beyond-the-renderer), [inside Apple's processes](#inside-apples-processes) |
| [How it was put together, before the desktop](#how-it-was-put-together-before-the-desktop) | the diagram of the pieces as it was drawn before WindowServer composited on the card |

## The overview at ArcXe 0.13.1

This was the project's README until 2026-11-28, when a short one took its place ([../README.md](../README.md)). It
is kept whole: the status table with how each piece was checked, what the card showed at each level, the Mesa,
conformance and Metal results, every setting of the config file, and what is left. Commands are given from the
repository's root. (Corrected 2026-12-04: the parts that are a guide, building and testing, installing from a
checkout, every setting of the config file, the file map and what is left, are in [DEVELOPMENT.md](DEVELOPMENT.md)
since that day; this page keeps the record.)

> **2026-11-28: WindowServer composited on the card, and the frames reached the screen** — once, in the new test
> machine, on the login window. The test machine is now a virtual machine (Proxmox, the A750 passed through; the
> same disk and card: [docs/TEST-VM.md](TEST-VM.md)). Once the card's BAR 2 was set to 256 MiB on the host
> (macOS cannot place the 8 GiB one the host's firmware gives it), everything below the desktop ran there as it did
> on the PC, at the first attempt. In the VM no firmware lights the card and the screen is the emulated adapter's,
> so ArcXeFB 0.3.0 (`arcxefb=2`) adopts that screen and ArcXe 0.15.0 aims the display pipe at it (0.15.1 makes
> the pipe's counts readable while it runs; 0.15.2 keeps a refused bring-up from taking a live session apart). The first boot
> with the pipe ended as the PC's had, WindowServer gone a second after it took the device, and here it left a
> report: CoreDisplay's assertion that it got no Metal device for the pipe's accelerator, because Metal finds a
> device for a registry ID through a method (`_deviceWrapper`) that its base class answers with nil. With that
> method in the Metal driver, the next boot's WindowServer logged `Metal compositor activated`, `BootSet=M`, and in
> 158 s sent 6,813 frames of 2560 x 1600 through the pipe (43 a second), which the host's captures of the VM's
> screen show; killed on purpose, it was followed by a WindowServer on the software compositor. Later that day the
> owner logged in on such a boot and the desktop (menu bar, Dock, widgets, windows) was composited on the card for
> two minutes, until Mission Control made Core Animation ask for a compute pipeline by a method the driver did not
> have, which ends WindowServer; the method is there now, and on the next such boot the owner logged in, used the
> desktop for some minutes and called it working. **It is still a one-boot experiment that has been used for
> a quarter of an hour at most, and the card's own outputs are dark.** (The fourteen of Core Animation's kernels
> that do not build on the driver are ones it asks only of a device with tile shaders or an Apple GPU family,
> which this one says it is not.) The paragraph below is the state at the physical PC's end.

> **Development handoff, 2026-11-18 (ArcXe 0.14.0):** the desktop is **not accelerated yet**. The boot session's
> lifecycle is fixed and was run on the A750 as a rehearsal (no deadlock on withdrawal; a close is no longer taken
> for WindowServer's exit; its real exit withdraws everything within 50 ms). The AGDC object can now exist before
> IOPresentment's one map attempt. **But a new finding blocks the display pipe on this machine as it is**:
> CoreDisplay switches IOPresentment off for the life of WindowServer unless some `IOFramebuffer` class name
> contains "Intel", "AMD", "NVDA" or "AppleParavirt"; both framebuffers here are Apple's `IONDRVFramebuffer`, so
> no frame can reach a pipe whatever AGDC and the accelerator do. **Done since (ArcXeFB 0.2.0, verified on the
> A750):** the project's own framebuffer, class `ArcXeIntelFramebuffer`, now owns the card's display; the desktop
> is stable on the software compositor and CoreDisplay this time entered the IOPresentment path, confirming the
> vendor test. **Then (09:08–09:47) 19 boots for the pipe on it:** once the pipe was ready and WindowServer took
> the device, and was gone within a second; but no boot that ran the bring-up survived (7 of 7), and 7 of 12 with
> the driver off did not either, against 2 of 12 before ArcXeFB. ArcXeFB 0.2.0 registers no power driver (its
> framebuffer stays in power state 0). ArcXe 0.14.1's boot heartbeat then caught a **PCIe fatal error on the
> processor's link to the card early in some boots, with Apple's framebuffer too**: the machine's, not the driver's;
> only boots with ArcXeFB died of it. ArcXe 0.14.2 then showed **the GPU itself dropping off the bus behind the
> card's own PCIe switch** in those boots (a hardware or firmware matter, to be checked at the machine).
> Installed now: ArcXe 0.14.2 (idle) and ArcXeFB 0.2.2, whose power states now match Apple's framebuffer's.
> Installed now (11:17): ArcXe 0.14.3 and ArcXeFB 0.2.4, with durable step and PCIe-error lines. They showed the
> card **already gone before ArcXeFB starts** in the boots that die, which then die with Apple's framebuffer too:
> ArcXeFB is not the cause; the card's dropping out early in boot is, and that is for the hardware side. Read docs/HANDOFF.md
> (section 0) before building, installing or booting anything.
> Later sections are the historical bring-up record; where they conflict with the handoff, the handoff is current.
> (Corrected 2026-12-04: the handoff, docs/HANDOFF.md, is no longer in this repository; it is kept on the
> development machine.)

A driver for Intel Arc A-series cards (DG2: A750, A770, A580, A380, A310 and the mobile parts) on macOS 26 Tahoe and
macOS 15 Sequoia, on Intel Macs and OpenCore PCs. It is built the way
[nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver) is built for NVIDIA cards: the
vendor's own open-source driver logic runs in a kernel extension over a small macOS layer, a framebuffer kext owns
the display, and a Metal driver on top of Mesa's Vulkan driver does the rendering.

**It does not accelerate the desktop yet.** What exists today is the bottom of that stack, up to a Metal
program's own window: an ordinary Metal program compiles its shaders from Metal source and draws into a texture
on the card ([Metal](#what-the-card-showed-with-metal)), and into the drawables of a layer in a window, which
the desktop's compositor then puts on the screen without the card
([a window](#a-window-drawn-by-the-card)). Underneath that: the card is identified and
read out, its GuC firmware is loaded, authenticated and answering, the driver hands the GuC a context whose batch
the render engine executes (level 3), it manages video memory: buffers in it, address spaces that map them the
way the card requires, and mappings changed while the GPU is running (level 4), and it runs several contexts at
once and uses the copy engine to clear and copy buffers, so that a buffer made for a process starts out as zeroes
(level 5). At level 6 it records the default context image of each engine, so that a new context starts from
known register state, and then serves processes: a user client that takes the calls of Linux's `xe` interface
(buffers, address spaces, contexts, jobs, sync objects) with Linux's own structures. A test program run as an
ordinary process on the A750 machine has written batches and had the card's render and copy engines execute them.
At level 7 it takes the card's interrupt, so that a wait for the GuC or for a job sleeps until the card says so
instead of looking again and again.
At level 8 it sets the card up the way a 3D job expects to find it: Intel's workarounds and tunings in the
registers of the GT, of the engines and of every context, the list of registers a process's batch may use, the
cache-control (MOCS) table, the GuC's frequency control, and a timer that takes away a job that never ends even
when nobody waits for it.
Level 9 (ArcXe 0.8.0) is not a level of the bring-up but the rest of the interface: every call Mesa's Intel
Vulkan driver (ANV, read at `mesa-26.3.0-rc3`) makes to Linux's `xe` driver on a DG2 is now answered, except those
that hand out or take a file descriptor, which cannot exist on a macOS user client; what the Mesa side has to do
instead of each is written down ([docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), "Level 9"). A test program makes those calls in ANV's order, from device creation to a
submitted and waited-for batch to teardown (`arcxe-client --anv`); it has run as a process on the A750, alone,
twenty times in a row and three at once, and processes that exit in the middle of it leave nothing behind.
On top of that, Mesa's Intel Vulkan driver itself now builds for macOS (`build/build_anv.sh`: Mesa `mesa-26.3.0-rc3`
plus a patch of about 210 lines and a small layer that turns Mesa's DRM calls into calls to ArcXe) and runs on
the A750 through the same kext: a test program that loads `libvulkan_intel.dylib` directly has drawn a triangle
into an offscreen image and had a compute shader fill a buffer, both checked value by value. Those are the first
shaders this stack has run on the card. A part of Khronos's Vulkan conformance tests has since run on it:
252,646 cases chosen for what the kext and the port do, of which 170,626 pass, 82,017 are not supported, two
fail and one crashes, none of the three through this driver's doing
([below](#what-the-conformance-tests-showed)). Metal is the newest part (ArcXe 0.9.0): the kext can publish the
service Metal looks for, on request and for a time; `ArcXeMTLDriver.bundle`, a Metal driver written for this
project on top of Mesa's Vulkan driver, is loaded by Metal.framework itself; and a test program that uses only the
public Metal interface does on the A750 what Metal programs that draw into textures do: shaders from Metal source
with buffers, textures and samplers as arguments, render passes with depth, stencil, blending, several targets
and multisampling, kernels, copies, reads and writes from the CPU, and a shader that never ends. What Apple's
tables give every Metal device is there (heaps, function constants, reflection, visibility results, store
actions given late, programmable sample positions, samplers with coordinates in pixels, and now argument
buffers), so the device answers yes to the lowest GPU family, Common1, and no to every other. The same program
runs on a Mac's own Metal device, and the two agree: 767 of 822 results byte for byte, 55 within the tolerance
the test states, none apart ([what of Metal there is](#what-of-metal-there-is)). And Apple's own frameworks
were run through the driver broadly, offscreen, each case compared with what Apple's device gives for the same
call: 244 cases of Core Image (every built-in filter that takes ordinary inputs), 123 kernels of Metal
Performance Shaders, 72 scenes of SceneKit and 42 of SpriteKit. 473 of the 481 agree; of the eight that do
not, five are Core Image filters whose result differs between two versions of macOS whoever renders them, two
are SceneKit pictures in which the anisotropic filter shows, which each card does its own way, and one is
SpriteKit's doing ([the frameworks, broadly](#apples-frameworks-broadly)).
**And there is a window.** A `CAMetalLayer` gets its drawables from the driver, and a window of the test
program's own, with a layer, an `MTKView`, an `SKView` and an `SCNView` in it in turn, was drawn by the A750
on the machine's own screen, resized, moved, covered, minimized and killed, while WindowServer composited as it
did before, without a GPU driver ([a window](#a-window-drawn-by-the-card)).
**And the compositor's own renderer runs on the card, in a program of the project's.** Core Animation's
renderer, the code WindowServer composites with, was handed a texture of the device and the layer trees of a
desktop (windows with shadows and rounded corners, a menu bar and a dock that blur what is behind them, text,
IOSurfaces that another process draws into), at the screen's 2560 x 1440, offscreen: 24 pictures, each compared
with what an Apple M4 draws for the same tree, none apart but one that differs by the two systems' Core
Animation; a desktop takes 7 ms a frame ([the compositor's part](#the-compositors-part)). What a compositor
asks of a device beyond that renderer is there as well: the queues its handlers run on, events that keep a
client's frame and the compositor in step (also between two processes), and SkyLight's and CoreDisplay's own
pipelines, all of them built from their own shader libraries and drawn with on the card
([beyond the renderer](#beyond-the-renderer)).
**WindowServer has entered Metal mode in a one-shot experiment, but the desktop is not accelerated.** The
current 0.13.1 code can publish the service at boot, give one WindowServer a device through the accelerator's
client, and map the firmware's 2560 x 1440 framebuffer as a pipe destination. Real WindowServer runs exposed and
helped fix read-only host-pointer imports. The remaining boot-pipe experiment is not working: IOPresentment tries
its map before the delayed AGDC publication, an AGDC type-1000 open is refused, and withdrawal/lifecycle paths have
blocked or killed the experimental WindowServer. No display transaction has completed on this path. An
accelerator kext of Apple's family and mode setting remain separate, larger work.

## Status

| Piece | State | Checked how |
|---|---|---|
| `ArcXe.kext` level 1: identity, power-controller and memory-training checks, force wake, video memory layout, global GTT, what the firmware left on the display | works | **on an Arc A750** (macOS 26.6.1, OpenCore 1.0.7): about 25 runs on the running system, 1 at boot; and on a register-level model of the card |
| `ArcXe.kext` level 2: host memory in the global GTT, WOPCM, GuC firmware upload and authentication, hwconfig request | works | **on an Arc A750**: 7 of 7 runs, GuC 70.53.0 running 6-8 ms after the upload, 780-byte hwconfig table received; and on the model, also with Intel's real image |
| `ArcXe.kext` level 3: GuC reloaded with the full ADS, register steering and PAT, the GuC's buffer-based message channel, the render engine, one context with its own page tables, a self-test batch | works | **on an Arc A750**: 34 of 34 runs reached `first-batch` (the first attempt included), the batch's write in host memory 60-98 µs after submission; 32 through the context's page tables, 2 through the global GTT; the GuC confirmed giving the context back every time. Since build 0.3.0 its address space is level 4's code: 29 more runs, all passing. And on the model, where its failure paths are tested (on the card nothing in it has failed yet, so they have not run there) |
| `ArcXe.kext` level 4: video memory manager, buffer objects in system and video memory, four-level page tables with 4 KiB, 64 KiB, 2 MiB and 1 GiB entries, bind and unbind with range invalidation through the GuC, scratch, a memory self-test | works | **on an Arc A750**: walked one stage at a time, each stage passing the first time it ran there, then 21 of 21 full runs: a batch run from video memory wrote and read buffers within and beyond BAR 2 through every entry size (1 GiB entries with a 1 GiB and a 4 GiB buffer), unmapped addresses read as zero, and a mapping replaced under a running batch was followed. One control run with the invalidation switched off failed as it should: the GPU's store went to the buffer that had been unmapped. And on the model, where 61 deliberately injected bugs were tried against the tests |
| `ArcXe.kext` level 5: contexts as objects with GuC IDs of their own, the copy engine, a context on it with its own address space (Linux's `xe_migrate`), clearing and copying buffers with it, a buffer for a process cleared when it is made | works | **on an Arc A750** (build 0.4.0): walked one stage at a time, each stage passing the first time it ran there, then 22 of 22 full runs: two contexts registered at once ran a batch on the render and on the copy engine; the copy engine cleared 10 MiB of video memory beyond BAR 2 (samples written there by the render engine read as zero afterwards), copied system memory into video memory and back (2.6 million dwords unchanged), and a buffer for a process created where that data had been read as zero. Also with buffers of 64 KiB, 1088 KiB and 64 MiB and with each experiment switch. One control run with the clearing switched off failed as it should: the new buffer held the old data in every dword. Levels 1 to 4 were run again on this build and pass. And on the model, where 183 deliberately injected bugs were tried against the tests |
| `ArcXe.kext` level 6: default context images (Linux's `xe_gt_record_default_lrcs`) and the GuC's golden contexts; clients: handles, Linux's `xe` calls for device queries, buffers, address spaces, binds, exec queues, exec and binary sync objects; a client test inside the driver; `ArcXeUserClient` | works | **on an Arc A750** (build 0.5.0): walked one stage at a time, each stage passing the first time it ran there, then 15 of 15 full runs; and **from processes**: `tools/arcxe-client` ran 36 times (once as an ordinary user, once as three processes at the same time), every check passing: about 226,000 jobs written in the process and executed by the card, 52 to 56 µs at best from the exec call to the job being found finished, 63 to 65 µs on average; a second connection found neither the first one's memory nor its register; a batch at an unmapped address and batches that never end cost only their own context; processes that exited with everything open, one with a job still on the engine, left nothing behind. One control run with contexts started from the empty image failed as it should: the second client read the register the first had loaded. And on the model, where 129 deliberately injected bugs were tried against the tests |
| `ArcXe.kext` level 7: the card's interrupt (MSI): Linux's top-level handler and GT interrupt registers, the GuC's messages handled when it interrupts, a job's end noticed from its engine's user interrupt; waits that sleep, in the core and for clients; a self-test | works | **on an Arc A750** (build 0.6.0): walked one stage at a time, each stage passing the first time it ran there, then 25 of 25 full runs: macOS gave the card's MSI to this driver beside its own framebuffer driver; with everything masked the line stayed quiet; every wait for the GuC and for a job on either engine slept and was ended by its interrupt, none by the clock; and **from processes**: `tools/arcxe-client` ran 28 times with waits asleep, about 398,000 jobs, 399,914 interrupts delivered, every check passing. Exec to done over runs of 2000 to 150,000 jobs: 65 µs on average with the best job of a run at 46 to 57 µs, where polling on the same build takes 62 to 65 µs on average and 43 to 52 µs at best: the same on average, a few microseconds slower at best, for about 40% less CPU time. Two control runs with an interrupt left masked failed as they should. Levels 1 to 6 were run again on this build and pass. And on the model, where 200 deliberately injected bugs were tried against the tests |
| `ArcXe.kext` level 8: the register state a 3D job relies on: Linux's rule tables (`xe_rtp`) with the workarounds, tunings and whitelists of a DG2, by subplatform and stepping; the default context images recorded again from a workaround batch; the MOCS table; the GuC's list of registers to restore after an engine reset, with the whitelist slots, the MOCS registers and the steering of replicated registers; the GuC's frequency control (SLPC); a timer for jobs that never end; a self-test | works | **on an Arc A750** (builds 0.7.0 and 0.7.1, one boot each): the seven stages walked with `stop-after`, each stage's control run first and failing where it should, then 28 of 28 full runs (20 of them in a row) and 2 more with frequency control left off: 13 GT registers, 9 and 1 engine registers, 12 whitelist slots per engine and 32 MOCS registers read back; the context workarounds and all 50 state instructions found in the recorded image, in a new context after another had changed them, and in a process-style client's context as the hardware saved it; the GuC's frequency control running 0.5 to 0.75 ms after it was asked, the GT at 600 MHz idle and up to 2400 MHz with a job on the render engine; a job that never ends, with nobody waiting, lost its context 503 to 511 ms after it was submitted (its limit: 500 ms), and after the engine reset that cost, the engine's workarounds, its whitelist slots and the MOCS table still held their values. **From processes**: `tools/arcxe-client` ran 26 times against a level 8 device (three at once twice, once with one of the three hanging), about 460,000 jobs, every check passing. The first build stopped at stage 42 on the card: the card answers a refused register read differently from the model. Two more differences were found on the running system before the second build, one of them a defect in what Linux `xe` v6.12 gives the GuC ([below](#what-the-card-did-differently-at-level-8)). Levels 1 to 7 were run again on this build and pass. And on the model, where 575 deliberately injected bugs were tried against the tests |
| `ArcXe.kext` 0.8.0, "level 9": the calls Mesa's Vulkan driver (ANV) makes that were missing: timeline sync objects (wait, signal, query, transfer; in exec and in bind), bind queues, a `MAP` that replaces what its range held and an `UNMAP` of any range (mappings and 2 MiB / 1 GiB entries are parted), user pointers, the engine timestamp query, `DRM_IOCTL_VERSION` and `DRM_IOCTL_GET_CAP`. Also: RC6 goes back to what was found when it is taken from the GuC, and stage 41 shows what a whitelist slot does with an entry of its own | works | **on an Arc A750** (one boot, 48 bring-ups): `arcxe-client --anv` passed every check the first time it ran there and in 71 complete sequences in all (1407 calls and 217 jobs each): 40 alone, 20 of them in a row, one 2000 submits long, at levels 6, 7 and 8 and with RC6 under the GuC; 30 as three processes at once; 1 as an ordinary user. The card read and wrote a process's own pinned memory. 17 processes exited in the middle, holding pinned memory, sparse binds, queues and buffers, 8 of them with a thread asleep waiting for a timeline point of a job that never ends: afterwards memory in use was what it had been (0 KiB system, 35008 KiB video) and the next sequence passed. The old test program: 24 runs, all its modes, every check passing. Levels 1 to 8 pass on this build (20 full level 8 runs). Stage 41's test entry showed in 27 of 27 runs that a slot, and nothing else, gives a batch a register. `pc-gucrc=1` ran for the first time: RC6 went to the GuC and back, the two registers were as found, and the GT still sleeps ([below](#what-the-card-showed-at-level-9)). And on the model: 12,037 checks of its own, the same call sequence with the driver's memory failing at each allocation in turn, and 275 deliberately injected bugs, of which 268 fail checks, 3 make the test program fall over (one of them after failing 15 checks) and 4 pass, each for a reason that is written down |
| `ArcXe.kext` 0.8.1: every view of a buffer in a process is a mapping of its own. In 0.8.0 a process that mapped a buffer twice got the same mapping twice, and giving one view back took the other too | works | **on an Arc A750** (one boot, at the first attempt, no new panic report): `arcxe-client` now maps a buffer twice and gives one view back, in system and in video memory. On the loaded 0.8.0 that failed 4 of its 54 checks, and nothing else; on 0.8.1 all 56 pass (two addresses 64 KiB apart, the second view readable after the first is gone). Levels 1 to 8 pass on this build, as do `arcxe-client --anv` alone, ten times in a row and three at once. And on the model, which now does with IOKit's mapping options what IOKit does: the test fails 12 checks without `kIOMapUnique`; of five injected bugs three are caught there, one (a wrong value for the flag) stops the kext build, and one (system memory always mapped write-combined) survives, because the model does not know how a view of system memory is cached |
| `libvulkan_intel.dylib`: Mesa's Intel Vulkan driver (ANV) for x86_64 macOS, from Mesa commit `90a959eb` (`mesa-26.3.0-rc3`), `anv/anv-macos.patch` and the layer in `anv/arcxe/` that makes Mesa's DRM calls calls to ArcXe; no window system; the on-disk shader cache is compiled in and off unless the Metal driver names it a folder; nothing that passes a file descriptor is offered | works, headless | **on an Arc A750** (ArcXe 0.8.0, and everything again on 0.8.1, at level 8): `tools/arcxe-vk` loads the driver without a Vulkan loader. ANV found the card (Vulkan 1.4, 7872 + 256 MiB on the card, 1024 MiB of system memory) and created a device at the first attempt; a triangle with a colour at each corner, drawn into a 256 x 256 image and read back, was right at the first attempt in all 65,536 pixels (8192 of 8192 covered, clear colour exact, no channel off); a compute shader wrote 65,573 values, all right; waits timed out when they should, the card's clock and the CPU's agreed to 3 µs over 26 ms, and the card filled memory of the process itself (a host pointer). 1000 frames on one device, 50 devices in a row, five processes at once and 48 processes that exited in the middle: about 200,000 checks (130,000 on 0.8.0, 70,000 on 0.8.1), none failed, with a debug and with the release build, and memory in use on the driver was afterwards what it had been (0 KiB system, 35,008 KiB video). The picture read back on 0.8.1 is the same file as on 0.8.0. The build is reproducible: two release builds gave the same file. Since then the patch has three more changes, which the conformance tests of the next row asked for (two extensions that need a window system are offered only with one; a fence in Mesa's tracing code is set up before it is used). On that build `arcxe-vk` passes again: once (126 checks), 1000 frames (10,122), through the shim the tests use, with the build with assertions, and after a job that never ends |
| Khronos's Vulkan conformance tests (dEQP-VK, `vulkan-cts-1.4.6.2`), a subset: 252,646 of the suite's 3,247,552 cases in 21 groups, what the kext is asked for directly whole or nearly (objects, buffers, memory, synchronization, sparse binds, draws), the rest of Vulkan sampled; built by `build/build_deqp.sh`, run by `tests/cts/` | 170,626 pass, 82,017 not supported, 2 fail, 1 crashes, none times out | **on an Arc A750** (ArcXe 0.8.1 at level 8, as an ordinary user, 86 minutes): every case that ran of memory, synchronization, sparse resources, draws, render passes, pipelines, compute, descriptors, shaders, textures and ray tracing passes. The three that do not: a case that tests the Vulkan loader, which is not there; a version check Mesa's CI leaves out for every driver; and a case that crashes on Linux too wherever there is no compute queue. Two more failed in the first run and were the port's (two extensions offered without the one they depend on): fixed in the patch, as is a third defect of the port that only a build with assertions showed (a fence in Mesa's tracing code that is valid uninitialised only on Linux). No defect of the kext was found. After each of the 21 groups the driver had what it started with in use (0 KiB system, 35,008 KiB video) and `arcxe-client` passed. 15,417 of the unsupported cases want a queue the kext does not provide yet (the compute engines). Also: 119,405 of the cases with four processes at once, none ending differently; the synchronization groups with two queues on the render engine, 5,720 more cases running and passing; 178,654 cases with a build of the driver with assertions, which stopped on three assertions, none of them about anything the kext answers; and a job of ANV's that never ends, alone and beside a process that is drawing ([below](#what-the-conformance-tests-showed)) |
| Install / uninstall / firmware fetch | works | installed and updated many times on the A750 machine; uninstall not yet run there |
| `ArcXeFB.kext` 0.3.0: the same framebuffer on a console that is another display adapter's (boot-arg `arcxefb=2`: the card in a virtual machine, where no firmware lights it and the screen is the emulated adapter's), with a second class that keeps Apple's firmware framebuffer off that adapter; and `ArcXe.kext` 0.15.0: the boot session's display pipe aimed at that console, and the boot console's mode where no pipe of the card's runs | works | **in the VM** (2026-11-28, with `arcxefb=2 gfxrst=4`, which the owner allowed): at its first boot `ArcXeIntelFramebuffer` adopted the emulated adapter's 2560 x 1600 console and `ArcXeConsoleHolder` held the adapter; the login window is in the host's capture of the screen, power state 2, CoreDisplay in the IOPresentment path; `tests/metal/run_lifecycle.sh` all scenarios; 0.15.0 alone before that: levels 1 to 8, `arcxe-client` 56 and 72, `tests/metal/run_pipe.sh` off, agdc and pipe (155 checks, 300 transactions at 10.78 ms); the decision where a console may lie is plain C with 32 host checks on the VM's own numbers. A cost: WindowServer waits 60 s at boot for the GPU wrangler, which never publishes the held adapter |
| `ArcXeFB.kext`: IOFramebuffer on the firmware-lit display (class `ArcXeIntelFramebuffer`, boot-arg `arcxefb=1`, with WhateverGreen `gfxrst=4`) | runs, **boots unreliable** | **on an Arc A750** (0.2.0, 2026-11-18): owns the card's display, the desktop comes up on the software compositor and CoreDisplay turns IOPresentment on for it; but since it was installed 20 of 30 boots did not survive (2 of 12 before), and 0.2.0 registers no power driver (power state 0 all along). 0.2.1 (Apple's three power states) is built, not run. Installed only with `install.sh --with-fb` |
| The media and compute engines, a scheduler in front of the GuC | not started | contexts run on the render and the copy engine; a job goes to the GuC when it is given |
| Moving buffers out of video memory when it is full (eviction) | not started | a buffer stays where it was made |
| What ANV does not call: user fences and `WAIT_USER_FENCE`, queues wider than one engine, long-running and fault-mode address spaces, prefetch, a transfer that waits for a submit; the OA (performance) interface; what is newer than Linux v6.12 (PXP, the fault query, the low-latency hint) | not started | these calls answer `EOPNOTSUPP`, `EINVAL` or `ENOTTY` as Linux v6.12 would, and ANV takes each as "not there" |
| Calls with a file descriptor: PRIME, sync files and sync-object descriptors, `mmap` on the device, the DRM device nodes, the performance stream | cannot exist | a connection to an `IOUserClient` is not a file. Nothing was invented in their place; the table in `docs/HOW-IT-WORKS.md` says what a Mesa port does instead of each |
| `ArcXe.kext` 0.9.0: the service Metal looks for. An `IOAccelerator` under the `ArcXe` service with the bundle's name and class, and nothing else of an accelerator. Off unless the config says `metal=1`, the bring-up was asked for by hand and the device serves; then `sysctl debug.arcxe_metal=<seconds>` publishes it and a timer takes it away. Never at boot. Also: the job timer's log line no longer says nobody was waiting | works | **on an Arc A750** (one boot, up at the first attempt, no new panic report): levels 1 to 8, `arcxe-client` (56 checks), `arcxe-client --anv` (72) and `arcxe-vk` (126) pass on it; without `metal=1` the switch is refused; published for 20 s with no bundle installed, the timer took it away on time and WindowServer, Dock, Finder and loginwindow were the same processes afterwards, with nothing in WindowServer's log. And on the model, which has a registry, a timer and Metal's loader as read from Metal.framework: 39 injected bugs, all caught (two of them only after a check was added for each) |
| `ArcXeMTLDriver.bundle`: a Metal driver on Mesa's Vulkan driver, written for this project (`metal/`), loaded by Metal.framework. What ordinary Metal programs use: buffers, textures (1D to cube arrays, 3D, multisample) and samplers as shader arguments, arrays of textures, vertex descriptors, indexed, instanced and indirect draws, 64 pixel formats, depth and stencil, blending, 8 colour attachments, multisampling with resolve, compute, the blit encoder, heaps, function constants, reflection, visibility results, CPU reads and writes, command buffer status, handlers and errors ([the table](#what-of-metal-there-is)); shaders through Apple's compiler, the system's own LLVM and the translator in `translator/` (LGPL-3.0-or-later, a library of its own). `supportsFamily:` answers yes to Common1 and no to every other family; argument buffers are there (tier 1 is what the device says). A process gets a device only if it asked for one, and WindowServer never | works | **on an Arc A750**, as an ordinary user, through Metal's own loader. The first triangle was right in all 65,536 pixels the first time it ran, and `tests/metal/run_metal.sh` (1000 and 20,000 frames on one device, 20 processes in a row, five at once, 24 that exited in the middle) passes as it did, on the driver as it is now. All of Metal that is there: `tests/metal/run_parts.sh`, every part once (2,591 checks, none failed, no known limit left), five times in one process, by three processes at once, a kernel that never ends alone and beside a process that draws, every part again after it, and the same with Mesa's assertions on (none fired). The same program on an Apple M4: 2,522 checks, none failed; the two machines' results compared value for value: 822 results, 12,150,250 values, 767 results equal byte for byte (all 661 that Metal defines exactly), 55 within their tolerance. **Apple's frameworks, handed the device**: Core Image, MetalKit, Metal Performance Shaders, SpriteKit and SceneKit all took it and drew; 11 pictures, 8 byte for byte what the M4 drew, 3 within 1 of 255. **And asked for what they have** (`tests/metal/run_broad.sh`): 481 cases, every one with a result on the card, 473 agreeing with Apple's device ([the table](#apples-frameworks-broadly)). A kernel that never ends: `MTLCommandBufferErrorTimeout` after 5.0 s (after 0.65 s beside another process, when the card's firmware resets the engine first), `MTLCommandBufferErrorAccessRevoked` for everything after it in that process, and the next process draws. After each run the driver had in use what it had before (0 KiB system, 35,008 KiB video), `arcxe-client`, `arcxe-client --anv` and `arcxe-vk` passed, and the desktop's processes were the same processes. Nine defects found in the translator and fixed there (one earlier, four with argument buffers, three by the frameworks, and the one those left: it read zero through a pointer it could not follow, and refuses now, which sends such a kernel the way that follows it), one omission made up for in the driver. **GPU family Metal3** since 2026-12-05, not yet in a release: tessellation, mesh shaders, ray tracing, function tables, binary archives, fast resource loading ([below](#what-the-card-showed-with-metal-3)). **Drawables and a window**: the next row. Until 2026-11-16 macOS refused to load the bundle into WindowServer and Finder (library validation); since the machine's owner changed its boot arguments it is loaded there, and refuses them itself ([below](#what-the-card-showed-with-metal)). The project changed no security setting |
| Drawables: a `CAMetalLayer` on the device (`nextDrawable`, the texture on the layer's IOSurface, `presentDrawable:`), with the surface's own pages given to the card, which writes each frame into them | works | **on an Arc A750**: without a window over SSH (244 checks, the frames read back from the IOSurfaces, the same on an Apple M4), and in a window of the test program's own on the machine's screen: a layer, `MTKView`, `SKView`, `SCNView`; resize, move, cover, minimize; 3,603 frames in 120 s; the process killed while presenting; the service's timer running out. Every presented surface read back and checked, none wrong; WindowServer and the desktop untouched. A frame of 2560 x 1440 costs 3.2 ms from commit to completed (25 ms when the rows went through the CPU) |
| The compositor's part: Core Animation's renderer (`CARenderer`, the code WindowServer composites with) on a texture of the device, drawing layer trees of the kind a desktop has at 2560 x 1440: layers with alpha, rounded corners, shadows, masks, gradients, shapes, text, transforms, pictures, IOSurfaces (also one another process draws into), a video frame, Core Animation's filters and blend modes, backdrop blur, 2,400 layers, a whole desktop | works | **on an Arc A750**, offscreen, over SSH: 223 checks, and 24 pictures compared with an Apple M4's for the same trees: 3 equal, 20 within their tolerance, 1 that differs by the two systems' Core Animation, none failed; a desktop in 7.05 ms a frame (11.4 before a surface that has not changed stopped being copied). One defect of the driver found and fixed on the way (a pass that reads its own target). The pictures are the same byte for byte with Mesa's cache on disk off, cold and warm; the test compares frames only once Core Animation has made its own pipelines (stage 19's 6 failures were the test's: [Core Animation's own pipelines](#ca-own-pipelines)) |
| What a compositor asks beyond that renderer: the dispatch queues of a command queue, shared events and the two event commands of a command buffer, `isHeadless` as a setting, a store of translated shaders on disk, and SkyLight's and CoreDisplay's own pipelines | works, in the test program | **on an Arc A750**, offscreen, over SSH, through Metal's loader: 174 checks, none failed (133 on an Apple M4, which has no store, gate or headless switch to check). 307 pipelines of SkyLight's 18 pairs of functions, its two blur shaders compiled from its own source, CoreDisplay's pipelines in its four formats, two kernels of Metal Performance Shaders that SkyLight encodes: every function came out, every pipeline built, every draw completed; what the draws read back agrees with the M4's for the same calls (83 results: 50 equal byte for byte, 33 within tolerance, none failed). An event crosses between two processes with an IOSurface, as Core Animation carries it, and the compositor's command buffer waits for it. What it found is Mesa's: the shaders of a large window shadow take 22 s to compile |
| The bundle inside Apple's own processes | loads, and refuses each | **on the A750 machine**, since its owner changed the boot arguments: 22 processes (WindowServer, Finder, loginwindow, ControlCenter among them) load the bundle at each publish and ask; each is refused, WindowServer by name before a file is touched; the desktop's processes stay the same processes, no report, nothing in WindowServer's log. Checked from the gate's own log lines in every run of the scripts |
| `ArcXe.kext` 0.10.0: the kernel side of a display pipe of the project's own ("the middle route"), behind `pipe=1`, off unless asked for, never at boot. An AGDC object (a subclass of Apple's `AppleGraphicsDeviceControl`, against a header written from the binary and checked against the running kernel's class before an object is made) that answers the four attributes the presentation code asks; `IOServiceOpen` type 4 on the accelerator with the six selectors and the completion message; the copy of an IOSurface, found by its ID, into a surface the client names; marks by which the Metal driver says that the card is still writing a surface; a door for the test program | works, away from WindowServer | **on an Arc A750** (one boot, at the first attempt): with the key off levels 1 to 8 three times, the clients and the whole Metal regression as on 0.9.0 (the compositor part's pictures byte for byte; its 6 failures in the stage's own run were the test's, see [Core Animation's own pipelines](#ca-own-pipelines)). The AGDC object alone for 20 s: the kernel's GPU wrangler asked its start signal once and was refused, AppleGraphicsDevicePolicy did not attach, the desktop's processes and the picture stayed. The pipe with the test program as root in the presentation code's part: 155 checks, none failed; a frame the card drew arrives in the destination in all 3,686,400 pixels; 300 transactions at 8.2 ms each; two clients and a second process; a process killed with nine transactions open; surfaces freed before their transactions end; a transaction while the card is busy waits for the driver's mark (without the mark 98% of the pixels are the old frame). Apple's own `IOAccelDisplayPipeCreate` makes a pipe on it. On the model 101,469 checks; 144 injected bugs, of which 139 fail checks, 3 end the tests and 2 change nothing observable |
| WindowServer compositing on the card | **has happened once, on the login window; not a usable desktop**: with the one-shot boot session, ArcXeFB on the screen and the Metal driver answering `_deviceWrapper`, WindowServer chose the Metal compositor (`BootSet=M`) and the display pipe carried its frames to the screen | **in the VM** (2026-11-28, one boot): 6,821 transactions in 158 s, 6,813 completed (27,906,048,000 pixels, exactly 6,813 x 2560 x 1600), 7 failed, 1 dropped, 43 frames a second; the host's captures of the VM's screen show the login window as the Metal compositor draws it, the clock advancing; no crash, hang or panic report; killed on purpose, everything was withdrawn within 32 ms and the next WindowServer composited in software. The boot before it, without `_deviceWrapper`, ended in CoreDisplay's assertion "Failed to create MetalDevice" 1.4 s after the grant, which is what the PC's one attempt had looked like. Not done: a login, any use, more than one boot, the card's own outputs. Do not present this as a working accelerated desktop |
| **Programs on the card** (2026-11-29; in a release since 0.19.0): a list of processes that are given a Metal device, where a sandboxed process can read it (`/Library/GPUBundles/ArcXeMTLDriver.allow`, a line that ends in a star is a prefix); Mesa's layer opens the user client on the accelerator service for every process; no file behind ANV's state tables; the device says GPU family Mac2 (WindowServer is still told Common1); several viewports, layered passes, the LOD clamps of a sampler's binding, stencil feedback, raster order groups, indirect command buffers filled by the processor, an array of samplers as a function's own argument, integers in a vertex buffer read as floats, an array of buffers as `metal::array` in an argument buffer, a barrier in a fragment function; a pipeline state that draws nothing in place of one whose shader cannot be translated, for a listed program; a fix of Mesa's SPIR-V front end (a break out of a selection); `install.sh --desktop --apps` | works, with one browser | **Google Chrome 158 on an Arc A750** (the second physical PC, macOS 26.7.3, as the logged-in user, sandboxed, no switches): `chrome://gpu` has compositing, rasterization, WebGL, WebGL2 and WebGPU hardware accelerated on "ANGLE Metal Renderer: Intel(R) Arc(tm) A750 Graphics (DG2)"; WebGL 1 and 2, WebGPU (a pass and a kernel) and a 2D canvas read back right; the WebGL Aquarium at about 100 frames a second; a video plays; of Khronos's WebGL conformance tests, run in the browser: 1.0.4, 88,757 of 88,895 checks of the folder `conformance`, and the four pages that failed through this driver pass since; 2.0.1, 97,510 of 97,514 of `conformance` and 301,653 of 301,703 of `conformance2`, every page that is not clean failing the same way on an Apple GPU, after three faults the tests found were fixed (one of them Mesa's). `tools/metal/amt_family.m` (the part `family`): 146 checks on the card, 143 of them the same on Apple's M4 (the other three say that tessellation is not there). The translator's own suite: 2,281 pass, with tests of this project's changes. **The browser's window on the glass**: not seen by a session (what the browser reads back is its own frame); the owner, asked the same night, said it looks right |
| **Every program on the card** (2026-11-30; ArcXe 0.21.0, in a release since 0.21.0): the list's star with lines that take a process off again (`!name`); `install.sh --desktop --apps --all`; the kext serves 512 connections (64 before), keeps half of the video memory the CPU reaches for page tables, counts what it refuses and publishes its clients as they are now (`ArcXeClientsNow`); Mesa fails a device instead of ending the process when a batch cannot grow; the translator makes a pointer that walks a buffer an index or a number of bytes (`native/buffer_cursor.rs`: SwiftUI's paths and gradients) and links a `[[visible]]` function a pipeline names into its caller (SwiftUI's effects); an sRGB texture named for all three usages is made; a fence; a queue's priority | works, for minutes | **One PC, an Arc A750** (macOS 26.7.3, 64 GiB): a login with every program given a device (17 of the session's processes hold one), 38 of macOS's applications started one after another, each up at the end of its turn, no crash report; 40 copies of the test program at once beside that, each with a device and 252 checks passed (22 of 24 were refused before the reserve); Chrome as before. `tools/metal/amt_apps.m` (the part `apps`): 58 checks on the card, the same on Apple's M4. The translator's suite: 2,290 pass. Host tests: 103,133 checks. **The programs' windows**: not seen by the session, and nobody has worked in one |
| **A program's Vulkan (MoltenVK) on the card** (2026-11-30; the Metal bundle only, in a release since 0.21.1, whose kexts are 0.21.0's): texture buffers (`MTLTextureTypeTextureBuffer`, Vulkan's texel buffers: a buffer view of the Metal buffer's own memory, read in every stage and written by a kernel; class `AXMTexelBuffer`); a fragment function's inputs joined to a vertex function's outputs by name and not by order (`axm_varying_map`, `axm_spv_move_inputs`); `maxThreadgroupMemoryLength` | works, for minutes | **One PC, an Arc A750** (macOS 26.7.3): Minecraft 26.3 with its Vulkan backend (MoltenVK 1.4.2, the Sodium mod's terrain) in one world: before, entities and particles only, then terrain with every block one colour; now the owner says it looks right, and the game's own screenshot and its dump of the block atlas show it. The test program's `apps` (176 checks) and the other parts pass on the card; the varyings test fails on 0.21.0's bundle. Host tests: 103,174 checks. **No other Vulkan program was started**, nothing was measured; an array of texture buffers as one argument and one named by an argument buffer are refused |
| **WebKit's GPU process on the card** (2026-12-02; ArcXe 0.25.0 and a new Metal bundle, since release 0.25.0): the bundle where that process's sandbox may map it (`install_metal.sh --webkit`: CoreTypes' firmlinked folder, a link in `/Library/GPUBundles`); calls by number through selector 256, which the sandbox's filter of method numbers lets through unreported (interface version 3); Mesa without `/dev/null`, `sysconf`'s page size, `/dev/urandom` and `getegid`; `setOwnerWithIdentity:`; a shader store that writes through a mapping and deletes nothing in a sandbox; `arcxe-metal --sandbox` and `tests/webkit/` | works, with one program's web view | **One PC, an Arc A750** (macOS 26.7.3): `tools/arcxe-webkit.m` in the logged-in user's session, WebKit's own `com.apple.WebKit.GPU`: a 2D canvas, WebGL 1 and 2 (all 4,096 pixels of each triangle), WebGPU (a triangle and a kernel's 1,024 values), 19 checks; no report for the driver's calls left in the sandbox's log; the test program inside WebKit's GPU profile: 2,907 checks. **Safari itself, Mail, pages from the web and the windows: not tried** |
| Tessellation; an indirect command buffer that a function fills on the card; Metal 3; the rest of Metal | not started | the translator turns a post-tessellation vertex function into a tessellation evaluation stage already; the driver does not make the stages before it |
| Mode setting: the card's display engine driven by this driver (`core/xe_display*.c`, `xe_dp.c`, `xe_edid.c`, `xe_vbt.c`; ArcXe 0.17.0 and 0.18.0): power wells, core display clock, data buffer, the configuration table read from the card's flash, hot-plug pins, the AUX channel, EDID, the port's PLL, DisplayPort link training, transcoder, pipe A, one plane on a framebuffer in video memory, the pipe's scaler; behind `display=1` and `debug.arcxe_display` | **works for one DisplayPort monitor: beside the desktop in a virtual machine, under it on a PC whose firmware lit the card (0.18.0)** | **on an Arc A750 in the VM** (2026-11-29), where no firmware lights the card, at the first attempt of each step: the table read (all four ports with reversed lanes), the monitor found and its three EDID blocks read over AUX; lit at 2560 x 1440 at 60 Hz 0.4 s after the request; then eight more modes in a row, each checked by the pipe's frame counter, its underrun bits and the monitor's own link and stream status: every link rate (1.62, 2.7, 5.4, 8.1 Gbit/s), 1, 2 and 4 lanes, 60 to 250 Hz, 8 and 10 bits, a framebuffer scaled by the pipe. At boot with `display=1 display-mirror=1`: lit 17 s after the start, the console's screen copied to it (2 ms a copy); four minutes with WindowServer compositing on the card: 60.0 frames a second counted, 32 of 32 sampled rows the same in both screens. **The picture itself was not seen by the session that wrote this**: what is known is what the registers and the monitor's DPCD say. On the model: the registers a mode set leaves are compared with those the Linux kernel left on the same card for the same monitor (51 registers), and the model's display engine counts misuse (a port enabled before its PLL locked, a clock changed under a running pipe, a plane armed on unmapped addresses): none. The two parsers of outside data (EDID, the table) took 600,000 mutated inputs under the address sanitizer |
| Hot-plug (`display-hotplug=1`; ArcXe 0.20.0, ArcXeFB 0.7.0, in release 0.20.0): the pins looked at four times a second, a monitor that goes or comes told to macOS, a link trained anew when the monitor says it lost it, the last display never taken from macOS | **works on one PC with two monitors** | **on an Arc A750 in a PC** (2026-11-30): each monitor unplugged and plugged in, by cable and by sysctl; both at once; a second monitor plugged in after a boot with one; each monitor on the other's port, the framebuffers' lists replaced; one link trained anew. Minutes, not days; monitors of one size only |
| HDMI and a third display (`display-heads=3`; ArcXe 0.23.0, ArcXeFB 0.9.0, since release 0.24.0): DDC over GMBUS, Linux's 44 HDMI PLL settings for the A750's PHY, TMDS up to 340 MHz in HDMI mode (AVI infoframe) or DVI mode, a third head on pipe D with a share of the data buffer and 32 MiB of video memory of its own, a third framebuffer and screen of the display pipe; DisplayPort monitors first | **works on one PC with three monitors** | **on an Arc A750 in a PC** (2026-12-02): two DisplayPort monitors and an HDMI one at boot, three displays in macOS, not mirrored, frames flipped on each, `check` of every head passed; the owner found the HDMI monitor's picture right (HDMI mode; an earlier HDMI monitor had flickered in DVI mode). The HDMI port's hot-plug pin never rises there, so the port is forced (`display-force-port=3`); HDMI hot-plug, scrambling (above 340 MHz), audio and deep colour: not there |
| Four displays, HDMI 2.0, an HDMI monitor found over DDC, scaled modes (`display-heads=4`; ArcXe 0.30.0, ArcXeFB 0.11.0, release 0.30.0): a fourth head on pipe B with slice 2 of the data buffer pipe A shares; TMDS up to 600 MHz, scrambled above 340 MHz and the monitor told over SCDC (and told again where it forgot); a PLL setting computed for a clock Linux's 44 settings do not have; an HDMI port whose hot-plug pin is down asked over its DDC pins; `IOFBScalerInfo` and macOS's scaled timings set through the pipe's scaler | **works on one PC with four monitors, by the card's and the monitor's own word; nobody has looked at the screens yet** | **on an Arc A750 in a PC** (2026-12-05): three DisplayPort monitors and a 4K HDMI one lit at boot with no port named in the config, four displays in macOS composited with Metal and flipped; the HDMI one at 3840 x 2160 and 60 Hz at 594 and at 533.25 MHz, its status registers saying scrambled, clock seen, three channels locked; `check` of every head passed; the HDMI head taken away and brought back by the sysctl's `unplug` and `replug`; macOS's scaled mode 0x8000300f (a 3008 x 1692 framebuffer on 3840 x 2160) set and flipped; by hand on a free head 5120 x 2880 scaled to 3840 x 2160 at 60 Hz and 3840 x 2160 to 2560 x 1440 at 144 Hz, frames counted. Some sixty restarts. WindowServer ended in 9 of 32 starts when the four displays were taken out of mirroring one at a time, and in none of 14 when they were taken out in one step (`arcxe-displays unmirror all`) with the one-at-a-time changes after it: a fault of WindowServer's cursor manager, found with a debugger on WindowServer ([HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 3a). **Open:** macOS mirrors all four when the HDMI monitor, a television by its EDID, is connected; no cable was pulled by hand |
| Hot-plug as an interrupt, sleep and wake | not started | |

What the A750 reported: 8192 MiB of video memory (8128 usable, 256 MiB reachable through BAR 2 with Resizable
BAR off), a 4 GiB global GTT, the firmware's 2560x1440 picture on pipe A as a linear XRGB8888 plane at the start
of video memory, WOPCM already locked by the board's firmware, and a GuC that reports ready about 6 ms after the
upload. At level 3: ten engines (rcs0, bcs0, vcs0, vcs2, vecs0, vecs1, ccs0-3), 28 of 32 DSS (the first four
fused off), no interrupt enabled by the firmware, a GuC (70.53.0) that accepts the full ADS and both rings of
the buffer channel, and a render engine that runs a batch from host memory through page tables kept in video
memory. At level 4: BAR 2 reads back what is written through it; the GuC acknowledges page-selective range
invalidations (nine in a run); video memory is reached through 64 KiB units, 2 MiB and 1 GiB entries, 8 GiB away
from what the CPU can see; null entries read as zero and swallow writes; a batch is read through a read-only
entry without a fault; and an engine that is waiting in a batch keeps using a translation after its mapping is
gone, until the GuC is asked to invalidate it. At level 5: the copy engine takes the same set-up as the render
engine and Linux's older context layout for it; the GuC runs two contexts side by side and reports on each by
its ID; the copy engine reads its batch through 1 GiB and 2 MiB entries, writes page-table entries of its own
address space with commands (through a table in the compact 64 KiB layout) and uses them after a flush;
`XY_FAST_COLOR_BLT`, `XY_FAST_COPY_BLT` and `XY_CTRL_SURF_COPY_BLT` run as Linux issues them, 8 MiB per job; a
pass takes 2.5 to 5 ms including the trace write before it; and memory that is freed and handed out again
without clearing still holds every dword of what was there. At level 6: both engines save a context into its
image as soon as it has nothing left to run, and the saved image tells the engine to restore its state from it;
a context started from a copy of such an image runs; a context started the old way, from an empty image, begins
with the general-purpose registers of the context that ran before it; a batch that is not privileged may load
and read those registers; the GuC takes a waiting context off the engine for another one's job (which then takes
about 0.8 ms) but cannot take off a batch that jumps to itself: it resets the engine 640 ms later and reports
the context; it reports a batch at an unmapped address as a fault within milliseconds; jobs run without the
driver holding the GT awake; 16 EUs per DSS, 32 L3 banks, timestamps at 19.2 MHz. At level 7: IOKit lists one
interrupt for the card, message-signalled, and hands it to a second driver on the device (the MSI control word
goes from `0x0180` to `0x0181`); after boot the master registers hold stale bits (tile `0x1`, graphics master
`0x0c000000`) and every enable is 0 with the masks at 0, and once they are cleared and masked nothing arrives;
the GuC raises its interrupt for each message it writes (one for the one request of `irq-guc`, 26 over a run, as
on the model); an engine's user interrupt arrives without `RING_IMR` being written (it reads 0); a full run
handles 35 or 36 interrupts that carry 38 events (26 of the GuC's, 7 of the render engine's, 5 of the copy
engine's), the three numbers the model gives; and a job that waits on a semaphore is finished, announced and its
waiter running again as little as 14 µs after the semaphore is released (46 µs in the middle run of 25). At
level 8: a G10 at stepping C0 (PCI revision 8); after power-up none of the GT's thirteen registers, one of the
render engine's nine and none of the copy engine's hold what the tables ask for, a whitelist slot reads `0xe000`,
and `LNCFCMOCS` 0 reads `0xd000c0`; registers and whitelist slots keep what is written from one bring-up to the
next; the context image holds all eight context registers and, once a context has emitted them, the fifty state
instructions; the frequency range is 300 to 2400 MHz with 600 MHz as the efficient frequency, and the GuC keeps
its lowest at 600; the GT falls asleep within 20 to 50 µs of going idle when nobody holds it awake, although
`RC_CONTROL` reads 0 (`RC_STATE` reads `0x40000`, and the RC6 residency counter runs at 97 to 99.8% of real
time while the driver is idle).

### What the card did differently at level 8

- **A register a batch may not read is stored as zero, not dropped.** The model, and the first build's stages 41
  and 42, took a marker left in the result page for "refused" and anything else for "read". On the A750 no marker
  is ever left: `tools/arcxe-client --srm` shows GT registers that certainly hold a value coming back as 0. Stage
  42 misread three such zeroes as lost workarounds. Both stages were rewritten (0.7.1), and the model now does
  what the card does.
- **The card gives more to any batch than the model assumed.** Four of the seven readable context registers,
  `OAG_OASTATUS` and the context timestamps of the render and of the copy engine are stored for a batch with every
  whitelist slot empty. Of the registers Linux lists for these two engines, that leaves none whose value shows
  what the slots do: stage 41 says so and passes on the slots reading back. (From 0.8.0 the stage shows it with
  an entry of its own, [below](#what-the-card-showed-at-level-9).)
- **An engine reset costs more than Linux `xe` v6.12 has the GuC put back.** The GuC restores the registers on
  the list it is given. With v6.12's list, a render engine reset on the A750 left five of the engine's nine
  workarounds unset (`SAMPLER_MODE`, `ROW_CHICKEN4`, `ROW_CHICKEN2`, both halves of `LSC_CHICKEN_BIT_0`) and all
  twelve whitelist slots at their reset value. The five are replicated registers, and v6.12 lists them without
  saying which copy; i915 names the copy (`guc_mcr_reg_add`: "the GuC doesn't have a default steering") and also
  lists the slots. From 0.7.1 the list is i915's at every level, and stage 45 reads everything back after its
  engine reset; `guc-regset-linux=1` gives v6.12's list, and stage 45 then fails with exactly those 5 and 12. The
  MOCS table survived the reset either way. This was found on the running system between the two boots, by
  causing an engine reset from a process and reading the registers back with a control run.
- **One GT register does not keep its value.** `XEHP_SQCM` (the "32-bit access" tuning) reads back right after
  it is written and has lost its bit by the time stage 43 looks again, a fraction of a second later in the same
  run, the GT having slept in between; the other twelve keep theirs across sleeps, engine resets and bring-ups.
  Linux writes it once, the same way. The stages report it and do not fail on it.
- **Frequency control makes tiny jobs slower.** With the GuC choosing the frequency, a stream of two-command jobs
  takes 106 to 150 µs each from exec to done on average (best 48 to 97 µs); with `no-slpc=1`, as at level 7, 64 µs.
  The frequency during those runs was not read; the likely reason is that the GuC leaves the GT near its
  lowest frequency for work that small, where without it the GT stays at the 2400 MHz the firmware load asked for.
- **Why waits that sleep were slow with `client-no-fw=1`** (333 to 378 µs per job against 92 to 104 µs polling, an
  open point from level 7): it is not the interrupt. Without the driver's force wake the GT sleeps between two
  jobs unless the next one arrives within some 20 µs, and waking it costs the next job 200 to 300 µs. A thread that
  polls resubmits in time; one that sleeps cannot. The same slowness appears with polling when the process leaves
  50 µs between jobs (`arcxe-client --gap 50`: 4,560 of 5,000 jobs took 200 to 400 µs, against 4,414 under 100 µs
  with no gap), and it is gone when the driver holds the GT awake, which is the default.

### What the card showed at level 9

- **Nothing in the driver had to change after the first run.** The call sequence had run on the model call for
  call, also with every allocation failing in turn, and passed all 72 checks the first time it ran as a process
  on the A750, user pointers (pages of the process wired by the kernel for the card) included.
- **A whitelist slot does what Linux says it does.** Stage 41 puts a read-only entry for `RING_CMD_CCTL` of the
  render engine, a register on no list, into a free slot and takes it out again. A client's batch stored the
  register as 0 before, as its value (`0x102`) with the entry, and as 0 after: 27 of 27 runs.
- **RC6 can be handed to the GuC and taken back** (`pc-gucrc=1`, which level 8 left alone). `RC_CONTROL` and
  `RC_STATE` were 0 and `0x40000` before and after, and the GT sleeps as before (the RC6 residency counter
  advanced by 97% of an idle 41 s). One register stayed as the GuC set it: RC idle hysteresis, 0 before and
  `0x61a` since. Neither Linux nor this driver puts that one back.
- **A figure for the whole device is not a figure for one process.** The test program compared how much memory
  the device says is in use with what it was when the process opened it. With three processes at once that
  failed in 15 sequences while every call and job passed; `--anv-shared` leaves the comparison out. The mistake
  was the test program's.
- **Times.** From the exec call to the end of the wait for its fence, on average over 200 submits: 63 µs at
  level 7, 70 µs at level 6 (waits poll), 79 to 86 µs at level 8 right after a bring-up, 180 to 260 µs in twenty
  runs in a row and about 400 µs with three processes at once. The level 8 figures are frequency control again,
  by the same reading as above.
- **What did not run on the card**: the failure paths (no memory, a pin refused, memory that cannot be read),
  cuts through 2 MiB and 1 GiB entries that map memory (the ones cut on the card map nothing), read-only user
  pointers, and the refusals. `skip-reg-sr=1`, level 8's control of the engine stage, could not fail in this
  boot, because two plain runs had written the engines' registers before it was tried.

### What the card showed with Mesa's Vulkan driver

![The first triangle: red, green and blue corners on the clear colour, 256 x 256, as read back from the A750](first-triangle-a750.png)

- **ANV needed nothing new from the kext.** Every call it made on the way to a drawn triangle was answered by
  ArcXe 0.8.0 as level 9 had left it. The first `vkCreateDevice`, the first triangle and the first compute shader
  each passed the first time they ran.
- **A defect in ArcXe 0.8.0 that Mesa does not run into** was found by the first test of the layer underneath:
  when a process maps the same buffer twice, IOKit hands back the mapping it already made, and when the driver
  takes one view away the other goes with it (`os-xnu.cpp` called `unmap()` on the shared object; the next access
  through the other view faulted). ArcXe 0.8.1 asks IOKit for a mapping of its own each time (`kIOMapUnique`).
  The new check in `arcxe-client` failed on the loaded 0.8.0 exactly there and passes on 0.8.1, and everything
  above was run again on 0.8.1. Mesa's layer keeps one view per buffer all the same, which is what ANV's many
  small allocations in one buffer want.
- **Three heaps**, because Resizable BAR is off: 7872 MiB the CPU cannot map, 256 MiB it can, and system memory
  up to the limit `client-sysmem-mb` (1024 MiB). ANV asks for mappable buffers in the 256 MiB, and the driver
  falls back to system memory when they are full.
- **Times**: device creation 7.4 ms; compiling a vertex and a fragment shader into a pipeline 3.5 ms, a compute
  shader 2.9 ms; a frame (clear, draw, copy to a buffer) 0.34 ms from submit to its fence; 1000 frames, each a triangle and a
  compute run with all their checks, 1.5 s.
- **What did not run** with that program: anything beyond a triangle and a compute shader. The conformance
  tests have since run most kinds of it (next section). Still not run: anything with a window, Mesa's own unit
  tests, video.

### What the conformance tests showed

Khronos's Vulkan conformance tests (dEQP-VK, release `vulkan-cts-1.4.6.2`, the one Mesa's CI uses at this Mesa
commit) were built for x86_64 macOS and a subset of 252,646 cases in 21 groups was run on the A750 with ArcXe
0.8.1, as an ordinary user. The table of the groups, how the subset was chosen and how a run is made are in
[docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 7. It is a measure of this driver, not a claim of
conformance: 8% of the suite was run.

- **170,626 cases pass, 82,017 are not supported, 2 fail, 1 crashes, none times out.** Every case that ran of
  memory (5,058), synchronization (31,054), sparse resources (10,683), draws (15,680), render passes, pipelines,
  compute, descriptors, shaders, textures and ray tracing passes.
- **The three that do not pass are not this driver's.** One tests that a Vulkan loader refuses layers that do not
  exist, and there is no loader here: the tests load the driver through a few lines of this project's
  (`tools/arcxe-vk-icd-shim.c`). One compares the driver's conformance version with the suite's list; Mesa's CI
  leaves it out for every driver. One crashes: it asks for a compute-only queue, gets none, and uses queue
  family -1; Mesa lists it as a crash on the three platforms it tests without compute queues, and a build of
  the driver with assertions stops exactly there (`anv_create_cmd_buffer`, "queue_family_index <
  family_count").
- **Two failures were the Mesa port's and are fixed.** Without a window system the driver still offered
  `VK_EXT_headless_surface` and `VK_EXT_hdr_metadata`, each without the extension it depends on. The patch now
  offers them only with a window system, as it does the surface and swapchain extensions themselves.
- **A build with assertions found a third defect of the port, and one of Mesa's own.** 178,654 of the cases were
  run again with Mesa's assertions on. 223 stopped, on three assertions. One is the crashing case above. Nine
  cases with debug labels on a queue stopped on a fence that Mesa's tracing code never sets up: a fence of
  zeroes is valid where fences are futexes (Linux) and is an uninitialised mutex elsewhere, which the release
  build had been using as it was. The patch now initialises it, and the nine pass. 213 cases that copy or draw
  one slice of a 3D image stopped on an alignment check of Mesa's surface code; a line added to print the sum
  showed the buffer address aligned and the slice offset Mesa adds not, so it is Mesa's own and is left alone
  (the cases pass without assertions). No assertion fired on anything the kext answered.
- **No defect of the kext was found**, so no new build was installed and nothing was rebooted. Nothing the
  kext answered made a case fail, no call was missing, and no job had to be taken away during the runs. After
  each of the 21 groups the driver had what it starts with in use (0 KiB of system memory, 35,008 KiB of video
  memory) and `arcxe-client` passed its 56 checks.
- **What "not supported" is made of.** 5,838 cases need what this port leaves out by design (semaphores, fences
  and memory as file descriptors, DRM format modifiers). 15,417 want a queue this stack does not offer: a queue
  that computes but does not draw, or two queues that can both do the operation. On Linux ANV gets such queues
  from the card's four compute engines, which ArcXe does not set up. The other 60,762 are what a DG2 or ANV does
  not have on any system (formats, sample counts, extensions), or other systems' handle types.
- **With two queues on the render engine** (`ANV_QUEUE_OVERRIDE=gc=2`, each a context of its own in the kext),
  5,720 more synchronization cases ran, and all passed: 36,774 of 49,237, none failed.
- **Four processes at once**: 119,405 of the cases were run again with four `deqp-vk` processes at a time. No
  case ended differently from the run with one.
- **A job of ANV's that never ends** (`arcxe-vk --hang`: a compute shader waiting for a word nobody writes). Alone
  on the card, the kext's timer takes its context away after 5 s and the GuC resets the engine;
  `vkWaitForFences` returns `VK_ERROR_DEVICE_LOST` after 5008 ms, every later call on that device says the same
  at once, everything can still be destroyed, and a new device in the same process works. Beside a process that
  is drawing, the GuC resets the engine itself and the job is gone after 649 ms; the other process drew 20,000
  frames through it and passed all 200,122 checks. Memory in use was back at its starting value both times.
- **Times**: the subset takes 86 minutes with one process, about 49 cases a second; a first, thinner version
  (82,292 cases) took 37 minutes. Building `deqp-vk` takes 7 minutes.
- **What did not run**: the other 92% of the suite; the window-system and video tests; anything on the compute
  engines; the same subset on Linux on this card for comparison (Mesa's lists, which were used instead, are for
  other Intel generations).

### What the card showed with Metal

![The triangle as Metal drew it: red, green and blue corners on the clear colour, 256 x 256, as read back from the A750](first-metal-triangle-a750.png)

How Metal finds a driver, what was built from what, and the runs are in
[docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 8.

- **Metal asks for less than the reference gives it.** Read from Metal.framework of macOS 26.6.1: Metal looks for
  services of the kernel class `IOAccelerator`, reads the bundle's name and class from two properties, and wants
  the class to be a subclass of its own `_MTLDevice`. The reference publishes a whole IOAcceleratorFamily2
  accelerator because its plugin builds on another class of Metal's and because WindowServer composites through
  it. For a program that draws into textures, an `IOAccelerator` with two properties is enough.
- **Every process that uses Metal is told when the service appears**, WindowServer among them, and each tries to
  load the bundle. Until 2026-11-16 macOS refused to load it into WindowServer and into Finder on this machine
  ("Library Validation failed: Rejecting ... for process 'WindowServer'"), and both went on as before. Then the
  machine's owner changed its boot arguments (their decision, recorded as theirs in
  [docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 9, with what it switches off for the whole system), and
  since then the bundle is loaded into them and its own rule decides: 22 processes ask at each publish, each is
  refused, WindowServer by its name before a file is touched, and none of them notices
  ([inside Apple's processes](#inside-apples-processes)). The project changed no security setting, then or
  since: an ad hoc signed bundle loads into a program of one's own as the machine is.
- **Three things failed on the way, each in a layer that could be named.** A device class that answered "no
  device" crashed the process in Metal's own `-[_MTLDevice dealloc]`, which cannot take an object that was never
  initialised: the bundle now hands Metal a small object of another class to ask. The first device that went
  through Metal's loader was refused by an assertion in `MTLAddDevice`: a device must say it conforms to Metal's
  private `MTLDeviceSPI`. And the test program's development path released an object twice.
- **The triangle was right the first time**: 8192 of 8192 pixels covered, none on the wrong side, the clear colour
  exact, every pixel inside exactly the blend of its corners, and the two ways of reading it back (a blit into a
  buffer, `getBytes`) gave the same 262,144 bytes. Nothing in the kext or in Mesa had to change for it.
- **The shaders take three steps**: Apple's compiler service turns Metal source into AIR (LLVM bitcode); the LLVM
  that macOS ships for its own Metal compiler prints it as LLVM assembly, through LLVM's C interface, so nothing
  has to be shipped for that step; the translator turns the assembly into SPIR-V. 744 and 496 bytes for the two
  shaders, valid for Vulkan 1.2.
- **Repeated**: as an ordinary user and as root; 1000 frames on one device (4,030 checks, 2.9 s);
  20 sequences in one process; 20 processes in a row, each with a device of its own; five processes at once; 16
  processes that exited right after committing a frame, and 8 more beside a process that drew 3000 frames; and
  20,000 frames on a device whose service was taken away after 3 s (80,030 checks, 42 s): a device that exists
  goes on working without the service. 102,109 checks in a run, none failed, and the run was made twice.
  Afterwards the driver had in use what it had before (0 KiB of system memory, 35,008 KiB of video memory),
  `arcxe-client`, `arcxe-client --anv` and `arcxe-vk` passed, WindowServer, Dock, Finder, loginwindow,
  SystemUIServer and ControlCenter were the same processes as before, and there was no new crash, hang or panic
  report. With Mesa's assertions on (a second bundle): 6,115 checks, no assertion.
- **Times**: the library of two shaders 410 ms the first time in a process, the pipeline state 3.5 ms, a frame
  (clear, draw, copy out) 0.41 ms from commit to completed, 1000 frames with all their checks 3 s.

#### What of Metal there is

After the triangle the driver was grown to what programs that draw into textures use, and then to what Apple's
tables give every Metal device. Short, for checking a program's needs;
[docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 8, has the same table with the tests behind each row.
What is in the left column passes its tests on the A750 and on Apple's own device.

| Metal | There | Not there |
|---|---|---|
| Device | found through Metal's loader; sample counts 1, 2, 4, 8; Depth24Unorm_Stencil8; BC compression; filtering and multisampling of 32-bit float formats; read-write textures tier 2; programmable sample positions; 1024 threads in a threadgroup; buffers up to 1024 MiB | **`supportsFamily:` says no to every family**; ray tracing, function pointers, dynamic libraries, counters, sparse textures, raster order groups |
| Command queue, command buffer | status, `error`, scheduled and completed handlers (on a dispatch queue, never on the thread that commits; on the program's own after `setCompletionQueue:`), the waits, `enqueue`, GPU times, commits from several threads, several queues; a completed handler may wait for a later command buffer of its queue; `presentDrawable:` and its two forms (the drawable is told when the command buffer has completed) | which encoder failed |
| Events | shared events (Metal's own object: a value, listeners, a handle, a port; it crosses to another process by its port or with an IOSurface) and plain ones; `encodeSignalEvent:value:` (given when the card has done what stands before it) and `encodeWaitForEvent:value:` (what stands behind it, and the queue's later command buffers, wait) | |
| A lost device | a shader that does not end: `MTLCommandBufferErrorTimeout` after the kext's 5 s, or after the 0.64 s the card's firmware gives it when another process waits; everything after it in the process `MTLCommandBufferErrorAccessRevoked`, at once; a process that draws meanwhile notices nothing | the device back in the same process |
| Buffers | shared, managed, private; `contents`; `newBufferWithBytesNoCopy:` on the program's own pages; buffers of a heap | `gpuAddress`, purgeable states |
| Textures | 1D, 1D array, 2D, 2D array, cube, cube array, 3D, 2D multisample; mipmaps; a new texture reads as zeroes; `replaceRegion:` and `getBytes:` for any region, level and slice; views of levels, slices and other formats; swizzle; textures of a heap; a texture on a buffer's memory and on an IOSurface (an image of its own, kept in step by copying; for a surface the card does the copying, from and into the surface's own pages, and into the image only when the surface has changed); texture buffers (a view of the buffer's own memory, nothing copied: on a buffer or made by the device, read in every stage, written by a kernel) | multisample arrays, an array of texture buffers as one argument, a texture buffer named by an argument buffer, shared, sparse and memoryless textures |
| Pixel formats | 64, all tested: the 8, 16 and 32-bit R, RG and RGBA formats, A8, BGRA8, sRGB of RGBA8 and BGRA8, RGB10A2, BGR10A2, RG11B10Float, RGB9E5Float, BC1 to BC7, Depth16, Depth32Float, Stencil8, Depth24Unorm_Stencil8, Depth32Float_Stencil8 | packed 16-bit formats, R8 and RG8 sRGB, ASTC, ETC2, EAC, PVRTC (the card has none of them), extended-range and YUV formats |
| Samplers | every filter, mip filter and address mode, border colours, LOD clamps, anisotropy (with linear filters), compare functions; coordinates in pixels; samplers declared in a shader | LOD clamps given with the call that sets the sampler |
| Shaders | Metal's own library objects: from source, from a `.metallib`, stitched; vertex, fragment and kernel functions; function constants; what a pipeline says of its arguments (reflection) | binary archives, dynamic libraries, visible functions |
| Arguments of a function | 31 buffers, 128 textures, 16 samplers per stage; offsets; bytes given with the call; an array of textures as one argument; **argument buffers**: textures of every kind, samplers, arrays of both, pointers and values in one buffer, filled by an `MTLArgumentEncoder` or with `gpuResourceID` and `gpuAddress`, nested and indexed, in every stage | framebuffer fetch |
| Render pipeline | vertex descriptors (31 attributes, 53 formats, steps per vertex, per instance and constant); 8 colour attachments with blending and write masks each; alpha to coverage, alpha to one | tessellation, layered rendering, vertex amplification, mesh and tile shaders, indirect command buffers |
| Render pass | targets by level, slice and depth plane; load and store actions, also given late; clears; resolve of colour, depth and stencil; sample positions the program gives; visibility results (occlusion queries); depth and stencil states; viewport, scissor, culling, winding, depth bias, depth clip mode, fill mode; all five primitive types; indexed, instanced and indirect draws; a memory barrier inside a pass, after which a draw may read the pass's own target through a texture | more than one viewport, parallel encoders |
| Compute | `dispatchThreadgroups:`, `dispatchThreads:`, indirect, also with numbers the card itself wrote; buffers, textures read, written and read-written, samplers; threadgroup memory; atomics; SIMD groups of 32 threads that run in step (`simdgroup_barrier`); a kernel's stage input | a stage input read through an index buffer |
| Blit | texture to texture (multisampled too), buffer to buffer, buffer to texture and back (depth and stencil too), `fillBuffer:`, `generateMipmapsForTexture:`, `synchronizeResource:` | counters |
| Heaps | automatic and placement heaps; sizes and alignments asked of the device | sparse heaps |
| Drawables | a `CAMetalLayer` on the device: `nextDrawable`, the drawable's texture on the layer's IOSurface, presenting and presented handlers; framebuffer-only or readable; BGRA8Unorm, its sRGB form, RGBA16Float, RGB10A2Unorm, BGR10A2Unorm; any size | the extended-range formats; presenting at schedule time with the layer waiting on the drawable's shared event (here the drawable is presented when the card has finished the frame) |
| Not at all | | fences, counters, acceleration structures, I/O command queues, the Metal 4 interface |

- **A test is right if Apple's device passes it.** Every part of the test program runs unchanged on a Mac's own
  Metal device (`arcxe-metal --ref`), computes what it expects on the CPU (exactly where Metal defines the result
  exactly, with a stated tolerance where it does not), and records what it read back; a script compares the two
  machines' records value for value. On an Apple M4: 2,528 checks, none failed (the earlier parts also under Metal's validation
  layer). It found wrong tests more than once. One was a note of this project's own: that a completed handler
  which waits for a later command buffer of its queue is a defect of the driver. On the M4 that wait never
  returns either.
- **On the A750, through Metal's own loader, as an ordinary user** (`tests/metal/run_parts.sh`): all parts once,
  2,603 checks, none failed, and no limit left that the script has to know of. Five times in one process, by
  three processes at once, and again in a new process after the lost device. Afterwards the driver had in use
  what it had before, `arcxe-client`, `arcxe-client --anv` and `arcxe-vk` passed, the desktop's processes were
  the same processes, and there was no new crash, hang or panic report. `tests/metal/run_metal.sh`, the script
  of the triangle stage as it was, passes on this driver too. With Mesa's assertions on (a second bundle), every
  part, the frameworks and the lost device: no assertion.
- **The two machines agree.** 822 results that both have, 12,150,250 values: 767 results equal byte for byte
  (all 661 that Metal defines exactly), 55 within their tolerance, none failed. Seventeen results exist only on
  the card (Depth24Unorm_Stencil8 and 8 samples, which the M4 has not).
- **The first programs the project did not write** are Apple's frameworks, called from the test program and
  handed the device (offscreen; nothing of it needed a window or WindowServer):

  | Framework | Took the device | Drew on the A750 |
  |---|---|---|
  | Core Image | yes | a colour inverted, a picture over another, a Gaussian blur: all three byte for byte the M4's |
  | MetalKit | yes | `MTKTextureLoader` from a CGImage and a PNG with mipmaps, an `MTKMesh` box: equal to the M4's but for 1 of 255 in the smallest mip level |
  | Metal Performance Shaders | yes (`MPSSupportsMTLDevice`) | a Gaussian blur and a 3 x 3 convolution: within 1 of 255 of the CPU's and the M4's |
  | SpriteKit | yes | `SKRenderer`, two sprites: byte for byte the M4's |
  | SceneKit | yes | `SCNRenderer`, a box: byte for byte the M4's |

  They found what the tests had not: Core Image builds its kernels as stitched libraries and keeps its
  intermediate pictures on IOSurfaces; Metal Performance Shaders ended the process until three small methods
  were answered; all of them decide by yes-or-no properties of the device that are not public and that Metal's
  base class answers "no" for a device of no family. Every one of those was the driver's to fix; their shaders
  all went through the translator, and Mesa and the kext needed nothing. One thing was open and is explained:
  SceneKit draws the M4's picture only when the device came through Metal's loader; with the bundle loaded by
  hand for development it leaves a colour unconverted, because SceneKit asks Metal for the list of all devices
  (`MTLCopyAllDevices`) before it decides how to treat colours, and a device made by hand is not on it. No
  defect of the driver: a program gets its device from Metal.
- **A kernel that never ends** is what a Metal program sees of a hung card: its command buffer ends with status
  Error and `MTLCommandBufferErrorTimeout` 5.0 s after the commit, when the kext's timer takes the context away
  (beside another process that draws: after 0.65 s, when the card's firmware resets the engine under it; the
  other process passes all its checks meanwhile); a command buffer committed behind it and one committed
  afterwards end with `MTLCommandBufferErrorAccessRevoked`, the second at once; handlers are called once each;
  the process ends normally, the driver has its memory back and the next process draws. The device does not come
  back in that process.
- **Two things in the translator.** A defect: a kernel's store to a member of a struct behind a gap in the layout
  (`struct { int a; long b; ulong c; }`, a store to `c`) went to the member before it. The LLVM assembly was
  right and the SPIR-V named the wrong member, so it was neither Mesa nor the kext. Fixed in `translator/` with
  a test that fails without the fix (LGPL, recorded in `NOTICE`); a driver cannot see a wrong member in a module.
  And an omission: a shader that picks a member of an array of textures per thread needs the decoration
  `NonUniform` in Vulkan, which the translator does not write; on the card a whole threadgroup used one thread's
  member. That one is made up for in the driver, in plain C that the host tests run, because it needs nothing
  but the module. Mesa and the kext needed no change for any of this.
- **Argument buffers.** A struct of textures, samplers, pointers and values as one buffer argument, which the
  card reads when the function runs. Of two ways to build it, the driver was given the arrangement the
  translator already produces (one heap of all textures as a descriptor set that is written while bound, a
  number for every texture and sampler, buffers by their address), because only that way translates an argument
  buffer that points to another or an array of them, and only that way reads bytes that arrive after the draw
  was encoded. The code is the project's own (`metal/driver/AXMArgument.m`, `axm_argbuf.h`, MIT). An
  `MTLArgumentEncoder` puts a struct of thirteen members at the offsets Apple's does (measured on the M4) and
  writes what `gpuResourceID` and `gpuAddress` say; a program may write those itself. 123 checks, all passing on
  the A750 and on the M4. The device says **tier 1**: everything the documentation says tier 2 adds runs on the
  card too (nested, indexed, written by the card), but tier 2's counts are not established, and a tier is
  believed without a check.
- **`supportsFamily:` answers yes to Common1, and to nothing above.** What a family contains is written in one
  place, Apple's "Metal Feature Set Tables", edition of 2020-10-21 (the current one has no column for these
  families). Common1 is 18 rows, and each now has a test that passes on the A750 and on the M4; the last was
  argument buffers. Common2 wants tessellation and indirect command buffers, which are not there. What the
  claim changes was measured: of the 259 private yes-or-no properties Metal's base class answers for a device,
  none changes (they come from another place than this answer), and Apple's frameworks draw the same 479
  results byte for byte with the family and without (`ARCXE_METAL_NO_FAMILY=1`).
- <a id="apples-frameworks-broadly"></a>**Apple's frameworks, broadly.** Called from the test program, offscreen,
  through Metal's loader; what a case must give is what the same call gives on Apple's device
  (`tests/metal/run_broad.sh` on the card, `tests/metal/compare_broad.py` here):

  | Framework | Cases both machines ran | Agree | Do not, and whose it is |
  |---|---|---|---|
  | Core Image | 244: every built-in filter that takes ordinary inputs (241; six want a model, a camera or a neural network and are left out) and three cases with textures | 239 (235 with Apple's device, 4 more with Core Image's own software renderer on the card's system: the two Macs have different versions of Core Image) | 5: Canny edges, Droste, edge work, sixfold tile, Sobel gradients. For each the two systems' software renderers are as far apart as the card is from either; no layer of this project is shown wrong |
  | Metal Performance Shaders | 123: 53 image kernels, 25 matrix kernels, 45 neural-network kernels | 123 | none. (Two did not until stage 16: `MPSMatrixMultiplication` had a block of zeroes in its product, because the translator read zero through pointers it could not follow. It refuses that now and builds such a kernel on device addresses) |
  | SceneKit | 72 scenes: lights, shadows, every lighting model, physically based materials, textures, transparency, a hundred nodes, text, a morpher, a skinner, camera effects, shader modifiers, a program and a technique | 70 | 2, both the anisotropic filter, which Metal does not define and each card does its own way: a floor into the distance (and 40 pixels where the floor's far edge runs through a row of pixel centres), and the rim of a sphere that reflects a cube map (the card's sampler does not filter a cube map anisotropically; Apple's does). A third, a texture read with the nearest filter, was the driver's and is fixed: SceneKit asks for the largest anisotropy with every sampler, and the card's anisotropic filter takes linear taps |
  | SpriteKit | 42 scenes: sprites, blend modes, shaders of the program's own, particles, text, effect nodes, shapes, lights, a tile map | 41 | 1: a smoothed outline is two pixels wide on the test PC and one on the Mac. SpriteKit makes it on the CPU by the display's scale; not the card |

  On the way they found **three more defects in the translator**, each fixed in `translator/` with a test that
  fails without the fix (LGPL, recorded in `NOTICE`): a pointer handed back inside a struct lost what it points
  into (55 of Core Image's kernels were refused, and 67 filters showed the picture drawn before); a byte step on
  a pointer to floats was taken for a step in floats (`MPSMatrixSum` gave zeroes); a pointer into threadgroup
  memory that a loop steps went 0, 256, 768 (the green and blue of `MPSImageHistogram`). And **three things in
  the driver**: a kernel's stage input was missing, and SceneKit ended the process for a morpher or a skinner
  (it divides by a property of a pipeline state that was nil); a texture made without a usage said its usage
  was 0 where Apple's says 0x17, and Core Image refused it (SpriteKit's effect nodes drew a white square); two
  textures on one IOSurface had an image each (Core Image's sunbeams had no beams). All three are in the driver
  now, each with a test of the project's own. The frameworks also showed where a test was wrong, Apple's device
  being the reference: Core Image leaves the pixels a picture does not cover, and a new texture is not zeroes
  on Apple's device either; SpriteKit needs a stencil attachment for shapes on a device that is not Apple's;
  SceneKit's clear coat is one of two pictures from run to run on the M4.
- **What stage 15 left** is done. The translator no longer gives a valid module that reads zero through a
  pointer it cannot follow: the emission is refused, and a kernel is then built on device addresses, where the
  reads are real (LGPL, in `NOTICE`; a kernel of the project's own with the shape of Metal Performance Shaders'
  matrix multiplication is its test in the translator's suite and on the card, and fails in both without the
  change). The stencil resolve filter that takes the sample the depth resolve chose is a pass of the driver's
  own behind the program's, with a fragment shader that reads the samples' depths and writes the chosen
  sample's stencil. And the three scenes of SceneKit that differed each have their layer, with a test of the
  project's own behind it (table above).
- **Making the matrix kernels right showed two more things in the driver**, both of the kind that agrees one day
  and not the next. `MPSNNSlice` writes only its clip rectangle, and the rest of its picture held what the last
  texture at that place of the heap had held: a new texture is cleared to zeroes now, as Apple's device hands
  them out (in the command buffer every new texture already had; no time that could be measured). And Metal
  Performance Shaders' local contrast normalization hands values between the threads of a SIMD group across a
  `simdgroup_barrier`, in threadgroups of the 32 threads the device announces as a SIMD group; Mesa makes no
  waiting of that barrier and ran the kernel 8 threads to a hardware thread, so two or three pixels of the
  last row were other numbers from run to run. A kernel that uses SIMD-group operations is now compiled for 32
  threads in step. Both were found by the comparison with Apple's device after the full run, not by a test of
  the project's own; the first has such a test now (it fails without the change), the second has one that
  passes on both machines and, on the card, did not fail without the change either: the case that does is
  Apple's kernel.
- <a id="a-window-drawn-by-the-card"></a>**A window drawn by the card.** What a `CAMetalLayer` asks of a device
  was read from QuartzCore of macOS 26.6.1 before anything was built: a drawable is QuartzCore's own object,
  the layer makes the IOSurface itself, and the device is asked for one thing, a texture on that surface;
  presenting puts the surface into the layer's image queue, from which WindowServer takes it. WindowServer
  needs no device for that: it is handed a surface. So the driver had the door already, and got three things.
  **The surface's own pages are given to the card** (the kext's user pointers), and a command buffer that drew
  into a drawable ends with the card's copy of the frame into them: 3.2 ms for a frame of 2560 x 1440 from
  commit to completed, where the copy through the CPU took 25 ms. **`presentDrawable:`** tells the drawable when
  the card is done, not when the command buffer is scheduled as Apple's device does (that one lets the
  compositor wait for an event of the GPU's, which there is not here). And since a framework may present by
  itself from a scheduled handler (SceneKit's view does), **a command buffer that draws into a drawable calls
  its scheduled handlers when the frame is in the surface.** Without a window, over SSH: 244 checks, every
  frame read back from the drawable's IOSurface itself, the same on Apple's M4 (formats, sizes whose rows the
  surface pads, readable and framebuffer-only layers, the ways to present). Then, with the owner's yes for
  each kind of run, on the A750 machine's screen, started over SSH into their login session
  (`tests/metal/run_window.sh`): a window of the test program's own with a layer (602 frames in 20 s), a
  framebuffer-only layer, an `MTKView`, an `SKView` (461 frames, all presented by their command buffer), an
  `SCNView` (457, all presented by SceneKit itself); resized, moved, covered by another window, minimized
  (1,173 frames, three sizes); 3,603 frames in 120 s with the driver's memory the same at eleven looks; the
  process killed while it presented; the service's timer running out with the window up. What the runs
  themselves give as evidence is not someone's eyes and not a picture of the screen (the program has no
  permission to take one and asks for none): the program reads back every presented surface and checks it by
  pixel, none was wrong; macOS calls the window visible; and the presented handlers came back from the
  compositor some 72 ms after each frame (21 to 55 ms in `MTKView`). And the machine's owner, asked afterwards
  whether they had seen the turning orange triangle in the window on that screen, answered "Yes, I saw it":
  the one piece of evidence that the compositor put the card's frames on the screen. After every run the driver had in use what it had before, and WindowServer and the
  desktop were the same processes. Two things that machine does differently from a Mac with a GPU-composited
  desktop: a presented frame reports no time (`presentedTime` is 0), and every view ran at about 30 frames a
  second.
- <a id="the-compositors-part"></a>**The compositor's part, played by the test program.** WindowServer on this
  machine composites with its software compositor and Core Animation's renderer on a software context (read
  from a report macOS wrote of it and from its log: "Software compositor activated."). The same renderer on a
  Metal device is what a GPU-composited WindowServer uses, and the public `CARenderer` makes exactly that
  (read from QuartzCore and SkyLight). So the test program handed `CARenderer` a texture of the device and
  layer trees of the kind a desktop has, each at the screen's 2560 x 1440, offscreen, over SSH, with no window
  and nothing of WindowServer's: opaque and translucent layers, rounded corners that clip, shadows, masks,
  gradients, shapes, text, transforms with perspective, pictures, IOSurfaces as contents (filled by the CPU,
  drawn by the device, and one that a second process draws into frame after frame), a 4:2:0 video frame, sixteen
  of Core Animation's filters and sixteen blend modes, a blur whose radius a mask gives, backdrop blur as a menu
  bar and a sidebar have it, 2,400 layers, and a desktop of all of it: a wallpaper, a menu bar and a dock that
  blur it, four windows with shadows and title bars, text, a menu, a pointer.
  **223 checks on the A750, none failed; 24 pictures compared with Apple's M4 for the same trees: 3 equal byte
  for byte, 20 within their tolerance, none failed**, and one that differs by a choice Core Animation makes on
  the CPU (which curve it undoes for a video frame tagged BT.709: macOS 26 its own, macOS 27 a power of 2.4;
  the same frame tagged sRGB agrees). A desktop takes 7.05 ms a frame on the card (2.7 on the M4), a window
  that moves 3.2, 2,400 layers 21; the first frame of a tree waits 10 to 250 ms for its pipelines, and Core
  Animation has its shaders made ready on a thread of its own after a renderer is made. **What it found was
  the driver's**: Core Animation reads the pass's own target through a
  texture wherever it clips to round corners, blends with a mode or fills a backdrop, and tells the encoder so
  with a memory barrier, which the driver's render encoder did not have: blocks of old contents in the picture,
  and never the same twice. It has one now, inside the pass, with a test of the project's own that fails
  without it. Nothing in the translator, Mesa or the kext. Of the three frameworks' own shader libraries the
  translator takes CoreDisplay's 4 functions, SkyLight's 31 and 179 of Core Animation's 180 (the one is a
  kernel for GPUs of Apple's own design, which Core Animation did not ask for on the card).
- <a id="ca-own-pipelines"></a>**Core Animation's own pipelines: stage 19's open point, closed.** The key-off
  regression of stage 19 failed 6 of the compositor part's checks, "the tree drawn again gives the same bytes".
  Taken apart on the card one thing at a time (the trace, a mark at each frame, records compared byte for byte):
  Core Animation makes the pipeline a layer needs on a thread of its own the first time, and until it is there
  draws the layer with a generic shader of its own that blends in the shader, where the layer's own pipeline uses
  the card's blender. Metal leaves the rounding of a blend to the device, and on the card the two ways differ by 1
  of 255 where a layer blends (on Apple's GPUs both are shader arithmetic). Core Animation draws that way only
  while the generic pipeline is there and the layer's own is not; that pipeline's fragment shader is 521 KB of the
  card's code, which Mesa takes 5 to 11 s to compile. Mesa's cache on disk had made it come at once while the
  cases' own still had to be compiled, so the second frame of six cases was still partly drawn the generic way.
  **The cache changes when the pipelines are there and not what they draw**: with the fix the whole part
  recorded with Mesa's cache off, cold and warm gives the same 24 pictures byte for byte, those of 0.9.0 and stage
  18. The test was wrong on the card, and is fixed: it draws each case's tree once before, then waits after the
  first frame until no pipeline is being made (the driver now counts the pipeline states it is asked for and has
  answered), and only then compares, times and records. A second run of the part in a store that holds what one
  small case put there (the regression's state) fails the regression's 6 checks, with its very byte counts,
  without the fix and passes with it, and its 24 pictures must be the first run's byte for byte. The whole
  key-off regression then passed on 0.10.0, the comparisons with Apple's device as in stage 18. Nothing in Mesa,
  the translator or the kext
  ([docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 9, "Core Animation's own pipelines").
- **The cost of a frame, before and after.** The desktop took 11.4 ms a frame when it was first drawn, and
  three things were named as unsolved. *A surface that has not changed is no longer copied to the card*: the
  driver keeps the surface's seed (IOSurface's own count of its changes) with the texture's image, moves the
  seed when the card itself writes the surface, gives the card surfaces that end inside a page too, and has
  the copies run with the command buffer that reads. That bought the frame: nine surfaces 11.4 ms to 0.8, a
  video frame 8.9 to 0.7, a moving window 8.3 to 3.2, another process's window 4.4 to 1.7, the desktop 11.4 to
  7.05. *The cost of a draw* was measured and is not where it was thought: of the 4.6 ms in which a desktop's
  frame is recorded, the driver's draw path is 0.7 (1.3 µs a draw); 63% of the samples are inside Mesa. 2,400
  layers still take 21 ms: not solved. *Translated shaders are kept on disk*, in the user's own cache folder
  (`~/Library/Caches/ArcXe/shaders`; never in a system location, never for root), under a key that includes
  both builds, each entry checked from end to end before a byte of it is used and written anew if it fails:
  Core Animation's 19 seconds of translation happen once, not at every start. *What Mesa compiles from them
  is kept too*, since stage 19: Mesa's own cache on disk, compiled into the project's build and off there,
  switched on by the Metal driver for its own process in a folder beside the translations that is named by the
  Mesa library's build; a damaged file is recompiled once and replaced (two changes in Mesa: it took such a
  file for a miss for good, and with assertions on it ended the process). SkyLight's 307 pipelines: 110 s
  with an empty store, 1.7 s with it; after 146 of Mesa's 362 files were damaged, 71 s once and 1.7 s again.
  And a user without a home folder (WindowServer's is one) has the store under the cache folder the system
  gives every user.
- <a id="beyond-the-renderer"></a>**What a compositor asks beyond the renderer** (the part `server`; 174 checks
  on the A750, none failed; 133 on the M4). Read from SkyLight, CoreDisplay and Core Animation and
  asked the way they ask it. The two dispatch queues a compositor gives its command queue, which SkyLight and
  CoreDisplay set without asking whether the queue has them: handlers run where Apple's device runs them, on
  the completion queue and never on the committing thread. Shared events: Metal's own object, which is
  IOSurface's and needs nothing from the kext; the driver adds the two commands of a command buffer, by
  cutting it where they stand. **Two processes**: a window's owner draws into a shared IOSurface and attaches
  its event; the compositor finds it on the surface as Core Animation does, commits before the owner has
  drawn, and behind its wait reads the frame that did not exist yet, twelve times of twelve. And **SkyLight's
  and CoreDisplay's own pipelines**: what the two build was read completely (18 pairs of functions from
  SkyLight's library, two blur shaders it compiles from source, three pairs of CoreDisplay's, two kernels of
  Metal Performance Shaders, no compute pipeline), and the test builds them as they are built, from the
  libraries where they lie: **307 pipelines of SkyLight's pairs, CoreDisplay's in its four formats; every
  function came out, every pipeline built, every draw completed**, and what the draws read back agrees with
  the M4's for the same calls (83 results, 50 equal byte for byte, 33 within tolerance, none failed; the two
  machines have two builds of the libraries). That matters because SkyLight hands a
  function it did not get to its next call unchecked: in WindowServer a missing one is a fault, and a pipeline
  that does not build an abort. Nothing failed in the driver, the translator or the kext. What it found is
  Mesa's: the blur shaders of a window's shadow take 0.13 to 0.5 s each to compile on the card, and for the
  largest shadow 22 s.
- <a id="inside-apples-processes"></a>**The bundle inside Apple's processes.** Before the service was
  published under the new boot arguments, what a refused process executes was read from Metal (a class that
  hands out no device is asked once and left alone), the gate's refusal path was gone through and hardened (no
  file touched for WindowServer; the list opened without waiting, so that a fifo in its place cannot hold a
  process's Metal; only whole lines of an over-long list), and the gate was run inside six of Apple's own
  programs without the service (`tools/arcxe-gate-probe`; a library with no signature at all is still refused
  in such programs under the new arguments, and the kernel says so: the bundle is signed ad hoc). Then, with the
  owner's yes, the service for five
  seconds and for thirty: 22 processes loaded the bundle and asked, all were refused, the desktop's processes
  stayed the same processes, no report was written, and WindowServer's log has no line about it.
- **The kernel side of a display pipe, switched off** (ArcXe 0.10.0, `pipe=1`). What the route to the screen
  needs in the kernel was read to its end first: what the kernel does with a new object of Apple's
  `AppleGraphicsDeviceControl` class (the GPU wrangler asks it for its start signal, the policy kext looks at
  one property, the power-management kext at its parent's name; none calls into the running framebuffer if the
  object answers as this one does), how a kext finds an IOSurface by its ID, the exact shape of the pipe's
  selectors and its message, and that nothing in a frame tells a kernel object when the card has finished it.
  Then built: the object, the pipe's user client on the accelerator, the copy, and the driver's marks on
  surfaces the card still writes. On the card, with the owner at the screen: the object alone for twenty
  seconds (the kernel did what the reading said, the desktop did not notice), then the test program in the
  presentation code's part: a frame the card drew, presented as a transaction, arrives in the destination
  pixel for pixel; 155 checks, none failed. WindowServer cannot open either object, and nothing was copied
  to the screen ([docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 9).
- **What WindowServer on the card would take** is read and written down
  ([docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 9). In short: WindowServer decides once, at its
  start, and goes to Metal if any Metal device says it is not headless; the display's device is the one whose
  accelerator the GPU wrangler names for the card (it does name ArcXe's bare service while that is published:
  seen) and whose port matches. Three things keep it on software today, each by itself and each the driver's
  own: the service is not there when it starts; the bundle refuses it by name; and the device says it is
  headless. **And a fourth stands behind them, read in this stage: without a display pipe a display is
  composited in software whatever Metal device there is.** CoreDisplay hands a display without a pipe a surface
  that is plain memory, SkyLight puts its software compositor in the Metal one's place for such a surface, and
  nothing copies a Metal-composited frame into a framebuffer. The short route (a first desktop on the card
  with nothing new in the kernel) does not exist. What a pipe is at the least was read as well: an AGDC object
  (a subclass of a class of Apple's) with four answers, a user client on the accelerator with six calls, and
  one message back for each frame; none of it has to be built on Apple's accelerator family. That such a pipe
  could copy each frame into the firmware's framebuffer is the middle route, and it is all or nothing: once a
  pipe exists WindowServer never falls back, and a pipe without a working Metal device ends WindowServer at
  every start.
- **What is not there or did not agree**: a
  kernel's stage input through an index buffer; tier 2 of argument buffers as an announcement; the seven cases
  above (five of Core Image, whose result is not one thing across two versions of Core Image, and two of
  SceneKit, the anisotropic filter); what the table lists as not there; a texture that is the same memory as a
  buffer or an IOSurface (the texture has an image of its own; for a surface the card copies into the surface's
  pages); in a window: a picture of the screen (the evidence is the surfaces read back and the owner's word
  that they saw the window, not a record of what the glass showed), two windows at once, full screen, a second display, the extended-range formats, a sandboxed
  program, more than about 30 frames a second, and any program other than the test program and the frameworks
  it calls; WindowServer or any process of Apple's with a device; a WindowServer that starts while the service
  is there; of a compositor, SkyLight's and CoreDisplay's own code (their pipelines are built and drawn with by
  the test program; their code runs only inside WindowServer) and presentation; a machine with the boot
  arguments as they were before 2026-11-16 or with SIP's filesystem protections on; macOS 15.

### What the card showed when it was timed

2026-12-04, the A750 in the PC (Ryzen 5 4500, macOS 26.7.3, one monitor at 2560x1440 and 240 Hz, the desktop
composited on the card with `display-flip=1`), with `tools/arcxe-bench` (30 frames a test after 3 that are not
timed; the median). The design and what was changed are in
[HOW-IT-WORKS.md](HOW-IT-WORKS.md#10-what-a-draw-and-a-call-cost-0260), section 10. The Linux reference on the same
card could not be run that day: nothing here is a comparison with Linux.

| Test | Release 0.25.0 | ArcXe 0.26.0 with the new bundle |
|---|---|---|
| `draws` (10,000 in a pass) | 543 thousand a second; 1,529 ns to encode one; 7.3 ms of a frame in the kernel | 1,541 thousand; 443 ns; 1.1 ms |
| `state` (pipeline, buffer and texture set for each) | 254 thousand a second; 3,434 ns | 433 thousand; 1,912 ns |
| `fill` (64 blended layers at 2560x1440) | 28 to 40 Gpixel/s in the first two boots, 97 in a later one | 98 to 100; 64 in the first run after one boot |
| `depth` (the same front to back) | 434 Gpixel/s | 499 to 615 |
| `geometry` | 4.1 Gtriangle/s | 4.1 |
| `compute` | 371 Gstep/s | 425 to 428 |
| `submit` (committed and waited for) | 152 to 157 µs | 131 to 133 µs |
| `submit-q` (500 committed, the last waited for) | 36 µs each | 35 µs |
| `upload` (`replaceRegion`, 1024x1024) | 5,979 MiB/s | 6,045 MiB/s |
| `stream` (16 MiB written and blitted) | 3,613 MiB/s | 3,636 MiB/s |
| `readback` (`getBytes`, 1024x1024) | 543 MiB/s | 3,395 MiB/s |
| `alloc-buf` (64 KiB, made, touched, released) | 130 µs | 59 µs |
| `alloc-tex` (512x512, made and released) | 268 µs | 136 µs |
| `frame` (200 draws, one frame in flight) | 2,872 a second in the first boot, 4,850 to 5,130 in a later one | 6,540 to 7,000 |

Where 0.25.0 has two figures, the lower is from the day's first boot (the PC had been up 20 hours), when the card
was slow to raise its frequency, and the higher from a boot three hours later into the same release; which of the
other rows of that column the frequency touched was not measured, since 0.25.0 has no way to read it.

- **Chrome** (a profile of its own, `tests/browser/`): a WebGL 2 frame of 5,000 draws, two uniforms set for each,
  one pixel read back at its end, 60 frames after 10: 31.6, 34.7 and 31.6 ms a frame on 0.25.0; 12.3, 12.3 and
  12.3 ms on 0.26.0 with the new bundle (11.3 ms in an earlier boot of it).
- **Checks run on that build, all passing**: `tests/run.sh` 106,795 checks, 0 failed (the tables' copies, the
  mapping that is not announced and the low-latency hint each with checks of its own; the last proven to fail when
  a job does not drop what its engine cached); on the PC `arcxe-metal --all` 2,915 checks, 0 failed, before and
  after a sleep of two and a half minutes that the PC's clock ended; `arcxe-client` 59 checks and `--anv` 72
  checks, 0 failed; `tests/webkit/webkit.sh` 19 checks, 0 failed; the browser's `webgl.js`, `webgpu.js`,
  `canvas2d.js` and `control-flow.js` with the values they had before; WindowServer composited with Metal after
  each of the seven restarts made that day (`BootSet=M`).
- **The release's own files** (0.26.0's archive: the same kexts, Mesa's driver as in 0.25.0 byte for byte, and
  the bundle with a new build of the shader translator, the first since 0.22.0's), installed from the unpacked
  archive and run after a restart: `arcxe-metal --all` 2,915 checks, and 2,907 inside WebKit's GPU profile, 0
  failed; `arcxe-client` 59 and 72; the web view's 19; the browser scripts; Chrome's frame of 5,000 draws 12.1 ms.
- **The GuC took Linux's low-latency hint**: the strategy parameter and a queue's `SLPM_GT_FREQUENCY` policy were
  acknowledged by GuC 70.53.0, and `arcxe-client` reads the device's flag (`flags 0x3` with the hint, `0x1` with
  `low-latency=0`).
- **The frequency was slow to rise in two boots and not in the others.** Day's first boot (0.25.0) and the next
  (the first 0.26.0 build, before the hint): `fill` at 28 to 40 Gpixel/s, and `debug.arcxe_freq` read 800 MHz for
  about the first second of a full load, then 2,200 and 2,400; with the floor written to 2,400 MHz `fill` was 100
  Gpixel/s. In five later boots (the hint asked for, given to every queue, not asked for, and switched off with
  `low-latency=0`; one of them release 0.25.0 again) the GT read 600 MHz while the processor was the limit and
  2,400 MHz within a tenth of a second of a full load, and three idle minutes changed nothing. In the last boot
  the first run gave 64 Gpixel/s and every later one 98 to 100. What made the difference is not known.
- **Not looked at**: the windows of other people's programs and the desktop by eye; a game; long sessions; the
  second and third monitor (one was plugged in that day); the test VM.

### What the card showed with the video engines

2026-12-04 and 05, the A750 in the second PC (macOS 26.7.3, the desktop composited on the card throughout),
ArcXe 0.27.0 with `media=1`, Mesa `90a959eb` with the project's patch built with `ANV_VIDEO_CODECS=all`, ffmpeg
8.0 built there with Vulkan, Homebrew's ffmpeg 9.1 as the software reference.

- **The stages**, at the first boot with them and at each of the three after: four engines set up
  (`vcs0 vcs2 vecs0 vecs1`), their four workaround registers read back, each ran a batch 83 to 108 µs after
  submission and its user interrupt came, both classes' default images recorded (8 KiB each) and a context made
  from them ran on each engine, the client ran 8 jobs and its two contexts that named both decoders went onto two
  engines. The four stages took about 80 ms. WindowServer took its session as before.
- **Decode**, each frame's planes hashed and compared with the software decode's (`tests/video/decode.sh`): H.264
  Baseline 1280 x 720 (120 frames), High 1920 x 1080 with B-frames and four reference frames (120), High
  3840 x 2160 (60), AV1 Main 1920 x 1080 at 8 bits (120) and at 10 bits (120): every frame the same, in ten runs of
  each in a row and once more after the next restart. The kext counted 121 decoder interrupts for a clip of 120
  frames. A clip took 1.1 to 3.1 s from the program's start to its end, the software reference's time not
  measured against it.
- **Before one video queue was offered** the two H.264 clips with several keyframes came out with damaged frames
  in 29 of 30 runs with the session's memory in mappable types, and in 3 of 8 runs of the 720p clip before that
  change; the 2160p clip, which has one keyframe, and the AV1 clips never did. With one queue: 0 of 24, then
  0 of 50 over all five clips.
- **Encode** at a constant quantizer, 60 frames of 1920 x 1080 (`tests/video/encode.sh`), decoded in software and
  measured against the source frame by frame: H.264 (qp 24) 4,303,881 bytes, 41.05 dB; H.265 (qp 24) 4,234,884
  bytes, 41.23 dB; AV1 (qp 96) 5,410,925 bytes, 40.66 dB. libx264 at qp 24, no B-frames: 4,688,847 bytes,
  41.37 dB. About a second each, the program's start included.
- **Without the HuC** (0.27.0): an H.265 clip is refused by Mesa at the session. A VP9 clip was not, until Mesa's patch
  refused it too: its third job never ended, the kext took the context away after 5 s ("a job did not finish in
  time; 2 of its 3 jobs had finished"), the GuC reset the engine, and H.264 decoded on the same engine afterwards
  as before.
- **With the HuC** (ArcXe 0.28.0, `i915/dg2_huc_gsc.bin` of linux-firmware 20261019: HuC 7.10.16, build 1046,
  630,784 bytes), 2026-12-05. The stage took 604 to 606 ms at two starts and at a wake: the GSC's restart with
  its memory 92 ms, its PXP client there 266 ms after the next bus conversation began, the request itself 23 ms;
  `HUC_KERNEL_LOAD_INFO` 0x164001. The two tries before those ended at "the GSC has no PXP client" (it was not
  on the list and the host had not allowed additions) and at the connection (the client has a fixed address), and
  left the video engines offered without the HuC, as they should. H.265 Main and Main 10, 1920 x 1080, 120 frames
  each: every frame as the software decode's, twice before and once after a sleep. H.264 and H.265 encoders asked
  for 4,000 kbit/s over 60 frames: H.264 4,450 (constant) and 4,511 (variable) kbit/s at 37.3 dB, H.265 4,165 at
  38.0 dB both ways; AV1 has no rate control in Mesa. The seven decode clips and the seven encodes of
  `tests/video/` passed in one run after a restart. One sleep of 154 s (`pmset sleepnow`, woken by the clock, the
  card without power meanwhile): the wake had the GSC load the HuC anew and the card was back in 835 ms.
- **VP9 with the HuC**: the 8-bit clip's third job never ended, as without it; the 10-bit clip came back with
  frame 0 as the software decode's and the other 119 different. Not looked into; Mesa's patch no longer offers
  the codec.
- **Not looked at**: any program but ffmpeg; two programs at once; the enhancers by anything but the stages' own
  batches; H.264 at 10 bits, interlaced or with more than one slice a frame; AV1 with film grain (ffmpeg was told
  to keep it out of the decoder's hands); encodes longer than two seconds or with B-frames; a sleep with a decode
  running; the test VM.

### What the card showed through VideoToolbox

2026-12-05, the A750 in the second PC (macOS 26.7.3, the desktop on the card), ArcXe 0.28.0 with `media=1` and
the HuC loaded; the decoder built there from `video/` with FFmpeg 8.0 and Mesa `90a959eb` with the project's patch
and all codecs; the Metal bundle release 0.26.0's with the gate rebuilt and the decoder put into it. The clips are
those of `tests/video/`.

- **Through VideoToolbox, the decoder registered in the test program** (`tests/video/vt.sh`): H.264 1280 x 720
  (120 pictures), 1920 x 1080 with B-frames (120), 3840 x 2160 (60), H.265 Main and Main 10 1920 x 1080 (120
  each): every picture's MD5 that of VideoToolbox's own software decoder. AV1 at 8 and 10 bits (120 each), for
  which this Mac's VideoToolbox has no decoder at all: every picture as ffmpeg's software decode. Each sample
  came back once and before its call returned, synchronously, asynchronously and with reordering allowed. Asked
  for BGRA, VideoToolbox converted and the 120 pictures were those it makes from its own decoder's. The same
  seven passed with the decoder brought in by the installed Metal bundle alone.
- **Pictures a second, pixel buffer in hand, hashing off**: H.264 720p 348 (Apple's software decoder on this
  machine's twelve threads: 276), 1080p 185 (79), 2160p 57 (33); H.265 1080p 352 (367), 10 bits 277 (307); AV1
  335 and 268. Nearly all of a picture's time is waiting for the engine and bringing the picture back (1080p
  H.264: about 5 of 5.4 ms); FFmpeg's reading of the stream is 0.25 ms.
- **Thirty sessions one after the other in one process**: the same pictures every time, one decoder context in
  the kext while a session ran and none after. **Three processes at once** (H.264, H.265 10 bits, AV1): all
  pictures right, and the second decoder was used (121 interrupts on `vcs2`).
- **A session that starts in the middle of a group of pictures** (seven samples left out): H.264 and H.265 gave
  113 pictures of 113 (Apple's H.264 decoder reported 40 of them failed); AV1, whose clip has one key frame,
  failed all 113 in 8 ms and nothing hung.
- **Streams it does not take**: H.264 High 10 and H.265 4:2:2 at 10 bits were refused at the session and
  VideoToolbox went on to Apple's decoders (which decode the second and not the first). With the driver file
  taken away the same: Apple's decoder, every picture.
- **ffmpeg 9.1 (Homebrew) with `-hwaccel videotoolbox`**, the registration inserted into it: all seven clips on
  the card, every picture as its own software decode. Without the registration it has no AV1 through VideoToolbox
  on this Mac. The first try at AV1 failed: ffmpeg hands over one frame at a time and wants a picture for a frame
  that is never shown, which the decoder then did not give.
- **Google Chrome 158**, its own profile, the clips opened as files, six seconds each: all seven played on the
  card, 195 to 240 frames decoded and none or one dropped by Chrome's count, 203 to 241 decoder interrupts in the
  kext for each, the 2160p clip among them. The first try ended Chrome's GPU process three times in a row at the
  decoder's first device (the eight bytes of Mesa's, HOW-IT-WORKS.md "VideoToolbox"). With hardware decoding
  switched off this Chrome does not play the H.265 clips at all.
- **Chrome's picture of one H.264 frame, card against Chrome's own software decoder**, captured by the browser:
  not the same. The middle tones are lighter by up to 16 of 255 on the card's path, the ends meet, a smooth
  curve. The decoded samples are the same to the byte (above), so the difference is in how the two paths are
  turned into colours; the clip names no colour space and VideoToolbox attaches its guess. Not looked into
  further, and not compared with a Mac whose hardware decoder is Apple's.
- **What VideoToolbox did with a plug-in in `/Library/Video/Plug-Ins`**: read its `Info.plist` and never loaded
  it; the bundle was taken out again.
- **Not looked at**: Safari and any web view (one try with the project's WebKit test program did not get as far
  as a video), QuickTime Player and AVFoundation's players, H.265 with alpha, Dolby Vision, interlaced H.264,
  streams whose size changes, playing for longer than a few seconds, a sleep with a session open, the test VM.

**Encoding**, the same day and machine, the HuC loaded; the bundle now `ArcXeVideo.bundle`, decoder and encoder
in one file, FFmpeg 8.0 built with `h264_vulkan` and `hevc_vulkan` besides.

- **Through VideoToolbox** (`tests/video/vt_encode.sh`, the encoder registered in the test program and brought in
  by the installed Metal bundle alone): four clips, 720p, 1080p and 2160p at 8 bits and 1080p at 10, encoded in
  32 ways, each file decoded by ffmpeg in software and measured against its source picture by picture. At the
  default quality (quantizer 26) H.264 43.8 to 46.8 dB, H.265 43.9 to 47.0, Main 10 45.3. At a bit rate, average
  or constant, 1,843 kbit/s for 720p, 4,147 for 1080p, 16,588 for 2160p: the files came out 3% under to 11% over
  (1080p H.264: 4,344 and 4,320 kbit/s at 38.4 dB; H.265 4,006 and 4,313 at 39.4 and 39.6), the 2160p ones 45.1
  to 46.7 dB. A key picture asked for every 25 pictures: there, and nowhere else. The bit rate doubled at picture
  30 and quartered at picture 80: a new encoder each time, a key picture at each, 120 pictures out of 120. Every
  sample came back before its call returned; no engine context was left in the kext after any of them.
- **What a session was asked besides**, one clip each: H.264 Constrained Baseline at 6,000 kbit/s (6,208, 39.0 dB)
  and Main at quality 0.5; H.265 Main 10 asked for by its profile from 8-bit pictures (VideoToolbox converts
  them); BGRA pictures handed in (VideoToolbox converts, 39.0 dB at 6,280 kbit/s); 854 x 480, which is not a
  multiple of sixteen (45.7 dB); BT.709 named, which the file then says. A 1080p picture takes 0.6 ms to get into
  the card's memory and 6.9 ms to encode; the whole tool, reading and decoding the source included, ran at 81
  pictures a second for 1080p, 259 for 720p, 33 for 2160p.
- **Three encoders at once, each in its own process**: the second came out with two key pictures of 25 bytes and
  118 failures, every time, H.264 and H.265, with rate control and without, and the ffmpeg program two at a time
  showed the same (one file of 4.3 MB, one of 1,110 bytes). The second process's context is on the second decoder,
  `vcs2`, and Mesa read the byte count from the first decoder's register (HOW-IT-WORKS.md "VideoToolbox"). With
  that put right: three at once the same file three times, at a quality and at 4,000 kbit/s, 120 interrupts on
  `vcs2` each time; the ffmpeg program two at once the same bytes twice for H.264, H.265 and AV1.
  `tests/video/encode.sh` passed its seven cases with that Mesa as before.
- **ffmpeg 9.1 (Homebrew)**: `-c:v h264_videotoolbox -b:v 4M` and `hevc_videotoolbox` with the registration
  inserted: 4,194 kbit/s at 38.3 dB and 3,872 at 39.3, no complaint about a property. Without the registration,
  on this Mac: "Cannot create compression session: -12908", as before there was an encoder, and the same with the
  encoder in the installed Metal bundle only, since ffmpeg has no Metal of its own.
- **Google Chrome 158**: at its start the GPU process makes a 640 x 480 session with each encoder and from then
  on reports H.264 and H.265 hardware encoding. WebCodecs with a hardware encoder preferred
  (`tests/browser/video-encode.js`): 90 pictures of 1280 x 720 at 3 Mbit/s to H.264 ("quality" mode) and to
  H.265, two key pictures where they were asked for, on the card; decoded again, picture 60 differs from what
  was drawn by 0.78 and 0.68 of 255 on average. H.264 in "realtime" mode: "Encoder initialization error", because
  Chrome then asks VideoToolbox for its low-latency rate control and VideoToolbox answers -12902; the test tool
  gets the same answer with the card's encoder and with Apple's encoders alone. A call in one page
  (`tests/browser/webrtc-loopback.js`, H.264): 147 pictures sent and 146 received in five seconds, decoded on the
  card, encoded by Chrome's software encoder.
- **Not looked at**: encoding without the HuC (the fall back to a constant quantizer has not run on a card);
  B-pictures; recordings longer than four seconds; QuickTime's and the system's screen recording, AVFoundation's
  exporters, Safari; H.265 with alpha; a sleep with a session open; whether Linux shows the second decoder's
  fault too.

### What the card showed with Metal 3

2026-12-05, on the second physical PC (A750, macOS 26.7.3, ArcXe 0.28.0 as a test kext, the Mesa of release
0.26.0), with a Metal bundle built from the branch `metal3`. How each thing is done is in
[HOW-IT-WORKS.md](HOW-IT-WORKS.md#metal-3); this is what was seen.

- **The card's own driver first.** Before anything was built on them, Khronos's conformance tests were asked
  whether Mesa's mesh shaders and ray queries work on this card under this kext: `dEQP-VK.mesh_shader.ext.smoke.*`
  67 of 67 passed; `dEQP-VK.ray_query.builtin.flow.comp.*` (triangles and bounding boxes), `.primitiveid.frag.*`
  and `.instanceid.comp.triangles` 5 of 5, which build acceleration structures of both kinds and of instances.
  Nothing in the kext had to change for either.
- **Tessellation** drew right at the first run on the card but for one thing, the winding (the driver draws into a
  viewport that is turned over). What the tests had been written to was found on Apple's M4 first: which factor
  goes to which edge of a quad and of a triangle patch, that the default partition mode is pow2, and that a patch
  index buffer names the patch's control points, data and number, and not its factors.
- **Mesh shaders** drew right at the first run: a mesh function alone, with the grid from a buffer, and behind an
  object function that hands on a payload and asks for one to four mesh threadgroups, every pixel as on the M4.
- **Ray tracing**: an intersector in a kernel and in a fragment function, instances with matrices, masks and user
  IDs, a refit and a compacted copy were right at the first run. An intersection query met nothing: the
  translator started it with a mask of 0 (fixed there).
- **Fast resource loading** needed nothing: Metal's own classes loaded parts of a file into a shared buffer, a
  private buffer, a texture and the program's memory.
- **The numbers.** The test program through Metal's loader, the bundle installed: `--all` 3,096 checks, 0 failed
  (the new part `metal3`: 165); on the M4 3,021, 0 failed. The parts asked for by name: frameworks 31, layer 244,
  compositor 215, server 166, lost 26, broad 6, none failing (pipe was not run: it wants root and takes the
  display pipe). Host tests 109,887 checks. The translator: 2,294 library tests, and its two new files' three.
- **Programs.** Maps, Safari, Notes, System Settings, Preview and Chrome were started on the installed bundle and
  quit after 25 seconds: each got a device, none left a crash report, and the log had one new line (Maps asks a
  binary archive for `newSpecializedFunctionWithHash:libraryPath:`, which is answered nil). Nobody looked at their
  windows. No program that asks for Metal 3 by name has been run.

### What the card showed with the desktop on Metal 3

2026-12-05, on the second physical PC (A750, macOS 26.7.3, one monitor at 2560 x 1440, `display-flip=1`), ArcXe
0.29.0 as a test kext and a Metal bundle built from the branch `windowserver-metal3` (the Mesa of release 0.26.0).
How it is done is in [HOW-IT-WORKS.md](HOW-IT-WORKS.md#the-desktop-on-metal-3); this is what was seen. The
readings are in `out/readings/ws-metal3-2026-12-05` of the development machine.

- **Before the change**, with the Metal3 answer forced on the test program (`ARCXE_METAL_FAMILY=metal3`): the
  server part passed (166 checks), the compositor part ended at its fifteenth case, `filters`, in
  `CA::OGL::MetalContext::create_pipeline_state`; the log named `Tc33Xh_Isrc` and the translator's "cannot
  reinterpret load".
- **With the translator's fix** the compositor part ran to its end with the answer, in a bundle that was not
  installed: all checks but the one that needs the bundle installed.
- **The first boot** on a device that says Metal3 (the kext still 0.28.0): `BootSet=M`, `Granted=Yes`, frames
  flipped, no report. In WindowServer's log a method nobody had asked it for before,
  `newTiledTextureWithBytesNoCopy:length:descriptor:offset:bytesPerRow:`, and Core Animation's "nil client
  storage texture from buffer" 81 times in the first minutes. The boot before, on Common1, had 124 "nil linear
  texture from buffer" in 14 hours; the next boot, with the driver's no to client storage, had 12 of those in its
  first minutes and none of the other.
- **What the device answers**, asked through the loader (260 yes-or-no properties): 48 yes with no family and
  with Common1, 110 with Mac2, 111 with Metal3.
- **With the driver's seventeen noes** (the audit of the same day; a bundle installed at 16:50, a restart at
  16:56): 93 yes with Mac2 and 94 with Metal3, 48 with Common1 as before; the parts caps, family, metal3,
  compositor, server, frameworks and broad pass before and after with records that are the same byte for byte;
  the fixed load after the restart 18.52 s (first round), 6.26 and 6.26 s for 792, 891 and 902 frames.
- **A sample's least level** (`min_lod_clamp()`, the translator's fix of the same evening; a bundle installed and
  a restart at 17:19): the new test `texture.mip_min_lod` fails 5 of its 6 checks on the card with the
  translator of before and none with the new one, and passes on Apple's M4; 95 yes with Metal3; `--all` 3,109
  checks, compositor 225, server 174, layer 252, frameworks 39, broad 14, lost 34, none failed; the fixed load
  18.31 s (first round), 6.08 and 6.05 s for 770, 879 and 860 frames. The translator: 2,294 library tests and its
  four files' eight.
- **Release 0.29.0's bytes** (kexts as above; a bundle with Mesa built anew from this source with Mesa's default
  codecs, without the VideoToolbox part; three restarts, one of them without `media=1`): `--all` 3,109 checks,
  compositor 225, server 174 (140 s the first time with the new Mesa, which compiles everything anew), layer
  252, frameworks 39, broad 14, lost 34, none failed; inside WebKit's GPU profile 3,089 of which 3 fail, the test
  program's own writes of a file, which that profile refuses; WebKit's web view 19; Chrome's WebGL, WebGPU,
  canvas and control-flow pages as before; `arcxe-client` 59, and of its 72 for Mesa's calls one fails where the
  desktop's programs hold the video memory the CPU reaches at its reserve, so that the test's mapped buffers go
  to system memory (the rule of 0.21.0) and the count it watches does not rise. With `media=1` an ffmpeg built
  with Vulkan decodes the two AV1 clips on the card through the release's Mesa, every frame as software does;
  H.264 and H.265 are not offered by it, and ffmpeg's AV1 encoder refuses it (no `VK_KHR_video_maintenance1`,
  which Mesa offers only with H.264 or H.265 built in). A sleep of 154 s and a wake; the fixed load 6.06 and
  6.10 s.
- **What Core Animation compiles** in the compositor part: 82 functions with either answer; 67 named `...Xh...`
  and 11 `..._lph` with Metal3, 59 `...Xc...` and 11 `..._lpf` with Common1; none refused.
- **The desktop**: twelve applications, Mission Control, Launchpad, the test program's window with its script in
  four kinds of view: WindowServer the same process, 3,627 frames shown. The owner's window manager (yabai) ended
  once in its own handler for a window that had gone, with nothing of the driver in the process.
- **The cost**, a fixed load of about 17 s, three rounds: WindowServer's processor time 6.13, 6.06, 6.26 s with
  Metal3 (854, 867, 874 frames) and 18.12 (first after a boot), 6.15, 6.07 s with Common1 (790, 870, 884).
- **Sleep**: 154 s, woke by the clock; the kext's record says saved in 757 ms, restored in 872 ms, one head lit
  again in 17 ms; 547 frames of the window script afterwards, none late or missed.
- **The way back**: `desktop-family=1`, a restart: the registry has `"DesktopFamily"=1`, the report says
  "WindowServer's device answers GPU family Common1 (desktop-family in the kext's config)". The line taken out
  again and a restart: Metal3.
- **The numbers.** Through the loader with the installed bundle: compositor 225 checks, server 174, layer 252,
  frameworks 39, broad 14, lost 34, `--all` 3,096, none failed; compositor and server with
  `ARCXE_METAL_FAMILY=common1` 225 and 174. Host tests 109,887 checks. The translator: 2,294 library tests, and
  its three files' four. On Apple's M4 (macOS 27.2) the compositor part fails one or two of "the tree drawn again
  gives the same bytes", different ones each run, with the test program of before this stage too.
- **The screen**: no session saw it. The machine's owner looked at the desktop on the last of that day's boots
  (Metal3) and found it right.

### What the card showed with AV1 at a bit rate

2026-12-06, the A750 in the second PC (macOS 26.7.3, the desktop on the card), ArcXe 0.30.0 with `media=1` and the
HuC loaded; Mesa `90a959eb` with the project's patch and all codecs, the ffmpeg 8.0 built there with Vulkan,
ffmpeg 9.1 as the software decoder and the measure. The clips are the test pattern of `tests/video/make_clips.sh`
(moving, with noise in every picture, so hard on an encoder), 1920 x 1080 at 30 pictures a second unless said, ten
seconds unless said. No kext was changed; the PC was restarted once, for the Metal bundle with the new encoder.

- **The first run** asked ffmpeg's `av1_vulkan` for a constant 4,000 kbit/s over two seconds and got 4,264, a
  stream a software decoder read without complaint. In its headers: the quantizer 121, 121, 127 in the first
  three pictures where the driver had been handed 128, loop filter levels 13, 13, 7, 7 where ffmpeg had written
  zeros and so two more of them than the header had held, each picture one frame OBU with its size in four bytes.
  The same encoder at a constant quantizer gave the bytes it had given before the change.
- **The motion search without references**, which that run made plain: a predicted picture of 51 KB after a key
  picture of 58 KB. With the references named: 23 KB. At quantizer 160, 6,609 kbit/s at 34.3 dB before and 3,251
  at 35.1 dB after; at quantizer 96 over two seconds, 5,410,925 bytes at 40.7 dB before and 4,010,542 at 40.3
  after (H.264 at 24: 4,303,881 at 41.0; H.265: 4,234,884 at 41.2).
- **Rates, constant**: 2,000 asked, 2,007 came; 4,000, 4,052 (35.5 dB; before the references 33.7); 8,000, 8,035
  (36.8; before 34.9); 20,000, 20,030. H.265 on the same clip: 3,943 at 36.7 dB and 7,984 at 38.0. **Average**,
  with a peak half as high again or twice: 2,000, 2,059 (34.5 dB); 4,000, 4,044; 8,000, 8,090.
- **Other sizes**: 1280 x 720 at 2,000, 1,988 (39.4 dB); 640 x 360 at an average 600, 626 (39.7); 3840 x 2160 at
  12,000 over two seconds, 11,933 (40.2), and at quantizer 128, 17,823 (40.8). **10 bits** (four seconds): 4,000,
  4,054; an average 8,000, 8,290. **A key picture every 300**: 3,993.
- **Two minutes** at a constant 6,000: 3,600 pictures, 6,062 kbit/s; the twelve stretches of ten seconds between
  5,922 and 6,249; no complaint from the decoder; no engine context left.
- **Every picture a key picture**: 20,000 asked, 25,978 came; 40,000, 50,120; H.265, 22,389 of 20,000. The first
  ten pictures are three times their share, the HuC then settles at about a sixth over.
- **The HuC's rounding of its own** (a switch in what it is handed, which Intel's driver sets): 35.44 dB where
  35.46 without. Left off.
- **ffmpeg's B-pictures** (`-bf 2`, its default for this encoder): 200 pictures decode of 300 and their times
  are wrong, at a constant quantizer and at a rate, and the same with the Mesa of before this work; H.265 with
  `-bf 2` is whole. The stream lacks the headers that show a picture encoded earlier. Not looked into.
- **`tests/video/encode.sh`** with that Mesa: nine cases passed, AV1's 4,183 (constant) and 4,313 (average) of
  4,000 at 37.0 dB beside H.264's 4,450 and 4,511 at 37.3 and H.265's 4,165 at 38.0. `decode.sh`: the seven clips
  as before.
- **Through VideoToolbox** (`tests/video/vt_encode.sh`, the bundle named and then installed): 49 cases over four
  clips passed, 17 of them AV1. At the default quality (quantizer 104) 42.1 to 45.2 dB; 1080p: 13,247 kbit/s at
  42.1 dB where H.264 has 12,747 at 43.8. At a bit rate, average and constant: 1,894 and 1,824 of 1,843 for 720p
  (41.6 and 41.5 dB), 4,286 and 4,105 of 4,147 for 1080p (38.0 and 37.9; H.264 38.4, H.265 39.4 and 39.6),
  17,947 and 16,400 of 16,588 for 2160p (45.2 and 45.0). A key picture every 25 where asked and nowhere else; the
  rate doubled and quartered on the way; 10-bit pictures at the default quality 44.3 dB and at 4,147, 4,304
  (36.7 dB). The file AVFoundation wrote of the samples says AV1 Main and decodes to 120 pictures of 120. A 1080p
  picture takes 2.6 ms to encode; the whole tool ran at 190 pictures a second. Three at once, each in its own
  process: the same file three times, the second decoder's interrupts counted.
- **Installed**: the Metal bundle of release 0.29.0's parts with this video part in it, one restart. A program
  that only asks Metal for its devices then has the AV1 encoder: 19 encode cases and three decode clips passed,
  and the Metal test program's 3,096 checks.
- **Not looked at**: more than one tile a picture; a second encode of a picture when the HuC asks for one; AV1
  at a bit rate without the HuC (the VideoToolbox encoder then falls back to a constant quantizer, which was
  seen for H.264 and H.265 only); any program but ffmpeg and the project's test program; a sleep while encoding.
- **Release 0.30.0's first bytes** (2026-12-06; replaced the same night, below; the kexts are those the PC had
  run since the night before, byte for byte; a bundle with 0.29.0's driver and translator and Mesa built anew
  from this source with Mesa's default codecs, without the VideoToolbox part; one restart, one monitor,
  `media=1`): `--all` 3,109 checks, compositor
  225, server 174, layer 252, frameworks 39, broad 14, none failed; inside WebKit's GPU profile 3,089 of which 3
  fail, the test program's own writes of a file, which that profile refuses; WebKit's web view 19;
  `arcxe-client` 59 and 68 for Mesa's calls, of which one each fails with `media=1`: the two checks expect two
  classes of engines and no HuC, as before the video engines. An ffmpeg built with Vulkan decodes the two AV1
  clips on the card through the release's Mesa, every frame as software does; ffmpeg's AV1 encoder refuses that
  Mesa as it refused 0.29.0's (no `VK_KHR_video_maintenance1`). A sleep of 155 s and a wake: the same
  WindowServer, the HuC loaded again, `--all` 3,109 after it. Chrome's pages were not run for this release, nor
  more than one monitor with these bytes on this day.
- **Release 0.30.0's bytes as replaced** (2026-12-06, at the owner's word that a release may carry AV1 and
  nothing of H.264 or H.265; the same kexts; a bundle with 0.29.0's driver and translator, Mesa with its default
  codecs built anew from this source, which now offers the extension ffmpeg's AV1 encoder asks for, and the
  VideoToolbox part built for AV1 alone; one restart, one monitor, `media=1`): `--all` 3,109 checks, compositor
  225, server 174, layer 252, frameworks 39, broad 14, none failed; inside WebKit's GPU profile 3,089 with the
  same three; WebKit's web view 19; `arcxe-client` as above. Through the archive's Mesa an ffmpeg built with
  Vulkan decodes the two AV1 clips, every frame as software does, and encodes AV1: 4,010,542 bytes at
  quantizer 96, 4,183 and 4,313 kbit/s of 4,000; H.264 and H.265 it is refused. Through VideoToolbox with the
  installed bundle: AV1 encoded in seven cases (1080p at 4,147: 4,286 and 4,105 kbit/s, 38.0 and 37.9 dB; 10
  bits 4,304), with the bundle named seventeen over four clips; the two AV1 clips decoded, every picture as
  ffmpeg's software decoder's; an H.264 session got Apple's decoder, and an H.264 encode asked of the video part
  was declined and VideoToolbox used its own. Google Chrome 158: its GPU process registered one decoder and one
  encoder, played both AV1 clips on the card (two decoder sessions, 114 and 120 pictures, none failed) and an
  H.264 clip without it; the WebGL, WebGPU, canvas and control-flow pages with the values they had. A sleep of
  155 s and a wake: the same WindowServer, `--all` 3,109, AV1 encoded at a bit rate and decoded through
  VideoToolbox after it. In the video part's binary nothing of FFmpeg's H.264 or H.265 decoders, encoders or
  parsers; what still carries their names are FFmpeg's tables of profile names and the names of Apple's
  constants that this project's own code refers to.

## How it was put together, before the desktop

The diagram as [DEVELOPMENT.md](DEVELOPMENT.md) had it until 2026-12-04, when it moved here with the record.

```
Metal program -> Metal.framework -> ArcXeMTLDriver.bundle (metal/) -> AIR -> the system's LLVM -> translator/
              -> SPIR-V -> libvulkan_intel.dylib -> ArcXeUserClient -> ArcXe.kext -> card           (works; a window too)
CAMetalLayer (QuartzCore) -> a texture on its IOSurface from the bundle -> the card writes the frame into the
              surface's pages -> the layer's image queue -> WindowServer (composites without the card) (works)
Vulkan program -> libvulkan_intel.dylib (Mesa ANV + anv/) -> ArcXeUserClient -> ArcXe.kext -> card  (works, no window)
deqp-vk (Khronos's tests) -> arcxe-vk-icd-shim -> libvulkan_intel.dylib -> the same                 (a subset runs)
WindowServer -> ArcXeFB.kext (IOFramebuffer)                                                        (written, not run)
                ArcXe.kext: Linux xe's bring-up, in C, over os/xe_os.h                              (levels 1-5)
a process -> ArcXeUserClient -> the same core: Linux xe's calls                                     (level 6)
the card's interrupt (MSI) -> a thread of the kext -> the same core: Linux xe's handler             (level 7)
a timer of the kext -> the same core: a job that never ends loses its context                       (level 8)
```

(Corrected 2026-12-04: `ArcXeFB.kext` runs, as the status table above says (0.2.0 on the firmware-lit display, 0.3.0
in the virtual machine), and with `desktop=1` WindowServer composites on the card: it has a Metal device of the
bundle, and IOPresentment hands each frame to the kext's display pipe, which copies it to the screen's memory or,
with `display-flip=1`, points the display's plane at the image it was drawn into. [README.md](../README.md),
"How it is put together", has the diagram as it is now.)
