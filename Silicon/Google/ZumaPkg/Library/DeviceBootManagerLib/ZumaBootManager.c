/** @file
  Zuma DeviceBootManagerLib: a text console for bring-up.

  shiba has no reachable UART, so the framebuffer console is the only way to
  read state from the firmware. This override of the null implementation prints
  a short status block to ConOut, and replaces the "no bootable option"
  shutdown with a halt so the text stays on screen.

  It answers the questions the colour ladder cannot: did this overlay's code
  get linked at all, and did UFS publish a block device / filesystem.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>

#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/DeviceBootManagerLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Protocol/BlockIo.h>
#include <Protocol/SimpleFileSystem.h>

#include <Zuma.h>

/**
  Count the handles that publish a protocol.

  @param[in] Protocol  Protocol to count.
  @return Number of handles, or 0 when none (or on error).
**/
STATIC
UINTN
CountHandles (
  IN EFI_GUID  *Protocol
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       Count;

  Count  = 0;
  Status = gBS->LocateHandleBuffer (ByProtocol, Protocol, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return 0;
  }

  FreePool (Handles);
  return Count;
}

/**
  Print the partition table of the largest non-logical block device.

  A successful read proves the UFS driver, its DMA buffers and the partition
  parsing all work; the printed names come from the on-disk GPT, not from
  assumptions in this tree.
**/
STATIC
VOID
PrintPartitionTable (
  VOID
  )
{
  EFI_STATUS           Status;
  EFI_HANDLE           *Handles;
  UINTN                Count;
  UINTN                Index;
  EFI_BLOCK_IO_PROTOCOL *BlockIo;
  EFI_BLOCK_IO_PROTOCOL *Disk;
  UINT64                DiskLastBlock;
  VOID                  *Buffer;
  UINT8                 *Bytes;

  Disk          = NULL;
  DiskLastBlock = 0;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo))) {
      continue;
    }

    if ((BlockIo->Media == NULL) || BlockIo->Media->LogicalPartition) {
      continue;
    }

    if (BlockIo->Media->LastBlock > DiskLastBlock) {
      DiskLastBlock = BlockIo->Media->LastBlock;
      Disk          = BlockIo;
    }
  }

  FreePool (Handles);

  if (Disk == NULL) {
    Print (L" no whole-disk block device\n");
    return;
  }

  Print (L" disk block size %d, last LBA 0x%lx\n", Disk->Media->BlockSize, DiskLastBlock);

  //
  // Read LBA 1 (the GPT header) into page-aligned memory: the UFS driver hands
  // the buffer straight to the controller.
  //
  Buffer = AllocatePages (1);
  if (Buffer == NULL) {
    return;
  }

  Status = Disk->ReadBlocks (Disk, Disk->Media->MediaId, 1, Disk->Media->BlockSize, Buffer);
  if (EFI_ERROR (Status)) {
    Print (L" reading LBA 1 failed: %r\n", Status);
    FreePages (Buffer, 1);
    return;
  }

  Bytes = (UINT8 *)Buffer;
  if ((CompareMem (Bytes, "EFI PART", 8)) != 0) {
    Print (L" LBA 1 has no GPT signature\n");
    FreePages (Buffer, 1);
    return;
  }

  //
  // GPT header: disk GUID at 0x38, first entry LBA at 0x48, entry count at
  // 0x50 (UEFI spec 2.10, 5.3.3).
  //
  Print (L" GPT present, disk GUID %g, entry count %d\n",
         (EFI_GUID *)(Bytes + 0x38),
         *(UINT32 *)(Bytes + 0x50));

  FreePages (Buffer, 1);
}

/**
  Print the firmware status block.

  @param[in] Tag  Short label identifying the point in the boot flow.
**/
STATIC
VOID
PrintStatus (
  IN CONST CHAR16  *Tag
  )
{
  UINTN   Columns;
  UINTN   Rows;
  UINT64  CurrentEl;
  UINT64  CntFrq;
  UINT32  Val;

  Columns = 0;
  Rows    = 0;
  if ((gST->ConOut != NULL) && (gST->ConOut->Mode != NULL)) {
    gST->ConOut->QueryMode (gST->ConOut, gST->ConOut->Mode->Mode, &Columns, &Rows);
  }

  __asm__ volatile ("mrs %0, CurrentEL" : "=r" (CurrentEl));
  __asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r" (CntFrq));

  Print (L"\n\n    [%s] Zuma UEFI (Pixel 8 / shiba)\n", Tag);
  Print (L"    console %dx%d, blk=%d, fs=%d, EL=%d, CNTFRQ=%ld Hz\n",
         Columns, Rows,
         CountHandles (&gEfiBlockIoProtocolGuid),
         CountHandles (&gEfiSimpleFileSystemProtocolGuid),
         (UINT32)((CurrentEl >> 2) & 3),
         CntFrq);

  Print (L"    UFS  CAP=0x%08x VER=0x%08x HCS=0x%08x\n",
         MmioRead32 (ZUMA_UFS_BASE + 0x00),
         MmioRead32 (ZUMA_UFS_BASE + 0x08),
         MmioRead32 (ZUMA_UFS_BASE + 0x30));

  ZumaLogMark (0x50, 0x11210000);
  Print (L"    DWC3 GSNPSID=");
  Val = MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC120);
  ZumaLogMark (0x51, Val);
  Print (L"0x%08x", Val);

  Val = MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC110);
  ZumaLogMark (0x52, Val);
  Print (L" GCTL=0x%08x (PRTCAP=%d)", Val, (Val >> 12) & 3);

  Val = MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC118);
  ZumaLogMark (0x53, Val);
  Print (L" GSTS=0x%08x\n", Val);

  Print (L"    DWC3 DCTL=0x%08x DSTS=0x%08x GUSB2=0x%08x GUSB3=0x%08x\n",
         MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC704),
         MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC70C),
         MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC200),
         MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC2C0));

  ZumaLogMark (0x54, 0x11210000);
  Print (L"    XHCI CAPL=0x%08x HCS1=0x%08x HCC1=0x%08x\n",
         MmioRead32 (ZUMA_USB_DWC3_BASE + 0x00),
         MmioRead32 (ZUMA_USB_DWC3_BASE + 0x04),
         MmioRead32 (ZUMA_USB_DWC3_BASE + 0x10));

  ZumaLogMark (0x55, 0x11100000);
  Print (L"    PHY  +00=0x%08x +04=0x%08x +10000=0x%08x\n",
         MmioRead32 (ZUMA_USB_PHY_BASE + 0x00),
         MmioRead32 (ZUMA_USB_PHY_BASE + 0x04),
         MmioRead32 (ZUMA_USB_PHY_BASE + 0x10000));

  ZumaLogMark (0x56, 0x10CB0000);
  Print (L"    I2C  TCPC+00=0x%08x +04=0x%08x\n",
         MmioRead32 (ZUMA_HSI2C_TCPC_BASE + 0x00),
         MmioRead32 (ZUMA_HSI2C_TCPC_BASE + 0x04));

  //
  // Stage 2j: Print LOG marks and handle counts BEFORE ConnectAll so a
  // synchronous exception inside XhciDxe/UsbBusDxe doesn't hide them.
  //
  {
    volatile UINT32  *Log = (volatile UINT32 *)(UINTN)(ZUMA_RAMOOPS_BASE + 0x003FF000U);
    UINT32           Count = (Log[0] == ZUMA_LOG_MAGIC) ? Log[1] : 0;
    UINT32           i;
    Print (L"    PRE: NonDisc=%d PciIo=%d Usb2Hc=%d UsbIo=%d LOG(%d):",
           CountHandles (&gEdkiiNonDiscoverableDeviceProtocolGuid),
           CountHandles (&gEfiPciIoProtocolGuid),
           CountHandles (&gEfiUsb2HcProtocolGuid),
           CountHandles (&gEfiUsbIoProtocolGuid),
           Count);
    for (i = 0; i < Count && i < 64; i++) {
      if (Log[2 + i * 2] >= 0x60 && Log[2 + i * 2] <= 0x6F) {
        Print (L" [%x=%x]", Log[2 + i * 2], Log[2 + i * 2 + 1]);
      }
    }
    Print (L"\n");
  }

  Print (L"    Calling EfiBootManagerConnectAll()...\n");
  EfiBootManagerConnectAll ();

  Print (L"    AFTER ConnectAll: blk=%d fs=%d NonDisc=%d PciIo=%d Usb2Hc=%d UsbIo=%d\n",
         CountHandles (&gEfiBlockIoProtocolGuid),
         CountHandles (&gEfiSimpleFileSystemProtocolGuid),
         CountHandles (&gEdkiiNonDiscoverableDeviceProtocolGuid),
         CountHandles (&gEfiPciIoProtocolGuid),
         CountHandles (&gEfiUsb2HcProtocolGuid),
         CountHandles (&gEfiUsbIoProtocolGuid));

  {
    STATIC BOOLEAN  TestedUsb = FALSE;
    UINT32          OpBase;
    UINT32          i;
    UINT32          P1;
    UINT32          P2;
    UINT32          LastP1;
    UINT32          LastP2;

    Print (L"    S2MPU +00=0x%08x +04=0x%08x +20=0x%08x\n",
           MmioRead32 (0x11070000U + 0x00),
           MmioRead32 (0x11070000U + 0x04),
           MmioRead32 (0x11070000U + 0x20));

    Print (L"    PHY2 +0C=0x%08x +10=0x%08x +50=0x%08x +58=0x%08x\n",
           MmioRead32 (ZUMA_USB_PHY_BASE + 0x0C),
           MmioRead32 (ZUMA_USB_PHY_BASE + 0x10),
           MmioRead32 (ZUMA_USB_PHY_BASE + 0x50),
           MmioRead32 (ZUMA_USB_PHY_BASE + 0x58));

    Print (L"    HOST GCTL=0x%08x (PRTCAP=%d) GSTS=0x%08x (CURMOD=%d)\n",
           MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC110),
           (MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC110) >> 12) & 3,
           MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC118),
           MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC118) & 3);

    OpBase = ZUMA_USB_DWC3_BASE + (MmioRead32 (ZUMA_USB_DWC3_BASE + 0x00) & 0xFFU);
    Print (L"    PRE-RS  USBCMD=0x%08x USBSTS=0x%08x\n",
           MmioRead32 (OpBase + 0x00),
           MmioRead32 (OpBase + 0x04));

    // Test USBCMD.RS=1 WITHOUT HCRST!
    MmioWrite32 (OpBase + 0x400, MmioRead32 (OpBase + 0x400) | (1U << 9));
    MmioWrite32 (OpBase + 0x410, MmioRead32 (OpBase + 0x410) | (1U << 9));
    MmioWrite32 (OpBase + 0x00, MmioRead32 (OpBase + 0x00) | 1U);
    for (i = 0; i < 2000000; i++) {
      __asm__ volatile ("yield");
    }

    Print (L"    POST-RS USBCMD=0x%08x USBSTS=0x%08x\n",
           MmioRead32 (OpBase + 0x00),
           MmioRead32 (OpBase + 0x04));
    LastP1 = MmioRead32 (OpBase + 0x400);
    LastP2 = MmioRead32 (OpBase + 0x410);
    Print (L"    PORT1=0x%08x (CCS=%d) PORT2=0x%08x (CCS=%d)\n",
           LastP1, LastP1 & 1, LastP2, LastP2 & 1);

    if (!TestedUsb) {
      UINT32  Step;
      TestedUsb = TRUE;

      // Also test setting PHY +0x10 |= 3 (from exynos_usbcon_init_link) and polling
      Print (L"    Polling PORT1/2 for ~8s (flip tablet to device if ready)...\n");
      for (Step = 0; Step < 20; Step++) {
        for (i = 0; i < 4000000; i++) {
          __asm__ volatile ("yield");
        }
        P1 = MmioRead32 (OpBase + 0x400);
        P2 = MmioRead32 (OpBase + 0x410);
        if (P1 != LastP1 || P2 != LastP2) {
          Print (L"    [%d] P1=0x%08x(CCS=%d) P2=0x%08x(CCS=%d)\n",
                 Step, P1, P1 & 1, P2, P2 & 1);
          LastP1 = P1;
          LastP2 = P2;
        }
      }

      // Now test HCRST directly to confirm whether HCRST zeroes 0x11210000!
      Print (L"    Testing HCRST...\n");
      MmioWrite32 (OpBase + 0x00, MmioRead32 (OpBase + 0x00) & ~1U);
      for (i = 0; i < 1000000; i++) {
        if ((MmioRead32 (OpBase + 0x04) & 1U) != 0) {
          break;
        }
        __asm__ volatile ("yield");
      }
      Print (L"    PRE-HCRST  USBCMD=0x%08x USBSTS=0x%08x\n",
             MmioRead32 (OpBase + 0x00),
             MmioRead32 (OpBase + 0x04));

      MmioWrite32 (OpBase + 0x00, MmioRead32 (OpBase + 0x00) | (1U << 1));
      for (i = 0; i < 2000000; i++) {
        __asm__ volatile ("yield");
      }
      Print (L"    POST-HCRST GSNPSID=0x%08x CAPL=0x%08x\n",
             MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC120),
             MmioRead32 (ZUMA_USB_DWC3_BASE + 0x00));
      Print (L"    POST-HCRST GCTL=0x%08x GSTS=0x%08x\n",
             MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC110),
             MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC118));
      Print (L"    POST-HCRST USBCMD=0x%08x USBSTS=0x%08x\n",
             MmioRead32 (OpBase + 0x00),
             MmioRead32 (OpBase + 0x04));
    }
  }

  ZumaLogMark (0x57, 0xCAFE0002);
  PrintPartitionTable ();
}

EFI_HANDLE
EFIAPI
DeviceBootManagerBeforeConsole (
  OUT EFI_DEVICE_PATH_PROTOCOL   **DevicePath,
  OUT BDS_CONSOLE_CONNECT_ENTRY **PlatformConsoles
  )
{
  return NULL;
}

EFI_DEVICE_PATH_PROTOCOL **
EFIAPI
DeviceBootManagerAfterConsole (
  VOID
  )
{
  PrintStatus (L"after console");
  return NULL;
}

EFI_DEVICE_PATH_PROTOCOL **
EFIAPI
DeviceBootManagerOnDemandConInConnect (
  VOID
  )
{
  return NULL;
}

VOID
EFIAPI
DeviceBootManagerProcessBootCompletion (
  OUT EFI_BOOT_MANAGER_LOAD_OPTION  *BootOption
  )
{
  return;
}

EFI_STATUS
EFIAPI
DeviceBootManagerPriorityBoot (
  IN OUT EFI_BOOT_MANAGER_LOAD_OPTION  *BootOption
  )
{
  return EFI_SUCCESS;
}

VOID
EFIAPI
DeviceBootManagerUnableToBoot (
  VOID
  )
{
  //
  // BootManagerLib draws the "no operating system" graphic next and then
  // shuts the system down, which erases any text. Keep the diagnostics on
  // screen instead: this is a bring-up build, not a usable firmware yet.
  //
  PrintStatus (L"no boot option");
  Print (L" halting so the diagnostics stay readable\n");

  CpuDeadLoop ();
}

VOID
EFIAPI
DeviceBootManagerBdsEntry (
  VOID
  )
{
  return;
}
