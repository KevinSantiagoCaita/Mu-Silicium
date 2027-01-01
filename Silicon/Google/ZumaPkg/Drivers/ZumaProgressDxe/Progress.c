/** @file
  DXE dispatch progress marker for Zuma (shiba).
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Zuma.h>

EFI_STATUS
EFIAPI
ZumaProgressEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  ZumaLogMark (0x40, 0xFF8000);
  {
    volatile UINT32 *Fb = (volatile UINT32 *)(UINTN)ZUMA_FRAMEBUFFER_BASE;
    UINTN i;
    for (i = 0; i < (ZUMA_FRAMEBUFFER_SIZE / sizeof (UINT32)); i++) Fb[i] = 0xFFFF8000U; /* ORANGE: DXE */
  }
  return EFI_SUCCESS;
}
