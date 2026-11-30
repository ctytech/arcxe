#!/bin/bash
# Installs ArcXeMTLDriver.bundle, the Metal driver plugin, where Metal.framework looks for it, and the list of
# processes that may have a Metal device from it. It changes no setting of the system and does not touch the kext.
#
# Usage: sudo package/install_metal.sh [--bundle <ArcXeMTLDriver.bundle>] [--allow <process name>]... [--deny <process name>]... [--dry]
#        sudo package/install_metal.sh --remove
#   --bundle <dir>    the bundle to install (default: out/metal/ArcXeMTLDriver.bundle, where build/build_metal.sh puts it)
#   --allow <name>    add this process name to the list of processes that may have a Metal device (a process not
#                     on it, and without ARCXE_METAL=1 in its environment, gets none; WindowServer gets its own
#                     from the kext's boot session and is never on the list). A name that ends in a star stands
#                     for every name that begins so: --allow 'Google Chrome Helper*'. A star alone is every process
#                     (every program on the card: package/install.sh --desktop --apps --all).
#   --deny <name>     take this process off the list again, whatever --allow lines name it (a star at the end as
#                     above): written as a line that begins with '!'. For the list with a star alone, where a
#                     program that does not get on with the driver is named this way.
#   --dry             check everything and change nothing
#   --remove          take the bundle and the list away again
#
# What goes where:
#   /Library/GPUBundles/ArcXeMTLDriver.bundle     owned by root, readable by everyone, writable by nobody else
#   /Library/GPUBundles/ArcXeMTLDriver.allow      one process name per line, owned by root. Beside the bundle since
#                                                 2026-11-29, because a sandboxed process (a browser's GPU process) may
#                                                 read /Library/GPUBundles and nothing of /Library/ArcXe; the lines
#                                                 of a list at the old place, /Library/ArcXe/metal-allow, are moved over
# Metal loads the bundle only while ArcXe's accelerator service is in the registry (README.md, "Metal"): installing
# it changes nothing by itself.
#
# A bundle that is installed may be mapped into running processes. It is therefore never written over: the new one
# is put beside it and the two are swapped by renaming.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC="$ROOT/out/metal/ArcXeMTLDriver.bundle"; DRY=0; REMOVE=0; ALLOW=(); DENY=()
DIR=/Library/GPUBundles
DST=$DIR/ArcXeMTLDriver.bundle
LIST=$DIR/ArcXeMTLDriver.allow
OLDLIST=/Library/ArcXe/metal-allow
while [ $# -gt 0 ]; do
    case "$1" in
        --bundle) SRC=${2:?}; shift 2 ;;
        --allow) ALLOW+=("${2:?}"); shift 2 ;;
        --deny) DENY+=("${2:?}"); shift 2 ;;
        --dry) DRY=1; shift ;;
        --remove) REMOVE=1; shift ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
die() { echo "install_metal: $*" >&2; exit 1; }
say() { echo "install_metal: $*"; }
[ "$(id -u)" -eq 0 ] || die "run with sudo"

if [ $REMOVE -eq 1 ]; then
    [ $DRY -eq 1 ] && { say "dry run: would remove $DST and $LIST"; exit 0; }
    rm -rf "$DST" "$LIST" "$OLDLIST" || die "could not remove $DST or $LIST"
    say "removed $DST and $LIST"
    exit 0
fi

[ "$(uname -m)" = x86_64 ] || die "this is a $(uname -m) Mac; the driver is for an Intel/OpenCore machine"
for f in Contents/Info.plist Contents/MacOS/ArcXeMTLDriver Contents/Resources/libarcxe_metal.dylib Contents/Resources/libvulkan_intel.dylib; do
    [ -f "$SRC/$f" ] || die "$SRC/$f is missing; run build/build_metal.sh"
done
for f in "$SRC/Contents/MacOS/ArcXeMTLDriver" "$SRC"/Contents/Resources/*.dylib; do
    lipo -archs "$f" | grep -qw x86_64 || die "$(basename "$f") is not built for x86_64"
done
codesign --verify --strict "$SRC" 2>/dev/null || die "the bundle's signature does not verify; run build/build_metal.sh again"
[ -d "$DIR" ] || die "$DIR is not there"
for n in ${ALLOW[@]+"${ALLOW[@]}"} ${DENY[@]+"${DENY[@]}"}; do
    # (letters, digits, blanks and . _ - + ( ) as programs are named, and one star at the end)
    case "${n%\*}" in *[!A-Za-z0-9._\ \(\)+-]*) die "not a process name: '$n'" ;; esac
    case "$n" in ""|" "*|*" ") die "not a process name: '$n'" ;; esac
done
for n in ${ALLOW[@]+"${ALLOW[@]}"}; do
    case "$n" in WindowServer) die "WindowServer is never on the list: its device comes from the kext's boot session (desktop=1)" ;; esac
done
if [ $DRY -eq 1 ]; then
    say "dry run: would install $SRC as $DST${ALLOW[0]+ and add to $LIST: ${ALLOW[*]}}${DENY[0]+, and take off it: ${DENY[*]}}; nothing was changed"
    exit 0
fi

NEW="$DIR/.ArcXeMTLDriver.bundle.new.$$"; OLD="$DIR/.ArcXeMTLDriver.bundle.old.$$"
rm -rf "$NEW" "$OLD"
cp -R "$SRC" "$NEW" || die "could not copy the bundle into $DIR (is System Integrity Protection's filesystem protection on?)"
# (go+rX: WindowServer is not root. A source that came through a file system without modes, exFAT or a share, arrives
# as 700, and a bundle WindowServer cannot read is "Cannot find executable for CFBundle" in its log and nothing else)
chown -R root:wheel "$NEW" && chmod -R u+rwX,go+rX,go-w "$NEW" || { rm -rf "$NEW"; die "could not set the bundle's owner and modes"; }
[ -z "$(find "$NEW" ! -perm -005 -type d -print -quit; find "$NEW" ! -perm -004 -type f -print -quit)" ] \
    || { rm -rf "$NEW"; die "the copy is not readable by everyone (WindowServer could not load it)"; }
codesign --verify --strict "$NEW" 2>/dev/null || { rm -rf "$NEW"; die "the copy's signature does not verify"; }
if [ -e "$DST" ]; then mv "$DST" "$OLD" || { rm -rf "$NEW"; die "could not move the installed bundle aside"; }; fi
mv "$NEW" "$DST" || { [ -e "$OLD" ] && mv "$OLD" "$DST"; die "could not put the bundle in place"; }
rm -rf "$OLD"
say "installed $DST ($(du -sh "$DST" | cut -f1))"

# A list from the old place is carried over, whether or not a name is added now.
if [ ${#ALLOW[@]} -gt 0 ] || [ ${#DENY[@]} -gt 0 ] || [ -f "$OLDLIST" ]; then
    T="$DIR/.ArcXeMTLDriver.allow.new.$$"
    { [ -f "$LIST" ] && cat "$LIST" || { echo "# processes that may have a Metal device from ArcXeMTLDriver.bundle, one name per line; a line that ends in * is a prefix"
                                         echo "# a star alone: every program. A line that begins with ! takes a program off again, whatever else names it"; }
      [ -f "$OLDLIST" ] && grep -v '^#' "$OLDLIST"
      for n in ${ALLOW[@]+"${ALLOW[@]}"}; do echo "$n"; done
      for n in ${DENY[@]+"${DENY[@]}"}; do echo "!$n"; done; } | awk 'NF && !seen[$0]++' > "$T" || die "could not write $T"
    # (the driver reads 16 KiB of the list and believes none of a list that is longer: metal/arcxe_mtl_gate_file.h)
    [ "$(wc -c < "$T")" -lt 16000 ] || { rm -f "$T"; die "the list would be longer than the driver reads (16 KiB); nothing of it was changed"; }
    chown root:wheel "$T" && chmod 644 "$T" && mv "$T" "$LIST" || die "could not put $LIST in place"
    [ -f "$OLDLIST" ] && { rm -f "$OLDLIST"; say "the names of $OLDLIST are in $LIST now"; }
    say "$LIST: $(grep -v '^#' "$LIST" | grep -v '^!' | grep -c .) name(s)$(grep -qx '\*' "$LIST" && echo ', among them the star (every program)'), $(grep -c '^!' "$LIST") taken off"
fi
say "to remove: sudo package/install_metal.sh --remove"
