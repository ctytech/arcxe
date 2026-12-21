# ArcXe

**An Intel Arc A-series (DG2) graphics driver for macOS 26 on OpenCore x86_64 systems.**

ArcXe brings up DG2 GPUs in a kernel extension built on Linux `xe` logic, renders through Mesa ANV (Vulkan 1.4), exposes Metal 3 via an `IOAccelerator` driver bundle, accelerates video decode and encode through VideoToolbox, and drives up to four monitors with WindowServer GPU compositing.

> [!WARNING]
> **Development driver with system-wide security trade-offs.** Hardware verification covers the Intel Arc A750 (`8086:56a1`) on macOS 26. GPU-composited desktop acceleration requires relaxing System Integrity Protection (SIP) and disabling AMFI code-signature enforcement system-wide. Read [What it does to your system's security](#what-it-does-to-your-systems-security) and [Current limitations](#current-limitations) before installing.

[What works](#what-works) · [Limitations](#current-limitations) · [Security](#what-it-does-to-your-systems-security) · [Requirements](#requirements) · [Install](#install) · [Troubleshooting](#if-something-goes-wrong) · [Architecture](#how-it-is-put-together) · [Documentation](#documentation) · [Releases](https://github.com/ctytech/arcxe/releases/latest)

## Start here

| Goal | Start with | Next step |
|---|---|---|
| **Install on a test machine** | [What works](#what-works) · [Security](#what-it-does-to-your-systems-security) | [Requirements](#requirements) → [Install](#install) → [Verify](#check-that-it-works) → [Report results](CONTRIBUTING.md#reporting-a-test-result) |
| **Build or maintain ArcXe** | [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) | [docs/RECORD.md](docs/RECORD.md) · [docs/TEST-VM.md](docs/TEST-VM.md) |
| **Study the internals** | [Architecture](#how-it-is-put-together) | [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md#reading-paths) |

## What works

All rows below are verified on an Intel Arc A750 (`8086:56a1 rev 08`, 8 GiB VRAM, 256 MiB BAR2) running macOS 26.7.3.

| Area | Capabilities | Enabled by | Verification summary |
|---|---|---|---|
| **Kernel & Engines** | GuC/SLPC bring-up, `RCS0`, `BCS0`, dedicated compute `CCS0` (`ComputeOffered=Yes`), video engines (`VCS0/2`, `VECS0/1`), HuC via GSC/HECI, MSI & hardware display IRQs, Intel workarounds, MOCS | `--desktop` (`--video` for media/HuC) | 45+ self-test stages at boot; `arcxe-client` **61/61** |
| **Vulkan 1.4 (ANV)** | Mesa Intel ANV over `ArcXeUserClient`, graphics + transfer + dedicated compute (`CCS0`) queues, LRU BO mmap cache, Darwin futex `simple_mtx`, slab BO cache, Vulkan Video | `--desktop` (`--video` for video queues) | `arcxe-client --anv --anv-shared` **68/68**; dEQP subset **170,626** pass, **82,017** unsupported, **3** non-driver |
| **Metal 3 & Frameworks** | Families `Common1`–`Common3`, `Mac2`, `Metal3`; tessellation, mesh/object shaders, ray queries & BLAS/TLAS, function tables, binary archives, argument buffers tier 2, dynamic attribute stride, fast resource loading, HiZ, pipeline/descriptor/buffer caches | `--desktop` | `arcxe-metal --all` **3,109/3,109**; Core Image, MPS, SceneKit, SpriteKit, MetalKit verified against Apple GPU |
| **Desktop & Displays** | WindowServer Metal 3 compositor, zero-copy page flip, hardware cursor plane, DisplayPort & HDMI 2.0 (up to 4K@60 / 1440p@240 DP), up to **4 simultaneous monitors** (`display-heads=1..4`), HiDPI scaled modes, Tile4 scanout, opt-in 10-bit framebuffer (`arcxefb10bit=1`), hardware display IRQs (VBlank/Flip/HPD), hot-plug | `--desktop` + [`display-*` keys](#display-settings) | `BootSet=M` on single and multi-monitor setups; zero sandbox denials |
| **Applications & Browsers** | Allowlist (`--apps`), system-wide opt-in (`--apps --all`, excluding `loginwindow` and `SecurityAgent`), Vulkan apps via MoltenVK, WebKit GPU process (`--webkit`: Safari, Mail, web views) | `--apps` / `--all` / `--webkit` | Chrome (WebGL/WebGL2/WebGPU/Canvas2D), WebKit web view, macOS apps, MoltenVK games |
| **VideoToolbox** | In-process hardware decode & encode for **AV1** (8/10-bit) in release archives, and **H.264 / H.265 / AV1** (8/10-bit) when built with `ANV_VIDEO_CODECS=all` & `VT_CODECS=all`; HuC CBR/VBR rate control; VUI color metadata propagation (`BT.709`, `BT.2020`, `HDR10 PQ`, `HLG`, `sRGB`, `SMPTE-C`, `BT.601`) | `--video` (`media=1`) | 7 decode clips & 3 codec encode→decode round-trips, 0 drops |
| **Power & Sleep** | Instant SLPC clock ramp (`low-latency=2` default, 2400 MHz under load, 600–700 MHz idle), display sleep/wake (DPCD D3 + relight with WindowServer intact), full system sleep/wake (state, GuC, HuC, display restore) | Always on | Verified idle clock drop, display sleep/wake, system sleep/wake |

Detailed test matrices and macOS vs. Linux benchmarks live in [docs/RECORD.md](docs/RECORD.md).

## Current limitations

- **Hardware & OS coverage:** Only the Arc A750 (`8086:56a1`) and macOS 26 have been tested on hardware. Other DG2 device IDs and macOS 15 are accepted by the kexts but remain untested.
- **Memory & BAR2:** There is no VRAM eviction to system memory when VRAM fills. Resizable BAR sizes ≥ 4 GiB are not supported; firmware BAR2 must be smaller than 4 GiB (e.g., 256 MiB or 1–2 GiB).
- **Display features:** No HDMI audio, no HDMI 2.1 FRL (HDMI 2.0 TMDS up to 600 MHz / 4K@60), no VRR/Adaptive Sync, and no HDR display output (10-bit SDR framebuffer is opt-in via `arcxefb10bit=1`).
- **macOS mirror-unmirror bug:** Connecting an HDMI display with a CTA block triggers macOS mirroring at login. Taking displays out of mirroring one at a time in System Settings can crash WindowServer's cursor manager; `arcxe-displays unmirror all` (`tools/arcxe-displays.c`) exits mirroring in one step without triggering the crash.
- **Last display protection:** With `display-hotplug=1`, unplugging the final connected monitor blanks its output without removing the display from macOS, preventing a WindowServer abort.
- **Metal 3 gaps:** No custom ray-tracing intersection functions, dynamic libraries, sparse textures/heaps, GPU-populated indirect command buffers, hardware counters, barycentric coordinates, vertex amplification, or Metal 4. Mesh shaders do not expose point size, clip distances, or half/short/byte attributes; ray tracing omits motion blur and curves.
- **Video:** VP9 decode is disabled due to a hardware/firmware job hang. VideoToolbox low-latency rate control (`EnableLowLatencyRateControl`) returns `-12902` on Macs without an Apple hardware encoder. Command-line tools that open a VideoToolbox session before touching Metal miss in-process registration on their first session. AV1 B-frames (`-bf 2`) in FFmpeg Vulkan encode produce incomplete streams (pass `-bf 0`).
- **Release codec policy:** Release archives bundle `VT_CODECS=av1` and default Mesa codecs (AV1 only). Build from source with `ANV_VIDEO_CODECS=all` and `VT_CODECS=all` to enable H.264 and H.265.

## What it does to your system's security

> [!CAUTION]
> **Dedicated test systems only.** Do not install ArcXe on a machine holding sensitive data or used for daily security-critical work.

| Setting | Why ArcXe needs it | System-wide effect |
|---|---|---|
| **Relaxed SIP** (`csr-active-config` with kext signing and filesystem protections off) | Kexts are not Apple-signed and install to `/Library/Extensions` | Unsigned kernel code can load; protected system locations can be modified |
| **AMFI enforcement disabled** (`amfi_get_out_of_my_way=0x1` or `amfi=0x80`) | `ArcXeMTLDriver.bundle` is ad hoc signed; WindowServer refuses non-platform libraries otherwise | Code signatures, library validation, and entitlements are no longer enforced for any process ([details](docs/HOW-IT-WORKS.md#the-security-question)) |
| **User-space GPU command submission** | Drives the GPU directly via `ArcXeUserClient` | The kext maps host physical addresses for the GPU and accepts command buffers from permitted processes |
| **`client-any-user=1` (with `--apps`)** | Allows non-root apps to open the GPU | `/Library/GPUBundles/ArcXeMTLDriver.allow` controls Metal device allocation only; any process can still open the kext user client directly |

Without `amfi_get_out_of_my_way=0x1`, the kexts still load and bring up the GPU, while WindowServer remains on Apple's software compositor.

## Requirements

| Requirement | Specification |
|---|---|
| **GPU** | Intel Arc A-series (DG2 / Alchemist, PCI `8086:5690–56bf`). Verified on Arc A750 |
| **BAR2 size** | **Must be < 4 GiB** when macOS boots. Disable Resizable BAR in BIOS or set OpenCore `Booter > Quirks > ResizeAppleGpuBars = 0`. On Proxmox, resize on the host ([docs/TEST-VM.md](docs/TEST-VM.md)) |
| **OS & Bootloader** | macOS 26 (`x86_64`) booted via OpenCore (macOS 15 accepted by kexts, untested) |
| **BIOS / UEFI** | Above 4G Decoding enabled; CSM disabled |
| **OpenCore settings** | `csr-active-config`: `03080000` (kext signing and filesystem protections off); `SecureBootModel = Disabled`; `DisableIoMapper = true`; no `-wegnoegpu` or `disable-gpu` properties |
| **Boot arguments** | `amfi_get_out_of_my_way=0x1` (AMFIPass does not replace this); `arcxefb=1` on bare metal (or `arcxefb=2` in a VM with an emulated console); `gfxrst=4` if WhateverGreen is loaded; optional `arcxefb10bit=1` for 10-bit SDR framebuffer |
| **AMD CPUs** | Custom "Fix PAT" kernel patch (see below) |
| **Building from source** | Command Line Tools for kexts/tests; additional Rust/Meson/FFmpeg toolchain for Mesa, translator, and Metal ([docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#build-and-test)) |

> [!IMPORTANT]
> **Add `boot-args` to `NVRAM > Delete`** (under the same GUID) in OpenCore. `NVRAM > Add` does not overwrite an existing `boot-args` entry. Verify what macOS received with `nvram boot-args`.

<details>
<summary><b>AMD processors: "Fix PAT" kernel patch</b></summary>

Standard AMD patch sets (Algrey's and Shaneee's) disable write-combining for GPU memory mappings, causing uncached frame writes when frames are copied to the framebuffer. Disable the existing "Fix PAT" patch and replace it with this one-byte variant so write-combining matches Intel behavior:

| `Kernel > Patch` key | Value |
|---|---|
| Identifier | `kernel` |
| MinKernel | `24.0.0` |
| MaxKernel | `25.99.99` |
| Find | `89C081E2FFFF00FF81CA000000000F30` |
| Mask | `FFFFFFFFFFFFFFFFFFFF00000000FFFF` |
| Replace | `89C0B806010700BA060101000F309090` |

With this patch, linear framebuffer copies drop from ~450 ms to ~5 ms per 2560×1440 frame on Ryzen systems.

</details>

## Install

From a [release archive](https://github.com/ctytech/arcxe/releases) or a built source checkout on the target machine:

1. **Dry run** (validates inputs and test-builds the Auxiliary Kernel Collection without modifying disk):

   ```bash
   sudo package/install.sh --desktop --dry
   ```

2. **Install**:

   ```bash
   sudo package/install.sh --desktop
   ```

   This backs up replaced files to `/Library/ArcXe/backup/`, installs `ArcXe.kext` and `ArcXeFB.kext` into `/Library/Extensions`, fetches Intel's GuC firmware into `/Library/ArcXe/firmware/`, installs `ArcXeMTLDriver.bundle` into `/Library/GPUBundles`, rebuilds the Auxiliary Kernel Collection, and writes the base `/Library/ArcXe/config`:

   ```ini
   level=8
   auto=1
   desktop=1
   boot-settle-ms=2000
   ```

3. **Update OpenCore** with the required [boot arguments](#requirements) (the installer does not edit your EFI) and reboot.
4. **Verify** with `tools/arcxe-report.sh` (see [Check that it works](#check-that-it-works)).

| Installer flag | Effect |
|---|---|
| `--desktop` | Installs both kexts, GuC firmware, Metal bundle, and enables WindowServer GPU compositing |
| `--video` | Enables `media=1` and fetches HuC firmware for hardware video engines and VideoToolbox |
| `--apps` | Sets `client-any-user=1` and allows `Google Chrome Helper*` to receive a Metal device |
| `--all` | With `--apps`: grants Metal to every process (`*`) except `loginwindow` and `SecurityAgent` |
| `--webkit` | With `--apps`: places the bundle where `com.apple.WebKit.GPU`'s sandbox allows loading (Safari, Mail, web views) |
| `--allow '<name>'` / `--deny '<name>'` | With `--apps`: adds or excludes a process name (trailing `*` prefix match supported) |
| `--dry` | Runs every check and test-builds the kernel collection without making changes |

> [!NOTE]
> `package/install.sh` rewrites `/Library/ArcXe/config`. Re-apply any custom [display settings](#display-settings) after reinstalling.

### Programs on the card

With `--desktop` alone, only WindowServer receives a Metal device. To accelerate user apps:

```bash
sudo package/install.sh --desktop --apps
```

This adds `client-any-user=1` to `/Library/ArcXe/config` and manages `/Library/GPUBundles/ArcXeMTLDriver.allow` (root-owned, read once per process when Metal initializes):

| Entry | Behavior |
|---|---|
| `Google Chrome Helper*` | Allows matching executable name prefix (matches Activity Monitor names) |
| `*` | Allows all processes (added by `--all`) |
| `!loginwindow` | Explicitly denies a process name or prefix (overrides `*`) |

To allow all apps except login/auth processes, plus WebKit (Safari, Mail, embedded web views) and hardware video:

```bash
sudo package/install.sh --desktop --video --apps --all --webkit
```

- **Chrome / Electron / MoltenVK:** Chrome reports hardware acceleration in `chrome://gpu` for compositing, rasterization, WebGL, WebGL2, and WebGPU. Vulkan apps using MoltenVK automatically run over ArcXe's Metal driver.
- **WebKit (`--webkit`):** Installs the bundle inside `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/ArcXe` (symlinked into `/Library/GPUBundles`) so `com.apple.WebKit.GPU`'s sandbox permits loading. **Re-run the installer after macOS updates** if the folder is cleared.
- **Troubleshooting a specific app:** Exclude it via `sudo package/install_metal.sh --bundle <bundle> --deny '<name>'`, or run it once with `ARCXE_METAL=0`.

### Display settings

Add optional keys to `/Library/ArcXe/config` and reboot to control mode setting, multi-head output, and zero-copy flipping:

| Key | Purpose | Requires |
|---|---|---|
| `display=1` | Enables driver-driven mode setting on bare metal or VMs | Base install |
| `display-takeover=1` | Takes over firmware-initialized display pipe without disturbing desktop memory | `display=1` |
| `display-modes=1` | Publishes EDID, resolutions, refresh rates, and HiDPI scaled modes to macOS | `display-takeover=1` |
| `display-heads=2` / `3` / `4` | Brings up 2, 3, or 4 simultaneous monitors (DisplayPort first, then HDMI) | `display-modes=1` |
| `display-hotplug=1` | Detects monitor connect/disconnect events (hardware HPD IRQ + polling fallback) | `display-modes=1` |
| `display-flip=1` | Zero-copy page flip + hardware cursor plane (skips frame copy to scanout) | `display-takeover=1`, `desktop=1` |
| `display-force-port=<1..5>` | Forces hot-plug state high for port A/B/C/D/TC1 (fallback if HPD pin stays low) | `display=1` |
| `display-place-mb=<32..64>` | Allocates VRAM per additional monitor (64 MiB allows 5120×2880 if BAR2 permits) | `display-heads>=2` |
| `desktop-family=1\|2\|3` | Overrides WindowServer GPU family (`3` = Metal3 default, `2` = Mac2, `1` = Common1) | `desktop=1` |
| `display-mirror=1` | Copies emulated VM console framebuffer onto the card's physical output | `display=1` |

Typical bare-metal multi-monitor config:

```ini
display=1
display-takeover=1
display-modes=1
display-flip=1
display-hotplug=1
display-heads=2
```

For an opt-in **10-bit SDR framebuffer** (`XRGB2101010`), add `arcxefb10bit=1` to OpenCore `boot-args`.

> [!WARNING]
> If the initial mode set during `display-takeover=1` fails twice, the display stays dark until reboot. Remove the `display-*` lines over SSH and restart to recover.

Full key documentation and runtime `sysctl` controls are in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#configuration-reference).

### Check that it works

```bash
tools/arcxe-report.sh
```

```bash
/usr/bin/log show --last 10m --predicate 'process == "WindowServer" AND eventMessage CONTAINS "BootSet"'
```

- `BootSet=M` confirms WindowServer is compositing with Metal on ArcXe (`BootSet=S` means software compositor).
- `sysctl debug.arcxe_freq` reads the current GT clock (typically 600–700 MHz idle, ramping to 2400 MHz under load).
- `ioreg -r -c ArcXe` inspects `ArcXeEngines` (`ComputeOffered = Yes`), `ArcXeDisplayIrq` (`Enabled = Yes`), and `ArcXeDeviceLost`.

### Uninstall

```bash
sudo package/uninstall.sh
```

Removes both kexts, rebuilds the Auxiliary Kernel Collection, and removes the firmware and Metal bundle (leaving `/Library/ArcXe/backup` intact).

## If something goes wrong

| Symptom | Resolution |
|---|---|
| **Desktop stays on software (`BootSet=S`)** | Check `tools/arcxe-report.sh` ("desktop acceleration") and verify `nvram boot-args` matches [Requirements](#requirements) |
| **Slow repainting / tearing** | Verify `display-flip=1` is active; on AMD CPUs, confirm the [Fix PAT](#requirements) kernel patch is applied |
| **WindowServer restarts to login** | Check `/Library/Logs/DiagnosticReports` for `WindowServer`. After two consecutive early exits (< 20 s), `desktop=1` pauses until `/Library/ArcXe/desktop-guard` is removed |
| **Cursor missing or corrupted** | Add `arcxefbcursor=0` to `boot-args` to isolate hardware cursor plane vs. software cursor |
| **App renders incorrectly** | Check `log show --last 10m --predicate 'eventMessage CONTAINS "ArcXeMTL"'`. Deny the app (`--deny`) or launch with `ARCXE_METAL=0` |
| **Chrome shows "Software only"** | Verify `client-any-user=1`, reboot, and inspect `tools/arcxe-report.sh` ("programs on the card") |
| **No Metal device after macOS update (`--webkit`)** | Re-run `sudo package/install.sh` with `--webkit` to repopulate the CoreTypes firmlink directory |
| **Boot hang** | Read the tail of `/Library/ArcXe/trace.log` (flushed before each step). Boot guard stops retrying after an incomplete boot until `trace.log` is cleared |

Quick disable options:

| Scope | Action |
|---|---|
| Current boot (Metal service off) | `sudo sysctl debug.arcxe_metal=0` |
| Future boots (keep kexts loaded) | Set `desktop=0` or `level=0` in `/Library/ArcXe/config` |
| Disable both kexts for one boot | Boot argument `-arcxeoff` |
| Disable all third-party kexts | Safe mode (`-x`) |

## How it is put together

```mermaid
flowchart TD
    WS["WindowServer & User Applications"]
    subgraph user["User Space"]
        MF["Metal.framework & CoreMedia / VideoToolbox"]
        MB["ArcXeMTLDriver.bundle (metal/)"]
        TR["Shader Translator (AIR to SPIR-V, translator/)"]
        VT["ArcXeVideo.bundle (video/, FFmpeg Vulkan Video)"]
        ANV["Mesa ANV Vulkan 1.4 (libvulkan_intel.dylib, anv/)"]
    end
    subgraph kernel["Kernel Space"]
        UC["ArcXeUserClient (UAPI & Sync)"]
        DP["Display Pipe (IOPresentment & AGDC)"]
        AX["ArcXe.kext (core/: GuC/SLPC, RCS0/BCS0/CCS0/VCS/VECS, HuC, Display IRQs)"]
        FB["ArcXeFB.kext (IOFramebuffer, Modes, HiDPI, Cursor)"]
    end
    GPU[("Intel Arc DG2 GPU")]

    WS --> MF
    MF --> MB
    MB -->|AIR| TR
    MB -->|Vulkan| ANV
    MB -.->|in-process reg| VT
    VT -->|Vulkan Video| ANV
    ANV --> UC --> AX --> GPU
    WS -->|IOPresentment| DP --> AX
    WS -->|Displays & Modes| FB
    FB -.->|Mode sets & Cursor| AX
```

- **Rendering & compute:** Metal calls go through `ArcXeMTLDriver.bundle` (AIR→SPIR-V translation via `translator/`, cached on disk and in-process) into Mesa ANV (`libvulkan_intel.dylib`), which talks to `ArcXe.kext` over `ArcXeUserClient`.
- **Video:** `ArcXeVideo.bundle` registers in-process VideoToolbox hardware decoders and encoders backed by FFmpeg's Vulkan Video pipeline and the card's `VCS`/`VECS` engines with HuC rate control.
- **Display:** `IOPresentment` hands composited frames to the display pipe (zero-copy page flip via `display-flip=1` or linear copy). `ArcXeFB.kext` exposes displays, EDIDs, HiDPI modes, connector metadata, and hardware cursor updates to macOS.

For the full file map, see [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#repository-map).

## Build and test

```bash
# Run host simulation and unit tests (484,448 checks, no GPU required)
tests/run.sh

# Build ArcXe.kext and ArcXeFB.kext -> out/kexts/
build/build_kexts.sh
```

Instructions for building Mesa ANV, the shader translator, VideoToolbox, the Metal bundle, and release archives are in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#build-and-test).

## Documentation

| Document | Audience | Contents |
|---|---|---|
| [CONTRIBUTING.md](CONTRIBUTING.md) | Testers & contributors | Test reporting, open test areas, coding & documentation conventions |
| [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) | Maintainers | Repository map, build/test commands, complete config & boot-arg reference, troubleshooting |
| [docs/RECORD.md](docs/RECORD.md) | Maintainers & reviewers | Verification matrix, Metal capability table, macOS vs. Linux benchmarks |
| [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md) | Systems engineers | Architecture & internals across kext, display, ANV, Metal 3, VideoToolbox, WindowServer |
| [docs/TEST-VM.md](docs/TEST-VM.md) | Maintainers | Proxmox VE GPU-passthrough reference setup (BAR2 sizing, hook script, VM topology) |
| [docs/README.md](docs/README.md) | Everyone | Documentation index, gallery, and upstream translator docs |

## Licence and credits

MIT (see [LICENSE](LICENSE)), except `translator/`, which is **LGPL-3.0-or-later** (`metal2vulkan` with project modifications; see `translator/LICENSE` and [NOTICE](NOTICE)).

Core GPU bring-up logic is ported from Linux `xe` and `i915` (Copyright © Intel Corporation, MIT); `vendor/linux/` contains unmodified kernel headers. `anv/` holds changes to Mesa (MIT, `licenses/Mesa-license.rst`). System architecture, kext packaging, and install flow follow [nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver). Intel GuC and HuC firmware binaries are fetched directly from `linux-firmware` and are not redistributed here. macOS private interface notes exist solely for interoperability; no Apple software is redistributed. See [NOTICE](NOTICE).

Not affiliated with Intel or Apple.
