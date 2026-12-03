#!/bin/bash
# Fetches the GuC firmware for DG2 (Intel's, unmodified, redistributable under Intel's firmware licence) from the
# linux-firmware repository on kernel.org and checks that it is an image this driver can use.
#
# Usage: package/fw_fetch.sh <destination dir>          e.g. /Library/ArcXe/firmware (install.sh does that)
#        package/fw_fetch.sh <destination dir> <file>   use a dg2_guc_70.bin you already have
#
# Integrity: the card's boot ROM verifies Intel's RSA signature on the image before running it, so a tampered file
# cannot run. The checks here only keep a wrong or truncated file from being installed. To pin an exact file as
# well, put its SHA-256 in package/fw_pins.txt as "<sha256>  i915/dg2_guc_70.bin"; a pin, when present, is enforced.
set -eu
PATH=/usr/bin:/bin:/usr/sbin:/sbin
HERE=$(cd "$(dirname "$0")" && pwd)
DEST=${1:?usage: fw_fetch.sh <destination dir> [file]}
LOCAL=${2:-}
TAG=20261019                    # linux-firmware release tag
NAME=i915/dg2_guc_70.bin
URL="https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/$NAME?h=$TAG"
MIN_MAJOR=70; MIN_MINOR=29; MIN_PATCH=2     # the firmware interface this driver speaks (Linux v6.12)

die() { echo "fw_fetch: $*" >&2; exit 1; }

T=$(mktemp -d) || die "no temporary directory"
chmod 700 "$T"
trap 'rm -rf "${T:?}"' EXIT
F="$T/guc.bin"

if [ -n "$LOCAL" ]; then
    [ -f "$LOCAL" ] && [ ! -L "$LOCAL" ] || die "$LOCAL is not a regular file"
    cp "$LOCAL" "$F"
else
    echo "fetching $NAME (linux-firmware $TAG) from git.kernel.org"
    curl -fL --proto '=https' --tlsv1.2 --retry 3 --max-time 120 -o "$F" "$URL" || die "download failed: $URL"
fi

# The CSS header (little endian dwords): [1] header size, [6] total size, [7] key size, [16] version.
dw() { od -An -tu4 -j$(( $1 * 4 )) -N4 "$F" | tr -d ' '; }
SIZE=$(stat -f %z "$F")
[ "$SIZE" -ge 128 ] && [ "$SIZE" -le 16777216 ] || die "implausible size: $SIZE bytes"
HDR=$(dw 1); TOT=$(dw 6); KEY=$(dw 7); MOD=$(dw 8); EXP=$(dw 9); VER=$(dw 16)
[ $(( (HDR - KEY - MOD - EXP) * 4 )) -eq 128 ] || die "not a CSS firmware image (header sizes do not add up)"
[ "$TOT" -ge "$HDR" ] || die "not a CSS firmware image (total size below header size)"
[ "$SIZE" -ge $(( 128 + (TOT - HDR) * 4 + KEY * 4 )) ] || die "truncated: shorter than header + code + signature"
MAJ=$(( (VER >> 16) & 255 )); MIN=$(( (VER >> 8) & 255 )); PAT=$(( VER & 255 ))
[ "$MAJ" -eq "$MIN_MAJOR" ] || die "GuC $MAJ.$MIN.$PAT: this driver speaks the interface of major version $MIN_MAJOR"
[ $(( MIN * 256 + PAT )) -ge $(( MIN_MINOR * 256 + MIN_PATCH )) ] || die "GuC $MAJ.$MIN.$PAT is older than $MIN_MAJOR.$MIN_MINOR.$MIN_PATCH"

SUM=$(shasum -a 256 "$F" | cut -d' ' -f1)
PIN=$(grep -E "^[0-9a-f]{64}  $NAME\$" "$HERE/fw_pins.txt" 2>/dev/null | cut -d' ' -f1 | head -1 || true)
if [ -n "$PIN" ] && [ "$PIN" != "$SUM" ]; then die "SHA-256 $SUM does not match the pin in fw_pins.txt"; fi

mkdir -p "$DEST/i915"
cp "$F" "$DEST/$NAME.new" || { rm -f "$DEST/$NAME.new" || true; die "could not write $DEST/$NAME.new; $DEST/$NAME is unchanged"; }
mv "$DEST/$NAME.new" "$DEST/$NAME" || { rm -f "$DEST/$NAME.new" || true; die "could not put $DEST/$NAME in place"; }
# the kext refuses a firmware file that is not root's or that others may write
if [ "$(id -u)" -eq 0 ]; then chown -R root:wheel "$DEST"; fi
chmod -R go-w,a+rX "$DEST"
echo "GuC $MAJ.$MIN.$PAT, $SIZE bytes, sha256 $SUM${PIN:+ (pinned)} -> $DEST/$NAME"
