/** @file
  Zuma (Pixel 8 / shiba) UFS board initialization for SamsungPkg/Drivers/UfsDxe.

  Does NOT read or write SYSREG_UFS (0x13020000) because that triggers an
  asynchronous SError on Tensor G3 both in Android and in Windows.
  ABL leaves XBOOTLDO power and MPHY isolation released at handoff, so
  DevPwrAddr / PhyIsoAddr point to harmless local scratch words to prevent
  UfsDxe from touching unknown PMU/TZ registers.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/PlatformUfsLib.h>
#include <Library/UfsHostBridge.h>

#include <Zuma.h>

#define ZUMA_UFS_VS_BASE       (ZUMA_UFS_BASE + 0x00001100U)
#define ZUMA_UFS_PHY_PMA_BASE  (ZUMA_UFS_BASE + 0x00004000U)
#define ZUMA_UFS_UNIPRO_BASE   (ZUMA_UFS_BASE + 0x00080000U)
#define ZUMA_UNIPRO_MCLK_PRD   0x0044U
#define ZUMA_MCLK_NUMERATOR    16000000000ULL

STATIC UINT32 mZumaDummyDevPwr = 0U;
STATIC UINT32 mZumaDummyPhyIso = 1U;

STATIC
VOID
UfsDbgBar (
  IN UINT32  Slot,
  IN UINT32  Color
  )
{
  volatile UINT32  *Fb = (volatile UINT32 *)(UINTN)ZUMA_FRAMEBUFFER_BASE;
  UINTN            Idx;
  UINTN            Count = ZUMA_FRAMEBUFFER_SIZE / sizeof (UINT32);

  (VOID)Slot;
  for (Idx = 0; Idx < Count; Idx++) {
    Fb[Idx] = Color;
  }
  __asm__ volatile ("dsb sy" ::: "memory");
  MmioWrite32 ((UINTN)(ZUMA_DECON0_BASE + ZUMA_DECON_TRIG_CON), ZUMA_DECON_TRIG_EN);
}

EFI_STATUS
UfsBoardInit (
  struct UfsHost  *Ufs
  )
{
  UINT32  Comp;
  UINT32  MclkRate;

  if (Ufs == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  UfsDbgBar (1, 0xFFFF8000U); /* ORANGE: UfsBoardInit entered */
  Comp = MmioRead32 ((UINTN)(ZUMA_UFS_UNIPRO_BASE + ZUMA_UNIPRO_MCLK_PRD));
  if ((Comp >= 50U) && (Comp <= 1000U)) {
    MclkRate = (UINT32)(ZUMA_MCLK_NUMERATOR / Comp);
  } else {
    MclkRate = 38400000U;
  }

  Ufs->IoAddr     = (VOID *)(UINTN)ZUMA_UFS_BASE;
  Ufs->VsAddr     = (VOID *)(UINTN)ZUMA_UFS_VS_BASE;
  Ufs->PhyPma     = (VOID *)(UINTN)ZUMA_UFS_PHY_PMA_BASE;
  Ufs->UniProAddr = (VOID *)(UINTN)ZUMA_UFS_UNIPRO_BASE;

  Ufs->DevPwrAddr  = (VOID *)&mZumaDummyDevPwr;
  Ufs->DevPwrShift = 0;
  Ufs->PhyIsoAddr  = (VOID *)&mZumaDummyPhyIso;

  Ufs->MclkRate = MclkRate;
  Ufs->GearMode = 4;

  ZumaLogMark (0x70, Comp);
  ZumaLogMark (0x71, MclkRate);
  UfsDbgBar (2, 0xFFFFFF00U); /* YELLOW: UNIPRO+0x44 read OK */
  DEBUG ((DEBUG_INFO, "UFS: Zuma board init Comp=%u Mclk=%u Hz\n", Comp, MclkRate));
  return EFI_SUCCESS;
}
