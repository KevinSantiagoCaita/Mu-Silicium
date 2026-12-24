/** @file
  Google Tensor G3 (Zuma / shiba) register bases verified against live
  shiba MP1.0 FDT and /proc/iomem (bootloader ripcurrent-17.0-15681527).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef __ZUMA_H__
#define __ZUMA_H__

//
// Interrupt controller (ARM GIC-v3 / GIC-600)
// Live DTB: interrupt-controller@10400000
//
#define ZUMA_GICD_BASE                 0x10400000U
#define ZUMA_GICR_BASE                 0x10440000U
#define ZUMA_GICR_SIZE                 0x00200000U

//
// Cluster watchdogs (s3c2410 layout). WTCON bit 5 = ENABLE, bit 0 = RSTEN.
// Live DTB: watchdog_cl0@10060000, watchdog_cl1@10070000
//
#define ZUMA_WDT_CL0_BASE              0x10060000U
#define ZUMA_WDT_CL1_BASE              0x10070000U

//
// UART (Samsung Exynos USI)
// Live iomem: 10870000.uart
//
#define ZUMA_UART_BASE                 0x10870000U

//
// USB DWC3 / XHCI controller + PHY (Stage 2)
// Live DTB: usb@11210000/dwc3, phy@11100000
//
#define ZUMA_USB_PHY_BASE              0x11100000U
#define ZUMA_USB_DWC3_BASE             0x11210000U
#define ZUMA_HSI2C_TCPC_BASE           0x10CB0000U

//
// UFS host & SYSREG (Stage 4)
// Live DTB: sysreg_ufs@13020000, ufs@13200000
//
#define ZUMA_SYSREG_UFS_BASE           0x13020000U
#define ZUMA_UFS_BASE                  0x13200000U

//
// Display controller (Samsung Exynos DECON)
// Live DTB: drmdecon@19470000, drmdecon@19471000
//
#define ZUMA_DECON0_BASE               0x19470000U
#define ZUMA_DECON1_BASE               0x19471000U
#define ZUMA_DECON_TRIG_CON            0x0030U
#define ZUMA_DECON_TRIG_EN             0x00003061U

//
// Bootloader framebuffer probe address (1080x2400, 32 bpp a8r8g8b8).
// Same hole as bluejay (0xF9800000..0xFD3F0000); verified on first boot.
//
#define ZUMA_FRAMEBUFFER_BASE          0xFAC00000U
#define ZUMA_FRAMEBUFFER_SIZE          0x009E3400U

//
// Persistent RAM log buffer (ramoops/pstore, 4 MiB).
// Live DTB: ramoops_mem@fd3ff000
//   console-size = 0x200000 (0xFD3FF000 .. 0xFD5FEFFF) -> /sys/fs/pstore/console-ramoops-0
//   pmsg-size    = 0x200000 (0xFD5FF000 .. 0xFD7FEFFF) -> ZumaLogMark tail @ 0xFD7FE000
//
#define ZUMA_RAMOOPS_BASE              0xFD3FF000U
#define ZUMA_RAMOOPS_SIZE              0x00400000U
#define ZUMA_RAMOOPS_CONSOLE_SIZE      0x00200000U
#define ZUMA_RAMOOPS_CONSOLE_HDR_SIZE  12U
#define ZUMA_RAMOOPS_CONSOLE_DATA_MAX  (ZUMA_RAMOOPS_CONSOLE_SIZE - ZUMA_RAMOOPS_CONSOLE_HDR_SIZE)
#define ZUMA_RAMOOPS_DBGC_SIG          0x43474244U /* "DBGC" - Linux persistent_ram_buffer */
#define ZUMA_LOG_MAGIC                 0x53484231U /* "SHB1" */

STATIC inline
VOID
ZumaRamoopsReset (
  VOID
  )
{
  volatile UINT32  *Hdr = (volatile UINT32 *)(UINTN)ZUMA_RAMOOPS_BASE;

  Hdr[0] = ZUMA_RAMOOPS_DBGC_SIG;
  Hdr[1] = 0; /* start */
  Hdr[2] = 0; /* size  */
  __asm__ volatile ("dsb sy" ::: "memory");
}

STATIC inline
UINTN
ZumaRamoopsWrite (
  IN CONST UINT8  *Buffer,
  IN UINTN        NumberOfBytes
  )
{
  volatile UINT32  *Hdr  = (volatile UINT32 *)(UINTN)ZUMA_RAMOOPS_BASE;
  volatile UINT8   *Data = (volatile UINT8 *)(UINTN)(ZUMA_RAMOOPS_BASE + ZUMA_RAMOOPS_CONSOLE_HDR_SIZE);
  UINT32           Start;
  UINT32           Size;
  UINTN            i;

  if ((Buffer == NULL) || (NumberOfBytes == 0)) {
    return 0;
  }

  if (Hdr[0] != ZUMA_RAMOOPS_DBGC_SIG) {
    Hdr[0] = ZUMA_RAMOOPS_DBGC_SIG;
    Hdr[1] = 0;
    Hdr[2] = 0;
  }

  Start = Hdr[1];
  Size  = Hdr[2];
  if ((Start >= ZUMA_RAMOOPS_CONSOLE_DATA_MAX) || (Size > ZUMA_RAMOOPS_CONSOLE_DATA_MAX)) {
    Start = 0;
    Size  = 0;
  }

  for (i = 0; i < NumberOfBytes; i++) {
    UINT32  Pos = (Start + Size) % ZUMA_RAMOOPS_CONSOLE_DATA_MAX;
    Data[Pos] = Buffer[i];
    if (Size < ZUMA_RAMOOPS_CONSOLE_DATA_MAX) {
      Size++;
    } else {
      Start = (Start + 1) % ZUMA_RAMOOPS_CONSOLE_DATA_MAX;
    }
  }

  Hdr[1] = Start;
  Hdr[2] = Size;
  __asm__ volatile ("dsb sy" ::: "memory");

  return NumberOfBytes;
}

STATIC inline
VOID
ZumaLogMark (
  IN UINT32  Stage,
  IN UINT32  Value
  )
{
  volatile UINT32  *Log = (volatile UINT32 *)(UINTN)(ZUMA_RAMOOPS_BASE + 0x003FF000U);
  UINT32           Idx;

  if (Log[0] != ZUMA_LOG_MAGIC) {
    Log[0] = ZUMA_LOG_MAGIC;
    Log[1] = 0;
  }

  Idx = Log[1];
  if (Idx < 256) {
    Log[2 + Idx * 2]     = Stage;
    Log[2 + Idx * 2 + 1] = Value;
    Log[1]               = Idx + 1;
  }
}

#endif /* __ZUMA_H__ */
