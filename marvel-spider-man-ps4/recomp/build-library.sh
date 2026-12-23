#!/usr/bin/env bash
# Makes the recompiled game library from your own copy of Bloodborne 1.09, as the builder kit does:
#   DEVKITPRO=/opt/devkitpro bash recomp/build-library.sh EBOOT [OUTPUT.a]
# EBOOT is the game's eboot.bin. The default output is build/recomp/libbbrecomp.a; build.sh takes it
# as BB_RECOMP_LIB_FILE. Everything under build/recomp is made from the game: keep it to yourself.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(dirname "$here")
[[ $# -ge 1 && $# -le 2 ]] || { sed -n '3,5p' "$0" | sed 's/^# \{0,1\}//'; exit 1; }
EBOOT=$1
: "${DEVKITPRO:?Set DEVKITPRO to an ounce-devkit installation}"
W=$root/build/recomp
LIB=${2:-$W/libbbrecomp.a}
T=$here/bloodborne-recomp/tools/recomp
L=$here/lists
ANNOTATIONS=$here/bloodborne-recomp/annotations/functions.tsv
Z=$root/third_party/zydis
BBCPU=$root/runner/bbcpu/src
CC=${CC:-cc}
GCC=$DEVKITPRO/devkitA64/bin/aarch64-none-elf-gcc
AR=$DEVKITPRO/devkitA64/bin/aarch64-none-elf-ar
JOBS=${JOBS:-8}
syslibs=()
[[ $(uname -s) == Darwin ]] || syslibs=(-lm -lpthread)
mkdir -p "$W/host/zydis" "$W/host/bbcpu" "$W/game" "$W/gen" "$W/obj"

echo "The recompiler"
inc=(-I"$Z/include" -I"$Z/dependencies/zycore/include" -I"$Z/src" -I"$BBCPU" -DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD)
H=$W/host
rm -f "$H"/zydis/*.o "$H"/bbcpu/*.o
for f in "$Z"/src/*.c; do
    "$CC" -O2 -w -std=gnu11 "${inc[@]}" -c "$f" -o "$H/zydis/zydis-$(basename "${f%.c}").o"
done
for f in "$Z"/dependencies/zycore/src/*.c "$Z"/dependencies/zycore/src/API/*.c; do
    "$CC" -O2 -w -std=gnu11 "${inc[@]}" -c "$f" -o "$H/zydis/zycore-$(basename "${f%.c}").o"
done
rm -f "$H/libzydis.a" "$H/libbbcpu.a"
ar rcs "$H/libzydis.a" "$H"/zydis/*.o
for f in "$BBCPU"/cpu/*.c "$BBCPU"/cpu/hostcall.S; do
    [[ $(basename "$f") != store_stubs.c ]] || continue
    "$CC" -O2 -w -std=gnu11 "${inc[@]}" -c "$f" -o "$H/bbcpu/$(basename "$f").o"
done
ar rcs "$H/libbbcpu.a" "$H"/bbcpu/*.o
printf 'void bbcpu_fatal_leave(void) {}\n' > "$H/stubs.c"
"$CC" -O1 -w -std=gnu11 "${inc[@]}" "$T/bbrecomp.c" "$H/stubs.c" "$H/libbbcpu.a" "$H/libzydis.a" \
    ${syslibs[@]+"${syslibs[@]}"} -o "$H/bbrecomp"
"$CC" -O2 -w "${inc[@]}" "$T/scan.c" "$H/libzydis.a" ${syslibs[@]+"${syslibs[@]}"} -o "$H/scan"

echo "The game's code and its functions"
G=$W/game
python3 -I "$T/ps4elf.py" "$EBOOT" "$G/eboot.elf"
python3 -I "$T/pointers.py" "$EBOOT" "$G/pointers.txt"
"$H/scan" "$G/eboot.elf" "$G" "$G/pointers.txt" > "$G/scan.log"
python3 -I "$T/imports.py" "$EBOOT" "$G" > "$G/imports.log"

echo "The functions as C"
GEN=$W/gen
rm -f "$GEN"/recomp*.c
BB_JIT=0 BB_RECOMP_ANNOTATIONS="$ANNOTATIONS" BB_RECOMP_SITES="$L/frame-sites.txt" \
    "$H/bbrecomp" "$G/eboot.elf" "$G/functions.tsv" "$GEN/recomp.c" "@$L/functions.txt" > "$W/bbrecomp.log"
P=$here/passes
python3 -I "$P/vector-types.py" "$GEN"
python3 -I "$P/vector-halves.py" "$GEN"
python3 -I "$P/vector-pack.py" "$GEN"
python3 -I "$P/stack-frames.py" "$GEN"
python3 -I "$P/inline-stores.py" "$GEN" "$L/hot-stores.txt"
python3 -I "$P/indirect-calls.py" "$GEN"
python3 -I "$P/import-calls.py" "$GEN"
python3 -I "$P/relax-loads.py" --all "$GEN" "$L/hot-loads.txt" "$ANNOTATIONS"
python3 -I "$P/job-wait.py" "$GEN"
python3 -I "$P/abi-scratch.py" "$GEN"

echo "The C compiled for the Switch 2"
OBJ=$W/obj
rm -f "$OBJ"/*.o
FLAGS="-mcpu=cortex-a78c+crypto -mtp=soft -fPIE -O2 -g0 -std=gnu11 -ffp-contract=off -fno-strict-aliasing
 -fvisibility=hidden -w -D__SWITCH__ -D__SWITCH2__ -DZYAN_NO_LIBC=1 -DBB_RECOMP_INLINE_FLAGS -DBB_RECOMP_INLINE_LOADS
 -DBB_RECOMP_STORE_STUBS -DBB_RECOMP_VECTOR_TYPES -DBB_RECOMP_STACK_FAST -DBB_RECOMP_VECTOR_RELAXED
 -DBB_RECOMP_VECTOR_HALVES -DBB_RECOMP_HIDDEN -DZYDIS_STATIC_BUILD -I$Z/include -I$Z/dependencies/zycore/include -I$BBCPU"
compile_one() {
    local obj=$OBJ/$(basename "${1%.c}").o
    # shellcheck disable=SC2086
    "$GCC" $FLAGS -c "$1" -o "$obj" || { echo "failed: $1"; return 1; }
}
export -f compile_one
export GCC FLAGS OBJ
ls "$GEN"/recomp*.c | xargs -P "$JOBS" -I{} bash -c 'compile_one "$1"' _ {}
rm -f "$LIB"
(cd "$OBJ" && "$AR" rcs "$LIB" recomp*.o)
echo "$LIB"
