// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: newlib pthreads plus the *_np naming calls (libnx threads carry no names).
#pragma once
#include_next <pthread.h>
#include <string.h>
#ifdef __cplusplus
extern "C" {
#endif
static inline int pthread_setname_np(pthread_t thread, const char *name) { (void)thread; (void)name; return 0; }
static inline int pthread_getname_np(pthread_t thread, char *name, size_t len) {
    (void)thread;
    if (name && len) name[0] = 0;
    return 0;
}
#ifdef __cplusplus
}
#endif
