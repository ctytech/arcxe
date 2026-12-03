#!/bin/bash
# The tools the Mesa build for ArcXe needs (build/build_anv.sh), in one folder, nothing installed system-wide.
#
# usage: build/anv_toolchain.sh <toolchain dir> fetch|build|env
#
#   fetch   downloads the nine archives into <toolchain dir>/dl (about 1.6 GB, 1.48 GB of it LLVM). Nothing else in this
#           repository downloads them; run it yourself, once.
#   build   unpacks and builds them into <toolchain dir> (about 9 GB with LLVM unpacked). Needs python3 >= 3.10,
#           Apple's Command Line Tools, and the archives from `fetch`.
#   env     prints the PATH and PKG_CONFIG_PATH build_anv.sh uses.
#
# Why each is needed, read from Mesa's meson.build at the commit in anv/MESA_BASE:
#   LLVM + clang libraries    mesa_clc compiles ANV's internal shaders (src/intel/shaders/*.cl, OpenCL C) to SPIR-V
#   SPIRV-LLVM-Translator     the same: LLVM IR to SPIR-V; its version must be the LLVM's (major.minor)
#   SPIRV-Tools, SPIRV-Headers  required by mesa_clc
#   glslang                   glslangValidator >= 12.2 is required for any build with the Intel Vulkan driver; it also
#                             compiles the test programs' shaders (tools/arcxe-vk-shaders.sh)
#   CMake                     only to build the three Khronos projects
#   Ninja, meson, Mako, PyYAML, packaging   Mesa's build system and its generators
#   pkgconf                   Mesa finds the translator through pkg-config, and macOS has none
#
# mesa_clc and vtn_bindgen2 run on the build machine, so everything here is built for it (arm64 or x86_64); the
# driver itself is compiled for x86_64 by build_anv.sh. LLVM publishes macOS binaries for arm64 only: on an Intel
# Mac, put an LLVM 22.1 built from source at <toolchain dir>/llvm before `build`.
set -euo pipefail

T=${1:?toolchain dir}; WHAT=${2:?fetch, build or env}
mkdir -p "$T"; T=$(cd "$T" && pwd)

LLVM_VER=22.1.8
CMAKE_VER=4.5.0
NINJA_VER=1.13.2
PKGCONF_VER=3.0.10
KHRONOS_TAG=vulkan-sdk-1.4.363.0
# SPIRV-LLVM-Translator v22.1.8 does not compile against the SPIRV-Headers of that release: it names the revision
# it needs in its spirv-headers-tag.conf, and that revision is used for it alone.
TRANSLATOR_HEADERS=cb42dec3830d3ac67fa449ecdc0c0f73d5e74498
MESON_VER=1.12.1

# name | file | URL | sha256 of the file as it was when this script was written
ARCHIVES="
llvm|LLVM-$LLVM_VER-macOS-ARM64.tar.xz|https://github.com/llvm/llvm-project/releases/download/llvmorg-$LLVM_VER/LLVM-$LLVM_VER-macOS-ARM64.tar.xz|f260f4f7c0d430828a81ae8a3826a1d63fc0963ec2459489308cc23b1f7eab4f
cmake|cmake-$CMAKE_VER-macos-universal.tar.gz|https://github.com/Kitware/CMake/releases/download/v$CMAKE_VER/cmake-$CMAKE_VER-macos-universal.tar.gz|a645d69fd21e521759cc0c64e7c60462d43faf0c7214ac05f75c80f7c5037dde
ninja|ninja-mac.zip|https://github.com/ninja-build/ninja/releases/download/v$NINJA_VER/ninja-mac.zip|c99048673aa765960a99cf10c6ddb9f1fad506099ff0a0e137ad8960a88f321b
pkgconf|pkgconf-$PKGCONF_VER.tar.gz|https://github.com/pkgconf/pkgconf/archive/refs/tags/pkgconf-$PKGCONF_VER.tar.gz|11818a25f2730132f3b258ac8be4e82f83b9db03a1a99a6c29cd01b94fc9d310
spirv-llvm-translator|SPIRV-LLVM-Translator-$LLVM_VER.tar.gz|https://github.com/KhronosGroup/SPIRV-LLVM-Translator/archive/refs/tags/v$LLVM_VER.tar.gz|895bca0285fd4118800912a54527c0ae0d0c6e62591e807c3c96c6b342c4c5e2
spirv-tools|SPIRV-Tools-$KHRONOS_TAG.tar.gz|https://github.com/KhronosGroup/SPIRV-Tools/archive/refs/tags/$KHRONOS_TAG.tar.gz|e6c83a215538fbfd265ccf398d3877985055df1273dbed73912bd05307664688
spirv-headers|SPIRV-Headers-$KHRONOS_TAG.tar.gz|https://github.com/KhronosGroup/SPIRV-Headers/archive/refs/tags/$KHRONOS_TAG.tar.gz|5b3a0d099f5c7649e29c0938476c462e71d66ad89a0bde42fa1ba3eb476956c9
spirv-headers-translator|SPIRV-Headers-$TRANSLATOR_HEADERS.tar.gz|https://github.com/KhronosGroup/SPIRV-Headers/archive/$TRANSLATOR_HEADERS.tar.gz|117010e525fe36b1ce006e0e58a6e0a3b415aabc9179d912b92737f41f3f994f
glslang|glslang-$KHRONOS_TAG.tar.gz|https://github.com/KhronosGroup/glslang/archive/refs/tags/$KHRONOS_TAG.tar.gz|cda24ec765e6d2845d106b7caa593f34127195a88524cf87821ff0088fb6edec
"

P=$T/prefix
CMAKE=$T/cmake/cmake-$CMAKE_VER-macos-universal/CMake.app/Contents/bin/cmake
TOOLPATH=$T/venv/bin:$P/bin:$T/ninja:$T/llvm/bin

check_sums() {
  local bad=0
  while IFS='|' read -r name file url sum; do
    [ -n "$name" ] || continue
    [ -f "$T/dl/$name/$file" ] || { echo "missing: $T/dl/$name/$file (run: $0 $T fetch)"; bad=1; continue; }
    got=$(shasum -a 256 "$T/dl/$name/$file" | cut -d' ' -f1)
    [ "$got" = "$sum" ] || { echo "STOP: $file has sha256 $got, expected $sum"; bad=1; }
  done <<< "$ARCHIVES"
  return $bad
}

# The steps of `build` send their output only to $T/logs/<step>.log. When one fails, set -e ends the script; this
# says first which step it was and shows the end of its log.
step=
failed() { [ -z "$step" ] || { echo "STOP: $step failed; the end of $T/logs/$step.log:"; tail -20 "$T/logs/$step.log" || true; }; }
trap failed ERR

case $WHAT in
fetch)
  while IFS='|' read -r name file url sum; do
    [ -n "$name" ] || continue
    mkdir -p "$T/dl/$name"
    [ -f "$T/dl/$name/$file" ] || curl -fL --retry 5 --retry-delay 5 -C - -A curl -o "$T/dl/$name/$file" "$url"
  done <<< "$ARCHIVES"
  check_sums
  echo "fetched into $T/dl; the Python packages (meson $MESON_VER, Mako, PyYAML, packaging) are fetched from PyPI by 'build'"
  ;;

build)
  check_sums
  PY=${PYTHON3:-python3}
  "$PY" -c 'import sys; sys.exit(sys.version_info < (3, 10))' || { echo "STOP: Mesa needs python3 >= 3.10 (set PYTHON3)"; exit 2; }
  JOBS=${ANV_JOBS:-$(sysctl -n hw.ncpu)}
  mkdir -p "$T/src" "$T/build" "$P" "$T/logs"

  # CMake and Ninja: binaries from their projects
  [ -x "$CMAKE" ] || { mkdir -p "$T/cmake"; tar -xzf "$T/dl/cmake/cmake-$CMAKE_VER-macos-universal.tar.gz" -C "$T/cmake"; }
  [ -x "$T/ninja/ninja" ] || { mkdir -p "$T/ninja"; (cd "$T/ninja" && unzip -q -o "$T/dl/ninja/ninja-mac.zip"); }

  # meson and the Python modules Mesa's generators import
  [ -x "$T/venv/bin/meson" ] || { "$PY" -m venv "$T/venv"; "$T/venv/bin/python" -m pip install --quiet --disable-pip-version-check "meson==$MESON_VER" Mako PyYAML packaging; }

  # LLVM: the project's own binary, unpacked as it is
  if [ ! -x "$T/llvm/bin/llvm-config" ]; then
    [ "$(uname -m)" = arm64 ] || { echo "STOP: LLVM's macOS binary is arm64; put an LLVM $LLVM_VER built from source at $T/llvm"; exit 2; }
    mkdir -p "$T/llvm"; tar -xJf "$T/dl/llvm/LLVM-$LLVM_VER-macOS-ARM64.tar.xz" -C "$T/llvm" --strip-components 1
  fi
  [ "$("$T/llvm/bin/llvm-config" --version)" = "$LLVM_VER" ] || { echo "STOP: $T/llvm is not LLVM $LLVM_VER"; exit 2; }

  export PATH="$TOOLPATH:$PATH"
  for n in pkgconf spirv-llvm-translator spirv-tools spirv-headers spirv-headers-translator glslang; do
    [ -d "$T/src/$n" ] || { mkdir -p "$T/src/$n"; tar -xzf "$T/dl/$n/"*.tar.gz -C "$T/src/$n" --strip-components 1; }
  done

  if [ ! -x "$P/bin/pkg-config" ]; then
    step=pkgconf
    # pkgconf leaves out -I and -L of what it takes for the system's directories, by default those of its own
    # prefix: exactly where SPIRV-Tools and the translator are. The system's are named instead.
    meson setup "$T/build/pkgconf" "$T/src/pkgconf" --prefix="$P" --buildtype=release --default-library=static \
      -Dwith-system-includedir=/usr/include -Dwith-system-libdir=/usr/lib > "$T/logs/pkgconf.log" 2>&1
    ninja -C "$T/build/pkgconf" install >> "$T/logs/pkgconf.log" 2>&1
    ln -sf pkgconf "$P/bin/pkg-config"
  fi
  CM="-G Ninja -DCMAKE_MAKE_PROGRAM=$T/ninja/ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=$P -DBUILD_SHARED_LIBS=OFF"
  if [ ! -f "$P/include/spirv/unified1/spirv.h" ]; then
    step=spirv-headers
    "$CMAKE" -S "$T/src/spirv-headers" -B "$T/build/spirv-headers" $CM > "$T/logs/spirv-headers.log" 2>&1
    "$CMAKE" --install "$T/build/spirv-headers" >> "$T/logs/spirv-headers.log" 2>&1
  fi
  if [ ! -f "$P/lib/pkgconfig/SPIRV-Tools.pc" ]; then
    step=spirv-tools
    "$CMAKE" -S "$T/src/spirv-tools" -B "$T/build/spirv-tools" $CM "-DSPIRV-Headers_SOURCE_DIR=$T/src/spirv-headers" \
      -DSPIRV_SKIP_TESTS=ON -DSPIRV_WERROR=OFF > "$T/logs/spirv-tools.log" 2>&1
    "$CMAKE" --build "$T/build/spirv-tools" -j "$JOBS" >> "$T/logs/spirv-tools.log" 2>&1
    "$CMAKE" --install "$T/build/spirv-tools" >> "$T/logs/spirv-tools.log" 2>&1
  fi
  if [ ! -x "$P/bin/glslangValidator" ]; then
    step=glslang
    "$CMAKE" -S "$T/src/glslang" -B "$T/build/glslang" $CM -DENABLE_OPT=OFF -DGLSLANG_TESTS=OFF -DBUILD_EXTERNAL=OFF > "$T/logs/glslang.log" 2>&1
    "$CMAKE" --build "$T/build/glslang" -j "$JOBS" >> "$T/logs/glslang.log" 2>&1
    "$CMAKE" --install "$T/build/glslang" >> "$T/logs/glslang.log" 2>&1
    [ -x "$P/bin/glslangValidator" ] || ln -sf glslang "$P/bin/glslangValidator"
  fi
  if [ ! -f "$P/lib/pkgconfig/LLVMSPIRVLib.pc" ]; then
    step=spirv-llvm-translator
    [ "$(tr -d '[:space:]' < "$T/src/spirv-llvm-translator/spirv-headers-tag.conf")" = "$TRANSLATOR_HEADERS" ] ||
      { echo "STOP: this SPIRV-LLVM-Translator wants another SPIRV-Headers revision than $TRANSLATOR_HEADERS"; exit 2; }
    # LLVM's release is built with LTO: its static libraries hold LLVM 22 bitcode, which Apple's linker cannot
    # read. What links against them (here llvm-spirv; in build_anv.sh mesa_clc) is compiled by Apple's clang and
    # linked by the release's lld. The release also carries a libc++ of its own, in the directory its libraries
    # are in, and -lc++ would find that one; its own programs use the system's, and a program that loads both
    # mixes them and aborts. So the system's libc++ is named by its path in the SDK.
    SDK=$(xcrun --show-sdk-path)
    "$CMAKE" -S "$T/src/spirv-llvm-translator" -B "$T/build/spirv-llvm-translator" $CM "-DLLVM_DIR=$T/llvm/lib/cmake/llvm" \
      "-DLLVM_EXTERNAL_SPIRV_HEADERS_SOURCE_DIR=$T/src/spirv-headers-translator" -DLLVM_INCLUDE_TESTS=OFF \
      "-DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=$T/llvm/bin/ld64.lld -nostdlib++ $SDK/usr/lib/libc++.tbd $SDK/usr/lib/libc++abi.tbd" \
      -DCMAKE_POSITION_INDEPENDENT_CODE=ON > "$T/logs/spirv-llvm-translator.log" 2>&1
    "$CMAKE" --build "$T/build/spirv-llvm-translator" -j "$JOBS" >> "$T/logs/spirv-llvm-translator.log" 2>&1
    "$CMAKE" --install "$T/build/spirv-llvm-translator" >> "$T/logs/spirv-llvm-translator.log" 2>&1
  fi
  echo "toolchain ready in $T:"
  echo "  meson $(meson --version), ninja $(ninja --version), $("$CMAKE" --version | head -1), LLVM $(llvm-config --version)"
  echo "  $(glslangValidator --version | head -1)"
  echo "  pkg-config: LLVMSPIRVLib $(PKG_CONFIG_PATH=$P/lib/pkgconfig pkg-config --modversion LLVMSPIRVLib), SPIRV-Tools $(PKG_CONFIG_PATH=$P/lib/pkgconfig pkg-config --modversion SPIRV-Tools)"
  ;;

env)
  echo "export PATH=\"$TOOLPATH:\$PATH\""
  echo "export PKG_CONFIG_PATH=\"$P/lib/pkgconfig\""
  ;;

*) echo "usage: $0 <toolchain dir> fetch|build|env"; exit 2 ;;
esac
