#!/bin/bash
# Makes tools/metal/amt_metallib.h (a .metallib as a C array, for the test "gaps.metallib") from
# tools/metal/amt_metallib.metal with tools/metal/gen/amt_metallib_gen.m. The header is checked in; this is how it is
# made again. Run it where the library should be compiled: on the machine with the card (the older macOS, whose
# libraries the newer one loads), with the driver serving processes and the bundle built:
#   tools/metal/amt_metallib.sh out/metal/ArcXeMTLDriver.bundle
# or without an argument on a Mac with a Metal device of Apple's.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
xcrun clang -fobjc-arc -mmacosx-version-min=15.0 "$HERE/gen/amt_metallib_gen.m" -framework Foundation -framework Metal -framework IOKit -o "$T/gen"
ARCXE_METAL=1 "$T/gen" "$HERE/amt_metallib.metal" "$HERE/amt_metallib.h" "$@"
