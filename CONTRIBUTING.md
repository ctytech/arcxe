# Contributing to ArcXe

ArcXe is verified on Intel Arc A750 hardware running macOS 26. Reports from other DG2 cards, motherboards, monitor combinations, and workloads—whether they succeed or fail—are the most valuable contributions.

**Contents:** [Reporting a test result](#reporting-a-test-result) · [What needs testing](#what-needs-testing) · [Changes to the code](#changes-to-the-code)

## Reporting a test result

> [!CAUTION]
> Read [What it does to your system's security](README.md#what-it-does-to-your-systems-security) first, and test on a dedicated machine or virtual machine.

1. Install and verify using the README instructions ([Install](README.md#install), [Check that it works](README.md#check-that-it-works)).
2. Collect diagnostic output:

   ```bash
   tools/arcxe-report.sh > ~/arcxe-report.txt
   sw_vers
   cat /Library/ArcXe/config
   ```

   If WindowServer restarted back to the login window, include the newest `WindowServer` crash report from `/Library/Logs/DiagnosticReports`. If the machine hung during boot, include the last lines of `/Library/ArcXe/trace.log`.

3. Open a [new test report](https://github.com/ctytech/arcxe/issues/new?template=test-report.yml) specifying your GPU model, macOS build, OpenCore configuration, installed flags, and observed behavior.

> [!IMPORTANT]
> **Review your report before posting.** `arcxe-report.sh` captures boot arguments, kernel logs, and running process names. Remove any private identifiers before uploading.

Be explicit about what you observed and how you verified it (for example: "`BootSet=M`, dual monitors at 2560×1440@144 Hz, worked in apps for 2 hours" rather than "it works"). Note whether you inspected the screen visually.

## What needs testing

| Area | Current gap |
|---|---|
| **Other DG2 cards** | A770, A580, A380, A310, Arc Pro, and mobile SKUs are matched by PCI ID but untested on hardware |
| **Motherboards & CPUs** | Desktop acceleration is verified on one Ryzen 5 4500 PC and one Proxmox host |
| **macOS 15** | Accepted by kext version checks, untested on hardware |
| **Multi-monitor HDMI + DP** | Hot-plug with physical cable pulls (especially HDMI), 3–4 monitor long sessions, and 10-bit framebuffer (`arcxefb10bit=1`) |
| **Daily-driver apps (`--apps --all`)** | Broad visual verification across native apps, editors, CAD/3D software, and games |
| **WebKit (`--webkit`)** | Safari, Mail, and real-world web pages beyond headless test views |
| **Metal 3 applications** | Third-party apps exercising tessellation, mesh shaders, ray queries, and function tables |
| **Sleep & wake** | Extended sleeps, hibernation, and sleep while active GPU/video workloads are running |
| **VideoToolbox** | Safari, QuickTime Player, AVFoundation export, screen recording, H.265 alpha, Dolby Vision, and non-HuC fallback |

## Changes to the code

Run the host test suite and build both kexts before submitting changes:

```bash
tests/run.sh
build/build_kexts.sh
```

- `tests/run.sh` runs **484,448 checks** on the simulated DG2 card in about 30 seconds with no GPU required.
- `build/build_kexts.sh` compiles `ArcXe.kext` and `ArcXeFB.kext` for `x86_64`.

For Mesa ANV, the shader translator, VideoToolbox, the Metal bundle, and hardware tests, see [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#build-and-test).

### Project conventions

- **`kexts/ArcXe/core/` mirrors Linux `xe` file by file.** Keep file layout and naming aligned so changes diff cleanly against upstream Linux `xe`.
- **`vendor/linux/` is unmodified.** Sync only via `build/sync_linux_headers.sh` (`vendor/linux/SHA256SUMS`).
- **`translator/` is LGPL-3.0-or-later.** Record every modification in `NOTICE` with the files touched.
- **No private data** in code, docs, or commit messages (no local IP addresses, hostnames, usernames, or email addresses).
- **Documentation style:** Write in the present tense describing current behavior and verified facts only. Do not include dates, timestamps, or historical version descriptions. Preserve headings quoted by scripts (`Install`, `Programs on the card`, `What it does to your system's security`, `Reporting a test result`, `A browser`).
- **Commit messages:** Subject format `<Area>: <what is now true>`, where `<Area>` is one of `Core`, `ArcXe`, `ArcXeFB`, `Metal`, `Mesa`, `Translator`, `Tools`, `Tests`, `Scripts`, `Docs`. Include verification results in the body (or state what requires hardware).
- **Licensing:** Contributions follow the license of the modified file (MIT, or LGPL-3.0-or-later under `translator/`).
