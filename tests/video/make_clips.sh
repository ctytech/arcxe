#!/bin/bash
# Makes the clips the video tests decode, with software encoders of an ffmpeg that is on the machine (libx264,
# libx265, libsvtav1, libvpx-vp9): moving test patterns with a little noise, so that every frame has motion and
# residue. Nothing is downloaded. Usage: tests/video/make_clips.sh <directory> [ffmpeg]
set -eu
DIR=${1:?usage: make_clips.sh <directory> [ffmpeg]}
FF=${2:-ffmpeg}
mkdir -p "$DIR"
cd "$DIR"
SRC=(-f lavfi -i testsrc2=size=1920x1080:rate=30 -f lavfi -i mandelbrot=size=1920x1080:rate=30)
F="[0:v][1:v]blend=all_expr=A*0.6+B*0.4,noise=alls=4:allf=t"
G=(-hide_banner -loglevel error -y)

clip() {    # <file> <filter tail> <seconds> <encoder options...>
    local out=$1 tail=$2 secs=$3; shift 3
    [ -s "$out" ] && return 0
    "$FF" "${G[@]}" "${SRC[@]}" -filter_complex "$F,$tail" -t "$secs" "$@" "$out"
}

clip h264_high_1080p.mp4     format=yuv420p                    4 -c:v libx264 -preset medium -profile:v high -bf 3 -refs 4 -g 48 -crf 22
clip h264_base_720p.mp4      scale=1280:720,format=yuv420p     4 -c:v libx264 -preset fast -profile:v baseline -g 30 -crf 23
clip h264_high_2160p.mp4     scale=3840:2160,format=yuv420p    2 -c:v libx264 -preset veryfast -crf 24
clip hevc_main_1080p.mp4     format=yuv420p                    4 -c:v libx265 -preset fast -crf 24 -x265-params log-level=error -tag:v hvc1
clip hevc_main10_1080p.mp4   format=yuv420p10le                4 -c:v libx265 -preset fast -crf 24 -x265-params log-level=error -tag:v hvc1
clip av1_main_1080p.mp4      format=yuv420p                    4 -c:v libsvtav1 -preset 8 -crf 32
clip av1_main10_1080p.mp4    format=yuv420p10le                4 -c:v libsvtav1 -preset 8 -crf 32
clip vp9_p0_1080p.webm       format=yuv420p                    4 -c:v libvpx-vp9 -deadline good -cpu-used 4 -crf 32 -b:v 0
clip vp9_p2_1080p.webm       format=yuv420p10le                4 -c:v libvpx-vp9 -deadline good -cpu-used 4 -crf 32 -b:v 0 -profile:v 2
# what the encoders are given: two seconds of the same picture, uncompressed
clip raw_1080p.nut           format=nv12                       2 -c:v rawvideo
ls -l
