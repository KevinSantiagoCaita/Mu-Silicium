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

  BuildFvHob (PcdGet64 (PcdFvBaseAddress), PcdGet32 (PcdFvSize));
  return EFI_SUCCESS;
}
