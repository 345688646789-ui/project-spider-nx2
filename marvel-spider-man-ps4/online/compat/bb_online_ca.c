// SPDX-License-Identifier: GPL-2.0-or-later
// bbport (Switch): the root certificates for the online module's HTTPS to The Hunter's Dream
// (thd_link.cpp, thd_session.cpp), as one PEM bundle. The Switch has no CA file; its SSL service
// keeps the roots the system trusts and hands them out in DER form. Only roots it marks trusted
// are used. Built once, kept for the process.
//
// Let's Encrypt's two roots (bb_online_roots.h) always go first, so the bundle is never empty.
// Then only the console's roots that mbedTLS can read (httplib drops the whole bundle when any
// certificate in it fails to parse). Log lines go to stderr: stdout is closed while the launcher
// shows.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <mbedtls/x509_crt.h>

#include "bb_online_roots.h"

static int readable(const uint8_t *der, size_t size) {
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    const int ok = mbedtls_x509_crt_parse_der(&crt, der, size) == 0;
    mbedtls_x509_crt_free(&crt);
    return ok;
}

static const char base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// Appends one certificate as PEM (64 base64 characters a line); returns the bytes written.
static size_t append_pem(char *out, const uint8_t *der, size_t size) {
    char *p = out;
    p += sprintf(p, "-----BEGIN CERTIFICATE-----\n");
    size_t line = 0;
    for (size_t i = 0; i < size; i += 3) {
        const uint32_t a = der[i], b = i + 1 < size ? der[i + 1] : 0, c = i + 2 < size ? der[i + 2] : 0;
        const uint32_t v = a << 16 | b << 8 | c;
        *p++ = base64[v >> 18 & 63];
        *p++ = base64[v >> 12 & 63];
        *p++ = i + 1 < size ? base64[v >> 6 & 63] : '=';
        *p++ = i + 2 < size ? base64[v & 63] : '=';
        if ((line += 4) == 64) {
            *p++ = '\n';
            line = 0;
        }
    }
    if (line) *p++ = '\n';
    p += sprintf(p, "-----END CERTIFICATE-----\n");
    return (size_t)(p - out);
}

static const char *bundle;
static size_t bundle_size;

// The console's trusted roots that mbedTLS can read, as PEM (NULL: none); SIZE gets the length.
static char *console_roots(size_t *size) {
    *size = 0;
    const Result started = sslInitialize(3);
    if (R_FAILED(started)) {
        fprintf(stderr, "Online: the console's SSL service did not start (%#x): no roots from the console\n",
                (unsigned)started);
        return NULL;
    }
    u32 ids[1] = {(u32)SslCaCertificateId_All};
    u32 buffer_size = 0, total = 0;
    void *buffer = NULL;
    Result rc = sslGetCertificateBufSize(ids, 1, &buffer_size);
    if (R_SUCCEEDED(rc) && buffer_size && (buffer = malloc(buffer_size)))
        rc = sslGetCertificates(buffer, buffer_size, ids, 1, &total);
    char *text = NULL;
    size_t used = 0;
    unsigned count = 0, unreadable = 0;
    if (R_SUCCEEDED(rc) && buffer) {
        const SslBuiltInCertificateInfo *info = buffer;
        size_t room = 1;
        for (u32 i = 0; i < total; ++i)
            if (info[i].status == SslTrustedCertStatus_EnabledTrusted)
                room += 64 + (size_t)(info[i].cert_size + 2) / 3 * 4 * 65 / 64 + 2;
        text = malloc(room);
        for (u32 i = 0; text && i < total; ++i) {
            if (info[i].status != SslTrustedCertStatus_EnabledTrusted || !info[i].cert_data) continue;
            if (!readable(info[i].cert_data, (size_t)info[i].cert_size)) {
                ++unreadable;
                continue;
            }
            used += append_pem(text + used, info[i].cert_data, (size_t)info[i].cert_size);
            ++count;
        }
        fprintf(stderr, "Online: %u of the console's %u root certificates used (%u left out: mbedTLS can't read them)\n",
                count, (unsigned)total, unreadable);
    } else {
        fprintf(stderr, "Online: the console's root certificates could not be read (%#x, %u bytes)\n",
                (unsigned)rc, (unsigned)buffer_size);
    }
    free(buffer);
    sslExit();
    if (!count) {
        free(text);
        return NULL;
    }
    *size = used;
    return text;
}

static void build(void) {
    const size_t own = sizeof(bb_online_isrg_roots) - 1;
    size_t console_size = 0;
    char *console = console_roots(&console_size);
    char *text = malloc(own + console_size + 1);
    if (!text) { // Let's Encrypt's alone
        free(console);
        bundle = bb_online_isrg_roots;
        bundle_size = own;
        return;
    }
    memcpy(text, bb_online_isrg_roots, own);
    if (console) memcpy(text + own, console, console_size);
    text[own + console_size] = 0;
    free(console);
    // Read as httplib will (create_ca_store: one parse, NUL included); anything but a clean read
    // would make it drop the whole bundle, so Let's Encrypt's alone then.
    mbedtls_x509_crt check;
    mbedtls_x509_crt_init(&check);
    const int parsed = mbedtls_x509_crt_parse(&check, (const unsigned char *)text, own + console_size + 1);
    mbedtls_x509_crt_free(&check);
    if (parsed) {
        fprintf(stderr, "Online: the root bundle does not read cleanly (%d): Let's Encrypt's roots alone\n", parsed);
        free(text);
        bundle = bb_online_isrg_roots;
        bundle_size = own;
        return;
    }
    fprintf(stderr, "Online: root bundle ready (Let's Encrypt's 2%s)\n", console_size ? " + the console's" : " only");
    bundle = text;
    bundle_size = own + console_size;
}

const char *bb_online_ca_pem(size_t *size) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, build);
    if (size) *size = bundle_size;
    return bundle;
}
