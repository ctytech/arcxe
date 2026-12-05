# ArcXe

**An experimental graphics driver for Intel Arc A-series cards (DG2: A750, A770, A580, A380, A310 and the mobile
parts) on macOS 26, for OpenCore machines.**

It brings the card up in a kernel extension that runs the logic of Linux's `xe` driver, renders through Mesa's
Vulkan driver, puts a Metal driver on top of that, and lets WindowServer composite the desktop on the card.

> [!WARNING]
> **This is a development project, not a finished driver.** One model of card, an Arc A750, has run it: in a
> virtual machine and on two PCs, for minutes to about an hour at a time. It needs System Integrity Protection
> relaxed and AMFI's code-signature enforcement off for the whole system. Read
> [What does not work yet](#what-does-not-work-yet) before installing it anywhere you care about, and
> [What it does to your system's security](#what-it-does-to-your-systems-security) before installing it at all.

[What works](#what-works) · [What does not](#what-does-not-work-yet) · [Security](#what-it-does-to-your-systems-security) ·
[Requirements](#requirements) · [Install](#install) · [If something goes wrong](#if-something-goes-wrong) ·
[How it is put together](#how-it-is-put-together) · [Documentation](#documentation) ·
[Latest release](https://github.com/ctytech/arcxe/releases/latest) · [Changelog](CHANGELOG.md)

## Start here

| You are | Read first | Then |
|---|---|---|
| **Trying it on a machine** (a user or tester) | [What works](#what-works), [what does not](#what-does-not-work-yet), [security](#what-it-does-to-your-systems-security) | [Requirements](#requirements) → [Install](#install) → [Check that it works](#check-that-it-works) → [report what you saw](CONTRIBUTING.md#reporting-a-test-result) |
| **Maintaining ArcXe** | [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md): building and testing every piece, every setting, the file map, what is left | [docs/RECORD.md](docs/RECORD.md): what was measured at each step; [docs/TEST-VM.md](docs/TEST-VM.md): the test machine |
| **Building something similar** (a GPU driver for macOS, a port of a Linux DRM driver, Metal on Vulkan) | [How it is put together](#how-it-is-put-together) | [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md#reading-paths): the design, and what was read in macOS to get there |

## What works

Checked on one model of card, an Arc A750, under macOS 26.6.1 (25G76) with OpenCore 1.0.7, and the desktop also
under macOS 26.7.3 (25G342). "Tried on" is the whole of the testing so far.

| What | Since | Turned on by | Tried on |
|---|---|---|---|
| **The card**: GuC firmware, the render and copy engines, video memory, interrupts, Intel's workarounds, frequency control; 45 self-test stages at each start | 0.16.0 | `--desktop` | the A750, in a virtual machine and on a PC |
| **Vulkan**: Mesa's Intel driver (ANV) on the kext, without a window system | 0.16.0 | `--desktop` | 252,646 of Khronos's conformance tests: 170,626 pass, 82,017 not supported, 3 do not pass (none through this driver's doing) |
| **Metal**: GPU families Mac2 and, since 0.29.0, Metal3; Core Image, MetalKit, Metal Performance Shaders, SpriteKit and SceneKit draw through it | 0.16.0 | `--desktop` | results compared with an Apple GPU's |
| **The desktop**: WindowServer composites on the card | 0.16.0 | `--desktop` and the [boot arguments](#requirements) | a virtual machine, about an hour; a PC at 2560 x 1440, minutes |
| **Programs on a list**: Chrome draws pages, WebGL and WebGPU | 0.19.0 | `--apps` | Google Chrome 158 |
| **Every program** | 0.21.0 | `--apps --all` | a desktop session and 38 of macOS's applications, minutes each |
| **Programs that draw with Vulkan** (MoltenVK) | 0.21.1 | `--apps --all` | Minecraft 26.3, minutes |
| **WebKit**: Safari, Mail, every web view | 0.25.0 | `--webkit` | one test program's web view, seconds |
| **Mode setting**: a DisplayPort monitor lit by the driver, its modes given to macOS | 0.18.0 | [`display-…` lines](#display-settings) | one PC, 2560 x 1440 at 60 to 250 Hz |
| **A second monitor** | 0.19.0 | `display-heads=2` | one PC, two monitors, three boots |
| **Hot-plug** | 0.20.0 | `display-hotplug=1` | one PC, minutes |
| **No copies of a frame**: shown where it was drawn | 0.22.0 | `display-flip=1` | one PC, two monitors, minutes |
| **HDMI, a third monitor** | 0.24.0 | `display-heads=3` | one PC: two DisplayPort monitors, one HDMI |
| **Four monitors**: every connector of the card lit at once | 0.30.0 | `display-heads=4` | one PC: three DisplayPort monitors and one HDMI, minutes |
| **HDMI 2.0**: above 340 MHz (4K at 60 Hz), any pixel clock, and an HDMI monitor found without its hot-plug pin | 0.30.0 | always on | one PC, one 4K monitor: 3840 x 2160 at 60 Hz, checked by the monitor's own status, not yet by eye |
| **Scaled and HiDPI modes** | 0.30.0 | always on with `display-modes=1` | one PC: a "looks like 1504 x 846" desktop on the 4K monitor, minutes |
| **System sleep and wake** | 0.24.0 | always on | one PC: three 3-minute sleeps in which the card lost its power |
| **macOS's own video decoding and encoding** (VideoToolbox) on the card's video engines: H.264, H.265 and AV1 decoded and encoded, for a program that has a Metal device | AV1: 0.30.0, in the archive's Metal bundle. H.264 and H.265: in the repository, in no release's archive (a Metal bundle built with them) | `--video`; for H.264 and H.265 a Metal bundle built with `VIDEO=` | one PC: seven clips decoded through VideoToolbox, every picture as Apple's software decoder's (AV1: ffmpeg's); four clips encoded 49 ways, each measured against its source; Homebrew's ffmpeg through VideoToolbox both ways (H.264 and H.265); Google Chrome 158 playing the clips, encoding with WebCodecs, in a call (H.264 and H.265); AV1 encoding by the project's test program only; with 0.30.0's own bundle AV1 both ways and Chrome playing AV1; minutes |
| **The video engines**, through Mesa's Vulkan Video: H.264, H.265 and AV1 decode; H.264, H.265 and AV1 encode, at a constant quantizer or at a bit rate | 0.29.0 (ArcXe 0.27.0, and 0.28.0 for the HuC firmware: H.265 decode, bit rates). AV1 encode, also at a bit rate: 0.30.0. A release's own Mesa has AV1 (0.29.0's decodes it only); H.264 and H.265 take a Mesa built with them | `--video` (`media=1`), and for H.264 and H.265 a Mesa built with `ANV_VIDEO_CODECS=all` | one PC, an ffmpeg built with Vulkan: seven clips decoded frame for frame as software decodes them, nine encodes measured against their source, AV1 at bit rates from 0.6 to 20 Mbit/s and from 640 x 360 to 3840 x 2160, one of two minutes, one sleep; minutes |

How each was checked, with the numbers: [docs/RECORD.md](docs/RECORD.md), and each release's notes
([CHANGELOG.md](CHANGELOG.md)).

## What does not work yet

**Coverage and time**
- Only an A750 has run it. The other DG2 cards are matched by their IDs and nothing else is known about them.
  macOS 15 is accepted by the kexts and has not been tried.
- The longest desktop session so far is about an hour. On the first physical PC it was tried on, the card itself
  dropped off the PCI bus early in many boots (with Apple's framebuffer too) and no desktop was composited there; on
  a second PC it runs on the card's own firmware-lit display, watched for minutes, not days.
- Two private Metal methods that WindowServer needs were found the hard way, by WindowServer ending; there may be
  more (`tools/arcxe-regid.m --inherited` lists the candidates).

**Displays**
- Every frame is copied unless you ask otherwise: the card copies it into a surface's memory and the kernel copies
  it from there to the screen (some 5 ms of a processor for each frame of 2560 x 1440). `display-flip=1` switches
  both copies off where the driver itself lit the monitor; it is not the default because one PC has run it, for
  minutes. In a virtual machine, and on a firmware's picture that was not taken over, frames are copied with or
  without it.
- Mode setting is new and narrow. Up to release 0.29.0: no HiDPI or scaled modes. Since 0.30.0: macOS's
  scaled modes are set through the pipe's scaler, with a framebuffer of at most 3840 x 2160 for each further
  monitor on a card whose BAR 2 is 256 MiB; the doubled (HiDPI) sizes exist only for monitors macOS itself takes
  as dense (a 4K one), as on any Mac. In a virtual machine macOS still sees the emulated adapter's one mode, and
  the desktop is copied to the card's output (`display-mirror=1`).
- HDMI: no audio, no deep colour, nothing of HDMI 2.1. Up to release 0.29.0 at most 340 MHz of TMDS (no 4K at
  60 Hz), and a connector whose hot-plug pin never says a monitor is there has to be named
  (`display-force-port=3`). Since 0.30.0: up to 600 MHz with HDMI 2.0's scrambling, and such a
  connector is asked over its DDC pins instead. Pulling the HDMI cable while macOS runs has been tried by the
  sysctl's `unplug` only, not by hand.
- macOS mirrors every display when a monitor that calls itself a television is connected (an HDMI monitor with a
  CTA block in its EDID): Apple's choice, and it does so again at every login.
- Taking displays out of that mirroring one at a time can end WindowServer (the login window comes back), the
  first time it is done after a start: 9 of 32 starts here, macOS 26.7.3. The fault is in WindowServer's own
  cursor manager, not in this driver ([docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md), section 3a, "Leaving
  mirroring"). Taking all of them out in one step does not meet it: `arcxe-displays unmirror all`
  (`tools/arcxe-displays.c`; 14 of 14 starts, each with the one-at-a-time changes after it). System Settings
  changes one display at a time.
- Without `display-hotplug=1` a monitor must be there at boot and stays "connected" for good. With it, the last
  display macOS has is not taken away when its monitor goes (its output goes dark): WindowServer aborted when it was
  left with none. The driver looks at the hot-plug pins four times a second; it takes no display interrupt.
- Display sleep does not switch the monitors off.

**Metal and programs**
- GPU family Metal3 since 0.29.0, with tessellation, mesh shaders, ray tracing, function tables, binary archives
  and fast resource loading; not all of each
  ([docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md#metal-3) has what of each is there and what is not), and no program
  that asks for Metal 3 by name has been run. Releases before it say Mac2 and have no tessellation. Still missing
  of what Mac2 names: an indirect command buffer that a shader fills on the card. A program that uses what is
  missing is told so at the call.
- A shader the translator cannot translate gives a listed program a pipeline that draws nothing, and a line in the
  log. Also known to be missing for programs: writing an sRGB texture from a kernel, tiled textures (and, in the
  releases so far, binary archives).
- **macOS's own video decoding and encoding (VideoToolbox) use the card for AV1 since 0.30.0, and for H.264 and
  H.265 only with a Metal bundle built for them**, which no release's is: a release carries nothing of H.264 or
  H.265. VideoToolbox takes a decoder or encoder plug-in in its folders from Apple alone (it
  checks the signature), so they are registered inside each process by the Metal bundle, for a process that gets a
  Metal device ([docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md#videotoolbox)). What follows from that and from how
  they are built:
  - a program that makes its first session before it has used Metal (a command-line program) gets Apple's decoder
    or encoder for that session, and where Apple has none (a hardware encoder on this kind of Mac) the session
    fails as it did before; sessions that VideoToolbox runs in its own service processes always stay with Apple's;
  - every picture is copied: from the card into the pixel buffer the program gets, or from the program's pixel
    buffer into the card's memory (1080p H.264: about 5 ms a picture decoded, 7.5 ms encoded);
  - decoded: H.264 at 8 bits 4:2:0, H.265 Main and Main 10, AV1 Main at 8 and 10 bits without film grain; anything
    else is left to Apple's decoders, as is everything when the card cannot be reached;
  - encoded: H.264 Constrained Baseline, Main and High, H.265 Main and Main 10, AV1 Main at 8 and 10 bits (up
    to 4096 x 2304, one tile), at a quality or at an average or constant bit rate, key pictures on request. No
    B-pictures, no multi-pass, no layers. The bit rates are the HuC firmware's work: without it the encoder
    uses a constant quantizer whatever rate was asked for. AV1 was encoded by the project's test program
    only: ffmpeg 9.1 has VideoToolbox encoders for H.264, H.265 and ProRes and none for AV1, and no other
    program was tried with it.
    A bit rate changed while encoding takes effect at once only when it moves by more than a quarter, and then
    with a key picture; smaller steps wait for the next key picture;
  - VideoToolbox's low-latency rate control is refused by VideoToolbox itself on a Mac without Apple's hardware
    encoder, with this encoder as without. Chrome asks for it for H.264 in a call and in WebCodecs' "realtime"
    mode: a call then encodes in Chrome's own software encoder as before, and WebCodecs with a hardware encoder
    insisted on reports an error;
  - tried with two test programs, Homebrew's ffmpeg and Google Chrome. Not tried: Safari and every web view,
    QuickTime Player, AVFoundation's players and exporters, screen recording, H.265 with alpha and Dolby Vision
    (VideoToolbox puts its own layer over whatever decodes or encodes H.265, now these), interlaced H.264, long
    playing or recording, a sleep while a session is open, encoding without the HuC firmware;
  - the video part holds FFmpeg's libraries (LGPL) and a Mesa of its own. A release's is built for AV1 alone
    (`VT_CODECS=av1`: FFmpeg without its H.264 and H.265 decoders and encoders, Mesa with the codecs it builds
    by default). One built from the repository for all three has H.264 and H.265 in both
    (`ANV_VIDEO_CODECS=all`), which Mesa leaves out by default for the patent licences they may need
    ([docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#videotoolbox)).
- **VP9 decode is switched off**: with Mesa's code for it one clip's job never ended on the card and another
  decoded wrong pictures after its first frame, with or without the HuC firmware. AV1 at a bit rate (the
  project's addition to Mesa, since 0.30.0) was tried with one tile a picture, which is
  what ffmpeg asks for; with every picture a key picture it runs a sixth over the rate it was given, and its
  pictures are still about a decibel under H.265's at the same rate. ffmpeg's AV1 encoder with B-pictures (its
  default: say `-bf 0`) writes a stream in which a third of the pictures is never shown, with this work as
  before it. Not tried: 10-bit H.264, film grain, the enhancers (VECS) by anything but the driver's own
  self-test.
- The HuC firmware (0.28.0; H.265 decode and the H.264 and H.265 encoders' rate control need it) is loaded by the
  card's own GSC, which the driver asks over the card's HECI interface. That has run on one A750, at two starts
  and one wake. Without the firmware file, or if the GSC does not do it, the video engines are offered without
  what needs it.
- No compute-only queues.
- Programs are new. One browser was tried by name (Google Chrome 158). With every program given a device, a desktop
  session and 38 of macOS's own applications were started on one PC and watched for minutes each, by what they
  logged and whether they stayed up; **nobody has worked in them, and what their windows show was not compared with
  anything**.
- Safari and every program that shows web pages through WebKit stay off the card unless the bundle is installed
  with `--webkit`; that has been tried with one test program's web view, for seconds, not with Safari itself.
- Since 0.29.0 WindowServer is told GPU family Metal3 like every program (Common1 before): Core Animation then
  draws with its functions for halves, as on an Intel Mac, and `desktop-family=1` in `/Library/ArcXe/config` is
  the way back ([docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md#the-desktop-on-metal-3)). Run on one PC for minutes;
  its owner looked at the desktop of one such boot and found it right.

**Sleep**
- It has run on one PC, for a handful of sleeps of up to three minutes. Not done or not tried: hibernation; a sleep
  with a Metal program or a game running; taking away the mappings of video memory that processes hold (what a
  process writes there between the copy and the wake is lost; WindowServer draws nothing then); a sleep while the
  driver is still bringing the card up (the card is left wedged at the wake).
- A machine that wakes again at once is the firmware's doing, not the driver's. The PC it was tried on woke within
  seconds of every sleep until a diagnostic kext, kept outside this repository, stopped its processor's USB
  controllers from waking it.

## What it does to your system's security

> [!CAUTION]
> It needs a machine set up in a way you would not want for daily use. Use a machine or a virtual machine kept for
> this.

| What changes | Why ArcXe needs it | What it means |
|---|---|---|
| **System Integrity Protection relaxed**: kext signing off and filesystem protections off | The kexts are not signed by Apple and go into `/Library/Extensions` | Unsigned kernel code loads, and system folders can be written |
| **AMFI's signature enforcement off for the whole system**: boot argument `amfi_get_out_of_my_way=0x1` (or `amfi=0x80`) | The Metal driver is an ad hoc signed bundle, and WindowServer loads no such code otherwise | macOS no longer enforces code signatures, library validation or entitlements for any process ([docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md), "The security question") |
| **The kext hands the card physical addresses of host memory**, and lets processes (root's by default) submit their own GPU commands | That is how the card is driven | It was written to find out how the card works, not to withstand a hostile program |
| **With programs on the card (`--apps`): every user's processes may open the card** (`client-any-user=1`), not root's alone | Programs that do not run as root can draw | The list of process names decides who is *given* a Metal device by the driver bundle; it is not a lock. A process that wants the card can open the kext's user client itself, whatever its name, and a browser's GPU process draws what web pages send it |

## Requirements

| | What is needed |
|---|---|
| **Card** | An Intel Arc A-series (DG2) card. Only an A750 has been tried |
| **Video memory window** | **BAR 2 must be smaller than 4 GiB when macOS starts**: macOS cannot place a larger one, and the driver then has no window onto video memory. On a PC: Resizable BAR off, or OpenCore's `Booter > Quirks > ResizeAppleGpuBars = 0`. Under a hypervisor: set the size on the host before the VM starts ([docs/TEST-VM.md](docs/TEST-VM.md) has how, for Proxmox). Everything here ran with 256 MiB |
| **macOS** | macOS 26 (x86_64) booted by OpenCore |
| **Firmware** | Above 4G Decoding on, CSM off |
| **OpenCore** | `csr-active-config` with kext signing and filesystem protection off (`03080000` works); `Misc > Security > SecureBootModel = Disabled`; `Kernel > Quirks > DisableIoMapper = true`; no `-wegnoegpu` and no `disable-gpu` property for the card |
| **Boot arguments** | `amfi_get_out_of_my_way=0x1` (AMFIPass does not replace it); `arcxefb=1` on a PC whose firmware lights the card, or `arcxefb=2` in a virtual machine whose console is an emulated adapter; and `gfxrst=4` if WhateverGreen is loaded. Without all of them the kext still brings the card up and the desktop stays on the software compositor |
| **AMD processor** | A different "Fix PAT" kernel patch (below) |
| **To build from source** | The Command Line Tools. The kexts build in a minute anywhere, on Apple silicon too. Mesa and the Metal bundle need a toolchain of several gigabytes ([docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#build-and-test)) |

> [!IMPORTANT]
> **List `boot-args` under `NVRAM > Delete` (same GUID) too.** OpenCore's `NVRAM > Add` does not replace a
> variable that is already stored, so without that the arguments of some earlier boot stay in force however the
> configuration is edited. `nvram boot-args` in a terminal shows what macOS really got.

<details>
<summary><b>On an AMD processor: the "Fix PAT" kernel patch</b></summary>

Both of the usual AMD patch sets' (Algrey's and Shaneee's) "Fix PAT" patches leave macOS without write-combining
for a card's memory, and the pipe then writes every frame it copies to the screen uncached (0.45 s a frame of
2560 x 1440 was measured; since 0.16.3 an expected 50 ms). Disable both and add one that is Algrey's with a single
byte changed, so that the entry macOS uses for write-combining is write-combining, as on Intel:

| `Kernel > Patch` key | Value |
|---|---|
| Identifier | `kernel` |
| MinKernel | `24.0.0` |
| MaxKernel | `25.99.99` |
| Find | `89C081E2FFFF00FF81CA000000000F30` |
| Mask | `FFFFFFFFFFFFFFFFFFFF00000000FFFF` |
| Replace | `89C0B806010700BA060101000F309090` |

With it a frame took 5 ms on the one AMD machine it was tried on (a Ryzen 5 4500). The patch sets' authors chose
their values for other graphics cards; what this one does to those is not known.

</details>

## Install

From a release archive ([Releases](https://github.com/ctytech/arcxe/releases): kexts and Metal bundle built), or
from a checkout in which `build/build_kexts.sh` and `build/build_metal.sh` have run, on the machine with the card:

1. Check everything and change nothing (a test build of the kernel collection among the checks):

   ```bash
   sudo package/install.sh --desktop --dry
   ```

2. Install:

   ```bash
   sudo package/install.sh --desktop
   ```

   It backs up what it replaces (`/Library/ArcXe/backup/`), installs `ArcXe.kext` and `ArcXeFB.kext`, fetches
   Intel's GuC firmware from kernel.org's linux-firmware, installs the Metal bundle into `/Library/GPUBundles`,
   rebuilds the Auxiliary Kernel Collection, writes the settings below to `/Library/ArcXe/config`, and tells you
   which boot arguments are still missing.

   ```
   level=8
   auto=1
   desktop=1
   boot-settle-ms=2000
   ```

3. Add the missing [boot arguments](#requirements) in OpenCore yourself (the installer does not touch OpenCore),
   then restart.
4. [Check that it works](#check-that-it-works).

`desktop=1` is what makes the driver bring the card up at every boot and offer the first WindowServer of the boot a
Metal device and the display pipe. Without it (`sudo package/install.sh` alone) the kext is installed and waits: it
does nothing at boot beyond what `level` and `auto` say, and the desktop stays on Apple's software compositor.

| Installer command | What you get |
|---|---|
| `sudo package/install.sh --desktop` | The desktop composited on the card. WindowServer is the only process with a Metal device |
| `… --desktop --apps` | Also programs on a list, at first Google Chrome ([Programs on the card](#programs-on-the-card)) |
| `… --desktop --apps --all` | Every program, except `loginwindow` and `SecurityAgent` |
| `… --desktop --apps --all --webkit` | Also WebKit's GPU process: Safari, Mail and every web view |
| `--allow '<name>'`, `--deny '<name>'` | With `--apps`: one more process on the list, or one taken off it |
| `--dry` | Every check, no change |

> [!NOTE]
> The installer writes `/Library/ArcXe/config` anew: lines added by hand, the [display settings](#display-settings)
> for one, have to be added again after each install.

### Programs on the card

With the desktop alone, WindowServer is the only process that has a Metal device: every other program is told "no
device" by the driver bundle and runs as on a Mac without a GPU. To let programs draw on the card (since release
0.19.0):

```bash
sudo package/install.sh --desktop --apps
```

It adds `client-any-user=1` to `/Library/ArcXe/config`, which lets processes that are not root's open the card (a
restart of the machine is needed), and writes the list of processes that are given a Metal device,
`/Library/GPUBundles/ArcXeMTLDriver.allow`, with the one program that was tried: `Google Chrome Helper*`.

| A line of the list | Means |
|---|---|
| `Google Chrome Helper*` | Every process whose name begins so. A name is the executable's, as Activity Monitor shows the process |
| `*` | Every process ([every program](#every-program), below) |
| `!loginwindow` | Never this process, whatever else names it; by its name or by a prefix with a star |

`--allow '<name>'` adds a line, `--deny '<name>'` a `!` line; or edit the file, which is root's, by hand. A process
asks once, when it first uses Metal: restart the program after a change. Other browsers of Chrome's engine, and
applications built on it, draw in a helper of their own name ("Chromium Helper (GPU)", "Code Helper (GPU)"), none
of which was tried. In Chrome, `chrome://gpu` then says "Hardware accelerated" for compositing, rasterization,
WebGL, WebGL2 and WebGPU. The first seconds of a page that has new shaders are slow: every shader is translated for
the card, and a sandboxed process may not be allowed to keep the result on disk. `tools/arcxe-report.sh`, section
"programs on the card", says who has the card open, who was given a device in the last half hour, and who was
refused, with the reason.

<details>
<summary>On a machine that has the desktop already: the same without reinstalling the kexts</summary>

```bash
sudo package/install_metal.sh --bundle out/metal/ArcXeMTLDriver.bundle --allow 'Google Chrome Helper*'
```

```bash
echo client-any-user=1 | sudo tee -a /Library/ArcXe/config
```

and a restart.

</details>

#### Every program

Since release 0.21.0, `sudo package/install.sh --desktop --apps --all` writes a star alone on the list and takes
two processes off it again:

```
Google Chrome Helper*
*
!loginwindow
!SecurityAgent
```

A fault of the driver inside `loginwindow` or `SecurityAgent` would end the login session or stand in front of a
password dialog; neither was ever given a device. WindowServer is on no list: its device is the boot session's. The
installer also adds `client-sysmem-mb=<a quarter of the machine's memory, between 1024 and 16384>` to the config: a
program that only holds a device costs about 12 MiB of wired system memory, and all programs together may hold what
that line says (1024 MiB without it).

<details>
<summary>What "every program" was tried with, and what it took (one PC, 2026-11-30)</summary>

On one PC (Ryzen 5 4500, 64 GiB, macOS 26.7.3, two monitors):

- A login with the star on the list: Finder, Control Center, Notification Center, Spotlight, the wallpaper, the
  input menus, the icon service and ten more of the session's own processes each got a device (17 processes, 38
  connections to the kext); WindowServer composited on the card as before.
- 38 of macOS's applications started one after another and left open for some seconds each (Preview, Maps, Chess,
  TextEdit, Calculator, Notes, Photos, QuickTime Player, System Settings, Weather, Stocks, Freeform, Music, Books,
  App Store, Font Book, Photo Booth, Calendar, Contacts, Reminders, Mail, Messages, News, Podcasts, TV, Clock, Home,
  Shortcuts, Dictionary, Stickies, Tips, Journal, Passwords, Safari, Terminal, Activity Monitor, Console, Disk
  Utility): every one stayed up, none left a crash report.
- 40 copies of the test program started at once beside that session: each got a device and passed its 252 checks
  (120 connections open at the peak).

What it took, each found by doing the above: SwiftUI's renderer draws every path and gradient with functions that
walk a buffer with a pointer (the translator now makes the pointer an index) and its effects with a function linked
into another (the driver now links them); the kext served 64 connections and a program makes two (512 now); the
part of video memory the CPU reaches, 192 MiB on this card, was used up by twenty programs' mapped buffers and left
the next one no page tables (half of it is kept for them now); and Mesa wrote through a null pointer when a batch
could not grow, which ended whatever program was asking for its device (it fails now, and the program runs without
one).

</details>

#### Programs that draw with Vulkan

Vulkan on macOS is MoltenVK on Metal, so such a program is one more program on the list (since release 0.21.1). That
release changed only the Metal bundle: on a machine that has 0.21.0, `sudo package/install_metal.sh --bundle
out/metal/ArcXeMTLDriver.bundle` from the unpacked folder is all there is to install, with no restart.

<details>
<summary>What was tried: Minecraft 26.3 (one PC, 2026-11-30)</summary>

Minecraft 26.3 with its graphics set to prefer Vulkan (MoltenVK 1.4.2, the Sodium mod drawing the terrain), in one
world for some minutes. With release 0.21.0's bundle it draws entities and particles only. What it took: texture
buffers (Vulkan's texel buffers, which the terrain and the clouds are drawn with), and joining what a fragment
function takes to what a vertex function hands on by name instead of by order (the game builds its texture atlas
with a pair that needs it). With both, the PC's owner looked at the world and found it right. No other Vulkan
program was started, and nothing was measured.

</details>

#### WebKit: Safari, Mail and every web view

Since release 0.25.0 (ArcXe 0.25.0 and its Metal bundle):

```bash
sudo package/install.sh --desktop --apps --all --webkit
```

(or `sudo package/install_metal.sh --bundle out/metal/ArcXeMTLDriver.bundle --webkit` on a machine that has the
rest). WebKit draws in a process of its own, `com.apple.WebKit.GPU`, whose sandbox maps code only from folders of
the system. `--webkit` therefore puts the bundle into
`/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/ArcXe`, a folder of the data volume that macOS shows
inside the system's own (a firmlink), leaves a link to it in `/Library/GPUBundles`, and puts that process on the
list. It needs SIP's filesystem protection off, as the kexts do. **An update of macOS may empty that folder:
install again then.** With a kext older than 0.25.0 the bundle works and WebKit's sandbox logs every call. Pages are
told "Apple GPU" as the renderer whatever the GPU is. [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md), "WebKit's GPU
process", has the details.

<details>
<summary>What was tried (one PC, 2026-12-02)</summary>

One program's web view (`tools/arcxe-webkit.m`, `tests/webkit/webkit.sh`): a 2D canvas, WebGL 1 and 2 and WebGPU (a
triangle and a kernel) drawn by the A750 in WebKit's GPU process and read back right, 19 checks. Safari's own window,
Mail and pages from the web were not tried.

</details>

#### What a program may still find missing

Each is said in the log when it is met (`tools/arcxe-report.sh`, "missing for a program"): tessellation and binary
archives (in the releases so far), an sRGB texture written by a kernel, tiled textures, video decoding on the card.

> [!NOTE]
> **Nobody has looked at these programs' windows for long or worked in them**: that they start, stay up and log
> nothing is what was seen. If a program does not get on with the driver, take it off with
> `sudo package/install_metal.sh --bundle <the installed bundle> --deny '<name>'`, and start it again.

### Display settings

As installed, the driver brings each frame to the picture somebody else lit: the firmware's on a PC, the emulated
adapter's in a virtual machine. It can also light monitors itself. Every line below is **off unless you add it** to
`/Library/ArcXe/config` by hand; restart afterwards. Each needs the lines before it in its "Needs" column.

| Line | What it does | Needs | Since |
|---|---|---|---|
| `display=1` | The driver lights a monitor itself, in any mode the monitor lists that the link carries. On its own, only where no firmware lit the card (a virtual machine) | the installed settings | 0.18.0 |
| `display-takeover=1` | On a PC whose firmware lit the card: that picture is taken over, with the desktop left on it | `display=1` | 0.18.0 |
| `display-modes=1` | macOS gets the monitor's name, resolutions and refresh rates; System Settings changes them | `display-takeover=1` | 0.18.0 |
| `display-heads=2`, `3` or `4` | A second (third, fourth) monitor plugged in at boot becomes a display in macOS; DisplayPort monitors first | `display-modes=1` | 0.19.0, 0.24.0, 0.30.0 |
| `display-hotplug=1` | Monitors may be unplugged and plugged in while macOS runs | `display-modes=1` | 0.20.0 |
| `display-flip=1` | No copies: the display shows the image a frame was drawn into, and the pointer is on the cursor plane | `display-takeover=1`, `desktop=1` | 0.22.0 |
| `display-force-port=<n>` | Port n's hot-plug pin (1 to 5: A, B, C, D, TC1) is taken as up, for a monitor whose pin never rises (an HDMI one is found without it since ArcXe 0.30.0) | `display=1` | 0.24.0 |
| `display-place-mb=<32..64>` | The memory kept for each further monitor's screen: 64 for a framebuffer up to 5120 x 2880, where the card's BAR 2 has the room | `display-heads=2` or more | 0.30.0 |
| `desktop-family=1` or `2` | The desktop's compositor is told its Metal device is of GPU family Common1 alone (1) or up to Mac2 (2), as before 0.29.0, instead of Metal3. For telling whether a fault of the desktop's picture comes with the family | `desktop=1` | 0.29.0 |
| `display-mirror=1` | In a virtual machine: the emulated console's screen is copied to the card's output | `display=1` | 0.18.0 |

For one monitor on a PC whose firmware lights the card:

```bash
printf 'display=1\ndisplay-takeover=1\ndisplay-modes=1\n' | sudo tee -a /Library/ArcXe/config
```

> [!WARNING]
> If the driver's first mode set of a take-over fails (it is tried twice), the screen stays dark until a restart,
> because the firmware's configuration cannot be put back. To go back, take the `display` lines out of
> `/Library/ArcXe/config` (over SSH if need be) and restart.

Every key the driver reads is in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#running-it), "Running it".
`sudo sysctl debug.arcxe_display=<words>` does the same by hand after a bring-up (the words are listed at the top of
`kexts/ArcXe/ArcXe.cpp`).

### Check that it works

After the restart:

```bash
tools/arcxe-report.sh
```

prints what the driver found and did, and first of all, under "desktop acceleration", anything that still keeps the
desktop off the card (a missing boot argument, a framebuffer kext that did not start, a Metal driver that
WindowServer could not read or was not allowed to load), each with what to do about it. It needs no root. And

```bash
/usr/bin/log show --last 10m --predicate 'process == "WindowServer" AND eventMessage CONTAINS "BootSet"'
```

says `BootSet=M` when WindowServer composites with Metal and `BootSet=S` when it does not. On the test VM the login
window appears about 75 seconds after the VM starts (a minute of that is WindowServer waiting for the emulated
adapter, which the driver holds, to announce itself), and on some boots four minutes later still, when that VM's
kernel waits on a processor node of its own ([docs/TEST-VM.md](docs/TEST-VM.md)).

### Uninstall

```bash
sudo package/uninstall.sh
```

It removes both kexts, rebuilds the Auxiliary Kernel Collection without them, and removes the firmware and the Metal
bundle. `/Library/ArcXe/backup` (what the installer replaced) is left where it is.

## If something goes wrong

| What you see | What to do |
|---|---|
| **The desktop is still drawn in software** (`BootSet=S`) | Read `tools/arcxe-report.sh`, section "desktop acceleration". The usual reason is boot arguments that are not there yet: compare `nvram boot-args` with [Requirements](#requirements) |
| **The desktop repaints slowly, from the top down** | The same section says how long a frame takes to copy and how fast the screen's memory is read and written (with `display-flip=1`, also how many frames were shown without a copy, and why not). On an AMD processor, see the "Fix PAT" patch under [Requirements](#requirements) |
| **WindowServer ends** (the screen flashes back to the login window) | The report in `/Library/Logs/DiagnosticReports` says why. The driver withdraws what it gave within a few hundredths of a second, and the next WindowServer composites in software until the next boot. After two boots in a row in which that happens within 20 seconds, `desktop=1` stops offering the device until `/Library/ArcXe/desktop-guard` is removed |
| **The pointer is missing or wrong** | Boot argument `arcxefbcursor=0` gives back IOFramebuffer's own software cursor, which the display pipe paints over: use it to tell the two apart, not to work |
| **A program draws wrongly, or its window stays empty** | `log show --last 10m --predicate 'eventMessage CONTAINS "ArcXeMTL"'` has a line for each call that "is not in this driver yet". Take the program off the list (`--deny`) and start it again; `ARCXE_METAL=0` in its environment does the same for one start |
| **Chrome still says "Software only"** | `tools/arcxe-report.sh`, section "programs on the card". The usual reasons: no `client-any-user=1` (or no restart since), a list that is not root's, or Chrome started before the list was written. Chrome also stops using a GPU after its GPU process has ended a few times in a row, until it is started again |
| **The screen stays dark after a take-over** | Take the `display` lines out of `/Library/ArcXe/config` (over SSH if need be) and restart |
| **No program gets a device after a macOS update** (with `--webkit`) | The update emptied the bundle's folder: run the installer again |
| **The machine hangs at boot** | The last line of `/Library/ArcXe/trace.log` is the step that did not return: each step is written there and forced to disk before it runs. After an attempt that never ended, the driver stays off at later boots until the trace is removed or `install.sh` is run again. [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#if-the-machine-hangs-at-boot) says how to tell whether the driver has anything to do with it |

To switch the acceleration off:

| For | Do |
|---|---|
| This boot | `sudo sysctl debug.arcxe_metal=0` |
| The boots after | `desktop=0` in `/Library/ArcXe/config` (or `level=0`) |
| Both kexts off the card altogether | Boot argument `-arcxeoff` |
| No third-party kext at all | Safe mode (`-x`) |

Found something, or got it running on a machine it has not run on? [CONTRIBUTING.md](CONTRIBUTING.md) says what a
useful report holds.

## How it is put together

```mermaid
flowchart TB
    WS["WindowServer and programs"]
    subgraph user["User space"]
        MF["Metal.framework"]
        MB["ArcXeMTLDriver.bundle<br/>metal/"]
        TR["Shader translator<br/>AIR to SPIR-V, translator/"]
        ANV["Mesa's Vulkan driver<br/>libvulkan_intel.dylib, anv/"]
    end
    subgraph kernel["Kernel"]
        UC["ArcXeUserClient"]
        AX["ArcXe.kext<br/>Linux xe's logic, core/, over os/xe_os.h"]
        DP["The kext's display pipe"]
        FB["ArcXeFB.kext<br/>IOFramebuffer"]
    end
    GPU[("Intel Arc card")]
    WS --> MF --> MB
    MB -->|shaders| TR
    MB --> ANV --> UC --> AX --> GPU
    WS -->|each frame, through IOPresentment| DP --> GPU
    WS -->|displays and modes| FB
    FB -.->|mode sets, the pointer| AX
```

- **Rendering.** A program's Metal calls reach `ArcXeMTLDriver.bundle`, which translates its shaders to SPIR-V and
  renders through Mesa's Vulkan driver; Mesa's calls go to the kext's user client instead of Linux's DRM.
- **The screen.** IOPresentment hands each frame of WindowServer to the kext's display pipe, which copies the
  frame's IOSurface to the screen's memory or (`display-flip=1`) points the display's plane at the image it was drawn
  into. `ArcXeFB.kext` is the IOFramebuffer macOS sees (class `ArcXeIntelFramebuffer`): on the picture somebody else
  lit, or on the monitors the driver lit itself.

The file map, directory by directory and file by file, is in
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#how-it-is-put-together).

## Build and test

```bash
tests/run.sh
```

```bash
build/build_kexts.sh
```

The first runs the kext's core on the simulated card (about 100,000 checks, a minute); the second writes
`out/kexts/ArcXe.kext` and `out/kexts/ArcXeFB.kext`. Building Mesa, the translator and the Metal bundle, running the
conformance tests and the Metal regressions on a card, and every key of `/Library/ArcXe/config`, are in
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md). `build/make_release.sh` packs the built pieces and the install scripts
into one archive.

## Documentation

| Document | For | What is in it |
|---|---|---|
| [CHANGELOG.md](CHANGELOG.md) | everyone | What each release added, and its kext and bundle versions |
| [CONTRIBUTING.md](CONTRIBUTING.md) | testers, contributors | How to report a test result, and the project's conventions for changes |
| [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) | maintainers | Building and testing every piece, installing from a checkout, every setting, the file map, what is left |
| [docs/RECORD.md](docs/RECORD.md) | maintainers, reviewers | The development record: each piece's state and how it was checked, what the card showed at each level, the conformance and Metal results |
| [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md) | developers of similar projects, maintainers | The design, and what was read in macOS to get here, with [reading paths](docs/HOW-IT-WORKS.md#reading-paths) by subject |
| [docs/TEST-VM.md](docs/TEST-VM.md) | maintainers | The virtual machine it is developed in: a Proxmox VM with the A750 passed through |
| [docs/README.md](docs/README.md) | everyone | The same map, with the pictures and the translator's own documents |

## Licence and credits

MIT (see `LICENSE`), except `translator/`, which is **LGPL-3.0-or-later** (metal2vulkan by Anees Iqbal with
NullMoth's changes and this project's; `translator/LICENSE`, `NOTICE`). It is built as a library of its own that the
Metal driver loads.

The bring-up logic is ported from the Linux `xe` and `i915` drivers, Copyright © Intel Corporation, MIT;
`vendor/linux/` holds their headers unmodified. `anv/` holds changes to Mesa (MIT, `licenses/Mesa-license.rst`);
Mesa itself is not in this repository. The architecture, the kext mechanics and the install procedure follow
[nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver); no code under its own licence is
taken from it. The GuC firmware is Intel's and is not in this repository. What the driver needs to know of macOS's
private interfaces was read from the system it runs on, for interoperability, and is written down in `docs/`;
nothing of Apple's is redistributed. See `NOTICE`.

This project is not affiliated with Intel or Apple.
