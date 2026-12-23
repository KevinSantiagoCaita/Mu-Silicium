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
// Readable after rebooting back to Android at /sys/fs/pstore/.
//
#define ZUMA_RAMOOPS_BASE              0xFD3FF000U
#define ZUMA_RAMOOPS_SIZE              0x00400000U
#define ZUMA_LOG_MAGIC                 0x53484231U /* "SHB1" */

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
