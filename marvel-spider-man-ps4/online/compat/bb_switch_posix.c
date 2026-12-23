// SPDX-License-Identifier: GPL-2.0-or-later
// bbport (Switch): see bb_switch_posix.h.
#include "bb_switch_posix.h"

#include <fcntl.h>

// Days since 1970-01-01 of a proleptic Gregorian date (month 1-12).
static long long days_from_civil(long long y, unsigned m, unsigned d) {
    y -= m <= 2;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

time_t timegm(struct tm* tm) {
    if (!tm) return (time_t)-1;
    // Fold the month into the year first, as mktime does with out-of-range fields.
    long long year = (long long)tm->tm_year + 1900;
    long long mon = tm->tm_mon;
    year += mon / 12;
    mon %= 12;
    if (mon < 0) {
        mon += 12;
        --year;
    }
    const long long days = days_from_civil(year, (unsigned)mon + 1, 1) + (tm->tm_mday - 1);
    return (time_t)(days * 86400 + (long long)tm->tm_hour * 3600 + (long long)tm->tm_min * 60 +
                    tm->tm_sec);
}

int accept4(int fd, struct sockaddr* addr, socklen_t* len, int flags) {
    const int s = accept(fd, addr, len);
    if (s < 0) return s;
#ifdef SOCK_NONBLOCK
    if (flags & SOCK_NONBLOCK) {
        const int f = fcntl(s, F_GETFL, 0);
        if (f >= 0) fcntl(s, F_SETFL, f | O_NONBLOCK);
    }
#else
    (void)flags;
#endif
    return s;
}
