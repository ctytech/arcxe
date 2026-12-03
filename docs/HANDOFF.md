# ArcXe development handoff — 2026-12-02, late night: WebKit's GPU process on the card (0.25.0, released); 2026-12-02, night: system sleep and wake (0.24.0, released); 2026-12-02, evening: HDMI and a third monitor (0.23.0, released as part of 0.24.0); 2026-12-02: frames shown where they are drawn, and the cursor plane (0.22.0, released); 2026-11-30: a game through Vulkan on the card (0.21.1, released: a new Metal bundle with the kexts of 0.21.0); every program on the card (0.21.0, released); hot-plug (0.20.0, released); a second monitor, and a browser on the card (0.19.0, released); mode setting under the desktop (0.18.0, released)

## 0m. 2026-12-02, late night: WebKit's GPU process on the card (ArcXe 0.25.0 and a new Metal bundle; developed on branch `apps-on-card`, merged into `main` and released as v0.25.0)

The owner asked: "Continue on the development of the WebKit acceleration for this project under the apps-on-card
branch (this branch has some commits behind main, so make sure it is up to date), the physical PC is on the latest
build and it is ready for development&testing". `apps-on-card` was fast-forwarded to `main` (`8d8179f`); it is
12 commits ahead of `origin/apps-on-card`. Everything below is one commit on top of that, made at the owner's word
"Commit the working tree changes with a sensible message" (`e785f95`); pushed, merged and released afterwards
(below). The design and what was found are in [HOW-IT-WORKS.md](HOW-IT-WORKS.md), "WebKit's GPU process" (section 8).

- **Result.** WebKit's own GPU process (`com.apple.WebKit.GPU`, the process Safari's and every web view's
  drawing happens in) gets a Metal device of this driver's and draws a 2D canvas, WebGL 1 and 2 and WebGPU (a
  triangle and a kernel) on the A750: `tools/arcxe-webkit.m` through `tests/webkit/webkit.sh`, **19 checks, 0
  failed** (with release 0.24.0: 7 checks, 2 failed, no WebGL context, no WebGPU adapter). The sandbox's log for
  that process is down to four Apple-side lines per start (HOW-IT-WORKS lists them).
- **What exists** (that commit): the installer's `--webkit` (`package/install_metal.sh`: the bundle into
  `/System/Library/CoreServices/CoreTypes.bundle/Contents/Library/ArcXe`, a firmlinked folder of the data volume
  that WebKit's sandbox may map code from, and a link to it in `/Library/GPUBundles`; `install.sh --desktop --apps
  --webkit` passes it on and adds `com.apple.WebKit.GPU` to the list; `--remove` and `uninstall.sh` take the folder
  away too); ArcXe 0.25.0 (`ArcXe.cpp`, `arcxe_uapi.h`: selector 256 carries a call by its number, interface
  version 3; `tools/arcxe-client.c` checks it); Mesa's layer (`intel_arcxe.c`: calls by number when the kext has
  them, a descriptor that does without `/dev/null`) and `anv-macos.patch` (page size, memory, random seed,
  `issetugid`); the Metal driver (`axm_store.m`: the store asks the sandbox about the folder, not the new path,
  and in a sandbox writes through a mapping and deletes nothing; `axm_pipe.c`: the pipe's registry state only in
  WindowServer and as root; `AXMResources.m`: `setOwnerWithIdentity:`); the test tools (`arcxe-metal --sandbox`,
  `tests/webkit/gpu-sandbox.sh`, `tools/arcxe-webkit.m` built by `build/build_metal_tests.sh`,
  `tests/webkit/webkit.sh`). `out/readings/webkit-2026-12-02/` (untracked) has the profile as read from the PC.
- **Checks.** `tests/run.sh`: 104,174 checks, 0 failed (as at 0l; the core did not change). On the PC with the
  last bundle: `arcxe-metal --all` 2,915 checks, 0 failed (with `ARCXE_METAL_LENIENT=0`, below), and 2,907, 0
  failed, inside WebKit's GPU profile (`gpu-sandbox.sh`); `arcxe-client` 59 checks, 0 failed, on ArcXe 0.25.0.
- **Found on the way, not this work's:** with `*` on the PC's list every program is "listed", the test program
  too, so it gets the driver's lenient pipeline states, and `family`'s tessellation check fails ("it was made").
  Run the test program with `ARCXE_METAL_LENIENT=0` (or `ARCXE_METAL=1`) on a machine with `--all`. That has been
  so since 0.21.0's `--all` on the PC.
- **What the PC is left as** (the owner said "Yes, as needed" to test builds of the bundle for this work, and
  "Yes, install and restart" to the kext): ArcXe 0.25.0 (binary sha256 `fa1a3631...`) and ArcXeFB 0.10.0 (the
  same bytes as 0.24.0's, `da9905ca...`), from `~/arcxe-dev/webkit/kexts` there, installed at 22:59 with `sudo
  ~/arcxe-dev/webkit/package/install.sh --with-fb --kexts ~/arcxe-dev/webkit/kexts --no-firmware` (WakeDiag 0.4.0
  kept in the collection), restarted at 23:00: `BootSet=M`. The Metal bundle is the last build (`w5` in
  `~/arcxe-dev/webkit`; `ArcXeMTLDriver` `4485adcc...`, `libarcxe_metal.dylib` `ee0dae91...`,
  `libvulkan_intel.dylib` `a322ab61...`, the translator release 0.22.0's `d4aa1277...`), installed with
  `--webkit`: `/Library/GPUBundles/ArcXeMTLDriver.bundle` is a link into CoreTypes' folder. The list and
  `/Library/ArcXe/config` are unchanged. The kexts and all 45 files of the bundle are the bytes of release 0.25.0
  (below); `~/ArcXe-0.25.0` there is the release, unpacked. Backup of the kexts it replaced:
  `/Library/ArcXe/backup/20261202-225955`.
  `~/arcxe-dev/webkit` there holds the scripts, the test programs (`arcxe-metal`, `arcxe-webkit`, `arcxe-client`,
  the page scripts), the bundles `w1` to `w5`, the kexts and `package/`. **The way back** to release 0.24.0:
  `sudo ~/arcxe-dev/webkit/package/install_metal.sh --bundle ~/ArcXe-0.24.0/out/metal/ArcXeMTLDriver.bundle` (this
  installer, without `--webkit`: it puts a real bundle in `/Library/GPUBundles` and removes CoreTypes' folder),
  `sudo ~/ArcXe-0.24.0/package/install.sh --with-fb --no-firmware`, a restart. Either half alone works: the new
  bundle calls an older kext by the old numbers, and the new kext still answers them.
- **Pushed, merged and published the same night, each on the owner's word**: "Push it", then "Merge it into main
  and publish a release". What that last one did:
  - **A docs commit**, `e60ba4c`: README, DEVELOPMENT and HOW-IT-WORKS say "since release 0.25.0" for WebKit's
    GPU process.
  - **The branches:** `apps-on-card` fast-forwarded into `main`, and both pushed.
  - **The build:** Mesa, the kexts and the Metal bundle built anew from `main` into `out/rel-0.25.0` (Mesa
    because `anv/` changed; the translator is 0.22.0's build, `out/rel-0.22.0`: nothing under `translator/`
    changed since). **The two kexts and all 45 files of the bundle came out the bytes installed on the PC**, which
    the runs above were made with. `tests/run.sh` on `main`: 104,174 checks, 0 failed.
  - **The release:** `v0.25.0`, a pre-release with its tag on `e60ba4c`, titled "ArcXe 0.25.0 (experimental)".
    Its archive, `ArcXe-0.25.0-macos-x86_64.tar.gz` (sha256 `9d135b11...2ca4f1`), is kept in
    `out/rel-0.25.0/release/`. Unpacked, it is in the owner's home folder on the PC. The asset downloaded again
    has the same sum.
  - **On the PC, from the unpacked archive:** `install.sh --desktop --dry`, `--desktop --apps --all --webkit
    --dry`, `install_metal.sh --dry` and `install_metal.sh --webkit --dry` passed.
  - **The notes** (`out/readings/webkit-2026-12-02/release-notes-0.25.0.md`) say:
    - WebKit's GPU process is off unless installed with `--webkit`, which needs SIP's filesystem protection off;
    - a macOS update may empty CoreTypes' folder, and then the installer has to run again;
    - ArcXe 0.25.0's calls by number, and that the bundle works with an older kext (every call logged);
    - what was run: one test program's web view, 19 checks, and the test program inside WebKit's profile;
    - that Safari itself, Mail, pages from the web and the windows were not tried.

  ArcXeFB is 0.10.0, the bytes of 0.24.0. Releases 0.16.0 to 0.24.0 are as they were.
- **Open.** Safari itself, Mail, pages from the web and the windows (nobody has looked: the test's window is off
  the screen); long sessions; the four Apple-side log lines; whether a macOS update empties CoreTypes' folder (it
  would leave `/Library/GPUBundles` with a link to nothing, and programs without a device until the installer runs
  again).

## 0l. 2026-12-02, night: system sleep and wake (ArcXe 0.24.0, ArcXeFB 0.10.0; developed on branch `mode-setting`, merged into `main` and released as v0.24.0)

The owner asked: "Continue on the development of the sleep and wake support for this project under the
mode-setting branch, the physical PC is currently running the latest build under this branch and it is ready for
development&testing, the app "KeepingYouAwake" is currently running and enabled and it will start on login, if it
affects the development, you can adjust the setting or turn it of as needed". KeepingYouAwake was left alone: it
holds off idle sleep only, and `pmset sleepnow` sleeps regardless. The design is in
[HOW-IT-WORKS.md](HOW-IT-WORKS.md), "System sleep and wake".

- **What exists** (one commit on `mode-setting`, `c6aade5`, on top of `6015b4d`, made at the owner's word "Commit
  the working tree changes with a sensible message", and pushed at the next, "Update the handoff and push the
  branch"; 28 files, two of them new): the core's sleep and wake
  (`kexts/ArcXe/core/xe_pm.c`, new, after Linux v6.12 `xe_pm.c`, with what it needs in `xe_exec.c` (clients'
  jobs let finish), `xe_migrate.c` (copies of video memory and its compression metadata to and from system
  memory), `xe_display.c` (the lit heads written down and lit again), `xe_ggtt.c`, `xe_force_wake.c`,
  `xe_guc_submit.c`, `xe_hw_engine.c`, `xe_irq.c`); the kext's power driver (`ArcXe.cpp`: two power states under
  the PCI device, `pmSleep` / `pmWake`, the card marked off for the interrupt handler and the timer, trace lines
  held in memory during the sleep (`os-xnu.cpp`), the registry's `ArcXePower`, `ARCXE_FN_AWAKE` for ArcXeFB);
  ArcXeFB 0.10.0's wake (below). Tests: `tests/host/test_pm.h` (new) with a power cycle in the mock
  (`mock_power_cycle`: video memory, registers, the GuC, the display and the interrupt state lost): two sleeps and
  wakes with three heads lit, a flipped frame, a client's buffer and its compression metadata kept and its next job
  run; a wake that fails (the power controller does not answer: wedged; a sleep during the bring-up: `LOST`,
  wedged); a client whose job hangs at the sleep (it loses its context, the other carries on). `tests/run.sh`:
  **104,174 checks, 0 failed** (103,873 at 0k).
- **What the first test on the PC found, and the fix.** With ArcXe 0.24.0 and ArcXeFB 0.9.0 (19:57) the card
  slept and woke well ("the card is back in 257 ms ... heads lit 0x7; error 0"), but WindowServer's main thread
  then waited in IOGraphics for good and the userspace watchdog restarted the PC at 20:03:55
  (its `userspace_watchdog_timeout.spin` report of 20:00:57 there). Symbolicated against the
  PC's own kernel collection and Apple's IOGraphics-600 sources (the same version): `extGetCurrentDisplayMode` →
  `IOFramebuffer::_extEntry` → `sleepGate`, waiting for `pagingState`, which IOFramebuffer clears at a system sleep
  and which only the driver's `handleEvent(kIOFBNotifyDidWake)` on IOGraphics' power thread sets again. ArcXeFB
  never said it. 0.10.0 does, after ArcXe has the card back; the log showed why that needs care: the PCI
  device's children are taken one at a time (first framebuffer, ArcXe, second, third), so the first framebuffer
  cannot wait for ArcXe in its own power change. It owes the wake and has IOGraphics call it back on its power
  thread once ArcXe is awake (`setAggressiveness(kIOFBLowPowerAggressiveness)`; HOW-IT-WORKS.md says why).
- **On the PC, as it went** (restart at 20:18 into ArcXe 0.24.0, binary sha256 `887c4fe1...`, and ArcXeFB 0.10.0,
  `da9905ca...`; `Granted=Yes`, `BootSet=M`). Sleep 1 at 20:26:27 (`pmset relative wake 120`, then `pmset
  sleepnow`): 674 MiB kept in 654 ms; woken at 20:26:33 by USB ("due to GP17 XHC0 XHC1"); the card back in 255 ms,
  heads lit 0x7, error 0; the first framebuffer told after 18 looks, the other two at once; WindowServer kept its
  pid, answered (`~/arcxe-modes`, `~/arcxe-displays`: three displays, active, none asleep), no watchdog. Display
  sleep (`pmset displaysleepnow`, woken by `caffeinate -u`): the three displays asleep, then back. Sleep 2 at
  20:30: 734 MiB kept in 706 ms, back in 275 ms, the same. Both times "WOPCM already locked": **the card kept its
  power**; USB wakes this PC seconds after it sleeps, so a sleep in which the card loses its power has not run on
  a card (only on the model). The display pipe's 130 failed transactions are all `UnknownSet` (colour tables
  and matrices WindowServer sends at boot and at every display wake), not of the sleep.
- **What the PC is left as.** ArcXe 0.24.0 and ArcXeFB 0.10.0 (`~/arcxe-dev/pm2/kexts` there, installed with
  `sudo ~/arcxe-dev/pm2/package/install.sh --with-fb --kexts ~/arcxe-dev/pm2/kexts --no-firmware`); the Metal
  bundle and `/Library/ArcXe/config` as at 0k. All three are the bytes of release 0.24.0 (below); `~/ArcXe-0.24.0`
  there is the release, unpacked. Backups: `/Library/ArcXe/backup/20261202-195638` (0.23.0 and
  0.9.0), `20261202-201815` (the first 0.24.0 and 0.9.0). **The way back**: `sudo
  ~/arcxe-dev/pm2/package/install.sh --with-fb --kexts ~/arcxe-dev/hdmi/kexts-final2 --no-firmware` and a
  restart (0.23.0, which has no power driver: the card is left to the PCI device at a sleep, and WindowServer
  would hang at the wake as above). The boot arguments and KeepingYouAwake: untouched; OpenCore: the next item.
- **The USB wake in OpenCore, tried later that night** (the owner: "Prepare the OpenCore change to stop the USB
  wake", then "Yes, apply it"). Three ACPI patches in the PC's OpenCore config (`ACPI` → `Patch`, Base
  `\_SB.PCI0.GP17._PRW`, `\_SB.PCI0.GP17.XHC0._PRW`, `\_SB.PCI0.GP17.XHC1._PRW`, `_PRW` → `XPRW`, Count 1)
  take away the wake method of the only three devices on GPE 0x19. Everything for it is in `~/arcxe-dev/oc-usbwake`
  on the PC (`apply.sh`, `undo.sh` (the config as before, then a restart), `check.sh`, the diff); the config itself
  stays out of the repository (it holds the machine's serials). Restarted at 20:45: the rename took (`check.sh`:
  GP17, XHC0, XHC1 have no wake GPE; macOS arms only GPE 8, 14, 29 and the power button). **It did not keep the
  PC asleep.** Two sleeps (20:47, `pmset relative wake 180`; 20:50, with nothing sent to the PC from outside for
  100 s, so not the network): each time "ACPI SLEEP", "ACPI S3 WAKE" about 3 s later, "AppleACPIPlatformPower
  Wake reason: ?", `pmset` "due to /"; the firmware wakes at once on an event it already sees, now one macOS
  cannot name. The card kept its power both times ("WOPCM already locked"); ArcXe and ArcXeFB were as before
  (627 and 685 MiB kept in 678 and 703 ms, back in 246 and 263 ms, heads lit 0x7, error 0; the first framebuffer
  told after 16 and 17 looks; WindowServer kept its pid; three displays awake; `Granted=Yes`, `BootSet=M`). The
  30 s between `pmset sleepnow` and the sleep are `wifip2pd`'s "PM notification timeout", not the graphics
  (WindowServer answered in 128 ms). The shutdown-stall reports (one per restart since 2026-11-29) are older
  than this work. The patch is still in place; the original config is `config.plist.pre-usb-wake-off-20261202`
  beside it.
- **The SSDT, applied** (the owner: "Prepare the SSDT", then "Yes, apply it"; applied 21:02, restart 21:03; it is
  described in the next item). It loaded ("SSDT ... 00014E (v02 ARCXE GP17_PRW 00001000 ARCX 20261202)", no
  ACPI errors; the three devices show GPE 25 again, now from it). **The PC still woke at once**: sleep at
  21:05:01, "ACPI S3 WAKE", "time_slept (0 s 985466 u)", "Wake reason: ?"; the card kept its power ("WOPCM
  already locked"), ArcXe and ArcXeFB as before (655 MiB kept in 615 ms, back in 245 ms, heads lit 0x7, error 0,
  WindowServer kept its pid, three displays awake). So neither change reached the wake source. The PC's power log
  says the instant wake is older than the power driver: on 2026-11-29 (ArcXe without one) an idle sleep woke
  eight times in a row about 5 s in, seven "due to GP17 XHC0 XHC1", one "due to GPP1 GPP2 GPP5". Both wireless
  receivers there ("Wireless Device", "MX 2.0S WL Pro") are on the chipset's USB controller PTXH (GPE 8), not on
  XHC0/XHC1; such receivers are a usual cause of an instant wake. Both OpenCore changes are still in place
  (`undo-ssdt.sh` or `undo.sh`, then a restart, to take them back).
- **What the SSDT is** (prepared at "Prepare the SSDT"): `SSDT-GP17-PRW.aml` gives the three
  devices a `_PRW` again that in macOS answers `{ 0x19, Zero }` (their GPE, no wake from any sleep state; other
  systems get the firmware's answer through `XPRW`), the usual fix for an instant wake. It is 334 bytes,
  assembled by a small Python script from the ACPI specification's encoding (no `iasl` on either Mac) and read
  back into its ASL by a separate decoder, which also reads the PC's iasl-built `SSDT-USB-Reset.aml` and
  `SSDT-ALIBFix.aml` correctly; it uses the same constructs as `SSDT-USB-Reset.aml` (External in `If (Zero)`,
  `If (_OSI ("Darwin"))`, Return), which loads on that PC. OpenCore patches the firmware's tables before it adds
  its own (`OcLoadAcpiSupport`: Delete, Patch, Add), so the renames never reach this table's `_PRW`. The only
  change to the config is one `ACPI` → `Add` entry. In `~/arcxe-dev/oc-usbwake` on the PC: `apply-ssdt.sh`
  (refuses unless the live config is the renamed one; keeps `config.plist.pre-prw-ssdt-20261202`),
  `undo-ssdt.sh` (back to the renames only), `undo.sh` (back to before both), `check.sh` (whether the table
  loaded, which `_PRW` each device has, ACPI errors at the boot: none with the renames alone), the `.dsl`, the
  scripts and README.txt. It worked if the PC stays asleep until the RTC wake and the trace no longer says
  "WOPCM already locked" at the wake.
- **The receivers unplugged** (the owner: "They're unplugged"; only the Bluetooth radio left on USB): sleep at
  21:11:14, woken again, "time_slept (2 s 853644 u)", "Wake reason: ?", the card kept its power; the drivers as
  before (691 MiB kept in 659 ms, back in 260 ms, error 0, three displays awake). So not the receivers. The
  Bluetooth radio (a third-party module, its firmware loaded by a kext) is on XHC0's port 1, behind GP17: the
  controller the wakes were named after before the renames. `bluetoothd` aborts after wakes (reports at 20:30:59
  and 21:11:59 today, and at 17:27, 17:30 and 17:32 during the 2026-11-29 run of instant wakes), so Bluetooth
  is the suspect now.
- **Bluetooth off** (the owner: "Bluetooth is off", in Control Center; the module stays on USB): sleep at
  21:16:14, woken again, "time_slept (2 s 447510 u)", "Wake reason: ?", the card kept its power; the drivers
  as before (705 MiB kept in 668 ms, back in 264 ms, error 0), no new `bluetoothd` report. Every sleep tonight
  lasted 1 to 3 s and the card never lost its power, so the board most likely never cut the power at all: a
  wake event already pending when macOS asks for S3 sends the firmware straight to its resume path.
- **What wakes it, read by WakeDiag** (the owner: "Write a diagnostic kext"). WakeDiag lives in
  `tools/wakediag` and is not part of the driver. (Corrected 2026-12-04: `tools/wakediag` is no longer in the
  repository; it is kept on the development Mac only, and git ignores it. The history has it, last changed in
  `2cb1860`.) It was installed on the PC next to the driver and loaded at 21:33. It reads the chipset's wake
  registers at four points:
  - the last sleep action;
  - the quiesce action, immediately before the S3 write;
  - the first action after the resume, with interrupts off;
  - the first wake action.

  The sleep began at 21:34:54 and the PC woke again after 2.1 s. At the wake:
  - GPE0 status was `0x02000020` and GPE0 enable `0x02004100`: GPE 0x19 was set and armed. The FCH's SCI map
    routes only XHC0_PME and XHC1_PME to that GPE.
  - PME_Status was set on XHC0 (`d:0.3`).
  - PM1 showed only WAK: no power button, no RTC, no PCIe wake. No root port had PME status.

  At quiesce, nothing was pending:
  - GPE0 status was 0 and GPE0 enable was still only GPE 0. AppleACPIPlatform arms the wake GPEs 08, 0e and 19
    after the quiesce actions.
  - PME_En was set on XHC0, XHC1, PTXH and the Ethernet controller.

  So XHC0 raises a PME as the PC goes to sleep. macOS arms GPE 0x19 for it although the SSDT's `_PRW` says
  `{ 0x19, Zero }`; it seems not to look at `_PRW`'s sleep state.

  XHC0 has only one device: the Realtek Bluetooth radio (`0bda:4853`, the USB half of the RTL8852BE Wi-Fi card).
  It stays on the bus with Bluetooth off.

  The trace said "WOPCM already locked", which is no sign of the power (below). The drivers behaved as before: 646 MiB kept in 636 ms, back in
  244 ms, error 0. Seven PCI functions read as all-ones at the first point after the resume. 0.2.0 named them:
  the functions behind the chipset's PT20 to PT27 ports, including the Wi-Fi card and the Ethernet controller.

  WakeDiag stays installed on the PC; the driver's installer keeps it. To take it out, run
  `sudo ~/arcxe-dev/wakediag/install.sh --remove`, then restart.
- **XHC0 and XHC1 disarmed** (the owner: "Yes, disarm XHC0"). WakeDiag 0.2.0 clears PME_En on the functions
  named in its personality's `DisarmPME` (XHC0, XHC1) at each sleep's quiesce point. In the log it showed as
  `0103->0003` on both. The next sleep, at 21:41:45, **lasted the full 180 s** and ended with "Wake reason: RTC0
  (Alarm)". Nothing was pending, and no armed GPE was set at the wake. So XHC0's PME was the only thing waking the
  PC.
- **The card loses its power in that sleep, and comes back.** Measured with WakeDiag 0.3.0 (sleep at 21:49:21)
  and 0.4.0 (sleep at 21:58:30), both 180 s with an RTC wake:
  - **A real S3.** At the first point after the resume, PM1_CNT read `0c00`: SLP_TYP 3, with SCI_EN cleared. So
    the firmware was asked for S3 and the PC came back through the firmware's resume path.
  - **The PCIe side was reset.** These came back with Command 0:
    - the CPU's root ports GPP0 and GP17;
    - the card's upstream and downstream ports (VGA, two pci-bridges) and GFX0;
    - PTXH, PT02, XHC0, XHC1 and HDEF.

    Their bus numbers had been put back by the firmware's resume. The seven functions read as all-ones are the
    ones behind the chipset's PT20 to PT27 ports, including the Wi-Fi card and the Ethernet controller.
  - **The power, from sticky bits (0.4.0).** AER's Correctable Error Mask bits survive a PCIe reset and are lost
    with the power. At quiesce WakeDiag sets one clear bit on every function that has AER, and reads it back after
    the resume:
    - **lost** on VGA (`1:0.0`, the card's own upstream port: `e001` became `e000`) and on the NVMe drive, both
      on the main rails;
    - **kept** on PTXH, PT01 and PT02, the chipset, which stays on standby power so that USB can wake the PC.

    The PCIe specification also lets a function without aux power clear sticky bits at a fundamental reset, so
    this is strong evidence rather than proof. Together with a real S3 (an ATX supply's main rails go off) and the
    NVMe drive losing its bit the same way, **the card lost its power**.
  - **"WOPCM already locked" says nothing about the power.** Every bring-up on this PC finds WOPCM locked: 76 in
    the trace, restarts included. The card's own firmware most likely locks it at power-on. Every "the card kept
    its power" earlier in this section rests on that line only; those were the aborted sleeps of 1 to 3 s.

  The drivers came back from all three 180 s sleeps (21:41, 21:49, 21:58):
  - the card back in 393, 412 and 405 ms, with 644 to 662 MiB of video memory put back, three heads lit and
    error 0;
  - after the last one: WindowServer still the boot's process, `~/arcxe-displays` showed three displays active
    and awake, and the registry showed Failures 0 and Wedged 0.

  One link came back differently: at 21:49 port B did not light at 270000 kHz x 4 lanes (error 5) and lit at
  540000 kHz x 2 lanes instead. **So the sleep in which the card loses its power has run on a card.**

  WakeDiag 0.4.0's lines from that boot are missing from `log show`; its registry property (`WakeDiag` →
  `LastReport`) has the whole report.
- **Committed, merged and published the same night, each on the owner's word.** The words were "Commit the
  working tree changes with a sensible message" (`1a8a6b8`, WakeDiag and this section), "Push it", and then
  "merge it into main and publish a release". What that last one did:
  - **A docs commit**, `b9fbf43`: README, DEVELOPMENT and HOW-IT-WORKS say "since release 0.24.0" for HDMI, the
    third monitor and sleep and wake. The README gets a bullet for sleep and one under "What does not" ("Sleep
    is new").
  - **The branches:** `mode-setting` fast-forwarded into `main`, and both pushed.
  - **The build:** the kexts and the Metal bundle built anew from `main` into `out/rel-0.24.0`. **The two kexts
    and all 45 files of the bundle came out the bytes installed on the PC**, which every run in 0k and 0l was
    made with. Mesa and the translator are 0.22.0's builds (`out/rel-0.22.0`): nothing under `anv/` or
    `translator/` changed since, and only `metal/ArcXeMTLDriver.m` under `metal/`. `tests/run.sh` on `main`:
    104,174 checks, 0 failed.
  - **The release:** `v0.24.0`, a pre-release with its tag on `b9fbf43`, titled "ArcXe 0.24.0 (experimental)".
    Its archive, `ArcXe-0.24.0-macos-x86_64.tar.gz` (sha256 `fa09ff10...405866d`), is kept in `out/release/`.
    Unpacked, it is in the owner's home folder on the PC, where its kexts and bundle were compared with the
    installed ones. The asset downloaded again has the same sum.
  - **On the PC, from the unpacked archive:** `install.sh --desktop --dry`, `--desktop --apps --all --dry` and
    `install_metal.sh --dry` passed.
  - **The notes** (`out/readings/sleep-2026-12-02/release-notes-0.24.0.md`) say:
    - HDMI and the third monitor are off unless their lines are added by hand, and sleep is always on;
    - the gate fix;
    - what was run, including the three sleeps in which the card lost its power;
    - that nobody looked at the screens after a wake;
    - what is known (mappings during a sleep, a sleep during bring-up, display sleep, a link that came back at 2
      lanes, a machine that wakes at once).

  0.23.0 never had a release of its own. WakeDiag is in the repository, not in the archive. (Corrected
  2026-12-04: WakeDiag is no longer in the repository either.) Releases 0.16.0 to 0.22.0 are as they were.
- **Open.**
  - **The instant wake is only held off by WakeDiag**, a diagnostic. A lasting fix belongs in OpenCore or the
    firmware: a `_PRW` that names a GPE nothing is routed to, so macOS arms that one instead of 0x19, or the radio's
    port left out of the USB map. The OpenCore changes made so far did not help and can be taken back (`undo.sh`,
    a restart). WakeDiag 0.4.0 with `DisarmPME` stays installed, so Bluetooth cannot wake the PC.
  - Longer and repeated sleeps, and the DisplayPort link that came back slower at 21:49.
  - The mappings of video memory that processes hold are not taken away during the sleep. What a process writes
    there between the copy and the wake is lost; WindowServer draws nothing then.
  - A sleep during the bring-up leaves the card wedged at the wake (`LOST`).
  - The monitors keep their signal at display sleep.
  - Hibernation (`hibernatemode` is 0 there).
  - Sleeps with a Metal program or a game running.
- **The checks to repeat after any change here:** `tests/run.sh`; on the PC `sudo pmset relative wake 120; sudo
  pmset sleepnow`, then the trace's `== power:` lines, the `fb:` lines (the wake told), `ArcXePower` and
  `ArcXeFBPower` in the registry, `~/arcxe-displays` (three, awake), `tools/arcxe-report.sh` (`Granted=Yes`,
  `BootSet=M`, flips going on), and no new `WindowServer_*` report in `/Library/Logs/DiagnosticReports`.

## 0k. 2026-12-02, evening: HDMI and a third monitor (ArcXe 0.23.0, ArcXeFB 0.9.0 and a fix in the Metal bundle's gate; developed on branch `mode-setting`; no release of its own, released as part of v0.24.0)

The owner asked: "Finalise the development of the HDMI and third monitor support for this project under the
mode-setting branch, all the implementation should be done(see the diff) but some extra modification for the test
may also include, so please review the implementation, make sure it is clean, all three monitors(include the HDMI
one) are plugged in the A750 on the physical PC and it is ready for developmnt&testing". Asked in a question
dialog, the owner said the kexts may be installed on `<physical-pc>`, `display-heads=3` set (with
`display-force-port=3` kept) and the PC restarted "as needed", for that session. The work under review had been
written in an earlier session the same day (its installs on the PC are the backups of 14:33 to 14:59); the account
of the design is [HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 3a, "HDMI" and "A third monitor".

- **What exists** (one commit on `mode-setting`, `25fb028`, on top of `main`'s `b501688`, made at the owner's word
  "Commit the changes and install the fixed Metal bundle", and pushed at the next, "Push the branch" (the remote
  branch fast-forwarded from `1cc8623`, 0.20.0's handoff, which it had stayed at): 28 files changed and four
  new, `kexts/ArcXe/core/xe_gmbus.c`, `kexts/ArcXe/core/xe_hdmi.c`, `tests/host/test_hdmi.h`,
  `tools/arcxe-displays.c`):
  - *HDMI* (core): DDC over GMBUS (`xe_gmbus.c`, after Linux v6.12 `intel_gmbus.c`); Linux's 44 `dg2_hdmi_*`
    MPLLB settings (`xe_hdmi.c`; Linux 6.12 computes none); the configuration table's DDC pin, transmitter level
    and HDMI clock limit for each port; the CTA blocks' HDMI and HDMI Forum data blocks; a head lit in Linux's
    order for HDMI (transcoder before `DDI_BUF_CTL`), in HDMI mode with a general control packet and an AVI
    infoframe to an HDMI monitor and in DVI mode to a DVI one (or by hand: `dvi`), up to 340 MHz of TMDS,
    SCDC scrambling switched off where a monitor had it on; the transmitter level from the table or `level=`.
  - *A third head* (core and kexts): pipe D, data buffer slice 4 (the second head keeps slice 3 alone), 32 MiB of
    video memory kept for each further head; the kext's per-head arrays, the AGDC object naming three
    framebuffers, ArcXeFB making the third from a version 2 request; DisplayPort monitors taken before HDMI ones.
  - *A pin that stays low*: port C's hot-plug pin (SDEISR bit 18) never rises on this PC with the HDMI monitor on,
    so `display-force-port=<1..5>` in the config and `force` / `unforce` / `detect port=C` in the sysctl.
  - `tools/arcxe-displays.c`: macOS's displays as CoreGraphics sees them (mirror sets, the main one), and
    `unmirror` / `main <n>`. `tools/arcxe-report.sh` prints the third head.
- **What this session changed in it.** Review found the design and the register sequences right; what changed is
  cleanup: one hex writer (`xe_hex`) for the EDID, table and infoframe dumps; the alias `port_usable` and two
  wrappers kept for the old "second" names gone (`arcxe_agdc_second`, `arcxe_display_check_second`); words that
  still said every HDMI head is sent as DVI; ArcXeFB's log lines for the second and third framebuffers say which;
  every status line of a head now says "HDMI 148500 kHz" for HDMI (four of them printed "x 0", the lanes of a
  DisplayPort link, after a `check head=2`), through one helper (`linkWords`); the registry's `Output` for DVI mode
  says "HDMI in DVI mode". Tests: the third head's check of a framebuffer's place. `tests/run.sh`: **103,873 checks,
  0 failed** (it was 103,544 at 0j).
- **A fault found on the PC, not of this branch's making, fixed in the Metal bundle's gate.** At the first boot (18:32)
  the three monitors lit, but WindowServer's gate in the Metal bundle answered "no device" with "card ready 0"
  at 18:32:00.153: the kernel had made the pipe ready at .145 and its third screen at .151, so the bring-up ended
  as the gate looked. The gate read `ArcXeServing` and then `ArcXeBringUpEnded`, which the kernel sets in the other
  order, so a bring-up that ended between the two reads looked like one that ended without serving. CoreDisplay,
  with the AGDC object opened and no Metal device, then aborted (`__assert_rtn` in
  `CoreDisplay_CreateDisplayForCGXDisplayDevice`, `WindowServer-2026-12-02-183210.ips`); the WindowServer launchd
  started next was refused the session, which was still bound to the dead one, and composited in software
  (`BootSet=S`, no flips). The twenty boots before it in the trace all took the grant, so this is a narrow race,
  as likely with two monitors. `metal/ArcXeMTLDriver.m` now reads `ArcXeBringUpEnded` first and logs the reason
  in public (it was `<private>`). The bundle built with it (`out/hdmi-metal`, from release 0.22.0's Mesa and
  translator) differs from release 0.22.0's in that one file of 45 (`Contents/MacOS/ArcXeMTLDriver`, sha256
  `7e576682...`); no warnings. Installed on the PC at the owner's word (above) with
  `install_metal.sh --bundle`, the list left as it was. The race itself was not made to happen again: it is a
  matter of microseconds.
- **On the PC, as it went.** 18:32: the build reviewed (`b0118472...`), `display-heads=3` added: three heads lit,
  the fault above. 18:38, a restart alone: the grant, `BootSet=M`, 204 frames flipped in the first minute (179, 15
  and 10 on the three screens). 18:42, the last build: as at 18:38; `check`, `check head=1` and `check head=2`
  passed; macOS lists three displays, none mirrored: G25H4 (port B, pipe A, main, at 0,0), the AOC 24P2W1DG5
  (port C, HDMI, pipe D, 1920 x 1080 at 60 Hz, HDMI mode, AVI PB0-5 `25 12 28 00 10 00`, transmitter level 9,
  at 2560,0) and MAG 273Q X24 (port D, pipe C, at 4480,0). **Asked in a question dialog afterwards whether the
  HDMI monitor shows a steady picture, the owner said "It looks right"** (the AOC with the desktop, in HDMI mode;
  the test picture's grey ramp was not put on it). In the earlier session, on another HDMI monitor (2880 x 1920),
  the owner had seen the desktop in DVI mode as a flickering blue screen with white lines at 1920 x 1080,
  flickering still at 1280 x 720, and the driver's test picture there with steady colour bars and checkerboard but
  a grey ramp that flashed as a whole; the MAG through pipe D was steady, that monitor through pipe C was not.
  HDMI mode with the AVI infoframe was written for that; that monitor is no longer plugged in and was not seen in
  HDMI mode. 18:50, the fixed gate installed: its line "a device: WindowServer one-shot mark consumed (claim
  error 0, card ready 1 ...)", the grant, `BootSet=M`, flips on the three heads (160, 22 and 13 in the first
  minute), the three checks passed, three displays as before; other programs still given devices by the list,
  loginwindow and SecurityAgent still kept off.
- **What the PC is left as.** ArcXe 0.23.0 (binary sha256 `344466e9...`) and ArcXeFB 0.9.0 (`e4d582ee...`), the
  bytes of the last build (`out/hdmi-final2`; in `~/arcxe-dev/hdmi/kexts-final2` there); the Metal bundle of
  `out/hdmi-metal` (`~/arcxe-dev/hdmi/metal` there: release 0.22.0's but for the gate); `/Library/ArcXe/config` = 0.22.0's lines with `display-heads=3` (was 2)
  and `display-force-port=3` (before: `config.pre-hdmi-20261202`, and `config.pre-heads3-20261202` with only the
  heads line different). `/Library/ArcXe/backup/20261202-142755` holds 0.22.0's kexts. **The way back**:
  `display-heads=2` and no `display-force-port` line, then a restart, for two DisplayPort monitors as before (the
  new kexts); or all of it: `sudo ~/ArcXe-0.22.0/package/install.sh --with-fb`, `sudo
  ~/ArcXe-0.22.0/package/install_metal.sh --bundle ~/ArcXe-0.22.0/out/metal/ArcXeMTLDriver.bundle`,
  `config.pre-hdmi-20261202` copied back, a restart. OpenCore and the boot arguments: untouched.
- **Open.** The test picture's grey ramp on the AOC, and the earlier 2880 x 1920 monitor in HDMI mode (above;
  the test picture by hand, `sudo sysctl debug.arcxe_display="1920x1080@60 head=2 port=C"`, needs the head free
  of macOS: `display-heads=2` and a restart first, as the earlier session did); should a monitor flicker, `dvi`,
  `level=` and the infoframe's quantisation range are the knobs that exist. Whether the TC1 pin (SDEISR bit 25,
  always up here) follows the HDMI connector: someone must pull the cable while it is read. HDMI hot-plug as a whole (the forced port's monitor goes only when DDC stops answering).
  Scrambling above 340 MHz, audio, deep colour; an HDMI monitor on a DisplayPort connector through a passive
  adapter (not looked for). Minutes, not hours; no sleep; no virtual machine.
- **The checks to repeat after any change here:** `tests/run.sh`; on the PC `tools/arcxe-report.sh` (three heads,
  `Granted=Yes`, `BootSet=M`, each head's flip line), `sudo sysctl debug.arcxe_display=check`, `="check head=1"`,
  `="check head=2"`, `~/arcxe-displays` (three, none mirrored), a mode change on the HDMI display with
  `~/arcxe-modes -d 2`, a restart, and the owner's eyes on all three monitors.

## 0j. 2026-12-02: frames shown where they are drawn: no copy of a frame, and the pointer on the card's cursor plane (ArcXe 0.22.0, ArcXeFB 0.8.0 and a new Metal bundle; developed on branch `zero-copy-frames`, merged into `main` and released the same day)

The owner asked: "Continue on the development of the VRAM management of this driver project, let the driver no
longer needs to copy every frame, create a new branch for this and test on the physical PC". Asked in a question
dialog, the owner said the kexts and the bundle may be installed on `<physical-pc>`, `display-flip=1` set and the
PC restarted "as needed" for this session. What follows was run there (macOS 26.7.3, the two 2560 x 1440 monitors
of 0f), 10:07 to 10:45, with six restarts. The account is [HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 9, "Frames
shown where they were drawn".

- **What a frame cost until now, and what it costs with `display-flip=1`.** A frame of the desktop was copied
  twice: by the card, out of the image WindowServer's compositor drew it into, into the memory of the IOSurface
  macOS presents (the last command of every command buffer that wrote the texture), and by the display pipe's
  worker in the kernel from there onto the screen (14.7 MB of 64-bit stores into write-combining memory: 5.0 ms
  a frame on average on this PC before the change, 4,279,922 us for 853 frames). Now neither is made: the image
  is one the display engine can read, the pipe points the head's plane at it and answers the transaction when
  the vertical blank has taken it. The worker's pass that answers a frame is then 6 to 16 us (the pass before
  it, which points the plane, is two register writes inside the core and was not timed).
- **What exists now** (`git log 656575f..67b6f00`: one commit on branch `zero-copy-frames`, on top of `main`'s
  `656575f`: 28 files changed and `tests/host/test_flip.h` new; made at the owner's word the same morning,
  "Commit the working tree changes with a sensible message", and pushed at the next, "Push the branch"; merged
  and released at a later one, below):
  - *The core* (`kexts/ArcXe/core/xe_display.c`, `.h`). *Scanouts*: a client's buffer (video memory, linear,
    rows a multiple of 64 bytes, at most 64 MiB) held and mapped at a place of its own in the global GTT, one of
    sixteen slots that are given out again (`xe_display_scanout_pin`, `_unpin`, `_check`). *The flip*:
    `PLANE_STRIDE` and `PLANE_SURF` of the head's plane (`xe_display_flip`), taken by the hardware at the next
    vertical blank, which `xe_display_flip_done` reads from `PLANE_SURFLIVE`; only for a buffer of the head's
    framebuffer's size, so that the plane's size, format, watermark and share of the data buffer stay what the
    mode set made them. A buffer let go of while a plane shows it is held until the plane shows something else
    (`dying`, `scanout_reap`): its owner is done with it, the picture is not. A mode set, a head switched off and
    `xe_display_unflip` put the head's own framebuffer back. *The cursor plane* (`xe_display_cursor_image`,
    `_move`; after Linux v6.12 `intel_cursor.c`): two pictures' worth of video memory for each head, a picture of
    64, 128 or 256 pixels square with the colours multiplied by alpha, the watermark of a plane that wide in the
    32 blocks the mode set already kept, `CURCNTR` (the mode and Wa_22012358565's slots), `CURPOS` (sign and
    magnitude), `CURBASE`, which arms the rest; kept while the head is dark, applied again by every mode set.
    `xe_file.c`: `xe_file_bo_at`, the buffer a process has mapped at an address of the card's.
  - *The pipe's logic* (`kexts/ArcXe/arcxe_pipe.h`, plain C): the table of scanouts (a surface of a process and
    the core's slot); the last sixteen surfaces the pipe was handed for the screen; what a mark is answered when
    the driver asks (`ARCXE_PIPE_MARK_COPY`, `_FLIP`, `_WANTED`); a transaction that is flipped
    (`arcxe_pipe_ops.flip`), stays in the queue as `ARCXE_PIPE_TXN_FLIPPING` and is answered when `flip_done`
    says the plane has it (looked at every millisecond, 100 ms at most); `unflip` after a frame that was copied.
  - *The kext* (`ArcXe.cpp`, 0.22.0): the config key `display-flip=1`; the door's new call
    `ARCXE_DOOR_SCANOUT` (0x41580013: surface, the card's address, width, height, bytes a row; address 0 takes
    it back), listened to only from the boot session's WindowServer; `ARCXE_DOOR_MARK` with a second answer;
    `pipeFlip`, `pipeFlipDone`, `pipeUnflip`; `ARCXE_FN_CURSOR` from the framebuffer driver; frames are flipped
    only on a head whose pointer its framebuffer has handed to the cursor plane; the report (`ArcXePipe`:
    `Flips`, `FlipsMissed`, `FlipsLate`, `Scanout...`, `MarksAnswered...`, `FlipFirstHead`, `FlipSecondHead`).
  - *ArcXeFB 0.8.0*: before it draws the pointer it offers it to ArcXe (`cursorToPlane`); where ArcXe takes it,
    the pointer it had drawn comes off the screen's memory and none is drawn.
  - *The Metal driver*: an image "for a display" (`axm_vk.c`: `VK_IMAGE_TILING_LINEAR`, memory with an address
    that `vkGetDeviceMemoryOpaqueCaptureAddress` gives, the row length from `vkGetImageSubresourceLayout`; no
    change to Mesa) for a texture the compositor draws into on the whole of a plain BGRA surface whose rows are
    a multiple of 64 bytes (`AXMResources.m`); `axmPipeFlips:` in `AXMCommands.m` asks the pipe with the mark,
    names the image when the pipe says the surface is one it shows, and leaves the copy into the surface's
    memory out when the pipe says "flip"; the surface's memory is then behind the image (`_pagesBehind`) and is
    not copied back into it. `ARCXE_METAL_SCANOUT=0` switches it off in a process.
  - *Tests*: `tests/host/test_flip.h` (the pipe's part, the core's part against the model, the cursor plane, a
    client's buffer found by its address); the model has `PLANE_SURFLIVE` and a cursor plane that says what a
    cursor armed wrongly would have cost (`mock_display.c`). `tools/arcxe-report.sh` prints the flips.
- **Checks, on the last build** (`out/zc`). `tests/run.sh`: 103,544 checks, 0 failed (it was 103,174). Eighteen
  bugs put into the new code one at a time: seventeen failed checks, one did not compile; the first run had left
  one (a row length that is no multiple of 64), and a check was added. On the card, with the bundle installed
  and flips on: apps 176, layer 252, texture 785, raster 343, blit 490, bind 47, compute 410, compositor 223,
  server 174: none failed (the totals of 0h and 0i). Not run: `lost`, `pipe`, `broad`, `frameworks`.
- **On the PC, as it went.**
  1. *The new kexts and bundle with the key off* (restart 10:10): the desktop composited on the card as before,
     307 frames copied in the first minute, the last in 4.4 ms, the pointer drawn by ArcXeFB as before ("handed
     to the card's cursor plane 0 times (not taken 48)"); apps 176, layer 252, server 174, compositor 223.
  2. *`display-flip=1`* (10:12): the pointer on the cursor plane from the first move (2,960 hand-overs, all
     taken), and **no frame flipped**: the Metal driver stopped asking after thirteen marks. With counters and
     log lines added (10:27): `IOConnectCallScalarMethod` answered `kIOReturnBadArgument` and the kext had
     counted no call. **The number chosen for `ARCXE_DOOR_SCANOUT`, 0x41580012, was `ARCXE_DOOR_WS_ONCE`'s**
     (`arcxe_metal.h`). It is 0x41580013 now, and a `_Static_assert` keeps the door's numbers apart.
  3. *With that* (10:30): 211 of the first 217 frames flipped, on both screens. **The owner, asked in a question
     dialog to move the pointer over both monitors, drag a window and scroll: "Looks right".** After that: 1,744
     of 1,751 frames flipped, none late, none missed. The second monitor set to 1920 x 1080 and back
     (`arcxe-modes -d 1 set ...`): flips went on at each size, one frame at each change was neither flipped nor
     copied (a surface of the old size after the mode set: `FlipsMissed`, as designed), `check head=1` passed at
     both. `unplug head=1` and `replug`: the head dark, its buffer let go of; lit again, a new surface named,
     flips again. WindowServer was the same process throughout; no crash or panic report. Before the next
     restart: 1,828 of 1,839 flipped (1,568 and 260 on the two screens), 20 pins, 13 unpins, one of them
     deferred; the worker 1,454,999 us for 1,838 passes, the last 6 us.
  4. *A restart with flips under way* (10:38; the one path that had not run: WindowServer ends with buffers
     pinned and shown): no panic report; 333 of the next boot's first 341 frames flipped. **The owner: "Right,
     screenshot taken"**; the two screenshots (one a monitor), read over SSH, show the desktop whole. (A
     screenshot is what WindowServer composites, not what a plane scans out; what it shows is that capture works
     while the display surfaces' memory is behind.)
  5. *Sixteen slots* (10:43): the report had shown all eight slots of the first design in use (macOS has four
     surfaces a display). On the last build: 379 of the first 385 frames flipped.
- **What the PC is left as.** ArcXe 0.22.0 (binary sha256 `672890d3...`) and ArcXeFB 0.8.0 (`e7138f9c...`), the
  Metal bundle of `out/zc/metal` (`libarcxe_metal.dylib` `b3ae7467...`; translator and Mesa are 0.21.0's), all
  three the bytes of the last build **and of release 0.22.0** (`~/ArcXe-0.22.0` there is the release, unpacked); `/Library/ArcXe/config` = the eleven lines it had plus `display-flip=1`
  (before: `config.pre-flip-20261202`). `/Library/ArcXe/backup/20261202-101001` holds 0.21.0's kexts.
  `~/arcxe-dev/zc` there holds the kexts, the bundle, `package/`, the report and the test program; two
  screenshots of 10:40 are on the owner's Desktop. **The way back**: take the line `display-flip=1` out of the
  config and restart (the new kexts and bundle then behave as 0.21.1's: run, step 1); or all of it: `sudo
  ~/ArcXe-0.21.1/package/install.sh --with-fb`, `sudo ~/ArcXe-0.21.1/package/install_metal.sh --bundle
  ~/ArcXe-0.21.1/out/metal/ArcXeMTLDriver.bundle`, the config copied back, a restart. OpenCore and the boot
  arguments: untouched.
- **Committed, merged and published the same day, each on the owner's word** ("Commit the working tree changes
  with a sensible message"; "Push the branch"; "Yes, fix and push" for this section's wording; then "merge it
  into main and publish a release"). So: a docs commit (`78b9503`: README, DEVELOPMENT and HOW-IT-WORKS say
  "since release 0.22.0"); `zero-copy-frames` fast-forwarded into `main` and both pushed; kexts, translator, Mesa
  and bundle built anew from `main` (`out/rel-0.22.0`): **the two kexts and all 45 files of the bundle came out
  the bytes installed on the PC** (the ones every run above was made with), **the translator and Mesa the bytes
  of 0.21.1's builds**; `tests/run.sh` on `main`: 103,544 checks, 0 failed. Release `v0.22.0` (pre-release, tag
  on `78b9503`) with `ArcXe-0.22.0-macos-x86_64.tar.gz`, sha256 `7e76045e...de89521`, kept in `out/release/`
  and, unpacked, in the owner's home folder on the PC (`~/ArcXe-0.22.0`: its kexts and its bundle compared there
  with the installed ones, file by file); the asset downloaded again has that sum. `install.sh --desktop --dry`,
  `--desktop --apps --all --dry` and `install_metal.sh --dry` passed on the PC from the unpacked archive. The
  release's notes (`out/readings/flip-2026-12-02/release-notes-0.22.0.md`) say that the setting is off unless
  the line is added by hand, that the two kexts and the bundle go together, what was run and that the machine's
  owner looked, and that no frame rate was measured, with what is known (a display surface's memory no longer
  holds its frames; a frame dropped at a mode change). Releases 0.16.0 to 0.21.1 are as they were.
  **One thing about building Mesa on the development Mac now**: `build/build_anv.sh` into an empty folder
  failed ("Compiler /usr/bin/clang cannot compile programs"): the host tools' link with the toolchain's
  `ld64.lld` cannot read the newest SDK's `libSystem.tbd` (an architecture `arm64e.x1` it does not know). The
  build skips that step when `<out>/host` holds `mesa_clc` and `vtn_bindgen2` of the same Mesa base, so
  `out/rel-0.21.1/anv/host` was copied to `out/rel-0.22.0/anv/host` first, as the release builds before it must
  have had theirs; the driver then built and came out the bytes of 0.21.1's. Not fixed in the script.
- **Open.** Nothing was measured but the pipe's own time: not the frame rate, not what drawing into a linear
  image costs the card against the tiled one it had (a tiled image the plane reads, Tile 4 without compression,
  needs the plane's control word and a watermark for a tiled plane: not built). One frame is lost at each mode
  change. The vertical blank is still not an interrupt: the pipe looks every millisecond. A display surface's
  memory no longer holds its frames: nobody was found that reads it (screenshots are right), and nothing looked
  for one. Minutes, not hours; no sleep; no virtual machine (there the head is not lit by this driver, so
  frames are copied as before: not run). A pixel of the pointer that "inverts" is half a grey on the plane.
  Surfaces of more than four bytes a pixel (the 10-bit and float display formats) are copied.
- **The checks to repeat after any change here:** `tests/run.sh`; on the PC `tools/arcxe-report.sh` ("frames
  shown where they were drawn": `Flips` near `Completed`, `FlipsLate` 0, `ScanoutCallsFailed` 0, each head's
  line), `sudo sysctl debug.arcxe_display=check` and `="check head=1"`, a mode change and back with
  `~/arcxe-modes`, `unplug head=1` / `replug`, the Metal parts as the logged-in user, a restart, and the
  owner's eyes: pointer, a dragged window, both monitors.

## 0i. 2026-11-30, late afternoon: a game through Vulkan (MoltenVK) on the card: texture buffers, and varyings joined by name (the Metal bundle only; developed on branch `apps-on-card`, merged into `main` and released the same day as 0.21.1, with the kexts of 0.21.0)

The owner asked: "Continue completing the Vulkan support on this driver project, an issue has found on the
physical pc, the Minecraft 26.3 (Fabulously Optimised Modpack, set Prefer Vulkan in the Graphics Options,
launched via Prism Launcher) cannot be rendered correctly (All textures are not rendered, only entities and
particle effects are rendered), now the PC is running the Minecraft instance". A program's Vulkan on macOS is
MoltenVK on Metal, so the game's Vulkan reaches the card as Metal through the bundle: Minecraft 26.3 (Fabric
0.20.1, Sodium 0.9.2, LWJGL 3.4.3 with MoltenVK 1.4.2, Prism Launcher 11.1.1) → MoltenVK → `ArcXeMTLDriver` →
the translator → Mesa. Two things were missing in the driver, both found on `<physical-pc>` (ArcXe 0.21.0,
every program on the list, section 0h), 15:38 to 16:20. The account is
[HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 8, "A game through Vulkan".

- **What was wrong, in the order it was found.**
  1. *No terrain, no clouds.* The driver's log for the game had 100,263 lines "no texture on a buffer's memory:
     it must be a 2D texture ..." in nine minutes and eleven pipeline states "answered with a state that draws
     nothing": "the shader has an argument of a kind this driver cannot bind (set 0, binding 32)". Both are
     **texture buffers** (`MTLTextureTypeTextureBuffer`, Metal's `texture_buffer<T>`, Vulkan's texel buffers,
     GLSL's `samplerBuffer`): Sodium's terrain vertex shader reads `u_SectionTimeInfo` from one and the game's
     cloud shader `CloudFaces`. MoltenVK makes them with `-[MTLBuffer
     newTextureWithDescriptor:offset:bytesPerRow:]`.
  2. *Terrain there, every block one colour, the hotbar a black box.* The game's own screenshot (F2) and its
     dump of the atlases (F3 + S), read over SSH, showed the block atlas itself wrong on the card: every sprite
     that is not animated was one colour with a diagonal seam. The game puts its atlas together with draws; the
     fragment function of those takes one of the two things its vertex function hands on (`user(locn1)` of
     `user(locn0)` and `user(locn1)`), the translator numbers each function's own in the order they stand
     there, and the driver gave Vulkan the two modules as they were: the fragment function read location 0, the
     vertex function's other output, as its texture coordinate. **Metal joins the two by name.** Every shader
     that comes through SPIRV-Cross with an input its fragment shader does not read is of this kind.
- **What exists now** (`git log a6d5a1b..7165aaf`: one commit on branch `apps-on-card`, on top of `main`'s
  `a6d5a1b`, made at the owner's word the same afternoon, "Commit the working tree changes with a sensible
  message", and pushed at the next, "push the branch"; merged and released at the third, below):
  - *Texture buffers* (`metal/driver/AXMResources.m`, class `AXMTexelBuffer`; `AXMDriver.h`): a Metal texture
    that is no image but a Vulkan buffer view of the Metal buffer's own memory (`axm_texel_view_create`,
    `axm_vk.c`; every buffer is now made with the two texel-buffer usages). Nothing is copied, so the buffer
    and the texture are never out of step. On a buffer's memory, or made by the device (a buffer of the
    driver's own under it); `replaceRegion:` and `getBytes:` are the buffer's bytes; a view in another format
    of the same texel size. The module's scan knows a texel buffer and what its texels are read as
    (`axm_spirv.h`: `AXM_SPV_TEXEL_BUFFER`, `AXM_SPV_STORAGE_TEXEL_BUFFER`, `comp`), the table of a stage's
    set binds it from the texture slot (`axm_bind.h`: `AXM_RES_TEXEL_BUFFER`, `AXM_RES_STORAGE_TEXEL_BUFFER`),
    an encoder's texture slot holds one beside the textures (`struct axm_slots`, `texels[]`), and a slot that
    holds none, or one of another kind of texels, is given sixteen texels of zero (`axmNoTexelsOfComp:`).
    Not there: an array of them as one argument, and one reached through an argument buffer (it has no
    `gpuResourceID`); both are refused with the reason, as before.
  - *Varyings joined by name* (`axm_bind.h`: `struct axm_varying`, `axm_varying_map`; `axm_spirv.h`:
    `axm_spv_move_inputs`; `AXMLibrary.m`, `axmProgram:fragment:why:`): the translator's reflection says each
    varying's name (`user_semantic`); where the fragment function's numbering is not the vertex function's, the
    pipeline is made of a copy of the fragment module whose inputs are moved to where the vertex function
    writes them. An input the vertex function does not write is moved to where nothing is written. A pair
    whose numberings agree is untouched (every pair before today's).
  - `-[MTLDevice maxThreadgroupMemoryLength]` (MoltenVK asks; the card's `maxComputeSharedMemorySize`), and
    `minimumTextureBufferAlignmentForPixelFormat:` from the card's limit and the texel's size.
  - *Tests*: `tools/metal/amt_apps.m`, three new tests of the part `apps`: `apps.texels` (a texture buffer
    read by a vertex and by a fragment function, written by a kernel, the CPU's write into the buffer seen by
    the next draw, one the device makes), `apps.varyings` (five fragment functions that take all, one, the
    last, the opposite order, two of three) and `apps.grad` (a mipmapped texture magnified sixteen times and
    sampled with the function's own derivatives the way the game's terrain shader does, eight sampler states,
    three ways: written while the atlas was not yet known to be the fault; it passed before and after). Host
    tests `test_metal_texels` and `test_metal_varyings` (`tests/host/test_metal6.h`). `tools/arcxe-metal.m`:
    `--bundle` works again where the installed bundle's list gives every process a device (run it with
    `ARCXE_METAL=0`, and not as root: the bundle refuses a library that is another user's).
- **Checks, on the last build** (`out/mc/metal`; translator and Mesa are 0.21.0's, unchanged: `out/apps`).
  `tests/run.sh`: 103,174 checks, 0 failed (it was 103,133). On the card, as the logged-in user, the bundle
  loaded by path and then installed: apps 176 (it was 58; with the eight every part makes of the device first),
  and without those eight: bind 39, texture 777, raster 335, compute 402, blit 482, gaps 180, every 157, argbuf
  110, caps 86, family 146: none failed; and frameworks 31, broad 6, layer 244, compositor 215, server 166:
  none failed (on the build before `maxThreadgroupMemoryLength`, and again on the last one before the release). `apps.varyings` on the bundle of 0.21.0: 4 of 5
  failed (it is the fault). `apps` on the development Mac's M4: 169 checks, none failed. Not run: `lost`,
  `pipe`, the translator's tests (nothing of it changed).
- **The game.** With the first fix: terrain and clouds drawn, the driver's log for the process down to one
  line. With both: **the owner, asked in a question dialog, said "Looks right now"**; the game's screenshot of
  16:09 shows textured leaves, a birch log, rain, the crosshair and the hotbar, and its dump of the block atlas
  shows sprites with their texels. One world, minutes, one look. Nothing was measured (no frame rate).
- **How it was looked at without a screen** (`screencapture` is still refused over SSH): the game's own
  screenshot (the owner presses F2; `minecraft/screenshots/` of the instance, under `~/Library/Application
  Support/PrismLauncher/instances/`) and its dump of every atlas and level (F3 + S; `screenshots/debug/`): the
  second is what told the atlas from the sampling. The game's shaders without starting it with a switch: Metal
  keeps every library it compiled for a process in
  `$(getconf DARWIN_USER_CACHE_DIR)/<bundle id>/com.apple.metal/*/libraries.data` (for the game:
  `.../C/net.java.openjdk.java/...`); cut at each `MTLB` (the length is the 64 bits at offset 16) it is 175
  metallibs, and `ARCXE_METAL_DUMP=<dir> arcxe-xlate <translator> <lib> -` gives each one's text, reflection
  and module.
- **What the PC is left as.** Kexts as in 0h (ArcXe 0.21.0, ArcXeFB 0.7.0), list and config as in 0h. **The
  Metal bundle is release 0.21.1's, byte for byte** (installed 16:20 with `install_metal.sh`, the third install of the
  session, before the release was packed; the bundle's binary sha256 `58877db4...`, `libarcxe_metal.dylib` `771d6787...`, translator
  `d4aa1277...` and Mesa `d74e3df7...` as in 0.21.0): every program started since has it; WindowServer has had
  0.21.0's mapped since its start and takes this one at its next. `~/arcxe-dev/mc` there holds the bundle, the
  test program and `package/`; `~/ArcXe-0.21.1` is the release, unpacked. The way back to 0.21.0's bundle: `sudo
  ~/arcxe-dev/apps/package/install_metal.sh --bundle ~/arcxe-dev/apps/ArcXeMTLDriver.bundle` (or
  `~/ArcXe-0.21.0`). The game was quit with SIGTERM and started again twice (`prismlauncher --launch
  "Fabulously Optimized" --world test`, as the logged-in user through `launchctl asuser`); it was left running
  in the world `test` on the build before `maxThreadgroupMemoryLength`. The owner said "Yes, install and
  relaunch" in a question dialog for this; the two later installs of the same session were made on that word.
  No restart of the PC, no kext, OpenCore untouched.
- **Committed, merged and published the same afternoon, each on the owner's word** ("Commit the working tree
  changes with a sensible message"; "push the branch"; "Yes, fix and push" for this section's wording; then
  "merge it into main and publish a release"). Asked in a question dialog how to number a release that
  changes no kext, the owner chose "v0.21.1, kexts unchanged". So: `build/make_release.sh` takes the release's
  number as a fourth argument; a docs commit (`9e7cedb`); `apps-on-card` fast-forwarded into `main` and both
  pushed; kexts, translator, Mesa and bundle built anew from that source (`out/rel-0.21.1`): **the two kexts
  came out the bytes of release 0.21.0's and of what is installed on the PC, the translator and Mesa the bytes
  of 0.21.0's, and all 45 files of the bundle the bytes of what is installed on the PC** (and of what the
  tests above ran with). Release `v0.21.1` (pre-release, tag on `9e7cedb`) with
  `ArcXe-0.21.1-macos-x86_64.tar.gz`, sha256 `bc0aa295...4398bd`, kept in `out/release/` and, unpacked, in the
  owner's home folder on the PC (`~/ArcXe-0.21.1`); the asset downloaded again has that sum.
  `install_metal.sh --dry`, `install.sh --desktop --dry` and `--desktop --apps --all --dry` passed on the PC
  from the unpacked archive. The release's notes (`out/readings/vulkan-2026-11-30/release-notes-0.21.1.md`)
  say that only the bundle is new and the kexts still say 0.21.0, that a machine on 0.21.0 installs the bundle
  alone without a restart, what one game needed, that its owner looked at it, and that no other Vulkan program
  was tried and nothing was measured. Releases 0.16.0 to 0.21.0 are as they were.
- **Open.** One game, one modpack, one world, for minutes: other Vulkan
  programs through MoltenVK were not tried, nor Minecraft's own (not Sodium's) terrain shaders, nor a shader
  pack (Iris). Texture buffers through an argument buffer, and arrays of them. A fragment input that is a
  matrix or an array takes several locations and is moved as one (the first); not tried. What 0h lists as open
  is as it was.
- **The checks to repeat after any change here:** `tests/run.sh`; on the PC, as the logged-in user,
  `ARCXE_METAL=1 ~/arcxe-dev/mc/arcxe-metal --only apps` (176 checks) and the other parts, or a bundle that is
  not installed with `ARCXE_METAL=0 ./arcxe-metal --bundle $PWD/ArcXeMTLDriver.bundle --only apps`; and the
  game: started, its log line "Using graphics backend Vulkan", then `sudo log show --last 3m --predicate
  'eventMessage CONTAINS "ArcXeMTL" AND processID == <pid>'`, and the owner's F2 and F3 + S.

## 0h. 2026-11-30, afternoon: every program on the card (ArcXe 0.21.0 and a new Metal bundle; developed on branch `apps-on-card`, merged into `main` and released the same day)

The owner asked: "Continue on the development of the user app hardware render support of this driver project,
make the card ready to let every program to draw on the card, create a new branch for this". Asked in a
question dialog, the owner said the second physical PC was free ("Yes, PC is free": test bundles, the list,
applications started and quit in the session) and that kexts may be installed and the PC restarted "as needed"
for this session. What follows was run there (`<physical-pc>`, macOS 26.7.3, 64 GiB, the two monitors of 0f),
12:20 to 14:15, with four restarts. The account of each thing found is
[HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 8, "Every program on the card". The records are in
`out/readings/apps-2026-11-30/` (not in the repository).

- **What exists now** (`git log 1cc8623..7e07e18`; one commit, made at the owner's word the same afternoon, "Commit the working tree changes", and pushed at the next, "push the branch"):
  - *The list.* A star alone is every process; a line that begins with `!` takes a process off again
    (`metal/arcxe_mtl_gate.h`, `arcxe_mtl_gate_file.h`, `ArcXeMTLDriver.m`); `install_metal.sh --deny`,
    `install.sh --desktop --apps --all [--deny <name>]` (the star, `!loginwindow`, `!SecurityAgent`, and
    `client-sysmem-mb=` a quarter of the machine's memory); the report's "programs on the card" says so and
    prints the kext's account of its clients and what programs found missing.
  - *ArcXe 0.21.0* (ArcXeFB is 0.7.0 as before; the interface between the two is unchanged): 512 connections
    (`XE_MAX_FILES`, 64 before); half of the video memory the CPU reaches kept for page tables, a mappable
    buffer that may lie in system memory going there once only that half is left (`gem_create_ioctl`,
    `xe_ttm_vram_mgr_visible_reserve`); counters of what is refused; `ArcXeClientsNow` in the registry.
  - *Mesa* (`anv/anv-macos.patch`, a 24th file, `genX_mi_builder.h`): the command builder does not write
    through NULL when a batch cannot grow. `out/apps/anv` is the build.
  - *The translator* (LGPL, `NOTICE`): `native/buffer_cursor.rs` (a pointer that walks a buffer argument
    becomes an index or a number of bytes; vertex and fragment functions only); in `linked_functions.rs` the
    visible-function reference read in typed-pointer text, and a linked module's samplers kept apart.
  - *The Metal driver*: a pipeline's linked functions are linked into the function that calls them
    (`axm_linked_shader_of`); an sRGB texture named for all three usages is made; `newFence`; a queue's
    `getGPUPriority`; a buffer's `setResponsibleProcess:`.
  - *Tests*: `tools/metal/amt_apps.m` (the part `apps`, 58 checks with the eight every part makes of the device
    first); host tests of the list's new lines, the 512, the counters and the reserve; unit tests in the
    translator's two files; `arcxe-xlate --link`.
- **Checks, on the last build.** `tests/run.sh`: 103,133 checks, 0 failed (it was 102,840). The translator's
  library suite: 2,290 pass (2,281), and its integration tests fail where they failed before for want of
  fixtures (24, the same ones on `main`). On the card, each part's total as in 0e: family 154, bind 47, texture
  785, raster 343, compute 410, blit 490, gaps 188, every 165, argbuf 118, caps 94, frameworks 39, layer 252,
  and apps 58: none failed; compositor 223 and server 158 with WindowServer's family answer, on the build
  before the last two changes to the translator (the rewrite's limit to vertex and fragment functions, and a
  test). `apps` on the development Mac's M4: 50 checks, none failed. Not run: `broad`, `lost`, `pipe`.
- **Every program, as it went.** With the star on the list (and ArcXe 0.20.0 still): thirty applications
  started one after another; one helper crashed (AvatarKit, the sRGB texture), SwiftUI's path functions and
  effects did not translate. After those fixes and a restart on 0.21.0 with the star on the list from boot:
  17 of the session's processes with a device, `mediaanalysisd` dead inside `vkCreateDevice` a minute after
  the login (Mesa's NULL), and 22 of 24 test programs started at once refused a device (`vm_bind` errno 28:
  no page table). After the reserve (third and fourth restart): 40 at once, all with a device and their 252
  checks; the icon service's gradient function, the last one seen untranslated, translated after the byte
  form of the rewrite. **The last round of 38 applications** (`final-38-apps.txt`): every one up at the end of
  its turn, no crash report, and in the driver's log three binary archives, one tiled texture, one texture not
  set in a kernel of Contacts, AvatarKit's tessellation, and WebKit's GPU process refused the mapping of the
  bundle by its sandbox.
- **Not seen by this session: any window.** `screencapture` is refused over SSH there, as before. "Ran" means
  started, stayed up, logged nothing. Whether SwiftUI's shapes, gradients and effects, which now go through two
  new rewrites and a link, look right in Weather or System Settings is the owner's to say; the tests say that
  the same constructions compute the right numbers on the card. **The owner has not been asked yet.**
- **What the PC is left as.** ArcXe 0.21.0 (the kext of the fourth restart, 13:26, which is the source as it
  stands; `out/kexts-0.21.0` on the development Mac) and ArcXeFB 0.7.0; what they replaced:
  `/Library/ArcXe/backup/20261130-131203` holds 0.20.0's. The Metal bundle of the source as it stands
  (installed 14:04; `out/apps/metal`: the bundle's binary sha256 `238530f9...`, `libarcxe_metal.dylib`
  `66b75f75...`, `libnvmtl_translate.dylib` `d4aa1277...`, `libvulkan_intel.dylib` `d74e3df7...`); WindowServer
  has had the bundle of 13:25 mapped since the restart and takes this one at its next start.
  `/Library/GPUBundles/ArcXeMTLDriver.allow` = `Google Chrome Helper*`, `*`, `!loginwindow`, `!SecurityAgent`
  (before: `ArcXeMTLDriver.allow.pre-apps-20261130` beside it). `/Library/ArcXe/config` = the ten lines it had
  plus `client-sysmem-mb=16384` (before: `config.pre-apps-all-20261130`). So **every program that starts there
  gets a device.** `~/arcxe-dev/apps` holds the kexts, the bundle, the installer, the report and the test
  program. The way back to one browser: `sudo cp /Library/GPUBundles/ArcXeMTLDriver.allow.pre-apps-20261130
  /Library/GPUBundles/ArcXeMTLDriver.allow` and start the programs again (a logout does it); to 0.20.0 and its
  bundle: `sudo ~/ArcXe-0.20.0/package/install.sh --desktop --apps` writes the config anew (the display lines
  have to be added again: `config.pre-apps-all-20261130` has them), then a restart. OpenCore and the boot
  arguments: untouched.
- **Committed, merged and published the same afternoon, each on the owner's word** ("Commit the working tree
  changes with a sensible message"; "push the branch"; then "merge it into main and publish a release"):
  `apps-on-card` fast-forwarded into `main` and both pushed; release `v0.21.0` (pre-release) with
  `ArcXe-0.21.0-macos-x86_64.tar.gz`, sha256 `6ee88518...9282e2`, kept in `out/release/` and, unpacked, in the
  owner's home folder on the PC (`~/ArcXe-0.21.0`). Kexts, translator, Mesa and bundle were built anew from
  `main` (`out/rel-0.21.0`) and came out the bytes that had run on the PC and are installed there (`cmp`, file
  by file, kexts and all four of the bundle's binaries). `install.sh --desktop --dry` and `--desktop --apps
  --all --dry` passed on the PC from the unpacked archive. The release's notes say that every program is off
  unless asked for, what was started so and how it was judged, that **nobody looked at the programs' windows**,
  and that Safari and WebKit stay off the card. Releases 0.16.0 to 0.20.0 are as they were.
- **Open, in the order they matter**: the owner's eyes on the programs' windows, and somebody working in them
  for more than seconds; WebKit's GPU process (Safari, Mail's messages, every web view), whose sandbox maps
  code from `/System/Library/Extensions`, the frameworks and the cryptexes only and filters an accelerator's
  calls by number: where a bundle could lie for it and which calls pass is not known; tessellation and an sRGB
  texture written by a kernel (AvatarKit); a kernel's stage input of AvatarKit's `blend_generic` kind;
  "texture 3 of TARR_elementwise_add_f16_pack4 is not set" in Contacts and "texture 1 of fpba..." in the
  session's SwiftUI processes (a slot the program leaves empty reads zeroes here as it would on Apple's device;
  whether these functions read it was not looked at); binary archives; the device says it is headless to
  every program but WindowServer; the kext's default for system memory is still 1,024 MiB when the config has
  no line (the report says when buffers were refused for it); and `broad` on this build.
- **The checks to repeat after any change here:** `tests/run.sh`; the translator's library tests (the command
  is in the memory of the branch `chrome-gpu` and in 0e); on the PC `sudo env ARCXE_METAL=1
  ~/arcxe-dev/apps/arcxe-metal --only apps` (58 checks) and the other parts; forty of them at once (`for i in
  $(seq 1 40); do (sudo env ARCXE_METAL=1 ./arcxe-metal --only layer > /tmp/hold.$i.out 2>&1 &); done`, each
  must end "252 checks, 0 failed"); the report's "programs on the card" (connections, the reserve, refusals);
  and a round of applications with the driver's log and `~/Library/Logs/DiagnosticReports` read afterwards.


## 0g. 2026-11-30, later: hot-plug (ArcXe 0.20.0, ArcXeFB 0.7.0; developed on branch `mode-setting`, merged into `main` and released the same day)

The owner asked for display hot-plug on branch `mode-setting`, with the two monitors of section 0f connected.
Nothing of it existed (it was the first open item of 0f). What follows was run on the second physical PC
(`<physical-pc>`, macOS 26.7.3) the same morning, 10:37 to 10:54; the owner said yes, in question dialogs, to
each install and restart (three), to both monitors being treated as unplugged over SSH, and pulled the cables.
The design is [HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 3a, "Hot-plug". The records are in
`out/readings/hotplug-2026-11-30/` (not in the repository).

- **What exists now.** In the core: `xe_display_hpd_look` (the pins, and the pulses the card latches for each),
  `xe_display_detect_port` (one port read anew, the others left alone), `xe_display_monitor_key` (a monitor by
  its EDID), `xe_display_link_check`. `kexts/ArcXe/arcxe_hotplug.h`: what a look means for the heads, plain C.
  In ArcXe 0.20.0: `display-hotplug=1`, a thread call that looks every 250 ms once the first framebuffer has
  its monitor's modes, and what it does (`hotplugGone`, `hotplugCome`, `hotplugRead`, `hotplugLink`,
  `hotplugRelight`, `hotplugGhosts`); the sysctl's words `hotplug`, `unplug head=N`, `replug`; `ArcXeHotplug`
  in the registry. In ArcXeFB 0.7.0: `ARCXEFB_FN_UNPLUGGED`, `ARCXEFB_FN_REPLUGGED`, lists that can be replaced.
  The interface between the kexts is version 3 (a count of the monitors a framebuffer was told of): **the two
  kexts go together; 0.20.0 with ArcXeFB 0.6.0 leaves the framebuffer with its one adopted mode.** No display
  interrupt is taken. **Without `display-hotplug=1` no pin is looked at** and a monitor is "connected" for good,
  as in 0.19.0.
- **The model first.** `tests/run.sh`: 102,840 checks, 0 failed (it was 102,486). The model's monitors can be
  unplugged, plugged in (another EDID, another port), pulse their pins, be deaf, lose a link; `SHOTPLUG_CTL`
  latches. With the address sanitizer the new code is clean; it reports four faults in older test code
  (`test_level4_failures` reads a model it has freed, `tests/host/test_core.c` lines 2475 and 2492, and
  `gpu_rw` in `mock_os.c` twice), which is why a plain `ARCXE_ASAN=1 tests/run.sh` aborts there. Not fixed.
- **An independent review of the diff before it ran** found no lock or memory fault in the new paths and ten
  edge paths, all changed before the card saw the code: the driver's stop did not wait for a look in progress
  (`thread_call_free` succeeds on a running call); a card off the bus read as "every pin low"; a link left
  lost after the limit on training it anew was never looked at again; a head lit by hand did not keep its port
  from the other head; an "unplugged" the framebuffer did not take yet repeated in the log; a failed "replug"
  by hand waited twenty looks nobody makes; a monitor the framebuffer did not take left the head's state
  changed; a mode asked for by its place in the old monitor's list could be set on the new one (hence the
  count in the interface); the second head's first monitor had no fallback mode; an error of the look counted
  as "gone". It also judged two looks (half a second) too short for "gone": it is four now, a second.
- **First boot with it (10:38)**: both monitors as in 0.19.0, then "the hot-plug pins are looked at every
  250 ms"; `ControlDDI` 0x8888, `PinsUp` "B D".
- **By sysctl, no cable touched**: `unplug head=1`, `replug`, `unplug head=0`, `replug`. Each time macOS had
  one display less within the second (`arcxe-modes`), the other head's check passed, and the display came back
  under its old id with its modes; with the first monitor gone the second was the main display. A mode set and
  set back on the display that had come back. WindowServer the same process throughout, no crash report.
- **Real cables, one at a time** (the second monitor's, then the first's; pulled, five seconds, back): gone and
  back as the same display each time. **The owner's word for both: "Done, looked right."** And the card does
  latch pulses with every display interrupt masked: each pull and each plugging was a look with a long pulse.
- **A boot with one monitor** (`display-heads=2`, the second cable out; the case 0f left untried): the second
  framebuffer stayed offline, macOS had one display. Then the cable in, 103 s after boot: port D lit on pipe C,
  the pipe's second screen attached, the second framebuffer online with 11 modes 15 ms later; frames to both
  screens; a mode set and back. **The owner: "Yes, came up right."**
- **Found on the card: macOS does not survive having no display.** The owner swapped the two cables; the first
  monitor's cable left a second after the second one's. Told that both displays were disconnected, CoreDisplay
  put a virtual display in their place ("Setting offline display 0x41dc9d0x main in CGXVFBSelectOnlineState"),
  SkyLight logged "Incoherent display update!" and aborted WindowServer (`abort_for_bad_display_update` under
  `PKGDisplay_display_config_changed`; `WindowServer-2026-11-30-104528.ips` in the records). The login session
  ended, the boot session's objects were withdrawn, and the next WindowServer composited in software; the
  monitors, each on the other's port, were lit and given to that WindowServer correctly ("another monitor",
  both lists replaced). Why SkyLight finds the update incoherent was not followed. **Since then the last
  display macOS has is never taken away**: its head goes dark, its framebuffer is told nothing until another
  head shows a monitor or the monitor is back.
- **With that (third boot, 10:51, the cables still swapped: the firmware's picture on the MAG on port B)**: by
  sysctl, both heads unplugged for 14 s with nothing lit, WindowServer alive and one display listed throughout;
  `replug`: the first monitor "is back ... macOS kept the display meanwhile and is told nothing", the second
  plugged in. Then **the owner pulled both cables and put them back the original way round**: the second gone
  (told), the first gone half a second later (not told); the G25H4 into port B, which the MAG had been on:
  "another monitor", the first framebuffer's lists replaced with the display connected throughout (15 modes
  where 11 were), and macOS has it as its own display again (id 0x58c94840); four seconds later that monitor
  took its pin away for a moment and reported its link lost, and the mode was set again once
  (`LinksTrainedAnew` 1); the MAG into port D: "another monitor" on the second head. Both checks passed, a
  mode of another size set and set back on each display, frames to both screens, the same WindowServer (pid
  202) as at boot. **The owner: "Both back, looks right."**
- **What ran on the card, and what did not.** Ran: gone and come on each head by pin and by hand; the second
  head's first monitor after boot; the last display kept; another monitor on a head, on both heads, lists
  replaced; a monitor read anew after a long pulse (twice, once at boot after macOS's own mode set); a link
  trained anew once. Not run: a monitor of another size or with fewer modes than the place and lists of the
  one before (both monitors are 2560 x 1440); a port other than B and D; a short pulse with a head on that
  port (one short pulse was latched, on a port no head showed just then); a monitor that does not answer; a
  monitor that cannot be lit and its waits; a monitor's power button; anything longer than minutes; sleep;
  one head only (`display-heads=1`); the VM.
- **Found and not followed.** At every boot macOS sets 240 Hz on the first display and, when the second
  display comes online a second later, sets 60 Hz again (so did 0.19.0's boots: the trace has both lines);
  the owner had 240 Hz later by hand. Not this driver's choice; where macOS keeps it was not read.
- **What the PC is left as.** ArcXe 0.20.0 and ArcXeFB 0.7.0 (the build of the third boot, which is the source
  as committed; what they replaced: `/Library/ArcXe/backup/20261130-103705` holds 0.19.0's), the Metal bundle
  untouched, `/Library/ArcXe/config` = the nine lines it had plus `display-hotplug=1` (before:
  `config.pre-hotplug-20261130` beside it). Running since 10:51, both monitors on their original ports,
  WindowServer the boot session's. `~/arcxe-dev/hp` holds the kexts and the installer that were used,
  `~/ArcXe-0.20.0` the release; `out/kexts-hp` on the development Mac has the same kexts. Way back to 0.19.0: `sudo
  ~/ArcXe-0.19.0/package/install.sh --with-fb` from the release unpacked there (its kexts are in its
  `out/kexts`), the config copied back, restart. OpenCore and the boot arguments: untouched.
- **Committed, merged and published the same morning, each on the owner's word** ("commit it and push the
  branch"; then "merge it into main and publish a release"): `mode-setting` fast-forwarded into `main` and both
  pushed; release `v0.20.0` (pre-release) with `ArcXe-0.20.0-macos-x86_64.tar.gz`, sha256 `2241a982...759a99`,
  kept in `out/release/` and, unpacked, in the owner's home folder on the PC. Its kexts were built from `main`
  (`out/kexts-0.20.0`) and are the bytes that ran on the PC and are installed there; its Metal bundle is
  0.19.0's (`out/chrome-gpu/metal-final2`: nothing under `metal/`, `anv/` or `translator/` has changed since),
  also the installed one (`cmp`, file by file). `install.sh --desktop --apps --dry` passed on the PC from the
  unpacked archive. The release's notes say that hot-plug is off unless asked for, that the two kexts go
  together, what ran and what did not. Releases 0.16.0 to 0.19.0 are as they were.
- **Open, in the order they matter**: the cases under "did not run"; why SkyLight aborts with no display (a Mac without a monitor runs: something of this
  machine's displays differs); hot-plug as an interrupt (a quarter of a second sooner, and the handler would
  own the display's interrupt registers); the sanitizer's four findings in old tests; and 0f's list (5K on the
  second head, three monitors, HDMI, `system_profiler`, sleep, the VM).
- **The checks to repeat after any change here:** `tests/run.sh` (102,840 checks); on the PC, after a boot:
  "the hot-plug pins are looked at" in the trace and `ArcXeHotplug` in `ioreg -r -c ArcXe -d 1`; then `sudo
  sysctl debug.arcxe_display="unplug head=1"`, `="unplug head=0"`, ten seconds, `=replug`, with
  `~/arcxe-modes` and `pgrep -x WindowServer` after each (one display listed while both are dark, the same
  process to the end, two displays after), `=check` and `="check head=1"`, and a mode set on each display.
  And a hand on the cables: one, the other, both.


## 0f. 2026-11-30: a second monitor (ArcXe 0.19.0, ArcXeFB 0.6.0; developed on branch `mode-setting`, merged into `main` and released the same day)

The owner connected a second monitor ("MAG 273Q X24", on the card's DisplayPort D) to the second physical PC
(`<physical-pc>`; the first, "G25H4", is on port B) and asked for multiple monitor support, on branch
`mode-setting`, which was first fast-forwarded to `main` (it was six commits behind; nothing pushed). The owner
said yes, in a question dialog, to installing and restarting that PC "as needed" for this day's testing. What
follows was run there, on macOS 26.7.3; the design is [HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 3a, "A second
monitor". The records are in `out/readings/multihead-2026-11-30/` (not in the repository).

- **What exists now.** In the core: two heads (`struct xe_display_head`; head 0 is pipe A, head 1 **pipe C**,
  which has slices 3 and 4 of the data buffer to itself, so nothing of pipe A's changes when it comes or goes);
  a mode set, a switch-off, a check and a plane per head; the core clock raised under the other head's running
  pipe (the squasher, as Linux does it) and lowered only with every pipe off; a place per head for its
  framebuffers, for head 1 either allocated or kept from the bring-up (`ArcXeOptions.displayPlaceOffset`); the
  firmware's port, so that a take-over lights the monitor the firmware lit. In ArcXeFB 0.6.0: a second
  framebuffer object made by the first on request, offline until it is handed a monitor. In ArcXe 0.19.0:
  `display-heads=2`, the sysctl's `head=1`, an AGDC object that names two framebuffers, a display pipe with two
  screens. **Without `display-heads=2` none of the macOS side exists**: one framebuffer, one pipe, as 0.18.0.
- **The model first.** `tests/run.sh`: 102,486 checks, 0 failed (it was 102,334). The model's display engine has
  two monitors and two pipes now and counts two more things hardware does not forgive (a core clock below what
  a running pipe needs, a slice taken from the pipe that uses it). The 51 registers Linux left for one monitor
  are still what a single head leaves.
- **An independent review of the diff before it ran** found no certain fault in the boot flow and seven edge
  paths, all changed: a head that was never lit, switched off by hand, would have taken data buffer slices a
  firmware's running pipe may use (now only a head this driver lit gives slices back); a lost race in making
  the second framebuffer would have called IOFramebuffer's `stop` on an object that has no controller yet (one
  maker at a time now); a framebuffer told twice believed the second word without comparing the screen; the
  pipe's second screen could outlive its memory after an `off head=1` by hand; its geometry was taken outside
  the lock; `on` for head 0 could read the ports anew under a second framebuffer that has its modes; and the
  wait in front of the AGDC object was too long.
- **By hand first, WindowServer not involved** (0.19.0 installed, the config as it was; 08:51): the boot was
  0.18.0's (take-over on port B, "the firmware's picture is on port B", modes, 240 Hz). Then
  `sudo sysctl debug.arcxe_display="on head=1"`: **port D lit on pipe C at the first attempt**, 2560 x 1440 at
  59.951 Hz, 2.7 Gbit/s x 4 (swing 2, 3 + 1 tries), framebuffer at video memory 0xd600000, with the first
  monitor's picture running at 240 Hz beside it; `check` and `check head=1` both pass. Head 1 through 240 Hz
  (1051.01 MHz, 8.1 x 4: "core clock 489600 kHz -> 530400 kHz while pipe A runs", the desktop's pipe), 1920 x
  1080 and back; a size its monitor has not is refused with the picture left. Head 0 through macOS
  (`arcxe-modes`: 60 Hz, 1920 x 1080, 144, 240, 250) with head 1 running, both checks passing after each;
  `off head=1` and on again; with head 0 at 60 Hz alone (204 MHz) and head 1 lit beside it, 250 Hz on head 0
  raised the clock a second time under pipe C (`CoreClockRaisedUnderARunningPipe` 2). WindowServer the same
  process throughout.
- **With `display-heads=2`, the first try: macOS dropped the second framebuffer.** Everything in the kernel
  happened (the second framebuffer made at 8.2 s, WindowServer opened it, the AGDC object named two, port D
  lit at 11.8 s, handed over and "online" at 19.8 s) and macOS still had one display. CoreDisplay's own log
  says why: "Creating FB 2 of 2", "MemoryMapFramebuffer: Can't map framebuffer error(0xe00002c2)", "Failed to
  create FB 2 of 2 (Failed to map VRAM)". **It maps every framebuffer's video memory when WindowServer starts,
  connected or not**, and the second framebuffer had none until its monitor was lit. Nothing crashed; the
  second monitor stayed lit and black. Since then the second screen has a place that is decided before the
  card is touched (32 MiB right behind what is kept for the firmware's framebuffer) and the second framebuffer
  publishes it from its making.
- **The second try, and the third boot the same** (09:01, 09:05): "Created FB 2 of 2", "GPU: FB: 2 of 2 opened";
  port D lit at 12.0 s in its place (video memory 0x2000000); both framebuffers told at 19.9 and 20.0 s;
  `arcxe-modes` lists **display 1: vendor 0x3669, 581 x 339 mm, 2560 x 1440, 11 modes** beside display 0, with
  an `IODisplayConnect` under the second framebuffer. The pipe has two clients; in the first two minutes of the
  third boot 475 frames went to the first screen and 37 to the second (`ScreenFrames`, `SecondScreenFrames`),
  which is the second monitor composited on the card. Modes set by macOS on display 1 (1920 x 1080, 240 Hz,
  120 Hz, 60) and on display 0 between them, six in a row: all set, both checks passing after each. The failed
  transactions are the ones there always were (the colour matrix of a fade, one rectangle per change of size).
  Both framebuffers stay in power state "on".
- **A WindowServer that starts later** (killed on purpose, as before): the new one made both framebuffers
  ("2 of 2 opened"), set a mode on each, no crash report; it composites in software, as every WindowServer
  after the boot session's does.
- **Not seen by this session: the screens.** What says two pictures are there is what said it of one: each pipe
  counts frames, reports no underrun, each monitor's own registers say its lanes are locked and a stream is in
  sync, macOS lists two displays, and frames are copied to both screens. Whether the second monitor shows the
  desktop right, where macOS has arranged it, and whether the pointer crosses over well is the owner's to say.
  **The owner's word, the same morning, asked "Does the second monitor show the macOS desktop correctly?":
  "Looks right."** (No more was asked or said: not about the arrangement, the pointer, or a mode change seen
  by eye.)
- **Found and not followed.** `system_profiler SPDisplaysDataType` lists only the first display, while
  WindowServer (`CGGetOnlineDisplayList`) has both; what it keys on was not read (the two framebuffers declare
  no `IOFBDependentID`). The pipe's copies run one after the other on one thread: two screens at high refresh
  rates share it.
- **What the PC is left as.** ArcXe 0.19.0 and ArcXeFB 0.6.0 installed (what they replaced:
  `/Library/ArcXe/backup/20261130-*`; the Metal bundle is still `chrome-gpu`'s), `/Library/ArcXe/config` = the
  eight lines it had plus `display-heads=2` (before: `config.pre-heads-20261130` beside it; copy it back and
  restart for one display as before). Running since 09:05 with two displays. `~/arcxe-dev/mm` holds the kexts
  and the installer that were used. OpenCore and the boot arguments: untouched.
- **Committed, merged and published the same morning, each on the owner's word** ("commit it and push the
  branch"; then "merge it into main and publish a release"): `mode-setting` fast-forwarded into `main` and both
  pushed; release `v0.19.0` (pre-release) with `ArcXe-0.19.0-macos-x86_64.tar.gz`, sha256 `e8aa3d96...308de0`,
  kept in `out/release/` and, unpacked, in the owner's home folder on the PC. It holds the kexts that run on the
  PC and **the Metal bundle of section 0e** (`out/chrome-gpu/metal-final2`), which is the one that runs there:
  rebuilt from the committed source, kexts and bundle come out the same bytes, and the archive's are the
  installed ones (`cmp`). So this is also the first release with programs on the card (`--apps`); its notes say
  so, and that both new things are off unless asked for. `install.sh --desktop --apps --dry` passed on the PC
  from the unpacked archive. Releases 0.16.0, 0.16.3 and 0.18.0 are as they were.
- **Open, in the order they matter**: nothing ran for more than minutes; hot-plug is still not an event (the
  second monitor must be there at boot; one that is unplugged stays connected to macOS, and a boot with
  `display-heads=2` and one monitor, where the second framebuffer should simply stay offline, was not run);
  a preferred mode larger than the 32 MiB place (5K) is not lit; three monitors, or HDMI; mirroring from System
  Settings and the arrangement of the two displays were not tried; `system_profiler` (above); sleep; the VM.
- **The checks to repeat after any change here:** `tests/run.sh` (102,486 checks); on the PC
  `sudo sysctl debug.arcxe_display=check` and `="check head=1"`, `~/arcxe-modes` (two displays), a mode of
  another size set and set back on each (`arcxe-modes -d 1 set 1920 1080`), `ScreenFrames` and
  `SecondScreenFrames` in `ArcXePipe` both counting, CoreDisplay's "GPU: FB: 2 of 2 opened" in WindowServer's
  log, and `sudo killall -9 WindowServer` once (it ends the login session).


## 0e. 2026-11-29, night: programs on the card: Google Chrome's GPU process (branch `chrome-gpu`, merged into `main` the same night; released with 0.19.0, section 0f)

The owner asked: "Complete the gpu features support for this driver project, the physical PC has the latest build
installed but in its Chrome browser's chrome://gpu/ page it displays it has every features disabled and cannot use
WebGL, create a seperate branch for this development". What follows was run on the second physical PC
(`<physical-pc>`, macOS 26.7.3, Google Chrome 158.0.8127.89, ArcXe 0.18.0 and ArcXeFB 0.5.0 as released: **no kext
was changed**), from the development Mac over SSH. The account of each obstacle is
[HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 8, "A browser's GPU process on the card"; what the device now says of
itself and why is "What the device says of itself" there.

- **Why every feature was disabled.** The driver bundle gave a Metal device to WindowServer and to nobody else:
  the system log had "ArcXeMTL gate: Google Chrome (1342): no device: not asked for". Behind that, in the order
  they were met: only root's processes may open the kext (`client-any-user=1` was not set); ANGLE asks GPU
  family Mac2 before anything else and the device said Common1; and the browser's sandbox for its GPU process
  refused four things the driver did (the list of processes in `/Library/ArcXe`, a user client on the `ArcXe`
  service instead of on the accelerator, `/dev/null` opened for writing, a temporary file behind Mesa's state
  tables).
- **What exists now** (all in the Metal bundle, the installer and the report; `git log f5e1d90..chrome-gpu`):
  - the list of processes beside the bundle, `/Library/GPUBundles/ArcXeMTLDriver.allow`, with prefix lines
    (`Google Chrome Helper*`); `install_metal.sh` carries a list at the old place over; `install.sh --desktop
    --apps [--allow <name>]` writes the list and `client-any-user=1`; `tools/arcxe-report.sh` has "programs on
    the card";
  - Mesa's layer (`anv/arcxe/intel_arcxe.c`, `anv/anv-macos.patch`): the accelerator first for every process,
    `/dev/null` read-only, state tables as anonymous memory; and one character in Mesa's SPIR-V front end
    (`vtn_structured_cfg.c`), where a break out of a selection was dropped;
  - the Metal driver: GPU family Mac2 (WindowServer still Common1), several viewports and scissors, layered
    passes, the LOD clamps of a sampler's binding, stencil feedback, raster order groups, indirect command
    buffers filled by the processor (`AXMIndirect.m`), integers in a vertex buffer read as floats, an array of
    samplers as a function's own argument (its member picked by a constant or when the function runs), a
    multisampled texture with the shader-write usage, "scheduled" told when the card is done for a command
    buffer that wrote a program's own IOSurface, a pipeline state that draws nothing in place of one whose
    shader cannot be translated (for a listed program only), the shader store falling back to a folder a
    sandboxed process can write (Chrome's sandbox allows neither: no store there), no display-pipe marks from
    an ordinary user's program, an argument encoder that looks inside a struct of resources (an array of
    buffers as `metal::array`), `ARCXE_METAL_VK_ERRORS=1`, `ARCXE_METAL_FAMILY`, `ARCXE_METAL_LENIENT`, and the
    dump's `<name>.refused-<n>.ll`;
  - the translator (LGPL, `NOTICE`): the stencil export kept when the driver says the card has it; the pixel
    interlock around a fragment function with an argument in a raster order group; and
    `native/sampler_index.rs`, which makes a sampler picked from an array at run time into a sample of each
    member and a choice, and ANGLE's table of pointers to such arrays into the arrays; and
    `native/stage_barrier.rs`, which makes a barrier in a fragment or a vertex function the memory barrier it
    is there;
  - `tools/metal/amt_family.m`, the part `family`: 146 checks; `argbuf.wrapped` in `amt_argbuf.m`;
    `tests/browser/`: the browser driven from the development Mac ([DEVELOPMENT.md](DEVELOPMENT.md), "A
    browser").
- **Run on the card, as root through Metal's loader** (the test program, `ARCXE_METAL=1`), on the final build:
  `family` 146 checks, none failed (and the same program on the development Mac's M4: 143, none failed; the
  three it passes over say that tessellation is not there); and each part's total with the eight checks the
  program makes of the device first: family 154, bind 47, texture 785, raster 343, compute 410, blit 490, gaps
  188, every 165, argbuf 118, caps 94, frameworks 39, layer 252, and with WindowServer's family answer
  compositor 223 and server 158: none failed. The translator's own suite on the development Mac: 2,281 pass,
  and `tests/arcxe_family.rs`; the host tests: 102,334 checks, none failed. (`lost`, `pipe` and `broad` were
  not run: the first two reach into a session somebody is using.)
  - One thing seen and not explained: the compositor part's "transforms: the tree drawn again gives the same
    bytes" failed in the first two full runs of the evening (some 6,000 of 14.7 million bytes apart by up to 2)
    and in none of the fourteen runs after them, with either form of Mesa's state table and with the released
    bundle. It compares a tree's second frame with its last; Core Animation makes pipeline states in the
    background while the first frames are drawn.
- **Run in the browser, as the logged-in user, sandboxed, no switches** (after the restart below; a profile of
  its own in `/tmp`, started over SSH, read through the browser's debugging port):
  `chrome://gpu`'s list: `2d_canvas`, `gpu_compositing`, `rasterization`, `video_decode`, `webgl`, `webgpu`
  "enabled", `opengl` and `skia_graphite` "enabled_on", display type `ANGLE_METAL`, renderer "ANGLE (Intel, ANGLE
  Metal Renderer: Intel(R) Arc(tm) A750 Graphics (DG2), Version 26.7.3 (Build 25G342))", sandboxed. WebGL 1 and
  WebGL 2 triangles, a WebGPU triangle and a WebGPU kernel, a 2D canvas: read back right. The WebGL Aquarium
  (500 fish): about 100 frames a second from 2.5 s after loading. A 960 x 540 H.264 video: 150 frames decoded
  in five seconds, none dropped, the browser's capture of the page shows it, and a frame of it loaded into a
  WebGL texture reads back.
- **Khronos's WebGL conformance tests, 1.0.4, in that browser** (`tests/browser/conformance.mjs`, half an hour;
  the records are in `out/readings/chrome-gpu-2026-11-29/`, not in the repository). The folder `conformance`,
  all of it: **88,757 of 88,895 checks passed**, 138 failed, in 8 of its pages; then the suite's dEQP shader
  tests as far as they got before the browser was restarted: 22,746 more checks, none failed. The 8 pages:
  - four were this driver's, and pass since (each run again alone with the final build): `attribs/
    gl-vertexattribpointer-offsets` (108 of 406: integers read as floats; now 406 of 406),
    `glsl/bugs/sampler-array-using-loop-index`, `limits/gl-min-textures` and `uniforms/uniform-default-values`
    (1, 1 and 12: an array of samplers; now 3 of 3, 3 of 3 and 341 of 341);
  - three fail the same way in the same browser on the development Mac's own GPU (an Apple M4):
    `glsl/misc/shader-with-double-underscore` (2), `offscreencanvas/methods` and `methods-worker` (1 each);
  - one is ANGLE's answer for a GPU that is not Apple's: `misc/shader-precision-format` (12: it reports every
    float precision as 32 bits).
  In the first run the test of the sampler array ended the browser's GPU process (a refused pipeline state is a
  lost context to ANGLE), and every test after it found WebGL switched off for the page: that is what the state
  that draws nothing is for. In the whole second run the driver's log had lines for that shader and nothing
  else, and the GPU process was the same process from the first test to the last (746 MiB after half an hour).
- **The same suite's version 2.0.1, for WebGL 2** (later the same night; records in the same folder).
  - Run whole it does WebGL 1's tests again in a WebGL 2 context, then dEQP's, then what only WebGL 2 has. In
    forty minutes: the folder `conformance`, **97,510 of 97,514 checks**, the four in the three pages that fail
    on an Apple GPU too (`shader-precision-format` passes in this version), and 263,922 of 263,924 of dEQP's
    shader tests as far as they got. The two: `functions.control_flow.mixed_return_break_continue`, as a vertex
    and as a fragment function, a loop left by `continue`, `break` and `return`, which gave the value behind
    the loop. **A bug in Mesa's SPIR-V front end** (a break out of a selection dropped; one character,
    HOW-IT-WORKS.md, section 6, "A break out of a selection"): the page is 15,389 of 15,389 since, and
    `tests/browser/control-flow.js` is the shader.
  - The folder `conformance2` alone (`conformance.mjs 2.0.1 120 <file> conformance2`), 46 minutes, on the final
    build: **301,653 of 301,703 checks passed**. The 50 are in three pages that fail the same way in the same
    browser on the development Mac's M4: `offscreencanvas/methods-2` and `methods-2-worker` (1 each) and
    `textures/misc/immutable-tex-render-feedback` (48 of 3,265 there too). The GPU process was one process
    from the first test to the last (274 MiB and idle afterwards), and the driver's log had five lines: a
    canvas of 16,384 x 16,384, whose 1 GiB surface the driver could not carry (`vkAllocateMemory`:
    out of device memory; the test passes, the browser makes do), and one draw with a texture not set.
  - A first run of that folder found two faults of the driver's, both fixed before the run above:
    `buffers/uniform-buffers` (2 checks: an array of uniform blocks is an argument buffer with a
    `metal::array` of buffers, which the argument encoder did not look into) and
    `extensions/webgl-shader-pixel-local-storage` (8 checks: a barrier in a fragment function, which the
    translator refused); 49 of 49 and 444 of 444 since.
  - **And one thing that is not the driver's, which whoever runs these tests has to know**: two pages
    (`rendering/framebuffer-texture-level1`, `draw-with-integer-texture-base-level`) make ANGLE's front end
    log a portability message that Chrome answers with `DumpWithoutCrashing`, and on this PC that ends the GPU
    process (`EXC_GUARD`, an illegal move of Mach port 0x103, in Chrome's own code; three reports in
    `/Library/Logs/DiagnosticReports`). After the second time the browser switches WebGL off for the page.
    The same happens with the driver told to refuse the browser and WebGL drawn by the processor, so it is
    Chrome's on this machine. With `--disable-dump-without-crashing-on-angle-portability-messages` both pages
    pass on the card, and the run above was made with that switch. A person's own Chrome meets this only on a
    page that sets a texture's base level before the texture is complete.
- **The restart.** Asked in a question dialog, "May I add the line and restart the PC now?", the owner chose
  **"Yes, restart now"**. `/Library/ArcXe/config` got `client-any-user=1` (the file before:
  `config.pre-apps-20261129` beside it), the PC was restarted at 20:20, came up with the desktop composited on
  the card by the new bundle (`BootSet=M`, the pipe copying frames, the take-over and the monitor's modes as
  in section 0d), and the owner logged in.
- **What the PC is left as.** ArcXe 0.18.0 and ArcXeFB 0.5.0 as before. In `/Library/GPUBundles` the bundle of
  this branch (built on the development Mac from the branch's source, the last one after WebGL 2's findings:
  `libarcxe_metal.dylib` sha256 `bc3a69fd...`, `libnvmtl_translate.dylib` `9120a162...`,
  `libvulkan_intel.dylib` `79618062...`, the bundle's own binary `a8464cde...`; Mesa by `build/build_anv.sh`
  from pristine Mesa and the patch) and `ArcXeMTLDriver.allow` with the one line `Google Chrome Helper*`.
  WindowServer has had the bundle of the restart mapped since 20:20 and takes this one at its next start.
  `/Library/ArcXe/config` = `level=8 auto=1 desktop=1 boot-settle-ms=2000 display=1 display-takeover=1
  display-modes=1 client-any-user=1`. The way back: `sudo ~/ArcXe-0.18.0/package/install_metal.sh --bundle
  ~/ArcXe-0.18.0/out/metal/ArcXeMTLDriver.bundle`, remove the `.allow` file, copy `config.pre-apps-20261129`
  over the config, restart. `~/arcxe-dev` in the owner's home folder holds the test program and the bundles
  that were tried.
- **Not seen by this session: the glass.** Everything the browser reported is what its own GPU process read
  back. That its window shows it (WindowServer takes the browser's surfaces as textures of its own device) is
  the owner's to say; `screencapture` is refused there for want of the screen-recording permission, for root
  too. **The owner's word, the same night**, asked "Does Chrome's window look right on the PC's screen after
  you restart Chrome?": **"Looks right"**. (Their own Chrome, with the final build; what they opened in it was
  not said.)
- **On the development Mac, for whoever builds next** (macOS 27.2, Command Line Tools 21): the Mesa toolchain's
  Python environment and pkg-config files had the project's old path in them (edited in `out/`, not in the
  repository); Mesa's two host tools no longer link there (LLD 22 cannot read the SDK's `arm64e.x1` entries), so
  `out/anv-release/host` was copied into the new output directory, which the build script accepts when its
  `BASE` matches; Apple clang 21 warns 56 times of Mesa's own array designators (`-Wno-c99-designator` in
  `build_anv.sh`, the ceiling in `anv/WARNINGS` unchanged); `build_translator.sh` sets
  `CARGO_PROFILE_RELEASE_STRIP=none` because macOS 27's loader refuses the stripped procedural-macro libraries.
  Four tests of the translator's suite (`declared_capabilities_are_needed`) say "no fixture": the fixtures are
  not in this copy.
- **Open, in the order they matter**: hours instead of minutes, and
  more than one tab's worth of memory (all clients share 1,024 MiB of wired system memory and the card's 8 GiB);
  tessellation, the one row of Mac2's families that is not there; Core Animation's `Tc33Xh_Isrc`, which the
  translator cannot translate and which keeps WindowServer on Common1; a place for a sandboxed process's
  translated shaders; a surface of 1 GiB (a canvas of 16,384 x 16,384), which the driver cannot carry; in the
  translator, a buffer picked at run time from an array of buffers in an argument buffer, and a `constant`
  pointer loaded from a `device` argument buffer (both met while writing `argbuf.wrapped`, neither by the
  browser); WindowServer itself with the bundle as it is now (it has run the test program's compositor and
  server parts, not a login); other programs, each to be
  tried before it is put on the list; Safari cannot load the bundle at all. **Merged into `main` the same night at
  the owner's word ("Merge into main"; a fast-forward, the branch's commits as they are), and pushed to GitHub
  at the next ("Push main"). Not released**: 0.18.0 does not have it, and a release is the owner's to ask for.

## 0d. 2026-11-29, evening: mode setting under the desktop on the physical PC (ArcXe 0.18.0, ArcXeFB 0.5.0; developed on branch `mode-setting`, merged into `main` and released the same evening)

The owner asked for the last part of mode setting, developed and tested on the second physical PC (`<physical-pc>`)
because the Proxmox host is out of order for reasons of its own. The owner switched passwordless `sudo` on there for
the testing (`/etc/sudoers.d/arcxe-dev`; theirs to remove) and allowed restarts. What follows was run there, on
macOS 26.7.3, the monitor "G25H4" on the card's DisplayPort B; the design is [HOW-IT-WORKS.md](HOW-IT-WORKS.md),
section 3a, "On a PC". The records are in `out/readings/modeset-pc-2026-11-29/` (not in the repository).

- **What exists now.** In the core: a mode set whose framebuffer lives in a place the caller names (`fb_fixed`),
  modes by their number, `arcxe_core_display_boot_place`, the EDID and full timings handed out. In ArcXe:
  `display-takeover=1` and `display-modes=1` (sysctl words `takeover`, `modes`), `displaySetModeForFb`. In ArcXeFB
  0.5.0: the monitor's modes, DDC, the connection-change interrupt, `setDisplayMode` through ArcXe
  (`arcxefb_modes.h`). `tools/arcxe-modes.c` lists and sets modes through WindowServer from a shell (it works
  over SSH as the logged-in user, and with `sudo` at the login window). Both settings are off unless asked for:
  an install with `--desktop` behaves as 0.16.3 did, and that was the first boot of 0.18.0 there.
- **Detection beside the firmware's picture** (`sysctl debug.arcxe_display=detect`): engine up at the core clock
  the firmware runs (163.2 MHz), the table read (all four ports lane-reversed, as on the card in the VM), port B:
  15 modes, 33 AUX transfers. The picture stayed and the pipe went on copying frames.
- **The take-over in place, at the first attempt** (`on takeover`, at the login window): "pipe A was lit by
  somebody else: switched off", port B lit 60 ms later at 2560 x 1440 at 60 Hz, 2.7 Gbit/s x 4, framebuffer at
  video memory 0 "(the place it was given)" behind GTT 0xfa0d0000, check passed, WindowServer the same process.
  Then five more by hand in place, each with a passing check: 144 Hz (5.4 x 4), 250 Hz (8.1 x 4), 1920 x 1080
  with the 2560 x 1440 desktop scaled into it, 120 Hz at 10 bits, and back.
- **The join** (`modes`): AppleDisplay got the EDID (vendor 0x2163, product 0x2521), `system_profiler` names the
  display "G25H4" with "2560 x 1440 @ 60.00Hz", and macOS lists the 15 modes (542 x 310 mm). WindowServer the same
  process.
- **Modes set by macOS** (through `arcxe-modes`, which asks WindowServer as System Settings does): eleven in two
  boots, none failed, each followed by a passing check: 2560 x 1440 at 144, 250, 120 and 60 Hz, 1920 x 1080,
  1280 x 720 at 50, 1024 x 768, 640 x 480 (one lane of 1.62 Gbit/s). On a change of size the pipe's next frames
  have the new size (a frame of 1920 x 1080 is copied in 2.7 ms, of 640 x 480 in 0.4 ms), one transaction of
  the old size is refused each time ("FailedRectangle"), and about nineteen transactions per change set bit 6
  (`UnknownSetBits` = 64, the colour matrix this pipe says it has not: WindowServer's fade around a mode
  change), which fail as they always did.
- **At boot, the first try: WindowServer aborted at every start.** With the join made inside the bring-up
  (12.3 s, before WindowServer had built its displays), CoreDisplay's `build_mode_list_if_needed` asserted
  "ModeInfoCount is < 1 ... ioModeIDCount: 1": it still held the adopted mode's number, asked the framebuffer
  about it, and the framebuffer no longer knew it. Four crash reports in 25 s and no login window; put right
  over SSH by taking the three lines out of the config and restarting. Two changes since: **the adopted mode's
  number stays answered after the join** (it stands for the mode lit at the join and is not listed), and **the
  join at boot waits** for five seconds after the display pipe's first frame (or a minute without one), so that
  it reaches a WindowServer that is running, as a monitor being plugged in does. ArcXeFB also waits until a
  WindowServer has had its connection open for five seconds; that connection is opened 8.5 s into the boot,
  three seconds before the pipe is ready, so by itself it is no measure of WindowServer's displays being built.
- **At boot, as it is now, three boots alike**: take-over at 11.4 s (inside the traced attempt), pipe ready
  "lit by this driver in the firmware's framebuffer" at 11.6 to 11.8 s, WindowServer's grant right after, the
  framebuffer told at 19.1 to 19.2 s, the monitor named and its modes listed at login, mode sets working, no
  crash report.
- **A WindowServer that starts while the monitor's modes are in place** (killed on purpose, as a log-out or a
  crash would end it): the new one came up at once with the 15 modes ("Setting mode 0x1001"), no crash. It
  composites in software, as every WindowServer after the boot session's does; that is older than this work.
- **Found by reading before any of it ran**: detection would have switched a port's AUX power off after
  looking at it, and on this display engine a lit DisplayPort link holds that power (now left as found); the
  two calls IOGraphics makes for the list of modes could have been answered from two different lists (now the
  list the count spoke of). An independent review of the diff found no panic or deadlock and four smaller
  things, all changed: registry properties read without a reference, `detect` allowed under the framebuffer's
  list, mode sets refused while the bring-up's last lines were written, one try fewer on the framebuffer's path.
- **Not seen by this session: the screen.** Everything above is what the pipe counts, what the monitor's own
  registers say (`check`: frames, no underrun, lanes locked, "in sync") and what macOS reports. Whether the
  picture is right at each mode, how long the dark is, and whether the pointer sits right after a change of size
  is the owner's to say. **The owner's word, the same evening, asked "Does the PC's screen look right, including
  after a resolution change in System Settings?": "Looks right."** (No more was asked or said: not which modes
  were tried from System Settings, nor about the pointer.)
- **What the PC is left as.** ArcXe 0.18.0 and ArcXeFB 0.5.0 installed (what they replaced is in
  `/Library/ArcXe/backup/20261129-*`), `/Library/ArcXe/config` = `level=8 auto=1 desktop=1 boot-settle-ms=2000
  display=1 display-takeover=1 display-modes=1` (without the last three lines: `config.pre-display-20261129`
  beside it; copy it back and restart to have the firmware's picture adopted as before). Running since 18:11
  with the desktop composited on the card on the driver's own picture. `~/arcxe-modes` and `~/ArcXe-0.18.0` are
  in the owner's home folder. OpenCore and the boot arguments: untouched.
- **Published the same evening, on the owner's word ("Yes, publish"):** `mode-setting` fast-forwarded into `main`
  and both pushed; release `v0.18.0` (pre-release) with `ArcXe-0.18.0-macos-x86_64.tar.gz`, sha256
  `422cf969...7d5a30`: the kexts that run on the PC (same checksums; rebuilt from the committed source to the
  same bytes), packed on the development Mac with 0.16.0's Metal bundle, kept in `out/release/`. Its notes say
  that both settings are off unless asked for and what a failed take-over means. Releases 0.16.0 and 0.16.3 are
  as they were.
- **Open, in the order they matter**: nothing ran for more than minutes; a first mode set of a take-over that
  fails twice leaves the screen dark until a restart (the firmware's configuration cannot be put back), which
  has not happened and has no remedy yet; nothing was tried with another monitor, another firmware resolution,
  or two monitors; hot-plug is not an event and a link that drops is not retrained; sleep; the VM's side
  ([DEVELOPMENT.md](DEVELOPMENT.md), "What is left", item 7). The trace has no line of ArcXe's for a mode the
  framebuffer set (that call runs on WindowServer's thread, which may not write the file); ArcXeFB's line
  "mode 0x... asked for: set" is the record.
- **The checks to repeat after any change here:** `tests/run.sh` (102,302 checks); on the PC
  `sudo sysctl debug.arcxe_display=check`, `~/arcxe-modes` and a mode of another size set and set back; a boot
  with the three settings, and `sudo killall -9 WindowServer` once (it ends the login session).


## 0c. 2026-11-29, later: mode setting (branch `mode-setting`, ArcXe 0.17.0; merged and released with 0.18.0, section 0d)

The owner asked for "the mode setting function", on a branch of its own, tested in the VM. What follows was
run; where something is inferred it says so. The design is [HOW-IT-WORKS.md](HOW-IT-WORKS.md), section 3a.

- **What exists now.** `kexts/ArcXe/core/xe_display.c`, `xe_display_hw.c`, `xe_dp.c`, `xe_edid.c`, `xe_vbt.c`
  and `xe_display.h` (about 2,600 lines): the card's display engine for pipe A, one DisplayPort output, one
  plane, the pipe's scaler; ported from Linux v6.12's i915 display code. In the kext: `display=1` (light the
  monitor after the bring-up, where no firmware lit the card), `display-mirror=1` (show the console's screen
  on it), `sysctl debug.arcxe_display` (by hand: `on`, `2560x1440@144`, `off`, `detect`, `check`, options),
  the registry's `ArcXeDisplay`. ArcXeFB is unchanged (0.4.1, as on `main`).
- **How it was got right before it touched the card.** The Linux reference VM (100) was started on the card
  (VM 101 stopped meanwhile; never both). It found the monitor on `DP-2` (port B) and lit it, and was read out:
  4,454 non-zero display registers through `/dev/mem`, i915's debug log of a display off and on, its debugfs
  state, the configuration table (8,701 bytes; all four ports lane-reversed) and the EDID. They are in
  `out/readings/modeset-2026-11-29/` (not in the repository). The model's tests then held the port to those
  registers: `test_display_modeset` compares 51 of them, and passed on its first run except for one counter the
  test itself had wrong. The first Linux numbers that turned out to differ from v6.12's source: the data M/N
  denominator (6.18 programs a fixed 0x800000) and the line-time watermark (rounded up); the port follows what
  was on the card.
- **On the card, under macOS 26.6.1 in the VM, at the first attempt of each step** (10:43, ArcXe 0.17.0 with the
  desktop session running at the login window):
  - `detect`: the engine up (core clock 163.2 MHz), the table read from the flash, port B: "G25H4",
    DisplayPort 1.4, up to 8.1 Gbit/s x 4 lanes, TPS4, 15 modes, 33 AUX transfers, no retry; 0.11 s.
  - `on`: lit at 2560 x 1440 at 60 Hz in 0.41 s: link 2.7 Gbit/s x 4 lanes, pattern 4, swing 2, pre-emphasis 1
    (3 + 2 tries; under Linux the same monitor settled on swing 1; a later mode set here did too), framebuffer
    at video memory 0xefc0000 behind GTT 0xfa0f0000, core clock 204 MHz; the check passed.
  - Frames counted: 333 in 5.543 s and 332 in 5.541 s (60.07 and 59.92 a second).
  - Eight more mode sets in a row, each followed by a passing check: 2560 x 1440 at 144 Hz (5.4 Gbit/s x 4),
    1920 x 1080 at 60 (1.62 x 4), 2560 x 1440 at 250 (8.1 x 4, core clock 530.4 MHz), at 120 with 10 bits
    (5.4 x 4), 1280 x 720 (1.62 x 2), a 2560 x 1600 framebuffer scaled into 2560 x 1440, 640 x 480 (1.62 x 1),
    and back. So all four PLL tables, 1, 2 and 4 lanes, both depths and the scaler have run on hardware.
  - `off`, then on again; a `debug.arcxe_run=1` beside it was refused as before (WindowServer has the device).
- **At boot** (`display=1`, `display-mirror=1`, 10:52): lit and mirroring 17.5 s after the start, inside the
  attempt (the trace's `== end` comes after it), then serving, the pipe ready, and WindowServer's Metal
  compositor a minute later as on every boot there. After four more minutes: frame 14,581 (60.0 a second),
  check passed, 12,504 pipe transactions completed (7 `FailedUnknownSet`, as always), 8,745 full mirror copies
  (17.9 s of copying in 243 s; 1.6 to 2.1 ms each, the longest 10.3 ms), 32 of 32 sampled rows the same in the
  console's screen and in the framebuffer the card scans out. The host's capture of the console at that moment
  is the login window (`out/readings/modeset-2026-11-29/screen-1054-console-while-mirrored.png`).
- **Not seen: the monitor.** No session and no camera looked at it. What says a picture is there: the pipe
  counts frames at the mode's rate, reports no underrun, and the monitor's DPCD says every lane is locked, the
  lanes aligned, and a stream "in sync"; and the framebuffer's rows are the console's. Whether it looks right
  (colours, the scaler's 2304 x 1440 window in the middle, the pointer) is the owner's to say.
- **The Proxmox host then reset twice, and why is not known.** At about 11:00:25, some eight minutes into the
  boot above (display lit and mirroring since 17 s, WindowServer compositing, the last check passed at 10:58),
  the host went away without a shutdown: its journal ends in the middle of ordinary lines, `last` says
  "crash", the guest's serial log has ordinary chatter up to 11:00:24 and no panic. It came back by itself at
  11:02. **At about 11:04:30 it did so again, with both VMs stopped and nothing of this project running**, and
  came back at 11:05. Read on the host afterwards: no machine check, no AER line in either boot's kernel log,
  nothing in pstore, the uncorrectable and correctable error status of the root port and of the card's own
  switch all clear (the card's switch ports show `CorrErr+ UnsupReq+` in their device status, as they do after
  any enumeration), 42 degrees. So: one reset while this driver drove the display and copied about 590 MB a
  second into BAR 2 (the mirror; nothing in the VM had written the card's memory at that rate before), and one
  with the card idle under `vfio-pci`. The second speaks against the driver as the cause and for the machine
  (or somebody at its power button); it does not clear the first. The card is the one that dropped off the bus
  in the first PC (section 0b). **Until this is understood, treat a host reset during display work as a
  possible consequence of it**: the experiment that would tell is the same boot with `display=1` and without
  the mirror, then with it, each for half an hour, with the owner's yes (a reset is a power cut for the guest's
  disk). macOS was running when the host died under it the first time; its volume has not been checked since.
  **The owner's word, a few minutes later: the host's case has little room and this was probably heat; the
  case has been opened up and it is not expected again.** (The host's own sensors read 36 to 42 degrees after
  each restart; what the card or the board's regulators reached is not read anywhere.) The host then stayed up.
- **And the guest's disk is not there since.** The start of VM 101 at 11:15 failed: the host no longer sees the
  SATA SSD that is passed through whole (`ata2: link is slow to respond ... hardreset failed, giving up`, at
  that boot and again at a rescan of the port; the 09:48 boot had it at 6.0 Gbps). Nothing of this project
  reaches that drive from the host; it is a cable or the drive's power, disturbed with the case, or the drive
  itself after two power cuts. The owner's to look at. Until it is back nothing more can be run in the VM.
- **What the VM is left as.** Stopped (the host's resets stopped it; `onboot` is 0), and not started again by
  this session. Guest: ArcXe 0.17.0 and ArcXeFB 0.4.1 installed (`/Library/ArcXe/backup/20261129-*`
  hold what they replaced: 0.16.0 and 0.3.0), `/Library/ArcXe/config` = `level=8 auto=1 desktop=1
  boot-settle-ms=2000 display=1 display-mirror=1` (before: `config.pre-display-20261129` beside it; remove the
  last two lines and restart to have the outputs dark again). **So the next start of VM 101 lights the monitor
  and mirrors, 17 s in**, unless the config is put back first (it is read about 15 s into the boot; SSH answers
  at 10 s). Host: nothing changed but a helper script in
  `/tmp`. VM 100 stopped. OpenCore, boot arguments, the VMs' definitions: untouched.
- **ArcXeFB 0.4.1 ran in the VM for the first time** (it came with the build; on `main` since the morning, run
  until now only on the second PC): the pointer's code, the pipe's 64-bit stores: the session starts, the
  pipe's speed test says a MiB of the emulated screen is written in 139 us by `memcpy` and 98 us by 64-bit
  stores, nothing new in the logs.
- **Found on the way.** Port TC1's hot-plug pin reads "plugged in" on this board, which has no such port
  (only the table's ports are believed). A `shutdown_stall` report is written at every restart of the guest,
  before this work too (10:00, with 0.16.0).
- **Open, in the order they matter** ([DEVELOPMENT.md](DEVELOPMENT.md), "What is left", item 7): the framebuffer
  macOS sees is not the one lit here (so no resolution change from System Settings, and in the VM a second copy
  of every frame); a PC whose firmware lit the card has not been tried (`takeover` exists and is model-tested
  only, and would take the picture from under ArcXeFB); hot-plug is not an event; nothing retrains a link that
  drops; HDMI; sleep. The longest it has run is the eight minutes above, which ended with the host's reset.
- **The checks to repeat after any change here:** `tests/run.sh` (101,925 checks); on the guest
  `sudo sysctl debug.arcxe_display=check` (0 and "checked: ..." in `ArcXeDisplay`'s Note), and the mode list
  walked as above.


## 0a. 2026-11-29: a second physical PC: why its desktop stayed in software, and the first accelerated desktop on a card's own display

The owner installed 0.16.0 with `install.sh --desktop` on a second physical PC (`<physical-pc>`; the address is
in the untracked `docs/LOCAL.md`): an AMD Ryzen 5 4500 board, 8 GiB, OpenCore `DBG-109`, SMBIOS MacPro7,1, a new
installation of **macOS 26.7.3 (25G342)**, newer than the 26.6.1 everything private was read on. The A750 is
`GFX0` behind an AMD root port, BAR 0 `0xfb000000`, BAR 2 `0x240000000` + 256 MiB. Lilu, AMFIPass 1.4.1,
WhateverGreen 1.7.2, RestrictEvents and VirtualSMC are loaded. SSH with a key works there; **`sudo` asks for a
password**, so this session could only look. What it saw (three boots in the trace, all alike):

- **The kext is well there.** ArcXe 0.16.0 loads against 26.7.3's kernel and Apple's AGDC class, and every boot
  reaches `job-timer serving` about 10 s in. No card dropping off the bus (the first PC's trouble) in any of the
  three.
- **The firmware lights the card**: pipe A 2560 x 1440, a linear XRGB8888 plane of stride 10240 at video memory 0.
- **The desktop is on the software compositor (`BootSet=S`) for three reasons, none of them a fault of the
  running code:**
  1. `ArcXeFB.kext` is installed and not running: the boot arguments have no `arcxefb=1` (and no `gfxrst=4`,
     which WhateverGreen needs to leave it alone). Apple's `IONDRVFramebuffer` has the screen, the driver says
     "boot display pipe not made: the card's framebuffer (IONDRVFramebuffer) is not ArcXeFB or the boot display",
     and CoreDisplay's vendor test fails as in section 5.0.
  2. **The Metal bundle was installed with mode 700** (`drwx------ root wheel`), so WindowServer, which is not
     root, logs `Cannot find executable for CFBundle </Library/GPUBundles/ArcXeMTLDriver.bundle> (not loaded)`.
     `install_metal.sh` copied the source's modes and only took write permission away; a source that has been
     on exFAT or a share has no modes to copy. **Fixed in the installer** (it now sets `u+rwX,go+rX,go-w` and
     refuses a copy that is not readable by everyone). On a machine installed before: `sudo chmod -R go+rX
     /Library/GPUBundles/ArcXeMTLDriver.bundle`.
  3. No `amfi_get_out_of_my_way=0x1`. A root process that could read the bundle (`efilogin-helper`) was refused
     by the kernel: "Library Validation failed ... mapping process is a platform binary, but mapped file is
     not". **AMFIPass with `-amfipassbeta` does not lift that for this bundle.** `install.sh --desktop` did not
     look for the argument; it does now.
- `tools/arcxe-report.sh` has a new first section, **"desktop acceleration"**, that names each of these with what
  to do (it needs no root; run against this PC it listed the three above, the pipe's own reason, `Granted=No`
  and `BootSet=S`). Its two `log show` predicates asked for `sender == "kernel"` and so found no line of the
  kext's (their sender is the kext); they ask for the process now.
- **Why the arguments were missing although the owner had put them in from the start** (found later the same
  morning): OpenCore starts from a FAT32 USB drive, and its `config.plist` did have
  `amfi_get_out_of_my_way=0x1 amfi=0x80 arcxefb=1 gfxrst=4` in `NVRAM > Add`, but `NVRAM > Delete` did not list
  `boot-args`. OpenCore's `Add` leaves a variable that is already stored alone, so the board's NVRAM kept the
  five arguments of some earlier boot (`WriteFlash` is on). With the owner's yes, `boot-args` was added to
  `NVRAM > Delete > 7C436110-...` in that file (the one entry; the file before is
  `config.plist.pre-bootargs-delete-20261129` beside it; PlistBuddy rewrote the file with tabs, and normalised
  the two differ in that one line). Everything else the driver asks of OpenCore was already right there
  (`DisableIoMapper`, `SecureBootModel = Disabled`, `ResizeAppleGpuBars = 0`, `csr-active-config 03080000`).
  The same drive is where the release archive was unpacked: FAT32 has no modes, hence the bundle's 700.
- The owner ran the `chmod` (06:15; the bundle is 755 now) and restarted at 06:19.
- **After that restart the desktop is composited on the card, on a physical PC's own display, for the first
  time** (06:20, macOS 26.7.3; read over SSH, the picture itself was not seen by this session):
  - `nvram boot-args` has all nine arguments; ArcXeFB 0.3.0 starts 8.4 s into the boot ("2560x1440 published,
    vblank timer at 60 Hz"), `ArcXeIntelFramebuffer` is the card's only framebuffer, console at BAR 2 + 0, 10240
    bytes a row; the AGDC object is made early, the bring-up reaches `job-timer serving` at 11.6 s, "boot
    display pipe ready" 2 ms later, and WindowServer (pid 202) takes the one-shot grant 7 ms after that;
  - WindowServer: GPU wrangler record with framebuffer, accelerator and AGDC, "Metal compositor activated",
    `BootSet=M`; `system_profiler` shows "Intel Arc A750 ... Displays: 2560 x 1440 ... Main Display";
  - the pipe after five minutes with the owner logged in: 150 transactions begun, **141 completed,
    519,782,400 pixels (141 x 2560 x 1440) copied to the firmware's plane**, 9 `FailedUnknownSet` (as in the VM),
    3 "gave up waiting" for a surface still marked busy; one more frame arrived between two looks 30 s apart on
    an idle screen. No crash report, no desktop-guard file, WindowServer the same process throughout.
  - Two Metal methods were asked for and are not in the driver, each answered nil with no visible consequence
    so far: `-[AXMBuffer newTiledTextureWithDescriptor:offset:bytesPerRow:]`, `-[AXMBuffer setResponsibleProcess:]`.
  - **One thing to watch:** 24 s into the boot (about login) the kernel logged once "ERROR: interrupt of an
    engine this card does not have: class 7 instance 63, vector 0xffff", an interrupt identity register that
    read all ones. One bit of one bank, once; the PCI snapshot the driver took afterwards shows the card and
    its bridges as before, and frames went on. Not explained.
  - Reading the registry's `ArcXePipe` first showed zeros: it is the snapshot of the end of the bring-up until
    `sysctl debug.arcxe_agdc` is read (0.16.0's refresh). `arcxe-report.sh` does that read first now, and prints
    the pipe's frame counts under "desktop acceleration".
- **Still unknown there:** how it holds up in use (the longest session anywhere is an hour, in the VM), and
  sleep, which nothing handles.
- **What the owner saw on that screen: the desktop drawn right, no pointer, and every refresh painted from the
  top down, row by row, about two a second.** Both are the pipe's, both were there in the VM unseen, and both
  are answered in **ArcXe 0.16.1 and ArcXeFB 0.4.0, built on the development Mac and packed with 0.16.0's Metal
  bundle (`ArcXe-0.16.1-macos-x86_64.tar.gz`, unpacked in the owner's home folder on the PC). Not run anywhere
  yet**: the VM and its host do not answer since this morning, and on the PC only the owner can install.
  - *The slow painting.* The pipe wrote each frame to the plane through `xe_os_vram_map`, the core's window onto
    video memory, which is uncached on purpose (page tables and batches must be in video memory when the card
    is told). 14.7 MB a frame of uncached stores: measured from outside, 30 pointer moves in 3 s gave 7 frames,
    about 0.43 s each. In the VM the screen was the emulated adapter's memory, plain RAM, mapped write-combining
    (10.8 ms a frame), so it never showed. Now `arcxe_vram_map_screen()` maps the plane write-combining, as
    IOFramebuffer's own mapping of the same memory is; `ArcXePipe` in the registry has the copies' time
    (`CopyPasses`, `CopyMicroseconds`, `CopyLastMicroseconds`, `CopyMaxMicroseconds`).
  - *The pointer.* Read in the PC's CoreDisplay and SkyLight (26.7.3, extracted from its shared cache): SkyLight
    asks CoreDisplay `CGXMPHardwareCursorActive`, which reads `hardwareCursorCapable` and `hardwareCursorActive`
    in IOFramebuffer's shared memory. Not capable means "the cursor is in the framebuffer": the kernel's software
    cursor draws it straight into the screen's memory and nobody composites one into a frame (only a scaled
    accelerator-backed mode sets `gAcceleratorBackedModeForcingSWCursor`). With the pipe each frame was copied
    over it. The screen captures of the VM show the same in hindsight (pointer there under the software
    compositor, not under Metal); the owner had been looking at the console viewer's own pointer.
    `HOW-IT-WORKS.md` had it as "SkyLight draws the cursor into the frame ... to be confirmed by eye": wrong.
    Now ArcXeFB answers `kIOHardwareCursorAttribute`, takes the image through `convertCursorImage` (32 bits,
    straight alpha, up to 256 x 256) and the place through `setCursorState`, and composites the pointer onto
    the screen's memory itself (`kexts/ArcXe/arcxe_cursor.h`, plain C, host-tested: 6,000 random steps against a
    model, clean under the address sanitizer). The pipe takes the pointer's lock for each frame and writes the
    rows the pointer is on with it already on them (`arcxe_pipe_copy` with an overlay), so no frame shows
    without it. Without a pipe (the software compositor, which does not shield a hardware cursor) the vblank
    timer finds what was written over the pointer and puts it back. Boot argument `arcxefbcursor=0` gives the
    old behaviour. It is a software cursor behind the hardware cursor's interface; the card's cursor plane
    needs watermarks and a buffer allocation in the display engine and is not programmed.
  - **0.16.1 and 0.4.0 on the PC (installed by the owner, restart at 06:55): the pointer is there, the frames
    are as slow as before.** The pointer after two minutes: 15 images (none refused), 2,852 moves, 1,510 paints,
    5,464 frame rows written with it on them, a 16 x 32 image, "frames by the display pipe" (whether it sits
    right under the hot spot is the owner's to say). The copies: 113 passes, 445 ms each on average, the last
    453 ms: **the write-combining mapping changed nothing, because this machine has no write-combining.** It is
    an AMD processor, and its OpenCore had the kernel patch "Algrey / Zormeister | _mtrr_update_action | Fix PAT
    | 15.0+" enabled, which keeps XNU from setting up the page attribute table: the entry XNU's write-combining
    mappings point at stays "uncached" as the firmware left it. Every such mapping in macOS is then uncached,
    IOFramebuffer's too. With the owner's yes the configuration on the USB drive now has that patch disabled and
    "Shaneee / Zormeister | _mtrr_update_action | Fix PAT | 15.0+" enabled instead (two booleans; the file before
    is `config.plist.pre-shaneee-pat-20261129`). A pipe that does not depend on the processor's memory types
    would copy with the card's copy engine (section 6), which is the real answer.
  - **Restarted with Shaneee's patch (07:01): no change, 453 ms a frame, to the tenth of a millisecond what it
    was (and the largest, 456.9 ms, the same in two boots).** So the patch was not the reason, or not the only
    one; the conclusion above was drawn too early and the README no longer states it as fact. What was then
    measured: during frames `kernel_task` uses 80 to 95 % of a processor, so the copy is work, not a wait;
    0.45 s for 14.7 MB is 246 ns for eight bytes, the cost of one uncached store to a PCIe device. So the
    plane's mapping is still uncached. The likeliest reason: 0.16.1 asked for a second, write-combining mapping
    of BAR 2's own `IODeviceMemory`, the object the core has mapped uncached since the bring-up, and a later
    mapping of that object keeps its memory type (not read in XNU's source; inferred). The path that was fast in
    the VM, `bootPipeMapForeign`, maps a memory descriptor of its own. **ArcXe 0.16.2 (built, packed, unpacked on
    the PC as `~/ArcXe-0.16.2`, not installed) maps the plane that way** and measures, so that the next boot
    says it outright: a MiB of the screen read and written back at pipe-ready (trace and `ArcXePipe`:
    `ScreenMiBReadMicroseconds`, `ScreenMiBWriteMicroseconds`), and a MiB of each of the first sixteen frames'
    surfaces read (`SourceMiBReadMicroseconds`). Whether Algrey's patch alone would also have been slow is
    then not known; the configuration stays on Shaneee's.
  - With the pointer a hardware cursor to IOGraphics, moving it no longer makes WindowServer present a frame
    (80 moves, no transaction): before, each move did.
  - **0.16.2 on the PC (07:12) measured it: a MiB of a frame's surface is read in 0.36 ms; a MiB of the screen
    is written in 24.5 ms and read in 2,068 ms** (the plane mapped write-combining through a descriptor of its
    own; a frame still 454 ms). Two things, both now understood:
    1. *There is no write-combining for a device's memory on this machine, with either patch.* Decoded from the
       configuration: XNU's `mtrr_update_action` sets entry 6 of the page attribute table to write-combining
       (its write-combining mappings are PAT+PCD, index 6). Both patches replace that with a constant: Algrey's
       writes `0x0007010600070106` (entry 6 "uncached minus", entries 1 and 5, which XNU never uses,
       write-combining); Shaneee's writes `0x0606060606060606`, write-back everywhere, so that the MTRRs decide,
       and for a BAR above 4 GiB they say uncached. (Why the VM was fast says nothing either: with a passed
       through device KVM may ignore the guest's page attributes for emulated memory altogether.)
    2. *XNU's `memcpy` is `rep movsb`, which on uncached memory moves a byte at a time*: a store of a byte about
       23 ns, a load about 2 us, each its own bus cycle. 14.7 MB of byte stores is the 0.45 s.
    **ArcXe 0.16.3 and ArcXeFB 0.4.1 (built, host-tested, unpacked on the PC as `~/ArcXe-0.16.3`, not
    installed):** the pipe writes the screen in 64-bit stores (`arcxe_screen_copy`, through a volatile lvalue;
    the compiled loop is plain `movq` pairs), the pointer's code reads and writes the screen as 32-bit words and
    never through `memcpy`, the watch for a pointer written over looks at one row of it a vertical blank instead
    of all of it (every pixel looked at is a 2 us load), and the speed test also writes its MiB in 64-bit stores
    (`ScreenMiBWordWriteMicroseconds`). Expected without write-combining: about an eighth of the time, 50 ms
    a frame. **And, with the owner's yes, the USB drive's configuration has a third Fix PAT patch**
    ("ArcXe | ... entry 6 write-combining"): Algrey's with one byte changed, `0x0001010600070106`, which is what
    XNU does on Intel; 25 and 26 are disabled (the file before: `config.plist.pre-arcxe-pat-20261129`). Not
    booted yet. If it works, `ScreenMiBWriteMicroseconds` itself drops to well under a millisecond.
  - **Booted with both (07:21): it works.** A MiB of the screen written in 216 us by `memcpy` and in 114 us by
    64-bit stores (24,484 us before), read in 64.9 ms (2,068 ms before); **a frame copied in 4.7 ms** (7.7 ms on
    average over the first 512, the longest 24.7 ms; 454 ms before), 512 frames in the first minute, the pointer
    drawn 1,341 times for 1,481 moves and written with 24,073 frame rows. So the write-combining entry was the
    whole of it: with it even `memcpy` is fast, and the 64-bit stores are for machines that keep a stock Fix PAT
    patch (not measured there: expected about 50 ms a frame). The patch, for an OpenCore `Kernel > Patch` entry
    (kernel, 24.0.0 to 25.99.99): Find `89C081E2 FFFF00FF 81CA0000 00000F30`, Mask `FFFFFFFF FFFFFFFF FFFF0000
    0000FFFF`, Replace `89C0B806 010700BA 06010100 0F309090`, with the two stock Fix PAT patches disabled. Only
    this one AMD machine has run it, for minutes. **The owner, looking at the screen: "Looks right"**, the
    pointer included (asked: the desktop, how it feels, the pointer).
  - **Published the same morning, on the owner's word:** the commits pushed, and release `v0.16.3`
    (pre-release) with `ArcXe-0.16.3-macos-x86_64.tar.gz`, sha256 `eae0c529...d2ca59`: the kexts that run on the
    PC (same checksums), packed on the development Mac with 0.16.0's Metal bundle, kept in `out/release/`.
    Release 0.16.0 is still there, with its faults (an installer that can leave the bundle unreadable, no
    pointer, the uncached copy); its description now begins with a note that 0.16.3 supersedes it and why. A Python cache file that had been in the first commit
    (it holds the path of the checkout that made it) is out of the tree and ignored; it is still in the
    history.
  - **What is left from this day:** the one stray interrupt of an engine the
    card does not have (once a boot, about login) is not explained. Nothing was soaked: minutes each time.
    Sleep is not handled. The pipe still copies with the CPU and depends on write-combining; the copy engine
    would not.
  - What `-[AXMBuffer newTiledTextureWithDescriptor:offset:bytesPerRow:]` is: SkyLight's `MetalTiledBacking`
    (its `IOAFResourceTest`), a probe at the compositor's start. Not the pointer, and answered nil as before.
  - The host tests under `ARCXE_ASAN=1` stop at `test_level4_failures` (`test_core.c:2475` reads a block the
    line before freed: the test's own, older than this). Not fixed here.
- "Let the driver light a display": it could not on that morning (since then: section 0c, DisplayPort only,
  not yet under the desktop). There was no mode setting (section 6); on this PC the picture is
  the firmware's and ArcXeFB adopts it. An untested thought for the AMFI argument: AMFIPass is said to let
  OpenCore Legacy Patcher's re-signed system bundles load with AMFI on; how it recognises them was not found.

## 0. 2026-11-28: the test machine is a virtual machine. Read this first

The owner moved the system disk and the A750 from the physical PC into a Proxmox VM with the card passed through
(VFIO), because of the boots that died (section 0b). **[TEST-VM.md](TEST-VM.md) is the environment: addresses, the
two VMs, how to stop, start, read the serial log and capture the screen, and what must not be changed.** Between
the last handoff and the migration the owner had unloaded and removed `ArcXe.kext` (11-18 14:12); the Metal bundle,
`/Library/ArcXe` and `~/arcxe` were left as they were.

**What was found and done on 2026-11-28 (this session; everything below was run, nothing is inferred):**

- **The card had no video-memory window under macOS in the VM, and that is fixed on the host.** The host's
  firmware gives BAR 2 its full 8 GiB (Resizable BAR on); macOS cannot place a BAR of 4 GiB or more (its PCI
  configurator took the upper half of the size mask for a 16-byte BAR at register `0x1c`; QEMU showed BAR 2 at
  `0x8200000000000000`). QEMU hides the Resizable BAR capability from a guest, so it is set on the host with the
  VMs stopped: `/root/a750-bar2.sh 8` (256 MiB, the physical PC's size). **Not persistent across a host reboot.**
  After it: BAR 0 `0x81000000`+16 MiB, BAR 2 `0x90000000`+256 MiB in the guest.
- **Everything below the desktop works in the VM, at the first attempt of each piece** (ArcXe 0.14.3, the build of 11-18,
  reinstalled; then 0.15.0):
  - levels 1 to 8 by hand, each ending where it should (`job-timer serving`): GuC 70.53.0 running 7 ms after the
    upload and writing the hwconfig table into guest memory through the host's IOMMU, both engines, video memory
    beyond BAR 2, the copy engine, clients, the card's MSI (every wait ended by its interrupt), workarounds, SLPC
    (600 to 2400 MHz), the job timer (523 ms);
  - `arcxe-client` 56 checks, `--anv` 72 (three at once 68 each), `arcxe-vk` 126 (200 frames: 2,122), 0 failed;
  - `tests/metal/run_metal.sh`: all passed (1000 and 20,000 frames, 20 processes in a row, five at once, 24
    killed in the middle, who gets a device); `tests/metal/run_parts.sh`: all passed (every part 2,614 checks,
    frameworks 39, layer 252 three ways, the lost device alone and beside a process that draws);
  - `tests/metal/run_pipe.sh` on 0.15.0: `off`, `agdc 10` and `pipe 60` all passed (155 checks; 300 transactions
    of 2560 x 1440 at 10.78 ms each);
  - host tests 101,602 checks, 0 failed, on both machines; WindowServer was process 208 throughout, no new
    crash or hang report from any of it.
  - What differs from the physical PC: the driver has 2,240 KiB of video memory in use at rest, not 35,008 (no
    firmware picture to keep 32 MiB for); "no pipe is running: the firmware did not light a display on this
    card"; submit-to-fence times are about twice as long (116 to 142 µs against 63 to 86), the interrupt's way
    through the hypervisor.
- **The display is not the card's any more, and the two kexts were changed for that.** In the VM no firmware
  lights the card. The boot console and the desktop are on QEMU's emulated VMware SVGA adapter (2560 x 1600, a
  plain 32-bit raster in that adapter's BAR 1 at `0x80000000`), which under Apple's `IONDRVFramebuffer` fails
  CoreDisplay's vendor test (section 5.0) exactly as the physical PC did before ArcXeFB.
  - **ArcXeFB 0.3.0, boot-arg `arcxefb=2`**: `ArcXeIntelFramebuffer`, still on the card's PCI device, adopts a
    console that lies wholly inside a memory range of *another* display adapter (plain C:
    `arcxefb_check_console_on`, 32 new host checks with the VM's own numbers). A second class,
    `ArcXeConsoleHolder`, takes that adapter's IOFramebuffer match category (score 29,000, above
    `IONDRVFramebuffer`'s 20,000) so that Apple's framebuffer does not drive the same memory, but only once
    `ArcXeIntelFramebuffer` has published that very console (it waits 10 s at most and declines otherwise). The
    registry then has what the physical PC had: one "Intel" framebuffer under the card, beside ArcXe, its AGDC
    object and its accelerator. `arcxefb=1` is unchanged. The framebuffer says what it adopted in five
    properties (`arcxe_bridge.h`).
  - **ArcXe 0.15.0**: the boot session's pipe takes its destination from those properties when the card's
    framebuffer says the console is another adapter's: no plane is checked, the range is believed only if it is
    the console's mode and lies inside a memory range of a display adapter other than the card, and it is mapped
    write-combined (`bootPipeMapForeign`). With no pipe of the card's running, the mode the AGDC object answers
    with in a run by hand is the boot console's.
- **With the owner's yes (asked and given in this session), two things were changed outside the driver:**
  `arcxefb=2 gfxrst=4` were appended to OpenCore's boot arguments (edited on the host with the VM stopped, one
  line; before: `/root/pve-mac-setup-backup/config.plist.pre-arcxefb-20261128`, after: `config.plist.arcxefb-20261128`),
  and VM 101 got a Proxmox hook script that sets BAR 2 to 256 MiB before each start
  (`local:snippets/a750-bar2-hook.sh`; it needed the `snippets` content type on the `local` storage; tried from
  the 8 GiB state: it resized and the VM started; `qm set 101 --delete hookscript` removes it).
- **ArcXeFB 0.3.0 ran at its first boot** (09:18): `fb: the boot console is on another display adapter (15ad:0405
  S08): 2560x1600 rowBytes 10240 at 0x80000000 ... adopted`, `fb: holder: S08 ... is held`; in the registry
  `ArcXeIntelFramebuffer` under `GFX0` and only `ArcXeConsoleHolder` under `S08`; power state 2, `AppleDisplay` 3 of
  3, the first vblank; the login window in the host's screen capture
  (`out/readings/vm-2026-11-28/screen-0920-arcxefb-software.png`); WindowServer's `(IOPresentment) Error: Unable
  to acquire map`, `Software compositor activated`, `BootSet=S`. **One cost: at a boot WindowServer now waits 60 s
  before it opens the display** (`GPUWranglerWaitForPublish: timed out`): the GPU wrangler has a record for the
  emulated adapter, which it publishes only once a framebuffer, an accelerator or an AGDP client appears under
  it, and the holder is none of those (read in the wrangler: the three callers of its "arm" function). The login
  window is there about 75 s after the start instead of 15. A WindowServer started later in the same boot does not
  wait.
- **The lifecycle rehearsal passes on it** (`tests/metal/run_lifecycle.sh`, all nine scenarios: the AGDC object
  early on `ArcXeIntelFramebuffer`, `== pipe: the console is on another display adapter (S08) at 0x80000000: mapped
  there`, withdrawals in 45 to 70 ms). Its two failures in the first run were the script's (it expected the PC's
  2560 x 1440 and two log lines); it now takes the mode from what the kernel said.
- **The boot pipe, first attempt (09:30): the PC's death, reproduced, and this time explained.** `level=8 auto=1
  boot-settle-ms=2000` and the three marks. Service at 11.7 s, AGDC object early at 11.8 s, serving at 17.7 s, pipe
  ready; WindowServer (208) took the grant at 74.16 s and was gone 1.43 s later, everything withdrawn, the next
  WindowServer on software. On the PC the same happened at 37.43 s + 0.93 s and the machine died before it could
  say why. Here there is a crash report (`out/readings/vm-2026-11-28/WindowServer-2026-11-28-093115.ips`):
  **`Assertion failed: (Failed to create MetalDevice (non-null)), function Display`**, in
  `CoreDisplay::Display::Display` under `CoreDisplay_CreateDisplayForCGXDisplayDevice`: the assertion section 9
  had read ("a display with a display pipe whose accelerator gives no Metal device"). Why there was no device
  *(read in Metal and CoreDisplay of 26.6.1, then run)*: `CoreDisplay::CreateMetalDevice` asks
  `MTLCopyDeviceForRegistryID(the accelerator's registry ID)`, and Metal does not look that up among its devices
  by `registryID`: it takes its own object for the service (`acceleratorServicesByRegistryID`), that object's
  `weakDevice`, and returns `[device _deviceWrapper]`. `_MTLDevice` answers nil there; Apple's own driver class
  (`MTLIOAccelDevice`) answers the wrapper it was given, or itself. The driver inherited the nil.
  `tools/arcxe-regid.m` asks the same outside WindowServer: before the fix `MTLCopyDeviceForRegistryID: nil` for a
  device Metal lists with that very ID.
- **Fixed in the Metal bundle** (`metal/driver/AXMDevice.m`: `_deviceWrapper` and `_setDeviceWrapper:` as
  `MTLIOAccelDevice` has them; bundle `out/metal-vm`, `libarcxe_metal.dylib` sha256 `31fe6c13088d8851`, Mesa and
  the translator unchanged; installed 09:35). `arcxe-regid`: "the same object", 0 not found; `run_metal.sh` all
  passed.
- **The boot pipe, second attempt (09:38): WindowServer composited the login window on the A750 and the frames
  reached the screen.** The same config and marks. WindowServer (208) took the grant at 75.0 s; `Metal compositor
  activated`, `BootSet=M`; it stayed the same process until it was killed on purpose 158 s later. In that time the
  pipe's client (WindowServer's, one open at a time) made **6,821 transactions: 6,813 completed, 27,906,048,000
  pixels (6,813 x 2560 x 1600 exactly), 6,820 messages, 7 failed, 1 dropped; 43 frames a second**; the session
  counted 4 connections and 136,292 calls, 94 failed (the last an expired wait). The host's screen captures show
  the login window with the clock advancing 9:40, 9:41, 9:42, drawn as the Metal compositor draws it (the clock's
  translucent numerals; the software compositor's are flat and dark: `screen-0940-metal-pipe.png`,
  `screen-0942-metal-pipe.png` against `screen-0920-arcxefb-software.png`). No crash, hang or panic report.
  The driver said twice that it was asked for something it has not: `-[AXMBuffer
  newTiledTextureWithDescriptor:offset:bytesPerRow:]` and `-[AXMBuffer setResponsibleProcess:]` (answered nil).
- **The forced end** (the acceptance criterion): `kill -9` of that WindowServer: the session over and the AGDC
  object, the mapping and the accelerator withdrawn within 32 ms of each other; the next WindowServer (602):
  `Unable to acquire map`, `Software compositor activated`, `BootSet=S`, the login window back in the software
  compositor's drawing (`screen-0943-after-kill-software.png`), no report.
- **What this is and is not.** It is the first time WindowServer's own compositor drew on the card and the result
  was on the screen, with the display pipe carrying every frame, on the login window, for two and a half minutes.
  It is not a desktop anyone has used: nobody logged in (that takes the owner at the console, or automatic login,
  which is the owner's setting), no window was moved, no video played, nothing ran for hours, sleep and a second
  display were not tried, and the screen is the VM's emulated one: the card's own outputs are dark (mode setting).
  The seven failed transactions, the dropped one and the two absent methods are not looked into yet. The pipe's
  counts are written to the registry only when a client closes or the session ends, so they were read after the
  kill, not while it ran.
- **macOS panicked at the end of its own shutdown in 2 of the first 5 stops today (4 of 8 by 10:28)** (09:04 `shutdown -r`, 09:25 `shutdown
  -h`): after every volume was unmounted and after `PMRD: PowerOff total`, "NMIPI for unresponsive processor: TLB
  flush timeout" in launchd's thread, the same call chain both times, in the boot collection. Both with ArcXe
  loaded and the card brought up; so were two stops that went well (09:17, 09:38), and the one without ArcXe
  (08:50) went well too. Not explained. With the owner's `debug=0x14E` the guest then waits for a debugger for
  good; since its disks are unmounted by then it is powered off from the host. **`tools/vm-restart.sh` does all of
  it** (in-guest shutdown, wait, the serial log looked at before anything is forced, start, wait for SSH).
- **Then (09:50) ArcXe 0.15.1, and the same boot a second time, left running for a login.** 0.15.1 only adds to
  the report: a read of `sysctl debug.arcxe_agdc` writes `ArcXePipe` and `ArcXeBootSession` anew (so the counts can
  be read while a session runs), and `ArcXePipe` says why transactions failed (`Failed<Reason>`, one count for each
  reason of `arcxe_pipe.h`, kept beside the state a client is handed, which is unchanged), with `QueuedNow`,
  `LastEndedAs` and `ReportedAtMs`. Host tests 101,628 checks, 0 failed, on both machines; the VM's build
  `8d567b16384c7b8d...`, UUID `FAD8D21B-9869-314F-BCA6-212C3A083932`, backup `/Library/ArcXe/backup/20261128-095042`.
  The boot with the marks at 09:51: grant at 74.3 s, `Metal compositor activated`, `BootSet=M` again; 20 s later
  585 transactions begun, 578 completed, `Marked` 1198, and **`FailedUnknownSet` 7: the seven that failed are
  transactions that set something this pipe has not (a table, a matrix, a scaler), all at the session's start**,
  as in the boot before; the screen capture shows the Metal compositor's login window
  (`screen-0953-metal-login-ready.png`).
- **The first login on it (10:01), and what ended it two minutes later.** The console's keyboard did not work
  (the VM's only keyboard was QEMU's PS/2 one, for which macOS has no driver): an emulated USB keyboard was
  hot-plugged into the running VM (`device_add usb-kbd,id=kbd0,bus=ehci.0,port=2` in the QEMU monitor; it is gone
  when the VM stops and is added again after each start, until the owner wants it in the VM's definition). The
  owner typed the password and logged in. **The same WindowServer (208) carried the login and the desktop**: Dock,
  Finder, SystemUIServer and ControlCenter started, the menu bar, widgets, Dock and windows are in the host's
  capture (`screen-1001-desktop-metal.png`) as the Metal compositor draws them; by then 20,339 transactions,
  20,329 completed, `FailedUnknownSet` 10 (three more at the login), none dropped, 44,717 marks; the driver had
  175 MiB of system memory and 181 MiB of video memory in use and `arcxe-client` passed its 56 checks beside it.
  An idle desktop sends no transactions (the count stood still for 20 s and moved with the clock's minute). Core
  Animation logged `nil linear texture from buffer` three times (a texture on a buffer with a row length the
  driver refuses; not fatal). Then this session opened TextEdit, System Settings and Mission Control in the
  owner's session over SSH, and half a second after Mission Control **WindowServer aborted** (10:03:33; the login
  session ended with it; the next WindowServer, 1857, was on the software compositor as it should be):
  `abort_with_payload` from `CA::OGL::MetalContext::get_compute_pipeline` under `update_backdrop_luma`, "Metal
  failed to build compute pipeline, function=compute_average_luma, (null)"
  (`WindowServer-2026-11-28-100350.ips`). *(read, then run)* Core Animation builds each of its kernels with
  `-newComputePipelineStateWithDescriptor:error:`, which is not in the SDK's headers; `_MTLDevice` has the method
  and answers nil with no error; the driver had only the public forms. `tools/arcxe-kernel.m` makes that call on
  every kernel of a library: before the fix nil for all 24 of QuartzCore's.
- **Fixed in the Metal bundle** (`metal/driver/AXMLibrary.m`: that method and its completion-handler form;
  `libarcxe_metal.dylib` `1481b9bd1b978342`, installed 10:08). `arcxe-kernel` now: `compute_average_luma` and nine
  more build; **14 of the 24 do not**: thirteen `tile_*` kernels ("the shader's module declares an argument the
  translator's reflection does not name (set 0, binding 200)") and `variable_blur_copy_base_mip_compute` (not
  translated: an imageblock coordinate that is not linear in the thread position). If Core Animation asks for one
  of those on this device, WindowServer ends the same way; whether it does on a device that is not Apple's is not
  known. `tests/metal/run_metal.sh` with the new bundle: every check of the driver passed; the script counted one
  new report as a failure, a `.diag` of `com.apple.StreamingUnzipService.privileged`, which is not the driver's.
  `tools/arcxe-regid.m --inherited` lists the 106 creation methods `_MTLDevice` has and the driver's class does
  not replace: the place to look before the next one is met in WindowServer.
- **A hazard found by reading, not met (fixed in 0.15.2, below):** until 0.15.1 `ArcXe::bringUp()` began with
  `bootWithdraw("a bring-up begins")`, before it looked whether clients had the device open. So `sudo sysctl
  debug.arcxe_run=1`, and with it `tools/arcxe-bringup.sh` and every `tests/metal/run_*.sh`, would have taken the
  pipe and the accelerator from a live session's WindowServer and then been refused. (The scripts are still not
  for a live session: several publish and withdraw the service themselves.)
- **Then the same boot once more (10:11) with the fixed bundle**, for a second login: grant at 74.4 s,
  `Metal compositor activated`, `BootSet=M` (WindowServer 211), the keyboard hot-plugged again. The shutdown before
  it panicked (the third of seven stops today; `tools/vm-restart.sh` powered the VM off after seeing the volumes
  unmounted). 
- **The second login (10:14): the desktop held.** The owner logged in again; WindowServer 211, the one that took
  the grant, carried it. Watched for three and a half minutes without touching the session: the same process
  throughout, 2,637 transactions completed by 10:16:28, `FailedUnknownSet` 11 (seven at the start, four at the
  login), none dropped, no wait given up, no new crash, hang or panic report, WindowServer at under 1% of a CPU
  when nothing moves (`screen-1014-desktop-metal-2.png`). Core Animation's `nil linear texture from buffer` lines
  (about 70) are the driver's deliberate answer to `newLinearTextureWithDescriptor:offset:bytesPerRow:bytesPerImage:`
  (`AXMResources.m`: Core Animation then fills a texture of its own, which is cheaper here), not a fault; its
  `timed out fence` (7) and one `synchronize timed out` came during the login, with the machine's load average
  over 100, and were not looked into. In the capture the Finder window's list is grey placeholder rows; whether
  that is Finder still loading or something not drawn is not known.
- **The owner then used it and said: "It works well"** (their words, 10:18; what they did in it was not asked and
  is not known to this record, Mission Control included). At 10:18:21: still WindowServer 211, six and a half
  minutes old; 3,117 transactions begun, 3,106 completed (12,722,176,000 pixels), `FailedUnknownSet` 11, none
  dropped, no wait given up, 7,388 marks; no new crash, hang or panic report; TextEdit had been opened and the
  windows closed (`screen-1018-desktop-metal-after-use.png`). Core Animation's errors since the login: the
  deliberate `nil linear texture` lines, two `failed to send rlfg reply: 10000003` and one `synchronize timed out`
  (not looked into).
- **That session lasted until it was stopped on purpose at 10:27**: WindowServer 211 fifteen and a half minutes
  old, 3,128 transactions begun, 3,117 completed, 11 failed (`FailedUnknownSet`), none dropped, no report.
- **The two known ways to end such a session, taken up next (ArcXe 0.15.2, the Metal bundle of 10:27):**
  - **A refused bring-up now changes nothing** (`ArcXe::bringUp`): whether a process has the device open is asked
    first, before the boot session, the service and the pipe are withdrawn and before the config is read; the
    refusal says so in the trace (`== off (1 client(s) have the device open: no bring-up while they do; nothing
    was withdrawn)`) and is counted (`ArcXeBringUpRefused`). New scenario `bringup` in
    `tests/metal/run_lifecycle.sh`: with the session's holder alive, a bring-up is refused, both objects stay, the
    pipe stays ready and mapped, the session stays the holder's; its end then withdraws everything and a
    bring-up is taken again.
  - **The fourteen kernels that do not build cannot be asked for** *(read in QuartzCore 26.6.1, then run)*. Core
    Animation's feature bits are the device's answers to `supportsFamily:` for Apple1, 2, 3, 4, 5, 7 and 9 and to
    a few yes-or-no properties. Every use of a tile kernel (`get_tile_pipeline`: `tile_downsample_surface`,
    `tile_simd_blur_surface`, the tile branch of `calculate_average_luma`, their part of `warmup_shaders`) is
    behind `-supportsTileShaders`; the imageblock form of the variable blur, which asks for
    `variable_blur_copy_base_mip_compute`, is behind Apple4, and without it Core Animation takes its render-pass
    form. The device says no to both; `supportsTileShaders` is now answered NO outright in `AXMDevice.m` instead
    of being left to what Metal's base class makes of the families. `tools/arcxe-kernel.m` knows the two gates and
    fails only for a kernel that does not build and can be asked for: **24 kernels, 0 failed, 14 that do not build
    and cannot be asked for**; the ten others build by Core Animation's own call.
  - On the card after a restart (the owner's yes; it ended their session): ArcXe 0.15.2 UUID
    `051DB5EC-842E-36FD-8ECB-0B2E791E243F` (the VM's build `8fd106eea0f6e995...`, backup
    `/Library/ArcXe/backup/20261128-102722`), `libarcxe_metal.dylib` `23b8ee7640f28a5e`. `run_lifecycle.sh`: 77
    passed, 0 failed (all ten scenarios); `run_metal.sh`: all passed; `run_pipe.sh pipe 60`: 155 checks, 0 failed;
    `arcxe-regid`: 0 not found; host tests 101,628 checks, 0 failed, on both machines; WindowServer (211 of the
    new boot, software compositor) the same process throughout, no new report but the shutdown's.
- **The soak (10:47 to 11:40): 57 minutes, no fault.** The same boot with the marks; the owner logged in at once
  and stayed. `tools/arcxe-soak.sh` on the guest wrote a line a minute (it only reads): the same WindowServer
  (211) throughout, 399 MiB from the tenth minute on and 0% of a CPU when nothing moves, 1,643 transactions begun,
  1,633 completed, `FailedUnknownSet` 10, none dropped, no wait given up, no crash, hang or panic report. It was
  stopped by hand for the next step, not by anything going wrong (`out/readings/vm-2026-11-28/soak-1047.log`).
- **ArcXe 0.16.0: `desktop=1`, the session at every boot** (the setting stays in the config; the three marks give
  the same to one boot). With it a brake (`arcxe_guard.h`, 27 host checks): a WindowServer that leaves within
  20 s of taking the device counts as an early end in `/Library/ArcXe/desktop-guard`, any other end puts the count
  back to 0, and after two in a row no session is offered until the file is removed (`install.sh` does). And
  `package/install.sh --desktop`: both kexts, the firmware, the Metal bundle, `level=8 auto=1 desktop=1
  boot-settle-ms=2000` in the config, and a line that says which boot arguments are missing; `build/make_release.sh`
  packs the built pieces with the scripts. **Run (the owner's yes; two restarts):** installed with `--desktop`
  at 11:40; the 11:41 boot: `== desktop: a session for this boot's WindowServer (desktop=1; 0 early end(s) before
  it)`, `Metal compositor activated`, `BootSet=M`, the config unchanged; at its shutdown `== desktop: the
  session's WindowServer left 48.318 s after it took the device (early ends in a row: 0 -> 0)`; the 11:49 boot:
  the same again from the same file. Host tests 101,655 checks, 0 failed, on both machines. The release archive
  (`out/release/ArcXe-0.16.0-macos-x86_64.tar.gz`, 14 MB) was unpacked into an empty folder on the VM and its
  `install.sh --desktop --dry` passed there. Not run: the brake tripping on the card (it is tested on the model
  only), and `package/uninstall.sh`, which has still never run anywhere.
- **Some boots of this VM take four minutes longer, and it is not the driver's**: the kernel logs `busy
  timeout[0], (240s): 'C000'` (an ACPI processor node of the VM that stays busy), WindowServer's `IOKitWaitQuiet`
  runs into it, and only then come the wrangler's 60 s and the display. It was there in two of the four boots
  before ArcXeFB was installed (one of them before any kext of this project's), in none of the five boots from
  09:18 to 10:11, and in all four since 10:29. With it the login window is there 309 s after the start, without
  it 74 s. What decides it is not known.
- **For publication (2026-11-28):** the README became a short one for somebody who wants to install the driver,
  and what it was is `docs/DEVELOPMENT.md`; the addresses, names and the old PC's password that these documents
  held are gone from them (the real ones are in `docs/LOCAL.md` and `tools/vm.local` on the development Mac,
  both untracked); `out/` (builds, records, captures, crash reports) is not in the repository.
- **Published (2026-11-28, the owner's request and choices): https://github.com/ctytech/arcxe**, public, branch
  `main`, first commit `99dea27` (authored with the owner's GitHub noreply address), and the pre-release
  `v0.16.0` with `ArcXe-0.16.0-macos-x86_64.tar.gz` (sha256 `40dc0b43d746e3a8...`). A fresh clone runs the host
  tests (101,655 checks, 0 failed) and builds both kexts; the downloaded archive is the built one byte for byte.
  The development Mac's checkout is that repository's working tree (`origin`); `out/`, `docs/LOCAL.md` and
  `tools/vm.local` are untracked. GitHub did not recognise the licence file as MIT (it has a second copyright
  line); the text is MIT's.
- **State of the VM when this was written (12:00)**: up since 11:49 in a `desktop=1` session, WindowServer 211 on
  the Metal compositor, the owner logged in. Loaded: ArcXe **0.16.0** (the VM's build `14de8a4119e3ab24...`,
  backup `/Library/ArcXe/backup/20261128-114026`) and ArcXeFB **0.3.0**; Metal bundle `out/metal-vm`
  (`libarcxe_metal.dylib` `23b8ee7640f28a5e`). `/Library/ArcXe/config`: `level=8 auto=1 desktop=1
  boot-settle-ms=2000`: **every boot now offers WindowServer the device**; `desktop=0`, or `install.sh` without
  `--desktop` and `level=8 auto=0`, goes back to a driver that waits. The USB keyboard is hot-plugged (gone at
  the next stop; TEST-VM.md has the line). Nothing of this session's runs in the background.

**Next (section 6.G):** a look at the creation methods Metal's base class still answers in the driver's place
(`arcxe-regid --inherited`: 106, two of which have already ended a WindowServer), before the next one is met;
hours of real use with its reports read; what `FailedUnknownSet` sets; a session that is there at
every boot instead of by a mark for one (the owner's decision); the 60 s the wrangler costs at boot; the shutdown
panic; and then, separately, what the copying pipe costs and the card's own outputs.

## 0b. The physical PC (2026-11-18, about 10:15 AEDT): the record up to the migration

- **Between 09:08 and 09:47 the PC was booted 19 times for the boot pipe (section 5.8). Not one boot that ran
  ArcXe's bring-up survived (7 of 7), and 7 of the 12 boots on which ArcXe stayed off (boot guard) did not
  survive either.** Before ArcXeFB was installed (11-17 19:17 to 11-18 08:33) 2 of 12 boots did not survive; since
  it was installed (08:34) 20 of 30. The earlier conclusion "the PC's own instability" no longer fits by itself:
  the deaths follow ArcXeFB (or the boot arguments `arcxefb=1 gfxrst=4` added with it).
- **One boot got further than ever (09:26):** the AGDC object was made early on `ArcXeIntelFramebuffer`, the
  bring-up reached `serving`, the boot display pipe was `ready`, WindowServer (pid 208) took the grant at 37.43 s
  of uptime and was gone 0.93 s later; everything was withdrawn cleanly, then the machine died. Nothing says why
  WindowServer went: the unified log on disk ends at 09:26:58 (about 25 s of uptime), there is no crash report.
- **A defect found in ArcXeFB 0.2.0:** it registers no power driver, so its framebuffer sits in power state 0 for
  the whole boot (`IOPowerManagement = {CurrentPowerState=0, CapabilityFlags=0}`; its `AppleDisplay` 0 of 3),
  where Apple's `IONDRVFramebuffer` on the same card went 0 -> 2 within 0.6–3.6 s of every settle in the trace.
  Apple's driver registers three states in `enableController` (`initForPM`: `registerPowerDriver`,
  `temporaryPowerClampOn`, `changePowerStateTo(doze)`); the reference project's GOP framebuffer registers two.
  **Not proven to cause the deaths**; it is the clearest difference from both. Fixed in **ArcXeFB 0.2.1**.
- **ArcXe 0.14.1 adds diagnostics only** (section 4c): a boot heartbeat in the trace (config
  `boot-heartbeat-s=<s>`, root port only), the card's and its ports' configuration space when the card reads all
  ones, and, when the session's WindowServer has gone, what it had done with the device and whether the card was
  still on the bus.
- Both are **built, host tests pass (101,570 checks, 0 failed, here and on the PC), the PC's dry run passed**
  (`install.sh --with-fb --no-firmware --dry`: the collection holds both). The PC's own build, the one to
  install, is in `~/arcxe/out/kexts`: ArcXe sha256 `722e7e8a18d0e763...`, ArcXeFB `82164ea9d3507893...`.
  **Not installed**: that and every reboot wait for the owner's yes. The plan is section 6.E.
- **Installed at 10:17 (the owner's yes, step 6.E.1), loaded and verified** (`kmutil showloaded`): ArcXe 0.14.1
  UUID `94549224-BD57-3055-B9D5-DCB3D273E63D`, ArcXeFB 0.2.1 UUID `6B5D49AE-6A5B-3CF7-955B-D65C33BC6805`; config
  `level=8 auto=0 boot-heartbeat-s=120`; backup `/Library/ArcXe/backup/20261118-101704`. What followed:
  - The 09:47 boot (ArcXe off, ArcXeFB 0.2.0, idle desktop) ended at 10:18:02, a minute after the install, with no
    shutdown in its log (`last`: "crash"); whether the owner restarted it after allowing the extensions is to be
    asked. The 10:18 boot (0.14.1) was alive at 33 s when this session rebooted it (10:19:11, the approved reboot).
  - **The next two boots died, and in both the heartbeat's first line (20.4 s, 20.6 s) shows the root port PEG0's
    Device Status `0004`: Fatal Error Detected**, a PCIe fatal error on the processor's link to the card within the
    first 20 s, with ArcXe idle; each died within 5 s of it. The boot after (10:21:54, now up) shows `0000`, as did
    the 10:18 one. No new panic report. The root port does not expose AER here, so the error's kind is not read.
  - ArcXeFB 0.2.1's power driver works as designed in part: `power driver registered`, IOFramebuffer asked state 2
    (the clamp) and then 1 (doze) at once; it stays at doze (`CurrentPowerState` 1, `ChildrenPowerState` 0), and
    its `AppleDisplay` child is at 0 while it wants 3 (`DesiredPowerState` 3). So the display does not get power
    from it; the states' output power character (0 in all three) is the first suspect. Whether the desktop still
    updates in doze is for the owner to say.
- **The comparison (step 6.E.4, the owner's yes; 10:26–10:33): ArcXeFB removed, Apple's `IONDRVFramebuffer` back
  (`.Display_boot` on GFX0), ArcXe 0.14.1 idle, five reboots over SSH.** All five were alive when recorded; **one
  of them (10:28:47) had the same root-port Device Status `0004` (fatal error) at its first heartbeat (14.5 s) and
  was still alive at 44.6 s**, when the series rebooted it cleanly. A defect in the series script (it misread
  `kern.boottime`) recorded and rebooted each boot at about 35–45 s of uptime instead of after 130 s; only the last
  ran its full two minutes (all `0000`, up now). So:
  - **The fatal PCIe error on the processor's link to the card early in boot is the machine's**: it happens with
    Apple's framebuffer too, before WindowServer and with ArcXe reading only the root port.
  - With ArcXeFB both boots that had it died within 5 s of 20 s; with Apple's framebuffer the one that had it
    lived at least 30 s more. Small numbers, but it fits "the error is the machine's, not surviving it is
    ArcXeFB's".
  - Not known: what the card looks like after the error (reset, BARs lost, or gone). ArcXe 0.14.2 dumps it.
- **Built, dry-run on the PC, not installed:** ArcXe **0.14.2** (the heartbeat takes one PCI snapshot of the card and
  every port above it, and a full `link:` line, the first time the root port's Device Status shows an error;
  configuration space only) and ArcXeFB **0.2.2** (its "on" state gives `kIOPMPowerOn` to its power children, as
  the display below it needs; Apple's driver's "on" does). PC build: ArcXe `7e8333ebcc4c169c...`, ArcXeFB
  `5c019bb1d3a04be9...`; host tests 101,570 / 0 failed on both machines.
- **Installed at 10:36 (the owner's yes): ArcXe 0.14.2 (UUID `DCFB16EC-BFAA-320E-83DC-CE9A4FD9C158`) with ArcXeFB
  0.2.2 (`A902FC8C-756C-3238-9761-14FAF2AE86E9`)**, config unchanged; backup `/Library/ArcXe/backup/20261118-103629`.
  The series' first reboot (10:37:02) never came back by itself; the owner reset it at about 10:46. The trace:
  - **10:37 boot: the root port showed the fatal error at 20.6 s and the card was gone from the bus**: GFX0, the
    card's own downstream port (`pci-bridge`) and its upstream port (`PEGP`) all read `ffff` (each line of the
    snapshot took about 0.63 s: config reads timing out), while PEG0's link status still said up at 8 GT/s x16
    (`d103`). Last trace line at 23.0 s; the machine then stayed frozen (no reset by itself) for 9 minutes.
  - **10:46 boot (after the reset): the same at 16.1 s, but the card's upstream switch port answered**
    (`8086:4fa0`, link up `1103`), only the port below it and the GPU were gone. Last line at 17.7 s; this one
    reset itself.
  - 10:46:5x boot: no error, up. **0.2.2's power fix works here**: `ArcXeIntelFramebuffer` at power state 2 with
    `kIOPMDeviceUsable`, `ChildrenPowerState` 2, its `AppleDisplay` at 3 of 3, as with Apple's framebuffer.
  - **Conclusion:** early in some boots (about one in three in the last half hour, before ArcXe does anything and
    with either framebuffer) the GPU drops off the bus **behind the card's own PCIe switch**, sometimes the whole
    card. That is the card or its power, slot, riser or firmware settings, not something this driver can cause:
    ArcXe reads only the root port then, and the 10:28 boot showed the same error on Apple's framebuffer. With
    ArcXeFB on the display the machine dies when it happens; with Apple's framebuffer the one such boot lived
    on. No further boot experiments are useful until the hardware side is looked at.
- **Built, dry-run on the PC, not installed: ArcXeFB 0.2.3**, hardened for a card that drops out (each point read
  in Apple's IOGraphics / IOPCIFamily source): `start()` declines when the card does not answer (vendor not Intel,
  or the command register reads all ones), and Apple's framebuffer then takes the display; memory decoding is set
  only by a 16-bit write of an answered command register (Apple's `setMemoryEnable` is a 32-bit read-modify-write
  with no all-ones guard: on a gone card it writes `0xFFFFFFFF` over command and status); a vblank is delivered
  only when IOFramebuffer has the interrupt enabled, at least 250 ms after the registration (`IOFramebuffer::open`
  registers the handler before it makes the two event sources `handleVBL` dereferences without a check when
  throttled, the default: a vblank in that window would have been a NULL dereference), with `haveVBLService` and
  `pagingState` set and the framebuffer in its "on" power state. The interrupt still starts enabled, as
  IOFramebuffer's throttle (one vblank, disabled, re-enabled 5 s later) expects. PC build: ArcXeFB
  `209a6b240b892fa7...` (ArcXe unchanged, 0.14.2 `7e8333ebcc4c169c...`). Not run on the card.
- **Installed at 10:58 (the owner's yes): ArcXeFB 0.2.3 (UUID `137E4249-0129-311D-BC4B-D9088AA8483F`) with ArcXe
  0.14.2**; rebooted at 10:59:06. **Four boots in a row then died with the whole card gone by 18.8–19.2 s** (GFX0,
  `pci-bridge` and `PEGP` all `ffff`, root port `devsta 0004`); the fifth (11:03) came up clean and is up:
  ArcXeFB 0.2.3 loaded, power state 2 usable, `AppleDisplay` 3 of 3, `BootSet=S`, no PCIe error in the whole
  heartbeat. Whether 0.2.3 declined the card in the four (it would if the card was already gone at its start)
  is not known: its log is in the unified log, which a dead boot loses.
- **Tally of the root port's fatal error since 10:17**, by framebuffer: ArcXeFB 8 of 12 boots (all 8 died),
  Apple's 1 of 5 (it lived). The rate with ArcXeFB is higher, though the card is gone before or around
  ArcXeFB's start and the boots were not interleaved; not settled.
- **A caution about 0.14.2's own diagnostic:** every one of its six error boots died within a second of its PCI
  snapshot, which reads dozens of registers of a card that is gone (each line about 0.63 s of completion
  timeouts). 0.14.1's error boots with ArcXeFB died too, without such reads, so the snapshot is not needed for
  a death, but it may hasten one, and it now tells nothing new (the card reads all ones). The next build should
  read nothing of the card once the root port reports an error.
- **Built, dry-run on the PC, not installed: the diagnostic pair, ArcXe 0.14.3 and ArcXeFB 0.2.4** (PC build: ArcXe
  `c50a77083d7b7946...`, ArcXeFB `5c0398671ee7db76...`; host tests 101,570 / 0 failed on both machines; nothing of it
  has run on the card). To find out exactly what fails (section 6.F):
  - **ArcXe reads nothing of the card once the root port reports an error**: the heartbeat says so once
    (`heartbeat: the root port reports a PCIe error (Device Status ...): nothing of the card is read`), and the
    `link:` lines (the card not usable, WindowServer gone) leave the card out then.
  - **`boot-aer=1|2`** (config, default 0): at boot, one trace line per device from the root port down to the card
    with its AER status, decoded (`aer PEGP 8086:4fa0: uncorrectable ... [surprise-down,...] severity ... |
    correctable ... [receiver,bad-TLP,...] | first .. header ... | devsta .. lnksta ..`). Those registers are
    sticky across a warm reset, so the boot after one that died (and reset by itself or by the reset button)
    shows what went wrong on the link before it; `2` clears them after reading, so each boot shows only what is
    new. Skipped when the root port reports an error in that boot; stops at a device that does not answer.
  - **ArcXeFB writes each step into the same trace, forced to disk** (`  fb: ...`): its start with the one read of
    the card's vendor ID (`the card answers: 8086:56a1 command ....`, or that it declined), the adoption, the
    publish, `enableController` (WindowServer's open), power changes, the first vblank delivered, stop. At its
    start /Library may not be mounted yet; lines wait in memory (32) and are retried every 250 ms for 30 s. So
    a boot that dies now says whether the card was there when ArcXeFB started and how far it got.
  - Config for it: `level=8 auto=0 boot-heartbeat-s=120 boot-aer=2`.
- **Installed at 11:17 (the owner's yes): ArcXe 0.14.3 (UUID `3CD9092F-24C0-3767-9CC5-BA91A9E61274`) and ArcXeFB
  0.2.4 (`AC9279E2-12BD-348E-8243-47C98EBE004D`), config `level=8 auto=0 boot-heartbeat-s=120 boot-aer=2`; backup
  `/Library/ArcXe/backup/20261118-111659`. Rebooted at 11:17 (the shutdown itself stalled about two minutes).
  **Result, decisive for ArcXeFB:**
  - Boots 1 and 2 died. In both, **the card was already gone when ArcXeFB started** (19.0 s, 19.2 s: `fb: the card
    does not answer (vendor ffff) - leaving the firmware framebuffer`), so ArcXeFB made one configuration read
    and declined, and Apple's framebuffer had the display; the root port showed the fatal error; ArcXe read
    nothing of the card. **The boots died anyway.** So ArcXeFB neither causes the dropout (it had not touched the
    card) nor is what kills a boot after one.
  - In those boots ArcXeFB started about 4.5 s later than in a good boot (19 s against 14.5 s), as if the PCI
    configuration before it had waited on the missing card: the card was likely gone from the start of macOS's
    PCI configuration, or before (firmware, OpenCore).
  - Boot 3 (11:20:22) is up: `fb: the card answers: 8086:56a1 command 0007` at 14.5 s, published, power state 2,
    first vblank delivered at 16.8 s. AER: the root port PEG0 has none; the card's upstream port PEGP (8086:4fa0)
    and downstream port (8086:4fa4) show **no uncorrectable error** and only `advisory-non-fatal` among the
    correctable ones (no receiver, bad-TLP or replay errors, which signal trouble would leave), now cleared; the
    GPU (GFX0) has no AER, Device Status `0008` (an unsupported request in this boot, also seen in old runs).
    Surprise-down would be logged by the root port, which has no AER here, so the kind of drop is not read; but
    the card's side saw no link errors since its last power-up.
  - The tally since 10:17: the card gone in 10 of 15 boots with ArcXeFB installed and 1 of 5 without; all 10 died
    (2 of them with Apple's framebuffer on the display because ArcXeFB declined); the 1 without lived.

## 1. The goal and the current truth

The goal is a fully usable Intel DG2 driver for an OpenCore macOS 26 machine with an Intel Arc A750, ending in
WindowServer desktop graphics acceleration. The kernel, Vulkan and Metal foundations exist.

**As of 2026-11-28 (section 0): WindowServer has composited on the card, and the display pipe has carried its
frames to the screen** — once, in the test VM, on the login window, for 158 s (6,813 frames), by the one-shot boot
session, with the screen being the VM's emulated adapter. That is the first frame of the goal, not the goal: no
login, no use, no persistence across boots, no picture on the card's own outputs.

What follows in this section is the state of 2026-11-18 on the physical PC, kept as the record of how it got
there. **Desktop acceleration did not work then**, and that session found why the display pipe could not work on
that machine as it was:

- **CoreDisplay's vendor test (new, read; section 5.0).** CoreDisplay uses IOPresentment, and so IOSurface display
  surfaces, display pipes and the Metal compositor for the display, only if the class name of some registered
  `IOFramebuffer` contains "Intel", "AMD", "NVDA" or "AppleParavirt". Both framebuffers on this machine are Apple's
  `IONDRVFramebuffer`, which counts as none, so `UseIOPresentment()` clears its switch for the life of WindowServer
  at its first call. With them, no frame can reach a pipe whatever the AGDC object and the accelerator do.
- **The 0.13.1 lifecycle defects are fixed in 0.14.0 and rehearsed on the A750** without WindowServer
  (section 4): no withdrawal from a client's own call, no lock held across a termination, a close is no longer
  WindowServer's exit, the real exit of the session's process withdraws everything within 50 ms, the boot service
  has no timer, the registry says what is there.
- **The AGDC object can now exist before IOPresentment's one map attempt**: at a boot with `pipe-at-boot=1` it is
  made from the boot console's mode before the card is touched, and the display engine's plane is checked against
  that mode after the bring-up. Rehearsed on the A750 (2560 x 1440, 10240 a row, framebuffer `.Display_boot`).
- AGDC client type 1000 was PerfPowerServices, refused by Apple's own entitlement check; the base class ignores
  the type. Nothing to allow.

**Done since (2026-11-18, ArcXeFB 0.2.0, verified on the A750):** the project's own framebuffer, class
`ArcXeIntelFramebuffer`, now owns the A750's display. On a real boot the GPU wrangler lists the card's framebuffer
as `/ArcXeIntelFramebuffer` (it replaced `IONDRVFramebuffer`), the desktop is up and stable on the software
compositor, and WindowServer this time **entered the IOPresentment path** (`(IOPresentment) Error: Unable to
acquire map`), which it never did with Apple's framebuffer: the "Intel" class name turns IOPresentment on. With no
pipe present it fell back to software with no assert, no crash, no panic. The blocker of section 5.0 is cleared.
The display pipe on this framebuffer (section 6.C) was then attempted: with the framebuffer-size race fixed, the
AGDC object is made early on `ArcXeIntelFramebuffer`, but on the one real attempt ArcXe's bring-up aborted because
the card was not in D0 after the settle (the machine's own instability), so WindowServer never got a working pipe
to try. No panic, no driver crash; the machine is back on the ArcXeFB software desktop. The pipe still needs a
boot where the card comes up.

## 2. Machines, paths and access

**Since 2026-11-28 the test machine is the VM of [TEST-VM.md](TEST-VM.md)** (`ssh user@<macos-guest>`, key-based;
the host `ssh root@<pve-host>`; the real addresses are in the untracked `docs/LOCAL.md`). The remote-shell
notes below still hold there. What follows describes the physical PC as it was and is kept as the record: its
address, password and state are no longer current.

Development host:

- Apple Silicon Mac used for cross-building x86_64 kexts, ANV and Metal bundles.
- Project: the checkout of this repository.
- Do not modify files outside this workspace unless the owner explicitly asks. Copy an outside input into the
  workspace before using it.

A750 test machine:

- SSH: `user@<test-pc>` (by key).
- Remote checkout: `~/arcxe`.
- x86_64 macOS 26.6.1, build 25G76, Darwin 25.6.0.
- A750 PCI ID `8086:56a1`, PCI revision 8, DG2 G10 C0.
- OpenCore 1.0.7.
- `sudo -n` works without another password.
- The owner is needed at the physical screen for experiments that touch WindowServer. A WindowServer failure ends
  the login session.

Remote-shell details that caused avoidable failures:

- Remote commands run under zsh. Use `/usr/bin/log`, not bare `log` (zsh has a builtin named `log`).
- Use `sw_vers`, not `swvers`.
- For SSH/SCP automation, `/usr/bin/expect` on the development host worked with `expect "*assword:"` followed by the
  password. A more complicated case-insensitive `expect { ... }` block once failed to match; use the simple form.
- Do not leave background monitoring or build processes running at handoff.

Access used in this session: the SSH key `~/.ssh/arcxe_test` (`-o IdentitiesOnly=yes -o BatchMode=yes`), which the
owner set up so that no password is typed by an agent; `sudo -n` works there.

Current machine state (2026-11-18, about 10:15, after the 09:47 boot; read over SSH, nothing changed by this
session on the PC except `~/arcxe` (sources synchronised, kexts rebuilt there, dry run)):

- Up since 09:47 (a clean shutdown at 09:46 before it), the console logged in, WindowServer pid 208 on the
  software compositor, no new panic report.
- Loaded: **ArcXe 0.14.0** UUID `CD827ACF-77C4-3FAA-96B0-2BD0C76D9340` (the 09:08 install: `bootPipeEarly()`
  accepts `ArcXeIntelFramebuffer`, the `IOFBMemorySize` check rejects only a nonzero mismatch) and **ArcXeFB
  0.2.0** UUID `46FFEF81-7C86-3265-8BE1-66B819CB86C0`, which owns the card's display.
- `/Library/ArcXe/config`: `level=8`, `auto=1` (left by the last retry), but the boot guard is tripped (the
  09:40 attempt never ended), so every boot stays off ("off: boot guard"). An install closes the open attempt;
  set `auto=0` before or with it unless a bring-up at boot is wanted.
- Boot arguments (the owner's, never changed by this project): `alcid=1 -amfipassbeta agdpmod=pikera -v arcxefb=1
  gfxrst=4 -keepsyms=1 debug=0x100 amfi=0x80 amfi_get_out_of_my_way=0x1`.
- `~/arcxe` on the PC has this session's sources and its own build of ArcXe 0.14.1 / ArcXeFB 0.2.1 in
  `out/kexts` (not installed).

Machine state at the previous handoff (2026-11-18, after the 08:13 boot):

- Installed and loaded kext: **ArcXe 0.14.0**, UUID `FBB62DF4-F306-38C3-97CA-AC89B9DA4F3D` (installed 08:12,
  backup of 0.14.0's first build in `/Library/ArcXe/backup/20261118-081226`, of 0.13.1 in `.../20261118-080237`).
  Two boots this session (08:03, 08:13), both up at the first attempt in about 33 s; no new panic report (6).
- The source has one change more than the installed kext: `bootReport()` (the `ArcXeBootSession` property is
  written whenever the session changes; on the installed build it is only written with `ArcXePipe`, so it can lag)
  and an early return of a pipe wait whose client is being terminated. Both are built (`out/kexts`), not on the card.
- Installed Metal bundle: `out/metal-next` of this session (`ArcXeMTLDriver` `79c7302c114b296c`; Mesa
  `c57105d9ab3959d3`, the build with the read-only host-memory fix; translator `1f733715aa85b0b0`).
- `/Library/ArcXe/config`: `level=2`, `auto=0`. No accelerator, no AGDC object. WindowServer is pid 205, on the
  ordinary software path. Nothing runs in the background.
- The boot guard: the interrupted record of the 0.13.1 boot that hung (in the 20 s settle, before any access to
  the card; the machine's known boot hang) was reviewed, and `install.sh` closed it ("reset by install").

## 3. Existing foundations that were already working

Read `docs/DEVELOPMENT.md` and `docs/HOW-IT-WORKS.md` for the full historical record. In summary:

- Kernel bring-up levels 1–8: DG2 identity, BAR/GGTT, GuC firmware, render and copy engines, contexts, four-level page
  tables, VRAM management, client interface, MSI interrupts, workarounds, whitelists, MOCS, SLPC and job timer.
- Level 9 / 0.8.x: the Linux `xe` calls needed by ANV, including timeline sync objects, bind queues and user pointers.
- Mesa ANV at commit `90a959eb` (`mesa-26.3.0-rc3`) builds for x86_64 macOS and renders/computes on the A750.
- A documented subset of Khronos Vulkan CTS has run; see DEVELOPMENT.md for exact pass/not-supported/failure counts.
- The Metal bundle supports a broad set of ordinary Metal functionality and has extensive offscreen/framework/window
  tests.
- Core Animation's renderer, SkyLight/CoreDisplay shader paths and compositor events have been exercised in the
  project's own processes.
- The 0.10.0 manual display pipe copies an IOSurface to a test-selected destination, tracks GPU writes with marks and
  sends completion messages. It was not originally exposed to WindowServer.

These are the foundations to preserve. Do not rewrite them merely to avoid understanding the remaining integration
bugs.

## 4. Changes in ArcXe 0.14.0 (this session)

### 4.1 The boot session (`kexts/ArcXe/arcxe_boot.h`, host tests `tests/host/test_boot.h`)

The marks `metal-at-boot=1`, `windowserver-at-boot=1`, `pipe-at-boot=1` are still consumed from the config before
anything is published. What they allow is now one session in kernel memory, bound to **one process**: the first
process named WindowServer that reaches any part of it (the AGDC object's client, the display pipe's client or the
Metal grant), by task and pid together. Once bound, only that process is admitted to each part (the grant once);
once it has gone, nobody is, and the session's objects are withdrawn. A session is started only if this boot's
bring-up will run (level > 0, `auto=1`, the guard open), and a pipe only with the grant (a pipe without a device is
an assertion in CoreDisplay).

- **Process exit is not a close.** `ArcXeUserClient::closeClient` no longer calls anything like `windowServerGone`.
  Only the connection that took the grant counts (the bundle keeps it for WindowServer's life), and only when IOKit
  calls `clientDied` (its last send right gone) **and** `proc_find`/`proc_exiting` say the process is gone or
  exiting. A close while it lives, ANV's reconnects, a sandbox-refused open, a withdrawal's stop: none ends the
  session. The pipe client's close does not either.
- **WindowServer needs no `client-any-user=1` any more**: through the accelerator, the session's WindowServer (or
  one the session would still give its grant to) may open the device; nobody else who is not root.
- **What WindowServer met in 0.13.1 and why it lost its device**: the Metal driver's marks connection
  (`metal/driver/axm_pipe.c`) opened `ArcXeUserClient` on the bare ArcXe service; WindowServer's sandbox refused it
  *after* the kernel had made the client (`deny(1) iokit-open-user-client ArcXeUserClient`), IOKit closed it, and
  the close was taken for WindowServer's exit. The marks now go through the accelerator in WindowServer, as ANV's
  connections do, and the door accepts marks for the session's pipe (`MarksAllowed` in `ArcXePipe`).

### 4.2 Withdrawal (`kexts/ArcXe/ArcXe.cpp`)

- The withdraw ops only take the object out of `fAccel`/`fAgdc` under the lock (into `fAccelGoing`/`fAgdcGoing`);
  `reapWithdrawn()` terminates it synchronously **after every lock is let go**. It is called from the sysctls,
  the timers, the pipe's worker, a bring-up and the driver's stop, never from a client's own call. The 0.13.1
  `debug.arcxe_metal=0` hang was this: the withdrawer held `fMetalLock` across a synchronous termination whose
  client `stop()` (through `windowServerGone`) wanted `fMetalLock`.
- `bootWithdraw()`: the session over, then the AGDC object, the framebuffer's mapping and the pipe's permission
  (the next WindowServer must find no map), then the accelerator. `debug.arcxe_metal=0` on the boot service does
  all of it; `debug.arcxe_agdc=0` on the session's pipe takes the object, the mapping and the permission and leaves
  WindowServer's device. The worker does it for a dead WindowServer, after the close has returned.
- The boot service and the session's AGDC object are **persistent** (`arcxe_metal_boot_keep`: no timer); only a
  withdrawal ends them. `debug.arcxe_metal` reads 2147483647 for it.
- The grant's trace line is written by the worker, not on WindowServer's thread (its sandbox refused the file).
- Registry: `ArcXeMetal` has `Object`, `Terminating`, `Persistent`; `ArcXePipe` has `AGDCObject`,
  `AGDCTerminating`, `AGDCPersistent`, `MarksAllowed`; new `ArcXeBootSession` (bound, pid, over, admitted and
  refused counts, holder closes and exits, pipe ready, framebuffer mapped, why not); `ArcXePipeState`
  (`none`, `expected`, `ready`, `failed`, `withdrawn`); `ArcXeBringUpEnded` (set last, after `ArcXeServing`). Tests
  count the objects themselves (`ioreg -r -c ArcXeAccelerator`, `-c ArcXeGraphicsDeviceControl`).

### 4.3 The AGDC object before IOPresentment's map

At a boot with the session's pipe, `bootPipeEarly()` makes the object right after the service, before the 20 s
settle, with nothing read from the card: the mode is the boot console's (`IOPlatformExpert::getConsoleInfo`), taken
only if the card's one framebuffer is IONDRVFramebuffer's boot display (`.Display_boot`) holding exactly the
console's rows (`IOFBMemorySize` = 10240 x 1440 here). The console's address is not used: on this machine it is the
kernel's mapping (`0xffffffee86000000`), which the first rehearsal showed. After the bring-up,
`bootPipeAfterBringUp()` checks the display engine's plane (enabled, linear XRGB8888, the console's size and
stride), maps it from the plane's offset in BAR 2, and only then is the pipe ready. Any failure says
`ArcXePipeState = failed`, and the bundle's gate then stops waiting and gives WindowServer no device
(`metal/ArcXeMTLDriver.m`; it also stops when `ArcXeBringUpEnded` and the card does not serve). The AGDC object
opens only to the session's WindowServer, then Apple's entitlement check.

### 4.4 The rehearsal (`boot-rehearsal=1`, `tools/arcxe-rehearse.c`, `tests/metal/run_lifecycle.sh`)

After a bring-up by hand with `metal=1 pipe=1 boot-rehearsal=1`, the kernel makes the same session (early AGDC
object, plane check, mapping, persistent service), bound to a process named `arcxe-rehearse` and never to
WindowServer. The program plays WindowServer's part (grant, reconnects, pipe client, an empty-plane transaction:
no pixel is copied), and the script runs nine scenarios. On the A750, 0.14.0 (results in section 5):

| Scenario | Seen |
|---|---|
| early | the object made from the console (2560 x 1440, 10240 a row, `.Display_boot`), the plane agreed, mapped; answers 2560 x 1440; an AGDC open by the program refused by Apple's entitlement check, binding nothing |
| reconnect | the grant; asked again: "given"; two reconnects; the pipe client (index, capabilities, port); an empty-plane transaction answered (11 words, token, type 1); both objects still there |
| others | another `arcxe-rehearse` (the same user): refused the device; as root: the device but no grant (another process); no pipe client; `nobody`: refused |
| kill | SIGKILL of the holder: both objects gone within 38–45 ms, session over by the exit, trace line by the worker, the next one finds nothing |
| metal0 | `debug.arcxe_metal=0` while the holder spins calls on the grant connection: returned in 40 ms, both objects gone, holder alive, its calls fail from then on |
| agdc0 | `debug.arcxe_agdc=0` with the pipe open: object gone, accelerator stays, framebuffer unmapped, the pipe still answers a transaction; the holder's death then takes the accelerator |
| close | the holder closes its connections and lives, then exits: nothing withdrawn, the session stays bound (another gets no grant) |
| exit | exit without closing: both objects gone, by the exit |
| term | SIGTERM in a long pipe wait: both objects gone, by the exit |

WindowServer stayed process 205 throughout, no crash, hang or panic report.

## 4c. ArcXe 0.14.1 and ArcXeFB 0.2.1 (built, not installed)

**ArcXeFB 0.2.1** (`kexts/ArcXeFB/ArcXeFB.cpp`): a power driver with Apple's `IONDRVFramebuffer`'s three states
(off; doze; on, the only one with `kIOPMDeviceUsable`; on and doze need `kIOPMPowerOn` from the PCI device),
registered in `enableController()` (called once by `IOFramebuffer::open()`, with IOGraphics' gates held, as
Apple's driver does it), then `temporaryPowerClampOn()` and `changePowerStateTo(doze)`. `setPowerState` is
IOFramebuffer's own (logged, then passed on); its controller sets `kIODriverPowerAttribute` on the framebuffer,
which is now accepted (as is `kIOPowerStateAttribute`); nothing is switched in any state. New property
`ArcXeFBPowerDriver`. Expected on the next boot: `ArcXeFB: power driver registered`, `power state 2 asked`, and
`ioreg -r -c ArcXeIntelFramebuffer` with `CurrentPowerState` 2 (it was 0). Possible side effect to watch: if the
state settles at doze (1) instead of on (2), IOGraphics treats the display as not usable (dimmed); that would
show at once as a desktop that stops updating. Also the header comment now says what 0.2.0 really does (it takes
the address from the boot console and does not wait for ArcXe).

**ArcXe 0.14.1** (`kexts/ArcXe/ArcXe.cpp`, `os-xnu.cpp`), diagnostics only, nothing about the card's use changes:

- `boot-heartbeat-s=<seconds>` (config, default 0 = off, at most 600): from the driver's start at boot until that
  much uptime, also when it then stays off (guard, `auto=0`, level 0), a trace line about the link above the card
  when it changes and every 5 s: `heartbeat: root PEG0 lnksta .... devsta .... aer ue ........ root ........`.
  Only the root port (the processor's PCIe port) is read, nothing of the card. The trace is forced to disk line
  by line, so a boot that freezes shows how long the kernel lived and whether the link was up until then.
- When the card reads all ones (`the card is not usable right now`): a PCI snapshot of the card and every port
  above it and a `link:` line, which tell a link that is down from a card that answers but is off.
- When the session's WindowServer has gone: the trace line says how many connections and calls it had, how many
  failed, the last call's and the last failure's selector and error, and the link and the card's vendor ID and
  command register at that moment.
- `stop()` cancels each thread call again on every free attempt (a call that re-armed itself is freed too).

## 4b. The earlier work this rests on (0.11.0–0.13.1)

### 4b.1 One-shot accelerator publication at boot (0.11.0)

Implemented in:

- `kexts/ArcXe/ArcXe.cpp`
- `kexts/ArcXe/arcxe_guard.h`
- `kexts/ArcXe/arcxe_metal.h`
- `kexts/ArcXe/arcxe_xnu.h`
- `kexts/ArcXe/os-xnu.cpp`
- `tests/host/test_metal.h`

Behavior:

- `metal-at-boot=1` is a one-shot config mark.
- `arcxe_config_without` removes config lines in place.
- `arcxe_replace_small` replaces the root-owned config durably. It truncates before writing so an interrupted consume
  cannot leave the one-shot switch active.
- The parent ArcXe service and sysctls are registered before the bring-up thread can publish the accelerator child.
- `arcxe_metal_boot_request` publishes the bare service without falsely claiming the card is serving.
- The Metal bundle waits for `ArcXeServing` on the parent before granting a device.

Observed result:

- The mark was removed from `/Library/ArcXe/config` before publication.
- The service existed when WindowServer started.
- WindowServer loaded the bundle, was refused by the gate and logged `Software compositor activated`, `BootSet=S`.
- No AGDC object or pipe was created in that experiment.

### 4b.2 One-shot WindowServer device grant and accelerator connection (0.11.1–0.12.x)

Implemented in:

- `kexts/ArcXe/ArcXe.cpp`
- `kexts/ArcXe/arcxe_metal.h`
- `metal/ArcXeMTLDriver.m`
- `metal/arcxe_mtl_gate.h`
- `metal/arcxe_mtl_gate_file.h`
- `anv/arcxe/intel_arcxe.c`
- `build/build_anv.sh`
- `build/build_metal.sh`

Behavior:

- `windowserver-at-boot=1` is durably removed with the boot-service mark and becomes the in-kernel
  `fWindowServerOnce` grant.
- The bundle calls selector `ARCXE_DOOR_WS_ONCE` (`0x41580012`) through the accelerator to consume the grant.
- Accelerator client type `ARCXE_ACCEL_CLIENT_TYPE` (`0x41584532`, "AXE2") creates the same `ArcXeUserClient` used
  by the direct ArcXe path. There is no second rendering/core implementation.
- WindowServer's sandbox admits this accelerator path; opening the bare ArcXe service directly was refused.
- Only after a successful claim does the bundle set `ARCXE_METAL_HEADLESS=0` inside WindowServer, making that device
  non-headless.
- The grant connection is retained for WindowServer's life in `g_windowserver_grant`; do not accidentally close it
  during successful initialization.

Important failed designs, do not repeat them:

- A WindowServer-owned file that WindowServer had to truncate was rejected by its sandbox.
- A root-owned mark read through the ordinary vnode context failed with `EACCES`.
- `vfs_context_kernel()` was not available in the SDK and must not be used as an undeclared private workaround.
- The final design keeps the grant in kernel memory; no state-file access occurs in WindowServer.

Observed result:

- `ArcXeMTL gate: WindowServer ... a device: WindowServer one-shot mark consumed (claim error 0, card ready 1 ...)`.
- `Metal compositor activated` and `BootSet=M` were observed.
- One mixed-mode run stayed up for about 11 minutes with no Metal errors or device loss, but it was still at the login
  window, not a completed desktop session.

### 4b.3 Read-only no-copy host memory fix

Implemented in:

- `anv/arcxe/intel_arcxe.c`
- `metal/driver/AXMDevice.m` (diagnostics)
- `metal/driver/axm_vk.c` (diagnostics)
- `tools/metal/amt_blit.m` (regressions)
- `kexts/ArcXe/os-xnu.cpp` (failure diagnostics)

Actual evidence:

- Core Animation/WindowServer called no-copy buffer creation for a 33,177,600-byte (3840 x 2160 BGRA) allocation.
- The VM regions reported `protection 0x1/0x1`: `VM_PROT_READ`, not read/write.
- `IOMemoryDescriptor::prepare` returned `0x2`, `KERN_PROTECTION_FAILURE`.
- ANV's `VM_BIND` then returned `EFAULT`, which became `VK_ERROR_DEVICE_LOST`; WindowServer later aborted while
  preparing Metal IOSurface backing.

Fix:

- Before `DRM_IOCTL_XE_VM_BIND`, the ArcXe ANV layer checks every VM region of each `MAP_USERPTR` operation.
- Only if the entire range is readable and not writable does it add `DRM_XE_VM_BIND_FLAG_READONLY`.
- Ordinary writable allocations keep the old path.
- Arrays of bind operations are copied before modification; overflow and allocation failure return `ENOMEM`.

Regressions added and passed on the A750:

- `blit.buf.nocopy_large`
- `blit.buf.nocopy_untouched`
- `blit.buf.nocopy_readonly`

The read-only case copies and verifies every byte of a read-only host allocation through the GPU.

### 4b.4 Boot-time fixed-framebuffer pipe (0.13.0–0.13.1)

Implemented in:

- `kexts/ArcXe/ArcXe.cpp`
- `kexts/ArcXe/arcxe_pipe.h`
- `kexts/ArcXe/arcxe_metal.h`
- `metal/ArcXeMTLDriver.m`

Behavior:

- `pipe-at-boot=1` is another one-shot config mark, consumed with the other marks.
- `ArcXePipeExpected` tells the Metal gate that it must wait for `ArcXePipeReady` as well as `ArcXeServing`.
- The first valid firmware plane is checked for enabled, linear, XRGB8888 and mode/stride consistency.
- `xe_os_vram_map` maps the plane through BAR2 and keeps the mapping until reset.
- The A750's observed plane: 2560 x 1440, stride 10240, BAR2 offset 0, physical address `0x2000000000`.
- `ARCXE_PIPE_DESTINATION_FB` (`0xffffffff`) is an internal destination ID, not an IOSurface ID.
- The fixed destination is offered only to the task that consumed the WindowServer grant.
- AGDC is published before `ArcXePipeReady` is set.
- `ArcXeBootPipe` on the AGDC object enables Apple's entitled AGDC user-client path only for this experiment.
- The framebuffer mapping is released by `pipeReset`.

Manual regression results on 0.13.0:

- `run_pipe.sh ... off`: passed.
- `run_pipe.sh ... agdc 10`: passed.
- `run_pipe.sh ... pipe 60`: 154 checks, zero failures.
- 300 full-screen transactions completed at 7.87 ms each.
- Busy-surface synchronization and killed-client/surface-lifetime cases passed.
- No new crash, panic or hang report occurred in these manual tests.

This proves the old manual path still works; it does not prove WindowServer can use the boot pipe.


## 5. Where the blockers stand

### 5.0 New: CoreDisplay's vendor test (the blocker now)

Read in CoreDisplay of macOS 26.6.1 (notes in the session's scratch `re/iopresentment-notes.md`,
`re/vendor-notes.md`; to be redone if needed from `~/arcxe/out/ws-re/ws/full-coredisplay.dis` on the PC):

- `CoreDisplay::UseIOPresentment()` = `useIOP` and `gpuVendors != 0` and `gpuVendors` within the mask of the
  `useIOP_onIG/onAMD/onNVIDIA/onAPV` preferences; otherwise it sets `useIOP = 0`, and nothing sets it again.
- `gpuVendors` (`GetSystemGPUVendors`, once per process): over `IOServiceMatching("IOFramebuffer")`, each class
  name (`IOObjectCopyClass`, case-insensitive): "Intel" 2, "AMD" 4, "AppleParavirt" 0x10, "NVDA" 8, else 1; then
  bit 0 is cleared. So `IONDRVFramebuffer` neither helps nor blocks; alone it gives 0.
- First called in `Framebuffer::Framebuffer` (`EnableWSAA`), before that constructor makes the display pipe, i.e.
  during `CGXMappedDisplayStart`.
- Preferences: domain `com.apple.CoreDisplay`; every `useIOP*` default is `VorpalBlade()`, which returns 1; the PC
  has none set. So an "Intel" framebuffer would pass.
- With `UseIOPresentment()` true and no pipe: "System set to use IOP but no display pipes are present", `useIOP =
  0`, legacy surfaces, software compositor. No assert found on that path.
- With vendor 2 CoreDisplay also enables WSAA (`IOFBSetAttributeForFramebuffer(fb, 0, 'wsrv', ...)`, errors only
  logged) and IOP gamma once a pipe exists. No check of `AppleIntelFramebuffer` beyond a diagnostic dump; no
  Intel-only framebuffer selector found.

So 5.1 below was necessary and is done, but on this machine it cannot be sufficient.

### 5.1 IOPresentment's first map — done (0.14.0), not yet met by a real WindowServer

The map is built once, in `CoreDisplay::Framebuffer::Framebuffer` within `CGXMappedDisplayStart`, about 1.3 s after
ArcXe starts at boot (06:33:04.7 ArcXe, 06:33:06.0 the map). IOPresentment keeps no map and nothing retries it;
the GPU wrangler's AGDC events are not delivered to CoreDisplay's client (type 0), and its event block makes GPUs
only once. It finds AGDC objects by class, opens each with type 2, asks attribute 1 (selector = attribute), keys
them by the first parent with a display class code, and opens the accelerator's type 4 inside
`IOPresentmentCreateForRegistryID` (`IOAccelDisplayPipeCreate`: selectors 0 and 2, then a kept client with 3).
"agdc open error: 0 0x10000003" was no object at all (an open of port 0). 0.14.0 makes the object early (4.3).

### 5.2 AGDC type 1000 — resolved

Kernel `AppleGraphicsDeviceControl::newUserClient` never looks at the type; `authorizeTask` admits a task with
`com.apple.private.applegraphicsdevicecontrol` or `com.apple.private.gpuwrangler` (or boot-arg `agdc_entitle`) and
otherwise logs "AGDCC: Unauthorized client '<process>' blocked". Type 1000 came from PerfPowerServices, which has
neither. WindowServer's type 2 is admitted. Nothing to change.

### 5.3–5.7 — done in 0.14.0 and rehearsed (section 4)

Close is not exit (5.3); withdrawal is lock-free and never from a client's call, `debug.arcxe_metal=0` and
`debug.arcxe_agdc=0` are safe with live clients (5.4); no trace write on WindowServer's thread (5.5); the registry
reports objects and the session (5.6; the installed build can lag in `ArcXeBootSession`, fixed in source); no
timer on the boot service (5.7). Not yet seen with a real WindowServer: its exit, its forced kill, and the next
WindowServer's start, which by the rules above is admitted to nothing and takes the software path.

### 5.8 New: the boots of 09:08–09:47, and what they say about the boot deaths

Put together after the fact from `/Library/ArcXe/trace.log` (lines 213635–214064 on the PC), the empty files in
`/var/db/diagnostics/Persist` (an empty file is a boot that died before macOS wrote its first log to disk) and
`last`. Config `level=8 auto=1`; "marks" = `metal-at-boot=1 windowserver-at-boot=1 pipe-at-boot=1`; each retry
was preceded by a line closing the open attempt by hand ("reset by operator").

| Boot | ArcXe | End |
|---|---|---|
| 09:09 | marks; AGDC object early on `ArcXeIntelFramebuffer`; settle; at 40.7 s the card reads all ones (`vendor ffff, command ffff`): bring-up refused, pipe not made | died later (no shutdown) |
| 09:12 | bring-up (no marks) | froze in the settle |
| 09:13 | off (guard) | died early |
| 09:13–09:19 | off (guard) | up, shut down |
| 09:20 | marks; AGDC early; settle | froze in the settle |
| 09:21, 09:22 | off (guard) | both died early |
| 09:23–09:26 | off (guard) | up, shut down |
| **09:26** | marks; AGDC early; settle; **bring-up `serving` at 37.4 s, pipe ready, WindowServer 208 took the grant at 37.43 s, "has gone" at 38.36 s, everything withdrawn** | died soon after |
| 09:27 | bring-up | froze in the settle |
| 09:29 | off (guard) | died early |
| 09:29–09:36 | off (guard) | up, shut down |
| 09:37 | marks; AGDC early; settle; card reads all ones at 40.9 s | died later |
| 09:40 | bring-up | froze in the settle |
| 09:41, 09:42, 09:43 | off (guard) | all died early |
| 09:44–09:46 | off (guard) | up, shut down |
| 09:47– | off (guard) | up (now) |

- With a bring-up: 7 of 7 did not survive (2 with the card gone from the bus at ~40 s, 4 frozen in the settle,
  where ArcXe touches nothing, 1 after WindowServer had the device for under a second). Off by the guard, ArcXe
  only writes its `== off` line, and 7 of 12 still did not survive. Earlier: 2 of 12 from 11-17 19:17 to 11-18
  08:33 (Apple's framebuffer), 6 of 11 from 08:34 to 09:08 (ArcXeFB's first builds and 0.2.0).
- The card reading all ones at the end of the settle also happened twice before ArcXeFB, on 11-17 with 0.12.0
  and 0.12.2 (both boots with the service at boot), so it is not ArcXeFB's alone.
- A dead boot leaves no log: in each, what macOS wrote to disk ends 20–30 s into the boot (the 09:26 boot's log,
  09:26:40–09:28:30, is in `out/readings/pipe-boot-2026-11-18-0926/all.log`; the kernel's lines of the 09:09 and
  09:37 boots beside it). Only ArcXe's own trace, which is forced to disk line by line, says anything, hence the
  heartbeat of 0.14.1.
- Not known: whether a "dead" boot froze or reset by itself, and whether the network still answered. The owner
  reset some of them; the 09:40–09:43 boots came a minute apart.

## 6. Next steps

Do not repeat the boot-pipe experiment on `IONDRVFramebuffer`: by the reading above it would at best give the
mixed state (Metal compositor, display in software) with a pipe that carries nothing.

A. **Done (verified on the A750): the project's own framebuffer, class `ArcXeIntelFramebuffer` (ArcXeFB 0.2.0).**
   An `IOFramebuffer` on the card above `IONDRVFramebuffer`, whose class name says Intel so CoreDisplay enables
   IOPresentment, adopting the firmware's picture as one mode with no register access. It takes the framebuffer's
   physical address from the boot console itself, which at ArcXeFB's early probe is marked physical
   (`0x2000000001`: XNU's bit-0 flag, BAR 2 + 0), validated inside a BAR (`arcxefb_check_console`); it does not use
   the virtual address ArcXe's later boot-pipe read sees, and it does not wait on ArcXe (a long wait would delay
   ArcXe's own `start()` on the same PCI device — the first build's 45 s wait did exactly that and timed out). If
   ArcXe is already up its engine read is a confirmation (`arcxefb_check_engine`), not a prerequisite. Needs two
   boot arguments the owner adds (this project changes none): `arcxefb=1`, and `gfxrst=4` (WhateverGreen is loaded
   and otherwise copies the boot screen from the old framebuffer's mapping and panics). A framebuffer that fails
   takes the picture; the fallbacks are that `start()` returns false and IONDRVFramebuffer keeps the screen, and
   `-arcxeoff` or dropping the boot args undoes it. *Result:* the owner added the boot args; on boot the GPU
   wrangler lists the card's framebuffer as `/ArcXeIntelFramebuffer`, the desktop came up at once, no panic.
B. **Done (verified): ArcXeFB alone, ArcXe idle (`level=8 auto=0`, no service).** The desktop is up and stable on
   the software compositor (WindowServer stable, `BootSet=S`), and CoreDisplay **entered the IOPresentment path**
   this time (`(IOPresentment) Error: Unable to acquire map`), which it never did on `IONDRVFramebuffer` — the
   vendor test, seen live: the "Intel" class name turns IOPresentment on. With no pipe it fell back to software,
   no assert, no crash. Not yet exercised: login/logout, display sleep and wake, a second head. The machine is
   left in this state (ArcXeFB owning the screen, ArcXe idle at `level=8 auto=0`).
C. **ArcXe's display pipe on ArcXeFB — attempted, not yet tried end to end (the card's power state blocked it).**
   `bootPipeEarly()` now accepts `ArcXeIntelFramebuffer` as the card's framebuffer; its `IOFBMemorySize` cross-check
   rejects only a *nonzero* mismatch, because at boot it races the framebuffer's own `start()` (where that property
   is set) and a not-yet-started framebuffer reads 0 — the AGDC object names the framebuffer by registry ID and
   takes its mode from the boot console, so size is a sanity check, not the source of truth. Verified: the pipe
   rehearsal (`run_lifecycle.sh`, all scenarios) makes the AGDC object on `ArcXeIntelFramebuffer` and the pipe works.
   Two real boot attempts (owner at the screen, config `level=8 auto=1` + the three boot marks):
   - First: `bootPipeEarly` rejected the framebuffer (`holds 0 bytes` — the race above). Fixed by the nonzero-only
     check. Software fallback held (`BootSet=S`), desktop fine.
   - Second (with the fix): the AGDC object **was** made early on `ArcXeIntelFramebuffer` (`AGDCPublished=Yes`,
     `ArcXePipeState=expected`), but ArcXe's bring-up then aborted — `== end (the card is not in a state to be
     touched)` / `boot display pipe not made: the card is not in D0`. The card was not powered/decoding after the
     20 s settle (the machine's own PCIe/power instability; it then had a hung boot and tripped the boot guard).
     ArcXe did the safe thing — it did not touch a card that was not there. No kernel panic, no WindowServer crash.
   So the pipe's real trial still needs a boot where the card comes up in D0. To retry: clear the boot guard (a
   fresh `install.sh` writes `== end (reset by install...)`, or remove `/Library/ArcXe/trace.log`), set `auto=1`
   and the three marks again, and reboot with the owner at the screen. Acceptance criteria unchanged: `BootSet=M`,
   a pipe client (selectors 0, 2, 3), `Begun`/`Completed`/`Messages`/`Pixels` rising, frames on the screen, no
   stall/crash/panic, and a forced WindowServer exit recovering to software next start.
   **Then (09:20–09:47) three retries**, each with the guard closed by hand: one froze in the settle, one (09:26)
   reached a ready pipe and a WindowServer that took the grant and was gone within a second, one had the card
   gone from the bus again; every boot in between died at a high rate (section 5.8). Stopped there.
D. Then the real desktop (login/logout, windows, video, Core Image/SceneKit/SpriteKit, sustained load), presentation
   timing, keeping the source mappings, display sleep. IOAcceleratorFamily2 and mode setting remain later.
E. **Next, before any further pipe attempt: make boots survive, and find out what kills them.** Each step needs the
   owner's yes (install, the extension's approval if macOS asks, each reboot):
   1. Install the built pair: `sudo -n package/install.sh --with-fb --no-firmware` (from `~/arcxe`, which has the
      PC's own build), with `/Library/ArcXe/config` set to `level=8`, `auto=0`, `boot-heartbeat-s=120` (ArcXe idle,
      the heartbeat on). Reboot.
   2. On that boot: `ArcXeFB: power driver registered` in the kernel log, `CurrentPowerState` 2 on
      `ArcXeIntelFramebuffer`, the heartbeat lines in the trace, the desktop updating.
   3. About five more reboots like it, counting the ones that do not survive (`sudo ls -lT
      /var/db/diagnostics/Persist | awk '$5 == 0'`, `last`), and reading the last heartbeat of each. When one
      freezes, `ping <test-pc>` and SSH from this Mac before it is reset: a kernel that answers is a display
      problem, not a hang.
   4. If they still die often: the same with Apple's framebuffer back, `install.sh --no-firmware` without
      `--with-fb` (it removes ArcXeFB; the boot arguments stay as they are), same config, about five reboots. That
      tells ArcXeFB from the machine and from `gfxrst=4`.
   **Done 10:17–10:47 (steps 1–4, section 0): the cause is below the driver: the GPU drops off the bus behind the
   card's own switch early in some boots.** So first: the owner checks the hardware (a full power-off with the
   power supply switched off, the card's seating and power cables, a riser if there is one, firmware settings:
   Above 4G decoding on, CSM off, the PCIe slot's speed); and, while that is open, the machine may be kept on
   Apple's framebuffer (`install.sh --no-firmware` without `--with-fb`), which survived it once. Then the series
   again (`reboot_series.sh`-style: reboot, wait for 130 s of uptime, record) with the heartbeat on.
   5. Only when boots survive: the pipe again (`auto=1` and the three marks).
F. **Finding exactly what makes ArcXeFB boots die (with the 0.14.3 / 0.2.4 pair).** Cheapest first: (1) when a boot
   freezes, a photo of the screen (`-v` shows kernel lines until WindowServer, and the card drops out at 15–19 s)
   and whether the monitor says "no signal" (the card lost power or reset) or keeps a frozen picture (only the
   link failed); (2) the next good boot's `aer` lines (surprise-down = the card dropped the link: power or reset;
   receiver / bad-TLP = signal: slot, riser; completion-timeout = something read a card that was gone); (3) the
   `fb:` lines of a dead boot: was the card there at ArcXeFB's start, which step came last; (4) an interleaved
   comparison, 8–10 boots each, ArcXeFB and Apple's framebuffer alternating, for whether ArcXeFB raises the rate;
   (5) only if it does: variants each with one thing off (loaded but never taking the card, no vblank timer, not
   the console, no "Intel" in the class name). A card losing power is only ever seen as "gone" by software. The heartbeat and 0.14.1's line at
      WindowServer's end then say whether the card was still there and what WindowServer had done.

G. **In the VM (2026-11-28): ArcXeFB on the emulated adapter's console, then the pipe.** Every step is a stop and a
   start of VM 101 (`tools/vm-restart.sh`), with the serial log and a screen capture taken from the host.
   1. **Done:** ArcXeFB 0.3.0 alone (`install.sh --with-fb --no-firmware`, `level=8 auto=0`, `arcxefb=2 gfxrst=4`):
      the login window on `ArcXeIntelFramebuffer`, software compositor, IOPresentment entered (section 0).
   2. **Done:** the rehearsal on it (`tests/metal/run_lifecycle.sh out/arcxe-rehearse`, all scenarios).
   3. **Done:** the boot pipe (`level=8 auto=1 boot-settle-ms=2000` and the three marks, one start): after the
      `_deviceWrapper` fix in the Metal bundle, `BootSet=M`, 6,813 frames through the pipe onto the screen in 158 s,
      and a forced end that fell back to software (section 0). To repeat it:
      ```bash
      printf 'level=8\nauto=1\nboot-settle-ms=2000\nmetal-at-boot=1\nwindowserver-at-boot=1\npipe-at-boot=1\n' | sudo -n tee /Library/ArcXe/config
      ```
      on the guest, then `tools/vm-restart.sh` here; WindowServer takes the device about 75 s after the start (the
      wrangler's 60 s). `sudo sysctl debug.arcxe_metal=0` on the guest, or WindowServer's end, takes it all away;
      the marks are gone from the config after that one boot.
   0. **Since 0.16.0 the marks are not needed for this**: `desktop=1` in the config (`install.sh --desktop`) gives
      every boot the session. The marks remain for a single boot's experiment.
   4. **Begun (section 0): the real desktop on it.** Two logins by the owner on 2026-11-28; the first ended by a
      method Core Animation calls and the driver lacked (fixed), the second used for some minutes and called
      working. Still to do, with the session left running for hours: the same boot, and then a login at the VM's
      console (the owner's: this project does not type passwords; the console needs the USB keyboard of
      TEST-VM.md). Then what section 6.D lists:
      windows, video, the frameworks' programs, sustained load, logout and login again, presentation timing.
      Watch `/Library/Logs/DiagnosticReports`, WindowServer's process ID and the driver's `ArcXeMTL:` lines ("is
      not in this driver yet": two were seen at the login window, `newTiledTextureWithDescriptor:offset:bytesPerRow:`
      and `setResponsibleProcess:` on a buffer).
   5. **Done (0.15.1):** the pipe's counts while it runs (`sysctl -n debug.arcxe_agdc > /dev/null; ioreg -r -c
      ArcXe -d 1 | grep ArcXePipe`), and why transactions fail: the seven at each session's start are
      `FailedUnknownSet`. Open: which set bit it is (gamma table, colour matrix, scaler: the block's mask is not
      logged) and whether CoreDisplay then does that work itself, as the reading of section 9 expects, or the
      picture lacks it; and the one dropped message of the first session.
   6. The 60 s at boot (section 0): give the wrangler what it publishes the emulated adapter's record on, or keep
      the record from being made. Read first; candidates: the holder as an `IOAccelerator` without Metal's
      properties, or the wrangler's `gpuw`/`ngpuw` boot arguments, whose bits are not decoded.
   7. The shutdown panic (section 0): whether it comes with the card brought up, with ArcXe loaded at all, or
      without either; `kdp=1` is configured and a debugger could look at the CPU that does not answer.
   8. Not part of this: a picture on the card's own outputs. In the VM nothing lights them; that is mode setting
      (DEVELOPMENT.md, "What is left", item 7), for which the Linux VM (100) on the same card is now a reference at hand.

## 7. Build and test commands

From the local project root:

```bash
cd <project>
./tests/run.sh
./build/build_kexts.sh
```

Build ANV after changing `anv/arcxe/`:

```bash
./build/build_anv.sh out/mesa-src/mesa out/mesa-toolchain out/anv-release
```

Build a Metal bundle:

```bash
TRANSLATOR=out/translator/libnvmtl_translate.dylib \
  ./build/build_metal.sh out/anv-release/libvulkan_intel.dylib out/metal-next out/mesa-src/mesa
```

Build Metal tests:

```bash
./build/build_metal_tests.sh out/metal-next-tests
```

On the test machine, before installation:

```bash
cd ~/arcxe
./build/build_kexts.sh
./tests/run.sh
sudo -n package/install.sh --dry
```

Install only after the dry run succeeds:

```bash
sudo -n package/install.sh
sudo -n package/install_metal.sh --bundle out/metal-next/ArcXeMTLDriver.bundle
```

Manual pipe regression:

```bash
tests/metal/run_pipe.sh out/metal/arcxe-metal out/arcxe-client off
tests/metal/run_pipe.sh out/metal/arcxe-metal out/arcxe-client agdc 10
tests/metal/run_pipe.sh out/metal/arcxe-metal out/arcxe-client pipe 60
```

No-copy regression (small, large, untouched, read-only; 22 checks in `blit`):

```bash
tests/metal/publish_desktop.sh 60 out/arcxe-client \
  out/metal-next-tests/arcxe-metal --only blit --sub buf.nocopy
```

The boot session's lifecycle, rehearsed without WindowServer (as the user on the PC; about 3 minutes; puts the config
back to `level=2 auto=0`):

```bash
cc -O1 -Wall tools/arcxe-rehearse.c -framework IOKit -framework CoreFoundation -o out/arcxe-rehearse
tests/metal/run_lifecycle.sh out/arcxe-rehearse            # or: ... early reconnect others kill close
```

Results of this session on 0.14.0, on the A750: host model 101,563 checks here and 101,799 there (real
firmware), 0 failed; kext and kernel-collection dry run; `arcxe-client` 56, `--anv` 72 (three at once 68 each),
`arcxe-vk` 126; `run_pipe.sh` off, agdc 10, pipe 60 (154 checks, 300 transactions at 8.27 ms) all passed; the
no-copy tests 22 checks, 0 failed; `run_lifecycle.sh` all scenarios passed (the first run's five failures were
the script's own checks, the sixth was the `ArcXeBootSession` report lagging, fixed in source). WindowServer was
the same process throughout.

Useful state/log queries (note `/usr/bin/log`):

```bash
ioreg -r -c ArcXe -d 1
ioreg -r -c ArcXeAccelerator -d 1
ioreg -r -c ArcXeGraphicsDeviceControl -d 1
/usr/bin/log show --last 5m --style compact \
  --predicate 'eventMessage CONTAINS "ArcXeMTL"'
/usr/bin/log show --last 5m --style compact \
  --predicate 'process == "WindowServer"'
```

## 8. Recovery and safety

The machine has had boot hangs unrelated to a proven driver stage, so check `/Library/ArcXe/trace.log` before assuming
an ArcXe regression. A `== begin` without a following end shows the interrupted step.

Safe boot choices:

- `-arcxeoff` in OpenCore boot arguments prevents ArcXe attaching.
- Safe mode (`-x`) prevents third-party kexts from starting.
- `level=0` disables the driver; `level=2`, `auto=0` leaves it idle and does not publish the experimental service.

The config's one-shot marks are consumed before publication:

- `metal-at-boot`
- `windowserver-at-boot`
- `pipe-at-boot`

Do not set them as persistent defaults. Do not change OpenCore, SIP, AMFI, sandbox profiles or library-validation
settings without the owner's explicit decision. The existing AMFI-related boot arguments were chosen by the owner;
they are not something this project should silently modify.

`package/install.sh` creates backups under `/Library/ArcXe/backup/<timestamp>/` and test-builds the kernel collection
before replacement.

Withdrawal works on 0.14.0 with live clients (rehearsed): `sudo sysctl debug.arcxe_metal=0` ends a boot session
and takes the AGDC object and the accelerator away; `debug.arcxe_agdc=0` takes the session's pipe only. A dead
session WindowServer withdraws everything by itself, and the next WindowServer is admitted to nothing. A reboot is
no longer the only way back, but it remains the last one: the marks are consumed before anything is published.

## 9. Diagnostic artifacts in the workspace

Useful files under `out/` of the development Mac's checkout (`out/` is not in the repository):

- `WindowServer-stage3.ips`: early WindowServer failure after read-only host-memory imports were still missing.
- `WindowServer-stage4.spin`: userspace watchdog stackshot containing the ArcXe client-close/metalReset path.
- `Kernel-stage4.panic`: watchdog panic from the same failed lifecycle experiment.
- `ArcXe-0.13.0`: the kext used to symbolicate those offsets.
- `ArcXe-0.13.0.symbols`: symbol table used for that resolution.
- `SystemKernelExtensions.kc`, `agdc-kc-info.txt`, `kc-symbols.txt`: inputs for the remaining AGDC analysis.
- `anv-proxy-build.log`: an earlier successful ANV proxy build record.
- `readings/coredisplay-iopresentment-2026-11-18/`: this session's readings of IOPresentment, CoreDisplay and
  the kernel's AGDC client (`iopresentment-notes.md`, `vendor-notes.md`, and the extracted listings they cite).
- `readings/ws-boot-0631.txt`: WindowServer's and the kernel's lines of the 0.13.1 boot experiment (06:33), the
  evidence for 5.1 and for the sandbox-refused marks connection.
- `readings/lifecycle1.out`: the first full `run_lifecycle.sh` run on 0.14.0.
- `readings/pipe-boot-2026-11-18-0926/`: the unified log of the 09:26 boot (the pipe ready, WindowServer gone
  within a second) and the kernel's lines of the 09:09 and 09:37 boots (the card gone from the bus); its README
  says what they do and do not show.

- `readings/vm-2026-11-28/`: the first session in the VM: the scripts' outputs as they were written there
  (`run_metal.out`, `run_parts.out`, `run_pipe_pipe.out`, `run_lifecycle*.out`, `run_metal_2.out` with the fixed
  bundle); the two shutdown panics from the serial log; `WindowServer-2026-11-28-093115.ips` and
  `pipe-boot-0930-ws208.log` (the first boot-pipe attempt: the assertion); `pipe-boot-0938-ws208.log` (the second:
  the Metal compositor's start); and four captures of the VM's screen taken on the host (`screen-*.png`, half
  size).

Intermediate tar archives and build directories from the experiments are also present. They are not final deliverables
and should not be treated as a clean release.

## 10. Final caution

The most important qualitative distinction is:

- The Metal renderer and the manual display pipe are separately well tested.
- WindowServer has really entered Metal mode.
- The boot session's lifecycle is fixed and rehearsed on the card, and since 2026-11-28 a real WindowServer has
  been through it: taken the grant, composited, been killed, and been followed by one on the software path.
- The integrated boot-time path has carried frames once (2026-11-28, in the VM: 6,813 of the login window). It
  could not with Apple's `IONDRVFramebuffer` on the display (CoreDisplay's vendor test), and it could not while
  the driver's device gave Metal no wrapper (`MTLCopyDeviceForRegistryID` nil: CoreDisplay's assertion).
- **A login window composited for two and a half minutes is not an accelerated desktop.** Nobody has logged in on
  it. Say what was seen, with its numbers, and nothing beyond.

Work from the observed call sequence and reports. Do not claim completion from object publication alone, and do not
start the larger IOAcceleratorFamily2/display-mode-setting projects before a simple copying-pipe desktop is stable.
The framebuffer of step 6.A is one fixed mode adopted from the firmware, not mode setting.
