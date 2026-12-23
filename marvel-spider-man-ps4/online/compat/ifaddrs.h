// SPDX-License-Identifier: GPL-2.0-or-later
// bbport (Switch): <ifaddrs.h>, which libnx does not have. cpp-httplib includes it on every
// system but Windows, and the online module asks it for this console's address. getifaddrs
// lists two interfaces: "lo0" (127.0.0.1) and, when the console is on a network, "wlan0" with
// the address, netmask and broadcast address the network service (nifm) reports.
#pragma once

#include <sys/socket.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ifaddrs {
    struct ifaddrs* ifa_next;
    char* ifa_name;
    unsigned int ifa_flags;
    struct sockaddr* ifa_addr;
    struct sockaddr* ifa_netmask;
    union {
        struct sockaddr* ifu_broadaddr;
        struct sockaddr* ifu_dstaddr;
    } ifa_ifu;
    void* ifa_data;
};
#define ifa_broadaddr ifa_ifu.ifu_broadaddr
#define ifa_dstaddr ifa_ifu.ifu_dstaddr

int getifaddrs(struct ifaddrs** list);
void freeifaddrs(struct ifaddrs* list);

#ifdef __cplusplus
}
#endif
