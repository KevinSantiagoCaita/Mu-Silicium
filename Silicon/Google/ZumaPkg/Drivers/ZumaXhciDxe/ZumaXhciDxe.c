/** @file
  Switches Zuma (Pixel 8 / shiba) Synopsys DWC3 v3.10a from Device mode
  (PRTCAP=2) to Host mode (PRTCAP=1) and registers 0x11210000 as a
  non-discoverable xHCI controller for EDK2's XhciDxe stack.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Protocol/NonDiscoverableDevice.h>

#include <Zuma.h>

#define DWC3_GCTL           0xC110U
#define DWC3_GSTS           0xC118U
#define DWC3_DCTL           0xC704U
#define DWC3_DSTS           0xC70CU
#define DWC3_GCTL_PRTCAP_MASK  (3U << 12)
#define DWC3_GCTL_PRTCAP_HOST  (1U << 12)
#define DWC3_DCTL_RUN_STOP     (1U << 31)
#define DWC3_DSTS_DEVCTRLHLT   (1U << 22)

STATIC
EFI_STATUS
EFIAPI
ZumaXhciInitFunc (
  IN NON_DISCOVERABLE_DEVICE  *This
  )
{
  // Keep read-only (CORESOFTRESET/PHYSOFTRESET caused Synchronous Exception in Stage 2i/2j)
  ZumaLogMark (0x63, MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC120));
  ZumaLogMark (0x64, MmioRead32 (ZUMA_USB_DWC3_BASE + DWC3_GCTL));
  ZumaLogMark (0x65, MmioRead32 (ZUMA_USB_DWC3_BASE + DWC3_GSTS));
  ZumaLogMark (0x66, MmioRead32 (ZUMA_USB_DWC3_BASE + 0x00));
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
ZumaXhciDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINT32      Dctl;
  UINT32      Gctl;
  UINT32      Timeout;

  ZumaLogMark (0x60, ZUMA_USB_DWC3_BASE);

  // Stop device controller if ABL left it running (fastboot boot)
  Dctl = MmioRead32 (ZUMA_USB_DWC3_BASE + DWC3_DCTL);
  if ((Dctl & DWC3_DCTL_RUN_STOP) != 0) {
    MmioWrite32 (ZUMA_USB_DWC3_BASE + DWC3_DCTL, Dctl & ~DWC3_DCTL_RUN_STOP);
    for (Timeout = 0; Timeout < 100000; Timeout++) {
      if ((MmioRead32 (ZUMA_USB_DWC3_BASE + DWC3_DSTS) & DWC3_DSTS_DEVCTRLHLT) != 0) {
        break;
      }
      __asm__ volatile ("yield");
    }
  }

  // Flip GCTL.PRTCAPDIR -> Host mode (1)
  Gctl = MmioRead32 (ZUMA_USB_DWC3_BASE + DWC3_GCTL);
  Gctl = (Gctl & ~DWC3_GCTL_PRTCAP_MASK) | DWC3_GCTL_PRTCAP_HOST;
  MmioWrite32 (ZUMA_USB_DWC3_BASE + DWC3_GCTL, Gctl);

  ZumaLogMark (0x61, MmioRead32 (ZUMA_USB_DWC3_BASE + DWC3_GSTS));

  Status = RegisterNonDiscoverableMmioDevice (
             0,
             NonDiscoverableDeviceTypeXhci,
             NonDiscoverableDeviceDmaTypeNonCoherent,
             ZumaXhciInitFunc,
             NULL,
             1,
             (UINTN)ZUMA_USB_DWC3_BASE,
             (UINTN)0x10000
             );

  ZumaLogMark (0x62, (UINT32)Status);
  return Status;
}
