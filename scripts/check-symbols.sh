#!/usr/bin/env bash
# Binary leakage audit (docs/android-port-spec.md §3.7): the desktop binary carries no Android
# code, and libmpvx.so carries no desktop-session code. Invoked by `task check:symbols`.
# Usage: check-symbols.sh [--desktop <binary>] [--android <libmpvx.so> <llvm-nm> <llvm-strings>]
set -uo pipefail
fail=0
check() { # check <label> <haystack-file> <pattern...>
  local label=$1 file=$2; shift 2
  for p in "$@"; do
    if grep -qF -- "$p" "$file"; then echo "  LEAK  $label contains '$p'"; fail=1; fi
  done
}
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
while [ $# -gt 0 ]; do
  case $1 in
    --desktop)
      bin=$2; shift 2
      { nm -D "$bin" 2>/dev/null; nm "$bin" 2>/dev/null; strings -a "$bin"; } > "$tmp/desktop.txt"
      check "desktop $(basename "$bin")" "$tmp/desktop.txt" Java_ ANativeWindow_ AAudio __android_log JNI_OnLoad
      echo "  checked desktop binary $bin"
      ;;
    --android)
      lib=$2 nmtool=$3 strtool=$4; shift 4
      { "$nmtool" -D "$lib"; "$nmtool" "$lib" 2>/dev/null; "$strtool" -a "$lib"; } > "$tmp/android.txt"
      check "android $(basename "$lib")" "$tmp/android.txt" sd_bus_ xdg-open zenity kdialog org.freedesktop XDG_CONFIG_HOME
      echo "  checked Android library $lib"
      ;;
    *) echo "unknown argument $1" >&2; exit 2 ;;
  esac
done
[ $fail -eq 0 ] && echo "no platform leakage found"
exit $fail
