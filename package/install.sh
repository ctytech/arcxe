#!/bin/bash
# Installs ArcXe.kext and ArcXeFB.kext into /Library/Extensions, the GuC firmware into /Library/ArcXe/firmware, and
# rebuilds the Auxiliary Kernel Collection. It does not touch OpenCore: see README.md for the settings it needs.
#
# Usage: sudo package/install.sh [--desktop [--video] [--apps [--all] [--webkit]] [--allow <process name>]... [--deny <process name>]...]
#                                [--kexts <dir>] [--with-fb]
#                                [--firmware <dg2_guc_70.bin>] [--no-firmware] [--bundle <ArcXeMTLDriver.bundle>] [--dry]
#   --desktop          everything for a desktop composited on the card: both kexts (as --with-fb), the Metal driver
#                      bundle (package/install_metal.sh), and the settings in /Library/ArcXe/config that make the
#                      driver bring the card up at every boot and offer WindowServer the device and the display
#                      pipe (level=8, auto=1, desktop=1, boot-settle-ms=2000). What it cannot do is add the boot
#                      arguments ArcXeFB needs: it says which are missing. README.md, "Install".
#   --apps             with --desktop: programs too, not only WindowServer. The setting client-any-user=1, which
#                      lets processes that are not root's open the card (kexts/ArcXe/ArcXe.cpp), and on the list
#                      of processes that get a Metal device (package/install_metal.sh) the one program this was
#                      tried with: Google Chrome, whose GPU process then draws pages, WebGL and WebGPU on the card.
#                      Everything else stays off the card until it is named with --allow.
#   --allow <name>     with --desktop --apps: also this process (its executable's name; a star at the end stands
#                      for every name that begins so). Untried programs find what is not in the driver yet.
#   --all              with --desktop --apps: EVERY program, not a list of names: a star alone on the list, and off
#                      it again the two processes a login session cannot do without, loginwindow and SecurityAgent
#                      (the driver serves up to 512 connections; README.md, "Programs on the card", says what
#                      was tried so and what a program still finds missing).
#   --deny <name>      with --desktop --apps: not this process, whatever else the list says (a star at the end as
#                      for --allow). For a program that does not get on with the driver while every other has it.
#   --webkit           with --desktop --apps: WebKit's GPU process too (Safari, Mail, every program's web views):
#                      com.apple.WebKit.GPU on the list, and the bundle where that process's sandbox lets it be
#                      loaded from, with a link to it in /Library/GPUBundles (package/install_metal.sh --webkit).
#   --video            with --desktop: the card's video engines too (ArcXe 0.27.0): the setting media=1, with which
#                      the kext sets up the decoders and enhancers after everything else and offers them to
#                      processes. They are reached through Mesa's Vulkan Video by a program that loads the
#                      driver itself, and through macOS's own video path (VideoToolbox) by a program that has a
#                      Metal device, for what the Metal bundle's video part was built for (a release's: AV1). Unless
#                      --no-firmware is given, the HuC firmware is fetched too (package/huc_fetch.sh), which the
#                      card's GSC loads for them (ArcXe 0.28.0): H.265 and VP9 decode and an encoder's rate
#                      control need it.
#   --bundle <dir>     with --desktop: the Metal driver bundle (default: out/metal/ArcXeMTLDriver.bundle)
#   --kexts <dir>      where ArcXe.kext and ArcXeFB.kext are (default: out/kexts, where build/build_kexts.sh puts them)
#   --with-fb          also install ArcXeFB.kext. Without it only ArcXe.kext is installed and an ArcXeFB.kext from an
#                      earlier install is removed: a framebuffer kext is a candidate for the card's display from the
#                      moment it is installed, whether or not its boot-arg is set.
#   --firmware <file>  use this firmware file instead of downloading it
#   --no-firmware      install without firmware (enough for arcxe=1)
#   --dry              run every check, including the test build of the kernel collection, and change nothing
#
# The order follows nullmoth/nvidia-macos-driver's install.sh: test-build the collection with the new kexts before
# anything on the system changes, back up, install, build the real collection, verify it, then swap it in.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/.." && pwd)
SRC="$ROOT/out/kexts"; FW=""; NOFW=0; DRY=0; KEXTS="ArcXe"; DESKTOP=0; BUNDLE="$ROOT/out/metal/ArcXeMTLDriver.bundle"
APPS=0; ALLOW=(); ALL=0; WEBKIT=(); VIDEO=0
# what --all takes off the list again: a fault of the driver inside one of these ends the login session, or stands
# between the user and a password dialog
ALL_DENY=( loginwindow SecurityAgent )
# what --apps puts on the list by itself: what was tried. A browser's helpers are several programs.
APPS_DEFAULT=( 'Google Chrome Helper*' )
while [ $# -gt 0 ]; do
    case "$1" in
        --kexts) SRC=${2:?}; shift 2 ;;
        --firmware) FW=${2:?}; shift 2 ;;
        --no-firmware) NOFW=1; shift ;;
        --with-fb) KEXTS="ArcXe ArcXeFB"; shift ;;
        --desktop) KEXTS="ArcXe ArcXeFB"; DESKTOP=1; shift ;;
        --apps) APPS=1; shift ;;
        --allow) ALLOW+=(--allow "${2:?}"); shift 2 ;;
        --deny) ALLOW+=(--deny "${2:?}"); shift 2 ;;
        --all) ALL=1; shift ;;
        --webkit) WEBKIT=(--webkit); shift ;;
        --video) VIDEO=1; shift ;;
        --bundle) BUNDLE=${2:?}; shift 2 ;;
        --dry) DRY=1; shift ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
[ $APPS -eq 0 ] || [ $DESKTOP -eq 1 ] || { echo "--apps goes with --desktop" >&2; exit 2; }
[ ${#ALLOW[@]} -eq 0 ] || [ $APPS -eq 1 ] || { echo "--allow and --deny go with --desktop --apps" >&2; exit 2; }
[ $ALL -eq 0 ] || [ $APPS -eq 1 ] || { echo "--all goes with --desktop --apps" >&2; exit 2; }
[ $VIDEO -eq 0 ] || [ $DESKTOP -eq 1 ] || { echo "--video goes with --desktop" >&2; exit 2; }
[ ${#WEBKIT[@]} -eq 0 ] || [ $APPS -eq 1 ] || { echo "--webkit goes with --desktop --apps" >&2; exit 2; }
if [ $APPS -eq 1 ]; then for n in "${APPS_DEFAULT[@]}"; do ALLOW+=(--allow "$n"); done; fi
if [ $ALL -eq 1 ]; then ALLOW+=(--allow '*'); for n in "${ALL_DENY[@]}"; do ALLOW+=(--deny "$n"); done; fi
[ ${#WEBKIT[@]} -eq 0 ] || ALLOW+=(--allow com.apple.WebKit.GPU)
EXT=/Library/Extensions
KC=/Library/KernelCollections/AuxiliaryKernelExtensions.kc
KB=/System/Library/KernelCollections/BootKernelExtensions.kc
KS=/System/Library/KernelCollections/SystemKernelExtensions.kc
K=/System/Library/Kernels/kernel
STATE=/Library/ArcXe

die() { echo "install: $*" >&2; exit 1; }
say() { echo "install: $*"; }

# --- what this machine is ---------------------------------------------------------------------------------------
[ "$(id -u)" -eq 0 ] || die "run with sudo"
[ "$(uname -m)" = x86_64 ] || die "this is a $(uname -m) Mac; the driver is for an Intel/OpenCore machine"
MAJ=$(sw_vers -productVersion | cut -d. -f1)
[ "$MAJ" = 15 ] || [ "$MAJ" = 26 ] || die "macOS $MAJ: the kexts start on macOS 15 and 26 only"
for k in $KEXTS; do
    [ -f "$SRC/$k.kext/Contents/MacOS/$k" ] && [ -f "$SRC/$k.kext/Contents/Info.plist" ] || die "$SRC/$k.kext is missing; run build/build_kexts.sh"
    lipo -archs "$SRC/$k.kext/Contents/MacOS/$k" | grep -qw x86_64 || die "$k.kext is not built for x86_64"
done
# device-id as ioreg prints it: little endian
ioreg -r -c IOPCIDevice -l -w0 2>/dev/null | grep -Eiq '"device-id" = <(9056|9156|9256|9356|9456|9556|9656|9756|a056|a156|a256|a356|a456|a556|a656|b056|b156|b256|b356|ba56|bb56|bc56|bd56|be56|bf56)0000>' \
    || die "no Intel Arc A-series card found on the PCI bus"
csrutil status 2>/dev/null | grep -q "Filesystem Protections: enabled\|status: enabled" && \
    die "System Integrity Protection is on: /Library/Extensions cannot be changed and unsigned kexts cannot load (OpenCore csr-active-config, see README.md)"

T=$(mktemp -d) || die "no temporary directory"
trap 'rm -rf "${T:?}"' EXIT
KARG=(--allow-missing-kdk); [ -f "$K" ] && KARG+=(--kernel "$K")

# --- test build: the collection as it would be, before anything changes -----------------------------------------
mkdir -p "$T/repo"
for e in "$EXT"/*.kext; do
    [ -d "$e" ] || continue
    case "$(basename "$e")" in ArcXe.kext|ArcXeFB.kext) continue ;; esac
    ditto "$e" "$T/repo/$(basename "$e")"
done
for k in $KEXTS; do ditto "$SRC/$k.kext" "$T/repo/$k.kext"; done
# kmutil on macOS 26 silently skips kexts that are not root's
chown -R root:wheel "$T/repo"; chmod -R go-w "$T/repo"
say "test-building the kernel collection"
kmutil create -n aux --volume-root / "${KARG[@]}" -B "$KB" -S "$KS" --repository "$T/repo" -A "$T/aux.kc" -z > "$T/kmutil.log" 2>&1 \
    || { tail -25 "$T/kmutil.log"; die "the kernel collection does not build with these kexts (log above); nothing was changed"; }
INS=$(kmutil inspect -a x86_64 -A "$T/aux.kc" 2>/dev/null) || die "cannot inspect the test collection; nothing was changed"
for k in $KEXTS; do
    printf '%s\n' "$INS" | grep -q "com\.arcxe\.driver\.$k\b" || { tail -25 "$T/kmutil.log"; die "kmutil left $k.kext out of the collection (log above); nothing was changed"; }
done
say "test collection holds: $(printf '%s\n' "$INS" | grep -o 'com\.arcxe\.driver\.[A-Za-z]*' | sort -u | tr '\n' ' ')"

# --- firmware, into a staging folder first ----------------------------------------------------------------------
if [ $NOFW -eq 0 ]; then
    if [ -n "$FW" ]; then "$HERE/fw_fetch.sh" "$T/fw" "$FW" || die "firmware file rejected; nothing was changed"
    elif [ -f "$STATE/firmware/i915/dg2_guc_70.bin" ]; then "$HERE/fw_fetch.sh" "$T/fw" "$STATE/firmware/i915/dg2_guc_70.bin" || die "installed firmware no longer passes the checks"
    else "$HERE/fw_fetch.sh" "$T/fw" || die "firmware could not be fetched (use --firmware <file> or --no-firmware); nothing was changed"
    fi
    # the HuC for the video engines: wanted, not needed. Without it they are offered without what needs it
    if [ $VIDEO -eq 1 ]; then
        if [ -f "$STATE/firmware/i915/dg2_huc_gsc.bin" ]; then "$HERE/huc_fetch.sh" "$T/fw" "$STATE/firmware/i915/dg2_huc_gsc.bin" || say "the installed HuC firmware no longer passes the checks: the video engines will be without it"
        else "$HERE/huc_fetch.sh" "$T/fw" || say "the HuC firmware could not be fetched: the video engines will be without it (H.265 and VP9 decode, rate control)"
        fi
    fi
fi

if [ $DESKTOP -eq 1 ]; then
    [ $NOFW -eq 0 ] || [ -f "$STATE/firmware/i915/dg2_guc_70.bin" ] || die "--desktop needs the GuC firmware: there is none installed, so leave --no-firmware out"
    "$HERE/install_metal.sh" --bundle "$BUNDLE" ${ALLOW[@]+"${ALLOW[@]}"} ${WEBKIT[@]+"${WEBKIT[@]}"} --dry > "$T/metal.log" 2>&1 \
        || { cat "$T/metal.log"; die "the Metal driver bundle cannot be installed (above); nothing was changed"; }
fi

if [ $DRY -eq 1 ]; then say "dry run: every check passed, nothing was changed"; exit 0; fi

# --- back up, install -------------------------------------------------------------------------------------------
BK="$STATE/backup/$(date +%Y%m%d-%H%M%S)"
mkdir -p "$BK" || die "cannot create $BK"
# restore() below takes $BK as the previous state, so a kext whose backup is not whole ends the install here, before
# anything in /Library/Extensions is changed. The copy is compared with the kext: ditto exits 0 when it could not
# write a file (a full disk). A kext that is not installed has nothing to back up.
back_up() {
    [ -d "$EXT/$1.kext" ] || return 0
    ditto "$EXT/$1.kext" "$BK/$1.kext" && diff -rq "$EXT/$1.kext" "$BK/$1.kext" >&2 && return 0
    die "could not back up $1.kext into $BK; nothing in /Library/Extensions was changed"
}
back_up ArcXe; back_up ArcXeFB
[ -f "$KC" ] && cp -p "$KC" "$BK/"

# Only ever these two literal paths are removed or replaced.
put_kext() {    # <name> <source bundle, or empty to only remove>
    case "$1" in ArcXe|ArcXeFB) ;; *) return 1 ;; esac
    rm -rf "/Library/Extensions/$1.kext"
    [ -n "$2" ] || return 0
    ditto "$2" "/Library/Extensions/$1.kext" || return 1
    diff -rq "$2" "/Library/Extensions/$1.kext" >&2 || return 1     # ditto can exit 0 with a file left out (a full disk)
    chown -R root:wheel "/Library/Extensions/$1.kext"; chmod -R 755 "/Library/Extensions/$1.kext"
}
restore() {
    local bad=""
    for k in ArcXe ArcXeFB; do
        if [ -d "$BK/$k.kext" ]; then put_kext "$k" "$BK/$k.kext" || bad="$bad $k.kext"; else put_kext "$k" ""; fi
    done
    # (every call comes before the live kernel collection is replaced)
    [ -z "$bad" ] || { echo "install: $1; could not put back$bad from $BK: /Library/Extensions is NOT as it was (the live kernel collection is unchanged)" >&2; exit 1; }
    echo "install: $1; the previous state of /Library/Extensions was put back (backup: $BK)" >&2; exit 1
}
for k in ArcXe ArcXeFB; do
    case " $KEXTS " in
        *" $k "*) put_kext "$k" "$SRC/$k.kext" || restore "could not copy $k.kext" ;;
        *)        put_kext "$k" "" ;;           # not asked for: make sure an earlier copy is gone
    esac
done
if [ $NOFW -eq 0 ]; then
    mkdir -p "$STATE/firmware" && ditto "$T/fw" "$STATE/firmware" || restore "could not install the firmware"
    chown -R root:wheel "$STATE/firmware"; chmod -R go-w,a+rX "$STATE/firmware"
fi

# --- the real collection: build beside the live one, verify, swap ------------------------------------------------
NEWKC="$KC.arcxe-new"
rm -f "$NEWKC"
kmutil create -n aux --volume-root / "${KARG[@]}" -B "$KB" -S "$KS" --repository "$EXT" -A "$NEWKC" -z > "$T/kmutil2.log" 2>&1 \
    || { tail -25 "$T/kmutil2.log"; rm -f "$NEWKC"; restore "the kernel collection build failed"; }
INS=$(kmutil inspect -a x86_64 -A "$NEWKC" 2>/dev/null) || { rm -f "$NEWKC"; restore "cannot inspect the new kernel collection"; }
for k in $KEXTS; do
    printf '%s\n' "$INS" | grep -q "com\.arcxe\.driver\.$k\b" || { rm -f "$NEWKC"; restore "$k.kext is not in the new kernel collection"; }
done
mv "$NEWKC" "$KC" || { rm -f "$NEWKC"; restore "could not replace the kernel collection"; }

# The kext records every step of its bring-up in $STATE/trace.log and refuses to touch the card if it cannot write
# there. A fresh install starts with a clean boot guard: an attempt left open in the trace is closed.
mkdir -p "$STATE" && chown root:wheel "$STATE" && chmod 755 "$STATE"
if [ -f "$STATE/trace.log" ]; then
    echo "== end (reset by install $(date +%Y-%m-%dT%H:%M:%S))" >> "$STATE/trace.log"
fi
# ... and with desktop=1's guard open (the count of sessions that ended at once: kexts/ArcXe/arcxe_guard.h)
rm -f "$STATE/desktop-guard"

if [ $DESKTOP -eq 1 ]; then
    "$HERE/install_metal.sh" --bundle "$BUNDLE" ${ALLOW[@]+"${ALLOW[@]}"} ${WEBKIT[@]+"${WEBKIT[@]}"} || echo "install: THE METAL DRIVER BUNDLE WAS NOT INSTALLED (above); without it WindowServer gets no device and composites in software" >&2
    [ -f "$STATE/config" ] && cp -p "$STATE/config" "$BK/config"
    # With every program on the card the programs' buffers in system memory, which are wired, need more than the
    # 1024 MiB all clients share by default: a quarter of the machine's memory, between 1 and 16 GiB.
    SYSMEM=$(( $(sysctl -n hw.memsize) / 4 / 1048576 )); [ $SYSMEM -ge 1024 ] || SYSMEM=1024; [ $SYSMEM -le 16384 ] || SYSMEM=16384
    { printf 'level=8\nauto=1\ndesktop=1\nboot-settle-ms=2000\n'; [ $APPS -eq 0 ] || printf 'client-any-user=1\n'
      [ $ALL -eq 0 ] || printf 'client-sysmem-mb=%d\n' "$SYSMEM"
      [ $VIDEO -eq 0 ] || printf 'media=1\n'; } > "$STATE/config" \
        && chown root:wheel "$STATE/config" && chmod 644 "$STATE/config" || echo "install: could not write $STATE/config" >&2
    say "settings written to $STATE/config: $(tr '\n' ' ' < "$STATE/config")"
    # The boot arguments are the machine owner's (OpenCore's config.plist); this only says what is missing.
    ARGS=$(nvram boot-args 2>/dev/null | cut -f2-)
    NEED=""
    case " $ARGS " in *" arcxefb=1 "*|*" arcxefb=2 "*) ;; *) NEED="$NEED arcxefb=1 (the card's own firmware-lit display) or arcxefb=2 (a virtual machine: the console on an emulated adapter);" ;; esac
    if kmutil showloaded --list-only 2>/dev/null | grep -q "WhateverGreen"; then
        case " $ARGS " in *" gfxrst=4 "*) ;; *) NEED="$NEED gfxrst=4 (WhateverGreen is loaded);" ;; esac
    fi
    # (AMFI: WindowServer is a platform binary and maps no ad hoc signed code while library validation is enforced.
    # amfi_get_out_of_my_way=<not 0>, or amfi=<a value with bit 0x80>, is what switches that off)
    argnum() { case "$1" in 0[xX]|0[xX]*[!0-9a-fA-F]*) echo 0 ;; 0[xX]*) echo $(( $1 )) ;; ""|*[!0-9]*) echo 0 ;; *) echo $(( 10#$1 )) ;; esac; }
    AMFI=0
    for a in $ARGS; do
        case "$a" in
            amfi_get_out_of_my_way=*) [ "$(argnum "${a#*=}")" -ne 0 ] && AMFI=1 ;;
            amfi=*) [ $(( $(argnum "${a#*=}") & 0x80 )) -ne 0 ] && AMFI=1 ;;
        esac
    done
    [ $AMFI -eq 1 ] || NEED="$NEED amfi_get_out_of_my_way=0x1 (WindowServer refuses the Metal driver otherwise; it switches code signature enforcement off for the whole system: README.md, \"What it does to your system's security\");"
    case " $ARGS " in *" -arcxeoff "*) NEED="$NEED and -arcxeoff must go;" ;; esac
    if [ -n "$NEED" ]; then
        echo "install: BOOT ARGUMENTS still needed in OpenCore (NVRAM > Add > 7C436110-AB2A-4BBB-A880-FE41995C9F82 > boot-args):$NEED"
        echo "install: without arcxefb (and gfxrst) ArcXeFB does not start and Apple's framebuffer keeps the screen; without the AMFI"
        echo "install: argument the Metal driver is not loaded. Either way the desktop stays on the software compositor."
        echo "install: if they are in config.plist already and \"nvram boot-args\" does not show them: list boot-args under NVRAM > Delete"
        echo "install: (same GUID) as well; OpenCore does not replace a stored variable otherwise."
        echo "install: after the restart, tools/arcxe-report.sh says under \"desktop acceleration\" what is still in the way."
    else
        say "boot arguments: arcxefb, gfxrst and AMFI are as the accelerated desktop needs them"
    fi
fi

cat <<MSG
install: done. Backup of what was replaced: $BK

Next:
  1. If macOS asks, allow the extensions in System Settings > Privacy & Security.
  2. Check the OpenCore settings in README.md (boot-args decide what the driver does; without any, it only looks).
  3. Restart. Afterwards:  tools/arcxe-report.sh
  To take it all out again:  sudo package/uninstall.sh
MSG
