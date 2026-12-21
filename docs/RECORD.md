# ArcXe verification and benchmarks

> [!NOTE]
> Current verification results, Metal feature coverage, and macOS vs. Linux performance benchmarks for ArcXe on Intel Arc A750 hardware. For installation instructions, see the [README](../README.md); for internals, see [HOW-IT-WORKS.md](HOW-IT-WORKS.md).

**Contents:** [Test environment](#test-environment) · [Verification matrix](#verification-matrix) · [Metal feature coverage](#metal-feature-coverage) · [Benchmarks: macOS vs. Linux](#benchmarks-macos-vs-linux) · [VideoToolbox throughput](#videotoolbox-throughput) · [Gallery](#gallery)

## Test environment

| Component | Configuration |
|---|---|
| **GPU** | Intel Arc A750 (DG2, `8086:56a1 rev 08`, 8 GiB VRAM, 256 MiB BAR2, GuC 70, HuC 7.10) |
| **Platform** | Ryzen 5 4500, 64 GiB RAM, 2560×1440@240 Hz DisplayPort monitor |
| **macOS stack** | macOS 26.7.3 (`25G342`), WindowServer Metal 3 compositor (`BootSet=M`), `display-flip=1`, `low-latency=2`, `media=1` |
| **Linux reference** | Fedora 45 (`i915` locked to 2400 MHz GT clock via `rps_min_freq_mhz` / `rps_max_freq_mhz`) |
| **Metal reference** | Apple M4 (used for value-for-value pixel and API comparison via `arcxe-metal --ref`) |

## Verification matrix

| Suite / Area | Command / Tool | Result | Notes |
|---|---|---|---|
| **Host unit tests** | `tests/run.sh` | **484,448 / 484,448 pass** (0 failed) | Simulated DG2 card, media, HuC, Metal plain-C headers (~30 s, no GPU needed) |
| **Kernel extensions** | `build/build_kexts.sh` | **0 errors, 0 warnings** | `ArcXe.kext` (742 KB) and `ArcXeFB.kext` (115 KB) for `x86_64` |
| **Base UAPI + Compute (`CCS0`)** | `arcxe-client` | **61 / 61 pass** (0 failed) | `RCS0`, `BCS0`, dedicated compute `CCS0` (`ComputeOffered=Yes`), isolation, error paths |
| **ANV UAPI sequence** | `arcxe-client --anv --anv-shared` | **68 / 68 pass** (0 failed) | 1,405 calls, 217 jobs; submit→fence best **59 µs**, mean **94 µs** (200 submits) |
| **Vulkan conformance (dEQP)** | `tests/cts/run_subset.sh` | **170,626 pass**, 82,017 unsupported, 3 non-driver | 252,646-case subset of Khronos VK-GL-CTS (`vulkan-cts-1.4.6.2`) |
| **Metal conformance** | `ARCXE_METAL_LENIENT=0 arcxe-metal --all` | **3,109 / 3,109 pass** (0 failed) | ~4.4 s; covers `bind`, `texture`, `raster`, `compute`, `blit`, `gaps`, `every`, `argbuf`, `caps`, `family`, `apps`, `metal3` |
| **Metal vs. Apple M4** | `tests/metal/compare.py` | **822 / 822 matching results** | 12,150,250 values: 767 byte-for-byte identical, 55 within tolerance, 0 failed |
| **Apple frameworks (broad)** | `tests/metal/run_broad.sh` | **473 / 481 agree** with Apple M4 | Core Image 239/244 (5 differ across OS CI versions), MPS 123/123, SceneKit 70/72 (cube/floor anisotropy), SpriteKit 41/42 (CPU outline scale) |
| **Compositor (`CARenderer`)** | `tests/metal/run_compositor.sh` | **225 / 225 pass** | 2560×1440 desktop layer trees, blur/backdrop filters, IOSurfaces, warm & cold shader caches |
| **SkyLight / CoreDisplay** | `tests/metal/run_server.sh` | **174 / 174 pass** | 307 SkyLight pipelines, CoreDisplay pipelines, cross-process shared events |
| **Browsers & WebKit** | `tests/browser/`, `tests/webkit/` | Pass | Chrome (WebGL/WebGL2/WebGPU/Canvas2D/control-flow) and WebKit GPU process (19/19 checks) |
| **VideoToolbox HW decode** | `arcxe-vt --metal-first --require-hardware --attachments` | **7 / 7 clips pass** (0 drops) | H.264 (720p/1080p/4K), HEVC (8/10-bit), AV1 (8/10-bit); VUI color attachments verified |
| **VideoToolbox encode→decode** | `arcxe-vtenc` + `arcxe-vt` | **3 / 3 codecs pass** (0 drops) | 1080p round-trips for H.264, HEVC, and AV1 (120/120 frames each) |
| **Concurrent 3-process soak** | Metal + VK bench + VT HEVC 10-bit | **0 errors, 0 hangs/resets** | Simultaneous `arcxe-metal --all` (3,109/3,109 in 2,720 ms), `arcxe-vk-bench` (2,487.6 kdraws/s), `arcxe-vt` HEVC 10-bit (71.7 fps) |
| **Display & health** | `ioreg` + sleep/wake | Clean | `ArcXeDisplayIrq Enabled=Yes`, `SwitchedOffStorm=No`, `ArcXeDeviceLost=0`, DPCD D3 display sleep/wake, 0 `trace.log` sandbox denials, 0 `isCompressed` selector warnings |

## Metal feature coverage

Verified through Metal's public loader against an Apple M4 reference device (except `Depth24Unorm_Stencil8` and 8× MSAA, which the A750 exposes directly).

| Area | Supported | Not supported |
|---|---|---|
| **Device & Families** | `Common1`, `Common2`, `Common3`, `Mac2`, `Metal3`; MSAA 1/2/4/8; `Depth24Unorm_Stencil8`; BC1–BC7; 32-bit float filtering & MSAA; RW textures tier 2; argument buffers tier 2; programmable sample positions; 1024 threads/threadgroup; up to 16 GiB max buffer query | Apple GPU families (`Apple1`+); sparse textures/heaps; barycentric coordinates; pull-model interpolation; hardware counters; dynamic libraries; vertex amplification; Metal 4 |
| **Queues & Sync** | Status, `error`, scheduled/completed handlers on dispatch queues (`setCompletionQueue:`), `enqueue`, GPU timestamps, multi-thread/multi-queue commits, plain & shared events (`encodeSignalEvent:` / `encodeWaitForEvent:`), cross-process event ports | Per-encoder failure attribution |
| **Fault Recovery** | Hung shader returns `MTLCommandBufferErrorTimeout` (5 s timer or firmware preemption ~0.65 s); subsequent submits return `MTLCommandBufferErrorAccessRevoked`; concurrent processes remain unaffected | Device recovery inside the same process |
| **Buffers & Heaps** | Shared, managed, private; `contents`; `newBufferWithBytesNoCopy:`; automatic & placement heaps; shared buffer recycle pool | Purgeable states; sparse heaps |
| **Textures & Formats** | 1D/1D-array/2D/2D-array/cube/cube-array/3D/2D-MS; mipmaps; zero-cleared allocation; partial `replaceRegion:`/`getBytes:`; level/slice/format views; swizzle; buffer-backed textures; texture buffers; IOSurface textures (GPU copy with seed tracking); HiZ depth/stencil layout; 64 pixel formats (8/16/32-bit R/RG/RGBA, A8, BGRA8, sRGB, RGB10A2/BGR10A2, RG11B10F, RGB9E5F, BC1–BC7, Depth16/32F, Stencil8, D24S8, D32FS8) | MSAA arrays; array of texture buffers; texture buffer inside argument buffer; ASTC/ETC2/EAC/PVRTC (hardware lacks them); packed 16-bit; R8/RG8 sRGB; extended-range & YUV Metal pixel formats; memoryless textures; kernel writes to sRGB textures |
| **Shaders & Archives** | `.metallib`, source, stitched libraries; vertex/fragment/kernel/mesh/object/post-tessellation functions; function constants; reflection; visible function tables; binary archives (pipeline cache tracking); on-disk translated shader cache + in-process `VkPipelineCache` | Dynamic libraries; function tables inside argument buffers; runtime-added functions to existing pipelines |
| **Arguments** | 31 buffers, 128 textures, 16 samplers/stage; inline bytes; texture arrays; argument buffers tier 2 (nested, indexed, GPU-written, `MTLArgumentEncoder`, `gpuResourceID`/`gpuAddress`) | Framebuffer fetch |
| **Render Pipeline** | 31 vertex attributes (53 formats, `supportsDynamicAttributeStride`, extended vertex formats); 8 MRT attachments with per-target blending & masks; alpha-to-coverage/one; tessellation (quad/triangle, pow2/fractional/integer, indexed/patch-index); mesh & object shaders; occlusion queries; depth/stencil states; programmable sample positions; render-pass memory barrier; descriptor set cache | Layered rendering without supported features; multiple viewports; parallel encoders; GPU-populated indirect command buffers; mesh point size/clip distance/narrow (half/short/byte) attributes; patch indirect draws |
| **Ray Tracing** | Acceleration structures (BLAS triangles/AABBs, TLAS instances), refit, compaction, ray queries (`intersector`, `intersection_query`) in compute & fragment stages | Custom intersection functions; motion blur; curves; GPU-written instance descriptors |
| **Compute & Blit** | Direct & indirect dispatch (`dispatchThreadgroups:`, `dispatchThreads:`); threadgroup memory; atomics; 32-thread SIMD groups (`simdgroup_barrier`); stage inputs; buffer/texture/MSAA copies; `fillBuffer:`; `generateMipmapsForTexture:`; `synchronizeResource:` | Stage input via index buffer; counters |
| **Drawables** | `CAMetalLayer` backed by IOSurface; `BGRA8Unorm` (+sRGB), `RGBA16Float`, `RGB10A2Unorm`, `BGR10A2Unorm`; presenting/presented handlers; fast resource loading (I/O queues) | Extended-range formats; schedule-time presentation wait on drawable shared event |

## Benchmarks: macOS vs. Linux

Measured on the same Arc A750 (Ryzen 5 4500, 64 GiB RAM, 256 MiB BAR2) using portable `tools/arcxe-vk-bench.c` and `tools/arcxe-bench.m` (30 timed frames after warmup, median reported). Linux `i915` is locked to 2400 MHz (`cur=2400 act=2400`); macOS uses default `low-latency=2` (drops to 600–700 MHz idle, ramps to 2400 MHz under load).

| Benchmark | macOS Vulkan (`arcxe-vk-bench`) | macOS Metal (`arcxe-bench`) | Linux `i915` @ 2400 MHz | Notes |
|---|---|---|---|---|
| `draws` (10k/pass) | **2,508.2 kdraws/s** (290 ns encode, 0.123 ms sys) | **1,794.5 kdraws/s** (364 ns encode) | 3,019.9 kdraws/s (207 ns, 0.368 ms sys) | Lower kernel time on macOS; gap is userspace CPU encode |
| `state` (pipeline+res/draw) | **965.8 kdraws/s** (0.123 ms sys) | **727.2 kdraws/s** | 1,125.4 kdraws/s (0.636 ms sys) | 86% of Linux Vulkan throughput |
| `fill` (64 blended layers, 1440p) | **104.0 Gpixel/s** | **99.7 Gpixel/s** | 93.5 Gpixel/s | Exceeds Linux |
| `depth` (front-to-back, 1440p) | **739.6–744.3 Gpixel/s** | **573.3 Gpixel/s** | 512.1 Gpixel/s | Exceeds Linux (HiZ active) |
| `geometry` | **4,541.3 Mtri/s** | **4,201.1 Mtri/s** | 3,896.4 Mtri/s | Exceeds Linux |
| `compute` | **445.9 Gsteps/s** (`CCS0`) | **415.5 Gsteps/s** | 282.8 Gsteps/s (graphics queue) | Dedicated `CCS0` queue on macOS |
| `compute-gflops` | **12,669.5 GFLOP/s** (`CCS0`) | — | 10,204.1 GFLOP/s (graphics queue) | Dedicated `CCS0` queue on macOS |
| `vram-bw` (64 MiB triad) | **334.2 GiB/s** | — | 316.1 GiB/s | Exceeds Linux |
| `submit` (sync round-trip) | **113.0 µs** | **128.6 µs** | 78.3 µs | Bound by XNU Mach IPC latency (~35 µs delta) |
| `submit-q` (500 queued) | **24.8 µs/commit** | **26.4 µs/commit** | 24.5 µs/commit | Matches Linux |
| `map-64k` / `map-4m` | **0.0 / 0.0 µs** | — | 12.5 / 15.6 µs | Bounded idle LRU BO mmap view cache |
| `alloc-buf-hv` (64 KiB) | **0.3 µs** | **57.5 µs** (incl. memset) | 51.2 µs | Idle slab-parent BO cache |
| `alloc-buf-dev` (64 KiB) | **0.2 µs** | — | 0.3 µs | Matches/beats Linux |
| `alloc-tex` (512×512) | **1.3 µs** | **3.4 µs** | 2.0 µs | Exceeds Linux |
| `multi-thread` (4×250 ops) | **22,313–22,531 ops/s** | — | 23,389 ops/s | 96% of Linux (Darwin futex `simple_mtx`) |
| `upload` (1024×1024 RGBA8) | **4,556–4,825 MiB/s** | **6,050 MiB/s** | 3,900 MiB/s | Exceeds Linux |
| `readback` (1024×1024 RGBA8) | **3,888 MiB/s** | **3,343 MiB/s** | 4,012 MiB/s | 97% of Linux |
| `frame` (200 draws, 1 in flight) | — | **6,555.4 fps** (0.099 ms best) | — | End-to-end Metal frame cadence |

### Key takeaways

- **GPU-bound throughput matches or exceeds Linux** across `fill`, `depth`, `geometry`, `compute`, `compute-gflops`, `vram-bw`, and `upload`.
- **Allocation and mapping overhead is lower than Linux** thanks to the bounded idle LRU BO mmap cache (`0.0 µs` map/unmap) and idle slab-parent BO cache.
- **Pipelined submission matches Linux** (`24.8 µs` vs. `24.5 µs/commit`). The remaining gap on synchronous single-submit `submit` (`113 µs` vs. `78 µs`) reflects XNU Mach IPC and scheduler wake overhead compared to Linux ioctl/futex paths.
- **Draw encoding (`draws`, `state`)** spends far less kernel time on macOS (`0.123 ms` vs. `0.368–0.636 ms` sys); the remaining gap is purely userspace CPU encode speed.

## VideoToolbox throughput

Measured on the Arc A750 with `media=1`, HuC loaded, `ANV_VIDEO_CODECS=all`, and `VT_CODECS=all` (0 dropped frames, 0 failed calls, VUI color metadata attachments verified):

### Hardware decode (`arcxe-vt --metal-first --require-hardware --attachments`)

| Codec | Resolution / Profile | Throughput |
|---|---|---|
| **H.264** | 1280×720 | **200.0 fps** |
| **H.264** | 1920×1080 | **100.1 fps** |
| **H.264** | 3840×2160 | **27.4 fps** |
| **HEVC** | 1920×1080 (8-bit) | **137.8 fps** |
| **HEVC** | 1920×1080 (10-bit) | **75.6 fps** |
| **AV1** | 1920×1080 (8-bit) | **130.7 fps** |
| **AV1** | 1920×1080 (10-bit) | **76.0 fps** |

### Hardware encode → decode round-trips (1920×1080)

| Codec | Encode | Decode |
|---|---|---|
| **H.264** | **91.7 fps** | **100.6 fps** |
| **HEVC** | **104.9 fps** | **119.2 fps** |
| **AV1** | **137.1 fps** | **113.9 fps** |

## Gallery

| Image | Description |
|---|---|
| [first-triangle-a750.png](first-triangle-a750.png) | First triangle rendered by Mesa ANV on an Arc A750 and read back from VRAM |
| [first-metal-triangle-a750.png](first-metal-triangle-a750.png) | Same triangle rendered through `ArcXeMTLDriver.bundle` and Metal |
