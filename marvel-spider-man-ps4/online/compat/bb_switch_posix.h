// SPDX-License-Identifier: GPL-2.0-or-later
// bbport (Switch): POSIX calls the online module's libraries expect and libnx's C library lacks.
// Included ahead of every online-module source (-include); bb_switch_posix.c has the code.
#pragma once

#include <sys/socket.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

// UTC broken-down time to seconds since 1970 (the inverse of gmtime).
time_t timegm(struct tm* tm);
// accept() with SOCK_NONBLOCK applied to the new socket; SOCK_CLOEXEC means nothing here (no exec).
int accept4(int fd, struct sockaddr* addr, socklen_t* len, int flags);

#ifdef __cplusplus
}
#endif
