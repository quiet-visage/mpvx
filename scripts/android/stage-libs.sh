#!/usr/bin/env bash
# Collects a native binary and every shared library it needs (recursively, by DT_NEEDED) into one
# directory: jniLibs for the APK, or the push directory for on-device tests. System libraries are
# left out; anything else that cannot be found is an error. Unstripped copies of our own libraries
# go to <symbols-dir> for ndk-stack / simpleperf (docs/android-port-spec.md §4.5, §12).
# Invoked only by Android tasks. Usage: stage-libs.sh <out-dir> <symbols-dir> <readelf> <search-dirs:...> <binary>...
set -euo pipefail
out=$1 syms=$2 readelf=$3 search=$4; shift 4
system="libc.so libm.so libdl.so liblog.so libandroid.so libEGL.so libGLESv1_CM.so libGLESv2.so libGLESv3.so
libvulkan.so libz.so libmediandk.so libOpenSLES.so libaaudio.so libjnigraphics.so libnativewindow.so
libsync.so libbinder_ndk.so libcamera2ndk.so libamidi.so libnativehelper.so libicu.so"
mkdir -p "$out" "$syms"
declare -A seen=()
find_lib() {
  local IFS=:
  for d in $search; do [ -f "$d/$1" ] && { echo "$d/$1"; return 0; }; done
  return 1
}
stage() { # stage <path>
  local path=$1 name
  name=$(basename "$path")
  [ -n "${seen[$name]:-}" ] && return 0
  seen[$name]=1
  cp -f "$path" "$out/$name"
  case "$path" in */.deps/*|*/ndk/*) ;; *) cp -f "$path" "$syms/$name" ;; esac
  local needed
  needed=$("$readelf" -d "$path" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p')
  for n in $needed; do
    if tr ' ' '\n' <<<"$system" | grep -qxF -- "$n"; then continue; fi
    local p
    if ! p=$(find_lib "$n"); then echo "stage-libs: $name needs $n, not found in $search" >&2; exit 1; fi
    stage "$p"
  done
}
for bin in "$@"; do stage "$bin"; done
echo "staged into $out: ${!seen[*]}"
