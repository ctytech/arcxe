#!/bin/bash
# Builds ArcXeMTLDriver.bundle for x86_64: the Metal driver plugin Metal.framework loads for the ArcXe accelerator
# service (metal/, docs/HOW-IT-WORKS.md section 8). The Command Line Tools are enough, and the build can run on an
# Apple silicon Mac.
#
# Usage: build/build_metal.sh <libvulkan_intel.dylib> [outdir] [mesa tree]
#   <libvulkan_intel.dylib>   Mesa's Intel Vulkan driver for ArcXe, as build/build_anv.sh writes it
#   [outdir]                  default out/metal: the bundle is <outdir>/ArcXeMTLDriver.bundle
#   [mesa tree]               where Mesa's include/vulkan is (default out/mesa-src/mesa): only the headers are used
#   TRANSLATOR=<libnvmtl_translate.dylib>   put this shader translator into the bundle, as build/build_translator.sh
#                             writes it (without one the driver makes devices, buffers and textures, and no
#                             library of shaders). It is LGPL-3.0-or-later: its licence texts go in with it.
#   VIDEO=<ArcXeVideo.bundle>               put the card's VideoToolbox decoder and encoder into the bundle, as
#                             build/build_vt.sh writes them: a process that gets a Metal device then also has
#                             H.264, H.265 and AV1 decoded and encoded by the card (AV1 alone if the bundle
#                             was built with VT_CODECS=av1, as a release's is)
#                             (docs/HOW-IT-WORKS.md "VideoToolbox"). It holds FFmpeg's libraries
#                             (LGPL-2.1-or-later) and a Mesa of its own with the video codecs; its licence texts are in it.
#
# The bundle:
#   Contents/MacOS/ArcXeMTLDriver             the class Metal asks for; decides which process gets a device
#   Contents/Resources/libarcxe_metal.dylib   the driver: Metal's objects on Vulkan
#   Contents/Resources/libvulkan_intel.dylib  Mesa's Vulkan driver
#   Contents/Resources/libnvmtl_translate.dylib, licenses/   the shader translator and its licence, with TRANSLATOR
#   Contents/Resources/ArcXeVideo.bundle                    the video decoder and encoder, with VIDEO
# Everything is signed ad hoc (the linker's own signature is replaced, so that the bundle has one seal).
# Beside the bundle: <outdir>/arcxe-xlate, the driver's shader path as a command (tools/arcxe-xlate.m).
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
ANV=${1:?usage: build/build_metal.sh <libvulkan_intel.dylib> [outdir] [mesa tree]}
OUT=${2:-$ROOT/out/metal}
MESA=${3:-$ROOT/out/mesa-src/mesa}
MIN=15.0
[ -f "$ANV" ] || { echo "no such file: $ANV"; exit 1; }
lipo -archs "$ANV" | grep -qw x86_64 || { echo "$ANV is not built for x86_64"; exit 1; }
[ -f "$MESA/include/vulkan/vulkan.h" ] || { echo "no Vulkan headers in $MESA/include"; exit 1; }

B="$OUT/ArcXeMTLDriver.bundle"
OBJ="$OUT/obj"
rm -rf "$B" "$OBJ"
mkdir -p "$B/Contents/MacOS" "$B/Contents/Resources" "$OBJ" || exit 1

COMMON=( -arch x86_64 -mmacosx-version-min="$MIN" -O2 -g0 -fobjc-arc -Wall -Wextra -Wno-unused-parameter
  -ffile-prefix-map="$ROOT"=arcxe -ffile-prefix-map="$HOME"=/build )
fail=0
# run <log name> <what> <command...>: errors shown, warnings counted and shown
run() {
    local log="$OBJ/$1.log" what=$2; shift 2
    if ! "$@" 2> "$log"; then
        echo "FAILED: $what"; grep -E "error|note:|Undefined|ld:" "$log" | head -30; fail=1; return 1
    fi
    local w; w=$(grep -c "warning:" "$log")
    [ "$w" -gt 0 ] && { echo "  $what: $w warnings"; grep "warning:" "$log" | head -8; }
    return 0
}

# 1. The bundle's own binary. It links Metal for _MTLDevice, the class its class must be a subclass of.
run gate "the bundle's binary" xcrun clang "${COMMON[@]}" -bundle -I"$ROOT/metal" -I"$ROOT/kexts/ArcXe" "$ROOT/metal/ArcXeMTLDriver.m" \
    -framework Foundation -framework Metal -framework IOKit -o "$B/Contents/MacOS/ArcXeMTLDriver"

# 2. The driver. The Metal protocols have many more methods than this stage implements: the two warnings about
#    that are off, and a method that is not there says so when it is called (AXMObject). Every other warning is on.
run driver "the driver" xcrun clang "${COMMON[@]}" -dynamiclib -Wno-protocol -Wno-objc-protocol-property-synthesis \
    -I"$ROOT/metal" -I"$ROOT/metal/driver" -I"$MESA/include" -I"$ROOT/kexts/ArcXe" \
    "$ROOT/metal/driver/AXMDevice.m" "$ROOT/metal/driver/AXMResources.m" "$ROOT/metal/driver/AXMLibrary.m" \
    "$ROOT/metal/driver/AXMCommands.m" "$ROOT/metal/driver/AXMArgument.m" "$ROOT/metal/driver/AXMIndirect.m" \
    "$ROOT/metal/driver/AXMArchive.m" "$ROOT/metal/driver/AXMFunctions.m" "$ROOT/metal/driver/AXMAccel.m" \
    "$ROOT/metal/driver/axm_translate.m" \
    "$ROOT/metal/driver/axm_store.m" \
    "$ROOT/metal/driver/axm_vk.c" "$ROOT/metal/driver/axm_pipe.c" \
    -framework Foundation -framework Metal -framework IOKit -framework IOSurface -framework QuartzCore \
    -install_name @loader_path/libarcxe_metal.dylib -o "$B/Contents/Resources/libarcxe_metal.dylib"
[ $fail -eq 0 ] || exit 1

cp "$ANV" "$B/Contents/Resources/libvulkan_intel.dylib" || exit 1
# the licences of what the bundle holds: this project's (the driver) and Mesa's
mkdir -p "$B/Contents/Resources/licenses" || exit 1
cp "$ROOT/LICENSE" "$B/Contents/Resources/licenses/ArcXe-LICENSE-MIT.txt" || exit 1
cp "$ROOT/licenses/Mesa-license.rst" "$B/Contents/Resources/licenses/" || exit 1
if [ -n "${TRANSLATOR:-}" ]; then
    [ -f "$TRANSLATOR" ] || { echo "no such file: $TRANSLATOR"; exit 1; }
    cp "$TRANSLATOR" "$B/Contents/Resources/libnvmtl_translate.dylib" || exit 1
    # its licence texts and those of what it is built with, as build/build_translator.sh put them beside it
    [ -f "$(dirname "$TRANSLATOR")/licenses/translator-LGPL-3.0.txt" ] || { echo "no licenses/ beside $TRANSLATOR"; exit 1; }
    cp "$(dirname "$TRANSLATOR")"/licenses/* "$B/Contents/Resources/licenses/" || exit 1
fi
if [ -n "${VIDEO:-}" ]; then
    for f in Contents/MacOS/ArcXeVideoRegister Contents/MacOS/ArcXeVideo Contents/Resources/libvulkan_intel.dylib; do
        [ -f "$VIDEO/$f" ] || { echo "$VIDEO is not ArcXeVideo.bundle (no $f)"; exit 1; }
    done
    codesign --verify --strict "$VIDEO" 2> /dev/null || { echo "$VIDEO: the signature does not verify; run build/build_vt.sh again"; exit 1; }
    cp -R "$VIDEO" "$B/Contents/Resources/ArcXeVideo.bundle" || exit 1
fi
cp "$ROOT/metal/Info.plist" "$B/Contents/Info.plist" || exit 1
plutil -lint "$B/Contents/Info.plist" > /dev/null || { echo "bad Info.plist"; exit 1; }
chmod -R go-w "$B"

# The class the kext names must be the one in the binary, and the bundle's name the one the kext names.
plugin=$(sed -n 's/^#define ARCXE_METAL_PLUGIN  *"\(.*\)".*/\1/p' "$ROOT/kexts/ArcXe/arcxe_metal.h")
class=$(sed -n 's/^#define ARCXE_METAL_PLUGIN_CLASS  *"\(.*\)".*/\1/p' "$ROOT/kexts/ArcXe/arcxe_metal.h")
[ "$plugin.bundle" = "$(basename "$B")" ] || { echo "the kext names $plugin, the bundle is $(basename "$B")"; fail=1; }
nm -arch x86_64 "$B/Contents/MacOS/ArcXeMTLDriver" | grep -q "_OBJC_CLASS_\$_$class\$" || { echo "the binary has no class $class"; fail=1; }
[ "$(/usr/libexec/PlistBuddy -c 'Print :NSPrincipalClass' "$B/Contents/Info.plist")" = "$class" ] || { echo "Info.plist names another class"; fail=1; }
# Nothing may be linked that is not on every Mac.
for f in "$B/Contents/MacOS/ArcXeMTLDriver" "$B/Contents/Resources/libarcxe_metal.dylib"; do
    otool -L "$f" | tail -n +2 | awk '{print $1}' | grep -v -E '^(/System/Library/Frameworks/|/usr/lib/|@loader_path/)' \
        && { echo "$(basename "$f") links the above, which not every Mac has"; fail=1; }
done

for f in "$B/Contents/Resources/"*.dylib; do codesign -f -s - "$f" 2> "$OBJ/sign.log" || { cat "$OBJ/sign.log"; fail=1; }; done
codesign -f -s - "$B" 2> "$OBJ/sign.log" || { cat "$OBJ/sign.log"; fail=1; }
codesign --verify --strict "$B" 2> "$OBJ/verify.log" || { cat "$OBJ/verify.log"; fail=1; }
[ $fail -eq 0 ] || exit 1

# 3. For development: the driver's way from Metal source to SPIR-V as a command, on any Mac and without the card
#    (tools/arcxe-xlate.m). Not part of the bundle.
run xlate "arcxe-xlate" xcrun clang "${COMMON[@]}" -I"$ROOT/metal" -I"$ROOT/metal/driver" -I"$MESA/include" \
    "$ROOT/tools/arcxe-xlate.m" "$ROOT/metal/driver/axm_translate.m" -framework Foundation -framework Metal -o "$OUT/arcxe-xlate"
[ $fail -eq 0 ] || exit 1

echo "ArcXeMTLDriver.bundle: $(du -sh "$B" | cut -f1), signed ad hoc"
for f in "$B/Contents/MacOS/ArcXeMTLDriver" "$B/Contents/Resources/"*.dylib; do
    printf '  %-28s %9s bytes  sha256 %s\n' "$(basename "$f")" "$(stat -f %z "$f")" "$(shasum -a 256 "$f" | cut -c1-16)"
done
