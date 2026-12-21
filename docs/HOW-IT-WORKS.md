# How ArcXe works

> [!NOTE]
> Technical architecture and internals of ArcXe across the kernel extensions, display engine, Mesa ANV Vulkan driver, Metal 3 driver bundle, VideoToolbox media pipeline, WindowServer display pipe, and performance optimizations. For installation, see the [README](../README.md); for build commands and configuration keys, see [DEVELOPMENT.md](DEVELOPMENT.md); for verification results and benchmarks, see [RECORD.md](RECORD.md).

## Contents

- [Reading paths](#reading-paths)
- [1. Architecture overview](#1-architecture-overview)
- [2. ArcXe.kext](#2-arcxekext)
- [3. ArcXeFB.kext](#3-arcxefbkext)
- [4. Mode setting](#4-mode-setting)
- [5. Testing without a card](#5-testing-without-a-card)
- [6. Mesa's Vulkan driver on ArcXe](#6-mesas-vulkan-driver-on-arcxe)
- [7. Khronos's conformance tests on the card](#7-khronoss-conformance-tests-on-the-card)
- [8. Metal: the accelerator service and the driver bundle](#8-metal-the-accelerator-service-and-the-driver-bundle)
- [9. VideoToolbox](#9-videotoolbox)
- [10. WindowServer on the card](#10-windowserver-on-the-card)
- [11. Performance](#11-performance)

### Reading paths

| Interest | Start at |
|---|---|
| Kernel bring-up, GuC/SLPC, memory, engines, HuC, interrupts | [2. ArcXe.kext](#2-arcxekext) |
| Framebuffer adoption, DisplayPort/HDMI 2.0, multi-head, Tile4, sleep | [3. ArcXeFB.kext](#3-arcxefbkext) · [4. Mode setting](#4-mode-setting) |
| Host simulation and plain-C testing without hardware | [5. Testing without a card](#5-testing-without-a-card) |
| Porting Mesa ANV to macOS and running Vulkan conformance | [6. Mesa's Vulkan driver on ArcXe](#6-mesas-vulkan-driver-on-arcxe) · [7. Khronos's conformance tests on the card](#7-khronoss-conformance-tests-on-the-card) |
| Metal loader discovery, Metal 3, shader translation, sandboxing | [8. Metal: the accelerator service and the driver bundle](#8-metal-the-accelerator-service-and-the-driver-bundle) |
| VideoToolbox ABI, in-process registration, H.264/H.265/AV1 | [9. VideoToolbox](#9-videotoolbox) |
| WindowServer GPU compositing, display pipe, SIP & AMFI | [10. WindowServer on the card](#10-windowserver-on-the-card) |
| Hot-path tuning and macOS vs. Linux performance bounds | [11. Performance](#11-performance) |

---

## 1. Architecture overview

ArcXe adapts the proven architectural split used by macOS GPU drivers such as [nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver)—kernel extensions in `/Library/Extensions`, firmware fetched at install time, a Mesa Vulkan user-space driver, and a Metal driver bundle in `/Library/GPUBundles`—tailored specifically for Intel Arc A-series (DG2) hardware and Linux `xe` design.

```mermaid
flowchart TD
    APPS["WindowServer, Browsers & Apps"]
    subgraph user["User Space"]
        MTL["Metal.framework"]
        BUNDLE["ArcXeMTLDriver.bundle<br/>(_MTLDevice subclass + gate)"]
        XLATE["libnvmtl_translate.dylib<br/>(AIR → SPIR-V, LGPL-3.0)"]
        VT["ArcXeVideo.bundle<br/>(FFmpeg Vulkan Video)"]
        ANV["libvulkan_intel.dylib<br/>(Mesa ANV Vulkan 1.4)"]
    end
    subgraph kernel["Kernel Space"]
        UC["ArcXeUserClient<br/>(DRM-shaped UAPI)"]
        PIPE["ArcXeDisplayPipe & AGDC<br/>(IOPresentment target)"]
        AX["ArcXe.kext<br/>(core/ ported from Linux xe)"]
        FB["ArcXeFB.kext<br/>(ArcXeIntelFramebuffer)"]
    end
    HW[("Intel Arc DG2 GPU<br/>RCS0 / BCS0 / CCS0 / VCS / VECS / HuC / Display")]

    APPS --> MTL --> BUNDLE
    BUNDLE --> XLATE
    BUNDLE --> ANV
    BUNDLE -.->|in-process registration| VT --> ANV
    ANV --> UC --> AX --> HW
    APPS -->|IOPresentment| PIPE --> AX
    APPS -->|IOGraphics| FB
    FB -.->|Modes, HPD, Cursor| AX
```

| Layer | Linux `xe` / Reference Model | ArcXe Design |
|---|---|---|
| **Core kernel logic** | Linux `xe` (DRM, TTM, dma-fence) | Ported file-by-file to plain C in `kexts/ArcXe/core/` behind `os/xe_os.h`; headers in `vendor/linux/` stay unmodified |
| **IOKit accelerator** | `IOGraphicsAccelerator2` (heavy private ABI) | Lightweight `IOAccelerator` subclass (`ArcXeAccelerator`) paired with a minimal `AppleGraphicsDeviceControl` subclass and `IOPresentment` display pipe |
| **Metal device class** | `MTLIOAccelDevice` | Direct `_MTLDevice` subclass (`ArcXeMTLDevice`) communicating through Mesa ANV and `ArcXeUserClient` |
| **Vulkan driver** | Mesa ANV over `/dev/dri/renderD*` | Mesa ANV (`anv/arcxe/`) over `IOConnectCallMethod` with bounded idle LRU mmap caching, Darwin futex `simple_mtx`, and idle slab-parent BO caching |
| **Media & VideoToolbox** | VA-API / Vulkan Video | Direct Vulkan Video (`VCS`/`VECS` + HuC) plus in-process `ArcXeVideo.bundle` registering VideoToolbox decoders/encoders |
| **Framebuffer** | `drm_kms_helper` | `ArcXeFB.kext` (`ArcXeIntelFramebuffer`) adopting boot console or publishing driver-lit DP/HDMI 2.0 modes, HiDPI scales, and hardware cursor |

---

## 2. ArcXe.kext

`ArcXe.kext` attaches to the GPU's `IOPCIDevice` in its own match category so it sits cleanly alongside `ArcXeFB.kext`.

### Key files

- **`ArcXe.cpp`**: IOKit lifecycle, boot-arg and `/Library/ArcXe/config` parsing, boot guard, desktop guard, `ArcXeUserClient`, `ArcXeAccelerator`, AGDC/display pipe, `sysctl` controls, and I/O Registry reporting.
- **`os-xnu.cpp`**: Implements `os/xe_os.h` on XNU (MMIO, PCI config, `IOBufferMemoryDescriptor` DMA pages, BAR2 windows, vnode firmware/trace I/O, MSI registration, locks, timers, user-page pinning).
- **`arcxe_guard.h`**, **`arcxe_iomap.h`**, **`arcxe_metal.h`**, **`arcxe_pipe.h`**, **`arcxe_boot.h`**, **`arcxe_bridge.h`**, **`arcxe_hotplug.h`**: Pure-C policy headers shared directly with `tests/host/`.
- **`core/`**: Plain-C modules matching Linux `xe` structure (bring-up, GuC/CTB/SLPC, memory/VM/PT, migrate, engines, media, HECI/HuC, display, power).

### Bring-up sequence (levels 1–8)

`xe_device_probe()` progresses monotonically through self-tested levels:

1. **Level 1 — Discovery:** GPU identity, stepping (`xe_step.c`), GT force-wake (`xe_force_wake.c`), PCODE readiness (`xe_pcode.c`), VRAM/BAR2 layout (`xe_vram.c`), GGTT (`xe_ggtt.c`), and read-only firmware display state (`xe_display_ro.c`).
2. **Level 2 — GuC hwconfig:** GGTT host mapping, WOPCM layout (`xe_wopcm.c`), GuC firmware load & auth (`xe_uc_fw.c`, `xe_guc.c`), and hwconfig query.
3. **Level 3 — Submission & render engine:** Steering/MCR (`xe_gt_mcr.c`), PAT (`xe_pat.c`), full GuC ADS (`xe_guc_ads.c`), CTB message channel (`xe_guc_ct.c`), `RCS0` setup (`xe_hw_engine.c`), context LRC/ring (`xe_lrc.c`, `xe_ring_ops.c`), and self-test batch execution.
4. **Level 4 — VRAM & VM bind:** VRAM allocator (`xe_ttm_vram_mgr.c`), buffer objects (`xe_bo.c`), multi-level page tables (`xe_pt.c`: 4 KiB / 64 KiB / 2 MiB / 1 GiB entries), address spaces (`xe_vm.c`), and TLB invalidation (`xe_gt_tlb_invalidation.c`).
5. **Level 5 — Copy/migrate engine:** `BCS0` setup, context ID manager (`xe_guc_id_mgr.c`), identity-mapped migrate context (`xe_migrate.c`), buffer clearing, compression metadata handling (`XY_CTRL_SURF_COPY_BLT`), and host↔VRAM copy self-tests.
6. **Level 6 — User client UAPI:** Golden default context images, multi-client isolation tests (`xe_client_test.c`), DRM-shaped UAPI (`xe_file.c`, `xe_query.c`, `xe_exec.c`, `xe_sync.c`), and serving external processes via `ArcXeUserClient`.
7. **Level 7 — Interrupts:** GT master/source interrupt masking, MSI registration with macOS, GuC & engine user-interrupt verification (`xe_irq.c`, `xe_irq_test.c`), switching waits from polling to interrupt-driven sleep.
8. **Level 8 — Register state, SLPC, watchdog & compute:** Rule-table application (`xe_rtp.c`) for GT workarounds (`xe_wa.c`), tunings (`xe_tuning.c`), engine whitelists (`xe_reg_whitelist.c`), MOCS (`xe_mocs.c`), GuC SLPC frequency control (`xe_guc_pc.c`), hung-job timer reset recovery, and dedicated compute engine **`CCS0`** (`ComputeOffered=Yes`).

### Engines, media, and HuC

- **Graphics & copy:** `RCS0` (render + compute) and `BCS0` (blitter/copy).
- **Dedicated compute (`CCS0`):** Enabled in mode 1 (`ComputeOffered=Yes`), exposed as a dedicated Vulkan compute queue family (`flags=0xc`) alongside graphics (`0xf`) and transfer (`0xe`).
- **Video engines (`media=1`, `xe_media.c`):** Discovers and initializes decoder/encoder engines (`VCS0`, `VCS2`) and video enhancement engines (`VECS0`, `VECS1`) in their power wells, records golden context images, enables user interrupts, and balances client contexts across available engines.
- **HuC via GSC/HECI (`xe_heci.c`, `xe_huc.c`):** Reserves 4 MiB of CPU-reachable VRAM for the GSC, communicates over HECI to connect to the PXP client, and submits `/Library/ArcXe/firmware/i915/dg2_huc_gsc.bin` for authentication. When authenticated, `debug.arcxe_media` reports `offered, HuC`, enabling H.265 decode and hardware CBR/VBR rate control. If absent or refused, video engines remain available without HuC.

### Frequency control (SLPC)

`xe_guc_pc.c` enables GuC SLPC with **`low-latency=2`** as default: every client queue carries the low-latency `SLPM_GT_FREQUENCY` policy so the GPU ramps immediately to peak clock (2400 MHz on A750) under load and drops back to 600–700 MHz when idle. `low-latency=1` restricts the hint to queues requesting `DRM_XE_EXEC_QUEUE_LOW_LATENCY_HINT`; `low-latency=0` disables it. `sysctl debug.arcxe_freq` reads the live GT clock or sets a minimum floor.

### Memory, TLB invalidation, and wait fast paths

- **CPU-visible VRAM protection:** Half of CPU-reachable BAR2 VRAM (e.g., 128 MiB of a 256 MiB window) is reserved for GPU page tables and kernel structures; spillable mappable allocations transparently fall back to system memory once that reserve is reached.
- **Batched & lazy TLB invalidation:** Page-table entries are mirrored in kernel memory to avoid slow BAR2 reads. New mappings avoid unnecessary synchronous GuC TLB invalidations; unmaps batch GuC TLB invalidations and track per-VM `bind_gen` generations for lazy invalidation.
- **Wait & submission fast paths:** Uncontended syncobj waits use a bounded 65 µs adaptive spin before sleeping. Wakeups are waiter-guarded so interrupts do not wake idle threads unnecessarily. Stack fast paths in `xe_sync.c`, `xe_exec.c`, and `xe_vm.c` eliminate small per-call heap allocations on hot submission paths.

### Interrupts, sleep/wake, and tracing

- **Interrupts:** GT MSI interrupts (`ArcXeInterrupts`) drive GuC CTB and engine completions. Hardware display interrupts (`ArcXeDisplayIrq`: VBlank, Flip Done, HPD) are enabled and serviced cleanly without interrupt storms (`SwitchedOffStorm=No`), with polling fallback for HPD.
- **System sleep/wake (`xe_pm.c`):** Saves active state, powers down cleanly, and on wake reloads GuC, re-authenticates HuC over GSC/HECI, restores GT/engine state and MOCS, and relights connected monitors.
- **Trace guard:** Every bring-up step is appended and flushed to `/Library/ArcXe/trace.log` using `kernel_task` with explicit `vfs_context_create`/`vfs_context_rele` scoping so sandboxed user processes triggering kernel calls never emit sandbox denial logs.

### User client UAPI (`arcxe_uapi.h`)

`ArcXeUserClient` mirrors Linux `xe_drm.h` ioctl numbers as `IOConnectCallMethod` selectors, passing Linux structs directly and returning `errno` as a scalar. Three ArcXe-specific calls handle buffer mmap, munmap, and clock queries (`CLOCK_UPTIME_RAW`). Selector `256` provides an indirect dispatch path so strict sandboxes (such as WebKit's GPU process) allow every UAPI call cleanly.

---

## 3. ArcXeFB.kext

`ArcXeFB.kext` registers class **`ArcXeIntelFramebuffer`** (an `IOFramebuffer` subclass). The substring `Intel` is deliberate: CoreDisplay enables `IOPresentment` only when an `IOFramebuffer` name identifies a known GPU vendor (Intel, AMD, NVIDIA, or Apple paravirtual).

### Boot-console adoption

- **`arcxefb=1` (bare metal):** Validates `PE_Video` dimensions and pitch (`arcxefb_check_console`), waits for `ArcXe.kext` to read the firmware-lit display plane through GGTT→VRAM→BAR2 (`arcxefb_check_engine`), and adopts that physical address directly (never trusting XNU's virtual `v_baseAddr`). If any check fails or WhateverGreen is loaded without `gfxrst=4`, `start()` declines safely so `IONDRVFramebuffer` retains control.
- **`arcxefb=2` (virtual machines):** When no GOP firmware lights the card, adopts an emulated adapter's boot console (e.g., QEMU `vmware-svga`). A companion class `ArcXeConsoleHolder` holds the emulated adapter so Apple's framebuffer does not claim the same memory, and `ArcXe.kext` validates and maps the foreign range for the display pipe.

### Properties, scaling, color depth, and cursor

- **Connector metadata:** Publishes `connector-type`, `port-number`, and `AAPL,display-alias` per head.
- **Modes, EDID, and HiDPI:** Once `ArcXe.kext` completes mode setting (`display-modes=1`), `arcxefb_modes.h` exposes the monitor's EDID, refresh rates, native timings, and macOS scaled/HiDPI modes (`arcxefbscale=0` disables scaled modes).
- **10-bit SDR framebuffer:** Opt-in via boot argument `arcxefb10bit=1` (`kIO30BitDirectPixels` / `XRGB2101010`); default is 8-bit `XRGB8888`.
- **Hardware cursor plane:** Shares cursor image and position with `ArcXe.kext` (`ARCXE_FN_CURSOR`) when `display-flip=1` is active (`arcxefbcursor=0` falls back to IOFramebuffer's software cursor).

---

## 4. Mode setting

`kexts/ArcXe/core/xe_display.c` drives the DG2 display engine directly across DisplayPort and HDMI 2.0 outputs.

- **DisplayPort & HDMI 2.0:** Supports DP link training (up to 2560×1440@240 Hz / 4K@60 Hz) and HDMI 2.0 TMDS up to 600 MHz with scrambling and computed PLL dividers (`xe_hdmi.c`, `xe_dp.c`, `xe_gmbus.c`, `xe_edid.c`, `xe_vbt.c`). HDMI ports whose HPD pin stays low are probed over DDC.
- **In-place takeover (`display-takeover=1`):** Reprograms the active pipe and plane while keeping the framebuffer inside the firmware's existing VRAM range so macOS mappings stay valid.
- **Multi-head (`display-heads=1..4`):** Drives up to four simultaneous monitors across pipes A, C, D, and B (DisplayPort connectors assigned before HDMI). When `display-heads=4`, pipe A reserves one DBuf slice upfront so pipe B can come and go cleanly without disturbing pipe A. Additional head framebuffers reserve `display-place-mb` (default 32 MiB; 64 MiB when BAR2 ≥ 1 GiB).
- **Tile4 scanout pinning:** Primary planes support DG2 Tile4 tiled scanout buffers (`tiling = 1`, `I915_FORMAT_MOD_4_TILED`) alongside linear buffers.
- **Display IRQs & hot-plug (`display-hotplug=1`):** Enables hardware VBlank, Flip Done, and HPD interrupts (`ArcXeDisplayIrq`), backed by hot-plug polling fallback. When the final active display is unplugged, output blanks without removing the display from macOS to prevent a WindowServer abort.
- **Display sleep & wake:** Powering down a head disables its pipe and transitions DisplayPort sinks into DPCD D3 (`ARCXE_FN_DISPLAY_POWER`); waking relights the monitor cleanly with WindowServer still running.
- **WindowServer mirror-unmirror bug:** Connecting an HDMI display with a CTA block triggers macOS mirroring at login. Removing displays from mirroring one by one in System Settings can hit a bug in WindowServer's cursor manager. `arcxe-displays unmirror all` (`tools/arcxe-displays.c`) exits mirroring in a single atomic transaction without triggering it.

---

## 5. Testing without a card

`tests/host/` provides a register-level DG2 simulator and mock OS layer that compiles the exact `kexts/ArcXe/core/` C code, pure-C kext policy headers, and Metal/media plain-C modules without any GPU hardware:

- **Core & UAPI tests:** Exercises bring-up levels 1–8, negative controls (missing TLB invalidations, unmasked IRQs, empty default LRC images, missing workarounds), multi-client isolation, fault injection, and heap-allocation failure sweeps (`test_level9.h`).
- **Media & HuC tests (`test_media.h`, `test_huc.h`):** Simulates `VCS0/2`, `VECS0/1`, and GSC/HECI authentication/refusal/sleep flows.
- **Metal plain-C tests (`test_metal.h`–`test_metal7.h`):** Validates `arcxe_metal.h`, gate allowlist parsing, Metal library parsing, SPIR-V reflection and rewriting, binding tables, heap sub-allocation, argument buffers, IOSurface seed tracking, command-buffer event splitting, shader cache validation, tessellation stage synthesis, and mesh/task lowering against real SPIR-V and `.metallib` probes.

`tests/run.sh` runs **484,448 checks** in ~30 seconds with zero hardware dependencies.

---

## 6. Mesa's Vulkan driver on ArcXe

`build/build_anv.sh` cross-compiles Mesa ANV (`libvulkan_intel.dylib`, `x86_64`, Vulkan 1.4) from `anv/MESA_BASE` with `anv/anv-macos.patch` and the `anv/arcxe/` backend shim, using `build/anv_toolchain.sh` (LLVM/clang 22, SPIRV-LLVM-Translator, SPIRV-Tools, glslang, Meson, Ninja, pkgconf). Host tools (`mesa_clc`, `vtn_bindgen2`) are built natively against the system `libc++` and linked via `ld64.lld`.

Key adaptations in `anv/`:

| Area | Implementation |
|---|---|
| **Device discovery & transport** | `intel_arcxe.c` / `intel_arcxe_drm.c` enumerate `ArcXe` services via IOKit (`arcxe:<registryID>`), open `ArcXeAccelerator` (`AXE2`, sandbox-friendly) or `ArcXe` (`AXE1`), and back the `int fd` with a read-only descriptor (library file fallback for strict sandboxes). `intel_ioctl` routes through `IOConnectCallMethod` (selector `256` indirect path on WebKit sandboxes) |
| **Bounded idle LRU BO mmap cache** | `intel_arcxe.c` maintains a refcounted mmap view per BO plus a bounded idle LRU cache, eliminating redundant map/unmap kernel calls on transient allocations (`0.0 µs` steady-state map+unmap) |
| **Darwin futex `simple_mtx`** | Maps Mesa's `futex_wait`/`futex_wake` and `simple_mtx` fast paths to macOS `os_sync_wait_on_address` / `os_sync_wake_by_address_*` |
| **Idle slab-parent BO cache** | `anv_slab_bo.c` recycles freed slab parent BOs in a bounded cache instead of destroying and remapping VRAM/system BOs during command recording |
| **Anonymous state pools** | Reserves 1 GiB anonymous virtual memory ranges per pool (demand-paged) instead of `memfd`/temp files, allowing sandboxed GPU processes with no writable temp directory to create devices |
| **Clock conversion** | Translates `CLOCK_MONOTONIC` wait deadlines and `ENGINE_CYCLES` timestamps to XNU `CLOCK_UPTIME_RAW` |
| **Extensions** | Exposes `VK_EXT_external_memory_host`, mesh shaders, ray queries, and dedicated compute (`CCS0`); omits fd-based external handle extensions and window-system extensions with no platform |
| **Vulkan Video & multi-decoder fix** | Exposes a single video queue backed by all decoder engines (`VCS0`/`VCS2`); fixes engine-array sizing and converts video engine register reads (e.g., encoded byte count `0x1C08A0`) to engine-relative offsets so concurrent encodes on `VCS2` succeed. Offers `VK_KHR_video_maintenance1` when AV1 is enabled |
| **Sandbox-safe OS queries** | Uses `vm_page_size`, `hw.memsize`, `getentropy`, and `issetugid()` instead of `sysconf`/`/dev/urandom`/`getegid` |
| **SPIR-V CFG fix** | Preserves loop-wrapper flags (`|=`) in `vtn_structured_cfg.c` for selection blocks breaking to outer merges |

---

## 7. Khronos's conformance tests on the card

`build/build_deqp.sh` fetches and cross-compiles Khronos VK-GL-CTS (`vulkan-cts-1.4.6.2`) as `deqp-vk` for `x86_64`. Because there is no macOS Vulkan loader in the stack, `tools/arcxe-vk-icd-shim.c` exports `vkGetInstanceProcAddr` directly over `libvulkan_intel.dylib`.

`tests/cts/run_subset.sh` runs 21 groups (252,646 cases) in bounded chunks (500 cases/process with watchdogs), checking driver memory and `arcxe-client` health between groups. `tests/cts/summarize.py` aggregates pass, unsupported, and failure counts (**170,626 pass**, **82,017 unsupported**, **3 non-driver failures**; see [RECORD.md](RECORD.md#verification-matrix)).

---

## 8. Metal: the accelerator service and the driver bundle

`ArcXeMTLDriver.bundle` exposes a full Metal 3 device backed by Mesa ANV and the `metal2vulkan` AIR→SPIR-V translator.

### How Metal finds and loads a driver

Metal's loader (`-[MTLIOAccelServiceGlobalContext init]`) discovers every IOKit object matching class `IOAccelerator`:

1. **Service:** `ArcXeAccelerator` (defined in `arcxe_metal.h`) is a minimal `IOAccelerator` subclass attached under `ArcXe` with `MetalPluginName = "ArcXeMTLDriver"` and `MetalPluginClassName = "ArcXeMTLDevice"`.
2. **Bundle lookup:** `gpu_bundle_find_trusted` loads `/Library/GPUBundles/ArcXeMTLDriver.bundle` (with SIP filesystem protection disabled, firmlinked system paths also pass).
3. **Class validation:** Metal requires the class to inherit from `_MTLDevice`, conform to `MTLDeviceSPI`, and implement `initWithAcceleratorPort:`, `_deviceWrapper`, `registryID`, `_setAcceleratorService:`, and `_registerInterestNotification`.
4. **Gate & allowlist (`arcxe_mtl_gate.h`, `arcxe_mtl_gate_file.h`):** Decides per process whether to return a device or `nil` (non-blocking open of `/Library/GPUBundles/ArcXeMTLDriver.allow`, prefix matching with trailing `*`, `!` denylist overrides). WindowServer receives a device only during an active boot session (`desktop=1`).

### What the device says of itself

`AXMDevice.m` explicitly answers Apple's public and private `MTLDevice` capability selectors—returning `YES` for `Common1`, `Common2`, `Common3`, `Mac2`, and `Metal3`, MSAA 1/2/4/8, `Depth24Unorm_Stencil8`, BC1–BC7, float32 filtering/MSAA, RW textures tier 2, argument buffers tier 2, programmable sample positions, `supportsDynamicAttributeStride` (`vkCmdBindVertexBuffers2`), and extended vertex formats, while explicitly answering `NO` to unsupported hardware/software features (e.g., `supportsBufferlessClientStorageTexture`, dynamic libraries, sparse textures, hardware counters, barycentrics, pull-model interpolation, vertex amplification, Metal 4).

### Metal 3

| Feature | Implementation |
|---|---|
| **Tessellation** (`axm_tess.h`) | Synthesizes SPIR-V vertex + tessellation-control stages per pipeline ahead of the translated evaluation stage; handles quad/triangle domains, `pow2`/fractional/integer spacing, patch factor buffers (40-byte push constants), patch index remapping, and inverted viewport winding |
| **Mesh & object shaders** (`axm_mesh.h`) | Lowers translator kernels (`mesh_lower.rs` local mode) into native Vulkan mesh/task stages using threadgroup-shared output blocks, payload passing, barrier-synchronized primitive/vertex counts, and specialization constants for draw-time threadgroup sizes |
| **Ray tracing** (`AXMAccel.m`) | Vulkan BLAS (triangles/AABBs) and TLAS (instances with transposed matrices, masks, user IDs buffer at binding 31), refit, compaction, and ray queries (`intersector`/`intersection_query`) in compute and fragment stages |
| **Function tables** (`AXMFunctions.m`) | Linked visible functions lowered to integer IDs (`i + 1`, `0` = none) dispatched from buffer tables |
| **Binary archives** (`AXMArchive.m`) | Tracks added pipeline descriptors backed by the on-disk translation store and Mesa pipeline cache |
| **Fast resource loading** | Provided directly by Metal's base I/O command queue classes over driver buffers and textures |

**Explicit Metal 3 gaps:** Custom ray-tracing intersection functions, motion blur, curves, GPU-written instance descriptors, mesh point size / clip distances / narrow (half/short/byte) attributes, object-shader threadgroup memory, patch indirect draws, function tables inside argument buffers, dynamic libraries, sparse textures/heaps, GPU-populated indirect command buffers, hardware counters, barycentric coordinates, vertex amplification, and Metal 4.

### Shaders, caches, and IOSurface drawables

- **Translation & caching (`axm_translate.m`, `axm_store.m`):** Metal libraries compile to AIR via Apple's compiler service, disassemble to LLVM IR, and translate to SPIR-V via `libnvmtl_translate.dylib` (`translator/`, LGPL-3.0-or-later). Translated SPIR-V is stored under `~/Library/Caches/ArcXe/shaders` (keyed by translator/driver builds with integrity checks), and Mesa's disk cache sits alongside it; an in-process `VkPipelineCache` further eliminates redundant recompiles.
- **IOSurface drawables (`axm_surface.h`):** `CAMetalLayer` allocates IOSurfaces directly and requests driver textures backed by them. ArcXe pins IOSurface pages into the GPU address space, copies frames with the GPU, and tracks the IOSurface seed counter so unchanged surfaces are never re-uploaded.

### A browser's GPU process on the card

Chromium/ANGLE runs inside a sandboxed GPU helper process (`Google Chrome Helper*`) using `ANGLE_METAL`. Key requirements handled by ArcXe:

- Opens `IOAccelerator` (`AXE2`) instead of `ArcXe` directly and backs its dummy fd read-only.
- Uses anonymous demand-paged memory pools instead of temp files in Mesa.
- Reports `Mac2`/`Metal3` (ANGLE requires ≥ `Mac2`).
- Handles WebGL/WebGPU shader patterns (including complex `continue`/`break`/`return` control flow fixed in Mesa's `vtn_structured_cfg.c`).
- Reports translated-shader failures leniently by default for allowlisted apps (logging warnings); `ARCXE_METAL_LENIENT=0` returns strict errors for debugging.

### WebKit's GPU process

`com.apple.WebKit.GPU` enforces a strict sandbox that blocks loading bundles from `/Library/GPUBundles` and denies most `sysctl`/filesystem calls:

- **`--webkit` install path:** Places the bundle under `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/ArcXe` (data-volume firmlink permitted by the sandbox) with a symlink in `/Library/GPUBundles`.
- **Indirect UAPI selector (`256`):** Routes all `IOConnectCallMethod` calls through selector `256` to comply with WebKit's message filter without sandbox log noise.
- **Read-only fd fallback & OS queries:** Uses the dylib's own file descriptor and `vm_page_size`/`getentropy`/`issetugid()`.

---

## 9. VideoToolbox

`video/` wraps FFmpeg's Vulkan Video decoders and encoders inside `ArcXeVideo.bundle` using the CoreMedia/VideoToolbox ABI (`video/vt_abi.h`, packed 4-byte function tables).

### Why registration is in-process

CoreMedia rejects third-party plug-ins in `/Library/Video/Plug-Ins` unless signed with Apple's certificate (`com.apple.*`). Furthermore, VideoToolbox's out-of-process service sandbox cannot open ArcXe's kernel client. Therefore, when `ArcXeMTLDriver.bundle` grants a process a Metal device (excluding WindowServer, and skipped if `/Library/GPUBundles/ArcXeVideo.off` exists), it loads `ArcXeVideoRegister`, which waits for VideoToolbox to load and registers the hardware codecs in-process via `VTRegisterVideoDecoderWithInfo` (rating 500, above Apple's software 200 and hardware 400).

### Decoder & encoder architecture

- **Decoder (`ArcXeVideoDecoder.c`):** FFmpeg `h264`, `hevc`, and `av1` Vulkan Video decoders with zero external Vulkan loader. Captures decoded frames during `get_buffer2` so every sample emits before the call returns (matching Apple's synchronous ABI expectations, including non-shown AV1 frames). Copies NV12/P010 planes from persistent mapped buffers into VideoToolbox's IOSurface pixel-buffer pool and propagates **VUI color metadata** (`BT.709`, `BT.2020`, `HDR10 PQ`, `HLG`, `sRGB`, `SMPTE-C`, `BT.601`) to CoreVideo attachments. Unsupported formats (e.g., H.264 High 10, HEVC 4:2:2 10-bit, AV1 film grain) are declined at session start so VideoToolbox falls back cleanly.
- **Encoder (`ArcXeVideoEncoder.c`):** FFmpeg `h264_vulkan`, `hevc_vulkan`, and `av1_vulkan` encoders initialized on the first frame after properties are collected. Supports CQP quality and HuC-backed CBR/VBR rate control (falling back to CQP without HuC), keyframe intervals and forced keyframes, dynamic bitrate updates (>25% change triggers immediate reopen+IDR), length-prefixed Annex-B→AVCC/HVCC conversion, and `av1C` sequence-header formatting. No B-pictures are emitted in VideoToolbox mode.
- **Codec packaging:** Source builds support `ANV_VIDEO_CODECS=all` + `VT_CODECS=all` (H.264, H.265, AV1). Release archives enforce `VT_CODECS=av1` and default Mesa codecs (AV1 only), omitting H.264/H.265 binaries.

---

## 10. WindowServer on the card

WindowServer selects its compositor once at startup. GPU compositing requires: (1) an `IOFramebuffer` whose class name contains a known vendor (`ArcXeIntelFramebuffer`), (2) an `IOAccelerator` registered under the same `IOPCIDevice` with a Metal device reporting non-headless, (3) an `AppleGraphicsDeviceControl` (AGDC) object so the GPU wrangler ties display and accelerator together, and (4) an `IOPresentment` display pipe handling frame transactions.

- **Display pipe (`arcxe_pipe.h`):** Implements `IOServiceOpen` type `4` with transaction validation, `ARCXE_PIPE_SET_COLOR_MATRIX` acceptance, and completion callbacks.
  - **Linear copy mode:** Maps the compositor's IOSurface and copies frames to the framebuffer (default in VMs and non-taken-over firmware displays).
  - **Zero-copy flip mode (`display-flip=1`):** Points the display primary plane directly at the rendered buffer, awaits VBlank/Flip Done interrupt, and drives the hardware cursor plane via `ArcXeFB`.
- **Fallback safety (`desktop-guard`):** If WindowServer crashes within 20 seconds on two consecutive boots, `desktop=1` automatically pauses GPU compositing until `/Library/ArcXe/desktop-guard` is removed.

### Core Animation's own pipelines

Core Animation compiles layer-specific pipelines asynchronously on a background thread and temporarily falls back to a generic shader-blending pipeline (`VfxXgb`/`Xgc`, large fragment shader) until each layer's own pipeline finishes. Because fixed-function blending and shader blending round differently on Intel hardware (up to 1/255), test harnesses (`tools/metal/amt_compositor.m`) wait for driver statistics (`pipelines-begun == pipelines-done`) and scout-draw each tree once before pixel comparison.

### The desktop on Metal 3

WindowServer receives the GPU family configured by `desktop-family` in `/Library/ArcXe/config` (default **`3` = `Metal3`**; `2` = `Mac2`, `1` = `Common1`). When `vendorName` contains `intel` and `supportsFamily:` answers `Mac2`/`Metal3`, QuartzCore switches Core Animation from float shaders (`Xc`/`_lpf`) to half-precision shaders (`Xh`/`_lph`), matching Intel Mac behavior. Translator union-load handling covers Core Animation's half-precision matrix loads (`Tc33Xh_Isrc`).

### The security question

WindowServer, Finder, and SystemUIServer are platform binaries signed with library validation. An ad hoc signed driver bundle (`ArcXeMTLDriver.bundle`) has no Team ID and is rejected by AMFI unless library validation is lifted:

- **AMFI boot arguments (`amfi_get_out_of_my_way=0x1` or `amfi=0x80`):** Disables code-signature enforcement, library validation, and entitlement binding system-wide. Required for WindowServer GPU compositing because third-party code cannot obtain Apple platform signatures or trust-cache entries.
- **SIP (`csr-active-config`):** Kext signing and filesystem protections must be disabled so unsigned kexts install to `/Library/Extensions` (and `--webkit` installs to the CoreTypes firmlink path).
- **Non-AMFI fallback:** Without AMFI bypass, `ArcXe.kext` still initializes the GPU while WindowServer remains on Apple's software compositor.

### The bundle inside Apple's processes

When `ArcXeAccelerator` is published, processes that initialize Metal (WindowServer, Finder, Dock, ControlCenter, etc.) load `ArcXeMTLDriver.bundle`. For every non-allowlisted process, the gate returns `nil` immediately without touching files (never blocking on FIFOs or writing traces), leaving Apple's processes unaffected.

---

## 11. Performance

Hot-path optimization spans every layer of the stack:

| Layer | Optimization | Effect |
|---|---|---|
| **Kernel (`ArcXe.kext`)** | `low-latency=2` default GuC SLPC hint | Immediate ramp to 2400 MHz under load; drops to 600–700 MHz idle |
| **Kernel (`ArcXe.kext`)** | Kernel-side page-table mirror + batched GuC TLB invalidation + per-VM `bind_gen` lazy invalidation | Eliminates slow BAR2 reads and redundant synchronous GuC round-trips |
| **Kernel (`ArcXe.kext`)** | Waiter-guarded `IOLockWakeup` + bounded 65 µs adaptive syncobj spin + stack fast paths (`xe_sync`/`xe_exec`/`xe_vm`) | Cuts unnecessary wakeups, sleep latency, and per-submit heap churn |
| **Mesa ANV (`anv/`)** | Bounded idle LRU BO mmap view cache (`intel_arcxe.c`) | Reduces steady-state `map-64k`/`map-4m` to **0.0 µs** (beats Linux `i915` 12.5–15.6 µs) |
| **Mesa ANV (`anv/`)** | Darwin futex `simple_mtx` (`os_sync_wait_on_address`) | Brings 4-thread contention to **96% of Linux** |
| **Mesa ANV (`anv/`)** | Bounded idle slab-parent BO cache (`anv_slab_bo.c`) | Cuts `alloc-buf-hv` to **0.3 µs** and `alloc-tex` to **1.3 µs** |
| **Metal (`metal/`)** | Recycled command/descriptor pools, dynamic storage buffer offsets, cached pipeline lookups, stage-bind dedup, async image setup, pooled upload/readback staging buffers, HiZ depth/stencil layout, in-process `VkPipelineCache`, deferred batched setup queue, shared buffer recycle pool, descriptor set cache | Cuts draw encode time dramatically; reaches **~1,795 kdraws/s** Metal and **~6,555 fps** frame cadence; `depth` **573–744 Gpixel/s** and `fill` **100–104 Gpixel/s** exceed Linux |
| **Display (`ArcXe.kext` / `ArcXeFB`)** | Zero-copy page flip (`display-flip=1`), Tile4 scanout, hardware display IRQs, AMD custom Fix PAT write-combining | Eliminates per-frame CPU copies and linear framebuffer stalls |

### Remaining OS-level bounds

- **Synchronous single-submit latency (`submit`):** macOS **113 µs** (Vulkan) / **129 µs** (Metal) vs. Linux **78 µs**—dominated by XNU Mach IPC and scheduler wake overhead. Pipelined submission (`submit-q`) already matches Linux (**24.8 µs** vs. **24.5 µs**).
- **CPU draw encoding (`draws`, `state`):** Kernel time is already *lower* on macOS (**0.123 ms** vs. **0.368–0.636 ms** sys on Linux); the remaining throughput delta is userspace CPU encode speed.
- **BAR2 window size:** Cards limited to 256 MiB BAR2 place overflow mappable buffers in system memory rather than directly mapped VRAM.
