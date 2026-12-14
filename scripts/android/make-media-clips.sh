#!/bin/sh
# Writes the Phase 1 playback clips (docs/android-port-spec.md §14): 30 s, 60 fps test pattern
# with a tone, as 1080p H.264 (clip-1080p.mp4) and 1080p HEVC (clip-1080p-hevc.mp4, spike S3);
# and a 5 min 720p H.264 clip (clip-long-720p.mp4) for the resume and process-death checks (§14.3),
# since a 30 s clip is already "watched" by the time it is killed.
# Invoked by `task android:push-media`. Usage: make-media-clips.sh <out-dir>
set -eu
out=$1
mkdir -p "$out"
gen() { # gen <file> <size> <seconds> <codec args...>
  f=$1 size=$2 secs=$3; shift 3
  [ -s "$out/$f" ] && return 0
  ffmpeg -loglevel error -y \
    -f lavfi -i "testsrc2=size=$size:rate=60:duration=$secs" \
    -f lavfi -i "sine=frequency=440:duration=$secs" \
    "$@" -pix_fmt yuv420p -c:a aac -b:a 96k -movflags +faststart "$out/$f"
}
gen clip-1080p.mp4 1920x1080 30 -c:v libx264 -preset veryfast -b:v 8M -g 120
gen clip-1080p-hevc.mp4 1920x1080 30 -c:v libx265 -preset veryfast -b:v 6M -tag:v hvc1 -x265-params log-level=error
gen clip-long-720p.mp4 1280x720 300 -c:v libx264 -preset veryfast -b:v 1M -g 120
ls -l "$out"
