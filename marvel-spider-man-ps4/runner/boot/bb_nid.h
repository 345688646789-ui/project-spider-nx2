// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stddef.h>
#include <string.h>

// Compare two PS4 NIDs by their unscoped 11-character NID prefix (ignoring #<lib>#<mod>).
static inline int bb_nid_eq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    const char *ha = strchr(a, '#');
    const char *hb = strchr(b, '#');
    const size_t la = ha ? (size_t)(ha - a) : strlen(a);
    const size_t lb = hb ? (size_t)(hb - b) : strlen(b);
    return la == lb && memcmp(a, b, la) == 0;
}
