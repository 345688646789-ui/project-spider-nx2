// SPDX-License-Identifier: GPL-2.0-or-later
// The launcher's Online page (bb_launcher_online.c), on the title screen after
// Settings: Online play (config.ini online), the account (online_name; never its token) and Link
// account or Unlink account. Linking asks The Hunter's Dream for a code, shows it, and asks again
// on a thread of its own until the code is entered on thehuntersdream.com/link; the account's name
// and token then go into config.ini. Plain C and pthreads; the network calls come from the caller
// (on Switch, runner/online/bb_switch_online.c and the online module's thd_link.cpp).
#pragma once

#include "bb_launcher.h"
#include "../../online/bbnet20/thd/thd_link.h"

#include <stddef.h>

typedef struct {
    // The network up for one link or sign-out, on the page's thread (on Switch: the sockets, and
    // csrng for TLS's random numbers); 0, or -1 with `error` filled. close takes it down again.
    int (*open)(char *error, size_t error_size);
    void (*close)(void);
    // thd_link.h's calls.
    int (*start)(const char *client, const char *device_name, BbNetLink *out);
    int (*poll)(const char *client, const char *device_code, BbNetLink *out);
    int (*logout)(const char *client, const char *token, BbNetLink *out);
    const char *client; // the User-Agent: "bloodborne-ounce/<version>"
} BbOnlineLink;

// Adds the page. `link` NULL: no linking here (in game: the page says to link from the launcher).
// `report` writes the log (never the token or the device code). One page at a time.
void bb_launcher_online_add(BbLauncher *menu, const char *config_path, const BbOnlineLink *link, int ingame,
                            void (*report)(const char *format, ...));
// The menu's loop, each time round: the link's progress onto the screen, and an approved account
// into config.ini (on the menu's thread, as its other saves).
void bb_launcher_online_tick(BbLauncher *menu);
// Before the menu ends (Start, Quit, or closed from the HOME menu): the page's thread stops and is
// joined (every thread must have ended when the port relaunches itself), and an account approved
// meanwhile is still saved.
void bb_launcher_online_end(void);
