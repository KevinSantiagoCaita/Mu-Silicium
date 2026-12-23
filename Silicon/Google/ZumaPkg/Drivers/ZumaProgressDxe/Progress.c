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
  volatile UINT32  *Framebuffer;
  UINTN            Index;

  ZumaLogMark (0x40, 0xFF8000);
  Framebuffer = (volatile UINT32 *)(UINTN)ZUMA_FRAMEBUFFER_BASE;
  for (Index = 0; Index < (ZUMA_FRAMEBUFFER_SIZE / sizeof (UINT32)); Index++) {
    Framebuffer[Index] = 0x00FF8000;
  }

  return EFI_SUCCESS;
}
