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
#include <Library/DevicePathLib.h>
#include <Library/DxeServicesLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/UefiLib.h>

#include <Guid/Acpi.h>
#include <IndustryStandard/Acpi65.h>
#include <Protocol/BlockIo.h>
#include <Protocol/BootLogo.h>
#include <Protocol/Cpu.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/Usb2HostController.h>

#include <Zuma.h>

STATIC
VOID
BmBar (
  IN UINT32  Slot,
  IN UINT32  Color
  )
{
#ifdef ZUMA_DEBUG_BARS
  volatile UINT32  *Fb = (volatile UINT32 *)(UINTN)ZUMA_FRAMEBUFFER_BASE;
  UINT32           Y0  = Slot * 40U;
  UINT32           Y;
  UINT32           X;

  for (Y = Y0; Y < Y0 + 36U && Y < 2400U; Y++) {
    for (X = 0; X < 1080U; X++) {
      Fb[Y * 1080U + X] = Color;
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");
#else
  (VOID)Slot;
  (VOID)Color;
#endif
}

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

#ifdef ZUMA_DEBUG_LOGS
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

  STATIC BOOLEAN  ClearedOnce = FALSE;

  Columns = 0;
  Rows    = 0;
  if ((gST->ConOut != NULL) && (gST->ConOut->Mode != NULL)) {
    if (!ClearedOnce) {
      gST->ConOut->ClearScreen (gST->ConOut);
      ClearedOnce = TRUE;
    }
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
    for (i = 0; i < Count && i < 128; i++) {
      if ((Log[2 + i * 2] >= 0xB0 && Log[2 + i * 2] <= 0xBF) ||
          (Log[2 + i * 2] >= 0xC0 && Log[2 + i * 2] <= 0xC7) ||
          (Log[2 + i * 2] >= 0x80 && Log[2 + i * 2] <= 0x8F)) {
        Print (L" [%x=%x]", Log[2 + i * 2], Log[2 + i * 2 + 1]);
      }
    }
    Print (L"\n");
  }

  Print (L"    Calling EfiBootManagerConnectAll()...\n");
  EfiBootManagerConnectAll ();
  Print (L"    [S3F] ConnectAll returned!\n");

  Print (L"    AFTER ConnectAll: blk=%d fs=%d NonDisc=%d PciIo=%d Usb2Hc=%d UsbIo=%d\n",
         CountHandles (&gEfiBlockIoProtocolGuid),
         CountHandles (&gEfiSimpleFileSystemProtocolGuid),
         CountHandles (&gEdkiiNonDiscoverableDeviceProtocolGuid),
         CountHandles (&gEfiPciIoProtocolGuid),
         CountHandles (&gEfiUsb2HcProtocolGuid),
         CountHandles (&gEfiUsbIoProtocolGuid));

  {
    UINT32  OpBase;
    UINT32  Gctl;
    UINT32  Gsts;
    UINT32  P1;
    UINT32  P2;

    Gctl = MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC110);
    Gsts = MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC118);
    Print (L"    HOST GCTL=0x%08x (PRTCAP=%d) GSTS=0x%08x (CURMOD=%d)\n",
           Gctl, (Gctl >> 12) & 3, Gsts, Gsts & 3);

    OpBase = ZUMA_USB_DWC3_BASE + (MmioRead32 (ZUMA_USB_DWC3_BASE + 0x00) & 0xFFU);
    Print (L"    XHCI USBCMD=0x%08x USBSTS=0x%08x\n",
           MmioRead32 (OpBase + 0x00),
           MmioRead32 (OpBase + 0x04));
    P1 = MmioRead32 (OpBase + 0x400);
    P2 = MmioRead32 (OpBase + 0x410);
    Print (L"    PORT1=0x%08x (CCS=%d) PORT2=0x%08x (CCS=%d) EUSB_ST=0x%08x\n",
           P1, P1 & 1, P2, P2 & 1, MmioRead32 (ZUMA_USB_PHY_BASE + 0x15CU));
  }

  ZumaLogMark (0x57, 0xCAFE0002);
  PrintPartitionTable ();
}
#endif

EFI_HANDLE
EFIAPI
DeviceBootManagerBeforeConsole (
  OUT EFI_DEVICE_PATH_PROTOCOL   **DevicePath,
  OUT BDS_CONSOLE_CONNECT_ENTRY **PlatformConsoles
  )
{
  BmBar (0, 0xFF8000FFU); // PURPLE: BeforeConsole
  return NULL;
}

STATIC EFI_EXIT_BOOT_SERVICES  mOrigExitBootServices;
STATIC
EFI_STATUS
EFIAPI
HookExitBootServices (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN       MapKey
  );

EFI_DEVICE_PATH_PROTOCOL **
EFIAPI
DeviceBootManagerAfterConsole (
  VOID
  )
{
  BmBar (1, 0xFF0080FFU); // BLUE: AfterConsole
#ifdef ZUMA_DEBUG_LOGS
  PrintStatus (L"after console");
#else
  EfiBootManagerConnectAll ();
#endif
  if (mOrigExitBootServices == NULL) {
    mOrigExitBootServices = gBS->ExitBootServices;
    gBS->ExitBootServices = HookExitBootServices;
  }
  BmBar (2, 0xFF00FFFFU); // CYAN: AfterConsole done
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

#ifdef ZUMA_DEBUG_LOGS
STATIC volatile UINTN  mTimerTicks = 0;

STATIC
BOOLEAN
BmI2cWait (
  IN UINTN  Base
  )
{
  UINT32  T;
  UINT32  St;

  for (T = 0; T < 100000; T++) {
    St = MmioRead32 (Base + 0x24U);
    if ((St & (1U << 10)) != 0) {
      MmioWrite32 (Base + 0x24U, St);
      return FALSE;
    }
    if ((St & (1U << 7)) != 0) {
      MmioWrite32 (Base + 0x24U, St);
      return TRUE;
    }
    __asm__ volatile ("yield");
  }
  return FALSE;
}

STATIC
INT32
BmI2cRead (
  IN UINT8  Addr,
  IN UINT8  Reg
  )
{
  UINTN   Base = ZUMA_HSI2C_TCPC_BASE;
  UINT32  T;

  MmioWrite32 (Base + 0x24U, 0xFFFFFFFFU);
  MmioWrite32 (Base + 0x70U, ((UINT32)Addr << 10));
  MmioWrite32 (Base + 0x40U, MmioRead32 (Base + 0x40U) | (1U << 31));
  MmioWrite32 (Base + 0x00U, (1U << 7) | (1U << 3) | 1U);
  MmioWrite32 (Base + 0x44U, 1U);
  MmioWrite32 (Base + 0x34U, Reg);
  MmioWrite32 (Base + 0x44U, (1U << 31) | 1U);
  if (!BmI2cWait (Base)) {
    return -1;
  }
  MmioWrite32 (Base + 0x24U, 0xFFFFFFFFU);
  MmioWrite32 (Base + 0x00U, (1U << 6) | (1U << 3) | 1U);
  MmioWrite32 (Base + 0x44U, (1U << 31) | (1U << 17) | (1U << 16) | 1U);
  if (!BmI2cWait (Base)) {
    return -2;
  }
  for (T = 0; T < 50000; T++) {
    if ((MmioRead32 (Base + 0x30U) & (1U << 24)) == 0) {
      return (INT32)(MmioRead32 (Base + 0x38U) & 0xFFU);
    }
    __asm__ volatile ("yield");
  }
  return -3;
}

STATIC
VOID
EFIAPI
ZumaTimerTick (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  mTimerTicks++;
}

STATIC
VOID
DumpXhciState (
  IN CONST CHAR16  *Label,
  IN UINT32        OpBase
  )
{
  UINT32                        RtOff  = MmioRead32 (ZUMA_USB_DWC3_BASE + 0x18U) & ~0x1FU;
  UINT32                        RtBase = ZUMA_USB_DWC3_BASE + RtOff;
  UINT64                        Dcbaap = ((UINT64)MmioRead32 (OpBase + 0x34U) << 32) | MmioRead32 (OpBase + 0x30U);
  UINT64                        Crcr   = ((UINT64)MmioRead32 (OpBase + 0x1CU) << 32) | MmioRead32 (OpBase + 0x18U);
  UINT64                        Erstba = ((UINT64)MmioRead32 (RtBase + 0x34U) << 32) | MmioRead32 (RtBase + 0x30U);
  UINT64                        Erdp   = ((UINT64)MmioRead32 (RtBase + 0x3CU) << 32) | MmioRead32 (RtBase + 0x38U);
  UINT32                        Iman   = MmioRead32 (RtBase + 0x20U);
  UINT32                        Usbsts = MmioRead32 (OpBase + 0x04U);
  UINT64                        Slot1  = (Dcbaap != 0) ? ((volatile UINT64 *)(UINTN)Dcbaap)[1] : 0;
  EFI_USB2_HC_PROTOCOL          *Usb2Hc;
  EFI_USB_PORT_STATUS           Ps;
  EFI_STATUS                    St;

  Print (L"    [%s] T=%d USBCMD=0x%x USBSTS=0x%x IMAN=0x%x\n",
         Label, (UINT32)mTimerTicks, MmioRead32 (OpBase + 0x00U), Usbsts, Iman);
  Print (L"       TUSB: 60=0x%x B2=0x%x A3=0x%x A4=0x%x B7=0x%x TCPC93=0x%x\n",
         BmI2cRead (0x3EU, 0x60U), BmI2cRead (0x3EU, 0xB2U),
         BmI2cRead (0x3EU, 0xA3U), BmI2cRead (0x3EU, 0xA4U),
         BmI2cRead (0x3EU, 0xB7U), BmI2cRead (0x25U, 0x93U));
  Print (L"       T70 : 50=0x%x 70=%02x 71=%02x 72=%02x 73=%02x 77=%02x 78=%02x 79=%02x B6=%02x\n",
         BmI2cRead (0x3EU, 0x50U),
         BmI2cRead (0x3EU, 0x70U) & 0xFF, BmI2cRead (0x3EU, 0x71U) & 0xFF,
         BmI2cRead (0x3EU, 0x72U) & 0xFF, BmI2cRead (0x3EU, 0x73U) & 0xFF,
         BmI2cRead (0x3EU, 0x77U) & 0xFF, BmI2cRead (0x3EU, 0x78U) & 0xFF,
         BmI2cRead (0x3EU, 0x79U) & 0xFF, BmI2cRead (0x3EU, 0xB6U) & 0xFF);
  Print (L"       P50 : %08x %08x %08x %08x %08x %08x\n",
         MmioRead32 (ZUMA_USB_PHY_BASE + 0x50U), MmioRead32 (ZUMA_USB_PHY_BASE + 0x54U),
         MmioRead32 (ZUMA_USB_PHY_BASE + 0x58U), MmioRead32 (ZUMA_USB_PHY_BASE + 0x5CU),
         MmioRead32 (ZUMA_USB_PHY_BASE + 0x60U), MmioRead32 (ZUMA_USB_PHY_BASE + 0x6CU));
  if (Slot1 != 0) {
    volatile UINT32  *S1 = (volatile UINT32 *)(UINTN)Slot1;
    Print (L"       OUT1: S=[%08x %08x %08x %08x] E0=[%08x %08x %08x %08x]\n",
           S1[0], S1[1], S1[2], S1[3], S1[16], S1[17], S1[18], S1[19]);
  }
  Print (L"       EPHY: %08x %08x %08x %08x %08x %08x %08x %08x\n",
         MmioRead32 (ZUMA_USB_PHY_BASE + 0x10000U), MmioRead32 (ZUMA_USB_PHY_BASE + 0x10004U),
         MmioRead32 (ZUMA_USB_PHY_BASE + 0x10008U), MmioRead32 (ZUMA_USB_PHY_BASE + 0x1000CU),
         MmioRead32 (ZUMA_USB_PHY_BASE + 0x10010U), MmioRead32 (ZUMA_USB_PHY_BASE + 0x10014U),
         MmioRead32 (ZUMA_USB_PHY_BASE + 0x10018U), MmioRead32 (ZUMA_USB_PHY_BASE + 0x10020U));
  Print (L"       DCBAAP=0x%lx Slot1=0x%lx CRCR=0x%lx ERDP=0x%lx\n",
         Dcbaap, Slot1, Crcr, Erdp);
  if (Erstba != 0) {
    volatile UINT64  *Erst = (volatile UINT64 *)(UINTN)Erstba;
    UINT64           Seg0  = Erst[0];
    UINT32           SegSz = (UINT32)Erst[1];
    if (Seg0 != 0) {
      volatile UINT32  *Ev    = (volatile UINT32 *)(UINTN)Seg0;
      UINT64           Ptr    = Erdp & ~0xFULL;
      UINT32           CurIdx = ((Ptr >= Seg0) && (Ptr < Seg0 + (UINT64)SegSz * 16ULL))
                                ? (UINT32)((Ptr - Seg0) / 16ULL) : 0;
      UINT32           Start  = (CurIdx >= 6) ? (CurIdx - 6) : 0;
      UINT32           k;
      UINT64           AddrCmdPtr = 0;
      Print (L"       Seg0=0x%lx sz=%d cur=%d GFLADJ=0x%08x GUCTL=0x%08x\n",
             Seg0, SegSz, CurIdx,
             MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC630U),
             MmioRead32 (ZUMA_USB_DWC3_BASE + 0xC12CU));
      for (k = Start; k < CurIdx + 2 && k < SegSz; k++) {
        volatile UINT32  *E = Ev + k * 4;
        if ((E[0] | E[1] | E[2] | E[3]) != 0) {
          Print (L"       EV[%d]: %08x %08x %08x %08x (t=%d cc=%d s=%d)\n",
                 k, E[0], E[1], E[2], E[3],
                 (E[3] >> 10) & 0x3F, (E[2] >> 24) & 0xFF, (E[3] >> 24) & 0xFF);
          if ((((E[3] >> 10) & 0x3F) == 33) && (((E[2] >> 24) & 0xFF) == 4) && (AddrCmdPtr == 0)) {
            AddrCmdPtr = ((UINT64)E[1] << 32) | E[0];
          }
        }
      }
      if (AddrCmdPtr != 0) {
        volatile UINT32  *Trb = (volatile UINT32 *)(UINTN)AddrCmdPtr;
        UINT64           InCtx = ((UINT64)Trb[1] << 32) | Trb[0];
        Print (L"       ADDR_TRB@0x%lx: %08x %08x %08x %08x\n",
               AddrCmdPtr, Trb[0], Trb[1], Trb[2], Trb[3]);
        if (InCtx != 0) {
          volatile UINT32  *C = (volatile UINT32 *)(UINTN)InCtx;
          // CSZ=1 (64-byte contexts): +0x00 Ctrl, +0x40 Slot, +0x80 EP0
          Print (L"       IC@0x%lx CTRL=[%08x %08x]\n", InCtx, C[0], C[1]);
          Print (L"       SLOT=[%08x %08x %08x %08x]\n", C[16], C[17], C[18], C[19]);
          Print (L"       EP0 =[%08x %08x %08x %08x %08x]\n", C[32], C[33], C[34], C[35], C[36]);
        }
      }
      // Also print any earlier Command Completion (t=33) if outside [Start, CurIdx+2)
      for (k = 0; k < Start && k < SegSz; k++) {
        volatile UINT32  *E = Ev + k * 4;
        UINT32           T  = (E[3] >> 10) & 0x3F;
        if (T == 33 || T == 32) {
          Print (L"       EV[%d]: %08x %08x %08x %08x (t=%d cc=%d s=%d)\n",
                 k, E[0], E[1], E[2], E[3],
                 T, (E[2] >> 24) & 0xFF, (E[3] >> 24) & 0xFF);
        }
      }
    }
  }

  Usb2Hc = NULL;
  St     = gBS->LocateProtocol (&gEfiUsb2HcProtocolGuid, NULL, (VOID **)&Usb2Hc);
  if (!EFI_ERROR (St) && (Usb2Hc != NULL)) {
    ZeroMem (&Ps, sizeof (Ps));
    St = Usb2Hc->GetRootHubPortStatus (Usb2Hc, 0, &Ps);
    Print (L"       GetPort0: %r PS=0x%04x PCS=0x%04x\n", St, Ps.PortStatus, Ps.PortChangeStatus);
  }
}
#endif

STATIC EFI_EXIT_BOOT_SERVICES  mOrigExitBootServices = NULL;
STATIC EFI_GET_VARIABLE        mOrigGetVariable      = NULL;
STATIC EFI_TEXT_CLEAR_SCREEN   mOrigClearScreen      = NULL;
STATIC EFI_TEXT_STRING         mOrigOutputString     = NULL;
STATIC EFI_RESET_SYSTEM        mOrigResetSystem      = NULL;
STATIC BOOLEAN                 mInBootAa64           = FALSE;
STATIC BOOLEAN                 mInOwnPrint           = FALSE;
#if 0
STATIC EFI_SET_VARIABLE        mOrigSetVariable      = NULL;
STATIC EFI_GET_TIME            mOrigGetTime          = NULL;
STATIC EFI_LOCATE_PROTOCOL     mOrigLocateProtocol   = NULL;
STATIC EFI_HANDLE_PROTOCOL     mOrigHandleProtocol   = NULL;
STATIC EFI_OPEN_PROTOCOL       mOrigOpenProtocol     = NULL;
STATIC EFI_LOCATE_HANDLE_BUFFER mOrigLocateHandleBuf = NULL;
STATIC EFI_LOCATE_DEVICE_PATH  mOrigLocateDevicePath = NULL;
STATIC EFI_LOCATE_HANDLE       mOrigLocateHandle     = NULL;
STATIC EFI_GET_MEMORY_MAP      mOrigGetMemoryMap     = NULL;
STATIC EFI_ALLOCATE_PAGES      mOrigAllocatePages    = NULL;
STATIC EFI_WAIT_FOR_EVENT      mOrigWaitForEvent     = NULL;
STATIC EFI_SET_WATCHDOG_TIMER  mOrigSetWatchdogTimer = NULL;
STATIC EFI_EXIT                mOrigExit             = NULL;
STATIC EFI_BLOCK_READ          mOrigBlockRead        = NULL;
STATIC EFI_BLOCK_IO_PROTOCOL   *mWrappedBlockIo      = NULL;
STATIC UINTN                   mLpCount              = 0;
STATIC UINTN                   mHpCount              = 0;
STATIC EFI_IMAGE_LOAD          mOrigLoadImage        = NULL;
STATIC EFI_IMAGE_START         mOrigStartImage       = NULL;
STATIC EFI_FREE_PAGES          mOrigFreePages        = NULL;
STATIC EFI_CALCULATE_CRC32     mOrigCalcCrc32        = NULL;
STATIC EFI_STALL               mOrigStall            = NULL;
STATIC EFI_CREATE_EVENT        mOrigCreateEvent      = NULL;
STATIC EFI_CHECK_EVENT         mOrigCheckEvent       = NULL;
STATIC EFI_ALLOCATE_POOL       mOrigAllocatePool     = NULL;
STATIC EFI_PROTOCOLS_PER_HANDLE mOrigProtPerHandle   = NULL;
STATIC EFI_OPEN_PROTOCOL_INFORMATION mOrigOpenProtInfo = NULL;
STATIC EFI_CONNECT_CONTROLLER  mOrigConnectCtrl      = NULL;
STATIC EFI_GET_NEXT_VARIABLE_NAME mOrigGetNextVar    = NULL;
STATIC UINTN                   mS3pCount             = 0;
STATIC UINTN                   mCrcCount             = 0;
STATIC UINTN                   mStallCount           = 0;
STATIC UINTN                   mCeCount              = 0;
STATIC UINTN                   mFpCount              = 0;
STATIC UINTN                   mApoolCount           = 0;
STATIC UINTN                   mMiscCount            = 0;
STATIC UINTN                   mRbCount              = 0;
STATIC EFI_RAISE_TPL           mOrigRaiseTpl         = NULL;
STATIC EFI_SET_TIMER           mOrigSetTimer         = NULL;
STATIC EFI_CLOSE_EVENT         mOrigCloseEvent       = NULL;
STATIC EFI_SIGNAL_EVENT        mOrigSignalEvent      = NULL;
STATIC EFI_COPY_MEM            mOrigCopyMem          = NULL;
STATIC EFI_SET_MEM             mOrigSetMem           = NULL;
STATIC UINTN                   mT3Count              = 0;
#endif
STATIC UINTN                   mBootAa64Base         = 0;
STATIC UINTN                   mBootAa64Size         = 0;
STATIC BOOLEAN                 mHbToggle             = FALSE;
STATIC UINT8                   *mTrapVbar            = NULL;
#if 0
STATIC BOOLEAN                 mTrapArmed            = FALSE;
#endif

STATIC
VOID
BmDrawHex64 (
  IN UINT32  Row,
  IN UINT64  Val,
  IN UINT32  Color
  )
{
#ifdef ZUMA_DEBUG_BARS
  // 4x5 bitmap font for 0..F (each nibble is a 4-bit row, top to bottom)
  STATIC CONST UINT8  Font[16][5] = {
    { 0xE, 0xA, 0xA, 0xA, 0xE }, // 0
    { 0x4, 0xC, 0x4, 0x4, 0xE }, // 1
    { 0xE, 0x2, 0xE, 0x8, 0xE }, // 2
    { 0xE, 0x2, 0x6, 0x2, 0xE }, // 3
    { 0xA, 0xA, 0xE, 0x2, 0x2 }, // 4
    { 0xE, 0x8, 0xE, 0x2, 0xE }, // 5
    { 0xE, 0x8, 0xE, 0xA, 0xE }, // 6
    { 0xE, 0x2, 0x2, 0x4, 0x4 }, // 7
    { 0xE, 0xA, 0xE, 0xA, 0xE }, // 8
    { 0xE, 0xA, 0xE, 0x2, 0xE }, // 9
    { 0x4, 0xA, 0xE, 0xA, 0xA }, // A
    { 0xC, 0xA, 0xC, 0xA, 0xC }, // B
    { 0xE, 0x8, 0x8, 0x8, 0xE }, // C
    { 0xC, 0xA, 0xA, 0xA, 0xC }, // D
    { 0xE, 0x8, 0xE, 0x8, 0xE }, // E
    { 0xE, 0x8, 0xE, 0x8, 0x8 }  // F
  };
  volatile UINT32  *Fb = (volatile UINT32 *)(UINTN)ZUMA_FRAMEBUFFER_BASE;
  UINT32           Y0  = Row * 56U;
  UINT32           Scale = 8U;
  UINT32           i, ry, rx, sy, sx;

  for (ry = 0; ry < 5U * Scale + 8U; ry++) {
    UINT32  Y = Y0 + ry;
    if (Y >= 2400U) { break; }
    for (rx = 0; rx < 1080U; rx++) {
      Fb[Y * 1080U + rx] = 0xFF000000U;
    }
  }
  for (i = 0; i < 16U; i++) {
    UINT32  Nib = (UINT32)((Val >> ((15U - i) * 4U)) & 0xFU);
    UINT32  X0  = 40U + i * 5U * Scale;
    for (ry = 0; ry < 5U; ry++) {
      UINT8  Bits = Font[Nib][ry];
      for (rx = 0; rx < 4U; rx++) {
        if ((Bits & (1U << (3U - rx))) != 0) {
          for (sy = 0; sy < Scale; sy++) {
            UINT32  Y = Y0 + 4U + ry * Scale + sy;
            if (Y >= 2400U) { continue; }
            for (sx = 0; sx < Scale; sx++) {
              UINT32  X = X0 + rx * Scale + sx;
              if (X < 1080U) {
                Fb[Y * 1080U + X] = Color;
              }
            }
          }
        }
      }
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");
#else
  (VOID)Row;
  (VOID)Val;
  (VOID)Color;
#endif
}

typedef struct {
  UINT64  Base;
  UINT64  End;
  UINT32  Guid1;
} ZUMA_MOD_INFO;

STATIC ZUMA_MOD_INFO  mMods[128];
STATIC UINTN          mModCount = 0;

STATIC
VOID
RecordLoadedModules (
  VOID
  )
{
  EFI_HANDLE                 *Handles = NULL;
  UINTN                      Count = 0;
  UINTN                      i;

  mModCount = 0;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiLoadedImageProtocolGuid, NULL, &Count, &Handles))) {
    return;
  }
  for (i = 0; i < Count && mModCount < 128; i++) {
    EFI_LOADED_IMAGE_PROTOCOL  *Li = NULL;
    UINT32                     G1 = 0;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiLoadedImageProtocolGuid, (VOID **)&Li)) && (Li != NULL)) {
      EFI_DEVICE_PATH_PROTOCOL  *Dp = Li->FilePath;
      while ((Dp != NULL) && !IsDevicePathEnd (Dp)) {
        if ((DevicePathType (Dp) == MEDIA_DEVICE_PATH) && (DevicePathSubType (Dp) == MEDIA_PIWG_FW_FILE_DP)) {
          G1 = ((MEDIA_FW_VOL_FILEPATH_DEVICE_PATH *)Dp)->FvFileName.Data1;
          break;
        }
        Dp = NextDevicePathNode (Dp);
      }
      if (G1 == 0) {
        G1 = (UINT32)(UINTN)Li->ImageBase;
      }
      mMods[mModCount].Base  = (UINT64)(UINTN)Li->ImageBase;
      mMods[mModCount].End   = (UINT64)(UINTN)Li->ImageBase + (UINT64)Li->ImageSize;
      mMods[mModCount].Guid1 = G1;
      mModCount++;
    }
  }
  if (Handles != NULL) {
    FreePool (Handles);
  }
}

#if 0
STATIC
UINT64
ResolveMod (
  IN UINT64  Addr
  )
{
  UINTN  i;

  for (i = 0; i < mModCount; i++) {
    if ((Addr >= mMods[i].Base) && (Addr < mMods[i].End)) {
      return ((UINT64)mMods[i].Guid1 << 32) | ((Addr - mMods[i].Base) & 0xFFFFFFFFULL);
    }
  }
  return Addr;
}
#endif

#if 0
STATIC
VOID
EFIAPI
ZumaDumpStuck (
  IN UINT64  Elr,
  IN UINT64  Spsr,
  IN UINT64  Lr,
  IN UINT64  FpIn
  )
{
  UINT64  *Fp = (UINT64 *)(UINTN)FpIn;
  UINT64  C[4] = { 0, 0, 0, 0 };
  UINTN   i;

  for (i = 0; i < 4 && Fp != NULL && ((UINTN)Fp >= 0x80000000ULL) && ((UINTN)Fp < 0x100000000ULL); i++) {
    C[i] = ResolveMod (Fp[1]);
    if ((UINT64)Fp[0] <= (UINT64)(UINTN)Fp) {
      break;
    }
    Fp = (UINT64 *)(UINTN)Fp[0];
  }

  BmBar (13, 0xFFFF00FFU); // MAGENTA: trapped stuck PC!
  BmDrawHex64 (12, ResolveMod (Elr), 0xFFFFFFFFU); // Row 12: WHITE   = ELR (Guid1:Off)
  BmDrawHex64 (13, ResolveMod (Lr),  0xFF00FF00U); // Row 13: GREEN   = LR  (Guid1:Off)
  BmDrawHex64 (14, C[0],             0xFFFFFF00U); // Row 14: YELLOW  = caller 0
  BmDrawHex64 (15, C[1],             0xFF00FFFFU); // Row 15: CYAN    = caller 1
  BmDrawHex64 (16, C[2],             0xFFFF8000U); // Row 16: ORANGE  = caller 2
  BmDrawHex64 (17, C[3],             0xFFFF00FFU); // Row 17: MAGENTA = caller 3
  while (TRUE) {
    __asm__ volatile ("wfi");
  }
}

STATIC
VOID
WriteTrapStub (
  IN UINT8   *Slot,
  IN UINT64  FnAddr
  )
{
  volatile UINT32  *Code = (volatile UINT32 *)Slot;
  volatile UINT64  *Lit  = (volatile UINT64 *)(Slot + 32);

  Code[0] = 0xD53C4020U; // mrs x0, elr_el2
  Code[1] = 0xD53C4001U; // mrs x1, spsr_el2
  Code[2] = 0xAA1E03E2U; // mov x2, x30
  Code[3] = 0xAA1D03E3U; // mov x3, x29
  Code[4] = 0x58000084U; // ldr x4, [pc, #16] -> Slot+32
  Code[5] = 0xD63F0080U; // blr x4
  Code[6] = 0x14000000U; // b .
  Code[7] = 0xD503201FU; // nop
  *Lit    = FnAddr;
}
#endif

#if 0
STATIC
EFI_TPL
EFIAPI
HookRaiseTpl (
  IN EFI_TPL  NewTpl
  )
{
  if (mInBootAa64 && !mInOwnPrint && (mRbCount >= 4) && (mT3Count < 10)) {
    mInOwnPrint = TRUE;
    mT3Count++;
    Print (L"[TPL%d] %d\n", mT3Count, (UINT32)NewTpl);
    mInOwnPrint = FALSE;
  }
  return mOrigRaiseTpl (NewTpl);
}

STATIC
EFI_STATUS
EFIAPI
HookSetTimer (
  IN EFI_EVENT        Event,
  IN EFI_TIMER_DELAY  Type,
  IN UINT64           TriggerTime
  )
{
  if (mInBootAa64 && !mInOwnPrint && (mRbCount >= 4) && (mT3Count < 10)) {
    mInOwnPrint = TRUE;
    mT3Count++;
    Print (L"[STMR%d] t=%d\n", mT3Count, Type);
    mInOwnPrint = FALSE;
  }
  return mOrigSetTimer (Event, Type, TriggerTime);
}

STATIC
EFI_STATUS
EFIAPI
HookCloseEvent (
  IN EFI_EVENT  Event
  )
{
  if (mInBootAa64 && !mInOwnPrint && (mRbCount >= 4) && (mT3Count < 10)) {
    mInOwnPrint = TRUE;
    mT3Count++;
    Print (L"[CLSE%d]\n", mT3Count);
    mInOwnPrint = FALSE;
  }
  return mOrigCloseEvent (Event);
}

STATIC
EFI_STATUS
EFIAPI
HookSignalEvent (
  IN EFI_EVENT  Event
  )
{
  if (mInBootAa64 && !mInOwnPrint && (mRbCount >= 4) && (mT3Count < 10)) {
    mInOwnPrint = TRUE;
    mT3Count++;
    Print (L"[SIG%d]\n", mT3Count);
    mInOwnPrint = FALSE;
  }
  return mOrigSignalEvent (Event);
}

STATIC
VOID
EFIAPI
HookCopyMem (
  IN VOID   *Destination,
  IN VOID   *Source,
  IN UINTN  Length
  )
{
  if (mInBootAa64 && !mInOwnPrint && (mRbCount >= 4) && (mT3Count < 10)) {
    mInOwnPrint = TRUE;
    mT3Count++;
    Print (L"[CPY%d] sz=%lx\n", mT3Count, Length);
    mInOwnPrint = FALSE;
  }
  mOrigCopyMem (Destination, Source, Length);
}

STATIC
VOID
EFIAPI
HookSetMem (
  IN VOID   *Buffer,
  IN UINTN  Size,
  IN UINT8  Value
  )
{
  if (mInBootAa64 && !mInOwnPrint && (mRbCount >= 4) && (mT3Count < 10)) {
    mInOwnPrint = TRUE;
    mT3Count++;
    Print (L"[SET%d] sz=%lx\n", mT3Count, Size);
    mInOwnPrint = FALSE;
  }
  mOrigSetMem (Buffer, Size, Value);
}
#endif

#if 0
STATIC
VOID
EFIAPI
ZumaBootExc (
  IN UINT64  Esr,
  IN UINT64  Elr,
  IN UINT64  Far,
  IN UINT64  Lr
  )
{
  UINT64  Rva = (Elr >= mBootAa64Base && Elr < mBootAa64Base + mBootAa64Size && mBootAa64Base != 0)
                  ? (Elr - mBootAa64Base)
                  : Elr;
  UINT64  LrRva = (Lr >= mBootAa64Base && Lr < mBootAa64Base + mBootAa64Size && mBootAa64Base != 0)
                    ? (Lr - mBootAa64Base)
                    : Lr;

  BmBar (13, 0xFFFF00FFU); // MAGENTA: trapped bootaa64.efi own VBAR_EL2!
  BmDrawHex64 (12, Esr,   0xFFFFFFFFU); // Row 12: WHITE   = ESR_EL2
  BmDrawHex64 (13, Rva,   0xFF00FF00U); // Row 13: GREEN   = ELR RVA in bootaa64.efi
  BmDrawHex64 (14, Far,   0xFFFFFF00U); // Row 14: YELLOW  = FAR_EL2
  BmDrawHex64 (15, LrRva, 0xFF00FFFFU); // Row 15: CYAN    = LR RVA
  BmDrawHex64 (16, Elr,   0xFFFF8000U); // Row 16: ORANGE  = raw ELR_EL2
  BmDrawHex64 (17, 0xB0070000B0070000ULL, 0xFFFF00FFU);
  __asm__ volatile ("msr daifset, #0xf" ::: "memory");
  while (TRUE) {
    __asm__ volatile ("wfi");
  }
}

STATIC VOID EFIAPI ZumaHit1 (VOID) { BmBar (13, 0xFFFF00FFU); BmDrawHex64 (12, 0x000000000005B2B4ULL, 0xFFFF00FFU); __asm__ volatile ("msr daifset, #0xf" ::: "memory"); while (TRUE) { __asm__ volatile ("wfi"); } }
STATIC VOID EFIAPI ZumaHit2 (VOID) { BmBar (13, 0xFFFF0000U); BmDrawHex64 (12, 0x00000000001A4208ULL, 0xFFFF0000U); __asm__ volatile ("msr daifset, #0xf" ::: "memory"); while (TRUE) { __asm__ volatile ("wfi"); } }
STATIC VOID EFIAPI ZumaHit3 (VOID) { BmBar (13, 0xFF00FFFFU); BmDrawHex64 (12, 0x00000000001A9908ULL, 0xFF00FFFFU); __asm__ volatile ("msr daifset, #0xf" ::: "memory"); while (TRUE) { __asm__ volatile ("wfi"); } }
#endif

#if 0
STATIC
VOID
EFIAPI
ZumaBootExc4 (
  IN UINT64  FpIn,
  IN UINT64  Elr,
  IN UINT64  Unused,
  IN UINT64  Lr
  )
{
  UINT64  *Fp = (UINT64 *)(UINTN)FpIn;
  UINT64  C[4] = { 0, 0, 0, 0 };
  UINTN   i;

  for (i = 0; i < 4 && Fp != NULL && ((UINTN)Fp >= 0x80000000ULL) && ((UINTN)Fp < 0x100000000ULL); i++) {
    UINT64  Ret = Fp[1];
    C[i] = (Ret >= mBootAa64Base && Ret < mBootAa64Base + mBootAa64Size && mBootAa64Base != 0)
             ? (Ret - mBootAa64Base)
             : Ret;
    if ((UINT64)Fp[0] <= (UINT64)(UINTN)Fp) {
      break;
    }
    Fp = (UINT64 *)(UINTN)Fp[0];
  }
  Lr = (Lr >= mBootAa64Base && Lr < mBootAa64Base + mBootAa64Size && mBootAa64Base != 0)
         ? (Lr - mBootAa64Base)
         : Lr;

  BmBar (13, 0xFFFF00FFU);
  BmDrawHex64 (12, Lr,   0xFFFFFFFFU); // Row 12: WHITE   = direct caller RVA
  BmDrawHex64 (13, C[0], 0xFF00FF00U); // Row 13: GREEN   = caller +1
  BmDrawHex64 (14, C[1], 0xFFFFFF00U); // Row 14: YELLOW  = caller +2
  BmDrawHex64 (15, C[2], 0xFF00FFFFU); // Row 15: CYAN    = caller +3
  BmDrawHex64 (16, C[3], 0xFFFF8000U); // Row 16: ORANGE  = caller +4
  BmDrawHex64 (17, 0xB0070004B0070004ULL, 0xFFFF00FFU);
  __asm__ volatile ("msr daifset, #0xf" ::: "memory");
  while (TRUE) {
    __asm__ volatile ("wfi");
  }
}

STATIC
VOID
WriteBootExcStubSp (
  IN UINT8   *Slot,
  IN UINT64  FnAddr
  )
{
  volatile UINT32  *Code = (volatile UINT32 *)Slot;
  volatile UINT64  *Lit  = (volatile UINT64 *)(Slot + 32);

  Code[0] = 0xA8C67BFDU; // ldp x29, x30, [sp], #0x60 (pop caller FP & LR at 0x5CDE0!)
  Code[1] = 0xAA1D03E0U; // mov x0, x29 (caller FP)
  Code[2] = 0xD53C4021U; // mrs x1, elr_el2
  Code[3] = 0xAA1E03E3U; // mov x3, x30 (caller LR)
  Code[4] = 0x58000084U; // ldr x4, [pc, #16] -> Slot+32
  Code[5] = 0xD63F0080U; // blr x4
  Code[6] = 0x14000000U; // b .
  Code[7] = 0xD503201FU; // nop
  *Lit    = FnAddr;
}
#endif

STATIC UINT64 mWinloadBase = 0;
STATIC UINT64 mKernelBase  = 0;
STATIC UINT64 mFadtAddr    = 0;

STATIC
UINT64
FindFadtTable (
  VOID
  )
{
  UINTN  i;

  for (i = 0; i < gST->NumberOfTableEntries; i++) {
    if (CompareGuid (&gST->ConfigurationTable[i].VendorGuid, &gEfiAcpi20TableGuid)) {
      EFI_ACPI_6_5_ROOT_SYSTEM_DESCRIPTION_POINTER  *Rsdp =
        (EFI_ACPI_6_5_ROOT_SYSTEM_DESCRIPTION_POINTER *)gST->ConfigurationTable[i].VendorTable;
      if (Rsdp != NULL) {
        UINT64  XsdtAddr = ReadUnaligned64 (&Rsdp->XsdtAddress);
        if (XsdtAddr != 0) {
          EFI_ACPI_DESCRIPTION_HEADER  *Xsdt       = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)XsdtAddr;
          UINT32                       EntryCount = (Xsdt->Length - sizeof (EFI_ACPI_DESCRIPTION_HEADER)) / sizeof (UINT64);
          UINT8                        *EntryPtr  = (UINT8 *)Xsdt + sizeof (EFI_ACPI_DESCRIPTION_HEADER);
          UINT32                       k;
          for (k = 0; k < EntryCount; k++) {
            UINT64                       TableAddr = ReadUnaligned64 ((CONST UINT64 *)(EntryPtr + k * sizeof (UINT64)));
            EFI_ACPI_DESCRIPTION_HEADER  *Hdr      = (EFI_ACPI_DESCRIPTION_HEADER *)(UINTN)TableAddr;
            if ((Hdr != NULL) && (Hdr->Signature == SIGNATURE_32 ('F', 'A', 'C', 'P'))) {
              return TableAddr;
            }
          }
        }
      }
    }
  }
  return 0;
}

STATIC
VOID
WriteBootExcStub (
  IN UINT8   *Slot,
  IN UINT64  FnAddr
  )
{
  volatile UINT32  *Code = (volatile UINT32 *)Slot;

  Code[0] = 0xD28011E0U; // movz x0, #0x008f
  Code[1] = 0xF2A00020U; // movk x0, #0x0001, lsl #16 (x0 = 0x1008f)
  Code[2] = 0x58000081U; // ldr  x1, [pc, #16] -> Slot+24
  Code[3] = 0xD4000022U; // hvc  #1 (microvisor disables EL2 MMU and br x1!)
  Code[4] = 0x14000000U; // b    .
  Code[5] = 0xD503201FU; // nop
  Code[6] = (UINT32)(FnAddr & 0xFFFFFFFFULL);
  Code[7] = (UINT32)(FnAddr >> 32);
}

#if 0
STATIC
VOID
WriteBugCheckHvcStub (
  IN UINT8   *Slot,
  IN UINT64  FnAddr
  )
{
  volatile UINT32  *Code = (volatile UINT32 *)Slot;

  Code[0] = 0xAA0003EAU; // mov x10, x0 (BugCheckCode)
  Code[1] = 0xAA0103EBU; // mov x11, x1 (P1)
  Code[2] = 0xAA0203ECU; // mov x12, x2 (P2)
  Code[3] = 0xAA0303EDU; // mov x13, x3 (P3)
  Code[4] = 0xAA0403EEU; // mov x14, x4 (P4)
  Code[5] = 0xD28011E0U; // mov x0, #0x8f
  Code[6] = 0xF2A00020U; // movk x0, #0x1, lsl #16
  Code[7] = 0x58000061U; // ldr x1, [pc, #12] -> Slot+40
  Code[8] = 0xD4000022U; // hvc #1
  Code[9] = 0x14000000U; // b .
  Code[10] = (UINT32)(FnAddr & 0xFFFFFFFFULL);
  Code[11] = (UINT32)(FnAddr >> 32);
}

STATIC BOOLEAN ZumaVaToPa (UINT64 Va, UINT64 *PaOut) {
  UINT64  Par;
  if (Va == 0) {
    return FALSE;
  }
  __asm__ volatile (
    "at s1e1r, %1\n"
    "isb\n"
    "mrs %0, par_el1\n"
    : "=r" (Par)
    : "r" (Va)
    : "memory"
    );
  if ((Par & 1ULL) != 0) {
    return FALSE;
  }
  *PaOut = (Par & 0x0000FFFFFFFFF000ULL) | (Va & 0xFFFULL);
  return TRUE;
}

#if 0
STATIC UINT64 ZumaPackUtf16As8Ascii (UINT64 BufVa, UINTN StartChar) {
  UINT64  Out = 0;
  UINTN   k;
  BOOLEAN Ended = FALSE;
  for (k = 0; k < 8; k++) {
    UINT8   Ch8 = 0;
    UINT64  Pa;
    if (!Ended && (BufVa != 0) && ZumaVaToPa (BufVa + ((StartChar + k) * 2ULL), &Pa)) {
      UINT16  Ch = *(volatile UINT16 *)(UINTN)Pa;
      if (Ch == 0) {
        Ended = TRUE;
      } else {
        Ch8 = (UINT8)(Ch & 0xFFU);
      }
    } else {
      Ended = TRUE;
    }
    Out = (Out << 8) | (UINT64)Ch8;
  }
  return Out;
}
#endif

STATIC VOID EFIAPI ZumaBugCheckHandler (VOID) {
  UINT64  Code, P1, P2, P3, P4, Lr;

  __asm__ volatile (
    "mov %0, x10\n"
    "mov %1, x11\n"
    "mov %2, x12\n"
    "mov %3, x13\n"
    "mov %4, x14\n"
    "mov %5, x30\n"
    : "=r" (Code), "=r" (P1), "=r" (P2), "=r" (P3), "=r" (P4), "=r" (Lr)
    );
  BmBar (13, 0xFFFF0000U); // RED: ntoskrnl hit KeBugCheckEx / DbgBreakPointWithStatus!
  {
    UINT64  BcDataVa = mKernelBase + 0xDBA5E0ULL;
    UINT64  Par;
    __asm__ volatile (
      "at s1e1r, %1\n"
      "isb\n"
      "mrs %0, par_el1\n"
      : "=r" (Par)
      : "r" (BcDataVa)
      : "memory"
      );
    if ((Par & 1ULL) == 0) {
      volatile UINT64  *Bc = (volatile UINT64 *)(UINTN)((Par & 0x0000FFFFFFFFF000ULL) | (BcDataVa & 0xFFFULL));
      if (Bc[0] != 0) {
        BmDrawHex64 (12, Bc[0], 0xFFFF0000U); // RED:     KiBugCheckData[0]
        BmDrawHex64 (13, Bc[1], 0xFFFFFFFFU); // WHITE:   KiBugCheckData[1]
        BmDrawHex64 (14, Bc[2], 0xFF00FF00U); // GREEN:   KiBugCheckData[2]
        BmDrawHex64 (15, Bc[3], 0xFFFFFF00U); // YELLOW:  KiBugCheckData[3]
        BmDrawHex64 (16, Bc[4], 0xFF00FFFFU); // CYAN:    KiBugCheckData[4]
        BmDrawHex64 (17, Code,  0xFFFF00FFU); // MAGENTA: DbgBreakPointWithStatus x0
      } else {
        BOOLEAN  DumpedCtx = FALSE;
        if (Code == 0x1D5ULL) {
          UINT64  MyFp = (UINT64)(UINTN)__builtin_frame_address (0);
          UINT64  Fp   = *(volatile UINT64 *)(UINTN)MyFp; // saved EL1 x29 from PnpWatchdogBugcheck
          UINT64  Frames[24];
          UINTN   Count = 0;
          UINT64  Pa;
          UINTN   Base;
          while ((Count < 24) && ((Fp & 7ULL) == 0) && (Fp >= 0xFFFF800000000000ULL) && ZumaVaToPa (Fp, &Pa)) {
            volatile UINT64  *Rec    = (volatile UINT64 *)(UINTN)Pa;
            UINT64           NextFp  = Rec[0];
            UINT64           RetAddr = Rec[1] | 0xFFFF000000000000ULL; // strip PAC tag (canonical kernel VA)
            Frames[Count++] = RetAddr;
            if (NextFp == Fp) {
              break;
            }
            Fp = NextFp;
          }
          Base = (Count > 6) ? (Count - 6) : 0;
          // If Count >= 10, start at frame 4 (skipping PnpWatchdog..KiRetireDpcList) so we see the interrupted PC + callers
          if (Count >= 15) {
            Base = 9;
          }
          BmDrawHex64 (12, (Base + 0 < Count) ? Frames[Base + 0] : Count,       0xFFFF0000U); // RED:     Frame[Base+0]
          BmDrawHex64 (13, (Base + 1 < Count) ? Frames[Base + 1] : mKernelBase, 0xFFFFFFFFU); // WHITE:   Frame[Base+1]
          BmDrawHex64 (14, (Base + 2 < Count) ? Frames[Base + 2] : 0,           0xFF00FF00U); // GREEN:   Frame[Base+2]
          BmDrawHex64 (15, (Base + 3 < Count) ? Frames[Base + 3] : 0,           0xFFFFFF00U); // YELLOW:  Frame[Base+3]
          BmDrawHex64 (16, (Base + 4 < Count) ? Frames[Base + 4] : 0,           0xFF00FFFFU); // CYAN:    Frame[Base+4]
          BmDrawHex64 (17, mKernelBase | (UINT64)Count,                         0xFFFF00FFU); // MAGENTA: mKernelBase | Count
          DumpedCtx = TRUE;
        }
        if (!DumpedCtx) {
          BmDrawHex64 (12, Code,  0xFFFF0000U); // RED:     direct KeBugCheckEx Code
          BmDrawHex64 (13, P1,    0xFFFFFFFFU); // WHITE:   direct P1 (for 0x1D5: 4 UTF-16LE chars of hung driver!)
          BmDrawHex64 (14, P2,    0xFF00FF00U); // GREEN:   direct P2
          BmDrawHex64 (15, P3,    0xFFFFFF00U); // YELLOW:  direct P3
          BmDrawHex64 (16, P4,    0xFF00FFFFU); // CYAN:    direct P4
          BmDrawHex64 (17, Lr,    0xFFFF00FFU); // MAGENTA: caller LR
        }
      }
    } else {
      BmDrawHex64 (12, Code,        0xFFFF0000U);
      BmDrawHex64 (13, mKernelBase, 0xFFFFFFFFU);
      BmDrawHex64 (14, Par,         0xFF00FF00U);
    }
  }
  __asm__ volatile ("msr daifset, #0xf" ::: "memory");
  while (TRUE) { __asm__ volatile ("wfi"); }
}
#endif

#if 0
STATIC VOID EFIAPI ZumaSErrorProbe (VOID) {
  UINT64  EsrEl2, ElrEl2, FarEl2, IsrEl1, VbarEl2;
  __asm__ volatile ("mrs %0, esr_el2"  : "=r" (EsrEl2));
  __asm__ volatile ("mrs %0, elr_el2"  : "=r" (ElrEl2));
  __asm__ volatile ("mrs %0, far_el2"  : "=r" (FarEl2));
  __asm__ volatile ("mrs %0, isr_el1"  : "=r" (IsrEl1));
  __asm__ volatile ("mrs %0, vbar_el2" : "=r" (VbarEl2));
  BmBar (13, 0xFF00FFFFU); // CYAN: EL2 Lower-EL SError caught!
  BmDrawHex64 (12, EsrEl2,               0xFFFF0000U); // RED:     ESR_EL2
  BmDrawHex64 (13, ElrEl2,               0xFFFFFFFFU); // WHITE:   ELR_EL2
  BmDrawHex64 (14, ElrEl2 - mKernelBase, 0xFF00FF00U); // GREEN:   ELR_EL2 RVA
  BmDrawHex64 (15, FarEl2,               0xFFFFFF00U); // YELLOW:  FAR_EL2
  BmDrawHex64 (16, IsrEl1,               0xFF00FFFFU); // CYAN:    ISR_EL1
  BmDrawHex64 (17, VbarEl2,              0xFFFF00FFU); // MAGENTA: VBAR_EL2
  __asm__ volatile ("msr daifset, #0xf" ::: "memory");
  while (TRUE) { __asm__ volatile ("wfi"); }
}
#endif

#if 0
STATIC VOID EFIAPI ZumaInbvHit (VOID) {
  BmBar (13, 0xFFFFFF00U); // YELLOW: ntoskrnl reached end of Phase 0 (0xA5F974)!
  __asm__ volatile ("msr daifset, #0xf" ::: "memory");
  while (TRUE) { __asm__ volatile ("wfi"); }
}
#endif

STATIC VOID EFIAPI ZumaStage6PatchKernel (VOID) {
  UINT64  LoaderBlock;
  UINT64  KiStartup;
  UINT64  TransferVa;

  __asm__ volatile ("mov %0, x26" : "=r" (LoaderBlock));

  KiStartup   = *(volatile UINT64 *)(UINTN)(mWinloadBase + 0x2FB858ULL);
  mKernelBase = KiStartup - 0xA5F7A0ULL;
  TransferVa  = mWinloadBase + 0x1080ULL;

  {
    UINT64  SveVa = mKernelBase + 0x50ED20ULL;
    UINT64  ParSve;
    __asm__ volatile (
      "at s1e1r, %1\n"
      "isb\n"
      "mrs %0, par_el1\n"
      : "=r" (ParSve)
      : "r" (SveVa)
      : "memory"
      );
    if ((ParSve & 1ULL) == 0) {
      UINT64           SvePa = (ParSve & 0x0000FFFFFFFFF000ULL) | (SveVa & 0xFFFULL);
      volatile UINT32  *Insn = (volatile UINT32 *)(UINTN)SvePa;
      if (*Insn == 0xD3608D08U) {
        *Insn = 0xD2800008U; // mov x8, #0 (disable SVE to avoid ZCR_EL1 trap to EL2/EL3)
        __asm__ volatile ("dc civac, %0" :: "r" (Insn) : "memory");
        __asm__ volatile ("dsb sy" ::: "memory");
        __asm__ volatile ("ic ivau, %0" :: "r" (Insn) : "memory");
        __asm__ volatile ("dsb ish; isb" ::: "memory");
      }
    }
  }

  {
    UINT64  VbarEl2, Hcr;
    __asm__ volatile ("mrs %0, vbar_el2" : "=r" (VbarEl2));
    if (VbarEl2 != 0) {
      volatile UINT32  *VecEl1 = (volatile UINT32 *)(UINTN)(VbarEl2 + 0x580ULL);
      VecEl1[0] = 0xD53C1110U; // mrs x16, HCR_EL2
      VecEl1[1] = 0x927AFA10U; // and x16, x16, #~(1 << 5) (clear AMO)
      VecEl1[2] = 0xD51C1110U; // msr HCR_EL2, x16
      VecEl1[3] = 0xD5033FDFU; // isb
      VecEl1[4] = 0xD69F03E0U; // eret
      __asm__ volatile (
        "dc civac, %0\n"
        "dsb sy\n"
        "ic iallu\n"
        "dsb sy\n"
        "isb\n"
        :: "r" (VecEl1) : "memory"
        );
      __asm__ volatile (
        "mrs %0, hcr_el2\n"
        "orr %0, %0, #(1 << 5)\n" // AMO = 1: route async SError to EL2
        "msr hcr_el2, %0\n"
        "isb\n"
        : "=r" (Hcr) :: "memory"
        );
      {
        UINT64  Cptr;
        __asm__ volatile (
          "mrs %0, cptr_el2\n"
          "bic %0, %0, #(1 << 8)\n"
          "msr cptr_el2, %0\n"
          "isb\n"
          : "=r" (Cptr) :: "memory"
          );
      }
      BmBar (12, 0xFFFF00FFU); // MAGENTA: VBAR_EL2+0x580 patched, launching ntoskrnl!
    }
  }

  __asm__ volatile (
    "msr elr_el2, %0\n"
    "mov x0, %1\n"
    "mov x1, %2\n"
    "mov w3, #0x3c5\n"
    "msr spsr_el2, x3\n"
    "eret\n"
    :: "r" (TransferVa), "r" (LoaderBlock), "r" (KiStartup)
    : "x0", "x1", "x3", "memory"
    );
  while (TRUE) { __asm__ volatile ("wfi"); }
}

STATIC
VOID
EFIAPI
ZumaSyncExc (
  IN EFI_EXCEPTION_TYPE  InterruptType,
  IN EFI_SYSTEM_CONTEXT  SystemContext
  )
{
  EFI_SYSTEM_CONTEXT_AARCH64  *Ctx = SystemContext.SystemContextAArch64;
  UINT64                      Elr  = (Ctx != NULL) ? Ctx->ELR : 0;
  UINT64                      Esr  = (Ctx != NULL) ? Ctx->ESR : 0;
  UINT64                      Far  = (Ctx != NULL) ? Ctx->FAR : 0;
  UINT64                      Lr   = (Ctx != NULL) ? Ctx->LR  : 0;
  UINT64                      Rva  = (Elr >= mBootAa64Base && Elr < mBootAa64Base + mBootAa64Size && mBootAa64Base != 0)
                                       ? (Elr - mBootAa64Base)
                                       : Elr;

  BmBar (13, 0xFFFF0000U); // RED: exception (Sync/SError/FIQ)!
  BmDrawHex64 (12, (UINT64)(UINT32)InterruptType, 0xFFFF0000U); // Row 12: RED     = type (0=Sync, 2=FIQ, 3=SError)
  BmDrawHex64 (13, Esr,                           0xFFFFFFFFU); // Row 13: WHITE   = ESR_EL2
  BmDrawHex64 (14, Rva,                           0xFF00FF00U); // Row 14: GREEN   = ELR/RVA
  BmDrawHex64 (15, Far,                           0xFFFFFF00U); // Row 15: YELLOW  = FAR_EL2
  BmDrawHex64 (16, Lr,                            0xFF00FFFFU); // Row 16: CYAN    = LR
  BmDrawHex64 (17, Elr,                           0xFFFF8000U); // Row 17: ORANGE  = raw ELR_EL2
  while (TRUE) {
    __asm__ volatile ("wfi");
  }
}

STATIC EFI_OPEN_PROTOCOL  mSilentOrigOpenProt = NULL;
STATIC EFI_BLOCK_READ     mSilentOrigRead     = NULL;
STATIC EFI_BLOCK_IO_PROTOCOL *mSilentBlk      = NULL;
STATIC EFI_EVENT          mHbEv               = NULL;
STATIC UINTN              mSilentRbCount      = 0;

STATIC
EFI_STATUS
EFIAPI
SilentBlockRead (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  EFI_STATUS  St;

  mSilentRbCount++;
  BmDrawHex64 (15, mSilentRbCount, 0xFF00FF00U); // GREEN: ReadBlocks count
  BmDrawHex64 (16, Lba,            0xFFFFFF00U); // YELLOW: last LBA
  St = mSilentOrigRead (This, MediaId, Lba, BufferSize, Buffer);
  if (EFI_ERROR (St)) {
    BmDrawHex64 (17, (UINT64)St, 0xFFFF0000U); // RED: ReadBlocks error!
  } else {
    BmDrawHex64 (17, BufferSize, 0xFF00FFFFU); // CYAN: last BufferSize
  }
  if (mInBootAa64 && (mSilentRbCount == 4) && (mBootAa64Base != 0)) {
    BmBar (12, 0xFFFFFF00U); // YELLOW: RB4 done (Stage 5a: probe disarmed)
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
SilentOpenProtocol (
  IN  EFI_HANDLE  Handle,
  IN  EFI_GUID    *Protocol,
  OUT VOID        **Interface OPTIONAL,
  IN  EFI_HANDLE  AgentHandle,
  IN  EFI_HANDLE  ControllerHandle,
  IN  UINT32      Attributes
  )
{
  EFI_STATUS  St = mSilentOrigOpenProt (Handle, Protocol, Interface, AgentHandle, ControllerHandle, Attributes);

  if (mInBootAa64 && (Protocol != NULL)) {
    BmDrawHex64 (14, ((UINT64)Protocol->Data1 << 32) | (St & 0xFFFFFFFFULL), 0xFFFF8000U);
    if (!EFI_ERROR (St) && (Interface != NULL) && (*Interface != NULL) &&
        CompareGuid (Protocol, &gEfiBlockIoProtocolGuid) && (mSilentOrigRead == NULL)) {
      mSilentBlk      = (EFI_BLOCK_IO_PROTOCOL *)(*Interface);
      mSilentOrigRead = mSilentBlk->ReadBlocks;
      mSilentBlk->ReadBlocks = SilentBlockRead;
    }
  }
  return St;
}

STATIC
VOID
EFIAPI
ZumaHbTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mInBootAa64) {
    mHbToggle = !mHbToggle;
    BmBar (14, mHbToggle ? 0xFF00FF00U : 0xFF0000FFU);
  }
}

STATIC
EFI_STATUS
EFIAPI
HookExitBootServices (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN       MapKey
  )
{
  EFI_STATUS  St;
  UINT64      Lr    = (UINT64)(UINTN)__builtin_return_address (0);
  BOOLEAN     IsWin = mInBootAa64 || ((Lr & 0xFFFULL) == 0x6FCULL);

  if (IsWin) {
    mFadtAddr = FindFadtTable ();
    BmBar (7, 0xFFFFFF00U); // YELLOW: ExitBootServices called!
    if ((Lr & 0xFFFULL) == 0x6FCULL) {
      EFI_CPU_ARCH_PROTOCOL  *Cpu = NULL;
      mWinloadBase = Lr - 0x196FCULL;
      if (!EFI_ERROR (gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu)) && (Cpu != NULL)) {
        UINT64  MvBase = *(volatile UINT64 *)(UINTN)(mWinloadBase + 0x2E1428ULL);
        if (MvBase != 0) {
          Cpu->SetMemoryAttributes (Cpu, (EFI_PHYSICAL_ADDRESS)(MvBase & ~0xFFFULL), 4096, 0);
        }
        Cpu->SetMemoryAttributes (Cpu, (EFI_PHYSICAL_ADDRESS)((mWinloadBase + 0x7D84ULL) & ~0xFFFULL), 4096, 0);
      }
    }
    if (mOrigGetVariable != NULL) {
      gRT->GetVariable = mOrigGetVariable;
    }
    if (mOrigResetSystem != NULL) {
      gRT->ResetSystem = mOrigResetSystem;
    }
    gRT->Hdr.CRC32 = 0;
    gBS->CalculateCrc32 (gRT, gRT->Hdr.HeaderSize, &gRT->Hdr.CRC32);
  }
  St = mOrigExitBootServices (ImageHandle, MapKey);
  if (IsWin) {
    BmBar (8, EFI_ERROR (St) ? 0xFFFF0000U : 0xFF00FF00U); // GREEN=OK, RED=err
    if (!EFI_ERROR (St)) {
      if (mFadtAddr != 0) {
        volatile UINT8  *Fadt = (volatile UINT8 *)(UINTN)mFadtAddr;
        UINT32          Len   = (UINT32)Fadt[4] |
                                ((UINT32)Fadt[5] << 8) |
                                ((UINT32)Fadt[6] << 16) |
                                ((UINT32)Fadt[7] << 24);
        UINT8           Sum   = 0;
        UINT32          j;
        if ((Len >= 131U) && (Len <= 1024U)) {
          Fadt[129] = 1U; // PSCI_COMPLIANT (SMC) for ntoskrnl SMP
          Fadt[130] = 0U;
          Fadt[9]   = 0U;
          for (j = 0; j < Len; j++) {
            Sum = (UINT8)(Sum + Fadt[j]);
          }
          Fadt[9] = (UINT8)(0U - Sum);
          __asm__ volatile (
            "dc civac, %0\n"
            "dc civac, %1\n"
            "dsb sy\n"
            :: "r" (Fadt), "r" (Fadt + 128) : "memory"
            );
        }
      }
      UINT64  Hcr, Pfr0, Pfr1, MvBase, MvCtx, MvFlag;
      __asm__ volatile ("mrs %0, hcr_el2"         : "=r" (Hcr));
      __asm__ volatile ("mrs %0, id_aa64pfr0_el1" : "=r" (Pfr0));
      __asm__ volatile ("mrs %0, id_aa64pfr1_el1" : "=r" (Pfr1));
      MvBase = (mWinloadBase != 0) ? *(volatile UINT64 *)(UINTN)(mWinloadBase + 0x2E1428ULL) : 0;
      MvCtx  = (mWinloadBase != 0) ? *(volatile UINT64 *)(UINTN)(mWinloadBase + 0x2FB468ULL) : 0;
      MvFlag = (MvCtx != 0) ? (UINT64)(*(volatile UINT8 *)(UINTN)(MvCtx + 0x6CULL)) : 0xDEADULL;
      BmDrawHex64 (12, Lr,     0xFFFFFFFFU); // WHITE:   LR in winload
      BmDrawHex64 (13, Hcr,    0xFF00FF00U); // GREEN:   HCR_EL2
      BmDrawHex64 (14, Pfr0,   0xFFFFFF00U); // YELLOW:  ID_AA64PFR0_EL1
      BmDrawHex64 (15, Pfr1,   0xFF00FFFFU); // CYAN:    ID_AA64PFR1_EL1
      BmDrawHex64 (16, MvBase, 0xFFFF8000U); // ORANGE:  Microvisor base
      BmDrawHex64 (17, MvFlag, 0xFFFF00FFU); // MAGENTA: Microvisor enable flag
      if (MvBase != 0) {
        volatile UINT32  *Insn = (volatile UINT32 *)(UINTN)(MvBase + 0x8A8ULL);
        if (*Insn == 0xD5380406U) {
          *Insn = 0x1400000EU; // b +0x38 (0x30A8 -> 0x30E0): skip MPAM2_EL2/MPAMHCR_EL2
          __asm__ volatile ("dc civac, %0" :: "r" (Insn) : "memory");
          __asm__ volatile ("dsb sy" ::: "memory");
          __asm__ volatile ("ic ivau, %0" :: "r" (Insn) : "memory");
          __asm__ volatile ("dsb ish; isb" ::: "memory");
          BmBar (9, 0xFF00FFFFU); // CYAN: MPAM2_EL2 bypass patched!
        } else {
          BmBar (9, 0xFFFF0000U); // RED: unexpected instruction at MvBase+0x8A8
        }
      }
      if (mWinloadBase != 0) {
        UINT8  *P1 = (UINT8 *)(UINTN)(mWinloadBase + 0x7D84U);
        UINTN  Off;
        WriteBootExcStub (P1, (UINT64)(UINTN)ZumaStage6PatchKernel);
        for (Off = 0; Off < 128; Off += 64) {
          __asm__ volatile ("dc cvau, %0" :: "r" (P1 + Off) : "memory");
        }
        __asm__ volatile ("dsb ish" ::: "memory");
        for (Off = 0; Off < 128; Off += 64) {
          __asm__ volatile ("ic ivau, %0" :: "r" (P1 + Off) : "memory");
        }
        __asm__ volatile ("dsb ish; isb" ::: "memory");
      }
    }
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookGetVariable (
  IN     CHAR16    *VariableName,
  IN     EFI_GUID  *VendorGuid,
  OUT    UINT32    *Attributes OPTIONAL,
  IN OUT UINTN     *DataSize,
  OUT    VOID      *Data OPTIONAL
  )
{
  if (mInBootAa64 && (VariableName != NULL)) {
    if (StrCmp (VariableName, L"SetupMode") == 0) {
      if ((DataSize != NULL) && (*DataSize >= 1) && (Data != NULL)) {
        *(UINT8 *)Data = 1;
        *DataSize      = 1;
        if (Attributes != NULL) { *Attributes = EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS; }
        return EFI_SUCCESS;
      }
      if (DataSize != NULL) { *DataSize = 1; }
      return EFI_BUFFER_TOO_SMALL;
    }
    if (StrCmp (VariableName, L"SecureBoot") == 0) {
      if ((DataSize != NULL) && (*DataSize >= 1) && (Data != NULL)) {
        *(UINT8 *)Data = 0;
        *DataSize      = 1;
        if (Attributes != NULL) { *Attributes = EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS; }
        return EFI_SUCCESS;
      }
      if (DataSize != NULL) { *DataSize = 1; }
      return EFI_BUFFER_TOO_SMALL;
    }
  }
  return mOrigGetVariable (VariableName, VendorGuid, Attributes, DataSize, Data);
}

STATIC
VOID
EFIAPI
HookResetSystem (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  if (mInBootAa64) {
    BmBar (12, 0xFFFF0000U); // RED: ResetSystem called!
    if (!mInOwnPrint) {
      mInOwnPrint = TRUE;
      Print (L"[RS] ResetSystem type=%d status=%r\n", ResetType, ResetStatus);
      mInOwnPrint = FALSE;
    }
    while (TRUE) {
      __asm__ volatile ("wfi");
    }
  }
  mOrigResetSystem (ResetType, ResetStatus, DataSize, ResetData);
}

#if 0
STATIC
EFI_STATUS
EFIAPI
HookLocateProtocol (
  IN  EFI_GUID  *Protocol,
  IN  VOID      *Registration OPTIONAL,
  OUT VOID      **Interface
  )
{
  EFI_STATUS  St;

  St = mOrigLocateProtocol (Protocol, Registration, Interface);
  if (mInBootAa64 && !mInOwnPrint && (mLpCount < 30)) {
    mInOwnPrint = TRUE;
    mLpCount++;
    Print (L"[LP%d] %08x -> %r\n", mLpCount, Protocol->Data1, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookHandleProtocol (
  IN  EFI_HANDLE  Handle,
  IN  EFI_GUID    *Protocol,
  OUT VOID        **Interface
  )
{
  EFI_STATUS  St;

  if (mInBootAa64 && !mInOwnPrint && (mHpCount < 50)) {
    mInOwnPrint = TRUE;
    mHpCount++;
    Print (L"[HP%d] %08x ", mHpCount, Protocol->Data1);
    St = mOrigHandleProtocol (Handle, Protocol, Interface);
    Print (L"%r\n", St);
    mInOwnPrint = FALSE;
    return St;
  }
  return mOrigHandleProtocol (Handle, Protocol, Interface);
}

STATIC
EFI_STATUS
EFIAPI
HookBlockRead (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  EFI_STATUS  St;

  if (mInBootAa64 && !mInOwnPrint && (mRbCount < 15)) {
    mInOwnPrint = TRUE;
    mRbCount++;
    Print (L"[RB%d] lba=%lx sz=%lx ", mRbCount, Lba, BufferSize);
    St = mOrigBlockRead (This, MediaId, Lba, BufferSize, Buffer);
    Print (L"%r\n", St);
    if ((mRbCount == 4) && !EFI_ERROR (St) && (Buffer != NULL) && (BufferSize >= 16)) {
      UINT8    *B = (UINT8 *)Buffer;
      UINT64   Daif, Vbar;
      UINT64   *Fp;
      UINTN    f;
      __asm__ volatile ("mrs %0, daif" : "=r" (Daif));
      __asm__ volatile ("mrs %0, vbar_el2" : "=r" (Vbar));
      __asm__ volatile ("mov %0, x29" : "=r" (Fp));
      Print (L"[RB4B] %02x%02x%02x%02x %02x%02x%02x%02x\n",
             B[0], B[1], B[2], B[3], B[4], B[5], B[6], B[7]);
      Print (L"[RB4S] DAIF=%lx VBAR=%lx\n", Daif, Vbar);
      Print (L"[RB4F]");
      for (f = 0; f < 6 && Fp != NULL && ((UINTN)Fp >= 0x80000000ULL) && ((UINTN)Fp < 0x100000000ULL); f++) {
        UINT64  Lr = Fp[1];
        UINT64  Rva = (Lr >= mBootAa64Base && mBootAa64Base != 0) ? (Lr - mBootAa64Base) : Lr;
        Print (L" %lx", Rva);
        if ((UINT64)Fp[0] <= (UINT64)(UINTN)Fp) {
          break;
        }
        Fp = (UINT64 *)(UINTN)Fp[0];
      }
      Print (L"\n");
    }
    mInOwnPrint = FALSE;
    return St;
  }
  return mOrigBlockRead (This, MediaId, Lba, BufferSize, Buffer);
}

STATIC
EFI_STATUS
EFIAPI
HookOpenProtocol (
  IN  EFI_HANDLE  Handle,
  IN  EFI_GUID    *Protocol,
  OUT VOID        **Interface OPTIONAL,
  IN  EFI_HANDLE  AgentHandle,
  IN  EFI_HANDLE  ControllerHandle,
  IN  UINT32      Attributes
  )
{
  EFI_STATUS  St;

  if (mInBootAa64 && !mInOwnPrint && (mHpCount < 50)) {
    mInOwnPrint = TRUE;
    mHpCount++;
    Print (L"[OP%d] %08x ", mHpCount, Protocol->Data1);
    St = mOrigOpenProtocol (Handle, Protocol, Interface, AgentHandle, ControllerHandle, Attributes);
    Print (L"%r\n", St);
    if (!EFI_ERROR (St) && (Interface != NULL) && (*Interface != NULL) &&
        (CompareGuid (Protocol, &gEfiBlockIoProtocolGuid)) && (mOrigBlockRead == NULL)) {
      mWrappedBlockIo = (EFI_BLOCK_IO_PROTOCOL *)(*Interface);
      mOrigBlockRead  = mWrappedBlockIo->ReadBlocks;
      mWrappedBlockIo->ReadBlocks = HookBlockRead;
      Print (L"[RB] hooked BlockIo!\n");
    }
    mInOwnPrint = FALSE;
    return St;
  }
  return mOrigOpenProtocol (Handle, Protocol, Interface, AgentHandle, ControllerHandle, Attributes);
}

STATIC
EFI_STATUS
EFIAPI
HookLocateDevicePath (
  IN     EFI_GUID                  *Protocol,
  IN OUT EFI_DEVICE_PATH_PROTOCOL  **DevicePath,
  OUT    EFI_HANDLE                *Device
  )
{
  EFI_STATUS  St;

  if (mInBootAa64 && !mInOwnPrint && (mMiscCount < 30)) {
    mInOwnPrint = TRUE;
    mMiscCount++;
    Print (L"[LDP%d] %08x ", mMiscCount, (Protocol != NULL) ? Protocol->Data1 : 0);
    St = mOrigLocateDevicePath (Protocol, DevicePath, Device);
    Print (L"%r\n", St);
    mInOwnPrint = FALSE;
    return St;
  }
  return mOrigLocateDevicePath (Protocol, DevicePath, Device);
}

STATIC
EFI_STATUS
EFIAPI
HookLocateHandle (
  IN     EFI_LOCATE_SEARCH_TYPE  SearchType,
  IN     EFI_GUID                *Protocol OPTIONAL,
  IN     VOID                    *SearchKey OPTIONAL,
  IN OUT UINTN                   *BufferSize,
  OUT    EFI_HANDLE              *Buffer
  )
{
  EFI_STATUS  St;

  if (mInBootAa64 && !mInOwnPrint && (mMiscCount < 30)) {
    mInOwnPrint = TRUE;
    mMiscCount++;
    Print (L"[LH0_%d] %08x ", mMiscCount, (Protocol != NULL) ? Protocol->Data1 : 0);
    St = mOrigLocateHandle (SearchType, Protocol, SearchKey, BufferSize, Buffer);
    Print (L"%r\n", St);
    mInOwnPrint = FALSE;
    return St;
  }
  return mOrigLocateHandle (SearchType, Protocol, SearchKey, BufferSize, Buffer);
}

STATIC
EFI_STATUS
EFIAPI
HookGetMemoryMap (
  IN OUT UINTN                  *MemoryMapSize,
  OUT    EFI_MEMORY_DESCRIPTOR  *MemoryMap,
  OUT    UINTN                  *MapKey,
  OUT    UINTN                  *DescriptorSize,
  OUT    UINT32                 *DescriptorVersion
  )
{
  EFI_STATUS  St;

  St = mOrigGetMemoryMap (MemoryMapSize, MemoryMap, MapKey, DescriptorSize, DescriptorVersion);
  if (mInBootAa64 && !mInOwnPrint && (mMiscCount < 30)) {
    mInOwnPrint = TRUE;
    mMiscCount++;
    Print (L"[GMM%d] %r\n", mMiscCount, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookAllocatePages (
  IN     EFI_ALLOCATE_TYPE     Type,
  IN     EFI_MEMORY_TYPE       MemoryType,
  IN     UINTN                 Pages,
  IN OUT EFI_PHYSICAL_ADDRESS  *Memory
  )
{
  EFI_STATUS  St;

  St = mOrigAllocatePages (Type, MemoryType, Pages, Memory);
  if (mInBootAa64 && !mInOwnPrint && (EFI_ERROR (St) || (mMiscCount < 30))) {
    mInOwnPrint = TRUE;
    mMiscCount++;
    Print (L"[AP%d] t=%d pg=%lx %r\n", mMiscCount, Type, Pages, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookWaitForEvent (
  IN  UINTN      NumberOfEvents,
  IN  EFI_EVENT  *Event,
  OUT UINTN      *Index
  )
{
  if (mInBootAa64 && !mInOwnPrint && (mMiscCount < 30)) {
    mInOwnPrint = TRUE;
    mMiscCount++;
    Print (L"[WFE%d] n=%d\n", mMiscCount, NumberOfEvents);
    mInOwnPrint = FALSE;
  }
  return mOrigWaitForEvent (NumberOfEvents, Event, Index);
}

STATIC
EFI_STATUS
EFIAPI
HookSetWatchdogTimer (
  IN UINTN   Timeout,
  IN UINT64  WatchdogCode,
  IN UINTN   DataSize,
  IN CHAR16  *WatchdogData OPTIONAL
  )
{
  if (mInBootAa64 && !mInOwnPrint) {
    mInOwnPrint = TRUE;
    Print (L"[WD] %d\n", Timeout);
    mInOwnPrint = FALSE;
  }
  return mOrigSetWatchdogTimer (Timeout, WatchdogCode, DataSize, WatchdogData);
}

STATIC
EFI_STATUS
EFIAPI
HookExit (
  IN EFI_HANDLE  ImageHandle,
  IN EFI_STATUS  ExitStatus,
  IN UINTN       ExitDataSize,
  IN CHAR16      *ExitData OPTIONAL
  )
{
  if (mInBootAa64 && !mInOwnPrint) {
    mInOwnPrint = TRUE;
    Print (L"[EXIT] %r\n", ExitStatus);
    mInOwnPrint = FALSE;
  }
  return mOrigExit (ImageHandle, ExitStatus, ExitDataSize, ExitData);
}

STATIC
EFI_STATUS
EFIAPI
HookSetVariable (
  IN CHAR16    *VariableName,
  IN EFI_GUID  *VendorGuid,
  IN UINT32    Attributes,
  IN UINTN     DataSize,
  IN VOID      *Data
  )
{
  EFI_STATUS  St;

  if (mInBootAa64 && !mInOwnPrint) {
    mInOwnPrint = TRUE;
    Print (L"[SV] %s ", (VariableName != NULL) ? VariableName : L"(null)");
    St = mOrigSetVariable (VariableName, VendorGuid, Attributes, DataSize, Data);
    Print (L"%r\n", St);
    mInOwnPrint = FALSE;
    return St;
  }
  return mOrigSetVariable (VariableName, VendorGuid, Attributes, DataSize, Data);
}

STATIC
EFI_STATUS
EFIAPI
HookGetTime (
  OUT EFI_TIME               *Time,
  OUT EFI_TIME_CAPABILITIES  *Capabilities OPTIONAL
  )
{
  EFI_STATUS  St;

  St = mOrigGetTime (Time, Capabilities);
  if (mInBootAa64 && !mInOwnPrint && (mMiscCount < 30)) {
    mInOwnPrint = TRUE;
    mMiscCount++;
    Print (L"[GT%d] %r\n", mMiscCount, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookFreePages (
  IN EFI_PHYSICAL_ADDRESS  Memory,
  IN UINTN                 Pages
  )
{
  EFI_STATUS  St;

  St = mOrigFreePages (Memory, Pages);
  if (mInBootAa64 && !mInOwnPrint && (mRbCount >= 3) && (mFpCount < 10)) {
    mInOwnPrint = TRUE;
    mFpCount++;
    Print (L"[FP%d] pg=%lx %r\n", mFpCount, Pages, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookCalcCrc32 (
  IN  VOID    *Data,
  IN  UINTN   DataSize,
  OUT UINT32  *Crc32
  )
{
  EFI_STATUS  St;

  St = mOrigCalcCrc32 (Data, DataSize, Crc32);
  if (mInBootAa64 && !mInOwnPrint && (mCrcCount < 8)) {
    mInOwnPrint = TRUE;
    mCrcCount++;
    Print (L"[CRC%d] sz=%lx %r\n", mCrcCount, DataSize, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookStall (
  IN UINTN  Microseconds
  )
{
  if (mInBootAa64 && !mInOwnPrint && (mRbCount >= 3) && (mStallCount < 5)) {
    mInOwnPrint = TRUE;
    mStallCount++;
    Print (L"[STALL%d] us=%ld\n", mStallCount, Microseconds);
    mInOwnPrint = FALSE;
  }
  return mOrigStall (Microseconds);
}

STATIC
EFI_STATUS
EFIAPI
HookCreateEvent (
  IN  UINT32            Type,
  IN  EFI_TPL           NotifyTpl,
  IN  EFI_EVENT_NOTIFY  NotifyFunction OPTIONAL,
  IN  VOID              *NotifyContext OPTIONAL,
  OUT EFI_EVENT         *Event
  )
{
  EFI_STATUS  St;

  St = mOrigCreateEvent (Type, NotifyTpl, NotifyFunction, NotifyContext, Event);
  if (mInBootAa64 && !mInOwnPrint && (mRbCount >= 3) && (mCeCount < 10)) {
    mInOwnPrint = TRUE;
    mCeCount++;
    Print (L"[CE%d] t=%x %r\n", mCeCount, Type, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookCheckEvent (
  IN EFI_EVENT  Event
  )
{
  EFI_STATUS  St;

  St = mOrigCheckEvent (Event);
  if (mInBootAa64 && !mInOwnPrint && (mRbCount >= 3) && (mS3pCount < 8)) {
    mInOwnPrint = TRUE;
    mS3pCount++;
    Print (L"[CHK%d] %r\n", mS3pCount, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookAllocatePool (
  IN  EFI_MEMORY_TYPE  PoolType,
  IN  UINTN            Size,
  OUT VOID             **Buffer
  )
{
  EFI_STATUS  St;

  St = mOrigAllocatePool (PoolType, Size, Buffer);
  if (mInBootAa64 && !mInOwnPrint && (EFI_ERROR (St) || ((mRbCount >= 4) && (mApoolCount < 10)))) {
    mInOwnPrint = TRUE;
    mApoolCount++;
    Print (L"[APL%d] sz=%lx %r\n", mApoolCount, Size, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookProtPerHandle (
  IN  EFI_HANDLE  Handle,
  OUT EFI_GUID    ***ProtocolBuffer,
  OUT UINTN       *ProtocolBufferCount
  )
{
  EFI_STATUS  St;

  St = mOrigProtPerHandle (Handle, ProtocolBuffer, ProtocolBufferCount);
  if (mInBootAa64 && !mInOwnPrint && (mS3pCount < 15)) {
    mInOwnPrint = TRUE;
    mS3pCount++;
    Print (L"[PPH%d] %r\n", mS3pCount, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookOpenProtInfo (
  IN  EFI_HANDLE                            Handle,
  IN  EFI_GUID                              *Protocol,
  OUT EFI_OPEN_PROTOCOL_INFORMATION_ENTRY   **EntryBuffer,
  OUT UINTN                                 *EntryCount
  )
{
  EFI_STATUS  St;

  St = mOrigOpenProtInfo (Handle, Protocol, EntryBuffer, EntryCount);
  if (mInBootAa64 && !mInOwnPrint && (mS3pCount < 15)) {
    mInOwnPrint = TRUE;
    mS3pCount++;
    Print (L"[OPI%d] %08x %r\n", mS3pCount, (Protocol != NULL) ? Protocol->Data1 : 0, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookConnectCtrl (
  IN EFI_HANDLE                ControllerHandle,
  IN EFI_HANDLE                *DriverImageHandle OPTIONAL,
  IN EFI_DEVICE_PATH_PROTOCOL  *RemainingDevicePath OPTIONAL,
  IN BOOLEAN                   Recursive
  )
{
  if (mInBootAa64 && !mInOwnPrint) {
    mInOwnPrint = TRUE;
    Print (L"[CC] rec=%d\n", Recursive);
    mInOwnPrint = FALSE;
  }
  return mOrigConnectCtrl (ControllerHandle, DriverImageHandle, RemainingDevicePath, Recursive);
}

STATIC
EFI_STATUS
EFIAPI
HookGetNextVar (
  IN OUT UINTN     *VariableNameSize,
  IN OUT CHAR16    *VariableName,
  IN OUT EFI_GUID  *VendorGuid
  )
{
  EFI_STATUS  St;

  St = mOrigGetNextVar (VariableNameSize, VariableName, VendorGuid);
  if (mInBootAa64 && !mInOwnPrint && (mS3pCount < 15)) {
    mInOwnPrint = TRUE;
    mS3pCount++;
    Print (L"[GNV%d] %r\n", mS3pCount, St);
    mInOwnPrint = FALSE;
  }
  return St;
}

STATIC
EFI_STATUS
EFIAPI
HookLoadImage (
  IN  BOOLEAN                   BootPolicy,
  IN  EFI_HANDLE                ParentImageHandle,
  IN  EFI_DEVICE_PATH_PROTOCOL  *DevicePath,
  IN  VOID                      *SourceBuffer OPTIONAL,
  IN  UINTN                     SourceSize,
  OUT EFI_HANDLE                *ImageHandle
  )
{
  EFI_STATUS  St;

  if (mInBootAa64 && !mInOwnPrint) {
    mInOwnPrint = TRUE;
    Print (L"[LI] sz=%lx ", SourceSize);
    St = mOrigLoadImage (BootPolicy, ParentImageHandle, DevicePath, SourceBuffer, SourceSize, ImageHandle);
    Print (L"%r\n", St);
    mInOwnPrint = FALSE;
    return St;
  }
  return mOrigLoadImage (BootPolicy, ParentImageHandle, DevicePath, SourceBuffer, SourceSize, ImageHandle);
}

STATIC
EFI_STATUS
EFIAPI
HookStartImage (
  IN  EFI_HANDLE  ImageHandle,
  OUT UINTN       *ExitDataSize,
  OUT CHAR16      **ExitData OPTIONAL
  )
{
  if (mInBootAa64 && !mInOwnPrint) {
    mInOwnPrint = TRUE;
    Print (L"[SI] enter\n");
    mInOwnPrint = FALSE;
  }
  return mOrigStartImage (ImageHandle, ExitDataSize, ExitData);
}

STATIC
EFI_STATUS
EFIAPI
HookLocateHandleBuf (
  IN     EFI_LOCATE_SEARCH_TYPE  SearchType,
  IN     EFI_GUID                *Protocol OPTIONAL,
  IN     VOID                    *SearchKey OPTIONAL,
  OUT    UINTN                   *NoHandles,
  OUT    EFI_HANDLE              **Buffer
  )
{
  EFI_STATUS  St;

  if (mInBootAa64 && !mInOwnPrint && (mHpCount < 50)) {
    mInOwnPrint = TRUE;
    mHpCount++;
    Print (L"[LH%d] %08x ", mHpCount, (Protocol != NULL) ? Protocol->Data1 : 0);
    St = mOrigLocateHandleBuf (SearchType, Protocol, SearchKey, NoHandles, Buffer);
    Print (L"%r(%d)\n", St, (NoHandles != NULL && !EFI_ERROR (St)) ? *NoHandles : 0);
    mInOwnPrint = FALSE;
    return St;
  }
  return mOrigLocateHandleBuf (SearchType, Protocol, SearchKey, NoHandles, Buffer);
}
#endif

STATIC
EFI_STATUS
EFIAPI
HookClearScreen (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This
  )
{
  if (mInBootAa64) {
    BmBar (6, 0xFFFF00FFU); // MAGENTA: ClearScreen called!
    return EFI_SUCCESS;
  }
  return mOrigClearScreen (This);
}

STATIC
EFI_STATUS
EFIAPI
HookOutputString (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN CHAR16                           *String
  )
{
  if (mInBootAa64 && !mInOwnPrint) {
    BmBar (9, 0xFF00FF80U); // MINT: real OutputString from BOOTAA64.EFI!
  }
  return mOrigOutputString (This, String);
}

STATIC
VOID
ZumaDisplayGoogleBootLogo (
  VOID
  )
{
  STATIC BOOLEAN                 Shown    = FALSE;
  STATIC EFI_GUID                LogoGuid = {
    0x7BB28B99, 0x61BB, 0x11D5,
    { 0x9A, 0x5D, 0x00, 0x90, 0x27, 0x3F, 0xC1, 0x4D }
  };
  EFI_STATUS                     Status;
  VOID                           *BmpData;
  UINTN                          BmpSize;
  UINT8                          *Bytes;
  UINT32                         ImageOffset;
  INT32                          Width;
  INT32                          Height;
  UINT16                         Bpp;
  UINT32                         Compression;
  UINT32                         AbsH;
  UINT32                         Stride;
  UINT32                         DestX;
  UINT32                         DestY;
  UINT32                         X;
  UINT32                         Y;
  UINT32                         Idx;
  UINT8                          *Pal;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  *Blt;
  volatile UINT32                *Fb;
  EFI_BOOT_LOGO_PROTOCOL         *BootLogo;

  if (Shown) {
    return;
  }

  BmpData = NULL;
  BmpSize = 0;
  Status  = GetSectionFromAnyFv (&LogoGuid, EFI_SECTION_RAW, 0, &BmpData, &BmpSize);
  if (EFI_ERROR (Status) || (BmpData == NULL) || (BmpSize < 54)) {
    return;
  }

  Bytes       = (UINT8 *)BmpData;
  ImageOffset = *(UINT32 *)(Bytes + 10);
  Width       = *(INT32 *)(Bytes + 18);
  Height      = *(INT32 *)(Bytes + 22);
  Bpp         = *(UINT16 *)(Bytes + 28);
  Compression = *(UINT32 *)(Bytes + 30);
  AbsH        = (Height < 0) ? (UINT32)(-Height) : (UINT32)Height;

  if ((Bytes[0] != 'B') || (Bytes[1] != 'M') || (Bpp != 8) || (Compression != 0) ||
      (Width <= 0) || (AbsH == 0) || (Width > 1080) || (AbsH > 2400)) {
    FreePool (BmpData);
    return;
  }

  Stride = (((UINT32)Width + 3U) & ~3U);
  if ((UINTN)ImageOffset + (UINTN)Stride * (UINTN)AbsH > BmpSize) {
    FreePool (BmpData);
    return;
  }

  Blt = AllocatePool ((UINTN)Width * (UINTN)AbsH * sizeof (EFI_GRAPHICS_OUTPUT_BLT_PIXEL));
  if (Blt == NULL) {
    FreePool (BmpData);
    return;
  }

  Pal = Bytes + 54;
  for (Y = 0; Y < AbsH; Y++) {
    UINT32  SrcRow = (Height > 0) ? (AbsH - 1U - Y) : Y;
    UINT8   *Row   = Bytes + ImageOffset + (UINTN)SrcRow * Stride;
    for (X = 0; X < (UINT32)Width; X++) {
      UINT8  Pi  = Row[X];
      UINTN  Off = (UINTN)Y * (UINTN)Width + X;
      Blt[Off].Blue     = Pal[Pi * 4U + 0U];
      Blt[Off].Green    = Pal[Pi * 4U + 1U];
      Blt[Off].Red      = Pal[Pi * 4U + 2U];
      Blt[Off].Reserved = 0;
    }
  }

  DestX = (1080U - (UINT32)Width) / 2U;
  DestY = (2400U - AbsH) / 2U;
  Fb    = (volatile UINT32 *)(UINTN)ZUMA_FRAMEBUFFER_BASE;

  for (Idx = 0; Idx < 1080U * 2400U; Idx++) {
    Fb[Idx] = 0xFF000000U;
  }

  for (Y = 0; Y < AbsH; Y++) {
    for (X = 0; X < (UINT32)Width; X++) {
      EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Px = Blt[(UINTN)Y * (UINTN)Width + X];
      Fb[(DestY + Y) * 1080U + (DestX + X)] =
        0xFF000000U | ((UINT32)Px.Red << 16) | ((UINT32)Px.Green << 8) | Px.Blue;
    }
  }
  __asm__ volatile ("dsb sy" ::: "memory");

  BootLogo = NULL;
  if (!EFI_ERROR (gBS->LocateProtocol (&gEfiBootLogoProtocolGuid, NULL, (VOID **)&BootLogo)) &&
      (BootLogo != NULL)) {
    BootLogo->SetBootLogo (BootLogo, Blt, DestX, DestY, (UINTN)Width, (UINTN)AbsH);
  }

  FreePool (Blt);
  FreePool (BmpData);
  Shown = TRUE;
}

STATIC
VOID
TryBootWindowsFromFs (
  VOID
  )
{
  EFI_STATUS                       Status;
  EFI_HANDLE                       *Handles;
  UINTN                            Count;
  UINTN                            i;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root;
  EFI_FILE_PROTOCOL                *File;
  EFI_DEVICE_PATH_PROTOCOL         *FilePath;
  EFI_HANDLE                       ImageHandle;
  UINTN                            ExitDataSize;
  CHAR16                           *ExitData;

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (i = 0; i < Count; i++) {
    Fs   = NULL;
    Root = NULL;
    File = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[i], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || (Fs == NULL)) {
      continue;
    }
    if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || (Root == NULL)) {
      continue;
    }
    Status = Root->Open (Root, &File, L"\\EFI\\BOOT\\BOOTAA64.EFI", EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR (Status) && (File != NULL)) {
      File->Close (File);
      Root->Close (Root);

      BmBar (3, 0xFF00FF00U); // GREEN: found BOOTAA64.EFI
#ifdef ZUMA_DEBUG_LOGS
      Print (L"    [WIN11] Found \\EFI\\BOOT\\BOOTAA64.EFI on FS[%d]! Loading...\n", i);
      gBS->Stall (2000000);
#endif
      FilePath    = FileDevicePath (Handles[i], L"\\EFI\\BOOT\\BOOTAA64.EFI");
      ImageHandle = NULL;
      Status      = gBS->LoadImage (FALSE, gImageHandle, FilePath, NULL, 0, &ImageHandle);
      if (FilePath != NULL) {
        FreePool (FilePath);
      }
      if (EFI_ERROR (Status)) {
        BmBar (4, 0xFFFF0000U); // RED: LoadImage failed
#ifdef ZUMA_DEBUG_LOGS
        Print (L"    [WIN11] LoadImage failed: %r\n", Status);
#endif
        continue;
      }

      BmBar (4, 0xFF00FFFFU); // CYAN: LoadImage OK
      {
        EFI_LOADED_IMAGE_PROTOCOL  *Li = NULL;
        EFI_CPU_ARCH_PROTOCOL      *Cpu = NULL;
        EFI_EVENT                  HbEv = NULL;
        if (!EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Li)) && (Li != NULL)) {
          mBootAa64Base = (UINTN)Li->ImageBase;
          mBootAa64Size = (UINTN)Li->ImageSize;
#ifdef ZUMA_DEBUG_LOGS
          Print (L"    [IMG] base=%lx sz=%lx\n", mBootAa64Base, mBootAa64Size);
#endif
        }
        RecordLoadedModules ();
#if 0
        if ((mBootAa64Base != 0) && (mBootAa64Size > 0x32000)) {
          UINT8  *BootVbar  = (UINT8 *)(UINTN)(mBootAa64Base + 0x30000);
          UINT8  *BootVbar2 = (UINT8 *)(UINTN)(mBootAa64Base + 0x31800);
          UINTN  Off;
          if (Cpu != NULL) {
            Cpu->SetMemoryAttributes (Cpu, (EFI_PHYSICAL_ADDRESS)(UINTN)BootVbar, 4096, 0);
            Cpu->SetMemoryAttributes (Cpu, (EFI_PHYSICAL_ADDRESS)(UINTN)BootVbar2, 4096, 0);
          }
          for (Off = 0; Off < 0x800; Off += 0x80) {
            WriteBootExcStub (BootVbar + Off, (UINT64)(UINTN)ZumaBootExc);
            WriteBootExcStub (BootVbar2 + Off, (UINT64)(UINTN)ZumaBootExc);
          }
          for (Off = 0; Off < 0x800; Off += 64) {
            __asm__ volatile ("dc cvau, %0" :: "r" (BootVbar + Off) : "memory");
            __asm__ volatile ("dc cvau, %0" :: "r" (BootVbar2 + Off) : "memory");
          }
          __asm__ volatile ("dsb ish" ::: "memory");
          for (Off = 0; Off < 0x800; Off += 64) {
            __asm__ volatile ("ic ivau, %0" :: "r" (BootVbar + Off) : "memory");
            __asm__ volatile ("ic ivau, %0" :: "r" (BootVbar2 + Off) : "memory");
          }
          __asm__ volatile ("dsb ish; isb" ::: "memory");
        }
#endif
        if (!EFI_ERROR (gBS->LocateProtocol (&gEfiCpuArchProtocolGuid, NULL, (VOID **)&Cpu)) && (Cpu != NULL)) {
          Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, NULL);
          Status = Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SYNCHRONOUS_EXCEPTIONS, ZumaSyncExc);
          Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_FIQ, NULL);
          Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_FIQ, ZumaSyncExc);
          Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SERROR, NULL);
          Cpu->RegisterInterruptHandler (Cpu, EXCEPT_AARCH64_SERROR, ZumaSyncExc);
#ifdef ZUMA_DEBUG_LOGS
          Print (L"    [EXC] reg=%r\n", Status);
#endif
        }
        if (!EFI_ERROR (gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_NOTIFY, ZumaHbTimer, NULL, &HbEv))) {
          mHbEv     = HbEv;
          mTrapVbar = (UINT8 *)AllocatePages (1);
          if ((mTrapVbar != NULL) && (Cpu != NULL)) {
            Cpu->SetMemoryAttributes (Cpu, (EFI_PHYSICAL_ADDRESS)(UINTN)mTrapVbar, 4096, 0);
          }
          gBS->SetTimer (HbEv, TimerPeriodic, 10000000); // 1s
        }
      }
#ifdef ZUMA_DEBUG_LOGS
      Print (L"    [WIN11] LoadImage OK! Starting BOOTAA64.EFI in 3s...\n");
      gBS->Stall (3000000);
#endif
      ExitDataSize = 0;
      ExitData     = NULL;
      BmBar (5, 0xFFFFFFFFU); // WHITE: entering StartImage
      if (mOrigExitBootServices == NULL) {
        mOrigExitBootServices = gBS->ExitBootServices;
        gBS->ExitBootServices = HookExitBootServices;
      }
      if (mOrigGetVariable == NULL) {
        mOrigGetVariable = gRT->GetVariable;
        gRT->GetVariable = HookGetVariable;
      }
      if ((gST->ConOut != NULL) && (mOrigClearScreen == NULL)) {
        mOrigClearScreen        = gST->ConOut->ClearScreen;
        gST->ConOut->ClearScreen = HookClearScreen;
      }
      if ((gST->ConOut != NULL) && (mOrigOutputString == NULL)) {
        mOrigOutputString        = gST->ConOut->OutputString;
        gST->ConOut->OutputString = HookOutputString;
      }
      if (mOrigResetSystem == NULL) {
        mOrigResetSystem = gRT->ResetSystem;
        gRT->ResetSystem = HookResetSystem;
      }
      gRT->Hdr.CRC32 = 0;
      gBS->CalculateCrc32 (gRT, gRT->Hdr.HeaderSize, &gRT->Hdr.CRC32);
      if (mSilentOrigOpenProt == NULL) {
        mSilentOrigOpenProt = gBS->OpenProtocol;
        gBS->OpenProtocol   = SilentOpenProtocol;
      }
      mInBootAa64  = TRUE;
      Status       = gBS->StartImage (ImageHandle, &ExitDataSize, &ExitData);
      mInBootAa64  = FALSE;
      BmBar (10, 0xFFFF0000U); // RED: StartImage returned
#ifdef ZUMA_DEBUG_LOGS
      Print (L"    [WIN11] StartImage returned: %r\n", Status);
#endif
      if (ExitData != NULL) {
        FreePool (ExitData);
      }
    } else {
      Root->Close (Root);
    }
  }

  FreePool (Handles);
}

VOID
EFIAPI
DeviceBootManagerUnableToBoot (
  VOID
  )
{
  UINT32     OpBase;
  UINT32     RtBase;
  UINT32     LastP1;
  UINT32     LastP2;
  UINT64     LastErdp;
  UINTN      LastUsbIo;
  UINTN      LastBlk;
  UINTN      LastFs;
  UINT32     P1;
  UINT32     P2;
  UINT64     Erdp;
  UINTN      UsbIo;
  UINTN      Blk;
  UINTN      Fs;
  UINT32     Tick;
  UINT32     i;
  EFI_EVENT  TimerEv;
  BOOLEAN    DumpedPed;

  BmBar (0, 0xFF0080FFU); // BLUE: entered UnableToBoot
#ifdef ZUMA_DEBUG_LOGS
  if (gST->ConOut != NULL) {
    gST->ConOut->SetAttribute (gST->ConOut, EFI_WHITE | EFI_BACKGROUND_BLACK);
    gST->ConOut->ClearScreen (gST->ConOut);
  }
  PrintStatus (L"no boot option");
  BmBar (1, 0xFFFFFF00U); // YELLOW: PrintStatus/ConnectAll returned
  Print (L"    Watching USB ports live (connect device / flip tablet UMS)...\n");

  TimerEv = NULL;
  if (!EFI_ERROR (gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, ZumaTimerTick, NULL, &TimerEv))) {
    gBS->SetTimer (TimerEv, TimerPeriodic, 1000000); // 100ms
  }
#else
  (VOID)TimerEv;
  ZumaDisplayGoogleBootLogo ();
  BmBar (1, 0xFFFFFF00U); // YELLOW: ConnectAll
  EfiBootManagerConnectAll ();
#endif

  OpBase    = ZUMA_USB_DWC3_BASE + (MmioRead32 (ZUMA_USB_DWC3_BASE + 0x00) & 0xFFU);
  RtBase    = ZUMA_USB_DWC3_BASE + (MmioRead32 (ZUMA_USB_DWC3_BASE + 0x18U) & ~0x1FU);
#ifdef ZUMA_DEBUG_LOGS
  DumpXhciState (L"BOOT", OpBase);
#else
  (VOID)RtBase;
#endif
  if (CountHandles (&gEfiSimpleFileSystemProtocolGuid) > 0) {
    TryBootWindowsFromFs ();
  }
  LastP1    = MmioRead32 (OpBase + 0x400);
  LastP2    = MmioRead32 (OpBase + 0x410);
  LastErdp  = ((UINT64)MmioRead32 (RtBase + 0x3CU) << 32) | MmioRead32 (RtBase + 0x38U);
  LastUsbIo = CountHandles (&gEfiUsbIoProtocolGuid);
  LastBlk   = CountHandles (&gEfiBlockIoProtocolGuid);
  LastFs    = CountHandles (&gEfiSimpleFileSystemProtocolGuid);
  Tick      = 0;
  DumpedPed = FALSE;

  while (TRUE) {
    for (i = 0; i < 4000000; i++) {
      __asm__ volatile ("yield");
    }

    Tick++;
    P1    = MmioRead32 (OpBase + 0x400);
    P2    = MmioRead32 (OpBase + 0x410);
    Erdp  = ((UINT64)MmioRead32 (RtBase + 0x3CU) << 32) | MmioRead32 (RtBase + 0x38U);
    UsbIo = CountHandles (&gEfiUsbIoProtocolGuid);
    Blk   = CountHandles (&gEfiBlockIoProtocolGuid);
    Fs    = CountHandles (&gEfiSimpleFileSystemProtocolGuid);

    if (Erdp != LastErdp) {
      UINT64  Erstba = ((UINT64)MmioRead32 (RtBase + 0x34U) << 32) | MmioRead32 (RtBase + 0x30U);
      if (Erstba != 0) {
        volatile UINT64  *Erst  = (volatile UINT64 *)(UINTN)Erstba;
        UINT64           Seg0   = Erst[0];
        UINT32           SegSz  = (UINT32)Erst[1];
        UINT64           NewPtr = Erdp & ~0xFULL;
        UINT64           OldPtr = LastErdp & ~0xFULL;
        if ((Seg0 != 0) && (NewPtr >= Seg0) && (NewPtr < Seg0 + (UINT64)SegSz * 16ULL)) {
          UINT32  NewIdx = (UINT32)((NewPtr - Seg0) / 16ULL);
          UINT32  OldIdx = ((OldPtr >= Seg0) && (OldPtr < Seg0 + (UINT64)SegSz * 16ULL))
                           ? (UINT32)((OldPtr - Seg0) / 16ULL) : 0;
          UINT32  k;
          UINT32  Shown = 0;
          STATIC UINT32  TotalT32Err = 0;
          volatile UINT32  *Ev = (volatile UINT32 *)(UINTN)Seg0;
          for (k = OldIdx; k != NewIdx && Shown < 8; k = (k + 1) % SegSz, Shown++) {
            volatile UINT32  *E = Ev + k * 4;
            UINT32           T  = (E[3] >> 10) & 0x3F;
            UINT32           Cc = (E[2] >> 24) & 0xFF;
            if ((T == 32) && (Cc == 4)) {
              TotalT32Err++;
              if (TotalT32Err > 6) {
                continue;
              }
            }
#ifdef ZUMA_DEBUG_LOGS
            Print (L"    EV[%d]: %08x %08x %08x %08x (t=%d cc=%d s=%d)\n",
                   k, E[0], E[1], E[2], E[3],
                   T, Cc, (E[3] >> 24) & 0xFF);
#else
            (VOID)k; (VOID)E; (VOID)T; (VOID)Cc;
#endif
          }
        }
      }
      LastErdp = Erdp;
    }

    if ((P1 != LastP1) || (P2 != LastP2) || (UsbIo != LastUsbIo) || (Blk != LastBlk) || (Fs != LastFs)) {
#ifdef ZUMA_DEBUG_LOGS
      Print (L"    [%d] T=%d P1=0x%08x(CCS=%d,PED=%d) P2=0x%08x UsbIo=%d blk=%d fs=%d\n",
             Tick, (UINT32)mTimerTicks, P1, P1 & 1, (P1 >> 1) & 1, P2, UsbIo, Blk, Fs);

      if (((P1 & 2) != 0) && !DumpedPed) {
        DumpedPed = TRUE;
        DumpXhciState (L"PED=1", OpBase);
      }
      if ((Blk > LastBlk) && (Blk > 0)) {
        PrintPartitionTable ();
      }
#else
      (VOID)Tick;
      (VOID)DumpedPed;
#endif
      if ((Fs > LastFs) && (Fs > 0)) {
        BmBar (2, 0xFFFF8000U); // ORANGE: Fs > 0 detected
        TryBootWindowsFromFs ();
      }

      LastP1    = P1;
      LastP2    = P2;
      LastUsbIo = UsbIo;
      LastBlk   = Blk;
      LastFs    = Fs;
    }
  }
}

VOID
EFIAPI
DeviceBootManagerBdsEntry (
  VOID
  )
{
  return;
}
