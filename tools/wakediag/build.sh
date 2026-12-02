#!/bin/bash
# Builds WakeDiag.kext (a diagnostic, not part of the driver) into out/wakediag/, with the driver's compiler flags.
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
SRC="$ROOT/tools/wakediag"
OUT=${1:-$ROOT/out/wakediag}
MIN=15.0
SDK=${SDKROOT:-$(xcrun --show-sdk-path)}
KHDR="$SDK/System/Library/Frameworks/Kernel.framework/Headers"
[ -d "$KHDR/IOKit/pci" ] || { echo "no Kernel.framework headers in $SDK"; exit 1; }
mkdir -p "$OUT/obj" || exit 1
K="$OUT/WakeDiag.kext"

xcrun clang++ -arch x86_64 -mkernel -nostdinc -I"$KHDR" \
    -DKERNEL -DKERNEL_PRIVATE -DDRIVER_PRIVATE -DAPPLE -DNeXT \
    -mmacosx-version-min="$MIN" -g0 -O2 -fno-builtin -fno-common \
    -ffile-prefix-map="$ROOT"=arcxe -ffile-prefix-map="$HOME"=/build \
    -fapple-kext -std=c++17 -fno-rtti -fno-exceptions \
    -Wall -Wno-unused-parameter -Wno-inconsistent-missing-override -Wno-unused-function -Wno-deprecated-declarations \
    -c "$SRC/WakeDiag.cpp" -o "$OUT/obj/WakeDiag.o" || exit 1
rm -rf "$K"; mkdir -p "$K/Contents/MacOS"
xcrun clang++ -arch x86_64 -mmacosx-version-min="$MIN" -fapple-kext -nostdlib \
    -Xlinker -kext -lkmodc++ -lkmod -lcc_kext "$OUT/obj/WakeDiag.o" -o "$K/Contents/MacOS/WakeDiag" || exit 1
cp "$SRC/Info.plist" "$K/Contents/Info.plist"
pv=$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$K/Contents/Info.plist")
sv=$(grep -m1 -E '^#define WAKEDIAG_VERSION ' "$SRC/WakeDiag.cpp" | cut -d'"' -f2)
[ "$pv" = "$sv" ] || { echo "Info.plist says $pv, the source says $sv"; exit 1; }
plutil -lint "$K/Contents/Info.plist" > /dev/null || exit 1
nm -u "$K/Contents/MacOS/WakeDiag" | sed 's/^ *//' | LC_ALL=C sort > "$OUT/WakeDiag.imports.txt"
echo "$K: $(stat -f %z "$K/Contents/MacOS/WakeDiag") bytes, $(wc -l < "$OUT/WakeDiag.imports.txt" | tr -d ' ') imports"
