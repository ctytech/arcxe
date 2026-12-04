#!/bin/bash
# Decodes clips on the card's video decoders, through Mesa's Vulkan Video and an ffmpeg built with Vulkan, and
# compares every frame with a software decode of the same clip (MD5 of each frame's planes). Run on the machine with
# the card, as a user who may open the driver (client-any-user=1), with media=1 in /Library/ArcXe/config.
#
# usage: tests/video/decode.sh <ffmpeg with Vulkan> <reference ffmpeg> <dir with libvulkan*.dylib> <clip>...
#
#   VIDEO_TEST_SECONDS            how long one clip's decode on the card may take (120)
#   <dir with libvulkan*.dylib>   libvulkan_intel.dylib (built with ANV_VIDEO_CODECS) and tools/arcxe-vk-icd-shim.c
#                                 built as libvulkan.dylib and libvulkan.1.dylib, which is what ffmpeg opens
#
# A clip passes when the frames came from the card (the decode was asked to keep them on the card and bring them
# back, which fails if the decoder in use is ffmpeg's own; and the decoders' interrupts were counted by the kext)
# and every frame's hash is the software decode's.
set -u
FF=${1:?usage: decode.sh <ffmpeg with Vulkan> <reference ffmpeg> <driver dir> <clip>...}
REF=${2:?reference ffmpeg}
DRV=${3:?driver dir}
shift 3
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
export DYLD_LIBRARY_PATH="$DRV${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
export ANV_DEBUG="video-decode,video-encode${ANV_DEBUG:+,$ANV_DEBUG}"

# the user interrupts the kext has counted for the decoders, summed (debug.arcxe_media: "offered vcs0:<n>/<contexts> ...")
irqs() {
    sysctl -n debug.arcxe_media 2> /dev/null | tr ' ' '\n' | sed -n 's/^vcs[0-9]*:\([0-9]*\)\/.*/\1/p' | paste -sd+ - | bc 2> /dev/null || echo 0
}
# a command with a time limit: a decode that the card never finishes must not hold the run up
limited() { perl -e 'alarm shift; exec @ARGV or die "exec: $!"' "$@"; }
LIMIT=${VIDEO_TEST_SECONDS:-120}

fail=0
for clip in "$@"; do
    name=$(basename "$clip")
    pix=$("${FF%ffmpeg}ffprobe" -v error -select_streams v:0 -show_entries stream=pix_fmt -of csv=p=0 "$clip")
    codec=$("${FF%ffmpeg}ffprobe" -v error -select_streams v:0 -show_entries stream=codec_name -of csv=p=0 "$clip")
    case "$pix" in
        yuv420p)     hwfmt=nv12 ;;
        yuv420p10le) hwfmt=p010le ;;
        *) echo "SKIP $name: pixel format $pix"; continue ;;
    esac
    before=$(irqs)
    start=$(perl -MTime::HiRes=time -e 'printf "%.3f", time')
    # (film grain is left to the program: Mesa's decoder for this card does not synthesise it, and ffmpeg asks a
    # decoder for it unless it is told to hand the parameters on)
    limited "$LIMIT" "$FF" -hide_banner -loglevel error -init_hw_device vulkan=vk -hwaccel vulkan -hwaccel_device vk \
        -hwaccel_output_format vulkan -export_side_data film_grain -i "$clip" \
        -vf "hwdownload,format=$hwfmt,format=$pix" -f framemd5 -y "$T/hw.md5" 2> "$T/hw.err"
    rc=$?
    end=$(perl -MTime::HiRes=time -e 'printf "%.3f", time')
    after=$(irqs)
    "$REF" -hide_banner -loglevel error -i "$clip" -vf "format=$pix" -f framemd5 -y "$T/sw.md5" 2> "$T/sw.err" ||
        { echo "FAIL $name: the software decode failed"; head -3 "$T/sw.err"; fail=1; continue; }
    if [ $rc -ne 0 ]; then
        echo "FAIL $name ($codec $pix): not decoded on the card: $(grep -v '^MESA: warning' "$T/hw.err" | head -2 | tr '\n' ' ')"
        fail=1; continue
    fi
    grep -v '^#' "$T/hw.md5" | awk -F, '{print $NF}' > "$T/hw.h"
    grep -v '^#' "$T/sw.md5" | awk -F, '{print $NF}' > "$T/sw.h"
    n=$(wc -l < "$T/hw.h" | tr -d ' '); m=$(wc -l < "$T/sw.h" | tr -d ' ')
    bad=$(paste -d' ' "$T/hw.h" "$T/sw.h" | awk '$1 != $2' | wc -l | tr -d ' ')
    first=$(paste -d' ' "$T/hw.h" "$T/sw.h" | awk '$1 != $2 {print NR - 1; exit}')
    secs=$(echo "$end - $start" | bc)
    if [ "$n" -gt 0 ] && [ "$n" = "$m" ] && [ "$bad" = 0 ] && [ "$after" -gt "$before" ]; then
        echo "PASS $name ($codec $pix): $n frames, each as the software decode's; $((after - before)) decoder interrupts; $secs s"
    else
        echo "FAIL $name ($codec $pix): $n frames from the card, $m from software, $bad differ${first:+ (the first: frame $first)}; $((after - before)) decoder interrupts"
        fail=1
    fi
done
exit $fail
