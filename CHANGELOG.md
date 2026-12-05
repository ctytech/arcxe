# Changelog

Every release is a pre-release: an experimental development build for x86_64 macOS 26, with both kexts, the Metal
driver bundle and the install scripts in one archive. Each release's notes on
[GitHub](https://github.com/ctytech/arcxe/releases) say what was checked for it and what was not; this page is the
short version. A release is numbered after its kext (ArcXe), except 0.21.1, whose kexts are 0.21.0's. ArcXe 0.17.0,
0.23.0, 0.27.0 and 0.28.0 had no release of their own: they came out in 0.18.0, 0.24.0 and 0.29.0.

| Release | Date | ArcXe | ArcXeFB | Metal bundle | What is new |
|---|---|---|---|---|---|
| [0.30.0](#0300) | 2026-12-06 | 0.30.0 | 0.11.0 | new, with a new build of Mesa and, for AV1, the VideoToolbox decoder and encoder | A fourth monitor (`display-heads=4`), HDMI 2.0, an HDMI monitor found over DDC, scaled and HiDPI modes; AV1 decoded and encoded on the card (`--video`), also at a bit rate |
| [0.29.0](#0290) | 2026-12-05 | 0.29.0 | 0.10.0 (0.24.0's) | new, with new builds of Mesa and the translator | GPU family Metal3, for programs and for the desktop's compositor; the card's video engines (`--video`) |
| [0.26.0](#0260) | 2026-12-04 | 0.26.0 | 0.10.0 (0.24.0's) | new, with a new build of the translator | A draw, a buffer and a readback cost less; Linux's low-latency hint (`low-latency=`) |
| [0.25.0](#0250) | 2026-12-02 | 0.25.0 | 0.10.0 (0.24.0's) | new, with a new Mesa build | WebKit's GPU process on the card (`--webkit`) |
| [0.24.0](#0240) | 2026-12-02 | 0.24.0 | 0.10.0 | new (a fix) | HDMI, a third monitor, system sleep and wake |
| [0.22.0](#0220) | 2026-12-02 | 0.22.0 | 0.8.0 | new | Frames shown where they are drawn (`display-flip=1`), the cursor plane |
| [0.21.1](#0211) | 2026-11-30 | 0.21.0 (0.21.0's) | 0.7.0 | new | Programs that draw with Vulkan, through MoltenVK |
| [0.21.0](#0210) | 2026-11-30 | 0.21.0 | 0.7.0 | new | Every program on the card (`--all`) |
| [0.20.0](#0200) | 2026-11-29 | 0.20.0 | 0.7.0 | 0.19.0's | Hot-plug (`display-hotplug=1`) |
| [0.19.0](#0190) | 2026-11-29 | 0.19.0 | 0.6.0 | new | A second monitor (`display-heads=2`); programs on the card (`--apps`) |
| [0.18.0](#0180) | 2026-11-29 | 0.18.0 | 0.5.0 | 0.16.0's | Mode setting: one DisplayPort monitor, the firmware's picture taken over |
| [0.16.3](#0163) | 2026-11-28 | 0.16.3 | 0.4.1 | 0.16.0's | The desktop on a physical PC |
| [0.16.0](#0160) | 2026-11-28 | 0.16.0 | 0.3.0 | first | First public build. Superseded by 0.16.3 |

"Off unless asked for" below means: installed as before, the release does what the one before it did.

## Not released yet

Nothing on `main` since 0.30.0.

## 0.30.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.30.0), 2026-12-06. ArcXe 0.30.0 and ArcXeFB 0.11.0 (the
two go together: the link between them is version 4), and a Metal bundle with 0.29.0's driver and translator,
Mesa's driver built anew from this release's patch, and the VideoToolbox decoder and encoder for AV1. What is
new for a display is on as installed; the fourth monitor takes `display-heads=4`.

- **A fourth monitor** (`display-heads=4`): a head on pipe B, so every connector of an A750 is lit at once.
- **HDMI 2.0**: TMDS up to 600 MHz, scrambled above 340 MHz (3840 x 2160 at 60 Hz), and a PLL setting computed
  for any pixel clock, not only Linux's 44.
- **An HDMI monitor found without its hot-plug pin**: a port whose pin stays low is asked over its DDC pins, at
  boot and once a second with `display-hotplug=1`. `display-force-port=` is no longer needed for it.
- **Scaled and HiDPI modes**: macOS installs its scaled sizes and the pipe's scaler shows them (the "looks like"
  sizes of a 4K monitor).
- New config line `display-place-mb=<32..64>`. Each further monitor's screen is 32 MiB (3840 x 2160) unless the
  card's BAR 2 has room for more.
- Run on one PC with three DisplayPort monitors and one 4K HDMI monitor, for minutes, and judged by what the card
  and the monitor report; nobody has looked at the screens yet. The release's own checks ran with one monitor.
- Known, and not the driver's: with a monitor that calls itself a television macOS mirrors all displays, and
  taking them out of mirroring one at a time can end WindowServer the first time after a start (a fault in
  WindowServer's cursor manager, macOS 26.7.3). `tools/arcxe-displays unmirror all` takes them out in one step,
  which does not meet it.

AV1 on the card, for programs and for macOS's own video path: no kext change; Mesa's patch, the VideoToolbox
decoder and encoder, and their tests. The archive's Metal bundle carries AV1 and nothing of H.264 or H.265: its
Mesa has the codecs Mesa builds by default, and its VideoToolbox part is built for AV1 alone
(`VT_CODECS=av1`). With `--video`, a program that has a Metal device has AV1 decoded and encoded by the card
through VideoToolbox, and a program that loads the driver itself (an ffmpeg built with Vulkan) through Vulkan
Video. H.264 and H.265 take a Mesa built with `ANV_VIDEO_CODECS=all` and a bundle built with `VIDEO=`, from the
repository.

- **The archive was replaced on 2026-12-06**, the day it was published: the first one's bundle had no
  VideoToolbox part and a Mesa that ffmpeg's AV1 encoder refused. The kexts are the same bytes.
- **AV1 encoding in a Mesa without H.264 and H.265**: Mesa offered the extension ffmpeg's AV1 encoder needs
  only where one of those two was built in; the patch offers it for AV1 as well.
- **AV1 at a constant or an average bit rate** through Mesa's Vulkan Video (the HuC firmware loaded): Mesa left
  AV1's rate control out, and the patch has the HuC do it as it does for H.264 and H.265 (`-rc_mode cbr` or
  `vbr` with ffmpeg's `av1_vulkan`). At 8 and 10 bits.
- **AV1's motion search given its reference pictures**: Mesa's AV1 encoder searched against nothing. The same
  picture quality now takes between a quarter and a half fewer bits, at a constant quantizer as at a bit rate.
- **An AV1 encoder for VideoToolbox**, beside the H.264 and H.265 ones in `ArcXeVideo.bundle`: Main at 8 or 10
  bits, a quality or a bit rate, key pictures on request, up to 4096 x 2304.
- Tried on one PC with ffmpeg (through Vulkan) and the project's test program (through VideoToolbox), for
  minutes; no other program was tried with VideoToolbox's AV1 encoder, and ffmpeg has none of its own for
  it. One tile a picture. Use `-bf 0` with ffmpeg's `av1_vulkan`: with its default of two B-pictures a third of
  the pictures is never shown, as before this work.

## 0.29.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.29.0), 2026-12-05. ArcXe 0.29.0 (0.27.0 and 0.28.0 had
no release of their own), ArcXeFB 0.10.0 (as in 0.24.0), a new Metal bundle with new builds of Mesa's driver and
of the shader translator, an installer switch and a second firmware file. The video engines are off unless asked
for. GPU family Metal3 is there for every program that gets a device, and for the desktop's compositor.

What the release's bundle holds of the video work, and what it does not: its Mesa is built with the codecs Mesa
builds by default, so with `--video` a program that loads the driver itself has AV1 decoded on the card. H.264
and H.265, and every encoder (ffmpeg's AV1 encoder needs an extension Mesa offers only where H.264 or H.265 are
built in), take a Mesa built with `ANV_VIDEO_CODECS=all`, and macOS's own decoding and encoding through
VideoToolbox a bundle built with `VIDEO=`: both from the repository, neither in the archive.

- **The desktop on Metal 3** (2026-12-05; ArcXe 0.29.0, the Metal bundle, the translator). WindowServer's device
  answers GPU family Metal3 as every program's does; it answered Common1 alone before. Core Animation's renderer
  holds a layer's values in halves on a device of family Mac2 whose vendor is Intel, and draws with another set
  of its functions; one of them read a half4 out of the first bytes of a union that begins with a float4, which
  the translator refused and now reads (one change, `NOTICE`), and Core Animation ends the process when a
  pipeline state is refused. The driver says no to textures on a program's own memory, which Metal's base class
  offers for Mac2 and the card cannot have, and to sixteen more of the capabilities that class offers a device
  of Mac2 and this driver has not (for every program; 28 such answers are still unchecked). Going through them
  found a defect of the translator's, fixed: a sample's `min_lod_clamp()` was dropped unless the sample had
  gradients (`NOTICE`; the test program's `texture.mip_min_lod`). **The way back**: `desktop-family=1` (Common1 alone) or `=2` (up to
  Mac2) in `/Library/ArcXe/config`, read at boot; `tools/arcxe-report.sh` says which family WindowServer's device
  answers. Run on one PC: three boots, twelve applications, Mission Control, the test program's windows, a sleep
  and a wake, and a fixed load that cost WindowServer the same with either answer
  ([docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md#the-desktop-on-metal-3)). The PC's owner looked at
  the desktop and found it right.

- **GPU family Metal3** (2026-12-05; the Metal bundle and the translator, no kext change). The device says yes to
  `MTLGPUFamilyMetal3`, and has what a program takes that for
  ([docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md#metal-3)): **tessellation** (the row of GPU family Mac2 that was
  missing: the driver makes the two stages before the translator's evaluation stage); **mesh shaders** (a mesh
  function, alone or behind an object function, run by the card's own mesh and task stages); **ray tracing** in
  kernels and in render functions (acceleration structures of triangles, bounding boxes and instances, built on
  the card; Metal's intersector and intersection query as ray queries); **function tables** that a program fills
  when it runs; **binary archives**; **fast resource loading**; a fragment's primitive ID and texture LOD
  queries; argument buffers answer tier 2. The test program's new part `metal3` (165 checks) passes on the A750
  and on Apple's M4. Not there, and said when asked for: intersection functions of a program's own (so bounding
  boxes are never hit), motion and curves, a mesh's point size and per-primitive layer, viewport and "culled",
  patches drawn with their arguments in a buffer, dynamic libraries, rasterization rate maps, vertex
  amplification, barycentric coordinates, counters, sparse textures. `ARCXE_METAL_FAMILY=mac2` in a process's
  environment gives it the answers of before. Three changes to the translator (`NOTICE`).

- **The card's video engines** (`sudo package/install.sh --desktop --video`, or `media=1` in
  `/Library/ArcXe/config`). After everything else of a bring-up the kext sets up the decoders (which also encode)
  and the enhancers the card has, an A750's being `vcs0 vcs2 vecs0 vecs1`: each in its own power well, with its
  interrupt, a default context image for each of the two classes, and a client inside the driver that runs jobs
  on every one of them. Processes are then told of them and may make contexts on them. A stage of these that
  fails leaves the driver serving as before, without video engines (`sysctl debug.arcxe_media` and `ArcXeMedia` in
  the registry say which).
- **Through Mesa's Vulkan Video**, by a program that loads the driver itself: on an A750 in a PC an ffmpeg built
  with Vulkan decoded H.264 (720p, 1080p with B-frames, 2160p) and AV1 (8 and 10 bit) clips, every frame the same
  as a software decode's, and encoded 1080p to H.264, H.265 and AV1 at a constant quantizer (H.264: 41.0 dB against
  the source, where libx264 at the same quantizer gave 41.4) ([docs/RECORD.md](docs/RECORD.md#what-the-card-showed-with-the-video-engines)).
  `ANV_VIDEO_CODECS=all build/build_anv.sh ...` builds Mesa with H.264 and H.265, which Mesa leaves out by default.
- **The HuC firmware** (ArcXe 0.28.0; `--video` fetches `i915/dg2_huc_gsc.bin` with `package/huc_fetch.sh`). On
  these cards only the card's GSC can load it. The kext now speaks to the GSC over the card's HECI interface
  (`core/xe_heci.c`): it gives the GSC 4 MiB of video memory, tells it they are ready, waits for it to restart and
  to bring its PXP client up, and asks it to load and verify the image (`core/xe_huc.c`); about 0.6 s at a start,
  and again at a wake from a sleep in which the card lost its power. With it Mesa offers H.265 decode and the
  H.264 and H.265 encoders' rate control: on the A750, H.265 at 8 and 10 bits decoded frame for frame as software
  does, and both encoders kept 4 Mbit/s within 13%. Without the file the video engines are offered as in 0.27.0.
- **macOS's own video decoding and encoding on the card** (`video/`, `build/build_vt.sh`, then
  `build/build_metal.sh` with `VIDEO=`; not in a release's bundle). A VideoToolbox decoder for H.264, H.265 and
  AV1 and a VideoToolbox encoder for H.264 and H.265: FFmpeg's decoders and encoders with their Vulkan Video back
  ends on Mesa's driver, behind VideoToolbox's interfaces, which were read off the running system. The decoder
  gives every picture back before the call returns, as Apple's decoders do; the encoder turns a session's
  properties (profile, bit rate or quality, key picture interval, frame rate, colour) into an encoder's settings
  at the first picture, gives every sample back before the call returns, and writes what Apple's encoders write:
  units behind their lengths, parameter sets in the format description. VideoToolbox takes a plug-in in its
  folders only if Apple signed it, so the Metal bundle's gate loads a small library that registers both in the
  process, for a process that gets a Metal device; the rest is loaded when the process first decodes or encodes.
  On the A750: seven clips decoded through VideoToolbox, every picture as Apple's software decoder's or ffmpeg's;
  four clips encoded in 32 ways, each decoded in software and measured against its source (38 to 48 dB, bit
  rates within 12% of what was asked); Homebrew's ffmpeg with `-hwaccel videotoolbox`, `h264_videotoolbox` and
  `hevc_videotoolbox`; Google Chrome playing the clips on the card (H.265 among them, which that Chrome cannot
  play without a hardware decoder) and encoding H.264 and H.265 on it with WebCodecs
  ([docs/RECORD.md](docs/RECORD.md#what-the-card-showed-through-videotoolbox)). A file
  `/Library/GPUBundles/ArcXeVideo.off` switches both off.
- **Not there**: the first session of a program that has not used Metal, and sessions in VideoToolbox's own
  service processes, which stay with Apple's decoders and encoders; B-pictures, AV1 and multi-pass in the
  encoder; VideoToolbox's low-latency rate control, which VideoToolbox refuses on such a Mac whatever the encoder
  (Chrome's H.264 in a call is encoded in software as before); Safari and QuickTime, untried; VP9 decode, which
  Mesa's code for it got wrong on this card with or without the HuC and which is switched off; rate control for
  AV1.
- Mesa's patch: a video session is given memory the driver can map; one video queue is offered, not one per
  decoder (two frames of one session decoded at once on two decoders damaged each other); VP9 decode is not
  offered. Two faults fixed on the way, both about the card having two decoders. With one queue offered, Mesa's
  list of a queue's engines was allocated for one entry and filled with two, eight bytes past its end: the
  system's allocator rounds the request up and nothing showed, Chrome's ended its GPU process on it. And Mesa read
  how many bytes an encode had written from the first decoder's register by its fixed address, whichever decoder
  had done the work: of two encodes running at once, the one on the second decoder came out empty. Register
  numbers of the video engine are now made relative to the engine that runs the batch, as those of the render
  engine are.

## 0.26.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.26.0), 2026-12-04. ArcXe 0.26.0, ArcXeFB 0.10.0 (as in
0.24.0), a new Metal bundle with a new build of the shader translator; Mesa's driver in it is 0.25.0's, byte for
byte.

- **The driver made faster**, measured on the A750 in a PC
  ([docs/RECORD.md](docs/RECORD.md#what-the-card-showed-when-it-was-timed)); nothing is to be switched on for it.
  - The Metal driver: a draw costs 443 ns of processor time where it cost 1,529 ns (a command buffer's pools are
    kept for the next, a descriptor set is written only when what it is made of changed, a buffer's offset is
    given when the set is bound); a new texture's set-up does not wait for the card; `getBytes` reads back at
    3,395 MiB/s where it read at 543. A frame of 5,000 draws in Chrome's WebGL takes 12.3 ms where it took 32.
  - ArcXe 0.26.0: a process's new mapping is not announced to the GuC and waited for (as Linux), and the driver
    reads its page tables from its own memory and not from the card: a buffer made, used and released is 59 µs
    where it was 130.
  - What the card itself limits (how much it fills, how many triangles it draws) is as it was.
- **Linux's low-latency hint**, off unless a program asks for it, as on Linux: a queue made with it is one the GuC
  answers with a high frequency at once. `low-latency=2` in the config gives it to every program's queue, `=0`
  switches it off. What it changes on an A750 was not settled. `sysctl debug.arcxe_freq` reads the frequency the
  card's GT runs at.
- `tools/arcxe-bench.m`, the benchmark these figures are from.
- `package/install.sh` stops before it changes `/Library/Extensions` when a kext's backup is not whole, and its
  restore says when a kext could not be put back; `package/fw_fetch.sh` stops when it cannot write the firmware
  file.
- The shader translator's C interface returns an error when the translator panics, instead of ending the program.
- Fixes to the test scripts (`tests/cts/run_cts.py`, `tests/cts/run_subset.sh`, the `tests/metal` scripts).
- Comments and documents brought in line with the code; the documentation reorganized: this page,
  [CONTRIBUTING.md](CONTRIBUTING.md), [docs/README.md](docs/README.md), and the development record split from the
  maintainer's guide ([docs/RECORD.md](docs/RECORD.md), [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md)).
- Checked: host tests 106,795 checks, none failed; on one PC the Metal test program (2,915 checks), the kext's
  client tests, a test program's web view (19 checks), Chrome's WebGL and WebGPU, a sleep and wake. Not compared
  with Linux on the same card; nobody looked at the screen; no game was tried.

## 0.25.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.25.0), 2026-12-02. ArcXe 0.25.0, ArcXeFB 0.10.0 (as in
0.24.0), a new Metal bundle.

- **WebKit's GPU process on the card**, off unless asked for. With `--webkit` the installer puts the bundle where the
  sandbox of `com.apple.WebKit.GPU` may load it (CoreTypes' firmlinked folder, with a link in `/Library/GPUBundles`)
  and puts that process on the list. Safari, Mail's messages and every web view draw through it. An update of macOS
  may empty that folder: install again then.
- **Calls by number**: WebKit's sandbox lets through only the call numbers of Apple's own GPUs without a line in the
  log, so ArcXe 0.25.0 takes every call as call 256 too (interface version 3). With an older kext the bundle works
  and every call is logged.
- The Metal bundle does without what that sandbox does not allow: Mesa's layer without `/dev/null` and
  `/dev/urandom`, and inside a sandbox the shader store writes through a mapping and deletes nothing. It has
  `setOwnerWithIdentity:`, which WebKit calls.
- Checked: host tests 104,174 checks, none failed; a test program's web view on one PC: a 2D canvas, WebGL 1 and 2
  and WebGPU drawn by the A750, 19 checks. Not tried: Safari itself, Mail, pages from the web.

## 0.24.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.24.0), 2026-12-02. ArcXe 0.24.0, ArcXeFB 0.10.0, a new
Metal bundle.

- **HDMI** (from ArcXe 0.23.0), with the display settings of a take-over: EDID over DDC, the clock from Linux's 44
  HDMI settings for the A750's PHY, TMDS up to 340 MHz (no 4K at 60 Hz), HDMI mode with an AVI infoframe or DVI mode;
  no audio, no deep colour. `display-force-port=<n>` for a connector whose hot-plug pin never comes up.
- **A third monitor**: `display-heads=3`, DisplayPort monitors taken before HDMI ones. Both off unless asked for.
- **System sleep and wake**, always on: the video memory in use is copied to system memory before a sleep and put
  back at the same places after the wake, the GuC loaded again and the same monitors lit; WindowServer and the
  programs carry on.
- Fixed in the Metal bundle: its gate reads `ArcXeBringUpEnded` before `ArcXeServing`, so a bring-up that ends
  between the two reads no longer refuses WindowServer its device.
- Checked: host tests 104,174 checks, none failed, two sleeps and wakes among them; one PC with two DisplayPort
  monitors and an HDMI one, and sleeps in which the card lost its power.

## 0.22.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.22.0), 2026-12-02. ArcXe 0.22.0, ArcXeFB 0.8.0, a new
Metal bundle. The three go together.

- **Frames shown where they are drawn**, off unless asked for: with `display-flip=1` neither of the two copies of a
  frame is made. The Metal driver in WindowServer draws a display's frame into an image the display engine can read,
  the display pipe points the monitor's plane at it, and the pointer is on the card's cursor plane. A frame that
  cannot be shown so is copied as before.
- `tools/arcxe-report.sh` says how many frames were shown so and how many were copied.
- Checked: host tests 103,544 checks, none failed; on one PC with two monitors, 1,828 of 1,839 frames in seven minutes
  of use shown from the buffer they were drawn into.

## 0.21.1

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.21.1), 2026-11-30. The kexts of 0.21.0 (the same bytes),
a new Metal bundle: on a machine with 0.21.0, only the bundle needs installing, with no restart.

- **Programs that draw with Vulkan**, through MoltenVK: texture buffers (Vulkan's texel buffers), what a fragment
  function takes joined to what the vertex function hands on by name instead of by order, and
  `maxThreadgroupMemoryLength`.
- Checked: host tests 103,174 checks, none failed; Minecraft 26.3 with its graphics set to prefer Vulkan, in one world
  for some minutes, found right by the PC's owner.

## 0.21.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.21.0), 2026-11-30. ArcXe 0.21.0, ArcXeFB 0.7.0, a new
Metal bundle.

- **Every program on the card**, off unless asked for: `--apps --all` writes a star alone on the list, with
  `loginwindow` and `SecurityAgent` taken off again; a line `!<name>` (`--deny`) takes any program off; the config
  gets `client-sysmem-mb=` for the programs' memory.
- What it took: functions that walk a buffer with a pointer (SwiftUI's shapes and gradients) and linked functions
  (its effects) in the translator and the driver; 512 connections instead of 64; half of the video memory the
  processor reaches kept for page tables; a program told "no device" instead of ended when the card had no memory
  for it; a texture the Memoji picker asks for.
- Checked: host tests 103,133 checks, none failed; the translator's suite, 2,290 pass; on one PC, a desktop session
  and 38 of macOS's own applications, minutes each.

## 0.20.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.20.0), 2026-11-29. ArcXe 0.20.0, ArcXeFB 0.7.0, the Metal
bundle of 0.19.0 (the same bytes). The two kexts go together.

- **Hot-plug**, off unless asked for: with `display-hotplug=1` a DisplayPort monitor may be unplugged and plugged in
  while macOS runs, and a second monitor may come after a boot with one. The last display macOS has is never taken
  away. The driver looks at the hot-plug pins four times a second.
- Checked: host tests 102,840 checks, none failed; on one PC with two monitors, over three boots, cables pulled one at
  a time and both at once.

## 0.19.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.19.0), 2026-11-29. ArcXe 0.19.0, ArcXeFB 0.6.0, a new
Metal bundle. Both new things are off unless asked for.

- **A second monitor**: with `display-heads=2`, a second DisplayPort monitor plugged in at boot becomes a second
  display in macOS, on a second pipe.
- **Programs on the card**: `--apps` gives the processes on a list a Metal device too, and sets `client-any-user=1`.
  The list names the one program tried: Google Chrome, whose GPU process then draws pages, WebGL, WebGL 2 and WebGPU
  on the card.
- Checked: host tests 102,486 checks, none failed; on one PC with two 2560 x 1440 monitors, two boots with two
  displays; Chrome 158 fully accelerated, with WebGL's conformance pages run.

## 0.18.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.18.0), 2026-11-29. ArcXe 0.18.0, ArcXeFB 0.5.0, the Metal
bundle of 0.16.0.

- **Mode setting**, off unless asked for: the driver can drive the card's display engine for one DisplayPort monitor
  (ArcXe 0.17.0, `display=1`); on a PC whose firmware lit the card it takes that picture over
  (`display-takeover=1`) and lets macOS set the monitor's modes (`display-modes=1`). In a virtual machine,
  `display-mirror=1` copies the emulated screen to the card's output.
- If the driver's first mode set of a take-over fails twice, the screen stays dark until a restart.
- Checked: host tests 102,302 checks, none failed; one PC with one 2560 x 1440 monitor, eleven modes from 60 to
  250 Hz set through WindowServer; nine modes in a virtual machine.

## 0.16.3

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.16.3), 2026-11-28. ArcXe 0.16.3, ArcXeFB 0.4.1, the Metal
bundle of 0.16.0.

- **The accelerated desktop on a physical PC** (Ryzen 5 4500, Arc A750, macOS 26.7.3), on the card's firmware-lit
  display at 2560 x 1440. It took four fixes: the installer sets the bundle's file modes itself (an archive unpacked
  on FAT or exFAT left it unreadable); ArcXeFB draws the pointer itself (`arcxefbcursor=0` switches that off); a
  one-byte variant of AMD's "Fix PAT" patch (README, "Requirements"); and `boot-args` listed under OpenCore's
  `NVRAM > Delete`.
- `tools/arcxe-report.sh` opens with "desktop acceleration": whatever still keeps the desktop off the card.
- Checked: host tests 101,672 checks, none failed; on that PC, the desktop judged right by eye, pointer included.

## 0.16.0

[Release](https://github.com/ctytech/arcxe/releases/tag/v0.16.0), 2026-11-28. ArcXe 0.16.0, ArcXeFB 0.3.0 and the
Metal bundle: the first public build. **Superseded by 0.16.3**, which fixes the faults found since.

- `install.sh --desktop` and `desktop=1`: the driver brings the card up at every boot and offers WindowServer a Metal
  device and the display pipe.
- Checked: host tests 101,655 checks, none failed; the accelerated desktop in a virtual machine with an Arc A750
  passed through, on two boots in a row.
