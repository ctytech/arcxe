#!/bin/bash
# Khronos's Vulkan conformance tests (dEQP-VK, from VK-GL-CTS) for x86_64 macOS, to be run against
# libvulkan_intel.dylib on ArcXe (tests/cts/). Nothing is installed outside <out dir>.
#
# usage: build/build_deqp.sh <toolchain dir> <out dir> fetch|build|pack
#
#   fetch   downloads VK-GL-CTS at the release below and what its own external/fetch_sources.py pulls in, each
#           at the commit or with the checksum that script names (read at the tag), and two commits Mesa's CI
#           applies on top. About 85 MB to download, 1.8 GB on disk. Nothing else in this repository downloads
#           them; run it yourself, once.
#   build   cross-compiles deqp-vk for x86_64 with Apple's clang and the CMake and Ninja of <toolchain dir>
#           (build/anv_toolchain.sh), in <out dir>/build.
#   pack    collects what the machine with the card needs into <out dir>/pack: deqp-vk (stripped), its data
#           directory, the case lists of the subset (tests/cts/subset.txt), the shim that stands in for a Vulkan
#           loader, and tests/cts/. About 110 MB; the driver, libvulkan_intel.dylib, is put beside the shim.
#
# Which release: the one Mesa's own CI builds at the commit in anv/MESA_BASE
# (.gitlab-ci/container/build-deqp.sh: DEQP_VK_VERSION), so that Mesa's expectation lists (src/intel/ci/) are
# about the same tests. ANV reports Vulkan 1.4 on a DG2.
set -euo pipefail

T=${1:?toolchain dir}; OUT=${2:?out dir}; WHAT=${3:?fetch, build or pack}
HERE=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
S=$OUT/VK-GL-CTS

CTS_URL=https://github.com/KhronosGroup/VK-GL-CTS.git
CTS_TAG=vulkan-cts-1.4.6.2
CTS_COMMIT=f6a29701220f34dd1407513bfe80d74ca7b392ce

# external/fetch_sources.py at that tag, its GitRepo entries: directory | URL | commit | what to ask the server for
# (the commit itself, or the tag the script names). Vulkan-ValidationLayers is left out, as the script leaves it
# out unless asked (--include-vvl).
REPOS="
spirv-tools|https://github.com/KhronosGroup/SPIRV-Tools.git|2d14d2e76aa7de72404b17078eda15c20a6a0389|
glslang|https://github.com/KhronosGroup/glslang.git|715c8500e7cd67f2eba9e60e98852a1ed49d2f15|
spirv-headers|https://github.com/KhronosGroup/SPIRV-Headers.git|6dd7ba990830f7c15ac1345ff3b43ef6ffdad216|
vulkan-docs|https://github.com/KhronosGroup/Vulkan-Docs.git|4abe0260bbd8e59930786eed645481808a3fe6f1|
amber|https://github.com/google/amber.git|53a4c8934bf7335d27c694e9fdac9ae1b180c0d2|
jsoncpp|https://github.com/open-source-parsers/jsoncpp.git|9059f5cad030ba11d37818847443a53918c327b1|
vulkan-video-samples|https://github.com/KhronosGroup/Vulkan-Video-Samples.git|aaf915a0e08d679d1e8b835c30e6a346ab0c7ad2|refs/tags/v0.3.9
video_generator|https://github.com/Igalia/video_generator.git|426300e12a5cc5d4676807039a1be237a2b68187|
"
# its SourcePackage and SourceFile entries: directory | file | URL | sha256 (the script's own)
FILES="
zlib|zlib-1.2.13.tar.gz|https://github.com/madler/zlib/releases/download/v1.2.13/zlib-1.2.13.tar.gz|b3a24de97a8fdbc835b9833169501030b8977031bcb54b3b3ac13740f846ab30
libpng|v1.6.50.tar.gz|https://github.com/pnggroup/libpng/archive/refs/tags/v1.6.50.tar.gz|71158e53cfdf2877bc99bcab33641d78df3f48e6e0daad030afe9cb8c031aa46
renderdoc|renderdoc_app.h|https://raw.githubusercontent.com/baldurk/renderdoc/v1.1/renderdoc/api/app/renderdoc_app.h|e7b5f0aa5b1b0eadc63a1c624c0ca7f5af133aa857d6a4271b0ef3d0bdb6868e
"
# Commits of VK-GL-CTS's main branch that Mesa's CI applies to this release (vk_cts_commits_to_backport), the two
# that change tests: "Check requirements in checkSupport", parts 11 (binding_model) and 12
# (conditional_rendering). Its other two are for Android and for GCC.
BACKPORTS="541ed0874565d642069c59fe3b31fc42f495a470 b1a2490aaa2cc0429dca4f8efcce7e0d4a9e619f"

# A repository at one commit: only that commit is fetched, and git checks what arrives against its id.
fetch_commit() {
  local dir=$1 url=$2 commit=$3 ref=${4:-$3} got
  if [ "$(git -C "$dir" rev-parse -q --verify HEAD 2>/dev/null || true)" = "$commit" ]; then return 0; fi
  [ ! -e "$dir" ] || { echo "STOP: $dir exists and is not at $commit; look at it, then remove it"; exit 3; }
  mkdir -p "$dir"
  git -C "$dir" init -q
  git -C "$dir" fetch -q --depth 1 "$url" "$ref"
  got=$(git -C "$dir" rev-parse 'FETCH_HEAD^{commit}')
  [ "$got" = "$commit" ] || { echo "STOP: $url $ref is commit $got, expected $commit"; exit 3; }
  git -C "$dir" -c advice.detachedHead=false checkout -q --detach "$got"
  echo "fetched $(basename "$(dirname "$dir")")/$(basename "$dir") at $commit: $(du -sh "$dir" | cut -f1)"
}

case $WHAT in
fetch)
  fetch_commit "$S" "$CTS_URL" "$CTS_COMMIT" "refs/tags/$CTS_TAG"
  while IFS='|' read -r name url commit ref; do
    [ -n "$name" ] || continue
    fetch_commit "$S/external/$name/src" "$url" "$commit" "$ref"
  done <<< "$REPOS"
  while IFS='|' read -r name file url sum; do
    [ -n "$name" ] || continue
    P=$S/external/$name/packages
    mkdir -p "$P"
    [ -f "$P/$file" ] || curl -fL --retry 5 --retry-delay 5 -A curl -o "$P/$file" "$url"
    got=$(shasum -a 256 "$P/$file" | cut -d' ' -f1)
    [ "$got" = "$sum" ] || { echo "STOP: $file has sha256 $got, expected $sum"; exit 3; }
    if [ ! -d "$S/external/$name/src" ]; then
      mkdir -p "$S/external/$name/src"
      case $file in
        *.tar.gz) tar -xzf "$P/$file" -C "$S/external/$name/src" --strip-components 1 ;;
        *)        cp "$P/$file" "$S/external/$name/src/$file" ;;
      esac
    fi
    echo "fetched $name: $file, sha256 as listed"
  done <<< "$FILES"
  # what the script's postExtractLibpng does
  cp "$S/external/libpng/src/scripts/pnglibconf.h.prebuilt" "$S/external/libpng/src/pnglibconf.h"
  mkdir -p "$OUT/patches"
  for c in $BACKPORTS; do
    [ -f "$OUT/patches/$c.patch" ] || curl -fL --retry 5 --retry-delay 5 -A curl -o "$OUT/patches/$c.patch" "https://github.com/KhronosGroup/VK-GL-CTS/commit/$c.patch"
    head -1 "$OUT/patches/$c.patch" | grep -q "^From $c " || { echo "STOP: $OUT/patches/$c.patch does not start with 'From $c'"; exit 3; }
    echo "fetched patch $c: $(stat -f %z "$OUT/patches/$c.patch") bytes"
  done
  echo "fetched into $OUT: $(du -sh "$OUT" | cut -f1). Read the two patches in $OUT/patches before 'build' applies them."
  ;;
build)
  T=$(cd "$T" && pwd)
  CMAKE=$(ls -d "$T"/cmake/cmake-*/CMake.app/Contents/bin/cmake 2>/dev/null | head -1)
  [ -x "$CMAKE" ] && [ -x "$T/ninja/ninja" ] && [ -x "$T/venv/bin/python" ] ||
    { echo "STOP: $T has no CMake, Ninja and Python (build/anv_toolchain.sh $T build)"; exit 2; }
  [ "$(git -C "$S" rev-parse -q --verify HEAD 2>/dev/null || true)" = "$CTS_COMMIT" ] ||
    { echo "STOP: $S is not VK-GL-CTS at $CTS_COMMIT ($0 $T $OUT fetch)"; exit 2; }
  for c in $BACKPORTS; do
    if git -C "$S" apply --reverse --check "$OUT/patches/$c.patch" 2>/dev/null; then
      echo "patch $c is in the tree"
    else
      git -C "$S" apply "$OUT/patches/$c.patch" || { echo "STOP: $OUT/patches/$c.patch does not apply"; exit 3; }
      echo "applied patch $c"
    fi
  done
  JOBS=${DEQP_JOBS:-$(sysctl -n hw.ncpu)}
  B=$OUT/build
  # The compiler is Apple's, named by path, for x86_64 whatever this machine is. The CTS takes the CPU from the
  # pointer size and the OS from CMake (its macOS platform, framework/platform/osx); its build generates the
  # Vulkan headers it tests with from Vulkan-Docs' vk.xml, with the toolchain's Python. On macOS the CTS itself
  # leaves the video tests out of the build.
  export PATH="$T/venv/bin:$T/ninja:$PATH"
  "$CMAKE" -S "$S" -B "$B" -G Ninja "-DCMAKE_MAKE_PROGRAM=$T/ninja/ninja" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
    -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
    -DDEQP_TARGET=default -DDE_CPU=DE_CPU_X86_64 "-DPYTHON_EXECUTABLE=$T/venv/bin/python" "-DPython3_EXECUTABLE=$T/venv/bin/python" \
    -DCMAKE_DISABLE_FIND_PACKAGE_PNG=ON "-DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew;/usr/local;/opt/local" \
    > "$OUT/cmake.log" 2>&1 || { echo "STOP: cmake failed"; tail -30 "$OUT/cmake.log"; exit 4; }
  # Nothing of this machine's may get into the build. The CTS looks for a zlib and a libpng on the machine before
  # it uses the ones it fetched, and its subprojects look for a Python: on a Mac with Homebrew the first
  # configuration found /opt/homebrew's libpng (an arm64 library, and its headers on every compiler command
  # line) and Homebrew's Python. The search for libpng is switched off above (the fetched 1.6.50 is built), those
  # prefixes are ignored, and this looks for what is left. zlib is the SDK's, which every Mac has, as in the
  # Mesa build: the zlib 1.2.13 the CTS fetches does not compile against a current macOS SDK (its zutil.h
  # defines fdopen away on a Mac), so on macOS the CTS has always run with the system's.
  if grep -q '/opt/homebrew/\|/usr/local/include\|/usr/local/lib\|/usr/local/opt\|/opt/local/include\|/opt/local/lib' "$B/build.ninja"; then
    echo "STOP: the build uses something outside the SDK and $OUT (remove $B and build again):"
    grep -o '[^ ;=]*\(/opt/homebrew/\|/usr/local/include\|/usr/local/lib\|/usr/local/opt\|/opt/local/include\|/opt/local/lib\)[^ ;]*' "$B/build.ninja" | sort | uniq -c | sort -rn | head -5
    exit 4
  fi
  "$T/ninja/ninja" -C "$B" -j"$JOBS" deqp-vk > "$OUT/build.log" 2>&1 ||
    { echo "STOP: the build failed"; grep -m5 -B2 -A12 'error:\|^FAILED' "$OUT/build.log" | cut -c1-400; exit 4; }
  D=$B/external/vulkancts/modules/vulkan/deqp-vk
  lipo -archs "$D" | grep -qx x86_64 || { echo "STOP: $D is not x86_64"; exit 6; }
  L=$(otool -L "$D" | tail -n +2 | awk '{print $1}' | grep -v '^/usr/lib/\|^/System/Library/' || true)
  [ -z "$L" ] || { echo "STOP: deqp-vk is linked against a library that is not part of macOS:"; echo "$L"; exit 6; }
  echo "VK-GL-CTS $CTS_TAG ($CTS_COMMIT) + $(echo $BACKPORTS | wc -w | tr -d ' ') backports  deqp-vk $(stat -f %z "$D") bytes  sha256 $(shasum -a 256 "$D" | cut -c1-16)" | tee "$OUT/BUILD.txt"
  ;;

pack)
  B=$OUT/build/external/vulkancts/modules/vulkan
  [ -x "$B/deqp-vk" ] && [ -d "$B/vulkan" ] || { echo "STOP: no build in $OUT/build ($0 $T $OUT build)"; exit 2; }
  P=$OUT/pack
  rm -rf "$P"; mkdir -p "$P/cts"
  cp "$B/deqp-vk" "$P/deqp-vk"; strip -x "$P/deqp-vk"
  cp -R "$B/vulkan" "$P/vulkan"
  # of the suite's case lists (415 MB) only the subset goes along: one list per group of tests/cts/subset.txt
  python3 "$HERE/tests/cts/make_lists.py" "$HERE/tests/cts/subset.txt" "$S/external/vulkancts/mustpass/main" "$P/lists" > "$P/lists.log" ||
    { echo "STOP: tests/cts/subset.txt does not fit this release's case lists"; grep 'selects nothing' "$P/lists.log"; exit 5; }
  clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -Wall -Wextra -dynamiclib "$HERE/tools/arcxe-vk-icd-shim.c" -o "$P/libarcxe_vk_shim.dylib"
  # tests/cts/'s files: a folder beside them (a __pycache__/) is left out, as cp would refuse it and end the pack
  for f in "$HERE"/tests/cts/*; do [ ! -f "$f" ] || cp "$f" "$P/cts/"; done
  cp "$OUT/BUILD.txt" "$P/"
  echo "packed into $P: $(du -sh "$P" | cut -f1) (deqp-vk $(du -sh "$P/deqp-vk" | cut -f1), data $(du -sh "$P/vulkan" | cut -f1), case lists $(du -sh "$P/lists" | cut -f1): $(tail -1 "$P/lists.log"))"
  echo "the driver (libvulkan_intel.dylib) goes beside libarcxe_vk_shim.dylib on the machine with the card"
  ;;

*) echo "usage: $0 <toolchain dir> <out dir> fetch|build|pack"; exit 2 ;;
esac
