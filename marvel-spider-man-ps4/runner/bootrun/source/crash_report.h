// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
void bb_crash_prepare(void);
void bb_crash_bind(uintptr_t target, const char *name);
void bb_crash_guest(uintptr_t image);
// Ends the sampler and the recompiler's report thread before a relaunch.
void bb_crash_stop_threads(void);
// Logs where every game thread is.
void bb_crash_report_where(void);
// Called by the renderer at every flip; frames of 50 ms or more get a "Hitch:" line.
void bb_hitch_flip(double frame_ms, const char *gpu_text);
// v6: the SD log descriptor (sm_ps4_log.txt), so the native fault handler can append its record
// there with plain write()/fsync() as well as to sm_ps4-fault-NNN.txt.
void bb_crash_set_log_fd(int fd);
