# The test machine: a Proxmox VM with the A750 passed through (since 2026-11-28)

> [!NOTE]
> **Who this is for:** maintainers who work on the project's own test machine. For anyone else it is a worked
> example of an Arc card passed through to a macOS guest on Proxmox: the size of BAR 2 set on the host, what the card
> and its display are in the guest, and how such a VM is started, reset and watched.

**Contents:** [Access](#access) · [The two VMs](#the-two-vms) · [On the host](#on-the-host) ·
[Starting, stopping, looking](#starting-stopping-looking) ·
[What the card and the display are in the guest](#what-the-card-and-the-display-are-in-the-guest)

The physical test PC had boots that died unpredictably (the card dropping off the PCI bus early in a boot).
Its owner moved the same system disk and the same Arc A750 into a virtual
machine on a Proxmox VE host: resets are repeatable, the kernel's serial output is kept, and the screen can be
captured from the host. macOS was not reinstalled. This page is what a session needs to work there. The owner's
migration notes are its source for everything this project did not find out itself; what the project found and
changed is marked *(project)*.

## Access

Key-based SSH from the development Mac, no password typed by anyone:

| | |
|---|---|
| Proxmox host | `ssh root@<pve-host>` (PVE 9.3, kernel 7.0.14-30-pve) |
| macOS guest | `ssh user@<macos-guest>` (DHCP on `en0`; `sudo -n` works). Allow about a minute after a start |
| Checkout on the guest | `~/arcxe`, built and tested there as before |
| Project on the development Mac | the checkout of this repository |

The real addresses and the user's name are not in the repository: `docs/LOCAL.md` and `tools/vm.local` on the
development Mac hold them (both untracked), and `tools/vm-restart.sh` reads the second.

Do not expose the guest to untrusted networks: it runs with the owner's AMFI and SIP relaxations.

## The two VMs

They share the one physical card. **Never run both at once.**

**VM 101, `macos26-a750-dev`: macOS 26.6.1 (25G76), Darwin 25.6.0.** q35 + OVMF, 8 cores, 16 GiB, virtio network,
console `vmware-svga`, the Samsung SATA SSD passed through whole (`sda1` EFI/OpenCore, `sda2` APFS), and:

```
hostpci0: 0000:05:00.0,pcie=1,rombar=0     Intel Arc A750 (8086:56a1 rev 08, Gunnir 1ef7:1573)
hostpci1: 0000:06:00.0,pcie=1              DG2 HDMI/DP audio (8086:4f90)
args: -cpu Haswell-noTSX,stepping=3 -device isa-applesmc,... -chardev socket,...,logfile=/var/log/qemu-server/macos101-serial.log,logappend=on -device isa-serial,...
```

`qm config 101` prints all of it. The AppleSMC device and the final `-cpu` override must stay (macOS refuses
"Haswell pre-C0 steppings"). OpenCore 1.0.7; SMBIOS, CPU stepping, AMFI settings and the early serial patches are
the owner's and are not to be changed casually. Boot arguments as migrated:

```
-amfipassbeta agdpmod=pikera -v -keepsyms=1 debug=0x14E amfi=0x80 amfi_get_out_of_my_way=0x1 serial=3 msgbuf=10485760 serialbaud=115200 kdp=1
```

Since 2026-11-28 09:18, with the owner's yes, ` arcxefb=2 gfxrst=4` is appended to them *(project)*: ArcXeFB's
switch for a console on another display adapter, and what WhateverGreen needs to leave a new framebuffer alone
(the configuration before is `/root/pve-mac-setup-backup/config.plist.pre-arcxefb-20261128` on the host, after it
`config.plist.arcxefb-20261128`; the EFI partition is edited from the host, with the VM stopped). `alcid=1`, which
the physical PC had, is not among them. Lilu, VirtualSMC, AMFIPass, WhateverGreen, AppleALC and RestrictEvents are
loaded; NootedRed was removed by the owner.

**VM 100, `a750-linux-test`: Alpine Linux 3.24.4, live, no disk**, serial console only (`vga: none`), the same two
functions passed through with the card's ROM. It is the reference: i915 initialises there, GuC and HuC load and
authenticate, `/dev/dri/card0` and `renderD128` appear. Stopped unless it is being used.

How it is driven *(project)*: with VM 101 stopped, `qm start 100`; its serial console is the socket
`/var/run/qemu-server/100.serial0` on the host (a few lines of Python that connect, send a line and print what
comes back are enough; log in as `root`, no password). i915 lights the monitor at boot (fbcon), so the display
engine can be read as Linux programs it: `/sys/kernel/debug/dri/0/i915_display_info`, `i915_vbt`,
`/sys/class/drm/card0-DP-2/edid`, and the registers themselves through `/dev/mem` at BAR 0
(`dd if=/dev/mem bs=4 skip=$(( (0x80000000 + 0x60000) / 4 )) count=8 | hexdump`), which this kernel allows.
`echo 0x1e > /sys/module/drm/parameters/debug` and blanking `fb0` gives i915's own account of a mode set.
`poweroff` on the console stops it. The readings of 2026-11-29 are in `out/readings/modeset-2026-11-29/`.

## On the host

- The card's functions are bound to `vfio-pci` (`/etc/modprobe.d/vfio.conf`, in the initramfs); the host's own
  console is not on the card.
- **BAR 2 must be 256 MiB before VM 101 starts** *(project)*. The host's firmware has Resizable BAR on and gives
  the card an 8 GiB BAR 2. macOS cannot place a BAR of 4 GiB or more: its PCI configurator takes the all-zero low
  half of the size mask for "no BAR" and then mistakes the upper half for a 16-byte BAR of its own (seen: `reg`
  lists a 16-byte range at register `0x1c`, QEMU shows BAR 2 at `0x8200000000000000`), so the driver had no
  window onto video memory ("BAR 2 (video memory) is not assigned"). QEMU hides the Resizable BAR capability from
  a guest, so OpenCore's `ResizeAppleGpuBars` cannot help; the size is set on the host, with both VMs stopped:

  ```bash
  /root/a750-bar2.sh 8
  ```

  (`8` = 256 MiB, the size the physical PC had and everything was proven on; `13` = 8 GiB gives the firmware's
  back.) It unbinds `vfio-pci`, writes `resource2_resize`, binds again. The size survives stopping and starting
  the VMs and is lost at a host reboot, so, with the owner's yes, **VM 101 has a hook script that runs it before
  every start**: `hookscript: local:snippets/a750-bar2-hook.sh` (`/var/lib/vz/snippets/`; the `local` storage got
  the `snippets` content type for it; the VM's definition before is `vm-101.conf.pre-hook-20261128` in the backup
  directory). A failure of the hook is logged (`journalctl -t a750-bar2`) and never keeps the VM from starting.
  `qm set 101 --delete hookscript` removes it. VM 100 has no hook: Linux takes whatever size is there.
- Backups of the migration: `/root/pve-mac-setup-backup` (the original EFI, `config.plist.kdp-nr` = the verified
  OpenCore configuration, both VM definitions, the removed NootedRed).

## Starting, stopping, looking

| | |
|---|---|
| Stop | in the guest: `sudo shutdown -h now`; the VM is `stopped` about 40 s later (`qm status 101`) |
| Start | on the host: `qm start 101`; SSH answers about 60 s later |
| **Restart** | **`tools/vm-restart.sh` on the development Mac** *(project)*: it does the two steps above and waits for SSH. It exists because macOS panicked at the very end of its own shutdown in 4 of 8 stops on 2026-11-28 (a restart at 09:04, power-offs at 09:25, 10:10 and 10:28): after every volume was unmounted, "NMIPI for unresponsive processor: TLB flush timeout", the backtrace in the boot collection, the same both times; with `debug=0x14E` the guest then waits for a debugger for good. The script powers the VM off from the host only when the serial log shows that the guest had finished unmounting. Not explained yet (`out/readings/vm-2026-11-28/*-panic-*-serial.txt`) |
| A guest that hangs | `qm stop 101` is a power cut: only when the guest is dead, and look at the serial log first. Then `qm start 101` |
| Serial log | `tail -f /var/log/qemu-server/macos101-serial.log` on the host: OpenCore's and XNU's lines of every boot, kept (115200 8N1; the socket is `/var/run/qemu-server/101.serial0`) |
| The screen | `printf 'screendump /tmp/vm101.ppm\n' \| qm monitor 101` on the host: what the emulated adapter shows, 2560 x 1600 |
| Single user | boot argument `-s` gives a root shell on the serial line; it is not in the normal configuration |

**Slow boots** *(project)*: on some boots (6 of 13 on 2026-11-28, with and without this project's kexts) the
kernel logs `busy timeout[0], (240s): 'C000'`, an ACPI processor node of the VM that stays busy, and WindowServer
waits those four minutes before it opens any display. The login window is then there about 310 s after the start
instead of 75 s. Not explained.

**The console's keyboard** *(project)*: the VM's definition gives it only QEMU's PS/2 keyboard, which macOS has no
driver for (the pointer is a USB tablet and works). Until the owner wants a USB keyboard in the definition, one is
hot-plugged after each start, on the host:

```bash
printf 'device_add usb-kbd,id=kbd0,bus=ehci.0,port=2\n' | qm monitor 101
```

`diskutil list` and `system_profiler SPDisplaysDataType` have blocked on this guest: do not call them without a
time limit. `df` and `ioreg` work. KDP is configured (`kdp=1`) and has not been tried.

## What the card and the display are in the guest

- PCI: the card is `GFX0` behind a QEMU root port (`PCI0/SE0@1C/IOPP/GFX0@0`), not behind the physical
  `PEG0/PEGP` switch; BAR 0 16 MiB, BAR 2 256 MiB (after the step above), one MSI. There is no guest IOMMU: the
  guest-physical addresses the driver hands the card are translated by the host's (all guest memory is pinned for
  VFIO), so `DisableIoMapper`'s premise holds.
- **No firmware lit the card** (`rombar=0`, and the reset VFIO gives it at each start): the driver reads "no pipe
  is running". WOPCM is found locked all the same (the host's firmware did that at power-on).
- **The boot console and the desktop are on the emulated adapter**, QEMU's VMware SVGA (`15ad:0405`, `S08@1`): a
  2560 x 1600 raster of 32 bits in that adapter's BAR 1 (`0x80000000`, 16 MiB), which QEMU shows as it is
  written. As migrated, Apple's `IONDRVFramebuffer` (`.Display_boot`) drove it and a second, inert one sat on the
  card ("GFX0: Not usable"). With `arcxefb=2` and ArcXeFB installed (now), `ArcXeIntelFramebuffer` on the card
  publishes that raster and `ArcXeConsoleHolder` holds the adapter; the login window then appears about 75 s after
  a start, because WindowServer waits 60 s for the GPU wrangler to publish the emulated adapter, which it never
  does.
- **A monitor is on the card's DisplayPort B** *(project, 2026-11-29)*: a 2560 x 1440 panel, up to 250 Hz,
  DisplayPort 1.4, on the board's second port (Linux's `DP-2`). The board's configuration table has every
  port's lanes reversed. Since ArcXe 0.17.0 the driver lights it itself:
  the guest's `/Library/ArcXe/config` has `display=1` and `display-mirror=1`, so from 17 s into a boot the
  monitor shows the emulated adapter's screen (the configuration before is `config.pre-display-20261129`
  beside it). Nobody has yet said what that monitor shows; the driver's own check says the stream arrives.
  **The host reset itself twice that morning** (11:00 with that running, 11:04 with both VMs stopped; no cause
  in any log; the owner puts it down to heat in a cramped case, since opened up), and afterwards did not see
  the guest's SSD on its SATA port.

What ran there on 2026-11-28 is in
[HOW-IT-WORKS.md](HOW-IT-WORKS.md#in-the-virtual-machine-the-first-composited-frames-2026-11-28).
