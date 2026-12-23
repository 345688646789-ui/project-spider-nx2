// SPDX-License-Identifier: GPL-2.0-or-later
// The launcher's Online page (bb_launcher_online.h). Three rows: Online play (config.ini online),
// Account (online_name, or "Not linked"; the token is never read into the menu, shown or logged)
// and Link account or Unlink account.
//
// Link account: the page's own thread asks The Hunter's Dream for a code (thd_link.h start), which
// a notice shows large with where to enter it, then asks again every `interval` seconds (poll; 5 s
// more after slow_down) until the code is entered (approved), turned down, or expired, or until
// the player cancels or starts the game. The menu's thread (bb_launcher_online_tick) shows each
// step and writes the approved account into config.ini, as all of the launcher's saves are made
// on that thread. Unlink account clears online_name and online_token in config.ini, then signs the
// token out (logout) on the page's thread, best effort. The thread is joined before the menu ends
// (bb_launcher_online_end): the port relaunches itself to return from the game, and a thread left
// running breaks that relaunch.
#include "bb_launcher_online.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define DEVICE_NAME "bloodborne-ounce on Switch 2"
#define LINK_PAGE "thehuntersdream.com/link"

enum { IDLE, ASKING, WAITING, APPROVED, EXPIRED, DENIED, FAILED, BUSY, UNREACHABLE };
enum { JOB_NONE, JOB_LINK, JOB_LOGOUT };
enum { TOKEN_SIZE = 2048, THREAD_STACK = 512 * 1024 };

// The page (one at a time: the launcher's, or later an in-game menu's). Its rows and notices point
// into these buffers.
static BbLauncher *g_menu;
static char g_path[512];
static BbOnlineLink g_link;
static int g_has_link, g_ingame;
static void (*g_report)(const char *format, ...);
static char g_name[64]; // the linked account's name; "" for none
static char account_shown[64], account_help[200], online_note[160], action_label[32], action_help[200];
static char notice_code[32], notice_text[256], notice_detail[320];

// Shared with the page's thread, under g_lock.
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_worker_done; // the thread has ended: join it
static int g_cancel;
static int g_job;         // what the thread does
static int g_phase;       // the link's progress
static unsigned g_serial; // changes with g_phase and what goes with it
static char g_message[192], g_user_code[32], g_uri[192], g_online_id[64];
static int g_expires_in;
static char g_token[TOKEN_SIZE]; // an approved token, or the one to sign out; wiped once used

// The menu's thread only.
static pthread_t g_thread;
static int g_thread_live; // started, not yet joined
static int g_pending;     // a job to start once the last thread has been joined
static unsigned g_seen;   // the serial last shown
static int g_notice;      // the link's notice shows

static void say(const char *format, ...)
{
    if (!g_report) return;
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    g_report("%s", line);
}

// ---- the page's thread -------------------------------------------------------------------------

// The link's next phase, unless it was cancelled meanwhile.
static void publish(int phase, const char *message)
{
    pthread_mutex_lock(&g_lock);
    if (!g_cancel) {
        g_phase = phase;
        snprintf(g_message, sizeof(g_message), "%s", message ? message : "");
        ++g_serial;
    }
    pthread_mutex_unlock(&g_lock);
}

static int cancelled(void)
{
    pthread_mutex_lock(&g_lock);
    const int c = g_cancel;
    pthread_mutex_unlock(&g_lock);
    return c;
}

// `seconds`, a tenth at a time; 1 when cancelled meanwhile.
static int wait_seconds(int seconds)
{
    for (int i = 0; i < seconds * 10; ++i) {
        if (cancelled()) return 1;
        const struct timespec tenth = {0, 100000000};
        nanosleep(&tenth, NULL);
    }
    return cancelled();
}

static double now_seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int phase_of(int result)
{
    switch (result) {
    case BBNET_LINK_DENIED: return DENIED;
    case BBNET_LINK_EXPIRED: return EXPIRED;
    case BBNET_LINK_BUSY: return BUSY;
    case BBNET_LINK_UNREACHABLE: return UNREACHABLE;
    default: return FAILED;
    }
}

static void link_job(BbNetLink *link)
{
    say("Online: asking The Hunter's Dream for a link code\n");
    g_link.start(g_link.client, DEVICE_NAME, link);
    if (link->result != BBNET_LINK_OK) {
        say("Online: no link code (%s)\n", link->message);
        publish(phase_of(link->result), link->message);
        return;
    }
    // The device code is a secret: kept here, never logged or shown.
    char device[sizeof(link->device_code)];
    memcpy(device, link->device_code, sizeof(device));
    int interval = link->interval > 0 ? link->interval : 5;
    const int expires = link->expires_in > 0 ? link->expires_in : 600;
    pthread_mutex_lock(&g_lock);
    if (!g_cancel) {
        snprintf(g_user_code, sizeof(g_user_code), "%s", link->user_code);
        snprintf(g_uri, sizeof(g_uri), "%s", link->verification_uri);
        g_expires_in = expires;
        g_message[0] = 0;
        g_phase = WAITING;
        ++g_serial;
    }
    pthread_mutex_unlock(&g_lock);
    say("Online: link code %s (works for %d s; asked again every %d s)\n", link->user_code, expires, interval);
    const double deadline = now_seconds() + expires;
    int misses = 0;
    while (!wait_seconds(interval)) {
        if (now_seconds() >= deadline) {
            say("Online: the link code expired\n");
            publish(EXPIRED, "");
            break;
        }
        const int result = g_link.poll(g_link.client, device, link);
        if (result == BBNET_LINK_PENDING) {
            misses = 0;
            continue;
        }
        if (result == BBNET_LINK_SLOW_DOWN || result == BBNET_LINK_BUSY) { // asked too often
            interval += 5;
            misses = 0;
            say("Online: link: the server asked for fewer polls (every %d s now)\n", interval);
            continue;
        }
        if (result == BBNET_LINK_UNREACHABLE && ++misses < 3) continue; // a moment without the network
        if (result == BBNET_LINK_APPROVED) {
            pthread_mutex_lock(&g_lock);
            const int kept = !g_cancel;
            if (kept) {
                memcpy(g_token, link->token, TOKEN_SIZE);
                g_token[TOKEN_SIZE - 1] = 0;
                snprintf(g_online_id, sizeof(g_online_id), "%s", link->online_id);
                g_phase = APPROVED;
                ++g_serial;
            }
            pthread_mutex_unlock(&g_lock);
            say("Online: link approved for %s%s\n", link->online_id, kept ? "" : " after it was cancelled: not kept");
            break;
        }
        say("Online: link %s (%s)\n",
            result == BBNET_LINK_DENIED ? "turned down" : result == BBNET_LINK_EXPIRED ? "code expired" : "failed",
            link->message);
        publish(phase_of(result), link->message);
        break;
    }
    memset(device, 0, sizeof(device));
}

static void logout_job(BbNetLink *link)
{
    char token[TOKEN_SIZE];
    pthread_mutex_lock(&g_lock);
    memcpy(token, g_token, sizeof(token));
    memset(g_token, 0, sizeof(g_token));
    pthread_mutex_unlock(&g_lock);
    g_link.logout(g_link.client, token, link);
    memset(token, 0, sizeof(token));
    if (link->result == BBNET_LINK_OK) say("Online: signed out of The Hunter's Dream\n");
    else say("Online: sign-out not confirmed (%s); config.ini has no account either way\n", link->message);
}

static void *worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&g_lock);
    const int job = g_job;
    pthread_mutex_unlock(&g_lock);
    BbNetLink *link = calloc(1, sizeof(*link));
    char error[160] = "";
    if (!link) {
        snprintf(error, sizeof(error), "out of memory");
    } else if (g_link.open && g_link.open(error, sizeof(error))) {
        if (!error[0]) snprintf(error, sizeof(error), "the network did not start");
    } else {
        if (job == JOB_LINK) link_job(link);
        else logout_job(link);
        if (g_link.close) g_link.close();
        error[0] = 0;
    }
    if (error[0]) {
        say("Online: %s %s\n", job == JOB_LINK ? "link:" : "sign-out:", error);
        if (job == JOB_LINK) publish(UNREACHABLE, error);
        pthread_mutex_lock(&g_lock);
        if (job == JOB_LOGOUT) memset(g_token, 0, sizeof(g_token));
        pthread_mutex_unlock(&g_lock);
    }
    if (link) {
        memset(link, 0, sizeof(*link)); // the token and the device code
        free(link);
    }
    pthread_mutex_lock(&g_lock);
    g_worker_done = 1;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

// ---- the menu's thread ---------------------------------------------------------------------------

// Joins the page's thread once it has ended (or waits for it: `wait`).
static void reap(int wait)
{
    if (!g_thread_live) return;
    pthread_mutex_lock(&g_lock);
    const int done = g_worker_done;
    pthread_mutex_unlock(&g_lock);
    if (!done && !wait) return;
    pthread_join(g_thread, NULL);
    g_thread_live = 0;
}

static void start_job(int job)
{
    if (g_thread_live) { // the last one still ends (cancelled): this one once it has
        g_pending = job;
        return;
    }
    pthread_mutex_lock(&g_lock);
    g_job = job;
    g_cancel = 0;
    g_worker_done = 0;
    pthread_mutex_unlock(&g_lock);
    pthread_attr_t attr;
    int started = 0;
    if (!pthread_attr_init(&attr)) {
        pthread_attr_setstacksize(&attr, THREAD_STACK); // TLS handshakes need room
        started = pthread_create(&g_thread, &attr, worker, NULL) == 0;
        pthread_attr_destroy(&attr);
    }
    if (started) {
        g_thread_live = 1;
        return;
    }
    say("Online: no thread for the %s\n", job == JOB_LINK ? "link" : "sign-out");
    pthread_mutex_lock(&g_lock);
    if (job == JOB_LOGOUT) memset(g_token, 0, sizeof(g_token));
    pthread_mutex_unlock(&g_lock);
    if (job == JOB_LINK) publish(UNREACHABLE, "no thread for it");
}

static void update_rows(void)
{
    const int linked = g_name[0] != 0;
    snprintf(account_shown, sizeof(account_shown), "%s", linked ? g_name : "Not linked");
    snprintf(account_help, sizeof(account_help), "%s",
             linked ? "Linked to this console. Its token stays in config.ini and is never shown."
                    : "No account is linked to this console yet: Link account, below, links one.");
    if (linked)
        snprintf(online_note, sizeof(online_note), "On: signs in as %s.", g_name);
    else
        snprintf(online_note, sizeof(online_note), "On: needs a linked account (below).");
    snprintf(action_label, sizeof(action_label), "%s", linked ? "Unlink account" : "Link account");
    snprintf(action_help, sizeof(action_help), "%s",
             linked ? "Removes the account from this console (config.ini) and signs it out of The Hunter's Dream."
                    : "Shows a code to enter at " LINK_PAGE " on a phone or computer, which links your account "
                      "to this console.");
    if (g_menu) bb_launcher_redraw(g_menu);
}

static int link_cancel(void *context, BbLauncher *menu);
static int link_again(void *context, BbLauncher *menu);
static int link_close(void *context, BbLauncher *menu);

// The link's notice for `phase`.
static void show_link_notice(int phase)
{
    if (!g_menu) return;
    char message[192], uri[192];
    int expires;
    pthread_mutex_lock(&g_lock);
    snprintf(message, sizeof(message), "%s", g_message);
    snprintf(uri, sizeof(uri), "%s", g_uri);
    snprintf(notice_code, sizeof(notice_code), "%s", g_user_code);
    expires = g_expires_in;
    pthread_mutex_unlock(&g_lock);
    // Where to enter it: the server's page without its scheme, else the usual one.
    const char *page = uri;
    if (!strncasecmp(page, "https://", 8)) page += 8;
    else if (!strncasecmp(page, "http://", 7)) page += 7;
    size_t length = strlen(page);
    while (length && page[length - 1] == '/') --length;
    char where[192];
    snprintf(where, sizeof(where), "%.*s", (int)length, length ? page : LINK_PAGE);
    if (!length) snprintf(where, sizeof(where), "%s", LINK_PAGE);
    notice_text[0] = notice_detail[0] = 0;
    BbLauncherNotice n = {.heading = "Link account", .text = notice_text, .detail = notice_detail};
    switch (phase) {
    case ASKING:
        snprintf(notice_text, sizeof(notice_text), "Asking The Hunter's Dream for a code.");
        n.back = "Cancel", n.on_back = link_cancel;
        break;
    case WAITING: {
        const int minutes = (expires + 30) / 60 > 0 ? (expires + 30) / 60 : 1;
        n.code = notice_code;
        snprintf(notice_text, sizeof(notice_text), "On a phone or computer, sign in at %s and enter this code.",
                 where);
        snprintf(notice_detail, sizeof(notice_detail),
                 "It works for %d minute%s. This screen moves on by itself once the code is entered.", minutes,
                 minutes == 1 ? "" : "s");
        n.back = "Cancel", n.on_back = link_cancel;
        break;
    }
    case EXPIRED:
        snprintf(notice_text, sizeof(notice_text), "The code expired before it was entered.");
        snprintf(notice_detail, sizeof(notice_detail), "Get a new code to try again.");
        n.accept = "New code", n.on_accept = link_again, n.back = "Back", n.on_back = link_close;
        break;
    case DENIED:
        snprintf(notice_text, sizeof(notice_text), "The link was turned down on thehuntersdream.com.");
        n.accept = "Try again", n.on_accept = link_again, n.back = "Back", n.on_back = link_close;
        break;
    case BUSY:
        snprintf(notice_text, sizeof(notice_text), "The Hunter's Dream is busy.");
        snprintf(notice_detail, sizeof(notice_detail), "Wait a minute, then try again%s%s%s.", message[0] ? " (" : "",
                 message, message[0] ? ")" : "");
        n.accept = "Try again", n.on_accept = link_again, n.back = "Back", n.on_back = link_close;
        break;
    case UNREACHABLE:
        snprintf(notice_text, sizeof(notice_text), "Can't reach thehuntersdream.com.");
        snprintf(notice_detail, sizeof(notice_detail), "Check the console's internet connection, then try again%s%s%s.",
                 message[0] ? " (" : "", message, message[0] ? ")" : "");
        n.accept = "Try again", n.on_accept = link_again, n.back = "Back", n.on_back = link_close;
        break;
    case FAILED:
        snprintf(notice_text, sizeof(notice_text), "Link failed: %s", message[0] ? message : "no reason given");
        n.accept = "Try again", n.on_accept = link_again, n.back = "Back", n.on_back = link_close;
        break;
    default:
        return;
    }
    bb_launcher_notice(g_menu, &n);
}

// A new code (Link account, New code, Try again).
static void request_link(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_thread_live) g_cancel = 1; // the last one is ending: it publishes nothing more
    g_phase = ASKING;
    g_message[0] = g_user_code[0] = 0;
    g_seen = ++g_serial;
    pthread_mutex_unlock(&g_lock);
    g_notice = 1;
    show_link_notice(ASKING);
    start_job(JOB_LINK);
}

static int link_again(void *context, BbLauncher *menu)
{
    (void)context;
    (void)menu;
    request_link();
    return BB_LAUNCHER_RESULT_NONE;
}

static int link_close(void *context, BbLauncher *menu)
{
    (void)context;
    pthread_mutex_lock(&g_lock);
    g_phase = IDLE;
    g_seen = ++g_serial;
    pthread_mutex_unlock(&g_lock);
    g_notice = 0;
    bb_launcher_notice(menu, NULL);
    return BB_LAUNCHER_RESULT_NONE;
}

// The approved account into config.ini (the menu's thread). `show`: then says so on screen.
static void save_approved(int show)
{
    char name[64], token[TOKEN_SIZE];
    pthread_mutex_lock(&g_lock);
    snprintf(name, sizeof(name), "%s", g_online_id);
    memcpy(token, g_token, sizeof(token));
    memset(g_token, 0, sizeof(g_token));
    g_phase = IDLE;
    g_seen = ++g_serial;
    pthread_mutex_unlock(&g_lock);
    char error[256] = "";
    const int failed = bb_launcher_config_write_account(g_path, name, token, error, sizeof(error));
    memset(token, 0, sizeof(token));
    if (failed) {
        say("Online: linked as %s, but config.ini could not be written (%s)\n", name, error);
    } else {
        say("Online: linked as %s (config.ini online_name and online_token)\n", name);
        snprintf(g_name, sizeof(g_name), "%s", name);
        update_rows();
    }
    if (!show || !g_menu) return;
    BbLauncherNotice n = {.heading = failed ? "Link account" : "Account linked", .text = notice_text,
                          .detail = notice_detail, .back = failed ? "Back" : "Done", .on_back = link_close};
    if (failed) {
        snprintf(notice_text, sizeof(notice_text), "Linked, but config.ini could not be written.");
        snprintf(notice_detail, sizeof(notice_detail), "%s", error);
        n.accept = "Try again", n.on_accept = link_again;
    } else {
        snprintf(notice_text, sizeof(notice_text), "Linked as %s.", name);
        snprintf(notice_detail, sizeof(notice_detail),
                 "The game signs in with this account whenever Online play is on.");
    }
    bb_launcher_notice(g_menu, &n);
}

// B while asking or waiting.
static int link_cancel(void *context, BbLauncher *menu)
{
    (void)context;
    pthread_mutex_lock(&g_lock);
    const int approved = g_phase == APPROVED;
    if (!approved) {
        g_cancel = 1;
        g_phase = IDLE;
        g_seen = ++g_serial;
    }
    pthread_mutex_unlock(&g_lock);
    if (approved) { // it came just now
        save_approved(1);
        return BB_LAUNCHER_RESULT_NONE;
    }
    if (g_pending == JOB_LINK) g_pending = JOB_NONE;
    g_notice = 0;
    bb_launcher_notice(menu, NULL);
    say("Online: link cancelled\n");
    return BB_LAUNCHER_RESULT_NONE;
}

static int unlink_now(void *context, BbLauncher *menu)
{
    (void)context;
    char token[TOKEN_SIZE] = "", error[256] = "";
    bb_config_get(g_path, "online_token", token, sizeof(token));
    if (bb_launcher_config_write_account(g_path, "", "", error, sizeof(error))) {
        memset(token, 0, sizeof(token));
        say("Online: not unlinked: config.ini could not be written (%s)\n", error);
        snprintf(notice_text, sizeof(notice_text), "Not unlinked: config.ini could not be written.");
        snprintf(notice_detail, sizeof(notice_detail), "%s", error);
        const BbLauncherNotice n = {.heading = "Unlink account", .text = notice_text, .detail = notice_detail};
        bb_launcher_notice(menu, &n);
        return BB_LAUNCHER_RESULT_NONE;
    }
    say("Online: unlinked %s (config.ini online_name and online_token cleared)\n", g_name);
    g_name[0] = 0;
    update_rows();
    bb_launcher_notice(menu, NULL);
    if (token[0] && g_has_link && g_link.logout) { // best effort: the server forgets the token too
        pthread_mutex_lock(&g_lock);
        memcpy(g_token, token, sizeof(g_token));
        pthread_mutex_unlock(&g_lock);
        start_job(JOB_LOGOUT);
    }
    memset(token, 0, sizeof(token));
    return BB_LAUNCHER_RESULT_NONE;
}

// The action row: Link account or Unlink account.
static int action(void *context, BbLauncher *menu)
{
    (void)context;
    const int linked = g_name[0] != 0;
    if (!g_has_link) { // in game (no sockets there), or a build without the online module
        snprintf(notice_text, sizeof(notice_text), "%s",
                 !g_ingame ? "This build has no online module."
                 : linked  ? "Unlink from the launcher, before the game starts."
                           : "Link from the launcher, before the game starts.");
        snprintf(notice_detail, sizeof(notice_detail), "%s",
                 g_ingame ? "Exit to launcher, on the first screen of this menu, gets you there (or hold + and - "
                            "for 2 seconds)."
                          : "");
        const BbLauncherNotice n = {.heading = linked ? "Unlink account" : "Link account", .text = notice_text,
                                    .detail = notice_detail};
        bb_launcher_notice(menu, &n);
        return BB_LAUNCHER_RESULT_NONE;
    }
    if (!linked) {
        request_link();
        return BB_LAUNCHER_RESULT_NONE;
    }
    snprintf(notice_text, sizeof(notice_text), "Unlink %s from this console?", g_name);
    snprintf(notice_detail, sizeof(notice_detail),
             "config.ini forgets the account and The Hunter's Dream signs this console out. You can link it "
             "again at any time.");
    const BbLauncherNotice n = {.heading = "Unlink account", .text = notice_text, .detail = notice_detail,
                                .accept = "Unlink", .on_accept = unlink_now};
    bb_launcher_notice(menu, &n);
    return BB_LAUNCHER_RESULT_NONE;
}

// ---- the page ------------------------------------------------------------------------------------

void bb_launcher_online_add(BbLauncher *menu, const char *config_path, const BbOnlineLink *link, int ingame,
                            void (*report)(const char *format, ...))
{
    bb_launcher_online_end(); // an earlier menu's page (never more than one)
    g_menu = menu;
    g_report = report;
    g_ingame = ingame != 0;
    snprintf(g_path, sizeof(g_path), "%s", config_path ? config_path : "");
    g_has_link = link && link->start && link->poll;
    if (g_has_link) g_link = *link;
    else memset(&g_link, 0, sizeof(g_link));
    // Linked: a name and a token. Only the token's first character is read here.
    char name[64] = "", token[2] = "";
    bb_config_get(g_path, "online_name", name, sizeof(name));
    bb_config_get(g_path, "online_token", token, sizeof(token));
    snprintf(g_name, sizeof(g_name), "%s", name[0] && token[0] ? name : "");
    update_rows();
    const int page = bb_launcher_add_page(menu, "Online");
    if (page < 0) return;
    char value[16] = "";
    const int on = bb_config_get(g_path, "online", value, sizeof(value)) &&
                   (!strcasecmp(value, "on") || !strcmp(value, "1"));
    const BbLauncherRow play = {
        .key = "online", // config.ini's (no save: the launcher writes it)
        .label = "Online play",
        .help = "Co-op, messages and bloodstains through The Hunter's Dream. Turns off cheats, patches and mods.",
        .count = 2,
        .values = {"off", "on"},
        .shown = {"Off", "On"},
        .notes = {NULL, online_note},
        .index = on,
        .fallback = 0,
    };
    const BbLauncherRow account = {
        .key = "online_account",
        .label = "Account",
        .help = account_help,
        .count = 1,
        .values = {"-"},
        .shown = {account_shown},
        .read_only = 1,
    };
    const BbLauncherRow act = {
        .key = "online_link",
        .label = action_label,
        .help = action_help,
        .count = 1,
        .values = {"-"},
        .shown = {""},
        .activate = action,
    };
    bb_launcher_add_row(menu, page, &play);
    bb_launcher_add_row(menu, page, &account);
    bb_launcher_add_row(menu, page, &act);
}

void bb_launcher_online_tick(BbLauncher *menu)
{
    if (!menu || menu != g_menu) return;
    reap(0);
    if (g_pending && !g_thread_live) {
        const int job = g_pending;
        g_pending = JOB_NONE;
        start_job(job);
    }
    pthread_mutex_lock(&g_lock);
    const int phase = g_phase;
    const unsigned serial = g_serial;
    pthread_mutex_unlock(&g_lock);
    if (serial == g_seen) return;
    g_seen = serial;
    if (phase == APPROVED) save_approved(g_notice);
    else if (g_notice) show_link_notice(phase);
}

void bb_launcher_online_end(void)
{
    if (g_thread_live) {
        pthread_mutex_lock(&g_lock);
        if (g_job == JOB_LINK) g_cancel = 1; // a sign-out in flight is let finish
        pthread_mutex_unlock(&g_lock);
        reap(1);
    }
    if (g_pending == JOB_LOGOUT) say("Online: sign-out skipped (the menu closed first)\n");
    g_pending = JOB_NONE;
    pthread_mutex_lock(&g_lock);
    const int approved = g_phase == APPROVED;
    pthread_mutex_unlock(&g_lock);
    if (approved) save_approved(0); // approved just before the menu closed: still kept
    pthread_mutex_lock(&g_lock);
    memset(g_token, 0, sizeof(g_token));
    g_phase = IDLE;
    g_cancel = 0;
    g_seen = ++g_serial;
    pthread_mutex_unlock(&g_lock);
    g_notice = 0;
    g_menu = NULL;
}
