#!/bin/bash
# Builds and runs the runner's host tests (macOS or Linux) in build/tests.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/../build/tests}
mkdir -p "$out"
out=$(cd "$out" && pwd)
cc=${CC:-cc}
if [[ $(uname) == Darwin ]]; then undefined=-Wl,-undefined,dynamic_lookup; else undefined=-Wl,--unresolved-symbols=ignore-all; fi
stubs=$here/test_stubs.c
leave=$here/sync/tests/test_leave_stub.c
failed=0

run() {
    local name=$1 dir=$2; shift 2
    if ! (cd "$here/$dir" && "$cc" -o "$out/$name" "$@" > "$out/$name.build.log" 2>&1); then
        echo "FAIL build $name (see $out/$name.build.log)"; failed=$((failed + 1)); return
    fi
    if (cd "$out" && "./$name" > "$name.log" 2>&1); then echo "ok   $name"
    else echo "FAIL $name (see $out/$name.log)"; failed=$((failed + 1)); fi
}

run test_patch_apply boot -O2 -I. -I../runtime/src tests/test_patch_apply.c patch_apply.c
run test_relocate boot -O2 -I. -I../runtime/src tests/test_relocate.c relocate.c
run test_posix_stat file -O2 -pthread tests/test_posix_stat.c bb_switch_file.c "$stubs"
run test_save_repair file -O2 tests/test_save_repair.c
for t in ajm hle http_epoll http_templates np_content np_offline offline_net playgo system_ui trophy web_contexts; do
    run "test_$t" hle -O2 -pthread -I../bbcpu/src -I../thread "tests/test_$t.c" bb_switch_hle.c bb_switch_hle_rtc.c \
        "$leave" "$stubs" -lm
done
run test_gpu_hooks ps4mem -O2 -pthread tests/test_gpu_hooks.c bb_switch_ps4mem.c
run test_query_protection ps4mem -O2 -pthread tests/test_query_protection.c bb_switch_ps4mem.c
run test_window_placement ps4mem -O1 -pthread -I. -I.. tests/test_window_placement.c bb_switch_ps4mem.c
for t in cond fast tables; do
    run "test_sync_$t" sync -O2 -pthread -I. -I../thread "tests/test_sync_$t.c" bb_switch_sync.c "$leave"
done
run test_sync_futex sync -O2 -pthread -I. -I../thread -I../kernel-sync -include tests/mac_rwlock_shim.h \
    tests/test_sync_futex.c bb_switch_sync.c ../kernel-sync/bb_switch_rwlock.c "$leave"
run test_sync_mutex_sema sync -O2 -pthread -I. -I../thread -I../kernel-sync -include tests/mac_condattr_shim.h \
    tests/test_sync_mutex_sema.c bb_switch_sync.c ../kernel-sync/bb_switch_sema.c "$leave"
run test_sema_futex sync -O2 -pthread -I. -I../thread -I../kernel-sync -include tests/mac_condattr_shim.h \
    tests/test_sema_futex.c ../kernel-sync/bb_switch_sema.c "$leave"
run test_signal_mask thread -O2 -pthread tests/test_signal_mask.c bb_switch_thread.c $undefined

echo "$failed failed"
[[ $failed == 0 ]]
