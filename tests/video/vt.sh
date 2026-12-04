#!/bin/bash
# Decodes clips through VideoToolbox with the card's decoder (video/, build/build_vt.sh) and compares
# every picture with VideoToolbox's own software decoder for the same clip. Run on the machine with the card,
# as a user who may open the driver (client-any-user=1), with media=1 in /Library/ArcXe/config.
#
# usage: tests/video/vt.sh <arcxe-vt> <ArcXeVideoDecoder.bundle | installed> <clip>...
#
#   <ArcXeVideoDecoder.bundle>   the decoder is registered in the test program only; nothing is installed
#   installed                    the decoder is the one inside the installed Metal bundle: the test program asks
#                                Metal for its devices first, as a program with a window has, and the bundle's
#                                gate must bring the decoder in
#   VT_REFERENCE_FFMPEG=<ffmpeg> for a clip VideoToolbox has no software decoder for (AV1 on a Mac without
#                                Apple's), the reference is this ffmpeg's software decode
#   VIDEO_TEST_SECONDS           how long one run over a clip may take (120)
#
# A clip passes when
#   - VideoToolbox says the session's decoder is a hardware one, and the kext counted the decoders' interrupts;
#   - every sample came back once, before the call that sent it returned, as a picture;
#   - every picture's MD5 is the reference's, decoding synchronously and asynchronously;
#   - three sessions one after the other in one process give the same pictures, and the kext has no decoder
#     context left when the program has ended.
set -u
VT=${1:?usage: vt.sh <arcxe-vt> <ArcXeVideoDecoder.bundle | installed> <clip>...}
PLUG=${2:?ArcXeVideoDecoder.bundle, or "installed"}
shift 2
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
REF=${VT_REFERENCE_FFMPEG:-}
LIMIT=${VIDEO_TEST_SECONDS:-120}
if [ "$PLUG" = installed ]; then
    [ -d /Library/GPUBundles/ArcXeMTLDriver.bundle/Contents/Resources/ArcXeVideoDecoder.bundle ] ||
        { echo "the installed Metal bundle has no ArcXeVideoDecoder.bundle (build/build_metal.sh VIDEO=)"; exit 1; }
    HW=(--metal-first --require-hardware)
else
    [ -f "$PLUG/Contents/MacOS/ArcXeVideoDecoder" ] || { echo "$PLUG is not the decoder's bundle"; exit 1; }
    HW=(--plugin "$PLUG")
fi

# the kext's count of the decoders' interrupts, and of the contexts open on them (debug.arcxe_media:
# "offered, HuC vcs0:<interrupts>/<contexts> ...")
media() {
    sysctl -n debug.arcxe_media 2> /dev/null | tr ' ' '\n' | sed -n "s/^vcs[0-9]*:\([0-9]*\)\/\([0-9]*\)\$/\\$1/p" | paste -sd+ - | bc 2> /dev/null || echo 0
}
limited() { perl -e 'alarm shift; exec @ARGV or die "exec: $!"' "$@"; }

fail=0
for clip in "$@"; do
    name=$(basename "$clip")
    why=""
    # the reference: VideoToolbox without a hardware decoder; if it has none for the codec, ffmpeg's software decode
    if limited "$LIMIT" "$VT" --no-hardware "$clip" > "$T/ref.txt" 2> "$T/ref.err"; then
        awk '{print $2}' "$T/ref.txt" > "$T/ref.md5"
        refname="VideoToolbox's software decoder"
    elif [ -n "$REF" ]; then
        pix=$("${REF%ffmpeg}ffprobe" -v error -select_streams v:0 -show_entries stream=pix_fmt -of csv=p=0 "$clip")
        case "$pix" in yuv420p) out=nv12 ;; yuv420p10le) out=p010le ;; *) echo "SKIP $name: pixel format $pix"; continue ;; esac
        # nv12 from yuv420p is the same samples in another order only when ffmpeg is told not to dither or round
        "$REF" -nostdin -v error -i "$clip" -sws_flags accurate_rnd+bitexact+full_chroma_int -pix_fmt "$out" -f framemd5 - 2> /dev/null |
            grep -v '^#' | awk -F, '{gsub(/ /, "", $6); print $6}' > "$T/ref.md5"
        refname="ffmpeg's software decoder"
    else
        echo "SKIP $name: VideoToolbox has no software decoder for it ($(grep -v MESA "$T/ref.err" | head -1)); set VT_REFERENCE_FFMPEG"
        continue
    fi
    n=$(wc -l < "$T/ref.md5" | tr -d ' ')
    [ "$n" -gt 0 ] || { echo "FAIL $name: the reference decoded nothing"; fail=1; continue; }

    before=$(media 1)
    for mode in "" --async; do
        # shellcheck disable=SC2086
        if ! limited "$LIMIT" "$VT" $mode "${HW[@]}" "$clip" > "$T/hw.txt" 2> "$T/hw.err"; then
            why="$why; ${mode:-synchronous}: $(grep -v MESA "$T/hw.err" | head -1)"
            continue
        fi
        grep -q "^decoder: hardware" "$T/hw.err" || why="$why; ${mode:-synchronous}: the decoder was not a hardware one"
        grep -q " 0 answered late" "$T/hw.err" || why="$why; ${mode:-synchronous}: pictures came back late"
        awk '{print $2}' "$T/hw.txt" > "$T/hw.md5"
        d=$(diff "$T/ref.md5" "$T/hw.md5" | grep -c '^[<>]')
        [ "$d" -eq 0 ] || why="$why; ${mode:-synchronous}: $d lines differ from the reference's $n pictures"
    done
    limited "$LIMIT" "$VT" --quiet --repeat 3 "${HW[@]}" "$clip" > /dev/null 2> "$T/rep.err" ||
        why="$why; three sessions: $(grep -v MESA "$T/rep.err" | tail -1)"
    after=$(media 1)
    left=$(media 2)
    [ "$after" -gt "$before" ] || why="$why; the kext counted no decoder interrupt"
    [ "$left" -eq 0 ] || why="$why; $left decoder contexts left open"
    rate=$(limited "$LIMIT" "$VT" --no-hash "${HW[@]}" "$clip" 2>&1 | sed -n 's/.*, \([0-9.]* pictures\/s\)$/\1/p')
    if [ -z "$why" ]; then
        echo "PASS $name: $n pictures as $refname's, $rate"
    else
        echo "FAIL $name: ${why#; }"
        fail=1
    fi
done
exit $fail
