#!/usr/bin/env bash
# Reproducible Stage 1 build script for Marvel's Spider-Man (PS4, CUSA11995 v1.19) on Switch 2.
# Port made by CATLANTERN with Grok Bot
set -euo pipefail

ROOT=$(cd "$(dirname "$0")" && pwd)
export DEVKITPRO=${DEVKITPRO:-/opt/devkitpro}
export PATH="$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH"
BUILD="${BUILD:-$ROOT/build}"
RECOMP_LIB="${RECOMP_LIB:-$BUILD/sm_recomp/libsmrecomp.a}"
OUT="${OUT:-$BUILD/sm_ps4_stage1_v31.nro}"
TOOLCHAIN="$DEVKITPRO/libounce/cmake/Switch2.cmake"

if [[ ! -f "$RECOMP_LIB" ]]; then
    echo "Missing $RECOMP_LIB — generate libsmrecomp.a from your own legal eboot.bin dump first." >&2
    exit 1
fi

cmake -S "$ROOT/runner/bootrun" -B "$BUILD/runner" -G "Unix Makefiles" \
    "-DCMAKE_TOOLCHAIN_FILE=$TOOLCHAIN" -DCMAKE_BUILD_TYPE=Release \
    "-DBB_TOP=$ROOT" "-DBB_ZYDIS=$BUILD/zydis" \
    "-DBB_CPU_LIB=$BUILD/cpu/libbbcpu-switch2.a" \
    "-DBB_RENDERER_LIB=$BUILD/renderer/libbbgpu-switch.a" \
    "-DBB_ONLINE_LIB=$BUILD/online/libbbnet-switch.a" \
    "-DBB_RECOMP_SWITCH_LIB=$RECOMP_LIB" "-DBB_MENU_LABEL=0.1.0-s1-v31"

rm -f "$BUILD/runner/bloodborne-ounce.elf" "$BUILD/runner/bloodborne-ounce.nro" "$BUILD/runner/bloodborne-ounce.nacp"
cmake --build "$BUILD/runner" --parallel "${JOBS:-4}" --target bloodborne-ounce_nro
python3 -I "$ROOT/runner/check-nro.py" "$BUILD/runner/bloodborne-ounce.nro" "$BUILD/runner/bloodborne-ounce.elf"
mkdir -p "$(dirname "$OUT")"
cp "$BUILD/runner/bloodborne-ounce.nro" "$OUT"
echo "Built: $OUT"
