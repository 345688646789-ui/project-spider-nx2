#!/usr/bin/env bash
# Fuzzes the recompiler's C against the interpreter, one instruction at a time, over every distinct
# encoding in the game's code (at most 30 per mnemonic). Run recomp/build-library.sh first: this uses
# its host Zydis and build/recomp/game/eboot.elf.
#   bash recomp/tests/fuzz.sh [trials] [max reports]
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
H=$root/build/recomp/host
ELF=$root/build/recomp/game/eboot.elf
[[ -f $H/libzydis.a && -f $ELF ]] || { echo "run recomp/build-library.sh first" >&2; exit 1; }
O=$root/build/fuzz
mkdir -p "$O"
B=$root/runner/bbcpu/src
Z=$root/third_party/zydis
inc=(-I"$Z/include" -I"$Z/dependencies/zycore/include" -I"$B" -DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD)
case $(uname -s) in
Darwin) shared=(-dynamiclib -Wl,-undefined,dynamic_lookup); lib=dylib; syslibs=() ;;
*) shared=(-shared -fPIC); lib=so; syslibs=(-lm -lpthread) ;;
esac
CPU=("$B"/cpu/cpu.c "$B"/cpu/decode.c "$B"/cpu/interp.c "$B"/cpu/interp_vec.c "$B"/cpu/interp_x87.c
     "$B"/cpu/jit_arm64.c "$B"/cpu/record.c "$B"/cpu/native.c "$B"/cpu/recomp.c "$B"/cpu/hostcall.S
     "$here/fuzz_stub.c")
cc -O2 -std=gnu11 "${inc[@]}" "$here/encodings.c" "$H/libzydis.a" -o "$O/encodings"
"$O/encodings" "$ELF" all 30 > "$O/encodings.txt"
cc -O1 -g -std=gnu11 "${inc[@]}" "$root/recomp/bloodborne-recomp/tools/recomp/bbrecomp.c" "${CPU[@]}" \
    "$H/libzydis.a" ${syslibs[@]+"${syslibs[@]}"} -o "$O/bbrecomp"
BB_JIT=0 "$O/bbrecomp" --snippets "$O/encodings.txt" "$O/snippets.c"
cc -O1 -std=gnu11 -w -ffp-contract=off -fno-strict-aliasing "${shared[@]}" "${inc[@]}" "$O/snippets.c" \
    -o "$O/libsnippets.$lib"
cc -O2 -g -std=gnu11 "${inc[@]}" "$here/fuzz_recomp.c" "${CPU[@]}" "$H/libzydis.a" \
    ${syslibs[@]+"${syslibs[@]}"} -o "$O/fuzz_recomp"
BB_JIT=0 "$O/fuzz_recomp" "$O/encodings.txt" "$O/libsnippets.$lib" "$@"
