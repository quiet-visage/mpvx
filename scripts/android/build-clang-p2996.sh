#!/usr/bin/env bash
# Builds the pinned clang-p2996 reflection compiler (docs/android-port-spec.md §4.1, option A):
#   1. stage1: clang + lld for the host, plus host libc++/libc++abi/libunwind (spike S1 host tests)
#   2. a hermetic static libc++/libc++abi for aarch64-linux-android against the NDK sysroot,
#      in its own ABI namespace (std::__p2996) so it never clashes with the NDK's libc++_shared.so
#      that libmpv loads into the same process.
# compiler-rt builtins and libunwind for Android are copied from the NDK's resource dir.
# Invoked only by `task android:toolchain`. Usage: build-clang-p2996.sh <base-dir> <ndk> <min-api>
set -euo pipefail
base=$1 ndk=$2 api=$3
: "${REFLECT_TOOLCHAIN:?}" "${REFLECT_REPO:?}"
jobs=${JOBS:-2}
src=$base/src install=$base/install
ndk_tc=$ndk/toolchains/llvm/prebuilt/linux-x86_64
sysroot=$ndk_tc/sysroot

# Source at the pinned commit (shallow).
if [ "$(git -C "$src" rev-parse HEAD 2>/dev/null)" != "$REFLECT_TOOLCHAIN" ]; then
  mkdir -p "$src"
  git -C "$src" init -q
  git -C "$src" remote add origin "$REFLECT_REPO" 2>/dev/null || git -C "$src" remote set-url origin "$REFLECT_REPO"
  git -C "$src" fetch -q --depth 1 origin "$REFLECT_TOOLCHAIN"
  git -C "$src" checkout -q --force FETCH_HEAD
fi

# GCC links LLVM through `ld.lld`; take it from the NDK (the toolbox has no lld package).
mkdir -p "$base/hostbin"
ln -sf "$ndk_tc/bin/ld.lld" "$base/hostbin/ld.lld"
export PATH="$base/hostbin:$PATH"

# ---- stage1: host compiler + host runtimes
cmake -G Ninja -S "$src/llvm" -B "$base/build/stage1" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$install" \
  -DLLVM_ENABLE_PROJECTS="clang;lld" \
  -DLLVM_ENABLE_RUNTIMES="libcxx;libcxxabi;libunwind" \
  -DLLVM_TARGETS_TO_BUILD="X86;AArch64" \
  -DLLVM_USE_LINKER=lld \
  -DLLVM_PARALLEL_COMPILE_JOBS="$jobs" -DLLVM_PARALLEL_LINK_JOBS=1 \
  -DLLVM_CCACHE_BUILD=ON \
  -DLLVM_ENABLE_ASSERTIONS=OFF \
  -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF \
  -DLLVM_INCLUDE_DOCS=OFF -DCLANG_INCLUDE_TESTS=OFF -DCLANG_INCLUDE_DOCS=OFF \
  -DLLVM_ENABLE_LIBXML2=OFF -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF \
  -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_LIBPFM=OFF \
  -DLIBCXX_INCLUDE_TESTS=OFF -DLIBCXX_INCLUDE_BENCHMARKS=OFF \
  -DLIBCXXABI_INCLUDE_TESTS=OFF -DLIBUNWIND_INCLUDE_TESTS=OFF
ninja -C "$base/build/stage1" -j"$jobs" \
  install-clang install-clang-resource-headers install-lld install-runtimes \
  install-llvm-ar install-llvm-ranlib install-llvm-nm

clang_ver=$("$install/bin/clang" -dumpversion | cut -d. -f1)
resdir=$("$install/bin/clang" -print-resource-dir)

# ---- Android runtime support from the NDK (compiler-rt builtins, libunwind)
ndk_res=$(echo "$ndk_tc"/lib/clang/*)
mkdir -p "$resdir/lib/linux/aarch64"
cp -f "$ndk_res/lib/linux/libclang_rt.builtins-aarch64-android.a" "$resdir/lib/linux/"
cp -f "$ndk_res/lib/linux/aarch64/libunwind.a" "$resdir/lib/linux/aarch64/"
# Clang looks for libunwind next to the builtins for Android targets.
cp -f "$ndk_res/lib/linux/aarch64/libunwind.a" "$resdir/lib/linux/libunwind.a"

# ---- hermetic static libc++ for aarch64-linux-android
# Bionic has no libpthread/librt/libatomic. The library checks below only compile (try-compile
# builds static libraries), so they would wrongly find them and embed link directives for them.
target=aarch64-linux-android$api
flags="--target=$target --sysroot=$sysroot -fPIC -D__ANDROID_MIN_SDK_VERSION__=$api"
cmake -G Ninja -S "$src/runtimes" -B "$base/build/android-aarch64" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="$install/android/aarch64" \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER="$install/bin/clang" -DCMAKE_CXX_COMPILER="$install/bin/clang++" \
  -DCMAKE_ASM_COMPILER="$install/bin/clang" \
  -DCMAKE_C_COMPILER_TARGET="$target" -DCMAKE_CXX_COMPILER_TARGET="$target" -DCMAKE_ASM_COMPILER_TARGET="$target" \
  -DCMAKE_SYSROOT="$sysroot" \
  -DCMAKE_C_FLAGS="$flags" -DCMAKE_CXX_FLAGS="$flags" \
  -DCMAKE_EXE_LINKER_FLAGS="-fuse-ld=lld -rtlib=compiler-rt -unwindlib=libunwind" \
  -DCMAKE_AR="$install/bin/llvm-ar" -DCMAKE_RANLIB="$install/bin/llvm-ranlib" \
  -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
  -DLLVM_ENABLE_RUNTIMES="libcxx;libcxxabi" \
  -DLLVM_ENABLE_PER_TARGET_RUNTIME_DIR=OFF \
  -DLIBCXX_ENABLE_SHARED=OFF -DLIBCXXABI_ENABLE_SHARED=OFF \
  -DLIBCXX_ENABLE_STATIC_ABI_LIBRARY=ON \
  -DLIBCXX_HERMETIC_STATIC_LIBRARY=ON -DLIBCXXABI_HERMETIC_STATIC_LIBRARY=ON \
  -DLIBCXX_ABI_NAMESPACE=__p2996 \
  -DLIBCXX_CXX_ABI=libcxxabi \
  -DLIBCXX_HAS_PTHREAD_LIB=OFF -DLIBCXX_HAS_RT_LIB=OFF -DLIBCXX_HAS_ATOMIC_LIB=OFF \
  -DLIBCXXABI_HAS_PTHREAD_LIB=OFF \
  -DLIBCXXABI_USE_LLVM_UNWINDER=OFF \
  -DLIBCXX_INCLUDE_TESTS=OFF -DLIBCXX_INCLUDE_BENCHMARKS=OFF -DLIBCXXABI_INCLUDE_TESTS=OFF
ninja -C "$base/build/android-aarch64" -j"$jobs" install-cxx install-cxxabi

echo "$REFLECT_TOOLCHAIN" > "$install/REVISION"
echo "clang-p2996 $clang_ver installed in $install"
