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
  volatile UINT32  *Framebuffer;
  UINTN            Index;

  ZumaLogMark (0x30, 0xFFFF00);
  Framebuffer = (volatile UINT32 *)(UINTN)ZUMA_FRAMEBUFFER_BASE;
  for (Index = 0; Index < (ZUMA_FRAMEBUFFER_SIZE / sizeof (UINT32)); Index++) {
    Framebuffer[Index] = 0x00FFFF00;
  }

  BuildFvHob (PcdGet64 (PcdFvBaseAddress), PcdGet32 (PcdFvSize));
  return EFI_SUCCESS;
}
