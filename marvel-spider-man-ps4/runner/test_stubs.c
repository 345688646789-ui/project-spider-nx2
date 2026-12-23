// SPDX-License-Identifier: GPL-2.0-or-later
// The bbcpu calls the host tests link against.
#include <stdint.h>

void bbcpu_mark_fast_host_kind(const void *fn, int kind) { (void)fn; (void)kind; }
uint64_t bbcpu_tsc(void) { return 0; }
const char *bbcpu_get_thread_label(void) { return "test"; }
