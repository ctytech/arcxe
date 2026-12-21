# ArcXe developer guide

> [!NOTE]
> Complete maintainer's reference for building, testing, installing, configuring, and troubleshooting ArcXe. All commands run from the repository root. For verification results and benchmarks, see [RECORD.md](RECORD.md); for architecture and macOS internals, see [HOW-IT-WORKS.md](HOW-IT-WORKS.md); for end-user installation, see the [README](../README.md).

**Contents:** [Repository map](#repository-map) · [Build and test](#build-and-test) · [Install from a checkout](#install-from-a-checkout) · [Configuration reference](#configuration-reference) · [Troubleshooting](#troubleshooting) · [Remaining engineering work](#remaining-engineering-work) · [Licence and credits](#licence-and-credits)

## Repository map

| Path | Purpose |
|---|---|
| `kexts/ArcXe/core/` | Core bring-up, memory, GuC/SLPC, engines (`RCS0`, `BCS0`, `CCS0`, `VCS0/2`, `VECS0/1`), HuC (`xe_heci.c`, `xe_huc.c`), display (`xe_display*.c`, `xe_dp.c`, `xe_hdmi.c`, `xe_gmbus.c`, `xe_edid.c`, `xe_vbt.c`), power (`xe_pm.c`), and `arcxe_bridge.c` in plain C following Linux `xe` |
| `kexts/ArcXe/os/xe_os.h` | OS abstraction called by `core/`: MMIO, PCI, DMA, memory mapping, firmware loading, tracing, user-space mapping, interrupts, timers, and page pinning |
| `kexts/ArcXe/os-xnu.cpp`, `ArcXe.cpp` | XNU implementation of `xe_os.h`, IOKit driver, `ArcXeUserClient`, display pipe, AGDC object, and `sysctl` controls |
| `kexts/ArcXe/arcxe_uapi.h` | User-space UAPI (Linux `xe_drm.h`/`drm.h` plus ArcXe map, unmap, and clock calls) |
| `kexts/ArcXe/arcxe_*.h` | Plain-C helpers shared with host tests: `arcxe_guard.h` (config, trace, boot guard), `arcxe_iomap.h`, `arcxe_metal.h`, `arcxe_pipe.h`, `arcxe_boot.h`, `arcxe_bridge.h`, `arcxe_hotplug.h` |
| `kexts/ArcXe/compat/`, `vendor/linux/` | Minimal Linux compat shims and unmodified Linux kernel headers (`build/sync_linux_headers.sh`) |
| `kexts/ArcXeFB/` | `ArcXeFB.kext` (`ArcXeIntelFramebuffer`): boot-console adoption, EDID/mode publication, HiDPI scaled modes (`arcxefb_modes.h`), geometry checks (`arcxefb_geom.h`), connector properties, and hardware cursor sharing |
| `anv/` | Mesa Intel ANV port: `MESA_BASE`, `WARNINGS`, `anv-macos.patch` (Darwin futex `simple_mtx`, idle slab-parent BO cache, Vulkan Video fixes), and `anv/arcxe/` (UAPI shim, bounded idle LRU BO mmap view cache, libdrm wrappers) |
| `metal/` | `ArcXeMTLDriver.bundle`: `ArcXeMTLDriver.m`, gate & allowlist (`arcxe_mtl_gate.h`, `arcxe_mtl_gate_file.h`), and `driver/` (`AXMDevice.m`, `AXMResources.m`, `AXMLibrary.m`, `AXMCommands.m`, `AXMArgument.m`, `AXMIndirect.m`, `AXMAccel.m`, `AXMFunctions.m`, `AXMArchive.m`, `axm_vk.c`, `axm_translate.m`, `axm_store.m`, `axm_pipe.c`, `shaders/`, and plain-C headers `axm_formats.h`, `axm_spirv.h`, `axm_bind.h`, `axm_heap.h`, `axm_argbuf.h`, `axm_mtlb.h`, `axm_surface.h`, `axm_events.h`, `axm_store.h`, `axm_tess.h`, `axm_mesh.h`) |
| `translator/` | `metal2vulkan` AIR→SPIR-V shader translator (**LGPL-3.0-or-later**; modifications recorded in `NOTICE`) |
| `video/` | `ArcXeVideo.bundle`: `vt_abi.h`, `ArcXeVideoRegister.c` (in-process registration), `ArcXeVideoDecoder.c`, `ArcXeVideoEncoder.c`, `arcxe_video_common.c` (FFmpeg Vulkan Video backend with VUI color metadata propagation) |
| `build/` | Build scripts: `build_kexts.sh`, `anv_toolchain.sh`, `build_anv.sh`, `build_translator.sh`, `build_vt.sh`, `build_metal.sh`, `build_metal_tests.sh`, `build_deqp.sh`, `make_release.sh`, `sync_linux_headers.sh` |
| `package/` | Installer scripts: `install.sh`, `install_metal.sh`, `uninstall.sh`, `fw_fetch.sh`, `huc_fetch.sh`, `fw_pins.txt` |
| `tests/host/` | Register-level DG2 simulator, mock OS layer, fault-injection sweeps, and plain-C host tests (`test_metal*.h`, `test_media.h`, `test_huc.h`, `spirv_probe*.h`, `metallib_probe.h`) |
| `tests/metal/`, `tests/cts/`, `tests/video/`, `tests/browser/`, `tests/webkit/` | Hardware regression suites: Metal conformance/comparison/window/compositor/server/pipe scripts, Khronos dEQP runner, video decode/encode/VT scripts, Chrome CDP suite, WebKit GPU sandbox suite |
| `tools/` | Test, diagnostic, and benchmark binaries: `arcxe-client.c`, `arcxe-anv.h`, `arcxe-vk.c`, `arcxe-vk-bench.c`, `arcxe-vk-bench-shaders.sh`, `arcxe-vk-icd-shim.c`, `arcxe-metal.m` (+ `tools/metal/`), `arcxe-bench.m`, `arcxe-xlate.m`, `arcxe-vt.m`, `arcxe-vtenc.m`, `arcxe-webkit.m`, `arcxe-displays.c`, `arcxe-modes.c`, `arcxe-regid.m`, `arcxe-kernel.m`, `arcxe-gate-probe.m`, `arcxe-layer-test.c`, `arcxe-rehearse.c`, `arcxe-report.sh`, `arcxe-soak.sh`, `arcxe-bringup.sh`, `vm-restart.sh` |
| `licenses/` | Third-party license texts (Mesa, LGPL-3.0, GPL-3.0, Rust crates) |

## Build and test

Only the Xcode Command Line Tools are required to run host tests and build both kexts (works on Apple silicon too; output is `x86_64`).

### Host tests and kexts

```bash
# Simulated DG2 card + plain-C Metal/media/HuC tests (484,448 checks, ~30 s, no GPU needed)
tests/run.sh

# Build ArcXe.kext and ArcXeFB.kext -> out/kexts/ (0 errors, 0 warnings)
build/build_kexts.sh
```

`tests/run.sh` accepts an optional path to a real `dg2_guc_70.bin` firmware file (or picks it up from `tests/host/fw/`) to run additional firmware image checks.

### Mesa's Vulkan driver

```bash
build/anv_toolchain.sh out/mesa-toolchain fetch   # ~1.6 GB download
build/anv_toolchain.sh out/mesa-toolchain build   # ~9 GB unpacked
git clone --depth 1 --branch mesa-26.3.0-rc3 https://gitlab.freedesktop.org/mesa/mesa.git out/mesa-src/mesa

# Default codecs (AV1/VP9, used for release archives):
build/build_anv.sh out/mesa-src/mesa out/mesa-toolchain out/anv-release

# All video codecs (H.264, H.265, AV1):
ANV_VIDEO_CODECS=all build/build_anv.sh out/mesa-src/mesa out/mesa-toolchain out/anv-video
```

- Output: `out/anv-release/libvulkan_intel.dylib` (~32.8 MB, `x86_64`, warning ceiling enforced via `anv/WARNINGS`).
- Set `ANV_DEBUG_BUILD=1` for an assertion-enabled build.
- Build and run the standalone Vulkan smoke test (`tools/arcxe-vk.c`):

```bash
clang -arch x86_64 -O2 -Wall -Iout/mesa-src/mesa/include tools/arcxe-vk.c -o out/anv/arcxe-vk
sudo out/anv/arcxe-vk -v   # supports --ppm, --frames, --loop, --die-mid, --hang
```

### Shader translator, VideoToolbox, and Metal bundle

1. **Shader translator** (uses local `rustup` toolchain; downloads crates and `x86_64` stdlib into `out/rust` when `fetch` is passed):

   ```bash
   build/build_translator.sh out/rust out/translator fetch
   ```

2. **VideoToolbox bundle** (requires `ffmpeg-8.0.tar.xz` in `out/ffmpeg/` or `FFMPEG_TARBALL`, plus `VULKAN_HEADERS` if not adjacent to Mesa):

   ```bash
   # All codecs (H.264, H.265, AV1):
   VT_CODECS=all build/build_vt.sh out/anv-video/libvulkan_intel.dylib out/vt

   # Release codec policy (AV1 only):
   VT_CODECS=av1 build/build_vt.sh out/anv-release/libvulkan_intel.dylib out/vt
   ```

   Produces `out/vt/ArcXeVideo.bundle`, `out/vt/arcxe-vt`, and `out/vt/arcxe-vtenc`.

3. **Metal driver bundle** (ad hoc signed, ~90 MB with translator + VideoToolbox):

   ```bash
   TRANSLATOR=out/translator/libnvmtl_translate.dylib \
   VIDEO=out/vt/ArcXeVideo.bundle \
   build/build_metal.sh out/anv-video/libvulkan_intel.dylib out/metal
   ```

   Also produces `out/metal/arcxe-xlate` (offline AIR→SPIR-V inspection tool).

4. **Metal test binaries**:

   ```bash
   build/build_metal_tests.sh
   ```

   Builds `arcxe-metal` / `arcxe-metal-ref` and `arcxe-bench` / `arcxe-bench-ref`.

5. **Release archive** (`build/make_release.sh`):

   ```bash
   build/make_release.sh out/kexts out/metal/ArcXeMTLDriver.bundle out/release
   ```

   Enforces that any bundled `ArcXeVideo.bundle` is built with `VT_CODECS=av1` (no H.264/H.265).

### Running Metal conformance and comparison tests

```bash
# Reference run on any Apple GPU Mac:
out/metal/arcxe-metal-ref --ref --all --record out/metal/ref.rec

# Conformance run on the Arc A750 (3,109 checks, ~4.4 s):
ARCXE_METAL_LENIENT=0 out/metal/arcxe-metal --all -v

# Compare card vs. Apple GPU records:
tests/metal/compare.py out/metal/ref.rec out/metal/card.rec
```

Key suite scripts (each runs on the target machine):

| Script / command | What it tests |
|---|---|
| `tests/metal/run_parts.sh <arcxe-metal> <arcxe-client> <arcxe-vk> [rec] [sec] [debug-bundle]` | Core Metal parts, frameworks, `CAMetalLayer`, lost-device handling, and optional Mesa-assert bundle |
| `tests/metal/run_broad.sh <arcxe-metal> <arcxe-client> <card-rec>` + `compare_broad.py` | Broad Apple framework coverage (`ci`, `mps`, `scenekit`, `spritekit`) |
| `tests/metal/run_compositor.sh <arcxe-metal> <arcxe-client> <card-rec>` + `compare_compositor.py` | Offscreen Core Animation `CARenderer` desktop trees at 2560×1440 (`--record`) |
| `tests/metal/run_server.sh <arcxe-metal> <arcxe-client> <card-rec>` | SkyLight/CoreDisplay pipelines, cross-process shared events, shader store, gate logs |
| `tests/metal/run_window.sh <arcxe-metal> <arcxe-client> <out> [mode] [opts]` | Live `CAMetalLayer`, `MTKView`, `SKView`, `SCNView` windows in the console login session |
| `tests/metal/publish_desktop.sh <sec> <arcxe-client>` | Temporarily publishes the accelerator service while monitoring desktop processes |
| `tests/metal/run_pipe.sh <arcxe-metal> <arcxe-client> off\|agdc\|pipe` | Display pipe and AGDC tests (for manual `pipe=1` testing) |

Useful Metal runtime environment variables:

| Variable | Effect |
|---|---|
| `ARCXE_METAL=0` / `1` | Force-disable or force-enable Metal device creation for one process |
| `ARCXE_METAL_LENIENT=0` | Return `nil` + error instead of silent empty pipelines when shader translation fails |
| `ARCXE_METAL_FAMILY=common1\|mac2\|metal3` | Override reported GPU family for one process |
| `ARCXE_METAL_SHADER_STORE=<dir>\|0` | Override or disable on-disk translated shader cache (`~/Library/Caches/ArcXe/shaders` default) |
| `ARCXE_METAL_SURFACE_SEED=0` | Disable IOSurface seed skip check (always re-copy surfaces) |
| `ARCXE_METAL_TRACE=1` | Log passes, draws, dispatches, copies, resources, and pipeline compile times |
| `ARCXE_METAL_VK_ERRORS=1` | Log Mesa Vulkan error strings |
| `ARCXE_METAL_DUMP=<dir>` | Dump compiled Metal libraries and refused LLVM IR files |

### Client UAPI and benchmarks

```bash
# Build arcxe-client (base UAPI + ANV sequence + CCS0 compute batch)
clang -O2 -Wall -Ikexts/ArcXe -Ivendor/linux/include/uapi/drm tools/arcxe-client.c \
  -framework IOKit -framework CoreFoundation -o out/arcxe-client

sudo out/arcxe-client                  # 61/61 checks (base + CCS0 compute)
sudo out/arcxe-client --anv --anv-shared  # 68/68 checks (ANV submission sequence)

# Portable Vulkan benchmark (runs identically on macOS ArcXe and Linux i915)
tools/arcxe-vk-bench-shaders.sh        # regenerate SPIR-V header if shaders change
clang -O2 -Wall -Iout/mesa-src/mesa/include tools/arcxe-vk-bench.c -o out/arcxe-vk-bench
./out/arcxe-vk-bench                   # or --only <test>

# Metal benchmark (built by build/build_metal_tests.sh)
./out/metal/arcxe-bench
```

`arcxe-client` flags: `--hang`, `--hang-noarb`, `--hang-alone`, `--fault`, `--leak`, `--die-waiting`, `--gap <us>`, `--srm <reg,...>`, `--srm-copy`, `--lri <reg=val,...>`, `--anv-frames <n>`, `--anv-loop <n>`, `--anv-hold`, `--anv-die-waiting`.

### A browser

Browser GPU-process checks run from the development Mac over Chrome DevTools Protocol (`tests/browser/`, Node 22, no npm packages). The target machine needs `sudo package/install.sh --desktop --apps`, a logged-in console user, and passwordless `sudo` over SSH.

```bash
tests/browser/chrome.sh user@machine user
ssh -f -N -L 9333:127.0.0.1:9333 user@machine
node tests/browser/cdp.mjs gpu
```

Run individual rendering checks:

```bash
node tests/browser/cdp.mjs eval about:blank "$(cat tests/browser/webgl.js)"
node tests/browser/cdp.mjs eval https://example.com/ "$(cat tests/browser/webgpu.js)"
node tests/browser/cdp.mjs eval about:blank "$(cat tests/browser/canvas2d.js)"
node tests/browser/cdp.mjs eval about:blank "$(cat tests/browser/control-flow.js)"
```

Run Khronos WebGL conformance suites (pass `--disable-dump-without-crashing-on-angle-portability-messages` for WebGL 2):

```bash
tests/browser/chrome.sh user@machine user 12 -- --disable-dump-without-crashing-on-angle-portability-messages
node tests/browser/conformance.mjs 1.0.4 60 out/webgl-1.0.4.json
node tests/browser/conformance.mjs 2.0.1 90 out/webgl-2-only.json conformance2
```

For debugging shader translation or sandbox denials, start Chrome with `--enable-sandbox-logging`, `ARCXE_METAL_VK_ERRORS=1`, `ARCXE_METAL_LENIENT=0`, or `ARCXE_METAL_DUMP=/tmp/dump`.

### WebKit

Copy `tests/webkit/*`, `arcxe-webkit`, `arcxe-metal`, and `tests/browser/{webgl,webgpu,canvas2d}.js` to a target machine installed with `--webkit`, then run as the logged-in user:

```bash
./webkit.sh ./arcxe-webkit canvas2d.js webgl.js webgpu.js
./gpu-sandbox.sh ./arcxe-metal --all      # replay inside WebKit's GPU sandbox profile
```

### Video engines and VideoToolbox

Build the loader shim alongside `libvulkan_intel.dylib` for Vulkan Video tools (e.g., FFmpeg compiled with `--enable-vulkan`):

```bash
clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -Wall -dynamiclib \
  tools/arcxe-vk-icd-shim.c -o out/video/libvulkan.1.dylib
cp out/video/libvulkan.1.dylib out/video/libvulkan.dylib
```

With `media=1` and HuC loaded (`sysctl debug.arcxe_media` reports `offered, HuC`):

```bash
# Vulkan Video direct (set ANV_DEBUG=video-decode,video-encode for FFmpeg)
tests/video/make_clips.sh <clips-dir> <ref-ffmpeg>
tests/video/decode.sh <vk-ffmpeg> <ref-ffmpeg> <driver-dir> <clips-dir>/*.mp4
tests/video/encode.sh <vk-ffmpeg> <ref-ffmpeg> <driver-dir> <clips-dir>/raw_1080p.nut

# VideoToolbox (pass 'installed' instead of bundle path to test installed Metal bundle)
tests/video/vt.sh <arcxe-vt> installed <clips-dir>/*.mp4
tests/video/vt_encode.sh <arcxe-vtenc> installed <ref-ffmpeg> <clips-dir>/h264_*.mp4 <clips-dir>/hevc_main10_1080p.mp4
```

VideoToolbox environment controls: `ARCXE_VIDEO_LOG=1|2`, `ARCXE_VIDEO_DECODER=0`, `ARCXE_VIDEO_ENCODER=0`, `ARCXE_VIDEO_DRIVER=<dylib>`, and system-wide kill switch `/Library/GPUBundles/ArcXeVideo.off`. CLI tools without Metal can preload registration via `DYLD_INSERT_LIBRARIES=<bundle>/Contents/MacOS/ArcXeVideoRegister`.

### Khronos Vulkan conformance (dEQP)

```bash
build/build_deqp.sh out/mesa-toolchain out/deqp fetch
build/build_deqp.sh out/mesa-toolchain out/deqp build
build/build_deqp.sh out/mesa-toolchain out/deqp pack
```

Copy `out/deqp/pack` and `libvulkan_intel.dylib` to the target machine:

```bash
tests/cts/run_subset.sh out/deqp/pack out/deqp/results
python3 tests/cts/summarize.py out/deqp/results --fails out/deqp/results/fails.tsv
```

Set `CTS_JOBS=<n>` to run parallel `deqp-vk` processes.

## Install from a checkout

Ensure OpenCore satisfies the [README requirements](../README.md#requirements) (BAR2 < 4 GiB, `DisableIoMapper = true`, `SecureBootModel = Disabled`, `csr-active-config` = `03080000`, `amfi_get_out_of_my_way=0x1`, `arcxefb=1` on bare metal or `arcxefb=2` in a VM, `gfxrst=4` with WhateverGreen).

```bash
sudo package/install.sh --desktop --dry
sudo package/install.sh --desktop [--video] [--apps [--all] [--webkit]] [--allow <name>]... [--deny <name>]...
```

Additional installer flags: `--kexts <dir>`, `--bundle <dir>`, `--with-fb` (installs `ArcXeFB.kext` without `--desktop`), `--firmware <file>`, `--no-firmware`. Use `sudo package/install_metal.sh` to swap or update only the Metal bundle and allowlist, and `sudo package/uninstall.sh` to remove ArcXe cleanly.

`tools/arcxe-bringup.sh <key=val>...` writes `/Library/ArcXe/config`, triggers a manual bring-up, and prints the result.

## Configuration reference

`/Library/ArcXe/config` holds root-owned `key=value` lines read on every bring-up without modifying OpenCore.

### Boot arguments

| Boot argument | Effect |
|---|---|
| `-arcxeoff` | Prevents both `ArcXe.kext` and `ArcXeFB.kext` from attaching |
| `arcxe=<0..8>` | Default bring-up level when `/Library/ArcXe/config` omits `level=` |
| `-arcxenoguard` | Ignores the incomplete-boot guard in `/Library/ArcXe/trace.log` |
| `arcxefb=1` | Adopts the card's own firmware-lit framebuffer (bare metal) |
| `arcxefb=2` | Also adopts a boot console on an emulated adapter (virtual machines) |
| `arcxefb10bit=1` | Opt-in 10-bit SDR framebuffer (`XRGB2101010`; default is 8-bit `XRGB8888`) |
| `arcxefbscale=0` | Disables HiDPI / scaled display modes |
| `arcxefbcursor=0` | Disables the hardware cursor plane (falls back to IOFramebuffer software cursor) |
| `arcxefb-engine-ms=<n>` | Overrides wait timeout for reading the firmware display pipe at early probe |

### Core, power, desktop, and video keys

| Key | Default | Effect |
|---|---|---|
| `level=<0..8>` | `1` | Bring-up level: `1` identify/read-only, `2` GuC hwconfig, `3` render batch, `4` VRAM & VM bind, `5` copy engine (`BCS0`), `6` user client UAPI, `7` MSI interrupts, `8` workarounds, MOCS, SLPC, job timer, and `CCS0` compute |
| `auto=<0\|1>` | `1` | `0` waits for `sudo sysctl debug.arcxe_run=1` instead of running at boot |
| `boot-settle-ms=<n>` | `20000` | Delay before first GPU access at boot (`install.sh --desktop` writes `2000`) |
| `desktop=<0\|1>` | `0` | Enables persistent WindowServer GPU compositing and display pipe (pauses after two consecutive early exits until `/Library/ArcXe/desktop-guard` is removed) |
| `desktop-family=<1\|2\|3>` | `3` | GPU family reported to WindowServer (`3` = `Metal3`, `2` = `Mac2`, `1` = `Common1`) |
| `low-latency=<0\|1\|2>` | `2` | GuC SLPC hint: `2` ramps all client queues immediately to max clock under load (drops to idle clock when quiet), `1` only for queues requesting the hint, `0` disabled |
| `media=<0\|1>` | `0` | Enables video engines (`VCS0/2`, `VECS0/1`) and loads HuC firmware (`/Library/ArcXe/firmware/i915/dg2_huc_gsc.bin`) over GSC/HECI |
| `media-no-huc=1` | `0` | Enables video engines without loading HuC |
| `client-any-user=<0\|1>` | `0` | `1` allows non-root processes to open `ArcXeUserClient` |
| `client-sysmem-mb=<n>` | `1024` | Wired system memory cap across all clients (`--all` sets a quarter of RAM, 1024–16384 MiB) |
| `client-job-timeout-ms=<n>` | `5000` | Timeout before revoking a hung client context |
| `clients=0` | `1` | Runs internal client self-test without serving external processes |
| `metal=1` / `pipe=1` | `0` | Permits manual `debug.arcxe_metal` / `debug.arcxe_agdc` publishing after a manual bring-up |
| `pc-gucrc=1` | `0` | Hands RC6 control to GuC instead of preserving firmware RC6 state |
| `no-slpc=1` | `0` | Skips GuC SLPC frequency control |
| `pc-wait-ms=<n>` | `5` | Wait timeout for GuC SLPC startup acknowledgement |

### Display and multi-head keys

| Key | Effect |
|---|---|
| `display=1` | Enables driver-driven mode setting (standalone for unlit VM GPUs; combine with `display-takeover=1` on bare metal) |
| `display-takeover=1` | Re-lights firmware-lit pipe in place without disturbing desktop memory |
| `display-modes=1` | Publishes EDID, resolutions, refresh rates, and HiDPI scaled modes to `ArcXeFB` |
| `display-heads=<1..4>` | Enables 1–4 simultaneous heads (pipe A, C, D, B; DisplayPort assigned before HDMI; reserves 1 DBuf slice on pipe A when set to 4) |
| `display-place-mb=<32..64>` | VRAM reserved per additional head (default 32 MiB; 64 MiB when BAR2 ≥ 1 GiB and fits within half of BAR2) |
| `display-hotplug=1` | Enables hot-plug handling (hardware HPD interrupt + polling fallback) |
| `display-flip=1` | Zero-copy page flip + hardware cursor plane (skips frame copy to scanout) |
| `display-force-port=<1..5>` | Forces HPD state high on port A/B/C/D/TC1 (fallback if pin stays low) |
| `display-mirror=1` | Copies emulated VM console framebuffer onto the card's physical output |
| `display-width`, `display-height`, `display-hz`, `display-bpc=10`, `display-port=<1..5>` | Overrides initial mode or connector for `display=1` |

<details>
<summary><b>Diagnostic, control, and experiment keys</b></summary>

| Key | Purpose |
|---|---|
| `busmaster=1`, `skip-pcode=1`, `settle-ms=<n>`, `fw-timeout-ms=<n>`, `stop-after=<n>` | Early bring-up experiments and stage stepping |
| `ggtt-batch=1`, `simple-ring=1`, `only-rcs=1`, `skip-reg-sr=1`, `skip-ct-probe=1`, `no-engine-check=1`, `keep-context=1`, `batch-timeout-ms=<n>`, `guc-log-level=<n>` | Level 3 submission experiments |
| `mem-big-mb=<n>`, `mem-no-inval=1`, `mem-no-scratch=1`, `mem-ro-batch=1`, `mem-keep=1` | Level 4 memory and TLB control tests |
| `mig-size-kb=<n>`, `mig-no-clear=1`, `mig-no-ccs=1`, `mig-no-identity=1`, `mig-no-lrc-regs=1` | Level 5 copy-engine experiments |
| `client-empty-lrc=1`, `client-no-fw=1` | Level 6 context isolation controls |
| `irq=0`, `irq-no-guc=1`, `irq-no-engine=1` | Level 7 interrupt controls |
| `wa-no-gt=1`, `wa-no-whitelist=1`, `wa-no-lrc=1`, `no-mocs=1`, `pc-no-start=1`, `no-job-timer=1`, `guc-regset-linux=1`, `st-go-on=1` | Level 8 register-state and reset controls |
| `media-no-irq=1`, `media-no-lrc=1` | Video engine negative controls |
| `watch-ms=<n>`, `watch-step-ms=<n>`, `watch-mmio=1` | Samples PCI config space changes before bring-up |
| `boot-aer=1\|2` | Logs (and with `2`, clears) PCIe AER status from root port to GPU |
| `boot-heartbeat-s=<n>` | Logs root-port PCIe link status periodically during the first `n` seconds (max 600) |
| `boot-rehearsal=1` | Binds boot-session pipe to `arcxe-rehearse` instead of WindowServer |
| `metal-at-boot=1`, `windowserver-at-boot=1`, `pipe-at-boot=1` | One-shot boot-session flags (removed after consumption) |

</details>

### Runtime `sysctl` controls

| `sysctl` | Read / Write behavior |
|---|---|
| `debug.arcxe_run` | Write `1` to run bring-up (when idle/not serving clients) |
| `debug.arcxe_freq` | Read current GT frequency in MHz (`0` = asleep); write `<MHz>` to set SLPC floor (`0` restores default) |
| `debug.arcxe_media` | Read video engine and HuC status (`offered, HuC` / `offered, no HuC`) and interrupt/context counts |
| `debug.arcxe_display` | Write commands (`on`, `off`, `detect`, `check`, `2560x1440@144`, `head=1..3`, `hotplug`, `unplug head=N`, `replug`, `force port=C`, `unforce port=C`, `mirror`, `takeover`, `modes`) |
| `debug.arcxe_metal` | With `metal=1`: publish accelerator service for `<seconds>` (`0` withdraws immediately) |
| `debug.arcxe_agdc` | With `pipe=1`: publish AGDC object for `<seconds>` (`0` withdraws immediately) |

## Troubleshooting

- **Trace and boot guard:** Every bring-up step is appended and flushed to `/Library/ArcXe/trace.log` before execution. If a boot freezes inside ArcXe, the last line identifies the exact step, and subsequent boots skip bring-up until `trace.log` is removed or `install.sh` runs again.
- **Isolating non-driver boot hangs:** Check empty diagnostic logs created at early boot:

  ```bash
  sudo ls -lT /var/db/diagnostics/Persist | awk '$5 == 0'
  ```

  Add `boot-heartbeat-s=120` or `boot-aer=1` to diagnose PCIe link drops.
- **Display mirroring recovery:** If System Settings triggers the macOS WindowServer cursor-manager crash when unmirroring an HDMI display, exit mirroring atomically with:

  ```bash
  arcxe-displays unmirror all
  ```

- **Full status dump:** Run `tools/arcxe-report.sh` (no root required) to inspect kext stage, `ArcXeEngines`, `ArcXeDisplayIrq`, `ArcXeInterrupts`, desktop acceleration checks, and active Metal client logs.
- **Emergency bypass:** Boot with `-arcxeoff` (disables ArcXe kexts) or `-x` (Safe Mode, disables all third-party kexts).

## Remaining engineering work

1. **Memory & BAR2:** VRAM eviction to system memory under pressure (including compression metadata save/restore), interval-tree VM mapping lookups for very high mapping counts, atomic `MAP` replacement without transient unmap windows, and BAR2 ≥ 4 GiB support.
2. **Hardware & OS coverage:** Validation on non-A750 DG2 SKUs (A770, A580, A380, A310, Pro, mobile), Intel host CPUs, and macOS 15.
3. **Kernel recovery & submission:** Full GT reset recovery of workarounds/whitelists/MOCS without wedging, interrupt-driven HECI polling, asynchronous HuC load off the main bring-up thread, and dynamic GuC queue scheduling.
4. **Display:** HDMI audio, HDMI 2.1 FRL, VRR/Adaptive Sync, HDR display output, seamless GOP fast-boot takeover without a brief dark mode set, and native display mode setting inside VMs (replacing `display-mirror=1`).
5. **Metal 3 & apps:** Custom ray-tracing intersection functions, GPU-populated indirect command buffers, dynamic libraries, sparse textures/heaps, hardware counters, barycentric coordinates, vertex amplification, mesh point-size/clip-distance/narrow attributes, ray-tracing motion/curves, and sRGB kernel image writes.
6. **Video:** Resolving VP9 decode job hangs, AV1 Vulkan B-frame bitstream ordering, multi-tile AV1 encoding, and broad verification in Safari, QuickTime, and AVFoundation exporters.
7. **System testing:** Extended multi-day daily-driver soak testing, hibernation, and sleep while active GPU/video workloads are running.

## Licence and credits

MIT (see [LICENSE](../LICENSE)), except `translator/` (**LGPL-3.0-or-later**, `translator/LICENSE`, changes listed in [NOTICE](../NOTICE)). Linux `xe`/`i915` logic and headers are MIT (Intel Corporation). Mesa modifications in `anv/` are MIT (`licenses/Mesa-license.rst`). Install/kext structure follows [nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver). See [NOTICE](../NOTICE).
