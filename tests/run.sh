#!/bin/bash
# Builds the ArcXe core for this machine and runs it against the DG2 model (tests/host/mock_os.c). No hardware and
# no kernel are involved. Usage: tests/run.sh [-v] [firmware file]
#
# The undefined-behaviour sanitizer is always on. ARCXE_ASAN=1 adds the address sanitizer; it is off by default
# because its runtime hangs at start-up on some macOS / Command Line Tools pairings.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT="$ROOT/out/tests"
mkdir -p "$OUT"
cd "$ROOT"
SAN="-fsanitize=undefined -fno-sanitize-recover=undefined"
[ "${ARCXE_ASAN:-0}" = 1 ] && SAN="$SAN -fsanitize=address"
# shellcheck disable=SC2086
clang -std=gnu11 -O1 -g $SAN \
    -Wall -Wextra -Werror -Wno-unused-parameter \
    -Ikexts/ArcXe -Imetal -Imetal/driver -Ikexts/ArcXe/compat -Ikexts/ArcXe/os -Ikexts/ArcXe/core -Ikexts/ArcXeFB -Ivendor/linux/drivers/gpu/drm/xe -Ivendor/linux/include/uapi/drm -Itests/host \
    kexts/ArcXe/core/*.c tests/host/mock_os.c tests/host/mock_display.c tests/host/test_core.c -o "$OUT/test_core"
"$OUT/test_core" "$@"
