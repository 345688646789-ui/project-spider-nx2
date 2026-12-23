// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: linking this console to a The Hunter's Dream account with a code (thd_link.cpp),
// for the launcher's Online page (runner/launcher/bb_launcher_online.c). Plain C, so the runner
// includes it as it is. Each call is one HTTPS POST to the account service (BB_THD_AUTH, by default
// https://thehuntersdream.com), made on the caller's thread, which needs the network up (sockets,
// and csrng for TLS's randomness). Nothing here writes to the log or stdout.
//
// The flow (RFC 8628 style): bbnet_link_start gets a code to show and a secret device code;
// bbnet_link_poll is then asked every `interval` seconds until the player has entered the code on
// thehuntersdream.com/link (approved: the account's name and token), turned it down, or it expired.
// bbnet_link_logout ends a token (unlinking).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

enum {
    BBNET_LINK_OK = 0,      // start: a code; logout: done
    BBNET_LINK_PENDING,     // poll: the code is not entered yet
    BBNET_LINK_SLOW_DOWN,   // poll: asked too often; 5 s more between polls from now on
    BBNET_LINK_APPROVED,    // poll: `token` and `online_id` are filled
    BBNET_LINK_DENIED,      // poll: turned down on the site
    BBNET_LINK_EXPIRED,     // poll: the code ran out
    BBNET_LINK_FAILED,      // the server answered with an error (ResKind not 0): `message`
    BBNET_LINK_BUSY,        // HTTP 429, too many requests: `message`
    BBNET_LINK_UNREACHABLE, // no answer, or not the account service: `message` says what
};

typedef struct {
    int result;      // BBNET_LINK_*
    int http_status; // 0: no answer
    // The server's Message, or what went wrong. Never a secret.
    char message[192];
    // bbnet_link_start. The device code is a secret: kept in memory only, never logged or shown.
    char device_code[512];
    char user_code[32];         // "ABCD-EFGH": shown to the player (and fine in the log)
    char verification_uri[192]; // where to enter it
    int interval;               // seconds between polls (5 when the server gives none)
    int expires_in;             // seconds the code works (600 when the server gives none)
    // bbnet_link_poll, approved. The token is a secret: it goes to config.ini only.
    char token[2048];
    char online_id[64];
} BbNetLink;

// User-Agent `client` ("bloodborne-ounce/<version>"). Each returns out->result.
int bbnet_link_start(const char *client, const char *device_name, BbNetLink *out);
int bbnet_link_poll(const char *client, const char *device_code, BbNetLink *out);
int bbnet_link_logout(const char *client, const char *token, BbNetLink *out);

#ifdef __cplusplus
}
#endif
