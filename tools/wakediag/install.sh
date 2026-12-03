#!/bin/bash
# Installs WakeDiag.kext into the auxiliary kernel collection (as package/install.sh does the driver), or with
# --remove takes it out again. Takes effect at the next restart. Needs sudo, SIP's kext protections off.
#   sudo tools/wakediag/install.sh [path/to/WakeDiag.kext]
#   sudo tools/wakediag/install.sh --remove
EXT=/Library/Extensions
KC=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
KB=/System/Library/KernelCollections/BootKernelExtensions.kc
KS=/System/Library/KernelCollections/SystemKernelExtensions.kc
K=/System/Library/Kernels/kernel
ID=com.arcxe.tools.WakeDiag
die() { echo "wakediag install: $*" >&2; exit 1; }

[ "$(id -u)" -eq 0 ] || die "run with sudo"
REMOVE=0
if [ "$1" = --remove ]; then REMOVE=1
else
    SRC=${1:-$(cd "$(dirname "$0")" && pwd)/WakeDiag.kext}
    [ -f "$SRC/Contents/MacOS/WakeDiag" ] || SRC=$(cd "$(dirname "$0")/../.." && pwd)/out/wakediag/WakeDiag.kext
    [ -f "$SRC/Contents/MacOS/WakeDiag" ] && [ -f "$SRC/Contents/Info.plist" ] || die "no WakeDiag.kext (build it with tools/wakediag/build.sh)"
fi

T=$(mktemp -d) || die "no temporary directory"
trap 'rm -rf "${T:?}"' EXIT
KARG=(--allow-missing-kdk); [ -f "$K" ] && KARG+=(--kernel "$K")
# What the live collection holds now, so that nothing else drops out of it.
BEFORE=$(kmutil inspect -a x86_64 -A "$KC" 2>/dev/null | grep -oE 'com\.arcxe\.[a-z]+\.[A-Za-z]+' | sort -u | grep -v "^$ID$")

# Test build first: the collection as it would be.
mkdir -p "$T/repo"
for e in "$EXT"/*.kext; do
    [ -d "$e" ] || continue
    [ "$(basename "$e")" = WakeDiag.kext ] && continue
    ditto "$e" "$T/repo/$(basename "$e")"
done
[ $REMOVE -eq 1 ] || ditto "$SRC" "$T/repo/WakeDiag.kext"
chown -R root:wheel "$T/repo"; chmod -R go-w "$T/repo"      # kmutil skips kexts that are not root's
kmutil create -n aux --volume-root / "${KARG[@]}" -B "$KB" -S "$KS" --repository "$T/repo" -A "$T/aux.kc" -z > "$T/kmutil.log" 2>&1 \
    || { tail -25 "$T/kmutil.log"; die "the kernel collection does not build (log above); nothing was changed"; }
INS=$(kmutil inspect -a x86_64 -A "$T/aux.kc" 2>/dev/null) || die "cannot inspect the test collection; nothing was changed"
if [ $REMOVE -eq 0 ]; then
    printf '%s\n' "$INS" | grep -q "$ID" || { tail -25 "$T/kmutil.log"; die "kmutil left WakeDiag.kext out (log above); nothing was changed"; }
fi
# (each id whole: com.arcxe.driver.ArcXe is also the start of com.arcxe.driver.ArcXeFB)
for b in $BEFORE; do printf '%s\n' "$INS" | grep -q "${b//./[.]}\b" || die "$b would drop out of the collection; nothing was changed"; done

# The real one: the kext into place, the collection built beside the live one, then swapped.
cp -p "$KC" "$KC.pre-wakediag" || die "could not keep a copy of the live collection; nothing was changed"
if [ $REMOVE -eq 1 ]; then rm -rf "$EXT/WakeDiag.kext"
else
    # The new kext is copied and checked in $T before it replaces the installed one, so that a copy cut short (ditto can
    # exit 0 with a file left out: a full disk) leaves the installed WakeDiag.kext as it was.
    ditto "$SRC" "$T/WakeDiag.kext" || die "could not copy the kext; /Library/Extensions and the live collection are unchanged"
    diff -rq "$SRC" "$T/WakeDiag.kext" >&2 || die "the copy of the kext is not whole; /Library/Extensions and the live collection are unchanged"
    chown -R root:wheel "$T/WakeDiag.kext"; chmod -R 755 "$T/WakeDiag.kext"
    rm -rf "$EXT/WakeDiag.kext"; mv "$T/WakeDiag.kext" "$EXT/WakeDiag.kext" || die "could not move the kext into $EXT"
fi
NEWKC="$KC.wakediag-new"; rm -f "$NEWKC"
kmutil create -n aux --volume-root / "${KARG[@]}" -B "$KB" -S "$KS" --repository "$EXT" -A "$NEWKC" -z > "$T/kmutil2.log" 2>&1 \
    || { tail -25 "$T/kmutil2.log"; rm -f "$NEWKC"; die "the collection build failed; the live one is unchanged (copy: $KC.pre-wakediag)"; }
INS=$(kmutil inspect -a x86_64 -A "$NEWKC" 2>/dev/null) || { rm -f "$NEWKC"; die "cannot inspect the new collection; the live one is unchanged"; }
if [ $REMOVE -eq 0 ]; then printf '%s\n' "$INS" | grep -q "$ID" || { rm -f "$NEWKC"; die "WakeDiag.kext is not in the new collection; the live one is unchanged"; }
else printf '%s\n' "$INS" | grep -q "$ID" && { rm -f "$NEWKC"; die "WakeDiag.kext is still in the new collection; the live one is unchanged"; }
fi
for b in $BEFORE; do printf '%s\n' "$INS" | grep -q "${b//./[.]}\b" || { rm -f "$NEWKC"; die "$b dropped out of the new collection; the live one is unchanged"; }; done
mv "$NEWKC" "$KC" || { rm -f "$NEWKC"; die "could not replace the collection"; }
if [ $REMOVE -eq 1 ]; then echo "wakediag: removed; restart to unload it (previous collection: $KC.pre-wakediag)"
else echo "wakediag: installed $(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$EXT/WakeDiag.kext/Contents/Info.plist"); restart to load it (previous collection: $KC.pre-wakediag)"
fi
