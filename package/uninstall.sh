#!/bin/bash
# Removes ArcXe.kext and ArcXeFB.kext, rebuilds the Auxiliary Kernel Collection without them, and removes the
# firmware and the Metal driver bundle. Usage: sudo package/uninstall.sh [--keep-firmware]
#
# /Library/ArcXe/backup (what install.sh replaced) is left where it is; delete it yourself when you no longer want it.
# The bring-up trace and the level file are removed.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
KEEPFW=0; [ "${1:-}" = --keep-firmware ] && KEEPFW=1
EXT=/Library/Extensions
KC=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
KB=/System/Library/KernelCollections/BootKernelExtensions.kc
KS=/System/Library/KernelCollections/SystemKernelExtensions.kc
K=/System/Library/Kernels/kernel

die() { echo "uninstall: $*" >&2; exit 1; }
[ "$(id -u)" -eq 0 ] || die "run with sudo"
csrutil status 2>/dev/null | grep -q "Filesystem Protections: enabled\|status: enabled" && \
    die "System Integrity Protection is on, so /Library/Extensions cannot be changed. Boot with -arcxeoff instead: the driver then leaves the card alone"

T=$(mktemp -d) || die "no temporary directory"
trap 'rm -rf "${T:?}"' EXIT
KARG=(--allow-missing-kdk); [ -f "$K" ] && KARG+=(--kernel "$K")

# What stays: every other third-party kext. Their collection is built first; only then is anything removed.
mkdir -p "$T/repo"; others=0
for e in "$EXT"/*.kext; do
    [ -d "$e" ] || continue
    case "$(basename "$e")" in ArcXe.kext|ArcXeFB.kext) continue ;; esac
    ditto "$e" "$T/repo/$(basename "$e")"; others=$((others + 1))
done
if [ $others -gt 0 ]; then
    chown -R root:wheel "$T/repo"; chmod -R go-w "$T/repo"
    kmutil create -n aux --volume-root / "${KARG[@]}" -B "$KB" -S "$KS" --repository "$T/repo" -A "$T/aux.kc" -z > "$T/kmutil.log" 2>&1 \
        || { tail -25 "$T/kmutil.log"; die "could not build the collection of the remaining kexts; nothing was changed"; }
    kmutil inspect -a x86_64 -A "$T/aux.kc" 2>/dev/null | grep -q "com\.arcxe\.driver" && die "the rebuilt collection still holds the driver; nothing was changed"
fi

rm -rf /Library/Extensions/ArcXe.kext /Library/Extensions/ArcXeFB.kext
if [ $others -gt 0 ]; then
    cp "$T/aux.kc" "$KC.arcxe-new" && mv "$KC.arcxe-new" "$KC" || die "the kexts are removed but the kernel collection could not be replaced; run package/install.sh's kmutil command by hand or reinstall"
else
    rm -f "$KC"
fi
[ $KEEPFW -eq 1 ] || rm -rf /Library/ArcXe/firmware
# the Metal driver bundle and the list of processes that may use it (package/install_metal.sh); with --webkit the
# bundle is in CoreTypes' folder and /Library/GPUBundles has a link to it (removed as a link, not followed)
rm -rf /Library/GPUBundles/ArcXeMTLDriver.bundle /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/ArcXe
rm -f /Library/ArcXe/trace.log /Library/ArcXe/config /Library/ArcXe/metal-allow /Library/ArcXe/desktop-guard /Library/GPUBundles/ArcXeMTLDriver.allow
echo "uninstall: done. Remove arcxefb= (and gfxrst=4, if you added it for this) from OpenCore's boot-args, then restart."
