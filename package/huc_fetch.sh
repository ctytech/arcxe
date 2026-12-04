#!/bin/bash
# Fetches the HuC firmware for DG2 (Intel's, unmodified, redistributable under Intel's firmware licence) from the
# linux-firmware repository on kernel.org and checks that it is the kind of image these cards' GSC is handed. The
# video engines use it for H.265 and VP9 decode and for an encoder's rate control (config media=1, ArcXe 0.28.0);
# without the file they are offered without it.
#
# Usage: package/huc_fetch.sh <destination dir>          e.g. /Library/ArcXe/firmware (install.sh --video does that)
#        package/huc_fetch.sh <destination dir> <file>   use a dg2_huc_gsc.bin you already have
#
# Integrity: the card's GSC verifies Intel's signature on the image before it loads it, so a tampered file is not
# loaded. The checks here only keep a wrong or truncated file from being installed. To pin an exact file as well,
# put its SHA-256 in package/fw_pins.txt as "<sha256>  i915/dg2_huc_gsc.bin"; a pin, when present, is enforced.
set -eu
PATH=/usr/bin:/bin:/usr/sbin:/sbin
HERE=$(cd "$(dirname "$0")" && pwd)
DEST=${1:?usage: huc_fetch.sh <destination dir> [file]}
LOCAL=${2:-}
TAG=20261019                    # linux-firmware release tag, as package/fw_fetch.sh
NAME=i915/dg2_huc_gsc.bin
URL="https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/$NAME?h=$TAG"

die() { echo "huc_fetch: $*" >&2; exit 1; }

T=$(mktemp -d) || die "no temporary directory"
chmod 700 "$T"
trap 'rm -rf "${T:?}"' EXIT
F="$T/huc.bin"

if [ -n "$LOCAL" ]; then
    [ -f "$LOCAL" ] && [ ! -L "$LOCAL" ] || die "$LOCAL is not a regular file"
    cp "$LOCAL" "$F"
else
    echo "fetching $NAME (linux-firmware $TAG) from git.kernel.org"
    curl -fL --proto '=https' --tlsv1.2 --retry 3 --max-time 120 -o "$F" "$URL" || die "download failed: $URL"
fi

# A code partition directory: "$CPD", the number of entries, then (after a header whose length is the byte at 10)
# entries of 24 bytes that begin with a name; one of them is the HuC's manifest, "HUCP.man".
SIZE=$(stat -f %z "$F")
[ "$SIZE" -ge 4096 ] && [ "$SIZE" -le 2097152 ] || die "implausible size: $SIZE bytes (the driver keeps 2 MiB for it)"
[ "$(head -c 4 "$F")" = '$CPD' ] || die "not a HuC image for these cards (it does not begin with a code partition directory)"
N=$(od -An -tu4 -j4 -N4 "$F" | tr -d ' ')
HLEN=$(od -An -tu1 -j10 -N1 "$F" | tr -d ' ')
[ "$N" -ge 1 ] && [ "$N" -le 64 ] && [ "$HLEN" -ge 16 ] || die "its directory is not one (entries: $N, header: $HLEN bytes)"
i=0; MAN=""
while [ $i -lt "$N" ]; do
    if [ "$(dd if="$F" bs=1 skip=$(( HLEN + i * 24 )) count=8 2>/dev/null)" = "HUCP.man" ]; then
        MAN=$(( $(od -An -tu4 -j$(( HLEN + i * 24 + 12 )) -N4 "$F" | tr -d ' ') & 0x1ffffff ))
    fi
    i=$(( i + 1 ))
done
[ -n "$MAN" ] && [ "$MAN" -gt 0 ] && [ $(( MAN + 44 )) -le "$SIZE" ] || die "it has no HuC manifest"
v() { od -An -tu2 -j$(( MAN + 36 + $1 * 2 )) -N2 "$F" | tr -d ' '; }
VER="$(v 0).$(v 1).$(v 2) (build $(v 3))"

SUM=$(shasum -a 256 "$F" | cut -d' ' -f1)
PIN=$(grep -E "^[0-9a-f]{64}  $NAME\$" "$HERE/fw_pins.txt" 2>/dev/null | cut -d' ' -f1 | head -1 || true)
if [ -n "$PIN" ] && [ "$PIN" != "$SUM" ]; then die "SHA-256 $SUM does not match the pin in fw_pins.txt"; fi

mkdir -p "$DEST/i915"
cp "$F" "$DEST/$NAME.new" || { rm -f "$DEST/$NAME.new" || true; die "could not write $DEST/$NAME.new; $DEST/$NAME is unchanged"; }
mv "$DEST/$NAME.new" "$DEST/$NAME" || { rm -f "$DEST/$NAME.new" || true; die "could not put $DEST/$NAME in place"; }
# the kext refuses a firmware file that is not root's or that others may write
if [ "$(id -u)" -eq 0 ]; then chown -R root:wheel "$DEST"; fi
chmod -R go-w,a+rX "$DEST"
echo "HuC $VER, $SIZE bytes, sha256 $SUM${PIN:+ (pinned)} -> $DEST/$NAME"
