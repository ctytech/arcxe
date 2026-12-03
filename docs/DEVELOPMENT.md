# ArcXe: the development record

This was the project's README until 2026-11-28, when a short one took its place ([../README.md](../README.md)).
It is kept whole: the status table with how each piece was checked, what the card showed at each level, the Mesa,
conformance and Metal results, every setting of the config file, and what is left. Commands are given from the
repository's root. Where it and [HANDOFF.md](HANDOFF.md) differ, the handoff is newer.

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
> which this one says it is not.)
> [docs/HANDOFF.md](HANDOFF.md), section 0, has all of it; the paragraph below is the state at the physical
> PC's end.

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
> ArcXeFB is not the cause; the card's dropping out early in boot is, and that is for the hardware side. Read [docs/HANDOFF.md](HANDOFF.md)
> (section 0) before building, installing or booting anything.
> Later sections are the historical bring-up record; where they conflict with the handoff, the handoff is current.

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
blocked or killed the experimental WindowServer. No display transaction has completed on this path. See
[docs/HANDOFF.md](HANDOFF.md) for the exact logs, current machine state and next steps; an accelerator kext of
Apple's family and mode setting remain separate, larger work.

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
| `ArcXeMTLDriver.bundle`: a Metal driver on Mesa's Vulkan driver, written for this project (`metal/`), loaded by Metal.framework. What ordinary Metal programs use: buffers, textures (1D to cube arrays, 3D, multisample) and samplers as shader arguments, arrays of textures, vertex descriptors, indexed, instanced and indirect draws, 64 pixel formats, depth and stencil, blending, 8 colour attachments, multisampling with resolve, compute, the blit encoder, heaps, function constants, reflection, visibility results, CPU reads and writes, command buffer status, handlers and errors ([the table](#what-of-metal-there-is)); shaders through Apple's compiler, the system's own LLVM and the translator in `translator/` (LGPL-3.0-or-later, a library of its own). `supportsFamily:` answers yes to Common1 and no to every other family; argument buffers are there (tier 1 is what the device says). A process gets a device only if it asked for one, and WindowServer never | works | **on an Arc A750**, as an ordinary user, through Metal's own loader. The first triangle was right in all 65,536 pixels the first time it ran, and `tests/metal/run_metal.sh` (1000 and 20,000 frames on one device, 20 processes in a row, five at once, 24 that exited in the middle) passes as it did, on the driver as it is now. All of Metal that is there: `tests/metal/run_parts.sh`, every part once (2,591 checks, none failed, no known limit left), five times in one process, by three processes at once, a kernel that never ends alone and beside a process that draws, every part again after it, and the same with Mesa's assertions on (none fired). The same program on an Apple M4: 2,522 checks, none failed; the two machines' results compared value for value: 822 results, 12,150,250 values, 767 results equal byte for byte (all 661 that Metal defines exactly), 55 within their tolerance. **Apple's frameworks, handed the device**: Core Image, MetalKit, Metal Performance Shaders, SpriteKit and SceneKit all took it and drew; 11 pictures, 8 byte for byte what the M4 drew, 3 within 1 of 255. **And asked for what they have** (`tests/metal/run_broad.sh`): 481 cases, every one with a result on the card, 473 agreeing with Apple's device ([the table](#apples-frameworks-broadly)). A kernel that never ends: `MTLCommandBufferErrorTimeout` after 5.0 s (after 0.65 s beside another process, when the card's firmware resets the engine first), `MTLCommandBufferErrorAccessRevoked` for everything after it in that process, and the next process draws. After each run the driver had in use what it had before (0 KiB system, 35,008 KiB video), `arcxe-client`, `arcxe-client --anv` and `arcxe-vk` passed, and the desktop's processes were the same processes. Nine defects found in the translator and fixed there (one earlier, four with argument buffers, three by the frameworks, and the one those left: it read zero through a pointer it could not follow, and refuses now, which sends such a kernel the way that follows it), one omission made up for in the driver. **Drawables and a window**: the next row. Until 2026-11-16 macOS refused to load the bundle into WindowServer and Finder (library validation); since the machine's owner changed its boot arguments it is loaded there, and refuses them itself ([below](#what-the-card-showed-with-metal)). The project changed no security setting |
| Drawables: a `CAMetalLayer` on the device (`nextDrawable`, the texture on the layer's IOSurface, `presentDrawable:`), with the surface's own pages given to the card, which writes each frame into them | works | **on an Arc A750**: without a window over SSH (244 checks, the frames read back from the IOSurfaces, the same on an Apple M4), and in a window of the test program's own on the machine's screen: a layer, `MTKView`, `SKView`, `SCNView`; resize, move, cover, minimize; 3,603 frames in 120 s; the process killed while presenting; the service's timer running out. Every presented surface read back and checked, none wrong; WindowServer and the desktop untouched. A frame of 2560 x 1440 costs 3.2 ms from commit to completed (25 ms when the rows went through the CPU) |
| The compositor's part: Core Animation's renderer (`CARenderer`, the code WindowServer composites with) on a texture of the device, drawing layer trees of the kind a desktop has at 2560 x 1440: layers with alpha, rounded corners, shadows, masks, gradients, shapes, text, transforms, pictures, IOSurfaces (also one another process draws into), a video frame, Core Animation's filters and blend modes, backdrop blur, 2,400 layers, a whole desktop | works | **on an Arc A750**, offscreen, over SSH: 223 checks, and 24 pictures compared with an Apple M4's for the same trees: 3 equal, 20 within their tolerance, 1 that differs by the two systems' Core Animation, none failed; a desktop in 7.05 ms a frame (11.4 before a surface that has not changed stopped being copied). One defect of the driver found and fixed on the way (a pass that reads its own target). The pictures are the same byte for byte with Mesa's cache on disk off, cold and warm; the test compares frames only once Core Animation has made its own pipelines (stage 19's 6 failures were the test's: [Core Animation's own pipelines](#ca-own-pipelines)) |
| What a compositor asks beyond that renderer: the dispatch queues of a command queue, shared events and the two event commands of a command buffer, `isHeadless` as a setting, a store of translated shaders on disk, and SkyLight's and CoreDisplay's own pipelines | works, in the test program | **on an Arc A750**, offscreen, over SSH, through Metal's loader: 174 checks, none failed (133 on an Apple M4, which has no store, gate or headless switch to check). 307 pipelines of SkyLight's 18 pairs of functions, its two blur shaders compiled from its own source, CoreDisplay's pipelines in its four formats, two kernels of Metal Performance Shaders that SkyLight encodes: every function came out, every pipeline built, every draw completed; what the draws read back agrees with the M4's for the same calls (83 results: 50 equal byte for byte, 33 within tolerance, none failed). An event crosses between two processes with an IOSurface, as Core Animation carries it, and the compositor's command buffer waits for it. What it found is Mesa's: the shaders of a large window shadow take 22 s to compile |
| The bundle inside Apple's own processes | loads, and refuses each | **on the A750 machine**, since its owner changed the boot arguments: 22 processes (WindowServer, Finder, loginwindow, ControlCenter among them) load the bundle at each publish and ask; each is refused, WindowServer by name before a file is touched; the desktop's processes stay the same processes, no report, nothing in WindowServer's log. Checked from the gate's own log lines in every run of the scripts |
| `ArcXe.kext` 0.10.0: the kernel side of a display pipe of the project's own ("the middle route"), behind `pipe=1`, off unless asked for, never at boot. An AGDC object (a subclass of Apple's `AppleGraphicsDeviceControl`, against a header written from the binary and checked against the running kernel's class before an object is made) that answers the four attributes the presentation code asks; `IOServiceOpen` type 4 on the accelerator with the six selectors and the completion message; the copy of an IOSurface, found by its ID, into a surface the client names; marks by which the Metal driver says that the card is still writing a surface; a door for the test program | works, away from WindowServer | **on an Arc A750** (one boot, at the first attempt): with the key off levels 1 to 8 three times, the clients and the whole Metal regression as on 0.9.0 (the compositor part's pictures byte for byte; its 6 failures in the stage's own run were the test's, see [Core Animation's own pipelines](#ca-own-pipelines)). The AGDC object alone for 20 s: the kernel's GPU wrangler asked its start signal once and was refused, AppleGraphicsDevicePolicy did not attach, the desktop's processes and the picture stayed. The pipe with the test program as root in the presentation code's part: 155 checks, none failed; a frame the card drew arrives in the destination in all 3,686,400 pixels; 300 transactions at 8.2 ms each; two clients and a second process; a process killed with nine transactions open; surfaces freed before their transactions end; a transaction while the card is busy waits for the driver's mark (without the mark 98% of the pixels are the old frame). Apple's own `IOAccelDisplayPipeCreate` makes a pipe on it. On the model 101,469 checks; 144 injected bugs, of which 139 fail checks, 3 end the tests and 2 change nothing observable |
| WindowServer compositing on the card | **has happened once, on the login window; not a usable desktop**: with the one-shot boot session, ArcXeFB on the screen and the Metal driver answering `_deviceWrapper`, WindowServer chose the Metal compositor (`BootSet=M`) and the display pipe carried its frames to the screen | **in the VM** (2026-11-28, one boot): 6,821 transactions in 158 s, 6,813 completed (27,906,048,000 pixels, exactly 6,813 x 2560 x 1600), 7 failed, 1 dropped, 43 frames a second; the host's captures of the VM's screen show the login window as the Metal compositor draws it, the clock advancing; no crash, hang or panic report; killed on purpose, everything was withdrawn within 32 ms and the next WindowServer composited in software. The boot before it, without `_deviceWrapper`, ended in CoreDisplay's assertion "Failed to create MetalDevice" 1.4 s after the grant, which is what the PC's one attempt had looked like. Not done: a login, any use, more than one boot, the card's own outputs. See [docs/HANDOFF.md](HANDOFF.md). Do not present this as a working accelerated desktop |
| **Programs on the card** (2026-11-29; in a release since 0.19.0): a list of processes that are given a Metal device, where a sandboxed process can read it (`/Library/GPUBundles/ArcXeMTLDriver.allow`, a line that ends in a star is a prefix); Mesa's layer opens the user client on the accelerator service for every process; no file behind ANV's state tables; the device says GPU family Mac2 (WindowServer is still told Common1); several viewports, layered passes, the LOD clamps of a sampler's binding, stencil feedback, raster order groups, indirect command buffers filled by the processor, an array of samplers as a function's own argument, integers in a vertex buffer read as floats, an array of buffers as `metal::array` in an argument buffer, a barrier in a fragment function; a pipeline state that draws nothing in place of one whose shader cannot be translated, for a listed program; a fix of Mesa's SPIR-V front end (a break out of a selection); `install.sh --desktop --apps` | works, with one browser | **Google Chrome 158 on an Arc A750** (the second physical PC, macOS 26.7.3, as the logged-in user, sandboxed, no switches): `chrome://gpu` has compositing, rasterization, WebGL, WebGL2 and WebGPU hardware accelerated on "ANGLE Metal Renderer: Intel(R) Arc(tm) A750 Graphics (DG2)"; WebGL 1 and 2, WebGPU (a pass and a kernel) and a 2D canvas read back right; the WebGL Aquarium at about 100 frames a second; a video plays; of Khronos's WebGL conformance tests, run in the browser: 1.0.4, 88,757 of 88,895 checks of the folder `conformance`, and the four pages that failed through this driver pass since; 2.0.1, 97,510 of 97,514 of `conformance` and 301,653 of 301,703 of `conformance2`, every page that is not clean failing the same way on an Apple GPU, after three faults the tests found were fixed (one of them Mesa's) ([HANDOFF.md](HANDOFF.md), section 0e). `tools/metal/amt_family.m` (the part `family`): 146 checks on the card, 143 of them the same on Apple's M4 (the other three say that tessellation is not there). The translator's own suite: 2,281 pass, with tests of this project's changes. **The browser's window on the glass**: not seen by a session (what the browser reads back is its own frame); the owner, asked the same night, said it looks right |
| **Every program on the card** (2026-11-30; ArcXe 0.21.0, in a release since 0.21.0): the list's star with lines that take a process off again (`!name`); `install.sh --desktop --apps --all`; the kext serves 512 connections (64 before), keeps half of the video memory the CPU reaches for page tables, counts what it refuses and publishes its clients as they are now (`ArcXeClientsNow`); Mesa fails a device instead of ending the process when a batch cannot grow; the translator makes a pointer that walks a buffer an index or a number of bytes (`native/buffer_cursor.rs`: SwiftUI's paths and gradients) and links a `[[visible]]` function a pipeline names into its caller (SwiftUI's effects); an sRGB texture named for all three usages is made; a fence; a queue's priority | works, for minutes | **One PC, an Arc A750** (macOS 26.7.3, 64 GiB): a login with every program given a device (17 of the session's processes hold one), 38 of macOS's applications started one after another, each up at the end of its turn, no crash report; 40 copies of the test program at once beside that, each with a device and 252 checks passed (22 of 24 were refused before the reserve); Chrome as before. `tools/metal/amt_apps.m` (the part `apps`): 58 checks on the card, the same on Apple's M4. The translator's suite: 2,290 pass. Host tests: 103,133 checks. **The programs' windows**: not seen by the session, and nobody has worked in one ([HANDOFF.md](HANDOFF.md), section 0h) |
| **A program's Vulkan (MoltenVK) on the card** (2026-11-30; the Metal bundle only, in a release since 0.21.1, whose kexts are 0.21.0's): texture buffers (`MTLTextureTypeTextureBuffer`, Vulkan's texel buffers: a buffer view of the Metal buffer's own memory, read in every stage and written by a kernel; class `AXMTexelBuffer`); a fragment function's inputs joined to a vertex function's outputs by name and not by order (`axm_varying_map`, `axm_spv_move_inputs`); `maxThreadgroupMemoryLength` | works, for minutes | **One PC, an Arc A750** (macOS 26.7.3): Minecraft 26.3 with its Vulkan backend (MoltenVK 1.4.2, the Sodium mod's terrain) in one world: before, entities and particles only, then terrain with every block one colour; now the owner says it looks right, and the game's own screenshot and its dump of the block atlas show it. The test program's `apps` (176 checks) and the other parts pass on the card; the varyings test fails on 0.21.0's bundle. Host tests: 103,174 checks. **No other Vulkan program was started**, nothing was measured; an array of texture buffers as one argument and one named by an argument buffer are refused ([HANDOFF.md](HANDOFF.md), section 0i) |
| **WebKit's GPU process on the card** (2026-12-02; ArcXe 0.25.0 and a new Metal bundle, since release 0.25.0): the bundle where that process's sandbox may map it (`install_metal.sh --webkit`: CoreTypes' firmlinked folder, a link in `/Library/GPUBundles`); calls by number through selector 256, which the sandbox's filter of method numbers lets through unreported (interface version 3); Mesa without `/dev/null`, `sysconf`'s page size, `/dev/urandom` and `getegid`; `setOwnerWithIdentity:`; a shader store that writes through a mapping and deletes nothing in a sandbox; `arcxe-metal --sandbox` and `tests/webkit/` | works, with one program's web view | **One PC, an Arc A750** (macOS 26.7.3): `tools/arcxe-webkit.m` in the logged-in user's session, WebKit's own `com.apple.WebKit.GPU`: a 2D canvas, WebGL 1 and 2 (all 4,096 pixels of each triangle), WebGPU (a triangle and a kernel's 1,024 values), 19 checks; no report for the driver's calls left in the sandbox's log; the test program inside WebKit's GPU profile: 2,907 checks. **Safari itself, Mail, pages from the web and the windows: not tried** ([HANDOFF.md](HANDOFF.md), section 0m) |
| Tessellation; an indirect command buffer that a function fills on the card; Metal 3; the rest of Metal | not started | the translator turns a post-tessellation vertex function into a tessellation evaluation stage already; the driver does not make the stages before it |
| Mode setting: the card's display engine driven by this driver (`core/xe_display*.c`, `xe_dp.c`, `xe_edid.c`, `xe_vbt.c`; ArcXe 0.17.0 and 0.18.0): power wells, core display clock, data buffer, the configuration table read from the card's flash, hot-plug pins, the AUX channel, EDID, the port's PLL, DisplayPort link training, transcoder, pipe A, one plane on a framebuffer in video memory, the pipe's scaler; behind `display=1` and `debug.arcxe_display` | **works for one DisplayPort monitor: beside the desktop in a virtual machine, under it on a PC whose firmware lit the card (0.18.0: [HANDOFF.md](HANDOFF.md), section 0d)** | **on an Arc A750 in the VM** (2026-11-29), where no firmware lights the card, at the first attempt of each step: the table read (all four ports with reversed lanes), the monitor found and its three EDID blocks read over AUX; lit at 2560 x 1440 at 60 Hz 0.4 s after the request; then eight more modes in a row, each checked by the pipe's frame counter, its underrun bits and the monitor's own link and stream status: every link rate (1.62, 2.7, 5.4, 8.1 Gbit/s), 1, 2 and 4 lanes, 60 to 250 Hz, 8 and 10 bits, a framebuffer scaled by the pipe. At boot with `display=1 display-mirror=1`: lit 17 s after the start, the console's screen copied to it (2 ms a copy); four minutes with WindowServer compositing on the card: 60.0 frames a second counted, 32 of 32 sampled rows the same in both screens. **The picture itself was not seen by the session that wrote this**: what is known is what the registers and the monitor's DPCD say. On the model: the registers a mode set leaves are compared with those the Linux kernel left on the same card for the same monitor (51 registers), and the model's display engine counts misuse (a port enabled before its PLL locked, a clock changed under a running pipe, a plane armed on unmapped addresses): none. The two parsers of outside data (EDID, the table) took 600,000 mutated inputs under the address sanitizer |
| Hot-plug (`display-hotplug=1`; ArcXe 0.20.0, ArcXeFB 0.7.0, in release 0.20.0): the pins looked at four times a second, a monitor that goes or comes told to macOS, a link trained anew when the monitor says it lost it, the last display never taken from macOS | **works on one PC with two monitors** ([HANDOFF.md](HANDOFF.md), section 0g) | **on an Arc A750 in a PC** (2026-11-30): each monitor unplugged and plugged in, by cable and by sysctl; both at once; a second monitor plugged in after a boot with one; each monitor on the other's port, the framebuffers' lists replaced; one link trained anew. Minutes, not days; monitors of one size only |
| HDMI and a third display (`display-heads=3`; ArcXe 0.23.0, ArcXeFB 0.9.0, since release 0.24.0): DDC over GMBUS, Linux's 44 HDMI PLL settings for the A750's PHY, TMDS up to 340 MHz in HDMI mode (AVI infoframe) or DVI mode, a third head on pipe D with a share of the data buffer and 32 MiB of video memory of its own, a third framebuffer and screen of the display pipe; DisplayPort monitors first | **works on one PC with three monitors** ([HANDOFF.md](HANDOFF.md), section 0k) | **on an Arc A750 in a PC** (2026-12-02): two DisplayPort monitors and an HDMI one at boot, three displays in macOS, not mirrored, frames flipped on each, `check` of every head passed; the owner found the HDMI monitor's picture right (HDMI mode; an earlier HDMI monitor had flickered in DVI mode). The HDMI port's hot-plug pin never rises there, so the port is forced (`display-force-port=3`); HDMI hot-plug, scrambling (above 340 MHz), audio and deep colour: not there |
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

## How it is put together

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

| Path | What |
|---|---|
| `kexts/ArcXe/core/` | The bring-up, ported from Linux `xe` (v6.12, MIT) to plain C. One file per `xe` file it follows. |
| `kexts/ArcXe/os/xe_os.h` | Everything the core asks of the machine: registers, PCI, time, DMA memory, kernel memory for its bookkeeping, windows onto video memory, firmware files, checkpoints, (level 6) reading and writing a process's memory and mapping a buffer into it, (level 7) the card's interrupt: a handler, and a wait that sleeps until it has run, (level 8) a timer, and (level 9) pinning a process's own pages for the card. |
| `kexts/ArcXe/arcxe_uapi.h` | What a process says to the driver: Linux's `xe_drm.h` and `drm.h`, and the three calls that are ArcXe's own. |
| `kexts/ArcXe/os-xnu.cpp`, `ArcXe.cpp` | That interface on XNU, and the IOKit driver around it. |
| `kexts/ArcXe/arcxe_guard.h` | The trace file format, the boot guard and the config file, as plain C. |
| `kexts/ArcXe/arcxe_iomap.h` | The options a view of a buffer in a process is made with, as plain C, for the kext and for the model (0.8.1). |
| `kexts/ArcXe/compat/` | The few Linux type and bit helpers the vendored headers need. |
| `vendor/linux/` | Intel's register, command and GuC interface headers from Linux v6.12, and the headers of the interface to user space (`xe_drm.h`, `drm.h`, `drm_mode.h`), byte for byte (`build/sync_linux_headers.sh`). |
| `kexts/ArcXeFB/` | The framebuffer kext, and its checks as plain C (`arcxefb_geom.h`). |
| `tests/host/` | A register-level model of a DG2 card and the tests that run the core on it. |
| `anv/` | Mesa for ArcXe: the commit it is built from (`MESA_BASE`), the patch to Mesa's own files (`anv-macos.patch`), and `arcxe/`: the connection to the kext and the libdrm functions ANV uses, which the build copies into Mesa's tree. |
| `build/anv_toolchain.sh`, `build/build_anv.sh` | The tools the Mesa build needs, in one directory, and the build of `libvulkan_intel.dylib` from a Mesa clone. |
| `tools/arcxe-vk.c`, `tools/arcxe-vk-shaders/` | A Vulkan program without a loader: device, triangle, compute shader, and what the port changed in Mesa. |
| `tools/arcxe-layer-test.c` | The layer of `anv/arcxe/` by itself on the card, without Mesa. |
| `build/build_deqp.sh` | Khronos's Vulkan conformance tests: fetch them and what they build with, cross-compile `deqp-vk` for x86_64, pack what the machine with the card needs. |
| `tools/arcxe-vk-icd-shim.c` | The one symbol a program written for a Vulkan loader wants (`vkGetInstanceProcAddr`), on top of the driver: how `deqp-vk` loads it without a loader. |
| `tests/cts/` | The subset of the conformance tests that is run (`subset.txt`), the runner that gives each chunk of cases a process and a watchdog (`run_cts.py`), the run of all groups with a bring-up before and a check of the driver after each (`run_subset.sh`), and the tables (`summarize.py`, `mesa_lists.py`). |
| `kexts/ArcXe/arcxe_metal.h` | When the service Metal looks for exists, and what it is, as plain C for the kext and for the model (0.9.0). |
| `metal/` | The Metal driver bundle: `ArcXeMTLDriver.m`, the bundle's own binary, and `arcxe_mtl_gate.h`, which process gets a device (plain C, run by the host tests); `driver/`: the driver, Metal's objects (`AXMDevice.m`, `AXMResources.m`, `AXMLibrary.m`, `AXMCommands.m`, and `AXMArgument.m` for argument buffers) on Vulkan (`axm_vk.c`), the way from a Metal library to SPIR-V (`axm_translate.m`), and five headers of plain C that the host tests run: pixel and vertex formats (`axm_formats.h`), what a SPIR-V module declares and the driver's changes to one (`axm_spirv.h`), the tables between Metal's arguments and Vulkan's (`axm_bind.h`), which ranges of a heap are taken (`axm_heap.h`), the numbers of textures and samplers and the layout of an argument buffer (`axm_argbuf.h`). MIT, this project's. (Corrected 2026-12-04: `driver/` also has `AXMIndirect.m` (indirect command buffers, as far as the processor fills them), `axm_store.m` (the store of translated shaders on disk) and `axm_pipe.c` (the driver's marks for the kext's display pipe), and `shaders/` the driver's own three shaders (the words of an indirect dispatch, and a stencil resolve by the sample the depth resolve chose), which `shaders.sh` compiles into `axm_shaders_spv.h`; the host tests run nine of its plain-C headers, the five above and `axm_mtlb.h` (the container of a Metal library), `axm_surface.h` (a texture on an IOSurface whose own pages are given to the card), `axm_events.h` (events in a command buffer) and `axm_store.h` (when an entry of that store is believed), and `metal/arcxe_mtl_gate_file.h`, which reads the list of processes from its file.) |
| `translator/` | The shader translator: metal2vulkan with NullMoth's changes and C interface, copied from the reference, with this project's changes to it (eight defects fixed, each with a test of its own; `NOTICE` lists them). **LGPL-3.0-or-later** (`translator/LICENSE`); built as a library of its own. |
| `build/build_translator.sh`, `build/build_metal.sh`, `build/build_metal_tests.sh` | The translator's library (fetching Rust's standard library for x86_64 and the lock file's crates into one directory); the bundle, and `arcxe-xlate`; the Metal test program, for the machine with the card and for the Mac it is built on. |
| `package/install_metal.sh` | Puts the bundle into `/Library/GPUBundles` and names the processes that may use it; `--webkit` puts it where WebKit's GPU process may load it, with a link in `/Library/GPUBundles`; `--remove` takes it all away. |
| `tools/arcxe-metal.m`, `tools/metal/` | A Metal program that uses the public interface only: devices, resources, a clear, a triangle, and in `tools/metal/` the parts for the rest of Metal (`amt_bind.m`, `amt_texture.m`, `amt_raster.m`, `amt_compute.m`, `amt_blit.m`, `amt_gaps.m`, `amt_every.m`, `amt_caps.m`, `amt_lost.m`, and `amt_frameworks.m`, which hands the device to Apple's frameworks; `amt.h` and `amt_more.h` are what they share). Each check computes what Metal must give; `--ref` runs the same on a Mac's own device. (Corrected 2026-12-04: `tools/metal/` has eighteen parts, the table of parts in `arcxe-metal.m`, besides the program's own devices, resources, clear and triangle; also `amt_argbuf.m` (argument buffers), `amt_broad.m` (Apple's frameworks asked for what they have), `amt_layer.m` (a `CAMetalLayer` without a window), `amt_compositor.m` (Core Animation's renderer, the compositor's part), `amt_server.m` with `amt_skylight.m` (what WindowServer's compositor asks beyond that renderer) and `amt_pipe.m` (the kext's display pipe), and `family` and `apps` below; `amt_window.m` is `--window`, the only thing the program shows on a screen; `amt_common.m` holds the shared helpers `amt.h` declares; `amt_metallib.h` is the library Apple's compiler made of `amt_metallib.metal`, written by `amt_metallib.sh` and `gen/amt_metallib_gen.m`.) |
| `tools/arcxe-xlate.m` | The driver's way from Metal source to SPIR-V on any Mac, without the card: writes each function's LLVM assembly, SPIR-V and reflection. |
| `tests/browser/` | A browser on the card, driven from another Mac through its debugging interface: `chrome.sh` starts Chrome on the machine with the card over SSH, `cdp.mjs` reads what `chrome://gpu` shows and runs the tests beside it (`webgl.js`, `webgpu.js`, `canvas2d.js`, `video.js`, `control-flow.js`: a loop left by `continue`, `break` and `return`, which Mesa's SPIR-V front end got wrong), `conformance.mjs` runs Khronos's WebGL conformance tests from their own runner page, all of a version or the part an expression names. |
| `tools/metal/amt_family.m` | The part `family` of the test program: what the GPU families above Common1 add (several viewports, layered passes, stencil feedback, raster order groups, indirect command buffers), the LOD clamps of a sampler's binding, and integers read as floats. |
| `tools/metal/amt_apps.m` | The part `apps` of the test program: what programs nobody here wrote asked once every program was given a device (a fragment function that walks a buffer with a pointer, by elements and by bytes; a function with a visible function linked into it; an sRGB texture named for all three usages; a fence; and what a game's Vulkan asked through MoltenVK: texture buffers, a fragment function that takes a part of what the vertex function hands on, a magnified texture sampled with the function's own derivatives). |
| `tests/metal/run_metal.sh`, `tests/metal/run_parts.sh` | That program run repeatedly, by several processes, with processes that exit in the middle (the first: the triangle; the second: the parts, the frameworks, the kernel that never ends alone and beside a process that draws, and all of it once more with a bundle that has Mesa's assertions on), and the driver's memory and the desktop looked at before and after. |
| `tests/metal/run_broad.sh`, `tests/metal/compare_broad.py` | Apple's frameworks asked for what they have, on the card (every built-in Core Image filter, 123 kernels of Metal Performance Shaders, 70 scenes of SceneKit, 42 of SpriteKit), and the card's results against Apple's device's, per framework. |
| `tests/metal/compare.py` | Compares what the program read back on two machines (`--record`), value for value. |
| `tests/host/test_metal2.h`, `tests/host/test_metal3.h`, `tests/host/spirv_probe.h`, `tests/host/spirv_probe2.h` | Host tests of the driver's four plain-C headers, on SPIR-V modules the translator made. (Corrected 2026-12-04: the host tests of the Metal driver are `tests/host/test_metal.h` to `test_metal6.h`, which also read `spirv_probe3.h` and `metallib_probe.h`; they run the nine headers named under `metal/` above and `metal/arcxe_mtl_gate.h` and `arcxe_mtl_gate_file.h`.) |
| `tools/arcxe-soak.sh` | A line a minute about a WindowServer that composites on the card (its process, the console's user, the pipe's counts), read-only, until it is gone or the hours are over. |
| `tools/arcxe-bringup.sh`, `tools/arcxe-regid.m`, `tools/arcxe-kernel.m`, `tools/vm-restart.sh` | One bring-up by hand, waited for, with how it ended; what CoreDisplay asks Metal for a display's accelerator (`MTLCopyDeviceForRegistryID`), asked in any process, and with `--inherited` the creation methods Metal's base class answers in the driver's place; compute pipelines for every kernel of a compiled library, built the ways Core Animation builds its own; and the test VM's restart from the development Mac ([docs/TEST-VM.md](TEST-VM.md)). |
| `licenses/` | Mesa's licence text; the translator's (LGPL-3.0 and the GPL-3.0 it refers to) and the list of the Rust crates it is built with. |
| `package/`, `tools/` | Install, uninstall, firmware fetch, the report tool, `arcxe-client.c`: a process that opens the driver and runs jobs on the card, and `arcxe-anv.h`: the calls Mesa's Vulkan driver makes, in its order, used by that program and by the host tests. |

More in [docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md).

## Build and test

The Command Line Tools are enough; Xcode is not needed. Building works on Apple silicon too (the output is x86_64).

```bash
tests/run.sh
```

```bash
build/build_kexts.sh
```

The first runs the core on the simulated card (99,564 checks; 99,800 when a real `dg2_guc_70.bin` is given as an
argument or is at `tests/host/fw/`). The second writes `out/kexts/ArcXe.kext` and `out/kexts/ArcXeFB.kext`, and next
to each a list of the kernel symbols it imports. (Corrected 2026-12-04: at commit `6dbec70` the first makes 104,282
checks, none failed, from the repository alone; a checkout that also has the card's VBT reading at
`out/readings/modeset-2026-11-29/a750-vbt.bin`, which is not in the repository, makes 104,286, and with the firmware
file six more tests run on Intel's image, whose checks were not counted.)

### Mesa's Vulkan driver

```bash
build/anv_toolchain.sh out/mesa-toolchain fetch
```

```bash
build/anv_toolchain.sh out/mesa-toolchain build
```

```bash
git clone --depth 1 --branch mesa-26.3.0-rc3 https://gitlab.freedesktop.org/mesa/mesa.git out/mesa-src/mesa
```

```bash
build/build_anv.sh out/mesa-src/mesa out/mesa-toolchain out/anv-release
```

The first downloads the build tools (about 1.6 GB, most of it LLVM's own macOS binary, which exists for Apple
silicon only; nothing is installed outside that directory), the second unpacks and builds them (about 9 GB), the
third fetches Mesa (about 560 MB), the fourth writes `out/anv-release/libvulkan_intel.dylib` for x86_64 in about
five minutes. `ANV_DEBUG_BUILD=1` gives a build with assertions. Why each tool is needed and what the patch
changes is in [docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 6.

```bash
clang -arch x86_64 -O2 -Wall -Iout/mesa-src/mesa/include tools/arcxe-vk.c -o out/anv/arcxe-vk
```

Copy `arcxe-vk` and `libvulkan_intel.dylib` into one directory on the machine with the card, bring the driver up
to level 6 or higher, and run it as root:

```bash
sudo out/anv/arcxe-vk -v
```

It finds the card, creates a device, draws a triangle and checks every pixel (`--ppm <file>` writes the
picture), runs a compute shader and checks every value, and tries what the port changed in Mesa: timeouts,
timestamps, mappings, a host pointer. `--frames <n>` and `--loop <n>` repeat it, `--die-mid` exits in the middle,
and `--hang` first hands the card a compute shader that never ends and reports how Mesa takes the lost device.

### The Metal driver

```bash
build/build_translator.sh out/rust out/translator fetch
```

```bash
TRANSLATOR=out/translator/libnvmtl_translate.dylib build/build_metal.sh out/anv-release/libvulkan_intel.dylib
```

```bash
build/build_metal_tests.sh
```

The first builds the shader translator with the Rust compiler that is on the Mac (rustup's; nothing is written
into its directories). With `fetch` it downloads Rust's standard library for x86_64 (28 MB, checked against the
release's manifest) and the 17 crates the translator's lock file names into `out/rust`; without it nothing is
downloaded. The second writes `out/metal/ArcXeMTLDriver.bundle` (46 MB, most of it Mesa), signed ad hoc, and
`out/metal/arcxe-xlate`; given `out/anv-debug/libvulkan_intel.dylib` and another directory (`out/metal-debug`) it
makes a second bundle with Mesa's assertions on, which is never installed: `tests/metal/run_parts.sh` takes it as
its last argument and loads it directly. The third builds the test program twice: `out/metal/arcxe-metal` for the machine with
the card and `out/metal/arcxe-metal-ref` for this Mac, where

```bash
out/metal/arcxe-metal-ref --ref --all --record out/metal/ref.rec
```

runs every part on the Mac's own Metal device and records what it read back (`--only <part>` and `--sub <text>`
choose; `--only family` is what the GPU families above Common1 add, and part of `--all`; `--only apps` is what
programs nobody here wrote asked once every program had a device (176 checks), and part of `--all` too;
`--only frameworks` and `--only broad` hand the device to Apple's frameworks and `--only layer` puts a
`CAMetalLayer` on it without a window: the three are not part of `--all`; the part `lost` is
never run this way: a kernel that never ends would hang that Mac's GPU). On the
machine with the card, with the bundle and the program copied there:

```bash
sudo package/install_metal.sh --allow arcxe-metal
```

```bash
printf 'level=8\nauto=0\nclient-any-user=1\nmetal=1\n' | sudo tee /Library/ArcXe/config
```

```bash
sudo sysctl debug.arcxe_run=1
```

```bash
sudo sysctl debug.arcxe_metal=60
```

```bash
out/metal/arcxe-metal -v
```

The first puts the bundle into `/Library/GPUBundles` and the program's name into `/Library/ArcXe/metal-allow`
(`--remove` takes both away again). The next two bring the driver up with the service allowed, the fourth
publishes the service for 60 seconds, and the last runs the program as an ordinary user. A process needs the
service only at the moment it first asks Metal for a device; a device it has got goes on working when the service
is gone. `out/metal/arcxe-metal --all --unannounced -v` runs every part. `tests/metal/run_metal.sh
out/metal/arcxe-metal <arcxe-client> <arcxe-vk>` does the bring-up and runs the first parts in every way of the
table above; `tests/metal/run_parts.sh out/metal/arcxe-metal <arcxe-client> <arcxe-vk> [record file] [seconds]
[debug bundle]` does the same for the others, for the frameworks and for the layer, and writes three records
(`<record file>`, `<record file>.frameworks` and `<record file>.layer`), and

```bash
tests/metal/compare.py out/metal/ref.rec out/metal/card.rec
```

compares the card's record with the Mac's (`--known <text>` would name the results of a limit that is written
down, to be listed without failing the comparison; there is none at present). Apple's frameworks asked for what
they have are a part of their own, `broad`, with a script and a comparison of their own:

```bash
tests/metal/run_broad.sh out/metal/arcxe-metal <arcxe-client> out/metal/card-broad.rec
```

on the machine with the card (a group at a time: `ci`, `mps`, `scenekit`, `spritekit`; about a minute), the same
groups on this Mac with `out/metal/arcxe-metal-ref --ref --only broad --sub <group> --record
out/metal/ref-broad.rec.<group>`, and

```bash
tests/metal/compare_broad.py out/metal/ref-broad.rec out/metal/card-broad.rec --known spritekit.shape.smoothed_edges
```

prints per framework how many cases both machines ran, how many agree, and each that does not (`--software
<reference> <card>` adds the records of Core Image's software renderer, made with `AMT_BROAD_SOFTWARE=1` on each
machine, as a second witness for Core Image). `ARCXE_METAL_TRACE=1` in a program's environment makes the driver
write a line for every pass, draw, dispatch, copy, texture and sampler the program makes, and for every pipeline
state (its functions, how long it took, on which thread).

**The compositor's part** (Core Animation's renderer on a texture of the device, a desktop's layer trees at
2560 x 1440, no window) is the part `compositor`, with a script and a comparison of its own:

```bash
tests/metal/run_compositor.sh out/metal/arcxe-metal <arcxe-client> out/metal/card-comp.rec
```

on the machine with the card (a minute; `AMT_COMPOSITOR_SETTLE=25` in the environment waits for Core Animation's
shaders before the frames are timed, `AMT_COMPOSITOR_PNG=<dir>` writes each case's picture as a PNG; on the card
each case's tree is drawn once before and the frames are compared only once Core Animation has made its
pipelines, `AMT_COMPOSITOR_SCOUT=0` and `AMT_COMPOSITOR_SETTLE_FRAMES=0` leave that out; the script runs the part
a second time in a store of its own that holds what one small case put there, the state stage 19's regression
met), on this
Mac `out/metal/arcxe-metal-ref --ref --only compositor --record out/metal/ref-comp.rec`, and

```bash
tests/metal/compare_compositor.py out/metal/ref-comp.rec out/metal/card-comp.rec --known video709
```

prints per case whether the two pictures are equal, within the case's tolerance or apart, and where (the
records are 365 MB each). `out/metal/arcxe-xlate <libnvmtl_translate.dylib> <library.metallib> -` puts every
function of a compiled library (a framework's own, for one) through the driver's shader path and says for each
whether it has SPIR-V; it needs no device.

**What a compositor asks beyond the renderer** is the part `server` (the queues, events, also between two
processes, the headless switch, the store of shaders, and SkyLight's and CoreDisplay's own pipelines, built from
the libraries where they lie on the machine; nothing of them is copied):

```bash
tests/metal/run_server.sh out/metal/arcxe-metal <arcxe-client> out/metal/card-server.rec
```

on the machine with the card (four minutes, most of it Mesa compiling SkyLight's shadow shaders; it also
reads the gate's own log lines afterwards and fails if any process but the test program was given a device), on
this Mac `out/metal/arcxe-metal-ref --ref --only server --record out/metal/ref-server.rec`, and
`tests/metal/compare.py out/metal/ref-server.rec out/metal/card-server.rec` compares the two. The driver keeps
translated shaders in `~/Library/Caches/ArcXe/shaders` (`ARCXE_METAL_SHADER_STORE=<directory>` puts them
elsewhere, `=0` keeps none; a process of root's keeps none), copies a surface to the card only when its seed has
moved (`ARCXE_METAL_SURFACE_SEED=0`: every time), and with `ARCXE_METAL_TIMES=1` reads the clock around its
draws for the `cost` lines of the part `compositor`.

**A window.** `out/metal/arcxe-metal --window` is the one way of the test program that shows something: a window
of its own with the scene drawn by the device, which closes itself after `--seconds` (20). It has to run inside
a login session; from SSH that is

```bash
tests/metal/run_window.sh out/metal/arcxe-metal <arcxe-client> out/metal/window.out [plain|timer|kill] [window options]
```

run as the user who is logged in at the console (it refuses otherwise). It brings the driver up, publishes the
service until the program has its device, starts the program in the console session (`launchctl asuser`),
watches WindowServer's process ID, the desktop's processes, the reports folders and the driver's memory, and
kills the program and takes the service away at once if WindowServer's process ID changes. The options:
`--view layer|mtkview|skview|scnview`, `--seconds n`, `--size WxH`, `--script resize,move,cover,minimize`,
`--fbonly`, `--capture file.png` (a picture of the program's own window, only if the process already has the
permission to record the screen; it never asks for it). **It puts a window on the screen of whoever sits at that
machine: ask them first.**

**What publishing the service does to the machine.** Every process that uses Metal, WindowServer included, is
told and tries to load the bundle. A process gets a device only if its name is on the list or it has
`ARCXE_METAL=1` in its environment, and WindowServer never. Whether macOS loads the bundle into WindowServer at
all depends on the machine's security settings, which are its owner's: on the A750 machine it did not until its
owner changed the boot arguments, and does since, and either way WindowServer went on as before. That is one
machine: publish it for a short time first and watch.

```bash
tests/metal/publish_desktop.sh 5 <arcxe-client>
```

publishes the service for five seconds (or for as long as a command given after it runs), looks at
WindowServer, Dock, Finder, loginwindow, SystemUIServer and ControlCenter four times a second, takes the service
away at once if one of them changes, and then prints which processes loaded the bundle and what each was told
(the gate writes one line to the system log for each), the kernel's and WindowServer's lines of the time, and
any new report. `out/metal/arcxe-gate-probe <bundle>` asks the bundle what Metal's loader asks it, with no
service at all; `DYLD_INSERT_LIBRARIES=out/metal/libarcxe-gate-probe.dylib ARCXE_GATE_PROBE=<bundle> <program>`
does the same inside another program. `sudo sysctl debug.arcxe_metal=0` takes the service away at once, the
timer takes it away by itself, and after a reboot it is not there.

**The display pipe** (0.10.0; nothing of it reaches the screen or WindowServer). On the machine with the card,
as the user who owns the checkout:

```bash
tests/metal/run_pipe.sh out/metal/arcxe-metal <arcxe-client> off
```

```bash
tests/metal/run_pipe.sh out/metal/arcxe-metal <arcxe-client> agdc 20
```

```bash
tests/metal/run_pipe.sh out/metal/arcxe-metal <arcxe-client> pipe
```

`off` shows that without `pipe=1` nothing of the pipe can be made. `agdc` makes the AGDC object alone for twenty
seconds, prints what is in the registry, what the kernel's GPU wrangler made of it and what the object was
asked, and takes it away. `pipe` makes the object and publishes the accelerator service, and runs the test
program as root in the presentation code's part (`arcxe-metal --only pipe`: the map's questions, a frame the
card drew presented as a transaction and compared by pixel, rectangles and everything the pipe refuses, selector
9, a transaction while the card is busy, many, two clients, a client killed in the middle, a surface freed
before its transaction ends). Each looks at the desktop's processes four times a second and takes everything
away at the first change, and puts the config back at its end. **Each puts something new into the registry of a
running desktop: on a machine where that has not been done, do the first of each with somebody at the screen.**

### A browser

What a browser's GPU process does on the card is checked from this Mac, through the browser's own debugging
interface (`tests/browser/`; Node 22, no packages). The machine with the card needs the bundle installed, the
list and `client-any-user=1` (`sudo package/install.sh --desktop --apps`), somebody logged in at its console,
and passwordless `sudo` for the SSH user.

```bash
tests/browser/chrome.sh user@machine user
```

```bash
ssh -f -N -L 9333:127.0.0.1:9333 user@machine
```

```bash
node tests/browser/cdp.mjs gpu
```

The first starts Google Chrome there in the logged-in user's session with a profile of its own in `/tmp` (as
that user and sandboxed, which is what a person's own Chrome is; `root` and `root-nosandbox` are for finding
out which of the kext's admission, the sandbox and the driver refuses something), the third prints what
`chrome://gpu` shows: the renderer (`ANGLE (Intel, ANGLE Metal Renderer: Intel(R) Arc(tm) A750 Graphics (DG2)
...)`), `displayType` `ANGLE_METAL`, and each feature's state. Then, each an expression that draws, reads back
and says what it read:

```bash
node tests/browser/cdp.mjs eval about:blank "$(cat tests/browser/webgl.js)"
```

```bash
node tests/browser/cdp.mjs eval https://example.com/ "$(cat tests/browser/webgpu.js)"
```

```bash
node tests/browser/cdp.mjs eval about:blank "$(cat tests/browser/canvas2d.js)"
```

```bash
node tests/browser/cdp.mjs eval about:blank "$(cat tests/browser/control-flow.js)"
```

```bash
node tests/browser/conformance.mjs 1.0.4 60 out/webgl-1.0.4.json
```

```bash
node tests/browser/conformance.mjs 2.0.1 90 out/webgl-2-only.json conformance2
```

The last two run Khronos's WebGL conformance tests from their own runner page and print the runner's totals as
they grow: version 1.0.4 whole, and of 2.0.1 the folder that only WebGL 2 has (2.0.1 without a fourth argument
runs WebGL 1's tests again, then dEQP's, which take hours, and that folder last). Two of WebGL 2's pages make
ANGLE say something that Chrome answers with a crash report of its own making, which on the PC ends the GPU
process, with or without this driver (HOW-IT-WORKS.md, "What was not the driver's"); after the second time the
browser switches WebGL off for the page and every later test fails. So for that run the browser is started
with Chrome's switch against it:

```bash
tests/browser/chrome.sh user@machine user 12 -- --disable-dump-without-crashing-on-angle-portability-messages
```

What the driver could not do for the browser is in the system log of that machine
(`log show --last 10m --predicate 'eventMessage CONTAINS "ArcXeMTL"'`); the browser's sandbox logs what it
denies only when the browser is started with `--enable-sandbox-logging` (`chrome.sh ... -- --enable-sandbox-logging`),
and `ARCXE_METAL_VK_ERRORS=1` in the browser's environment makes the driver log Mesa's own words for an error.
Two more switches of the driver's are for telling causes apart: `ARCXE_METAL_LENIENT=0` gives a listed program
nil and an error for a pipeline state the driver cannot make, as the test program gets, instead of a state that
draws nothing (a browser then loses its context, which is how such a shader is found); and
`ARCXE_METAL_FAMILY=common1` makes the device say the GPU family it said before, with which ANGLE does not start.
`out/metal/arcxe-xlate <translator> <file.metal> <dir>` translates a shader on this Mac without the card; the
Metal source ANGLE makes of a GLSL shader is what WebGL's `WEBGL_debug_shaders` extension returns. What ANGLE
hands the driver, already compiled, is what the driver's dump writes (`chrome.sh user@machine root-nosandbox 12
ARCXE_METAL_DUMP=/tmp/dump`: the browser's functions are all called `main0`, so a function the translator
refused is also kept as `main0.refused-<n>.ll`), and what Mesa makes of the translator's SPIR-V is printed by
Mesa's own `spirv2nir`, which `ninja -C <anv out dir>/mesa/build src/compiler/spirv/spirv2nir` builds in the
driver's build tree (`MESA_SPIRV_DEBUG=structured` for how it read the control flow).

### WebKit

WebKit's GPU process is checked on the machine with the card itself, as the logged-in user (`tests/webkit/`;
it needs no checkout there: copy the scripts, `out/metal/arcxe-webkit` and `out/metal/arcxe-metal` from
`build/build_metal_tests.sh`, and `tests/browser/webgl.js`, `webgpu.js` and `canvas2d.js` into one folder). The
bundle has to be installed with `--webkit` (`sudo package/install_metal.sh --bundle <bundle> --webkit`), with
the list giving `com.apple.WebKit.GPU` a device and `client-any-user=1`, and the SSH user needs passwordless
`sudo` (`launchctl asuser` and the system log).

```bash
./webkit.sh ./arcxe-webkit canvas2d.js webgl.js webgpu.js
```

runs the three pages in a web view of a program of its own (`--show` puts its window on the screen) and judges
what each read back, then prints what the driver and the sandbox said of WebKit's GPU process meanwhile (counted
lines) and names any crash report of it. To find what WebKit's profile refuses the driver without WebKit, the test
program can run inside that profile:

```bash
./gpu-sandbox.sh ./arcxe-metal --all
```

takes the system's own profile for the GPU process, adds the `write` call for the program's output, applies it
in the program (`arcxe-metal --sandbox`) and prints the sandbox's lines about it; `--report-calls` lets every
system call and Mach trap through and reports those the profile does not list, where a refused one would hang
the program; `--filter` turns on the message filter as WebKit does, for which the script signs a copy of the
program ad hoc with the entitlement WebKit's process has (accepted only where AMFI does not check entitlements).
On a machine whose list has the star, run the test program with `ARCXE_METAL_LENIENT=0`:
otherwise it is a listed program and gets the driver's lenient pipeline states, which one check of `family`
counts as a fault.

### The conformance tests

```bash
build/build_deqp.sh out/mesa-toolchain out/deqp fetch
```

```bash
build/build_deqp.sh out/mesa-toolchain out/deqp build
```

```bash
build/build_deqp.sh out/mesa-toolchain out/deqp pack
```

The first downloads Khronos's VK-GL-CTS at `vulkan-cts-1.4.6.2` and what it builds with, each at the commit or
with the checksum the suite's own fetch script names (about 85 MB, 1.8 GB on disk, nothing outside `out/deqp`);
the second cross-compiles `deqp-vk` for x86_64 in about seven minutes; the third collects `deqp-vk`, its data,
the case lists of the subset and the scripts into `out/deqp/pack` (110 MB). Copy that directory to the machine
with the card, put `libvulkan_intel.dylib` into it, and there, with passwordless `sudo` for the bring-ups:

```bash
tests/cts/run_subset.sh out/deqp/pack out/deqp/results
```

```bash
python3 tests/cts/summarize.py out/deqp/results --fails out/deqp/results/fails.tsv
```

The first brings the driver up before each of the 21 groups (`level=8 auto=0 client-any-user=1`), runs the
group's cases as the calling user, 500 per `deqp-vk` process under a watchdog, and notes after each group how
much memory the driver has in use and whether `arcxe-client` still passes; group names after the two directories
run only those. It takes about an hour and a half on an A750 (`CTS_JOBS=4` runs four processes at once). The
second prints the table and writes the cases that did not pass. When the first ends, it puts the settings that
were in `/Library/ArcXe/config` back and brings the driver up with them.

## Install (on the machine with the card)

Requirements: macOS 26 or 15 booted by OpenCore, and in the BIOS Above 4G Decoding on and CSM off. **BAR 2 of the
card (video memory) must be smaller than 4 GiB when macOS starts**: with Resizable BAR on, a firmware gives an
A750 an 8 GiB BAR, which macOS's PCI configurator cannot place (the driver then says "BAR 2 (video memory) is not
assigned"). Everything here was run with 256 MiB: Resizable BAR off in the BIOS, or OpenCore's
`ResizeAppleGpuBars` = 0 on a PC; in a virtual machine the hypervisor hides the capability from the guest and the
size is set on the host before the VM starts ([docs/TEST-VM.md](TEST-VM.md)).

OpenCore settings (the test machine needed no change):

| Setting | Value | Why |
|---|---|---|
| `csr-active-config` | kext signing and filesystem protection off (`<03080000>` works, as does the reference's `<430A0000>`) | the kexts are not Apple-signed; `/Library/Extensions` must be writable to install |
| `Misc > Security > SecureBootModel` | `Disabled` | Apple Secure Boot refuses kexts Apple did not sign |
| `Kernel > Quirks > DisableIoMapper` | `true` | levels 2 and up give the card physical addresses of host pages (as the reference driver does) |
| WhateverGreen | no `-wegnoegpu` and no `disable-gpu` property for the card | they hide the card |

Copy the repository (with `out/kexts` built) to that machine, then:

```bash
sudo package/install.sh --dry
```

```bash
sudo package/install.sh
```

`tools/arcxe-bringup.sh level=8 auto=0` (any settings) writes the config, asks for one bring-up, waits for its
end and prints how it ended.

`--dry` runs every check, including a test build of the kernel collection with the new kext, and changes nothing;
it is what caught a kernel symbol macOS 26 does not export before anything was installed. The real run backs up what
it replaces, installs `ArcXe.kext` and the GuC firmware (fetched from kernel.org's linux-firmware; `--firmware
<file>` uses one you have, `--no-firmware` skips it), rebuilds the Auxiliary Kernel Collection and verifies it before
swapping it in. Then restart. `ArcXeFB.kext` is installed only with `--with-fb`.

## Running it

The driver takes its settings from `/Library/ArcXe/config` (lines of `key=number`, root-owned), which can be changed
at any time without touching OpenCore, and it can be run again on the running system:

```bash
printf 'level=2\nauto=0\n' | sudo tee /Library/ArcXe/config
```

```bash
sudo sysctl debug.arcxe_run=1
```

```bash
tools/arcxe-report.sh
```

| Setting | Effect |
|---|---|
| `level=1` (default) | Identify the card, wait for its power controller and memory training, read the memory layout, the global GTT and the firmware's display state. Writes only the GT wake request and the power controller's status mailbox |
| `level=2` | Also map host memory in the global GTT, program WOPCM, load the GuC firmware and ask it for its hwconfig table. Needs the firmware file |
| `level=3` | Also program register steering and PAT, reload the GuC with the full ADS, open its buffer-based message channel, set up the render engine, build one context (page tables in video memory, everything else in host memory) and have the GPU execute a self-test batch that stores a value into a host page. The context is taken back from the GuC afterwards |
| `level=4` | Also manage video memory: create buffers in it (two of them beyond what BAR 2 reaches), check that BAR 2 reads back what is written, build an address space that maps them with 4 KiB, 64 KiB and 2 MiB entries, run a batch from video memory that writes and reads every buffer, check that unmapped addresses read as zero, and replace a mapping while a batch is waiting on the engine. Everything is freed afterwards |
| `level=5` | Also set up the copy engine, register two contexts at once (one per engine) and run a batch in each, make the copy engine's own context (its address space and batch pool in video memory within BAR 2's reach), and with it: clear a buffer the render engine wrote into, copy system memory to video memory and back, and create a buffer for a process where that data was, which must read as zero. The test's buffers are freed afterwards; the copy engine's context stays until the next run |
| `level=6` | Also record the default context image of the render and of the copy engine (two contexts take turns on each engine), hand the images to the GuC, and try the client interface from inside the driver: two clients, buffers, mappings, contexts, jobs and sync objects through the same calls a process makes; the second client must find neither the first one's memory nor the register its context loaded. If all of that passes the device stays up and processes can open it |
| `level=7` | Also take the card's interrupt: mask every interrupt source of the GT, register the card's MSI with macOS, enable the master and watch that nothing arrives; unmask the GuC's interrupt and have it end a wait for a message; unmask the render and copy engines' user interrupts and have each end the wait for a job; then a client inside the driver whose waits sleep until the interrupt. If all of that passes the device serves processes, and every wait for the GuC or for a job sleeps instead of polling |
| `level=8` | Also set up the register state a 3D job relies on, in seven stages: wake every power well and write the GT's workarounds and tunings, reading each back; read back the engines' workarounds; empty the two engines' whitelist slots, write the lists into them and have a client's batches store listed registers before and after; record the default context images again from a workaround batch and look for the context workarounds in the image, in a new context after another has changed them, and in a client's context; program the MOCS table; start the GuC's frequency control and read the frequency idle and under load; install a timer and have it take away a client's job that never ends, then read the engine's workarounds, its whitelist slots and the MOCS table once more after the engine reset that costs. Then serve processes |
| `level=0` | The driver loads and does nothing |
| `auto=0` | Do not run at boot; wait for `sysctl debug.arcxe_run=1` |
| `boot-settle-ms=<n>` | How long a run at boot waits before its first access to the card (default 20000) |
| `boot-heartbeat-s=<n>` | Diagnostics (0.14.1): from the start at boot until n s of uptime (at most 600), also on a boot where the driver then stays off, a trace line about the link above the card when it changes and every 5 s, read from the processor's PCIe port only, nothing of the card. Default 0, off |
| `busmaster=1` | Enable bus mastering before the first register access, as Linux always does |
| `skip-pcode=1`, `settle-ms=<n>`, `fw-timeout-ms=<n>` | Experiments, described at `struct xe_options` in `kexts/ArcXe/core/xe_core.h`: do not ask the power controller for its status; pause n ms before the first GT wake request; how long to wait for a force wake acknowledge (default: Linux's 50 ms) |
| `watch-ms=<n>`, `watch-step-ms=<n>`, `watch-mmio=1` | Before the run, sample the PCI configuration space of the card and of its bridges every `watch-step-ms` (default 50) for n ms and log every change; with `watch-mmio=1` one register of the card is read too. Nothing is written |
| `boot-aer=1`, `boot-aer=2` | Diagnostics: at boot, a trace line for each device from the root port down to the card with its PCIe AER status (sticky: what went wrong before the last warm reset); `2` also clears it. Nothing of the card is read if the root port reports an error in this boot. Default 0, off |
| `stop-after=<n>` | Stop cleanly after stage number n (the stages are numbered in [docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md)); levels 3 to 5 can be walked one stage at a time this way |
| `ggtt-batch=1` | Level 3: run the batch from the global GTT in a context without page tables, the way Linux runs its own first jobs. Tells a page-table problem from a submission problem |
| `simple-ring=1` | Level 3: put only two plain stores around the batch in the context's ring, without the render pipeline's flushes |
| `only-rcs=1`, `skip-reg-sr=1`, `no-slpc=1`, `skip-ct-probe=1`, `no-engine-check=1`, `keep-context=1`, `batch-timeout-ms=<n>`, `guc-log-level=<n>` | Level 3 experiments, described at `struct xe_options` in `kexts/ArcXe/core/xe_core.h` |
| `mem-big-mb=<n>` | Level 4: also map a buffer of n MiB of video memory and have the GPU write and read its first and last page. From 1024 up it is mapped with 1 GiB entries |
| `mem-no-inval=1` | Level 4, a control: change mappings without asking the GuC to invalidate. The last stage must then fail, reporting a stale translation |
| `mem-no-scratch=1`, `mem-ro-batch=1`, `mem-keep=1` | Level 4 experiments: an address space that faults on unmapped addresses instead of ignoring them; the batch mapped read-only; the test's buffers, address space and context left in place until the next run |
| `mig-size-kb=<n>` | Level 5: size of the test's buffers in KiB (default 10304: the copy engine moves at most 8 MiB per job, so three jobs per operation). System memory of twice that size is wired for the copy test |
| `mig-no-clear=1` | Level 5, a control: a buffer for a process is handed out without being cleared. The last stage must then fail, finding the previous buffer's data |
| `mig-no-ccs=1`, `mig-no-identity=1`, `mig-no-lrc-regs=1` | Level 5 experiments: leave the compression metadata alone (no `XY_CTRL_SURF_COPY_BLT`); reach video memory through page-table entries the copy engine writes itself instead of through its map of all video memory; do not load the copy engine's context register (`BLIT_CCTL`) |
| `clients=0` | Level 6: run the driver's own client test but let no process open the device |
| `client-any-user=1` | Level 6: let any user's processes open the device. Without it only an administrator's (root's) can: a process that has the device open can run its own commands on the card and wire system memory |
| `client-empty-lrc=1` | Level 6, a control: contexts start from the empty image, not the recorded default. The isolation stage must then fail: the second client's new context reads the register the first one's loaded (it does, on the model and on the A750) |
| `client-no-fw=1`, `client-job-timeout-ms=<n>`, `client-sysmem-mb=<n>` | Level 6: do not keep the GT awake while clients have contexts (Linux does not); how long a client's job may run before its context is taken away (default 5000); how much system memory all clients' buffers may hold together (default 1024) |
| `irq=0` | Level 7: take no interrupt. The run ends after level 6's stages and every wait polls, as at level 6: the path that was proven first |
| `irq-no-guc=1`, `irq-no-engine=1` | Level 7, controls: leave the GuC's, or the engines', interrupt masked. Stage `irq-guc`, or `irq-engine`, must then fail: what it waited for happened and no interrupt came |
| `wa-no-gt=1`, `wa-no-whitelist=1`, `wa-no-lrc=1`, `no-mocs=1`, `pc-no-start=1`, `no-job-timer=1` | Level 8, controls: leave out what the stage is about (`skip-reg-sr=1` is the control of the engine stage). The stage must then fail. A register keeps what an earlier run wrote, so the controls of stages 39, 40, 42 and 43 mean something only before their stage has passed for the first time since the card was powered up |
| `no-slpc=1` | Level 8: leave the GuC's frequency control off. The GuC is not told of it, stage `guc-pc` passes over it, and the GT stays at the frequency the firmware load asked for |
| `pc-gucrc=1` | Level 8: also hand RC6 to the GuC, as Linux does. Off by default: RC6 is left as the firmware set it up. When RC6 is taken back from the GuC (at the next bring-up, or when the driver stops), `RC_CONTROL` and `RC_STATE` are written back to what they held before the GuC was given it; Linux writes both to zero, which on an A750, whose firmware leaves `RC_STATE` at `0x40000`, would leave RC6 in a state this driver never set up. Run on an A750 with 0.8.0: both registers came back, the GT sleeps as before, and one more register (RC idle hysteresis) stays as the GuC set it |
| `guc-regset-linux=1` | Level 8, an experiment: give the GuC the list of registers Linux `xe` v6.12 gives it (no whitelist slots, no MOCS registers, no steering). On an A750 stage `job-timer` then fails: its engine reset costs five workarounds and the twelve slots |
| `st-go-on=1` | Level 8: a stage that fails does not end the run. The stages after it are tried as well, each failure is logged, and the run ends as failed at the first one and serves nobody. For finding out in one run what a card makes of every stage |
| `pc-wait-ms=<n>` | Level 8: how long the GuC's frequency control is given to report itself running (default: Linux's 5 ms; an A750 takes 0.5 to 0.75 ms) |
| `metal=1` | Allow the service Metal looks for (0.9.0). It is still not published: that takes a bring-up asked for by hand that ended serving, and then `sudo sysctl debug.arcxe_metal=<seconds>` (up to 3600), which publishes it for that long; `=0` takes it away, and reading the sysctl gives the seconds left. Every bring-up and the driver's stop take it away, and a run at boot never allows it. While it is published, Metal in every process finds `ArcXeMTLDriver.bundle` ([Metal](#the-metal-driver)) |
| `pipe=1` | Allow the display pipe (0.10.0; [docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 9). Nothing is there by it alone. After a bring-up asked for by hand that ended serving: `sudo sysctl debug.arcxe_agdc=<seconds>` (up to 3600) makes the AGDC object for that long, `=0` takes it away, reading gives the seconds left; and while the accelerator service is published (`metal=1`, `debug.arcxe_metal`) it answers `IOServiceOpen` type 4, the pipe's client, to root's processes. Every bring-up and the driver's stop take all of it away, and a run at boot never allows it. WindowServer cannot open either: the object lets no task in, and the client is root's. `ioreg -r -c ArcXe` shows it under `ArcXePipe` |
| `desktop=1` | 0.16.0: at every boot whose bring-up runs to the end (level 8, `auto=1`, the boot guard open), the session for WindowServer: the accelerator service from the start of the boot, a Metal device for the first WindowServer of the boot, and the display pipe on the framebuffer ArcXeFB published. The setting stays in the file (the three `...-at-boot=1` marks give the same to one boot and are removed). Its brake: after two sessions in a row whose WindowServer ended within 20 s of taking the device, no session is offered until `/Library/ArcXe/desktop-guard` is removed (`install.sh` does). `package/install.sh --desktop` writes it with `level=8 auto=1 boot-settle-ms=2000` |
| `metal-at-boot=1`, `windowserver-at-boot=1`, `pipe-at-boot=1` | The one-shot boot experiment: removed from the file before anything is published, then one session for this boot, bound to one WindowServer (`kexts/ArcXe/arcxe_boot.h`): the service at boot, its Metal grant, and the display pipe with its AGDC object made before IOPresentment's map. Only if this boot's bring-up will run (`auto=1`, the boot guard open) |
| `boot-rehearsal=1` | With `metal=1` and `pipe=1`, after a bring-up by hand: the same session at once, bound to the test program `arcxe-rehearse` instead of WindowServer (`tests/metal/run_lifecycle.sh`) |
| `display=1` | Mode setting (`kexts/ArcXe/core/xe_display.h`): after a bring-up that got as far as level 4, bring the card's display engine up, look for a monitor (DisplayPort, and HDMI on a port the configuration table calls HDMI only) and light it at its preferred mode with a test picture. Only on a card no firmware lit: a pipe a firmware left running is the framebuffer driver's picture, taken over only with `display-takeover=1`. `sudo sysctl debug.arcxe_display=<words>` does the same by hand after such a bring-up (the words are listed at the top of `kexts/ArcXe/ArcXe.cpp`) |
| `display-width=<n>`, `display-height=<n>`, `display-hz=<n>`, `display-bpc=10`, `display-port=<n>` | The mode `display=1` lights instead of the preferred one, and the port (1 to 5: A, B, C, D, TC1) |
| `display-mirror=1` | With `display=1`, where the boot console is on another display adapter (a virtual machine): no test picture; the framebuffer has the console's size and the console's screen is copied to it, sixty times a second at most and only when it changed |
| `display-takeover=1` | With `display=1`, on a card a firmware lit and whose picture ArcXeFB adopted (a PC): the firmware's pipe is switched off and the monitor lit again by this driver at the desktop's size, with the framebuffer in the memory the firmware's was in; the screen is dark for the length of a mode set |
| `display-modes=1` | With that: ArcXeFB offers macOS the monitor's modes and its EDID instead of the one mode it adopted, and a mode chosen in System Settings is set by this driver |
| `display-heads=2`, `display-heads=3` | With `display=1`, `display-takeover=1` and `display-modes=1`: ArcXeFB is asked early at boot for a second (and third) framebuffer, offline until this driver has lit a monitor on its second head (pipe C) or third (pipe D). Each head takes the first monitor in port order that no other head has, DisplayPort before HDMI. Default 1 |
| `display-force-port=<n>` | That port's hot-plug pin (1 to 5: A, B, C, D, TC1) is taken as up whatever it says, so that a monitor whose pin never comes up is read and lit (Linux's `video=<connector>:e`) |
| `display-hotplug=1` | With `display-modes=1`: once ArcXeFB has the monitor's modes, the hot-plug pins are looked at four times a second (`kexts/ArcXe/arcxe_hotplug.h`). A monitor unplugged: its head goes dark and macOS is told the display is disconnected, except for the last display macOS has, which is never taken away. A monitor plugged in on a port no head shows: a head that shows nothing lights it and macOS is told a display is connected. No display interrupt is taken |
| `display-flip=1` | With `display-takeover=1` and `desktop=1`: a frame the desktop's compositor drew on the card is shown where it was drawn (the head's plane is pointed at it instead of the frame being copied), and the pointer is on the card's cursor plane. A head this driver did not light, or a surface that is not the screen's size, is copied as before |
| boot-arg `-arcxeoff` | The kexts do not attach to the card at all |
| boot-arg `arcxefb=1` | `ArcXeFB.kext` (installed with `--with-fb`) takes the display the firmware lit on the card; with WhateverGreen loaded it also needs `gfxrst=4` |
| boot-arg `arcxefb=2` | The same, and a boot console that lies on another display adapter is taken too (0.3.0: the card in a virtual machine, the console on the emulated adapter), with that adapter held so that Apple's firmware framebuffer does not also drive it |
| boot-arg `arcxe=<n>` | The level, when the config file does not give one |

(Corrected 2026-12-04: the rows from `busmaster=1` to `boot-aer=1`, `boot-aer=2` and from the three `...-at-boot=1`
marks to `display-flip=1` were not in this table; the kext reads each of them, and `kexts/ArcXe/ArcXe.cpp`, lines
23-138, describes every key of the config file.)

The report shows the stage reached, everything read from the card, the driver's log, and the trace.
`ArcXeStage = "guc-hwconfig"` after a level 2 run means the GuC is running authenticated firmware and wrote into
host memory through the global GTT: the card is alive under macOS. `ArcXeStage = "first-batch"` after a level 3 run
(with `ArcXeBatch` showing the value stored and found) means the render engine executed commands this driver gave
it, through page tables this driver built. `ArcXeStage = "memory-rebind"` after a level 4 run (with `ArcXeMemory`
showing the values checked and none wrong) means the GPU read and wrote video memory through every kind of mapping
and followed a mapping that changed under it. `ArcXeStage = "migrate-fresh"` after a level 5 run (with
`ArcXeMigrate` showing what the copy engine cleared and copied, and no value wrong) means two engines ran contexts
side by side, the copy engine cleared and copied memory the CPU cannot reach, and a new buffer for a process came
back as zeroes. `ArcXeStage = "client-close"` after a level 6 run (with `ArcXeClients` showing the test's results and
`ArcXeServing = Yes`) means contexts start from recorded images, two clients ran jobs through the calls and were
kept apart, and the device is open to processes. While it is, `sysctl debug.arcxe_run=1` is refused as long as a
process has the device open. `ArcXeStage = "irq-client"` after a level 7 run means the card's interrupt is taken
and proven: `ArcXeInterrupts` shows how many arrived from the GuC and from each engine, how many sleeps an
interrupt ended and how many the clock, and `FoundPendingByClock` and `FoundUnannouncedByClock`, which count lost
interrupts and must be 0. `ArcXeStage = "job-timer"` after a level 8 run means the card is set up as Linux sets
it up before its first job, and that a job which never ends no longer needs somebody to wait for it:
`ArcXeStepping` says which stepping the tables were matched against, and `ArcXeRegisterState` what each stage
wrote, read back and found (registers per list, whitelist slots, context registers in the image and in a
client's context, state instructions, MOCS registers, the frequencies, the timer's counts, what was still in
place after the engine reset, and the three `GTRegistersUnset...` counts: what the card had not kept).

### From a process (levels 6 to 9)

```bash
clang -O2 -Wall -Ikexts/ArcXe -Ivendor/linux/include/uapi/drm tools/arcxe-client.c -framework IOKit -framework CoreFoundation -o out/arcxe-client
```

```bash
sudo out/arcxe-client
```

`arcxe-client` opens the driver the way a Mesa port would, asks every device query, makes buffers, maps them into
itself (one of them twice, giving one view back: ArcXe 0.8.0 fails that, 0.8.1 does not), binds them, creates contexts and runs batches it wrote; a second connection checks that it sees nothing of
the first. Its first line says whether the driver's waits sleep until the card's interrupt (level 7) or poll. `--hang`, `--hang-noarb`, `--hang-alone` and `--fault` add jobs that never end or fault (the driver
must take the context away and nothing else); `--leak` and `--die-waiting` exit without giving anything back,
the second with a job still on the engine. From level 8 on, `--fault` no longer faults on an A750: every address
space there has scratch (Wa_14016763929), so a batch at an address where nothing is runs through zeroes and loses
its context when its time is up, after about 5 s. `--gap <us>` leaves that long between two jobs of the latency
test and says how the jobs' times are spread. `--srm <reg,reg,..>` (`--srm-copy` for the copy engine, `--lri
<reg=value,..>` to load registers first) runs one batch that stores the named registers over markers and prints
what came back: what the card lets a process's batch read. The calls are Linux's: the selector
of `IOConnectCallMethod` is the number of the Linux ioctl, the structure is Linux's, and the one scalar that comes
back is what `errno` would be ([arcxe_uapi.h](../kexts/ArcXe/arcxe_uapi.h)). Three things differ from Linux and are
ArcXe's own calls: mapping a buffer into the process (there is no `mmap` on a connection), unmapping it, and
reading the driver's clock, on which absolute timeouts are measured.

`arcxe-client --anv` (ArcXe 0.8.0) makes instead the calls Mesa's Vulkan driver makes, in its order and with
its arguments ([tools/arcxe-anv.h](../tools/arcxe-anv.h), and the table in
[docs/HOW-IT-WORKS.md](HOW-IT-WORKS.md)): the device questions, a device creation with the null heap, bind
timeline, queues and bind queues, submits that wait for and signal timeline semaphores and fences, a sparse
resource, a host pointer, payload copies, timestamps, and the teardown. `--anv-frames <n>` sets how many submits
its frame loop makes, `--anv-loop <n>` runs the whole sequence n times on connections of their own,
`--anv-shared` is for running it beside other processes (how much memory the whole device has in use is then
not compared with what it was), and
`--anv-hold` and `--anv-die-waiting` exit in the middle without giving anything back, the second with a thread
waiting for a timeline point that a job which never ends was to signal: the driver must take it all back.

A level 3 run writes more of the card than the levels below it (the render engine's registers, PAT, video memory
for page tables). A level 4 run writes video memory in two places: page tables and test buffers within the top
6 MiB of what BAR 2 reaches, and a few values near the top of video memory (and in the `mem-big-mb` buffer, placed
below that). A level 5 run also writes the copy engine's registers, and in video memory: 192 KiB for the copy
engine's page tables and batches and 64 KiB for the test's batches within BAR 2's reach, two test buffers
(`mig-size-kb` each) at the top of video memory, and their compression metadata, which the card keeps beyond the
usable part. The first 32 MiB, where the firmware keeps the picture, are never handed out. Levels 1 to 6 have no
interrupt handler and enable no interrupt. A level 7 run writes the GT's interrupt registers (the two master
registers, the enables and masks of the engines and of the GuC, the identity registers), masks GU misc and the
PCU as Linux does, and has macOS switch the card's MSI on; the display engine's interrupt registers are not
touched. A level 8 run writes thirteen registers of the GT (clock gates, cache and TLB controls, one register of
each decoder that the fuses leave, for which it wakes the media engines' power wells), one clock gate of the card
itself (`XEHP_CLOCK_GATE_DIS`), the twelve `RING_FORCE_TO_NONPRIV` slots of the render and of the copy engine, the
32 `LNCFCMOCS` registers and, through contexts, the eight context registers of the render pipeline and
`BLIT_CCTL`; it starts the GuC's frequency control, after which the GuC, not the driver, sets the GT's frequency;
and it resets the render engine once (the self-test's job that never ends). RC6 is not touched. If the machine
freezes during a run, reset it: the trace says where it was.

On screen nothing changes at these levels: macOS still draws in software into the firmware's framebuffer.

### The trace and the boot guard

Every step of a run is appended to `/Library/ArcXe/trace.log` and forced onto the disk before the step runs, so a
machine that freezes says where it was: an attempt with a `== begin` line and no `== end` froze at its last line.
The driver does not touch the card unless it can write that file. When the last attempt at boot never ended, the
driver stays off at later boots until the trace is removed or `install.sh` is run again; a run asked for through the
sysctl is not held back. No NVRAM is used.

### If the machine hangs at boot

Find out first whether the driver has anything to do with it. macOS starts a new log file a few seconds into every
boot, and a boot that dies seconds later leaves it empty:

```bash
sudo ls -lT /var/db/diagnostics/Persist | awk '$5 == 0'
```

On the A750 test machine about half of all boots hung this way, and the list showed that they had been doing so
since before the driver was first installed; with the driver present, hangs happened equally while it was waiting
and while it was switched off. Several hours went into driver changes before that list was looked at.

That list must still be compared across changes, not only against the driver's first install: on 2026-11-18 it
showed 2 of 12 boots lost in the night before `ArcXeFB.kext` was installed, and 20 of 30 after, including boots on
which ArcXe itself was off (details in [docs/HANDOFF.md](HANDOFF.md), section 5.8). A boot that dies leaves
no log of its last 10–20 seconds; the trace does, since it is forced to disk line by line, and `boot-heartbeat-s=120`
in the config (ArcXe 0.14.1) adds a line about the link to the card every few seconds of the first two minutes,
read from the processor's PCIe port only. When the screen freezes, see whether the machine still answers
`ping` or SSH before it is reset.

- `-arcxeoff` in boot-args, or `level=0` in the config file, keeps the driver off the card.
- Safe mode (boot-arg `-x`) starts macOS without any third-party kext.

```bash
sudo package/uninstall.sh
```

## What is left

In the order they depend on each other:

1. **Submission, the rest of it**: a scheduler in front of the GuC (a job goes into its context's ring at once;
   one that must wait for another is retried, now after a sleep rather than a pause), the media and compute
   engines (their workarounds and whitelists are worked out and the GuC is given them, but the engines are not set
   up, so nothing of theirs is written) and their interrupts, and engine reset handling beyond taking the context
   away. The compute engines are what the conformance tests miss most: ANV makes its compute queues of them, and
   15,417 cases of the subset that was run want such a queue. Open from level 8: after a GT reset the device is wedged, so nothing writes the workarounds, the
   whitelists and the MOCS table again as Linux's restart does; `XEHP_SQCM` loses its tuning bit on the A750
   when the GT sleeps, and it was not looked at whether it keeps it with RC6 under the GuC; and when RC6 is
   taken back from the GuC, the RC idle hysteresis register stays as the GuC set it.
2. **Memory, the rest of it**: (since 0.21.0 half of the video memory the CPU reaches is kept for page tables,
   and a mappable buffer that may lie in system memory goes there once only that half is left; what follows is
   what would make that unnecessary) moving buffers out of video memory when it is full (and with that, saving and
   restoring their compression metadata, and mapping a buffer that lies beyond BAR 2 into a process), page-table
   updates through the copy engine, and operations that complete later instead of being waited for. Open from
   level 9: mappings are a sorted list, which will want an interval tree once an application has tens of
   thousands of them; a `MAP` over something leaves the range unmapped for a moment between taking the old
   mapping out and putting the new one in, where Linux makes one update of both; a host pointer's pages stay
   pinned for the mapping's life, where Linux follows the process's address space.
3. **The rest of Linux's `xe` interface**: what ANV does not call (user fences, parallel queues, long-running
   address spaces, prefetch) and the OA interface behind `VK_KHR_performance_query`. Whether a later Mesa needs
   any of it, or the calls that are newer than Linux v6.12, is to be read off Mesa again when it is ported.
4. **Mesa ANV for macOS, the rest of it**: the driver builds and runs headless, and a subset of Khronos's
   conformance tests passes on it (above), with a job that hangs and a lost device among what was tried. Open:
   the other 92% of the suite, and the same subset run on Linux on this card to compare with; compute queues,
   which wait for the compute engines of item 1 (15,417 cases of the subset want one); many buffers and many
   mappings at once (level 9's open points: a sorted list of mappings, pinned host pointers; no case of the
   subset was slow enough to show them); and a surface. (Mesa's on-disk shader cache is compiled in since
   stage 19 and off by itself: the Metal driver switches it on for its own process, `arcxe-vk` and the
   conformance tests run without it as before.)
5. **Metal, the rest of it.** A Metal program does what the table above lists, Apple's frameworks draw through
   it, broadly, a window of the test program's own is drawn by the card, and Core Animation's renderer draws a
   desktop's layer trees on it; and since 2026-11-29 a browser's GPU process draws through it, with the device
   saying GPU family Mac2 ([HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 8, "What the device says of itself" and
   "A browser's GPU process on the card"). Open, in the order they could be taken: **tessellation**, the one
   row of Mac2's families that is not there (the translator makes the evaluation stage; the driver has to make
   a vertex stage that hands the control points on and a control stage that reads the factors from the
   program's buffer, and the patch draws); an indirect command buffer that a function fills on the card;
   **what programs find**: the translator cannot yet translate Core Animation's `Tc33Xh_Isrc`, which is why
   WindowServer is still told Common1, and each new program brings shaders nobody here wrote (one that does
   not translate draws nothing in a listed program, and says so); **every program** (since 2026-11-30 the list
   may say so, and a session and 38 applications ran so for minutes: [HOW-IT-WORKS.md](HOW-IT-WORKS.md), section
   8, "Every program on the card"): somebody working in those programs and looking at them, for hours; what
   AvatarKit still misses beside tessellation (an sRGB texture written by a kernel, which needs the function to
   convert as it writes; a kernel's stage input of its `blend_generic` kind); binary archives and tiled
   textures, which answer nil; **WebKit's GPU process** (since release 0.25.0, ArcXe 0.25.0, it
   draws on the card with `install_metal.sh --webkit`: [HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 8, "WebKit's
   GPU process"): Safari itself, Mail and pages from the web, for longer than seconds; the
   device still says it is headless to every program but WindowServer; a place a sandboxed process
   may keep translated shaders in (WebKit's GPU process has one since 0.25.0, Chrome's has none); Metal 3, which programs ask for by
   name; what a layer may ask that is not there (presenting at schedule time through the drawable's event, the
   extended-range formats, a display link of its own); programs other than the test program and the frameworks
   it calls, which will find what those did not; time: on a machine whose WindowServer has no GPU driver a
   presented frame reports no time and everything ran at about 30 frames a second (CoreDisplay puts 33 ms where
   a framebuffer gives no blank period); and cost: a draw costs what Mesa does for it (2,400 layers: 21 ms a
   frame). (What Mesa compiles is kept on disk since stage 19: a renderer's ten seconds and a large shadow's
   22 are paid once for a build and a user.)
6. **WindowServer compositing on the card: the first frames are there, the desktop is not.** On 2026-11-28, in the
   test VM, a WindowServer started by the one-shot boot session composited the login window with the Metal
   compositor on the A750 and the display pipe copied 6,813 frames of it to the screen in 158 s
   ([docs/HANDOFF.md](HANDOFF.md), section 0). What it took beyond 0.14.0: the project's framebuffer on the
   screen the desktop is on (in the VM the emulated adapter's: ArcXeFB 0.3.0, `arcxefb=2`), the pipe's
   destination there (ArcXe 0.15.0), and two methods in the Metal driver through which Metal finds a device for
   an accelerator's registry ID (`_deviceWrapper`), without which CoreDisplay asserts. Open, in order: somebody
   logging in on it and using it (windows, video, hours), with what that shows (two methods the compositor asked
   for are already known to be missing, and seven transactions failed); the pipe's counts while it runs; a
   session that is there at every boot instead of by a mark for one; what the copy costs (43 frames a second at
   2560 x 1600, each waiting for the card and then copied by the CPU); the 60 s WindowServer waits at boot in the
   VM. WindowServer chooses its compositor at start and its end ends the login session, so each of these is
   still a boot. An IOAcceleratorFamily2 implementation is still large and unnecessary for a copying-pipe
   desktop. (Since release 0.22.0 the pipe need not copy: on a head the driver itself lit, `display-flip=1`
   has it point the display's plane at the image a frame was drawn into, item 7 (e) and
   [HANDOFF.md](HANDOFF.md), section 0j. It copies as installed, and always in a virtual machine.)
7. **Display.** `ArcXeFB` adopts a picture somebody else lit (the firmware's on a PC, the emulated adapter's in
   a virtual machine). Since 0.17.0 the driver can light the card's own DisplayPort
   output itself ([HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 3a), and since 0.18.0, on a PC, under the desktop:
   it takes the firmware's picture over with its framebuffer in the firmware's own memory, hands `ArcXeFB` the
   monitor's modes and EDID, and sets the mode macOS chooses ([HANDOFF.md](HANDOFF.md), section 0d, for what of
   that has run on a card). What is missing, in the order it would be built: (a) **the same in a virtual
   machine**, where the framebuffer macOS sees is the emulated adapter's memory and would have to move to the
   card's (there the desktop is still copied to the card's output, `display-mirror=1`); (b) a take-over without
   the dark second (adopting the firmware's link as it is, as Linux's fast boot does), and a way back when the
   first mode set of a take-over fails; (c) hot-plug as an interrupt (since 0.20.0 the pins are looked at four
   times a second, `display-hotplug=1`, and a link is trained anew when the monitor asks, by a full mode set:
   [HANDOFF.md](HANDOFF.md), section 0g; what is left of (c) is the interrupt, and a retraining without the dark
   of a mode set); (d) HDMI (**there since release 0.24.0**, ArcXe 0.23.0: DDC over GMBUS,
   Linux's HDMI PLL settings, up to 340 MHz; [HANDOFF.md](HANDOFF.md), section 0k; what is left is scrambling
   above 340 MHz, audio, deep colour, and an HDMI port whose hot-plug pin does not rise); (e) the vertical blank interrupt (the framebuffer's vertical blank is a
   timer at the mode's rate, not the pipe's; **the cursor plane and a flip instead of a copy are there since
   release 0.22.0**, ArcXe 0.22.0 and ArcXeFB 0.8.0 with `display-flip=1`, run on one PC:
   [HANDOFF.md](HANDOFF.md), section 0j; what that leaves is an image the plane reads that is tiled, not linear,
   the formats beyond four bytes a pixel, and a number for what it buys); (f) scaled and HiDPI modes through the pipe's scaler, 10 bits a
   colour from macOS; (g) sleep and wake (**there since release 0.24.0**, ArcXe 0.24.0 and ArcXeFB 0.10.0:
   the card's state kept across a system sleep and the desktop back after it, run on one PC,
   including three 3-minute sleeps in which the card lost its power. That PC needed a diagnostic kext,
   WakeDiag (not in the repository since 2026-12-04), to keep its CPU's USB controllers from waking it within
   seconds; see [HANDOFF.md](HANDOFF.md), section 0l, and [HOW-IT-WORKS.md](HOW-IT-WORKS.md), "System sleep and
   wake". What is left: a lasting fix for that PC's instant wake, longer and repeated sleeps, the mappings
   processes hold kept away during the sleep, a sleep during the bring-up, the monitors switched off at display sleep, and hibernation). **A second monitor** is there since 0.19.0 (`display-heads=2`: a second head on pipe C, a second
   framebuffer, a second screen of the display pipe; [HANDOFF.md](HANDOFF.md), section 0f, for what ran): two
   DisplayPort monitors that are both plugged in at boot, or (0.20.0, `display-hotplug=1`) plugged in later. What
   that leaves: a third (**there since release 0.24.0**, `display-heads=3`, pipe D; section 0k), a mode larger than the 32 MiB kept for the second screen, `system_profiler` naming both
   displays, one copying thread for two screens, and why WindowServer aborts when macOS has no display at all
   (the driver keeps the last one for that reason).

## Licence and credits

MIT (see `LICENSE`). The bring-up logic is ported from the Linux `xe` and `i915` drivers, Copyright © Intel
Corporation, MIT; `vendor/linux/` holds their headers unmodified. `anv/` holds changes to Mesa (MIT,
`licenses/Mesa-license.rst`); Mesa itself is not in this repository, and neither are the tools its build uses. The architecture, the kext mechanics and the
install procedure follow [nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver); no code
under its own (PolyForm Noncommercial) licence is taken from it. One directory is not MIT: **`translator/` is
LGPL-3.0-or-later** (metal2vulkan by Anees Iqbal, with NullMoth's changes; `translator/LICENSE`), copied from that
repository, with this project's changes under the same licence (`NOTICE` lists them). It is built as a library of its own that the Metal driver loads, so the licence covers that
library and nothing else here; the Metal driver in `metal/` is this project's own and MIT. The GuC firmware is
Intel's and is not in this repository. See `NOTICE`.
