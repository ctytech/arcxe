#!/bin/bash
# Installs ArcXeMTLDriver.bundle, the Metal driver plugin, where Metal.framework looks for it, and the list of
# processes that may have a Metal device from it. It changes no setting of the system and does not touch the kext.
#
# Usage: sudo package/install_metal.sh [--bundle <ArcXeMTLDriver.bundle>] [--allow <process name>]... [--deny <process name>]...
#                                      [--webkit] [--dry]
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
#   --webkit          for WebKit's GPU process too (Safari, Mail's messages, every web view): the bundle is put into
#                     /System/Library/CoreServices/CoreTypes.bundle/Contents/Library/ArcXe, and in /Library/GPUBundles
#                     there is a link to it. WebKit's sandbox lets that process map code from a few folders of the
#                     system only (/System/Library/Extensions, the frameworks, CoreServices, the cryptexes), and of
#                     those, this one alone is not on the sealed system volume: it is one of macOS's firmlinks
#                     (/usr/share/firmlinks), a folder of the data volume shown at that place, so the sandbox sees a
#                     file there under /System/Library/CoreServices. Every other process loads the same bundle
#                     through the link. Needs System Integrity Protection's filesystem protection off (as an unsigned
#                     kext does). An install without --webkit puts a real bundle back into /Library/GPUBundles and
#                     takes the other away. A macOS update may empty that folder: then install again.
#   --dry             check everything and change nothing
#   --remove          take the bundle and the list away again (both places)
#
# What goes where:
#   /Library/GPUBundles/ArcXeMTLDriver.bundle     owned by root, readable by everyone, writable by nobody else;
#                                                 with --webkit a link to the bundle in CoreTypes' folder (above)
#   /Library/GPUBundles/ArcXeMTLDriver.allow      one process name per line, owned by root. Beside the bundle
#                                                 because a sandboxed process (a browser's GPU process) may
#                                                 read /Library/GPUBundles and nothing of /Library/ArcXe; the lines
#                                                 of a list at the old place, /Library/ArcXe/metal-allow, are moved over
# Metal loads the bundle only while ArcXe's accelerator service is in the registry (docs/HOW-IT-WORKS.md, section 8,
# "How Metal finds and loads a driver"): installing
# it changes nothing by itself.
#
# A bundle that is installed may be mapped into running processes. It is therefore never written over: the new one
# is put beside it and the two are swapped by renaming.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC="$ROOT/out/metal/ArcXeMTLDriver.bundle"; DRY=0; REMOVE=0; WEBKIT=0; ALLOW=(); DENY=()
DIR=/Library/GPUBundles
DST=$DIR/ArcXeMTLDriver.bundle
# (--webkit: the firmlinked folder of CoreTypes.bundle, on the data volume; see above)
WKPARENT=/System/Library/CoreServices/CoreTypes.bundle/Contents/Library
WKDIR=$WKPARENT/ArcXe
WKDST=$WKDIR/ArcXeMTLDriver.bundle
LIST=$DIR/ArcXeMTLDriver.allow
OLDLIST=/Library/ArcXe/metal-allow
while [ $# -gt 0 ]; do
    case "$1" in
        --bundle) SRC=${2:?}; shift 2 ;;
        --allow) ALLOW+=("${2:?}"); shift 2 ;;
        --deny) DENY+=("${2:?}"); shift 2 ;;
        --dry) DRY=1; shift ;;
        --remove) REMOVE=1; shift ;;
        --webkit) WEBKIT=1; shift ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
die() { echo "install_metal: $*" >&2; exit 1; }
say() { echo "install_metal: $*"; }
[ "$(id -u)" -eq 0 ] || die "run with sudo"

if [ $REMOVE -eq 1 ]; then
    [ $DRY -eq 1 ] && { say "dry run: would remove $DST, $LIST and $WKDIR"; exit 0; }
    # (a link is removed as a link: rm -rf of "dir/" would follow it)
    rm -rf "$DST" "$LIST" "$OLDLIST" || die "could not remove $DST or $LIST"
    [ -e "$WKDIR" ] && { rm -rf "$WKDIR" || die "could not remove $WKDIR"; }
    say "removed $DST, $LIST and $WKDIR"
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
if [ $WEBKIT -eq 1 ]; then
    grep -qx "$WKPARENT"$'\t'"${WKPARENT#/}" /usr/share/firmlinks 2>/dev/null \
        || die "$WKPARENT is not a firmlink on this macOS (/usr/share/firmlinks): --webkit has no place to put the bundle"
    [ -d "$WKPARENT" ] || die "$WKPARENT is not there"
    csrutil status 2>/dev/null | grep -Eq "Filesystem Protections: disabled|status: disabled" \
        || die "--webkit needs System Integrity Protection's filesystem protection off (csrutil status)"
fi
for n in ${ALLOW[@]+"${ALLOW[@]}"} ${DENY[@]+"${DENY[@]}"}; do
    # (letters, digits, blanks and . _ - + ( ) as programs are named, and one star at the end)
    case "${n%\*}" in *[!A-Za-z0-9._\ \(\)+-]*) die "not a process name: '$n'" ;; esac
    case "$n" in ""|" "*|*" ") die "not a process name: '$n'" ;; esac
done
for n in ${ALLOW[@]+"${ALLOW[@]}"}; do
    case "$n" in WindowServer) die "WindowServer is never on the list: its device comes from the kext's boot session (desktop=1)" ;; esac
done
if [ $DRY -eq 1 ]; then
    if [ $WEBKIT -eq 1 ]; then where="$WKDST, with $DST a link to it"; else where="$DST"; fi
    say "dry run: would install $SRC as $where${ALLOW[0]+ and add to $LIST: ${ALLOW[*]}}${DENY[0]+, and take off it: ${DENY[*]}}; nothing was changed"
    exit 0
fi

# Where the bundle itself goes: /Library/GPUBundles, or with --webkit CoreTypes' folder (and a link in its place).
if [ $WEBKIT -eq 1 ]; then
    mkdir -p "$WKDIR" && chown root:wheel "$WKDIR" && chmod 755 "$WKDIR" || die "could not make $WKDIR"
    HOME_OF_BUNDLE=$WKDIR; TARGET=$WKDST
else
    HOME_OF_BUNDLE=$DIR; TARGET=$DST
fi
NEW="$HOME_OF_BUNDLE/.ArcXeMTLDriver.bundle.new.$$"; OLD="$HOME_OF_BUNDLE/.ArcXeMTLDriver.bundle.old.$$"
rm -rf "$NEW" "$OLD"
cp -R "$SRC" "$NEW" || die "could not copy the bundle into $HOME_OF_BUNDLE (is System Integrity Protection's filesystem protection on?)"
# (go+rX: WindowServer is not root. A source that came through a file system without modes, exFAT or a share, arrives
# as 700, and a bundle WindowServer cannot read is "Cannot find executable for CFBundle" in its log and nothing else)
chown -R root:wheel "$NEW" && chmod -R u+rwX,go+rX,go-w "$NEW" || { rm -rf "$NEW"; die "could not set the bundle's owner and modes"; }
[ -z "$(find "$NEW" ! -perm -005 -type d -print -quit; find "$NEW" ! -perm -004 -type f -print -quit)" ] \
    || { rm -rf "$NEW"; die "the copy is not readable by everyone (WindowServer could not load it)"; }
codesign --verify --strict "$NEW" 2>/dev/null || { rm -rf "$NEW"; die "the copy's signature does not verify"; }
# (a link in /Library/GPUBundles from an earlier --webkit install is taken away as a link, never followed: mv onto a
# link to a folder would move the new bundle into that folder)
[ $WEBKIT -eq 0 ] && [ -L "$DST" ] && { rm -f "$DST" || { rm -rf "$NEW"; die "could not remove the link $DST"; }; }
if [ -e "$TARGET" ]; then mv "$TARGET" "$OLD" || { rm -rf "$NEW"; die "could not move the installed bundle aside"; }; fi
mv "$NEW" "$TARGET" || { [ -e "$OLD" ] && mv "$OLD" "$TARGET"; die "could not put the bundle in place"; }
rm -rf "$OLD"
if [ $WEBKIT -eq 1 ]; then
    # the link in Metal's place: made beside it, then renamed over a link (atomic), or put where a real bundle was
    LINK="$DIR/.ArcXeMTLDriver.bundle.link.$$"; GONE="$DIR/.ArcXeMTLDriver.bundle.old.$$"
    rm -f "$LINK" && ln -s "$WKDST" "$LINK" || die "could not make the link $LINK"
    if [ -d "$DST" ] && [ ! -L "$DST" ]; then mv "$DST" "$GONE" || { rm -f "$LINK"; die "could not move $DST aside"; }; fi
    mv -h -f "$LINK" "$DST" || { [ -e "$GONE" ] && mv "$GONE" "$DST"; rm -f "$LINK"; die "could not put the link $DST in place"; }
    rm -rf "$GONE"
    say "installed $WKDST ($(du -sh "$WKDST" | cut -f1)); $DST is a link to it (for WebKit's GPU process)"
else
    [ -e "$WKDIR" ] && { rm -rf "$WKDIR" && say "removed $WKDIR (an earlier --webkit install)"; }
    say "installed $DST ($(du -sh "$DST" | cut -f1))"
fi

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
