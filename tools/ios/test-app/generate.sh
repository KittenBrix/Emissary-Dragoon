#!/bin/bash
# Makes DragoonTest.xcodeproj (needs xcodegen).  ENGINE: the engine folder build-dragoon-engine.sh made.
set -euo pipefail
cd "$(dirname "$0")"
: "${ENGINE:?the engine folder that build-dragoon-engine.sh made}"
[[ -f $ENGINE/libppo_engine_dragoon.a ]] || { echo "no libppo_engine_dragoon.a in $ENGINE" >&2; exit 1; }
rm -rf engine && cp -R "$ENGINE" engine
echo "ENGINE_LINK_FLAGS = $(tr '\n' ' ' < engine/link-flags.txt)" > link.xcconfig
xcodegen generate --quiet
