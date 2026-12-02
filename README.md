# ArcXe

An experimental graphics driver for Intel Arc A-series cards (DG2: A750, A770, A580, A380, A310 and the mobile
parts) on macOS 26, for OpenCore machines. It brings the card up in a kernel extension that runs the logic of
Linux's `xe` driver, renders through Mesa's Vulkan driver, puts a Metal driver on top of that, and lets
WindowServer composite the desktop on the card.

**This is a development project, not a finished driver.** Read "What works" and "What does not" before installing
it anywhere you care about, and "What it does to your system's security" before installing it at all.

## What works

Checked on one model of card, an Arc A750, under macOS 26.6.1 (build 25G76) with OpenCore 1.0.7, and the desktop
also under macOS 26.7.3 (25G342):

| | |
|---|---|
| The card | identified, GuC firmware loaded and authenticated, the render and copy engines running jobs, video memory managed, interrupts, Intel's workarounds, frequency control. Self-tested stage by stage at each start (45 stages) |
| Vulkan | Mesa's Intel driver (ANV, `mesa-26.3.0-rc3`) built for macOS on top of the kext, without a window system. Of a 252,646-case subset of Khronos's conformance tests, 170,626 pass, 82,017 are not supported, 3 do not pass (none through this driver's doing) |
| Metal | `ArcXeMTLDriver.bundle`, loaded by Metal.framework itself: what ordinary Metal programs use, compared result for result with an Apple GPU; Core Image, MetalKit, Metal Performance Shaders, SpriteKit and SceneKit draw through it. The device says it is of GPU family Mac2 (and Common1 to Common3), which is what programs ask before they use a device at all; of what those families name, tessellation is not there yet, and indirect command buffers only as far as the processor fills them |
| Programs | **Google Chrome draws on the card** (since release 0.19.0; 0.18.0 does not have it): its sandboxed GPU process gets a Metal device, `chrome://gpu` lists compositing, rasterization, WebGL, WebGL2 and WebGPU as hardware accelerated, and pages, WebGL and WebGPU content are drawn by the A750. Which programs get a device is a list. **The list may say "every program"** (since release 0.21.0: its kext and its Metal bundle): on one PC a desktop session and 38 of macOS's own applications ran so, each with a Metal device, for minutes ("Programs on the card" below says what that showed and what is still missing). **WebKit's GPU process** (Safari, every web view) draws WebGL and WebGPU on the card too when the bundle is installed with `--webkit` (ArcXe 0.25.0, on the branch `apps-on-card`, not in a release yet; tried with one program's web view) |
| The desktop | **WindowServer composites on the card**, and a display pipe of the project's own brings each frame to the screen: by copying it, as installed, or, since release 0.22.0 and with one setting, by showing it where it was drawn. Seen in two setups: a virtual machine with the card passed through (logged in, used, and left running for about an hour), and one physical PC whose firmware lights the card's own display at 2560 x 1440 (copied: 5 ms a frame, the pointer drawn by the driver; first minutes only, so far). **With `display-flip=1` no frame is copied** (off unless asked for: the display's plane is pointed at the image the frame was drawn into, and the pointer is on the card's cursor plane; that PC, two monitors, minutes) |

How each of these was checked, with the numbers, is in [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md); the latest
state of the work is the top of [docs/HANDOFF.md](docs/HANDOFF.md).

## What does not

- **Mode setting is new and narrow** (ArcXe 0.17.0 and 0.18.0). The driver can light
  one DisplayPort monitor itself: it reads the card's configuration table and the monitor's EDID, trains the
  link and runs a pipe on a framebuffer of its own, in any mode the monitor lists that the link carries
  (`display=1` in the config, or `sudo sysctl debug.arcxe_display=2560x1440@144`). On a PC whose firmware lit
  the card it can take that picture over with the desktop left on it (`display-takeover=1`), and then give
  macOS the monitor's name, resolutions and refresh rates, so that System Settings changes them
  (`display-modes=1`): run on one PC with one monitor (2560 x 1440, 60 to 250 Hz, and its smaller modes), over a few boots and
  for minutes each; the machine's owner looked at the screen, a resolution change included, and found it right. In a
  virtual machine macOS still sees the emulated adapter's one
  mode, and the desktop is copied to the card's output (`display-mirror=1`). What it does not do: HiDPI or scaled
  modes, a resolution larger than the memory the firmware's picture left. Both settings are off unless asked for.
- **A second monitor is newer still** (ArcXe 0.19.0 with ArcXeFB 0.6.0). With
  `display-heads=2` beside the three settings above, a second DisplayPort monitor that is plugged in at boot
  becomes a second display in macOS, with its own resolutions and refresh rates, composited on the card like
  the first: run on one PC with two 2560 x 1440 monitors, over three boots and for minutes each. A third
  monitor and HDMI came with release 0.24.0 (below).
- **HDMI and a third monitor** (ArcXe 0.23.0 with ArcXeFB 0.9.0 and a fix to the Metal bundle; since release
  0.24.0). With `display-heads=3` beside the settings above, a third monitor that is plugged in at boot
  becomes a third display in macOS, and a monitor on one of the card's HDMI connectors is lit as well: its EDID
  read over DDC, the clock taken from Linux's tables, at most 340 MHz of TMDS (no scrambling, so no 4K at 60 Hz),
  in HDMI mode with an AVI infoframe to an HDMI monitor and in DVI mode to a DVI one; no audio, no deep colour.
  DisplayPort monitors are taken first. Run on one PC with two 2560 x 1440 DisplayPort monitors and a 1920 x 1080
  HDMI one, over a few boots and for minutes, with frames shown where they are drawn on all three; the machine's
  owner looked at the HDMI monitor and found it right (an earlier HDMI monitor had flickered in DVI mode). On that PC the
  HDMI connector's hot-plug pin never says a monitor is there, so the config names the port
  (`display-force-port=3`); unplugging the HDMI monitor while macOS runs has not been tried.
- **System sleep and wake are the newest** (ArcXe 0.24.0 with ArcXeFB 0.10.0; since release 0.24.0; nothing to
  switch on). The driver lets the machine sleep and brings the card back after it. Before the sleep it copies the
  video memory in use to system memory and writes down which heads are lit. After the sleep it loads the GuC
  again, puts the video memory back at the same places, and lights the same monitors. WindowServer and the
  programs carry on with their buffers as they were. Run on one PC with three monitors: sleeps of a few seconds,
  in which the card kept its power, and three 3-minute sleeps in which it lost its power. The card was back about
  0.4 s into the wake, with some 650 MiB of video memory put back and all three monitors lit, and the desktop
  carried on. That PC woke within seconds of every sleep until a diagnostic kext (`tools/wakediag`) stopped its
  CPU's USB controllers from waking it ("Sleep is new", below).
- **Frames shown where they are drawn** (since release 0.22.0: ArcXe 0.22.0 with ArcXeFB 0.8.0 and that release's
  Metal bundle; the three go together). Until then every frame of the desktop was copied twice: by the
  card out of the image it was drawn into, into the memory of the surface macOS presents, and by the kernel from
  there onto the screen (some 5 ms of a processor for each frame of 2560 x 1440). With `display-flip=1` in
  `/Library/ArcXe/config` beside `desktop=1` and the display settings above, neither copy is made: the Metal driver
  in WindowServer draws a display's frame into an image the display engine can read, the display pipe points the
  monitor's plane at that image and answers when the vertical blank has taken it, and the pointer is on the card's
  cursor plane. Run on one PC with two 2560 x 1440 monitors for minutes, a resolution change and an unplugged
  monitor included; its owner looked at the screens and found them right. Off unless asked for: add the line to
  the config by hand and restart (take it out and restart for the copies again). A frame that cannot be shown so
  (a head the driver did not light, as in a virtual machine or on a firmware's picture that was not taken over; a
  surface that is not the screen's size) is copied as before. Not measured: frames a second.
- **Hot-plug** (ArcXe 0.20.0 with ArcXeFB 0.7.0, since release 0.20.0). With `display-hotplug=1` in
  `/Library/ArcXe/config` beside those settings, a monitor may be unplugged and plugged in while macOS runs, the
  same one or another, into the same port or another, and a second monitor may be plugged in after a boot with
  one: run on that PC for some minutes, cables pulled one at a time and both at once. The driver looks at the
  card's hot-plug pins four times a second; it takes no display interrupt. One thing it does on purpose: the last
  display macOS has is not taken away when its monitor goes (its output goes dark, macOS keeps the display),
  because WindowServer aborted when it was left with none. Without the setting a monitor must be there at boot and
  stays "connected" for good.
- **The accelerated desktop is new on real hardware.** On the first physical PC it was tried on, the card itself
  dropped off the PCI bus early in many boots (with Apple's framebuffer too) and no desktop was composited there.
  On a second PC it runs on the card's own firmware-lit display; that has been watched for minutes, not days.
- **Every frame is copied, unless you ask otherwise.** As installed, the compositor draws into a surface, the card
  copies the frame into that surface's memory and the kernel copies it from there to the screen's memory: fine for
  a desktop, not what the card can do. Since release 0.22.0 the line `display-flip=1` in `/Library/ArcXe/config`
  switches both copies off where the driver itself lit the monitor ("Frames shown where they are drawn", above):
  it is not the default because one PC has run it, for minutes. In a virtual machine, and on a firmware's picture
  that was not taken over, frames are copied with or without it.
- **Sleep is new.** It has run on one PC, for a handful of sleeps of up to three minutes. Not done or not tried:
  hibernation; a sleep with a Metal program or a game running; taking away the mappings of video memory that
  processes hold (what a process writes there between the copy and the wake is lost; WindowServer draws nothing
  then); a sleep while the driver is still bringing the card up (the card is left wedged at the wake). Display
  sleep does not switch the monitors off. A machine that wakes again at once is the firmware's doing, not the
  driver's: [docs/HANDOFF.md](docs/HANDOFF.md), section 0l, says how that PC's wake source was found.
- **GPU family Mac2 and no more.** Programs that ask for Metal 3 (mesh shaders, ray tracing, most games) get a
  "no", and of what Mac2 names, tessellation is not there, nor an indirect command buffer that a shader fills
  on the card: a program that uses them is told so at the call. A shader the translator cannot translate gives
  a listed program a pipeline that draws nothing, and a line in the log. No video decode or encode engines (a browser decodes video on the processor), no
  compute-only queues.
- **Programs are new.** One browser was tried by name (Google Chrome 158). With every program given a device
  (the list's star) a desktop session and 38 of macOS's own applications were started on one PC and watched for
  minutes each, by what they logged and whether they stayed up; nobody has worked in them, and what their
  windows show was not compared with anything. Each program that is given a device finds what the driver has
  not: a function the translator cannot translate draws nothing, and a call that is not there answers nil.
  Known to be missing for them: tessellation (a Memoji), writing an sRGB texture from a kernel (the same),
  binary archives, and what is listed under "Programs on the card". **Safari and every program that shows web
  pages through WebKit stay off the card** unless the bundle is installed with `--webkit` (ArcXe 0.25.0, not in
  a release yet: "WebKit" under "Programs on the card"); that has been tried with one test program's web view, for
  seconds, not with Safari itself. WindowServer is still told
  GPU family Common1: Core Animation chooses other shaders for Mac2, one of which the shader translator cannot
  translate yet.
- **Not hardened by time.** The longest desktop session so far is about an hour. Two private Metal methods that
  WindowServer needs were found the hard way, by WindowServer ending; there may be more
  (`tools/arcxe-regid.m --inherited` lists the candidates).
- Only an A750 has run it. The other DG2 cards are matched by their IDs and nothing else is known about them.
  macOS 15 is accepted by the kexts and has not been tried.

## What it does to your system's security

It needs a machine set up in a way you would not want for daily use, and you should understand that first:

- **System Integrity Protection relaxed**: kext signing off and filesystem protections off (the kexts are not
  signed by Apple and go into `/Library/Extensions`).
- **AMFI's signature enforcement off for the whole system**: boot argument `amfi_get_out_of_my_way=0x1` (or
  `amfi=0x80`). The Metal driver is an ad hoc signed bundle, and WindowServer loads no such code otherwise. With
  that argument macOS no longer enforces code signatures, library validation or entitlements for any process.
  [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md), "The security question", says what that means.
- The kext hands the card physical addresses of host memory and lets processes (root's by default) submit their
  own GPU commands. It was written to find out how the card works, not to withstand a hostile program.
- **With programs on the card (`--apps`): every user's processes may open the card**, not root's alone
  (`client-any-user=1`). The list of process names decides who is *given* a Metal device by the driver bundle; it
  is not a lock. A process that wants the card can open the kext's user client itself, whatever its name, and a
  browser's GPU process draws what web pages send it.

Use a machine or a virtual machine kept for this.

## Requirements

- An Intel Arc A-series (DG2) card. Resizable BAR: **BAR 2 must be smaller than 4 GiB when macOS starts** (macOS
  cannot place a larger one and the driver then has no window onto video memory). On a PC: Resizable BAR off, or
  OpenCore's `Booter > Quirks > ResizeAppleGpuBars = 0`. Under a hypervisor: set the size on the host before the
  VM starts ([docs/TEST-VM.md](docs/TEST-VM.md) has how, for Proxmox). Everything here ran with 256 MiB.
- macOS 26 (x86_64) booted by OpenCore; in the firmware, Above 4G Decoding on and CSM off.
- **On an AMD processor: a different "Fix PAT" kernel patch.** Both of the usual AMD patch sets' (Algrey's and
  Shaneee's) leave macOS without write-combining for a card's memory, and the pipe then writes every frame it
  copies to the screen uncached (0.45 s a frame of 2560 x 1440 was measured; since 0.16.3 an expected 50 ms). Disable both
  and add one that is Algrey's with a single byte changed, so that the entry macOS uses for write-combining is
  write-combining, as on Intel: `Kernel > Patch`, Identifier `kernel`, MinKernel `24.0.0`, MaxKernel `25.99.99`,
  Find `89C081E2FFFF00FF81CA000000000F30`, Mask `FFFFFFFFFFFFFFFFFFFF00000000FFFF`,
  Replace `89C0B806010700BA060101000F309090`. With it a frame took 5 ms on the one AMD machine it was tried on
  (a Ryzen 5 4500). The patch sets' authors chose their values for other graphics cards; what this one does to
  those is not known.
- OpenCore: `csr-active-config` with kext signing and filesystem protection off (`03080000` works),
  `Misc > Security > SecureBootModel = Disabled`, `Kernel > Quirks > DisableIoMapper = true`, no `-wegnoegpu` and
  no `disable-gpu` property for the card.
- Boot arguments: `amfi_get_out_of_my_way=0x1` (above; AMFIPass does not replace it); `arcxefb=1` on a PC whose
  firmware lights the card, or `arcxefb=2` in a virtual machine whose console is an emulated adapter; and
  `gfxrst=4` if WhateverGreen is loaded. Without all of them the kext still brings the card up and the desktop
  stays on the software compositor. **List `boot-args` under `NVRAM > Delete` (same GUID) too**: OpenCore's
  `NVRAM > Add` does not replace a variable that is already stored, so without that the arguments of some
  earlier boot stay in force however the configuration is edited. `nvram boot-args` in a terminal shows what
  macOS really got.
- For building: the Command Line Tools. The kexts build in a minute anywhere, on Apple silicon too. Mesa and the
  Metal bundle need a toolchain of several gigabytes ([docs/DEVELOPMENT.md](docs/DEVELOPMENT.md), "Build and test").

## Install

From a release archive ([Releases](https://github.com/ctytech/arcxe/releases): kexts and Metal bundle built), or from a checkout in which `build/build_kexts.sh` and
`build/build_metal.sh` have run, on the machine with the card:

```bash
sudo package/install.sh --desktop --dry
```

```bash
sudo package/install.sh --desktop
```

The first changes nothing and runs every check, a test build of the kernel collection among them. The second
backs up what it replaces (`/Library/ArcXe/backup/`), installs `ArcXe.kext` and `ArcXeFB.kext`, fetches Intel's
GuC firmware from kernel.org's linux-firmware, installs the Metal bundle into `/Library/GPUBundles`, rebuilds the
Auxiliary Kernel Collection, writes the settings below to `/Library/ArcXe/config`, and tells you which boot
arguments are still missing. It does not touch OpenCore: add those arguments yourself, then restart.

```
level=8
auto=1
desktop=1
boot-settle-ms=2000
```

`desktop=1` is what makes the driver bring the card up at every boot and offer the first WindowServer of the boot
a Metal device and the display pipe. Without it (`sudo package/install.sh` alone) the kext is installed and waits:
it does nothing at boot beyond what `level` and `auto` say, and the desktop stays on Apple's software compositor.

### Programs on the card

With the desktop alone, WindowServer is the only process that has a Metal device: every other program is told
"no device" by the driver bundle and goes on as on a Mac without a GPU (in Chrome, `chrome://gpu` lists every
feature as disabled or software only, and WebGL is not available). To let programs draw on the card (since
release 0.19.0: 0.18.0 has neither the option nor what it needs in the Metal bundle):

```bash
sudo package/install.sh --desktop --apps
```

It does what `--desktop` does and two things more: the line `client-any-user=1` in `/Library/ArcXe/config`, which
lets processes that are not root's open the card, and a list of the processes that are given a Metal device,
`/Library/GPUBundles/ArcXeMTLDriver.allow`, with the one program that was tried:

```
Google Chrome Helper*
```

One name to a line; a line that ends in a star stands for every name that begins so (a browser's helpers are
several programs, and which of them draws has changed between versions); `*` alone is every process ("Every
program" below). Add a program with `--allow '<name>'` (the name of its executable, as Activity Monitor
shows the process; other browsers of the same engine and applications built on it draw in a helper of their own
name, "Chromium Helper (GPU)", "Code Helper (GPU)" and the like, none of which was tried), or by hand: the
file is root's, and a process is asked once, when it first uses Metal, so restart the program after a change.
The config is read when the card is brought up: `client-any-user=1` needs a restart of the machine. (The
installer writes the config anew: lines added by hand, the display settings for one, have to be added again.)
On a machine that has the desktop already, the same without reinstalling the kexts:

```bash
sudo package/install_metal.sh --bundle out/metal/ArcXeMTLDriver.bundle --allow 'Google Chrome Helper*'
```

```bash
echo client-any-user=1 | sudo tee -a /Library/ArcXe/config
```

and a restart. `tools/arcxe-report.sh` has a section "programs on the card": the list, whether the config lets
users open the card, which processes have it open, who was given a device in the last half hour, and who was
refused after that with the reason. In Chrome, `chrome://gpu` then says "Hardware accelerated" for compositing,
rasterization, WebGL, WebGL2 and WebGPU, with "ANGLE (Intel, ANGLE Metal Renderer: Intel(R) Arc(tm) A750
Graphics (DG2) ...)" as the renderer. The first seconds of a page that has new shaders are slow: every shader
goes from Metal's intermediate code to the card's, and what is kept of that on disk a sandboxed process may
not be allowed to write.

**Every program.** (Since release 0.21.0: it needs that release's kext and its Metal bundle.)

```bash
sudo package/install.sh --desktop --apps --all
```

writes a star alone on the list, takes two processes off it again, and gives the programs' buffers more of the
machine's memory than the default:

```
Google Chrome Helper*
*
!loginwindow
!SecurityAgent
```

A line that begins with `!` takes a process off the list whatever else names it, by its name or by a prefix
with a star (`--deny '<name>'` writes one). `loginwindow` and `SecurityAgent` are taken off because a fault of
the driver inside them would end the login session or stand in front of a password dialog; neither was ever
given a device. WindowServer is not on any list: its device is the boot session's. In
`/Library/ArcXe/config` the installer adds `client-sysmem-mb=<a quarter of the machine's memory, between 1024
and 16384>`: a program that only holds a device costs about 12 MiB of wired system memory, and all programs
together may hold what that line says (1024 MiB without it).

What this was tried with, on one PC (Ryzen 5 4500, 64 GiB, macOS 26.7.3, two monitors), on 2026-11-30:

- A login with the star on the list: Finder, Control Center, Notification Center, Spotlight, the wallpaper,
  the input menus, the icon service and ten more of the session's own processes each got a device (17
  processes, 38 connections to the kext); WindowServer composited on the card as before.
- 38 of macOS's applications started one after another and left open for some seconds each (Preview, Maps,
  Chess, TextEdit, Calculator, Notes, Photos, QuickTime Player, System Settings, Weather, Stocks, Freeform,
  Music, Books, App Store, Font Book, Photo Booth, Calendar, Contacts, Reminders, Mail, Messages, News,
  Podcasts, TV, Clock, Home, Shortcuts, Dictionary, Stickies, Tips, Journal, Passwords, Safari, Terminal,
  Activity Monitor, Console, Disk Utility): every one stayed up, none left a crash report.
- 40 copies of the test program started at once beside that session: each got a device and passed its 252
  checks (120 connections open at the peak).

What it took, each found by doing the above: SwiftUI's renderer draws every path and gradient with functions
that walk a buffer with a pointer (the translator now makes the pointer an index) and its effects with a
function linked into another (the driver now links them); the kext served 64 connections and a program makes
two (512 now); the part of video memory the CPU reaches, 192 MiB on this card, was used up by twenty programs'
mapped buffers and left the next one no page tables (half of it is kept for them now); and Mesa wrote through
a null pointer when a batch could not grow, which ended whatever program was asking for its device (it fails
now, and the program runs without one). [docs/HANDOFF.md](docs/HANDOFF.md), section 0h, has the account.

**A program that draws with Vulkan.** (Since release 0.21.1: it needs that release's Metal bundle. Its kexts
are 0.21.0's, unchanged: on a machine that has 0.21.0, `sudo package/install_metal.sh --bundle
out/metal/ArcXeMTLDriver.bundle` from the unpacked folder is all there is to install, with no restart; programs
started afterwards have the new bundle.)
Vulkan on macOS is MoltenVK on Metal, so such a program is one more program on the list. One was tried, on the
same PC on 2026-11-30: Minecraft 26.3 with its graphics set to prefer Vulkan (MoltenVK 1.4.2, the Sodium mod
drawing the terrain), in one world for some minutes. With release 0.21.0's bundle it draws entities and
particles only. What it took: texture buffers (Vulkan's texel buffers, which the terrain and the clouds are
drawn with), and joining what a fragment function takes to what a vertex function hands on by name instead of
by order (the game builds its texture atlas with a pair that needs it). With both, the PC's owner looked at
the world and found it right. No other Vulkan program was started, and nothing was measured.
[docs/HANDOFF.md](docs/HANDOFF.md), section 0i.

**WebKit: Safari, Mail and every web view.** (ArcXe 0.25.0 and its Metal bundle, on the branch `apps-on-card`;
not in a release yet.) WebKit draws in a process of its own, `com.apple.WebKit.GPU`, whose sandbox maps code only
from folders of the system: from `/Library/GPUBundles` it may read the bundle and not load it. With

```bash
sudo package/install.sh --desktop --apps --all --webkit
```

(or `sudo package/install_metal.sh --bundle out/metal/ArcXeMTLDriver.bundle --webkit` on a machine that has the
rest) the bundle goes into `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/ArcXe`, a folder of
the data volume that macOS shows inside the system's own (a firmlink), and `/Library/GPUBundles` has a link to it;
every process finds the driver as before. It needs SIP's filesystem protection off, as the kexts do, and an
update of macOS may empty that folder: install again then. `--webkit` also puts `com.apple.WebKit.GPU` on the
list (the star covers it already). Tried on the same PC on 2026-12-02 with one program's web view
(`tools/arcxe-webkit.m`, `tests/webkit/webkit.sh`): a 2D canvas, WebGL 1 and 2 and WebGPU (a triangle and a
kernel) drawn by the A750 in WebKit's GPU process and read back right, 19 checks. WebKit tells pages "Apple GPU"
as the renderer whatever the GPU is. The kext matters too: WebKit's sandbox lets through only the call numbers of
Apple's own GPUs without a line in the system log, and ArcXe 0.25.0 takes every call by one of those numbers;
with an older kext the bundle works and every call is logged. Safari's own window, Mail and pages from the web
were not tried. [docs/HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md), "WebKit's GPU process".

What a program may still find missing, each said in the log when it is met (`tools/arcxe-report.sh`, "missing
for a program"): tessellation, an sRGB texture written by a kernel, binary archives, tiled textures, video
decoding on the card. **Nobody has looked at these programs' windows for long or worked in them**: that they
start, stay up and log nothing is what was seen. If a program does not get on with the driver, take it off:
`sudo package/install_metal.sh --bundle <the installed bundle> --deny '<name>'`, and start it again.

After the restart:

```bash
tools/arcxe-report.sh
```

prints what the driver found and did, and first of all, under "desktop acceleration", anything that still keeps
the desktop off the card (a missing boot argument, a framebuffer kext that did not start, a Metal driver that
WindowServer could not read or was not allowed to load), each with what to do about it. It needs no root. And

```bash
/usr/bin/log show --last 10m --predicate 'process == "WindowServer" AND eventMessage CONTAINS "BootSet"'
```

says `BootSet=M` when WindowServer composites with Metal and `BootSet=S` when it does not. On the test VM the
login window appears about 75 seconds after the VM starts (a minute of that is WindowServer waiting for the
emulated adapter, which the driver holds, to announce itself), and on some boots four minutes later still, when
that VM's kernel waits on a processor node of its own ([docs/TEST-VM.md](docs/TEST-VM.md)).

To remove everything:

```bash
sudo package/uninstall.sh
```

## If something goes wrong

- **The desktop is still drawn in software** (`BootSet=S`, and it feels like it): `tools/arcxe-report.sh`, the
  section "desktop acceleration". The usual reasons are boot arguments that are not there yet.
- **The desktop repaints slowly, from the top down**: the same section says how long a frame takes to copy and
  how fast the screen's memory and a frame's surface are read and written. (With `display-flip=1` it also says
  how many frames were shown without a copy, and why not if none was.)
- **WindowServer ends** (the screen flashes back to the login window): the driver withdraws everything it gave it
  within a few hundredths of a second, and the WindowServer that follows is given nothing and composites in
  software until the next boot. The report in `/Library/Logs/DiagnosticReports` says why the first one ended.
  After two boots in a row in which that happens within 20 seconds, `desktop=1` stops offering the device until
  `/Library/ArcXe/desktop-guard` is removed.
- **The pointer is missing or wrong**: boot argument `arcxefbcursor=0` gives the framebuffer back IOFramebuffer's
  own software cursor (which the display pipe paints over: use it to tell the two apart, not to work).
- **A program draws wrongly, or its window stays empty**: take its line out of
  `/Library/GPUBundles/ArcXeMTLDriver.allow` and start it again; it is then told "no device" as before.
  `ARCXE_METAL=0` in a program's environment does the same for one start. What the driver did not have is in the
  system log (`log show --last 10m --predicate 'eventMessage CONTAINS "ArcXeMTL"'`), a line for each call
  that "is not in this driver yet".
- **Chrome still says "Software only"**: `tools/arcxe-report.sh`, the section "programs on the card". The usual
  reasons: no `client-any-user=1` (or no restart since), a list that is not root's, or Chrome started before the
  list was written. Chrome also stops using a GPU after its GPU process has ended a few times in a row, until
  it is started again.
- **To switch the acceleration off**: `sudo sysctl debug.arcxe_metal=0` ends it for this boot;
  `desktop=0` in `/Library/ArcXe/config` (or `level=0`) for the boots after; boot argument `-arcxeoff` keeps both
  kexts off the card altogether; safe mode (`-x`) loads no third-party kext.
- **The machine hangs at boot**: every step of the bring-up is written to `/Library/ArcXe/trace.log` and forced
  to disk before it runs, so the last line is the step that did not return; and after an attempt that never
  ended the driver stays off at later boots until the trace is removed or `install.sh` is run again.

## How it is put together

```
WindowServer -> Metal.framework -> ArcXeMTLDriver.bundle (metal/) -> shader translator (translator/) -> SPIR-V
             -> libvulkan_intel.dylib (Mesa ANV + anv/) -> ArcXeUserClient -> ArcXe.kext -> the card
WindowServer -> IOPresentment -> the kext's display pipe: each frame's IOSurface copied to the screen's memory,
                                 or (display-flip=1) the display's plane pointed at the image it was drawn into
ArcXeFB.kext -> the IOFramebuffer on the picture somebody else lit (class ArcXeIntelFramebuffer)
```

| Path | What |
|---|---|
| `kexts/ArcXe/` | The kernel extension: `core/` is the bring-up and the client interface, ported file by file from Linux `xe` (v6.12) to plain C over a small OS layer (`os/xe_os.h`); `ArcXe.cpp` and `os-xnu.cpp` are that layer on XNU and the IOKit driver, with the accelerator service, the AGDC object and the display pipe |
| `kexts/ArcXeFB/` | The framebuffer kext |
| `vendor/linux/` | Intel's register, command and GuC interface headers from Linux v6.12, unmodified |
| `anv/` | What Mesa needs to run on the kext: a patch to Mesa's own files and the layer that turns its DRM calls into calls to ArcXe. Mesa itself is fetched by the build |
| `metal/` | The Metal driver bundle: Metal's objects on Vulkan |
| `translator/` | The shader translator (Metal's AIR to SPIR-V): metal2vulkan with changes. **LGPL-3.0-or-later**, a library of its own |
| `tests/host/` | A register-level model of a DG2 card and the tests that run the kext's core on it, with no card: `tests/run.sh` |
| `tests/metal/`, `tests/cts/`, `tests/browser/`, `tools/` | The test programs and scripts for the card itself; `tests/browser/` drives a Chrome on the machine with the card from another Mac |
| `package/`, `build/` | Install, uninstall, firmware fetch; the builds |
| `docs/` | [HOW-IT-WORKS.md](docs/HOW-IT-WORKS.md): the design, and what was read in macOS to get here. [DEVELOPMENT.md](docs/DEVELOPMENT.md): status, results, every setting, building, what is left. [HANDOFF.md](docs/HANDOFF.md): the working log, newest first. [TEST-VM.md](docs/TEST-VM.md): the virtual machine it is developed in |

## Build and test

```bash
tests/run.sh
```

```bash
build/build_kexts.sh
```

The first runs the kext's core on the simulated card (about 100,000 checks, a minute); the second writes
`out/kexts/ArcXe.kext` and `out/kexts/ArcXeFB.kext`. Building Mesa, the translator and the Metal bundle, running
the conformance tests and the Metal regressions on a card, and every key of `/Library/ArcXe/config`, are in
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md). `build/make_release.sh` packs the built pieces and the install
scripts into one archive.

## Licence and credits

MIT (see `LICENSE`), except `translator/`, which is **LGPL-3.0-or-later** (metal2vulkan by Anees Iqbal with
NullMoth's changes and this project's; `translator/LICENSE`, `NOTICE`). It is built as a library of its own that
the Metal driver loads.

The bring-up logic is ported from the Linux `xe` and `i915` drivers, Copyright © Intel Corporation, MIT;
`vendor/linux/` holds their headers unmodified. `anv/` holds changes to Mesa (MIT, `licenses/Mesa-license.rst`);
Mesa itself is not in this repository. The architecture, the kext mechanics and the install procedure follow
[nullmoth/nvidia-macos-driver](https://github.com/nullmoth/nvidia-macos-driver); no code under its own licence
is taken from it. The GuC firmware is Intel's and is not in this repository. What the driver needs to know of
macOS's private interfaces was read from the system it runs on, for interoperability, and is written down in
`docs/`; nothing of Apple's is redistributed. See `NOTICE`.

This project is not affiliated with Intel or Apple.
