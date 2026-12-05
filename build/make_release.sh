#!/bin/bash
# Packs what a machine with the card needs into one archive: the two kexts, the Metal driver bundle, the install
# scripts and the licence texts, in the layout the scripts expect (so `sudo package/install.sh --desktop` works from
# the unpacked folder with nothing built there).
#
# Usage: build/make_release.sh [kexts dir: out/kexts] [bundle: out/metal/ArcXeMTLDriver.bundle] [out dir: out/release]
#                              [release: the version of ArcXe.kext]
#
# A release is named after ArcXe.kext's version. One that changes only the Metal bundle keeps the kexts of the
# release before it, byte for byte, and is given the next number as the fourth argument (0.21.1 has the kexts of
# 0.21.0): the archive and its folder are named by it, and RELEASE.txt says both.
#
# The archive holds no firmware (install.sh fetches Intel's GuC image from kernel.org) and nothing of Apple's. The
# bundle contains Mesa's Vulkan driver (MIT) and the shader translator (LGPL-3.0-or-later, with its licence texts
# inside the bundle and its source in translator/ of the repository the archive names). Since 0.30.0 it also
# holds the VideoToolbox decoder and encoder built for AV1 alone (build/build_vt.sh with VT_CODECS=av1 and a
# Mesa with Mesa's default codecs; build/build_metal.sh with VIDEO=): FFmpeg's libavcodec and libavutil
# (LGPL-2.1-or-later, licence texts inside), nothing of H.264 or H.265. A bundle whose video part registers
# more than AV1 is refused.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
KEXTS=${1:-$ROOT/out/kexts}; BUNDLE=${2:-$ROOT/out/metal/ArcXeMTLDriver.bundle}; OUT=${3:-$ROOT/out/release}
die() { echo "make_release: $*" >&2; exit 1; }
for k in ArcXe ArcXeFB; do
    [ -f "$KEXTS/$k.kext/Contents/MacOS/$k" ] || die "$KEXTS/$k.kext is missing; run build/build_kexts.sh"
    lipo -archs "$KEXTS/$k.kext/Contents/MacOS/$k" | grep -qw x86_64 || die "$k.kext is not built for x86_64"
done
[ -f "$BUNDLE/Contents/Resources/libarcxe_metal.dylib" ] || die "$BUNDLE is missing; run build/build_metal.sh"
codesign --verify --strict "$BUNDLE" 2>/dev/null || die "the bundle's signature does not verify"
# a release carries nothing of H.264 or H.265: the video part, if there is one, must be the one built for AV1 alone
REG="$BUNDLE/Contents/Resources/ArcXeVideo.bundle/Contents/MacOS/ArcXeVideoRegister"
if [ -f "$REG" ] && strings "$REG" | grep -q "videotoolbox.video[a-z]*coder.\(avc\|hev\)"; then
    die "the bundle's video part registers H.264 or H.265: build it with VT_CODECS=av1 for a release"
fi
VK=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$KEXTS/ArcXe.kext/Contents/Info.plist") || die "no version in ArcXe.kext"
VF=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$KEXTS/ArcXeFB.kext/Contents/Info.plist") || die "no version in ArcXeFB.kext"
REL=${4:-$VK}
case "$REL" in ""|*[!0-9.]*) die "a release is named by a version number, not '$REL'" ;; esac
NAME="ArcXe-$REL"
STAGE=$(mktemp -d) || die "no temporary directory"
trap 'rm -rf "${STAGE:?}"' EXIT
D="$STAGE/$NAME"
mkdir -p "$D/out/kexts" "$D/out/metal" "$D/package" "$D/tools" || die "cannot stage"
# (ditto keeps the bundle's signature and leaves resource forks and ._ files behind)
ditto --norsrc "$KEXTS/ArcXe.kext" "$D/out/kexts/ArcXe.kext" && ditto --norsrc "$KEXTS/ArcXeFB.kext" "$D/out/kexts/ArcXeFB.kext" || die "cannot copy the kexts"
ditto --norsrc "$BUNDLE" "$D/out/metal/ArcXeMTLDriver.bundle" || die "cannot copy the bundle"
# (huc_fetch.sh: install.sh --video calls it for the HuC firmware, ArcXe 0.28.0)
for f in install.sh install_metal.sh uninstall.sh fw_fetch.sh huc_fetch.sh fw_pins.txt; do cp "$ROOT/package/$f" "$D/package/" || die "no package/$f"; done
cp "$ROOT/tools/arcxe-report.sh" "$ROOT/tools/arcxe-soak.sh" "$D/tools/" || die "no tools"
cp "$ROOT/README.md" "$ROOT/LICENSE" "$ROOT/NOTICE" "$D/" || die "no README, LICENSE or NOTICE"
cp -R "$ROOT/licenses" "$D/licenses" || die "no licenses"
find "$D" -name '._*' -delete; find "$D" -name .DS_Store -delete
chmod -R u+rwX,go+rX,go-w "$D"; chmod 755 "$D"/package/*.sh "$D"/tools/*.sh
codesign --verify --strict "$D/out/metal/ArcXeMTLDriver.bundle" 2>/dev/null || die "the staged bundle's signature does not verify"
{
    if [ "$REL" = "$VK" ]; then
        echo "ArcXe $VK, ArcXeFB $VF, packed $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    else
        echo "ArcXe release $REL: ArcXe.kext $VK and ArcXeFB.kext $VF (unchanged), a new Metal bundle; packed $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    fi
    echo
    echo "sha256:"
    (cd "$D" && shasum -a 256 out/kexts/ArcXe.kext/Contents/MacOS/ArcXe out/kexts/ArcXeFB.kext/Contents/MacOS/ArcXeFB \
        out/metal/ArcXeMTLDriver.bundle/Contents/MacOS/ArcXeMTLDriver out/metal/ArcXeMTLDriver.bundle/Contents/Resources/*.dylib)
    echo
    echo "Install, on the machine with the card (README.md, \"Install\"):   sudo package/install.sh --desktop"
    echo "Remove:                                                          sudo package/uninstall.sh"
} > "$D/RELEASE.txt"
mkdir -p "$OUT" || die "no $OUT"
# (COPYFILE_DISABLE: no ._ files in the archive)
COPYFILE_DISABLE=1 tar -C "$STAGE" -czf "$OUT/$NAME-macos-x86_64.tar.gz" "$NAME" || die "tar failed"
echo "$OUT/$NAME-macos-x86_64.tar.gz: $(du -h "$OUT/$NAME-macos-x86_64.tar.gz" | cut -f1), sha256 $(shasum -a 256 "$OUT/$NAME-macos-x86_64.tar.gz" | cut -c1-64)"
cat "$D/RELEASE.txt"
