# ArcXe documentation

Every document of the project, who it is for and what is in it. Start with the project's
[README](../README.md) if you have not read it.

| Document | For | What is in it |
|---|---|---|
| [README](../README.md) | everyone | What works and what does not, what it does to a system's security, requirements, installing, checking, what to do when something goes wrong |
| [CHANGELOG.md](../CHANGELOG.md) | everyone | What each release added, and its kext and bundle versions |
| [CONTRIBUTING.md](../CONTRIBUTING.md) | testers, contributors | How to report a test result, what has not been tried, the conventions for changes |
| [DEVELOPMENT.md](DEVELOPMENT.md) | maintainers | The file map, building and testing every piece, installing from a checkout, every setting of the config file, what is left |
| [RECORD.md](RECORD.md) | maintainers, reviewers | The development record: each piece's state and how it was checked, what the card showed at each level, the conformance and Metal results |
| [HOW-IT-WORKS.md](HOW-IT-WORKS.md) | developers of similar projects, maintainers | The design, and what was read in macOS to get here; [reading paths](HOW-IT-WORKS.md#reading-paths) by subject |
| [TEST-VM.md](TEST-VM.md) | maintainers | The virtual machine the driver is developed in: Proxmox, the A750 passed through |

## Where to find

| Looking for | It is in |
|---|---|
| The OpenCore settings and boot arguments | [README, Requirements](../README.md#requirements) |
| The installer's options | [README, Install](../README.md#install) |
| The display settings (`display-…`) | [README, Display settings](../README.md#display-settings) |
| Every key of `/Library/ArcXe/config` | [DEVELOPMENT.md, Running it](DEVELOPMENT.md#running-it) |
| What each file of the repository is | [DEVELOPMENT.md, How it is put together](DEVELOPMENT.md#how-it-is-put-together) |
| Building Mesa, the translator and the Metal driver | [DEVELOPMENT.md, Build and test](DEVELOPMENT.md#build-and-test) |
| The conformance tests' result | [RECORD.md](RECORD.md#what-the-conformance-tests-showed), and [HOW-IT-WORKS.md, section 7](HOW-IT-WORKS.md#7-khronoss-conformance-tests-on-the-card) |
| How Metal finds and loads the driver | [HOW-IT-WORKS.md, section 8](HOW-IT-WORKS.md#how-metal-finds-and-loads-a-driver) |
| What relaxing SIP and AMFI means | [HOW-IT-WORKS.md, The security question](HOW-IT-WORKS.md#the-security-question) |
| What is still to be done | [DEVELOPMENT.md, What is left](DEVELOPMENT.md#what-is-left) |

## Pictures

| Picture | What it shows |
|---|---|
| [first-triangle-a750.png](first-triangle-a750.png) | The first triangle Mesa's Vulkan driver drew on the A750, as read back from the card ([RECORD.md](RECORD.md#what-the-card-showed-with-mesas-vulkan-driver)) |
| [first-metal-triangle-a750.png](first-metal-triangle-a750.png) | The same triangle drawn through Metal ([RECORD.md](RECORD.md#what-the-card-showed-with-metal)) |

## The shader translator's own documents

`translator/` is metal2vulkan (LGPL-3.0-or-later) with this project's changes. Its documents are upstream's, kept as
they came; some of their links lead to files of its own repository that are not here.

| Document | What is in it |
|---|---|
| [translator/translator/README.md](../translator/translator/README.md) | What the translator provides, how to build and use it |
| [ARCHITECTURE.md](../translator/translator/docs/ARCHITECTURE.md), [HOWTO.md](../translator/translator/docs/HOWTO.md), [REFLECTION.md](../translator/translator/docs/REFLECTION.md) | Its design, how to use it, the reflection data it writes |

## Licences

[LICENSE](../LICENSE) (MIT), [NOTICE](../NOTICE) (what is whose, and the record of changes to the translator), and
[licenses/](../licenses) (Mesa's licence, the translator's LGPL-3.0 and GPL-3.0, the Rust crates it is built with).
