# Proxmox VE GPU-passthrough test setup

> [!NOTE]
> A worked example of passing an Intel Arc A750 (DG2) through to a macOS 26 guest and a Linux reference guest on Proxmox VE. It documents host-side BAR2 resizing, VM topology, boot arguments, and repeatable restart handling.

**Contents:** [Access](#access) · [VM topology](#vm-topology) · [Host configuration](#host-configuration) · [Lifecycle & debugging](#lifecycle-and-debugging) · [Guest PCI & display layout](#guest-pci-and-display-layout)

## Access

Key-based SSH access is used from the development Mac:

| Target | Connection |
|---|---|
| **Proxmox host** | `ssh root@<pve-host>` (PVE 9.3) |
| **macOS guest** | `ssh user@<macos-guest>` (DHCP on `en0`; allow ~60 s after VM start) |
| **Guest checkout** | `~/arcxe` |

Actual host addresses and usernames live in untracked local files (`docs/LOCAL.md` and `tools/vm.local`, read by `tools/vm-restart.sh`). Do not expose the macOS guest to untrusted networks; it runs with relaxed SIP and AMFI settings.

## VM topology

Both VMs pass through the same physical GPU. **Never run both VMs simultaneously.**

| VM | OS | Console | Purpose |
|---|---|---|---|
| **VM 101** (`macos26-a750-dev`) | macOS 26 (OpenCore, q35 + OVMF, 8 cores, 16 GiB RAM, virtio net, passed-through SATA SSD) | `vmware-svga` (2560×1600) | Primary macOS driver testing and desktop compositing |
| **VM 100** (`a750-linux-test`) | Live Alpine Linux (no disk) | Serial (`vga: none`) | Reference `i915` environment for GuC/HuC, EDID, and display register reads |

### VM 101 passthrough & OpenCore configuration

```text
hostpci0: 0000:05:00.0,pcie=1,rombar=0     Intel Arc A750 (8086:56a1 rev 08)
hostpci1: 0000:06:00.0,pcie=1              DG2 HDMI/DP audio (8086:4f90)
args: -cpu Haswell-noTSX,stepping=3 -device isa-applesmc,... -chardev socket,...,logfile=/var/log/qemu-server/macos101-serial.log,logappend=on -device isa-serial,...
```

Keep the `isa-applesmc` device and `-cpu` stepping override intact (macOS rejects pre-C0 Haswell steppings). Relevant guest boot arguments:

```text
-amfipassbeta agdpmod=pikera -v -keepsyms=1 debug=0x14E amfi=0x80 amfi_get_out_of_my_way=0x1 serial=3 msgbuf=10485760 serialbaud=115200 kdp=1 arcxefb=2 gfxrst=4
```

- `arcxefb=2` instructs `ArcXeFB.kext` to adopt the emulated adapter's boot console.
- `gfxrst=4` prevents WhateverGreen from interfering with the adopted framebuffer.
- Loaded kexts: Lilu, VirtualSMC, AMFIPass, WhateverGreen, AppleALC, RestrictEvents. (Edit the EFI partition from the host only while VM 101 is stopped, keeping a backup copy such as `config.plist.bak`.)

### VM 100 Linux reference

With VM 101 stopped, start VM 100 (`qm start 100`) and attach to its serial socket `/var/run/qemu-server/100.serial0` (`root`, no password). `i915` initializes the GPU, loads GuC/HuC, and exposes:

- `/sys/kernel/debug/dri/0/i915_display_info` and `i915_vbt`
- `/sys/class/drm/card0-DP-2/edid`
- Direct BAR0 register inspection via `/dev/mem`
- DRM mode-set trace logging via `echo 0x1e > /sys/module/drm/parameters/debug`

Stop VM 100 with `poweroff` on its console before restarting VM 101.

## Host configuration

1. **Bind the GPU to `vfio-pci`** in `/etc/modprobe.d/vfio.conf` (included in the host initramfs) so the host does not claim the card.
2. **Resize BAR2 to 256 MiB before starting VM 101.**
   When host firmware enables Resizable BAR, the card advertises an 8 GiB BAR2. macOS's PCI configurator cannot place a BAR ≥ 4 GiB, and QEMU hides the Resizable BAR capability from the guest (so OpenCore's `ResizeAppleGpuBars` has no effect). Resize on the host while both VMs are stopped:

   ```bash
   /root/a750-bar2.sh 8
   ```

   (`8` sets 256 MiB; `13` restores 8 GiB.) The script unbinds `vfio-pci`, writes `resource2_resize`, and rebinds. Because the setting resets on host reboot, VM 101 invokes it automatically via a Proxmox hook script:

   ```text
   hookscript: local:snippets/a750-bar2-hook.sh
   ```

   Hook failures are logged under `journalctl -t a750-bar2` and do not block VM startup. VM 100 requires no hook because Linux handles full 8 GiB BAR2 sizing. Keep backups of host configs (e.g., `vm-101.conf.bak`) before editing.

## Lifecycle and debugging

| Action | Command / note |
|---|---|
| **Stop** | Inside macOS: `sudo shutdown -h now` (VM reports `stopped` in ~40 s) |
| **Start** | On host: `qm start 101` (SSH responds in ~60 s) |
| **Restart** | Run `tools/vm-restart.sh` from the development Mac (handles clean shutdown, watches serial log for unmount completion, restarts, waits for SSH) |
| **Hard reset** | `qm stop 101` (use only when hung; inspect serial log first) |
| **Serial log** | `tail -f /var/log/qemu-server/macos101-serial.log` (socket `/var/run/qemu-server/101.serial0`, 115200 8N1) |
| **Console screenshot** | `printf 'screendump /tmp/vm101.ppm\n' \| qm monitor 101` (captures the 2560×1600 `vmware-svga` console) |
| **Single-user shell** | Append `-s` to boot arguments for a serial root shell |

> [!TIP]
> **Avoid `diskutil list` and `system_profiler SPDisplaysDataType` without timeouts** on the VM—both can hang. Use `df` and `ioreg` instead.

- **Slow boots:** On some VM boots, macOS logs `busy timeout[0], (240s): 'C000'` against an ACPI processor node, delaying WindowServer startup by four minutes (~310 s total instead of ~75 s).
- **Console keyboard:** QEMU's default PS/2 keyboard has no macOS driver (the USB tablet pointer works). Hot-plug a USB keyboard when console input is needed:

  ```bash
  printf 'device_add usb-kbd,id=kbd0,bus=ehci.0,port=2\n' | qm monitor 101
  ```

- **Shutdown panics:** `tools/vm-restart.sh` mitigates intermittent shutdown `TLB flush timeout` NMI panics by powering the guest down from the host as soon as the serial log confirms all volumes are unmounted.

## Guest PCI and display layout

- **PCI placement:** `GFX0` sits behind a QEMU root port (`PCI0/SE0@1C/IOPP/GFX0@0`) with 16 MiB BAR0, 256 MiB BAR2, and 1 MSI vector. There is no guest IOMMU; VFIO pins all guest memory so guest-physical addresses are valid for card DMA (matching `DisableIoMapper = true`).
- **Firmware state:** With `rombar=0`, no GOP firmware lights the card at boot ("no pipe is running"), though WOPCM is locked by host firmware.
- **Emulated boot console:** QEMU's `vmware-svga` (`15ad:0405`, `S08@1`) provides a 2560×1600 32-bit framebuffer in its BAR1. With `arcxefb=2`, `ArcXeIntelFramebuffer` publishes that raster on `GFX0` while `ArcXeConsoleHolder` holds the emulated adapter. WindowServer waits ~60 s for the emulated adapter before bringing up the login window.
- **Physical DisplayPort mirror:** The guest's `/Library/ArcXe/config` sets `display=1` and `display-mirror=1`, allowing ArcXe to light the attached DisplayPort monitor (`DP-2`, 2560×1440 up to 250 Hz) and mirror the VM console onto it.
