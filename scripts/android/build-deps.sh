#!/usr/bin/env bash
# Builds libmpv + ffmpeg + libass + libplacebo (+ friends) with mpv-android's pinned
# buildscripts against our NDK (docs/android-port-spec.md §4.3), and fetches the Slint source.
# Invoked only by `task android:deps`. Usage: build-deps.sh <deps-dir> <ndk> <sdk> <arm64|x86_64> <stamp>
set -euo pipefail
deps=$1 ndk=$2 sdk=$3 arch=$4 stamp=$5
: "${MPV_ANDROID_REV:?}" "${MPV_ANDROID_REPO:?}" "${SLINT_VERSION:?}"
jobs=${JOBS:-2}

fetch() { # fetch <dir> <repo> <rev>
  local dir=$1 repo=$2 rev=$3
  if [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" != "$rev" ]; then
    mkdir -p "$dir"
    git -C "$dir" init -q
    git -C "$dir" remote add origin "$repo" 2>/dev/null || git -C "$dir" remote set-url origin "$repo"
    git -C "$dir" fetch -q --depth 1 origin "$rev"
    git -C "$dir" checkout -q --force FETCH_HEAD
  fi
}

# Slint source (built by our CMake via add_subdirectory, see cmake/Dependencies.cmake)
if [ ! -f "$deps/slint/Cargo.toml" ]; then
  git clone -q --depth 1 --branch "v$SLINT_VERSION" https://github.com/slint-ui/slint "$deps/slint"
fi
# Local fixes to the pinned Slint (patches/slint/*.patch); each is applied once.
repo=$(cd "$(dirname "$0")/../.." && pwd)
for p in "$repo"/patches/slint/*.patch; do
  [ -f "$p" ] || continue
  if git -C "$deps/slint" apply --reverse --check "$p" 2>/dev/null; then continue; fi
  echo "Applying $(basename "$p") to Slint"
  git -C "$deps/slint" apply "$p"
done

# mpv-android buildscripts
src=$deps/mpv-android
fetch "$src" "$MPV_ANDROID_REPO" "$MPV_ANDROID_REV"
cd "$src/buildscripts"
. ./include/depinfo.sh
mkdir -p sdk/bin
ln -sfn "$ndk" "sdk/android-ndk-$v_ndk"
ln -sfn "$sdk" "sdk/android-sdk-linux"
grep -qF "$v_ndk_n" "sdk/android-ndk-$v_ndk/source.properties" ||
  { echo "mpv-android expects NDK $v_ndk_n; android/toolchain.env pins another" >&2; exit 1; }

# Our one change to mpv-android's recipe: ffmpeg's lavfi input device, so the on-device tests can
# synthesize media (av://lavfi:testsrc) like the desktop tests do. mpv-android disables all devices.
recipe="lavfi-indev"
grep -qF -- '--enable-indev=lavfi' scripts/ffmpeg.sh ||
  sed -i 's/--disable-{muxers,encoders,devices}/--disable-{muxers,encoders,devices} --enable-indev=lavfi/' scripts/ffmpeg.sh
grep -qF -- '--enable-indev=lavfi' scripts/ffmpeg.sh || { echo "could not enable ffmpeg's lavfi indev" >&2; exit 1; }

# IN_CI=1: shallow clones and the CI-pinned ffmpeg tag instead of ffmpeg master.
IN_CI=1 ./include/download-deps.sh

# Record what the unpinned upstream clones resolved to (dav1d, libass, libplacebo, mpv).
lock=$deps/mpv-android-deps.lock
: > "$lock"
echo "recipe $recipe" >> "$lock"
for d in deps/*/; do
  name=$(basename "$d")
  if [ -d "$d/.git" ]; then echo "$name $(git -C "$d" rev-parse HEAD)" >> "$lock"; fi
done

cores=$jobs ./buildall.sh --arch "$arch" mpv
test -f "prefix/$arch/lib/libmpv.so"
echo "$MPV_ANDROID_REV+$recipe" > "$stamp"
rm -rf deps/*/"_build_$arch"  # hundreds of MB; everything needed is in the prefix
echo "libmpv built: $src/buildscripts/prefix/$arch (resolved revisions in $lock)"
