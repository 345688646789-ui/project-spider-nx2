#!/usr/bin/env bash
# Build spidermansd.nro for Nintendo Switch 2 (devkitA64 + libounce).
# Requires: devkitPro with devkitA64 and libounce, CMake >= 3.25, Ninja, the patched rexglue-sdk,
# a host build of the rexglue codegen tool, and your own recompiled game code in generated/.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SDK="${REXGLUE_SDK_DIR:-$ROOT/../rexglue-sdk}"
SDK_BUILD="${REXGLUE_SDK_BUILD_DIR:-$SDK/out/build-switch2-arm64}"
TOOLCHAIN="${DEVKITPRO:-/opt/devkitpro}/libounce/cmake/Switch2.cmake"
TOOLS="${DEVKITPRO:-/opt/devkitpro}/tools/bin"
JOBS="${JOBS:-$(nproc)}"

for f in generated/default/sources.cmake generated/gamelogic/sources.cmake; do
  if [ ! -f "$ROOT/$f" ]; then
    echo "missing $f: recompile your own Xbox 360 dump first (see README, Build)" >&2
    exit 1
  fi
done

# 1. Patched ReXGlue runtime for Switch 2
cmake -S "$SDK" -B "$SDK_BUILD" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DCMAKE_BUILD_TYPE=Release
cmake --build "$SDK_BUILD" --parallel "$JOBS"

# 2. Port executable
cmake -S "$ROOT" -B "$ROOT/build-switch2" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" -DCMAKE_BUILD_TYPE=Release \
  -DREX_SDK_DIR="$SDK" -DREX_SDK_BUILD_DIR="$SDK_BUILD"
cmake --build "$ROOT/build-switch2" --parallel "$JOBS"

# 3. Package the NRO (metadata only; supply your own 256x256 JPEG icon if you want one)
mkdir -p "$ROOT/out"
"$TOOLS/nacptool" --create "Spider-Man: Shattered Dimensions" "Project Spider (Switch 2 port)" "0.1.0-wip" \
  "$ROOT/out/spidermansd.nacp"
ICON_ARGS=()
if [ -n "${NRO_ICON:-}" ]; then ICON_ARGS=(--icon="$NRO_ICON"); fi
"$TOOLS/elf2nro" "$ROOT/build-switch2/spidermansd.elf" "$ROOT/out/spidermansd.nro" \
  --nacp="$ROOT/out/spidermansd.nacp" "${ICON_ARGS[@]}"
sha256sum "$ROOT/out/spidermansd.nro"
echo "Copy out/spidermansd.nro and your own game data to sdmc:/switch/spidermansd/ on the SD card."
