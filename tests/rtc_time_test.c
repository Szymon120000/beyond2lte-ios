/* SPDX-License-Identifier: BSD-2-Clause
 * The S2MPS19 RTC register layout and the calendar conversion used by the
 * loader.  No UEFI headers, so this runs on the host.
 */
#include <assert.h>
#include <stdio.h>
#include "../uefi/XnuLoader/RtcTimeMath.h"

static int
decode(unsigned sec, unsigned min, unsigned hour, unsigned day,
       unsigned month, unsigned year, unsigned long long *epoch)
{
    unsigned char regs[7] = { 0, 0, 0, 0, 0, 0, 0 };

    regs[0] = (unsigned char)sec;
    regs[1] = (unsigned char)min;
    regs[2] = (unsigned char)hour;
    regs[4] = (unsigned char)day;
    regs[5] = (unsigned char)month;
    regs[6] = (unsigned char)(year - 2000u);
    return b2l_rtc_registers_to_unix(regs, epoch);
}

int
main(void)
{
    unsigned long long epoch = 0;

    /* 2026-12-06 12:34:56 UTC. */
    assert(decode(56, 34, 12, 6, 12, 2026, &epoch) == 0 && epoch == 1796560496ULL);
    /* 2026-01-01 00:00:00 UTC. */
    assert(decode(0, 0, 0, 1, 1, 2026, &epoch) == 0 && epoch == 1767225600ULL);
    /* Leap day. */
    assert(decode(0, 0, 0, 29, 2, 2024, &epoch) == 0 && epoch == 1709164800ULL);
    /* 12-hour PM flag: 3 PM is 15:00. */
    assert(decode(0, 0, 0x43, 6, 12, 2026, &epoch) == 0 && epoch == 1796569200ULL);
    /* 24-hour value with bit 6 clear stays as-is. */
    assert(decode(0, 0, 23, 6, 12, 2026, &epoch) == 0 && epoch == 1796598000ULL);
    /* End of the 7-bit year field. */
    assert(decode(59, 59, 23, 31, 12, 2099, &epoch) == 0 && epoch == 4102444799ULL);

    /* Samsung first-boot default (2019-01-01 12:00) is a cleared RTC. */
    assert(decode(0, 0, 12, 1, 1, 2019, &epoch) != 0);
    /* 2000-01-01 and the year 2100 are outside the supported range. */
    assert(decode(0, 0, 0, 1, 1, 2000, &epoch) != 0);
    assert(decode(0, 0, 0, 1, 1, 2100, &epoch) != 0);
    /* Field range checks. */
    assert(decode(0, 0, 0, 0, 1, 2026, &epoch) != 0);
    assert(decode(0, 0, 0, 1, 0, 2026, &epoch) != 0);
    assert(decode(0, 0, 0, 1, 13, 2026, &epoch) != 0);
    assert(decode(60, 0, 0, 1, 1, 2026, &epoch) != 0);
    assert(decode(0, 60, 0, 1, 1, 2026, &epoch) != 0);
    assert(decode(0, 0, 24, 1, 1, 2026, &epoch) != 0);
    /* 2023 is not a leap year. */
    assert(decode(0, 0, 0, 29, 2, 2023, &epoch) != 0);
    /* Null arguments. */
    assert(b2l_rtc_registers_to_unix(0, &epoch) != 0);

    puts("rtc register decode: Unix conversion and cleared-RTC rejection PASS");
    return 0;
}
