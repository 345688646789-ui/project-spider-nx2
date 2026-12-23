// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: linking this console to a The Hunter's Dream account with a code (thd_link.h).
// The account service's device sign-in, adapted from droogie/bbhost src/core/online/account.cpp and
// options.cpp (GPL-3.0; https://github.com/droogie/bbhost) and deadinside28/bloodborne_pc
// scripts/online.py (GPL-2.0-or-later; https://github.com/deadinside28/bloodborne_pc):
//   POST /auth/device/start {DeviceName}  -> {ResKind, DeviceCode, UserCode, VerificationUri,
//                                             Interval, ExpiresIn}
//   POST /auth/device/poll  {DeviceCode}  -> {ResKind, Status: pending | slow_down | approved |
//                                             denied | expired; approved: Token, OnlineId}
//   POST /auth/logout       {Token}       -> {ResKind}
// Every reply carries ResKind (0 OK, else Message says why), whatever the HTTP status (429: too
// many requests); a reply without one is not the account service. JSON keys are PascalCase.
//
// Its own short-lived HTTPS client (cpp-httplib over mbedTLS, as thd_session.cpp's): it runs before
// the game, so it reads nothing of the game session's settings (Cfg()), and it never sends the
// X-BB-Token header. The token and the device code are never written to the log or stdout.
#include "httplib.h"

#include "thd_link.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef __SWITCH__
// online/compat/bb_online_ca.c: the console's trusted root certificates as PEM.
extern "C" const char* bb_online_ca_pem(std::size_t* size);
#endif

namespace {

using Json = nlohmann::json;

std::string Env(const char* name) {
    const char* v = std::getenv(name);
    return v ? v : "";
}

// BB_THD_AUTH (dev/env.txt can set another server), else The Hunter's Dream.
std::string AuthBase() {
    std::string base = Env("BB_THD_AUTH");
    if (base.empty()) base = "https://thehuntersdream.com";
    while (!base.empty() && base.back() == '/') base.pop_back();
    return base;
}

void Set(char* out, std::size_t size, const std::string& text) {
    std::snprintf(out, size, "%s", text.c_str());
}

std::string StrOf(const Json& o, const char* key) {
    if (!o.is_object()) return "";
    const auto it = o.find(key);
    if (it == o.end()) return "";
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number_integer()) return std::to_string(it->get<long long>());
    return "";
}

long long IntOf(const Json& o, const char* key, long long dflt) {
    if (!o.is_object()) return dflt;
    const auto it = o.find(key);
    if (it == o.end()) return dflt;
    if (it->is_number_integer()) return it->get<long long>();
    if (it->is_number()) return static_cast<long long>(it->get<double>());
    if (it->is_string()) return std::strtoll(it->get<std::string>().c_str(), nullptr, 10);
    return dflt;
}

// Printable ASCII without spaces, fitting `size` with its end: what config.ini and the screen take.
bool Plain(const std::string& text, std::size_t size) {
    if (text.empty() || text.size() >= size) return false;
    for (const unsigned char c : text) {
        if (c <= 0x20 || c >= 0x7f) return false;
    }
    return true;
}

// The server's Message, cut to one short printable line.
std::string MessageOf(const Json& reply) {
    std::string text = StrOf(reply, "Message");
    for (char& c : text) {
        if (static_cast<unsigned char>(c) < 0x20) c = ' ';
    }
    if (text.size() > 160) text.resize(160);
    return text;
}

// One POST to the account service. True with `reply` for ResKind 0; else out->result says why.
bool Post(const char* client, const char* path, const Json& body, Json& reply, BbNetLink* out) {
    out->result = BBNET_LINK_UNREACHABLE;
    out->http_status = 0;
    out->message[0] = 0;
    std::string text;
    try {
        text = body.dump();
    } catch (...) {
        Set(out->message, sizeof(out->message), "the request could not be written");
        out->result = BBNET_LINK_FAILED;
        return false;
    }
    httplib::Client cli(AuthBase());
    if (!cli.is_valid()) {
        Set(out->message, sizeof(out->message), "the account service's address is not usable");
        return false;
    }
    cli.set_follow_location(false);
    cli.set_keep_alive(false);
    // Short, so cancelling (or starting the game) never waits long for an answer.
    cli.set_connection_timeout(std::chrono::seconds(6));
    cli.set_read_timeout(std::chrono::seconds(8));
    cli.set_write_timeout(std::chrono::seconds(8));
#if defined(__SWITCH__)
    // mbedTLS, checked against the console's trusted roots (as thd_session.cpp).
    const bool verify = Env("BB_THD_VERIFY_TLS") != "0";
    cli.enable_server_certificate_verification(verify);
    if (verify) {
        std::size_t size = 0;
        if (const char* pem = bb_online_ca_pem(&size)) cli.load_ca_cert_store(pem, size);
    }
#endif
    const httplib::Headers headers{{"Accept", "application/json"},
                                   {"User-Agent", client && *client ? client : "bloodborne-ounce"}};
    httplib::Result res = cli.Post(path, headers, text, "application/json");
    if (!res) {
        // With mbedTLS's own code: httplib's error alone does not say which step of the handshake
        // failed.
        std::string why = httplib::to_string(res.error());
        if (res.ssl_backend_error()) {
            char code[32];
            std::snprintf(code, sizeof(code), " (mbedTLS 0x%llx)", (unsigned long long)res.ssl_backend_error());
            why += code;
        }
        Set(out->message, sizeof(out->message), why);
        return false;
    }
    out->http_status = res->status;
    // The body whatever the status: a refusal or a rate limit says why in it.
    reply = Json::parse(res->body, nullptr, false);
    if (reply.is_discarded() || !reply.is_object() || reply.find("ResKind") == reply.end()) {
        if (res->status == 429) {
            out->result = BBNET_LINK_BUSY;
            Set(out->message, sizeof(out->message), "too many requests");
        } else {
            Set(out->message, sizeof(out->message),
                "HTTP " + std::to_string(res->status) + ", not the account service");
        }
        return false;
    }
    if (const long long kind = IntOf(reply, "ResKind", -1); kind != 0) {
        out->result = res->status == 429 ? BBNET_LINK_BUSY : BBNET_LINK_FAILED;
        std::string why = MessageOf(reply);
        if (why.empty()) why = "error " + std::to_string(kind);
        Set(out->message, sizeof(out->message), why);
        return false;
    }
    out->result = BBNET_LINK_OK;
    return true;
}

} // namespace

#define BBNET_EXPORT extern "C" __attribute__((visibility("default")))

BBNET_EXPORT int bbnet_link_start(const char* client, const char* device_name, BbNetLink* out) {
    if (!out) return BBNET_LINK_FAILED;
    std::memset(out, 0, sizeof(*out));
    Json reply;
    if (!Post(client, "/auth/device/start", Json{{"DeviceName", device_name ? device_name : "Switch"}}, reply,
              out)) {
        return out->result;
    }
    const std::string device = StrOf(reply, "DeviceCode"), user = StrOf(reply, "UserCode");
    std::string uri = StrOf(reply, "VerificationUri");
    if (!Plain(device, sizeof(out->device_code)) || !Plain(user, sizeof(out->user_code))) {
        out->result = BBNET_LINK_FAILED;
        Set(out->message, sizeof(out->message), "the server's answer had no usable code");
        return out->result;
    }
    if (!Plain(uri, sizeof(out->verification_uri))) uri.clear(); // the launcher names the usual page
    Set(out->device_code, sizeof(out->device_code), device);
    Set(out->user_code, sizeof(out->user_code), user);
    Set(out->verification_uri, sizeof(out->verification_uri), uri);
    const long long interval = IntOf(reply, "Interval", 5), expires = IntOf(reply, "ExpiresIn", 600);
    out->interval = interval < 1 ? 5 : interval > 60 ? 60 : int(interval);
    out->expires_in = expires < 1 ? 600 : expires > 3600 ? 3600 : int(expires);
    return out->result;
}

BBNET_EXPORT int bbnet_link_poll(const char* client, const char* device_code, BbNetLink* out) {
    if (!out) return BBNET_LINK_FAILED;
    std::memset(out, 0, sizeof(*out));
    Json reply;
    if (!Post(client, "/auth/device/poll", Json{{"DeviceCode", device_code ? device_code : ""}}, reply, out)) {
        return out->result;
    }
    const std::string status = StrOf(reply, "Status");
    if (status == "pending") {
        out->result = BBNET_LINK_PENDING;
    } else if (status == "slow_down") {
        out->result = BBNET_LINK_SLOW_DOWN;
    } else if (status == "denied") {
        out->result = BBNET_LINK_DENIED;
    } else if (status == "expired") {
        out->result = BBNET_LINK_EXPIRED;
    } else if (status == "approved") {
        const std::string token = StrOf(reply, "Token"), name = StrOf(reply, "OnlineId");
        if (!Plain(token, sizeof(out->token)) || !Plain(name, sizeof(out->online_id))) {
            out->result = BBNET_LINK_FAILED;
            Set(out->message, sizeof(out->message), "approved, but the server sent no usable account");
            return out->result;
        }
        out->result = BBNET_LINK_APPROVED;
        Set(out->token, sizeof(out->token), token);
        Set(out->online_id, sizeof(out->online_id), name);
    } else {
        out->result = BBNET_LINK_FAILED;
        Set(out->message, sizeof(out->message),
            status.empty() ? "the server's answer had no status" : "unknown status " + status.substr(0, 32));
    }
    return out->result;
}

BBNET_EXPORT int bbnet_link_logout(const char* client, const char* token, BbNetLink* out) {
    if (!out) return BBNET_LINK_FAILED;
    std::memset(out, 0, sizeof(*out));
    Json reply;
    Post(client, "/auth/logout", Json{{"Token", token ? token : ""}}, reply, out);
    return out->result;
}
