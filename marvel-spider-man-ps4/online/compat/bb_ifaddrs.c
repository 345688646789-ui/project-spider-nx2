// SPDX-License-Identifier: GPL-2.0-or-later
// bbport (Switch): getifaddrs/freeifaddrs over the network service (nifm); see ifaddrs.h.
#include "ifaddrs.h"

#include <errno.h>
#include <net/if.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

// One allocation holds the whole list, so freeifaddrs frees one block.
typedef struct {
    struct ifaddrs entry[2];
    struct sockaddr_in addr[2], mask[2], broadcast[2];
    char name[2][8];
} IfaddrsBlock;

static void set_in(struct sockaddr_in* out, uint32_t network_order) {
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_addr.s_addr = network_order;
}

int getifaddrs(struct ifaddrs** list) {
    if (!list) {
        errno = EINVAL;
        return -1;
    }
    IfaddrsBlock* b = calloc(1, sizeof(*b));
    if (!b) {
        errno = ENOMEM;
        return -1;
    }
    // Loopback, always there.
    strcpy(b->name[0], "lo0");
    set_in(&b->addr[0], htonl(INADDR_LOOPBACK));
    set_in(&b->mask[0], htonl(0xff000000u));
    b->entry[0].ifa_name = b->name[0];
    b->entry[0].ifa_flags = IFF_UP | IFF_RUNNING | IFF_LOOPBACK;
    b->entry[0].ifa_addr = (struct sockaddr*)&b->addr[0];
    b->entry[0].ifa_netmask = (struct sockaddr*)&b->mask[0];

    // The network the console is on, if any. nifm counts its users, so this is safe beside
    // the socket layer's own use of it.
    u32 addr = 0, mask = 0, gateway = 0, dns1 = 0, dns2 = 0;
    bool have = false;
    if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
        have = R_SUCCEEDED(nifmGetCurrentIpConfigInfo(&addr, &mask, &gateway, &dns1, &dns2)) && addr;
        nifmExit();
    }
    if (have) {
        strcpy(b->name[1], "wlan0");
        set_in(&b->addr[1], addr); // nifm reports these in network byte order
        set_in(&b->mask[1], mask);
        set_in(&b->broadcast[1], addr | ~mask);
        b->entry[1].ifa_name = b->name[1];
        b->entry[1].ifa_flags = IFF_UP | IFF_RUNNING | IFF_BROADCAST | IFF_MULTICAST;
        b->entry[1].ifa_addr = (struct sockaddr*)&b->addr[1];
        b->entry[1].ifa_netmask = (struct sockaddr*)&b->mask[1];
        b->entry[1].ifa_broadaddr = (struct sockaddr*)&b->broadcast[1];
        b->entry[0].ifa_next = &b->entry[1];
    }
    *list = &b->entry[0];
    return 0;
}

void freeifaddrs(struct ifaddrs* list) {
    // entry[0] is the start of the block.
    free(list);
}
