// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: Unix-domain socket address type (header-only users; no AF_UNIX on Switch).
#pragma once
#include <sys/socket.h>
#ifndef AF_UNIX
#define AF_UNIX 1
#endif
struct sockaddr_un {
    sa_family_t sun_family;
    char sun_path[108];
};
