#!/bin/bash
# Builds the engine for Android (arm64-v8a, API 30: memfd_create) and packs it for the launcher, on a Mac or Linux with the
# NDK, CMake, Ninja, Python 3, Rust and its aarch64-linux-android target. No game data goes in, and nothing is translated.
#   ANDROID_NDK        the NDK's folder
#   DRAGOON_DIR        a Dragoon checkout at 3004f02 with tools/ios/dragoon-ios.patch applied, or its branch mobile-interp
#   VERSION            the engine's version (default: 0.0.0-android)
#   APP_VERSION        the launcher version of the online core, which the launcher compares before online play
#   BRAWL_ONLINE_ROOT  Brawl Online's core with tools/android/brawl-online-core-android.patch; without it: no online play
#   BUILD              the build folder (default: build-android)
#   DEPS               a folder with the third-party sources as <name>-src (as in a build's _deps): nothing is downloaded
#   JOBS               how many compilers at once (default: Ninja's choice)
# The result is $BUILD/pack/ppo-engine-dragoon-v<version>-android-arm64.zip. No Turnip GPU driver goes in (build.ps1
# downloads it), only the phone's own is used. Built with NDK 27.2, whose clang has no preserve_none for arm64: the
# interpreter then passes its state with the usual calling convention, which is right but slower. NDK 29 is not tried.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=${BUILD:-$root/build-android}
: "${ANDROID_NDK:?the NDK folder}" "${DRAGOON_DIR:?a Dragoon checkout with tools/ios/dragoon-ios.patch applied}"
: "${APP_VERSION:?the launcher version, such as 0.2.77}"
version=${VERSION:-0.0.0-android}

options=()
features=(--feature discImages)
if [[ -n ${BRAWL_ONLINE_ROOT:-} ]]; then
  options+=("-DBRAWL_ONLINE_ROOT=$BRAWL_ONLINE_ROOT" "-DBRAWL_ONLINE_APP_VERSION=$APP_VERSION")
  features+=(--feature core --feature readOnlyCard --feature playback)
fi
if [[ -n ${DEPS:-} ]]; then
  options+=(-DFETCHCONTENT_FULLY_DISCONNECTED=ON)
  for source in "$DEPS"/*-src; do
    name=$(basename "$source" -src | tr '[:lower:]' '[:upper:]')
    options+=("-DFETCHCONTENT_SOURCE_DIR_$name=$source")
  done
fi
cmake -S "$root/wiicompiled/runtime" -B "$build" -G Ninja \
  "-DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-30 -DANDROID_STL=c++_static -DCMAKE_BUILD_TYPE=Release \
  -DAURORA_SDL3_PROVIDER=vendor -DMKW_FLAT_MEMORY=OFF -DMKW_LEAN_MEMORY=ON -DBUILD_SHARED_LIBS=OFF \
  -DMKW_DRAGOON=ON "-DDRAGOON_DIR=$DRAGOON_DIR" ${options[@]+"${options[@]}"}
cmake --build "$build" --target WiiCompiled ${JOBS:+--parallel "$JOBS"}

strip=$(ls "$ANDROID_NDK"/toolchains/llvm/prebuilt/*/bin/llvm-strip | head -1)
stage=$build/stage
rm -rf "$stage" && mkdir -p "$stage/runtime"
"$strip" --strip-unneeded -o "$stage/libmain.so" "$build/libmain.so"
assets=$root/wiicompiled/runtime/assets
cp "$assets/dsp/dsp_coef.bin" "$assets/certs/cacert.pem" "$stage/runtime/"
cp -R "$assets/wii" "$stage/runtime/wii_bootstrap"
# Brawl Online's own data, which its build puts beside the library.
if [[ -d $build/Sys ]]; then cp -R "$build/Sys" "$stage/runtime/Sys"; fi
python3 "$root/tools/android/pack_engine.py" --library "$stage/libmain.so" --runtime "$stage/runtime" \
  --version "$version" --core "$APP_VERSION" "${features[@]}" --commit "$(git -C "$root" rev-parse HEAD)" --out "$build/pack"
