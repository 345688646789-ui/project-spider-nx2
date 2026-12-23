#!/bin/bash
# Builds build/bloodborne-ounce.nro: the renderer, the online module, the CPU library, then the app.
#   DEVKITPRO=/opt/devkitpro BB_RECOMP_LIB_FILE=/path/to/libbbrecomp.a bash build.sh
# BB_RECOMP_LIB_FILE: the recompiled game library (recomp/README.md); BB_RECOMP=0 builds without one.
# BB_LABEL: the version the homebrew menu shows. BB_ICON: the menu icon, a 256x256 JPEG.
set -euo pipefail
root=$(cd "$(dirname "$0")" && pwd)
: "${DEVKITPRO:?Set DEVKITPRO to an ounce-devkit installation}"
export DEVKITPRO
export PATH="$DEVKITPRO/devkitA64/bin:$DEVKITPRO/tools/bin:$PATH"
cmake_bin=${CMAKE_BIN:-cmake}
build=$root/build
jobs=${JOBS:-6}

if [[ ${BB_RECOMP:-1} == 0 ]]; then
    recomp_lib=OFF
else
    recomp_lib=${BB_RECOMP_LIB_FILE:-}
    if [[ -z $recomp_lib || ! -f $recomp_lib ]]; then
        echo "build.sh: set BB_RECOMP_LIB_FILE to the recompiled game library (or BB_RECOMP=0)" >&2
        exit 1
    fi
fi

python3 -I "$root/renderer/build-renderer.py"
python3 -I "$root/online/build-online.py"

toolchain="$DEVKITPRO/libounce/cmake/Switch2.cmake"
zydis="$root/third_party/zydis"
prefix="$build/zydis"
common=(-G "Unix Makefiles" "-DCMAKE_TOOLCHAIN_FILE=$toolchain" -DCMAKE_BUILD_TYPE=Release)
static_lib=("${common[@]}" -DBUILD_SHARED_LIBS=OFF "-DCMAKE_INSTALL_PREFIX=$prefix" -DZYAN_NO_LIBC=ON)
"$cmake_bin" -S "$zydis/dependencies/zycore" -B "$build/zycore-build" "${static_lib[@]}"
"$cmake_bin" --build "$build/zycore-build" --parallel "$jobs"
"$cmake_bin" --install "$build/zycore-build"
"$cmake_bin" -S "$zydis" -B "$build/zydis-build" "${static_lib[@]}" \
    -DZYAN_SYSTEM_ZYCORE=ON -DZYDIS_BUILD_TOOLS=OFF -DZYDIS_BUILD_EXAMPLES=OFF \
    -DZYDIS_BUILD_DOXYGEN=OFF "-DCMAKE_PREFIX_PATH=$prefix" \
    "-DCMAKE_C_FLAGS=-I$prefix/include -mcpu=cortex-a78c+crypto -mtp=soft -ftls-model=local-exec -fPIE -D__SWITCH__ -D__SWITCH2__"
"$cmake_bin" --build "$build/zydis-build" --parallel "$jobs"
"$cmake_bin" --install "$build/zydis-build"
make -j"$jobs" -C "$root/runner/cpu" "BUILD=$build/cpu" "ZYDIS_PREFIX=$prefix"

"$cmake_bin" -S "$root/runner/bootrun" -B "$build/runner" "${common[@]}" "-DBB_TOP=$root" \
    "-DBB_ZYDIS=$prefix" "-DBB_CPU_LIB=$build/cpu/libbbcpu-switch2.a" \
    "-DBB_RENDERER_LIB=$build/renderer/libbbgpu-switch.a" "-DBB_ONLINE_LIB=$build/online/libbbnet-switch.a" \
    "-DBB_RECOMP_SWITCH_LIB=$recomp_lib" "-DBB_MENU_LABEL=${BB_LABEL:-}" "-DBB_NRO_ICON=${BB_ICON:-}"
# CMake does not track the game library (in a link group), the label or the icon, so always relink.
rm -f "$build/runner/bloodborne-ounce.elf" "$build/runner/bloodborne-ounce.nro" "$build/runner/bloodborne-ounce.nacp"
"$cmake_bin" --build "$build/runner" --parallel "$jobs" --target bloodborne-ounce_nro
python3 -I "$root/runner/check-nro.py" "$build/runner/bloodborne-ounce.nro" \
    "$build/runner/bloodborne-ounce.elf" "$root/runner/runtime/patches/Bloodborne.xml"
cp "$build/runner/bloodborne-ounce.nro" "$build/bloodborne-ounce.nro"
echo "$build/bloodborne-ounce.nro"
