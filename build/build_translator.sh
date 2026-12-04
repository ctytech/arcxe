#!/bin/bash
# Builds the shader translator (translator/, LGPL-3.0-or-later: metal2vulkan with NullMoth's changes and their C
# interface, copied from nullmoth/nvidia-macos-driver, with this project's changes, which NOTICE lists) as
# libnvmtl_translate.dylib for x86_64 macOS. It is a library of its own, loaded by the Metal driver at run time;
# nothing of it is compiled into the driver.
#
# Usage: build/build_translator.sh <rust dir> [outdir] [fetch]
#   <rust dir>   where the Rust parts are (out/rust): the standard library for x86_64-apple-darwin and the crates
#   [outdir]     default out/translator
#   fetch        download what is missing into <rust dir> (see below), then build. Without it nothing is downloaded,
#                and a build that needs something says what.
#
# What it uses and from where. The Rust compiler and cargo are the ones on this Mac (rustup's, in ~/.cargo and
# ~/.rustup); nothing is written there: cargo's home for this build is <rust dir>/cargo. Downloaded with "fetch",
# from official sources, each checked:
#   - rust-std for x86_64-apple-darwin, of exactly the compiler's version, from static.rust-lang.org; its sha256 is
#     taken from that release's own manifest (channel-rust-<version>.toml);
#   - the crates translator/wrapper/Cargo.lock names, from crates.io; cargo checks each against the lock's checksum.
# The compiler is told of the x86_64 standard library through a sysroot of this build's own (<rust dir>/sysroot):
# the compiler's own host libraries by a link, the x86_64 ones from the download.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
RUST=${1:?usage: build/build_translator.sh <rust dir> [outdir] [fetch]}
OUT=${2:-$ROOT/out/translator}
FETCH=${3:-}
TARGET=x86_64-apple-darwin
mkdir -p "$RUST/dl" "$OUT" || exit 1
RUST=$(cd "$RUST" && pwd); OUT=$(cd "$OUT" && pwd)

RUSTC=$(command -v rustc || echo "$HOME/.cargo/bin/rustc"); CARGO=$(command -v cargo || echo "$HOME/.cargo/bin/cargo")
[ -x "$RUSTC" ] && [ -x "$CARGO" ] || { echo "no rustc and cargo on this Mac"; exit 1; }
VER=$("$RUSTC" -vV | sed -n 's/^release: //p'); HASH=$("$RUSTC" -vV | sed -n 's/^commit-hash: //p')
HOST=$("$RUSTC" -vV | sed -n 's/^host: //p'); HOSTROOT=$("$RUSTC" --print sysroot)
[ -n "$VER" ] && [ -d "$HOSTROOT/lib/rustlib/$HOST" ] || { echo "cannot read the compiler's version and sysroot"; exit 1; }

# --- the standard library for the target ------------------------------------------------------------------------
STD="$RUST/std/rust-std-$VER-$TARGET"
if [ ! -d "$STD/rust-std-$TARGET/lib/rustlib/$TARGET/lib" ]; then
    [ "$FETCH" = fetch ] || { echo "missing: rust-std $VER for $TARGET in $RUST/std (run with 'fetch' to download it)"; exit 1; }
    M="$RUST/dl/channel-rust-$VER.toml"
    [ -f "$M" ] || curl -sS -L --fail -o "$M" "https://static.rust-lang.org/dist/channel-rust-$VER.toml" || exit 1
    read -r URL SUM < <(awk -v t="[pkg.rust-std.target.$TARGET]" '$0 == t { on = 1; next } /^\[/ { on = 0 }
        on && /^xz_url/ { gsub(/"/, "", $3); u = $3 } on && /^xz_hash/ { gsub(/"/, "", $3); h = $3 } END { print u, h }' "$M")
    [ -n "$URL" ] && [ -n "$SUM" ] || { echo "the manifest names no rust-std for $TARGET"; exit 1; }
    A="$RUST/dl/$(basename "$URL")"
    [ -f "$A" ] || curl -sS -L --fail -o "$A" "$URL" || exit 1
    [ "$(shasum -a 256 "$A" | cut -d' ' -f1)" = "$SUM" ] || { echo "checksum of $(basename "$A") is not the manifest's"; exit 1; }
    mkdir -p "$RUST/std" && tar -xJf "$A" -C "$RUST/std" || exit 1
fi
[ "$(cut -c1-40 "$STD/git-commit-hash")" = "$HASH" ] || { echo "rust-std is of another commit than the compiler ($HASH)"; exit 1; }

SYS="$RUST/sysroot"
rm -rf "$SYS"; mkdir -p "$SYS/lib/rustlib" || exit 1
ln -s "$HOSTROOT/lib/rustlib/$HOST" "$SYS/lib/rustlib/$HOST"
ln -s "$STD/rust-std-$TARGET/lib/rustlib/$TARGET" "$SYS/lib/rustlib/$TARGET"

# --- the build --------------------------------------------------------------------------------------------------
export CARGO_HOME="$RUST/cargo"
export MACOSX_DEPLOYMENT_TARGET=15.0
# cargo's release profile has rustc strip what it links, which it does with the system's strip, and that goes for
# the procedural-macro libraries of this machine too, which the compiler then loads. On macOS 27 with the Command
# Line Tools 21 the loader refuses such a stripped library ("mis-aligned LINKEDIT string pool"), and the build
# ends at the first crate that uses one (serde). Nothing is lost: the library that is the product is stripped below.
export CARGO_PROFILE_RELEASE_STRIP=none
export RUSTFLAGS="--sysroot=$SYS --remap-path-prefix=$ROOT=arcxe --remap-path-prefix=$RUST=rust --remap-path-prefix=$HOME=/build"
NET=(--offline); [ "$FETCH" = fetch ] && NET=()
"$CARGO" build --release --locked ${NET[@]+"${NET[@]}"} --target "$TARGET" --manifest-path "$ROOT/translator/wrapper/Cargo.toml" \
    --target-dir "$RUST/target" > "$OUT/cargo.log" 2>&1
rc=$?
grep -E "^(error|warning)" "$OUT/cargo.log" | sort | uniq -c | head -20
[ $rc -eq 0 ] || { echo "cargo build failed: $OUT/cargo.log"; tail -15 "$OUT/cargo.log"; exit 1; }

D="$OUT/libnvmtl_translate.dylib"
cp "$RUST/target/$TARGET/release/libnvmtl_translate.dylib" "$D" || exit 1
strip -S "$D" 2>/dev/null
install_name_tool -id @loader_path/libnvmtl_translate.dylib "$D" 2>/dev/null
codesign -f -s - "$D" 2>/dev/null
lipo -archs "$D" | grep -qw x86_64 || { echo "the library is not x86_64"; exit 1; }
for s in nvmtl_translate nvmtl_translate_free; do
    nm -gU "$D" | grep -q " _$s\$" || { echo "the library does not export $s"; exit 1; }
done
# Nothing may be linked that is not on every Mac.
otool -L "$D" | tail -n +2 | awk '{print $1}' | grep -v -E '^(/usr/lib/|/System/Library/Frameworks/|@loader_path/)' \
    && { echo "the library links the above, which not every Mac has"; exit 1; }
# The licence texts of what is in the library, for whoever is handed a build of it: the translator's own, those of
# the crates (as their packages carry them) and those of Rust's standard library.
L="$OUT/licenses"; rm -rf "$L"; mkdir -p "$L" || exit 1
cp "$ROOT/translator/LICENSE" "$L/translator-LGPL-3.0.txt" && cp "$ROOT/translator/COPYING" "$L/translator-GPL-3.0.txt" || exit 1
cp "$ROOT/licenses/translator-rust-crates.txt" "$L/" || exit 1
# (Only of the crates licenses/translator-rust-crates.txt names, by name and version: cargo's folder also holds what
# the translator's tests are built with, once those were run, and nothing of that is in the library.)
LISTED=$(awk '/^  [a-z][a-z0-9_-]* +[0-9]/ { print $1 "-" $2 }' "$ROOT/licenses/translator-rust-crates.txt")
for d in "$CARGO_HOME"/registry/src/*/*/; do
    n=$(basename "$d")
    echo "$LISTED" | grep -qxF "$n" || continue
    for f in "$d"LICENSE* "$d"LICENCE* "$d"COPYING* "$d"UNLICENSE*; do [ -f "$f" ] && cp "$f" "$L/crate-$n-$(basename "$f")"; done
done
for f in COPYRIGHT LICENSE-MIT LICENSE-APACHE; do cp "$STD/$f" "$L/rust-std-$f" || exit 1; done
echo "libnvmtl_translate.dylib: $(stat -f %z "$D") bytes, sha256 $(shasum -a 256 "$D" | cut -c1-16), $(nm -gU "$D" | grep -c ' _nvmtl_') nvmtl_ functions"
echo "crates used: $(ls "$CARGO_HOME"/registry/cache/*/ 2>/dev/null | wc -l | tr -d ' ') downloaded into $CARGO_HOME"
