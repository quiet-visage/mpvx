#!/usr/bin/env bash
# Installs the pinned Android toolchain at user level (no sudo):
# JDK, SDK cmdline-tools + platform/build-tools/NDK, ninja, meson, gperf, nasm, Gradle, Rust.
# Invoked only by `task android:setup` (docs/android-port-spec.md §13); reads android/toolchain.env.
set -euo pipefail
: "${ANDROID_SDK_ROOT:?}" "${ANDROID_TOOLS_DIR:?}" "${NDK_VERSION:?}" "${RUST_TOOLCHAIN:?}"

tools="$ANDROID_TOOLS_DIR"
mkdir -p "$tools/bin" "$ANDROID_SDK_ROOT"
dl() { curl -fL --retry 3 -o "$2" "$1"; }
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT

# JDK
if [ ! -x "$tools/jdk/bin/javac" ]; then
  echo "== JDK $JDK_VERSION"
  dl "$JDK_URL" "$tmp/jdk.tgz"
  mkdir -p "$tools/jdk" && tar -xzf "$tmp/jdk.tgz" -C "$tools/jdk" --strip-components=1
fi
export JAVA_HOME="$tools/jdk" PATH="$tools/jdk/bin:$tools/bin:$PATH"

# ninja
if [ ! -x "$tools/bin/ninja" ]; then
  echo "== ninja $NINJA_VERSION"
  dl "https://github.com/ninja-build/ninja/releases/download/v$NINJA_VERSION/ninja-linux.zip" "$tmp/ninja.zip"
  unzip -o -q "$tmp/ninja.zip" -d "$tools/bin"
fi

# meson (runs from its source tree)
if [ ! -x "$tools/bin/meson" ]; then
  echo "== meson $MESON_VERSION"
  dl "https://github.com/mesonbuild/meson/releases/download/$MESON_VERSION/meson-$MESON_VERSION.tar.gz" "$tmp/meson.tgz"
  rm -rf "$tools/meson" && mkdir -p "$tools/meson"
  tar -xzf "$tmp/meson.tgz" -C "$tools/meson" --strip-components=1
  printf '#!/bin/sh\nexec python3 "%s/meson/meson.py" "$@"\n' "$tools" > "$tools/bin/meson"
  chmod +x "$tools/bin/meson"
fi

# gperf (fontconfig needs it)
if [ ! -x "$tools/bin/gperf" ]; then
  echo "== gperf $GPERF_VERSION"
  dl "https://ftp.gnu.org/gnu/gperf/gperf-$GPERF_VERSION.tar.gz" "$tmp/gperf.tgz"
  tar -xzf "$tmp/gperf.tgz" -C "$tmp"
  (cd "$tmp/gperf-$GPERF_VERSION" && ./configure -q --prefix="$tools" && make -s -j"${JOBS:-2}" && make -s install)
fi

# nasm (ffmpeg's and dav1d's x86_64 assembly)
if [ ! -x "$tools/bin/nasm" ]; then
  echo "== nasm $NASM_VERSION"
  dl "https://www.nasm.us/pub/nasm/releasebuilds/$NASM_VERSION/nasm-$NASM_VERSION.tar.gz" "$tmp/nasm.tgz"
  tar -xzf "$tmp/nasm.tgz" -C "$tmp"
  (cd "$tmp/nasm-$NASM_VERSION" && ./configure -q --prefix="$tools" && make -s -j"${JOBS:-2}" && make -s install)
fi

# Gradle (used once to generate the wrapper; the wrapper pins the version afterwards)
if [ ! -x "$tools/gradle/bin/gradle" ]; then
  echo "== Gradle $GRADLE_VERSION"
  dl "https://services.gradle.org/distributions/gradle-$GRADLE_VERSION-bin.zip" "$tmp/gradle.zip"
  unzip -q "$tmp/gradle.zip" -d "$tmp" && rm -rf "$tools/gradle" && mv "$tmp/gradle-$GRADLE_VERSION" "$tools/gradle"
fi

# Android SDK
sdkm="$ANDROID_SDK_ROOT/cmdline-tools/latest/bin/sdkmanager"
if [ ! -x "$sdkm" ]; then
  echo "== Android cmdline-tools $SDK_CMDLINE_TOOLS"
  dl "https://dl.google.com/android/repository/commandlinetools-linux-${SDK_CMDLINE_TOOLS}_latest.zip" "$tmp/clt.zip"
  unzip -q "$tmp/clt.zip" -d "$tmp/clt"
  mkdir -p "$ANDROID_SDK_ROOT/cmdline-tools" && rm -rf "$ANDROID_SDK_ROOT/cmdline-tools/latest"
  mv "$tmp/clt/cmdline-tools" "$ANDROID_SDK_ROOT/cmdline-tools/latest"
fi
echo "== SDK packages"
yes | "$sdkm" --sdk_root="$ANDROID_SDK_ROOT" --licenses >/dev/null || true
"$sdkm" --sdk_root="$ANDROID_SDK_ROOT" \
  "platforms;android-$PLATFORM_API" "build-tools;$BUILD_TOOLS" "ndk;$NDK_VERSION" "platform-tools"

# Rust
if ! command -v rustup >/dev/null && [ ! -x "$HOME/.cargo/bin/rustup" ]; then
  echo "== rustup"
  dl https://sh.rustup.rs "$tmp/rustup.sh"
  sh "$tmp/rustup.sh" -y --no-modify-path --profile minimal --default-toolchain none
fi
export PATH="$HOME/.cargo/bin:$PATH"
rustup toolchain install "$RUST_TOOLCHAIN" --profile minimal
rustup target add --toolchain "$RUST_TOOLCHAIN" aarch64-linux-android x86_64-linux-android

echo "== done. Run: task android:doctor"
