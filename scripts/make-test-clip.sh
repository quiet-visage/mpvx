#!/bin/sh
# Regenerates tests/data/clip.mkv: 10 s, 160x120, test pattern + tone, with a cover attachment
# (input for the gdrive:// libmpv integration test and the EBML cover probe over range reads).
set -eu
out="${1:-$(dirname "$0")/../tests/data/clip.mkv}"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
ffmpeg -loglevel error -y -f lavfi -i "color=c=orange:s=64x64:d=1" -frames:v 1 "$tmp/cover.jpg"
ffmpeg -loglevel error -y \
  -f lavfi -i "testsrc2=size=160x120:rate=24:duration=10" \
  -f lavfi -i "sine=frequency=440:duration=10" \
  -c:v libx264 -preset veryfast -crf 40 -g 24 -pix_fmt yuv420p \
  -c:a aac -b:a 24k \
  -attach "$tmp/cover.jpg" -metadata:s:t:0 mimetype=image/jpeg -metadata:s:t:0 filename=cover.jpg \
  "$out"
