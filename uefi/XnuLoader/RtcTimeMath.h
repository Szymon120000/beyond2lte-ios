/* SPDX-License-Identifier: BSD-2-Clause
 * Portable conversion of the S2MPS19 RTC counter registers to Unix time.
 * Kept free of UEFI headers so the host tests can exercise it directly.
 */
#ifndef B2L_RTC_TIME_MATH_H
#define B2L_RTC_TIME_MATH_H

/*
 * regs[0..6] are the seven bytes read from S2MPS19 RTC registers
 * 0x05..0x0b: SEC, MIN, HOUR, WEEK, DAY, MONTH, YEAR.
 *
 * Returns 0 and stores seconds since 1970-01-01 00:00:00 UTC on success, or
 * -1 when the fields are out of range (including a cleared RTC, whose year
 * would be 2000 or the Samsung first-boot default of 2019).
 */
int b2l_rtc_registers_to_unix(const unsigned char regs[7],
                              unsigned long long *epoch);

#endif
