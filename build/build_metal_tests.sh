#!/bin/bash
# Builds tools/arcxe-metal, the Metal test program (tools/arcxe-metal.m and its parts in tools/metal/), twice:
#   out/metal/arcxe-metal       x86_64, for the machine with the card
#   out/metal/arcxe-metal-ref   this Mac's own architecture, to run the same checks on this Mac's own Metal device
#                               (out/metal/arcxe-metal-ref --ref --all): a check that fails there is a wrong check
# and out/metal/arcxe-gate-probe with libarcxe-gate-probe.dylib (x86_64): the bundle's gate asked from a process
# that is to be refused, without the service (tools/arcxe-gate-probe.m); and out/metal/arcxe-webkit (x86_64): the
# checks of tests/browser/ in a WKWebView, which WebKit's own GPU process draws (tools/arcxe-webkit.m); and
# out/metal/arcxe-bench (x86_64) with arcxe-bench-ref (this Mac's architecture): the benchmark (tools/arcxe-bench.m).
# The Command Line Tools are enough. Usage: build/build_metal_tests.sh [outdir]
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=${1:-$ROOT/out/metal}
mkdir -p "$OUT" || exit 1
FLAGS=( -O2 -g0 -Wall -Wextra -Wno-unused-parameter -fobjc-arc -mmacosx-version-min=15.0 -I"$ROOT/tools/metal" )
SRC=( "$ROOT/tools/arcxe-metal.m" "$ROOT"/tools/metal/*.m )
# (the last eight are what the part "frameworks" hands the device to: Apple's own frameworks, on every Mac)
LIBS=( -framework Metal -framework Foundation -framework IOKit -framework CoreImage -framework CoreGraphics -framework ImageIO
       -framework MetalKit -framework ModelIO -framework MetalPerformanceShaders -framework SpriteKit -framework SceneKit
       -framework AppKit -framework IOSurface -framework QuartzCore -framework CoreText -framework CoreVideo )
fail=0
build() {   # build <arch> <output>
    local log="$OUT/tests-$1.log"
    if ! xcrun clang -arch "$1" "${FLAGS[@]}" "${SRC[@]}" "${LIBS[@]}" -o "$2" 2> "$log"; then
        echo "FAILED: $(basename "$2")"; grep -E "error|Undefined|ld:" "$log" | head -30; fail=1; return
    fi
    local w; w=$(grep -c "warning:" "$log")
    [ "$w" -gt 0 ] && { echo "  $(basename "$2"): $w warnings"; grep -A3 "warning:" "$log" | head -40; }
    echo "$(basename "$2"): $(stat -f %z "$2") bytes, $1"
}
build x86_64 "$OUT/arcxe-metal"
build "$(uname -m)" "$OUT/arcxe-metal-ref"

# The benchmark (tools/arcxe-bench.m): how fast the card does a few plain things through Metal, for the machine with
# the card and for this Mac's own device (arcxe-bench-ref --ref).
BENCH=( -O2 -g0 -Wall -Wextra -Wno-unused-parameter -fobjc-arc -mmacosx-version-min=15.0 )
if xcrun clang -arch x86_64 "${BENCH[@]}" "$ROOT/tools/arcxe-bench.m" -framework Metal -framework Foundation -framework IOKit \
        -o "$OUT/arcxe-bench" 2> "$OUT/tests-bench.log" &&
   xcrun clang -arch "$(uname -m)" "${BENCH[@]}" "$ROOT/tools/arcxe-bench.m" -framework Metal -framework Foundation -framework IOKit \
        -o "$OUT/arcxe-bench-ref" 2>> "$OUT/tests-bench.log"; then
    grep -A3 "warning:" "$OUT/tests-bench.log" | head -20
    codesign -f -s - "$OUT/arcxe-bench" 2>> "$OUT/tests-bench.log" && echo "arcxe-bench: x86_64; arcxe-bench-ref: $(uname -m)"
else
    echo "FAILED: arcxe-bench"; grep -E "error|Undefined|ld:" "$OUT/tests-bench.log" | head; fail=1
fi

# The gate probe (tools/arcxe-gate-probe.m): what a process that is refused sees of the bundle, without the
# service. A program, and the same as a library to be inserted into a program that is not ours.
PROBE=( -arch x86_64 -O2 -g0 -Wall -Wextra -Wno-unused-parameter -fobjc-arc -mmacosx-version-min=15.0 )
xcrun clang "${PROBE[@]}" "$ROOT/tools/arcxe-gate-probe.m" -framework Foundation -o "$OUT/arcxe-gate-probe" 2> "$OUT/tests-probe.log" &&
xcrun clang "${PROBE[@]}" -DARCXE_GATE_PROBE_DYLIB -dynamiclib "$ROOT/tools/arcxe-gate-probe.m" -framework Foundation \
    -install_name @rpath/libarcxe-gate-probe.dylib -o "$OUT/libarcxe-gate-probe.dylib" 2>> "$OUT/tests-probe.log" ||
    { echo "FAILED: arcxe-gate-probe"; grep -E "error|Undefined|ld:" "$OUT/tests-probe.log" | head; fail=1; }
grep "warning:" "$OUT/tests-probe.log" | head
# Signed ad hoc, as the bundle is: the linker signs nothing for x86_64, and a process that requires library
# validation maps no file without a code hash, whatever the machine's AMFI boot arguments say.
codesign -f -s - "$OUT/libarcxe-gate-probe.dylib" "$OUT/arcxe-gate-probe" 2>> "$OUT/tests-probe.log" || { echo "FAILED: signing the gate probe"; fail=1; }
[ $fail -eq 0 ] && echo "arcxe-gate-probe, libarcxe-gate-probe.dylib: x86_64"

# The WebKit check (tools/arcxe-webkit.m): a web view's canvases, WebGL and WebGPU, drawn by WebKit's GPU process.
if xcrun clang "${PROBE[@]}" "$ROOT/tools/arcxe-webkit.m" -framework AppKit -framework WebKit -framework Foundation \
        -o "$OUT/arcxe-webkit" 2> "$OUT/tests-webkit.log"; then
    grep -A3 "warning:" "$OUT/tests-webkit.log" | head -20
    codesign -f -s - "$OUT/arcxe-webkit" 2>> "$OUT/tests-webkit.log" && echo "arcxe-webkit: x86_64"
else
    echo "FAILED: arcxe-webkit"; grep -E "error|Undefined|ld:" "$OUT/tests-webkit.log" | head; fail=1
fi
exit $fail
