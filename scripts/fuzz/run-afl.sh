#!/usr/bin/env bash
# Coverage-guided fuzzing campaign with AFL++ in GCC-plugin mode (docs/configuration-ui-spec.md §7.2.2).
#
#   scripts/fuzz/run-afl.sh [config|chord] [extra afl-fuzz args...]
#
# Environment: AFL_DURATION (seconds, default 86400 = 24 h), AFL_BUILD_DIR (default build/fuzz-afl).
# Crashes and hangs land in build/fuzz/afl-<target>/default/{crashes,hangs}. Minimize each with
# afl-tmin and commit it to tests/fuzz/regressions/<target>/, plus a line in its README.md.
set -euo pipefail

target="${1:-config}"
shift || true
root="$(cd "$(dirname "$0")/../.." && pwd)"
build="${AFL_BUILD_DIR:-$root/build/fuzz-afl}"
out="$root/build/fuzz/afl-$target"
duration="${AFL_DURATION:-86400}"

command -v afl-g++-fast >/dev/null || { echo "afl-g++-fast not found (dnf install american-fuzzy-lop)"; exit 1; }

export AFL_USE_ASAN=1 AFL_USE_UBSAN=1
cmake -S "$root" -B "$build" -G "Unix Makefiles" \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_CXX_COMPILER=afl-g++-fast \
    -DMPVX_BUILD_TESTS=ON -DMPVX_BUILD_FUZZERS=ON \
    -DCPM_SOURCE_CACHE="$root/.cpm-cache"
cmake --build "$build" -j --target "mpvx_fuzz_${target}_afl" mpvx_fuzz_dict

mkdir -p "$out"
dict="$build/tests/fuzz/config.dict"
exec afl-fuzz -i "$root/tests/fuzz/corpus/$target" -o "$out" -x "$dict" -t 50 -V "$duration" "$@" \
    -- "$build/tests/fuzz/mpvx_fuzz_${target}_afl"
