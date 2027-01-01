/** @file
  Zuma PlatformPeiLib — paints yellow & logs ramoops marker after MemoryPeim().
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Library/PcdLib.h>
#include <Library/HobLib.h>
#include <Zuma.h>

EFI_STATUS
EFIAPI
PlatformPeim (
  VOID
  )
{
  ZumaLogMark (0x30, 0xFFFF00);
  {
    volatile UINT32 *Fb = (volatile UINT32 *)(UINTN)ZUMA_FRAMEBUFFER_BASE;
    UINTN i;
    for (i = 0; i < (ZUMA_FRAMEBUFFER_SIZE / sizeof (UINT32)); i++) Fb[i] = 0xFFFFFF00U; /* YELLOW: PEI */
  }

  BuildFvHob (PcdGet64 (PcdFvBaseAddress), PcdGet32 (PcdFvSize));
  return EFI_SUCCESS;
}
