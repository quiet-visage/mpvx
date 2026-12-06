#!/bin/sh
# Writes the Phase 1 playback clips (docs/android-port-spec.md §14): 30 s, 60 fps test pattern
# with a tone, as 1080p H.264 (clip-1080p.mp4) and 1080p HEVC (clip-1080p-hevc.mp4, spike S3).
# Invoked by `task android:push-media`. Usage: make-media-clips.sh <out-dir>
set -eu
out=$1
mkdir -p "$out"
gen() { # gen <file> <codec args...>
  f=$1; shift
  [ -s "$out/$f" ] && return 0
  ffmpeg -loglevel error -y \
    -f lavfi -i "testsrc2=size=1920x1080:rate=60:duration=30" \
    -f lavfi -i "sine=frequency=440:duration=30" \
    "$@" -pix_fmt yuv420p -c:a aac -b:a 96k -movflags +faststart "$out/$f"
}
gen clip-1080p.mp4 -c:v libx264 -preset veryfast -b:v 8M -g 120
gen clip-1080p-hevc.mp4 -c:v libx265 -preset veryfast -b:v 6M -tag:v hvc1 -x265-params log-level=error
ls -l "$out"
