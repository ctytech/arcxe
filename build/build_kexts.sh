#!/bin/bash
# Builds ArcXe.kext and ArcXeFB.kext for x86_64. The Command Line Tools are enough (no Xcode needed), and the build
# can run on an Apple silicon Mac: the result is for the Intel/OpenCore machine the card is in.
#
# Usage: build/build_kexts.sh [outdir] [min-macos: 15.0 default]        (SDKROOT=<sdk> picks another SDK)
#
# Compiler and linker flags are those of nullmoth/nvidia-macos-driver's kext builds (kexts/NMGopFB/build.sh,
# build/build_nvrm.sh), which are known to produce kexts macOS 15 and 26 load.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=${1:-$ROOT/out/kexts}
MIN=${2:-15.0}
SDK=${SDKROOT:-$(xcrun --show-sdk-path)}
KHDR="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
[ -d "$KHDR/IOKit/graphics" ] || { echo "no Kernel.framework headers in $SDK"; exit 1; }
mkdir -p "$OUT/obj" || exit 1

COMMON=( -arch x86_64 -mkernel -nostdinc -I"$KHDR"
  -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT
  -mmacosx-version-min="$MIN" -g0 -O2 -fno-builtin -fno-common
  -ffile-prefix-map="$ROOT"=arcxe -ffile-prefix-map="$HOME"=/build )
CXXFLAGS=( "${COMMON[@]}" -fapple-kext -std=c++17 -fno-rtti -fno-exceptions
  -Wall -Wno-unused-parameter -Wno-inconsistent-missing-override -Wno-unused-function
  -I"$ROOT/kexts/ArcXe" )         # (ArcXe.cpp includes ArcXeFB's plain-C header, which includes arcxe_bridge.h)
# The core is C: Linux's register headers (vendor/linux) do not compile as C++.
CFLAGS=( "${COMMON[@]}" -std=gnu11 -Wall -Wextra -Wno-unused-parameter
  -I"$ROOT/kexts/ArcXe" -I"$ROOT/kexts/ArcXe/compat" -I"$ROOT/kexts/ArcXe/os" -I"$ROOT/kexts/ArcXe/core"
  -I"$ROOT/vendor/linux/drivers/gpu/drm/xe" -I"$ROOT/vendor/linux/include/uapi/drm" )

fail=0
# compile <kext> <source> [extra flags...]: one object per source, errors shown, warnings counted
compile() {
    local kext=$1 src=$2; shift 2
    local obj="$OUT/obj/$kext-$(basename "${src%.*}").o" log="$OUT/obj/$kext-$(basename "${src%.*}").log"
    case "$src" in
        *.c)   xcrun clang   "${CFLAGS[@]}"   "$@" -c "$src" -o "$obj" 2> "$log" ;;
        *.cpp) xcrun clang++ "${CXXFLAGS[@]}" "$@" -c "$src" -o "$obj" 2> "$log" ;;
    esac
    if [ $? -ne 0 ]; then
        echo "COMPILE FAILED: ${src#$ROOT/}"; grep -E "error|note:" "$log" | head -20; fail=1; return 1
    fi
    local w; w=$(grep -c ": warning:" "$log")
    [ "$w" -gt 0 ] && { echo "  ${src#$ROOT/}: $w warnings"; grep ": warning:" "$log" | head -5; }
    OBJS+=( "$obj" )
}

# link <kext>: bundle, Info.plist, and a list of what the kernel must provide
link() {
    local kext=$1 k="$OUT/$1.kext"
    rm -rf "$k"; mkdir -p "$k/Contents/MacOS"
    xcrun clang++ -arch x86_64 -mmacosx-version-min="$MIN" -fapple-kext -nostdlib \
        -Xlinker -kext -lkmodc++ -lkmod -lcc_kext "${OBJS[@]}" -o "$k/Contents/MacOS/$kext" 2> "$OUT/obj/$kext.link.log"
    if [ $? -ne 0 ]; then echo "LINK FAILED: $kext"; head -20 "$OUT/obj/$kext.link.log"; fail=1; return 1; fi
    cp "$ROOT/kexts/$kext/Info.plist" "$k/Contents/Info.plist"
    # The version compiled into the binary (kmod_info) and the one in Info.plist must be the same string.
    local pv sv
    pv=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$k/Contents/Info.plist")
    sv=$(grep -h -m1 -E '^#define ARCXE(FB)?_VERSION ' "$ROOT/kexts/$kext/$kext.cpp" | cut -d'"' -f2)
    [ "$pv" = "$sv" ] || { echo "$kext: Info.plist says $pv, the source says $sv"; fail=1; }
    plutil -lint "$k/Contents/Info.plist" > /dev/null || { echo "bad Info.plist: $kext"; fail=1; }
    nm -u "$k/Contents/MacOS/$kext" | sed 's/^ *//' | LC_ALL=C sort > "$OUT/$kext.imports.txt"
    echo "$kext.kext: $(lipo -archs "$k/Contents/MacOS/$kext"), $(stat -f %z "$k/Contents/MacOS/$kext") bytes," \
         "$(nm "$k/Contents/MacOS/$kext" | grep -c gMetaClass) classes," \
         "kmod_info $(nm "$k/Contents/MacOS/$kext" | grep -c ' _kmod_info$')," \
         "$(wc -l < "$OUT/$kext.imports.txt" | tr -d ' ') imports ($OUT/$kext.imports.txt)"
}

OBJS=()
for src in "$ROOT"/kexts/ArcXe/core/*.c "$ROOT/kexts/ArcXe/os-xnu.cpp" "$ROOT/kexts/ArcXe/ArcXe.cpp"; do
    compile ArcXe "$src"
done
[ $fail -eq 0 ] && link ArcXe

OBJS=()
compile ArcXeFB "$ROOT/kexts/ArcXeFB/ArcXeFB.cpp" -I"$ROOT/kexts/ArcXe"
[ $fail -eq 0 ] && link ArcXeFB

exit $fail
