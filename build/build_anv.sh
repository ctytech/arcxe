#!/bin/bash
# Build Mesa's Intel Vulkan driver (ANV) for x86_64 macOS on ArcXe.kext, from pristine Mesa plus what is in anv/.
#
# usage: build/build_anv.sh <mesa git dir> <toolchain dir> <out dir>
#
#   <mesa git dir>    a clone of https://gitlab.freedesktop.org/mesa/mesa.git that contains the commit in
#                     anv/MESA_BASE (90a959eb, the mesa-26.3.0-rc3 tag; a clone of that tag with --depth 1 will do)
#   <toolchain dir>   what build/anv_toolchain.sh built
#   <out dir>         receives mesa/ (the patched tree and its build), host/ (mesa_clc and vtn_bindgen2 for this
#                     machine), libvulkan_intel.dylib, exports.txt and BUILD.txt
#
# What is done to Mesa (docs/HOW-IT-WORKS.md, "Mesa's Vulkan driver on ArcXe"):
#   anv/anv-macos.patch   changes to files Mesa has: the build, intel_ioctl, where ANV opens, maps and closes, and
#                         what it offers
#   anv/arcxe/            files Mesa does not have, copied to src/intel/dev/arcxe/: the connection to ArcXe
#                         (intel_arcxe.[ch]), the libdrm functions ANV uses on top of it (intel_arcxe_drm.c,
#                         libdrm/xf86drm.h), and with them kexts/ArcXe/arcxe_uapi.h, ArcXe's three calls of its own
#
# The driver is cross-compiled: this machine may be an arm64 Mac. mesa_clc and vtn_bindgen2, which compile ANV's
# internal OpenCL shaders at build time, are built first for this machine from the same tree (tools of another
# Mesa revision give no build error and shaders that are garbage at run time), then the driver for x86_64.
# Nothing is downloaded: meson may not fetch a subproject (--wrap-mode=nodownload).
# The on-disk shader cache is compiled in and off (-Dshader-cache-default=false): by itself the driver writes
# nothing anywhere, least of all into a home directory. The Metal driver switches it on for its own process and
# names the directory, which is inside its store of translated shaders (metal/driver/axm_store.m).
#
# Environment:
#   ANV_DEBUG_BUILD=1   assertions on and -O2 -g (buildtype debugoptimized) instead of a release build
#   ANV_JOBS            parallel jobs (default: the number of CPUs)
#   ANV_EXTRA_PATCHES   space-separated names of further patches in anv/ applied after anv-macos
#   ANV_VIDEO_CODECS    Mesa's -Dvideo-codecs for Vulkan Video on the kext's video engines (config media=1). Unset:
#                       Mesa's own default, the codecs without patent claims (AV1 decode and encode, VP9 decode).
#                       "all" adds H.264 and H.265 decode and encode, which Mesa leaves out by default for the
#                       patent licences they may need; whoever distributes such a build answers for that
set -euo pipefail

MESA_GIT=${1:?mesa git dir}; T=${2:?toolchain dir}; OUT=${3:?output dir}
HERE=$(cd "$(dirname "$0")/.." && pwd); ANV=$HERE/anv
BASE=$(cat "$ANV/MESA_BASE")
JOBS=${ANV_JOBS:-$(sysctl -n hw.ncpu)}
T=$(cd "$T" && pwd)
CHAIN="anv-macos ${ANV_EXTRA_PATCHES:-}"

[ -x "$T/venv/bin/meson" ] && [ -x "$T/llvm/bin/llvm-config" ] && [ -f "$T/prefix/lib/pkgconfig/LLVMSPIRVLib.pc" ] ||
  { echo "STOP: $T is not a complete toolchain (build/anv_toolchain.sh $T build)"; exit 2; }
# LLVM's bin is not put on PATH: its clang must not be taken for the driver's compiler, which is Apple's
export PATH="$T/venv/bin:$T/prefix/bin:$T/ninja:$PATH"
export PKG_CONFIG_PATH="$T/prefix/lib/pkgconfig"

git -C "$MESA_GIT" cat-file -e "$BASE^{commit}" || { echo "STOP: $MESA_GIT has no commit $BASE"; exit 2; }
mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
S=$OUT/mesa; rm -rf "$S"; mkdir -p "$S"
# exported, not checked out: no .git, so the binary carries no git sha
git -C "$MESA_GIT" archive "$BASE" | tar -x -C "$S"

for p in $CHAIN; do
  patch -p1 -s --no-backup-if-mismatch -d "$S" < "$ANV/$p.patch" || { echo "STOP: $ANV/$p.patch does not apply"; exit 3; }
  echo "applied $p.patch"
done
find "$S" -name '*.orig' -o -name '*.rej' | grep . && { echo "STOP: a patch left .orig/.rej files"; exit 3; } || true
mkdir -p "$S/src/intel/dev/arcxe/libdrm"
cp "$ANV/arcxe/intel_arcxe.c" "$ANV/arcxe/intel_arcxe.h" "$ANV/arcxe/intel_arcxe_drm.c" "$HERE/kexts/ArcXe/arcxe_uapi.h" "$HERE/kexts/ArcXe/arcxe_metal.h" "$S/src/intel/dev/arcxe/"
cp "$ANV/arcxe/libdrm/xf86drm.h" "$S/src/intel/dev/arcxe/libdrm/"

# --- for this machine: the two tools that compile ANV's OpenCL shaders ---------------------------------------
H=$OUT/host
if [ ! -x "$H/bin/mesa_clc" ] || [ ! -x "$H/bin/vtn_bindgen2" ] || [ "$(cat "$H/BASE" 2>/dev/null)" != "$BASE" ]; then
  rm -rf "$OUT/clc-native" "$H"
  # LLVM's own macOS binary is static, built without RTTI and with LTO: its libraries hold LLVM bitcode that
  # Apple's linker cannot read. So the two tools are compiled by Apple's clang and linked by that release's lld,
  # against the system's libc++, named by its path in the SDK (the release has a libc++ of its own beside its
  # libraries, which -lc++ would find; a program that loads that one and the system's mixes them and aborts).
  SDK=$(xcrun --show-sdk-path)
  cat > "$OUT/native-clc.ini" <<EOT
[binaries]
c = '/usr/bin/clang'
cpp = '/usr/bin/clang++'
objc = '/usr/bin/clang'
llvm-config = '$T/llvm/bin/llvm-config'
EOT
  meson setup "$OUT/clc-native" "$S" --native-file="$OUT/native-clc.ini" --wrap-mode=nodownload -Dbuildtype=release -Dprefix="$H" -Dllvm=enabled -Dshared-llvm=disabled \
    -Dcpp_rtti=false -Dmesa-clc=enabled -Dinstall-mesa-clc=true -Dvulkan-drivers= -Dgallium-drivers= -Dplatforms= -Degl=disabled \
    -Dgbm=disabled -Dgles1=disabled -Dgles2=disabled -Dglx=disabled -Dopengl=false -Dzstd=disabled -Dexpat=disabled \
    -Dvalgrind=disabled -Dlibunwind=disabled \
    "-Dc_link_args=-fuse-ld=$T/llvm/bin/ld64.lld" \
    "-Dcpp_link_args=-fuse-ld=$T/llvm/bin/ld64.lld -nostdlib++ $SDK/usr/lib/libc++.tbd $SDK/usr/lib/libc++abi.tbd" > "$OUT/clc-native.setup.log" 2>&1 ||
    { echo "STOP: meson setup for the host tools failed"; tail -20 "$OUT/clc-native.setup.log"; exit 4; }
  ninja -C "$OUT/clc-native" -j"$JOBS" src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 > "$OUT/clc-native.log" 2>&1 ||
    { echo "STOP: building mesa_clc failed"; grep -m5 -B2 -A12 'error' "$OUT/clc-native.log" | cut -c1-400; exit 4; }
  mkdir -p "$H/bin"
  cp "$OUT/clc-native/src/compiler/clc/mesa_clc" "$OUT/clc-native/src/compiler/spirv/vtn_bindgen2" "$H/bin/"
  echo "$BASE" > "$H/BASE"
fi
export PATH="$H/bin:$PATH"

# --- the driver, for x86_64 ----------------------------------------------------------------------------------
X=$OUT/x86_64-anv.ini
mkdir -p "$OUT/no-pkgconfig"
cat > "$X" <<EOT
[binaries]
c = ['/usr/bin/clang', '-arch', 'x86_64', '-mmacosx-version-min=15.0']
cpp = ['/usr/bin/clang++', '-arch', 'x86_64', '-mmacosx-version-min=15.0']
objc = ['/usr/bin/clang', '-arch', 'x86_64', '-mmacosx-version-min=15.0']
ar = '/usr/bin/ar'
strip = '/usr/bin/strip'
pkg-config = 'pkg-config'
[host_machine]
system = 'darwin'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
[properties]
# nothing of this machine's may be linked into the driver: zlib and expat are the SDK's, found without pkg-config
pkg_config_libdir = '$OUT/no-pkgconfig'
EOT

if [ -n "${ANV_DEBUG_BUILD:-}" ]; then KIND="-Dbuildtype=debugoptimized -Db_ndebug=false"; else KIND="-Dbuildtype=release -Db_ndebug=true"; fi
# The build directory is inside the source tree and the paths in the binary are made relative to it, so that
# where the build ran does not change the binary (the linker hashes object paths into LC_UUID).
B=$S/build
meson setup "$B" "$S" --cross-file="$X" --wrap-mode=nodownload $KIND -Dvulkan-drivers=intel -Dgallium-drivers= -Dplatforms= \
  -Degl=disabled -Dglx=disabled -Dglvnd=disabled -Dllvm=disabled -Dmesa-clc=system -Dvulkan-layers= -Dtools= -Dbuild-tests=false \
  -Dexpat=enabled -Dzstd=disabled -Dlibunwind=disabled -Dlmsensors=disabled -Dvalgrind=disabled -Dxlib-lease=disabled \
  -Dgallium-rusticl=false -Dspirv-tools=disabled -Dshader-cache=enabled -Dshader-cache-default=false \
  ${ANV_VIDEO_CODECS:+-Dvideo-codecs=$ANV_VIDEO_CODECS} \
  "-Dc_args=-ffile-prefix-map=$S=/src -ffile-prefix-map=$HOME=/build" "-Dcpp_args=-ffile-prefix-map=$S=/src -ffile-prefix-map=$HOME=/build -Wno-c99-designator" \
  "-Dc_link_args=-Wl,-oso_prefix,$B -Wl,-no_warn_duplicate_libraries" "-Dcpp_link_args=-Wl,-oso_prefix,$B -Wl,-no_warn_duplicate_libraries" \
  > "$OUT/setup.log" 2>&1 || { echo "STOP: meson setup failed"; tail -20 "$OUT/setup.log"; exit 4; }
ninja -C "$B" -j"$JOBS" src/intel/vulkan/libvulkan_intel.dylib > "$OUT/build.log" 2>&1 ||
  { echo "STOP: the build failed"; grep -m5 -B2 -A12 'error:\|^FAILED' "$OUT/build.log" | cut -c1-400; exit 4; }
# Warnings may only go down: the count in anv/WARNINGS is the ceiling. (-Wno-c99-designator above: Apple clang 21
# warns of every array designator in Mesa's own C++ sources, 56 times in files this project does not touch.)
WARN=$(grep -c 'warning:' "$OUT/build.log" || true); WMAX=$(cat "$ANV/WARNINGS" 2>/dev/null || echo 0)
[ "$WARN" -le "$WMAX" ] || { echo "STOP: $WARN compiler/linker warnings, more than the $WMAX in anv/WARNINGS"; grep 'warning:' "$OUT/build.log" | head -20; exit 5; }
echo "warnings $WARN (ceiling $WMAX)"

D=$B/src/intel/vulkan/libvulkan_intel.dylib
lipo -archs "$D" | grep -qx x86_64 || { echo "STOP: $D is not x86_64"; exit 6; }
U=$(nm -m "$D" | grep '(undefined)' | grep -v weak | grep 'dynamically looked up' || true)
[ -z "$U" ] || { echo "STOP: unresolved strong references (dlopen would fail):"; echo "$U"; exit 6; }
# what the driver is linked against must be on every Mac: system libraries and frameworks only
L=$(otool -L "$D" | tail -n +2 | awk '{print $1}' | grep -v '^/usr/lib/\|^/System/Library/\|^@rpath/libvulkan_intel' || true)
[ -z "$L" ] || { echo "STOP: the driver is linked against a library that is not part of macOS:"; echo "$L"; exit 6; }
cp "$D" "$OUT/libvulkan_intel.dylib"; strip -S "$OUT/libvulkan_intel.dylib"
nm -gU "$OUT/libvulkan_intel.dylib" | awk '{print $3}' | sort > "$OUT/exports.txt"
for sym in _vk_icdGetInstanceProcAddr _vk_icdNegotiateLoaderICDInterfaceVersion; do
  grep -qx "$sym" "$OUT/exports.txt" || { echo "STOP: the driver does not export $sym"; exit 6; }
done
UUID=$(otool -l "$OUT/libvulkan_intel.dylib" | awk '/uuid/{print $2; exit}')
echo "Mesa $BASE + ${CHAIN% }  $([ -n "${ANV_DEBUG_BUILD:-}" ] && echo debug || echo release)${ANV_VIDEO_CODECS:+  video-codecs=$ANV_VIDEO_CODECS}  sha256 $(shasum -a 256 "$OUT/libvulkan_intel.dylib" | cut -c1-16)  LC_UUID $UUID  exports $(wc -l < "$OUT/exports.txt" | tr -d ' ')  $(stat -f %z "$OUT/libvulkan_intel.dylib") bytes" | tee "$OUT/BUILD.txt"
