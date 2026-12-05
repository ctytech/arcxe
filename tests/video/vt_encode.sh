#!/bin/bash
# Encodes clips through VideoToolbox with the card's encoder (video/, build/build_vt.sh) and has a software
# decoder measure what came out against what went in. Run on the machine with the card, as a user who may open
# the driver (client-any-user=1), with media=1 in /Library/ArcXe/config and the HuC firmware loaded (the bit
# rates are the HuC's work; without it the encoder falls back to a constant quantizer and the rate cases fail).
#
# usage: tests/video/vt_encode.sh <arcxe-vtenc> <ArcXeVideo.bundle | installed> <ffmpeg> <clip>...
#
#   <ArcXeVideo.bundle>   the encoder is registered in the test program only; nothing is installed
#   installed             the encoder is the one inside the installed Metal bundle: the test program asks Metal
#                         for its devices first, as a program with a window has, and the bundle's gate must bring
#                         the encoder in
#   <ffmpeg>              an ffmpeg with software decoders (Homebrew's): it decodes both files and measures
#   VIDEO_TEST_SECONDS    how long one encode may take (120)
#   VT_CODECS             the codecs to encode to (h264 hevc av1); "av1" for a bundle built with VT_CODECS=av1
#
# For each clip, to H.264, to H.265 and to AV1: at the default quality, at an average bit rate, at a constant bit rate,
# with a key picture asked for every 25 pictures, and with the bit rate changed on the way. A case passes when
#   - VideoToolbox says the session's encoder is a hardware one, and the kext counted the engines' interrupts;
#   - every picture came back once, as a sample, before the call that handed it in returned;
#   - the file that was written decodes in software without complaint to as many pictures as went in, at
#     36 dB or more against the source at a quality (33 dB at a bit rate), picture against picture;
#   - at a bit rate, the file is within 30% of it; with key pictures asked for, they are where they were asked;
#   - the kext has no engine context left when the program has ended.
# A 10-bit clip is encoded to H.265 Main 10 and to AV1 only.
set -u
VT=${1:?usage: vt_encode.sh <arcxe-vtenc> <ArcXeVideo.bundle | installed> <ffmpeg> <clip>...}
PLUG=${2:?ArcXeVideo.bundle, or "installed"}
FF=${3:?an ffmpeg with software decoders}
shift 3
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
LIMIT=${VIDEO_TEST_SECONDS:-120}
if [ "$PLUG" = installed ]; then
    [ -d /Library/GPUBundles/ArcXeMTLDriver.bundle/Contents/Resources/ArcXeVideo.bundle ] ||
        { echo "the installed Metal bundle has no ArcXeVideo.bundle (build/build_metal.sh VIDEO=)"; exit 1; }
    HW=(--metal-first --require-hardware)
else
    [ -f "$PLUG/Contents/MacOS/ArcXeVideo" ] || { echo "$PLUG is not ArcXeVideo.bundle"; exit 1; }
    HW=(--plugin "$PLUG")
fi
PROBE="${FF%ffmpeg}ffprobe"

# the kext's count of the decoders' interrupts ($1 = 1) or of the contexts open on them ($1 = 2)
media() {
    sysctl -n debug.arcxe_media 2> /dev/null | tr ' ' '\n' | sed -n "s/^vcs[0-9]*:\([0-9]*\)\/\([0-9]*\)\$/\\$1/p" | paste -sd+ - | bc 2> /dev/null || echo 0
}
limited() { perl -e 'alarm shift; exec @ARGV or die "exec: $!"' "$@"; }

# one case: <clip> <label> <least dB> <kbit/s or 0> <key pictures every n or 0> <arcxe-vtenc arguments...>
fail=0
one() {
    local clip=$1 label=$2 floor=$3 rate=$4 keys=$5; shift 5
    local name out why="" before after left n got db kbps where want
    name=$(basename "$clip"); out="$T/out.mp4"; rm -f "$out"
    before=$(media 1)
    if ! limited "$LIMIT" "$VT" "${HW[@]}" "$@" "$clip" "$out" > /dev/null 2> "$T/enc.err" < /dev/null; then
        why="; $(grep -v 'MESA\|^Metal:' "$T/enc.err" | head -1 | cut -c1-200)"
    fi
    after=$(media 1); left=$(media 2)
    grep -q "^encoder: hardware" "$T/enc.err" || why="$why; the encoder was not a hardware one"
    grep -q " 0 answered late" "$T/enc.err" || why="$why; samples came back late"
    [ "$after" -gt "$before" ] || why="$why; the kext counted no engine interrupt"
    [ "$left" -eq 0 ] || why="$why; $left engine contexts left open"
    if [ -s "$out" ]; then
        n=$(sed -n 's/.*: \([0-9]*\) pictures in, .*/\1/p' "$T/enc.err")
        "$FF" -nostdin -v info -i "$out" -i "$clip" -lavfi "[0:v]settb=1/1000,setpts=N[a];[1:v]settb=1/1000,setpts=N[b];[a][b]psnr" \
            -f null - > "$T/psnr.txt" 2>&1 < /dev/null
        got=$("$PROBE" -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames -of csv=p=0 "$out" < /dev/null)
        db=$(grep -o "average:[0-9.]*" "$T/psnr.txt" | tail -1 | cut -d: -f2)
        kbps=$(sed -n 's/.* bytes, \([0-9]*\) kbit\/s.*/\1/p' "$T/enc.err")
        # (the decoder's own word on the file, apart from the measuring, whose output has nowhere to go and says so)
        "$FF" -nostdin -v warning -i "$out" -map 0:v -f null - > "$T/dec.txt" 2>&1 < /dev/null || why="$why; the software decoder gave up"
        [ -s "$T/dec.txt" ] && why="$why; the software decoder complained: $(head -1 "$T/dec.txt" | cut -c1-120)"
        [ "${got:-0}" = "${n:-x}" ] || why="$why; $n pictures went in and ${got:-0} decode"
        [ -n "$db" ] && [ "$(echo "$db >= $floor" | bc)" = 1 ] || why="$why; ${db:-no} dB, less than $floor"
        if [ "$rate" -gt 0 ]; then
            [ -n "$kbps" ] && [ "$kbps" -ge $((rate * 70 / 100)) ] && [ "$kbps" -le $((rate * 130 / 100)) ] ||
                why="$why; ${kbps:-?} kbit/s where $rate was asked for"
        fi
        if [ "$keys" -gt 0 ]; then
            where=$("$PROBE" -v error -select_streams v:0 -show_entries packet=flags -of csv=p=0 "$out" < /dev/null | grep -n K | cut -d: -f1 | paste -sd, -)
            want=$(seq 1 "$keys" "$n" | paste -sd, -)
            [ "$where" = "$want" ] || why="$why; key pictures at $where, asked for at $want"
        fi
    else
        why="$why; no file was written"
    fi
    if [ -z "$why" ]; then
        echo "PASS $name, $label: $n pictures, ${db} dB, ${kbps} kbit/s$([ "$rate" -gt 0 ] && echo " of $rate")"
    else
        echo "FAIL $name, $label: ${why#; }"
        fail=1
    fi
}

for clip in "$@"; do
    pix=$("$PROBE" -v error -select_streams v:0 -show_entries stream=pix_fmt -of csv=p=0 "$clip" < /dev/null)
    w=$("$PROBE" -v error -select_streams v:0 -show_entries stream=width -of csv=p=0 "$clip" < /dev/null)
    h=$("$PROBE" -v error -select_streams v:0 -show_entries stream=height -of csv=p=0 "$clip" < /dev/null)
    # a bit rate that suits the size: about 0.065 bits a pixel at 30 pictures a second
    rate=$((w * h * 2 / 1000))
    case "$pix" in
        yuv420p)
            for codec in ${VT_CODECS:-h264 hevc av1}; do
                one "$clip" "$codec at the default quality" 36 0 0 --codec $codec
                one "$clip" "$codec at $rate kbit/s" 33 "$rate" 0 --codec $codec --bitrate "$rate"
                one "$clip" "$codec at a constant $rate kbit/s" 33 "$rate" 0 --codec $codec --bitrate "$rate" --constant
                one "$clip" "$codec, a key picture every 25" 36 0 25 --codec $codec --force-key 25 --keyint 1000
                one "$clip" "$codec, the bit rate changed twice" 30 0 0 --codec $codec --bitrate "$rate" --rate-at "30:$((rate * 2))" --rate-at "80:$((rate / 2))"
            done ;;
        yuv420p10le)
            case " ${VT_CODECS:-h264 hevc av1} " in *" hevc "*)
                one "$clip" "hevc Main 10 at the default quality" 36 0 0 --codec hevc --ten-bit
                one "$clip" "hevc Main 10 at $rate kbit/s" 33 "$rate" 0 --codec hevc --ten-bit --bitrate "$rate" ;;
            esac
            one "$clip" "av1 at 10 bits at the default quality" 36 0 0 --codec av1 --ten-bit
            one "$clip" "av1 at 10 bits at $rate kbit/s" 33 "$rate" 0 --codec av1 --ten-bit --bitrate "$rate" ;;
        *) echo "SKIP $(basename "$clip"): pixel format $pix" ;;
    esac
done
exit $fail
