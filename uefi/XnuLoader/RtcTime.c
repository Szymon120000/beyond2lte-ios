/* SPDX-License-Identifier: BSD-2-Clause
 * S2MPS19 PMIC RTC over SPEEDY.  The firmware installs gEfiSpeedyProtocolGuid
 * from SpeedyDxe and PmicDxe already reads/writes the same PMIC at boot, so
 * this is the same bus path with only read traffic.
 */
#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include "RtcTime.h"
#include "RtcTimeMath.h"

/* EFI_SPEEDY_PROTOCOL, Silicon/Samsung/SamsungPkg/Include/Protocol/EFISpeedy.h */
typedef struct {
    EFI_STATUS (EFIAPI *Read)(UINT8 BusNumber, UINT8 Slave, UINT8 Address, UINT8 *Data);
    EFI_STATUS (EFIAPI *BurstRead)(UINT8 BusNumber, UINT8 Slave, UINT8 Address, UINT8 DataCount, UINT8 *Data);
    EFI_STATUS (EFIAPI *Write)(UINT8 BusNumber, UINT8 Slave, UINT8 Address, UINT8 Data);
    EFI_STATUS (EFIAPI *BurstWrite)(UINT8 BusNumber, UINT8 Slave, UINT8 Address, UINT8 DataCount, UINT8 *Data);
} B2L_SPEEDY_PROTOCOL;

/* gEfiSpeedyProtocolGuid from SamsungPkg.dec. */
static const EFI_GUID mB2LSpeedyGuid = {
    0x8504E67D, 0xB696, 0x445C,
    { 0xBD, 0x86, 0x99, 0x74, 0x85, 0xB9, 0x4C, 0xD3 }
};

/* S5E9820Pkg/Library/PmicLib/Pmic.c: S2MPS19 on SPEEDY bus 0. */
#define B2L_RTC_SPEEDY_BUS   0
#define B2L_RTC_SLAVE        0x02
#define B2L_RTC_REG_UPDATE   0x02
#define B2L_RTC_REG_SEC      0x05
#define B2L_RTC_REG_COUNT    7u
#define B2L_RTC_READ_UPDATE  0x01   /* RTC_RUDR_MASK */

EFI_STATUS
B2lReadPmicRtcTime(UINT64 *UnixSeconds)
{
    B2L_SPEEDY_PROTOCOL *Speedy = NULL;
    EFI_STATUS Status;
    UINT8 Update = 0, Regs[B2L_RTC_REG_COUNT];

    if (UnixSeconds == NULL) {
        return EFI_INVALID_PARAMETER;
    }

    Status = gBS->LocateProtocol((EFI_GUID *)(VOID *)&mB2LSpeedyGuid, NULL,
                                 (VOID **)&Speedy);
    if (EFI_ERROR(Status) || Speedy == NULL ||
        Speedy->Read == NULL || Speedy->Write == NULL) {
        return EFI_NOT_FOUND;
    }

    /* Latch the counters into the read registers, as rtc-s2mps19.c does. */
    Status = Speedy->Read(B2L_RTC_SPEEDY_BUS, B2L_RTC_SLAVE,
                          B2L_RTC_REG_UPDATE, &Update);
    if (EFI_ERROR(Status)) {
        return Status;
    }
    Status = Speedy->Write(B2L_RTC_SPEEDY_BUS, B2L_RTC_SLAVE,
                           B2L_RTC_REG_UPDATE, (UINT8)(Update | B2L_RTC_READ_UPDATE));
    if (EFI_ERROR(Status)) {
        return Status;
    }
    gBS->Stall(1000);

    /* The RUDR latch holds the seven counter bytes, so individual reads are
     * consistent; PmicDxe uses the same single-register path. */
    for (unsigned i = 0; i < B2L_RTC_REG_COUNT; ++i) {
        Status = Speedy->Read(B2L_RTC_SPEEDY_BUS, B2L_RTC_SLAVE,
                              (UINT8)(B2L_RTC_REG_SEC + i), &Regs[i]);
        if (EFI_ERROR(Status)) {
            return Status;
        }
    }

    {
        unsigned long long Epoch = 0;
        if (b2l_rtc_registers_to_unix(Regs, &Epoch) != 0) {
            return EFI_DEVICE_ERROR;
        }
        *UnixSeconds = (UINT64)Epoch;
    }
    return EFI_SUCCESS;
}
