#!/bin/sh
# Manual test fixture for the watch queue, End-of-video HUD, Autoplay and playlists
# (docs/playlists-queue-spec.md §8). Writes short numbered clips:
#
#   <dir>/Queue Test/Queue Test S01E01.mkv … E06   six 4 s clips (Previous / Next / Autoplay)
#   <dir>/Queue Test/Long Shelf/Long Shelf S01E01.mkv … E25   a shelf longer than its 20 previews
#
# Usage: scripts/make-queue-clips.sh [dir]   (default: ~/Videos/mpvx-queue-test)
# Then add <dir> as a library root (Settings › Library) and follow the steps it prints.
set -eu
dir="${1:-$HOME/Videos/mpvx-queue-test}"
main="$dir/Queue Test"
shelf="$main/Long Shelf"
mkdir -p "$main" "$shelf"

clip() {  # clip <out> <seconds> <label>
  ffmpeg -loglevel error -y \
    -f lavfi -i "testsrc2=size=320x180:rate=24:duration=$2" \
    -f lavfi -i "sine=frequency=440:duration=$2" \
    -vf "drawtext=text='$3':fontsize=36:fontcolor=white:box=1:boxcolor=black@0.6:x=(w-tw)/2:y=(h-th)/2" \
    -c:v libx264 -preset veryfast -crf 35 -pix_fmt yuv420p -c:a aac -b:a 32k "$1" 2>/dev/null ||
  ffmpeg -loglevel error -y \
    -f lavfi -i "testsrc2=size=320x180:rate=24:duration=$2" \
    -f lavfi -i "sine=frequency=440:duration=$2" \
    -c:v libx264 -preset veryfast -crf 35 -pix_fmt yuv420p -c:a aac -b:a 32k "$1"
}

for i in 1 2 3 4 5 6; do
  clip "$main/Queue Test S01E0$i.mkv" 4 "E0$i"
done
for i in $(seq -w 1 25); do
  clip "$shelf/Long Shelf S01E$i.mkv" 2 "Shelf E$i"
done

cat <<STEPS
Clips written to: $dir

Add it as a library root (Settings › Library), then check:
 1. Open "Queue Test", play E03. Previous plays E02; Next plays E03 again, then E04.
 2. With Autoplay off, let a clip end: the End-of-video HUD shows Go to library,
    "Play next: Queue Test · S01E0x" and the Autoplay switch. Space plays next; Esc dismisses.
 3. Turn the HUD's switch on: the next clip starts. Let it end: the following one starts, no HUD.
 4. Settings › Playback › Autoplay countdown = 3 s: the HUD counts down on Play next.
 5. Loop mode = Loop queue on E06: at its end the queue wraps to E01.
 6. Go to library while a clip plays (mini tile); with Autoplay on, the next clip starts in the
    tile and the tile stays a tile. With a countdown set, the tile's progress line pulses.
 7. On Home, click the 5th card of the "Long Shelf" shelf; press Next until E21 plays.
 8. Press P: add to a new playlist by typing a name + Enter. Press Shift+P: it asks before adding
    the same clip again. Undo on the toast removes it.
 9. Open the playlist from the sidebar: play, rename, move entries, delete (Undo restores).
10. Rename a clip on disk that is in a playlist: its card shows "Unavailable" and explains itself.
STEPS
