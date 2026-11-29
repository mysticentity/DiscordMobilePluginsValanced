#!/usr/bin/env bash
# Builds libvoicechanger.so and copies it into src/main/resources/native/<abi>/ so Gradle packs it
# into plugin.jar. Requires the Android NDK (set ANDROID_NDK_HOME) and cmake.
set -euo pipefail
: "${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME to your NDK directory}"

HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="$HERE/../src/main/resources/native"

for ABI in arm64-v8a armeabi-v7a; do
  cmake -S "$HERE" -B "$HERE/build/$ABI" \
    -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$ABI" -DANDROID_PLATFORM=android-24 -DCMAKE_BUILD_TYPE=Release
  cmake --build "$HERE/build/$ABI"
  mkdir -p "$OUT/$ABI"
  cp "$HERE/build/$ABI/libvoicechanger.so" "$OUT/$ABI/"
  echo "built $ABI"
done
