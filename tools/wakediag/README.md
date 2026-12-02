# WakeDiag

A diagnostic kext, separate from the driver, that shows what wakes an AMD machine from sleep when macOS only
reports "Wake reason: ?". It reads the chipset's wake registers at four points of every sleep:

| point | when | context |
|---|---|---|
| pre-sleep | `IOPlatformSleepAction`, the last of them | thread |
| quiesce | `IOPlatformQuiesceAction`, right before the final S3 write | interrupts off, one CPU |
| active | `IOPlatformActiveAction`, first thing after the resume | interrupts off, one CPU |
| post-resume | `IOPlatformWakeAction`, the first of them | thread |

At each point it records:

- PM1 status and enable, and GPE0 status and enable, through the I/O ports named by the FCH's PMx60 and PMx68.
- The FCH SMI block's event, SCI and SMI status registers (ACPI MMIO 0xFED80200).
- The PMCSR of every PCI function: PME_Status, PME_En and the D-state.
- The Root Status of every PCIe root port: PME status and the requester ID.

PCI configuration is read through ECAM pages that are mapped before the sleep, so IOPCIFamily's shadowed config
reads are not used.

At quiesce and active it only copies registers into static memory. Two seconds after the wake, a thread call
writes the report:

- Lines starting `WakeDiag:` in the kernel log, which include what was pending as the machine slept, the GPEs set
  at the wake, and the FCH events mapped to those GPEs.
- The registry property `WakeDiag` (`LastReport`).

About 20 s after loading it also logs a baseline: the root ports, which devices can signal PME from D3cold, the
SCI map, and the registers while the machine is running.

It can also stop chosen PCI functions from waking the machine. The personality's `DisarmPME` lists their
registry names; it ships with XHC0 and XHC1, the CPU's USB controllers that woke the test PC. At each sleep's
quiesce point, after the snapshot, WakeDiag clears PME_En on those functions and clears their PME_Status. The
D-state is left as it is, and nothing is put back at the wake: IOPCIFamily sets PME_En again at the next sleep. An
empty array turns this off. While they are disarmed, a USB device on those controllers cannot wake the machine;
the power button and a scheduled wake still can.

It also checks which functions kept their power through the sleep. AER's Correctable Error Mask bits are sticky:
they survive a PCIe reset but not a power loss. At quiesce WakeDiag sets one clear mask bit, for a harmless error,
on every function that has AER. At the first point after the resume it reads the bit back and writes the original
value again. The report lists each function as "kept", "lost" or "unreadable". The PCIe specification also lets a
function without aux power clear these bits at a fundamental reset, so "lost" is strong evidence of a power loss,
not proof; "kept" means the function had power throughout.

At that first point it also records PM1_CNT, whose SLP_TYP shows the sleep state the firmware was asked for. And
it lists the functions whose Command register or bridge bus numbers came back as 0, meaning they were reset.

On anything other than an AMD CPU of family 10h or later with an FCH, it loads and does nothing.

```bash
tools/wakediag/build.sh                      # -> out/wakediag/WakeDiag.kext
```

```bash
sudo tools/wakediag/install.sh path/to/WakeDiag.kext
```

```bash
sudo tools/wakediag/install.sh --remove
```

Install and remove both rebuild the auxiliary kernel collection and keep the previous one as
`AuxiliaryKernelExtensions.kc.pre-wakediag`. Each takes effect at the next restart.

```bash
sudo log show --last 30m --predicate 'sender == "WakeDiag"' --style compact
```
