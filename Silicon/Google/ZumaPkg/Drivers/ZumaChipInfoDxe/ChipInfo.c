/** @file
  Minimal gEfiChipInfoProtocolGuid producer for Zuma.

  SamsungPkg's UfsDxe locates this protocol and uses GetRevision to pick a
  PHY table. The Zuma calibration in this tree does not use the revision, so
  "unknown" (0.0) is the honest answer until the chip-id/revision register is
  measured on hardware.

  GetId returns 0x8015, the chip id UniXNU/pixelios publishes in the Apple
  Device Tree for shiba (tools/mkadt.py). It is a stable identifier, not a
  hardware register read.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

#include <Zuma.h>
#include <Protocol/EFIChipInfo.h>

#define Zuma_CHIP_ID         0x8015ULL
#define ZUMA_ACPM_MBOX_PA    0x15110000ULL
#define ZUMA_ACPM_SRAM_PA    0x15700000ULL
#define ZUMA_ACPM_SRAM_SIZE  0x58000u
#define ZUMA_ACPM_INIT_OFF   0xA000u
#define EXYNOS_MBOX_INTGR1   0x40u
#define ACPM_DVFS_FREQ_REQ   0u

STATIC
EFI_STATUS
EFIAPI
ZumaGetChipId (
  OUT UINT64  *Id
  )
{
  if (Id == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  *Id = Zuma_CHIP_ID;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ZumaGetChipRevision (
  OUT UINT8  *MajorRev,
  OUT UINT8  *MinorRev
  )
{
  if ((MajorRev == NULL) || (MinorRev == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  //
  // Not measured. The only consumer in this tree (UfsDxe) passes the value
  // to PlatformUfsLib, which ignores it on Zuma.
  //
  *MajorRev = 0;
  *MinorRev = 0;
  return EFI_SUCCESS;
}

STATIC
BOOLEAN
ZumaAcpmDvfsSetRate (
  IN UINT32  Ch0Desc,
  IN UINT32  DomainIdx,
  IN UINT32  RateKhz,
  IN UINT32  Seq
  )
{
  UINTN   Sram = (UINTN)ZUMA_ACPM_SRAM_PA;
  UINTN   Mbox = (UINTN)ZUMA_ACPM_MBOX_PA;
  UINT32  TxRearOff  = MmioRead32 (Sram + Ch0Desc + 0x10u);
  UINT32  TxFrontOff = MmioRead32 (Sram + Ch0Desc + 0x14u);
  UINT32  TxBaseOff  = MmioRead32 (Sram + Ch0Desc + 0x18u);
  UINT32  RxRearOff  = MmioRead32 (Sram + Ch0Desc + 0x28u);
  UINT32  RxFrontOff = MmioRead32 (Sram + Ch0Desc + 0x2Cu);
  UINT32  RxBaseOff  = MmioRead32 (Sram + Ch0Desc + 0x30u);
  UINT32  Qlen       = MmioRead32 (Sram + Ch0Desc + 0x34u);
  UINT32  Mlen       = MmioRead32 (Sram + Ch0Desc + 0x38u);
  UINT32  Front, NextFront, Slot, Spin;

  if (Qlen == 0 || Qlen > 64u || Mlen < 16u || Mlen > 64u ||
      TxRearOff >= ZUMA_ACPM_SRAM_SIZE || TxFrontOff >= ZUMA_ACPM_SRAM_SIZE ||
      TxBaseOff >= ZUMA_ACPM_SRAM_SIZE || RxRearOff >= ZUMA_ACPM_SRAM_SIZE ||
      RxFrontOff >= ZUMA_ACPM_SRAM_SIZE || RxBaseOff >= ZUMA_ACPM_SRAM_SIZE ||
      TxBaseOff + Qlen * Mlen > ZUMA_ACPM_SRAM_SIZE ||
      RxBaseOff + Qlen * Mlen > ZUMA_ACPM_SRAM_SIZE) {
    DEBUG ((DEBUG_ERROR, "ZumaDvfs: invalid ch0 ring Qlen=%u Mlen=%u\n", Qlen, Mlen));
    return FALSE;
  }

  Front     = MmioRead32 (Sram + TxFrontOff);
  NextFront = (Front + 1u) % Qlen;
  Slot      = TxBaseOff + Front * Mlen;

  /* 4-word ACPM DVFS FREQ_REQ packet */
  MmioWrite32 (Sram + Slot + 0x00u, DomainIdx);
  MmioWrite32 (Sram + Slot + 0x04u, RateKhz);
  MmioWrite32 (Sram + Slot + 0x08u, ACPM_DVFS_FREQ_REQ);
  MmioWrite32 (Sram + Slot + 0x0Cu, Seq);
  MemoryFence ();
  MmioWrite32 (Sram + TxFrontOff, NextFront);
  MemoryFence ();
  MmioWrite32 (Mbox + EXYNOS_MBOX_INTGR1, (1u << 0));

  for (Spin = 0; Spin < 2500u; Spin++) {
    UINT32 RxFront = MmioRead32 (Sram + RxFrontOff);
    UINT32 RxRear  = MmioRead32 (Sram + RxRearOff);
    if (RxFront != RxRear) {
      UINT32 RSlot = RxBaseOff + RxRear * Mlen;
      UINT32 R0    = MmioRead32 (Sram + RSlot + 0x00u);
      UINT32 R1    = MmioRead32 (Sram + RSlot + 0x04u);
      MmioWrite32 (Sram + RxRearOff, RxFront);
      DEBUG ((DEBUG_ERROR, "ZumaDvfs: dom=%u freq=%u kHz -> r0=0x%x r1=0x%x\n",
              DomainIdx, RateKhz, R0, R1));
      return TRUE;
    }
    MicroSecondDelay (20);
  }

  DEBUG ((DEBUG_ERROR, "ZumaDvfs: dom=%u freq=%u kHz -> TIMEOUT\n", DomainIdx, RateKhz));
  return FALSE;
}

STATIC
VOID
ZumaBoostCpuClocks (
  VOID
  )
{
  UINTN   Sram     = (UINTN)ZUMA_ACPM_SRAM_PA;
  UINT32  ChansOff = MmioRead32 (Sram + ZUMA_ACPM_INIT_OFF + 0x08u);
  UINT32  NumChans = MmioRead32 (Sram + ZUMA_ACPM_INIT_OFF + 0x18u);
  UINT32  Ch0Desc  = 0;
  UINT32  i;

  if (ChansOff == 0 || ChansOff >= 0x50000u || NumChans == 0 || NumChans > 32u) {
    DEBUG ((DEBUG_ERROR, "ZumaDvfs: bad ACPM init ChansOff=0x%x NumChans=%u\n", ChansOff, NumChans));
    return;
  }

  for (i = 0; i < NumChans; i++) {
    UINT32 Off = ChansOff + i * 0x48u;
    if (Off + 0x48u > ZUMA_ACPM_SRAM_SIZE) {
      break;
    }
    if (MmioRead32 (Sram + Off + 0x00u) == 0u) {
      Ch0Desc = Off;
      break;
    }
  }

  if (Ch0Desc == 0) {
    DEBUG ((DEBUG_ERROR, "ZumaDvfs: ACPM channel 0 not found\n"));
    return;
  }

  /* Boost Tensor G3 CPU clusters to max verified OPPs from shiba dmesg */
  ZumaAcpmDvfsSetRate (Ch0Desc, 2u, 1704000u, 1u);  /* CL0: 4x A510 @ 1.70 GHz */
  ZumaAcpmDvfsSetRate (Ch0Desc, 3u, 2367000u, 2u);  /* CL1: 4x A715 @ 2.37 GHz */
  ZumaAcpmDvfsSetRate (Ch0Desc, 4u, 2914000u, 3u);  /* CL2: 1x X3   @ 2.91 GHz */
  /* Boost MIF, INT, G3D (Mali-G715) and DISP clocks from shiba_live.dtb */
  ZumaAcpmDvfsSetRate (Ch0Desc, 0u, 3744000u, 4u);  /* MIF: LPDDR5X @ 3.74 GHz */
  ZumaAcpmDvfsSetRate (Ch0Desc, 1u, 1066000u, 5u);  /* INT: interconnect @ 1.07 GHz */
  ZumaAcpmDvfsSetRate (Ch0Desc, 7u,  890000u, 6u);  /* G3D_GPU1: Mali-G715 @ 890 MHz */
  ZumaAcpmDvfsSetRate (Ch0Desc, 8u,  890000u, 7u);  /* G3D_GPU0: Mali-G715 @ 890 MHz */
  ZumaAcpmDvfsSetRate (Ch0Desc, 14u, 664000u, 8u);  /* DISP: DECON0/DPUF0 @ 664 MHz */
}

STATIC EFI_CHIP_INFO_PROTOCOL mChipInfo = {
  ZumaGetChipId,
  ZumaGetChipRevision
};

EFI_STATUS
EFIAPI
RegisterChipInfo (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINTN       Index;

  //
  // DXE progress marker: SEC paints red, green and blue; this turns the
  // screen magenta once driver dispatch reached this platform driver.
  //
  for (Index = 0; Index < (ZUMA_FRAMEBUFFER_SIZE / sizeof (UINT32)); Index++) {
    ((volatile UINT32 *)(UINTN)ZUMA_FRAMEBUFFER_BASE)[Index] = 0x00FF00FF;
  }

  //
  // Boost CPU cluster clocks via ACPM channel 0 (non-fatal if unavailable).
  //
  ZumaBoostCpuClocks ();

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &ImageHandle,
                  &gEfiChipInfoProtocolGuid,
                  &mChipInfo,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "ChipInfo: install failed: %r\n", Status));
  }

  return Status;
}
