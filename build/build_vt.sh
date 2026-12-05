#!/bin/bash
# Builds ArcXeVideo.bundle for x86_64: the VideoToolbox decoder and encoder on the card's video engines (video/,
# docs/HOW-IT-WORKS.md "VideoToolbox"), and the two tools that try them: arcxe-vt decodes a movie through
# VideoToolbox (tools/arcxe-vt.m), arcxe-vtenc encodes one (tools/arcxe-vtenc.m).
# The bundle is not installed by itself: VideoToolbox takes plug-ins in its folders only from Apple. It goes into
# the Metal bundle (build/build_metal.sh VIDEO=<the bundle>), whose gate brings it into a process.
#
# Usage: build/build_vt.sh <libvulkan_intel.dylib> [outdir]
#   <libvulkan_intel.dylib>   Mesa's Intel Vulkan driver for ArcXe built with the video codecs
#                             (ANV_VIDEO_CODECS=all build/build_anv.sh)
#   [outdir]                  default out/vt: the bundle is <outdir>/ArcXeVideo.bundle
#   FFMPEG_TARBALL=<file>     FFmpeg's source, ffmpeg-8.0.tar.xz from https://ffmpeg.org/releases/ (default
#                             out/ffmpeg/ffmpeg-8.0.tar.xz). This script fetches nothing.
#   VULKAN_HEADERS=<dir>      the directory that holds vulkan/vulkan.h and vk_video/ (default: Mesa's, in
#                             out/mesa-src/mesa/include)
#   VT_CODECS=av1             AV1 alone: FFmpeg is built without its H.264 and H.265 decoders and encoders, and
#                             the bundle registers and takes AV1 only. With a Mesa built with Mesa's default
#                             codecs (build/build_anv.sh without ANV_VIDEO_CODECS) nothing of H.264 or H.265
#                             is in the bundle then: that is how a release's is built. Default: all three.
#
# FFmpeg is built here with nothing in it but what the bundle uses: its H.264, H.265 and AV1 decoders with their
# Vulkan Video back ends, its Vulkan Video encoders for H.264, H.265 and AV1 (AV1's alone with VT_CODECS=av1),
# and libavutil; no program, no file
# formats, no assembly (the pictures are decoded and encoded by the card). It is built to be given Vulkan's entry
# point by what it is linked into (--enable-vulkan-static): the bundle's binary has that function and gets it
# from Mesa's driver. configure wants to see a libvulkan with the function before it believes that, so one is
# made for it from tools/arcxe-vk-icd-shim.c and used for nothing else.
#
# The bundle:
#   Contents/MacOS/ArcXeVideo                 the decoder and the encoder, FFmpeg's two libraries linked in
#                                             (LGPL-2.1-or-later: Contents/Resources/licenses says so and how to
#                                             relink)
#   Contents/MacOS/ArcXeVideoRegister         what registers them with VideoToolbox in a process that loads it
#                                             (video/ArcXeVideoRegister.c says why that is how they are found)
#   Contents/Resources/libvulkan_intel.dylib  Mesa's Vulkan driver
# Everything is signed ad hoc. Beside the bundle: <outdir>/arcxe-vt and <outdir>/arcxe-vtenc.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
ANV=${1:?usage: build/build_vt.sh <libvulkan_intel.dylib> [outdir]}
OUT=${2:-$ROOT/out/vt}
TARBALL=${FFMPEG_TARBALL:-$ROOT/out/ffmpeg/ffmpeg-8.0.tar.xz}
VKH=${VULKAN_HEADERS:-$ROOT/out/mesa-src/mesa/include}
MIN=15.0
JOBS=$(sysctl -n hw.ncpu)
[ -f "$ANV" ] || { echo "no such file: $ANV"; exit 1; }
lipo -archs "$ANV" | grep -qw x86_64 || { echo "$ANV is not built for x86_64"; exit 1; }
[ -f "$VKH/vulkan/vulkan.h" ] && [ -d "$VKH/vk_video" ] || { echo "no Vulkan headers (vulkan/, vk_video/) in $VKH"; exit 1; }
mkdir -p "$OUT" || exit 1
OUT=$(cd "$OUT" && pwd)

# 1. FFmpeg's two libraries. Kept from one run to the next: they change only with the tarball or this list.
FF="$OUT/ffmpeg"
SRC="$FF/src"
BLD="$FF/build"
CONFIG=( --arch=x86_64 --cc="xcrun clang -arch x86_64" --target-os=darwin --enable-cross-compile
  --disable-everything --disable-autodetect --disable-programs --disable-doc --disable-debug
  --disable-avformat --disable-avfilter --disable-avdevice --disable-swscale --disable-swresample
  --disable-network --disable-x86asm --disable-inline-asm --enable-pic --enable-static --disable-shared
  --enable-vulkan --enable-vulkan-static )
case "${VT_CODECS:-all}" in
    all) H26X=1; CONFIG+=( --enable-decoder=h264,hevc,av1 --enable-hwaccel=h264_vulkan,hevc_vulkan,av1_vulkan
                           --enable-encoder=h264_vulkan,hevc_vulkan,av1_vulkan ) ;;
    av1) H26X=0; CONFIG+=( --enable-decoder=av1 --enable-hwaccel=av1_vulkan --enable-encoder=av1_vulkan ) ;;
    *)   echo "VT_CODECS is all or av1, not '$VT_CODECS'"; exit 1 ;;
esac
STAMP="$(shasum -a 256 "$TARBALL" 2>/dev/null | cut -c1-16) ${CONFIG[*]}"
if [ ! -f "$BLD/libavcodec/libavcodec.a" ] || [ "$(cat "$FF/stamp" 2>/dev/null)" != "$STAMP" ]; then
    [ -f "$TARBALL" ] || { echo "no FFmpeg source: $TARBALL (ffmpeg-8.0.tar.xz from https://ffmpeg.org/releases/)"; exit 1; }
    rm -rf "$FF"; mkdir -p "$SRC" "$BLD" "$FF/stub" || exit 1
    tar -xf "$TARBALL" -C "$SRC" --strip-components 1 || { echo "cannot unpack $TARBALL"; exit 1; }
    xcrun clang -arch x86_64 -mmacosx-version-min="$MIN" -O1 -dynamiclib "$ROOT/tools/arcxe-vk-icd-shim.c" \
        -o "$FF/stub/libvulkan.dylib" || exit 1
    echo "FFmpeg: configure"
    ( cd "$BLD" && "$SRC/configure" "${CONFIG[@]}" \
        --extra-cflags="-mmacosx-version-min=$MIN -I$VKH -fvisibility=hidden" \
        --extra-ldflags="-mmacosx-version-min=$MIN -L$FF/stub" > "$FF/configure.log" 2>&1 ) ||
        { echo "FAILED: FFmpeg's configure"; tail -5 "$FF/configure.log"; tail -30 "$BLD/ffbuild/config.log" 2>/dev/null; exit 1; }
    echo "FFmpeg: build"
    make -C "$BLD" -j"$JOBS" libavcodec/libavcodec.a libavutil/libavutil.a > "$FF/make.log" 2>&1 ||
        { echo "FAILED: FFmpeg's build"; grep -E "error|Error" "$FF/make.log" | head -20; exit 1; }
    echo "$STAMP" > "$FF/stamp"
fi
grep -q "^#define CONFIG_VULKAN_STATIC 1" "$BLD/config.h" || { echo "FFmpeg was not configured for a given Vulkan entry point"; exit 1; }

# 2. The bundle. VideoToolbox's tables are packed to 4 bytes, so their pointers are not at multiples of 8:
#    the linker is told to use the fixups that allow that (it would say so and do the same on its own).
B="$OUT/ArcXeVideo.bundle"
rm -rf "$B"
mkdir -p "$B/Contents/MacOS" "$B/Contents/Resources/licenses" || exit 1
COMMON=( -arch x86_64 -mmacosx-version-min="$MIN" -O2 -g0 -Wall -Wextra -DARCXE_VIDEO_H26X="$H26X"
  -ffile-prefix-map="$ROOT"=arcxe -ffile-prefix-map="$HOME"=/build )
xcrun clang "${COMMON[@]}" -bundle -fvisibility=hidden -I"$ROOT/video" -I"$SRC" -I"$BLD" \
    "$ROOT/video/ArcXeVideoDecoder.c" "$ROOT/video/ArcXeVideoEncoder.c" "$ROOT/video/arcxe_video_common.c" \
    "$BLD/libavcodec/libavcodec.a" "$BLD/libavutil/libavutil.a" \
    -framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -lm \
    -Wl,-dead_strip -Wl,-exported_symbol,_ArcXeVideoDecoder_CreateInstance \
    -Wl,-exported_symbol,_ArcXeVideoEncoder_CreateInstance -Wl,-no_fixup_chains \
    -o "$B/Contents/MacOS/ArcXeVideo" 2> "$OUT/plugin.log" ||
    { echo "FAILED: the decoder and encoder"; grep -E "error|note:|Undefined|ld:" -A3 "$OUT/plugin.log" | head -40; exit 1; }
# (the linker says of each pointer in the packed tables that it is not aligned: that is what the tables are)
W=$(grep "warning:" "$OUT/plugin.log" | grep -vc "pointer not aligned"); [ "$W" -gt 0 ] && { echo "  the decoder and encoder: $W warnings"; grep "warning:" "$OUT/plugin.log" | grep -v "pointer not aligned" | head -8; }
# the registration: a library with nothing to call, only what it does when it is loaded
xcrun clang "${COMMON[@]}" -dynamiclib -fvisibility=hidden "$ROOT/video/ArcXeVideoRegister.c" -framework CoreFoundation \
    -install_name @rpath/ArcXeVideoRegister -o "$B/Contents/MacOS/ArcXeVideoRegister" 2> "$OUT/register.log" ||
    { echo "FAILED: the registration library"; grep -E "error|note:|Undefined|ld:" "$OUT/register.log" | head -30; exit 1; }
W=$(grep -c "warning:" "$OUT/register.log"); [ "$W" -gt 0 ] && { echo "  the registration library: $W warnings"; grep "warning:" "$OUT/register.log" | head -8; }
L=$(otool -L "$B/Contents/MacOS/ArcXeVideoRegister" | tail -n +2 | awk '{print $1}' | grep -v '^/usr/lib/\|CoreFoundation\|^@rpath/ArcXeVideoRegister' || true)
[ -z "$L" ] || { echo "the registration library links more than the C library and CoreFoundation: $L"; exit 1; }
cp "$ROOT/video/Info.plist" "$B/Contents/Info.plist" || exit 1
cp "$ANV" "$B/Contents/Resources/libvulkan_intel.dylib" || exit 1
cp "$SRC/COPYING.LGPLv2.1" "$SRC/LICENSE.md" "$B/Contents/Resources/licenses/" || exit 1
cat > "$B/Contents/Resources/licenses/FFMPEG.txt" <<EOF
Contents/MacOS/ArcXeVideo has FFmpeg's libavcodec and libavutil linked into it, from FFmpeg 8.0's
source as published (https://ffmpeg.org/releases/ffmpeg-8.0.tar.xz), unchanged, configured with:

  ${CONFIG[*]}

They are under the GNU Lesser General Public License, version 2.1 or later (COPYING.LGPLv2.1, LICENSE.md
beside this file). The rest of the bundle is ArcXe's, under the MIT licence, and its source is the ArcXe
project's video/ directory: build/build_vt.sh there builds this bundle again from that source and any FFmpeg
with the same interfaces, which is how a changed libavcodec or libavutil is put in the place of these.
EOF
EXP=$(nm -gU "$B/Contents/MacOS/ArcXeVideo" | awk '{print $3}' | sort | tr '\n' ' ')
[ "$EXP" = "_ArcXeVideoDecoder_CreateInstance _ArcXeVideoEncoder_CreateInstance " ] || { echo "the bundle's binary exports other than its two factories: $EXP"; exit 1; }
L=$(otool -L "$B/Contents/MacOS/ArcXeVideo" | tail -n +2 | awk '{print $1}' | grep -v '^/usr/lib/\|^/System/Library/' || true)
[ -z "$L" ] || { echo "the bundle's binary needs libraries that are not the system's: $L"; exit 1; }
# every program reads a plug-in, whoever built it and wherever the sources lay
chmod -R u=rwX,go=rX "$B" || exit 1
codesign --force -s - "$B/Contents/Resources/libvulkan_intel.dylib" 2>/dev/null
codesign --force -s - "$B/Contents/MacOS/ArcXeVideoRegister" 2>/dev/null
codesign --force -s - "$B" 2>/dev/null || { echo "cannot sign the bundle"; exit 1; }

# 3. The tools.
xcrun clang "${COMMON[@]}" -fobjc-arc "$ROOT/tools/arcxe-vt.m" -o "$OUT/arcxe-vt" -framework Foundation \
    -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework Metal 2> "$OUT/tool.log" ||
    { echo "FAILED: arcxe-vt"; grep -E "error|note:|Undefined|ld:" "$OUT/tool.log" | head -30; exit 1; }
W=$(grep -c "warning:" "$OUT/tool.log"); [ "$W" -gt 0 ] && { echo "  arcxe-vt: $W warnings"; grep "warning:" "$OUT/tool.log" | head -8; }
xcrun clang "${COMMON[@]}" -fobjc-arc "$ROOT/tools/arcxe-vtenc.m" -o "$OUT/arcxe-vtenc" -framework Foundation \
    -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -framework Metal 2> "$OUT/tool2.log" ||
    { echo "FAILED: arcxe-vtenc"; grep -E "error|note:|Undefined|ld:" "$OUT/tool2.log" | head -30; exit 1; }
W=$(grep -c "warning:" "$OUT/tool2.log"); [ "$W" -gt 0 ] && { echo "  arcxe-vtenc: $W warnings"; grep "warning:" "$OUT/tool2.log" | head -8; }

echo "ArcXeVideo.bundle: $(stat -f %z "$B/Contents/MacOS/ArcXeVideo") bytes + Mesa's driver $(stat -f %z "$B/Contents/Resources/libvulkan_intel.dylib") bytes, sha256 $(shasum -a 256 "$B/Contents/MacOS/ArcXeVideo" | cut -c1-16)"
echo "$B"
