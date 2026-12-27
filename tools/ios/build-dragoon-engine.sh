#!/bin/bash
# Builds the engine for iOS devices (arm64) as one object an app links, on a Mac with Xcode, CMake, Ninja, Rust and its
# aarch64-apple-ios target. No game data goes in.
#   DRAGOON_DIR  a Dragoon checkout at 3004f02 with tools/ios/dragoon-ios.patch applied
#   BUILD        the build folder (default: build-ios)
#   VERSION      the engine's version (default: none)
# The result is $BUILD/engine: libppo_engine_dragoon.a, whose only exported symbol is ppo_engine_dragoon, and
# engine-assets/, the files the runtime reads (the launcher's runtime_dir), and link-flags.txt for the app's link.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=${BUILD:-$root/build-ios}
: "${DRAGOON_DIR:?a Dragoon checkout with tools/ios/dragoon-ios.patch applied}"
min=15.0

cmake -S "$root/wiicompiled/runtime" -B "$build" -G Ninja \
  -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=iphoneos -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=$min -DCMAKE_BUILD_TYPE=Release -DAURORA_SDL3_PROVIDER=vendor \
  "-DCMAKE_IGNORE_PREFIX_PATH=/opt/homebrew;/usr/local;/opt/X11;/usr/X11R6" \
  -DCMAKE_C_FLAGS=-fno-common -DMKW_IOS_EMBEDDED=ON -DDRAGOON_DIR="$DRAGOON_DIR" "-DDRAGOON_ENGINE_VERSION=${VERSION:-}"
cmake --build "$build" --target WiiCompiled

# The archives a program's link would take: that line is in build.ninja only with MKW_IOS_EMBEDDED off, so it is
# configured (not built) that way for a moment.
cmake -DMKW_IOS_EMBEDDED=OFF "$build" >/dev/null
line=$(grep '^build WiiCompiled.app/WiiCompiled:' "$build/build.ninja")
cmake -DMKW_IOS_EMBEDDED=ON "$build" >/dev/null
cd "$build"
archives=$(tr ' ' '\n' <<<"$line" | grep '\.a$' | grep -v '^/Applications\|^/.*/SDKs/' | sort -u)
relative=$(grep -v '^/\|^dragoon/' <<<"$archives" || true)
# Some are built for that link only.
[[ -z $relative ]] || xargs ninja <<<"$relative"

rm -rf engine && mkdir -p engine/engine-assets
# One object with every other symbol hidden (common symbols can't be: -fno-common above): Emissary's library, in the same app, has nearly all of the same names.
all=()
while read -r archive; do all+=("$archive"); done <<<"$archives"
echo _ppo_engine_dragoon > engine/exports.txt
xcrun --sdk iphoneos ld -r -arch arm64 -platform_version ios $min "$(xcrun --sdk iphoneos --show-sdk-version)" \
  -exported_symbols_list engine/exports.txt -force_load libWiiCompiled.a "${all[@]}" -o engine/ppo_engine_dragoon.o
rm -f engine/libppo_engine_dragoon.a
xcrun --sdk iphoneos libtool -static -o engine/libppo_engine_dragoon.a engine/ppo_engine_dragoon.o
rm engine/ppo_engine_dragoon.o engine/exports.txt
# Weak references nothing defines, which the app's link must allow (ld64 wants each named).
nm -m -u engine/libppo_engine_dragoon.a | grep -oE '_(dragoon_func_[0-9A-F]+_eabi|__executable_start|__llvm_profile_write_file)$' |
  sort -u | sed 's/^/-Wl,-U,/' > engine/link-flags.txt

assets=$root/wiicompiled/runtime/assets
cp "$assets/dsp/dsp_coef.bin" "$assets/certs/cacert.pem" engine/engine-assets/
cp -R "$assets/wii" engine/engine-assets/wii_bootstrap
ls -l engine
