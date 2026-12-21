# ArcXe documentation

Complete index of ArcXe's documentation. New users should start with the main [README](../README.md).

| Document | Audience | Contents |
|---|---|---|
| [README.md](../README.md) | Everyone | Capabilities, limitations, security trade-offs, requirements, installation, troubleshooting |
| [CONTRIBUTING.md](../CONTRIBUTING.md) | Testers & contributors | How to submit test reports, open testing gaps, contributor conventions |
| [DEVELOPMENT.md](DEVELOPMENT.md) | Maintainers | Repository map, build & test commands, complete configuration reference, remaining work |
| [RECORD.md](RECORD.md) | Maintainers & reviewers | Verification matrix, Metal feature coverage, macOS vs. Linux benchmarks |
| [HOW-IT-WORKS.md](HOW-IT-WORKS.md) | Systems engineers | Architecture & internals ([reading paths](HOW-IT-WORKS.md#reading-paths) by subsystem) |
| [TEST-VM.md](TEST-VM.md) | Maintainers | Proxmox VE GPU-passthrough VM configuration and BAR2 resize workflow |

## Quick lookup

| Looking for | Document |
|---|---|
| OpenCore settings & boot arguments | [README — Requirements](../README.md#requirements) |
| Installer flags & allowlist | [README — Install](../README.md#install) |
| Display keys (`display-*`) | [README — Display settings](../README.md#display-settings) |
| Complete `/Library/ArcXe/config` & `sysctl` reference | [DEVELOPMENT.md — Configuration reference](DEVELOPMENT.md#configuration-reference) |
| Repository directory & file map | [DEVELOPMENT.md — Repository map](DEVELOPMENT.md#repository-map) |
| Building Mesa ANV, translator, VideoToolbox, Metal | [DEVELOPMENT.md — Build and test](DEVELOPMENT.md#build-and-test) |
| Verification results & benchmarks | [RECORD.md](RECORD.md) |
| Metal loader, Metal 3 & sandboxing internals | [HOW-IT-WORKS.md — Metal](HOW-IT-WORKS.md#8-metal-the-accelerator-service-and-the-driver-bundle) |
| SIP & AMFI security analysis | [HOW-IT-WORKS.md — The security question](HOW-IT-WORKS.md#the-security-question) |
| Remaining engineering gaps | [DEVELOPMENT.md — Remaining engineering work](DEVELOPMENT.md#remaining-engineering-work) |

## Gallery

| Image | Description |
|---|---|
| [first-triangle-a750.png](first-triangle-a750.png) | First triangle rendered by Mesa ANV on an Arc A750 and read back from VRAM |
| [first-metal-triangle-a750.png](first-metal-triangle-a750.png) | Same triangle rendered through `ArcXeMTLDriver.bundle` and Metal |

## Upstream shader translator documentation

`translator/` contains `metal2vulkan` (LGPL-3.0-or-later) with project fixes. Its upstream documentation is kept intact:

| Document | Contents |
|---|---|
| [translator/translator/README.md](../translator/translator/README.md) | Capabilities, build instructions, and usage |
| [ARCHITECTURE.md](../translator/translator/docs/ARCHITECTURE.md) · [HOWTO.md](../translator/translator/docs/HOWTO.md) · [REFLECTION.md](../translator/translator/docs/REFLECTION.md) | Internal design, usage guide, and reflection output format |

## Licences

[LICENSE](../LICENSE) (MIT) · [NOTICE](../NOTICE) (attribution and translator modifications) · [licenses/](../licenses) (Mesa, LGPL-3.0, GPL-3.0, and Rust crate notices).
