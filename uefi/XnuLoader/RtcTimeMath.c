/* SPDX-License-Identifier: BSD-2-Clause */
#include "RtcTimeMath.h"

/* Days since 1970-01-01 for a proleptic Gregorian date (Howard Hinnant). */
static long long
b2l_days_from_civil(long long year, unsigned month, unsigned day)
{
    year -= month <= 2;
    const long long era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = (unsigned)(year - era * 400);
    const unsigned mp = month > 2u ? month - 3u : month + 9u;
    const unsigned doy = (153u * mp + 2u) / 5u + day - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return era * 146097LL + (long long)doe - 719468LL;
}

static int
b2l_is_leap(unsigned year)
{
    return (year % 4u == 0u && year % 100u != 0u) || year % 400u == 0u;
}

static unsigned
b2l_days_in_month(unsigned year, unsigned month)
{
    static const unsigned char days[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (month == 2u) {
        return b2l_is_leap(year) ? 29u : 28u;
    }
    return days[month - 1u];
}

int
b2l_rtc_registers_to_unix(const unsigned char regs[7], unsigned long long *epoch)
{
    unsigned sec, min, hour, day, month, year;

    if (regs == 0 || epoch == 0) {
        return -1;
    }

    sec = regs[0] & 0x7fu;
    min = regs[1] & 0x7fu;
    hour = regs[2] & 0x1fu;
    /* Bit 6 is the 12-hour PM flag.  The vendor driver leaves the RTC in
     * 24-hour mode and ignores it, but decode it when present so a unit
     * configured for 12-hour mode still reports the right hour. */
    if (regs[2] & 0x40u) {
        hour = (hour % 12u) + 12u;
    }
    day = regs[4] & 0x1fu;
    month = regs[5] & 0x0fu;
    year = 2000u + (regs[6] & 0x7fu);

    /* A cleared PMIC RTC reads as 2000 or as Samsung's first-boot default
     * 2019-01-01 12:00, so anything before 2020 is not a usable wall clock. */
    if (year < 2020u || year > 2099u ||
        month < 1u || month > 12u ||
        day < 1u || day > b2l_days_in_month(year, month) ||
        hour > 23u || min > 59u || sec > 59u) {
        return -1;
    }

    *epoch = (unsigned long long)b2l_days_from_civil((long long)year, month, day) * 86400ULL +
             (unsigned long long)hour * 3600ULL +
             (unsigned long long)min * 60ULL +
             (unsigned long long)sec;
    return 0;
}
