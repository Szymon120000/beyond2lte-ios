/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef B2L_RTC_TIME_H
#define B2L_RTC_TIME_H
#include <Uefi.h>

/*
 * Read the S2MPS19 PMIC RTC over the Samsung SPEEDY protocol and return
 * seconds since the Unix epoch.  The firmware's own gRT->GetTime comes from
 * RealTimeClockLibNull, which reports 2019-01-01 plus uptime, so it cannot be
 * used as a wall clock.
 */
EFI_STATUS B2lReadPmicRtcTime(UINT64 *UnixSeconds);

#endif
