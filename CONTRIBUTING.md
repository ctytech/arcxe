# Contributing to ArcXe

ArcXe has run on one model of card, an Arc A750, in a virtual machine and on two PCs. What it does anywhere else is
not known, so the most useful thing you can send is a test result: one that went well tells as much as one that
did not.

**Contents:** [Reporting a test result](#reporting-a-test-result) · [What has not been tried](#what-has-not-been-tried)
· [Changes to the code](#changes-to-the-code)

## Reporting a test result

> [!CAUTION]
> Read the README's [What it does to your system's security](README.md#what-it-does-to-your-systems-security) first,
> and test on a machine or a virtual machine kept for this.

1. Install and check it as the README says ([Install](README.md#install),
   [Check that it works](README.md#check-that-it-works)).
2. Collect what the driver and macOS say:

   ```bash
   tools/arcxe-report.sh > ~/arcxe-report.txt
   ```

   ```bash
   sw_vers
   ```

   ```bash
   cat /Library/ArcXe/config
   ```

   If WindowServer ended (the screen went back to the login window), the newest `WindowServer` report in
   `/Library/Logs/DiagnosticReports` says why. If the machine hung at boot, the last lines of
   `/Library/ArcXe/trace.log` say at which step.
3. Open an issue with the **Test report** form:
   [new test report](https://github.com/ctytech/arcxe/issues/new?template=test-report.yml). It asks for the card,
   the release, macOS, the machine, OpenCore, what you installed, and what you saw.

> [!IMPORTANT]
> **Read what you paste before you post it.** The report holds your boot arguments, the kernel's log lines of this
> boot and the names of the processes that opened the card. Take out anything you do not want to be public.

Say what you did and what you saw, and how you know: "the desktop composited on the card for an hour (`BootSet=M`,
and I worked in it)" says more than "it works". If you looked at the screen, say so; if you did not, say that too.

## What has not been tried

| What | Where things stand |
|---|---|
| Other DG2 cards: A770, A580, A380, A310, the mobile parts | Matched by their IDs; nothing else is known about them |
| Other machines: boards, firmwares, processors | The desktop has run in one virtual machine and on one PC (a Ryzen 5 4500) |
| macOS 15 | Accepted by the kexts, never run |
| Monitors | DisplayPort monitors of 2560 x 1440 and one HDMI monitor of 1920 x 1080, for minutes |
| Programs with every program on the card (`--apps --all`) | Started and watched for minutes; nobody has worked in them or compared their windows with anything |
| Safari, Mail and pages from the web with `--webkit` | One test program's web view, for seconds |
| Sleep | A handful of sleeps of up to three minutes on one PC |
| Longer sessions | The longest desktop session so far is about an hour |

## Changes to the code

Build and test what you change before you send it:

```bash
tests/run.sh
```

```bash
build/build_kexts.sh
```

The first runs the kext's core on a model of the card (about 100,000 checks, a minute, no card needed); the second
builds both kexts. Mesa, the translator and the Metal driver, and the tests on a card, are in
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md#build-and-test).

The project's conventions:

- **`kexts/ArcXe/core/` follows Linux `xe` (v6.12) file by file.** Keep it so, so that each file still reads against
  the Linux file it follows.
- **`vendor/linux/` is Linux's headers byte for byte** (`build/sync_linux_headers.sh`, `vendor/linux/SHA256SUMS`);
  it is not edited.
- **`translator/` is LGPL-3.0-or-later.** A change to it is listed in `NOTICE` with its date and the files it
  touches.
- **No private values** in a file or a commit message: addresses on a local network, host and user names, email
  addresses.
- **Documents** say what was checked and nothing more, in plain words, with the numbers: a test on a card says on
  which machine and for how long. A dated record ([docs/RECORD.md](docs/RECORD.md), the dated notes) is corrected
  with `(Corrected <date>: ...)` where it stands, never rewritten. Scripts quote some section names of the README
  ("Install", "Programs on the card", "What it does to your system's security"): keep those headings.
- **Commit messages**: a subject `<Area>: <what is now true>`, with the area one of Core, ArcXe, ArcXeFB, Metal,
  Mesa, Translator, Tools, Tests, Scripts, Docs; a body that says what was wrong, what changed and how it was
  checked, with numbers ("tests/run.sh: 104,181 checks, none failed"), or what could not be checked without the
  card.
- **Licence**: a change to a file is under that file's licence: MIT, or LGPL-3.0-or-later in `translator/`.
