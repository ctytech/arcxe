#!/bin/bash
# Encodes an uncompressed clip on the card's video engines, through Mesa's Vulkan Video and an ffmpeg built with
# Vulkan, at a constant quantizer (no rate control: that needs the HuC firmware), then decodes what came out in
# software and measures it against what went in. Run on the machine with the card, as decode.sh is.
#
# With the HuC firmware loaded (ArcXe 0.28.0) the H.264 and H.265 encoders are also asked to keep a bit rate
# (VIDEO_TEST_KBIT, 4000), constant and variable; Mesa has no rate control for AV1.
#
# usage: tests/video/encode.sh <ffmpeg with Vulkan> <reference ffmpeg> <dir with libvulkan*.dylib> <raw clip> [encoder...]
#
# An encoder passes when the stream holds every frame, a software decoder reads it without complaint, and its
# picture's PSNR against the source is at least VIDEO_TEST_PSNR dB (36), frame by frame in order (the n-th frame
# that comes out against the n-th that went in, whatever the two files say of their times).
set -u
FF=${1:?usage: encode.sh <ffmpeg with Vulkan> <reference ffmpeg> <driver dir> <raw clip> [encoder...]}
REF=${2:?reference ffmpeg}
DRV=${3:?driver dir}
RAW=${4:?raw clip}
shift 4
[ $# -gt 0 ] || set -- h264_vulkan hevc_vulkan av1_vulkan
T=$(mktemp -d) || exit 1
trap 'rm -rf "${T:?}"' EXIT
export DYLD_LIBRARY_PATH="$DRV${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
export ANV_DEBUG="video-decode,video-encode${ANV_DEBUG:+,$ANV_DEBUG}"
limited() { perl -e 'alarm shift; exec @ARGV or die "exec: $!"' "$@"; }
LIMIT=${VIDEO_TEST_SECONDS:-120}
WANT=${VIDEO_TEST_PSNR:-36}
frames=$("${REF%ffmpeg}ffprobe" -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames -of csv=p=0 "$RAW")
size_wh=$("${REF%ffmpeg}ffprobe" -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0:s=x "$RAW")
"$REF" -hide_banner -loglevel error -i "$RAW" -f rawvideo -pix_fmt yuv420p -y "$T/src.yuv" || exit 1

fail=0
# with the HuC (sysctl debug.arcxe_media says so) the H.264 and H.265 encoders also keep a bit rate
if sysctl -n debug.arcxe_media 2> /dev/null | grep -q "offered, HuC"; then RATE=${VIDEO_TEST_KBIT:-4000}; else RATE=0; fi
secs_of=$(echo "$frames" | awk '{printf "%.3f", $1 / 30}')
rate_test() {    # <encoder> <mode>
    local enc=$1 mode=$2 out="$T/$1-$2.mkv" got size kbit psnr
    limited "$LIMIT" "$FF" -hide_banner -loglevel error -init_hw_device vulkan=vk -filter_hw_device vk -i "$RAW" \
        -vf format=nv12,hwupload -c:v "$enc" -rc_mode "$mode" -b:v "${RATE}k" -maxrate "${RATE}k" -g 30 -bf 0 -y "$out" \
        2> "$T/enc.err" || { echo "FAIL $enc ($mode ${RATE} kbit/s): not encoded on the card: $(grep -v '^MESA: warning' "$T/enc.err" | head -2 | tr '\n' ' ')"; fail=1; return; }
    got=$("${REF%ffmpeg}ffprobe" -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames -of csv=p=0 "$out")
    size=$(stat -f %z "$out")
    kbit=$(echo "$size $secs_of" | awk '{printf "%d", $1 * 8 / $2 / 1000}')
    "$REF" -hide_banner -loglevel error -i "$out" -f rawvideo -pix_fmt yuv420p -y "$T/out.yuv" 2> /dev/null
    psnr=$("$REF" -hide_banner -loglevel info -f rawvideo -pix_fmt yuv420p -s "$size_wh" -i "$T/out.yuv" \
           -f rawvideo -pix_fmt yuv420p -s "$size_wh" -i "$T/src.yuv" -lavfi psnr -f null - 2>&1 |
           sed -n 's/.*PSNR.*average:\([0-9.inf]*\).*/\1/p' | tail -1)
    # within 30% of the rate asked for, and still a picture
    if [ "$got" = "$frames" ] && [ "$kbit" -ge $(( RATE * 7 / 10 )) ] && [ "$kbit" -le $(( RATE * 13 / 10 )) ] &&
       [ "$(echo "${psnr:-0}" | awk '{print ($1 + 0 >= 30) ? 1 : 0}')" = 1 ]; then
        echo "PASS $enc ($mode, $RATE kbit/s asked): $got frames, $kbit kbit/s, PSNR $psnr dB against the source"
    else
        echo "FAIL $enc ($mode, $RATE kbit/s asked): $got of $frames frames, $kbit kbit/s, PSNR ${psnr:-none} dB"
        fail=1
    fi
}
for enc in "$@"; do
    case "$enc" in
        av1_vulkan) qp=96 ;;        # AV1 counts its quantizer from 0 to 255
        *)          qp=24 ;;
    esac
    out="$T/$enc.mkv"
    start=$(perl -MTime::HiRes=time -e 'printf "%.3f", time')
    limited "$LIMIT" "$FF" -hide_banner -loglevel error -init_hw_device vulkan=vk -filter_hw_device vk -i "$RAW" \
        -vf format=nv12,hwupload -c:v "$enc" -rc_mode cqp -qp "$qp" -g 30 -bf 0 -y "$out" 2> "$T/enc.err"
    rc=$?
    end=$(perl -MTime::HiRes=time -e 'printf "%.3f", time')
    if [ $rc -ne 0 ] || [ ! -s "$out" ]; then
        echo "FAIL $enc: not encoded on the card: $(grep -v '^MESA: warning' "$T/enc.err" | head -2 | tr '\n' ' ')"
        fail=1; continue
    fi
    got=$("${REF%ffmpeg}ffprobe" -v error -select_streams v:0 -count_frames -show_entries stream=nb_read_frames -of csv=p=0 "$out")
    # both as bare frames, so that the n-th is measured against the n-th whatever the files say of their times
    "$REF" -hide_banner -loglevel error -i "$out" -f rawvideo -pix_fmt yuv420p -y "$T/out.yuv" 2> /dev/null
    psnr=$("$REF" -hide_banner -loglevel info -f rawvideo -pix_fmt yuv420p -s "$size_wh" -i "$T/out.yuv" \
           -f rawvideo -pix_fmt yuv420p -s "$size_wh" -i "$T/src.yuv" -lavfi psnr -f null - 2>&1 |
           sed -n 's/.*PSNR.*average:\([0-9.inf]*\).*/\1/p' | tail -1)
    errs=$("$REF" -hide_banner -loglevel error -i "$out" -f null - 2>&1 | wc -l | tr -d ' ')
    size=$(stat -f %z "$out")
    secs=$(echo "$end - $start" | bc)
    ok=$(echo "${psnr:-0} $WANT" | awk '{print ($1 == "inf" || $1 + 0 >= $2) ? 1 : 0}')
    if [ "$got" = "$frames" ] && [ "$errs" = 0 ] && [ "$ok" = 1 ]; then
        echo "PASS $enc (qp $qp): $got frames, $size bytes, PSNR $psnr dB against the source; $secs s"
    else
        echo "FAIL $enc (qp $qp): $got of $frames frames, $size bytes, PSNR ${psnr:-none} dB (wanted $WANT), $errs complaint(s) of the software decoder"
        fail=1
    fi
    case "$enc" in
        h264_vulkan|hevc_vulkan) [ "$RATE" -eq 0 ] || { rate_test "$enc" cbr; rate_test "$enc" vbr; } ;;
    esac
done
[ "$RATE" -ne 0 ] || echo "(no HuC runs: the encoders' rate control was not tried)"
exit $fail
